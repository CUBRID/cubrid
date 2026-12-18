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
 * query_rewrite_predicate.c
 */

#ident "$Id$"

#include <assert.h>
#include <float.h>
#include "query_rewrite.h"

/* the specs a bound of a comparison term reads; a bound of more specs is not paired */
#define QO_COMP_PAIR_BOUND_MAX_SPECS 4

typedef struct qo_comp_pair_bound_info QO_COMP_PAIR_BOUND_INFO;
struct qo_comp_pair_bound_info
{
  UINTPTR col_spec_id;		/* the spec of the compared column */
  UINTPTR spec_ids[QO_COMP_PAIR_BOUND_MAX_SPECS];	/* the other specs the bound reads */
  int spec_cnt;
  bool give_up;			/* the bound cannot be paired */
};

static void qo_converse_sarg_terms (PARSER_CONTEXT * parser, PT_NODE * where, bool in_tree);
static void qo_reduce_comp_pair_terms (PARSER_CONTEXT * parser, PT_NODE ** wherep);
static void qo_rewrite_like_terms (PARSER_CONTEXT * parser, PT_NODE ** wherep);
static bool qo_like_range_is_present (PARSER_CONTEXT * parser, PT_NODE * cnf_list, PT_NODE * like);
static void qo_rewrite_like_in_factor (PARSER_CONTEXT * parser, PT_NODE * node);
static void qo_convert_to_range (PARSER_CONTEXT * parser, PT_NODE ** wherep);
static void qo_apply_range_intersection (PARSER_CONTEXT * parser, PT_NODE ** wherep);
static void qo_fold_is_and_not_null (PARSER_CONTEXT * parser, PT_NODE * from, PT_NODE ** wherep);
static bool qo_fold_or_factors (PARSER_CONTEXT * parser, PT_NODE ** wherep);

/*
 * The values an expression can take while some columns are NULL, for qo_expr_rejects_null (): a set of the three
 * truth values.  For a value that is not a predicate, QO_NULL_EVAL_NOT_NULL stands for every value but NULL.
 */
#define QO_NULL_EVAL_TRUE 0x1
#define QO_NULL_EVAL_FALSE 0x2
#define QO_NULL_EVAL_UNKNOWN 0x4
#define QO_NULL_EVAL_NOT_NULL (QO_NULL_EVAL_TRUE | QO_NULL_EVAL_FALSE)
#define QO_NULL_EVAL_ANY (QO_NULL_EVAL_TRUE | QO_NULL_EVAL_FALSE | QO_NULL_EVAL_UNKNOWN)

/* how many elements of a row value are NULL, for qo_null_eval_row () */
#define QO_NULL_ROW_NONE 0
#define QO_NULL_ROW_SOME 1
#define QO_NULL_ROW_ALL 2

/* the values of an operation that is NULL when either operand is NULL */
#define QO_NULL_EVAL_STRICT(left, right) \
  (((left) == QO_NULL_EVAL_UNKNOWN || (right) == QO_NULL_EVAL_UNKNOWN) ? QO_NULL_EVAL_UNKNOWN : QO_NULL_EVAL_ANY)

/* the columns qo_expr_rejects_null () takes as NULL */
typedef struct qo_null_target QO_NULL_TARGET;
struct qo_null_target
{
  UINTPTR spec_id;		/* columns of this spec */
  PT_NODE *name;		/* only this column of it, or all of them when NULL */
};

static int qo_null_eval (PARSER_CONTEXT * parser, PT_NODE * node, QO_NULL_TARGET * target);

/*
 * qo_rewrite_terms () - checks all subqueries for rewrite optimizations
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   node(in): possible query
 *   arg(in):
 *   continue_walk(in):
 *   
 *   Verify correctness before modifying previous steps
 */
void
qo_rewrite_terms (PARSER_CONTEXT * parser, PT_NODE * nodes, PT_NODE ** terms)
{
  if (*terms)
    {
      qo_converse_sarg_terms (parser, *terms, false);
      qo_reduce_comp_pair_terms (parser, terms);
      qo_rewrite_like_terms (parser, terms);
      qo_convert_to_range (parser, terms);
      qo_apply_range_intersection (parser, terms);
      qo_fold_is_and_not_null (parser, nodes, terms);
    }
}


/*
 * qo_collect_name_spec () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
qo_collect_name_spec (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NAME_SPEC_INFO *info = (PT_NAME_SPEC_INFO *) arg;

  /* To fall through from PT_DOT to PT_NAME, the `node` is changed in PT_DOT.
   * The original `node` needs to be backed up in order to return it later. */
  PT_NODE *backup_node = node;

  *continue_walk = PT_CONTINUE_WALK;

  switch (node->node_type)
    {
    case PT_DOT_:
      node = pt_get_end_path_node (node);
      if (node->node_type != PT_NAME)
	{
	  break;		/* impossible case, give up */
	}
      [[fallthrough]];

    case PT_NAME:
      if (info->c_name->info.name.location > 0 && info->c_name->info.name.location < node->info.name.location)
	{
	  /* next outer join location */
	}
      else
	{
	  if (node->info.name.spec_id == info->c_name->info.name.spec_id)
	    {
	      /* check for name spec is same */
	      if (pt_name_equal (parser, node, info->c_name))
		{
		  info->c_name_num++;	/* found reduced attr */
		}
	    }
	  else
	    {
	      PT_NODE *point, *s_name;

	      /* check for spec in other spec */
	      for (point = info->s_point_list; point; point = point->next)
		{
		  s_name = point;
		  CAST_POINTER_TO_NODE (s_name);
		  if (s_name->info.name.spec_id == node->info.name.spec_id)
		    break;
		}

	      /* not found */
	      if (!point)
		{
		  info->s_point_list = parser_append_node (pt_point (parser, node), info->s_point_list);
		}
	    }
	}

      *continue_walk = PT_LIST_WALK;
      break;

    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      /* simply give up when we find query in predicate */
      info->query_serial_num++;
      break;

    case PT_EXPR:
      if (node->info.expr.op == PT_NEXT_VALUE || node->info.expr.op == PT_CURRENT_VALUE
	  || node->info.expr.op == PT_CURRENT_VALUE_BY_OID)
	{
	  /* simply give up when we find serial */
	  info->query_serial_num++;
	  break;
	}

      if (PT_HAS_COLLATION (info->c_name->type_enum) && node->info.expr.op == PT_CAST
	  && PT_HAS_COLLATION (node->type_enum) && node->info.expr.arg1 != NULL
	  && node->info.expr.arg1->node_type == PT_NAME
	  && node->info.expr.arg1->info.name.spec_id == info->c_name->info.name.spec_id)
	{
	  int cast_coll = LANG_SYS_COLLATION;
	  int name_coll = LANG_SYS_COLLATION;

	  name_coll = PT_GET_COLLATION_MODIFIER (info->c_name);

	  if (!PT_HAS_COLLATION_MODIFIER (info->c_name) && info->c_name->data_type != NULL)
	    {
	      name_coll = info->c_name->data_type->info.data_type.collation_id;
	    }

	  if (PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_CAST_COLL_MODIFIER))
	    {
	      cast_coll = PT_GET_COLLATION_MODIFIER (node);
	    }
	  else if (node->data_type != NULL)
	    {
	      cast_coll = node->data_type->info.data_type.collation_id;
	    }

	  if (cast_coll != name_coll)
	    {
	      /* predicate evaluates with different collation */
	      info->query_serial_num++;
	    }
	}
      break;
    default:
      break;
    }				/* switch (node->node_type) */

  if (info->query_serial_num > 0)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return backup_node;
}

/*
 * qo_collect_name_spec_post () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
static PT_NODE *
qo_collect_name_spec_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NAME_SPEC_INFO *info = (PT_NAME_SPEC_INFO *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (info->query_serial_num > 0)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/* 
 * qo_get_name_by_spec_id () - looks for a name with a matching id
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   node(in): (name) node to compare id's with
 *   arg(in): info of spec and result
 *   continue_walk(in):
 */
PT_NODE *
qo_get_name_by_spec_id (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  SPEC_ID_INFO *info = (SPEC_ID_INFO *) arg;

  if (node->node_type == PT_NAME && node->info.name.spec_id == info->id)
    {
      *continue_walk = PT_STOP_WALK;
      info->appears = true;
    }

  return node;
}

/*
 * qo_check_nullable_op () - classifies whether an expression's operator can
 *   be TRUE even when one of its operands is NULL, so it must never be
 *   treated as proof that a key column is not NULL.
 *   return: true if the operator is nullable-unsafe for 'node' as given
 *   node(in): the expression node to classify
 *
 * Note: shared by qo_check_nullable_expr (), qo_check_nullable_expr_with_spec () and
 *	 pt_where_rejects_column_null (), so the callers can never end up checking a different operator list.
 */
bool
qo_check_nullable_op (PT_NODE * node)
{
  if (node->node_type != PT_EXPR)
    {
      return false;
    }

  switch (node->info.expr.op)
    {
    case PT_IS_NULL:
    case PT_CASE:
    case PT_COALESCE:
    case PT_NVL:
    case PT_NVL2:
    case PT_DECODE:
    case PT_IF:
    case PT_IFNULL:
    case PT_ISNULL:
    case PT_CONCAT_WS:
    case PT_NULLSAFE_EQ:
      /* NEED FUTURE OPTIMIZATION */
      return true;

    case PT_NOT:
      /* NOT EXISTS may be true for NULL operands. */
      return (node->info.expr.arg1 != NULL && node->info.expr.arg1->node_type == PT_EXPR
	      && node->info.expr.arg1->info.expr.op == PT_EXISTS);

    case PT_IS_NOT:
      /* IS NOT TRUE/FALSE/UNKNOWN is true whenever the operand is UNKNOWN, which a NULL
       * operand always is. */
      return true;

    case PT_IS:
      /* IS UNKNOWN is true for a NULL operand; IS TRUE / IS FALSE are not. */
      return (node->info.expr.arg2 != NULL && node->info.expr.arg2->node_type == PT_VALUE
	      && node->info.expr.arg2->type_enum == PT_TYPE_NULL);

    case PT_EQ_ALL:
    case PT_NE_ALL:
    case PT_GE_ALL:
    case PT_GT_ALL:
    case PT_LT_ALL:
    case PT_LE_ALL:
    case PT_IS_NOT_IN:
      {
	PT_NODE *arg2 = node->info.expr.arg2;

	if (arg2 != NULL && arg2->node_type == PT_EXPR && arg2->info.expr.op == PT_CAST)
	  {
	    /* Strip a CAST wrapper so the underlying literal collection can be
	     * checked below. */
	    arg2 = arg2->info.expr.arg1;
	  }

	if (arg2 != NULL && arg2->node_type == PT_VALUE && PT_IS_SET_TYPE (arg2))
	  {
	    return arg2->info.value.data_value.set == NULL;
	  }

	if (arg2 != NULL && arg2->node_type == PT_FUNCTION
	    && (arg2->info.function.function_type == F_SET || arg2->info.function.function_type == F_MULTISET
		|| arg2->info.function.function_type == F_SEQUENCE))
	  {
	    /*
	     * ENUM comparison type checking may represent a literal collection as a
	     * PT_FUNCTION.
	     */
	    return arg2->info.function.arg_list == NULL;
	  }

	return true;
      }

    default:
      return false;
    }
}

/*
 * qo_check_nullable_expr () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
PT_NODE *
qo_check_nullable_expr (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  int *nullable_cntp = (int *) arg;

  /* check for nullable term: expr(..., NULL, ...) can be non-NULL */
  if (qo_check_nullable_op (node))
    {
      (*nullable_cntp)++;
    }

  return node;
}

/*
 * qo_replace_spec_name_null () - replace spec names with PT_TYPE_NULL pt_values
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   node(in): (name) node to compare id's with
 *   arg(in): spec
 *   continue_walk(in):
 */
static PT_NODE *
qo_replace_spec_name_null (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *spec = (PT_NODE *) arg;
  PT_NODE *name;

  if (node->node_type == PT_NAME && node->info.name.spec_id == spec->info.spec.id)
    {
      node->node_type = PT_VALUE;
      node->type_enum = PT_TYPE_NULL;
      /* the value info lies over the name info: clear it, or a flag or a pointer of the name is read as one of the
       * value (is_false_where, false_query) */
      memset (&node->info, 0, sizeof (node->info));
    }

  if (node->node_type == PT_DOT_ && (name = node->info.dot.arg2) && name->info.name.spec_id == spec->info.spec.id)
    {
      parser_free_tree (parser, name);
      parser_free_tree (parser, node->info.expr.arg1);
      node->node_type = PT_VALUE;
      node->type_enum = PT_TYPE_NULL;
      /* By changing this node, we need to null the value container so that we protect parts of the code that ignore
       * type_enum set to PT_TYPE_NULL.  This is particularly problematic on PCs since they have different alignment
       * requirements. The value info lies over the expression info: clear all of it, as above. */
      memset (&node->info, 0, sizeof (node->info));
    }

  return node;
}

/*
 * qo_check_condition_null () -
 *   return:
 *   parser(in): parser environment
 *   path_spec(in): to test attributes as NULL
 *   query_where(in): clause to evaluate
 */
bool
qo_check_condition_null (PARSER_CONTEXT * parser, PT_NODE * path_spec, PT_NODE * query_where)
{
  PT_NODE *where, *term, *prev, *next;
  short location;
  bool result = false;
  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };

  if (query_where == NULL)
    {
      return result;
    }

  where = parser_copy_tree_list (parser, query_where);

  /* ON terms are in the WHERE clause at this point; a false ON term of an outer or anti join removes no row */
  for (prev = NULL, term = where; term != NULL; term = next)
    {
      next = term->next;
      location = 0;
      if (term->node_type == PT_EXPR)
	{
	  location = term->info.expr.location;
	}
      else if (term->node_type == PT_VALUE)
	{
	  location = term->info.value.location;
	}

      if (location > 0)
	{
	  if (prev != NULL)
	    {
	      prev->next = next;
	    }
	  else
	    {
	      where = next;
	    }
	  term->next = NULL;
	  parser_free_tree (parser, term);
	}
      else
	{
	  prev = term;
	}
    }

  if (where == NULL)
    {
      return result;
    }

  where = parser_walk_tree (parser, where, qo_replace_spec_name_null, path_spec, NULL, NULL);

  sc_info.top_node = where;
  sc_info.donot_fold = false;
  where = pt_semantic_type (parser, where, &sc_info);
  result = pt_false_search_condition (parser, where);
  parser_free_tree (parser, where);

  /*
   * Ignore any error returned from semantic type check.
   * Just wanted to evaluate where clause with nulled spec names.
   */
  if (pt_has_error (parser))
    {
      parser_free_tree (parser, parser->error_msgs);
      parser->error_msgs = NULL;
    }

  return result;
}

/*
 * qo_has_alternative_without_spec () - can a RANGE / IN / op SOME term reading the spec be true without it?
 *   return: true if the left operand does not read the spec and the alternatives read it only in part,
 *           or read it in a collection whose alternatives cannot be enumerated
 *   parser(in):
 *   node(in): expression to check
 *   info(in): spec to look for
 */
static bool
qo_has_alternative_without_spec (PARSER_CONTEXT * parser, PT_NODE * node, SPEC_ID_INFO * info)
{
  PT_NODE *alt, *list, *save_next, *save_or_next;
  bool is_or_list, with_spec = false, without_spec = false;

  if (node->node_type != PT_EXPR || node->info.expr.arg2 == NULL)
    {
      return false;
    }

  switch (node->info.expr.op)
    {
    case PT_RANGE:
    case PT_IS_IN:
    case PT_EQ_SOME:
    case PT_NE_SOME:
    case PT_GE_SOME:
    case PT_GT_SOME:
    case PT_LT_SOME:
    case PT_LE_SOME:
      break;

    default:
      return false;
    }

  info->appears = false;
  parser_walk_tree (parser, node->info.expr.arg1, qo_get_name_by_spec_id, info, NULL, NULL);
  if (info->appears)
    {
      return false;
    }

  list = node->info.expr.arg2;
  is_or_list = (node->info.expr.op == PT_RANGE);
  if (!is_or_list)
    {
      while (list != NULL && list->node_type == PT_EXPR && list->info.expr.op == PT_CAST)
	{
	  list = list->info.expr.arg1;
	}

      if (list == NULL || PT_IS_QUERY_NODE_TYPE (list->node_type))
	{
	  return false;
	}

      if (list->node_type != PT_FUNCTION
	  || (list->info.function.function_type != F_SET && list->info.function.function_type != F_MULTISET
	      && list->info.function.function_type != F_SEQUENCE))
	{
	  /* e.g. a set union: any element may come from the other operand */
	  info->appears = false;
	  parser_walk_tree (parser, list, qo_get_name_by_spec_id, info, NULL, NULL);
	  return info->appears;
	}

      list = list->info.function.arg_list;
    }

  for (alt = list; alt != NULL && !(with_spec && without_spec); alt = is_or_list ? alt->or_next : alt->next)
    {
      /* parser_walk_tree follows both next and or_next */
      save_next = alt->next;
      save_or_next = alt->or_next;
      alt->next = alt->or_next = NULL;

      info->appears = false;
      parser_walk_tree (parser, alt, qo_get_name_by_spec_id, info, NULL, NULL);
      with_spec = with_spec || info->appears;
      without_spec = without_spec || !info->appears;

      alt->next = save_next;
      alt->or_next = save_or_next;
    }

  return with_spec && without_spec;
}

/*
 * qo_check_nullable_expr_with_spec () -
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in):
 *   continue_walk(in):
 */
PT_NODE *
qo_check_nullable_expr_with_spec (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  SPEC_ID_INFO *info = (SPEC_ID_INFO *) arg;

  /* check for nullable term: expr(..., NULL, ...) can be non-NULL */
  if (qo_check_nullable_op (node))
    {
      info->appears = false;
      parser_walk_tree (parser, node, qo_get_name_by_spec_id, info, NULL, NULL);
      if (info->appears)
	{
	  info->nullable = true;
	  *continue_walk = PT_STOP_WALK;
	}
    }
  else if (qo_has_alternative_without_spec (parser, node, info))
    {
      info->nullable = true;
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * qo_null_target_matches () - is the name one of the columns that qo_expr_rejects_null () takes as NULL?
 *   return: bool
 *   parser(in):
 *   name(in): node to check
 *   target(in): the columns taken as NULL
 */
static bool
qo_null_target_matches (PARSER_CONTEXT * parser, PT_NODE * name, QO_NULL_TARGET * target)
{
  if (name == NULL || name->node_type != PT_NAME || name->info.name.spec_id != target->spec_id)
    {
      return false;
    }

  if (target->name != NULL)
    {
      return pt_name_equal (parser, name, target->name);
    }

  /* a column or the OID of the row an outer join pads with NULL; a class or shared attribute is not padded */
  return name->info.name.meta_class == PT_NORMAL || name->info.name.meta_class == PT_OID_ATTR;
}

/*
 * qo_null_eval_map () - the values of an operation of one truth value, from the values of its operand
 *   return: set of QO_NULL_EVAL_* values
 *   values(in): set of values the operand can take
 *   if_true(in), if_false(in), if_unknown(in): the operation's value for each value of the operand
 */
static int
qo_null_eval_map (int values, int if_true, int if_false, int if_unknown)
{
  return (((values & QO_NULL_EVAL_TRUE) ? if_true : 0) | ((values & QO_NULL_EVAL_FALSE) ? if_false : 0)
	  | ((values & QO_NULL_EVAL_UNKNOWN) ? if_unknown : 0));
}

/*
 * qo_null_eval_combine () - the values of AND, OR or XOR in three-valued logic, from the values of the operands
 *   return: set of QO_NULL_EVAL_* values
 *   op(in): PT_AND, PT_OR or PT_XOR
 *   left(in), right(in): sets of values the operands can take
 */
static int
qo_null_eval_combine (PT_OP_TYPE op, int left, int right)
{
  int result = 0, l, r;

  for (l = QO_NULL_EVAL_TRUE; l <= QO_NULL_EVAL_UNKNOWN; l <<= 1)
    {
      for (r = QO_NULL_EVAL_TRUE; r <= QO_NULL_EVAL_UNKNOWN && (left & l); r <<= 1)
	{
	  if (!(right & r))
	    {
	      continue;
	    }

	  if (op == PT_AND)
	    {
	      result |= ((l == QO_NULL_EVAL_FALSE || r == QO_NULL_EVAL_FALSE) ? QO_NULL_EVAL_FALSE
			 : (l == QO_NULL_EVAL_UNKNOWN || r == QO_NULL_EVAL_UNKNOWN) ? QO_NULL_EVAL_UNKNOWN
			 : QO_NULL_EVAL_TRUE);
	    }
	  else if (op == PT_OR)
	    {
	      result |= ((l == QO_NULL_EVAL_TRUE || r == QO_NULL_EVAL_TRUE) ? QO_NULL_EVAL_TRUE
			 : (l == QO_NULL_EVAL_UNKNOWN || r == QO_NULL_EVAL_UNKNOWN) ? QO_NULL_EVAL_UNKNOWN
			 : QO_NULL_EVAL_FALSE);
	    }
	  else
	    {
	      assert (op == PT_XOR);
	      result |= ((l == QO_NULL_EVAL_UNKNOWN || r == QO_NULL_EVAL_UNKNOWN) ? QO_NULL_EVAL_UNKNOWN
			 : (l == r) ? QO_NULL_EVAL_FALSE : QO_NULL_EVAL_TRUE);
	    }
	}
    }

  return result;
}

/*
 * qo_null_eval_list () - the values of an operand that pt_cnf () can make a list: an AND over next of ORs over
 *			   or_next
 *   return: set of QO_NULL_EVAL_* values
 *   parser(in):
 *   list(in): operand
 *   target(in): the columns taken as NULL
 *   follow_next(in): false for a WHERE term, which links the next term with next
 */
static int
qo_null_eval_list (PARSER_CONTEXT * parser, PT_NODE * list, QO_NULL_TARGET * target, bool follow_next)
{
  PT_NODE *conj, *disj;
  int values = QO_NULL_EVAL_TRUE, disj_values;

  if (list == NULL)
    {
      return QO_NULL_EVAL_ANY;
    }

  if (list->or_next == NULL && (list->next == NULL || !follow_next))
    {
      return qo_null_eval (parser, list, target);
    }

  for (conj = list; conj != NULL; conj = follow_next ? conj->next : NULL)
    {
      disj_values = QO_NULL_EVAL_FALSE;
      for (disj = conj; disj != NULL; disj = disj->or_next)
	{
	  disj_values = qo_null_eval_combine (PT_OR, disj_values, qo_null_eval (parser, disj, target));
	}

      values = qo_null_eval_combine (PT_AND, values, disj_values);
    }

  return values;
}

/*
 * qo_null_where_rejects () - does the WHERE of a subquery reject every row while the target columns are NULL?
 *   return: true if a term of the WHERE cannot be TRUE then
 *   parser(in):
 *   where(in): WHERE terms of the subquery
 *   target(in): the columns taken as NULL
 */
static bool
qo_null_where_rejects (PARSER_CONTEXT * parser, PT_NODE * where, QO_NULL_TARGET * target)
{
  PT_NODE *term;

  for (term = where; term != NULL; term = term->next)
    {
      if (term->node_type == PT_EXPR && term->info.expr.location > 0)
	{
	  /* an ON condition of an outer join keeps the preserved rows it rejects */
	  continue;
	}

      if (!(qo_null_eval_list (parser, term, target, false) & QO_NULL_EVAL_TRUE))
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_null_query_is_empty () - does the subquery return no row while the target columns are NULL?
 *   return: true if a WHERE term of the subquery cannot be TRUE then
 *   parser(in):
 *   query(in): subquery
 *   target(in): the columns taken as NULL
 */
static bool
qo_null_query_is_empty (PARSER_CONTEXT * parser, PT_NODE * query, QO_NULL_TARGET * target)
{
  switch (query->node_type)
    {
    case PT_UNION:
      return (qo_null_query_is_empty (parser, query->info.query.q.union_.arg1, target)
	      && qo_null_query_is_empty (parser, query->info.query.q.union_.arg2, target));

    case PT_INTERSECTION:
      return (qo_null_query_is_empty (parser, query->info.query.q.union_.arg1, target)
	      || qo_null_query_is_empty (parser, query->info.query.q.union_.arg2, target));

    case PT_DIFFERENCE:
      return qo_null_query_is_empty (parser, query->info.query.q.union_.arg1, target);

    case PT_SELECT:
      break;

    default:
      return false;
    }

  /* an aggregate with no GROUP BY makes a row of no row, and a hierarchical query applies WHERE after CONNECT BY */
  if (query->info.query.q.select.connect_by != NULL
      || (query->info.query.q.select.group_by == NULL && pt_has_aggregate (parser, query)))
    {
      return false;
    }

  return qo_null_where_rejects (parser, query->info.query.q.select.where, target);
}

/*
 * qo_null_query_value_is_null () - is the value of a scalar subquery NULL while the target columns are NULL?
 *   return: true if the subquery returns no row, or MIN, MAX, SUM, ... with no GROUP BY of no row
 *   parser(in):
 *   query(in): subquery
 *   target(in): the columns taken as NULL
 */
static bool
qo_null_query_value_is_null (PARSER_CONTEXT * parser, PT_NODE * query, QO_NULL_TARGET * target)
{
  PT_NODE *col;

  if (qo_null_query_is_empty (parser, query, target))
    {
      return true;
    }

  if (query->node_type != PT_SELECT || query->info.query.q.select.group_by != NULL
      || query->info.query.q.select.connect_by != NULL)
    {
      return false;
    }

  col = query->info.query.q.select.list;
  if (col == NULL || col->next != NULL || col->node_type != PT_FUNCTION || PT_IS_ANALYTIC_NODE (col))
    {
      return false;
    }

  switch (col->info.function.function_type)
    {
    case PT_MIN:
    case PT_MAX:
    case PT_SUM:
    case PT_AVG:
    case PT_STDDEV:
    case PT_VARIANCE:
    case PT_STDDEV_POP:
    case PT_VAR_POP:
    case PT_STDDEV_SAMP:
    case PT_VAR_SAMP:
    case PT_AGG_BIT_AND:
    case PT_AGG_BIT_OR:
    case PT_AGG_BIT_XOR:
    case PT_GROUP_CONCAT:
    case PT_JSON_ARRAYAGG:
    case PT_JSON_OBJECTAGG:
    case PT_MEDIAN:
    case PT_PERCENTILE_CONT:
    case PT_PERCENTILE_DISC:
      /* NULL of no row, unlike COUNT; a HAVING that rejects the row leaves no row, NULL as well */
      return qo_null_where_rejects (parser, query->info.query.q.select.where, target);

    default:
      return false;
    }
}

/*
 * qo_null_eval_row () - how many elements of a row value (a, b, ...) are NULL while the target columns are?
 *   return: QO_NULL_ROW_NONE if the operand is not a row or no element is known to be NULL, QO_NULL_ROW_SOME if one is,
 *	     QO_NULL_ROW_ALL if every element is
 *   parser(in):
 *   node(in): an operand of a comparison
 *   target(in): the columns taken as NULL
 *
 * Note: rows are compared element by element (the executor does not take NULL = NULL as TRUE there): a row whose
 *	 elements are all NULL compares UNKNOWN with any row, and a row with a NULL element is equal to no row.
 *	 The row is not a NULL value itself, so qo_null_eval () does not take it as one (it IS NOT NULL).
 */
static int
qo_null_eval_row (PARSER_CONTEXT * parser, PT_NODE * node, QO_NULL_TARGET * target)
{
  PT_NODE *elem;
  int n_elems = 0, n_nulls = 0;
  bool has_null = false;

  if (node == NULL || node->node_type != PT_FUNCTION || node->info.function.function_type != F_SEQUENCE)
    {
      return QO_NULL_ROW_NONE;
    }

  for (elem = node->info.function.arg_list; elem != NULL; elem = elem->next)
    {
      int row;

      n_elems++;
      if (qo_null_eval (parser, elem, target) == QO_NULL_EVAL_UNKNOWN)
	{
	  n_nulls++;
	  continue;
	}

      row = qo_null_eval_row (parser, elem, target);
      if (row == QO_NULL_ROW_ALL)
	{
	  n_nulls++;
	}
      else if (row == QO_NULL_ROW_SOME)
	{
	  has_null = true;
	}
    }

  if (n_elems > 0 && n_nulls == n_elems)
    {
      return QO_NULL_ROW_ALL;
    }

  return (n_nulls > 0 || has_null) ? QO_NULL_ROW_SOME : QO_NULL_ROW_NONE;
}

/*
 * qo_null_eval_row_compare () - the values of x op y when x or y is a row value with NULL elements
 *   return: set of QO_NULL_EVAL_* values, or -1 when the rows do not decide them
 *   parser(in):
 *   op(in): PT_EQ, PT_NE, PT_GE, PT_GT, PT_LT or PT_LE
 *   x(in), y(in): the operands
 *   target(in): the columns taken as NULL
 */
static int
qo_null_eval_row_compare (PARSER_CONTEXT * parser, PT_OP_TYPE op, PT_NODE * x, PT_NODE * y, QO_NULL_TARGET * target)
{
  int row_x = qo_null_eval_row (parser, x, target);
  int row_y = qo_null_eval_row (parser, y, target);

  if (row_x == QO_NULL_ROW_ALL || row_y == QO_NULL_ROW_ALL)
    {
      return QO_NULL_EVAL_UNKNOWN;
    }

  if (row_x == QO_NULL_ROW_SOME || row_y == QO_NULL_ROW_SOME)
    {
      if (op == PT_EQ)
	{
	  return QO_NULL_EVAL_FALSE | QO_NULL_EVAL_UNKNOWN;
	}
      if (op == PT_NE)
	{
	  return QO_NULL_EVAL_TRUE | QO_NULL_EVAL_UNKNOWN;
	}
      /* < and the others decide by the first pair of elements that differ, which may come before the NULL */
    }

  return -1;
}

/*
 * qo_null_eval_quantified () - the values of IN, NOT IN, op SOME and op ALL: an OR (an AND for NOT IN and ALL) of the
 *				comparisons of the left operand with the elements, FALSE (TRUE) for no element
 *   return: set of QO_NULL_EVAL_* values
 *   parser(in):
 *   expr(in): IN, NOT IN, op SOME or op ALL
 *   target(in): the columns taken as NULL
 */
static int
qo_null_eval_quantified (PARSER_CONTEXT * parser, PT_NODE * expr, QO_NULL_TARGET * target)
{
  PT_OP_TYPE op = expr->info.expr.op;
  bool is_all = (op == PT_IS_NOT_IN || op == PT_EQ_ALL || op == PT_NE_ALL || op == PT_GE_ALL || op == PT_GT_ALL
		 || op == PT_LT_ALL || op == PT_LE_ALL);
  int on_empty = is_all ? QO_NULL_EVAL_TRUE : QO_NULL_EVAL_FALSE;
  PT_OP_TYPE cmp_op;
  int left, values, cmp;
  PT_NODE *set, *elem;

  left = qo_null_eval_list (parser, expr->info.expr.arg1, target, true);
  if (qo_null_eval_row (parser, expr->info.expr.arg1, target) == QO_NULL_ROW_ALL)
    {
      /* compares UNKNOWN with each element or row, as a NULL does */
      left = QO_NULL_EVAL_UNKNOWN;
    }

  /* the comparison with each element */
  switch (op)
    {
    case PT_IS_IN:
    case PT_EQ_SOME:
    case PT_EQ_ALL:
      cmp_op = PT_EQ;
      break;
    case PT_IS_NOT_IN:
    case PT_NE_SOME:
    case PT_NE_ALL:
      cmp_op = PT_NE;
      break;
    case PT_GE_SOME:
    case PT_GE_ALL:
      cmp_op = PT_GE;
      break;
    case PT_GT_SOME:
    case PT_GT_ALL:
      cmp_op = PT_GT;
      break;
    case PT_LT_SOME:
    case PT_LT_ALL:
      cmp_op = PT_LT;
      break;
    default:
      cmp_op = PT_LE;
      break;
    }

  set = expr->info.expr.arg2;
  while (set != NULL && set->node_type == PT_EXPR && set->info.expr.op == PT_CAST)
    {
      set = set->info.expr.arg1;
    }

  if (set == NULL)
    {
      return QO_NULL_EVAL_ANY;
    }

  if ((set->node_type == PT_VALUE && set->info.value.is_false_where)
      || (PT_IS_QUERY_NODE_TYPE (set->node_type) && qo_null_query_is_empty (parser, set, target)))
    {
      return on_empty;
    }

  if (set->node_type == PT_VALUE && PT_IS_SET_TYPE (set))
    {
      elem = set->info.value.data_value.set;
    }
  else if (set->node_type == PT_FUNCTION
	   && (set->info.function.function_type == F_SET || set->info.function.function_type == F_MULTISET
	       || set->info.function.function_type == F_SEQUENCE))
    {
      elem = set->info.function.arg_list;
    }
  else
    {
      /* rows of a subquery, or elements not known: a NULL left operand compares UNKNOWN with each of them */
      return (left == QO_NULL_EVAL_UNKNOWN) ? (QO_NULL_EVAL_UNKNOWN | on_empty) : QO_NULL_EVAL_ANY;
    }

  /* FALSE and TRUE are what OR and AND start from */
  values = on_empty;
  for (; elem != NULL; elem = elem->next)
    {
      cmp = QO_NULL_EVAL_STRICT (left, qo_null_eval (parser, elem, target));
      if (cmp != QO_NULL_EVAL_UNKNOWN)
	{
	  int row_cmp = qo_null_eval_row_compare (parser, cmp_op, expr->info.expr.arg1, elem, target);

	  cmp = (row_cmp < 0) ? cmp : row_cmp;
	}

      values = qo_null_eval_combine (is_all ? PT_AND : PT_OR, values, cmp);
    }

  return values;
}

/*
 * qo_null_eval_expr () - the values of an expression while the target columns are NULL
 *   return: set of QO_NULL_EVAL_* values
 *   parser(in):
 *   expr(in): PT_EXPR node
 *   target(in): the columns taken as NULL
 *
 * Note: an operation not listed is taken to be NULL when any of its operands is; one that can be other than NULL on a
 *	 NULL operand is listed, as one whose later operand is an option that a NULL leaves at its default (ESCAPE NULL,
 *	 WEEK (d, NULL)).
 */
static int
qo_null_eval_expr (PARSER_CONTEXT * parser, PT_NODE * expr, QO_NULL_TARGET * target)
{
  PT_OP_TYPE op = expr->info.expr.op;
  PT_NODE *arg1 = expr->info.expr.arg1, *arg2 = expr->info.expr.arg2, *alt;
  int left, values, alt_values;

  if (op == PT_EQ || op == PT_NE || op == PT_GE || op == PT_GT || op == PT_LT || op == PT_LE)
    {
      /* a comparison of rows; a row IN list can be rewritten to an OR of these */
      values = qo_null_eval_row_compare (parser, op, arg1, arg2, target);
      if (values >= 0)
	{
	  return values;
	}
    }

  switch (op)
    {
    case PT_AND:
    case PT_OR:
    case PT_XOR:
      return qo_null_eval_combine (op, qo_null_eval_list (parser, arg1, target, true),
				   qo_null_eval_list (parser, arg2, target, true));

    case PT_NOT:
      return qo_null_eval_map (qo_null_eval_list (parser, arg1, target, true), QO_NULL_EVAL_FALSE, QO_NULL_EVAL_TRUE,
			       QO_NULL_EVAL_UNKNOWN);

    case PT_IS_NULL:
      return qo_null_eval_map (qo_null_eval_list (parser, arg1, target, true), QO_NULL_EVAL_FALSE, QO_NULL_EVAL_FALSE,
			       QO_NULL_EVAL_TRUE);

    case PT_IS_NOT_NULL:
      return qo_null_eval_map (qo_null_eval_list (parser, arg1, target, true), QO_NULL_EVAL_TRUE, QO_NULL_EVAL_TRUE,
			       QO_NULL_EVAL_FALSE);

    case PT_IS:
    case PT_IS_NOT:
      /* p IS [NOT] TRUE, FALSE or UNKNOWN */
      if (arg2 == NULL || arg2->node_type != PT_VALUE)
	{
	  return QO_NULL_EVAL_ANY;
	}

      left = qo_null_eval_list (parser, arg1, target, true);
      if (arg2->type_enum == PT_TYPE_NULL)
	{
	  values = qo_null_eval_map (left, QO_NULL_EVAL_FALSE, QO_NULL_EVAL_FALSE, QO_NULL_EVAL_TRUE);
	}
      else if (arg2->type_enum == PT_TYPE_LOGICAL || arg2->type_enum == PT_TYPE_INTEGER)
	{
	  values = ((arg2->info.value.data_value.i != 0)
		    ? qo_null_eval_map (left, QO_NULL_EVAL_TRUE, QO_NULL_EVAL_FALSE, QO_NULL_EVAL_FALSE)
		    : qo_null_eval_map (left, QO_NULL_EVAL_FALSE, QO_NULL_EVAL_TRUE, QO_NULL_EVAL_FALSE));
	}
      else
	{
	  return QO_NULL_EVAL_ANY;
	}

      return ((op == PT_IS) ? values
	      : qo_null_eval_map (values, QO_NULL_EVAL_FALSE, QO_NULL_EVAL_TRUE, QO_NULL_EVAL_UNKNOWN));

    case PT_BETWEEN:
    case PT_NOT_BETWEEN:
      /* x BETWEEN lo AND hi is (x >= lo) AND (x <= hi), and NOT BETWEEN is its negation; a rewrite leaves other
       * bounds, as LIKE '1%' does x BETWEEN '1' GE_LT '2', and each bound compares x as a comparison does */
      if (arg2 == NULL || arg2->node_type != PT_EXPR)
	{
	  return QO_NULL_EVAL_ANY;
	}

      left = qo_null_eval_list (parser, arg1, target, true);
      switch (arg2->info.expr.op)
	{
	case PT_BETWEEN_AND:
	case PT_BETWEEN_GE_LE:
	case PT_BETWEEN_GE_LT:
	case PT_BETWEEN_GT_LE:
	case PT_BETWEEN_GT_LT:
	  values = qo_null_eval_combine (PT_AND,
					 QO_NULL_EVAL_STRICT (left,
							      qo_null_eval_list (parser, arg2->info.expr.arg1, target,
										 true)),
					 QO_NULL_EVAL_STRICT (left,
							      qo_null_eval_list (parser, arg2->info.expr.arg2, target,
										 true)));
	  break;

	case PT_BETWEEN_EQ_NA:
	case PT_BETWEEN_GE_INF:
	case PT_BETWEEN_GT_INF:
	case PT_BETWEEN_INF_LE:
	case PT_BETWEEN_INF_LT:
	  values = QO_NULL_EVAL_STRICT (left, qo_null_eval_list (parser, arg2->info.expr.arg1, target, true));
	  break;

	default:
	  return QO_NULL_EVAL_ANY;
	}
      return ((op == PT_BETWEEN) ? values
	      : qo_null_eval_map (values, QO_NULL_EVAL_FALSE, QO_NULL_EVAL_TRUE, QO_NULL_EVAL_UNKNOWN));

    case PT_RANGE:
      /* an OR over the alternatives on or_next, each comparing x with one or two bounds */
      left = qo_null_eval_list (parser, arg1, target, true);
      if (qo_null_eval_row (parser, arg1, target) == QO_NULL_ROW_ALL)
	{
	  /* compares UNKNOWN with each bound, as a NULL does */
	  left = QO_NULL_EVAL_UNKNOWN;
	}
      values = QO_NULL_EVAL_FALSE;
      for (alt = arg2; alt != NULL; alt = alt->or_next)
	{
	  if (alt->node_type != PT_EXPR)
	    {
	      return QO_NULL_EVAL_ANY;
	    }

	  switch (alt->info.expr.op)
	    {
	    case PT_BETWEEN_EQ_NA:
	      alt_values = QO_NULL_EVAL_STRICT (left, qo_null_eval (parser, alt->info.expr.arg1, target));
	      if (alt_values != QO_NULL_EVAL_UNKNOWN)
		{
		  /* a row IN list becomes a RANGE of row equalities */
		  int row_cmp = qo_null_eval_row_compare (parser, PT_EQ, arg1, alt->info.expr.arg1, target);

		  alt_values = (row_cmp < 0) ? alt_values : row_cmp;
		}
	      break;

	    case PT_BETWEEN_GE_INF:
	    case PT_BETWEEN_GT_INF:
	    case PT_BETWEEN_INF_LE:
	    case PT_BETWEEN_INF_LT:
	      alt_values = QO_NULL_EVAL_STRICT (left, qo_null_eval (parser, alt->info.expr.arg1, target));
	      break;

	    case PT_BETWEEN_AND:
	    case PT_BETWEEN_GE_LE:
	    case PT_BETWEEN_GE_LT:
	    case PT_BETWEEN_GT_LE:
	    case PT_BETWEEN_GT_LT:
	      alt_values = qo_null_eval_combine (PT_AND,
						 QO_NULL_EVAL_STRICT (left,
								      qo_null_eval (parser, alt->info.expr.arg1,
										    target)),
						 QO_NULL_EVAL_STRICT (left,
								      qo_null_eval (parser, alt->info.expr.arg2,
										    target)));
	      break;

	    default:
	      return QO_NULL_EVAL_ANY;
	    }

	  values = qo_null_eval_combine (PT_OR, values, alt_values);
	}

      return values;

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
      return qo_null_eval_quantified (parser, expr, target);

    case PT_EXISTS:
      if (arg1 != NULL && arg1->node_type == PT_VALUE && arg1->info.value.is_false_where)
	{
	  return QO_NULL_EVAL_FALSE;
	}

      if (arg1 == NULL || !PT_IS_QUERY_NODE_TYPE (arg1->node_type))
	{
	  return QO_NULL_EVAL_ANY;
	}

      return qo_null_query_is_empty (parser, arg1, target) ? QO_NULL_EVAL_FALSE : QO_NULL_EVAL_NOT_NULL;

    case PT_STRCAT:
    case PT_CONCAT:
    case PT_PLUS:
      if (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING)
	  && (op != PT_PLUS || !PT_IS_NUMERIC_TYPE (expr->type_enum)))
	{
	  /* a NULL operand of a string concatenation is an empty string */
	  return QO_NULL_EVAL_ANY;
	}
      [[fallthrough]];

    case PT_EQ:
    case PT_NE:
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:
    case PT_LIKE:
    case PT_NOT_LIKE:
    case PT_RLIKE:
    case PT_NOT_RLIKE:
    case PT_RLIKE_BINARY:
    case PT_NOT_RLIKE_BINARY:
    case PT_MINUS:
    case PT_TIMES:
    case PT_DIVIDE:
    case PT_MOD:
    case PT_MODULUS:
    case PT_DIV:
    case PT_BIT_AND:
    case PT_BIT_OR:
    case PT_BIT_XOR:
    case PT_BITSHIFT_LEFT:
    case PT_BITSHIFT_RIGHT:
      /* NULL when either operand is NULL; the ESCAPE of LIKE is in a PT_LIKE_ESCAPE operand, NULL by its pattern */
      return QO_NULL_EVAL_STRICT (qo_null_eval_list (parser, arg1, target, true),
				  qo_null_eval_list (parser, arg2, target, true));

    case PT_CASE:
    case PT_DECODE:
    case PT_IF:
    case PT_COALESCE:
    case PT_NVL:
    case PT_NVL2:
    case PT_IFNULL:
    case PT_ISNULL:
    case PT_CONCAT_WS:
    case PT_NULLIF:
    case PT_FIELD:
    case PT_NULLSAFE_EQ:
    case PT_TYPEOF:
    case PT_COERCIBILITY:
    case PT_RAND:
    case PT_DRAND:
    case PT_RANDOM:
    case PT_DRANDOM:
    case PT_DEFAULTF:
    case PT_INCR:
    case PT_DECR:
    case PT_PRIOR:
    case PT_QPRIOR:
    case PT_CONNECT_BY_ROOT:
    case PT_SYS_CONNECT_BY_PATH:
    case PT_PATH_EXPR_SET:
    case PT_OID_OF_DUPLICATE_KEY:
    case PT_DISK_SIZE:
      /* can be other than NULL on a NULL operand, or reads another row; DISK_SIZE (NULL) is 0
       * (fetch_op_disk_size (), CBRD-28746) */
      return QO_NULL_EVAL_ANY;

    case PT_LIKE_ESCAPE:
    case PT_LIKE_LOWER_BOUND:
    case PT_LIKE_UPPER_BOUND:
    case PT_WEEKF:
      /* NULL by the first operand only: a NULL later operand is an option left at its default - LIKE and its bounds
       * take a NULL escape character as none, WEEK (d, NULL) takes the default mode */
      return QO_NULL_EVAL_STRICT (qo_null_eval_list (parser, arg1, target, true), QO_NULL_EVAL_ANY);

    case PT_REPLACE:
      if (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING))
	{
	  /* a NULL search or replacement string is an empty string */
	  return QO_NULL_EVAL_ANY;
	}
      [[fallthrough]];

    default:
      /* NULL when any operand is NULL, and the target column may be any of them; an operator that can be other than
       * NULL on a NULL operand is listed above */
      values = QO_NULL_EVAL_STRICT (qo_null_eval_list (parser, arg1, target, true),
				    qo_null_eval_list (parser, arg2, target, true));
      return ((expr->info.expr.arg3 == NULL) ? values
	      : QO_NULL_EVAL_STRICT (values, qo_null_eval_list (parser, expr->info.expr.arg3, target, true)));
    }
}

/*
 * qo_null_eval () - the values of an expression while the target columns are NULL
 *   return: set of QO_NULL_EVAL_* values; for a value that is not a predicate, QO_NULL_EVAL_NOT_NULL stands for every
 *	     value but NULL
 *   parser(in):
 *   node(in): the expression, without what it links with next or or_next
 *   target(in): the columns taken as NULL
 */
static int
qo_null_eval (PARSER_CONTEXT * parser, PT_NODE * node, QO_NULL_TARGET * target)
{
  PT_NODE *arg;
  int i, nstrict;

  if (node == NULL)
    {
      return QO_NULL_EVAL_ANY;
    }

  switch (node->node_type)
    {
    case PT_NAME:
      return qo_null_target_matches (parser, node, target) ? QO_NULL_EVAL_UNKNOWN : QO_NULL_EVAL_ANY;

    case PT_DOT_:
      /* a path from a NULL object, as qo_replace_spec_name_null () takes it */
      return qo_null_target_matches (parser, node->info.dot.arg2, target) ? QO_NULL_EVAL_UNKNOWN : QO_NULL_EVAL_ANY;

    case PT_VALUE:
      return (node->type_enum == PT_TYPE_NULL) ? QO_NULL_EVAL_UNKNOWN : QO_NULL_EVAL_NOT_NULL;

    case PT_EXPR:
      return qo_null_eval_expr (parser, node, target);

    case PT_FUNCTION:
      switch (node->info.function.function_type)
	{
	case F_INSERT_SUBSTRING:
	  if (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING))
	    {
	      /* a NULL string is an empty string */
	      return QO_NULL_EVAL_ANY;
	    }
	  [[fallthrough]];

	case F_JSON_MERGE:
	case F_JSON_MERGE_PATCH:
	case F_JSON_REMOVE:
	case F_JSON_GET_ALL_PATHS:
	case F_JSON_KEYS:
	case F_JSON_CONTAINS_PATH:
	case F_JSON_EXTRACT:
	case F_JSON_CONTAINS:
	case F_JSON_DEPTH:
	case F_JSON_LENGTH:
	case F_JSON_PRETTY:
	case F_JSON_QUOTE:
	case F_JSON_TYPE:
	case F_JSON_UNQUOTE:
	case F_JSON_VALID:
	case F_REGEXP_COUNT:
	case F_REGEXP_INSTR:
	case F_REGEXP_LIKE:
	case F_REGEXP_REPLACE:
	case F_REGEXP_SUBSTR:
	  /* NULL when any argument is NULL */
	  nstrict = -1;
	  break;

	case F_JSON_SEARCH:
	  /* JSON_SEARCH (doc, one_or_all, str, escape, ...): a NULL escape is the default one */
	  nstrict = 3;
	  break;

	case F_ELT:
	case F_JSON_INSERT:
	case F_JSON_REPLACE:
	case F_JSON_SET:
	case F_JSON_ARRAY_APPEND:
	case F_JSON_ARRAY_INSERT:
	  /* NULL by the index or the document; a NULL value to put in the document is a JSON null */
	  nstrict = 1;
	  break;

	default:
	  /* JSON_ARRAY (NULL) and JSON_OBJECT ('k', NULL) are not NULL; collections, aggregates and methods */
	  return QO_NULL_EVAL_ANY;
	}

      for (arg = node->info.function.arg_list, i = 0; arg != NULL && i != nstrict; arg = arg->next, i++)
	{
	  if (qo_null_eval (parser, arg, target) == QO_NULL_EVAL_UNKNOWN)
	    {
	      return QO_NULL_EVAL_UNKNOWN;
	    }
	}

      return QO_NULL_EVAL_ANY;

    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      return qo_null_query_value_is_null (parser, node, target) ? QO_NULL_EVAL_UNKNOWN : QO_NULL_EVAL_ANY;

    default:
      /* a host variable, a method call, ... */
      return QO_NULL_EVAL_ANY;
    }
}

/* what qo_null_fold_rejects () looks for in a term */
typedef struct qo_null_fold_info QO_NULL_FOLD_INFO;
struct qo_null_fold_info
{
  QO_NULL_TARGET *target;	/* the columns taken as NULL */
  int subqueries;		/* scalar subqueries replaced by the value of no input row */
  bool ok;			/* every leaf is a constant once they and the target columns are replaced */
};

/*
 * qo_null_empty_agg_value () - the value of an aggregate of no input row
 *   return: 0 for COUNT (0), 1 for the aggregates of NULL, -1 for one not known here
 *   node(in): a function
 */
static int
qo_null_empty_agg_value (PT_NODE * node)
{
  if (node->node_type != PT_FUNCTION || PT_IS_ANALYTIC_NODE (node))
    {
      return -1;
    }

  switch (node->info.function.function_type)
    {
    case PT_COUNT:
    case PT_COUNT_STAR:
      return 0;

    case PT_MIN:
    case PT_MAX:
    case PT_SUM:
    case PT_AVG:
    case PT_STDDEV:
    case PT_VARIANCE:
    case PT_STDDEV_POP:
    case PT_VAR_POP:
    case PT_STDDEV_SAMP:
    case PT_VAR_SAMP:
    case PT_AGG_BIT_AND:
    case PT_AGG_BIT_OR:
    case PT_AGG_BIT_XOR:
    case PT_GROUP_CONCAT:
    case PT_JSON_ARRAYAGG:
    case PT_JSON_OBJECTAGG:
    case PT_MEDIAN:
    case PT_PERCENTILE_CONT:
    case PT_PERCENTILE_DISC:
      return 1;

    default:
      return -1;
    }
}

/*
 * qo_null_fold_item_pre () - is a leaf of the select item a constant, an aggregate or a target column?
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in/out): QO_NULL_FOLD_INFO
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_null_fold_item_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_NULL_FOLD_INFO *info = (QO_NULL_FOLD_INFO *) arg;

  if (node->node_type == PT_FUNCTION && pt_is_aggregate_function (parser, node))
    {
      if (qo_null_empty_agg_value (node) < 0)
	{
	  info->ok = false;
	}
      info->subqueries++;	/* counts the aggregates here */
      *continue_walk = PT_LIST_WALK;
    }
  else if (node->node_type == PT_NAME)
    {
      info->ok = info->ok && qo_null_target_matches (parser, node, info->target);
    }
  else if (node->node_type != PT_VALUE && node->node_type != PT_EXPR && node->node_type != PT_DATA_TYPE)
    {
      /* a host variable, a subquery, a function other than an aggregate, ... */
      info->ok = false;
    }

  if (!info->ok)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * qo_null_subquery_has_empty_value () - is the value of a scalar subquery the value of no input row while the target
 *				     columns are NULL, and can it be computed?
 *   return: bool
 *   parser(in):
 *   query(in): subquery
 *   target(in): the columns taken as NULL
 *
 * Note: an aggregate with no GROUP BY makes one row of no row: COUNT is 0 and the others are NULL, and the select
 *	 item over them is computed from those (COUNT (*) > 0 and MAX (x) + 0 > 0 are FALSE then).
 */
