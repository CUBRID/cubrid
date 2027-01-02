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
#include "dbtype.h"
#include "execute_schema.h"
#include "intl_support.h"
#include "load_object.h"
#if defined (SA_MODE)
#include "load_sa_loader.hpp"
#endif // SA_MODE
#include "network_interface_cl.h"
#include "object_primitive.h"
#include "parser.h"
#include "porting.h"
#include "schema_manager.h"
#include "schema_system_catalog_constants.h"
#include "transaction_cl.h"
#include "utility.h"
#include "authenticate.h"
#include "ddl_log.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>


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
const int LOAD_MAX_REPORTED_FK_KEYS = 10;	/* the different violating keys of a foreign key that are printed */
const int LOAD_FK_CHECK_LOCK_WAIT_MSECS = 1000;
/* how the rows that violate a foreign key are selected (ldr_make_fk_check) */
const char LOAD_FK_CHECK_SELECT[] = "SELECT /*+ RECOMPILE ORDERED USE_NL */ ";

using namespace cubload;

static FILE *loaddb_log_file;

int interrupt_query = false;
bool load_interrupted = false;

/* *INDENT-OFF* */
/* a foreign key to check once the objects are loaded */
struct ldr_fk_check
{
  std::string fk_name;
  std::string table_name;
  std::string parent_name;
  std::string columns;		/* the columns of the key */
  std::string from;		/* the FROM and WHERE clauses that give the rows without a parent */
  int n_columns;
};
/* *INDENT-ON* */

typedef struct t_schema_file_list_info T_SCHEMA_FILE_LIST_INFO;
struct t_schema_file_list_info
{
  char schema_file_name[PATH_MAX];
  FILE *schema_fp;
};

static int ldr_validate_object_file (const char *argv0, load_args * args);
static int ldr_get_start_line_no (std::string & file_name);
static void ldr_compat_call_target (DB_SESSION * session);
static FILE *ldr_check_file (std::string & file_name, int &error_code);
static int loaddb_internal (UTIL_FUNCTION_ARG * arg, int dba_mode);
static void ldr_exec_query_interrupt_handler (void);
static bool ldr_skip_failed_trigger (int *skipped_trigger_cnt, int stmt_type, int error, bool had_changes);
static bool ldr_report_skipped_triggers (int skipped_trigger_cnt);
static int ldr_exec_query_from_file (const char *file_name, FILE * input_stream, int *start_line, load_args * args,
				     int *skipped_trigger_cnt);
static int ldr_compare_attribute_with_meta (char *table_name, char *meta, DB_ATTRIBUTE * attribute,
					    bool has_external_blob_clob);
static bool ldr_has_external_blob_clob (FILE * input_stream);
static int ldr_compare_storage_order (FILE * schema_file);
static void get_loaddb_args (UTIL_ARG_MAP * arg_map, load_args * args);
/* *INDENT-OFF* */
static void print_stats (std::vector<cubload::stats> &stats, cubload::load_args &args, int *status);
/* *INDENT-ON* */

static void register_signal_handlers ();
/* *INDENT-OFF* */
static void ldr_server_load (load_args * args, int *exit_status, bool * interrupted,
			     std::vector<std::string> &loaded_classes);
static int load_has_authorization (const std::string & class_name, DB_AUTH au_type);
static int load_object_file (load_args * args, int *exit_status, std::vector<std::string> &loaded_classes);
static void ldr_append_identifier (std::string &query, const char *name);
static void ldr_append_table_name (std::string &query, const char *name);
static int ldr_find_pk_owner (MOP parent_mop, MOP &owner_mop);
static std::string ldr_make_alias (const char *base, SM_CLASS *child, SM_CLASS *parent);
static int ldr_make_fk_check (SM_CLASS *child, SM_CLASS_CONSTRAINT *fk, ldr_fk_check &check);
static int ldr_fetch_loaded_table (const load_args &args, const std::string &class_name, SM_CLASS *&class_);
static int ldr_has_fk (const load_args &args, const std::string &class_name, bool &has_fk, std::string &table_name);
static int ldr_collect_fk_checks (const load_args &args, const std::string &class_name,
				  std::vector<ldr_fk_check> &checks);
static int ldr_run_fk_check (const ldr_fk_check &check, bool &is_violated);
static int ldr_check_foreign_keys (const load_args &args, const std::vector<std::string> &loaded_classes,
				   bool &is_violated, std::vector<std::string> &unchecked_classes);
static void ldr_report_unchecked_foreign_keys (const load_args &args, const std::vector<std::string> &loaded_classes);
/* *INDENT-ON* */
static void print_er_msg ();

