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
 * util_sa.c - Implementation for utilities that operate in standalone mode.
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <assert.h>
#include <limits.h>
#include <unistd.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#if defined(WINDOWS)
#include <io.h>
#include <direct.h>
#endif

#include "porting.h"
#include "chartype.h"
#include "error_manager.h"
#include "message_catalog.h"
#include "databases_file.h"
#include "environment_variable.h"
#include "system_parameter.h"
#include "boot_sr.h"
#include "db.h"
#include "authenticate.h"
#include "schema_manager.h"
#include "heap_file.h"
#include "btree.h"
#include "extendible_hash.h"
#include "locator_sr.h"
#include "serial.h"
#include "xserver_interface.h"
#include "file_io_backup.h"
#include "utility.h"
#include "util_func.h"
#include "transform.h"
#include "csql.h"
#include "execute_schema.h"
#include "locator_cl.h"
#include "network_interface_cl.h"
#include "locale_support.h"
#include "tz_support.h"
#include "tz_compile.h"
#include "tsc_timer.h"
#if defined(WINDOWS)
#include "wintcp.h"
#else
#include <dlfcn.h>
#endif

#include "dbtype.h"
#include "thread_manager.hpp"
#include "log_volids.hpp"
#include "log_impl.h"
#include "log_manager.h"
#include "schema_system_catalog.hpp"
#include "schema_information_schema.hpp"
#include "catalog_class.h"
#include "system_metadata_version.h"
#include "crypt_opfunc.h"
#include "string_opfunc.h"
#include "upgrade_checksums.h"
#if defined (SA_MODE)
#include "domain_rules.h"
#endif

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

#define MAX_LINE_LEN            4096

#define COMMENT_CHAR            '-'
#define COMMAND_USER            "user"
#define COMMAND_GROUP           "group"
#define COMMAND_MEMBERS         "members"
#define COMMAND_GROUPS          "groups"

/* the size of an answer to a log dump question of diagdb */
#define DIAGDB_ANSWER_SIZE      64

#if defined(WINDOWS)
typedef int pid_t;
#define strtok_r	strtok_s
#endif

#define BO_DB_FULLNAME          (bo_Dbfullname)

static char bo_Dbfullname[PATH_MAX];

extern int log_default_input_for_archive_log_location;

static int parse_user_define_line (char *line, FILE * output_file);
static int parse_user_define_file (FILE * user_define_file, FILE * output_file);
static int parse_up_to_date (char *up_to_date, struct tm *time_date);
static int print_backup_info (char *database_name, BO_RESTART_ARG * restart_arg);
static bool diagdb_read_answer (char *answer, int answer_size);
static bool diagdb_ask_int (const char *question, int *value);
static bool diagdb_ask_bigint (const char *question, INT64 * value);
static int synccoll_check (const char *db_name, int *db_obs_coll_cnt, int *new_sys_coll_cnt);
static int synccoll_check_tables (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync);
static int synccoll_check_foreign_keys (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync);
static int synccoll_check_attrs (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync);
static int synccoll_check_views (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync);
static int synccoll_check_triggers (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync);
static int synccoll_check_function_indexes (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync);

static bool make_directory_path (const char *path);
static int get_copied_log_path (char *database_name, char *master_host_name, char *log_path, int size);
static int delete_all_ha_apply_info (void);
static int insert_ha_apply_info (char *database_name, char *log_path, INT64 database_creation, INT64 pageid,
				 int offset, INT64 committed_pageid, int committed_offset);
static int keep_master_ha_apply_info (char *database_name, char *master_host_name, char *log_path, bool * master_found);
static int delete_ha_applied_tx_markers (const char *keep_copied_log_path);

static bool check_ha_db_and_node_list (char *database_name, char *source_host_name);

#define UPGRADEDB_SCRIPT_FORMAT   "v%d_to_v%d.sql.enc"
#if !defined(NDEBUG)
#define UPGRADEDB_INTERNAL_SCRIPT_FORMAT   "internal/%s"
#endif

#define UPGRADEDB_EXIT_OK             EXIT_SUCCESS
#define UPGRADEDB_EXIT_ERROR          EXIT_FAILURE	/* 1: cannot check or upgrade */
#define UPGRADEDB_EXIT_NEED_UPGRADE   2	/* --check only */

typedef enum
{
  UPGRADEDB_OP_PRINT,
  UPGRADEDB_OP_EXECUTE
} UPGRADEDB_SCRIPT_OP;

typedef enum
{
  UPGRADEDB_MODE_VERSIONED,
  UPGRADEDB_MODE_SCRIPT_LIST
} UPGRADEDB_MODE;

#if !defined(NDEBUG)
typedef struct
{
  const char *path;
  char **file_names;
  int count;
} UPGRADEDB_SCRIPT_LIST;
#endif

typedef struct
{
  const char *db_name;
  bool check_only;
  bool force;
  bool verbose;
  UPGRADEDB_MODE mode;
#if !defined(NDEBUG)
  UPGRADEDB_SCRIPT_LIST apply_script_list;
#endif
} UPGRADEDB_OPTIONS;

static int upgradedb_truncate_catalog_classes (void);
static int upgradedb_check_catalog_vclass_names (void);
static int upgradedb_rebuild_catalog_vclasses (void);
static int upgradedb_drop_catalog_class_representations (void);
static int upgradedb_rebuild_catalog (void);
static void upgradedb_update_and_log_version (int target_version);
static bool upgradedb_confirm (void);
static void upgradedb_upgradedir_path (char *out, size_t outsize, const char *fmt, ...);
static int upgradedb_read_file (const char *path, char **out_buf, size_t * out_len);
static int upgradedb_load_decoded_script (int version, char **out_buf, size_t * out_len);
static int upgradedb_process_versioned_scripts (UPGRADEDB_SCRIPT_OP op);
static int upgradedb_execute_sql_buffer (const char *name, const char *buf);
static int upgradedb_process_script (const char *name, const char *buf, size_t len, UPGRADEDB_SCRIPT_OP op);
static int upgradedb_run_scripts (const UPGRADEDB_OPTIONS * opts, UPGRADEDB_SCRIPT_OP op);
static int upgradedb_parse_options (UTIL_ARG_MAP * arg_map, UPGRADEDB_OPTIONS * opts);
static int upgradedb_run (const UPGRADEDB_OPTIONS * opts);
#if !defined(NDEBUG)
static int upgradedb_load_internal_script (const char *name, char **out_buf, size_t * out_len);
static int upgradedb_load_script_list (UPGRADEDB_SCRIPT_LIST * script_list);
static void upgradedb_free_script_list (UPGRADEDB_SCRIPT_LIST * script_list);
static int upgradedb_process_internal_scripts (const UPGRADEDB_SCRIPT_LIST * script_list, UPGRADEDB_SCRIPT_OP op);
#endif


/*
 * util_admin_usage - display an usage of this utility
 *
 * return:
 *
 * NOTE:
 */
void
util_admin_usage (const char *argv0)
{
  const char *exec_name;

  exec_name = basename ((char *) argv0);
  fprintf (stderr, utility_get_generic_message (MSGCAT_UTIL_GENERIC_ADMIN_USAGE), PRODUCT_STRING, exec_name, exec_name,
	   exec_name);
}

/*
 * util_admin_version - display a version of this utility
 *
 * return:
 *
 * NOTE:
 */
void
util_admin_version (const char *argv0)
{
  const char *exec_name;

  exec_name = basename ((char *) argv0);
  fprintf (stderr, utility_get_generic_message (MSGCAT_UTIL_GENERIC_VERSION), exec_name, PRODUCT_STRING);
}


/*
 * parse_user_define_line() - parse user information
 *   return: 0 if success
 *   line_buffer(in)
 *   output_file(in)
 */
static int
parse_user_define_line (char *line_buffer, FILE * output_file)
{
  const char *delim = " \t\n";
  char *save_ptr, *token;
  bool group_type;
  int exists;
  MOP database_object, user;

  /* A first word must be the "user" keyword. */
  token = strtok_r (line_buffer, delim, &save_ptr);
  if (token != NULL && strcasecmp (token, COMMAND_USER) == 0)
    {
      /* A second word must be an user's name. */
      token = strtok_r (NULL, delim, &save_ptr);

      /* with the account policy on, a user cannot be created without a password, which this file cannot give */
      if (token != NULL && prm_get_bool_value (PRM_ID_ENABLE_ACCOUNT_POLICY))
	{
	  int error = au_check_password_policy (token, NULL);

	  fprintf (output_file, "%s\n", db_error_string (3));
	  return error;
	}

      if (token == NULL || (user = au_add_user (token, &exists)) == NULL)
	{
	  fprintf (output_file,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_MISSING_USER), token);
	  return ER_GENERIC_ERROR;
	}

      token = strtok_r (NULL, delim, &save_ptr);

      if (token == NULL)
	{
	  /* GROUPS or MEMBERS keyword could be omitted */
	  return NO_ERROR;
	}
      else if (strcasecmp (token, COMMAND_GROUPS) == 0)
	{
	  group_type = true;
	}
      else if (strcasecmp (token, COMMAND_MEMBERS) == 0)
	{
	  group_type = false;
	}
      else
	{
	  fprintf (output_file,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_UNKNOWN_CMD), token);
	  return ER_GENERIC_ERROR;
	}

      /* loop for the list of user's name */
      while ((token = strtok_r (NULL, delim, &save_ptr)) != NULL)
	{
	  database_object = au_find_user (token);
	  if (database_object == NULL)
	    {
	      /* could not found the user */
	      fprintf (output_file,
		       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_MISSING_USER),
		       token);
	      return ER_GENERIC_ERROR;
	    }
	  else
	    {
	      if (group_type)
		{
		  au_add_member (database_object, user);
		}
	      else
		{
		  au_add_member (user, database_object);
		}
	    }
	}
    }
  else
    {
      if (token != NULL)
	{
	  fprintf (output_file,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_UNKNOWN_CMD), token);
	  return ER_GENERIC_ERROR;
	}
    }
  return NO_ERROR;
}

/*
 * parse_user_define_file() - read user information file and parse it
 *   return: 0 if success
 *   user_define_file(in)
 *   output_file(in)
 *
 * Note: user definition file format :
 *            USER  name GROUPS group1 group2 . . .
 *            USER  name MEMBERS user1 user2 . . .
 */
static int
parse_user_define_file (FILE * user_define_file, FILE * output_file)
{
  int status = NO_ERROR;
  int line_number = 1;
  char line_buffer[MAX_LINE_LEN];

  while (fgets (line_buffer, MAX_LINE_LEN, user_define_file) != NULL)
    {
      if (strlen (line_buffer) == 0 || line_buffer[0] == COMMENT_CHAR)
	{
	  line_number++;
	  continue;
	}
      status = parse_user_define_line (line_buffer, output_file);
      if (status != NO_ERROR)
	{
	  fprintf (stderr, "parse error at line: %d\n", line_number);
	  return status;
	}
      line_number++;
    }
  return status;
}

static void
make_valid_page_size (int *v)
{
  int pow_size;

  if (*v < IO_MIN_PAGE_SIZE)
    {
      *v = IO_MIN_PAGE_SIZE;
      return;
    }

  if (*v > IO_MAX_PAGE_SIZE)
    {
      *v = IO_MAX_PAGE_SIZE;
      return;
    }

  pow_size = IO_MIN_PAGE_SIZE;
  if ((*v & (*v - 1)) != 0)
    {
      while (pow_size < *v)
	{
	  pow_size *= 2;
	}
      *v = pow_size;
    }
}

static int
execute_query (const char *str)
{
  DB_SESSION *session = NULL;
  STATEMENT_ID stmt_id;
  int error = NO_ERROR;

  session = db_open_buffer (str);
  if (session == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
      goto exit;
    }

  stmt_id = db_compile_statement (session);
  if (stmt_id < 0)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
      goto exit;
    }

  error = db_execute_statement_local (session, stmt_id, NULL);

exit:
  if (session != NULL)
    {
      db_close_session (session);
    }

  return error;
}

/*
 * createdb() - createdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
createdb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  int status;
  FILE *output_file = NULL;
  FILE *user_define_file = NULL;

  const char *output_file_name;
  const char *program_name;
  const char *database_name;
  const char *volume_path;
  const char *log_path;
  const char *lobfile_path;
  const char *host_name;
  bool overwrite;
  bool verbose;
  const char *comment;
  const char *init_file_name;
  const char *volume_spec_file_name;
  const char *user_define_file_name;
  const char *cubrid_charset;

  int db_volume_sect;
  int db_volume_pages;
  int db_page_size;
  UINT64 db_volume_size;
  int log_volume_pages;
  int log_page_size;
  UINT64 log_volume_size;
  char *db_volume_str;
  char *db_page_str;
  char *log_volume_str;
  char *log_page_str;
  const TZ_DATA *tzd;

  char required_size[16];
  char abs_lobfile_path[PATH_MAX];

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  cubrid_charset = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 1);

  if (database_name == 0 || database_name[0] == 0 || cubrid_charset == 0 || cubrid_charset[0] == 0
      || utility_get_option_string_table_size (arg_map) != 2)
    {
      goto print_create_usage;
    }

  /* initialize time zone data */
  if (tz_load () != NO_ERROR)
    {
      goto error_exit;
    }

  if (sysprm_load_and_init (database_name, NULL, SYSPRM_LOAD_ALL) != NO_ERROR)
    {
      util_log_write_errid (MSGCAT_UTIL_GENERIC_SERVICE_PROPERTY_FAIL);
      goto error_exit;
    }

  output_file_name = utility_get_option_string_value (arg_map, CREATE_OUTPUT_FILE_S, 0);
  program_name = arg->command_name;
  volume_path = utility_get_option_string_value (arg_map, CREATE_FILE_PATH_S, 0);
  log_path = utility_get_option_string_value (arg_map, CREATE_LOG_PATH_S, 0);
  lobfile_path = utility_get_option_string_value (arg_map, CREATE_LOBFILE_PATH_S, 0);
  host_name = utility_get_option_string_value (arg_map, CREATE_SERVER_NAME_S, 0);
  overwrite = utility_get_option_bool_value (arg_map, CREATE_REPLACE_S);
  verbose = utility_get_option_bool_value (arg_map, CREATE_VERBOSE_S);
  comment = utility_get_option_string_value (arg_map, CREATE_COMMENT_S, 0);
  init_file_name = utility_get_option_string_value (arg_map, CREATE_CSQL_INITIALIZATION_FILE_S, 0);
  volume_spec_file_name = utility_get_option_string_value (arg_map, CREATE_MORE_VOLUME_FILE_S, 0);
  user_define_file_name = utility_get_option_string_value (arg_map, CREATE_USER_DEFINITION_FILE_S, 0);

  db_page_size = utility_get_option_int_value (arg_map, CREATE_PAGE_SIZE_S);
  if (db_page_size != -1)
    {
      util_print_deprecated ("--" CREATE_PAGE_SIZE_L);
    }
  else
    {
      db_page_size = IO_PAGESIZE;
    }

  db_page_str = utility_get_option_string_value (arg_map, CREATE_DB_PAGE_SIZE_S, 0);
  if (db_page_str != NULL)
    {
      UINT64 v;

      if (util_size_string_to_byte (&v, db_page_str) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_INVALID_SIZE),
				 CREATE_DB_PAGE_SIZE_L, db_page_str);
	  goto error_exit;
	}
      /* check the range on UINT64 first; a value of 2G or more is truncated by the int cast */
      db_page_size = (v > IO_MAX_PAGE_SIZE) ? IO_MAX_PAGE_SIZE : (int) v;
    }
  make_valid_page_size (&db_page_size);

  db_volume_str = utility_get_option_string_value (arg_map, CREATE_DB_VOLUME_SIZE_S, 0);
  if (db_volume_str == NULL)
    {
      db_volume_size = prm_get_bigint_value (PRM_ID_DB_VOLUME_SIZE);
    }
  else
    {
      if (util_size_string_to_byte (&db_volume_size, db_volume_str) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_INVALID_SIZE),
				 CREATE_DB_VOLUME_SIZE_L, db_volume_str);
	  goto error_exit;
	}
    }

  db_volume_pages = utility_get_option_int_value (arg_map, CREATE_PAGES_S);
  if (db_volume_pages != -1)
    {
      util_print_deprecated ("--" CREATE_PAGES_L);
    }
  else
    {
      /* round up the number of pages */
      db_volume_pages = (int) ceil ((double) db_volume_size / db_page_size);
    }
  /* determine volume number of sectors */
  db_volume_sect = disk_sectors_to_extend_npages (db_volume_pages);
  /* 0 pages makes the server use db_volume_size instead; keep it */
  if (db_volume_sect > 0 && db_volume_sect < DISK_MIN_FIRST_VOLUME_SECTS)
    {
      db_volume_sect = DISK_MIN_FIRST_VOLUME_SECTS;
    }
  /* adjust the number of pages according to the number of sectors */
  db_volume_pages = DISK_SECTOR_NPAGES * db_volume_sect;

  db_volume_size = (UINT64) db_volume_pages *(UINT64) db_page_size;

  log_page_str = utility_get_option_string_value (arg_map, CREATE_LOG_PAGE_SIZE_S, 0);
  if (log_page_str == NULL)
    {
      log_page_size = db_page_size;
    }
  else
    {
      UINT64 v;

      if (util_size_string_to_byte (&v, log_page_str) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_INVALID_SIZE),
				 CREATE_LOG_PAGE_SIZE_L, log_page_str);
	  goto error_exit;
	}
      /* check the range on UINT64 first; a value of 2G or more is truncated by the int cast */
      log_page_size = (v > IO_MAX_PAGE_SIZE) ? IO_MAX_PAGE_SIZE : (int) v;
    }
  make_valid_page_size (&log_page_size);

  log_volume_str = utility_get_option_string_value (arg_map, CREATE_LOG_VOLUME_SIZE_S, 0);
  if (log_volume_str == NULL)
    {
      log_volume_size = prm_get_bigint_value (PRM_ID_LOG_VOLUME_SIZE);
    }
  else
    {
      if (util_size_string_to_byte (&log_volume_size, log_volume_str) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_INVALID_SIZE),
				 CREATE_LOG_VOLUME_SIZE_L, log_volume_str);
	  goto error_exit;
	}
    }

  log_volume_pages = utility_get_option_int_value (arg_map, CREATE_LOG_PAGE_COUNT_S);
  if (log_volume_pages != -1)
    {
      util_print_deprecated ("--" CREATE_LOG_PAGE_COUNT_L);
    }
  else
    {
      log_volume_pages = (int) (log_volume_size / log_page_size);
    }

  if (check_new_database_name (database_name))
    {
      goto error_exit;
    }

  if (output_file_name == 0 || output_file_name[0] == 0)
    {
      output_file = stdout;
    }
  else
    {
      output_file = fopen (output_file_name, "w");
    }

  if (output_file == NULL)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_BAD_OUTPUT),
			     output_file_name);
      goto error_exit;
    }

  if (sysprm_check_range (PRM_ID_DB_VOLUME_SIZE, &db_volume_size) != NO_ERROR)
    {
      UINT64 min, max;
      char min_buf[64], max_buf[64], vol_buf[64];

      if (sysprm_get_range (PRM_ID_DB_VOLUME_SIZE, &min, &max) != NO_ERROR)
	{
	  goto error_exit;
	}
      util_byte_to_size_string (min_buf, 64, min);
      util_byte_to_size_string (max_buf, 64, max);
      if (db_volume_str != NULL)
	{
	  int len;
	  len = strlen (db_volume_str);
	  if (char_isdigit (db_volume_str[len - 1]))
	    {
	      snprintf (vol_buf, 64, "%sB", db_volume_str);
	    }
	  else
	    {
	      snprintf (vol_buf, 64, "%s", db_volume_str);
	    }
	}
      else
	{
	  util_byte_to_size_string (vol_buf, 64, db_volume_size);
	}
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_FAILURE));

      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_BAD_RANGE),
			     prm_get_name (PRM_ID_DB_VOLUME_SIZE), vol_buf, min_buf, max_buf);
      goto error_exit;
    }
  if (sysprm_check_range (PRM_ID_LOG_VOLUME_SIZE, &log_volume_size) != NO_ERROR)
    {
      UINT64 min, max;
      char min_buf[64], max_buf[64], vol_buf[64];

      if (sysprm_get_range (PRM_ID_LOG_VOLUME_SIZE, &min, &max) != NO_ERROR)
	{
	  goto error_exit;
	}
      util_byte_to_size_string (min_buf, 64, min);
      util_byte_to_size_string (max_buf, 64, max);
      if (log_volume_str != NULL)
	{
	  int len;
	  len = strlen (log_volume_str);
	  if (char_isdigit (log_volume_str[len - 1]))
	    {
	      snprintf (vol_buf, 64, "%sB", log_volume_str);
	    }
	  else
	    {
	      snprintf (vol_buf, 64, "%s", log_volume_str);
	    }
	}
      else
	{
	  util_byte_to_size_string (vol_buf, 64, log_volume_size);
	}
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_FAILURE));
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_BAD_RANGE),
			     prm_get_name (PRM_ID_LOG_VOLUME_SIZE), vol_buf, min_buf, max_buf);

      goto error_exit;
    }

  if (user_define_file_name != 0)
    {
      user_define_file = fopen (user_define_file_name, "r");
      if (user_define_file == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_BAD_USERFILE),
				 user_define_file_name);
	  goto error_exit;
	}
    }

  util_byte_to_size_string (er_msg_file, sizeof (er_msg_file), db_volume_size);
  /* total amount of disk space of database is db volume size + log_volume_size + temp_log_volume_size */
  util_byte_to_size_string (required_size, sizeof (required_size), db_volume_size + (UINT64) (log_volume_size * 2));
  fprintf (output_file, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_CREATING),
	   er_msg_file, cubrid_charset, required_size);

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  /* tuning system parameters */
  sysprm_set_force (PRM_ID_PB_NBUFFERS, "1024");
  sysprm_set_force (PRM_ID_XASL_CACHE_MAX_ENTRIES, "-1");
  sysprm_set_force (PRM_ID_SUPPLEMENTAL_LOG, "0");

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);

  if (lobfile_path && (IS_ABS_PATH (lobfile_path)) == false)
    {
      char cwd[PATH_MAX];

      if (getcwd (cwd, PATH_MAX) != NULL)
	{
	  if (snprintf (abs_lobfile_path, PATH_MAX, "%s/%s", cwd, lobfile_path) >= PATH_MAX)
	    {
	      /* TODO:  Temporarily processed to clean up "-Wformat-truncation=" warning.
	       * Additional review will be required.
	       */
	      goto error_exit;
	    }

	  lobfile_path = abs_lobfile_path;
	}
      else
	{
	  goto error_exit;
	}
    }

  db_login ("DBA", NULL);
  status = db_init (program_name, true, database_name, volume_path, NULL, log_path, lobfile_path, host_name, overwrite,
		    comment, volume_spec_file_name, db_volume_pages, db_page_size, log_volume_pages, log_page_size,
		    cubrid_charset);

  if (status != NO_ERROR)
    {
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_FAILURE));
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  (void) lang_db_put_charset ();

  tzd = tz_get_data ();
  if (put_timezone_checksum ((char *) tzd->checksum) != NO_ERROR)
    {
      goto error_exit;
    }

  if (verbose)
    {
      au_dump_to_file (output_file);
    }

  tf_compile_meta_classes ();

  if ((catcls_Enable != true) && (catcls_compile_catalog_classes (NULL) != NO_ERROR))
    {
      util_log_write_errstr ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }
  if (catcls_Enable == true)
    {
      if (sm_force_write_all_classes () != NO_ERROR || au_force_write_new_auth () != NO_ERROR)
	{
	  util_log_write_errstr ("%s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
    }
  if (sm_update_all_catalog_statistics (STATS_WITH_FULLSCAN) != NO_ERROR)
    {
      util_log_write_errstr ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }

  if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      util_log_write_errstr ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }

  if (user_define_file != NULL)
    {
      if (parse_user_define_file (user_define_file, output_file) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_BAD_USERFILE),
				 user_define_file_name);
	  db_shutdown ();
	  goto error_exit;
	}
      fclose (user_define_file);
      user_define_file = NULL;
    }
  if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }
  db_shutdown ();

  if (output_file != stdout)
    {
      fclose (output_file);
    }

  if (init_file_name != NULL)
    {
      CSQL_ARGUMENT csql_arg;
      memset (&csql_arg, 0, sizeof (CSQL_ARGUMENT));
      csql_arg.auto_commit = true;
      csql_arg.db_name = database_name;
      csql_arg.in_file_name = init_file_name;
      csql_arg.user_name = strdup ("DBA");
      csql (arg->command_name, &csql_arg);
    }

  return EXIT_SUCCESS;