static bool
qo_null_subquery_has_empty_value (PARSER_CONTEXT * parser, PT_NODE * query, QO_NULL_TARGET * target)
{
  QO_NULL_FOLD_INFO item_info;
  PT_NODE *item;

  if (query->node_type != PT_SELECT || query->info.query.q.select.group_by != NULL
      || query->info.query.q.select.having != NULL || query->info.query.q.select.connect_by != NULL
      || query->info.query.q.select.start_with != NULL || query->info.query.limit != NULL
      || query->info.query.orderby_for != NULL)
    {
      return false;
    }

  item = query->info.query.q.select.list;
  if (item == NULL || item->next != NULL)
    {
      return false;
    }

  item_info.target = target;
  item_info.subqueries = 0;
  item_info.ok = true;
  (void) parser_walk_tree (parser, item, qo_null_fold_item_pre, &item_info, NULL, NULL);
  if (!item_info.ok || item_info.subqueries == 0)
    {
      return false;
    }

  return qo_null_where_rejects (parser, query->info.query.q.select.where, target);
}

/*
 * qo_null_fold_check_pre () - can the term be folded with the subqueries and target columns replaced?
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in/out): QO_NULL_FOLD_INFO
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_null_fold_check_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_NULL_FOLD_INFO *info = (QO_NULL_FOLD_INFO *) arg;

  switch (node->node_type)
    {
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      if (qo_null_subquery_has_empty_value (parser, node, info->target))
	{
	  info->subqueries++;
	  *continue_walk = PT_LIST_WALK;
	}
      else
	{
	  info->ok = false;
	}
      break;

    case PT_NAME:
      info->ok = qo_null_target_matches (parser, node, info->target);
      break;

    case PT_VALUE:
    case PT_DATA_TYPE:
      break;

    case PT_EXPR:
      switch (node->info.expr.op)
	{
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
	case PT_EXISTS:
	  /* the subquery there is a set of rows, not a value */
	  info->ok = false;
	  break;

	default:
	  break;
	}
      break;

    default:
      /* a host variable, a function, a method call, ... */
      info->ok = false;
      break;
    }

  if (!info->ok)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * qo_null_fold_empty_agg_pre () - replace an aggregate by its value of no input row and a target column by NULL
 *   return: node or its replacement
 *   parser(in):
 *   node(in):
 *   arg(in): QO_NULL_TARGET
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_null_fold_empty_agg_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_NULL_TARGET *target = (QO_NULL_TARGET *) arg;
  PT_NODE *value;
  int agg_value = -1;

  if (node->node_type == PT_FUNCTION && (agg_value = qo_null_empty_agg_value (node)) >= 0)
    {
      value = (agg_value == 0) ? pt_make_integer_value (parser, 0) : parser_new_node (parser, PT_VALUE);
      *continue_walk = PT_LIST_WALK;
    }
  else if (node->node_type == PT_NAME && qo_null_target_matches (parser, node, target))
    {
      value = parser_new_node (parser, PT_VALUE);
    }
  else
    {
      return node;
    }

  if (value == NULL)
    {
      return node;
    }
  if (agg_value != 0)
    {
      value->type_enum = PT_TYPE_NULL;
    }
  value->next = node->next;
  node->next = NULL;
  parser_free_tree (parser, node);

  return value;
}

/*
 * qo_null_fold_replace_pre () - replace a scalar subquery by its select item of no input row and a target column by
 *				 NULL
 *   return: node or its replacement
 *   parser(in):
 *   node(in):
 *   arg(in): QO_NULL_TARGET
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_null_fold_replace_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_NULL_TARGET *target = (QO_NULL_TARGET *) arg;
  PT_NODE *item;

  if (node->node_type != PT_SELECT)
    {
      return qo_null_fold_empty_agg_pre (parser, node, arg, continue_walk);
    }

  item = parser_copy_tree (parser, node->info.query.q.select.list);
  if (item == NULL)
    {
      return node;
    }
  item->alias_print = NULL;
  item = parser_walk_tree (parser, item, qo_null_fold_empty_agg_pre, target, NULL, NULL);
  item->next = node->next;
  node->next = NULL;
  parser_free_tree (parser, node);
  *continue_walk = PT_LIST_WALK;

  return item;
}

/*
 * qo_null_fold_rejects () - is the term FALSE or UNKNOWN once its scalar subqueries take their value of no input row?
 *   return: bool
 *   parser(in):
 *   expr(in): the term, without the terms it links with next
 *   target(in): the columns taken as NULL
 *
 * Note: qo_null_eval () knows a subquery only as NULL or not; COUNT (*) of no row is 0 and (SELECT COUNT (*) ...) > 0
 *	 is FALSE.  A copy of the term with the subqueries whose WHERE rejects every row replaced by their value of no
 *	 row and the target columns by NULL is folded; every leaf must be a constant then, since folding takes an
 *	 operation as NULL when one operand is NULL whatever the others are.  With oracle_style_empty_string, folding
 *	 takes NULL as '' in NULL + 0 and the executor does not, so the copy is not folded.
 */
static bool
qo_null_fold_rejects (PARSER_CONTEXT * parser, PT_NODE * expr, QO_NULL_TARGET * target)
{
  QO_NULL_FOLD_INFO info;
  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };
  PT_NODE *copy, *save_next;
  bool result;

  if (expr == NULL || expr->or_next != NULL || pt_has_error (parser)
      || prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING))
    {
      return false;
    }

  info.target = target;
  info.subqueries = 0;
  info.ok = true;
  /* the callers pass a term of a WHERE list; the walk must not go on to the terms after it */
  save_next = expr->next;
  expr->next = NULL;
  (void) parser_walk_tree (parser, expr, qo_null_fold_check_pre, &info, NULL, NULL);
  expr->next = save_next;
  if (!info.ok || info.subqueries == 0)
    {
      return false;
    }

  copy = parser_copy_tree (parser, expr);
  if (copy == NULL)
    {
      return false;
    }
  copy = parser_walk_tree (parser, copy, qo_null_fold_replace_pre, target, NULL, NULL);
  if (copy == NULL || !pt_is_const_expr_node (copy))
    {
      parser_free_tree (parser, copy);
      return false;
    }

  sc_info.top_node = copy;
  copy = pt_semantic_type (parser, copy, &sc_info);
  result = (copy != NULL && copy->node_type == PT_VALUE && !pt_has_error (parser)
	    && pt_false_search_condition (parser, copy));
  parser_free_tree (parser, copy);

  if (pt_has_error (parser))
    {
      /* only wanted the value of the copy */
      parser_free_tree (parser, parser->error_msgs);
      parser->error_msgs = NULL;
    }

  return result;
}

/*
 * qo_expr_rejects_null () - can the term not be TRUE when the column, or all the columns of the spec, are NULL?
 *   return: true if the term is FALSE or UNKNOWN whatever the other columns are
 *   parser(in):
 *   expr(in): the term, without the terms it links with next
 *   spec_id(in): spec of the columns
 *   name(in): the column, or NULL for all the columns of the spec
 *
 * Note: qo_check_nullable_op () looks at the operators one at a time; this follows the three-valued logic of the term
 *	 through IS FALSE, NOT BETWEEN, an OR under IS TRUE, NULLIF and the like, and a subquery that returns no row.
 */
bool
qo_expr_rejects_null (PARSER_CONTEXT * parser, PT_NODE * expr, UINTPTR spec_id, PT_NODE * name)
{
  QO_NULL_TARGET target;

  target.spec_id = spec_id;
  target.name = name;

  if (!(qo_null_eval_list (parser, expr, &target, false) & QO_NULL_EVAL_TRUE))
    {
      return true;
    }

  return qo_null_fold_rejects (parser, expr, &target);
}


/*
 * qo_is_cast_attr () -
 *   return:
 *   expr(in):
 */
static int
qo_is_cast_attr (PT_NODE * expr)
{
  PT_NODE *arg1;

  /* check for CAST-expr */
  if (!expr || expr->node_type != PT_EXPR || expr->info.expr.op != PT_CAST || !(arg1 = expr->info.expr.arg1))
    {
      return 0;
    }

  return pt_is_attr (arg1);
}

/*
 * qo_is_reduceable_const () -
 *   return:
 *   expr(in):
 */
int
qo_is_reduceable_const (PT_NODE * expr)
{
  while (expr && expr->node_type == PT_EXPR)
    {
      if (expr->info.expr.op == PT_CAST || expr->info.expr.op == PT_TO_ENUMERATION_VALUE)
	{
	  expr = expr->info.expr.arg1;
	}
      else
	{
	  return false;		/* give up */
	}
    }

  return PT_IS_CONST_INPUT_HOSTVAR (expr);
}

/*
 * qo_compare_const_type () - the type of a constant compared with an expression
 *   return: the type a host variable's position is compiled for, else the node's type
 *   parser(in):
 *   val(in): constant side of the comparison
 */
static PT_TYPE_ENUM
qo_compare_const_type (PARSER_CONTEXT * parser, PT_NODE * val)
{
  if (val->node_type == PT_HOST_VAR && val->info.host_var.var_type == PT_HOST_IN && val->info.host_var.index >= 0)
    {
      TP_DOMAIN *domain = pt_host_var_position_domain (parser, val->info.host_var.index);
      if (domain != NULL)
	{
	  return pt_db_to_type_enum (TP_DOMAIN_TYPE (domain));
	}
    }

  return val->type_enum;
}

/*
 * qo_is_exact_compare_const () - does 'expr = val' fix expr to a single value?
 *   return: false if the comparison may be done in an approximate numeric type
 *   parser(in):
 *   expr(in): expression compared with the constant
 *   val(in): constant side of the comparison
 *
 * Note: an integer or NUMERIC expression is compared in the type of an approximate numeric constant, so it is exact
 *   only if that type keeps all the digits the expression can have (FLOAT FLT_DIG, DOUBLE and strings DBL_DIG).
 *   A host variable is judged by the type its position is compiled for (a plan is not reused for another bind
 *   type); an untyped one is not exact.
 */
bool
qo_is_exact_compare_const (PARSER_CONTEXT * parser, PT_NODE * expr, PT_NODE * val)
{
  PT_TYPE_ENUM val_type;
  int digits;

  switch (expr->type_enum)
    {
    case PT_TYPE_INTEGER:
      digits = DB_INTEGER_PRECISION;
      break;
    case PT_TYPE_BIGINT:
      digits = DB_BIGINT_PRECISION;
      break;
    case PT_TYPE_NUMERIC:
      digits = (expr->data_type != NULL) ? expr->data_type->info.data_type.precision : DB_MAX_NUMERIC_PRECISION;
      break;
    default:
      return true;
    }

  if (digits <= FLT_DIG)
    {
      return true;
    }

  val_type = qo_compare_const_type (parser, val);

  switch (val_type)
    {
    case PT_TYPE_SMALLINT:
    case PT_TYPE_INTEGER:
    case PT_TYPE_BIGINT:
    case PT_TYPE_NUMERIC:
      return true;
    case PT_TYPE_FLOAT:
      return false;
    case PT_TYPE_DOUBLE:
    case PT_TYPE_MONETARY:
    case PT_TYPE_CHAR:
    case PT_TYPE_VARCHAR:
      return digits <= DBL_DIG;
    default:
      return val->node_type != PT_HOST_VAR && digits <= DBL_DIG;
    }
}

/*
 * qo_is_compare_const_of_type () - does 'attr = val' read val in the numeric type of attr?
 *   return: true also if attr is not numeric
 *   parser(in):
 *   attr(in): attribute val stands for in the other terms
 *   val(in): constant side of the comparison
 *
 * Note: a constant of another type would change the type the other terms compare in. Exact integers compare the
 *   same in any of their types.
 */
static bool
qo_is_compare_const_of_type (PARSER_CONTEXT * parser, PT_NODE * attr, PT_NODE * val)
{
  PT_TYPE_ENUM val_type;

  if (!PT_IS_NUMERIC_TYPE (attr->type_enum) || attr->type_enum == PT_TYPE_LOGICAL)
    {
      return true;
    }

  if (val->node_type == PT_HOST_VAR && val->info.host_var.rule_cast && val->expected_domain != NULL)
    {
      val_type = pt_db_to_type_enum (TP_DOMAIN_TYPE (val->expected_domain));
    }
  else
    {
      val_type = qo_compare_const_type (parser, val);
    }

  if (val_type == attr->type_enum || val_type == PT_TYPE_NULL)
    {
      return true;
    }

  return PT_IS_DISCRETE_NUMBER_TYPE (attr->type_enum) && PT_IS_DISCRETE_NUMBER_TYPE (val_type);
}

/*
 * qo_can_cast_compare_const () - can a literal compared with attr be cast to the type of attr?
 *   return: false if val is not a literal or its value does not convert
 *   parser(in):
 *   attr(in): numeric attribute
 *   val(in): constant side of the comparison
 */
static bool
qo_can_cast_compare_const (PARSER_CONTEXT * parser, PT_NODE * attr, PT_NODE * val)
{
  DB_VALUE *dbval, coerced;
  TP_DOMAIN_STATUS status;

  if (val->node_type != PT_VALUE || (dbval = pt_value_to_db (parser, val)) == NULL || DB_IS_NULL (dbval))
    {
      return false;
    }

  db_make_null (&coerced);
  status = tp_value_coerce (dbval, &coerced, tp_domain_resolve_default (pt_type_enum_to_db (attr->type_enum)));
  pr_clear_value (&coerced);

  return status == DOMAIN_COMPATIBLE;
}

/*
 * qo_attr_equality_fixes_value () - does 'attr = val' leave attr only one value?
 *   return: false if the collation of attr finds different strings equal
 *   attr(in): attribute compared with the constant
 */
static bool
qo_attr_equality_fixes_value (PT_NODE * attr)
{
  PT_COLL_INFER coll_infer;
  LANG_COLLATION *lc;

  if (!PT_HAS_COLLATION (attr->type_enum))
    {
      return true;
    }

  if (!pt_get_collation_info (attr, &coll_infer))
    {
      return false;
    }

  lc = lang_get_collation (coll_infer.coll_id);

  return lc != NULL && lc->options.allow_index_opt;
}

/*
 * qo_can_substitute_compare_const () - can val stand for attr in the other terms, as it is or cast to attr's type?
 *   return: bool
 *   parser(in):
 *   attr(in): attribute compared with the constant
 *   val(in): constant side of the comparison
 */
static bool
qo_can_substitute_compare_const (PARSER_CONTEXT * parser, PT_NODE * attr, PT_NODE * val)
{
  if (!qo_attr_equality_fixes_value (attr))
    {
      return false;
    }

  if (qo_is_compare_const_of_type (parser, attr, val))
    {
      return true;
    }

  if (PT_IS_PARAMETERIZED_TYPE (attr->type_enum))
    {
      /* the substitution casts a literal to the domain of attr */
      return PT_IS_CONST_NOT_HOSTVAR (val);
    }

  return qo_can_cast_compare_const (parser, attr, val);
}

/*
 * qo_cast_compare_const () - a literal compared with attr, cast to the type of attr
 *   return: NULL if out of memory
 *   parser(in):
 *   attr(in): numeric attribute
 *   val(in): literal side of the comparison
 */
static PT_NODE *
qo_cast_compare_const (PARSER_CONTEXT * parser, PT_NODE * attr, PT_NODE * val)
{
  TP_DOMAIN *domain = tp_domain_resolve_default (pt_type_enum_to_db (attr->type_enum));
  PT_NODE *copy, *cast;

  copy = parser_copy_tree (parser, val);
  if (copy == NULL)
    {
      return NULL;
    }

  cast = pt_wrap_with_cast_op (parser, copy, attr->type_enum, domain->precision, domain->scale, NULL);
  if (cast == NULL)
    {
      return NULL;
    }

  /* folded alone, the value would print in fewer digits than it has and statements that differ only in the literal
   * would share the cached plan; qo_let_const_cast_terms_fold () lets a comparison of constants fold whole */
  PT_EXPR_INFO_CLEAR_FLAG (cast, PT_EXPR_INFO_CAST_SHOULD_FOLD);
  cast->flag.auto_param_cast_arg = 1;

  return cast;
}

/*
 * qo_is_foldable_compare_cast () - is node a cast qo_cast_compare_const () made that may fold?
 *   return: bool
 *   node(in):
 */
static bool
qo_is_foldable_compare_cast (PT_NODE * node)
{
  /* a MONETARY value prints in two decimals whatever its text, so a folded comparison would not tell the literals
   * apart in the cache key */
  return (node->node_type == PT_EXPR && node->info.expr.op == PT_CAST && node->flag.auto_param_cast_arg
	  && node->info.expr.arg1 != NULL && node->info.expr.arg1->node_type == PT_VALUE
	  && node->type_enum != PT_TYPE_MONETARY);
}

typedef struct qo_const_cast_info QO_CONST_CAST_INFO;
struct qo_const_cast_info
{
  bool has_cast;
  bool not_const;
};

/*
 * qo_check_const_cast_pre () - whether a predicate reads constants alone and holds a cast of a substituted literal
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in/out): QO_CONST_CAST_INFO
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_check_const_cast_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_CONST_CAST_INFO *info = (QO_CONST_CAST_INFO *) arg;

  switch (node->node_type)
    {
    case PT_VALUE:
      break;
    case PT_DATA_TYPE:
      *continue_walk = PT_LIST_WALK;
      break;
    case PT_EXPR:
      if (PT_IS_NUMBERING_AFTER_EXECUTION (node->info.expr.op) || PT_REQUIRES_HIERARCHICAL_QUERY (node->info.expr.op)
	  || PT_IS_EXPR_NODE_WITH_NON_PUSHABLE (node))
	{
	  info->not_const = true;
	}
      else if (qo_is_foldable_compare_cast (node))
	{
	  info->has_cast = true;
	}
      break;
    case PT_FUNCTION:
      if (node->info.function.function_type != F_SET && node->info.function.function_type != F_MULTISET
	  && node->info.function.function_type != F_SEQUENCE)
	{
	  info->not_const = true;
	}
      break;
    default:
      info->not_const = true;
      break;
    }

  if (info->not_const)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * qo_let_cast_fold () - let node fold if it is a cast of a substituted literal
 *   return: void
 *   node(in/out): operand of a comparison, or NULL
 */
static void
qo_let_cast_fold (PT_NODE * node)
{
  if (node != NULL && qo_is_foldable_compare_cast (node))
    {
      PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_CAST_SHOULD_FOLD);
    }
}

/*
 * qo_let_operand_casts_fold () - let the casts of substituted literals fold that an operand of a comparison compares
 *   return: void
 *   operand(in/out): operand of a comparison, or NULL
 */
static void
qo_let_operand_casts_fold (PT_NODE * operand)
{
  PT_NODE *node;

  if (operand == NULL)
    {
      return;
    }

  if (operand->node_type == PT_EXPR && pt_is_between_range_op (operand->info.expr.op))
    {
      for (node = operand; node != NULL; node = node->or_next)
	{
	  qo_let_cast_fold (node->info.expr.arg1);
	  qo_let_cast_fold (node->info.expr.arg2);
	}
    }
  else if (operand->node_type == PT_FUNCTION
	   && (operand->info.function.function_type == F_SET || operand->info.function.function_type == F_MULTISET
	       || operand->info.function.function_type == F_SEQUENCE))
    {
      for (node = operand->info.function.arg_list; node != NULL; node = node->next)
	{
	  qo_let_cast_fold (node);
	}
    }
  else
    {
      qo_let_cast_fold (operand);
    }
}

/*
 * qo_let_const_cast_pred_fold () - let a comparison of constants alone fold the substituted casts it compares
 *   return: void
 *   parser(in):
 *   pred(in/out): a term or a disjunct of a CNF list, or an operand of a factor pt_cnf_where () kept whole
 */
static void
qo_let_const_cast_pred_fold (PARSER_CONTEXT * parser, PT_NODE * pred)
{
  QO_CONST_CAST_INFO info = { false, false };
  PT_NODE *next, *or_next;

  if (pred->node_type != PT_EXPR)
    {
      return;
    }

  if (pred->info.expr.op == PT_AND || pred->info.expr.op == PT_OR)
    {
      qo_let_const_cast_pred_fold (parser, pred->info.expr.arg1);
      qo_let_const_cast_pred_fold (parser, pred->info.expr.arg2);
      return;
    }

  next = pred->next;
  or_next = pred->or_next;
  pred->next = NULL;
  pred->or_next = NULL;

  (void) parser_walk_tree (parser, pred, qo_check_const_cast_pre, &info, NULL, NULL);
  /* a cast under arithmetic or a function would compute in the type of the column at compile time and could overflow
   * where no row is read */
  if (info.has_cast && !info.not_const && (pt_is_comp_op (pred->info.expr.op) || pred->info.expr.op == PT_NOT_BETWEEN))
    {
      qo_let_operand_casts_fold (pred->info.expr.arg1);
      qo_let_operand_casts_fold (pred->info.expr.arg2);
    }

  pred->next = next;
  pred->or_next = or_next;
}

/*
 * qo_let_const_cast_terms_fold () - let the conditions the equality substitution left with constants alone fold
 *   return: void
 *   parser(in):
 *   terms(in/out): CNF list
 *
 * Note: such a condition does not take a host variable for its literals, so its casts fold as the constant folding
 *	 after the rewrite folds the condition: the folded value prints the text of the cast with its literal.
 */
static void
qo_let_const_cast_terms_fold (PARSER_CONTEXT * parser, PT_NODE * terms)
{
  PT_NODE *cnf, *dnf;

  for (cnf = terms; cnf != NULL; cnf = cnf->next)
    {
      for (dnf = cnf; dnf != NULL; dnf = dnf->or_next)
	{
	  qo_let_const_cast_pred_fold (parser, dnf);
	}
    }
}

/*
 * qo_is_same_type_attr () - is other an attribute of the very type of attr?
 *   return: bool
 *   attr(in): attribute
 *   other(in):
 */
static bool
qo_is_same_type_attr (PT_NODE * attr, PT_NODE * other)
{
  if (other->node_type != PT_NAME || !pt_is_attr (other) || other->type_enum != attr->type_enum)
    {
      return false;
    }

  if (attr->type_enum != PT_TYPE_NUMERIC)
    {
      return true;
    }

  return (attr->data_type != NULL && other->data_type != NULL
	  && attr->data_type->info.data_type.precision == other->data_type->info.data_type.precision
	  && attr->data_type->info.data_type.dec_precision == other->data_type->info.data_type.dec_precision);
}

/*
 * qo_is_same_type_equality () - is term an equality of attr with another attribute of its type?
 *   return: bool
 *   parser(in):
 *   term(in): a term of a CNF list
 *   attr(in): attribute
 *   loc_check(in): attr stands only at its location, as in pt_lambda_with_arg ()
 */
static bool
qo_is_same_type_equality (PARSER_CONTEXT * parser, PT_NODE * term, PT_NODE * attr, bool loc_check)
{
  PT_NODE *arg1, *arg2, *name, *other;

  if (term->node_type != PT_EXPR || term->or_next != NULL || term->info.expr.op != PT_EQ)
    {
      return false;
    }

  arg1 = term->info.expr.arg1;
  arg2 = term->info.expr.arg2;

  if (pt_name_equal (parser, arg1, attr))
    {
      name = arg1;
      other = arg2;
    }
  else if (pt_name_equal (parser, arg2, attr))
    {
      name = arg2;
      other = arg1;
    }
  else
    {
      return false;
    }

  if (loc_check && (name->info.name.location == 0 || name->info.name.location != attr->info.name.location))
    {
      return false;
    }

  return qo_is_same_type_attr (attr, other) && !pt_name_equal (parser, other, attr);
}

/*
 * qo_reduce_same_type_equalities () - put val as it is in place of attr in its equalities with attributes of its type
 *   return: void
 *   parser(in):
 *   terms(in/out): CNF list
 *   attr(in): attribute equal to val
 *   val(in): constant
 *   loc_check(in): replace attr only at its location
 *
 * Note: y = x with y of the type of x compares y = val as x = val does, whatever the type of val.
 */
static void
qo_reduce_same_type_equalities (PARSER_CONTEXT * parser, PT_NODE * terms, PT_NODE * attr, PT_NODE * val, bool loc_check)
{
  PT_NODE *term, *next;

  for (term = terms; term != NULL; term = term->next)
    {
      if (!qo_is_same_type_equality (parser, term, attr, loc_check))
	{
	  continue;
	}

      next = term->next;
      term->next = NULL;
      (void) pt_lambda_with_arg (parser, term, attr, val, loc_check, 1, false);
      term->next = next;
    }
}

/*
 * qo_bind_copy_user_position () - CBRD-27583: the user position a bind's copies read: a user host variable's own,
 *   or that of a bind copy a translation already positioned (a later translation, or a copy copied again); -1 for an
 *   auto-parameterized literal or another derived position, whose copies share its value as a literal's do
 */
static int
qo_bind_copy_user_position (PARSER_CONTEXT * parser, PT_NODE * hv)
{
  const int index = hv->info.host_var.index;
  if (hv->info.host_var.var_type != PT_HOST_IN || index < 0)
    {
      return -1;
    }
  if (index < parser->host_var_count)
    {
      return index;
    }
  return pt_is_padded_host_var (parser, index) ? parser->host_var_derived_from[index] : -1;
}

