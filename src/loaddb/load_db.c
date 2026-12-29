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
 * load_db.c - Main for database loader
 */

#include "config.h"

#include "chartype.h"
#include "db.h"
#include "db_session.h"
#include "intl_support.h"
#include "load_object.h"
#if defined (SA_MODE)
#include "load_sa_loader.hpp"
#endif // SA_MODE
#include "network_interface_cl.h"
#include "parser.h"
#include "porting.h"
#include "schema_manager.h"
#include "schema_system_catalog_constants.h"
#include "utility.h"
#include "authenticate.h"
#include "ddl_log.h"
#if defined (SA_MODE)
#include "cas_protocol.h"
#include "csql.h"
#include "csql_wire.h"
#endif
#if defined (SERVER_MODE)
#include "cas_protocol.h"
#include "csql.h"
#include "log_impl.h"
#include "object_template.h"
#include "thread_manager.hpp"
#endif

#include <fstream>
#include <thread>

#if defined (SERVER_MODE)
/* the utility's console is its thin command tool's; what it keeps between its steps is the thread's */
#define UTIL_SERVER_TOOL_CONSOLE
#include "utility.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"
#define LOAD_TLS thread_local
#else
#define LOAD_TLS
#endif


#define fclose_and_init(fp) \
        do { \
          if ((fp)) { \
          fclose ((fp)); \
          (fp) = NULL; \
          } \
	} while (0)

const int LOAD_INDEX_MIN_SORT_BUFFER_PAGES = 8192;
const char *LOAD_INDEX_MIN_SORT_BUFFER_PAGES_STRING = "8192";
const char *LOADDB_LOG_FILENAME_SUFFIX = "loaddb.log";

using namespace cubload;

static LOAD_TLS FILE *loaddb_log_file;

LOAD_TLS int interrupt_query = false;
LOAD_TLS bool load_interrupted = false;

/* what a thin command tool's request says with its first integer */
#define LOAD_REQ_SYNTAX_CHECK		0x0001
#define LOAD_REQ_LOAD_ONLY		0x0002
#define LOAD_REQ_VERBOSE		0x0004
#define LOAD_REQ_NO_STATISTICS		0x0008
#define LOAD_REQ_NO_OID			0x0010
#define LOAD_REQ_IGNORE_LOGGING		0x0020
#define LOAD_REQ_COMPARE_STORAGE_ORDER	0x0040
#define LOAD_REQ_NO_USER_SPECIFIED_NAME	0x0080
#define LOAD_REQ_CS_MODE		0x0200
#define LOAD_REQ_VERBOSE_COMMIT		0x0400
#define LOAD_REQ_REPARTITIONING		0x0800
#define LOAD_REQ_NAMES			8	/* the names of the request's second string, a line each */

typedef struct t_schema_file_list_info T_SCHEMA_FILE_LIST_INFO;
struct t_schema_file_list_info
{
  char schema_file_name[PATH_MAX];
  FILE *schema_fp;
};

#if !defined (SERVER_MODE)
static int ldr_validate_object_file (const char *argv0, load_args * args);
static void get_loaddb_args (UTIL_ARG_MAP * arg_map, load_args * args);
#endif
static int ldr_get_start_line_no (std::string & file_name);
static void ldr_compat_call_target (DB_SESSION * session);
static FILE *ldr_check_file (std::string & file_name, int &error_code);
#if !defined (SERVER_MODE)
static int loaddb_internal (UTIL_FUNCTION_ARG * arg, int dba_mode);
#endif
#if defined (SA_MODE)
static int loaddb_thin (UTIL_FUNCTION_ARG * arg, load_args & args);
#endif
static int loaddb_load (load_args & args, bool & failed);
#if !defined (SERVER_MODE)
static void ldr_exec_query_interrupt_handler (void);
#endif
static bool ldr_skip_failed_trigger (int *skipped_trigger_cnt, int stmt_type, int error, bool had_changes);
static bool ldr_report_skipped_triggers (int skipped_trigger_cnt);
static int ldr_exec_query_from_file (const char *file_name, FILE * input_stream, int *start_line, load_args * args,
				     int *skipped_trigger_cnt);
static int ldr_compare_attribute_with_meta (char *table_name, char *meta, DB_ATTRIBUTE * attribute,
					    bool has_external_blob_clob);
static bool ldr_has_external_blob_clob (FILE * input_stream);
static int ldr_compare_storage_order (FILE * schema_file);
/* *INDENT-OFF* */
static void print_stats (std::vector<cubload::stats> &stats, cubload::load_args &args, int *status);
/* *INDENT-ON* */

static void ldr_server_load (load_args * args, int *exit_status, bool * interrupted);
#if !defined (SERVER_MODE)
static void register_signal_handlers ();
#endif
/* *INDENT-OFF* */
static int load_has_authorization (const std::string & class_name, DB_AUTH au_type);
/* *INDENT-ON* */
static int load_object_file (load_args * args, int *exit_status);
static void print_er_msg ();

static T_SCHEMA_FILE_LIST_INFO **ldr_check_file_list (std::string & file_name, int &num_files, int &error_code);
static void ldr_free_and_fclose (T_SCHEMA_FILE_LIST_INFO ** file_list, int num);
static int ldr_load_schema_file (FILE * schema_fp, int schema_file_start_line, load_args args, bool * trigger_skipped);
static void ldr_print_error_msg (int line, int base_line, const char *file_name);
static int ldr_resolve_repartition_tables (load_args & args);

/*
 * print_log_msg - print log message
 *    return: void
 *    verbose(in): if set also print the message to standard output
 *    fmt(in): string format
 *    ...(in): string format arguments
 */
void
print_log_msg (int verbose, const char *fmt, ...)
{
  va_list ap;

  if (verbose)
    {
      va_start (ap, fmt);
      vprintf (fmt, ap);
      fflush (stdout);
      va_end (ap);
#if defined (SERVER_MODE)
      /* the tool shows it now, as the client printed it now */
      csql_capture_send_now ();
#endif
    }

  if (loaddb_log_file != NULL)
    {
      va_start (ap, fmt);
      vfprintf (loaddb_log_file, fmt, ap);
      fflush (loaddb_log_file);
      va_end (ap);
    }
  else
    {
      assert (false);
    }
}

/* *INDENT-OFF* */
void
print_stats (std::vector<cubload::stats> &stats, cubload::load_args &args, int *status)
{
  for (const cubload::stats &stat : stats)
    {
      if (!stat.log_message.empty ())
	{
	  print_log_msg (args.verbose, "%s", stat.log_message.c_str ());
	}

      if (!stat.error_message.empty ())
	{
	  /* Skip if syntax check only is enabled since we do not want to stop on error. */
	  if (!args.syntax_check)
	    {
	      *status = 3;
	      fprintf (stderr, "%s", stat.error_message.c_str ());
	    }
	}
    }
}
/* *INDENT-ON* */

static void
print_er_msg ()
{
  if (!er_has_error ())
    {
      return;
    }

  fprintf (stderr, "%s\n", er_msg ());
}

#if !defined (SERVER_MODE)
/*
 * load_usage() - print an usage of the load-utility
 *   return: void
 */
static void
load_usage (const char *argv0)
{
  const char *exec_name;

  exec_name = basename ((char *) argv0);
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_USAGE), exec_name);
}

/*
 * ldr_validate_object_file - check input file arguments
 *    return: NO_ERROR if successful, ER_FAILED if error
 */
static int
ldr_validate_object_file (const char *argv0, load_args * args)
{
  if (args->volume.empty ())
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_MISSING_DBNAME));
      load_usage (argv0);
      return ER_FAILED;
    }

  if (args->cs_mode)
    {
      if (sysprm_load_and_init (args->volume.c_str (), NULL, SYSPRM_IGNORE_INTL_PARAMS) == NO_ERROR)
	{
	  if (prm_get_integer_value (PRM_ID_HA_MODE))
	    {
	      if ((args->index_file.empty () == false
		   || args->schema_file.empty () == false
		   || args->schema_file_list.empty () == false || args->trigger_file.empty () == false))
		{
		  PRINT_AND_LOG_ERR_MSG ("In loaddb CS (-C, --CS-mode) in HA mode, only OBJECT loading is possible.\n");
		  return ER_FAILED;
		}
	    }
	}
      else
	{
	  PRINT_AND_LOG_ERR_MSG ("loaddb: Cannot load system parameters.\n");
	  return ER_FAILED;
	}
    }

  if (args->schema_file.empty () == false && args->schema_file_list.empty () == false)
    {
      util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
      load_usage (argv0);
      return ER_FAILED;
    }

  if (args->input_file.empty () && args->object_file.empty ())
    {
      /* if schema/index file are specified, process them only */
      if (args->schema_file.empty () && args->schema_file_list.empty () && args->index_file.empty ())
	{
	  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
	  load_usage (argv0);
	  return ER_FAILED;
	}
    }
  else if (!args->input_file.empty () && !args->object_file.empty () && args->input_file != args->object_file)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_GENERAL, MSGCAT_GENERAL_ARG_DUPLICATE),
			     "input-file");
      return ER_FAILED;
    }
  else
    {
      if (args->object_file.empty ())
	{
	  args->object_file = args->input_file;
	}
    }

  return NO_ERROR;
}

#endif /* !SERVER_MODE */

static FILE *
ldr_check_file (std::string & file_name, int &error_code)
{
  FILE *file_p = NULL;
  error_code = NO_ERROR;

  if (!file_name.empty ())
    {
#if defined(WINDOWS)
      file_p = fopen (file_name.c_str (), "rb");
#else
      file_p = fopen (file_name.c_str (), "r");
#endif
      if (file_p == NULL)
	{
	  const char *msg_format = msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_BAD_INFILE);
	  print_log_msg (1, msg_format, file_name.c_str ());
	  util_log_write_errstr (msg_format, file_name.c_str ());
	  error_code = ER_FAILED;
	}
    }

  return file_p;
}

static int
ldr_get_start_line_no (std::string & file_name)
{
  // default start from line no 1
  int line_no = 1;

  if (!file_name.empty ())
    {
      std::string::size_type p = file_name.find (':');
      if (p != std::string::npos)
	{
	  std::string::size_type q = p + 1;
	  for (; q != std::string::npos; ++q)
	    {
	      if (!char_isdigit (file_name[q]))
		{
		  break;
		}
	    }
	  if (file_name[q] == 0)
	    {
	      /* *INDENT-OFF* */
	      try
		{
		  line_no = std::stoi (file_name.substr (p + 1));
		}
	      catch (...)
		{
		  // parse failed, fallback to default value
		}
	      /* *INDENT-ON* */

	      // remove line no from file name
	      file_name.resize (p);
	    }
	}
    }

  return line_no;
}

