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
 * query_rewrite_subquery.c - Subquery Rewrite Optimization
 */

#ident "$Id$"

#include <assert.h>
#include "query_rewrite.h"
#include "dbi.h"

/* hints whose argument list names the specs they apply to; with no argument they apply to every spec */
#define QO_UNNEST_SPEC_HINTS \
  (PT_HINT_USE_NL | PT_HINT_USE_IDX | PT_HINT_USE_MERGE | PT_HINT_USE_HASH | PT_HINT_NO_USE_HASH \
   | PT_HINT_INDEX_SS_ANY | PT_HINT_INDEX_LS)

/* hints of the subquery that the unnest drops */
#define QO_UNNEST_DROPPED_HINTS \
  (PT_HINT_NO_MERGE | PT_HINT_QUERY_CACHE | PT_HINT_NO_SUBQUERY_CACHE | PT_HINT_ORDERED | PT_HINT_LEADING \
   | PT_HINT_PARALLEL | PT_HINT_LK_TIMEOUT)

/* plan hints that name no table and apply to the whole SELECT holding them */
#define QO_UNNEST_QUERY_WIDE_HINTS \
  (PT_HINT_USE_IDX_DESC | PT_HINT_NO_IDX_DESC | PT_HINT_NO_COVERING_IDX | PT_HINT_NO_MULTI_RANGE_OPT \
   | PT_HINT_NO_SORT_LIMIT | PT_HINT_NO_HASH_AGGREGATE | PT_HINT_NO_HASH_LIST_SCAN | PT_HINT_NO_INDEX_SS \
   | PT_HINT_NO_INDEX_LS | PT_HINT_NO_ELIMINATE_JOIN | PT_HINT_NO_PUSH_PRED | PT_HINT_NO_PARALLEL_SCAN \
   | PT_HINT_NO_PARALLEL_SUBQUERY | PT_HINT_NO_PARALLEL_HASH_JOIN | PT_HINT_DBLINK_NO_PUSH_DOWN_SUBQ \
   | PT_HINT_SELECT_BTREE_NODE_INFO | PT_HINT_SELECT_RECORD_INFO | PT_HINT_SELECT_PAGE_INFO \
   | PT_HINT_SELECT_KEY_INFO | PT_HINT_ROW_SNAPSHOT | PT_HINT_NO_ROW_SNAPSHOT)

static bool qo_is_unnestable_subquery (PARSER_CONTEXT * parser, PT_NODE * subq, PT_HINT_ENUM outer_hint,
				       bool require_where);
static void qo_move_spec_hint (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * subq, PT_NODE * inner_spec,
			       PT_HINT_ENUM hint, PT_NODE ** outer_args, PT_NODE ** inner_args);
static bool qo_operand_is_non_null (PARSER_CONTEXT * parser, PT_NODE * operand, PT_NODE * spec_list, PT_NODE * where);
static bool qo_check_eq_term_on_column (PARSER_CONTEXT * parser, PT_NODE * where, PT_NODE * spec, const char *col_name);
static bool qo_is_unique_semi_inner (PARSER_CONTEXT * parser, PT_NODE * where, PT_NODE * spec);
static PT_NODE *qo_rewrite_subquery_as_derived (PARSER_CONTEXT * parser, PT_NODE * cnf_node);
static bool qo_conjunct_is_unnestable (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * cnf_node,
				       QO_UNNEST_INFO * info);
static PT_NODE *qo_rewrite_inner_as_derived (PARSER_CONTEXT * parser, PT_NODE * node, QO_UNNEST_INFO * info, int *idx);
static PT_NODE *qo_make_not_exists_copy (PARSER_CONTEXT * parser, PT_NODE * subq, bool item_is_null);
static PT_NODE *qo_make_not_in_null_guards (PARSER_CONTEXT * parser, PT_NODE * cnf_node, const QO_UNNEST_INFO * info);
static bool qo_check_skip_unnesting (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * cnf_node,
				     QO_UNNEST_INFO * info);


/*
 * Subquery unnesting: [NOT] EXISTS / [NOT] IN -> SEMI / ANTI JOIN (CBRD-24043)
 *
 *   SELECT * FROM t1 WHERE EXISTS (SELECT 1 FROM t2 WHERE t2.a = t1.a)
 *     ->  SELECT * FROM t1 SEMI JOIN t2 ON t2.a = t1.a
 *   SELECT * FROM t1 WHERE t1.a IN (SELECT t2.x FROM t2 WHERE t2.b = t1.b)
 *     ->  SELECT * FROM t1 SEMI JOIN t2 ON t2.x = t1.a AND t2.b = t1.b
 *
 * The subquery's single base table moves into the enclosing FROM as a SEMI (positive form) or ANTI
 * (negated form) joined spec and its WHERE becomes that spec's ON; the IN forms synthesize the extra
 * 'lhs = select-list item' equality shown above.
 *
 *   SELECT * FROM t1 WHERE EXISTS (SELECT 1 FROM t2, t3 WHERE t2.a = t1.a AND t2.b = t3.b)
 *     ->  SELECT * FROM t1 SEMI JOIN (SELECT t2.a FROM t2, t3 WHERE t2.b = t3.b) av1861 ON av1861.av_1 = t1.a
 *
 * A subquery over several tables is wrapped into a derived table instead (CBRD-27376): the conjuncts naming
 * the enclosing query leave its WHERE for the new spec's ON, reading the inner columns through the derived
 * table's select list, and the rest stays inside with the tables, their join order and their hints.  The
 * derived table runs once, before the enclosing query.  A subquery that costs far less run for each outer row
 * than the derived table built and joined is left as it is (qo_check_skip_unnesting (), CBRD-27929).
 *
 * This runs after pt_check_semi_anti_join (), so the joins it builds are never checked there; the
 * direct-join invariant is reused explicitly below instead.
 *
 * The WHERE of every SELECT is already in CNF here -- pt_bind_names () runs pt_cnf () at binding time --
 * so a conjunct is one ->next list element, negation is folded into the operators (pt_negate_op ()), and
 * the only PT_NOT left standing wraps EXISTS. The classification below relies on all three.
 */

/*
 * qo_is_unnestable_subquery () - eligibility check shared by the [NOT] EXISTS and [NOT] IN paths
 *   return: true only if 'subq' is a plain SELECT over base tables, safe to flatten into a single semi/anti-joined
 *           spec: the one table itself, or a derived table over several
 *   parser(in):
 *   subq(in): the subquery operand
 *   outer_hint(in): hints of the enclosing SELECT
 *   require_where(in): true for the EXISTS forms, whose only join predicate is the subquery WHERE
 */
static bool
qo_is_unnestable_subquery (PARSER_CONTEXT * parser, PT_NODE * subq, PT_HINT_ENUM outer_hint, bool require_where)
{
  PT_NODE *inner_spec, *spec, *hint;
  bool has_subquery;

  if (subq == NULL || subq->node_type != PT_SELECT)
    {
      return false;
    }

  /* the spec moves up exactly one level, so a reference further out would leave its scope behind */
  if (subq->info.query.correlation_level > 1)
    {
      return false;
    }

  if (subq->info.query.q.select.hint & (PT_HINT_NO_UNNEST | PT_HINT_QUERY_CACHE))
    {
      return false;
    }

  if (require_where && subq->info.query.q.select.where == NULL)
    {
      return false;
    }

  /* reject anything whose flattening would change cardinality or semantics */
  if (subq->info.query.q.select.group_by != NULL
      || subq->info.query.q.select.having != NULL
      || subq->info.query.q.select.connect_by != NULL
      || subq->info.query.q.select.start_with != NULL
      || subq->info.query.q.select.with_increment != NULL
      || subq->info.query.order_by != NULL
      || subq->info.query.orderby_for != NULL
      || subq->info.query.limit != NULL || pt_has_aggregate (parser, subq) || pt_has_analytic (parser, subq))
    {
      return false;
    }

  /* INST_NUM / ROWNUM restarts per outer row in a nested subquery, but once lifted into ON it is
   * re-checked in the outer scope and rejected. The walker stops at query-node scope boundaries, so probe
   * the lifted clauses rather than 'subq' itself. */
  if (pt_has_inst_num (parser, subq->info.query.q.select.where)
      || pt_has_inst_num (parser, subq->info.query.q.select.list))
    {
      return false;
    }

  /* the WHERE becomes an ON condition and the IN forms lift the select item into it too; the grammar forbids
   * a subquery there (MSGCAT_SYNTAX_JOIN_COND_SUBQ) */
  has_subquery = false;
  (void) parser_walk_tree (parser, subq->info.query.q.select.where, pt_check_subquery_pre, NULL,
			   pt_check_subquery_post, &has_subquery);
  (void) parser_walk_tree (parser, subq->info.query.q.select.list, pt_check_subquery_pre, NULL,
			   pt_check_subquery_post, &has_subquery);
  if (has_subquery)
    {
      return false;
    }

  /* base-table specs only: no derived table or CTE.  One table moves into the enclosing FROM as it is; several
   * are wrapped into a derived table, joined inside it as written */
  inner_spec = subq->info.query.q.select.from;
  if (inner_spec == NULL)
    {
      return false;
    }
  for (spec = inner_spec; spec != NULL; spec = spec->next)
    {
      if (spec->node_type != PT_SPEC || spec->info.spec.entity_name == NULL || spec->info.spec.derived_table != NULL
	  || spec->info.spec.cte_name != NULL)
	{
	  return false;
	}
    }

  if (inner_spec->next == NULL)
    {
      if (inner_spec->info.spec.on_cond != NULL || inner_spec->info.spec.join_type != PT_JOIN_NONE)
	{
	  return false;
	}

      /* a query-wide plan hint (NO_COVERING_IDX, USE_DESC_IDX, ...) lifted out would apply to every outer table
       * too; keep the subquery unless the outer SELECT holds the same hint.  A derived table keeps its hints */
      if (subq->info.query.q.select.hint & ~outer_hint & QO_UNNEST_QUERY_WIDE_HINTS)
	{
	  return false;
	}
    }

  /* USING INDEX travels to the enclosing SELECT when one table moves up. Every named form keeps applying to the spec
   * moving up, but USING INDEX NONE names no table and no index, applies to every table in scope, and lifted out
   * would silence the outer tables too; reject that one.  A derived table keeps it. */
  for (hint = subq->info.query.q.select.using_index; hint != NULL; hint = hint->next)
    {
      if (inner_spec->next == NULL && hint->info.name.original == NULL && hint->info.name.resolved == NULL)
	{
	  return false;
	}
    }

  /* the WHERE becomes an ON condition and the IN forms lift the select item into it too;
   * the grammar forbids a path expression there (MSGCAT_SEMANTIC_OUTERJOIN_PATH_EXPR).
   * an EXISTS select item is dropped, but its path still adds a path node to the plan.
   * checked after the constant-time spec check, as it walks both trees */
  if (pt_has_path_expr (parser, subq->info.query.q.select.where)
      || pt_has_path_expr (parser, subq->info.query.q.select.list))
    {
      return false;
    }

  /* RANDOM () or a serial gives another value for each evaluation, and the ON is evaluated for each pair of rows */
  if (!pt_is_result_reuse_safe (parser, subq))
    {
      return false;
    }

  return true;
}

