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
 * db_vdb.c - Stubs for SQL interface functions.
 */

#ident "$Id$"

#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <sys/timeb.h>
#include <time.h>
#include <assert.h>
#include <utility>

#include "authenticate.h"
#include "db.h"
#include "dbi.h"
#include "db_query.h"
#include "error_manager.h"
#include "chartype.h"
#include "system_parameter.h"
#include "environment_variable.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "parser.h"
#include "parser_message.h"
#include "object_domain.h"
#include "object_representation.h"	/* db_string_put_cs_and_collation */
#include "object_primitive.h"
#include "schema_manager.h"
#include "view_transform.h"
#include "semantic_check.h"
#include "execute_statement.h"
#include "locator_cl.h"
#include "server_interface.h"
#include "db_session.h"
#include "network_interface_cl.h"
#include "transaction_cl.h"
#include "dbtype.h"
#include "histogram_cl.hpp"
#include "optimizer.h"
#include "json_builder.h"
#include "util_func.h"
#include "xasl.h"
#include "query_cl.h"
#include "sp_context_rules.hpp"

#define BUF_SIZE 1024

#define MAX_SERVER_TIME_CACHE	60	/* secs */

#define MAX_XASL_RETRIES 3	/* times an execution prepares again a statement whose XASL left the cache */

#define DB_MAX_SIGNATURE_PLANS 16	/* compilations a statement handle keeps for its other bind signatures */

enum
{
  StatementInitialStage = 0,
  StatementCompiledStage,
  StatementPreparedStage,
  StatementExecutedStage,
};

static struct timeb base_server_timeb = { 0, 0, 0, 0 };
static struct timeb base_client_timeb = { 0, 0, 0, 0 };

/* base_server_timeb is the server's local time read in the client's time zone; this is the server's own epoch */
static time_t base_server_epoch = 0;
static CUB_THREAD_LOCAL int db_Statement_depth = 0;
static CUB_THREAD_LOCAL DB_DATETIME db_Statement_datetime = DATETIME_NULL_VALUE;
static CUB_THREAD_LOCAL unsigned int compile_env_version = 0;	/* db_compile_environment_version () */

static int get_dimension_of (PT_NODE ** array);
static bool db_may_change_compile_environment (int stmt_type);
static DB_SESSION *db_open_local (void);
static DB_SESSION *initialize_session (DB_SESSION * session);
static DB_SESSION *db_open_buffer_copy_local (const char *text, size_t len);
static bool db_needs_bind_signature_plan (const DB_SESSION * session);
static int db_use_bind_signature_plan (DB_SESSION * session, int count, DB_VALUE * values);
static bool db_take_signature_plan (DB_SESSION * session, int count, const DB_VALUE * values, bool current_environment);
static bool db_keeps_signature_plan (const DB_SESSION * replaced);
static bool db_compiles_at_execution (DB_SESSION * session, int stmt_ndx);
static void db_swap_compilation (DB_SESSION * a, DB_SESSION * b);
static int db_compile_signature_text (DB_SESSION * session, int count, DB_VALUE * values,
				      const PARSER_CONTEXT * bind_domains_from, DB_SESSION ** typed_p);
static int db_recompile_for_bind_signature (DB_SESSION * session, int count, DB_VALUE * values);
static int db_execute_and_keep_statement_local (DB_SESSION * session, int stmt_ndx, DB_QUERY_RESULT ** result);
static int db_execute_and_keep_statement_local_internal (DB_SESSION * session, int stmt_ndx, DB_QUERY_RESULT ** result);
static void db_drop_auto_params (PARSER_CONTEXT * parser, int count_before);
static int db_keep_text_values (DB_SESSION * session, int count, const DB_VALUE * values);
static void db_forget_text_values (DB_SESSION * session);
static DB_OBJLIST *db_get_all_chosen_classes (int (*p) (MOBJ o));
static int is_vclass_object (MOBJ class_);
static char *get_reasonable_predicate (DB_ATTRIBUTE * att, char *predicate, int predicate_buf_sz);
static void update_execution_values (PARSER_CONTEXT * parser, int result, CUBRID_STMT_TYPE statement_type);
static void copy_execution_values (EXECUTION_STATE_VALUES * source, EXECUTION_STATE_VALUES * destination);
static int values_list_to_values_array (PARSER_CONTEXT * parser, PT_NODE * values_list, DB_VALUE_ARRAY * values_array);
static int set_prepare_info_into_list (DB_PREPARE_INFO * prepare_info, PT_NODE * statement);
static PT_NODE *char_array_to_name_list (PARSER_CONTEXT * parser, char **names, int length);
static int do_process_prepare_statement (DB_SESSION * session, PT_NODE * statement);
static int db_make_deferred_plan (PARSER_CONTEXT * parser, PT_NODE * statement);
static int db_plan_first_values (PARSER_CONTEXT * parser, PT_NODE * statement);
static int do_get_prepared_statement_info (DB_SESSION * session, int stmt_idx, int *subquery_num,
					   DB_PREPARE_SUBQUERY_INFO ** subquery_info);
static int do_set_user_host_variables (DB_SESSION * session, PT_NODE * using_list);
static int do_cast_host_variables_to_expected_domain (DB_SESSION * session);
static void db_bind_value_types (PARSER_CONTEXT * parser, int count, const DB_VALUE * values);
static int db_do_statement_with_savepoint (PARSER_CONTEXT * parser, PT_NODE * statement,
					   int (*do_func) (PARSER_CONTEXT *, PT_NODE *));
static int do_recompile_and_execute_prepared_statement (DB_SESSION * session, PT_NODE * statement,
							DB_QUERY_RESULT ** result);
static int do_replan_statement_with_bind_peek (PARSER_CONTEXT * parser, PT_NODE * statement);
static int do_replan_statement_internal (PARSER_CONTEXT * parser, PT_NODE * statement, bool force_compile);
static PT_NODE *db_reset_cte_xasl_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);

/* what one bind-value check of the hint (or the first peek) says about the cached plan */
typedef enum
{
  BIND_WATCH_OFF,		/* not checked */
  BIND_WATCH_KEEP,		/* checked, and every predicate is inside the band */
  BIND_WATCH_REPLAN,		/* checked, and one is not: regenerate the plan */
  BIND_WATCH_STOP,		/* checked, but nothing here can be priced */
  BIND_WATCH_ERROR		/* the check ended the transaction: the statement fails with the error left set */
} BIND_WATCH_VERDICT;

static BIND_WATCH_STATE **db_stmt_bind_watch_ptr (PT_NODE * statement);
static BIND_WATCH_STATE *db_stmt_bind_watch_state (PARSER_CONTEXT * parser, PT_NODE * statement);
static bool db_bind_watch_is_open (PT_NODE * statement);
static BIND_WATCH_VERDICT db_bind_watch_verdict (PARSER_CONTEXT * parser, PT_NODE * statement);
static int db_compile_statement_local_internal (DB_SESSION * session);
static int db_bind_check_aborted_error (BIND_WATCH_STATE * ws);
static bool db_bind_variant_mode (PT_NODE * statement);
static int db_bind_variant_choose (PARSER_CONTEXT * parser, PT_NODE * statement);
static int db_bind_variant_restart (PARSER_CONTEXT * parser, PT_NODE * statement, BIND_WATCH_STATE * ws);
static int db_bind_variant_step (PARSER_CONTEXT * parser, PT_NODE * statement);
static int do_reexecute_prepared_statement_from_kept_tree (DB_SESSION * session, DB_SESSION * kept,
							   PT_NODE * statement, DB_QUERY_RESULT ** result,
							   bool force_replan, bool * signature_miss);
static DB_SESSION *db_prepared_tree_take (const char *name, const char *text);
static void db_prepared_tree_put_back (DB_SESSION * kept);
static bool db_prepared_tree_register (DB_SESSION * owner, const char *name, DB_SESSION * subsession);
static void db_prepared_tree_remove (const char *name);
static int do_process_deallocate_prepare (DB_SESSION * session, PT_NODE * statement);
static bool is_allowed_as_prepared_statement (PT_NODE * node);
static bool is_allowed_as_prepared_statement_with_hv (PT_NODE * node);
static bool db_check_limit_need_recompile (PARSER_CONTEXT * parser, PT_NODE * statement, int xasl_flag);
static bool db_check_where_need_recompile (PARSER_CONTEXT * parser, PT_NODE * statement, int xasl_flag);

static bool db_can_execute_statement_with_autocommit (PARSER_CONTEXT * parser, PT_NODE * statement);
static PT_NODE *do_process_prepare_subquery_pre (PARSER_CONTEXT * parser, PT_NODE * stmt, void *arg,
						 int *continue_walk);

static PT_NODE *do_execute_cte_pre (PARSER_CONTEXT * parser, PT_NODE * stmt, void *arg, int *continue_walk);
static bool db_query_has_bind_sensitive_hint (const PT_NODE * query);

/*
 * db_query_has_bind_sensitive_hint () - does the query, or a member of the set operation it is, carry the
 *                                       BIND_SENSITIVE hint?
 * return     : true when it does
 * query (in) : a query node (PT_IS_QUERY)
 *
 * Note: the hint attaches to the SELECT it is written in (scanner_support.c), and a set operation has no place for
 *       a hint of its own, so the hint of a UNION, DIFFERENCE or INTERSECTION statement is the hint of any of its
 *       members. Replanning is decided for the whole statement, so a hint in one member asks for it.
 */
static bool
db_query_has_bind_sensitive_hint (const PT_NODE * query)
{
  if (query == NULL)
    {
      return false;
    }
  if ((query->info.query.hint & PT_HINT_BIND_SENSITIVE) != 0)
    {
      return true;
    }
  if (query->node_type == PT_UNION || query->node_type == PT_DIFFERENCE || query->node_type == PT_INTERSECTION)
    {
      return (db_query_has_bind_sensitive_hint (query->info.query.q.union_.arg1)
	      || db_query_has_bind_sensitive_hint (query->info.query.q.union_.arg2));
    }
  return false;
}

/*
 * db_is_bind_sensitive () - is value-adaptive replanning requested for this statement?
 * return         : true when the statement carries the BIND_SENSITIVE hint or the
 *                  plan_cache_bind_sensitivity parameter is on
 * statement (in) : statement being executed
 *
 * Note: the hint is the per-statement form of the parameter, for systems where only a few
 *       queries benefit from replanning per bind value while the rest would just pay the
 *       fingerprint cost. Plain OR: there is no NO_BIND_SENSITIVE counterpart because the
 *       parameter is off by default.
 */
static bool
db_is_bind_sensitive (PT_NODE * statement)
{
  if (statement != NULL)
    {
      PT_HINT_ENUM hint = PT_HINT_NONE;

      if (PT_IS_QUERY (statement))
	{
	  if (db_query_has_bind_sensitive_hint (statement))
	    {
	      return true;
	    }
	}
      else if (statement->node_type == PT_UPDATE)
	{
	  hint = statement->info.update.hint;
	}
      else if (statement->node_type == PT_DELETE)
	{
	  hint = statement->info.delete_.hint;
	}
      if ((hint & PT_HINT_BIND_SENSITIVE) != 0)
	{
	  return true;
	}
    }
  /* the parameter acts on the statements prepared with it on: their plan cache key names it (PRM_FOR_QRY_STRING).  A
   * statement prepared before the session turned it on keeps the key the sessions with the default setting share, and
   * a replan of it would compile their entry again with this session's plan (CBRD-28659) */
  return (prm_get_bool_value (PRM_ID_PLAN_CACHE_BIND_SENSITIVITY)
	  && statement != NULL && sysprm_is_in_qry_string (PRM_ID_PLAN_CACHE_BIND_SENSITIVITY, statement->alias_print));
}

/*
 * db_stmt_bind_watch_ptr () - the statement's bind-value watch slot, when the statement type
 *   takes part in bind-value plan fixing (queries, UPDATE, DELETE)
 * return         : pointer to the watch-state pointer, or NULL
 * statement (in) : statement being executed
 */
static BIND_WATCH_STATE **
db_stmt_bind_watch_ptr (PT_NODE * statement)
{
  if (statement == NULL)
    {
      return NULL;
    }
  if (PT_IS_QUERY (statement))
    {
      return &statement->info.query.bind_watch;
    }
  if (statement->node_type == PT_UPDATE)
    {
      return &statement->info.update.bind_watch;
    }
  if (statement->node_type == PT_DELETE)
    {
      return &statement->info.delete_.bind_watch;
    }
  return NULL;
}

/*
 * db_stmt_bind_watch_state () - the statement's bind-value state, allocated on first use
 * return         : the state, NULL for a statement type that has none (or out of memory)
 */
static BIND_WATCH_STATE *
db_stmt_bind_watch_state (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  BIND_WATCH_STATE **ws_p = db_stmt_bind_watch_ptr (statement);
  BIND_WATCH_STATE *ws;

  if (ws_p == NULL)
    {
      return NULL;
    }
  if (*ws_p != NULL)
    {
      return *ws_p;
    }
  ws = (BIND_WATCH_STATE *) parser_alloc (parser, sizeof (BIND_WATCH_STATE));
  if (ws == NULL)
    {
      er_clear ();
      return NULL;
    }
  memset (ws, 0, sizeof (BIND_WATCH_STATE));
  ws->terms = -1;
  ws->base_known = false;
  ws->state = BIND_VARIANT_STATE_WATCH;
  ws->cur_variant = -1;
  *ws_p = ws;
  return ws;
}

/*
 * db_bind_watch_is_open () - does this execution owe a check of the hint path?
 * return         : true when the fingerprint must be compared on this execution
 * statement (in) : statement being executed
 *
 * Two reasons:
 *   - the hint (BIND_SENSITIVE / plan_cache_bind_sensitivity): every execution, no limit --
 *     the user asked for it;
 *   - the driver-neutral first peek: the plan was chosen with unbound markers, so the first
 *     execution prices it once (what develop does with the feature off).
 * Statements in plan-variant mode never get here (db_bind_variant_mode ()).
 */
static bool
db_bind_watch_is_open (PT_NODE * statement)
{
  if (db_stmt_bind_watch_ptr (statement) == NULL)
    {
      return false;
    }
  /* with the plan cache off every execution makes its plan under its own values */
  return prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_ENTRIES) > 0
    && (db_is_bind_sensitive (statement) || statement->flag.hv_pred_plan_unpeeked);
}

/*
 * db_bind_check_aborted_error () - the error of a bind-value check that ended the transaction
 * return         : the error left set by the check (never NO_ERROR)
 * ws (in)        : the statement's watch state
 *
 * Note: the check of the statistics behind a fingerprint is a request, and a request can make this transaction a
 *       deadlock victim or find the server down. Its false is then not "nothing here is priced by a histogram":
 *       the statement must fail with that error instead of running in the next transaction. The values are
 *       forgotten too, so that the next execution checks them again whatever the interval says.
 */
static int
db_bind_check_aborted_error (BIND_WATCH_STATE * ws)
{
  int err = er_errid ();

  ws->value_hash = 0;
  if (err == NO_ERROR)
    {
      /* the walk left it set; never let an abort pass for a success */
      assert (false);
      err = ER_FAILED;
    }
  return err;
}

/*
 * db_bind_watch_verdict () - one check of the hint path (or the first peek)
 * return         : what the caller should do with the plan
 * parser (in)    : parser holding the statement and the bound values
 * statement (in) : statement being executed
 */
static BIND_WATCH_VERDICT
db_bind_watch_verdict (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  BIND_WATCH_STATE *ws;
  UINT64 value_hash;
  bool usable = false;
  bool replan, hinted;

  if (!db_bind_watch_is_open (statement))
    {
      return BIND_WATCH_OFF;
    }
  ws = db_stmt_bind_watch_state (parser, statement);
  if (ws == NULL)
    {
      return BIND_WATCH_OFF;
    }

  value_hash = histogram_bind_value_hash (parser);
  if (histogram_bind_same_values (ws, value_hash))
    {
      /* the same values as the last check, which is recent: no estimate can have moved */
      return BIND_WATCH_KEEP;
    }
  hinted = db_is_bind_sensitive (statement);

  replan = histogram_bind_watch_check (parser, statement, ws, hinted ? BIND_WATCH_HINT_BAND : BIND_WATCH_BAND, &usable);
  if (!usable && histogram_bind_check_aborted ())
    {
      /* not "nothing to price": leave the watch as it is and let the caller fail the statement */
      (void) db_bind_check_aborted_error (ws);
      return BIND_WATCH_ERROR;
    }
  if (!usable)
    {
      if (statement->flag.hv_pred_plan_unpeeked
	  && (histogram_stmt_has_having_hv_predicate (parser, statement) || statement->flag.limit_guess_unpeeked))
	{
	  /* the plan was chosen with unbound markers on HAVING aggregates the planner prices with a value
	   * but the fingerprint cannot watch -- COUNT (*) > ? or SUM (x) > ? (CBRD-27811) -- or with the
	   * guessed rows of a LIMIT or ORDERBY_NUM () bound it saw no value of (CBRD-28454): price them
	   * once with the first values */
	  return BIND_WATCH_REPLAN;
	}
      /* nothing in this statement is priced by a histogram, and that cannot change while this
       * plan lives -- the plan is invalidated together with the statistics */
      return BIND_WATCH_STOP;
    }
  if (!replan)
    {
      return BIND_WATCH_KEEP;
    }
  ws->replans++;
  return BIND_WATCH_REPLAN;
}

/*
 * db_bind_variant_mode () - does this statement choose among plan variants (bind_variant.h)?
 * return         : true for a SELECT picked by target selection while the feature is on, unless
 *                  the hint asks for the every-execution path instead
 *
 * A statement that compiles on every prepare (the RECOMPILE hint, a DBLink DML) has no use for
 * the variants: it runs the plan it has just compiled. Choosing a variant would run a plan
 * compiled for another execution, and its compiles would not be the variants' to make.
 */
static bool
db_bind_variant_mode (PT_NODE * statement)
{
  if (statement == NULL || !statement->flag.bind_watch_candidate || statement->flag.cannot_prepare
      || statement->flag.recompile)
    {
      return false;
    }
  if (!PT_IS_QUERY (statement))
    {
      /* UPDATE / DELETE only on the server-side path, whose plan is one cache entry named by the
       * statement text. The client-side path (triggers, views) prepares a fresh internal SELECT
       * each time; a variant compile there would replace the query's base entry. */
      if (!((statement->node_type == PT_UPDATE && statement->info.update.server_update)
	    || (statement->node_type == PT_DELETE && statement->info.delete_.server_delete)))
	{
	  return false;
	}
    }
  return (prm_get_integer_value (PRM_ID_PLAN_CACHE_BIND_VARIANTS) > 0
	  && prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_ENTRIES) > 0 && !db_is_bind_sensitive (statement));
}

/*
 * db_stmt_bind_variant_key_ptr () - where the statement keeps the key of its current plan variant
 */
static const char **
db_stmt_bind_variant_key_ptr (PT_NODE * statement)
{
  if (PT_IS_QUERY (statement))
    {
      return &statement->info.query.bind_variant_key;
    }
  if (statement->node_type == PT_UPDATE)
    {
      return &statement->info.update.bind_variant_key;
    }
  if (statement->node_type == PT_DELETE)
    {
      return &statement->info.delete_.bind_variant_key;
    }
  return NULL;
}

/*
 * db_bind_variant_key () - the hash-text key of one variant of the base entry's generation,
 *   built once per generation and kept in the state
 */
static const char *
db_bind_variant_key (PARSER_CONTEXT * parser, BIND_WATCH_STATE * ws, int variant)
{
  char buf[96];

  if (variant < 0 || variant >= BIND_VARIANT_MAX_COMPILES)
    {
      return NULL;
    }
  if (ws->variant_key[variant] == NULL)
    {
      snprintf (buf, sizeof (buf), BIND_VARIANT_KEY_FORMAT, CACHE_TIME_AS_ARGS (&ws->base_time), variant);
      ws->variant_key[variant] = pt_append_string (parser, NULL, buf);
    }
  return ws->variant_key[variant];
}

/*
 * db_bind_variant_remember () - keep the statement's XASL_ID as its current variant's
 */
static void
db_bind_variant_remember (PT_NODE * statement)
{
  BIND_WATCH_STATE **ws_p = db_stmt_bind_watch_ptr (statement);
  BIND_WATCH_STATE *ws = (ws_p != NULL) ? *ws_p : NULL;

  if (ws == NULL || ws->cur_variant < 0 || ws->cur_variant >= BIND_VARIANT_MAX_COMPILES || statement->xasl_id == NULL)
    {
      return;
    }
  XASL_ID_COPY (&ws->variant_id[ws->cur_variant], statement->xasl_id);
  ws->id_known[ws->cur_variant] = true;
}

/*
 * db_bind_variant_switch () - make the statement's XASL_ID the plan of a variant
 * return         : error code
 * variant (in)   : the variant; -1 = the base entry
 * compile (in)   : compile it under the current values even when it is cached (a new variant)
 *
 * A variant this statement ran before is reached by its remembered XASL_ID, without a round
 * trip. Otherwise this is a cache lookup; when the variant's entry was evicted it is compiled
 * again under the current values, which are the nearest to it anyway -- that decides nothing
 * about which plans the query has. It may also be missing because the whole generation is gone:
 * ws->variant_missed has db_bind_variant_step look at the base entry.
 */
static int
db_bind_variant_switch (PARSER_CONTEXT * parser, PT_NODE * statement, BIND_WATCH_STATE * ws, int variant, bool compile)
{
  const char **key_p = db_stmt_bind_variant_key_ptr (statement);
  const char *old_key;
  int err;

  if (!compile && variant == ws->cur_variant && statement->xasl_id != NULL)
    {
      return NO_ERROR;
    }
  old_key = *key_p;
  *key_p = (variant >= 0) ? db_bind_variant_key (parser, ws, variant) : NULL;

  if (!compile && variant >= 0 && variant < BIND_VARIANT_MAX_COMPILES && ws->id_known[variant])
    {
      XASL_ID *xasl_id = (XASL_ID *) malloc (sizeof (XASL_ID));

      if (xasl_id != NULL)
	{
	  XASL_ID_COPY (xasl_id, &ws->variant_id[variant]);
	  /* only the plan picked by bind values changes; the split-off DELETEs keep theirs */
	  free_and_init (statement->xasl_id);
	  statement->xasl_id = xasl_id;
	  ws->cur_variant = variant;
	  return NO_ERROR;
	}
    }

  err = do_replan_statement_internal (parser, statement, compile);
  if (err != NO_ERROR)
    {
      /* keep the key on the variant cur_variant names, so a later prepare of the statement
       * does not file its plan under the variant that failed */
      *key_p = old_key;
      return err;
    }
  ws->cur_variant = variant;
  db_bind_variant_remember (statement);
  if (!compile && variant >= 0 && !statement->flag.use_plan_cache)
    {
      ws->variant_missed = true;
    }
  return NO_ERROR;
}

/*
 * db_bind_variant_learn () - keep what the server said about the query's variants
 */
static void
db_bind_variant_learn (BIND_WATCH_STATE * ws, const BIND_VARIANT_REPLY * reply)
{
  int i;

  if (reply->state != BIND_VARIANT_STATE_WATCH && ws->state == BIND_VARIANT_STATE_WATCH)
    {
      _er_log_debug (ARG_FILE_LINE, "bind variant learning done: %d plan(s) from %d compile(s) -- %s\n",
		     reply->plans, reply->compiles, (reply->state == BIND_VARIANT_STATE_DONE)
		     ? "the plan is final, values are no longer checked" : "each execution runs the nearest plan");
    }
  ws->state = reply->state;
  ws->plans = reply->plans;
  ws->n_records = reply->n_records;
  for (i = 0; i < reply->n_records && i < BIND_VARIANT_MAX_COMPILES; i++)
    {
      ws->records[i] = reply->records[i];
    }
}

/*
 * db_bind_variant_nearest () - run the variant nearest to the values
 */
static int
db_bind_variant_nearest (PARSER_CONTEXT * parser, PT_NODE * statement, BIND_WATCH_STATE * ws,
			 const BIND_FINGERPRINT * fp)
{
  double dist = DBL_MAX;
  int i = bind_variant_nearest (ws->records, ws->n_records, fp, BIND_WATCH_ROW_FLOOR, &dist);

  if (i < 0)
    {
      return NO_ERROR;
    }
  return db_bind_variant_switch (parser, statement, ws, ws->records[i].variant, false);
}

/*
 * db_bind_variant_rebase () - attach the statement to the query's current base entry: its
 *   generation is gone (DDL, eviction, cache drop, recompile threshold), so the variants start over
 */
static int
db_bind_variant_rebase (PARSER_CONTEXT * parser, PT_NODE * statement, BIND_WATCH_STATE * ws)
{
  int err, i;

  ws->base_known = false;
  ws->state = BIND_VARIANT_STATE_WATCH;
  ws->n_records = 0;
  ws->cur_variant = -1;
  ws->variant_missed = false;
  ws->polls = 0;
  ws->checks = 0;
  ws->plans = 0;
  for (i = 0; i < BIND_VARIANT_MAX_COMPILES; i++)
    {
      ws->id_known[i] = false;
      ws->variant_key[i] = NULL;	/* the keys name the old generation */
    }
  /* the generation ended with a DDL or the statistics may be new: price everything again */
  memset (&ws->memo, 0, sizeof (ws->memo));
  *db_stmt_bind_variant_key_ptr (statement) = NULL;

  err = do_replan_statement_internal (parser, statement, false);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (statement->xasl_id != NULL)
    {
      ws->base_sha1 = statement->xasl_id->sha1;
      ws->base_time = statement->xasl_id->time_stored;
      ws->base_known = true;
    }
  return NO_ERROR;
}

/*
 * db_bind_variant_choose () - choose the plan variant this execution runs (bind_variant.h)
 * return         : error code; on success statement->xasl_id is the plan to run
 * parser (in)    : parser holding the statement and the bound values
 * statement (in) : SELECT in plan-variant mode, prepared
 *
 * The same values as the previous execution run the same plan, unchecked. New values are
 * fingerprinted and matched against the directory this client already has; only when nothing
 * there suits does the client ask the server, which answers with a variant another client added
 * since, or reserves one to compile while the query is still learning. A compile that produced
 * a plan the query already has is folded into that variant. Once the query is done learning:
 * one plan means the values are not looked at again, several mean each new set of values runs
 * the nearest plan, without asking the server and without compiling.
 */
static int
db_bind_variant_choose (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  BIND_WATCH_STATE *ws;
  BIND_FINGERPRINT fp;
  BIND_VARIANT_REQUEST req;
  BIND_VARIANT_REPLY reply;
  UINT64 value_hash;
  int err, attempt, k, i;
  double dist;

  ws = db_stmt_bind_watch_state (parser, statement);
  if (ws == NULL)
    {
      return NO_ERROR;
    }

  if (ws->state == BIND_VARIANT_STATE_WATCH && ws->plans == 1 && ws->checks >= BIND_VARIANT_SETTLE_CHECKS)
    {
      /* still one plan after that many sets of new values: take the query as stable */
      ws->state = BIND_VARIANT_STATE_DONE;
      _er_log_debug (ARG_FILE_LINE, "bind variant learning done: 1 plan after %d checks -- the plan is final, "
		     "values are no longer checked\n", ws->checks);
    }
  if (ws->state == BIND_VARIANT_STATE_DONE)
    {
      /* one plan, or nothing to choose by: the values are not looked at again, not even hashed */
      return NO_ERROR;
    }

  value_hash = histogram_bind_value_hash (parser);
  if (histogram_bind_same_values (ws, value_hash) && ws->cur_variant >= 0)
    {
      return NO_ERROR;
    }
  if (ws->state == BIND_VARIANT_STATE_WATCH)
    {
      ws->checks++;
    }

  if (!histogram_bind_fingerprint (parser, statement, &fp, NULL, &ws->memo))
    {
      if (histogram_bind_check_aborted ())
	{
	  /* the check ended the transaction: the state stays, the statement fails */
	  return db_bind_check_aborted_error (ws);
	}
      /* no predicate of the statement is backed by a histogram: the plan cannot depend on the
       * values, and that cannot change while the plan lives */
      ws->state = BIND_VARIANT_STATE_DONE;
      return NO_ERROR;
    }
  if (!bind_fingerprint_known (&fp))
    {
      /* these values price nothing (types the histograms do not hold): there is nothing to
       * choose a plan by, so this execution keeps the one in hand -- and only this execution:
       * the next values may well be priceable */
      return NO_ERROR;
    }

  if (!ws->base_known)
    {
      if (statement->xasl_id == NULL)
	{
	  return NO_ERROR;
	}
      ws->base_sha1 = statement->xasl_id->sha1;
      ws->base_time = statement->xasl_id->time_stored;
      ws->base_known = true;
      ws->cur_variant = -1;
    }

  /* the directory this client already holds first: a variant that suits costs no round trip.
   * Once the query is done learning the nearest one is taken whatever the distance. */
  i = bind_variant_nearest (ws->records, ws->n_records, &fp, BIND_WATCH_ROW_FLOOR, &dist);
  if (i >= 0 && (dist < BIND_WATCH_BAND || ws->state == BIND_VARIANT_STATE_SELECT))
    {
      return db_bind_variant_switch (parser, statement, ws, ws->records[i].variant, false);
    }
  if (ws->state == BIND_VARIANT_STATE_SELECT)
    {
      return NO_ERROR;
    }

  memset (&req, 0, sizeof (req));
  req.op = BIND_VARIANT_OP_CHECK;
  req.limit = prm_get_integer_value (PRM_ID_PLAN_CACHE_BIND_VARIANTS);
  req.band = BIND_WATCH_BAND;
  req.floor = BIND_WATCH_ROW_FLOOR;
  req.fp = fp;

  for (attempt = 0; attempt < 2; attempt++)
    {
      req.sha1 = ws->base_sha1;
      req.time_stored = ws->base_time;
      /* the error stack level lets an interrupt here be ignored like any other failure of this request */
      er_stack_push ();
      err = qmgr_bind_variant (&req, &reply);
      er_stack_pop ();
      if (err != NO_ERROR)
	{
	  /* the plan in hand still answers the query; never fail it over the variants */
	  er_clear ();
	  ws->state = BIND_VARIANT_STATE_DONE;
	  return NO_ERROR;
	}
      if (reply.result != BIND_VARIANT_NOT_FOUND)
	{
	  break;
	}
      err = db_bind_variant_rebase (parser, statement, ws);
      if (err != NO_ERROR)
	{
	  return err;
	}
      if (!ws->base_known)
	{
	  return NO_ERROR;
	}
    }
  if (reply.result == BIND_VARIANT_NOT_FOUND)
    {
      ws->state = BIND_VARIANT_STATE_DONE;
      return NO_ERROR;
    }

  /* the record nearest to these values before this request, to tell the log what moved */
  i = bind_variant_nearest (reply.records, reply.n_records, &fp, BIND_WATCH_ROW_FLOOR, &dist);
  db_bind_variant_learn (ws, &reply);

  switch (reply.result)
    {
    case BIND_VARIANT_MATCH:
      return db_bind_variant_switch (parser, statement, ws, reply.variant, false);

    case BIND_VARIANT_FROZEN:
      if (ws->state == BIND_VARIANT_STATE_WATCH && ++ws->polls >= BIND_VARIANT_MAX_POLLS)
	{
	  /* done learning but a variant is still being compiled, and it may never come back
	   * (its client died): settle on the plans there are */
	  ws->state = (reply.plans <= 1) ? BIND_VARIANT_STATE_DONE : BIND_VARIANT_STATE_SELECT;
	  _er_log_debug (ARG_FILE_LINE, "bind variant learning done: %d plan(s), a compile never came back\n",
			 reply.plans);
	}
      if (ws->state == BIND_VARIANT_STATE_DONE)
	{
	  /* one plan: every record reaches it */
	  return (ws->n_records > 0) ? db_bind_variant_switch (parser, statement, ws, ws->records[0].variant,
							       false) : NO_ERROR;
	}
      /* several plans, or a compile still in flight (asked again next time): the nearest */
      return db_bind_variant_nearest (parser, statement, ws, &fp);

    case BIND_VARIANT_COMPILE:
      k = reply.variant;
      parser->bind_plan_sig = 0;
      err = db_bind_variant_switch (parser, statement, ws, k, true);
      if (err != NO_ERROR)
	{
	  /* give the reserved variant back, or the query would count it as a compile in flight
	   * until its base entry goes (the server also expires it, for a client that dies here) */
	  memset (&req, 0, sizeof (req));
	  req.op = BIND_VARIANT_OP_ABANDON;
	  req.sha1 = ws->base_sha1;
	  req.time_stored = ws->base_time;
	  req.variant = k;
	  er_stack_push ();
	  (void) qmgr_bind_variant (&req, &reply);
	  er_stack_pop ();
	  return err;
	}

      memset (&req, 0, sizeof (req));
      req.op = BIND_VARIANT_OP_REGISTER;
      req.sha1 = ws->base_sha1;
      req.time_stored = ws->base_time;
      req.limit = prm_get_integer_value (PRM_ID_PLAN_CACHE_BIND_VARIANTS);
      req.variant = k;
      req.plan_sig = parser->bind_plan_sig;
      req.fp = fp;
      er_stack_push ();
      err = qmgr_bind_variant (&req, &reply);
      er_stack_pop ();
      if (err != NO_ERROR || reply.result == BIND_VARIANT_NOT_FOUND)
	{
	  /* the compiled plan suits these values; run it and let the next request sort it out */
	  er_clear ();
	  return NO_ERROR;
	}

      {
	/* the labels are built only here, for the log: a compile is rare, a fingerprint is not */
	char names[BIND_WATCH_MAX_TERMS][BIND_WATCH_NAME_LEN];
	char buf[BIND_WATCH_MAX_TERMS * (BIND_WATCH_NAME_LEN + 32)];
	BIND_FINGERPRINT named;

	buf[0] = '\0';
	if (histogram_bind_fingerprint (parser, statement, &named, names, &ws->memo))
	  {
	    histogram_bind_describe (buf, sizeof (buf), &named, names, (i >= 0) ? &ws->records[i].fp : NULL);
	  }
	else if (histogram_bind_check_aborted ())
	  {
	    return db_bind_check_aborted_error (ws);
	  }
	if (reply.result == BIND_VARIANT_SAME_PLAN && reply.variant != k)
	  {
	    _er_log_debug (ARG_FILE_LINE, "bind variant compile: same plan as #%d (%d compile(s), %d plan(s)); %s\n",
			   reply.variant, reply.compiles, reply.plans, buf);
	    db_bind_variant_learn (ws, &reply);
	    return db_bind_variant_switch (parser, statement, ws, reply.variant, false);
	  }
	_er_log_debug (ARG_FILE_LINE, "bind variant compile: new plan #%d (%d compile(s), %d plan(s)); %s\n", k,
		       reply.compiles, reply.plans, buf);
	db_bind_variant_learn (ws, &reply);
      }
      return NO_ERROR;

    default:
      return NO_ERROR;
    }
}

