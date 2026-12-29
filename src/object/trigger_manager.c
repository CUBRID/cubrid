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
 * trigger_manager.c - Trigger Manager
 */

#ident "$Id$"

#include <assert.h>

#include "memory_alloc.h"
#include "error_manager.h"
#include "dbtype.h"
#include "trigger_manager.h"
#include "memory_hash.h"
#include "work_space.h"
#include "schema_manager.h"
#include "object_accessor.h"
#include "object_primitive.h"
#include "authenticate.h"
#include "db.h"
#include "parser.h"
#include "system_parameter.h"
#include "locator_cl.h"
#include "transaction_cl.h"
#include "execute_statement.h"
#include "dbtype.h"
#include "string_opfunc.h"
#include "sp_context_rules.hpp"
#include "jsp_cl.h"

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

#define TR_EXECUTION_ENABLED (tr_Execution_enabled == true)
#define UNIQUE_SAVEPOINT_RENAME_TRIGGER "rENAMEtRIGGER"
#define UNIQUE_SAVEPOINT_DROP_TRIGGER "dROPtRIGGER"
#define UNIQUE_SAVEPOINT_CREATE_TRIGGER "cREATEtRIGGER"

/*
 * IS_USER_EVENT
 * IS_CLASSEVENT
 *
 * Note:
 *    Shorthand macros for determing if an event constant represents
 *    one of the "user" events or one of the "class" events.
 *
 */

#define IS_USER_EVENT(event) \
  ((event) == TR_EVENT_COMMIT || \
   (event) == TR_EVENT_ROLLBACK || \
   (event) == TR_EVENT_ABORT || \
   (event) == TR_EVENT_TIMEOUT)

/* TR_EVENT_NULL and TR_EVENT_ALL are treated as class events */
#define IS_CLASS_EVENT(event) (!IS_USER_EVENT(event))


/* Should have something in ER for this */
#define MAX_ERROR_STRING 2048

/*
 * IMPORTANT, while evaluating a trigger condition/action, we
 * set the effective user to the owner of the trigger.   This
 * is primarily of importance if the trigger is accessed through
 * a view.
 */


/*
 * TR_RETURN_ codes
 *
 * Note:
 *    These are used by functions that need to return 3 valued logic.
 */

static const int TR_RETURN_ERROR = -1;
static const int TR_RETURN_FALSE = 0;
static const int TR_RETURN_TRUE = 1;

static const int TR_EST_MAP_SIZE = 1024;

static const char *OBJ_REFERENCE_NAME = "obj";
static const char *NEW_REFERENCE_NAME = "new";
static const char *OLD_REFERENCE_NAME = "old";

/*
 * Formerly had a semicolon at the end, not sure that is acceptable since
 * pt_compile_trigger_stmt is going to surround this in a SCOPE___ statement.
 * Currently, the evaluate grammar must have parens surrounding the expression.
 */

const char *EVAL_PREFIX = "EVALUATE ( ";
const char *EVAL_SUFFIX = " ) ";

const char *TR_CLASS_NAME = CT_TRIGGER_NAME;
const char *TR_ATT_UNIQUE_NAME = "unique_name";
const char *TR_ATT_NAME = "name";
const char *TR_ATT_OWNER = "owner";
const char *TR_ATT_EVENT = "event";
const char *TR_ATT_STATUS = "status";
const char *TR_ATT_PRIORITY = "priority";
const char *TR_ATT_CLASS = "target_class";
const char *TR_ATT_ATTRIBUTE = "target_attribute";
const char *TR_ATT_CLASS_ATTRIBUTE = "target_class_attribute";
const char *TR_ATT_CONDITION_TYPE = "condition_type";
const char *TR_ATT_CONDITION_TIME = "condition_time";
const char *TR_ATT_CONDITION = "condition";
const char *TR_ATT_ACTION_TYPE = "action_type";
const char *TR_ATT_ACTION_TIME = "action_time";
const char *TR_ATT_ACTION = "action_definition";
const char *TR_ATT_ACTION_OLD = "action";
const char *TR_ATT_PROPERTIES = "properties";
const char *TR_ATT_COMMENT = "comment";
const char *TR_ATT_CREATED_TIME = "created_time";
const char *TR_ATT_UPDATED_TIME = "updated_time";
const char *TR_ATT_ACTION_BLOCK_SP = "action_block_sp";
const char *TR_ATT_ACTION_BLOCK = "action_block";

/*
 * The trigger manager state below is per connection (thread-local for multiple connections), because it refers to
 * the objects in the workspace of each connection. It is initialized and freed by tr_init () and tr_final ().
 */
CUB_THREAD_LOCAL int tr_Current_depth = 0;
CUB_THREAD_LOCAL int tr_Maximum_depth = TR_MAX_RECURSION_LEVEL;
CUB_THREAD_LOCAL OID tr_Stack[TR_MAX_RECURSION_LEVEL + 1];

CUB_THREAD_LOCAL bool tr_Invalid_transaction = false;
/* the commit triggers of the transaction ran before its 2PC prepare (tr_check_prepare_triggers ()), or the client
 * attached to a prepared transaction: its commit runs them no more, see tr_set_commit_triggers_prepared () */
CUB_THREAD_LOCAL bool tr_Commit_triggers_prepared = false;
/* the BEFORE COMMIT triggers of the transaction ran before a 2PC prepare (tr_check_prepare_triggers ()) that may
 * have failed: they do not run again at the next prepare or at the commit */
CUB_THREAD_LOCAL bool tr_Commit_triggers_ran = false;
CUB_THREAD_LOCAL char tr_Invalid_transaction_trigger[SM_MAX_IDENTIFIER_LENGTH + 2];

CUB_THREAD_LOCAL bool tr_Trace = true;

CUB_THREAD_LOCAL TR_DEFERRED_CONTEXT *tr_Deferred_activities = NULL;
CUB_THREAD_LOCAL TR_DEFERRED_CONTEXT *tr_Deferred_activities_tail = NULL;

static CUB_THREAD_LOCAL int tr_User_triggers_valid = 0;
static CUB_THREAD_LOCAL int tr_User_triggers_modified = 0;
static CUB_THREAD_LOCAL TR_TRIGLIST *tr_User_triggers = NULL;

static CUB_THREAD_LOCAL TR_TRIGLIST *tr_Uncommitted_triggers = NULL;
static CUB_THREAD_LOCAL TR_SCHEMA_CACHE *tr_Schema_caches = NULL;

/*
 * Global trigger firing state flag, used to determine if triggers are fired.
 * This can be modified using tr_set_execution_enabled().
 * It is intentionally process-wide, so db_disable_trigger () of the main client (e.g., applylogdb) applies to
 * the sub-clients too.
 */
static bool tr_Execution_enabled = true;

/*
 * tr_object_map
 *
 * Note:
 *    This is a hash table that maps trigger object MOPs into trigger
 *    structures.
 *    It will be initialized and freed by tr_init & tr_final.
 *
 */

static CUB_THREAD_LOCAL MHT_TABLE *tr_object_map = NULL;

static const char *time_as_string (DB_TRIGGER_TIME tr_time);
static char *tr_process_name (const char *name_string);
static TR_ACTIVITY *make_activity (void);
static void free_activity (TR_ACTIVITY * act);
static void free_compiled_statement (TR_ACTIVITY * activity);
static TR_TRIGGER *tr_make_trigger (void);
static void tr_clear_trigger (TR_TRIGGER * trigger);
static void free_trigger (TR_TRIGGER * trigger);

static int insert_trigger_list (TR_TRIGLIST ** list, TR_TRIGGER * trigger);
static int merge_trigger_list (TR_TRIGLIST ** list, TR_TRIGLIST * more, int destructive);
static void remove_trigger_list_element (TR_TRIGLIST ** list, TR_TRIGLIST * element);
static void remove_trigger_list (TR_TRIGLIST ** list, TR_TRIGGER * trigger);
static void reinsert_trigger_list (TR_TRIGLIST ** list, TR_TRIGGER * trigger);
static TR_DEFERRED_CONTEXT *add_deferred_activity_context (void);
static int add_deferred_activities (TR_TRIGLIST * triggers, MOP current);
static void flush_deferred_activities (void);
static void remove_deferred_activity (TR_DEFERRED_CONTEXT * context, TR_TRIGLIST * element);
static void remove_deferred_context (TR_DEFERRED_CONTEXT * c);

static TR_STATE *make_state (void);
static void free_state (TR_STATE * state);
static DB_OBJECT *trigger_to_object (TR_TRIGGER * trigger);
static int object_to_trigger (DB_OBJECT * object, TR_TRIGGER * trigger);
static bool block_type_is_supported (DB_TYPE type);
static void block_field_type (TP_DOMAIN * domain, const char *type_name, char *buf, int size);
static int compile_trigger_activity (TR_TRIGGER * trigger, TR_ACTIVITY * activity, int with_evaluate, bool at_create);
static int free_stale_statement (TR_ACTIVITY * activity);
static bool is_merge_action (PT_NODE * statement);
static int validate_trigger (TR_TRIGGER * trigger);
static int reload_moved_block_trigger (TR_TRIGGER * trigger, bool * moved);
static bool trigger_activity_in_use (TR_TRIGGER * trigger);
static bool block_call_has_arguments (TR_TRIGGER * trigger);
static int follow_reloaded_block_trigger (TR_TRIGGER * trigger, TR_ACTIVITY ** act, bool * skip);

static int get_user_trigger_objects (DB_TRIGGER_EVENT event, bool active_filter, DB_OBJLIST ** trigger_list);
static int find_user_trigger_objects (DB_OBJLIST ** objects);

static void reorder_schema_caches (TR_TRIGGER * trigger);
static int find_trigger_by_name (const char *name, DB_OBJECT ** trigger_p);
static bool check_authorization (TR_TRIGGER * trigger, bool alter_flag);
static int find_all_triggers (bool active_filter, bool alter_filter, DB_OBJLIST ** list);
static int get_schema_trigger_objects (DB_OBJECT * class_mop, const char *attribute, DB_TRIGGER_EVENT event,
				       bool active_flag, DB_OBJLIST ** objlist);
static int find_event_triggers (DB_TRIGGER_EVENT event, DB_OBJECT * class_mop, const char *attribute,
				bool active_filter, DB_OBJLIST ** list);
static bool check_target (DB_TRIGGER_EVENT event, DB_OBJECT * class_mop, const char *attribute);
static int check_semantics (TR_TRIGGER * trigger);
static PT_NODE *tr_check_correlation (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *walk_on);

static int tr_drop_trigger_internal (TR_TRIGGER * trigger, int rollback, bool need_savepoint);
static int drop_block_procedure (TR_TRIGGER * trigger);

static bool value_as_boolean (DB_VALUE * value);
static int signal_evaluation_error (TR_TRIGGER * trigger, int error);
static PT_NODE *find_routine (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk);
static int eval_condition (TR_TRIGGER * trigger, DB_OBJECT * current, DB_OBJECT * temp, bool * status);
static int eval_action (TR_TRIGGER * trigger, DB_OBJECT * current, DB_OBJECT * temp, bool * reject);
static int execute_activity (TR_TRIGGER * trigger, DB_TRIGGER_TIME tr_time, DB_OBJECT * current, DB_OBJECT * temp,
			     bool * rejected);
static int tr_execute_activities (TR_STATE * state, DB_TRIGGER_TIME tr_time, DB_OBJECT * current, DB_OBJECT * temp);
static int run_user_triggers (DB_TRIGGER_EVENT event, DB_TRIGGER_TIME time);
static int compare_recursion_levels (int rl_1, int rl_2);
static TR_STATE *start_state (TR_STATE ** current, const char *name);
static void tr_finish (TR_STATE * state);

static int its_deleted (DB_OBJECT * object);

static int map_flush_helper (const void *key, void *data, void *args);

static TR_RECURSION_DECISION tr_check_recursivity (OID oid, OID stack[], int stack_size, bool is_statement);
static int tr_set_trigger_timestamps (TR_TRIGGER * trigger);

/* ERROR HANDLING */

/*
 * time_as_string() - The function returns a illuminating string for a time
 *                    constant.
 *    return: const char
 *    tr_time(in): execution time
 *
 */
static const char *
time_as_string (DB_TRIGGER_TIME tr_time)
{
  const char *return_str;

  switch (tr_time)
    {
    case TR_TIME_NULL:
      return_str = "NULL";
      break;

    case TR_TIME_BEFORE:
      return_str = "BEFORE";
      break;

    case TR_TIME_AFTER:
      return_str = "AFTER";
      break;

    case TR_TIME_DEFERRED:
      return_str = "DEFERRED";
      break;

    default:
      return_str = "UNKNOWN";
      break;
    }

  return return_str;
}

/* UTILITIES */

/*
 * tr_process_name() - This copies and processes a trigger name string.
 *    return: trigger name string
 *    str(in): proposed name string
 *
 * Note:
 *    The processing for trigger names is similar to that for class names.
 *    The name must not contain any invalid characters as defined by sm_check_name and will be downcased before
 *    it is assigned.
 */
static char *
tr_process_name (const char *name_string)
{
  char buffer[SM_MAX_IDENTIFIER_LENGTH + 2];
  char *name = NULL;

  if (sm_check_name (name_string))
    {
      sm_downcase_name (name_string, buffer, SM_MAX_IDENTIFIER_LENGTH);
      name = strdup (buffer);
    }
  return name;
}


/* ACTIVITY STRUCTURES */

/*
 * make_activity() - Construct an activity structure.
 *    return: allocate and initialize an activity structure
 */
static TR_ACTIVITY *
make_activity (void)
{
  TR_ACTIVITY *act;

  act = (TR_ACTIVITY *) malloc (sizeof (TR_ACTIVITY));
  if (act == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (TR_ACTIVITY));
      return NULL;
    }

  act->type = TR_ACT_NULL;
  act->time = TR_TIME_NULL;
  act->source = NULL;
  act->parser = NULL;
  act->statement = NULL;
  act->exec_cnt = 0;
  act->in_use = 0;

  return act;
}

/*
 * free_activity() - This frees storage for an activity.
 *    return: none
 *    activity(in): activity to free
 */
static void
free_activity (TR_ACTIVITY * activity)
{
  if (activity == NULL)
    {
      return;
    }

  if (activity->source)
    {
      free_and_init (activity->source);
    }

  free_compiled_statement (activity);
  free_and_init (activity);
}

/*
 * free_compiled_statement() - This frees the compiled statement of an activity.
 *    return: none
 *    activity(in/out): activity
 */
static void
free_compiled_statement (TR_ACTIVITY * activity)
{
  if (activity->parser == NULL)
    {
      return;
    }

  /* parser_free_parser() does not free the db_values the nodes own, such as folded constants */
  parser_free_tree ((PARSER_CONTEXT *) activity->parser, (PT_NODE *) activity->statement);
  parser_free_parser ((PARSER_CONTEXT *) activity->parser);
  activity->parser = NULL;
  activity->statement = NULL;
}


/* TRIGGER STRUCTURES */

/*
 * tr_make_trigger() - Memory allocation function for TR_TRIGGER
 *    return: a TR_TRIGGER pointer
 *
 */
static TR_TRIGGER *
tr_make_trigger (void)
{
  TR_TRIGGER *trigger;

  trigger = (TR_TRIGGER *) malloc (sizeof (TR_TRIGGER));
  if (trigger == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (TR_TRIGGER));
      return NULL;
    }

  trigger->owner = NULL;
  trigger->object = NULL;
  trigger->name = NULL;
  trigger->status = TR_STATUS_INVALID;
  trigger->priority = TR_LOWEST_PRIORITY;
  trigger->event = TR_EVENT_NULL;
  trigger->class_mop = NULL;
  trigger->attribute = NULL;
  trigger->class_attribute = 0;
  trigger->condition = NULL;
  trigger->action = NULL;
  trigger->current_refname = NULL;
  trigger->temp_refname = NULL;
  trigger->chn = NULL_CHN;
  trigger->comment = NULL;
  trigger->created_time = DATETIME_NULL_VALUE;
  trigger->updated_time = DATETIME_NULL_VALUE;
  trigger->block_sp_name = NULL;
  trigger->block_source = NULL;

  return trigger;
}

/*
 * tr_clear_trigger() - This clears the contents of a trigger.
 *    return: none
 *    trigger(in): trigger to clear
 *
 * Note:
 *    Don't clear the cache pointer since it remains valid.
 *    Since we cant alter the trigger class/owner etc. without deleting
 *    the trigger, we probably don't need to reset those fields either.
 */
static void
tr_clear_trigger (TR_TRIGGER * trigger)
{
  if (trigger == NULL)
    {
      return;
    }

  /* make sure to clear any DB_OBJECT* pointers for garbage collection */
  trigger->owner = NULL;
  trigger->object = NULL;
  trigger->class_mop = NULL;

  if (trigger->name)
    {
      free_and_init (trigger->name);
    }
  if (trigger->attribute)
    {
      free_and_init (trigger->attribute);
    }
  if (trigger->condition)
    {
      free_activity (trigger->condition);
      trigger->condition = NULL;
    }
  if (trigger->action)
    {
      free_activity (trigger->action);
      trigger->action = NULL;
    }
  if (trigger->comment != NULL)
    {
      free_and_init (trigger->comment);
    }
  if (trigger->block_sp_name != NULL)
    {
      free_and_init (trigger->block_sp_name);
    }
  if (trigger->block_source != NULL)
    {
      free_and_init (trigger->block_source);
    }
}

/*
 * free_trigger() - Frees all storage for an allocated trigger.
 *    return: none
 *    trigger(in): trigger to free
 *
 */
static void
free_trigger (TR_TRIGGER * trigger)
{
  if (trigger)
    {
      tr_clear_trigger (trigger);
      free_and_init (trigger);
    }
}


/* TRIGLIST STRUCTURES */

/*
 * tr_free_trigger_list() - Memory free function for TR_TRIGLIST.
 *    return: none
 *    list(in): pointer to a trigger list
 *
 * Note:
 *    Since these things can go in the schema cache attached to the class,
 *    use WS_ALLOC to avoid warnings when shutting down the database.
 */
void
tr_free_trigger_list (TR_TRIGLIST * list)
{
  TR_TRIGLIST *node, *next;

  for (node = list, next = NULL; node != NULL; node = next)
    {
      next = node->next;
      db_ws_free (node);
    }
}

/*
 * insert_trigger_list() - This inserts a node in a triglist for a new trigger structure.
 *    return: error code
 *    list(in/out): pointer to a list head
 *    trigger(in): trigger to insert
 *
 * Note:
 *    The nodes in the triglist are ordered based on trigger priority.
 *    Since these things can go in the schema cache attached to the class,
 *    use WS_ALLOC to avoid warnings when shutting down the database.
 */
static int
insert_trigger_list (TR_TRIGLIST ** list, TR_TRIGGER * trigger)
{
  TR_TRIGLIST *t, *prev, *new_tr;

  /* scoot up to the appropriate position in the list */
  for (t = *list, prev = NULL; t != NULL && t->trigger->priority > trigger->priority; prev = t, t = t->next)
    ;

  /* make a new node and link it in */
  new_tr = (TR_TRIGLIST *) db_ws_alloc (sizeof (TR_TRIGLIST));
  if (new_tr == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  new_tr->trigger = trigger;
  new_tr->next = t;
  new_tr->prev = prev;
  new_tr->target = NULL;

  if (t != NULL)
    {
      t->prev = new_tr;
    }

  if (prev == NULL)
    {
      *list = new_tr;
    }
  else
    {
      prev->next = new_tr;
    }

  return NO_ERROR;
}

/*
 * Hack on this, it could be better.
 *
 * Need to fix this so that it pays attention to the filter_inactive flag.
 */


/*
 * merge_trigger_list() - This adds the contents of one sorted trigger list to another.
 *    return: none
 *    list(in/out): pointer to a list head
 *    more(in): list to merge
 *    destructive(in): non-zero if the new list can be physically combined
 *
 * Note:
 *    It is used to combine the various sorted trigger lists to construct
 *    the consolodated trigger list for a particular event.
 *    Since these things can go in the schema cache attached to the class,
 *    use WS_ALLOC to avoid warnings when shutting down the database.
 */
static int
merge_trigger_list (TR_TRIGLIST ** list, TR_TRIGLIST * more, int destructive)
{
  TR_TRIGLIST *t1, *t2, *prev, *new_tr, *t2_next;
  int error;

  /* quick exit if nothing to do */
  if (more == NULL)
    {
      return NO_ERROR;
    }

  t1 = *list;
  t2 = more;
  prev = NULL;

  while (t2 != NULL)
    {
      t2_next = t2->next;

      /* scoot up to the appropriate position in the list */
      for (; t1 != NULL && t1->trigger->priority > t2->trigger->priority; prev = t1, t1 = t1->next)
	;

      if (destructive)
	{
	  new_tr = t2;
	}
      else
	{
	  new_tr = (TR_TRIGLIST *) db_ws_alloc (sizeof (TR_TRIGLIST));
	  if (new_tr == NULL)
	    {
	      ASSERT_ERROR_AND_SET (error);
	      return error;
	    }
	  new_tr->trigger = t2->trigger;
	  new_tr->target = NULL;
	}

      new_tr->next = t1;
      new_tr->prev = prev;

      if (prev == NULL)
	{
	  *list = new_tr;
	}
      else
	{
	  prev->next = new_tr;
	}

      if (t1 != NULL)
	{
	  t1->prev = new_tr;
	}

      prev = new_tr;
      t2 = t2_next;
    }

  return NO_ERROR;
}

/*
 * remove_trigger_list_element() - This removes a particular element from a trigger list.
 *    return: none
 *    list(in/out): trigger list
 *    element(in): trigger list element
 *
 * Note:
 *    It is assumed that the given element actually exists in the list.
 *
 */
static void
remove_trigger_list_element (TR_TRIGLIST ** list, TR_TRIGLIST * element)
{
  if (element->prev == NULL)
    {
      *list = element->next;
    }
  else
    {
      element->prev->next = element->next;
    }

  if (element->next != NULL)
    {
      element->next->prev = element->prev;
    }

  element->next = NULL;
  tr_free_trigger_list (element);
}

/*
 * remove_trigger_list() - This removes a trigger from a trigger list.
 *    return: none
 *    list(in/out): trigger list
 *    trigger(in): trigger to remove
 *
 */
static void
remove_trigger_list (TR_TRIGLIST ** list, TR_TRIGGER * trigger)
{
  TR_TRIGLIST *element;

  for (element = *list; element != NULL && element->trigger != trigger; element = element->next)
    ;

  if (element != NULL)
    {
      remove_trigger_list_element (list, element);
    }
}

/*
 * reinsert_trigger_list() - This is used primarily to implement the altering of trigger priorities.
 *    return: none
 *    list(in/out): trigger list pointer
 *    trigger(in): trigger to insert/re-insert
 *
 * Note:
 *    It will search a trigger list for the given trigger,
 *    if the trigger is found in the list, it will be removed from its current location and re-inserted in the list
 *    based on its current priority.  If the trigger isn't in the list, it does nothing.
 *
 */
static void
reinsert_trigger_list (TR_TRIGLIST ** list, TR_TRIGGER * trigger)
{
  TR_TRIGLIST *element;

  for (element = *list; element != NULL && element->trigger != trigger; element = element->next)
    ;

  /*
   * note, since we just freed a triglist element, it should be possible
   * to allocated a new one without error, need to have these in
   * a resource for faster allocation.
   */
  if (element != NULL)
    {
      remove_trigger_list_element (list, element);
      insert_trigger_list (list, trigger);
    }
}

/* DEFERRED ACTIVITY MAINTENANCE */

/*
 * add_deferred_activity_context() - This adds another element to the deferred activity list.
 *    return: new context structure
 *
 * Note:
 *    This adds another element to the deferred activity list.
 *    This is called once to establish the initial context and will also be called each time
 *    a subsequent savepoint context is required.
 */
static TR_DEFERRED_CONTEXT *
add_deferred_activity_context (void)
{
  TR_DEFERRED_CONTEXT *def;

  def = (TR_DEFERRED_CONTEXT *) malloc (sizeof (TR_DEFERRED_CONTEXT));
  if (def == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (TR_DEFERRED_CONTEXT));
      return NULL;
    }

  def->next = NULL;
  def->prev = NULL;
  def->head = NULL;
  def->tail = NULL;
  def->savepoint_id = (void *) -1;

  if (tr_Deferred_activities == NULL)
    {
      tr_Deferred_activities = def;
      tr_Deferred_activities_tail = def;
    }
  else
    {
      tr_Deferred_activities_tail->next = def;
      def->prev = tr_Deferred_activities_tail;
    }

  return def;
}

/*
 * add_deferred_activities() - This adds a list of triggers to the current deferred activity context.
 *    return: error code
 *    triggers(in): trigger list
 *    current(in): associated target object
 *
 * Note:
 *    If a context has not been allocated, a new one is created.
 *    The triggers are appended to the context's trigger list.
 *    Each trigger is stamped with the current recursion level and the associated target object.
 */