/*
 * qo_operand_is_non_null () - true iff 'operand' can never be NULL in this query: a WHERE conjunct
 *      already rejects its NULLs, or the schema declares the column NOT NULL or PRIMARY KEY.  Anything
 *      unprovable is reported nullable
 *   return: bool
 *   parser(in):
 *   operand(in): one side of the synthesized join equality
 *   spec_list(in): the FROM list the operand's spec_id must resolve in
 *   where(in): the WHERE of the query level the operand belongs to
 */
static bool
qo_operand_is_non_null (PARSER_CONTEXT * parser, PT_NODE * operand, PT_NODE * spec_list, PT_NODE * where)
{
  PT_NODE *spec, *next_spec, *flat;
  DB_ATTRIBUTE *attr;

  if (operand == NULL || operand->node_type != PT_NAME || operand->info.name.spec_id == 0
      || operand->info.name.original == NULL)
    {
      return false;
    }

  /* asked before the schema checks below, which refuse an outer join's null-supplying side: a WHERE
   * conjunct of location 0 runs after every join and needs no such refusal.  Conjuncts holding a
   * subquery are skipped because this pass rewrites them away, its own included. */
  if (pt_where_rejects_column_null (parser, where, operand, true))
    {
      return true;
    }

  for (spec = spec_list; spec != NULL; spec = spec->next)
    {
      if (spec->info.spec.id == operand->info.name.spec_id)
	{
	  break;
	}
    }
  if (spec == NULL || spec->info.spec.entity_name == NULL || spec->info.spec.derived_table != NULL
      || spec->info.spec.cte_name != NULL)
    {
      return false;
    }

  /* an outer join's null-supplying side is NULL at run time whatever the schema declares: this spec as the
   * inner of a LEFT OUTER, or any spec after it opening a RIGHT OUTER */
  if (spec->info.spec.join_type == PT_JOIN_LEFT_OUTER || spec->info.spec.join_type == PT_JOIN_FULL_OUTER)
    {
      return false;
    }
  for (next_spec = spec->next; next_spec != NULL; next_spec = next_spec->next)
    {
      if (next_spec->info.spec.join_type == PT_JOIN_RIGHT_OUTER || next_spec->info.spec.join_type == PT_JOIN_FULL_OUTER)
	{
	  return false;
	}
    }

  /* one resolved class only: a hierarchy would need every subclass checked */
  flat = spec->info.spec.flat_entity_list;
  if (flat == NULL || flat->next != NULL || flat->info.name.db_object == NULL
      || db_is_class (flat->info.name.db_object) <= 0)
    {
      return false;
    }

  attr = db_get_attribute (flat->info.name.db_object, operand->info.name.original);

  return (attr != NULL && (db_attribute_is_non_null (attr) || db_attribute_is_primary_key (attr)));
}

/*
 * qo_reads_inner_spec () - does one conjunct read a table of the subquery?
 *   return: bool
 *   parser(in):
 *   node(in): a conjunct, or an operand of AND or OR inside one
 *   inner_spec(in): the FROM list of the subquery
 */