static char *
ldr_get_token (char *str, char **out_str, char start, char end)
{
  char *p = NULL;

  if (out_str)
    {
      *out_str = NULL;
    }

  if (str == NULL)
    {
      return NULL;
    }

  if (*str == start)
    {
      str++;
      p = str;
    }
  while (*str != end && *str != '\0')
    {
      str++;
    }

  if (*str != end)
    {
      return NULL;
    }

  *str = '\0';
  *out_str = p;
  return str + 1;
}

/*
 * ldr_compare_attribute_with_meta -
 *    return: NO_ERROR if successful, ER_FAILED otherwise
 *    table_name(in):
 *    meta(in): meta information of the attribute
 *    attribute(in):
 *    has_external_blob_clob(in): BLOB and CLOB of the file were loaded as BFILE and CFILE
 */
static int
ldr_compare_attribute_with_meta (char *table_name, char *meta, DB_ATTRIBUTE * attribute, bool has_external_blob_clob)
{
  int error = NO_ERROR;
  char *p, *name_str, *type_str, *order_str, *storage_order_str, *shared_str;
  int type, order, storage_order, shared;

  if (meta == NULL || attribute == NULL)
    {
      return ER_FAILED;
    }

  p = meta;
  p = ldr_get_token (p, &name_str, '[', ']');
  p = ldr_get_token (p, &type_str, '(', ')');
  p = ldr_get_token (p, &order_str, '(', ')');
  p = ldr_get_token (p, &storage_order_str, '(', ')');
  p = ldr_get_token (p, &shared_str, '(', ')');
  if (name_str == NULL || type_str == NULL || order_str == NULL || storage_order_str == NULL)
    {
      print_log_msg (1, "\nCan not build meta: %s", table_name);
      error = ER_FAILED;
      goto compare_end;
    }
  if (parse_int (&type, type_str, 10) != NO_ERROR || parse_int (&order, order_str, 10) != NO_ERROR
      || parse_int (&storage_order, storage_order_str, 10) != NO_ERROR || (shared_str[0] != 'S'
									   && shared_str[0] != 'I'))
    {
      print_log_msg (1, "\nCan not build meta: %s", table_name);
      error = ER_FAILED;
      goto compare_end;
    }
  shared = shared_str[0] == 'S';

  if (has_external_blob_clob && type == DB_TYPE_BLOB)
    {
      type = DB_TYPE_BFILE;
    }
  else if (has_external_blob_clob && type == DB_TYPE_CLOB)
    {
      type = DB_TYPE_CFILE;
    }

  if (type != db_attribute_type (attribute))
    {
      print_log_msg (1, "\nThe type of attribute (%s.%s)" " does not match with the meta information.", table_name,
		     db_attribute_name (attribute));
      error = ER_FAILED;
      goto compare_end;
    }
  if (order != db_attribute_order (attribute))
    {
      print_log_msg (1, "\nThe order of attribute (%s.%s)" " does not match with the meta information.", table_name,
		     db_attribute_name (attribute));
      error = ER_FAILED;
      goto compare_end;
    }
  if (storage_order != attribute->storage_order)
    {
      print_log_msg (1, "\nThe storage order of attribute (%s.%s)" " does not match with the meta information.",
		     table_name, db_attribute_name (attribute));
      error = ER_FAILED;
      goto compare_end;
    }
  if (shared != db_attribute_is_shared (attribute))
    {
      print_log_msg (1, "\nThe shared flag of attribute (%s.%s)" " does not match with the meta information.",
		     table_name, db_attribute_name (attribute));
      error = ER_FAILED;
      goto compare_end;
    }
  if (strcmp (name_str, db_attribute_name (attribute)) != 0)
    {
      print_log_msg (1, "\nThe name of attribute (%s.%s)" " does not match with the meta information.", table_name,
		     db_attribute_name (attribute));
      error = ER_FAILED;
      goto compare_end;
    }

compare_end:
  return error;
}

/*
 * ldr_compare_storage_order -
 *    return: NO_ERROR if successful, ER_FAILED otherwise
 *    compare_tables(in): two tables in a string (ex. foo:bar,apple:banana)
 */
static int
ldr_compare_storage_order (FILE * schema_file)
{
  char *table_name;
  char *p, *colon, *comma;
  DB_ATTRIBUTE *attribute;
  DB_OBJECT *table_object;
  char line[LINE_MAX * 100];
  size_t line_size = LINE_MAX * 100;
  int error = NO_ERROR;
  bool has_external_blob_clob;

  if (schema_file == NULL)
    {
      return error;
    }

  has_external_blob_clob = ldr_has_external_blob_clob (schema_file);

  if (fseek (schema_file, 0, SEEK_SET) == -1)
    {
      print_log_msg (1, "\nCan not build meta...");
      return ER_FAILED;
    }

  while (true)
    {
      p = fgets (line, (int) line_size - 1, schema_file);
      if (p == NULL)
	{
	  break;
	}

      if (strncmp (p, "-- !META! ", 10) != 0)
	{
	  continue;
	}
      p += 10;
      colon = strchr (p, ':');
      if (colon == NULL)
	{
	  print_log_msg (1, "\nInvalid meta: %s", line);
	  error = ER_FAILED;
	  goto compare_end;
	}

      *colon = '\0';
      p = ldr_get_token (p, &table_name, '[', ']');
      table_object = db_find_class (table_name);
      if (table_object == NULL)
	{
	  print_log_msg (1, "\nCan not find table: %s", table_name);
	  error = ER_FAILED;
	  goto compare_end;
	}

      p = colon + 1;
      comma = p;
      attribute = db_get_attributes (table_object);
      for (; attribute && comma; attribute = db_attribute_next (attribute))
	{
	  if (db_attribute_class (attribute) != table_object)
	    {
	      continue;
	    }

	  comma = strchr (p, ',');
	  if (comma)
	    {
	      *comma = '\0';
	    }
	  if (ldr_compare_attribute_with_meta (table_name, p, attribute, has_external_blob_clob) != NO_ERROR)
	    {
	      print_log_msg (1,
			     "\nThe table %s is not suitable to be"
			     " replicated since it is different from the original.", table_name);
	      error = ER_FAILED;
	      goto compare_end;
	    }
	  if (comma)
	    {
	      p = comma + 1;
	    }
	}

      if (attribute || comma)
	{
	  print_log_msg (1, "\nThe number of columns of %s is different" " from meta information.", table_name);
	  error = ER_FAILED;
	  goto compare_end;
	}
    }

compare_end:
  return error;
}

/*
 * loaddb_internal - internal main loaddb function
 *    return: NO_ERROR if successful, error code otherwise
 *    argc(in): argc of main
 *    argv(in): argv of main
 *    dba_mode(in):
 */
#if !defined (SERVER_MODE)
static int
loaddb_internal (UTIL_FUNCTION_ARG * arg, int dba_mode)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  int error = NO_ERROR;
  char *passwd;
  int status = 0;
  bool failed = false;
  extern bool obt_Enable_autoincrement;
  char log_file_name[PATH_MAX];
  obt_Enable_autoincrement = false;
  load_args args;

  get_loaddb_args (arg_map, &args);

  if (ldr_validate_object_file (arg->argv0, &args) != NO_ERROR)
    {
      return 1;
    }

  /* error message log file */
  sprintf (log_file_name, "%s_%s.err", args.volume.c_str (), arg->command_name);
  er_init (log_file_name, ER_NEVER_EXIT);

  if (!args.index_file.empty () && prm_get_integer_value (PRM_ID_SR_NBUFFERS) < LOAD_INDEX_MIN_SORT_BUFFER_PAGES)
    {
      sysprm_set_force (PRM_ID_SR_NBUFFERS, LOAD_INDEX_MIN_SORT_BUFFER_PAGES_STRING);
    }

  /* open loaddb log file */
  sprintf (log_file_name, "%s_%s", args.volume.c_str (), LOADDB_LOG_FILENAME_SUFFIX);
  loaddb_log_file = fopen (log_file_name, "w+");
  if (loaddb_log_file == NULL)
    {
      PRINT_AND_LOG_ERR_MSG ("Cannot open log file %s\n", log_file_name);
      return 2;
    }

#if defined (SA_MODE)
  if (arg->thin)
    {
      /* not standalone: the server loads, loaddb_server_request () */
      status = loaddb_thin (arg, args);
      fclose_and_init (loaddb_log_file);
      return status;
    }
#endif

  /* login */
  if (!args.user_name.empty () || !dba_mode)
    {
      if (strcasecmp (args.user_name.c_str (), "DBA") == 0 && args.no_user_specified_name)
	{
	  db_set_client_type (DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2);
	}
      else
	{
	  db_set_client_type (DB_CLIENT_TYPE_LOADDB_UTILITY);
	}
      (void) db_login (args.user_name.c_str (), args.password.c_str ());
      error = db_restart (arg->command_name, true, args.volume.c_str ());
      if (error != NO_ERROR)
	{
	  if (error == ER_AU_REJECT_LOGIN && use_console_password)
	    {
	      /* prompt for password and try again */
	      passwd =
		getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_PASSWORD_PROMPT));
	      if (!strlen (passwd))
		{
		  passwd = NULL;
		}
	      (void) db_login (args.user_name.c_str (), passwd);
	      error = db_restart (arg->command_name, true, args.volume.c_str ());
	    }
	}
    }
  else
    {
      /*  This can only be reached through loaddb_dba().
       *  However, loaddb_dba() is no longer a valid function.
       */
      assert (false);
      /* Comment out the code below (But, do not delete it).
       * When activating, you should consider a new value to replace DB_CLIENT_TYPE_ADMIN_UTILITY.
       */
#if 0
      /* if we're in the protected DBA mode, just login without authorization */
      AU_DISABLE_PASSWORDS ();
      db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
      (void) db_login ("DBA", NULL);
      error = db_restart (arg->command_name, true, args.volume.c_str ());
#endif
    }

  if (error != NO_ERROR)
    {
      if (er_errid () < ER_FAILED)
	{
	  // an error was set.
	  print_log_msg (1, "%s\n", db_error_string (3));
	  util_log_write_errstr ("%s\n", db_error_string (3));
	}
      else
	{
	  PRINT_AND_LOG_ERR_MSG ("Cannot restart database %s\n", args.volume.c_str ());
	}
      fclose_and_init (loaddb_log_file);
      db_shutdown ();
      return 3;
    }

  status = loaddb_load (args, failed);
  if (failed)
    {
      fclose_and_init (loaddb_log_file);
      logddl_destroy ();
      db_shutdown ();
    }
  else
    {
      (void) db_shutdown ();
      fclose_and_init (loaddb_log_file);
      logddl_destroy ();
    }

  return status;
}
#endif /* !SERVER_MODE */