/*
 * qo_bind_copy_domain () - CBRD-27583: the domain the copies of a bind equal to CHAR column column read, the
 *   column's (length, codeset, collation), as the reduction of a literal casts it, so a copy compares as c4 = vc does
 *   (c4 = vc and c4 = ? with 12 rejects vc = '12'). NULL when they cannot read it:
 *   a value with no text (pt_cast_bind_copy_value refuses it: the terms stay unreduced), or a later translation that
 *   finds no such position of the first one
 */
static TP_DOMAIN *
qo_bind_copy_domain (PARSER_CONTEXT * parser, PT_NODE * column, PT_NODE * hv)
{
  const int user = qo_bind_copy_user_position (parser, hv);
  if (user < 0)
    {
      return NULL;
    }
  /* as the reduction of a literal takes arg1's domain below */
  TP_DOMAIN *domain = pt_node_to_db_domain (parser, column, NULL);
  domain = domain != NULL ? tp_domain_cache (domain) : NULL;
  if (domain == NULL || TP_DOMAIN_TYPE (domain) != DB_TYPE_CHAR)
    {
      return NULL;
    }
  /* without a value (a PREPARE without values, a NULL) the copies share the bind: a later value with no text
   * fails at its bind (pt_set_derived_host_variable) */
  const DB_VALUE *value = parser->host_variables != NULL ? &parser->host_variables[user] : NULL;
  if (value != NULL && !DB_IS_NULL (value))
    {
      DB_VALUE cast;
      db_make_null (&cast);
      const bool casts = pt_cast_bind_copy_value (value, &cast, domain);
      pr_clear_value (&cast);
      if (!casts)
	{
	  return NULL;
	}
    }
  if (parser->host_var_derived_from != NULL && !parser->flag.host_var_derive_later
      && !pt_padded_host_var_position_exists (parser, user, domain))
    {
      return NULL;
    }
  return domain;
}

/*
 * qo_find_column_pre () - whether a tree reads a column
 */
static PT_NODE *
qo_find_column_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *found = (bool *) arg;

  if (node->node_type == PT_NAME && node->info.name.meta_class != PT_PARAMETER)
    {
      *found = true;
      *continue_walk = PT_STOP_WALK;
    }
  else if (PT_IS_QUERY (node))
    {
      *continue_walk = PT_LIST_WALK;
    }
  return node;
}

/*
 * qo_unmark_constant_function_index () - clear the function index mark of an expression the equality substitution
 *					   left without a column
 *
 * Note: nvl (x.b, -1) under an index on nvl (b, -1) is marked as the index expression (PT_EXPR_INFO_FUNCTION_INDEX),
 *	 and the planner looks up the node of its column by the mark (qo_index_cardinality ()).  Once x.b = ?:1 puts
 *	 the host variable in place of x.b, nvl (?:1, -1) reads no column, and the lookup gave up the plan: the
 *	 statement then ran with the predicate the optimizer had begun to take apart.
 */
static PT_NODE *
qo_unmark_constant_function_index (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *save_next;
  bool found = false;

  if (PT_IS_QUERY (node))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  if (node->node_type == PT_EXPR && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_FUNCTION_INDEX))
    {
      save_next = node->next;
      node->next = NULL;
      (void) parser_walk_tree (parser, node, qo_find_column_pre, &found, NULL, NULL);
      node->next = save_next;
      if (!found)
	{
	  PT_EXPR_INFO_CLEAR_FLAG (node, PT_EXPR_INFO_FUNCTION_INDEX);
	}
    }
  return node;
}

/* the column an equality substitution is about to replace, see qo_unmark_substituted_function_index () */
typedef struct qo_substituted_column QO_SUBSTITUTED_COLUMN;
struct qo_substituted_column
{
  PT_NODE *name;		/* the column */
  bool loc_check;		/* the substitution replaces only at the location of the column */
  bool found;
};

/*
 * qo_find_substituted_column_pre () - whether a tree reads the column the substitution replaces
 *
 * Note: the conditions are those of pt_lambda_node ().
 */
static PT_NODE *
qo_find_substituted_column_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_SUBSTITUTED_COLUMN *column = (QO_SUBSTITUTED_COLUMN *) arg;

  if (PT_IS_QUERY (node))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  if (node->node_type != PT_NAME || PT_NAME_INFO_IS_FLAGED (node, PT_NAME_INFO_DOT_SPEC))
    {
      return node;
    }
  if (column->loc_check
      && (node->info.name.location == 0 || node->info.name.location != column->name->info.name.location))
    {
      return node;
    }
  if (pt_name_equal (parser, node, column->name))
    {
      column->found = true;
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * qo_unmark_substituted_function_index () - clear the function index mark of an expression the equality substitution
 *					      is about to put a constant into
 *   arg(in): the column the substitution replaces (QO_SUBSTITUTED_COLUMN)
 *
 * Note: the mark says the expression is the one an index is built on.  With a constant in place of one of its
 *	 columns it is not that expression any more, whether or not another column is left in it: an index on
 *	 concat (a, b) does not hold concat ('x', b).  To be called before the substitution, while the column is
 *	 still there to be found.
 */
static PT_NODE *
qo_unmark_substituted_function_index (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_SUBSTITUTED_COLUMN *column = (QO_SUBSTITUTED_COLUMN *) arg;
  PT_NODE *save_next;

  if (PT_IS_QUERY (node))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  if (node->node_type == PT_EXPR && PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_FUNCTION_INDEX))
    {
      column->found = false;
      save_next = node->next;
      node->next = NULL;
      (void) parser_walk_tree (parser, node, qo_find_substituted_column_pre, column, NULL, NULL);
      node->next = save_next;
      if (column->found)
	{
	  PT_EXPR_INFO_CLEAR_FLAG (node, PT_EXPR_INFO_FUNCTION_INDEX);
	}
    }
  return node;
}

/*
 * qo_kept_as_join_term () - is a copy of 'other = col' saved as a join term in its first form?
 *   return: bool
 *   parser(in):
 *   other(in): the operand compared with col, an attribute or a function index expression
 *   col(in): the column the equality is reduced on
 *
 * Note: qo_reduce_equality_terms () saves a term on the reduced column as a join term when the other operand
 *	 reads one spec other than the column's, and neither a subquery nor the column itself (CASE 1 and CASE 3
 *	 there). This counts the operand the same way.
 */
static bool
qo_kept_as_join_term (PARSER_CONTEXT * parser, PT_NODE * other, PT_NODE * col)
{
  PT_NAME_SPEC_INFO info;
  bool kept;

  info.c_name = pt_get_end_path_node (col);
  info.c_name_num = 0;
  info.query_serial_num = 0;
  info.s_point_list = NULL;
  (void) parser_walk_tree (parser, other, qo_collect_name_spec, &info, qo_collect_name_spec_post, &info);

  kept = (info.query_serial_num == 0 && info.c_name_num == 0 && pt_length_of_list (info.s_point_list) == 1);

  if (info.s_point_list)
    {
      parser_free_tree (parser, info.s_point_list);
    }

  return kept;
}

/*
 * qo_null_padded_at () - can a column of the spec be NULL padded where the term is evaluated?
 *   return: bool
 *   spec(in): a spec of the FROM list
 *   location(in): the location of the term; 0 for WHERE, n for the ON condition of the n-th spec
 *
 * Note: the spec is the null-supplying side of an outer join when it is the inner of a LEFT OUTER, or when a spec
 *	 after it in the same join tree opens a RIGHT OUTER; the first such join pads it. A comma ends the join tree
 *	 (mq_is_outer_join_spec () stops there too). The ON condition of that join, and of the joins before it, still
 *	 reads its real rows; the WHERE clause and the ON conditions after it may read the NULL row.
 */
static bool
qo_null_padded_at (PT_NODE * spec, short location)
{
  PT_NODE *next_spec;
  short pad_location = -1;

  if (spec->info.spec.join_type == PT_JOIN_LEFT_OUTER || spec->info.spec.join_type == PT_JOIN_FULL_OUTER)
    {
      pad_location = spec->info.spec.location;
    }
  else
    {
      for (next_spec = spec->next; next_spec != NULL; next_spec = next_spec->next)
	{
	  if (next_spec->info.spec.join_type == PT_JOIN_NONE)
	    {
	      break;
	    }
	  if (next_spec->info.spec.join_type == PT_JOIN_RIGHT_OUTER
	      || next_spec->info.spec.join_type == PT_JOIN_FULL_OUTER)
	    {
	      pad_location = next_spec->info.spec.location;
	      break;
	    }
	}
    }

  if (pad_location < 0)
    {
      return false;
    }

  return (location == 0 || location > pad_location);
}

typedef struct qo_attr_under_expr_info QO_ATTR_UNDER_EXPR_INFO;
struct qo_attr_under_expr_info
{
  PT_NODE *attr;
  bool found;
};

/*
 * qo_find_attr_under_expr () - parser_walk_tree () pre function: is the attribute an operand of an expression
 *				     that computes a value (not a comparison or a logical connective)? A path
 *				     attribute (PT_DOT_) matches an operand of the same path (pt_check_path_eq ())
 */
static PT_NODE *
qo_find_attr_under_expr (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_ATTR_UNDER_EXPR_INFO *info = (QO_ATTR_UNDER_EXPR_INFO *) arg;
  PT_NODE *opd[3];
  int k;

  if (info->found)
    {
      *continue_walk = PT_STOP_WALK;
      return node;
    }
  if (node->node_type != PT_EXPR || pt_is_comp_op (node->info.expr.op) || node->info.expr.op == PT_AND
      || node->info.expr.op == PT_OR || node->info.expr.op == PT_NOT)
    {
      return node;
    }
  opd[0] = node->info.expr.arg1;
  opd[1] = node->info.expr.arg2;
  opd[2] = node->info.expr.arg3;
  for (k = 0; k < 3; k++)
    {
      if (opd[k] == NULL || opd[k]->node_type != info->attr->node_type)
	{
	  continue;
	}
      if (opd[k]->node_type == PT_NAME ? pt_name_equal (parser, opd[k], info->attr)
	  : pt_check_path_eq (parser, opd[k], info->attr) == 0)
	{
	  info->found = true;
	  *continue_walk = PT_STOP_WALK;
	  break;
	}
    }
  return node;
}

/*
 * qo_keeps_bind_type () - CBRD-28825: can 'attr = ?' put the host variable in place of attr in the other terms?
 *   return: false for a host variable bound with another type than attr when an expression of the WHERE clause
 *	     computes with attr
 *   parser(in):
 *   attr(in): the reduced attribute
 *   val(in): the reduceable constant
 *   where(in): the terms of the WHERE clause
 *
 * Note: the copy of the host variable reads the bind's own value and type (its position's domain), while an
 *   expression around attr keeps the domain attr gave it (a unary minus of NUMERIC(12,6)): the scan predicate then
 *   computes with a value of another type than it was compiled for. A CHAR attr is not at risk: its copies read
 *   the column's CHAR(n) from a position of their own (qo_bind_copy_domain ()). Where attr is compared as it is
 *   (n = ? and n alone in the other terms), the copy is compared by its own type and the reduction stays. Keeping
 *   the term unreduced gives up the derived sargs only; the equality still filters attr. attr is a column (PT_NAME)
 *   or a path to one (PT_DOT_, o.r.n), which the reduction substitutes in the same way.
 */
static bool
qo_keeps_bind_type (PARSER_CONTEXT * parser, PT_NODE * attr, PT_NODE * val, PT_NODE * where)
{
  QO_ATTR_UNDER_EXPR_INFO info;
  TP_DOMAIN *domain;
  DB_TYPE bind_type;

  if (val->node_type != PT_HOST_VAR || (attr->node_type != PT_NAME && attr->node_type != PT_DOT_)
      || attr->type_enum == PT_TYPE_CHAR)
    {
      return true;
    }
  domain = (val->info.host_var.var_type == PT_HOST_IN && val->info.host_var.index >= 0)
    ? pt_host_var_position_domain (parser, val->info.host_var.index) : NULL;
  bind_type = (domain != NULL) ? TP_DOMAIN_TYPE (domain) : pt_type_enum_to_db (val->type_enum);
  if (bind_type == pt_type_enum_to_db (attr->type_enum))
    {
      return true;
    }

  info.attr = attr;
  info.found = false;
  (void) parser_walk_tree (parser, where, qo_find_attr_under_expr, &info, NULL, NULL);
  return !info.found;
}

/*
 * qo_keeps_attr_type () - CBRD-28822: can 'attr = const' put const in place of attr in the other terms?
 *   return: false for a constant expression of another type than a parameterized attr that an expression of the
 *	     WHERE clause computes with
 *   parser(in):
 *   attr(in): the reduced attribute
 *   val(in): the reduceable constant
 *   where(in): the terms of the WHERE clause
 *
 * Note: a literal is converted to attr's domain before it is put in (tp_value_cast_force () below), but a CAST
 *   expression goes in as it is. An expression around attr keeps the precision and scale attr gave it (a unary
 *   minus of NUMERIC(12,6)) while it now yields the constant's type, so the scan predicate compares a value of
 *   another type than it was compiled for. A CAST to attr's type is no fix: the equality only compares the two, and
 *   a constant attr's domain cannot hold would turn the rows the equality rejects into an overflow error.
 *   Only such an expression is at risk: where attr is compared as it is (n = CAST (? AS DOUBLE) and n alone in the
 *   other terms), the substitution compares the constant itself and the reduction stays, with what it gives the
 *   later rewrites (the constant attr lets an ORDER BY on it go, qo_reduce_order_by ()). Keeping the term unreduced
 *   gives up the derived sargs only; the equality still filters attr.
 */
static bool
qo_keeps_attr_type (PARSER_CONTEXT * parser, PT_NODE * attr, PT_NODE * val, PT_NODE * where)
{
  QO_ATTR_UNDER_EXPR_INFO info;

  if (!PT_IS_PARAMETERIZED_TYPE (attr->type_enum))
    {
      return true;
    }
  if (val->node_type != PT_EXPR)
    {
      /* a literal is converted below; a host variable is typed by its position */
      return true;
    }
  if (val->type_enum == attr->type_enum || attr->node_type != PT_NAME)
    {
      return val->type_enum == attr->type_enum;
    }

  info.attr = attr;
  info.found = false;
  (void) parser_walk_tree (parser, where, qo_find_attr_under_expr, &info, NULL, NULL);
  return !info.found;
}

/*
 * qo_const_fits_column () - can the reduction cast constant val to the domain of column
 *   return: false if the cast fails, as for a NUMERIC constant beyond the precision of the column.
 *           true if the cast succeeds or the reduction does not cast
 *   parser(in):
 *   column(in): the reduced column
 *   val(in): constant the column is equal to
 *
 * Note: A term whose constant does not fit is left as it is, and the comparison finds no equal value.
 *       The conditions are the same as those of the cast at the end of qo_reduce_equality_terms ().
 */
static bool
qo_const_fits_column (PARSER_CONTEXT * parser, PT_NODE * column, PT_NODE * val)
{
  TP_DOMAIN *dom;
  DB_VALUE *dbval, dbval_res;
  TP_DOMAIN_STATUS status;

  if (!PT_IS_PARAMETERIZED_TYPE (column->type_enum) || !PT_IS_CONST_NOT_HOSTVAR (val))
    {
      return true;
    }

  dom = pt_node_to_db_domain (parser, column, NULL);
  dom = tp_domain_cache (dom);
  if (dom->precision > DB_MAX_LITERAL_PRECISION)
    {
      return true;
    }

  dbval = pt_value_to_db (parser, val);
  if (dbval == NULL)
    {
      return true;
    }

  db_make_null (&dbval_res);
  status = tp_value_cast_force (dbval, &dbval_res, dom, false);
  pr_clear_value (&dbval_res);

  return status == DOMAIN_COMPATIBLE;
}

/*
 * qo_reduce_equality_terms () -
 *   return:
 *   parser(in):
 *   node(in):
 *   wherep(in):
 *
 *  Obs: modified to support PRIOR operator as follows:
 *    -> PRIOR field = exp1 AND PRIOR field = exp2 =>
 *	 PRIOR field = exp1 AND exp1 = exp2
 *    -> PRIOR ? -> replace with ?
 */