/*
 * db_bind_variant_restart () - choose the plan variant this execution runs from the query's current
 *   base entry, after an entry of the generation the statement knows was not found
 * return         : error code
 */
static int
db_bind_variant_restart (PARSER_CONTEXT * parser, PT_NODE * statement, BIND_WATCH_STATE * ws)
{
  int err = db_bind_variant_rebase (parser, statement, ws);

  if (err == NO_ERROR)
    {
      err = db_bind_variant_choose (parser, statement);
      /* the base entry is the current one: a variant missing now was only evicted */
      ws->variant_missed = false;
    }
  return err;
}

/*
 * db_bind_variant_step () - choose the plan variant this execution runs (bind_variant.h)
 * return         : error code; on success statement->xasl_id is the plan to run
 * parser (in)    : parser holding the statement and the bound values
 * statement (in) : SELECT in plan-variant mode, prepared
 *
 * A client that is done learning never asks the server, so it would go on with the plans of a
 * generation the server has dropped, compiling each of them again under the old names. A variant
 * that is not in the cache tells it to look.
 */
static int
db_bind_variant_step (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  BIND_WATCH_STATE **ws_p;
  int err = db_bind_variant_choose (parser, statement);

  ws_p = db_stmt_bind_watch_ptr (statement);
  if (err == NO_ERROR && ws_p != NULL && *ws_p != NULL && (*ws_p)->variant_missed)
    {
      err = db_bind_variant_restart (parser, statement, *ws_p);
    }
  return err;
}

int g_open_buffer_control_flags = 0;

/* Registry of the compiled subsessions of SQL-level prepared statements
 * (PREPARE name FROM '...'). Keeping the post-transform tree between EXECUTE requests
 * lets the bind-sensitivity check regenerate only the plan and the XASL when the USING
 * values land in a different histogram bucket; parsing, semantic checks and rewrites
 * are not repeated.
 *
 * A kept subsession carries the prepared name in `kept_stmt_name` and hangs on the client's
 * list db_Kept_trees (linked through the subsession's own `next`). CBRD-27583: a
 * prepared name belongs to the server session, which outlives the client sessions (csql
 * opens one per statement, the CAS one per request), so the list is the client's, not a
 * session's: an entry carries the server session it was prepared in (`kept_session_id`) and
 * matches only in that session and for the statement text the server holds for the name
 * (another CAS sharing the server session may have prepared it again). A change of server
 * session (db_set_session_id), db_shutdown, a restart and a shutdown without the server
 * release every entry; DROP PREPARE, re-PREPARE of the same name and a stale kept tree
 * release its own -- except while the tree is checked out (below): then the next lookup
 * finds the text changed and releases it.
 *
 * A tree being executed is off the list (db_prepared_tree_take): SQL nested in that execution
 * -- a stored procedure or a method running DEALLOCATE PREPARE or PREPARE on the same name --
 * would otherwise free the tree under the execution. The list has the scope of the server
 * session id it is matched by (db_Session_id, CUB_THREAD_LOCAL): one per process, or one per
 * sub-client thread of a multi-connection client, so it takes no lock and a sub-client sees
 * only its own entries.
 */
static CUB_THREAD_LOCAL DB_SESSION *db_Kept_trees = NULL;

/*
 * db_prepared_tree_unlink() - detach the subsession kept under a prepared name from the
 *   kept list
 * return     : the detached subsession or NULL
 * name (in)  : prepared statement name
 */
static DB_SESSION *
db_prepared_tree_unlink (const char *name)
{
  DB_SESSION **prev = &db_Kept_trees;

  for (DB_SESSION * s = db_Kept_trees; s != NULL; s = s->next)
    {
      if (s->kept_stmt_name != NULL && strcmp (s->kept_stmt_name, name) == 0)
	{
	  *prev = s->next;
	  s->next = NULL;
	  return s;
	}
      prev = &s->next;
    }
  return NULL;
}

/*
 * db_prepared_tree_close() - release a detached kept subsession
 * kept (in) : subsession already unlinked from the kept list (may be NULL)
 */
static void
db_prepared_tree_close (DB_SESSION * kept)
{
  if (kept != NULL)
    {
      free_and_init (kept->kept_stmt_name);
      db_close_session_local (kept);
    }
}

/*
 * db_prepared_tree_take() - check out the kept subsession of a prepared statement
 * return     : the kept session, now off the list, or NULL
 * name (in)  : prepared statement name
 * text (in)  : the statement text the server holds for the name
 *
 * Note: the caller owns the returned session until it hands it back with
 *       db_prepared_tree_put_back () or releases it with db_prepared_tree_close ().
 *       CBRD-27583: a tree kept in another server session or for another text is closed: the name was prepared again
 */
static DB_SESSION *
db_prepared_tree_take (const char *name, const char *text)
{
  DB_SESSION *s = db_prepared_tree_unlink (name);

  if (s != NULL && (s->kept_session_id != db_get_session_id () || s->parser->original_buffer == NULL
		    || strcmp (s->parser->original_buffer, text) != 0))
    {
      db_prepared_tree_close (s);
      return NULL;
    }
  return s;
}

/*
 * db_prepared_tree_put_back() - return a checked-out kept subsession to the list
 * kept (in) : subsession obtained from db_prepared_tree_take ()
 *
 * Note: if SQL nested in the execution kept the name anew (its own EXECUTE compiled and
 *       registered a tree), the newer tree wins: a name has at most one entry. A tree whose
 *       name the nested SQL deallocated or prepared again comes back too, since the nested
 *       DEALLOCATE / PREPARE found nothing to remove: an EXECUTE of a deallocated name fails
 *       on the server before any lookup and a later PREPARE removes the entry, and an
 *       EXECUTE of a new text makes db_prepared_tree_take () find the text changed and
 *       close it (prepared again with the same text, the tree is the one that text compiles
 *       to and stays).
 */
static void
db_prepared_tree_put_back (DB_SESSION * kept)
{
  for (DB_SESSION * s = db_Kept_trees; s != NULL; s = s->next)
    {
      if (strcmp (s->kept_stmt_name, kept->kept_stmt_name) == 0)
	{
	  db_prepared_tree_close (kept);
	  return;
	}
    }
  kept->next = db_Kept_trees;
  db_Kept_trees = kept;
}

/*
 * db_prepared_tree_remove() - drop the kept subsession of a prepared statement
 * name (in)  : prepared statement name
 */
static void
db_prepared_tree_remove (const char *name)
{
  db_prepared_tree_close (db_prepared_tree_unlink (name));
}

/*
 * db_prepared_tree_register() - keep the compiled subsession of a prepared statement,
 *   replacing any previous tree kept under the same name. On failure the caller keeps
 *   the subsession where it is (the owner's transient chain), so it is still released
 *   with the owner.
 * return          : true when the subsession was moved to the kept list
 * owner (in)      : session whose transient chain holds the subsession
 * name (in)       : prepared statement name
 * subsession (in) : compiled subsession holding the post-transform tree
 */
static bool
db_prepared_tree_register (DB_SESSION * owner, const char *name, DB_SESSION * subsession)
{
  DB_SESSION **sp;
  char *kept_name;

  assert (owner != NULL && subsession != NULL);

  kept_name = strdup (name);
  if (kept_name == NULL)
    {
      return false;
    }

  /* move it off the transient chain: both lists link through `next`, and the owner's close
   * walks its chain, so the subsession must be on exactly one */
  for (sp = &owner->next; *sp != NULL; sp = &((*sp)->next))
    {
      if (*sp == subsession)
	{
	  *sp = subsession->next;
	  break;
	}
    }
  subsession->next = NULL;

  /* CBRD-27583: a tree kept under this name for another bind type signature, and the ones it keeps, stay beside it
   * (the least recently used beyond DB_MAX_SIGNATURE_PLANS closed); else a tree kept from an earlier execution is
   * now superseded */
  DB_SESSION *other = db_prepared_tree_unlink (name);
  if (other != NULL && other->parser->host_var_compiled_domains != NULL
      && subsession->parser->host_var_compiled_domains != NULL
      && !pt_host_vars_match_signature (other->parser, subsession->parser->host_var_count,
					subsession->parser->host_variables))
    {
      free_and_init (other->kept_stmt_name);
      other->next = other->signature_plans;
      other->signature_plans = NULL;
      subsession->signature_plans = other;
      int kept = 1;
      DB_SESSION **link = &other->next;
      for (; *link != NULL && kept < DB_MAX_SIGNATURE_PLANS; kept++)
	{
	  link = &(*link)->next;
	}
      while (*link != NULL)
	{
	  DB_SESSION *plan = *link;
	  *link = plan->next;
	  plan->next = NULL;
	  db_close_session_local (plan);
	}
    }
  else
    {
      db_prepared_tree_close (other);
    }

  subsession->kept_stmt_name = kept_name;
  subsession->kept_session_id = db_get_session_id ();
  subsession->next = db_Kept_trees;
  db_Kept_trees = subsession;
  return true;
}

/*
 * db_prepared_tree_free_all() - release every kept tree: the server session changed or the client shuts down
 */
void
db_prepared_tree_free_all (void)
{
  DB_SESSION *kept = db_Kept_trees;

  db_Kept_trees = NULL;
  while (kept != NULL)
    {
      DB_SESSION *next = kept->next;

      kept->next = NULL;
      db_prepared_tree_close (kept);
      kept = next;
    }
}

/*
 * get_dimemsion_of() - returns the number of elements of a null-terminated
 *   pointer array
 * returns  : number of elements of array
 * array (in): a null-terminated array of pointers
 */
static int
get_dimension_of (PT_NODE ** array)
{
  int rank = 0;

  if (!array)
    {
      return rank;
    }

  while (*array++)
    {
      rank++;
    }

  return rank;
}

/*
 * db_statement_count() - This function returns the number of statements
 *    in a session.
 * return : number of statements in the session
 * session(in): compiled session
 */
int
db_statement_count (DB_SESSION * session)
{
  int retval;

  if (session == NULL)
    {
      return 0;
    }

  retval = get_dimension_of (session->statements);

  return (retval);
}

/*
 * db_open_local() - Starts a new SQL empty compile session
 * returns : new DB_SESSION
 */
static DB_SESSION *
db_open_local (void)
{
  DB_SESSION *session = NULL;

  session = (DB_SESSION *) malloc (sizeof (DB_SESSION));
  if (session == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_SESSION));
      return NULL;
    }

  session->parser = parser_create_parser ();
  if (session->parser == NULL)
    {
      free_and_init (session);
      return NULL;
    }

  assert (session->parser->query_id == NULL_QUERY_ID);

  session->stage = NULL;
  session->dimension = 0;
  session->stmt_ndx = 0;
  session->type_list = NULL;
  session->line_offset = 0;
  session->include_oid = DB_NO_OIDS;
  session->statements = NULL;
  session->is_subsession_for_prepared = false;
  session->next = NULL;
  session->kept_stmt_name = NULL;
  session->kept_session_id = DB_EMPTY_SESSION;
  session->signature_plans = NULL;
  session->bind_domains_from = NULL;
  session->stmt_cache_record = NULL;
  session->stmt_cache_taken = false;
  session->column_check = DB_COLUMNS_NOT_CHECKED;
  session->compile_env_version = compile_env_version;
  session->compiled_before_execution = false;
  session->text_values = NULL;
  session->text_value_count = 0;

  return session;
}

/*
 * initialize_session() -
 * returns  : DB_SESSION *, NULL if fails
 * session(in/out):
 */
static DB_SESSION *
initialize_session (DB_SESSION * session)
{
  assert (session != NULL && session->statements != NULL);

  session->dimension = get_dimension_of (session->statements);

  return session;
}

/*
 * db_open_buffer_local() - Please refer to the db_open_buffer() function
 * returns  : new DB_SESSION
 * buffer(in): contains query text to be compiled
 */
DB_SESSION *
db_open_buffer_local (const char *buffer)
{
  DB_SESSION *session;

  CHECK_1ARG_NULL (buffer);

  session = db_open_local ();

  if (session)
    {
      if (g_open_buffer_control_flags & PARSER_FOR_PLCSQL_STATIC_SQL)
	{
	  session->parser->flag.is_parsing_static_sql = 1;
	}
      if (g_open_buffer_control_flags & PARSER_FOR_IN_ONLY_BIND)
	{
	  session->parser->flag.is_in_only_bind = 1;
	}

      session->statements = parser_parse_string_with_escapes (session->parser, buffer, false);
      if (session->statements)
	{
	  return initialize_session (session);
	}
    }

  return session;
}

/*
 * db_open_buffer_copy_local () - CBRD-27583: db_open_buffer_local of a copy of the text its parser owns: the session's
 *   statements point into their text, and a kept or signature compilation outlives the buffer it is opened from
 * return: the session (its statements NULL when the text did not parse), NULL when it cannot be opened (er_errid ())
 */
static DB_SESSION *
db_open_buffer_copy_local (const char *text, size_t len)
{
  DB_SESSION *session = db_open_local ();
  char *copy;

  if (session == NULL)
    {
      return NULL;
    }
  copy = (char *) parser_alloc (session->parser, len + 1);
  if (copy == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, len + 1);
      db_close_session_local (session);
      return NULL;
    }
  memcpy (copy, text, len);
  copy[len] = '\0';
  if (g_open_buffer_control_flags & PARSER_FOR_PLCSQL_STATIC_SQL)
    {
      session->parser->flag.is_parsing_static_sql = 1;
    }
  if (g_open_buffer_control_flags & PARSER_FOR_IN_ONLY_BIND)
    {
      session->parser->flag.is_in_only_bind = 1;
    }
  session->statements = parser_parse_string_with_escapes (session->parser, copy, false);
  return session->statements != NULL ? initialize_session (session) : session;
}

/*
 * db_open_buffer() - Starts a new SQL compile session on a nul terminated
 *    string
 * return:new DB_SESSION
 * buffer(in) : contains query text to be compiled
 */
DB_SESSION *
db_open_buffer (const char *buffer)
{
  DB_SESSION *session;

  CHECK_1ARG_NULL (buffer);
  CHECK_CONNECT_NULL ();

  session = db_open_buffer_local (buffer);

  return session;
}

/*
 * db_open_buffer_copy() - db_open_buffer() of a copy of the text its parser owns, for a compilation that outlives
 *    the buffer (one the statement cache keeps)
 * return:new DB_SESSION
 * buffer(in) : contains query text to be compiled
 */
DB_SESSION *
db_open_buffer_copy (const char *buffer)
{
  CHECK_1ARG_NULL (buffer);
  CHECK_CONNECT_NULL ();

  return db_open_buffer_copy_local (buffer, strlen (buffer));
}

/*
 * db_may_change_compile_environment () - whether a statement may change how later ones compile when it runs (SET,
 *   PREPARE, DDL, ...). A statement that a stored function runs is judged here on its own, not with its caller.
 */
static bool
db_may_change_compile_environment (int stmt_type)
{
  switch (stmt_type)
    {
    case CUBRID_STMT_SELECT:
    case CUBRID_STMT_SELECT_UPDATE:
    case CUBRID_STMT_INSERT:
    case CUBRID_STMT_UPDATE:
    case CUBRID_STMT_DELETE:
    case CUBRID_STMT_MERGE:
    case CUBRID_STMT_CALL:
    case CUBRID_STMT_COMMIT_WORK:
    case CUBRID_STMT_ROLLBACK_WORK:
    case CUBRID_STMT_SAVEPOINT:
      /* read a setting, or assign a session variable or :x, which no kept compilation takes in */
    case CUBRID_STMT_GET_ISO_LVL:
    case CUBRID_STMT_GET_TIMEOUT:
    case CUBRID_STMT_GET_OPT_LVL:
    case CUBRID_STMT_GET_TRIGGER:
    case CUBRID_STMT_GET_STATS:
    case CUBRID_STMT_EVALUATE:
    case CUBRID_STMT_DO:
    case CUBRID_STMT_SET_SESSION_VARIABLES:
    case CUBRID_STMT_DROP_SESSION_VARIABLES:
      return false;
    default:
      return true;
    }
}

/*
 * db_compile_environment_version () - changes when this thread runs a statement that may change how later ones compile
 *   (db_may_change_compile_environment ()): a compilation kept from before (the statement cache) is no longer valid
 */
unsigned int
db_compile_environment_version (void)
{
  return compile_env_version;
}

/* the values bound to the user's host variables and the copies of them that derived positions hold, as before the
 * first bind; the auto-parameterized constants are the statement's own */
static void
db_clear_parser_bind_values (PARSER_CONTEXT * parser)
{
  if (parser->host_variables == NULL)
    {
      return;
    }
  for (int i = 0; i < parser->host_var_count + parser->auto_param_count; i++)
    {
      if (i < parser->host_var_count || pt_is_derived_host_var (parser, i))
	{
	  pr_clear_value (&parser->host_variables[i]);
	}
    }
  parser->flag.set_host_var = 0;
}

/*
 * db_clear_bind_values () - free the values of the last execution of a compilation and of its other bind type
 *   signatures, which a compilation kept for later (the statement cache) would hold, however large, until it is
 *   used again; the next execution binds its own (db_push_values ())
 */
void
db_clear_bind_values (DB_SESSION * session)
{
  db_clear_parser_bind_values (session->parser);
  for (DB_SESSION * plan = session->signature_plans; plan != NULL; plan = plan->next)
    {
      db_clear_parser_bind_values (plan->parser);
    }
}


/*
 * db_open_file() - Starts a new SQL compile session on a query file
 * returns  : new DB_SESSION
 * file(in): contains query text to be compiled
 */
DB_SESSION *
db_open_file (FILE * file)
{
  DB_SESSION *session;

  CHECK_CONNECT_NULL ();

  session = db_open_local ();
  if (session)
    {
      session->statements = parser_parse_file (session->parser, file);
      if (session->statements)
	{
	  return initialize_session (session);
	}
    }

  return session;
}

void
db_init_lexer_lineno ()
{
  csql_yyset_lineno (1);
}

/*
 * db_make_session_for_one_statement_execution() -
 * return:
 * file(in) :
 */
DB_SESSION *
db_make_session_for_one_statement_execution (FILE * file)
{
  DB_SESSION *session;

  CHECK_CONNECT_NULL ();

  session = db_open_local ();
  if (session)
    {
      pt_init_one_statement_parser (session->parser, file);
      parse_one_statement (0);
    }

  return session;
}

/*
 * db_parse_one_statement() -
 * return:
 * session(in) :
 */
int
db_parse_one_statement (DB_SESSION * session)
{
  if (session->dimension > 0)
    {
      /* check if this statement is skipped */
      if (session->type_list)
	{
	  db_free_query_format (session->type_list[0]);
	  session->type_list[0] = NULL;
	}
      if (session->statements[0])
	{
	  parser_free_tree (session->parser, session->statements[0]);
	  session->statements[0] = NULL;
	}

      session->dimension = 0;
      session->stmt_ndx = 0;

      session->parser->stack_top = 0;
      if (session->stage)
	{
	  session->stage[0] = StatementInitialStage;
	}
    }

  if (parse_one_statement (1) == 0 && !pt_has_error (session->parser) && session->parser->stack_top > 0
      && session->parser->node_stack != NULL)
    {
      session->parser->statements = (PT_NODE **) parser_alloc (session->parser, 2 * sizeof (PT_NODE *));
      if (session->parser->statements == NULL)
	{
	  return -1;
	}

      session->parser->statements[0] = session->parser->node_stack[0];
      session->parser->statements[1] = NULL;

      session->statements = session->parser->statements;
      session->dimension = get_dimension_of (session->statements);

      return session->dimension;
    }
  else
    {
      session->parser->statements = NULL;
      return -1;
    }
}

/*
 * db_get_parser_line_col() -
 * return:
 * session(in) :
 * line(out) :
 * col(out) :
 */
int
db_get_parser_line_col (DB_SESSION * session, int *line, int *col)
{
  if (line)
    {
      *line = session->parser->line;
    }
  if (col)
    {
      *col = session->parser->column;
    }
  return 0;
}

/*
 * db_open_file_name() - This functions allocates and initializes a session and
 *    parses the named file. Similar to db_open_file() except that it takes a
 *    name rather than a file handle.
 * return : new session
 * name(in): file name
 */
DB_SESSION *
db_open_file_name (const char *name)
{
  FILE *fp;
  DB_SESSION *session;

  CHECK_CONNECT_NULL ();

  session = db_open_local ();
  if (session)
    {
      fp = fopen (name, "r");
      if (fp != NULL)
	{
	  session->statements = parser_parse_file (session->parser, fp);
	  fclose (fp);
	}
      if (session->statements)
	{
	  return initialize_session (session);
	}
    }

  return session;
}

static void
db_calculate_current_time (struct timeb *tb)
{
  assert (tb != nullptr);

  // use chrono functions to populate timeb
  time_t sec;
  int millisec;
  util_get_second_and_ms_since_epoch (&sec, &millisec);
  tb->time = sec;
  tb->millitm = (unsigned short) millisec;
}

/*
 * db_calculate_current_server_time () -
 * return:
 * parser(in) :
 * server_info(in) :
 */
static void
db_calculate_current_server_time (PARSER_CONTEXT * parser)
{

  struct tm *c_time_struct;
  DB_DATETIME datetime;

  struct timeb curr_server_timeb;
  struct timeb curr_client_timeb;
  int diff_mtime;
  int diff_time;

  if (base_server_timeb.time == 0)
    {
      return;
    }

  db_calculate_current_time (&curr_client_timeb);
  diff_time = (int) (curr_client_timeb.time - base_client_timeb.time);
  diff_mtime = curr_client_timeb.millitm - base_client_timeb.millitm;

  if (diff_time > MAX_SERVER_TIME_CACHE)
    {
      base_server_timeb.time = 0;
    }
  else
    {
      curr_server_timeb.time = base_server_timeb.time;
      curr_server_timeb.millitm = base_server_timeb.millitm;

      /* timeb.millitm is unsigned short, so should prevent underflow */
      if (diff_mtime < 0)
	{
	  curr_server_timeb.time--;
	  curr_server_timeb.millitm += 1000;
	}

      curr_server_timeb.time += diff_time;
      curr_server_timeb.millitm += diff_mtime;

      if (curr_server_timeb.millitm >= 1000)
	{
	  curr_server_timeb.time++;
	  curr_server_timeb.millitm -= 1000;
	}

      c_time_struct = localtime (&curr_server_timeb.time);
      if (c_time_struct == NULL)
	{
	  base_server_timeb.time = 0;
	}
      else
	{
	  db_datetime_encode (&datetime, c_time_struct->tm_mon + 1, c_time_struct->tm_mday,
			      c_time_struct->tm_year + 1900, c_time_struct->tm_hour, c_time_struct->tm_min,
			      c_time_struct->tm_sec, curr_server_timeb.millitm);

	  db_make_datetime (&parser->sys_datetime, &datetime);
	  db_make_timestamp (&parser->sys_epochtime,
			     (DB_TIMESTAMP) (base_server_epoch + (curr_server_timeb.time - base_server_timeb.time)));
	}
    }
}

/*
 * db_set_base_server_time() -
 * return:
 * datetime_val(in) : the server's local time
 * epoch_val(in) : the server's epoch at the same moment
 */
static void
db_set_base_server_time (DB_VALUE * datetime_val, DB_VALUE * epoch_val)
{
  struct tm c_time_struct;
  DB_TIME time_val;
  DB_DATETIME *dt = db_get_datetime (datetime_val);
  DB_TIMESTAMP *epoch = db_get_timestamp (epoch_val);

  time_val = dt->time / 1000;	/* milliseconds to seconds */
  db_tm_encode (&c_time_struct, &dt->date, &time_val);

  base_server_timeb.millitm = dt->time % 1000;	/* set milliseconds */

  base_server_timeb.time = mktime (&c_time_struct);
  base_server_epoch = (time_t) (*epoch);
  db_calculate_current_time (&base_client_timeb);
}

/*
 * db_ensure_server_info() - fills the parser fields selected by server_info_bits, batching whatever must be fetched
 *			     into a single qp_get_server_info () request. For SI_SYS_DATETIME, the current server
 *			     time is computed from the cached base time when possible and the cache is re-anchored
 *			     whenever the time comes from the server, so that later cache-derived times cannot go
 *			     backwards. Any previous sys_datetime value is overwritten, so stale values left by an
 *			     earlier statement cannot leak into this one.
 * return: Error code
 * parser(in/out) :
 * server_info_bits(in) : bitset of SI_SYS_DATETIME, SI_LOCAL_TRANSACTION_ID
 */
int
db_ensure_server_info (PARSER_CONTEXT * parser, int server_info_bits)
{
  int err = NO_ERROR;

  if (server_info_bits & SI_SYS_DATETIME)
    {
      db_make_null (&parser->sys_datetime);
      db_make_null (&parser->sys_epochtime);

      db_calculate_current_server_time (parser);
      if (!DB_IS_NULL (&parser->sys_datetime) && !DB_IS_NULL (&parser->sys_epochtime))
	{
	  /* satisfied from the cached base time; no need to ask the server */
	  server_info_bits &= ~SI_SYS_DATETIME;
	}
    }

  if (server_info_bits)
    {
      err = qp_get_server_info (parser, server_info_bits);
      if (err == NO_ERROR && (server_info_bits & SI_SYS_DATETIME))
	{
	  db_set_base_server_time (&parser->sys_datetime, &parser->sys_epochtime);
	}
    }

  return err;
}

/*
 * db_get_statement_datetime() - the server time that a statement stamps on the catalog objects it creates or changes.
 *				 Every call made while one statement runs returns the same value.
 * return: Error code
 * result_datetime(out) :
 */
int
db_get_statement_datetime (DB_VALUE * result_datetime)
{
  PARSER_CONTEXT *parser;
  int err;

  if (!DATETIME_IS_NULL (&db_Statement_datetime))
    {
      return db_make_datetime (result_datetime, &db_Statement_datetime);
    }

  parser = parser_create_parser ();
  if (parser == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  err = db_ensure_server_info (parser, SI_SYS_DATETIME);
  if (err == NO_ERROR)
    {
      db_make_datetime (result_datetime, db_get_datetime (&parser->sys_datetime));
      if (db_Statement_depth > 0)
	{
	  db_Statement_datetime = *db_get_datetime (result_datetime);
	}
    }

  parser_free_parser (parser);

  return err;
}

/* CBRD-27583: a statement do_prepare_statement makes a plan for */
static bool
db_is_plan_statement (const PT_NODE * statement)
{
  switch (statement->node_type)
    {
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:
    case PT_INSERT:
    case PT_UPDATE:
    case PT_DELETE:
    case PT_MERGE:
      return true;
    default:
      return false;
    }
}

/*
 * db_begin_signature_compile () - CBRD-27583: the values (or their types) of an execution are bound for the
 *   compilation of their bind type signature: the positions get their compiled domains from it
 *   (pt_typed_bind_comparison, db_set_host_var_compiled_domains), their STR_TO_DATE format classes from the values and
 *   their bind domains (the types the bind converts the values into) from type checking. A compilation without values
 *   has none.
 */
static int
db_begin_signature_compile (PARSER_CONTEXT * parser, int count, const DB_VALUE * values)
{
  if (parser->host_var_count <= 0)
    {
      return NO_ERROR;
    }
  if (parser->host_var_compiled_domains == NULL)
    {
      parser->host_var_compiled_domains = (TP_DOMAIN **) calloc (parser->host_var_count, sizeof (TP_DOMAIN *));
      if (parser->host_var_compiled_domains == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  parser->host_var_count * sizeof (TP_DOMAIN *));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  int err = pt_set_host_var_format_classes (parser, count, values);
  if (err == NO_ERROR && parser->host_var_bind_domains == NULL)
    {
      parser->host_var_bind_domains = (TP_DOMAIN **) calloc (parser->host_var_count, sizeof (TP_DOMAIN *));
      if (parser->host_var_bind_domains == NULL)
	{
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, parser->host_var_count * sizeof (TP_DOMAIN *));
	}
    }
  return err;
}

/*
 * db_set_host_var_compiled_domains () - CBRD-27583: after the compilation of a bind type signature, a value-typed
 *   position the translation did not assign (pt_assign_host_var_positions; a statement without one) records the domain
 *   of the value it was compiled with (a NULL value: the NULL domain). The plan is the plan of these types:
 *   pt_set_host_variables flags a value of another type and the statement is recompiled for it.
 */
static void
db_set_host_var_compiled_domains (PARSER_CONTEXT * parser)
{
  if (parser->host_var_compiled_domains == NULL || parser->host_variables == NULL)
    {
      return;
    }
  for (int i = 0; i < parser->host_var_count; i++)
    {
      TP_DOMAIN *expected = parser->host_var_expected_domains[i];
      if (pt_host_var_is_context_typed (expected) && !pt_host_var_is_leave_typed (expected)
	  && !pt_host_var_is_char_typed (parser, i))
	{
	  continue;
	}
      if (parser->host_var_compiled_domains[i] == NULL)
	{
	  parser->host_var_compiled_domains[i] = pt_host_var_is_char_typed (parser, i)
	    && !pt_host_var_is_leave_typed (expected)
	    ? pt_host_var_sent_domain (parser, i, expected) : pt_host_var_value_domain (parser, i);
	}
    }
}

/*
 * db_keep_text_values () - CBRD-27763: keep a copy of the values bound to a text of several statements
 * return : NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY (set)
 * session(in/out) : the session of the text
 * count(in) : the values
 * values(in) : the values bound
 */
static int
db_keep_text_values (DB_SESSION * session, int count, const DB_VALUE * values)
{
  db_forget_text_values (session);
  if (count <= 0 || values == NULL)
    {
      return NO_ERROR;
    }
  session->text_values = (DB_VALUE *) malloc (count * sizeof (DB_VALUE));
  if (session->text_values == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (count * sizeof (DB_VALUE)));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < count; i++)
    {
      const int error = pr_clone_value (&values[i], &session->text_values[i]);
      session->text_value_count = i + 1;
      if (error != NO_ERROR)
	{
	  db_forget_text_values (session);
	  return error;
	}
    }
  return NO_ERROR;
}