/*
 * loaddb_load - load the files of the arguments into the database the caller is connected to
 *    return: the utility's exit status
 *    args(in/out): what to load; its file names lose their start lines
 *    failed(out): the load was given up
 *
 * In the server this runs for a thin command tool: the files are opened here, by the absolute paths the tool sent,
 * and the log goes into the tool's log file.
 */
static int
loaddb_load (load_args & args, bool & failed)
{
  int error = NO_ERROR;
  FILE *schema_file = NULL;
  T_SCHEMA_FILE_LIST_INFO **schema_file_list = NULL;
  FILE *index_file = NULL;
  FILE *trigger_file = NULL;
  FILE *error_file = NULL;
  FILE *object_file = NULL;
  int status = 0;
  bool trigger_skipped = false;	/* a schema file has a trigger that was not created */
#if defined (SA_MODE)
  /* to avoid compiler warning (clobbered by longjump) */
  volatile bool interrupted = false;
#else
  bool interrupted = false;
#endif
  int au_save = 0;
  const char *msg_format;
  int num_schema_file_list = 0;
  int schema_file_start_line = 1, index_file_start_line = 1, trigger_file_start_line = 1;

  failed = false;


  logddl_init (APP_NAME_LOADDB);
  logddl_check_ddl_audit_param ();

  /* disable trigger actions to be fired */
  db_disable_trigger ();

  schema_file_start_line = ldr_get_start_line_no (args.schema_file);
  index_file_start_line = ldr_get_start_line_no (args.index_file);
  trigger_file_start_line = ldr_get_start_line_no (args.trigger_file);

  /* check if schema/index/object files exist */
  schema_file = ldr_check_file (args.schema_file, error);
  if (error != NO_ERROR && schema_file == NULL)
    {
      status = 2;
      goto error_return;
    }

  schema_file_list = ldr_check_file_list (args.schema_file_list, num_schema_file_list, error);
  if (error != NO_ERROR && schema_file_list == NULL)
    {
      status = 2;
      goto error_return;
    }

  index_file = ldr_check_file (args.index_file, error);
  if (error != NO_ERROR && index_file == NULL)
    {
      status = 2;
      goto error_return;
    }
  trigger_file = ldr_check_file (args.trigger_file, error);
  if (error != NO_ERROR && trigger_file == NULL)
    {
      status = 2;
      goto error_return;
    }
  object_file = ldr_check_file (args.object_file, error);
  if (error != NO_ERROR && object_file == NULL)
    {
      status = 2;
      goto error_return;
    }
  else if (object_file != NULL)
    {
      fclose_and_init (object_file);
    }

  if (!args.ignore_class_file.empty ())
    {
      int retval = args.parse_ignore_class_file ();
      if (retval < 0)
	{
	  if (retval != ER_FILE_UNKNOWN_FILE)
	    {
	      // To keep compatibility we need to continue even though the ignore-classes file does not exist.
	      status = 2;
	      goto error_return;
	    }
	}
    }

  /* Disallow syntax only and load only options together */
  if (args.load_only && args.syntax_check)
    {
      msg_format = msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INCOMPATIBLE_ARGS);
      print_log_msg (1, msg_format, "--" LOAD_LOAD_ONLY_L, "--" LOAD_CHECK_ONLY_L);
      util_log_write_errstr (msg_format, "--" LOAD_LOAD_ONLY_L, "--" LOAD_CHECK_ONLY_L);
      status = 1;		/* parsing error */
      goto error_return;
    }

  if (!args.error_file.empty ())
    {
      if (args.syntax_check)
	{
	  msg_format = msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INCOMPATIBLE_ARGS);
	  print_log_msg (1, msg_format, "--" LOAD_ERROR_CONTROL_FILE_L, "--" LOAD_CHECK_ONLY_L);
	  util_log_write_errstr (msg_format, "--" LOAD_ERROR_CONTROL_FILE_L, "--" LOAD_CHECK_ONLY_L);
	  status = 1;		/* parsing error */
	  goto error_return;
	}
      error_file = fopen_ex (args.error_file.c_str (), "rt");
      if (error_file == NULL)
	{
	  msg_format = msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_BAD_INFILE);
	  print_log_msg (1, msg_format, args.error_file.c_str ());
	  util_log_write_errstr (msg_format, args.error_file.c_str ());
	  status = 2;
	  goto error_return;
	}
      er_filter_fileset (error_file);
      fclose_and_init (error_file);
      get_ignored_errors (args.m_ignored_errors);
    }

  /* check if no log option can be applied */
  if (error || (args.ignore_logging != 0 && locator_log_force_nologging () != NO_ERROR))
    {
      /* couldn't log in */
      print_log_msg (1, "%s\n", db_error_string (3));
      util_log_write_errstr ("%s\n", db_error_string (3));
      status = 3;
      goto error_return;
    }

#if !defined (SA_MODE) && !defined (SERVER_MODE)
  if (args.load_only)
    {
      /* This is the default behavior. It is changed from the old one so we notify the user. */
      print_log_msg (1, "\n--load-only parameter is not supported on Client-Server mode. ");
      print_log_msg (1, "The default behavior of loaddb is loading without checking the file.\n");
    }
#endif

#if !defined (SERVER_MODE)
  if (db_get_client_type () == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
    {
      if (args.verbose)
	{
	  print_log_msg (1, "\n");
	  print_log_msg (1, "%s",
			 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_COMPAT_UNDER_11_2));
	}
    }
#endif

  /* if multiload schema file is specified, do schema loading */
  if (schema_file_list != NULL && num_schema_file_list > 0)
    {
      int start_line;
      for (int i = 0; i < num_schema_file_list; i++)
	{
	  print_log_msg (1, "\nStart %s file loading.\n", schema_file_list[i]->schema_file_name);

	  start_line = 1;

	  if (schema_file_list[i]->schema_fp != NULL)
	    {
	      status = ldr_load_schema_file (schema_file_list[i]->schema_fp, start_line, args, &trigger_skipped);

	      if (status != 0)
		{
		  goto error_return;
		}

	      fclose_and_init (schema_file_list[i]->schema_fp);
	    }
	}
    }

  /* if schema file is specified, do schema loading */
  if (schema_file != NULL)
    {
      print_log_msg (1, "\nStart schema loading.\n");

      status = ldr_load_schema_file (schema_file, schema_file_start_line, args, &trigger_skipped);

      if (status != 0)
	{
	  goto error_return;
	}

      fclose_and_init (schema_file);
    }

  if (!args.object_file.empty ())
    {
      /* after the schema file, which may create the tables */
      if (ldr_resolve_repartition_tables (args) != NO_ERROR)
	{
	  status = 2;
	  goto error_return;
	}

      if (args.syntax_check)
	{
	  print_log_msg (1, "\nStart object syntax checking.\n");
	}
      else
	{
	  print_log_msg (1, "\nStart object loading.\n");
	}

#if defined (SA_MODE)
      ldr_sa_load (&args, &status, &interrupted);
#else /* !SA_MODE */
      ldr_server_load (&args, &status, &interrupted);
#endif /* SA_MODE */

      if (interrupted || status != 0)
	{
	  // failed
	  goto error_return;
	}
    }

  /* if index file is specified, do index creation */
  if (index_file != NULL)
    {
      print_log_msg (1, "\nStart index loading.\n");
      logddl_set_loaddb_file_type (LOADDB_FILE_TYPE_INDEX);
      logddl_set_load_filename (args.index_file.c_str ());
      if (ldr_exec_query_from_file (args.index_file.c_str (), index_file, &index_file_start_line, &args, NULL)
	  != NO_ERROR)
	{
	  print_log_msg (1, "\nError occurred during index loading." "\nAborting current transaction...");
	  msg_format = "Error occurred during index loading." "Aborting current transaction...\n";
	  util_log_write_errstr ("%s", msg_format);
	  status = 3;
	  print_log_msg (1, " done.\n\nRestart loaddb with '-%c %s:%d' option\n", LOAD_INDEX_FILE_S,
			 args.index_file.c_str (), index_file_start_line);
	  logddl_write_end ();
	  goto error_return;
	}

      /* update catalog statistics */
      AU_SAVE_AND_DISABLE (au_save);
      sm_update_catalog_statistics (CT_INDEX_NAME, STATS_WITH_FULLSCAN);
      sm_update_catalog_statistics (CT_INDEXKEY_NAME, STATS_WITH_FULLSCAN);
      AU_RESTORE (au_save);

      print_log_msg (1, "Index loading from %s finished.\n", args.index_file.c_str ());
      db_commit_transaction ();

      fclose_and_init (index_file);

      logddl_set_err_code (error);
      logddl_write_end ();
    }

  if (trigger_file != NULL)
    {
      int skipped_trigger_cnt = 0;

      print_log_msg (1, "\nStart trigger loading.\n");
      logddl_set_loaddb_file_type (LOADDB_FILE_TYPE_TRIGGER);
      logddl_set_load_filename (args.trigger_file.c_str ());
      if (ldr_exec_query_from_file (args.trigger_file.c_str (), trigger_file, &trigger_file_start_line, &args,
				    &skipped_trigger_cnt) != NO_ERROR)
	{
	  print_log_msg (1, "\nError occurred during trigger loading." "\nAborting current transaction...");
	  msg_format = "Error occurred during trigger loading." "Aborting current transaction...\n";
	  util_log_write_errstr ("%s", msg_format);
	  status = 3;
	  print_log_msg (1, " done.\n\nRestart loaddb with '--%s %s:%d' option\n", LOAD_TRIGGER_FILE_L,
			 args.trigger_file.c_str (), trigger_file_start_line);
	  logddl_write_end ();
	  goto error_return;
	}

      /* update catalog statistics */
      AU_SAVE_AND_DISABLE (au_save);
      sm_update_catalog_statistics (CT_TRIGGER_NAME, STATS_WITH_FULLSCAN);
      AU_RESTORE (au_save);

      print_log_msg (1, "Trigger loading from %s finished.\n", args.trigger_file.c_str ());
      if (ldr_report_skipped_triggers (skipped_trigger_cnt))
	{
	  trigger_skipped = true;
	}
      db_commit_transaction ();

      fclose_and_init (trigger_file);

      logddl_set_err_code (error);
      logddl_write_end ();
    }

  if (trigger_skipped)
    {
      /* the other triggers are kept; the exit status tells that some are missing. Set here, as the stages after
       * the schema overwrite the status */
      status = 3;
    }

  print_log_msg ((int) args.verbose, "%s",
		 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_CLOSING));

  return status;