static bool
qo_reads_inner_spec (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * inner_spec)
{
  PT_NODE *spec, *save_next;
  UINTPTR ref;

  save_next = node->next;
  node->next = NULL;
  for (spec = inner_spec; spec != NULL; spec = spec->next)
    {
      ref = spec->info.spec.id;
      (void) parser_walk_tree (parser, node, pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
      if (ref == 0)
	{
	  break;
	}
    }
  node->next = save_next;

  return spec != NULL;
}

/*
 * qo_factor_implies_outer_part () - does a factor pt_cnf () kept whole imply a condition on the outer tables alone?
 *   return: true when every disjunct holds a conjunct that reads no table of the subquery
 *   parser(in):
 *   node(in): the factor, or an operand of AND or OR inside it
 *   inner_spec(in): the FROM list of the subquery
 *
 * Note: distributing the factor gives that condition as a clause of its own, the disjunction of those
 *	 conjuncts, and an ANTI JOIN has no place for a conjunct over the outer tables alone.
 */
static bool
qo_factor_implies_outer_part (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * inner_spec)
{
  if (PT_IS_EXPR_NODE_WITH_OPERATOR (node, PT_OR))
    {
      return (qo_factor_implies_outer_part (parser, node->info.expr.arg1, inner_spec)
	      && qo_factor_implies_outer_part (parser, node->info.expr.arg2, inner_spec));
    }
  if (PT_IS_EXPR_NODE_WITH_OPERATOR (node, PT_AND))
    {
      return (qo_factor_implies_outer_part (parser, node->info.expr.arg1, inner_spec)
	      || qo_factor_implies_outer_part (parser, node->info.expr.arg2, inner_spec));
    }

  return !qo_reads_inner_spec (parser, node, inner_spec);
}

/*
 * qo_conjunct_is_unnestable () - decide whether one WHERE conjunct is a [NOT] EXISTS / [NOT] IN form that
 *      can become a SEMI / ANTI joined spec, and assemble the ON condition it would carry
 *   return: bool
 *   parser(in):
 *   node(in): the enclosing PT_SELECT, with a non-empty FROM
 *   cnf_node(in): the conjunct to examine
 *   info(out): the classification and the assembled ON, filled only when this returns true
 *
 * Note: the tree is never modified here; a rejected conjunct keeps its nested subquery, a missed
 *   optimization and never a wrong answer.
 */
static bool
qo_conjunct_is_unnestable (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * cnf_node, QO_UNNEST_INFO * info)
{
  PT_NODE *subq, *inner_spec, *on_cond, *cnf, *spec, *save_next, *new_expr = NULL;
  UINTPTR ref;
  int n_outer = 0;
  bool has_direct_join = false, has_subquery = false;

  info->subq = NULL;
  info->on_cond = NULL;
  info->outer_spec = NULL;
  info->is_anti = false;
  info->is_in_form = false;
  info->is_derived = false;
  info->lhs_nullable = false;
  info->item_nullable = false;

  /* a plain conjunct only: an OR-ed alternative can hold with the subquery false, which no join expresses */
  if (cnf_node->or_next != NULL || cnf_node->node_type != PT_EXPR)
    {
      return false;
    }

  /* a located conjunct is some join's ON condition parked here by qo_move_on_of_explicit_join_to_where ();
   * unnesting it would turn that join's own condition into a filter on the whole query */
  if (cnf_node->info.expr.location != 0)
    {
      return false;
    }

  /* the ON would read the row number before the row has one */
  if (pt_term_has_inst_num (parser, cnf_node))
    {
      return false;
    }

  /* pt_cnf () pushes negation into the operator (pt_negate_op ()), so the only NOT still standing wraps
   * EXISTS, the one form with no negated opcode of its own */
  if (cnf_node->info.expr.op == PT_NOT)
    {
      PT_NODE *inner = cnf_node->info.expr.arg1;

      if (inner == NULL || inner->node_type != PT_EXPR || inner->info.expr.op != PT_EXISTS)
	{
	  return false;
	}
      info->is_anti = true;	/* NOT EXISTS -> ANTI */
      subq = inner->info.expr.arg1;
    }
  else
    {
      switch (cnf_node->info.expr.op)
	{
	case PT_EXISTS:	/* EXISTS -> SEMI */
	  break;
	case PT_IS_IN:		/* IN / = SOME -> SEMI */
	case PT_EQ_SOME:
	  info->is_in_form = true;
	  break;
	case PT_IS_NOT_IN:	/* NOT IN / <> ALL -> ANTI */
	case PT_NE_ALL:
	  info->is_in_form = true;
	  info->is_anti = true;
	  break;
	default:
	  return false;
	}

      /* EXISTS holds its subquery in arg1, the IN forms in arg2 */
      subq = info->is_in_form ? cnf_node->info.expr.arg2 : cnf_node->info.expr.arg1;
    }

  if (!qo_is_unnestable_subquery (parser, subq, node->info.query.q.select.hint, !info->is_in_form))
    {
      return false;
    }

  inner_spec = subq->info.query.q.select.from;
  on_cond = subq->info.query.q.select.where;

  info->is_derived = (inner_spec->next != NULL);

  if (info->is_in_form)
    {
      /* the IN forms carry no join predicate of their own, so synthesize 'lhs = select-list item'. */
      PT_NODE *lhs = cnf_node->info.expr.arg1;
      PT_NODE *item = subq->info.query.q.select.list;
      bool dup_eq = false;

      /* v1 is single column: '(a, b) IN (SELECT x, y ...)' would need one equality per pair. */
      if (lhs == NULL || lhs->next != NULL || PT_IS_COLLECTION_TYPE (lhs->type_enum)
	  || item == NULL || item->next != NULL || item->flag.is_hidden_column
	  || PT_IS_COLLECTION_TYPE (item->type_enum))
	{
	  return false;
	}

      /* like the subquery WHERE and select list, the lhs joins the ON;
       * the grammar forbids a subquery or a path expression there */
      has_subquery = false;
      (void) parser_walk_tree (parser, lhs, pt_check_subquery_pre, NULL, pt_check_subquery_post, &has_subquery);
      if (has_subquery || pt_has_path_expr (parser, lhs))
	{
	  return false;
	}

      /* the nested subquery compares one value of the lhs per outer row; the ON would compute it for each inner row */
      if (!pt_is_result_reuse_safe (parser, lhs))
	{
	  return false;
	}

      /* ANTI JOIN keeps a row whose key is NULL where NOT IN drops it, and NOT IN drops every row once the
       * subquery returns a NULL; the caller adds a WHERE guard for each side that may be NULL
       * (qo_make_not_in_null_guards ()).  The item side reads the subquery's own WHERE: the synthesized
       * equality joins 'on_cond' below and would answer for itself. */
      if (info->is_anti)
	{
	  info->lhs_nullable = !qo_operand_is_non_null (parser, lhs, node->info.query.q.select.from,
							node->info.query.q.select.where);
	  info->item_nullable = !qo_operand_is_non_null (parser, item, inner_spec, subq->info.query.q.select.where);

	  /* a guard evaluates a copy of the subquery once per query: a correlated subquery would answer per outer row */
	  if ((info->lhs_nullable || info->item_nullable) && subq->info.query.correlation_level != 0)
	    {
	      return false;
	    }

	  /* a guard computes its operand where NOT IN would not: the item on rows the subquery WHERE and its joins have yet
	   * to drop, the lhs on every outer row even when the subquery is empty.  IS NULL on a column cannot fail there, an
	   * expression could (a conversion error NOT IN never raises) */
	  if ((info->item_nullable && item->node_type != PT_NAME) || (info->lhs_nullable && lhs->node_type != PT_NAME))
	    {
	      return false;
	    }
	}

      new_expr = parser_new_node (parser, PT_EXPR);
      if (new_expr == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return false;
	}
      new_expr->info.expr.op = PT_EQ;
      new_expr->info.expr.arg1 = lhs;	/* still owned by cnf_node until the caller commits */
      new_expr->info.expr.arg2 = item;	/* likewise by the subquery select list */

      /* if the subquery WHERE already holds this equality, do not add it again */
      if (lhs->node_type == PT_NAME && item->node_type == PT_NAME)
	{
	  for (cnf = on_cond; cnf != NULL && !dup_eq; cnf = cnf->next)
	    {
	      if (cnf->or_next != NULL)
		{
		  continue;
		}
	      if (pt_compare_sort_spec_expr (parser, cnf, new_expr)
		  || (cnf->node_type == PT_EXPR && cnf->info.expr.op == PT_EQ
		      && pt_compare_sort_spec_expr (parser, cnf->info.expr.arg1, item)
		      && pt_compare_sort_spec_expr (parser, cnf->info.expr.arg2, lhs)))
		{
		  dup_eq = true;
		}
	    }
	}

      if (dup_eq)
	{
	  /* the subquery WHERE already joins the lhs to the item; drop the copy */
	  new_expr->info.expr.arg1 = NULL;
	  new_expr->info.expr.arg2 = NULL;
	  parser_free_tree (parser, new_expr);
	  new_expr = NULL;
	  info->is_in_form = false;
	}
      else
	{
	  new_expr->next = on_cond;
	  on_cond = new_expr;
	}
    }

  /* v1: the ON as a whole may name one outer spec only. Naming two puts the inner behind both, and when no
   * term joins those two the planner cannot place it (it never cross-joins inside a partition), so the query
   * fails with MSGCAT_RUNTIME_OUTER_JOIN_OPT_FAILED instead of running as a nested subquery. */
  for (spec = node->info.query.q.select.from; spec != NULL; spec = spec->next)
    {
      ref = spec->info.spec.id;
      (void) parser_walk_tree (parser, on_cond, pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
      if (ref == 0)
	{
	  n_outer++;
	  info->outer_spec = spec;
	}
    }

  if (n_outer > 1)
    {
      goto exit;
    }

  for (cnf = on_cond; cnf != NULL; cnf = cnf->next)
    {
      /* the check takes one inner id: ask once per inner table */
      for (spec = inner_spec; spec != NULL && !has_direct_join; spec = spec->next)
	{
	  has_direct_join = pt_semi_anti_has_direct_join_conjunct (parser, cnf, spec->info.spec.id,
								   node->info.query.q.select.from);
	}

      if (info->is_anti)
	{
	  /* a conjunct naming only outer tables would sink to the outer scan as its filter
	   * (qo_analyze_term ()) and cut rows the ANTI must emit. pt_is_spec_referenced () zeroes 'ref' when
	   * the conjunct names an inner table; detach ->next so the walk stays on this conjunct. */
	  save_next = cnf->next;
	  cnf->next = NULL;
	  for (spec = inner_spec; spec != NULL; spec = spec->next)
	    {
	      ref = spec->info.spec.id;
	      (void) parser_walk_tree (parser, cnf, pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
	      if (ref == 0)
		{
		  break;
		}
	    }
	  cnf->next = save_next;
	  if (spec == NULL)
	    {
	      goto exit;
	    }

	  /* the same holds for the clause a factor kept whole would give if it were distributed: refused, the
	   * NOT EXISTS stays a nested subquery, which checks that clause once per outer row before reading a
	   * row of its own (qo_extract_or_restrictions () derives it there) */
	  if (PT_IS_EXPR_NODE_WITH_OPERATOR (cnf, PT_OR) && cnf->or_next == NULL
	      && qo_factor_implies_outer_part (parser, cnf, inner_spec))
	    {
	      goto exit;
	    }
	}
    }

  if (!has_direct_join)
    {
      goto exit;
    }

  if (info->is_derived)
    {
      /* the derived table runs once, so a conjunct that stays inside it, one that does not name the outer spec, must
       * read the tables of the subquery alone */
      for (cnf = subq->info.query.q.select.where; cnf != NULL; cnf = cnf->next)
	{
	  PT_SEMI_ANTI_CONJUNCT_INFO conjunct_info;

	  /* the outer spec takes the place of the inner and the FROM of the subquery that of the local from-list:
	   * found_inner says the conjunct names the outer spec, found_other that it names a table further out */
	  conjunct_info.inner_id = info->outer_spec->info.spec.id;
	  conjunct_info.from_list = inner_spec;
	  conjunct_info.found_inner = false;
	  conjunct_info.has_nested = false;
	  conjunct_info.outer_id = 0;
	  conjunct_info.multi_outer = false;
	  conjunct_info.found_other = false;

	  /* detach ->next so the walk stays on this conjunct */
	  save_next = cnf->next;
	  cnf->next = NULL;
	  (void) parser_walk_tree (parser, cnf, pt_semi_anti_conjunct_pre, &conjunct_info, NULL, NULL);
	  cnf->next = save_next;
	  if (!conjunct_info.found_inner && conjunct_info.found_other)
	    {
	      goto exit;
	    }
	}
    }

  info->subq = subq;
  info->on_cond = on_cond;
  return true;

exit:
  if (new_expr != NULL)
    {
      /* discard the synthesized equality; its operands still belong to the untouched tree */
      new_expr->next = NULL;
      new_expr->info.expr.arg1 = NULL;
      new_expr->info.expr.arg2 = NULL;
      parser_free_tree (parser, new_expr);
    }
  return false;
}

/*
 * qo_move_spec_hint () - move one spec-naming hint (USE_MERGE, USE_NL, ...) of an unnested subquery to the
 *   enclosing SELECT, keeping it on the subquery's spec
 *   return: none
 *   parser(in):
 *   node(in/out): the enclosing PT_SELECT
 *   subq(in/out): the subquery being unnested; its argument list is taken
 *   inner_spec(in): the subquery's single spec, moving up
 *   hint(in): the hint bit
 *   outer_args(in/out): the argument list of 'hint' in 'node'
 *   inner_args(in/out): the argument list of 'hint' in 'subq'
 */
static void
qo_move_spec_hint (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * subq, PT_NODE * inner_spec,
		   PT_HINT_ENUM hint, PT_NODE ** outer_args, PT_NODE ** inner_args)
{
  PT_NODE *args = *inner_args;

  *inner_args = NULL;

  /* no hint in the subquery, or the outer one already names every spec */
  if (!(subq->info.query.q.select.hint & hint) || ((node->info.query.q.select.hint & hint) && *outer_args == NULL))
    {
      parser_free_tree (parser, args);
      return;
    }

  /* without arguments the hint meant every spec of the subquery, its one spec; in the enclosing SELECT the
   * same empty list would mean every outer spec too, so name the moving spec */
  if (args == NULL)
    {
      args = pt_name (parser, inner_spec->info.spec.range_var->info.name.original);
      if (args == NULL)
	{
	  PT_INTERNAL_ERROR (parser, "allocate new node");
	  return;
	}
      args->info.name.spec_id = inner_spec->info.spec.id;
      args->info.name.meta_class = PT_HINT_NAME;
    }

  *outer_args = parser_append_node (args, *outer_args);
  node->info.query.q.select.hint |= hint;
}

/*
 * qo_rewrite_inner_as_derived () - wrap the subquery of a conjunct over several tables into a derived table, as
 *      qo_rewrite_subqueries () does with an uncorrelated IN: the conjuncts of its WHERE naming the enclosing query
 *      become the ON of the new spec and read the inner columns through the derived table's select list, the rest
 *      stays its WHERE, and the subquery is no longer correlated
 *   return: the new spec, unlinked from the FROM for the caller to place; NULL on allocation failure
 *   parser(in):
 *   node(in): the enclosing PT_SELECT
 *   info(in/out): on_cond is replaced by the ON the new spec carries
 *   idx(in/out): the counter mq_make_derived_spec () numbers the derived table's columns with
 */
static PT_NODE *
qo_rewrite_inner_as_derived (PARSER_CONTEXT * parser, PT_NODE * node, QO_UNNEST_INFO * info, int *idx)
{
  PT_NODE *subq = info->subq, *spec, *prev_spec, *cnf, *next, *name, *attr, *new_attr, *ref_nodes;
  PT_NODE *on_cond = NULL, *where = NULL, *references = NULL;
  UINTPTR ref;

  /* the synthesized equality of an IN form heads on_cond and owns the select item; a WHERE conjunct naming the outer
   * spec joins the ON, the rest stays */
  if (info->is_in_form)
    {
      on_cond = info->on_cond;
      on_cond->next = NULL;
      subq->info.query.q.select.list = NULL;
    }
  for (cnf = subq->info.query.q.select.where; cnf != NULL; cnf = next)
    {
      next = cnf->next;
      cnf->next = NULL;
      ref = info->outer_spec->info.spec.id;
      (void) parser_walk_tree (parser, cnf, pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
      if (ref == 0)
	{
	  on_cond = parser_append_node (cnf, on_cond);
	}
      else
	{
	  where = parser_append_node (cnf, where);
	}
    }
  subq->info.query.q.select.where = where;
  subq->info.query.correlation_level = 0;

  /* pt_coerce_range_expr_arguments () marks an IN subquery DISTINCT for the nested evaluation, which scans its
   * result list per outer row.  A SEMI / ANTI JOIN asks only whether a match exists, so the duplicates cost it
   * nothing and the sort would: read the derived table as EXISTS does, with every row */
  subq->info.query.all_distinct = PT_ALL;

  /* the derived table selects the inner columns the ON names: search the ON alone, not the specs and their JOIN ... ON */
  for (spec = subq->info.query.q.select.from; spec != NULL; spec = spec->next)
    {
      ref_nodes = mq_get_references_helper (parser, on_cond, spec, false);
      references = parser_append_node (ref_nodes, references);
    }
  assert (references != NULL);	/* the direct-join conjunct names an inner column */
  parser_free_tree (parser, subq->info.query.q.select.list);
  subq->info.query.q.select.list = parser_copy_tree_list (parser, references);

  if (mq_make_derived_spec (parser, node, subq, idx, &spec, &new_attr) == NULL)
    {
      parser_free_tree (parser, references);
      return NULL;
    }
  while (references != NULL)
    {
      /* one pair at a time: pt_lambda () substitutes a copy of the whole list it is handed */
      name = references;
      references = name->next;
      name->next = NULL;
      attr = new_attr;
      new_attr = attr->next;
      attr->next = NULL;
      on_cond = pt_lambda (parser, on_cond, name, attr);
      parser_free_tree (parser, name);
      parser_free_tree (parser, attr);
    }

  /* mq_make_derived_spec () appended the spec to the FROM; the caller places it behind its outer spec */
  for (prev_spec = node->info.query.q.select.from; prev_spec->next != spec; prev_spec = prev_spec->next)
    {
      ;
    }
  prev_spec->next = NULL;

  info->on_cond = on_cond;

  return spec;
}

/*
 * qo_make_not_exists_copy () - NOT EXISTS over a copy of an uncorrelated NOT IN subquery
 *   return: the new PT_NOT node; NULL on allocation failure
 *   parser(in):
 *   subq(in): the subquery, left untouched
 *   item_is_null(in): restrict the copy to the rows whose select-list item is NULL
 */
static PT_NODE *
qo_make_not_exists_copy (PARSER_CONTEXT * parser, PT_NODE * subq, bool item_is_null)
{
  PT_NODE *copy, *item, *is_null, *exists, *not_exists;

  copy = parser_copy_tree (parser, subq);
  if (copy == NULL)
    {
      return NULL;
    }

  /* the copy runs as a subquery of its own; it must not share spec ids with the inner spec moving up */
  copy = mq_reset_ids_in_statement (parser, copy);

  /* EXISTS asks for one row: drop the DISTINCT pt_coerce_range_expr_arguments () put on the IN subquery */
  copy->info.query.all_distinct = PT_ALL;

  if (item_is_null)
    {
      item = parser_copy_tree (parser, copy->info.query.q.select.list);
      is_null = parser_make_expression (parser, PT_IS_NULL, item, NULL, NULL);
      if (item == NULL || is_null == NULL)
	{
	  parser_free_tree (parser, item);
	  parser_free_tree (parser, copy);
	  return NULL;
	}
      copy->info.query.q.select.where = parser_append_node (is_null, copy->info.query.q.select.where);
    }

  exists = parser_make_expression (parser, PT_EXISTS, copy, NULL, NULL);
  if (exists == NULL)
    {
      parser_free_tree (parser, copy);
      return NULL;
    }
  not_exists = parser_make_expression (parser, PT_NOT, exists, NULL, NULL);
  if (not_exists == NULL)
    {
      parser_free_tree (parser, exists);
      return NULL;
    }

  return not_exists;
}

/*
 * qo_make_not_in_null_guards () - the WHERE conjuncts that make an ANTI JOIN answer as a NOT IN whose operands may
 *      be NULL
 *   return: the conjunct list, NULL when no side may be NULL or on allocation failure (PT_INTERNAL_ERROR () set)
 *   parser(in):
 *   cnf_node(in): the NOT IN / <> ALL conjunct, still whole
 *   info(in): the classification of qo_conjunct_is_unnestable ()
 *
 * Note: NOT IN is true for every row when the subquery returns no row, for no row when it returns a NULL, and
 *   otherwise for a row whose lhs is not NULL and matches nothing.  The ANTI JOIN gives the first case and the
 *   unmatched rows, so the guards only drop rows:
 *     the item may be NULL:  NOT EXISTS (subquery WHERE item IS NULL)
 *     the lhs may be NULL:   lhs IS NOT NULL OR NOT EXISTS (subquery)
 *   Both subqueries are uncorrelated copies and run once per query.
 */
static PT_NODE *
qo_make_not_in_null_guards (PARSER_CONTEXT * parser, PT_NODE * cnf_node, const QO_UNNEST_INFO * info)
{
  PT_NODE *subq = cnf_node->info.expr.arg2;
  PT_NODE *guards = NULL, *item_guard, *lhs, *lhs_guard, *not_exists;

  if (info->item_nullable)
    {
      item_guard = qo_make_not_exists_copy (parser, subq, true);
      if (item_guard == NULL)
	{
	  goto error;
	}
      guards = parser_append_node (item_guard, guards);
    }

  if (info->lhs_nullable)
    {
      lhs = parser_copy_tree (parser, cnf_node->info.expr.arg1);
      lhs_guard = parser_make_expression (parser, PT_IS_NOT_NULL, lhs, NULL, NULL);
      if (lhs == NULL || lhs_guard == NULL)
	{
	  parser_free_tree (parser, lhs);
	  goto error;
	}
      guards = parser_append_node (lhs_guard, guards);

      not_exists = qo_make_not_exists_copy (parser, subq, false);
      if (not_exists == NULL)
	{
	  goto error;
	}
      lhs_guard->or_next = not_exists;
    }

  return guards;

error:
  parser_free_tree (parser, guards);
  PT_INTERNAL_ERROR (parser, "allocate new node");
  return NULL;
}

/*
 * qo_check_skip_unnesting () - whether to leave a subquery over several tables as it is, run for each outer row,
 *      rather than unnest it into a SEMI / ANTI JOIN with the derived table qo_rewrite_inner_as_derived () would make
 *      of it (CBRD-27929)
 *   return: true to leave the conjunct as it is
 *   parser(in):
 *   node(in): the enclosing PT_SELECT
 *   cnf_node(in): the conjunct, unnestable into a derived table
 *   info(in): the classification qo_conjunct_is_unnestable () made of it, not changed
 *
 * Note: both are planned on copies (qo_prefer_correlated_subquery ()): the subquery, with the LIMIT 1 the rewrite
 *   gives an EXISTS, and the derived table made of another copy.  Left to the rewrite are an IN subquery that is not
 *   correlated, run once, and a subquery of a correlated query, run again for each row of the query it reads while its
 *   derived table is built once.
 */
static bool
qo_check_skip_unnesting (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * cnf_node, QO_UNNEST_INFO * info)
{
  QO_UNNEST_INFO derived_info;
  PT_NODE *expr, *subq, *derived_spec = NULL;
  double outer_cardinality;
  int idx = 0;
  bool skip_unnesting = false;

  if (info->subq->info.query.correlation_level == 0 || node->info.query.correlation_level != 0)
    {
      return false;
    }

  subq = parser_copy_tree (parser, info->subq);
  derived_info = *info;
  derived_info.subq = parser_copy_tree (parser, info->subq);
  derived_info.on_cond = info->is_in_form ? parser_copy_tree (parser, info->on_cond) : NULL;
  if (subq == NULL || derived_info.subq == NULL || (info->is_in_form && derived_info.on_cond == NULL))
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
      goto exit;
    }

  /* due to the tree copy, the spec ids are those of the subquery: reset them on every name, not on the names of the ON
   * alone as qo_rewrite_inner_as_derived () does.  The item of an IN form is the select list item, as on the subquery */
  if (info->is_in_form)
    {
      parser_free_tree (parser, derived_info.on_cond->info.expr.arg2);
      derived_info.on_cond->info.expr.arg2 = derived_info.subq->info.query.q.select.list;
    }
  derived_info.subq = mq_reset_ids_in_statement (parser, derived_info.subq);

  expr = (cnf_node->info.expr.op == PT_NOT) ? cnf_node->info.expr.arg1 : cnf_node;
  if (expr->info.expr.op == PT_EXISTS)
    {
      qo_add_limit_clause (parser, subq);
    }

  derived_spec = qo_rewrite_inner_as_derived (parser, node, &derived_info, &idx);
  if (derived_spec == NULL)
    {
      goto exit;
    }

  outer_cardinality = qo_plan_spec_rows (parser, info->outer_spec, node->info.query.q.select.from,
					 node->info.query.q.select.where);
  if (outer_cardinality < 0.0)
    {
      goto exit;
    }

  skip_unnesting =
    qo_prefer_correlated_subquery (parser, outer_cardinality, subq, derived_spec->info.spec.derived_table)
    && !pt_has_error (parser);

exit:
  parser_free_tree (parser, subq);
  if (derived_spec != NULL)
    {
      /* the copy of the subquery is its derived table */
      parser_free_tree (parser, derived_spec);
    }
  else
    {
      parser_free_tree (parser, derived_info.subq);
    }
  parser_free_tree (parser, derived_info.on_cond);

  return skip_unnesting;
}


/*
 * qo_rewrite_exists_semi_anti () - unnest [NOT] EXISTS / [NOT] IN conjuncts in a SELECT's WHERE into
 *   SEMI / ANTI JOINs (see the block comment above)
 *   return: none
 *   parser(in):
 *   node(in/out): a PT_SELECT node
 */
void
qo_rewrite_exists_semi_anti (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *prev, *cnf_node, *next, *subq, *inner_spec, *spec, *after, *on_conds, *expr;
  PT_NODE *null_guards = NULL;
  QO_UNNEST_INFO info;
  short loc;
  int idx = 0;

  /* pt_check_semi_anti_join () rejects SEMI/ANTI in a hierarchical query; the unnest also needs a FROM
   * tail to append to */
  if (node->info.query.q.select.connect_by != NULL || node->info.query.q.select.from == NULL)
    {
      return;
    }

  on_conds = NULL;
  prev = NULL;
  for (cnf_node = node->info.query.q.select.where; cnf_node != NULL; cnf_node = next)
    {
      next = cnf_node->next;

      if (!qo_conjunct_is_unnestable (parser, node, cnf_node, &info))
	{
	  prev = cnf_node;
	  continue;
	}

      if (info.is_derived && qo_check_skip_unnesting (parser, node, cnf_node, &info))
	{
	  if (info.is_in_form)
	    {
	      /* discard the synthesized equality, as qo_conjunct_is_unnestable () does */
	      info.on_cond->next = NULL;
	      info.on_cond->info.expr.arg1 = NULL;
	      info.on_cond->info.expr.arg2 = NULL;
	      parser_free_tree (parser, info.on_cond);
	    }
	  prev = cnf_node;
	  continue;
	}

      /* copied from the subquery before the reshaping below takes it apart */
      if (info.lhs_nullable || info.item_nullable)
	{
	  expr = qo_make_not_in_null_guards (parser, cnf_node, &info);
	  if (expr == NULL)
	    {
	      break;		/* PT_INTERNAL_ERROR () is set */
	    }
	  null_guards = parser_append_node (expr, null_guards);
	}

      /* from here on only an allocation can fail: the tree is reshaped in place */
      if (info.is_in_form)
	{
	  /* the subquery computed its select list item only on the rows its WHERE kept: the synthesized equality that
	   * computes it is evaluated after those conjuncts, as the terms over a merged view are */
	  pt_set_pred_order (parser, info.on_cond->next, 1);
	}
      subq = info.subq;
      if (info.is_derived)
	{
	  /* the subquery lives on as a derived table, its hints with it */
	  inner_spec = qo_rewrite_inner_as_derived (parser, node, &info, &idx);
	  if (inner_spec == NULL)
	    {
	      break;		/* PT_INTERNAL_ERROR () is set */
	    }

	  /* unhook it from the conjunct freed below, with the lhs the synthesized equality owns */
	  expr = (cnf_node->info.expr.op == PT_NOT) ? cnf_node->info.expr.arg1 : cnf_node;
	  if (expr->info.expr.op == PT_EXISTS)
	    {
	      expr->info.expr.arg1 = NULL;
	    }
	  else
	    {
	      expr->info.expr.arg2 = NULL;
	    }
	  if (info.is_in_form)
	    {
	      cnf_node->info.expr.arg1 = NULL;
	    }
	}
      else
	{
	  inner_spec = subq->info.query.q.select.from;

	  /* detach everything we keep, before the subquery shell is freed at the end */
	  subq->info.query.q.select.from = NULL;
	  subq->info.query.q.select.where = NULL;
	  if (info.is_in_form)
	    {
	      /* the synthesized equality owns these two now */
	      cnf_node->info.expr.arg1 = NULL;
	      subq->info.query.q.select.list = NULL;
	    }

	  node->info.query.q.select.using_index =
	    parser_append_node (subq->info.query.q.select.using_index, node->info.query.q.select.using_index);
	  subq->info.query.q.select.using_index = NULL;

	  node->info.query.q.select.fk_reduced_classes =
	    parser_append_node (subq->info.query.q.select.fk_reduced_classes,
				node->info.query.q.select.fk_reduced_classes);
	  subq->info.query.q.select.fk_reduced_classes = NULL;

	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_USE_NL, &node->info.query.q.select.use_nl,
			     &subq->info.query.q.select.use_nl);
	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_USE_IDX, &node->info.query.q.select.use_idx,
			     &subq->info.query.q.select.use_idx);
	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_INDEX_SS, &node->info.query.q.select.index_ss,
			     &subq->info.query.q.select.index_ss);
	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_INDEX_SS_ASC,
			     &node->info.query.q.select.index_ss_asc, &subq->info.query.q.select.index_ss_asc);
	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_INDEX_SS_DESC,
			     &node->info.query.q.select.index_ss_desc, &subq->info.query.q.select.index_ss_desc);
	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_INDEX_LS, &node->info.query.q.select.index_ls,
			     &subq->info.query.q.select.index_ls);
	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_USE_MERGE, &node->info.query.q.select.use_merge,
			     &subq->info.query.q.select.use_merge);
	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_USE_HASH, &node->info.query.q.select.use_hash,
			     &subq->info.query.q.select.use_hash);
	  qo_move_spec_hint (parser, node, subq, inner_spec, PT_HINT_NO_USE_HASH,
			     &node->info.query.q.select.no_use_hash, &subq->info.query.q.select.no_use_hash);

	  /* the query-wide plan hints passed qo_is_unnestable_subquery () only when the outer SELECT holds them;
	   * the rest (RECOMPILE, INLINE_CTE, ...) choose no plan for a table */
	  node->info.query.q.select.hint |=
	    (subq->info.query.q.select.hint & ~(QO_UNNEST_SPEC_HINTS | QO_UNNEST_DROPPED_HINTS));
	}

      inner_spec->info.spec.join_type = (info.is_anti ? PT_JOIN_ANTI : PT_JOIN_SEMI);

      after = info.outer_spec;
      while (after->next != NULL && after->next->info.spec.join_type != PT_JOIN_NONE)
	{
	  after = after->next;
	}

      /* count the position rather than read a location: a spec the rewriter appended carries the unset -1
       * (pt_bind_names () is long past), and qo_analyze_term () indexes the node array by location, so it must
       * equal the FROM position */
      loc = 0;
      for (spec = node->info.query.q.select.from; spec != after; spec = spec->next)
	{
	  loc++;
	}
      inner_spec->info.spec.location = (short) (loc + 1);

      qo_insert_spec_location (parser, after->next, node, on_conds);

      inner_spec->next = after->next;
      after->next = inner_spec;

      /* stamp the moved ON as pt_bind_names () would: this spec's location on every term, plus (ANTI only)
       * PT_EXPR_INFO_ANTI_JOIN_ON so qo_reduce_equality_terms () keeps them as join predicates */
      (void) parser_walk_tree (parser, info.on_cond, pt_mark_location, &inner_spec->info.spec.location, NULL, NULL);
      if (info.is_anti)
	{
	  (void) parser_walk_tree (parser, info.on_cond, pt_mark_anti_join_on, NULL, NULL, NULL);
	}

      /* unlink the conjunct and free its now empty shell, the subquery shell and its select list with it */
      if (prev == NULL)
	{
	  node->info.query.q.select.where = next;
	}
      else
	{
	  prev->next = next;
	}
      cnf_node->next = NULL;
      parser_free_tree (parser, cnf_node);

      on_conds = parser_append_node (info.on_cond, on_conds);
    }

  node->info.query.q.select.where = parser_append_node (on_conds, node->info.query.q.select.where);
  node->info.query.q.select.where = parser_append_node (null_guards, node->info.query.q.select.where);

  for (spec = node->info.query.q.select.from; spec != NULL; spec = spec->next)
    {
      if (spec->info.spec.join_type == PT_JOIN_SEMI || spec->info.spec.join_type == PT_JOIN_ANTI)
	{
	  mq_regenerate_if_ambiguous (parser, spec, node, node->info.query.q.select.from);
	}
    }

}