/*
 * db_forget_text_values () - CBRD-27763: free the copy db_keep_text_values () made
 * session(in/out) : the session of the text
 */
static void
db_forget_text_values (DB_SESSION * session)
{
  if (session->text_values != NULL)
    {
      for (int i = 0; i < session->text_value_count; i++)
	{
	  pr_clear_value (&session->text_values[i]);
	}
      free_and_init (session->text_values);
    }
  session->text_value_count = 0;
}

/*
 * db_forget_host_var_positions () - CBRD-27763: before the next statement of a text of several statements compiles, drop
 *   what the statement before it made of the host variables: the auto-parameterized literals, the derived positions,
 *   the domains and the classes of the positions, and the values its classes changed (an operand of IS NULL only
 *   becomes NULL or 1, pt_classify_host_var_positions ()). That statement has run already (the CAS compiles each one
 *   just before it executes it), and the first translation of a statement makes its positions and classes only when
 *   there are none (pt_assign_host_var_positions ()). Each statement starts from the values the driver bound.
 */
static void
db_forget_host_var_positions (DB_SESSION * session)
{
  PARSER_CONTEXT *parser = session->parser;

  for (int i = parser->host_var_count; i < parser->host_var_count + parser->auto_param_count; i++)
    {
      db_value_clear (&parser->host_variables[i]);
    }
  parser->auto_param_count = 0;
  parser->host_var_derived_count = 0;
  free_and_init (parser->host_var_derived_from);
  if (parser->host_var_derived_pads != NULL)
    {
      free_and_init (parser->host_var_derived_pads);
    }
  for (int i = 0; i < parser->host_var_count; i++)
    {
      parser->host_var_expected_domains[i] = tp_domain_resolve_default (DB_TYPE_UNKNOWN);
      if (parser->host_var_compiled_domains != NULL)
	{
	  parser->host_var_compiled_domains[i] = NULL;
	}
      if (parser->host_var_bind_domains != NULL)
	{
	  parser->host_var_bind_domains[i] = NULL;
	}
      if (i < session->text_value_count)
	{
	  pr_clear_value (&parser->host_variables[i]);
	  if (pr_clone_value (&session->text_values[i], &parser->host_variables[i]) != NO_ERROR)
	    {
	      PT_ERRORc (parser, NULL, er_msg ());
	    }
	}
    }
  if (parser->host_var_format_classes != NULL)
    {
      free_and_init (parser->host_var_format_classes);
    }
  if (parser->host_var_elt_indexes != NULL)
    {
      free_and_init (parser->host_var_elt_indexes);
    }
}

/*
 * db_has_untyped_host_var () - CBRD-27583: whether a value-typed position has no compiled domain yet, or a STR_TO_DATE
 *   format position no format class: the statement was compiled without values and has no plan until an execution
 *   compiles the plan of its signature
 */
static bool
db_has_untyped_host_var (const PARSER_CONTEXT * parser)
{
  for (int i = 0; i < parser->host_var_count; i++)
    {
      if ((!pt_host_var_is_context_typed (parser->host_var_expected_domains[i])
	   || pt_host_var_is_leave_typed (parser->host_var_expected_domains[i])
	   || pt_host_var_is_char_typed (parser, i))
	  && (parser->host_var_compiled_domains == NULL || parser->host_var_compiled_domains[i] == NULL))
	{
	  return true;
	}
      const int format_class = parser->host_var_format_classes != NULL ? parser->host_var_format_classes[i] : 0;
      if ((format_class & PT_HOST_VAR_FORMAT_POSITION)
	  && PT_HOST_VAR_FORMAT_CLASS (format_class) == PT_HOST_VAR_FORMAT_UNKNOWN)
	{
	  /* a STR_TO_DATE format position compiled without its format: the result type is not known */
	  return true;
	}
      if ((format_class & PT_HOST_VAR_ELT_POSITION)
	  && (parser->host_var_elt_indexes == NULL || parser->host_var_elt_indexes[i] == PT_HOST_VAR_ELT_UNKNOWN))
	{
	  /* an ELT index position compiled without its value: which argument types the result is not known */
	  return true;
	}
    }
  return false;
}

/*
 * db_compile_statement_local() -
 * return:
 * session(in) :
 */
int
db_compile_statement_local (DB_SESSION * session)
{
  unsigned int abort_count = tran_get_client_abort_count ();
  int statement_id;
  int error;

  statement_id = db_compile_statement_local_internal (session);

  /* a compile step that takes a failure as optional (the optimizer reading a histogram) may have hidden that the
   * transaction was aborted during the compile, by going on or by failing with another error (the optimizer
   * asserts on the class it could not read) (CBRD-28653) */
  error = tran_check_client_abort_since (abort_count);
  if (error != NO_ERROR)
    {
      return error;
    }

  return statement_id;
}

/*
 * db_compile_statement_local_internal() -
 * return:
 * session(in) :
 */
static int
db_compile_statement_local_internal (DB_SESSION * session)
{
  PARSER_CONTEXT *parser;
  int stmt_ndx;
  PT_NODE *statement = NULL;
  PT_NODE *statement_result = NULL;
  DB_QUERY_TYPE *qtype, *q;
  CUBRID_STMT_TYPE cmd_type;
  int err;
  bool is_ddl;
  static long seed = 0;

  /* obvious error checking - invalid parameter */
  if (!session || !session->parser)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_INVALID_SESSION, 0);
      return er_errid ();
    }
  /* no statement was given in the session */
  if (session->dimension == 0 || !session->statements)
    {
      /* if the parser already has something wrong - syntax error */
      if (pt_has_error (session->parser))
	{
	  pt_report_to_ersys (session->parser, PT_SYNTAX);
	  return er_errid ();
	}

      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_EMPTY_STATEMENT, 0);
      return er_errid ();
    }
  /* check the end of statements */
  if (session->stmt_ndx == session->dimension)
    {
      /* return 0 if all statement were compiled */
      return 0;
    }

  /* allocate memory for session->type_list and session->stage if not allocated */
  if (session->type_list == NULL)
    {
      size_t size = session->dimension * sizeof (DB_QUERY_TYPE *) + session->dimension * sizeof (char);
      void *p = malloc (size);
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      (void) memset (p, 0, size);
      session->type_list = (DB_QUERY_TYPE **) p;
      session->stage = (char *) p + session->dimension * sizeof (DB_QUERY_TYPE *);
    }

  /*
   * Compilation Stage
   */

  /* the statements in this session have been parsed without error and it is time to compile the next statement */
  parser = session->parser;
  stmt_ndx = session->stmt_ndx++;
  statement = session->statements[stmt_ndx];
  statement->flag.use_plan_cache = 0;
  parser->flag.needs_bound_hostvar = 0;
  parser->flag.regu_has_sp_call = 0;
  parser->flag.expanded_vclass = 0;
  statement->flag.use_query_cache = 0;

  statement->flag.is_system_generated_stmt = parser->flag.is_system_generated_stmt;

  /* pt_compile () or mq_translate () may return a new node, which does not know where the statement starts */
  int stmt_start_line = statement->stmt_start_line;
  /* nor its text, which a driver session compiles again for the types of its bind values */
  char *sql_user_text = statement->sql_user_text;
  int sql_user_text_len = statement->sql_user_text_len;

  /* check if the statement is already processed */
  if (session->stage[stmt_ndx] >= StatementPreparedStage)
    {
      return stmt_ndx + 1;
    }

  /* forget about any previous parsing errors, if any */
  pt_reset_error (parser);

  if (session->dimension > 1
      && (parser->host_var_derived_from != NULL || (stmt_ndx > 0 && session->text_values != NULL)))
    {
      db_forget_host_var_positions (session);
    }

  /* CBRD-27583: the session's host variables are this statement's only when it has markers of its own: an EXECUTE
   * leaves the prepared statement's values in the session's parser */
  int n_markers = 0;
  if (parser->host_var_count > 0)
    {
      (void) parser_walk_tree (parser, statement, pt_count_input_markers, &n_markers, NULL, NULL);
    }

  if (parser->flag.set_host_var == 1 && n_markers > 0)
    {
      /* CBRD-27583: values pushed before the compilation: the plan is the plan of their types */
      err = db_begin_signature_compile (parser, parser->host_var_count, parser->host_variables);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  pt_prelock_cached_classes (parser, statement);
  if (pt_has_error (parser))
    {
      pt_report_to_ersys_with_statement (parser, PT_SYNTAX, statement);
      return er_errid ();
    }

  /*
     pt_rewrite_for_dblink:
     the dblink with remote-table-name@server-name should be converted as
     1) pure remote-DML query like UPDATE remote-table-name SET ...
     2) SELECT ... FROM DBLink (server-name, 'SELECT ... ')
   */
  pt_rewrite_for_dblink (parser, statement);
  if (pt_has_error (parser))
    {
      pt_report_to_ersys_with_statement (parser, PT_SEMANTIC, statement);
      return er_errid ();
    }

  /* store user-specified-name in info.name.original. */
  parser_walk_tree (parser, statement, NULL, NULL, pt_set_user_specified_name, NULL);

  /* get type list describing the output columns titles of the given query */
  cmd_type = pt_node_to_cmd_type (statement);
  qtype = NULL;
  if (cmd_type == CUBRID_STMT_SELECT)
    {
      qtype = pt_get_titles (parser, statement);
      /* to prevent a memory leak, register the query type list to session */
      session->type_list[stmt_ndx] = qtype;
    }
  else if (cmd_type == CUBRID_STMT_EXECUTE_PREPARE)
    {
      /* we don't actually have the statement which will be executed and we need to get some information about it from
       * the server */
      DB_PREPARE_SUBQUERY_INFO *subquery_info;
      int i, num_query;
      int err = do_get_prepared_statement_info (session, stmt_ndx, &num_query, &subquery_info);

      QUERY_ID query_id;
      QFILE_LIST_ID *list_id;

      if (err != NO_ERROR)
	{
	  return err;
	}

      /* execute subqueries first */
      if (subquery_info)
	{
	  int q;
	  bool held = qmgr_closed_queries_held ();

	  err = do_execute_prepared_subquery (parser, statement, num_query, subquery_info);
	  /* the EXECUTE that reads them takes them along */
	  qmgr_hold_closed_queries (held);

	  /* clear subquery's prepare info. */
	  for (q = 0; q < num_query; q++)
	    {
	      if (subquery_info[q].host_var_index)
		{
		  free (subquery_info[q].host_var_index);
		}
	    }

	  free (subquery_info);

	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	}
    }

  /* prefetch and lock classes to avoid deadlock */
  (void) pt_class_pre_fetch (parser, statement);
  if (pt_has_error (parser))
    {
      pt_report_to_ersys_with_statement (parser, PT_SYNTAX, statement);
      return er_errid ();
    }

  if (seed == 0)
    {
      srand48 (seed = (long) time (NULL));
    }

  /* CBRD-27583: the second compilation of a signature types its positions with the bind domains the first one's plan
   * differs from */
  if (session->bind_domains_from != NULL && n_markers > 0)
    {
      pt_take_host_var_bind_domains (parser, session->bind_domains_from);
    }

  /* CBRD-27583: name resolution marks the positions where a NULL cannot change the answer (any NULL value there
   * shares one plan), before type checking types the binds */
  parser->host_var_classified = n_markers > 0 ? statement : NULL;

  /* CBRD-28385: a set operation of the statement whose operands are all empty from constant conditions would fold into
   * a value, which leaves no query to execute: csql reported Execute OK and a driver's executeQuery () refused the
   * statement. Marked like the set operations of a statement typed again with its bound values, it folds into one of
   * its empty operands, which returns no row (pt_check_union_is_foldable ()). Only the statement's own set operations
   * are marked, and those of the query an INSERT takes its rows from or a CREATE TABLE ... AS SELECT or a view takes
   * its columns from (pt_mark_statement_stay_queries ()): one in a subquery or a derived table folds into a value as
   * before (CBRD-27957). */
  pt_mark_statement_stay_queries (parser, statement);

  /* pt_compile () also runs again on DDL nodes while the DDL executes, so only the top-level compile reports */
  is_ddl = pt_is_ddl_statement (statement) != 0;
  if (is_ddl)
    {
      tdes_set_query_start_info (statement->sql_user_text);
    }

  /* do semantic check for the statement */
  statement_result = pt_compile (parser, statement);

  if (is_ddl)
    {
      tdes_reset_query_start_info ();
    }

  /* every planned statement resolves its names */
  assert (parser->host_var_classified == NULL || pt_has_error (parser) || !db_is_plan_statement (statement)
	  || parser->host_var_count <= 0 || parser->host_var_derived_from != NULL
	  || parser->flag.is_parsing_static_sql);
  parser->host_var_classified = NULL;

  if (statement_result == NULL || pt_has_error (parser))
    {
      pt_report_to_ersys_with_statement (parser, PT_SEMANTIC, statement);
      return er_errid ();
    }
  statement = statement_result;

  /* get type list describing the output columns titles of the given query */
  if (cmd_type == CUBRID_STMT_SELECT)
    {
      /* for a select-type query of the form: SELECT * FROM class c we store into type_list the nice column headers:
       * c.attr1 attr2 c.attr3 before they get fully resolved by mq_translate(). */
      if (!qtype)
	{
	  qtype = pt_get_titles (parser, statement);
	  /* to prevent a memory leak, register the query type list to session */
	  session->type_list[stmt_ndx] = qtype;
	}
      if (qtype)
	{
	  /* NOTE, this is here on purpose. If something is busting because it tries to continue corresponding this
	   * type information and the list file columns after having jacked with the list file, by for example adding a
	   * hidden OID column, fix the something else. This needs to give the results as user views the query, ie
	   * related to the original text. It may guess wrong about attribute/column updatability. Thats what they
	   * asked for. */
	  qtype = pt_fillin_type_size (parser, statement, qtype, DB_NO_OIDS, false, false);

	  /* check implicit oid included for excluding result cache */
	  for (q = qtype; q; q = q->next)
	    {
	      if (q->col_type == DB_COL_PATH)
		{
		  statement->info.query.flag.do_not_cache = 1;
		  break;
		}
	    }
	}
    }

  /*
     the remote-DML of dblink must not execute mq_translate
     because the query of remote-DML should be executed at remote server side
   */
  if (PT_IS_DBLINK_DML_QUERY (statement))
    {
      /*
         The remote DML query can not use the cached plan,
         because the atuo-variable holder can not be composed during compiling.
         Instead the remote query is generated by parser_print_tree.
       */
      statement->flag.recompile = 1;
    }
  else
    {
      /* translate views or virtual classes into base classes */
      parser->host_var_assigned_later = statement;
      statement_result = mq_translate (parser, statement);
      if (!statement_result || pt_has_error (parser))
	{
	  parser->host_var_assigned_later = NULL;
	  pt_report_to_ersys_with_statement (parser, PT_SEMANTIC, statement);
	  return er_errid ();
	}
      statement = statement_result;

      /* name resolution marked only the INSERT that fills the class, which may be nested or behind a view; outside a
       * trigger, only an INSERT or MERGE holds another INSERT */
      if (statement->node_type == PT_INSERT || statement->node_type == PT_MERGE)
	{
	  pt_mark_translated_default_clock (parser, statement);
	}

      /* prefetch and lock translated real classes to avoid deadlock */
      (void) pt_class_pre_fetch (parser, statement);
      if (parser->host_var_assigned_later != NULL && !pt_has_error (parser))
	{
	  /* CBRD-27583: a statement the prefetch does not walk */
	  (void) pt_assign_host_var_positions (parser, statement, NULL, NULL);
	  parser->flag.host_var_assign_failed = pt_has_error (parser);
	}
      parser->host_var_assigned_later = NULL;
      if (pt_has_error (parser))
	{
	  /* the positions' failure is the translation's (PT_SEMANTIC), as at its end */
	  pt_report_to_ersys_with_statement (parser, parser->flag.host_var_assign_failed ? PT_SEMANTIC : PT_SYNTAX,
					     statement);
	  parser->flag.host_var_assign_failed = 0;
	  return er_errid ();
	}

      /* validate include_oid setting in the session */
      if (session->include_oid != DB_NO_OIDS)
	{
	  if (mq_updatable (parser, statement) == PT_UPDATABLE)
	    {
	      if (session->include_oid == DB_ROW_OIDS)
		{
		  (void) pt_add_row_oid (parser, statement);
		}
	    }
	  else
	    {
	      /* disallow OID column for non-updatable query */
	      session->include_oid = DB_NO_OIDS;
	    }
	}
    }

  /* so now, the statement is compiled */
  statement->stmt_start_line = stmt_start_line;
  statement->sql_user_text = sql_user_text;
  statement->sql_user_text_len = sql_user_text_len;
  session->statements[stmt_ndx] = statement;
  session->stage[stmt_ndx] = StatementCompiledStage;

  /* CBRD-27583: the cache key token and the regu domain of a value-typed position read its compiled domain */
  if (n_markers > 0)
    {
      db_set_host_var_compiled_domains (parser);
    }

  /* CBRD-27583: the bind (do_cast_host_variables_to_expected_domain) converts a value into another type than this
   * compilation planned its position with: no plan; the caller compiles the text once more, the positions taking their
   * bind domains. Only where the statement is compiled before its values are bound and this compilation makes the
   * plan: not a compilation that consumes the values (set_host_var), an EXECUTE's that binds them first (a subsession
   * for a prepared statement: DML, a stored function, RECOMPILE), nor a statement its execution compiles with the
   * values (cannot_prepare). */
  if (n_markers > 0 && parser->flag.set_host_var == 0 && !session->is_subsession_for_prepared
      && !statement->flag.cannot_prepare && pt_host_var_bind_domains_differ (parser))
    {
      parser->flag.bind_domains_differ = 1;
      return stmt_ndx + 1;
    }

  /*
   * Preparation Stage
   */

  statement->xasl_id = NULL;	/* bullet proofing */

  /* New interface of do_prepare_statement()/do_execute_statment() is used only when the XASL cache is enabled. If it
   * is disabled, old interface of do_statement() will be used instead. do_statement() makes a XASL everytime rather
   * than using XASL cache. Also, it can be executed in the server without touching the XASL cache by calling
   * prepare_and_execute_query(). */
  if (!parser->flag.is_parsing_static_sql && !parser->flag.is_verifying_static_sql_text
      && prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_ENTRIES) > 0 && statement->flag.cannot_prepare == 0)
    {
      if (n_markers > 0 && db_is_plan_statement (statement) && db_has_untyped_host_var (parser))
	{
	  /* CBRD-27583: compiled without values, a value-typed position has no type yet: no plan now; the first
	   * execution compiles the plan of its bind type signature (db_push_values) */
	  session->stage[stmt_ndx] = StatementPreparedStage;
	  return stmt_ndx + 1;
	}

      if (session->is_subsession_for_prepared)
	{
	  /* cast host variables to their expected domain, before XASL generation. */
	  session->parser->flag.set_host_var = 0;
	  err = do_cast_host_variables_to_expected_domain (session);
	  if (err < 0)
	    {
	      if (pt_has_error (parser))
		{
		  pt_report_to_ersys_with_statement (parser, PT_SEMANTIC, statement);
		  return er_errid ();
		}
	      return err;
	    }
	  if (n_markers > 0)
	    {
	      /* CBRD-27583: the plan of a bind type signature is shared by every value of it: its generation must not
	       * fold the values in (1-3) */
	      session->parser->flag.set_host_var = 0;
	    }
	}

      /* now, prepare the statement by calling do_prepare_statement(). CBRD-28656: every execution of a statement
       * compiled here goes through db_execute_and_keep_statement_local (), which makes the plan the prepare left
       * to it */
      parser->flag.may_defer_plan = 1;
      if (parser->flag.is_plan_info_requested)
	{
	  /* as the RECOMPILE hint, for this prepare only: a later one of the kept statement may use the cache */
	  unsigned int save_recompile = statement->flag.recompile;

	  statement->flag.recompile = 1;
	  err = do_prepare_statement (parser, statement);
	  statement->flag.recompile = save_recompile;
	  /* a plan variant would run without its text: the plan is made with the values, and written, instead */
	  statement->flag.bind_watch_candidate = 0;
	}
      else
	{
	  err = do_prepare_statement (parser, statement);
	}
      parser->flag.may_defer_plan = 0;
#if 0
      if (err == ER_QPROC_INVALID_XASLNODE)
	{
	  /* There is a kind of problem in the XASL cache. It is possible when the cache entry was deleted by the
	   * other. In this case, retry to prepare once more (generate and stored the XASL again). */
	  statement->xasl_id = NULL;
	  er_clear ();
	  /* execute the statement by calling do_statement() */
	  err = do_prepare_statement (parser, statement);
	}
#endif
      if (err < 0)
	{
	  if (pt_has_error (parser))
	    {
	      pt_report_to_ersys_with_statement (parser, PT_SEMANTIC, statement);
	      return er_errid ();
	    }
	  return err;
	}
    }

  /* so now, the statement is prepared */
  session->stage[stmt_ndx] = StatementPreparedStage;

  return stmt_ndx + 1;
}

/*
 * db_compile_statement() - This function compiles the next statement in the
 *    session. The first compilation reports any syntax errors that occurred
 *    in the entire session.
 * return: an integer that is the relative statement ID of the next statement
 *    within the session, with the first statement being statement number 1.
 *    If there are no more statements in the session (end of statements), 0 is
 *    returned. If an error occurs, the return code is negative.
 * session(in) : session handle
 */
int
db_compile_statement (DB_SESSION * session)
{
  int statement_id;

  er_clear ();

  CHECK_CONNECT_MINUSONE ();

  statement_id = db_compile_statement_local (session);

  return statement_id;
}

/*
 * db_rewind_statement() -
 * return:
 * session(in) :
 */
void
db_rewind_statement (DB_SESSION * session)
{
  if (session->dimension == session->stmt_ndx)
    {
      session->stmt_ndx = 1;
    }
}

/*
 * db_session_is_last_statement() -
 * return:
 * session(in) :
 */
int
db_session_is_last_statement (DB_SESSION * session)
{
  assert (session->dimension > 0);
  return session->dimension == session->stmt_ndx;
}

/*
 * db_set_client_cache_time() -
 * return:
 * session(in) :
 * stmt_ndx(in) :
 * cache_time(in) :
 */
int
db_set_client_cache_time (DB_SESSION * session, int stmt_ndx, CACHE_TIME * cache_time)
{
  PT_NODE *statement;
  int result = NO_ERROR;

  if (!session || !session->parser || session->dimension == 0 || !session->statements || stmt_ndx < 1
      || stmt_ndx > session->dimension || !(statement = session->statements[stmt_ndx - 1]))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      result = er_errid ();
    }
  else
    {
      if (cache_time)
	{
	  statement->cache_time = *cache_time;
	  statement->flag.clt_cache_check = 1;
	}
    }

  return result;
}

/*
 * db_get_jdbccachehint() -
 * return:
 * session(in) :
 * stmt_ndx(in) :
 * life_time(out) :
 */
bool
db_get_jdbccachehint (DB_SESSION * session, int stmt_ndx, int *life_time)
{
  PT_NODE *statement;

  /* obvious error checking - invalid parameter */
  if (!session || !session->parser || session->dimension == 0 || !session->statements || stmt_ndx < 1
      || stmt_ndx > session->dimension || !(statement = session->statements[stmt_ndx - 1]))
    {
      return false;
    }

  if (statement->info.query.q.select.hint & PT_HINT_JDBC_CACHE)
    {
      if (statement->info.query.q.select.jdbc_life_time)
	{
	  if (life_time != NULL && statement->info.query.q.select.jdbc_life_time->info.name.original != NULL)
	    {
	      *life_time = atoi (statement->info.query.q.select.jdbc_life_time->info.name.original);
	    }
	  return true;
	}
    }

  return false;
}

/*
 * db_get_useplancache() -
 * return:
 * session(in) :
 * stmt_ndx(in) :
 * life_time(out) :
 */
bool
db_get_cacheinfo (DB_SESSION * session, int stmt_ndx, bool * use_plan_cache, bool * use_query_cache)
{
  PT_NODE *statement;

  /* obvious error checking - invalid parameter */
  if (!session || !session->parser || session->dimension == 0 || !session->statements || stmt_ndx < 1
      || stmt_ndx > session->dimension || !(statement = session->statements[stmt_ndx - 1]))
    {
      return false;
    }

  if (use_plan_cache)
    {
      if (statement->flag.use_plan_cache)
	{
	  *use_plan_cache = true;
	}
      else
	{
	  *use_plan_cache = false;
	}
    }

  if (use_query_cache)
    {
      if (statement->flag.use_query_cache)
	{
	  *use_query_cache = true;
	}
      else
	{
	  *use_query_cache = false;
	}
    }

  return true;
}

/*
 * db_get_errors() - This function returns a list of errors that occurred during
 *    compilation. NULL is returned if no errors occurred.
 * returns : compilation error list
 * session(in): session handle
 *
 * note : A call to the db_get_next_error() function can be used to examine
 *    each error. You do not free this list of errors.
 */
DB_SESSION_ERROR *
db_get_errors (DB_SESSION * session)
{
  DB_SESSION_ERROR *result;

  if (!session || !session->parser)
    {
      result = NULL;
    }
  else
    {
      result = pt_get_errors (session->parser);
    }

  return result;
}

/*
 * db_get_next_error() - This function returns the line and column number of
 *    the next error that was passed in the compilation error list.
 * return : next error in compilation error list
 * errors (in) : DB_SESSION_ERROR iterator
 * line(out): source line number of error
 * col(out): source column number of error
 *
 * note : Do not free this list of errors.
 *        A lock timeout or an interrupt stays the current error, as in pt_report_to_ersys (): the parser error then
 *        only follows from it (e.g. a lookup that timed out reads as "not in the database"). A server down is
 *        replaced as before, because csql reports a current server down again and exits on it; the statement
 *        still fails with it through the statement failure mark.
 */
DB_SESSION_ERROR *
db_get_next_error (DB_SESSION_ERROR * errors, int *line, int *col)
{
  DB_SESSION_ERROR *result;
  int stmt_no;
  const char *e_msg = NULL;
  int err;

  if (!errors)
    {
      return NULL;
    }

  result = pt_get_next_error (errors, &stmt_no, line, col, &e_msg);
  err = er_errid ();
  if (e_msg && !ER_IS_LOCK_TIMEOUT_ERROR (err) && err != ER_LK_PAGE_TIMEOUT && err != ER_INTERRUPTED)
    {
      er_set (ER_SYNTAX_ERROR_SEVERITY, ARG_FILE_LINE, ER_PT_ERROR, 1, e_msg);
    }

  return result;
}

/*
 * db_get_warnings: This function returns a list of warnings that occurred
 *    during the compilation. NULL is returned if no warnings are found.
 *    A non-NULL return value indicates that one or more warnings occurred
 *    during compilation.
 * returns: DB_SESSION_WARNING iterator if there were any compilation warnings,
 *          NULL, otherwise.
 * session(in): session handle
 *
 * note : Do not free this list of warnings.
 */
DB_SESSION_WARNING *
db_get_warnings (DB_SESSION * session)
{
  DB_SESSION_WARNING *result;

  if (!session || !session->parser)
    {
      result = NULL;
    }
  else
    {
      result = pt_get_warnings (session->parser);
    }

  return result;
}

/*
 * db_get_next_warning: This function returns the line and column number of the
 *    next warning that was passed in the compilation warning list.
 * returns: DB_SESSION_WARNING iterator if there are more compilation warnings
 *          NULL, otherwise.
 * warnings(in) : DB_SESSION_WARNING iterator
 * line(out): source line number of warning
 * col(out): source column number of warning
 *
 * note : Do not free this list of warnings.
 */
DB_SESSION_WARNING *
db_get_next_warning (DB_SESSION_WARNING * warnings, int *line, int *col)
{
  DB_SESSION_WARNING *result;
  int stmt_no;
  const char *e_msg = NULL;

  if (!warnings)
    {
      return NULL;
    }

  result = pt_get_next_error (warnings, &stmt_no, line, col, &e_msg);
  if (e_msg)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_PT_ERROR, 1, e_msg);
    }

  return result;
}

/*
 * db_session_set_holdable () - mark session as holdable
 * return : void
 * session (in) :
 * holdable (in) :
 */
void
db_session_set_holdable (DB_SESSION * session, bool holdable)
{
  if (session == NULL || session->parser == NULL)
    {
      return;
    }
  session->parser->flag.is_holdable = holdable ? 1 : 0;
}

/*
 * db_session_set_xasl_cache_pinned () - mark query as xasl cache pinned
 * return : void
 * session (in) :
 * is_pinned (in) :
 * recompile (in) :
 */
void
db_session_set_xasl_cache_pinned (DB_SESSION * session, bool is_pinned, bool recompile)
{
  if (session == NULL || session->parser == NULL)
    {
      return;
    }
  session->parser->flag.is_xasl_pinned_reference = is_pinned ? 1 : 0;
  session->parser->flag.recompile_xasl_pinned = recompile ? 1 : 0;
}

/*
 * db_session_set_plan_info_requested () - make the compilations of the session write the text of their plans
 * return : void
 * session (in) :
 * is_requested (in) :
 *
 * Note: The plan dump (the optimization level) is written while the optimizer makes a plan. A statement whose plan is
 *	 in the XASL cache would be prepared with no text at all.
 */
void
db_session_set_plan_info_requested (DB_SESSION * session, bool is_requested)
{
  if (session == NULL || session->parser == NULL)
    {
      return;
    }
  session->parser->flag.is_plan_info_requested = is_requested ? 1 : 0;
}

/*
 * db_session_set_return_generated_keys () - return generated keys for insert
 *					  statements
 * return : void
 * session (in) :
 * return_generated_keys (in) :
 */
void
db_session_set_return_generated_keys (DB_SESSION * session, bool return_generated_keys)
{
  if (session == NULL || session->parser == NULL)
    {
      return;
    }
  session->parser->flag.return_generated_keys = return_generated_keys ? 1 : 0;
}

/*
 * db_get_line_col_of_1st_error() - get the source line & column of first error
 * returns: 1 if there were any query compilation errors, 0, otherwise.
 * session(in) : contains the SQL query that has just been compiled
 * linecol(out): the source line & column of first error if any
 *
 * note : DO NOT USE THIS FUNCTION.  USE db_get_errors & db_get_next_error
 *	  instead.  This function is provided for the sole purpose of
 *	  facilitating conversion of old code.
 */
int
db_get_line_col_of_1st_error (DB_SESSION * session, DB_QUERY_ERROR * linecol)
{
  if (!session || !session->parser || !pt_has_error (session->parser))
    {
      if (linecol)
	{
	  linecol->err_lineno = linecol->err_posno = 0;
	}
      return 0;
    }
  else
    {
      PT_NODE *errors;
      int stmt_no;
      const char *msg;

      errors = pt_get_errors (session->parser);
      if (linecol)
	pt_get_next_error (errors, &stmt_no, &linecol->err_lineno, &linecol->err_posno, &msg);
      return 1;
    }
}

/*
 * db_number_of_input_markers() -
 * return : number of host variable input markers in statement
 * session(in): compilation session
 * stmt(in): statement number of compiled statement
 */
int
db_number_of_input_markers (DB_SESSION * session, int stmt)
{
  PARSER_CONTEXT *parser;
  PT_NODE *statement;
  int result = 0;

  if (!session || !(parser = session->parser) || !session->statements || stmt < 1 || stmt > session->dimension
      || !(statement = session->statements[stmt - 1]))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      result = er_errid ();
    }
  else
    {
      result = parser->host_var_count;
    }

  return result;
}

/*
 * db_number_of_output_markers() -
 * return : number of host variable output markers in statement
 * session(in): compilation session
 * stmt(in): statement number of compiled statement
 */
int
db_number_of_output_markers (DB_SESSION * session, int stmt)
{
  PARSER_CONTEXT *parser;
  PT_NODE *statement;
  int result = 0;

  if (!session || !(parser = session->parser) || !session->statements || stmt < 1 || stmt > session->dimension
      || !(statement = session->statements[stmt - 1]))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      result = er_errid ();
    }
  else
    {
      (void) parser_walk_tree (parser, statement, pt_count_output_markers, &result, NULL, NULL);
    }

  return result;
}