error_return:
  if (schema_file != NULL)
    {
      fclose_and_init (schema_file);
    }
  if (index_file != NULL)
    {
      fclose_and_init (index_file);
    }
  if (trigger_file != NULL)
    {
      fclose_and_init (trigger_file);
    }
  if (schema_file_list != NULL)
    {
      ldr_free_and_fclose (schema_file_list, num_schema_file_list);
    }

  failed = true;
  return status;
}


#if defined (SA_MODE)
#if defined(WINDOWS)
static BOOL WINAPI
#else
static void
#endif
loaddb_thin_intr_handler (int sig_no)
{
  /* the server's load sees it as the client's signal handler told it */
  csql_wire_cancel ();
#if defined(WINDOWS)
  return TRUE;
#endif
}

static const load_args *loaddb_thin_args = NULL;

/*
 * loaddb_thin_file - what a path the server of another host names is to this command line: the tool reads for
 *                    the server only the files its own arguments name (and the LOB sidecar of the object
 *                    file), and writes none
 */
static CSQL_WIRE_FILE_CLASS
loaddb_thin_file (const char *path)
{
  const load_args & args = *loaddb_thin_args;
  /* *INDENT-OFF* */
  const std::string *names[] = {
    &args.schema_file, &args.index_file, &args.trigger_file, &args.object_file, &args.error_file,
    &args.ignore_class_file, &args.schema_file_list
  };
  /* *INDENT-ON* */
  char line[PATH_MAX];
  FILE *list;

  for (size_t i = 0; i < sizeof (names) / sizeof (names[0]); i++)
    {
      std::string file_name = *names[i];

      /* the server opens the name without its start line */
      (void) ldr_get_start_line_no (file_name);
      if (!file_name.empty () && (file_name == path || *names[i] == path))
	{
	  return CSQL_WIRE_FILE_INPUT;
	}
    }
  /* the Internal LOB sidecar beside the object file, which the server reads with it */
  if (!args.object_file.empty ())
    {
      std::string object_file = args.object_file;

      (void) ldr_get_start_line_no (object_file);
      if (cubload::internal_lob_sidecar_path (object_file) == path)
	{
	  return CSQL_WIRE_FILE_INPUT;
	}
    }
  /* the files the list of schema files names, in its directory (ldr_check_file_list ()) */
  list = args.schema_file_list.empty ()? NULL : fopen (args.schema_file_list.c_str (), "r");
  if (list != NULL)
    {
      std::string::size_type separator = args.schema_file_list.find_last_of (PATH_SEPARATOR);
      std::string dir;

      if (separator != std::string::npos && separator > 0)
	{
	  dir = args.schema_file_list.substr (0, separator + 1);
	}
      while (fgets (line, LINE_MAX, list) != NULL)
	{
	  trim (line);
	  if (line[0] != '\0' && dir + line == path)
	    {
	      fclose (list);
	      return CSQL_WIRE_FILE_INPUT;
	    }
	}
      fclose (list);
    }
  return CSQL_WIRE_FILE_OTHER;
}

/*
 * loaddb_thin - loaddb as a thin command tool: the server loads (loaddb_server_request ())
 *    return: the utility's exit status
 *    arg(in):
 *    args(in): the arguments, checked; the log file is open
 */
static int
loaddb_thin (UTIL_FUNCTION_ARG * arg, load_args & args)
{
  /* *INDENT-OFF* */
  std::string *names[LOAD_REQ_NAMES] = {
    &args.schema_file, &args.index_file, &args.trigger_file, &args.object_file, &args.error_file,
    &args.ignore_class_file, &args.schema_file_list, &args.user_name
  };
  /* *INDENT-ON* */
  int int_args[CAS_CSQL_UTILITY_INT_ARGS] = { 0, args.estimated_size, args.periodic_commit };
  const char *str_args[CAS_CSQL_UTILITY_STR_ARGS];
  std::string all_names;
  char cwd[PATH_MAX], path[PATH_MAX];
  const char *passwd = args.password.empty ()? NULL : args.password.c_str ();
  char *msg = NULL;
  int client_type, error, status, i;

  if (strcasecmp (args.user_name.c_str (), "DBA") == 0 && args.no_user_specified_name)
    {
      client_type = DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2;
    }
  else
    {
      client_type = DB_CLIENT_TYPE_LOADDB_UTILITY;
    }

  /* the server, another process, opens the files by these paths (the last name is the user's) */
  for (i = 0; i < LOAD_REQ_NAMES - 1; i++)
    {
      const char *tool_path = csql_wire_tool_path (names[i]->c_str (), path);

      if (tool_path != names[i]->c_str ())
	{
	  *names[i] = tool_path;
	}
    }

  /* what the server logs goes into the log file, what it prints onto the terminal */
  csql_wire_set_utility (arg->command_name, false);
  loaddb_thin_args = &args;
  csql_wire_set_file_checker (loaddb_thin_file);
  csql_Output_fp = loaddb_log_file;
  csql_Error_fp = stderr;
  csql_Pager_cmd[0] = '\0';
  error = csql_wire_connect (args.volume.c_str (), args.user_name.c_str (), passwd, client_type);
  if (error != NO_ERROR && csql_wire_prompt_password ())
    {
      /* the server's login asks for a password: prompt for it and try again */
      passwd = getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_PASSWORD_PROMPT));
      if (!strlen (passwd))
	{
	  passwd = NULL;
	}
      error = csql_wire_connect (args.volume.c_str (), args.user_name.c_str (), passwd, client_type);
    }
  if (error != NO_ERROR)
    {
      (void) csql_wire_last_error (&msg);
      print_log_msg (1, "%s\n", msg != NULL ? msg : "");
      util_log_write_errstr ("%s\n", msg != NULL ? msg : "");
      return 3;
    }

  if (args.load_only && !args.syntax_check)
    {
      /* print before the compat notice below, matching CS-mode message order */
      print_log_msg (1, "\n--load-only parameter is not supported on Client-Server mode. ");
      print_log_msg (1, "The default behavior of loaddb is loading without checking the file.\n");
    }
  if (client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2 && args.verbose
      && !(args.load_only && args.syntax_check))
    {
      /* print in the thin tool's CUBRID_MSG_LANG rather than the server's locale */
      print_log_msg (1, "\n");
      print_log_msg (1, "%s",
		     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_COMPAT_UNDER_11_2));
    }
  int_args[0] = (args.syntax_check ? LOAD_REQ_SYNTAX_CHECK : 0) | (args.load_only ? LOAD_REQ_LOAD_ONLY : 0)
    | (args.verbose ? LOAD_REQ_VERBOSE : 0) | (args.disable_statistics ? LOAD_REQ_NO_STATISTICS : 0)
    | (args.no_oid_hint ? LOAD_REQ_NO_OID : 0) | (args.ignore_logging ? LOAD_REQ_IGNORE_LOGGING : 0)
    | (args.compare_storage_order ? LOAD_REQ_COMPARE_STORAGE_ORDER : 0)
    | (args.no_user_specified_name ? LOAD_REQ_NO_USER_SPECIFIED_NAME : 0)
    | (args.cs_mode ? LOAD_REQ_CS_MODE : 0)
    | (args.verbose_commit ? LOAD_REQ_VERBOSE_COMMIT : 0) | (args.repartitioning ? LOAD_REQ_REPARTITIONING : 0);
  for (i = 0; i < LOAD_REQ_NAMES; i++)
    {
      all_names.append (*names[i]).push_back ('\n');
    }
  /* a server of this host opens the files: a relative path is this directory's */
  all_names.append (getcwd (cwd, sizeof (cwd)) != NULL ? cwd : "").push_back ('\n');
  /* then the names of --repartitioning=LIST, a line each, as the tool split them */
for (const std::string & table:args.repartition_tables)
    {
      all_names.append (table).push_back ('\n');
    }
  str_args[0] = args.volume.c_str ();
  str_args[1] = all_names.c_str ();
  str_args[2] = args.table_name.c_str ();

  (void) os_set_signal_handler (SIGINT, loaddb_thin_intr_handler);
#if !defined(WINDOWS)
  (void) os_set_signal_handler (SIGQUIT, loaddb_thin_intr_handler);
#endif
  status = csql_wire_utility (int_args, str_args);
  if (csql_wire_last_error (&msg) != NO_ERROR)
    {
      /* an error during the load: the client printed it to stderr (print_er_msg ()) */
      fprintf (stderr, "%s\n", msg != NULL ? msg : "");
      util_log_write_errstr ("%s\n", msg != NULL ? msg : "");
      status = 3;
    }
  csql_wire_disconnect ();

  return status;
}
#endif /* SA_MODE */

#if defined (SERVER_MODE)
/*
 * loaddb_server_request () - load for a thin command tool, on its session's thread
 *   return: the utility's exit status
 *   iv(in): LOAD_REQ_* flags, the estimated size, the commit period
 *   sv(in): the database's name; the schema, index, trigger, object, error control and ignored class files, the
 *           list of schema files, the user's name, the tool's directory and the names of --repartitioning=LIST, a line
 *           each (empty for none); the table's name
 *   log(in): the tool's loaddb log file
 */
