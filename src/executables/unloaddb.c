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
 * unloaddb.c - emits database object definitions in object loader format
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#if !defined (WINDOWS)
#include <sys/time.h>
#endif

#include "porting.h"
#include "authenticate.h"
#include "db.h"
#include "extract_schema.hpp"
#include "message_catalog.h"
#include "environment_variable.h"
#include "printer.hpp"
#include "schema_manager.h"
#include "locator_cl.h"
#include "unloaddb.h"
#include "utility.h"
#include "util_func.h"
#if defined (WINDOWS)
#include <thread>
#else
#include "resources.hpp"
#endif

#include "unload_object_file.h"
#if defined (SA_MODE)
#include "cas_protocol.h"
#include "csql.h"
#include "csql_wire.h"
#include <string>
#endif
#if defined (SERVER_MODE)
#include "cas_protocol.h"
#define UTIL_SERVER_TOOL_CONSOLE
#include "utility.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"
#endif

/* what a thin command tool's request says with its first integer */
#define UNLD_REQ_INCLUDE_REFERENCE	0x0001
#define UNLD_REQ_INPUT_CLASS_ONLY	0x0002
#define UNLD_REQ_DATAFILE_PER_CLASS	0x0004
#define UNLD_REQ_SCHEMA_ONLY		0x0008
#define UNLD_REQ_DATA_ONLY		0x0010
#define UNLD_REQ_LATEST_IMAGE		0x0020
#define UNLD_REQ_VERBOSE		0x0040
#define UNLD_REQ_KEEP_STORAGE_ORDER	0x0080
#define UNLD_REQ_SPLIT_SCHEMA_FILES	0x0100
#define UNLD_REQ_AS_DBA			0x0200
#define UNLD_REQ_ENHANCED_ESTIMATES	0x0400
#define UNLD_REQ_HAS_INPUT_FILE		0x0800
#define UNLD_REQ_HAS_OUTPUT_PATH	0x1000
#define UNLD_REQ_HAS_HASH_FILE		0x2000
#define UNLD_REQ_THREAD_COUNT_AUTO	0x4000	/* the tool set the thread count: -t was not given */
#define UNLD_REQ_NAMES			6	/* the names of the request's second string, a line each */




UNLD_VAR (char *database_name = NULL);
UNLD_VAR (const char *output_dirname = NULL);
UNLD_VAR (char *input_filename = NULL);
UNLD_VAR (FILE * output_file = NULL);

#define DFLT_PRE_ALLOC_VARCHAR_SIZE (1024)	// 1024 characters
#define MAX_PRE_ALLOC_VARCHAR_SIZE  (DB_MAX_VARCHAR_PRECISION)
#define DFLT_REQ_DATASIZE           (30)	// 30 page size
#define MAX_REQ_DATA_PAGES          (1024)	//
#define MAX_THREAD_COUNT            (127)
#define MAX_AUTO_THREAD_COUNT       (16)	/* the most -t not given takes, see unload_auto_thread_count () */

UNLD_VAR (int g_pre_alloc_varchar_size = DFLT_PRE_ALLOC_VARCHAR_SIZE);
UNLD_VAR (int g_request_pages = DFLT_REQ_DATASIZE);
UNLD_VAR (int g_read_ahead_sectors = LC_FETCH_READ_AHEAD_MAX_SECTORS);
UNLD_VAR (int g_fetcher_count = 0);
UNLD_VAR (bool g_thread_count_auto = false);

UNLD_VAR (int page_size = 4096);
UNLD_VAR (int cached_pages = 100);
UNLD_VAR (int64_t est_size = 0);
UNLD_VAR (char *hash_filename = NULL);
UNLD_VAR (int debug_flag = 0);
UNLD_VAR (bool verbose_flag = false);
UNLD_VAR (bool latest_image_flag = false);
UNLD_VAR (bool include_references = false);

UNLD_VAR (bool required_class_only = false);
UNLD_VAR (bool datafile_per_class = false);
UNLD_VAR (bool split_schema_files = false);
UNLD_VAR (bool is_as_dba = false);
UNLD_VAR (LIST_MOPS * class_table = NULL);
UNLD_VAR (DB_OBJECT ** req_class_table = NULL);

UNLD_VAR (char *output_prefix = NULL);
UNLD_VAR (bool ignore_err_flag = false);