/*
 * qo_rewrite_unique_semi_inner () - turn a SEMI JOIN whose ON pins down one inner row per outer row into an
 *   INNER JOIN: same rows, and the planner is free to reorder it (a SEMI inner is frozen behind its outer,
 *   see QO_ADD_SEMI_ANTI_DEP_SET).  Called after qo_rewrite_outerjoin (), which reads the ON of a SEMI JOIN with
 *   no RIGHT OUTER JOIN connected behind it as a term that rejects the NULL-padded rows of an outer join before
 *   it, so that the conversion does not hide that term from it
 *   return: none
 *   parser(in):
 *   node(in/out): a PT_SELECT node
 */
void
qo_rewrite_unique_semi_inner (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *spec;

  for (spec = node->info.query.q.select.from; spec != NULL; spec = spec->next)
    {
      if (spec->info.spec.join_type == PT_JOIN_SEMI && spec->info.spec.derived_table == NULL
	  && spec->info.spec.cte_name == NULL
	  && qo_is_unique_semi_inner (parser, node->info.query.q.select.where, spec))
	{
	  spec->info.spec.join_type = PT_JOIN_INNER;
	}
    }
}


/*
 * qo_check_eq_term_on_column () - does the ON of this spec hold a plain '=' term between this column of the spec
 *      and something that does not read the spec? Such a term fixes the column to one value per row of the side
 *      the spec is joined to
 *   return: bool
 *   parser(in):
 *   where(in): the WHERE list holding the parked ON conjuncts; only those at the spec's location are read
 *   spec(in): the spec whose ON is read
 *   col_name(in): attribute name of the spec's class
 */