int
loaddb_server_request (const int *iv, const char *const *sv, FILE * log)
{
  load_args args;
  /* *INDENT-OFF* */
  std::string *names[LOAD_REQ_NAMES] = {
    &args.schema_file, &args.index_file, &args.trigger_file, &args.object_file, &args.error_file,
    &args.ignore_class_file, &args.schema_file_list, &args.user_name
  };
  /* *INDENT-ON* */
  const char *name = sv[1], *end;
  bool failed = false;
  int status, i;

  for (i = 0; i < LOAD_REQ_NAMES && (end = strchr (name, '\n')) != NULL; i++, name = end + 1)
    {
      names[i]->assign (name, end - name);
    }
  /* then the tool's directory */
  if (i == LOAD_REQ_NAMES && (end = strchr (name, '\n')) != NULL)
    {
      util_server_set_tool (-1, std::string (name, end - name).c_str ());
      /* then the names of --repartitioning=LIST */
      for (name = end + 1; (end = strchr (name, '\n')) != NULL; name = end + 1)
	{
	  args.repartition_tables.emplace_back (name, end - name);
	}
    }
  /* the tool's own checks, for a request that did not come from it */
  if (i < LOAD_REQ_NAMES || iv[2] <= 0 || sv[0][0] == '\0' || !BOOT_IS_LOADDB_CLIENT_TYPE (db_get_client_type ())
      || (args.object_file.empty () && args.schema_file.empty () && args.schema_file_list.empty ()
	  && args.index_file.empty ()) || (!args.schema_file.empty () && !args.schema_file_list.empty ()))
    {
      return 1;
    }

  args.volume = sv[0];
  args.table_name = sv[2];
  args.syntax_check = (iv[0] & LOAD_REQ_SYNTAX_CHECK) != 0;
  args.load_only = (iv[0] & LOAD_REQ_LOAD_ONLY) != 0;
  args.verbose = (iv[0] & LOAD_REQ_VERBOSE) != 0;
  args.disable_statistics = (iv[0] & LOAD_REQ_NO_STATISTICS) != 0;
  args.no_oid_hint = (iv[0] & LOAD_REQ_NO_OID) != 0;
  args.ignore_logging = (iv[0] & LOAD_REQ_IGNORE_LOGGING) != 0;
  args.compare_storage_order = (iv[0] & LOAD_REQ_COMPARE_STORAGE_ORDER) != 0;
  args.no_user_specified_name = (iv[0] & LOAD_REQ_NO_USER_SPECIFIED_NAME) != 0;
  args.cs_mode = (iv[0] & LOAD_REQ_CS_MODE) != 0;
  args.verbose_commit = (iv[0] & LOAD_REQ_VERBOSE_COMMIT) != 0;
  args.repartitioning = (iv[0] & LOAD_REQ_REPARTITIONING) != 0;
  args.estimated_size = iv[1];
  args.periodic_commit = iv[2];

  loaddb_log_file = log;
  interrupt_query = false;
  load_interrupted = false;
  er_filter_reset ();		/* a session thread may have run another load before */
  obt_Enable_autoincrement = false;

  status = loaddb_load (args, failed);
  logddl_destroy ();
  loaddb_log_file = NULL;

  return status;
}
#endif /* SERVER_MODE */

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * loaddb_dba - loaddb in DBA mode
 *    return:  NO_ERROR if successful, error code otherwise
 *    argc(in): argc in main
 *    argv(in): argv in main
 */
int
loaddb_dba (UTIL_FUNCTION_ARG * arg)
{
  return loaddb_internal (arg, 1);
}
#endif /* ENABLE_UNUSED_FUNCTION */

#if !defined (SERVER_MODE)
/*
 * loaddb_user - loaddb in user mode
 *    return:  NO_ERROR if successful, error code otherwise
 *    argc(in): argc in main
 *    argv(in): argv in main
 */
int
loaddb_user (UTIL_FUNCTION_ARG * arg)
{
  return loaddb_internal (arg, 0);
}
#endif /* !SERVER_MODE */

/*
 * ldr_compat_call_target - Compatibility fix for CALL ... ON CLASS statements
 *                          unloaded from version 11.4 or earlier.
 *   In 11.5+, view names (e.g. "db_serial", "db_user", "db_authorization") became
 *   distinct from their underlying catalog tables ("_db_serial", "_db_user",
 *   "_db_authorization"). This function rewrites the ON CLASS target from the
 *   old view name to the current catalog table name before compilation.
 *   return: void
 *   session(in): current DB session
 */
static void
ldr_compat_call_target (DB_SESSION * session)
{
  PT_NODE *statement = NULL;
  PT_NODE *on_call_target = NULL;
  const char *origin_name = NULL;

  statement = db_get_statement (session, 0);
  if (statement == NULL)
    {
      return;
    }

  on_call_target = PT_METHOD_CALL_ON_CALL_TARGET (statement);
  if (on_call_target != NULL && PT_IS_NAME_NODE (on_call_target))
    {
      origin_name = PT_NAME_ORIGINAL (on_call_target);
      assert (origin_name != NULL);

      if (strcasecmp (origin_name, CTV_USER_NAME) == 0)
	{
	  /* db_user view supports find_user() and login() for backward compatibility.
	   * See CTV_USER_NAME's definition in schema_system_catalog_install.cpp.
	   */
	  PT_NODE *method_name_node = PT_METHOD_CALL_NAME (statement);
	  if (method_name_node == NULL)
	    {
	      return;
	    }
	  const char *method_name = PT_NAME_ORIGINAL (method_name_node);
	  assert (method_name != NULL);

	  if (strcasecmp (method_name, "find_user") != 0 && strcasecmp (method_name, "login") != 0)
	    {
	      on_call_target->info.name.original = CT_USER_NAME;
	    }
	}
      else if (strcasecmp (origin_name, CTV_SERIAL_NAME) == 0)
	{
	  on_call_target->info.name.original = CT_SERIAL_NAME;
	}
      else if (strcasecmp (origin_name, CTV_AUTHORIZATION_NAME) == 0)
	{
	  on_call_target->info.name.original = CT_AUTHORIZATION_NAME;
	}
    }
}

/*
 * ldr_exec_query_interrupt_handler - signal handler registered via
 * util_arm_signal_handlers
 *    return: void
 */
#if !defined (SERVER_MODE)
static void
ldr_exec_query_interrupt_handler (void)
{
  interrupt_query = true;

  log_set_interrupt (true);
}
#endif

/*
 * ldr_skip_failed_trigger - count a CREATE TRIGGER that failed when loading can go on after it
 *    return: true if only that trigger is lost
 *    skipped_trigger_cnt(in/out): the count of the triggers skipped, or NULL when none is to be skipped
 *    stmt_type(in): the type of the statement
 *    error(in): the error of the statement, as it was before the error messages were printed
 *    had_changes(in): the transaction had changes to commit before the statement
 *
 * Note: a deadlock or a lost server aborts the transaction with the changes made in it.
 *       The error does not always tell it: a class that cannot be locked is reported as unknown.
 *       A transaction that had changes to commit and has none after the failure tells it too.
 */
static bool
ldr_skip_failed_trigger (int *skipped_trigger_cnt, int stmt_type, int error, bool had_changes)
{
  if (skipped_trigger_cnt == NULL || stmt_type != CUBRID_STMT_CREATE_TRIGGER)
    {
      return false;
    }

  if (error == NO_ERROR || ER_IS_ABORTED_DUE_TO_DEADLOCK (error) || error == ER_INTERRUPTED)
    {
      return false;
    }

  if (db_Connect_status != DB_CONNECTION_STATUS_CONNECTED)
    {
      return false;
    }

  if (had_changes && !db_commit_is_needed ())
    {
      return false;
    }

  (*skipped_trigger_cnt)++;
  return true;
}

/*
 * ldr_report_skipped_triggers - report the triggers that were skipped
 *    return: true if any was skipped
 *    skipped_trigger_cnt(in):
 */
static bool
ldr_report_skipped_triggers (int skipped_trigger_cnt)
{
  if (skipped_trigger_cnt <= 0)
    {
      return false;
    }

  print_log_msg (1, "%d trigger(s) could not be created and were skipped.\n", skipped_trigger_cnt);
  util_log_write_errstr ("%d trigger(s) could not be created and were skipped.\n", skipped_trigger_cnt);
  return true;
}

/*
 * ldr_has_external_blob_clob - check if BLOB and CLOB of a file are those of a version before CBRD-26929
 *    return: true if the file does not have UNLOADDB_INTERNAL_LOB_MARK
 *    input_stream(in): the file; its position does not change
 *
 * Note: a file that can not be read twice, such as a pipe, is not checked. Its BLOB and CLOB stay as they are: loading
 *       old data into them fails, while turning new ones into BFILE and CFILE would go unnoticed.
 */
static bool
ldr_has_external_blob_clob (FILE * input_stream)
{
  const size_t mark_length = strlen (UNLOADDB_INTERNAL_LOB_MARK);
  size_t matched = 0;		/* characters of the mark found from the start of the line */
  bool on_mark = true;		/* the line is the mark so far */
  bool found = false;
  int c;
  long position = ftell (input_stream);

  if (position < 0 || fseek (input_stream, 0, SEEK_SET) != 0)
    {
      clearerr (input_stream);
      return false;
    }

  while (!found && (c = fgetc (input_stream)) != EOF)
    {
      if (c == '\n')
	{
	  matched = 0;
	  on_mark = true;
	}
      else if (on_mark)
	{
	  on_mark = (c == UNLOADDB_INTERNAL_LOB_MARK[matched]);
	  found = (on_mark && ++matched == mark_length);
	}
    }

  clearerr (input_stream);
  (void) fseek (input_stream, position, SEEK_SET);

  return !found;
}

/*
 * ldr_exec_query_from_file - execute queries from file
 *    return: 0 if successful, non-zero otherwise
 *    file_name(in): file path
 *    file(in): FILE *
 *    start_line(in): start line
 *    commit_period(in): commit period
 *    skipped_trigger_cnt(out): when not NULL, a CREATE TRIGGER that fails is counted here and skipped,
 *                              unless the transaction was aborted
 */
static int
ldr_exec_query_from_file (const char *file_name, FILE * input_stream, int *start_line, load_args * args,
			  int *skipped_trigger_cnt)
{
  DB_SESSION *session = NULL;
  DB_QUERY_RESULT *res = NULL;
  int error = NO_ERROR;
  int stmt_cnt, stmt_id = 0, stmt_type;
  int executed_cnt = 0;
  int last_statement_line_no = 0;	// tracks line no of the last successfully executed stmt. -1 for failed ones.
  int base_line = *start_line - 1;
  int client_type;
  int save_client_type = DB_CLIENT_TYPE_LOADDB_UTILITY;	/* prevents compat check in 'end' on early goto */
  bool had_changes = false;	/* before the CREATE TRIGGER being executed */
  bool has_external_blob_clob = ldr_has_external_blob_clob (input_stream);
  bool is_blob_clob_reported = false;

  if ((*start_line) > 1)
    {
      int line_count = *start_line - 1;

      do
	{
	  int c = fgetc (input_stream);
	  if (c == EOF)
	    {
	      print_log_msg (1,
			     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_UNREACHABLE_LINE),
			     file_name, *start_line);
	      error = ER_GENERIC_ERROR;
	      goto end;
	    }
	  else if (c == '\n')
	    {
	      line_count--;
	    }
	}
      while (line_count > 0);
    }

  session = db_make_session_for_one_statement_execution (input_stream);
  if (session == NULL)
    {
      print_log_msg (1, "ERROR: %s\n", db_error_string (3));
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
      goto end;
    }
  session->parser->flag.read_blob_clob_as_external = has_external_blob_clob;