/*
 * db_get_input_markers() -
 * return : host variable input markers list in statement
 * session(in): compilation session
 * stmt(in): statement number of compiled statement
 */
DB_MARKER *
db_get_input_markers (DB_SESSION * session, int stmt)
{
  PARSER_CONTEXT *parser;
  PT_NODE *statement;
  DB_MARKER *result = NULL;
  PT_HOST_VARS *hv;

  if (!session || !(parser = session->parser) || !session->statements || stmt < 1 || stmt > session->dimension
      || !(statement = session->statements[stmt - 1]) || pt_has_error (parser))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      result = NULL;
    }
  else
    {
      hv = pt_host_info (parser, statement);
      result = pt_get_input_host_vars (hv);
      pt_free_host_info (hv);
    }

  return result;
}

/*
 * db_get_output_markers() -
 * return : host variable output markers list in statement
 * session(in): compilation session
 * stmt(in): statement number of compiled statement
 */
DB_MARKER *
db_get_output_markers (DB_SESSION * session, int stmt)
{
  PARSER_CONTEXT *parser;
  PT_NODE *statement;
  DB_MARKER *result = NULL;
  PT_HOST_VARS *hv;

  if (!session || !(parser = session->parser) || !session->statements || stmt < 1 || stmt > session->dimension
      || !(statement = session->statements[stmt - 1]) || pt_has_error (parser))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      result = NULL;
    }
  else
    {
      hv = pt_host_info (parser, statement);
      result = pt_get_output_host_vars (hv);
      pt_free_host_info (hv);
    }

  return result;
}

/*
 * db_marker_next: This function returns the next marker in the list
 * return : the next host variable (input/output) marker in the list or NULL
 * marker(in): DB_MARKER
 */
DB_MARKER *
db_marker_next (DB_MARKER * marker)
{
  DB_MARKER *result = NULL;

  if (marker)
    {
      result = pt_node_next (marker);
    }

  return result;
}

/*
 * db_marker_index() - This function return the index of an host variable
 *    (input/output) marker
 * return : index of an marker
 * marker(in): DB_MARKER
 */
int
db_marker_index (DB_MARKER * marker)
{
  int result = -1;

  if (marker)
    {
      result = pt_host_var_index (marker);
    }

  return result;
}

/*
 * db_marker_domain() - This function returns the domain of an host variable
 *    (input/output) marker
 * return : domain of marker
 * marker(in): DB_MARKER
 */
DB_DOMAIN *
db_marker_domain (DB_MARKER * marker)
{
  DB_DOMAIN *result = NULL;

  if (marker)
    {
      result = marker->expected_domain;
      if (result == NULL)
	{
	  result = pt_node_to_db_domain (NULL, marker, NULL);
	}
    }
  /* it is safet to call pt_node_to_db_domain() without parser */

  return result;
}

/*
 * db_is_input_marker() - Returns true iff it is the host variable input marker
 * return : boolean
 * marker(in): DB_MARKER
 */
bool
db_is_input_marker (DB_MARKER * marker)
{
  bool result = false;

  if (marker)
    {
      result = pt_is_input_hostvar (marker);
    }

  return result;
}

/*
 * db_is_output_marker() - Returns true iff it is the host variable
 *    output marker
 * return : boolean
 * marker(in): DB_MARKER
 */
bool
db_is_output_marker (DB_MARKER * marker)
{
  bool result = false;

  if (marker)
    {
      result = pt_is_output_hostvar (marker);
    }

  return result;
}

/*
 * db_get_query_type_list() - This function returns a type list that describes
 *    the columns of a SELECT statement. This includes the column title, data
 *    type, and size. The statement ID must have been returned by a previously
 *    successful call to the db_compile_statement() function. The query type
 *    list is freed by using the db_query_format_free() function.
 * return : query type.
 * session(in): session handle
 * stmt(in): statement id
 */
DB_QUERY_TYPE *
db_get_query_type_list (DB_SESSION * session, int stmt_ndx)
{
  PT_NODE *statement;
  DB_QUERY_TYPE *qtype;
  CUBRID_STMT_TYPE cmd_type;

  /* obvious error checking - invalid parameter */
  if (!session || !session->parser)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_INVALID_SESSION, 0);
      return NULL;
    }
  /* no statement was given in the session */
  if (session->dimension == 0 || !session->statements)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_EMPTY_STATEMENT, 0);
      return NULL;
    }
  /* invalid parameter */
  statement = session->statements[--stmt_ndx];
  if (stmt_ndx < 0 || stmt_ndx >= session->dimension || !statement)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return NULL;
    }
  /* check if the statement is compiled and prepared */
  if (session->stage[stmt_ndx] < StatementPreparedStage)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_INVALID_SESSION, 0);
      return NULL;
    }

  /* make DB_QUERY_TYPE structure to return */

  if (statement != NULL && statement->node_type == PT_EXECUTE_PREPARE)
    {
      return db_cp_query_type (session->type_list[stmt_ndx], true);
    }

  cmd_type = pt_node_to_cmd_type (statement);
  if (cmd_type == CUBRID_STMT_SELECT)
    {
      PT_NODE *select_list = pt_get_select_list (session->parser, statement);
      if (pt_length_of_select_list (select_list, EXCLUDE_HIDDEN_COLUMNS) > 0)
	{
	  /* duplicate one from stored list */
	  qtype = db_cp_query_type (session->type_list[stmt_ndx], true);
	}
      else
	{
	  qtype = NULL;
	}
    }
  else
    {
      /* make new one containing single value */
      qtype = db_alloc_query_format (1);
      if (qtype)
	{
	  switch (cmd_type)
	    {
	    case CUBRID_STMT_CALL:
	      qtype->db_type = pt_node_to_db_type (statement);
	      break;
	    case CUBRID_STMT_INSERT:
	      /* the type of result of INSERT is object */
	      qtype->db_type = DB_TYPE_OBJECT;
	      break;
	    case CUBRID_STMT_GET_ISO_LVL:
	    case CUBRID_STMT_GET_TIMEOUT:
	    case CUBRID_STMT_GET_OPT_LVL:
	    case CUBRID_STMT_GET_TRIGGER:
	      /* the type of result of some command is integer */
	      qtype->db_type = DB_TYPE_INTEGER;
	      break;
	    default:
	      break;
	    }
	}
    }

  return qtype;
}

/*
 * db_get_query_type_ptr() - This function returns query_type of query result
 * return : result->query_type
 * result(in): query result
 */
DB_QUERY_TYPE *
db_get_query_type_ptr (DB_QUERY_RESULT * result)
{
  return (result->query_type);
}

/*
 * db_get_start_line() - This function returns source line position of
 *    a query statement
 * return : stmt's source line position
 * session(in): contains the SQL query that has been compiled
 * stmt(in): int returned by a successful compilation
 */
int
db_get_start_line (DB_SESSION * session, int stmt)
{
  int retval;
  PARSER_CONTEXT *parser;
  PT_NODE *statement;

  if (!session || !(parser = session->parser) || !session->statements || stmt < 1 || stmt > session->dimension
      || !(statement = session->statements[stmt - 1]))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      retval = er_errid ();
    }
  else
    {
      retval = pt_statement_line_number (statement);
    }

  return (retval);
}

/*
 * db_get_statement_type() - This function returns query statement node type
 * return : stmt's node type
 * session(in): contains the SQL query that has been compiled
 * stmt(in): statement id returned by a successful compilation
 *
 * todo: is this acceptable? to return both error code and statement type?
 */
int
db_get_statement_type (DB_SESSION * session, int stmt)
{
  int retval;
  PARSER_CONTEXT *parser;
  PT_NODE *statement;

  if (!session || !(parser = session->parser) || !session->statements || stmt < 1 || stmt > session->dimension
      || !(statement = session->statements[stmt - 1]))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      retval = er_errid ();
    }
  else
    {
      if (statement != NULL && statement->node_type == PT_EXECUTE_PREPARE)
	{
	  retval = statement->info.execute.stmt_type;
	}
      else
	{
	  retval = pt_node_to_cmd_type (statement);
	}
    }

  return retval;
}

/*
 * db_statement_needs_bound_values() - tell whether the last compile failed only because a host variable has no value
 *                                     yet
 * return : true if so
 * session(in): the session whose db_compile_statement () just failed
 *
 * Note: callers that defer a failed prepare to execute time (CAS ux_prepare) defer only such statements and report
 *       the error of any other at prepare time. Name resolution marks the constructs that need the type of the bound
 *       value (parser->flag.needs_bound_hostvar):
 *       1) UPDATE OBJECT ? SET ... (pt_resolve_object)
 *       2) a method call in an expression whose ON target is ?, e.g. m () ON ? (pt_bind_names)
 *       3) a derived table of a collection, TABLE (?) (pt_set_attr_list_types)
 */
bool
db_statement_needs_bound_values (DB_SESSION * session)
{
  if (session == NULL || session->parser == NULL)
    {
      return false;
    }

  return session->parser->flag.needs_bound_hostvar;
}

/*
 * db_include_oid() - This function set the session->parser->oid_included flag
 * return : void
 * session(in): the current session context
 * include_oid(in): non-zero means include oid,
 *	            zero means don't include it.
 */
void
db_include_oid (DB_SESSION * session, int include_oid)
{
  if (!session)
    {
      return;
    }

  session->include_oid = include_oid;
}

/*
 * db_push_values() - This function set session->parser->host_variables
 *   & host_var_count
 * return : integer, negative implies error.
 * session(in): contains the SQL query that has been compiled
 * count(in): number of elements in in_values table
 * in_values(in): a table of host_variable initialized DB_VALUEs
 */