UNLD_VAR (int g_data_format = (int) OBJECT_FORMAT_TEXT);	/* 0: plain text, 1: pure binary, 2: compressed */
#if defined (SERVER_MODE)
UNLD_RUN_TLS unld_main_vars *unld_Main = NULL;
#endif

/*
 * unload_usage() - print an usage of the unload-utility
 *   return: void
 */
static void
unload_usage (const char *argv0)
{
  const char *exec_name;

  exec_name = basename ((char *) argv0);
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, 60), exec_name);
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
}

/*
 * unload_auto_thread_count () - the -t of an unloaddb not given one
 *   return: MIN (MAX (cpus - CEIL (cpus / 10), 1), MAX_AUTO_THREAD_COUNT)
 *   ncpus(out): cpus, the logical CPUs this process may use (its affinity, the online CPUs and the cgroup quota)
 *
 * Note: a tenth of the CPUs, rounded up, is left for the other processes. Nothing is left for the work of this
 *	 unload beside the extractor threads (the writer thread, and the main thread fetching with the server worker
 *	 that serves it): with the server and unloaddb on the same CPUs, -t of the CPUs was the fastest.
 */
static int
unload_auto_thread_count (int *ncpus)
{
  int cpus, nthreads;

#if defined (WINDOWS)
  cpus = (int) std::thread::hardware_concurrency ();
#else
  cpus = (int) os::resources::cpu::effective ().adjusted_max;
#endif
  if (cpus <= 0)
    {
      cpus = 1;
    }
  *ncpus = cpus;

  nthreads = cpus - (cpus + 9) / 10;
  nthreads = MAX (nthreads, 1);

  return MIN (nthreads, MAX_AUTO_THREAD_COUNT);
}

/*
 * unloaddb - main function
 *    return: 0 if successful, non zero if error.
 *    argc(in): number of command line arguments
 *    argv(in): array containing command line arguments
 */
static int unloaddb_extract (extract_context & unload_context, const char *exec_name, char *user, bool do_schema,
			     bool do_objects, EMIT_STORAGE_ORDER order, int thread_count, int sampling_records,
			     bool enhanced_estimates, int data_format, bool * gave_up);
#if defined (SA_MODE)
static int unloaddb_thin (const char *exec_name, const char *user, const char *password, int flags,
			  int sampling_records, int data_format, int thread_count);
#endif