#if !defined (SERVER_MODE)
  util_arm_signal_handlers (&ldr_exec_query_interrupt_handler, &ldr_exec_query_interrupt_handler);
#endif

  save_client_type = client_type = db_get_client_type ();

  while (true)
    {
      if (interrupt_query)
	{
	  if (er_errid () != ER_INTERRUPTED)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	    }
	  error = er_errid ();
	  db_close_session (session);
	  goto end;
	}

      client_type = db_get_client_type ();

      CUBRID_STMT_TYPE statement_type = CUBRID_STMT_NONE;

      session->parser->flag.has_blob_clob_as_external = 0;
      stmt_cnt = db_parse_one_statement (session);
      if (session->parser->flag.has_blob_clob_as_external && !is_blob_clob_reported)
	{
	  print_log_msg (1, "The file has no \"%s\" line: its BLOB and CLOB are loaded as BFILE and CFILE.\n",
			 UNLOADDB_INTERNAL_LOB_MARK);
	  is_blob_clob_reported = true;
	}
      if (stmt_cnt > 0)
	{
	  assert (stmt_cnt == 1);

	  statement_type = (CUBRID_STMT_TYPE) db_get_statement_type (session, stmt_cnt);
	  if (client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2
	      || client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4)
	    {
	      switch (statement_type)
		{
		case CUBRID_STMT_CREATE_CLASS:
		case CUBRID_STMT_CREATE_SERIAL:
		case CUBRID_STMT_CREATE_TRIGGER:
		case CUBRID_STMT_CREATE_STORED_PROCEDURE:
		  db_set_client_statement_type (statement_type);
		  break;

		case CUBRID_STMT_CREATE_SERVER:
		case CUBRID_STMT_CREATE_SYNONYM:
		  if (client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
		    {
		      /* maybe unloaded from version 11.2+ or later */
		      db_set_client_type (DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4);
		    }
		  [[fallthrough]];
		default:
		  db_set_client_statement_type (CUBRID_STMT_NONE);
		  break;
		}		/* switch (statement_type) */
	    }

	  if (statement_type == CUBRID_STMT_CALL)
	    {
	      ldr_compat_call_target (session);
	    }

	  if (skipped_trigger_cnt != NULL && statement_type == CUBRID_STMT_CREATE_TRIGGER)
	    {
	      had_changes = db_commit_is_needed ();
	    }

	  stmt_id = db_compile_statement (session);
	  last_statement_line_no = db_get_line_of_statement (session, stmt_id);
	}

      // Any error occured during compilation, report it!
      if (stmt_cnt <= 0 || stmt_id <= 0)
	{
	  DB_SESSION_ERROR *session_error;
	  int line, col;

	  session_error = db_get_errors (session);
	  if (session_error != NULL)
	    {
	      do
		{
		  session_error = db_get_next_error (session_error, &line, &col);
		  if (line <= 0)
		    {
		      db_get_parser_line_col (session, &line, &col);	// current input line and column
		    }

		  ldr_print_error_msg (line, base_line, file_name);

		  assert (er_errid () != NO_ERROR);
		  error = er_errid ();
		  logddl_set_file_line (line + base_line);
		}
	      while (session_error);
	    }
	  /* stmt_id keeps the compile error: each printed message sets ER_PT_ERROR */
	  if (ldr_skip_failed_trigger (skipped_trigger_cnt, statement_type, stmt_id, had_changes))
	    {
	      /* a trigger that does not compile, such as one whose remote server is dropped, is skipped as well.
	       * The errors are forgotten, or the next statement is not parsed. */
	      pt_reset_error (session->parser);
	      error = NO_ERROR;
	      continue;
	    }
	  db_close_session (session);
	  break;
	}

      stmt_type = db_get_statement_type (session, stmt_id);

      res = (DB_QUERY_RESULT *) NULL;
      error = db_execute_statement (session, stmt_id, &res);

      if (error < 0)
	{
	  DB_SESSION_ERROR *session_error = db_get_errors (session);
	  int line = -1, col;

	  if (session_error != NULL)
	    {
	      db_get_next_error (session_error, &line, &col);
	    }
	  if (line <= 0)
	    {
	      db_get_parser_line_col (session, &line, &col);	// current input line and column
	    }

	  ldr_print_error_msg (line, base_line, file_name);
	  if (ldr_skip_failed_trigger (skipped_trigger_cnt, stmt_type, error, had_changes))
	    {
	      /* a trigger that is not created leaves nothing behind: go on with the next one */
	      error = NO_ERROR;
	      continue;
	    }
	  db_close_session (session);
	  logddl_set_file_line (line + base_line);
	  break;
	}
      executed_cnt++;
      error = db_query_end (res);
      if (error < 0)
	{
	  DB_SESSION_ERROR *session_error = db_get_errors (session);
	  int line = -1, col;

	  if (session_error != NULL)
	    {
	      db_get_next_error (session_error, &line, &col);
	    }
	  if (line <= 0)
	    {
	      db_get_parser_line_col (session, &line, &col);	// current input line and column
	    }
	  ldr_print_error_msg (line, base_line, file_name);
	  db_close_session (session);
	  logddl_set_file_line (line + base_line);
	  break;
	}

      if (stmt_type == CUBRID_STMT_COMMIT_WORK
	  || (args->periodic_commit && (executed_cnt % args->periodic_commit == 0)))
	{
	  error = db_commit_transaction ();
	  if (error < 0)
	    {
	      ldr_print_error_msg (last_statement_line_no, base_line, file_name);
	      db_close_session (session);
	      break;
	    }
	  print_log_msg (args->verbose_commit, "%8d statements executed. Commit transaction at line %d\n", executed_cnt,
			 base_line + last_statement_line_no);
	  *start_line = base_line + last_statement_line_no + 1;
	}
      print_log_msg ((int) args->verbose, "Total %8d statements executed.\r", executed_cnt);
      fflush (stdout);
#if defined (SERVER_MODE)
      if (!args->verbose)
	{
	  csql_capture_send_now ();
	}
#endif
    }

end:
  if (error >= 0)
    {
      error = db_commit_transaction ();
      if (error < 0)
	{
	  ldr_print_error_msg (last_statement_line_no, base_line, file_name);
	}
    }
  if (error < 0)
    {
      db_abort_transaction ();
      logddl_set_err_code (error);
      logddl_set_commit_count ((executed_cnt / args->periodic_commit) * args->periodic_commit);
    }
  else
    {
      *start_line = last_statement_line_no + 1;
      print_log_msg (1, "Total %8d statements executed.\n", executed_cnt);
      logddl_set_msg ("Total %8d statements executed.", executed_cnt);
      fflush (stdout);
    }

  if (save_client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2
      || save_client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4)
    {
      /* For stored procedures, jsp_find_stored_procedure() is invoked from db_execute_statement()
       * and may change the client type.
       * Check whether the client type has changed after db_execute_statement(). */

      client_type = db_get_client_type ();

      if (save_client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2
	  && client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4)
	{
	  if (args->verbose)
	    {
	      print_log_msg (1, "\n");
	      print_log_msg (1,
			     "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						   LOADDB_MSG_COMPAT_UNDER_11_4));
	      if (error == NO_ERROR)
		{
		  print_log_msg (1, "\n");
		}
	    }
	}

      if (client_type == DB_CLIENT_TYPE_LOADDB_UTILITY)
	{
	  if (args->verbose)
	    {
	      print_log_msg (1, "\n");
	      print_log_msg (1, "%s",
			     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_COMPAT_OFF));
	      if (error == NO_ERROR)
		{
		  print_log_msg (1, "\n");
		}
	    }
	}
    }

  db_set_client_statement_type (CUBRID_STMT_NONE);

  return error;
}

#if !defined (SERVER_MODE)
static void
get_loaddb_args (UTIL_ARG_MAP * arg_map, load_args * args)
{
  assert (arg_map != NULL && args != NULL);

  std::string empty;

  char *volume = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  char *input_file = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 1);
  char *user_name = utility_get_option_string_value (arg_map, LOAD_USER_S, 0);
  char *password = utility_get_option_string_value (arg_map, LOAD_PASSWORD_S, 0);
  char *schema_file = utility_get_option_string_value (arg_map, LOAD_SCHEMA_FILE_S, 0);
  char *index_file = utility_get_option_string_value (arg_map, LOAD_INDEX_FILE_S, 0);
  char *trigger_file = utility_get_option_string_value (arg_map, LOAD_TRIGGER_FILE_S, 0);
  char *object_file = utility_get_option_string_value (arg_map, LOAD_DATA_FILE_S, 0);
  char *error_file = utility_get_option_string_value (arg_map, LOAD_ERROR_CONTROL_FILE_S, 0);
  char *table_name = utility_get_option_string_value (arg_map, LOAD_TABLE_NAME_S, 0);
  char *ignore_class_file = utility_get_option_string_value (arg_map, LOAD_IGNORE_CLASS_S, 0);
  char *schema_file_list = utility_get_option_string_value (arg_map, LOAD_SCHEMA_FILE_LIST_S, 0);
  char *repartitioning = utility_get_option_string_value (arg_map, LOAD_REPARTITIONING_S, 0);

  args->volume = volume ? volume : empty;
  args->input_file = input_file ? input_file : empty;
  args->user_name = user_name ? user_name : AU_PUBLIC_USER_NAME;
  args->password = password ? password : empty;
  args->syntax_check = utility_get_option_bool_value (arg_map, LOAD_CHECK_ONLY_S);
  args->load_only = utility_get_option_bool_value (arg_map, LOAD_LOAD_ONLY_S);
  args->estimated_size = utility_get_option_int_value (arg_map, LOAD_ESTIMATED_SIZE_S);
  args->verbose = utility_get_option_bool_value (arg_map, LOAD_VERBOSE_S);
  args->disable_statistics = utility_get_option_bool_value (arg_map, LOAD_NO_STATISTICS_S);
  args->periodic_commit = utility_get_option_int_value (arg_map, LOAD_PERIODIC_COMMIT_S);
  args->verbose_commit = args->periodic_commit > 0;
  args->cs_mode = utility_get_option_bool_value (arg_map, LOAD_CS_MODE_S);

  /* *INDENT-OFF* */
  if (args->periodic_commit == 0)
    {
      // We set the periodic commit to a default value.
      args->periodic_commit = load_args::PERIODIC_COMMIT_DEFAULT_VALUE;
    }
  /* *INDENT-ON* */
  args->no_oid_hint = utility_get_option_bool_value (arg_map, LOAD_NO_OID_S);
  args->schema_file = schema_file ? schema_file : empty;
  args->index_file = index_file ? index_file : empty;
  args->trigger_file = trigger_file ? trigger_file : empty;
  args->object_file = object_file ? object_file : empty;
  args->error_file = error_file ? error_file : empty;
  args->ignore_logging = utility_get_option_bool_value (arg_map, LOAD_IGNORE_LOGGING_S);
  args->compare_storage_order = utility_get_option_bool_value (arg_map, LOAD_COMPARE_STORAGE_ORDER_S);
  args->table_name = table_name ? table_name : empty;
  args->ignore_class_file = ignore_class_file ? ignore_class_file : empty;
  args->no_user_specified_name = utility_get_option_bool_value (arg_map, LOAD_NO_USER_SPECIFIED_NAME_S);
  args->schema_file_list = schema_file_list ? schema_file_list : empty;

  /* --repartitioning alone applies to all tables, --repartitioning=LIST to the comma separated tables of LIST */
  args->repartitioning = (repartitioning != NULL);
  args->repartition_tables.clear ();
  if (repartitioning != NULL && repartitioning[0] != '\0')
    {
      const char *start = repartitioning;
      while (true)
	{
	  const char *end = strchr (start, ',');
	  const char *last = (end != NULL) ? end : start + strlen (start);
	  while (start < last && char_isspace (*start))
	    {
	      start++;
	    }
	  while (last > start && char_isspace (last[-1]))
	    {
	      last--;
	    }
	  /* an empty name is kept so that ldr_resolve_repartition_tables () reports it */
	  args->repartition_tables.emplace_back (start, last - start);
	  if (end == NULL)
	    {
	      break;
	    }
	  start = end + 1;
	}
    }
}