static int
add_deferred_activities (TR_TRIGLIST * triggers, MOP current)
{
  TR_DEFERRED_CONTEXT *def;
  TR_TRIGLIST *t, *last;

  def = tr_Deferred_activities_tail;
  if (def == NULL)
    {
      def = add_deferred_activity_context ();
      if (def == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }

  /* tag the list entries with the target object */
  for (t = triggers, last = NULL; t != NULL; t = t->next)
    {
      last = t;
      t->target = current;
    }

  /* concatenate the activities to the master list */
  if (def->head == NULL)
    {
      def->head = triggers;
    }
  else
    {
      def->tail->next = triggers;
      triggers->prev = def->tail;
    }

  def->tail = last;

  return NO_ERROR;
}

/*
 * flush_deferred_activities() - Flushes any remaining entries on the deferred activity list.
 *    return: none
 *
 */
static void
flush_deferred_activities (void)
{
  TR_DEFERRED_CONTEXT *c, *next;

  for (c = tr_Deferred_activities, next = NULL; c != NULL; c = next)
    {
      next = c->next;
      tr_free_trigger_list (c->head);
      free_and_init (c);
    }

  tr_Deferred_activities = tr_Deferred_activities_tail = NULL;
}

/*
 * remove_deferred_activity() - This removes an element from the trigger list
 *                              of a deferred activity context.
 *    return: none
 *    context(in): activity context
 *    element(in): activity to remove
 *
 */
static void
remove_deferred_activity (TR_DEFERRED_CONTEXT * context, TR_TRIGLIST * element)
{
  if (context->tail == element)
    {
      context->tail = element->prev;
    }

  remove_trigger_list_element (&context->head, element);
}

/*
 * remove_deferred_context() - Removes an activity context from the global list
 *                             This can happen if the context's trigger list becomes empty.
 *    return: none
 *    context(in): context
 *
 */
static void
remove_deferred_context (TR_DEFERRED_CONTEXT * context)
{
  if (context->prev != NULL)
    {
      context->prev->next = context->next;
    }
  else
    {
      if (context->next == NULL)
	{
	  tr_Deferred_activities = tr_Deferred_activities_tail = NULL;
	}
      else
	{
	  tr_Deferred_activities = context->next;
	}
    }

  free_and_init (context);
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * tr_set_savepoint() - This establishes a new context for scheduling deferred trigger activities.
 *    return: error code
 *    savepoint_id(in): savepoint id
 *
 * Note:
 *    It will be called by the transaction manager whenever a savepoint is established.
 */
int
tr_set_savepoint (void *savepoint_id)
{
  TR_DEFERRED_CONTEXT *def;

  def = tr_Deferred_activities_tail;
  if (def != NULL && def->head != NULL)
    {
      /* mark this with the supplied savepoint id */
      def->savepoint_id = savepoint_id;

      /* build a new one on top of this */
      if (add_deferred_activity_context ())
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }
  return NO_ERROR;
}

/*
 * tr_abort_to_savepoint() - This aborts the activity contexts back to
 *                           a context with an id that matches the supplied id.
 *    return: error code
 *    savepoint_id(in): savepoint id to abort back to
 *
 */
int
tr_abort_to_savepoint (void *savepoint_id)
{
  TR_DEFERRED_CONTEXT *save, *prev;

  for (save = tr_Deferred_activities_tail, prev = NULL; save != NULL && save->savepoint_id != savepoint_id; save = prev)
    {
      prev = save->prev;
      /* throw away the scheduled triggers */
      tr_free_trigger_list (save->head);
      free_and_init (save);
    }

  if (save != NULL)
    {
      save->next = NULL;
    }

  return NO_ERROR;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/* TRIGGER STATE STRUCTURES */

/*
 * make_state() - Memory allocation function for TR_STATE.
 *    return: TR_STATE *
 *
 */
static TR_STATE *
make_state (void)
{
  TR_STATE *state;

  state = (TR_STATE *) malloc (sizeof (TR_STATE));
  if (state == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (TR_STATE));
      return NULL;
    }

  state->triggers = NULL;

  return state;
}

/*
 * free_state() - Frees a trigger state structure.
 *
 *    return: none
 *    state(in): state structure to free
 *
 */
static void
free_state (TR_STATE * state)
{
  if (state)
    {
      tr_free_trigger_list (state->triggers);
      free_and_init (state);
    }
}


/* TRIGGER INSTANCES */

/*
 * The trigger instance is used to store the trigger definition in the database.
 * When the trigger is brought into memory, it is converted into a run-time trigger structure for fast access.
 * See the trigger object map below.
 *
 */

/*
 * trigger_to_object() - This converts a trigger trigger into a database object
 *    return: trigger database object
 *    trigger(in/out): trigger structure
 *
 */
static DB_OBJECT *
trigger_to_object (TR_TRIGGER * trigger)
{
  DB_OBJECT *object_p, *class_p;
  DB_OTMPL *obt_p;
  DB_VALUE value;
  int save, err;
  MOBJ obj;

  AU_SAVE_AND_DISABLE (save);

  object_p = NULL;
  obt_p = NULL;

  class_p = db_find_class (TR_CLASS_NAME);
  if (class_p == NULL)
    {
      goto error;
    }

  obt_p = dbt_create_object_internal (class_p, false);
  if (obt_p == NULL)
    {
      goto error;
    }

  db_make_object (&value, trigger->owner);
  if (dbt_put_internal (obt_p, TR_ATT_OWNER, &value) != NO_ERROR)
    {
      goto error;
    }

  db_make_string (&value, trigger->name);
  if (dbt_put_internal (obt_p, TR_ATT_UNIQUE_NAME, &value) != NO_ERROR)
    {
      goto error;
    }

  db_make_string (&value, sm_remove_qualifier_name (trigger->name));
  if (dbt_put_internal (obt_p, TR_ATT_NAME, &value) != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, trigger->status);
  if (dbt_put_internal (obt_p, TR_ATT_STATUS, &value) != NO_ERROR)
    {
      goto error;
    }

  /* the priority attribute is a double, as tr_set_priority () stores it; a float would turn a large value
   * (e.g. one written by unloaddb after ALTER TRIGGER ... PRIORITY 1e300) into infinity */
  db_make_double (&value, trigger->priority);
  if (dbt_put_internal (obt_p, TR_ATT_PRIORITY, &value) != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, trigger->event);
  if (dbt_put_internal (obt_p, TR_ATT_EVENT, &value) != NO_ERROR)
    {
      goto error;
    }

  db_make_object (&value, trigger->class_mop);
  if (dbt_put_internal (obt_p, TR_ATT_CLASS, &value) != NO_ERROR)
    {
      goto error;
    }

  db_make_string (&value, trigger->attribute);
  if (dbt_put_internal (obt_p, TR_ATT_ATTRIBUTE, &value) != NO_ERROR)
    {
      goto error;
    }

  db_make_int (&value, trigger->class_attribute);
  if (dbt_put_internal (obt_p, TR_ATT_CLASS_ATTRIBUTE, &value) != NO_ERROR)
    {
      goto error;
    }

  if (trigger->condition != NULL)
    {
      db_make_int (&value, trigger->condition->type);
      if (dbt_put_internal (obt_p, TR_ATT_CONDITION_TYPE, &value) != NO_ERROR)
	{
	  goto error;
	}

      db_make_int (&value, trigger->condition->time);
      if (dbt_put_internal (obt_p, TR_ATT_CONDITION_TIME, &value) != NO_ERROR)
	{
	  goto error;
	}

      db_make_string (&value, trigger->condition->source);
      if (dbt_put_internal (obt_p, TR_ATT_CONDITION, &value) != NO_ERROR)
	{
	  goto error;
	}
    }

  if (trigger->action != NULL)
    {
      db_make_int (&value, trigger->action->type);
      if (dbt_put_internal (obt_p, TR_ATT_ACTION_TYPE, &value) != NO_ERROR)
	{
	  goto error;
	}

      db_make_int (&value, trigger->action->time);
      if (dbt_put_internal (obt_p, TR_ATT_ACTION_TIME, &value) != NO_ERROR)
	{
	  goto error;
	}

      db_make_string_copy (&value, trigger->action->source);
      err = dbt_put_internal (obt_p, TR_ATT_ACTION, &value);
      if (err != NO_ERROR)
	{
	  /* hack, try old name before aborting */
	  err = dbt_put_internal (obt_p, TR_ATT_ACTION_OLD, &value);
	  if (err != NO_ERROR)
	    {
	      pr_clear_value (&value);
	      goto error;
	    }
	}
      pr_clear_value (&value);
    }

  db_make_string_copy (&value, trigger->comment);
  err = dbt_put_internal (obt_p, TR_ATT_COMMENT, &value);
  pr_clear_value (&value);
  if (err != NO_ERROR)
    {
      goto error;
    }

  if (trigger->block_sp_name != NULL)
    {
      db_make_string_copy (&value, trigger->block_sp_name);
      err = dbt_put_internal (obt_p, TR_ATT_ACTION_BLOCK_SP, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

  if (trigger->block_source != NULL)
    {
      db_make_string_copy (&value, trigger->block_source);
      err = dbt_put_internal (obt_p, TR_ATT_ACTION_BLOCK, &value);
      pr_clear_value (&value);
      if (err != NO_ERROR)
	{
	  goto error;
	}
    }

  if (db_put_otmpl_timestamps (obt_p, true) != NO_ERROR)
    {
      goto error;
    }

  object_p = dbt_finish_object (obt_p);
  if (object_p != NULL)
    {
      trigger->object = object_p;
      obt_p = NULL;

      /* get the object CHN so we know this template is still valid; get dirty version, as we need lock for triggers fetch */
      if (au_fetch_instance_force (object_p, &obj, AU_FETCH_READ, LC_FETCH_DIRTY_VERSION) == 0)
	{
	  trigger->chn = WS_CHN (obj);
	}
      else
	{
	  /* shoudln't happen, make sure the trigger is disconnected */
	  trigger->object = NULL;
	  object_p = NULL;
	}
    }

error:
  if (obt_p != NULL)
    {
      dbt_abort_object (obt_p);
    }

  AU_RESTORE (save);
  return object_p;
}

/*
 * object_to_trigger() - This converts a trigger object from the database into a C structure.
 *    return: error code
 *    object(in): trigger object
 *    trigger(in/out): trigger structure to fill in
 *
 */
static int
object_to_trigger (DB_OBJECT * object, TR_TRIGGER * trigger)
{
  DB_VALUE value;
  int save;
  MOBJ obj;
  SM_CLASS *class_;
  const char *tmp;

  AU_SAVE_AND_DISABLE (save);

  /* initialize the trigger to a known default state */
  trigger->owner = NULL;
  trigger->object = object;
  trigger->name = NULL;
  trigger->status = TR_STATUS_INVALID;
  trigger->priority = TR_LOWEST_PRIORITY;
  trigger->event = TR_EVENT_NULL;
  trigger->class_mop = NULL;
  trigger->attribute = NULL;
  trigger->condition = NULL;
  trigger->action = NULL;
  trigger->comment = NULL;
  trigger->block_sp_name = NULL;
  trigger->block_source = NULL;

  /*
   * Save the cache coherency number so we know when to re-calculate the
   * cache. Get the last dirty version.
   */
  if (locator_refresh_class_of_instance (object) != NO_ERROR
      || au_fetch_instance_force (object, &obj, AU_FETCH_READ, TM_TRAN_READ_FETCH_VERSION ()))
    {
      goto error;
    }

  trigger->chn = WS_CHN (obj);

  /* OWNER */
  if (db_get (object, TR_ATT_OWNER, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_OBJECT)
    {
      if (DB_IS_NULL (&value))
	{
	  trigger->owner = NULL;
	}
      else
	{
	  trigger->owner = db_get_object (&value);
	}
    }

  /* NAME */
  if (db_get (object, TR_ATT_UNIQUE_NAME, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_STRING && !DB_IS_NULL (&value))
    {
      tmp = db_get_string (&value);
      if (tmp)
	{
	  trigger->name = strdup (tmp);
	}
    }
  db_value_clear (&value);

  /* STATUS */
  if (db_get (object, TR_ATT_STATUS, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER)
    {
      trigger->status = (DB_TRIGGER_STATUS) db_get_int (&value);
    }

  /* PRIORITY */
  if (db_get (object, TR_ATT_PRIORITY, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_DOUBLE)
    {
      trigger->priority = db_get_double (&value);
    }

  /* EVENT */
  if (db_get (object, TR_ATT_EVENT, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER)
    {
      trigger->event = (DB_TRIGGER_EVENT) db_get_int (&value);
    }

  /* CLASS */
  if (db_get (object, TR_ATT_CLASS, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_OBJECT)
    {
      if (DB_IS_NULL (&value))
	{
	  trigger->class_mop = NULL;
	}
      else
	{
	  trigger->class_mop = db_get_object (&value);
	}
      /*
       * Check to make sure the class is still available.  It is possible
       * that the class can be deleted and it wasn't possible to inform
       * the associated trigger objects of that fact.
       */
      if (trigger->class_mop != NULL)
	{
	  if (au_fetch_class_force (trigger->class_mop, &class_, AU_FETCH_READ) == ER_HEAP_UNKNOWN_OBJECT)
	    {
	      trigger->status = TR_STATUS_INVALID;
	    }
	}
    }

  /* ATTRIBUTE */
  if (db_get (object, TR_ATT_ATTRIBUTE, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_STRING && !DB_IS_NULL (&value))
    {
      tmp = db_get_string (&value);
      if (tmp)
	{
	  trigger->attribute = strdup (tmp);
	}
    }

  db_value_clear (&value);

  /* CLASS ATTRIBUTE */
  if (db_get (object, TR_ATT_CLASS_ATTRIBUTE, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER)
    {
      trigger->class_attribute = db_get_int (&value);
    }

  /* CONDITION TYPE */
  if (db_get (object, TR_ATT_CONDITION_TYPE, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER)
    {
      trigger->condition = make_activity ();
      if (trigger->condition == NULL)
	{
	  goto error;
	}

      trigger->condition->type = (DB_TRIGGER_ACTION) db_get_int (&value);

      /* CONDITION TIME */
      if (db_get (object, TR_ATT_CONDITION_TIME, &value))
	{
	  goto error;
	}

      if (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER)
	{
	  trigger->condition->time = (DB_TRIGGER_TIME) db_get_int (&value);
	}

      /* CONDITION SOURCE */
      if (db_get (object, TR_ATT_CONDITION, &value))
	{
	  goto error;
	}

      if (DB_VALUE_TYPE (&value) == DB_TYPE_STRING && !DB_IS_NULL (&value))
	{
	  tmp = db_get_string (&value);
	  if (tmp)
	    {
	      trigger->condition->source = strdup (tmp);
	    }
	}
      db_value_clear (&value);
    }

  /* ACTION TYPE */
  if (db_get (object, TR_ATT_ACTION_TYPE, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER)
    {
      trigger->action = make_activity ();
      if (trigger->action == NULL)
	{
	  goto error;
	}

      trigger->action->type = (DB_TRIGGER_ACTION) db_get_int (&value);

      /* ACTION TIME */
      if (db_get (object, TR_ATT_ACTION_TIME, &value))
	{
	  goto error;
	}

      if (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER)
	{
	  trigger->action->time = (DB_TRIGGER_TIME) db_get_int (&value);
	}

      /* ACTION SOURCE */
      if (db_get (object, TR_ATT_ACTION, &value))
	{
	  /* hack, try old name if error */
	  if (db_get (object, TR_ATT_ACTION_OLD, &value))
	    {
	      goto error;
	    }
	}

      if (DB_VALUE_TYPE (&value) == DB_TYPE_STRING && !DB_IS_NULL (&value))
	{
	  tmp = db_get_string (&value);
	  if (tmp)
	    {
	      trigger->action->source = strdup (tmp);
	    }
	}
      db_value_clear (&value);
    }

  /* COMMENT */
  if (db_get (object, TR_ATT_COMMENT, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_STRING && !DB_IS_NULL (&value))
    {
      tmp = db_get_string (&value);
      if (tmp != NULL)
	{
	  trigger->comment = strdup (tmp);
	}
    }
  db_value_clear (&value);

  /* ACTION_BLOCK_SP, ACTION_BLOCK: set only for a PL/CSQL block action */
  if (db_get (object, TR_ATT_ACTION_BLOCK_SP, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_STRING && !DB_IS_NULL (&value))
    {
      tmp = db_get_string (&value);
      if (tmp != NULL)
	{
	  trigger->block_sp_name = strdup (tmp);
	}
    }
  db_value_clear (&value);

  if (db_get (object, TR_ATT_ACTION_BLOCK, &value))
    {
      goto error;
    }

  if (DB_VALUE_TYPE (&value) == DB_TYPE_STRING && !DB_IS_NULL (&value))
    {
      tmp = db_get_string (&value);
      if (tmp != NULL)
	{
	  trigger->block_source = strdup (tmp);
	}
    }
  db_value_clear (&value);

  AU_RESTORE (save);
  return NO_ERROR;

error:
  AU_RESTORE (save);

  assert (er_errid () != NO_ERROR);
  return er_errid ();
}


/* EXPRESSION COMPILATION */

/*
 * tr_decide_action_time() - Decides the time the action of a trigger runs at.
 *    return: action time
 *    cond_time(in): condition time of the statement, or TR_TIME_NULL
 *    action_time(in): action time of the statement, or TR_TIME_NULL
 *
 * Note:
 *    An action without a time runs at the time of the condition.
 *    It runs after the event when the condition has no time either.
 */
DB_TRIGGER_TIME
tr_decide_action_time (DB_TRIGGER_TIME cond_time, DB_TRIGGER_TIME action_time)
{
  if (action_time != TR_TIME_NULL)
    {
      return action_time;
    }

  return (cond_time != TR_TIME_NULL) ? cond_time : TR_TIME_AFTER;
}

/*
 * tr_get_reference_names() - Returns the correlation names an action of a trigger can refer to.
 *    return: none
 *    event(in): trigger event
 *    time(in): action time
 *    curname(out): name of the current instance, or NULL
 *    tempname(out): name of the new or old instance, or NULL
 *
 * Note:
 *    The names are "obj" and "new" or "old".
 *    When mysql_trigger_correlation_names is set, they are "new" and "old" as MySQL names them.
 *    They depend on the event, the action time and that parameter only.
 *    So a trigger that is being created can ask for them before it exists.
 */
void
tr_get_reference_names (DB_TRIGGER_EVENT event, DB_TRIGGER_TIME time, const char **curname, const char **tempname)
{
  *curname = NULL;
  *tempname = NULL;

  if (!prm_get_bool_value (PRM_ID_MYSQL_TRIGGER_CORRELATION_NAMES))
    {
      switch (event)
	{
	case TR_EVENT_INSERT:
	  switch (time)
	    {
	    case TR_TIME_BEFORE:
	      *tempname = NEW_REFERENCE_NAME;
	      break;
	    case TR_TIME_AFTER:
	    case TR_TIME_DEFERRED:
	      *curname = OBJ_REFERENCE_NAME;
	      break;
	    default:
	      break;
	    }
	  break;

	case TR_EVENT_UPDATE:
	  switch (time)
	    {
	    case TR_TIME_BEFORE:
	      *curname = OBJ_REFERENCE_NAME;
	      *tempname = NEW_REFERENCE_NAME;
	      break;
	    case TR_TIME_AFTER:
	      *curname = OBJ_REFERENCE_NAME;
	      *tempname = OLD_REFERENCE_NAME;
	      break;
	    case TR_TIME_DEFERRED:
	      *curname = OBJ_REFERENCE_NAME;
	      break;
	    default:
	      break;
	    }
	  break;

	case TR_EVENT_DELETE:
	  switch (time)
	    {
	    case TR_TIME_BEFORE:
	      *curname = OBJ_REFERENCE_NAME;
	      break;
	    case TR_TIME_AFTER:
	    case TR_TIME_DEFERRED:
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
      switch (event)
	{
	case TR_EVENT_INSERT:
	  switch (time)
	    {
	    case TR_TIME_BEFORE:
	      *tempname = NEW_REFERENCE_NAME;
	      break;
	    case TR_TIME_AFTER:
	    case TR_TIME_DEFERRED:
	      *curname = NEW_REFERENCE_NAME;
	      break;
	    default:
	      break;
	    }
	  break;

	case TR_EVENT_UPDATE:
	  switch (time)
	    {
	    case TR_TIME_BEFORE:
	      *curname = OLD_REFERENCE_NAME;
	      *tempname = NEW_REFERENCE_NAME;
	      break;
	    case TR_TIME_AFTER:
	      *curname = NEW_REFERENCE_NAME;
	      *tempname = OLD_REFERENCE_NAME;
	      break;
	    case TR_TIME_DEFERRED:
	      *curname = NEW_REFERENCE_NAME;
	      break;
	    default:
	      break;
	    }
	  break;

	case TR_EVENT_DELETE:
	  switch (time)
	    {
	    case TR_TIME_BEFORE:
	      *curname = OLD_REFERENCE_NAME;
	      break;
	    case TR_TIME_AFTER:
	    case TR_TIME_DEFERRED:
	      break;
	    default:
	      break;
	    }
	  break;

	default:
	  break;
	}
    }
}

/*
 * block_type_is_supported() - Tells whether an attribute of the type can be read through a
 *                             correlation name of a block action.
 *    return: true when PL/CSQL can take the type
 *    type(in): attribute type
 *
 * Note:
 *    The list follows DBTypeAdapter.isSupported () in the PL server.
 *    NULL and RESULTSET are left out, as no column has them.
 *    A type that is not in it cannot be a column of the cursor that declares a correlation name.
 */
static bool
block_type_is_supported (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_NUMERIC:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_DATETIME:
      return true;
    default:
      return false;
    }
}

/*
 * block_field_type() - Writes the PL/CSQL type that a record field of a block action is declared
 *                      with for an attribute.
 *    return: none
 *    domain(in): domain of the attribute
 *    type_name(in): type name of pr_type_name () for the type of the domain
 *    buf(out): the type
 *    size(in): size of buf
 *
 * Note:
 *    A field is declared with the type name alone, as a parameter of a procedure is.
 *    The column can get longer or more precise later, and the procedure is not made again then.
 *    CHAR is the exception. CHAR alone is CHAR(1), so it keeps the length of the column.
 */
static void
block_field_type (TP_DOMAIN * domain, const char *type_name, char *buf, int size)
{
  if (TP_DOMAIN_TYPE (domain) == DB_TYPE_CHAR)
    {
      snprintf (buf, size, "%s(%d)", type_name, domain->precision);
    }
  else
    {
      snprintf (buf, size, "%s", type_name);
    }
}

/*
 * tr_get_block_action_columns() - Lists the columns of a class that a PL/CSQL block action can read
 *                                 through a correlation name.
 *    return: error code
 *    class_mop(in): class the trigger is defined on
 *    columns(out): array of the columns, in the definition order, or NULL when there is none
 *    count(out): number of the columns
 *
 * Note:
 *    The columns are the instance and shared attributes whose type PL/CSQL accepts.
 *    The names point into the class, so they are to be used before the class can be decached.
 *    The parameter type names are the ones of pr_type_name ().
 *    The caller frees the array alone, with free_and_init ().
 */
int
tr_get_block_action_columns (DB_OBJECT * class_mop, TR_BLOCK_COLUMN ** columns, int *count)
{
  SM_CLASS *class_;
  SM_ATTRIBUTE *att;
  TR_BLOCK_COLUMN *list;
  const char *type_name;
  int n;
  int error;

  assert (columns != NULL && count != NULL);

  *columns = NULL;
  *count = 0;

  error = au_fetch_class (class_mop, &class_, AU_FETCH_READ, AU_SELECT);
  if (error != NO_ERROR)
    {
      return error;
    }

  n = 0;
  for (att = class_->ordered_attributes; att != NULL; att = att->order_link)
    {
      if (block_type_is_supported (TP_DOMAIN_TYPE (att->domain)))
	{
	  n++;
	}
    }

  if (n == 0)
    {
      return NO_ERROR;
    }

  list = (TR_BLOCK_COLUMN *) malloc (sizeof (TR_BLOCK_COLUMN) * n);
  if (list == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (TR_BLOCK_COLUMN) * n);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  n = 0;
  for (att = class_->ordered_attributes; att != NULL; att = att->order_link)
    {
      if (block_type_is_supported (TP_DOMAIN_TYPE (att->domain)))
	{
	  type_name = pr_type_name (TP_DOMAIN_TYPE (att->domain));
	  list[n].name = att->header.name;
	  list[n].type_name = type_name;
	  block_field_type (att->domain, type_name, list[n].field_type, sizeof (list[n].field_type));
	  n++;
	}
    }

  *columns = list;
  *count = n;

  return NO_ERROR;
}

/*
 * compile_trigger_activity() - This is used to compile the condition or action expressions of a trigger.
 *    return: error code
 *    trigger(in): trigger being updated
 *    activity(in): activity to compile
 *    with_evaluate(in):
 *    at_create(in): true when CREATE TRIGGER compiles it
 *
 * Note:
 *    Normally this is done once and then left cached in the trigger structure
 *    It will be recompiled if the trigger object is changed in any way.
 *    This is detected by examining the cache coherency number for the trigger object.
 *    When this changes the cache (including the parse trees) will be flushed and the parse trees will be generated again.
 *    Parse trees must also be generated after a trigger has been loaded from disk for the first time.
 */
static int
compile_trigger_activity (TR_TRIGGER * trigger, TR_ACTIVITY * activity, int with_evaluate, bool at_create)
{
  int error = NO_ERROR;
  const char *curname, *tempname;
  DB_OBJECT *class_mop;
  char *text;
  int length;
  PT_NODE *err;
  int stmt, line, column;
  const char *msg;
  PT_NODE **node_ptr;
  int save;

  if (activity != NULL && activity->type == TR_ACT_EXPRESSION && activity->source != NULL)
    {
      free_compiled_statement (activity);

      /* build a string suitable for compilation */
      if (!with_evaluate)
	{
	  text = activity->source;
	}
      else
	{
	  length = strlen (EVAL_PREFIX) + strlen (activity->source) + strlen (EVAL_SUFFIX) + 1;
	  text = (char *) malloc (length);
	  if (text == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) length);
	      return er_errid ();
	    }
	  strcpy (text, EVAL_PREFIX);
	  strcat (text, activity->source);
	  strcat (text, EVAL_SUFFIX);
	}

      /* get a parser for this statement */
      activity->parser = parser_create_parser ();
      if (activity->parser == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}

      tr_get_reference_names (trigger->event, activity->time, &curname, &tempname);

      /*
       * The pt_ interface doesn't like the first name to be NULL and the second name to be non-NULL.
       * For cases like BEFORE INSERT where we have a temp object but no "real" object, shift the tempname down to the curname.
       * Must remember to do the same thing when the objects are passed to pt_exec_trigger_stmt()
       */

      if (curname == NULL)
	{
	  curname = tempname;
	  tempname = NULL;
	}

      /*
       * if both correlation names are NULL, don't pass in the class pointer
       * because it adds an empty FROM clause to the expression which results in compile errors
       */
      class_mop = ((curname == NULL && tempname == NULL) ? NULL : trigger->class_mop);

      /* the statement that fires a row trigger runs with the authorization check off */
      AU_SAVE_AND_ENABLE (save);
      activity->statement =
	pt_compile_trigger_stmt ((PARSER_CONTEXT *) activity->parser, text, class_mop, curname, tempname,
				 &activity->source, with_evaluate, at_create);
      AU_RESTORE (save);
      if (activity->statement == NULL || pt_has_error ((PARSER_CONTEXT *) activity->parser))
	{
	  error = er_errid ();
	  /* Do not overwrite UNILATERALLY ABORTED error */
	  if (!ER_IS_ABORTED_DUE_TO_DEADLOCK (error))
	    {
	      err = pt_get_errors ((PARSER_CONTEXT *) activity->parser);
	      if (err == NULL)
		{
		  /* missing compiler error list */
		  error = ER_TR_INTERNAL_ERROR;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
		}
	      else
		{
		  error = ER_EMERGENCY_ERROR;
		  while (err != NULL)
		    {
		      err = pt_get_next_error (err, &stmt, &line, &column, &msg);
		      er_set (ER_SYNTAX_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, msg);
		    }

		  /* package up the last error into a general trigger error */
		  error = (with_evaluate) ? ER_TR_CONDITION_COMPILE : ER_TR_ACTION_COMPILE;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 2, trigger->name, msg);
		}
	    }

	  /*
	   * since we had a problem with the compilation, don't leave
	   * the parser hanging around in the trigger cache
	   */
	  free_compiled_statement (activity);
	}
      else
	{
	  /* the owner of the trigger may have no right on its class, which is not an error */
	  er_clear ();
	}

      if (activity->statement)
	{
	  /*
	   * We can't allow the user to have a before insert trigger that uses the OID of the new value.
	   * i.e. they can reference "new.a" but not "new".  Let's walk the statement and look for this case.
	   */
	  if (trigger->event == TR_EVENT_INSERT && activity->time == TR_TIME_BEFORE)
	    {
	      node_ptr = &((PT_NODE *) activity->statement)->info.scope.stmt;
	      *node_ptr =
		parser_walk_tree ((PARSER_CONTEXT *) activity->parser, *node_ptr, NULL, NULL, tr_check_correlation,
				  NULL);
	      if (pt_has_error ((PARSER_CONTEXT *) activity->parser))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_CORRELATION_ERROR, 0);
		  error = er_errid ();
		  free_compiled_statement (activity);
		}
	    }
	}

      /* free the computed string */
      if (with_evaluate)
	{
	  free_and_init (text);
	}
    }

  return error;
}

/*
 * is_merge_action() - Check whether a compiled trigger action is a MERGE.
 *    return: true if it is
 *    statement(in): the PT_SCOPE node made by pt_compile_trigger_stmt()
 */
static bool
is_merge_action (PT_NODE * statement)
{
  PT_NODE *stmt = statement != NULL ? statement->info.scope.stmt : NULL;

  return (stmt != NULL && stmt->node_type == PT_TRIGGER_ACTION && stmt->info.trigger_action.expression != NULL
	  && stmt->info.trigger_action.expression->node_type == PT_MERGE);
}

/*
 * free_stale_statement() - Free the compiled statement of an activity if a class it refers to has changed.
 *    return: error code
 *    activity(in/out): activity
 *
 * Note:
 *    The compiled statement is bound to the classes resolved at compile time, so it would not follow a later change.
 */
static int
free_stale_statement (TR_ACTIVITY * activity)
{
  int error = NO_ERROR;

  /* a nested firing may run inside the statement this would free */
  if (activity->parser == NULL || activity->in_use > 0)
    {
      return NO_ERROR;
    }

  switch (pt_has_modified_class ((PARSER_CONTEXT *) activity->parser, (PT_NODE *) activity->statement))
    {
    case DB_CLASS_NOT_MODIFIED:
      break;

    case DB_CLASS_MODIFIED:
      /* a dropped class leaves ER_HEAP_UNKNOWN_OBJECT behind */
      er_clear ();
      free_compiled_statement (activity);
      break;

    default:
      ASSERT_ERROR_AND_SET (error);
      break;
    }

  return error;
}

/* TRIGGER STRUCTURE & OBJECT MAP */


/*
 * validate_trigger() - This is used to check the validity of a cached trigger structure.
 *    return: error code
 *    trigger(in/out): trigger structure
 *
 * Note:
 *    This is used to check the validity of a cached trigger structure.
 *    It should be called once before any API level trigger operation takes place.
 *    It also checks "quickly" to see if the associated trigger instance was modified since the last time the trigger
 *    was cached. This could be faster.
 */
static int
validate_trigger (TR_TRIGGER * trigger)
{
  MOBJ obj;
  TR_TRIGGER new_trigger;
  int error;

  /*
   * should have a quicker lock check mechanism, could call
   * locator directly here if it speeds things up
   * Get the current version, not the latest one.
   */

  if (au_fetch_instance_force (trigger->object, &obj, AU_FETCH_READ, TM_TRAN_READ_FETCH_VERSION ()))
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  if (trigger->chn != WS_CHN (obj))
    {
      /* cache coherency numbers have changed, recache */

      if (object_to_trigger (trigger->object, &new_trigger))
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}

      tr_clear_trigger (trigger);
      *trigger = new_trigger;
    }

  return NO_ERROR;
}

/*
 * trigger_activity_in_use() - Checks whether the action or the condition of a trigger is being run.
 *    return: true if either of them is in use
 *    trigger(in): trigger structure
 *
 * Note:
 *    Reading the trigger again or changing its cache frees its activities, which a nested firing may still be running.
 */
static bool
trigger_activity_in_use (TR_TRIGGER * trigger)
{
  return ((trigger->action != NULL && trigger->action->in_use > 0)
	  || (trigger->condition != NULL && trigger->condition->in_use > 0));
}

/*
 * tr_make_block_procedure_call() - Makes the action that calls the internal procedure of
 *                                  a PL/CSQL block action.
 *    return: error code
 *    sp_name(in): procedure name qualified with its owner
 *    arguments(in): arguments of the call without the parentheses, or NULL when there is none
 *    call(out): the action, to be freed with free_and_init
 *
 * Note:
 *    The trigger is made and its owner is changed with the same text.
 *    The text is in lowercase as the parser prints it.
 *    So changing the owner stores the same text as creating.
 *    The owner name is quoted, as it may be a reserved word.
 *    The arguments are written as they are given. The caller gives them as the parser prints them.
 */
int
tr_make_block_procedure_call (const char *sp_name, const char *arguments, char **call)
{
  const char *name;
  char *buf;
  int owner_len;
  size_t size;

  *call = NULL;

  /*
   * An empty name gives NULL.
   * A name without an owner gives the name itself, or follows an empty owner.
   */
  name = sm_remove_qualifier_name (sp_name);
  if (name == NULL || name <= sp_name + 1)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_INTERNAL_ERROR, 1, sp_name != NULL ? sp_name : "");
      return ER_TR_INTERNAL_ERROR;
    }
  owner_len = (int) (name - sp_name) - 1;

  if (arguments == NULL)
    {
      arguments = "";
    }

  /* the dot between the owner and the name is not written */
  size = strlen ("call [].[]()") + strlen (sp_name) - 1 + strlen (arguments) + 1;
  buf = (char *) malloc (size);
  if (buf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  snprintf (buf, size, "call [%.*s].[%s](%s)", owner_len, sp_name, name, arguments);

  *call = buf;

  return NO_ERROR;
}

/*
 * block_call_has_arguments() - Checks whether the call of a PL/CSQL block action passes arguments.
 *    return: true if the action of the trigger is such a call with arguments
 *    trigger(in): trigger structure
 */
static bool
block_call_has_arguments (TR_TRIGGER * trigger)
{
  const char *source;
  size_t source_len;
  size_t prefix_len;

  if (trigger->block_sp_name == NULL || trigger->action == NULL || trigger->action->source == NULL)
    {
      return false;
    }

  /* the arguments follow the name of the procedure, as tr_make_block_procedure_call writes it */
  source = trigger->action->source;
  source_len = strlen (source);
  prefix_len = strlen ("call [].[](") + strlen (trigger->block_sp_name) - 1;

  return source_len > prefix_len && source[prefix_len] != ')';
}

/*
 * reload_moved_block_trigger() - Reads a trigger again when the procedure of its PL/CSQL block action is gone.
 *    return: error code
 *    trigger(in/out): trigger structure
 *    moved(out): true if the trigger was read again and the action is to be run again
 *
 * Note:
 *    The procedure is named after the trigger owner, so changing the owner renames it.
 *    A cached trigger keeps calling the old name until it is read again.
 *    This happens when another transaction changed the owner after the trigger was cached,
 *    and when a running action changed the owner of its own trigger.
 *    Nothing is done while the procedure under the cached name exists.
 *    An error raised inside the block is then not taken for a moved procedure.
 *    The error of the failed call or compiling is kept here. The caller clears it when the procedure has moved.
 *    An error in reading the trigger again replaces it and is returned.
 *    Reading the trigger again frees the cached action, so the action is run again from the trigger read again
 *    even when its procedure keeps the name, for example when the lookup itself failed.
 */
static int
reload_moved_block_trigger (TR_TRIGGER * trigger, bool * moved)
{
  TR_ACTIVITY *old_action;
  int save;
  int error = NO_ERROR;

  *moved = false;

  if (trigger->block_sp_name == NULL || trigger->action == NULL || trigger_activity_in_use (trigger))
    {
      return NO_ERROR;
    }

  er_stack_push ();

  AU_SAVE_AND_DISABLE (save);

  /* an error raised inside the block may say the same, while the procedure itself is still there */
  if (jsp_find_stored_procedure (trigger->block_sp_name, DB_AUTH_NONE) == NULL)
    {
      /* the new structure is made before the old one is freed, so a new action never takes the old address */
      old_action = trigger->action;
      error = validate_trigger (trigger);
      if (error == NO_ERROR && trigger->action != old_action)
	{
	  *moved = true;
	}
    }
  AU_RESTORE (save);

  if (error != NO_ERROR)
    {
      er_stack_pop_and_keep_error ();
    }
  else
    {
      er_stack_pop ();
    }

  return error;
}

/*
 * follow_reloaded_block_trigger() - Prepares to run the action of a trigger read again by reload_moved_block_trigger.
 *    return: error code
 *    trigger(in): trigger structure read again
 *    act(out): action of the trigger read again
 *    skip(out): true if the trigger read again is not to be run
 *
 * Note:
 *    The trigger may have been made inactive along with the owner change.
 *    The action is run as the new owner. execute_activity sets the user back after the action.
 */
static int
follow_reloaded_block_trigger (TR_TRIGGER * trigger, TR_ACTIVITY ** act, bool * skip)
{
  *skip = (trigger->status != TR_STATUS_ACTIVE);
  if (*skip)
    {
      return NO_ERROR;
    }

  *act = trigger->action;

  return AU_SET_USER (trigger->owner);
}

/*
 * tr_map_trigger() - This creates a trigger cache structure for a trigger instance and optionally validates the cache.
 *    return: trigger structure
 *    object(in): trigger object handle
 *    fetch(in): non-zero if the cache is to be updated
 *
 * Note:
 *    This creates a trigger cache structure for a trigger instance and optionally validates the cache.
 *    This is used whenever a trigger object handle needs to be mapped into a trigger structure.
 *    The structure will be created if one has not yet been allocated.
 *    This is called by the schema manager when a class is loaded in order to build the class trigger cache list.
 *    In this case, the fetch flag is off so we don't cause recursive fetches during the transformation of the class object.
 *    It is also called by the trigger API functions which take MOPs as arguments but which need to convert these
 *    to the run-time trigger structures.
 *    In these cases, the fetch flag is set because the trigger will need to be immediately validated.
 *
 */
TR_TRIGGER *
tr_map_trigger (DB_OBJECT * object, int fetch)
{
  TR_TRIGGER *trigger = NULL;

  trigger = (TR_TRIGGER *) mht_get (tr_object_map, (void *) object);
  if (trigger != NULL)
    {
      if (fetch && validate_trigger (trigger) != NO_ERROR)
	{
	  trigger = NULL;
	}
    }
  else
    {
      trigger = tr_make_trigger ();
      if (trigger != NULL)
	{
	  if (object_to_trigger (object, trigger) != NO_ERROR)
	    {
	      free_trigger (trigger);
	      trigger = NULL;
	    }
	  else
	    {
	      if (mht_put (tr_object_map, object, trigger) == NULL)
		{
		  free_trigger (trigger);
		  trigger = NULL;
		}
	    }
	}
    }

  return trigger;
}

/*
 * tr_unmap_trigger() - This is used to release a reference to a trigger structure.
 *    return: error code
 *    trigger(in): trigger structure
 *
 * Note:
 *    This is used to release a reference to a trigger structure.
 *    The trigger can be removed from the mapping table and freed.
 *    This MUST ONLY be called if the caller knows that there will be no other references to this trigger structure.
 *    This is the case for most class triggers.
 *    If this cannot be guaranteed, the trigger can simply be left in the mapping table and it will be freed during shutdown.
 *
 */
int
tr_unmap_trigger (TR_TRIGGER * trigger)
{
  int error = NO_ERROR;

  /* better make damn sure that the caller is the only one that could be referencing this trigger structure */
  if (mht_rem (tr_object_map, trigger->object, NULL, NULL) != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error);
    }

  return error;
}

/* USER TRIGGER CACHE */

/*
 * tr_invalidate_user_cache() - Marks the user trigger cache to be rebuilt on its next use
 *    return: none
 */
void
tr_invalidate_user_cache (void)
{
  tr_User_triggers_valid = 0;
}

/*
 * tr_mark_user_triggers_modified() - Marks the user triggers as changed by the current transaction
 *    return: none
 */
void
tr_mark_user_triggers_modified (void)
{
  tr_User_triggers_modified = 1;
  tr_invalidate_user_cache ();
}

/*
 * get_user_trigger_objects() - This is used to build and return a list of all the user triggers currently defined
 *    return: error code
 *    event(in): event type
 *    active_filter(in): non-zero to filter out inactive triggers
 *    trigger_list(in/out): returned list of trigger obects
 *
 */
static int
get_user_trigger_objects (DB_TRIGGER_EVENT event, bool active_filter, DB_OBJLIST ** trigger_list)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  DB_OBJLIST *objects = NULL, *o;
  int save;

  *trigger_list = NULL;

  if (Au_user == NULL)
    {
      return NO_ERROR;
    }

  AU_SAVE_AND_DISABLE (save);

  error = find_user_trigger_objects (&objects);
  for (o = objects; o != NULL && error == NO_ERROR; o = o->next)
    {
      error = tr_map_trigger_if_exists (o->op, &trigger);
      if (trigger != NULL && (!active_filter || trigger->status == TR_STATUS_ACTIVE)
	  && (event == TR_EVENT_NULL || trigger->event == event))
	{
	  error = ml_ext_add (trigger_list, o->op, NULL);
	}
    }
  AU_RESTORE (save);

  if (objects != NULL)
    {
      ml_free (objects);
    }

  if (error != NO_ERROR && *trigger_list != NULL)
    {
      ml_ext_free (*trigger_list);
      *trigger_list = NULL;
    }

  return error;
}

/*
 * tr_update_user_cache() - This is used to establish the user trigger cache
 *    return: error
 *
 * Note:
 *    It goes through the trigger objects defined for the user, maps them to trigger objects and
 *    stores them on specific lists for quick access.
 */
int
tr_update_user_cache (void)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  DB_OBJLIST *objects = NULL, *o;
  int save;

  tr_User_triggers_valid = 0;
  if (tr_User_triggers != NULL)
    {
      tr_free_trigger_list (tr_User_triggers);
      tr_User_triggers = NULL;
    }

  if (Au_user == NULL)
    {
      tr_User_triggers_valid = 1;
      return NO_ERROR;
    }

  AU_SAVE_AND_DISABLE (save);

  error = find_user_trigger_objects (&objects);
  for (o = objects; o != NULL && error == NO_ERROR; o = o->next)
    {
      error = tr_map_trigger_if_exists (o->op, &trigger);
      if (trigger != NULL)
	{
	  error = insert_trigger_list (&tr_User_triggers, trigger);
	}
    }
  AU_RESTORE (save);

  if (objects != NULL)
    {
      ml_free (objects);
    }

  if (error == NO_ERROR)
    {
      tr_User_triggers_valid = 1;
    }
  else if (tr_User_triggers != NULL)
    {
      tr_free_trigger_list (tr_User_triggers);
      tr_User_triggers = NULL;
    }

  return error;
}

/* SCHEMA CACHE */

/*
 * Pointers to trigger cache structures are placed directly in the schema structures
 * so that the triggers for a particular class/attribute can be quickly located.
 *
 */

/*
 * tr_make_schema_cache() - This creates a schema class structure
 *    return: schema cache structure
 *    type(in): type of cache to create
 *    objects(in): initial list of schema objects
 *
 * Note:
 *    This creates a schema class structure.  The length of the cache array will vary depending on the type of the cache.
 *    Since these are going to be attached to class objects and may not get freed unless the class is specifically flushed,
 *    we allocate them in the workspace rather than using malloc so we don't get a bunch of dangling allocation references
 *    when we shut down.
 */
TR_SCHEMA_CACHE *
tr_make_schema_cache (TR_CACHE_TYPE type, DB_OBJLIST * objects)
{
  TR_SCHEMA_CACHE *cache = NULL;
  int elements, size, i;

  if (type == TR_CACHE_CLASS)
    {
      elements = TR_MAX_CLASS_TRIGGERS;
    }
  else
    {
      elements = TR_MAX_ATTRIBUTE_TRIGGERS;
    }

  /* there is already space for one ponter in the structure so decrement the element count multiplier */
  size = sizeof (TR_SCHEMA_CACHE) + (sizeof (TR_TRIGLIST *) * (elements - 1));
  cache = (TR_SCHEMA_CACHE *) db_ws_alloc (size);
  if (cache == NULL)
    {
      return NULL;
    }

  cache->objects = objects;
  cache->compiled = 0;
  cache->array_length = elements;
  for (i = 0; i < elements; i++)
    {
      cache->triggers[i] = NULL;
    }

  /* add it to the global list */
  cache->next = tr_Schema_caches;
  tr_Schema_caches = cache;

  return cache;
}

/*
 * tr_copy_schema_cache() - This is called by the schema manager during class flattening
 *    return: new cache
 *    cache(in): cache to copy
 *    filter_class(in): non-null if filtering triggers
 *
 * Note:
 *    It creates a copy of an existing schema cache.  Don't bother compiling it at this time, just copy the trigger
 *    object list and let it get compiled the next time the class is referenced.
 *    If the filter_class is non-NULL, the copied cache will contain only triggers that are defined with targets
 *    directly on the filter_class.  This is used to filter out triggers in the cache that were inherited from super classes.
 */
TR_SCHEMA_CACHE *
tr_copy_schema_cache (TR_SCHEMA_CACHE * cache, MOP filter_class)
{
  TR_SCHEMA_CACHE *new_ent;
  TR_TRIGGER *trigger;
  TR_CACHE_TYPE type;
  DB_OBJLIST *obj_list;

  if (cache == NULL)
    {
      return NULL;
    }

  new_ent = NULL;

  type = (cache->array_length == TR_MAX_CLASS_TRIGGERS) ? TR_CACHE_CLASS : TR_CACHE_ATTRIBUTE;

  new_ent = tr_make_schema_cache (type, NULL);
  if (new_ent == NULL)
    {
      return NULL;
    }

  if (cache->objects != NULL)
    {
      if (filter_class == NULL)
	{
	  new_ent->objects = ml_copy (cache->objects);
	  if (new_ent->objects == NULL)
	    {
	      goto abort_it;
	    }
	}
      else
	{
	  for (obj_list = cache->objects; obj_list != NULL; obj_list = obj_list->next)
	    {
	      trigger = tr_map_trigger (obj_list->op, 1);
	      if (trigger == NULL)
		{
		  goto abort_it;
		}

	      if (trigger->class_mop == filter_class)
		{
		  if (ml_add (&new_ent->objects, obj_list->op, NULL))
		    {
		      goto abort_it;
		    }
		}
	    }
	}
    }

  return new_ent;

abort_it:
  if (new_ent != NULL)
    {
      tr_free_schema_cache (new_ent);
    }

  return NULL;
}

/*
 * tr_merge_schema_cache() - This is a support routine called by the schema manager during class flattening.
 *    return: error code
 *    dest(in): destination cache
 *    src(in): source cache
 *
 * Note:
 *    It will merge the contents of one trigger cache with another.
 */
int
tr_merge_schema_cache (TR_SCHEMA_CACHE * destination, TR_SCHEMA_CACHE * source)
{
  int error = NO_ERROR;
  DB_OBJLIST *obj_list;

  if (destination != NULL && source != NULL)
    {
      for (obj_list = source->objects; obj_list != NULL && !error; obj_list = obj_list->next)
	{
	  error = ml_add (&destination->objects, obj_list->op, NULL);
	}
    }

  return error;
}

/*
 * tr_empty_schema_cache() - Looks to see if a cache is empty.
 *    return: non-zero if the schema cache is empty
 *    cache(in):
 *
 */
int
tr_empty_schema_cache (TR_SCHEMA_CACHE * cache)
{
  return ((cache == NULL) || (cache->objects == NULL));
}

/*
 * tr_free_schema_cache() - This is called to free a schema cache.
 *    return: none
 *    cache(in): cache structure
 *
 * Note:
 *    Normally this is done only when a class is deleted or swapped out of the workspace.
 */
void
tr_free_schema_cache (TR_SCHEMA_CACHE * cache)
{
  int i;

  if (cache == NULL)
    {
      return;
    }

  for (i = 0; i < cache->array_length; i++)
    {
      if (cache->triggers[i])
	{
	  tr_free_trigger_list (cache->triggers[i]);
	}
    }

  if (cache->objects != NULL)
    {
      ml_free (cache->objects);
    }

  tr_unlink_schema_cache (cache);

  db_ws_free (cache);
}

/*
 * tr_unlink_schema_cache() - take a schema cache out of the global list, so that a change of a trigger does not reach it
 *    return: none
 *    cache(in): cache structure, which lives on; nothing is done when it is not on the list
 */
void
tr_unlink_schema_cache (TR_SCHEMA_CACHE * cache)
{
  TR_SCHEMA_CACHE *c, *prev;

  for (c = tr_Schema_caches, prev = NULL; c != NULL && c != cache; c = c->next)
    {
      prev = c;
    }

  if (c != NULL)
    {
      if (prev != NULL)
	{
	  prev->next = c->next;
	}
      else
	{
	  tr_Schema_caches = c->next;
	}
      c->next = NULL;
    }
}

/*
 * tr_add_cache_trigger() - This is a callback function called by the schema manager during the processing of
 *                          an sm_add_trigger request
 *    return: error code
 *    cache(in/out): cache pointer
 *    trigger_object(in): trigger (object) to add
 *
 * Note:
 *    As the schema manager walks through the class hierarchy identifying subclasses that need to inherit the trigger,
 *    it will create caches using tr_make_schema_cache and then call tr_add_cache_trigger to add the trigger object.
 *    If the cache has already been compiled, we map the trigger and add it to the appropriate list.
 *    If it hasn't yet been compiled we simply add it to the object list.
 */
int
tr_add_cache_trigger (TR_SCHEMA_CACHE * cache, DB_OBJECT * trigger_object)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;

  if (cache == NULL)
    {
      return NO_ERROR;
    }

  error = ml_add (&cache->objects, trigger_object, NULL);
  if (error == NO_ERROR)
    {
      if (cache->compiled)
	{
	  trigger = tr_map_trigger (trigger_object, 1);
	  if (trigger == NULL)
	    {
	      ASSERT_ERROR_AND_SET (error);
	    }
	  else
	    {
	      error = insert_trigger_list (&(cache->triggers[trigger->event]), trigger);
	    }
	}
    }

  return error;
}

/*
 * tr_drop_cache_trigger() - This is a callback function called by the schema manager during the processing of
 *                           an sm_drop_trigger request.
 *    return: error code
 *    cache(in): schema cache
 *    trigger_object(in): trigger object to remove
 *
 * Note:
 *    As the schema manager walks the class hierarchy, it will call this function to remove a particular trigger object
 *    from the cache of each of the affected subclasses.  Compare with the function tr_add_cache_trigger.
 */
int
tr_drop_cache_trigger (TR_SCHEMA_CACHE * cache, DB_OBJECT * trigger_object)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;

  if (cache == NULL)
    {
      return NO_ERROR;
    }

  ml_remove (&cache->objects, trigger_object);
  if (cache->compiled)
    {
      trigger = tr_map_trigger (trigger_object, 1);
      if (trigger == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	}
      else
	{
	  (void) remove_trigger_list (&(cache->triggers[trigger->event]), trigger);
	}
    }

  return error;
}

/*
 * tr_get_cache_objects() - This builds an object list for all of the triggers found in a schema cache.
 *    return: error code
 *    cache(in): schema cache
 *    list(out): returned object list
 *
 * Note:
 *    This is used for storing classes on disk.  Since we don't need the full trigger cache structure on disk,
 *    we just store a list of all the associated trigger objects.  When the class is brought back in,
 *    we convert the object list back into a trigger cache.
 *    The list returned by this function will become part of the cache if it doesn't already exist and should
 *    NOT be freed by the caller. There shouldn't be any conditions where the list doesn't match
 *    the cache but build it by hand just in case.
 */
int
tr_get_cache_objects (TR_SCHEMA_CACHE * cache, DB_OBJLIST ** list)
{
  int error = NO_ERROR;
  int i;
  TR_TRIGLIST *t;

  *list = NULL;

  if (cache == NULL)
    {
      return NO_ERROR;
    }

  if (cache->objects == NULL)
    {
      for (i = 0; i < cache->array_length && !error; i++)
	{
	  for (t = cache->triggers[i]; t != NULL; t = t->next)
	    {
	      error = ml_add (&cache->objects, t->trigger->object, NULL);
	    }
	}
    }

  *list = cache->objects;

  return error;
}

/*
 * tr_validate_schema_cache() - This must be called by anyone that is about to "look inside" a class cache structure.
 *    return: error
 *    cache(in): class cache attached to schema
 *    class_mop(in): class mop
 *
 * Note:
 *    This must be called by anyone that is about to "look inside" a class cache structure.
 *    It makes sure that the cache objects have been converted to trigger structures and sorted on the proper list.
 */
int
tr_validate_schema_cache (TR_SCHEMA_CACHE * cache, MOP class_mop)
{
  int error = NO_ERROR;
  DB_OBJLIST *object_list, *prev, *next;
  TR_TRIGGER *trigger;
  bool mop_found;

  if (cache == NULL)
    {
      return NO_ERROR;
    }
  if (cache->compiled)
    {
      return NO_ERROR;
    }

  for (object_list = cache->objects, prev = NULL, next = NULL; object_list != NULL && cache != NULL; object_list = next)
    {
      next = object_list->next;
      trigger = tr_map_trigger (object_list->op, 1);

      /* check for deleted objects that need to be quietly removed */
      if (trigger != NULL && trigger->event < cache->array_length)
	{
	  if (class_mop != NULL && ws_mop_compare (class_mop, trigger->class_mop) != 0)
	    {
	      if (sm_find_subclass_in_hierarchy (trigger->class_mop, class_mop, &mop_found) != NO_ERROR)
		{
		  return error;
		}

	      if (mop_found == false)
		{
		  /*
		   * got a bogus trigger object in the cache,
		   * remove it
		   */

		  if (prev == NULL)
		    {
		      cache->objects = next;
		    }
		  else
		    {
		      prev->next = next;
		    }

		  object_list->next = NULL;
		  ml_free (object_list);

		  continue;
		}
	    }


	  if (insert_trigger_list (&(cache->triggers[trigger->event]), trigger))
	    {
	      ASSERT_ERROR_AND_SET (error);
	      return error;	/* memory error */
	    }
	  prev = object_list;
	}
      else
	{
	  if (trigger == NULL && er_errid () != ER_HEAP_UNKNOWN_OBJECT)
	    {
	      /* we got some kind of severe error, abort */
	      ASSERT_ERROR_AND_SET (error);

	      if (ER_IS_ABORTED_DUE_TO_DEADLOCK (error))
		{
		  /* UNILATERALLY ABORTED error must be returned */
		  return error;
		}
	    }
	  else
	    {
	      /*
	       * else, got a bogus trigger object in the cache,
	       * remove it
	       */
	      if (prev == NULL)
		{
		  cache->objects = next;
		}
	      else
		{
		  prev->next = next;
		}

	      object_list->next = NULL;
	      ml_free (object_list);
	    }
	}
    }

  if (error == NO_ERROR)
    {
      cache->compiled = 1;
    }

  return error;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * tr_reset_schema_cache() - This is called by functions that alter triggers
 *                           in such a way that the schema caches need
 *                           to be rebuilt
 *    return: error
 *    cache(in): cache to clear
 *
 * Note:
 *    Currently this is called only by tr_set_priority.
 */

int
tr_reset_schema_cache (TR_SCHEMA_CACHE * cache)
{
  int error = NO_ERROR;
  int i;

  if (cache != NULL)
    {
      /* remove the existing trigger lists if any */
      for (i = 0; i < cache->array_length; i++)
	{
	  if (cache->triggers[i])
	    {
	      tr_free_trigger_list (cache->triggers[i]);
	      cache->triggers[i] = NULL;
	    }
	}

      cache->compiled = 0;
      error = tr_validate_schema_cache (cache);
    }

  return error;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * reorder_schema_caches() - This finds all the schema caches that point to a particular trigger and reorders their lists
 *                           based on the new trigger priority
 *    return: none
 *    trigger(in/out): trigger that has been modified
 *
 * Note:
 *    This could be more effecient if we had a more directed way to determine which caches a trigger might be on.
 *    For now just look at all of them.  Changing trigger priorities shouldn't be a very common operation so it isn't
 *    worth walking class hierarchies at this point.
 */
static void
reorder_schema_caches (TR_TRIGGER * trigger)
{
  TR_SCHEMA_CACHE *c;
  int i;

  for (c = tr_Schema_caches; c != NULL; c = c->next)
    {
      if (c->compiled)
	{
	  for (i = 0; i < c->array_length; i++)
	    {
	      reinsert_trigger_list (&(c->triggers[i]), trigger);
	    }
	}
    }
}

/*
 * tr_active_schema_cache() - This is used to determine if a cache contains active event_type triggers.
 *    return: 0 = none, >0 = active, <0 = error
 *    class_mop(in): class mop
 *    cache(in): schema cache to examine
 *    event_type(in) : event type.
 *
 * Note:
 *    The schema manager calls this to cache the trigger activity status so that it can be faster in cases
 *    where there are no active triggers defined for a class.
 *    Returns -1 on error, this can only happen if there are storage allocation problems trying to build the schema cache.
 *
 */
int
tr_active_schema_cache (MOP class_mop, TR_SCHEMA_CACHE * cache, DB_TRIGGER_EVENT event_type,
			bool * has_event_type_triggers)
{
  TR_TRIGLIST *t;
  int i, active;
  bool result = false;

  active = 0;

  if (cache != NULL)
    {
      if (tr_validate_schema_cache (cache, class_mop))
	{
	  return -1;
	}
      for (i = 0; i < cache->array_length && !result; i++)
	{
	  for (t = cache->triggers[i]; t != NULL && !result; t = t->next)
	    {
	      if (t->trigger->status == TR_STATUS_ACTIVE)
		{
		  active = 1;
		  if ((event_type == TR_EVENT_ALL) || (t->trigger->event == event_type))
		    {
		      result = true;
		    }
		}
	    }
	}
    }

  if (has_event_type_triggers)
    {
      *has_event_type_triggers = result;
    }

  return active;
}

/*
 * tr_delete_schema_cache() - This is called by the schema manager to notify the trigger manager that a class or
 *                            attribute is being deleted and the schema cache is no longer needed
 *    return: error code
 *    cache(in): schema cache
 *    class_object(in): class_object
 *
 * Note:
 *    This is different than tr_free_schema_cache because we can also mark the associated triggers as being invalid
 *    since their targets are gone.  Note that marking the triggers invalid is only performed if the trigger target class
 *    is the same as the supplied class.  This is because this function may be called by subclasses that are losing
 *    the attribute but the attribute still exists in a super class and the trigger is still applicable to
 *    the super class attribute.
 */
int
tr_delete_schema_cache (TR_SCHEMA_CACHE * cache, DB_OBJECT * class_object)
{
  DB_VALUE value;
  DB_OBJLIST *m;
  TR_TRIGGER *trigger;
  int save;

  AU_SAVE_AND_DISABLE (save);

  /* make a value container for marking the trigger object as invalid */
  db_make_int (&value, (int) TR_STATUS_INVALID);
  if (cache != NULL)
    {
      for (m = cache->objects; m != NULL; m = m->next)
	{
	  trigger = tr_map_trigger (m->op, 0);

	  /*
	   * if the trigger has already been marked invalid, don't
	   * bother updating the object
	   */
	  if (trigger != NULL)
	    {
	      /*
	       * only invalidate the trigger if it is defined directly
	       * on this class
	       */
	      if (trigger->class_mop == class_object)
		{
		  /*
		   * don't bother updating the trigger object if its already
		   * invalid
		   */
		  if (trigger->status != TR_STATUS_INVALID)
		    {
		      trigger->status = TR_STATUS_INVALID;

		      /*
		       * Store the status permanently in the trigger object.
		       * This may result in an access violation, if so ignore
		       * it but be prepared to recognize it when the trigger
		       * is loaded again.
		       */
		      (void) db_put_internal (m->op, TR_ATT_STATUS, &value);
		    }
		}
	    }
	}

      tr_free_schema_cache (cache);
    }

  AU_RESTORE (save);
  return NO_ERROR;
}

/*
 * tr_delete_triggers_for_class - Finds all triggers on a class and deletes them one by one.
 *                                WARNING: it really deletes them, not the wimpy
 *                                delete_schema_cache() which only invalidates them.
 *
 *
 *
 *    return: error code
 *    cache(in/out): schema cache
 *    class_object(in): class_object
 *
 * Note:
 *    This removes only the triggers that have the given class as the trigger object, and not attributes,
 *    or super- or subclasses. The idea is that if the user deletes a class, it is reasonable
 *    to assume that he does not want its triggers to remain around.
 */
int
tr_delete_triggers_for_class (TR_SCHEMA_CACHE ** cache, DB_OBJECT * class_object)
{
  TR_TRIGGER *trigger;
  int save;
  DB_OBJLIST *m;
  int didwork = 1;
  int error;

  if ((NULL == cache) || (*cache == NULL))
    {
      return NO_ERROR;
    }

  AU_SAVE_AND_DISABLE (save);

  while (didwork)
    {
      didwork = 0;

      /* need better error handling here */
      error = tr_validate_schema_cache (*cache, class_object);
      if (error != NO_ERROR)
	{
	  break;
	}

      for (m = (*cache)->objects; m != NULL; m = m->next)
	{
	  trigger = tr_map_trigger (m->op, 0);
	  if (trigger == NULL)
	    {
	      continue;
	    }

	  if (trigger->class_mop != class_object)
	    {
	      continue;
	    }

	  error = tr_drop_trigger_internal (trigger, 0, false);
	  if (error != NO_ERROR)
	    {
	      break;
	    }

	  didwork = 1;

	  /* we can only delete one trigger per operation, because we need to re-validate the schema cache after each
	   * delete, so that we can iterate through the rest of its elements. */
	  break;
	}
    }

  tr_free_schema_cache (*cache);
  *cache = NULL;

  AU_RESTORE (save);
  return error;
}

/* TRIGGER CATALOG ACCESS */

/*
 * find_trigger_by_name() - This finds a trigger object by its user-specified name
 *    return: error code
 *    name(in): trigger name, already qualified and downcased
 *    trigger_p(out): trigger object (returned)
 *
 * Note:
 *    A missing trigger is not an error, *trigger_p is simply left NULL.
 */
static int
find_trigger_by_name (const char *name, DB_OBJECT ** trigger_p)
{
  DB_OBJECT *class_p;
  DB_VALUE value;
  int error = NO_ERROR;
  int save;

  *trigger_p = NULL;

  class_p = db_find_class (TR_CLASS_NAME);
  if (class_p == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  db_make_string (&value, name);

  AU_SAVE_AND_DISABLE (save);
  *trigger_p = db_find_unique (class_p, TR_ATT_UNIQUE_NAME, &value);
  AU_RESTORE (save);

  if (*trigger_p == NULL)
    {
      error = er_errid ();
      if (error == ER_OBJ_OBJECT_NOT_FOUND)
	{
	  er_clear ();
	  error = NO_ERROR;
	}
    }

  return error;
}

/*
 * fetch_trigger_mops() - Fetches the trigger objects from _db_trigger
 *    return: error code
 *    lmops(out): fetched objects, NULL if none, freed with locator_free_list_mops
 *
 * Note:
 *    Not a query: in COMMIT and ROLLBACK it would overwrite the last statement's error, row count and trace.
 *    Not db_get_all_objects: its S lock blocks CREATE and DROP TRIGGER.
 */
static int
fetch_trigger_mops (LIST_MOPS ** lmops)
{
  DB_OBJECT *class_mop;
  int error = NO_ERROR;

  *lmops = NULL;

  class_mop = db_find_class (TR_CLASS_NAME);
  if (class_mop == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  /* only the error area shows a failure, and it may still hold an earlier statement's error */
  er_stack_push ();
  *lmops = locator_get_all_mops (class_mop, DB_FETCH_READ, NULL);
  if (er_has_error ())
    {
      error = er_errid ();
      er_stack_pop_and_keep_error ();
      locator_free_list_mops (*lmops);
      *lmops = NULL;
      return error;
    }
  er_stack_pop ();

  return NO_ERROR;
}

/*
 * tr_find_trigger_objects() - Finds all the trigger objects
 *    return: error code
 *    objects(out): object list (returned), freed with ml_free
 */
int
tr_find_trigger_objects (DB_OBJLIST ** objects)
{
  LIST_MOPS *lmops;
  int error;
  int i;

  *objects = NULL;

  error = fetch_trigger_mops (&lmops);
  if (error != NO_ERROR || lmops == NULL)
    {
      return error;
    }

  for (i = 0; i < lmops->num && error == NO_ERROR; i++)
    {
      error = ml_append (objects, lmops->mops[i], NULL);
    }
  locator_free_list_mops (lmops);

  if (error != NO_ERROR)
    {
      ml_free (*objects);
      *objects = NULL;
    }

  return error;
}

/*
 * check_current_user_trigger() - Checks whether the object is a user trigger owned by the current user
 *    return: error code
 *    object(in): trigger object
 *    is_current_user_trigger(out): true if it is
 */
static int
check_current_user_trigger (DB_OBJECT * object, bool * is_current_user_trigger)
{
  DB_VALUE value;
  int error;

  *is_current_user_trigger = false;

  error = obj_get (object, TR_ATT_EVENT, &value);
  if (error != NO_ERROR)
    {
      return error;
    }
  if ((DB_VALUE_TYPE (&value) != DB_TYPE_INTEGER) || !IS_USER_EVENT ((DB_TRIGGER_EVENT) db_get_int (&value)))
    {
      return NO_ERROR;
    }

  error = obj_get (object, TR_ATT_OWNER, &value);
  if (error != NO_ERROR)
    {
      return error;
    }

  *is_current_user_trigger = ws_is_same_object (db_get_object (&value), Au_user);
  return NO_ERROR;
}

/*
 * find_user_trigger_objects() - Finds the user trigger objects owned by the current user
 *    return: error code
 *    objects(out): object list (returned), freed with ml_free
 */
static int
find_user_trigger_objects (DB_OBJLIST ** objects)
{
  LIST_MOPS *lmops;
  int error;
  int i;
  bool is_current_user_trigger;

  *objects = NULL;

  error = fetch_trigger_mops (&lmops);
  if (error != NO_ERROR || lmops == NULL)
    {
      return error;
    }

  for (i = 0; i < lmops->num && error == NO_ERROR; i++)
    {
      error = check_current_user_trigger (lmops->mops[i], &is_current_user_trigger);
      if (error == NO_ERROR && is_current_user_trigger)
	{
	  error = ml_append (objects, lmops->mops[i], NULL);
	}
    }
  locator_free_list_mops (lmops);

  if (error != NO_ERROR)
    {
      ml_free (*objects);
      *objects = NULL;
    }

  return error;
}

/*
 * tr_map_trigger_if_exists() - Like tr_map_trigger, but a dropped trigger is not an error
 *    return: error code
 *    object(in): trigger object
 *    trigger(out): trigger structure, NULL if dropped or on error
 */
int
tr_map_trigger_if_exists (DB_OBJECT * object, TR_TRIGGER ** trigger)
{
  int error = NO_ERROR;

  *trigger = tr_map_trigger (object, 1);
  if (*trigger == NULL)
    {
      if (er_errid () == ER_HEAP_UNKNOWN_OBJECT)
	{
	  er_clear ();
	}
      else
	{
	  ASSERT_ERROR_AND_SET (error);
	}
    }

  return error;
}

/*
 * check_authorization() - This checks authorization on a trigger structure
 *    return: non-zero if authorization is ok
 *    trigger(in): trigger to examine
 *    alter_flag(in): non-zero if we're going to be modifying this trigger
 *
 * Note:
 *    If the trigger is associated with a class, the current user must have appropriate class authorization.
 *    If the trigger is associated with a user, the current user must be the owner of the trigger or a member
 *    of the DBA group.
 *    If the alter flag is set, it means that the trigger is about to be modified in some way.
 */
static bool
check_authorization (TR_TRIGGER * trigger, bool alter_flag)
{
  int error;
  bool status = false;

  /* When classes are deleted, their associated triggers are marked as invalid but the triggers themselves are not
   * deleted. Need to recognize this. If the trigger is invalid then it can be dropped only by its owner.
   */

  if (trigger->status == TR_STATUS_INVALID)
    {
      if (au_is_dba_group_member (Au_user) || ws_is_same_object (trigger->owner, Au_user))
	{
	  status = true;
	}
    }
  else if (IS_CLASS_EVENT (trigger->event))
    {
      if (trigger->class_mop != NULL)
	{
	  /* must check authorization against the associated class */
	  if (alter_flag)
	    {
	      error = au_check_class_authorization (trigger->class_mop, AU_ALTER);
	    }
	  else
	    {
	      error = au_check_class_authorization (trigger->class_mop, AU_SELECT);
	    }

	  if (error == NO_ERROR)
	    {
	      status = true;
	    }
	}
      else
	{
	  error = ER_TR_INTERNAL_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
	}
    }
  else
    {
      /* its a user trigger, must be the owner or a member of the DBA group */
      if (ws_is_same_object (trigger->owner, Au_user) || au_is_dba_group_member (Au_user))
	{
	  status = true;
	}
    }

  return status;
}

/*
 * find_all_triggers() - Returns a list of all trigger objects that have been defined.
 *    return: error code
 *    active_filter(in):
 *    alter_filter(in):
 *    list(out): trigger list (returned)
 *
 * Note:
 *    List must be freed by db_objlist_free (ml_ext_free) when no longer required.
 */
static int
find_all_triggers (bool active_filter, bool alter_filter, DB_OBJLIST ** list)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  DB_OBJLIST *objects = NULL, *o;

  *list = NULL;

  error = tr_find_trigger_objects (&objects);
  if (error != NO_ERROR)
    {
      return error;
    }

  for (o = objects; o != NULL && error == NO_ERROR; o = o->next)
    {
      error = tr_map_trigger_if_exists (o->op, &trigger);
      if (trigger != NULL && (!active_filter || trigger->status == TR_STATUS_ACTIVE)
	  && check_authorization (trigger, alter_filter))
	{
	  error = ml_ext_add (list, o->op, NULL);
	}
    }

  if (objects != NULL)
    {
      ml_free (objects);
    }

  if (error != NO_ERROR && *list != NULL)
    {
      ml_ext_free (*list);
      *list = NULL;
    }

  return error;
}

/*
 * get_schema_trigger_objects() - Work function for find_event_triggers
 *    return: error code
 *    class(in): class object
 *    attribute(in): attribute name
 *    event(in): event type
 *    active_flag(in): non-zero to check for active status
 *    object_list(out): trigger object list (returned)
 *
 * Note:
 *    Class has already been checked for user ALTER privilege in check_target called from tr_find_event_triggers.
 *    Locate the trigger list for a particular schema event.
 */
static int
get_schema_trigger_objects (DB_OBJECT * class_mop, const char *attribute, DB_TRIGGER_EVENT event, bool active_flag,
			    DB_OBJLIST ** object_list)
{
  TR_SCHEMA_CACHE *cache;
  TR_TRIGLIST *t = NULL;
  int error = NO_ERROR;

  *object_list = NULL;

  if (sm_get_trigger_cache (class_mop, attribute, 0, (void **) &cache))
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  if (cache == NULL)
    {
      return NO_ERROR;
    }

  if (tr_validate_schema_cache (cache, class_mop))
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  if (event == TR_EVENT_ALL)
    {
      if (!active_flag)
	{
	  /* if we're lucky we can just use the existing object list */
	  *object_list = ml_ext_copy (cache->objects);
	}
      else
	{
	  int e;
	  /* get all active trigger objects */
	  for (e = 0; e < cache->array_length; e++)
	    {
	      for (t = cache->triggers[e]; t && error == NO_ERROR; t = t->next)
		{
		  if (t->trigger->status == TR_STATUS_ACTIVE)
		    {
		      error = ml_ext_add (object_list, t->trigger->object, NULL);
		    }
		}
	    }
	}
    }
  else if (event < cache->array_length)
    {
      for (t = cache->triggers[event]; t && error == NO_ERROR; t = t->next)
	{
	  if (!active_flag || t->trigger->status == TR_STATUS_ACTIVE)
	    {
	      error = ml_ext_add (object_list, t->trigger->object, NULL);
	    }
	}
    }

  if (error != NO_ERROR && *object_list != NULL)
    {
      ml_ext_free (*object_list);
      *object_list = NULL;
    }

  return error;
}

/*
 * find_event_triggers() - The following function finds all the triggers that have the given event, class, and attribute.
 *    return: error code
 *    event(in): event type
 *    class(in): class object (optional)
 *    attribute(in): attribute name (optinal)
 *    active_filter(in): active status flag
 *    list(out): trigger list (returned)
 *
 * Note:
 *
 * The following function finds all the triggers that have the given event, class, and attribute.
 * The trigger objects are returned in a moplist "list".
 * If there are no triggers with the given event, class, and attribute, the argument list returns NULL.
 * NOTE THAT THIS IS NOT AN ERROR (NO ERROR CODE IS SET).
 * The combination of trigger event, class, and attribute must have been validated.
 * The list needs to be freed using db_objlist_free when it is no longer needed.
 * Note that the constructed object list is an "external" object list so that it will be a GC root.
 * Note that the function does NOT need to take care of the implication that any event that raises a trigger
 * with a target class and a target attribute should also raise every trigger that has the same target class and no
 * target attribute. The implication is done in the trigger manager.
 */
static int
find_event_triggers (DB_TRIGGER_EVENT event, DB_OBJECT * class_mop, const char *attribute, bool active_filter,
		     DB_OBJLIST ** list)
{
  int error = NO_ERROR;

  *list = NULL;

  if (class_mop == NULL)
    {
      error = get_user_trigger_objects (event, active_filter, list);
    }
  else
    {
      error = get_schema_trigger_objects (class_mop, attribute, event, active_filter, list);
    }

  return error;
}

/* TRIGGER CREATION AND SEMANTIC ANALYSIS */

/*
 * check_target() - This checks to see if the target parameters make sense
 *    return: non-zero if target is valid
 *    event(in): trigger event
 *    class_mop(in): class
 *    attribute(in): attribute name
 *
 */
static bool
check_target (DB_TRIGGER_EVENT event, DB_OBJECT * class_mop, const char *attribute)
{
  bool status = false;

  /* If this is a class event, the class argument must be supplied */
  if (IS_CLASS_EVENT (event))
    {
      /* class event, at least the class must be specified */
      if (class_mop == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_MISSING_TARGET_CLASS, 0);
	}
      /* User must have ALTER privilege for the class */
      else if (au_check_class_authorization (class_mop, AU_ALTER) == NO_ERROR)
	{
	  if (attribute == NULL)
	    {
	      status = true;
	    }
	  else
	    {
	      /* attribute is only allowed for update events */
	      if (event != TR_EVENT_UPDATE && event != TR_EVENT_STATEMENT_UPDATE && event != TR_EVENT_ALL)
		{		/* <-- used in find_event_triggers */
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_BAD_TARGET_ATTR, 1, attribute);
		}
	      /* attribute must be defined in the class */
	      else if (db_get_attribute (class_mop, attribute) != NULL)
		{
		  status = true;
		}
	    }
	}
    }
  else
    {
      /* not a class event, class and attribute must be unspecified */
      if (class_mop != NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_BAD_TARGET_CLASS, 1, sm_get_ch_name (class_mop));
	}
      else if (attribute != NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_BAD_TARGET_ATTR, 1, attribute);
	}
      else
	{
	  status = true;
	}
    }

  return status;
}

/*
 * check_semantics() - This function checks the validity of a trigger structure about to be installed.
 *    return: error code
 *    trigger(in): proposed trigger structure
 *
 */
static int
check_semantics (TR_TRIGGER * trigger)
{
  int error;
  DB_OBJECT *object;
  TR_ACTIVITY *condition, *action;
  const char *c_time, *a_time;

  /* See if the trigger already exists. */
  error = find_trigger_by_name (trigger->name, &object);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (object != NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_TRIGGER_EXISTS, 1, trigger->name);
      return er_errid ();
    }

  /* Priority must be non-negative. */
  if (trigger->priority < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_INVALID_PRIORITY, 0);
      return er_errid ();
    }

  /* Check event for usable trigger events */
  if (trigger->event == TR_EVENT_NULL || trigger->event == TR_EVENT_ALL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_INVALID_EVENT, 0);
      return er_errid ();
    }

  /* Check target class, attribute, and authorization. */
  if (!check_target (trigger->event, trigger->class_mop, trigger->attribute))
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  /*
   * CONDITION
   * Should compile if necessary.
   */
  condition = trigger->condition;
  if (condition != NULL && condition->type != TR_ACT_NULL)
    {
      /* Must be an expression suitable for EVALUATE */
      if (condition->type != TR_ACT_EXPRESSION)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_INVALID_CONDITION_TYPE, 0);
	  return er_errid ();
	}

      /* Formerly, we checked here to make sure that there was no subquery in the search condition.
       * Not sure how to detect this, we may just want to make this a supported but "not recommended" option
       */
    }

  /*
   * ACTION
   * Should compile if necessary
   */
  action = trigger->action;
  if (action != NULL)
    {
      /* REJECT actions cannot be AFTER or DEFERRED */
      if (action->type == TR_ACT_REJECT && (action->time == TR_TIME_AFTER || action->time == TR_TIME_DEFERRED))
	{
	  /*
	   * REJECT action cannot be used with an action time of
	   * AFTER or DEFERRED
	   */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_REJECT_AFTER_EVENT, 0);
	  return er_errid ();
	}

      /* REJECT actions cannot be applied to TIMEOUT or ABORT events */
      if (action->type == TR_ACT_REJECT && (trigger->event == TR_EVENT_ABORT || trigger->event == TR_EVENT_TIMEOUT))
	{
	  /* REJECT action cannot be used with the ABORT or TIMEOUT events */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_REJECT_NOT_POSSIBLE, 0);
	  return er_errid ();
	}

      /* INVALIDATE TRANSACTION events cannot be DEFERRED Why not?? */