static bool
qo_check_eq_term_on_column (PARSER_CONTEXT * parser, PT_NODE * where, PT_NODE * spec, const char *col_name)
{
  PT_NODE *cnf, *mine, *other;
  UINTPTR ref;

  for (cnf = where; cnf != NULL; cnf = cnf->next)
    {
      if (cnf->node_type != PT_EXPR || cnf->or_next != NULL || cnf->info.expr.op != PT_EQ
	  || cnf->info.expr.location != spec->info.spec.location)
	{
	  continue;
	}

      mine = cnf->info.expr.arg1;
      other = cnf->info.expr.arg2;
      if (mine == NULL || mine->node_type != PT_NAME || mine->info.name.spec_id != spec->info.spec.id)
	{
	  mine = cnf->info.expr.arg2;
	  other = cnf->info.expr.arg1;
	}
      if (mine == NULL || mine->node_type != PT_NAME || mine->info.name.spec_id != spec->info.spec.id
	  || mine->info.name.original == NULL || intl_identifier_casecmp (mine->info.name.original, col_name) != 0)
	{
	  continue;
	}

      /* the key is unique in its own type; compared in a wider type (INT as FLOAT) two key values can be equal */
      if (!pt_check_same_datatype (parser, mine, other))
	{
	  continue;
	}

      /* RANDOM () or a serial gives another value for each inner row, so one outer row can match two key values */
      if (!pt_is_result_reuse_safe (parser, other))
	{
	  continue;
	}

      /* the other side must not read the spec, or the equality fixes nothing */
      ref = spec->info.spec.id;
      (void) parser_walk_tree (parser, other, pt_is_spec_referenced, &ref, pt_continue_walk, NULL);
      if (ref != 0)
	{
	  return true;
	}
    }

  return false;
}