int
db_push_values (DB_SESSION * session, int count, DB_VALUE * in_values)
{
  PARSER_CONTEXT *parser;

  if (session)
    {
      parser = session->parser;
      if (parser)
	{
	  pt_set_host_variables (parser, count, in_values);
	  /* CBRD-27763: the driver binds a text of several statements before any of them compiles, and values bound
	   * again later take the place of those; an EXECUTE in a text without values of its own binds the prepared
	   * statement's, which are not the text's */
	  if (session->dimension > 1 && (session->stmt_ndx == 0 || session->text_values != NULL)
	      && db_keep_text_values (session, count, in_values) != NO_ERROR)
	    {
	      return er_errid ();
	    }

	  if (parser->host_var_count > 0 && parser->flag.set_host_var == 0)
	    {
	      if (pt_has_error (session->parser))
		{
		  /* This error can occur when using the statement pooling */
		  pt_report_to_ersys (session->parser, PT_SEMANTIC);
		  /* forget about any previous compilation errors, if any */
		  pt_reset_error (session->parser);

		  return ER_PT_SEMANTIC;
		}
	    }

	  if (db_needs_bind_signature_plan (session))
	    {
	      int error = db_use_bind_signature_plan (session, count, in_values);
	      if (error != NO_ERROR)
		{
		  /* no compilation of these values' bind type signature: nothing executes them */
		  parser->flag.set_host_var = 0;
		}
	      return error;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * db_needs_bind_signature_plan () - CBRD-27583: whether the values just pushed into a driver session (db_compile_statement,
 *   db_push_values, db_execute_and_keep_statement) have a bind type signature its compilation has no plan for: the
 *   statement was prepared without values (a value-typed position has no type yet), or a value-typed position received
 *   a value of another type. The SQL-level EXECUTE recompiles in its own subsessions (do_recompile_and_execute_prepared_
 *   statement, the kept trees), so their pushes are not this one's.
 */
static bool
db_needs_bind_signature_plan (const DB_SESSION * session)
{
  const PARSER_CONTEXT *parser = session->parser;

  if (session->is_subsession_for_prepared || session->kept_stmt_name != NULL || session->dimension < 1
      || session->stage == NULL || parser->flag.set_host_var == 0 || parser->flag.is_parsing_static_sql)
    {
      return false;
    }

  /* CBRD-27763: the CAS runs a text of several statements with values (db_driver_compiles_with_values): it compiles
   * each statement at its turn in a session the values are pushed into before any compilation (stage == NULL) */
  if (session->dimension != 1)
    {
      return false;
    }
  const PT_NODE *statement = session->statements[0];
  if (statement == NULL || (session->stmt_ndx > 0 && session->stage[0] < StatementPreparedStage)
      || !db_is_plan_statement (statement))
    {
      return false;
    }
  const bool cannot_prepare = statement->flag.cannot_prepare;
  if (cannot_prepare && db_compiles_at_execution ((DB_SESSION *) session, 0))
    {
      /* db_compile_before_execution () or the execution compiles it */
      return false;
    }
  if (cannot_prepare)
    {
      /* no plan was made in advance. A compilation made with values is compiled again for values of another bind
       * type signature, and one made from the text alone serves every execution. */
      return parser->host_var_compiled_domains != NULL && parser->flag.bind_signature_changed;
    }
  /* a compilation made while execution was skipped has no plan: the next executed one compiles its own */
  return parser->flag.bind_signature_changed || db_has_untyped_host_var (parser)
    || (parser->flag.plan_only_signature && !qo_need_skip_execution ());
}

/*
 * db_use_bind_signature_plan () - CBRD-27583: make the compilation of the pushed values' bind type signature the driver
 *   session's current one: the one it keeps for that signature, else a new one. Every execution of a signature the
 *   session compiled once, the same one or alternating types, costs one server request, as without signatures.
 */
static int
db_use_bind_signature_plan (DB_SESSION * session, int count, DB_VALUE * values)
{
  if (!db_take_signature_plan (session, count, values, true))
    {
      return db_recompile_for_bind_signature (session, count, values);
    }
  pt_set_host_variables (session->parser, count, values);
  if (session->parser->flag.set_host_var == 0 && pt_has_error (session->parser))
    {
      pt_report_to_ersys (session->parser, PT_SEMANTIC);
      pt_reset_error (session->parser);
      return ER_PT_SEMANTIC;
    }
  assert (!session->parser->flag.bind_signature_changed);
  return NO_ERROR;
}

/*
 * db_take_signature_plan () - CBRD-27583: make the kept compilation of these values' bind type signature the session's
 *   current one (the current one takes its place, the most recently used first in signature_plans)
 *   return: whether the session keeps one; the caller binds the values into it
 */
static bool
db_take_signature_plan (DB_SESSION * session, int count, const DB_VALUE * values, bool current_environment)
{
  DB_SESSION **link = &session->signature_plans;
  while (*link != NULL)
    {
      DB_SESSION *plan = *link;
      if (current_environment && plan->compile_env_version != compile_env_version)
	{
	  /* compiled before a statement that may change how it compiles: the signature is compiled again, and the
	   * version only grows, so no later execution takes this one */
	  *link = plan->next;
	  plan->next = NULL;
	  db_close_session_local (plan);
	  continue;
	}
      if (pt_host_vars_match_signature (plan->parser, count, values))
	{
	  db_swap_compilation (session, plan);
	  *link = plan->next;
	  if (db_keeps_signature_plan (plan))
	    {
	      plan->next = session->signature_plans;
	      session->signature_plans = plan;
	    }
	  else
	    {
	      plan->next = NULL;
	      db_close_session_local (plan);
	    }
	  return true;
	}
      link = &plan->next;
    }
  return false;
}

/*
 * db_keeps_signature_plan () - CBRD-27583: whether the compilation a signature's plan replaced as the session's current
 *   one is kept in signature_plans: it is the plan of its own signature - typed positions, a cacheable statement, made
 *   while execution was not skipped (a level 514 compilation has no XASL)
 */
static bool
db_keeps_signature_plan (const DB_SESSION * replaced)
{
  return replaced->parser->host_var_compiled_domains != NULL && !db_has_untyped_host_var (replaced->parser)
    && !replaced->statements[0]->flag.cannot_prepare && !replaced->parser->flag.plan_only_signature
    && replaced->column_check != DB_COLUMNS_NEW_COMPILE;
}

/*
 * db_compiles_at_execution () - CBRD-27583: whether a driver session compiles its statement text for this execution:
 *   a statement reading or assigning session variables compiles at every execution, the first one included (a SET
 *   between the preparation and the execution gives a variable its type), and its plan is not cached
 */
static bool
db_compiles_at_execution (DB_SESSION * session, int stmt_ndx)
{
  PT_NODE *statement = session->statements[stmt_ndx];

  return session->dimension == 1 && !session->is_subsession_for_prepared && session->kept_stmt_name == NULL
    && statement != NULL && statement->flag.cannot_prepare && db_is_plan_statement (statement)
    && pt_has_session_variable (session->parser, statement);
}

/*
 * db_swap_compilation () - CBRD-27583: exchange the compilations of two sessions of one statement text
 */
static void
db_swap_compilation (DB_SESSION * a, DB_SESSION * b)
{
  std::swap (a->parser, b->parser);
  std::swap (a->statements, b->statements);
  std::swap (a->type_list, b->type_list);
  std::swap (a->stage, b->stage);
  std::swap (a->dimension, b->dimension);
  /* stmt_ndx stays: both compilations are of the one statement, compiled */
  std::swap (a->include_oid, b->include_oid);
  std::swap (a->column_check, b->column_check);
  std::swap (a->compile_env_version, b->compile_env_version);
}

/*
 * db_compile_signature_text () - CBRD-27583: compile the driver session's statement text in a new session for the bind
 *   type signature of these values, as the SQL-level EXECUTE does (a SELECT sees the values' types only, DML the
 *   values); the second compilation of a signature takes the bind domains the first one found
 *   typed(out): the new session, which the caller closes
 */
static int
db_compile_signature_text (DB_SESSION * session, int count, DB_VALUE * values,
			   const PARSER_CONTEXT * bind_domains_from, DB_SESSION ** typed_p)
{
  const PT_NODE *statement = session->statements[0];
  PARSER_CONTEXT *old_parser = session->parser;
  DB_SESSION *typed = NULL;
  int err = NO_ERROR;

  /* one statement (db_needs_bind_signature_plan) */
  assert (session->dimension == 1);
  typed = *typed_p = db_open_buffer_copy_local (statement->sql_user_text, (size_t) statement->sql_user_text_len);
  if (typed == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }
  if (typed->statements == NULL || pt_has_error (typed->parser))
    {
      pt_report_to_ersys (typed->parser, PT_SYNTAX);
      return er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
    }
  if (typed->dimension != 1 || typed->parser->host_var_count != old_parser->host_var_count)
    {
      err = ER_IT_INCORRECT_HOSTVAR_COUNT;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, old_parser->host_var_count, typed->parser->host_var_count);
      return err;
    }

  typed->include_oid = session->include_oid;
  typed->parser->flag.is_holdable = old_parser->flag.is_holdable;
  typed->parser->flag.is_in_only_bind = old_parser->flag.is_in_only_bind;
  typed->parser->flag.is_auto_commit = old_parser->flag.is_auto_commit;
  typed->parser->flag.return_generated_keys = old_parser->flag.return_generated_keys;
  typed->parser->flag.is_xasl_pinned_reference = old_parser->flag.is_xasl_pinned_reference;
  typed->parser->flag.recompile_xasl_pinned = old_parser->flag.recompile_xasl_pinned;
  typed->parser->flag.is_plan_info_requested = old_parser->flag.is_plan_info_requested;
  typed->parser->flag.is_system_generated_stmt = old_parser->flag.is_system_generated_stmt;
  typed->parser->flag.plan_only_signature = qo_need_skip_execution ();
  typed->column_check = DB_COLUMNS_NEW_COMPILE;

  err = db_begin_signature_compile (typed->parser, count, values);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (pt_node_to_cmd_type (typed->statements[0]) == CUBRID_STMT_SELECT)
    {
      db_bind_value_types (typed->parser, count, values);
    }
  else
    {
      /* DML compiles with the values bound: a client-side trigger UPDATE evaluates them at compile */
      pt_set_host_variables (typed->parser, count, values);
      typed->parser->flag.set_host_var = 0;
      if (pt_has_error (typed->parser) && er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  /* the compilation would forget the error and read a value that was not copied */
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  typed->bind_domains_from = bind_domains_from;
  if (typed->parser->flag.is_plan_info_requested)
    {
      db_query_plan_dump_file_clear ();
    }
  err = db_compile_statement_local (typed);
  typed->bind_domains_from = NULL;
  return err < 0 ? err : NO_ERROR;
}

/*
 * db_recompile_for_bind_signature () - CBRD-27583: compile the driver session's statement text again for the bind
 *   type signature of the values just pushed (db_compile_signature_text; once more when the bind converts a value into
 *   another type than the compilation planned it with), and make that compilation the session's current
 *   one. The session keeps the compilation it replaces when that one has a plan (signature_plans): the driver keeps
 *   its handle and every later execution of either signature runs without compiling.
 */
static int
db_recompile_for_bind_signature (DB_SESSION * session, int count, DB_VALUE * values)
{
  const PT_NODE *statement = session->statements[0];
  DB_SESSION *typed = NULL;
  int err = NO_ERROR;

  assert (session->dimension == 1);
  if (statement->sql_user_text == NULL || statement->sql_user_text_len <= 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_QPROC_INVALID_XASLNODE;
    }

  err = db_compile_signature_text (session, count, values, NULL, &typed);
  if (err == NO_ERROR && typed->parser->flag.bind_domains_differ)
    {
      DB_SESSION *first = typed;
      err = db_compile_signature_text (session, count, values, first->parser, &typed);
      db_close_session_local (first);
    }
  if (err != NO_ERROR)
    {
      goto end;
    }

  pt_set_host_variables (typed->parser, count, values);
  if (typed->parser->flag.set_host_var == 0 && pt_has_error (typed->parser))
    {
      pt_report_to_ersys (typed->parser, PT_SEMANTIC);
      pt_reset_error (typed->parser);
      err = ER_PT_SEMANTIC;
      goto end;
    }
  /* the values a signature was compiled for take its plan (a NULL too, where it was compiled as another type) */
  assert (!typed->parser->flag.bind_signature_changed);

  db_swap_compilation (session, typed);
  if (db_keeps_signature_plan (typed))
    {
      /* the replaced compilation is the plan of its own signature: kept, the least recently used one beyond
       * DB_MAX_SIGNATURE_PLANS closed */
      typed->next = session->signature_plans;
      session->signature_plans = typed;
      DB_SESSION **link = &session->signature_plans;
      int kept = 0;
      for (; *link != NULL && kept < DB_MAX_SIGNATURE_PLANS; kept++)
	{
	  link = &(*link)->next;
	}
      while (*link != NULL)
	{
	  DB_SESSION *plan = *link;
	  *link = plan->next;
	  plan->next = NULL;
	  db_close_session_local (plan);
	}
      return NO_ERROR;
    }

end:
  db_close_session_local (typed);
  return err;
}

/*
 * db_compile_before_execution () - compile a session variable statement for this execution before it runs, so that
 *   the caller compares the result columns of the compilation that executes (db_execute_and_keep_statement_local
 *   does not compile it again)
 */
int
db_compile_before_execution (DB_SESSION * session)
{
  session->compiled_before_execution = false;
  if (session->dimension != 1 || session->stage == NULL || !db_compiles_at_execution (session, 0)
      || (session->parser->host_var_count > 0 && session->parser->flag.set_host_var == 0)
      || pt_has_error (session->parser))
    {
      /* the execution reports a missing value or an error */
      return NO_ERROR;
    }
  int err = db_recompile_for_bind_signature (session, session->parser->host_var_count,
					     session->parser->host_variables);
  if (err == NO_ERROR)
    {
      session->compiled_before_execution = true;
    }
  return err;
}

/*
 * db_is_untyped_column_type () - whether a result column of this type has no type a client is told (a bind value or a
 *   NULL gives it one at execution)
 */
bool
db_is_untyped_column_type (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_NULL:
    case DB_TYPE_ELO:
    case DB_TYPE_VARIABLE:
    case DB_TYPE_SUB:
    case DB_TYPE_POINTER:
    case DB_TYPE_ERROR:
    case DB_TYPE_VOBJ:
    case DB_TYPE_OID:
    case DB_TYPE_DB_VALUE:
    case DB_TYPE_MIDXKEY:
    case DB_TYPE_TABLE:
      return true;
    default:
      return type < DB_TYPE_FIRST || type > DB_TYPE_LAST;
    }
}

static UINT64
db_hash_column_field (UINT64 hash, const void *bytes, size_t size)
{
  const unsigned char *p = (const unsigned char *) bytes;
  for (size_t i = 0; i < size; i++)
    {
      hash = (hash ^ p[i]) * MHT_FNV_PRIME_64;
    }
  return hash;
}

static UINT64
db_hash_column_name (UINT64 hash, const char *name)
{
  if (name == NULL)
    {
      name = "";
    }
  return db_hash_column_field (hash, name, strlen (name) + 1);
}

/*
 * db_get_column_signature () - a hash of the result columns of a compiled statement: their count, and of each one its
 *   type, element type, scale, precision, charset, name, attribute name and class name
 *   untyped(in): of each column, whether only the count takes it in (NULL: none)
 *   num_untyped(in): the length of untyped
 */
int
db_get_column_signature (DB_SESSION * session, int stmt_id, const char *untyped, int num_untyped, UINT64 * signature)
{
  DB_QUERY_TYPE *columns = db_get_query_type_list (session, stmt_id);
  if (columns == NULL)
    {
      return er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
    }

  UINT64 hash = MHT_FNV_OFFSET_64;
  int count = 0;
  for (DB_QUERY_TYPE * col = columns; col != NULL; col = db_query_format_next (col), count++)
    {
      if (untyped != NULL && count < num_untyped && untyped[count])
	{
	  continue;
	}
      DB_DOMAIN *domain = db_query_format_domain (col);
      int type = TP_DOMAIN_TYPE (domain);
      int set_type = DB_TYPE_NULL;
      int precision = 0, scale = 0, charset = 0;
      if (TP_IS_SET_TYPE (type))
	{
	  /* as get_set_domain () describes it, from its last element */
	  int elements = 0;
	  charset = lang_charset ();
	  for (DB_DOMAIN * element = db_domain_set (domain); element != NULL; element = db_domain_next (element))
	    {
	      elements++;
	      set_type = TP_DOMAIN_TYPE (element);
	      precision = db_domain_precision (element);
	      scale = db_domain_scale (element);
	      charset = db_domain_codeset (element);
	    }
	  if (elements != 1)
	    {
	      set_type = DB_TYPE_NULL;
	    }
	}
      else
	{
	  precision = db_domain_precision (domain);
	  scale = db_domain_scale (domain);
	  charset = db_domain_codeset (domain);
	}
      const int fields[] = { type, set_type, scale, precision, charset };
      hash = db_hash_column_field (hash, fields, sizeof (fields));
      hash = db_hash_column_name (hash, db_query_format_name (col));
      hash = db_hash_column_name (hash, db_query_format_attr_name (col));
      hash = db_hash_column_name (hash, db_query_format_class_name (col));
    }
  hash = db_hash_column_field (hash, &count, sizeof (count));
  db_query_format_free (columns);

  *signature = hash;
  return NO_ERROR;
}

/*
 * db_has_different_columns () - whether a compilation of the session, the current one or a kept one, has result
 *   columns that differ from the PREPARE reply: a handle that takes the session from the statement cache would refuse
 *   it
 */
bool
db_has_different_columns (const DB_SESSION * session)
{
  if (session->column_check == DB_COLUMNS_DIFFERENT)
    {
      return true;
    }
  for (const DB_SESSION * plan = session->signature_plans; plan != NULL; plan = plan->next)
    {
      if (plan->column_check == DB_COLUMNS_DIFFERENT)
	{
	  return true;
	}
    }
  return false;
}

/*
 * db_get_hostvars() -
 * return:
 * session(in) :
 */
DB_VALUE *
db_get_hostvars (DB_SESSION * session)
{
  return session->parser->host_variables;
}

/*
 * db_get_lock_classes() -
 * return:
 * session(in) :
 */
char **
db_get_lock_classes (DB_SESSION * session)
{
  if (session == NULL || session->parser == NULL)
    {
      return NULL;
    }

  return (char **) (session->parser->lcks_classes);
}

static PT_NODE *
do_execute_subquery_pre (PARSER_CONTEXT * parser, PT_NODE * stmt, void *arg, int *continue_walk)
{
  int *err = (int *) arg;

  *continue_walk = PT_CONTINUE_WALK;

  if (stmt->node_type != PT_SELECT)
    {
      return stmt;
    }

  if (stmt->info.query.flag.subquery_cached && stmt->xasl_id)
    {
      *err = do_execute_subquery (parser, stmt);
      if (*err != NO_ERROR)
	{
	  *continue_walk = PT_STOP_WALK;
	}
    }

  return stmt;
}

/*
 * db_do_statement_with_savepoint () - run a statement, inside the statement savepoint when
 *				      sp_statement_needs_savepoint () says so
 *   return: error code
 *   parser(in): parser context
 *   statement(in): the statement
 *   do_func(in): do_statement () or do_execute_statement ()
 */
static int
db_do_statement_with_savepoint (PARSER_CONTEXT * parser, PT_NODE * statement,
				int (*do_func) (PARSER_CONTEXT *, PT_NODE *))
{
  int err;

  if (!sp_statement_needs_savepoint (statement))
    {
      return do_func (parser, statement);
    }

  err = tran_system_savepoint (SP_STATEMENT_SAVEPOINT_NAME);
  if (err != NO_ERROR)
    {
      return err;
    }

  sp_statement_savepoint_guard savepoint_guard;

  err = do_func (parser, statement);
  /* The savepoint went with the transaction when the TM aborted it, or when the server ended it with the query: an
   * auto-commit statement runs with EXECUTE_QUERY_WITH_COMMIT, and the server aborts the transaction on an error. */
  if (err < NO_ERROR && err != ER_LK_UNILATERALLY_ABORTED && !tran_was_latest_query_ended ())
    {
      (void) tran_abort_upto_system_savepoint (SP_STATEMENT_SAVEPOINT_NAME);
    }

  return err;
}

/*
 * db_drop_auto_params () - forget the auto parameters made since count_before, and clear their values
 *   return: nothing
 *   parser(in): the parser of the session
 *   count_before(in): parser->auto_param_count before a statement was copied for one execution
 *
 * Note: the copy is compiled for its execution, and UPDATE and DELETE make the literals of the SELECT they build into
 *   auto parameters at each compilation (pt_to_upd_del_query ()). The copy and what was compiled from it go after the
 *   execution, and so do these parameters: kept, each execution added a value to the host variables, which every later
 *   execution sends to the server, and an element to each array sized by them (CBRD-27976).
 */
static void
db_drop_auto_params (PARSER_CONTEXT * parser, int count_before)
{
  int i;

  for (i = parser->host_var_count + count_before; i < parser->host_var_count + parser->auto_param_count; i++)
    {
      pr_clear_value (&parser->host_variables[i]);
    }
  parser->auto_param_count = count_before;
}

/*
 * db_execute_and_keep_statement_local_internal() - This function executes the SQL
 *    statement identified by the stmt argument and returns the result.
 *    The statement ID must have already been returned by a successful call
 *    to the db_open_file() function or the db_open_buffer() function that
 *    came from a call to the db_compile_statement()function. The compiled
 *    statement is preserved, and may be executed again within the same
 *    transaction.
 * return : error status, if execution failed
 *          number of affected objects, if a success & stmt is a SELECT,
 *          UPDATE, DELETE, or INSERT
 * session(in) : contains the SQL query that has been compiled
 * stmt(in) : int returned by a successful compilation
 * result(out): query results descriptor
 */
static int
db_execute_and_keep_statement_local_internal (DB_SESSION * session, int stmt_ndx, DB_QUERY_RESULT ** result)
{
  PARSER_CONTEXT *parser;
  PT_NODE *statement;
  DB_QUERY_RESULT *qres;
  DB_VALUE *val;
  int err = NO_ERROR;
  int server_info_bits;
  int stmt_type;
  int auto_param_count_before = 0;

  SEMANTIC_CHK_INFO sc_info = { NULL, NULL, 0, 0, 0, false, false, false };
  DB_CLASS_MODIFICATION_STATUS cls_status = DB_CLASS_NOT_MODIFIED;

  if (result != NULL)
    {
      *result = NULL;
    }

  /* obvious error checking - invalid parameter */
  if (!session || !session->parser)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_INVALID_SESSION, 0);
      return er_errid ();
    }
  const bool compiled_before_execution = session->compiled_before_execution;
  session->compiled_before_execution = false;
  /* no statement was given in the session */
  if (session->dimension == 0 || !session->statements)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_EMPTY_STATEMENT, 0);
      return er_errid ();
    }
  /* invalid parameter */
  stmt_ndx--;
  if (stmt_ndx < 0 || stmt_ndx >= session->dimension || !session->statements[stmt_ndx])
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return er_errid ();
    }

  /* valid host variable was not set before */
  if (session->parser->host_var_count > 0 && session->parser->flag.set_host_var == 0)
    {
      if (pt_has_error (session->parser))
	{
	  pt_report_to_ersys (session->parser, PT_SEMANTIC);
	  /* forget about any previous compilation errors, if any */
	  pt_reset_error (session->parser);
	}
      else
	{
	  /* parsed statement has some host variable parameters (input marker '?'), but no host variable (DB_VALUE
	   * array) was set by db_push_values() API */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_UCI_TOO_FEW_HOST_VARS, 0);
	}
      return er_errid ();
    }

  /* if the parser already has something wrong - semantic error */
  if (session->stage[stmt_ndx] < StatementExecutedStage && pt_has_error (session->parser))
    {
      pt_report_to_ersys (session->parser, PT_SEMANTIC);
      return er_errid ();
    }

  if (!compiled_before_execution && db_compiles_at_execution (session, stmt_ndx))
    {
      err = db_recompile_for_bind_signature (session, session->parser->host_var_count, session->parser->host_variables);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  /*
   * Execution Stage
   */
  er_clear ();

  parser = session->parser;

  /* initialization */
  assert (parser != NULL);
  parser->query_id = NULL_QUERY_ID;
  parser->flag.is_in_and_list = false;

  /* now, we have a statement to execute */
  statement = session->statements[stmt_ndx];

  /* if the statement was not compiled and prepared, do it */
  if (session->stage[stmt_ndx] < StatementPreparedStage)
    {
      session->stmt_ndx = stmt_ndx;
      if (db_compile_statement_local (session) < 0)
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }

  /* forget about any previous compilation errors, if any */
  pt_reset_error (parser);

  stmt_type = db_get_statement_type (session, stmt_ndx + 1);
  /* before it runs: one that fails after it changed some settings counts too */
  if (db_may_change_compile_environment (stmt_type))
    {
      compile_env_version++;
    }
  if (sp_stmt_category_of (statement, (PT_NODE_TYPE) stmt_type) == SP_STMT_TCL)
    {
      err = sp_check_statement_allowed (SP_STMT_TCL, stmt_type);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  /* get sys_date, sys_time, sys_timestamp, sys_datetime values from the server */
  server_info_bits = 0;		/* init */
  if (statement->flag.si_datetime || (statement->node_type == PT_CREATE_ENTITY || statement->node_type == PT_ALTER))
    {
      /* Some create and alter statement require the server timestamp even though it does not explicitly refer
       * timestamp-related pseudocolumns. For instance, create table foo (a timestamp default systimestamp); create
       * view v_foo as select * from foo; */
      server_info_bits |= SI_SYS_DATETIME;
    }

  if (statement->flag.si_tran_id && DB_IS_NULL (&parser->local_transaction_id))
    {
      /* if it was reset in the previous execution step, fills it now */
      server_info_bits |= SI_LOCAL_TRANSACTION_ID;
    }

  if (server_info_bits)
    {
      err = db_ensure_server_info (parser, server_info_bits);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  /* All CTE sub-queries included in the query must be executed first. */
  if (pt_is_allowed_result_cache () && !statement->flag.do_not_use_subquery_cache)
    {
      err = NO_ERROR;
      parser_walk_tree (parser, statement, do_execute_subquery_pre, (void *) &err, NULL, NULL);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  if (statement->node_type == PT_PREPARE_STATEMENT)
    {
      err = do_process_prepare_statement (session, statement);
      update_execution_values (parser, -1, CUBRID_MAX_STMT_TYPE);
      assert (result == NULL || *result == NULL);
      return err;
    }
  else if (statement->node_type == PT_EXECUTE_PREPARE)
    {
      bool do_recompile = false;
      if (statement->info.execute.stmt_type == CUBRID_STMT_SELECT)
	{
	  if (!statement->xasl_id || XASL_ID_IS_NULL (statement->xasl_id) || statement->info.execute.recompile)
	    {
	      do_recompile = true;
	    }
	}
      else
	{
	  do_recompile = true;
	}

      /* CBRD-27583: a plan-only request (the CAS's plan of an executed statement text) compiles: its plan is printed */
      if (statement->info.execute.stmt_type == CUBRID_STMT_SELECT && !statement->info.execute.recompile
	  && statement->info.execute.name != NULL && !qo_need_skip_execution ())
	{
	  /* A kept tree exists only for statements whose plan was fixed under the first
	   * execution's bind values (they have a histogram-usable predicate; see the
	   * registration in do_recompile_and_execute_prepared_statement). Re-execute on it:
	   * only the USING values are re-bound, and the fixed plan is reused as-is. With
	   * plan_cache_bind_sensitivity on, the check inside
	   * db_execute_and_keep_statement_local () replans (plan + XASL only) when the new
	   * values fall in a different histogram bucket; with it off the plan stays fixed. */
	  const PT_NODE *text = statement->info.execute.query;
	  DB_SESSION *kept = db_prepared_tree_take (statement->info.execute.name->info.name.original,
						    (const char *) text->info.value.data_value.str->bytes);

	  if (kept != NULL)
	    {
	      bool signature_miss = false;

	      /* Only the verdicts this execution's values made ride along: the LIKE and
	       * MRO / SORT-LIMIT checks of do_get_prepared_statement_info (), which set
	       * bind_before_compile when they null the XASL id. The kept tree exists to serve
	       * that replan without re-parsing -- otherwise a LIMIT value crossing the MRO
	       * threshold would silently keep the previous plan (review report: with the
	       * kept tree alive, limit 50 -> 500 stayed on the MRO plan instead of
	       * recompiling to SORT). The UNPEEKED and BIND_WATCH_CANDIDATE flags also null
	       * the XASL id, but they are the PREPARE's stored header and so hold on every
	       * EXECUTE; a kept tree exists only once the first execution fixed its plan
	       * under bound values (do_recompile_and_execute_prepared_statement), and the
	       * variant step and bind watch run below on the kept tree. Passing them on
	       * would recompile every execution. A PREPARE that made no plan leaves no
	       * XASL id, which is no verdict either. */
	      err = do_reexecute_prepared_statement_from_kept_tree (session, kept, statement, result,
								    statement->info.execute.bind_before_compile != 0,
								    &signature_miss);
	      if (err >= 0)
		{
		  db_prepared_tree_put_back (kept);
		  return err;
		}
	      if (err != ER_QPROC_XASLNODE_RECOMPILE_REQUESTED && err != ER_QPROC_INVALID_XASLNODE
		  && err != ER_QPROC_RESULT_CACHE_INVALID)
		{
		  /* a genuine execution error (interrupt, timeout, runtime failure): report
		   * it instead of silently re-running the statement -- a cancelled query
		   * must not complete on a second pass, side-effecting expressions
		   * (serials, methods) must not evaluate twice, and the first error must
		   * not be masked by a retry (same whitelist as the prepared-statement
		   * retry below) */
		  db_prepared_tree_put_back (kept);
		  return err;
		}
	      /* the kept tree is stale (schema change / cache invalidation); discard it
	       * and fall back to a fresh compilation of the stored statement text. CBRD-27583: a signature it has no
	       * compilation of is compiled from the text too, and the kept tree stays for its own ones -- back on
	       * the list before that compilation, which may keep a tree of its own under the name. The stale one is
	       * closed as held: removing it by name could hit a tree nested SQL kept meanwhile. */
	      if (signature_miss)
		{
		  db_prepared_tree_put_back (kept);
		}
	      else
		{
		  db_prepared_tree_close (kept);
		}
	      er_clear ();
	      pt_reset_error (parser);
	      do_recompile = true;
	    }
	}

      if (do_recompile)
	{
	  return do_recompile_and_execute_prepared_statement (session, statement, result);
	}
    }
  else if (statement->node_type == PT_DEALLOCATE_PREPARE)
    {
      err = do_process_deallocate_prepare (session, statement);
      update_execution_values (parser, -1, CUBRID_MAX_STMT_TYPE);
      assert (result == NULL || *result == NULL);
      return err;
    }

  /* New interface of do_prepare_statement()/do_execute_statment() is used only when the XASL cache is enabled. If it
   * is disabled, old interface of do_statement() will be used instead. do_statement() makes a XASL everytime rather
   * than using XASL cache. Also, it can be executed in the server without touching the XASL cache by calling
   * prepare_and_execute_query(). */
  do_Trigger_involved = false;

  pt_null_etc (statement);
  if (statement->xasl_id == NULL && ((cls_status = pt_has_modified_class (parser, statement)) != DB_CLASS_NOT_MODIFIED))
    {
      if (cls_status == DB_CLASS_MODIFIED)
	{
	  err = ER_QPROC_INVALID_XASLNODE;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
	}
      else
	{
	  assert (cls_status == DB_CLASS_ERROR);
	  assert (er_errid () != NO_ERROR);
	  err = er_errid ();
	}
    }
  else if (prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_ENTRIES) > 0 && statement->flag.cannot_prepare == 0)
    {
      /* The first execution peek is driver-neutral: the plan carries HV_PRED_PLAN_UNPEEKED when it was
       * chosen with unbound host-variable markers (recorded on the statement by do_prepare_select ()),
       * and that first replan happens regardless of plan_cache_bind_sensitivity / the BIND_SENSITIVE
       * hint -- exactly as the SQL-level PREPARE/EXECUTE path does. The parameter and the hint then
       * control only whether a LATER value in different histogram territory replans again. Without
       * this, CCI/JDBC prepared statements -- which never build a PT_EXECUTE_PREPARE node and so never
       * reach the header-flag consumer in do_get_prepared_statement_info () -- would never price a
       * `?` predicate with real values. */
      unsigned int abort_count = tran_get_client_abort_count ();

      if (db_bind_variant_mode (statement) && parser->flag.set_host_var && parser->host_var_count > 0
	  && statement->xasl_id != NULL)
	{
	  /* a SELECT picked by target selection runs the plan variant its values call for
	   * (bind_variant.h); that also settles the first peek, since no variant is chosen under
	   * unbound markers */
	  err = db_bind_variant_step (parser, statement);
	  if (err != NO_ERROR)
	    {
	      update_execution_values (parser, -1, CUBRID_MAX_STMT_TYPE);
	      assert (result == NULL || *result == NULL);
	      return err;
	    }
	  statement->flag.hv_pred_plan_unpeeked = 0;
	}
      else if (db_bind_watch_is_open (statement) && parser->flag.set_host_var && parser->host_var_count > 0
	       && (statement->xasl_id != NULL || statement->flag.plan_deferred))
	{
	  BIND_WATCH_VERDICT watch = db_bind_watch_verdict (parser, statement);

	  if (watch == BIND_WATCH_ERROR)
	    {
	      err = er_errid ();
	      update_execution_values (parser, -1, CUBRID_MAX_STMT_TYPE);
	      assert (result == NULL || *result == NULL);
	      return (err != NO_ERROR) ? err : ER_FAILED;
	    }
	  if (watch == BIND_WATCH_REPLAN)
	    {
	      /* The values price at least one predicate out of band against the plan -- or this
	       * is the first execution and the plan was compiled with unbound markers. Regenerate
	       * the plan FROM THE KEPT POST-TRANSFORM TREE: do_prepare_statement () redoes only
	       * plan selection and XASL generation; parsing, semantic checks and rewrites are NOT
	       * repeated. CBRD-28656: a statement whose prepare made no plan gets its only plan here. */
	      err = db_plan_first_values (parser, statement);
	      if (err != NO_ERROR)
		{
		  update_execution_values (parser, -1, CUBRID_MAX_STMT_TYPE);
		  assert (result == NULL || *result == NULL);
		  return err;
		}
	    }
	  /* the plan has now been priced under real values (or nothing in it can be priced, which
	   * cannot change while it lives), so the unpeeked contract is satisfied either way */
	  statement->flag.hv_pred_plan_unpeeked = 0;
	}

      if (statement->flag.limit_opt_unchecked && parser->flag.set_host_var)
	{
	  /* the prepare took a plan made for a LIMIT without seeing this session's; a plan made above for these
	   * values has its own flags and passes */
	  statement->flag.limit_opt_unchecked = 0;
	  if (statement->xasl_id != NULL && PT_IS_QUERY (statement)
	      && pt_recompile_for_limit_optimizations (parser, statement, statement->info.query.limit_opt_flags))
	    {
	      err = do_replan_statement_with_bind_peek (parser, statement);
	      if (err != NO_ERROR)
		{
		  update_execution_values (parser, -1, CUBRID_MAX_STMT_TYPE);
		  assert (result == NULL || *result == NULL);
		  return err;
		}
	    }
	}

      if (statement->flag.plan_deferred && statement->xasl_id == NULL)
	{
	  /* CBRD-28656: the prepare left the plan to this execution and the watch above did not make it: no value
	   * of this execution is priced by a histogram (a NULL, a type its keys do not hold), or the values were
	   * not pushed. The plan is made all the same, with what is bound. */
	  err = db_make_deferred_plan (parser, statement);
	  if (err != NO_ERROR)
	    {
	      update_execution_values (parser, -1, CUBRID_MAX_STMT_TYPE);
	      assert (result == NULL || *result == NULL);
	      return err;
	    }
	}
      statement->flag.plan_deferred = 0;

      /* pricing the values reads histograms and takes a failure to read one as no histogram: it may have hidden
       * that the transaction was aborted, and the statement must not go on in the next one (CBRD-28653) */
      err = tran_check_client_abort_since (abort_count);
      if (err != NO_ERROR)
	{
	  update_execution_values (parser, -1, CUBRID_MAX_STMT_TYPE);
	  assert (result == NULL || *result == NULL);
	  return err;
	}

      /* now, execute the statement by calling do_execute_statement() */
      err = db_do_statement_with_savepoint (parser, statement, do_execute_statement);
      /* a session the statement cache handed out runs as a new compilation would: its XASL may have left the cache
       * since its last execution. So may that of a statement executed before: the recompile threshold removes all
       * entries of a query that has plan variants (bind_variant.h), and a driver that does not pool statements would
       * report the error. The entry the retry prepares may be removed as well before it runs, hence the loop */
      for (int retries = 0;
	   retries < MAX_XASL_RETRIES
	   && (((err == ER_QPROC_XASLNODE_RECOMPILE_REQUESTED || err == ER_QPROC_INVALID_XASLNODE
		 || err == ER_QPROC_RESULT_CACHE_INVALID)
		&& (session->stage[stmt_ndx] == StatementPreparedStage || session->stmt_cache_taken))
	       || ((err == ER_QPROC_XASLNODE_RECOMPILE_REQUESTED || err == ER_QPROC_INVALID_XASLNODE)
		   && session->stage[stmt_ndx] == StatementExecutedStage)); retries++)
	{
	  /* the result-cache retry forces this one compile only (see below) */
	  unsigned int save_recompile = statement->flag.recompile;

	  /* The cache entry was deleted before 'execute' */
	  if (statement->xasl_id)
	    {
	      pt_free_statement_xasl_id (statement);
	    }

	  if (err == ER_QPROC_RESULT_CACHE_INVALID)
	    {
	      statement->flag.do_not_use_subquery_cache = 1;
	      statement->flag.recompile = 1;
	      if (statement->node_type == PT_EXECUTE_PREPARE)
		{
		  statement->info.execute.recompile = 1;
		  return do_recompile_and_execute_prepared_statement (session, statement, result);
		}
	    }

	  /* a rollback to a savepoint decaches every class, which is no reason to give up: compare the CHNs */
	  cls_status = pt_has_modified_kept_class (parser, statement);
	  if (err == ER_QPROC_RESULT_CACHE_INVALID || cls_status == DB_CLASS_NOT_MODIFIED)
	    {
	      /* forget all errors */
	      er_clear ();
	      pt_reset_error (parser);
	      parser->query_id = NULL_QUERY_ID;	/* reset to re-try */

	      /* retry the statement by calling do_prepare/execute_statement() */
	      BIND_WATCH_STATE **ws_p = db_stmt_bind_watch_ptr (statement);
	      int prepare_err;

	      if (err != ER_QPROC_RESULT_CACHE_INVALID && db_bind_variant_mode (statement) && ws_p != NULL
		  && *ws_p != NULL && (*ws_p)->base_known)
		{
		  /* the variant is gone, with its generation maybe: choose again from the query's base entry */
		  prepare_err = db_bind_variant_restart (parser, statement, *ws_p);
		}
	      else
		{
		  /* an earlier generation of this tree left its marks, so reset them before generating again */
		  (void) parser_walk_tree (parser, statement, db_reset_cte_xasl_pre, NULL, NULL, NULL);
		  prepare_err = do_prepare_statement (parser, statement);
		}
	      /* the plan that read the lost result is replaced now; left set, the flag would make every
	       * later prepare of this statement compile and pass it for the RECOMPILE hint
	       * (db_bind_variant_mode (), the statement cache) */
	      statement->flag.recompile = save_recompile;
	      if (prepare_err == NO_ERROR)
		{
		  if (db_bind_variant_mode (statement))
		    {
		      /* the variant's remembered XASL_ID was stale; keep the fresh one */
		      db_bind_variant_remember (statement);
		    }
		  err = db_do_statement_with_savepoint (parser, statement, do_execute_statement);
		}
	      else
		{
		  if (ER_IS_ABORTED_DUE_TO_DEADLOCK (prepare_err) || ER_IS_SERVER_DOWN_ERROR (prepare_err))
		    {
		      /* the transaction was aborted during the retry: report the abort, not the error that asked for the
		       * retry, which CAS answers by having the driver prepare and execute again in the next transaction
		       * (CBRD-28653). Any other failure keeps that error, as before */
		      err = prepare_err;
		    }
		  break;
		}
	    }
	  else if (cls_status == DB_CLASS_MODIFIED)
	    {
	      err = ER_QPROC_INVALID_XASLNODE;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
	      break;
	    }
	  else
	    {
	      assert (cls_status == DB_CLASS_ERROR);
	      assert (er_errid () != NO_ERROR);
	      err = er_errid ();
	      break;
	    }
	}
    }
  else
    {
      /* bind and resolve host variables */
      assert (parser->host_var_count >= 0 && parser->auto_param_count >= 0);
      if (parser->host_var_count > 0)
	{
	  assert (parser->flag.set_host_var == 1);
	}
      /* CBRD-27583: a session-variable statement compiled for this execution's bind type signature runs its
       * compilation: binding the values into the tree would type the binds as literals (their collation's
       * coercibility, a compile-time collation error where the row evaluation gives -1150) */
      const bool signature_compiled = parser->host_var_compiled_domains != NULL && db_is_plan_statement (statement)
	&& pt_has_session_variable (parser, statement);
      /* With the plan cache off, a statement that can be prepared runs its compilation too, as with the cache on:
       * the tree is typed and rewritten already, and typing it again with the values bound gives other results. A
       * query runs a copy, because the generation of its XASL changes the tree. CREATE TABLE ... AS SELECT compiles
       * its SELECT again by itself and runs the tree. The other statements evaluate the bound values. */
      const bool cache_off = prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_ENTRIES) <= 0
	&& statement->flag.cannot_prepare == 0;
      const bool runs_copy = cache_off && db_is_plan_statement (statement);
      const bool runs_tree = signature_compiled || (cache_off && statement->node_type == PT_CREATE_ENTITY);
      if ((runs_copy || parser->host_var_count > 0 || parser->auto_param_count > 0) && !runs_tree)
	{
	  /* In this case, pt_bind_values_to_hostvars() will change PT_HOST_VAR node. Must duplicate the statement and
	   * execute with the new one and free the copied one before returning. CBRD-27976: its specs go back with it
	   * (parser_free_tree_with_specs ()); the ids mq_reset_ids_in_statement () gives them are held only in it. */
	  auto_param_count_before = parser->auto_param_count;
	  statement = parser_copy_tree_list (parser, statement);
	  statement = mq_reset_ids_in_statement (parser, statement);

	  /* The bound values may fold the WHERE of every operand of a set operation of the statement to false. Typing
	   * would then fold the set operation into a value, which is not the query the client prepared and which
	   * do_statement () cannot execute: marked, it folds into one of its empty operands instead, which returns no
	   * row (pt_check_union_is_foldable ()). A copy that failed is reported below. */
	  if (statement != NULL && !runs_copy)
	    {
	      pt_mark_statement_stay_queries (parser, statement);
	    }

	  sc_info.top_node = statement;
	  sc_info.donot_fold = false;

	  if (statement == NULL
	      || (!runs_copy
		  && (!(statement = pt_bind_values_to_hostvars (parser, statement))
		      || !(statement = pt_resolve_names (parser, statement, &sc_info))
		      || !(statement = pt_semantic_type (parser, statement, &sc_info)))))
	    {
	      /* something wrong */
	      if (er_errid () == NO_ERROR)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DO_UNKNOWN_HOSTVAR_TYPE, 0);
		}
	      if (pt_has_error (parser))
		{
		  pt_report_to_ersys_with_statement (parser, PT_SYNTAX, statement);
		  pt_reset_error (parser);
		}
	      if (statement != session->statements[stmt_ndx])
		{
		  parser_free_tree_with_specs (parser, statement);
		  db_drop_auto_params (parser, auto_param_count_before);
		}
	      assert (er_errid () != NO_ERROR);
	      return er_errid ();
	    }

	  /* pt_resolve_names () above clears parser->sys_datetime, parser->sys_epochtime when the statement needs
	   * datetime default expressions (see fill_in_insert_default_function_arguments), discarding the server time
	   * already fetched at the beginning of this function. Restore it so that do_statement () does not evaluate
	   * default expressions with a null system datetime. */
	  if (statement->flag.si_datetime)
	    {
	      err = db_ensure_server_info (parser, SI_SYS_DATETIME);
	      if (err != NO_ERROR)
		{
		  if (statement != session->statements[stmt_ndx])
		    {
		      parser_free_tree_with_specs (parser, statement);
		      db_drop_auto_params (parser, auto_param_count_before);
		    }
		  return err;
		}
	    }
	}

      err = db_do_statement_with_savepoint (parser, statement, do_statement);
    }

  do_Trigger_involved = false;
  if (err < 0)
    {
      /* Do not override original error id with */
      if (er_errid () == NO_ERROR && pt_has_error (parser) && err != ER_QPROC_INVALID_XASLNODE)
	{
	  pt_report_to_ersys_with_statement (parser, PT_EXECUTION, statement);
	  err = er_errid ();
	}
      /* free the allocated list_id area before leaving */
      pt_free_query_etc_area (parser, statement);
    }

  /* so now, the statement is executed */
  session->stage[stmt_ndx] = StatementExecutedStage;
  session->stmt_cache_taken = false;

  /* execution succeeded, maybe. process result of the query */
  if (result && !(err < 0))
    {
      qres = NULL;

      if (statement->flag.clt_cache_reusable)
	{
	  qres = pt_make_cache_hit_result_descriptor ();
	  if (qres == NULL)
	    {
	      assert (er_errid () != NO_ERROR);
	      err = er_errid ();
	    }
	}
      else
	{
	  CUBRID_STMT_TYPE stmt_type = pt_node_to_cmd_type (statement);
	  switch (stmt_type)
	    {
	    case CUBRID_STMT_SELECT:
	    case CUBRID_STMT_EXECUTE_PREPARE:
	      /* Check whether pt_new_query_result_descriptor() fails. Similar tests are required for
	       * CUBRID_STMT_INSERT and CUBRID_STMT_CALL cases. */
	      qres = pt_new_query_result_descriptor (parser, statement);
	      if (qres)
		{
		  /* get number of rows as result */
		  err = db_query_tuple_count (qres);
		  qres->query_type = db_cp_query_type (session->type_list[stmt_ndx], false);
		  qres->res.s.stmt_id = stmt_ndx;
		}
	      else
		{
		  assert (er_errid () != NO_ERROR);
		  err = er_errid ();
		}
	      break;

	    case CUBRID_STMT_DO:
	      pt_free_query_etc_area (parser, statement);
	      break;

	    case CUBRID_STMT_GET_ISO_LVL:
	    case CUBRID_STMT_GET_TIMEOUT:
	    case CUBRID_STMT_GET_OPT_LVL:
	    case CUBRID_STMT_GET_TRIGGER:
	    case CUBRID_STMT_EVALUATE:
	    case CUBRID_STMT_CALL:
	    case CUBRID_STMT_INSERT:
	    case CUBRID_STMT_GET_STATS:
	      /* csql (in csql.c) may throw away any non-null *result, but we create a DB_QUERY_RESULT structure anyway
	       * for other callers of db_execute that use the *result like esql_cli.c */
	      if (pt_is_server_insert_with_generated_keys (parser, statement))
		{
		  qres = pt_new_query_result_descriptor (parser, statement);
		  if (qres)
		    {
		      /* get number of rows as result */
		      qres->query_type = db_cp_query_type (session->type_list[stmt_ndx], false);
		      qres->res.s.stmt_id = stmt_ndx;
		    }
		  else
		    {
		      assert (er_errid () != NO_ERROR);
		      err = er_errid ();
		      /* no result will end the query */
		      pt_end_query (parser, NULL_QUERY_ID);
		    }
		  break;
		}

	      if (stmt_type == CUBRID_STMT_INSERT
		  && (statement->info.insert.server_allowed == SERVER_INSERT_IS_ALLOWED))
		{
		  val = db_value_create ();
		  if (val == NULL)
		    {
		      assert (er_errid () != NO_ERROR);
		      err = er_errid ();
		      break;
		    }
		  db_make_object (val, NULL);
		}
	      else
		{
		  val = (DB_VALUE *) pt_node_etc (statement);
		}

	      if (val)
		{
		  /* got a result, so use it */
		  qres = db_get_db_value_query_result (val);
		  if (qres)
		    {
		      /* get number of rows as result */
		      int row_count = err;
		      err = db_query_tuple_count (qres);
		      /* We have a special case for REPLACE INTO: pt_node_etc (statement) holds only the inserted row
		       * but we might have done a delete before. For this case, if err>row_count we will not change the
		       * row count */
		      if (stmt_type == CUBRID_STMT_INSERT)
			{
			  if ((DB_VALUE_DOMAIN_TYPE (val) == DB_TYPE_OBJECT && DB_IS_NULL (val))
			      || (statement->info.insert.do_replace && row_count > err))
			    {
			      err = row_count;
			    }
			}
		    }
		  else
		    {
		      assert (er_errid () != NO_ERROR);
		      err = er_errid ();
		    }

		  /* db_get_db_value_query_result copied val, so free val */
		  db_value_free (val);
		  pt_null_etc (statement);
		}
	      else
		{
		  /* avoid changing err. it should have been meaningfully set. if err = 0, uci_static will set SQLCA to
		   * SQL_NOTFOUND! */
		}
	      break;

	    default:
	      break;
	    }			/* switch (pt_node_to_cmd_type()) */

	}			/* else */

      *result = qres;
    }				/* if (result) */

  /* Do not override original error id with */
  /* last error checking */
  if (er_errid () == NO_ERROR && pt_has_error (parser) && err != ER_QPROC_INVALID_XASLNODE)
    {
      pt_report_to_ersys_with_statement (parser, PT_EXECUTION, statement);
      err = er_errid ();
    }

  /* reset the parser values; a statement without the mark can have fetched the clock for an ON UPDATE column */
  db_make_null (&parser->sys_datetime);
  db_make_null (&parser->sys_epochtime);
  if (statement->flag.si_tran_id)
    {
      db_make_null (&parser->local_transaction_id);
    }

  update_execution_values (parser, err, pt_node_to_cmd_type (statement));

  /* free if the statement was duplicated for host variable binding */
  if (statement != session->statements[stmt_ndx])
    {
      parser_free_tree_with_specs (parser, statement);
      db_drop_auto_params (parser, auto_param_count_before);
    }

  return err;
}

/*
 * db_execute_and_keep_statement_local () - db_execute_and_keep_statement_local_internal (), after which the closed
 *					    queries that the cached subqueries of the statement held go with the next
 *					    request (qmgr_hold_closed_queries ())
 */
static int
db_execute_and_keep_statement_local (DB_SESSION * session, int stmt_ndx, DB_QUERY_RESULT ** result)
{
  bool held = qmgr_closed_queries_held ();
  int err = db_execute_and_keep_statement_local_internal (session, stmt_ndx, result);

  qmgr_hold_closed_queries (held);
  return err;
}

static void
update_execution_values (PARSER_CONTEXT * parser, int result, CUBRID_STMT_TYPE statement_type)
{
  if (result < 0)
    {
      parser->execution_values.row_count = -1;
    }
  else if (statement_type == CUBRID_STMT_UPDATE || statement_type == CUBRID_STMT_INSERT
	   || statement_type == CUBRID_STMT_DELETE)
    {
      parser->execution_values.row_count = result;
    }
  else
    {
      parser->execution_values.row_count = -1;
    }
  db_update_row_count_cache (parser->execution_values.row_count);
}

static void
copy_execution_values (EXECUTION_STATE_VALUES * source, EXECUTION_STATE_VALUES * destination)
{
  assert (destination != NULL && source != NULL);
  destination->row_count = source->row_count;
}

static int
values_list_to_values_array (PARSER_CONTEXT * parser, PT_NODE * values_list, DB_VALUE_ARRAY * values_array)
{
  DB_VALUE_ARRAY values;
  PT_NODE *current_value = values_list;
  int i = 0;
  int err = NO_ERROR;

  values.size = 0;
  values.vals = NULL;

  if (parser == NULL || values_array == NULL || values_array->size != 0 || values_array->vals != NULL)
    {
      assert (false);
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      err = er_errid ();
      goto error_exit;
    }

  if (values_list == NULL)
    {
      return NO_ERROR;
    }
  while (current_value != NULL)
    {
      values.size++;
      current_value = current_value->next;
    }

  values.vals = (DB_VALUE *) malloc (values.size * sizeof (DB_VALUE));
  if (values.vals == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, values.size * sizeof (DB_VALUE));
      err = er_errid ();
      goto error_exit;
    }

  for (i = 0; i < values.size; ++i)
    {
      db_make_null (&values.vals[i]);
    }
  for (current_value = values_list, i = 0; current_value != NULL; current_value = current_value->next, ++i)
    {
      if (current_value->node_type == PT_EXPR && current_value->info.expr.op == PT_EVALUATE_VARIABLE)
	{
	  /* this is a session variable */
	  DB_VALUE val;
	  DB_VALUE *name;

	  assert (current_value->info.expr.arg1->node_type == PT_VALUE);

	  name = pt_value_to_db (parser, current_value->info.expr.arg1);
	  db_make_null (&val);
	  if (db_get_variable (name, &val) != NO_ERROR)
	    {
	      assert (er_errid () != NO_ERROR);
	      err = er_errid ();
	      goto error_exit;
	    }
	  err = pr_clone_value (&val, &values.vals[i]);
	  pr_clear_value (&val);
	}
      else
	{
	  DB_VALUE *db_val = NULL;

	  db_val = pt_value_to_db (parser, current_value);
	  if (db_val == NULL)
	    {
	      if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
		{
		  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
		}
	      err = er_errid ();
	      goto error_exit;
	    }
	  err = pr_clone_value (db_val, &values.vals[i]);
	}
      if (err != NO_ERROR)
	{
	  goto error_exit;
	}
    }

  values_array->size = values.size;
  values_array->vals = values.vals;
  values.size = 0;
  values.vals = NULL;

  return err;

error_exit:

  if (values.vals != NULL)
    {
      db_value_clear_array (&values);
      free_and_init (values.vals);
      values.size = 0;
    }
  return err;
}

static int
set_prepare_info_into_list (DB_PREPARE_INFO * prepare_info, PT_NODE * statement)
{
  int length = 0;
  PT_NODE *name = NULL;

  assert (prepare_info->into_list == NULL);

  prepare_info->into_count = 0;

  if (pt_node_to_cmd_type (statement) != CUBRID_STMT_SELECT)
    {
      return NO_ERROR;
    }

  if (statement->info.query.into_list == NULL)
    {
      return NO_ERROR;
    }

  length = pt_length_of_list (statement->info.query.into_list);
  if (length == 0)
    {
      return NO_ERROR;
    }

  prepare_info->into_list = (char **) malloc (length * sizeof (char *));
  if (prepare_info->into_list == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, length * sizeof (char *));
      goto error;
    }
  name = statement->info.query.into_list;
  length = 0;
  while (name)
    {
      if (PT_IS_NAME_NODE (name))
	{
	  if (name->info.name.original == NULL)
	    {
	      prepare_info->into_list[length] = NULL;
	    }
	  else
	    {
	      char *into_name = (char *) malloc (strlen (name->info.name.original) + 1);
	      if (into_name == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			  (size_t) (strlen (name->info.name.original) + 1));
		  goto error;
		}
	      memcpy (into_name, name->info.name.original, strlen (name->info.name.original));
	      into_name[strlen (name->info.name.original)] = 0;
	      prepare_info->into_list[length] = into_name;
	    }
	}
      else
	{
	  prepare_info->into_list[length] = NULL;
	}
      length++;
      name = name->next;
    }

  prepare_info->into_count = length;
  return NO_ERROR;