print_create_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CREATEDB, CREATEDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (output_file != stdout && output_file != NULL)
    {
      fclose (output_file);
    }
  if (user_define_file != NULL)
    {
      fclose (user_define_file);
    }
  return EXIT_FAILURE;
}

/*
 * deletedb() - deletedb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
deletedb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  FILE *output_file = NULL;
  const char *output_file_name;
  const char *database_name;
  bool force_delete;

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_delete_usage;
    }

  output_file_name = utility_get_option_string_value (arg_map, DELETE_OUTPUT_FILE_S, 0);
  force_delete = utility_get_option_bool_value (arg_map, DELETE_DELETE_BACKUP_S);

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_delete_usage;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  if (output_file_name == NULL)
    {
      output_file = stdout;
    }
  else
    {
      output_file = fopen (output_file_name, "w");
    }

  if (output_file == NULL)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GENERIC, MSGCAT_UTIL_GENERIC_BAD_OUTPUT_FILE),
			     output_file_name);

      goto error_exit;
    }

  /* tuning system parameters */
  sysprm_set_force (PRM_ID_PB_NBUFFERS, "1024");

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);
  if (boot_delete (database_name, force_delete) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  er_final (ER_ALL_FINAL);
  if (output_file != stdout)
    {
      fclose (output_file);
    }
  return EXIT_SUCCESS;

print_delete_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELETEDB, DELETEDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  er_final (ER_ALL_FINAL);
  if (output_file != stdout && output_file != NULL)
    {
      fclose (output_file);
    }
  return EXIT_FAILURE;
}

static int
parse_up_to_date (char *date_string, struct tm *time_data)
{
  int status;
  int date_index;
  char *save_ptr, *token;
  const char *delim = "-:";

  status = NO_ERROR;
  date_index = 0;
  token = strtok_r (date_string, delim, &save_ptr);
  while (status == NO_ERROR && token != NULL)
    {
      switch (date_index)
	{
	case 0:		/* month-day */
	  time_data->tm_mday = atoi (token);
	  if (time_data->tm_mday < 1 || time_data->tm_mday > 31)
	    {
	      status = ER_GENERIC_ERROR;
	    }
	  break;
	case 1:		/* month */
	  time_data->tm_mon = atoi (token) - 1;
	  if (time_data->tm_mon < 0 || time_data->tm_mon > 11)
	    {
	      status = ER_GENERIC_ERROR;
	    }
	  break;
	case 2:		/* year */
	  time_data->tm_year = atoi (token) - 1900;
	  if (time_data->tm_year < 0)
	    {
	      status = ER_GENERIC_ERROR;
	    }
	  break;
	case 3:		/* hour */
	  time_data->tm_hour = atoi (token);
	  if (time_data->tm_hour < 0 || time_data->tm_hour > 23)
	    {
	      status = ER_GENERIC_ERROR;
	    }
	  break;
	case 4:		/* minute */
	  time_data->tm_min = atoi (token);
	  if (time_data->tm_min < 0 || time_data->tm_min > 59)
	    {
	      status = ER_GENERIC_ERROR;
	    }
	  break;
	case 5:		/* second */
	  time_data->tm_sec = atoi (token);
	  if (time_data->tm_sec < 0 || time_data->tm_sec > 59)
	    {
	      status = ER_GENERIC_ERROR;
	    }
	  break;
	default:
	  status = ER_GENERIC_ERROR;
	  break;
	}
      date_index++;
      token = strtok_r (NULL, delim, &save_ptr);
    }

  return date_index != 6 ? ER_GENERIC_ERROR : status;
}

static int
print_backup_info (char *database_name, BO_RESTART_ARG * restart_arg)
{
  char from_volbackup[PATH_MAX];
  int error_code = NO_ERROR;
  DB_INFO *dir = NULL, *db;

  error_code = cfg_read_directory (&dir, false);
  if (error_code != NO_ERROR)
    {
      goto exit;
    }

  db = cfg_find_db_list (dir, database_name);
  if (db == NULL)
    {
      error_code = ER_BO_UNKNOWN_DATABASE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, database_name);
      goto exit;
    }

  COMPOSE_FULL_NAME (BO_DB_FULLNAME, sizeof (BO_DB_FULLNAME), db->pathname, database_name);

  error_code =
    fileio_get_backup_volume (NULL, BO_DB_FULLNAME, db->logpath, restart_arg->backuppath, restart_arg->level,
			      from_volbackup);
  if (error_code != NO_ERROR)
    {
      goto exit;
    }

  error_code =
    fileio_list_restore (NULL, BO_DB_FULLNAME, from_volbackup, (FILEIO_BACKUP_LEVEL) restart_arg->level,
			 restart_arg->newvolpath);
exit:
  if (dir != NULL)
    {
      cfg_free_directory (dir);
    }

  return error_code;
}

/*
 * restoredb() - restoredb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
restoredb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  int status, error_code;
  struct tm time_data;
  char *up_to_date;
  char *database_name;
  bool partial_recovery;
  const char *mk_path;
  BO_RESTART_ARG restart_arg;

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  up_to_date = utility_get_option_string_value (arg_map, RESTORE_UP_TO_DATE_S, 0);
  partial_recovery = utility_get_option_bool_value (arg_map, RESTORE_PARTIAL_RECOVERY_S);
  restart_arg.printtoc = utility_get_option_bool_value (arg_map, RESTORE_LIST_S);
  restart_arg.stopat = -1;
  restart_arg.backuppath = utility_get_option_string_value (arg_map, RESTORE_BACKUP_FILE_PATH_S, 0);
  restart_arg.level = utility_get_option_int_value (arg_map, RESTORE_LEVEL_S);
  restart_arg.verbose_file = utility_get_option_string_value (arg_map, RESTORE_OUTPUT_FILE_S, 0);
  restart_arg.newvolpath = utility_get_option_bool_value (arg_map, RESTORE_USE_DATABASE_LOCATION_PATH_S);
  mk_path = utility_get_option_string_value (arg_map, RESTORE_KEYS_FILE_PATH_S, 0);
  restart_arg.restore_upto_bktime = false;
  restart_arg.restore_slave = false;
  restart_arg.is_restore_from_backup = true;

  if (mk_path != NULL)
    {
      memcpy (restart_arg.keys_file_path, mk_path, PATH_MAX);
    }
  else
    {
      /* prepare the buffer to contain mk path from the backup volume */
      restart_arg.keys_file_path[0] = '\0';
    }

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_restore_usage;
    }

  if (up_to_date != NULL && strlen (up_to_date) > 0)
    {
      if (strcasecmp (up_to_date, "backuptime") == 0)
	{
	  restart_arg.restore_upto_bktime = true;
	}
      else
	{
	  status = parse_up_to_date (up_to_date, &time_data);
	  restart_arg.stopat = mktime (&time_data);
	  if (status != NO_ERROR || restart_arg.stopat < 0)
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTOREDB, RESTOREDB_MSG_BAD_DATE));
	      goto error_exit;
	    }
	}
    }
  else
    {
      restart_arg.stopat = time (NULL);
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (restart_arg.printtoc)
    {
      error_code = print_backup_info (database_name, &restart_arg);
      if (error_code != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  fprintf (stderr, "%s",
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTOREDB, RESTOREDB_MSG_FAILURE));
	  goto error_exit;
	}

      return EXIT_SUCCESS;
    }

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);
  if (partial_recovery == true)
    {
      log_default_input_for_archive_log_location = 1;
    }
  status = boot_restart_from_backup (true, database_name, &restart_arg);
  if (status == NULL_TRAN_INDEX)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTOREDB, RESTOREDB_MSG_FAILURE));
      goto error_exit;
    }
  else
    {
      boot_shutdown_server (ER_ALL_FINAL);
    }

  return EXIT_SUCCESS;

print_restore_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTOREDB, RESTOREDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
}

/*
 * renamedb() - renamedb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
renamedb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *src_db_name;
  const char *dest_db_name;
  const char *ext_path;
  const char *control_file_name;
  bool force_delete;

  src_db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  dest_db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 1);
  if (src_db_name == NULL || dest_db_name == NULL)
    {
      goto print_rename_usage;
    }

  ext_path = utility_get_option_string_value (arg_map, RENAME_EXTENTED_VOLUME_PATH_S, 0);
  control_file_name = utility_get_option_string_value (arg_map, RENAME_CONTROL_FILE_S, 0);
  force_delete = utility_get_option_bool_value (arg_map, RENAME_DELETE_BACKUP_S);

  if (utility_get_option_string_table_size (arg_map) != 2)
    {
      goto print_rename_usage;
    }

  if (check_database_name (src_db_name) || check_new_database_name (dest_db_name))
    {
      goto error_exit;
    }
  else if (ext_path && access (ext_path, F_OK) == -1)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RENAMEDB, RENAMEDB_VOLEXT_PATH_INVALID));
      goto error_exit;
    }
  else if (control_file_name && access (control_file_name, F_OK) == -1)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RENAMEDB, RENAMEDB_VOLS_TOFROM_PATHS_FILE_INVALID));
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", src_db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  /* tuning system parameters */
  sysprm_set_force (PRM_ID_PB_NBUFFERS, "1024");

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);
  if (db_restart (arg->command_name, TRUE, src_db_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }
  else
    {
      if (boot_soft_rename
	  (src_db_name, dest_db_name, NULL, NULL, NULL, ext_path, control_file_name, FALSE, TRUE,
	   force_delete) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
      if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
      db_shutdown ();
    }
  return EXIT_SUCCESS;

print_rename_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RENAMEDB, RENAMEDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
}

/*
 * installdb() - installb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
installdb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  char lobfile_path_buf[PATH_MAX];
  const char *server_name;
  const char *db_path;
  const char *log_path;
  const char *db_name;
  DB_INFO *dir = NULL, *db;
  bool cfg_added = false;

  db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (db_name == NULL)
    {
      goto print_install_usage;
    }

  server_name = utility_get_option_string_value (arg_map, INSTALL_SERVER_NAME_S, 0);
  db_path = utility_get_option_string_value (arg_map, INSTALL_FILE_PATH_S, 0);
  log_path = utility_get_option_string_value (arg_map, INSTALL_LOG_PATH_S, 0);

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_install_usage;
    }

  if (check_database_name (db_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  db = cfg_find_db (db_name);
  if (db != NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_DATABASE_EXISTS, 1, db_name);
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      cfg_free_directory (db);
      goto error_exit;
    }

  /* have to add it to the config before calling boot_restart */
  if (cfg_read_directory (&dir, 1) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  db = cfg_add_db (&dir, db_name, db_path, log_path, NULL, server_name);
  if (db == NULL)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }
  if (db->lobfilepath == NULL)
    {
      /* assign the data volume directory */
      snprintf (lobfile_path_buf, sizeof (lobfile_path_buf), "%s%s%clobfile", LOBFILE_PATH_DEFAULT_PREFIX, db->pathname,
		PATH_SEPARATOR);
      lobfile_path_buf[PATH_MAX - 1] = '\0';
      db->lobfilepath = strdup (lobfile_path_buf);
    }

  cfg_write_directory (dir);

  cfg_added = true;

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);
  if (db_restart (arg->command_name, TRUE, db_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  if (boot_soft_rename (NULL, db_name, db_path, log_path, server_name, NULL, NULL, FALSE, FALSE, TRUE) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }

  if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }
  db_shutdown ();

  cfg_free_directory (dir);
  return EXIT_SUCCESS;

print_install_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_INSTALLDB, INSTALLDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (cfg_added)
    {
      /* got an error, have to back out the addition to the directory */
      cfg_delete_db (&dir, db_name);
      cfg_write_directory (dir);
    }
  if (dir != NULL)
    {
      cfg_free_directory (dir);
    }
  return EXIT_FAILURE;
}

/*
 * copydb() - copydb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
copydb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *src_db_name;
  const char *dest_db_name;
  const char *server_name;
  const char *db_path;
  const char *log_path;
  const char *lobfile_path;
  char lobfile_pathbuf[PATH_MAX];
  const char *ext_path;
  const char *control_file_name;
  bool overwrite, delete_src, copy_lobfile_path;

  src_db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  dest_db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 1);
  if (src_db_name == NULL || dest_db_name == NULL)
    {
      goto print_copy_usage;
    }

  server_name = utility_get_option_string_value (arg_map, COPY_SERVER_NAME_S, 0);
  db_path = utility_get_option_string_value (arg_map, COPY_FILE_PATH_S, 0);
  log_path = utility_get_option_string_value (arg_map, COPY_LOG_PATH_S, 0);
  lobfile_path = utility_get_option_string_value (arg_map, COPY_LOBFILE_PATH_S, 0);
  ext_path = utility_get_option_string_value (arg_map, COPY_EXTENTED_VOLUME_PATH_S, 0);
  control_file_name = utility_get_option_string_value (arg_map, COPY_CONTROL_FILE_S, 0);
  overwrite = utility_get_option_bool_value (arg_map, COPY_REPLACE_S);
  delete_src = utility_get_option_bool_value (arg_map, COPY_DELETE_SOURCE_S);
  copy_lobfile_path = utility_get_option_bool_value (arg_map, COPY_COPY_LOBFILE_PATH_S);

  if (utility_get_option_string_table_size (arg_map) != 2)
    {
      goto print_copy_usage;
    }

  if (lobfile_path != NULL && copy_lobfile_path == true)
    {
      goto print_copy_usage;
    }
  if (delete_src == true && lobfile_path == NULL)
    {
      copy_lobfile_path = true;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", src_db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (check_database_name (src_db_name) || check_new_database_name (dest_db_name))
    {
      goto error_exit;
    }

  if (strcmp (src_db_name, dest_db_name) == 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COPYDB, COPYDB_MSG_IDENTICAL));
      goto error_exit;
    }

  /* tuning system parameters */
  sysprm_set_force (PRM_ID_PB_NBUFFERS, "1024");

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);

  if (db_restart (arg->command_name, TRUE, src_db_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  if (copy_lobfile_path)
    {
      const char *s = boot_get_lobfile_path ();
      if (*s != '\0')
	{
	  lobfile_path = strcpy (lobfile_pathbuf, s);
	}
    }
  if (boot_copy (src_db_name, dest_db_name, db_path, log_path, lobfile_path, server_name, ext_path, control_file_name,
		 overwrite) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }
  if (delete_src)
    {
      boot_delete (src_db_name, true);
    }
  er_final (ER_ALL_FINAL);

  return EXIT_SUCCESS;

print_copy_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COPYDB, COPYDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  er_final (ER_ALL_FINAL);

  return EXIT_FAILURE;
}

/*
 * optimizedb_update_class_statistics () - update one class the way UPDATE STATISTICS ON <class> does
 *   return: NO_ERROR or error code
 *   class_mop(in): the class to update
 *   no_histogram(in): true iff --no-histogram; the class statistics are updated and the existing
 *                     histograms are left as they are
 *
 * Mirrors the single-class branch of do_update_stats () -- keep the two in step. The all-columns
 * histogram build refreshes the class statistics from its own scan (a class without a histogrammable
 * column is handled inside the helper and still returns NO_ERROR), so it runs first and the plain
 * statistics update is used only WITH NO HISTOGRAM. ER_OBJ_INVALID_ARGUMENTS is tolerated for parity
 * with do_update_stats (); the all-columns path does not return it today.
 */
static int
optimizedb_update_class_statistics (DB_OBJECT * class_mop, bool no_histogram)
{
  int error = NO_ERROR;

  if (!no_histogram)
    {
      PT_HISTOGRAM_INFO histogram_info;
      int hist_skipped = 0;
      int save;

      histogram_info.target_table_spec = NULL;
      histogram_info.target_columns = NULL;
      histogram_info.bucket_count = -1;	/* default_histogram_bucket_count */
      histogram_info.with_fullscan = false;	/* STATS_WITH_SAMPLING, as optimizedb always did */
      histogram_info.random_seed = 0;

      AU_SAVE_AND_DISABLE (save);
      error = update_or_drop_histogram_helper (NULL, class_mop, true /* quiet */ , &histogram_info,
					       DO_HISTOGRAM_CREATE, &hist_skipped);
      AU_RESTORE (save);

      if (error == NO_ERROR)
	{
	  /* the histogram scan refreshed the class statistics as well */
	  return NO_ERROR;
	}
      if (error != ER_OBJ_INVALID_ARGUMENTS)
	{
	  return error;
	}
      /* parity with do_update_stats (): fall through to the plain statistics update */
    }

  return sm_update_statistics (class_mop, STATS_WITH_SAMPLING);
}

/*
 * optimizedb() - optimizedb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
optimizedb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *db_name;
  const char *class_name;
  const char *skip_list;
  const char *names;
  bool no_histogram;
  char *names_buf = NULL;
  DB_OBJECT **class_mops = NULL;
  int n_classes = 0;
  int n_max;
  int i;
  char *name;
  char *next;

  db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (db_name == NULL)
    {
      goto print_optimize_usage;
    }

  class_name = utility_get_option_string_value (arg_map, OPTIMIZE_CLASS_NAME_S, 0);
  no_histogram = utility_get_option_bool_value (arg_map, OPTIMIZE_NO_HISTOGRAM_S);
  skip_list = utility_get_option_string_value (arg_map, OPTIMIZE_NO_HISTOGRAM_CLASSES_S, 0);

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_optimize_usage;
    }

  if (class_name != NULL && class_name[0] == '\0')
    {
      class_name = NULL;
    }
  if (skip_list != NULL && skip_list[0] == '\0')
    {
      goto print_optimize_usage;
    }
  /* --no-histogram-classes only has a meaning for the histogram pass of the all-classes run, which
   * -n replaces by a single class and --no-histogram turns off altogether */
  if (skip_list != NULL && (class_name != NULL || no_histogram))
    {
      goto print_optimize_usage;
    }

  if (check_database_name (db_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);
  if (db_restart (arg->command_name, TRUE, db_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  /* resolve the class names given on the command line: the -n class, taken as one name as before (an
   * identifier may itself contain a comma, e.g. [a,b]), or the comma-separated classes to leave out of
   * the histogram build. Both follow the -n rules (owner-qualified name, dba's system classes by their
   * bare name) and an unknown name is an error, not a silent skip */
  names = (class_name != NULL) ? class_name : skip_list;
  if (names != NULL)
    {
      n_max = 1;
      for (const char *p = names; *p != '\0'; p++)
	{
	  if (*p == ',')
	    {
	      n_max++;
	    }
	}

      names_buf = strdup (names);
      class_mops = (DB_OBJECT **) malloc (sizeof (DB_OBJECT *) * n_max);
      if (names_buf == NULL || class_mops == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) (strlen (names) + 1 + sizeof (DB_OBJECT *) * n_max));
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  goto error_exit_shutdown;
	}

      for (name = names_buf; name != NULL; name = next)
	{
	  const char *class_name_p = NULL;
	  const char *class_name_only = NULL;
	  char owner_name[DB_MAX_USER_LENGTH] = { '\0' };
	  char *comma = (skip_list != NULL) ? strchr (name, ',') : NULL;

	  next = NULL;
	  if (comma != NULL)
	    {
	      *comma = '\0';
	      next = comma + 1;
	    }
	  if (name[0] == '\0')
	    {
	      /* "a,,b" or a trailing comma */
	      db_shutdown ();
	      goto print_optimize_usage;
	    }

	  if (utility_check_class_name (name) != NO_ERROR)
	    {
	      goto error_exit_shutdown;
	    }

	  sm_qualifier_name (name, owner_name, DB_MAX_USER_LENGTH);
	  class_name_only = sm_remove_qualifier_name (name);
	  if (strcasecmp (owner_name, "dba") == 0 && sm_check_system_class_by_name (class_name_only))
	    {
	      class_name_p = class_name_only;
	    }
	  else
	    {
	      class_name_p = name;
	    }

	  assert (n_classes < n_max);
	  class_mops[n_classes] = db_find_class (class_name_p);
	  if (class_mops[n_classes] == NULL)
	    {
	      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	      goto error_exit_shutdown;
	    }
	  if (skip_list != NULL && !db_is_class (class_mops[n_classes]))
	    {
	      /* a view (or any non-class) has no histogram to leave out; -n keeps its old lenient behaviour */
	      PRINT_AND_LOG_ERR_MSG ("%s: not a class\n", name);
	      goto error_exit_shutdown;
	    }
	  /* the same class listed twice counts once, or the not-top-level warning would over-report */
	  for (i = 0; i < n_classes; i++)
	    {
	      if (OID_EQ (WS_OID (class_mops[i]), WS_OID (class_mops[n_classes])))
		{
		  break;
		}
	    }
	  if (i == n_classes)
	    {
	      n_classes++;
	    }
	}
    }

  if (class_name != NULL)
    {
      /* one class: same order as UPDATE STATISTICS ON <class> [WITH NO HISTOGRAM] */
      if (db_is_class (class_mops[0]) && optimizedb_update_class_statistics (class_mops[0], no_histogram) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  goto error_exit_shutdown;
	}
    }
  else
    {
      /* all classes: class statistics for every class, histograms for all but the excluded ones */
      if (sm_update_all_statistics (STATS_WITH_SAMPLING, 0, no_histogram, class_mops, n_classes) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  goto error_exit_shutdown;
	}
    }
  if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit_shutdown;
    }
  db_shutdown ();
  free_and_init (names_buf);
  free_and_init (class_mops);

  return EXIT_SUCCESS;

print_optimize_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_OPTIMIZEDB, OPTIMIZEDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
  goto error_exit;

error_exit_shutdown:
  db_shutdown ();

error_exit:
  free_and_init (names_buf);
  free_and_init (class_mops);
  return EXIT_FAILURE;
}

typedef enum
{
  DIAGDUMP_ALL = -1,
  DIAGDUMP_FILE_TABLES = 1,
  DIAGDUMP_FILE_CAPACITIES,
  DIAGDUMP_HEAP_CAPACITIES,
  DIAGDUMP_INDEX_CAPACITIES,
  DIAGDUMP_CLASSNAMES,
  DIAGDUMP_DISK_BITMAPS,
  DIAGDUMP_CATALOG,
  DIAGDUMP_LOG,
  DIAGDUMP_HEAP,
  DIAGDUMP_END_OF_OPTION
} DIAGDUMP_TYPE;

/*
 * diagdb_read_answer () - read the answer to a log dump question of diagdb, a whitespace-delimited word,
 *                         off the standard input
 *   return: true if an answer was read; false, with a message, if the standard input has no more input or the
 *           answer is too long
 *   answer(out): the answer
 *   answer_size(in): the size of answer
 */