#if !defined (SERVER_MODE)
int
unloaddb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  const char *exec_name = arg->command_name;
  char er_msg_file[PATH_MAX];
  int error;
  int status = 1;
  int i;
  char *user, *password;
  bool gave_up = false;
  EMIT_STORAGE_ORDER order;
  extract_context unload_context;

  bool do_objects = false;
  bool do_schema = false;
  bool is_main_process = true;
  bool enhanced_estimates = false;
  int thread_count = 1;
  int sampling_records = -1;
  int data_format = (int) OBJECT_FORMAT_TEXT;

  db_set_use_utility_thread (true);

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      unload_usage (arg->argv0);
      return -1;
    }

  input_filename = utility_get_option_string_value (arg_map, UNLOAD_INPUT_CLASS_FILE_S, 0);
  include_references = utility_get_option_bool_value (arg_map, UNLOAD_INCLUDE_REFERENCE_S);
  required_class_only = utility_get_option_bool_value (arg_map, UNLOAD_INPUT_CLASS_ONLY_S);
  datafile_per_class = utility_get_option_bool_value (arg_map, UNLOAD_DATAFILE_PER_CLASS_S);
  est_size = utility_get_option_int_value (arg_map, UNLOAD_ESTIMATED_SIZE_S);
  cached_pages = utility_get_option_int_value (arg_map, UNLOAD_CACHED_PAGES_S);
  output_dirname = utility_get_option_string_value (arg_map, UNLOAD_OUTPUT_PATH_S, 0);
  do_schema = utility_get_option_bool_value (arg_map, UNLOAD_SCHEMA_ONLY_S);
  do_objects = utility_get_option_bool_value (arg_map, UNLOAD_DATA_ONLY_S);
  latest_image_flag = utility_get_option_bool_value (arg_map, UNLOAD_LATEST_IMAGE_S);
  output_prefix = utility_get_option_string_value (arg_map, UNLOAD_OUTPUT_PREFIX_S, 0);
  hash_filename = utility_get_option_string_value (arg_map, UNLOAD_HASH_FILE_S, 0);
  verbose_flag = utility_get_option_bool_value (arg_map, UNLOAD_VERBOSE_S);
  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  user = utility_get_option_string_value (arg_map, UNLOAD_USER_S, 0);
  password = utility_get_option_string_value (arg_map, UNLOAD_PASSWORD_S, 0);
  if (utility_get_option_bool_value (arg_map, UNLOAD_KEEP_STORAGE_ORDER_S))
    {
      order = FOLLOW_STORAGE_ORDER;
    }
  else
    {
      order = FOLLOW_ATTRIBUTE_ORDER;
    }

  split_schema_files = utility_get_option_string_value (arg_map, UNLOAD_SPLIT_SCHEMA_FILES_S, 0);
  is_as_dba = utility_get_option_string_value (arg_map, UNLOAD_AS_DBA_S, 0);

  g_pre_alloc_varchar_size = utility_get_option_int_value (arg_map, UNLOAD_STRING_BUFFER_SIZE_S);
  if (g_pre_alloc_varchar_size < 0 || g_pre_alloc_varchar_size > MAX_PRE_ALLOC_VARCHAR_SIZE)
    {
      fprintf (stderr, "\nThe number of '--%s' option ranges from 0 to %d.\n", UNLOAD_STRING_BUFFER_SIZE_L,
	       MAX_PRE_ALLOC_VARCHAR_SIZE);
      goto end;
    }

  g_request_pages = utility_get_option_int_value (arg_map, UNLOAD_REQUEST_PAGES_S);
  if (g_request_pages < 0 || g_request_pages > MAX_REQ_DATA_PAGES)
    {
      fprintf (stderr, "\nThe number of '--%s' option ranges from 0 to %d.\n", UNLOAD_REQUEST_PAGES_L,
	       MAX_REQ_DATA_PAGES);
      goto end;
    }

  /* the upper bound of the read-ahead distance the server tunes while it reads a class in file order; not given,
   * the largest (the default of util_admin.c) */
  g_read_ahead_sectors = utility_get_option_int_value (arg_map, UNLOAD_READ_AHEAD_SECTORS_S);
  if (g_read_ahead_sectors < 0 || g_read_ahead_sectors > LC_FETCH_READ_AHEAD_MAX_SECTORS)
    {
      fprintf (stderr, "\nThe number of '--%s' option ranges from 0 to %d.\n", UNLOAD_READ_AHEAD_SECTORS_L,
	       LC_FETCH_READ_AHEAD_MAX_SECTORS);
      goto end;
    }

  if (verbose_flag)
    {
      enhanced_estimates = utility_get_option_bool_value (arg_map, UNLOAD_ENHANCED_ESTIMATES_S);
    }

  /* the options of the objects unload, read whenever the objects are unloaded below: -s -d unloads both */
  if (do_objects || !do_schema)
    {
      sampling_records = utility_get_option_int_value (arg_map, UNLOAD_SAMPLING_TEST_S);
      if (sampling_records < -1)
	{
	  fprintf (stderr, "\nThe number of '--%s' option ranges from 0 to %d.\n", UNLOAD_SAMPLING_TEST_L, INT_MAX);
	  goto end;
	}

      thread_count = utility_get_option_int_value (arg_map, UNLOAD_THREAD_COUNT_S);
      g_thread_count_auto = (thread_count == UNLOAD_THREAD_COUNT_AUTO);
      if (g_thread_count_auto)
	{
	  int ncpus = 0;

	  thread_count = unload_auto_thread_count (&ncpus);
	  if (verbose_flag)
	    {
	      fprintf (stdout, "'--%s' is %d, from %d CPUs.\n", UNLOAD_THREAD_COUNT_L, thread_count, ncpus);
	    }
	}
      else if ((thread_count < 0) || (thread_count > MAX_THREAD_COUNT))
	{
	  fprintf (stderr, "\nThe number of '--%s' option ranges from 0 to %d.\n", UNLOAD_THREAD_COUNT_L,
		   MAX_THREAD_COUNT);
	  goto end;
	}

      g_fetcher_count = utility_get_option_int_value (arg_map, UNLOAD_FETCHER_COUNT_S);
      if (g_fetcher_count < 0 || g_fetcher_count > UNLOAD_MAX_FETCHERS)
	{
	  fprintf (stderr, "\nThe number of '--%s' option ranges from 0 to %d.\n", UNLOAD_FETCHER_COUNT_L,
		   UNLOAD_MAX_FETCHERS);
	  goto end;
	}

    }

  /*
   * OBJECT_FORMAT_BINARY_COMPRESSED is written with LZ4, which releases before 11.0 do not have. A backport to those
   * releases refuses it here and writes OBJECT_FORMAT_BINARY only.
   */
  data_format = utility_get_option_int_value (arg_map, UNLOAD_DATA_FORMAT_S);
  if (data_format < OBJECT_FORMAT_TEXT || data_format >= OBJECT_FORMAT_LAST)
    {
      fprintf (stderr, "invalid '--%s' option value: %d\n", UNLOAD_DATA_FORMAT_L, data_format);
      goto end;
    }

  /* depreciated */
  utility_get_option_bool_value (arg_map, UNLOAD_USE_DELIMITER_S);

  status = 0;			// success
  if (database_name == NULL)
    {
      status = 1;
      /* TODO: print usage */
      util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
      goto end;
    }

  if (!output_prefix)
    {
      output_prefix = database_name;
    }

  if (output_dirname != NULL)
    {
      unload_context.output_dirname = output_dirname;
    }

  if (!input_filename)
    {
      required_class_only = false;
    }
  if (required_class_only && include_references)
    {
      include_references = false;
      fprintf (stderr, "warning: '-ir' option is ignored.\n");
      fflush (stderr);
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, exec_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

#if defined (SA_MODE)
  if (arg->thin)
    {
      /* not standalone: the server unloads, unloaddb_server_request () */
      static char input_path[PATH_MAX], output_path[PATH_MAX], hash_path[PATH_MAX];

      /* the server, another process, opens the files by these paths */
      input_filename = (char *) csql_wire_tool_path (input_filename, input_path);
      output_dirname = csql_wire_tool_path (output_dirname, output_path);
      hash_filename = (char *) csql_wire_tool_path (hash_filename, hash_path);
      int flags = (include_references ? UNLD_REQ_INCLUDE_REFERENCE : 0)
	| (required_class_only ? UNLD_REQ_INPUT_CLASS_ONLY : 0) | (datafile_per_class ? UNLD_REQ_DATAFILE_PER_CLASS : 0)
	| (do_schema ? UNLD_REQ_SCHEMA_ONLY : 0) | (do_objects ? UNLD_REQ_DATA_ONLY : 0)
	| (latest_image_flag ? UNLD_REQ_LATEST_IMAGE : 0) | (verbose_flag ? UNLD_REQ_VERBOSE : 0)
	| (order == FOLLOW_STORAGE_ORDER ? UNLD_REQ_KEEP_STORAGE_ORDER : 0)
	| (split_schema_files ? UNLD_REQ_SPLIT_SCHEMA_FILES : 0) | (is_as_dba ? UNLD_REQ_AS_DBA : 0)
	| (g_thread_count_auto ? UNLD_REQ_THREAD_COUNT_AUTO : 0)
	| (enhanced_estimates ? UNLD_REQ_ENHANCED_ESTIMATES : 0)
	| (input_filename != NULL ? UNLD_REQ_HAS_INPUT_FILE : 0)
	| (output_dirname != NULL ? UNLD_REQ_HAS_OUTPUT_PATH : 0)
	| (hash_filename != NULL ? UNLD_REQ_HAS_HASH_FILE : 0);

      status = unloaddb_thin (exec_name, user, password, flags, sampling_records, data_format, thread_count);
      goto end;
    }
#endif

  /*
   * Open db
   */
  if (user == NULL || user[0] == '\0')
    {
      user = (char *) "DBA";
    }

  error = db_restart_ex (exec_name, database_name, user, password, NULL, DB_CLIENT_TYPE_ADMIN_UTILITY);
  if (error == NO_ERROR)
    {
      /* pass */
    }
  else if (password == NULL && (db_error_code () == ER_AU_REJECT_LOGIN && use_console_password))
    {
      /* console input a password */
      password =
	getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, UNLOADDB_MSG_PASSWORD_PROMPT));
      error = db_restart_ex (exec_name, database_name, user, password, NULL, DB_CLIENT_TYPE_ADMIN_UTILITY);
      if (error != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s: %s\n", exec_name, db_error_string (3));
	  status = error;
	  goto end;
	}
    }
  else if (error != NO_ERROR)
    {
      /* error */
      PRINT_AND_LOG_ERR_MSG ("%s: %s\n", exec_name, db_error_string (3));
      status = error;
      goto end;
    }

  status = unloaddb_extract (unload_context, exec_name, user, do_schema, do_objects, order, thread_count,
			     sampling_records, enhanced_estimates, data_format, &gave_up);
  if (gave_up)
    {
      goto end;
    }

  /*
   * Shutdown db
   */
  error = db_shutdown ();
  if (error != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s: %s\n", exec_name, db_error_string (3));
      status = error;
    }