error:
  if (prepare_info->into_list != NULL)
    {
      int i = 0;
      for (i = 0; i < length; i++)
	{
	  if (prepare_info->into_list[i] != NULL)
	    {
	      free_and_init (prepare_info->into_list[i]);
	    }
	}
      free_and_init (prepare_info->into_list);
    }
  return ER_FAILED;
}

static PT_NODE *
char_array_to_name_list (PARSER_CONTEXT * parser, char **names, int length)
{
  PT_NODE *name = NULL;
  PT_NODE *list = NULL;
  int i;

  for (i = 0; i < length; i++)
    {
      name = pt_name (parser, names[i]);
      list = parser_append_node (name, list);
    }

  return list;
}

static DB_PREPARE_SUBQUERY_INFO *
set_prepare_subquery_info (PT_NODE * query, DB_PREPARE_SUBQUERY_INFO * info, int num_query)
{
  int i, q = num_query;

  if (num_query % 4 == 0)	/* need to realloc subquery info every 4 */
    {
      int alloc_size = sizeof (DB_PREPARE_SUBQUERY_INFO) * (num_query / 4 + 1) * 4;

      DB_PREPARE_SUBQUERY_INFO *alloc = (DB_PREPARE_SUBQUERY_INFO *) realloc (info, alloc_size);

      if (alloc == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, alloc_size);
	  goto err_exit;
	}

      info = alloc;
    }

  XASL_ID_COPY (&info[q].xasl_id, query->xasl_id);
  info[q].host_var_count = query->sub_host_var_count;
  info[q].host_var_index = NULL;

  if (query->sub_host_var_count > 0)
    {
      info[q].host_var_index = (int *) malloc (sizeof (int) * query->sub_host_var_count);
      if (info[q].host_var_index == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  sizeof (int) * query->sub_host_var_count);
	  goto err_exit;
	}

      memcpy (info[q].host_var_index, query->sub_host_var_index, query->sub_host_var_count * sizeof (int));
    }

  return info;

err_exit:
  if (info != NULL)
    {
      for (i = 0; i < num_query; i++)
	{
	  if (info[i].host_var_index)
	    {
	      free (info[i].host_var_index);
	    }
	}
      free (info);
    }

  return NULL;
}

static PT_NODE *
do_process_prepare_subquery_pre (PARSER_CONTEXT * parser, PT_NODE * stmt, void *arg, int *continue_walk)
{
  DB_PREPARE_INFO *prepare_info;

  *continue_walk = PT_CONTINUE_WALK;

  if (!PT_IS_QUERY_NODE_TYPE (stmt->node_type))
    {
      return stmt;
    }

  *continue_walk = PT_CONTINUE_WALK;

  prepare_info = (DB_PREPARE_INFO *) arg;

  if (stmt->node_type == PT_SELECT && stmt->xasl_id != NULL && stmt->info.query.flag.subquery_cached)
    {
      prepare_info->subquery_info =
	set_prepare_subquery_info (stmt, prepare_info->subquery_info, prepare_info->subquery_num);
      if (prepare_info->subquery_info == NULL)
	{
	  *continue_walk = PT_STOP_WALK;
	  return stmt;
	}

      prepare_info->subquery_num++;
    }

  return stmt;
}

/*
 * do_process_prepare_statement () - execute a 'PREPARE STMT FROM ...'
 *				     statement
 * return:   error code or NO_ERROR
 * session (in)	  : client session for this statement
 * statement (in) : the statement
 */
static int
do_process_prepare_statement (DB_SESSION * session, PT_NODE * statement)
{
  DB_PREPARE_INFO prepare_info;
  DB_SESSION *prepared_session = NULL;
  int prepared_statement_ndx = 0;
  PT_NODE *prepared_stmt = NULL;
  const char *const name = statement->info.prepare.name->info.name.original;
  const char *const statement_literal = (char *) statement->info.prepare.statement->info.value.data_value.str->bytes;
  int err = NO_ERROR;
  char *stmt_info = NULL;
  int i, info_len = 0;
  assert (statement->node_type == PT_PREPARE_STATEMENT);
  db_init_prepare_info (&prepare_info);

  /* re-PREPARE of the same name invalidates the tree kept for bind-sensitive replans */
  db_prepared_tree_remove (name);

  prepared_session = db_open_buffer_local (statement_literal);
  if (prepared_session == NULL)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
      goto cleanup;
    }

  /* we need to copy all the relevant settings */
  prepared_session->include_oid = session->include_oid;

  prepared_statement_ndx = db_compile_statement_local (prepared_session);
  if (prepared_statement_ndx < 0)
    {
      err = prepared_statement_ndx;
      goto cleanup;
    }

  err = db_check_single_query (prepared_session);
  if (err != NO_ERROR)
    {
      err = ER_IT_MULTIPLE_STATEMENT;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_MULTIPLE_STATEMENT, 0);
      goto cleanup;
    }

  assert (prepared_statement_ndx == 1);
  assert (prepared_session->dimension == 1);
  assert (prepared_session->statements[0] != NULL);

  prepared_stmt = prepared_session->statements[0];

  if (!is_allowed_as_prepared_statement (prepared_stmt))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_IS_DISALLOWED_AS_PREPARED, 0);
      err = ER_FAILED;
      goto cleanup;
    }

  if (prepared_session->parser->host_var_count > 0 && !is_allowed_as_prepared_statement_with_hv (prepared_stmt))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CANNOT_PREPARE_WITH_HOST_VAR, 1,
	      pt_show_node_type (prepared_session->statements[0]));
      err = ER_FAILED;
      goto cleanup;
    }

  /* set statement literal */
  prepare_info.statement = (char *) statement_literal;
  /* set columns */
  prepare_info.columns = prepared_session->type_list[0];
  /* set statement type */
  prepare_info.stmt_type = pt_node_to_cmd_type (prepared_stmt);
  /* set host variables */
  prepare_info.host_variables.size =
    prepared_session->parser->host_var_count + prepared_session->parser->auto_param_count;
  prepare_info.host_variables.vals = prepared_session->parser->host_variables;
  prepare_info.host_var_expected_domains = prepared_session->parser->host_var_expected_domains;
  prepare_info.host_var_derived_from = prepared_session->parser->host_var_derived_from;
  prepare_info.host_var_derived_pads = prepared_session->parser->host_var_derived_pads;
  prepare_info.host_var_derived_count = prepared_session->parser->host_var_derived_count;
  prepare_info.host_var_format_classes = prepared_session->parser->host_var_format_classes;
  /* set autoparam count */
  prepare_info.auto_param_count = prepared_session->parser->auto_param_count;
  /* set recompile */
  prepare_info.recompile = prepared_stmt->flag.recompile;

  if (prepare_info.stmt_type == CUBRID_STMT_SELECT)
    {
      /* set OIDs included */
      prepare_info.oids_included = prepared_stmt->info.query.oids_included;

      /* set result cache */
      prepare_info.do_cache = prepared_stmt->info.query.flag.do_cache;

      /* set click counter */
      prepare_info.is_click_counter = prepared_stmt->flag.is_click_counter;
    }
  else if (prepared_stmt->node_type == PT_METHOD_CALL)
    {
      /* set method call with a target */
      prepare_info.is_method_on_target = (prepared_stmt->info.method_call.on_call_target != NULL);
    }

  err = set_prepare_info_into_list (&prepare_info, prepared_stmt);
  if (err != NO_ERROR)
    {
      goto cleanup;
    }

  parser_walk_tree (prepared_session->parser, prepared_stmt, do_process_prepare_subquery_pre, &prepare_info, NULL,
		    NULL);
  /* a warning left by the compilation is not a failure of the walk: e.g. name resolution leaves ER_OBJ_NO_COMPONENTS
   * for a class without subclasses (ALL class), and a statement folded to false does not go on to clear it */
  if ((err = er_errid_if_has_error ()) != NO_ERROR)
    {
      goto cleanup;
    }

  err = db_pack_prepare_info (&prepare_info, &stmt_info);
  if (err < 0)
    {
      goto cleanup;
    }

  info_len = err;

  {
    /* CBRD-27351: a SELECT's XASL is cached under its hash text, which may carry the share key
     * (do_append_share_key ()); EXECUTE looks the plan up by the text registered here. CBRD-29555: a statement that
     * cannot be prepared has no plan in the cache, and its text may lack a value (a long string is not printed), so
     * it can be the text of another statement: it is registered without one, and each EXECUTE compiles it */
    const char *key_text = NULL;

    if (!prepared_stmt->flag.cannot_prepare)
      {
	key_text = prepared_session->parser->context.sql_hash_text;
	if (key_text == NULL)
	  {
	    key_text = prepared_stmt->alias_print;
	  }
      }

    err = csession_create_prepared_statement (name, key_text, stmt_info, info_len);
  }

cleanup:
  if (err < 0 && name != NULL)
    {
      /* clear the previously cached one with the same name if exists */
      er_stack_push ();
      csession_delete_prepared_statement (name);
      er_stack_pop ();
    }

  if (stmt_info != NULL)
    {
      free_and_init (stmt_info);
    }

  if (prepared_session)
    {
      db_close_session_local (prepared_session);
    }

  if (prepare_info.into_list != NULL)
    {
      for (i = 0; i < prepare_info.into_count; i++)
	{
	  free_and_init (prepare_info.into_list[i]);
	}
      free_and_init (prepare_info.into_list);
    }

  if (prepare_info.subquery_info != NULL)
    {
      for (i = 0; i < prepare_info.subquery_num; i++)
	{
	  free_and_init (prepare_info.subquery_info[i].host_var_index);
	}
      free_and_init (prepare_info.subquery_info);
    }

  return err;
}

/*
 * do_get_prepared_statement_info () - get prepared statement information
 * return : error code or NO_ERROR
 * session (in) : client session context
 * stmt_idx (in) : statement index
 */
static int
do_get_prepared_statement_info (DB_SESSION * session, int stmt_idx, int *subquery_num,
				DB_PREPARE_SUBQUERY_INFO ** subquery_info)
{
  const char *name = NULL;
  char *stmt_info = NULL;
  XASL_ID xasl_id;
  int err = NO_ERROR, i = 0;
  DB_VALUE *hv = NULL;
  PT_NODE *statement = session->statements[stmt_idx];
  PARSER_CONTEXT *parser = session->parser;
  DB_PREPARE_INFO prepare_info;
  DB_QUERY_TYPE *col = NULL;
  XASL_NODE_HEADER xasl_header;

  assert (pt_node_to_cmd_type (statement) == CUBRID_STMT_EXECUTE_PREPARE);
  db_init_prepare_info (&prepare_info);

  assert (subquery_num != NULL && subquery_info != NULL);

  *subquery_num = 0;
  *subquery_info = NULL;

  name = statement->info.execute.name->info.name.original;
  err = csession_get_prepared_statement (name, &xasl_id, &stmt_info, &xasl_header);
  if (err != NO_ERROR)
    {
      return err;
    }

  err = db_unpack_prepare_info (&prepare_info, stmt_info);
  if (err != NO_ERROR)
    {
      goto cleanup;
    }

  *subquery_num = prepare_info.subquery_num;
  *subquery_info = prepare_info.subquery_info;

  statement->info.execute.column_count = 0;
  col = prepare_info.columns;
  while (col)
    {
      statement->info.execute.column_count++;
      col = col->next;
    }

  /* set session type list */
  session->type_list[stmt_idx] = prepare_info.columns;

  statement->info.execute.into_list =
    char_array_to_name_list (session->parser, prepare_info.into_list, prepare_info.into_count);

  statement->info.execute.stmt_type = prepare_info.stmt_type;

  /* set query */
  statement->info.execute.query = pt_make_string_value (parser, prepare_info.statement);
  if (statement->info.execute.query == NULL)
    {
      PT_INTERNAL_ERROR (parser, "allocate new node");
    }
  statement->info.execute.recompile = prepare_info.recompile;
  statement->info.execute.do_cache = prepare_info.do_cache;
  statement->info.execute.oids_included = prepare_info.oids_included;
  statement->info.execute.is_click_counter = prepare_info.is_click_counter;
  statement->info.execute.is_method_on_target = prepare_info.is_method_on_target;

  XASL_ID_COPY (&statement->info.execute.xasl_id, &xasl_id);
  statement->info.execute.plan_at_execute = prepare_info.stmt_type == CUBRID_STMT_SELECT && XASL_ID_IS_NULL (&xasl_id);

  /* restore host variables used by this statement */
  for (i = 0, hv = parser->host_variables; i < parser->host_var_count + parser->auto_param_count; i++, hv++)
    {
      pr_clear_value (hv);
    }

  if (parser->host_variables)
    {
      free_and_init (parser->host_variables);
    }

  if (parser->host_var_expected_domains)
    {
      free_and_init (parser->host_var_expected_domains);
    }
  if (parser->host_var_compiled_domains)
    {
      free_and_init (parser->host_var_compiled_domains);
    }
  if (parser->host_var_format_classes)
    {
      free_and_init (parser->host_var_format_classes);
    }
  if (parser->host_var_elt_indexes)
    {
      free_and_init (parser->host_var_elt_indexes);
    }
  if (parser->host_var_derived_from)
    {
      free_and_init (parser->host_var_derived_from);
    }
  if (parser->host_var_derived_pads)
    {
      free_and_init (parser->host_var_derived_pads);
    }

  parser->auto_param_count = 0;
  parser->host_var_count = 0;

  parser->auto_param_count = prepare_info.auto_param_count;
  parser->host_variables = prepare_info.host_variables.vals;
  parser->host_var_expected_domains = prepare_info.host_var_expected_domains;
  parser->host_var_derived_from = prepare_info.host_var_derived_from;
  parser->host_var_derived_pads = prepare_info.host_var_derived_pads;
  parser->host_var_derived_count = prepare_info.host_var_derived_count;
  /* an AGNOSTIC position (a NULL there cannot change the answer) binds only whether its value is NULL */
  parser->host_var_format_classes = prepare_info.host_var_format_classes;
  parser->host_var_count = prepare_info.host_variables.size - prepare_info.auto_param_count;

  /* CBRD-27583: the bind fills the derived positions from the user values too (pt_set_host_variables) */
  err = do_set_user_host_variables (session, statement->info.execute.using_list);
  if (err != NO_ERROR)
    {
      goto cleanup;
    }

  parser->host_var_count += prepare_info.auto_param_count;
  parser->auto_param_count = 0;
  parser->host_var_derived_count = 0;
  if (parser->host_var_derived_from)
    {
      free_and_init (parser->host_var_derived_from);
    }
  if (parser->host_var_derived_pads)
    {
      free_and_init (parser->host_var_derived_pads);
    }
  parser->flag.set_host_var = 1;

  /* Like optimization check: if host-variables were used in LIKE conditions, check if query needs to be recompiled
   * to remove LIKE conditions.
   * Multi range optimization check: if host-variables were used (not auto-parameterized), the orderby_num () limit may
   * change and invalidate or validate multi range optimization. Check if query needs to be recompiled. */
  if (!XASL_ID_IS_NULL (&xasl_id)	/* xasl_id should not be null */
      && !statement->info.execute.recompile	/* recompile is already planned */
      && (prepare_info.host_variables.size > prepare_info.auto_param_count))
    {
      if (xasl_header.xasl_flag & LIKE_RECOMPILE_CANDIDATE && prm_get_bool_value (PRM_ID_HOSTVAR_PEEKING))
	{
	  if (db_check_where_need_recompile (parser, statement, xasl_header.xasl_flag))
	    {
	      /* the point of this recompile is a plan adapted to the bound values */
	      statement->info.execute.bind_before_compile = 1;
	      XASL_ID_SET_NULL (&statement->info.execute.xasl_id);
	    }
	}

      /* query has to be multi range opt candidate */
      if (xasl_header.xasl_flag & XASL_LIMIT_OPT_FLAGS)
	{
	  if (db_check_limit_need_recompile (parser, statement, xasl_header.xasl_flag))
	    {
	      /* need recompile, set XASL_ID to NULL; the replacement plan must see the
	       * bound limit values -- that is what the MRO / SORT-LIMIT check is for */
	      statement->info.execute.bind_before_compile = 1;
	      XASL_ID_SET_NULL (&statement->info.execute.xasl_id);
	    }
	}

      if (xasl_header.xasl_flag & HV_PRED_PLAN_UNPEEKED)
	{
	  /* the cached plan was chosen with unbound host-variable predicate markers (at
	   * PREPARE). Null the XASL_ID so this first execution takes the recompile path and
	   * fixes the plan under the actual bind values; the regenerated plan does not carry
	   * the flag, and its post-transform tree is kept, so later executions reuse the
	   * fixed plan (plan_cache_bind_sensitivity / BIND_SENSITIVE then control only
	   * whether a later bucket change replans again). Unconditional like the
	   * driver-neutral first peek in do_prepare_select () -- same SQL, same first
	   * execution behavior on every driver. */
	  XASL_ID_SET_NULL (&statement->info.execute.xasl_id);
	}
      else if ((xasl_header.xasl_flag & BIND_WATCH_CANDIDATE)
	       && prm_get_integer_value (PRM_ID_PLAN_CACHE_BIND_VARIANTS) > 0)
	{
	  /* a target of the plan variants whose base plan was compiled under bound values (by a
	   * session with plan_cache_bind_variants=0, whose first execution fixed it): the cached
	   * XASL_ID alone would run that plan for every value. Take the same path as above, whose
	   * first execution chooses the variant and keeps the tree for the next ones. */
	  XASL_ID_SET_NULL (&statement->info.execute.xasl_id);
	}
    }

cleanup:
  if (err != NO_ERROR && prepare_info.subquery_info != NULL)
    {
      for (i = 0; i < prepare_info.subquery_num; i++)
	{
	  if (prepare_info.subquery_info[i].host_var_index != NULL)
	    {
	      free_and_init (prepare_info.subquery_info[i].host_var_index);
	    }
	}

      free_and_init (prepare_info.subquery_info);

      *subquery_num = 0;
      *subquery_info = NULL;
    }

  if (stmt_info != NULL)
    {
      free_and_init (stmt_info);
    }
  if (prepare_info.statement != NULL)
    {
      free_and_init (prepare_info.statement);
    }
  if (prepare_info.into_list != NULL)
    {
      for (i = 0; i < prepare_info.into_count; i++)
	{
	  if (prepare_info.into_list[i] != NULL)
	    {
	      free_and_init (prepare_info.into_list[i]);
	    }
	}
      free_and_init (prepare_info.into_list);
    }
  return err;
}

/*
 * do_cast_host_variables_to_expected_domain () - After compilation phase,
 *						  cast all host variables to
 *						  their expected domains
 *
 * return	: error code
 * session (in) : db_session
 */
static int
do_cast_host_variables_to_expected_domain (DB_SESSION * session)
{
  int hv_count = session->parser->host_var_count;
  DB_VALUE *host_vars = session->parser->host_variables;
  TP_DOMAIN **expected_domains = session->parser->host_var_expected_domains;
  DB_VALUE *hv = NULL;
  TP_DOMAIN *hv_dom = NULL;
  TP_DOMAIN_STATUS status;
  int i = 0;

  /* CBRD-27583: the derived positions a compilation made after the values were bound take their user value before
   * it is cast for its own position */
  for (i = hv_count; i < hv_count + session->parser->auto_param_count; i++)
    {
      if (pt_is_derived_host_var (session->parser, i) && DB_IS_NULL (&host_vars[i])
	  && pt_set_derived_host_variable (session->parser, i,
					   &host_vars[session->parser->host_var_derived_from[i]]) != NO_ERROR)
	{
	  pt_report_to_ersys (session->parser, PT_EXECUTION);
	  pt_reset_error (session->parser);
	  return ER_PT_EXECUTE;
	}
    }

  for (i = 0; i < hv_count; i++)
    {
      DB_TYPE typ;
      DB_VALUE char_cast;
      bool keep_varchar;

      hv = &host_vars[i];
      typ = db_value_type (hv);
      hv_dom = expected_domains[i];
      if (TP_DOMAIN_TYPE (hv_dom) == DB_TYPE_UNKNOWN || hv_dom->type->id == DB_TYPE_ENUMERATION)
	{
	  /* skip casting enum and unknown type values */
	  continue;
	}
      /* a VARCHAR value bound to a CHAR(n) host variable keeps its original value once the cast
       * accepts it, as pt_set_host_variables does; re-initializing the cast value's domain here left a NULL. */
      keep_varchar = TP_IS_CHAR_TYPE (hv_dom->type->id) && hv_dom->type->id != typ && typ == DB_TYPE_VARCHAR
	&& !pt_host_var_is_assignment (session->parser, i);
      db_make_null (&char_cast);
      status = tp_value_cast_preserve_domain (hv, keep_varchar ? &char_cast : hv, hv_dom, false, true);
      if (status != DOMAIN_COMPATIBLE)
	{
	  const char *target = pt_type_enum_to_db_domain_name (pt_db_to_type_enum (TP_DOMAIN_TYPE (hv_dom)));
	  pr_clear_value (&char_cast);
	  pt_host_var_coerce_error (session->parser, NULL, status, TP_DOMAIN_TYPE (hv_dom), i, typ, target);
	  pt_report_to_ersys (session->parser, PT_EXECUTION);
	  pt_reset_error (session->parser);
	  return ER_PT_EXECUTE;
	}
      pr_clear_value (&char_cast);
    }

  session->parser->flag.set_host_var = 1;

  return NO_ERROR;
}

/*
 * db_bind_value_types () - CBRD-27583: bind the TYPES of an execution's values, not the values: each host variable
 *   becomes a NULL that carries the value's type header (type, precision, scale, codeset, collation), a NULL the
 *   driver sent without a type a plain NULL. The compilation of their bind type signature reads the types; the code
 *   the set_host_var flag does not guard reads NULLs and bakes no value into a plan the cache keys by type.
 */
static void
db_bind_value_types (PARSER_CONTEXT * parser, int count, const DB_VALUE * values)
{
  for (int i = 0; i < parser->host_var_count && i < count; i++)
    {
      const DB_VALUE *val = &values[i];
      DB_VALUE *hv = &parser->host_variables[i];
      const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (val);
      pr_clear_value (hv);
      if (type == DB_TYPE_NULL)
	{
	  db_make_null (hv);
	  continue;
	}
      /* a fixed BIT compiles as the floating BIT (pt_host_var_value_domain) */
      db_value_domain_init (hv, type, type == DB_TYPE_BIT ? TP_FLOATING_PRECISION_VALUE : DB_VALUE_PRECISION (val),
			    DB_VALUE_SCALE (val));
      if (TP_IS_CHAR_TYPE (type))
	{
	  db_string_put_cs_and_collation (hv, db_get_string_codeset (val), db_get_string_collation (val));
	}
    }
}

/*
 * db_show_limit_host_var () - give a host variable of a LIMIT its value (db_show_limit_values)
 */
static PT_NODE *
db_show_limit_host_var (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  const DB_VALUE_ARRAY *values = (const DB_VALUE_ARRAY *) arg;

  if (node->node_type == PT_HOST_VAR && node->info.host_var.var_type == PT_HOST_IN
      && node->info.host_var.index >= 0 && node->info.host_var.index < parser->host_var_count
      && node->info.host_var.index < values->size)
    {
      DB_VALUE *hv = &parser->host_variables[node->info.host_var.index];

      pr_clear_value (hv);
      (void) pr_clone_value (&values->vals[node->info.host_var.index], hv);
    }
  return node;
}

/*
 * db_show_limit_values () - CBRD-27583: the compilation of a bind type signature sees the values of the host
 *   variables in the statement's LIMIT or ORDERBY_NUM () bound: the MRO and SORT-LIMIT choices read them
 *   (pt_get_query_limit_value), and each later EXECUTE of the kept tree checks its own values against them
 *   (do_reexecute_prepared_statement_from_kept_tree). A subquery's LIMIT, which that check does not read, stays unseen.
 */
static void
db_show_limit_values (PARSER_CONTEXT * parser, PT_NODE * statement, DB_VALUE_ARRAY * values)
{
  if (statement != NULL && PT_IS_QUERY (statement))
    {
      (void) parser_walk_tree (parser, statement->info.query.limit, db_show_limit_host_var, values, NULL, NULL);
      (void) parser_walk_tree (parser, statement->info.query.orderby_for, db_show_limit_host_var, values, NULL, NULL);
    }
}

/*
 * do_set_user_host_variable_types () - CBRD-27583: bind the TYPES of the USING values (db_bind_value_types), and
 *   the values of a LIMIT (db_show_limit_values)
 */
static int
do_set_user_host_variable_types (DB_SESSION * session, PT_NODE * using_list)
{
  PARSER_CONTEXT *parser = session->parser;
  DB_VALUE_ARRAY values_array;
  int err = NO_ERROR;

  values_array.size = 0;
  values_array.vals = NULL;
  if (values_list_to_values_array (parser, using_list, &values_array) != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }
  if (parser->host_var_count != values_array.size)
    {
      err = ER_IT_INCORRECT_HOSTVAR_COUNT;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, values_array.size, parser->host_var_count);
    }
  else
    {
      err = db_begin_signature_compile (parser, values_array.size, values_array.vals);
      if (err == NO_ERROR)
	{
	  db_bind_value_types (parser, values_array.size, values_array.vals);
	  db_show_limit_values (parser, session->statements[0], &values_array);
	}
    }
  db_value_clear_array (&values_array);
  free_and_init (values_array.vals);
  return err;
}

/*
 * do_set_user_host_variables () - Set host variables values in parser from
 *				   using_list
 *
 * return	   : error code
 * session (in)	   : db_session
 * using_list (in) : list of db_values
 */
static int
do_set_user_host_variables (DB_SESSION * session, PT_NODE * using_list)
{
  DB_VALUE_ARRAY values_array;
  int err = NO_ERROR;

  values_array.size = 0;
  values_array.vals = NULL;

  if (values_list_to_values_array (session->parser, using_list, &values_array) != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  if (session->parser->host_var_count != values_array.size)
    {
      err = ER_IT_INCORRECT_HOSTVAR_COUNT;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, values_array.size, session->parser->host_var_count);
    }
  else
    {
      err = db_push_values (session, values_array.size, values_array.vals);
      if (err == NO_ERROR && session->kept_stmt_name != NULL && session->parser->flag.bind_signature_changed
	  && db_take_signature_plan (session, values_array.size, values_array.vals, false))
	{
	  /* CBRD-27583: a kept tree runs its compilation of these values' bind type signature, matched by the values
	   * themselves (the ones bound into the other signature's plan were cast into its domains) */
	  err = db_push_values (session, values_array.size, values_array.vals);
	  assert (err != NO_ERROR || !session->parser->flag.bind_signature_changed);
	}
    }

  db_value_clear_array (&values_array);
  free_and_init (values_array.vals);
  values_array.size = 0;

  return err;
}


/*
 * db_check_where_need_recompile () - Check if statement has to be recompiled
 *				      for where optimizations with supplied
 *				      where value
 *
 * return	  : true if recompile is needed, false otherwise
 * parser (in)	  : parser context for statement
 * statement (in) : execute prepare statement
 *
 */
static bool
db_check_where_need_recompile (PARSER_CONTEXT * parent_parser, PT_NODE * statement, int xasl_flag)
{
  DB_SESSION *session = NULL;
  PT_NODE *query = NULL;
  bool do_recompile = false;
  DB_VALUE *save_host_variables = NULL;
  TP_DOMAIN **save_host_var_expected_domains = NULL;
  int save_host_var_count, save_auto_param_count;

  if (statement->node_type != PT_EXECUTE_PREPARE)
    {
      /* statement must be execute prepare */
      return false;
    }
  if (statement->info.execute.stmt_type != CUBRID_STMT_SELECT)
    {
      return false;
    }

  assert (statement->info.execute.query->node_type == PT_VALUE);
  assert (statement->info.execute.query->type_enum == PT_TYPE_CHAR);

  session = db_open_buffer_local ((char *) statement->info.execute.query->info.value.data_value.str->bytes);
  if (session == NULL)
    {
      /* error opening session */
      return false;
    }

  if (session->dimension != 1)
    {
      /* need full recompile */
      do_recompile = true;
      goto exit;
    }
  query = session->statements[0];
  assert (PT_IS_QUERY (query));

  /* set host variable info */
  save_auto_param_count = session->parser->auto_param_count;
  save_host_var_count = session->parser->host_var_count;
  save_host_variables = session->parser->host_variables;
  save_host_var_expected_domains = session->parser->host_var_expected_domains;

  session->parser->host_variables = parent_parser->host_variables;
  session->parser->host_var_expected_domains = parent_parser->host_var_expected_domains;
  session->parser->host_var_count = parent_parser->host_var_count;
  session->parser->auto_param_count = parent_parser->auto_param_count;
  session->parser->flag.set_host_var = 1;

  if (pt_recompile_for_like_optimizations (session->parser, query, xasl_flag))
    {
      do_recompile = true;
    }

  /* restore host variable info */
  session->parser->host_variables = save_host_variables;
  session->parser->host_var_expected_domains = save_host_var_expected_domains;
  session->parser->auto_param_count = save_auto_param_count;
  session->parser->host_var_count = save_host_var_count;
  session->parser->flag.set_host_var = 0;

exit:
  /* clean up */
  if (session != NULL)
    {
      db_close_session (session);
    }
  return do_recompile;
}


/*
 * db_check_limit_need_recompile () - Check if statement has to be recompiled
 *				      for limit optimizations with supplied
 *				      limit value
 *
 * return	  : true if recompile is needed, false otherwise
 * parser (in)	  : parser context for statement
 * statement (in) : execute prepare statement
 * xasl_flag (in) : flag specifying limit optimizations used in XASL
 *
 * NOTE: This function attempts to evaluate superior limit for orderby_num ()
 *	 without doing a full statement recompile.
 */
static bool
db_check_limit_need_recompile (PARSER_CONTEXT * parent_parser, PT_NODE * statement, int xasl_flag)
{
  DB_SESSION *session = NULL;
  PT_NODE *query = NULL;
  bool do_recompile = false;
  DB_VALUE *save_host_variables = NULL;
  TP_DOMAIN **save_host_var_expected_domains = NULL;
  int save_host_var_count, save_auto_param_count;

  if (statement->node_type != PT_EXECUTE_PREPARE)
    {
      /* statement must be execute prepare */
      return false;
    }
  if (statement->info.execute.stmt_type != CUBRID_STMT_SELECT)
    {
      return false;
    }

  assert (statement->info.execute.query->node_type == PT_VALUE);
  assert (statement->info.execute.query->type_enum == PT_TYPE_CHAR);

  session = db_open_buffer_local ((char *) statement->info.execute.query->info.value.data_value.str->bytes);
  if (session == NULL)
    {
      /* error opening session */
      return false;
    }

  if (session->dimension != 1)
    {
      /* need full recompile */
      do_recompile = true;
      goto exit;
    }
  query = session->statements[0];
  assert (PT_IS_QUERY (query));

  /* set host variable info */
  save_auto_param_count = session->parser->auto_param_count;
  save_host_var_count = session->parser->host_var_count;
  save_host_variables = session->parser->host_variables;
  save_host_var_expected_domains = session->parser->host_var_expected_domains;

  session->parser->host_variables = parent_parser->host_variables;
  session->parser->host_var_expected_domains = parent_parser->host_var_expected_domains;
  session->parser->host_var_count = parent_parser->host_var_count;
  session->parser->auto_param_count = parent_parser->auto_param_count;
  session->parser->flag.set_host_var = 1;

  if (pt_recompile_for_limit_optimizations (session->parser, query, xasl_flag))
    {
      /* need recompile */
      do_recompile = true;
    }

  /* restore host variable info */
  session->parser->host_variables = save_host_variables;
  session->parser->host_var_expected_domains = save_host_var_expected_domains;
  session->parser->auto_param_count = save_auto_param_count;
  session->parser->host_var_count = save_host_var_count;
  session->parser->flag.set_host_var = 0;

exit:
  /* clean up */
  if (session != NULL)
    {
      db_close_session (session);
    }
  return do_recompile;
}