static bool
diagdb_read_answer (char *answer, int answer_size)
{
  char format[16];
  int c;

  fflush (stdout);

  snprintf (format, sizeof (format), "%%%ds", answer_size - 1);
  if (scanf (format, answer) != 1)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB, DIAGDB_MSG_NO_MORE_INPUT));
      return false;
    }

  if (strlen (answer) == answer_size - 1)
    {
      /* the answer filled the buffer: it is too long unless the word ends here */
      c = getchar ();
      if (c != EOF)
	{
	  ungetc (c, stdin);
	  if (!char_isspace (c))
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB,
						     DIAGDB_MSG_INVALID_INPUT), answer);
	      return false;
	    }
	}
    }

  return true;
}

/*
 * diagdb_ask_int () - ask a log dump question of diagdb whose answer is an int
 *   return: true if the answer is an int; false, with a message, otherwise
 *   question(in): the question
 *   value(out): the answer
 */
static bool
diagdb_ask_int (const char *question, int *value)
{
  char answer[DIAGDB_ANSWER_SIZE];

  printf ("%s", question);
  if (!diagdb_read_answer (answer, sizeof (answer)))
    {
      return false;
    }

  if (parse_int (value, answer, 10) != 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB, DIAGDB_MSG_INVALID_INPUT),
			     answer);
      return false;
    }

  return true;
}

/*
 * diagdb_ask_bigint () - ask a log dump question of diagdb whose answer is a bigint
 *   return: true if the answer is a bigint; false, with a message, otherwise
 *   question(in): the question
 *   value(out): the answer
 */
static bool
diagdb_ask_bigint (const char *question, INT64 * value)
{
  char answer[DIAGDB_ANSWER_SIZE];

  printf ("%s", question);
  if (!diagdb_read_answer (answer, sizeof (answer)))
    {
      return false;
    }

  if (parse_bigint (value, answer, 10) != 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB, DIAGDB_MSG_INVALID_INPUT),
			     answer);
      return false;
    }

  return true;
}

/*
 * diagdb() - diagdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
diagdb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *db_name;
  const char *output_file = NULL;
  const char *class_name;
  FILE *infp = NULL;
  FILE *outfp = NULL;
  bool is_emergency = false;
  bool need_db_shutdown = false;
  DIAGDUMP_TYPE diag;
  THREAD_ENTRY *thread_p;
  int error_code = NO_ERROR;
  char *class_list_file;

  db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (db_name == NULL)
    {
      goto print_diag_usage;
    }

  is_emergency = utility_get_option_bool_value (arg_map, DIAG_EMERGENCY_S);
  if (is_emergency)
    {
      sysprm_set_force (PRM_ID_DISABLE_VACUUM, "yes");
      sysprm_set_force (PRM_ID_FORCE_RESTART_TO_SKIP_RECOVERY, "yes");
    }

  output_file = utility_get_option_string_value (arg_map, DIAG_OUTPUT_FILE_S, 0);
  if (output_file == NULL)
    {
      outfp = stdout;
    }
  else
    {
      outfp = fopen (output_file, "w");
      if (outfp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB, DIAGDB_MSG_BAD_OUTPUT),
				 output_file);
	  goto error_exit;
	}
    }

  class_name = utility_get_option_string_value (arg_map, DIAG_CLASS_NAME_S, 0);

  class_list_file = utility_get_option_string_value (arg_map, DIAG_INPUT_FILE_S, 0);

  diag = (DIAGDUMP_TYPE) utility_get_option_int_value (arg_map, DIAG_DUMP_TYPE_S);

  if (diag != DIAGDUMP_LOG && utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_diag_usage;
    }

  if (diag != DIAGDUMP_HEAP && (class_name != NULL || class_list_file != NULL))
    {
      goto print_diag_usage;
    }

  if (class_name && class_list_file)
    {
      fprintf (stderr, "The -n and -i options cannot be used together.\n");
      goto error_exit;
    }

  if (check_database_name (db_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);
  if (db_restart (arg->command_name, TRUE, db_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  need_db_shutdown = true;

  if (diag < DIAGDUMP_ALL || diag >= DIAGDUMP_END_OF_OPTION)
    {
      goto print_diag_usage;
    }

  thread_p = thread_get_thread_entry_info ();

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_FILE_TABLES)
    {
      /* this dumps the allocated file stats */
      fprintf (outfp, "\n*** DUMP OF FILE STATISTICS ***\n");
      (void) file_tracker_dump (thread_p, outfp);
    }

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_FILE_CAPACITIES)
    {
      /* this dumps the allocated file stats */
      fprintf (outfp, "\n*** DUMP OF FILE DESCRIPTIONS ***\n");
      (void) file_tracker_dump_all_capacities (thread_p, outfp);
    }

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_HEAP_CAPACITIES)
    {
      /* this dumps lower level info about capacity of all heaps */
      fprintf (outfp, "\n*** DUMP CAPACITY OF ALL HEAPS ***\n");
      (void) file_tracker_dump_all_heap_capacities (thread_p, outfp);
    }

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_INDEX_CAPACITIES)
    {
      /* this dumps lower level info about capacity of all indices */
      fprintf (outfp, "\n*** DUMP CAPACITY OF ALL INDICES ***\n");
      (void) file_tracker_dump_all_btree_capacities (thread_p, outfp);
    }

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_CLASSNAMES)
    {
      /* this dumps the known classnames */
      fprintf (outfp, "\n*** DUMP CLASSNAMES ***\n");
      locator_dump_class_names (thread_p, outfp);
    }

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_DISK_BITMAPS)
    {
      /* this dumps lower level info about the disk */
      fprintf (outfp, "\n*** DUMP OF DISK STATISTICS ***\n");
      disk_dump_all (thread_p, outfp);
    }

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_CATALOG)
    {
      /* this dumps the content of catalog */
      fprintf (outfp, "\n*** DUMP OF CATALOG ***\n");
      catalog_dump (thread_p, outfp, 1);
    }

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_LOG)
    {
      /* this dumps the content of log */
      int isforward = 0, dump_npages = 0, desired_tranid = 0;
      LOG_PAGEID start_logpageid = 0;

      if (diag == DIAGDUMP_ALL || utility_get_option_string_table_size (arg_map) == 1)
	{
	  char yn[DIAGDB_ANSWER_SIZE];

	  /* stop at the first answer that cannot be read, so the questions do not repeat without end */
	  do
	    {
	      printf ("\n");
	      if (!diagdb_ask_int ("isforward (1 or 0) ? ", &isforward)
		  || !diagdb_ask_bigint ("start_logpageid (-1 for the first/last page) ? ", &start_logpageid)
		  || !diagdb_ask_int ("dump_npages (-1 for all pages) ? ", &dump_npages)
		  || !diagdb_ask_int ("desired_tranid (-1 for all transactions) ? ", &desired_tranid))
		{
		  goto error_exit;
		}
	      printf ("log_dump(%d, %lld, %d, %d) (y/n) ? ", isforward, (long long int) start_logpageid, dump_npages,
		      desired_tranid);
	      if (!diagdb_read_answer (yn, sizeof (yn)))
		{
		  goto error_exit;
		}
	      if (yn[0] != 'y' && yn[0] != 'n')
		{
		  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB,
							 DIAGDB_MSG_INVALID_INPUT), yn);
		  goto error_exit;
		}
	    }
	  while (yn[0] != 'y');
	}
      else if (utility_get_option_string_table_size (arg_map) == 5)
	{
	  const char *cp;

	  cp = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 1);
	  if (cp != NULL)
	    {
	      isforward = atoi (cp);
	    }

	  cp = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 2);
	  if (cp != NULL)
	    {
	      start_logpageid = atoll (cp);
	    }

	  cp = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 3);
	  if (cp != NULL)
	    {
	      dump_npages = atoi (cp);
	    }

	  cp = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 4);
	  if (cp != NULL)
	    {
	      desired_tranid = atoi (cp);
	    }
	}
      else
	{
	  goto print_diag_usage;
	}
      fprintf (outfp, "\n*** DUMP OF LOG ***\n");
      xlog_dump (thread_p, outfp, isforward, start_logpageid, dump_npages, desired_tranid);
    }

  if (diag == DIAGDUMP_ALL || diag == DIAGDUMP_HEAP)
    {
      bool dump_records;
      dump_records = utility_get_option_bool_value (arg_map, DIAG_DUMP_RECORDS_S);

      if (class_name != NULL)
	{
	  if (!sm_check_system_class_by_name (class_name))
	    {
	      if (utility_check_class_name (class_name) != NO_ERROR)
		{
		  goto error_exit;
		}
	    }
	  if (utility_check_class_is_vclass (class_name) != NO_ERROR)
	    {
	      goto error_exit;
	    }
	  error_code = heap_dump_heap_file (thread_p, outfp, dump_records, class_name);
	  if (error_code != NO_ERROR)
	    {
	      if (error_code == ER_LC_UNKNOWN_CLASSNAME)
		{
		  PRINT_AND_LOG_ERR_MSG (msgcat_message
					 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB, DIAGDB_MSG_UNKNOWN_CLASS),
					 class_name);
		}
	      goto error_exit;
	    }
	}
      else if (class_list_file != NULL)
	{
	  char input_class[SM_MAX_IDENTIFIER_LENGTH];

	  infp = fopen (class_list_file, "r");
	  if (infp == NULL)
	    {
	      perror (class_list_file);
	      goto error_exit;
	    }

	  while (fgets (input_class, SM_MAX_IDENTIFIER_LENGTH, infp) != NULL)
	    {
	      trim (input_class);

	      if (strlen (input_class) < 1)
		{
		  /* empty string */
		  continue;
		}

	      if (!sm_check_system_class_by_name (input_class))
		{
		  if (utility_check_class_name (input_class) != NO_ERROR)
		    {
		      goto error_exit;
		    }
		}
	      if (utility_check_class_is_vclass (input_class) != NO_ERROR)
		{
		  goto error_exit;
		}

	      error_code = heap_dump_heap_file (thread_p, outfp, dump_records, input_class);

	      if (error_code != NO_ERROR)
		{
		  if (error_code == ER_LC_UNKNOWN_CLASSNAME)
		    {
		      PRINT_AND_LOG_ERR_MSG (msgcat_message
					     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB,
					      DIAGDB_MSG_UNKNOWN_CLASS), input_class);
		    }
		  goto error_exit;
		}
	    }
	}
      else
	{
	  fprintf (outfp, "\n*** DUMP OF ALL HEAPS ***\n");
	  (void) file_tracker_dump_all_heap (thread_p, outfp, dump_records);
	}
    }

  db_shutdown ();

  fflush (outfp);
  if (output_file != NULL && outfp != NULL && outfp != stdout)
    {
      fclose (outfp);
    }
  if (infp != NULL)
    {
      fclose (infp);
    }

  return EXIT_SUCCESS;

print_diag_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DIAGDB, DIAGDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (need_db_shutdown)
    {
      db_shutdown ();
    }

  if (output_file != NULL && outfp != NULL && outfp != stdout)
    {
      fclose (outfp);
    }
  if (infp != NULL)
    {
      fclose (infp);
    }

  return EXIT_FAILURE;
}

/*
 * patchdb() - patchdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
patchdb (UTIL_FUNCTION_ARG * arg)
{
  char er_msg_file[PATH_MAX];
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  const char *db_name;
  const char *db_locale = NULL;
  bool recreate_log;
  int error = NO_ERROR;

  db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (db_name == NULL)
    {
      goto print_patch_usage;
    }

  recreate_log = utility_get_option_bool_value (arg_map, PATCH_RECREATE_LOG_S);

  if (recreate_log == true)
    {
      db_locale = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 1);
      if (db_locale == NULL)
	{
	  goto print_patch_usage;
	}
    }

  if (utility_get_option_string_table_size (arg_map) != (recreate_log ? 2 : 1))
    {
      goto print_patch_usage;
    }

  if (check_database_name (db_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  error = boot_emergency_patch (db_name, recreate_log, 0, db_locale, NULL);
  if (error != NO_ERROR)
    {
      fprintf (stderr, "emergency patch fail:%s\n", db_error_string (3));
      if (error == ER_LOG_TOO_SANE_TO_RECREATE)
	{
	  fprintf (stderr, "%s",
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PATCHDB, PATCHDB_RECREATE_FAILURE));
	}
      er_final (ER_ALL_FINAL);
      goto error_exit;
    }

  return EXIT_SUCCESS;

print_patch_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PATCHDB, PATCHDB_MSG_USAGE),
	   basename (arg->argv0));
error_exit:
  return EXIT_FAILURE;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * estimatedb_data() - estimatedb_data main routine
 *   return: EXIT_SUCCES/EXIT_FAILURE
 */
int
estimatedb_data (UTIL_FUNCTION_ARG * arg)
{
  /* todo: remove me */
  return -1;
}
#endif /* ENABLE_UNUSED_FUNCTION */

#if defined(ENABLE_UNUSED_FUNCTION )
/*
 * estimatedb_index() - restoredb main routine
 *   return: 0 : success
 *           non-zero : error
 */
int
estimatedb_index (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  int num_instance;
  int num_diffkeys;
  int avg_key_size;
  const char *key_type;

  int status = -1;
  int npages = 0;
  int blt_npages = 0;
  int blt_wrs_npages = 0;
  const PR_TYPE *type;
  DB_DOMAIN *domain = (DB_DOMAIN *) 0;

  if (utility_get_option_string_table_size (arg_map) != 4)
    {
      goto print_estimate_index_usage;
    }

  num_instance = atoi (utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0));
  num_diffkeys = atoi (utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 1));
  avg_key_size = atoi (utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 2));
  key_type = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 3);

  sysprm_load_and_init (NULL, NULL);
  (void) db_set_page_size (IO_DEFAULT_PAGE_SIZE, IO_DEFAULT_PAGE_SIZE);
  if (num_instance <= num_diffkeys)
    {
      num_instance = num_diffkeys;
    }
  /* Initialize domain area */
  tp_init ();

  /* Initialize tsc-timer */
  tsc_init ();

  if (key_type != NULL)
    {
      domain = pt_string_to_db_domain (key_type, (const char *) NULL);
      if (domain)
	{
	  type = domain->type;
	  if (type != NULL)
	    {
	      if (tp_valid_indextype (type->id))
		{


		  switch (type->id)
		    {
		    case DB_TYPE_BIT:
		    case DB_TYPE_VARBIT:
		    case DB_TYPE_CHAR:
		    case DB_TYPE_VARCHAR:
		      /* Do not override any information in Avg_key_size with precision information. Just make sure the
		       * input makes sense for these cases.  */
		      if (avg_key_size > domain->precision)
			{
			  /* Does not make sense to have avg_key_size bigger than precision - inform user of error.
			   * This is illegal input since the char precision defaults to 1. estimatedb_index 100000 1000
			   * 5 char */
			  status = -2;
			}
		      break;
		    default:
		      break;
		    }

		  if (status != -2)
		    {
		      /*
		       * This will call pr_estimate_size which uses the
		       * Avg_key_size and TP_DOMAIN_TYPE(domain) to really
		       * compute the correct average key size that we
		       * need to estimate the total number of pages.
		       */
		      npages =
			btree_estimate_total_numpages (NULL, num_diffkeys, avg_key_size, num_instance, &blt_npages,
						       &blt_wrs_npages);

		      fprintf (stdout,
			       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX,
						     ESTIMATEDB_INDEX_MSG_INPUT));
		      fprintf (stdout,
			       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX,
					       ESTIMATEDB_INDEX_MSG_INSTANCES), num_instance);
		      fprintf (stdout,
			       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX,
					       ESTIMATEDB_INDEX_MSG_NUMBER_KEYS), num_diffkeys);
		      fprintf (stdout,
			       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX,
					       ESTIMATEDB_INDEX_MSG_AVG_KEYSIZE), avg_key_size);
		      fprintf (stdout,
			       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX,
					       ESTIMATEDB_INDEX_MSG_KEYTYPE), key_type);
		      fflush (stdout);
		      status = 0;
		    }
		}
	    }
	}
    }

  /* Remove domain area */
#if defined (SA_MODE)
  /* the key pair table's string targets are cached domains */
  domain_type_pair_table_final ();
#endif
  tp_final ();
  switch (status)
    {
    case -1:
      fprintf (stderr,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX, ESTIMATEDB_INDEX_BAD_KEYTYPE),
	       key_type);
      break;
    case -2:
      fprintf (stderr,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX, ESTIMATEDB_INDEX_BAD_KEYLENGTH),
	       avg_key_size, domain->precision);
      break;
    case 1:
      fprintf (stderr,
	       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX,
				     ESTIMATEDB_INDEX_BAD_ARGUMENTS));
      break;
    default:
      fprintf (stdout,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX, ESTIMATEDB_INDEX_MSG_NPAGES),
	       npages);
      fprintf (stdout,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX, ESTIMATEDB_INDEX_MSG_BLT_NPAGES),
	       blt_npages);
      fprintf (stdout,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX,
			       ESTIMATEDB_INDEX_MSG_BLT_WRS_NPAGES), blt_wrs_npages);
      break;
    }
  return status;

print_estimate_index_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ESTIMATEDB_INDEX, ESTIMATEDB_INDEX_MSG_USAGE),
	   basename (arg->argv0));
  return EXIT_FAILURE;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * alterdbhost() - restoredb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
alterdbhost (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  const char *db_name;
  const char *host_name;
  int dbtxt_vdes = NULL_VOLDES;
  int log_vdes = NULL_VOLDES;
  char dbtxt_label[PATH_MAX];
  char host_name_buf[CUB_MAXHOSTNAMELEN + 1];
  DB_INFO *db = NULL;
  DB_INFO *dir = NULL;
  const char *log_prefix;
  int num_hosts;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_alterdbhost_usage;
    }

  db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (db_name == NULL)
    {
      goto print_alterdbhost_usage;
    }

  host_name = utility_get_option_string_value (arg_map, ALTERDBHOST_HOST_S, 0);
  if (check_database_name (db_name))
    {
      goto error_exit;
    }

  /* If a host was not given, assume the current host */
  if (host_name == NULL)
    {
#if 0				/* use Unix-domain socket for localhost */
      if (GETHOSTNAME (host_name_buf, CUB_MAXHOSTNAMELEN) != 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_UNABLE_TO_FIND_HOSTNAME, 1, host_name_buf);
	  goto error;
	}
#else
      strcpy (host_name_buf, "localhost");
#endif
      host_name = host_name_buf;
    }

  er_init (NULL, ER_NEVER_EXIT);

  /* get the database directory information in write mode */
  if (cfg_maycreate_get_directory_filename (dbtxt_label) == NULL
#if !defined(WINDOWS) || !defined(DONT_USE_MANDATORY_LOCK_IN_WINDOWS)
/* Temporary fix for NT file locking problem */
      || (dbtxt_vdes = fileio_mount (NULL, dbtxt_label, dbtxt_label, LOG_DBTXT_VOLID, 2, true)) == NULL_VOLDES
#endif /* !WINDOWS || !DONT_USE_MANDATORY_LOCK_IN_WINDOWS */
    )
    {
      goto error;
    }

  if (dbtxt_vdes != NULL_VOLDES)
    {
      if (cfg_read_directory_ex (dbtxt_vdes, &dir, true) != NO_ERROR)
	{
	  goto error;
	}
    }
  else
    {
      if (cfg_read_directory (&dir, true) != NO_ERROR)
	{
	  goto error;
	}
    }
  db = cfg_find_db_list (dir, db_name);
  if (db == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_UNKNOWN_DATABASE, 1, db_name);
      goto error;
    }

  /* Compose the full name of the database and find location of logs */
  log_prefix = fileio_get_base_file_name (db_name);
  COMPOSE_FULL_NAME (BO_DB_FULLNAME, sizeof (BO_DB_FULLNAME), db->pathname, db_name);

  /* System is not restarted. Read the header from disk */
  logpb_initialize_log_names (NULL, BO_DB_FULLNAME, db->logpath, log_prefix);

  /* Avoid setting errors at this moment related to existance of files. */
  if (fileio_is_volume_exist (log_Name_active) == false)
    {
      goto error;
    }

  if ((log_vdes =
       fileio_mount (NULL, BO_DB_FULLNAME, log_Name_active, LOG_DBLOG_ACTIVE_VOLID, true, false)) == NULL_VOLDES)
    {
      goto error;
    }

  if (db->hosts != NULL)
    {
      cfg_free_hosts (db->hosts);
    }
  db->hosts = cfg_get_hosts (host_name, &num_hosts, false);

  /* Dismount lgat */
  fileio_dismount (NULL, log_vdes);

#if defined(WINDOWS) && !defined(DONT_USE_MANDATORY_LOCK_IN_WINDOWS)
  /* must unlock this before we can open it again for writing */
  if (dbtxt_vdes != NULL_VOLDES)
    {
      fileio_dismount (NULL, dbtxt_vdes);
      dbtxt_vdes = NULL_VOLDES;
    }
#endif /* WINDOWS && !DONT_USE_MANDATORY_LOCK_IN_WINDOWS */
  if (dbtxt_vdes != NULL_VOLDES)
    {
      cfg_write_directory_ex (dbtxt_vdes, dir);
    }
  else
    {
      cfg_write_directory (dir);
    }

  cfg_free_directory (dir);
  if (dbtxt_vdes != NULL_VOLDES)
    {
      fileio_dismount (NULL, dbtxt_vdes);
    }

  return EXIT_SUCCESS;

error:
  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));

  /* Deallocate any allocated structures */
  if (dir != NULL)
    {
      cfg_free_directory (dir);
    }

  if (dbtxt_vdes != NULL_VOLDES)
    {
      fileio_dismount (NULL, dbtxt_vdes);
    }

  return EXIT_FAILURE;

print_alterdbhost_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ALTERDBHOST, ALTERDBHOST_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
}