end:
  if (class_table)
    {
      locator_free_list_mops (class_table);
    }
  if (req_class_table)
    {
      free_and_init (req_class_table);
    }

  unload_context.clear_schema_workspace ();

  return status;
}
#endif /* !SERVER_MODE */

/*
 * unloaddb_extract - unload the schema and the objects of the database the caller is connected to
 *    return: the utility's exit status
 *    gave_up(out): the unload ended before its end
 *
 * In the server this runs for a thin command tool: the files are the tool's.
 */
static int
unloaddb_extract (extract_context & unload_context, const char *exec_name, char *user, bool do_schema,
		  bool do_objects, EMIT_STORAGE_ORDER order, int thread_count, int sampling_records,
		  bool enhanced_estimates, int data_format, bool * gave_up)
{
  int status = 0;
  int au_save;
  int i;

  *gave_up = false;

  ignore_err_flag = prm_get_bool_value (PRM_ID_UNLOADDB_IGNORE_ERROR);

  if (!status)
    {
      db_set_lock_timeout (prm_get_integer_value (PRM_ID_UNLOADDB_LOCK_TIMEOUT));
    }

  class_table = locator_get_all_mops (sm_Root_class_mop, DB_FETCH_READ, NULL);
  if (UNLD_G (input_filename))
    {
      /* It may not be needed */
      if (locator_decache_all_lock_instances (sm_Root_class_mop) != NO_ERROR)
	{
	  util_log_write_errstr ("%s\n", db_error_string (3));
	  *gave_up = true;
	  return 1;
	}
    }

  if (class_table == NULL)
    {
      util_log_write_errstr ("%s\n", db_error_string (3));
      *gave_up = true;
      return 1;
    }

  req_class_table = (DB_OBJECT **) malloc (DB_SIZEOF (void *) *class_table->num);
  if (req_class_table == NULL)
    {
      util_log_write_errid (MSGCAT_UTIL_GENERIC_NO_MEM);
      *gave_up = true;
      return 1;
    }

  for (i = 0; i < class_table->num; ++i)
    {
      req_class_table[i] = NULL;
    }

  if (get_requested_classes (UNLD_G (input_filename), req_class_table) != 0)
    {
      util_log_write_errstr ("%s\n", db_error_string (3));
      *gave_up = true;
      return 1;
    }

  if (UNLD_G (input_filename))
    {
      int error;

      for (i = 0; req_class_table[i]; i++)
	{
	  error = au_fetch_class (req_class_table[i], NULL, AU_FETCH_READ, AU_SELECT);
	  if (error != NO_ERROR)
	    {
	      /* A required class is not granted. */
	      MOBJ object = NULL;

	      ws_find (req_class_table[i], &object);
	      if (object != NULL)
		{
		  PRINT_AND_LOG_ERR_MSG ("%s: %s\n", sm_ch_name (object), db_error_string (3));
		}
	      status = 1;
	    }
	}

      if (status != 0)
	{
	  *gave_up = true;
	  return status;
	}
    }

  if (is_as_dba == true)
    {
      unload_context.is_dba_group_member = au_is_dba_group_member (Au_user);

      if (unload_context.is_dba_group_member == false)
	{
	  fprintf (stderr, "\n--%s is an option available only when the user is a DBA Group.\n", UNLOAD_AS_DBA_L);
	  *gave_up = true;
	  return status;
	}
    }
  else
    {
      unload_context.is_dba_user = ws_is_same_object (Au_dba_user, Au_user);
    }

  if (!status && (do_schema || !do_objects))
    {
      char indexes_output_filename[PATH_MAX * 2] = { '\0' };
      char trigger_output_filename[PATH_MAX * 2] = { '\0' };

      if (create_filename_trigger (UNLD_G (output_dirname), UNLD_G (output_prefix), trigger_output_filename,
				   sizeof (trigger_output_filename)) != 0)
	{
	  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
	  *gave_up = true;
	  return status;
	}

      if (create_filename_indexes (UNLD_G (output_dirname), UNLD_G (output_prefix), indexes_output_filename,
				   sizeof (indexes_output_filename)) != 0)
	{
	  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
	  *gave_up = true;
	  return status;
	}

      /* do authorization as well in extractschema () */
      unload_context.do_auth = 1;
      unload_context.storage_order = order;
      unload_context.exec_name = exec_name;
      unload_context.login_user = user;
      unload_context.output_prefix = UNLD_G (output_prefix);

      if (extract_classes_to_file (unload_context) != 0)
	{
	  status = 1;
	}

      if (!status && unload_context.classes && extract_triggers_to_file (unload_context, trigger_output_filename) != 0)
	{
	  status = 1;
	}

      if (!status && unload_context.classes && extract_indexes_to_file (unload_context, indexes_output_filename) != 0)
	{
	  status = 1;
	}

      unload_context.clear_schema_workspace ();
    }

  AU_SAVE_AND_ENABLE (au_save);
  if (!status && (do_objects || !do_schema))
    {
      unload_context.exec_name = exec_name;
      unload_context.login_user = user;
      unload_context.output_prefix = UNLD_G (output_prefix);

      struct timeval startTime, endTime;
      double diffTime;
      if (sampling_records >= 0)
	{
	  gettimeofday (&startTime, NULL);
	}

      if (extract_objects
	  (unload_context, UNLD_G (output_dirname), thread_count, sampling_records, enhanced_estimates, data_format))
	{
	  status = 1;
	}

      if (sampling_records >= 0)
	{
	  gettimeofday (&endTime, NULL);
	  int elapsed_sec = 0, elapsed_usec = 0;

	  elapsed_sec = endTime.tv_sec - startTime.tv_sec;
	  elapsed_usec = endTime.tv_usec - startTime.tv_usec;
	  if (endTime.tv_usec < startTime.tv_usec)
	    {
	      elapsed_usec += 1000000;
	      elapsed_sec--;
	    }

	  fprintf (stdout, "Elapsed= %.6f sec\n", elapsed_sec + ((double) elapsed_usec / 1000000));
	}
    }
  AU_RESTORE (au_save);

  /* if an error occur, print error message */
  if (status)
    {
      if (db_error_code () != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s: %s\n", exec_name, db_error_string (3));
	}
    }

  return status;
}