void
qo_reduce_equality_terms (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE ** wherep)
{
  PT_NODE *from;
  PT_NODE **orgp;
  PT_NODE *accumulator, *expr, *arg1, *arg2, *temp, *next;
  PT_NODE *join_term, *join_term_list, *s_name1, *s_name2;
  PT_NAME_SPEC_INFO info1, info2;
  int spec1_cnt, spec2_cnt;
  bool found_equality_term, found_join_term;
  PT_NODE *spec, *derived_table, *attr, *col;
  int i, num_check, idx;
  PT_NODE *save_where_next;
  bool copy_arg2;
  PT_NODE *dt1, *dt2;
  bool cut_off;
  PT_NODE *expr_prev = NULL;
  PT_NODE *opd1, *opd2;
  DB_VALUE *dbv1, *dbv2;
  TP_DOMAIN *pad_domain;
  PT_NODE *cast_attr;
  PT_NODE *cast_arg2;
  int pad_user;
  bool eq_only, is_prior, loc_check;

  /* init */
  orgp = wherep;
  accumulator = NULL;
  join_term_list = NULL;

  while ((expr = *wherep))
    {
      /* anti inner: reducing a term located in an ANTI ON condition can substitute the inner attr with a
       * constant, turning the ON predicate into an outer-only sarg that drops the non-matching rows the
       * anti-join must emit; leave ANTI ON terms as join predicates (SEMI is unaffected: first-match).
       * the term is flagged at ON binding time in pt_bind_names() (PT_SPEC, PT_JOIN_ANTI). */
      if (expr->node_type == PT_EXPR && PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_ANTI_JOIN_ON))
	{
	  wherep = &(*wherep)->next;
	  continue;
	}

      col = NULL;		/* init - reserve for constant column of derived-table */
      pad_domain = NULL;	/* CBRD-27583: the CHAR(n) a bind's copies read, for an equality with a CHAR column */
      pad_user = -1;

      /* check for 1st phase; keep out OR conjunct; 1st init */
      found_equality_term = (expr->or_next == NULL) ? true : false;

      if (found_equality_term != true)
	{
	  wherep = &(*wherep)->next;
	  continue;		/* give up */
	}

      /* check for 2nd phase; '=', 'range ( =)' keep out function index expr = const */
      found_equality_term = false;	/* 2nd init */

      if (expr->info.expr.op == PT_EQ && expr->info.expr.arg1 && expr->info.expr.arg2
	  && !(pt_is_function_index_expression (expr->info.expr.arg1) && qo_is_reduceable_const (expr->info.expr.arg2))
	  && !(pt_is_function_index_expression (expr->info.expr.arg2) && qo_is_reduceable_const (expr->info.expr.arg1)))
	{			/* 'opd = opd' */
	  found_equality_term = true;	/* pass 2nd phase */
	  num_check = 2;
	}
      else if (expr->info.expr.op == PT_RANGE)
	{			/* 'opd range (opd =)' */
	  PT_NODE *between_and;

	  between_and = expr->info.expr.arg2;
	  if (between_and->or_next == NULL	/* has only one range */
	      && between_and->info.expr.op == PT_BETWEEN_EQ_NA)
	    {
	      found_equality_term = true;	/* pass 2nd phase */
	      num_check = 1;
	    }
	}

      if (found_equality_term != true)
	{
	  wherep = &(*wherep)->next;
	  continue;		/* give up */
	}

      /* check for 3rd phase; 'attr = const', 'attr range (const =)' */
      found_equality_term = false;	/* 3rd init */

      for (i = 0; i < num_check; i++)
	{
	  arg1 = (i == 0) ? expr->info.expr.arg1 : expr->info.expr.arg2;
	  arg2 = (i == 0) ? expr->info.expr.arg2 : expr->info.expr.arg1;
	  cast_attr = NULL;
	  eq_only = false;
	  is_prior = false;

	  if (expr->info.expr.op == PT_RANGE)
	    {
	      arg2 = arg2->info.expr.arg1;
	    }

	  /* if arg1 is expression with PRIOR, move arg1 to the arg1 of PRIOR */

	  if (arg1->node_type == PT_EXPR && arg1->info.expr.op == PT_PRIOR && pt_is_attr (arg1->info.expr.arg1))
	    {
	      arg1 = arg1->info.expr.arg1;
	      is_prior = true;
	    }

	  if (pt_is_attr (arg1) || pt_is_function_index_expression (arg1))
	    {
	      if (arg2->node_type == PT_HOST_VAR && arg1->type_enum == PT_TYPE_CHAR
		  && qo_bind_copy_user_position (parser, arg2) >= 0)
		{
		  /* CBRD-27583: the client sends a VARCHAR bind of a CHAR column unpadded, so a plain copy
		   * would not compare as c4 = ? does (c4 = vc and c4 = ? must not become vc = ?), and a cast of the
		   * copy would preset the position's domain for every use (PT_CAST type checking). The copies read
		   * the column's CHAR(n), padded, from a derived position of their own; without a string value to
		   * pad, or in a later translation the first one gave no such position, the terms stay as they are.
		   * An auto-parameterized literal has its value: its copies share it */
		  pad_domain = qo_bind_copy_domain (parser, arg1, arg2);
		  if (pad_domain == NULL)
		    {
		      continue;
		    }
		  pad_user = qo_bind_copy_user_position (parser, arg2);
		}
	      if (qo_is_reduceable_const (arg2))
		{
		  if (!qo_is_exact_compare_const (parser, arg1, arg2) || !qo_keeps_attr_type (parser, arg1, arg2, *orgp)
		      || !qo_keeps_bind_type (parser, arg1, arg2, *orgp) || !qo_const_fits_column (parser, arg1, arg2))
		    {
		      continue;
		    }
		  if (!qo_can_substitute_compare_const (parser, arg1, arg2))
		    {
		      if (arg1->node_type != PT_NAME || is_prior)
			{
			  continue;
			}
		      eq_only = true;
		    }
		  found_equality_term = true;
		  break;	/* immediately break */
		}
	      else if (pt_is_attr (arg2))
		{
		  ;		/* nop */
		}
	      else if (qo_is_cast_attr (arg2))
		{
		  cast_attr = arg2;
		  arg2 = arg2->info.expr.arg1;
		}
	      else
		{
		  continue;	/* not found. step to next */
		}

	      if (node->node_type == PT_SELECT)
		{
		  from = node->info.query.q.select.from;
		}
	      else if (node->node_type == PT_DELETE)
		{
		  from = node->info.delete_.spec;
		}
	      else if (node->node_type == PT_UPDATE)
		{
		  from = node->info.update.spec;
		}
	      else
		{
		  from = NULL;	/* not found. step to next */
		}

	      for (spec = from; spec; spec = spec->next)
		{
		  if (spec->info.spec.id == arg2->info.name.spec_id)
		    break;	/* found match */
		}

	      /* if arg2 is derived alias col, get its corresponding constant column from derived-table. the term is
	       * dropped for its copy with the constant in place of the column. where an outer join may give the column
	       * a NULL, only a term on another spec keeps its NULL test: the copy is saved as a join term in its first
	       * form below (t1.c2 = y.c2 and lower (t1.c2) = y.c2 stay, next to t1.c2 = 5 and lower (t1.c2) = 5). a
	       * term on the derived table alone loses it (y.c = y.c would become 5 = 5, true for the NULL row it must
	       * filter out) */
	      if (spec && spec->info.spec.derived_table_type == PT_IS_SUBQUERY
		  && (derived_table = spec->info.spec.derived_table) && derived_table->node_type == PT_SELECT
		  && !derived_table->info.query.q.select.single_table_opt
		  && !(qo_null_padded_at (spec, expr->info.expr.location)
		       && !(expr->info.expr.op == PT_EQ && qo_kept_as_join_term (parser, arg1, arg2))))
		{
		  /* traverse as_attr_list */
		  for (attr = spec->info.spec.as_attr_list, idx = 0; attr; attr = attr->next, idx++)
		    {
		      if (pt_name_equal (parser, attr, arg2))
			break;	/* found match */
		    }		/* for (attr = ...) */

		  /* get corresponding column */
		  col = pt_get_select_list (parser, derived_table);
		  for (; col && idx; col = col->next, idx--)
		    {
		      ;		/* step to next */
		    }
		  /* replace a constant value for a substitutable node which is set to PT_NAME_INFO_CONSTANT */
		  if (col->node_type == PT_NAME || col->node_type == PT_DOT_)
		    {
		      col = pt_get_end_path_node (col);
		      if (PT_NAME_INFO_IS_FLAGED (col, PT_NAME_INFO_CONSTANT))
			{
			  col = col->info.name.constant_value;
			}
		    }
		  /* do not reduce PT_NAME that belongs to PT_NODE_LIST to PT_VALUE. nor a column the substitution
		   * below leaves in a cast to another collation (pt_lambda_check_reduce_eq): the added copy of the
		   * term would stay as it is and be found again at every restart, adding a copy forever. for the same
		   * reason a copy added here (PT_EXPR_INFO_DO_NOT_AUTOPARAM) is never copied again: the substitution
		   * turns it into attr = const, so one that still gets here was left as it is */
		  if (attr && col && !PT_IS_VALUE_QUERY (col) && qo_is_reduceable_const (col)
		      && !PT_EXPR_INFO_IS_FLAGED (expr, PT_EXPR_INFO_DO_NOT_AUTOPARAM)
		      && !pt_reduce_eq_keeps_cast (parser, arg2->type_enum, arg2, cast_attr))
		    {
		      eq_only = !qo_can_substitute_compare_const (parser, arg2, col);
		      if (eq_only && !qo_is_same_type_equality (parser, expr, arg2, false))
			{
			  continue;
			}

		      /* add additional equailty-term; is reduced */
		      PT_NODE *expr_copy = parser_copy_tree (parser, expr);
		      PT_EXPR_INFO_SET_FLAG (expr_copy, PT_EXPR_INFO_DO_NOT_AUTOPARAM);
		      *wherep = parser_append_node (expr_copy, *wherep);

		      /* select-list's PT_NODE can have next PT_NODEs. so copy select_list to col node */
		      col = parser_copy_tree (parser, col);

		      /* reset arg1, arg2 */
		      arg1 = arg2;
		      arg2 = col;

		      found_equality_term = true;
		      break;	/* immediately break */
		    }
		}		/* if arg2 is derived alias-column */
	    }			/* if (pt_is_attr(arg1)) */
	}			/* for (i = 0; ...) */

      if (found_equality_term != true)
	{
	  wherep = &(*wherep)->next;
	  continue;		/* give up */
	}

      /*
       * now, finally pass all check
       */

      save_where_next = (*wherep)->next;

      if (pt_is_attr (arg2))
	{
	  temp = arg1;
	  arg1 = arg2;
	  arg2 = temp;
	}

      /* at here, arg1 is reduced attr */

      cast_arg2 = NULL;
      if (!eq_only && !PT_IS_PARAMETERIZED_TYPE (arg1->type_enum) && !qo_is_compare_const_of_type (parser, arg1, arg2))
	{
	  cast_arg2 = qo_cast_compare_const (parser, arg1, arg2);
	  if (cast_arg2 == NULL)
	    {
	      /* leave the term as it is; a derived table's term as the copy added above */
	      if (col != NULL)
		{
		  *wherep = expr->next;
		}
	      else
		{
		  wherep = &(*wherep)->next;
		}
	      continue;
	    }
	}

      *wherep = expr->next;
      if (col)
	{
	  ;			/* corresponding constant column of derived-table */
	}
      else
	{
	  expr->next = accumulator;
	  accumulator = expr;
	}

      /* Restart where at beginning of WHERE clause because we may find new terms after substitution, and must
       * substitute entire where clause because incoming order is arbitrary. */
      wherep = orgp;

      temp = pt_get_end_path_node (arg1);
      loc_check = (temp->info.name.location > 0);

      info1.c_name = temp;
      info2.c_name = temp;

      /* save reduced join terms */
      for (temp = *wherep; temp; temp = temp->next)
	{
	  if (temp == expr)
	    {
	      /* this is the working equality_term, skip and go ahead */
	      continue;
	    }

	  if (temp->node_type != PT_EXPR || !pt_is_symmetric_op (temp->info.expr.op))
	    {
	      /* skip and go ahead */
	      continue;
	    }

	  if (temp->info.expr.op == PT_AND || temp->info.expr.op == PT_OR)
	    {
	      /* a factor pt_cnf_where () kept whole is no join term: its operands are predicates, not the
	       * expressions the cases below compare, and the copy would evaluate the whole factor twice */
	      continue;
	    }

	  if (eq_only && !qo_is_same_type_equality (parser, temp, arg1, loc_check))
	    {
	      /* the substitution leaves it as it is: no copy as a join term */
	      continue;
	    }

	  next = temp->next;	/* save and cut-off link */
	  temp->next = NULL;

	  /* check for already added join term */
	  for (join_term = join_term_list; join_term; join_term = join_term->next)
	    {
	      if (join_term->etc == (void *) temp)
		{
		  break;	/* found */
		}
	    }

	  /* check for not added join terms */
	  if (join_term == NULL)
	    {

	      found_join_term = false;	/* init */

	      /* check for attr of other specs */
	      if (temp->or_next == NULL)
		{
		  info1.c_name_num = 0;
		  info1.query_serial_num = 0;
		  info1.s_point_list = NULL;
		  (void) parser_walk_tree (parser, temp->info.expr.arg1, qo_collect_name_spec, &info1,
					   qo_collect_name_spec_post, &info1);

		  info2.c_name_num = 0;
		  info2.query_serial_num = 0;
		  info2.s_point_list = NULL;
		  if (info1.query_serial_num == 0)
		    {
		      (void) parser_walk_tree (parser, temp->info.expr.arg2, qo_collect_name_spec, &info2,
					       qo_collect_name_spec_post, &info2);
		    }

		  if (info1.query_serial_num == 0 && info2.query_serial_num == 0)
		    {
		      /* check for join term related to reduced attr lhs and rhs has name of other spec CASE 1:
		       * X.c_name = Y.attr CASE 2: X.c_name + Y.attr = ? CASE 3: Y.attr = X.c_name CASE 4: ? = Y.attr +
		       * X.c_name */

		      spec1_cnt = pt_length_of_list (info1.s_point_list);
		      spec2_cnt = pt_length_of_list (info2.s_point_list);

		      if (info1.c_name_num)
			{
			  if (spec1_cnt == 0)
			    {	/* CASE 1 */
			      if (spec2_cnt == 1)
				{
				  found_join_term = true;
				}
			    }
			  else if (spec1_cnt == 1)
			    {	/* CASE 2 */
			      if (spec2_cnt == 0)
				{
				  found_join_term = true;
				}
			      else if (spec2_cnt == 1)
				{
				  s_name1 = info1.s_point_list;
				  s_name2 = info2.s_point_list;
				  CAST_POINTER_TO_NODE (s_name1);
				  CAST_POINTER_TO_NODE (s_name2);
				  if (s_name1->info.name.spec_id == s_name2->info.name.spec_id)
				    {
				      /* X.c_name + Y.attr = Y.attr */
				      found_join_term = true;
				    }
				  else
				    {
				      /* X.c_name + Y.attr = Z.attr */
				      ;	/* nop */
				    }
				}
			    }
			}
		      else if (info2.c_name_num)
			{
			  if (spec2_cnt == 0)
			    {	/* CASE 3 */
			      if (spec1_cnt == 1)
				{
				  found_join_term = true;
				}
			    }
			  else if (spec2_cnt == 1)
			    {	/* CASE 4 */
			      if (spec1_cnt == 0)
				{
				  found_join_term = true;
				}
			      else if (spec1_cnt == 1)
				{
				  s_name1 = info1.s_point_list;
				  s_name2 = info2.s_point_list;
				  CAST_POINTER_TO_NODE (s_name1);
				  CAST_POINTER_TO_NODE (s_name2);
				  if (s_name1->info.name.spec_id == s_name2->info.name.spec_id)
				    {
				      /* Y.attr = Y.attr + X.c_name */
				      found_join_term = true;
				    }
				  else
				    {
				      /* Z.attr = Y.attr + X.c_name */
				      ;	/* nop */
				    }
				}
			    }
			}
		    }

		  /* free name list */
		  if (info1.s_point_list)
		    {
		      parser_free_tree (parser, info1.s_point_list);
		    }
		  if (info2.s_point_list)
		    {
		      parser_free_tree (parser, info2.s_point_list);
		    }
		}		/* if (temp->or_next == NULL) */

	      if (found_join_term)
		{
		  join_term = parser_copy_tree (parser, temp);

		  if (join_term != NULL)
		    {
		      join_term->etc = (void *) temp;	/* mark as added */
		      join_term_list = parser_append_node (join_term, join_term_list);
		    }
		}

	    }			/* if (join_term == NULL) */

	  temp->next = next;	/* restore link */
	}			/* for (term = *wherep; term; term = term->next) */

      if (eq_only && pad_domain != NULL && arg2->node_type == PT_HOST_VAR)
	{
	  /* as the copies below: every copy reads the user value as arg1's CHAR(n), padded */
	  if ((temp = parser_copy_tree (parser, arg2)) == NULL)
	    {
	      PT_ERRORm (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      continue;
	    }
	  temp->info.host_var.index = pad_user;
	  temp->info.host_var.pads_to = pad_domain;
	  arg2 = temp;
	}
      if (!is_prior && (eq_only || cast_arg2 != NULL))
	{
	  qo_reduce_same_type_equalities (parser, *wherep, arg1, arg2, loc_check);
	}
      if (eq_only)
	{
	  if (node->node_type == PT_SELECT)
	    {
	      node->info.query.q.select.list =
		pt_lambda_with_arg (parser, node->info.query.q.select.list, arg1, arg2, loc_check, 1, true);
	    }
	  continue;
	}

      copy_arg2 = false;	/* init */

      if (PT_IS_PARAMETERIZED_TYPE (arg1->type_enum))
	{
	  DB_VALUE *dbval, dbval_res;
	  TP_DOMAIN *dom;

	  /* don't replace node's data type precision, scale */
	  if (PT_IS_CONST_NOT_HOSTVAR (arg2))
	    {
	      dom = pt_node_to_db_domain (parser, arg1, NULL);
	      dom = tp_domain_cache (dom);
	      if (dom->precision <= DB_MAX_LITERAL_PRECISION)
		{
		  if ((dbval = pt_value_to_db (parser, arg2)) == NULL)
		    {
		      *wherep = save_where_next;
		      continue;	/* give up */
		    }
		  db_make_null (&dbval_res);
		  if (tp_value_cast_force (dbval, &dbval_res, dom, false) != DOMAIN_COMPATIBLE)
		    {
		      PT_ERRORmf2 (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_CANT_COERCE_TO,
				   pt_short_print (parser, arg2), pt_show_type_enum (arg1->type_enum));
		      *wherep = save_where_next;
		      continue;	/* give up */
		    }
		  temp = pt_dbval_to_value (parser, &dbval_res);
		  pr_clear_value (&dbval_res);
		}
	      else
		{		/* too big literal string */
		  PT_NODE *dt = NULL;
		  if (arg1->type_enum == PT_TYPE_ENUMERATION)
		    {
		      /* be sure to cast to the same enumeration type */
		      dt = arg1->data_type;
		    }

		  temp =
		    pt_wrap_with_cast_op (parser, parser_copy_tree_list (parser, arg2), arg1->type_enum,
					  TP_FLOATING_PRECISION_VALUE, 0, dt);
		  if (temp == NULL)
		    {
		      PT_ERRORm (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		      *wherep = save_where_next;
		      continue;	/* give up */
		    }
		}
	    }
	  else
	    {			/* is CAST expr */
	      if ((temp = parser_copy_tree_list (parser, arg2)) == NULL)
		{
		  PT_ERRORm (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		  *wherep = save_where_next;
		  continue;	/* give up */
		}
	      if (pad_domain != NULL && temp->node_type == PT_HOST_VAR)
		{
		  /* every copy reads the user value as arg1's CHAR(n), padded (pt_assign_host_var_position) */
		  temp->info.host_var.index = pad_user;
		  temp->info.host_var.pads_to = pad_domain;
		}
	    }

	  arg2 = temp;

	  copy_arg2 = true;	/* mark as copy */
	}
      else if (cast_arg2 != NULL)
	{
	  arg2 = cast_arg2;
	  copy_arg2 = true;
	}

      if (arg2->node_type == PT_HOST_VAR && arg2->info.host_var.pads_to == NULL
	  && qo_bind_copy_user_position (parser, arg2) >= 0)
	{
	  /* CBRD-28563: the copies share their user position with the reduced term, so the context they land in (a
	   * SUBSTR position is INTEGER) would type that position and convert the bind for the equality too: n = ? with
	   * 0.9 read 1. They neither type nor preset the position, and their own context's domain gives them a derived
	   * position (pt_assign_host_var_position); the node that does stays in the reduced term, or, for a derived
	   * table's constant column, whose term is dropped for its copy, inside the derived table */
	  if (!copy_arg2)
	    {
	      if ((temp = parser_copy_tree (parser, arg2)) == NULL)
		{
		  PT_ERRORm (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		  *wherep = save_where_next;
		  continue;	/* give up */
		}
	      arg2 = temp;
	      copy_arg2 = true;
	    }
	  arg2->info.host_var.bind_copy = true;
	}

      if (arg2->node_type == PT_HOST_VAR && arg2->info.host_var.pads_to == NULL && col == NULL
	  && arg1->type_enum != PT_TYPE_MAYBE && arg1->type_enum != PT_TYPE_NONE
	  && (parser->flag.is_generating_merge_xasl
	      || (parser->host_var_derived_from != NULL && !parser->flag.host_var_derive_later)))
	{
	  /* CBRD-28603: the SELECT that XASL generation builds for MERGE reduces the ON equality into the UPDATE WHERE
	   * only here, in a translation whose derived positions the execution does not fill, as a later translation
	   * makes none. The copy would hand its context the value of its position - as the user bound it, or as the
	   * comparison's rule cast converted it: substr (c, ?, 1) with NUMERIC 1 or '1' failed where the column it
	   * stands for is INTEGER. The copy reads the value as the column's type, converted by the server, whatever
	   * type each execution binds. A derived table's constant column (select ? k) is the bind itself and has no
	   * type of its own to read it as: its copies stay as they are */
	  if (!copy_arg2)
	    {
	      if ((temp = parser_copy_tree (parser, arg2)) == NULL)
		{
		  PT_ERRORm (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
		  *wherep = save_where_next;
		  continue;	/* give up */
		}
	      arg2 = temp;
	      copy_arg2 = true;
	    }
	  temp = pt_wrap_with_cast_op (parser, arg2, arg1->type_enum, TP_FLOATING_PRECISION_VALUE, 0, arg1->data_type);
	  if (temp == NULL)
	    {
	      PT_ERRORm (parser, arg2, MSGCAT_SET_PARSER_SEMANTIC, MSGCAT_SEMANTIC_OUT_OF_MEMORY);
	      parser_free_tree (parser, arg2);
	      *wherep = save_where_next;
	      continue;		/* give up */
	    }
	  arg2 = temp;
	}

      /* replace 'arg1' in '*wherep' with 'arg2' with location checking */
      temp = pt_get_end_path_node (arg1);

      if (node->node_type == PT_SELECT)
	{
	  /* query with WHERE condition */
	  node->info.query.q.select.list = pt_lambda_with_arg (parser, node->info.query.q.select.list, arg1, arg2,
							       (temp->info.name.location > 0 ? true : false), 1,
							       true /* dont_replace */ );
	}
      if (temp->node_type == PT_NAME)
	{
	  QO_SUBSTITUTED_COLUMN column;

	  column.name = temp;
	  column.loc_check = (temp->info.name.location > 0 ? true : false);
	  column.found = false;
	  (void) parser_walk_tree (parser, *wherep, qo_unmark_substituted_function_index, &column, NULL, NULL);
	}
      *wherep = pt_lambda_with_arg (parser, *wherep, arg1, arg2, (temp->info.name.location > 0 ? true : false), 1,
				    false /* dont_replace: DEFAULT */ );
      (void) parser_walk_tree (parser, *wherep, qo_unmark_constant_function_index, NULL, NULL, NULL);

      /* Leave "wherep" pointing at the begining of the rest of the predicate. We still gurantee loop termination
       * because we have removed a term. future iterations which do not fall into this case will advance to the next
       * term. */

      /* free copied constant column */
      if (copy_arg2)
	{
	  parser_free_tree (parser, arg2);
	}
    }

  *orgp = parser_append_node (accumulator, *orgp);

  if (join_term_list)
    {
      /* mark as transitive join terms and append to the WHERE clause */
      for (join_term = join_term_list; join_term; join_term = join_term->next)
	{
	  PT_EXPR_INFO_SET_FLAG (join_term, PT_EXPR_INFO_TRANSITIVE);
	  join_term->etc = (void *) NULL;	/* clear */
	}

      *orgp = parser_append_node (join_term_list, *orgp);
    }

  qo_let_const_cast_terms_fold (parser, *orgp);

  /* remove always-true term */
  while ((expr = ((expr_prev) ? expr_prev->next : *orgp)))
    {
      PT_OP_TYPE op = expr->info.expr.op;
      cut_off = false;
      opd1 = expr->info.expr.arg1;
      opd2 = expr->info.expr.arg2;

      if (expr->or_next == NULL)
	{
	  if (opd1 && opd2 && op == PT_EQ && opd1->node_type == PT_VALUE && opd2->node_type == PT_VALUE)
	    {
	      dbv1 = pt_value_to_db (parser, opd1);
	      dbv2 = pt_value_to_db (parser, opd2);
	      if (db_value_compare (dbv1, dbv2) == DB_EQ)
		{
		  cut_off = true;
		}
	    }
	}
      else
	{
	  /*
	   * give up
	   */
	  ;
	}

      if (cut_off)
	{
	  /* cut if off from CNF list */
	  if (expr_prev)
	    {
	      expr_prev->next = expr->next;
	    }
	  else
	    {
	      *orgp = expr->next;
	    }
	  expr->next = NULL;
	  parser_free_tree (parser, expr);
	}
      else
	{
	  expr_prev = expr;
	}
    }

  if (qo_fold_or_factors (parser, orgp))
    {
      /* a factor folded to a conjunction with an equality of its own: reduce with it as with the others, while the
       * constant is still a literal; a later rewrite of the statement (the SELECT an UPDATE builds) would substitute
       * the host variable the auto-parameterization makes of it, which other terms then read in another type */
      qo_reduce_equality_terms (parser, node, orgp);
    }
}

/*
 * qo_fold_or_factors () - fold the factors pt_cnf_where () kept whole and keep the CNF list shape
 *   return: true when a factor folded to a conjunction that holds an equality of a column with a constant
 *   parser(in):
 *   wherep(in/out): CNF list
 *
 * Note: The substitution above turns the attribute of an equality term into a constant in every
 *	 other term, so a disjunct of a factor kept whole can become constant: (o.c <> i.c and
 *	 o.c < i.c) or (i.c <> i.c) with i.c = 12.  The constant folding that mq_translate () repeats
 *	 after the rewrite drops such a disjunct, and what remains of the factor may be a conjunction
 *	 (op PT_AND, or_next NULL), which a CNF list cannot hold as one term: qo_analyze_term () has no
 *	 term class for it and aborts the plan, which for a join's ON condition fails the query with
 *	 MSGCAT_RUNTIME_OUTER_JOIN_OPT_FAILED.  A distributed factor never raised this, as each of
 *	 its clauses folds to one literal.  Fold the kept factors here instead, so the rewrites that
 *	 follow start from the shape that is evaluated, and put what a factor folds to back in the
 *	 list in CNF shape:
 *	 - a smaller disjunction stays the factor it was, marks included, so qo_extract_or_restrictions ()
 *	   neither derives from it twice nor loses the restriction it derived;
 *	 - a conjunction or a single predicate becomes one term per conjunct, through pt_cnf_where ()
 *	   so that a disjunction of single predicates among them takes the or_next shape the range
 *	   conversion reads; each term is put at the factor's location, which its operands do not carry;
 *	 - a derived factor (PT_EXPR_INFO_OR_DERIVED) that folds to less than a disjunction is dropped:
 *	   its origin folds the same way and then holds those conjuncts itself, and a copy without the
 *	   mark would be counted and evaluated twice;
 *	 - a factor of a join's ON condition (location > 0) that folds to false is left as it was: a false
 *	   value there makes the rewrites cut the ON condition down to that value, and the inner scan then
 *	   reads the whole table for each outer row instead of the index the other terms give it.
 */
static bool
qo_fold_or_factors (PARSER_CONTEXT * parser, PT_NODE ** wherep)
{
  PT_NODE *term, *next, *folded, *last, *saved, *dnf, **prevp;
  bool new_equality = false;
  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };
  int marks;
  short location;
  bool derived, cnf_start;

  prevp = wherep;
  while ((term = *prevp) != NULL)
    {
      if (!PT_IS_EXPR_NODE_WITH_OPERATOR (term, PT_OR) || term->or_next != NULL)
	{
	  prevp = &term->next;	/* not a factor kept whole */
	  continue;
	}

      next = term->next;
      term->next = NULL;

      /* pt_fold_const_expr () frees the factor it replaces, so read it before the fold */
      marks = PT_EXPR_INFO_IS_FLAGED (term, (PT_EXPR_INFO_CNF_DONE | PT_EXPR_INFO_OR_EXTRACTED
					     | PT_EXPR_INFO_OR_DERIVED | PT_EXPR_INFO_OR_DERIVED_EXPENSIVE
					     | PT_EXPR_INFO_OR_DERIVED_COLUMN));
      derived = PT_EXPR_INFO_IS_FLAGED (term, PT_EXPR_INFO_OR_DERIVED) != 0;
      cnf_start = term->flag.is_cnf_start;
      location = term->info.expr.location;

      /* a false value in a join's ON condition drops the other terms of it; see the note above */
      saved = (term->info.expr.location > 0) ? parser_copy_tree (parser, term) : NULL;

      folded = term;
      sc_info.top_node = term;
      sc_info.donot_fold = false;
      /* a subquery in the factor is left as it is: in the middle of its own rewrite, see the function */
      if (pt_semantic_type_term_in_place (parser, &folded, &sc_info) != NO_ERROR)
	{
	  /* the error is reported, and the statement fails before it is planned; keep what the fold left
	   * in the list, as the term may be freed */
	  if (saved != NULL)
	    {
	      parser_free_tree (parser, saved);
	    }
	  folded->next = next;
	  *prevp = folded;
	  return false;
	}

      if (saved != NULL)
	{
	  if (folded != term && folded->node_type == PT_VALUE && pt_false_search_condition (parser, folded))
	    {
	      parser_free_tree (parser, folded);
	      folded = term = saved;
	    }
	  else
	    {
	      parser_free_tree (parser, saved);
	    }
	}

      if (folded == term)
	{
	  term->next = next;
	  *prevp = term;
	  prevp = &term->next;
	  continue;
	}

      if (PT_IS_EXPR_NODE_WITH_OPERATOR (folded, PT_OR))
	{
	  PT_EXPR_INFO_SET_FLAG (folded, marks);
	  folded->flag.is_cnf_start = cnf_start;
	  folded->next = next;
	  *prevp = folded;
	  prevp = &folded->next;
	}
      else if (derived)
	{
	  parser_free_tree (parser, folded);
	  *prevp = next;
	}
      else
	{
	  folded = pt_cnf_where (parser, folded);
	  for (last = folded;; last = last->next)
	    {
	      /* a conjunct was an operand of the factor, and its own location is not the factor's: an operand
	       * of an ON condition's factor carries 0, which makes it a WHERE term filtering the preserved side */
	      for (dnf = last; dnf != NULL; dnf = dnf->or_next)
		{
		  if (dnf->node_type == PT_EXPR)
		    {
		      dnf->info.expr.location = location;
		    }
		  else if (dnf->node_type == PT_VALUE)
		    {
		      dnf->info.value.location = location;
		    }
		}
	      if (PT_IS_EXPR_NODE_WITH_OPERATOR (last, PT_EQ) && last->or_next == NULL
		  && ((pt_is_attr (last->info.expr.arg1) && qo_is_reduceable_const (last->info.expr.arg2))
		      || (pt_is_attr (last->info.expr.arg2) && qo_is_reduceable_const (last->info.expr.arg1))))
		{
		  new_equality = true;
		}
	      if (last->next == NULL)
		{
		  break;
		}
	      last->next->flag.is_cnf_start = false;
	    }
	  folded->flag.is_cnf_start = cnf_start;
	  last->next = next;
	  *prevp = folded;
	  prevp = &last->next;
	}
    }

  return new_equality;
}

/*
 * qo_reduce_equality_terms_post ()
 *   return: PT_NODE *
 *   parser(in): parser environment
 *   node(in): (name) node to compare id's with
 *   arg(in): info of spec and result
 *   continue_walk(in):
 */
PT_NODE *
qo_reduce_equality_terms_post (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE **wherep;

  if (node->node_type == PT_SELECT)
    {
      if (!node->flag.done_reduce_equality_terms && node->info.query.q.select.connect_by == NULL)
	{
	  int continue_innerjoin;

	  qo_move_on_of_explicit_join_to_where (parser, &node->info.query.q.select.from,
						&node->info.query.q.select.where);
	  node->info.query.q.select.where = pt_cnf_where (parser, node->info.query.q.select.where);
	  qo_rewrite_innerjoin (parser, node, NULL, &continue_innerjoin);
	}

      wherep = &node->info.query.q.select.where;
      QO_CHECK_AND_REDUCE_EQUALITY_TERMS (parser, node, wherep);
    }

  return node;
}

/*
 * qo_retype_moved_minus () - give the minus that qo_converse_sarg_terms () moves from an attribute onto a constant
 *				the type of that constant
 *   return: void
 *   parser(in):
 *   minus(in/out): the PT_UNARY_MINUS node, now over the constant
 *   constant(in): its new operand
 *
 * Note: the node was typed for -attr. Its type_enum is computed again later, but its data_type is not: a NUMERIC
 *	 attribute left the precision and scale of a NUMERIC on the minus of an integer constant, constant folding copied
 *	 that data_type onto the folded value, and the XASL took a NUMERIC domain for a BIGINT value (CBRD-28800).
 */
static void
qo_retype_moved_minus (PARSER_CONTEXT * parser, PT_NODE * minus, PT_NODE * constant)
{
  minus->type_enum = constant->type_enum;
  if (minus->data_type != NULL)
    {
      parser_free_tree (parser, minus->data_type);
      minus->data_type = NULL;
    }
  if (constant->data_type != NULL)
    {
      minus->data_type = parser_copy_tree_list (parser, constant->data_type);
    }
}

/*
 * qo_converse_sarg_terms () -
 *   return:
 *   parser(in):
 *   where(in): CNF list of WHERE clause, or an operand of AND or OR in one of its terms
 *   in_tree(in): true if where is such an operand
 *
 * Note:
 *      Convert terms of the form 'constant op attr' to 'attr op constant'
 *      by traversing expression tree with prefix order (left child,
 *      right child, and then parent). Convert 'attr op attr' so, LHS has more
 *      common attribute.
 *
 * 	examples:
 *  	0. where 5 = a                     -->  where a = 5
 *  	1. where -5 = -a                   -->  where a = 5
 *  	2. where -5 = -(-a)                -->  where a = -5
 *  	3. where 5 = -a                    -->  where a = -5
 *  	4. where 5 = -(-a)                 -->  where a = 5
 *  	5. where 5 > x.a and/or x.a = y.b  -->  where x.a < 5 and/or x.a = y.b
 *  	6. where b = a or c = a            -->  where a = b or a = c
 *  	7. where b = -a or c = a           -->  where a = -b or a = c
 *  	8. where b = a or c = a            -->  where a = b or a = c
 *  	9. where a = b or b = c or d = b   -->  where b = a or b = c or b = d
 *
 * Obs: modified to support PRIOR
 * 	examples:
 *  	0. connect by 5 = prior a          -->  connect by prior a = 5
 *  	1. connect by -5 = prior (-a)      -->  connect by prior a = 5
 *	...
 *	prior(-attr) between opd1 and opd2 -->
 *      prior(-attr) >= opd1 AND prior(-attr) <= opd2 -->
 *	prior (attr) <= -opd1 AND prior(attr) >= -opd2 -->
 *	prior (attr) between -opd2 and -opd1
 */
static void
qo_converse_sarg_terms (PARSER_CONTEXT * parser, PT_NODE * where, bool in_tree)
{
  PT_NODE *cnf_node, *dnf_node, *arg1, *arg2, *arg1_arg1, *arg2_arg1;
  PT_NODE *arg1_prior_father, *arg2_prior_father;
  PT_OP_TYPE op_type;
  PT_NODE *attr, *attr_list;
  int arg1_cnt, arg2_cnt;


  /* traverse CNF list */
  for (cnf_node = where; cnf_node; cnf_node = cnf_node->next)
    {
      attr_list = NULL;		/* init */

      /* STEP 1: traverse DNF list to generate attr_list */
      for (dnf_node = cnf_node; dnf_node; dnf_node = dnf_node->or_next)
	{

	  if (dnf_node->node_type != PT_EXPR)
	    {
	      continue;
	    }

	  op_type = dnf_node->info.expr.op;
	  /* not CNF/DNF form; give up */
	  if (op_type == PT_AND || op_type == PT_OR)
	    {
	      if (attr_list)
		{
		  parser_free_tree (parser, attr_list);
		  attr_list = NULL;
		}

	      break;		/* immediately, exit loop */
	    }

	  arg1_prior_father = arg2_prior_father = NULL;

	  arg1 = dnf_node->info.expr.arg1;
	  /* go in PRIOR argument but memorize it for further node manag */
	  if (pt_is_expr_node (arg1) && arg1->info.expr.op == PT_PRIOR)
	    {
	      arg1_prior_father = arg1;
	      arg1 = arg1->info.expr.arg1;
	    }

	  arg1_arg1 = ((pt_is_expr_node (arg1) && arg1->info.expr.op == PT_UNARY_MINUS) ? arg1->info.expr.arg1 : NULL);
	  while (pt_is_expr_node (arg1) && arg1->info.expr.op == PT_UNARY_MINUS)
	    {
	      arg1 = arg1->info.expr.arg1;
	    }

	  if (op_type == PT_BETWEEN && arg1_arg1 && (pt_is_attr (arg1) || pt_is_function_index_expression (arg1)))
	    {
	      /* term in the form of '-attr between opd1 and opd2' convert to '-attr >= opd1 and -attr <= opd2' */

	      /* check for one range spec; an operand of AND or OR is not a term of the CNF list, and the term
	       * linked to its next would not be read as a conjunct of it */
	      if (!in_tree && cnf_node == dnf_node && dnf_node->or_next == NULL)
		{
		  arg2 = dnf_node->info.expr.arg2;
		  assert (arg2->node_type == PT_EXPR);
		  /* term of '-attr >= opd1' */
		  dnf_node->info.expr.arg2 = arg2->info.expr.arg1;
		  op_type = dnf_node->info.expr.op = PT_GE;
		  /* term of '-attr <= opd2' */
		  arg2->info.expr.arg1 = parser_copy_tree (parser, dnf_node->info.expr.arg1);
		  arg2->info.expr.op = PT_LE;
		  /* term of 'and' */
		  arg2->next = dnf_node->next;
		  dnf_node->next = arg2;
		}
	    }

	  arg2 = dnf_node->info.expr.arg2;

	  /* go in PRIOR argument but memorize it for further node manag */
	  if (pt_is_expr_node (arg2) && arg2->info.expr.op == PT_PRIOR)
	    {
	      arg2_prior_father = arg2;
	      arg2 = arg2->info.expr.arg1;
	    }

	  while (pt_is_expr_node (arg2) && arg2->info.expr.op == PT_UNARY_MINUS)
	    {
	      arg2 = arg2->info.expr.arg1;
	    }

	  /* add sargable attribute to attr_list */
	  if (arg1 && arg2 && pt_converse_op (op_type) != 0)
	    {
	      if (pt_is_attr (arg1) || pt_is_function_index_expression (arg1))
		{
		  for (attr = attr_list; attr; attr = attr->next)
		    {
		      if (pt_check_path_eq (parser, attr, arg1) == 0)
			{
			  attr->line_number++;	/* increase attribute count */
			  break;
			}
		    }

		  /* not found; add new attribute */
		  if (attr == NULL)
		    {
		      attr = pt_point (parser, arg1);
		      if (attr != NULL)
			{
			  attr->line_number = 1;	/* set attribute count */

			  attr_list = parser_append_node (attr_list, attr);
			}
		    }
		}

	      if (pt_is_attr (arg2) || pt_is_function_index_expression (arg2))
		{
		  for (attr = attr_list; attr; attr = attr->next)
		    {
		      if (pt_check_path_eq (parser, attr, arg2) == 0)
			{
			  attr->line_number++;	/* increase attribute count */
			  break;
			}
		    }

		  /* not found; add new attribute */
		  if (attr == NULL)
		    {
		      attr = pt_point (parser, arg2);

		      if (attr != NULL)
			{
			  attr->line_number = 1;	/* set attribute count */

			  attr_list = parser_append_node (attr_list, attr);
			}
		    }
		}
	    }
	}

      /* STEP 2: re-traverse DNF list to converse sargable terms */
      for (dnf_node = cnf_node; dnf_node; dnf_node = dnf_node->or_next)
	{
	  if (dnf_node->node_type != PT_EXPR)
	    continue;

	  arg1_prior_father = arg2_prior_father = NULL;

	  /* filter out unary minus nodes */
	  while ((arg1 = dnf_node->info.expr.arg1) && (arg2 = dnf_node->info.expr.arg2))
	    {
	      /* go in PRIOR argument but memorize it for further node manag */
	      if (pt_is_expr_node (arg1) && arg1->info.expr.op == PT_PRIOR)
		{
		  arg1_prior_father = arg1;
		  arg1 = arg1->info.expr.arg1;
		}

	      if (pt_is_expr_node (arg2) && arg2->info.expr.op == PT_PRIOR)
		{
		  arg2_prior_father = arg2;
		  arg2 = arg2->info.expr.arg1;
		}

	      op_type = pt_converse_op (dnf_node->info.expr.op);
	      arg1_arg1 =
		((pt_is_expr_node (arg1) && arg1->info.expr.op == PT_UNARY_MINUS) ? arg1->info.expr.arg1 : NULL);
	      arg2_arg1 =
		((pt_is_expr_node (arg2) && arg2->info.expr.op == PT_UNARY_MINUS) ? arg2->info.expr.arg1 : NULL);

	      /* An operator without a converse (pt_converse_op () gives 0, as for <=>) keeps both minus signs, as the
	       * other two cases below do: removing them would end in writing op 0 over the term's operator. */
	      if (op_type != 0 && arg1_arg1 && arg2_arg1)
		{
		  /* Delete both minus from prior also. */
		  if (arg1_prior_father)
		    {
		      arg1_prior_father->info.expr.arg1 = arg1_prior_father->info.expr.arg1->info.expr.arg1;
		    }
		  if (arg2_prior_father)
		    {
		      arg2_prior_father->info.expr.arg1 = arg2_prior_father->info.expr.arg1->info.expr.arg1;
		    }

		  /* term in the form of '-something op -something' */
		  dnf_node->info.expr.arg1 = arg1->info.expr.arg1;
		  arg1->info.expr.arg1 = NULL;
		  parser_free_tree (parser, arg1);
		  dnf_node->info.expr.arg2 = arg2->info.expr.arg1;
		  arg2->info.expr.arg1 = NULL;
		  parser_free_tree (parser, arg2);

		  /* both minus operators are gone but they were written over the prior operator so we must add them
		   * again. */
		  if (arg1_prior_father)
		    {
		      dnf_node->info.expr.arg1 = arg1_prior_father;
		    }
		  if (arg2_prior_father)
		    {
		      dnf_node->info.expr.arg2 = arg2_prior_father;
		    }
		}
	      else if (op_type != 0 && arg1_arg1
		       && ((pt_is_attr (arg1_arg1) || pt_is_function_index_expression (arg1_arg1))
			   || (pt_is_expr_node (arg1_arg1) && arg1_arg1->info.expr.op == PT_UNARY_MINUS))
		       && pt_is_const (arg2))
		{
		  /* arg1 was with prior, make the modifications in prior and move the prior to
		   * dnf_node->info.expr.arg2 */

		  /* prior (-attr) op const => prior attr op -const */
		  if (arg1_prior_father)
		    {
		      /* cut - from prior -attr */
		      arg1_prior_father->info.expr.arg1 = arg1->info.expr.arg1;

		      dnf_node->info.expr.arg1 = arg1_prior_father;
		      arg1->info.expr.arg1 = arg2;
		      dnf_node->info.expr.arg2 = arg1;
		    }
		  else
		    {
		      /* term in the form of '-attr op const' or '-(-something) op const' */
		      dnf_node->info.expr.arg1 = arg1->info.expr.arg1;
		      arg1->info.expr.arg1 = arg2;
		      dnf_node->info.expr.arg2 = arg1;
		    }
		  qo_retype_moved_minus (parser, arg1, arg2);
		}
	      else if (op_type != 0 && arg2_arg1
		       && ((pt_is_attr (arg2_arg1) || pt_is_function_index_expression (arg2_arg1))
			   || (pt_is_expr_node (arg2_arg1) && arg2_arg1->info.expr.op == PT_UNARY_MINUS))
		       && pt_is_const (arg1))
		{
		  /* arg2 was with prior, make the modifications in prior and move the prior to
		   * dnf_node->info.expr.arg1 */

		  /* const op prior (-attr) => -const op prior attr */
		  if (arg2_prior_father)
		    {
		      /* cut - from prior -attr */
		      arg2_prior_father->info.expr.arg1 = arg2_prior_father->info.expr.arg1->info.expr.arg1;

		      dnf_node->info.expr.arg2 = arg2_prior_father;
		      arg2->info.expr.arg1 = arg1;
		      dnf_node->info.expr.arg1 = arg2;
		    }
		  else
		    {
		      /* term in the form of 'const op -attr' or 'const op -(-something)' */
		      dnf_node->info.expr.arg2 = arg2->info.expr.arg1;
		      arg2->info.expr.arg1 = arg1;
		      dnf_node->info.expr.arg1 = arg2;
		    }
		  qo_retype_moved_minus (parser, arg2, arg1);
		}
	      else
		{
		  break;
		}

	      /* swap term's operator */
	      dnf_node->info.expr.op = op_type;
	    }

	  op_type = dnf_node->info.expr.op;
	  arg1 = dnf_node->info.expr.arg1;
	  arg2 = dnf_node->info.expr.arg2;

	  arg1_prior_father = arg2_prior_father = NULL;
	  /* if arg1 or arg2 is PT_PRIOR, go in its argument */
	  if (pt_is_expr_node (arg1) && arg1->info.expr.op == PT_PRIOR)
	    {
	      /* keep its parent so when swapping the two elements, swap with its father */
	      arg1_prior_father = arg1;
	      arg1 = arg1->info.expr.arg1;
	    }
	  if (pt_is_expr_node (arg2) && arg2->info.expr.op == PT_PRIOR)
	    {
	      arg2_prior_father = arg2;
	      arg2 = arg2->info.expr.arg1;
	    }

	  if (op_type == PT_AND)
	    {
	      /* not CNF form; what do I have to do? */

	      /* traverse left child */
	      qo_converse_sarg_terms (parser, arg1, true);
	      /* traverse right child */
	      qo_converse_sarg_terms (parser, arg2, true);

	    }
	  else if (op_type == PT_OR)
	    {
	      /* not DNF form; what do I have to do? */

	      /* traverse left child */
	      qo_converse_sarg_terms (parser, arg1, true);
	      /* traverse right child */
	      qo_converse_sarg_terms (parser, arg2, true);

	    }
	  /* sargable term, where 'op_type' is one of '=', '<' '<=', '>', or '>=' */
	  else if (arg1 && arg2 && (op_type = pt_converse_op (op_type)) != 0
		   && (pt_is_attr (arg2) || pt_is_function_index_expression (arg2)))
	    {
	      if (pt_is_attr (arg1) || pt_is_function_index_expression (arg1))
		{
		  /* term in the form of 'attr op attr' */

		  arg1_cnt = arg2_cnt = 0;	/* init */
		  for (attr = attr_list; attr; attr = attr->next)
		    {
		      if (pt_check_path_eq (parser, attr, arg1) == 0)
			{
			  arg1_cnt = attr->line_number;
			}
		      else if (pt_check_path_eq (parser, attr, arg2) == 0)
			{
			  arg2_cnt = attr->line_number;
			}

		      if (arg1_cnt && arg2_cnt)
			{
			  break;	/* already found both arg1, arg2 */
			}
		    }

		  if (!arg1_cnt || !arg2_cnt)
		    {
		      /* something wrong; skip and go ahead */
		      continue;
		    }

		  /* swap */
		  if (arg1_cnt < arg2_cnt)
		    {
		      /* check if arg1 and/or arg2 have PRIOR above them. If so, swap the arg with the prior also */
		      if (arg1_prior_father)
			{
			  arg1 = arg1_prior_father;
			}
		      if (arg2_prior_father)
			{
			  arg2 = arg2_prior_father;
			}

		      dnf_node->info.expr.arg1 = arg2;
		      dnf_node->info.expr.arg2 = arg1;
		      dnf_node->info.expr.op = op_type;

		      /* change back arg1 and arg2 */
		      if (arg1_prior_father)
			{
			  arg1 = arg1_prior_father->info.expr.arg1;
			}
		      if (arg2_prior_father)
			{
			  arg2 = arg2_prior_father->info.expr.arg1;
			}
		    }
		}
	      else
		{
		  /* term in the form of 'non-attr op attr' */

		  /* swap */

		  /* check if arg1 and/or arg2 have PRIOR above them. If so, swap the arg with the prior also */
		  if (arg1_prior_father)
		    {
		      arg1 = arg1_prior_father;
		    }
		  if (arg2_prior_father)
		    {
		      arg2 = arg2_prior_father;
		    }

		  dnf_node->info.expr.arg1 = arg2;
		  dnf_node->info.expr.arg2 = arg1;
		  dnf_node->info.expr.op = op_type;

		  /* change back arg1 and arg2 */
		  if (arg1_prior_father)
		    {
		      arg1 = arg1_prior_father->info.expr.arg1;
		    }
		  if (arg2_prior_father)
		    {
		      arg2 = arg2_prior_father->info.expr.arg1;
		    }
		}
	    }
	}

      if (attr_list)
	{
	  parser_free_tree (parser, attr_list);
	  attr_list = NULL;
	}
    }
}

/*
 * qo_fold_is_and_not_null () - Make IS NOT NULL node that is always true as 1
 *				 and make IS NULL node that is always false as 0
 *   return:
 *   parser(in):
 *   wherep(in): pointer to WHERE list
 */
static void
qo_fold_is_and_not_null (PARSER_CONTEXT * parser, PT_NODE * from, PT_NODE ** wherep)
{
  PT_NODE *node, *sibling, *prev, *fold;
  DB_VALUE value;
  bool found;
  PT_NODE *node_prior, *sibling_prior;
  PT_NODE *spec = NULL;

  /* traverse CNF list and keep track of the pointer to previous node */
  prev = NULL;
  while ((node = (prev ? prev->next : *wherep)))
    {
      if (node->node_type != PT_EXPR || (node->info.expr.op != PT_IS_NULL && node->info.expr.op != PT_IS_NOT_NULL)
	  || node->or_next != NULL)
	{
	  /* neither expression node, IS NULL/IS NOT NULL node nor one predicate term */
	  prev = prev ? prev->next : node;
	  continue;
	}

      node_prior = pt_get_first_arg_ignore_prior (node);
      if (!pt_is_attr (node_prior) && !qo_is_cast_attr (node_prior))
	{
	  /* LHS is not an attribute */
	  prev = prev ? prev->next : node;
	  continue;
	}

      /* Find a sibling that proves this NULL test redundant or contradictory. Referencing the same
       * attribute is not enough: a value function or NOT IN over an empty set may accept NULL. */
      found = false;
      for (sibling = *wherep; sibling; sibling = sibling->next)
	{
	  if (sibling == node || sibling->node_type != PT_EXPR || sibling->or_next != NULL)
	    {
	      continue;
	    }

	  if (sibling->info.expr.location != node->info.expr.location)
	    {
	      continue;
	    }

	  sibling_prior = pt_get_first_arg_ignore_prior (sibling);

	  /* just one node from node and sibling contains the PRIOR -> do nothing, they are not comparable */
	  if ((PT_IS_EXPR_WITH_PRIOR_ARG (node) && !PT_IS_EXPR_WITH_PRIOR_ARG (sibling))
	      || (!PT_IS_EXPR_WITH_PRIOR_ARG (node) && PT_IS_EXPR_WITH_PRIOR_ARG (sibling)))
	    {
	      continue;
	    }

	  if (pt_check_path_eq (parser, node_prior, sibling_prior) == 0
	      || pt_check_path_eq (parser, node_prior, sibling->info.expr.arg2) == 0)
	    {
	      if (sibling->info.expr.op != PT_IS_NULL && sibling->info.expr.op != PT_IS_NOT_NULL
		  && sibling->info.expr.op != PT_NULLSAFE_EQ && qo_check_nullable_op (sibling))
		{
		  /* a NOT IN (subquery), a <> ALL (subquery), a IS NOT TRUE, ... can be TRUE for a NULL 'a', so they
		   * say nothing about 'a IS NULL' or 'a IS NOT NULL'. */
		  continue;
		}

	      found = true;
	      break;
	    }
	}

      if (found)
	{
	  int truefalse;

	  if (sibling->info.expr.op == PT_IS_NULL || sibling->info.expr.op == PT_IS_NOT_NULL)
	    {
	      /* a IS NULL(IS NOT NULL) AND a IS NULL(IS NOT NULL) case */
	      truefalse = (node->info.expr.op == sibling->info.expr.op);
	    }
	  else if (sibling->info.expr.op == PT_NULLSAFE_EQ)
	    {
	      if (PT_IS_NULL_NODE (sibling->info.expr.arg1) || PT_IS_NULL_NODE (sibling->info.expr.arg2))
		{
		  /* a IS NULL(IS NOT NULL) AND a <=> NULL case */
		  truefalse = (node->info.expr.op == PT_IS_NULL);
		}
	      else
		{
		  /* a IS NULL(IS NOT NULL) AND a <=> expr(except NULL) case */

		  /* We may optimize (a is null and a <=> expr) as (a is null and expr is null), (a is not null and a
		   * <=> expr) as (a = expr) in the near future. */
		  break;
		}
	    }
	  else
	    {
	      /* a IS NULL(IS NOT NULL) AND a < 10 case */
	      truefalse = (node->info.expr.op == PT_IS_NOT_NULL);
	    }

	  db_make_int (&value, truefalse);
	}
      else
	{
	  spec = NULL;
	  if (PT_IS_EXPR_NODE_WITH_OPERATOR (node_prior, PT_CAST))
	    {
	      node_prior = node_prior->info.expr.arg1;
	    }
	  else
	    {
	      node_prior = pt_get_end_path_node (node_prior);
	    }

	  if (PT_IS_NAME_NODE (node_prior))
	    {
	      spec = pt_find_entity (parser, from, node_prior->info.name.spec_id);
	    }

	  if (node->info.expr.op == PT_IS_NOT_NULL && spec && !mq_is_outer_join_spec (parser, spec)
	      && pt_check_not_null_constraint (parser, from, node_prior))
	    {
	      db_make_int (&value, true);
	    }
	  else
	    {
	      prev = prev ? prev->next : node;
	      continue;
	    }
	}

      fold = pt_dbval_to_value (parser, &value);
      if (fold == NULL)
	{
	  return;
	}

      fold->type_enum = node->type_enum;
      fold->info.value.location = node->info.expr.location;
      pr_clear_value (&value);
      /* replace IS NULL/IS NOT NULL node with newly created VALUE node */
      if (prev)
	{
	  prev->next = fold;
	}
      else
	{
	  *wherep = fold;
	}
      fold->next = node->next;
      node->next = NULL;
      /* node->or_next == NULL */
      parser_free_tree (parser, node);
      node = fold->next;

      prev = prev ? prev->next : node;
    }
}

/*
 * qo_collect_comp_pair_bound_spec () - collect the specs a bound of a comparison term reads
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out): QO_COMP_PAIR_BOUND_INFO
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_collect_comp_pair_bound_spec (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_COMP_PAIR_BOUND_INFO *info = (QO_COMP_PAIR_BOUND_INFO *) arg;
  int i;

  *continue_walk = PT_CONTINUE_WALK;

  switch (node->node_type)
    {
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
    case PT_DOT_:
    case PT_METHOD_CALL:
      info->give_up = true;
      break;

    case PT_EXPR:
      if (node->info.expr.op == PT_PRIOR || node->info.expr.op == PT_NEXT_VALUE
	  || node->info.expr.op == PT_CURRENT_VALUE || node->info.expr.op == PT_CURRENT_VALUE_BY_OID)
	{
	  info->give_up = true;
	}
      break;

    case PT_NAME:
      *continue_walk = PT_LIST_WALK;
      if (node->info.name.spec_id == 0)
	{
	  /* not a column of a spec */
	  break;
	}
      if (node->info.name.spec_id == info->col_spec_id)
	{
	  /* the bound reads the row the column is on */
	  info->give_up = true;
	  break;
	}
      for (i = 0; i < info->spec_cnt; i++)
	{
	  if (info->spec_ids[i] == node->info.name.spec_id)
	    {
	      break;
	    }
	}
      if (i == info->spec_cnt)
	{
	  if (info->spec_cnt == QO_COMP_PAIR_BOUND_MAX_SPECS)
	    {
	      info->give_up = true;
	      break;
	    }
	  info->spec_ids[info->spec_cnt++] = node->info.name.spec_id;
	}
      break;

    default:
      break;
    }

  if (info->give_up)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * qo_get_comp_pair_bound_spec () - can the bound be one end of a range on the column, and which specs does it read?
 *   return: true if the bound is an expression of other specs' columns that an index scan can take as a key bound
 *   parser(in):
 *   col(in): the compared column
 *   bound(in): the operand compared with the column
 *   info(out): the specs the bound reads
 *
 * Note: pt_is_pseudo_const () is the test the planner makes for an indexable term. It accepts any column, so the
 *	 walk rejects a bound that reads the spec of the column itself; it also rejects a subquery, a serial, a
 *	 method call and PRIOR. A bound that reads no spec is a constant, which the caller pairs on its own.
 */
static bool
qo_get_comp_pair_bound_spec (PARSER_CONTEXT * parser, PT_NODE * col, PT_NODE * bound, QO_COMP_PAIR_BOUND_INFO * info)
{
  info->col_spec_id = col->info.name.spec_id;
  info->spec_cnt = 0;
  info->give_up = false;

  if (!pt_is_pseudo_const (bound))
    {
      return false;
    }

  (void) parser_walk_tree (parser, bound, qo_collect_comp_pair_bound_spec, info, NULL, NULL);

  return (!info->give_up && info->spec_cnt > 0);
}

/*
 * qo_string_bound_kind () - the trailing-space rule a string bound is compared by (CBRD-28836)
 *   return: 1 for a fixed-length string (CHAR), compared padded; 2 for a varying one (VARCHAR), compared as it is;
 *	     0 for anything else
 *
 * Note: a CHAR column compared with a CHAR constant ignores trailing spaces, and with a VARCHAR operand counts them.
 *	 Two bounds of different rules have no single order between them, so the range specs that carry them can
 *	 neither be merged nor be joined in one RANGE whose specs the index scan takes as disjoint.
 */
static int
qo_string_bound_kind (PT_TYPE_ENUM type)
{
  switch (type)
    {
    case PT_TYPE_CHAR:
      return 1;
    case PT_TYPE_VARCHAR:
      return 2;
    default:
      return 0;
    }
}

/* are two string bounds of the same column compared by different trailing-space rules (qo_string_bound_kind ())? */
static bool
qo_string_bounds_mixed (int kind1, int kind2)
{
  return kind1 != 0 && kind2 != 0 && kind1 != kind2;
}

/* the type of the bound a comparison term brings into a RANGE (the lower one of a BETWEEN) */
static PT_TYPE_ENUM
qo_range_term_bound_type (PT_NODE * term)
{
  PT_NODE *rhs = term->info.expr.arg2;

  if (rhs == NULL)
    {
      return PT_TYPE_NONE;
    }
  if (term->info.expr.op == PT_BETWEEN && rhs->node_type == PT_EXPR)
    {
      rhs = rhs->info.expr.arg1;
    }
  return rhs != NULL ? rhs->type_enum : PT_TYPE_NONE;
}

/*
 * qo_search_comp_pair_term () -
 *   return:
 *   parser(in):
 *   start(in):
 */
static PT_NODE *
qo_search_comp_pair_term (PARSER_CONTEXT * parser, PT_NODE * start)
{
  PT_NODE *node, *arg2;
  PT_OP_TYPE op_type1, op_type2;
  int find_const, find_attr;
  bool find_expr;
  PT_NODE *arg_prior, *arg_prior_start;
  QO_COMP_PAIR_BOUND_INFO start_info, node_info;
  int i, j;

  arg_prior = arg_prior_start = NULL;

  switch (start->info.expr.op)
    {
    case PT_GE:
    case PT_GT:
      op_type1 = PT_LE;
      op_type2 = PT_LT;
      break;
    case PT_LE:
    case PT_LT:
      op_type1 = PT_GE;
      op_type2 = PT_GT;
      break;
    default:
      return NULL;
    }
  /* skip out unary minus expr */
  arg2 = start->info.expr.arg2;
  while (pt_is_expr_node (arg2) && arg2->info.expr.op == PT_UNARY_MINUS)
    {
      arg2 = arg2->info.expr.arg1;
    }
  find_const = pt_is_const_expr_node (arg2);
  find_attr = (pt_is_attr (start->info.expr.arg2) || pt_is_function_index_expression (start->info.expr.arg2));

  arg_prior_start = start->info.expr.arg1;	/* original value */
  if (arg_prior_start->info.expr.op == PT_PRIOR)
    {
      arg_prior_start = arg_prior_start->info.expr.arg1;
    }

  /* a bound computed from the columns of other specs, such as 'attr >= substr (B.b, 1, 3)' */
  find_expr = (!find_const && arg_prior_start->node_type == PT_NAME
	       && qo_get_comp_pair_bound_spec (parser, arg_prior_start, start->info.expr.arg2, &start_info));

  /* search CNF list */
  for (node = start; node; node = node->next)
    {
      if (node->node_type != PT_EXPR || node->or_next != NULL)
	{
	  /* neither expression node nor one predicate term */
	  continue;
	}

      if (node->info.expr.location != start->info.expr.location)
	{
	  continue;
	}

      arg_prior = pt_get_first_arg_ignore_prior (node);

      if (node->info.expr.op == op_type1 || node->info.expr.op == op_type2)
	{
	  if (find_const && (pt_is_attr (arg_prior) || pt_is_function_index_expression (arg_prior))
	      && (pt_check_path_eq (parser, arg_prior_start, arg_prior) == 0))
	    {
	      /* skip out unary minus expr */
	      arg2 = node->info.expr.arg2;
	      while (pt_is_expr_node (arg2) && arg2->info.expr.op == PT_UNARY_MINUS)
		{
		  arg2 = arg2->info.expr.arg1;
		}
	      if (pt_is_const_expr_node (arg2)
		  && !qo_string_bounds_mixed (qo_string_bound_kind (qo_range_term_bound_type (start)),
					      qo_string_bound_kind (arg2->type_enum)))
		{
		  /* found 'attr op const' term -- unless one bound is a CHAR and the other a VARCHAR, which have no
		   * order between them (qo_string_bound_kind ()): such a pair is no range */
		  break;
		}
	    }
	  if (find_attr && (pt_is_attr (arg_prior) || pt_is_function_index_expression (arg_prior))
	      && (pt_is_attr (node->info.expr.arg2) || pt_is_function_index_expression (node->info.expr.arg2))
	      && (pt_check_path_eq (parser, arg_prior_start, node->info.expr.arg1) == 0)
	      && (pt_check_class_eq (parser, start->info.expr.arg2, node->info.expr.arg2) == 0))
	    {
	      /* found 'attr op attr' term */
	      break;
	    }
	  if (find_expr && arg_prior->node_type == PT_NAME
	      && (pt_check_path_eq (parser, arg_prior_start, arg_prior) == 0)
	      && qo_get_comp_pair_bound_spec (parser, arg_prior, node->info.expr.arg2, &node_info)
	      && node_info.spec_cnt == start_info.spec_cnt)
	    {
	      /* the pair is one join term; both bounds have to read the same specs to keep it one join edge */
	      for (i = 0; i < start_info.spec_cnt; i++)
		{
		  for (j = 0; j < node_info.spec_cnt; j++)
		    {
		      if (start_info.spec_ids[i] == node_info.spec_ids[j])
			{
			  break;
			}
		    }
		  if (j == node_info.spec_cnt)
		    {
		      break;
		    }
		}
	      if (i == start_info.spec_cnt)
		{
		  /* found 'attr op expr' term */
		  break;
		}
	    }
	}
    }

  return node;
}

/*
 * qo_reduce_comp_pair_terms () - Convert a pair of comparison terms to one
 *			       BETWEEN term
 *   return:
 *   parser(in):
 *   wherep(in): pointer to WHERE
 *
 * Note:
 * 	examples:
 *  	1) where a<=20 and a=>10        -->  where a between 10 and(ge_le) 20
 *  	2) where a<20 and a>10          -->  where a between 10 gt_lt 20
 *  	3) where a<B.b and a>=B.c       -->  where a between B.c ge_lt B.b
 *  	4) where a<f(B.b) and a>=g(B.b) -->  where a between g(B.b) ge_lt f(B.b)
 */
static void
qo_reduce_comp_pair_terms (PARSER_CONTEXT * parser, PT_NODE ** wherep)
{
  PT_NODE *node, *pair, *lower, *upper, *prev, *next, *arg1, *arg2;
  int location;
  DB_VALUE *lower_val, *upper_val;
  DB_VALUE_COMPARE_RESULT cmp;

  /* traverse CNF list */
  for (node = *wherep; node; node = node->next)
    {
      if (node->node_type != PT_EXPR || node->or_next != NULL)
	{
	  /* neither expression node nor one predicate term */
	  continue;
	}

      arg1 = pt_get_first_arg_ignore_prior (node);

      if (!pt_is_attr (arg1) && !pt_is_function_index_expression (arg1))
	{
	  /* LHS is not an attribute */
	  continue;
	}

      switch (node->info.expr.op)
	{
	case PT_GT:
	case PT_GE:
	  lower = node;
	  upper = pair = qo_search_comp_pair_term (parser, node);
	  break;
	case PT_LT:
	case PT_LE:
	  lower = pair = qo_search_comp_pair_term (parser, node);
	  upper = node;
	  break;
	default:
	  /* not comparison term; continue to next node */
	  continue;
	}
      if (!pair)
	{
	  /* there's no pair comparison term having the same attribute */
	  continue;
	}

      if ((PT_IS_EXPR_WITH_PRIOR_ARG (lower) && !PT_IS_EXPR_WITH_PRIOR_ARG (upper))
	  || (!PT_IS_EXPR_WITH_PRIOR_ARG (lower) && PT_IS_EXPR_WITH_PRIOR_ARG (upper)))
	{
	  /* one of the bounds does not contain prior */
	  continue;
	}

      /* the node will be converted to BETWEEN node and the pair node will be converted to the right operand(arg2) of
       * BETWEEN node denoting the range of BETWEEN such as BETWEEN_GE_LE, BETWEEN_GE_LT, BETWEEN_GT_LE, and
       * BETWEEN_GT_LT */

      /* make the pair node to the right operand of BETWEEN node */
      if (pt_comp_to_between_op (lower->info.expr.op, upper->info.expr.op, PT_REDUCE_COMP_PAIR_TERMS,
				 &pair->info.expr.op) != 0)
	{
	  /* cannot be occurred but something wrong */
	  continue;
	}
      parser_free_tree (parser, pair->info.expr.arg1);
      pair->info.expr.arg1 = lower->info.expr.arg2;
      pair->info.expr.arg2 = upper->info.expr.arg2;
      /* should set pair->info.expr.arg1 before pair->info.expr.arg2 */
      /* make the node to BETWEEN node */
      node->info.expr.op = PT_BETWEEN;
      /* revert BETWEEN_GE_LE to BETWEEN_AND */
      if (pair->info.expr.op == PT_BETWEEN_GE_LE)
	{
	  pair->info.expr.op = PT_BETWEEN_AND;
	}
      node->info.expr.arg2 = pair;

      /* adjust linked list */
      for (prev = node; prev->next != pair; prev = prev->next)
	;
      prev->next = pair->next;
      pair->next = NULL;

      /* check if the between range is valid */
      arg2 = node->info.expr.arg2;

      lower = arg2->info.expr.arg1;
      upper = arg2->info.expr.arg2;
      if (pt_is_const_not_hostvar (lower) && pt_is_const_not_hostvar (upper))
	{
	  lower_val = pt_value_to_db (parser, lower);
	  upper_val = pt_value_to_db (parser, upper);
	  cmp = (DB_VALUE_COMPARE_RESULT) db_value_compare (lower_val, upper_val);
	  if (cmp == DB_GT
	      || (cmp == DB_EQ
		  && (arg2->info.expr.op == PT_BETWEEN_GE_LT || arg2->info.expr.op == PT_BETWEEN_GT_LE
		      || arg2->info.expr.op == PT_BETWEEN_GT_LT)))
	    {
	      /* lower bound is greater than upper bound */

	      location = node->info.expr.location;	/* save location */

	      if (location == 0)
		{
		  /* empty conjuctive make whole condition always false */
		  /* NOTICE: that is valid only when we handle one predicate terms in this function */
		  parser_free_tree (parser, *wherep);

		  /* make a single false node */
		  node = parser_new_node (parser, PT_VALUE);
		  if (node == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return;
		    }

		  node->type_enum = PT_TYPE_LOGICAL;
		  node->info.value.data_value.i = 0;
		  node->info.value.location = location;
		  (void) pt_value_to_db (parser, node);
		  *wherep = node;
		}
	      else
		{
		  /* empty conjunctive is outer join ON condition. remove all nodes which have same location number */
		  prev = NULL;
		  node = *wherep;
		  while (node)
		    {
		      if ((node->node_type == PT_EXPR && node->info.expr.location == location)
			  || (node->node_type == PT_VALUE && node->info.value.location == location))
			{
			  next = node->next;
			  node->next = NULL;
			  parser_free_tree (parser, node);
			  if (prev)
			    {
			      prev->next = next;
			    }
			  else
			    {
			      *wherep = next;
			    }
			  node = next;
			}
		      else
			{
			  prev = node;
			  node = node->next;
			}
		    }

		  /* make a single false node and append it to WHERE list */
		  node = parser_new_node (parser, PT_VALUE);
		  if (node == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return;
		    }

		  node->type_enum = PT_TYPE_LOGICAL;
		  node->info.value.data_value.i = 0;
		  node->info.value.location = location;
		  (void) pt_value_to_db (parser, node);
		  node->next = *wherep;
		  *wherep = node;
		}

	      return;
	    }
	}
    }
}

/*
 * qo_find_like_rewrite_bound () -
 * return: the lower or upper bound for the LIKE query rewrite (depending on
 *         the value of the compute_lower_bound parameter), NULL on error.
 *         See qo_rewrite_one_like_term for details.
 *  parser(in):
 *  pattern(in): the pattern tree node
 *  pattern_str(in): a DB_VALUE of the string in the pattern argument
 *  has_escape_char(in): whether the LIKE pattern can use an escape character
 *  escape_str(in):if has_escape_char is true this is the escaping character
 *                 used in the pattern, otherwise the parameter has no
 *                 meaning and should have the value NULL
 *  compute_lower_bound(in): whether to compute the lower or the upper bound
 *  last_safe_logical_pos(in): the value returned by a
 *                             db_get_info_for_like_optimization call
 */
static PT_NODE *
qo_find_like_rewrite_bound (PARSER_CONTEXT * const parser, PT_NODE * const pattern, DB_VALUE * const pattern_str,
			    const bool has_escape_char, const char *escape_str, const bool compute_lower_bound,
			    const int last_safe_logical_pos)
{
  int error_code = NO_ERROR;
  PT_NODE *bound;
  DB_VALUE tmp_result;

  db_make_null (&tmp_result);

  assert (parser != NULL);
  if (parser == NULL)
    {
      return NULL;
    }

  assert (has_escape_char ^ (escape_str == NULL));

  bound = parser_new_node (parser, PT_VALUE);
  if (bound == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }

  error_code =
    db_get_like_optimization_bounds (pattern_str, &tmp_result, has_escape_char, escape_str, compute_lower_bound,
				     last_safe_logical_pos);
  if (error_code != NO_ERROR)
    {
      PT_INTERNAL_ERROR (parser, "db_get_like_optimization_bounds");
      goto error_exit;
    }

  bound->type_enum = pattern->type_enum;
  if (pattern->data_type != NULL)
    {
      bound->data_type = parser_copy_tree (parser, pattern->data_type);
    }
  bound->info.value.data_value.str =
    pt_append_bytes (parser, NULL, db_get_string (&tmp_result), db_get_string_size (&tmp_result));
  PT_NODE_PRINT_VALUE_TO_TEXT (parser, bound);
  (void) pt_value_to_db (parser, bound);

  assert (bound->info.value.db_value_is_initialized);
  assert (PT_HAS_COLLATION (pattern->type_enum));

  db_string_put_cs_and_collation (&(bound->info.value.db_value), db_get_string_codeset (&tmp_result),
				  db_get_string_collation (&tmp_result));

  db_value_clear (&tmp_result);
  return bound;

error_exit:
  if (bound != NULL)
    {
      parser_free_tree (parser, bound);
    }

  db_value_clear (&tmp_result);
  return NULL;
}

/*
 * qo_rewrite_one_like_term () - Convert a leftmost LIKE term to a BETWEEN
 *			         (GE_LT) term to increase the chance of using
 *                               an index.
 *   parser(in):
 *   like(in):
 *   pattern(in):
 *   escape(in):
 *   perform_generic_rewrite(out): true if this function did not perform a
 *                                 rewrite, but the expression will benefit
 *                                 from the more generic rewrite performed by
 *                                 qo_rewrite_like_for_index_scan
 *
 * Note: See the notes of the db_get_info_for_like_optimization function for
 *       details on what rewrites can be performed.
 *       This function will only be applied to pattern values known at
 *       compile-time. It will only perform a rewrite if the LIKE predicate
 *       can be fully expressed with other predicates (cases 1, 2 and 3.2
 *       described in db_get_info_for_like_optimization).
 *       If this function cannot perform the above rewrites, but the rewrite
 *       of form 3.1 would benefit from an index scan
 */
static void
qo_rewrite_one_like_term (PARSER_CONTEXT * const parser, PT_NODE * const like, PT_NODE * const pattern,
			  PT_NODE * const escape, bool * const perform_generic_rewrite)
{
  int error_code = NO_ERROR;
  bool has_escape_char = false;
  const char *escape_str = NULL;
  const char *pattern_str = NULL;
  int pattern_size = 0;
  int pattern_length = 0;
  bool uses_escaping = false;
  int num_logical_chars = 0;
  int last_safe_logical_pos = 0;
  int num_match_many = 0;
  int num_match_one = 0;
  DB_VALUE compressed_pattern;
  int collation_id;
  INTL_CODESET codeset;
  PT_COLL_INFER coll_infer;

  db_make_null (&compressed_pattern);

  *perform_generic_rewrite = false;

  assert (pattern != NULL && parser != NULL);
  if (pattern == NULL || parser == NULL)
    {
      return;
    }

  assert (TP_IS_CHAR_TYPE (DB_VALUE_DOMAIN_TYPE (&pattern->info.value.db_value)));

  collation_id = db_get_string_collation (&pattern->info.value.db_value);
  codeset = db_get_string_codeset (&pattern->info.value.db_value);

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
	  intl_char_count ((unsigned char *) escape_str, escape->info.value.data_value.str->length, codeset,
			   &esc_char_len);
	  if (esc_char_len != 1)
	    {
	      PT_ERRORm (parser, escape, MSGCAT_SET_ERROR, -(ER_QSTR_INVALID_ESCAPE_SEQUENCE));
	      goto error_exit;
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

  error_code =
    db_compress_like_pattern (&pattern->info.value.db_value, &compressed_pattern, has_escape_char, escape_str);
  if (error_code != NO_ERROR)
    {
      PT_INTERNAL_ERROR (parser, "db_compress_like_pattern");
      goto error_exit;
    }

  pattern->info.value.data_value.str =
    pt_append_bytes (parser, NULL, db_get_string (&compressed_pattern), db_get_string_size (&compressed_pattern));
  pattern_str = (char *) pattern->info.value.data_value.str->bytes;
  pattern_size = pattern->info.value.data_value.str->length;
  intl_char_count ((unsigned char *) pattern_str, pattern_size, codeset, &pattern_length);
  PT_NODE_PRINT_VALUE_TO_TEXT (parser, pattern);

  error_code =
    db_get_info_for_like_optimization (&compressed_pattern, has_escape_char, escape_str, &num_logical_chars,
				       &last_safe_logical_pos, &num_match_many, &num_match_one);
  if (error_code != NO_ERROR)
    {
      PT_INTERNAL_ERROR (parser, "db_get_info_for_like_optimization");
      goto error_exit;
    }

  assert (pattern_length >= num_logical_chars);
  uses_escaping = (num_logical_chars != pattern_length);

  if (num_match_many == 0 && num_match_one == 0)
    {
      /* The pattern does not contain wildcards. */

      if (uses_escaping)
	{
	  /* TODO also support this scenario by eliminating the no longer needed escape characters. When this is
	   * implemented, we will no longer need to perform the generic rewrite. Rewriting to PT_EQ will result in
	   * faster execution, so this specific rewrite is preferable. */
	  *perform_generic_rewrite = true;
	  goto fast_exit;
	}

      if (pattern_length > 0 && pattern_str[pattern_size - 1] == ' ')
	{
	  /* If the rightmost character in the pattern is a space we cannot rewrite this term. */
	  /* TODO It is not clear why this case is not handled. Clarify this issue and improve the comment. It is
	   * possible that the index ordering of strings with trailing spaces is inconsistent with LIKE comparison
	   * semantics. Another issue is that the successor of the space character should be the character with the
	   * code 1 (as space is sorted before any other character) and character code 1 is (incorrectly) used as a
	   * dummy escape character in qstr_eval_like when there is no other escape character given. */
	  if (last_safe_logical_pos >= 0)
	    {
	      /* We can perform the generic rewrite as the string contains non-space characters. */
	      *perform_generic_rewrite = true;
	    }

	  /* the escape stays: qo_rewrite_like_for_index_scan () reads it */
	  goto fast_exit;
	}

      if ((pt_get_collation_info (like->info.expr.arg1, &coll_infer) && coll_infer.codeset == INTL_CODESET_BINARY)
	  || ((like->info.expr.arg1->type_enum != PT_TYPE_CHAR || pattern->type_enum != PT_TYPE_CHAR)
	      && !prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE)))
	{
	  /* LIKE lets the compared string end in spaces past the pattern (qstr_eval_like ()), but "=" ignores them
	   * only between two CHAR (CBRD-23731): v LIKE 'ab' is not v = 'ab' on a VARCHAR, nor c LIKE 'a' || 'b' on a
	   * CHAR.  A binary CHAR is padded with zero bytes, not spaces, and "=" ignores trailing zero bytes whatever
	   * ignore_trailing_space is (lang_fastcmp_binary ()) while LIKE does not.
	   * Keep LIKE, with the generic rewrite for an index scan */
	  if (last_safe_logical_pos >= 0)
	    {
	      *perform_generic_rewrite = true;
	    }
	  goto fast_exit;
	}

      if (escape != NULL)
	{
	  pt_free_escape_char (parser, like, pattern, escape);
	}

      /* Rewrite this term as equal predicate. */
      like->info.expr.op = PT_EQ;
      goto fast_exit;
    }

  if (pattern_length == 1 && num_match_many == 1)
    {
      /* LIKE '%' predicate that matches any non-null string. */
      assert (num_logical_chars == 1);
      assert (pattern_str[0] == LIKE_WILDCARD_MATCH_MANY && pattern_str[1] == 0);

      /* We change the node to a IS NOT NULL node. */
      parser_free_tree (parser, like->info.expr.arg2);
      like->info.expr.arg2 = NULL;
      like->info.expr.op = PT_IS_NOT_NULL;
      goto fast_exit;
    }

  if (num_match_many == 1 && num_match_one == 0 && last_safe_logical_pos >= 0
      && last_safe_logical_pos == num_logical_chars - 2)
    {
      PT_NODE *lower = NULL;
      PT_NODE *upper = NULL;
      PT_NODE *between_and = NULL;

      assert (pattern_length >= 2 && pattern_str[pattern_size - 1] == LIKE_WILDCARD_MATCH_MANY);

      /* do not rewrite for collations with LIKE disabled optimization */
      if (!(lang_get_collation (collation_id)->options.allow_like_rewrite))
	{
	  *perform_generic_rewrite = true;
	  goto fast_exit;
	}

      between_and = pt_expression_2 (parser, PT_BETWEEN_GE_LT, NULL, NULL);
      if (between_and == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  goto error_exit;
	}

      between_and->type_enum = PT_TYPE_LOGICAL;
      between_and->info.expr.location = like->info.expr.location;

      lower =
	qo_find_like_rewrite_bound (parser, pattern, &compressed_pattern, has_escape_char, escape_str, true,
				    last_safe_logical_pos);
      if (lower == NULL)
	{
	  parser_free_tree (parser, between_and);
	  between_and = NULL;
	  goto error_exit;
	}

      between_and->info.expr.arg1 = lower;

      upper =
	qo_find_like_rewrite_bound (parser, pattern, &compressed_pattern, has_escape_char, escape_str, false,
				    last_safe_logical_pos);
      if (upper == NULL)
	{
	  parser_free_tree (parser, between_and);
	  between_and = NULL;
	  goto error_exit;
	}

      between_and->info.expr.arg2 = upper;

      /* We replace the LIKE node with a BETWEEN node. */
      like->info.expr.op = PT_BETWEEN;
      parser_free_tree (parser, like->info.expr.arg2);
      like->info.expr.arg2 = between_and;
    }
  else if (last_safe_logical_pos >= 0)
    {
      *perform_generic_rewrite = true;
    }

fast_exit:
  db_value_clear (&compressed_pattern);

  return;

error_exit:
  db_value_clear (&compressed_pattern);

  return;
}

static PT_NODE *
qo_allocate_like_bound_for_index_scan (PARSER_CONTEXT * const parser, PT_NODE * const like, PT_NODE * const pattern,
				       PT_NODE * const escape, const bool allocate_lower_bound)
{
  PT_NODE *bound = NULL;
  PT_NODE *expr_pattern = NULL;
  PT_NODE *expr_escape = NULL;

  bound = pt_expression_2 (parser, allocate_lower_bound ? PT_LIKE_LOWER_BOUND : PT_LIKE_UPPER_BOUND, NULL, NULL);
  if (bound == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }
  bound->info.expr.location = like->info.expr.location;

  /* CBRD-27583: the bound is the VARCHAR the function makes (db_get_like_optimization_bounds), in the pattern's
   * codeset and collation, not a CHAR pattern's CHAR: a key element of a CHAR column keeps its own domain */
  bound->type_enum = pattern->type_enum == PT_TYPE_CHAR ? PT_TYPE_VARCHAR : pattern->type_enum;

  expr_pattern = parser_copy_tree (parser, pattern);
  if (expr_pattern == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }

  bound->info.expr.arg1 = expr_pattern;

  if (prm_get_bool_value (PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER) && escape == NULL)
    {
      assert (!prm_get_bool_value (PRM_ID_NO_BACKSLASH_ESCAPES));
      expr_escape = pt_make_string_value (parser, "\\");
      if (expr_escape == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  goto error_exit;
	}
    }
  else if (escape != NULL)
    {
      if (PT_IS_NULL_NODE (escape))
	{
	  expr_escape = pt_make_string_value (parser, "\\");
	  if (expr_escape == NULL)
	    {
	      PT_INTERNAL_ERROR (parser, "allocate new node");
	      goto error_exit;
	    }
	}
      else
	{
	  expr_escape = parser_copy_tree (parser, escape);
	  if (expr_escape == NULL)
	    {
	      PT_INTERNAL_ERROR (parser, "allocate new node");
	      goto error_exit;
	    }
	}
    }
  else
    {
      expr_escape = NULL;
    }

  bound->info.expr.arg2 = expr_escape;

  /* copy data type */
  assert (bound->data_type == NULL);
  bound->data_type = parser_copy_tree (parser, pattern->data_type);
  if (bound->data_type != NULL)
    {
      bound->data_type->type_enum = bound->type_enum;
    }

  return bound;

error_exit:
  if (bound != NULL)
    {
      parser_free_tree (parser, bound);
    }
  return NULL;
}

/*
 * qo_rewrite_like_for_index_scan ()
 *   parser(in):
 *   like(in):
 *   pattern(in):
 *   escape(in):
 *
 * Note: See the notes of the db_get_info_for_like_optimization function for
 *       details on what rewrites can be performed. This function will always
 *       rewrite to form 3.1.
 */
static PT_NODE *
qo_rewrite_like_for_index_scan (PARSER_CONTEXT * const parser, PT_NODE * like, PT_NODE * const pattern,
				PT_NODE * const escape)
{
  PT_NODE *between = NULL;
  PT_NODE *between_and = NULL;
  PT_NODE *lower = NULL;
  PT_NODE *upper = NULL;
  PT_NODE *match_col = NULL;
  PT_NODE *like_save = NULL;

  between = pt_expression_1 (parser, PT_BETWEEN, NULL);
  if (between == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }

  between->type_enum = PT_TYPE_LOGICAL;
  between->info.expr.location = like->info.expr.location;

  match_col = parser_copy_tree (parser, like->info.expr.arg1);
  if (match_col == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }

  between->info.expr.arg1 = match_col;

  between_and = pt_expression_2 (parser, PT_BETWEEN_GE_LT, NULL, NULL);
  if (between_and == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }

  between->info.expr.arg2 = between_and;

  between_and->type_enum = PT_TYPE_LOGICAL;
  between_and->info.expr.location = like->info.expr.location;

  lower = qo_allocate_like_bound_for_index_scan (parser, like, pattern, escape, true);
  if (lower == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }

  between_and->info.expr.arg1 = lower;

  upper = qo_allocate_like_bound_for_index_scan (parser, like, pattern, escape, false);
  if (upper == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }

  between_and->info.expr.arg2 = upper;

  between->next = like->next;
  like->next = between;

  /* Mark the derived range so row-count aggregation excludes it (subset of the
   * retained LIKE), and mark the LIKE it came from as its origin: qo_iscan_cost ()
   * cancels the range only where that LIKE takes part in the same product, so it has
   * to recognize both ends of the pair. Set before the copy so they are preserved. */
  PT_EXPR_INFO_SET_FLAG (between, PT_EXPR_INFO_LIKE_DERIVED_RANGE);
  PT_EXPR_INFO_SET_FLAG (like, PT_EXPR_INFO_LIKE_HAS_DERIVED_RANGE);

  /* fold range bounds : this will allow auto-parametrization */
  like_save = parser_copy_tree_list (parser, like);
  if (like_save == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto error_exit;
    }

  /* if success, use like_save. Otherwise, keep like. */
  like_save = pt_semantic_type (parser, like_save, NULL);
  if (like_save == NULL || er_errid () != NO_ERROR || pt_has_error (parser))
    {
      like->next = between->next;
      between->next = NULL;

      /* clear error */
      if (er_errid () != NO_ERROR)
	{
	  er_clear ();
	}

      if (pt_has_error (parser))
	{
	  pt_reset_error (parser);
	}
      goto error_exit;
    }

  /* success: use like_save. */
  return like_save;

error_exit:
  if (between != NULL)
    {
      parser_free_tree (parser, between);
      between = NULL;
    }

  if (like_save != NULL)
    {
      parser_free_tree (parser, like_save);
    }

  return like;
}

/*
 * qo_check_like_expression_pre - Checks to see if an expression is safe to
 *                                use in the LIKE rewrite optimization
 *                                performed by qo_rewrite_like_for_index_scan
 *
 *   return:
 *   parser(in):
 *   node(in):
 *   arg(in/out): A pointer to a bool value that represents whether the
 *                expression is safe for the rewrite.
 *   continue_walk(in/out):
 *
 * Note: Expressions are first filtered by the pt_is_pseudo_const function.
 *       However, in addition to what that function considers a "constant"
 *       for index scans, we also include PT_NAME and PT_DOT nodes and query
 *       nodes. Some of them might be pseudo-constant and usable during the
 *       index scan, but since we have no easy way to tell we prefer to
 *       exclude them.
 */
static PT_NODE *
qo_check_like_expression_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *const like_expression_not_safe = (bool *) arg;

  if (node == NULL)
    {
      return node;
    }

  if (PT_IS_QUERY (node) || PT_IS_DOT_NODE (node))
    {
      *like_expression_not_safe = true;
      *continue_walk = PT_STOP_WALK;
      return node;
    }
  else if (PT_IS_NAME_NODE (node) && node->info.name.correlation_level == 0)
    {
      *like_expression_not_safe = true;
      *continue_walk = PT_STOP_WALK;
      return node;
    }

  return node;
}