/*
 * genlocale() - generate locales binary files
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
genlocale (UTIL_FUNCTION_ARG * arg)
{
  char *locale_str = NULL;
  char *input_path = NULL;
  bool is_scan_locales = false;
  bool is_verbose = false;
  LOCALE_FILE *lf = NULL;
  LOCALE_FILE *curr_lf = NULL;
  int count_loc = 0, i;
  int start_lf_pos = -1;
  int end_lf_pos = -1;
  char er_msg_file[PATH_MAX];
  int str_count = 0;
  UTIL_ARG_MAP *arg_map = NULL;
  LOCALE_DATA **ld = NULL;

  int err_status = EXIT_SUCCESS;

  assert (arg != NULL);

  arg_map = arg->arg_map;

  str_count = utility_get_option_string_table_size (arg_map);
  if (str_count == 0)
    {
      is_scan_locales = true;
      locale_str = NULL;
    }
  else if (str_count == 1)
    {
      locale_str = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
      if (locale_str == NULL)
	{
	  goto print_genlocale_usage;
	}
    }
  else
    {
      goto print_genlocale_usage;
    }

  is_verbose = utility_get_option_bool_value (arg_map, GENLOCALE_VERBOSE_S);

  input_path = utility_get_option_string_value (arg_map, GENLOCALE_INPUT_PATH_S, 0);
  if (input_path != NULL && is_scan_locales)
    {
      goto print_genlocale_usage;
    }

  /* initialization of language module for built-in locales and collations, we don't care about environment here */
  lang_init_builtin ();

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s.err", arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (locale_get_cfg_locales (&lf, &count_loc, false) != NO_ERROR)
    {
      err_status = EXIT_FAILURE;
      goto exit;
    }

  if (is_scan_locales)
    {
      if (is_verbose)
	{
	  printf ("\n\nFound %d locale files\n\n", count_loc);
	}
      start_lf_pos = 0;
      end_lf_pos = count_loc;
    }
  else
    {
      assert (locale_str != NULL);

      for (i = 0; i < count_loc; i++)
	{
	  if (strcmp (locale_str, lf[i].locale_name) == 0)
	    {
	      curr_lf = &(lf[i]);
	      start_lf_pos = i;
	      end_lf_pos = i + 1;
	      break;
	    }
	}

      if (curr_lf == NULL)
	{
	  LOG_LOCALE_ERROR (msgcat_message
			    (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GENLOCALE, GENLOCALE_MSG_INVALID_LOCALE), ER_LOC_GEN,
			    true);
	  err_status = EXIT_FAILURE;
	  goto exit;
	}

      if (input_path != NULL)
	{
	  if (curr_lf->ldml_file != NULL)
	    {
	      free (curr_lf->ldml_file);
	    }

	  curr_lf->ldml_file = strdup (input_path);
	  if (curr_lf->ldml_file == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) strlen (input_path));
	      err_status = EXIT_FAILURE;
	      goto exit;
	    }
	}
    }

  ld = (LOCALE_DATA **) malloc (count_loc * sizeof (LOCALE_DATA *));
  if (ld == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) strlen (input_path));
      err_status = EXIT_FAILURE;
      goto exit;
    }
  memset (ld, 0, count_loc * sizeof (LOCALE_DATA *));


  for (i = start_lf_pos; i < end_lf_pos; i++)
    {
      ld[i] = (LOCALE_DATA *) malloc (sizeof (LOCALE_DATA));
      if (ld[i] == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) strlen (input_path));
	  err_status = EXIT_FAILURE;
	  goto exit;
	}
      memset (ld[i], 0, sizeof (LOCALE_DATA));
    }

  for (i = start_lf_pos; i < end_lf_pos; i++)
    {
      if (locale_check_and_set_default_files (&(lf[i]), false) != NO_ERROR)
	{
	  err_status = EXIT_FAILURE;
	  goto exit;
	}

      if (is_verbose)
	{
	  printf ("*********************************\n");
	  printf ("Compile locale:\n");
	  printf ("Locale string: %s\n", lf[i].locale_name);
	  printf ("Input LDML: %s\n", lf[i].ldml_file);
	  printf ("Output Library: %s\n", lf[i].lib_file);
	}

      if (locale_compile_locale (&(lf[i]), ld[i], is_verbose) != NO_ERROR)
	{
	  err_status = EXIT_FAILURE;
	  goto exit;
	}

      if (!is_scan_locales)
	{
	  break;
	}
    }

  locale_mark_duplicate_collations (ld, start_lf_pos, end_lf_pos, is_verbose);

  if (locale_prepare_C_file () != NO_ERROR || locale_save_all_to_C_file (ld, start_lf_pos, end_lf_pos, lf) != NO_ERROR)
    {
      err_status = EXIT_FAILURE;
      goto exit;
    }

exit:

  /* Deallocate any allocated structures */
  for (i = 0; i < count_loc; i++)
    {
      if (lf[i].locale_name != NULL)
	{
	  free_and_init (lf[i].locale_name);
	}
      if (lf[i].ldml_file != NULL)
	{
	  free_and_init (lf[i].ldml_file);
	}
      if (lf[i].lib_file != NULL)
	{
	  free_and_init (lf[i].lib_file);
	}
      if (ld != NULL && ld[i] != NULL)
	{
	  locale_destroy_data (ld[i]);
	  free (ld[i]);
	}
    }

  if (ld != NULL)
    {
      free (ld);
    }

  locale_free_shared_data ();

  assert (lf != NULL);
  free_and_init (lf);

  if (err_status != EXIT_SUCCESS && er_errid () != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
    }

  return err_status;

print_genlocale_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GENLOCALE, GENLOCALE_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

  return EXIT_FAILURE;
}

/*
 * dumplocale() - generate locales binary files
 *   return: error status
 */
int
dumplocale (UTIL_FUNCTION_ARG * arg)
{
  char *locale_str = NULL;
  char *input_path = NULL;
  char *alphabet_type = NULL;
  LANG_LOCALE_DATA lld;
  void *loclib_handle = NULL;
  LOCALE_FILE *lf = NULL;
  LOCALE_FILE lf_one;
  int dl_settings = 0;
  int str_count, i, count_loc, loc_index;
  int start_value = 0;
  int end_value = 0;
  UTIL_ARG_MAP *arg_map = NULL;
  int err_status = NO_ERROR;

  assert (arg != NULL);
  arg_map = arg->arg_map;

  str_count = utility_get_option_string_table_size (arg_map);

  locale_str = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);

  input_path = utility_get_option_string_value (arg_map, DUMPLOCALE_INPUT_PATH_S, 0);

  if (utility_get_option_bool_value (arg_map, DUMPLOCALE_CALENDAR_S))
    {
      dl_settings |= DUMPLOCALE_IS_CALENDAR;
    }

  if (utility_get_option_bool_value (arg_map, DUMPLOCALE_NUMBERING_S))
    {
      dl_settings |= DUMPLOCALE_IS_NUMBERING;
    }

  alphabet_type = utility_get_option_string_value (arg_map, DUMPLOCALE_ALPHABET_S, 0);
  if (alphabet_type != NULL)
    {
      if (strcmp (alphabet_type, DUMPLOCALE_ALPHABET_LOWER_S) == 0
	  || strcmp (alphabet_type, DUMPLOCALE_ALPHABET_LOWER_L) == 0)
	{
	  dl_settings |= DUMPLOCALE_IS_ALPHABET;
	  dl_settings |= DUMPLOCALE_IS_ALPHABET_LOWER;
	  dl_settings &= ~DUMPLOCALE_IS_ALPHABET_UPPER;
	}
      else if (strcmp (alphabet_type, DUMPLOCALE_ALPHABET_UPPER_S) == 0
	       || strcmp (alphabet_type, DUMPLOCALE_ALPHABET_UPPER_L) == 0)
	{
	  dl_settings |= DUMPLOCALE_IS_ALPHABET;
	  dl_settings &= ~DUMPLOCALE_IS_ALPHABET_LOWER;
	  dl_settings |= DUMPLOCALE_IS_ALPHABET_UPPER;
	}
      else if (strcmp (alphabet_type, DUMPLOCALE_ALPHABET_ALL_CASING) == 0)
	{
	  dl_settings |= DUMPLOCALE_IS_ALPHABET;
	  dl_settings |= DUMPLOCALE_IS_ALPHABET_LOWER;
	  dl_settings |= DUMPLOCALE_IS_ALPHABET_UPPER;
	}
    }

  alphabet_type = NULL;
  /* check if --identifier-alphabet is set. */
  alphabet_type = utility_get_option_string_value (arg_map, DUMPLOCALE_IDENTIFIER_ALPHABET_S, 0);
  if (alphabet_type != NULL)
    {
      if (strcmp (alphabet_type, DUMPLOCALE_ALPHABET_LOWER_S) == 0
	  || strcmp (alphabet_type, DUMPLOCALE_ALPHABET_LOWER_L) == 0)
	{
	  dl_settings |= DUMPLOCALE_IS_IDENTIFIER_ALPHABET;
	  dl_settings |= DUMPLOCALE_IS_IDENTIFIER_ALPHABET_LOWER;
	  dl_settings &= ~DUMPLOCALE_IS_IDENTIFIER_ALPHABET_UPPER;
	}
      else if (strcmp (alphabet_type, DUMPLOCALE_ALPHABET_UPPER_S) == 0
	       || strcmp (alphabet_type, DUMPLOCALE_ALPHABET_UPPER_L) == 0)
	{
	  dl_settings |= DUMPLOCALE_IS_IDENTIFIER_ALPHABET;
	  dl_settings &= ~DUMPLOCALE_IS_IDENTIFIER_ALPHABET_LOWER;
	  dl_settings |= DUMPLOCALE_IS_IDENTIFIER_ALPHABET_UPPER;
	}
      else if (strcmp (alphabet_type, DUMPLOCALE_ALPHABET_ALL_CASING) == 0)
	{
	  dl_settings |= DUMPLOCALE_IS_IDENTIFIER_ALPHABET;
	  dl_settings |= DUMPLOCALE_IS_IDENTIFIER_ALPHABET_LOWER;
	  dl_settings |= DUMPLOCALE_IS_IDENTIFIER_ALPHABET_UPPER;
	}
    }

  if (utility_get_option_bool_value (arg_map, DUMPLOCALE_COLLATION_S))
    {
      dl_settings |= DUMPLOCALE_IS_COLLATION_CP_ORDER;
    }

  if (utility_get_option_bool_value (arg_map, DUMPLOCALE_WEIGHT_ORDER_S))
    {
      dl_settings |= DUMPLOCALE_IS_COLLATION_WEIGHT_ORDER;
    }
  start_value = utility_get_option_int_value (arg_map, DUMPLOCALE_START_VALUE_S);
  end_value = utility_get_option_int_value (arg_map, DUMPLOCALE_END_VALUE_S);

  if (utility_get_option_bool_value (arg_map, DUMPLOCALE_NORMALIZATION_S))
    {
      dl_settings |= DUMPLOCALE_IS_NORMALIZATION;
    }

  if (utility_get_option_bool_value (arg_map, DUMPLOCALE_CONSOLE_CONV_S))
    {
      dl_settings |= DUMPLOCALE_IS_TEXT_CONV;
    }

  /* Check command line arguments for incompatibilities. */
  if (locale_str != NULL && input_path != NULL)
    {
      err_status = ER_LOC_GEN;
      LOG_LOCALE_ERROR (msgcat_message
			(MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DUMPLOCALE, DUMPLOCALE_MSG_INCOMPAT_INPUT_SEL),
			ER_LOC_GEN, true);
      goto print_dumplocale_usage;
    }
  if (start_value > end_value)
    {
      err_status = ER_LOC_GEN;
      LOG_LOCALE_ERROR (msgcat_message
			(MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DUMPLOCALE, DUMPLOCALE_MSG_INVALID_CP_RANGE), ER_LOC_GEN,
			true);
      goto print_dumplocale_usage;
    }

  /* Start the dumping process. */
  /* Prepare the locale file(s) to be dumped. */
  memset (&lf_one, 0, sizeof (LOCALE_FILE));
  memset (&lld, 0, sizeof (LANG_LOCALE_DATA));

  if (locale_str != NULL)
    {
      /* Find binary file corresponding to the selected locale. */
      count_loc = 1;
      lf = &lf_one;
      if (locale_str == NULL || strlen (locale_str) > LOC_LOCALE_STR_SIZE)
	{
	  err_status = ER_LOC_INIT;
	  LOG_LOCALE_ERROR (msgcat_message
			    (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DUMPLOCALE, DUMPLOCALE_MSG_INVALID_LOCALE),
			    err_status, true);
	  goto error;
	}
      lf->locale_name = strdup (locale_str);
      if (lf->locale_name == NULL)
	{
	  err_status = ER_LOC_INIT;
	  LOG_LOCALE_ERROR ("memory allocation failed", err_status, true);
	  goto error;
	}
      err_status = locale_check_and_set_default_files (lf, true);
    }
  else
    {
      /* Parse cubrid_locales.txt and select all locale files. */
      err_status = locale_get_cfg_locales (&lf, &count_loc, false);
    }

  if (err_status != NO_ERROR)
    {
      goto error;
    }

  if (input_path != NULL)
    {
      /* set lib file in all locales */
      for (i = 0; i < count_loc; i++)
	{
	  if (lf[i].lib_file != NULL)
	    {
	      free_and_init (lf[i].lib_file);
	    }

	  lf[i].lib_file = strdup (input_path);
	  if (lf[i].lib_file == NULL)
	    {
	      err_status = ER_LOC_INIT;
	      LOG_LOCALE_ERROR ("memory allocation failed", err_status, true);
	      goto error;
	    }
	}
    }

  /* Do the actual dumping. */
  for (loc_index = 0; loc_index < count_loc; loc_index++)
    {
      err_status = locale_check_and_set_default_files (&(lf[loc_index]), true);
      if (err_status != NO_ERROR)
	{
	  goto error;
	}

      memset (&lld, 0, sizeof (LANG_LOCALE_DATA));

      err_status = lang_load_library (lf[loc_index].lib_file, &loclib_handle);

      if (err_status != NO_ERROR)
	{
	  goto error;
	}

      err_status = lang_locale_data_load_from_lib (&lld, loclib_handle, &(lf[loc_index]), true);
      if (err_status != NO_ERROR)
	{
	  goto error;
	}
      err_status = locale_dump (&lld, &(lf[loc_index]), dl_settings, start_value, end_value);
      if (err_status != NO_ERROR)
	{
	  goto error;
	}

      if (((dl_settings & DUMPLOCALE_IS_COLLATION_CP_ORDER) != 0)
	  || ((dl_settings & DUMPLOCALE_IS_COLLATION_WEIGHT_ORDER) != 0))
	{
	  err_status =
	    locale_dump_lib_collations (loclib_handle, &(lf[loc_index]), dl_settings, start_value, end_value);

	  if (err_status != NO_ERROR)
	    {
	      goto error;
	    }
	}

      if (lld.txt_conv != NULL && lld.txt_conv->init_conv_func == NULL)
	{
	  free (lld.txt_conv);
	  lld.txt_conv = NULL;
	}

#if defined(WINDOWS)
      FreeLibrary ((HMODULE) loclib_handle);
#else
      dlclose (loclib_handle);
#endif
    }

error:
  for (i = 0; i < count_loc; i++)
    {
      if (lf[i].lib_file != NULL)
	{
	  free (lf[i].lib_file);
	}
      if (lf[i].ldml_file != NULL)
	{
	  free (lf[i].ldml_file);
	}
      if (lf[i].locale_name != NULL)
	{
	  free (lf[i].locale_name);
	}
    }

  if (lf != &lf_one)
    {
      free (lf);
      lf = NULL;
    }

  /*
   * Text conversions having init_conv_func not NULL are built-in.
   * They can't be deallocates, as they are static constants.
   */
  if (lld.txt_conv != NULL && lld.txt_conv->init_conv_func == NULL)
    {
      free (lld.txt_conv);
      lld.txt_conv = NULL;
    }

  return err_status;

print_dumplocale_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DUMPLOCALE, DUMPLOCALE_MSG_USAGE),
	   basename (arg->argv0));

  return EXIT_FAILURE;
}

/*
 * synccolldb() - sync_collations main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
synccolldb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *db_name;
  int status = EXIT_SUCCESS;
  bool is_check, is_force, is_sync = true;
  int db_obs_coll_cnt = 0;
  int new_sys_coll_cnt = 0;

  db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (db_name == NULL)
    {
      goto print_sync_collations_usage;
    }

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_sync_collations_usage;
    }

  is_check = utility_get_option_bool_value (arg_map, SYNCCOLL_CHECK_S);
  is_force = utility_get_option_bool_value (arg_map, SYNCCOLL_FORCESYNC_S);

  if (is_check && is_force)
    {
      goto print_sync_collations_usage;
    }

  if (is_check || is_force)
    {
      is_sync = false;
    }

  if (check_database_name (db_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);
  if (db_restart (arg->command_name, TRUE, db_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  if (is_check || is_sync)
    {
      status = synccoll_check (db_name, &db_obs_coll_cnt, &new_sys_coll_cnt);
      if (status != EXIT_SUCCESS)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  goto exit;
	}

      if (!is_sync && (db_obs_coll_cnt != 0 || new_sys_coll_cnt != 0))
	{
	  /* return error if synchronization is required */
	  status = EXIT_FAILURE;
	  goto exit;
	}
    }

  if (is_sync || is_force)
    {
      char yn[2] = { 0, 0 };

      if (!is_force && db_obs_coll_cnt == 0 && new_sys_coll_cnt == 0)
	{
	  /* message SYNCCOLLDB_MSG_SYNC_NOT_NEEDED displayed in 'synccoll_check' */
	  goto exit;
	}

      if (!is_force)
	{
	  fprintf (stdout,
		   "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB,
					 SYNCCOLLDB_MSG_SYNC_CONTINUE));
	  scanf ("%1s", yn);
	  if (yn[0] != 'y')
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_SYNC_ABORT));
	      goto exit;
	    }
	}

      status = synccoll_force ();
      if (status != EXIT_SUCCESS)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  db_abort_transaction ();
	  fprintf (stdout,
		   "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_SYNC_ABORT));
	  goto exit;
	}
      else if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  status = EXIT_FAILURE;
	}
      else
	{
	  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_SYNC_OK),
		   CT_COLLATION_NAME);
	}
    }

exit:
  db_shutdown ();

  return status;

print_sync_collations_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
}

/*
 * synccoll_check() - sync_collations check
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
static int
synccoll_check (const char *db_name, int *db_obs_coll_cnt, int *new_sys_coll_cnt)
{
#define FILE_STMT_NAME "cubrid_synccolldb_"

  LANG_COLL_COMPAT *db_collations = NULL;
  const LANG_COLL_COMPAT *db_coll;
  LANG_COLLATION *lc;
  FILE *f_stmt = NULL;
  char f_stmt_name[PATH_MAX];
  int sys_coll_found[LANG_MAX_COLLATIONS] = { 0 };
  int sys_coll_found_cnt = 0;
  int i, db_coll_cnt;
  int status = EXIT_SUCCESS;
  int db_status;
  bool need_manual_sync = false;
  THREAD_ENTRY *thread_p;

  assert (db_name != NULL);
  assert (db_obs_coll_cnt != NULL);
  assert (new_sys_coll_cnt != NULL);

  *db_obs_coll_cnt = 0;
  *new_sys_coll_cnt = 0;

  thread_p = thread_get_thread_entry_info ();

  /* read all collations from DB : id, name, checksum */
  db_status = catcls_get_db_collation (thread_p, &db_collations, &db_coll_cnt);
  if (db_status != NO_ERROR)
    {
      /* db_collations is freed at exit */
      status = EXIT_FAILURE;
      goto exit;
    }

  assert (db_collations != NULL);

  snprintf (f_stmt_name, PATH_MAX, FILE_STMT_NAME "%s.sql", db_name);

  f_stmt = fopen (f_stmt_name, "wt");
  if (f_stmt == NULL)
    {
      fprintf (stderr,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GENERIC, MSGCAT_UTIL_GENERIC_BAD_OUTPUT_FILE),
	       f_stmt_name);
      goto exit;
    }

  for (i = 0; i < db_coll_cnt; i++)
    {
      int j;
      bool is_obs_coll = false;
      bool check_atts = false;
      bool check_views = false;
      bool check_triggers = false;
      bool check_func_index = false;
      bool check_tables = false;

      db_coll = &(db_collations[i]);

      assert (db_coll->coll_id >= 0 && db_coll->coll_id < LANG_MAX_COLLATIONS);

      for (j = 0; j < LANG_MAX_COLLATIONS; j++)
	{
	  lc = lang_get_collation (j);
	  if (strcmp (db_coll->coll_name, lc->coll.coll_name) == 0)
	    {
	      sys_coll_found[j] = 1;
	      sys_coll_found_cnt++;
	      break;
	    }
	}

      /* check if same collation */
      lc = lang_get_collation (db_coll->coll_id);
      assert (lc != NULL);

      if (lc->coll.coll_id != db_coll->coll_id || lc->codeset != db_coll->codeset
	  || strcasecmp (lc->coll.checksum, db_coll->checksum) != 0)
	{
	  check_tables = true;
	  check_views = true;
	  check_atts = true;
	  check_triggers = true;
	  check_func_index = true;
	  is_obs_coll = true;
	}
      else if (strcmp (lc->coll.coll_name, db_coll->coll_name))
	{
	  check_tables = true;
	  check_views = true;
	  check_triggers = true;
	  is_obs_coll = true;
	  check_func_index = true;
	}

      if (is_obs_coll)
	{
	  (*db_obs_coll_cnt)++;
	  fprintf (stdout, "----------------------------------------\n");
	  fprintf (stdout, "----------------------------------------\n");
	  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_OBS_COLL),
		   db_coll->coll_name, db_coll->coll_id);
	}

      if (check_tables)
	{
	  db_status = synccoll_check_tables (db_coll, f_stmt, &need_manual_sync);
	  if (db_status != NO_ERROR)
	    {
	      status = EXIT_FAILURE;
	      goto exit;
	    }
	}

      if (check_atts)
	{
	  db_status = synccoll_check_foreign_keys (db_coll, f_stmt, &need_manual_sync);
	  if (db_status != NO_ERROR)
	    {
	      status = EXIT_FAILURE;
	      goto exit;
	    }

	  db_status = synccoll_check_attrs (db_coll, f_stmt, &need_manual_sync);
	  if (db_status != NO_ERROR)
	    {
	      status = EXIT_FAILURE;
	      goto exit;
	    }
	}

      if (check_views)
	{
	  db_status = synccoll_check_views (db_coll, f_stmt, &need_manual_sync);
	  if (db_status != NO_ERROR)
	    {
	      status = EXIT_FAILURE;
	      goto exit;
	    }
	}

      if (check_triggers)
	{
	  db_status = synccoll_check_triggers (db_coll, f_stmt, &need_manual_sync);
	  if (db_status != NO_ERROR)
	    {
	      status = EXIT_FAILURE;
	      goto exit;
	    }
	}

      if (check_func_index)
	{
	  db_status = synccoll_check_function_indexes (db_coll, f_stmt, &need_manual_sync);
	  if (db_status != NO_ERROR)
	    {
	      status = EXIT_FAILURE;
	      goto exit;
	    }
	}
    }

  fprintf (stdout, "----------------------------------------\n");
  fprintf (stdout, "----------------------------------------\n");
  if (*db_obs_coll_cnt == 0)
    {
      fprintf (stdout,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_REPORT_DB_OBS_OK),
	       db_name);
    }
  else
    {
      fprintf (stdout,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_REPORT_DB_OBS_NOK),
	       *db_obs_coll_cnt);
      if (need_manual_sync)
	{
	  fprintf (stdout,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_REPORT_SQL_FILE),
		   f_stmt_name);
	}
    }

  if (!need_manual_sync)
    {
      if (f_stmt != NULL)
	{
	  fclose (f_stmt);
	  f_stmt = NULL;
	}
      remove (f_stmt_name);
    }

  if (lang_collation_count () != sys_coll_found_cnt)
    {
      fprintf (stdout,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_REPORT_NEW_COLL),
	       lang_collation_count () - sys_coll_found_cnt);

      for (i = 0; i < LANG_MAX_COLLATIONS; i++)
	{
	  if (sys_coll_found[i] == 1)
	    {
	      continue;
	    }

	  lc = lang_get_collation (i);
	  if (lc->coll.coll_id == LANG_COLL_DEFAULT)
	    {
	      assert (i != 0);
	      continue;
	    }

	  assert (sys_coll_found[i] == 0);
	  /* system collation was not found in DB */
	  fprintf (stdout, "%s\n", lc->coll.coll_name);
	  (*new_sys_coll_cnt)++;
	}
      fprintf (stdout, "\n");
    }

  if (*db_obs_coll_cnt == 0 && *new_sys_coll_cnt == 0)
    {
      fprintf (stdout,
	       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB,
				     SYNCCOLLDB_MSG_REPORT_NOT_NEEDED));
    }
  else
    {
      fprintf (stdout,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_REPORT_SYNC_REQUIRED),
	       db_name);
    }

  fprintf (stdout, "----------------------------------------\n");
  fprintf (stdout, "----------------------------------------\n");