/*
 * qo_is_unique_semi_inner () - does the ON of a SEMI JOIN equate every column of a row-identifying key of
 *      the inner? Then at most one inner row matches an outer row, and the SEMI JOIN returns the same rows as
 *      an INNER JOIN
 *   return: bool
 *   parser(in):
 *   where(in): the WHERE list holding every join's parked ON (see qo_move_on_of_explicit_join_to_where ())
 *   spec(in): the SEMI JOIN inner spec
 */
static bool
qo_is_unique_semi_inner (PARSER_CONTEXT * parser, PT_NODE * where, PT_NODE * spec)
{
  PT_NODE *flat;
  DB_OBJECT *classop;
  SM_CLASS_CONSTRAINT *cons;
  int i;

  /* one resolved class: a hierarchy carries no key to rely on */
  flat = spec->info.spec.flat_entity_list;
  if (spec->info.spec.only_all == PT_ALL || flat == NULL || flat->next != NULL)
    {
      return false;
    }

  classop = NULL;
  PT_SPEC_GET_DB_OBJECT (spec, classop);
  if (classop == NULL)
    {
      return false;
    }

  for (cons = sm_class_constraints (classop); cons != NULL; cons = cons->next)
    {
      if (!qo_is_row_identifying_key (cons))
	{
	  continue;
	}

      for (i = 0; cons->attributes[i] != NULL; i++)
	{
	  if (!qo_check_eq_term_on_column (parser, where, spec, cons->attributes[i]->header.name))
	    {
	      break;
	    }
	}

      if (cons->attributes[i] == NULL)
	{
	  return true;
	}
    }

  return false;
}


/*
 * qo_rewrite_subquery_as_derived () - wrap the subquery of a term in a derived table
 *   return: the wrapping query, or NULL on error
 *   parser(in):
 *   cnf_node(in/out): term whose arg2 is an uncorrelated subquery. arg2 is replaced by the wrapping query.
 *
 * Note: the old arg2 is freed. The wrapping query is marked as an uncorrelated subquery.
 */
