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
 * trigger_info_sa.c -
 */

#ident "$Id$"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#if defined(WINDOWS)
#include <winsock2.h>
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include "dbi.h"
#include "cm_execute_sa.h"
#include "error_manager.h"

#define MSGFMT	"%s:%s\n"


static void write_err_msg (char *errfile, char *msg);
static void get_trigger_information (FILE * fp, DB_OBJECT * trigger_obj);
static void replace_line_breaks (char *value);
static STDERR_REDIRECT_RESULT redirect_stderr_to_null_device (void);

int
main (int argc, char *argv[])
{
  char *dbname, *uid, *passwd, *outfile, *errfile;
  FILE *fp;
  DB_OBJLIST *trigger_list, *temp;
  DB_OBJECT *trigger_obj;
  int errcode;
  char err_msg[1024];

  if (argc < 6)
    {
      return 1;
    }

  putenv ((char *) "CUBRID_ERROR_LOG=NULL");
  /*
   * Keep going even if the redirection fails, as close (2) did.
   * Error messages are discarded in either case, and the trigger list is still worth returning.
   */
  (void) redirect_stderr_to_null_device ();

  dbname = argv[1];
  uid = argv[2];
  passwd = argv[3];
  outfile = argv[4];
  errfile = argv[5];

  /*
   * db_restart () refuses an empty name before it initializes the error module.
   * Without a file name, er_init () would write the error to the log file of the server, cub_server.err.
   */
  if (dbname[0] == '\0')
    {
      (void) er_init (NULL_DEVICE, ER_NEVER_EXIT);
    }

  db_login (uid, passwd);
  if (db_restart (argv[0], 0, dbname) < 0)
    {
      write_err_msg (errfile, (char *) db_error_string (1));
      return 1;
    }

  fp = fopen (outfile, "w+");
  if (fp == NULL)
    {
      snprintf (err_msg, sizeof (err_msg), "Cannot open the result file. (%s)", strerror (errno));
      write_err_msg (errfile, err_msg);
      db_shutdown ();
      return 1;
    }

  errcode = db_find_all_triggers (&trigger_list);
  if (errcode)
    {
      write_err_msg (errfile, (char *) db_error_string (1));
      db_shutdown ();
      if (fp != nullptr)
	{
	  fclose (fp);
	}
      return 1;
    }

  fprintf (fp, MSGFMT, "open", "triggerlist");

  temp = trigger_list;
  while (temp)
    {
      trigger_obj = temp->op;
      fprintf (fp, MSGFMT, "open", "triggerinfo");
      get_trigger_information (fp, trigger_obj);
      fprintf (fp, MSGFMT, "close", "triggerinfo");
      temp = temp->next;
    }

  fprintf (fp, MSGFMT, "close", "triggerlist");
  fclose (fp);

  db_objlist_free (trigger_list);
  db_shutdown ();

  return 0;
}

static void
write_err_msg (char *errfile, char *msg)
{
  FILE *fp;
  fp = fopen (errfile, "w");
  if (fp != NULL)
    {
      fprintf (fp, "%s", msg);
      fclose (fp);
    }
  return;
}