#if 0
      if (action->type == TR_ACT_INVALIDATE && action->time == TR_TIME_DEFERRED)
	{
	  /* INVALIDATE TRANCACTION action cannot be DEFERRED */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_INVALIDATE_DEFERRED, 0);
	  return er_errid ();
	}
#endif /* 0 */

      /*
       * Formerly tested to allow only CALL statements in the action.
       * Others might be useful but "not recommended" since the side effects
       * of the statement might effect the behavior of the trigger.
       */
    }

  /*
   * TIME
   * action time must be greater or equal to condition time
   */
  if (trigger->condition != NULL && trigger->action != NULL && trigger->action->time < trigger->condition->time)
    {
      c_time = time_as_string (trigger->condition->time);
      a_time = time_as_string (trigger->action->time);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_INVALID_ACTION_TIME, 2, c_time, a_time);
      return er_errid ();
    }

  return NO_ERROR;
}

/*
 * tr_check_correlation() - Trigger semantics disallow the use of "new" in a before insert trigger to reference the OID of
 *                          the (yet to be) inserted instance.  So, we must walk the statement searching for this special case
 *    return: the node
 *    parser(in): the parser context
 *    node(in): the activity statement
 *    arg(in): unused
 *    walk_on(in): controls traversal
 *
 */
static PT_NODE *
tr_check_correlation (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *walk_on)
{

  /*
   * If we have a name node, then we already know it's a before insert
   *  trigger, so check to see if the resolved name is "new".
   *  If so, and there is no original, the it must be "new" and not "new.a".
   */
  /* TODO: char *info.name.original; compare with NULL?? */
  if (node->node_type == PT_NAME && node->info.name.resolved && node->info.name.original
      && (node->info.name.original == NULL) && !strcmp (node->info.name.resolved, NEW_REFERENCE_NAME))
    {
      PT_ERROR (parser, node, er_msg ());
    }

  return node;
}