/*
 * qo_rewrite_like_in_factor () - the in-place LIKE rewrites on the leaves of a factor kept whole
 *   return:
 *   parser(in):
 *   node(in/out): a disjunct or conjunct of the factor
 *
 * Note: qo_rewrite_like_terms () reads the CNF list and the or_next chains, where the distribution
 *	 put every LIKE; the leaves of a factor pt_cnf_where () kept whole hang off arg1/arg2 of its
 *	 OR and AND nodes.  Only the rewrites that replace the LIKE node in place apply to a leaf
 *	 (qo_rewrite_one_like_term ()): col LIKE 'abc' to col = 'abc', col LIKE 'abc%' to a BETWEEN,
 *	 and col LIKE '%' to col IS NOT NULL, whose selectivity is read from the column where the
 *	 LIKE is a guess that made a wider OR estimate fewer rows than its own branch.  The generic
 *	 rewrite adds a term next to the LIKE, which a leaf has no place for.
 */
static void
qo_rewrite_like_in_factor (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *compared_expr, *arg2, *pattern, *escape;
  bool perform_generic_rewrite;

  for (; node != NULL; node = node->or_next)
    {
      if (node->node_type != PT_EXPR)
	{
	  continue;
	}

      if (node->info.expr.op == PT_AND || node->info.expr.op == PT_OR)
	{
	  qo_rewrite_like_in_factor (parser, node->info.expr.arg1);
	  qo_rewrite_like_in_factor (parser, node->info.expr.arg2);
	  continue;
	}

      if (node->info.expr.op != PT_LIKE)
	{
	  continue;
	}

      compared_expr = pt_get_first_arg_ignore_prior (node);
      if (!pt_is_attr (compared_expr) && !qo_is_cast_attr (compared_expr)
	  && !pt_is_function_index_expr (parser, compared_expr, false))
	{
	  continue;
	}

      arg2 = node->info.expr.arg2;
      if (PT_IS_EXPR_NODE_WITH_OPERATOR (arg2, PT_LIKE_ESCAPE))
	{
	  pattern = arg2->info.expr.arg1;
	  escape = arg2->info.expr.arg2;
	}
      else
	{
	  pattern = arg2;
	  escape = NULL;
	}

      if (pt_is_ascii_string_value_node (pattern)
	  && (escape == NULL || PT_IS_NULL_NODE (escape) || pt_is_ascii_string_value_node (escape)))
	{
	  qo_rewrite_one_like_term (parser, node, pattern, escape, &perform_generic_rewrite);
	}
    }
}

/*
 * qo_like_range_is_present () - whether the range derived from a LIKE is already among the terms
 *   return: true when a range derived from this LIKE's column is in cnf_list
 *   parser(in):
 *   cnf_list(in): the terms the LIKE belongs to
 *   like(in): a LIKE term
 *
 * Note: mq_copypush_sargable_terms () pushes the LIKE and the range derived from it in the outer
 *	 query into a derived table as two separate terms (a UNION ALL view member, for example), and
 *	 the rewrite of that query then meets the LIKE again.  Deriving the range a second time puts
 *	 the same range check on every row twice.  The range is not always pushed with the LIKE, so
 *	 the LIKE's mark alone does not tell that it is there; look for it.
 */