static T_SCHEMA_FILE_LIST_INFO **ldr_check_file_list (std::string & file_name, int &num_files, int &error_code);
static void ldr_free_and_fclose (T_SCHEMA_FILE_LIST_INFO ** file_list, int num);
static int ldr_load_schema_file (FILE * schema_fp, int schema_file_start_line, load_args args, bool * trigger_skipped);
static void ldr_print_error_msg (int line, int base_line, const char *file_name);
/* *INDENT-OFF* */
static std::string ldr_lower_name (const std::string &name);
static MOP ldr_find_table_of_partition_name (const std::string &name, std::string &rest);
/* *INDENT-ON* */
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
static int
loaddb_internal (UTIL_FUNCTION_ARG * arg, int dba_mode)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  int error = NO_ERROR;
  FILE *schema_file = NULL;
  T_SCHEMA_FILE_LIST_INFO **schema_file_list = NULL;
  FILE *index_file = NULL;
  FILE *trigger_file = NULL;
  FILE *error_file = NULL;
  FILE *object_file = NULL;

  char *passwd;
  int status = 0;
  bool trigger_skipped = false;	/* a schema file has a trigger that was not created */
#if defined (SA_MODE)
  /* to avoid compiler warning (clobbered by longjump) */
  volatile bool interrupted = false;
#else
  bool interrupted = false;
#endif
  int au_save = 0;
  extern bool obt_Enable_autoincrement;
  char log_file_name[PATH_MAX];
  const char *msg_format;
  obt_Enable_autoincrement = false;
  load_args args;
  int num_schema_file_list = 0;
  int schema_file_start_line = 1, index_file_start_line = 1, trigger_file_start_line = 1;
  /* *INDENT-OFF* */
  std::vector<std::string> loaded_classes;
  std::vector<std::string> unchecked_classes;
  /* *INDENT-ON* */
  bool fk_violated = false, fk_failed = false;

  get_loaddb_args (arg_map, &args);

  if (ldr_validate_object_file (arg->argv0, &args) != NO_ERROR)
    {
      status = 1;
      goto error_return;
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
      status = 2;
      goto error_return;
    }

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
      status = 3;
      goto error_return;
    }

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

#if defined(CS_MODE)
  if (args.load_only)
    {
      /* This is the default behavior. It is changed from the old one so we notify the user. */
      print_log_msg (1, "\n--load-only parameter is not supported on Client-Server mode. ");
      print_log_msg (1, "The default behavior of loaddb is loading without checking the file.\n");
    }
#endif

  if (db_get_client_type () == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
    {
      if (args.verbose)
	{
	  print_log_msg (1, "\n");
	  print_log_msg (1, "%s",
			 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_COMPAT_UNDER_11_2));
	}
    }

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
      ldr_sa_load (&args, &status, &interrupted, loaded_classes);
#else // !SA_MODE = CS_MODE
      ldr_server_load (&args, &status, &interrupted, loaded_classes);
#endif // !SA_MODE = CS_MODE

      if (interrupted || load_interrupted || status != 0)
	{
	  // failed
	  if (status == 0)
	    {
	      /* interrupted once all the batches were loaded */
	      status = 3;
	    }
	  if (!args.syntax_check && !args.no_fk_check)
	    {
	      ldr_report_unchecked_foreign_keys (args, loaded_classes);
	    }
	  goto error_return;
	}

      if (!args.syntax_check && !args.no_fk_check
	  && ldr_check_foreign_keys (args, loaded_classes, fk_violated, unchecked_classes) != NO_ERROR)
	{
	  /* print_er_msg () does not print a warning, such as the one for a table that was dropped after the load */
	  fprintf (stderr, "%s\n", er_msg ());
	  print_log_msg (1, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						  LOADDB_MSG_FK_NOT_CHECKED));

	  /* *INDENT-OFF* */
	  for (const std::string &class_name : unchecked_classes)
	    {
	      print_log_msg (1, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						LOADDB_MSG_FK_NOT_CHECKED_TABLE), class_name.c_str ());
	    }
	  /* *INDENT-ON* */
	  util_log_write_errstr ("%s\n", db_error_string (3));
	  /* the index and trigger files may be loaded next: do not keep the locks of the check for them. Abort only
	   * after the error is printed, as it clears the error */
	  (void) db_abort_transaction ();
	  if (interrupt_query)
	    {
	      status = 3;
	      goto error_return;
	    }
	  /* the rows are kept, so the index and trigger files are loaded as well */
	  fk_failed = true;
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

  if (trigger_skipped || fk_violated || fk_failed)
    {
      /* the other triggers, or the rows whose foreign keys are violated or not checked, are kept; the exit status tells
       * that something is wrong. Set here, as the stages after the schema overwrite the status */
      status = 3;
    }

  print_log_msg ((int) args.verbose, "%s",
		 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_CLOSING));
  (void) db_shutdown ();

  fclose_and_init (loaddb_log_file);

  logddl_destroy ();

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
  if (loaddb_log_file != NULL)
    {
      fclose_and_init (loaddb_log_file);
    }
  if (schema_file_list != NULL)
    {
      ldr_free_and_fclose (schema_file_list, num_schema_file_list);
    }

  logddl_destroy ();
  db_shutdown ();
  return status;
}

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
static void
ldr_exec_query_interrupt_handler (void)
{
  interrupt_query = true;

  log_set_interrupt (true);
}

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

  util_arm_signal_handlers (&ldr_exec_query_interrupt_handler, &ldr_exec_query_interrupt_handler);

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
  args->no_fk_check = utility_get_option_bool_value (arg_map, LOAD_NO_FK_CHECK_S);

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

