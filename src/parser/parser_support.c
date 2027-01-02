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
 * parser_support.c - Utility functions for parse trees
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <limits.h>
#include <ctype.h>

#if defined (_AIX)
#include <stdarg.h>
#endif

#include "authenticate.h"
#include "chartype.h"
#include "parser.h"
#include "parser_message.h"
#include "mem_block.hpp"
#include "memory_alloc.h"
#include "intl_support.h"
#include "error_manager.h"
#include "work_space.h"
#include "oid.h"
#include "class_object.h"
#include "optimizer.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "parser_support.h"
#include "system_parameter.h"
#include "xasl_generation.h"
#include "schema_manager.h"
#include "object_print.h"
#include "show_meta.h"
#include "db.h"
#include "object_printer.hpp"
#include "string_buffer.hpp"
#include "dbtype.h"
#include "parser_allocator.hpp"
#include "execute_schema.h"
#include "jsp_cl.h"
#include "internal_lob_marker.h"
#include "string_opfunc.h"
#include "pl_signature.hpp"

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

#define DEFAULT_VAR "."

struct pt_host_vars
{
  PT_NODE *inputs;
  PT_NODE *outputs;
  PT_NODE *out_descr;
  PT_NODE *cursor;
};

#define COMPATIBLE_WITH_INSTNUM(node) \
  (pt_is_expr_node (node) && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_INSTNUM_C))

#define NOT_COMPATIBLE_WITH_INSTNUM(node) \
  (pt_is_dot_node (node) || pt_is_attr (node) || pt_is_correlated_subquery (node) \
   || (pt_is_expr_node (node) && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_INSTNUM_NC)))

#define COMPATIBLE_WITH_GROUPBYNUM(node) \
  ((pt_is_function (node) && node->info.function.function_type == PT_GROUPBY_NUM) \
   || (pt_is_expr_node (node) && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_GROUPBYNUM_C)))

#define NOT_COMPATIBLE_WITH_GROUPBYNUM(node) \
  (pt_is_dot_node (node) || pt_is_attr (node) || pt_is_query (node) \
   || (pt_is_expr_node (node) && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_GROUPBYNUM_NC)))

/* reserve half a page for the total enum domain size. we used to consider BTREE_ROOT_HEADER size here, but this is
 * client and we no longer have that information. but half of page should be enough... the alternative is to get
 * that info from server. */
#define DB_ENUM_ELEMENTS_MAX_AGG_SIZE (DB_PAGESIZE / 2)

int qp_Packing_er_code = NO_ERROR;

static const int PACKING_MMGR_CHUNK_SIZE = 1024;
static const int PACKING_MMGR_BLOCK_SIZE = 10;

static int packing_heap_num_slot = 0;
static HL_HEAPID *packing_heap = NULL;
static int packing_level = 0;

/* a signature an XASL holds in the packing buffer (pt_add_packing_signature ()) */
typedef struct pt_packing_signature PT_PACKING_SIGNATURE;
struct pt_packing_signature
{
  PT_PACKING_SIGNATURE *next;
  PL_SIGNATURE_TYPE *sig;
  int level;			/* the packing level it was allocated at */
};

/* the newest first: a level ends after the levels it entered */
static PT_PACKING_SIGNATURE *packing_signatures = NULL;

static void pt_free_packing_buf (int slot);

static bool pt_datatypes_match (const PT_NODE * a, const PT_NODE * b);
static PT_NODE *pt_routine_call_arg_list (PT_NODE * node);
static void pt_instnum_compatibility_of_arg (PT_NODE * expr, PT_NODE * arg);
static void pt_groupbynum_compatibility_of_arg (PT_NODE * expr, PT_NODE * arg);
static PT_NODE *pt_get_select_from_spec (const PT_NODE * spec);
static PT_NODE *pt_insert_host_var (PARSER_CONTEXT * parser, PT_NODE * h_var, PT_NODE * list);
static PT_NODE *pt_collect_host_info (PARSER_CONTEXT * parser, PT_NODE * node, void *h_var, int *continue_walk);
static PT_NODE *pt_collect_parameters (PARSER_CONTEXT * parser, PT_NODE * node, void *param_list, int *continue_walk);
static PT_NODE *pt_must_be_filtering (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static bool pt_is_filtering_predicate (PARSER_CONTEXT * parser, PT_NODE * predicate);
static PT_NODE *pt_is_filtering_skip_and_or (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

static PT_NODE *pt_create_param_for_value (PARSER_CONTEXT * parser, PT_NODE * value, int host_var_index);
static PT_NODE *pt_make_dotted_identifier (PARSER_CONTEXT * parser, const char *identifier_str);
static PT_NODE *pt_make_dotted_identifier_internal (PARSER_CONTEXT * parser, const char *identifier_str, int depth);
static int pt_add_name_col_to_sel_list (PARSER_CONTEXT * parser, PT_NODE * select, const char *identifier_str,
					const char *col_alias);
static void pt_add_string_col_to_sel_list (PARSER_CONTEXT * parser, PT_NODE * select, const char *identifier_str,
					   const char *col_alias);
static PT_NODE *pt_make_pred_name_int_val (PARSER_CONTEXT * parser, PT_OP_TYPE op_type, const char *col_name,
					   const int int_value);
static PT_NODE *pt_make_pred_name_string_val (PARSER_CONTEXT * parser, PT_OP_TYPE op_type, const char *identifier_str,
					      const char *str_value);
static PT_NODE *pt_make_pred_with_identifiers (PARSER_CONTEXT * parser, PT_OP_TYPE op_type, const char *lhs_identifier,
					       const char *rhs_identifier);
static PT_NODE *pt_make_if_with_expressions (PARSER_CONTEXT * parser, PT_NODE * pred, PT_NODE * expr1, PT_NODE * expr2,
					     const char *alias);
static PT_NODE *pt_make_if_with_strings (PARSER_CONTEXT * parser, PT_NODE * pred, const char *string1,
					 const char *string2, const char *alias);
static PT_NODE *pt_make_like_col_expr (PARSER_CONTEXT * parser, PT_NODE * rhs_expr, const char *col_name);
static PT_NODE *pt_make_outer_select_for_show_stmt (PARSER_CONTEXT * parser, PT_NODE * inner_select,
						    const char *select_alias);
static PT_NODE *pt_make_field_type_expr_node (PARSER_CONTEXT * parser);
static PT_NODE *pt_make_select_count_star (PARSER_CONTEXT * parser);
#if defined(ENABLE_UNUSED_FUNCTION)
static PT_NODE *pt_make_field_extra_expr_node (PARSER_CONTEXT * parser);
static PT_NODE *pt_make_field_key_type_expr_node (PARSER_CONTEXT * parser);
#endif /* ENABLE_UNUSED_FUNCTION */
static PT_NODE *pt_make_sort_spec_with_identifier (PARSER_CONTEXT * parser, const char *identifier,
						   PT_MISC_TYPE sort_mode);
static PT_NODE *pt_make_sort_spec_with_number (PARSER_CONTEXT * parser, const int number_pos, PT_MISC_TYPE sort_mode);
#if defined(ENABLE_UNUSED_FUNCTION)
static PT_NODE *pt_make_collection_type_subquery_node (PARSER_CONTEXT * parser, const char *table_name);
#endif /* ENABLE_UNUSED_FUNCTION */
static PT_NODE *pt_make_dummy_query_check_table (PARSER_CONTEXT * parser, const char *table_name);
static PT_NODE *pt_make_query_user_groups (PARSER_CONTEXT * parser, const char *user_name);
static void pt_help_show_create_table (PARSER_CONTEXT * parser, PT_NODE * table_name, string_buffer & strbuf);
static bool pt_is_limit_bound_arith (PT_NODE * node);
static int pt_get_query_limit_from_orderby_for (PARSER_CONTEXT * parser, PT_NODE * orderby_for, DB_VALUE * upper_limit,
						bool * has_limit);
static int pt_get_query_limit_from_limit (PARSER_CONTEXT * parser, PT_NODE * limit, DB_VALUE * limit_val,
					  bool add_offset);
static bool pt_check_removable_like_condition (PARSER_CONTEXT * parser, PT_NODE * from, PT_NODE * expr);
static PT_NODE *pt_create_delete_stmt (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * target_class);
static PT_NODE *pt_rewrite_derived_for_upd_del (PARSER_CONTEXT * parser, PT_NODE * spec, PT_SPEC_FLAG what_for,
						bool add_as_attr);
static PT_NODE *pt_process_spec_for_delete (PARSER_CONTEXT * parser, PT_NODE * spec);
static PT_NODE *pt_process_spec_for_update (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * name);
static bool check_arg_valid (PARSER_CONTEXT * parser, const SHOWSTMT_NAMED_ARG * arg_meta, int arg_num, PT_NODE * val);
static PT_NODE *pt_resolve_showstmt_args_unnamed (PARSER_CONTEXT * parser, const SHOWSTMT_NAMED_ARG * arg_infos,
						  int arg_info_count, PT_NODE * args);
static PT_NODE *pt_resolve_showstmt_args_named (PARSER_CONTEXT * parser, const SHOWSTMT_NAMED_ARG * arg_infos,
						int arg_info_count, PT_NODE * args);

static bool pt_convert_dblink_select_query (PARSER_CONTEXT * parser, PT_NODE * query_stmt, SERVER_NAME_LIST * snl);
static void pt_convert_dblink_dml_query (PARSER_CONTEXT * parser, PT_NODE * node,
					 int local_upd, int remote_upd, SERVER_NAME_LIST * snl);
/* defined next to the INSERT SELECT conversion that shares it */
static PT_NODE *pt_check_sub_query_spec (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
#define NULL_ATTRID -1

/*
 * pt_make_integer_value () -
 *   return:  return a PT_NODE for the integer value
 *   parser(in): parser context
 *   value_int(in): integer value to make up a PT_NODE
 */
PT_NODE *
pt_make_integer_value (PARSER_CONTEXT * parser, const int value_int)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_VALUE);
  if (node)
    {
      node->type_enum = PT_TYPE_INTEGER;
      node->info.value.data_value.i = value_int;
    }
  return node;
}

/*
 * pt_make_string_value () -
 *   return:  return a PT_NODE for the string value
 *   parser(in): parser context
 *   value_string(in): string value to make up a PT_NODE
 */

PT_NODE *
pt_make_string_value (PARSER_CONTEXT * parser, const char *value_string)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_VALUE);
  if (node)
    {
      if (value_string == NULL)
	{
	  node->type_enum = PT_TYPE_NULL;
	}
      else
	{
	  node->info.value.data_value.str = pt_append_bytes (parser, NULL, value_string, strlen (value_string));
	  node->type_enum = PT_TYPE_CHAR;
	  node->info.value.string_type = ' ';
	  PT_NODE_PRINT_VALUE_TO_TEXT (parser, node);
	}
    }
  return node;
}

/*
 * pt_and () - Create a PT_AND node with arguments of the nodes passed in
 *   return:
 *   parser(in):
 *   arg1(in):
 *   arg2(in):
 */
PT_NODE *
pt_and (PARSER_CONTEXT * parser, const PT_NODE * arg1, const PT_NODE * arg2)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_EXPR);
  if (node)
    {
      node->info.expr.op = PT_AND;
      node->info.expr.arg1 = (PT_NODE *) arg1;
      node->info.expr.arg2 = (PT_NODE *) arg2;
    }

  return node;
}

/*
 * pt_union () - Create a PT_UNION node with arguments of the nodes passed in
 *   return:
 *   parser(in):
 *   arg1(in/out):
 *   arg2(in/out):
 */
PT_NODE *
pt_union (PARSER_CONTEXT * parser, PT_NODE * arg1, PT_NODE * arg2)
{
  PT_NODE *node;
  int arg1_corr = 0, arg2_corr = 0, corr;

  node = parser_new_node (parser, PT_UNION);

  if (node)
    {
      /* set query id # */
      node->info.query.id = (UINTPTR) node;

      node->info.query.q.union_.arg1 = arg1;
      node->info.query.q.union_.arg2 = arg2;

      if (arg1)
	{
	  arg1->info.query.is_subquery = PT_IS_UNION_SUBQUERY;
	  arg1_corr = arg1->info.query.correlation_level;
	}
      if (arg2)
	{
	  arg2->info.query.is_subquery = PT_IS_UNION_SUBQUERY;
	  arg2_corr = arg2->info.query.correlation_level;
	}
      if (arg1_corr)
	{
	  corr = arg1_corr;
	  if (arg2_corr && arg2_corr < corr)
	    {
	      corr = arg2_corr;
	    }
	}
      else
	{
	  corr = arg2_corr;
	}

      if (corr)
	{
	  corr--;
	}

      node->info.query.correlation_level = corr;
    }

  return node;
}

/*
 * pt_name () - Create a PT_NAME node using the name string passed in
 *   return:
 *   parser(in):
 *   name(in):
 */
PT_NODE *
pt_name (PARSER_CONTEXT * parser, const char *name)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_NAME);
  if (node)
    {
      node->info.name.original = pt_append_string (parser, NULL, name);
    }

  return node;
}

/*
 * pt_table_option () - Create a PT_TABLE_OPTION node
 *   return: the new node or NULL on error
 *   parser(in):
 *   option(in): the type of the table option
 *   val(in): a value associated with the table option or NULL
 */
PT_NODE *
pt_table_option (PARSER_CONTEXT * parser, const PT_TABLE_OPTION_TYPE option, PT_NODE * val)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_TABLE_OPTION);
  if (node)
    {
      node->info.table_option.option = option;
      node->info.table_option.val = val;
    }

  return node;
}

/*
 * pt_expression () - Create a PT_EXPR node using the arguments passed in
 *   return:
 *   parser(in):
 *   op(in): the expression operation type
 *   arg1(in):
 *   arg2(in):
 *   arg3(in):
 */
PT_NODE *
pt_expression (PARSER_CONTEXT * parser, PT_OP_TYPE op, PT_NODE * arg1, PT_NODE * arg2, PT_NODE * arg3)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_EXPR);
  if (node)
    {
      node->info.expr.op = op;
      node->info.expr.arg1 = arg1;
      node->info.expr.arg2 = arg2;
      node->info.expr.arg3 = arg3;
    }

  return node;
}

PT_NODE *
pt_expression_0 (PARSER_CONTEXT * parser, PT_OP_TYPE op)
{
  return pt_expression (parser, op, NULL, NULL, NULL);
}

PT_NODE *
pt_expression_1 (PARSER_CONTEXT * parser, PT_OP_TYPE op, PT_NODE * arg1)
{
  return pt_expression (parser, op, arg1, NULL, NULL);
}

PT_NODE *
pt_expression_2 (PARSER_CONTEXT * parser, PT_OP_TYPE op, PT_NODE * arg1, PT_NODE * arg2)
{
  return pt_expression (parser, op, arg1, arg2, NULL);
}

PT_NODE *
pt_expression_3 (PARSER_CONTEXT * parser, PT_OP_TYPE op, PT_NODE * arg1, PT_NODE * arg2, PT_NODE * arg3)
{
  return pt_expression (parser, op, arg1, arg2, arg3);
}

/*
 * pt_node_list () - Create a PT_NODE_LIST node using the arguments passed in
 *   return:
 *   parser(in):
 *   list_type(in):
 *   list(in):
 */
PT_NODE *
pt_node_list (PARSER_CONTEXT * parser, PT_MISC_TYPE list_type, PT_NODE * list)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_NODE_LIST);
  if (node)
    {
      node->info.node_list.list_type = list_type;
      node->info.node_list.list = list;
    }

  return node;
}

/*
 * pt_entity () - Create a PT_SPEC node using the node string passed
 *                for the entity name
 *   return:
 *   parser(in):
 *   entity_name(in):
 *   range_var(in):
 *   flat_list(in):
 */
PT_NODE *
pt_entity (PARSER_CONTEXT * parser, const PT_NODE * entity_name, const PT_NODE * range_var, const PT_NODE * flat_list)
{
  PT_NODE *node;

  node = parser_new_node (parser, PT_SPEC);
  if (node)
    {
      node->info.spec.entity_name = (PT_NODE *) entity_name;
      node->info.spec.range_var = (PT_NODE *) range_var;
      node->info.spec.flat_entity_list = (PT_NODE *) flat_list;
    }

  return node;
}

/*
 * pt_tuple_value () - create a tuple_value node with the specified name and
 *		       index in a query result
 * return : new node or NULL
 * parser (in)	  : parser context
 * name (in)	  : name node
 * cursor_p (in)  : cursor for which to fetch tuple value
 * index (in)	  : index in cursor column list
 */
PT_NODE *
pt_tuple_value (PARSER_CONTEXT * parser, PT_NODE * name, CURSOR_ID * cursor_p, int index)
{
  PT_NODE *node;
  node = parser_new_node (parser, PT_TUPLE_VALUE);
  if (node)
    {
      node->info.tuple_value.name = name;
      node->info.tuple_value.index = index;
      node->info.tuple_value.cursor_p = cursor_p;
    }
  return node;
}

/*
 * pt_insert_value () - Creates an insert value setting node argument as
 *			original node.
 *
 * return      : PT_INSERT_VALUE node.
 * parser (in) : Parser context.
 * node (in)   : Original node.
 */
PT_NODE *
pt_insert_value (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *insert_val = parser_new_node (parser, PT_INSERT_VALUE);
  if (insert_val != NULL)
    {
      insert_val->info.insert_value.original_node = node;
    }
  return insert_val;
}

/*
 * pt_datatypes_match () -
 *   return:  1 if the two data types are not virtual objects or the same
 * 	      class of virtual object.  0 otherwise.
 *   a(in):
 *   b(in): data types to compare
 */

static bool
pt_datatypes_match (const PT_NODE * a, const PT_NODE * b)
{
  if (!a && !b)
    {
      return true;		/* both non objects, ok */
    }
  if (!a || !b)
    {
      return true;		/* typed and untyped node, ignore difference */
    }
  if (a->type_enum != PT_TYPE_OBJECT && b->type_enum != PT_TYPE_OBJECT)
    {
      return true;		/* both non objects again, ok */
    }

  if (a->type_enum != PT_TYPE_OBJECT || b->type_enum != PT_TYPE_OBJECT)
    {
      return false;
    }
  if (a->info.data_type.virt_object != b->info.data_type.virt_object)
    {
      return false;
    }

  /* both the same flavor virtual objects */
  return true;
}

/*
 * pt_name_equal () - Tests name nodes for equality
 *   return: true on equal
 *   parser(in):
 *   name1(in):
 *   name2(in):
 *
 * Note :
 * Assumes semantic processing has resolved name information
 */
bool
pt_name_equal (PARSER_CONTEXT * parser, const PT_NODE * name1, const PT_NODE * name2)
{
  if (!name1 || !name2)
    {
      return false;
    }

  CAST_POINTER_TO_NODE (name1);
  CAST_POINTER_TO_NODE (name2);

  if (name1->node_type != PT_NAME)
    {
      return false;
    }

  if (name2->node_type != PT_NAME)
    {
      return false;
    }

  /* identity */
  if (name1 == name2)
    {
      return true;
    }

  /* are the id's equal? */
  if (name1->info.name.spec_id != name2->info.name.spec_id)
    {
      return false;
    }

  /* raw names the same? (NULL not allowed here) */
  if (!name1->info.name.original)
    {
      return false;
    }
  if (!name2->info.name.original)
    {
      return false;
    }

  if (name1->info.name.meta_class != name2->info.name.meta_class)
    {
      /* check for equivalence class PT_SHARED == PT_NORMAL */
      if (name1->info.name.meta_class != PT_SHARED && name1->info.name.meta_class != PT_NORMAL)
	{
	  return false;
	}
      if (name2->info.name.meta_class != PT_SHARED && name2->info.name.meta_class != PT_NORMAL)
	{
	  return false;
	}
    }

  if (intl_identifier_casecmp (name1->info.name.original, name2->info.name.original) != 0)
    {
      return false;
    }


  if (!pt_datatypes_match (name1->data_type, name2->data_type))
    {
      return false;
    }

  return true;
}

/*
 * pt_find_name () - Looks for a name on a list
 *   return:
 *   parser(in):
 *   name(in):
 *   list(in):
 */
PT_NODE *
pt_find_name (PARSER_CONTEXT * parser, const PT_NODE * name, const PT_NODE * list)
{
  while (list)
    {
      if (pt_name_equal (parser, name, list))
	{
	  return (PT_NODE *) list;
	}
      list = list->next;
    }

  return NULL;
}

/*
 * pt_is_aggregate_function () -
 *   return: true in arg if node is a PT_FUNCTION
 * 	     node with a PT_MIN, PT_MAX, PT_SUM, PT_AVG, or PT_COUNT type
 *   parser(in):
 *   node(in):
 */
bool
pt_is_aggregate_function (PARSER_CONTEXT * parser, const PT_NODE * node)
{
  FUNC_CODE function_type;

  if (node->node_type == PT_FUNCTION)
    {
      function_type = node->info.function.function_type;
      if (!node->info.function.analytic.is_analytic
	  && (function_type == PT_MIN || function_type == PT_MAX || function_type == PT_SUM || function_type == PT_AVG
	      || function_type == PT_STDDEV || function_type == PT_STDDEV_POP || function_type == PT_STDDEV_SAMP
	      || function_type == PT_VARIANCE || function_type == PT_VAR_POP || function_type == PT_VAR_SAMP
	      || function_type == PT_GROUPBY_NUM || function_type == PT_COUNT || function_type == PT_COUNT_STAR
	      || function_type == PT_AGG_BIT_AND || function_type == PT_AGG_BIT_OR || function_type == PT_AGG_BIT_XOR
	      || function_type == PT_GROUP_CONCAT || function_type == PT_MEDIAN || function_type == PT_PERCENTILE_CONT
	      || function_type == PT_PERCENTILE_DISC || function_type == PT_CUME_DIST
	      || function_type == PT_PERCENT_RANK || function_type == PT_JSON_ARRAYAGG
	      || function_type == PT_JSON_OBJECTAGG))
	{
	  return true;
	}
    }

  return false;
}

/*
 * pt_is_analytic_function () -
 *   return: true in arg if node is an analytic function
 *   parser(in):
 *   node(in):
 */
bool
pt_is_analytic_function (PARSER_CONTEXT * parser, const PT_NODE * node)
{
  if (node != NULL && node->node_type == PT_FUNCTION && node->info.function.analytic.is_analytic)
    {
      return true;
    }
  else
    {
      return false;
    }
}

/*
 * pt_is_expr_wrapped_function () -
 *   return: true if node is a PT_FUNCTION node with which may be evaluated
 *	     like an expression
 *   parser(in): parser context
 *   node(in): PT_FUNTION node
 */
bool
pt_is_expr_wrapped_function (PARSER_CONTEXT * parser, const PT_NODE * node)
{
  return node->node_type == PT_FUNCTION && pt_is_expr_wrapped_fcode (node->info.function.function_type);
}

/*
 * pt_is_expr_wrapped_fcode () - whether a function is one the grammar wraps in an expression, which the client can
 *	evaluate
 *   return: true if so
 *   function_type(in): function code
 */
bool
pt_is_expr_wrapped_fcode (FUNC_CODE function_type)
{
  return (function_type == F_INSERT_SUBSTRING
	  || function_type == F_ELT
	  || function_type == F_JSON_ARRAY
	  || function_type == F_JSON_ARRAY_APPEND || function_type == F_JSON_ARRAY_INSERT
	  || function_type == F_JSON_CONTAINS || function_type == F_JSON_CONTAINS_PATH
	  || function_type == F_JSON_DEPTH
	  || function_type == F_JSON_EXTRACT
	  || function_type == F_JSON_GET_ALL_PATHS
	  || function_type == F_JSON_INSERT
	  || function_type == F_JSON_KEYS
	  || function_type == F_JSON_LENGTH
	  || function_type == F_JSON_MERGE || function_type == F_JSON_MERGE_PATCH
	  || function_type == F_JSON_OBJECT
	  || function_type == F_JSON_PRETTY
	  || function_type == F_JSON_QUOTE
	  || function_type == F_JSON_REMOVE
	  || function_type == F_JSON_REPLACE
	  || function_type == F_JSON_SEARCH
	  || function_type == F_JSON_SET
	  || function_type == F_JSON_TYPE || function_type == F_JSON_UNQUOTE || function_type == F_JSON_VALID
	  || function_type == F_REGEXP_COUNT || function_type == F_REGEXP_INSTR || function_type == F_REGEXP_LIKE
	  || function_type == F_REGEXP_REPLACE || function_type == F_REGEXP_SUBSTR);
}

/*
 * pt_is_json_function () -
 *   return: true if node is a json function
 *   parser(in): parser context
 *   node(in): PT_FUNTION node
 */
bool
pt_is_json_function (PARSER_CONTEXT * parser, const PT_NODE * node)
{
  FUNC_CODE function_type;

  if (node->node_type == PT_FUNCTION)
    {
      function_type = node->info.function.function_type;
      switch (function_type)
	{
	case F_JSON_ARRAY:
	case F_JSON_ARRAY_APPEND:
	case F_JSON_ARRAY_INSERT:
	case F_JSON_CONTAINS:
	case F_JSON_CONTAINS_PATH:
	case F_JSON_DEPTH:
	case F_JSON_EXTRACT:
	case F_JSON_GET_ALL_PATHS:
	case F_JSON_INSERT:
	case F_JSON_KEYS:
	case F_JSON_LENGTH:
	case F_JSON_MERGE:
	case F_JSON_MERGE_PATCH:
	case F_JSON_OBJECT:
	case F_JSON_PRETTY:
	case F_JSON_QUOTE:
	case F_JSON_REMOVE:
	case F_JSON_REPLACE:
	case F_JSON_SEARCH:
	case F_JSON_SET:
	case F_JSON_TYPE:
	case F_JSON_UNQUOTE:
	case F_JSON_VALID:
	case PT_JSON_ARRAYAGG:
	case PT_JSON_OBJECTAGG:
	  return true;
	default:
	  return false;
	}
    }

  return false;
}

/*
 * pt_find_spec_in_statement () - find the node spec in given statement
 *   return: the spec with same id as the name, or NULL
 *   parser(in):
 *   stmt(in):
 *   name(in):
 */
PT_NODE *
pt_find_spec_in_statement (PARSER_CONTEXT * parser, const PT_NODE * stmt, const PT_NODE * name)
{
  PT_NODE *spec = NULL;

  switch (stmt->node_type)
    {
    case PT_SPEC:
      spec = pt_find_spec (parser, stmt, name);
      break;

    case PT_DELETE:
      spec = pt_find_spec (parser, stmt->info.delete_.spec, name);
      if (spec == NULL)
	{
	  spec = pt_find_spec (parser, stmt->info.delete_.class_specs, name);
	}
      break;

    case PT_UPDATE:
      spec = pt_find_spec (parser, stmt->info.update.spec, name);
      if (spec == NULL)
	{
	  spec = pt_find_spec (parser, stmt->info.update.class_specs, name);
	}
      break;

    case PT_MERGE:
      spec = pt_find_spec (parser, stmt->info.merge.into, name);
      if (spec == NULL)
	{
	  spec = pt_find_spec (parser, stmt->info.merge.using_clause, name);
	}
      break;

    default:
      break;
    }

  return (PT_NODE *) spec;
}

/*
 * pt_find_spec () -
 *   return: the spec in the from list with same id as the name, or NULL
 *   parser(in):
 *   from(in):
 *   name(in):
 */
PT_NODE *
pt_find_spec (PARSER_CONTEXT * parser, const PT_NODE * from, const PT_NODE * name)
{
  while (from && from->info.spec.id != name->info.name.spec_id)
    {
      /* check for path-entities */
      if (from->info.spec.path_entities && pt_find_spec (parser, from->info.spec.path_entities, name))
	{
	  break;
	}
      from = from->next;
    }

  return (PT_NODE *) from;
}

/*
 * pt_find_aggregate_names - find names within select_stack
 *  returns: unmodified tree
 *  parser(in): parser context
 *  tree(in): tree to search into
 *  arg(in/out): a PT_AGG_NAME_INFO structure
 *  continue_walk(in/out): walk type
 *
 * NOTE: this function is called on an aggregate function or it's arguments
 * and it returns the maximum level within the stack that owns PT_NAMEs within
 * the called-on tree.
 */
PT_NODE *
pt_find_aggregate_names (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_AGG_NAME_INFO *info = (PT_AGG_NAME_INFO *) arg;
  PT_NODE *node = NULL, *select_stack;
  int level = 0;
  bool max_level_has_gby = false;

  switch (tree->node_type)
    {
    case PT_SELECT:
      *continue_walk = PT_LIST_WALK;
      break;

    case PT_DOT_:
      node = tree->info.dot.arg2;
      break;

    case PT_NAME:
      node = tree;
      break;

    default:
      break;
    }

  if (node == NULL || node->node_type != PT_NAME)
    {
      /* nothing to do */
      return tree;
    }
  else
    {
      info->name_count++;
    }

  select_stack = info->select_stack;
  while (select_stack != NULL)
    {
      PT_NODE *select = select_stack->info.pointer.node;

      if (select == NULL || select->node_type != PT_SELECT)
	{
	  PT_INTERNAL_ERROR (parser, "stack entry is not SELECT");
	  return tree;
	}

      if (level > info->max_level && pt_find_spec (parser, select->info.query.q.select.from, node))
	{
	  /* found! */
	  info->max_level = level;
	  max_level_has_gby = (select->info.query.q.select.group_by != NULL);
	}

      /* next stack level */
      select_stack = select_stack->next;
      level++;
    }

  /* Note: we need to deal with corelated queries when an aggregate function in the subquery contains arguments in
   * outer-level queries. For example: 'select (select sum(t1.i) from t2) from t1;' It should be evaluted over the
   * rows of the nearest outer level. */
  if (!max_level_has_gby)
    {
      info->max_level = level - 1;
    }

  return tree;
}

/*
 * pt_find_aggregate_functions_pre () - finds aggregate functions in a tree
 *  returns: unmodified tree
 *  parser(in): parser context
 *  tree(in): tree to search into
 *  arg(in/out): a PT_AGG_FIND_INFO structure
 *  continue_walk(in/out): walk type
 *
 * NOTE: this routine searches for aggregate functions that belong to the
 * SELECT statement at the base of the stack
 */
PT_NODE *
pt_find_aggregate_functions_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_AGG_FIND_INFO *info = (PT_AGG_FIND_INFO *) arg;
  PT_NODE *select_stack = info->select_stack;
  PT_NODE *stack_top = select_stack;

  if (tree == NULL)
    {
      /* nothing to do */
      return tree;
    }

  while (stack_top != NULL && stack_top->next != NULL)
    {
      stack_top = stack_top->next;
    }
  if (stack_top && stack_top->info.pointer.node && stack_top->info.pointer.node->node_type == PT_SELECT
      && stack_top->info.pointer.node->info.query.q.select.where == tree)
    {
      /* subqueries of WHERE clause will not be walked for this parent query; they must be treated separately as they
       * own any aggregates referring upper-level names */
      info->stop_on_subquery = true;
    }

  if (pt_is_aggregate_function (parser, tree))
    {
      if (tree->info.function.function_type == PT_COUNT_STAR || tree->info.function.function_type == PT_GROUPBY_NUM)
	{
	  /* found count(*), groupby_num() */
	  if (select_stack == NULL)
	    {
	      /* no spec stack, this was not called on a select */
	      info->out_of_context_count++;
	    }
	  else if (select_stack->next == NULL)
	    {
	      /* first level on spec stack, this function belongs to the callee statement */
	      info->base_count++;

	      if (tree->info.function.function_type == PT_COUNT_STAR)
		{
		  /* can't use count star in loose scan */
		  info->disable_loose_scan = true;
		}
	    }
	}
      else
	{
	  PT_AGG_NAME_INFO name_info;
	  name_info.select_stack = info->select_stack;
	  name_info.max_level = -1;
	  name_info.name_count = 0;

	  (void) parser_walk_tree (parser, tree->info.function.arg_list, pt_find_aggregate_names, &name_info,
				   pt_continue_walk, NULL);

	  if (name_info.max_level == 0)
	    {
	      /* only names from base SELECT were found */
	      info->base_count++;

	      if (tree->info.function.all_or_distinct == PT_ALL && tree->info.function.function_type != PT_MIN
		  && tree->info.function.function_type != PT_MAX)
		{
		  /* only DISTINCT allowed for functions other than MIN/MAX */
		  info->disable_loose_scan = true;
		}
	    }
	  else if (name_info.max_level < 0 && name_info.name_count > 0)
	    {
	      /* no names within stack limit were found */
	      info->out_of_context_count++;
	    }
	  else if (name_info.name_count == 0)
	    {
	      /* no names were found at all */
	      if (select_stack == NULL)
		{
		  info->out_of_context_count++;
		}
	      else if (select_stack->next == NULL)
		{
		  info->base_count++;

		  if (tree->info.function.all_or_distinct == PT_ALL && tree->info.function.function_type != PT_MIN
		      && tree->info.function.function_type != PT_MAX)
		    {
		      /* SUM (1) needs each row, as COUNT (*) does */
		      info->disable_loose_scan = true;
		    }
		}
	    }
	}
    }
  else if (tree->node_type == PT_SELECT)
    {
      PT_NODE *spec;

      /* we must evaluate nexts before pushing SELECT on stack */
      if (tree->next)
	{
	  (void) parser_walk_tree (parser, tree->next, pt_find_aggregate_functions_pre, info,
				   pt_find_aggregate_functions_post, info);
	  *continue_walk = PT_LEAF_WALK;
	}

      /* if we encountered a subquery while walking where clause, stop this walk and make subquery owner of all
       * aggregate functions that reference upper-level names */
      if (info->stop_on_subquery)
	{
	  PT_AGG_FIND_INFO sub_info;
	  sub_info.base_count = 0;
	  sub_info.out_of_context_count = 0;
	  sub_info.select_stack = NULL;
	  sub_info.stop_on_subquery = false;

	  (void) parser_walk_tree (parser, tree, pt_find_aggregate_functions_pre, &sub_info,
				   pt_find_aggregate_functions_post, &sub_info);

	  if (sub_info.out_of_context_count > 0)
	    {
	      /* mark as agg select; base_count > 0 case will be handled later on */
	      PT_SELECT_INFO_SET_FLAG (tree, PT_SELECT_INFO_HAS_AGG);
	    }

	  *continue_walk = PT_STOP_WALK;
	}

      /* don't get confused by uncorrelated, set-derived subqueries. */
      if (tree->info.query.correlation_level == 0 && (spec = tree->info.query.q.select.from)
	  && spec->info.spec.derived_table && spec->info.spec.derived_table_type == PT_IS_SET_EXPR)
	{
	  /* no need to dive into the uncorrelated, set-derived subqueries */
	  *continue_walk = PT_STOP_WALK;
	}

      /* stack push */
      info->select_stack = pt_pointer_stack_push (parser, info->select_stack, tree);
    }

  return tree;
}

/*
 * pt_find_aggregate_functions_post () - finds aggregate functions in a tree
 *  returns: unmodified tree
 *  parser(in): parser context
 *  tree(in): tree to search into
 *  arg(in/out): a PT_AGG_FIND_INFO structure
 *  continue_walk(in/out): walk type
 */
PT_NODE *
pt_find_aggregate_functions_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_AGG_FIND_INFO *info = (PT_AGG_FIND_INFO *) arg;

  if (tree->node_type == PT_SELECT)
    {
      info->select_stack = pt_pointer_stack_pop (parser, info->select_stack, NULL);
    }
  else
    {
      PT_NODE *stack_top = info->select_stack;

      while (stack_top != NULL && stack_top->next != NULL)
	{
	  stack_top = stack_top->next;
	}
      if (stack_top && stack_top->info.pointer.node && stack_top->info.pointer.node->node_type == PT_SELECT
	  && stack_top->info.pointer.node->info.query.q.select.where == tree)
	{
	  info->stop_on_subquery = false;
	}
    }

  /* nothing can stop us! */
  *continue_walk = PT_CONTINUE_WALK;

  return tree;
}

/*
 * pt_is_order_sensitive_agg_post () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_order_sensitive_agg_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *order_sensitive_agg = (bool *) arg;

  if (*order_sensitive_agg)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_group_concat () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): true if node is an analytic function node
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_group_concat (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_group_concat = (bool *) arg;

  if (tree && tree->node_type == PT_FUNCTION && tree->info.function.function_type == PT_GROUP_CONCAT)
    {
      *has_group_concat = true;
    }

  if (*has_group_concat)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else if (PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      *continue_walk = PT_LIST_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_order_sensitive_agg () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): true if node is an order-sensitive aggrigation function node
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_order_sensitive_agg (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_group_concat = (bool *) arg;

  if (tree && tree->node_type == PT_FUNCTION &&
      (tree->info.function.function_type == PT_GROUP_CONCAT
       || tree->info.function.function_type == PT_CUME_DIST
       || tree->info.function.function_type == PT_PERCENT_RANK
       || tree->info.function.function_type == PT_PERCENTILE_CONT
       || tree->info.function.function_type == PT_PERCENTILE_DISC
       || tree->info.function.function_type == F_SEQUENCE || pt_is_json_function (parser, tree)))
    {
      *has_group_concat = true;
    }

  if (*has_group_concat)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else if (PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      *continue_walk = PT_LIST_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_analytic_node_post () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_analytic_node_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_analytic = (bool *) arg;

  if (*has_analytic)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_analytic_node () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): true if node is an analytic function node
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_analytic_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_analytic = (bool *) arg;

  if (tree && tree->node_type == PT_FUNCTION && tree->info.function.analytic.is_analytic)
    {
      *has_analytic = true;
    }

  if (*has_analytic)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else if (PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      *continue_walk = PT_LIST_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_has_non_idx_sarg_coll_pre () - pre function for determining if a tree has
 *				     contains a node with a collation that
 *				     renders it unusable for key range/filter
 *   returns: input node
 *   parser(in): parser to use
 *   tree(in): tree node to analyze
 *   arg(out): integer, will be set to "1" if node is found unfit
 *   continue_walk(out): to be set to PT_STOP_WALK where necessary
 */
PT_NODE *
pt_has_non_idx_sarg_coll_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  int *mark = (int *) arg;

  assert (tree != NULL);
  assert (arg != NULL);
  assert (continue_walk != NULL);

  if (PT_HAS_COLLATION (tree->type_enum) && (tree->data_type != NULL))
    {
      int collation_id = tree->data_type->info.data_type.collation_id;
      LANG_COLLATION *lang_coll = lang_get_collation (collation_id);

      if (!lang_coll->options.allow_index_opt)
	{
	  *mark = 1;
	  *continue_walk = PT_STOP_WALK;
	}
    }

  return tree;
}

/*
 * pt_is_inst_or_orderby_num_node_post () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_inst_or_orderby_num_node_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_inst_orderby_num = (bool *) arg;

  if (*has_inst_orderby_num)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_inst_num_node_post () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_inst_num_node_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_inst_num = (bool *) arg;

  if (*has_inst_num)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_inst_num_node () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): true if node is an INST_NUM expression node
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_inst_num_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_inst_num = (bool *) arg;

  if (PT_IS_INSTNUM (tree))
    {
      *has_inst_num = true;
    }

  if (*has_inst_num)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else if (PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      *continue_walk = PT_LIST_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_inst_or_orderby_num_node () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): true if node is an INST_NUM or ORDERBY_NUM expression node
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_inst_or_orderby_num_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_inst_orderby_num = (bool *) arg;

  if (PT_IS_INSTNUM (tree) || PT_IS_ORDERBYNUM (tree))
    {
      *has_inst_orderby_num = true;
    }

  if (*has_inst_orderby_num)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else if (PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      *continue_walk = PT_LIST_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_inst_or_inst_num_node () -
 *   return:
 *   parser(in):
 *   tree(in):
 *   arg(in/out): true if node is an INST_NUM or ORDERBY_NUM or GROUPBY_NUM expression node
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_inst_or_inst_num_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *has_inst_orderby_num = (bool *) arg;

  if (PT_IS_INSTNUM (tree) || PT_IS_ORDERBYNUM (tree) || PT_IS_GROUPBYNUM (tree))
    {
      *has_inst_orderby_num = true;
    }

  if (*has_inst_orderby_num)
    {
      *continue_walk = PT_STOP_WALK;
    }
  else if (PT_IS_QUERY_NODE_TYPE (tree->node_type))
    {
      *continue_walk = PT_LIST_WALK;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return tree;
}

/*
 * pt_is_method_call_node () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out): true if node is a method call node
 *   continue_walk(in/out):
 */
PT_NODE *
pt_is_method_call_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *is_method_call = (bool *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (tree != NULL && tree->node_type == PT_METHOD_CALL)
    {
      *is_method_call = true;
      *continue_walk = PT_STOP_WALK;
    }

  return tree;
}

/*
 * pt_is_ddl_node_type () - test whether a statement type is DDL
 *   return:
 *   node_type(in):
 */
bool
pt_is_ddl_node_type (PT_NODE_TYPE node_type)
{
  switch (node_type)
    {
    case PT_ALTER:
    case PT_ALTER_INDEX:
    case PT_ALTER_SERIAL:
    case PT_ALTER_STORED_PROCEDURE:
    case PT_ALTER_TRIGGER:
    case PT_ALTER_USER:
    case PT_ALTER_PACKAGE:
    case PT_CREATE_ENTITY:
    case PT_CREATE_INDEX:
    case PT_CREATE_SERIAL:
    case PT_CREATE_STORED_PROCEDURE:
    case PT_CREATE_TRIGGER:
    case PT_CREATE_USER:
    case PT_CREATE_PACKAGE:
    case PT_DROP:
    case PT_DROP_INDEX:
    case PT_DROP_SERIAL:
    case PT_DROP_STORED_PROCEDURE:
    case PT_DROP_TRIGGER:
    case PT_DROP_USER:
    case PT_DROP_PACKAGE:
    case PT_GRANT:
    case PT_RENAME:
    case PT_REVOKE:
    case PT_REMOVE_TRIGGER:
    case PT_RENAME_TRIGGER:
    case PT_UPDATE_STATS:
      /* TODO: check it  */
    case PT_CREATE_SERVER:
    case PT_DROP_SERVER:
    case PT_RENAME_SERVER:
    case PT_ALTER_SERVER:
    case PT_TRUNCATE:
    case PT_ALTER_SYNONYM:
    case PT_CREATE_SYNONYM:
    case PT_DROP_SYNONYM:
    case PT_RENAME_SYNONYM:
    case PT_ALTER_SENSITIVITY_LABEL:
    case PT_CREATE_SENSITIVITY_LABEL:
    case PT_DROP_SENSITIVITY_LABEL:
      return true;
    default:
      return false;
    }
}

/*
 * pt_is_ddl_statement () - test PT_NODE statement types,
 * 			    without exposing internals
 *   return:
 *   node(in):
 */
int
pt_is_ddl_statement (const PT_NODE * node)
{
  return node != NULL && pt_is_ddl_node_type (node->node_type);
}

/*
 * pt_is_method_call () -
 *   return:
 *   node(in/out):
 */
int
pt_is_method_call (PT_NODE * node)
{
  if (node == NULL)
    {
      return false;
    }

  node = pt_get_end_path_node (node);
  return (PT_IS_METHOD (node));
}

/*
 * pt_is_attr () -
 *   return:
 *   node(in/out):
 */
int
pt_is_attr (PT_NODE * node)
{
  if (node == NULL)
    {
      return false;
    }

  node = pt_get_end_path_node (node);

  if (node->node_type == PT_NAME)
    {
      if (node->info.name.meta_class == PT_NORMAL || node->info.name.meta_class == PT_SHARED
	  || node->info.name.meta_class == PT_OID_ATTR || node->info.name.meta_class == PT_VID_ATTR)
	{
	  return true;
	}
    }
  return false;
}

/*
 * pt_is_function_index_expression () - check for function index expression
 *   return: true if function index expression, false otherwise
 *   node(in/out): PT_EXPR node
 */
int
pt_is_function_index_expression (PT_NODE * node)
{
  if (node == NULL || node->node_type != PT_EXPR)
    {
      return false;
    }

  if (!PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_FUNCTION_INDEX))
    {
      return false;
    }

  return true;
}

/*
 * pt_is_pseudocolumn_node() -
 *    return:
 *  tree(in/out):
 *  arg(in/out):
 *  continue_walk(in/out):
 */
PT_NODE *
pt_is_pseudocolumn_node (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  int *found = (int *) arg;

  if (tree->node_type == PT_EXPR)
    {
      if (tree->info.expr.op == PT_LEVEL || tree->info.expr.op == PT_CONNECT_BY_ISLEAF
	  || tree->info.expr.op == PT_CONNECT_BY_ISCYCLE)
	{
	  *found = 1;
	  *continue_walk = PT_STOP_WALK;
	}
    }

  return tree;
}

/*
 * pt_routine_call_arg_list () - CBRD-25824: the arguments of a call of a stored routine or method, which carries no
 *				 compatibility flags of its own: a PT_GENERIC function while parsing, a stored routine
 *				 call after the names are bound
 *   return: the argument list, or NULL when node is not such a call
 *   node(in):
 */
static PT_NODE *
pt_routine_call_arg_list (PT_NODE * node)
{
  if (node->node_type == PT_FUNCTION && node->info.function.function_type == PT_GENERIC)
    {
      return node->info.function.arg_list;
    }

  if (PT_IS_SP (node))
    {
      return node->info.method_call.arg_list;
    }

  return NULL;
}

/*
 * pt_instnum_compatibility_of_arg () - flag expr with the inst_num() compatibility of one of its arguments, and of the
 *					arguments of a routine call there, as in sp (ROWNUM) = 1 OR a = 20
 *   return:
 *   expr(in/out):
 *   arg(in):
 */
static void
pt_instnum_compatibility_of_arg (PT_NODE * expr, PT_NODE * arg)
{
  PT_NODE *call_arg;

  if (COMPATIBLE_WITH_INSTNUM (arg))
    {
      PT_EXPR_INFO_SET_FLAG (expr, PT_EXPR_INFO_INSTNUM_C);
    }
  if (NOT_COMPATIBLE_WITH_INSTNUM (arg))
    {
      PT_EXPR_INFO_SET_FLAG (expr, PT_EXPR_INFO_INSTNUM_NC);
    }

  for (call_arg = pt_routine_call_arg_list (arg); call_arg != NULL; call_arg = call_arg->next)
    {
      pt_instnum_compatibility_of_arg (expr, call_arg);
    }
}

/*
 * pt_groupbynum_compatibility_of_arg () - flag expr with the groupby_num() compatibility of one of its arguments, and
 *					    of the arguments of a routine call there
 *   return:
 *   expr(in/out):
 *   arg(in):
 */
static void
pt_groupbynum_compatibility_of_arg (PT_NODE * expr, PT_NODE * arg)
{
  PT_NODE *call_arg;

  if (COMPATIBLE_WITH_GROUPBYNUM (arg))
    {
      PT_EXPR_INFO_SET_FLAG (expr, PT_EXPR_INFO_GROUPBYNUM_C);
    }
  if (NOT_COMPATIBLE_WITH_GROUPBYNUM (arg))
    {
      PT_EXPR_INFO_SET_FLAG (expr, PT_EXPR_INFO_GROUPBYNUM_NC);
    }

  for (call_arg = pt_routine_call_arg_list (arg); call_arg != NULL; call_arg = call_arg->next)
    {
      pt_groupbynum_compatibility_of_arg (expr, call_arg);
    }
}

/*
 * pt_instnum_compatibility () -
 *   return:
 *   expr(in/out):
 */
int
pt_instnum_compatibility (PT_NODE * expr)
{
  PT_NODE *arg1 = NULL, *arg2 = NULL, *arg3 = NULL;

  if (expr->node_type != PT_EXPR)
    {
      return true;
    }

  /* attr and subquery is not compatible with inst_num() */

  if (expr->info.expr.op != PT_IF)
    {
      arg1 = expr->info.expr.arg1;
      if (arg1)
	{
	  pt_instnum_compatibility_of_arg (expr, arg1);
	}
    }

  arg2 = expr->info.expr.arg2;
  if (arg2)
    {
      pt_instnum_compatibility_of_arg (expr, arg2);
    }

  if (expr->info.expr.op != PT_CASE && expr->info.expr.op != PT_DECODE)
    {
      arg3 = expr->info.expr.arg3;
      if (arg3)
	{
	  pt_instnum_compatibility_of_arg (expr, arg3);
	}
    }

  switch (expr->info.expr.op)
    {
    case PT_AND:
      /* AND hides inst_num() compatibility */
      return true;
    case PT_IS_NULL:
    case PT_IS_NOT_NULL:
    case PT_EXISTS:
    case PT_ASSIGN:
    case PT_IFNULL:
      /* those operator cannot have inst_num() */
      PT_EXPR_INFO_SET_FLAG (expr, PT_EXPR_INFO_INSTNUM_NC);
      break;
    default:
      break;
    }

  /* detect semantic error in pt_semantic_check_local */
  if (PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_INSTNUM_NC))
    {
      if (expr->info.expr.op != PT_IF)
	{
	  if (arg1 && pt_is_instnum (arg1))
	    {
	      PT_EXPR_INFO_SET_FLAG (arg1, PT_EXPR_INFO_INSTNUM_NC);
	    }
	}
      if (arg2 && pt_is_instnum (arg2))
	{
	  PT_EXPR_INFO_SET_FLAG (arg2, PT_EXPR_INFO_INSTNUM_NC);
	}
      if (expr->info.expr.op != PT_CASE && expr->info.expr.op != PT_DECODE)
	{
	  if (arg3 && pt_is_instnum (arg3))
	    {
	      PT_EXPR_INFO_SET_FLAG (arg3, PT_EXPR_INFO_INSTNUM_NC);
	    }
	}
    }

  /* expression is not compatible with inst_num() */
  if (PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_INSTNUM_C) && PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_INSTNUM_NC))
    {
      /* to prevent repeated error */
      PT_EXPR_INFO_CLEAR_FLAG (expr, PT_EXPR_INFO_INSTNUM_C);
      return false;
    }

  return true;
}

/*
 * pt_groupbynum_compatibility () -
 *   return:
 *   expr(in):
 */
int
pt_groupbynum_compatibility (PT_NODE * expr)
{
  PT_NODE *arg1, *arg2, *arg3;

  if (expr->node_type != PT_EXPR)
    {
      return true;
    }

  /* attr and subquery is not compatible with groupby_num() */
  arg1 = expr->info.expr.arg1;
  if (arg1)
    {
      pt_groupbynum_compatibility_of_arg (expr, arg1);
    }

  arg2 = expr->info.expr.arg2;
  if (arg2)
    {
      pt_groupbynum_compatibility_of_arg (expr, arg2);
    }

  arg3 = expr->info.expr.arg3;
  if (arg3)
    {
      pt_groupbynum_compatibility_of_arg (expr, arg3);
    }

  switch (expr->info.expr.op)
    {
    case PT_AND:
      /* AND hides groupby_num() compatibility */
      return true;
    case PT_IS_NULL:
    case PT_IS_NOT_NULL:
    case PT_EXISTS:
    case PT_ASSIGN:
      /* those operator cannot have groupby_num() */
      PT_EXPR_INFO_SET_FLAG (expr, PT_EXPR_INFO_GROUPBYNUM_NC);
      break;
    default:
      break;
    }

  /* expression is not compatible with groupby_num() */
  if (PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_GROUPBYNUM_C)
      && PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_GROUPBYNUM_NC))
    {
      /* to prevent repeated error */
      PT_EXPR_INFO_CLEAR_FLAG (expr, PT_EXPR_INFO_GROUPBYNUM_C);
      return false;
    }

  return true;
}

/*
 * pt_check_instnum_pre () - Identify if the expression tree has inst_num()
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_check_instnum_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (node->node_type == PT_SELECT)
    {
      /* not in the subquery, but in the nodes after it: a stop here skipped the next list of the subquery too */
      *continue_walk = PT_LIST_WALK;
    }

  return node;
}

/*
 * pt_check_instnum_post () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_check_instnum_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *inst_num = (bool *) arg;

  if (node->node_type == PT_EXPR && (node->info.expr.op == PT_INST_NUM || node->info.expr.op == PT_ROWNUM))
    {
      *inst_num = true;
    }

  if (node->node_type == PT_SELECT)
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return node;
}

/*
 * pt_check_groupbynum_pre () - Identify if the expression has groupby_num()
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_check_groupbynum_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (node->node_type == PT_SELECT)
    {
      /* not in the subquery, but in the nodes after it: a stop here skipped the next list of the subquery too */
      *continue_walk = PT_LIST_WALK;
    }

  return node;
}

/*
 * pt_check_groupbynum_post () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_check_groupbynum_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *grby_num = (bool *) arg;

  if (node->node_type == PT_FUNCTION && node->info.function.function_type == PT_GROUPBY_NUM)
    {
      *grby_num = true;
    }

  if (node->node_type == PT_SELECT)
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return node;
}

/*
 * pt_check_orderbynum_pre () - Identify if the expression has orderby_num()
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_check_orderbynum_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (node->node_type == PT_SELECT)
    {
      /* not in the subquery, but in the nodes after it: a stop here skipped the next list of the subquery too */
      *continue_walk = PT_LIST_WALK;
    }

  return node;
}

/*
 * pt_check_orderbynum_post () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_check_orderbynum_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *ordby_num = (bool *) arg;

  if (node->node_type == PT_EXPR && node->info.expr.op == PT_ORDERBY_NUM)
    {
      *ordby_num = true;
    }

  if (node->node_type == PT_SELECT)
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  return node;
}

/*
 * pt_check_subquery_pre () - Identify if the expression has sub query
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_check_subquery_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (PT_IS_QUERY_NODE_TYPE (node->node_type))
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * pt_check_subquery_post () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out):
 *   continue_walk(in/out):
 */
PT_NODE *
pt_check_subquery_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *has_subquery = (bool *) arg;

  /* a UNION / DIFFERENCE / INTERSECTION subquery is one query node too; PT_SELECT alone would let
   * 'x IN (SELECT ... UNION SELECT ...)' pass undetected */
  if (PT_IS_QUERY_NODE_TYPE (node->node_type))
    {
      if (node->info.query.is_subquery == PT_IS_SUBQUERY)
	{
	  *has_subquery = true;
	}
      else
	{
	  *continue_walk = PT_CONTINUE_WALK;
	}
    }

  return node;
}

/*
 * pt_expr_disallow_op_pre () - looks if the expression op is in the list
 *				  given as argument and throws an error if
 *				  found
 *
 * return: node
 * parser(in):
 * node(in):
 * arg(in): integer list with forbidden operators. arg[0] keeps the number of
 *	    operators
 * continue_wals (in/out):
 */
PT_NODE *
pt_expr_disallow_op_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *op_list = (int *) arg;
  int i;

  if (*continue_walk == PT_STOP_WALK)
    {
      return node;
    }
  else if (PT_IS_QUERY_NODE_TYPE (node->node_type))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  if (!PT_IS_EXPR_NODE (node))
    {
      return node;
    }

  assert (op_list != NULL);

  for (i = 1; i <= op_list[0]; i++)
    {
      if (op_list[i] == node->info.expr.op)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_ALLOWED_HERE,
		      pt_show_binopcode (node->info.expr.op));
	}
    }
  return node;
}

/*
 * pt_expr_disallow_op_except_agg () - looks if the expression op is in the list
 *				       given as argument and throws an error if
 *				       found except aggregate function
 *
 * return: node
 * parser(in):
 * node(in):
 * arg(in): integer list with forbidden operators. arg[0] keeps the number of
 *	    operators
 * continue_wals (in/out):
 */
PT_NODE *
pt_expr_disallow_op_except_agg (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *op_list = (int *) arg;
  int i;

  if (*continue_walk == PT_STOP_WALK)
    {
      return node;
    }
  else if (PT_IS_QUERY_NODE_TYPE (node->node_type) || pt_is_aggregate_function (parser, node))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  else
    {
      *continue_walk = PT_CONTINUE_WALK;
    }

  if (!PT_IS_EXPR_NODE (node))
    {
      return node;
    }

  assert (op_list != NULL);

  for (i = 1; i <= op_list[0]; i++)
    {
      if (op_list[i] == node->info.expr.op)
	{
	  PT_ERRORmf (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_NOT_ALLOWED_HERE,
		      pt_show_binopcode (node->info.expr.op));
	}
    }
  return node;
}

/*
 * pt_check_level_expr () - check if expression can be reduced to "LEVEL <= x
 *			    AND ..." or to "LEVEL >= x AND ...".
 *
 * parser(in): PARSER_CONTEXT
 * expr(in): expression PT_NODE
 * has_greater(out): can be reduced to LEVEL >= x
 * has_lesser(out): can be reduced to LEVEL <= x
 *
 * NOTE: this was originally designed to check connect by clause in order to
 *	 determine if cycles can be allowed or if we risk to generate infinite
 *	 loops
 */
void
pt_check_level_expr (PARSER_CONTEXT * parser, PT_NODE * expr, bool * has_greater, bool * has_lesser)
{
  bool has_greater_1;
  bool has_lesser_1;
  bool has_greater_2;
  bool has_lesser_2;
  int op;
  PT_NODE *arg1;
  PT_NODE *arg2;

  *has_greater = 0;
  *has_lesser = 0;

  if (!expr)
    {
      return;
    }
  if (!PT_IS_EXPR_NODE (expr))
    {
      return;
    }

  op = expr->info.expr.op;
  arg1 = expr->info.expr.arg1;
  arg2 = expr->info.expr.arg2;
  switch (expr->info.expr.op)
    {
    case PT_NOT:
      /* NOT greater => lesser */
      /* NOT lesser => greater */
      pt_check_level_expr (parser, arg1, &has_greater_1, &has_lesser_1);
      *has_greater = has_lesser_1;
      *has_lesser = has_greater_1;
      break;
    case PT_OR:
      /* the OR EXPR will have as result a lesser value or a greater value for LEVEL if both branches have lesser,
       * respective greater values for LEVEL */
      pt_check_level_expr (parser, arg1, &has_greater_1, &has_lesser_1);
      pt_check_level_expr (parser, arg2, &has_greater_2, &has_lesser_2);
      *has_greater = has_greater_1 && has_greater_2;
      *has_lesser = has_lesser_1 && has_lesser_2;
      break;
    case PT_AND:
      /* the AND EXPR will have as result a lesser value or a greater value for LEVEL if any branch has a lesser,
       * respective a greater value for LEVEL */
      pt_check_level_expr (parser, arg1, &has_greater_1, &has_lesser_1);
      pt_check_level_expr (parser, arg2, &has_greater_2, &has_lesser_2);
      *has_greater = has_greater_1 || has_greater_2;
      *has_lesser = has_lesser_1 || has_lesser_2;
      break;
    case PT_EQ:
    case PT_LT:
    case PT_GT:
    case PT_LE:
    case PT_GE:
      {
	bool lhs_level = PT_IS_EXPR_NODE (arg1) && arg1->info.expr.op == PT_LEVEL;
	bool rhs_level = PT_IS_EXPR_NODE (arg2) && arg2->info.expr.op == PT_LEVEL;
	if ((lhs_level && rhs_level) || (!lhs_level && !rhs_level))
	  {
	    /* leave both has_greater and has_lesser as false */
	    return;
	  }
	if (op == PT_EQ)
	  {
	    *has_lesser = true;
	    *has_greater = true;
	  }
	else if (op == PT_GE || op == PT_GT)
	  {
	    if (lhs_level)
	      {
		*has_greater = true;
	      }
	    else
	      {
		*has_lesser = true;
	      }
	  }
	else if (op == PT_LE || op == PT_LT)
	  {
	    if (lhs_level)
	      {
		*has_lesser = true;
	      }
	    else
	      {
		*has_greater = true;
	      }
	  }
      }
      break;
    case PT_BETWEEN:
    case PT_RANGE:
    case PT_EQ_SOME:
    case PT_IS_IN:
      if (PT_IS_EXPR_NODE (arg1) && arg1->info.expr.op == PT_LEVEL)
	{
	  *has_lesser = true;
	  *has_greater = true;
	}
      break;
    default:
      /* leave both has_greater and has_lesser as false */
      break;
    }
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_arg1_part () - returns arg1 for union, intersection or difference
 *   return:
 *   node(in):
 */
PT_NODE *
pt_arg1_part (const PT_NODE * node)
{
  if (node && (node->node_type == PT_INTERSECTION || node->node_type == PT_DIFFERENCE || node->node_type == PT_UNION))
    {
      return node->info.query.q.union_.arg1;
    }

  return NULL;
}

/*
 * pt_arg2_part () - returns arg2 for union, intersection or difference
 *   return:
 *   node(in):
 */
PT_NODE *
pt_arg2_part (const PT_NODE * node)
{
  if (node && (node->node_type == PT_INTERSECTION || node->node_type == PT_DIFFERENCE || node->node_type == PT_UNION))
    {
      return node->info.query.q.union_.arg2;
    }

  return NULL;
}

/*
 * pt_select_list_part () - returns select list from select statement
 *   return:
 *   node(in):
 */
PT_NODE *
pt_select_list_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_SELECT)
    {
      return node->info.query.q.select.list;
    }

  return NULL;
}
#endif

/*
 * pt_from_list_part () - returns from list from select statement
 *   return:
 *   node(in):
 */
PT_NODE *
pt_from_list_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_SELECT)
    {
      return node->info.query.q.select.from;
    }

  return NULL;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_where_part () - returns where part from select statement
 *   return:
 *   node(in):
 */
PT_NODE *
pt_where_part (const PT_NODE * node)
{
  if (node)
    {
      if (node->node_type == PT_SELECT)
	{
	  return node->info.query.q.select.where;
	}

      if (node->node_type == PT_UPDATE)
	{
	  return node->info.update.search_cond;
	}

      if (node->node_type == PT_DELETE)
	{
	  return node->info.delete_.search_cond;
	}
    }

  return NULL;
}

/*
 * pt_order_by_part () - returns order by part from select statement
 *   return:
 *   node(in):
 */
PT_NODE *
pt_order_by_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_SELECT)
    {
      return node->info.query.order_by;
    }

  return NULL;
}

/*
 * pt_group_by_part () - returns group by part from select statement
 *   return:
 *   node(in):
 */
PT_NODE *
pt_group_by_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_SELECT)
    {
      return node->info.query.q.select.group_by;
    }

  return NULL;
}

/*
 * pt_having_part () - returns having part from select statement
 *   return:
 *   node(in):
 */
PT_NODE *
pt_having_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_SELECT)
    {
      return node->info.query.q.select.having;
    }

  return NULL;
}
#endif

/*
 * pt_from_entity_part () - Returns first entity name of from list node
 *   return:
 *   node(in):
 */
PT_NODE *
pt_from_entity_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_SPEC)
    {
      return node->info.spec.entity_name;
    }

  return NULL;
}

/*
 * pt_left_part () - returns arg1 for PT_DOT_ and PT_EXPR
 *   return:
 *   node(in):
 */
PT_NODE *
pt_left_part (const PT_NODE * node)
{
  if (node == NULL)
    {
      return NULL;
    }
  if (node->node_type == PT_EXPR)
    {
      return node->info.expr.arg1;
    }
  if (node->node_type == PT_DOT_)
    {
      return node->info.dot.arg1;
    }
  return NULL;
}

/*
 * pt_right_part () - returns arg2 for PT_DOT_ and PT_EXPR
 *   return:
 *   node(in):
 */
PT_NODE *
pt_right_part (const PT_NODE * node)
{
  if (node == NULL)
    {
      return NULL;
    }
  if (node->node_type == PT_EXPR)
    {
      return node->info.expr.arg2;
    }
  if (node->node_type == PT_DOT_)
    {
      return node->info.dot.arg2;
    }
  return NULL;
}

/*
 * pt_eq_right_part () - returns the right part of an equality term: arg2 of '=', or the bound of a RANGE of one
 *			 equality range, which the optimizer takes as '=' (qo_is_equi_join_term (), expr_is_mergable ())
 *   return:
 *   node(in):
 */
PT_NODE *
pt_eq_right_part (const PT_NODE * node)
{
  PT_NODE *right = pt_right_part (node);

  if (right != NULL && node->node_type == PT_EXPR && node->info.expr.op == PT_RANGE)
    {
      assert (right->or_next == NULL && PT_IS_EXPR_NODE_WITH_OPERATOR (right, PT_BETWEEN_EQ_NA));
      right = right->info.expr.arg1;
    }

  return right;
}

/*
 * pt_get_end_path_node () -
 *   return: the original name node at the end of a path expression
 *   node(in):
 */
PT_NODE *
pt_get_end_path_node (PT_NODE * node)
{
  while (node != NULL && node->node_type == PT_DOT_)
    {
      node = node->info.dot.arg2;
    }
  return node;
}

/*
 * pt_where_rejects_column_null () - true if some conjunct of the CNF WHERE list already rejects NULL
 *     values of the given column, mirroring the criteria qo_fold_is_and_not_null () uses to fold a
 *     user-written "col IS NOT NULL" away: a single-predicate term (no or_next) of the WHERE location
 *     whose first argument or right-hand side is that column, with a comparison operator that cannot be true
 *     on a NULL operand (qo_check_nullable_op ()).
 *   return: bool
 *   parser(in): context
 *   where(in): CNF WHERE list
 *   column(in): PT_NAME node of the column to prove non-NULL
 *   skip_subquery_terms(in): true to ignore conjuncts holding a subquery, for a caller that rewrites
 *     those away: "x NOT IN (...) rejects a NULL x" holds only while it is still a NOT IN.
 */
bool
pt_where_rejects_column_null (PARSER_CONTEXT * parser, PT_NODE * where, PT_NODE * column, bool skip_subquery_terms)
{
  PT_NODE *term, *term_prior;
  bool has_subquery;

  for (term = where; term != NULL; term = term->next)
    {
      if (term->node_type != PT_EXPR || term->or_next != NULL || term->info.expr.location != 0)
	{
	  /* not a single-predicate conjunct of the WHERE proper: an OR-ed predicate
	   * can still accept a NULL of the column through its other disjuncts */
	  continue;
	}

      if (!pt_is_comp_op (term->info.expr.op) || qo_check_nullable_op (term))
	{
	  /* not a comparison, or one that can be true on a NULL operand */
	  continue;
	}

      if (pt_term_has_inst_num (parser, term))
	{
	  /* it rejects the NULL only after the row was numbered */
	  continue;
	}

      if (skip_subquery_terms)
	{
	  PT_NODE *save_next = term->next;

	  /* this conjunct alone: the walk would otherwise run on through its siblings */
	  term->next = NULL;
	  has_subquery = false;
	  (void) parser_walk_tree (parser, term, pt_check_subquery_pre, NULL, pt_check_subquery_post, &has_subquery);
	  term->next = save_next;

	  if (has_subquery)
	    {
	      continue;
	    }
	}

      term_prior = pt_get_first_arg_ignore_prior (term);
      if ((term_prior != NULL && pt_check_path_eq (parser, column, term_prior) == 0)
	  || (term->info.expr.arg2 != NULL && pt_check_path_eq (parser, column, term->info.expr.arg2) == 0))
	{
	  /* a NULL column value makes this conjunct UNKNOWN, so the row cannot qualify */
	  return true;
	}
    }

  return false;
}

/*
 * pt_get_first_arg_ignore_prior () -
 *   return: the first argument of an expression node; if the argument is
 *           PRIOR (arg) then PRIOR's argument is returned instead
 *   node(in):
 * Note: Also see the related PT_IS_EXPR_WITH_PRIOR_ARG macro.
 */
PT_NODE *
pt_get_first_arg_ignore_prior (PT_NODE * node)
{
  PT_NODE *arg1 = NULL;

  assert (PT_IS_EXPR_NODE (node));

  if (!PT_IS_EXPR_NODE (node))
    {
      return NULL;
    }

  arg1 = node->info.expr.arg1;
  if (PT_IS_EXPR_NODE_WITH_OPERATOR (arg1, PT_PRIOR))
    {
      arg1 = arg1->info.expr.arg1;
    }
  /* Although semantically valid, PRIOR(PRIOR(expr)) is not allowed at runtime so this combination is restricted during
   * parsing. See the parser rule for PRIOR for details. */
  assert (!PT_IS_EXPR_NODE_WITH_OPERATOR (arg1, PT_PRIOR));

  return arg1;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_operator_part () - returns operator for PT_EXPR
 *   return:
 *   node(in):
 */
int
pt_operator_part (const PT_NODE * node)
{
  if (node)
    {
      if (node->node_type == PT_EXPR)
	{
	  return node->info.expr.op;
	}
    }

  return 0;
}
#endif

/*
 * pt_class_part () -
 *   return:
 *   node(in):
 */
PT_NODE *
pt_class_part (const PT_NODE * node)
{
  if (node)
    {
      if (node->node_type == PT_UPDATE)
	{
	  return node->info.update.spec;
	}

      if (node->node_type == PT_DELETE)
	{
	  return node->info.delete_.spec;
	}

      if (node->node_type == PT_INSERT)
	{
	  return node->info.insert.spec;
	}

      if (node->node_type == PT_SELECT)
	{
	  return node->info.query.q.select.from;
	}
    }

  return NULL;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_class_names_part () -
 *   return:
 *   node(in):
 */
PT_NODE *
pt_class_names_part (const PT_NODE * node)
{
  PT_NODE *temp;

  temp = pt_class_part (node);
  if (temp)
    {
      node = temp;
    }

  if (node && node->node_type == PT_SPEC)
    {
      return node->info.spec.flat_entity_list;
    }

  return NULL;
}

/*
 * pt_assignments_part () -
 *   return:
 *   node(in):
 */
PT_NODE *
pt_assignments_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_UPDATE)
    {
      return node->info.update.assignment;
    }

  return NULL;
}
#endif

/*
 * pt_attrs_part () -
 *   return:
 *   node(in):
 */
PT_NODE *
pt_attrs_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_INSERT)
    {
      return node->info.insert.attr_list;
    }

  return NULL;
}

/*
 * pt_values_part () -
 *   return:
 *   node(in):
 */
PT_NODE *
pt_values_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_INSERT
      && (node->info.insert.value_clauses->info.node_list.list_type != PT_IS_SUBQUERY))
    {
      return node->info.insert.value_clauses;
    }

  return NULL;
}

/*
 * pt_get_subquery_of_insert_select () -
 *   return:
 *   node(in):
 */
PT_NODE *
pt_get_subquery_of_insert_select (const PT_NODE * node)
{
  PT_NODE *ptr_values = NULL;
  PT_NODE *ptr_subquery = NULL;

  if (node == NULL || node->node_type != PT_INSERT)
    {
      return NULL;
    }

  ptr_values = node->info.insert.value_clauses;
  assert (ptr_values != NULL);
  assert (ptr_values->node_type == PT_NODE_LIST);

  if (ptr_values->info.node_list.list_type != PT_IS_SUBQUERY)
    {
      return NULL;
    }

  assert (ptr_values->next == NULL);
  ptr_subquery = ptr_values->info.node_list.list;
  assert (PT_IS_QUERY (ptr_subquery));
  assert (ptr_subquery->next == NULL);

  return ptr_subquery;
}

/*
 * pt_string_part () -
 *   return:
 *   node(in):
 */
const char *
pt_string_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_NAME)
    {
      return node->info.name.original;
    }

  return NULL;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_qualifier_part () -
 *   return:
 *   node(in):
 */
const char *
pt_qualifier_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_NAME)
    {
      return node->info.name.resolved;
    }

  return NULL;
}

/*
 * pt_object_part () -
 *   return:
 *   node(in):
 */
void *
pt_object_part (const PT_NODE * node)
{
  if (node && node->node_type == PT_NAME)
    {
      return node->info.name.db_object;
    }

  return NULL;
}
#endif

/*
 * pt_must_be_filtering () - Finds expressions that are incompatible with
 *     executing joins before a hierarchical query (connect by). If such
 *     expressions are found the predicate must be executed after connect by
 *     (it is a filtering predicate, not a join predicate).
 *     In addition, it figures out if the predicate refers to only one spec_id
 *     or more. This is needed to correctly classify the predicate as a join
 *     predicate.
 */
static PT_NODE *
pt_must_be_filtering (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  MUST_BE_FILTERING_INFO *info = (MUST_BE_FILTERING_INFO *) arg;

  if (info->must_be_filtering)
    {
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  if (PT_IS_QUERY (node))
    {
      info->must_be_filtering = true;
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  if (PT_IS_NAME_NODE (node))
    {
      if (node->info.name.spec_id != 0 && node->info.name.correlation_level == 0)
	{
	  if (info->first_spec_id == 0)
	    {
	      info->first_spec_id = node->info.name.spec_id;
	    }
	  else if (info->first_spec_id != node->info.name.spec_id)
	    {
	      info->has_second_spec_id = true;
	    }
	}
      *continue_walk = PT_CONTINUE_WALK;
      return node;
    }

  if (PT_IS_EXPR_NODE (node)
      && (PT_IS_SERIAL (node->info.expr.op) || PT_IS_NUMBERING_AFTER_EXECUTION (node->info.expr.op)
	  || PT_REQUIRES_HIERARCHICAL_QUERY (node->info.expr.op)))
    {
      info->must_be_filtering = true;
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  *continue_walk = PT_CONTINUE_WALK;

  return node;
}

/*
 * pt_is_filtering_predicate ()
 *   return: Whether the given predicate is to be executed as filtering after
 *           the hierarchical query or as a join predicate before the
 *           hierarchical query.
 */
static bool
pt_is_filtering_predicate (PARSER_CONTEXT * parser, PT_NODE * predicate)
{
  MUST_BE_FILTERING_INFO info;

  info.must_be_filtering = false;
  info.first_spec_id = 0;
  info.has_second_spec_id = false;

  parser_walk_tree (parser, predicate, pt_must_be_filtering, &info, NULL, NULL);

  if (!info.has_second_spec_id)
    {
      /* It's not a join predicate as it has references to one spec only. */
      return true;
    }
  else
    {
      /* It references more than one spec (like a join predicate), but we consider it to be a filtering predicate if it
       * contains certain expressions. */
      return info.must_be_filtering;
    }
}

/*
 * pt_is_filtering_skip_and_or () Checks for the existence of at least a
 *   filtering predicate in a tree of predicates.
 */
static PT_NODE *
pt_is_filtering_skip_and_or (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *already_found_filtering = (bool *) arg;

  if (*already_found_filtering)
    {
      *continue_walk = PT_STOP_WALK;
      return node;
    }
  if (PT_IS_EXPR_NODE_WITH_OPERATOR (node, PT_AND) || PT_IS_EXPR_NODE_WITH_OPERATOR (node, PT_OR))
    {
      *continue_walk = PT_CONTINUE_WALK;
      return node;
    }

  if (pt_is_filtering_predicate (parser, node))
    {
      *already_found_filtering = true;
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  /* a leaf of the AND/OR tree: not under it, but the leaves after it are still checked */
  *continue_walk = PT_LIST_WALK;

  return node;
}

/*
 * pt_is_filtering_expression ()
 *   return: Whether the given expression is to be executed as filtering after
 *           the hierarchical query or as a join expression before the
 *           hierarchical query.
 *           Unfortunately this expression can contain PT_AND and PT_OR because
 *           CNF is not performed in some cases; see TRANSFORM_CNF_OR_COMPACT.
 *           Because of this we must dig inside the tree to find the predicates.
 */
static bool
pt_is_filtering_expression (PARSER_CONTEXT * parser, PT_NODE * expression)
{
  PT_NODE *or_next_save;
  bool result = false;

  assert (expression->next == NULL);
  or_next_save = expression->or_next;
  expression->or_next = NULL;

  parser_walk_tree (parser, expression, pt_is_filtering_skip_and_or, &result, NULL, NULL);

  expression->or_next = or_next_save;
  return result;
}

/*
 * pt_join_part_of_factor () - the join predicates a disjunction of conjunctions kept whole implies
 *   return: a new predicate built from copies of the join predicates of the factor, or NULL if one of its
 *           disjuncts has none
 *   parser(in):
 *   factor(in): the factor or a subtree of it
 *
 * Note: Each disjunct keeps its join predicates and drops its filtering ones, so the result holds whenever
 *       the factor does.  It is the conjunction of the CNF clauses made only of join predicates that the
 *       distribution of the factor would give, the part pt_split_join_preds () runs before the
 *       hierarchical query when the factor is distributed.
 */
static PT_NODE *
pt_join_part_of_factor (PARSER_CONTEXT * parser, PT_NODE * factor)
{
  PT_NODE *left, *right, *result;
  PT_OP_TYPE op;

  if (!PT_IS_EXPR_NODE_WITH_OPERATOR (factor, PT_AND) && !PT_IS_EXPR_NODE_WITH_OPERATOR (factor, PT_OR))
    {
      return pt_is_filtering_expression (parser, factor) ? NULL : parser_copy_tree (parser, factor);
    }

  op = factor->info.expr.op;
  left = pt_join_part_of_factor (parser, factor->info.expr.arg1);
  right = pt_join_part_of_factor (parser, factor->info.expr.arg2);
  if (left == NULL || right == NULL)
    {
      if (op == PT_OR)
	{
	  parser_free_tree (parser, left);
	  parser_free_tree (parser, right);
	  return NULL;
	}
      return (left != NULL) ? left : right;
    }

  result = parser_make_expression (parser, op, left, right, NULL);
  if (result == NULL)
    {
      parser_free_tree (parser, left);
      parser_free_tree (parser, right);
      return NULL;
    }
  result->type_enum = PT_TYPE_LOGICAL;
  result->info.expr.location = factor->info.expr.location;
  return result;
}

/*
 * pt_is_filtering_expression ()
 *   return: Splits the given predicate list into two: a part to be executed
 *           before the hierarchical query as it defines the join conditions and
 *           a second part to be executed as filtering after the connect by
 *           execution.
 */
void
pt_split_join_preds (PARSER_CONTEXT * parser, PT_NODE * predicates, PT_NODE ** join_part, PT_NODE ** after_cb_filter)
{
  PT_NODE *current_conj, *current_pred;
  PT_NODE *next_conj = NULL;

  for (current_conj = predicates; current_conj != NULL; current_conj = next_conj)
    {
      bool has_filter_pred = false;

      assert (PT_IS_EXPR_NODE (current_conj) || PT_IS_VALUE_NODE (current_conj));
      /* It is either fully CNF or not at all.  A disjunction of conjunctions pt_cnf () keeps whole is a
       * PT_OR tree, and still one CNF term: pt_is_filtering_expression () looks inside it */
      assert (!(current_conj->next != NULL && PT_IS_EXPR_NODE_WITH_OPERATOR (current_conj, PT_AND)));
      next_conj = current_conj->next;
      current_conj->next = NULL;

      for (current_pred = current_conj; current_pred != NULL; current_pred = current_pred->or_next)
	{
	  assert (PT_IS_EXPR_NODE (current_pred) || PT_IS_VALUE_NODE (current_pred));
	  /* It is either fully CNF or not at all. */
	  assert (!(current_pred->or_next != NULL
		    && (PT_IS_EXPR_NODE_WITH_OPERATOR (current_pred, PT_AND)
			|| PT_IS_EXPR_NODE_WITH_OPERATOR (current_pred, PT_OR))));
	  if (pt_is_filtering_expression (parser, current_pred))
	    {
	      has_filter_pred = true;
	      break;
	    }
	}

      if (has_filter_pred)
	{
	  if (PT_IS_EXPR_NODE_WITH_OPERATOR (current_conj, PT_OR) && current_conj->or_next == NULL)
	    {
	      /* a factor kept whole: its join predicates still join the tables before the hierarchical query */
	      PT_NODE *join_pred = pt_join_part_of_factor (parser, current_conj);

	      if (join_pred != NULL)
		{
		  *join_part = parser_append_node (pt_cnf (parser, join_pred), *join_part);
		}
	    }
	  *after_cb_filter = parser_append_node (current_conj, *after_cb_filter);
	}
      else
	{
	  *join_part = parser_append_node (current_conj, *join_part);
	}
    }
}

/*
 * pt_node_next () - return the next node in a list
 *   return:
 *   node(in):
 */
PT_NODE *
pt_node_next (const PT_NODE * node)
{
  if (node)
    {
      return node->next;
    }
  return NULL;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_set_node_etc () - sets the etc void pointer of a node
 *   return:
 *   node(in):
 *   etc(in):
 */
void
pt_set_node_etc (PT_NODE * node, const void *etc)
{
  if (node)
    {
      node->etc = (void *) etc;
    }
}
#endif

/*
 * pt_node_etc () - return the etc void pointer from a node
 *   return:
 *   node(in):
 */
void *
pt_node_etc (const PT_NODE * node)
{
  if (node)
    {
      return node->etc;
    }
  return NULL;
}

/*
 * pt_null_etc () - sets the etc void pointer to null
 *   return:
 *   node(in/out):
 */
void
pt_null_etc (PT_NODE * node)
{
  if (node)
    {
      node->etc = NULL;
    }
}

/*
 * pt_record_warning () - creates a new PT_ZZ_ERROR_MSG node  appends it
 *                        to parser->warning
 *   return:
 *   parser(in): pointer to parser structure
 *   stmt_no(in): source statement where warning was detected
 *   line_no(in): source line number where warning was detected
 *   col_no(in): source column number where warning was detected
 *   msg(in): a helpful explanation of the warning
 */
void
pt_record_warning (PARSER_CONTEXT * parser, int stmt_no, int line_no, int col_no, const char *msg)
{
  PT_NODE *node = parser_new_node (parser, PT_ZZ_ERROR_MSG);
  node->info.error_msg.statement_number = stmt_no;
  node->line_number = line_no;
  node->column_number = col_no;
  node->info.error_msg.error_message = pt_append_string (parser, NULL, msg);
  parser->warnings = parser_append_node (node, parser->warnings);
}

/*
 * pt_get_warnings () - return the etc void pointer from a parser
 *   return:
 *   parser(in):
 */
PT_NODE *
pt_get_warnings (const PARSER_CONTEXT * parser)
{
  if (parser)
    {
      return parser->warnings;
    }
  return NULL;
}

/*
 * pt_reset_error () - resets the errors recorded in a parser to none
 *   return:
 *   parser(in/out):
 */
void
pt_reset_error (PARSER_CONTEXT * parser)
{
  if (parser)
    {
      if (pt_has_error (parser))
	{
	  parser_free_tree (parser, parser->error_msgs);
	  parser->error_msgs = NULL;
	}
      parser->oid_included = PT_NO_OID_INCLUDED;
    }
  return;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_column_updatable () - takes a subquery expansion of a class, and tests
 * 	it for column aka object-master updatability
 *   return: true on updatable
 *   parser(in):
 *   statement(in):
 */
bool
pt_column_updatable (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  bool updatable = (statement != NULL);

  while (updatable && statement)
    {
      switch (statement->node_type)
	{
	case PT_SELECT:
	  if (statement->info.query.q.select.group_by || statement->info.query.q.select.from->info.spec.derived_table
	      || statement->info.query.all_distinct == PT_DISTINCT)
	    {
	      updatable = false;
	    }

	  if (updatable)
	    {
	      updatable = !pt_has_aggregate (parser, statement);
	    }
	  break;

	case PT_UNION:
	  if (statement->info.query.all_distinct == PT_DISTINCT)
	    {
	      updatable = false;
	    }

	  if (updatable)
	    {
	      updatable = pt_column_updatable (parser, statement->info.query.q.union_.arg1);
	    }

	  if (updatable)
	    {
	      updatable = pt_column_updatable (parser, statement->info.query.q.union_.arg2);
	    }
	  break;

	case PT_DIFFERENCE:
	case PT_INTERSECTION:
	default:
	  updatable = false;
	  break;
	}
      statement = statement->next;
    }

  return updatable;
}
#endif

/*
 * pt_statement_line_number () -
 *   return: a statement's starting source line number
 *   stmt(in):
 */
int
pt_statement_line_number (const PT_NODE * stmt)
{
  if (stmt)
    {
      return (stmt->stmt_start_line > 0) ? stmt->stmt_start_line : stmt->line_number;
    }

  return 1;
}

/*
 * pt_get_select_from_spec () - return a select query_spec's from PT_NAME node
 *   return:  spec's from PT_NAME node if all OK, null otherwise
 *   spec(in): a parsed SELECT query specification
 */
static PT_NODE *
pt_get_select_from_spec (const PT_NODE * spec)
{
  PT_NODE *from_spec, *from_name;

  if (!spec || !(from_spec = pt_from_list_part (spec)) || !pt_length_of_list (from_spec)
      || from_spec->node_type != PT_SPEC || !(from_name = from_spec->info.spec.entity_name)
      || from_name->node_type != PT_NAME)
    {
      return NULL;
    }

  return from_name;
}

/*
 * pt_get_select_from_name () - return a select query_spec's from entity name
 *   return:  spec's from entity name if all OK, null otherwise
 *   parser(in): the parser context
 *   spec(in): a parsed SELECT query specification
 */
const char *
pt_get_select_from_name (PARSER_CONTEXT * parser, const PT_NODE * spec)
{
  PT_NODE *from_name;
  char *result = NULL;

  from_name = pt_get_select_from_spec (spec);
  if (from_name != NULL)
    {
      if (from_name->info.name.resolved == NULL)
	{
	  result = (char *) from_name->info.name.original;
	}
      else
	{
	  result = pt_append_string (parser, NULL, from_name->info.name.resolved);
	  result = pt_append_string (parser, result, ".");
	  result = pt_append_string (parser, result, from_name->info.name.original);
	}
    }

  return result;
}

/*
 * pt_get_spec_name () - get this SELECT query's from spec name so that
 * 	'select ... from class foo' yields 'class foo'
 *   return:  selqry's from spec name
 *   parser(in): the parser context
 *   selqry(in): a SELECT query
 */
const char *
pt_get_spec_name (PARSER_CONTEXT * parser, const PT_NODE * selqry)
{
  char *result = NULL;
  PT_NODE *from_spec;

  from_spec = pt_from_list_part (selqry);
  if (from_spec && from_spec->node_type == PT_SPEC)
    {
      if (from_spec->info.spec.meta_class == PT_META_CLASS)
	{
	  result = pt_append_string (parser, result, "class ");
	}

      result = pt_append_string (parser, result, pt_get_select_from_name (parser, selqry));
    }

  return result;
}

/*
 * pt_has_aggregate () -
 *   return: true if statement has an aggregate node in its parse tree
 *   parser(in):
 *   node(in/out):
 *
 * Note :
 * for aggregate select statement, set agg flag for next re-check
 */
bool
pt_has_aggregate (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_AGG_FIND_INFO info;
  PT_NODE *save_next;
  info.select_stack = NULL;
  info.base_count = 0;
  info.out_of_context_count = 0;
  info.stop_on_subquery = false;
  info.disable_loose_scan = false;

  if (!node)
    {
      return false;
    }

  if (node->node_type == PT_SELECT)
    {
      bool found = false;

      /* STEP 1: check agg flag */
      if (PT_SELECT_INFO_IS_FLAGED (node, PT_SELECT_INFO_HAS_AGG))
	{
	  /* we've been here before */
	  return true;
	}

      /* STEP 2: check GROUP BY, HAVING */
      if (node->info.query.q.select.group_by || node->info.query.q.select.having)
	{
	  found = true;
	  /* fall trough, we need to check for loose scan */
	}

      /* STEP 3: check tree */
      if (PT_SELECT_INFO_IS_FLAGED (node, PT_SELECT_INFO_IS_UPD_DEL_QUERY)
	  || PT_SELECT_INFO_IS_FLAGED (node, PT_SELECT_INFO_IS_MERGE_QUERY))
	{
	  /* UPDATE, DELETE and MERGE queries cannot own aggregates from subqueries, so this SELECT can't either */
	  info.stop_on_subquery = true;
	}
      save_next = node->next;
      node->next = NULL;
      (void) parser_walk_tree (parser, node, pt_find_aggregate_functions_pre, &info, pt_find_aggregate_functions_post,
			       &info);
      node->next = save_next;

      if (info.base_count > 0)
	{
	  found = true;
	  if (info.disable_loose_scan)
	    {
	      PT_SELECT_INFO_SET_FLAG (node, PT_SELECT_INFO_DISABLE_LOOSE_SCAN);
	    }
	}

      if (found)
	{
	  PT_SELECT_INFO_SET_FLAG (node, PT_SELECT_INFO_HAS_AGG);
	  return true;
	}
    }
  else if (node->node_type == PT_MERGE)
    {
      /* for MERGE statement, free aggregates in search condition and in update assignments are not allowed; however,
       * those contained in subqueries are, even if they reference high level specs */
      info.stop_on_subquery = true;
      (void) parser_walk_tree (parser, node->info.merge.search_cond, pt_find_aggregate_functions_pre, &info,
			       pt_find_aggregate_functions_post, &info);
      (void) parser_walk_tree (parser, node->info.merge.update.assignment, pt_find_aggregate_functions_pre, &info,
			       pt_find_aggregate_functions_post, &info);
      (void) parser_walk_tree (parser, node->info.merge.insert.value_clauses, pt_find_aggregate_functions_pre, &info,
			       pt_find_aggregate_functions_post, &info);

      if (info.out_of_context_count > 0)
	{
	  return true;
	}
    }
  else
    {
      info.stop_on_subquery = true;
      save_next = node->next;
      node->next = NULL;
      (void) parser_walk_tree (parser, node, pt_find_aggregate_functions_pre, &info, pt_find_aggregate_functions_post,
			       &info);
      node->next = save_next;

      if (info.out_of_context_count > 0)
	{
	  return true;
	}
    }

  return false;
}

/*
 * pt_has_define_vars () - check if a statement uses define vars ':='
 * return	: true if the statement uses define vars ':='
 * parser (in)	: parser context
 * stmt (in)	: statement
 */
bool
pt_has_define_vars (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  bool has_define_vars = false;

  parser_walk_tree (parser, stmt, pt_is_define_vars, &has_define_vars, NULL, NULL);

  return has_define_vars;
}

/*
 * pt_is_define_vars () - check if a node is a define vars ':='
 * return : node
 * parser (in) : parser context
 * node (in)   : node
 * arg (in)    :
 * continue_walk (in) :
 */
PT_NODE *
pt_is_define_vars (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *is_define_vars = (bool *) arg;
  *continue_walk = PT_CONTINUE_WALK;
  assert (is_define_vars != NULL);

  if (*is_define_vars)
    {
      /* stop checking, there already is a parameter in the statement */
      return node;
    }

  if (node->node_type == PT_EXPR)
    {
      if (node->info.expr.op == PT_DEFINE_VARIABLE)
	{
	  *is_define_vars = true;
	  *continue_walk = PT_STOP_WALK;
	}
    }

  return node;
}

/*
 * pt_has_path_expr () - check if a statement has path expr
 * return	: true if the statement has path expr
 * parser (in)	: parser context
 * stmt (in)	: statement
 */
bool
pt_has_path_expr (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  bool pt_has_path_expr = false;

  parser_walk_tree (parser, stmt, pt_is_path_expr, &pt_has_path_expr, NULL, NULL);

  return pt_has_path_expr;
}

/*
 * pt_is_path_expr () - check if a node is a path expr
 * return : node
 * parser (in) : parser context
 * node (in)   : node
 * arg (in)    :
 * continue_walk (in) :
 */
PT_NODE *
pt_is_path_expr (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *is_path_expr = (bool *) arg;
  *continue_walk = PT_CONTINUE_WALK;
  assert (is_path_expr != NULL);

  if (*is_path_expr)
    {
      /* stop checking, there already is a parameter in the statement */
      return node;
    }

  if (pt_is_attr (node) && node->node_type == PT_DOT_)
    {
      *is_path_expr = true;
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * pt_has_analytic () -
 *   return: true if statement has an analytic function in its parse tree
 *   parser(in):
 *   node(in/out):
 *
 */
bool
pt_has_analytic (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_analytic = false;
  bool has_analytic_arg1 = false;
  bool has_analytic_arg2 = false;

  if (!node)
    {
      return false;
    }

  switch (node->node_type)
    {
    case PT_SELECT:
      if (PT_SELECT_INFO_IS_FLAGED (node, PT_SELECT_INFO_HAS_ANALYTIC))
	{
	  has_analytic = true;
	}
      else
	{
	  (void) parser_walk_tree (parser, node->info.query.q.select.list, pt_is_analytic_node, &has_analytic,
				   pt_is_analytic_node_post, &has_analytic);
	  if (has_analytic)
	    {
	      PT_SELECT_INFO_SET_FLAG (node, PT_SELECT_INFO_HAS_ANALYTIC);
	    }
	}
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      has_analytic_arg1 = pt_has_analytic (parser, node->info.query.q.union_.arg1);
      has_analytic_arg2 = pt_has_analytic (parser, node->info.query.q.union_.arg2);
      if (has_analytic_arg1 || has_analytic_arg2)
	{
	  has_analytic = true;
	}
      break;

    default:
      (void) parser_walk_tree (parser, node, pt_is_analytic_node, &has_analytic, pt_is_analytic_node_post,
			       &has_analytic);
      break;
    }

  return has_analytic;
}

/*
 * pt_has_order_sensitive_agg () -
 *   return: true if statement has an group_concat function in its parse tree
 *   parser(in):
 *   node(in/out):
 *
 */
bool
pt_has_order_sensitive_agg (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_order_sensitive_agg = false;
  bool has_order_sensitive_agg_arg1 = false;
  bool has_order_sensitive_agg_arg2 = false;

  if (!node)
    {
      return false;
    }

  switch (node->node_type)
    {
    case PT_SELECT:
      (void) parser_walk_tree (parser, node->info.query.q.select.list, pt_is_order_sensitive_agg,
			       &has_order_sensitive_agg, pt_is_order_sensitive_agg_post, &has_order_sensitive_agg);
      if (!has_order_sensitive_agg)
	{
	  (void) parser_walk_tree (parser, node->info.query.q.select.having, pt_is_order_sensitive_agg,
				   &has_order_sensitive_agg, pt_is_order_sensitive_agg_post, &has_order_sensitive_agg);
	}
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      has_order_sensitive_agg_arg1 = pt_has_order_sensitive_agg (parser, node->info.query.q.union_.arg1);
      has_order_sensitive_agg_arg2 = pt_has_order_sensitive_agg (parser, node->info.query.q.union_.arg2);
      if (has_order_sensitive_agg_arg1 || has_order_sensitive_agg_arg2)
	{
	  has_order_sensitive_agg = true;
	}
      break;

    default:
      (void) parser_walk_tree (parser, node, pt_is_order_sensitive_agg, &has_order_sensitive_agg,
			       pt_is_order_sensitive_agg_post, &has_order_sensitive_agg);
      break;
    }

  return has_order_sensitive_agg;
}

/*
 * pt_has_inst_or_orderby_num () - check if tree has an INST_NUM or ORDERBY_NUM
 *				   node somewhere
 *   return: true if tree has INST_NUM/ORDERBY_NUM
 *   parser(in):
 *   node(in):
 */
bool
pt_has_inst_or_orderby_num (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_inst_orderby_num = false;

  (void) parser_walk_tree (parser, node, pt_is_inst_or_orderby_num_node, &has_inst_orderby_num,
			   pt_is_inst_or_orderby_num_node_post, &has_inst_orderby_num);

  return has_inst_orderby_num;
}

/*
 * pt_has_inst_num () - check if tree has an INST_NUM node somewhere
 *   return: true if tree has INST_NUM
 *   parser(in):
 *   node(in):
 */
bool
pt_has_inst_num (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_inst_num = false;

  (void) parser_walk_tree (parser, node, pt_is_inst_num_node, &has_inst_num, pt_is_inst_num_node_post, &has_inst_num);

  return has_inst_num;
}

/*
 * pt_term_has_inst_num () - check if one term of a condition has ROWNUM or INST_NUM () of its own block
 *   return: true if it has; a number in a subquery numbers the rows of the subquery and does not count
 *   parser(in):
 *   term(in): a term; the terms it links with next are not searched
 *
 * Note: the row gets its number after it passed the terms without a number, and the term is evaluated then. A row the
 *	 term drops has used up its number, so nothing derived from such a term may drop a row before that: no filter, no
 *	 key range, no outer join made inner, no NULL key taken as rejected.
 */
bool
pt_term_has_inst_num (PARSER_CONTEXT * parser, PT_NODE * term)
{
  PT_NODE *save_next;
  bool has_inst_num;

  if (term == NULL)
    {
      return false;
    }

  save_next = term->next;
  term->next = NULL;
  has_inst_num = pt_has_inst_num (parser, term);
  term->next = save_next;

  return has_inst_num;
}

/*
 * pt_has_expr_of_inst_in_sel_list () - check if tree has an EXPR node having INST_NUM in select list
 *   return: true if tree has EXPR node having INST_NUM
 *   parser(in):
 *   node(in):
 */
bool
pt_has_expr_of_inst_in_sel_list (PARSER_CONTEXT * parser, PT_NODE * select_list)
{
  PT_NODE *save_next, *col;

  /*
   * FIXME!! : remove this check after expanding syntax related to orderby_num().
   * This check is needed because the syntax below is not supported.
   * 'select orderby_num() + 10 ...'
   * Check MSGCAT_SEMANTIC_ORDERBYNUM_SELECT_LIST_ERR error code
   * In XASL Generator, 'ordbynum_val' must be created as a regular variable, not db_value.
   */
  col = select_list;
  while (col)
    {
      /* cut off next */
      save_next = col->next;
      col->next = NULL;

      if (!PT_IS_INSTNUM (col) && pt_has_inst_num (parser, col))
	{
	  /* find expr of instnum */
	  col->next = save_next;
	  return true;
	}
      col->next = save_next;
      col = col->next;
    }

  return false;
}

/*
 * pt_has_inst_in_where_and_select_list ()
 *          - check if tree has an INST_NUM or ORDERBY_NUM or GROUPBY_NUM node in where and select_list
 *   return: true if tree has INST_NUM/ORDERBY_NUM
 *   parser(in):
 *   node(in):
 */

bool
pt_has_inst_in_where_and_select_list (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_inst_orderby_num = false;
  PT_NODE *where, *select_list, *orderby_for, *having;

  switch (node->node_type)
    {
    case PT_SELECT:
      where = node->info.query.q.select.where;
      (void) parser_walk_tree (parser, where, pt_is_inst_or_inst_num_node, &has_inst_orderby_num,
			       pt_is_inst_or_orderby_num_node_post, &has_inst_orderby_num);
      select_list = node->info.query.q.select.list;
      (void) parser_walk_tree (parser, select_list, pt_is_inst_or_inst_num_node, &has_inst_orderby_num,
			       pt_is_inst_or_orderby_num_node_post, &has_inst_orderby_num);
      orderby_for = node->info.query.orderby_for;
      (void) parser_walk_tree (parser, orderby_for, pt_is_inst_or_inst_num_node, &has_inst_orderby_num,
			       pt_is_inst_or_orderby_num_node_post, &has_inst_orderby_num);
      having = node->info.query.q.select.having;
      (void) parser_walk_tree (parser, having, pt_is_inst_or_inst_num_node, &has_inst_orderby_num,
			       pt_is_inst_or_orderby_num_node_post, &has_inst_orderby_num);
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      if (node->info.query.limit)
	{
	  return true;
	}
      has_inst_orderby_num |= pt_has_inst_in_where_and_select_list (parser, node->info.query.q.union_.arg1);
      has_inst_orderby_num |= pt_has_inst_in_where_and_select_list (parser, node->info.query.q.union_.arg2);
      break;

    default:
      break;
    }

  return has_inst_orderby_num;
}

/*
 * pt_has_having_with_predicate ()
 *          - check if tree has an HAVING with predicate
 *   return: true if tree has HAVING with predicate
 *   parser(in):
 *   node(in):
 */

bool
pt_has_having_with_predicate (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_having = false;
  PT_NODE *having;

  switch (node->node_type)
    {
    case PT_SELECT:
      having = node->info.query.q.select.having;
      if (having != NULL)
	{
	  /* there is only 'groupby_num <= ' */
	  if (having->next == NULL && having->or_next == NULL && pt_is_expr_node (having)
	      && PT_IS_GROUPBYNUM (having->info.expr.arg1)
	      && (having->info.expr.op == PT_LE || having->info.expr.op == PT_LT))
	    {
	      return false;
	    }
	  return true;
	}
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      has_having |= pt_has_having_with_predicate (parser, node->info.query.q.union_.arg1);
      has_having |= pt_has_having_with_predicate (parser, node->info.query.q.union_.arg2);
      break;

    default:
      break;
    }

  return has_having;
}

/*
 * pt_is_orderby_for_upper_bound () - check if FOR ORDERBY_NUM() is only an upper bound
 *   return: true if orderby_for is only 'orderby_num () <= expr' or 'orderby_num () < expr'
 *   orderby_for(in):
 *
 * Note: pt_has_orderby_for_with_predicate () and pt_exists_limit_is_removable () (whose bound must be a positive
 *	 constant as well) decide with this whether the first tuple of an EXISTS subquery is enough.
 */
bool
pt_is_orderby_for_upper_bound (PT_NODE * orderby_for)
{
  return (orderby_for->next == NULL && orderby_for->or_next == NULL && pt_is_expr_node (orderby_for)
	  && PT_IS_ORDERBYNUM (orderby_for->info.expr.arg1)
	  && (orderby_for->info.expr.op == PT_LE || orderby_for->info.expr.op == PT_LT));
}

/*
 * pt_has_orderby_for_with_predicate ()
 *          - check if tree has a FOR ORDERBY_NUM() predicate other than an upper bound
 *   return: true if tree has such a predicate (e.g. LIMIT with offset)
 *   parser(in):
 *   node(in):
 */

bool
pt_has_orderby_for_with_predicate (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_orderby_for = false;
  PT_NODE *orderby_for;

  switch (node->node_type)
    {
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      orderby_for = node->info.query.orderby_for;
      if (orderby_for != NULL && !pt_is_orderby_for_upper_bound (orderby_for))
	{
	  return true;
	}

      if (node->node_type != PT_SELECT)
	{
	  has_orderby_for |= pt_has_orderby_for_with_predicate (parser, node->info.query.q.union_.arg1);
	  has_orderby_for |= pt_has_orderby_for_with_predicate (parser, node->info.query.q.union_.arg2);
	}
      break;

    default:
      break;
    }

  return has_orderby_for;
}

/*
 * pt_has_inst_or_orderby_num_in_where ()
 *          - check if tree has an INST_NUM or ORDERBY_NUM or GROUPBY_NUM node in where
 *   return: true if tree has INST_NUM/ORDERBY_NUM
 *   parser(in):
 *   node(in):
 */

bool
pt_has_inst_or_orderby_num_in_where (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_inst_orderby_num = false;
  PT_NODE *where, *select_list, *orderby_for, *having;

  switch (node->node_type)
    {
    case PT_SELECT:
      where = node->info.query.q.select.where;
      (void) parser_walk_tree (parser, where, pt_is_inst_or_inst_num_node, &has_inst_orderby_num,
			       pt_is_inst_or_orderby_num_node_post, &has_inst_orderby_num);
      orderby_for = node->info.query.orderby_for;
      (void) parser_walk_tree (parser, orderby_for, pt_is_inst_or_inst_num_node, &has_inst_orderby_num,
			       pt_is_inst_or_orderby_num_node_post, &has_inst_orderby_num);
      having = node->info.query.q.select.having;
      (void) parser_walk_tree (parser, having, pt_is_inst_or_inst_num_node, &has_inst_orderby_num,
			       pt_is_inst_or_orderby_num_node_post, &has_inst_orderby_num);
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      if (node->info.query.limit)
	{
	  return true;
	}
      has_inst_orderby_num |= pt_has_inst_or_orderby_num_in_where (parser, node->info.query.q.union_.arg1);
      has_inst_orderby_num |= pt_has_inst_or_orderby_num_in_where (parser, node->info.query.q.union_.arg2);
      break;

    default:
      break;
    }

  return has_inst_orderby_num;
}

/*
 * pt_set_correlation_level ()
 *          - set correlation level
 *   parser(in):
 *   subquery(in):
 *   level(in):
 */

void
pt_set_correlation_level (PARSER_CONTEXT * parser, PT_NODE * subquery, int level)
{
  switch (subquery->node_type)
    {
    case PT_SELECT:
      subquery->info.query.correlation_level = level;
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      subquery->info.query.correlation_level = level;
      pt_set_correlation_level (parser, subquery->info.query.q.union_.arg1, level);
      pt_set_correlation_level (parser, subquery->info.query.q.union_.arg2, level);
      break;

    default:
      break;
    }
}

/*
 * pt_set_pred_order ()
 *          - set predicate order number
 *   parser(in):
 *   pre_pred(in):
 *   pre_order(in):
 */

void
pt_set_pred_order (PARSER_CONTEXT * parser, PT_NODE * pre_pred, int pre_order)
{
  PT_NODE *pred;

  /* set pred_order + pre_order to pre_pred */
  for (pred = pre_pred; pred; pred = pred->next)
    {
      if (pt_is_expr_node (pred))
	{
	  pred->info.expr.pred_order += pre_order;
	}
    }
}

/*
 * pt_get_max_pred_order ()
 *          - get max predicate order number
 *   parser(in):
 *   pred(in):
 */

int
pt_get_max_pred_order (PARSER_CONTEXT * parser, PT_NODE * predicate)
{
  PT_NODE *pred;
  int max_pred_order = 0;

  for (pred = predicate; pred; pred = pred->next)
    {
      if (pt_is_expr_node (pred))
	{
	  if (pred->info.expr.pred_order > max_pred_order)
	    {
	      max_pred_order = pred->info.expr.pred_order;
	    }
	}
    }
  return max_pred_order;
}

/*
 * pt_has_nullable_term () - check if tree has an nullable term
 *				   node somewhere
 *   return: true if tree has nullable term
 *   parser(in):
 *   node(in):
 */
bool
pt_has_nullable_term (PARSER_CONTEXT * parser, PT_NODE * node)
{
  int has_nullable_term = 0;
  PT_NODE *next;

  next = node->next;
  node->next = NULL;
  (void) parser_walk_tree (parser, node, NULL, NULL, qo_check_nullable_expr, &has_nullable_term);
  node->next = next;

  return has_nullable_term == 0 ? false : true;
}

/*
 * pt_insert_host_var () - insert a host_var into a list based on
 *                         its ordinal position
 *   return: a list of PT_HOST_VAR type nodes
 *   parser(in): the parser context
 *   h_var(in): a PT_HOST_VAR type node
 *   list(in/out): a list of PT_HOST_VAR type nodes
 */
static PT_NODE *
pt_insert_host_var (PARSER_CONTEXT * parser, PT_NODE * h_var, PT_NODE * list)
{
  PT_NODE *temp, *tail, *new_node;

  if (!list || list->info.host_var.index > h_var->info.host_var.index)
    {
      /* the new node goes before the rest of the list */
      new_node = parser_copy_tree (parser, h_var);
      if (new_node == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "parser_copy_tree");
	  return NULL;
	}

      new_node->next = list;
      list = new_node;
    }
  else
    {
      tail = temp = list;
      while (temp && temp->info.host_var.index <= h_var->info.host_var.index)
	{
	  tail = temp;
	  temp = temp->next;
	}

      if (tail->info.host_var.index < h_var->info.host_var.index)
	{
	  new_node = parser_copy_tree (parser, h_var);
	  if (new_node == NULL)
	    {
	      PT_INTERNAL_ERROR (parser, "parser_copy_tree");
	      return NULL;
	    }

	  tail->next = new_node;
	  new_node->next = temp;
	}
    }

  return list;
}

/*
 * pt_collect_host_info () - collect host_var or cursor info from this node
 *   return: node
 *   parser(in): the parser context used in deriving this node
 *   node(in): a node of the parse tree of an esql statement
 *   h_var(in/out): a PT_HOST_VARS for depositing host_var or cursor info
 *   continue_walk(in/out): flag that tells when to stop traversal
 *
 * Note :
 * if node is a host_var then
 *   append a copy of node into h_var.inputs or h_var.outputs
 * or if node is a host descriptor then
 *   save node into h_var.in_descr or h_var.out_descr
 * or if node is an UPDATE or DELETE current of cursor then
 *   save cursor name into h_var.cursor
 */
static PT_NODE *
pt_collect_host_info (PARSER_CONTEXT * parser, PT_NODE * node, void *h_var, int *continue_walk)
{
  PT_HOST_VARS *hvars = (PT_HOST_VARS *) h_var;

  switch (node->node_type)
    {
    case PT_HOST_VAR:
      switch (node->info.host_var.var_type)
	{
	case PT_HOST_IN:	/* an input host variable */
	  hvars->inputs = pt_insert_host_var (parser, node, hvars->inputs);
	  break;

	case PT_HOST_OUT:	/* an output host variable */
	  hvars->outputs = pt_insert_host_var (parser, node, hvars->outputs);
	  break;

	case PT_HOST_OUT_DESCR:	/* an output host descriptor */
	  hvars->out_descr = parser_copy_tree (parser, node);
	  break;

	default:
	  break;
	}
      break;

    case PT_DELETE:
      if (node->info.delete_.cursor_name)
	{
	  hvars->cursor = parser_copy_tree (parser, node->info.delete_.cursor_name);
	}
      break;

    case PT_UPDATE:
      if (node->info.update.cursor_name)
	{
	  hvars->cursor = parser_copy_tree (parser, node->info.update.cursor_name);
	}
      break;

    default:
      break;
    }

  return node;
}

/*
 * pt_host_info () - collect & return host_var & cursor info
 * 	from a parsed embedded statement
 *   return:  PT_HOST_VARS
 *   parser(in): the parser context used in deriving stmt
 *   stmt(in): parse tree of a an esql statement
 *
 * Note :
 * caller assumes responsibility for freeing PT_HOST_VARS via pt_free_host_info
 */

PT_HOST_VARS *
pt_host_info (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  PT_HOST_VARS *result = (PT_HOST_VARS *) calloc (1, sizeof (PT_HOST_VARS));

  if (result)
    {
      memset (result, 0, sizeof (PT_HOST_VARS));

      (void) parser_walk_tree (parser, stmt, pt_collect_host_info, (void *) result, NULL, NULL);
    }

  return result;
}

/*
 * pt_free_host_info () - deallocate a PT_HOST_VARS structure
 *   return:
 *   hv(in): a PT_HOST_VARS structure created by pt_host_info
 */
void
pt_free_host_info (PT_HOST_VARS * hv)
{
  if (hv)
    {
      free_and_init (hv);
    }
}

/*
 * pt_collect_parameters () - collect parameter info from this node
 *   return:  node
 *   parser(in): the parser context used in deriving this node
 *   node(in): a node of the parse tree of an esql statement
 *   param_list(in/out): a PT_HOST_VARS for depositing host_var or cursor info
 *   continue_walk(in/out): flag that tells when to stop traversal
 */

static PT_NODE *
pt_collect_parameters (PARSER_CONTEXT * parser, PT_NODE * node, void *param_list, int *continue_walk)
{
  PT_NODE **list = (PT_NODE **) param_list;

  if (node->node_type == PT_NAME && node->info.name.meta_class == PT_PARAMETER)
    {
      if (!pt_find_name (parser, node, (*list)))
	{
	  (*list) = parser_append_node (parser_copy_tree (parser, node), *list);
	}
    }

  return node;
}

/*
 * pt_get_parameters () - collect parameters into a list
 *   return:  PT_NODE * a copy of a list of paramater names
 *   parser(in): the parser context used in deriving stmt
 *   stmt(in): parse tree of a csql statement
 *
 * Note :
 * caller assumes responsibility for freeing PT_HOST_VARS via pt_free_host_info
 */

PT_NODE *
pt_get_parameters (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  PT_NODE *result = NULL;

  (void) parser_walk_tree (parser, stmt, pt_collect_parameters, (void *) &result, NULL, NULL);

  return result;
}

/*
 * pt_get_cursor () - return a PT_HOST_VARS' cursor information
 *   return: hv's cursor information
 *   hv(in): a PT_HOST_VARS structure created by pt_host_info
 */

PT_NODE *
pt_get_cursor (const PT_HOST_VARS * hv)
{
  if (hv)
    {
      return hv->cursor;
    }
  else
    {
      return NULL;
    }
}

/*
 * pt_get_name () - return a PT_NAME's original name
 *   return: nam's original name if all OK, NULL otherwise.
 *   nam(in): a PT_NAME node
 */

const char *
pt_get_name (PT_NODE * nam)
{
  if (nam && nam->node_type == PT_NAME)
    {
      assert (nam->info.name.original != NULL);

      return nam->info.name.original;
    }
  else
    {
      return NULL;
    }
}

/*
 * pt_host_var_index () - return a PT_HOST_VAR's index
 *   return:  hv's index if all OK, -1 otherwise.
 *   hv(in): a PT_HOST_VAR type node
 */

int
pt_host_var_index (const PT_NODE * hv)
{
  if (hv && hv->node_type == PT_HOST_VAR)
    {
      return hv->info.host_var.index;
    }
  else
    {
      return -1;
    }
}

/*
 * pt_get_input_host_vars () - return a PT_HOST_VARS' list of input host_vars
 *   return:  hv's list of input host_vars
 *   hv(in): a PT_HOST_VARS structure created by pt_host_info
 */

PT_NODE *
pt_get_input_host_vars (const PT_HOST_VARS * hv)
{
  if (hv)
    {
      return hv->inputs;
    }
  else
    {
      return NULL;
    }
}

/*
 * pt_get_output_host_vars () - return a PT_HOST_VARS' list of output host_vars
 *   return:  hv's list of output host_vars
 *   hv(in): a PT_HOST_VARS structure created by pt_host_info
 */

PT_NODE *
pt_get_output_host_vars (const PT_HOST_VARS * hv)
{
  if (hv)
    {
      return hv->outputs;
    }
  else
    {
      return NULL;
    }
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * pt_get_output_host_descr () - return a PT_HOST_VARS' output host_descriptor
 *   return:  hv's output host_descriptor
 *   hv(in): a PT_HOST_VARS structure created by pt_host_info
 */

PT_NODE *
pt_get_output_host_descr (PT_HOST_VARS * hv)
{
  if (hv)
    {
      return hv->out_descr;
    }
  else
    {
      return NULL;
    }
}
#endif

/*
 * pt_set_update_object () - convert update statement to
 *                           update object statement
 *   return: none
 *   parser(in): the parser context
 *   node(in/out): an esql statement in parse tree form
 */

void
pt_set_update_object (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *hostvar;

  parser_free_tree (parser, node->info.update.spec);
  node->info.update.spec = NULL;
  hostvar = parser_new_node (parser, PT_HOST_VAR);
  hostvar->info.host_var.str = pt_append_string (parser, NULL, "?");
  node->info.update.object_parameter = hostvar;
}

/*
 * pt_chop_trailing_dots () - return copy of string with
 * 			      its trailing dots removed
 *   return: copy of msg with any trailing dots removed if all OK,
 *           NULL otherwise
 *   parser(in): the parser context
 *   msg(in) : a null-terminated character string
 */

char *
pt_chop_trailing_dots (PARSER_CONTEXT * parser, const char *msg)
{
  char *c, *s = NULL;
  int l;

  assert (parser != NULL);

  if (!msg || (l = strlen (msg)) <= 0)
    {
      return (char *) "NULL message string";
    }

  c = pt_append_string (parser, s, msg);
  s = &c[l - 1];
  while (char_isspace (*s) || *s == '.')
    {
      s--;
    }

  *(s + 1) = '\0';
  return c;
}

/*
 * pt_get_proxy_spec_name () - return a proxy query_spec's "from" entity name
 *   return: qspec's from entity name if all OK, NULL otherwise
 *   parser(in): the parser context
 *   qspec(in): a proxy's SELECT query specification
 */

const char *
pt_get_proxy_spec_name (PARSER_CONTEXT * parser, const char *qspec)
{
  PT_NODE **qtree;
  const char *from_name = NULL;

  assert (parser != NULL);
  if (qspec)
    {
      qtree = parser_parse_string (parser, qspec);
      if (qtree && qtree[0])
	{
	  if (!pt_has_error (parser))
	    {
	      from_name = pt_get_spec_name (parser, qtree[0]);
	    }
	  parser_free_tree (parser, qtree[0]);
	}

      /* remove error which is occured in this function */
      pt_reset_error (parser);
      parser->flag.has_internal_error = 0;
    }
  return from_name;
}

/*
 * pt_register_orphan () - Accepts PT_NODE and puts it on the parser's
 * 	orphan list for subsequent freeing
 *   return: none
 *   parser(in):
 *   orphan(in):
 */
void
pt_register_orphan (PARSER_CONTEXT * parser, const PT_NODE * orphan)
{
  PT_NODE *dummy;

  if (orphan)
    {
      /* this node has already been freed. */
      if (orphan->node_type == PT_LAST_NODE_NUMBER)
	{
	  assert_release (false);
	  return;
	}

      dummy = parser_new_node (parser, PT_EXPR);
      dummy->info.expr.op = PT_NOT;	/* probably not necessary */
      dummy->info.expr.arg1 = (PT_NODE *) orphan;
      parser->orphans = parser_append_node (dummy, parser->orphans);
    }
}

/*
 * pt_register_orphan_db_value () - Accepts a db_value, wraps a PT_VALUE node
 * 	around it for convenience, and puts it on the parser's orphan
 * 	list for subsequent freeing
 *   return: none
 *   parser(in):
 *   orphan(in):
 */
void
pt_register_orphan_db_value (PARSER_CONTEXT * parser, const DB_VALUE * orphan)
{
  PT_NODE *dummy;

  if (orphan)
    {
      pr_clear_compressed_string ((DB_VALUE *) orphan);
      dummy = parser_new_node (parser, PT_VALUE);
      dummy->info.value.db_value_is_in_workspace = 1;
      dummy->info.value.db_value = *orphan;	/* structure copy */
      parser->orphans = parser_append_node (dummy, parser->orphans);
    }
}

/*
 * pt_register_false_query () - Puts a query pt_to_false_subquery () folded on the parser's list of the queries kept
 *				for printing (PT_VALUE_INFO.false_query), which only parser_free_parser () frees
 *   return: query, or NULL on an out of memory error
 *   parser(in): the parser that owns the query
 *   query(in):
 *
 * Note: unlike the orphans (pt_free_orphans ()), the query is not freed after an execution, since the tree that holds
 *	 its value can be printed again when it is executed again
 */
PT_NODE *
pt_register_false_query (PARSER_CONTEXT * parser, PT_NODE * query)
{
  PT_NODE *holder;

  if (query == NULL)
    {
      return NULL;
    }

  holder = parser_new_node (parser, PT_EXPR);
  if (holder == NULL)
    {
      return NULL;
    }

  holder->info.expr.op = PT_NOT;
  holder->info.expr.arg1 = query;
  parser->false_queries = parser_append_node (holder, parser->false_queries);

  return query;
}

/*
 * pt_free_orphans () - Frees all of the registered orphans
 *   return:
 *   parser(in):
 */
void
pt_free_orphans (PARSER_CONTEXT * parser)
{
  PT_NODE *ptr, *next;

  ptr = parser->orphans;
  while (ptr)
    {
      next = ptr->next;
      ptr->next = NULL;		/* cut off link */
      parser_free_tree (parser, ptr);
      ptr = next;		/* next to the link */
    }

  parser->orphans = NULL;
}

/*
 * pt_free_escape_char () - Frees the escape sequence of a PT_LIKE node and
 *                          leaves only the LIKE pattern in the parse tree.
 *   parser(in):
 *   like(in):
 *   pattern(in):
 *   escape(in):
 */
void
pt_free_escape_char (PARSER_CONTEXT * const parser, PT_NODE * const like, PT_NODE * const pattern,
		     PT_NODE * const escape)
{
  PT_NODE *const save_arg2 = like->info.expr.arg2;

  assert (escape != NULL);
  assert (PT_IS_EXPR_NODE_WITH_OPERATOR (save_arg2, PT_LIKE_ESCAPE));
  assert (save_arg2->info.expr.arg1 == pattern);
  assert (save_arg2->info.expr.arg2 == escape);

  save_arg2->info.expr.arg1 = NULL;
  parser_free_tree (parser, save_arg2);

  like->info.expr.arg2 = pattern;
}

/*
 * pt_sort_spec_cover () -
 *   return:  true or false
 *   cur_list(in): current PT_SORT_SPEC list pointer
 *   new_list(in): new PT_SORT_SPEC list pointer
 */

bool
pt_sort_spec_cover (PT_NODE * cur_list, PT_NODE * new_list)
{
  PT_NODE *s1, *s2;
  QFILE_TUPLE_VALUE_POSITION *p1, *p2;

  if (new_list == NULL)
    {
      return false;
    }

  for (s1 = cur_list, s2 = new_list; s1 && s2; s1 = s1->next, s2 = s2->next)
    {
      p1 = &(s1->info.sort_spec.pos_descr);
      p2 = &(s2->info.sort_spec.pos_descr);

      if (p1->pos_no <= 0)
	{
	  s1 = NULL;		/* mark as end-of-sort */
	}

      if (p2->pos_no <= 0)
	{
	  s2 = NULL;		/* mark as end-of-sort */
	}

      /* end-of-sort check */
      if (s1 == NULL || s2 == NULL)
	{
	  break;
	}

      /* equality check */
      if (p1->pos_no != p2->pos_no || s1->info.sort_spec.asc_or_desc != s2->info.sort_spec.asc_or_desc
	  || (s1->info.sort_spec.nulls_first_or_last != s2->info.sort_spec.nulls_first_or_last))
	{
	  return false;
	}
    }

  return (s2 == NULL) ? true : false;
}

/*
 * pt_sort_spec_cover_min_max () -
 *   return:  true or false
 *   cur_list(in): current PT_SORT_SPEC list pointer
 *   new_list(in): new PT_SORT_SPEC list pointer
 */

bool
pt_sort_spec_cover_for_min_max (PARSER_CONTEXT * parser, PT_NODE * tree, PT_NODE * cur_list, PT_NODE * new_list)
{
  PT_NODE *s1, *s2;
  QFILE_TUPLE_VALUE_POSITION *p1, p2;

  if (new_list == NULL || cur_list == NULL)
    {
      return false;
    }

  for (s1 = cur_list, s2 = new_list; s1 && s2; s1 = s1->next, s2 = s2->next)
    {
      p1 = &(s1->info.sort_spec.pos_descr);
      if (s2->node_type != PT_NAME)
	{
	  return false;
	}
      pt_to_pos_descr (parser, &p2, s2, tree, NULL, true);

      if (p1->pos_no <= 0)
	{
	  s1 = NULL;		/* mark as end-of-sort */
	}

      if (p2.pos_no <= 0)
	{
	  s2 = NULL;		/* mark as end-of-sort */
	}

      /* end-of-sort check */
      if (s1 == NULL || s2 == NULL)
	{
	  break;
	}

      /* equality check */
      if (p1->pos_no != p2.pos_no)
	{
	  return false;
	}
    }

  return true;
}

/* pt_enter_packing_buf() - mark the beginning of another level of packing
 *   return: none
 */
void
pt_enter_packing_buf (void)
{
  ++packing_level;
}

/* pt_alloc_packing_buf() - allocate space for packing
 *   return: pointer to the allocated space if all OK, NULL otherwise
 *   size(in): the amount of space to be allocated
 */
char *
pt_alloc_packing_buf (int size)
{
  char *res;
  HL_HEAPID heap_id;
  int i;

  if (size <= 0)
    {
      return NULL;
    }

  if (packing_heap == NULL)
    {
      packing_heap_num_slot = PACKING_MMGR_BLOCK_SIZE;
      packing_heap = (HL_HEAPID *) calloc (packing_heap_num_slot, sizeof (HL_HEAPID));
      if (packing_heap == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  PACKING_MMGR_BLOCK_SIZE * sizeof (HL_HEAPID));
	  return NULL;
	}
    }
  else if (packing_heap_num_slot == packing_level - 1)
    {
      size_t new_size = (packing_heap_num_slot + PACKING_MMGR_BLOCK_SIZE) * sizeof (HL_HEAPID);
      HL_HEAPID *new_packing_heap = (HL_HEAPID *) realloc (packing_heap, new_size);

      if (new_packing_heap == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return NULL;
	}
      packing_heap = new_packing_heap;
      packing_heap_num_slot += PACKING_MMGR_BLOCK_SIZE;

      for (i = 0; i < PACKING_MMGR_BLOCK_SIZE; i++)
	{
	  packing_heap[packing_heap_num_slot - i - 1] = 0;
	}
    }

  heap_id = packing_heap[packing_level - 1];
  if (heap_id == 0)
    {
      heap_id = db_create_ostk_heap (PACKING_MMGR_CHUNK_SIZE);
      packing_heap[packing_level - 1] = heap_id;
    }

  if (heap_id == 0)
    {
      /* make sure an error is set, one way or another */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) PACKING_MMGR_CHUNK_SIZE);
      res = NULL;
    }
  else
    {
      res = (char *) db_ostk_alloc (heap_id, size);
    }

  if (res == NULL)
    {
      qp_Packing_er_code = -1;
    }

  return res;
}

/* pt_free_packing_buf() - free packing space
 *   return: none
 *   slot(in): index of the packing space
 */
static void
pt_free_packing_buf (int slot)
{
  /* the signatures the level of the slot (slot + 1) and the levels it entered allocated */
  while (packing_signatures != NULL && packing_signatures->level > slot)
    {
      PL_SIGNATURE_TYPE *sig = packing_signatures->sig;

      packing_signatures = packing_signatures->next;
      sig->~pl_signature ();
    }

  /* a level that allocated nothing, or could not get its slot, can be above the last slot */
  if (packing_heap && slot >= 0 && slot < packing_heap_num_slot && packing_heap[slot])
    {
      db_destroy_ostk_heap (packing_heap[slot]);
      packing_heap[slot] = 0;
    }
}

/* pt_add_packing_signature() - destroy a signature when the packing level it was allocated at ends
 *   return: NO_ERROR, or ER_FAILED if no space is left for packing
 *   sig(in): a signature in the packing buffer, such as that of a stored procedure call of an XASL
 *
 * Note: an XASL goes with its packing buffer, and the destructors of what it holds are not called. The strings and
 *	 arrays a signature owns are outside the buffer (db_private_alloc ()), so each XASL that calls a stored procedure
 *	 left them behind (CBRD-27976).
 */
int
pt_add_packing_signature (PL_SIGNATURE_TYPE * sig)
{
  PT_PACKING_SIGNATURE *entry;

  assert (packing_level > 0);

  entry = (PT_PACKING_SIGNATURE *) pt_alloc_packing_buf (sizeof (PT_PACKING_SIGNATURE));
  if (entry == NULL)
    {
      return ER_FAILED;
    }

  entry->sig = sig;
  entry->level = packing_level;
  entry->next = packing_signatures;
  packing_signatures = entry;

  return NO_ERROR;
}

/* pt_exit_packing_buf() - mark the end of another level of packing
 *   return: none
 */
void
pt_exit_packing_buf (void)
{
  --packing_level;
  pt_free_packing_buf (packing_level);
}

/* pt_final_packing_buf() - free all resources for packing
 *   return: none
 */
void
pt_final_packing_buf (void)
{
  int i;

  for (i = 0; i < packing_level; i++)
    {
      pt_free_packing_buf (i);
    }

  free_and_init (packing_heap);
  packing_level = packing_heap_num_slot = 0;
}



/*
 *
 * Function group:
 * Query process regulator
 *
 */


/*
 * regu_set_error_with_zero_args () -
 *   return:
 *   err_type(in)       : error code
 *
 * Note: Error reporting function for error messages with no arguments.
 */
void
regu_set_error_with_zero_args (int err_type)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err_type, 0);
  qp_Packing_er_code = err_type;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * regu_set_error_with_one_args () -
 *   return:
 *   err_type(in)       : error code
 *   infor(in)  : message
 *
 * Note: Error reporting function for error messages with one string argument.
 */
void
regu_set_error_with_one_args (int err_type, const char *infor)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err_type, 1, infor);
  qp_Packing_er_code = err_type;
}

/*
 * regu_set_global_error () -
 *   return:
 *
 * Note: Set the client side query processor global error code.
 */
void
regu_set_global_error (void)
{
  qp_Packing_er_code = ER_REGU_SYSTEM;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * pt_cast_limit_operand () - wrap an operand of a LIMIT value in CAST (... AS DOUBLE)
 *   return: none
 *   parser(in):
 *   arg(in/out): the operand, the cast on return
 */
static void
pt_cast_limit_operand (PARSER_CONTEXT * parser, PT_NODE ** arg)
{
  PT_NODE *cast;

  cast = pt_wrap_with_cast_op (parser, *arg, PT_TYPE_DOUBLE, 0, 0, NULL);
  if (cast == NULL)
    {
      return;
    }

  if ((*arg)->node_type == PT_HOST_VAR)
    {
      /* a cast of the rule, not of the text: the position keeps the type the value was bound with, so that the next
       * execution of another type does not bind into DOUBLE */
      (*arg)->info.host_var.rule_cast = true;
    }
  *arg = cast;
}

/*
 * pt_limit_is_string () - whether an operand of a LIMIT value is a string
 *   return: true when it is
 *   parser(in):
 *   node(in): the operand
 *
 * Note: Under a bind type signature a host variable stays MAYBE, so its type is read from the bound value. A PL/CSQL
 *       variable has no value at compile time and may be a string.
 */
static bool
pt_limit_is_string (const PARSER_CONTEXT * parser, const PT_NODE * node)
{
  int index;

  if (node == NULL || node->node_type == PT_EXPR)
    {
      return false;
    }

  if (PT_IS_CHAR_STRING_TYPE (node->type_enum))
    {
      return true;
    }

  if (node->node_type != PT_HOST_VAR)
    {
      return false;
    }

  if (parser->flag.is_parsing_static_sql)
    {
      return true;
    }

  index = node->info.host_var.index;
  return (parser->host_variables != NULL && index >= 0 && index < parser->host_var_count
	  && TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (&parser->host_variables[index])));
}

/*
 * pt_cast_limit_string_operands () - cast the string operands of a + in the user's LIMIT values to DOUBLE
 *   return: none
 *   parser(in):
 *   limit(in/out): the values
 *
 * Note: Two strings bound to + concatenate ('2' + '2' is '22'). The cast is the one the type checking gives a
 *       string added to a number ('2' + 1 is 3).
 */
void
pt_cast_limit_string_operands (PARSER_CONTEXT * parser, PT_NODE * limit)
{
  PT_NODE *node;

  for (node = limit; node != NULL; node = node->next)
    {
      if (node->node_type != PT_EXPR)
	{
	  continue;
	}

      pt_cast_limit_string_operands (parser, node->info.expr.arg1);
      pt_cast_limit_string_operands (parser, node->info.expr.arg2);
      if (node->info.expr.op == PT_PLUS)
	{
	  if (pt_limit_is_string (parser, node->info.expr.arg1))
	    {
	      pt_cast_limit_operand (parser, &node->info.expr.arg1);
	    }

	  if (pt_limit_is_string (parser, node->info.expr.arg2))
	    {
	      pt_cast_limit_operand (parser, &node->info.expr.arg2);
	    }
	}
    }
}

/*
 * pt_limit_has_host_var () - whether a LIMIT value has a host variable
 *   return: true when it has
 *   node(in): a host variable, a literal or an arithmetic of them (the LIMIT grammar allows nothing else)
 */
static bool
pt_limit_has_host_var (const PT_NODE * node)
{
  if (node != NULL && node->node_type == PT_EXPR)
    {
      return pt_limit_has_host_var (node->info.expr.arg1) || pt_limit_has_host_var (node->info.expr.arg2);
    }
  return node != NULL && node->node_type == PT_HOST_VAR;
}

/*
 * pt_cast_limit_rewritten_sum () - cast the string operands of a sum the rewrite builds over LIMIT values to DOUBLE
 *                                  and mark the sum so that an overflow gives the BIGINT maximum
 *   return: true when an operand has a host variable, false for a sum of literals
 *   parser(in):
 *   sum(in/out): the offset + count of a numbering predicate, or the sum a UNION pushes down to its arms
 *
 * Note: Every path reads the sum the same way: an overflow gives the BIGINT maximum (PT_EXPR_INFO_LIMIT_SUM), so
 *       LIMIT 5, 9223372036854775807 reads from row 6 instead of failing at the scan open of one path only.
 */
bool
pt_cast_limit_rewritten_sum (PARSER_CONTEXT * parser, PT_NODE * sum)
{
  if (pt_limit_is_string (parser, sum->info.expr.arg1))
    {
      pt_cast_limit_operand (parser, &sum->info.expr.arg1);
    }

  if (pt_limit_is_string (parser, sum->info.expr.arg2))
    {
      pt_cast_limit_operand (parser, &sum->info.expr.arg2);
    }

  PT_EXPR_INFO_SET_FLAG (sum, PT_EXPR_INFO_LIMIT_SUM);
  return pt_limit_has_host_var (sum->info.expr.arg1) || pt_limit_has_host_var (sum->info.expr.arg2);
}

/*
 * pt_limit_to_numbering_expr () -rewrite limit expr to xxx_num() expr
 *   return: expr node with numbering
 *   limit(in): limit node
 *   num_op(in):
 *   is_gry_num(in):
 *
 */
PT_NODE *
pt_limit_to_numbering_expr (PARSER_CONTEXT * parser, PT_NODE * limit, PT_OP_TYPE num_op, bool is_gby_num)
{
  PT_NODE *lhs, *sum, *part1, *part2, *node;
  DB_VALUE sum_val;
  bool sum_cast;

  db_make_null (&sum_val);

  if (limit == NULL)
    {
      return NULL;
    }

  lhs = sum = part1 = part2 = node = NULL;

  if (is_gby_num == true)
    {
      lhs = parser_new_node (parser, PT_FUNCTION);
      if (lhs != NULL)
	{
	  lhs->type_enum = PT_TYPE_INTEGER;
	  lhs->info.function.function_type = PT_GROUPBY_NUM;
	  lhs->info.function.arg_list = NULL;
	  lhs->info.function.all_or_distinct = PT_ALL;
	}
    }
  else
    {
      lhs = parser_new_node (parser, PT_EXPR);
      if (lhs != NULL)
	{
	  lhs->info.expr.op = num_op;
	}
    }

  if (lhs == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      return NULL;
    }

  if (limit->next == NULL)
    {
      node = parser_new_node (parser, PT_EXPR);
      if (node == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  goto error_exit;
	}

      if (is_gby_num)
	{
	  PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_GROUPBYNUM_LIMIT);
	}
      node->info.expr.op = PT_LE;
      node->info.expr.arg1 = lhs;
      lhs = NULL;

      node->info.expr.arg2 = parser_copy_tree (parser, limit);
      if (node->info.expr.arg2 == NULL)
	{
	  goto error_exit;
	}
      if (parser->flag.is_parsing_static_sql)
	{
	  /* the predicate may be printed and parsed again without the LIMIT clause */
	  pt_cast_limit_string_operands (parser, node->info.expr.arg2);
	}
    }
  else
    {
      part1 = parser_new_node (parser, PT_EXPR);
      if (part1 == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  goto error_exit;
	}

      part1->info.expr.op = PT_GT;
      part1->type_enum = PT_TYPE_LOGICAL;
      part1->info.expr.arg1 = lhs;
      lhs = NULL;

      part1->info.expr.arg2 = parser_copy_tree (parser, limit);
      if (part1->info.expr.arg2 == NULL)
	{
	  goto error_exit;
	}
      if (parser->flag.is_parsing_static_sql)
	{
	  pt_cast_limit_string_operands (parser, part1->info.expr.arg2);
	}

      part2 = parser_new_node (parser, PT_EXPR);
      if (part2 == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  goto error_exit;
	}

      part2->info.expr.op = PT_LE;
      part2->type_enum = PT_TYPE_LOGICAL;
      part2->info.expr.arg1 = parser_copy_tree (parser, part1->info.expr.arg1);
      if (part2->info.expr.arg1 == NULL)
	{
	  goto error_exit;
	}

      sum = parser_new_node (parser, PT_EXPR);
      if (sum == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  goto error_exit;
	}

      sum->info.expr.op = PT_PLUS;
      sum->info.expr.arg1 = parser_copy_tree (parser, limit);
      sum->info.expr.arg2 = parser_copy_tree (parser, limit->next);
      if (sum->info.expr.arg1 == NULL || sum->info.expr.arg2 == NULL)
	{
	  goto error_exit;
	}

      sum_cast = pt_cast_limit_rewritten_sum (parser, sum);
      if (parser->flag.is_parsing_static_sql)
	{
	  pt_cast_limit_string_operands (parser, sum);
	}

      /* a sum without a host variable adds in NUMERIC as it did (LIMIT 9223372036854775806 + 1, 1) */
      if (!sum_cast)
	{
	  sum->type_enum = PT_TYPE_NUMERIC;
	  sum->data_type = parser_new_node (parser, PT_DATA_TYPE);
	  if (sum->data_type == NULL)
	    {
	      PT_INTERNAL_ERROR (parser, "allocate new node");
	      goto error_exit;
	    }

	  sum->data_type->type_enum = PT_TYPE_NUMERIC;
	  sum->data_type->info.data_type.precision = DB_MAX_NUMERIC_PRECISION;
	  sum->data_type->info.data_type.dec_precision = 0;
	}

      if (limit->node_type == PT_VALUE && limit->next->node_type == PT_VALUE)
	{
	  pt_evaluate_tree (parser, sum, &sum_val, 1);
	  part2->info.expr.arg2 = pt_dbval_to_value (parser, &sum_val);
	  if (part2->info.expr.arg2 == NULL)
	    {
	      goto error_exit;
	    }

	  parser_free_tree (parser, sum);
	}
      else
	{
	  part2->info.expr.arg2 = sum;
	}
      sum = NULL;

      node = parser_new_node (parser, PT_EXPR);
      if (node == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  goto error_exit;
	}

      if (is_gby_num)
	{
	  PT_EXPR_INFO_SET_FLAG (part1, PT_EXPR_INFO_GROUPBYNUM_LIMIT);
	  PT_EXPR_INFO_SET_FLAG (part2, PT_EXPR_INFO_GROUPBYNUM_LIMIT);
	}
      node->info.expr.op = PT_AND;
      node->type_enum = PT_TYPE_LOGICAL;
      node->info.expr.arg1 = part1;
      node->info.expr.arg2 = part2;
    }

  return node;

error_exit:
  if (lhs)
    {
      parser_free_tree (parser, lhs);
    }
  if (sum)
    {
      parser_free_tree (parser, sum);
    }
  if (part1)
    {
      parser_free_tree (parser, part1);
    }
  if (part2)
    {
      parser_free_tree (parser, part2);
    }
  if (node)
    {
      parser_free_tree (parser, node);
    }

  return NULL;
}

/*
 * pt_to_null_ordering () - get null ordering from a sort spec
 * return : null ordering
 * sort_spec (in) : sort spec
 */
SORT_NULLS
pt_to_null_ordering (PT_NODE * sort_spec)
{
  assert_release (sort_spec != NULL);
  assert_release (sort_spec->node_type == PT_SORT_SPEC);

  switch (sort_spec->info.sort_spec.nulls_first_or_last)
    {
    case PT_NULLS_FIRST:
      return S_NULLS_FIRST;

    case PT_NULLS_LAST:
      return S_NULLS_LAST;

    case PT_NULLS_DEFAULT:
    default:
      break;
    }

  if (sort_spec->info.sort_spec.asc_or_desc == PT_ASC)
    {
      return S_NULLS_FIRST;
    }

  return S_NULLS_LAST;
}

bool
pt_is_internal_lob_direct_source_expr (const PT_NODE * node)
{
  if (node == NULL || node->node_type != PT_EXPR || !node->info.expr.is_lob_direct_target)
    {
      return false;
    }

  return node->info.expr.op == PT_BLOB_FROM_FILE || node->info.expr.op == PT_CLOB_FROM_FILE
    || node->info.expr.op == PT_BFILE_TO_BLOB || node->info.expr.op == PT_CFILE_TO_CLOB
    || node->info.expr.op == PT_BIT_TO_BLOB || node->info.expr.op == PT_CHAR_TO_BLOB
    || node->info.expr.op == PT_CHAR_TO_CLOB;
}

/*
 * pt_is_internal_lob_file_source_expr () - Is node a BLOB/CLOB/BFILE/CFILE_FROM_FILE expression?
 */
bool
pt_is_internal_lob_file_source_expr (const PT_NODE * node)
{
  if (node == NULL || node->node_type != PT_EXPR)
    {
      return false;
    }

  return node->info.expr.op == PT_BFILE_FROM_FILE || node->info.expr.op == PT_CFILE_FROM_FILE
    || node->info.expr.op == PT_BLOB_FROM_FILE || node->info.expr.op == PT_CLOB_FROM_FILE;
}

/*
 * pt_fold_internal_lob_direct_source () - Evaluate the direct Internal LOB source at *link into an auto parameter.
 */
static int
pt_fold_internal_lob_direct_source (PARSER_CONTEXT * parser, PT_NODE ** link)
{
  PT_NODE *source = *link;
  PT_NODE *file_arg = source->info.expr.arg1;
  PT_NODE *value_node;
  PT_NODE *host_var;
  PT_NODE *save_next;
  DB_VALUE value;
  DB_VALUE path;
  int marker;
  int error = NO_ERROR;

  db_make_null (&value);
  if ((source->info.expr.op == PT_CFILE_TO_CLOB && PT_IS_EXPR_NODE_WITH_OPERATOR (file_arg, PT_CFILE_FROM_FILE))
      || (source->info.expr.op == PT_BFILE_TO_BLOB && PT_IS_EXPR_NODE_WITH_OPERATOR (file_arg, PT_BFILE_FROM_FILE)))
    {
      /* name the file as CLOB/BLOB_FROM_FILE does: the ES copy *FILE_FROM_FILE makes belongs to this transaction
       * and would be gone when a later execution reuses the folded value */
      db_make_null (&path);
      pt_evaluate_tree (parser, file_arg->info.expr.arg1, &path, 1);
      if (!pt_has_error (parser))
	{
	  error = (source->info.expr.op == PT_CFILE_TO_CLOB
		   ? db_clob_from_file_pending (&path, &value) : db_blob_from_file_pending (&path, &value));
	  if (error != NO_ERROR)
	    {
	      PT_ERRORc (parser, source, er_msg ());
	    }
	}
      pr_clear_value (&path);
    }
  else
    {
      pt_evaluate_tree (parser, source, &value, 1);
    }
  if (pt_has_error (parser))
    {
      ASSERT_ERROR_AND_SET (error);
      pr_clear_value (&value);
      return error;
    }

  marker = db_value_get_internal_lob_marker (&value);

  value_node = pt_dbval_to_value (parser, &value);
  pr_clear_value (&value);
  if (value_node == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  /* Rewrite first, free the old source only on success: on failure *link must keep pointing at a live node so the
   * caller's statement teardown frees it exactly once, not at a dangling one. */
  save_next = source->next;
  value_node->next = NULL;
  host_var = pt_rewrite_to_auto_param (parser, value_node);
  if (host_var == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }
  source->next = NULL;
  parser_free_tree (parser, source);
  if (marker != DB_VALUE_INTERNAL_LOB_MARKER_NONE)
    {
      db_value_mark_internal_lob (&parser->host_variables[host_var->info.host_var.index], marker);
    }
  host_var->next = save_next;
  *link = host_var;

  return NO_ERROR;
}

int
pt_fold_internal_lob_direct_source_values (PARSER_CONTEXT * parser, PT_NODE ** values)
{
  PT_NODE **link;
  int error;

  if (values == NULL)
    {
      return NO_ERROR;
    }

  for (link = values; *link != NULL; link = &(*link)->next)
    {
      if (pt_is_internal_lob_direct_source_expr (*link))
	{
	  error = pt_fold_internal_lob_direct_source (parser, link);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * pt_fold_internal_lob_direct_source_assignments () - Evaluate direct Internal LOB source assignment RHS values.
 *
 * The value is auto-parameterized here because the generic auto-parameterizer skips qualified MERGE assignment LHS
 * nodes; execution can then swap the host value for a DML slot streamed with the statement.
 */
int
pt_fold_internal_lob_direct_source_assignments (PARSER_CONTEXT * parser, PT_NODE * assignments)
{
  PT_NODE *assign;
  int error;

  for (assign = assignments; assign != NULL; assign = assign->next)
    {
      if (PT_IS_ASSIGN_NODE (assign) && pt_is_internal_lob_direct_source_expr (assign->info.expr.arg2))
	{
	  error = pt_fold_internal_lob_direct_source (parser, &assign->info.expr.arg2);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * pt_create_param_for_value () - Creates a PT_NODE to be used as a host
 *                                variable that replaces an existing value
 *   return: the node or NULL on error
 *   parser(in):
 *   value(in): the value to be replaced
 *   host_var_index(in): the index of the host variable that replaces the value
 */
static PT_NODE *
pt_create_param_for_value (PARSER_CONTEXT * parser, PT_NODE * value, int host_var_index)
{
  PT_NODE *host_var = parser_new_node (parser, PT_HOST_VAR);
  if (host_var == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      return NULL;
    }

  host_var->type_enum = value->type_enum;
  host_var->expected_domain = value->expected_domain;
  /* a collection's data_type is a list of its element types */
  host_var->data_type = parser_copy_tree_list (parser, value->data_type);
  host_var->info.host_var.var_type = PT_HOST_IN;
  host_var->info.host_var.str = pt_append_string (parser, NULL, "?");
  if (PT_IS_VALUE_NODE (value) && value->info.value.host_var_index != -1)
    {
      /* this value come from a host_var, we just need restore host_var. */
      host_var->info.host_var.index = value->info.value.host_var_index;
      assert (host_var->info.host_var.index < parser->host_var_count);
    }
  else
    {
      host_var->info.host_var.index = host_var_index;
    }
  host_var->expr_before_const_folding = value->expr_before_const_folding;

  return host_var;
}

/*
 * pt_rewrite_to_auto_param () - Rewrites a value to a host variable and fills
 *                               in the value of the new host variable in the
 *                               auto parameters values array
 *   return: the new node or NULL on error
 *   parser(in):
 *   value(in): the value to be replaced by a host variable parameter
 */
/*
 * pt_grow_host_var_positions () - CBRD-27583: once a compilation assigned the positions of its bind type signature
 *   (host_var_derived_from), the per-position arrays cover every position, host_var_count + auto_param_count, the
 *   auto-parameters and derived positions after the user's included. A position from old_count on has no expected
 *   domain, no compiled domain and no user position.
 */
static int
pt_grow_host_var_positions (PARSER_CONTEXT * parser, int old_count, int count)
{
  const int first_derived = parser->host_var_derived_from == NULL ? 0 : old_count;
  const int first_pad = parser->host_var_derived_pads == NULL ? 0 : first_derived;
  int *derived_from = (int *) realloc (parser->host_var_derived_from, count * sizeof (int));
  if (derived_from == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  parser->host_var_derived_from = derived_from;
  bool *pads = (bool *) realloc (parser->host_var_derived_pads, count * sizeof (bool));
  if (pads == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  parser->host_var_derived_pads = pads;
  TP_DOMAIN **expected = (TP_DOMAIN **) realloc (parser->host_var_expected_domains, count * sizeof (TP_DOMAIN *));
  if (expected == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  parser->host_var_expected_domains = expected;
  /* the compiled domains exist only in the compilation of a bind type signature */
  TP_DOMAIN **compiled = NULL;
  if (parser->host_var_compiled_domains != NULL)
    {
      compiled = (TP_DOMAIN **) realloc (parser->host_var_compiled_domains, count * sizeof (TP_DOMAIN *));
      if (compiled == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      parser->host_var_compiled_domains = compiled;
    }
  for (int k = first_derived; k < count; k++)
    {
      derived_from[k] = -1;
    }
  for (int k = first_pad; k < count; k++)
    {
      pads[k] = false;
    }
  for (int k = MAX (old_count, parser->host_var_count); k < count; k++)
    {
      expected[k] = NULL;
      if (compiled != NULL)
	{
	  compiled[k] = NULL;
	}
    }
  return NO_ERROR;
}

PT_NODE *
pt_rewrite_to_auto_param (PARSER_CONTEXT * parser, PT_NODE * value)
{
  PT_NODE *host_var = NULL;
  DB_VALUE *host_var_val = NULL;
  DB_VALUE *val = NULL;
  int count_to_realloc = 0;
  DB_VALUE *larger_host_variables = NULL;

  assert (pt_is_const_not_hostvar (value));

  /* The index number of auto-parameterized host variables starts after the last one of the user-specified host
   * variables. */
  host_var = pt_create_param_for_value (parser, value, parser->host_var_count + parser->auto_param_count);
  if (host_var == NULL)
    {
      goto error_exit;
    }

  PT_NODE_MOVE_NUMBER_OUTERLINK (host_var, value);

  if (PT_IS_VALUE_NODE (value) && value->info.value.host_var_index != -1)
    {
      /* this value come from a host_var, realloc is not needed. */
      assert (host_var->info.host_var.index < parser->host_var_count);
    }
  else
    {
      /* Expand parser->host_variables by realloc */
      count_to_realloc = parser->host_var_count + parser->auto_param_count + 1;
      /* We actually allocate around twice more than needed so that we don't do useless copies too often. */
      count_to_realloc = (count_to_realloc / 2) * 4;
      if (count_to_realloc == 0)
	{
	  count_to_realloc = 1;
	}
      larger_host_variables = (DB_VALUE *) realloc (parser->host_variables, count_to_realloc * sizeof (DB_VALUE));
      if (larger_host_variables == NULL)
	{
	  PT_ERRORm (parser, value, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  goto error_exit;
	}
      parser->host_variables = larger_host_variables;
      ++parser->auto_param_count;
      larger_host_variables = NULL;
      if (parser->host_var_derived_from != NULL
	  && pt_grow_host_var_positions (parser, parser->host_var_count + parser->auto_param_count - 1,
					 parser->host_var_count + parser->auto_param_count) != NO_ERROR)
	{
	  PT_ERRORm (parser, value, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	  goto error_exit;
	}

      /* Copy the DB_VALUE to parser->host_variables */
      host_var_val = parser->host_variables + host_var->info.host_var.index;
      db_make_null (host_var_val);
      val = pt_value_to_db (parser, value);
      if (val != NULL && pr_clone_value (val, host_var_val) != NO_ERROR)
	{
	  PT_ERRORc (parser, value, er_msg ());
	}
    }
  parser_free_tree (parser, value);

  return host_var;

error_exit:
  if (host_var != NULL)
    {
      parser_free_tree (parser, host_var);
      host_var = NULL;
    }
  return NULL;
}

/*
 * pt_host_var_value_domain () - CBRD-27583: the domain of the value bound at user position index for the compilation
 *   of a bind type signature (the value's, or the type header of the NULL a SELECT compilation binds); the NULL
 *   domain for a NULL value, the floating point numeric for a NUMERIC and the floating BIT for a BIT at a user position
 */
TP_DOMAIN *
pt_host_var_value_domain (PARSER_CONTEXT * parser, int index)
{
  DB_VALUE *val = &parser->host_variables[index];
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (val);
  if ((type == DB_TYPE_NUMERIC || type == DB_TYPE_BIT) && index < parser->host_var_count)
    {
      /* the signature carries no precision and scale: the plan serves NUMERIC values of any, and fixed BIT values of
       * any length (a plan of the first value's BIT(n) cut a longer setBytes to n bits) */
      return tp_domain_resolve_default (type);
    }
  return type == DB_TYPE_NULL ? &tp_Null_domain : tp_domain_cache (tp_domain_resolve_value (val, NULL));
}

/*
 * pt_type_host_var_by_value () - CBRD-27583: in the compilation of a bind type signature, an untyped (MAYBE) user host
 *   variable that its context does not type (no expected domain, none recorded for its position) takes the type of
 *   its value, as a literal of the value would have (a NULL value the NULL type); the position compiles as
 *   value-typed. Never under set_host_var: that compilation consumes the values and keeps the types it was given.
 *   Returns whether hv was typed.
 */
bool
pt_type_host_var_by_value (PARSER_CONTEXT * parser, PT_NODE * hv)
{
  if (hv == NULL || hv->node_type != PT_HOST_VAR || hv->type_enum != PT_TYPE_MAYBE || parser->flag.set_host_var != 0
      || hv->info.host_var.var_type != PT_HOST_IN || hv->info.host_var.index >= parser->host_var_count
      || parser->host_variables == NULL || parser->host_var_compiled_domains == NULL
      || parser->host_var_expected_domains == NULL || hv->expected_domain != NULL
      || TP_DOMAIN_TYPE (parser->host_var_expected_domains[hv->info.host_var.index]) != DB_TYPE_UNKNOWN)
    {
      return false;
    }
  TP_DOMAIN *domain = pt_host_var_value_domain (parser, hv->info.host_var.index);
  hv->info.host_var.typed_by_value = true;
  if (TP_DOMAIN_TYPE (domain) == DB_TYPE_NULL)
    {
      /* pt_db_to_type_enum gives no type for it */
      hv->type_enum = PT_TYPE_NULL;
      return true;
    }
  hv->type_enum = pt_db_to_type_enum (TP_DOMAIN_TYPE (domain));
  parser_free_tree (parser, hv->data_type);
  hv->data_type = pt_domain_to_data_type (parser, domain);
  return true;
}

/*
 * pt_host_var_sent_domain () - CBRD-27583: the domain of what the client sends at a CHAR position, the value
 *   bound at position index: a VARCHAR as it is (pt_set_host_variables keeps it), any other cast into the CHAR. A
 *   compilation's typed NULL stands for a value of its type (db_bind_value_types), a NULL is a plain one.
 */
TP_DOMAIN *
pt_host_var_sent_domain (PARSER_CONTEXT * parser, int index, TP_DOMAIN * expected)
{
  return DB_VALUE_DOMAIN_TYPE (&parser->host_variables[index]) == DB_TYPE_VARCHAR
    ? pt_host_var_value_domain (parser, index) : expected;
}

/* CBRD-27583: whether a position after the user's is a derived position (pt_assign_host_var_positions) */
bool
pt_is_derived_host_var (const PARSER_CONTEXT * parser, int index)
{
  return parser->host_var_derived_from != NULL && index >= parser->host_var_count
    && index < parser->host_var_count + parser->auto_param_count && parser->host_var_derived_from[index] >= 0;
}

/*
 * pt_padded_host_var_position_exists () - CBRD-27583: whether a translation already gave user position user a
 *   bind copy's derived position of domain: a later translation's copy reads it, it makes none
 */
bool
pt_padded_host_var_position_exists (const PARSER_CONTEXT * parser, int user, TP_DOMAIN * domain)
{
  for (int k = parser->host_var_count; k < parser->host_var_count + parser->auto_param_count; k++)
    {
      if (pt_is_padded_host_var (parser, k) && parser->host_var_derived_from[k] == user
	  && tp_domain_match (parser->host_var_expected_domains[k], domain, TP_EXACT_MATCH))
	{
	  return true;
	}
    }
  return false;
}

/*
 * pt_is_padded_host_var () - CBRD-27583: whether position index is the derived position of a bind copy, whose
 *   CHAR(n) the client fills a VARCHAR value padded into (host_var_derived_pads)
 */
bool
pt_is_padded_host_var (const PARSER_CONTEXT * parser, int index)
{
  return pt_is_derived_host_var (parser, index) && parser->host_var_derived_pads != NULL
    && parser->host_var_derived_pads[index];
}

/*
 * pt_host_var_position_domain () - CBRD-27583: the domain the plan reads a user or derived position in: a
 *   context-typed user position's expected domain (a CHAR one's VARCHAR the client sends as it is), a derived
 *   position's (a CHAR one's as the derived bind gives it), a value-typed user position's compiled domain; NULL for
 *   none (an untyped position, an auto-parameter)
 */
TP_DOMAIN *
pt_host_var_position_domain (PARSER_CONTEXT * parser, int index)
{
  if (index < parser->host_var_count)
    {
      TP_DOMAIN *expected = parser->host_var_expected_domains != NULL ? parser->host_var_expected_domains[index] : NULL;
      TP_DOMAIN *compiled = parser->host_var_compiled_domains != NULL ? parser->host_var_compiled_domains[index] : NULL;
      if (!pt_host_var_is_context_typed (expected))
	{
	  return compiled;
	}
      return pt_host_var_is_char_typed (parser, index) && compiled != NULL
	&& TP_DOMAIN_TYPE (compiled) == DB_TYPE_VARCHAR ? compiled : expected;
    }
  if (pt_is_derived_host_var (parser, index))
    {
      /* shortcut: a context-typed user position of another type than CHAR casts its value before the compilation
       * sees it, not before the derived bind does - plan from the bound type if such a derived CHAR position appears */
      TP_DOMAIN *expected = parser->host_var_expected_domains[index];
      return pt_host_var_is_char_typed (parser, index) ? pt_host_var_sent_domain (parser, index, expected) : expected;
    }
  return NULL;
}

/*
 * pt_host_var_stand_in () - CBRD-27583: in the compilation of a bind type signature, the NULL bound at a
 *   comparison operand or at an NVL family operand compiles as a value of the domain it would take there (the
 *   comparison's mate, the node's domain without it): a NULL of that type, of a string the type a client sends a string
 *   in. Returns false for a type no client binds a value of (an object, a collection, an ENUM, a LOB) and for a fixed
 *   string, whose node a client's string makes varying (the NULL would not take the plan): the NULL keeps a signature
 *   of its own.
 */
bool
pt_host_var_stand_in (PARSER_CONTEXT * parser, int index, const TP_DOMAIN * domain)
{
  DB_VALUE *hv = &parser->host_variables[index];
  const DB_TYPE type = domain != NULL ? TP_DOMAIN_TYPE (domain) : DB_TYPE_NULL;
  if (type == DB_TYPE_VARCHAR)
    {
      /* a client's string is a CHAR of its charset and collation (CAS netval_to_dbval), a literal's alike */
      pr_clear_value (hv);
      db_value_domain_init (hv, DB_TYPE_CHAR, DB_DEFAULT_PRECISION, 0);
      db_string_put_cs_and_collation (hv, lang_get_client_charset (), lang_get_client_collation ());
      return true;
    }
  if (!TP_IS_NUMERIC_TYPE (type) && !TP_IS_DATE_OR_TIME_TYPE (type))
    {
      return false;
    }
  pr_clear_value (hv);
  db_value_domain_init (hv, type, domain->precision, domain->scale);
  return true;
}

/* the walk of pt_assign_host_var_positions: the open nodes from the statement down to the visited one */
typedef struct pt_host_var_position_walk PT_HOST_VAR_POSITION_WALK;
struct pt_host_var_position_walk
{
  PT_NODE **open;
  int depth;
  int capacity;
  bool *seen;			/* [host_var_count] the walk met the position's first node */
#if !defined (NDEBUG)
  TP_DOMAIN **checked;		/* [host_var_count] the domain type checking gave the position */
#endif
  bool assign;			/* the first pass of the compilation: the first node of a position decides its domain */
  int *kinds;			/* the classification before type checking (pt_classify_host_var_positions): [host_var_count]
				 * a bit per PT_HOST_VAR_CLASS of the position's occurrences, the bit 4 for a value stored
				 * into a column (pt_host_var_is_stored_value); NULL in the other passes */
  int error;
};

/* CBRD-27583: a host variable's user position, or -1 for an auto-parameter */
static int
pt_host_var_user_position (const PARSER_CONTEXT * parser, const PT_NODE * hv)
{
  const int index = hv->info.host_var.index;
  return index < parser->host_var_count ? index
    : pt_is_derived_host_var (parser, index) ? parser->host_var_derived_from[index] : -1;
}

/* CBRD-27583: whether a tree holds a host variable of another user position than *arg (a position compared with
 * itself, as qo_reduce_equality_terms leaves `? = ?` of one column's constant, holds none); *arg becomes -2 when so */
static PT_NODE *
pt_find_other_host_var (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *user = (int *) arg;
  if (node->node_type == PT_HOST_VAR && node->info.host_var.var_type == PT_HOST_IN)
    {
      const int position = pt_host_var_user_position (parser, node);
      if (position >= 0 && position != *user)
	{
	  *user = -2;
	  *continue_walk = PT_STOP_WALK;
	}
    }
  return node;
}

/* CBRD-27583: AGNOSTIC or NVL_ARG when operand is in such a slot of parent (pt_host_var_occurrence_class), else 0 */
static int
pt_null_operand_slot_class (const PT_NODE * operand, const PT_NODE * parent)
{
  if (parent != NULL && parent->node_type == PT_EXPR)
    {
      const PT_OP_TYPE op = parent->info.expr.op;
      const bool first = parent->info.expr.arg1 == operand;
      if ((op == PT_IS_NULL || op == PT_IS_NOT_NULL || op == PT_ISNULL) && first)
	{
	  return PT_HOST_VAR_CLASS_AGNOSTIC;
	}
      /* NVL2's first among them: its type takes part in the node's (nvl2 ('abc', i, s) is a VARCHAR) */
      if (((op == PT_NVL || op == PT_IFNULL || op == PT_COALESCE || op == PT_NVL2)
	   && (first || parent->info.expr.arg2 == operand)) || (op == PT_NVL2 && parent->info.expr.arg3 == operand))
	{
	  return PT_HOST_VAR_CLASS_NVL_ARG;
	}
    }
  return 0;
}

/*
 * pt_host_var_occurrence_class () - CBRD-27583: the kind of one occurrence of a host variable where a NULL
 *   cannot change the answer: the operand of IS [NOT] NULL or ISNULL (AGNOSTIC: only whether it is NULL is read), a
 *   comparison operand whose mate holds no bind of another position (COMPARE: a NULL compares UNKNOWN, or by <=> as
 *   NULL, with a value of any type), an NVL / IFNULL / COALESCE / NVL2 operand (NVL_ARG: the node's domain is the
 *   others' when it is NULL); 0 for any other. Every pass that walks a statement's positions classifies them with this
 *   one function.
 */
int
pt_host_var_occurrence_class (PARSER_CONTEXT * parser, PT_NODE * hv, PT_NODE * parent, PT_NODE * grandparent)
{
  const int slot = pt_null_operand_slot_class (hv, parent);
  if (slot != 0)
    {
      return slot;
    }
  if (parent != NULL && parent->node_type == PT_NAME && parent->info.name.constant_value == hv)
    {
      /* the operand of the equality qo_reduce_equality_terms read the column's value from */
      return PT_HOST_VAR_CLASS_COMPARE;
    }
  bool hv_is_lhs;
  PT_NODE *mate = pt_bind_comparison_mate (hv, parent, grandparent, &hv_is_lhs);
  if (mate == NULL)
    {
      return 0;
    }
  int user = pt_host_var_user_position (parser, hv);
  PT_NODE *next = mate->next;
  mate->next = NULL;
  (void) parser_walk_tree (parser, mate, pt_find_other_host_var, &user, NULL, NULL);
  mate->next = next;
  return user == -2 ? 0 : PT_HOST_VAR_CLASS_COMPARE;
}

/*
 * pt_check_host_var_occurrence () - CBRD-27583: an occurrence of an AGNOSTIC or NVL_ARG position after the
 *   classification (a rewrite, a later translation's copy) is in a slot of its kind: an AGNOSTIC position's value is
 *   only NULL or 1, and an NVL_ARG position's NULL takes the plan of PT_HOST_VAR_NULL_MATCHES, which a value consumer
 *   of another kind would read wrongly
 */
static void
pt_check_host_var_occurrence (PARSER_CONTEXT * parser, PT_NODE * hv, PT_NODE * parent, PT_NODE * grandparent)
{
#if !defined (NDEBUG)
  const int user = pt_host_var_user_position (parser, hv);
  const int stored = user >= 0 && parser->host_var_format_classes != NULL
    ? PT_HOST_VAR_CLASS (parser->host_var_format_classes[user]) : 0;
  /* a COMPARE position's can be any: its bind-time conversion is type checking's, and the rewrites after it read a NULL
   * as a NULL (a CAST_WRAP casts it to NULL; qo_reduce_equality_terms copies it into the column's other uses, read
   * only where `col = ?` held); an AGNOSTIC or NVL_ARG one's is in a slot of its kind, a CAST_WRAP in its place.
   * shortcut: a copy a row evaluates before the equality (a string column plus the copy) can raise the conversion
   * error otherwise raised only for a value, with a NULL; give the copies a class of their own if such a case is met */
  const bool wrapped = parent != NULL && parent->node_type == PT_EXPR && parent->info.expr.op == PT_CAST
    && PT_EXPR_INFO_IS_FLAGED (parent, PT_EXPR_INFO_CAST_WRAP) && parent->info.expr.arg1 == hv;
  assert (stored == 0 || stored == PT_HOST_VAR_CLASS_COMPARE
	  || pt_null_operand_slot_class (wrapped ? parent : hv, wrapped ? grandparent : parent) == stored);
  assert (stored != PT_HOST_VAR_CLASS_AGNOSTIC
	  || TP_DOMAIN_TYPE (parser->host_var_expected_domains[user]) == DB_TYPE_INTEGER);
#endif
}

/*
 * pt_check_null_takes_plan () - CBRD-27583: a NULL bound at an NVL family operand takes this compilation's
 *   plan when the node's domain is the one it has with a NULL there, the whole domain (a NUMERIC's precision and
 *   scale, an ENUM's elements as well as the type, codeset and collation): every translation clears
 *   PT_HOST_VAR_NULL_MATCHES of the position at any node where it is not; a later translation's copy agrees with the
 *   first one
 */
static void
pt_check_null_takes_plan (PARSER_CONTEXT * parser, PT_NODE * node, bool assign)
{
  PT_NODE *arg[3] = { node->info.expr.arg1, node->info.expr.arg2, node->info.expr.arg3 };
  for (int j = 0; j < 3; j++)
    {
      if (arg[j] == NULL || arg[j]->node_type != PT_HOST_VAR || arg[j]->info.host_var.var_type != PT_HOST_IN
	  || pt_host_var_occurrence_class (parser, arg[j], node, NULL) != PT_HOST_VAR_CLASS_NVL_ARG)
	{
	  continue;
	}
      const int index = arg[j]->info.host_var.index;
      const int user = pt_host_var_user_position (parser, arg[j]);
      if (user < 0 || !(parser->host_var_format_classes[user] & PT_HOST_VAR_NULL_MATCHES))
	{
	  continue;
	}
      /* a NULL the client converts into the position's bind domain is a NULL of it */
      const TP_DOMAIN *bind = parser->host_var_bind_domains != NULL ? parser->host_var_bind_domains[user] : NULL;
      const TP_DOMAIN *null = bind != NULL && TP_DOMAIN_TYPE (bind) != DB_TYPE_UNKNOWN
	&& TP_DOMAIN_TYPE (bind) != DB_TYPE_ENUMERATION ? bind : &tp_Null_domain;
      const TP_DOMAIN *with = pt_nvl_node_domain (parser, node, j, pt_host_var_position_domain (parser, index));
      const TP_DOMAIN *without = pt_nvl_node_domain (parser, node, j, null);
      const bool holds = with != NULL && without != NULL && tp_domain_match (with, without, TP_EXACT_MATCH);
      if (!holds)
	{
	  parser->host_var_format_classes[user] &= ~PT_HOST_VAR_NULL_MATCHES;
	}
      assert (assign || holds);
    }
}

/*
 * pt_derive_host_var_position () - CBRD-27583: the host variable node needs its user position's value in another
 *   domain: it moves to a derived position of that domain (one per user position and domain), numbered after the
 *   auto-parameters; the client converts the user's value into it at every bind (pt_set_derived_host_variable).
 *   Without a node the position is made for a later translation's node (pt_derive_column_host_var_position).
 */
static int
pt_derive_host_var_position (PARSER_CONTEXT * parser, PT_NODE * hv, int user_index, TP_DOMAIN * domain, bool pads,
			     bool create)
{
  const int count = parser->host_var_count + parser->auto_param_count;
  int k;

  for (k = parser->host_var_count; k < count; k++)
    {
      if (parser->host_var_derived_from[k] == user_index && pt_is_padded_host_var (parser, k) == pads
	  && tp_domain_match (parser->host_var_expected_domains[k], domain, TP_EXACT_MATCH))
	{
	  break;
	}
    }
  if (k == count && !create)
    {
      /* a later translation (a SELECT built from the translated statement) copies terms the first one already gave
       * their positions: a new derived position here would be unknown to the sessions that hit the cache (but in a
       * translation every execution makes, host_var_derive_later) */
      assert (false);
      return NO_ERROR;
    }
  if (k == count)
    {
      DB_VALUE *host_variables = (DB_VALUE *) realloc (parser->host_variables, (count + 1) * sizeof (DB_VALUE));
      if (host_variables == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      parser->host_variables = host_variables;
      db_make_null (&parser->host_variables[k]);
      if (pt_grow_host_var_positions (parser, count, count + 1) != NO_ERROR)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      parser->host_var_expected_domains[k] = domain;
      parser->host_var_derived_from[k] = user_index;
      if (parser->host_var_derived_pads != NULL)
	{
	  parser->host_var_derived_pads[k] = pads;
	}
      ++parser->auto_param_count;
      ++parser->host_var_derived_count;
      /* the compilation sees what the binds give it: the value (DML), the type (SELECT: a typed NULL) or nothing */
      if (pt_set_derived_host_variable (parser, k, &parser->host_variables[user_index]) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  if (hv != NULL)
    {
      hv->info.host_var.index = k;
      hv->info.host_var.rule_cast = false;
      hv->info.host_var.pads_to = NULL;
      hv->info.host_var.bind_copy = false;
      hv->expected_domain = domain;
    }
  return NO_ERROR;
}

/*
 * pt_assign_host_var_position () - CBRD-27583: the domain one host variable node needs, against the domain of its
 *   position. The first node of a user position decides the position's domain in the first pass: its context's
 *   expected domain, else the value's domain. A node needs its own context's domain, the target of its rule cast
 *   (type checking: a comparison's type rule, pt_bind_comparison_target, or a collation, pt_collation_rule_cast), in a
 *   relational comparison the target the type rule gives the position's domain against its mate, or the position's
 *   domain; a node that needs another domain moves to a derived position. A rule cast is a derived position: the user
 *   position holds the value as bound. A later translation's node reads its position whatever its own context.
 */
static int
pt_assign_host_var_position (PARSER_CONTEXT * parser, PT_NODE * hv, PT_NODE * parent, PT_NODE * grandparent,
			     PT_HOST_VAR_POSITION_WALK * walk)
{
  const int i = hv->info.host_var.index;
  TP_DOMAIN *own = !hv->info.host_var.rule_cast && pt_host_var_is_context_typed (hv->expected_domain)
    ? hv->expected_domain : NULL;

  if (hv->info.host_var.pads_to != NULL)
    {
      /* a bind copy reads the column's CHAR(n), padded, whatever the user position's domain; it does not decide
       * that domain (the reduced term, which does, comes after its copies) */
      return pt_derive_host_var_position (parser, hv, i, hv->info.host_var.pads_to, true,
					  walk->assign || parser->flag.host_var_derive_later);
    }

  if (hv->info.host_var.bind_copy && own != NULL && (walk->assign || parser->flag.host_var_derive_later))
    {
      /* CBRD-28563: a bind copy of another type reads the user value in the domain its own context gives it, from a
       * derived position; it does not decide the user position's domain either: in substr (c, ?:0, ?:0) is not null
       * and n = ?:0 it comes first, and its INTEGER would convert the value the reduced equality reads. A later
       * translation makes no derived position (the session that matched the cache does not know it): there the copy
       * falls to the rule below and its consumer converts the user position, as the reduction of MERGE's ON into the
       * UPDATE WHERE of the statement that XASL generation builds needs */
      return pt_derive_host_var_position (parser, hv, i, own, false, true);
    }

  if (walk->assign && !walk->seen[i] && !hv->info.host_var.bind_copy)
    {
      walk->seen[i] = true;
#if !defined (NDEBUG)
      walk->checked[i] = parser->host_var_expected_domains[i];
#endif
      /* a position that took its bind domain is of it, its value converted into it */
      TP_DOMAIN *domain = parser->host_var_format_classes != NULL
	&& (parser->host_var_format_classes[i] & PT_HOST_VAR_BIND_DOMAIN) ? parser->host_var_bind_domains[i] : own;
      parser->host_var_expected_domains[i] = domain != NULL ? domain : tp_domain_resolve_default (DB_TYPE_UNKNOWN);
      if (parser->host_var_compiled_domains != NULL)
	{
	  parser->host_var_compiled_domains[i] = NULL;
	  if (!pt_host_var_is_context_typed (domain) || pt_host_var_is_leave_typed (domain))
	    {
	      parser->host_var_compiled_domains[i] = pt_host_var_value_domain (parser, i);
	    }
	  else if (pt_host_var_is_char_typed (parser, i))
	    {
	      parser->host_var_compiled_domains[i] = pt_host_var_sent_domain (parser, i, domain);
	    }
	}
    }

  /* a value-typed position compiled without values has no domain yet: no plan is made (db_compile_statement) */
  TP_DOMAIN *position = pt_host_var_is_context_typed (parser->host_var_expected_domains[i])
    ? parser->host_var_expected_domains[i]
    : (parser->host_var_compiled_domains != NULL ? parser->host_var_compiled_domains[i] : NULL);
  if (position == NULL)
    {
      return NO_ERROR;
    }

  /* a later translation's own context reads the position as the client sends it (its consumer converts) */
  TP_DOMAIN *need = walk->assign ? own : NULL;
  if (need == NULL)
    {
      /* a rule cast's target (a comparison's or a collation's), or the comparison rule of a copied term */
      need = hv->info.host_var.rule_cast ? hv->expected_domain
	: pt_bind_operand_target (parser, position, hv, parent, grandparent);
    }
  if (need == NULL || tp_domain_match (need, position, TP_EXACT_MATCH))
    {
      return NO_ERROR;
    }
  return pt_derive_host_var_position (parser, hv, i, need, false, walk->assign || parser->flag.host_var_derive_later);
}

/*
 * pt_derive_column_host_var_position () - CBRD-27583: in a DML statement, a comparison operand naming a derived
 *   table's column whose select list item is a value-typed user host variable. A later translation (the SELECT the
 *   statement's XASL generation builds, as pt_to_merge_update_xasl) merges the derived table and compares the host
 *   variable itself; a later translation makes no derived position, so the first one makes it here, by the rule the
 *   host variable node would take in that comparison.
 */
static int
pt_derive_column_host_var_position (PARSER_CONTEXT * parser, PT_NODE * name, PT_HOST_VAR_POSITION_WALK * walk)
{
  PT_NODE *spec = NULL;
  for (int d = walk->depth - 1; d >= 0 && spec == NULL; d--)
    {
      const PT_NODE *open = walk->open[d];
      spec = open->node_type == PT_SELECT ? pt_find_spec (parser, open->info.query.q.select.from, name)
	: pt_find_spec_in_statement (parser, open, name);
    }
  if (spec == NULL || spec->info.spec.derived_table_type != PT_IS_SUBQUERY || spec->info.spec.derived_table == NULL
      || spec->info.spec.derived_table->node_type != PT_SELECT)
    {
      return NO_ERROR;
    }
  PT_NODE *item = pt_get_select_list (parser, spec->info.spec.derived_table);
  PT_NODE *column = spec->info.spec.as_attr_list;
  for (; column != NULL && item != NULL; column = column->next, item = item->next)
    {
      if (column->node_type == PT_NAME && column->info.name.original != NULL && name->info.name.original != NULL
	  && intl_identifier_casecmp (column->info.name.original, name->info.name.original) == 0)
	{
	  break;
	}
    }
  if (column == NULL || item == NULL || item->node_type != PT_HOST_VAR || item->info.host_var.var_type != PT_HOST_IN
      || item->info.host_var.index < 0 || item->info.host_var.index >= parser->host_var_count
      || DB_VALUE_DOMAIN_TYPE (&parser->host_variables[item->info.host_var.index]) == DB_TYPE_NULL
      || (!item->info.host_var.rule_cast && pt_host_var_is_context_typed (item->expected_domain)))
    {
      return NO_ERROR;
    }
  const int i = item->info.host_var.index;
  TP_DOMAIN *value = pt_host_var_value_domain (parser, i);
  TP_DOMAIN *target = pt_bind_operand_target (parser, value, name, walk->open[walk->depth - 1],
					      walk->depth > 1 ? walk->open[walk->depth - 2] : NULL);
  if (target == NULL || tp_domain_match (target, value, TP_EXACT_MATCH))
    {
      return NO_ERROR;
    }
  if (parser->host_var_derived_from == NULL
      && pt_grow_host_var_positions (parser, parser->host_var_count,
				     parser->host_var_count + parser->auto_param_count) != NO_ERROR)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  return pt_derive_host_var_position (parser, NULL, i, target, false, true);
}

/* CBRD-27583: whether the walk is in a MERGE's DELETE condition, where XASL generation puts the UPDATE's assigned
 * values in place of the columns they assign (pt_substitute_assigned_name_node): a comparison's mate there can become a
 * bind */
static bool
pt_in_merge_delete_condition (const PT_HOST_VAR_POSITION_WALK * walk)
{
  if (walk->depth == 0 || walk->open[0]->node_type != PT_MERGE)
    {
      return false;
    }
  for (const PT_NODE * term = walk->open[0]->info.merge.update.del_search_cond; term != NULL; term = term->next)
    {
      for (int d = 1; d < walk->depth; d++)
	{
	  if (walk->open[d] == term)
	    {
	      return true;
	    }
	}
    }
  return false;
}

/* whether a host variable occurrence is a value stored into a column: an INSERT / MERGE VALUES element, the right
 * side of an UPDATE / MERGE / ON DUPLICATE KEY UPDATE assignment (the kind 4 of pt_classify_host_var_positions) */
static bool
pt_host_var_is_stored_value (const PT_NODE * hv, const PT_NODE * parent, const PT_NODE * grandparent)
{
  if (parent == NULL || grandparent == NULL)
    {
      return false;
    }
  if (parent->node_type == PT_NODE_LIST)
    {
      return parent->info.node_list.list_type == PT_IS_VALUE
	&& (grandparent->node_type == PT_INSERT || grandparent->node_type == PT_MERGE);
    }
  return parent->node_type == PT_EXPR && parent->info.expr.op == PT_ASSIGN && parent->info.expr.arg2 == hv
    && (grandparent->node_type == PT_UPDATE || grandparent->node_type == PT_INSERT
	|| grandparent->node_type == PT_MERGE);
}

/* the visit of one host variable occurrence by pt_assign_host_var_positions_pre (out of line: the walker's frame stays
 * small for the other nodes) */
static void __attribute__ ((noinline))
pt_visit_host_var_occurrence (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * parent,
			      PT_HOST_VAR_POSITION_WALK * walk, int *continue_walk)
{
  PT_NODE *grandparent = walk->depth > 1 ? walk->open[walk->depth - 2] : NULL;
  const int index = node->info.host_var.index;

  if (index >= 0 && index < parser->host_var_count && walk->kinds != NULL)
    {
      walk->kinds[index] |= 1 << (pt_in_merge_delete_condition (walk) ? 0
				  : pt_host_var_is_stored_value (node, parent, grandparent) ? 4
				  : pt_host_var_occurrence_class (parser, node, parent, grandparent) >> 10);
    }
  else if (index >= 0 && index < parser->host_var_count)
    {
      pt_check_host_var_occurrence (parser, node, parent, grandparent);
      /* the arrays grow at the first host variable met: a statement without one (an EXECUTE, whose parser holds the
       * prepared statement's positions) leaves them as they are */
      if (walk->assign && parser->host_var_derived_from == NULL
	  && pt_grow_host_var_positions (parser, parser->host_var_count,
					 parser->host_var_count + parser->auto_param_count) != NO_ERROR)
	{
	  walk->error = ER_OUT_OF_VIRTUAL_MEMORY;
	}
      else
	{
	  walk->error = pt_assign_host_var_position (parser, node, parent, grandparent, walk);
	}
    }
  else if (pt_is_derived_host_var (parser, index))
    {
      pt_check_host_var_occurrence (parser, node, parent, grandparent);
    }
  if (walk->error != NO_ERROR)
    {
      *continue_walk = PT_STOP_WALK;
    }
}

/* pre walker of pt_assign_host_var_positions */
static PT_NODE *
pt_assign_host_var_positions_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_HOST_VAR_POSITION_WALK *walk = (PT_HOST_VAR_POSITION_WALK *) arg;

  if (walk->error != NO_ERROR)
    {
      /* a stopped walk still visits the next argument of a node: keep the first error */
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  PT_NODE *parent = walk->depth > 0 ? walk->open[walk->depth - 1] : NULL;

  if (parent != NULL && (parent->next == node || parent->or_next == node))
    {
      /* the walk visits a node's list successor before it leaves the node: the node is done, not the parent */
      walk->depth--;
      parent = walk->depth > 0 ? walk->open[walk->depth - 1] : NULL;
    }
  if (node->node_type == PT_HOST_VAR)
    {
      if (node->info.host_var.var_type == PT_HOST_IN)
	{
	  pt_visit_host_var_occurrence (parser, node, parent, walk, continue_walk);
	  if (walk->error != NO_ERROR)
	    {
	      return node;
	    }
	}
    }
  else if (node->node_type == PT_NAME && walk->assign && parent != NULL && parser->host_var_compiled_domains != NULL
	   && (walk->open[0]->node_type == PT_MERGE || walk->open[0]->node_type == PT_UPDATE
	       || walk->open[0]->node_type == PT_DELETE))
    {
      walk->error = pt_derive_column_host_var_position (parser, node, walk);
      if (walk->error != NO_ERROR)
	{
	  *continue_walk = PT_STOP_WALK;
	  return node;
	}
    }
  if (walk->depth == walk->capacity)
    {
      PT_NODE **open = (PT_NODE **) realloc (walk->open, (walk->capacity * 2 + 16) * sizeof (PT_NODE *));
      if (open == NULL)
	{
	  walk->error = ER_OUT_OF_VIRTUAL_MEMORY;
	  *continue_walk = PT_STOP_WALK;
	  return node;
	}
      walk->open = open;
      walk->capacity = walk->capacity * 2 + 16;
    }
  walk->open[walk->depth++] = node;
  return node;
}

/* post walker of pt_assign_host_var_positions */
static PT_NODE *
pt_assign_host_var_positions_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_HOST_VAR_POSITION_WALK *walk = (PT_HOST_VAR_POSITION_WALK *) arg;

  if (walk->depth > 0 && walk->open[walk->depth - 1] == node)
    {
      walk->depth--;
    }
  if (node->node_type == PT_EXPR && walk->kinds == NULL && parser->host_var_format_classes != NULL
      && (node->info.expr.op == PT_NVL || node->info.expr.op == PT_IFNULL || node->info.expr.op == PT_COALESCE
	  || node->info.expr.op == PT_NVL2))
    {
      pt_check_null_takes_plan (parser, node, walk->assign);
    }
  return node;
}

/* a walk another pass makes over the whole statement (its pre and post walkers, either NULL), which also walks the
 * positions: the host walker runs first before a node, last after it */
typedef struct pt_position_host_walk PT_POSITION_HOST_WALK;
struct pt_position_host_walk
{
  PT_HOST_VAR_POSITION_WALK *walk;
  PT_NODE_WALK_FUNCTION pre;
  void *pre_arg;
  PT_NODE_WALK_FUNCTION post;
  void *post_arg;
};

static PT_NODE *
pt_position_host_walk_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_POSITION_HOST_WALK *both = (PT_POSITION_HOST_WALK *) arg;

  if (both->pre != NULL)
    {
      node = both->pre (parser, node, both->pre_arg, continue_walk);
      if (*continue_walk == PT_STOP_WALK)
	{
	  return node;
	}
    }
  return pt_assign_host_var_positions_pre (parser, node, both->walk, continue_walk);
}

static PT_NODE *
pt_position_host_walk_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_POSITION_HOST_WALK *both = (PT_POSITION_HOST_WALK *) arg;

  node = pt_assign_host_var_positions_post (parser, node, both->walk, continue_walk);
  return both->post != NULL ? both->post (parser, node, both->post_arg, continue_walk) : node;
}

/*
 * pt_assign_host_var_positions () - CBRD-27583: at the end of every translation (mq_translate), in the compilation of
 *   a bind type signature, give each host variable node the position whose domain it needs. One user host variable
 *   can need two domains: a comparison whose type rule converts the value-typed bind (a rule cast), or a copy the
 *   rewrites put into another context (an optimizer transitive term cast(t2.vc as double) = ?:0, a term pushed into a
 *   derived table, an explicit ?:0 reused): that node gets a derived position the client fills with the user's value
 *   converted into its domain, so the server never converts a bind. Every session translating the text computes the
 *   same positions, cache hits included: the hash text is printed after the translation. Without typed values (a
 *   PREPARE) only context-typed nodes derive; a value-typed position stays untyped and no plan is made. A later
 *   translation in the same compilation (a SELECT built from the translated statement) reuses the positions and makes
 *   none, but for one every execution translates (host_var_derive_later). The walk is post's (NULL for none), a pass
 *   over the whole translated statement: the compiled statement's class prefetch.
 */
PT_NODE *
pt_assign_host_var_positions (PARSER_CONTEXT * parser, PT_NODE * statement, PT_NODE_WALK_FUNCTION post, void *post_arg)
{
  PT_HOST_VAR_POSITION_WALK walk;

  /* the semantic compilation of PL static SQL only makes its text from the original: its execution binds and derives */
  if (statement == NULL || parser->host_var_count <= 0 || parser->host_variables == NULL
      || parser->host_var_expected_domains == NULL || pt_has_error (parser) || parser->flag.is_parsing_static_sql)
    {
      return post != NULL ? parser_walk_tree (parser, statement, NULL, NULL, post, post_arg) : statement;
    }

  walk.open = NULL;
  walk.depth = walk.capacity = 0;
  walk.error = NO_ERROR;
  walk.assign = parser->host_var_derived_from == NULL;
  walk.kinds = NULL;
  walk.seen = (bool *) calloc (parser->host_var_count, sizeof (bool));
  if (walk.seen == NULL)
    {
      PT_ERRORm (parser, statement, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return statement;
    }
#if !defined (NDEBUG)
  walk.checked = (TP_DOMAIN **) calloc (parser->host_var_count, sizeof (TP_DOMAIN *));
  assert (walk.checked != NULL);
#endif

  PT_POSITION_HOST_WALK both = { &walk, NULL, NULL, post, post_arg };
  statement = parser_walk_tree (parser, statement, pt_position_host_walk_pre, &both, pt_position_host_walk_post, &both);

#if !defined (NDEBUG)
  /* a typed position all of whose nodes need one domain has the domain type checking gave it (a value-typed first node
   * and a context of its value's domain: the plan's) */
  for (int i = 0; walk.assign && walk.error == NO_ERROR && i < parser->host_var_count; i++)
    {
      if (!walk.seen[i])
	{
	  continue;
	}
      bool derived = false;
      for (int k = parser->host_var_count; k < parser->host_var_count + parser->auto_param_count; k++)
	{
	  derived = derived || parser->host_var_derived_from[k] == i;
	}
      const bool typed = pt_host_var_is_context_typed (parser->host_var_expected_domains[i])
	|| (parser->host_var_compiled_domains != NULL && parser->host_var_compiled_domains[i] != NULL);
      assert (derived || !typed
	      || (pt_host_var_is_context_typed (walk.checked[i])
		  ? tp_domain_match (walk.checked[i], parser->host_var_expected_domains[i], TP_EXACT_MATCH)
		  || tp_domain_match (walk.checked[i], pt_host_var_position_domain (parser, i), TP_EXACT_MATCH)
		  : !pt_host_var_is_context_typed (parser->host_var_expected_domains[i])));
    }
  free (walk.checked);
#endif

  free (walk.seen);
  free (walk.open);
  if (walk.error == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      PT_ERRORm (parser, statement, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
    }
  return statement;
}

/*
 * pt_classify_host_var_positions () - CBRD-27583: before type checking types the binds of a compilation, the
 *   kind of every user position from all its occurrences (pt_host_var_occurrence_class; none in a MERGE's DELETE
 *   condition, pt_in_merge_delete_condition): a position all of whose occurrences are of one kind takes it in
 *   host_var_format_classes, any other none. An AGNOSTIC position is the
 *   INTEGER of whether its value is NULL (type checking gives it that type; its bound value becomes NULL or 1 here
 *   and at every bind); an NVL_ARG one starts with PT_HOST_VAR_NULL_MATCHES, which its nodes clear
 *   (pt_check_null_takes_plan). A later translation reuses the classes. The walk is the one pt_resolve_names makes
 *   over the whole statement before it binds names (pre, its pre walker).
 */
PT_NODE *
pt_classify_host_var_positions (PARSER_CONTEXT * parser, PT_NODE * statement, PT_NODE_WALK_FUNCTION pre, void *pre_arg)
{
  PT_HOST_VAR_POSITION_WALK walk;

  if (statement == NULL || parser->host_var_count <= 0 || parser->host_var_derived_from != NULL
      || parser->flag.is_parsing_static_sql)
    {
      return parser_walk_tree (parser, statement, pre, pre_arg, NULL, NULL);
    }
  int *classes = pt_host_var_format_classes (parser);
  walk.open = NULL;
  walk.depth = walk.capacity = 0;
  walk.error = NO_ERROR;
  walk.assign = false;
  walk.seen = NULL;
  walk.kinds = (int *) calloc (parser->host_var_count, sizeof (int));
  if (classes == NULL || walk.kinds == NULL)
    {
      /* no class: every NULL keeps a signature of its own */
      free (walk.kinds);
      return parser_walk_tree (parser, statement, pre, pre_arg, NULL, NULL);
    }

  PT_POSITION_HOST_WALK both = { &walk, pre, pre_arg, NULL, NULL };
  statement = parser_walk_tree (parser, statement, pt_position_host_walk_pre, &both, pt_position_host_walk_post, &both);

  for (int i = 0; walk.error == NO_ERROR && i < parser->host_var_count; i++)
    {
      /* the kinds seen are one bit each: exactly one, and not the kind 0; only stored values: an assignment position */
      const int kinds = walk.kinds[i];
      const int kind = kinds == 1 << 1 ? PT_HOST_VAR_CLASS_AGNOSTIC : kinds == 1 << 2 ? PT_HOST_VAR_CLASS_COMPARE
	: kinds == 1 << 3 ? PT_HOST_VAR_CLASS_NVL_ARG : 0;
      classes[i] = (classes[i] & ~(PT_HOST_VAR_CLASS_NVL_ARG | PT_HOST_VAR_NULL_MATCHES | PT_HOST_VAR_ASSIGNMENT))
	| kind | (kind == PT_HOST_VAR_CLASS_NVL_ARG ? PT_HOST_VAR_NULL_MATCHES : 0)
	| (kinds == 1 << 4 ? PT_HOST_VAR_ASSIGNMENT : 0);
      if (kind == PT_HOST_VAR_CLASS_AGNOSTIC && parser->host_variables != NULL)
	{
	  pt_set_agnostic_host_variable (&parser->host_variables[i], &parser->host_variables[i]);
	}
    }
  free (walk.kinds);
  free (walk.open);
  if (walk.error == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      /* the stopped walk also stopped the walk of pt_resolve_names it shares */
      PT_ERRORm (parser, statement, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
    }
  return statement;
}

/* walker of pt_has_session_variable: sets *(bool *) arg at a session variable read or assignment */
static PT_NODE *
pt_find_session_variable (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (node->node_type == PT_EXPR
      && (node->info.expr.op == PT_EVALUATE_VARIABLE || node->info.expr.op == PT_DEFINE_VARIABLE))
    {
      *(bool *) arg = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/* CBRD-27583: whether a statement reads or assigns a session variable */
bool
pt_has_session_variable (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  bool found = false;

  if (!parser->flag.has_session_variable)
    {
      /* no session variable node was made in this parser (only the grammar makes one) */
      return false;
    }
  (void) parser_walk_tree (parser, statement, pt_find_session_variable, &found, NULL, NULL);
  return found;
}

/*
 * pt_copy_statement_flags () - Copies the special flags relevant for statement
 *                              execution from one node to another. This is
 *                              useful for executing statements that are
 *                              generated by rewriting existing statements
 *                              (see CREATE ... AS SELECT for an example).
 *   source(in): the statement to copy the flags from
 *   destination(in/out): the statement to copy the flags to
 *
 * Note: Not all the PT_NODE flags are copied, only the ones needed for correct
 *       execution of a statement are copied.
 */
void
pt_copy_statement_flags (PT_NODE * source, PT_NODE * destination)
{
  destination->flag.recompile = source->flag.recompile;
  destination->flag.cannot_prepare = source->flag.cannot_prepare;
  destination->flag.cannot_prepare_only_internal_lob_file = source->flag.cannot_prepare_only_internal_lob_file;
  destination->flag.si_datetime = source->flag.si_datetime;
  destination->flag.si_tran_id = source->flag.si_tran_id;
}

/*
 * pt_get_dup_key_oid_var_index () - Gets the index of the auto-parameterized
 *                                   host variable in the INSERT ON DUPLICATE
 *                                   KEY UPDATE statement
 *   return: the index or -1 on error
 *   parser(in):
 *   update_statement(in):
 *
 * Note: The host variable will be replaced at runtime with the value of the
 *       OID of an existing duplicate key that will be updated. See
 *       pt_dup_key_update_stmt () to have a better understanding of what will
 *       be executed.
 */
int
pt_get_dup_key_oid_var_index (PARSER_CONTEXT * parser, PT_NODE * update_statement)
{
  PT_NODE *search_cond = NULL;
  PT_NODE *oid_node = NULL;
  int index = -1;

  if (update_statement == NULL || update_statement->node_type != PT_UPDATE)
    {
      return -1;
    }
  search_cond = update_statement->info.update.search_cond;
  if (search_cond == NULL || search_cond->node_type != PT_EXPR)
    {
      return -1;
    }
  oid_node = search_cond->info.expr.arg2;
  if (oid_node == NULL || oid_node->node_type != PT_HOST_VAR)
    {
      return -1;
    }
  index = oid_node->info.host_var.index;
  if (oid_node->info.host_var.var_type != PT_HOST_IN)
    {
      return -1;
    }
  if (index < 0 || index >= (parser->host_var_count + parser->auto_param_count))
    {
      return -1;
    }
  return index;
}

/*
 * pt_dup_key_update_stmt () - Builds a special UPDATE statement to be used
 *                             for INSERT ON DUPLICATE KEY UPDATE statement
 *                             processing
 *   return: the UPDATE statement or NULL on error
 *   parser(in):
 *   spec(in):
 *   assignment(in):
 *
 * Note: For the following INSERT statement:
 *         INSERT INTO tbl VALUES (1) ON DUPLICATE KEY UPDATE id = 4
 *       the following UPDATE statement will be generated:
 *         UPDATE tbl SET id = 4 WHERE tbl = OID_OF_DUPLICATE_KEY (tbl)
 *       After type checking, constant folding and auto-parameterization, the
 *       OID_OF_DUPLICATE_KEY (tbl) node will be replaced by a host variable.
 *       At runtime, the variable will be assigned the OID of a duplicate key
 *       and the UPDATE XASL will be executed.
 */
PT_NODE *
pt_dup_key_update_stmt (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * assignment)
{
  PT_NODE *node = parser_new_node (parser, PT_UPDATE);
  PT_NODE *name_node = NULL;
  PT_NODE *name_arg_node = NULL;
  PT_NODE *func_node = NULL;

  if (node == NULL)
    {
      goto error_exit;
    }

  if (spec->node_type != PT_SPEC || spec->info.spec.entity_name == NULL)
    {
      goto error_exit;
    }
  name_node = parser_copy_tree (parser, spec->info.spec.entity_name);
  if (name_node == NULL || name_node->node_type != PT_NAME)
    {
      goto error_exit;
    }
  PT_NAME_INFO_SET_FLAG (name_node, PT_NAME_INFO_GENERATED_OID);

  name_arg_node = parser_copy_tree (parser, name_node);
  if (name_arg_node == NULL)
    {
      goto error_exit;
    }

  node->info.update.spec = parser_copy_tree (parser, spec);
  if (node->info.update.spec == NULL)
    {
      goto error_exit;
    }

  /* This will be replaced by a OID PT_VALUE node in constant folding, see pt_fold_const_expr () */
  func_node = pt_expression_1 (parser, PT_OID_OF_DUPLICATE_KEY, name_arg_node);
  if (func_node == NULL)
    {
      goto error_exit;
    }
  name_arg_node = NULL;

  node->info.update.search_cond = pt_expression_2 (parser, PT_EQ, name_node, func_node);
  if (node->info.update.search_cond == NULL)
    {
      goto error_exit;
    }

  /* We need the OID PT_VALUE to become a host variable, see qo_rewrite_queries () */
  node->info.update.search_cond->flag.force_auto_parameterize = 1;

  /* We don't want constant folding on the WHERE clause because it might result in the host variable being removed from
   * the tree. */
  node->info.update.search_cond->flag.do_not_fold = 1;

  func_node = NULL;
  name_node = NULL;

  node->info.update.assignment = assignment;

  return node;

error_exit:

  if (func_node != NULL)
    {
      parser_free_tree (parser, func_node);
      func_node = NULL;
    }
  if (name_arg_node != NULL)
    {
      parser_free_tree (parser, name_arg_node);
      name_arg_node = NULL;
    }
  if (name_node != NULL)
    {
      parser_free_tree (parser, name_node);
      name_node = NULL;
    }
  if (node != NULL)
    {
      parser_free_tree (parser, node);
      node = NULL;
    }
  return NULL;
}

/*
 * pt_fixup_column_type() - Fixes the type of a SELECT column so that it can
 *                          be used for view creation and for CREATE AS SELECT
 *                          statements
 *   col(in/out): the SELECT statement column
 *
 * Note: modifies TP_FLOATING_PRECISION_VALUE precision for char/bit constants
 *       This code is mostly a hack needed because string literals do not have
 *       the proper precision set. A better fix is to modify
 *       pt_db_value_initialize () so that the precision information is set.
 */
void
pt_fixup_column_type (PT_NODE * col)
{
  int fixed_precision = 0;

  if (col->node_type == PT_VALUE)
    {
      switch (col->type_enum)
	{
	case PT_TYPE_CHAR:
	case PT_TYPE_VARCHAR:
	  if (col->info.value.data_value.str != NULL)
	    {
	      fixed_precision = col->info.value.data_value.str->length;
	      if (fixed_precision == 0)
		{
		  fixed_precision = 1;
		}
	    }
	  break;

	case PT_TYPE_BIT:
	case PT_TYPE_VARBIT:
	  switch (col->info.value.string_type)
	    {
	    case 'B':
	      if (col->info.value.data_value.str != NULL)
		{
		  fixed_precision = col->info.value.data_value.str->length;
		  if (fixed_precision == 0)
		    {
		      fixed_precision = 1;
		    }
		}
	      break;

	    case 'X':
	      if (col->info.value.data_value.str != NULL)
		{
		  fixed_precision = col->info.value.data_value.str->length;
		  if (fixed_precision == 0)
		    {
		      fixed_precision = 1;
		    }
		}
	      break;

	    default:
	      break;
	    }
	  break;

	default:
	  break;
	}
    }

  /* Convert char(max) to varchar(max), bit(max) to varbit(max) */
  if ((col->type_enum == PT_TYPE_CHAR || col->type_enum == PT_TYPE_BIT)
      && col->data_type != NULL && (col->data_type->info.data_type.precision == TP_FLOATING_PRECISION_VALUE))
    {
      if (col->type_enum == PT_TYPE_CHAR)
	{
	  col->type_enum = PT_TYPE_VARCHAR;
	  col->data_type->type_enum = PT_TYPE_VARCHAR;
	}
      else
	{
	  col->type_enum = PT_TYPE_VARBIT;
	  col->data_type->type_enum = PT_TYPE_VARBIT;
	}

      if (fixed_precision != 0)
	{
	  col->data_type->info.data_type.precision = fixed_precision;
	}
    }
}

/*
 * pt_get_select_query_columns() - Retrieves the columns of a SELECT query
 *				   result
 *   return: NO_ERROR on success, non-zero for ERROR
 *   parser(in): Parser context
 *   create_select(in): the select statement parse tree
 *   query_columns(out): the columns of the select statement
 *
 * Note: The code is very similar to the one in db_compile_statement_local ()
 */
int
pt_get_select_query_columns (PARSER_CONTEXT * parser, PT_NODE * create_select, DB_QUERY_TYPE ** query_columns)
{
  PT_NODE *temp_copy = NULL;
  DB_QUERY_TYPE *qtype = NULL;
  int error = NO_ERROR;

  assert (query_columns != NULL);

  if (pt_node_to_cmd_type (create_select) != CUBRID_STMT_SELECT)
    {
      ERROR1 (error, ER_UNEXPECTED, "Expecting a select statement.");
      goto error_exit;
    }

  temp_copy = parser_copy_tree (parser, create_select);
  if (temp_copy == NULL)
    {
      error = ER_FAILED;
      goto error_exit;
    }

  qtype = pt_get_titles (parser, create_select);
  if (qtype == NULL)
    {
      /* We ignore this for now and we try again later. */
    }

  /* Semantic check for the statement */
  temp_copy = pt_compile (parser, temp_copy);
  if (temp_copy == NULL || pt_has_error (parser))
    {
#if 0
      assert (er_errid () != NO_ERROR);
#endif
      error = er_errid ();
      pt_report_to_ersys_with_statement (parser, PT_SEMANTIC, temp_copy);
      if (error == NO_ERROR)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	}
      goto error_exit;
    }

  if (qtype == NULL)
    {
      qtype = pt_get_titles (parser, temp_copy);
    }

  if (qtype == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
      goto error_exit;
    }

  qtype = pt_fillin_type_size (parser, temp_copy, qtype, DB_NO_OIDS, true, true);
  if (qtype == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
      goto error_exit;
    }

  /* qtype will be freed later */
  *query_columns = qtype;

  parser_free_tree (parser, temp_copy);
  temp_copy = NULL;

  return error;

error_exit:
  if (qtype != NULL)
    {
      db_free_query_format (qtype);
      qtype = NULL;
    }
  if (temp_copy != NULL)
    {
      parser_free_tree (parser, temp_copy);
      temp_copy = NULL;
    }
  return error;
}

/*
 * pt_node_list_to_array() - returns an array of nodes(PT_NODE) from a
 *			     PT_NODE list. Used mainly to convert a list of
 *			     argument nodes to an array of argument nodes
 *   return: NO_ERROR on success, ER_GENERIC_ERROR on failure
 *   parser(in): Parser context
 *   arg_list(in): List of nodes (arguments) chained on next
 *   arg_array(out): array of nodes (arguments)
 *   array_size(in): the (allocated) size of array
 *   num_args(out): the number of nodes found in list
 *
 * Note: the arg_array must be allocated and sized to 'array_size'
 */
int
pt_node_list_to_array (PARSER_CONTEXT * parser, PT_NODE * arg_list, PT_NODE * arg_array[], const int array_size,
		       int *num_args)
{
  PT_NODE *arg = NULL;
  int error = NO_ERROR, len = 0;

  assert (array_size > 0);
  assert (arg_array != NULL);
  assert (arg_list != NULL);
  assert (num_args != NULL);

  *num_args = 0;

  for (arg = arg_list; arg != NULL; arg = arg->next)
    {
      if (len >= array_size)
	{
	  return ER_GENERIC_ERROR;
	}
      arg_array[len] = arg;
      *num_args = ++len;
    }
  return error;
}

/*
 * pt_make_dotted_identifier() - returns an identifier node (type PT_NAME) or
 *			         a PT_DOT node tree
 *
 *   return: node with constructed identifier, NULL if construction fails
 *   parser(in): Parser context
 *   identifier_str(in): string containing full identifier name. Dots ('.')
 *			 are used to delimit class names and column
 *			 names; for this reason, column and class names should
 *			 not contain dots.
 */
static PT_NODE *
pt_make_dotted_identifier (PARSER_CONTEXT * parser, const char *identifier_str)
{
  return pt_make_dotted_identifier_internal (parser, identifier_str, 0);
}

/*
 * pt_make_dotted_identifier_internal() - builds an identifier node
 *				    (type PT_NAME) or tree (type PT_DOT)
 *
 *   return: node with constructed identifier, NULL if construction fails
 *   parser(in): Parser context
 *   identifier_str(in): string containing full identifier name (with dots);
 *			 length must be smaller than maximum allowed
 *			 identifier length
 *   depth(in): depth of current constructed node relative to PT_DOT subtree
 *
 *  Note : the depth argument is used to flag the PT_NAME node corresponding
 *	   to the first scoping name as 'meta_class = PT_NORMAL'.
 *	   This applies only to dotted identifier names.
 */
static PT_NODE *
pt_make_dotted_identifier_internal (PARSER_CONTEXT * parser, const char *identifier_str, int depth)
{
  PT_NODE *identifier = NULL;
  char *p_dot = NULL;

  assert (depth >= 0);
  if (strlen (identifier_str) >= SM_MAX_IDENTIFIER_LENGTH)
    {
      assert (false);
      return NULL;
    }

  p_dot = (char *) strrchr (identifier_str, '.');

  if (p_dot != NULL)
    {
      char string_name1[SM_MAX_IDENTIFIER_LENGTH] = { 0 };
      char string_name2[SM_MAX_IDENTIFIER_LENGTH] = { 0 };
      PT_NODE *name1 = NULL;
      PT_NODE *name2 = NULL;
      int position = CAST_BUFLEN (p_dot - identifier_str);
      int remaining = strlen (identifier_str) - position - 1;

      assert ((remaining > 0) && (remaining < strlen (identifier_str) - 1));
      assert ((position > 0) && (position < strlen (identifier_str) - 1));

      strncpy (string_name1, identifier_str, position);
      string_name1[position] = '\0';
      strncpy (string_name2, p_dot + 1, remaining);
      string_name2[remaining] = '\0';

      /* create PT_DOT_ - must be left - balanced */
      name1 = pt_make_dotted_identifier_internal (parser, string_name1, depth + 1);
      name2 = pt_name (parser, string_name2);
      if (name1 == NULL || name2 == NULL)
	{
	  return NULL;
	}

      identifier = parser_new_node (parser, PT_DOT_);
      if (identifier == NULL)
	{
	  return NULL;
	}

      identifier->info.dot.arg1 = name1;
      identifier->info.dot.arg2 = name2;
    }
  else
    {
      identifier = pt_name (parser, identifier_str);
      if (identifier == NULL)
	{
	  return NULL;
	}

      /* it is a dotted identifier, make the first name PT_NORMAL */
      if (depth != 0)
	{
	  identifier->info.name.meta_class = PT_NORMAL;
	}
    }

  assert (identifier != NULL);

  return identifier;
}

/*
 * pt_add_name_col_to_sel_list() - builds a corresponding node for a table
 *				   column and adds it to the end of the select
 *				   list of a SELECT node
 *
 *   return: error code
 *   parser(in): Parser context
 *   select(in): SELECT node
 *   identifier_str(in): string identifying the column (may contain dots)
 *   col_alias(in): alias of the new select item
 */
static int
pt_add_name_col_to_sel_list (PARSER_CONTEXT * parser, PT_NODE * select, const char *identifier_str,
			     const char *col_alias)
{
  PT_NODE *sel_item = NULL;

  assert (select != NULL);
  assert (identifier_str != NULL);

  sel_item = pt_make_dotted_identifier (parser, identifier_str);
  if (sel_item == NULL)
    {
      return ER_FAILED;
    }
  sel_item->alias_print = pt_append_string (parser, NULL, col_alias);

  select->info.query.q.select.list = parser_append_node (sel_item, select->info.query.q.select.list);
  return NO_ERROR;
}

/*
 * pt_add_string_col_to_sel_list() - builds a corresponding node for a table
 *				   column and adds it to the end of the select
 *				   list of a SELECT node
 *
 *   return: void
 *   parser(in): Parser context
 *   select(in): SELECT node
 *   value_string(in): string value
 *   col_alias(in): alias of the new select item
 */
static void
pt_add_string_col_to_sel_list (PARSER_CONTEXT * parser, PT_NODE * select, const char *value_string,
			       const char *col_alias)
{
  PT_NODE *sel_item = NULL;

  assert (select != NULL);
  assert (value_string != NULL);

  sel_item = pt_make_string_value (parser, value_string);
  if (sel_item == NULL)
    {
      return;
    }
  sel_item->alias_print = pt_append_string (parser, NULL, col_alias);

  select->info.query.q.select.list = parser_append_node (sel_item, select->info.query.q.select.list);
}

/*
 * pt_add_table_name_to_from_list() - builds a corresponding node for a table
 *				'spec' and adds it to the end of the FROM list
 *                              of a SELECT node
 *
 *   return: newly build PT_NODE, NULL if construction fails
 *   parser(in): Parser context
 *   select(in): SELECT node
 *   table_name(in): table name (should not contain dots), may be NULL if spec
 *		     is a subquery (instead of a table)
 *   table_alias(in): alias of the table
 *   auth_bypass(in): bit mask of privileges flags that will bypass
 *                    authorizations
 */
PT_NODE *
pt_add_table_name_to_from_list (PARSER_CONTEXT * parser, PT_NODE * select, const char *table_name,
				const char *table_alias, const DB_AUTH auth_bypass)
{
  PT_NODE *spec = NULL;
  PT_NODE *from_item = NULL;
  PT_NODE *range_var = NULL;

  if (table_name != NULL)
    {
      from_item = pt_name (parser, table_name);
      if (from_item == NULL)
	{
	  return NULL;
	}
    }
  if (table_alias != NULL)
    {
      range_var = pt_name (parser, table_alias);
      if (range_var == NULL)
	{
	  return NULL;
	}
    }

  spec = pt_entity (parser, from_item, range_var, NULL);
  if (spec == NULL)
    {
      return NULL;
    }

  spec->info.spec.only_all = PT_ONLY;
  spec->info.spec.meta_class = PT_CLASS;
  select->info.query.q.select.from = parser_append_node (spec, select->info.query.q.select.from);
  spec->info.spec.auth_bypass_mask = auth_bypass;

  return spec;
}

/*
 * pt_make_pred_name_int_val() - builds a predicate node (PT_EXPR) using a
 *			    column identifier on LHS and a integer value on
 *			    RHS
 *
 *   return: newly build node (PT_NODE)
 *   parser(in): Parser context
 *   op_type(in): operator type; should be a binary operator that makes sense
 *                for the passed arguments (such as PT_EQ, PT_GT, ...)
 *   col_name(in): column name (may contain dots)
 *   int_value(in): integer to assign to PT_VALUE RHS node
 */
static PT_NODE *
pt_make_pred_name_int_val (PARSER_CONTEXT * parser, PT_OP_TYPE op_type, const char *col_name, const int int_value)
{
  PT_NODE *pred_rhs = NULL;
  PT_NODE *pred_lhs = NULL;
  PT_NODE *pred = NULL;

  /* create PT_VALUE for rhs */
  pred_rhs = pt_make_integer_value (parser, int_value);
  /* create PT_NAME for lhs */
  pred_lhs = pt_make_dotted_identifier (parser, col_name);

  pred = parser_make_expression (parser, op_type, pred_lhs, pred_rhs, NULL);
  return pred;
}

/*
 * pt_make_pred_name_string_val() - builds a predicate node (PT_EXPR) using an
 *			            identifier on LHS and a string value on
 *			            RHS
 *
 *   return: newly build node (PT_NODE)
 *   parser(in): Parser context
 *   op_type(in): operator type; should be a binary operator that makes sense
 *                for the passed arguments (such as PT_EQ, PT_GT, ...)
 *   identifier_str(in): column name (may contain dots)
 *   str_value(in): string to assign to PT_VALUE RHS node
 */
static PT_NODE *
pt_make_pred_name_string_val (PARSER_CONTEXT * parser, PT_OP_TYPE op_type, const char *identifier_str,
			      const char *str_value)
{
  PT_NODE *pred_rhs = NULL;
  PT_NODE *pred_lhs = NULL;
  PT_NODE *pred = NULL;

  /* create PT_VALUE for rhs */
  pred_rhs = pt_make_string_value (parser, str_value);
  /* create PT_NAME for lhs */
  pred_lhs = pt_make_dotted_identifier (parser, identifier_str);

  pred = parser_make_expression (parser, op_type, pred_lhs, pred_rhs, NULL);

  return pred;
}

/*
 * pt_make_pred_with_identifiers() - builds a predicate node (PT_EXPR) using
 *			    an identifier on LHS and another identifier on
 *			    RHS
 *
 *   return: newly build node (PT_NODE)
 *   parser(in): Parser context
 *   op_type(in): operator type; should be a binary operator that makes sense
 *                for the passed arguments (such as PT_EQ, PT_GT, ...)
 *   lhs_identifier(in): LHS column name (may contain dots)
 *   rhs_identifier(in): RHS column name (may contain dots)
 */
static PT_NODE *
pt_make_pred_with_identifiers (PARSER_CONTEXT * parser, PT_OP_TYPE op_type, const char *lhs_identifier,
			       const char *rhs_identifier)
{
  PT_NODE *pred_rhs = NULL;
  PT_NODE *pred_lhs = NULL;
  PT_NODE *pred = NULL;

  /* create PT_DOT_ for lhs */
  pred_lhs = pt_make_dotted_identifier (parser, lhs_identifier);
  /* create PT_DOT_ for rhs */
  pred_rhs = pt_make_dotted_identifier (parser, rhs_identifier);

  pred = parser_make_expression (parser, op_type, pred_lhs, pred_rhs, NULL);

  return pred;
}

/*
 * pt_make_if_with_expressions() - builds an IF (pred, expr_true, expr_false)
 *				operator node (PT_EXPR) given two expression
 *				nodes for true/false values
 *
 *   return: newly build node (PT_NODE)
 *   parser(in): Parser context
 *   pred(in): a node for expression used as predicate
 *   expr1(in): expression node for true value of predicate
 *   expr2(in): expression node for false value of predicate
 *   alias(in): alias for this new node
 */
static PT_NODE *
pt_make_if_with_expressions (PARSER_CONTEXT * parser, PT_NODE * pred, PT_NODE * expr1, PT_NODE * expr2,
			     const char *alias)
{
  PT_NODE *if_node = NULL;

  if_node = parser_make_expression (parser, PT_IF, pred, expr1, expr2);

  if (alias != NULL)
    {
      if_node->alias_print = pt_append_string (parser, NULL, alias);
    }
  return if_node;
}

/*
 * pt_make_if_with_strings() - builds an IF (pred, expr_true, expr_false)
 *			       operator node (PT_EXPR) using two strings as
 *			       true/false values
 *
 *   return: newly build node (PT_NODE)
 *   parser(in): Parser context
 *   pred(in): a node for expression used as predicate
 *   string1(in): string used to build a value node for true value of predicate
 *   string2(in): string used to build a value node for false value of predicate
 *   alias(in): alias for this new node
 */
static PT_NODE *
pt_make_if_with_strings (PARSER_CONTEXT * parser, PT_NODE * pred, const char *string1, const char *string2,
			 const char *alias)
{
  PT_NODE *val1_node = NULL;
  PT_NODE *val2_node = NULL;
  PT_NODE *if_node = NULL;

  val1_node = pt_make_string_value (parser, string1);
  val2_node = pt_make_string_value (parser, string2);

  if_node = pt_make_if_with_expressions (parser, pred, val1_node, val2_node, alias);
  return if_node;
}

/*
 * pt_make_like_col_expr() - builds a LIKE operator node (PT_EXPR) using
 *			    an identifier on LHS an expression node on RHS
 *			    '<col_name> LIKE <rhs_expr>'
 *
 *   return: newly build node (PT_NODE)
 *   parser(in): Parser context
 *   rhs_expr(in): expression node
 *   col_name(in): LHS column name (may contain dots)
 */
static PT_NODE *
pt_make_like_col_expr (PARSER_CONTEXT * parser, PT_NODE * rhs_expr, const char *col_name)
{
  PT_NODE *like_lhs = NULL;
  PT_NODE *like_node = NULL;

  like_lhs = pt_make_dotted_identifier (parser, col_name);
  like_node = parser_make_expression (parser, PT_LIKE, like_lhs, rhs_expr, NULL);

  return like_node;
}

/*
 * pt_make_outer_select_for_show_stmt() - builds a SELECT node and wrap the
 *				      inner supplied SELECT node
 *		'SELECT * FROM (<inner_select>) <select_alias>'
 *
 *   return: newly build node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *   inner_select(in): PT_SELECT node
 *   select_alias(in): alias for the 'FROM specs'
 */
static PT_NODE *
pt_make_outer_select_for_show_stmt (PARSER_CONTEXT * parser, PT_NODE * inner_select, const char *select_alias)
{
  /* SELECT * from ( SELECT .... ) <select_alias>; */
  PT_NODE *val_node = NULL;
  PT_NODE *outer_node = NULL;
  PT_NODE *alias_subquery = NULL;
  PT_NODE *from_item = NULL;

  assert (inner_select != NULL);
  assert (inner_select->node_type == PT_SELECT);

  val_node = parser_new_node (parser, PT_VALUE);
  if (val_node)
    {
      val_node->type_enum = PT_TYPE_STAR;
    }
  else
    {
      return NULL;
    }

  outer_node = parser_new_node (parser, PT_SELECT);
  if (outer_node == NULL)
    {
      return NULL;
    }

  PT_SELECT_INFO_SET_FLAG (outer_node, PT_SELECT_INFO_READ_ONLY);

  outer_node->info.query.q.select.list = parser_append_node (val_node, outer_node->info.query.q.select.list);
  inner_select->info.query.is_subquery = PT_IS_SUBQUERY;

  alias_subquery = pt_name (parser, select_alias);
  /* add to FROM an empty entity, the entity will be populated later */
  from_item = pt_add_table_name_to_from_list (parser, outer_node, NULL, NULL, DB_AUTH_NONE);

  if (from_item == NULL)
    {
      return NULL;

    }

  from_item->info.spec.derived_table = inner_select;
  from_item->info.spec.meta_class = PT_MISC_NONE;
  from_item->info.spec.range_var = alias_subquery;
  from_item->info.spec.derived_table_type = PT_IS_SUBQUERY;
  from_item->info.spec.join_type = PT_JOIN_NONE;

  return outer_node;
}

/*
 * pt_make_outer_select_for_show_columns() - builds a SELECT node and wrap the
 *				      inner supplied SELECT node
 *		'SELECT * FROM (<inner_select>) <select_alias>'
 *
 *   return: newly build node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *   inner_select(in): PT_SELECT node
 *   select_alias(in): alias for the 'FROM specs'
 *   query_names(in): query column names
 *   query_aliases(in): query column aliasses
 *   names_length(in): the length of query_names array
 *   is_show_full(in): non zero if show full columns
 *   outer_node(out): the result query
 */
static int
pt_make_outer_select_for_show_columns (PARSER_CONTEXT * parser, PT_NODE * inner_select, const char *select_alias,
				       const char **query_names, const char **query_aliases, int names_length,
				       int is_show_full, PT_NODE ** outer_node)
{
  /* SELECT * from ( SELECT .... ) <select_alias>; */
  PT_NODE *alias_subquery = NULL;
  PT_NODE *from_item = NULL;
  PT_NODE *query = NULL;
  int i, error = NO_ERROR;

  assert (inner_select != NULL);
  assert (inner_select->node_type == PT_SELECT);
  assert (outer_node != NULL);

  *outer_node = NULL;

  query = parser_new_node (parser, PT_SELECT);
  if (query == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  if (is_show_full)
    {
      PT_SELECT_INFO_SET_FLAG (query, PT_SELECT_FULL_INFO_COLS_SCHEMA);
    }
  else
    {
      PT_SELECT_INFO_SET_FLAG (query, PT_SELECT_INFO_COLS_SCHEMA);
    }

  for (i = 0; i < names_length; i++)
    {
      error = pt_add_name_col_to_sel_list (parser, query, query_names[i], query_aliases ? query_aliases[i] : NULL);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}
    }

  /* add to FROM an empty entity, the entity will be populated later */
  from_item = pt_add_table_name_to_from_list (parser, query, NULL, NULL, DB_AUTH_NONE);

  if (from_item == NULL)
    {
      error = ER_FAILED;
      goto error_exit;
    }

  inner_select->info.query.is_subquery = PT_IS_SUBQUERY;
  alias_subquery = pt_name (parser, select_alias);
  from_item->info.spec.derived_table = inner_select;
  from_item->info.spec.meta_class = PT_MISC_NONE;
  from_item->info.spec.range_var = alias_subquery;
  from_item->info.spec.derived_table_type = PT_IS_SUBQUERY;
  from_item->info.spec.join_type = PT_JOIN_NONE;

  *outer_node = query;
  return NO_ERROR;

error_exit:

  if (query)
    {
      parser_free_tree (parser, query);
    }
  return error;
}

/*
 * pt_make_select_count_star() - builds a 'SELECT COUNT(*)' node
 *
 *   return: newly build node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *
 *  Note : The created node is not complete : FROM and WHERE should be filled
 *	  after using this function
 */
static PT_NODE *
pt_make_select_count_star (PARSER_CONTEXT * parser)
{
  PT_NODE *query = NULL;
  PT_NODE *sel_item = NULL;

  query = parser_new_node (parser, PT_SELECT);

  sel_item = parser_new_node (parser, PT_FUNCTION);

  if (sel_item == NULL || query == NULL)
    {
      return NULL;
    }
  sel_item->info.function.arg_list = NULL;
  sel_item->info.function.function_type = PT_COUNT_STAR;
  query->info.query.q.select.list = parser_append_node (sel_item, query->info.query.q.select.list);

  return query;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * pt_make_field_extra_expr_node() - builds the 'Extra' field for the
 *				SHOW COLUMNS statment
 *
 *   return: newly build node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *
 *    IF( (SELECT count(*)
 *	      FROM _db_serial S
 *	      WHERE S.attr_name = A.attr_name AND
 *		    S.class_name =  C.class_name
 *	    ) >= 1 ,
 *	  'auto_increment',
 *	  '' )
 *      AS Extra
 *
 *  Note : Currently, only 'auto_increment' is diplayed in the Extra field
 */
static PT_NODE *
pt_make_field_extra_expr_node (PARSER_CONTEXT * parser)
{
  PT_NODE *where_item1 = NULL;
  PT_NODE *where_item2 = NULL;
  PT_NODE *from_item = NULL;
  PT_NODE *query = NULL;
  PT_NODE *extra_node = NULL;
  PT_NODE *pred = NULL;
  PT_NODE *pred_rhs = NULL;

  /* SELECT .. FROM .. WHERE */
  query = pt_make_select_count_star (parser);
  if (query == NULL)
    {
      return NULL;
    }

  from_item = pt_add_table_name_to_from_list (parser, query, CT_SERIAL_NAME, "S", DB_AUTH_NONE);

  /* S.attr_name = A.attr_name */
  where_item1 = pt_make_pred_with_identifiers (parser, PT_EQ, "S.attr_name", "A.attr_name");
  /* S.class_name = C.class_name */
  where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "S.class_name", "C.class_name");

  /* item1 = item2 AND item2 */
  where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);
  query->info.query.q.select.where = parser_append_node (where_item1, query->info.query.q.select.where);

  /* IF ( SELECT (..) >=1 , 'auto_increment' , '' ) */
  pred_rhs = pt_make_integer_value (parser, 1);

  pred = parser_make_expression (parser, PT_GE, query, pred_rhs, NULL);

  extra_node = pt_make_if_with_strings (parser, pred, "auto_increment", "", "Extra");

  return extra_node;
}
#endif /* ENABLE_UNUSED_FUNCTION */

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * pt_make_field_key_type_expr_node() - builds the 'Key' field for the
 *				SHOW COLUMNS statment
 *
 *   return: newly build node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *
 *     IF ( pri_key_count > 0,
 *	  'PRI' ,
 *	  IF (uni_key_count > 0 ,
 *	      'UNI',
 *	      IF (mul_count > 0 ,
 *		  'MUL',
 *		  '')
 *	      )
 *	  )
 *
 *
 *  Note : PRI : when the column is part of an index with primary key
 *	   UNI : when the column is part of an index with unique key
 *	   MUL : when the column is the first column in a non-unique index
 *	   if more than one applies to a column, only the one is displayed,
 *	   in the order PRI,UNI,MUL
 *	   '' : no index on the column
 */
static PT_NODE *
pt_make_field_key_type_expr_node (PARSER_CONTEXT * parser)
{
  PT_NODE *pri_key_query = NULL;
  PT_NODE *uni_key_query = NULL;
  PT_NODE *mul_query = NULL;
  PT_NODE *key_node = NULL;

  {
    /* pri_key_count : (SELECT count (*) FROM (SELECT IK.key_attr_name ATTR, I.is_primary_key PRI_KEY FROM
     * _db_index_key IK , _db_index I WHERE IK IN I.key_attrs AND IK.key_attr_name = A.attr_name AND I.class_of =
     * A.class_of AND A.class_of.class_name=C.class_name) constraints_pri_key WHERE PRI_KEY=1) */
    PT_NODE *sub_query = NULL;
    PT_NODE *from_item = NULL;
    PT_NODE *where_item1 = NULL;
    PT_NODE *where_item2 = NULL;
    PT_NODE *alias_subquery = NULL;

    /* SELECT IK.key_attr_name ATTR, I.is_primary_key PRI_KEY FROM _db_index_key IK , _db_index I WHERE IK IN
     * I.key_attrs AND IK.key_attr_name = A.attr_name AND I.class_of = A.class_of AND A.class_of.class_name =
     * C.class_name */
    sub_query = parser_new_node (parser, PT_SELECT);
    if (sub_query == NULL)
      {
	return NULL;
      }

    /* SELECT list : */
    pt_add_name_col_to_sel_list (parser, sub_query, "IK.key_attr_name", "ATTR");
    pt_add_name_col_to_sel_list (parser, sub_query, "I.is_primary_key", "PRI_KEY");
    /* .. FROM : */
    from_item = pt_add_table_name_to_from_list (parser, sub_query, "_db_index_key", "IK", DB_AUTH_SELECT);
    from_item = pt_add_table_name_to_from_list (parser, sub_query, "_db_index", "I", DB_AUTH_SELECT);

    /* .. WHERE : */
    where_item1 = pt_make_pred_with_identifiers (parser, PT_IS_IN, "IK", "I.key_attrs");
    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "IK.key_attr_name", "A.attr_name");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "I.class_of", "A.class_of");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "A.class_of.class_name", "C.class_name");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    /* WHERE clause should be empty */
    assert (sub_query->info.query.q.select.where == NULL);
    sub_query->info.query.q.select.where = parser_append_node (where_item1, sub_query->info.query.q.select.where);

    /* outer query : SELECT count (*) FROM (..) WHERE PRI_KEY=1 */
    pri_key_query = pt_make_select_count_star (parser);
    if (pri_key_query == NULL)
      {
	return NULL;
      }

    /* add to FROM and empy entity, the entity will be populated later */
    from_item = pt_add_table_name_to_from_list (parser, pri_key_query, NULL, NULL, DB_AUTH_NONE);
    if (from_item == NULL)
      {
	return NULL;
      }
    alias_subquery = pt_name (parser, "constraints_pri_key");

    from_item->info.spec.derived_table = sub_query;
    from_item->info.spec.meta_class = PT_MISC_NONE;
    from_item->info.spec.range_var = alias_subquery;
    from_item->info.spec.derived_table_type = PT_IS_SUBQUERY;
    from_item->info.spec.join_type = PT_JOIN_NONE;
    where_item1 = pt_make_pred_name_int_val (parser, PT_EQ, "PRI_KEY", 1);
    pri_key_query->info.query.q.select.where =
      parser_append_node (where_item1, pri_key_query->info.query.q.select.where);
    /* pri_key_count query is done */
  }

  {
    /* uni_key_count : (SELECT count (*) FROM (SELECT IK.key_attr_name ATTR, I.is_unique UNI_KEY FROM _db_index_key IK
     * , _db_index I WHERE IK IN I.key_attrs AND IK.key_attr_name = A.attr_name AND I.class_of = A.class_of AND
     * A.class_of.class_name = C.class_name) constraints_pri_key WHERE UNI_KEY=1) */
    PT_NODE *sub_query = NULL;
    PT_NODE *from_item = NULL;
    PT_NODE *where_item1 = NULL;
    PT_NODE *where_item2 = NULL;
    PT_NODE *alias_subquery = NULL;

    /* SELECT IK.key_attr_name ATTR, I.is_unique UNI_KEY FROM _db_index_key IK , _db_index I WHERE IK IN I.key_attrs
     * AND IK.key_attr_name = A.attr_name AND I.class_of = A.class_of AND A.class_of.class_name = C.class_name */
    sub_query = parser_new_node (parser, PT_SELECT);
    if (sub_query == NULL)
      {
	return NULL;
      }

    /* SELECT list : */
    pt_add_name_col_to_sel_list (parser, sub_query, "IK.key_attr_name", "ATTR");
    pt_add_name_col_to_sel_list (parser, sub_query, "I.is_unique", "UNI_KEY");
    /* .. FROM : */
    from_item = pt_add_table_name_to_from_list (parser, sub_query, "_db_index_key", "IK", DB_AUTH_SELECT);
    from_item = pt_add_table_name_to_from_list (parser, sub_query, "_db_index", "I", DB_AUTH_SELECT);

    /* .. WHERE : */
    where_item1 = pt_make_pred_with_identifiers (parser, PT_IS_IN, "IK", "I.key_attrs");
    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "IK.key_attr_name", "A.attr_name");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "I.class_of", "A.class_of");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "A.class_of.class_name", "C.class_name");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    /* where should be empty */
    assert (sub_query->info.query.q.select.where == NULL);
    sub_query->info.query.q.select.where = parser_append_node (where_item1, sub_query->info.query.q.select.where);

    /* outer query : SELECT count (*) FROM (..) WHERE PRI_KEY=1 */
    uni_key_query = pt_make_select_count_star (parser);
    if (uni_key_query == NULL)
      {
	return NULL;
      }

    /* add to FROM and empy entity, the entity will be populated later */
    from_item = pt_add_table_name_to_from_list (parser, uni_key_query, NULL, NULL, DB_AUTH_NONE);
    if (from_item == NULL)
      {
	return NULL;
      }
    alias_subquery = pt_name (parser, "constraints_uni_key");

    from_item->info.spec.derived_table = sub_query;
    from_item->info.spec.meta_class = PT_MISC_NONE;
    from_item->info.spec.range_var = alias_subquery;
    from_item->info.spec.derived_table_type = PT_IS_SUBQUERY;
    from_item->info.spec.join_type = PT_JOIN_NONE;

    where_item1 = pt_make_pred_name_int_val (parser, PT_EQ, "UNI_KEY", 1);
    uni_key_query->info.query.q.select.where =
      parser_append_node (where_item1, uni_key_query->info.query.q.select.where);
    /* uni_key_count query is done */
  }

  {
    /* mul_count : (SELECT count (*) FROM (SELECT IK.key_attr_name ATTR FROM _db_index_key IK , _db_index I WHERE IK IN
     * I.key_attrs AND IK.key_attr_name = A.attr_name AND I.class_of = A.class_of AND A.class_of.class_name =
     * C.class_name AND IK.key_order = 0) constraints_no_index ) */
    PT_NODE *sub_query = NULL;
    PT_NODE *from_item = NULL;
    PT_NODE *where_item1 = NULL;
    PT_NODE *where_item2 = NULL;
    PT_NODE *alias_subquery = NULL;

    /* SELECT IK.key_attr_name ATTR FROM _db_index_key IK , _db_index I WHERE IK IN I.key_attrs AND IK.key_attr_name =
     * A.attr_name AND I.class_of = A.class_of AND A.class_of.class_name = C.class_name AND IK.key_order = 0 */
    sub_query = parser_new_node (parser, PT_SELECT);
    if (sub_query == NULL)
      {
	return NULL;
      }

    /* SELECT list : */
    pt_add_name_col_to_sel_list (parser, sub_query, "IK.key_attr_name", "ATTR");
    /* .. FROM : */
    from_item = pt_add_table_name_to_from_list (parser, sub_query, "_db_index_key", "IK", DB_AUTH_SELECT);
    from_item = pt_add_table_name_to_from_list (parser, sub_query, "_db_index", "I", DB_AUTH_SELECT);

    /* .. WHERE : */
    where_item1 = pt_make_pred_with_identifiers (parser, PT_IS_IN, "IK", "I.key_attrs");
    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "IK.key_attr_name", "A.attr_name");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "I.class_of", "A.class_of");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "A.class_of.class_name", "C.class_name");
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    where_item2 = pt_make_pred_name_int_val (parser, PT_EQ, "IK.key_order", 0);
    where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

    /* where should be empty */
    assert (sub_query->info.query.q.select.where == NULL);
    sub_query->info.query.q.select.where = parser_append_node (where_item1, sub_query->info.query.q.select.where);

    /* outer query : SELECT count (*) FROM (..) WHERE PRI_KEY=1 */
    mul_query = pt_make_select_count_star (parser);

    /* add to FROM and empy entity, the entity will be populated later */
    from_item = pt_add_table_name_to_from_list (parser, mul_query, NULL, NULL, DB_AUTH_NONE);
    if (from_item == NULL)
      {
	return NULL;
      }
    alias_subquery = pt_name (parser, "constraints_no_index");
    assert (alias_subquery != NULL);

    from_item->info.spec.derived_table = sub_query;
    from_item->info.spec.meta_class = PT_MISC_NONE;
    from_item->info.spec.range_var = alias_subquery;
    from_item->info.spec.derived_table_type = PT_IS_SUBQUERY;
    from_item->info.spec.join_type = PT_JOIN_NONE;
    /* mul_count query is done */
  }

  /* IF ( pri_key_count > 0, 'PRI' , IF (uni_key_count > 0 , 'UNI', IF (mul_count > 0 , 'MUL', '') ) ) */
  {
    PT_NODE *if_node1 = NULL;
    PT_NODE *if_node2 = NULL;
    PT_NODE *if_node3 = NULL;

    {
      /* IF (mul_count > 0 , 'MUL', '' */
      PT_NODE *pred_rhs = NULL;
      PT_NODE *pred = NULL;

      pred_rhs = pt_make_integer_value (parser, 0);

      pred = parser_make_expression (parser, PT_GT, mul_query, pred_rhs, NULL);

      if_node3 = pt_make_if_with_strings (parser, pred, "MUL", "", NULL);
    }

    {
      /* IF (uni_key_count > 0 , 'UNI', (..IF..) */
      PT_NODE *pred_rhs = NULL;
      PT_NODE *pred = NULL;
      PT_NODE *string1_node = NULL;

      pred_rhs = pt_make_integer_value (parser, 0);

      pred = parser_make_expression (parser, PT_GT, uni_key_query, pred_rhs, NULL);

      string1_node = pt_make_string_value (parser, "UNI");

      if_node2 = pt_make_if_with_expressions (parser, pred, string1_node, if_node3, NULL);
    }

    {
      /* pri_key_count > 0, 'PRI', (..IF..) */
      PT_NODE *pred_rhs = NULL;
      PT_NODE *pred = NULL;
      PT_NODE *string1_node = NULL;

      pred_rhs = pt_make_integer_value (parser, 0);

      pred = parser_make_expression (parser, PT_GT, pri_key_query, pred_rhs, NULL);

      string1_node = pt_make_string_value (parser, "PRI");

      if_node1 = pt_make_if_with_expressions (parser, pred, string1_node, if_node2, "Key");
    }
    key_node = if_node1;
  }
  return key_node;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * pt_make_sort_spec_with_identifier() - builds a SORT_SPEC for GROUP BY or
 *				        ORDER BY using a column indentifier
 *
 *   return: newly build node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *   identifier(in): full name of identifier
 *   sort_mode(in): sorting ascendint or descending; if this parameter is not
 *		    PT_ASC or PT_DESC, the function will return NULL
 */
static PT_NODE *
pt_make_sort_spec_with_identifier (PARSER_CONTEXT * parser, const char *identifier, PT_MISC_TYPE sort_mode)
{
  PT_NODE *group_by_node = NULL;
  PT_NODE *group_by_col = NULL;

  if (sort_mode != PT_ASC && sort_mode != PT_DESC)
    {
      assert (false);
      return NULL;
    }
  group_by_node = parser_new_node (parser, PT_SORT_SPEC);
  if (group_by_node == NULL)
    {
      return NULL;
    }

  group_by_col = pt_make_dotted_identifier (parser, identifier);
  group_by_node->info.sort_spec.asc_or_desc = sort_mode;
  group_by_node->info.sort_spec.expr = group_by_col;

  return group_by_node;
}

/*
 * pt_make_sort_spec_with_number() - builds a SORT_SPEC for ORDER BY using
 *					a numeric indentifier
 *  used in : < ORDER BY <x> <ASC|DESC> >
 *
 *   return: newly build node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *   number_pos(in): position number for ORDER BY
 *   sort_mode(in): sorting ascendint or descending; if this parameter is not
 *		    PT_ASC or PT_DESC, the function will return NULL
 */
static PT_NODE *
pt_make_sort_spec_with_number (PARSER_CONTEXT * parser, const int number_pos, PT_MISC_TYPE sort_mode)
{
  PT_NODE *sort_spec_node = NULL;
  PT_NODE *sort_spec_num = NULL;

  if (sort_mode != PT_ASC && sort_mode != PT_DESC)
    {
      assert (false);
      return NULL;
    }
  sort_spec_node = parser_new_node (parser, PT_SORT_SPEC);
  if (sort_spec_node == NULL)
    {
      return NULL;
    }

  sort_spec_num = pt_make_integer_value (parser, number_pos);
  sort_spec_node->info.sort_spec.asc_or_desc = sort_mode;
  sort_spec_node->info.sort_spec.expr = sort_spec_num;

  return sort_spec_node;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * pt_make_collection_type_subquery_node() - builds a SELECT subquery used
 *					construct the string to display
 *					the list of sub-types for a collection
 *					type (SET , SEQUENCE, MULTISET);
 *					used to build SHOW COLUMNS statement
 *
 *
 *	  SELECT AA.attr_name ATTR,
 *		  GROUP_CONCAT( TT.type_name ORDER BY 1 SEPARATOR ',')
 *			Composed_types
 *	     FROM _db_attribute AA, _db_domain DD , _db_data_type TT
 *	     WHERE AA.class_of.class_name = '<table_name>' AND
 *		   DD.data_type = TT.type_id AND
 *		   DD.object_of IN AA.domains
 *	     GROUP BY AA.attr_name)
 *
 *   return: newly build node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *   table_name(in): name of table to filter by ; only the columns from this
 *		     table are checked for their type
 *
 */
static PT_NODE *
pt_make_collection_type_subquery_node (PARSER_CONTEXT * parser, const char *table_name)
{
  PT_NODE *where_item1 = NULL;
  PT_NODE *where_item2 = NULL;
  PT_NODE *from_item = NULL;
  PT_NODE *query = NULL;

  assert (table_name != NULL);

  /* SELECT .. FROM .. WHERE */
  query = parser_new_node (parser, PT_SELECT);
  if (query == NULL)
    {
      return NULL;
    }

  query->info.query.is_subquery = PT_IS_SUBQUERY;

  /* SELECT list : */
  pt_add_name_col_to_sel_list (parser, query, "AA.attr_name", "ATTR");

  {
    /* add GROUP_CONCAT (...) */
    PT_NODE *sel_item = NULL;
    PT_NODE *group_concat_field = NULL;
    PT_NODE *group_concat_sep = NULL;
    PT_NODE *order_by_item = NULL;

    sel_item = parser_new_node (parser, PT_FUNCTION);
    if (sel_item == NULL)
      {
	return NULL;
      }

    sel_item->info.function.function_type = PT_GROUP_CONCAT;
    sel_item->info.function.all_or_distinct = PT_ALL;

    group_concat_field = pt_make_dotted_identifier (parser, "TT.type_name");
    group_concat_sep = pt_make_string_value (parser, ",");
    sel_item->info.function.arg_list = parser_append_node (group_concat_sep, group_concat_field);

    /* add ORDER BY */
    assert (sel_item->info.function.order_by == NULL);

    /* By 1 */
    order_by_item = pt_make_sort_spec_with_number (parser, 1, PT_ASC);
    sel_item->info.function.order_by = order_by_item;

    sel_item->alias_print = pt_append_string (parser, NULL, "Composed_types");
    query->info.query.q.select.list = parser_append_node (sel_item, query->info.query.q.select.list);
  }

  /* FROM : */
  from_item = pt_add_table_name_to_from_list (parser, query, "_db_attribute", "AA", DB_AUTH_SELECT);
  from_item = pt_add_table_name_to_from_list (parser, query, "_db_domain", "DD", DB_AUTH_SELECT);
  from_item = pt_add_table_name_to_from_list (parser, query, "_db_data_type", "TT", DB_AUTH_SELECT);

  /* WHERE : */
  /* AA.class_of.class_name = '<table_name>' */
  where_item1 = pt_make_pred_name_string_val (parser, PT_EQ, "AA.class_of.class_name", table_name);
  /* DD.data_type = TT.type_id */
  where_item2 = pt_make_pred_with_identifiers (parser, PT_EQ, "DD.data_type", "TT.type_id");
  /* item1 = item2 AND item2 */
  where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

  /* DD.object_of IN AA.domains */
  where_item2 = pt_make_pred_with_identifiers (parser, PT_IS_IN, "DD.object_of", "AA.domains");
  where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);

  query->info.query.q.select.where = parser_append_node (where_item1, query->info.query.q.select.where);

  /* GROUP BY : */
  {
    PT_NODE *group_by_node = NULL;

    group_by_node = pt_make_sort_spec_with_identifier (parser, "AA.attr_name", PT_ASC);
    if (group_by_node == NULL)
      {
	return NULL;
      }
    query->info.query.q.select.group_by = group_by_node;
  }

  return query;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * pt_make_dummy_query_check_table() - builds a SELECT subquery used check
 *				  if the table exists; when attached to
 *				  the SHOW statement, it should cause an
 *				  execution error, instead of displaying
 *				  'no results';
 *				  used to build SHOW COLUMNS statement
 *
 *		SELECT COUNT(*) FROM <table_name> LIMIT 1;
 *
 *   return: newly build node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *   table_name(in): name of table
 *
 */
static PT_NODE *
pt_make_dummy_query_check_table (PARSER_CONTEXT * parser, const char *table_name)
{
  PT_NODE *limit_item = NULL;
  PT_NODE *from_item = NULL;
  PT_NODE *query = NULL;

  assert (table_name != NULL);

  /* This query should cause an execution errors when performing SHOW COLUMNS on a non-existing table or when the user
   * doesn't have SELECT privilege on that table; A simpler query like: SELECT 1 FROM <table_name> WHERE FALSE; is
   * removed during parse tree optimizations, and no error is printed when user has insuficient privileges. We need a
   * query which will not be removed on translation (in order to be kept up to the authentication stage, but also with
   * low impact on performance. */
  /* We use : SELECT COUNT(*) FROM <table_name> LIMIT 1; TODO: this will impact performance so we might find a better
   * solution */
  query = pt_make_select_count_star (parser);
  if (query == NULL)
    {
      return NULL;
    }
  from_item = pt_add_table_name_to_from_list (parser, query, table_name, "DUMMY", DB_AUTH_NONE);

  limit_item = pt_make_integer_value (parser, 1);
  query->info.query.limit = limit_item;

  return query;
}

/*
 * pt_make_query_show_table() - builds the query used for SHOW TABLES
 *
 *    SELECT * FROM (SELECT C.class_name AS tables_in_<dbname>,
 *			    IF(class_type='CLASS','VIEW','BASE TABLE')
 *				AS table_type
 *		     FROM db_class C
 *		     WHERE is_system_class='NO') show_tables
 *    ORDER BY 1;
 *
 *   return: newly build node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *   is_full_syntax(in): true, if the SHOW statement contains the 'FULL' token
 *   like_where_syntax(in): indicator of presence for LIKE or WHERE clauses in
 *			   SHOW statement. Values : 0 = none of LIKE or WHERE,
 *			   1 = contains LIKE, 2 = contains WHERE
 *   like_or_where_expr(in): node expression supplied as condition (in WHERE)
 *			     or RHS for LIKE
 *
 */
PT_NODE *
pt_make_query_show_table (PARSER_CONTEXT * parser, bool is_full_syntax, int like_where_syntax,
			  PT_NODE * like_or_where_expr)
{
  PT_NODE *node = NULL;
  PT_NODE *sub_query = NULL;
  PT_NODE *from_item = NULL;
  PT_NODE *where_item = NULL;
  char tables_col_name[SM_MAX_IDENTIFIER_LENGTH] = { 0 };

  {
    char *db_name = db_get_database_name ();
    const char *const col_header = "Tables_in_";

    if (db_name == NULL)
      {
	return NULL;
      }

    strcpy (tables_col_name, col_header);
    strncat (tables_col_name, db_name, SM_MAX_IDENTIFIER_LENGTH - strlen (col_header) - 1);
    tables_col_name[SM_MAX_IDENTIFIER_LENGTH - 1] = '\0';
    db_string_free (db_name);
    db_name = NULL;
  }

  sub_query = parser_new_node (parser, PT_SELECT);
  if (sub_query == NULL)
    {
      return NULL;
    }

  /* ------ SELECT list ------- */
  pt_add_name_col_to_sel_list (parser, sub_query, "C.class_name", tables_col_name);

  /* ------ SELECT ... FROM ------- */
  /* db_class is a view on the _db_class table; we are selecting from the view, to avoid checking the authorization as
   * this check is already performed by the view */
  from_item = pt_add_table_name_to_from_list (parser, sub_query, "db_class", "C", DB_AUTH_SELECT);

  /* ------ SELECT ... WHERE ------- */
  /* create item for "WHERE is_system_class = 'NO'" */
  where_item = pt_make_pred_name_string_val (parser, PT_EQ, "is_system_class", "NO");
  sub_query->info.query.q.select.where = parser_append_node (where_item, sub_query->info.query.q.select.where);

  if (is_full_syntax)
    {
      /* SHOW FULL : add second column : 'BASE TABLE' or 'VIEW' */
      PT_NODE *eq_node = NULL;
      PT_NODE *if_node = NULL;

      /* create IF ( class_type = 'CLASS', 'BASE TABLE', 'VIEW') */
      eq_node = pt_make_pred_name_string_val (parser, PT_EQ, "class_type", "CLASS");
      if_node = pt_make_if_with_strings (parser, eq_node, "BASE TABLE", "VIEW", "Table_type");

      /* add IF to SELECT list, list should not be empty at this point */
      assert (sub_query->info.query.q.select.list != NULL);

      pt_add_name_col_to_sel_list (parser, sub_query, "C.owner_name", "Owner");
      sub_query->info.query.q.select.list = parser_append_node (if_node, sub_query->info.query.q.select.list);
    }

  /* done with subquery, create the enclosing query : SELECT * from ( SELECT .... ) show_tables; */

  node = pt_make_outer_select_for_show_stmt (parser, sub_query, "show_tables");
  if (node == NULL)
    {
      return NULL;
    }

  {
    /* add ORDER BY */
    PT_NODE *order_by_item = NULL;

    assert (node->info.query.order_by == NULL);
    /* By Tables_in_<db_name> */
    order_by_item = pt_make_sort_spec_with_number (parser, 1, PT_ASC);
    node->info.query.order_by = parser_append_node (order_by_item, node->info.query.order_by);
  }

  if (like_or_where_expr != NULL)
    {
      if (like_where_syntax == 1)
	{
	  /* make LIKE */
	  where_item = pt_make_like_col_expr (parser, like_or_where_expr, tables_col_name);
	}
      else
	{
	  /* WHERE */
	  assert (like_where_syntax == 2);
	  where_item = like_or_where_expr;
	}

      node->info.query.q.select.where = parser_append_node (where_item, node->info.query.q.select.where);
    }
  else
    {
      assert (like_where_syntax == 0);
    }

  return node;
}

/*
 * check_arg_valid() - check argument type and set error code if not valid
 *
 *   return: true - valid, false - not valid, semantic check error will set when return false.
 *   parser(in):
 *   arg_meta(in): argument validation rule
 *   arg_num(in): argument sequence
 *   val(in): argument value node
 */
static bool
check_arg_valid (PARSER_CONTEXT * parser, const SHOWSTMT_NAMED_ARG * arg_meta, int arg_num, PT_NODE * val)
{
  bool valid = false;

  switch (arg_meta->type)
    {
    case AVT_INTEGER:
      if (PT_IS_VALUE_NODE (val) && val->type_enum == PT_TYPE_INTEGER)
	{
	  valid = true;
	}
      else if (arg_meta->optional && PT_IS_NULL_NODE (val))
	{
	  valid = true;
	}

      if (!valid)
	{
	  /* expect unsigned integer value in here */
	  PT_ERRORmf2 (parser, val, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNEXPECTED_NTH_ARGUMENT,
		       "positive integer value", arg_num);
	}
      break;

    case AVT_STRING:
      if (PT_IS_VALUE_NODE (val) && val->type_enum == PT_TYPE_CHAR)
	{
	  valid = true;
	}
      else if (arg_meta->optional && PT_IS_NULL_NODE (val))
	{
	  valid = true;
	}

      if (!valid)
	{
	  /* expect string value in here */
	  PT_ERRORmf2 (parser, val, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNEXPECTED_NTH_ARGUMENT, "string value",
		       arg_num);
	}
      break;

    case AVT_IDENTIFIER:
      if (PT_IS_NAME_NODE (val))
	{
	  valid = true;
	}
      else if (arg_meta->optional && PT_IS_NULL_NODE (val))
	{
	  valid = true;
	}

      if (!valid)
	{
	  /* expect identifier in here */
	  PT_ERRORmf2 (parser, val, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNEXPECTED_NTH_ARGUMENT, "identifier",
		       arg_num);
	}
      break;

    default:
      assert (0);
    }

  return valid;
}

/*
 * pt_resolve_showstmt_args_unnamed() -
 *   do semantic check for unnamed arguments by specified meta data
 *   from SHOWSTMT_NAMED_ARG.
 *
 *   return: newly build node (PT_NODE) for arguments
 *   parser(in): Parser context
 *   arg_infos(in): array for meta data of argument
 *   arg_info_count(in): array count of arg_infos
 *   arg_infos(in): argument node to be processed
 */
static PT_NODE *
pt_resolve_showstmt_args_unnamed (PARSER_CONTEXT * parser, const SHOWSTMT_NAMED_ARG * arg_infos, int arg_info_count,
				  PT_NODE * args)
{
  int i;
  char lower_table_name[DB_MAX_IDENTIFIER_LENGTH];
  PT_NODE *arg, *id_string;
  PT_NODE *prev = NULL, *head = NULL;

  if (arg_info_count == 0)
    {
      return args;
    }

  /* process each argument by meta information */
  i = 0;
  arg = args;

  for (; i < arg_info_count && arg != NULL; i++, arg = arg->next)
    {
      if (!check_arg_valid (parser, &arg_infos[i], i + 1, arg))
	{
	  goto error;
	}

      if (arg_infos[i].type == AVT_IDENTIFIER)
	{
	  /* store user-specified-name in info.name.original. */
	  parser_walk_tree (parser, arg, NULL, NULL, pt_set_user_specified_name, NULL);
	  if (pt_has_error (parser))
	    {
	      goto error;
	    }

	  intl_identifier_lower (arg->info.name.original, lower_table_name);

	  /* replace identifier node with string value node */
	  id_string = pt_make_string_value (parser, lower_table_name);
	  if (id_string == NULL)
	    {
	      goto error;
	    }

	  id_string->next = arg->next;
	  arg = id_string;
	}

      if (prev == NULL)
	{
	  head = arg;
	}
      else
	{
	  prev->next = arg;
	}

      prev = arg;
    }

  if (arg != NULL)
    {
      /* too many arguments, n-th argument is not needed */
      PT_ERRORm (parser, arg, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_TOO_MANY_ARGUMENT);
      goto error;
    }

  if (i < arg_info_count)
    {
      /* too few arguments */
      PT_ERRORmf (parser, head, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_TOO_FEW_ARGUMENT, arg_info_count);
      goto error;
    }

  return head;

error:
  return NULL;
}

/*
 * pt_resolve_showstmt_args_named() -
 *   do semantic check for named arguments by specified meta data
 *   from SHOWSTMT_NAMED_ARG.
 *
 *   return: newly build node (PT_NODE) for arguments
 *   parser(in): Parser context
 *   arg_infos(in): array for meta data of argument
 *   arg_info_count(in): array count of arg_infos
 *   arg_infos(in): argument node to be processed
 */
static PT_NODE *
pt_resolve_showstmt_args_named (PARSER_CONTEXT * parser, const SHOWSTMT_NAMED_ARG * arg_infos, int arg_info_count,
				PT_NODE * args)
{
  int i;
  bool found = false;
  PT_NODE *name_node, *value_node;
  PT_NODE *prev = NULL, *res = NULL;
  PT_NODE *arg = NULL;

  if (arg_info_count == 0)
    {
      return args;
    }

  for (i = 0; i < arg_info_count; i++)
    {
      found = false;
      prev = NULL;

      for (arg = args; arg != NULL; arg = arg->next)
	{
	  assert (arg->node_type == PT_NAMED_ARG);

	  name_node = arg->info.named_arg.name;
	  value_node = arg->info.named_arg.value;

	  if (strcasecmp (name_node->info.name.original, arg_infos[i].name) == 0)
	    {
	      if (!check_arg_valid (parser, &arg_infos[i], i + 1, value_node))
		{
		  goto error;
		}

	      if (arg_infos[i].type == AVT_IDENTIFIER)
		{
		  /* replace identifier node with string value node */
		  value_node = pt_make_string_value (parser, value_node->info.name.original);
		}

	      res = parser_append_node (value_node, res);
	      arg->info.named_arg.value = NULL;

	      /* remove processed arg */
	      if (prev)
		{
		  prev->next = arg->next;
		}
	      else
		{
		  args = arg->next;
		}
	      found = true;
	      break;
	    }

	  prev = arg;
	}

      if (!found)
	{
	  /* missing argument */
	  PT_ERRORmf (parser, args, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_MISSING_ARGUMENT, arg_infos[i].name);
	  goto error;
	}
    }

  /* all argument should be processed and nothing left */
  if (args != NULL)
    {
      /* unknown argument */
      PT_ERRORmf (parser, args, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNKNOWN_ARGUMENT,
		  arg->info.named_arg.name->info.name.original);
      goto error;
    }

  return res;

error:
  return NULL;
}

/*
 * pt_make_query_showstmt () - builds the query for SHOW statement
 *
 *   return: newly built node (PT_NODE), NULL if construction fails
 *   parser(in): Parser context
 *   type (int): show statement type
 *   arg (in): show statement arguments
 *
 * Notes: make query as:
 *
 *    SELECT *
 *     FROM (pt_showstmt_info(type, args))
 *     [WHERE expr]
 *     [ORDER BY sort_col asc_or_desc]
 *
 */
PT_NODE *
pt_make_query_showstmt (PARSER_CONTEXT * parser, unsigned int type, PT_NODE * args, int like_where_syntax,
			PT_NODE * like_or_where_expr)
{
  const SHOWSTMT_METADATA *meta = NULL;
  const SHOWSTMT_COLUMN_ORDERBY *orderby = NULL;
  int num_orderby;
  PT_NODE *query = NULL;
  PT_NODE *value, *from_item, *showstmt_info;
  PT_NODE *order_by_item;
  int i;

  /* get show column info */
  meta = showstmt_get_metadata ((SHOWSTMT_TYPE) type);

  if (meta->only_for_dba)
    {
      if (!au_is_dba_group_member (Au_user))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, meta->alias_print);
	  PT_ERRORc (parser, NULL, er_msg ());
	  return NULL;
	}
    }

  orderby = meta->orderby;
  num_orderby = meta->num_orderby;

  query = parser_new_node (parser, PT_SELECT);
  if (query == NULL)
    {
      return NULL;
    }

  PT_SELECT_INFO_SET_FLAG (query, PT_SELECT_INFO_READ_ONLY);

  value = parser_new_node (parser, PT_VALUE);
  if (value == NULL)
    {
      goto error;
    }
  value->type_enum = PT_TYPE_STAR;
  query->info.query.q.select.list = parser_append_node (value, query->info.query.q.select.list);

  showstmt_info = parser_new_node (parser, PT_SHOWSTMT);
  if (showstmt_info == NULL)
    {
      goto error;
    }
  showstmt_info->info.showstmt.show_type = (SHOWSTMT_TYPE) type;

  if (meta->args != NULL)
    {
      if (meta->args[0].name == NULL)
	{
	  showstmt_info->info.showstmt.show_args =
	    pt_resolve_showstmt_args_unnamed (parser, meta->args, meta->arg_size, args);
	}
      else
	{
	  showstmt_info->info.showstmt.show_args =
	    pt_resolve_showstmt_args_named (parser, meta->args, meta->arg_size, args);
	}
      if (showstmt_info->info.showstmt.show_args == NULL)
	{
	  goto error;
	}
    }

  /* add to FROM an empty entity, the entity will be populated later */
  from_item = pt_add_table_name_to_from_list (parser, query, NULL, NULL, DB_AUTH_NONE);
  if (from_item == NULL)
    {
      goto error;
    }
  from_item->info.spec.derived_table = showstmt_info;
  from_item->info.spec.derived_table_type = PT_IS_SHOWSTMT;
  from_item->info.spec.meta_class = PT_MISC_NONE;
  from_item->info.spec.join_type = PT_JOIN_NONE;

  if (like_or_where_expr != NULL)
    {
      PT_NODE *where_item = NULL;

      if (like_where_syntax == 1)
	{
	  /* there would be least one column */
	  assert (meta->num_cols > 0);
	  where_item = pt_make_like_col_expr (parser, like_or_where_expr, meta->cols[0].name);
	}
      else
	{
	  assert (like_where_syntax == 2);
	  where_item = like_or_where_expr;
	}

      query->info.query.q.select.where = parser_append_node (where_item, query->info.query.q.select.where);
    }
  else
    {
      assert (like_where_syntax == 0);
    }

  for (i = 0; i < num_orderby; i++)
    {
      order_by_item = pt_make_sort_spec_with_number (parser, orderby[i].pos, orderby[i].asc ? PT_ASC : PT_DESC);
      if (order_by_item == NULL)
	{
	  goto error;
	}
      query->info.query.order_by = parser_append_node (order_by_item, query->info.query.order_by);
    }
  return query;

error:
  if (query != NULL)
    {
      parser_free_tree (parser, query);
    }

  return NULL;
}

/*
 * pt_make_query_show_columns() - builds the query for SHOW COLUMNS
 *
 *   return: newly built node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *   original_cls_id(in): node (PT_NAME) containing name of class
 *
 *   SELECT Field	AS Field,
 *	    Type	AS Type
 *	    [Collation  AS Collation]
 *	    Null	AS Null
 *	    Key		AS Key
 *	    Default	AS Default
 *	    Extra	AS Extra
 *	    [Comment    AS Comment]
 *   FROM
 *   (SELECT   0 AS Attr_Type,
 *	       0 AS Def_Order
 *	      "" AS Field,
 *	       0 AS Type,
 *	      ["" AS Collation]
 *	      "" AS Null,
 *	       0 AS Key,
 *	      "" AS Default,
 *	      "" AS Extra,
 *	      ["" AS Comment]
 *     FROM <table> ORDER BY 3, 5)
 *   [LIKE 'pattern' | WHERE expr];
 *
 *   like_where_syntax(in): indicator of presence for LIKE or WHERE clauses in
 *			   SHOW statement. Values : 0 = none of LIKE or WHERE,
 *			   1 = contains LIKE, 2 = contains WHERE
 *   like_or_where_expr(in): node expression supplied as condition (in WHERE)
 *			     or RHS for LIKE
 *
 * Note : Order is defined by: attr_type (shared attributes first, then
 *	  class attributes, then normal attributes), order of definition in
 *	  table
 *	  [ ] -> optional fields controlled by 'is_show_full' argument
 * Note : At execution, all empty fields from inner query will be replaced by
 *	  values that will be read from class schema
 */
PT_NODE *
pt_make_query_show_columns (PARSER_CONTEXT * parser, PT_NODE * original_cls_id, int like_where_syntax,
			    PT_NODE * like_or_where_expr, int is_show_full)
{
  PT_NODE *from_item = NULL;
  PT_NODE *order_by_item = NULL;
  PT_NODE *sub_query = NULL;
  PT_NODE *outer_query = NULL;
  char lower_table_name[DB_MAX_IDENTIFIER_LENGTH];
  PT_NODE *value = NULL, *value_list = NULL;
  DB_VALUE db_valuep[10];
  const char **psubquery_aliases = NULL, **pquery_names = NULL, **pquery_aliases = NULL;
  int subquery_list_size = is_show_full ? 10 : 8;
  int query_list_size = subquery_list_size - 2;

  const char *subquery_aliases[] = { "Attr_Type", "Def_Order", "Field", "Type", "Null", "Key", "Default",
    "Extra"
  };
  const char *subquery_full_aliases[] = { "Attr_Type", "Def_Order", "Field", "Type", "Collation", "Null",
    "Key", "Default", "Extra", "Comment"
  };

  const char *query_names[] = { "Field", "Type", "Null", "Key", "Default", "Extra" };

  const char *query_aliases[] = { "Field", "Type", "Null", "Key", "Default", "Extra" };

  const char *query_full_names[] = { "Field", "Type", "Collation", "Null", "Key", "Default", "Extra",
    "Comment"
  };

  const char *query_full_aliases[] = { "Field", "Type", "Collation", "Null", "Key", "Default", "Extra",
    "Comment"
  };

  int i = 0;

  assert (original_cls_id != NULL);
  assert (original_cls_id->node_type == PT_NAME);

  sub_query = parser_new_node (parser, PT_SELECT);
  if (sub_query == NULL)
    {
      return NULL;
    }

  if (is_show_full)
    {
      PT_SELECT_INFO_SET_FLAG (sub_query, PT_SELECT_FULL_INFO_COLS_SCHEMA);
    }
  else
    {
      PT_SELECT_INFO_SET_FLAG (sub_query, PT_SELECT_INFO_COLS_SCHEMA);
    }

  /* store user-specified-name in info.name.original. */
  parser_walk_tree (parser, original_cls_id, NULL, NULL, pt_set_user_specified_name, NULL);
  if (pt_has_error (parser))
    {
      return NULL;
    }

  intl_identifier_lower (original_cls_id->info.name.original, lower_table_name);

  db_make_int (db_valuep + 0, 0);
  db_make_int (db_valuep + 1, 0);
  for (i = 2; i < subquery_list_size; i++)
    {
      db_value_domain_default (db_valuep + i, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			       LANG_SYS_COLLATION, NULL);
    }

  psubquery_aliases = is_show_full ? subquery_full_aliases : subquery_aliases;
  pquery_names = is_show_full ? query_full_names : query_names;
  pquery_aliases = is_show_full ? query_full_aliases : query_aliases;

  for (i = 0; i < subquery_list_size; i++)
    {
      value = pt_dbval_to_value (parser, db_valuep + i);
      if (value == NULL)
	{
	  goto error;
	}
      value->alias_print = pt_append_string (parser, NULL, psubquery_aliases[i]);
      value_list = parser_append_node (value, value_list);
    }

  sub_query->info.query.q.select.list = value_list;
  value_list = NULL;

  from_item = pt_add_table_name_to_from_list (parser, sub_query, lower_table_name, NULL, DB_AUTH_NONE);
  if (from_item == NULL)
    {
      goto error;
    }

  if (pt_make_outer_select_for_show_columns (parser, sub_query, NULL, pquery_names, pquery_aliases, query_list_size,
					     is_show_full, &outer_query) != NO_ERROR)
    {
      goto error;
    }

  order_by_item = pt_make_sort_spec_with_identifier (parser, "Attr_Type", PT_DESC);
  if (order_by_item == NULL)
    {
      goto error;
    }
  outer_query->info.query.order_by = parser_append_node (order_by_item, outer_query->info.query.order_by);

  order_by_item = pt_make_sort_spec_with_identifier (parser, "Def_Order", PT_ASC);
  if (order_by_item == NULL)
    {
      goto error;
    }
  outer_query->info.query.order_by = parser_append_node (order_by_item, outer_query->info.query.order_by);

  /* no ORDER BY to outer SELECT */
  /* add LIKE or WHERE from SHOW , if present */
  if (like_or_where_expr != NULL)
    {
      PT_NODE *where_item = NULL;

      if (like_where_syntax == 1)
	{
	  /* LIKE token */
	  where_item = pt_make_like_col_expr (parser, like_or_where_expr, "Field");
	}
      else
	{
	  /* WHERE token */
	  assert (like_where_syntax == 2);
	  where_item = like_or_where_expr;
	}

      outer_query->info.query.q.select.where = parser_append_node (where_item, outer_query->info.query.q.select.where);
    }
  else
    {
      assert (like_where_syntax == 0);
    }

  return outer_query;

error:
  if (outer_query)
    {
      parser_free_tree (parser, outer_query);
    }
  else if (sub_query)
    {
      parser_free_tree (parser, sub_query);
    }

  if (value_list)
    {
      parser_free_tree (parser, value_list);
    }

  return NULL;
}

/*
 * pt_help_show_create_table() help to generate create table string.
 * parser(in)    : Parser context
 * table_name(in): table name node
 * strbuf(out)   : string of create table.
 */
static void
pt_help_show_create_table (PARSER_CONTEXT * parser, PT_NODE * table_name, string_buffer & strbuf)
{
  DB_OBJECT *class_op;
  int is_class = 0;

  /* look up class in all schema's */
  class_op = sm_find_class (table_name->info.name.original);
  if (class_op == NULL)
    {
      if (er_errid () != NO_ERROR)
	{
	  PT_ERRORc (parser, table_name, er_msg ());
	}
      return;
    }

  is_class = db_is_class (class_op);
  if (is_class < 0)
    {
      if (er_errid () != NO_ERROR)
	{
	  PT_ERRORc (parser, table_name, er_msg ());
	}
      return;
    }
  else if (!is_class)
    {
      PT_ERRORmf2 (parser, table_name, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_IS_NOT_A,
		   table_name->info.name.original, pt_show_misc_type (PT_CLASS));
    }

  object_printer obj_print (strbuf);
  obj_print.describe_class (class_op);

  if (strbuf.len () == 0)
    {
      int error = er_errid ();

      assert (error != NO_ERROR);

      if (error == ER_AU_SELECT_FAILURE)
	{
	  PT_ERRORmf2 (parser, table_name, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_IS_NOT_AUTHORIZED_ON, "select",
		       db_get_class_name (class_op));
	}
      else
	{
	  PT_ERRORc (parser, table_name, er_msg ());
	}
    }
}

/*
 * pt_make_query_show_create_table() builds the query used for SHOW CREATE
 *				     TABLE
 *
 *    SELECT 'table_name' as TABLE, 'create table ...' as CREATE TABLE
 *      FROM db_root
 *
 * return string of create table.
 * parser(in) : Parser context
 * table_name(in): table name node
 */
PT_NODE *
pt_make_query_show_create_table (PARSER_CONTEXT * parser, PT_NODE * table_name)
{
  PT_NODE *select;

  assert (table_name != NULL);
  assert (table_name->node_type == PT_NAME);

  parser_block_allocator alloc (parser);
  string_buffer strbuf (alloc);

  /* store user-specified-name in info.name.original. */
  parser_walk_tree (parser, table_name, NULL, NULL, pt_set_user_specified_name, NULL);
  if (pt_has_error (parser))
    {
      return NULL;
    }

  pt_help_show_create_table (parser, table_name, strbuf);
  if (strbuf.len () == 0)
    {
      return NULL;
    }

  select = parser_new_node (parser, PT_SELECT);
  if (select == NULL)
    {
      return NULL;
    }

  PT_SELECT_INFO_SET_FLAG (select, PT_SELECT_INFO_READ_ONLY);

  /*
   * SELECT 'table_name' as TABLE, 'create table ...' as CREATE TABLE
   *      FROM db_root
   */
  pt_add_string_col_to_sel_list (parser, select, table_name->info.name.original, "TABLE");
  pt_add_string_col_to_sel_list (parser, select, strbuf.get_buffer (), "CREATE TABLE");
  pt_add_table_name_to_from_list (parser, select, "dual", NULL, DB_AUTH_SELECT);
  return select;
}

/*
 * pt_make_query_show_create_view() - builds the query used for SHOW CREATE
 *				      VIEW
 *
 *    SELECT * FROM
 *      (SELECT IF( VC.vclass_name = '',
 *                  (SELECT COUNT(*) FROM <view_name> LIMIT 1),
 *                  LOWER(VC.owner_name) + '.' + VC.vclass_name )
 *                AS VIEW,
 *              IF( VC.comment IS NULL or VC.comment = '',
 *                  VC.vclass_def,
 *                  VC.vclass_def + ' COMMENT=''' + VC.comment + '''' )
 *                AS [CREATE VIEW]
 *              FROM db_vclass VC
 *              WHERE VC.vclass_name=<lower_view_name> AND
 *                    VC.owner_name=<upper_owner_name>)
 *     show_create_view;
 *
 *  Note : The first column in query (name of view = VC.vclass_name) is wrapped
 *         with IF, in order to accomodate a dummy query, which has the role to
 *         trigger the apropiate error if the view doesn't exist or the user
 *         doesn't have the privilege to SELECT it; the condition in IF
 *         expression (VC.vclass_name = '') is supposed to always evaluate to
 *         false (class name cannot be empty), in order for the query to always
 *         print what it is supposed to (view name); second purpose of the
 *         condition is to avoid optimisation (otherwise the IF will evalute to
 *         <VC.vclass_name>)
 *
 *   return: newly build node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *   view_identifier(in): node identifier for view
 */
PT_NODE *
pt_make_query_show_create_view (PARSER_CONTEXT * parser, PT_NODE * view_identifier)
{
  PT_NODE *node = NULL;
  PT_NODE *from_item = NULL;
  char lower_view_name[DB_MAX_IDENTIFIER_LENGTH];
  char owner_name[DB_MAX_USER_LENGTH];
  char upper_owner_name[DB_MAX_USER_LENGTH];
  bool is_system_class_or_vclass = false;

  assert (view_identifier != NULL);
  assert (view_identifier->node_type == PT_NAME);

  /* store user-specified-name in info.name.original. */
  parser_walk_tree (parser, view_identifier, NULL, NULL, pt_set_user_specified_name, NULL);
  if (pt_has_error (parser))
    {
      return NULL;
    }

  node = parser_new_node (parser, PT_SELECT);
  if (node == NULL)
    {
      return NULL;
    }

  intl_identifier_lower (view_identifier->info.name.original, lower_view_name);

  sm_qualifier_name (lower_view_name, owner_name, DB_MAX_USER_LENGTH);
  intl_identifier_upper (owner_name, upper_owner_name);

  if (sm_check_system_class_by_name (lower_view_name) == true)
    {
      is_system_class_or_vclass = true;
    }

  /* ------ SELECT list ------- */
  {
    /* View name : IF( VC.vclass_name = '',
     *                 (SELECT COUNT(*) FROM <view_name> LIMIT 1),
     *                 LOWER(VC.owner_name) + '.' + VC.vclass_name )
     *               AS View
     */
    PT_NODE *if_true_node = NULL;
    PT_NODE *if_false_node = NULL;
    PT_NODE *pred = NULL;
    PT_NODE *view_field = NULL;
    PT_NODE *concat_arg = NULL, *concat_sep = NULL;
    PT_NODE *qualifier = NULL;

    if_true_node = pt_make_dummy_query_check_table (parser, lower_view_name);
    if_false_node = pt_make_dotted_identifier (parser, "VC.vclass_name");

    /* LOWER(VC.owner_name) + '.' + VC.vclass_name */
    if (!is_system_class_or_vclass)
      {
	concat_arg = pt_make_dotted_identifier (parser, "VC.owner_name");
	concat_arg = parser_make_expression (parser, PT_LOWER, concat_arg, NULL, NULL);
	concat_sep = pt_make_string_value (parser, ".");
	qualifier = parser_make_expression (parser, PT_CONCAT, concat_arg, concat_sep, NULL);
	if_false_node = parser_make_expression (parser, PT_CONCAT, qualifier, if_false_node, NULL);
      }

    pred = pt_make_pred_name_string_val (parser, PT_EQ, "VC.vclass_name", "");

    view_field = pt_make_if_with_expressions (parser, pred, if_true_node, if_false_node, "VIEW");
    node->info.query.q.select.list = parser_append_node (view_field, node->info.query.q.select.list);
  }

  {
    /* Create View: IF( VC.comment IS NULL or VC.comment = '', VC.vclass_def, VC.vclass_def + ' COMMENT=''' +
     * VC.comment + '''' ) AS Create_View */
    PT_NODE *if_true_node = NULL;
    PT_NODE *if_false_node = NULL;
    PT_NODE *pred = NULL;
    PT_NODE *comment_node = NULL;
    PT_NODE *create_view_field = NULL;
    PT_NODE *lhs = NULL, *rhs = NULL;

    if_true_node = pt_make_dotted_identifier (parser, "VC.vclass_def");

    lhs = pt_make_pred_name_string_val (parser, PT_CONCAT, "VC.vclass_def", " comment='");
    rhs = pt_make_pred_name_string_val (parser, PT_CONCAT, "VC.comment", "'");
    if_false_node = parser_make_expression (parser, PT_CONCAT, lhs, rhs, NULL);

    comment_node = pt_make_dotted_identifier (parser, "VC.comment");
    lhs = parser_make_expression (parser, PT_IS_NULL, comment_node, NULL, NULL);
    rhs = pt_make_pred_name_string_val (parser, PT_EQ, "VC.comment", "");
    pred = parser_make_expression (parser, PT_OR, lhs, rhs, NULL);

    create_view_field = pt_make_if_with_expressions (parser, pred, if_true_node, if_false_node, "CREATE VIEW");

    node->info.query.q.select.list = parser_append_node (create_view_field, node->info.query.q.select.list);
  }

  /* ------ SELECT ... FROM ------- */
  from_item = pt_add_table_name_to_from_list (parser, node, "db_vclass", "VC", DB_AUTH_SELECT);

  /* ------ SELECT ... WHERE ------- */
  {
    PT_NODE *where_item1 = NULL, *where_item2 = NULL;

    /* VC.vclass_name = <lower_view_name> */
    where_item1 =
      pt_make_pred_name_string_val (parser, PT_EQ, "VC.vclass_name", sm_remove_qualifier_name (lower_view_name));

    if (!is_system_class_or_vclass)
      {
	/* VC.owner_name = <upper_owner_name> */
	where_item2 = pt_make_pred_name_string_val (parser, PT_EQ, "VC.owner_name", upper_owner_name);

	/* where_item1: where_item1 AND where_item2 */
	where_item1 = parser_make_expression (parser, PT_AND, where_item1, where_item2, NULL);
      }

    /* WHERE list should be empty */
    assert (node->info.query.q.select.where == NULL);
    node->info.query.q.select.where = parser_append_node (where_item1, node->info.query.q.select.where);
  }

  return node;
}

PT_NODE *
pt_make_query_show_exec_stats (PARSER_CONTEXT * parser)
{
  PT_NODE **node = NULL;
  PT_NODE *show_node;
  const char *query =
    "(SELECT 'data_page_fetches' as [variable] , exec_stats('Num_data_page_fetches') as [value])"
    "UNION ALL (SELECT 'data_page_dirties' as [variable] , exec_stats('Num_data_page_dirties') as [value])"
    "UNION ALL (SELECT 'data_page_ioreads' as [variable] , exec_stats('Num_data_page_ioreads') as [value])"
    "UNION ALL (SELECT 'data_page_iowrites' as [variable] , exec_stats('Num_data_page_iowrites') as [value]);";

  /* parser ';' will empty and reset the stack of parser, this make the status machine be right for the next statement,
   * and avoid nested parser statement. */
  parser_parse_string (parser, ";");

  node = parser_parse_string_use_sys_charset (parser, query);
  if (node == NULL)
    {
      return NULL;
    }

  parser->flag.dont_collect_exec_stats = 1;

  show_node = pt_pop (parser);
  assert (show_node == node[0]);

  return node[0];
}

PT_NODE *
pt_make_query_show_exec_stats_all (PARSER_CONTEXT * parser)
{
  PT_NODE **node = NULL;
  PT_NODE *show_node;
  const char *query =
    "(SELECT 'file_creates' as [variable] , exec_stats('Num_file_creates') as [value])"
    "UNION ALL (SELECT 'file_removes' as [variable] , exec_stats('Num_file_removes') as [value])"
    "UNION ALL (SELECT 'file_ioreads' as [variable] , exec_stats('Num_file_ioreads') as [value])"
    "UNION ALL (SELECT 'file_iowrites' as [variable] , exec_stats('Num_file_iowrites') as [value])"
    "UNION ALL (SELECT 'file_iosynches' as [variable] , exec_stats('Num_file_iosynches') as [value])"
    "UNION ALL (SELECT 'data_page_fetches' as [variable] , exec_stats('Num_data_page_fetches') as [value])"
    "UNION ALL (SELECT 'data_page_dirties' as [variable] , exec_stats('Num_data_page_dirties') as [value])"
    "UNION ALL (SELECT 'data_page_ioreads' as [variable] , exec_stats('Num_data_page_ioreads') as [value])"
    "UNION ALL (SELECT 'data_page_iowrites' as [variable] , exec_stats('Num_data_page_iowrites') as [value])"
    "UNION ALL (SELECT 'log_page_ioreads' as [variable] , exec_stats('Num_log_page_ioreads') as [value])"
    "UNION ALL (SELECT 'log_page_iowrites' as [variable] , exec_stats('Num_log_page_iowrites') as [value])"
    "UNION ALL (SELECT 'log_append_records' as [variable] , exec_stats('Num_log_append_records') as [value])"
    "UNION ALL (SELECT 'log_archives' as [variable] , exec_stats('Num_log_archives') as [value])"
    "UNION ALL (SELECT 'log_start_checkpoints' as [variable] , exec_stats('Num_log_start_checkpoints') as [value])"
    "UNION ALL (SELECT 'log_end_checkpoints' as [variable] , exec_stats('Num_log_end_checkpoints') as [value])"
    "UNION ALL (SELECT 'log_wals' as [variable] , exec_stats('Num_log_wals') as [value])"
    "UNION ALL (SELECT 'page_locks_acquired' as [variable] , exec_stats('Num_page_locks_acquired') as [value])"
    "UNION ALL (SELECT 'object_locks_acquired' as [variable] , exec_stats('Num_object_locks_acquired') as [value])"
    "UNION ALL (SELECT 'page_locks_converted' as [variable] , exec_stats('Num_page_locks_converted') as [value])"
    "UNION ALL (SELECT 'object_locks_converted' as [variable] , exec_stats('Num_object_locks_converted') as [value])"
    "UNION ALL (SELECT 'page_locks_re-requested' as [variable] , exec_stats('Num_page_locks_re-requested') as [value])"
    "UNION ALL (SELECT 'object_locks_re-requested' as [variable] , exec_stats('Num_object_locks_re-requested') as [value])"
    "UNION ALL (SELECT 'page_locks_waits' as [variable] , exec_stats('Num_page_locks_waits') as [value])"
    "UNION ALL (SELECT 'object_locks_waits' as [variable] , exec_stats('Num_object_locks_waits') as [value])"
    "UNION ALL (SELECT 'tran_commits' as [variable] , exec_stats('Num_tran_commits') as [value])"
    "UNION ALL (SELECT 'tran_rollbacks' as [variable] , exec_stats('Num_tran_rollbacks') as [value])"
    "UNION ALL (SELECT 'tran_savepoints' as [variable] , exec_stats('Num_tran_savepoints') as [value])"
    "UNION ALL (SELECT 'tran_start_topops' as [variable] , exec_stats('Num_tran_start_topops') as [value])"
    "UNION ALL (SELECT 'tran_end_topops' as [variable] , exec_stats('Num_tran_end_topops') as [value])"
    "UNION ALL (SELECT 'tran_interrupts' as [variable] , exec_stats('Num_tran_interrupts') as [value])"
    "UNION ALL (SELECT 'btree_inserts' as [variable] , exec_stats('Num_btree_inserts') as [value])"
    "UNION ALL (SELECT 'btree_deletes' as [variable] , exec_stats('Num_btree_deletes') as [value])"
    "UNION ALL (SELECT 'btree_updates' as [variable] , exec_stats('Num_btree_updates') as [value])"
    "UNION ALL (SELECT 'btree_covered' as [variable] , exec_stats('Num_btree_covered') as [value])"
    "UNION ALL (SELECT 'btree_noncovered' as [variable] , exec_stats('Num_btree_noncovered') as [value])"
    "UNION ALL (SELECT 'btree_resumes' as [variable] , exec_stats('Num_btree_resumes') as [value])"
    "UNION ALL (SELECT 'btree_multirange_optimization' as [variable] , exec_stats('Num_btree_multirange_optimization') as [value])"
    "UNION ALL (SELECT 'btree_splits' as [variable] , exec_stats('Num_btree_splits') as [value])"
    "UNION ALL (SELECT 'btree_merges' as [variable] , exec_stats('Num_btree_merges') as [value])"
    "UNION ALL (SELECT 'query_selects' as [variable] , exec_stats('Num_query_selects') as [value])"
    "UNION ALL (SELECT 'query_inserts' as [variable] , exec_stats('Num_query_inserts') as [value])"
    "UNION ALL (SELECT 'query_deletes' as [variable] , exec_stats('Num_query_deletes') as [value])"
    "UNION ALL (SELECT 'query_updates' as [variable] , exec_stats('Num_query_updates') as [value])"
    "UNION ALL (SELECT 'query_sscans' as [variable] , exec_stats('Num_query_sscans') as [value])"
    "UNION ALL (SELECT 'query_iscans' as [variable] , exec_stats('Num_query_iscans') as [value])"
    "UNION ALL (SELECT 'query_lscans' as [variable] , exec_stats('Num_query_lscans') as [value])"
    "UNION ALL (SELECT 'query_setscans' as [variable] , exec_stats('Num_query_setscans') as [value])"
    "UNION ALL (SELECT 'query_methscans' as [variable] , exec_stats('Num_query_methscans') as [value])"
    "UNION ALL (SELECT 'query_nljoins' as [variable] , exec_stats('Num_query_nljoins') as [value])"
    "UNION ALL (SELECT 'query_mjoins' as [variable] , exec_stats('Num_query_mjoins') as [value])"
    "UNION ALL (SELECT 'query_objfetches' as [variable] , exec_stats('Num_query_objfetches') as [value])"
    "UNION ALL (SELECT 'query_holdable_cursors' as [variable] , exec_stats('Num_query_holdable_cursors') as [value])"
    "UNION ALL (SELECT 'sort_io_pages' as [variable] , exec_stats('Num_sort_io_pages') as [value])"
    "UNION ALL (SELECT 'sort_data_pages' as [variable] , exec_stats('Num_sort_data_pages') as [value])"
    "UNION ALL (SELECT 'network_requests' as [variable] , exec_stats('Num_network_requests') as [value])"
    "UNION ALL (SELECT 'adaptive_flush_pages' as [variable] , exec_stats('Num_adaptive_flush_pages') as [value])"
    "UNION ALL (SELECT 'adaptive_flush_log_pages' as [variable] , exec_stats('Num_adaptive_flush_log_pages') as [value])"
    "UNION ALL (SELECT 'adaptive_flush_max_pages' as [variable] , exec_stats('Num_adaptive_flush_max_pages') as [value])"
    "UNION ALL (SELECT 'prior_lsa_list_size' as [variable] , exec_stats('Num_prior_lsa_list_size') as [value])"
    "UNION ALL (SELECT 'prior_lsa_list_maxed' as [variable] , exec_stats('Num_prior_lsa_list_maxed') as [value])"
    "UNION ALL (SELECT 'prior_lsa_list_removed' as [variable] , exec_stats('Num_prior_lsa_list_removed') as [value])"
    "UNION ALL (SELECT 'heap_stats_bestspace_entries' as [variable] , exec_stats('Num_heap_stats_bestspace_entries') as [value])"
    "UNION ALL (SELECT 'heap_stats_bestspace_maxed' as [variable] , exec_stats('Num_heap_stats_bestspace_maxed') as [value])";

  /* parser ';' will empty and reset the stack of parser, this make the status machine be right for the next statement,
   * and avoid nested parser statement. */
  parser_parse_string (parser, ";");

  node = parser_parse_string_use_sys_charset (parser, query);
  if (node == NULL)
    {
      return NULL;
    }

  show_node = pt_pop (parser);
  assert (show_node == node[0]);
  parser->flag.dont_collect_exec_stats = 1;

  return node[0];
}

/*
 * pt_make_query_user_groups() - builds the query to return the SET of DB
 *				 groups to which a DB user belongs to.
 *
 *    SELECT SUM(SET{t.g.name})
 *    FROM _db_user U, TABLE(groups) AS t(g)
 *    WHERE U.name=<user_name>
 *
 *
 *   return: newly build node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *   user_name(in): DB user name
 */
static PT_NODE *
pt_make_query_user_groups (PARSER_CONTEXT * parser, const char *user_name)
{
  PT_NODE *query = NULL;
  PT_NODE *sel_item = NULL;
  PT_NODE *from_item = NULL;

  assert (user_name != NULL);

  query = parser_new_node (parser, PT_SELECT);
  if (query == NULL)
    {
      return NULL;
    }

  /* SELECT list : */
  /* SUM(SET{t.g.name}) */
  {
    PT_NODE *group_name_identifier = NULL;
    PT_NODE *set_of_group_name = NULL;

    group_name_identifier = pt_make_dotted_identifier (parser, "t.g.name");
    set_of_group_name = parser_new_node (parser, PT_VALUE);
    if (set_of_group_name == NULL)
      {
	return NULL;
      }
    set_of_group_name->info.value.data_value.set = group_name_identifier;
    set_of_group_name->type_enum = PT_TYPE_SET;

    sel_item = parser_new_node (parser, PT_FUNCTION);
    if (sel_item == NULL)
      {
	return NULL;
      }

    sel_item->info.function.function_type = PT_SUM;
    sel_item->info.function.all_or_distinct = PT_ALL;
    sel_item->info.function.arg_list = parser_append_node (set_of_group_name, sel_item->info.function.arg_list);
  }
  query->info.query.q.select.list = parser_append_node (sel_item, query->info.query.q.select.list);

  /* FROM : */
  /* _db_user U */
  from_item = pt_add_table_name_to_from_list (parser, query, CT_USER_NAME, "U", DB_AUTH_SELECT);


  {
    /* TABLE(groups) AS t(g) */
    PT_NODE *table_col = NULL;
    PT_NODE *alias_table = NULL;
    PT_NODE *alias_col = NULL;

    from_item = pt_add_table_name_to_from_list (parser, query, NULL, NULL, DB_AUTH_SELECT);

    if (from_item == NULL)
      {
	return NULL;
      }
    table_col = pt_name (parser, "groups");
    alias_table = pt_name (parser, "t");
    alias_col = pt_name (parser, "g");
    if (table_col == NULL || alias_table == NULL || alias_col == NULL)
      {
	return NULL;
      }
    table_col->info.name.meta_class = PT_NORMAL;

    from_item->info.spec.derived_table = table_col;
    from_item->info.spec.meta_class = PT_MISC_NONE;
    from_item->info.spec.range_var = alias_table;
    from_item->info.spec.as_attr_list = alias_col;
    from_item->info.spec.derived_table_type = PT_IS_SET_EXPR;
    from_item->info.spec.join_type = PT_JOIN_NONE;
  }
  /* WHERE : */
  {
    /* U.name = <user_name> */
    PT_NODE *where_item = NULL;

    where_item = pt_make_pred_name_string_val (parser, PT_EQ, "U.name", user_name);
    /* WHERE list should be empty */
    assert (query->info.query.q.select.where == NULL);
    query->info.query.q.select.where = parser_append_node (where_item, query->info.query.q.select.where);
  }

  return query;
}

/*
 * pt_make_query_show_grants_curr_usr() - builds the query used for
 *					  SHOW GRANTS for current user
 *
 *   return: newly build node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 */
PT_NODE *
pt_make_query_show_grants_curr_usr (PARSER_CONTEXT * parser)
{
  const char *user_name = NULL;
  PT_NODE *node = NULL;

  user_name = au_get_current_user_name ();
  if (user_name == NULL)
    {
      return NULL;
    }

  node = pt_make_query_show_grants (parser, user_name);

  if (user_name != NULL)
    {
      db_string_free ((char *) user_name);
    }
  return node;
}

static PT_NODE *
pt_set_auth_bypass_mask_for_show (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  DB_AUTH *auth_bypass;

  assert (arg != NULL);

  if (node && node->node_type == PT_SPEC)
    {
      auth_bypass = (DB_AUTH *) arg;
      node->info.spec.auth_bypass_mask = *auth_bypass;
    }

  return node;
}

/*
 * pt_make_query_show_grants() - builds the query used for SHOW GRANTS for a
 *				 given user
 *
 *  Note : The purpose of GROUP BY is to group all the privilege by user,
 *	   table and the presence of 'WITH GRANT OPTION' flag. We output the
 *	   privileges for the user but also for all groups to which the user
 *	   belongs to : these privileges are shown in separate lines. Multiple
 *	   privileges for the same table are displayed on the same line,
 *	   except when 'WITH GRANT OPTION' is present, case when these
 *	   privileges are displayed on another line.
 *
 *   return: newly build node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *   user_name(in): DB user name
 */

PT_NODE *
pt_make_query_show_grants (PARSER_CONTEXT * parser, const char *original_user_name)
{
  PT_NODE **node = NULL;
  PT_NODE *show_node = NULL;
  char user_name[SM_MAX_IDENTIFIER_LENGTH];

  // *INDENT-OFF*
  const static char *query =
        "SELECT "
                "CONCAT ('GRANT ', "
                "GROUP_CONCAT([auth_type] ORDER BY 1 SEPARATOR ', '), "
                "' ON ',"
                "CASE [object_type] WHEN 5 THEN 'PROCEDURE ' WHEN 6 THEN 'PACKAGE ' ELSE '' END, "
                "[unique_name], "
                "' TO ',"
                "[grantee_name],"
                "IF ([is_grantable]=1, ' WITH GRANT OPTION', '')"
                ") AS GRANTS "
        "FROM ("
                "SELECT "
                        "CAST ([a].[grantor].[name] AS VARCHAR(255)) AS [grantor_name], " /* string -> varchar(255) */
                        "CAST ([a].[grantee].[name] AS VARCHAR(255)) AS [grantee_name], " /* string -> varchar(255) */
                        "[a].[object_type] AS [object_type], "
                        "[c].[unique_name] AS [unique_name], "
                        "[a].[auth_type] AS [auth_type], "
                        "[a].[is_grantable] AS [is_grantable] "
                "FROM "
                        "[_db_auth] AS [a], [_db_class] AS [c] "
                "WHERE "
                        "[a].[object_of] = [c].[class_of] "
                        "AND [a].[object_type] = 0 "
                        "AND [c].[is_system_class] = 0 "
                        "AND ( "
                        "[a].[grantee].[name] = '%1$s' "
                        "OR "
                        "SET {[a].[grantee].[name]} SUBSETEQ ("
                                "SELECT "
                                        "SUM (SET {[t].[g].[name]}) "
                                "FROM "
                                        /* AU_USER_CLASS_NAME */
                                        "[_db_user] AS [u], TABLE ([u].[groups]) AS [t] ([g]) "
                                "WHERE "
                                        "[u].[name] = '%1$s'"
                                ") "
                        ") "
        "UNION ALL "
                "SELECT "
                        "CAST ([a].[grantor].[name] AS VARCHAR(255)) AS [grantor_name], " /* string -> varchar(255) */
                        "CAST ([a].[grantee].[name] AS VARCHAR(255)) AS [grantee_name], " /* string -> varchar(255) */
                        "[a].[object_type] AS [object_type], "
                        "[s].[unique_name] AS [unique_name], "
                        "[a].[auth_type] AS [auth_type], "
                        "[a].[is_grantable] AS [is_grantable] "
                "FROM "
                        "[_db_auth] AS [a], [_db_stored_procedure] AS [s] "
                "WHERE "
                        "[a].[object_of] = [s] "
                        "AND [a].[object_type] = 5 "
                        "AND [s].[is_system_generated] = 0 "
                        "AND ( "
                        "[a].[grantee].[name] = '%1$s' "
                        "OR "
                        "SET {[a].[grantee].[name]} SUBSETEQ ("
                                "SELECT "
                                        "SUM (SET {[t].[g].[name]}) "
                                "FROM "
                                        /* AU_USER_CLASS_NAME */
                                        "[_db_user] AS [u], TABLE ([u].[groups]) AS [t] ([g]) "
                                "WHERE "
                                        "[u].[name] = '%1$s'"
                                ") "
                        ") "
        "UNION ALL "
                "SELECT "
                        "CAST ([a].[grantor].[name] AS VARCHAR(255)) AS [grantor_name], " /* string -> varchar(255) */
                        "CAST ([a].[grantee].[name] AS VARCHAR(255)) AS [grantee_name], " /* string -> varchar(255) */
                        "[a].[object_type] AS [object_type], "
                        "[p].[unique_name] AS [unique_name], "
                        "[a].[auth_type] AS [auth_type], "
                        "[a].[is_grantable] AS [is_grantable] "
                "FROM "
                        "[_db_auth] AS [a], [_db_package] AS [p] "
                "WHERE "
                        "[a].[object_of] = [p] "
                        "AND [a].[object_type] = 6 "
                        "AND MOD ([p].[flags], 2) = 0 " /* PKG_FLAGS_SYSTEM_GENERATED */
                        "AND ( "
                        "[a].[grantee].[name] = '%1$s' "
                        "OR "
                        "SET {[a].[grantee].[name]} SUBSETEQ ("
                                "SELECT "
                                        "SUM (SET {[t].[g].[name]}) "
                                "FROM "
                                        /* AU_USER_CLASS_NAME */
                                        "[_db_user] AS [u], TABLE ([u].[groups]) AS [t] ([g]) "
                                "WHERE "
                                        "[u].[name] = '%1$s'"
                                ") "
                        ") "
        "UNION ALL "
                /* unique_name holds the name of the system object, so the outer query prints "ON <name>" */
                "SELECT "
                        "CAST ([a].[grantor].[name] AS VARCHAR(255)) AS [grantor_name], " /* string -> varchar(255) */
                        "CAST ([a].[grantee].[name] AS VARCHAR(255)) AS [grantee_name], " /* string -> varchar(255) */
                        "[a].[object_type] AS [object_type], "
                        /* au_make_system_object_when_clauses () */
                        "CAST (CASE [a].[object_type] %2$s END AS VARCHAR(255)) AS [unique_name], "
                        "[a].[auth_type] AS [auth_type], "
                        "[a].[is_grantable] AS [is_grantable] "
                "FROM "
                        "[_db_auth] AS [a] "
                "WHERE "
                        "[a].[object_of] IS NULL "
                        "AND [a].[object_type] >= 100 "
                        "AND ( "
                        "[a].[grantee].[name] = '%1$s' "
                        "OR "
                        "SET {[a].[grantee].[name]} SUBSETEQ ("
                                "SELECT "
                                        "SUM (SET {[t].[g].[name]}) "
                                "FROM "
                                        /* AU_USER_CLASS_NAME */
                                        "[_db_user] AS [u], TABLE ([u].[groups]) AS [t] ([g]) "
                                "WHERE "
                                        "[u].[name] = '%1$s'"
                                ") "
                        ") "
        ") "
        "GROUP BY "
                "[grantee_name], [object_type], [unique_name], [is_grantable] ASC "
        "ORDER BY 1;";
  // *INDENT-ON*

  const int buffer_size = 8192;	// length of query (2795) + identifier (255) * 8 + WHEN clauses (256) < 8192
  char buffer[buffer_size];
  memset (buffer, 0, buffer_size);
  char system_object_when_clauses[256];

  /* conversion to uppercase can cause <original_user_name> to double size, if internationalization is used : size
   * <user_name> accordingly */
  intl_identifier_upper (original_user_name, user_name);

  int n = au_make_system_object_when_clauses (system_object_when_clauses, sizeof (system_object_when_clauses));
  assert (n > 0);

  snprintf (buffer, buffer_size, query, user_name, system_object_when_clauses);

  /* parser ';' will empty and reset the stack of parser, this make the status machine be right for the next statement,
   * and avoid nested parser statement. */
  parser_parse_string (parser, ";");

  node = parser_parse_string_use_sys_charset (parser, buffer);
  if (node == NULL)
    {
      return NULL;
    }

  parser->flag.dont_collect_exec_stats = 1;

  show_node = pt_pop (parser);
  assert (show_node == node[0]);

  if (show_node)
    {
      DB_AUTH bypass_auth = DB_AUTH_SELECT;
      show_node = parser_walk_tree (parser, show_node, pt_set_auth_bypass_mask_for_show, &bypass_auth, NULL, NULL);

      // for backward compatibiltiy
      char col_alias[SM_MAX_IDENTIFIER_LENGTH] = { 0 };
      const char *const col_header = "Grants for ";

      strcpy (col_alias, col_header);
      strncat (col_alias, user_name, SM_MAX_IDENTIFIER_LENGTH - strlen (col_header) - 1);
      col_alias[SM_MAX_IDENTIFIER_LENGTH - 1] = '\0';

      PT_NODE *concat_node = show_node->info.query.q.select.list;
      concat_node->alias_print = pt_append_string (parser, NULL, col_alias);
    }

  return show_node;
}

/*
 * pt_is_spec_referenced() - check if the current node references the spec id
 *			     passed as parameter
 *   return: the current node
 *   parser(in): Parser context
 *   node(in):
 *   void_arg(in): must contain an address to the id of the spec. If the spec id
 *		   is referenced then reference of this parameter is modified to
 *		   0.
 *   continue_walk(in):
 *
 */
PT_NODE *
pt_is_spec_referenced (PARSER_CONTEXT * parser, PT_NODE * node, void *void_arg, int *continue_walk)
{
  UINTPTR spec_id = *(UINTPTR *) void_arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (node->node_type == PT_NAME && node->info.name.spec_id == spec_id && node->info.name.meta_class != PT_METHOD
      && node->info.name.meta_class != PT_INDEX_NAME)
    {
      *(UINTPTR *) void_arg = 0;
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  if (node->node_type == PT_SPEC)
    {
      /* The only part of a spec node that could contain references to the given spec_id are derived tables,
       * path_entities, path_conjuncts, and on_cond. All the rest of the name nodes for the spec are not references,
       * but range variables, class names, etc. We don't want to mess with these. We'll handle the ones that we want by
       * hand. */
      parser_walk_tree (parser, node->info.spec.derived_table, pt_is_spec_referenced, void_arg, pt_continue_walk, NULL);
      parser_walk_tree (parser, node->info.spec.path_entities, pt_is_spec_referenced, void_arg, pt_continue_walk, NULL);
      parser_walk_tree (parser, node->info.spec.path_conjuncts, pt_is_spec_referenced, void_arg, pt_continue_walk,
			NULL);
      parser_walk_tree (parser, node->info.spec.on_cond, pt_is_spec_referenced, void_arg, pt_continue_walk, NULL);
      /* don't visit any other leaf nodes */
      *continue_walk = PT_LIST_WALK;
      return node;
    }

  /* Data type nodes can not contain any valid references.  They do contain class names and other things we don't want.
   */
  if (node->node_type == PT_DATA_TYPE)
    {
      *continue_walk = PT_LIST_WALK;
    }

  return node;
}

/*
 * pt_create_delete_stmt() - create a new simple delete statement
 *   return: the PT_DELETE node on success or NULL otherwise
 *   parser(in/out): Parser context
 *   spec(in): the spec for which the DELETE statement is created
 *   target_class(in): the PT_NAME node that will appear in the target_classes
 *   list.
 *
 * Note: The 'spec' and 'target_class' parameters are assigned to the new
 *	 statement.
 */
static PT_NODE *
pt_create_delete_stmt (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * target_class)
{
  PT_NODE *delete_stmt = NULL;

  assert (spec != NULL && spec->node_type == PT_SPEC);

  delete_stmt = parser_new_node (parser, PT_DELETE);
  if (delete_stmt == NULL)
    {
      PT_ERRORm (parser, spec, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return NULL;
    }

  delete_stmt->info.delete_.spec = spec;
  delete_stmt->info.delete_.target_classes = target_class;

  return delete_stmt;
}

/*
 * pt_split_delete_stmt() - split DELETE statement into independent DELETE
 *			    statements
 *   return: NO_ERROR or error code;
 *   parser(in/out): Parser context
 *   delete_stmt(in): the source DELETE statement
 *
 * Note: The function checks each spec if it is referenced. If the spec was
 *	 specified in the target_classes list (for deletion) and is not
 *	 referenced then it removes it from the current statement and a new
 *	 DELETE statement is generated only for this spec. The newly generated
 *	 statements are stored in del_stmt_list member of the current
 *	 PT_DELETE_INFO node.
 */
int
pt_split_delete_stmt (PARSER_CONTEXT * parser, PT_NODE * delete_stmt)
{
  PT_NODE *spec = NULL, *prev_spec = NULL, *rem_spec = NULL, *to_delete = NULL;
  PT_NODE *prev_name = NULL, *new_del_stmts = NULL, *last_new_del_stmt = NULL;
  PT_NODE *rem_name = NULL;
  UINTPTR spec_id = 0;

  if (delete_stmt == NULL || delete_stmt->node_type != PT_DELETE)
    {
      PT_INTERNAL_ERROR (parser, "Invalid argument");
      return ER_FAILED;
    }

  /* a re-prepare of the same tree finds it split already */
  if (delete_stmt->info.delete_.del_stmt_list != NULL)
    {
      return NO_ERROR;
    }

  /* if we have hints that refers globally to the join statement then we skip the split */
  if ((delete_stmt->info.delete_.hint & PT_HINT_ORDERED)
      || ((delete_stmt->info.delete_.hint & PT_HINT_USE_NL) && delete_stmt->info.delete_.use_nl_hint == NULL)
      || ((delete_stmt->info.delete_.hint & PT_HINT_USE_IDX) && delete_stmt->info.delete_.use_idx_hint == NULL)
      || ((delete_stmt->info.delete_.hint & PT_HINT_USE_MERGE) && delete_stmt->info.delete_.use_merge_hint == NULL)
      || ((delete_stmt->info.delete_.hint & PT_HINT_NO_USE_HASH) && delete_stmt->info.delete_.no_use_hash_hint == NULL)
      || ((delete_stmt->info.delete_.hint & PT_HINT_USE_HASH) && delete_stmt->info.delete_.use_hash_hint == NULL))
    {
      return NO_ERROR;
    }

  spec = delete_stmt->info.delete_.spec;
  /* if the delete statement has only one spec then we do not split anything */
  if (spec->next == NULL)
    {
      return NO_ERROR;
    }

  /* iterate through specs and put in separate delete statements the specs that aren't referenced */
  while (spec != NULL && delete_stmt->info.delete_.target_classes->next != NULL)
    {
      /* skip the derived tables and tables that will not be deleted */
      if (spec->info.spec.derived_table != NULL || !(spec->info.spec.flag & PT_SPEC_FLAG_DELETE))
	{
	  prev_spec = spec;
	  spec = spec->next;
	  continue;
	}

      spec_id = spec->info.spec.id;
      to_delete = delete_stmt->info.delete_.target_classes;
      /* remove temporarily all target_classes from statement because these references must not be counted, then check
       * if the current spec is referenced */
      delete_stmt->info.delete_.target_classes = NULL;
      parser_walk_tree (parser, delete_stmt, pt_is_spec_referenced, &spec_id, pt_continue_walk, NULL);
      delete_stmt->info.delete_.target_classes = to_delete;

      /* if the spec is not referenced and if it is not the only remaining spec from the original command that will be
       * deleted then remove it */
      if (spec_id)
	{
	  /* move the iterator (spec) to the next spec and remove the current spec from the original list of specs */
	  rem_spec = spec;
	  spec = spec->next;
	  rem_spec->next = NULL;
	  if (prev_spec != NULL)
	    {
	      prev_spec->next = spec;
	    }
	  else
	    {
	      delete_stmt->info.delete_.spec = spec;
	    }

	  /* remove PT_NAMEs from target_classes list */
	  rem_name = prev_name = NULL;
	  while (to_delete != NULL)
	    {
	      /* if the target class name references the removed spec then remove it from target_classes list */
	      if (to_delete->info.name.spec_id == spec_id)
		{
		  /* free the previous removed PT_NAME */
		  if (rem_name != NULL)
		    {
		      parser_free_tree (parser, rem_name);
		    }
		  /* remove the current PT_NAME from target_classes and keep it for a new DELETE statement */
		  rem_name = to_delete;
		  to_delete = to_delete->next;
		  rem_name->next = NULL;
		  if (prev_name != NULL)
		    {
		      prev_name->next = to_delete;
		    }
		  else
		    {
		      delete_stmt->info.delete_.target_classes = to_delete;
		    }
		}
	      else
		{
		  prev_name = to_delete;
		  to_delete = to_delete->next;
		}
	    }

	  /* because the spec is referenced in the target_classes list, we need to generate a new DELETE statement */
	  if (new_del_stmts == NULL)
	    {
	      last_new_del_stmt = new_del_stmts = pt_create_delete_stmt (parser, rem_spec, rem_name);
	    }
	  else
	    {
	      last_new_del_stmt->next = pt_create_delete_stmt (parser, rem_spec, rem_name);
	      last_new_del_stmt = last_new_del_stmt->next;
	    }

	  if (last_new_del_stmt == NULL)
	    {
	      goto exit_on_error;
	    }

	  /* handle hints */
	  if (last_new_del_stmt != NULL)
	    {
	      last_new_del_stmt->info.delete_.hint = delete_stmt->info.delete_.hint;
	      /* the table lists stay behind: an index skip scan hint that names tables must not reach the others */
	      if (delete_stmt->info.delete_.index_ss_hint != NULL)
		{
		  last_new_del_stmt->info.delete_.hint &= ~PT_HINT_INDEX_SS;
		}
	      if (delete_stmt->info.delete_.index_ss_asc_hint != NULL)
		{
		  last_new_del_stmt->info.delete_.hint &= ~PT_HINT_INDEX_SS_ASC;
		}
	      if (delete_stmt->info.delete_.index_ss_desc_hint != NULL)
		{
		  last_new_del_stmt->info.delete_.hint &= ~PT_HINT_INDEX_SS_DESC;
		}
	      last_new_del_stmt->flag.recompile = delete_stmt->flag.recompile;
	      if ((last_new_del_stmt->info.delete_.hint & PT_HINT_LK_TIMEOUT)
		  && delete_stmt->info.delete_.waitsecs_hint != NULL)
		{
		  last_new_del_stmt->info.delete_.waitsecs_hint =
		    parser_copy_tree (parser, delete_stmt->info.delete_.waitsecs_hint);
		  if (last_new_del_stmt->info.delete_.waitsecs_hint == NULL)
		    {
		      goto exit_on_error;
		    }
		}
	    }
	}
      else
	{
	  prev_spec = spec;
	  spec = spec->next;
	}
    }

  delete_stmt->info.delete_.del_stmt_list = new_del_stmts;

  return NO_ERROR;

exit_on_error:
  if (new_del_stmts != NULL)
    {
      parser_free_tree (parser, new_del_stmts);
    }

  if (!pt_has_error (parser))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
    }

  return ER_GENERIC_ERROR;
}

/*
 * pt_make_query_describe_w_identifier() - builds the query used for DESCRIBE
 *					   with a column name
 *
 *    DESCRIBE <table_name> <column_name>
 *
 *   return: newly build node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *   original_cls_id(in): node identifier for table (PT_NAME)
 *   att_id(in): node identifier for attribute (PT_NAME)
 */
PT_NODE *
pt_make_query_describe_w_identifier (PARSER_CONTEXT * parser, PT_NODE * original_cls_id, PT_NODE * att_id)
{
  PT_NODE *node = NULL;
  PT_NODE *where_node = NULL;

  assert (original_cls_id != NULL);
  assert (original_cls_id->node_type == PT_NAME);
  assert (att_id != NULL);

  if (att_id != NULL)
    {
      assert (att_id->node_type == PT_NAME);
      if (att_id->node_type == PT_NAME)
	{
	  char lower_att_name[DB_MAX_IDENTIFIER_LENGTH];
	  /* build WHERE */
	  intl_identifier_lower (att_id->info.name.original, lower_att_name);
	  where_node = pt_make_pred_name_string_val (parser, PT_EQ, "Field", lower_att_name);
	}
    }

  node = pt_make_query_show_columns (parser, original_cls_id, (where_node == NULL) ? 0 : 2, where_node, 0);

  return node;
}

/*
 * pt_make_query_show_index() - builds the query used for
 *				SHOW INDEX IN <table>
 *
 *   return: newly built node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *   original_cls_id(in): node (PT_NAME) containing name of class
 *
 *   SELECT  "" AS Table,
 *	     0 AS Non_unique,
 *	     "" AS Key_name,
 *	     0 AS Seq_in_index,
 *	     "" AS Column_name,
 *	     "" AS Collation,
 *	     0 AS Cardinality,
 *	     0 AS Sub_part,
 *	     NULL AS Packed,
 *	     "" AS [Null],
 *	     'BTREE' AS Index_type
 *	     "" AS Func,
 *           "" AS Comment,
 *           "" AS Visible
 *    FROM <table> ORDER BY 3, 5;
 *
 *  Note: At execution, all empty fields will be replaced by values
 *	  that will be read from class schema
 */
PT_NODE *
pt_make_query_show_index (PARSER_CONTEXT * parser, PT_NODE * original_cls_id)
{
  PT_NODE *from_item = NULL;
  PT_NODE *order_by_item = NULL;
  PT_NODE *query = NULL;
  char lower_table_name[DB_MAX_IDENTIFIER_LENGTH];
  PT_NODE *value = NULL, *value_list = NULL;
  DB_VALUE db_valuep[14];
  const char *aliases[] = {
    "Table", "Non_unique", "Key_name", "Seq_in_index", "Column_name",
    "Collation", "Cardinality", "Sub_part", "Packed", "Null", "Index_type",
    "Func", "Comment", "Visible"
  };
  unsigned int i = 0;

  assert (original_cls_id != NULL);
  assert (original_cls_id->node_type == PT_NAME);

  /* store user-specified-name in info.name.original. */
  parser_walk_tree (parser, original_cls_id, NULL, NULL, pt_set_user_specified_name, NULL);
  if (pt_has_error (parser))
    {
      return NULL;
    }

  query = parser_new_node (parser, PT_SELECT);
  if (query == NULL)
    {
      return NULL;
    }

  PT_SELECT_INFO_SET_FLAG (query, PT_SELECT_INFO_IDX_SCHEMA);
  PT_SELECT_INFO_SET_FLAG (query, PT_SELECT_INFO_READ_ONLY);

  intl_identifier_lower (original_cls_id->info.name.original, lower_table_name);

  db_value_domain_default (db_valuep + 0, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			   LANG_SYS_COLLATION, NULL);
  db_make_int (db_valuep + 1, 0);
  db_value_domain_default (db_valuep + 2, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			   LANG_SYS_COLLATION, NULL);
  db_make_int (db_valuep + 3, 0);
  db_value_domain_default (db_valuep + 4, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			   LANG_SYS_COLLATION, NULL);
  db_value_domain_default (db_valuep + 5, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			   LANG_SYS_COLLATION, NULL);
  db_make_int (db_valuep + 6, 0);
  db_make_int (db_valuep + 7, 0);
  db_make_null (db_valuep + 8);
  db_value_domain_default (db_valuep + 9, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			   LANG_SYS_COLLATION, NULL);
  db_value_domain_default (db_valuep + 10, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			   LANG_SYS_COLLATION, NULL);
  db_value_domain_default (db_valuep + 11, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			   LANG_SYS_COLLATION, NULL);
  db_make_varchar (db_valuep + 12, DB_DEFAULT_PRECISION, "", 0, LANG_SYS_CODESET, LANG_SYS_COLLATION);
  db_value_domain_default (db_valuep + 13, DB_TYPE_VARCHAR, DB_DEFAULT_PRECISION, 0, LANG_SYS_CODESET,
			   LANG_SYS_COLLATION, NULL);

  for (i = 0; i < sizeof (db_valuep) / sizeof (db_valuep[0]); i++)
    {
      value = pt_dbval_to_value (parser, db_valuep + i);
      if (value == NULL)
	{
	  goto error;
	}
      value->alias_print = pt_append_string (parser, NULL, aliases[i]);
      value_list = parser_append_node (value, value_list);
    }

  query->info.query.q.select.list = value_list;
  value_list = NULL;

  from_item = pt_add_table_name_to_from_list (parser, query, lower_table_name, NULL, DB_AUTH_NONE);
  if (from_item == NULL)
    {
      goto error;
    }

  /* By Key_name */
  order_by_item = pt_make_sort_spec_with_number (parser, 3, PT_ASC);
  if (order_by_item == NULL)
    {
      goto error;
    }
  query->info.query.order_by = parser_append_node (order_by_item, query->info.query.order_by);

  /* By Seq_in_index */
  order_by_item = pt_make_sort_spec_with_number (parser, 4, PT_ASC);
  if (order_by_item == NULL)
    {
      goto error;
    }
  query->info.query.order_by = parser_append_node (order_by_item, query->info.query.order_by);

  return query;

error:
  if (query)
    {
      parser_free_tree (parser, query);
    }

  if (value_list)
    {
      parser_free_tree (parser, value_list);
    }

  return NULL;
}

/*
 * pt_convert_to_logical_expr () -  if necessary, creates a logically correct
 *				    expression from the given node
 *
 *   return: - the same node if conversion was not necessary, OR
 *           - a new PT_EXPR: (node <> 0), OR
 *	     - NULL on failures
 *   parser (in): Parser context
 *   node (in): the node to be checked and wrapped
 *   use_parens (in): set to true if parantheses are needed around the original node
 *
 *   Note: we see if the given node is of type PT_TYPE_LOGICAL, and if not,
 *         we create an expression of the form "(node <> 0)" - with parens
 */
PT_NODE *
pt_convert_to_logical_expr (PARSER_CONTEXT * parser, PT_NODE * node, bool use_parens_inside, bool use_parens_outside)
{
  PT_NODE *expr = NULL;
  PT_NODE *zero = NULL;

  (void) use_parens_inside;
  (void) use_parens_outside;

  /* If there's nothing to be done, go away */
  if (node == NULL || node->type_enum == PT_TYPE_LOGICAL)
    {
      return node;
    }

  /* allocate a new node for the zero value */
  zero = parser_new_node (parser, PT_VALUE);
  if (NULL == zero)
    {
      return NULL;
    }

  zero->info.value.data_value.i = 0;
  zero->type_enum = PT_TYPE_INTEGER;

  /* make a new expression comparing the node to zero */
  expr = parser_make_expression (parser, PT_NE, node, zero, NULL);
  if (expr != NULL)
    {
      expr->type_enum = PT_TYPE_LOGICAL;
    }

  return expr;
}

/*
 * pt_is_operator_arith() - returns TRUE if the operator has an arithmetic
 *			      return type (i.e. +, -, *, /) and FALSE
 *			      otherwise.
 *
 *   return: boolean
 *   op(in): the operator
 */
bool
pt_is_operator_arith (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_PLUS:
    case PT_MINUS:
    case PT_TIMES:
    case PT_DIVIDE:
    case PT_UNARY_MINUS:
    case PT_MOD:
      return true;
    default:
      return false;
    }
}

/*
 * pt_is_operator_logical() - returns TRUE if the operator has a logical
 *			      return type (i.e. <, >, AND etc.) and FALSE
 *			      otherwise.
 *
 *   return: boolean
 *   op(in): the operator
 */
bool
pt_is_operator_logical (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_OR:
    case PT_XOR:
    case PT_AND:
    case PT_IS_NOT:
    case PT_IS:
    case PT_NOT:
    case PT_EXISTS:
    case PT_LIKE_ESCAPE:
    case PT_LIKE:
    case PT_NOT_LIKE:
    case PT_RLIKE:
    case PT_NOT_RLIKE:
    case PT_RLIKE_BINARY:
    case PT_NOT_RLIKE_BINARY:
    case PT_EQ:
    case PT_EQ_ALL:
    case PT_EQ_SOME:
    case PT_NE:
    case PT_NE_ALL:
    case PT_NE_SOME:
    case PT_GT:
    case PT_GT_ALL:
    case PT_GT_SOME:
    case PT_GE:
    case PT_GE_ALL:
    case PT_GE_SOME:
    case PT_LT:
    case PT_LT_ALL:
    case PT_LT_SOME:
    case PT_LE:
    case PT_LE_ALL:
    case PT_LE_SOME:
    case PT_NULLSAFE_EQ:
    case PT_IS_NOT_NULL:
    case PT_IS_NULL:
    case PT_NOT_BETWEEN:
    case PT_BETWEEN:
    case PT_IS_IN:
    case PT_IS_NOT_IN:
    case PT_BETWEEN_GE_LE:
    case PT_BETWEEN_GT_LE:
    case PT_BETWEEN_GE_LT:
    case PT_BETWEEN_GT_LT:
    case PT_BETWEEN_EQ_NA:
    case PT_BETWEEN_GE_INF:
    case PT_BETWEEN_GT_INF:
    case PT_BETWEEN_INF_LE:
    case PT_BETWEEN_INF_LT:
    case PT_SETEQ:
    case PT_SETNEQ:
    case PT_SUBSET:
    case PT_SUBSETEQ:
    case PT_SUPERSETEQ:
    case PT_SUPERSET:
    case PT_RANGE:
      return true;
    default:
      return false;
    }
}

/*
 * pt_list_has_logical_nodes () - returns TRUE if the node list contains
 *                                top level PT_TYPE_LOGICAL nodes.
 *
 *   return: boolean
 *   list(in): the node list
 *
 *   Note: this function is important because there are cases (such as arg lists)
 *         when we want to forbid logical expressions, because of ambiguity over
 *         the ->next node: is it in a list context, or a CNF context?
 */
bool
pt_list_has_logical_nodes (PT_NODE * list)
{
  for (; list; list = list->next)
    {
      if (list->type_enum == PT_TYPE_LOGICAL)
	{
	  return true;
	}
    }
  return false;
}

/*
 * pt_sort_spec_cover_groupby () -
 *   return: true if group list is covered by sort list
 *   sort_list(in):
 *   group_list(in):
 */
bool
pt_sort_spec_cover_groupby (PARSER_CONTEXT * parser, PT_NODE * sort_list, PT_NODE * group_list, PT_NODE * tree)
{
  PT_NODE *s1, *s2, *save_node, *col;
  QFILE_TUPLE_VALUE_POSITION pos_descr;
  int i;

  if (group_list == NULL)
    {
      return false;
    }

  s1 = sort_list;
  s2 = group_list;

  while (s1 && s2)
    {
      pt_to_pos_descr (parser, &pos_descr, s2->info.sort_spec.expr, tree, NULL, false);
      if (pos_descr.pos_no > 0)
	{
	  col = tree->info.query.q.select.list;
	  for (i = 1; i < pos_descr.pos_no && col; i++)
	    {
	      col = col->next;
	    }
	  if (col != NULL)
	    {
	      col = pt_get_end_path_node (col);

	      if (col->node_type == PT_NAME && PT_NAME_INFO_IS_FLAGED (col, PT_NAME_INFO_CONSTANT))
		{
		  s2 = s2->next;
		  continue;	/* skip out constant order */
		}
	    }
	}

      save_node = s1->info.sort_spec.expr;
      CAST_POINTER_TO_NODE (s1->info.sort_spec.expr);

      if (!pt_name_equal (parser, s1->info.sort_spec.expr, s2->info.sort_spec.expr)
	  || (s1->info.sort_spec.asc_or_desc != s2->info.sort_spec.asc_or_desc)
	  || (s1->info.sort_spec.nulls_first_or_last != s2->info.sort_spec.nulls_first_or_last))
	{
	  s1->info.sort_spec.expr = save_node;
	  return false;
	}

      s1->info.sort_spec.expr = save_node;

      s1 = s1->next;
      s2 = s2->next;
    }

  return (s2 == NULL) ? true : false;
}

/*
 * pt_rewrite_derived_for_upd_del () - adds ROWOID to select list of
 *                                     query so it can be later pulled
 *                                     when building the SELECT
 *                                     statement for UPDATEs and DELETEs
 *   returns: rewritten subquery or NULL on error
 *   parser(in): parser context
 *   spec(in): spec whose derived table will be rewritten
 *
 * NOTE: query must be a SELECT statement
 */
static PT_NODE *
pt_rewrite_derived_for_upd_del (PARSER_CONTEXT * parser, PT_NODE * spec, PT_SPEC_FLAG what_for, bool add_as_attr)
{
  PT_NODE *derived_table = NULL, *as_attr = NULL, *col = NULL, *upd_del_spec = NULL, *spec_list = NULL;
  PT_NODE *save_spec = NULL, *save_next = NULL, *flat_copy = NULL;
  const char *spec_name = NULL;
  int upd_del_count = 0;

  derived_table = spec->info.spec.derived_table;
  spec_list = derived_table->info.query.q.select.from;
  if ((what_for == PT_SPEC_FLAG_DELETE) && (spec_list == NULL || spec_list->next != NULL))
    {
      PT_INTERNAL_ERROR (parser, "only one spec expected for delete");
      return NULL;
    }

  while (spec_list != NULL)
    {
      if (spec_list->info.spec.flag & what_for)
	{
	  if (upd_del_count == 0)
	    {
	      upd_del_spec = spec_list;
	    }
	  upd_del_count++;
	}

      spec_list = spec_list->next;
    }

  if (upd_del_spec == NULL)
    {
      /* no specs; error */
      PT_INTERNAL_ERROR (parser, "no target spec for update/delete");
      return NULL;
    }

  if (upd_del_count > 1)
    {
      PT_ERRORm (parser, spec_list, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ONLY_ONE_UPDATE_SPEC_ALLOWED);
      return NULL;
    }

  /* dual update/delete checks have been made - check if oids were already added */
  if (spec->info.spec.flag & PT_SPEC_FLAG_CONTAINS_OID)
    {
      return spec;
    }

  /* retrieve spec's name, which will be appended to OID attribute names */
  if (spec->info.spec.range_var && spec->info.spec.range_var->node_type == PT_NAME)
    {
      spec_name = spec->info.spec.range_var->info.name.original;
    }

  /* add rowoid to select list of derived table and as_attr_list of spec; it will be pulled later on when building the
   * select statement for OID retrieval */
  save_spec = derived_table->info.query.q.select.from;
  derived_table->info.query.q.select.from = upd_del_spec;
  save_next = upd_del_spec->next;
  assert (upd_del_spec != NULL);
  upd_del_spec->next = NULL;

  derived_table = pt_add_row_oid_name (parser, derived_table);

  derived_table->info.query.q.select.from = save_spec;
  upd_del_spec->next = save_next;

  col = derived_table->info.query.q.select.list;
  if (col->data_type && col->data_type->info.data_type.virt_object)
    {
      /* no longer comes from a vobj */
      col->data_type->info.data_type.virt_object = NULL;
      col->data_type->info.data_type.virt_type_enum = PT_TYPE_NONE;
    }

  if (add_as_attr)
    {
      /* add reference for column in select list */
      as_attr = pt_name (parser, "rowoid_");
      as_attr->info.name.original =
	(const char *) pt_append_string (parser, (char *) as_attr->info.name.original, spec_name);
      as_attr->info.name.spec_id = spec->info.spec.id;
      as_attr->info.name.meta_class = PT_OID_ATTR;
      as_attr->type_enum = col->type_enum;
      as_attr->data_type = parser_copy_tree (parser, col->data_type);

      as_attr->next = spec->info.spec.as_attr_list;
      spec->info.spec.as_attr_list = as_attr;
    }

  /* copy flat_entity_list of derived table's spec to parent spec so it will be correctly handled further on */
  flat_copy = parser_copy_tree_list (parser, upd_del_spec->info.spec.flat_entity_list);
  spec->info.spec.flat_entity_list = parser_append_node (flat_copy, spec->info.spec.flat_entity_list);

  while (flat_copy)
    {
      if (flat_copy->node_type == PT_NAME)
	{
	  flat_copy->info.name.spec_id = spec->info.spec.id;
	}
      flat_copy = flat_copy->next;
    }

  /* all ok */
  return spec;
}

/*
 * pt_process_spec_for_delete () - recurses trough specs, sets DELETE flag
 *                                 and adds OIDs where necessary
 *    returns: same spec or NULL on error
 *    parser(in): parser context
 *    spec(in): spec
 */
static PT_NODE *
pt_process_spec_for_delete (PARSER_CONTEXT * parser, PT_NODE * spec)
{
  PT_NODE *derived_table, *from, *ret;

  if (parser == NULL || spec == NULL || spec->node_type != PT_SPEC)
    {
      /* should not get here */
      assert (false);
      return NULL;
    }

  /* mark spec */
  spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_DELETE);

  /* fetch derived table of spec */
  derived_table = spec->info.spec.derived_table;
  if (derived_table == NULL)
    {
      /* no derived table means nothing to do further */
      return spec;
    }

  /* derived table - walk it's spec */
  if (derived_table->node_type != PT_SELECT)
    {
      PT_INTERNAL_ERROR (parser, "invalid derived spec");
      return NULL;
    }

  from = derived_table->info.query.q.select.from;
  if (pt_process_spec_for_delete (parser, from) == NULL)
    {
      /* error must have been set */
      return NULL;
    }

  /* add oids */
  ret = pt_rewrite_derived_for_upd_del (parser, spec, PT_SPEC_FLAG_DELETE, true);
  spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_CONTAINS_OID);

  return ret;
}

/*
 * pt_process_spec_for_update () - recurses trough specs, sets UPDATE flag,
 *                                 adds OIDs where necessary and resolves name
 *    returns: resolved name or NULL on error
 *    parser(in): parser context
 *    spec(in): spec
 *    name(in): lhs assignment node
 */
static PT_NODE *
pt_process_spec_for_update (PARSER_CONTEXT * parser, PT_NODE * spec, PT_NODE * name)
{
  PT_NODE *as_attr_list = NULL, *attr_list = NULL;
  PT_NODE *dt_arg1, *dt_arg2, *derived_table;
  PT_NODE *spec_list, *subspec;
  PT_NODE *temp_name, *save_dt;
  int attr_idx, i;

  if (parser == NULL || spec == NULL || name == NULL || spec->node_type != PT_SPEC || name->node_type != PT_NAME)
    {
      /* should not get here */
      assert (false);
      return NULL;
    }

  /* mark spec */
  spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_UPDATE);

  /* fetch derived table of spec */
  dt_arg1 = save_dt = spec->info.spec.derived_table;
  if (dt_arg1 == NULL)
    {
      /* no derived table means nothing to do further */
      return name;
    }

  /* check derived table */
  if (!(spec->info.spec.flag & PT_SPEC_FLAG_FROM_VCLASS))
    {
      PT_INTERNAL_ERROR (parser, "derived table not allowed");
      return NULL;
    }

  if (dt_arg1->node_type == PT_UNION)
    {
      /* union derived table (e.g. UPDATE (view1, view2) SET ...) */
      dt_arg2 = dt_arg1->info.query.q.union_.arg2;
      dt_arg1 = dt_arg1->info.query.q.union_.arg1;
    }
  else
    {
      /* simple derived table */
      dt_arg2 = NULL;
    }

  if (dt_arg1->node_type != PT_SELECT || (dt_arg2 != NULL && dt_arg2->node_type != PT_SELECT))
    {
      PT_INTERNAL_ERROR (parser, "invalid derived spec");
      return NULL;
    }

  /* find name in as_attr_list */
  attr_idx = 0;
  as_attr_list = spec->info.spec.as_attr_list;
  while (as_attr_list != NULL)
    {
      if (pt_name_equal (parser, name, as_attr_list))
	{
	  break;
	}
      as_attr_list = as_attr_list->next;
      attr_idx++;
    }

  if (as_attr_list == NULL)
    {
      PT_INTERNAL_ERROR (parser, "name not found in as_attr_list");
      return NULL;
    }

  derived_table = dt_arg1;
  while (derived_table != NULL)
    {
      /* resolve name to real name in select list */
      attr_list = derived_table->info.query.q.select.list;
      for (i = 0; i < attr_idx && attr_list != NULL; i++)
	{
	  attr_list = attr_list->next;
	}
      if (attr_list == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "name not found in list");
	  return NULL;
	}

      /* we have a derived table we know came from a view; resolve name further down */
      spec_list = derived_table->info.query.q.select.from;
      subspec = pt_find_spec (parser, spec_list, attr_list);
      if (subspec == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "spec not found for name");
	  return NULL;
	}

      /* don't allow other subspecs to be updated; this error will be hit when two passes of the function, called for
       * different assignments, will try to flag two different specs */
      while (spec_list != NULL)
	{
	  if ((spec_list != subspec) && (spec_list->info.spec.flag & PT_SPEC_FLAG_UPDATE))
	    {
	      PT_ERRORm (parser, spec_list, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ONLY_ONE_UPDATE_SPEC_ALLOWED);
	      return NULL;
	    }

	  spec_list = spec_list->next;
	}

      /* recurse */
      temp_name = pt_process_spec_for_update (parser, subspec, attr_list);
      if (temp_name == NULL)
	{
	  /* error should have been set lower down */
	  return NULL;
	}
      if (derived_table == dt_arg1)
	{
	  /* skip second resolved name */
	  name = temp_name;
	}

      /* we now have the derived table subtree populated with oids; we can add oids to this derived table's select list
       * as well */
      spec->info.spec.derived_table = derived_table;
      spec = pt_rewrite_derived_for_upd_del (parser, spec, PT_SPEC_FLAG_UPDATE, (derived_table == dt_arg1));
      spec->info.spec.derived_table = save_dt;

      if (spec == NULL)
	{
	  /* error should have been set lower down */
	  return NULL;
	}

      /* next derived table of union */
      derived_table = (derived_table == dt_arg1 ? dt_arg2 : NULL);
    }

  /* spec has OIDs added */
  spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_CONTAINS_OID);

  /* all ok */
  return name;
}

/*
 * pt_mark_spec_list_for_delete () - mark delete targets
 *   return:  none
 *   parser(in): the parser context
 *   delete_statement(in): a delete statement
 */
void
pt_mark_spec_list_for_delete (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  PT_NODE *node = NULL, *from;

  if (statement->node_type == PT_DELETE)
    {
      node = statement->info.delete_.target_classes;
    }
  else if (statement->node_type == PT_MERGE)
    {
      node = statement->info.merge.into;
    }

  while (node != NULL)
    {
      if (statement->node_type == PT_DELETE)
	{
	  from = pt_find_spec_in_statement (parser, statement, node);
	  if (from == NULL)
	    {
	      PT_INTERNAL_ERROR (parser, "invalid spec id");
	      return;
	    }
	}
      else
	{
	  from = node;
	}

      from = pt_process_spec_for_delete (parser, from);
      if (from == NULL)
	{
	  /* error must have been set */
	  return;
	}

      node = node->next;
    }
}

/*
 * pt_mark_spec_list_for_update () - mark update targets
 *   return:  none
 *   parser(in): the parser context
 *   statement(in): an update/merge statement
 */
void
pt_mark_spec_list_for_update (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  PT_NODE *lhs, *node_tmp, *node, *resolved;
  PT_NODE *assignments = NULL, *spec_list = NULL;

  if (statement->node_type == PT_UPDATE)
    {
      assignments = statement->info.update.assignment;
      spec_list = statement->info.update.spec;
    }
  else if (statement->node_type == PT_MERGE)
    {
      assignments = statement->info.merge.update.assignment;
      spec_list = statement->info.merge.into;
    }

  /* set flags for updatable specs */
  node = assignments;
  while (node != NULL)
    {
      lhs = node->info.expr.arg1;

      while (lhs != NULL && lhs->node_type != PT_NAME)
	{
	  if (lhs->node_type == PT_EXPR)
	    {
	      /* path expression */
	      lhs = lhs->info.expr.arg1;
	    }
	  else if (lhs->node_type == PT_DOT_)
	    {
	      /* dot expression */
	      lhs = lhs->info.dot.arg2;
	    }
	  else
	    {
	      lhs = NULL;
	    }
	}

      if (lhs == NULL)
	{
	  /* should not get here */
	  PT_INTERNAL_ERROR (parser, "malformed assignment");
	  return;
	}

      while (lhs != NULL)
	{
	  /* resolve to spec */
	  node_tmp = pt_find_spec_in_statement (parser, statement, lhs);
	  if (node_tmp == NULL)
	    {
	      PT_INTERNAL_ERROR (parser, "invalid spec id");
	      return;
	    }

	  /* resolve name and add rowoid attributes where needed */
	  resolved = pt_process_spec_for_update (parser, node_tmp, lhs);
	  if (resolved == NULL || resolved->node_type != PT_NAME)
	    {
	      /* error should have been set */
	      break;
	    }

	  /* flat_entity_list will be propagated trough derived tables of updatable views, so the assignment name
	   * should be able to be resolved to them */
	  lhs->info.name.original = resolved->info.name.original;

	  /* advance to next name in set (if exists) */
	  lhs = lhs->next;
	}

      /* next assignment */
      node = node->next;
    }
}

/*
 * pt_check_grammar_charset_collation () - validates a pair of charset and
 *	  collation nodes and return the associated identifiers
 *   return:  error status
 *   parser(in): the parser context
 *   charset_node(in): node containing charset string (PT_VALUE)
 *   coll_node(in): node containing collation string (PT_VALUE)
 *   charset(in): validated value for charset (INTL_CHARSET)
 *   coll_id(in): validated value for collation
 */
int
pt_check_grammar_charset_collation (PARSER_CONTEXT * parser, PT_NODE * charset_node, PT_NODE * coll_node, int *charset,
				    int *coll_id)
{
  bool has_user_charset = false;

  assert (charset != NULL);
  assert (coll_id != NULL);

  *charset = LANG_SYS_CODESET;
  *coll_id = LANG_SYS_COLLATION;

  if (charset_node != NULL)
    {
      const char *cs_name;
      assert (charset_node->node_type == PT_VALUE);

      assert (charset_node->info.value.data_value.str != NULL);

      cs_name = (char *) charset_node->info.value.data_value.str->bytes;

      *charset = lang_charset_cubrid_name_to_id (cs_name);
      if (*charset == INTL_CODESET_NONE)
	{
	  PT_ERRORm (parser, charset_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INVALID_CHARSET);

	  return ER_GENERIC_ERROR;
	}

      has_user_charset = true;
    }

  if (coll_node != NULL)
    {
      LANG_COLLATION *lang_coll;

      assert (coll_node->node_type == PT_VALUE);

      assert (coll_node->info.value.data_value.str != NULL);
      lang_coll = lang_get_collation_by_name ((const char *) coll_node->info.value.data_value.str->bytes);

      if (lang_coll != NULL)
	{
	  int coll_charset;

	  *coll_id = lang_coll->coll.coll_id;
	  coll_charset = (int) lang_coll->codeset;

	  if (has_user_charset && coll_charset != *charset)
	    {
	      /* error incompatible charset and collation */
	      PT_ERRORm (parser, coll_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_INCOMPATIBLE_CS_COLL);
	      return ER_GENERIC_ERROR;
	    }

	  /* default charset for this collation */
	  *charset = coll_charset;
	}
      else
	{
	  PT_ERRORmf (parser, coll_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UNKNOWN_COLL,
		      coll_node->info.value.data_value.str->bytes);
	  return ER_GENERIC_ERROR;
	}
    }
  else
    {
      assert (coll_node == NULL);
      /* set a default collation for a charset */

      switch (*charset)
	{
	case INTL_CODESET_ISO88591:
	  *coll_id = LANG_COLL_ISO_BINARY;
	  break;
	case INTL_CODESET_KSC5601_EUC:
	  *coll_id = LANG_COLL_EUCKR_BINARY;
	  break;
	case INTL_CODESET_UTF8:
	  *coll_id = LANG_COLL_UTF8_BINARY;
	  break;
	default:
	  assert (*charset == INTL_CODESET_BINARY);
	  *coll_id = LANG_COLL_BINARY;
	  return NO_ERROR;
	}
    }

  return NO_ERROR;
}

/*
 * pt_make_query_show_collation() - builds the query for SHOW COLLATION
 *
 * SELECT * FROM
 *    (SELECT coll_name AS [Collation],
 *	      IF (charset_id = 3, 'iso88591',
 *		  IF (charset_id = 5, 'utf8',
 *		      IF (charset_id = 2, 'binary',
 *			  IF (charset_id = 4, 'euckr', 'other')))) AS Charset,
 *	      coll_id AS Id,
 *	      IF (built_in = 0, 'No', 'Yes') AS Built_in,
 *	      IF (expansions = 0, 'No', 'Yes') AS Expansions,
 *	      IF (uca_strength = 1,'Primary',
 *		  IF (uca_strength = 2,'Secondary',
 *		      IF (uca_strength = 3, 'Tertiary',
 *			  IF (uca_strength = 4,'Quaternary',
 *			      IF (uca_strength = 5, 'Identity',
 *				  'Not applicable'))))) AS Strength
 *	    FROM _db_collation) show_colllation
 *    ORDER BY 1;
 *
 *   return: newly built node (PT_NODE), NULL if construnction fails
 *   parser(in): Parser context
 *   like_where_syntax(in): indicator of presence for LIKE or WHERE clauses in
 *			   SHOW statement. Values : 0 = none of LIKE or WHERE,
 *			   1 = contains LIKE, 2 = contains WHERE
 *   like_or_where_expr(in): node expression supplied as condition (in WHERE)
 *			     or RHS for LIKE
 *
 * Note : Order is defined by: coll_name
 */
PT_NODE *
pt_make_query_show_collation (PARSER_CONTEXT * parser, int like_where_syntax, PT_NODE * like_or_where_expr)
{
  PT_NODE *sub_query = NULL;
  PT_NODE *node = NULL;
  PT_NODE *from_item = NULL;

  sub_query = parser_new_node (parser, PT_SELECT);
  if (sub_query == NULL)
    {
      return NULL;
    }

  /* ------ SELECT list ------- */
  pt_add_name_col_to_sel_list (parser, sub_query, "coll_name", "Collation");

  /* Charset */
  {
    PT_NODE *if_node1 = NULL;
    PT_NODE *if_node2 = NULL;
    PT_NODE *if_node3 = NULL;
    PT_NODE *if_node4 = NULL;

    {
      /* IF (charset_id = 4, 'euckr', 'other') */
      PT_NODE *pred = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "charset_id", 4);	// INTL_CODESET_KSC5601_EUC
      if_node4 = pt_make_if_with_strings (parser, pred, "euckr", "other", NULL);
    }

    {
      /* IF (charset_id = 2, 'binary', IF_NODE_ 4) */
      PT_NODE *pred = NULL;
      PT_NODE *string_node = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "charset_id", 2);	// INTL_CODESET_RAW_BYTES
      string_node = pt_make_string_value (parser, "binary");

      if_node3 = pt_make_if_with_expressions (parser, pred, string_node, if_node4, NULL);
    }

    {
      /* IF (charset_id = 5, 'utf8', IF_NODE_ 3) */
      PT_NODE *pred = NULL;
      PT_NODE *string_node = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "charset_id", 5);	// INTL_CODESET_UTF8
      string_node = pt_make_string_value (parser, "utf8");

      if_node2 = pt_make_if_with_expressions (parser, pred, string_node, if_node3, NULL);
    }

    {
      /* IF (charset_id = 3, 'iso88591', IF_NODE_ 2) */
      PT_NODE *pred = NULL;
      PT_NODE *string_node = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "charset_id", 3);	// INTL_CODESET_ISO88591
      string_node = pt_make_string_value (parser, "iso88591");

      if_node1 = pt_make_if_with_expressions (parser, pred, string_node, if_node2, "Charset");
    }

    sub_query->info.query.q.select.list = parser_append_node (if_node1, sub_query->info.query.q.select.list);
  }

  pt_add_name_col_to_sel_list (parser, sub_query, "coll_id", "Id");

  /* Built_in */
  {
    PT_NODE *if_node = NULL;
    PT_NODE *pred = NULL;

    pred = pt_make_pred_name_int_val (parser, PT_EQ, "built_in", 0);
    if_node = pt_make_if_with_strings (parser, pred, "No", "Yes", "Built_in");
    sub_query->info.query.q.select.list = parser_append_node (if_node, sub_query->info.query.q.select.list);
  }

  /* Expansions */
  {
    PT_NODE *if_node = NULL;
    PT_NODE *pred = NULL;

    pred = pt_make_pred_name_int_val (parser, PT_EQ, "expansions", 0);
    if_node = pt_make_if_with_strings (parser, pred, "No", "Yes", "Expansions");
    sub_query->info.query.q.select.list = parser_append_node (if_node, sub_query->info.query.q.select.list);
  }

  /* Strength */
  {
    PT_NODE *if_node1 = NULL;
    PT_NODE *if_node2 = NULL;
    PT_NODE *if_node3 = NULL;
    PT_NODE *if_node4 = NULL;
    PT_NODE *if_node5 = NULL;

    {
      /* IF (uca_strength = 5, 'Identity', 'Not applicable') */
      PT_NODE *pred = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "uca_strength", 5);
      if_node5 = pt_make_if_with_strings (parser, pred, "Identity", "Not applicable", NULL);
    }

    {
      /* IF (uca_strength = 4,'Quaternary', IF_node_5) */
      PT_NODE *pred = NULL;
      PT_NODE *string_node = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "uca_strength", 4);
      string_node = pt_make_string_value (parser, "Quaternary");

      if_node4 = pt_make_if_with_expressions (parser, pred, string_node, if_node5, NULL);
    }

    {
      /* IF (uca_strength = 3, 'Tertiary', IF_Node_4) */
      PT_NODE *pred = NULL;
      PT_NODE *string_node = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "uca_strength", 3);
      string_node = pt_make_string_value (parser, "Tertiary");

      if_node3 = pt_make_if_with_expressions (parser, pred, string_node, if_node4, NULL);
    }

    {
      /* IF (uca_strength = 2,'Secondary', IF_Node_3) */
      PT_NODE *pred = NULL;
      PT_NODE *string_node = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "uca_strength", 2);
      string_node = pt_make_string_value (parser, "Secondary");

      if_node2 = pt_make_if_with_expressions (parser, pred, string_node, if_node3, NULL);
    }

    {
      /* IF (uca_strength = 1,'Primary', IF_Node_2) */
      PT_NODE *pred = NULL;
      PT_NODE *string_node = NULL;

      pred = pt_make_pred_name_int_val (parser, PT_EQ, "uca_strength", 1);
      string_node = pt_make_string_value (parser, "Primary");

      if_node1 = pt_make_if_with_expressions (parser, pred, string_node, if_node2, "Strength");
    }

    sub_query->info.query.q.select.list = parser_append_node (if_node1, sub_query->info.query.q.select.list);
  }

  /* ------ SELECT ... FROM ------- */
  from_item = pt_add_table_name_to_from_list (parser, sub_query, "_db_collation", NULL, DB_AUTH_SELECT);

  if (from_item == NULL)
    {
      return NULL;
    }

  node = pt_make_outer_select_for_show_stmt (parser, sub_query, "show_columns");
  if (node == NULL)
    {
      return NULL;
    }

  {
    /* add ORDER BY (to outer select) */
    PT_NODE *order_by_item = NULL;

    assert (node->info.query.order_by == NULL);
    /* By Collation */
    order_by_item = pt_make_sort_spec_with_number (parser, 1, PT_ASC);
    node->info.query.order_by = parser_append_node (order_by_item, node->info.query.order_by);
  }

  if (like_or_where_expr != NULL)
    {
      PT_NODE *where_item = NULL;

      if (like_where_syntax == 1)
	{
	  /* make LIKE */
	  where_item = pt_make_like_col_expr (parser, like_or_where_expr, "Collation");
	}
      else
	{
	  /* WHERE */
	  assert (like_where_syntax == 2);
	  where_item = like_or_where_expr;
	}

      node->info.query.q.select.where = parser_append_node (where_item, node->info.query.q.select.where);
    }
  else
    {
      assert (like_where_syntax == 0);
    }

  return node;
}

/*
 * pt_get_query_limit_from_limit () - get the value of the LIMIT clause of a query
 * return : error code or NO_ERROR
 * parser (in)	      : parser context
 * limit (in)	      : limit node
 * limit_val (in/out) : limit value
 *
 * Note: this function get the LIMIT clause value of a query as a
 *  DB_TYPE_BIGINT value. If the LIMIT clause contains a lower limit, the
 *  returned value is computed as lower bound + range. (i.e.: if it was
 *  specified as LIMIT :offset, :row_count this function returns :offset + :row_count)
 */
static int
pt_get_query_limit_from_limit (PARSER_CONTEXT * parser, PT_NODE * limit, DB_VALUE * limit_val, bool add_offset)
{
  int save_set_host_var;
  DB_BIGINT row_bound;
  int error = NO_ERROR;

  db_make_null (limit_val);

  if (limit == NULL)
    {
      return NO_ERROR;
    }

  save_set_host_var = parser->flag.set_host_var;
  parser->flag.set_host_var = 1;

  assert (limit->node_type == PT_VALUE || limit->node_type == PT_HOST_VAR || limit->node_type == PT_EXPR);

  pt_evaluate_tree_having_serial (parser, limit, limit_val, 1);
  if (pt_has_error (parser))
    {
      error = ER_FAILED;
      goto cleanup;
    }

  if (DB_IS_NULL (limit_val))
    {
      /* probably value is not bound yet */
      goto cleanup;
    }

  if (limit->next)
    {
      DB_VALUE range;

      db_make_null (&range);

      /* LIMIT :offset, :row_count => return :offset + :row_count */
      assert (limit->next->node_type == PT_VALUE || limit->next->node_type == PT_HOST_VAR
	      || limit->next->node_type == PT_EXPR);

      pt_evaluate_tree_having_serial (parser, limit->next, &range, 1);
      if (pt_has_error (parser))
	{
	  error = ER_FAILED;
	  goto cleanup;
	}

      if (DB_IS_NULL (&range))
	{
	  /* probably value is not bound yet */
	  pr_clear_value (limit_val);
	  db_make_null (limit_val);
	  goto cleanup;
	}

      /* add range to current limit */
      if (add_offset)
	{
	  /* the sum first, as the numbering predicate reads it: LIMIT 1.5, 1.5 reads up to row 3 */
	  DB_VALUE offset_dbl, range_dbl;

	  if (tp_value_coerce (limit_val, &offset_dbl, &tp_Double_domain) != DOMAIN_COMPATIBLE
	      || tp_value_coerce (&range, &range_dbl, &tp_Double_domain) != DOMAIN_COMPATIBLE)
	    {
	      pr_clear_value (&range);
	      error = ER_FAILED;
	      goto cleanup;
	    }
	  pr_clear_value (limit_val);
	  db_make_double (limit_val, db_get_double (&offset_dbl) + db_get_double (&range_dbl));
	}
      else
	{
	  pr_clear_value (limit_val);
	  pr_clone_value (&range, limit_val);
	}
      pr_clear_value (&range);
    }

  /* the rows the value admits: floor (2.5) is 2 rows, beyond BIGINT every row */
  if (tp_value_to_row_bound (limit_val, false, DB_VALUE_DOMAIN_TYPE (limit_val), NULL, &row_bound) != DOMAIN_COMPATIBLE)
    {
      error = ER_FAILED;
      goto cleanup;
    }
  pr_clear_value (limit_val);
  db_make_bigint (limit_val, row_bound);

cleanup:
  if (error != NO_ERROR)
    {
      pr_clear_value (limit_val);
      db_make_null (limit_val);
    }

  parser->flag.set_host_var = save_set_host_var;
  return error;
}

/*
 * pt_get_query_expr_value () - get the value of an expression
 * return : error code or NO_ERROR
 * parser (in) : parser context
 * expr (in) : expression
 * expr_val (in/out) : expression value
 */
int
pt_get_query_expr_value (PARSER_CONTEXT * parser, PT_NODE * expr, DB_VALUE * expr_val)
{
  int save_set_host_var;
  int error = NO_ERROR;
  int type_arg[2];

  type_arg[0] = PT_HOST_VAR;	/* type */
  type_arg[1] = 0;		/* found */

  db_make_null (expr_val);

  if (expr == NULL)
    {
      return NO_ERROR;
    }

  (void) parser_walk_tree (parser, expr, pt_find_node_type_pre, type_arg, NULL, NULL);
  if (type_arg[1] == 0)
    {
      return NO_ERROR;
    }

  save_set_host_var = parser->flag.set_host_var;
  parser->flag.set_host_var = 1;

  pt_evaluate_tree (parser, expr, expr_val, 1);
  if (pt_has_error (parser))
    {
      error = ER_FAILED;
      goto cleanup;
    }

  if (DB_IS_NULL (expr_val))
    {
      goto cleanup;
    }

cleanup:
  if (error != NO_ERROR)
    {
      pr_clear_value (expr_val);
      db_make_null (expr_val);
    }

  parser->flag.set_host_var = save_set_host_var;
  return error;
}

/*
 * pt_check_removable_like_condition () - check if LIKE condition is removable
 * return : true/false
 * parser (in) : parser context
 * from (in) : from clause
 * expr (in) : expression
 */
static bool
pt_check_removable_like_condition (PARSER_CONTEXT * parser, PT_NODE * from, PT_NODE * expr)
{
  PT_NODE *arg1, *arg2;
  PT_NODE *pattern = NULL, *escape = NULL;
  DB_VALUE where_val, compressed_pattern;
  int num_logical_chars = 0;
  int last_safe_logical_pos = 0;
  int num_match_many = 0;
  int num_match_one = 0;
  bool need_recompile = false;
  bool has_escape_char = false;
  const char *escape_str = NULL;
  INTL_CODESET codeset;

  if (expr->node_type != PT_EXPR)
    {
      return false;
    }

  arg1 = PT_EXPR_ARG1 (expr);
  arg2 = PT_EXPR_ARG2 (expr);

  switch (expr->info.expr.op)
    {
    case PT_LIKE:
      {
	if (!arg1 || !pt_check_not_null_constraint (parser, from, arg1))
	  {
	    break;
	  }

	if (PT_IS_EXPR_NODE_WITH_OPERATOR (arg2, PT_LIKE_ESCAPE))
	  {
	    pattern = PT_EXPR_ARG1 (arg2);
	    escape = PT_EXPR_ARG2 (arg2);
	    assert (escape != NULL);
	  }
	else
	  {
	    pattern = arg2;
	    escape = NULL;
	  }

	if (escape != NULL)
	  {
	    if (PT_IS_NULL_NODE (escape))
	      {
		has_escape_char = true;
		escape_str = "\\";
	      }
	    else
	      {
		int esc_char_len = 0;

		assert (pt_is_ascii_string_value_node (escape));

		escape_str = (const char *) escape->info.value.data_value.str->bytes;
		codeset = db_get_string_codeset (&pattern->info.value.db_value);

		intl_char_count ((unsigned char *) escape_str, escape->info.value.data_value.str->length, codeset,
				 &esc_char_len);
		if (esc_char_len != 1)
		  {
		    PT_ERRORm (parser, escape, MSGCAT_SET_ERROR, -(ER_QSTR_INVALID_ESCAPE_SEQUENCE));
		    return false;
		  }
		has_escape_char = true;
	      }
	  }
	else if (prm_get_bool_value (PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER))
	  {
	    assert (escape == NULL);
	    assert (!prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES));
	    has_escape_char = true;
	    escape_str = "\\";
	  }
	else
	  {
	    has_escape_char = false;
	    escape_str = NULL;
	  }

	if (pt_get_query_expr_value (parser, pattern, &where_val) == NO_ERROR)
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
		    need_recompile = true;
		  }

		/* If num_logical_chars is greater than 0 and both num_match_many and num_match_one are 0, 
		 * the PT_LIKE can be replaced with PT_EQ instead.
		 * See: qo_rewrite_one_like_term() */
	      }
	  }
      }

    default:
      break;
    }

  return need_recompile;
}

PT_NODE *
pt_check_removable_expr_pre (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  PT_NODE **spec_list = (PT_NODE **) arg;
  if (tree == NULL)
    {
      return NULL;
    }

  switch (tree->node_type)
    {
    case PT_SPEC:
      if (PT_SPEC_IS_ENTITY (tree) && !pt_find_entity (parser, *spec_list, tree->info.spec.id))
	{
	  *spec_list = parser_append_node (parser_copy_tree (parser, tree), *spec_list);
	}
      break;
    case PT_EXPR:
      if (pt_check_removable_like_condition (parser, *spec_list, tree))
	{
	  tree->info.expr.flag |= PT_EXPR_INFO_REMOVABLE;
	}
      break;
    default:
      break;
    }
  return tree;
}


PT_NODE *
pt_check_removable_expr_post (PARSER_CONTEXT * parser, PT_NODE * tree, void *arg, int *continue_walk)
{
  bool *is_removable = (bool *) arg;

  if (tree == NULL)
    {
      return NULL;
    }

  if (PT_IS_EXPR_NODE_WITH_OPERATOR (tree, PT_LIKE))
    {
      if (PT_EXPR_INFO_IS_FLAGED (tree, PT_EXPR_INFO_REMOVABLE))
	{
	  *is_removable = true;
	}
    }

  return tree;
}

/*
 * pt_get_query_limit_value () - get the limit value from a query
 * return : error code or NO_ERROR
 * parser (in)	      : parser context
 * query (in)	      : query
 * limit_val (in/out) : limit value
 */
int
pt_get_query_limit_value (PARSER_CONTEXT * parser, PT_NODE * query, DB_VALUE * limit_val, bool add_offset)
{
  assert_release (limit_val != NULL);

  db_make_null (limit_val);

  if (query == NULL || !PT_IS_QUERY (query))
    {
      return NO_ERROR;
    }

  if (query->info.query.limit)
    {
      return pt_get_query_limit_from_limit (parser, query->info.query.limit, limit_val, add_offset);
    }

  if (query->info.query.orderby_for != NULL)
    {
      int error = NO_ERROR;
      bool has_limit = false;

      error = pt_get_query_limit_from_orderby_for (parser, query->info.query.orderby_for, limit_val, &has_limit);
      if (error != NO_ERROR || !has_limit)
	{
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}

/*
 * pt_get_query_limit_from_query () - get the limit value from a query
 * return : error code or NO_ERROR
 * parser (in)	      : parser context
 * query (in)	      : query
 */
DB_BIGINT
pt_get_query_limit_from_query (PARSER_CONTEXT * parser, PT_NODE * query)
{
  DB_VALUE limit_val;

  if (pt_get_query_limit_value (parser, query, &limit_val, false) != NO_ERROR)
    {
      /* remove error which is occured in this function */
      if (pt_has_error (parser))
	{
	  pt_reset_error (parser);
	  parser->flag.has_internal_error = 0;
	}
      return 0;
    }
  else if (DB_IS_NULL (&limit_val))
    {
      return 0;
    }

  return db_get_bigint (&limit_val);
}

/*
 * pt_check_ordby_num_for_multi_range_opt () - checks if limit/order by for is valid for multi range opt
 *
 * return	       : true/false
 * parser (in)	       : parser context
 * query (in)	       : query
 * mro_candidate (out) : if the only failed condition is upper limit for
 *			 orderby_num (), this plan may still use multi range
 *			 optimization if that limit changes
 * cannot_eval (out)   : upper limit is null or could not be evaluated
 */
bool
pt_check_ordby_num_for_multi_range_opt (PARSER_CONTEXT * parser, PT_NODE * query, bool * mro_candidate,
					bool * cannot_eval)
{
  DB_VALUE limit_val;
  int save_set_host_var;
  bool valid = false;

  assert_release (query != NULL);

  if (cannot_eval != NULL)
    {
      *cannot_eval = true;
    }
  if (mro_candidate != NULL)
    {
      *mro_candidate = false;
    }

  if (!PT_IS_QUERY (query))
    {
      return false;
    }

  db_make_null (&limit_val);

  save_set_host_var = parser->flag.set_host_var;
  parser->flag.set_host_var = 1;

  if (pt_get_query_limit_value (parser, query, &limit_val, true) != NO_ERROR)
    {
      goto end;
    }

  if (DB_IS_NULL (&limit_val))
    {
      goto end_mro_candidate;
    }

  if (cannot_eval)
    {
      /* upper limit was successfully evaluated */
      *cannot_eval = false;
    }
  if (db_get_bigint (&limit_val) > prm_get_integer_value (PRM_ID_MULTI_RANGE_OPT_LIMIT))
    {
      goto end_mro_candidate;
    }
  else
    {
      valid = true;
      goto end;
    }

end_mro_candidate:
  /* should be here if multi range optimization could not be validated because upper limit is too large or it could not
   * be evaluated. However, the query may still use optimization for different host variable values. */
  if (mro_candidate != NULL)
    {
      *mro_candidate = true;
    }

end:
  parser->flag.set_host_var = save_set_host_var;
  return valid;
}

/*
 * pt_get_query_limit_from_orderby_for () - get upper limit value for orderby_for expression
 *
 * return	      : true if a valid order by for expression, else false
 * parser (in)	      : parser context
 * orderby_for (in)   : order by for node
 * upper_limit (out)  : DB_VALUE pointer that will save the upper limit
 *
 * Note:  Only operations that can reduce to ORDERBY_NUM () </<= VALUE are allowed:
 *	  1. ORDERBY_NUM () LE/LT EXPR (which evaluates to a value).
 *	  2. EXPR (which evaluates to a values) GE/GT ORDERBY_NUM ().
 *	  3. Any number of #1 and #2 expressions linked by PT_AND logical operator.
 *	  Lower limits are allowed.
 */
/*
 * pt_is_limit_bound_arith () - is an ORDERBY_NUM () bound arithmetic of values and host variables only
 *   return: true/false
 *   node(in):
 *
 * Note: CBRD-28454. Such a bound evaluates at compile without a side effect: a serial (NEXT_VALUE), a function or a
 *	 subquery, which the evaluation would run or advance, is not one.
 */
static bool
pt_is_limit_bound_arith (PT_NODE * node)
{
  if (node == NULL)
    {
      return false;
    }

  switch (node->node_type)
    {
    case PT_VALUE:
    case PT_HOST_VAR:
      return true;

    case PT_EXPR:
      switch (node->info.expr.op)
	{
	case PT_PLUS:
	case PT_MINUS:
	case PT_TIMES:
	case PT_DIVIDE:
	case PT_DIV:
	case PT_MOD:
	  return pt_is_limit_bound_arith (node->info.expr.arg1) && pt_is_limit_bound_arith (node->info.expr.arg2);

	case PT_UNARY_MINUS:
	case PT_CAST:
	  return pt_is_limit_bound_arith (node->info.expr.arg1);

	default:
	  return false;
	}

    default:
      return false;
    }
}

static int
pt_get_query_limit_from_orderby_for (PARSER_CONTEXT * parser, PT_NODE * orderby_for, DB_VALUE * upper_limit,
				     bool * has_limit)
{
  int op;
  PT_NODE *arg_ordby_num = NULL;
  PT_NODE *rhs = NULL;
  PT_NODE *arg1 = NULL, *arg2 = NULL;
  PT_NODE *save_next = NULL;
  DB_VALUE limit;
  DB_BIGINT row_bound;
  int error = NO_ERROR;
  bool lt = false;

  if (orderby_for == NULL || upper_limit == NULL)
    {
      return NO_ERROR;
    }

  assert_release (has_limit != NULL);

  if (!PT_IS_EXPR_NODE (orderby_for))
    {
      goto unusable_expr;
    }

  if (orderby_for->or_next != NULL)
    {
      /* OR operator is now useful */
      goto unusable_expr;
    }

  if (orderby_for->next)
    {
      /* AND operator */
      save_next = orderby_for->next;
      orderby_for->next = NULL;
      error = pt_get_query_limit_from_orderby_for (parser, orderby_for, upper_limit, has_limit);
      orderby_for->next = save_next;
      if (error != NO_ERROR)
	{
	  goto unusable_expr;
	}

      return pt_get_query_limit_from_orderby_for (parser, orderby_for->next, upper_limit, has_limit);
    }

  op = orderby_for->info.expr.op;

  if (op != PT_LT && op != PT_LE && op != PT_GT && op != PT_GE && op != PT_BETWEEN)
    {
      goto unusable_expr;
    }

  arg1 = orderby_for->info.expr.arg1;
  arg2 = orderby_for->info.expr.arg2;
  if (arg1 == NULL || arg2 == NULL)
    {
      /* safe guard */
      goto unusable_expr;
    }

  /* look for orderby_for argument */
  if (PT_IS_EXPR_NODE (arg1) && arg1->info.expr.op == PT_ORDERBY_NUM)
    {
      arg_ordby_num = arg1;
      rhs = arg2;
    }
  else if (PT_IS_EXPR_NODE (arg2) && arg2->info.expr.op == PT_ORDERBY_NUM)
    {
      arg_ordby_num = arg2;
      rhs = arg1;
      /* ORDERBY_NUM () is on the right: mirror the operator, n >= ORDERBY_NUM () is ORDERBY_NUM () <= n */
      switch (op)
	{
	case PT_LE:
	  op = PT_GE;
	  break;
	case PT_LT:
	  op = PT_GT;
	  break;
	case PT_GT:
	  op = PT_LT;
	  break;
	case PT_GE:
	  op = PT_LE;
	  break;
	default:
	  break;
	}
    }
  else
    {
      /* orderby_for argument was not found, this is not a valid expression */
      goto unusable_expr;
    }

  if (op == PT_GE || op == PT_GT)
    {
      /* lower limits are acceptable but not useful */
      return NO_ERROR;
    }

  if (op == PT_LT)
    {
      lt = true;
    }
  else if (op == PT_BETWEEN)
    {
      PT_NODE *between_and = orderby_for->info.expr.arg2;
      int between_op;

      assert (between_and != NULL && between_and->node_type == PT_EXPR);
      between_op = between_and->info.expr.op;
      switch (between_op)
	{
	case PT_BETWEEN_GT_LT:
	case PT_BETWEEN_GE_LT:
	  lt = true;
	  [[fallthrough]];
	case PT_BETWEEN_AND:
	case PT_BETWEEN_GE_LE:
	case PT_BETWEEN_GT_LE:
	  assert (between_and->info.expr.arg2 != NULL);
	  rhs = between_and->info.expr.arg2;
	  break;
	case PT_BETWEEN_EQ_NA:
	case PT_BETWEEN_GE_INF:
	case PT_BETWEEN_GT_INF:
	  /* lower limits are acceptable but not useful */
	  return NO_ERROR;
	default:
	  /* be conservative */
	  goto unusable_expr;
	}
    }

  /* evaluate the rhs expression */
  db_make_null (&limit);
  if (PT_IS_CONST (rhs) || PT_IS_CAST_CONST_INPUT_HOSTVAR (rhs))
    {
      pt_evaluate_tree_having_serial (parser, rhs, &limit, 1);
    }
  else if (pt_is_limit_bound_arith (rhs) && !pt_has_error (parser))
    {
      /* CBRD-28454: a bound computed from constants and host variables, like the ? + ? of a ROWNUM paging query,
       * has a value once they are bound. One that fails to evaluate (a division by zero) is an unusable bound, not
       * an error of the query. */
      pt_evaluate_tree (parser, rhs, &limit, 1);
      if (pt_has_error (parser))
	{
	  pt_reset_error (parser);
	  parser->flag.has_internal_error = 0;
	  pr_clear_value (&limit);
	  db_make_null (&limit);
	}
    }

  /* the rows the comparison keeps: floor (n) for <= n, ceil (n) - 1 for < n */
  if (DB_IS_NULL (&limit)
      || tp_value_to_row_bound (&limit, lt, DB_VALUE_DOMAIN_TYPE (&limit), NULL, &row_bound) != DOMAIN_COMPATIBLE)
    {
      /* has unusable upper_limit */
      pr_clear_value (&limit);
      pr_clear_value (upper_limit);
      *has_limit = true;
      return NO_ERROR;
    }

  pr_clear_value (&limit);
  db_make_bigint (&limit, row_bound);
  if (DB_IS_NULL (upper_limit) || (db_get_bigint (upper_limit) > db_get_bigint (&limit)))
    {
      /* update upper limit */
      if (pr_clone_value (&limit, upper_limit) != NO_ERROR)
	{
	  goto unusable_expr;
	}
    }

  *has_limit = true;
  return NO_ERROR;

unusable_expr:
  *has_limit = false;
  pr_clear_value (upper_limit);
  return ER_FAILED;
}

/*
 * pt_find_node_type_pre () - Use parser_walk_tree to find a node with a
 *			      specific node type.
 *
 * return	      : node.
 * parser (in)	      : parser context.
 * node (in)	      : node in parse tree.
 * arg (in)	      : int array containing node type and found.
 * continue_walk (in) : continue walk.
 *
 * NOTE: Make sure to set found to 0 before calling parser_walk_tree.
 */
PT_NODE *
pt_find_node_type_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int node_type = *((int *) arg);
  int *found_p = ((int *) arg) + 1;

  if (*found_p || *continue_walk == PT_STOP_WALK || node == NULL)
    {
      return node;
    }
  if (node->node_type == node_type)
    {
      *found_p = 1;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * pt_find_op_type_pre () - Use parser_walk_tree to find an operator of a
 *			    specific type.
 *
 * return	      : node.
 * parser (in)	      : parser context.
 * node (in)	      : node in parse tree.
 * arg (in)	      : int array containing expr type and found.
 * continue_walk (in) : continue walk.
 *
 * NOTE: Make sure to set found to 0 before calling parser_walk_tree.
 */
PT_NODE *
pt_find_op_type_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int op_type = *((int *) arg);
  int *found_p = ((int *) arg) + 1;

  if (*found_p || *continue_walk == PT_STOP_WALK || node == NULL)
    {
      return node;
    }
  if (node->node_type == PT_EXPR && node->info.expr.op == op_type)
    {
      *found_p = 1;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * pt_partition_name - get actual class name of a partition from root class name
 *		       and partition suffix
 * return: partition class name
 * parser (in)	  : parser context
 * class_name (in): partitioned class name
 * partition (in) : partition suffix
 */
const char *
pt_partition_name (PARSER_CONTEXT * parser, const char *class_name, const char *partition)
{
  char *name = NULL, *buf = NULL;
  int size = 0;
  size = strlen (class_name) + strlen (partition) + strlen (PARTITIONED_SUB_CLASS_TAG);

  if (size >= PARTITION_VARCHAR_LEN)
    {
      PT_ERRORm (parser, NULL, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_PARTITION_NAME_TOO_LONG);
      return NULL;
    }

  buf = (char *) calloc (size + 1, sizeof (char));
  if (buf == NULL)
    {
      PT_ERRORm (parser, NULL, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return NULL;
    }

  sprintf (buf, "%s" PARTITIONED_SUB_CLASS_TAG "%s", class_name, partition);
  name = pt_append_string (parser, name, buf);

  free (buf);
  return name;
}

/*
 * pt_free_statement_xasl_id () - free XASL_ID object of a prepared statement
 * return : void
 * statement (in) : statement
 */
void
pt_free_statement_xasl_id (PT_NODE * statement)
{
  if (statement == NULL)
    {
      return;
    }

  if (statement->xasl_id != NULL)
    {
      free_and_init (statement->xasl_id);
    }

  if (statement->node_type == PT_DELETE)
    {
      /* free xasl_id for computed individual select statements */
      PT_NODE *del_stmt;
      for (del_stmt = statement->info.delete_.del_stmt_list; del_stmt != NULL; del_stmt = del_stmt->next)
	{
	  if (del_stmt->xasl_id != NULL)
	    {
	      free_and_init (del_stmt->xasl_id);
	    }
	}
    }
}

/*
 * pt_check_enum_data_type - validate the ENUM data type
 * return: NO_ERROR or error code
 * parser (in)	  : parser context
 * dt (in/out) : ENUM data type
 *
 * NOTE: The function removes trailing pads for each ENUM element, checks that
 * the number of elements is lower or equal than DB_ENUM_ELEMENTS_MAX, checks
 * that the aggregate size of the ENUM elements is not greater than
 * DB_ENUM_ELEMENTS_MAX_AGG_SIZE and checks for duplicates
 */
int
pt_check_enum_data_type (PARSER_CONTEXT * parser, PT_NODE * dt)
{
  int count = 0, err = NO_ERROR;
  PT_NODE *node = NULL, *temp = NULL;
  TP_DOMAIN *domain = NULL;
  int pad_size = 0, trimmed_length = 0, trimmed_size = 0;
  int char_count = 0;
  unsigned char pad[2];

  bool ti = true;
  static bool ignore_trailing_space = prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE);

  if (dt == NULL || dt->node_type != PT_DATA_TYPE || dt->type_enum != PT_TYPE_ENUMERATION)
    {
      return NO_ERROR;
    }

  /* remove trailing pads for each element */
  intl_pad_char ((INTL_CODESET) dt->info.data_type.units, pad, &pad_size);
  node = dt->info.data_type.enumeration;
  while (node != NULL)
    {
      intl_char_count (node->info.value.data_value.str->bytes, node->info.value.data_value.str->length,
		       (INTL_CODESET) dt->info.data_type.units, &char_count);
      qstr_trim_trailing (pad, pad_size, node->info.value.data_value.str->bytes, pt_node_to_db_type (node), char_count,
			  node->info.value.data_value.str->length, (INTL_CODESET) dt->info.data_type.units,
			  &trimmed_length, &trimmed_size, true);
      if (trimmed_size < node->info.value.data_value.str->length)
	{
	  node->info.value.data_value.str =
	    pt_append_bytes (parser, NULL, (const char *) node->info.value.data_value.str->bytes, trimmed_size);
	  node->info.value.data_value.str->length = trimmed_size;
	  if (node->info.value.db_value.need_clear)
	    {
	      pr_clear_value (&node->info.value.db_value);
	    }
	  if (node->info.value.db_value_is_initialized)
	    {
	      node->info.value.db_value_is_initialized = false;
	      pt_value_to_db (parser, node);
	    }
	}

      node = node->next;
      count++;
    }

  /* check that number of elements is lower or equal than DB_ENUM_ELEMENTS_MAX */
  if (count > DB_ENUM_ELEMENTS_MAX)
    {
      PT_ERRORmf2 (parser, dt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ENUM_TYPE_TOO_MANY_VALUES, count,
		   DB_ENUM_ELEMENTS_MAX);
      err = ER_FAILED;
      goto end;
    }

  /* check that the aggregate size of the ENUM elements is not greater than DB_ENUM_ELEMENTS_MAX_AGG_SIZE */
  domain = pt_data_type_to_db_domain (parser, dt, NULL);
  if (domain == NULL)
    {
      PT_INTERNAL_ERROR (parser, "Cannot create domain");
      return ER_FAILED;
    }
  count = or_packed_domain_size (domain, 0);
  if (count > (int) DB_ENUM_ELEMENTS_MAX_AGG_SIZE)
    {
      PT_ERRORm (parser, dt, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ENUM_AGG_STRINGS_SIZE_TOO_LARGE);
      err = ER_FAILED;
      goto end;
    }

  /* check duplicates */
  node = dt->info.data_type.enumeration;
  while (node != NULL && err == NO_ERROR)
    {
      temp = node->next;
      while (temp != NULL)
	{
	  if (!ignore_trailing_space)
	    {
	      ti = (domain->type->id == DB_TYPE_CHAR);
	    }

	  if (QSTR_COMPARE (domain->collation_id, node->info.value.data_value.str->bytes,
			    node->info.value.data_value.str->length, temp->info.value.data_value.str->bytes,
			    temp->info.value.data_value.str->length, ti) == 0)
	    {
	      PT_ERRORm (parser, temp, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_ENUM_TYPE_DUPLICATE_VALUES);

	      err = ER_FAILED;
	      break;
	    }
	  temp = temp->next;
	}
      node = node->next;
    }

end:
  if (domain != NULL)
    {
      tp_domain_free (domain);
    }

  return err;
}

/*
 * pt_recompile_for_like_optimizations () - check if query should be recompiled due to removal of unnecessary LIKE condition
 * return : true/false
 * parser (in) : parser context
 * statement (in) : statement
 * xasl_flag (in) : xasl flag
 */
bool
pt_recompile_for_like_optimizations (PARSER_CONTEXT * parser, PT_NODE * statement, int xasl_flag)
{

  PT_NODE *spec_list = NULL;
  bool is_removable = false;

  if (statement->node_type != PT_SELECT)
    {
      return false;
    }

  if (!(xasl_flag & LIKE_RECOMPILE_CANDIDATE) || !prm_get_bool_value (PRM_ID_HOSTVAR_PEEKING))
    {
      return false;
    }

  parser_walk_tree (parser, statement, pt_check_removable_expr_pre, &spec_list, pt_check_removable_expr_post,
		    &is_removable);

  return is_removable;
}

/*
 * pt_recompile_for_limit_optimizations () - verify is query plan should be
 *					     regenerated for a query due to
 *					     limit change
 * return : true/false
 * parser (in) : parser context
 * statement (in) : statement
 * xasl_flag (in) : flag which contains plan information
 *
 * Note: before executing a query plan, we have to verify if the generated
 *  plan is still valid with the new limit values. There are four cases:
 *   I. MRO is used but the new limit value is either too large or invalid
 *      for this plan. In this case we have to recompile.
 *  II. MRO is not used but the new limit value is valid for generating such
 *	a plan. In this case we have to recompile.
 * III. MRO is not used and the new limit value is invalid for generating this
 *	plan. In this case we don't have to recompile
 *  VI. MRO is used and the new limit value is valid for this plan. In this
 *	case we don't have to recompile
 *  The same rules apply to SORT-LIMIT plans
 */
bool
pt_recompile_for_limit_optimizations (PARSER_CONTEXT * parser, PT_NODE * statement, int xasl_flag)
{
  DB_VALUE limit_val;
  DB_BIGINT val = 0;
  if (!(xasl_flag & XASL_LIMIT_OPT_FLAGS))
    {
      return false;
    }

  if (pt_get_query_limit_value (parser, statement, &limit_val, true) != NO_ERROR)
    {
      val = 0;
    }
  else if (DB_IS_NULL (&limit_val))
    {
      val = 0;
    }
  else
    {
      val = db_get_bigint (&limit_val);
    }

  /* verify MRO */
  if (xasl_flag & (MRO_CANDIDATE | MRO_IS_USED))
    {
      if (val == 0 || val > (DB_BIGINT) prm_get_integer_value (PRM_ID_MULTI_RANGE_OPT_LIMIT))
	{
	  if (xasl_flag & MRO_IS_USED)
	    {
	      /* Need to recompile because limit is not suitable for MRO anymore */
	      return true;
	    }
	}
      else if ((xasl_flag & MRO_CANDIDATE) && !(xasl_flag & MRO_IS_USED))
	{
	  /* Suitable limit for MRO but MRO is not used. Recompile to use MRO */
	  return true;
	}
      return false;
    }

  /* verify SORT-LIMIT */
  if (xasl_flag & (SORT_LIMIT_CANDIDATE | SORT_LIMIT_USED))
    {
      if (val == 0 || val > (DB_BIGINT) prm_get_integer_value (PRM_ID_SORT_LIMIT_MAX_COUNT))
	{
	  if (xasl_flag & SORT_LIMIT_USED)
	    {
	      /* Need to recompile because limit is not suitable for SORT-LIMIT anymore */
	      return true;
	    }
	}
      else if ((xasl_flag & SORT_LIMIT_CANDIDATE) && !(xasl_flag & SORT_LIMIT_USED))
	{
	  /* Suitable limit for SORT-LIMIT but SORT-LIMIT is not used. Recompile to use SORT-LIMIT */
	  return true;
	}
      return false;
    }

  return false;
}

/*
 * pt_is_limit_unseen () - whether the LIMIT or ORDERBY_NUM () bound of a query is a host variable whose value this
 *			   compilation does not have, as at the prepare of a driver
 * return : true/false
 * parser (in) : parser context
 * statement (in) : statement
 */
bool
pt_is_limit_unseen (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  DB_VALUE limit_val;
  bool unseen;

  if (parser->flag.set_host_var || parser->host_var_count == 0)
    {
      return false;
    }

  /* a host variable without a value reads as NULL (pt_get_query_limit_from_limit ()); so does LIMIT NULL, for which
   * the check of the first execution gives the answer the prepare would */
  if (pt_get_query_limit_value (parser, statement, &limit_val, true) != NO_ERROR)
    {
      return false;
    }
  unseen = DB_IS_NULL (&limit_val);
  pr_clear_value (&limit_val);
  return unseen;
}

/*
 * pt_make_query_show_trace () -
 *   return: node
 */
PT_NODE *
pt_make_query_show_trace (PARSER_CONTEXT * parser)
{
  PT_NODE *select, *trace_func;

  select = parser_new_node (parser, PT_SELECT);
  if (select == NULL)
    {
      return NULL;
    }

  PT_SELECT_INFO_SET_FLAG (select, PT_SELECT_INFO_READ_ONLY);

  trace_func = parser_make_expression (parser, PT_TRACE_STATS, NULL, NULL, NULL);
  if (trace_func == NULL)
    {
      return NULL;
    }

  trace_func->alias_print = pt_append_string (parser, NULL, "trace");
  select->info.query.q.select.list = parser_append_node (trace_func, select->info.query.q.select.list);

  if (parser->statement_number == 0)	// This is when only the show trace statement is used.
    {
      parser->flag.dont_collect_exec_stats = 1;
      parser->query_trace = false;
    }

  return select;
}

/*
 * pt_has_non_groupby_column_node () - Use parser_walk_tree to check having
 *                                     clause.
 * return	      : node.
 * parser (in)	      : parser context.
 * node (in)	      : name node in having clause.
 * arg (in)	      : pt_non_groupby_col_info
 * continue_walk (in) : continue walk.
 *
 * NOTE: Make sure to set has_non_groupby_col to false before calling
 *       parser_walk_tree.
 */
PT_NODE *
pt_has_non_groupby_column_node (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NON_GROUPBY_COL_INFO *info = NULL;
  PT_NODE *groupby_p = NULL;

  if (arg == NULL)
    {
      assert (false);
      return node;
    }

  info = (PT_NON_GROUPBY_COL_INFO *) arg;
  groupby_p = info->groupby;

  if (node == NULL || groupby_p == NULL)
    {
      assert (false);
      return node;
    }

  if (!PT_IS_NAME_NODE (node))
    {
      return node;
    }

  if (node->info.name.correlation_level > 0)
    {
      return node;
    }

  for (; groupby_p; groupby_p = groupby_p->next)
    {
      if (!(PT_IS_SORT_SPEC_NODE (groupby_p) && PT_IS_NAME_NODE (groupby_p->info.sort_spec.expr)))
	{
	  continue;
	}

      if (pt_name_equal (parser, groupby_p->info.sort_spec.expr, node))
	{
	  return node;
	}
    }

  /* the name node is not associated with groupby columns. */
  info->has_non_groupby_col = true;
  *continue_walk = PT_STOP_WALK;

  return node;
}

/* Compact DEFAULT Tree: a minimal VALUE/OP expression IR persisted for a
 * residual DEFAULT expression, rehydratable into a PT_NODE without re-parsing:
 * re-parsing the stored source text would re-run name resolution and semantic
 * typing under whatever session the class happens to load in, while this
 * stream restores the already type-checked tree (resolved result domains
 * included) deterministically.
 * Stream layout (all multi-byte fields via OR_BUF):
 *   version(byte = PT_CDT_VERSION)  volatility(int)  si_requirement(int)  node
 *   node := VALUE_TAG(int)  db_value(or_put_value, domain included)
 *         | OP_TAG(int)     op(int)  qualifier(int)  node_flags(int)  volatility(int)  si_requirement(int)
 *                          result domain  arity(int)  node*arity
 *         | FUNC_TAG(int)   fcode(int)  qualifier(int = 0)  node_flags(int = 0)  volatility(int)
 *                          si_requirement(int)  result domain  arity(int)  node*arity
 * A PT_FUNCTION_HOLDER wrapper is transparent: its held PT_FUNCTION is stored.
 * The volatility and si_requirement at the head are those of the whole tree, for a reader that needs only them
 * (pt_compact_default_tree_properties).  Those of a node are the ones of the overload type checking matched for it
 * (not combined with its operands'): a rehydrated tree is not type-checked again, and the code alone does not tell
 * RAND () from RAND (seed).
 * node_flags holds what type checking left on a PT_EXPR that its code does not tell (PT_CDT_NODE_*).
 */
#define PT_CDT_VERSION 1
#define PT_CDT_TAG_VALUE 1	/* PT_VALUE */
#define PT_CDT_TAG_OP 2		/* PT_EXPR (PT_OP_TYPE) */
#define PT_CDT_TAG_FUNC 3	/* PT_FUNCTION_HOLDER (FUNC_CODE) */

/* continued_case, an unparse hint of CONCAT/CONCAT_WS/FIELD and the CASE/DECODE/COALESCE/LEAST/GREATEST chains:
 * without it a rehydrated residual prints in another form than the original expression */
#define PT_CDT_NODE_CONTINUED_CASE 0x1
/* a CAST that return_null_on_function_errors made non-failing where the DEFAULT was defined: it is non-failing
 * again only in a session that has the parameter on */
#define PT_CDT_NODE_NOFAIL_BY_PARAM 0x2
#define PT_CDT_NODE_FLAGS (PT_CDT_NODE_CONTINUED_CASE | PT_CDT_NODE_NOFAIL_BY_PARAM)

/*
 * pt_cdt_canonical_domain () - canonicalize a result domain before packing
 *   return: the canonical (cached) domain
 *   domain(in): result domain of an OP/FUNC node
 *
 * A floating precision (-1) on a varying type and the type's maximum
 * precision are the same domain, but or_put_domain encodes them differently
 * (or_get_domain always restores the maximum-precision built-in).  Pack the
 * read-back canonical form so serialize(rehydrate(stream)) is byte-identical.
 * A BLOB or CLOB domain uses neither its codeset nor its collation and does not read back with them: pack the
 * default domain of the type.
 */
static TP_DOMAIN *
pt_cdt_canonical_domain (TP_DOMAIN * domain)
{
  int max_precision;

  if (domain != NULL && (TP_DOMAIN_TYPE (domain) == DB_TYPE_BLOB || TP_DOMAIN_TYPE (domain) == DB_TYPE_CLOB))
    {
      return tp_domain_resolve_default (TP_DOMAIN_TYPE (domain));
    }

  if (domain == NULL || domain->precision != TP_FLOATING_PRECISION_VALUE)
    {
      return domain;
    }

  switch (TP_DOMAIN_TYPE (domain))
    {
    case DB_TYPE_VARCHAR:
      max_precision = DB_MAX_VARCHAR_PRECISION;
      break;
    case DB_TYPE_VARBIT:
      max_precision = DB_MAX_VARBIT_PRECISION;
      break;
    default:
      return domain;
    }

  TP_DOMAIN *canonical = tp_domain_copy (domain, false);

  if (canonical == NULL)
    {
      return domain;
    }
  canonical->precision = max_precision;

  return tp_domain_cache (canonical);
}

/*
 * pt_cdt_put_node_header () - emit the uniform OP/FUNC node header: tag,
 *	code, qualifier, node_flags, volatility, si_requirement, canonical result domain, 32-bit alignment
 *   return: NO_ERROR or error code
 *
 * On overflow this returns ER_TF_BUFFER_OVERFLOW before anything is written 
 * past the buffer, which lets pt_cdt_serialize retry with a larger buffer.
 */
static int
pt_cdt_put_node_header (PARSER_CONTEXT * parser, OR_BUF * buf, PT_NODE * node, int tag, int code, int qualifier,
			int node_flags, PT_VOLATILITY volatility, int si_requirement)
{
  TP_DOMAIN *domain;
  int rc;

  domain = pt_cdt_canonical_domain (pt_xasl_node_to_domain (parser, node));
  if (domain == NULL)
    {
      /* an admissible node is type-checked; without a result domain the tree
       * cannot be serialized faithfully (or_put_domain cannot take NULL) */
      return ER_FAILED;
    }

  /* everything written below plus the arity int the caller writes right
   * after this header */
  int header_ints_size = 6 * OR_INT_SIZE;	/* tag, code, qualifier, node_flags, volatility, si_requirement */
  int aligned_domain_size = DB_ALIGN (or_packed_domain_size (domain, 0), INT_ALIGNMENT);
  int arity_size = OR_INT_SIZE;

  if (buf->ptr + header_ints_size + aligned_domain_size + arity_size > buf->endptr)
    {
      return ER_TF_BUFFER_OVERFLOW;
    }

  or_put_int (buf, tag);
  or_put_int (buf, code);
  or_put_int (buf, qualifier);
  or_put_int (buf, node_flags);
  or_put_int (buf, (int) volatility);
  or_put_int (buf, si_requirement);
  rc = or_put_domain (buf, domain, 0, 0);
  if (rc == NO_ERROR)
    {
      rc = or_put_align32 (buf);
    }
  return rc;
}

static int
pt_cdt_put_node (PARSER_CONTEXT * parser, OR_BUF * buf, PT_NODE * node)
{
  int rc = NO_ERROR;
  int arity, i;
  int node_flags;
  PT_NODE *args[3] = { NULL, NULL, NULL };
  PT_NODE *arg;

  if (node == NULL)
    {
      return ER_FAILED;
    }

  switch (node->node_type)
    {
    case PT_VALUE:
      {
	DB_VALUE *db_value = pt_value_to_db (parser, node);

	if (db_value == NULL)
	  {
	    return ER_FAILED;
	  }

	/* pre-check the space: see pt_cdt_put_node_header.  or_packed_value_size
	 * is the exact pair of or_put_value and already includes the trailing
	 * pad up to a 4-byte boundary. */
	int tag_size = OR_INT_SIZE;
	int packed_value_size = or_packed_value_size (db_value, 1, 1, 0);

	if (buf->ptr + tag_size + packed_value_size > buf->endptr)
	  {
	    return ER_TF_BUFFER_OVERFLOW;
	  }

	or_put_int (buf, PT_CDT_TAG_VALUE);
	rc = or_put_value (buf, db_value, 1, 1, 0);
	if (rc == NO_ERROR)
	  {
	    or_put_align32 (buf);
	  }
	return rc;
      }

    case PT_EXPR:
      if (node->info.expr.op == PT_FUNCTION_HOLDER)
	{
	  /* transparent wrapper of a PT_FUNCTION */
	  return pt_cdt_put_node (parser, buf, node->info.expr.arg1);
	}

      node_flags = node->info.expr.continued_case ? PT_CDT_NODE_CONTINUED_CASE : 0;
      /* FIELD, the only operator that makes a CAST non-failing whatever the parameter, is not admissible.  A restored
       * CAST keeps its mark in a session that has the parameter off. */
      if (node->info.expr.op == PT_CAST
	  && (PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_NOFAIL) || node->flag.nofail_by_param))
	{
	  node_flags |= PT_CDT_NODE_NOFAIL_BY_PARAM;
	}
      rc = pt_cdt_put_node_header (parser, buf, node, PT_CDT_TAG_OP, (int) node->info.expr.op,
				   (int) node->info.expr.qualifier, node_flags, node->info.expr.expr_volatility,
				   node->info.expr.expr_si_requirement);
      if (rc != NO_ERROR)
	{
	  return rc;
	}

      args[0] = node->info.expr.arg1;
      args[1] = node->info.expr.arg2;
      args[2] = node->info.expr.arg3;
      arity = (args[0] != NULL) + (args[1] != NULL) + (args[2] != NULL);

      /* operand positions must form a prefix so they restore positionally */
      if ((args[1] != NULL && args[0] == NULL) || (args[2] != NULL && args[1] == NULL))
	{
	  return ER_FAILED;
	}

      or_put_int (buf, arity);
      for (i = 0; i < arity && rc == NO_ERROR; i++)
	{
	  rc = pt_cdt_put_node (parser, buf, args[i]);
	}
      return rc;

    case PT_FUNCTION:
      rc = pt_cdt_put_node_header (parser, buf, node, PT_CDT_TAG_FUNC, (int) node->info.function.function_type, 0, 0,
				   node->info.function.expr_volatility, node->info.function.expr_si_requirement);
      if (rc != NO_ERROR)
	{
	  return rc;
	}

      arity = pt_length_of_list (node->info.function.arg_list);
      or_put_int (buf, arity);
      for (arg = node->info.function.arg_list; arg != NULL && rc == NO_ERROR; arg = arg->next)
	{
	  rc = pt_cdt_put_node (parser, buf, arg);
	}
      return rc;

    default:
      /* admissibility leaves only VALUE/OP nodes in a DEFAULT expression */
      return ER_FAILED;
    }
}

static int
pt_cdt_serialize (PARSER_CONTEXT * parser, PT_NODE * expr, char **stream, int *stream_size)
{
  size_t buf_size = 4096;
  const size_t max_size = 1024 * 1024;
  char *data = NULL;
  OR_BUF buf;
  int rc;
  PT_VOLATILITY volatility;
  PT_NODE *unclassified_node = NULL;

  assert (parser != NULL && expr != NULL && stream != NULL && stream_size != NULL);

  *stream = NULL;
  *stream_size = 0;

  volatility = pt_get_expr_tree_volatility (expr, &unclassified_node);
  if (!PT_VOLATILITY_IS_RESIDUAL (volatility))
    {
      /* only a residual DEFAULT is stored as a tree */
      assert (false);
      return ER_FAILED;
    }

  /* the stream is small by design; grow geometrically on overflow */
  for (; buf_size <= max_size; buf_size *= 2)
    {
      data = (char *) malloc (buf_size);
      if (data == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, buf_size);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      or_init (&buf, data, buf_size);
      rc = or_put_byte (&buf, PT_CDT_VERSION);
      if (rc == NO_ERROR)
	{
	  rc = or_put_align32 (&buf);
	}
      if (rc == NO_ERROR)
	{
	  rc = or_put_int (&buf, (int) volatility);
	}
      if (rc == NO_ERROR)
	{
	  rc = or_put_int (&buf, pt_get_expr_tree_si_requirement (expr));
	}
      if (rc == NO_ERROR)
	{
	  rc = pt_cdt_put_node (parser, &buf, expr);
	}

      if (rc == NO_ERROR)
	{
	  /* the over-allocation is not worth reclaiming: the caller frees the
	   * stream as soon as it is copied into a catalog property */
	  *stream = data;
	  *stream_size = CAST_BUFLEN (buf.ptr - buf.buffer);
	  return NO_ERROR;
	}

      free_and_init (data);
      if (rc != ER_TF_BUFFER_OVERFLOW)
	{
	  return rc;
	}
    }

  return ER_TF_BUFFER_OVERFLOW;
}

/*
 * pt_compact_default_tree_to_stream () - serializes a residual DEFAULT
 *	expression into its Compact DEFAULT Tree stream
 *   return: NO_ERROR or error code
 *   parser(in): parser context
 *   expr(in): the residual DEFAULT expression
 *   stream(out): malloc'ed stream (caller frees)
 *   stream_size(out): stream size in bytes
 */
int
pt_compact_default_tree_to_stream (PARSER_CONTEXT * parser, PT_NODE * expr, char **stream, int *stream_size)
{
  int error = pt_cdt_serialize (parser, expr, stream, stream_size);

#if !defined (NDEBUG)
  if (error == NO_ERROR)
    {
      /* format invariant: rehydrating and re-serializing must reproduce the
       * identical stream */
      PT_NODE *rehydrated = pt_compact_default_tree_from_stream (parser, *stream, *stream_size);
      char *verify_stream = NULL;
      int verify_size = 0;
      int rc;

      assert (rehydrated != NULL);
      if (rehydrated != NULL)
	{
	  rc = pt_cdt_serialize (parser, rehydrated, &verify_stream, &verify_size);
	  assert (rc == NO_ERROR && verify_size == *stream_size && memcmp (verify_stream, *stream, verify_size) == 0);
	  free_and_init (verify_stream);
	  parser_free_tree (parser, rehydrated);
	}
    }
#endif

  return error;
}

/* A stored tree keeps these codes as numbers, so a code inserted before the last one would make an existing tree
 * read as another operator. Add a new code at the end, and move the check here to it. */
static_assert (PT_CFILE_TO_CLOB == 700, "PT_OP_TYPE order changed: add a new code right before PT_LAST_OPCODE");
static_assert (PT_PERCENTILE_DISC == 976, "FUNC_CODE order changed: add a new code right before PT_LAST_FUNC_CODE");
static_assert (PT_PLCSQL_BLOCK == 3144, "PT_MISC_TYPE order changed: add a new value at the end");

/*
 * pt_cdt_data_type_from_domain () - the data type node of a restored node's result domain
 *   return: data type node, or NULL
 *   domain(in): the stored result domain
 *
 * A BLOB or CLOB domain holds a precision, a codeset and a collation as VARBIT and VARCHAR do, but
 * pt_domain_to_data_type keeps none of them for it: take them from the domain, so the restored node has the
 * domain that was stored.
 */
static PT_NODE *
pt_cdt_data_type_from_domain (PARSER_CONTEXT * parser, TP_DOMAIN * domain)
{
  PT_NODE *data_type = pt_domain_to_data_type (parser, domain);

  if (data_type != NULL && (TP_DOMAIN_TYPE (domain) == DB_TYPE_BLOB || TP_DOMAIN_TYPE (domain) == DB_TYPE_CLOB))
    {
      data_type->info.data_type.precision = db_domain_precision (domain);
      data_type->info.data_type.units = db_domain_codeset (domain);
      data_type->info.data_type.collation_id = db_domain_collation_id (domain);
      data_type->info.data_type.collation_flag = domain->collation_flag;
    }

  return data_type;
}

static PT_NODE *
pt_cdt_get_node (PARSER_CONTEXT * parser, OR_BUF * buf)
{
  int rc = NO_ERROR;
  int tag, code, qualifier, node_flags = 0, volatility = PT_VOLATILITY_UNSET, si_requirement = PT_SI_NONE;
  int arity, i;
  int is_null = 0;
  TP_DOMAIN *domain = NULL;
  PT_NODE *node = NULL;
  PT_NODE *args[3] = { NULL, NULL, NULL };
  PT_NODE *arg_list = NULL;

  tag = or_get_int (buf, &rc);
  if (rc != NO_ERROR)
    {
      return NULL;
    }

  if (tag == PT_CDT_TAG_VALUE)
    {
      DB_VALUE db_value;

      db_make_null (&db_value);
      if (or_get_value (buf, &db_value, NULL, -1, true) != NO_ERROR)
	{
	  return NULL;
	}
      if (or_get_align32 (buf) != NO_ERROR)
	{
	  pr_clear_value (&db_value);
	  return NULL;
	}
      node = pt_dbval_to_value (parser, &db_value);
      pr_clear_value (&db_value);
      return node;
    }

  if (tag != PT_CDT_TAG_OP && tag != PT_CDT_TAG_FUNC)
    {
      return NULL;
    }

  code = or_get_int (buf, &rc);
  if (rc == NO_ERROR)
    {
      qualifier = or_get_int (buf, &rc);
    }
  if (rc == NO_ERROR)
    {
      node_flags = or_get_int (buf, &rc);
    }
  if (rc == NO_ERROR)
    {
      volatility = or_get_int (buf, &rc);
    }
  if (rc == NO_ERROR)
    {
      si_requirement = or_get_int (buf, &rc);
    }
  if (rc != NO_ERROR || volatility < PT_VOLATILITY_UNSET || volatility > PT_VOLATILITY_VOLATILE)
    {
      return NULL;
    }

  domain = or_get_domain (buf, NULL, &is_null);
  if (!is_null && domain == NULL)
    {
      return NULL;
    }
  if (or_get_align32 (buf) != NO_ERROR)
    {
      return NULL;
    }

  /* a code outside its enumeration is a damaged stream, or one written by a build whose enumeration differs */
  if ((tag == PT_CDT_TAG_OP && (code < PT_AND || code >= PT_LAST_OPCODE))
      || (tag == PT_CDT_TAG_FUNC && (code < PT_MIN || code >= PT_LAST_FUNC_CODE)))
    {
      return NULL;
    }

  /* so is a node flag this build does not know, or one on a node it does not apply to */
  if ((node_flags & ~PT_CDT_NODE_FLAGS) != 0 || (tag == PT_CDT_TAG_FUNC && node_flags != 0)
      || ((node_flags & PT_CDT_NODE_NOFAIL_BY_PARAM) != 0 && code != PT_CAST))
    {
      return NULL;
    }

  arity = or_get_int (buf, &rc);
  if (rc != NO_ERROR || arity < 0 || (tag == PT_CDT_TAG_OP && arity > 3))
    {
      return NULL;
    }

  if (tag == PT_CDT_TAG_OP)
    {
      for (i = 0; i < arity; i++)
	{
	  args[i] = pt_cdt_get_node (parser, buf);
	  if (args[i] == NULL)
	    {
	      goto fail;
	    }
	}

      node = parser_new_node (parser, PT_EXPR);
      if (node == NULL)
	{
	  goto fail;
	}
      node->info.expr.op = (PT_OP_TYPE) code;
      node->info.expr.qualifier = (PT_MISC_TYPE) qualifier;
      node->info.expr.continued_case = (node_flags & PT_CDT_NODE_CONTINUED_CASE) ? 1 : 0;
      if (node_flags & PT_CDT_NODE_NOFAIL_BY_PARAM)
	{
	  /* as for a CAST type checking makes in a statement of this session */
	  node->flag.nofail_by_param = 1;
	  if (prm_get_bool_value (PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS))
	    {
	      PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_CAST_NOFAIL);
	    }
	}
      node->info.expr.expr_volatility = (PT_VOLATILITY) volatility;
      node->info.expr.expr_si_requirement = si_requirement;
      node->info.expr.arg1 = args[0];
      node->info.expr.arg2 = args[1];
      node->info.expr.arg3 = args[2];
    }
  else
    {
      PT_NODE *arg;

      for (i = 0; i < arity; i++)
	{
	  arg = pt_cdt_get_node (parser, buf);
	  if (arg == NULL)
	    {
	      goto fail;
	    }
	  arg_list = parser_append_node (arg, arg_list);
	}

      node = parser_new_node (parser, PT_FUNCTION);
      if (node == NULL)
	{
	  goto fail;
	}
      node->info.function.function_type = (FUNC_CODE) code;
      node->info.function.expr_volatility = (PT_VOLATILITY) volatility;
      node->info.function.expr_si_requirement = si_requirement;
      node->info.function.arg_list = arg_list;
    }

  if (domain != NULL)
    {
      node->type_enum = pt_db_to_type_enum (TP_DOMAIN_TYPE (domain));
      node->data_type = pt_cdt_data_type_from_domain (parser, domain);

      /* PT_CAST keeps its target type in cast_type, which is not serialized on its own; for a cast the
       * result domain IS the target, so restore cast_type from it (type checking rejects a cast_type-less
       * PT_CAST: "'cast' operator is not defined on ...") */
      if (node->node_type == PT_EXPR && node->info.expr.op == PT_CAST)
	{
	  node->info.expr.cast_type = pt_cdt_data_type_from_domain (parser, domain);
	}
    }

  /* a rehydrated residual is Stable by construction (the Immutable parts were folded at DDL time);
   * generic constant folding must not freeze it when the rehydrated tree is grafted into a statement
   * (Default Reference), so its evaluation stays at execution time */
  node->flag.do_not_fold = 1;

  if (tag == PT_CDT_TAG_FUNC)
    {
      /* the parser never leaves a PT_FUNCTION bare: a function call is held by a PT_FUNCTION_HOLDER expression,
       * which evaluation and printing expect.  The stream stores the function without it, so put it back. */
      PT_NODE *holder = pt_expression_1 (parser, PT_FUNCTION_HOLDER, node);

      if (holder == NULL)
	{
	  goto fail;
	}
      holder->type_enum = node->type_enum;
      holder->data_type = parser_copy_tree (parser, node->data_type);
      holder->flag.do_not_fold = 1;
      node = holder;
    }

  return node;

fail:
  /* nothing registers a tree that failed to restore, so give back the values of what it has restored */
  if (node != NULL)
    {
      parser_free_tree (parser, node);
    }
  else
    {
      for (i = 0; i < 3; i++)
	{
	  parser_free_tree (parser, args[i]);
	}
      parser_free_tree (parser, arg_list);
    }
  return NULL;
}

/*
 * pt_cdt_get_head () - reads the head of a Compact DEFAULT Tree stream, leaving the buffer at the root node
 *   return: NO_ERROR, or ER_FAILED for a stream this build does not read (no error is set)
 *   buf(in/out): buffer at the start of the stream
 *   volatility(out): volatility of the whole tree
 *   si_requirement(out): SI requirement of the whole tree
 */
static int
pt_cdt_get_head (OR_BUF * buf, PT_VOLATILITY * volatility, int *si_requirement)
{
  int rc = NO_ERROR;
  int version, vol = PT_VOLATILITY_UNSET, si = PT_SI_NONE;

  version = or_get_byte (buf, &rc);
  if (rc != NO_ERROR || version != PT_CDT_VERSION || or_get_align32 (buf) != NO_ERROR)
    {
      return ER_FAILED;
    }

  vol = or_get_int (buf, &rc);
  if (rc == NO_ERROR)
    {
      si = or_get_int (buf, &rc);
    }
  /* only a residual DEFAULT is stored as a tree */
  if (rc != NO_ERROR || (vol != PT_VOLATILITY_STABLE && vol != PT_VOLATILITY_VOLATILE)
      || (si & ~PT_SI_SYS_DATETIME) != 0)
    {
      return ER_FAILED;
    }

  *volatility = (PT_VOLATILITY) vol;
  *si_requirement = si;
  return NO_ERROR;
}

/*
 * pt_compact_default_tree_properties () - the evaluation properties of a whole residual DEFAULT, read from the
 *	head of its Compact DEFAULT Tree stream without rehydrating the tree
 *   return: NO_ERROR, or ER_FAILED for a stream this build does not read (no error is set)
 *   stream(in): serialized Compact DEFAULT Tree
 *   stream_size(in): stream size in bytes
 *   volatility(out): STABLE or VOLATILE; may be NULL
 *   si_requirement(out): PT_SI_REQUIREMENT bits; may be NULL
 */
int
pt_compact_default_tree_properties (const char *stream, int stream_size, PT_VOLATILITY * volatility,
				    int *si_requirement)
{
  OR_BUF buf;
  PT_VOLATILITY head_volatility;
  int head_si_requirement;

  assert (stream != NULL && stream_size > 0);

  or_init (&buf, CONST_CAST (char *, stream), stream_size);
  if (pt_cdt_get_head (&buf, &head_volatility, &head_si_requirement) != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (volatility != NULL)
    {
      *volatility = head_volatility;
    }
  if (si_requirement != NULL)
    {
      *si_requirement = head_si_requirement;
    }
  return NO_ERROR;
}

/*
 * pt_compact_default_tree_from_stream () - rehydrates a Compact DEFAULT Tree
 *	stream into a PT_NODE expression (types set from the stored domains)
 *   return: the rehydrated expression or NULL on failure
 *   parser(in): parser context
 *   stream(in): serialized Compact DEFAULT Tree
 *   stream_size(in): stream size in bytes
 */
PT_NODE *
pt_compact_default_tree_from_stream (PARSER_CONTEXT * parser, const char *stream, int stream_size)
{
  OR_BUF buf;
  PT_NODE *tree;
  PT_VOLATILITY volatility;
  int si_requirement;

  assert (parser != NULL && stream != NULL && stream_size > 0);

  or_init (&buf, CONST_CAST (char *, stream), stream_size);

  if (pt_cdt_get_head (&buf, &volatility, &si_requirement) != NO_ERROR)
    {
      return NULL;
    }

  tree = pt_cdt_get_node (parser, &buf);
#if !defined (NDEBUG)
  if (tree != NULL)
    {
      PT_NODE *unclassified_node = NULL;

      /* the head is what the nodes combine to */
      assert (volatility == pt_get_expr_tree_volatility (tree, &unclassified_node));
      assert (si_requirement == pt_get_expr_tree_si_requirement (tree));
    }
#endif
  return tree;
}

/*
 * CDT registry: the Compact DEFAULT Trees a parser has rehydrated, one per attribute.
 *
 * Each attribute's stream is decoded once per parser (once per compile, once per
 * prepare) and the same tree is handed to every reader in the statement: the Default
 * References, the DEFAULT slots and the Local Evaluation CDT_EVAL_SET.
 * Entries, stream copies and tree nodes are parser memory and go with the parser.
 * Only the DB_VALUEs inside the PT_VALUE nodes need a walk, pt_cdt_registry_free.
 *
 * Callers treat a tree as shared and read-only: walk it, evaluate it, or take a
 * parser_copy_tree of their own. Never mutate or free it.
 *
 * An entry is keyed on (class, id) and validated against a parser-owned copy of the
 * stream bytes: the attribute's own buffer belongs to the workspace and can be freed,
 * and its address reused, while a prepared statement's parser lives on. A re-fetched
 * attribute with a new stream gets a new entry prepended in front of the stale one,
 * so the lookup finds the newest tree, a pass still holding the old one stays valid,
 * and the free walk reaches both.
 */
struct pt_cdt_registry_entry
{
  struct pt_cdt_registry_entry *next;
  MOP class_mop;		/* att->class_mop */
  int att_id;			/* att->id */
  const char *stream;		/* parser-owned copy of the stream the tree was decoded from (content check) */
  int stream_size;
  PT_NODE *tree;		/* the shared rehydrated tree */
  PT_VOLATILITY volatility;	/* volatility of tree, from the head of the stream */
};

/*
 * pt_cdt_registry_tree () - the rehydrated Compact DEFAULT Tree of a residual
 *	DEFAULT attribute, decoded once per parser and shared afterwards (see the
 *	registry note above).  The caller must not mutate or free the returned tree.
 *   return: shared tree, or NULL. An attribute with no residual DEFAULT leaves the error
 *	state untouched (the probe answer); any other NULL leaves an error set.
 *   parser(in): parser context owning the registry and the tree
 *   att(in): attribute
 *   volatility(out): effective volatility of the tree; may be NULL
 */
PT_NODE *
pt_cdt_registry_tree (PARSER_CONTEXT * parser, const SM_ATTRIBUTE * att, PT_VOLATILITY * volatility)
{
  struct pt_cdt_registry_entry *entry;
  const DB_DEFAULT_EXPR *default_expr;
  PT_NODE *tree;
  PT_VOLATILITY head_volatility = PT_VOLATILITY_UNSET;
  char *stream_copy;

  assert (parser != NULL && att != NULL);

  default_expr = &att->default_value.default_expr;
  if (!DB_IS_RESIDUAL_DEFAULT_EXPR (default_expr))
    {
      return NULL;
    }

  for (entry = parser->cdt_registry; entry != NULL; entry = entry->next)
    {
      if (entry->class_mop == att->class_mop && entry->att_id == att->id)
	{
	  /* the newest entry of this attribute: the list is prepended to, so the lookup stops at it */
	  break;
	}
    }

  if (entry != NULL && entry->stream_size == default_expr->default_expr_tree_stream_size
      && memcmp (entry->stream, default_expr->default_expr_tree_stream, entry->stream_size) == 0)
    {
      if (volatility != NULL)
	{
	  *volatility = entry->volatility;
	}
      return entry->tree;
    }

  tree = pt_compact_default_tree_from_stream (parser, default_expr->default_expr_tree_stream,
					      default_expr->default_expr_tree_stream_size);
  if (tree == NULL)
    {
      /* a stored stream this build cannot restore, unless an allocation under the reader failed, whose own
       * report stands. The failure is never registered: the next reader of the same attribute decodes again
       * and diagnoses again. */
      if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SM_INVALID_DEFAULT_EXPR_STREAM, 1, att->header.name);
	}
      return NULL;
    }

  /* the copy of the stream this tree was decoded from, in parser memory (see the registry note) */
  stream_copy = (char *) parser_alloc (parser, default_expr->default_expr_tree_stream_size);
  if (stream_copy == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) default_expr->default_expr_tree_stream_size);
      parser_free_tree (parser, tree);
      return NULL;
    }
  memcpy (stream_copy, default_expr->default_expr_tree_stream, default_expr->default_expr_tree_stream_size);

  /* a new entry even when one was found: the entry found carries a stream this attribute no longer has
   * (an ALTER), and its tree may still be held by a pass of this statement, so it is shadowed by the entry
   * prepended here rather than overwritten (see the registry note) */
  entry = (struct pt_cdt_registry_entry *) parser_alloc (parser, sizeof (*entry));
  if (entry == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*entry));
      parser_free_tree (parser, tree);
      return NULL;
    }
  entry->class_mop = att->class_mop;
  entry->att_id = att->id;
  entry->stream = stream_copy;
  entry->stream_size = default_expr->default_expr_tree_stream_size;
  entry->tree = tree;
  (void) pt_compact_default_tree_properties (default_expr->default_expr_tree_stream,
					     default_expr->default_expr_tree_stream_size, &head_volatility, NULL);
  entry->volatility = head_volatility;
  entry->next = parser->cdt_registry;
  parser->cdt_registry = entry;

  if (volatility != NULL)
    {
      *volatility = entry->volatility;
    }
  return tree;
}

/*
 * pt_cdt_registry_tree_copy () - a private copy of the registry tree of a residual DEFAULT (pt_cdt_registry_tree)
 *	for a caller that folds or releases it; a failure the registry reported is carried into the parser's
 *	error channel.  The copy is marked is_restored_default, so the statement it is grafted into does not
 *	type check it again in its own session.
 *   return: the copy, or NULL on error
 *   parser(in): parser context
 *   att(in): attribute with a residual DEFAULT
 *   err_node(in): node the error is reported on; may be NULL
 *   volatility(out): effective volatility of the tree; may be NULL
 */
PT_NODE *
pt_cdt_registry_tree_copy (PARSER_CONTEXT * parser, const SM_ATTRIBUTE * att, PT_NODE * err_node,
			   PT_VOLATILITY * volatility)
{
  PT_NODE *shared, *copy;

  shared = pt_cdt_registry_tree (parser, att, volatility);
  if (shared == NULL)
    {
      /* the registry diagnosed the failure where it happened */
      assert (er_errid () != NO_ERROR);
      if (!pt_has_error (parser) && er_errid () != NO_ERROR)
	{
	  PT_ERRORc (parser, err_node, er_msg ());
	}
      return NULL;
    }

  copy = parser_copy_tree (parser, shared);
  if (copy == NULL)
    {
      PT_ERRORm (parser, err_node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return NULL;
    }
  copy->flag.is_restored_default = 1;
  return copy;
}

/*
 * pt_cdt_registry_free () - parser_free_tree every registry tree, giving back the DB_VALUEs
 *	inside its PT_VALUE nodes (see the registry note).  Called by parser_free_parser before
 *	the node and string blocks are released.
 *   return: void
 *   parser(in/out): parser context owning the registry
 */
void
pt_cdt_registry_free (PARSER_CONTEXT * parser)
{
  struct pt_cdt_registry_entry *entry;

  assert (parser != NULL);

  for (entry = parser->cdt_registry; entry != NULL; entry = entry->next)
    {
      if (entry->tree != NULL)
	{
	  parser_free_tree (parser, entry->tree);
	  entry->tree = NULL;
	}
    }
  parser->cdt_registry = NULL;
}

/*
 * pt_omits_client_default () - whether an INSERT into a class leaves out a column whose residual DEFAULT compiles
 *	a client value (pt_expr_tree_reads_client_value) into its DEFAULT slot
 *   return: true if so
 *   parser(in): parser context
 *   class_obj(in): the class inserted into
 *   attrs(in): the columns the INSERT lists
 */
static bool
pt_omits_client_default (PARSER_CONTEXT * parser, DB_OBJECT * class_obj, PT_NODE * attrs)
{
  SM_CLASS *smclass = NULL;
  SM_ATTRIBUTE *att;
  PT_NODE *attr, *tree;

  if (class_obj == NULL || au_fetch_class_force (class_obj, &smclass, AU_FETCH_READ) != NO_ERROR)
    {
      /* the statement has resolved this class already; let the XASL generation report the failure */
      return false;
    }

  for (att = smclass->attributes; att != NULL; att = (SM_ATTRIBUTE *) att->header.next)
    {
      if (!DB_IS_RESIDUAL_DEFAULT_EXPR (&att->default_value.default_expr))
	{
	  continue;
	}

      /* the columns left out are those pt_find_omitted_default_expr gives the slots */
      for (attr = attrs; attr != NULL; attr = attr->next)
	{
	  if (!pt_str_compare (pt_get_name (attr), att->header.name, CASE_INSENSITIVE))
	    {
	      break;
	    }
	}
      if (attr != NULL)
	{
	  continue;
	}

      tree = pt_cdt_registry_tree (parser, att, NULL);
      if (tree == NULL)
	{
	  /* a failure here is reported when the XASL is generated */
	  return true;
	}
      if (pt_expr_tree_reads_client_value (parser, tree))
	{
	  return true;
	}
    }

  return false;
}

/*
 * pt_find_omitted_client_default () - parser_walk_tree callback of pt_omitted_defaults_read_client
 */
static PT_NODE *
pt_find_omitted_client_default (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;
  PT_NODE *spec = NULL, *attrs = NULL;

  if (node->node_type == PT_INSERT)
    {
      spec = node->info.insert.spec;
      attrs = node->info.insert.attr_list;
    }
  else if (node->node_type == PT_MERGE && node->info.merge.insert.value_clauses != NULL)
    {
      spec = node->info.merge.into;
      attrs = node->info.merge.insert.attr_list;
    }

  if (spec != NULL && spec->info.spec.flat_entity_list != NULL
      && pt_omits_client_default (parser, spec->info.spec.flat_entity_list->info.name.db_object, attrs))
    {
      *found = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * pt_omitted_defaults_read_client () - whether an INSERT or MERGE of a statement, a nested one included, leaves
 *	out a column whose residual DEFAULT compiles a client value: its DEFAULT slot holds that value, which the
 *	statement text does not show, so the XASL cache key must carry it
 *   return: true if so
 *   parser(in): parser context
 *   statement(in): the statement, after its views are translated
 */
bool
pt_omitted_defaults_read_client (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  bool found = false;

  (void) parser_walk_tree (parser, statement, pt_find_omitted_client_default, &found, NULL, NULL);
  return found;
}

/*
 * pt_own_default_tree () - the residual DEFAULT tree an INSERT value grafted as the DEFAULT of its own column
 *	(is_own_default): the DEFAULT keyword, or DEFAULT (c) in the place of c
 *   return: the tree, or NULL if the value is not such a DEFAULT or its DEFAULT is a constant
 *   value(in): an INSERT value
 *
 * The DEFAULT reference and the coercion of the INSERT value may wrap the tree in casts for the column, and only
 * the outermost node of the reference is marked is_own_default.  The tree itself may be a cast the DEFAULT holds.
 */
PT_NODE *
pt_own_default_tree (PT_NODE * value)
{
  PT_NODE *tree;
  bool is_own_default = false;

  for (tree = value; tree != NULL; tree = tree->info.expr.arg1)
    {
      is_own_default = is_own_default || tree->flag.is_own_default;
      if (tree->flag.is_restored_default)
	{
	  return is_own_default ? tree : NULL;
	}
      if (tree->node_type != PT_EXPR || tree->info.expr.op != PT_CAST)
	{
	  return NULL;
	}
    }

  return NULL;
}

/*
 * pt_has_name_oid () - Check whether the node is oid name
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
PT_NODE *
pt_has_name_oid (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *has_name_oid = (bool *) arg;

  switch (node->node_type)
    {
    case PT_NAME:
      if (PT_IS_OID_NAME (node))
	{
	  *has_name_oid = true;
	  *continue_walk = PT_STOP_WALK;
	}
      break;

    case PT_DATA_TYPE:
      if (node->type_enum == PT_TYPE_OBJECT)
	{
	  *has_name_oid = true;
	  *continue_walk = PT_STOP_WALK;
	}
      break;

    default:
      break;
    }

  return node;
}

PT_NODE *
pt_set_user_specified_name (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  const char *dot = NULL;
  const char *original_name = NULL;
  const char *resolved_name = NULL;
  char downcase_resolved_name[DB_MAX_USER_LENGTH] = { '\0' };
  const char *user_specified_name = NULL;

  assert (continue_walk != NULL);

  if (parser == NULL || node == NULL)
    {
      PT_ERROR (parser, node, "Invalid arguments.");
      return NULL;
    }

  if (pt_has_error (parser))
    {
      return node;
    }

  switch (node->node_type)
    {
    case PT_NAME:
      if (PT_NAME_INFO_IS_FLAGED (node, PT_NAME_INFO_USER_SPECIFIED) || node->info.name.meta_class == PT_META_CLASS)
	{
	  original_name = node->info.name.original;
	  resolved_name = node->info.name.resolved;
	}
      else
	{
	  return node;
	}
      break;
    case PT_EXPR:
      if (PT_IS_SERIAL (node->info.expr.op))
	{
	  if (PT_IS_DOT_NODE (node->info.expr.arg1)
	      && PT_IS_NAME_NODE (node->info.expr.arg1->info.dot.arg1)
	      && PT_IS_NAME_NODE (node->info.expr.arg1->info.dot.arg2))
	    {
	      PT_NODE *owner = node->info.expr.arg1->info.dot.arg1;
	      PT_NODE *name = node->info.expr.arg1->info.dot.arg2;

	      original_name = name->info.name.original;
	      resolved_name = owner->info.name.original;
	    }
	  else if (PT_IS_NAME_NODE (node->info.expr.arg1))
	    {
	      PT_NODE *name = node->info.expr.arg1;

	      original_name = name->info.name.original;
	      resolved_name = name->info.name.resolved;
	    }
	  else
	    {
	      return node;
	    }
	}
      else
	{
	  return node;
	}
      break;
    case PT_ALTER_SYNONYM:
      {
	const char *synonym_owner_name = NULL;

	assert (PT_SYNONYM_NAME (node) != NULL);

	synonym_owner_name = pt_get_qualifier_name (parser, PT_SYNONYM_NAME (node));
	assert (synonym_owner_name != NULL);
	PT_SYNONYM_OWNER_NAME (node) = pt_name (parser, synonym_owner_name);

	/* If only the comment is changed, PT_SYNONYM_TARGET_NAME (node) can be NULL. */
	if (PT_SYNONYM_TARGET_NAME (node) != NULL)
	  {
	    const char *target_owner_name = NULL;

	    if (PT_SYNONYM_IS_DBLINKED (node))
	      {
		target_owner_name = synonym_owner_name;
	      }
	    else
	      {
		target_owner_name = pt_get_qualifier_name (parser, PT_SYNONYM_TARGET_NAME (node));
	      }

	    /* When processing PT_NAME, resolved_name is prefixed to original_name.
	     * If original_name is the name of a system class/vclass, resolved_name is not prefixed to original_name. */
	    if (target_owner_name == NULL
		&& sm_check_system_class_by_name (PT_NAME_ORIGINAL (PT_SYNONYM_TARGET_NAME (node))) == true)
	      {
		PT_SYNONYM_TARGET_OWNER_NAME (node) = pt_name (parser, "dba");
	      }
	    else
	      {
		assert (target_owner_name != NULL);
		PT_SYNONYM_TARGET_OWNER_NAME (node) = pt_name (parser, target_owner_name);
	      }
	  }

	return node;
      }
      // break;
    case PT_CREATE_SYNONYM:
      {
	const char *synonym_owner_name = NULL;
	const char *target_owner_name = NULL;

	assert (PT_SYNONYM_NAME (node) != NULL);
	assert (PT_SYNONYM_TARGET_NAME (node) != NULL);

	synonym_owner_name = pt_get_qualifier_name (parser, PT_SYNONYM_NAME (node));
	assert (synonym_owner_name != NULL);
	PT_SYNONYM_OWNER_NAME (node) = pt_name (parser, synonym_owner_name);

	if (PT_SYNONYM_IS_DBLINKED (node))
	  {
	    target_owner_name = synonym_owner_name;
	  }
	else
	  {
	    target_owner_name = pt_get_qualifier_name (parser, PT_SYNONYM_TARGET_NAME (node));
	  }

	/* When processing PT_NAME, resolved_name is prefixed to original_name.
	 * If original_name is the name of a system class/vclass, resolved_name is not prefixed to original_name. */
	if (target_owner_name == NULL
	    && sm_check_system_class_by_name (PT_NAME_ORIGINAL (PT_SYNONYM_TARGET_NAME (node))) == true)
	  {
	    PT_SYNONYM_TARGET_OWNER_NAME (node) = pt_name (parser, "dba");
	  }
	else
	  {
	    assert (target_owner_name != NULL);
	    PT_SYNONYM_TARGET_OWNER_NAME (node) = pt_name (parser, target_owner_name);
	  }

	return node;
      }
      // break;
    case PT_DROP_SYNONYM:
      {
	const char *synonym_owner_name = NULL;

	assert (PT_SYNONYM_NAME (node) != NULL);

	synonym_owner_name = pt_get_qualifier_name (parser, PT_SYNONYM_NAME (node));
	assert (synonym_owner_name != NULL);
	PT_SYNONYM_OWNER_NAME (node) = pt_name (parser, synonym_owner_name);

	return node;
      }
      // break;
    case PT_RENAME_SYNONYM:
      {
	const char *old_synonym_owner_name = NULL;
	const char *new_synonym_owner_name = NULL;

	assert (PT_SYNONYM_OLD_NAME (node) != NULL);
	assert (PT_SYNONYM_NEW_NAME (node) != NULL);

	old_synonym_owner_name = pt_get_qualifier_name (parser, PT_SYNONYM_OLD_NAME (node));
	assert (old_synonym_owner_name != NULL);
	PT_SYNONYM_OLD_OWNER_NAME (node) = pt_name (parser, old_synonym_owner_name);

	new_synonym_owner_name = pt_get_qualifier_name (parser, PT_SYNONYM_NEW_NAME (node));
	assert (new_synonym_owner_name != NULL);
	PT_SYNONYM_NEW_OWNER_NAME (node) = pt_name (parser, new_synonym_owner_name);

	return node;
      }
      // break;
    case PT_CREATE_ENTITY:
      {
	if (sm_check_system_class_by_name (PT_NAME_ORIGINAL (PT_CREATE_ENTITY_NAME (node)))
	    && !sm_is_catcls_disabled ())
	  {
	    PT_ERROR (parser, node, "It is not allowed to create a table/view with a system table/view name.");
	    *continue_walk = PT_STOP_WALK;
	  }

	return node;
      }
      // break;
    case PT_RENAME:
      {
	if (sm_check_system_class_by_name (PT_NAME_ORIGINAL (PT_RENAME_NEW_NAME (node))) && !sm_is_catcls_disabled ())
	  {
	    PT_ERROR (parser, node, "It is not allowed to rename a table/view to a system table/view name.");
	    *continue_walk = PT_STOP_WALK;
	  }

	return node;
      }
      // break;
    default:
      return node;
    }

  // *INDENT-OFF*
  assert ((node->node_type == PT_NAME && (PT_NAME_INFO_IS_FLAGED (node, PT_NAME_INFO_USER_SPECIFIED) || node->info.name.meta_class == PT_META_CLASS))
          || (node->node_type == PT_EXPR && PT_IS_SERIAL (node->info.expr.op)));
  // *INDENT-ON*
  assert (original_name && original_name[0] != '\0');

  /* DBLink remote SQL: do not merge current schema into SERIAL names that were unqualified in SQL.
   * path_id_list (owner.serial.nextval) is PT_DOT_ without USER_SPECIFIED — still explicit; do not strip here.
   * object_name sets resolved (qualifier) but may not set USER_SPECIFIED — do not strip when resolved is set.
   * pt_compile/name binding has not run yet, so unqualified identifiers still have resolved == NULL. */
  if (parser->flag.dblink_skip_implicit_serial_qualifier && node->node_type == PT_EXPR
      && PT_IS_SERIAL (node->info.expr.op))
    {
      if (PT_IS_NAME_NODE (node->info.expr.arg1))
	{
	  PT_NODE *nm = node->info.expr.arg1;

	  if (!PT_NAME_INFO_IS_FLAGED (nm, PT_NAME_INFO_USER_SPECIFIED)
	      && (nm->info.name.resolved == NULL || nm->info.name.resolved[0] == '\0'))
	    {
	      nm->info.name.resolved = NULL;
	      return node;
	    }
	}
    }

  if (strchr (original_name, '.'))
    {
      /* It is already user_specified_name. */
      return node;
    }

  /* The name is stored in lower case, which can be longer than the name as typed. */
  if (intl_identifier_lower_string_size (original_name) >= DB_MAX_IDENTIFIER_LENGTH - DB_MAX_SCHEMA_LENGTH)
    {
      PT_ERRORf2 (parser, node,
		  "Object name [%s] not allowed. It cannot exceed %d bytes.",
		  pt_short_print (parser, node), (DB_MAX_IDENTIFIER_LENGTH - DB_MAX_USER_LENGTH) - 1);
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  /* In the system_class, user_specified_name does not include user_name.
   * So, info.name.original is different for each case below.
   *
   *    original_name        resolve_name        user_specified_name
   * -------------------------------------------------------------------------------
   * 1. common_class_name &&             NULL -> current_user_name.common_class_name
   * 2. common_class_name && common_user_name ->  common_user_name.common_class_name
   * 3. common_class_name &&    dba_user_name ->     dba_user_name.common_class_name
   * 4. system_class_name &&             NULL ->                   system_class_name
   * 5. system_class_name && common_user_name ->  common_user_name.system_class_name -> error
   * 6. system_class_name &&    dba_user_name ->     dba_user_name.system_class_name -> error
   * 
   * In case 5, raises an error to inform the user of an incorrect customization.
   */
  if (node->node_type == PT_NAME && sm_check_system_class_by_name (original_name))
    {
      /* In case 5, 6 */
      if (resolved_name != NULL)
	{
	  PT_ERROR (parser, node, "It is not allowed to specify an owner in the system class name.");
	  *continue_walk = PT_STOP_WALK;
	  return node;
	}

      /* resolved_name == NULL */

      /* Skip in case 4 */
      return node;
    }

  if (resolved_name == NULL || resolved_name[0] == '\0')
    {
      resolved_name = sc_current_schema_name ();
    }
  else if (intl_identifier_lower_string_size (resolved_name) >= DB_MAX_USER_LENGTH)
    {
      PT_ERRORf2 (parser, node,
		  "User name [%s] not allowed. It cannot exceed %d bytes.", resolved_name, DB_MAX_USER_LENGTH);
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  intl_identifier_lower (resolved_name, downcase_resolved_name);

  /* In case 1, 2, 3 */
  user_specified_name = pt_append_string (parser, downcase_resolved_name, ".");
  user_specified_name = pt_append_string (parser, user_specified_name, original_name);

  if (intl_identifier_lower_string_size (user_specified_name) >= DB_MAX_IDENTIFIER_LENGTH)
    {
      PT_ERRORf2 (parser, node,
		  "Object name [%s] not allowed. It cannot exceed %d bytes.",
		  user_specified_name, DB_MAX_IDENTIFIER_LENGTH - 1);
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  if (PT_IS_NAME_NODE (node))
    {
      node->info.name.original = user_specified_name;
      node->info.name.resolved = NULL;
    }
  else
    {
      assert (PT_IS_EXPR_NODE (node) && PT_IS_SERIAL (node->info.expr.op));

      if (PT_IS_DOT_NODE (node->info.expr.arg1))
	{
	  node->info.expr.arg1->info.dot.arg2->info.name.original = user_specified_name;
	  node->info.expr.arg1->info.dot.arg2->info.name.resolved = NULL;

	  parser_free_tree (parser, node->info.expr.arg1->info.dot.arg1);
	  node->info.expr.arg1 = node->info.expr.arg1->info.dot.arg2;
	}
      else
	{
	  assert (PT_IS_NAME_NODE (node->info.expr.arg1));

	  node->info.expr.arg1->info.name.original = user_specified_name;
	  node->info.expr.arg1->info.name.resolved = NULL;
	}
    }

  return node;
}

/*
 * pt_get_qualifier_name() - If the name is a user-specified name, get the user name.
 * return	: user name or NULL on error
 * parser (in)	: parser context
 * node (in)	: node of type PT_NAME
 */
const char *
pt_get_qualifier_name (PARSER_CONTEXT * parser, PT_NODE * node)
{
  const char *name = NULL;
  char qualifier_name[DB_MAX_USER_LENGTH] = { '\0' };

  if (parser == NULL || node == NULL)
    {
      return NULL;
    }

  if (PT_IS_NAME_NODE (node) == false)
    {
      return NULL;
    }

  if (PT_NAME_ORIGINAL (node) == NULL || (PT_NAME_ORIGINAL (node))[0] == '\0')
    {
      return NULL;
    }

  if (sm_qualifier_name (PT_NAME_ORIGINAL (node), qualifier_name, DB_MAX_USER_LENGTH) == NULL)
    {
      return PT_NAME_RESOLVED (node);
    }

  return pt_append_string (parser, NULL, qualifier_name);
}

/*
 * pt_set_owner_to_table_column_type () - qualify the table name of <table>.<column>%TYPE with the owner
 *   return: none
 *   data_type(in/out): data type node
 *   owner(in): owner name
 */
static void
pt_set_owner_to_table_column_type (PT_NODE * data_type, const char *owner)
{
  if (data_type == NULL || data_type->type_enum != PT_TYPE_TABLE_COLUMN)
    {
      return;
    }

  PT_NODE *table_name = data_type->info.data_type.table_column->info.dot.arg1;
  if (table_name->info.name.resolved == NULL && !sm_check_system_class_by_name (table_name->info.name.original))
    {
      table_name->info.name.resolved = owner;
    }
}

/*
 * pt_set_sp_owner_to_table_column_types () - qualify the table names of <table>.<column>%TYPE
 *   in the parameter and return types with the owner of the stored procedure
 *   return: none
 *   sp_node(in/out): create procedure/function statement
 *
 * Without this, the unqualified table names are qualified with the current user later
 * in pt_set_user_specified_name (), which is wrong when the SP owner is not the current user.
 */
void
pt_set_sp_owner_to_table_column_types (PT_NODE * sp_node)
{
  if (sp_node->info.sp.name == NULL)
    {
      /* the name was rejected by the parser (e.g. a quoted name containing a dot), and the error is already set */
      return;
    }

  const char *sp_owner = sp_node->info.sp.name->info.name.resolved;
  if (sp_owner == NULL)
    {
      /* the SP owner is the current user, which is the same as the default qualification */
      return;
    }

  for (PT_NODE * param = sp_node->info.sp.param_list; param; param = param->next)
    {
      pt_set_owner_to_table_column_type (param->data_type, sp_owner);
    }
  pt_set_owner_to_table_column_type (sp_node->info.sp.ret_data_type, sp_owner);
}

/*
 * pt_get_name_with_qualifier_removed() - If the name has a qualifier name, remove it.
 * return	: name with qualifier name removed
 * name (in)	: user-specified name or object name
 */
const char *
pt_get_name_with_qualifier_removed (const char *name)
{
  return sm_remove_qualifier_name (name);
}

/*
 * pt_get_name_without_current_user_name() - If the name is a user-specified name and the specified user is
 *                                           the current user, return only the object name.
 * return	: user name or NULL on error
 * parser (in)	: parser context
 * node (in)	: node of type PT_NAME
 */
const char *
pt_get_name_without_current_user_name (const char *name)
{
  const char *dot = NULL;
  char qualifier_name[DB_MAX_USER_LENGTH];
  int qualifier_name_len;
  const char *current_schema_name = NULL;
  const char *object_name = NULL;
  int error = NO_ERROR;

  if (name == NULL || name[0] == '\0')
    {
      return name;
    }

  /* Find the ending position of the user-specified name. */
  dot = strchr (name, '.');

  /* If the name is not a user-specified name, it is returned as is. */
  if (dot == NULL)
    {
      /*
       * e.g.        name: object_name
       *      object_name: object_name
       */
      return name;
    }

  /* Length of user-specified name. */
  qualifier_name_len = STATIC_CAST (int, dot - name);

  /* If it exceeds DB_MAX_USER_LENGTH, it is not a user-specified name. */
  if (qualifier_name_len >= DB_MAX_USER_LENGTH)
    {
      return name;
    }

  /* Copy the user-specified name to the buffer for comparison with the current schema name. */
  memcpy (qualifier_name, name, qualifier_name_len);
  qualifier_name[qualifier_name_len] = '\0';

  current_schema_name = sc_current_schema_name ();

  if (intl_identifier_casecmp (qualifier_name, current_schema_name) == 0)
    {
      /*
       * e.g.        name: current_schema_name.object_name
       *      object_name: object_name
       */
      object_name = dot + 1;
    }
  else
    {
      /*
       * e.g.        name: other_user_name.object_name
       *      object_name: other_user_name.object_name
       */
      object_name = name;
    }

  return object_name;
}

static PT_NODE *
pt_mk_spec_derived_dblink_table (PARSER_CONTEXT * parser, PT_NODE * from_tbl)
{
  PT_SPEC_INFO *class_spec_info = &from_tbl->info.spec;
  PT_NODE *derived_spec;
  PT_NODE *new_range_var;
  PT_NODE *dbl_col = NULL;

  if ((derived_spec = parser_new_node (parser, PT_DBLINK_TABLE)) == NULL)
    {
      PT_ERRORmf (parser, derived_spec, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_OUT_OF_MEMORY, sizeof (PT_NODE));
      return NULL;
    }

  if ((new_range_var = parser_new_node (parser, PT_NAME)) == NULL)
    {
      PT_ERRORmf (parser, derived_spec, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_OUT_OF_MEMORY, sizeof (PT_NODE));
      parser_free_node (parser, derived_spec);
      return NULL;
    }

  parser->custom_print |= PT_PRINT_SUPPRESS_FOR_DBLINK;

  derived_spec->info.dblink_table.remote_table_name = NULL;
  if (class_spec_info->entity_name->info.name.resolved)
    {
      derived_spec->info.dblink_table.remote_table_name =
	pt_append_string (parser, derived_spec->info.dblink_table.remote_table_name,
			  class_spec_info->entity_name->info.name.resolved);
      derived_spec->info.dblink_table.remote_table_name =
	pt_append_string (parser, derived_spec->info.dblink_table.remote_table_name, ".");
    }
  derived_spec->info.dblink_table.remote_table_name =
    pt_append_string (parser, derived_spec->info.dblink_table.remote_table_name,
		      class_spec_info->entity_name->info.name.original);

  parser->custom_print &= ~PT_PRINT_SUPPRESS_FOR_DBLINK;

  assert (class_spec_info->remote_server_name->node_type == PT_NAME);
  derived_spec->info.dblink_table.is_name = true;
  derived_spec->info.dblink_table.conn = class_spec_info->remote_server_name;
  if (class_spec_info->remote_server_name->next)
    {
      derived_spec->info.dblink_table.owner_name = class_spec_info->remote_server_name->next;
      class_spec_info->remote_server_name->next = NULL;
    }
  class_spec_info->remote_server_name = NULL;

  // alias table_name
  /* Keep the raw identifier text, as remote_table_name above. The printed text is quoted when the name
   * needs it, and kept as a name it is quoted once more in a stored view definition, which fails to parse. */
  if (class_spec_info->range_var)
    {				/* alias table name */
      new_range_var->info.name.original =
	pt_append_string (parser, NULL, class_spec_info->range_var->info.name.original);
    }
  else
    {
      // from test_tbl@srv, test_tbl  
      /* Should be unique.
       * What if the remote table and local table name are the same?
       * In the case of "<server_name>_<table_naem>", it is necessary to review the length limitation.  
       */
      const char *owner_name = class_spec_info->entity_name->info.name.resolved;
      const char *exposed_name = NULL;

      if (owner_name && owner_name[0])
	{
	  exposed_name = pt_append_string (parser, NULL, owner_name);
	  exposed_name = pt_append_string (parser, exposed_name, ".");
	}
      new_range_var->info.name.original =
	pt_append_string (parser, exposed_name, class_spec_info->entity_name->info.name.original);
    }


  derived_spec->info.dblink_table.qstr = class_spec_info->entity_name;;
  class_spec_info->entity_name = NULL;

  derived_spec->info.dblink_table.qstr->next = class_spec_info->range_var;
  class_spec_info->range_var = NULL;

  derived_spec->info.dblink_table.cols = NULL;

  from_tbl->info.spec.range_var = new_range_var;
  from_tbl->info.spec.derived_table = derived_spec;
  from_tbl->info.spec.derived_table_type = PT_DERIVED_DBLINK_TABLE;

  return from_tbl;
}

static PT_NODE *
pt_get_server_name_list (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PARSER_VARCHAR *vq = NULL;
  char *name_ptr = NULL;
  char *owner_ptr = NULL;
  bool owner_is_defaulted = false;
  SERVER_NAME_LIST *snl = (SERVER_NAME_LIST *) arg;
  PT_NODE *new_name, *new_owner;

  *continue_walk = PT_CONTINUE_WALK;
  assert (continue_walk != NULL);

  if (node->node_type != PT_SPEC)
    {
      return node;
    }

  if (node->info.spec.remote_server_name == NULL)
    {
      if (node->info.spec.derived_table)
	{
	  if (node->info.spec.derived_table_type == PT_DERIVED_DBLINK_TABLE)
	    {
	      snl->server_cnt++;
	      snl->has_dblink_query = true;
	    }
	  else
	    {
	      PT_NODE *derived = node->info.spec.derived_table;
	      switch (derived->node_type)
		{
		case PT_SELECT:
		  parser_walk_tree (parser, derived->info.query.q.select.from, pt_get_server_name_list, snl, NULL,
				    NULL);
		  break;
		case PT_UNION:
		case PT_INTERSECTION:
		case PT_DIFFERENCE:
		  parser_walk_tree (parser, derived->info.query.q.union_.arg1->info.query.q.select.from,
				    pt_get_server_name_list, snl, NULL, NULL);
		  parser_walk_tree (parser, derived->info.query.q.union_.arg2->info.query.q.select.from,
				    pt_get_server_name_list, snl, NULL, NULL);
		  break;
		default:
		  snl->local_cnt++;
		}
	      return node;
	    }
	}
      else
	{
	  snl->local_cnt++;
	  return node;
	}
    }

  if (node->info.spec.remote_server_name)
    {
      name_ptr = (char *) node->info.spec.remote_server_name->info.name.original;
      if (node->info.spec.remote_server_name->next)
	{
	  owner_ptr = (char *) node->info.spec.remote_server_name->next->info.name.original;
	}
    }
  else
    {
      if (node->info.spec.derived_table->info.dblink_table.conn)
	{
	  name_ptr = (char *) node->info.spec.derived_table->info.dblink_table.conn->info.name.original;
	  if (node->info.spec.derived_table->info.dblink_table.owner_name)
	    {
	      owner_ptr = (char *) node->info.spec.derived_table->info.dblink_table.owner_name->info.name.original;
	    }
	}
    }

  snl->server_cnt++;

  if (name_ptr == NULL)
    {
      return node;		/* no server name: nothing to compare against or to store */
    }

  /* An unqualified server reference implicitly resolves to the current session user, the same way
   * server_find() in execute_statement.c defaults an omitted owner at execution time, so "srv" and
   * "dba.srv" name one server when dba is the current user.  Defaulting it once here, before the
   * duplicate scan and before the reference is stored, normally leaves every stored entry
   * owner-qualified, so that name and owner together decide a match.  It is only "normally"
   * because au_get_current_user_name () can fail, and an entry defaulted by a failed call stays
   * unqualified -- the loop below handles that.  The name is owned by this call from this point
   * on and is released at "end", which every path below goes through. */
  if (owner_ptr == NULL)
    {
      owner_ptr = (char *) au_get_current_user_name ();
      owner_is_defaulted = (owner_ptr != NULL);
    }

  for (int i = 0; i < snl->stored_cnt; i++)
    {
      bool is_duplicate;

      if (strcasecmp (snl->server[i]->info.name.original, name_ptr) != 0)
	{
	  continue;		/* different server name: keep scanning */
	}

      if (owner_ptr != NULL && snl->server[i]->next != NULL)
	{
	  is_duplicate = (strcasecmp (snl->server[i]->next->info.name.original, owner_ptr) == 0);
	}
      else
	{
	  /* One or both sides carry no owner, meaning the defaulting was a no-op there because the
	   * current user name could not be resolved.  Two unqualified references still name one
	   * server; when only one side is unqualified there is nothing left to compare it against,
	   * so leave the pair distinct rather than guess. */
	  is_duplicate = (owner_ptr == NULL && snl->server[i]->next == NULL);
	}

      if (is_duplicate)
	{
	  goto end;
	}
    }

  if (snl->stored_cnt >= (int) (sizeof (snl->server) / sizeof (snl->server[0])))
    {
      /* slots full (3rd+ distinct remote): count only, no out-of-bounds store. Keep walking (not
       * PT_STOP_WALK) so any local spec later in the same FROM-list is still visited and counted
       * into local_cnt; otherwise pt_convert_dblink_dml_query's local_cnt>0 check is skipped and
       * the wrong rejection message (multi-remote instead of local-mixed-remote) is raised. */
      snl->distinct_cnt++;
      goto end;
    }

  new_name = parser_new_node (parser, PT_NAME);
  new_name->info.name.original = pt_append_string (parser, NULL, name_ptr);
  if (owner_ptr)
    {
      new_owner = parser_new_node (parser, PT_NAME);
      new_owner->info.name.original = pt_append_string (parser, NULL, owner_ptr);
      new_name->next = new_owner;

      vq = pt_append_nulstring (parser, vq, owner_ptr);
      vq = pt_append_bytes (parser, vq, ".", 1);
    }
  vq = pt_append_nulstring (parser, vq, name_ptr);

  snl->len[snl->stored_cnt] = (int) strlen ((char *) vq->bytes);
  snl->server_full_name[snl->stored_cnt] = (char *) vq->bytes;
  snl->server[snl->stored_cnt] = new_name;
  snl->stored_cnt++;
  snl->distinct_cnt++;		/* a store always means exactly one new distinct server (lockstep) */

end:
  if (owner_is_defaulted)
    {
      db_string_free (owner_ptr);
    }

  return node;
}

#if defined (ENABLE_UNUSED_FUNCTION)
static char *
skip_comment (char *ps)
{
  while (*ps)
    {
      if (ps[0] == '*' && ps[1] == '/')
	{
	  ps += 2;
	  break;
	}
      ps++;
    }
  return ps;
}
#endif

#if defined (ENABLE_UNUSED_FUNCTION)
char *
read_id (char *ps, char end_char)
{
  while (*ps != end_char)
    {
      ps++;
    }

  return ((*ps == end_char) ? (ps + 1) : ps);

}
#endif

#if defined (ENABLE_UNUSED_FUNCTION)
static char *
read_string (char *ps, char end_char, bool no_escape)
{
  if (no_escape)
    {
      while (*ps)
	{
	  if (ps[0] == end_char)
	    {
	      if (ps[1] != end_char)
		{
		  return ps + 1;
		}
	      ps++;
	    }
	  ps++;
	}
    }
  else
    {
      while (*ps)
	{
	  if (ps[0] == end_char)
	    {
	      if (ps[1] != end_char)
		{
		  return ps + 1;
		}
	      ps++;
	    }

	  else if (ps[0] == '\\')
	    {
	      switch (ps[1])
		{
		case '\'':
		case '"':
		case 'n':
		case 'r':
		case 't':
		case '\\':
		case '%':
		case '_':
		  ps++;
		  break;

		default:
		  break;
		}
	    }
	  ps++;
	}
    }

  return ps;
}
#endif

#if defined (ENABLE_UNUSED_FUNCTION)
static char *
find_circle_at_char (bool ansi_quotes, bool no_escape, char *ps)
{
  while (*ps)
    {
      switch (*ps)
	{
	case '@':
	  {
	    return ps;
	  }
	  break;

	case '[':
	  ps = read_id (ps + 1, ']');
	  break;

	case '`':
	  ps = read_id (ps + 1, '`');
	  break;

	case '"':
	  ps = (ansi_quotes ? read_id (ps + 1, '"') : read_string (ps + 1, '"', no_escape));
	  break;

	case '\'':
	  ps = read_string (ps + 1, '\'', no_escape);
	  break;

	case '/':
	case '-':
	  if (ps[0] == ps[1])
	    {
	      ps += 2;
	      while (*ps)
		{
		  ps++;
		  if (ps[-1] == '\n')
		    {
		      break;
		    }
		}
	    }
	  else if (ps[0] == '/' && ps[1] == '*')
	    {
	      ps = skip_comment (ps + 2);
	    }
	  break;

	default:
	  ps++;
	  break;
	}
    }

  return NULL;
}
#endif

#if defined (ENABLE_UNUSED_FUNCTION)
/* not migrated to stored_cnt/distinct_cnt (CBRD-26966): dead code, excluded from the build.
 * if ever revived, its server_node_cnt uses below must become stored_cnt (array bound), and the
 * server_full_name matching below must stop assuming the stored name is what the user typed:
 * pt_get_server_name_list now defaults an omitted owner to the current user before storing, so
 * "tbl@srv" is recorded as "U1.srv" and no longer matches the text that follows '@'. */
static PARSER_VARCHAR *
pt_make_remote_query (PARSER_CONTEXT * parser, char *sql_user_text, SERVER_NAME_LIST * snl)
{
  PARSER_VARCHAR *pvc = NULL;
  char *ps, *pt, *t;
  int adjust_pos = 1;
  bool ansi_quotes = prm_get_bool_value (PRM_ID_ANSI_QUOTES);
  bool no_escape = prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES);

  ps = sql_user_text;
  if (snl->server_node_cnt > 0)
    {
      int i, idx;
      int zidx[2] = { 0, 1 };
      if (snl->server_node_cnt == 2 && snl->len[0] < snl->len[1])
	{
	  zidx[0] = 1;
	  zidx[1] = 0;
	}
      assert (ps != NULL);
      while (*ps)
	{
	  t = find_circle_at_char (ansi_quotes, no_escape, ps);
	  if (!t)
	    {
	      break;
	    }

	  pvc = pt_append_bytes (parser, pvc, ps, (t - ps));
	  while (char_isspace (t[1]))
	    {
	      t++;
	    }

	  if (t[1] == '[' || t[1] == '`' || (ansi_quotes && t[1] == '"'))
	    {
	      adjust_pos = 2;
	      t++;
	    }
	  else
	    {
	      adjust_pos = 1;
	    }

	  for (i = 0; i < snl->server_node_cnt; i++)
	    {
	      idx = zidx[i];
	      if (strncasecmp (t + 1, snl->server_full_name[idx], snl->len[idx]) == 0)
		{
		  char ch = t[snl->len[idx] + adjust_pos];
		  if (char_isspace (ch) || ch == ',' || ch == ';' || ch == '(' || ch == ')')
		    {
		      break;
		    }
		}
	    }

	  assert (i < snl->server_node_cnt);
	  ps = t + snl->len[idx] + adjust_pos;
	}
    }

  pvc = pt_append_nulstring (parser, pvc, ps);
  pt = (char *) pvc->bytes;
  t = pt + (pvc->length - 1);

  while (t > pt)
    {
      if (*t != ' ' && *t != '\t' && *t != '\n' && *t != '\a')
	{
	  break;
	}
      t--;
    }

  t[1] = '\0';
  pvc->length = (int) (t - pt) + 1;

  return pvc;
}
#endif

static int
pt_check_update_set (PARSER_CONTEXT * parser, PT_NODE * statement, int *local_upd, int *remote_upd)
{
  int error = NO_ERROR;
  int upd_cls_cnt = 0;
  int remote = 0, local = 0;
  bool has_remote_spec = false;
  bool *counted;
  int i;

  PT_ASSIGNMENTS_HELPER ea;
  PT_NODE *node = NULL, *assignments, *spec;

  assignments = statement->info.update.assignment;
  spec = statement->info.update.spec;

  while (spec)
    {
      upd_cls_cnt++;
      if (spec->info.spec.remote_server_name)
	{
	  has_remote_spec = true;
	}
      spec = spec->next;
    }

  /* local_upd and remote_upd count target specs, not assignments: a spec counts once however many of its
   * columns are assigned, the way DELETE counts its target classes. The dblink sinks read remote_upd == 1
   * as "a single remote target". counted[i] is set once the i-th spec has been counted. */
  counted = (bool *) parser_alloc (parser, upd_cls_cnt * sizeof (bool));
  if (counted == NULL)
    {
      PT_ERRORm (parser, statement, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
      return ER_FAILED;
    }

  pt_init_assignments_helper (parser, &ea, assignments);

  while (pt_get_next_assignment (&ea))
    {
      char *tbl_name;
      char *tbl_alias = NULL;
      char *lhs_name;
      bool found = false;
      PT_NODE *target = NULL;	/* the spec this assignment updates */
      int target_pos = 0;

      lhs_name = (char *) ea.lhs->info.name.original;
      for (spec = statement->info.update.spec, i = 0; spec && !found; spec = spec->next, i++)
	{
	  if (spec->info.spec.entity_name)
	    {
	      tbl_name = (char *) spec->info.spec.entity_name->info.name.original;
	      if (spec->info.spec.range_var)
		{
		  tbl_alias = (char *) spec->info.spec.range_var->info.name.original;
		}

	      if ((tbl_name && strcmp (tbl_name, lhs_name) == 0) || (tbl_alias && strcmp (tbl_alias, lhs_name) == 0)
		  || upd_cls_cnt == 1)
		{
		  found = true;
		  target = spec;
		  target_pos = i;
		}
	    }
	}

      if (!found && has_remote_spec)
	{
	  /* unqualified column, before name binding (no spec_id to ask): a name some
	   * local class owns is a local update; only a name no local spec knows is
	   * assumed to target the remote table, whose columns are not fetched yet.
	   * This only routes the rewrite - a name both sides own still fails at name
	   * binding as ambiguous, like the native path. */
	  er_stack_push ();
	  for (spec = statement->info.update.spec, i = 0; spec && !found; spec = spec->next, i++)
	    {
	      /* DB_MAX_IDENTIFIER_LENGTH is the budget for the qualified form already:
	       * DB_MAX_CLASS_LENGTH is derived from it as owner + '.' + class */
	      char qualified_name[DB_MAX_IDENTIFIER_LENGTH];
	      const char *owner, *cls_name;

	      if (spec->info.spec.remote_server_name != NULL || spec->info.spec.entity_name == NULL
		  || spec->info.spec.entity_name->node_type != PT_NAME)
		{
		  continue;
		}

	      owner = spec->info.spec.entity_name->info.name.resolved;
	      cls_name = spec->info.spec.entity_name->info.name.original;

	      if (owner != NULL && owner[0] != '\0')
		{
		  /* the owner is still in resolved, not in original: this rewrite runs before
		   * name binding.  db_find_class () resolves a bare name in the connected user's
		   * schema only, so another owner's class would be missed and its column taken
		   * for a remote one. */
		  if (snprintf (qualified_name, sizeof (qualified_name), "%s.%s", owner, cls_name)
		      >= (int) sizeof (qualified_name))
		    {
		      /* longer than any class name can be, so no local class matches it */
		      continue;
		    }

		  cls_name = qualified_name;
		}

	      if (db_get_attribute_by_name (cls_name, lhs_name) != NULL)
		{
		  found = true;
		  target = spec;
		  target_pos = i;
		}
	    }
	  er_stack_pop ();

	  if (!found)
	    {
	      /* which remote spec owns the name is unknown until its columns are fetched, so it is charged
	       * to the first one and several remote specs can count as one. The sinks need a single
	       * spec anyway, and name binding still resolves the real target. */
	      found = true;
	      for (target = statement->info.update.spec, target_pos = 0; target->info.spec.remote_server_name == NULL;
		   target = target->next, target_pos++)
		{
		  ;
		}
	    }
	}

      if (found && !counted[target_pos])
	{
	  counted[target_pos] = true;
	  if (target->info.spec.remote_server_name)
	    {
	      remote++;
	    }
	  else
	    {
	      local++;
	    }
	}

      if (!found && remote > 0 && local > 0)
	{
	  /* remote & local updates are mixed */
	  /* the update would be ambiguous */
	  PT_ERRORmf (parser, assignments, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_AMBIGUOUS_REF_TO, lhs_name);
	  error = ER_FAILED;
	  break;
	}
    }

  *remote_upd = remote;
  *local_upd = local;

  return error;
}

/*
 * pt_dblink_synonym_lookup_name () - the name to look a synonym up by, for the entity name of a spec.
 *   return: the name, or NULL when it is longer than any synonym name can be
 *   name (in): the entity name, before pt_set_user_specified_name () joins its owner to it
 *   buf (out): where an owner-qualified name is built
 *   buf_size (in): the size of buf
 *
 *   The owner of a qualified name, as in dba.t1, is still in resolved: the name alone would find the synonym
 *   of the connected user instead.
 */
static const char *
pt_dblink_synonym_lookup_name (PT_NODE * name, char *buf, int buf_size)
{
  const char *owner = name->info.name.resolved;

  if (owner == NULL || owner[0] == '\0')
    {
      return name->info.name.original;
    }

  /* sm_user_specified_name () asserts that both parts of a qualified name fit the limits of a synonym name, and
   * the length check of pt_set_user_specified_name () has not run yet */
  if (strlen (owner) >= SM_MAX_USER_LENGTH
      || strlen (name->info.name.original) >= SM_MAX_IDENTIFIER_LENGTH - SM_MAX_USER_LENGTH)
    {
      return NULL;
    }

  if (snprintf (buf, buf_size, "%s.%s", owner, name->info.name.original) >= buf_size)
    {
      return NULL;
    }

  return buf;
}

static PT_NODE *
pt_convert_dblink_synonym (PARSER_CONTEXT * parser, PT_NODE * spec, void *is_insert, int *continue_walk)
{
  char *class_name;
  const char *lookup_name;
  char qualified_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };
  char target_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };
  MOP synonym_mop = NULL;
  int error = NO_ERROR;
  bool is_qualified;

  if (spec->node_type != PT_SPEC || spec->info.spec.remote_server_name != NULL || spec->info.spec.entity_name == NULL)
    {
      return spec;
    }

  /* If it is a synonym name, change it to the target name. */
  class_name = (char *) spec->info.spec.entity_name->info.name.original;
  if (class_name == NULL)
    {
      return spec;
    }

  /* a qualified name keeps its owner in resolved until pt_set_user_specified_name () joins the two after this rewrite;
   * an answer about the name without its owner is not kept for such a spec */
  is_qualified = spec->info.spec.entity_name->info.name.resolved != NULL;
  if ((spec->info.spec.flag & PT_SPEC_FLAG_NOT_SYNONYM) || (!is_qualified && pt_is_locked_class_name (class_name)))
    {
      /* no synonym: clear the error state as a lookup that finds no synonym does */
      spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_NOT_SYNONYM);
      er_clear ();
      return spec;
    }

  lookup_name = pt_dblink_synonym_lookup_name (spec->info.spec.entity_name, qualified_name, sizeof (qualified_name));
  if (lookup_name == NULL)
    {
      /* longer than any synonym name can be, so no synonym matches it */
      return spec;
    }

  synonym_mop = db_find_synonym (lookup_name);
  if (synonym_mop != NULL)
    {
      char *r;

      class_name = db_get_synonym_target_name (synonym_mop, target_name, DB_MAX_IDENTIFIER_LENGTH);
      if (class_name == NULL)
	{
	  *continue_walk = PT_STOP_WALK;
	  return spec;
	}
      if ((r = (char *) strchr (class_name, '@')) != NULL)
	{
	  /* remote table */
	  char *synonym_name, *s;

	  /* for alias */
	  synonym_name = (char *) spec->info.spec.entity_name->info.name.original;
	  if ((s = (char *) strchr (synonym_name, '.')) != NULL)
	    {
	      synonym_name = s + 1;
	    }

	  *r = 0;
	  spec->info.spec.entity_name->info.name.original = pt_append_string (parser, NULL, class_name);
	  /* the owner written before the synonym is a local user: the remote table is named by the synonym's
	   * target alone */
	  spec->info.spec.entity_name->info.name.resolved = NULL;
	  spec->info.spec.remote_server_name = parser_new_node (parser, PT_NAME);
	  spec->info.spec.remote_server_name->info.name.original = pt_append_string (parser, NULL, r + 1);

	  /* A target names its server without the owner, and the server is the synonym owner's. Another user
	   * names the synonym with its owner: the server is then not looked up among that user's servers. */
	  if ((s = (char *) strchr (lookup_name, '.')) != NULL && strchr (r + 1, '.') == NULL
	      && s - lookup_name < DB_MAX_IDENTIFIER_LENGTH)
	    {
	      char owner_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };
	      PT_NODE *server_owner;

	      memcpy (owner_name, lookup_name, s - lookup_name);

	      server_owner = parser_new_node (parser, PT_NAME);
	      if (server_owner == NULL)
		{
		  PT_ERRORmf (parser, spec, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_OUT_OF_MEMORY, sizeof (PT_NODE));
		  *continue_walk = PT_STOP_WALK;
		  return spec;
		}
	      server_owner->info.name.original = pt_append_string (parser, NULL, owner_name);
	      spec->info.spec.remote_server_name->next = server_owner;
	    }

	  /* it's not necessary to alias name for INSERT statement's table name */
	  if (!is_insert && spec->info.spec.range_var == NULL)
	    {
	      spec->info.spec.range_var = parser_new_node (parser, PT_NAME);
	      spec->info.spec.range_var->info.name.original = pt_append_string (parser, NULL, synonym_name);
	    }
	}
    }
  else
    {
      /* synonym_mop == NULL */
      ASSERT_ERROR_AND_SET (error);
      if (error == ER_SYNONYM_NOT_EXIST)
	{
	  er_clear ();
	  error = NO_ERROR;
	  if (!is_qualified)
	    {
	      spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_NOT_SYNONYM);
	    }
	}
    }

  return spec;
}

/* ===============================================================================================
 * remote MERGE + local source.
 *
 * The statement is sent once per source row. Its USING becomes one row of bound values, one per
 * source column it reads. Every expression is sent as text, and the remote computes it. A source
 * column in that text stands for its placeholder. The clauses are name-resolved, so a column
 * belongs to the spec its spec_id names.
 *
 * pt_check_with_info () calls two checks here, after the statement's semantic check:
 *   - pt_dblink_merge_check_key_types () on the type-checked statement
 *   - pt_dblink_merge_is_inscope (), the shape gate, on the copy from before type checking
 * The walk over the ON below serves both and the source SELECT. The walk over the bound columns
 * serves the source SELECT and the remote text.
 * ============================================================================================= */

/* The two specs of a remote MERGE with a local source */
typedef struct pt_dblink_merge_refs PT_DBLINK_MERGE_REFS;
struct pt_dblink_merge_refs
{
  UINTPTR target_id;		/* the INTO spec, in the derived dblink table shape */
  UINTPTR source_id;		/* the USING spec */
};

/* what a node of a MERGE value is */
typedef enum
{
  PT_DBLINK_LEAF_NONE,		/* neither. It is looked into, or refused. */
  PT_DBLINK_LEAF_REMOTE,	/* a column of the remote target, sent as written */
  PT_DBLINK_LEAF_LOCAL		/* a column of the source, bound */
} PT_DBLINK_LEAF_KIND;

/* A target column is sent as written. A source column is bound. */
static PT_DBLINK_LEAF_KIND
pt_dblink_merge_value_leaf (PT_NODE * node, PT_DBLINK_MERGE_REFS * refs)
{
  if (node->node_type != PT_NAME || node->info.name.meta_class != PT_NORMAL)
    {
      return PT_DBLINK_LEAF_NONE;
    }

  if (node->info.name.spec_id == refs->target_id)
    {
      return PT_DBLINK_LEAF_REMOTE;
    }
  if (node->info.name.spec_id == refs->source_id)
    {
      return PT_DBLINK_LEAF_LOCAL;
    }

  return PT_DBLINK_LEAF_NONE;
}

/* Is term an ON key? A key is "target column = source column", in either order. Returns the source
 * column, or NULL when term is not a key. *target_col, when asked for, gets the target side. The
 * source side must be a bare column. The sink checks key values for duplicates before sending, and
 * reads each value from one USING column. */
static PT_NODE *
pt_dblink_merge_on_key (PT_NODE * term, PT_DBLINK_MERGE_REFS * refs, PT_NODE ** target_col)
{
  PT_NODE *col, *val;
  int i;

  if (target_col != NULL)
    {
      *target_col = NULL;
    }

  if (term->node_type != PT_EXPR || term->info.expr.op != PT_EQ)
    {
      return NULL;
    }

  for (i = 0; i < 2; i++)
    {
      col = (i == 0) ? term->info.expr.arg1 : term->info.expr.arg2;
      val = (i == 0) ? term->info.expr.arg2 : term->info.expr.arg1;
      if (col == NULL || val == NULL)
	{
	  continue;
	}

      if (pt_dblink_merge_value_leaf (col, refs) == PT_DBLINK_LEAF_REMOTE
	  && pt_dblink_merge_value_leaf (val, refs) == PT_DBLINK_LEAF_LOCAL)
	{
	  if (target_col != NULL)
	    {
	      *target_col = col;
	    }
	  return val;
	}
    }

  return NULL;
}

/* Called once per AND-ed term of the ON. A key comes with its two columns. Any other term comes
 * with NULLs. Returning false stops the walk. */
typedef bool (*PT_DBLINK_MERGE_TERM_FN) (PARSER_CONTEXT * parser, PT_NODE * term, PT_NODE * target_col,
					 PT_NODE * source_col, void *arg);

/* The one walk over the ON's terms, in the order written. Every pass over the ON goes through it,
 * so they all meet the keys in the same order. That order is the order the keys are bound in. */
static bool
pt_dblink_merge_walk_on (PARSER_CONTEXT * parser, PT_NODE * cond, PT_DBLINK_MERGE_REFS * refs,
			 PT_DBLINK_MERGE_TERM_FN fn, void *arg)
{
  PT_NODE *target_col = NULL, *source_col;

  for (; cond != NULL; cond = cond->next)
    {
      if (cond->node_type == PT_EXPR && cond->info.expr.op == PT_AND)
	{
	  /* arg1/arg2 head no lists of their own. So this walks only the two sides. */
	  if (!pt_dblink_merge_walk_on (parser, cond->info.expr.arg1, refs, fn, arg)
	      || !pt_dblink_merge_walk_on (parser, cond->info.expr.arg2, refs, fn, arg))
	    {
	      return false;
	    }
	  continue;
	}

      source_col = pt_dblink_merge_on_key (cond, refs, &target_col);
      if (!fn (parser, cond, target_col, source_col, arg))
	{
	  return false;
	}
    }

  return true;
}

/* the specs of merge, for the walks below */
static void
pt_dblink_merge_init_refs (PT_NODE * merge, PT_DBLINK_MERGE_REFS * refs)
{
  refs->target_id = merge->info.merge.into->info.spec.id;
  refs->source_id = merge->info.merge.using_clause->info.spec.id;
}

/* The source columns a statement binds, in the order of its one-row USING. Each occurrence of a
 * source column is one bound value. Everything else is sent as written. A value is sent only when
 * it is columns, literals and + - * / over them. So only an expression's operands are looked
 * into. */
typedef struct pt_dblink_merge_binds PT_DBLINK_MERGE_BINDS;
struct pt_dblink_merge_binds
{
  PT_DBLINK_MERGE_REFS refs;
  PT_DBLINK_MERGE_BIND_FN fn;
  void *arg;
  int count;
};

/* expr alone, not the list it heads */
static void
pt_dblink_merge_bind_expr (PARSER_CONTEXT * parser, PT_NODE * expr, bool is_key, PT_DBLINK_MERGE_BINDS * binds)
{
  if (expr == NULL)
    {
      return;
    }

  switch (pt_dblink_merge_value_leaf (expr, &binds->refs))
    {
    case PT_DBLINK_LEAF_LOCAL:
      binds->fn (parser, expr, is_key, binds->arg);
      binds->count++;
      return;
    case PT_DBLINK_LEAF_REMOTE:
      return;
    default:
      break;
    }

  if (expr->node_type == PT_EXPR)
    {
      pt_dblink_merge_bind_expr (parser, expr->info.expr.arg1, is_key, binds);
      pt_dblink_merge_bind_expr (parser, expr->info.expr.arg2, is_key, binds);
    }
}

/* the same over a list, a VALUES row */
static void
pt_dblink_merge_bind_list (PARSER_CONTEXT * parser, PT_NODE * list, PT_DBLINK_MERGE_BINDS * binds)
{
  for (; list != NULL; list = list->next)
    {
      pt_dblink_merge_bind_expr (parser, list, false, binds);
    }
}

/* A pt_dblink_merge_walk_on callback. The source column of a key is bound as a key. The gate lets
 * no other term into the ON. */
static bool
pt_dblink_merge_bind_on_term (PARSER_CONTEXT * parser, PT_NODE * term, PT_NODE * target_col, PT_NODE * source_col,
			      void *arg)
{
  if (source_col != NULL)
    {
      pt_dblink_merge_bind_expr (parser, source_col, true, (PT_DBLINK_MERGE_BINDS *) arg);
    }
  return true;
}

/*
 * pt_dblink_merge_walk_binds () - Call fn once per source column a remote MERGE with a local source
 *   binds. The order is that of the one-row USING's columns: ON, SET and VALUES. The gate refuses
 *   a WHERE and a DELETE in the clauses. The source SELECT is laid out from this walk over the
 *   statement's copy from before type checking. XASL generation lays out the remote text from the
 *   same copy and checks that the two report as many columns and keys.
 *   return: the number of values
 *   parser(in): parser context
 *   merge(in): a name-resolved PT_MERGE whose target is in the derived dblink table shape
 *   fn(in): called with each source column and whether it is the source side of an ON key
 *   arg(in): passed to fn
 *
 * Note: A source column is reported as an ON key's source side, or under arg1 and arg2 of the
 *   expressions in the other clauses. One in an ON term that is not a key, under arg3, or in a
 *   function or a subquery is not reported. The caller refuses those shapes before it walks.
 */
int
pt_dblink_merge_walk_binds (PARSER_CONTEXT * parser, PT_NODE * merge, PT_DBLINK_MERGE_BIND_FN fn, void *arg)
{
  PT_MERGE_INFO *info = &merge->info.merge;
  PT_DBLINK_MERGE_BINDS binds;
  PT_NODE *assign;

  memset (&binds, 0, sizeof (binds));
  pt_dblink_merge_init_refs (merge, &binds.refs);
  binds.fn = fn;
  binds.arg = arg;

  pt_dblink_merge_walk_on (parser, info->search_cond, &binds.refs, pt_dblink_merge_bind_on_term, &binds);

  for (assign = info->update.assignment; assign != NULL; assign = assign->next)
    {
      /* the LHS is a target column, sent as written */
      pt_dblink_merge_bind_expr (parser, assign->info.expr.arg2, false, &binds);
    }

  if (info->insert.value_clauses != NULL)
    {
      pt_dblink_merge_bind_list (parser, info->insert.value_clauses->info.node_list.list, &binds);
    }

  return binds.count;
}

/* what pt_dblink_merge_check_key_types carries over the walk */
typedef struct pt_dblink_merge_key_type_check PT_DBLINK_MERGE_KEY_TYPE_CHECK;
struct pt_dblink_merge_key_type_check
{
  PT_DBLINK_MERGE_REFS refs;
};

/* node without the CAST type checking wrapped it in */
static PT_NODE *
pt_dblink_merge_unwrap_cast (PT_NODE * node)
{
  if (node != NULL && node->node_type == PT_EXPR && node->info.expr.op == PT_CAST
      && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_WRAP))
    {
      return node->info.expr.arg1;
    }
  return node;
}

/* Do the two columns of a key have one type? The scale of a NUMERIC is part of its type. A length
 * or a precision is not, as a value that does not fit fails at the remote. A source column with
 * no type yet, as one that selects a host variable, has no type the target column has. */
static bool
pt_dblink_merge_key_is_one_type (PT_NODE * target_col, PT_NODE * source_col)
{
  if (target_col->type_enum != source_col->type_enum)
    {
      return false;
    }
  if (target_col->type_enum == PT_TYPE_NUMERIC)
    {
      return target_col->data_type != NULL && source_col->data_type != NULL
	&& (target_col->data_type->info.data_type.dec_precision == source_col->data_type->info.data_type.dec_precision);
    }
  return true;
}

/* the message for a key whose two columns do not have one type */
#define PT_DBLINK_MERGE_KEY_TYPE_MSG \
  "dblink: remote MERGE with a local source needs each ON key's source column to have the type of its target " \
  "column; cast the source column to the target column's type in the USING; %s = %s"

/* the message for a key of a type DBLink does not read. Nothing tells how to bind the source column
 * for the remote to match the key as it would here. */
#define PT_DBLINK_MERGE_KEY_UNREADABLE_MSG \
  "dblink: remote MERGE with a local source supports only ON keys of a type DBLink can read; %s = %s"

/* A pt_dblink_merge_walk_on callback. It stops at the first key the sink cannot take. */
static bool
pt_dblink_merge_check_key_type (PARSER_CONTEXT * parser, PT_NODE * term, PT_NODE * target_col,
				PT_NODE * source_col, void *arg)
{
  PT_DBLINK_MERGE_KEY_TYPE_CHECK *check = (PT_DBLINK_MERGE_KEY_TYPE_CHECK *) arg;
  PT_NODE *arg1, *arg2, *target_arg, *source_arg;
  PT_DBLINK_LEAF_KIND leaf1, leaf2;

  if (source_col != NULL)
    {
      if (pt_dblink_type_is_unreadable (target_col->type_enum) || pt_dblink_type_is_unreadable (source_col->type_enum))
	{
	  PT_ERRORf2 (parser, term, PT_DBLINK_MERGE_KEY_UNREADABLE_MSG, pt_short_print (parser, target_col),
		      pt_short_print (parser, source_col));
	  return false;
	}
      if (target_col->type_enum == PT_TYPE_NULL)
	{
	  /* a remote type DBLink does not map, NCHAR for one. How the remote compares it is
	   * unknown. */
	  PT_ERRORf2 (parser, term,
		      "dblink: remote MERGE with a local source does not support the type of the ON key's target "
		      "column; %s = %s", pt_short_print (parser, target_col), pt_short_print (parser, source_col));
	  return false;
	}
      if (!pt_dblink_merge_key_is_one_type (target_col, source_col))
	{
	  PT_ERRORf2 (parser, term, PT_DBLINK_MERGE_KEY_TYPE_MSG, pt_short_print (parser, target_col),
		      pt_short_print (parser, source_col));
	  return false;
	}
      return true;
    }

  if (term->node_type != PT_EXPR || term->info.expr.op != PT_EQ)
    {
      return true;
    }

  arg1 = pt_dblink_merge_unwrap_cast (term->info.expr.arg1);
  arg2 = pt_dblink_merge_unwrap_cast (term->info.expr.arg2);
  if (arg1 == term->info.expr.arg1 && arg2 == term->info.expr.arg2)
    {
      return true;
    }

  leaf1 = (arg1 != NULL) ? pt_dblink_merge_value_leaf (arg1, &check->refs) : PT_DBLINK_LEAF_NONE;
  leaf2 = (arg2 != NULL) ? pt_dblink_merge_value_leaf (arg2, &check->refs) : PT_DBLINK_LEAF_NONE;
  if ((leaf1 == PT_DBLINK_LEAF_REMOTE && leaf2 == PT_DBLINK_LEAF_LOCAL)
      || (leaf1 == PT_DBLINK_LEAF_LOCAL && leaf2 == PT_DBLINK_LEAF_REMOTE))
    {
      /* a key type checking wrapped in a CAST. Its two columns differ in type, or are two strings
       * of different collations. The target column is printed first, as for any other key. */
      target_arg = (leaf1 == PT_DBLINK_LEAF_REMOTE) ? arg1 : arg2;
      source_arg = (leaf1 == PT_DBLINK_LEAF_REMOTE) ? arg2 : arg1;
      if (pt_dblink_type_is_unreadable (target_arg->type_enum) || pt_dblink_type_is_unreadable (source_arg->type_enum))
	{
	  /* two ENUM columns, as the target's has no element domain here, or a column of another type
	   * DBLink does not read against one of a different type */
	  PT_ERRORf2 (parser, term, PT_DBLINK_MERGE_KEY_UNREADABLE_MSG, pt_short_print (parser, target_arg),
		      pt_short_print (parser, source_arg));
	  return false;
	}
      PT_ERRORf2 (parser, term, PT_DBLINK_MERGE_KEY_TYPE_MSG, pt_short_print (parser, target_arg),
		  pt_short_print (parser, source_arg));
      return false;
    }

  return true;
}

/*
 * pt_dblink_merge_check_key_types () - Reject an ON key of a remote MERGE with a local source
 *   whose two columns do not have one type. A source row's key has to be the same value in three
 *   places. The sink looks for duplicate keys in the source column's type. The remote matches a
 *   key in the target column's type. An INSERT stores it in the target column's type. '1' and '01'
 *   are two strings but one INTEGER, so they could update one target row twice. 1.2345 is stored
 *   as 1.23 in a NUMERIC(5,2), where a later source row with 1.23 would update it. A key whose
 *   target column has a type DBLink does not map is rejected too.
 *   So is a key of a type DBLink does not read (BLOB, CLOB, ENUM, the set types) on either side.
 *   return: NO_ERROR, or ER_FAILED with the parser error set
 *   parser(in): parser context
 *   merge(in): a type-checked PT_MERGE whose target is in the derived dblink table shape
 */
int
pt_dblink_merge_check_key_types (PARSER_CONTEXT * parser, PT_NODE * merge)
{
  PT_DBLINK_MERGE_KEY_TYPE_CHECK check;

  pt_dblink_merge_init_refs (merge, &check.refs);

  if (!pt_dblink_merge_walk_on (parser, merge->info.merge.search_cond, &check.refs, pt_dblink_merge_check_key_type,
				&check))
    {
      return ER_FAILED;
    }

  return NO_ERROR;
}

/* The shape gate. A value may only be columns of either side, literals and + - * / over them
 * (pt_dblink_merge_value_is_sendable). Anything else is computed in the USING subquery. */

/* Can a MERGE value be sent? It is text the remote computes, a source column in it standing for
 * its placeholder. The text is a literal, a column of either side, or + - * / (and unary -) over
 * those. A host variable would print as "?" with no bind, and a function call is text nothing
 * checks, so both are refused. "||" is refused too. CUBRID and Oracle concatenate with it, and
 * MySQL reads it as OR unless PIPES_AS_CONCAT is set. */
static bool
pt_dblink_merge_value_is_sendable (PT_NODE * expr, PT_DBLINK_MERGE_REFS * refs)
{
  if (expr == NULL)
    {
      return false;
    }

  if (pt_dblink_merge_value_leaf (expr, refs) != PT_DBLINK_LEAF_NONE)
    {
      return true;
    }

  switch (expr->node_type)
    {
    case PT_VALUE:
      return true;

    case PT_EXPR:
      switch (expr->info.expr.op)
	{
	case PT_PLUS:
	case PT_MINUS:
	case PT_TIMES:
	case PT_DIVIDE:
	case PT_UNARY_MINUS:
	  break;
	default:
	  return false;
	}

      return expr->info.expr.arg3 == NULL && pt_dblink_merge_value_is_sendable (expr->info.expr.arg1, refs)
	&& (expr->info.expr.arg2 == NULL || pt_dblink_merge_value_is_sendable (expr->info.expr.arg2, refs));

    default:
      return false;
    }
}

/* Why the gate turns a remote MERGE away. Each check returns the first reason it meets, and each
 * reason has one message (pt_dblink_merge_reject_msg). A check also sets *at to the node the reason
 * is found at, so the error points into the statement. */
typedef enum
{
  PT_DBLINK_MERGE_ADMIT = 0,
  PT_DBLINK_MERGE_REJECT_COLUMN,	/* a column of neither side, a subquery or DEFAULT */
  PT_DBLINK_MERGE_REJECT_SOURCE_NAME,	/* a source column read without the source's name */
  PT_DBLINK_MERGE_REJECT_ON,	/* an ON term not a key, or no key */
  PT_DBLINK_MERGE_REJECT_WHERE,	/* a WHERE or a DELETE in a WHEN clause */
  PT_DBLINK_MERGE_REJECT_SHAPE,	/* a value the remote statement cannot carry */
  PT_DBLINK_MERGE_REJECT_LITERAL,	/* a literal with a charset introducer or a COLLATE modifier */
  PT_DBLINK_MERGE_REJECT_SET_KEY,	/* SET writes an ON key column */
  PT_DBLINK_MERGE_REJECT_INSERT_KEY	/* INSERT writes an ON key column not from its source */
} PT_DBLINK_MERGE_VERDICT;

static const char *
pt_dblink_merge_reject_msg (PT_DBLINK_MERGE_VERDICT verdict)
{
  switch (verdict)
    {
    case PT_DBLINK_MERGE_REJECT_COLUMN:
      return "dblink: remote MERGE with a local source supports only columns of the target and the source; "
	"a subquery or DEFAULT is not supported";
    case PT_DBLINK_MERGE_REJECT_SOURCE_NAME:
      return "dblink: remote MERGE with a local source needs each source column qualified with the source's "
	"name; an unqualified name could be an invisible column of the target, which is known here only when the "
	"statement names it as the target's";
    case PT_DBLINK_MERGE_REJECT_ON:
      return "dblink: remote MERGE with a local source supports only an ON that equates target columns with "
	"source columns, joined by AND; compute a key in the USING subquery";
    case PT_DBLINK_MERGE_REJECT_WHERE:
      return "dblink: remote MERGE with a local source does not support a WHERE or a DELETE in its WHEN clauses";
    case PT_DBLINK_MERGE_REJECT_LITERAL:
      return "dblink: remote MERGE with a local source supports only literals with no charset introducer and "
	"no COLLATE modifier";
    case PT_DBLINK_MERGE_REJECT_SET_KEY:
      return "dblink: remote MERGE with a local source supports only a SET that leaves the ON key columns "
	"unchanged; a row whose key changes could be matched by a later source row";
    case PT_DBLINK_MERGE_REJECT_INSERT_KEY:
      return "dblink: remote MERGE with a local source needs its INSERT to name every ON key's target column "
	"and write it with that key's source column as is; a row inserted under another key could be matched "
	"by a later source row";
    case PT_DBLINK_MERGE_REJECT_SHAPE:
    default:
      return "dblink: remote MERGE with a local source supports only values that are columns, literals and "
	"+ - * / over them; compute anything else in the USING subquery";
    }
}

/* what an expression reads, for the gate */
typedef struct pt_dblink_merge_reads PT_DBLINK_MERGE_READS;
struct pt_dblink_merge_reads
{
  PT_DBLINK_MERGE_REFS refs;
  bool unqualified_source;	/* it reads a source column without the source's name */
  bool unsupported;		/* a column of neither side, a subquery or DEFAULT */
  PT_NODE *found_at;		/* the first node that set either of the two */
};

static void
pt_dblink_merge_reads_found_at (PT_DBLINK_MERGE_READS * reads, PT_NODE * node)
{
  if (reads->found_at == NULL)
    {
      reads->found_at = node;
    }
}

static PT_NODE *
pt_dblink_merge_reads_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_DBLINK_MERGE_READS *reads = (PT_DBLINK_MERGE_READS *) arg;

  /* The walker shares one continue_walk across an expression's arguments. It restores the saved
   * value only after the whole subtree. So a PT_LIST_WALK set on arg1 would still hold when arg2 is
   * visited, and arg2's subtree would go unread. */
  *continue_walk = PT_CONTINUE_WALK;

  if (PT_IS_QUERY (node))
    {
      reads->unsupported = true;
      pt_dblink_merge_reads_found_at (reads, node);
      *continue_walk = PT_LIST_WALK;
      return node;
    }

  switch (node->node_type)
    {
    case PT_NAME:
      switch (pt_dblink_merge_value_leaf (node, &reads->refs))
	{
	case PT_DBLINK_LEAF_REMOTE:
	  /* a target column, sent as written */
	  break;
	case PT_DBLINK_LEAF_LOCAL:
	  if (!PT_NAME_INFO_IS_FLAGED (node, PT_NAME_INFO_DOT_NAME))
	    {
	      reads->unqualified_source = true;
	      pt_dblink_merge_reads_found_at (reads, node);
	    }
	  break;
	default:
	  reads->unsupported = true;
	  pt_dblink_merge_reads_found_at (reads, node);
	  break;
	}
      break;

    case PT_DATA_TYPE:
      /* a type, read by no value. The class name of an object type is a name of neither side. */
      *continue_walk = PT_LIST_WALK;
      break;

    case PT_EXPR:
      if (node->info.expr.op == PT_DEFAULTF)
	{
	  /* the target's default, which this side does not know */
	  reads->unsupported = true;
	  pt_dblink_merge_reads_found_at (reads, node);
	}
      break;

    default:
      break;
    }

  return node;
}

/* What expr reads. It is expr alone, not the list it heads. */
static void
pt_dblink_merge_scan (PARSER_CONTEXT * parser, PT_NODE * expr, PT_DBLINK_MERGE_READS * reads)
{
  int walk = PT_CONTINUE_WALK;

  reads->unqualified_source = reads->unsupported = false;
  reads->found_at = NULL;

  pt_dblink_merge_reads_pre (parser, expr, reads, &walk);
  if (walk == PT_CONTINUE_WALK)
    {
      parser_walk_leaves (parser, expr, pt_dblink_merge_reads_pre, reads, NULL, NULL);
    }
}

/* Can expr stand in the remote statement as a value? Unlike UPDATE, a source column may sit inside
 * an expression (T.v + L.x). The operator stays in the text and only the column is bound. So
 * nothing is dropped. */
static PT_DBLINK_MERGE_VERDICT
pt_dblink_merge_check_value (PARSER_CONTEXT * parser, PT_NODE * expr, PT_DBLINK_MERGE_READS * reads, PT_NODE ** at)
{
  if (expr == NULL)
    {
      return PT_DBLINK_MERGE_REJECT_SHAPE;
    }

  /* A column the gate cannot place has its own reason, apart from a shape */
  pt_dblink_merge_scan (parser, expr, reads);
  if (reads->unsupported)
    {
      *at = reads->found_at;
      return PT_DBLINK_MERGE_REJECT_COLUMN;
    }

  /* The target is known by its visible columns and the invisible ones the statement names as
   * the target's. An unqualified name that another invisible column would take resolves to the
   * source here instead. */
  if (reads->unqualified_source)
    {
      *at = reads->found_at;
      return PT_DBLINK_MERGE_REJECT_SOURCE_NAME;
    }

  if (!pt_dblink_merge_value_is_sendable (expr, &reads->refs))
    {
      *at = expr;
      return PT_DBLINK_MERGE_REJECT_SHAPE;
    }

  /* Such a literal goes out as written, and the remote need not read it alike */
  if (pt_dblink_dml_has_marked_literal (expr))
    {
      *at = expr;
      return PT_DBLINK_MERGE_REJECT_LITERAL;
    }

  return PT_DBLINK_MERGE_ADMIT;
}

/* what pt_dblink_merge_check_on carries over pt_dblink_merge_walk_on */
typedef struct pt_dblink_merge_on_check PT_DBLINK_MERGE_ON_CHECK;
struct pt_dblink_merge_on_check
{
  int num_keys;
  PT_DBLINK_MERGE_VERDICT verdict;
  PT_NODE *at;
};

/* A pt_dblink_merge_walk_on callback. A term must be a key. */
static bool
pt_dblink_merge_check_on_term (PARSER_CONTEXT * parser, PT_NODE * term, PT_NODE * target_col, PT_NODE * source_col,
			       void *arg)
{
  PT_DBLINK_MERGE_ON_CHECK *check = (PT_DBLINK_MERGE_ON_CHECK *) arg;

  if (source_col == NULL)
    {
      check->verdict = PT_DBLINK_MERGE_REJECT_ON;
      check->at = term;
      return false;
    }
  if (!PT_NAME_INFO_IS_FLAGED (source_col, PT_NAME_INFO_DOT_NAME))
    {
      check->verdict = PT_DBLINK_MERGE_REJECT_SOURCE_NAME;
      check->at = source_col;
      return false;
    }
  check->num_keys++;
  return true;
}

/* Every AND-ed term of the ON is a key (pt_dblink_merge_on_key), and there is a key */
static PT_DBLINK_MERGE_VERDICT
pt_dblink_merge_check_on (PARSER_CONTEXT * parser, PT_NODE * cond, PT_DBLINK_MERGE_REFS * refs, PT_NODE ** at)
{
  PT_DBLINK_MERGE_ON_CHECK check;

  memset (&check, 0, sizeof (check));

  if (!pt_dblink_merge_walk_on (parser, cond, refs, pt_dblink_merge_check_on_term, &check))
    {
      if (check.at != NULL)
	{
	  *at = check.at;
	}
      return check.verdict;
    }

  if (check.num_keys == 0)
    {
      if (cond != NULL)
	{
	  *at = cond;
	}
      return PT_DBLINK_MERGE_REJECT_ON;
    }

  return PT_DBLINK_MERGE_ADMIT;
}

/* Every SET assignment writes one target column with a value pt_dblink_merge_check_value admits.
 * The list is walked directly. pt_get_next_assignment () reads any LHS that is not a PT_NAME as a
 * multi-column one. */
static PT_DBLINK_MERGE_VERDICT
pt_dblink_merge_check_set (PARSER_CONTEXT * parser, PT_NODE * assignments, PT_DBLINK_MERGE_READS * reads, PT_NODE ** at)
{
  PT_NODE *assign, *lhs;
  PT_DBLINK_MERGE_VERDICT verdict;

  for (assign = assignments; assign != NULL; assign = assign->next)
    {
      if (assign->node_type != PT_EXPR || assign->info.expr.op != PT_ASSIGN || assign->info.expr.arg1 == NULL)
	{
	  *at = assign;
	  return PT_DBLINK_MERGE_REJECT_SHAPE;
	}

      /* Anything but a target column is a multi-column (c1, c2) = (...) LHS. One value per
       * placeholder cannot carry it. */
      lhs = assign->info.expr.arg1;
      if (pt_dblink_merge_value_leaf (lhs, &reads->refs) != PT_DBLINK_LEAF_REMOTE)
	{
	  *at = assign;
	  return PT_DBLINK_MERGE_REJECT_SHAPE;
	}

      verdict = pt_dblink_merge_check_value (parser, assign->info.expr.arg2, reads, at);
      if (verdict != PT_DBLINK_MERGE_ADMIT)
	{
	  return verdict;
	}
    }

  return PT_DBLINK_MERGE_ADMIT;
}

/* Every INSERT column is a target column. Name resolution has filled in the list an INSERT
 * omits. */
static PT_DBLINK_MERGE_VERDICT
pt_dblink_merge_check_attrs (PT_NODE * attrs, PT_DBLINK_MERGE_READS * reads, PT_NODE ** at)
{
  PT_NODE *attr;

  for (attr = attrs; attr != NULL; attr = attr->next)
    {
      if (pt_dblink_merge_value_leaf (attr, &reads->refs) != PT_DBLINK_LEAF_REMOTE)
	{
	  *at = attr;
	  return PT_DBLINK_MERGE_REJECT_SHAPE;
	}
    }

  return PT_DBLINK_MERGE_ADMIT;
}

/* The INSERT row is one VALUES list whose values pt_dblink_merge_check_value admits */
static PT_DBLINK_MERGE_VERDICT
pt_dblink_merge_check_values (PARSER_CONTEXT * parser, PT_NODE * value_clauses, PT_DBLINK_MERGE_READS * reads,
			      PT_NODE ** at)
{
  PT_NODE *val;
  PT_DBLINK_MERGE_VERDICT verdict;

  if (value_clauses == NULL || value_clauses->next != NULL
      || value_clauses->info.node_list.list_type == PT_IS_DEFAULT_VALUE)
    {
      if (value_clauses != NULL)
	{
	  *at = value_clauses;
	}
      return PT_DBLINK_MERGE_REJECT_SHAPE;
    }

  for (val = value_clauses->info.node_list.list; val != NULL; val = val->next)
    {
      verdict = pt_dblink_merge_check_value (parser, val, reads, at);
      if (verdict != PT_DBLINK_MERGE_ADMIT)
	{
	  return verdict;
	}
    }

  return PT_DBLINK_MERGE_ADMIT;
}

/* what pt_dblink_merge_check_keys_kept carries over pt_dblink_merge_walk_on */
typedef struct pt_dblink_merge_kept_check PT_DBLINK_MERGE_KEPT_CHECK;
struct pt_dblink_merge_kept_check
{
  PT_MERGE_INFO *merge;
  PT_DBLINK_MERGE_VERDICT verdict;
  PT_NODE *at;
};

/* A pt_dblink_merge_walk_on callback. Do the clauses keep this key as the source row has it? The
 * sink sends one MERGE per source row, so a row whose key one statement writes can be matched by
 * a later source row. One MERGE over the whole source decides every row's match before any write.
 * The engine does not refuse a SET of an ON column, so the gate refuses it. An INSERT must write
 * the key's target column with the key's source column. Source keys are distinct (the sink checks
 * before sending), so a row that keeps its key meets no later source row. */
static bool
pt_dblink_merge_check_key_kept (PARSER_CONTEXT * parser, PT_NODE * term, PT_NODE * target_col, PT_NODE * source_col,
				void *arg)
{
  PT_DBLINK_MERGE_KEPT_CHECK *check = (PT_DBLINK_MERGE_KEPT_CHECK *) arg;
  PT_MERGE_INFO *merge = check->merge;
  PT_NODE *assign, *attr, *val;
  bool written;

  if (source_col == NULL)
    {
      /* the gate rejects any other term first (pt_dblink_merge_check_on) */
      assert (source_col != NULL);
      return true;
    }

  /* the SET LHS and the INSERT columns are target columns (pt_dblink_merge_check_set,
   * _check_attrs) */
  for (assign = merge->update.assignment; assign != NULL; assign = assign->next)
    {
      if (pt_name_equal (parser, assign->info.expr.arg1, target_col))
	{
	  check->verdict = PT_DBLINK_MERGE_REJECT_SET_KEY;
	  check->at = assign;
	  return false;
	}
    }

  if (merge->insert.value_clauses == NULL)
    {
      return true;
    }

  /* Every value written to the key's target column. A column named twice is checked at each
   * place. */
  written = false;
  check->at = merge->insert.value_clauses;
  for (attr = merge->insert.attr_list, val = merge->insert.value_clauses->info.node_list.list;
       attr != NULL && val != NULL; attr = attr->next, val = val->next)
    {
      if (!pt_name_equal (parser, attr, target_col))
	{
	  continue;
	}

      if (!pt_name_equal (parser, val, source_col))
	{
	  written = false;
	  check->at = val;
	  break;
	}
      written = true;
    }
  if (!written)
    {
      check->verdict = PT_DBLINK_MERGE_REJECT_INSERT_KEY;
      return false;
    }

  return true;
}

/* Every ON key is kept as the source row has it (pt_dblink_merge_check_key_kept) */
static PT_DBLINK_MERGE_VERDICT
pt_dblink_merge_check_keys_kept (PARSER_CONTEXT * parser, PT_MERGE_INFO * merge, PT_DBLINK_MERGE_REFS * refs,
				 PT_NODE ** at)
{
  PT_DBLINK_MERGE_KEPT_CHECK check;

  check.merge = merge;
  check.verdict = PT_DBLINK_MERGE_ADMIT;
  check.at = NULL;

  if (!pt_dblink_merge_walk_on (parser, merge->search_cond, refs, pt_dblink_merge_check_key_kept, &check))
    {
      if (check.at != NULL)
	{
	  *at = check.at;
	}
      return check.verdict;
    }

  return PT_DBLINK_MERGE_ADMIT;
}

/*
 * pt_dblink_merge_is_inscope () - Can a remote MERGE whose source is local go to the value-push
 *   sink?
 *   return: true when it can; otherwise a reason is raised and false returned
 *   parser(in): parser context
 *   merge(in): the statement's remote_stmt_as_written, name-resolved and not type-checked
 *
 * Note: the checks run in clause order and the first reason found is raised. It is raised on the
 *   node the reason is found at, or on the statement when a check names none. Whether the clauses
 *   keep the ON keys is checked last, as it needs keys and clauses of an admitted shape. The key
 *   types are checked before the gate, on the type-checked statement
 *   (pt_dblink_merge_check_key_types). The walk that builds the source SELECT reports only the
 *   source columns of the shapes admitted here.
 *
 *   The gate reads the clauses as they are sent. Type checking folds some INSERT values it can
 *     compute here. ROW_COUNT () becomes this session's count, for one. The folded value would pass
 *     the gate, while the call is not a shape it admits.
 */
bool
pt_dblink_merge_is_inscope (PARSER_CONTEXT * parser, PT_NODE * merge)
{
  PT_MERGE_INFO *info = &merge->info.merge;
  PT_DBLINK_MERGE_READS reads;
  PT_DBLINK_MERGE_VERDICT verdict;
  PT_NODE *at = merge;

  /* Only mq_translate () fills check_where and insert.class_where, from a view's check option and
   * WHERE, and a remote DML skips it (db_vdb.c). So the gate and the bind walk need not look at
   * them. */
  assert (info->check_where == NULL && info->insert.class_where == NULL);

  memset (&reads, 0, sizeof (reads));
  pt_dblink_merge_init_refs (merge, &reads.refs);

  verdict = pt_dblink_merge_check_on (parser, info->search_cond, &reads.refs, &at);
  if (verdict == PT_DBLINK_MERGE_ADMIT
      && (info->update.search_cond != NULL || info->update.has_delete || info->insert.search_cond != NULL))
    {
      verdict = PT_DBLINK_MERGE_REJECT_WHERE;
      if (info->update.search_cond != NULL)
	{
	  at = info->update.search_cond;
	}
      else if (info->update.del_search_cond != NULL)
	{
	  at = info->update.del_search_cond;
	}
      else if (info->insert.search_cond != NULL)
	{
	  at = info->insert.search_cond;
	}
    }
  if (verdict == PT_DBLINK_MERGE_ADMIT)
    {
      verdict = pt_dblink_merge_check_set (parser, info->update.assignment, &reads, &at);
    }
  if (verdict == PT_DBLINK_MERGE_ADMIT)
    {
      verdict = pt_dblink_merge_check_attrs (info->insert.attr_list, &reads, &at);
    }
  if (verdict == PT_DBLINK_MERGE_ADMIT && info->insert.value_clauses != NULL)
    {
      verdict = pt_dblink_merge_check_values (parser, info->insert.value_clauses, &reads, &at);
    }
  if (verdict == PT_DBLINK_MERGE_ADMIT)
    {
      verdict = pt_dblink_merge_check_keys_kept (parser, info, &reads.refs, &at);
    }

  if (verdict != PT_DBLINK_MERGE_ADMIT)
    {
      assert (at != NULL);
      PT_ERRORf (parser, at, "%s", pt_dblink_merge_reject_msg (verdict));
      return false;
    }

  return true;
}

static void
pt_convert_dblink_merge_query (PARSER_CONTEXT * parser, PT_NODE * node, SERVER_NAME_LIST * snl)
{
  PT_NODE *target, *source;
  bool remote_target = false;

  target = node->info.merge.into;
  source = node->info.merge.using_clause;

  parser_walk_tree (parser, node, pt_convert_dblink_synonym, NULL, NULL, NULL);
  if (pt_has_error (parser))
    {
      return;
    }

  if (target->info.spec.remote_server_name)
    {
      remote_target = true;
    }

  if (remote_target && !snl->defer_remote_target)
    {
      parser_walk_tree (parser, source, pt_get_server_name_list, snl, NULL, NULL);
      /* A source that reads no local table reads remote tables only, or no table at all, e.g.
       * USING (SELECT 1 AS id) s. The remote server can compute either, so it is sent as text.
       * Host variables in it are bound there as in any remote statement sent as text. */
      if (snl->local_cnt > 0)
	{
	  /* The source reads local tables. It is evaluated here, and each row is sent as one MERGE.
	   * Its shapes are checked after the semantic check (pt_dblink_merge_is_inscope). A source
	   * that also reads remote tables keeps the sink only if they are on the target's server
	   * (pt_convert_dblink_dml_query). One that reads DBLINK () is refused there. */
	  snl->sink_kind = DBLINK_REMOTE_SINK_MERGE_LOCAL_SRC;
	}
    }

  pt_convert_dblink_dml_query (parser, node, (int) (remote_target == false), (int) (remote_target == true), snl);
}

static void
pt_convert_dblink_insert_query (PARSER_CONTEXT * parser, PT_NODE * node, SERVER_NAME_LIST * snl)
{
  PT_NODE *spec;
  int remote_ins = 0;
  bool is_insert = true;

  parser_walk_tree (parser, node, pt_convert_dblink_synonym, &is_insert, NULL, NULL);
  if (pt_has_error (parser))
    {
      return;
    }

  spec = node->info.insert.spec;
  if (spec->info.spec.remote_server_name)
    {
      remote_ins = 1;
    }

  /* remote INSERT ... SELECT from a local source. REPLACE and ON DUPLICATE KEY UPDATE take the same
   * sink. Whether the ON DUPLICATE KEY UPDATE assignments can be sent is judged after name
   * resolution, by pt_dblink_dml_check_sink (). */
  if (remote_ins && pt_get_subquery_of_insert_select (node) != NULL)
    {
      snl->sink_kind = DBLINK_REMOTE_SINK_INSERT_SELECT;
    }

  pt_convert_dblink_dml_query (parser, node, (remote_ins == 0), remote_ins, snl);

  return;
}

/* ==========================================================================================================
 * remote DELETE / UPDATE + local subquery carve-out -- same-server conversion, diagnostics.
 * Entry: pt_dblink_dml_settle_sink (from pt_convert_dblink_dml_query).
 * The shape of the statement is judged after name resolution, by pt_dblink_dml_check_sink ()
 * (semantic_check.c).
 * ========================================================================================================== */

/*
 * pt_dblink_find_remote_spec () - walk pre: set *arg when a remote (tbl@srv) spec remains.
 *   Same-server rewrite turns those into dblink derived tables. Name resolution leaves flat_entity_list /
 *   spec.id unset on a spec expecting that rewrite, so a leftover reaches the optimizer half-built and crashes.
 */
static PT_NODE *
pt_dblink_find_remote_spec (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (node->node_type == PT_SPEC && node->info.spec.remote_server_name != NULL)
    {
      *found = true;
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * pt_dblink_find_remote_table () - walk pre: set *arg when a spec names a table of a remote server, as
 *   <table>@<server> or by a synonym of one. A synonym is still a local name here: the rewrite turns it into
 *   the remote table.
 */
static PT_NODE *
pt_dblink_find_remote_table (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;
  PT_NODE *name;
  MOP synonym_mop;

  *continue_walk = PT_CONTINUE_WALK;

  if (node->node_type != PT_SPEC)
    {
      return node;
    }

  name = node->info.spec.entity_name;
  if (node->info.spec.remote_server_name != NULL)
    {
      *found = true;
    }
  /* a class locked by the transaction is not a synonym, as pt_convert_dblink_synonym () takes it */
  else if (name != NULL && name->node_type == PT_NAME && name->info.name.original != NULL
	   && name->info.name.original[0] != '\0' && !(node->info.spec.flag & PT_SPEC_FLAG_NOT_SYNONYM)
	   && (name->info.name.resolved != NULL || !pt_is_locked_class_name (name->info.name.original)))
    {
      char target_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };
      char qualified_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };
      const char *lookup_name;

      lookup_name = pt_dblink_synonym_lookup_name (name, qualified_name, sizeof (qualified_name));
      /* a name longer than any synonym name can be is no synonym */
      synonym_mop = (lookup_name != NULL) ? db_find_synonym (lookup_name) : NULL;
      if (synonym_mop == NULL)
	{
	  if (lookup_name != NULL && er_errid () == ER_SYNONYM_NOT_EXIST)
	    {
	      er_clear ();
	    }
	}
      else if (db_get_synonym_target_name (synonym_mop, target_name, DB_MAX_IDENTIFIER_LENGTH) != NULL
	       && strchr (target_name, '@') != NULL)
	{
	  *found = true;
	}
    }

  if (*found)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/* the sink-relevant subtrees of a remote DML statement. DELETE carries one local subquery in WHERE; UPDATE
 * carries that plus one per SET assignment, so every walk below has to cover both. */
static void
pt_dblink_dml_sink_trees (PT_NODE * node, PT_NODE ** cond, PT_NODE ** assigns)
{
  *cond = NULL;
  *assigns = NULL;

  if (node->node_type == PT_DELETE)
    {
      *cond = node->info.delete_.search_cond;
    }
  else if (node->node_type == PT_UPDATE)
    {
      *cond = node->info.update.search_cond;
      *assigns = node->info.update.assignment;
    }
}

/* true when a sink subtree still holds an unrewritten remote (tbl@srv) spec. Re-checked (conversion changes it). */
static bool
pt_dblink_dml_has_remote_spec (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *cond, *assigns;
  bool found = false;

  pt_dblink_dml_sink_trees (node, &cond, &assigns);
  parser_walk_tree (parser, cond, pt_dblink_find_remote_spec, &found, NULL, NULL);
  if (!found && assigns != NULL)
    {
      parser_walk_tree (parser, assigns, pt_dblink_find_remote_spec, &found, NULL, NULL);
    }

  return found;
}

/* Walks the source subtrees of an INSERT, DELETE, UPDATE or MERGE, the ones a sink reads locally. Counting
 * the source servers and converting the same-server remote specs both go through here, so the two
 * always look at the same trees.
 * The shape of the WHERE is judged later, after name resolution, so all of it is walked. */
static void
pt_dblink_dml_walk_source (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE_WALK_FUNCTION pre_function,
			   SERVER_NAME_LIST * snl)
{
  PT_NODE *cond, *assigns;

  if (node->node_type == PT_INSERT)
    {
      /* Walk every row of VALUES, not only the first. Each row is a PT_NODE_LIST chained by next.
       * The walk follows next and descends into each row's list. INSERT ... SELECT has one such node. */
      parser_walk_tree (parser, node->info.insert.value_clauses, pre_function, snl, NULL, NULL);
      return;
    }

  /* A MERGE reads its source in the USING. The shapes of its clauses are judged after name
   * resolution (pt_dblink_merge_is_inscope). */
  if (node->node_type == PT_MERGE)
    {
      parser_walk_tree (parser, node->info.merge.using_clause, pre_function, snl, NULL, NULL);
      return;
    }

  pt_dblink_dml_sink_trees (node, &cond, &assigns);

  if (cond != NULL)
    {
      parser_walk_tree (parser, cond, pre_function, snl, NULL, NULL);
    }
  if (assigns != NULL)
    {
      parser_walk_tree (parser, assigns, pre_function, snl, NULL, NULL);
    }
}

/* sink-subtree remote-server count delta. It is the sub_sel_server_cnt of a remote INSERT SELECT,
 * DELETE, UPDATE or MERGE. May overlap the caller's full walk. That is harmless. server_cnt is only tested
 * for having changed, and local_cnt for being nonzero. distinct_cnt (tested == 1) cannot be
 * inflated, as pt_get_server_name_list skips the increment when the name is already stored. */
static int
pt_dblink_dml_subq_servers (PARSER_CONTEXT * parser, PT_NODE * node, SERVER_NAME_LIST * snl, int server_cnt_before)
{
  pt_dblink_dml_walk_source (parser, node, pt_get_server_name_list, snl);

  return snl->server_cnt - server_cnt_before;
}

/* Same-server mixed sink subquery. Rewrites the embedded remote specs to dblink derived tables.
 * INSERT SELECT, DELETE, UPDATE and MERGE all convert here. No runtime change is needed. The
 * sink's aptr already compiles whatever subquery it is handed. For INSERT SELECT, the mq_translate run on the
 * SELECT subquery in pt_semantic_check (semantic_check.c) marks the derived queries as sub-queries,
 * so XASL generation runs them. Clears sink_kind when the source is not local-mixed. An INSERT
 * SELECT that reads one shared remote server then takes the serialized pushdown, and a cross-server
 * mix falls to the existing rejections. */
static void
pt_dblink_dml_convert_specs (PARSER_CONTEXT * parser, PT_NODE * node, SERVER_NAME_LIST * snl)
{
  bool had_dblink_before;

  if (!(snl->local_cnt > 0 && snl->distinct_cnt == 1))
    {
      snl->sink_kind = DBLINK_REMOTE_SINK_NONE;
      return;
    }

  had_dblink_before = snl->has_dblink_query;

  pt_dblink_dml_walk_source (parser, node, pt_check_sub_query_spec, snl);

  /* Rewrite flips has_dblink_query, as a derived dblink looks like dblink (). Restore it unless one
   * was already present. No sink is exempt from the has_dblink_query rejection in
   * pt_convert_dblink_dml_query (). */
  if (!had_dblink_before)
    {
      snl->has_dblink_query = false;
    }
}

/* true when this statement is routed to one of the local-subquery sinks (DELETE or UPDATE). */
static bool
pt_dblink_dml_is_local_subq_sink (const SERVER_NAME_LIST * snl)
{
  return (snl->sink_kind == DBLINK_REMOTE_SINK_DELETE_LOCAL_SUBQ
	  || snl->sink_kind == DBLINK_REMOTE_SINK_UPDATE_LOCAL_SUBQ);
}

/* the statement word this carve-out's messages use. Both spellings appear ("remote DELETE", "delete target"),
 * so they come from one place. */
const char *
pt_dblink_dml_stmt_name (const PT_NODE * node, bool lower)
{
  switch (node->node_type)
    {
    case PT_UPDATE:
      return lower ? "update" : "UPDATE";
    case PT_MERGE:
      return lower ? "merge" : "MERGE";
    case PT_INSERT:
      if (node->info.insert.do_replace)
	{
	  return lower ? "replace" : "REPLACE";
	}
      return lower ? "insert" : "INSERT";
    default:
      break;
    }

  return lower ? "delete" : "DELETE";
}

/* Post-confirmation rejects (LIMIT, ORDER BY). A same-server all-remote statement keeps both
 * through the full pushdown, so they are refused only once the sink is confirmed. A qualifier that
 * does not name the target is refused by name resolution.
 * return: true if an error was raised */
static bool
pt_dblink_dml_reject_confirmed (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * upd_spec)
{
  bool is_update = (node->node_type == PT_UPDATE);
  PT_NODE *limit = is_update ? node->info.update.limit : node->info.delete_.limit;
  /* DELETE has no ORDER BY to reject -- the grammar does not accept one. */
  PT_NODE *order_by = is_update ? node->info.update.order_by : NULL;
  const char *stmt = pt_dblink_dml_stmt_name (node, false);
  char errmsg[256];

  /* One statement goes out per local value, so a clause that speaks for the whole statement has no
   * single statement to act on. The plan carries only the SET text and one WHERE key, so a clause left
   * in place would just vanish. Refuse it here instead. */
  if (limit != NULL)
    {
      snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with a local subquery does not support LIMIT", stmt);
      PT_ERRORc (parser, upd_spec, errmsg);
      return true;
    }

  if (order_by != NULL)
    {
      snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with a local subquery does not support ORDER BY", stmt);
      PT_ERRORc (parser, upd_spec, errmsg);
      return true;
    }

  return false;
}

/* Carve-out decline reasons, ahead of the generic catch-all (caller requires local_cnt > 0).
 * return: true if an error was raised */
static bool
pt_dblink_dml_reject_declined (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * upd_spec)
{
  PT_NODE *spec = (node->node_type == PT_UPDATE) ? node->info.update.spec : node->info.delete_.spec;
  const char *stmt = pt_dblink_dml_stmt_name (node, false);
  char errmsg[256];

  if (spec->next != NULL)
    {
      snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with a local subquery supports only a single "
		"FROM table", stmt);
      PT_ERRORc (parser, upd_spec, errmsg);
      return true;
    }

  if (pt_dblink_dml_has_remote_spec (parser, node))
    {
      /* "WHERE subquery" for DELETE, plain "subquery" for UPDATE (whose subquery may sit in SET). The DELETE
       * spelling is kept byte-identical: it is shipped behavior, and this change has no reason to reword it. */
      snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with a local subquery only supports a %ssubquery "
		"that mixes local tables with a remote table on the %s target's own server", stmt,
		(node->node_type == PT_UPDATE) ? "" : "WHERE ", pt_dblink_dml_stmt_name (node, true));
      PT_ERRORc (parser, upd_spec, errmsg);
      return true;
    }

  return false;
}

/* A DBLINK () is refused in every remote DML, with or without a local table beside it, so the
 * message names no such condition. It names the ON DUPLICATE KEY UPDATE clause when only that
 * clause reads the DBLINK (). */
static void
pt_dblink_dml_reject_dblink (PARSER_CONTEXT * parser, PT_NODE * node, bool odku_only_dblink, PT_NODE * loc)
{
  char errmsg[128];

  if (odku_only_dblink)
    {
      PT_ERROR (parser, loc, "dblink: remote INSERT does not support a DBLINK () in ON DUPLICATE KEY UPDATE");
      return;
    }

  snprintf (errmsg, sizeof (errmsg), "dblink: remote %s does not support a DBLINK () source",
	    pt_dblink_dml_stmt_name (node, false));
  PT_ERRORc (parser, loc, errmsg);
}

/* The mixed local/remote rejection, in the voice of the declines above. A DELETE or an UPDATE gets
 * here when no decline above names its cause. A DBLINK () the statement reads is named first, and
 * otherwise the bare sentence is all there is to say. The shape of a sink statement is not judged
 * here. pt_dblink_dml_check_sink () refuses it after name resolution. */
static void
pt_dblink_dml_reject_mixed_ref (PARSER_CONTEXT * parser, PT_NODE * node, SERVER_NAME_LIST * snl, int odku_local_cnt,
				int odku_new_servers, bool odku_only_dblink, PT_NODE * loc)
{
  const char *stmt = pt_dblink_dml_stmt_name (node, false);
  char errmsg[256];

  switch (node->node_type)
    {
    case PT_INSERT:
      /* A local table only in the ON DUPLICATE KEY UPDATE clause keeps the common message. The source is not
       * local, so neither sentence below would name the cause. */
      if (snl->local_cnt <= odku_local_cnt)
	{
	  break;
	}
      /* Spelled out rather than composed below: INSERT's local side is a SELECT source, not a subquery,
       * and the name that sentence composes covers UPDATE and DELETE only. */
      if (pt_get_subquery_of_insert_select (node) == NULL)
	{
	  snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with local data supports only %s ... SELECT", stmt,
		    stmt);
	  PT_ERRORc (parser, loc, errmsg);
	  return;
	}
      /* For a SELECT source the DBLINK () is named first, as DELETE and UPDATE below name it. One
       * that only the ON DUPLICATE KEY UPDATE clause reads names that clause instead. */
      if (snl->has_dblink_query)
	{
	  pt_dblink_dml_reject_dblink (parser, node, odku_only_dblink, loc);
	  return;
	}
      /* Blamed only when the clause is what refuses the statement: a local table in it, with or
       * without a server only it reads. A source that reads another server itself is refused
       * whatever the clause holds. */
      if (odku_local_cnt > 0 && snl->distinct_cnt - odku_new_servers == 1)
	{
	  PT_ERROR (parser, loc, "dblink: remote INSERT with local data supports only constants, source columns "
		    "and + - * / over target columns in ON DUPLICATE KEY UPDATE");
	  return;
	}
      /* What is left is a source that reads another server too. The sink reads a remote table only
       * through the server of the target. */
      snprintf (errmsg, sizeof (errmsg), "dblink: remote %s with local data supports only a source that mixes "
		"local tables with a remote table on the %s target's own server", stmt,
		pt_dblink_dml_stmt_name (node, true));
      PT_ERRORc (parser, loc, errmsg);
      return;

    case PT_DELETE:
    case PT_UPDATE:
    case PT_MERGE:
      if (snl->has_dblink_query)
	{
	  pt_dblink_dml_reject_dblink (parser, node, false, loc);
	  return;
	}
      break;

    default:
      break;
    }

  PT_ERROR (parser, loc, "dblink: this combination of local and remote references is not supported");
}

/* Stops at the first table that an INSERT ... SELECT source reads. A local derived table is walked
 * into, as it reads a table only when its own query does. */
static PT_NODE *
pt_dblink_insert_source_find_table (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *reads_table = (bool *) arg;

  if (node->node_type != PT_SPEC)
    {
      return node;
    }

  if (node->info.spec.derived_table != NULL && node->info.spec.remote_server_name == NULL
      && node->info.spec.derived_table_type != PT_DERIVED_DBLINK_TABLE)
    {
      return node;
    }

  *reads_table = true;
  *continue_walk = PT_STOP_WALK;
  return node;
}

/* true when the source of an INSERT ... SELECT reads no table, a local derived table of no table
 * aside */
static bool
pt_dblink_insert_source_reads_no_table (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *query = pt_get_subquery_of_insert_select (node);
  bool reads_table = false;

  if (query == NULL)
    {
      return false;
    }

  parser_walk_tree (parser, query, pt_dblink_insert_source_find_table, &reads_table, NULL, NULL);
  return !reads_table;
}

/* Settle carve-out: convert same-server mix, keep sink only if no remote left, then diagnose.
 * INSERT SELECT takes the convert step, and leaves the sink when its source reads no local table
 * and either reads no table at all or has an ON DUPLICATE KEY UPDATE clause. The keep and diagnose
 * steps are for DELETE and UPDATE.
 * After counter walks, before generic local-mixed-remote rejection.
 * return: true if an error was raised */
static bool
pt_dblink_dml_settle_sink (PARSER_CONTEXT * parser, PT_NODE * node, SERVER_NAME_LIST * snl, PT_NODE * upd_spec,
			   int sub_sel_server_cnt, int local_upd, int remote_upd)
{
  /* Same-server mixed sink subquery: convert the embedded remote specs first. */
  if (snl->sink_kind != DBLINK_REMOTE_SINK_NONE && sub_sel_server_cnt > 0)
    {
      pt_dblink_dml_convert_specs (parser, node, snl);
    }

  /* A source that reads no table has nothing local to send. Such a statement goes to the remote
   * whole, as INSERT ... VALUES, UPDATE and DELETE do. The remote computes every value of it
   * (DATABASE (), a function), with an ON DUPLICATE KEY UPDATE clause or without.
   * A source that reads a remote table and no local table has lost the sink above, in
   * pt_dblink_dml_convert_specs (). A source that still has the sink here and an ON DUPLICATE KEY
   * UPDATE clause also goes as text. */
  if (snl->sink_kind == DBLINK_REMOTE_SINK_INSERT_SELECT && snl->local_cnt == 0
      && (node->info.insert.odku_assignments != NULL || pt_dblink_insert_source_reads_no_table (parser, node)))
    {
      snl->sink_kind = DBLINK_REMOTE_SINK_NONE;
    }

  /* Keep carve-out only if no remote spec remains (same-server convert only). Else clear for
   * all-remote (full pushdown) or multi-remote/dblink(). Counters alone are not enough -- walk the sink
   * subtrees. */
  if (pt_dblink_dml_is_local_subq_sink (snl))
    {
      /* Single FROM required; both set sites (DELETE and UPDATE entry) establish it. */
      assert (((node->node_type == PT_UPDATE) ? node->info.update.spec : node->info.delete_.spec)->next == NULL);

      if (!pt_dblink_dml_has_remote_spec (parser, node) && snl->local_cnt > 0 && snl->distinct_cnt == 1
	  && !snl->has_dblink_query)
	{
	  if (pt_dblink_dml_reject_confirmed (parser, node, upd_spec))
	    {
	      return true;
	    }
	}
      else
	{
	  snl->sink_kind = DBLINK_REMOTE_SINK_NONE;
	}
    }

  /* Decline diagnostics ahead of the generic catch-all. A DELETE or an UPDATE with one remote
   * target and a local reference that is not a sink has a second FROM table, or a remote table the
   * sink cannot read. For any other kind the body reads the spec of a DELETE, so the node type is
   * asked first. */
  if (remote_upd == 1 && local_upd == 0 && snl->local_cnt > 0
      && (node->node_type == PT_UPDATE || node->node_type == PT_DELETE)
      && !pt_dblink_dml_is_local_subq_sink (snl) && pt_dblink_dml_reject_declined (parser, node, upd_spec))
    {
      return true;
    }

  return false;
}

/* ===== end of the remote DELETE carve-out helpers ===== */

static void
pt_convert_dblink_delete_query (PARSER_CONTEXT * parser, PT_NODE * node, SERVER_NAME_LIST * snl)
{
  PT_NODE *target, *spec;
  int remote_del = 0, local_del = 0;

  parser_walk_tree (parser, node, pt_convert_dblink_synonym, NULL, NULL, NULL);
  if (pt_has_error (parser))
    {
      return;
    }

  target = node->info.delete_.target_classes;
  while (target)
    {
      for (spec = node->info.delete_.spec; spec; spec = spec->next)
	{
	  char *a_name = NULL, *t_name, *r_name;

	  if (spec->info.spec.range_var)
	    {
	      a_name = (char *) spec->info.spec.range_var->info.name.original;
	    }

	  t_name = (char *) target->info.name.original;
	  r_name = (char *) target->info.name.resolved;

	  if (a_name)
	    {
	      /* A synonym of a remote table named with its owner in one name, [<owner>.<synonym>]: the alias
	       * pt_convert_dblink_synonym () gave the table is the synonym without the owner. */
	      if (t_name && spec->info.spec.remote_server_name && strchr (t_name, '.') != NULL
		  && intl_identifier_casecmp (a_name, pt_get_name_with_qualifier_removed (t_name)) == 0)
		{
		  target->info.name.original = a_name;
		  t_name = a_name;
		}

	      /* checking alias for remote/local table */
	      if ((t_name && strcmp (a_name, t_name) == 0) || ((r_name && strcmp (a_name, r_name) == 0)))
		{
		  if (spec->info.spec.remote_server_name)
		    {
		      remote_del++;
		    }
		  else
		    {
		      local_del++;
		    }
		  break;
		}
	    }
	  else
	    {
	      if (spec->info.spec.entity_name && t_name
		  && strcmp (spec->info.spec.entity_name->info.name.original, t_name) == 0)
		{
		  if (spec->info.spec.remote_server_name)
		    {
		      remote_del++;
		    }
		  else
		    {
		      local_del++;
		    }
		  break;
		}
	    }
	}

      if (spec == NULL)
	{
	  /* not matched: error case */
	  PT_ERRORmf (parser, node->info.delete_.spec, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CLASS_DOES_NOT_EXIST,
		      target->info.name.original);
	  return;
	}

      target = target->next;
    }

  /* Optimistic sink: single remote DELETE target. Refined in pt_convert_dblink_dml_query, where a
   * statement with a local subquery keeps it and any other is cleared.
   *
   * spec->next == NULL is required too. The sink pushes a single-table DELETE, so a second FROM
   * spec would be dropped silently and the remote rows deleted without the join the statement asks
   * for.
   *
   * LIMIT is rejected in pt_convert_dblink_dml_query, not here. This gate cannot yet tell the
   * local-subquery form from a same-server all-remote one, which keeps working through full
   * pushdown. */
  if (remote_del == 1 && local_del == 0 && node->info.delete_.spec->next == NULL)
    {
      snl->sink_kind = DBLINK_REMOTE_SINK_DELETE_LOCAL_SUBQ;
    }

  pt_convert_dblink_dml_query (parser, node, local_del, remote_del, snl);

  return;
}

static void
pt_convert_dblink_update_query (PARSER_CONTEXT * parser, PT_NODE * node, SERVER_NAME_LIST * snl)
{
  int local_upd = 0, remote_upd = 0;
  int error;

  parser_walk_tree (parser, node, pt_convert_dblink_synonym, NULL, NULL, NULL);
  if (pt_has_error (parser))
    {
      return;
    }

  error = pt_check_update_set (parser, node, &local_upd, &remote_upd);

  if (error != NO_ERROR)
    {
      return;
    }

  /* Optimistic sink: single remote UPDATE target. The local subquery may sit in WHERE, in the SET
   * assignments, or in both. Refined in pt_convert_dblink_dml_query (pt_dblink_dml_settle_sink),
   * same as DELETE. A plain remote UPDATE has no local reference, is cleared there and keeps the
   * ordinary pushdown path.
   *
   * The single-spec requirement keeps a real join out. */
  if (remote_upd == 1 && local_upd == 0 && node->info.update.spec != NULL && node->info.update.spec->next == NULL)
    {
      snl->sink_kind = DBLINK_REMOTE_SINK_UPDATE_LOCAL_SUBQ;
    }

  pt_convert_dblink_dml_query (parser, node, local_upd, remote_upd, snl);

  return;
}

static PT_NODE *pt_convert_select (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

static PT_NODE *
pt_check_sub_query_spec (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *list, *spec;
  PT_NODE *sub_sel = NULL;
  SERVER_NAME_LIST *snl = (SERVER_NAME_LIST *) arg;

  if (node->node_type != PT_SPEC)
    {
      return node;
    }

  list = node;

  while (list)
    {
      if (list->info.spec.derived_table)
	{
	  sub_sel = list->info.spec.derived_table;
	}

      if (list->info.spec.remote_server_name)
	{
	  sub_sel = parser_new_node (parser, PT_SELECT);
	  sub_sel->info.query.q.select.list = parser_new_node (parser, PT_VALUE);
	  sub_sel->info.query.q.select.list->type_enum = PT_TYPE_STAR;
	  spec = parser_new_node (parser, PT_SPEC);
	  spec->info.spec.only_all = PT_ONLY;
	  spec->info.spec.meta_class = PT_CLASS;
	  spec->info.spec.remote_server_name = list->info.spec.remote_server_name;
	  spec->info.spec.entity_name = list->info.spec.entity_name;
	  /* entity_name moves inside, so an unaliased spec would keep no name of its own and only answer to
	   * the exposed name generated later. Anything resolving a qualifier reads range_var ?: entity_name,
	   * so leave the table name there -- a copy, since the inner spec now owns the original. */
	  if (list->info.spec.range_var == NULL)
	    {
	      list->info.spec.range_var = parser_copy_tree (parser, list->info.spec.entity_name);
	    }
	  list->info.spec.remote_server_name = NULL;
	  list->info.spec.entity_name = NULL;
	  sub_sel->info.query.q.select.from = spec;
	  list->info.spec.derived_table = sub_sel;
	  list->info.spec.derived_table_type = PT_IS_SUBQUERY;

	  /* The statement did not ask for this derived table - it is generated so that the
	   * DML rewrite can treat the remote source as a subquery.  Mark both halves so the
	   * name resolution can tell it apart from a subquery the statement wrote, and keep
	   * it transparent to the remote invisible columns the statement references.
	   *
	   * Its star expansion carries invisible-marked names into the select list
	   * (pt_dblink_spec_star_passes_invisible ()).  That mark is a bit of its own, so the
	   * compiler's hidden-column readers never see it. */
	  spec->info.spec.flag = (PT_SPEC_FLAG) (spec->info.spec.flag | PT_SPEC_FLAG_DBLINK_DML_SRC);
	  list->info.spec.flag = (PT_SPEC_FLAG) (list->info.spec.flag | PT_SPEC_FLAG_DBLINK_DML_SRC);
	}

      if (sub_sel && sub_sel->node_type == PT_SELECT)
	{
	  if (parser_walk_tree (parser, sub_sel, NULL, NULL, pt_convert_select, snl))
	    {
	      parser_walk_tree (parser, sub_sel, pt_check_dblink_query, NULL, NULL, NULL);
	    }
	}

      list = list->next;
    }

  return node;
}

/*
 * pt_setup_dblink_sink_spec () - Build PT_DBLINK_TABLE_DML sink on spec (any remote DML sink).
 *   Allocates wrapper, peels owner (server->next), frees snl server nodes, re-resolves connection.
 *   On missing remote_server_name sets a parser error and returns (every caller returns right after this).
 */
static void
pt_setup_dblink_sink_spec (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * spec, SERVER_NAME_LIST * snl)
{
  PT_NODE *server = spec->info.spec.remote_server_name;
  PT_NODE *ct;
  int i;

  if (server == NULL)
    {
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UPDATE_DERIVED_TABLE);
      return;
    }
  if (server->node_type == PT_DBLINK_TABLE_DML)
    {
      return;			/* already converted */
    }

  ct = parser_new_node (parser, PT_DBLINK_TABLE_DML);
  if (!ct)
    {
      PT_ERRORmf (parser, ct, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_OUT_OF_MEMORY, sizeof (PT_NODE));
      return;
    }

  ct->info.dblink_table.is_name = true;
  ct->info.dblink_table.conn = server;
  if (server->next)
    {
      assert (server->next->node_type == PT_NAME);
      ct->info.dblink_table.owner_name = server->next;
      server->next = NULL;
    }

  for (i = 0; i < snl->stored_cnt; i++)
    {
      if (snl->server[i]->next)
	{
	  parser_free_node (parser, snl->server[i]->next);
	}
      parser_free_node (parser, snl->server[i]);
    }

  spec->info.spec.remote_server_name = ct;
  pt_resolve_server_names (parser, spec);
}

/*
 * pt_convert_dblink_dml_query () - Classify remote-touching DML as local, value-push sink, or whole remote qstr.
 *   Fits none -> reject. local_upd/remote_upd: 0/1 for INSERT/MERGE, counts for DELETE/UPDATE (hence checks vs 1).
 */
static void
pt_convert_dblink_dml_query (PARSER_CONTEXT * parser, PT_NODE * node,
			     int local_upd, int remote_upd, SERVER_NAME_LIST * snl)
{
  int i;
  int tmp_server_cnt = snl->server_cnt;
  int sub_sel_server_cnt = 0;	/* remote server count in the sink subquery, set per statement kind below */
  int odku_local_cnt = 0;	/* local table count found in the ON DUPLICATE KEY UPDATE clause */
  int odku_new_servers = 0;	/* remote servers that only the ON DUPLICATE KEY UPDATE clause reads */
  bool odku_only_dblink = false;	/* that clause alone reads a DBLINK () */
  unsigned int save_custom_print;

  PT_NODE *into_spec = NULL, *upd_spec = NULL, *server;

  PARSER_VARCHAR *comment = NULL, *dml;

  /* A trigger action that changes a remote table is rewritten when it runs: the statement the remote server
   * gets holds the values of the correlation names. One that also changes a local table goes on to its
   * rejection below. */
  if (snl->defer_remote_target && remote_upd > 0 && local_upd == 0)
    {
      return;
    }

  switch (node->node_type)
    {
    case PT_INSERT:
      into_spec = node->info.insert.spec;
      if (local_upd > 0)
	{
	  /* A local target reads its remote sources through dblink scans.
	   * So they are converted right away. */
	  pt_dblink_dml_walk_source (parser, node, pt_check_sub_query_spec, snl);
	  sub_sel_server_cnt = snl->server_cnt - tmp_server_cnt;
	}
      else
	{
	  sub_sel_server_cnt = pt_dblink_dml_subq_servers (parser, node, snl, tmp_server_cnt);
	}

      /* The target is counted ahead of the ON DUPLICATE KEY UPDATE clause. Then odku_new_servers
       * counts only a server that neither the target nor the source reads. */
      parser_walk_tree (parser, into_spec, pt_get_server_name_list, snl, NULL, NULL);

      /* An ON DUPLICATE KEY UPDATE assignment can hold a subquery, so a table reference lives here
       * too. Its local specs still go into local_cnt and are also counted on their own in
       * odku_local_cnt: a sink statement usually reads a local source and has local_cnt above zero,
       * so local_cnt alone cannot tell whether the ON DUPLICATE KEY UPDATE clause holds a local
       * table too.  Walked after sub_sel_server_cnt so that count keeps meaning "remote servers in
       * the SELECT source", and for remote targets only: the local-target callback rewrites specs
       * rather than counting them, which would newly convert them. */
      if (remote_upd > 0 && node->info.insert.odku_assignments)
	{
	  int local_cnt_before = snl->local_cnt, distinct_cnt_before = snl->distinct_cnt;
	  bool had_dblink_before = snl->has_dblink_query;	/* the source's DBLINK () */

	  parser_walk_tree (parser, node->info.insert.odku_assignments, pt_get_server_name_list, snl, NULL, NULL);
	  odku_local_cnt = snl->local_cnt - local_cnt_before;
	  odku_new_servers = snl->distinct_cnt - distinct_cnt_before;
	  odku_only_dblink = !had_dblink_before && snl->has_dblink_query;
	}
      break;
    case PT_DELETE:
      upd_spec = node->info.delete_.spec;
      if (snl->sink_kind == DBLINK_REMOTE_SINK_DELETE_LOCAL_SUBQ)
	{
	  sub_sel_server_cnt = pt_dblink_dml_subq_servers (parser, node, snl, tmp_server_cnt);
	}
      break;
    case PT_UPDATE:
      upd_spec = node->info.update.spec;
      if (snl->sink_kind == DBLINK_REMOTE_SINK_UPDATE_LOCAL_SUBQ)
	{
	  sub_sel_server_cnt = pt_dblink_dml_subq_servers (parser, node, snl, tmp_server_cnt);
	}
      break;
    case PT_MERGE:
      into_spec = node->info.merge.into;
      upd_spec = node->info.merge.using_clause;
      if (snl->sink_kind == DBLINK_REMOTE_SINK_MERGE_LOCAL_SRC)
	{
	  /* The walk repeats the one pt_convert_dblink_merge_query () made. That is harmless, as
	   * pt_dblink_dml_subq_servers () says. */
	  sub_sel_server_cnt = pt_dblink_dml_subq_servers (parser, node, snl, tmp_server_cnt);
	}
      break;
    default:
      assert (false);
    }

  if (into_spec && node->node_type != PT_INSERT)
    {
      parser_walk_tree (parser, into_spec, pt_get_server_name_list, snl, NULL, NULL);
    }

  if (upd_spec)
    {
      if (local_upd > 0)
	{
	  parser_walk_tree (parser, node, pt_check_sub_query_spec, snl, NULL, NULL);
	}
      else if (remote_upd > 0)
	{
	  parser_walk_tree (parser, node, pt_get_server_name_list, snl, NULL, NULL);
	}

      parser_walk_tree (parser, upd_spec, pt_get_server_name_list, snl, NULL, NULL);
    }

  if (pt_has_error (parser))
    {
      return;
    }

  /* Settle the sink in one place, before the generic rejections below. */
  if (pt_dblink_dml_settle_sink (parser, node, snl, upd_spec, sub_sel_server_cnt, local_upd, remote_upd))
    {
      return;
    }

  /* Two rejections share this message:
   *   - odku_local_cnt > 0: a local table in the ON DUPLICATE KEY UPDATE clause, refused for every remote
   *     target, sink or not -- the clause goes out as text and the remote would resolve that name against
   *     its own tables.
   *   - local_cnt > 0 without a sink: any other local reference -- a sink statement reads a local source by
   *     design, so this one cannot apply to it.
   * pt_dblink_dml_reject_mixed_ref () words the message after the cause where it can tell it. */
  if (remote_upd > 0 && (odku_local_cnt > 0 || (snl->local_cnt > 0 && snl->sink_kind == DBLINK_REMOTE_SINK_NONE)))
    {
      pt_dblink_dml_reject_mixed_ref (parser, node, snl, odku_local_cnt, odku_new_servers, odku_only_dblink,
				      upd_spec ? upd_spec : into_spec);
      return;
    }

  if (snl->server_cnt == tmp_server_cnt || (local_upd > 0 && remote_upd == 0))
    {
      /* local only -- reached after the mixed rejection above, which requires remote_upd > 0 */
      return;
    }

  /* A sink statement is not exempt. Its source is read locally, so a DBLINK () in it reads
   * whatever server it names. One written with a URL names no server to match against the
   * target. */
  if (snl->has_dblink_query)
    {
      /* With a local table in the source, the mixed rejection decides which cause it names. */
      if (snl->local_cnt > 0)
	{
	  pt_dblink_dml_reject_mixed_ref (parser, node, snl, odku_local_cnt, odku_new_servers, odku_only_dblink,
					  upd_spec ? upd_spec : into_spec);
	  return;
	}

      pt_dblink_dml_reject_dblink (parser, node, odku_only_dblink, upd_spec ? upd_spec : into_spec);
      return;
    }

  if (snl->distinct_cnt >= 2)
    {
      PT_ERROR (parser, upd_spec ? upd_spec : into_spec, "dblink: multi-remote DML is not allowed");
      return;
    }

  /* A sink statement skips the DML text serialization (qstr stays NULL), which would ship the local
   * side to the remote server. The runtime evaluates the local side and pushes per-row statements
   * via CCI bind. */
  if (snl->sink_kind != DBLINK_REMOTE_SINK_NONE)
    {
      node->flag.cannot_prepare = 0;
      pt_setup_dblink_sink_spec (parser, node,
				 (snl->sink_kind == DBLINK_REMOTE_SINK_INSERT_SELECT
				  || snl->sink_kind == DBLINK_REMOTE_SINK_MERGE_LOCAL_SRC) ? into_spec : upd_spec, snl);
      return;
    }

  /*
   ** the query which has generic function is set flag.cannont_prepare to 1 by parser
   ** because the generic function might not be executed, 
   ** However, the dblink DML should be prepared even though it has generic function
   */
  node->flag.cannot_prepare = 0;

  /*  
   ** The target server must all be the same.
   ** Therefore, even if multiple tables are specified, only the first information is configured as PT_DBLINK_TABLE_DML.
   ** Postpone checking that "user.server" and "server" are the same.
   */
  PT_NODE *ct = parser_new_node (parser, PT_DBLINK_TABLE_DML);
  if (!ct)
    {
      PT_ERRORmf (parser, ct, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_OUT_OF_MEMORY, sizeof (PT_NODE));
      return;
    }

  PT_NODE *val = parser_new_node (parser, PT_VALUE);
  if (!val)
    {
      PT_ERRORmf (parser, val, MSGCAT_SET_PARSER_RUNTIME, MSGCAT_RUNTIME_OUT_OF_MEMORY, sizeof (PT_NODE));
      return;
    }

  val->type_enum = PT_TYPE_CHAR;
  val->info.value.string_type = ' ';

  /*
     It should be set custom print flag for excluding
     server name from table-name@server-name for pure remote SQL.
     It also should set flag not to convert to serial_next_value
     or serial_current_value for ORACLE or other DBMS.
   */

  save_custom_print = parser->custom_print;

  switch (node->node_type)
    {
    case PT_INSERT:
      comment = pt_append_bytes (parser, NULL, "/* DBLINK INSERT */ ", 20);
      break;
    case PT_UPDATE:
      comment = pt_append_bytes (parser, NULL, "/* DBLINK UPDATE */ ", 20);
      break;
    case PT_DELETE:
      comment = pt_append_bytes (parser, NULL, "/* DBLINK DELETE */ ", 20);
      break;
    case PT_MERGE:
      comment = pt_append_bytes (parser, NULL, "/* DBLINK MERGE */ ", 19);
      break;
    default:
      /* must not reach here */
      assert (false);
    }

  parser->custom_print |=
    PT_PRINT_SUPPRESS_SERVER_NAME | PT_PRINT_SUPPRESS_SERIAL_CONV | PT_PRINT_NO_HOST_VAR_INDEX |
    PT_PRINT_SUPPRESS_FOR_DBLINK;

  /* strip redundant aliases (alias == entity_name) from remote specs before printing;
   * without this, "t1@srv1 t1" would be printed as "t1 t1" after server name suppression */
  {
    PT_NODE *s;
    PT_NODE *spec_list;
    const char *a_name, *e_name;

    /* for update incuding merge node */
    spec_list = upd_spec;
    for (s = spec_list; s; s = s->next)
      {
	if (s->info.spec.range_var && s->info.spec.entity_name && s->info.spec.remote_server_name)
	  {
	    a_name = s->info.spec.range_var->info.name.original;
	    e_name = s->info.spec.entity_name->info.name.original;
	    if (a_name && e_name && strcasecmp (a_name, e_name) == 0)
	      {
		s->info.spec.range_var = NULL;
	      }
	  }
      }

    /* for insert incuding merge node */
    spec_list = into_spec;
    for (s = spec_list; s; s = s->next)
      {
	if (s->info.spec.range_var && s->info.spec.entity_name && s->info.spec.remote_server_name)
	  {
	    a_name = s->info.spec.range_var->info.name.original;
	    e_name = s->info.spec.entity_name->info.name.original;
	    if (a_name && e_name && strcasecmp (a_name, e_name) == 0)
	      {
		s->info.spec.range_var = NULL;
	      }
	  }
      }
  }

  dml = pt_print_bytes (parser, node);

  val->info.value.data_value.str = pt_append_bytes (parser, comment, (const char *) dml->bytes, dml->length);

  parser->custom_print = save_custom_print;

  PT_NODE_PRINT_VALUE_TO_TEXT (parser, val);

  if (into_spec)
    {
      server = into_spec->info.spec.remote_server_name;
    }
  else
    {
      server = upd_spec->info.spec.remote_server_name;
    }

  if (server == NULL)
    {
      /* the subquery target in update query is not allowed */
      PT_ERRORm (parser, node, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_UPDATE_DERIVED_TABLE);
      return;
    }

  if (server->node_type == PT_DBLINK_TABLE_DML)
    {
      /* already converted */
      return;
    }

  ct->info.dblink_table.is_name = true;
  ct->info.dblink_table.conn = server;
  if (server->next)
    {
      assert (server->next->node_type == PT_NAME);
      ct->info.dblink_table.owner_name = server->next;
      server->next = NULL;
    }

  ct->info.dblink_table.qstr = val;

  for (i = 0; i < snl->stored_cnt; i++)
    {
      if (snl->stored_cnt != 1)
	{
	  if (ct->info.dblink_table.owner_list == NULL && snl->server[i]->next)
	    {
	      ct->info.dblink_table.owner_list = snl->server[i]->next;
	      snl->server[i]->next = NULL;
	    }
	}

      if (snl->server[i]->next)
	{
	  parser_free_node (parser, snl->server[i]->next);
	}

      parser_free_node (parser, snl->server[i]);
    }

  if (into_spec)
    {
      into_spec->info.spec.remote_server_name = ct;
      pt_resolve_server_names (parser, into_spec);
    }

  if (upd_spec)
    {
      upd_spec->info.spec.remote_server_name = ct;
      pt_resolve_server_names (parser, upd_spec);
    }

  return;
}

static bool
pt_convert_dblink_select_query (PARSER_CONTEXT * parser, PT_NODE * query_stmt, SERVER_NAME_LIST * snl)
{
  bool has_dblink = false;

  PT_QUERY_INFO *query = &query_stmt->info.query;
  PT_NODE *from_tbl = query_stmt->info.query.q.select.from;

  parser_walk_tree (parser, query_stmt, pt_convert_dblink_synonym, NULL, NULL, NULL);

  parser_walk_tree (parser, from_tbl, pt_get_server_name_list, snl, NULL, NULL);
  while (from_tbl)
    {
      if (from_tbl->info.spec.entity_name && from_tbl->info.spec.remote_server_name)
	{
	  assert (from_tbl->info.spec.entity_name->node_type == PT_NAME);

	  from_tbl = pt_mk_spec_derived_dblink_table (parser, from_tbl);
	  has_dblink = true;
	}
      from_tbl = from_tbl->next;
    }

  return has_dblink;
}

static PT_NODE *
pt_convert_select (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  SERVER_NAME_LIST *snl = (SERVER_NAME_LIST *) arg;

  assert (continue_walk && parser && node);

  switch (node->node_type)
    {
    case PT_SELECT:
      if (pt_convert_dblink_select_query (parser, node, snl))
	{
	  parser_walk_tree (parser, node, pt_check_dblink_query, NULL, NULL, NULL);
	}
      break;
    default:
      break;
    }

  return node;
}

static PT_NODE *
pt_convert_dml (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  SERVER_NAME_LIST *snl = (SERVER_NAME_LIST *) arg;

  assert (continue_walk && parser && node);

  switch (node->node_type)
    {
    case PT_INSERT:
      pt_convert_dblink_insert_query (parser, node, snl);
      break;

    case PT_DELETE:
      pt_convert_dblink_delete_query (parser, node, snl);
      break;

    case PT_UPDATE:
      pt_convert_dblink_update_query (parser, node, snl);
      break;

    case PT_MERGE:
      pt_convert_dblink_merge_query (parser, node, snl);
      break;

    default:
      break;
    }

  return node;
}

// *INDENT-OFF*
#define SET_DBLINK_HOST_VAR_COUNT(ptspec, var_cnt)  do {                \
            if ((ptspec) && (ptspec)->info.spec.remote_server_name)     \
            {                                                       \
                (ptspec)->info.spec.remote_server_name->info.dblink_table.host_vars.count = (var_cnt);   \
            }                                                       \
        } while(0)
// *INDENT-ON*     

static PT_NODE *
pt_set_print_in_value_for_dblink (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *spec = (PT_NODE *) arg;

  if (node->node_type == PT_EXPR && (node->info.expr.op == PT_IS_IN || node->info.expr.op == PT_IS_NOT_IN))
    {
      node->info.expr.arg2->flag.print_in_value_for_dblink = 1;
    }

  return node;
}

void
pt_rewrite_for_dblink (PARSER_CONTEXT * parser, PT_NODE * stmt)
{
  SERVER_NAME_LIST snl;
  bool has_remote_spec = false;

  memset (&snl, 0x00, sizeof (SERVER_NAME_LIST));
  parser->flag.dblink_skip_implicit_serial_qualifier = 0;

  parser_walk_tree (parser, stmt, pt_set_print_in_value_for_dblink, NULL, NULL, NULL);

  switch (stmt->node_type)
    {
    case PT_SCOPE:
      /* A trigger action, compiled from its stored text. A remote table it reads is rewritten as for a
       * statement. A remote table it changes is left as written, for the XASL generation to rewrite. */
      if (stmt->info.scope.stmt == NULL || stmt->info.scope.stmt->node_type != PT_TRIGGER_ACTION)
	{
	  return;
	}

      stmt = stmt->info.scope.stmt->info.trigger_action.expression;
      if (stmt == NULL)
	{
	  return;
	}

      parser_walk_tree (parser, stmt, pt_dblink_find_remote_table, &has_remote_spec, NULL, NULL);
      if (!has_remote_spec)
	{
	  return;
	}

      snl.defer_remote_target = true;
      parser_walk_tree (parser, stmt, NULL, NULL, pt_convert_dml, &snl);
      if (pt_has_error (parser))
	{
	  return;
	}

      if (stmt->node_type != PT_INSERT && stmt->node_type != PT_DELETE && stmt->node_type != PT_UPDATE
	  && stmt->node_type != PT_MERGE)
	{
	  /* a condition, or an expression to evaluate: its queries are rewritten as a query statement is */
	  parser_walk_tree (parser, stmt, NULL, NULL, pt_convert_select, &snl);
	  if (pt_has_error (parser))
	    {
	      return;
	    }
	}

      pt_gather_dblink_cols_in_dml (parser, stmt);
      if (pt_has_error (parser))
	{
	  return;
	}

      if (snl.has_dblink_query || snl.distinct_cnt > 0)
	{
	  parser->flag.dblink_skip_implicit_serial_qualifier = 1;
	}

      return;
    case PT_INSERT:
    case PT_DELETE:
    case PT_UPDATE:
    case PT_MERGE:
      parser_walk_tree (parser, stmt, NULL, NULL, pt_convert_dml, &snl);
      if (pt_has_error (parser))
	{
	  return;
	}

      /* The rewrite above wrapped every remote source spec in a derived table the
       * statement did not write, so the columns it references on those tables were left
       * behind in the enclosing block.  Collect them now that the specs exist. */
      pt_gather_dblink_cols_in_dml (parser, stmt);
      if (pt_has_error (parser))
	{
	  return;
	}
      // Under the current implementation of DBLink, host variables cannot be idenfified at compile time
      // due to the lack of schema information of the remote tables.
      // Therefore, DBLink in Static SQL DML is prohibited for now.
      // Note that this is not the case for Static SQL SELECT statements.
      if (parser->flag.is_parsing_static_sql)
	{
	  if (snl.has_dblink_query || snl.distinct_cnt > 0)
	    {
	      PT_ERROR (parser, stmt, "DBLink DML is not yet supported for PL/CSQL Static SQL.");
	      return;
	    }
	}
      break;
    case PT_CREATE_TRIGGER:
      /* for trigger create */
      if (stmt->info.create_trigger.trigger_action)
	{
	  PT_NODE *tr_action = stmt->info.create_trigger.trigger_action;

	  if (tr_action->info.trigger_action.expression)
	    {
	      parser_walk_tree (parser, tr_action->info.trigger_action.expression, NULL, NULL, pt_convert_dml, &snl);
	    }
	  if (pt_has_error (parser))
	    {
	      return;
	    }
	}
      break;
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
    case PT_UNION:
    case PT_SELECT:
    case PT_CREATE_ENTITY:
    case PT_ALTER:
      parser_walk_tree (parser, stmt, NULL, NULL, pt_convert_select, &snl);
      if (snl.has_dblink_query || snl.distinct_cnt > 0)
	{
	  parser->flag.dblink_skip_implicit_serial_qualifier = 1;
	}

      return;
    default:
      /* no action */
      return;
    }

  if (snl.has_dblink_query || snl.distinct_cnt > 0)
    {
      parser->flag.dblink_skip_implicit_serial_qualifier = 1;
    }

  switch (stmt->node_type)
    {
    case PT_INSERT:
      SET_DBLINK_HOST_VAR_COUNT (stmt->info.insert.spec, parser->host_var_count);
      break;
    case PT_DELETE:
      SET_DBLINK_HOST_VAR_COUNT (stmt->info.delete_.spec, parser->host_var_count);
      break;
    case PT_UPDATE:
      SET_DBLINK_HOST_VAR_COUNT (stmt->info.update.spec, parser->host_var_count);
      break;
    case PT_MERGE:
      SET_DBLINK_HOST_VAR_COUNT (stmt->info.merge.into, parser->host_var_count);
      break;
    default:
      break;
    }

  return;
}

/*
 * pt_make_data_default_expr_node () - the PT_DATA_DEFAULT node of a column DEFAULT
 *   return: new node, or NULL on allocation failure
 *   parser(in): parser context
 *   expr(in): the DEFAULT value expression
 *
 * The legacy pseudo-column enum is not used: every expression, the legacy whitelist
 * included, is classified by volatility and stored through the Stored DEFAULT Forms.
 */
extern PT_NODE *
pt_make_data_default_expr_node (PARSER_CONTEXT * parser, PT_NODE * expr)
{
  PT_NODE *node = parser_new_node (parser, PT_DATA_DEFAULT);

  if (node)
    {
      node->info.data_default.default_value = expr;
      node->info.data_default.shared = PT_DEFAULT;
    }

  return node;
}

PT_HINT_ENUM
pt_get_hint_from_query (PARSER_CONTEXT * parser, PT_NODE * query)
{
  assert (query != NULL);
  assert (pt_is_query (query));

  switch (query->node_type)
    {
    case PT_SELECT:
      return query->info.query.q.select.hint;

    case PT_INTERSECTION:
    case PT_DIFFERENCE:
    case PT_UNION:
      /* for set operations, get the hint from the query on the left side */
      return pt_get_hint_from_query (parser, query->info.query.q.union_.arg1);

    default:
      return PT_HINT_NONE;
    }
}

/*
 * pt_count_name_nodes () - returns name node, count by reference
 *   return:
 *   parser(in):
 *   node(in): the node to check
 *   arg(in/out): count of name nodes
 *   continue_walk(in):
 */
PT_NODE *
pt_count_name_nodes (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *cnt = (int *) arg;

  if (node->node_type == PT_NAME)
    {
      (*cnt)++;
    }

  return node;
}

/*
 * Text edits of PL/CSQL static SQL
 *
 * The SQL text of a PL/CSQL static SQL statement is embedded in the compiled class and re-parsed at runtime. Instead of
 * printing the compiled tree, which can be transformed into a shape that can not be re-parsed, the original text is
 * kept and only the following edits are applied to it:
 *   - a PL/CSQL variable (an unresolved name or path expression) is replaced with a host variable '?:N', where N is
 *     its index, so that the values are bound in the order of the indexes as they are for the printed tree
 *   - the INTO clause is removed
 *   - a column list implied by "*" or by INSERT without a column list is written, so that the columns are fixed at
 *     compile time as they are in the compiled statement
 * The edits are collected right after name resolution, where the nodes still have their source positions.
 */

typedef struct pt_static_sql_token PT_STATIC_SQL_TOKEN;
struct pt_static_sql_token
{
  int start;
  int end;
  int kind;			/* PT_SS_TOKEN_IDENT, PT_SS_TOKEN_QUOTED or PT_SS_TOKEN_PUNCT */
};

typedef struct pt_static_sql_edit_list PT_STATIC_SQL_EDIT_LIST;
struct pt_static_sql_edit_list
{
  const char *text;		/* original text */
  int text_len;
  PT_STATIC_SQL_TOKEN *tokens;	/* tokens of the text, scanned once */
  int token_count;
  PT_STATIC_SQL_EDIT *edits;
  int count;
  int alloc;
  bool backslash_escapes;	/* a backslash escapes the next character in a string literal */
  bool ansi_quotes;		/* "..." is a delimited identifier, otherwise a string literal */
  bool failed;
};

enum pt_static_sql_token_kind
{
  PT_SS_TOKEN_END = 0,
  PT_SS_TOKEN_IDENT,
  PT_SS_TOKEN_QUOTED,		/* quoted identifier or string literal */
  PT_SS_TOKEN_PUNCT
};

/* the white spaces and the identifier characters of the lexer (csql_lexer.l) */
#define PT_SS_IS_SPACE(c) ((c) == ' ' || (c) == '\t' || (c) == '\r' || (c) == '\n')
#define PT_SS_IS_IDENT_CHAR(c) \
  (((c) >= 'a' && (c) <= 'z') || ((c) >= 'A' && (c) <= 'Z') || ((c) >= '0' && (c) <= '9') || (c) == '_' \
   || (c) == '#' || ((c) >= 0x80 && (c) <= 0xfe))

/*
 * pt_static_sql_next_token () - scan the next token of the SQL text skipping white spaces and comments
 *   return: kind of the token
 *   list(in): text and the lexical options of it
 *   pos(in): position to scan from
 *   start(out): start of the token
 *   end(out): end of the token
 */
static int
pt_static_sql_next_token (const PT_STATIC_SQL_EDIT_LIST * list, int pos, int *start, int *end)
{
  const char *s = list->text;
  int len = list->text_len;

  while (pos < len)
    {
      unsigned char c = (unsigned char) s[pos];

      if (PT_SS_IS_SPACE (c))
	{
	  pos++;
	}
      else if ((c == '-' && pos + 1 < len && s[pos + 1] == '-') || (c == '/' && pos + 1 < len && s[pos + 1] == '/'))
	{
	  while (pos < len && s[pos] != '\n')
	    {
	      pos++;
	    }
	}
      else if (c == '/' && pos + 1 < len && s[pos + 1] == '*')
	{
	  const char *e = strstr (s + pos + 2, "*/");

	  pos = (e == NULL || e - s > len) ? len : (int) (e - s) + 2;
	}
      else
	{
	  break;
	}
    }

  *start = *end = pos;
  if (pos >= len)
    {
      return PT_SS_TOKEN_END;
    }

  unsigned char c = (unsigned char) s[pos];

  if (c == '\'' || c == '"' || c == '`' || c == '[')
    {
      char close = (c == '[') ? ']' : (char) c;
      /* the same as the lexer: a backslash escape is only in a string literal */
      bool escapes = list->backslash_escapes && (c == '\'' || (c == '"' && !list->ansi_quotes));

      pos++;
      while (pos < len)
	{
	  if (escapes && s[pos] == '\\')
	    {
	      pos += 2;
	      continue;
	    }
	  if (s[pos] == close)
	    {
	      if (close != ']' && pos + 1 < len && s[pos + 1] == close)
		{
		  pos += 2;	/* doubled quote */
		  continue;
		}
	      pos++;
	      break;
	    }
	  pos++;
	}
      if (pos > len)
	{
	  pos = len;
	}
      *end = pos;
      return PT_SS_TOKEN_QUOTED;
    }

  if (PT_SS_IS_IDENT_CHAR (c))
    {
      while (pos < len)
	{
	  c = (unsigned char) s[pos];
	  if (!PT_SS_IS_IDENT_CHAR (c))
	    {
	      break;
	    }
	  pos++;
	}
      *end = pos;
      return PT_SS_TOKEN_IDENT;
    }

  *end = pos + 1;
  return PT_SS_TOKEN_PUNCT;
}

/*
 * pt_static_sql_token_equals_n () - check if the token is the identifier of the given length ignoring case and
 *				      delimiters
 */
static bool
pt_static_sql_token_equals_n (const char *s, int start, int end, const char *ident, int len)
{
  if (end - start >= 2 && (s[start] == '[' || s[start] == '"' || s[start] == '`'))
    {
      start++;
      end--;
    }

  if (end - start != len)
    {
      return false;
    }

  /* ASCII letters are compared ignoring case; the other bytes as they are */
  for (int i = 0; i < len; i++)
    {
      unsigned char a = (unsigned char) s[start + i];
      unsigned char b = (unsigned char) ident[i];

      if (a != b && (a >= 0x80 || b >= 0x80 || tolower (a) != tolower (b)))
	{
	  return false;
	}
    }

  return true;
}

/*
 * pt_static_sql_token_equals () - check if the token is the identifier ignoring case and delimiters
 */
static bool
pt_static_sql_token_equals (const char *s, int start, int end, const char *ident)
{
  return pt_static_sql_token_equals_n (s, start, end, ident, (int) strlen (ident));
}

/*
 * pt_static_sql_token_is () - check if the i-th token is the punctuation
 */
static bool
pt_static_sql_token_is (const PT_STATIC_SQL_EDIT_LIST * list, int i, char punct)
{
  return (i >= 0 && i < list->token_count && list->tokens[i].kind == PT_SS_TOKEN_PUNCT
	  && list->text[list->tokens[i].start] == punct);
}

/*
 * pt_static_sql_token_ending_at () - index of the token that ends at the position, or -1
 */
static int
pt_static_sql_token_ending_at (const PT_STATIC_SQL_EDIT_LIST * list, int position)
{
  int low = 0, high = list->token_count;

  while (low < high)
    {
      int mid = (low + high) / 2;

      if (list->tokens[mid].end < position)
	{
	  low = mid + 1;
	}
      else
	{
	  high = mid;
	}
    }

  return (low < list->token_count && list->tokens[low].end == position) ? low : -1;
}

static void
pt_static_sql_add_edit (PARSER_CONTEXT * parser, PT_STATIC_SQL_EDIT_LIST * list, int start, int end, const char *text,
			int host_var_index)
{
  if (list->count == list->alloc)
    {
      int new_alloc = (list->alloc == 0) ? 16 : list->alloc * 2;
      PT_STATIC_SQL_EDIT *new_edits =
	(PT_STATIC_SQL_EDIT *) parser_alloc (parser, new_alloc * sizeof (PT_STATIC_SQL_EDIT));

      if (new_edits == NULL)
	{
	  list->failed = true;
	  return;
	}
      if (list->count > 0)
	{
	  memcpy (new_edits, list->edits, list->count * sizeof (PT_STATIC_SQL_EDIT));
	}
      list->edits = new_edits;
      list->alloc = new_alloc;
    }

  list->edits[list->count].start = start;
  list->edits[list->count].end = end;
  list->edits[list->count].text = text;
  list->edits[list->count].host_var_index = host_var_index;
  list->count++;
}

/*
 * pt_static_sql_tokenize () - scan the tokens of the text once
 *   return: false if out of memory
 */
static bool
pt_static_sql_tokenize (PARSER_CONTEXT * parser, PT_STATIC_SQL_EDIT_LIST * list)
{
  int kind, pos, start, end, n = 0;

  for (pos = 0; pt_static_sql_next_token (list, pos, &start, &end) != PT_SS_TOKEN_END; pos = end)
    {
      n++;
    }

  list->tokens = (PT_STATIC_SQL_TOKEN *) parser_alloc (parser, (n + 1) * sizeof (PT_STATIC_SQL_TOKEN));
  if (list->tokens == NULL)
    {
      return false;
    }

  for (pos = 0, n = 0; (kind = pt_static_sql_next_token (list, pos, &start, &end)) != PT_SS_TOKEN_END; pos = end)
    {
      list->tokens[n].start = start;
      list->tokens[n].end = end;
      list->tokens[n].kind = kind;
      n++;
    }
  list->token_count = n;

  return true;
}

/*
 * pt_record_static_sql_star () - record a column list implied in the text, expanded by name resolution
 *   return: none
 *   parser(in):
 *   kind(in): kind of the implied list
 *   start(in): start of the text the list replaces (see PT_STATIC_SQL_STAR), -1 if unknown
 *   end(in): end of the text the list replaces, start if the list is inserted there
 *   qualifier_start(in): start of the qualifier of PT_SS_STAR_QUALIFIED, otherwise -1
 *   qualifier_end(in): end of the qualifier of PT_SS_STAR_QUALIFIED, otherwise -1
 *   columns(in): expanded names
 *   qualify(in): qualify the columns with their range variables
 *
 * Note: the list is written in the text by pt_collect_static_sql_edits (), so that the columns of the rewritten query
 *	 are fixed at compile time as they are in the compiled statement.
 */
void
pt_record_static_sql_star (PARSER_CONTEXT * parser, PT_STATIC_SQL_STAR_KIND kind, int start, int end,
			   int qualifier_start, int qualifier_end, PT_NODE * columns, bool qualify)
{
  PT_STATIC_SQL_STAR *star;

  if (parser->static_sql_edit_status != 0)
    {
      return;
    }

  star = (PT_STATIC_SQL_STAR *) parser_alloc (parser, sizeof (PT_STATIC_SQL_STAR));
  if (star == NULL)
    {
      parser->static_sql_edit_status = -1;
      return;
    }

  star->kind = kind;
  star->start = start;
  star->end = end;
  star->qualifier_start = qualifier_start;
  star->qualifier_end = qualifier_end;
  star->columns = parser_copy_tree_list (parser, columns);
  star->qualify = qualify;
  star->next = parser->static_sql_stars;
  parser->static_sql_stars = star;

  if (columns != NULL && star->columns == NULL)
    {
      parser->static_sql_edit_status = -1;
    }
}

/*
 * pt_record_static_sql_range () - record a part of the original text of a static SQL, found by the grammar
 *   return: none
 *   parser(in):
 *   kind(in): what the part is
 *   node(in): the node the part belongs to (see PT_STATIC_SQL_RANGE_KIND), or NULL
 *   start(in): start of the part in the text
 *   end(in): end of the part in the text, start if the part is empty
 *   ref_end(in): end of the name that a PT_SS_RANGE_ORDER_BY_NAME is the same as, otherwise -1
 *
 * Note: a part that could not be recorded is not found later, and the text of the static SQL is not made.
 */
void
pt_record_static_sql_range (PARSER_CONTEXT * parser, PT_STATIC_SQL_RANGE_KIND kind, const PT_NODE * node, int start,
			    int end, int ref_end)
{
  PT_STATIC_SQL_RANGE *range = (PT_STATIC_SQL_RANGE *) parser_alloc (parser, sizeof (PT_STATIC_SQL_RANGE));

  if (range == NULL)
    {
      return;
    }

  range->kind = kind;
  range->node = node;
  range->start = start;
  range->end = end;
  range->ref_end = ref_end;
  range->next = parser->static_sql_ranges;
  parser->static_sql_ranges = range;
}

/*
 * pt_find_static_sql_range () - the part of the text of a static SQL that the grammar recorded for a node
 *   return: the part, or NULL
 */
const PT_STATIC_SQL_RANGE *
pt_find_static_sql_range (const PARSER_CONTEXT * parser, PT_STATIC_SQL_RANGE_KIND kind, const PT_NODE * node)
{
  const PT_STATIC_SQL_RANGE *range;

  for (range = parser->static_sql_ranges; range != NULL; range = range->next)
    {
      if (range->kind == kind && range->node == node)
	{
	  return range;
	}
    }

  return NULL;
}

/*
 * pt_static_sql_name_start () - start of a name or a path expression (e.g. rec.field) in the text
 *   return: the start of its first name, or -1 if unknown
 *
 * Note: the end is buffer_pos of the node. White spaces and comments around the dots are in between.
 *	 The first name of a path expression may have been replaced by name resolution (e.g. with the OID of a class).
 */
int
pt_static_sql_name_start (const PT_NODE * name)
{
  while (name != NULL && name->node_type == PT_DOT_)
    {
      if (name->buffer_pos_start >= 0)
	{
	  /* set by the grammar */
	  return name->buffer_pos_start;
	}
      name = name->info.dot.arg1;
    }

  return (name != NULL && name->node_type == PT_NAME) ? name->buffer_pos_start : -1;
}

typedef struct pt_static_sql_names PT_STATIC_SQL_NAMES;
struct pt_static_sql_names
{
  int *ranges;			/* start and end of each name */
  int count;
  int alloc;
};

static PT_NODE *
pt_static_sql_name_ranges_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_STATIC_SQL_NAMES *names = (PT_STATIC_SQL_NAMES *) arg;

  if (node->node_type != PT_NAME && node->node_type != PT_DOT_)
    {
      return node;
    }

  if (node->node_type == PT_DOT_)
    {
      /* a path expression is a name as a whole */
      *continue_walk = PT_LIST_WALK;
    }

  if (names->count == names->alloc)
    {
      int new_alloc = (names->alloc == 0) ? 8 : names->alloc * 2;
      int *new_ranges = (int *) parser_alloc (parser, new_alloc * 2 * sizeof (int));

      if (new_ranges == NULL)
	{
	  names->count = -1;
	  *continue_walk = PT_STOP_WALK;
	  return node;
	}
      if (names->count > 0)
	{
	  memcpy (new_ranges, names->ranges, names->count * 2 * sizeof (int));
	}
      names->ranges = new_ranges;
      names->alloc = new_alloc;
    }

  names->ranges[names->count * 2] = pt_static_sql_name_start (node);
  names->ranges[names->count * 2 + 1] = node->buffer_pos;
  names->count++;

  return node;
}

/*
 * pt_static_sql_name_ranges () - the places in the text of the names and the path expressions in an expression,
 *				   in the order they are walked
 *   return: the number of the names, -1 on error
 *   parser(in):
 *   tree(in): the expression (not the list it may be in)
 *   ranges(out): start and end of each name
 */
int
pt_static_sql_name_ranges (PARSER_CONTEXT * parser, PT_NODE * tree, int **ranges)
{
  PT_STATIC_SQL_NAMES names = { NULL, 0, 0 };
  PT_NODE *next;

  *ranges = NULL;
  if (tree == NULL)
    {
      return 0;
    }

  next = tree->next;
  tree->next = NULL;
  (void) parser_walk_tree (parser, tree, pt_static_sql_name_ranges_pre, &names, NULL, NULL);
  tree->next = next;

  *ranges = names.ranges;
  return names.count;
}

/*
 * pt_record_static_sql_order_by_names () - record the names of an ORDER BY expression that the grammar replaced
 *					     with the select list item it matches
 *   return: none
 *   parser(in):
 *   ranges(in): the places of the names of the expression (see pt_static_sql_name_ranges ())
 *   count(in): the number of the names
 *   col(in): the select list item
 *
 * Note: the expression is kept in the text, and the grammar replaces it again when the text is parsed at runtime.
 *	 A PL/CSQL variable in it is the same as the one in the item, which is replaced with a host variable by name
 *	 resolution: it is replaced in the text with the same host variable (see pt_collect_static_sql_edits ()).
 *	 The names of the item and of the expression print the same, so they come in the same order.
 */
void
pt_record_static_sql_order_by_names (PARSER_CONTEXT * parser, const int *ranges, int count, PT_NODE * col)
{
  int *col_ranges;
  int i;

  if (pt_static_sql_name_ranges (parser, col, &col_ranges) != count)
    {
      /* the names are left in the text, and the text fails to be verified (see make_static_sql_text ()) */
      return;
    }

  for (i = 0; i < count; i++)
    {
      pt_record_static_sql_range (parser, PT_SS_RANGE_ORDER_BY_NAME, NULL, ranges[i * 2], ranges[i * 2 + 1],
				  col_ranges[i * 2 + 1]);
    }
}

/*
 * pt_static_sql_column_list () - text of a column list: "[c1], qualifier.[c2], ...", where the first column has no
 *				    qualifier because it replaces "*" of "qualifier.*"
 *   return: the text, or NULL if a name can not be written
 *   parser(in):
 *   columns(in): names
 *   qualifier(in): qualifier text of the columns after the first one, or NULL
 *   qualifier_len(in):
 *   use_range_var(in): qualify each column with its range variable, "[range_var].[c]"
 */
static const char *
pt_static_sql_column_list (PARSER_CONTEXT * parser, PT_NODE * columns, const char *qualifier, int qualifier_len,
			   bool use_range_var)
{
  PT_NODE *col;
  char *text, *p;
  int len = 0;

  for (col = columns; col != NULL; col = col->next)
    {
      if (col->node_type != PT_NAME || col->info.name.original == NULL || strchr (col->info.name.original, ']') != NULL)
	{
	  return NULL;
	}
      if (use_range_var
	  && (col->info.name.resolved == NULL || col->info.name.resolved[0] == '\0'
	      || strchr (col->info.name.resolved, ']') != NULL))
	{
	  return NULL;
	}
      len += (int) strlen (col->info.name.original) + 4 + qualifier_len + 1;
      if (use_range_var)
	{
	  len += (int) strlen (col->info.name.resolved) + 3;
	}
    }
  if (len == 0)
    {
      return NULL;
    }

  text = (char *) parser_alloc (parser, len + 1);
  if (text == NULL)
    {
      return NULL;
    }

  for (col = columns, p = text; col != NULL; col = col->next)
    {
      if (col != columns)
	{
	  p += sprintf (p, ", ");
	  if (qualifier != NULL)
	    {
	      p += sprintf (p, "%.*s.", qualifier_len, qualifier);
	    }
	}
      if (use_range_var)
	{
	  p += sprintf (p, "[%s].", col->info.name.resolved);
	}
      p += sprintf (p, "[%s]", col->info.name.original);
    }

  return text;
}

/*
 * pt_static_sql_expand_stars () - add the edits to write the column lists implied in the text (see
 *				    pt_record_static_sql_star ())
 */
static void
pt_static_sql_expand_stars (PARSER_CONTEXT * parser, PT_STATIC_SQL_EDIT_LIST * list)
{
  PT_STATIC_SQL_STAR *star;

  for (star = parser->static_sql_stars; star != NULL && !list->failed; star = star->next)
    {
      const char *text = NULL;

      if (star->columns == NULL)
	{
	  /* a class without columns: nothing to write */
	  continue;
	}

      if (star->start < 0 || star->end < star->start || star->end > list->text_len)
	{
	  list->failed = true;
	  return;
	}

      switch (star->kind)
	{
	case PT_SS_STAR_ALL:
	case PT_SS_STAR_QUALIFIED:
	  /* "*" of "select *" or of "select qualifier.*" */
	  if (star->end != star->start + 1 || list->text[star->start] != '*')
	    {
	      list->failed = true;
	      return;
	    }
	  if (star->kind == PT_SS_STAR_ALL)
	    {
	      text = pt_static_sql_column_list (parser, star->columns, NULL, 0, star->qualify);
	    }
	  else if (star->qualifier_start >= 0 && star->qualifier_start < star->qualifier_end
		   && star->qualifier_end <= star->start)
	    {
	      text = pt_static_sql_column_list (parser, star->columns, list->text + star->qualifier_start,
						star->qualifier_end - star->qualifier_start, false);
	    }
	  break;

	case PT_SS_INSERT_COLUMNS:
	case PT_SS_MERGE_INSERT_COLUMNS:
	  /* insert into class values ...: the column list is written after the class name (or the partition clause),
	   * or in place of "()", and after INSERT of "when not matched then insert values ..." */
	  {
	    const char *columns = pt_static_sql_column_list (parser, star->columns, NULL, 0, false);

	    if (columns != NULL)
	      {
		char *buf = (char *) parser_alloc (parser, (int) strlen (columns) + 4);

		if (buf != NULL)
		  {
		    /* in place of "()", or after the class name */
		    sprintf (buf, (star->start < star->end) ? "(%s)" : " (%s)", columns);
		    text = buf;
		  }
	      }
	  }
	  break;
	}

      if (text == NULL)
	{
	  list->failed = true;
	  return;
	}
      pt_static_sql_add_edit (parser, list, star->start, star->end, text, -1);
    }
}

static int
pt_static_sql_compare_edits (const void *a, const void *b)
{
  const PT_STATIC_SQL_EDIT *x = (const PT_STATIC_SQL_EDIT *) a;
  const PT_STATIC_SQL_EDIT *y = (const PT_STATIC_SQL_EDIT *) b;

  if (x->start != y->start)
    {
      return x->start - y->start;
    }
  /* an insertion comes before a replacement at the same position */
  return (x->end - x->start) - (y->end - y->start);
}

/*
 * pt_static_sql_host_var_text () - "?:N" for the host variable of index N
 */
static const char *
pt_static_sql_host_var_text (PARSER_CONTEXT * parser, int index)
{
  char *hv = (char *) parser_alloc (parser, 16);

  if (hv != NULL)
    {
      sprintf (hv, "?:%d", index);
    }

  return hv;
}

/*
 * pt_collect_static_sql_edits () - collect the edits of the original text of a PL/CSQL static SQL statement
 *   return: none
 *   parser(in):
 *   statement(in): the statement right after name resolution
 *
 * Note: sets parser->static_sql_edit_status to 1 with the edits sorted by position,
 *	 or to -1 if the statement can not be expressed with text edits.
 *	 The places of the edits are known by the parser: a PL/CSQL variable replaced with a host variable (see
 *	 pt_parameterize_for_static_sql ()), the parts of the text recorded by the grammar (see
 *	 pt_record_static_sql_range ()) and the column lists implied in the text (see pt_record_static_sql_star ()).
 */
void
pt_collect_static_sql_edits (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  PT_STATIC_SQL_EDIT_LIST list;
  const PT_STATIC_SQL_RANGE *range;
  int i;
  bool *replaced = NULL;
  PT_NODE *query = NULL;

  if (parser->static_sql_edit_status != 0 || statement == NULL)
    {
      return;
    }
  parser->static_sql_edit_status = -1;

  if (parser->original_buffer == NULL || pt_has_error (parser))
    {
      return;
    }

  memset (&list, 0, sizeof (list));
  list.text = parser->original_buffer;
  list.text_len = (int) strlen (parser->original_buffer);

  if (parser->host_var_count > 0)
    {
      replaced = (bool *) parser_alloc (parser, parser->host_var_count * sizeof (bool));
      if (replaced == NULL)
	{
	  return;
	}
      memset (replaced, 0, parser->host_var_count * sizeof (bool));
    }

  /* each PL/CSQL variable, also one that a rewrite removed from the tree (e.g. the ORDER BY of an IN subquery in a
   * derived table, removed by the type check of the derived table during name resolution): the statement compiled
   * again at runtime removes it again, and the caller binds it by its label */
  for (i = 0; i < parser->host_var_count && parser->static_sql_host_vars != NULL; i++)
    {
      const PT_STATIC_SQL_HOST_VAR *pl_var;
      const char *hv;

      if (i >= parser->static_sql_host_var_count)
	{
	  break;
	}
      pl_var = &parser->static_sql_host_vars[i];
      if (pl_var->label == NULL)
	{
	  /* a host variable written in the text ("?") */
	  continue;
	}
      if (pl_var->start < 0 || pl_var->end <= pl_var->start || pl_var->end > list.text_len
	  || (hv = pt_static_sql_host_var_text (parser, i)) == NULL)
	{
	  return;
	}
      pt_static_sql_add_edit (parser, &list, pl_var->start, pl_var->end, hv, i);
      replaced[i] = true;
    }

  for (range = parser->static_sql_ranges; range != NULL && !list.failed; range = range->next)
    {
      if (range->kind != PT_SS_RANGE_ORDER_BY_NAME)
	{
	  continue;
	}

      /* the name of the select list item is a PL/CSQL variable or not */
      for (i = 0; i < parser->host_var_count && parser->static_sql_host_vars != NULL; i++)
	{
	  if (i < parser->static_sql_host_var_count && parser->static_sql_host_vars[i].label != NULL
	      && parser->static_sql_host_vars[i].end == range->ref_end)
	    {
	      const char *hv = pt_static_sql_host_var_text (parser, i);

	      if (range->start < 0 || range->end <= range->start || range->end > list.text_len || hv == NULL)
		{
		  return;
		}
	      pt_static_sql_add_edit (parser, &list, range->start, range->end, hv, i);
	      break;
	    }
	}
    }

  if (!list.failed && PT_IS_QUERY (statement))
    {
      for (query = statement; query != NULL && query->node_type != PT_SELECT; query = query->info.query.q.union_.arg1)
	{
	  if (query->info.query.into_list != NULL)
	    {
	      break;
	    }
	}
      if (query != NULL && query->info.query.into_list != NULL)
	{
	  range = pt_find_static_sql_range (parser, PT_SS_RANGE_INTO, query);
	  if (range == NULL || range->start < 0 || range->end <= range->start || range->end > list.text_len)
	    {
	      return;
	    }
	  pt_static_sql_add_edit (parser, &list, range->start, range->end, " ", -1);
	}
    }

  if (!list.failed && parser->static_sql_stars != NULL)
    {
      pt_static_sql_expand_stars (parser, &list);
    }

  if (list.failed)
    {
      return;
    }

  if (list.count > 1)
    {
      qsort (list.edits, list.count, sizeof (PT_STATIC_SQL_EDIT), pt_static_sql_compare_edits);
    }

  /* edits must not overlap */
  for (i = 1; i < list.count; i++)
    {
      if (list.edits[i].start < list.edits[i - 1].end)
	{
	  return;
	}
    }

  /* every host variable must be in the text: a host variable written in the text ("?") is not expected in a static
   * SQL, whose host variables are its PL/CSQL variables */
  for (i = 0; i < parser->host_var_count; i++)
    {
      if (!replaced[i])
	{
	  return;
	}
    }

  parser->static_sql_edits = list.edits;
  parser->static_sql_edit_count = list.count;
  parser->static_sql_edit_status = 1;
}

/*
 * A trigger keeps the text of its condition and of its action, and compiles the text when it is used.
 * The text is kept as it is written. Only a name that has an owner is written again as [<owner>.<name>],
 * the one form the compiler of the text reads as that name whoever compiles it later.
 * The text printed from the tree is kept instead when this can not be done (see pt_trigger_text_as_written ()).
 */

typedef struct pt_trigger_text_info PT_TRIGGER_TEXT_INFO;
struct pt_trigger_text_info
{
  PT_STATIC_SQL_EDIT_LIST list;
  int base;			/* position of the text in the parse buffer */
  bool resolved;		/* the names are resolved, and the owner of a table is that of the class found */
  struct pt_trigger_text_remote *remote_names;	/* where the text names a table of a remote server */
};

struct pt_trigger_text_remote
{
  int buffer_pos;		/* end of the name in the parse buffer */
  struct pt_trigger_text_remote *next;
};

/*
 * pt_trigger_text_qualify () - write the name that ends at the position as [<owner>.<name>], unless it is so
 *   buffer_pos(in): end of the name in the parse buffer
 *   owner(in): owner of the name
 *   owner_len(in):
 *   name(in): the name without the owner
 */
static void
pt_trigger_text_qualify (PARSER_CONTEXT * parser, PT_TRIGGER_TEXT_INFO * info, int buffer_pos, const char *owner,
			 int owner_len, const char *name)
{
  PT_STATIC_SQL_EDIT_LIST *list = &info->list;
  const PT_STATIC_SQL_TOKEN *token;
  char *full_name, *text;
  int i, start, written_start, written_len;

  if (buffer_pos < 0)
    {
      /* not a name of the text. Before the names are resolved, every name that has an owner is */
      if (!info->resolved)
	{
	  list->failed = true;
	}
      return;
    }

  i = pt_static_sql_token_ending_at (list, buffer_pos - info->base);
  if (i < 0 || list->tokens[i].kind == PT_SS_TOKEN_PUNCT)
    {
      list->failed = true;
      return;
    }
  token = &list->tokens[i];
  start = token->start;

  full_name = (char *) parser_alloc (parser, owner_len + (int) strlen (name) + 2);
  if (full_name == NULL)
    {
      list->failed = true;
      return;
    }
  sprintf (full_name, "%.*s.%s", owner_len, owner, name);
  if (pt_static_sql_token_equals (list->text, token->start, token->end, full_name))
    {
      /* [<owner>.<name>] */
      return;
    }

  if (pt_static_sql_token_is (list, i - 1, '.'))
    {
      if (info->resolved)
	{
	  /* left as the compiler read it */
	  return;
	}

      /* <owner>.<name> */
      if (i < 2 || list->tokens[i - 2].kind == PT_SS_TOKEN_PUNCT
	  || !pt_static_sql_token_equals_n (list->text, list->tokens[i - 2].start, list->tokens[i - 2].end, owner,
					    owner_len))
	{
	  list->failed = true;
	  return;
	}
      start = list->tokens[i - 2].start;
    }

  written_start = token->start;
  written_len = token->end - token->start;
  if (token->kind == PT_SS_TOKEN_QUOTED)
    {
      written_start++;
      written_len -= 2;
    }
  if (written_len <= 0)
    {
      list->failed = true;
      return;
    }

  if (!pt_static_sql_token_equals (list->text, token->start, token->end, name))
    {
      /* a partition is the class found for <table> PARTITION (<partition>) */
      if (!info->resolved || (int) strlen (name) <= written_len
	  || !pt_static_sql_token_equals_n (list->text, token->start, token->end, name, written_len)
	  || strncmp (name + written_len, PARTITIONED_SUB_CLASS_TAG, PARTITIONED_SUB_CLASS_TAG_LEN) != 0)
	{
	  list->failed = true;
	  return;
	}
    }

  text = (char *) parser_alloc (parser, owner_len + written_len + 4);
  if (text == NULL)
    {
      list->failed = true;
      return;
    }
  sprintf (text, "[%.*s.%.*s]", owner_len, owner, written_len, list->text + written_start);

  pt_static_sql_add_edit (parser, list, start, token->end, text, -1);
}

/*
 * pt_trigger_text_qualify_name () - pt_trigger_text_qualify () of <owner>.<name>
 */
static void
pt_trigger_text_qualify_name (PARSER_CONTEXT * parser, PT_TRIGGER_TEXT_INFO * info, int buffer_pos,
			      const char *full_name)
{
  const char *dot = strchr (full_name, '.');

  /* a name without an owner is that of a system class */
  if (dot != NULL && dot != full_name && dot[1] != '\0')
    {
      pt_trigger_text_qualify (parser, info, buffer_pos, full_name, (int) (dot - full_name), dot + 1);
    }
}

/*
 * pt_trigger_text_qualify_function () - write the name of a stored function called without its owner
 *   function(in): a call of a function that is not a built-in one
 */
static void
pt_trigger_text_qualify_function (PARSER_CONTEXT * parser, PT_TRIGGER_TEXT_INFO * info, PT_NODE * function)
{
  PT_STATIC_SQL_EDIT_LIST *list = &info->list;
  const char *name = function->info.function.generic_name;
  char owner[DB_MAX_USER_LENGTH + 1], downcase_owner[DB_MAX_USER_LENGTH + 1];
  int i, depth;

  if (name == NULL || name[0] == '\0' || strchr (name, '.') != NULL)
    {
      return;
    }
  if (!jsp_is_existing_stored_procedure (name))
    {
      /* a lookup that failed leaves its error and does not tell the function is not a stored one */
      if (er_errid () != NO_ERROR)
	{
	  list->failed = true;
	}
      return;
    }

  owner[0] = '\0';
  if (jsp_get_owner_name (name, owner, DB_MAX_USER_LENGTH) == NULL || owner[0] == '\0')
    {
      er_clear ();
      list->failed = true;
      return;
    }

  /* the call ends at its closing parenthesis, and the name is before the opening one */
  i = (function->buffer_pos < 0) ? -1 : pt_static_sql_token_ending_at (list, function->buffer_pos - info->base);
  if (!pt_static_sql_token_is (list, i, ')'))
    {
      list->failed = true;
      return;
    }
  for (depth = 0; i >= 0; i--)
    {
      if (pt_static_sql_token_is (list, i, ')'))
	{
	  depth++;
	}
      else if (pt_static_sql_token_is (list, i, '(') && --depth == 0)
	{
	  break;
	}
    }
  if (i < 1)
    {
      list->failed = true;
      return;
    }
  if (pt_static_sql_token_is (list, i - 2, '.'))
    {
      /* written with the owner */
      return;
    }

  sm_downcase_name (owner, downcase_owner, DB_MAX_USER_LENGTH);
  pt_trigger_text_qualify (parser, info, info->base + list->tokens[i - 1].end, downcase_owner,
			   (int) strlen (downcase_owner), name);
}

/*
 * pt_trigger_text_remote_name () - the name of the table of a remote server the node is of, or NULL
 *   node(in): a spec of <table>@<server>, or the DBLINK table a query that reads one is rewritten into
 */
static PT_NODE *
pt_trigger_text_remote_name (PT_NODE * node)
{
  PT_NODE *name = NULL;

  if (node->node_type == PT_SPEC && node->info.spec.remote_server_name != NULL)
    {
      name = node->info.spec.entity_name;
    }
  else if (node->node_type == PT_DBLINK_TABLE && node->info.dblink_table.is_name)
    {
      name = node->info.dblink_table.qstr;
    }

  return (name != NULL && name->node_type == PT_NAME) ? name : NULL;
}

static PT_NODE *
pt_trigger_text_remote_names_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_TRIGGER_TEXT_INFO *info = (PT_TRIGGER_TEXT_INFO *) arg;
  PT_NODE *name = pt_trigger_text_remote_name (node);

  if (name != NULL && name->buffer_pos >= 0)
    {
      struct pt_trigger_text_remote *remote =
	(struct pt_trigger_text_remote *) parser_alloc (parser, sizeof (struct pt_trigger_text_remote));

      if (remote == NULL)
	{
	  info->list.failed = true;
	  *continue_walk = PT_STOP_WALK;
	}
      else
	{
	  remote->buffer_pos = name->buffer_pos;
	  remote->next = info->remote_names;
	  info->remote_names = remote;
	}
    }

  return node;
}

/*
 * pt_trigger_text_is_remote_name () - check if the name that ends at the position is that of a table of a
 *                                     remote server, or of a synonym of one
 */
static bool
pt_trigger_text_is_remote_name (const PT_TRIGGER_TEXT_INFO * info, int buffer_pos)
{
  const struct pt_trigger_text_remote *remote;

  for (remote = info->remote_names; remote != NULL; remote = remote->next)
    {
      if (remote->buffer_pos == buffer_pos)
	{
	  return true;
	}
    }

  return false;
}

/*
 * pt_trigger_text_qualify_remote_synonym () - write the synonym a table of a remote server is named by
 *                                             as [<owner>.<synonym>]
 *   buffer_pos(in): end of the name in the parse buffer
 *
 * Note: the rewrite for DBLink puts the table in the place of the synonym, so the tree no longer has the
 *       name the text has. The text names the table itself when '@' follows the name.
 */
static void
pt_trigger_text_qualify_remote_synonym (PARSER_CONTEXT * parser, PT_TRIGGER_TEXT_INFO * info, int buffer_pos)
{
  PT_STATIC_SQL_EDIT_LIST *list = &info->list;
  const PT_STATIC_SQL_TOKEN *token;
  char written[DB_MAX_IDENTIFIER_LENGTH], unique_name[DB_MAX_IDENTIFIER_LENGTH];
  int i, k, first, start, end, len;

  i = (buffer_pos < 0) ? -1 : pt_static_sql_token_ending_at (list, buffer_pos - info->base);
  if (i < 0 || list->tokens[i].kind == PT_SS_TOKEN_PUNCT)
    {
      list->failed = true;
      return;
    }

  if (pt_static_sql_token_is (list, i + 1, '@'))
    {
      /* <table>@<server> */
      return;
    }

  /* <synonym>, <owner>.<synonym> or [<owner>.<synonym>] */
  first = (pt_static_sql_token_is (list, i - 1, '.') && i >= 2
	   && list->tokens[i - 2].kind != PT_SS_TOKEN_PUNCT) ? i - 2 : i;
  len = 0;
  for (k = first; k <= i; k += 2)
    {
      token = &list->tokens[k];
      start = token->start;
      end = token->end;
      if (token->kind == PT_SS_TOKEN_QUOTED)
	{
	  start++;
	  end--;
	}
      if (end <= start || len + (end - start) + 2 > (int) sizeof (written))
	{
	  list->failed = true;
	  return;
	}
      if (k > first)
	{
	  written[len++] = '.';
	}
      memcpy (written + len, list->text + start, end - start);
      len += end - start;
    }
  written[len] = '\0';

  if (strchr (written, '.') != strrchr (written, '.')
      || sm_user_specified_name (written, unique_name, DB_MAX_IDENTIFIER_LENGTH) == NULL)
    {
      er_clear ();
      list->failed = true;
      return;
    }

  if (db_find_synonym (unique_name) == NULL)
    {
      /* not what the text names */
      er_clear ();
      list->failed = true;
      return;
    }

  pt_trigger_text_qualify_name (parser, info, buffer_pos, unique_name);
}

static PT_NODE *
pt_trigger_text_names_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_TRIGGER_TEXT_INFO *info = (PT_TRIGGER_TEXT_INFO *) arg;
  PT_NODE *name;

  if (info->list.failed)
    {
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  switch (node->node_type)
    {
    case PT_DBLINK_TABLE:
    case PT_DBLINK_TABLE_DML:
      /* the names of a remote server */
      name = pt_trigger_text_remote_name (node);
      if (name != NULL && !info->resolved)
	{
	  pt_trigger_text_qualify_remote_synonym (parser, info, name->buffer_pos);
	}
      *continue_walk = PT_LIST_WALK;
      break;

    case PT_SPEC:
      name = node->info.spec.entity_name;
      if (name == NULL || name->node_type != PT_NAME)
	{
	  break;
	}
      if (node->info.spec.remote_server_name != NULL)
	{
	  if (!info->resolved)
	    {
	      pt_trigger_text_qualify_remote_synonym (parser, info, name->buffer_pos);
	    }
	}
      else if (info->resolved && node->info.spec.flat_entity_list != NULL
	       && node->info.spec.flat_entity_list->node_type == PT_NAME
	       && node->info.spec.flat_entity_list->info.name.original != NULL)
	{
	  pt_trigger_text_qualify_name (parser, info, name->buffer_pos,
					node->info.spec.flat_entity_list->info.name.original);
	}
      break;

    case PT_NAME:
      /* the names pt_set_user_specified_name () gives an owner */
      if (!info->resolved && !pt_trigger_text_is_remote_name (info, node->buffer_pos)
	  && node->info.name.original != NULL
	  && (PT_NAME_INFO_IS_FLAGED (node, PT_NAME_INFO_USER_SPECIFIED)
	      || node->info.name.meta_class == PT_META_CLASS))
	{
	  pt_trigger_text_qualify_name (parser, info, node->buffer_pos, node->info.name.original);
	}
      break;

    case PT_CTE:
      /* the compiler of the text does not find a common table expression, and reads its name as a table */
      info->list.failed = true;
      break;

    case PT_FUNCTION:
      if (!info->resolved && node->info.function.function_type == PT_GENERIC)
	{
	  pt_trigger_text_qualify_function (parser, info, node);
	}
      break;

    case PT_METHOD_CALL:
      /* a stored procedure the text calls without its owner is not found in the text once the names are resolved */
      name = node->info.method_call.method_name;
      if (info->resolved && name != NULL && name->node_type == PT_NAME && name->info.name.original != NULL
	  && strchr (name->info.name.original, '.') == NULL
	  && (jsp_is_existing_stored_procedure (name->info.name.original) || er_errid () != NO_ERROR))
	{
	  info->list.failed = true;
	}
      break;

    case PT_EXPR:
      if (node->info.expr.op == PT_WEEKF && node->info.expr.arg2 != NULL
	  && node->info.expr.arg2->node_type == PT_VALUE && node->info.expr.arg2->buffer_pos < 0)
	{
	  /* the mode of WEEK () not written is taken from default_week_format by the parser */
	  info->list.failed = true;
	}
      else if (!info->resolved && PT_IS_SERIAL (node->info.expr.op))
	{
	  name = node->info.expr.arg1;
	  if (name != NULL && name->node_type == PT_NAME && name->info.name.original != NULL)
	    {
	      pt_trigger_text_qualify_name (parser, info, name->buffer_pos, name->info.name.original);
	    }
	}
      break;

    default:
      break;
    }

  return node;
}

/*
 * pt_trigger_text_depends_on_parameters () - check if the text is lexed differently by the parameters of the session
 *					       that compiles it later
 *   return: true if so
 *   list(in): text and its tokens
 *
 * Note: the text is lexed again by each session that compiles the trigger, while the tree was lexed with the
 *	 parameters of the creator:
 *	 - a backslash in a string literal is an escape or not by no_backslash_escapes (a session parameter)
 *	 - "..." is a delimited identifier or a string literal by ansi_quotes (a client parameter)
 */
static bool
pt_trigger_text_depends_on_parameters (const PT_STATIC_SQL_EDIT_LIST * list)
{
  int i;

  for (i = 0; i < list->token_count; i++)
    {
      const PT_STATIC_SQL_TOKEN *token = &list->tokens[i];

      if (token->kind != PT_SS_TOKEN_QUOTED)
	{
	  continue;
	}
      if (list->text[token->start] == '"')
	{
	  return true;
	}
      if (list->text[token->start] == '\''
	  && memchr (list->text + token->start, '\\', token->end - token->start) != NULL)
	{
	  return true;
	}
    }

  return false;
}

/*
 * pt_external_lob_function_name () - the function of BFILE/CFILE that a function of BLOB/CLOB was before CBRD-26929
 *   return: name of the function, or NULL if the name is not one of them
 *   name(in):
 *   length(in): length of the name
 */
const char *
pt_external_lob_function_name (const char *name, int length)
{
  static const char *const names[][2] = {
    {"bit_to_blob", "bit_to_bfile"},
    {"blob_from_file", "bfile_from_file"},
    {"blob_length", "bfile_length"},
    {"blob_to_bit", "bfile_to_bit"},
    {"char_to_blob", "char_to_bfile"},
    {"char_to_clob", "char_to_cfile"},
    {"clob_from_file", "cfile_from_file"},
    {"clob_length", "cfile_length"},
    {"clob_to_char", "cfile_to_char"}
  };

  for (size_t i = 0; i < sizeof (names) / sizeof (names[0]); i++)
    {
      if (pt_static_sql_token_equals (name, 0, length, names[i][0]))
	{
	  return names[i][1];
	}
    }

  return NULL;
}

/*
 * pt_text_with_external_lob_names () - the text of a PL/CSQL block with BLOB, CLOB and their functions as BFILE, CFILE
 *                                      and theirs (see read_blob_clob_as_external)
 *   return: the text, or NULL if out of memory
 *   parser(in):
 *   text(in):
 *
 * Note: only a call of a function and the type of a CAST are changed. A string literal is not, even when it is a
 *       dynamic SQL.
 */
char *
pt_text_with_external_lob_names (PARSER_CONTEXT * parser, const char *text)
{
  PT_STATIC_SQL_EDIT_LIST list;
  char *result, *p;
  int i, copied = 0;

  /* the lexical options are those of the lexer of PL/CSQL */
  memset (&list, 0, sizeof (list));
  list.text = text;
  list.text_len = (int) strlen (text);
  list.backslash_escapes = false;
  list.ansi_quotes = true;

  if (!pt_static_sql_tokenize (parser, &list))
    {
      return NULL;
    }

  /* a name gets longer by one character */
  result = (char *) parser_alloc (parser, list.text_len + list.token_count + 1);
  if (result == NULL)
    {
      return NULL;
    }

  p = result;
  for (i = 0; i < list.token_count; i++)
    {
      const PT_STATIC_SQL_TOKEN *token = &list.tokens[i];
      const char *name = NULL;

      if (token->kind == PT_SS_TOKEN_PUNCT || text[token->start] == '\'')
	{
	  continue;
	}

      if (pt_static_sql_token_is (&list, i + 1, '('))
	{
	  if (!pt_static_sql_token_is (&list, i - 1, '.'))
	    {
	      name = pt_external_lob_function_name (text + token->start, token->end - token->start);
	    }
	}
      else if (token->kind == PT_SS_TOKEN_IDENT && pt_static_sql_token_is (&list, i + 1, ')')
	       && i > 0 && token[-1].kind == PT_SS_TOKEN_IDENT
	       && pt_static_sql_token_equals (text, token[-1].start, token[-1].end, "as"))
	{
	  if (pt_static_sql_token_equals (text, token->start, token->end, "blob"))
	    {
	      name = "bfile";
	    }
	  else if (pt_static_sql_token_equals (text, token->start, token->end, "clob"))
	    {
	      name = "cfile";
	    }
	}

      if (name != NULL)
	{
	  memcpy (p, text + copied, token->start - copied);
	  p += token->start - copied;
	  strcpy (p, name);
	  p += strlen (name);
	  copied = token->end;
	  parser->flag.has_blob_clob_as_external = 1;
	}
    }
  strcpy (p, text + copied);

  return result;
}

/*
 * pt_trigger_text_as_written () - the text of a trigger condition or action as it is written,
 *                                 with each name that has an owner as [<owner>.<name>]
 *   return: the text, or NULL when the text printed from the tree is to be kept instead
 *   parser(in):
 *   tree(in): the condition or the action parsed from the text
 *   buffer(in): the parse buffer, from buffer_base on
 *   buffer_base(in): position of the first character of buffer
 *   start(in): position of the text in the parse buffer
 *   end(in): end of the text in the parse buffer
 *   resolved(in): the names are resolved
 *
 * Note: the text is not kept when it is lexed differently by the parameters of the session that compiles it later
 *       (see pt_trigger_text_depends_on_parameters ()), when it has a common table expression or a string literal
 *       read in a charset or a collation other than those of the system, when a name is not found in the text,
 *       or when loaddb --no-user-specified-name may find a table of another owner than the one the name gets.
 */
char *
pt_trigger_text_as_written (PARSER_CONTEXT * parser, PT_NODE * tree, const char *buffer, int buffer_base, int start,
			    int end, bool resolved)
{
  PT_TRIGGER_TEXT_INFO info;
  char *text, *result, *p;
  int i, length, copied;

  if (tree == NULL || buffer == NULL || buffer_base < 0 || start <= 0 || start < buffer_base || end <= start
      || (int) strnlen (buffer, end - buffer_base) < end - buffer_base || pt_has_error (parser))
    {
      return NULL;
    }

  /* loaddb --no-user-specified-name finds a table of another owner by its name; the printed text has that owner */
  if (db_get_client_type () == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
    {
      return NULL;
    }

  buffer -= buffer_base;
  for (; start < end && PT_SS_IS_SPACE (buffer[start]); start++);
  for (; end > start && PT_SS_IS_SPACE (buffer[end - 1]); end--);
  if (end <= start)
    {
      return NULL;
    }

  text = (char *) parser_alloc (parser, end - start + 1);
  if (text == NULL)
    {
      return NULL;
    }
  memcpy (text, buffer + start, end - start);
  text[end - start] = '\0';

  memset (&info, 0, sizeof (info));
  info.list.text = text;
  info.list.text_len = end - start;
  info.list.backslash_escapes = !prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES)
    && !parser->flag.strings_have_no_escapes;
  info.list.ansi_quotes = prm_get_bool_value (PRM_ID_ANSI_QUOTES);
  info.base = start;
  info.resolved = resolved;

  if (!pt_static_sql_tokenize (parser, &info.list) || info.list.token_count == 0
      || pt_trigger_text_depends_on_parameters (&info.list))
    {
      return NULL;
    }

  /* CREATE TRIGGER reads a string literal in the charset and the collation of the client, and the compiler of the
   * text in those of the system. The printed text has the charset introducer and the collation. */
  if (!resolved
      && (lang_get_client_charset () != LANG_SYS_CODESET || lang_get_client_collation () != LANG_SYS_COLLATION))
    {
      for (i = 0; i < info.list.token_count; i++)
	{
	  if (info.list.tokens[i].kind == PT_SS_TOKEN_QUOTED && text[info.list.tokens[i].start] == '\'')
	    {
	      return NULL;
	    }
	}
    }

  /* "||" read as OR is written as OR: the compiler of the text reads "||" by pipes_as_concat of its own session */
  if (!prm_get_bool_value (PRM_ID_PIPES_AS_CONCAT))
    {
      for (i = 0; i + 1 < info.list.token_count; i++)
	{
	  if (pt_static_sql_token_is (&info.list, i, '|') && pt_static_sql_token_is (&info.list, i + 1, '|')
	      && info.list.tokens[i].end == info.list.tokens[i + 1].start)
	    {
	      pt_static_sql_add_edit (parser, &info.list, info.list.tokens[i].start, info.list.tokens[i + 1].end,
				      " or ", -1);
	      i++;
	    }
	}
    }

  if (!resolved)
    {
      /* a name the rewrite for DBLink copied is found in the text once, as the remote table it names */
      (void) parser_walk_tree (parser, tree, pt_trigger_text_remote_names_pre, &info, NULL, NULL);
    }
  (void) parser_walk_tree (parser, tree, pt_trigger_text_names_pre, &info, NULL, NULL);

  if (info.list.failed)
    {
      return NULL;
    }

  length = info.list.text_len + 1;
  if (info.list.count > 0)
    {
      qsort (info.list.edits, info.list.count, sizeof (PT_STATIC_SQL_EDIT), pt_static_sql_compare_edits);
      for (i = 0; i < info.list.count; i++)
	{
	  length += (int) strlen (info.list.edits[i].text);
	}
    }

  result = (char *) parser_alloc (parser, length);
  if (result == NULL)
    {
      return NULL;
    }

  p = result;
  copied = 0;
  for (i = 0; i < info.list.count; i++)
    {
      const PT_STATIC_SQL_EDIT *edit = &info.list.edits[i];

      /* a name is found once for each node copied from it */
      if (i > 0 && edit->start == info.list.edits[i - 1].start)
	{
	  continue;
	}
      memcpy (p, text + copied, edit->start - copied);
      p += edit->start - copied;
      copied = edit->end;
      strcpy (p, edit->text);
      p += strlen (edit->text);
    }
  strcpy (p, text + copied);

  return result;
}

/*
 * pt_trigger_text_is_update_object () - check if the text of a trigger action is an UPDATE OBJECT statement
 *   return: true if the first two words are UPDATE and OBJECT
 *   text(in): the stored text of the action
 *
 * Note: the text is kept as it is written, so blanks and comments may be found before and between the words.
 */
bool
pt_trigger_text_is_update_object (const char *text)
{
  PT_STATIC_SQL_EDIT_LIST list;
  int start, end;

  if (text == NULL)
    {
      return false;
    }

  memset (&list, 0, sizeof (list));
  list.text = text;
  list.text_len = (int) strlen (text);

  if (pt_static_sql_next_token (&list, 0, &start, &end) != PT_SS_TOKEN_IDENT
      || !pt_static_sql_token_equals (text, start, end, "update"))
    {
      return false;
    }

  return (pt_static_sql_next_token (&list, end, &start, &end) == PT_SS_TOKEN_IDENT
	  && pt_static_sql_token_equals (text, start, end, "object"));
}