/*
 * tr_create_trigger() - Primary interface function for defining a trigger
 *    return: trigger object (persistent database object)
 *    name(in): unique name
 *    status(in): active/inactive
 *    priority(in): relative priority (default is 0.0)
 *    event(in): event type
 *    class(in): target class
 *    attribute(in): target attribute name
 *    cond_time(in): condition time
 *    cond_source(in): condition source string
 *    action_time(in): action time
 *    action_type(in): action type
 *    action_source(in): action expression source
 *    comment(in): trigger comment
 *    block_sp_name(in): unique name of the internal procedure of a PL/CSQL block action, or NULL
 *    block_source(in): PL/CSQL block text of the action, or NULL
 *
 * Note:
 *      Errors: ER_TR_TRIGGER_EXISTS:
 *              ER_TR_INVALIDE_PRIORITY:
 *              ER_TR_MISSING_TARGET_CLASS:
 *              ER_AU_ALTER_FAILURE:
 *              ER_SM_ATTRIBUTE_NOT_FOUND:
 *              ER_TR_INCONSISTENT_TARGET:
 *              ER_TR_INVALID_ACTION_TIME:
 *              ER_TR_INVALID_CONDITION:
 *              ER_TR_INVALID_ACTION:
 *              ER_TR_INVALID_EVENT:
 */