/*
 * do_replan_statement_with_bind_peek () - regenerate plan selection and XASL from an
 *   already-compiled statement with the CURRENT bind values in place, so the optimizer's
 *   histogram probes price the predicates with the actual values. Called for a host-variable
 *   predicate the histogram can use, and for a cached plan made for a LIMIT that the LIMIT of
 *   this execution does not allow, with or without a histogram (see the call sites).
 *   The values only price the plan: the host variables keep their compiled domains.
 * return : error code
 * parser (in)    : parser holding the compiled statement and the bound values
 * statement (in) : compiled statement to replan
 */
static PT_NODE *
db_reset_cte_xasl_pre (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  if (node != NULL && node->node_type == PT_CTE)
    {
      /* the previous generation's CTE proc must not be reused: with host variables
       * bound, parser_generate_xasl_post () asserts cte.xasl == NULL and regenerates */
      node->info.cte.xasl = NULL;
    }
  else if (node != NULL && node->node_type == PT_EXPR && node->info.expr.op == PT_QPRIOR)
    {
      /* the previous generation turned this PRIOR into QPRIOR and pointed it at its XASL, so turn it back */
      node->info.expr.op = PT_PRIOR;
      node->etc = NULL;
    }
  else if (node != NULL && PT_IS_QUERY (node) && node->info.query.flag.uncorr_hoisted)
    {
      /* the previous generation hoisted this uncorrelated subquery into an enclosing
       * aptr list and overwrote its correlation level (pt_uncorr_post ()). Restore the
       * level so this generation classifies the subquery as uncorrelated again --
       * otherwise it loses XASL_ZERO_CORR_LEVEL and with it its parallel-executable
       * status (check_parallel_subquery_possible ()) */
      node->info.query.correlation_level = 0;
      node->info.query.flag.uncorr_hoisted = 0;
    }
  if (node != NULL && node->node_type == PT_SELECT)
    {
      /* the previous generation's planner marked the parallel scan of its driving spec
       * (qo_apply_parallel_index_scan_threshold): this generation's plan decides again, the hints' marks stay */
      const PT_HINT_ENUM hint = node->info.query.q.select.hint;
      for (PT_NODE * from = node->info.query.q.select.from; from != NULL; from = from->next)
	{
	  if (!(hint & PT_HINT_NO_PARALLEL_SCAN))
	    {
	      from->info.spec.flag = (PT_SPEC_FLAG) (from->info.spec.flag & ~PT_SPEC_FLAG_NO_PARALLEL_SCAN);
	    }
	  if (!(hint & PT_HINT_PARALLEL))
	    {
	      from->info.spec.flag = (PT_SPEC_FLAG) (from->info.spec.flag & ~PT_SPEC_FLAG_PARALLEL_THREAD);
	    }
	}
    }
  return node;
}

static int
do_replan_statement_with_bind_peek (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  return do_replan_statement_internal (parser, statement, true);
}

/*
 * db_make_deferred_plan () - CBRD-28656: make the plan the prepare left to the first execution
 * return	  : error code
 * parser (in)	  : parser holding the statement and the bound values
 * statement (in) : a statement prepared without a plan (plan_deferred)
 *
 * Note: the one compilation of the statement's plan, so unlike a replan it prints the plan and queues its
 *	 trace as the prepare would have. It is not forced: the entry another session made since the prepare is
 *	 taken as a prepare takes it, and the entry made here is a new one, not the replacement of an entry others
 *	 are using. An entry found there may still be a plan made without values (a session that saw no
 *	 histogram yet made it): that one is replaced under the values as before.
 */
static int
db_make_deferred_plan (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  int err;
  DB_CLASS_MODIFICATION_STATUS cls_status;

  assert (statement->flag.plan_deferred && statement->xasl_id == NULL);

  /* the tree was made at the prepare: it holds only while its classes keep their schema, as a kept tree does */
  cls_status = pt_has_modified_kept_class (parser, statement);
  if (cls_status == DB_CLASS_MODIFIED)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_QPROC_INVALID_XASLNODE;
    }
  else if (cls_status == DB_CLASS_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  statement->flag.plan_deferred = 0;
  statement->flag.hv_pred_plan_unpeeked = 0;
  /* an execution that failed to make the plan left the marks of its generation on the tree, and its errors:
   * they are cleared as before any generation from a tree planned before (do_replan_statement_internal ()) */
  (void) parser_walk_tree (parser, statement, db_reset_cte_xasl_pre, NULL, NULL, NULL);
  er_clear ();
  pt_reset_error (parser);
  parser->query_id = NULL_QUERY_ID;

  err = do_prepare_statement (parser, statement);
  if (err != NO_ERROR)
    {
      if (statement->xasl_id == NULL)
	{
	  /* still without a plan: an execution of this statement tried again makes it, it does not run without one */
	  statement->flag.plan_deferred = 1;
	  statement->flag.hv_pred_plan_unpeeked = 1;
	}
      return err;
    }
  if (statement->flag.hv_pred_plan_unpeeked && statement->xasl_id != NULL && parser->flag.set_host_var)
    {
      err = do_replan_statement_with_bind_peek (parser, statement);
      statement->flag.hv_pred_plan_unpeeked = 0;
    }
  return err;
}

/*
 * db_plan_first_values () - the plan of a first execution whose values the bind watch said to plan under
 *   (BIND_WATCH_REPLAN)
 * return	  : error code
 * parser (in)	  : parser holding the statement and the bound values
 * statement (in) : statement being executed
 *
 * Note: a statement whose prepare made no plan gets its plan here, the one of these values (CBRD-28656). With
 *	 the hint, or with a plan in hand, the plan is replaced as before: the hint asks for the plan of this
 *	 session's values whatever the cache holds.
 */
static int
db_plan_first_values (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  if (statement->flag.plan_deferred && !db_is_bind_sensitive (statement))
    {
      return db_make_deferred_plan (parser, statement);
    }
  if (statement->flag.plan_deferred)
    {
      int err;

      /* with the hint: the plan of these values, replacing what the cache holds */
      statement->flag.plan_deferred = 0;
      err = do_replan_statement_with_bind_peek (parser, statement);
      if (err != NO_ERROR && statement->xasl_id == NULL)
	{
	  statement->flag.plan_deferred = 1;
	  statement->flag.hv_pred_plan_unpeeked = 1;
	}
      return err;
    }
  return do_replan_statement_with_bind_peek (parser, statement);
}

/*
 * do_replan_statement_internal () - regenerate plan selection and XASL from the kept tree
 * return : error code
 * force_compile (in) : true = compile and replace the cache entry (a replan); false = take the
 *                      statement's cache entry when it is there, compile only when it is not
 *                      (switching to a plan variant)
 */
static int
do_replan_statement_internal (PARSER_CONTEXT * parser, PT_NODE * statement, bool force_compile)
{
  int err;
  unsigned int save_recompile = statement->flag.recompile;
  int save_level;
  DB_CLASS_MODIFICATION_STATUS cls_status;

  /* the kept tree holds only while the classes it reads, and the PK tables a FK join elimination removed from it,
   * keep their schema: it points at their class objects, and a dropped one fails as a deleted object. The caller
   * compiles the statement text again on ER_QPROC_INVALID_XASLNODE */
  cls_status = pt_has_modified_kept_class (parser, statement);
  if (cls_status == DB_CLASS_MODIFIED)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_QPROC_INVALID_XASLNODE;
    }
  else if (cls_status == DB_CLASS_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  if (statement->xasl_id != NULL)
    {
      pt_free_statement_xasl_id (statement);
    }
  (void) parser_walk_tree (parser, statement, db_reset_cte_xasl_pre, NULL, NULL, NULL);
  statement->flag.recompile = force_compile ? 1 : 0;
  er_clear ();
  pt_reset_error (parser);
  parser->query_id = NULL_QUERY_ID;

  /* this regeneration is an internal step of executing the statement, not a compilation
   * the user asked for: with plan dumping on (SET OPTIMIZATION LEVEL >= 0x100) it would
   * print a second, unrequested plan dump for statements that merely happen to be
   * prepared -- noise in every tool that captures the session output, and an answer-file
   * dependency on the optimizer for test cases that do not verify plans at all. Keep the
   * optimization level itself, drop only the dump bits for the span of the replan. */
  qo_get_optimization_param (&save_level, QO_PARAM_LEVEL);
  if (parser->flag.is_plan_info_requested && PLAN_DUMP_ENABLED (save_level))
    {
      /* the driver asked for the plan of the statement: the one made here runs, in place of the one written before */
      db_query_plan_dump_file_clear ();
    }
  else
    {
      qo_set_optimization_param (NULL, QO_PARAM_LEVEL, save_level & 0xFF);
    }

  /* the marker compilation queued its plan in parser->plan_trace; that plan is about to
   * be superseded and will never execute, so sending it to the session trace would show
   * a plan the execution did not use (and, when the replan picks the same plan, a
   * duplicated block). Keep only the plan of the compilation that actually runs. */
  if (parser->query_trace == true && parser->num_plan_trace > 0)
    {
      int i;

      for (i = 0; i < parser->num_plan_trace; i++)
	{
	  if (parser->plan_trace[i].format == QUERY_TRACE_TEXT)
	    {
	      if (parser->plan_trace[i].trace.text_plan != NULL)
		{
		  free_and_init (parser->plan_trace[i].trace.text_plan);
		}
	    }
	  else if (parser->plan_trace[i].format == QUERY_TRACE_JSON)
	    {
	      if (parser->plan_trace[i].trace.json_plan != NULL)
		{
		  trace_json_decref (parser->plan_trace[i].trace.json_plan);
		  parser->plan_trace[i].trace.json_plan = NULL;
		}
	    }
	}
      parser->num_plan_trace = 0;
    }

  err = do_prepare_statement (parser, statement);
  if (parser->flag.is_plan_info_requested)
    {
      statement->flag.bind_watch_candidate = 0;
    }

  qo_set_optimization_param (NULL, QO_PARAM_LEVEL, save_level);

  /* the forced-recompile intent is scoped to this replan; restore the flag so later
   * re-prepares of this kept node (e.g. the XASLNODE_RECOMPILE_REQUESTED retry) can
   * consult the cache again */
  statement->flag.recompile = save_recompile;

  return err;
}

/*
 * do_reexecute_prepared_statement_from_kept_tree () - execute a prepared statement on
 *   its kept compiled subsession: only the USING values are re-bound; parsing, semantic
 *   checks and rewrites are not repeated. The bind-sensitivity check downstream replans
 *   from the kept post-transform tree when the values require it.
 * return : error code or the executed row count
 * session (in)      : client session context of the EXECUTE statement
 * kept (in)         : registered subsession holding the compiled statement
 * statement (in)    : the EXECUTE ... USING ... statement
 * result (out)      : execution result
 * force_replan (in) : an existing signal (invalidated XASL, LIKE/limit optimization
 *                     check) already requires replanning under the current values
 * signature_miss (out) : CBRD-27583: the values have a bind type signature the kept tree has no compilation of
 */
static int
do_reexecute_prepared_statement_from_kept_tree (DB_SESSION * session, DB_SESSION * kept, PT_NODE * statement,
						DB_QUERY_RESULT ** result, bool force_replan, bool * signature_miss)
{
  int err = NO_ERROR;

  assert (statement->node_type == PT_EXECUTE_PREPARE);
  assert (kept != NULL && kept->statements != NULL && kept->statements[0] != NULL);

  kept->parser->flag.bind_signature_changed = 0;
  err = do_set_user_host_variables (kept, statement->info.execute.using_list);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (kept->parser->flag.bind_signature_changed)
    {
      /* CBRD-27583: the kept tree has no compilation of these values' bind type signature (do_set_user_host_variables
       * takes the one it has): the caller compiles the statement text for it and keeps it beside this one
       * (db_prepared_tree_register) */
      kept->parser->flag.bind_signature_changed = 0;
      *signature_miss = true;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_QPROC_INVALID_XASLNODE;
    }

  kept->parser->flag.set_host_var = 0;
  err = do_cast_host_variables_to_expected_domain (kept);
  if (err != NO_ERROR)
    {
      return err;
    }

  {
    PT_NODE *stmt0 = kept->statements[0];
    /* CBRD-27583: the LIMIT values decide again whether the plan's MRO / SORT-LIMIT choice holds, the check
     * do_get_prepared_statement_info makes on a plan the PREPARE made */
    bool replan = force_replan;

    if (!replan && PT_IS_QUERY (stmt0))
      {
	replan = pt_recompile_for_limit_optimizations (kept->parser, stmt0, stmt0->info.query.limit_opt_flags);
      }

    if (db_bind_variant_mode (stmt0) && stmt0->xasl_id != NULL)
      {
	/* see the equivalent step in db_execute_and_keep_statement_local (), gated there on
	 * parser->flag.set_host_var, which this path clears before execution */
	err = db_bind_variant_step (kept->parser, stmt0);
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	stmt0->flag.hv_pred_plan_unpeeked = 0;
      }
    else if (db_bind_watch_is_open (stmt0))
      {
	/* the check runs even when something else already forced a replan: it records the rows
	 * the next check compares against, and without it the baseline would be the one the
	 * forced plan replaced. It has to happen here: the equivalent check in
	 * db_execute_and_keep_statement_local () is gated on parser->flag.set_host_var, which
	 * this path clears before execution, so on the kept tree it never fires. */
	BIND_WATCH_VERDICT watch = db_bind_watch_verdict (kept->parser, stmt0);

	if (watch == BIND_WATCH_ERROR)
	  {
	    err = er_errid ();
	    return (err != NO_ERROR) ? err : ER_FAILED;
	  }
	if (watch == BIND_WATCH_REPLAN)
	  {
	    replan = true;
	  }
	stmt0->flag.hv_pred_plan_unpeeked = 0;
      }

    if (replan)
      {
	/* regenerate plan + XASL from the kept post-transform tree (no parse / semantic /
	 * rewrite pass) */
	err = do_replan_statement_with_bind_peek (kept->parser, stmt0);
	if (err != NO_ERROR)
	  {
	    return err;
	  }
      }
  }

  kept->parser->flag.is_holdable = session->parser->flag.is_holdable;
  kept->parser->flag.is_auto_commit = session->parser->flag.is_auto_commit;

  return db_execute_and_keep_statement_local (kept, 1, result);
}

/*
 * do_recompile_and_execute_prepared_statement () - compile and execute a
 *						    prepared statement
 * return : error code or NO_ERROR
 * session (in)   : client session context
 * statement (in) : statement to be executed
 * result (out)   : execution result
 */
static int
do_recompile_and_execute_prepared_statement (DB_SESSION * session, PT_NODE * statement, DB_QUERY_RESULT ** result)
{
  int err = NO_ERROR;
  int idx = 0;
  DB_SESSION *new_session = NULL;
  DB_SESSION *first = NULL;
  bool is_bind_candidate = false;
  assert (statement->info.execute.query->node_type == PT_VALUE);
  assert (statement->info.execute.query->type_enum == PT_TYPE_CHAR);

  /* CBRD-27852: close the subsessions the earlier executions of this session compiled; a client that executes the
   * same EXECUTE handle again (a driver statement, db_execute_and_keep_statement) would otherwise keep one per
   * execution until it closes the handle. Their executions are over: a result holds copies of what it reads (its
   * list id, column types and values), and a kept one is off this chain (db_prepared_tree_register). A subsession
   * links through next on another list (the kept trees, a signature's plans): only a client's own session owns its
   * chain. */
  while (!session->is_subsession_for_prepared && session->next != NULL)
    {
      DB_SESSION *done = session->next;

      assert (done->is_subsession_for_prepared);
      session->next = done->next;
      done->next = NULL;
      db_close_session_local (done);
    }

compile_text:
  /* CBRD-27583: a kept compilation outlives this statement's text, so it parses a copy */
  new_session =
    db_open_buffer_copy_local ((const char *) statement->info.execute.query->info.value.data_value.str->bytes,
			       strlen ((const char *) statement->info.execute.query->info.value.data_value.str->bytes));
  if (new_session == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  new_session->is_subsession_for_prepared = true;
  /* The USING values are values, not variables, so an OUT or IN OUT parameter cannot return into them.
   * jsp_check_out_args_of_call rejects them there. */
  if (statement->info.execute.using_list != NULL)
    {
      new_session->parser->flag.is_in_only_bind = 1;
    }
  /* CBRD-27583: the second compilation of this signature, when the bind converts a value of the first one into another
   * type than it planned the position with (a SELECT compiled before its values are bound); the first one stays among
   * the subsessions */
  new_session->bind_domains_from = first != NULL ? first->parser : NULL;

  /* add the new session to the subsessions list */
  if (session->next == NULL)
    {
      session->next = new_session;
    }
  else
    {
      new_session->next = session->next;
      session->next = new_session;
    }

  if (statement->info.execute.recompile)
    {
      new_session->statements[0]->flag.do_not_use_subquery_cache = 1;
      new_session->statements[0]->flag.recompile = statement->info.execute.recompile;
    }


  /* SELECT compiles FIRST, with the host variables still unbound, exactly like PREPARE
   * (and like the db_compile/db_push_values client flow): the semantic pass must type the
   * host variables from their context, not from the current values -- a prepared statement
   * may legally bind different types on every execution. The values are bound afterwards.
   * DML keeps the original bind-then-compile order: its compilation consumes the values
   * (e.g. the OID-collecting subselect built for a client-side trigger UPDATE evaluates
   * WHERE/LIMIT host variables at compile), so compiling unbound silently updates 0 rows.
   *
   * CBRD-27583: either way the compilation is the one of this execution's bind type signature
   * : the positions the context leaves untyped take the type of their bound value.
   * The SELECT branch shows the compilation the values' TYPES only -- a NULL carrying each
   * value's type header -- so that nothing the set_host_var flag does not guard (the LIKE
   * rewrite) reads a value into a plan that is cached by type. The values of a LIMIT are shown:
   * the MRO / SORT-LIMIT choices they decide are checked again at each EXECUTE (db_show_limit_values). */
  if (statement->info.execute.stmt_type != CUBRID_STMT_SELECT || statement->info.execute.bind_before_compile
      || statement->info.execute.recompile)
    {
      /* bind first: DML (see above), and every value-adaptive SELECT recompile -- the
       * LIKE / MRO / SORT-LIMIT checks and the user's RECOMPILE request existed before the
       * unpeeked-plan path and always compiled with the values bound, which is what lets
       * host-variable peeking shape the replacement plan (and dump it for SET TRACE).
       * Compile-first is kept only for the unpeeked first execution, whose bind-peek
       * replan runs separately below. */
      assert (session->parser->flag.set_host_var == 1);
      err = do_set_user_host_variables (new_session, statement->info.execute.using_list);
      if (err != NO_ERROR)
	{
	  return err;
	}
      new_session->parser->flag.set_host_var = 0;
      err = db_begin_signature_compile (new_session->parser, new_session->parser->host_var_count,
					new_session->parser->host_variables);
      if (err != NO_ERROR)
	{
	  return err;
	}

      idx = db_compile_statement (new_session);
      if (idx < 0)
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }
  else
    {
      /* compile exactly like PREPARE does: the host variables are still unbound, so the
       * in-compile expected-domain cast (db_compile_statement's subsession block) must not
       * run -- it has nothing to cast yet. The values are bound and cast to their expected
       * domains right below, like the db_compile/db_push_values flow. */
      err = do_set_user_host_variable_types (new_session, statement->info.execute.using_list);
      if (err != NO_ERROR)
	{
	  return err;
	}
      new_session->is_subsession_for_prepared = false;
      idx = db_compile_statement (new_session);
      new_session->is_subsession_for_prepared = true;
      if (idx < 0)
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
      if (new_session->parser->flag.bind_domains_differ)
	{
	  first = new_session;
	  goto compile_text;
	}

      /* set host variable values in new session */
      assert (session->parser->flag.set_host_var == 1);
      err = do_set_user_host_variables (new_session, statement->info.execute.using_list);
      if (err != NO_ERROR)
	{
	  return err;
	}
      new_session->parser->flag.set_host_var = 0;
    }

  /* Cast host variable to expected domain. CBRD-27583: also where db_compile_statement already cast -- the
   * expected domains the compilation itself decided (a comparison's conversion of the bind side,
   * pt_typed_bind_comparison) apply to this execution's values too; the cast is idempotent. */
  new_session->parser->flag.set_host_var = 0;
  err = do_cast_host_variables_to_expected_domain (new_session);
  if (err != NO_ERROR)
    {
      return err;
    }

  if ((statement->info.execute.stmt_type == CUBRID_STMT_SELECT
       || statement->info.execute.stmt_type == CUBRID_STMT_UPDATE
       || statement->info.execute.stmt_type == CUBRID_STMT_DELETE)
      && statement->info.execute.using_list != NULL && new_session->statements[0] != NULL
      && db_stmt_bind_watch_ptr (new_session->statements[0]) != NULL
      && !(new_session->statements[0]->flag.cannot_prepare
	   && pt_has_session_variable (new_session->parser, new_session->statements[0])))
    {
      /* CBRD-27583: a statement with session variables keeps no tree: each EXECUTE compiles its text */
      /* first execution: if the statement has a host-variable PREDICATE the histogram can
       * price, fix the plan under the actual bind values instead of the unbound markers the
       * PREPARE-time plan was chosen under, and record the rows those values price so the
       * next EXECUTE compares against them -- otherwise it would find nothing recorded and
       * replan a plan that is already right for its values. Gating on a real predicate
       * candidate keeps the regeneration off statements whose only host variables are
       * select-list arguments (e.g. analytic min(?) over ()). */
      if (db_bind_variant_mode (new_session->statements[0]) && new_session->statements[0]->xasl_id != NULL)
	{
	  err = db_bind_variant_step (new_session->parser, new_session->statements[0]);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  new_session->statements[0]->flag.hv_pred_plan_unpeeked = 0;
	  is_bind_candidate = true;
	}
      else if (db_bind_watch_is_open (new_session->statements[0]))
	{
	  BIND_WATCH_VERDICT watch = db_bind_watch_verdict (new_session->parser, new_session->statements[0]);

	  if (watch == BIND_WATCH_ERROR)
	    {
	      err = er_errid ();
	      return (err != NO_ERROR) ? err : ER_FAILED;
	    }
	  if (watch == BIND_WATCH_REPLAN)
	    {
	      err = db_plan_first_values (new_session->parser, new_session->statements[0]);
	      if (err != NO_ERROR)
		{
		  return err;
		}
	    }
	  new_session->statements[0]->flag.hv_pred_plan_unpeeked = 0;
	  is_bind_candidate = (watch != BIND_WATCH_OFF && watch != BIND_WATCH_STOP);
	}
    }

  /* the first compilation it took the bind domains from closes with this statement's session; a kept one outlives it */
  new_session->bind_domains_from = NULL;
  new_session->parser->flag.is_holdable = session->parser->flag.is_holdable;
  new_session->parser->flag.is_auto_commit = session->parser->flag.is_auto_commit;
  err = db_execute_and_keep_statement_local (new_session, 1, result);

  /* CBRD-27583: a PREPARE that made no plan has the compilation of each bind type signature kept as a driver
   * session keeps it (db_recompile_for_bind_signature), so a later EXECUTE of the signature compiles nothing */
  const bool signature_plan = statement->info.execute.plan_at_execute
    && new_session->parser->host_var_compiled_domains != NULL && !db_has_untyped_host_var (new_session->parser)
    && !new_session->statements[0]->flag.cannot_prepare;
  /* a plan-only compilation made no XASL */
  if (err >= 0 && (is_bind_candidate || signature_plan) && statement->info.execute.name != NULL
      && !qo_need_skip_execution ())
    {
      /* the plan was fixed under this first execution's bind values. Keep the compiled
       * (post-transform) tree so the next EXECUTE of this name reuses that fixed plan
       * without recompiling -- only statements with a histogram-usable predicate reach
       * here, so a statement whose only host variables are select-list arguments keeps
       * recompiling per execution with generic typing. */
      (void) db_prepared_tree_register (session, statement->info.execute.name->info.name.original, new_session);
    }

  return err;
}

/*
 * do_process_deallocate_prepare () - deallocate a prepared statement
 * return:   error code or NO_ERROR
 * session (in)	  : client session context
 * statement (in) : statement to be deallocated
 */
static int
do_process_deallocate_prepare (DB_SESSION * session, PT_NODE * statement)
{
  const char *const name = statement->info.prepare.name->info.name.original;

  db_prepared_tree_remove (name);
  return csession_delete_prepared_statement (name);
}

/*
 * is_allowed_as_prepared_statement () - check if node type is a valid
 *					 prepared statement
 * return:    true if node is valid prepared statement, false otherwise
 *  node (in): parse tree node to check
 */
static bool
is_allowed_as_prepared_statement (PT_NODE * node)
{
  assert (node);

  switch (node->node_type)
    {
    case PT_PREPARE_STATEMENT:
    case PT_EXECUTE_PREPARE:
    case PT_DEALLOCATE_PREPARE:
      return false;

    default:
      return true;
    }
}

/*
 * is_allowed_as_prepared_statement_with_hv () - check if node type is a valid
 *					         prepared statement that can
 *						 accept hostvars
 * return:    true if node is valid prepared statement, false otherwise
 *  node (in): parse tree node to check
 */
static bool
is_allowed_as_prepared_statement_with_hv (PT_NODE * node)
{
  assert (node);

  switch (node->node_type)
    {
    case PT_SELECT:
    case PT_UNION:
    case PT_DIFFERENCE:
    case PT_INTERSECTION:

    case PT_INSERT:
    case PT_UPDATE:
    case PT_DELETE:
    case PT_MERGE:

    case PT_DO:
    case PT_METHOD_CALL:
    case PT_SET_SESSION_VARIABLES:
    case PT_EVALUATE:
      return true;

    case PT_CREATE_ENTITY:
      return (node->info.create_entity.entity_type == PT_CLASS);

    default:
      return false;
    }
}


/*
 * db_has_modified_class()
 *
 *   return:
 *   session(in):
 *   stmt_id(in):
 */
DB_CLASS_MODIFICATION_STATUS
db_has_modified_class (DB_SESSION * session, int stmt_id)
{
  DB_CLASS_MODIFICATION_STATUS cls_status;
  PT_NODE *statement;

  assert (session != NULL);
  assert (stmt_id < session->dimension);

  cls_status = DB_CLASS_NOT_MODIFIED;
  if (stmt_id < session->dimension)
    {
      statement = session->statements[stmt_id];
      if (statement != NULL)
	{
	  cls_status = pt_has_modified_class (session->parser, statement);
	}
    }

  return cls_status;
}

/*
 * db_execute_and_keep_statement() - Please refer to the
 *         db_execute_and_keep_statement_local() function
 * return : error status, if execution failed
 *          number of affected objects, if a success & stmt is a SELECT,
 *          UPDATE, DELETE, or INSERT
 * session(in) : contains the SQL query that has been compiled
 * stmt(in) : int returned by a successful compilation
 * result(out): query results descriptor
 */
int
db_execute_and_keep_statement (DB_SESSION * session, int stmt_ndx, DB_QUERY_RESULT ** result)
{
  int err;

  CHECK_CONNECT_MINUSONE ();

  db_invalidate_mvcc_snapshot_before_statement ();

  db_Statement_depth++;
  err = db_execute_and_keep_statement_local (session, stmt_ndx, result);
  if (--db_Statement_depth == 0)
    {
      db_Statement_datetime = DATETIME_NULL_VALUE;
    }

  db_set_read_fetch_instance_version (LC_FETCH_MVCC_VERSION);

  return err;
}

/*
 * db_execute_statement_local() - This function executes the SQL statement
 *    identified by the stmt argument and returns the result. The
 *    statement ID must have already been returned by a previously successful
 *    call to the db_compile_statement() function.
 * returns  : error status, if execution failed
 *            number of affected objects, if a success & stmt is a
 *            SELECT, UPDATE, DELETE, or INSERT
 * session(in) : contains the SQL query that has been compiled
 * stmt(in) : int returned by a successful compilation
 * result(out): query results descriptor
 *
 * note : You must free the results of calling this function by using the
 *    db_query_end() function. The resources for the identified compiled
 *    statement (not its result) are freed. Consequently, the statement may
 *    not be executed again.
 */
int
db_execute_statement_local (DB_SESSION * session, int stmt_ndx, DB_QUERY_RESULT ** result)
{
  int err;
  PT_NODE *statement;

  if (session == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return ER_OBJ_INVALID_ARGUMENTS;
    }

  db_Statement_depth++;
  err = db_execute_and_keep_statement_local (session, stmt_ndx, result);
  if (--db_Statement_depth == 0)
    {
      db_Statement_datetime = DATETIME_NULL_VALUE;
    }

  statement = session->statements[stmt_ndx - 1];
  if (statement != NULL)
    {
      /* free XASL_ID allocated by query_prepare() before freeing the statement */
      pt_free_statement_xasl_id (statement);
      parser_free_tree (session->parser, statement);
      session->statements[stmt_ndx - 1] = NULL;
    }

  return err;
}

/*
 * db_execute_statement() - Please refer to the
 *    db_execute_statement_local() function
 * returns  : error status, if execution failed
 *            number of affected objects, if a success & stmt is a
 *            SELECT, UPDATE, DELETE, or INSERT
 * session(in) : contains the SQL query that has been compiled
 * stmt(in) : int returned by a successful compilation
 * result(out): query results descriptor
 *
 * NOTE: db_execute_statement should be used only as entry point for statement
 *	 execution. Otherwise, db_execute_statement_local should be used.
 */
int
db_execute_statement (DB_SESSION * session, int stmt_ndx, DB_QUERY_RESULT ** result)
{
  int err;

  CHECK_CONNECT_MINUSONE ();

  db_invalidate_mvcc_snapshot_before_statement ();

  err = db_execute_statement_local (session, stmt_ndx, result);

  db_set_read_fetch_instance_version (LC_FETCH_MVCC_VERSION);

  return err;
}

/*
 * db_open_buffer_and_compile_first_statement () - The function will open
 *						   buffer for SQL query string
 *						   and will compile the first
 *						   statement in the list.
 *
 * return		 : Error code.
 * CSQL_query (in)	 : SQL query string.
 * query_error (in)	 : Saved query error for output.
 * include_oid (in)	 : Include OID mode.
 * session (out)	 : Generated session.
 * stmt_no (out)	 : Compiled statement number.
 */
int
db_open_buffer_and_compile_first_statement (const char *CSQL_query, DB_QUERY_ERROR * query_error, int include_oid,
					    DB_SESSION ** session, int *stmt_no)
{
  int error = NO_ERROR;
  DB_SESSION_ERROR *errs;

  CHECK_CONNECT_ERROR ();

  /* Open buffer and generate session */
  *session = db_open_buffer_local (CSQL_query);
  if (*session == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return (er_errid ());
    }

  /* Compile the statement */
  db_include_oid (*session, include_oid);
  *stmt_no = db_compile_statement_local (*session);

  errs = db_get_errors (*session);
  if (errs != NULL)
    {
      int line, col;

      (void) db_get_next_error (errs, &line, &col);

      assert (er_errid () != NO_ERROR);
      error = er_errid ();
      if (query_error)
	{
	  query_error->err_lineno = line;
	  query_error->err_posno = col;
	}
    }

  if (*stmt_no < 0 || error < 0)
    {
      db_close_session_local (*session);
      *session = NULL;
      assert (er_errid () != NO_ERROR);
      return (er_errid ());
    }

  return error;
}

/*
 * db_compile_and_execute_local () - Default compile and execute for local
 *				     calls. See description for
 *				     db_compile_and_execute_queries_internal.
 *
 * return	     : Error code.
 * CSQL_query (in)   : SQL query string.
 * result (out)	     : Statements results.
 * query_error (out) : Saved query error for output.
 *
 * NOTE: Do not call this function as statement execution entry point. It is
 *	 targeted for internal execution calls only!.
 */
int
db_compile_and_execute_local (const char *CSQL_query, void *result, DB_QUERY_ERROR * query_error)
{
  /* Default local compile & execute statements will use: - No oids for include OID mode. - True for execution, not
   * compile only. - Synchronous execution. - This is called during other statement execution, so false for new
   * statements. */
  return db_compile_and_execute_queries_internal (CSQL_query, result, query_error, DB_NO_OIDS, 1, false);
}

/*
 * db_compile_and_execute_queries_internal () - Compiles CSQL_query, executes
 *						all statements and returns
 *						results.
 *
 * return		 : Error code.
 * CSQL_query (in)	 : SQL query string.
 * result (out)		 : Statements results.
 * query_error (out)	 : Saved query error for output.
 * include_oid (in)	 : Include OID mode.
 * execute (in)		 : True if query should also be executed. If argument
 *			   is false, it will only be compiled.
 * is_new_statement (in) : True these are new statements. If false they are
 *			   considered as sub-execution for another statement.
 *
 * NOTE: If executed statements are not part of another statement execution,
 *	 before compiling each statement, the snapshot for current transaction
 *	 must be invalidated.
 */
int
db_compile_and_execute_queries_internal (const char *CSQL_query, void *result, DB_QUERY_ERROR * query_error,
					 int include_oid, int execute, bool is_new_statement)
{
  int error;			/* return code from funcs */
  int stmt_no;			/* compiled stmt number */
  DB_SESSION *session = NULL;

  if (result)
    {
      /* Initialize result */
      *(char **) result = NULL;
    }

  if (is_new_statement)
    {
      /* invalidate snapshot before compile/execution take place */
      db_invalidate_mvcc_snapshot_before_statement ();
      db_set_read_fetch_instance_version (LC_FETCH_MVCC_VERSION);
    }

  /* Open buffer and compile first statement */
  error = db_open_buffer_and_compile_first_statement (CSQL_query, query_error, include_oid, &session, &stmt_no);
  if (session == NULL)
    {
      /* In case of error, the session is freed */
      return error;
    }

  if (execute)
    {
      /* Execute query and compile next one as long as there are statements left. */
      while (stmt_no > 0)
	{
	  /* Execute current query */
	  error = db_execute_statement_local (session, stmt_no, (DB_QUERY_RESULT **) result);
	  if (error < 0)
	    {
	      break;
	    }
	  /* Need to compile and execute next query. Make sure that current MVCC Snapshot is invalidated for READ
	   * COMMITTED isolation. */
	  if (is_new_statement)
	    {
	      db_invalidate_mvcc_snapshot_before_statement ();

	      db_set_read_fetch_instance_version (LC_FETCH_MVCC_VERSION);
	    }
	  /* Compile a new statement */
	  stmt_no = db_compile_statement_local (session);
	}
    }
  else if (result)
    {
      /* Save query types as result */
      *(DB_QUERY_TYPE **) result = db_get_query_type_list (session, stmt_no);
      if (is_new_statement)
	{
	  db_invalidate_mvcc_snapshot_before_statement ();

	  db_set_read_fetch_instance_version (LC_FETCH_MVCC_VERSION);
	}
    }

  db_close_session_local (session);

  return error;
}

/*
 * db_execute_internal_query () - run sql and close its session
 *   return: the number of rows (NO_ERROR if result is NULL), or an error code if negative
 *   sql(in): the query
 *   values(in): its host variables
 *   count(in): the number of values
 *   result(out): the result for the caller to end with db_query_end, or NULL to end it here
 */
int
db_execute_internal_query (const char *sql, DB_VALUE * values, int count, DB_QUERY_RESULT ** result)
{
  DB_SESSION *session;
  DB_QUERY_RESULT *query_result = NULL;
  STATEMENT_ID stmt_id;
  int error;

  session = db_open_buffer_local (sql);
  if (session == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  error = db_set_system_generated_statement (session);
  if (error != NO_ERROR)
    {
      goto exit;
    }

  stmt_id = db_compile_statement_local (session);
  if (stmt_id < 0)
    {
      ASSERT_ERROR_AND_SET (error);
      goto exit;
    }

  error = db_push_values (session, count, values);
  if (error != NO_ERROR)
    {
      goto exit;
    }

  error = db_execute_statement_local (session, stmt_id, &query_result);
  if (result != NULL)
    {
      *result = query_result;
    }
  else if (error >= 0)
    {
      error = db_query_end (query_result);
    }

exit:
  db_close_session (session);

  return error;
}

/*
 * db_set_system_generated_statement () -
 *
 * returns  : error status, if an invalid session is given
 *            NO_ERROR
 * session(in) : contains the SQL query that has been compiled
 *
 */
int
db_set_system_generated_statement (DB_SESSION * session)
{
  CHECK_CONNECT_MINUSONE ();

  if (session == NULL || session->parser == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return ER_OBJ_INVALID_ARGUMENTS;
    }

  session->parser->flag.is_system_generated_stmt = 1;

  return NO_ERROR;
}

/*
 * db_drop_statement() - This function frees the resources allocated to a
 *    compiled statement
 * return : void
 * session(in) : session handle
 * stmt(in) : statement id returned by a successful compilation
 */
void
db_drop_statement (DB_SESSION * session, int stmt)
{
  PT_NODE *statement;

  statement = session->statements[stmt - 1];
  if (statement != NULL)
    {
      pt_free_statement_xasl_id (statement);
      parser_free_tree (session->parser, statement);
      session->statements[stmt - 1] = NULL;
      session->stage[stmt - 1] = StatementInitialStage;
    }
}

/*
 * db_drop_all_statements() - This function frees the resources allocated
 *    to a session's compiled statements
 * rerutn : void
 * session(in) : session handle contains the SQL queries that have been
 *   compiled
 */
void
db_drop_all_statements (DB_SESSION * session)
{
  PT_NODE *statement;
  int stmt;

  for (stmt = 0; stmt < session->dimension; stmt++)
    {
      statement = session->statements[stmt];
      if (statement != NULL)
	{
	  pt_free_statement_xasl_id (statement);
	  parser_free_tree (session->parser, statement);
	  session->statements[stmt] = NULL;
	  session->stage[stmt] = StatementInitialStage;
	}
    }
  session->dimension = session->stmt_ndx = 0;
}

/*
 * db_close_session_local() - This function frees all resources of this session
 *    except query results
 * return : void
 * session(in) : session handle
 */
void
db_close_session_local (DB_SESSION * session)
{
  PARSER_CONTEXT *parser;
  DB_SESSION *prepared;
  int i;

  if (!session)
    {
      return;
    }
  while (session->signature_plans != NULL)
    {
      DB_SESSION *plan = session->signature_plans;
      session->signature_plans = plan->next;
      plan->next = NULL;
      db_close_session_local (plan);
    }
  db_forget_text_values (session);
  prepared = session->next;
  while (prepared)
    {
      DB_SESSION *next = prepared->next;
      assert (prepared->is_subsession_for_prepared);
      prepared->next = NULL;
      db_close_session_local (prepared);
      prepared = next;
    }
  parser = session->parser;
  for (i = 0; i < session->dimension; i++)
    {
      PT_NODE *statement;
      if (session->type_list && session->type_list[i])
	{
	  db_free_query_format (session->type_list[i]);
	}
      if (session->statements)
	{
	  statement = session->statements[i];
	  if (statement != NULL)
	    {
	      pt_free_statement_xasl_id (statement);
	      parser_free_tree (parser, statement);
	      session->statements[i] = NULL;
	    }
	}
    }

  session->dimension = session->stmt_ndx = 0;
  if (session->type_list)
    {
      free_and_init (session->type_list);	/* see db_compile_statement_local() */
    }

  if (parser->host_variables)
    {
      DB_VALUE *hv;

      for (i = 0, hv = parser->host_variables; i < parser->host_var_count + parser->auto_param_count; i++, hv++)
	{
	  if (hv)
	    {
	      db_value_clear (hv);
	    }
	}
      free_and_init (parser->host_variables);
    }

  if (parser->host_var_expected_domains)
    {
      free_and_init (parser->host_var_expected_domains);
    }
  if (parser->host_var_compiled_domains)
    {
      free_and_init (parser->host_var_compiled_domains);
    }
  if (parser->host_var_format_classes)
    {
      free_and_init (parser->host_var_format_classes);
    }
  if (parser->host_var_elt_indexes)
    {
      free_and_init (parser->host_var_elt_indexes);
    }
  if (parser->host_var_derived_from)
    {
      free_and_init (parser->host_var_derived_from);
    }
  if (parser->host_var_derived_pads)
    {
      free_and_init (parser->host_var_derived_pads);
    }

  parser->host_var_count = parser->auto_param_count = 0;
  parser->host_var_derived_count = 0;

  pt_free_orphans (session->parser);
  parser_free_parser (session->parser);

  free_and_init (session->stmt_cache_record);
  free_and_init (session);
}

/*
 * db_close_session() - Please refer to the db_close_session_local() function
 * return: void
 * session(in) : session handle
 */
void
db_close_session (DB_SESSION * session)
{
  db_close_session_local (session);
}


/*
 * db_get_all_chosen_classes() - This function returns list of all classes
 *    that pass a predicate
 * return : list of class objects that pass a given predicate, if all OK,
 *          NULL otherwise.
 * p(in) : a predicate function
 *
 * note    : the caller is responsible for freeing the list with a call to
 *	       db_objlist_free.
 *
 */
static DB_OBJLIST *
db_get_all_chosen_classes (int (*p) (MOBJ o))
{
  LIST_MOPS *lmops;
  DB_OBJLIST *objects, *last, *new_;
  int i;

  objects = NULL;
  lmops = NULL;
  if (au_check_user () == NO_ERROR)
    {
      /* make sure we have a user */
      last = NULL;
      lmops = locator_get_all_class_mops (DB_FETCH_READ, p);
      /* probably should make sure we push here because the list could be long */
      if (lmops != NULL)
	{
	  for (i = 0; i < lmops->num; i++)
	    {
	      /* is it necessary to have this check ? */
	      if (!WS_IS_DELETED (lmops->mops[i]) && lmops->mops[i] != sm_Root_class_mop)
		{
		  /* should have a ext_ append function */
		  new_ = ml_ext_alloc_link ();
		  if (new_ == NULL)
		    {
		      goto memory_error;
		    }
		  new_->op = lmops->mops[i];
		  new_->next = NULL;
		  if (last != NULL)
		    {
		      last->next = new_;
		    }
		  else
		    {
		      objects = new_;
		    }
		  last = new_;
		}
	    }
	  locator_free_list_mops (lmops);
	}
    }
  return (objects);

memory_error:
  if (lmops != NULL)
    {
      locator_free_list_mops (lmops);
    }
  if (objects)
    {
      ml_ext_free (objects);
    }
  return NULL;
}

/*
 * is_vclass_object() -
 * return:
 * class(in) :
 */
static int
is_vclass_object (MOBJ class_)
{
  return sm_get_class_type ((SM_CLASS *) class_) == SM_VCLASS_CT;
}

/*
 * db_get_all_vclasses_on_ldb() - This function returns list of all ldb
 *    virtual classes
 * return : list of all ldb virtual class objects if all OK,
 *	    NULL otherwise.
 */
DB_OBJLIST *
db_get_all_vclasses_on_ldb (void)
{
  return NULL;
}

/*
 * db_get_all_vclasses() - This function returns list of all virtual classes
 * returns  : list of all virtual class objects if all OK,
 *	      NULL otherwise.
 */
DB_OBJLIST *
db_get_all_vclasses (void)
{
  DB_OBJLIST *retval;

  retval = db_get_all_chosen_classes (is_vclass_object);

  return (retval);
}


/*
 * db_validate_query_spec() - This function checks that a query_spec is
 *    compatible with a given {vclass} object
 * return  : an ER status code if an error was found, NO_ERROR otherwise.
 * vclass(in) : an {vclass} object
 * query_spec(in) : a query specification string
 */
int
db_validate_query_spec (DB_OBJECT * vclass, const char *query_spec)
{
  PARSER_CONTEXT *parser = NULL;
  PT_NODE **spec = NULL;
  int rc = NO_ERROR, is_vclass = 0;
  const char *const vclass_name = db_get_class_name (vclass);

  if (vclass_name == NULL)
    {
      rc = ER_OBJ_INVALID_ARGUMENTS;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, rc, 0);
      return rc;
    }

  is_vclass = db_is_vclass (vclass);
  if (is_vclass < 0)
    {
      return is_vclass;
    }
  if (!is_vclass)
    {
      rc = ER_SM_NOT_A_VIRTUAL_CLASS;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, rc, 1, vclass_name);
      return rc;
    }

  parser = parser_create_parser ();
  if (parser == NULL)
    {
      rc = ER_GENERIC_ERROR;
      return rc;
    }

  spec = parser_parse_string_use_sys_charset (parser, query_spec);
  if (spec != NULL && !pt_has_error (parser))
    {
      rc = pt_validate_query_spec (parser, *spec, vclass, NULL);
    }
  else
    {
      pt_report_to_ersys (parser, PT_SYNTAX);
      rc = er_errid ();
    }

  parser_free_parser (parser);

  return rc;
}