/* *INDENT-OFF* */
/*
 * ldr_lower_name - the name in lower case, as the database stores it
 *    return: the name in lower case, which can be longer or shorter than the name
 *    name(in): a class name
 */
static std::string
ldr_lower_name (const std::string &name)
{
  std::string lower_name (intl_identifier_lower_string_size (name.c_str ()) + 1, '\0');
  intl_identifier_lower (name.c_str (), &lower_name[0]);
  lower_name.resize (strlen (lower_name.c_str ()));
  return lower_name;
}

/*
 * ldr_find_table_of_partition_name - find the class of the table part of a missing class name
 *    return: the class of the longest part before a "__p__" that names a class, as the loaders find it in the lower
 *            case names of the object file, or NULL
 *    name(in): a class name that the database does not have
 *    rest(out): what follows that part in the name, in lower case
 */
static MOP
ldr_find_table_of_partition_name (const std::string &name, std::string &rest)
{
  static const char partition_infix[] = "__p__";
  const std::string lower_name = ldr_lower_name (name);
  const std::size_t dot = lower_name.find ('.');
  const std::size_t name_offset = (dot != std::string::npos) ? dot + 1 : 0;

  for (std::size_t pos = lower_name.rfind (partition_infix); pos != std::string::npos && pos > name_offset;
       pos = lower_name.rfind (partition_infix, pos - 1))
    {
      er_clear ();
      MOP class_mop = db_find_class (lower_name.substr (0, pos).c_str ());
      if (class_mop != NULL)
	{
	  rest = lower_name.substr (pos);
	  return class_mop;
	}
    }

  return NULL;
}
/* *INDENT-ON* */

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
	  std::string rest;
	  class_mop = ldr_find_table_of_partition_name (name, rest);
	  class_name = (class_mop != NULL) ? sm_get_ch_name (class_mop) : NULL;
	  if (class_name != NULL && sm_partitioned_class_type (class_mop, &partition_type, NULL, NULL) == NO_ERROR
	      && partition_type != DB_NOT_PARTITIONED_CLASS)
	    {
	      args.repartition_partitions.emplace_back (std::string (class_name) + rest);
	      is_resolved = true;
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

/* *INDENT-OFF* */
static void
ldr_server_load (load_args * args, int *exit_status, bool * interrupted, std::vector<std::string> &loaded_classes)
/* *INDENT-ON* */

{
  register_signal_handlers ();

  int error_code = loaddb_init (*args);
  if (error_code != NO_ERROR)
    {
      print_er_msg ();
      *exit_status = 3;
      return;
    }

  int client_type = db_get_client_type ();
  int load_client_type = client_type;

  error_code = load_object_file (args, exit_status, loaded_classes);
  if (error_code != NO_ERROR)
    {
      loaddb_interrupt ();
      print_er_msg ();
      *exit_status = 3;
    }

  /* *INDENT-OFF* */
  cubload::stats last_stat;
  load_status status;
  /* *INDENT-ON* */

  do
    {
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

/* *INDENT-OFF* */
static int
load_object_file (load_args * args, int *exit_status, std::vector<std::string> &loaded_classes)
/* *INDENT-ON* */

{
  if (!args->table_name.empty ())
    {
      int error_code = load_has_authorization (args->table_name, AU_INSERT);
      // user not authorized to insert in class
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      /* *INDENT-OFF* */
      auto is_table = [args] (const std::string &ignored)
      {
	return intl_identifier_casecmp (ignored.c_str (), args->table_name.c_str ()) == 0;
      };
      /* *INDENT-ON* */
      if (std::none_of (args->ignore_classes.begin (), args->ignore_classes.end (), is_table))
	{
	  loaded_classes.push_back (args->table_name);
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

  class_handler c_handler = [&loaded_classes] (const batch &batch, bool &is_ignored) -> int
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
	loaded_classes.push_back (class_name);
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

/* *INDENT-OFF* */
/*
 * ldr_append_identifier - append a name to a query as an identifier
 *    query(in/out):
 *    name(in): the name of a column or an index, which may have a dot in it
 */
static void
ldr_append_identifier (std::string &query, const char *name)
{
  query.append ("[").append (name).append ("]");
}

/*
 * ldr_append_table_name - append a class name to a query
 *    query(in/out):
 *    name(in): a class name with its owner (owner.class)
 */
static void
ldr_append_table_name (std::string &query, const char *name)
{
  const char *dot = strchr (name, '.');

  if (dot != NULL)
    {
      query.append ("[").append (name, dot - name).append ("].");
      name = dot + 1;
    }
  ldr_append_identifier (query, name);
}

/*
 * ldr_make_alias - make a table alias that is not the name of a column
 *    return: the alias
 *    base(in): the alias to begin with
 *    child(in): the class with the foreign key
 *    parent(in): the class with the primary key
 *
 * Note: in the subquery, alias.column is taken as a path expression when the parent has a column with the name of the
 *       alias.
 */
static std::string
ldr_make_alias (const char *base, SM_CLASS *child, SM_CLASS *parent)
{
  std::string alias (base);

  while (classobj_find_attribute (child, alias.c_str (), 0) != NULL
	 || classobj_find_attribute (parent, alias.c_str (), 0) != NULL)
    {
      alias += "_";
    }
  return alias;
}

/*
 * ldr_find_pk_owner - find the class whose hierarchy shares the primary key index of a class
 *    return: error code
 *    parent_mop(in): the class a foreign key refers to
 *    owner_mop(out): the topmost superclass that has the same primary key index, or parent_mop
 *
 * Note: a class inherits the primary key of its superclass together with the index, so an INSERT finds the key of a row
 *       of any class of that hierarchy. A partition has an index of its own.
 */
static int
ldr_find_pk_owner (MOP parent_mop, MOP &owner_mop)
{
  bool is_found = true;

  owner_mop = parent_mop;
  while (is_found)
    {
      SM_CLASS *class_ = NULL;
      int error = au_fetch_class_force (owner_mop, &class_, AU_FETCH_READ);
      if (error != NO_ERROR)
	{
	  return error;
	}

      SM_CLASS_CONSTRAINT *pk = classobj_find_cons_primary_key (class_->constraints);
      if (pk == NULL)
	{
	  break;
	}
      const BTID pk_btid = pk->index_btid;

      is_found = false;
      for (DB_OBJLIST *super = class_->inheritance; super != NULL && !is_found; super = super->next)
	{
	  SM_CLASS *super_class = NULL;
	  error = au_fetch_class_force (super->op, &super_class, AU_FETCH_READ);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  pk = classobj_find_cons_primary_key (super_class->constraints);
	  if (pk != NULL && BTID_IS_EQUAL (&pk->index_btid, &pk_btid))
	    {
	      owner_mop = super->op;
	      is_found = true;
	    }
	}
    }

  return NO_ERROR;
}

/*
 * ldr_make_fk_check - make the query that finds the rows of a table that violate a foreign key
 *    return: error code
 *    child(in): the table
 *    fk(in): a foreign key of the table
 *    check(out):
 *
 * Note: the query accepts what the check of an INSERT accepts (locator_check_foreign_key): a key with a NULL column,
 *       and a key of any class that shares the primary key index. The index is forced, so that a parent without
 *       statistics is not scanned once for each row. The subquery becomes the inner of a nested loop anti join, which
 *       reads only one partition of a partitioned parent for each row when the partitioning key is an integer or a
 *       date column; a subquery left as it is reads all of them.
 */
static int
ldr_make_fk_check (SM_CLASS *child, SM_CLASS_CONSTRAINT *fk, ldr_fk_check &check)
{
  MOP parent_mop = ws_mop (&fk->fk_info->ref_class_oid, sm_Root_class_mop);
  if (parent_mop == NULL)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }

  const char *parent_name = sm_get_ch_name (parent_mop);
  if (parent_name == NULL)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }

  check.fk_name = fk->name;
  check.table_name = sm_ch_name ((MOBJ) child);
  check.parent_name = parent_name;
  check.n_columns = 0;

  MOP owner_mop = NULL;
  int error = ldr_find_pk_owner (parent_mop, owner_mop);
  if (error != NO_ERROR)
    {
      return error;
    }

  SM_CLASS *owner = NULL;
  error = au_fetch_class_force (owner_mop, &owner, AU_FETCH_READ);
  if (error != NO_ERROR)
    {
      return error;
    }
  SM_CLASS_CONSTRAINT *pk = classobj_find_cons_primary_key (owner->constraints);
  if (pk == NULL)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  const std::string child_alias = ldr_make_alias ("c", child, owner);
  const std::string parent_alias = ldr_make_alias ("p", child, owner);
  std::string not_null, matched;
  for (int i = 0; fk->attributes[i] != NULL && pk->attributes[i] != NULL; i++)
    {
      std::string column = child_alias + ".";
      ldr_append_identifier (column, fk->attributes[i]->header.name);

      check.columns.append (i > 0 ? ", " : "").append (column);
      not_null.append (column).append (" IS NOT NULL AND ");
      std::string pk_column = parent_alias + ".";
      ldr_append_identifier (pk_column, pk->attributes[i]->header.name);
      matched.append (i > 0 ? " AND " : "");
      if (fk->attributes[i]->type->id == DB_TYPE_ENUMERATION
	  && !tp_domain_match (fk->attributes[i]->domain, pk->attributes[i]->domain, TP_EXACT_MATCH))
	{
	  /* the elements differ: SQL would compare their names, while the index compares their positions */
	  matched.append ("CAST(" + pk_column + " AS INTEGER) = CAST(" + column + " AS INTEGER)");
	}
      else
	{
	  matched.append (pk_column + " = " + column);
	}
      check.n_columns++;
    }

  check.from = " FROM ";
  ldr_append_table_name (check.from, check.table_name.c_str ());
  check.from += " " + child_alias + " WHERE " + not_null + "NOT EXISTS (SELECT 1 FROM ALL ";
  ldr_append_table_name (check.from, sm_ch_name ((MOBJ) owner));
  check.from += " " + parent_alias + " FORCE INDEX (";
  ldr_append_identifier (check.from, pk->name);
  check.from += ") WHERE " + matched + ")";

  return NO_ERROR;
}

/*
 * ldr_fetch_loaded_table - fetch the table of a loaded class
 *    return: error code, ER_LC_UNKNOWN_CLASSNAME when the database has no such class
 *    args(in):
 *    class_name(in): the name of the class
 *    class_(out): the class, or its whole table when it is a partition
 */
static int
ldr_fetch_loaded_table (const load_args &args, const std::string &class_name, SM_CLASS *&class_)
{
  /* A failed load may leave a name that it refused, and the schema manager expects the names it gets to be valid. The
   * load looks at the length of the name in lower case, so look at that name and search for it. */
  const std::string name = ldr_lower_name (class_name);
  const std::size_t dot = name.find ('.');
  const std::size_t name_offset = (dot != std::string::npos) ? dot + 1 : 0;
  if (name_offset > DB_MAX_USER_LENGTH || name.length () - name_offset >= DB_MAX_CLASS_LENGTH
      || name.find ('.', name_offset) != std::string::npos)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LC_UNKNOWN_CLASSNAME, 1, class_name.c_str ());
      return ER_LC_UNKNOWN_CLASSNAME;
    }

  MOP class_mop = db_find_class (name.c_str ());
  if (class_mop == NULL && args.repartitioning && er_errid () == ER_LC_UNKNOWN_CLASSNAME)
    {
      /* the name of --table is that of a partition the database no longer has */
      std::string rest;
      class_mop = ldr_find_table_of_partition_name (name, rest);
    }
  if (class_mop == NULL)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }

  MOP root_mop = NULL;
  int error = do_get_partition_parent (class_mop, &root_mop);
  if (error != NO_ERROR)
    {
      return error;
    }

  return au_fetch_class_force (root_mop != NULL ? root_mop : class_mop, &class_, AU_FETCH_READ);
}

/*
 * ldr_has_fk - tell whether a loaded class has a foreign key
 *    return: error code when the class could not be looked at, as of ldr_fetch_loaded_table ()
 *    args(in):
 *    class_name(in): the name of the class
 *    has_fk(out): false on an error
 *    table_name(out): the name of the table, or of the whole table of a partition. class_name on an error
 */
static int
ldr_has_fk (const load_args &args, const std::string &class_name, bool &has_fk, std::string &table_name)
{
  has_fk = false;
  table_name = class_name;

  SM_CLASS *class_ = NULL;
  const int error = ldr_fetch_loaded_table (args, class_name, class_);
  if (error != NO_ERROR)
    {
      return error;
    }
  table_name = sm_ch_name ((MOBJ) class_);

  for (SM_CLASS_CONSTRAINT *cons = class_->constraints; cons != NULL && !has_fk; cons = cons->next)
    {
      has_fk = (cons->type == SM_CONSTRAINT_FOREIGN_KEY);
    }

  return NO_ERROR;
}

/*
 * ldr_collect_fk_checks - make the checks of the foreign keys of a loaded class
 *    return: error code
 *    args(in):
 *    class_name(in): the name of the class
 *    checks(out):
 *
 * Note: a partition is checked as its whole table.
 */
static int
ldr_collect_fk_checks (const load_args &args, const std::string &class_name, std::vector<ldr_fk_check> &checks)
{
  SM_CLASS *class_ = NULL;
  int error = ldr_fetch_loaded_table (args, class_name, class_);
  if (error != NO_ERROR)
    {
      return error;
    }

  for (SM_CLASS_CONSTRAINT *cons = class_->constraints; cons != NULL; cons = cons->next)
    {
      if (cons->type != SM_CONSTRAINT_FOREIGN_KEY)
	{
	  continue;
	}
      ldr_fk_check check;
      error = ldr_make_fk_check (class_, cons, check);
      if (error != NO_ERROR)
	{
	  return error;
	}
      checks.push_back (check);
    }

  return NO_ERROR;
}

/*
 * ldr_run_fk_check - find and report the rows that violate a foreign key
 *    return: error code
 *    check(in):
 *    is_violated(in/out): set when there is such a row
 */
static int
ldr_run_fk_check (const ldr_fk_check &check, bool &is_violated)
{
  DB_QUERY_RESULT *result = NULL;
  DB_VALUE value;
  int64_t n_rows = 0;

  db_make_null (&value);

  std::string query = std::string (LOAD_FK_CHECK_SELECT) + "COUNT(*)" + check.from;
  int error = db_execute_internal_query (query.c_str (), NULL, 0, &result);
  if (error < 0)
    {
      return error;
    }
  error = db_query_first_tuple (result);
  if (error == DB_CURSOR_SUCCESS)
    {
      error = db_query_get_tuple_value (result, 0, &value);
    }
  if (error == NO_ERROR)
    {
      n_rows = (DB_VALUE_TYPE (&value) == DB_TYPE_BIGINT) ? db_get_bigint (&value) : db_get_int (&value);
    }
  (void) db_query_end (result);
  if (error != NO_ERROR || n_rows == 0)
    {
      return error;
    }

  /* The check runs with the authorization disabled, but the keys of rows the user may not read are not shown. Look at
   * the authorization only now: it may read the catalog, and the query above would use the snapshot of that read, which
   * can be older than the lock the query waited for. */
  int au_save = 0;
  AU_SAVE_AND_ENABLE (au_save);
  error = load_has_authorization (check.table_name, AU_SELECT);
  AU_RESTORE (au_save);
  const bool is_key_shown = (error == NO_ERROR);
  if (error == ER_AU_SELECT_FAILURE || error == ER_AU_AUTHORIZATION_FAILURE)
    {
      er_clear ();
    }
  else if (error != NO_ERROR)
    {
      return error;
    }

  /* get the keys before anything is printed: the caller runs the check again when a lock wait times out */
  std::vector<std::string> keys;
  int64_t n_rows_of_keys = 0;	/* the rows that have one of the keys */
  if (is_key_shown)
    {
      query = LOAD_FK_CHECK_SELECT + check.columns + ", COUNT(*)" + check.from + " GROUP BY " + check.columns
	      + " ORDER BY " + check.columns + " LIMIT " + std::to_string (LOAD_MAX_REPORTED_FK_KEYS);
      error = db_execute_internal_query (query.c_str (), NULL, 0, &result);
      if (error < 0)
	{
	  return error;
	}

      for (error = db_query_first_tuple (result); error == DB_CURSOR_SUCCESS; error = db_query_next_tuple (result))
	{
	  std::string key;
	  for (int i = 0; i < check.n_columns && error == NO_ERROR; i++)
	    {
	      error = db_query_get_tuple_value (result, i, &value);
	      if (error == NO_ERROR)
		{
		  char *printed = pr_valstring (&value);
		  key.append (i > 0 ? ", " : "").append (printed != NULL ? printed : "unknown value");
		  if (printed != NULL)
		    {
		      db_private_free (NULL, printed);
		    }
		  pr_clear_value (&value);
		}
	    }
	  if (error == NO_ERROR)
	    {
	      error = db_query_get_tuple_value (result, check.n_columns, &value);
	    }
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	  keys.push_back (key);
	  n_rows_of_keys += (DB_VALUE_TYPE (&value) == DB_TYPE_BIGINT) ? db_get_bigint (&value) : db_get_int (&value);
	}
      (void) db_query_end (result);
      if (error < 0)
	{
	  return error;
	}
    }

  const char *msg_format = msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_FK_VIOLATED);
  print_log_msg (1, msg_format, check.fk_name.c_str (), check.table_name.c_str (), (long long) n_rows,
		 check.parent_name.c_str ());
  util_log_write_errstr (msg_format, check.fk_name.c_str (), check.table_name.c_str (), (long long) n_rows,
			 check.parent_name.c_str ());
  is_violated = true;

  for (const std::string &key : keys)
    {
      print_log_msg (1, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_FK_VIOLATING_KEY),
		     key.c_str ());
    }
  if (!keys.empty () && n_rows > n_rows_of_keys)
    {
      print_log_msg (1, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_FK_MORE_ROWS),
		     (long long) (n_rows - n_rows_of_keys));
    }

  return NO_ERROR;
}