static void
get_trigger_information (FILE * fp, DB_OBJECT * triggerobj)
{
  char *trigger_name, *action, *attr, *condition, *comment;
  DB_OBJECT *target_class;
  DB_TRIGGER_EVENT event;
  DB_TRIGGER_TIME eventtime, actiontime;
  DB_TRIGGER_ACTION action_type;
  DB_TRIGGER_STATUS status;
  double priority;

  trigger_name = action = comment = NULL;

  /* trigger name */
  db_trigger_name (triggerobj, &trigger_name);
  fprintf (fp, MSGFMT, "name", trigger_name);
  if (trigger_name != NULL)
    db_string_free ((char *) trigger_name);

  /* eventtime */
  db_trigger_condition_time (triggerobj, &eventtime);
  switch (eventtime)
    {
    case TR_TIME_BEFORE:
      fprintf (fp, MSGFMT, "conditiontime", "BEFORE");
      break;
    case TR_TIME_AFTER:
      fprintf (fp, MSGFMT, "conditiontime", "AFTER");
      break;
    case TR_TIME_DEFERRED:
      fprintf (fp, MSGFMT, "conditiontime", "DEFERRED");
      break;
    case TR_TIME_NULL:
      break;
    }

  /* eventtype */
  db_trigger_event (triggerobj, &event);
  switch (event)
    {
    case TR_EVENT_UPDATE:
      fprintf (fp, MSGFMT, "eventtype", "UPDATE");
      break;
    case TR_EVENT_STATEMENT_UPDATE:
      fprintf (fp, MSGFMT, "eventtype", "STATEMENT UPDATE");
      break;
    case TR_EVENT_DELETE:
      fprintf (fp, MSGFMT, "eventtype", "DELETE");
      break;
    case TR_EVENT_STATEMENT_DELETE:
      fprintf (fp, MSGFMT, "eventtype", "STATEMENT DELETE");
      break;
    case TR_EVENT_INSERT:
      fprintf (fp, MSGFMT, "eventtype", "INSERT");
      break;
    case TR_EVENT_STATEMENT_INSERT:
      fprintf (fp, MSGFMT, "eventtype", "STATEMENT INSERT");
      break;

    case TR_EVENT_COMMIT:
      fprintf (fp, MSGFMT, "eventtype", "COMMIT");
      break;
    case TR_EVENT_ROLLBACK:
      fprintf (fp, MSGFMT, "eventtype", "ROLLBACK");
      break;
    default:
      break;
    }

  /* trigger action */
  db_trigger_action_type (triggerobj, &action_type);
  switch (action_type)
    {
    case TR_ACT_EXPRESSION:	/* act like TR_ACT_PRINT */
    case TR_ACT_PRINT:
      db_trigger_action (triggerobj, &action);
      replace_line_breaks (action);
      fprintf (fp, MSGFMT, "action", action);
      if (action != NULL)
	{
	  db_string_free ((char *) action);
	}
      break;

    case TR_ACT_REJECT:
      fprintf (fp, MSGFMT, "action", "REJECT");
      break;
    case TR_ACT_INVALIDATE:
      fprintf (fp, MSGFMT, "action", "INVALIDATE TRANSACTION");
      break;
    case TR_ACT_NULL:
      break;
    }

  /* target class & att */
  db_trigger_class (triggerobj, &target_class);
  if (target_class != NULL)
    {
      fprintf (fp, MSGFMT, "target_class", db_get_class_name (target_class));
    }

  db_trigger_attribute (triggerobj, &attr);
  if (attr != NULL)
    {
      fprintf (fp, MSGFMT, "target_att", attr);
      db_string_free ((char *) attr);
    }

  /* condition */
  db_trigger_condition (triggerobj, &condition);
  if (condition != NULL)
    {
      replace_line_breaks (condition);
      fprintf (fp, MSGFMT, "condition", condition);
      db_string_free ((char *) condition);
    }

  /* actiontime */
  db_trigger_action_time (triggerobj, &actiontime);
  switch (actiontime)
    {
    case TR_TIME_BEFORE:
      fprintf (fp, MSGFMT, "actiontime", "BEFORE");
      break;
    case TR_TIME_AFTER:
      fprintf (fp, MSGFMT, "actiontime", "AFTER");
      break;
    case TR_TIME_DEFERRED:
      fprintf (fp, MSGFMT, "actiontime", "DEFERRED");
      break;
    case TR_TIME_NULL:
      break;
    }

  /* status */
  db_trigger_status (triggerobj, &status);
  switch (status)
    {
    case TR_STATUS_ACTIVE:
      fprintf (fp, MSGFMT, "status", "ACTIVE");
      break;
    case TR_STATUS_INACTIVE:
      fprintf (fp, MSGFMT, "status", "INACTIVE");
      break;
    case TR_STATUS_INVALID:
      fprintf (fp, MSGFMT, "status", "INVALID");
    }

  /* priority */
  db_trigger_priority (triggerobj, &priority);
  fprintf (fp, "%s:%4.5f\n", "priority", priority);

  /* comment */
  db_trigger_comment (triggerobj, &comment);
  if (comment != NULL)
    {
      replace_line_breaks (comment);
      fprintf (fp, MSGFMT, "comment", comment);
      db_string_free ((char *) comment);
    }
}

/*
 * replace_line_breaks () - turn line breaks in a value into spaces
 *   value(in/out): the value to write, or NULL
 *
 * nv_readfrom () reads one name:value pair per line.
 * A condition, a PL/CSQL block action or a comment can have many lines.
 */
static void
replace_line_breaks (char *value)
{
  char *c;

  if (value == NULL)
    {
      return;
    }

  for (c = value; *c != '\0'; c++)
    {
      if (*c == '\n' || *c == '\r')
	{
	  *c = ' ';
	}
    }
}

/*
 * redirect_stderr_to_null_device () - discard error messages written to the standard error
 *   return: STDERR_REDIRECT_SUCCESS if the standard error is opened on the null device,
 *           STDERR_REDIRECT_FAILURE otherwise
 *
 * Note: Do not close the standard error with close (2) instead. The descriptor number 2
 *       would be taken by the next socket or file opened (e.g. the socket to cub_pl or
 *       the result file), and the error messages still written to the descriptor 2 would
 *       go there: SIGPIPE when cub_pl has gone, or messages mixed into the result file.
 *       Opening the null device on the descriptor keeps the number occupied.
 */
static STDERR_REDIRECT_RESULT
redirect_stderr_to_null_device (void)
{
  if (freopen (NULL_DEVICE, "w", stderr) == NULL)
    {
      return STDERR_REDIRECT_FAILURE;
    }

  return STDERR_REDIRECT_SUCCESS;
}