DB_OBJECT *
tr_create_trigger (const char *name, DB_TRIGGER_STATUS status, double priority, DB_TRIGGER_EVENT event,
		   DB_OBJECT * class_mop, const char *attribute, DB_TRIGGER_TIME cond_time, const char *cond_source,
		   DB_TRIGGER_TIME action_time, DB_TRIGGER_ACTION action_type, const char *action_source,
		   const char *comment, const char *block_sp_name, const char *block_source)
{
  TR_TRIGGER *trigger;
  DB_OBJECT *object;
  char realname[SM_MAX_IDENTIFIER_LENGTH];
  char owner_name[DB_MAX_USER_LENGTH] = { '\0' };
  MOP owner = NULL;
  bool tr_object_map_added = false;
  bool has_savepoint = false;
  int error = NO_ERROR;

  object = NULL;

  trigger = tr_make_trigger ();
  if (trigger == NULL)
    {
      return NULL;
    }

  if (sm_qualifier_name (name, owner_name, DB_MAX_USER_LENGTH) == NULL)
    {
      ASSERT_ERROR ();
      return NULL;
    }
  owner = owner_name[0] == '\0' ? Au_user : db_find_user (owner_name);
  if (owner == NULL)
    {
      ERROR_SET_ERROR_1ARG (error, ER_AU_INVALID_USER, owner_name);
      goto error;
    }

  if (!ws_is_same_object (owner, Au_user) && !au_is_dba_group_member (Au_user))
    {
      ERROR_SET_ERROR (error, ER_TR_CREATE_NOT_ALLOWED);
      goto error;
    }

  /* Initialize a trigger */
  trigger->owner = owner;
  trigger->status = status;
  trigger->priority = priority;
  trigger->event = event;
  trigger->class_mop = class_mop;
  trigger->comment = (comment == NULL) ? NULL : strdup (comment);

  if (block_sp_name != NULL)
    {
      assert (block_source != NULL);

      trigger->block_sp_name = strdup (block_sp_name);
      trigger->block_source = strdup (block_source);
      if (trigger->block_sp_name == NULL || trigger->block_source == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, strlen (block_source) + 1);
	  goto error;
	}
    }

  if (class_mop != NULL)
    {
      int is_vclass = db_is_vclass (class_mop);

      if (is_vclass < 0)
	{
	  goto error;
	}
      if (is_vclass)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_NO_VCLASSES, 1, db_get_class_name (class_mop));
	  goto error;
	}
    }

  trigger->name = tr_process_name (name);
  if (trigger->name == NULL)
    {
      goto error;
    }

  if (attribute != NULL)
    {
      sm_downcase_name (attribute, realname, SM_MAX_IDENTIFIER_LENGTH);
      trigger->attribute = strdup (realname);
    }
  else
    {
      trigger->attribute = NULL;
    }

  if (attribute != NULL && trigger->attribute == NULL)
    {
      goto error;
    }

  /* build the condition */
  if (cond_source != NULL)
    {
      trigger->condition = make_activity ();
      if (trigger->condition == NULL)
	{
	  goto error;
	}

      trigger->condition->type = TR_ACT_EXPRESSION;
      trigger->condition->source = strdup (cond_source);
      if (trigger->condition->source == NULL)
	{
	  goto error;
	}

      if (cond_time != TR_TIME_NULL)
	{
	  trigger->condition->time = cond_time;
	}
      else if (action_time != TR_TIME_NULL)
	{
	  trigger->condition->time = action_time;
	}
      else
	{
	  trigger->condition->time = TR_TIME_AFTER;
	}
    }

  /* build the action */
  if (action_type != TR_ACT_NULL)
    {
      if (action_type == TR_ACT_EXPRESSION && action_source == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_MISSING_ACTION_STRING, 0);
	  goto error;
	}

      trigger->action = make_activity ();
      if (trigger->action == NULL)
	{
	  goto error;
	}

      trigger->action->type = action_type;
      if (action_source != NULL)
	{
	  trigger->action->source = strdup (action_source);
	  if (trigger->action->source == NULL)
	    {
	      goto error;
	    }
	}

      trigger->action->time = tr_decide_action_time (cond_time, action_time);
    }

  /* make sure everything looks ok */
  if (check_semantics (trigger))
    {
      goto error;
    }

  /* be sure that the condition and action expressions can be compiled */
  if (trigger->condition != NULL && compile_trigger_activity (trigger, trigger->condition, 1, true))
    {
      goto error;
    }

  if (trigger->action != NULL && compile_trigger_activity (trigger, trigger->action, 0, true))
    {
      goto error;
    }

  if (tran_system_savepoint (UNIQUE_SAVEPOINT_CREATE_TRIGGER) != NO_ERROR)
    {
      goto error;
    }

  has_savepoint = true;

  if (tr_set_trigger_timestamps (trigger) != NO_ERROR)
    {
      goto error;
    }

  /* from here down, the unwinding when errors are encountered gets rather complex */

  /* convert to a persistent instance */
  object = trigger_to_object (trigger);
  if (object == NULL)
    {
      goto error;
    }

  /* put it on the "new" trigger list */
  if (insert_trigger_list (&tr_Uncommitted_triggers, trigger))
    {
      /*
       * we could't delete the trigger objects we just created ?
       * db_drop(object);
       */
      goto error;
    }

  /*
   * add to object map table, could check for trigger already at this
   * location but since this is a new MOP that "can't" happen
   */
  if (mht_put (tr_object_map, object, trigger) == NULL)
    {
      goto error;
    }

  tr_object_map_added = true;

  if (trigger->class_mop != NULL)
    {
      if (sm_add_trigger (trigger->class_mop, trigger->attribute, 0, trigger->object))
	{
	  goto error;
	}
    }
  else
    {
      tr_mark_user_triggers_modified ();
    }

  return object;

error:

  if (trigger != NULL)
    {
      if (tr_object_map_added)
	{
	  (void) mht_rem (tr_object_map, trigger->object, NULL, NULL);
	}
      remove_trigger_list (&tr_Uncommitted_triggers, trigger);
      tr_drop_deferred_activities (trigger->object, NULL);
      free_trigger (trigger);
    }

  if (has_savepoint && er_errid () != ER_LK_UNILATERALLY_ABORTED)
    {
      (void) tran_abort_upto_system_savepoint (UNIQUE_SAVEPOINT_CREATE_TRIGGER);
    }

  return NULL;
}


/* TRIGGER OBJECT LOCATION */

/*
 * These functions locate triggers and return trigger instances.
 *
 */

/*
 * tr_find_all_triggers() - This function returns a list of object pointers
 *    return: error code
 *    list(out): pointer to the return trigger object list
 *
 * Note:
 *    The return list contains every user trigger owned by the user, and every class trigger such that the user has
 *    the SELECT privilege for the class in its event target. The return object pointer list
 *    must be freed using db_objlist_free it is no longer needed.
 *
 */
int
tr_find_all_triggers (DB_OBJLIST ** list)
{
  int error;
  int save;

  AU_SAVE_AND_DISABLE (save);

  error = find_all_triggers (false, false, list);

  AU_RESTORE (save);
  return error;
}

/*
 * tr_find_trigger() - This function returns the object pointer of the trigger with the input name.
 *    return: DB_OBJECT
 *    name(in): trigger name
 * Note :
 *      If no existing trigger has the name, or the user does not have the access privilege of the trigger, NULL
 *      will be returned. If NULL is returned, the system will set the global error status indicating
 *      the exact nature of the error.
 *
 * Errors:
 *      ER_TR_TRIGGER_NOT_FOUND: A trigger with the specified name could not be located.
 *      ER_TR_TRIGGER_SELECT_FAILURE: The trigger is a user trigger that does not belong to the user.
 *      ER_AU_SELECT_FAILURE: The user does not have the SELECT privilege for the target class
 *       of the specified target (the trigger must be a class trigger).
 *
 */
DB_OBJECT *
tr_find_trigger (const char *name)
{
  DB_OBJECT *object;
  TR_TRIGGER *trigger;
  char realname[SM_MAX_IDENTIFIER_LENGTH] = { '\0' };
  int save;

  object = NULL;
  AU_SAVE_AND_DISABLE (save);

  sm_user_specified_name (name, realname, SM_MAX_IDENTIFIER_LENGTH);

  if (find_trigger_by_name (realname, &object) == NO_ERROR)
    {
      if (object == NULL)
	{
	  /* This is the case when the loaddb utility is executed with the --no-user-specified-name option as the dba user. */
	  if (db_get_client_type () == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
	    {
	      char other_trigger_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };

	      do_find_trigger_by_query (realname, other_trigger_name, DB_MAX_IDENTIFIER_LENGTH);
	      if (other_trigger_name[0] != '\0')
		{
		  if (db_get_client_statement_type () == CUBRID_STMT_CREATE_TRIGGER)
		    {
		      /* maybe unloaded from version 11.2+ or later */
		      db_set_client_type (DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4);

		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_TRIGGER_NOT_FOUND, 1, realname);
		      goto end;
		    }

		  if (find_trigger_by_name (other_trigger_name, &object) != NO_ERROR)
		    {
		      goto end;
		    }
		}
	    }
	}

      if (object == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_TRIGGER_NOT_FOUND, 1, realname);
	}
      else
	{
	  trigger = tr_map_trigger (object, 1);
	  if (trigger == NULL)
	    {
	      object = NULL;
	    }
	  else
	    {
	      if (!check_authorization (trigger, 0))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_TRIGGER_SELECT_FAILURE, 1, realname);
		  object = NULL;
		}
	    }
	}
    }

end:
  AU_RESTORE (save);
  return object;
}

/*
 * tr_find_event_triggers() - Locate all triggers that are defined for a particular event
 *    return: int
 *    event(in): event type
 *    class_mop(in): target class
 *    attribute(in): target attribute
 *    active(in): flag to retrieve active status triggers only
 *    list(out): pointer to the return list of object pointers
 *
 */
int
tr_find_event_triggers (DB_TRIGGER_EVENT event, DB_OBJECT * class_mop, const char *attribute, bool active,
			DB_OBJLIST ** list)
{
  int error = NO_ERROR;
  int save;

  AU_SAVE_AND_DISABLE (save);

  /* check for sensible parameters and ALTER authorization for class */
  if (!check_target (event, class_mop, attribute))
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      error = find_event_triggers (event, class_mop, attribute, active, list);
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_check_authorization() - This is used to see if a particular authorization is enabled for a trigger object
 *    return: error code
 *    trigger_object(in): trigger object
 *    alter_flag(in): non-zero if needing alter authorization
 *
 * Note:
 *    This is used to see if a particular authorization is enabled for a trigger object.
 *    It is intended to be called by do_trigger to make sure that statement operations involving multiple triggers
 *    can be performed without authorization errors.
 *    Since trigger objects are individually authorized, we can't use db_check_authorization because the _db_trigger class
 *    is normally completely protected.
 *    If the alter-flag is zero, we just check for basic read authorization
 *    if the flag is non-zero, we also check for ALTER authorization on the associated class.
 */
int
tr_check_authorization (DB_OBJECT * trigger_object, int alter_flag)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);

  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      if (!check_authorization (trigger, alter_flag))
	{
	  ASSERT_ERROR_AND_SET (error);
	}
    }

  AU_RESTORE (save);
  return error;
}

/* TRIGGER REMOVAL */

/*
 * drop_block_procedure() - Drops the internal procedure of a PL/CSQL block action with its trigger.
 *    return: error code
 *    trigger(in/out): trigger structure
 *
 * Note:
 *    The trigger is read again before the procedure is dropped.
 *    Another transaction may have changed the owner after the trigger was cached, which renames the procedure.
 *    The procedure belongs to the trigger owner, who may not be the user dropping the class of the trigger.
 */
static int
drop_block_procedure (TR_TRIGGER * trigger)
{
  MOP save_user;
  int error = NO_ERROR;

  error = validate_trigger (trigger);
  if (error != NO_ERROR || trigger->block_sp_name == NULL)
    {
      return error;
    }

  save_user = Au_user;
  error = AU_SET_USER (trigger->owner);
  if (error == NO_ERROR)
    {
      error = jsp_drop_system_generated_procedure (trigger->block_sp_name);
    }
  AU_SET_USER (save_user);

  if (error == ER_SP_NOT_EXIST)
    {
      /* the procedure may be left under another name, so the missing name is logged */
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_SP_NOT_EXIST, 1, trigger->block_sp_name);
      er_clear ();
      error = NO_ERROR;
    }

  return error;
}

/*
 * tr_drop_trigger_internal() - This is a work function for tr_drop_trigger and is also called by tr_check_rollback_event
 *                              to get rid of triggers created during the current transaction
 *    return: error code
 *    trigger(in): trigger cache structure
 *    rollback(in):
 *
 * Note:
 *    It removes the trigger from the various structures it may be attached to and deletes it.
 *    If this is part of the rollback operation, we're more tolerant of errors since this operation has to be
 *    performed regardless.
 *    ROLLBACK NOTES:
 *    It probably isn't necessary that we remove things from the schema cache because the class will have been marked
 *    dirty and will be re-loaded with the old trigger state during the next transaction.
 *    The main thing this does is remove the object from the trigger mapping table.
 *
 */
static int
tr_drop_trigger_internal (TR_TRIGGER * trigger, int rollback, bool need_savepoint)
{
  int error = NO_ERROR;
  int save;

  if (need_savepoint)
    {
      /* protect against multiple flushes to server */
      error = tran_system_savepoint (UNIQUE_SAVEPOINT_DROP_TRIGGER);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  AU_SAVE_AND_DISABLE (save);

  /* remove it from the class or user cache */
  if (trigger->class_mop == NULL)
    {
      tr_mark_user_triggers_modified ();
    }
  else
    {
      error = sm_drop_trigger (trigger->class_mop, trigger->attribute, 0, trigger->object);
      /* if the class has been deleted, just ignore the error */
      if (error == ER_HEAP_UNKNOWN_OBJECT)
	{
	  error = NO_ERROR;
	}
    }

  if (error == NO_ERROR || rollback)
    {
      /* remove it from the uncommitted trigger list (if its on there) */
      remove_trigger_list (&tr_Uncommitted_triggers, trigger);

      /* remove it from the memory cache */
      error = tr_unmap_trigger (trigger);

      if (error == NO_ERROR || rollback)
	{
	  if (!rollback && trigger->block_sp_name != NULL)
	    {
	      error = drop_block_procedure (trigger);
	    }

	  if (!rollback && error == NO_ERROR)
	    {
	      /*
	       * if this isn't a rollback, delete the object, otherwise
	       * it will already be marked as deleted as part of the normal transaction cleanup
	       */
	      error = db_drop (trigger->object);
	      /* if the object has been deleted, just ignore the error */
	      if (error == NO_ERROR || error == ER_HEAP_UNKNOWN_OBJECT)
		{
		  /*
		   * flush, decache object; no need to check if the object was indeed deleted;
		   * it is supposed that the last version of the object was locked and deleted
		   * because only the last version can be locked; previous versions are in the log
		   */
		  error = locator_flush_instance (trigger->object);
		  if (error == NO_ERROR)
		    {
		      ws_decache (trigger->object);
		      ws_clear_hints (trigger->object, false);
		    }
		}
	    }

	  /* free the cache structure */
	  free_trigger (trigger);
	}
    }

  AU_RESTORE (save);

  if (need_savepoint && error != NO_ERROR && error != ER_LK_UNILATERALLY_ABORTED)
    {
      (void) tran_abort_upto_system_savepoint (UNIQUE_SAVEPOINT_DROP_TRIGGER);
    }

  return error;
}

/*
 * tr_drop_trigger() - Removes a trigger from the system.
 *    return: error
 *    obj(in): trigger object
 *    call_from_api(in): call from api flag
 *
 * Note:
 *    We still check to make sure the active user is the owner of the trigger before proceeding.
 */
int
tr_drop_trigger (DB_OBJECT * obj, bool call_from_api)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  char *trigger_name = NULL;
  int save;

  /* Do we need to disable authorization just for check_authorization ? */
  AU_SAVE_AND_DISABLE (save);

  /* no need to validate the cached trigger, as it is going to be deleted */
  trigger = tr_map_trigger (obj, false);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      trigger_name = strdup (trigger->name);
    }

  if (trigger == NULL)
    {
      ;
    }
  else if (!check_authorization (trigger, true))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_TRIGGER_DELETE_FAILURE, 1, trigger->name);
      error = er_errid ();
    }
  else
    {
      if ((trigger->condition && trigger->condition->time == TR_TIME_DEFERRED)
	  || (trigger->action && trigger->action->time == TR_TIME_DEFERRED))
	{
	  error = tr_drop_deferred_activities (obj, NULL);
	}

      if (error == NO_ERROR)
	{
	  error = tr_drop_trigger_internal (trigger, 0, true);
	}
    }

  AU_RESTORE (save);

  if (trigger_name)
    {
      free_and_init (trigger_name);
    }

  return error;
}

/* CONDITION & ACTION EVALUATION */

/*
 * value_as_boolean() - This maps a value container into a boolean value.
 *    return: boolean (zero or non-zero)
 *    value(in): standard value container
 *
 * Note:
 *    It is intended to be used where condition expressions can return any value but the result must be treated as a boolean.
 *    The status will be false if the value contains one of the numeric types whose value is zero.
 *    The status will also be false if the value is of type DB_TYPE_NULL. For all other data types, the status will be true.
 *    NOTE: This means that an empty string will be true as will sets with no elements.
 */
static bool
value_as_boolean (DB_VALUE * value)
{
  bool status = true;

  switch (DB_VALUE_TYPE (value))
    {
    case DB_TYPE_NULL:
      status = false;
      break;
    case DB_TYPE_SHORT:
      status = (db_get_short (value) == 0) ? false : true;
      break;
    case DB_TYPE_INTEGER:
      status = (db_get_int (value) == 0) ? false : true;
      break;
    case DB_TYPE_BIGINT:
      status = (db_get_bigint (value) == 0) ? false : true;
      break;
    case DB_TYPE_FLOAT:
      status = (db_get_float (value) == 0) ? false : true;
      break;
    case DB_TYPE_DOUBLE:
      status = (db_get_double (value) == 0) ? false : true;
      break;
    case DB_TYPE_TIME:
      status = (*db_get_time (value) == 0) ? false : true;
      break;
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
      status = (*db_get_timestamp (value) == 0) ? false : true;
      break;
    case DB_TYPE_TIMESTAMPTZ:
      {
	DB_TIMESTAMPTZ *ts_tz = db_get_timestamptz (value);

	status = (ts_tz->timestamp == 0) ? false : true;
      }
      break;
    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMELTZ:
      status = (db_get_datetime (value)->date == 0 && db_get_datetime (value)->time == 0) ? false : true;
      break;
    case DB_TYPE_DATETIMETZ:
      {
	DB_DATETIMETZ *dt_tz = db_get_datetimetz (value);

	status = (dt_tz->datetime.date == 0 && dt_tz->datetime.time == 0) ? false : true;
      }
      break;
    case DB_TYPE_DATE:
      status = (*db_get_date (value) == 0) ? false : true;
      break;
    case DB_TYPE_MONETARY:
      status = (db_get_monetary (value)->amount == 0) ? false : true;
      break;

    default:
      status = true;
    }

  return status;
}

/*
 * signal_evaluation_error() - This is called when a trigger condition or action could not be evaluated.
 *    return: error code
 *    trigger(in): trigger of interest
 *    error(in):
 *
 * Note:
 *    We take whatever the last error was set by the parser and package it up into an error that contains the name
 *    of the trigger so we have some context to determine what went wrong.  This is especially if the error happens
 *    during the evaluation of a deferred trigger at commit time.
 *    Note that since the error text is kept in a static buffer, we can't pass it to er_set() without corrupting things.
 *    Must copy it into a temp buffer.
 */
static int
signal_evaluation_error (TR_TRIGGER * trigger, int error)
{
  char buffer[MAX_ERROR_STRING];
  const char *msg;

  /*
   * if we've already set this error, don't do it again, this is for recursive triggers so we don't keep tacking
   * on the name 'n' times for each level of call
   */
  if (er_errid () != error && er_errid () != ER_LK_UNILATERALLY_ABORTED && er_errid () != ER_MVCC_SERIALIZABLE_CONFLICT)
    {
      msg = er_msg ();
      if (msg == NULL)
	{
	  strcpy (buffer, "");
	}
      else
	{
	  strncpy (buffer, msg, sizeof (buffer) - 1);
	  buffer[MAX_ERROR_STRING - 1] = '\0';
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 2, trigger->name, buffer);
    }

  return error;
}

/*
 * find_routine () - parser_walk_tree function: sets *arg when the tree may call a stored procedure, function or method,
 *		     also through a view, whose query the tree does not hold
 */
static PT_NODE *
find_routine (PARSER_CONTEXT * parser, PT_NODE * node, void *arg, int *continue_walk)
{
  PT_NODE *entity;

  if (node->node_type == PT_METHOD_CALL)
    {
      *(bool *) arg = true;
    }
  else if (node->node_type == PT_SPEC)
    {
      for (entity = node->info.spec.flat_entity_list; entity != NULL; entity = entity->next)
	{
	  if (entity->info.name.db_object != NULL && db_is_vclass (entity->info.name.db_object) > 0)
	    {
	      *(bool *) arg = true;
	    }
	}
    }

  if (*(bool *) arg)
    {
      *continue_walk = PT_STOP_WALK;
    }

  return node;
}

/*
 * eval_condition() - The function evaluates the input trigger condition.
 *    return: TR_RETURN_ERROR/TR_RETURN_TRUE/TR_RETURN_FALSE
 *    trigger(in):
 *    current(in):
 *    temp(in):
 *    status(in):
 *
 */