/*
 * ldr_check_foreign_keys - check the foreign keys of the loaded classes, which the load itself does not
 *    return: error code when the check could not be done
 *    args(in):
 *    loaded_classes(in): the names of the classes, which may repeat
 *    is_violated(out): set when a foreign key is violated and its error is not ignored by the error control file
 *    unchecked_classes(out): on an error, the tables whose check did not finish
 *
 * Note: on an error, the caller must abort the transaction once it has printed the error.
 *
 * Note: the optimizer takes a declared foreign key as true and drops the join to the parent, so a row without a parent
 *       makes query results wrong. The rows are committed by now and are kept. The whole table is checked, as nothing
 *       tells the rows of this load from the others.
 */
static int
ldr_check_foreign_keys (const load_args &args, const std::vector<std::string> &loaded_classes, bool &is_violated,
			std::vector<std::string> &unchecked_classes)
{
  std::vector<std::pair<std::string, std::string>> checked;	/* table and foreign key */
  int au_save = 0;
  int error = NO_ERROR;

  /* the handlers of the load do not stop a query. Do not clear interrupt_query: an interrupt that came between the
   * schema file and the handlers of the load has set it */
  util_arm_signal_handlers (&ldr_exec_query_interrupt_handler, &ldr_exec_query_interrupt_handler);
  if (load_interrupted)
    {
      /* interrupted after the caller looked at it */
      interrupt_query = true;
    }

  AU_SAVE_AND_DISABLE (au_save);

  /* Another loaddb may hold the BU lock of one table of a check and wait for the other. Do not keep a lock while
   * waiting for long: give up, abort and try again, so that the other loaddb goes on. The tries for
   * one foreign key end once their lock waits that timed out add up to lock_timeout; a negative one means no limit. */
  const int max_wait_msecs = TM_TRAN_WAIT_MSECS ();
  const auto set_wait = [max_wait_msecs] (int waited_msecs)
  {
    const int wait_msecs = (max_wait_msecs < 0) ? LOAD_FK_CHECK_LOCK_WAIT_MSECS
			   : std::min (LOAD_FK_CHECK_LOCK_WAIT_MSECS, max_wait_msecs - waited_msecs);
    (void) tran_reset_wait_times (wait_msecs);
    return wait_msecs;
  };
  (void) set_wait (0);

  /* The transaction still has the BU locks of the load. When there is something to check, give them back: two loaddb
   * that load the parent of each other would wait forever. Otherwise keep them for the index file, so that no other
   * transaction changes the tables between the load and the indexes. A class that cannot be looked at now counts as one
   * to check: the check below looks at it again, and waits for its lock or returns the error. */
  std::vector<std::string> fk_classes;	/* each once, an unknown one as the data file names it */
  for (std::size_t i = 0; i < loaded_classes.size (); i++)
    {
      if (std::find (loaded_classes.begin (), loaded_classes.begin () + i, loaded_classes[i])
	  != loaded_classes.begin () + i)
	{
	  continue;
	}

      bool has_fk = false;
      std::string table_name;
      const bool is_unknown = (ldr_has_fk (args, loaded_classes[i], has_fk, table_name) != NO_ERROR);
      if (is_unknown)
	{
	  er_clear ();
	}
      if ((has_fk || is_unknown)
	  && std::find (fk_classes.begin (), fk_classes.end (), table_name) == fk_classes.end ())
	{
	  fk_classes.push_back (table_name);
	}
    }
  if (!fk_classes.empty ())
    {
      error = db_commit_transaction ();
    }

  bool has_violation = false;
  bool is_started = false;
  bool is_waiting = false;
  int waited_msecs = 0;		/* the waits that timed out for the current foreign key */
  std::size_t i = 0;
  while (i < fk_classes.size () && error == NO_ERROR && !interrupt_query)
    {
      /* The locks are given back after each foreign key, and the schema may change then: make the checks of the class
       * again and run the first one that is not done, in one transaction. */
      const int wait_msecs = set_wait (waited_msecs);
      std::vector<ldr_fk_check> checks;
      error = ldr_collect_fk_checks (args, fk_classes[i], checks);

      std::size_t next = 0;
      while (next < checks.size ()
	     && std::find (checked.begin (), checked.end (),
			   std::make_pair (checks[next].table_name, checks[next].fk_name)) != checked.end ())
	{
	  next++;
	}
      const bool is_found = (error == NO_ERROR && next < checks.size ());
      if (is_found)
	{
	  if (!is_started)
	    {
	      print_log_msg ((int) args.verbose, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
									LOADDB_MSG_CHECKING_FOREIGN_KEYS));
	      is_started = true;
	    }
	  error = ldr_run_fk_check (checks[next], has_violation);
	}

      if (ER_IS_LOCK_TIMEOUT_ERROR (error) || error == ER_LK_PAGE_TIMEOUT)
	{
	  if (error == ER_LK_OBJECT_TIMEOUT_SIMPLE_MSG || error == ER_LK_OBJECT_TIMEOUT_CLASS_MSG
	      || error == ER_LK_OBJECT_TIMEOUT_CLASSOF_MSG || error == ER_LK_PAGE_TIMEOUT)
	    {
	      /* the others are errors of a deadlock victim, which did not wait to the end */
	      waited_msecs += wait_msecs;
	    }
	  if (max_wait_msecs >= 0 && waited_msecs >= max_wait_msecs)
	    {
	      /* the caller prints the error */
	      break;
	    }
	  if (!is_waiting)
	    {
	      print_log_msg (1, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_FK_WAITING),
			     fk_classes[i].c_str ());
	      is_waiting = true;
	    }
	  er_clear ();
	  error = db_abort_transaction ();
	}
      else if (error == NO_ERROR)
	{
	  error = db_commit_transaction ();
	  is_waiting = false;
	  waited_msecs = 0;
	  if (is_found)
	    {
	      checked.emplace_back (checks[next].table_name, checks[next].fk_name);
	    }
	  if (next + 1 >= checks.size ())
	    {
	      /* that was the last one of the class */
	      i++;
	    }
	}
    }
  if (error == NO_ERROR && interrupt_query)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      error = ER_INTERRUPTED;
    }
  if (error != NO_ERROR)
    {
      unchecked_classes.assign (fk_classes.begin () + i, fk_classes.end ());
    }
  (void) tran_reset_wait_times (max_wait_msecs);

  AU_RESTORE (au_save);

  if (std::find (args.m_ignored_errors.begin (), args.m_ignored_errors.end (), ER_FK_INVALID)
      == args.m_ignored_errors.end ())
    {
      is_violated = has_violation;
    }

  return error;
}