static bool
qo_like_range_is_present (PARSER_CONTEXT * parser, PT_NODE * cnf_list, PT_NODE * like)
{
  PT_NODE *term;

  if (!PT_EXPR_INFO_IS_FLAGED (like, PT_EXPR_INFO_LIKE_HAS_DERIVED_RANGE))
    {
      return false;
    }

  for (term = cnf_list; term != NULL; term = term->next)
    {
      if (term->node_type == PT_EXPR && term->or_next == NULL
	  && PT_EXPR_INFO_IS_FLAGED (term, PT_EXPR_INFO_LIKE_DERIVED_RANGE)
	  && pt_check_path_eq (parser, term->info.expr.arg1, like->info.expr.arg1) == 0)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_rewrite_like_terms ()
 *   return:
 *   parser(in):
 *   cnf_list(in):
 */
static void
qo_rewrite_like_terms (PARSER_CONTEXT * parser, PT_NODE ** cnf_list)
{
  bool error_saved = false;
  PT_NODE *cnf_node = NULL;
  /* prev node in list which linked by next pointer. */
  PT_NODE *prev = NULL;
  /* prev node in list which linked by or_next pointer. */
  PT_NODE *or_prev = NULL;

  if (er_errid () != NO_ERROR)
    {
      er_stack_push ();
      error_saved = true;
    }

  for (cnf_node = *cnf_list; cnf_node != NULL; cnf_node = cnf_node->next)
    {
      PT_NODE *crt_expr = NULL;

      if (PT_IS_EXPR_NODE_WITH_OPERATOR (cnf_node, PT_OR) && cnf_node->or_next == NULL)
	{
	  /* a factor kept whole: its LIKEs are leaves of the tree */
	  qo_rewrite_like_in_factor (parser, cnf_node);
	  prev = cnf_node;
	  continue;
	}

      or_prev = NULL;
      for (crt_expr = cnf_node; crt_expr != NULL; crt_expr = crt_expr->or_next)
	{
	  PT_NODE *compared_expr = NULL;
	  PT_NODE *pattern = NULL;
	  PT_NODE *escape = NULL;
	  PT_NODE *arg2 = NULL;
	  bool perform_generic_rewrite = false;
	  PT_TYPE_ENUM pattern_type, escape_type = PT_TYPE_NONE;

	  if (!PT_IS_EXPR_NODE_WITH_OPERATOR (crt_expr, PT_LIKE))
	    {
	      /* TODO Investigate optimizing PT_NOT_LIKE expressions also. */
	      continue;
	    }

	  compared_expr = pt_get_first_arg_ignore_prior (crt_expr);
	  if (!pt_is_attr (compared_expr) && !qo_is_cast_attr (compared_expr)
	      && !pt_is_function_index_expr (parser, compared_expr, false))
	    {
	      /* LHS is not an attribute or an expression supported as function index so it cannot currently have an
	       * index. The transformation could still be useful as it might provide faster execution time in some
	       * scenarios. */
	      continue;
	    }

	  arg2 = crt_expr->info.expr.arg2;
	  if (PT_IS_EXPR_NODE_WITH_OPERATOR (arg2, PT_LIKE_ESCAPE))
	    {
	      /* TODO LIKE handling might be easier if the parser saved the escape sequence in arg3 of the PT_LIKE
	       * node. */
	      pattern = arg2->info.expr.arg1;
	      escape = arg2->info.expr.arg2;
	      assert (escape != NULL);
	    }
	  else
	    {
	      pattern = arg2;
	      escape = NULL;
	    }

	  pattern_type = pattern->type_enum;

	  if (pattern_type == PT_TYPE_MAYBE && pattern->expected_domain)
	    {
	      pattern_type = pt_db_to_type_enum (TP_DOMAIN_TYPE (pattern->expected_domain));
	    }

	  if (escape != NULL)
	    {
	      escape_type = escape->type_enum;
	      if (escape_type == PT_TYPE_MAYBE && escape->expected_domain)
		{
		  escape_type = pt_db_to_type_enum (TP_DOMAIN_TYPE (escape->expected_domain));
		}
	    }

	  if (pt_is_ascii_string_value_node (pattern)
	      && (escape == NULL || PT_IS_NULL_NODE (escape) || pt_is_ascii_string_value_node (escape)))
	    {
	      qo_rewrite_one_like_term (parser, crt_expr, pattern, escape, &perform_generic_rewrite);
	      if (!perform_generic_rewrite)
		{
		  continue;
		}
	    }
	  if (crt_expr == cnf_node && crt_expr->or_next == NULL)
	    {
	      /* The LIKE predicate in CNF is not chained in an OR list, so we can easily split it into several
	       * predicates chained with AND. Supporting the case: col LIKE expr1 OR predicate would make it difficult
	       * to rewrite the query because we need to preserve the CNF. */
	      /* TODO We should check that the column is indexed. Otherwise it might not be worth the effort to do this
	       * rewrite. */
	      if (qo_like_range_is_present (parser, *cnf_list, crt_expr))
		{
		  /* pushed into this query together with its range: the range is already here */
		  continue;
		}
	      if (pt_is_pseudo_const (pattern)
		  && (escape == NULL || PT_IS_NULL_NODE (escape) || pt_is_pseudo_const (escape)))
		{
		  bool like_expression_not_safe = false;

		  (void *) parser_walk_tree (parser, pattern, qo_check_like_expression_pre, &like_expression_not_safe,
					     NULL, NULL);
		  if (like_expression_not_safe)
		    {
		      continue;
		    }
		  (void *) parser_walk_tree (parser, escape, qo_check_like_expression_pre, &like_expression_not_safe,
					     NULL, NULL);
		  if (like_expression_not_safe)
		    {
		      continue;
		    }
		  crt_expr = qo_rewrite_like_for_index_scan (parser, crt_expr, pattern, escape);
		  /* rebuild link list. */
		  if (or_prev != NULL)
		    {
		      or_prev->or_next = crt_expr;
		    }
		  else if (prev != NULL)
		    {
		      /* The first node in cnf_node */
		      prev->next = crt_expr;
		      cnf_node = crt_expr;
		    }
		  else
		    {
		      /* The first node in cnf_list */
		      *cnf_list = crt_expr;
		      cnf_node = crt_expr;
		    }


		}
	    }
	  or_prev = crt_expr;
	}
      prev = cnf_node;
    }

  if (error_saved)
    {
      er_stack_pop ();
    }
}

/*
 * qo_set_value_to_range_list () -
 *   return:
 *   parser(in):
 *   node(in):
 */
static PT_NODE *
qo_set_value_to_range_list (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *set_val, *list, *last, *range;

  list = last = NULL;
  if (node->node_type == PT_VALUE)
    {
      set_val = node->info.value.data_value.set;
    }
  else if (node->node_type == PT_FUNCTION)
    {
      set_val = node->info.function.arg_list;
    }
  else if (node->node_type == PT_NAME && !PT_IS_COLLECTION_TYPE (node->type_enum))
    {
      set_val = node;
    }
  else
    {
      set_val = NULL;
    }

  while (set_val)
    {
      range = parser_new_node (parser, PT_EXPR);
      if (!range)
	goto error;
      range->type_enum = PT_TYPE_LOGICAL;
      range->info.expr.op = PT_BETWEEN_EQ_NA;
      range->info.expr.arg1 = parser_copy_tree (parser, set_val);
      range->info.expr.arg2 = NULL;
      range->info.expr.location = set_val->info.expr.location;
#if defined(CUBRID_DEBUG)
      range->next = NULL;
      range->or_next = NULL;
#endif /* CUBRID_DEBUG */
      if (last)
	{
	  last->or_next = range;
	}
      else
	{
	  list = range;
	}
      last = range;
      set_val = set_val->next;
    }

  return list;

error:
  if (list)
    parser_free_tree (parser, list);
  return NULL;
}


/*
 * qo_convert_to_range_helper () -
 *   return:
 *   parser(in):
 *   node(in):
 */
static void
qo_convert_to_range_helper (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *between_and, *sibling, *last, *prev, *in_arg2;
  PT_OP_TYPE op_type;
  PT_NODE *node_prior = NULL;
  PT_NODE *sibling_prior = NULL;
  int node_kind, sibling_kind;

  assert (PT_IS_EXPR_NODE (node));
  node_prior = pt_get_first_arg_ignore_prior (node);

  assert (node_prior != NULL);
  if (node_prior == NULL)
    {
      return;
    }

  /* before the conversion replaces its RHS */
  node_kind = qo_string_bound_kind (qo_range_term_bound_type (node));

  /* convert the given node to RANGE node */

  /* construct BETWEEN_AND node as arg2(RHS) of RANGE node */
  op_type = node->info.expr.op;
  switch (op_type)
    {
    case PT_EQ:
      between_and = parser_new_node (parser, PT_EXPR);
      if (!between_and)
	{
	  return;		/* error; stop converting */
	}
      between_and->type_enum = PT_TYPE_LOGICAL;
      between_and->info.expr.op = PT_BETWEEN_EQ_NA;
      between_and->info.expr.arg1 = node->info.expr.arg2;
      between_and->info.expr.arg2 = NULL;
      between_and->info.expr.location = node->info.expr.location;
#if defined(CUBRID_DEBUG)
      between_and->next = NULL;
      between_and->or_next = NULL;
#endif /* CUBRID_DEBUG */
      break;
    case PT_GT:
    case PT_GE:
    case PT_LT:
    case PT_LE:
      between_and = parser_new_node (parser, PT_EXPR);
      if (!between_and)
	{
	  return;		/* error; stop converting */
	}
      between_and->type_enum = PT_TYPE_LOGICAL;
      if (op_type == PT_GT)
	{
	  between_and->info.expr.op = PT_BETWEEN_GT_INF;
	}
      else if (op_type == PT_GE)
	{
	  between_and->info.expr.op = PT_BETWEEN_GE_INF;
	}
      else if (op_type == PT_LT)
	{
	  between_and->info.expr.op = PT_BETWEEN_INF_LT;
	}
      else
	{
	  between_and->info.expr.op = PT_BETWEEN_INF_LE;
	}

      between_and->info.expr.arg1 = node->info.expr.arg2;
      between_and->info.expr.arg2 = NULL;
      between_and->info.expr.location = node->info.expr.location;
#if defined(CUBRID_DEBUG)
      between_and->next = NULL;
      between_and->or_next = NULL;
#endif
      break;
    case PT_BETWEEN:
      between_and = node->info.expr.arg2;
      assert (between_and->node_type == PT_EXPR);
      /* replace PT_BETWEEN_AND with PT_BETWEEN_GE_LE */
      if (between_and->info.expr.op == PT_BETWEEN_AND)
	{
	  between_and->info.expr.op = PT_BETWEEN_GE_LE;
	}
      break;
    case PT_IS_IN:
      in_arg2 = node->info.expr.arg2;
      if (PT_IS_COLLECTION_TYPE (node->type_enum) || PT_IS_QUERY_NODE_TYPE (in_arg2->node_type)
	  || !PT_IS_COLLECTION_TYPE (in_arg2->type_enum))
	{
	  /* subquery cannot be converted to RANGE */
	  return;
	}
      between_and = qo_set_value_to_range_list (parser, in_arg2);
      if (!between_and)
	{
	  return;		/* error; stop converting */
	}
      /* free the converted set value node, which is the operand of IN */
      parser_free_tree (parser, in_arg2);
      break;
    case PT_RANGE:
      /* already converted. do nothing */
      return;
    default:
      /* unsupported operator; only PT_EQ, PT_GT, PT_GE, PT_LT, PT_LE, and PT_BETWEEN can be converted to RANGE */
      return;			/* error; stop converting */
    }
#if 0
  between_and->next = between_and->or_next = NULL;
#endif
  /* change the node to RANGE */
  node->info.expr.op = PT_RANGE;
  node->info.expr.arg2 = last = between_and;
  while (last->or_next)
    {
      last = last->or_next;
    }


  /* link all nodes in the list whose LHS is the same attribute with the RANGE node */

  /* search DNF list from the next to the node and keep track of the pointer to previous node */
  prev = node;
  while ((sibling = prev->or_next))
    {
      if (sibling->node_type != PT_EXPR)
	{
	  /* sibling is not an expression node */
	  prev = prev->or_next;
	  continue;
	}

      sibling_prior = pt_get_first_arg_ignore_prior (sibling);
      if (PT_IS_EXPR_WITH_PRIOR_ARG (sibling))
	{
	  if (!PT_IS_EXPR_WITH_PRIOR_ARG (node))
	    {
	      /* sibling has prior, node hasn't */
	      prev = prev->or_next;
	      continue;
	    }
	}
      else
	{
	  if (PT_IS_EXPR_WITH_PRIOR_ARG (node))
	    {
	      /* sibling hasn't prior, node has */
	      prev = prev->or_next;
	      continue;
	    }
	}
      /* if node had prior check that sibling also contains prior and vice-versa */

      if (!pt_is_attr (sibling_prior) && !pt_is_function_index_expression (sibling_prior)
	  && !pt_is_instnum (sibling_prior))
	{
	  /* LHS is not an attribute */
	  prev = prev->or_next;
	  continue;
	}

      if (node_prior->node_type != sibling_prior->node_type)
	{
	  prev = prev->or_next;
	  continue;
	}

      if ((pt_is_attr (node_prior) || pt_is_function_index_expression (node_prior))
	  && (pt_is_attr (sibling_prior) || pt_is_function_index_expression (sibling_prior))
	  && pt_check_path_eq (parser, node_prior, sibling_prior))
	{
	  /* pt_check_path_eq() return non-zero if two are different */
	  prev = prev->or_next;
	  continue;
	}

      if ((pt_is_instnum (node_prior) && !pt_is_instnum (sibling_prior))
	  || (!pt_is_instnum (node_prior) && pt_is_instnum (sibling_prior)))
	{
	  prev = prev->or_next;
	  continue;
	}

      /* found a node of the same attribute */

      sibling_kind = qo_string_bound_kind (qo_range_term_bound_type (sibling));
      if (qo_string_bounds_mixed (node_kind, sibling_kind))
	{
	  /* a CHAR bound and a VARCHAR bound of the same column: no order between them (qo_string_bound_kind ()) */
	  prev = prev->or_next;
	  continue;
	}

      /* construct BETWEEN_AND node as the tail of RANGE node's range list */
      op_type = sibling->info.expr.op;
      switch (op_type)
	{
	case PT_EQ:
	  between_and = parser_new_node (parser, PT_EXPR);
	  if (!between_and)
	    {
	      return;		/* error; stop converting */
	    }
	  between_and->type_enum = PT_TYPE_LOGICAL;
	  between_and->info.expr.op = PT_BETWEEN_EQ_NA;
	  between_and->info.expr.arg1 = sibling->info.expr.arg2;
	  between_and->info.expr.arg2 = NULL;
	  between_and->info.expr.location = sibling->info.expr.location;
#if defined(CUBRID_DEBUG)
	  between_and->next = NULL;
	  between_and->or_next = NULL;
#endif /* CUBRID_DEBUG */
	  break;
	case PT_GT:
	case PT_GE:
	case PT_LT:
	case PT_LE:
	  between_and = parser_new_node (parser, PT_EXPR);
	  if (!between_and)
	    {
	      return;		/* error; stop converting */
	    }
	  between_and->type_enum = PT_TYPE_LOGICAL;
	  if (op_type == PT_GT)
	    {
	      between_and->info.expr.op = PT_BETWEEN_GT_INF;
	    }
	  else if (op_type == PT_GE)
	    {
	      between_and->info.expr.op = PT_BETWEEN_GE_INF;
	    }
	  else if (op_type == PT_LT)
	    {
	      between_and->info.expr.op = PT_BETWEEN_INF_LT;
	    }
	  else
	    {
	      between_and->info.expr.op = PT_BETWEEN_INF_LE;
	    }
	  between_and->info.expr.arg1 = sibling->info.expr.arg2;
	  between_and->info.expr.arg2 = NULL;
	  between_and->info.expr.location = sibling->info.expr.location;
#if defined(CUBRID_DEBUG)
	  between_and->next = NULL;
	  between_and->or_next = NULL;
#endif
	  break;
	case PT_BETWEEN:
	  between_and = sibling->info.expr.arg2;
	  assert (between_and->node_type == PT_EXPR);
	  /* replace PT_BETWEEN_AND with PT_BETWEEN_GE_LE */
	  if (between_and->info.expr.op == PT_BETWEEN_AND)
	    {
	      between_and->info.expr.op = PT_BETWEEN_GE_LE;
	    }
	  break;
	case PT_IS_IN:
	  in_arg2 = sibling->info.expr.arg2;
	  if (PT_IS_COLLECTION_TYPE (sibling->type_enum) || PT_IS_QUERY_NODE_TYPE (in_arg2->node_type)
	      || !PT_IS_COLLECTION_TYPE (in_arg2->type_enum))
	    {
	      /* subquery cannot be converted to RANGE */
	      prev = prev->or_next;
	      continue;
	    }
	  between_and = qo_set_value_to_range_list (parser, in_arg2);
	  if (!between_and)
	    {
	      prev = prev->or_next;
	      continue;
	    }
	  /* free the converted set value node, which is the operand of IN */
	  parser_free_tree (parser, in_arg2);
	  break;
	default:
	  /* unsupported operator; continue to next node */
	  prev = prev->or_next;
	  continue;
	}			/* switch (op_type) */
#if 0
      between_and->next = between_and->or_next = NULL;
#endif
      /* append to the range list */
      last->or_next = between_and;
      last = between_and;
      while (last->or_next)
	{
	  last = last->or_next;
	}

      /* delete the node and its arg1(LHS), and adjust linked list */
      prev->or_next = sibling->or_next;
      sibling->next = sibling->or_next = NULL;
      sibling->info.expr.arg2 = NULL;	/* parser_free_tree() will handle 'arg1' */
      parser_free_tree (parser, sibling);
    }
}

/*
 * qo_compare_dbvalue_with_optype () - compare two DB_VALUEs specified
 *					by range operator
 *   return:
 *   val1(in):
 *   op1(in):
 *   val2(in):
 *   op2(in):
 */
static COMP_DBVALUE_WITH_OPTYPE_RESULT
qo_compare_dbvalue_with_optype (DB_VALUE * val1, PT_OP_TYPE op1, DB_VALUE * val2, PT_OP_TYPE op2)
{
  DB_VALUE_COMPARE_RESULT rc;

  switch (op1)
    {
    case PT_EQ:
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:
    case PT_GT_INF:
    case PT_LT_INF:
      break;
    default:
      return CompResultError;
    }
  switch (op2)
    {
    case PT_EQ:
    case PT_GE:
    case PT_GT:
    case PT_LT:
    case PT_LE:
    case PT_GT_INF:
    case PT_LT_INF:
      break;
    default:
      return CompResultError;
    }

  if (op1 == PT_GT_INF)		/* val1 is -INF */
    {
      return (op1 == op2) ? CompResultEqual : CompResultLess;
    }
  if (op1 == PT_LT_INF)		/* val1 is +INF */
    {
      return (op1 == op2) ? CompResultEqual : CompResultGreater;
    }
  if (op2 == PT_GT_INF)		/* val2 is -INF */
    {
      return (op2 == op1) ? CompResultEqual : CompResultGreater;
    }
  if (op2 == PT_LT_INF)		/* va2 is +INF */
    {
      return (op2 == op1) ? CompResultEqual : CompResultLess;
    }

  {
    const int kind1 = qo_string_bound_kind (pt_db_to_type_enum (DB_VALUE_TYPE (val1)));
    const int kind2 = qo_string_bound_kind (pt_db_to_type_enum (DB_VALUE_TYPE (val2)));

    if (qo_string_bounds_mixed (kind1, kind2))
      {
	/* a CHAR bound and a VARCHAR bound: one ignores trailing spaces, the other counts them, so neither order is
	 * right for both (qo_string_bound_kind ()) -- the caller leaves the two range specs as they are */
	return CompResultError;
      }
  }

  rc = tp_value_compare (val1, val2, 1, 1);
  if (rc == DB_EQ)
    {
      /* (val1, op1) == (val2, op2) */
      if (op1 == op2)
	{
	  return CompResultEqual;
	}
      if (op1 == PT_EQ || op1 == PT_GE || op1 == PT_LE)
	{
	  if (op2 == PT_EQ || op2 == PT_GE || op2 == PT_LE)
	    {
	      return CompResultEqual;
	    }
	  return (op2 == PT_GT) ? CompResultLessAdj : CompResultGreaterAdj;
	}
      if (op1 == PT_GT)
	{
	  if (op2 == PT_EQ || op2 == PT_GE || op2 == PT_LE)
	    {
	      return CompResultGreaterAdj;
	    }
	  return (op2 == PT_LT) ? CompResultGreater : CompResultEqual;
	}
      if (op1 == PT_LT)
	{
	  if (op2 == PT_EQ || op2 == PT_GE || op2 == PT_LE)
	    {
	      return CompResultLessAdj;
	    }
	  return (op2 == PT_GT) ? CompResultLess : CompResultEqual;
	}
    }
  else if (rc == DB_LT)
    {
      /* (val1, op1) < (val2, op2) */
      return CompResultLess;
    }
  else if (rc == DB_GT)
    {
      /* (val1, op1) > (val2, op2) */
      return CompResultGreater;
    }

  /* tp_value_compare() returned error? */
  return CompResultError;
}

/*
 * qo_range_has_null_bound () - check if a bound of a range spec is a NULL value
 *   return: true if the lower or the upper bound is a NULL value
 *   lv(in): lower bound value, NULL for -INF
 *   uv(in): upper bound value, NULL for +INF
 *
 * Note: a range with a NULL bound is UNKNOWN for every row. Its NULL must not be compared as the smallest value,
 *       or the range absorbs or bounds the other range specs.
 */
static bool
qo_range_has_null_bound (DB_VALUE * lv, DB_VALUE * uv)
{
  return (lv != NULL && DB_IS_NULL (lv)) || (uv != NULL && DB_IS_NULL (uv));
}

/*
 * qo_range_optype_rank () -
 *   return:
 *   op(in):
 * description:
 *   a, x = 1
 *   b, x < 1
 *   c, x <= 1
 *  apparently, the rank: a < b < c
 */
static int
qo_range_optype_rank (PT_OP_TYPE op)
{
  switch (op)
    {
    case PT_EQ:
      return 1;
    case PT_GT:
    case PT_LT:
      return 2;
    case PT_GE:
    case PT_LE:
      return 3;
    case PT_GT_INF:
    case PT_LT_INF:
      return 4;
    default:
      assert (false);
      return 1;
    }
  return 1;
}

/*
 * qo_merge_range_helper () -
 *   return: valid, always false or always true
 *   parser(in):
 *   node(in):
 */
static DNF_MERGE_RANGE_RESULT
qo_merge_range_helper (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *range, *sibling, *current, *prev = NULL;
  PT_OP_TYPE r_op, r_lop, r_uop, s_op, s_lop, s_uop;
  DB_VALUE *r_lv, *r_uv, *s_lv, *s_uv;
  bool r_lv_copied = false, r_uv_copied = false;
  COMP_DBVALUE_WITH_OPTYPE_RESULT cmp1, cmp2, cmp3, cmp4, cmp5, cmp6;
  bool need_to_determine_upper_bound;

  int r_rank;
  int s_rank;

  if (node->info.expr.arg2->or_next == NULL)
    {
      /* one range spec; nothing to merge */
      return DNF_RANGE_VALID;
    }

  r_lv = r_uv = s_lv = s_uv = NULL;
  current = NULL;
  range = node->info.expr.arg2;
  prev = NULL;
  while (range)
    {
      if (!pt_is_const_not_hostvar (range->info.expr.arg1)
	  || (range->info.expr.arg2 && !pt_is_const_not_hostvar (range->info.expr.arg2)))
	{
	  /* not constant; cannot be merged */
	  prev = range;
	  range = range->or_next;
	  continue;
	}

      r_op = range->info.expr.op;
      if (pt_between_to_comp_op (r_op, &r_lop, &r_uop) != 0)
	{
	  /* something wrong; continue to next range spec */
	  prev = range;
	  range = range->or_next;
	  continue;
	}

      /* search DNF list from the next to the node and keep track of the pointer to previous node */
      current = range;
      while ((sibling = current->or_next))
	{
	  if (!pt_is_const_not_hostvar (sibling->info.expr.arg1)
	      || (sibling->info.expr.arg2 && !pt_is_const_not_hostvar (sibling->info.expr.arg2)))
	    {
	      /* not constant; cannot be merged */
	      current = current->or_next;
	      continue;
	    }

	  s_op = sibling->info.expr.op;
	  if (pt_between_to_comp_op (s_op, &s_lop, &s_uop) != 0)
	    {
	      /* something wrong; continue to next range spec */
	      current = current->or_next;
	      continue;
	    }

	  if (r_lop == PT_GT_INF)
	    {
	      /* PT_BETWEEN_INF_LE or PT_BETWEEN_INF_LT */
	      if (r_lv_copied && r_lv)
		{
		  pr_free_value (r_lv);
		  r_lv_copied = false;
		}
	      if (r_uv_copied && r_uv)
		{
		  pr_free_value (r_uv);
		  r_uv_copied = false;
		}
	      r_lv = NULL;
	      r_uv = pt_value_to_db (parser, range->info.expr.arg1);
	    }
	  else if (r_uop == PT_LT_INF)
	    {
	      /* PT_BETWEEN_GE_INF or PT_BETWEEN_GT_INF */
	      if (r_lv_copied && r_lv)
		{
		  pr_free_value (r_lv);
		  r_lv_copied = false;
		}
	      if (r_uv_copied && r_uv)
		{
		  pr_free_value (r_uv);
		  r_uv_copied = false;
		}
	      r_lv = pt_value_to_db (parser, range->info.expr.arg1);
	      r_uv = NULL;
	    }
	  else if (r_lop == PT_EQ)
	    {
	      /* PT_BETWEEN_EQ_NA */
	      if (r_lv_copied && r_lv)
		{
		  pr_free_value (r_lv);
		  r_lv_copied = false;
		}
	      if (r_uv_copied && r_uv)
		{
		  pr_free_value (r_uv);
		  r_uv_copied = false;
		}
	      r_lv = pt_value_to_db (parser, range->info.expr.arg1);
	      r_uv = r_lv;
	    }
	  else
	    {
	      /* PT_BETWEEN_GE_LE, PT_BETWEEN_GE_LT, PT_BETWEEN_GT_LE, or PT_BETWEEN_GT_LT */
	      if (r_lv_copied && r_lv)
		{
		  pr_free_value (r_lv);
		  r_lv_copied = false;
		}
	      if (r_uv_copied && r_uv)
		{
		  pr_free_value (r_uv);
		  r_uv_copied = false;
		}
	      r_lv = pt_value_to_db (parser, range->info.expr.arg1);
	      r_uv = pt_value_to_db (parser, range->info.expr.arg2);
	    }

	  if (s_lop == PT_GT_INF)
	    {
	      /* PT_BETWEEN_INF_LE or PT_BETWEEN_INF_LT */
	      s_lv = NULL;
	      s_uv = pt_value_to_db (parser, sibling->info.expr.arg1);
	    }
	  else if (s_uop == PT_LT_INF)
	    {
	      /* PT_BETWEEN_GE_INF or PT_BETWEEN_GT_INF */
	      s_lv = pt_value_to_db (parser, sibling->info.expr.arg1);
	      s_uv = NULL;
	    }
	  else if (s_lop == PT_EQ)
	    {
	      /* PT_BETWEEN_EQ_NA */
	      s_lv = pt_value_to_db (parser, sibling->info.expr.arg1);
	      s_uv = s_lv;
	    }
	  else
	    {
	      /* PT_BETWEEN_GE_LE, PT_BETWEEN_GE_LT, PT_BETWEEN_GT_LE, or PT_BETWEEN_GT_LT */
	      s_lv = pt_value_to_db (parser, sibling->info.expr.arg1);
	      s_uv = pt_value_to_db (parser, sibling->info.expr.arg2);
	    }

	  if (qo_range_has_null_bound (r_lv, r_uv) || qo_range_has_null_bound (s_lv, s_uv))
	    {
	      /* a range with a NULL bound is UNKNOWN; keep it as it is */
	      current = current->or_next;
	      continue;
	    }

	  PT_EXPR_INFO_CLEAR_FLAG (node, PT_EXPR_INFO_EMPTY_RANGE);
	  /* check if the two range specs are mergable */
	  cmp1 = qo_compare_dbvalue_with_optype (r_lv, r_lop, s_lv, s_lop);
	  cmp2 = qo_compare_dbvalue_with_optype (r_lv, r_lop, s_uv, s_uop);
	  cmp3 = qo_compare_dbvalue_with_optype (r_uv, r_uop, s_lv, s_lop);
	  cmp4 = qo_compare_dbvalue_with_optype (r_uv, r_uop, s_uv, s_uop);

	  /* make more compare to detect something like "a>1 or a between 1 and 0" */
	  cmp5 = qo_compare_dbvalue_with_optype (r_lv, r_lop, r_uv, r_uop);
	  cmp6 = qo_compare_dbvalue_with_optype (s_lv, s_lop, s_uv, s_uop);

	  if (cmp1 == CompResultError || cmp2 == CompResultError || cmp3 == CompResultError || cmp4 == CompResultError)
	    {
	      /* somthine wrong; continue to next range spec */
	      current = current->or_next;
	      continue;
	    }
	  if (((cmp1 == CompResultLess || cmp1 == CompResultGreater) && cmp1 == cmp2 && cmp1 == cmp3 && cmp1 == cmp4)
	      || cmp5 == CompResultGreater || cmp6 == CompResultGreater)
	    {
	      /* they are disjoint; continue to next range spec */
	      current = current->or_next;
	      continue;
	    }

	  /* merge the two range specs */
	  /* swap arg1 and arg2 if op type is INF_LT or INF_LE to make easy the following merge algorithm */
	  if (r_op == PT_BETWEEN_INF_LT || r_op == PT_BETWEEN_INF_LE)
	    {
	      range->info.expr.arg2 = range->info.expr.arg1;
	      range->info.expr.arg1 = NULL;
	    }
	  if (s_op == PT_BETWEEN_INF_LT || s_op == PT_BETWEEN_INF_LE)
	    {
	      sibling->info.expr.arg2 = sibling->info.expr.arg1;
	      sibling->info.expr.arg1 = NULL;
	    }
	  /* determine the lower bound of the merged range spec */
	  need_to_determine_upper_bound = true;
	  if (cmp1 == CompResultGreaterAdj || cmp1 == CompResultGreater)
	    {
	      parser_free_tree (parser, range->info.expr.arg1);
	      if (s_op == PT_BETWEEN_EQ_NA)
		{
		  range->info.expr.arg1 = parser_copy_tree (parser, sibling->info.expr.arg1);
		}
	      else
		{
		  range->info.expr.arg1 = sibling->info.expr.arg1;
		}
	      r_lop = s_lop;
	      if (r_lv_copied && r_lv)
		{
		  pr_free_value (r_lv);
		  r_lv_copied = false;
		}
	      if (s_lv)
		{
		  r_lv = pr_copy_value (s_lv);
		  r_lv_copied = true;
		}
	      else
		{
		  r_lv = s_lv;
		}

	      sibling->info.expr.arg1 = NULL;
	      if (r_op == PT_BETWEEN_EQ_NA)
		{		/* PT_BETWEEN_EQ_NA */
		  parser_free_tree (parser, range->info.expr.arg2);
		  if (s_op == PT_BETWEEN_EQ_NA)
		    {
		      range->info.expr.arg2 = parser_copy_tree (parser, sibling->info.expr.arg1);
		    }
		  else
		    {
		      range->info.expr.arg2 = sibling->info.expr.arg2;
		    }
		  sibling->info.expr.arg2 = NULL;
		  r_uop = PT_LE;
		  /* an EQ range keeps its one value in arg1, and r_uv aliased r_lv there (never a copy): arg1
		   * was freed above, so take the upper bound from the arg2 just set, or the validity check
		   * below reads freed memory and may drop the merged range as always false */
		  r_uv = pt_value_to_db (parser, range->info.expr.arg2);
		  need_to_determine_upper_bound = false;
		}

	      if (r_lop == PT_EQ)
		{		/* PT_BETWEEN_EQ_NA */
		  r_lop = PT_GE;
		}
	    }
	  else if (cmp1 == CompResultEqual)
	    {
	      /* There are two groups to reach here. 1. Both operators are identical(EQ, GE, LE, GT_INF, LT_INF) 2.
	       * non-identical operators combination among (EQ, GE, LE).  GE for (EQ-GE), GE of (GE-EQ), LE for
	       * (EQ-LE), LE for (LE-EQ) */
	      r_rank = qo_range_optype_rank (r_lop);
	      s_rank = qo_range_optype_rank (s_lop);

	      if (r_rank < s_rank)
		{
		  r_lop = s_lop;
		}
	    }

	  /* determine the upper bound of the merged range spec */
	  if (cmp4 == CompResultLess || cmp4 == CompResultLessAdj)
	    {
	      if (need_to_determine_upper_bound == true)
		{
		  parser_free_tree (parser, range->info.expr.arg2);
		  if (s_op == PT_BETWEEN_EQ_NA)
		    {
		      range->info.expr.arg2 = parser_copy_tree (parser, sibling->info.expr.arg1);
		    }
		  else
		    {
		      range->info.expr.arg2 = sibling->info.expr.arg2;
		    }
		  sibling->info.expr.arg2 = NULL;
		}
	      r_uop = s_uop;
	      if (r_uv_copied && r_uv)
		{
		  pr_free_value (r_uv);
		  r_uv_copied = false;
		}
	      if (s_uv)
		{
		  r_uv = pr_copy_value (s_uv);
		  r_uv_copied = true;
		}
	      else
		{
		  r_uv = s_uv;
		}

	      if (r_uop == PT_EQ)
		{		/* PT_BETWEEN_EQ_NA */
		  r_uop = PT_LE;
		}
	    }
	  else if (cmp4 == CompResultEqual)
	    {
	      /* There are two groups to reach here. 1. Both operators are identical(EQ, GE, LE, GT_INF, LT_INF) 2.
	       * non-identical operators combination among (EQ, GE, LE).  GE for (EQ-GE), GE of (GE-EQ), LE for
	       * (EQ-LE), LE for (LE-EQ) */
	      r_rank = qo_range_optype_rank (r_uop);
	      s_rank = qo_range_optype_rank (s_uop);

	      if (r_rank < s_rank)
		{
		  r_uop = s_uop;
		}
	    }

	  /* determine the new range type */
	  if (pt_comp_to_between_op (r_lop, r_uop, PT_RANGE_MERGE, &r_op) != 0)
	    {
	      /* the merge result is unbound range spec, INF_INF; this means that this RANGE node is always true and
	       * meaningless */
	      return DNF_RANGE_ALWAYS_TRUE;
	    }
	  /* check if the range is invalid, that is, lower bound is greater than upper bound */
	  cmp1 = qo_compare_dbvalue_with_optype (r_lv, r_lop, r_uv, r_uop);
	  if (cmp1 == CompResultGreaterAdj || cmp1 == CompResultGreater)
	    {
	      /* this is always false */
	      r_op = (PT_OP_TYPE) 0;
	    }
	  else if (cmp1 == CompResultEqual)
	    {
	      if (r_op == PT_BETWEEN_GE_LE)
		{		/* convert to PT_EQ */
		  r_lop = r_uop = PT_EQ;

		  r_op = PT_BETWEEN_EQ_NA;
		  parser_free_tree (parser, range->info.expr.arg2);
		  range->info.expr.arg2 = NULL;
		}
	    }

	  range->info.expr.op = r_op;
	  /* recover arg1 and arg2 for the type of INF_LT and INF_LE */
	  if (r_op == PT_BETWEEN_INF_LT || r_op == PT_BETWEEN_INF_LE)
	    {
	      range->info.expr.arg1 = range->info.expr.arg2;
	      range->info.expr.arg2 = NULL;
	    }
	  /* no need to recover the sibling because it is to be deleted */

	  /* delete the sibling node and adjust linked list */
	  current->or_next = sibling->or_next;
	  sibling->next = sibling->or_next = NULL;
	  parser_free_tree (parser, sibling);

	  if (r_op == 0)
	    {
	      /* We determined that this range is always false. If we successfully merged all ranges in this DNF and
	       * the final result is false, we can return false. If we haven't reached the end yet or we found disjoint
	       * ranges along the way, we need to remove this node from the DNF. */
	      if (prev == NULL && range->or_next == NULL)
		{
		  return DNF_RANGE_ALWAYS_FALSE;
		}
	      current = range->or_next;
	      range->or_next = NULL;
	      parser_free_tree (parser, range);
	      range = current;
	      if (prev == NULL)
		{
		  /* first node */
		  node->info.expr.arg2 = range;
		  range = NULL;
		}
	      else
		{
		  prev->or_next = range;
		  /* go to next node */
		  range = prev;
		}
	      /* no sense in handling siblings since current range was invalidated */
	      break;
	    }

	  /* with merged range, search DNF list from the next to the node and keep track of the pointer to previous
	   * node */
	  current = range;
	}
      if (range == NULL)
	{
	  range = node->info.expr.arg2;
	}
      else
	{
	  prev = range;
	  range = range->or_next;
	}
    }

  if (r_lv_copied && r_lv)
    {
      pr_free_value (r_lv);
    }
  if (r_uv_copied && r_uv)
    {
      pr_free_value (r_uv);
    }

  for (range = node->info.expr.arg2; range; range = range->or_next)
    {
      if (range->info.expr.op == PT_BETWEEN_EQ_NA && range->info.expr.arg2 != NULL)
	{
	  parser_free_tree (parser, range->info.expr.arg2);
	  range->info.expr.arg2 = NULL;
	}
    }
  return DNF_RANGE_VALID;
}

/*
 * qo_convert_to_range () - Convert comparison term to RANGE term
 *   return:
 *   parser(in):
 *   wherep(in): pointer to WHERE list
 *
 * Note:
 * 	examples:
 *  	1. WHERE a<=20 AND a=>10   -->  WHERE a RANGE(10 GE_LE 20)
 *  	2. WHERE a<10              -->  WHERE a RANGE(10 INF_LT)
 *  	3. WHERE a>=20             -->  WHERE a RANGE(20 GE_INF)
 *  	4. WHERE a<10 OR a>=20     -->  WHERE a RANGE(10 INF_LT, 20 GE_INF)
 */
static void
qo_convert_to_range (PARSER_CONTEXT * parser, PT_NODE ** wherep)
{
  PT_NODE *cnf_node, *dnf_node, *cnf_prev, *dnf_prev;
  PT_NODE *arg1_prior, *func_arg;
  DNF_MERGE_RANGE_RESULT result;
  int is_attr;
  bool is_all_constant;

  /* traverse CNF list and keep track of the pointer to previous node */
  cnf_prev = NULL;
  while ((cnf_node = (cnf_prev ? cnf_prev->next : *wherep)))
    {

      /* traverse DNF list and keep track of the pointer to previous node */
      dnf_prev = NULL;
      while ((dnf_node = (dnf_prev ? dnf_prev->or_next : cnf_node)))
	{
	  if (dnf_node->node_type != PT_EXPR)
	    {
	      /* dnf_node is not an expression node */
	      dnf_prev = dnf_prev ? dnf_prev->or_next : dnf_node;
	      continue;
	    }

	  arg1_prior = pt_get_first_arg_ignore_prior (dnf_node);

	  is_attr = true;
	  is_all_constant = true;
	  if (pt_is_multi_col_term (arg1_prior))
	    {
	      /* multi_col_term can convert to range if arg1 is (attr,func_idx_expr,constant) */
	      func_arg = arg1_prior->info.function.arg_list;
	      for ( /* none */ ; func_arg; func_arg = func_arg->next)
		{
		  if (!pt_is_attr (func_arg) && !pt_is_function_index_expression (func_arg) && !pt_is_const (func_arg))
		    {
		      is_attr = false;
		      break;
		    }
		  else if (!pt_is_const (func_arg))
		    {
		      is_all_constant = false;
		    }
		}
	      /* if multi_col_term's columns are all constant value then NOT convert to range for constant folding */
	      if (is_all_constant)
		{
		  is_attr = false;
		}
	    }
	  else
	    {
	      is_attr = (pt_is_attr (arg1_prior) || pt_is_function_index_expression (arg1_prior));
	    }

	  if (!is_attr && !pt_is_instnum (arg1_prior))
	    {
	      /* LHS is not an attribute */
	      dnf_prev = dnf_prev ? dnf_prev->or_next : dnf_node;
	      continue;
	    }

	  if (dnf_node == cnf_node && dnf_node->or_next == NULL && dnf_node->info.expr.op == PT_EQ
	      && !pt_is_instnum (arg1_prior))
	    {
	      /* do not convert one predicate '=' term to RANGE */
	      dnf_prev = dnf_prev ? dnf_prev->or_next : dnf_node;
	      continue;
	    }

	  switch (dnf_node->info.expr.op)
	    {
	    case PT_EQ:
	    case PT_GT:
	    case PT_GE:
	    case PT_LT:
	    case PT_LE:
	    case PT_BETWEEN:
	    case PT_IS_IN:
	    case PT_RANGE:

	      /* should be pure constant in list */
	      if (dnf_node->info.expr.op == PT_IS_IN && PT_IS_SET_TYPE (dnf_node->info.expr.arg2)
		  && dnf_node->or_next == NULL)
		{
		  /*
		   * skip merge in list
		   * server will eliminate duplicate keys
		   * this is because merging huge in list takes
		   * too much time.
		   */
		  qo_convert_to_range_helper (parser, dnf_node);
		  break;
		}

	      /* convert all comparison nodes in the DNF list which have the same attribute as its LHS into one RANGE
	       * node containing multi-range spec */
	      qo_convert_to_range_helper (parser, dnf_node);

	      if (dnf_node->info.expr.op == PT_RANGE)
		{
		  /* merge range specs in the RANGE node */
		  result = qo_merge_range_helper (parser, dnf_node);
		  if (result == DNF_RANGE_ALWAYS_FALSE)
		    {
		      /* An empty range is always false so change it to 0<>0 */
		      DB_VALUE db_zero;
		      parser_free_tree (parser, dnf_node->info.expr.arg1);
		      parser_free_tree (parser, dnf_node->info.expr.arg2);
		      db_make_int (&db_zero, 0);

		      dnf_node->info.expr.arg1 = pt_dbval_to_value (parser, &db_zero);
		      dnf_node->info.expr.arg2 = pt_dbval_to_value (parser, &db_zero);
		      dnf_node->info.expr.op = PT_NE;

		    }
		  else if (result == DNF_RANGE_ALWAYS_TRUE)
		    {
		      /* change unbound range spec to IS NOT NULL node */
		      parser_free_tree (parser, dnf_node->info.expr.arg2);
		      dnf_node->info.expr.arg2 = NULL;
		      dnf_node->info.expr.op = PT_IS_NOT_NULL;
		    }
		}
	      break;
	    default:
	      break;
	    }
	  dnf_prev = dnf_prev ? dnf_prev->or_next : dnf_node;
	}
      cnf_prev = cnf_prev ? cnf_prev->next : cnf_node;
    }
}

/*
 * qo_apply_range_intersection_helper () -
 *   return:
 *   parser(in):
 *   node1(in):
 *   node2(in):
 */
static void
qo_apply_range_intersection_helper (PARSER_CONTEXT * parser, PT_NODE * node1, PT_NODE * node2)
{
  PT_NODE *range, *sibling, *prev, *new_range, *temp1, *temp2;
  PT_OP_TYPE r_op, r_lop, r_uop, s_op, s_lop, s_uop, new_op, new_lop, new_uop;
  DB_VALUE *r_lv, *r_uv, *s_lv, *s_uv, *new_lv, *new_uv;
  COMP_DBVALUE_WITH_OPTYPE_RESULT cmp1, cmp2, cmp3, cmp4, new_cmp;
  bool dont_remove_sibling = false;
  bool include_nonvalue;

  assert (parser != NULL);
  if (parser == NULL)
    {
      return;
    }

  /* for each range spec of the node1 */
  prev = NULL;
  while ((range = (prev ? prev->or_next : node1->info.expr.arg2)))
    {
      if (!pt_is_const_not_hostvar (range->info.expr.arg1)
	  || (range->info.expr.arg2 && !pt_is_const_not_hostvar (range->info.expr.arg2)))
	{
	  /* not constant; cannot be merged */
	  prev = prev ? prev->or_next : range;
	  dont_remove_sibling = true;
	  continue;
	}

      r_op = range->info.expr.op;
      if (pt_between_to_comp_op (r_op, &r_lop, &r_uop) != 0)
	{
	  /* something wrong; continue to next range spec */
	  prev = prev ? prev->or_next : range;
	  dont_remove_sibling = true;
	  continue;
	}

      if (r_lop == PT_GT_INF)
	{
	  /* PT_BETWEEN_INF_LE or PT_BETWEEN_INF_LT */
	  r_lv = NULL;
	  r_uv = pt_value_to_db (parser, range->info.expr.arg1);
	}
      else if (r_uop == PT_LT_INF)
	{
	  /* PT_BETWEEN_GE_INF or PT_BETWEEN_GT_INF */
	  r_lv = pt_value_to_db (parser, range->info.expr.arg1);
	  r_uv = NULL;
	}
      else if (r_lop == PT_EQ)
	{
	  /* PT_BETWEEN_EQ_NA */
	  r_lv = pt_value_to_db (parser, range->info.expr.arg1);
	  r_uv = r_lv;
	}
      else
	{
	  /* PT_BETWEEN_GE_LE, PT_BETWEEN_GE_LT, PT_BETWEEN_GT_LE, or PT_BETWEEN_GT_LT */
	  r_lv = pt_value_to_db (parser, range->info.expr.arg1);
	  r_uv = pt_value_to_db (parser, range->info.expr.arg2);
	}

      if ((DB_IS_NULL (r_lv) && DB_IS_NULL (r_uv)) || qo_range_has_null_bound (r_lv, r_uv))
	{
	  /* if a bound is null, this expr is false. */
	  prev = prev ? prev->or_next : range;
	  dont_remove_sibling = true;
	  continue;
	}

      /* for each range spec of the node2 */
      include_nonvalue = false;
      for (sibling = node2->info.expr.arg2; sibling; sibling = sibling->or_next)
	{
	  if (!pt_is_const_not_hostvar (sibling->info.expr.arg1)
	      || (sibling->info.expr.arg2 && !pt_is_const_not_hostvar (sibling->info.expr.arg2)))
	    {
	      /* not constant; cannot be merged */
	      include_nonvalue = true;
	      break;
	    }
	}

      if (include_nonvalue == true)
	{
	  /* there was no application */
	  prev = prev ? prev->or_next : range;
	  continue;
	}

      new_range = NULL;

      /* for each range spec of the node2 */
      for (sibling = node2->info.expr.arg2; sibling; sibling = sibling->or_next)
	{
	  assert (pt_is_const_not_hostvar (sibling->info.expr.arg1)
		  && (sibling->info.expr.arg2 == NULL || pt_is_const_not_hostvar (sibling->info.expr.arg2)));

	  s_op = sibling->info.expr.op;
	  if (pt_between_to_comp_op (s_op, &s_lop, &s_uop) != 0)
	    {
	      /* something wrong; continue to next range spec */
	      continue;
	    }

	  if (s_lop == PT_GT_INF)
	    {
	      /* PT_BETWEEN_INF_LE or PT_BETWEEN_INF_LT */
	      s_lv = NULL;
	      s_uv = pt_value_to_db (parser, sibling->info.expr.arg1);
	    }
	  else if (s_uop == PT_LT_INF)
	    {
	      /* PT_BETWEEN_GE_INF or PT_BETWEEN_GT_INF */
	      s_lv = pt_value_to_db (parser, sibling->info.expr.arg1);
	      s_uv = NULL;
	    }
	  else if (s_lop == PT_EQ)
	    {
	      /* PT_BETWEEN_EQ_NA */
	      s_lv = pt_value_to_db (parser, sibling->info.expr.arg1);
	      s_uv = s_lv;
	    }
	  else
	    {
	      /* PT_BETWEEN_GE_LE, PT_BETWEEN_GE_LT, PT_BETWEEN_GT_LE, or PT_BETWEEN_GT_LT */
	      s_lv = pt_value_to_db (parser, sibling->info.expr.arg1);
	      s_uv = pt_value_to_db (parser, sibling->info.expr.arg2);
	    }

	  if ((DB_IS_NULL (s_lv) && DB_IS_NULL (s_uv)) || qo_range_has_null_bound (s_lv, s_uv))
	    {
	      /* if a bound is null, this expr is false. */
	      PT_EXPR_INFO_SET_FLAG (sibling, PT_EXPR_INFO_EMPTY_RANGE);
	      dont_remove_sibling = true;
	      continue;
	    }

	  PT_EXPR_INFO_CLEAR_FLAG (sibling, PT_EXPR_INFO_EMPTY_RANGE);
	  /* check if the two range specs are mergable */
	  cmp1 = qo_compare_dbvalue_with_optype (r_lv, r_lop, s_lv, s_lop);
	  cmp2 = qo_compare_dbvalue_with_optype (r_lv, r_lop, s_uv, s_uop);
	  cmp3 = qo_compare_dbvalue_with_optype (r_uv, r_uop, s_lv, s_lop);
	  cmp4 = qo_compare_dbvalue_with_optype (r_uv, r_uop, s_uv, s_uop);
	  if (cmp1 == CompResultError || cmp2 == CompResultError || cmp3 == CompResultError || cmp4 == CompResultError)
	    {
	      /* somthine wrong; continue to next range spec */
	      continue;
	    }
	  if (!new_range)
	    {
	      new_range = range;
	    }
	  if (!((cmp1 == CompResultLess || cmp1 == CompResultGreater) && cmp1 == cmp2 && cmp1 == cmp3 && cmp1 == cmp4))
	    {
	      /* they are not disjoint; apply intersection to the two range specs */

	      /* allocate new range spec node */
	      temp1 = range->or_next;
	      range->or_next = NULL;
	      temp2 = parser_copy_tree (parser, range);
	      new_op = r_op;
	      if (r_op == PT_BETWEEN_EQ_NA)
		{
		  parser_free_tree (parser, temp2->info.expr.arg2);
		  temp2->info.expr.arg2 = parser_copy_tree (parser, temp2->info.expr.arg1);
		}
	      new_lop = r_lop;
	      new_uop = r_uop;
	      temp2->or_next = (new_range == range) ? NULL : new_range;
	      new_range = temp2;
	      range->or_next = temp1;
	      /* swap arg1 and arg2 if op type is INF_LT or INF_LE to make easy the following merge algorithm */
	      if (new_op == PT_BETWEEN_INF_LT || new_op == PT_BETWEEN_INF_LE)
		{
		  new_range->info.expr.arg2 = new_range->info.expr.arg1;
		  new_range->info.expr.arg1 = NULL;
		}
	      if (s_op == PT_BETWEEN_INF_LT || s_op == PT_BETWEEN_INF_LE)
		{
		  sibling->info.expr.arg2 = sibling->info.expr.arg1;
		  sibling->info.expr.arg1 = NULL;
		}
	      /* determine the lower bound of the merged range spec */
	      if (cmp1 == CompResultLess || cmp1 == CompResultLessAdj)
		{
		  parser_free_tree (parser, new_range->info.expr.arg1);
		  new_range->info.expr.arg1 = parser_copy_tree (parser, sibling->info.expr.arg1);
		  new_lop = s_lop;
		  if (cmp3 == CompResultEqual && cmp4 == CompResultEqual)
		    {
		      new_uop = PT_EQ;
		    }
		}
	      /* determine the upper bound of the merged range spec */
	      if (cmp4 == CompResultGreaterAdj || cmp4 == CompResultGreater)
		{
		  parser_free_tree (parser, new_range->info.expr.arg2);
		  new_range->info.expr.arg2 = parser_copy_tree (parser, sibling->info.expr.arg2);
		  new_uop = s_uop;
		}
	      /* determine the new range type */
	      if (pt_comp_to_between_op (new_lop, new_uop, PT_RANGE_INTERSECTION, &new_op) != 0)
		{
		  /* they are not disjoint; remove empty range */
		  if (new_range->or_next == NULL)
		    {
		      parser_free_tree (parser, new_range);
		      new_range = range;
		    }
		  else
		    {
		      temp1 = new_range->or_next;
		      new_range->or_next = NULL;
		      parser_free_tree (parser, new_range);
		      new_range = temp1;
		    }
		}
	      else
		{		/* merged range is empty */
		  new_range->info.expr.op = new_op;
		  /* check if the new range is valid */
		  if (new_range->info.expr.arg1 && new_range->info.expr.arg2)
		    {
		      if (pt_between_to_comp_op (new_op, &new_lop, &new_uop) != 0)
			{
			  /* must be be impossible; skip and go ahead */
			}
		      else
			{
			  new_lv = pt_value_to_db (parser, new_range->info.expr.arg1);
			  new_uv = pt_value_to_db (parser, new_range->info.expr.arg2);
			  new_cmp = qo_compare_dbvalue_with_optype (new_lv, new_lop, new_uv, new_uop);
			  if (new_cmp == CompResultGreater || new_cmp == CompResultGreaterAdj)
			    {
			      /* they are not disjoint; remove empty range */
			      if (new_range->or_next == NULL)
				{
				  parser_free_tree (parser, new_range);
				  new_range = range;
				}
			      else
				{
				  temp1 = new_range->or_next;
				  new_range->or_next = NULL;
				  parser_free_tree (parser, new_range);
				  new_range = temp1;
				}
			    }
			}
		    }
		}		/* merged range is empty */

	      /* recover arg1 and arg2 for the type of INF_LT, INF_LE */
	      if (new_op == PT_BETWEEN_INF_LT || new_op == PT_BETWEEN_INF_LE)
		{
		  if (new_range->info.expr.arg1 == NULL && new_range->info.expr.arg2 != NULL)
		    {
		      new_range->info.expr.arg1 = new_range->info.expr.arg2;
		      new_range->info.expr.arg2 = NULL;
		    }
		}
	      if (s_op == PT_BETWEEN_INF_LT || s_op == PT_BETWEEN_INF_LE)
		{
		  if (sibling->info.expr.arg1 == NULL && sibling->info.expr.arg2 != NULL)
		    {
		      sibling->info.expr.arg1 = sibling->info.expr.arg2;
		      sibling->info.expr.arg2 = NULL;
		    }
		}
	    }

	  /* mark this sibling node to be deleted */
	  PT_EXPR_INFO_SET_FLAG (sibling, PT_EXPR_INFO_EMPTY_RANGE);
	}

      if (new_range == NULL)
	{
	  /* there was no application */
	  prev = prev ? prev->or_next : range;
	  continue;
	}

      /* replace the range node with the new_range node */
      if (new_range != range)
	{
	  if (prev)
	    {
	      prev->or_next = new_range;
	    }
	  else
	    {
	      node1->info.expr.arg2 = new_range;
	    }
	  for (prev = new_range; prev->or_next; prev = prev->or_next)
	    {
	      ;
	    }
	  prev->or_next = range->or_next;
	}
      else
	{
	  /* the result is empty range */
	  if (prev)
	    {
	      prev->or_next = range->or_next;
	    }
	  else
	    {
	      node1->info.expr.arg2 = range->or_next;
	    }
	}
      /* range->next == NULL */
      range->or_next = NULL;
      parser_free_tree (parser, range);
    }


  if (dont_remove_sibling != true)
    {
      /* remove nodes marked as to be deleted while applying intersction */
      prev = NULL;
      while ((sibling = (prev ? prev->or_next : node2->info.expr.arg2)))
	{
	  if (PT_EXPR_INFO_IS_FLAGED (sibling, PT_EXPR_INFO_EMPTY_RANGE))
	    {
	      if (prev)
		{
		  prev->or_next = sibling->or_next;
		}
	      else
		{
		  node2->info.expr.arg2 = sibling->or_next;
		}
	      /* sibling->next == NULL */
	      sibling->or_next = NULL;
	      parser_free_tree (parser, sibling);
	    }
	  else
	    {
	      prev = prev ? prev->or_next : sibling;
	    }
	}
    }

  for (range = node1->info.expr.arg2; range; range = range->or_next)
    {
      if (range->info.expr.op == PT_BETWEEN_EQ_NA && range->info.expr.arg2 != NULL)
	{
	  parser_free_tree (parser, range->info.expr.arg2);
	  range->info.expr.arg2 = NULL;
	}
    }
  for (range = node2->info.expr.arg2; range; range = range->or_next)
    {
      if (range->info.expr.op == PT_BETWEEN_EQ_NA && range->info.expr.arg2 != NULL)
	{
	  parser_free_tree (parser, range->info.expr.arg2);
	  range->info.expr.arg2 = NULL;
	}
    }
}

/*
 * qo_range_spec_equals () - true when a RANGE node holds exactly one range spec
 *   equal to `spec` (same op and same bound values). Used to tell whether a
 *   range intersection left a LIKE-derived range intact or actually tightened
 *   it. Only the single-spec shape the LIKE rewrite produces is recognized; any
 *   other shape (empty, multiple OR specs, different op/bounds) returns false.
 *   return: true if merged's sole spec equals spec
 *   parser(in):
 *   merged(in): a PT_RANGE node (the surviving range after intersection)
 *   spec(in): a snapshot of the derived range's spec taken before the merge
 */
static bool
qo_range_spec_equals (PARSER_CONTEXT * parser, PT_NODE * merged, PT_NODE * spec)
{
  PT_NODE *m;
  DB_VALUE *mv, *sv;
  int i;

  if (merged == NULL || spec == NULL)
    {
      return false;
    }

  m = merged->info.expr.arg2;	/* range spec list */
  if (m == NULL || m->or_next != NULL)
    {
      /* empty or more than one spec: not the intact single-spec shape */
      return false;
    }
  if (m->info.expr.op != spec->info.expr.op)
    {
      return false;
    }

  /* compare the lower (arg1) and upper (arg2) bounds */
  for (i = 1; i <= 2; i++)
    {
      PT_NODE *mb = (i == 1) ? m->info.expr.arg1 : m->info.expr.arg2;
      PT_NODE *sb = (i == 1) ? spec->info.expr.arg1 : spec->info.expr.arg2;

      if ((mb == NULL) != (sb == NULL))
	{
	  return false;
	}
      if (mb != NULL)
	{
	  /* Guard pt_value_to_db with a constant check, exactly as the range-merge
	   * helper does (see pt_is_const_not_hostvar uses there): calling it on a
	   * non-constant (host-var or expression) bound can push a semantic error.
	   * A non-constant bound also cannot be value-compared, so treat it as "not
	   * equal" - the caller keeps such derived ranges by a separate path. */
	  if (!pt_is_const_not_hostvar (mb) || !pt_is_const_not_hostvar (sb))
	    {
	      return false;
	    }
	  mv = pt_value_to_db (parser, mb);
	  sv = pt_value_to_db (parser, sb);
	  if (mv == NULL || sv == NULL || db_value_compare (mv, sv) != DB_EQ)
	    {
	      return false;
	    }
	}
    }

  return true;
}

/*
 * qo_apply_range_intersection () - Apply range intersection
 *   return:
 *   parser(in):
 *   wherep(in): pointer to WHERE list
 */
static void
qo_apply_range_intersection (PARSER_CONTEXT * parser, PT_NODE ** wherep)
{
  PT_NODE *node, *sibling, *node_prev, *sibling_prev;
  int location;
  PT_NODE *arg1_prior, *sibling_prior;
  PT_NODE *derived, *derived_spec;
  bool node_derived, sibling_derived;

  /* traverse CNF list and keep track of the pointer to previous node */
  node_prev = NULL;
  while ((node = (node_prev ? node_prev->next : *wherep)))
    {
      if (node->node_type != PT_EXPR || node->info.expr.op != PT_RANGE || node->or_next != NULL)
	{
	  /* NOTE: Due to implementation complexity, handle one predicate term only. */
	  /* neither expression node, RANGE node, nor one predicate term */
	  node_prev = node_prev ? node_prev->next : *wherep;
	  continue;
	}

      arg1_prior = pt_get_first_arg_ignore_prior (node);

      if (!pt_is_attr (arg1_prior) && !pt_is_function_index_expression (arg1_prior) && !pt_is_instnum (arg1_prior))
	{
	  /* LHS is not an attribute */
	  node_prev = node_prev ? node_prev->next : *wherep;
	  continue;
	}

      if (node->next == NULL)
	{			/* one range spec; nothing to intersect */
	  PT_NODE *range;
	  PT_OP_TYPE r_lop, r_uop;
	  DB_VALUE *r_lv, *r_uv;
	  COMP_DBVALUE_WITH_OPTYPE_RESULT cmp;

	  range = node->info.expr.arg2;
	  if (range->info.expr.arg2 && pt_is_const_not_hostvar (range->info.expr.arg1)
	      && pt_is_const_not_hostvar (range->info.expr.arg2))
	    {
	      /* both constant; check range spec */
	      if (!pt_between_to_comp_op (range->info.expr.op, &r_lop, &r_uop))
		{
		  r_lv = pt_value_to_db (parser, range->info.expr.arg1);
		  r_uv = pt_value_to_db (parser, range->info.expr.arg2);
		  /* check if the range spec is valid */
		  cmp = qo_compare_dbvalue_with_optype (r_lv, r_lop, r_uv, r_uop);
		  if (cmp == CompResultGreaterAdj || cmp == CompResultGreater)
		    {
		      /* the range is invalid, that is, lower bound is greater than upper bound */
		      if (range->or_next == NULL)
			{
			  node->info.expr.arg2 = NULL;
			}
		      else
			{
			  node->info.expr.arg2 = range->or_next;
			  range->or_next = NULL;
			}
		      parser_free_tree (parser, range);
		    }
		  else if (cmp == CompResultError)
		    {
		      ;		/* something wrong; do nothing */
		    }
		}
	    }
	}

      /* search CNF list from the next to the node and keep track of the pointer to previous node */
      sibling_prev = node;

      while ((sibling = sibling_prev->next))
	{
	  if (sibling->node_type != PT_EXPR || sibling->info.expr.op != PT_RANGE || sibling->or_next != NULL)
	    {
	      /* neither an expression node, RANGE node, nor one predicate term */
	      sibling_prev = sibling_prev->next;
	      continue;
	    }

	  sibling_prior = pt_get_first_arg_ignore_prior (sibling);
	  if (PT_IS_EXPR_WITH_PRIOR_ARG (sibling))
	    {
	      if (!PT_IS_EXPR_WITH_PRIOR_ARG (node))
		{
		  /* sibling has prior, node hasn't */
		  sibling_prev = sibling_prev->next;
		  continue;
		}
	    }
	  else
	    {
	      if (PT_IS_EXPR_WITH_PRIOR_ARG (node))
		{
		  /* sibling hasn't prior, node has */
		  sibling_prev = sibling_prev->next;
		  continue;
		}
	    }
	  /* if node had prior check that sibling also contains prior and vice-versa */

	  if (!pt_is_attr (sibling_prior) && !pt_is_function_index_expression (sibling_prior)
	      && !pt_is_instnum (sibling_prior))
	    {
	      /* LHS is not an attribute */
	      sibling_prev = sibling_prev->next;
	      continue;
	    }

	  if (sibling->info.expr.location != node->info.expr.location)
	    {
	      sibling_prev = sibling_prev->next;
	      continue;
	    }

	  if (arg1_prior->node_type != sibling_prior->node_type)
	    {
	      sibling_prev = sibling_prev->next;
	      continue;
	    }

	  if ((pt_is_attr (arg1_prior) || pt_is_function_index_expression (arg1_prior))
	      && (pt_is_attr (sibling_prior) || pt_is_function_index_expression (sibling_prior))
	      && pt_check_path_eq (parser, arg1_prior, sibling_prior))
	    {
	      /* pt_check_path_eq() return non-zero if two are different */
	      sibling_prev = sibling_prev->next;
	      continue;
	    }

	  if ((pt_is_instnum (arg1_prior) && !pt_is_instnum (sibling_prior))
	      || (!pt_is_instnum (arg1_prior) && pt_is_instnum (sibling_prior)))
	    {
	      sibling_prev = sibling_prev->next;
	      continue;
	    }

	  /* found a node of the same attribute */

	  if (PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_OR_DERIVED)
	      != PT_EXPR_INFO_IS_FLAGED (sibling, PT_EXPR_INFO_OR_DERIVED))
	    {
	      /* an OR-derived restriction (qo_extract_or_restrictions ()) is implied by its factor and is
	       * dropped at plan time unless an index adopts it; a user bound merged into it would be
	       * dropped with it.  UPDATE and DELETE rewrite their subqueries twice, and the second pass
	       * meets the derived term ahead of a user range of the same ON condition.  Keep them apart */
	      sibling_prev = sibling_prev->next;
	      continue;
	    }

	  /* A LIKE-derived range must stay excluded from row-count only while it is
	   * still the pure LIKE proxy. The flag only needs adjusting when the two
	   * ranges are actually combined into one (sibling fully absorbed below):
	   * then the survivor is `node` and we must decide its flag. If they are not
	   * merged - a non-constant/host-var bound the helper skips, or a looser
	   * bound that leaves the range untouched - both terms survive with their
	   * original flags, so the derived range keeps its flag with no action here
	   * (order-independent: the derived range may be node or sibling).
	   *
	   * Snapshot the derived spec before the merge so we can compare it to the
	   * survivor. Both operands LIKE-derived -> whatever tightened the range is
	   * another LIKE proxy, not a real user bound, so keep the flag.
	   *
	   * Approximation: the flag is per-range, not per-bound. When only one bound
	   * is tightened by a real user range (v LIKE 'PRE%MID%' AND v >= 'PREM': the
	   * lower becomes 'PREM' but the upper is still the LIKE-derived 'PRF'), the
	   * whole range is counted, so the LIKE-correlated bound is mildly double
	   * counted - same direction as, but far smaller than, the original bug. */
	  node_derived = PT_EXPR_INFO_IS_FLAGED (node, PT_EXPR_INFO_LIKE_DERIVED_RANGE);
	  sibling_derived = PT_EXPR_INFO_IS_FLAGED (sibling, PT_EXPR_INFO_LIKE_DERIVED_RANGE);
	  derived = node_derived ? node : (sibling_derived ? sibling : NULL);
	  derived_spec = NULL;
	  if (derived != NULL && derived->info.expr.arg2 != NULL && derived->info.expr.arg2->or_next == NULL)
	    {
	      derived_spec = parser_copy_tree (parser, derived->info.expr.arg2);
	    }

	  /* combine each range specs of two RANGE nodes */
	  qo_apply_range_intersection_helper (parser, node, sibling);

	  /* remove the sibling node if its range is empty (i.e. it was absorbed) */
	  if (sibling->info.expr.arg2 == NULL)
	    {
	      if (derived != NULL)
		{
		  if ((node_derived && sibling_derived)
		      || (derived_spec != NULL && qo_range_spec_equals (parser, node, derived_spec)))
		    {
		      /* merged range is still a LIKE proxy: keep it excluded */
		      PT_EXPR_INFO_SET_FLAG (node, PT_EXPR_INFO_LIKE_DERIVED_RANGE);
		    }
		  else
		    {
		      /* a real user bound tightened the range: count it normally */
		      PT_EXPR_INFO_CLEAR_FLAG (node, PT_EXPR_INFO_LIKE_DERIVED_RANGE);
		    }
		}

	      sibling_prev->next = sibling->next;
	      sibling->next = NULL;
	      /* sibling->or_next == NULL */
	      parser_free_tree (parser, sibling);
	    }
	  else
	    {
	      /* not merged: both terms keep their original flags, nothing to do */
	      sibling_prev = sibling_prev->next;
	    }
	  if (derived_spec != NULL)
	    {
	      parser_free_tree (parser, derived_spec);
	    }

	  if (node->info.expr.arg2 == NULL)
	    {
	      break;
	    }
	}

      /* remove the node if its range is empty */
      if (node->info.expr.arg2 == NULL)
	{
	  if (node_prev)
	    {
	      node_prev->next = node->next;
	    }
	  else
	    {
	      *wherep = node->next;
	    }

	  node->next = NULL;
	  location = node->info.expr.location;	/* save location */

	  /* node->or_next == NULL */
	  parser_free_tree (parser, node);

	  if (location == 0)
	    {
	      /* empty conjuctive make whole condition always false */
	      /* NOTICE: that is valid only when we handle one predicate terms in this function */
	      parser_free_tree (parser, *wherep);

	      /* make a single false node */
	      node = parser_new_node (parser, PT_VALUE);
	      if (node == NULL)
		{
		  PT_INTERNAL_ERROR (parser, "allocate new node");
		  return;
		}

	      node->type_enum = PT_TYPE_LOGICAL;
	      node->info.value.data_value.i = 0;
	      node->info.value.location = location;
	      (void) pt_value_to_db (parser, node);
	      *wherep = node;

	      return;
	    }
	  else
	    {
	      PT_NODE *prev, *next;

	      /* empty conjunctive is outer join ON condition. remove all nodes which have same location number */
	      prev = NULL;
	      node = *wherep;
	      while (node)
		{
		  if ((node->node_type == PT_EXPR && node->info.expr.location == location)
		      || (node->node_type == PT_VALUE && node->info.value.location == location))
		    {
		      next = node->next;
		      node->next = NULL;
		      parser_free_tree (parser, node);
		      if (prev)
			{
			  prev->next = next;
			}
		      else
			{
			  *wherep = next;
			}
		      node = next;
		    }
		  else
		    {
		      prev = node;
		      node = node->next;
		    }
		}

	      /* make a single false node and append it to WHERE list */
	      node = parser_new_node (parser, PT_VALUE);
	      if (node == NULL)
		{
		  PT_INTERNAL_ERROR (parser, "allocate new node");
		  return;
		}

	      node->type_enum = PT_TYPE_LOGICAL;
	      node->info.value.data_value.i = 0;
	      node->info.value.location = location;
	      (void) pt_value_to_db (parser, node);
	      node->next = *wherep;
	      *wherep = node;

	      /* re-traverse CNF list */
	      node_prev = node;
	    }
	}
      else
	{
	  node_prev = (node_prev) ? node_prev->next : *wherep;
	}
    }
}

/* bookkeeping for qo_or_extract_check_ref_pre () */
typedef struct qo_or_extract_ref_info QO_OR_EXTRACT_REF_INFO;
struct qo_or_extract_ref_info
{
  UINTPTR spec_id;		/* id of the spec being tested */
  bool refers_spec;		/* a column of the tested spec appears */
  bool refers_other;		/* a column of any other spec appears */
  bool is_unsafe;		/* contains a piece that must not be evaluated twice or out of place */
  PT_NODE *column;		/* when set, the one column of the spec a conjunct may reference */
  bool refers_other_column;	/* a column of the tested spec other than column appears */
  bool walk_past_unsafe;	/* note an unsafe piece and go on to its siblings, not into a subquery */
};

/*
 * qo_or_extract_check_ref_pre () - classify which specs an expression touches and whether it
 *				    is safe to duplicate as a derived scan filter
 *   return: node
 *   parser(in):
 *   node(in):
 *   arg(in/out): QO_OR_EXTRACT_REF_INFO
 *   continue_walk(in/out):
 */
static PT_NODE *
qo_or_extract_check_ref_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_OR_EXTRACT_REF_INFO *info = (QO_OR_EXTRACT_REF_INFO *) arg;

  if (node == NULL)
    {
      return node;
    }

  if (PT_IS_QUERY (node) || node->node_type == PT_METHOD_CALL)
    {
      /* evaluating a subquery or a method one extra time per scanned row is not free and may be
       * correlated; leave such terms alone */
      info->is_unsafe = true;
    }
  else if (node->node_type == PT_NAME)
    {
      if (node->info.name.meta_class == PT_PARAMETER)
	{
	  ;			/* an interpreter parameter behaves like a constant */
	}
      else if (node->info.name.spec_id == info->spec_id)
	{
	  info->refers_spec = true;
	  if (info->column != NULL && !pt_name_equal (parser, node, info->column))
	    {
	      info->refers_other_column = true;
	    }
	}
      else
	{
	  info->refers_other = true;
	}
    }
  else if (node->node_type == PT_EXPR)
    {
      switch (node->info.expr.op)
	{
	case PT_RAND:
	case PT_RANDOM:
	case PT_DRAND:
	case PT_DRANDOM:
	case PT_SYS_GUID:
	case PT_UUID:
	  /* a second evaluation draws a different value, so a duplicated filter could reject rows
	   * the original predicate accepts */
	case PT_CURRENT_VALUE:
	case PT_CURRENT_VALUE_BY_OID:
	case PT_NEXT_VALUE:
	  /* serial access has side effects */
	case PT_INST_NUM:
	case PT_ROWNUM:
	case PT_ORDERBY_NUM:
	  /* row-numbering terms are position dependent */
	case PT_LEVEL:
	case PT_PRIOR:
	case PT_CONNECT_BY_ROOT:
	case PT_SYS_CONNECT_BY_PATH:
	  /* hierarchy pseudo columns are only meaningful in their original place */
	case PT_DEFINE_VARIABLE:
	case PT_EVALUATE_VARIABLE:
	  /* session variables are order sensitive */
	  info->is_unsafe = true;
	  break;
	default:
	  break;
	}
    }

  if (info->is_unsafe)
    {
      if (!info->walk_past_unsafe)
	{
	  *continue_walk = PT_STOP_WALK;
	}
      else if (PT_IS_QUERY (node) || node->node_type == PT_METHOD_CALL)
	{
	  /* the columns a subquery reads are its own; the conjuncts after it still count */
	  *continue_walk = PT_LIST_WALK;
	}
    }

  return node;
}