#endif /* !SERVER_MODE */

/*
 * ldr_resolve_repartition_tables - check the names of --repartitioning=LIST and name them as the database does
 *    return: NO_ERROR, or ER_FAILED when a name is neither a table nor a partition name of a partitioned table
 *    args(in/out): the names of LIST in repartition_tables, which keeps the tables and moves the partition names
 *                  into repartition_partitions
 *
 * Note: A name of a table that is not a partition is a table: its rows are all loaded into it. Any other name is a
 *       partition name of the object file (<table>__p__<partition>), whose rows alone are loaded into the partitioned
 *       table it names: the name of a partition of the database, or a missing name whose longest part before a
 *       "__p__" that names a class names a partitioned table or one of its partitions. That partition may have been
 *       dropped or split, so it need not exist.
 *       A name is found as any class name of the loader is, so a name without a user is a name of the user loading.
 *       Both lists hold the names the loaders compute for the class names of the object file: the name of the class,
 *       or for a missing name, the name of the class of its table part followed by the rest of it in lower case.
 */
static int
ldr_resolve_repartition_tables (load_args & args)
{
  static const char partition_infix[] = "__p__";
  std::size_t table_count = 0;

  args.repartition_partitions.clear ();

  /* the tables are kept in front of repartition_tables, the partition names are moved out of it */
  for (std::size_t i = 0; i < args.repartition_tables.size (); i++)
    {
      const std::string name = args.repartition_tables[i];
      DB_OBJECT *class_mop = NULL;
      int partition_type = DB_NOT_PARTITIONED_CLASS;
      const char *class_name = NULL;
      bool is_resolved = false;

      er_clear ();
      if (!name.empty ())
	{
	  class_mop = db_find_class (name.c_str ());
	}

      if (class_mop != NULL)
	{
	  class_name = sm_get_ch_name (class_mop);
	  if (class_name != NULL && sm_partitioned_class_type (class_mop, &partition_type, NULL, NULL) == NO_ERROR)
	    {
	      if (partition_type == DB_PARTITION_CLASS)
		{
		  args.repartition_partitions.emplace_back (class_name);
		}
	      else
		{
		  args.repartition_tables[table_count++] = class_name;
		}
	      is_resolved = true;
	    }
	}
      else if (!name.empty ())
	{
	  /* a missing name: the longest part before a "__p__" that names a class, as the loaders find it in the
	   * lower case names of the object file */
	  std::string lower_name (intl_identifier_lower_string_size (name.c_str ()), '\0');
	  intl_identifier_lower (name.c_str (), &lower_name[0]);
	  lower_name.resize (strlen (lower_name.c_str ()));
	  const std::size_t dot = lower_name.find ('.');
	  const std::size_t name_offset = (dot != std::string::npos) ? dot + 1 : 0;

	  for (std::size_t pos = lower_name.rfind (partition_infix); pos != std::string::npos && pos > name_offset;
	       pos = lower_name.rfind (partition_infix, pos - 1))
	    {
	      er_clear ();
	      class_mop = db_find_class (lower_name.substr (0, pos).c_str ());
	      if (class_mop == NULL)
		{
		  continue;
		}

	      class_name = sm_get_ch_name (class_mop);
	      if (class_name != NULL && sm_partitioned_class_type (class_mop, &partition_type, NULL, NULL) == NO_ERROR
		  && partition_type != DB_NOT_PARTITIONED_CLASS)
		{
		  args.repartition_partitions.emplace_back (std::string (class_name) + lower_name.substr (pos));
		  is_resolved = true;
		}
	      break;
	    }
	}

      if (!is_resolved)
	{
	  /* report the error of the name itself, not of the last part of it that was found */
	  er_clear ();
	  if (!name.empty ())
	    {
	      (void) db_find_class (name.c_str ());
	    }
	  print_er_msg ();
	  PRINT_AND_LOG_ERR_MSG ("invalid '--%s' option value: %s\n", LOAD_REPARTITIONING_L, name.c_str ());
	  return ER_FAILED;
	}
    }
  args.repartition_tables.resize (table_count);

  return NO_ERROR;
}

#if defined (SERVER_MODE)
/*
 * load_tool_interrupted () - did the tool interrupt the load (its SIGINT), or hang up?
 *   return: load_interrupted
 *
 * What the signal handler did in the client: the load session is told to stop, once.
 */
static bool
load_tool_interrupted (void)
{
  bool continue_checking = true;

  /* a load whose tool is lost (its transaction was killed, it does not answer) is not interrupted by the tool:
   * it ends as the client's did when the server was gone, with the counts it has */
  if (!load_interrupted && !csql_tool_lost ()
      && logtb_is_interrupted (thread_get_thread_entry_info (), true, &continue_checking))
    {
      load_interrupted = true;
      loaddb_interrupt ();
    }
  return load_interrupted;
}

#endif /* SERVER_MODE */

static void
ldr_server_load (load_args * args, int *exit_status, bool * interrupted)
{
#if !defined (SERVER_MODE)
  register_signal_handlers ();
#endif

  int error_code = loaddb_init (*args);
  if (error_code != NO_ERROR)
    {
      print_er_msg ();
      *exit_status = 3;
      return;
    }

  int client_type = db_get_client_type ();
  int load_client_type = client_type;

  error_code = load_object_file (args, exit_status);
#if defined (SERVER_MODE)
  if (error_code == ER_INTERRUPTED && !csql_tool_lost ())
    {
      /* shortcut: an interrupt of a load whose tool still answers is taken for the tool's, as killtran's is;
       * tell them apart when the output of a killed local loaddb has to stay what it was */
      load_interrupted = true;
    }
  if (csql_tool_lost ())
    {
      loaddb_interrupt ();
      error_code = ER_INTERRUPTED;
      *exit_status = 3;
    }
#endif
  if (error_code != NO_ERROR)
    {
      loaddb_interrupt ();
#if defined (SERVER_MODE)
      if (error_code != ER_INTERRUPTED)	/* the tool's interrupt was a flag in the client, not an error */
#endif
	print_er_msg ();
      *exit_status = 3;
    }

  /* *INDENT-OFF* */
  cubload::stats last_stat;
  load_status status;
  /* *INDENT-ON* */

  do
    {
#if defined (SERVER_MODE)
      (void) load_tool_interrupted ();
#endif
      if (load_interrupted)
	{
	  *interrupted = true;
	  *exit_status = 3;
	  break;
	}

      error_code = loaddb_fetch_status (status);
      if (error_code != NO_ERROR)
	{
	  loaddb_interrupt ();
	  print_er_msg ();
	  *exit_status = 3;
	  break;
	}

      /* ADMIN_LOADDB_COMPAT_UNDER_11_2 or ADMIN_LOADDB_COMPAT_UNDER_11_4 */
      load_client_type = MAX (load_client_type, status.get_load_client_type ());

      print_stats (status.get_load_stats (), *args, exit_status);
      if (!status.get_load_stats ().empty ())
	{
	  last_stat = status.get_load_stats ().back ();
	}

      /* *INDENT-OFF* */
      std::this_thread::sleep_for (std::chrono::milliseconds (100));
      /* *INDENT-ON* */
    }
  while (!(status.is_load_completed () || status.is_load_failed ()) && *exit_status != 3);

  if (load_interrupted)
    {
      print_log_msg (1, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_SIG1));
      fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_LINE),
	       last_stat.current_line.load ());
      fprintf (stderr, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INTERRUPTED_ABORT));
    }

  if (args->syntax_check)
    {
      if (!last_stat.error_message.empty ())
	{
	  fprintf (stderr, "%s", last_stat.error_message.c_str ());
	}

      print_log_msg (1,
		     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_OBJECTS_SYNTAX_CHECKED),
		     last_stat.rows_committed, last_stat.rows_failed);
    }
  else
    {
      print_log_msg (1, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INSERT_AND_FAIL_COUNT),
		     last_stat.rows_committed, last_stat.rows_failed);
    }

  if (client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
    {
      if (load_client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4)
	{
	  if (args->verbose)
	    {
	      print_log_msg (1, "\n");
	      print_log_msg (1,
			     "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						   LOADDB_MSG_COMPAT_UNDER_11_4));
	    }
	}
      else
	{
	  assert (load_client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2);
	}
    }

  if (!load_interrupted && !status.is_load_failed () && !args->syntax_check && error_code == NO_ERROR
      && !args->disable_statistics)
    {
      // Update class statistics
      if (args->verbose)
	{
	  print_log_msg (1, "%s",
			 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_UPDATING_STATISTICS));
	}
      error_code = loaddb_update_stats (args->verbose);
      if (error_code != NO_ERROR)
	{
	  print_er_msg ();
	  *exit_status = 3;
	}
      else			// NO_ERROR
	{
	  // Fetch the latest stats.
	  error_code = loaddb_fetch_status (status);
	  if (error_code != NO_ERROR)
	    {
	      print_er_msg ();
	      *exit_status = 3;
	    }
	  else			// NO_ERROR
	    {
	      // Print these stats.
	      print_stats (status.get_load_stats (), *args, exit_status);
	    }
	}
    }

  // Destroy the session.
  error_code = loaddb_destroy ();
  if (error_code != NO_ERROR)
    {
      print_er_msg ();
      *exit_status = 3;
    }

  if (load_interrupted)
    {
      print_log_msg (1, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_LAST_COMMITTED_LINE),
		     last_stat.last_committed_line);
    }
}