exit:
  if (f_stmt != NULL)
    {
      fclose (f_stmt);
      f_stmt = NULL;
    }

  if (db_collations != NULL)
    {
      db_private_free (thread_p, db_collations);
    }

  return status;

#undef FILE_STMT_NAME
}

static int
synccoll_check_tables (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync)
{
#define QUERY_BUF_SIZE 1024

  char query[QUERY_BUF_SIZE] = { 0 };
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE value;
  DB_VALUE class_name_val;
  DB_VALUE owner_name_val;
  int error = NO_ERROR;

  memset (&query_error, 0, sizeof (DB_QUERY_ERROR));

  db_make_null (&value);
  db_make_null (&class_name_val);
  db_make_null (&owner_name_val);

  /* get table names having collation; do not include partition sub-classes */

  // *INDENT-OFF*
  sprintf (query,
	"SELECT "
	  "[c].[class_type] AS [class_type], "
	  "[c].[is_system_class] AS [is_system_class], "
	  "[c].[class_name] AS [class_name], "
	  "LOWER ([c].[owner].[name]) AS [owner_name] "
	"FROM "
	  "[_db_class] AS [c] "
	  "LEFT OUTER JOIN [_db_partition] AS [p] "
	    "ON [p].[class_of] = [c] AND [p].[pname] IS NOT NULL "
	"WHERE "
	  "[c].[collation_id] = %d "
	  "AND [p].[pname] IS NULL",
	db_coll->coll_id);
  // *INDENT-ON*

  error = db_compile_and_execute_local (query, &query_result, &query_error);
  if (error < 0)
    {
      goto exit;
    }

  error = db_query_first_tuple (query_result);
  if (error != DB_CURSOR_SUCCESS)
    {
      if (error == DB_CURSOR_END)
	{
	  error = NO_ERROR;
	}
      else
	{
	  ASSERT_ERROR ();
	}

      goto exit;
    }

  fprintf (stdout, "----------------------------------------\n");
  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_CLASS_OBS_COLL),
	   db_coll->coll_name);

  do
    {
      int class_type = SM_CLASS_CT;
      int is_system_class = 0;
      const char *class_name = NULL;
      const char *owner_name = NULL;

      /* class_type */
      error = db_query_get_tuple_value (query_result, 0, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      class_type = db_get_int (&value);
      db_value_clear (&value);

      if (class_type != SM_CLASS_CT)
	{
	  continue;
	}

      /* is_system_class */
      error = db_query_get_tuple_value (query_result, 1, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      is_system_class = db_get_int (&value);
      db_value_clear (&value);

      /* class_name */
      error = db_query_get_tuple_value (query_result, 2, &class_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&class_name_val) == DB_TYPE_STRING);
      class_name = db_get_string (&class_name_val);

      /* owner_name */
      error = db_query_get_tuple_value (query_result, 3, &owner_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&owner_name_val) == DB_TYPE_STRING);
      owner_name = db_get_string (&owner_name_val);

      if (is_system_class)
	{
	  fprintf (stdout, "%s\n", class_name);
	  fprintf (f_stmt, "ALTER TABLE [%s] COLLATE utf8_bin;\n", class_name);
	}
      else
	{
	  fprintf (stdout, "%s.%s\n", owner_name, class_name);
	  fprintf (f_stmt, "ALTER TABLE [%s].[%s] COLLATE utf8_bin;\n", owner_name, class_name);
	}

      *need_manual_sync = true;

      db_value_clear (&class_name_val);
      db_value_clear (&owner_name_val);
    }
  while ((error = db_query_next_tuple (query_result)) == DB_CURSOR_SUCCESS);

  if (error == DB_CURSOR_END)
    {
      error = NO_ERROR;
    }
  else
    {
      ASSERT_ERROR ();
    }

exit:
  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

exit_on_error:
  db_value_clear (&class_name_val);
  db_value_clear (&owner_name_val);

  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

#undef QUERY_BUF_SIZE
}

static int
synccoll_check_foreign_keys (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync)
{
#define QUERY_BUF_SIZE 1024

  char query[QUERY_BUF_SIZE] = { 0 };
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE value;
  DB_VALUE class_name_val;
  DB_VALUE owner_name_val;
  DB_VALUE index_name_val;

  int error = NO_ERROR;

  memset (&query_error, 0, sizeof (DB_QUERY_ERROR));

  db_make_null (&value);
  db_make_null (&class_name_val);
  db_make_null (&owner_name_val);
  db_make_null (&index_name_val);

  /* first drop foreign keys on attributes using collation; do not include partition sub-classes */

  // *INDENT-OFF*
  sprintf (query,
	"SELECT "
	  "[a].[class_of].[is_system_class] AS [is_system_class], "
	  "[a].[class_of].[class_name] AS [class_name], "
	  "LOWER ([a].[class_of].[owner].[name]) AS [owner_name], "
	  "[i].[index_name] AS [index_name] "
	"FROM "
	  "[_db_attribute] AS [a] "
	  "INNER JOIN [_db_domain] AS [d] ON [d].[object_of] = [a] "
	  "INNER JOIN [_db_index] AS [i] ON [i].[class_of] = [a].[class_of] "
	  "INNER JOIN [_db_index_key] AS [k] "
	    "ON [k].[key_attr_name] = [a].[attr_name] AND [k].[index_of] = [i] "
	  "LEFT OUTER JOIN [_db_partition] AS [p] "
	    "ON [p].[class_of] = [a].[class_of] AND [p].[pname] IS NOT NULL "
	"WHERE "
	  "[d].[collation_id] = %d "
	  "AND [i].[is_foreign_key] = 1 "
	  "AND [p].[pname] IS NULL "
	"GROUP BY "
	  "[a].[class_of].[class_name], "
	  "[i].[index_name], "
	  "[a].[class_of].[owner].[name]",
	db_coll->coll_id);
  // *INDENT-ON*

  error = db_compile_and_execute_local (query, &query_result, &query_error);
  if (error < 0)
    {
      goto exit;
    }

  error = db_query_first_tuple (query_result);
  if (error != DB_CURSOR_SUCCESS)
    {
      if (error == DB_CURSOR_END)
	{
	  error = NO_ERROR;
	}
      else
	{
	  ASSERT_ERROR ();
	}

      goto exit;
    }

  fprintf (stdout, "----------------------------------------\n");
  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_FK_OBS_COLL),
	   db_coll->coll_name);

  do
    {
      int is_system_class = 0;
      const char *class_name = NULL;
      const char *owner_name = NULL;
      const char *index_name = NULL;

      /* is_system_class */
      error = db_query_get_tuple_value (query_result, 0, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      is_system_class = db_get_int (&value);
      db_value_clear (&value);

      /* class_name */
      error = db_query_get_tuple_value (query_result, 1, &class_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&class_name_val) == DB_TYPE_STRING);
      class_name = db_get_string (&class_name_val);

      /* owner_name */
      error = db_query_get_tuple_value (query_result, 2, &owner_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&owner_name_val) == DB_TYPE_STRING);
      owner_name = db_get_string (&owner_name_val);

      /* index_name */
      error = db_query_get_tuple_value (query_result, 3, &index_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&index_name_val) == DB_TYPE_STRING);
      index_name = db_get_string (&index_name_val);

      if (is_system_class)
	{
	  fprintf (stdout, "%s | %s\n", class_name, index_name);
	  fprintf (f_stmt, "ALTER TABLE [%s] DROP FOREIGN KEY [%s];\n", class_name, index_name);
	}
      else
	{
	  fprintf (stdout, "%s.%s | %s\n", owner_name, class_name, index_name);
	  fprintf (f_stmt, "ALTER TABLE [%s].[%s] DROP FOREIGN KEY [%s];\n", owner_name, class_name, index_name);
	}

      *need_manual_sync = true;

      db_value_clear (&class_name_val);
      db_value_clear (&owner_name_val);
      db_value_clear (&index_name_val);
    }
  while ((error = db_query_next_tuple (query_result)) == DB_CURSOR_SUCCESS);

  if (error == DB_CURSOR_END)
    {
      error = NO_ERROR;
    }
  else
    {
      ASSERT_ERROR ();
    }

exit:
  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

exit_on_error:
  db_value_clear (&class_name_val);
  db_value_clear (&owner_name_val);
  db_value_clear (&index_name_val);

  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

#undef QUERY_BUF_SIZE
}

static int
synccoll_check_attrs (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync)
{
#define QUERY_BUF_SIZE 2048
#define ARRAY_DEFAULT_SIZE 10

  char query[QUERY_BUF_SIZE] = { 0 };
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE value;
  DB_VALUE unique_name_val;
  DB_VALUE class_name_val;
  DB_VALUE owner_name_val;
  DB_VALUE attr_name_val;
  DB_VALUE attr_data_type_val;
  dynamic_array *partition_array = NULL;
  int partition_array_size = 0;
  int i = 0;
  int error = NO_ERROR;

  memset (&query_error, 0, sizeof (DB_QUERY_ERROR));

  db_make_null (&value);
  db_make_null (&unique_name_val);
  db_make_null (&class_name_val);
  db_make_null (&owner_name_val);
  db_make_null (&attr_name_val);
  db_make_null (&attr_data_type_val);

  partition_array = da_create (ARRAY_DEFAULT_SIZE, DB_MAX_IDENTIFIER_LENGTH);
  if (partition_array == NULL)
    {
      ERROR_SET_ERROR (error, ER_OUT_OF_VIRTUAL_MEMORY);
      goto exit;
    }

  /* attributes having collation; do not include partition sub-classes */

  // *INDENT-OFF*
  sprintf (query,
	"SELECT "
	  "[a].[class_of].[class_type] AS [class_type], "
	  "[a].[class_of].[is_system_class] AS [is_system_class], "
	  "[a].[class_of].[unique_name] AS [unique_name], "
	  "[a].[class_of].[class_name] AS [class_name], "
	  "LOWER ([a].[class_of].[owner].[name]) AS [owner_name], "
	  "[a].[attr_name] AS [attr_name], "
	  "CASE [d].[data_type] "
	    /* VARCHAR */
	    "WHEN 4 THEN IF ([d].[prec] < 0, 'VARCHAR', CONCAT ('VARCHAR(', [d].[prec], ')')) "
	    /* CHAR */
	    "WHEN 25 THEN CONCAT ('CHAR(', [d].[prec], ')') "
	    /* ENUM */
	    "WHEN 35 THEN ("
		"SELECT "
		  /* e.g. ENUM ('A','B','C',...,'Z') */
		  "CONCAT ('ENUM (''', GROUP_CONCAT ([e].[t] SEPARATOR ''','''), ''')') "
		"FROM "
		  "TABLE ([d].[enumeration]) AS [e] ([t])"
	      ") "
	    "END AS [data_type], "
	  "CASE "
	    "WHEN LOCATE ("
		"[a].[attr_name], "
		/* 8 is the position after 'SELECT '. There is one empty string after 'SELECT'.
		 * So the attribute name comes after at least position 8. */
		"TRIM (SUBSTRING ([p].[pexpr] FROM 8 FOR (POSITION (' FROM ' IN [p].[pexpr]) - 8)))"
	      ") > 0 THEN 1 "
	    "ELSE 0 "
	    "END AS [has_partition] "
	"FROM "
	  "[_db_attribute] AS [a] "
	  "INNER JOIN [_db_domain] AS [d] ON [d].[object_of] = [a] "
	  "LEFT OUTER JOIN [_db_partition] AS [p] ON [p].[class_of] = [a].[class_of] "
	"WHERE "
	  "[d].[collation_id] = %d "
	  "AND [p].[pname] IS NULL "
	"ORDER BY "
	  "[a].[class_of].[unique_name], "
	  "[a].[attr_name]",
	db_coll->coll_id);
  // *INDENT-ON*

  error = db_compile_and_execute_local (query, &query_result, &query_error);
  if (error < 0)
    {
      goto exit;
    }

  error = db_query_first_tuple (query_result);
  if (error != DB_CURSOR_SUCCESS)
    {
      if (error == DB_CURSOR_END)
	{
	  error = NO_ERROR;
	}
      else
	{
	  ASSERT_ERROR ();
	}

      goto exit;
    }

  fprintf (stdout, "----------------------------------------\n");
  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_ATTR_OBS_COLL),
	   db_coll->coll_name);

  do
    {
      int class_type = SM_CLASS_CT;
      int is_system_class = 0;
      const char *unique_name = NULL;
      const char *class_name = NULL;
      const char *owner_name = NULL;
      const char *attr_name = NULL;
      const char *attr_data_type = NULL;
      int has_partition = 0;

      /* class_type */
      error = db_query_get_tuple_value (query_result, 0, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      class_type = db_get_int (&value);
      db_value_clear (&value);

      /* is_system_class */
      error = db_query_get_tuple_value (query_result, 1, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      is_system_class = db_get_int (&value);
      db_value_clear (&value);

      /* unique_name */
      error = db_query_get_tuple_value (query_result, 2, &unique_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&unique_name_val) == DB_TYPE_STRING);
      unique_name = db_get_string (&unique_name_val);

      /* class_name */
      error = db_query_get_tuple_value (query_result, 3, &class_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&class_name_val) == DB_TYPE_STRING);
      class_name = db_get_string (&class_name_val);

      /* owner_name */
      error = db_query_get_tuple_value (query_result, 4, &owner_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&owner_name_val) == DB_TYPE_STRING);
      owner_name = db_get_string (&owner_name_val);

      /* attr_name */
      error = db_query_get_tuple_value (query_result, 5, &attr_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&attr_name_val) == DB_TYPE_STRING);
      attr_name = db_get_string (&attr_name_val);

      /* attr_data_type */
      error = db_query_get_tuple_value (query_result, 6, &attr_data_type_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&attr_data_type_val) == DB_TYPE_STRING);
      attr_data_type = db_get_string (&attr_data_type_val);

      /* has_partition */
      error = db_query_get_tuple_value (query_result, 7, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      has_partition = db_get_int (&value);
      db_value_clear (&value);

      fprintf (stdout, "%s | %s %s\n", unique_name, attr_name, attr_data_type);

      if (class_type == SM_CLASS_CT)
	{
	  if (has_partition == 1)
	    {
	      /* class is partitioned, remove partition; we cannot change the collation of an attribute
	       * having partitions */

	      error = da_add (partition_array, unique_name);
	      if (error != NO_ERROR)
		{
		  ERROR_SET_ERROR (error, ER_OUT_OF_VIRTUAL_MEMORY);
		  goto exit_on_error;
		}

	      if (is_system_class)
		{
		  fprintf (f_stmt, "ALTER TABLE [%s] REMOVE PARTITIONING;\n", class_name);
		  fprintf (f_stmt, "ALTER TABLE [%s] MODIFY [%s] %s COLLATE utf8_bin;\n", class_name, attr_name,
			   attr_data_type);
		}
	      else
		{
		  fprintf (f_stmt, "ALTER TABLE [%s].[%s] REMOVE PARTITIONING;\n", owner_name, class_name);
		  fprintf (f_stmt, "ALTER TABLE [%s].[%s] MODIFY [%s] %s COLLATE utf8_bin;\n", owner_name, class_name,
			   attr_name, attr_data_type);
		}
	    }
	  else
	    {
	      if (is_system_class)
		{
		  fprintf (f_stmt, "ALTER TABLE [%s] MODIFY [%s] %s COLLATE utf8_bin;\n", class_name, attr_name,
			   attr_data_type);
		}
	      else
		{
		  fprintf (f_stmt, "ALTER TABLE [%s].[%s] MODIFY [%s] %s COLLATE utf8_bin;\n", owner_name, class_name,
			   attr_name, attr_data_type);
		}
	    }
	}
      else
	{
	  assert (class_type == SM_VCLASS_CT);

	  if (is_system_class)
	    {
	      fprintf (f_stmt, "DROP VIEW [%s];\n", class_name);
	    }
	  else
	    {
	      fprintf (f_stmt, "DROP VIEW [%s].[%s];\n", owner_name, class_name);
	    }
	}

      *need_manual_sync = true;

      db_value_clear (&unique_name_val);
      db_value_clear (&owner_name_val);
      db_value_clear (&class_name_val);
      db_value_clear (&attr_name_val);
      db_value_clear (&attr_data_type_val);
    }
  while ((error = db_query_next_tuple (query_result)) == DB_CURSOR_SUCCESS);

  if (error == DB_CURSOR_END)
    {
      error = NO_ERROR;
    }
  else
    {
      ASSERT_ERROR ();
    }

  partition_array_size = da_size (partition_array);
  if (partition_array_size > 0)
    {
      fprintf (stdout, "----------------------------------------\n");
      fprintf (stdout,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_PARTITION_OBS_COLL),
	       db_coll->coll_name);

      for (i = 0; i < partition_array_size; i++)
	{
	  char partition_name[DB_MAX_IDENTIFIER_LENGTH] = { 0 };

	  error = da_get (partition_array, i, partition_name);
	  if (error != NO_ERROR)
	    {
	      ERROR_SET_ERROR (error, ER_GENERIC_ERROR);
	      goto exit_on_error;
	    }

	  printf ("%s\n", partition_name);
	}
    }

exit:
  da_destroy (partition_array);

  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

exit_on_error:
  db_value_clear (&unique_name_val);
  db_value_clear (&class_name_val);
  db_value_clear (&owner_name_val);
  db_value_clear (&attr_name_val);
  db_value_clear (&attr_data_type_val);

  da_destroy (partition_array);

  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

#undef QUERY_BUF_SIZE
#undef ARRAY_DEFAULT_SIZE
}

static int
synccoll_check_views (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync)
{
#define QUERY_BUF_SIZE 1024

  char query[QUERY_BUF_SIZE] = { 0 };
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE value;
  DB_VALUE view_name_val;
  DB_VALUE owner_name_val;
  DB_VALUE query_spec_val;
  int error = NO_ERROR;

  memset (&query_error, 0, sizeof (DB_QUERY_ERROR));

  db_make_null (&value);
  db_make_null (&view_name_val);
  db_make_null (&owner_name_val);
  db_make_null (&query_spec_val);

  // *INDENT-OFF*
  sprintf (query,
	"SELECT "
	  "[q].[class_of].[is_system_class] AS [is_system_class], "
	  "[q].[class_of].[class_name] AS [view_name], "
	  "LOWER ([q].[class_of].[owner].[name]) AS [owner_name], "
	  "[q].[spec] AS [spec], "
	  "CASE WHEN [a].[class_of] IS NULL THEN 1 ELSE 0 END AS [need_check] "
	"FROM "
	  "[_db_query_spec] AS [q] "
	  "LEFT OUTER JOIN ("
	      "SELECT "
		"[a].[class_of] AS [class_of] "
	      "FROM "
		"[_db_attribute] AS [a] "
		"INNER JOIN [_db_domain] AS [d] ON [d].[object_of] = [a] "
	      "WHERE "
		"[d].[collation_id] = %d "
	      "GROUP BY "
		"[a].[class_of] "
	    ") AS [a] ON [a].[class_of] = [q].[class_of]"
	"WHERE "
	  "LOCATE ('collate %s', [q].[spec]) > 0 "
	  /* This is to distinguish between "collate utf8_de_exp" and "collate utf8_de_exp_ai_ci".
	   * This is just one example, other collations could be the target. */
	  "AND LOCATE ('collate %s', [q].[spec]) != LOCATE ('collate %s_', [q].[spec])",
	db_coll->coll_id,
	db_coll->coll_name,
	db_coll->coll_name,
	db_coll->coll_name);
  // *INDENT-ON*

  error = db_compile_and_execute_local (query, &query_result, &query_error);
  if (error < 0)
    {
      goto exit;
    }

  error = db_query_first_tuple (query_result);
  if (error != DB_CURSOR_SUCCESS)
    {
      if (error == DB_CURSOR_END)
	{
	  error = NO_ERROR;
	}
      else
	{
	  ASSERT_ERROR ();
	}

      goto exit;
    }

  fprintf (stdout, "----------------------------------------\n");
  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_VIEW_OBS_COLL),
	   db_coll->coll_name);

  do
    {
      int is_system_class = 0;
      const char *view_name = NULL;
      const char *owner_name = NULL;
      const char *query_spec = NULL;
      int need_check = 0;

      /* is_system_class */
      error = db_query_get_tuple_value (query_result, 0, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      is_system_class = db_get_int (&value);
      db_value_clear (&value);

      /* view_name */
      error = db_query_get_tuple_value (query_result, 1, &view_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&view_name_val) == DB_TYPE_STRING);
      view_name = db_get_string (&view_name_val);

      /* owner_name */
      error = db_query_get_tuple_value (query_result, 2, &owner_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&owner_name_val) == DB_TYPE_STRING);
      owner_name = db_get_string (&owner_name_val);

      /* query_spec */
      error = db_query_get_tuple_value (query_result, 3, &query_spec_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&query_spec_val) == DB_TYPE_STRING);
      query_spec = db_get_string (&query_spec_val);

      /* need_check */
      error = db_query_get_tuple_value (query_result, 4, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      need_check = db_get_int (&value);
      db_value_clear (&value);

      if (is_system_class)
	{
	  fprintf (stdout, "%s | %s\n", view_name, query_spec);

	  if (need_check == 1)
	    {
	      fprintf (f_stmt, "DROP VIEW [%s];\n", view_name);
	    }
	}
      else
	{
	  fprintf (stdout, "%s.%s | %s\n", owner_name, view_name, query_spec);

	  if (need_check == 1)
	    {
	      fprintf (f_stmt, "DROP VIEW [%s].[%s];\n", owner_name, view_name);
	    }
	}

      *need_manual_sync = true;

      db_value_clear (&view_name_val);
      db_value_clear (&owner_name_val);
      db_value_clear (&query_spec_val);
    }
  while ((error = db_query_next_tuple (query_result)) == DB_CURSOR_SUCCESS);

  if (error == DB_CURSOR_END)
    {
      error = NO_ERROR;
    }
  else
    {
      ASSERT_ERROR ();
    }

exit:
  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

exit_on_error:
  db_value_clear (&view_name_val);
  db_value_clear (&owner_name_val);
  db_value_clear (&query_spec_val);

  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

#undef QUERY_BUF_SIZE
}

static int
synccoll_check_triggers (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync)
{
#define QUERY_BUF_SIZE 1024

  char query[QUERY_BUF_SIZE] = { 0 };
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE trigger_name_val;
  DB_VALUE owner_name_val;
  DB_VALUE trigger_cond_val;

  int error = NO_ERROR;

  memset (&query_error, 0, sizeof (DB_QUERY_ERROR));

  db_make_null (&trigger_name_val);
  db_make_null (&owner_name_val);
  db_make_null (&trigger_cond_val);

  // *INDENT-OFF*
  sprintf (query,
  	"SELECT "
	  "[t].[name] AS [trigger_name], "
	  "LOWER ([t].[owner].[name]) AS [owner_name], "
	  "[t].[condition] AS [condition] "
	"FROM "
	  "[_db_trigger] AS [t] "
	"WHERE "
	  "LOCATE ('collate %s', [t].[condition]) > 0",
	db_coll->coll_name);
  // *INDENT-ON*

  error = db_compile_and_execute_local (query, &query_result, &query_error);
  if (error < 0)
    {
      goto exit;
    }

  error = db_query_first_tuple (query_result);
  if (error != DB_CURSOR_SUCCESS)
    {
      if (error == DB_CURSOR_END)
	{
	  error = NO_ERROR;
	}
      else
	{
	  ASSERT_ERROR ();
	}

      goto exit;
    }

  fprintf (stdout, "----------------------------------------\n");
  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_TRIG_OBS_COLL),
	   db_coll->coll_name);

  do
    {
      const char *trigger_name = NULL;
      const char *owner_name = NULL;
      const char *trigger_cond = NULL;

      /* trigger_name */
      error = db_query_get_tuple_value (query_result, 0, &trigger_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&trigger_name_val) == DB_TYPE_STRING);
      trigger_name = db_get_string (&trigger_name_val);

      /* owner_name */
      error = db_query_get_tuple_value (query_result, 1, &owner_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&owner_name_val) == DB_TYPE_STRING);
      owner_name = db_get_string (&owner_name_val);
      assert (owner_name != NULL);

      /* trigger_cond */
      error = db_query_get_tuple_value (query_result, 2, &trigger_cond_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&trigger_cond_val) == DB_TYPE_STRING);
      trigger_cond = db_get_string (&trigger_cond_val);

      fprintf (stdout, "%s.%s | %s\n", owner_name, trigger_name, trigger_cond);
      fprintf (f_stmt, "DROP TRIGGER [%s].[%s];\n", owner_name, trigger_name);

      *need_manual_sync = true;

      db_value_clear (&trigger_name_val);
      db_value_clear (&owner_name_val);
      db_value_clear (&trigger_cond_val);
    }
  while ((error = db_query_next_tuple (query_result)) == DB_CURSOR_SUCCESS);

  if (error == DB_CURSOR_END)
    {
      error = NO_ERROR;
    }
  else
    {
      ASSERT_ERROR ();
    }