static int
eval_condition (TR_TRIGGER * trigger, DB_OBJECT * current, DB_OBJECT * temp, bool * status)
{
  int error = NO_ERROR;
  TR_ACTIVITY *act;
  DB_VALUE value;
  int pt_status;

  act = trigger->condition;
  if (act == NULL)
    {
      return NO_ERROR;
    }

  if (tr_Trace)
    {
      fprintf (stdout, "TRACE: Evaluating condition for trigger \"%s\".\n", trigger->name);
    }

  if (act->type != TR_ACT_EXPRESSION)
    {
      /* this should have been checked by now */
      error = ER_TR_INVALID_CONDITION_TYPE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
    }
  else
    {
      if (tr_Current_depth <= 1 && ++act->exec_cnt > prm_get_integer_value (PRM_ID_RESET_TR_PARSER)
	  && prm_get_integer_value (PRM_ID_RESET_TR_PARSER) > 0)
	{
	  free_compiled_statement (act);
	  act->exec_cnt = 0;
	}

      error = free_stale_statement (act);
      if (error == NO_ERROR && act->parser == NULL)
	{
	  error = compile_trigger_activity (trigger, act, 1, false);
	}

      if (error == NO_ERROR)
	{
	  if (act->parser == NULL || act->statement == NULL)
	    {
	      /* shouldn't happen */
	      error = ER_TR_INTERNAL_ERROR;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
	    }
	  else
	    {
	      bool calls_routine = false;

	      /* a query in the condition flushes the classes it reads; a routine runs statements that may not */
	      (void) parser_walk_tree ((PARSER_CONTEXT *) act->parser, (PT_NODE *) act->statement, find_routine,
				       &calls_routine, NULL, NULL);
	      if (calls_routine)
		{
		  error = do_flush_before_trigger ();
		  if (error != NO_ERROR)
		    {
		      return error;
		    }
		}

	      if (current == NULL)
		{
		  current = temp;
		  temp = NULL;
		}

	      act->in_use++;
	      pt_status = pt_exec_trigger_stmt ((PARSER_CONTEXT *) act->parser, (PT_NODE *) act->statement, current,
						temp, &value);
	      act->in_use--;
	      /*
	       * recall that pt_exec_trigger_stmt can return a positive
	       * value for success, errors must be checked against negative
	       */
	      if (pt_status < 0)
		{
		  error = signal_evaluation_error (trigger, ER_TR_CONDITION_EVAL);
		  /* The next firing reuses the parser and must not see this error. An outer firing that evaluates the same
		   * condition still reports it. */
		  if (act->in_use == 0)
		    {
		      pt_reset_error ((PARSER_CONTEXT *) act->parser);
		    }
		}
	      else
		{
		  *status = value_as_boolean (&value);
		}

	      /*
	       * kludage, until we figure out how to reuse the same
	       * parser over and over, we have to throw away the
	       * copmiled expression and do it again the next time
	       */
#if 0
	      free_compiled_statement (act);
#endif /* 0 */

	    }
	}
    }

  return error;
}

/*
 * tr_check_recursivity() - Analyze the trigger stack and detect if the given trigger has occured earlier: this is a way
 *                          to detect recursive trigger chains at runtime.
 *    return: TR_DECISION_CONTINUE - no recursion found
 *            TR_DECISION_HALT_WITH_ERROR - found recursive triggers
 *            TR_DECISION_DO_NOT_CONTINUE - found recursive STATEMENT trigger
 *    oid (in): OID of trigger to analyze
 *    stack(in): array of stack_size OIDs of the calling triggers
 *    stack_size(in):
 *    is_statement(in): if the current trigger is a STATEMENT one and it turns out it is recursive,
 *                      ignore it silently, with no error
 */
static TR_RECURSION_DECISION
tr_check_recursivity (OID oid, OID stack[], int stack_size, bool is_statement)
{
  int i, min;

  assert (stack);
  assert (stack_size < TR_MAX_RECURSION_LEVEL);

  /* we allow recursive triggers, if they are not STATEMENT triggers */
  if (!is_statement)
    {
      return TR_DECISION_CONTINUE;
    }

  min = MIN (stack_size, TR_MAX_RECURSION_LEVEL);
  for (i = 0; i < min; i++)
    {
      if (OID_EQ (&oid, &stack[i]))
	{
	  /* this is a STATEMENT trigger, we should not go further with the action, but we should allow the call to
	   * succeed.
	   */
	  return TR_DECISION_DO_NOT_CONTINUE;
	}
    }

  return TR_DECISION_CONTINUE;
}

/*
 * eval_action() - The function evaluates the input trigger action.
 *    return: int
 *    trigger(in):
 *    current(in):
 *    temp(in):
 *    reject(in):
 *
 */
static int
eval_action (TR_TRIGGER * trigger, DB_OBJECT * current, DB_OBJECT * temp, bool * reject)
{
  int error = NO_ERROR;
  TR_ACTIVITY *act;
  DB_VALUE value;
  int pt_status;
  OID oid_of_trigger;
  TR_RECURSION_DECISION dec;
  bool is_statement = false;
  bool used_cached_statement = true;
  bool reloaded = false;
  bool skip_reloaded = false;
  void *outer_parser = NULL;
  void *outer_statement = NULL;

  if (trigger->object)
    {
      oid_of_trigger = trigger->object->oid_info.oid;
    }
  else
    {
      error = ER_TR_INTERNAL_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
      return error;
    }

  assert (0 < tr_Current_depth);

  /* If this is NOT a statement trigger, we just continue through. Recursive triggers will step past the max depth and
   * will be rejected. STATEMENT triggers, on the other side, should be fired only once. This is why we keep the OID
   * stack and we check it if we have a STATEMENT trig.
   */
  is_statement = (trigger->event == TR_EVENT_STATEMENT_DELETE || trigger->event == TR_EVENT_STATEMENT_INSERT
		  || trigger->event == TR_EVENT_STATEMENT_UPDATE);

  if (is_statement)
    {
      dec = tr_check_recursivity (oid_of_trigger, tr_Stack, tr_Current_depth - 1, is_statement);
      switch (dec)
	{
	case TR_DECISION_HALT_WITH_ERROR:
	  error = ER_TR_EXCEEDS_MAX_REC_LEVEL;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 2, tr_Current_depth, trigger->name);
	  return error;

	case TR_DECISION_DO_NOT_CONTINUE:
	  return NO_ERROR;

	case TR_DECISION_CONTINUE:
	  break;
	}
    }

  if (tr_Current_depth <= TR_MAX_RECURSION_LEVEL)
    {
      tr_Stack[tr_Current_depth - 1] = oid_of_trigger;
    }
  else
    {
      assert (false);
    }

  act = trigger->action;
  if (act != NULL)
    {
      if (tr_Trace)
	{
	  fprintf (stdout, "TRACE: Executing action for trigger \"%s\".\n", trigger->name);
	}

      switch (act->type)
	{
	case TR_ACT_REJECT:
	  *reject = true;
	  break;

	case TR_ACT_INVALIDATE:
	  tr_Invalid_transaction = true;
	  /* remember the name for the error message */
	  strncpy (tr_Invalid_transaction_trigger, trigger->name, sizeof (tr_Invalid_transaction_trigger) - 1);
	  break;

	case TR_ACT_PRINT:
	  if (trigger->action->source != NULL)
	    {
	      fprintf (stdout, "%s\n", trigger->action->source);
	    }
	  break;

	case TR_ACT_EXPRESSION:
	  if (act->parser != NULL && is_merge_action ((PT_NODE *) act->statement))
	    {
	      /* A MERGE is compiled at each firing. Set aside the one of an outer firing, which still runs, or the one
	       * that CREATE TRIGGER compiled. */
	      outer_parser = act->parser;
	      outer_statement = act->statement;
	      act->parser = NULL;
	      act->statement = NULL;
	    }
	  error = do_flush_before_trigger ();
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	compile_stmt_again:
	  if (tr_Current_depth <= 1 && ++act->exec_cnt > prm_get_integer_value (PRM_ID_RESET_TR_PARSER)
	      && prm_get_integer_value (PRM_ID_RESET_TR_PARSER) > 0)
	    {
	      free_compiled_statement (act);
	      act->exec_cnt = 0;
	    }
	  error = free_stale_statement (act);
	  if (error == NO_ERROR && act->parser == NULL)
	    {
	      /*
	       * A call with arguments to a procedure that has moved does not fail.
	       * It compiles as a method call on its first argument.
	       * So the procedure of such a call is looked up before the call is compiled.
	       */
	      if (!reloaded && block_call_has_arguments (trigger))
		{
		  bool moved = false;

		  error = reload_moved_block_trigger (trigger, &moved);
		  if (error != NO_ERROR)
		    {
		      break;
		    }
		  if (moved)
		    {
		      reloaded = true;

		      error = follow_reloaded_block_trigger (trigger, &act, &skip_reloaded);
		      if (error != NO_ERROR || skip_reloaded)
			{
			  break;
			}
		    }
		}

	      error = compile_trigger_activity (trigger, act, 0, false);
	      used_cached_statement = false;

	      /*
	       * A call without arguments to a procedure that has moved compiles.
	       * It fails when it runs, which is handled below.
	       * The trigger is read again here as well in case the compiling fails.
	       */
	      if (error != NO_ERROR && !reloaded)
		{
		  bool moved = false;
		  int reload_error;

		  reload_error = reload_moved_block_trigger (trigger, &moved);
		  if (reload_error != NO_ERROR)
		    {
		      error = reload_error;
		    }
		  else if (moved)
		    {
		      reloaded = true;
		      er_clear ();

		      error = follow_reloaded_block_trigger (trigger, &act, &skip_reloaded);
		      if (error != NO_ERROR || skip_reloaded)
			{
			  break;
			}

		      error = compile_trigger_activity (trigger, act, 0, false);
		    }
		}
	    }

	  if (error != NO_ERROR)
	    {
	      break;
	    }

	  if (act->parser == NULL || act->statement == NULL)
	    {
	      /* shouldn't happen */
	      error = ER_TR_INTERNAL_ERROR;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
	    }
	  else
	    {
	      if (current == NULL)
		{
		  current = temp;
		  temp = NULL;
		}

	      act->in_use++;
	      pt_status =
		pt_exec_trigger_stmt ((PARSER_CONTEXT *) act->parser, (PT_NODE *) act->statement, current, temp,
				      &value);
	      act->in_use--;

	      /* If using the cached statement and ER_QPROC_INVALID_XASLNODE error returned, It means that the
	       * act->statement is old or invalid. It should be re-compiled again.
	       */
	      if (pt_status == ER_QPROC_INVALID_XASLNODE && used_cached_statement)
		{
		  free_compiled_statement (act);

		  er_clear ();
		  goto compile_stmt_again;
		}

	      /*
	       * the owner of a PL/CSQL block action may have been changed
	       * by another transaction or by the action itself
	       */
	      if (pt_status < 0 && !reloaded && er_errid () == ER_SP_NOT_EXIST)
		{
		  bool moved = false;

		  /* an error in reading the trigger again is reported below in place of the failed call */
		  (void) reload_moved_block_trigger (trigger, &moved);
		  if (moved)
		    {
		      reloaded = true;
		      er_clear ();

		      error = follow_reloaded_block_trigger (trigger, &act, &skip_reloaded);
		      if (error != NO_ERROR || skip_reloaded)
			{
			  break;
			}

		      goto compile_stmt_again;
		    }
		}

	      /*
	       * recall that pt_exec_trigger_stmt can return positive
	       * values to indicate success, errors must be explicitly
	       * checked for < 0
	       */

	      if (pt_status < 0)
		{
		  error = signal_evaluation_error (trigger, ER_TR_ACTION_EVAL);
		  /*
		   * Reset the error stuff so that we'll try things
		   * afresh the next time we reuse this parser.
		   */
		  pt_reset_error ((PARSER_CONTEXT *) act->parser);
		}

	      /*
	       * kludge, until we figure out how to reuse the same
	       * parser over and over, we have to throw away the
	       * copmiled expression and do it again the next time
	       */
#if 0
	      free_compiled_statement (act);
#endif /* 0 */
	    }
	  break;

	default:
	  error = ER_TR_INTERNAL_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
	  break;
	}
    }

  /* the trigger may have been read again, which frees the action it had */
  act = trigger->action;
  if (act != NULL && act->parser != NULL && is_merge_action ((PT_NODE *) act->statement))
    {
      /* A MERGE is checked for authorization when it is compiled. It is compiled at each firing, so that a privilege
       * revoked since is noticed. */
      free_compiled_statement (act);
    }
  if (outer_parser != NULL)
    {
      act->parser = outer_parser;
      act->statement = outer_statement;
    }

  return error;
}

/*
 * execute_activity() - The function executes the condition or action or condition and action of the trigger according to
 *                      the following rules.
 *    return: int
 *    trigger(in): trigger
 *    tr_time(in): execution time
 *    current(in):
 *    temp(in):
 *    rejected(in):
 *
 * Note:
 *    If the execution of the condition is the same as the argument time, the condition will be evaluated.
 *    If the condition is evaluated as true, or the execution time of the condition is less than the argument time,
 *    the action will be considered.
 *    If the action is considered and the execution time of the action is the same as the argument time,
 *    the action will be executed.
 *    The function returns TR_RETURN_ERROR if there is an error.
 *    Otherwise, it returns TR_RETURN_TRUE if the action is executed or does not need to be executed (because of the
 *    condition), or TR_RETURN_FALSE for the other cases.
 *    If the action is "REJECT", the argument is_reject_action returns true.
 */
static int
execute_activity (TR_TRIGGER * trigger, DB_TRIGGER_TIME tr_time, DB_OBJECT * current, DB_OBJECT * temp, bool * rejected)
{
  int rstatus;
  bool execute_action;
  DB_OBJECT *save_user;

  save_user = NULL;
  if (trigger->owner != NULL)
    {
      save_user = Au_user;
      if (AU_SET_USER (trigger->owner))
	{
	  return TR_RETURN_ERROR;
	}
    }

  rstatus = TR_RETURN_TRUE;
  *rejected = false;

  /* assume that we will be removing the trigger by returning true */
  execute_action = true;

  /*
   * If the trigger isn't active, ignore it.  It would be more effecient if the inactive triggers could be filtered from
   * the lists as the combined list is built
   */
  if (trigger->status == TR_STATUS_ACTIVE)
    {
      sp_depth_guard trigger_guard (sp_In_trigger_depth);
      const bool row_event = (tr_time != TR_TIME_DEFERRED
			      && (trigger->event == TR_EVENT_INSERT || trigger->event == TR_EVENT_UPDATE
				  || trigger->event == TR_EVENT_DELETE));
      sp_frame_guard class_frame (row_event ? trigger->class_mop : NULL,
				  row_event && trigger->event != TR_EVENT_INSERT);

      if (trigger->condition != NULL)
	{
	  execute_action = false;
	  if (trigger->condition->time == tr_time)
	    {
	      if (eval_condition (trigger, current, temp, &execute_action) != NO_ERROR)
		{
		  rstatus = TR_RETURN_ERROR;
		}
	    }
	  else if ((int) trigger->condition->time > (int) tr_time)
	    {
	      /* activity is to be considered later, return false */
	      rstatus = TR_RETURN_FALSE;
	    }

	  else
	    {
	      /*
	       * else, the time has passed, only see this if the condition has
	       * been fired but the action comes later
	       */
	      execute_action = true;
	    }
	}

      if (execute_action && trigger->action != NULL)
	{
	  if (trigger->action->time == tr_time)
	    {
	      if (eval_action (trigger, current, temp, rejected) != NO_ERROR)
		{
		  rstatus = TR_RETURN_ERROR;
		}

	    }
	  else
	    {
	      /*
	       * the action is not ready yet, return false to keep it
	       * on the list
	       */

	      rstatus = TR_RETURN_FALSE;
	    }
	}
    }

  if (save_user != NULL)
    {
      if (AU_SET_USER (save_user))
	{
	  // what can this mean ?
	  rstatus = TR_RETURN_ERROR;
	}
    }

  return rstatus;
}

/*
 * tr_execute_activities() - The function executes the conditions or actions or conditions and actions of all triggers
 *                           in the array that have the input execution time
 *    return: int
 *    state(in): trigger state
 *    tr_time(in): execution time
 *    current(in): object associated with "current"
 *    temp(in): object associated with "new" or "old"
 *
 * Note:
 *    The input execution time must not be TR_TIME_DEFERRED. For triggers in the array whose conditions are executed
 *    and evaluated as true, their actions are also executed if they have the same execution time.
 *    These triggers are then removed from the array. If any of these triggers has an action whose execution time is greater
 *    than the execution time of its condition, the trigger is still kept in the array.
 *    In the course of evaluating conditions and actions, if a "REJECT" action is encountered, the event action and
 *    all the conditions and actions that are not yet executed will be suspended.
 */
static int
tr_execute_activities (TR_STATE * state, DB_TRIGGER_TIME tr_time, DB_OBJECT * current, DB_OBJECT * temp)
{
  int error = NO_ERROR;
  TR_TRIGLIST *t, *next;
  int status;
  bool rejected;

  for (t = state->triggers, next = NULL; t != NULL && error == NO_ERROR; t = next)
    {
      next = t->next;

      status = execute_activity (t->trigger, tr_time, current, temp, &rejected);

      if (status == TR_RETURN_TRUE)
	{
	  /* if rejected, signal an error and abort */
	  if (rejected)
	    {
	      error = ER_TR_REJECTED;
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, error, 1, t->trigger->name);
	    }

	  /* successful processing, remove it from the list */
	  remove_trigger_list_element (&state->triggers, t);
	}
      else if (status == TR_RETURN_ERROR)
	{
	  ASSERT_ERROR_AND_SET (error);
	}

      /* else the trigger isn't ready yet, leave it on the list */
    }

  return error;
}

/*
 * run_user_triggers() - This runs triggers on the user trigger cache.
 *    return: error code
 *    event(in): event type to run
 *    time(in):
 *
 * Note:
 *    It is called by the various functions that handle various types of user trigger events.
 *    Because the user triggers are maintained on a cache, we have to validate it before we can proceed.
 *    We don't really have to worry about times right now because the user triggers all have limitations on their times.
 *    The trigger cache will be sorted in priority order.  We could have multiple lists for each type
 *    but don't bother right now since there aren't likely to be very many of these.
 */
static int
run_user_triggers (DB_TRIGGER_EVENT event, DB_TRIGGER_TIME time)
{
  TR_TRIGLIST *t;
  TR_STATE *state_p;
  int error = NO_ERROR;
  int status;
  bool rejected;

  /* check the cache */
  if (!tr_User_triggers_valid)
    {
      if (tr_update_user_cache () != NO_ERROR)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
    }

  for (t = tr_User_triggers; t != NULL && !error; t = t->next)
    {
      if (t->trigger->event == event && t->trigger->status == TR_STATUS_ACTIVE)
	{
	  state_p = NULL;
	  if (start_state (&state_p, t->trigger->name) == NULL)
	    {
	      ASSERT_ERROR_AND_SET (error);
	      break;
	    }

	  status = execute_activity (t->trigger, time, NULL, NULL, &rejected);

	  tr_finish (state_p);

	  if (status == TR_RETURN_TRUE)
	    {
	      /* if rejected, signal an error and abort */
	      if (rejected)
		{
		  error = ER_TR_REJECTED;
		  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, error, 1, t->trigger->name);
		}
	    }
	  else if (status == TR_RETURN_ERROR)
	    {
	      ASSERT_ERROR_AND_SET (error);
	    }
	}
    }

  return error;
}

/* TRIGGER SIGNALING */

/*
 * compare_recursion_levels() - The function compares two recursion levels.
 *    return: int
 *    rl_1(in): a recursion level
 *    rl_2(in): a recursion level
 *
 * Note:
 *    It returns 0 if they are equal,
 *    1 if the the first is greater than the second, or
 *    -1 if the first is less than the second.
 */
static int
compare_recursion_levels (int rl_1, int rl_2)
{
  int ret;

  if (rl_1 == rl_2)
    {
      ret = 0;
    }
  else
    {
      ret = (rl_1 > rl_2) ? 1 : -1;
    }

  return ret;
}

/*
 * start_state() - This is used to create a new state or validate an existing one.
 *    return: state structure
 *    current(in): existing state pointer
 *    name(in):
 *
 * Note:
 *    If we have to create a new one, check the recursion level for runaway triggers.
 */
static TR_STATE *
start_state (TR_STATE ** current, const char *name)
{
  TR_STATE *state;

  state = *current;
  if (state == NULL)
    {
      ++tr_Current_depth;
      if (compare_recursion_levels (tr_Current_depth, tr_Maximum_depth) > 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_EXCEEDS_MAX_REC_LEVEL, 2, tr_Maximum_depth, name);
	  --tr_Current_depth;
	}
      else
	{
	  state = make_state ();
	  if (state != NULL)
	    {
	      *current = state;
	    }
	}
    }

  return state;
}

/*
 * tr_prepare_statement() - This is called by do_statement() to prepare a trigger state structure for triggers that
 *                          will be raised by a statement.
 *    return: error code
 *    state_p(out):
 *    event(in): event type
 *    class(in): class being touched
 *    attcount(in): number of entries in attribute name array
 *    attnames(in): attribute name array
 *
 * Note:
 *    Could build the trigger list separately and pass it to tr_prepare() but in this case we will always
 *    be throwing away the merged list so it doesn't really matter.
 *    If the statement is repeatable (in ESQL) it would be better if we could cache the trigger list in the parse tree
 *    rather than having to derive it each time.
 */