/*
 * ldr_report_unchecked_foreign_keys - tell that a failed or interrupted load leaves its foreign keys unchecked
 *    args(in):
 *    loaded_classes(in): the names of the classes, which may repeat
 */
static void
ldr_report_unchecked_foreign_keys (const load_args &args, const std::vector<std::string> &loaded_classes)
{
  int au_save = 0;

  /* the load has failed already: do not wait for long behind a transaction that changes the schema of a table */
  const int old_wait_msecs = tran_reset_wait_times (LOAD_FK_CHECK_LOCK_WAIT_MSECS);
  AU_SAVE_AND_DISABLE (au_save);
  bool is_unchecked = false;
  for (std::size_t i = 0; i < loaded_classes.size () && !is_unchecked; i++)
    {
      std::string table_name;
      const int error = ldr_has_fk (args, loaded_classes[i], is_unchecked, table_name);
      if (error != NO_ERROR)
	{
	  /* The load may have failed because the database has no such class. On another error, such as a lock that was
	   * not given in time, the class may have foreign keys that were not seen. */
	  is_unchecked = (error != ER_LC_UNKNOWN_CLASSNAME);
	  er_clear ();
	}
    }
  AU_RESTORE (au_save);
  (void) tran_reset_wait_times (old_wait_msecs);

  if (is_unchecked)
    {
      print_log_msg (1, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_FK_NOT_CHECKED));
    }
}
/* *INDENT-ON* */