/*
 * get_reasonable_predicate() - This function determines if we can compose
 *   any reasonable predicate against this attribute and return that predicate
 * returns: a reasonable predicate against att if one exists, NULL otherwise
 * att(in) : an instance attribute
 * predicate(out) : the buffer to store the predicate
 * predicate_buf_sz(in) : the size of the predicate buffer
 */
static char *
get_reasonable_predicate (DB_ATTRIBUTE * att, char *predicate, int predicate_buf_sz)
{
  const char *att_name, *cond;

  if (!att || db_attribute_is_shared (att) || !(att_name = db_attribute_name (att)))
    {
      return NULL;
    }

  switch (db_attribute_type (att))
    {
    case DB_TYPE_INTEGER:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_SHORT:
    case DB_TYPE_BIGINT:
    case DB_TYPE_MONETARY:
      cond = " = 1 ";
      break;

    case DB_TYPE_STRING:
      cond = " = 'x' ";
      break;

    case DB_TYPE_OBJECT:
      cond = " is null ";
      break;

    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      cond = " = {} ";
      break;

    case DB_TYPE_TIME:
      cond = " = '09:30' ";
      break;

    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
      cond = " = '10/15/1986 5:45 am' ";
      break;

    case DB_TYPE_TIMESTAMPTZ:
      cond = " = '10/15/1986 5:45 am +00:00' ";
      break;

    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMELTZ:
      cond = " = '10/15/1986 5:45:15.135 am' ";
      break;

    case DB_TYPE_DATETIMETZ:
      cond = " = '10/15/1986 5:45:15.135 am +00:00' ";
      break;

    case DB_TYPE_DATE:
      cond = " = '10/15/1986' ";
      break;

    default:
      return NULL;
    }

  assert (predicate != NULL && predicate_buf_sz > 1);
  snprintf (predicate, predicate_buf_sz - 1, "%s%s", att_name, cond);
  return predicate;
}

/*
 * db_validate() - This function checks if a {class|vclass} definition
 *    is reasonable
 * returns  : an ER status code if an error was found, NO_ERROR otherwise.
 * vc(in) : a {class|vclass} object
 */
int
db_validate (DB_OBJECT * vc)
{
  int retval = NO_ERROR;

  CHECK_CONNECT_ERROR ();

  if (!vc)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      retval = er_errid ();
    }
  else
    {
      retval = db_is_any_class (vc);
      if (retval < 0)
	{
	  return retval;
	}
      if (!retval)
	{
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_NOT_A_CLASS, 0);
	  retval = er_errid ();
	}
      else
	{
	  DB_QUERY_SPEC *specs;
	  const char *s;

	  for (specs = db_get_query_specs (vc); specs; specs = db_query_spec_next (specs))
	    {
	      s = db_query_spec_string (specs);
	      if (s)
		{
		  retval = db_validate_query_spec (vc, s);
		  if (retval < 0)
		    {
		      break;
		    }
		}
	    }
	}
    }

  if (retval >= 0)
    {
      DB_QUERY_RESULT *result = NULL;
      DB_ATTRIBUTE *attributes;
      const char *const separator[2] = { " where ", " and " };
      const int separator_len[2] = { (int) strlen (separator[0]), (int) strlen (separator[1]) };
      int separator_idx = 0;
      char buffer[BUF_SIZE], *pred, *bufp, *newbuf;
      int len, tlen, limit = BUF_SIZE;
      char predicate[300];

      sprintf (buffer, "select count(*) from %s", db_get_class_name (vc));
      attributes = db_get_attributes (vc);
      len = (int) strlen (buffer);
      bufp = buffer;

      while (attributes)
	{
	  pred = get_reasonable_predicate (attributes, predicate, sizeof (predicate));
	  if (pred)
	    {
	      /* make sure we have enough room in the buffer */
	      tlen = (int) (separator_len[separator_idx] + strlen (pred));
	      if (len + tlen >= limit)
		{
		  /* increase buffer by BUF_SIZE */
		  limit += BUF_SIZE;
		  newbuf = (char *) malloc (limit * sizeof (char));
		  if (newbuf == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, limit * sizeof (char));
		      break;	/* ran out of memory */
		    }

		  /* copy old buffer into new buffer and switch */
		  strcpy (newbuf, bufp);
		  if (bufp != buffer)
		    {
		      free_and_init (bufp);
		    }
		  bufp = newbuf;
		}
	      /* append another predicate */
	      sprintf (bufp + len, "%s%s", separator[separator_idx], pred);
	      len += tlen;
	      if (separator_idx == 0)
		{
		  separator_idx++;
		}
	    }
	  attributes = db_attribute_next (attributes);
	}

      retval = db_compile_and_execute_local (bufp, &result, NULL);
      if (result)
	{
	  db_query_end (result);
	}
      if (bufp != buffer)
	{
	  free_and_init (bufp);
	}
    }

  return retval;
}

/*
 * db_free_query() - If an implicit query was executed, free the query on the
 *   server.
 * returns  : void
 * session(in) : session handle
 */
void
db_free_query (DB_SESSION * session)
{
  pt_end_query (session->parser, NULL_QUERY_ID);
}

/*
 * db_check_single_query() - This function checks to see if there is only
 *    one statement given, and that it is a valid query statement.
 * return : error code
 * session(in) : session handle
 */
int
db_check_single_query (DB_SESSION * session)
{
  if (session->dimension > 1)
    {
      return ER_IT_MULTIPLE_STATEMENT;
    }

  return NO_ERROR;
}

/*
 * db_driver_compiles_with_values () - CBRD-27763: whether a driver runs a text of several statements by compiling each
 *   statement at its turn with the values of the execution. The statements of one text share the host variable
 *   positions, so one bind type signature cannot plan them all, and a statement reading or assigning a session
 *   variable compiles at every execution: a text of several statements with host variables or session variables is
 *   compiled again at every execution, with the values bound before any of its statements compiles.
 * return : true for such a text
 * session(in) : the parsed statements
 */
bool
db_driver_compiles_with_values (DB_SESSION * session)
{
  if (session->dimension < 2)
    {
      return false;
    }

  if (session->parser->host_var_count > 0)
    {
      return true;
    }
  for (int i = 0; i < session->dimension; i++)
    {
      if (session->statements[i] != NULL && pt_has_session_variable (session->parser, session->statements[i]))
	{
	  return true;
	}
    }

  return false;
}

/*
 * db_driver_text_executes_prepared () - CBRD-27763: whether a text of several statements with host variables has an
 *   EXECUTE. The EXECUTE puts the values of its prepared statement into the host variables of the session, where the
 *   statements after it would find them in place of the values the driver bound, so the CAS refuses such a text.
 * return : true for such a text
 * session(in) : the parsed statements
 */
bool
db_driver_text_executes_prepared (DB_SESSION * session)
{
  if (session->dimension < 2 || session->parser->host_var_count <= 0)
    {
      return false;
    }

  for (int i = 0; i < session->dimension; i++)
    {
      if (session->statements[i] != NULL && session->statements[i]->node_type == PT_EXECUTE_PREPARE)
	{
	  return true;
	}
    }
  return false;
}

#if !defined (SERVER_MODE)
/*
 * db_get_parser() - This function returns session's parser
 * returns: session->parser
 * session (in): session handle
 *
 * note : This is a debugging function.
 */
PARSER_CONTEXT *
db_get_parser (DB_SESSION * session)
{
  return session->parser;
}

/*
 * db_check_internal_lob_content_bind () - Refuse a BLOB/CLOB a driver binds with its content anywhere but as a LOB
 *   column value (do_check_internal_lob_content_host_var ())
 *   return: NO_ERROR or error code
 *   session(in): compilation session
 *   stmt(in): statement number of compiled statement
 *   index(in): the host variable
 */
int
db_check_internal_lob_content_bind (DB_SESSION * session, int stmt, int index)
{
  PT_NODE *statement;

  if (session == NULL || session->parser == NULL || session->statements == NULL || stmt < 1
      || stmt > session->dimension || (statement = session->statements[stmt - 1]) == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return ER_OBJ_INVALID_ARGUMENTS;
    }
  return do_check_internal_lob_content_host_var (session->parser, statement, index);
}
#endif /* !defined (SERVER_MODE) */

/*
 * db_get_statement() - This function returns session's statement for id
 * arguments: session (IN): compilation session
 * returns: PT_NODE
 */
DB_NODE *
db_get_statement (DB_SESSION * session, int id)
{
  return session->statements[id];
}

/*
 * db_get_parameters() - This function returns a list of the parameters in the
 *    specified statement. There is no implied ordering in the returned list
 *    Parameter names appear once in the returned list, even if they appear
 *    more than once in the statement.
 * return: DB_PARAMETER iterator if there were any parameters in the statement
 * session(in): session handle
 * statement(in): statement number
 */
DB_PARAMETER *
db_get_parameters (DB_SESSION * session, int statement_id)
{
  DB_PARAMETER *result = NULL;
  DB_NODE *statement;

  if (!session || !session->parser || !session->statements || statement_id < 1 || statement_id > session->dimension
      || !(statement = session->statements[statement_id - 1]) || pt_has_error (session->parser))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      result = NULL;
    }
  else
    {
      result = pt_get_parameters (session->parser, statement);
    }

  return result;
}

/*
 * db_parameter_next() - This function returns the next parameter in a
 *    parameter list or NULL if at the end of the parameter list. The
 *    value given for param must not be NULL Returns the next parameter
 *    in a parameter list or NULL if at the end of the list.
 * return : next parameter in a parameter list
 * param(in) : a parameter
 */
DB_PARAMETER *
db_parameter_next (DB_PARAMETER * param)
{
  DB_PARAMETER *result = NULL;

  if (param)
    {
      result = pt_node_next (param);
    }

  return result;
}

/*
 * db_parameter_name() - This function returns the name for the given
 *    parameter. param must not be a NULL value.
 * return : parameter name
 * param(in) : a parameter
 */
const char *
db_parameter_name (DB_PARAMETER * param)
{
  const char *result = NULL;

  if (param)
    {
      result = pt_string_part (param);
    }

  return result;
}

/*
 * db_bind_parameter_name() -
 * return: error code
 * name(in) : parameter name
 * value(in) : value to be associated
 *
 * note : This function is analogous to other database vendors' use of the
 *        term bind in that it is an association with a variable location.
 */
int
db_bind_parameter_name (const char *name, DB_VALUE * value)
{
  return pt_associate_label_with_value_check_reference (name, value);
}

/*
 * db_query_produce_updatable_result() -
 * return:
 * session(in) :
 * stmt_ndx(in) :
 */
int
db_query_produce_updatable_result (DB_SESSION * session, int stmt_ndx)
{
  PT_NODE *statement;

  /* obvious error checking - invalid parameter */
  if (!session || !session->parser)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_INVALID_SESSION, 0);
      return er_errid ();
    }
  /* no statement was given in the session */
  if (session->dimension == 0 || !session->statements)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_EMPTY_STATEMENT, 0);
      return er_errid ();
    }
  /* invalid parameter */
  statement = session->statements[--stmt_ndx];
  if (stmt_ndx < 0 || stmt_ndx >= session->dimension || !statement)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return er_errid ();
    }
  /* check if the statement is compiled and prepared */
  if (session->stage[stmt_ndx] < StatementPreparedStage)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_INVALID_SESSION, 0);
      return er_errid ();
    }

  if (statement->node_type == PT_SELECT || statement->node_type == PT_UNION)
    {
      return statement->info.query.oids_included;
    }
  else
    {
      return false;
    }
}

/*
 * db_invalidate_mvcc_snapshot_before_statement () - When MVCC is enabled,
 *						    server uses a snapshot to
 *						    filter data. Snapshot is
 *						    obtained with the first
 *						    fetch or execution on
 *						    server and should be
 *						    invalidated before
 *						    executing a new statement.
 *
 * return : Void.
 *
 * NOTE: When Repeatable Reads and Serializable Isolation are implemented for
 *	 MVCC, snapshot must be invalidated only on commit/rollback.
 */
void
db_invalidate_mvcc_snapshot_before_statement (void)
{
  if (TM_TRAN_ISOLATION () >= TRAN_REPEATABLE_READ)
    {
      /* Do not invalidate snapshot after each statement */
      return;
    }

  /* set value of tm_Tran_invalidate_snapshot to 1 in order to invalidate the snapshot next time when we go to server. */

  tm_Tran_invalidate_snapshot = 1;

  /* Increment snapshot version in work space */
  ws_increment_mvcc_snapshot_version ();
}

/*
 * db_set_read_fetch_instance_version () - Set read fetch instance version
 *
 * return : Void.
 * read_Fetch_Instance_Version(in): read fetch instance version to set
 */
void
db_set_read_fetch_instance_version (LC_FETCH_VERSION_TYPE read_Fetch_Instance_Version)
{
  tm_Tran_read_fetch_instance_version = read_Fetch_Instance_Version;
}

/*
 * db_set_statement_auto_commit () - Init statement auto commit.
 *
 * return : error code.
 * session(in): compiled session
 * auto_commit(in): true, if auto commit
 *
 *  Note: This function filters out the statements that can't be executed with commit. In order to execute statement
 *      with commit, the following condition must be satisfied: autocommit mode, no other communication with server
 *      is needed after executing query with commit. Thus, if query with commit is executed, the broker can't send
 *      other fetch, flush or requests to server. However, the client can send various requests before executing
 *      query with commit. Considering this, the optimization can't be applied for queries executed broker side
 *      (triggers, views involved), queries having OID included, multi statements. Currently, the optimization
 *      is used for SELECT/UPDATE/DELETE/INSERT. In future, we have to consider optimization for other query type.
 *      Also, additional filters may be added later in this functions.
 */
int
db_set_statement_auto_commit (DB_SESSION * session, bool auto_commit)
{
  PT_NODE *statement;
  int stmt_ndx;
  int error_code;
  bool has_user_trigger;
  int dimension;

  assert (session != NULL);

  /* check parameters */
  if (session->dimension == 0 || session->statements == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_EMPTY_STATEMENT, 0);
      return er_errid ();
    }

  stmt_ndx = session->stmt_ndx - 1;
  statement = session->statements[stmt_ndx];
  if (stmt_ndx < 0 || stmt_ndx >= session->dimension || statement == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return er_errid ();
    }

  /* check if the statement is compiled and prepared */
  if (session->stage[stmt_ndx] < StatementPreparedStage)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IT_INVALID_SESSION, 0);
      return er_errid ();
    }

  /* Set parser auto commit. */
  session->parser->flag.is_auto_commit = auto_commit ? 1 : 0;

  /* Init statement auto commit. */
  statement->flag.use_auto_commit = 0;

  /* a transaction that must not commit (see tran_set_rollback_required) is left to the client commit, which
   * rolls it back */
  if (!auto_commit || tran_is_rollback_required () || !db_session_is_last_statement (session))
    {
      return NO_ERROR;
    }

  if (session->dimension > 1)
    {
      /* Search for select. */
      if (!session->parser->flag.is_holdable)
	{
	  /* Check all statements. */
	  dimension = session->dimension;
	}
      else
	{
	  /* Check all statements, except the last one. */
	  dimension = session->dimension - 1;
	}

      for (int i = 0; i < dimension; i++)
	{
	  if (session->statements[i] != NULL && PT_IS_QUERY_NODE_TYPE (session->statements[i]->node_type))
	    {
	      /* Avoid situation when the driver requests data after closing cursors. */
	      return NO_ERROR;
	    }
	}
    }

  /* Check whether statement can use auto commit. */
  error_code = tr_has_user_trigger (&has_user_trigger);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  if (has_user_trigger)
    {
      /* Triggers must be executed before commit. Disable optimization. */
      return NO_ERROR;
    }

  if (db_can_execute_statement_with_autocommit (session->parser, statement))
    {
      statement->flag.use_auto_commit = 1;
    }

  return NO_ERROR;
}

/*
 * db_can_execute_statement_with_autocommit () - Check whether the statement can be executed with commit.
 *
 * return : true, if the statement can be executed with commit.
 * parser(in): the parser
 * statement(in): the statement
 *
 */
static bool
db_can_execute_statement_with_autocommit (PARSER_CONTEXT * parser, PT_NODE * statement)
{
  bool has_name_oid = false;
  PT_HINT_ENUM info_hints;
  PT_NODE *arg1, *arg2;
  bool can_execute_statement_with_commit;

  assert (parser != NULL && statement != NULL);

  /* Here you can add more statements, if you think that is safe to execute them with commit.
   * For now, we care about optimizing most common queries.
   */
  can_execute_statement_with_commit = false;

  switch (statement->node_type)
    {
    case PT_SELECT:
      /* Check whether the optimization can be used. Disable it, if several broker/server requests are needed. */
      if (!statement->info.query.oids_included && statement->info.query.into_list == NULL)
	{
	  info_hints = (PT_HINT_SELECT_KEY_INFO | PT_HINT_SELECT_PAGE_INFO
			| PT_HINT_SELECT_KEY_INFO | PT_HINT_SELECT_BTREE_NODE_INFO);
	  if ((statement->info.query.q.select.hint & info_hints) == 0)
	    {
	      (void) parser_walk_tree (parser, statement->info.query.q.select.list, pt_has_name_oid,
				       &has_name_oid, NULL, NULL);
	      if (!has_name_oid)
		{
		  can_execute_statement_with_commit = true;
		}
	    }
	}
      break;

    case PT_INSERT:
      /* Do not use optimization in case of insert execution on broker side */
      if (statement->info.insert.execute_with_commit_allowed)
	{
	  can_execute_statement_with_commit = true;
	}
      break;

    case PT_UPDATE:
      /* Do not use optimization in case of update execution on broker side */
      if (statement->info.update.execute_with_commit_allowed)
	{
	  can_execute_statement_with_commit = true;
	}
      break;

    case PT_DELETE:
      /* Do not use optimization in case of delete execution on broker side */
      if (statement->info.delete_.execute_with_commit_allowed)
	{
	  /* If del_stmt_list is not null, we may need several broker/server requests */
	  if (statement->info.delete_.del_stmt_list == NULL)
	    {
	      can_execute_statement_with_commit = true;
	    }
	}
      break;

    case PT_MERGE:
      if (statement->info.merge.flags & PT_MERGE_INFO_SERVER_OP)
	{
	  can_execute_statement_with_commit = true;
	}
      break;

    case PT_UNION:
    case PT_INTERSECTION:
    case PT_DIFFERENCE:
      arg1 = statement->info.query.q.union_.arg1;
      arg2 = statement->info.query.q.union_.arg2;

      /* At least one argument must be not null to enable the optimization. */
      if (arg1 != NULL)
	{
	  if (arg2 != NULL)
	    {
	      if (db_can_execute_statement_with_autocommit (parser, arg1)
		  && db_can_execute_statement_with_autocommit (parser, arg2))
		{
		  can_execute_statement_with_commit = true;
		}
	    }
	  else if (db_can_execute_statement_with_autocommit (parser, arg1))
	    {
	      can_execute_statement_with_commit = true;
	    }
	}
      else if (arg2 != NULL)
	{
	  if (db_can_execute_statement_with_autocommit (parser, arg2))
	    {
	      can_execute_statement_with_commit = true;
	    }
	}
      break;

      // TODO - what else? for instance, other dmls, ddls.
    default:
      break;
    }

  return can_execute_statement_with_commit;
}

int
db_get_line_of_statement (DB_SESSION * session, int stmt_id)
{
  assert (session->statements != NULL);

  // Safeguards
  if (stmt_id <= 0 || stmt_id > session->dimension || session->statements == NULL
      || session->statements[stmt_id - 1] == NULL)
    {
      // stmt_id is not valid.
      return -1;
    }

  // Get last statement
  return session->statements[stmt_id - 1]->line_number;
}