int
tr_prepare_statement (TR_STATE ** state_p, DB_TRIGGER_EVENT event, DB_OBJECT * class_mop, int attcount,
		      const char **attnames)
{
  int error = NO_ERROR;
  TR_STATE *state;
  TR_TRIGLIST *triggers;
  TR_SCHEMA_CACHE *cache;
  int i, save;

  /*
   * Since we may be accessing this through a view, disable authorization during the building of the trigger lists.
   * Later when we actually evaluate the trigger condition/action, we will temporarily set the effective user
   * to the owner of the trigger.
   */
  AU_SAVE_AND_DISABLE (save);

  /* locate the list of triggers for this event */
  triggers = NULL;

  /* could avoid repeated schema authorization checks */
  error = sm_get_trigger_cache (class_mop, NULL, 0, (void **) &cache);
  if (error != NO_ERROR)
    {
      if (error == ER_HEAP_UNKNOWN_OBJECT)
	{
	  /* Probably the client re-uses existing parse tree which refers a dropped table. To confirm it includes a
	   * modified table, raise ER_QPROC_INVALID_XASLNODE.
	   */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	}

      goto error_return;
    }

  if (cache != NULL)
    {
      if (tr_validate_schema_cache (cache, class_mop))
	{
	  goto error_return;
	}

      if (event < cache->array_length)
	{
	  if (merge_trigger_list (&triggers, cache->triggers[event], 0))
	    {
	      goto error_return;
	    }
	}
      /* else error ? */
    }

  for (i = 0; i < attcount; i++)
    {
      error = sm_get_trigger_cache (class_mop, attnames[i], 0, (void **) &cache);
      if (error != NO_ERROR)
	{
	  if (error == ER_HEAP_UNKNOWN_OBJECT)
	    {
	      /* Probably the client re-uses existing parse tree which refers a dropped table. To confirm it includes a
	       * modified table, raise ER_QPROC_INVALID_XASLNODE.
	       */
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	    }
	  goto error_return;
	}

      if (cache != NULL)
	{
	  if (tr_validate_schema_cache (cache, class_mop))
	    {
	      goto error_return;
	    }
	  else
	    {
	      if (event < cache->array_length)
		{
		  error = merge_trigger_list (&triggers, cache->triggers[event], 0);
		  if (error != NO_ERROR)
		    {
		      goto error_return;
		    }
		}
	    }
	}
    }

  /*
   * Construct a state structure for these events.  If we get to the point where we can cache the trigger list
   * in the parse tree, the list should be returned here and passed to tr_prepare().
   */
  if (triggers != NULL)
    {
      /* pass in the first trigger name for the recursion error message */
      state = start_state (state_p, triggers->trigger->name);
      if (state == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  goto error_return;
	}
      else
	{
	  if (state->triggers == NULL)
	    {
	      state->triggers = triggers;
	    }
	  else
	    {
	      error = merge_trigger_list (&state->triggers, triggers, 1);
	      if (error != NO_ERROR)
		{
		  ASSERT_ERROR_AND_SET (error);
		  goto error_return;
		}
	    }
	}
    }

  AU_RESTORE (save);
  return error;

error_return:
  if (triggers != NULL)
    {
      tr_free_trigger_list (triggers);
    }

  AU_RESTORE (save);

  ASSERT_ERROR_AND_SET (error);
  return error;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * tr_prepare() - This begins the preparation for trigger evaluation.
 *    It may be called multiple times before calling tr_before().
 *    return: error code
 *    state_p(in): list of triggers to be prepared
 *    triggers(in):
 *
 */
int
tr_prepare (TR_STATE ** state_p, TR_TRIGLIST * triggers)
{
  int error = NO_ERROR;
  TR_STATE *state;
  const char *name;
  int save;

  /*
   * Disable authorization here since trigger scheduling is independent
   * of the current user.  This will only only be necessary if we
   * have to fetch the trigger's owning class for some reason here.
   */
  AU_SAVE_AND_DISABLE (save);

  /* pass in the first trigger name for the recursion error message */
  name = (triggers != NULL) ? triggers->trigger->name : NULL;
  state = start_state (state_p, name);
  if (state == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
    }
  else
    {
      merge_trigger_list (&state->triggers, triggers, 0);
    }

  AU_RESTORE (save);

  return error;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * tr_prepare_class() - This is used to prepare a trigger state for an event on a class.
 *    return: error code
 *    state_p(in/out): trigger state pointer
 *    cache(in): class trigger cache
 *    class_mop(in): class mop
 *    event(in): event being raised
 *
 */
int
tr_prepare_class (TR_STATE ** state_p, TR_SCHEMA_CACHE * cache, MOP class_mop, DB_TRIGGER_EVENT event)
{
  int error = NO_ERROR;
  TR_STATE *state;
  TR_TRIGLIST *triggers;
  const char *name;
  int save;

  if (!TR_EXECUTION_ENABLED)
    {
      *state_p = NULL;
      return NO_ERROR;
    }

  if (cache == NULL)
    {
      return NO_ERROR;
    }

  /*
   * Disable authorization here since trigger scheduling is independent * of the current user.
   * This will only only be necessary if we have to fetch the trigger's owning class for some reason here.
   */
  AU_SAVE_AND_DISABLE (save);

  if (tr_validate_schema_cache (cache, class_mop) != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
    }
  else if (event < cache->array_length)
    {
      triggers = cache->triggers[event];

      /* pass in name of first trigger for message */
      name = (triggers != NULL) ? triggers->trigger->name : NULL;
      state = start_state (state_p, name);
      if (state == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	}
      else
	{
	  merge_trigger_list (&state->triggers, triggers, 0);
	}
    }
  else
    {
      assert (false);
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_finish() - The function wraps up the firing of a trigger.
 *    return: none
 *    state(in): trigger execution state
 *
 * Note: The function wraps up the firing of a trigger.
 *    Note that at this point, only triggers containing deferred conditions or actions remain in the array and
 *    the list of raised triggers.
 */
static void
tr_finish (TR_STATE * state)
{
  /* if we have to touch the trigger class for any reason, we'll need to disable authorization here */

  if (state)
    {
      free_state (state);
      --tr_Current_depth;
    }
}

/*
 * tr_abort() - The function aborts the rest of the trigger firing operation.
 *    In addition to freeing the state, this will also cancel anything on the raised trigger list.
 *    return: none
 *    state(in): trigger execution state
 *
 */
void
tr_abort (TR_STATE * state)
{
  /* if we have to touch the trigger class for any reason, we'll need to disable authorization here */

  /* don't really need to do anything other than free the existing state */
  if (state)
    {
      tr_finish (state);
    }
}

/*
 * tr_before_object() - The function tr_before_object should be used after tr_prepare.
 *    return: error
 *    state(in): trigger execution state
 *    current(in): current event object
 *    temp(in): temporary event object
 *
 * Note:
 *    See the Note of tr_prepare.
 *    Trigger conditions and actions with execution time BEFORE are evaluated and executed in tr_before_object other
 *    conditions and actions are handled in tr_after_object.
 *
 */
int
tr_before_object (TR_STATE * state, DB_OBJECT * current, DB_OBJECT * temp)
{
  int error = NO_ERROR;

  if (!TR_EXECUTION_ENABLED)
    {
      return NO_ERROR;
    }

  if (state)
    {
      error = tr_execute_activities (state, TR_TIME_BEFORE, current, temp);
      if (error != NO_ERROR)
	{
	  tr_abort (state);
	}
    }

  return error;
}

/*
 * tr_before() - The function tr_before should be used after tr_prepare.
 *    return: error code
 *    state(in): trigger execution state
 *
 * Note:
 *    See the Note of tr_prepare.
 *    Trigger conditions and actions with execution time BEFORE are evaluated and executed in tr_before;
 *    other conditions and actions are handled in tr_after.
 */
int
tr_before (TR_STATE * state)
{
  return tr_before_object (state, NULL, NULL);
}

/*
 * tr_after_object() - The function executes all AFTER conditions and actions,
 *                     and does preparation work for all DEFERRED conditions and actions of the triggers fired.
 *    return: error code
 *    state(in): trigger execution state
 *    current(in): current event object
 *    temp(in): temporary event object
 *
 */
int
tr_after_object (TR_STATE * state, DB_OBJECT * current, DB_OBJECT * temp)
{
  int error = NO_ERROR;

  if (!TR_EXECUTION_ENABLED)
    {
      return NO_ERROR;
    }

  if (state)
    {
      error = tr_execute_activities (state, TR_TIME_AFTER, current, temp);

      if (error != NO_ERROR)
	{
	  tr_abort (state);
	}
      else
	{
	  /*
	   * at this point, the only things remaining on the state trigger list are deferred conditions and actions.
	   * Add them to the end of the global list.
	   */
	  if (state->triggers != NULL)
	    {
	      add_deferred_activities (state->triggers, current);
	      state->triggers = NULL;
	    }
	  tr_finish (state);
	}
    }

  return error;
}

/*
 * tr_after() - The function executes all AFTER conditions and actions, and
 *              does preparation work for all DEFERRED conditions and actions of the triggers fired.
 *    return: error code
 *    state(in): trigger execution state
 *
 */
int
tr_after (TR_STATE * state)
{
  return tr_after_object (state, NULL, NULL);
}

/*
 * tr_has_user_trigger() - Check whether has a trigger to execute at commit|rollback
 *    return: error code
 * has_user_trigger(out): true, if has user trigger to execute, otherwise false
 */
int
tr_has_user_trigger (bool * has_user_trigger)
{
  TR_TRIGLIST *t;
  int error = NO_ERROR;
  bool has_user_trigger_local;

  assert (has_user_trigger != NULL);
  if (!TR_EXECUTION_ENABLED)
    {
      *has_user_trigger = false;
      return NO_ERROR;
    }

  if (tr_Deferred_activities)
    {
      *has_user_trigger = true;
      return NO_ERROR;
    }

  if (!tr_User_triggers_valid)
    {
      if (tr_update_user_cache () != NO_ERROR)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
    }

  has_user_trigger_local = false;
  for (t = tr_User_triggers; t != NULL; t = t->next)
    {
      if (t->trigger->status == TR_STATUS_ACTIVE)
	{
	  has_user_trigger_local = true;
	  break;
	}
    }

  *has_user_trigger = has_user_trigger_local;
  return NO_ERROR;
}

/*
 * tr_check_commit_triggers() - This is called by tran_commit() early in the commit sequence.
 *    return: error code
 *    time(in):
 *
 * Note:
 *    This is called by tran_commit() early in the commit sequence.
 *    It will execute any deferred trigger activities.
 *    It may return an error which means that the transaction is not committable.
 */
int
tr_check_commit_triggers (DB_TRIGGER_TIME time)
{
  int error = NO_ERROR;
  bool prepared = false;
  bool ran = false;

  if (time == TR_TIME_BEFORE)
    {
      prepared = tr_Commit_triggers_prepared;
      ran = tr_Commit_triggers_ran;
      tr_Commit_triggers_prepared = false;
      tr_Commit_triggers_ran = false;
    }

  /*
   * If trigger firing has been disabled, do nothing.
   * This is currently used by the loader to disable triggers firing.
   */
  if (!TR_EXECUTION_ENABLED)
    {
      return NO_ERROR;
    }

  if (prepared)
    {
      /* A prepared transaction runs no statement (ER_LOG_2PC_PREPARED_ONLY_END); its commit triggers and deferred
       * activities ran before the prepare and are part of what it prepared. Anything deferred here is left from
       * the transaction a 2PC attach replaced. */
      flush_deferred_activities ();
    }
  else
    {
      /*
       * Do we run the deferred activities before the commit triggers ?
       * If not, the commit trigger can schedule deferred activities as well.
       */

      /* after a failed prepare the BEFORE COMMIT triggers ran already; what was deferred since runs below */
      if (!ran && run_user_triggers (TR_EVENT_COMMIT, time))
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
    }

  /*
   * if this returns an error, we may wish to override it with a more generic trigger error.
   */
  if (time == TR_TIME_BEFORE)
    {
      if (!prepared && tr_execute_deferred_activities (NULL, NULL))
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}

      if (!prepared && tr_Invalid_transaction)
	{
	  error = ER_TR_TRANSACTION_INVALIDATED;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, tr_Invalid_transaction_trigger);
	}
      else if (tr_Uncommitted_triggers != NULL)
	{
	  /* the things on this list are going to make it */
	  tr_free_trigger_list (tr_Uncommitted_triggers);
	  tr_Uncommitted_triggers = NULL;
	}
    }

  /*
   * clear this flag so we know when triggers are updated during a transaction
   */
  tr_User_triggers_modified = 0;

  return error;
}

/*
 * tr_check_prepare_triggers() - This is called before a 2PC prepare of the transaction.
 *    return: error code
 *
 * Note:
 *    A prepared transaction runs no statement until its commit or rollback, so what its commit would run first,
 *    the BEFORE COMMIT triggers and the deferred trigger activities, runs here and becomes part of what is
 *    prepared. An error means that the transaction cannot be prepared; it stays active, as after a commit that
 *    the same error refuses. The commit after a successful prepare runs them no more, see
 *    tr_set_commit_triggers_prepared ().
 */
int
tr_check_prepare_triggers (void)
{
  int error = NO_ERROR;

  if (!TR_EXECUTION_ENABLED)
    {
      return NO_ERROR;
    }

  /* once per transaction: a prepare that failed after them leaves their changes in the transaction, and the next
   * prepare or the commit must not repeat them */
  if (!tr_Commit_triggers_ran)
    {
      if (run_user_triggers (TR_EVENT_COMMIT, TR_TIME_BEFORE))
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
      tr_Commit_triggers_ran = true;
    }

  if (tr_execute_deferred_activities (NULL, NULL))
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  if (tr_Invalid_transaction)
    {
      error = ER_TR_TRANSACTION_INVALIDATED;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, tr_Invalid_transaction_trigger);
    }

  return error;
}

/*
 * tr_set_commit_triggers_prepared() - The transaction of the client is prepared for 2PC: after
 *    tr_check_prepare_triggers () and a successful prepare, or after a 2PC attach to a prepared transaction.
 *    return: none
 *
 * Note:
 *    Its commit (tr_check_commit_triggers (TR_TIME_BEFORE)) then runs no BEFORE COMMIT trigger and no deferred
 *    activity: the statements would be refused, and the commit with them. The triggers after the commit run as
 *    always. A rollback clears it.
 */
void
tr_set_commit_triggers_prepared (void)
{
  tr_Commit_triggers_prepared = true;
}

/*
 * tr_commit_triggers_have_run() - whether a 2PC prepare of the transaction ran the BEFORE COMMIT triggers, and what
 *    they did is still in the transaction (tr_check_prepare_triggers ())
 *    return: true or false
 */
bool
tr_commit_triggers_have_run (void)
{
  return tr_Commit_triggers_ran;
}

/*
 * tr_forget_commit_triggers_ran() - what the BEFORE COMMIT triggers did at a 2PC prepare is rolled back (to a user
 *    savepoint taken before they ran), so the next prepare or the commit runs them again
 *    return: none
 */
void
tr_forget_commit_triggers_ran (void)
{
  tr_Commit_triggers_ran = false;
}

/*
 * tr_check_rollback_triggers() - This is called by tran_abort early in the abort sequence.
 *    return: none
 *    time(in):
 *
 * Note:
 *    It will toss out any deferred activities and raise any triggers on the abort event.
 *    The abort operation itself cannot be rejected.
 *    We also perform some housekeeping here for the user trigger cache.
 */
void
tr_check_rollback_triggers (DB_TRIGGER_TIME time)
{
  TR_TRIGLIST *t, *next;

  tr_Commit_triggers_prepared = false;
  tr_Commit_triggers_ran = false;

  /*
   * If trigger firing has been disabled, do nothing.
   * This is currently used by the loader to disable triggers firing.
   */
  if (!TR_EXECUTION_ENABLED)
    {
      return;
    }

  /*
   * Run user triggers FIRST, even if they were created during this transaction.
   */
  (void) run_user_triggers (TR_EVENT_ROLLBACK, time);

  /*
   * can the rollback triggers have deferred activities ? if so need to execute the deferred list now
   */

  /*
   * make sure that any triggers created during this session are removed,
   * especially those on the rollback event itself
   */
  if (tr_Uncommitted_triggers != NULL)
    {
      for (t = tr_Uncommitted_triggers, next = NULL; t != NULL; t = next)
	{
	  next = t->next;
	  /* this will also remove it from the tr_Uncommitted_triggers list */
	  tr_drop_trigger_internal (t->trigger, 1, false);
	}
      /*
       * shouldn't be necessary if tr_drop_trigger_intenral is doing its job
       */
      tr_free_trigger_list (tr_Uncommitted_triggers);
      tr_Uncommitted_triggers = NULL;
    }

  /* ignore any deferred activities */
  flush_deferred_activities ();

  /* this always gets cleared when the transaction aborts */
  tr_Invalid_transaction = false;

  if (tr_User_triggers_modified)
    {
      tr_User_triggers_valid = 0;
      tr_User_triggers_modified = 0;
    }
}

/*
 * tr_check_partial_rollback_triggers() - This is called when the transaction is rolled back to a savepoint.
 *    return: none
 */
void
tr_check_partial_rollback_triggers (void)
{
  if (tr_User_triggers_modified)
    {
      tr_invalidate_user_cache ();
    }
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * tr_check_timeout_triggers() - This is called whenever a lock timeout ocurrs.
 *    return: none
 *
 * Note:
 *    The timeout can't be prevented but the user may wish to insert triggers for side effects.
 */
void
tr_check_timeout_triggers (void)
{
  if (!TR_EXECUTION_ENABLED)
    {
      return;
    }
  (void) run_user_triggers (TR_EVENT_TIMEOUT, TR_TIME_AFTER);
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * tr_check_abort_triggers() - This is called whenever the client is unilaterally aborted for some reason.
 *    return: none
 *
 * Note:
 *    This is called whenever the client is unilaterally aborted for some reason.
 *    This is different than tr_check_rollback_triggers() because that function is only called
 *    if the user voluntarily calls tran_abort().
 */
void
tr_check_abort_triggers (void)
{
  tr_Commit_triggers_prepared = false;
  tr_Commit_triggers_ran = false;

  /*
   * If trigger firing has been disabled, do nothing.
   * This is currently used by the loader to disable triggers firing.
   */
  if (!TR_EXECUTION_ENABLED)
    {
      return;
    }

  /* ignore any deferred activities */
  flush_deferred_activities ();

  /* this always gets cleared when the transaction aborts */
  tr_Invalid_transaction = false;
}

/* DEFERRED ACTIVITY CONTROL */

/*
 * its_deleted() - This is called to look at objects associated with deferred triggers to make sure they still exist.
 *    return: non-zero if the object is deleted
 *    object(in): object to examine
 *
 * Note:
 *    Try to determine this as quickly as posible. This should be a general ws_ function or something.
 */
static int
its_deleted (DB_OBJECT * object)
{
  int deleted = 0;

  /*
   * Ok, in order for the object to be on the deferred trigger list,
   * it must have existed at the time the trigger was raised. If it was deleted, the MOP will have the deleted bit set.
   * The only time we can be referencing a deleted MOP that doesn't have the deleted bit set is if the MOP has never
   * been locked by this transaction.
   * Since we must have locked this object in order to fire a trigger on it, that case isn't possible.
   */

  if (object != NULL)
    {
      /* fast way */
      if (object->decached == 0)
	{
	  deleted = WS_IS_DELETED (object);
	}
      else
	{
	  int error;

	  error = au_fetch_instance_force (object, NULL, AU_FETCH_READ, TM_TRAN_READ_FETCH_VERSION ());
	  if (error == ER_HEAP_UNKNOWN_OBJECT)
	    {
	      deleted = 1;
	    }
	}

      /* Slow but safe way */
#if 0
      error = au_fetch_instance_force (object, &mem, AU_FETCH_READ);
      if (error == ER_HEAP_UNKNOWN_OBJECT)
	deleted = 1;
#endif /* 0 */
    }

  return deleted;
}

/*
 * tr_execute_deferred_activities() - This function executes any deferred activities for a trigger.
 *    return: error code
 *    trigger_object(in): trigger object
 *    target(in): associated target instance
 *
 * Note:
 *    This function executes any deferred activities for a trigger.
 *    If the object argument is NULL, all of the deferred activities for the given trigger are executed.
 *    If supplied, only those activities that are associated with the given target object are executed.
 *    If the target argument is NULL, all deferred activities for the given trigger are executed.
 *    If both arguments are NULL, all deferred activities are executed unconditionally.
 *
 */
int
tr_execute_deferred_activities (DB_OBJECT * trigger_object, DB_OBJECT * target)
{
  int error = NO_ERROR;
  TR_DEFERRED_CONTEXT *c, *c_next;
  TR_TRIGLIST *t, *next, *tail;
  TR_TRIGGER *trigger;
  int status;
  bool rejected;

  /*
   * If trigger firing has been disabled, do nothing.
   * This is currently used by the loader to disable trigger firing.
   */
  if (!TR_EXECUTION_ENABLED)
    {
      return NO_ERROR;
    }

  /* 
   * Before and after triggers resemble a DFS (Depth-First Search) structure,
   * as they execute immediately and deeply within the transaction, processing related operations
   * in a depth-first manner.
   *
   * In contrast, a deferred trigger resembles a BFS (Breadth-First Search) structure,
   * as it delays execution until the end of the transaction, processing all triggers layer by layer.
   */

  for (c = tr_Deferred_activities, c_next = NULL; c != NULL && !error; c = c_next)
    {
      c_next = c->next;
      tr_Current_depth = 1;

      for (t = c->head; t != NULL && !error; t = c->head)
	{
	  tr_Current_depth++;

	  if (compare_recursion_levels (tr_Current_depth, tr_Maximum_depth) > 0)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_EXCEEDS_MAX_REC_LEVEL, 2, tr_Maximum_depth,
		      t->trigger->name);
	      ASSERT_ERROR_AND_SET (error);
	      break;
	    }

	  /* range [head, tail] */
	  for (tail = c->tail; t != NULL && !error; t = next)
	    {
	      next = t->next;
	      trigger = t->trigger;

	      if ((trigger_object == NULL || trigger->object == trigger_object)
		  && (target == NULL || t->target == target))
		{
		  if (its_deleted (t->target))
		    {
		      /*
		       * Somewhere along the line, the target object was deleted, quietly ignore the deferred activity.
		       * If it turns out that we really want to keep these active, we'll have to contend with
		       * what pt_exec_trigger_stmt is going to do when we pass it deleted objects.
		       */
		      remove_deferred_activity (c, t);
		    }
		  else
		    {
		      status = execute_activity (trigger, TR_TIME_DEFERRED, t->target, NULL, &rejected);

		      /* execute_activity() maybe include trigger and change the next pointer. we need get it again. */
		      assert (next == NULL || next == t->next);
		      next = t->next;
		      if (status == TR_RETURN_TRUE)
			{
			  /* successful processing, remove it from the list */
			  remove_deferred_activity (c, t);

			  /* reject can't happen here, even if it does, it is unclear what it would mean */
			}
		      else if (status == TR_RETURN_ERROR)
			{
			  /*
			   * if an error happens, should we invalidate the transaction ?
			   */
			  ASSERT_ERROR_AND_SET (error);
			}

		      /* else, thinks the trigger can't be evaluated yet, shouldn't happen */
		    }
		}

	      if (t == tail)
		{
		  break;
		}
	    }
	}

      /*
       * if we deleted all of the deferred triggers in this context, remove the context as well
       */
      if (c->head == NULL)
	{
	  remove_deferred_context (c);
	}
    }
  tr_Current_depth = 0;

  return error;
}

/*
 * tr_drop_deferred_activities() - This functio removes any deferred activities for a trigger.
 *    return: error code
 *    trigger_object(in): trigger object
 *    target(in): target object
 *
 * Note:
 *    This function removes any deferred activities for a trigger.
 *    If the target argument is NULL, all of the deferred activities for the given trigger are removed.
 *    If supplied, only those activities associated with the target object are removed.
 */
int
tr_drop_deferred_activities (DB_OBJECT * trigger_object, DB_OBJECT * target)
{
  int error = NO_ERROR;
  TR_DEFERRED_CONTEXT *c, *c_next;
  TR_TRIGLIST *t, *next;

  /* could signal some errors here if the trigger isn't deferrable etc. */

  for (c = tr_Deferred_activities, c_next = NULL; c != NULL && !error; c = c_next)
    {
      c_next = c->next;

      for (t = c->head, next = NULL; t != NULL && !error; t = next)
	{
	  next = t->next;

	  if ((trigger_object == NULL || t->trigger->object == trigger_object)
	      && (target == NULL || t->target == target))
	    {
	      if (ws_is_same_object (Au_user, Au_dba_user) || ws_is_same_object (Au_user, t->trigger->owner))
		{
		  remove_deferred_activity (c, t);
		}
	      else
		{
		  error = ER_TR_ACTIVITY_NOT_OWNED;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
		}
	    }
	}

      if (c->head == NULL)
	{
	  remove_deferred_context (c);
	}
    }

  return error;
}

/* TRIGGER OBJECT ACCESSORS */

/*
 * tr_trigger_name() - This function finds the name of the input trigger.
 *    return: const char
 *    trigger_object(in): trigger object
 *    name(out):
 *
 * Note:
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_name (DB_OBJECT * trigger_object, char **name)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *name = NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      *name = ws_copy_string (trigger->name);
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_status() - This function finds the status of the input trigger.
 *    return: error
 *    trigger_object(in): trigger object
 *    status(in): pointer to the return status of the trigger
 *
 * Note:
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_status (DB_OBJECT * trigger_object, DB_TRIGGER_STATUS * status)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *status = TR_STATUS_INACTIVE;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      *status = trigger->status;
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_priority() - This function finds the priority of the input trigger.
 *    return: error code
 *    trigger_object(in): trigger object
 *    priority(out): pointer to the return trigger priority
 *
 * Note:
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_priority (DB_OBJECT * trigger_object, double *priority)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *priority = TR_LOWEST_PRIORITY;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      *priority = trigger->priority;
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_event() - This function finds the event type of the input trigger.
 *    return: error code
 *    trigger_object(in): trigger object
 *    event(in): pointer to the return event type of the trigger
 *
 * Note:
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_event (DB_OBJECT * trigger_object, DB_TRIGGER_EVENT * event)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *event = TR_EVENT_NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      *event = trigger->event;
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_class() - This function finds the target class of the input trigger
 *    return: error code
 *    trigger_object(in): trigger object
 *    class(in): pointer to the return class of the input trigger
 *
 * Note:
 *    A trigger may not have a target class. In this case, the argument class returns NULL.
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_class (DB_OBJECT * trigger_object, DB_OBJECT ** class_mop_p)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *class_mop_p = NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      *class_mop_p = trigger->class_mop;
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_attribute() - This function finds the target attribute of the input trigger.
 *    return: error code
 *    trigger_object(in): trigger object
 *    attribute(in): pointer to the return target attribute of the trigger
 *
 * Note:
 *    A trigger may not have a target attribute. In this case, the argument attribute returns NULL.
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_attribute (DB_OBJECT * trigger_object, char **attribute)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *attribute = NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      *attribute = ws_copy_string (trigger->attribute);
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_condition() - This function finds the condition of the input trigger.
 *    return: error code
 *    trigger_object(in): trigger object
 *    condition(out): pointer to the return trigger condition
 *
 * Note:
 *    A trigger may not have a condition. In this case, the argument condition returns NULL.
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_condition (DB_OBJECT * trigger_object, char **condition)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *condition = NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else if (trigger->condition != NULL && trigger->condition->type == TR_ACT_EXPRESSION)
    {
      *condition = ws_copy_string (trigger->condition->source);
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_condition_time() - This function finds the execution time of the trigger condition
 *    return: error code
 *    trigger_object(in): trigger object
 *    tr_time(in): pointer to the return execution time of the trigger condition
 *
 * Note:
 *    Even if the given trigger does not have a condition, the argument time still returns a default execution time.
 *    If access to the internal object that contains the trigger definition can not be obtained, the trigger cannot be
 *    identified or seen by the user, or the user does not have the SELECT privilege for the class in the trigger's
 *    event target, an error code will be returned.
 */
int
tr_trigger_condition_time (DB_OBJECT * trigger_object, DB_TRIGGER_TIME * tr_time)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *tr_time = TR_TIME_NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else if (trigger->condition != NULL)
    {
      *tr_time = trigger->condition->time;
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_action() - This function finds the action of the input trigger.
 *    return: error code
 *    trigger_object(in): trigger object
 *    action(out): pointer to the return trigger action
 *
 * Note:
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_action (DB_OBJECT * trigger_object, char **action)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;
  char buf[TR_MAX_PRINT_STRING + 32];

  *action = NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else if (trigger->action != NULL)
    {
      switch (trigger->action->type)
	{
	case TR_ACT_NULL:
	  /* no condition */
	  break;

	case TR_ACT_EXPRESSION:
	  /* a PL/CSQL block action shows the block, not the call to its internal procedure */
	  *action = ws_copy_string (trigger->block_source != NULL ? trigger->block_source : trigger->action->source);
	  break;

	case TR_ACT_REJECT:
	  *action = ws_copy_string ("REJECT");
	  break;

	case TR_ACT_INVALIDATE:
	  *action = ws_copy_string ("INVALIDATE TRANSACTION");
	  break;

	case TR_ACT_PRINT:
	  /* sigh, need a nice adjustable string array package */
	  snprintf (buf, sizeof (buf) - 1, "PRINT '%s'", trigger->action->source);
	  *action = ws_copy_string (buf);
	  break;

	default:
	  /* error ? */
	  break;
	}
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_action_time() - This function finds the execution time of the trigger action.
 *    return: error code
 *    trigger_object(in): trigger object
 *    tr_time(in): pointer to the return execution time of the trigger action
 *
 * Note:
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_action_time (DB_OBJECT * trigger_object, DB_TRIGGER_TIME * tr_time)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *tr_time = TR_TIME_NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else if (trigger->action != NULL)
    {
      *tr_time = trigger->action->time;
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_action_type() - This returns the action type.
 *    return: error code
 *    trigger_object(in): trigger object
 *    type(out): trigger action type
 *
 * Note:
 *    An application would generally call this first to see if the type is TR_ACT_EXPRESSION and then use
 *    tr_trigger_action to get the expression string.
 */
int
tr_trigger_action_type (DB_OBJECT * trigger_object, DB_TRIGGER_ACTION * type)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *type = TR_ACT_NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else if (trigger->action != NULL)
    {
      *type = trigger->action->type;
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_trigger_comment() - This function finds the comment of the input trigger.
 *    return: const char
 *    trigger_object(in): trigger object
 *    comment(out):
 *
 * Note:
 *    If access to the internal object that contains the trigger definition can not be obtained,
 *    the trigger cannot be identified or seen by the user, or the user does not have the SELECT privilege
 *    for the class in the trigger's event target, an error code will be returned.
 */
int
tr_trigger_comment (DB_OBJECT * trigger_object, char **comment)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  int save;

  *comment = NULL;
  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      *comment = ws_copy_string (trigger->comment);
    }

  AU_RESTORE (save);
  return error;
}

/*
 * tr_is_trigger() - This function can be used to test if an object is a trigger object.
 *    return: error code
 *    trigger_object(in): trigger object
 *    status(in): return status (non-zero if its a trigger object)
 */
int
tr_is_trigger (DB_OBJECT * trigger_object, int *status)
{
  int error = NO_ERROR;
  DB_OBJECT *tclass, *oclass;

  *status = false;

  tclass = sm_find_class (TR_CLASS_NAME);	/* need to cache this ! */
  oclass = sm_get_class (trigger_object);

  if (tclass == oclass)
    {
      *status = true;
    }

  /* need to properly detect errors on the object accesses */
  return error;
}


/* TRIGGER MIGRATION SUPPORT */

/*
 * tr_time_as_string() - Returns the ASCII text for the given time constant.
 *    return: const char
 *    time(in): trigger time constant
 */
const char *
tr_time_as_string (DB_TRIGGER_TIME time)
{
  const char *string;
  switch (time)
    {
    case TR_TIME_BEFORE:
      string = "BEFORE";
      break;
    case TR_TIME_AFTER:
      string = "AFTER";
      break;
    case TR_TIME_DEFERRED:
      string = "DEFERRED";
      break;
    default:
      string = "???";
      break;
    }

  return string;
}

/*
 * tr_event_as_string() - Returns the ASCII representation of an event constant
 *    return: const char
 *    event(in): event constant
 */
const char *
tr_event_as_string (DB_TRIGGER_EVENT event)
{
  const char *string;

  switch (event)
    {
    case TR_EVENT_UPDATE:
      string = "UPDATE";
      break;
    case TR_EVENT_STATEMENT_UPDATE:
      string = "STATEMENT UPDATE";
      break;
    case TR_EVENT_DELETE:
      string = "DELETE";
      break;
    case TR_EVENT_STATEMENT_DELETE:
      string = "STATEMENT DELETE";
      break;
    case TR_EVENT_INSERT:
      string = "INSERT";
      break;
    case TR_EVENT_STATEMENT_INSERT:
      string = "STATEMENT INSERT";
      break;
    case TR_EVENT_ALTER:
      string = "ALTER";
      break;
    case TR_EVENT_DROP:
      string = "DROP";
      break;
    case TR_EVENT_COMMIT:
      string = "COMMIT";
      break;
    case TR_EVENT_ROLLBACK:
      string = "ROLLBACK";
      break;
    case TR_EVENT_ABORT:
      string = "ABORT";
      break;
    case TR_EVENT_TIMEOUT:
      string = "TIMEOUT";
      break;
    case TR_EVENT_NULL:
    case TR_EVENT_ALL:
    default:
      string = "???";
      break;
    }
  return string;
}

/*
 * tr_status_as_string() - Returns the ASCII representation of a trigger status constant.
 *    return: const char *
 *    status(in): status code
 */
const char *
tr_status_as_string (DB_TRIGGER_STATUS status)
{
  const char *string;

  switch (status)
    {
    case TR_STATUS_INVALID:
      string = "INVALID";
      break;
    case TR_STATUS_ACTIVE:
      string = "ACTIVE";
      break;
    case TR_STATUS_INACTIVE:
      string = "INACTIVE";
      break;
    default:
      string = "???";
      break;
    }

  return string;
}

/* TRIGGER ALTER OPERATIONS */

/*
 * tr_rename_trigger() - Renames a trigger. The new name cannot already be in use.
 *    return: error code
 *    trigger_object(in): trigger object
 *    name(in): new trigger name
 *    call_from_api(in): call from api
 */
int
tr_rename_trigger (DB_OBJECT * trigger_object, const char *name, bool call_from_api, bool deferred_flush)
{
  TR_TRIGGER *trigger = NULL;
  DB_OBJECT *existing_trigger = NULL;
  DB_VALUE value;
  char *new_name = NULL;
  char *old_name = NULL;
  bool has_savepoint = false;
  int save = 0;
  int error = NO_ERROR;

  if (trigger_object == NULL || name == NULL || name[0] == '\0')
    {
      ERROR_SET_WARNING (error, ER_OBJ_INVALID_ARGUMENTS);
      return error;
    }

  trigger = tr_map_trigger (trigger_object, true);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  AU_SAVE_AND_DISABLE (save);

  if (!check_authorization (trigger, true))
    {
      ERROR_SET_ERROR_1ARG (error, ER_TR_TRIGGER_ALTER_FAILURE, trigger->name);
      goto end;
    }

  old_name = trigger->name;
  new_name = tr_process_name (name);
  if (new_name == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto end;
    }

  /* don't change owner if same. */
  if (intl_identifier_casecmp (trigger->name, new_name) == 0)
    {
      goto end;
    }

  error = tran_system_savepoint (UNIQUE_SAVEPOINT_RENAME_TRIGGER);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }

  has_savepoint = true;

  error = find_trigger_by_name (new_name, &existing_trigger);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }

  if (existing_trigger != NULL)
    {
      error = ER_TR_TRIGGER_EXISTS;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, new_name);
      goto end;
    }

  db_make_string (&value, new_name);
  error = db_put_internal (trigger_object, TR_ATT_UNIQUE_NAME, &value);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }
  pr_clear_value (&value);

  db_make_string (&value, sm_remove_qualifier_name (new_name));
  error = db_put_internal (trigger_object, TR_ATT_NAME, &value);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }
  pr_clear_value (&value);

  error = db_put_obj_timestamps (trigger_object, false);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }

  if (!deferred_flush)
    {
      error = locator_flush_instance (trigger_object);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto end;
	}
    }

  if (old_name)
    {
      free_and_init (old_name);
    }

  trigger->name = new_name;