exit:
  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

exit_on_error:
  db_value_clear (&trigger_name_val);
  db_value_clear (&owner_name_val);
  db_value_clear (&trigger_cond_val);

  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

#undef QUERY_BUF_SIZE
}

static int
synccoll_check_function_indexes (const LANG_COLL_COMPAT * db_coll, FILE * f_stmt, bool * need_manual_sync)
{
#define QUERY_BUF_SIZE 1024

  char query[QUERY_BUF_SIZE] = { 0 };
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE value;
  DB_VALUE class_name_val;
  DB_VALUE owner_name_val;
  DB_VALUE index_name_val;
  DB_VALUE index_func_expr_val;
  int error = NO_ERROR;

  memset (&query_error, 0, sizeof (DB_QUERY_ERROR));

  db_make_null (&value);
  db_make_null (&class_name_val);
  db_make_null (&owner_name_val);
  db_make_null (&index_name_val);
  db_make_null (&index_func_expr_val);

  /* Function indexes using collation; do not include partition sub-classes */

  /* The condition of "[p].[class_of] = [k].[index_of].[class_of]" cannot be used as a join condition
   * because a path expression is used. So, INNER JOIN of _db_index and _db_index_key is required. */

  // *INDENT-OFF*
  sprintf (query,
	"SELECT "
	  "[k].[index_of].[class_of].[is_system_class] AS [is_system_class], "
	  "[k].[index_of].[class_of].[class_name] AS [class_name], "
	  "LOWER ([k].[index_of].[class_of].[owner].[name]) AS [owner_name], "
	  "[k].[index_of].[index_name] AS [index_name], "
	  "[k].[func] AS [func] "
	"FROM "
	  "[_db_index] AS [i] "
	  "INNER JOIN [_db_index_key] AS [k] ON [k].[index_of] = [i] "
	  "LEFT OUTER JOIN [_db_partition] AS [p] "
	    "ON [p].[class_of] = [i].[class_of] AND [p].[pname] IS NOT NULL "
	"WHERE "
	  "LOCATE ('%s', [k].[func]) > 0 " /* Why not 'collate %s'? */
	  "AND [p].[pname] IS NULL",
	db_coll->coll_name);
  // *INDENT-ON*

  error = db_compile_and_execute_local (query, &query_result, &query_error);
  if (error < 0)
    {
      goto exit;
    }

  error = db_query_first_tuple (query_result);
  if (error != DB_CURSOR_SUCCESS)
    {
      if (error == DB_CURSOR_END)
	{
	  error = NO_ERROR;
	}
      else
	{
	  ASSERT_ERROR ();
	}

      goto exit;
    }

  fprintf (stdout, "----------------------------------------\n");
  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SYNCCOLLDB, SYNCCOLLDB_MSG_FI_OBS_COLL),
	   db_coll->coll_name);

  do
    {
      int is_system_class = 0;
      const char *class_name = NULL;
      const char *owner_name = NULL;
      const char *index_name = NULL;
      const char *index_func_expr = NULL;

      /* is_system_class */
      error = db_query_get_tuple_value (query_result, 0, &value);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&value) == DB_TYPE_INTEGER);
      is_system_class = db_get_int (&value);
      db_value_clear (&value);

      /* class_name */
      error = db_query_get_tuple_value (query_result, 1, &class_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&class_name_val) == DB_TYPE_STRING);
      class_name = db_get_string (&class_name_val);

      /* owner_name */
      error = db_query_get_tuple_value (query_result, 2, &owner_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&owner_name_val) == DB_TYPE_STRING);
      owner_name = db_get_string (&owner_name_val);

      /* index_name */
      error = db_query_get_tuple_value (query_result, 3, &index_name_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&index_name_val) == DB_TYPE_STRING);
      index_name = db_get_string (&index_name_val);

      /* index_func_expr */
      error = db_query_get_tuple_value (query_result, 4, &index_func_expr_val);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      assert (DB_VALUE_TYPE (&index_func_expr_val) == DB_TYPE_STRING);
      index_func_expr = db_get_string (&index_func_expr_val);

      if (is_system_class)
	{
	  fprintf (stdout, "%s | %s | %s\n", class_name, index_name, index_func_expr);
	  fprintf (f_stmt, "ALTER TABLE [%s] DROP INDEX [%s];\n", class_name, index_name);
	}
      else
	{
	  fprintf (stdout, "%s.%s | %s | %s\n", owner_name, class_name, index_name, index_func_expr);
	  fprintf (f_stmt, "ALTER TABLE [%s].[%s] DROP INDEX [%s];\n", owner_name, class_name, index_name);
	}

      *need_manual_sync = true;

      db_value_clear (&class_name_val);
      db_value_clear (&owner_name_val);
      db_value_clear (&index_name_val);
      db_value_clear (&index_func_expr_val);
    }
  while ((error = db_query_next_tuple (query_result)) == DB_CURSOR_SUCCESS);

  if (error == DB_CURSOR_END)
    {
      error = NO_ERROR;
    }
  else
    {
      ASSERT_ERROR ();
    }

exit:
  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

exit_on_error:
  db_value_clear (&class_name_val);
  db_value_clear (&owner_name_val);
  db_value_clear (&index_name_val);
  db_value_clear (&index_func_expr_val);

  if (query_result != NULL)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;

#undef QUERY_BUF_SIZE
}

/*
 * synccoll_force() - sync_collations force new collation into DB
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
synccoll_force (void)
{
  DB_OBJECT *class_mop;
  int status = EXIT_SUCCESS;
  int au_save;

  class_mop = db_find_class (CT_COLLATION_NAME);
  if (class_mop == NULL)
    {
      status = EXIT_FAILURE;
      return status;
    }

  AU_SAVE_AND_DISABLE (au_save);
  if (db_truncate_class (class_mop, false) != NO_ERROR)
    {
      AU_RESTORE (au_save);
      status = EXIT_FAILURE;
      return status;
    }

  if (catcls_add_collations (class_mop) != NO_ERROR)
    {
      status = EXIT_FAILURE;
    }

  AU_RESTORE (au_save);
  return status;
}

/*
 * make_directory_path () - make a directory, and the directories above it that do not exist, as heartbeat makes the
 *			    directory of a copied log
 *   return: true if path is a directory at the end
 *   path(in):
 */
static bool
make_directory_path (const char *path)
{
  char parent[PATH_MAX];
  struct stat statbuf;

  if (stat (path, &statbuf) == 0)
    {
      if (S_ISDIR (statbuf.st_mode))
	{
	  return true;
	}
      errno = ENOTDIR;
      return false;
    }
  if (errno != ENOENT)
    {
      return false;
    }

  if (cub_dirname_r (path, parent, PATH_MAX) > 0 && strcmp (parent, path) != 0 && !make_directory_path (parent))
    {
      return false;
    }

  return mkdir (path, 0755) == 0 || errno == EEXIST;
}

/*
 * get_copied_log_path () - make the path of the log copied from the master on this node; applylogdb of this node
 *			    finds its ha apply info by this path
 *   return: NO_ERROR or error code
 *   database_name(in):
 *   master_host_name(in):
 *   log_path(out):
 *   size(in): size of log_path
 */
static int
get_copied_log_path (char *database_name, char *master_host_name, char *log_path, int size)
{
  const char *copy_log_base;
  char copy_log_base_buf[PATH_MAX];

  copy_log_base = prm_get_string_value (PRM_ID_HA_COPY_LOG_BASE);
  if (copy_log_base == NULL || *copy_log_base == '\0')
    {
      copy_log_base = envvar_get ("DATABASES");
      if (copy_log_base == NULL)
	{
	  return ER_FAILED;
	}
    }

  /* heartbeat makes the copy log base when it starts to copy the log, which is after the restore; a copy log base
   * that is not a directory, such as a file, fails */
  if (!make_directory_path (copy_log_base) || realpath (copy_log_base, copy_log_base_buf) == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_DIRECTORY_DOESNOT_EXIST, 1, copy_log_base);
      return ER_BO_DIRECTORY_DOESNOT_EXIST;
    }

  if (snprintf (log_path, size, "%s/%s_%s", copy_log_base_buf, database_name, master_host_name) >= size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_NAME_IS_TOO_LONG, 3, copy_log_base_buf, database_name, size);
      return ER_LOG_NAME_IS_TOO_LONG;
    }

  return NO_ERROR;
}

/*
 * delete_ha_applied_tx_markers () - delete the applied-transaction markers of the copied logs whose apply info
 *     restoreslave deletes, in the caller's transaction
 *   return: number of deleted markers, or error code
 *   keep_copied_log_path(in): copied log whose markers stay with its apply info, or NULL to delete all
 *
 * Note: restoreslave -s master deletes all the apply info and inserts the master's row anew, so it passes NULL.
 *       -s slave and -s replica keep the apply info of the master's copied log from the backup, so they pass that
 *       path and its markers stay as well. The markers only mean something next to the apply info of their copied
 *       log: left without it, they would skip the commits of a new log stream at the same positions.
 *       The caller disables authorization: a user cannot change the system catalog.
 */
static int
delete_ha_applied_tx_markers (const char *keep_copied_log_path)
{
#define QUERY_BUF_SIZE		2048

  int res;
  DB_VALUE in_value;
  DB_QUERY_RESULT *result;
  DB_QUERY_ERROR query_error;
  char query_buf[QUERY_BUF_SIZE];

  if (keep_copied_log_path == NULL)
    {
      snprintf (query_buf, sizeof (query_buf), "DELETE FROM %s ;", CT_HA_APPLIED_TX_MARKER_NAME);
      res = db_execute (query_buf, &result, &query_error);
    }
  else
    {
      snprintf (query_buf, sizeof (query_buf),
		"DELETE FROM %s WHERE stream_id NOT IN "
		"(SELECT stream_id FROM %s WHERE copied_log_path = ?)",
		CT_HA_APPLIED_TX_MARKER_NAME, CT_HA_APPLY_INFO_NAME);
      db_make_varchar (&in_value, 4096, keep_copied_log_path, strlen (keep_copied_log_path), LANG_SYS_CODESET,
		       LANG_SYS_COLLATION);
      res = db_execute_with_values (query_buf, &result, &query_error, 1, &in_value);
    }

  if (res >= 0)
    {
      int error;

      error = db_query_end (result);
      if (error != NO_ERROR)
	{
	  res = error;
	}
    }

  return res;
#undef QUERY_BUF_SIZE
}

/*
 * delete_all_ha_apply_info () - delete ha apply info
 *   return:
 */
static int
delete_all_ha_apply_info (void)
{
#define QUERY_BUF_SIZE		2048

  int res, au_save;
  DB_QUERY_RESULT *result;
  DB_QUERY_ERROR query_error;
  char query_buf[QUERY_BUF_SIZE];

  snprintf (query_buf, sizeof (query_buf), "DELETE FROM %s ;", CT_HA_APPLY_INFO_NAME);

  AU_SAVE_AND_DISABLE (au_save);

  res = db_execute (query_buf, &result, &query_error);
  if (res >= 0)
    {
      int error;

      error = db_query_end (result);
      if (error != NO_ERROR)
	{
	  res = error;
	}
    }

  if (res >= 0)
    {
      int deleted = delete_ha_applied_tx_markers (NULL);

      if (deleted < 0)
	{
	  res = deleted;
	}
    }

  AU_RESTORE (au_save);

  return res;
#undef QUERY_BUF_SIZE
}

/*
 * insert_ha_apply_info () - insert ha apply info
 *   return:
 */
static int
insert_ha_apply_info (char *database_name, char *log_path, INT64 database_creation, INT64 pageid, int offset,
		      INT64 committed_pageid, int committed_offset)
{
#define APPLY_INFO_VALUES	15
#define QUERY_BUF_SIZE		2048

  int i, res, au_save;
  int in_value_idx;
  char query_buf[QUERY_BUF_SIZE];
  DB_VALUE in_value[APPLY_INFO_VALUES];
  DB_DATETIME db_creation;
  DB_QUERY_RESULT *result;
  DB_QUERY_ERROR query_error;

  db_localdatetime (&database_creation, &db_creation);

  snprintf (query_buf, sizeof (query_buf), "INSERT INTO %s "	/* INSERT */
	    "( db_name, "	/* 1 */
	    "  db_creation_time, "	/* 2 */
	    "  copied_log_path, "	/* 3 */
	    "  committed_lsa_pageid, "	/* 4 */
	    "  committed_lsa_offset, "	/* 5 */
	    "  committed_rep_pageid, "	/* 6 */
	    "  committed_rep_offset, "	/* 7 */
	    "  append_lsa_pageid, "	/* 8 */
	    "  append_lsa_offset, "	/* 9 */
	    "  eof_lsa_pageid, "	/* 10 */
	    "  eof_lsa_offset, "	/* 11 */
	    "  final_lsa_pageid, "	/* 12 */
	    "  final_lsa_offset, "	/* 13 */
	    "  required_lsa_pageid, "	/* 14 */
	    "  required_lsa_offset, "	/* 15 */
	    "  log_record_time, "	/* 16 */
	    "  log_commit_time, "	/* 17 */
	    "  last_access_time, "	/* 18 */
	    "  status, "	/* 19 */
	    "  insert_counter, "	/* 20 */
	    "  update_counter, "	/* 21 */
	    "  delete_counter, "	/* 22 */
	    "  schema_counter, "	/* 23 */
	    "  commit_counter, "	/* 24 */
	    "  fail_counter, "	/* 25 */
	    "  start_time, "	/* 26 */
	    "  stream_id ) " " VALUES ( ?, "	/* 1. db_name */
	    "   ?, "		/* 2. db_creation_time */
	    "   ?, "		/* 3. copied_log_path */
	    "   ?, "		/* 4. committed_lsa_pageid */
	    "   ?, "		/* 5. committed_lsa_offset */
	    "   ?, "		/* 6. committed_rep_pageid */
	    "   ?, "		/* 7. committed_rep_offset */
	    "   ?, "		/* 8. append_lsa_pageid */
	    "   ?, "		/* 9. append_lsa_offset */
	    "   ?, "		/* 10. eof_lsa_pageid */
	    "   ?, "		/* 11. eof_lsa_offset */
	    "   ?, "		/* 12. final_lsa_pageid */
	    "   ?, "		/* 13. final_lsa_offset */
	    "   ?, "		/* 14. required_lsa_pageid */
	    "   ?, "		/* 15. required_lsa_offset */
	    "   NULL, "		/* 16. log_record_time */
	    "   NULL, "		/* 17. log_commit_time */
	    "   NULL, "		/* 18. last_access_time */
	    "   0, "		/* 19. status */
	    "   0, "		/* 20. insert_counter */
	    "   0, "		/* 21. update_counter */
	    "   0, "		/* 22. delete_counter */
	    "   0, "		/* 23. schema_counter */
	    "   0, "		/* 24. commit_counter */
	    "   0, "		/* 25. fail_counter */
	    "   NULL, "		/* 26. start_time */
	    "   (SELECT last_stream_id FROM CLASS [%s]) " "   ) ;", CT_HA_APPLY_INFO_NAME, CT_HA_APPLY_INFO_NAME);

  in_value_idx = 0;

  /* 1. db_name */
  db_make_varchar (&in_value[in_value_idx++], 255, database_name, strlen (database_name), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);

  /* 2. db_creation time */
  db_make_datetime (&in_value[in_value_idx++], &db_creation);

  /* 3. copied_log_path */
  db_make_varchar (&in_value[in_value_idx++], 4096, log_path, strlen (log_path), LANG_SYS_CODESET, LANG_SYS_COLLATION);

  /* 4 ~ 5. committed lsa */
  db_make_bigint (&in_value[in_value_idx++], committed_pageid);
  db_make_int (&in_value[in_value_idx++], committed_offset);

  /* 6 ~ 15. lsa */
  for (i = 0; i < 5; i++)
    {
      db_make_bigint (&in_value[in_value_idx++], pageid);
      db_make_int (&in_value[in_value_idx++], offset);
    }

  assert_release (in_value_idx == APPLY_INFO_VALUES);

  AU_SAVE_AND_DISABLE (au_save);

  res = db_execute ("UPDATE CLASS [" CT_HA_APPLY_INFO_NAME "] "
		    "SET last_stream_id = last_stream_id + 1;", &result, &query_error);
  if (res >= 0)
    {
      res = db_query_end (result);
    }
  if (res >= 0)
    {
      res = db_execute_with_values (query_buf, &result, &query_error, in_value_idx, &in_value[0]);
    }
  if (res >= 0)
    {
      int error;

      error = db_query_end (result);
      if (error != NO_ERROR)
	{
	  res = error;
	}
    }

  AU_RESTORE (au_save);

  for (i = 0; i < in_value_idx; i++)
    {
      db_value_clear (&in_value[i]);
    }

  return res;

#undef APPLY_INFO_VALUES
#undef QUERY_BUF_SIZE
}

/*
 * keep_master_ha_apply_info () - keep only the ha apply info of the master, as the one of the log copied on this node
 *   return: NO_ERROR or error code
 *   database_name(in):
 *   master_host_name(in):
 *   log_path(in): path of the log copied from the master on this node
 *   master_found(out): whether the database has an ha apply info of the master
 *
 * Note: an ha apply info is found by the path of its copied log, <copy log base>/<database name>_<host name>, and the
 *	 backup of a slave has the copy log base of the backed up node, which can differ from the one of this node. The
 *	 applied positions in an ha apply info are positions in the log of the master, so they mean the same on every
 *	 node: the ha apply info of the master is kept and moved to the path of this node. When the backed up node has
 *	 more than one of the master, after a change of its copy log base, the one applied the furthest is kept.
 */