#if defined (SA_MODE)
#if defined(WINDOWS)
static BOOL WINAPI
#else
static void
#endif
unloaddb_thin_term_handler (int sig_no)
{
  /* the client ended at once, with this status; the server's unload ends when the tool is gone */
  _exit (1);
}

/*
 * unloaddb_thin_file - what a path the server of another host names is to this command line: the tool reads the
 *                      list of classes, writes the names that begin with the output prefix in the output
 *                      directory, and creates the name of the hash file
 */
static CSQL_WIRE_FILE_CLASS
unloaddb_thin_file (const char *path)
{
  std::string outputs = std::string (output_dirname != NULL ? output_dirname : ".") + "/" + output_prefix;

  if (input_filename != NULL && strcmp (path, input_filename) == 0)
    {
      return CSQL_WIRE_FILE_INPUT;
    }
  if (hash_filename != NULL && strcmp (path, hash_filename) == 0)
    {
      return CSQL_WIRE_FILE_WORK;
    }
  if (strncmp (path, outputs.c_str (), outputs.size ()) == 0 && strchr (path + outputs.size (), '/') == NULL)
    {
      return CSQL_WIRE_FILE_OUTPUT;
    }
  return CSQL_WIRE_FILE_OTHER;
}

/*
 * unloaddb_thin - unloaddb as a thin command tool: the server unloads (unloaddb_server_request ())
 *    return: the utility's exit status
 *    flags(in): UNLD_REQ_* of the arguments, which are checked
 */