static PT_NODE *
qo_rewrite_subquery_as_derived (PARSER_CONTEXT * parser, PT_NODE * cnf_node)
{
  PT_NODE *subquery = cnf_node->info.expr.arg2;
  PT_NODE *rewritten;

  rewritten = mq_rewrite_query_as_derived (parser, subquery);
  if (rewritten == NULL)
    {
      return NULL;
    }

  /* move the links of the subquery to the wrapping query first,
   * so that freeing the subquery below does not free the nodes linked after it */
  PT_NODE_MOVE_NUMBER_OUTERLINK (rewritten, subquery);

  /* set as uncorrelated subquery */
  rewritten->info.query.q.select.flavor = PT_USER_SELECT;
  rewritten->info.query.is_subquery = PT_IS_SUBQUERY;
  rewritten->info.query.correlation_level = 0;

  parser_free_tree (parser, subquery);
  cnf_node->info.expr.arg2 = rewritten;

  return rewritten;
}

/*
 * qo_rewrite_subqueries () - Rewrite uncorrelated subquery to join query
 *   return: PT_NODE *
 *   parser(in):
 *   node(in): SELECT node
 *   arg(in):
 *   continue_walk(in):
 *
 * Note: do parser_walk_tree() pre function
 */
PT_NODE *
qo_rewrite_subqueries (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *cnf_node, *arg1, *arg2, *select_list, *arg2_list;
  PT_OP_TYPE op_type;
  PT_NODE *new_spec, *new_attr, *new_func;
  int *idx = (int *) arg;
  bool do_rewrite;
  PT_NODE *save_next, *arg1_next, *new_attr_next, *tmp, *arg2_next;
  PT_OP_TYPE saved_op_type;

  if (node->node_type != PT_SELECT)
    {
      return node;
    }

  /* traverse CNF list */
  for (cnf_node = node->info.query.q.select.where; cnf_node; cnf_node = cnf_node->next)
    {

      if (cnf_node->or_next != NULL)
	{
	  continue;
	}

      if (cnf_node->node_type != PT_EXPR)
	{
	  continue;
	}

      op_type = cnf_node->info.expr.op;
      arg1 = cnf_node->info.expr.arg1;
      arg2 = cnf_node->info.expr.arg2;

      if (arg1 && arg2
	  && (op_type == PT_EQ || op_type == PT_IS_IN || op_type == PT_EQ_SOME || op_type == PT_GT_SOME
	      || op_type == PT_GE_SOME || op_type == PT_LT_SOME || op_type == PT_LE_SOME))
	{
	  /* go ahead */
	}
      else
	{
	  continue;
	}

      select_list = pt_get_select_list (parser, arg2);
      if ((op_type == PT_EQ || op_type == PT_IS_IN || op_type == PT_EQ_SOME) && select_list
	  && PT_IS_COLLECTION_TYPE (arg1->type_enum) && PT_IS_FUNCTION (arg1)
	  && PT_IS_COLLECTION_TYPE (arg2->type_enum) && (PT_IS_FUNCTION (select_list) || PT_IS_CONST (select_list)))
	{
	  /* collection case : (col1,col2) [in or =] (select col1,col2 ...) */
	  arg1 = arg1->info.function.arg_list;
	  if (PT_IS_FUNCTION (select_list))
	    {
	      arg2_list = select_list->info.function.arg_list;
	    }
	  else
	    {
	      arg2_list = select_list->info.value.data_value.set;
	    }
	}
      else if (op_type == PT_EQ)
	{
	  /* one column subquery is not rewrited to join with derived table. ex) col1 = (select col1 ... ) */
	  continue;
	}
      else
	{
	  arg2_list = arg2;
	}

      do_rewrite = false;
      select_list = NULL;

      /* should be 'attr op uncorr-subquery', and select list of the subquery should be indexable-column */
      for (arg1_next = arg1, arg2_next = arg2_list; arg1_next && arg2_next;
	   arg1_next = arg1_next->next, arg2_next = arg2_next->next)
	{
	  if (tp_valid_indextype (pt_type_enum_to_db (arg1_next->type_enum))
	      && (pt_is_attr (arg1_next) || pt_is_function_index_expression (arg1_next)))
	    {
	      if (tp_valid_indextype (pt_type_enum_to_db (arg2_next->type_enum)) && !pt_has_analytic (parser, arg2))
		{
		  select_list = pt_get_select_list (parser, arg2);
		  if (select_list != NULL && arg2->info.query.correlation_level == 0)
		    {
		      assert (pt_length_of_select_list (select_list, EXCLUDE_HIDDEN_COLUMNS) == 1);

		      /* match 'indexable-attr op indexable-uncorr-subquery' */
		      do_rewrite = true;
		    }
		  else
		    {
		      do_rewrite = false;
		      break;
		    }
		}
	      else
		{
		  do_rewrite = false;
		  break;
		}
	    }
	  else
	    {
	      do_rewrite = false;
	      break;
	    }
	}

      if (do_rewrite)
	{
	  /* rewrite subquery to join with derived table */
	  switch (op_type)
	    {
	    case PT_EQ:	/* arg1 = set_func_elements */
	    case PT_IS_IN:	/* arg1 = set_func_elements, attr */
	    case PT_EQ_SOME:	/* arg1 = attr */
	      if (PT_IS_COLLECTION_TYPE (arg2->type_enum) && select_list
		  && (PT_IS_FUNCTION (select_list) || PT_IS_CONST (select_list)))
		{
		  /* if arg2 is collection type then select_list is rewrited to multi col */
		  pt_select_list_to_one_col (parser, arg2, false);
		}

	      /* the join emits an outer row once per matching row of the derived table.
	       * A subquery left without DISTINCT is wrapped, so the duplicates of its rows are removed outside it.
	       * Leaving it out of the join instead would scan its list once per outer row. */
	      if (op_type != PT_EQ && arg2->info.query.all_distinct != PT_DISTINCT)
		{
		  arg2 = qo_rewrite_subquery_as_derived (parser, cnf_node);
		  if (arg2 == NULL)
		    {
		      return NULL;
		    }
		  arg2->info.query.all_distinct = PT_DISTINCT;
		}

	      /* make new derived spec and append it to FROM */
	      if (mq_make_derived_spec (parser, node, arg2, idx, &new_spec, &new_attr) == NULL)
		{
		  return NULL;
		}

	      /* convert to 'attr op attr' */
	      cnf_node->info.expr.arg1 = arg1;
	      arg1 = arg1->next;
	      cnf_node->info.expr.arg1->next = NULL;

	      cnf_node->info.expr.arg2 = new_attr;
	      saved_op_type = cnf_node->info.expr.op;
	      cnf_node->info.expr.op = PT_EQ;

	      if (new_attr != NULL)
		{
		  new_attr = new_attr->next;
		  cnf_node->info.expr.arg2->next = NULL;
		}

	      /* save, cut-off link */
	      save_next = cnf_node->next;
	      cnf_node->next = NULL;

	      /* create the following 'attr op attr' */
	      for (tmp = NULL; arg1 && new_attr; arg1 = arg1_next, new_attr = new_attr_next)
		{
		  tmp = parser_new_node (parser, PT_EXPR);
		  if (tmp == NULL)
		    {
		      PT_INTERNAL_ERROR (parser, "allocate new node");
		      return NULL;
		    }

		  /* save, cut-off link */
		  arg1_next = arg1->next;
		  arg1->next = NULL;
		  new_attr_next = new_attr->next;
		  new_attr->next = NULL;

		  tmp->info.expr.arg1 = arg1;
		  tmp->info.expr.arg2 = new_attr;
		  tmp->info.expr.op = PT_EQ;

		  cnf_node = parser_append_node (tmp, cnf_node);
		}

	      if (tmp)
		{		/* move to the last cnf */
		  cnf_node = tmp;
		}
	      cnf_node->next = save_next;	/* restore link */

	      /* apply qo_rewrite_subqueries() to derived table's subquery */
	      (void) parser_walk_tree (parser, new_spec->info.spec.derived_table, qo_rewrite_subqueries, idx, NULL,
				       NULL);
	      break;

	    case PT_GT_SOME:	/* arg1 = attr */
	    case PT_GE_SOME:	/* arg1 = attr */
	    case PT_LT_SOME:	/* arg1 = attr */
	    case PT_LE_SOME:	/* arg1 = attr */
	      if (arg2->node_type == PT_UNION || arg2->node_type == PT_INTERSECTION || arg2->node_type == PT_DIFFERENCE
		  || pt_has_aggregate (parser, arg2) || arg2->info.query.orderby_for)
		{
		  /* if it is composite query, rewrite to simple query */
		  arg2 = qo_rewrite_subquery_as_derived (parser, cnf_node);
		  if (arg2 == NULL)
		    {
		      return NULL;
		    }
		}

	      /* make new derived spec and append it to FROM */
	      if (mq_make_derived_spec (parser, node, arg2, idx, &new_spec, &new_attr) == NULL)
		{
		  return NULL;
		}

	      /* apply qo_rewrite_subqueries() to derived table's subquery */
	      (void) parser_walk_tree (parser, new_spec->info.spec.derived_table, qo_rewrite_subqueries, idx, NULL,
				       NULL);

	      select_list = pt_get_select_list (parser, arg2);
	      if (select_list == NULL)
		{
		  return NULL;
		}

	      /* convert select list of subquery to MIN()/MAX() */
	      new_func = parser_new_node (parser, PT_FUNCTION);
	      if (new_func == NULL)
		{
		  PT_INTERNAL_ERROR (parser, "allocate new node");
		  return NULL;
		}

	      new_func->info.function.function_type =
		((op_type == PT_GT_SOME || op_type == PT_GE_SOME) ? PT_MIN : PT_MAX);
	      new_func->info.function.all_or_distinct = PT_ALL;
	      new_func->info.function.arg_list = select_list;
	      new_func->type_enum = select_list->type_enum;
	      new_func->data_type = parser_copy_tree (parser, select_list->data_type);
	      arg2->info.query.q.select.list = new_func;
	      /* mark as agg select */
	      PT_SELECT_INFO_SET_FLAG (arg2, PT_SELECT_INFO_HAS_AGG);

	      /* convert to 'attr > new_attr' */
	      cnf_node->info.expr.arg2 = new_attr;
	      if (op_type == PT_GT_SOME)
		{
		  cnf_node->info.expr.op = PT_GT;
		}
	      else if (op_type == PT_GE_SOME)
		{
		  cnf_node->info.expr.op = PT_GE;
		}
	      else if (op_type == PT_LT_SOME)
		{
		  cnf_node->info.expr.op = PT_LT;
		}
	      else
		{
		  cnf_node->info.expr.op = PT_LE;
		}
	      break;

	    default:
	      break;
	    }
	}
    }				/* for (cnf_node = ...) */

  *continue_walk = PT_LIST_WALK;

  return node;
}