static int
keep_master_ha_apply_info (char *database_name, char *master_host_name, char *log_path, bool * master_found)
{
#define QUERY_BUF_SIZE		2048

  int res, error, au_save;
  char log_name[PATH_MAX];
  char query_buf[QUERY_BUF_SIZE];
  DB_VALUE in_value[2];
  DB_VALUE kept_log_path;
  DB_QUERY_RESULT *result;
  DB_QUERY_ERROR query_error;
  bool found = false;

  *master_found = false;
  snprintf (log_name, sizeof (log_name), "%s_%s", database_name, master_host_name);
  db_make_null (&kept_log_path);

  AU_SAVE_AND_DISABLE (au_save);

  /* find the ha apply info of the master: the last component of its path is <database name>_<master host name> */
  snprintf (query_buf, sizeof (query_buf),
	    "SELECT copied_log_path FROM %s WHERE db_name = ? AND SUBSTRING_INDEX (copied_log_path, '/', -1) = ? "
	    "ORDER BY committed_lsa_pageid DESC, committed_lsa_offset DESC LIMIT 1", CT_HA_APPLY_INFO_NAME);

  db_make_varchar (&in_value[0], 255, database_name, strlen (database_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);
  db_make_varchar (&in_value[1], 4096, log_name, strlen (log_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);

  res = db_execute_with_values (query_buf, &result, &query_error, 2, &in_value[0]);
  if (res < 0)
    {
      goto end;
    }

  error = db_query_first_tuple (result);
  if (error == DB_CURSOR_SUCCESS)
    {
      error = db_query_get_tuple_value (result, 0, &kept_log_path);
      found = (error == NO_ERROR);
    }
  else if (error == DB_CURSOR_END)
    {
      error = NO_ERROR;
    }
  db_query_end (result);
  if (error != NO_ERROR)
    {
      res = error;
      goto end;
    }

  /* delete the others: the ha apply info of the other nodes, and the other ones of the master */
  snprintf (query_buf, sizeof (query_buf), "DELETE FROM %s WHERE db_name = ? AND copied_log_path <> ?",
	    CT_HA_APPLY_INFO_NAME);

  if (found)
    {
      res = db_value_clone (&kept_log_path, &in_value[1]);
      if (res != NO_ERROR)
	{
	  goto end;
	}
    }
  else
    {
      db_make_varchar (&in_value[1], 4096, log_path, strlen (log_path), LANG_SYS_CODESET, LANG_SYS_COLLATION);
    }

  res = db_execute_with_values (query_buf, &result, &query_error, 2, &in_value[0]);
  db_value_clear (&in_value[1]);
  if (res < 0)
    {
      goto end;
    }

  error = db_query_end (result);
  if (error != NO_ERROR)
    {
      res = error;
      goto end;
    }

  if (found)
    {
      /* move the ha apply info of the master, the only one left, to the path of this node */
      snprintf (query_buf, sizeof (query_buf), "UPDATE %s SET copied_log_path = ? WHERE db_name = ?",
		CT_HA_APPLY_INFO_NAME);

      db_make_varchar (&in_value[0], 4096, log_path, strlen (log_path), LANG_SYS_CODESET, LANG_SYS_COLLATION);
      db_make_varchar (&in_value[1], 255, database_name, strlen (database_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);

      res = db_execute_with_values (query_buf, &result, &query_error, 2, &in_value[0]);
      if (res < 0)
	{
	  goto end;
	}

      error = db_query_end (result);
      if (error != NO_ERROR)
	{
	  res = error;
	  goto end;
	}
    }

  /* the markers of the deleted ha apply info go with it; when no ha apply info is left, all of them go */
  res = delete_ha_applied_tx_markers (log_path);
  if (res < 0)
    {
      goto end;
    }

  *master_found = found;
  res = NO_ERROR;

end:
  AU_RESTORE (au_save);
  db_value_clear (&kept_log_path);

  return res;
#undef QUERY_BUF_SIZE
}

/*
 * check_ha_db_and_node_list () - check ha db list and ha node list
 *   return:
 */
static bool
check_ha_db_and_node_list (char *database_name, char *source_host_name)
{
  int i, j, status, num_nodes;
  char **dbs;
  HA_CONF ha_conf;
  HA_NODE_CONF *nc;

  memset ((void *) &ha_conf, 0, sizeof (HA_CONF));
  status = util_make_ha_conf (&ha_conf);
  if (status != NO_ERROR)
    {
      return false;
    }

  num_nodes = ha_conf.num_node_conf;
  dbs = ha_conf.db_names;
  nc = ha_conf.node_conf;

  for (i = 0; dbs[i] != NULL; i++)
    {
      if (strcmp (dbs[i], database_name) != 0)
	{
	  continue;
	}

      for (j = 0; j < num_nodes; j++)
	{
	  if (strcmp (nc[j].node_name, source_host_name) != 0)
	    {
	      continue;
	    }

	  if (util_is_localhost (nc[j].node_name))
	    {
	      continue;
	    }

	  util_free_ha_conf (&ha_conf);
	  return true;
	}
    }

  util_free_ha_conf (&ha_conf);
  return false;
}

/*
 * restoreslave() - restoreslave main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
restoreslave (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  DB_DATETIME datetime;
  bool init_ha_catalog;
  bool master_found;
  int status, error_code;
  char er_msg_file[PATH_MAX];
  char db_creation_time[LINE_MAX];
  char *database_name;
  char *source_state;
  char *master_host_name;
  char copied_log_path[PATH_MAX];
  const char *mk_path;
  BO_RESTART_ARG restart_arg;

  if (sysprm_load_and_init (NULL, NULL, SYSPRM_LOAD_ALL) != NO_ERROR)
    {
      util_log_write_errid (MSGCAT_UTIL_GENERIC_SERVICE_PROPERTY_FAIL);
      goto error_exit;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  master_host_name = utility_get_option_string_value (arg_map, RESTORESLAVE_MASTER_HOST_NAME_S, 0);
  source_state = utility_get_option_string_value (arg_map, RESTORESLAVE_SOURCE_STATE_S, 0);

  if (master_host_name == NULL || source_state == NULL)
    {
      goto print_restoreslave_usage;
    }

  if (strcasecmp (source_state, "master") == 0)
    {
      init_ha_catalog = true;
    }
  else if (strcasecmp (source_state, "slave") == 0 || strcasecmp (source_state, "replica") == 0)
    {
      init_ha_catalog = false;
    }
  else
    {
      fprintf (stderr,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE, RESTORESLAVE_MSG_INVAILD_STATE),
	       source_state);
      goto error_exit;
    }

  restart_arg.restore_slave = true;
  restart_arg.printtoc = utility_get_option_bool_value (arg_map, RESTORESLAVE_LIST_S);
  restart_arg.backuppath = utility_get_option_string_value (arg_map, RESTORESLAVE_BACKUP_FILE_PATH_S, 0);
  restart_arg.level = 0;
  restart_arg.verbose_file = utility_get_option_string_value (arg_map, RESTORESLAVE_OUTPUT_FILE_S, 0);
  restart_arg.newvolpath = utility_get_option_bool_value (arg_map, RESTORESLAVE_USE_DATABASE_LOCATION_PATH_S);
  mk_path = utility_get_option_string_value (arg_map, RESTORE_KEYS_FILE_PATH_S, 0);
  restart_arg.restore_upto_bktime = false;
  restart_arg.stopat = time (NULL);
  restart_arg.is_restore_from_backup = false;

  if (mk_path != NULL)
    {
      memcpy (restart_arg.keys_file_path, mk_path, PATH_MAX);
    }
  else
    {
      restart_arg.keys_file_path[0] = '\0';
    }

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_restoreslave_usage;
    }

  if (check_ha_db_and_node_list (database_name, master_host_name) == false)
    {
      fprintf (stderr,
	       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE,
				     RESTORESLAVE_MSG_INVAILD_OPTIONS));
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (restart_arg.printtoc)
    {
      error_code = print_backup_info (database_name, &restart_arg);
      if (error_code != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  fprintf (stderr,
		   "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE, RESTORESLAVE_MSG_FAILURE));
	  goto error_exit;
	}

      return EXIT_SUCCESS;
    }

  /* the ha apply info of the master is written with this path after the restore: make it first, so that a copy log
   * base that cannot be made fails before anything is restored */
  error_code = get_copied_log_path (database_name, master_host_name, copied_log_path, sizeof (copied_log_path));
  if (error_code != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      fprintf (stderr,
	       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE, RESTORESLAVE_MSG_FAILURE));
      goto error_exit;
    }

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);

  status = boot_restart_from_backup (true, database_name, &restart_arg);
  if (status == NULL_TRAN_INDEX)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      fprintf (stderr, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE, RESTORESLAVE_MSG_FAILURE));
      goto error_exit;
    }
  else
    {
      boot_shutdown_server (ER_ALL_FINAL);
    }

  db_localdatetime (&restart_arg.db_creation, &datetime);
  db_datetime_to_string (db_creation_time, LINE_MAX, &datetime);

  if (db_restart (arg->command_name, TRUE, database_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      fprintf (stderr,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE, RESTORESLAVE_MSG_HA_CATALOG_FAIL),
	       db_creation_time, restart_arg.restart_repl_lsa.pageid, restart_arg.restart_repl_lsa.offset);
      return EXIT_FAILURE;
    }

  if (init_ha_catalog)
    {
      error_code = delete_all_ha_apply_info ();
      if (error_code < 0)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  fprintf (stderr,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE,
				   RESTORESLAVE_MSG_HA_CATALOG_FAIL), db_creation_time,
		   restart_arg.restart_repl_lsa.pageid, restart_arg.restart_repl_lsa.offset);
	  db_shutdown ();
	  return EXIT_FAILURE;
	}

      error_code =
	insert_ha_apply_info (database_name, copied_log_path, restart_arg.db_creation,
			      restart_arg.restart_repl_lsa.pageid, (int) restart_arg.restart_repl_lsa.offset,
			      restart_arg.restart_committed_lsa.pageid, (int) restart_arg.restart_committed_lsa.offset);
      if (error_code < 0)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  fprintf (stderr,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE,
				   RESTORESLAVE_MSG_HA_CATALOG_FAIL), db_creation_time,
		   restart_arg.restart_repl_lsa.pageid, restart_arg.restart_repl_lsa.offset);
	  db_shutdown ();
	  return EXIT_FAILURE;
	}
    }
  else
    {
      error_code = keep_master_ha_apply_info (database_name, master_host_name, copied_log_path, &master_found);
      if (error_code < 0)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  fprintf (stderr,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE,
				   RESTORESLAVE_MSG_HA_CATALOG_FAIL), db_creation_time,
		   restart_arg.restart_repl_lsa.pageid, restart_arg.restart_repl_lsa.offset);
	  db_shutdown ();
	  return EXIT_FAILURE;
	}

      if (!master_found)
	{
	  /* applylogdb of this node finds no ha apply info, so it starts from the end of the copied log */
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE,
						 RESTORESLAVE_MSG_NO_MASTER_APPLY_INFO), master_host_name);
	}
    }
  error_code = db_commit_transaction ();
  if (error_code != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      fprintf (stderr,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE,
			       RESTORESLAVE_MSG_HA_CATALOG_FAIL), db_creation_time,
	       restart_arg.restart_repl_lsa.pageid, restart_arg.restart_repl_lsa.offset);
      (void) db_abort_transaction ();
      db_shutdown ();
      return EXIT_FAILURE;
    }
  db_shutdown ();

  return EXIT_SUCCESS;

print_restoreslave_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RESTORESLAVE, RESTORESLAVE_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
}

/*
 * gen_tz() - generate time zone data as a C source file, to be compiled into
 *	      a shared library (DLL/so) using included makefile/build script
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
gen_tz (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = NULL;
  char *input_path = NULL;
  char inputpath_local[PATH_MAX] = { 0 };
  char *tz_gen_mode = NULL;
  TZ_GEN_TYPE tz_gen_type = TZ_GEN_TYPE_NEW;
  int exit_status = EXIT_SUCCESS;
  char checksum[TZ_CHECKSUM_SIZE + 1];
  bool need_db_shutdown = false;
  bool er_inited = false;
  DB_INFO *dir = NULL;
  DB_INFO *db_info_p = NULL;
  char *db_name = NULL;
  char er_msg_file[PATH_MAX];

  assert (arg != NULL);
  arg_map = arg->arg_map;

  tz_gen_mode = utility_get_option_string_value (arg_map, GEN_TZ_MODE_S, 0);
  if (tz_gen_mode == NULL)
    {
      fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GEN_TZ, GEN_TZ_MSG_USAGE),
	       basename (arg->argv0), basename (arg->argv0));
      goto exit;
    }

  if (strcasecmp (tz_gen_mode, "new") == 0)
    {
      tz_gen_type = TZ_GEN_TYPE_NEW;
    }
  else if (strcasecmp (tz_gen_mode, "extend") == 0)
    {
      tz_gen_type = TZ_GEN_TYPE_EXTEND;

      db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);

#if !defined (WINDOWS)
      /* workaround for Linux: gen_tz process should be restarted after each database migration, since globals variables
       * from shared libcubrid.so are not properly reset at db_shutdown */
      if (db_name == NULL)
	{
	  goto print_gen_tz_usage;
	}
#endif /* !WINDOWS */

      if (db_name != NULL && check_database_name (db_name) != NO_ERROR)
	{
	  exit_status = EXIT_FAILURE;
	  goto exit;
	}
    }
  else if (strcasecmp (tz_gen_mode, "update") == 0)
    {
      tz_gen_type = TZ_GEN_TYPE_UPDATE;

      /* This is a temporary fix to show usages until we have the update option.
       * Please remove the following when you are going to implement it.
       */
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GEN_TZ, GEN_TZ_MSG_INVALID_MODE));
      goto print_gen_tz_usage;
    }
  else
    {
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GEN_TZ, GEN_TZ_MSG_INVALID_MODE));
      goto print_gen_tz_usage;
    }

  input_path = utility_get_option_string_value (arg_map, GEN_TZ_INPUT_FOLDER_S, 0);

  if (input_path == NULL || strlen (input_path) == 0)
    {
      envvar_tzdata_dir_file (inputpath_local, sizeof (inputpath_local), "");
      input_path = inputpath_local;
    }

  /* error message log file */
  if (db_name != NULL)
    {
      snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", db_name, arg->command_name);
    }
  else
    {
      snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s.err", arg->command_name);
    }
  er_init (er_msg_file, ER_NEVER_EXIT);
  er_inited = true;

  memset (checksum, 0, sizeof (checksum));
  if (timezone_compile_data (input_path, tz_gen_type, db_name, NULL, checksum) != NO_ERROR)
    {
      exit_status = EXIT_FAILURE;
      goto exit;
    }

  if (tz_gen_type == TZ_GEN_TYPE_EXTEND && checksum[0] != '\0')
    {
      if (db_name != NULL)
	{
	  dir = (DB_INFO *) calloc (1, sizeof (DB_INFO));
	  if (dir == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_INFO));
	      exit_status = EXIT_FAILURE;
	      goto exit;
	    }
	  dir->name = strdup (db_name);
	  if (dir->name == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, strlen (db_name) + 1);
	      exit_status = EXIT_FAILURE;
	      goto exit;
	    }
	  dir->next = NULL;
	}
      else if (cfg_read_directory (&dir, false) != NO_ERROR)
	{
	  exit_status = EXIT_FAILURE;
	  goto exit;
	}

      for (db_info_p = dir; db_info_p != NULL; db_info_p = db_info_p->next)
	{
	  AU_DISABLE_PASSWORDS ();
	  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
	  db_login ("DBA", NULL);

	  if (db_restart (arg->command_name, TRUE, db_info_p->name) != NO_ERROR)
	    {
	      need_db_shutdown = true;
	      exit_status = EXIT_FAILURE;
	      goto exit;
	    }
	  if (put_timezone_checksum (checksum) != NO_ERROR)
	    {
	      need_db_shutdown = true;
	      exit_status = EXIT_FAILURE;
	      db_abort_transaction ();
	      goto exit;
	    }
	  /* write the new checksum in the database */
	  if (db_commit_transaction () == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      need_db_shutdown = true;
	      exit_status = EXIT_FAILURE;
	      goto exit;
	    }
	  db_shutdown ();
	}
    }

exit:
  if (dir != NULL)
    {
      cfg_free_directory (dir);
    }

  if (exit_status != EXIT_SUCCESS)
    {
      if (er_inited == true)
	{
	  fprintf (stderr, "%s\n", db_error_string (3));
	}

      if (need_db_shutdown == true)
	{
	  db_shutdown ();
	  er_inited = false;
	}
    }

  if (er_inited == true)
    {
      er_final (ER_ALL_FINAL);
    }

  return exit_status;

print_gen_tz_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GEN_TZ, GEN_TZ_MSG_USAGE),
	   basename (arg->argv0), basename (arg->argv0));
  return EXIT_FAILURE;
}

/*
 * dump_tz() - display time zone data from CUBRID's timezone shared library
 *	       or from the generated and embedded timezone_list.c file
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
dump_tz (UTIL_FUNCTION_ARG * arg)
{
  long int zone_id = -1;
  UTIL_ARG_MAP *arg_map = NULL;
  int err_status = EXIT_SUCCESS;
  char *zone = NULL;
  char *str_next = NULL;
  bool is_dump_countries = false;
  bool is_dump_zone_list = false;
  bool is_dump_zone = false;
  bool is_dump_leap_sec = false;
  bool is_dump_summary = false;
  const TZ_DATA *tzd;

  assert (arg != NULL);
  arg_map = arg->arg_map;

  /* read and check arguments */
  is_dump_countries = utility_get_option_bool_value (arg_map, DUMP_TZ_COUNTRIES_S);
  is_dump_zone_list = utility_get_option_bool_value (arg_map, DUMP_TZ_ZONES_S);
  is_dump_leap_sec = utility_get_option_bool_value (arg_map, DUMP_TZ_LEAP_SEC_S);
  is_dump_summary = utility_get_option_bool_value (arg_map, DUMP_TZ_DUMP_SUM_S);
  zone = utility_get_option_string_value (arg_map, DUMP_TZ_ZONE_ID_S, 0);

  if ((zone == NULL) && (!is_dump_countries) && (!is_dump_zone_list) && (!is_dump_leap_sec) && (!is_dump_summary))
    {
      goto print_dump_tz_usage;
    }

  if (zone != NULL && *zone != '\0')
    {
      /* check if either a single zone or all zones should be dumped */
      if (strcasecmp (zone, "all") == 0)
	{
	  zone_id = -1;
	}
      else
	{
	  zone_id = strtol (zone, &str_next, 10);
	  /* check zone_id, str_next, and errno */
	  if (zone_id == 0 && *str_next != '\0')
	    {
	      goto print_dump_tz_usage;
	    }
	  if (errno == ERANGE)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ARG_OUT_OF_RANGE, 1, zone);
	      fprintf (stderr,
		       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DUMP_TZ,
					     DUMP_TZ_MSG_ID_OUT_OF_RANGE));
	      err_status = EXIT_FAILURE;
	      goto exit;
	    }
	}
      is_dump_zone = true;
    }

  if (tz_load () != NO_ERROR)
    {
      err_status = EXIT_FAILURE;
      goto exit;
    }
  tzd = tz_get_data ();
  assert (tzd != NULL);
  /* check if zone_id is valid for the loaded timezone library */
  if (is_dump_zone && zone_id < -1 && zone_id >= tzd->timezone_count)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ARG_OUT_OF_RANGE, 1, zone);
      fprintf (stderr, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DUMP_TZ, DUMP_TZ_MSG_ID_OUT_OF_RANGE));
      err_status = EXIT_FAILURE;
      goto exit;
    }

  printf ("\nDump timezone data");

  if (!is_dump_countries && !is_dump_zone && !is_dump_zone_list && !is_dump_leap_sec)
    {
      tzc_dump_summary (tzd);
      goto exit;
    }

  if (is_dump_countries)
    {
      printf ("\n\nDumping countries...\n");
      tzc_dump_countries (tzd);
    }
  if (is_dump_zone_list)
    {
      printf ("\n\nDumping timezones...\n");
      tzc_dump_timezones (tzd);
    }
  if (is_dump_zone)
    {
      if (zone_id != -1)
	{
	  tzc_dump_one_timezone (tzd, zone_id);
	}
      else
	{
	  for (zone_id = 0; zone_id < tzd->timezone_count; zone_id++)
	    {
	      printf ("\n\n");
	      tzc_dump_one_timezone (tzd, zone_id);
	    }
	}
    }

  if (is_dump_leap_sec)
    {
      printf ("\n\nDumping leap seconds...\n");
      tzc_dump_leap_sec (tzd);
    }

exit:
  tz_unload ();

  return err_status;

print_dump_tz_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DUMP_TZ, DUMP_TZ_MSG_USAGE),
	   basename (arg->argv0));
  return err_status;
}

/*
 * upgradedb_truncate_catalog_classes () - truncate all catalog classes so
 *     force_write rebuilds them in the new representation
 *   return: error code
 */
static int
upgradedb_truncate_catalog_classes (void)
{
  int error = NO_ERROR;

  for (int i = 0; ct_Classes[i] != NULL; i++)
    {
      MOP class_mop = sm_find_class (ct_Classes[i]->cc_name);
      if (class_mop == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}

      error = sm_truncate_class (class_mop, false);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  return NO_ERROR;
}

/*
 * upgradedb_check_catalog_vclass_names () - check that no user object takes the
 *     name of a catalog vclass the rebuild creates
 *   return: error code
 */
static int
upgradedb_check_catalog_vclass_names (void)
{
  // *INDENT-OFF*
  std::vector<sm_vclass_name_conflict> conflicts;
  // *INDENT-ON*
  int error = catcls_check_vclass_names (conflicts);

  if (error == NO_ERROR)
    {
      error = info_schema_check_vclass_names (conflicts);
    }
  if (error != NO_ERROR || conflicts.empty ())
    {
      return error;
    }

  // *INDENT-OFF*
  for (const sm_vclass_name_conflict &conflict : conflicts)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB,
					     UPGRADEDB_MSG_VCLASS_NAME_TAKEN), conflict.kind.c_str (),
			     conflict.owner.c_str (), conflict.name.c_str ());
    }
  // *INDENT-ON*
  PRINT_AND_LOG_ERR_MSG ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB,
					       UPGRADEDB_MSG_RENAME_WITH_PREVIOUS_VERSION));

  /* the error context holds one error, so it names the first object */
  const std::string first = conflicts[0].owner + "." + conflicts[0].name;
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_CLASSNAME_EXIST, 1, first.c_str ());
  return ER_LC_CLASSNAME_EXIST;
}

/*
 * upgradedb_rebuild_catalog_vclasses () - create or redefine the catalog vclasses
 *     from the running binary's definitions
 *   return: error code
 *
 *   Note: writing them in SQL instead would duplicate *_query_spec.cpp and have
 *   to stay identical to it. Runs after the scripts, whose altered catalog
 *   classes the vclasses select from.
 */
static int
upgradedb_rebuild_catalog_vclasses (void)
{
  int error = catcls_rebuild_vclasses ();

  if (error == NO_ERROR)
    {
      error = info_schema_rebuild_vclasses ();
    }

  return error;
}

/*
 * upgradedb_drop_catalog_class_representations () - drop the representation
 *     history the upgrade scripts left on the catalog classes
 *   return: error code
 *
 *   Note: each altered class leaves a dead representation behind and compactdb
 *   skips catalog classes, so they would pile up one per release. Only
 *   ct_Classes, truncated above, may be dropped: any other catalog class still
 *   holds rows an older representation is needed to decode.
 */
static int
upgradedb_drop_catalog_class_representations (void)
{
  int error = NO_ERROR;

  for (int i = 0; error == NO_ERROR && ct_Classes[i] != NULL; i++)
    {
      MOP class_mop = sm_find_class (ct_Classes[i]->cc_name);
      if (class_mop == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  break;
	}

      error = sm_destroy_representations (class_mop);
    }

  return error;
}

/*
 * upgradedb_rebuild_catalog () - recompile catalog classes and build the serial cache (both skipped at boot via
 *     boot_set_skip_check_ct_classes) and flush metadata to disk
 *   return: error code
 *
 *   Note: the system vclasses the running binary no longer defines are dropped
 *   after the catalog is written, so that the drop also deletes their catalog rows.
 */
static int
upgradedb_rebuild_catalog (void)
{
  int error = NO_ERROR;

  if (sm_mark_system_classes () != NO_ERROR
      || catcls_compile_catalog_classes (NULL) != NO_ERROR
      || serial_initialize_cache_pool (thread_get_thread_entry_info (), true) != NO_ERROR
      || sm_force_write_all_classes () != NO_ERROR
      || au_force_write_new_auth () != NO_ERROR || sm_drop_stale_system_vclasses () != NO_ERROR
      || sm_update_all_catalog_statistics (STATS_WITH_FULLSCAN) != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  return NO_ERROR;
}

static void
upgradedb_update_and_log_version (int target_version)
{
  LOG_DATA_ADDR addr = LOG_DATA_ADDR_INITIALIZER;
  UINT16 old_version = log_Gl.hdr.sysmeta_version;
  UINT16 new_version = (UINT16) target_version;

  log_Gl.hdr.sysmeta_version = new_version;
  log_append_undoredo_data (NULL, RVLOG_SYSMETA_VERSION_UPDATE, &addr,
			    sizeof (UINT16), sizeof (UINT16), &old_version, &new_version);
}

static bool
upgradedb_confirm (void)
{
  char yn[2] = { 0, 0 };

  fprintf (stdout, "%s",
	   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, UPGRADEDB_MSG_PROMPT_CONTINUE));
  scanf ("%1s", yn);
  return yn[0] == 'y';
}

static void
upgradedb_upgradedir_path (char *out, size_t outsize, const char *fmt, ...)
{
  char filename[NAME_MAX];
  va_list ap;

  va_start (ap, fmt);
  vsnprintf (filename, sizeof (filename), fmt, ap);
  va_end (ap);

  envvar_upgradedir_file (out, outsize, filename);
}

/*
 * upgradedb_read_file () - read a whole file into a malloc'ed NUL-terminated
 *     buffer; on success the caller owns *out_buf
 *   return: error code
 */
static int
upgradedb_read_file (const char *path, char **out_buf, size_t * out_len)
{
  struct stat st;
  FILE *fp = NULL;
  char *buf = NULL;
  int error = NO_ERROR;

  if (stat (path, &st) != 0)
    {
      PRINT_AND_LOG_ERR_MSG (utility_get_generic_message (MSGCAT_UTIL_GENERIC_FILEOPEN_ERROR), path);
      return ER_FAILED;
    }

  fp = fopen (path, "rb");
  if (fp == NULL)
    {
      PRINT_AND_LOG_ERR_MSG (utility_get_generic_message (MSGCAT_UTIL_GENERIC_FILEOPEN_ERROR), path);
      return ER_FAILED;
    }

  buf = (char *) malloc ((size_t) st.st_size + 1);
  if (buf == NULL)
    {
      PRINT_AND_LOG_ERR_MSG ("%s", utility_get_generic_message (MSGCAT_UTIL_GENERIC_NO_MEM));
      error = ER_FAILED;
      goto exit;
    }

  if ((long) fread (buf, 1, (size_t) st.st_size, fp) != st.st_size)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, UPGRADEDB_MSG_SCRIPT_READ_FAILED), path);
      free_and_init (buf);
      error = ER_FAILED;
      goto exit;
    }

  buf[st.st_size] = '\0';
  *out_buf = buf;
  *out_len = (size_t) st.st_size;

exit:
  fclose (fp);
  return error;
}

/* the lookup below still steps the version by 1 and indexes the checksums by it (CBRD-28486) */
static_assert (SYSTEM_METADATA_VERSION == 11500,
	       "fix upgradedb_process_versioned_scripts () before changing SYSTEM_METADATA_VERSION");

/*
 * upgradedb_load_decoded_script () - load the version -> version + 1 script,
 *     hex-decode it in place and verify its SHA256 against the expected hash
 *   return: error code
 */