/*
 * qo_or_extract_is_constant_side () - does this operand evaluate without reading a row?
 *   return: true for values, host variables, interpreter parameters and expressions over them
 *   node(in): operand of a comparison
 */
static bool
qo_or_extract_is_constant_side (PT_NODE * node)
{
  if (node == NULL)
    {
      return true;
    }

  switch (node->node_type)
    {
    case PT_VALUE:
    case PT_HOST_VAR:
      return true;
    case PT_NAME:
      /* an interpreter parameter behaves like a constant; a column does not */
      return node->info.name.meta_class == PT_PARAMETER;
    case PT_EXPR:
      /* an expression over constants alone is folded before execution */
      return qo_or_extract_is_constant_side (node->info.expr.arg1)
	&& qo_or_extract_is_constant_side (node->info.expr.arg2)
	&& qo_or_extract_is_constant_side (node->info.expr.arg3);
    default:
      return false;
    }
}

/*
 * qo_or_extract_is_cheap_restriction () - is this predicate no costlier than a column-vs-constant
 *					    compare?
 *   return: true for a bare column compared against constants
 *   conjunct(in): a leaf predicate of a derived factor
 *
 * Note: The derived predicate is implied by the original factor, so it never removes work from the
 *	 original evaluation -- it only earns its keep when the scan can turn it into a key range or
 *	 evaluate it about as cheaply as a column-vs-constant compare. Duplicating a conjunct that
 *	 computes something pays that computation again for every scanned row: a factor whose
 *	 branches are all of the form `c3 * (1 - c5) >= k` gains nothing from the copy unless an
 *	 index on that expression exists, and doubled the run time of a 1,000,000-row scan, 14.3 s
 *	 to 28.8 s. The extraction therefore prefers cheap conjuncts and falls back to every safe
 *	 one only when some disjunct has none, because a costly conjunct can still match a
 *	 function index; the same classification, applied to the final factor, decides whether it
 *	 may remain a plain data filter when no index adopts it (make_pred_from_plan () drops it
 *	 otherwise).
 */
static bool
qo_or_extract_is_cheap_restriction (PT_NODE * conjunct)
{
  PT_NODE *column, *other;

  if (conjunct == NULL || conjunct->node_type != PT_EXPR)
    {
      return false;
    }

  switch (conjunct->info.expr.op)
    {
    case PT_EQ:
    case PT_NE:
    case PT_LT:
    case PT_LE:
    case PT_GT:
    case PT_GE:
    case PT_RANGE:
    case PT_BETWEEN:
    case PT_NOT_BETWEEN:
    case PT_LIKE:
    case PT_IS_IN:
    case PT_IS_NULL:
    case PT_IS_NOT_NULL:
      break;
    default:
      /* anything else -- arithmetic, string functions, IS, NOT, boolean combinations -- either
       * cannot become a range or costs more per row than the filter saves */
      return false;
    }

  column = conjunct->info.expr.arg1;
  other = conjunct->info.expr.arg2;

  if (column == NULL || column->node_type != PT_NAME || column->info.name.meta_class == PT_PARAMETER)
    {
      /* the cheap side has to be a bare column: `f (c) > 1` computes per row, and
       * pt_convert_to_range () has already normalized the operand order where it can */
      return false;
    }

  if (conjunct->info.expr.op == PT_RANGE)
    {
      /* arg2 is the list of range items chained through or_next, each holding its bounds in
       * arg1/arg2 */
      PT_NODE *item;

      for (item = other; item != NULL; item = item->or_next)
	{
	  if (item->node_type != PT_EXPR || !qo_or_extract_is_constant_side (item->info.expr.arg1)
	      || !qo_or_extract_is_constant_side (item->info.expr.arg2))
	    {
	      return false;
	    }
	}
      return true;
    }

  if (conjunct->info.expr.op == PT_IS_IN)
    {
      /* the IN list: every element must be constant-like.  qo_rewrite_terms () then folds the
       * derived copy into a RANGE term an index can adopt, exactly like a hand-written IN */
      PT_NODE *item;

      for (item = other; item != NULL; item = item->next)
	{
	  if (!qo_or_extract_is_constant_side (item))
	    {
	      return false;
	    }
	}
      return true;
    }

  return qo_or_extract_is_constant_side (other) && qo_or_extract_is_constant_side (conjunct->info.expr.arg3);
}

/*
 * qo_or_extract_restriction_column () - the column a cheap single-column restriction is over
 *   return: the column, or NULL when the predicate is not such a restriction
 *   parser(in):
 *   conjunct(in): a conjunct of a disjunct
 *
 * Note: a cheap restriction (qo_or_extract_is_cheap_restriction ()), or a disjunction of cheap
 *	 restrictions over one column -- pt_cnf () keeps `(a = 1 or a = 2)` inside a factor as a
 *	 PT_OR tree, and it is as much a key range on a as `a = 1` is.
 */
static PT_NODE *
qo_or_extract_restriction_column (PARSER_CONTEXT * parser, PT_NODE * conjunct)
{
  PT_NODE *lhs, *rhs;

  if (conjunct == NULL || conjunct->node_type != PT_EXPR || conjunct->or_next != NULL)
    {
      return NULL;
    }

  if (conjunct->info.expr.op == PT_OR)
    {
      lhs = qo_or_extract_restriction_column (parser, conjunct->info.expr.arg1);
      rhs = qo_or_extract_restriction_column (parser, conjunct->info.expr.arg2);
      return (lhs != NULL && rhs != NULL && pt_name_equal (parser, lhs, rhs)) ? lhs : NULL;
    }

  return qo_or_extract_is_cheap_restriction (conjunct) ? conjunct->info.expr.arg1 : NULL;
}

/*
 * qo_or_extract_or_tree_to_list () - turn a PT_OR tree into the or_next chain of its disjuncts
 *   return: the head of the chain
 *   parser(in):
 *   node(in): a PT_OR tree of restrictions over one column (qo_or_extract_restriction_column ())
 */
static PT_NODE *
qo_or_extract_or_tree_to_list (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *lhs, *rhs, *tail;

  if (node->node_type != PT_EXPR || node->info.expr.op != PT_OR)
    {
      return node;
    }

  lhs = qo_or_extract_or_tree_to_list (parser, node->info.expr.arg1);
  rhs = qo_or_extract_or_tree_to_list (parser, node->info.expr.arg2);
  node->info.expr.arg1 = node->info.expr.arg2 = NULL;
  parser_free_node (parser, node);

  for (tail = lhs; tail->or_next != NULL; tail = tail->or_next)
    {
      ;
    }
  tail->or_next = rhs;

  return lhs;
}

/*
 * qo_or_derived_shape_is_cheap () - is every leaf predicate of a derived factor a bare column
 *				     compared against constants?
 *   return: true when evaluating the factor per scanned row costs no more than such compares
 *   factor(in): a WHERE CNF element built by qo_extract_or_restrictions (), after the term-level
 *		 rewrites; AND/OR structure may appear as nested expressions or as or_next chains
 */
static bool
qo_or_derived_shape_is_cheap (PT_NODE * factor)
{
  PT_NODE *node;

  for (node = factor; node != NULL; node = node->or_next)
    {
      if (node->node_type == PT_VALUE)
	{
	  continue;		/* a folded constant costs nothing */
	}
      if (node->node_type != PT_EXPR)
	{
	  return false;
	}
      if (node->info.expr.op == PT_AND || node->info.expr.op == PT_OR)
	{
	  if (!qo_or_derived_shape_is_cheap (node->info.expr.arg1)
	      || !qo_or_derived_shape_is_cheap (node->info.expr.arg2))
	    {
	      return false;
	    }
	}
      else if (!qo_or_extract_is_cheap_restriction (node))
	{
	  return false;
	}
    }

  return true;
}

/*
 * qo_or_extract_flatten () - flatten a PT_AND/PT_OR tree into an array of operand expressions
 *   return: number of operands collected so far, or -1 when there are more than max_cnt
 *   expr(in): boolean expression tree
 *   op(in): PT_AND or PT_OR
 *   out(out): operand array of size max_cnt (may be NULL to only count)
 *   cnt(in): operands collected before this call
 *   max_cnt(in):
 */
static int
qo_or_extract_flatten (PT_NODE * expr, PT_OP_TYPE op, PT_NODE ** out, int cnt, int max_cnt)
{
  if (expr != NULL && expr->node_type == PT_EXPR && expr->info.expr.op == op)
    {
      cnt = qo_or_extract_flatten (expr->info.expr.arg1, op, out, cnt, max_cnt);
      if (cnt < 0)
	{
	  return -1;
	}
      return qo_or_extract_flatten (expr->info.expr.arg2, op, out, cnt, max_cnt);
    }

  if (cnt >= max_cnt)
    {
      return -1;
    }
  if (out != NULL)
    {
      out[cnt] = expr;
    }
  return cnt + 1;
}

/*
 * qo_or_extract_volatile_pre () - a piece whose second evaluation differs from the first, or has a side effect
 */
static PT_NODE *
qo_or_extract_volatile_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  bool *is_volatile = (bool *) arg;

  if (node->node_type == PT_METHOD_CALL)
    {
      *is_volatile = true;
    }
  else if (node->node_type == PT_EXPR)
    {
      switch (node->info.expr.op)
	{
	case PT_RAND:
	case PT_RANDOM:
	case PT_DRAND:
	case PT_DRANDOM:
	case PT_SYS_GUID:
	case PT_UUID:
	case PT_CURRENT_VALUE:
	case PT_CURRENT_VALUE_BY_OID:
	case PT_NEXT_VALUE:
	case PT_INST_NUM:
	case PT_ROWNUM:
	case PT_ORDERBY_NUM:
	case PT_LEVEL:
	case PT_PRIOR:
	case PT_CONNECT_BY_ROOT:
	case PT_SYS_CONNECT_BY_PATH:
	case PT_DEFINE_VARIABLE:
	case PT_EVALUATE_VARIABLE:
	  *is_volatile = true;
	  break;
	default:
	  break;
	}
    }

  if (*is_volatile)
    {
      *continue_walk = PT_STOP_WALK;
    }
  return node;
}

/*
 * qo_or_extract_subquery_conjunct_ok () - may a conjunct holding a subquery join the restriction on one spec?
 *   return: true when it reads the spec, no other spec of the statement, and nothing volatile, the subquery
 *	     included
 *   parser(in):
 *   conjunct(in):
 *   spec_id(in):
 *   spec_list(in): FROM specs of the current statement
 *
 * Note: the clauses of a distributed factor held such conjuncts, y.a in (select z.a from z) or y.c like 'V1%',
 *	 and the scan of the spec evaluated them as its filter; the subquery is evaluated again in the factor,
 *	 as it was in the clauses the factor was distributed into.
 */