static int
unloaddb_thin (const char *exec_name, const char *user, const char *password, int flags, int sampling_records,
	       int data_format, int thread_count)
{
  const int int_args[CAS_CSQL_UTILITY_INT_ARGS] = {
    flags, (int) est_size, cached_pages, g_pre_alloc_varchar_size, g_request_pages, sampling_records,
    data_format | (thread_count << 8), g_read_ahead_sectors | (g_fetcher_count << 16)
  };
  const char *names[UNLD_REQ_NAMES] = {
    input_filename, output_dirname, output_prefix, user, exec_name, hash_filename
  };
  const char *str_args[CAS_CSQL_UTILITY_STR_ARGS];
  std::string all_names, tool;
  char cwd[PATH_MAX];
  mode_t mask;
  char *msg = NULL;
  int error, status, i;

  if (user == NULL || user[0] == '\0')
    {
      user = names[3] = "DBA";
    }

  csql_wire_set_utility (exec_name, false);
  csql_wire_set_file_checker (unloaddb_thin_file);
  csql_Output_fp = stdout;
  csql_Error_fp = stderr;
  csql_Pager_cmd[0] = '\0';
  error = csql_wire_connect (database_name, user, password, DB_CLIENT_TYPE_ADMIN_UTILITY);
  if (error != NO_ERROR && password == NULL && csql_wire_prompt_password ())
    {
      /* console input a password */
      password =
	getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, UNLOADDB_MSG_PASSWORD_PROMPT));
      error = csql_wire_connect (database_name, user, password, DB_CLIENT_TYPE_ADMIN_UTILITY);
    }
  if (error != NO_ERROR)
    {
      (void) csql_wire_last_error (&msg);
      PRINT_AND_LOG_ERR_MSG ("%s: %s\n", exec_name, msg != NULL ? msg : "");
      return error;
    }

  for (i = 0; i < UNLD_REQ_NAMES; i++)
    {
      all_names.append (names[i] != NULL ? names[i] : "").push_back ('\n');
    }
  str_args[0] = database_name;
  str_args[1] = all_names.c_str ();
  /* a server of this host opens the files: a relative path is this directory's, a new file takes this process's
   * umask */
  mask = umask (0);
  (void) umask (mask);
  tool = std::to_string ((int) mask) + "\n" + (getcwd (cwd, sizeof (cwd)) != NULL ? cwd : "");
  str_args[2] = tool.c_str ();

  (void) os_set_signal_handler (SIGINT, unloaddb_thin_term_handler);
  (void) os_set_signal_handler (SIGTERM, unloaddb_thin_term_handler);