static int
upgradedb_load_decoded_script (int version, char **out_buf, size_t * out_len)
{
  char script_path[PATH_MAX];
  const char *expected_sha256 = UPGRADE_SCRIPT_SHA256S[version - 1];
  char *buf = NULL;
  size_t file_size = 0;
  EVP_MD_CTX *sha_ctx = NULL;
  unsigned char digest[SHA256_DIGEST_LENGTH];
  char actual_sha256[SHA256_DIGEST_LENGTH * 2 + 1];
  int error = NO_ERROR;

  upgradedb_upgradedir_path (script_path, sizeof (script_path), UPGRADEDB_SCRIPT_FORMAT, version, version + 1);

  error = upgradedb_read_file (script_path, &buf, &file_size);
  if (error != NO_ERROR)
    {
      return error;
    }

  const size_t decoded_len = (file_size + 1) / 2;

  if (qstr_hex_to_bin (buf, (int) decoded_len, buf, (int) file_size) != (int) file_size)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, UPGRADEDB_MSG_DECODE_FAILED),
			     script_path);
      error = ER_FAILED;
      goto exit;
    }
  buf[decoded_len] = '\0';

  /* Use the EVP digest API; the low-level SHA256_* functions are deprecated since OpenSSL 3.0. */
  sha_ctx = EVP_MD_CTX_new ();
  if (sha_ctx == NULL || EVP_DigestInit_ex (sha_ctx, EVP_sha256 (), NULL) != 1
      || EVP_DigestUpdate (sha_ctx, buf, decoded_len) != 1 || EVP_DigestFinal_ex (sha_ctx, digest, NULL) != 1)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, UPGRADEDB_MSG_VALIDATION_FAILED),
			     script_path);
      error = ER_FAILED;
      goto exit;
    }

  str_to_hex_prealloced ((const char *) digest, SHA256_DIGEST_LENGTH,
			 actual_sha256, sizeof (actual_sha256), HEX_LOWERCASE);

  if (strcmp (actual_sha256, expected_sha256) != 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, UPGRADEDB_MSG_VALIDATION_FAILED),
			     script_path);
      error = ER_FAILED;
      goto exit;
    }

  *out_buf = buf;
  *out_len = decoded_len;
  buf = NULL;			/* ownership transferred — exit must not free */

exit:
  EVP_MD_CTX_free (sha_ctx);
  free_and_init (buf);
  return error;
}

static int
upgradedb_process_script (const char *name, const char *buf, size_t len, UPGRADEDB_SCRIPT_OP op)
{
  if (op == UPGRADEDB_OP_PRINT)
    {
      fwrite (buf, 1, len, stdout);
      fputc ('\n', stdout);
      return NO_ERROR;
    }

  return upgradedb_execute_sql_buffer (name, buf);
}

/*
 * upgradedb_process_versioned_scripts () - print or execute the versioned script
 *     chain from the database's current version up to SYSTEM_METADATA_VERSION
 *   return: error code
 */
static int
upgradedb_process_versioned_scripts (UPGRADEDB_SCRIPT_OP op)
{
  int from_version = (int) log_Gl.hdr.sysmeta_version;
  int to_version = SYSTEM_METADATA_VERSION;

  for (int v = from_version; v < to_version; v++)
    {
      char name[NAME_MAX];
      char *buf = NULL;
      size_t len = 0;
      int error = upgradedb_load_decoded_script (v, &buf, &len);
      if (error != NO_ERROR)
	{
	  return error;
	}

      snprintf (name, sizeof (name), UPGRADEDB_SCRIPT_FORMAT, v, v + 1);
      error = upgradedb_process_script (name, buf, len, op);
      free_and_init (buf);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  return NO_ERROR;
}

/*
 * upgradedb_execute_sql_buffer () - execute a script, failing on a COMMIT or ROLLBACK in it: the upgrade
 *     runs as one transaction
 *   return: error code
 *   name(in): script name, for the messages
 *   buf(in): script text
 */
static int
upgradedb_execute_sql_buffer (const char *name, const char *buf)
{
  DB_SESSION *session = NULL;
  int error = NO_ERROR;
  int stmt_count = 0;
  int stmt_line = 0;
  int line = 0, col = 0;
  DB_SESSION_ERROR *errors = NULL;

  session = db_open_buffer (buf);
  if (session == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  /* db_open_buffer parses the whole buffer; stop on syntax errors before compiling. */
  if ((db_get_errors (session) != NULL) || (er_errid () != NO_ERROR))
    {
      error = er_errid ();
      if (error == NO_ERROR)
	{
	  error = ER_GENERIC_ERROR;
	}
      goto error_exit;
    }

  stmt_count = db_statement_count (session);
  for (int i = 0; i < stmt_count; i++)
    {
      /* db_execute_statement () frees the statement, so read its line first */
      stmt_line = db_get_start_line (session, i + 1);

      int stmt_id = db_compile_statement (session);
      if (stmt_id < 0)
	{
	  ASSERT_ERROR_AND_SET (error);
	  break;
	}
      if (stmt_id == 0)
	{
	  break;
	}

      /* ROLLBACK TO SAVEPOINT and the EXECUTE of a prepared COMMIT too */
      CUBRID_STMT_TYPE stmt_type = (CUBRID_STMT_TYPE) db_get_statement_type (session, stmt_id);
      if (stmt_type == CUBRID_STMT_COMMIT_WORK || stmt_type == CUBRID_STMT_ROLLBACK_WORK)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB,
						 UPGRADEDB_MSG_SCRIPT_TRANSACTION_STATEMENT), name,
				 db_get_start_line (session, stmt_id));
	  error = ER_FAILED;
	  goto end;
	}

      DB_QUERY_RESULT *res = NULL;
      error = db_execute_statement (session, stmt_id, &res);
      if (res != NULL)
	{
	  db_query_end (res);
	}
      if (error < 0)
	{
	  break;
	}
      error = NO_ERROR;
    }

  if (error == NO_ERROR)
    {
      goto end;
    }

error_exit:
  errors = db_get_errors (session);
  if (errors != NULL)
    {
      /* also sets the parser message as the current error, which upgradedb_run () prints */
      (void) db_get_next_error (errors, &line, &col);
    }
  if (line <= 0)
    {
      line = stmt_line;
    }

  if (line > 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB,
					     UPGRADEDB_MSG_SCRIPT_FAILED_AT_LINE), name, line);
    }
  else
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB,
					     UPGRADEDB_MSG_SCRIPT_FAILED_AT_UNKNOWN_LINE), name);
    }

end:
  db_close_session (session);
  return error;
}

static int
upgradedb_parse_options (UTIL_ARG_MAP * arg_map, UPGRADEDB_OPTIONS * opts)
{
  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      return ER_FAILED;
    }

  opts->db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (opts->db_name == NULL)
    {
      return ER_FAILED;
    }

  opts->check_only = utility_get_option_bool_value (arg_map, UPGRADE_CHECK_S);
  opts->force = utility_get_option_bool_value (arg_map, UPGRADE_FORCE_S);
  opts->verbose = utility_get_option_bool_value (arg_map, UPGRADE_VERBOSE_S);

  if (opts->check_only && opts->force)
    {
      PRINT_AND_LOG_ERR_MSG ("%s",
			     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB,
					     UPGRADEDB_MSG_MUTUALLY_EXCLUSIVE_OPTIONS));
      return ER_FAILED;
    }

  opts->mode = UPGRADEDB_MODE_VERSIONED;
#if !defined(NDEBUG)
  opts->apply_script_list.path = utility_get_option_string_value (arg_map, UPGRADE_APPLY_SCRIPT_LIST_S, 0);
  opts->apply_script_list.file_names = NULL;
  opts->apply_script_list.count = 0;
  if (opts->apply_script_list.path != NULL)
    {
      opts->mode = UPGRADEDB_MODE_SCRIPT_LIST;
    }
#endif

  return NO_ERROR;
}

/*
 * upgradedb_run_scripts () - dispatch to the internal script list (debug builds,
 *     --apply-script-list) or to the versioned script chain
 *   return: error code
 */
static int
upgradedb_run_scripts (const UPGRADEDB_OPTIONS * opts, UPGRADEDB_SCRIPT_OP op)
{
#if !defined(NDEBUG)
  if (opts->mode == UPGRADEDB_MODE_SCRIPT_LIST)
    {
      return upgradedb_process_internal_scripts (&opts->apply_script_list, op);
    }
#endif
  return upgradedb_process_versioned_scripts (op);
}

/*
 * upgradedb_run () - check or upgrade the system metadata
 *   return: UPGRADEDB_EXIT_OK / UPGRADEDB_EXIT_ERROR / UPGRADEDB_EXIT_NEED_UPGRADE
 */
static int
upgradedb_run (const UPGRADEDB_OPTIONS * opts)
{
  int current_version = (int) log_Gl.hdr.sysmeta_version;
  int target_version = SYSTEM_METADATA_VERSION;
  bool up_to_date = (current_version == target_version);
  bool is_executed = false;
  int error = NO_ERROR;

  if (current_version == 0 || current_version > target_version)
    {
      int msg_id = (current_version == 0) ? UPGRADEDB_MSG_NOT_UPGRADABLE : UPGRADEDB_MSG_DOWNGRADE_NOT_SUPPORTED;
      PRINT_AND_LOG_ERR_MSG ("%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, msg_id));
      return UPGRADEDB_EXIT_ERROR;
    }

  if (opts->check_only)
    {
      int msg_id = up_to_date ? UPGRADEDB_MSG_CHECK_UP_TO_DATE : UPGRADEDB_MSG_CHECK_NEED_UPGRADE;

      fprintf (stdout, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, msg_id));
      return up_to_date ? UPGRADEDB_EXIT_OK : UPGRADEDB_EXIT_NEED_UPGRADE;
    }

  if ((opts->mode == UPGRADEDB_MODE_VERSIONED) && up_to_date)
    {
      return UPGRADEDB_EXIT_OK;
    }

  if (opts->verbose)
    {
      error = upgradedb_run_scripts (opts, UPGRADEDB_OP_PRINT);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}
    }

  /* before the truncate empties _db_class */
  error = upgradedb_check_catalog_vclass_names ();
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  if (!opts->force && !upgradedb_confirm ())
    {
      return UPGRADEDB_EXIT_OK;
    }

  is_executed = true;

  error = upgradedb_truncate_catalog_classes ();
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = upgradedb_run_scripts (opts, UPGRADEDB_OP_EXECUTE);
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = upgradedb_rebuild_catalog_vclasses ();
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = upgradedb_drop_catalog_class_representations ();
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  error = upgradedb_rebuild_catalog ();
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  if (opts->mode == UPGRADEDB_MODE_VERSIONED)
    {
      upgradedb_update_and_log_version (target_version);
    }
  error = db_commit_transaction ();
  if (error != NO_ERROR)
    {
      goto error_exit;
    }

  return UPGRADEDB_EXIT_OK;

error_exit:
  if (er_errid () != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("upgradedb failed: %s\n", db_error_string (3));
    }
  if (is_executed)
    {
      db_abort_transaction ();
    }
  return UPGRADEDB_EXIT_ERROR;
}

/*
 * upgradedb () - upgrade a database's system metadata in place
 *   return: UPGRADEDB_EXIT_OK / UPGRADEDB_EXIT_ERROR / UPGRADEDB_EXIT_NEED_UPGRADE
 *   arg(in): utility function arguments
 */
int
upgradedb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  UPGRADEDB_OPTIONS opts;
  int status = UPGRADEDB_EXIT_ERROR;
  int save;

  if (upgradedb_parse_options (arg_map, &opts) != NO_ERROR)
    {
      fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, UPGRADEDB_MSG_USAGE),
	       basename (arg->argv0));
      util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
      return UPGRADEDB_EXIT_ERROR;
    }

  if (check_database_name (opts.db_name))
    {
      return UPGRADEDB_EXIT_ERROR;
    }

#if !defined(NDEBUG)
  if (opts.mode == UPGRADEDB_MODE_SCRIPT_LIST && upgradedb_load_script_list (&opts.apply_script_list) != NO_ERROR)
    {
      return UPGRADEDB_EXIT_ERROR;
    }
#endif

  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", opts.db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  AU_DISABLE_PASSWORDS ();
  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  db_login ("DBA", NULL);

  /* Skip version check + catcls compile so upgradedb can run on a mismatched DB. */
  boot_set_skip_check_ct_classes (true);

  if (db_restart (arg->command_name, TRUE, opts.db_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto exit;
    }

  prm_set_bool_value (PRM_ID_TB_DEFAULT_REUSE_OID, false);

  AU_SAVE_AND_DISABLE (save);
  status = upgradedb_run (&opts);
  AU_RESTORE (save);

  db_shutdown ();

exit:
#if !defined(NDEBUG)
  upgradedb_free_script_list (&opts.apply_script_list);
#endif
  return status;
}

#if !defined(NDEBUG)
/*
 * upgradedb_load_internal_script () - read upgrade/internal/<name>; internal
 *     scripts have no precomputed hash, so the integrity check is intentionally
 *     skipped
 *   return: error code
 */
static int
upgradedb_load_internal_script (const char *name, char **out_buf, size_t * out_len)
{
  char path[PATH_MAX];

  upgradedb_upgradedir_path (path, sizeof (path), UPGRADEDB_INTERNAL_SCRIPT_FORMAT, name);

  return upgradedb_read_file (path, out_buf, out_len);
}

/*
 * upgradedb_load_script_list () - collect the script names listed in the script-list
 *     file, one per line, and check that each internal script is readable
 *   return: error code
 */
static int
upgradedb_load_script_list (UPGRADEDB_SCRIPT_LIST * script_list)
{
  FILE *fp = NULL;
  char line[PATH_MAX];
  char path[PATH_MAX];
  int error = NO_ERROR;

  fp = fopen (script_list->path, "r");
  if (fp == NULL)
    {
      PRINT_AND_LOG_ERR_MSG (utility_get_generic_message (MSGCAT_UTIL_GENERIC_FILEOPEN_ERROR), script_list->path);
      return ER_FAILED;
    }

  while (fgets (line, sizeof (line), fp) != NULL)
    {
      char **file_names;

      trim (line);
      if (line[0] == '\0')
	{
	  continue;
	}

      upgradedb_upgradedir_path (path, sizeof (path), UPGRADEDB_INTERNAL_SCRIPT_FORMAT, line);
      if (access (path, R_OK) != 0)
	{
	  PRINT_AND_LOG_ERR_MSG (utility_get_generic_message (MSGCAT_UTIL_GENERIC_FILEOPEN_ERROR), path);
	  error = ER_FAILED;
	  goto exit;
	}

      file_names = (char **) realloc (script_list->file_names, sizeof (*file_names) * (script_list->count + 1));
      if (file_names == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s", utility_get_generic_message (MSGCAT_UTIL_GENERIC_NO_MEM));
	  error = ER_FAILED;
	  goto exit;
	}
      script_list->file_names = file_names;

      script_list->file_names[script_list->count] = strdup (line);
      if (script_list->file_names[script_list->count] == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s", utility_get_generic_message (MSGCAT_UTIL_GENERIC_NO_MEM));
	  error = ER_FAILED;
	  goto exit;
	}
      script_list->count++;
    }

  if (ferror (fp))
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, UPGRADEDB_MSG_SCRIPT_READ_FAILED),
			     script_list->path);
      error = ER_FAILED;
    }
  else if (script_list->count == 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UPGRADEDB, UPGRADEDB_MSG_NO_SCRIPT_LISTED),
			     script_list->path);
      error = ER_FAILED;
    }

exit:
  fclose (fp);
  if (error != NO_ERROR)
    {
      upgradedb_free_script_list (script_list);
    }
  return error;
}

static void
upgradedb_free_script_list (UPGRADEDB_SCRIPT_LIST * script_list)
{
  for (int i = 0; i < script_list->count; i++)
    {
      free_and_init (script_list->file_names[i]);
    }
  free_and_init (script_list->file_names);
  script_list->count = 0;
}

/*
 * upgradedb_process_internal_scripts () - print or execute the internal scripts
 *     collected from the script-list file, in list order
 *   return: error code
 */
static int
upgradedb_process_internal_scripts (const UPGRADEDB_SCRIPT_LIST * script_list, UPGRADEDB_SCRIPT_OP op)
{
  for (int i = 0; i < script_list->count; i++)
    {
      char *buf = NULL;
      size_t len = 0;
      int error = upgradedb_load_internal_script (script_list->file_names[i], &buf, &len);
      if (error != NO_ERROR)
	{
	  return error;
	}

      error = upgradedb_process_script (script_list->file_names[i], buf, len, op);
      free_and_init (buf);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  return NO_ERROR;
}
#endif

/*
 * delvoldb_read_reply () - read one line of user input for a delvoldb prompt
 *
 * return    : false at the end of input, true otherwise
 * reply (out): input line without surrounding white spaces; empty if the line does not fit in the buffer
 * size (in) : size of reply buffer
 *
 * Note: a line longer than the buffer is read up to its end and rejected, so that its remainder is never taken
 *       as the answer to the next prompt.
 */
static bool
delvoldb_read_reply (char *reply, int size)
{
  char *start, *end;
  int c;

  if (fgets (reply, size, stdin) == NULL)
    {
      /* end of input: never prompt again */
      return false;
    }

  if (strchr (reply, '\n') == NULL && !feof (stdin))
    {
      /* the line is too long: discard the rest of it and reject the whole line */
      while ((c = fgetc (stdin)) != EOF && c != '\n')
	{
	  ;
	}
      reply[0] = '\0';
      return true;
    }

  for (start = reply; *start != '\0' && char_isspace (*start); start++)
    {
      ;
    }
  for (end = start + strlen (start); end > start && char_isspace (*(end - 1)); end--)
    {
      ;
    }
  *end = '\0';
  memmove (reply, start, end - start + 1);

  return true;
}

/*
 * delvoldb() - delvoldb main routine: delete an empty volume (only the last permanent volume)
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
delvoldb (UTIL_FUNCTION_ARG * arg)
{
#define DELVOLDB_PURPOSE_STRING(purpose) \
  ((purpose) == DB_PERMANENT_DATA_PURPOSE ? "PERMANENT DATA" \
   : (purpose) == DB_TEMPORARY_DATA_PURPOSE ? "TEMPORARY DATA" : "UNKNOWN")

  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *volid_str;
  const char *dba_password;
  char *passbuf = NULL;
  char reply[81];
  char *end = NULL;
  int volid = NULL_VOLID;
  DISK_DELVOL_STATUS status;
  DISK_DELVOL_INFO info;
  bool restarted = false;
  int error;

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL || utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_delvol_usage;
    }

  volid_str = utility_get_option_string_value (arg_map, DELVOL_VOLUME_ID_S, 0);
  dba_password = utility_get_option_string_value (arg_map, DELVOL_DBA_PASSWORD_S, 0);

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  if (volid_str != NULL)
    {
      if (str_to_int32 (&volid, &end, volid_str, 10) != 0 || *end != '\0' || volid < 0 || volid > LOG_MAX_DBVOLID)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB,
						 DELVOLDB_MSG_INVALID_VOLUME_ID), volid_str);
	  goto error_exit;
	}
      if (volid == LOG_DBFIRST_VOLID)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB,
						 DELVOLDB_MSG_CANNOT_REMOVE_FIRST_VOL), volid);
	  goto error_exit;
	}
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  if (db_login ("DBA", dba_password) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  /* first try to restart with the password given (possibly none) */
  error = db_restart (arg->command_name, TRUE, database_name);
  if (error != NO_ERROR)
    {
      if (error == ER_AU_REJECT_LOGIN && use_console_password && (dba_password == NULL || strlen (dba_password) == 0))
	{
	  passbuf =
	    getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_DBA_PASSWORD));
	  if (passbuf[0] == '\0')	/* to fit into db_login protocol */
	    {
	      passbuf = (char *) NULL;
	    }
	  dba_password = passbuf;
	  if (db_login ("DBA", dba_password) != NO_ERROR)
	    {
	      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	      goto error_exit;
	    }
	  error = db_restart (arg->command_name, TRUE, database_name);
	}

      if (error != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  goto error_exit;
	}
    }
  restarted = true;

  /* NULL_VOLID: the candidate, i.e. the last permanent volume */
  if (boot_check_delete_volume ((VOLID) volid, &status, &info) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  if (status != DISK_DELVOL_OK)
    {
      if (volid == NULL_VOLID)
	{
	  /* nothing to delete is not an error */
	  fputs (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_NO_VOLUME), stdout);
	  db_abort_transaction ();
	  db_shutdown ();
	  return EXIT_SUCCESS;
	}

      switch (status)
	{
	case DISK_DELVOL_FIRST_VOLUME:
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB,
						 DELVOLDB_MSG_CANNOT_REMOVE_FIRST_VOL), volid);
	  break;
	case DISK_DELVOL_NOT_LAST:
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB,
						 DELVOLDB_MSG_NOT_LAST_VOL), volid, (int) boot_find_last_permanent ());
	  break;
	case DISK_DELVOL_NOT_EMPTY:
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB,
						 DELVOLDB_MSG_NOT_EMPTY_VOL), volid);
	  break;
	case DISK_DELVOL_NOT_EXIST:
	default:
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB,
						 DELVOLDB_MSG_CANNOT_FIND_VOL), volid);
	  break;
	}
      goto error_exit;
    }

  fputs (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_LIST_HEADER), stdout);
  fputs (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_LIST_TITLE), stdout);
  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_LIST_ROW),
	   (int) info.volid, DELVOLDB_PURPOSE_STRING (info.purpose), (int) info.npages_total, (int) info.npages_free,
	   info.vol_fullname);

  if (volid == NULL_VOLID)
    {
      /* choose one from the list */
      while (true)
	{
	  int chosen;

	  fputs (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_CHOOSE_VOLID), stdout);
	  fflush (stdout);

	  if (!delvoldb_read_reply (reply, sizeof (reply)) || reply[0] == 'q' || reply[0] == 'Q')
	    {
	      fprintf (stdout, "\n");
	      fputs (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_CANCELED), stdout);
	      goto cancel_exit;
	    }

	  if (str_to_int32 (&chosen, &end, reply, 10) == 0 && *end == '\0' && chosen == info.volid)
	    {
	      volid = chosen;
	      break;
	    }

	  fprintf (stdout,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_INVALID_VOLUME_ID),
		   reply);
	}
    }

  /* delete only on an explicit yes; cancel only on an explicit no or at the end of input; ask again otherwise */
  while (true)
    {
      fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_VERIFY), volid);
      fflush (stdout);

      if (!delvoldb_read_reply (reply, sizeof (reply)) || strcasecmp (reply, "n") == 0 || strcasecmp (reply, "no") == 0)
	{
	  fprintf (stdout, "\n");
	  fputs (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_CANCELED), stdout);
	  goto cancel_exit;
	}

      if (strcasecmp (reply, "y") == 0 || strcasecmp (reply, "yes") == 0)
	{
	  break;
	}
    }

  if (boot_delete_volume_extension ((VOLID) volid) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  db_commit_transaction ();
  db_shutdown ();

  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_DONE), volid);
  if (access (info.vol_fullname, F_OK) == 0)
    {
      /* the deletion is decided and cannot be repeated; only the file could not be removed */
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_FILE_LEFT),
			     info.vol_fullname);
    }
  return EXIT_SUCCESS;

cancel_exit:
  /* the volume was not deleted; a caller that cannot answer the prompt (e.g. stdin at end) must see a failure */
  db_abort_transaction ();
  db_shutdown ();
  return EXIT_FAILURE;

print_delvol_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_DELVOLDB, DELVOLDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
  return EXIT_FAILURE;

error_exit:
  if (restarted)
    {
      db_abort_transaction ();
      db_shutdown ();
    }
  return EXIT_FAILURE;

#undef DELVOLDB_PURPOSE_STRING
}