static bool
qo_or_extract_subquery_conjunct_ok (PARSER_CONTEXT * parser, PT_NODE * conjunct, UINTPTR spec_id, PT_NODE * spec_list)
{
  PT_NODE *spec;
  UINTPTR ref;
  bool is_volatile = false;

  (void) parser_walk_tree (parser, conjunct, qo_or_extract_volatile_pre, &is_volatile, NULL, NULL);
  if (is_volatile)
    {
      return false;
    }

  ref = spec_id;
  (void) parser_walk_tree (parser, conjunct, pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
  if (ref != 0)
    {
      return false;		/* does not read the spec */
    }

  for (spec = spec_list; spec != NULL; spec = spec->next)
    {
      if (spec->node_type != PT_SPEC || spec->info.spec.id == spec_id)
	{
	  continue;
	}
      ref = spec->info.spec.id;
      (void) parser_walk_tree (parser, conjunct, pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
      if (ref == 0)
	{
	  return false;		/* reads another spec */
	}
    }

  return true;
}

/*
 * qo_or_extract_build_for_spec () - conjunction of the copies of the conjuncts of one disjunct
 *				     that reference only the given spec
 *   return: newly built expression, or NULL when the disjunct has no usable conjunct
 *   parser(in):
 *   disjunct(in): one disjunct of a CNF OR factor; may itself be an AND tree
 *   spec_id(in):
 *   column(in): when not NULL, keep only the conjuncts over this one column of the spec
 *   cheap_only(in): keep only conjuncts no costlier than a column-vs-constant compare
 *   spec_list(in): FROM specs of the current statement, or NULL: a conjunct holding a subquery joins the
 *		   restriction when it reads the spec alone (qo_or_extract_subquery_conjunct_ok ())
 *
 * Note: a conjunct that must not be evaluated twice (a subquery, rand () ...) is left out; the
 *	 restriction built from the others is still implied by the disjunct.
 */
static PT_NODE *
qo_or_extract_build_for_spec (PARSER_CONTEXT * parser, PT_NODE * disjunct, UINTPTR spec_id, PT_NODE * column,
			      bool cheap_only, PT_NODE * spec_list)
{
#define QO_OR_EXTRACT_MAX_CONJUNCTS PT_CNF_KEEP_MAX_CONJUNCTS
  PT_NODE *conjuncts[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *result = NULL, *copied;
  QO_OR_EXTRACT_REF_INFO info;
  int cnt, i;

  cnt = qo_or_extract_flatten (disjunct, PT_AND, conjuncts, 0, QO_OR_EXTRACT_MAX_CONJUNCTS);
  if (cnt < 0)
    {
      return NULL;
    }

  for (i = 0; i < cnt; i++)
    {
      info.spec_id = spec_id;
      info.refers_spec = false;
      info.refers_other = false;
      info.is_unsafe = false;
      info.column = column;
      info.refers_other_column = false;
      info.walk_past_unsafe = false;
      (void) parser_walk_tree (parser, conjuncts[i], qo_or_extract_check_ref_pre, &info, NULL, NULL);

      if (info.is_unsafe)
	{
	  if (spec_list == NULL || column != NULL || cheap_only
	      || !qo_or_extract_subquery_conjunct_ok (parser, conjuncts[i], spec_id, spec_list))
	    {
	      continue;		/* evaluated only in the original factor */
	    }
	}
      else if (!info.refers_spec || info.refers_other || info.refers_other_column)
	{
	  continue;		/* not a single-spec (single-column) conjunct of this spec */
	}
      if (cheap_only && qo_or_extract_restriction_column (parser, conjuncts[i]) == NULL)
	{
	  continue;		/* the first pass keeps only what a scan evaluates cheaply */
	}

      copied = parser_copy_tree (parser, conjuncts[i]);
      if (copied == NULL)
	{
	  return NULL;
	}

      if (result == NULL)
	{
	  result = copied;
	}
      else
	{
	  result = pt_and (parser, result, copied);
	  if (result == NULL)
	    {
	      return NULL;
	    }
	}
    }

  return result;
#undef QO_OR_EXTRACT_MAX_CONJUNCTS
}

/* the most disjuncts of an OR factor qo_extract_or_restrictions () derives restrictions from */
#define QO_OR_EXTRACT_MAX_DISJUNCTS PT_CNF_KEEP_MAX_DISJUNCTS

/*
 * qo_or_extract_join_parts () - the disjunction of the restrictions derived from each disjunct
 *   return: the derived factor, or NULL when a node cannot be allocated
 *   parser(in):
 *   parts(in): one derived restriction per disjunct
 *   dis_cnt(in):
 *   location(in): the location of the factor they come from
 *
 * Note: single-predicate contributions chain through or_next -- the CNF shape of a disjunction --
 *	 so qo_convert_to_range () can merge them into one RANGE term, which is what lets an index
 *	 (notably a function index on a costly expression) adopt the derived factor.  An AND-tree
 *	 contribution is not an or_next literal, so such factors keep the nested-OR shape and can
 *	 only serve as data filters.  The location of the factor goes to every piece: a factor from
 *	 a join's ON condition derives restrictions evaluated at that join, as the factor is.
 */
static PT_NODE *
qo_or_extract_join_parts (PARSER_CONTEXT * parser, PT_NODE ** parts, int dis_cnt, short location)
{
  PT_NODE *ors, *or_node, *tail;
  bool all_single = true;
  int i;

  for (i = 0; i < dis_cnt; i++)
    {
      if (qo_or_extract_restriction_column (parser, parts[i]) != NULL)
	{
	  /* `a = 1 or a = 2` taken whole from a disjunct: its disjuncts join the chain */
	  parts[i] = qo_or_extract_or_tree_to_list (parser, parts[i]);
	}
      for (tail = parts[i]; tail != NULL; tail = tail->or_next)
	{
	  if (tail->node_type == PT_EXPR)
	    {
	      tail->info.expr.location = location;
	    }
	}
      if (parts[i]->node_type == PT_EXPR && (parts[i]->info.expr.op == PT_AND || parts[i]->info.expr.op == PT_OR))
	{
	  all_single = false;
	}
    }

  ors = parts[0];
  if (all_single)
    {
      for (i = 0; i < dis_cnt - 1; i++)
	{
	  for (tail = parts[i]; tail->or_next != NULL; tail = tail->or_next)
	    {
	      ;
	    }
	  tail->or_next = parts[i + 1];
	}
      return ors;
    }

  for (i = 1; i < dis_cnt; i++)
    {
      or_node = parser_new_node (parser, PT_EXPR);
      if (or_node == NULL)
	{
	  return NULL;
	}
      or_node->info.expr.op = PT_OR;
      /* as qo_convert_to_range_helper () does for the predicate nodes it builds */
      or_node->type_enum = PT_TYPE_LOGICAL;
      or_node->info.expr.location = location;
      or_node->info.expr.arg1 = ors;
      or_node->info.expr.arg2 = parts[i];
      ors = or_node;
    }

  return ors;
}

/*
 * qo_or_extract_has_null_test () - does a single-column restriction test the column for NULL?
 *   return: true when a disjunct is IS NULL or IS NOT NULL
 *   node(in): a restriction accepted by qo_or_extract_restriction_column ()
 *
 * Note: a B-tree holds no NULL key, so a disjunction with such a disjunct is no key range, and
 *	 the restriction derived from it would serve neither an index nor the estimate.
 */
static bool
qo_or_extract_has_null_test (PT_NODE * node)
{
  if (node->info.expr.op == PT_OR)
    {
      return qo_or_extract_has_null_test (node->info.expr.arg1) || qo_or_extract_has_null_test (node->info.expr.arg2);
    }

  return node->info.expr.op == PT_IS_NULL || node->info.expr.op == PT_IS_NOT_NULL;
}

/*
 * qo_or_extract_fold_column_part () - fold the restrictions a disjunct puts on one column into
 *				       one range
 *   return: a RANGE term, or NULL when they do not fold into one
 *   parser(in):
 *   part(in): the conjunction of a disjunct's restrictions over one column
 *		(qo_or_extract_build_for_spec () with a column); left intact
 *
 * Note: a disjunct that bounds the column on both sides, `d >= 10 and d < 20`, is no single
 *	 restriction, yet it is one key range.  Distributing the factor used to reach it through
 *	 qo_convert_to_range () and the range intersection; the same two rewrites fold a copy here.
 */
static PT_NODE *
qo_or_extract_fold_column_part (PARSER_CONTEXT * parser, PT_NODE * part)
{
#define QO_OR_EXTRACT_MAX_CONJUNCTS PT_CNF_KEEP_MAX_CONJUNCTS
  PT_NODE *conjuncts[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *list = NULL, *copied;
  int cnt, i;

  cnt = qo_or_extract_flatten (part, PT_AND, conjuncts, 0, QO_OR_EXTRACT_MAX_CONJUNCTS);
  if (cnt < 2)
    {
      return NULL;
    }

  for (i = cnt - 1; i >= 0; i--)
    {
      copied = parser_copy_tree (parser, conjuncts[i]);
      if (copied == NULL)
	{
	  parser_free_tree (parser, list);
	  return NULL;
	}
      copied->next = list;
      list = copied;
    }

  qo_convert_to_range (parser, &list);
  qo_apply_range_intersection (parser, &list);
  if (list != NULL && list->next == NULL && list->or_next == NULL && PT_IS_EXPR_NODE_WITH_OPERATOR (list, PT_RANGE)
      && qo_or_extract_restriction_column (parser, list) != NULL)
    {
      return list;
    }

  parser_free_tree (parser, list);
  return NULL;
#undef QO_OR_EXTRACT_MAX_CONJUNCTS
}

/*
 * qo_or_extract_merge_ranges () - merge the RANGE terms of a derived disjunction into one
 *   return: the disjunction
 *   parser(in):
 *   chain(in/out): a derived per-column disjunction chained through or_next
 *
 * Note: qo_convert_to_range () folds comparisons into a RANGE but leaves two RANGE terms side
 *	 by side, and an or_next chain of them is no key range.  Their item lists join into the
 *	 first, as the range intersection gives the distributed factor.
 */
static PT_NODE *
qo_or_extract_merge_ranges (PARSER_CONTEXT * parser, PT_NODE * chain)
{
  PT_NODE *range = NULL, *node, *prev = NULL, *next, *tail;

  for (node = chain; node != NULL; node = next)
    {
      next = node->or_next;
      if (!PT_IS_EXPR_NODE_WITH_OPERATOR (node, PT_RANGE) || node->info.expr.arg2 == NULL)
	{
	  prev = node;
	  continue;
	}
      if (range == NULL)
	{
	  range = prev = node;
	  continue;
	}

      for (tail = range->info.expr.arg2; tail->or_next != NULL; tail = tail->or_next)
	{
	  ;
	}
      tail->or_next = node->info.expr.arg2;
      node->info.expr.arg2 = NULL;
      node->or_next = NULL;
      prev->or_next = next;
      parser_free_tree (parser, node);
    }

  return chain;
}

/*
 * qo_or_extract_for_columns () - derive the per-column restrictions of one spec from an OR factor
 *   return: the derived factors, chained through next
 *   parser(in):
 *   disjuncts(in):
 *   dis_cnt(in):
 *   spec_id(in):
 *   location(in): the location of the factor
 *
 * Note: for a column C of the spec, when every disjunct holds a cheap conjunct over C alone, the
 *	 disjunction of those conjuncts is implied by the factor and is a key range on C -- the
 *	 restriction pt_cnf () used to get by distributing the factor into clauses.  Only
 *	 single-predicate contributions are taken: they are what an index can adopt.
 */
static PT_NODE *
qo_or_extract_for_columns (PARSER_CONTEXT * parser, PT_NODE ** disjuncts, int dis_cnt, UINTPTR spec_id, short location)
{
#define QO_OR_EXTRACT_MAX_CONJUNCTS PT_CNF_KEEP_MAX_CONJUNCTS
  PT_NODE *conjuncts[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *columns[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *parts[QO_OR_EXTRACT_MAX_DISJUNCTS];
  PT_NODE *column, *derived, *folded, *result = NULL;
  int cnt, ncols = 0, c, i, j;
  bool ok;

  cnt = qo_or_extract_flatten (disjuncts[0], PT_AND, conjuncts, 0, QO_OR_EXTRACT_MAX_CONJUNCTS);
  for (i = 0; i < cnt; i++)
    {
      /* the candidate columns: those a cheap conjunct of the first disjunct is over */
      column = qo_or_extract_restriction_column (parser, conjuncts[i]);
      if (column == NULL || column->info.name.spec_id != spec_id)
	{
	  continue;
	}
      for (c = 0; c < ncols && !pt_name_equal (parser, columns[c], column); c++)
	{
	  ;
	}
      if (c == ncols)
	{
	  columns[ncols++] = column;
	}
    }

  for (c = 0; c < ncols; c++)
    {
      ok = true;
      for (i = 0; i < dis_cnt && ok; i++)
	{
	  parts[i] = qo_or_extract_build_for_spec (parser, disjuncts[i], spec_id, columns[c], true, NULL);
	  if (parts[i] != NULL && qo_or_extract_restriction_column (parser, parts[i]) == NULL)
	    {
	      folded = qo_or_extract_fold_column_part (parser, parts[i]);
	      if (folded != NULL)
		{
		  parser_free_tree (parser, parts[i]);
		  parts[i] = folded;
		}
	    }
	  ok = (parts[i] != NULL && qo_or_extract_restriction_column (parser, parts[i]) != NULL
		&& !qo_or_extract_has_null_test (parts[i]));
	}
      if (!ok)
	{
	  for (j = 0; j < i; j++)
	    {
	      parser_free_tree (parser, parts[j]);
	    }
	  continue;
	}

      derived = qo_or_extract_join_parts (parser, parts, dis_cnt, location);
      if (derived != NULL)
	{
	  derived = qo_or_extract_merge_ranges (parser, derived);
	  result = parser_append_node (derived, result);
	}
    }

  return result;
#undef QO_OR_EXTRACT_MAX_CONJUNCTS
}

/*
 * qo_or_extract_build_outer () - conjunction of the copies of the conjuncts of one disjunct that read
 *				  only the columns of an enclosing query
 *   return: newly built expression, or NULL when the disjunct has no such conjunct
 *   parser(in):
 *   disjunct(in): one disjunct of a CNF OR factor; may itself be an AND tree
 *   spec_list(in): FROM specs of the current statement
 */
static PT_NODE *
qo_or_extract_build_outer (PARSER_CONTEXT * parser, PT_NODE * disjunct, PT_NODE * spec_list)
{
#define QO_OR_EXTRACT_MAX_CONJUNCTS PT_CNF_KEEP_MAX_CONJUNCTS
  PT_NODE *conjuncts[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *result = NULL, *copied, *spec;
  QO_OR_EXTRACT_REF_INFO info;
  UINTPTR ref;
  int cnt, i;

  cnt = qo_or_extract_flatten (disjunct, PT_AND, conjuncts, 0, QO_OR_EXTRACT_MAX_CONJUNCTS);
  if (cnt < 0)
    {
      return NULL;
    }

  for (i = 0; i < cnt; i++)
    {
      /* no spec has id 0: refers_other notes any column, of this query or of an enclosing one */
      info.spec_id = 0;
      info.refers_spec = false;
      info.refers_other = false;
      info.is_unsafe = false;
      info.column = NULL;
      info.refers_other_column = false;
      info.walk_past_unsafe = false;
      (void) parser_walk_tree (parser, conjuncts[i], qo_or_extract_check_ref_pre, &info, NULL, NULL);
      if (info.is_unsafe || !info.refers_other)
	{
	  continue;
	}

      for (spec = spec_list; spec != NULL; spec = spec->next)
	{
	  if (spec->node_type != PT_SPEC)
	    {
	      continue;
	    }
	  ref = spec->info.spec.id;
	  (void) parser_walk_tree (parser, conjuncts[i], pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
	  if (ref == 0)
	    {
	      break;
	    }
	}
      if (spec != NULL)
	{
	  continue;		/* reads a table of this query */
	}

      copied = parser_copy_tree (parser, conjuncts[i]);
      if (copied == NULL)
	{
	  return NULL;
	}
      result = (result == NULL) ? copied : pt_and (parser, result, copied);
      if (result == NULL)
	{
	  return NULL;
	}
    }

  return result;
#undef QO_OR_EXTRACT_MAX_CONJUNCTS
}

/*
 * qo_or_extract_join_key () - is a conjunct an equality of a column of the spec to an expression
 *			       over other specs?
 *   return: a copy of the conjunct with the column on the left, or NULL
 *   parser(in):
 *   conjunct(in): a conjunct of a disjunct
 *   spec_id(in):
 *   column(in): when not NULL, the column the equality has to be over
 */
static PT_NODE *
qo_or_extract_join_key (PARSER_CONTEXT * parser, PT_NODE * conjunct, UINTPTR spec_id, PT_NODE * column)
{
  QO_OR_EXTRACT_REF_INFO info;
  PT_NODE *attr, *other, *copied;
  int side;

  if (conjunct == NULL || !PT_IS_EXPR_NODE_WITH_OPERATOR (conjunct, PT_EQ) || conjunct->or_next != NULL)
    {
      return NULL;
    }

  for (side = 0; side < 2; side++)
    {
      attr = (side == 0) ? conjunct->info.expr.arg1 : conjunct->info.expr.arg2;
      other = (side == 0) ? conjunct->info.expr.arg2 : conjunct->info.expr.arg1;
      if (!pt_is_attr (attr) || attr->node_type != PT_NAME || attr->info.name.spec_id != spec_id)
	{
	  continue;
	}
      if (column != NULL && !pt_name_equal (parser, attr, column))
	{
	  continue;
	}

      info.spec_id = spec_id;
      info.refers_spec = false;
      info.refers_other = false;
      info.is_unsafe = false;
      info.column = NULL;
      info.refers_other_column = false;
      info.walk_past_unsafe = false;
      (void) parser_walk_tree (parser, other, qo_or_extract_check_ref_pre, &info, NULL, NULL);
      if (info.is_unsafe || info.refers_spec || !info.refers_other)
	{
	  continue;		/* a constant side is a restriction (qo_or_extract_for_columns ()) */
	}

      copied = parser_copy_tree (parser, conjunct);
      if (copied != NULL && side == 1)
	{
	  other = copied->info.expr.arg1;
	  copied->info.expr.arg1 = copied->info.expr.arg2;
	  copied->info.expr.arg2 = other;
	}
      return copied;
    }

  return NULL;
}

/*
 * qo_or_extract_join_keys () - derive the join keys of one spec from an OR factor
 *   return: the derived factors, chained through next
 *   parser(in):
 *   disjuncts(in):
 *   dis_cnt(in):
 *   spec_id(in):
 *   location(in): the location of the factor
 *
 * Note: for a column C of the spec, when every disjunct equates C to an expression over other
 *	 specs, (t.a = u.a and u.f = 1) or (t.a = u.b and u.f = 2), the disjunction of those
 *	 equalities is implied by the factor, and the range conversion makes it a join term with a
 *	 key range on C, t.a range (u.a =, u.b =), the term an index join on C is planned with.  It is
 *	 the clause pt_cnf () used to get by distributing the factor.  The join product skips an
 *	 OR-derived term, so the term adds an access path and leaves the join estimate alone.
 */
static PT_NODE *
qo_or_extract_join_keys (PARSER_CONTEXT * parser, PT_NODE ** disjuncts, int dis_cnt, UINTPTR spec_id, short location)
{
#define QO_OR_EXTRACT_MAX_CONJUNCTS PT_CNF_KEEP_MAX_CONJUNCTS
  PT_NODE *conjuncts[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *columns[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *parts[QO_OR_EXTRACT_MAX_DISJUNCTS];
  PT_NODE *key, *attr, *derived, *result = NULL;
  int cnt, ncols = 0, c, i, j, k;

  cnt = qo_or_extract_flatten (disjuncts[0], PT_AND, conjuncts, 0, QO_OR_EXTRACT_MAX_CONJUNCTS);
  for (i = 0; i < cnt; i++)
    {
      /* the candidate columns: those an equality of the first disjunct joins */
      key = qo_or_extract_join_key (parser, conjuncts[i], spec_id, NULL);
      if (key == NULL)
	{
	  continue;
	}
      for (c = 0; c < ncols && !pt_name_equal (parser, columns[c], key->info.expr.arg1); c++)
	{
	  ;
	}
      if (c == ncols)
	{
	  /* the column of the conjunct itself, which outlives the copy */
	  attr = conjuncts[i]->info.expr.arg1;
	  if (attr->node_type != PT_NAME || attr->info.name.spec_id != spec_id
	      || !pt_name_equal (parser, attr, key->info.expr.arg1))
	    {
	      attr = conjuncts[i]->info.expr.arg2;
	    }
	  columns[ncols++] = attr;
	}
      parser_free_tree (parser, key);
    }

  for (c = 0; c < ncols; c++)
    {
      for (i = 0; i < dis_cnt; i++)
	{
	  parts[i] = NULL;
	  cnt = qo_or_extract_flatten (disjuncts[i], PT_AND, conjuncts, 0, QO_OR_EXTRACT_MAX_CONJUNCTS);
	  for (k = 0; k < cnt && parts[i] == NULL; k++)
	    {
	      parts[i] = qo_or_extract_join_key (parser, conjuncts[k], spec_id, columns[c]);
	    }
	  if (parts[i] == NULL)
	    {
	      break;		/* a disjunct without such an equality: no join key on this column */
	    }
	}
      if (i < dis_cnt)
	{
	  for (j = 0; j < i; j++)
	    {
	      parser_free_tree (parser, parts[j]);
	    }
	  continue;
	}

      derived = qo_or_extract_join_parts (parser, parts, dis_cnt, location);
      if (derived != NULL)
	{
	  result = parser_append_node (derived, result);
	}
    }

  return result;
#undef QO_OR_EXTRACT_MAX_CONJUNCTS
}

/* bookkeeping for qo_or_extract_collect_columns () */
typedef struct qo_or_extract_columns QO_OR_EXTRACT_COLUMNS;
struct qo_or_extract_columns
{
  UINTPTR spec_id;
  PT_NODE **columns;
  int cnt;
  int max;
};

/*
 * qo_or_extract_collect_columns () - collect the distinct columns of one spec an expression reads
 */
static PT_NODE *
qo_or_extract_collect_columns (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  QO_OR_EXTRACT_COLUMNS *info = (QO_OR_EXTRACT_COLUMNS *) arg;
  int c;

  if (PT_IS_QUERY (node))
    {
      *continue_walk = PT_LIST_WALK;
      return node;
    }
  if (node->node_type != PT_NAME || node->info.name.spec_id != info->spec_id
      || node->info.name.meta_class == PT_PARAMETER || !pt_is_attr (node))
    {
      return node;
    }
  for (c = 0; c < info->cnt && !pt_name_equal (parser, info->columns[c], node); c++)
    {
      ;
    }
  if (c == info->cnt && info->cnt < info->max)
    {
      info->columns[info->cnt++] = node;
    }

  return node;
}

/*
 * qo_or_extract_key_filters () - derive, per column of one spec, the condition an index on that column can
 *				  check on its keys
 *   return: the derived factors, chained through next
 *   parser(in):
 *   disjuncts(in):
 *   dis_cnt(in):
 *   spec_id(in):
 *   location(in): the location of the factor
 *
 * Note: for a column C of the spec, each disjunct keeps the conjuncts that read no other column of the spec --
 *	 conjuncts over C, over other specs, over an enclosing query -- and the disjunction of those is implied by
 *	 the factor.  Where the other specs are bound, as for the inner of a nested-loop join or a correlated
 *	 subquery, an index on C checks it on its keys before it reads a row: the key filter the clauses of the
 *	 distributed factor used to give, (x.c like '%1' or y.a = 7) for (x.c like '%1' and y.id <> 0) or
 *	 (y.a = 7 and y.b > 0).  A condition a restriction on C alone or a join key already is, is left to
 *	 qo_or_extract_for_columns () and qo_or_extract_join_keys ().
 */
static PT_NODE *
qo_or_extract_key_filters (PARSER_CONTEXT * parser, PT_NODE ** disjuncts, int dis_cnt, UINTPTR spec_id, short location)
{
#define QO_OR_EXTRACT_MAX_CONJUNCTS PT_CNF_KEEP_MAX_CONJUNCTS
  PT_NODE *conjuncts[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *columns[QO_OR_EXTRACT_MAX_CONJUNCTS];
  PT_NODE *parts[QO_OR_EXTRACT_MAX_DISJUNCTS];
  PT_NODE *copied, *derived, *result = NULL;
  QO_OR_EXTRACT_COLUMNS col_info;
  QO_OR_EXTRACT_REF_INFO info;
  int cnt, c, i, j, k, n_kept;
  bool reads_column, reads_other, mixed;

  col_info.spec_id = spec_id;
  col_info.columns = columns;
  col_info.cnt = 0;
  col_info.max = QO_OR_EXTRACT_MAX_CONJUNCTS;
  (void) parser_walk_tree (parser, disjuncts[0], qo_or_extract_collect_columns, &col_info, NULL, NULL);

  for (c = 0; c < col_info.cnt; c++)
    {
      reads_column = reads_other = mixed = false;
      for (i = 0; i < dis_cnt; i++)
	{
	  parts[i] = NULL;
	  n_kept = 0;
	  cnt = qo_or_extract_flatten (disjuncts[i], PT_AND, conjuncts, 0, QO_OR_EXTRACT_MAX_CONJUNCTS);
	  for (k = 0; k < cnt; k++)
	    {
	      info.spec_id = spec_id;
	      info.refers_spec = false;
	      info.refers_other = false;
	      info.is_unsafe = false;
	      info.column = columns[c];
	      info.refers_other_column = false;
	      info.walk_past_unsafe = false;
	      (void) parser_walk_tree (parser, conjuncts[k], qo_or_extract_check_ref_pre, &info, NULL, NULL);
	      if (info.is_unsafe || info.refers_other_column || (!info.refers_spec && !info.refers_other))
		{
		  continue;	/* not checked twice, another column of the spec, or a constant */
		}

	      copied = parser_copy_tree (parser, conjuncts[k]);
	      if (copied == NULL)
		{
		  break;
		}
	      parts[i] = (parts[i] == NULL) ? copied : pt_and (parser, parts[i], copied);
	      n_kept++;
	      reads_column = reads_column || info.refers_spec;
	      reads_other = reads_other || info.refers_other;
	      mixed = mixed || !info.refers_spec || info.refers_other;
	    }
	  if (parts[i] == NULL)
	    {
	      break;		/* a disjunct with nothing an index on the column can check */
	    }
	  mixed = mixed || n_kept > 1;
	}

      /* it has to read the column, and something a restriction on the column alone cannot hold */
      if (i < dis_cnt || !reads_column || !reads_other || !mixed)
	{
	  for (j = 0; j < i && j < dis_cnt; j++)
	    {
	      parser_free_tree (parser, parts[j]);
	    }
	  if (i < dis_cnt && parts[i] != NULL)
	    {
	      parser_free_tree (parser, parts[i]);
	    }
	  continue;
	}

      derived = qo_or_extract_join_parts (parser, parts, dis_cnt, location);
      if (derived != NULL)
	{
	  result = parser_append_node (derived, result);
	}
    }

  return result;
#undef QO_OR_EXTRACT_MAX_CONJUNCTS
}

/*
 * qo_or_extract_mark_derived () - mark a derived factor for the optimizer
 *   return:
 *   derived(in/out): a derived factor, after the term-level rewrites
 *   index_only(in): the factor serves an index alone, never a plain data filter
 */
static void
qo_or_extract_mark_derived (PT_NODE * derived, bool index_only)
{
  if (derived->node_type != PT_EXPR)
    {
      return;
    }

  PT_EXPR_INFO_SET_FLAG (derived, PT_EXPR_INFO_OR_DERIVED);
  if (index_only)
    {
      /* a key range on one column: qo_derived_term_origin () pairs it on its own node */
      PT_EXPR_INFO_SET_FLAG (derived, PT_EXPR_INFO_OR_DERIVED_COLUMN);
    }
  if (index_only || !qo_or_derived_shape_is_cheap (derived))
    {
      PT_EXPR_INFO_SET_FLAG (derived, PT_EXPR_INFO_OR_DERIVED_EXPENSIVE);
    }
  /* a later rewrite pass re-runs pt_cnf () on the WHERE; the original factors carry CNF_DONE from
   * their own conversion, but without it here that pass would treat the derived factor as a fresh
   * one.  The derived factor is designed to stay whole: one implied term, judged against the plan */
  PT_EXPR_INFO_SET_FLAG (derived, PT_EXPR_INFO_CNF_DONE);
}

/*
 * qo_extract_or_restrictions () - derive single-spec scan filters and key ranges from OR terms
 *   return:
 *   parser(in):
 *   spec_list(in): FROM specs of the current statement
 *   wherep(in/out): WHERE in CNF
 *
 * Note: For a CNF factor of the form (A1 and B1 and ...) or (A2 and B2 and ...) or ..., where
 *	 every disjunct contains at least one conjunct referencing only one particular spec S
 *	 (the A's), the disjunction (A1 or A2 or ...) is implied by the original factor: any row
 *	 combination accepted by the factor satisfies some disjunct, hence that disjunct's A part.
 *	 Appending it to the WHERE clause therefore never changes the result, while it gives the
 *	 scan of S a data filter (sarg) the original multi-spec factor cannot provide, and with it
 *	 an index/cardinality opportunity.  TPC-H Q19 is the canonical shape: without this the
 *	 part table gets no filter at all from the brand/container/size branches and every plan
 *	 has to carry the full table through the join.
 *
 *	 The same holds per column: when every disjunct restricts one column C of S on its own,
 *	 the disjunction of those restrictions is a key range on C.  pt_cnf () keeps such factors
 *	 whole rather than distributing them, so this is where both kinds of restriction come from,
 *	 for a factor over one spec as well as over several.  A factor from a join's ON condition
 *	 derives restrictions with the same location, evaluated at that join as the factor is (a
 *	 restriction on the side an earlier outer join null-supplies is held at its join by
 *	 qo_classify_outerjoin_terms (), CBRD-27341); a conjunct that must not be evaluated twice
 *	 stays only in the factor.  A factor is a source once: UPDATE and DELETE rewrite their
 *	 subqueries twice (PT_EXPR_INFO_OR_EXTRACTED).
 *
 *	 The derived factor's selectivity is counted at the node scan (qo_node_add_sarg ()), so
 *	 the scan cardinality reflects the filter and the join order can react to it; to keep the
 *	 join output estimate unchanged, the origin factor's join selectivity is discounted by
 *	 the same share in qo_derived_term_compensate () -- the approach of PostgreSQL's
 *	 consider_new_or_clause ().  Keeping the copy as a plain data filter only pays off when
 *	 it is no costlier than column-vs-constant compares.  Each derived factor is therefore
 *	 marked PT_EXPR_INFO_OR_DERIVED (plus _EXPENSIVE by shape); the marks reach the plan as
 *	 QO_TERM flags, where qo_derived_term_origin () re-identifies the origin structurally
 *	 and make_pred_from_plan () drops a costly copy that no index adopted.
 */
void
qo_extract_or_restrictions (PARSER_CONTEXT * parser, PT_NODE * spec_list, PT_NODE ** wherep)
{
  PT_NODE *disjuncts[QO_OR_EXTRACT_MAX_DISJUNCTS];
  PT_NODE *parts[QO_OR_EXTRACT_MAX_DISJUNCTS];
  PT_NODE *cnf, *spec, *derived, *new_terms = NULL, *column_terms = NULL;
  PT_NODE *save_next;
  QO_OR_EXTRACT_REF_INFO info;
  int dis_cnt, i;
  bool ok, all_single, extracted;

  if (wherep == NULL || *wherep == NULL || spec_list == NULL)
    {
      return;
    }

  for (cnf = *wherep; cnf != NULL; cnf = cnf->next)
    {
      /* qo_or_extract_flatten () collects the disjuncts through arg1/arg2 only, so a factor that
       * carries further branches on its or_next chain would yield a restriction built from part
       * of the disjunction -- stronger than what the factor implies, which could drop rows.
       * Skip such factors, and keep the gate below looking at exactly the node set flatten sees */
      if (cnf->node_type != PT_EXPR || cnf->info.expr.op != PT_OR || cnf->or_next != NULL)
	{
	  continue;
	}

      /* an already derived factor is not a source again, nor is a factor an earlier pass over the
       * same tree has extracted from: UPDATE and DELETE rewrite their subqueries twice, and the
       * second pass would add a second set of restrictions next to the first */
      if (PT_EXPR_INFO_IS_FLAGED (cnf, PT_EXPR_INFO_OR_DERIVED | PT_EXPR_INFO_OR_EXTRACTED))
	{
	  continue;
	}

      dis_cnt = qo_or_extract_flatten (cnf, PT_OR, disjuncts, 0, QO_OR_EXTRACT_MAX_DISJUNCTS);
      if (dis_cnt < 2)
	{
	  continue;		/* too many disjuncts (-1) or degenerate */
	}

      extracted = false;
      for (spec = spec_list; spec != NULL; spec = spec->next)
	{
	  if (spec->node_type != PT_SPEC)
	    {
	      continue;
	    }

	  /* factor gate: it must touch this spec.  cnf is an element of the WHERE CNF list, and
	   * parser_walk_tree () follows 'next' after the sub-trees (parse_tree_cl.c, pt_walk_private),
	   * so the walk would classify this factor together with every later WHERE term: their spec
	   * references would set refers_other and let a single-spec factor through as a multi-spec
	   * one. Detach the tail for the walk, as qo_rewrite_outerjoin () does */
	  info.spec_id = spec->info.spec.id;
	  info.refers_spec = false;
	  info.refers_other = false;
	  info.is_unsafe = false;
	  info.column = NULL;
	  info.refers_other_column = false;
	  /* the walk has to see every conjunct: one that must not be evaluated twice only stays out of
	   * the restriction (qo_or_extract_build_for_spec ()), the ones after it still count */
	  info.walk_past_unsafe = true;
	  save_next = cnf->next;
	  cnf->next = NULL;
	  (void) parser_walk_tree (parser, cnf, qo_or_extract_check_ref_pre, &info, NULL, NULL);
	  cnf->next = save_next;
	  if (!info.refers_spec)
	    {
	      continue;
	    }

	  all_single = false;
	  if (info.refers_other)
	    {
	      /* the restriction on this spec: every conjunct that is safe to evaluate twice.  It is the
	       * scan's only filter from the factor, which pt_cnf () keeps whole instead of distributing
	       * it into clauses evaluated at the scan whatever their cost; a costly restriction is still
	       * kept as a filter when the factor is evaluated at a join (qo_derived_term_compensate ()),
	       * and is dropped at XASL emission otherwise, unless an index adopts it.  A factor over
	       * this spec alone is that restriction already */
	      ok = true;
	      for (i = 0; i < dis_cnt; i++)
		{
		  parts[i] = qo_or_extract_build_for_spec (parser, disjuncts[i], spec->info.spec.id, NULL, false,
							   spec_list);
		  if (parts[i] == NULL)
		    {
		      ok = false;	/* one disjunct contributes nothing; no implied restriction */
		      break;
		    }
		}

	      if (ok)
		{
		  all_single = true;
		  for (i = 0; i < dis_cnt; i++)
		    {
		      if (qo_or_extract_restriction_column (parser, parts[i]) == NULL)
			{
			  all_single = false;	/* not a key range on one column: per-column ones may be */
			}
		    }

		  derived = qo_or_extract_join_parts (parser, parts, dis_cnt, cnf->info.expr.location);
		  if (derived != NULL)
		    {
		      new_terms = parser_append_node (derived, new_terms);
		      extracted = true;
		    }
		}
	    }

	  /* the join keys on single columns: the factor joins this spec to the others through them */
	  if (info.refers_other)
	    {
	      derived = qo_or_extract_join_keys (parser, disjuncts, dis_cnt, spec->info.spec.id,
						 cnf->info.expr.location);
	      if (derived != NULL)
		{
		  column_terms = parser_append_node (derived, column_terms);
		  extracted = true;
		}
	    }

	  /* the conditions an index on one column checks on its keys while the other specs are bound */
	  if (info.refers_other)
	    {
	      derived = qo_or_extract_key_filters (parser, disjuncts, dis_cnt, spec->info.spec.id,
						   cnf->info.expr.location);
	      if (derived != NULL)
		{
		  column_terms = parser_append_node (derived, column_terms);
		  extracted = true;
		}
	    }

	  /* the key ranges on single columns, unless the restriction above already is one */
	  if (!all_single)
	    {
	      derived = qo_or_extract_for_columns (parser, disjuncts, dis_cnt, spec->info.spec.id,
						   cnf->info.expr.location);
	      if (derived != NULL)
		{
		  column_terms = parser_append_node (derived, column_terms);
		  extracted = true;
		}
	    }
	}

      /* the restriction on the enclosing query's columns a correlated factor implies: it reads no table of
       * this query, so it is checked once per outer row before any of them is read, as the clause the
       * distributed factor used to give was */
      for (i = 0; i < dis_cnt; i++)
	{
	  parts[i] = qo_or_extract_build_outer (parser, disjuncts[i], spec_list);
	  if (parts[i] == NULL)
	    {
	      break;
	    }
	}
      if (i == dis_cnt)
	{
	  derived = qo_or_extract_join_parts (parser, parts, dis_cnt, cnf->info.expr.location);
	  if (derived != NULL)
	    {
	      new_terms = parser_append_node (derived, new_terms);
	      extracted = true;
	    }
	}
      else
	{
	  while (--i >= 0)
	    {
	      parser_free_tree (parser, parts[i]);
	    }
	}

      if (extracted)
	{
	  PT_EXPR_INFO_SET_FLAG (cnf, PT_EXPR_INFO_OR_EXTRACTED);
	}
    }

  /* give the derived terms the same term-level rewrites the original CNF factors received */
  if (new_terms != NULL)
    {
      qo_rewrite_terms (parser, spec_list, &new_terms);
    }
  if (column_terms != NULL)
    {
      qo_rewrite_terms (parser, spec_list, &column_terms);
    }

  /* mark what survived the rewrites: qo_analyze_term () carries the marks into the term flags, so
   * qo_derived_term_compensate () can pay the node-counted share back to the origin factor and
   * make_pred_from_plan () can drop the costly ones no index adopted.  Classify on the rewritten
   * shape -- that is what a scan would actually evaluate.  A key range on one column is implied by
   * the factor, or by the restriction on its spec, which the scan evaluates anyway: it is there
   * for an index alone and is dropped like a costly one when no index adopts it */
  for (derived = new_terms; derived != NULL; derived = derived->next)
    {
      qo_or_extract_mark_derived (derived, false);
    }
  for (derived = column_terms; derived != NULL; derived = derived->next)
    {
      qo_or_extract_mark_derived (derived, true);
    }

  new_terms = parser_append_node (column_terms, new_terms);
  if (new_terms != NULL)
    {
      *wherep = parser_append_node (new_terms, *wherep);
    }
}