/*
 * qo_rewrite_query_without_hidden_col () - Wrap a select that has a hidden column in a derived table that keeps
 *					     only its visible columns
 *   return: the derived query, or the select itself if it has no hidden column or the rewrite fails
 *   parser(in):
 *   node(in): PT_SELECT node
 */
static PT_NODE *
qo_rewrite_query_without_hidden_col (PARSER_CONTEXT * parser, PT_NODE * node)
{
  PT_NODE *t_node, *derived;

  for (t_node = node->info.query.q.select.list; t_node; t_node = t_node->next)
    {
      if (t_node->flag.is_hidden_column)
	{
	  break;
	}
    }

  if (t_node == NULL)
    {
      return node;
    }

  derived = mq_rewrite_query_as_derived (parser, node);
  if (derived == NULL)
    {
      return node;
    }

  PT_NODE_MOVE_NUMBER_OUTERLINK (derived, node);
  derived->info.query.q.select.flavor = node->info.query.q.select.flavor;
  derived->info.query.is_subquery = node->info.query.is_subquery;
  derived->type_enum = node->type_enum;

  parser_free_tree (parser, node);

  return derived;
}

/*
 * qo_rewrite_hidden_col_as_derived () - Rewrite subquery with ORDER BY
 *				      hidden column as derived one
 *   return: PT_NODE *
 *   parser(in):
 *   node(in): QUERY node
 *   parent_node(in):
 *
 * Note: Keep out hidden column from derived select list
 */
PT_NODE *
qo_rewrite_hidden_col_as_derived (PARSER_CONTEXT * parser, PT_NODE * node, PT_NODE * parent_node)
{
  PT_NODE *t_node, *next;

  switch (node->node_type)
    {
    case PT_SELECT:
      if (node->info.query.order_by)
	{
	  bool remove_order_by = true;	/* guessing */

	  /* check parent context */
	  if (parent_node)
	    {
	      switch (parent_node->node_type)
		{
		case PT_FUNCTION:
		  switch (parent_node->info.function.function_type)
		    {
		    case F_TABLE_SEQUENCE:
		      remove_order_by = false;
		      break;
		    default:
		      break;
		    }
		  break;
		default:
		  break;
		}
	    }
	  else
	    {
	      remove_order_by = false;
	    }

	  /* check node context */
	  if (remove_order_by == true)
	    {
	      if (node->info.query.orderby_for)
		{
		  remove_order_by = false;
		}
	    }

	  if (remove_order_by == true)
	    {
	      for (t_node = node->info.query.q.select.list; t_node; t_node = t_node->next)
		{
		  if (t_node->node_type == PT_EXPR && t_node->info.expr.op == PT_ORDERBY_NUM)
		    {
		      remove_order_by = false;
		      break;
		    }
		}
	    }

	  /* remove unnecessary ORDER BY clause */
	  if (remove_order_by == true && !node->info.query.q.select.connect_by)
	    {
	      parser_free_tree (parser, node->info.query.order_by);
	      node->info.query.order_by = NULL;

	      for (t_node = node->info.query.q.select.list; t_node && t_node->next; t_node = next)
		{
		  next = t_node->next;
		  if (next->flag.is_hidden_column)
		    {
		      parser_free_tree (parser, next);
		      t_node->next = NULL;
		      break;
		    }
		}
	    }
	  else
	    {
	      /* Check whether we can rewrite query as derived. */
	      bool skip_query_rewrite_as_derived = false;
	      if (node->info.query.is_subquery == PT_IS_SUBQUERY && node->info.query.order_by != NULL)
		{
		  /* If all nodes in select list are hidden columns, we do not rewrite the query as derived
		   * since we want to avoid null select list. This will avoid the crash for queries like:
		   * set @a = 1; SELECT  (SELECT @a := @a + 1 FROM db_root ORDER BY @a + 1)
		   */
		  skip_query_rewrite_as_derived = true;
		  for (t_node = node->info.query.q.select.list; t_node; t_node = t_node->next)
		    {
		      if (!t_node->flag.is_hidden_column)
			{
			  skip_query_rewrite_as_derived = false;
			}
		    }
		}

	      if (!skip_query_rewrite_as_derived)
		{
		  node = qo_rewrite_query_without_hidden_col (parser, node);
		}
	    }			/* else */
	}
      else if (parent_node == NULL && node->flag.is_click_counter)
	{
	  /* the hidden click counter column would make this UNION operand's list wider than the other's */
	  node = qo_rewrite_query_without_hidden_col (parser, node);
	}
      break;

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      node->info.query.q.union_.arg1 = qo_rewrite_hidden_col_as_derived (parser, node->info.query.q.union_.arg1, NULL);
      node->info.query.q.union_.arg2 = qo_rewrite_hidden_col_as_derived (parser, node->info.query.q.union_.arg2, NULL);
      break;
    default:
      return node;
    }

  return node;
}

/*
 * qo_limit_cuts_aggregate () - would LIMIT 1 cut the rows an aggregate of the query, or of one of its
 *				set operation operands, is computed from?
 *   return: true for an aggregate query without GROUP BY whose HAVING may reject its one row
 *   parser(in):
 *   node(in): QUERY node
 *
 * Note: without GROUP BY the limit becomes inst_num () <= 1 on the rows before they are aggregated,
 *	 so HAVING would test the aggregate of one row. With no HAVING the query gives its one row
 *	 whatever it aggregates, and with GROUP BY the limit counts groups.
 */
static bool
qo_limit_cuts_aggregate (PARSER_CONTEXT * parser, PT_NODE * node)
{
  switch (node->node_type)
    {
    case PT_SELECT:
      return (node->info.query.q.select.group_by == NULL && pt_has_having_with_predicate (parser, node));

    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
      return (qo_limit_cuts_aggregate (parser, node->info.query.q.union_.arg1)
	      || qo_limit_cuts_aggregate (parser, node->info.query.q.union_.arg2));

    default:
      return false;
    }
}

/*
 * qo_add_keylimit_clause () - Add limit clause to subquery exists
 *   return: void
 *   parser(in):
 *   node(in): QUERY node
 */
void
qo_add_limit_clause (PARSER_CONTEXT * parser, PT_NODE * node)
{
  bool has_instnum = false, has_orderbynum = false, has_groupbynum = false;

  if (qo_limit_cuts_aggregate (parser, node))
    {
      /* EXISTS (SELECT MAX (v) FROM t HAVING MAX (v) > 10) needs every row aggregated */
      return;
    }

  if (PT_IS_SELECT (node))
    {
      (void) parser_walk_tree (parser, node->info.query.q.select.where, pt_check_instnum_pre, NULL,
			       pt_check_instnum_post, &has_instnum);
      (void) parser_walk_tree (parser, node->info.query.orderby_for, pt_check_orderbynum_pre, NULL,
			       pt_check_orderbynum_post, &has_orderbynum);
      (void) parser_walk_tree (parser, node->info.query.q.select.having, pt_check_groupbynum_pre, NULL,
			       pt_check_groupbynum_post, &has_groupbynum);
    }
  if (node->info.query.limit != NULL || has_instnum || has_orderbynum || has_groupbynum)
    {
      return;			/* give up */
    }

  PT_NODE *ins_num = parser_new_node (parser, PT_VALUE);
  ins_num->type_enum = PT_TYPE_INTEGER;
  ins_num->info.value.data_value.i = 1;

  node->info.query.limit = ins_num;
  node->info.query.limit->next = NULL;
  node->info.query.flag.rewrite_limit = 1;
}