end:
  if (new_name != NULL && trigger->name != new_name)
    {
      free_and_init (new_name);
    }

  AU_RESTORE (save);

  if (has_savepoint && error != NO_ERROR && error != ER_LK_UNILATERALLY_ABORTED)
    {
      tran_abort_upto_system_savepoint (UNIQUE_SAVEPOINT_RENAME_TRIGGER);
    }

  return error;
}

/*
 * tr_reset_renamed_trigger_cache() - Brings the cache of a trigger back after its rename is rolled back.
 *    return: none
 *    trigger_object(in): trigger object
 *    name(in): name before the rename
 *
 * Note:
 *    Rolling back restores the trigger object with its old cache coherency number,
 *    so the trigger is not read again and the cache keeps the name set by tr_rename_trigger.
 *    The number is reset to have the trigger read again when it is validated next.
 *    A running action keeps its activity, because reading the trigger again would free it.
 *    For a running action, only the cached name is put back.
 */
void
tr_reset_renamed_trigger_cache (DB_OBJECT * trigger_object, const char *name)
{
  TR_TRIGGER *trigger = NULL;
  char *restored_name = NULL;

  trigger = (TR_TRIGGER *) mht_get (tr_object_map, (void *) trigger_object);
  if (trigger == NULL)
    {
      return;
    }

  if (!trigger_activity_in_use (trigger))
    {
      trigger->chn = NULL_CHN;
      return;
    }

  if (trigger->name == NULL || strcmp (trigger->name, name) == 0)
    {
      return;
    }

  restored_name = strdup (name);
  if (restored_name == NULL)
    {
      return;
    }

  free_and_init (trigger->name);
  trigger->name = restored_name;
}

/*
 * tr_change_block_procedure_owner() - Moves the internal procedure of a PL/CSQL block action to a new owner.
 *    return: error code
 *    trigger_object(in): trigger object whose owner is changing
 *    owner(in): new owner
 *
 * Note:
 *    The procedure name carries the owner, and the action calls it by that name,
 *    so the procedure, its name in the trigger and the call are changed together.
 *    Nothing is done for a trigger without a PL/CSQL block action.
 *    The trigger is read from its object, not from the cache.
 *    The cache may hold the activities of a running action, which may itself be changing the owner.
 */
int
tr_change_block_procedure_owner (DB_OBJECT * trigger_object, DB_OBJECT * owner)
{
  TR_TRIGGER *trigger;
  PARSER_CONTEXT *parser = NULL;
  MOP sp_mop;
  DB_VALUE old_sp_value;
  DB_VALUE old_action_value;
  DB_VALUE value;
  const char *old_sp_name;
  const char *old_action;
  char *old_call = NULL;
  char *arguments = NULL;
  size_t prefix_len;
  size_t old_action_len;
  char *owner_name = NULL;
  char downcase_owner_name[DB_MAX_USER_LENGTH] = { '\0' };
  char new_sp_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };
  char *new_block_sp_name;
  char *new_source = NULL;
  int save;
  int error = NO_ERROR;

  db_make_null (&old_sp_value);
  db_make_null (&old_action_value);

  AU_SAVE_AND_DISABLE (save);

  error = db_get (trigger_object, TR_ATT_ACTION_BLOCK_SP, &old_sp_value);
  if (error != NO_ERROR)
    {
      goto end;
    }

  if (DB_IS_NULL (&old_sp_value))
    {
      goto end;
    }
  old_sp_name = db_get_string (&old_sp_value);

  sp_mop = jsp_find_stored_procedure (old_sp_name, DB_AUTH_NONE);
  if (sp_mop == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto end;
    }

  owner_name = au_get_user_name (owner);
  if (owner_name == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto end;
    }
  sm_downcase_name (owner_name, downcase_owner_name, DB_MAX_USER_LENGTH);
  snprintf (new_sp_name, DB_MAX_IDENTIFIER_LENGTH, "%s.%s", downcase_owner_name,
	    sm_remove_qualifier_name (old_sp_name));

  /*
   * The arguments of the call stay as they are, as the procedure keeps its parameters.
   * They are the text between the parentheses of the stored call.
   */
  error = db_get (trigger_object, TR_ATT_ACTION, &old_action_value);
  if (error != NO_ERROR)
    {
      goto end;
    }
  error = tr_make_block_procedure_call (old_sp_name, NULL, &old_call);
  if (error != NO_ERROR)
    {
      goto end;
    }
  old_action = DB_IS_NULL (&old_action_value) ? "" : db_get_string (&old_action_value);
  old_action_len = strlen (old_action);
  prefix_len = strlen (old_call) - 1;
  if (old_action_len <= prefix_len || strncmp (old_action, old_call, prefix_len) != 0
      || old_action[old_action_len - 1] != ')')
    {
      /* the stored action is not the call of the procedure */
      ERROR_SET_ERROR_1ARG (error, ER_TR_INTERNAL_ERROR, old_sp_name);
      goto end;
    }
  arguments = strndup (old_action + prefix_len, old_action_len - prefix_len - 1);
  if (arguments == NULL)
    {
      ERROR_SET_ERROR_1ARG (error, ER_OUT_OF_VIRTUAL_MEMORY, old_action_len - prefix_len);
      goto end;
    }

  error = tr_make_block_procedure_call (new_sp_name, arguments, &new_source);
  if (error != NO_ERROR)
    {
      goto end;
    }

  /* au_change_sp_owner compiles the procedure again for the new owner and reports errors to a parser */
  parser = parser_create_parser ();
  if (parser == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto end;
    }

  error = au_change_sp_owner (parser, sp_mop, owner);
  if (error != NO_ERROR)
    {
      goto end;
    }

  db_make_string (&value, new_sp_name);
  error = db_put_internal (trigger_object, TR_ATT_ACTION_BLOCK_SP, &value);
  if (error != NO_ERROR)
    {
      goto end;
    }

  db_make_string (&value, new_source);
  error = db_put_internal (trigger_object, TR_ATT_ACTION, &value);
  if (error != NO_ERROR)
    {
      goto end;
    }

  /*
   * While an action of this trigger is running, its compiled statement must not be freed.
   * The cache is then left as it is, and the next firing reads the trigger again (eval_action).
   */
  trigger = tr_map_trigger (trigger_object, false);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto end;
    }
  if (trigger->block_sp_name == NULL || trigger->action == NULL || trigger_activity_in_use (trigger))
    {
      goto end;
    }

  new_block_sp_name = strdup (new_sp_name);
  if (new_block_sp_name == NULL)
    {
      ERROR_SET_ERROR_1ARG (error, ER_OUT_OF_VIRTUAL_MEMORY, strlen (new_sp_name) + 1);
      goto end;
    }

  /* the cached action is compiled again from the new call when it is used next, and run as the new owner */
  trigger->owner = owner;
  free_and_init (trigger->block_sp_name);
  trigger->block_sp_name = new_block_sp_name;
  free_and_init (trigger->action->source);
  trigger->action->source = new_source;
  new_source = NULL;
  free_compiled_statement (trigger->action);

  /*
   * The cache now holds a change that the transaction may still roll back.
   * Rolling back restores the trigger object with its old cache coherency number,
   * so the number here is reset to have the trigger read again when it is validated next.
   */
  trigger->chn = NULL_CHN;

end:
  if (parser != NULL)
    {
      parser_free_parser (parser);
    }

  if (owner_name != NULL)
    {
      db_ws_free_and_init (owner_name);
    }

  if (new_source != NULL)
    {
      free_and_init (new_source);
    }

  if (arguments != NULL)
    {
      free_and_init (arguments);
    }

  if (old_call != NULL)
    {
      free_and_init (old_call);
    }

  pr_clear_value (&old_sp_value);
  pr_clear_value (&old_action_value);

  AU_RESTORE (save);

  return error;
}

/*
 * tr_set_status() - This changes a trigger status.
 *    return: error code
 *    trigger_object(in): trigger object
 *    status(in): new statue
 *    call_from_api(in): call from api
 *
 * Note:
 *    The possible values are TR_STATUS_ACTIVE and TR_STATUS_INACTIVE.
 *    We reset the associated cache validation flag when the status changes.
 */
int
tr_set_status (DB_OBJECT * trigger_object, DB_TRIGGER_STATUS status, bool call_from_api)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  DB_TRIGGER_STATUS oldstatus;
  DB_VALUE value;
  int save;

  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else if (!check_authorization (trigger, true))
    {
      error = ER_TR_TRIGGER_ALTER_FAILURE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
    }
  else
    {
      oldstatus = trigger->status;
      trigger->status = status;
      db_make_int (&value, status);
      if (db_put_internal (trigger_object, TR_ATT_STATUS, &value))
	{
	  ASSERT_ERROR_AND_SET (error);

	  /*
	   * hmm, couldn't set the new status, put the old one back,
	   * we might need to abort the transaction here ?
	   */
	  trigger->status = oldstatus;
	}
      else
	{
	  /*
	   * The schema manager maintains a flag indicating whether active triggers are defined for the class.
	   * When the status of a trigger changes, we need to tell the schema manager to recalculate this flag.
	   */
	  if (trigger->class_mop != NULL)
	    {
	      error = sm_invalidate_trigger_cache (trigger->class_mop);
	    }

	  /*
	   * If this is a user trigger, the status will be checked by run_user_triggers
	   * so the user cache list doesn't have to be recalculated.
	   */
	}
    }

  AU_RESTORE (save);

  return error;
}

/*
 * tr_set_priority() - This changes a trigger priority.
 *    The associated trigger caches are rebuilt to reflect the change in priority.
 *    return: error code
 *    trigger_object(in): trigger object
 *    priority(in): new priority
 *    call_from_api(in): call from api
 */
int
tr_set_priority (DB_OBJECT * trigger_object, double priority, bool call_from_api)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  double oldpri;
  DB_VALUE value;
  int save;

  AU_SAVE_AND_DISABLE (save);

  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else if (!check_authorization (trigger, true))
    {
      error = ER_TR_TRIGGER_ALTER_FAILURE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
    }
  else
    {
      oldpri = trigger->priority;
      trigger->priority = priority;
      db_make_double (&value, priority);
      if (db_put_internal (trigger_object, TR_ATT_PRIORITY, &value))
	{
	  ASSERT_ERROR_AND_SET (error);

	  /*
	   * hmm, couldn't set the new status, put the old one back,
	   * we might need to abort the transaction here ?
	   */
	  trigger->priority = oldpri;
	}
      else
	{
	  if (trigger->class_mop != NULL)
	    {
	      /*
	       * its a class trigger, find all the caches that point to this trigger and cause them to be re-ordered
	       */
	      reorder_schema_caches (trigger);
	    }
	  else
	    {
	      /* this was a user trigger, rebuild the cache */
	      tr_update_user_cache ();
	    }
	}
    }

  AU_RESTORE (save);

  return error;
}

/*
 * tr_set_comment() - This changes a trigger comment.
 *    return: error code
 *    trigger_object(in): trigger object
 *    comment(in): new comment
 *    call_from_api(in): call from api
 *
 * Note:
 *    The possible values are TR_STATUS_ACTIVE and TR_STATUS_INACTIVE.
 *    We reset the associated cache validation flag when the status changes.
 */
int
tr_set_comment (DB_OBJECT * trigger_object, const char *comment, bool call_from_api)
{
  int error = NO_ERROR;
  TR_TRIGGER *trigger;
  DB_VALUE value;
  int save;
  char *oldcomment = NULL;

  AU_SAVE_AND_DISABLE (save);

  /* fetch and check the trigger */
  trigger = tr_map_trigger (trigger_object, 1);
  if (trigger == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else if (!check_authorization (trigger, true))
    {
      error = ER_TR_TRIGGER_ALTER_FAILURE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
    }

  if (error == NO_ERROR)
    {
      oldcomment = (char *) trigger->comment;
      assert (comment != NULL);
      trigger->comment = strdup (comment);
      if (trigger->comment == NULL)
	{
	  trigger->comment = oldcomment;
	  error = ER_TR_TRIGGER_ALTER_FAILURE;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, trigger->name);
	}
      else
	{
	  db_make_string_copy (&value, comment);
	  if (db_put_internal (trigger_object, TR_ATT_COMMENT, &value))
	    {
	      error = (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	      trigger->comment = oldcomment;
	    }
	  else
	    {
	      if (oldcomment != NULL)
		{
		  free_and_init (oldcomment);
		}
	    }
	  pr_clear_value (&value);
	}
    }

  AU_RESTORE (save);

  return error;
}

/* TRIGGER PARAMETERS */

/*
 * tr_get_depth() - This returns the maximum call depth allowed for nested triggers.
 *    return: depth
 *
 * Note:
 *    A negative value indicates infinite depth.
 *    This can be used to prevent infinite loops in recursive trigger definitions.
 */
int
tr_get_depth (void)
{
  return tr_Maximum_depth;
}

/*
 * tr_set_depth()
 *    return: error code
 *    depth(in):
 */
int
tr_set_depth (int depth)
{
  if (depth > TR_MAX_RECURSION_LEVEL || depth < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TR_MAX_DEPTH_TOO_BIG, 1, TR_MAX_RECURSION_LEVEL);
      return ER_TR_MAX_DEPTH_TOO_BIG;
    }

  tr_Maximum_depth = depth;
  return NO_ERROR;
}

/*
 * tr_get_trace() - This is used to access the trigger trace flag.
 *    return: trace
 *
 * Note:
 *    Setting the trace flag to a non-zero value will enable the display
 *    of trace messages to the standard output device.
 */
int
tr_get_trace (void)
{
  return tr_Trace;
}

/*
 * tr_set_trace()
 *    return: error code
 *    trace(in):
 */
int
tr_set_trace (bool trace)
{
  tr_Trace = trace;
  return NO_ERROR;
}


/* TRIGGER MODULE CONTROL */

/*
 * tr_init()
 *    return: none
 */
void
tr_init (void)
{
  tr_Current_depth = 0;
  tr_Maximum_depth = TR_MAX_RECURSION_LEVEL;
  tr_Invalid_transaction = false;
  tr_Commit_triggers_prepared = false;
  tr_Commit_triggers_ran = false;
  tr_Deferred_activities = NULL;
  tr_Deferred_activities_tail = NULL;
  tr_User_triggers_valid = 0;
  tr_User_triggers_modified = 0;
  tr_User_triggers = NULL;
  tr_Trace = false;
  tr_Uncommitted_triggers = NULL;
  tr_Invalid_transaction_trigger[0] = '\0';
  tr_Schema_caches = NULL;

  /* create the object map */
  tr_object_map = mht_create ("Trigger object map", TR_EST_MAP_SIZE, mht_ptrhash, mht_compare_ptrs_are_equal);
}

/* Helper routine for tr_final */
/*
 * map_flush_helper() -
 *    return: int
 *    key(in):
 *    data(in):
 *    args(in):
 */
static int
map_flush_helper (const void *key, void *data, void *args)
{
  if (data != NULL)
    {
      free_trigger ((TR_TRIGGER *) data);
    }
  return NO_ERROR;
}


/*
 * tr_final() - Trigger shutdown function.
 *    return: none
 */
void
tr_final (void)
{
  flush_deferred_activities ();
  tr_free_trigger_list (tr_User_triggers);
  tr_free_trigger_list (tr_Uncommitted_triggers);
  tr_User_triggers = NULL;
  tr_Uncommitted_triggers = NULL;

  /* need to free all trigger structures in the table */
  if (tr_object_map != NULL)
    {
      mht_map (tr_object_map, map_flush_helper, NULL);
      mht_destroy (tr_object_map);
      tr_object_map = NULL;
    }

  /*
   * Don't need to explicitly free these now since
   * they are allocated in the workspace.  May need to change this.
   */
  tr_Schema_caches = NULL;
}

/*
 * tr_dump() - Dump status of the trigger manager.
 *    return: none
 *    fpp(in): ouput file
 *
 * Note:
 *    Mostly this is used to get a list of the currently deferred activities for debugging purposes.
 *    Since this list is likely to be generally useful, we should make this available in the API interface as well.
 *    Possibly a session command too.
 */
void
tr_dump (FILE * fpp)
{
  TR_DEFERRED_CONTEXT *c;
  TR_TRIGLIST *t;

  fprintf (fpp, "TRIGGER MANAGER STATISTICS\n");

  fprintf (fpp, "Trigger execution state : %s\n", TR_EXECUTION_ENABLED ? "ENABLED" : "DISABLED");
  if (tr_Deferred_activities == NULL)
    {
      fprintf (fpp, "No deferred triggers.\n");
    }
  else
    {
      fprintf (fpp, "Deferred trigger list:\n");
      for (c = tr_Deferred_activities; c != NULL; c = c->next)
	{
	  for (t = c->head; t != NULL; t = t->next)
	    {
	      fprintf (fpp, "  %s\n", t->trigger->name);
	    }
	}
    }
}

/*
 * tr_get_execution_state() - Returns the current trigger execution state.
 *    return: bool
 */
bool
tr_get_execution_state (void)
{
  return tr_Execution_enabled;
}

/*
 * tr_set_execution_state() - Returns the previous trigger firing enabled
 *                            state.
 *    return: bool
 *    new_state(in): bool
 *              true : enables trigger firing state
 *              false : disables trigger firing state
 */
bool
tr_set_execution_state (bool new_state)
{
  bool old_state = tr_Execution_enabled;

  tr_Execution_enabled = new_state;

  return old_state;
}

const char *
tr_get_class_name (void)
{
  return TR_CLASS_NAME;
}

#if defined(ENABLE_UNUSED_FUNCTION)

/*
 * tr_downcase_all_trigger_info() -/
 *    return: int
 */
int
tr_downcase_all_trigger_info (void)
{
  DB_OBJLIST *list, *mop;
  MOP class_mop, obj;
  DB_VALUE value;
  char *attribute;

  class_mop = sm_find_class (TR_CLASS_NAME);
  if (class_mop == NULL)
    {
      return ER_FAILED;
    }

  list = sm_fetch_all_objects (class_mop, DB_FETCH_QUERY_WRITE);
  if (list == NULL)
    {
      return ER_FAILED;
    }

  for (mop = list; mop != NULL; mop = mop->next)
    {
      obj = mop->op;
      if (obj_get (obj, "target_attribute", &value) != NO_ERROR)
	break;

      if (!DB_IS_NULL (&value))
	{
	  attribute = db_get_string (&value);
	  sm_downcase_name (attribute, attribute, SM_MAX_IDENTIFIER_LENGTH);
	  if (obj_set (obj, "target_attribute", &value) != NO_ERROR)
	    break;
	  ws_dirty (obj);
	}
    }
  ml_ext_free (list);
  return ((mop == NULL) ? NO_ERROR : ER_FAILED);
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * remove_appended_trigger_evaluate () - remove appended trigger evaluate
 *   trigger_stmt_str(in/out):
 *   with_evaluate(in):
 */
char *
remove_appended_trigger_evaluate (char *trigger_stmt_str, int with_evaluate)
{
  size_t remove_eval_suffix_len;
  /* while performing the query rewrite, the characters “EVALUATE” are changed to lowercase. */
  const char *remove_eval_prefix = "evaluate (";
  char *p = NULL;

  if (trigger_stmt_str == NULL)
    {
      assert (trigger_stmt_str != NULL);
      return NULL;
    }

  if (with_evaluate)
    {
      p = strstr (trigger_stmt_str, remove_eval_prefix);
      if (p == NULL)
	{
	  assert (p != NULL);
	  return NULL;
	}

      remove_eval_suffix_len = strlen (p) - strlen (remove_eval_prefix);
      if (remove_eval_suffix_len > (size_t) strlen (p))
	{
	  assert (0);
	  return NULL;
	}

      p = (char *) memmove (p, p + strlen (remove_eval_prefix), remove_eval_suffix_len + 1);

      if (p[remove_eval_suffix_len - 1] == ')')
	{
	  p[remove_eval_suffix_len - 1] = '\0';
	}
      else
	{
	  return NULL;
	}
    }

  return trigger_stmt_str;
}

static int
tr_set_trigger_timestamps (TR_TRIGGER * trigger)
{
  DB_VALUE current_datetime;

  if (db_get_statement_datetime (&current_datetime) != NO_ERROR)
    {
      return ER_FAILED;
    }

  trigger->created_time = *db_get_datetime (&current_datetime);
  trigger->updated_time = *db_get_datetime (&current_datetime);

  return NO_ERROR;
}