#if !defined (SERVER_MODE)
static void
register_signal_handlers ()
{
  /* *INDENT-OFF* */
  static SIG_HANDLER sig_handler = [] ()
  {
    load_interrupted = true;
    loaddb_interrupt ();
  };
  /* *INDENT-ON* */

  // register handlers for SIGINT and SIGQUIT signals
  util_arm_signal_handlers (sig_handler, sig_handler);
}
#endif /* !SERVER_MODE */

static int
load_has_authorization (const std::string & class_name, DB_AUTH au_type)
{
  // au_fetch_class
  DB_OBJECT *usr = db_get_user ();
  if (au_is_dba_group_member (usr))
    {
      // return early, no need to check dba if authorized
      return NO_ERROR;
    }

  int error_code = NO_ERROR;
  DB_OBJECT *class_mop = db_find_class (class_name.c_str ());
  if (class_mop != NULL)
    {
      DB_OBJECT *owner = db_get_owner (class_mop);
      if (owner == usr)
	{
	  // return early, no need to check owner if authorized
	  return NO_ERROR;
	}
    }
  else
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  error_code = au_check_class_authorization (class_mop, au_type);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      // promote from warning to error severity
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
    }
  return error_code;
}

static int
load_object_file (load_args * args, int *exit_status)
{
  if (!args->table_name.empty ())
    {
      int error_code = load_has_authorization (args->table_name, AU_INSERT);
      // user not authorized to insert in class
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  /* *INDENT-OFF* */
  batch_handler b_handler = [&] (const batch &batch) -> int
  {
    int error_code = NO_ERROR;
    bool use_temp_batch = false;
    bool is_batch_accepted = false;
    do
      {
	load_status status;
#if defined (SERVER_MODE)
	if (load_tool_interrupted ())
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	    return ER_INTERRUPTED;
	  }
#endif
	error_code = loaddb_load_batch (batch, use_temp_batch, is_batch_accepted, status);
	if (error_code != NO_ERROR)
	  {
	    return error_code;
	  }
	use_temp_batch = true; // don't upload batch again while retrying

	print_stats (status.get_load_stats (), *args, exit_status);
      }
    while (!is_batch_accepted);

    return error_code;
  };

  class_handler c_handler = [] (const batch &batch, bool &is_ignored) -> int
  {
    std::string class_name;
    int error_code = loaddb_install_class (batch, is_ignored, class_name);

    if (error_code != NO_ERROR)
      {
	return error_code;
      }

    if (!is_ignored && !class_name.empty ())
      {
	error_code = load_has_authorization (class_name, AU_INSERT);
      }

    return error_code;
  };
  /* *INDENT-ON* */

  // here we are sure that object_file exists since it was validated by loaddb_internal function
  return split (args->periodic_commit, args->object_file, c_handler, b_handler, args->syntax_check);
}

static T_SCHEMA_FILE_LIST_INFO **
ldr_check_file_list (std::string & file_name, int &num_files, int &error_code)
{
  FILE *schema_fp;
  T_SCHEMA_FILE_LIST_INFO *schema_object_file = NULL;
  T_SCHEMA_FILE_LIST_INFO **schema_info = NULL;
  T_SCHEMA_FILE_LIST_INFO **new_schema_info = NULL;
  char buffer[PATH_MAX] = { 0, };
  std::string read_file_name = "";
  std::string schema_info_fullpath = "";
  size_t seperator_pos = 0;
#if defined(WINDOWS)
  size_t last_slash = 0;
#endif

  error_code = NO_ERROR;

  schema_fp = ldr_check_file (file_name, error_code);
  if (error_code != NO_ERROR && schema_fp == NULL)
    {
      goto error_return;
    }
  else if (schema_fp == NULL)
    {
      return NULL;
    }

  while (fgets ((char *) buffer, LINE_MAX, schema_fp) != NULL)
    {
      schema_info_fullpath = file_name;
      trim (buffer);

      if (buffer[0] == '\0')
	{
	  continue;
	}

      if (schema_info == NULL)
	{
	  schema_info = (T_SCHEMA_FILE_LIST_INFO **) malloc (sizeof (T_SCHEMA_FILE_LIST_INFO *));
	  if (schema_info == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      sizeof (T_SCHEMA_FILE_LIST_INFO *));
	      goto error_return;
	    }
	}
      else
	{
	  new_schema_info =
	    (T_SCHEMA_FILE_LIST_INFO **) realloc (schema_info, sizeof (T_SCHEMA_FILE_LIST_INFO *) * (num_files + 1));
	  if (new_schema_info == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      sizeof (T_SCHEMA_FILE_LIST_INFO *) * (num_files + 1));
	      goto error_return;
	    }

	  schema_info = new_schema_info;
	}

      schema_object_file = (T_SCHEMA_FILE_LIST_INFO *) malloc (sizeof (T_SCHEMA_FILE_LIST_INFO));
      if (schema_object_file == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (T_SCHEMA_FILE_LIST_INFO));
	  goto error_return;
	}

      schema_info[num_files] = schema_object_file;

      num_files++;

      strcpy (schema_object_file->schema_file_name, buffer);

      seperator_pos = schema_info_fullpath.find_last_of (PATH_SEPARATOR);

      if (seperator_pos == std::string::npos)
	{
	  seperator_pos = 0;
	}

#if defined(WINDOWS)
      last_slash = schema_info_fullpath.find_last_of ('/');

      if (last_slash == std::string::npos)
	{
	  last_slash = 0;
	}

      if (last_slash > seperator_pos)
	{
	  seperator_pos = last_slash;
	}
#endif

      if (seperator_pos > 0)
	{
	  schema_info_fullpath = schema_info_fullpath.substr (0, seperator_pos + 1);
	  read_file_name = schema_info_fullpath + buffer;
	}
      else
	{
	  read_file_name = buffer;
	}

      schema_object_file->schema_fp = ldr_check_file (read_file_name, error_code);
      if (error_code != NO_ERROR && schema_object_file->schema_fp == NULL)
	{
	  goto error_return;
	}
    }

  if (schema_info == NULL)
    {
      const char *msg_format =
	msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_EMPTY_SCHEMA_FILE_LIST);
      print_log_msg (1, msg_format, file_name.c_str ());
      util_log_write_errstr (msg_format, file_name.c_str ());
      goto error_return;
    }

  if (schema_fp != NULL)
    {
      fclose_and_init (schema_fp);
    }

  return schema_info;

error_return:

  if (schema_fp != NULL)
    {
      fclose_and_init (schema_fp);
    }

  ldr_free_and_fclose (schema_info, num_files);

  error_code = ER_FAILED;
  num_files = 0;
  return NULL;
}

static void
ldr_free_and_fclose (T_SCHEMA_FILE_LIST_INFO ** file_list, int num)
{
  int i;

  if (file_list != NULL)
    {
      for (i = 0; i < num; i++)
	{
	  if (file_list[i]->schema_fp != NULL)
	    {
	      fclose_and_init (file_list[i]->schema_fp);
	    }

	  if (file_list[i] != NULL)
	    {
	      free_and_init (file_list[i]);
	    }
	}
      free_and_init (file_list);
    }
}

static int
ldr_load_schema_file (FILE * schema_fp, int schema_file_start_line, load_args args, bool * trigger_skipped)
{
  const char *msg_format = NULL;
  int status = 0;
  int au_save = 0;
  int skipped_trigger_cnt = 0;

  logddl_set_loaddb_file_type (LOADDB_FILE_TYPE_SCHEMA);
  logddl_set_load_filename (args.schema_file.c_str ());
  /*
   * CUBRID 8.2 should be compatible with earlier versions of CUBRID.
   * Therefore, we do not perform user authentication when the loader
   * is executing by DBA group user.
   */
  if (au_is_dba_group_member (Au_user))
    {
      AU_SAVE_AND_DISABLE (au_save);
    }

  /* a trigger file can be loaded as a schema file as well: its triggers are skipped the same way */
  if (ldr_exec_query_from_file (args.schema_file.c_str (), schema_fp, &schema_file_start_line, &args,
				&skipped_trigger_cnt) != NO_ERROR)
    {
      print_log_msg (1, "\nError occurred during schema loading." "\nAborting current transaction...");
      msg_format = "Error occurred during schema loading." "Aborting current transaction...\n";
      util_log_write_errstr ("%s", msg_format);
      status = 3;
      print_log_msg (1, " done.\n\nRestart loaddb with '-%c %s:%d' option\n", LOAD_SCHEMA_FILE_S,
		     args.schema_file.c_str (), schema_file_start_line);
      logddl_write_end ();
      if (au_is_dba_group_member (Au_user))
	{
	  AU_RESTORE (au_save);
	}
      return status;
    }

  if (au_is_dba_group_member (Au_user))
    {
      AU_RESTORE (au_save);
    }

  print_log_msg (1, "Schema loading from %s finished.\n", args.schema_file.c_str ());
  if (ldr_report_skipped_triggers (skipped_trigger_cnt))
    {
      *trigger_skipped = true;
    }

  /* update catalog statistics */
  AU_SAVE_AND_DISABLE (au_save);
  sm_update_all_catalog_statistics (STATS_WITH_FULLSCAN);
  AU_RESTORE (au_save);

  print_log_msg (1, "Statistics for Catalog classes have been updated.\n\n");

  if (args.compare_storage_order)
    {
      if (ldr_compare_storage_order (schema_fp) != NO_ERROR)
	{
	  status = 3;
	  print_log_msg (1, "\nAborting current transaction...\n");
	  return status;
	}
    }

  db_commit_transaction ();

  logddl_write_end ();
  return status;
}

static void
ldr_print_error_msg (int line, int base_line, const char *file_name)
{
  if (line >= 0)
    {
      print_log_msg (1, "In %s line %d,\n", file_name, line + base_line);
    }
  else
    {
      print_log_msg (1, "Unknown error line in %s, \n", file_name);
    }

  print_log_msg (1, "ERROR: %s \n", db_error_string (3));
}