#if !defined(WINDOWS)
  (void) os_set_signal_handler (SIGQUIT, unloaddb_thin_term_handler);
#endif
  status = csql_wire_utility (int_args, str_args);
  error = csql_wire_last_error (&msg);
  if (error == ER_NET_SERVER_CRASHED)
    {
      /* the unload's next request found the server gone */
      msg = (char *) msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR, -ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED);
    }
  if (error != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s: %s\n", exec_name, msg != NULL ? msg : "");
      status = 1;
    }
  csql_wire_disconnect ();

  return status;
}
#endif /* SA_MODE */

#if defined (SERVER_MODE)
/*
 * unloaddb_server_request () - unload for a thin command tool, on its session's thread
 *   return: the utility's exit status
 *   iv(in): UNLD_REQ_* flags, the estimated size, the cached pages, the string buffer size, the request pages, the
 *           sampling records, the data format (8 bits) under the thread count, the process's index and count (16
 *           bits each)
 *   sv(in): the database's name; the input class file, the output path, the output prefix, the user, the utility's
 *           name and the hash file, a line each; the tool's umask and, on the next line, its directory
 */
int
unloaddb_server_request (const int *iv, const char *const *sv)
{
  extract_context unload_context;
  std::string names[UNLD_REQ_NAMES];
  std::string db_name (sv[0]);
  const char *name = sv[1], *end;
  bool gave_up = false;
  int status = 1, i;
  int data_format = iv[6] & 0xff, thread_count = iv[6] >> 8;
  unld_main_vars run_vars;

  for (i = 0; i < UNLD_REQ_NAMES && (end = strchr (name, '\n')) != NULL; i++, name = end + 1)
    {
      names[i].assign (name, end - name);
    }
  /* the tool's own checks, for a request that did not come from it */
  if (i < UNLD_REQ_NAMES || db_name.empty () || names[2].empty () || names[3].empty ()
      || iv[3] < 0 || iv[3] > MAX_PRE_ALLOC_VARCHAR_SIZE || iv[4] < 0 || iv[4] > MAX_REQ_DATA_PAGES || iv[5] < -1
      || data_format >= OBJECT_FORMAT_LAST || thread_count < 0 || thread_count > MAX_THREAD_COUNT
      || (iv[7] & 0xffff) > LC_FETCH_READ_AHEAD_MAX_SECTORS || ((unsigned int) iv[7] >> 16) > UNLOAD_MAX_FETCHERS)
    {
      return 1;
    }

  /* what the client process had from its start and its arguments: this run's, and its threads' */
  unld_Main = &run_vars;
  unload_object_file_run_vars (true);
  extract_objects_run_vars (true);
  database_name = (char *) db_name.c_str ();
  UNLD_G (input_filename) = (iv[0] & UNLD_REQ_HAS_INPUT_FILE) != 0 ? (char *) names[0].c_str () : NULL;
  UNLD_G (output_dirname) = (iv[0] & UNLD_REQ_HAS_OUTPUT_PATH) != 0 ? names[1].c_str () : NULL;
  UNLD_G (output_prefix) = (char *) names[2].c_str ();
  hash_filename = (iv[0] & UNLD_REQ_HAS_HASH_FILE) != 0 ? (char *) names[5].c_str () : NULL;
  util_server_set_tool (atoi (sv[2]), strchr (sv[2], '\n') != NULL ? strchr (sv[2], '\n') + 1 : "");
  include_references = (iv[0] & UNLD_REQ_INCLUDE_REFERENCE) != 0;
  required_class_only = (iv[0] & UNLD_REQ_INPUT_CLASS_ONLY) != 0;
  datafile_per_class = (iv[0] & UNLD_REQ_DATAFILE_PER_CLASS) != 0;
  latest_image_flag = (iv[0] & UNLD_REQ_LATEST_IMAGE) != 0;
  verbose_flag = (iv[0] & UNLD_REQ_VERBOSE) != 0;
  split_schema_files = (iv[0] & UNLD_REQ_SPLIT_SCHEMA_FILES) != 0;
  is_as_dba = (iv[0] & UNLD_REQ_AS_DBA) != 0;
  g_thread_count_auto = (iv[0] & UNLD_REQ_THREAD_COUNT_AUTO) != 0;
  est_size = iv[1];
  cached_pages = iv[2];
  g_pre_alloc_varchar_size = iv[3];
  g_request_pages = iv[4];
  g_read_ahead_sectors = iv[7] & 0xffff;
  g_fetcher_count = (unsigned int) iv[7] >> 16;
  if (UNLD_G (output_dirname) != NULL)
    {
      unload_context.output_dirname = UNLD_G (output_dirname);
    }

  try
  {
    status = unloaddb_extract (unload_context, names[4].c_str (), (char *) names[3].c_str (),
			       (iv[0] & UNLD_REQ_SCHEMA_ONLY) != 0, (iv[0] & UNLD_REQ_DATA_ONLY) != 0,
			       (iv[0] & UNLD_REQ_KEEP_STORAGE_ORDER) !=
			       0 ? FOLLOW_STORAGE_ORDER : FOLLOW_ATTRIBUTE_ORDER, thread_count, iv[5],
			       (iv[0] & UNLD_REQ_ENHANCED_ESTIMATES) != 0, data_format, &gave_up);
  }
  catch (const unload_fatal &)
  {
    extract_objects_give_up ();
    status = 1;
  }
  catch (const std::bad_alloc &)
  {
    extract_objects_give_up ();
    status = 1;
  }

  if (class_table != NULL)
    {
      locator_free_list_mops (class_table);
    }
  if (req_class_table != NULL)
    {
      free_and_init (req_class_table);
    }
  unload_context.clear_schema_workspace ();
  extract_objects_run_vars (false);
  unload_object_file_run_vars (false);
  unld_Main = NULL;

  return status;
}
#endif /* SERVER_MODE */
