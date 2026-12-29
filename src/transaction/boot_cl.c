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
 * boot_cl.c - Boot management in the client
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>
#if !defined(WINDOWS)
#include <sys/time.h>
#endif /* WINDOWS */

#if !defined(WINDOWS)
#include <stdio.h>
#include <unistd.h>
#include <netdb.h>
#include <arpa/inet.h>
#else
#include <winsock2.h>
#endif /* !WINDOWS */

#include <assert.h>

#include "porting.h"
#if !defined(HPUX)
#include "util_func.h"
#endif /* !HPUX */
#include "boot_cl.h"
#include "memory_alloc.h"
#include "area_alloc.h"
#include "storage_common.h"
#include "oid.h"
#include "error_manager.h"
#include "authenticate.h"
#include "work_space.h"
#include "schema_manager.h"
#include "trigger_manager.h"
#include "db.h"
#if !defined(WINDOWS)
#include "dynamic_load.h"
#endif /* !WINDOWS */
#include "transaction_cl.h"
#include "log_comm.h"
#include "server_interface.h"
#include "release_string.h"
#include "system_parameter.h"
#include "locator_cl.h"
#include "databases_file.h"
#include "db_query.h"
#include "language_support.h"
#include "message_catalog.h"
#include "parser.h"
#include "perf_monitor.h"
#include "set_object.h"
#include "cnv.h"
#include "environment_variable.h"
#include "locator.h"
#include "transform.h"
#include "jsp_cl.h"
#if !defined (SERVER_MODE)
#include "client_support.h"
#endif
#include "es.h"
#include "tsc_timer.h"
#include "show_meta.h"
#include "tz_support.h"
#include "dbtype.h"
#include "method_callback.hpp"
#include "object_primitive.h"
#include "connection_globals.h"
#include "host_lookup.h"
#include "schema_system_catalog.hpp"
#include "sp_catalog.hpp"

#include "authenticate_context.hpp"
#include "schema_information_schema.hpp"

#include <signal.h>

#include "network_interface_cl.h"

#if defined(WINDOWS)
#include "wintcp.h"
#else /* WINDOWS */
#include "tcp.h"
#endif /* WINDOWS */

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

#if defined(SA_MODE)
#include "domain_rules.h"
#endif /* SA_MODE */

#define BOOT_FORMAT_MAX_LENGTH 500

/* for optional capability check */
#define BOOT_NO_OPT_CAP                 0
#define BOOT_CHECK_HA_DELAY_CAP         NET_CAP_HA_REPL_DELAY

#if defined (SERVER_MODE)
/* the credential carries per-session state (server_session_key feeds
 * csession_find_or_create_session): the session's own copy */
#include "client_session_context.hpp"
#include "object_template.h"
#include "class_object.h"
extern thread_local unsigned int db_on_server;
#define boot_Server_credential (csc_current ()->boot_server_credential)
#else /* SERVER_MODE */
static CUB_THREAD_LOCAL BOOT_SERVER_CREDENTIAL boot_Server_credential = {
  /* db_full_name */ NULL, /* host_name */ NULL, /* lobfile_path */ NULL,
  /* process_id */ -1,
  /* root_class_oid */ {NULL_PAGEID, NULL_SLOTID, NULL_VOLID},
  /* root_class_hfid */ {{NULL_FILEID, NULL_VOLID}, NULL_PAGEID},
  /* data page_size */ -1, /* log page_size */ -1,
  /* disk_compatibility */ 0.0,
  /* ha_server_state */ HA_SERVER_STATE_NA,
  /* server_session_key */ {(char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF,
			    (char) 0xFF},
  INTL_CODESET_NONE,
  NULL
};
#endif /* !SERVER_MODE */
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

static const char *boot_Client_no_user_string = "(nouser)";
static const char *boot_Client_id_unknown_string = "(unknown)";

static char boot_Client_id_buffer[L_cuserid + 1];
static char boot_Db_path_buf[PATH_MAX];
static char boot_Log_path_buf[PATH_MAX];
static char boot_Lob_path_buf[PATH_MAX];
static char boot_Db_host_buf[CUB_MAXHOSTNAMELEN + 1];

/* Volume assigned for new files/objects (e.g., heap files) */
VOLID boot_User_volid = 0;	/* todo: boot_User_volid looks deprecated */
#if !defined (SERVER_MODE)
char boot_Host_name[CUB_MAXHOSTNAMELEN] = "";
#endif
char boot_Ip_address[16] = { 0 };

static char boot_Volume_label[PATH_MAX] = " ";
static bool boot_Is_client_all_final = true;
static bool boot_Set_client_at_exit = false;
static int boot_Process_id = -1;

static void boot_initialize_ip (void);
static int boot_client (int tran_index, int lock_wait, TRAN_ISOLATION tran_isolation);
static int install_system_metadata (void);
#if !defined (SERVER_MODE)
static void boot_shutdown_client_at_exit (void);
#endif
static int boot_shutdown_client_internal (bool is_er_final, bool finalize_modules);
static bool boot_finish_client_transaction (void);
static int boot_client_find_and_cache_class_oids (void);
static int boot_register_and_init_client (BOOT_CLIENT_CREDENTIAL * client_credential);

static int reset_isolation_and_wait_times (void);
static int boot_client_common (BOOT_CLIENT_CREDENTIAL * client_credential, const char *lang_charset, bool is_createdb);
static void boot_restart_failure_cleanup (DB_INFO * db,
#if !defined(WINDOWS)
					  bool dl_initialized,
#endif
					  bool is_createdb);
static int boot_connect_to_server (BOOT_CLIENT_CREDENTIAL * client_credential, DB_INFO * db);

static int boot_check_and_fill_db_path_info (BOOT_CLIENT_CREDENTIAL * client_credential,
					     BOOT_DB_PATH_INFO * db_path_info);
static void boot_check_and_fill_connection_info (BOOT_CLIENT_CREDENTIAL * client_credential, bool is_createdb);
static DB_INFO *boot_build_db_info (BOOT_CLIENT_CREDENTIAL * client_credential, BOOT_DB_PATH_INFO * db_path_info,
				    int *ret_error_code);

/*
 * boot_client () -
 *
 * return :
 *
 *   tran_index(in) : transaction index
 *   lock_wait(in) :
 *   tran_isolation(in):
 *
 * Note: macros that find if the cubrid client is restarted
 */
static int
boot_client (int tran_index, int lock_wait, TRAN_ISOLATION tran_isolation)
{
  tran_cache_tran_settings (tran_index, lock_wait, tran_isolation);

#if !defined (SERVER_MODE)
  /* the in-process client plants no exit-time shutdown: the server process's exit is owned by
   * boot_shutdown_server_at_exit, and the flags below are process state the sessions would share */
  if (boot_Set_client_at_exit)
    {
      return NO_ERROR;
    }

  boot_Set_client_at_exit = true;
  boot_Process_id = getpid ();
  atexit (boot_shutdown_client_at_exit);
#endif

  return NO_ERROR;
}

static int
install_system_metadata (void)
{
  int error = NO_ERROR;

  /* Create system classes such as the root and authorization classes */
  au_init ();
  error = au_install ();
  if (error != NO_ERROR)
    {
      return error;
    }
  /* Create authorization classes and enable authorization */
  error = au_start ();
  if (error != NO_ERROR)
    {
      return error;
    }

  tr_init ();
  error = catcls_install ();
  if (error != NO_ERROR)
    {
      return error;
    }

  error = info_schema_install ();

  return error;
}


static int
boot_client_common (BOOT_CLIENT_CREDENTIAL * client_credential, const char *lang_charset, bool is_createdb)
{
#if !defined (SERVER_MODE)
  int error_code;
  const char *conf_file = NULL;
#endif

  /* If the client is restarted, shutdown the client */
  if (BOOT_IS_CLIENT_RESTARTED ())
    {
      (void) boot_shutdown_client (true);
    }

#if defined (SERVER_MODE)
  /* the modules every in-process session shares (language, time zone, message catalogs, parameters, areas, tsc)
   * are the server's: its boot initialized them before it accepted a session */
  if (client_credential->db_name.empty ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_UNKNOWN_DATABASE, 1, "(null)");
      return ER_BO_UNKNOWN_DATABASE;
    }
#else /* SERVER_MODE */
  if (!boot_Is_client_all_final)
    {
      boot_client_all_finalize (ALL_FINALIZATION);
    }

#if defined(WINDOWS)
/* set up the WINDOWS stream emulations */
  pc_init ();
#endif /* WINDOWS */

/* initialize language parameters */
  if (lang_init () != NO_ERROR)
    {
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOC_INIT, 1, "Failed to initialize language module");
	}
      return ER_LOC_INIT;
    }

  if (is_createdb)
    {
      if (lang_set_charset_lang (lang_charset) != NO_ERROR)
	{
	  return ER_LOC_INIT;
	}
    }
  else
    {
      /* initialize time zone data - optional module */
      if (tz_load () != NO_ERROR)
	{
	  if (er_errid () == NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TZ_LOAD_ERROR, 1, "Failed to initialize timezone module");
	    }
	  return ER_TZ_LOAD_ERROR;
	}
    }

/* database name must be specified */
  if (client_credential->db_name.empty ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_UNKNOWN_DATABASE, 1, "(null)");
      return ER_BO_UNKNOWN_DATABASE;
    }

/* open the system message catalog, before prm_ ? */
  if (msgcat_init () != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANNOT_ACCESS_MESSAGE_CATALOG, 0);
      return ER_BO_CANNOT_ACCESS_MESSAGE_CATALOG;
    }


/* initialize system parameters */
  if (sysprm_load_and_init_client (client_credential->get_db_name (), conf_file) != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANT_LOAD_SYSPRM, 0);
      return ER_BO_CANT_LOAD_SYSPRM;
    }

  if (!is_createdb)
    {
      // reload with update file name
      if (er_init (prm_get_string_value (PRM_ID_ER_LOG_FILE), prm_get_integer_value (PRM_ID_ER_EXIT_ASK)) != NO_ERROR)
	{
	  assert_release (false);
	  return ER_FAILED;
	}

    }

  /* initialize the "areas" memory manager, requires prm_ */
  area_init ();
  locator_initialize_areas ();

  if (is_createdb)
    {
      error_code = perfmon_initialize (MAX_NTRANS);
    }
  else
    {
      error_code = perfmon_initialize (1);	/* 1 transaction for SA_MODE */
    }
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  /* Initialize tsc-timer */
  tsc_init ();
#endif /* !SERVER_MODE */

  return NO_ERROR;
}

static int
boot_check_and_fill_db_path_info (BOOT_CLIENT_CREDENTIAL * client_credential, BOOT_DB_PATH_INFO * db_path_info)
{
  unsigned int length;

  /* If db_path and/or log_path are NULL find the defaults */

  if (db_path_info->db_path == NULL)
    {
      db_path_info->db_path = getcwd (boot_Db_path_buf, PATH_MAX);
      if (db_path_info->db_path == NULL)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CWD_FAIL, 0);
	  return ER_BO_CWD_FAIL;
	}
    }
  if (db_path_info->log_path == NULL)
    {
      /* assign the data volume directory */
      strcpy (boot_Log_path_buf, db_path_info->db_path);
      db_path_info->log_path = boot_Log_path_buf;
    }
  if (db_path_info->lobfile_path == NULL)
    {
      /* assign the data volume directory */
      snprintf (boot_Lob_path_buf, sizeof (boot_Lob_path_buf), "%s%s%clobfile", LOBFILE_PATH_DEFAULT_PREFIX,
		db_path_info->db_path, PATH_SEPARATOR);
      db_path_info->lobfile_path = boot_Lob_path_buf;
    }
  else
    {
      ES_TYPE es_type = es_get_type (db_path_info->lobfile_path);

      switch (es_type)
	{
	case ES_NONE:
	  /* prepend default prefix */
	  snprintf (boot_Lob_path_buf, sizeof (boot_Lob_path_buf), "%s%s", LOBFILE_PATH_DEFAULT_PREFIX,
		    db_path_info->lobfile_path);
	  db_path_info->lobfile_path = boot_Lob_path_buf;
	  break;
#if !defined (CUBRID_OWFS)
	case ES_OWFS:
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, db_path_info->lobfile_path);
	  return ER_ES_INVALID_PATH;
#endif /* !CUBRID_OWFS */
	default:
	  break;
	}
    }

/* make sure that the full path for the database is not too long */
  length = (unsigned int) (client_credential->db_name.length () + strlen (db_path_info->db_path) + 2);
  if (length > (unsigned) PATH_MAX)
    {
      /* db_path + db_name is too long */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_FULL_DATABASE_NAME_IS_TOO_LONG, 3, db_path_info->db_path,
	      client_credential->get_db_name (), length, PATH_MAX);

      return ER_BO_FULL_DATABASE_NAME_IS_TOO_LONG;
    }

/* If a host was not given, assume the current host */
  if (db_path_info->db_host == NULL)
    {
      strcpy (boot_Db_host_buf, "localhost");
      db_path_info->db_host = boot_Db_host_buf;
    }

  return NO_ERROR;
}

static void
boot_check_and_fill_connection_info (BOOT_CLIENT_CREDENTIAL * client_credential, bool is_createdb)
{
  /* Get the user name */
  if (client_credential->db_user.empty ())
    {
      if (is_createdb)
	{
	  char *user_name = strdup (Au_user_name);

	  if (user_name != NULL)
	    {
	      int upper_case_name_size;
	      char *upper_case_name;

	      upper_case_name_size = intl_identifier_upper_string_size (user_name);
	      upper_case_name = (char *) malloc (upper_case_name_size + 1);
	      if (upper_case_name == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			  (size_t) (upper_case_name_size + 1));
		}
	      else
		{
		  intl_identifier_upper (user_name, upper_case_name);
		  client_credential->db_user = upper_case_name;
		  free_and_init (upper_case_name);
		}
	      free_and_init (user_name);
	    }

	  if (client_credential->db_user.empty ())
	    {
	      client_credential->db_user = boot_Client_no_user_string;
	    }
	}
      else
	{
	  if (au_has_user_name ())
	    {
	      const char *name = au_get_current_user_name ();	// while establishing a connection, never use db_get_user_name.
	      if (name != NULL)
		{
		  client_credential->db_user = name;
		  ws_free_string (name);
		}
	    }
	  else
	    {
	      // default is PUBLIC
	      client_credential->db_user = AU_PUBLIC_USER_NAME;
	    }
	}
    }
/* Get the login name, host, and process identifier */
  if (client_credential->login_name.empty ())
    {
#if defined (SERVER_MODE)
      /* the server's login name, read once by its boot (boot_initialize_client_modules) */
      client_credential->login_name = boot_Client_id_buffer;
#else
      if (getuserid (boot_Client_id_buffer, L_cuserid) != (char *) NULL)
	{
	  client_credential->login_name = boot_Client_id_buffer;
	}
      else
	{
	  client_credential->login_name = boot_Client_id_unknown_string;
	}
#endif
    }
  if (client_credential->host_name.empty ())
    {
#if defined (SERVER_MODE)
      const char *client_host = csc_current ()->client_host;
      client_credential->host_name = client_host[0] != '\0' ? client_host : boot_get_host_name ();
#else
      client_credential->host_name = boot_get_host_name ();
#endif
    }

  if (!is_createdb)
    {
      client_credential->process_id = getpid ();

      if (client_credential->client_ip_addr.empty ())
	{
	  client_credential->client_ip_addr = boot_get_ip ();
	}
    }
}

static DB_INFO *
boot_build_db_info (BOOT_CLIENT_CREDENTIAL * client_credential, BOOT_DB_PATH_INFO * db_path_info, int *ret_error_code)
{
  DB_INFO *db = NULL;
  const char *hosts[2];
  char *ptr;

  *ret_error_code = NO_ERROR;
  if (db_path_info)
    {
      /* make new DB_INFO */
      hosts[0] = db_path_info->db_host;
      hosts[1] = NULL;
      db =
	cfg_new_db (client_credential->get_db_name (), db_path_info->db_path, db_path_info->log_path,
		    db_path_info->lobfile_path, hosts);
    }
  else
    {
      ptr = (char *) strstr (client_credential->get_db_name (), "@");
      if (ptr == NULL)
	{
	  /* Find the location of the database and the log from the database.txt */
	  db = cfg_find_db (client_credential->get_db_name ());
	}
      else
	{
	  /* db_name@host_name */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, client_credential->get_db_name ());
	  *ret_error_code = ER_NOT_IN_STANDALONE;
	}
    }

  if (*ret_error_code == NO_ERROR && db == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_UNKNOWN_DATABASE, 1, client_credential->get_db_name ());
      *ret_error_code = ER_BO_UNKNOWN_DATABASE;
    }

#if defined(SA_MODE)
  if (db_path_info)
    {
/* Get the absolute path name */
      COMPOSE_FULL_NAME (boot_Volume_label, sizeof (boot_Volume_label), db_path_info->db_path,
			 client_credential->get_db_name ());
    }
#endif

  return db;
}

static void
boot_restart_failure_cleanup (DB_INFO * db,
#if !defined(WINDOWS)
			      bool dl_initialized,
#endif
			      bool is_createdb)
{
  if (db != NULL)
    {
      cfg_free_directory (db);
    }

  if (BOOT_IS_CLIENT_RESTARTED ())
    {
      er_log_debug (ARG_FILE_LINE, "%s: unregister client { tran %d }\n",
		    (is_createdb ? "boot_initialize_client" : "boot_restart_client"), tm_Tran_index);
      boot_shutdown_client (false);
    }
  else
    {

#if !defined (SERVER_MODE)
      /* never finalize these for an in-process boot — they are shared
       * with (and owned by) the running server. Same contract as
       * boot_shutdown_client's SERVER_MODE branch. */
      showstmt_metadata_final ();
      tran_free_savepoint_list ();
      tr_final ();
      au_final ();
      sm_final ();
      ws_final ();
      es_final ();
#if defined(SA_MODE)
      /* the key pair table's string targets are cached domains */
      domain_type_pair_table_final ();
#endif /* SA_MODE */
      tp_final ();

#if !defined(WINDOWS)
      if (dl_initialized == true)
	{
	  (void) dl_destroy_module ();
	  dl_initialized = false;
	}
#endif /* !WINDOWS */

      locator_free_areas ();
      sysprm_final ();
      area_final ();

      lang_final ();
      tz_unload ();
      if (is_createdb)
	{
	  perfmon_finalize ();
	}

#if defined(WINDOWS)
      pc_final ();
#endif /* WINDOWS */
#endif /* !SERVER_MODE */

      memset (&boot_Server_credential, 0, sizeof (boot_Server_credential));
      memset (boot_Server_credential.server_session_key, 0xFF, SERVER_SESSION_KEY_SIZE);
    }
}


static int
reset_isolation_and_wait_times (void)
{
  TRAN_ISOLATION tran_isolation;
  int tran_lock_wait_msecs;
  int error_code;

  /*
   * If there is a need to change the isolation level and the lock wait,
   * do it at this moment
   */

  tran_isolation = (TRAN_ISOLATION) prm_get_integer_value (PRM_ID_LOG_ISOLATION_LEVEL);
  tran_lock_wait_msecs = prm_get_integer_value (PRM_ID_LK_TIMEOUT_SECS);
  if (tran_isolation != TRAN_DEFAULT_ISOLATION_LEVEL ())
    {
      error_code = tran_reset_isolation (tran_isolation, TM_TRAN_ASYNC_WS ());
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }
  if (tran_lock_wait_msecs >= 0)
    {
      (void) tran_reset_wait_times (tran_lock_wait_msecs * 1000);
    }

  return NO_ERROR;
}

#if defined(SA_MODE)
/*
 * boot_initialize_client () -
 *
 * returns : NO_ERROR if all OK, ER_ status otherwise
 *
 *   client_credential(in): Contains database access information such as :
 *                          database name, user name and password, client type
 *   db_path_info(in) : Directory where the database is created. It allows you
 *                      to specify the exact pathname of a directory in which
  *                     to create the new database.
 *   db_overwrite(in) : Wheater to overwrite the database if it already exist.
 *   file_addmore_vols(in): More volumes are created during the initialization
 *                      process.
 *   npages(in)       : Total number of pages to allocate for the database.
 *   db_desired_pagesize(in): Desired pagesize for the new database.
 *                      The given size must be power of 2 and greater or
 *                      equal than 512.
 *   log_npages(in)   : Number of log pages. If log_npages <=0, default value
 *                      of system parameter is used.
 *   db_desired_log_page_size(in):
 *   lang_charset(in): language and charset to set on DB
 *
 * Note:
 *              The first step of any CUBRID application is to initialize a
 *              database. A database is composed of data volumes (or Unix file
 *              system files), database backup files, and log files. A data
 *              volume contains information on attributes, classes, indexes,
 *              and objects created in the database. A database backup is a
 *              fuzzy snapshot of the entire database. The backup is fuzzy
 *              since it can be taken online when other transactions are
 *              updating the database. The logs contain records that reflect
 *              changes to the database. The log and backup files are used by
 *              the system to recover committed and uncommitted transactions
 *              in the event of system and media crashes. Logs are also used
 *              to support user-initiated rollbacks. This function also
 *              initializes the database with built-in CUBRID classes.
 *
 *              The rest of this function is identical to the restart. The
 *              transaction for the current client session is automatically
 *              started.
 */
int
boot_initialize_client (BOOT_CLIENT_CREDENTIAL * client_credential, BOOT_DB_PATH_INFO * db_path_info, bool db_overwrite,
			const char *file_addmore_vols, DKNPAGES npages, PGLENGTH db_desired_pagesize,
			DKNPAGES log_npages, PGLENGTH db_desired_log_page_size, const char *lang_charset)
{
  OID rootclass_oid;		/* Oid of root class */
  HFID rootclass_hfid;		/* Heap for classes */
  int tran_index;		/* Assigned transaction index */
  TRAN_ISOLATION tran_isolation;	/* Desired client Isolation level */
  int tran_lock_wait_msecs;	/* Default lock waiting */
  int error_code = NO_ERROR;
  DB_INFO *db = NULL;
#if !defined(WINDOWS)
  bool dl_initialized = false;
#endif /* !WINDOWS */

  assert (client_credential != NULL);
  assert (db_path_info != NULL);

  error_code = boot_client_common (client_credential, lang_charset, true);
  if (error_code != NO_ERROR)
    {
      goto error_exit;
    }

  (void) db_set_page_size (db_desired_pagesize, db_desired_log_page_size);

  error_code = boot_check_and_fill_db_path_info (client_credential, db_path_info);
  if (error_code != NO_ERROR)
    {
      goto error_exit;
    }

  // build db info
  db = boot_build_db_info (client_credential, db_path_info, &error_code);
  if (error_code != NO_ERROR)
    {
      goto error_exit;
    }
  assert (db != NULL);

  er_clear ();

  boot_check_and_fill_connection_info (client_credential, true);


  /*
   * Initialize the dynamic loader. Don't care about failures. If dynamic
   * loader fails, methods will fail when they are invoked
   */
#if !defined(WINDOWS)
#if !defined (SOLARIS) && !defined(LINUX) && !defined(AIX)
  (void) dl_initiate_module (client_credential->get_program_name ());
#else /* !SOLARIS && !LINUX && !AIX */
  (void) dl_initiate_module ();
#endif /* !SOLARIS && !LINUX && !AIX */
  dl_initialized = true;
#endif /* !WINDOWS */

  boot_User_volid = 0;
  tran_isolation = (TRAN_ISOLATION) prm_get_integer_value (PRM_ID_LOG_ISOLATION_LEVEL);
  tran_lock_wait_msecs = prm_get_integer_value (PRM_ID_LK_TIMEOUT_SECS);

  /* this must be done before the init_server because recovery steps may need domains. */
  error_code = tp_init ();
  if (error_code != NO_ERROR)
    {
      goto error_exit;
    }

  /*
   * createdb applies the DB charset before tp_init(), so tp_apply_sys_charset()
   * was a no-op at that point. Re-apply it here so built-in string domains
   * match the DB charset before the system catalog is created.
   */
  tp_apply_sys_charset ();

  if (tran_lock_wait_msecs > 0)
    {
      tran_lock_wait_msecs = tran_lock_wait_msecs * 1000;
    }

  /* Initialize the disk and the server part */
  tran_index =
    boot_initialize_server (client_credential, db_path_info, db_overwrite, file_addmore_vols, npages,
			    db_desired_pagesize, log_npages, db_desired_log_page_size, &rootclass_oid, &rootclass_hfid,
			    tran_lock_wait_msecs, tran_isolation);

  if (tran_index == NULL_TRAN_INDEX)
    {
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
      if (error_code == NO_ERROR)
	{
	  error_code = ER_GENERIC_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
	}
      goto error_exit;
    }

  // create session
  (void) db_find_or_create_session (client_credential->get_db_user (), client_credential->get_program_name ());

  oid_set_root (&rootclass_oid);
  OID_INIT_TEMPID ();

  error_code = ws_init ();
  if (error_code == NO_ERROR)
    {
      sm_create_root (&rootclass_oid, &rootclass_hfid);
      error_code = install_system_metadata ();
      if (error_code == NO_ERROR)
	{
	  error_code = tran_commit (false);
	}

      if (error_code == NO_ERROR)
	{
	  error_code = sp_builtin_install ();
	}
    }

  if (error_code != NO_ERROR)
    {
      (void) boot_shutdown_client (false);
    }
  else
    {
      boot_client (tran_index, tran_lock_wait_msecs, tran_isolation);
    }

  if (db != NULL)
    {
      cfg_free_directory (db);
      db = NULL;
    }
  return error_code;

error_exit:

#if !defined(WINDOWS)
  boot_restart_failure_cleanup (db, dl_initialized, true);
#else
  boot_restart_failure_cleanup (db, true);
#endif

  return error_code;
}
#endif /* SA_MODE */


/*
 * boot_register_and_init_client () - register the client to the server and initialize the client modules
 *
 * returns : NO_ERROR if all OK, ER_ status otherwise
 *
 *   client_credential(in) : Information required to start as client
 *
 * Note:  *       The connection to the server must already be established by the caller.
 *       The process-wide setups (domains, language, page size, class oid cache, lob path, ...) are done only
 *       by the main client. A sub-client shares them with the main client and initializes only its own modules.
 *       On failure, the caller is responsible for the cleanup.
 */
#if defined (SERVER_MODE)
/* the client context of the client-half modules every session shares: the SHOW metadata lives in its workspace heap
 * for the server's lifetime (a session's heap goes with the session) */
static client_session_context *boot_Shared_client_context = NULL;

/*
 * boot_initialize_client_modules () - the server boot initializes the client-half modules every in-process session
 *				       shares, before the server accepts a session
 *
 * return : error code
 */
int
boot_initialize_client_modules (void)
{
  int error_code;

  boot_initialize_ip ();
  if (getuserid (boot_Client_id_buffer, L_cuserid) == NULL)
    {
      snprintf (boot_Client_id_buffer, sizeof (boot_Client_id_buffer), "%s", boot_Client_id_unknown_string);
    }

  error_code = ws_area_init ();	/* object lists */
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  error_code = obt_area_init ();	/* object templates, assignment templates */
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  error_code = classobj_area_init ();	/* schema templates */
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  db_install_static_methods ();
#if !defined(WINDOWS)
  /* don't care about failures: methods fail when they are invoked */
  (void) dl_initiate_module ();
  er_clear ();
#endif /* !WINDOWS */

  boot_Shared_client_context = new client_session_context ();
  csc_activate (boot_Shared_client_context);
  unsigned int save_on_server = db_on_server;
  db_on_server = 0;
  error_code = showstmt_metadata_init ();
  db_on_server = save_on_server;
  csc_deactivate ();

  return error_code;
}

/*
 * boot_finalize_client_modules () - the server shutdown finalizes the shared client-half modules after every
 *				     session was retired
 */
void
boot_finalize_client_modules (void)
{
  if (boot_Shared_client_context != NULL)
    {
      csc_activate (boot_Shared_client_context);
      unsigned int save_on_server = db_on_server;
      db_on_server = 0;
      showstmt_metadata_final ();
      db_on_server = save_on_server;
      csc_deactivate ();
      csc_retire_and_delete (boot_Shared_client_context);
      boot_Shared_client_context = NULL;
    }
  sm_flush_static_methods ();
#if !defined(WINDOWS)
  (void) dl_destroy_module ();
#endif /* !WINDOWS */
}
#endif /* SERVER_MODE */

/* does this boot initialize the client modules the process shares?  Every in-process session of the folded server
 * shares the server boot's (boot_initialize_client_modules) */
#if defined (SERVER_MODE)
#define BOOT_INIT_SHARED_MODULES false
#else
#define BOOT_INIT_SHARED_MODULES true
#endif

static int
boot_register_and_init_client (BOOT_CLIENT_CREDENTIAL * client_credential)
{
  int tran_index = NULL_TRAN_INDEX;
  TRAN_ISOLATION tran_isolation;
  int tran_lock_wait_msecs;
  TRAN_STATE transtate;
  int error_code = NO_ERROR;

  if (BOOT_INIT_SHARED_MODULES)
    {
      /* this must be done before the register_client because recovery steps may need domains. */
      error_code = tp_init ();
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  error_code = ws_init ();
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  /*
   * At this moment, we should use the default isolation level and wait
   * timeout, since the client fetches objects during the restart process.
   * This values are reset at a later point, once the client has been fully
   * restarted.
   */

  tran_isolation = TRAN_DEFAULT_ISOLATION_LEVEL ();

  tran_lock_wait_msecs = TRAN_LOCK_INFINITE_WAIT;

  er_log_debug (ARG_FILE_LINE,
		"%s: register client { type %d db %s user %s password **** "
		"program %s login %s host %s pid %d }\n",
		"boot_restart_client", client_credential->client_type,
		client_credential->get_db_name (), client_credential->get_db_user (),
		client_credential->get_program_name (),
		client_credential->get_login_name (), client_credential->get_host_name (),
		client_credential->process_id);


  tran_index =
    boot_register_client (client_credential, tran_lock_wait_msecs, tran_isolation, &transtate, &boot_Server_credential);


  if (tran_index == NULL_TRAN_INDEX)
    {
      assert (er_errid () != NO_ERROR);
      error_code = er_errid ();
      goto error;
    }

  if (BOOT_INIT_SHARED_MODULES && sysprm_init_intl_param () != NO_ERROR)
    {
      error_code = er_errid ();
      goto error;
    }

  /* Initialize client modules for execution */
  boot_client (tran_index, tran_lock_wait_msecs, tran_isolation);

  if (BOOT_INIT_SHARED_MODULES)
    {
      oid_set_root (&boot_Server_credential.root_class_oid);
    }
  OID_INIT_TEMPID ();

  sm_init (&boot_Server_credential.root_class_oid, &boot_Server_credential.root_class_hfid, !BOOT_INIT_SHARED_MODULES);
  au_init ();			/* initialize authorization globals */

  /* start authorization and make sure the logged in user has access */
  error_code = au_start ();
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  if (BOOT_INIT_SHARED_MODULES)
    {
      error_code = boot_client_find_and_cache_class_oids ();
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  (void) db_find_or_create_session (client_credential->get_db_user (), client_credential->get_program_name ());


  tr_init ();			/* initialize trigger manager */

  if (BOOT_INIT_SHARED_MODULES)
    {
      /* TODO: how about to call es_init() only for normal client? */
      if (boot_Server_credential.lobfile_path[0] != '\0')
	{
	  error_code = es_init (boot_Server_credential.lobfile_path);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	}
      else
	{
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_ES_NO_LOBFILE_PATH, 0);
	}
    }

  /* Does not care if was committed/aborted .. */
  (void) tran_commit (false);

  error_code = reset_isolation_and_wait_times ();
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  if (BOOT_INIT_SHARED_MODULES)
    {
      error_code = showstmt_metadata_init ();
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
    }

  return NO_ERROR;

error:
  /* Protect against falsely returning NO_ERROR to caller */
  if (error_code == NO_ERROR)
    {
      error_code = ER_GENERIC_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
    }

#if defined (SERVER_MODE)
  /* the transaction is registered but tm_Tran_index is not set yet: an in-process client has no connection whose
   * close would release it, so unregister it here or it stays active until the server shuts down */
  if (tran_index != NULL_TRAN_INDEX && !BOOT_IS_CLIENT_RESTARTED ())
    {
      (void) boot_unregister_client (tran_index);
    }
#endif

  return error_code;
}

/*
 * boot_restart_client () - restart client
 *
 * returns : NO_ERROR if all OK, ER_ status otherwise
 *
 *   client_credential(in) : Information required to start as client, such as:
 *                           database name, user name and password, client
 *                           type.
 *
 * Note:
 *              An application must restart the database system with the
 *              desired database (the database must have already been created)
 *              before the application start invoking the CUBRID functional
 *              interface. This function restarts the CUBRID client. It also
 *              initializes all client modules for the execution of the client
 *              interface. A transaction for the current client session is
 *              automatically started.
 *
 *              It is very important that the application check for success
 *              of this function before calling any other CUBRID function.
 */

int
boot_restart_client (BOOT_CLIENT_CREDENTIAL * client_credential)
{
  int error_code = NO_ERROR;
  DB_INFO *db = NULL;
#if !defined(WINDOWS)
  bool dl_initialized = false;
#endif /* !WINDOWS */

  assert (client_credential != NULL);

  error_code = boot_client_common (client_credential, NULL, false);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

#if !defined (SERVER_MODE)
  /* the folded server's boot set it */
  pr_Enable_string_compression = prm_get_bool_value (PRM_ID_ENABLE_STRING_COMPRESSION);
#endif

  // build db info
  db = boot_build_db_info (client_credential, NULL, &error_code);
  if (error_code != NO_ERROR)
    {
      goto error;
    }
  assert (db != NULL);

  er_clear ();

  boot_check_and_fill_connection_info (client_credential, false);

  /*
   * Initialize the dynamic loader. Don't care about failures. If dynamic
   * loader fails, methods will fail when they are invoked; the folded server's boot initialized its one loader
   */
#if !defined(WINDOWS) && !defined (SERVER_MODE)
#if !defined (SOLARIS) && !defined(LINUX) && !defined(AIX)
  (void) dl_initiate_module (client_credential->get_program_name ());
#else /* !SOLARIS && !LINUX && !AIX */
  (void) dl_initiate_module ();
#endif /* !SOLARIS && !LINUX && !AIX */
  dl_initialized = true;
#endif /* !WINDOWS && !SERVER_MODE */

  /* read only mode? */
  if (prm_get_bool_value (PRM_ID_READ_ONLY_MODE) || BOOT_READ_ONLY_CLIENT_TYPE (client_credential->client_type))
    {
      db_disable_modification ();
    }

#if defined(WINDOWS)
  css_windows_startup ();
#endif /* WINDOWS */

  /* Free the information about the database */
  cfg_free_directory (db);
  db = NULL;

  error_code = boot_register_and_init_client (client_credential);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  return error_code;

error:

  /* Protect against falsely returning NO_ERROR to caller */
  if (error_code == NO_ERROR)
    {
      error_code = ER_GENERIC_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
    }

#if !defined(WINDOWS)
  boot_restart_failure_cleanup (db, dl_initialized, false);
#else
  boot_restart_failure_cleanup (db, false);
#endif

  return error_code;
}



#if defined (SERVER_MODE)
/*
 * boot_resume_client () - register the client of a kept session again
 *
 * returns : NO_ERROR if all OK, ER_ status otherwise
 *
 *   client_credential(in) : the new connection's credential
 *   password(in) : the user's password
 *
 * Note: The calling thread holds the bracket of the client context the session's previous connection left:
 *       its workspace and settings stay, only the transaction registration is new.
 *       The user must be the one the session's connection logged in as, and logs in again: the current user and
 *       schema are that user's, as after a new connection. A failure unregisters and changes nothing else.
 */
int
boot_resume_client (BOOT_CLIENT_CREDENTIAL * client_credential, const char *password)
{
  TRAN_STATE transtate;
  const TRAN_ISOLATION tran_isolation = TM_TRAN_ISOLATION ();
  const int tran_lock_wait_msecs = TM_TRAN_WAIT_MSECS ();
  const int row_count = db_get_row_count_cache ();
  int tran_index, error_code;

  assert (tm_Tran_index == NULL_TRAN_INDEX);

  /* by the user its connection logged in as: a user the client switched to with login () is given back after
   * this login, by the CAS speaker (ux_restore_session_state) */
  if (!au_has_user_name ()
      || intl_identifier_casecmp (client_credential->get_db_user (), csc_current ()->connect_user) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_INVALID_USER, 1, client_credential->get_db_user ());
      return ER_AU_INVALID_USER;
    }

  boot_check_and_fill_connection_info (client_credential, false);

  tran_index =
    boot_register_client (client_credential, tran_lock_wait_msecs, tran_isolation, &transtate, &boot_Server_credential);
  if (tran_index == NULL_TRAN_INDEX)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
    }
  boot_client (tran_index, tran_lock_wait_msecs, tran_isolation);

  /* the new connection's broker may be of another access mode than the one the session was made through */
  db_set_client_type (client_credential->client_type);
  db_Client_disable_modifications =
    (prm_get_bool_value (PRM_ID_READ_ONLY_MODE) || BOOT_READ_ONLY_CLIENT_TYPE (client_credential->client_type)) ? 1 : 0;

  error_code = au_login (client_credential->get_db_user (), password, true);
  if (error_code == NO_ERROR)
    {
      /* attaches the transaction to the session the connection claimed */
      error_code =
	db_find_or_create_session (client_credential->get_db_user (), client_credential->get_program_name ());
    }
  if (error_code == NO_ERROR)
    {
      error_code = tran_commit (false);
    }
  if (error_code != NO_ERROR)
    {
      (void) tran_abort ();
      (void) boot_unregister_client (tran_index);
      tm_Tran_index = NULL_TRAN_INDEX;
      return error_code;
    }
  db_update_row_count_cache (row_count);

  return NO_ERROR;
}
#endif /* SERVER_MODE */

/*
 * boot_shutdown_client () - shutdown client
 *
 * returns : NO_ERROR if all OK, ER_ status otherwise
 *
 *   is_er_final(in) :
 *
 * Note:
 *              This function should be called before the CUBRID
 *              application is finished. This function will notify the
 *              recovery manager that the application has finished and will
 *              terminate all client modules (e.g., allocation of memory is
 *              deallocated).If there are active transactions, they are either
 *              committed or aborted according to the commit_on_shutdown
 *              system parameter.
 */

int
boot_shutdown_client (bool is_er_final)
{
  return boot_shutdown_client_internal (is_er_final, true);
}

/*
 * boot_finish_client_transaction () - finish the transaction of the client of the current thread and unregister it
 *
 * returns : true if the client is unregistered, false if the server died in the meantime
 *
 * Note: The caller must check BOOT_IS_CLIENT_RESTARTED (). The connection is closed by the caller.
 */
static bool
boot_finish_client_transaction (void)
{
  assert (BOOT_IS_CLIENT_RESTARTED ());

  /*
   * wait for other server request to finish.
   * if db_shutdown() is called by signal handler or atexit handler,
   * the server request may be running.
   */
  tran_wait_server_active_trans ();

  /*
   * Either Abort or commit the current transaction depending upon the value
   * of the commit_on_shutdown system parameter.
   */
  /* a prepared transaction is left to its coordinator: the server keeps it after the client is gone */
  if (!tran_is_2pc_prepared () && tran_is_active_and_has_updated ())
    {
      if (prm_get_bool_value (PRM_ID_COMMIT_ON_SHUTDOWN) != false)
	{
	  (void) tran_commit (false);
	}
      else
	{
	  (void) tran_abort ();
	}
    }

  /*
   * Make sure that we are still up. For example, if the server died (also during the commit or abort above),
   * we do not need to call the following stuff any longer.
   */
  if (!BOOT_IS_CLIENT_RESTARTED ())
    {
      return false;
    }

  (void) boot_unregister_client (tm_Tran_index);
  return true;
}

/*
 * boot_shutdown_client_internal () - shutdown client
 *
 * returns : NO_ERROR
 *
 *   is_er_final(in) :
 *   finalize_modules(in) : false to leave the client modules not finalized (see boot_shutdown_client_at_exit ())
 */
static int
boot_shutdown_client_internal (bool is_er_final, bool finalize_modules)
{
  internal_lob_locator_forget_issued ();

  if (BOOT_IS_CLIENT_RESTARTED ())
    {
      if (boot_finish_client_transaction ())
	{
#if defined(WINDOWS)
	  css_windows_shutdown ();
#endif /* WINDOWS */
	}

#if defined (SERVER_MODE)
      /* the in-process client's modules (parser, workspace, sysprm, perfmon, ...) are shared with and owned by the
       * running server: its shutdown reclaims only the transaction and the registration done above */
      tm_Tran_index = NULL_TRAN_INDEX;
#else
      if (finalize_modules)
	{
	  boot_client_all_finalize (is_er_final ? ALL_FINALIZATION : EXCEPT_ER_FINALIZATION);
	}
#endif
    }

  return NO_ERROR;
}

#if !defined (SERVER_MODE)
/*
 * boot_shutdown_client_at_exit () - make sure that the client is shutdown at exit
 *
 * return : nothing
 *
 * Note:
 *       This function is called when the invoked program terminates
 *       normally. This function make sure that the client is shutdown
 *       in a nice way.
 */
static void
boot_shutdown_client_at_exit (void)
{
  if (BOOT_IS_CLIENT_RESTARTED () && boot_Process_id == getpid ())
    {
      /* Avoid infinite looping if someone calls exit during shutdown */
      boot_Process_id++;

      if (!er_is_initialized ())
	{
	  // we need error manager initialized
	  er_init (NULL, ER_NEVER_EXIT);
	}


      (void) boot_shutdown_client (true);
    }
}
#endif /* !SERVER_MODE */

/*
 * boot_donot_shutdown_client_at_exit: do not shutdown client at exist.
 *
 * return : nothing
 *
 * This function must be called when the system needs to exit
 *  without shutting down the client (e.g., in case of fatal
 *  failure).
 */
void
boot_donot_shutdown_client_at_exit (void)
{
  if (BOOT_IS_CLIENT_RESTARTED () && boot_Process_id == getpid ())
    {
      boot_Process_id++;
    }
}

/*
 * boot_server_die_or_reject: shutdown client when the server is dead
 *
 * return : nothing
 *
 * Note: The server has been terminated for circumstances beyond the client
 *       control. All active client transactions have been unilaterally
 *       aborted as a consequence of the termination of server.
 */
void
boot_server_die_or_changed (void)
{
  /*
   * If the client is restarted, abort the active transaction in the client and
   * terminate the client modules
   */
  if (BOOT_IS_CLIENT_RESTARTED ())
    {
      (void) tran_abort_only_client (true);
      boot_client (NULL_TRAN_INDEX, TM_TRAN_WAIT_MSECS (), TM_TRAN_ISOLATION ());
      boot_Is_client_all_final = false;
      if (prm_get_bool_value (PRM_ID_TEST_MODE))
	{
	  er_print_callstack (ARG_FILE_LINE, "boot_server_die_or_changed() terminated\n");
	}
    }
}

/*
 * boot_client_all_finalize () - terminate every single client
 *
 * return : nothing
 *
 *   final_level(in): finalizing objects level
 *                    ALL_FINALIZATION       : all finalization
 *                    EXCEPT_ER_FINALIZATION : except er_final()
 *                    OPTIONAL_FINALIZATION  : finalize only objects that are not cleared while running
 *
 * Note: Terminate every single module of the client. This function is called
 *       during the shutdown of the client.
 */
void
boot_client_all_finalize (int final_level)
{
  void (*sigterm_handler) (int);
  void (*sigabrt_handler) (int);
  void (*sigint_handler) (int);

  /* to prevent duplicate calls by signal handlers during execution of the function. */
  sigterm_handler = signal (SIGTERM, SIG_IGN);
  sigabrt_handler = signal (SIGABRT, SIG_IGN);
  sigint_handler = signal (SIGINT, SIG_IGN);

  if (BOOT_IS_CLIENT_RESTARTED () || boot_Is_client_all_final == false)
    {
#if !defined(SA_MODE)
      if (boot_Server_credential.db_full_name)
	{
	  db_private_free_and_init (NULL, boot_Server_credential.db_full_name);
	}
      if (boot_Server_credential.host_name)
	{
	  db_private_free_and_init (NULL, boot_Server_credential.host_name);
	}
      if (boot_Server_credential.lobfile_path)
	{
	  db_private_free_and_init (NULL, boot_Server_credential.lobfile_path);
	}
      if (boot_Server_credential.db_lang)
	{
	  db_private_free_and_init (NULL, boot_Server_credential.db_lang);
	}
#endif

      showstmt_metadata_final ();
      tran_free_savepoint_list ();
      sm_flush_static_methods ();
      parser_final ();

      if (final_level != OPTIONAL_FINALIZATION)
	{
	  tr_final ();
	  au_final ();
	  sm_final ();
	  method_callback_final ();
	  ws_final ();
	  es_final ();
#if defined(SA_MODE)
	  /* the key pair table's string targets are cached domains */
	  domain_type_pair_table_final ();
#endif /* SA_MODE */
	  tp_final ();
	}

#if !defined(WINDOWS)
      (void) dl_destroy_module ();
#endif /* !WINDOWS */

      locator_free_areas ();
      sysprm_final ();
      perfmon_finalize ();
      area_final ();

      msgcat_final ();
      if (final_level != EXCEPT_ER_FINALIZATION)
	{
	  er_final (ER_ALL_FINAL);
	}
      lang_final ();
      tz_unload ();

#if defined(WINDOWS)
      pc_final ();
#endif /* WINDOWS */

      memset (&boot_Server_credential, 0, sizeof (boot_Server_credential));
      memset (boot_Server_credential.server_session_key, 0xFF, SERVER_SESSION_KEY_SIZE);

      boot_client (NULL_TRAN_INDEX, TRAN_LOCK_INFINITE_WAIT, TRAN_DEFAULT_ISOLATION_LEVEL ());
      boot_Is_client_all_final = true;
    }
  /* restore the signals that was blocked, when the function ended. */
  signal (SIGTERM, sigterm_handler);
  signal (SIGABRT, sigabrt_handler);
  signal (SIGINT, sigint_handler);
}



/*
 * boot_clear_host_connected () -
 */
void
boot_clear_host_connected (void)
{
}

char *
boot_get_host_name (void)
{
  if (boot_Host_name[0] == '\0')
    {
      if (GETHOSTNAME (boot_Host_name, CUB_MAXHOSTNAMELEN) != 0)
	{
	  strcpy (boot_Host_name, boot_Client_id_unknown_string);
	}
      boot_Host_name[CUB_MAXHOSTNAMELEN - 1] = '\0';	/* bullet proof */
    }

  return boot_Host_name;
}

static void
boot_initialize_ip (void)
{
  struct hostent *hp = NULL;
  if (boot_Host_name[0] == '\0')
    {
      boot_get_host_name ();
    }

  if ((hp = gethostbyname_uhost (boot_Host_name)) != NULL)
    {
      char *ip = inet_ntoa (*(struct in_addr *) *hp->h_addr_list);
      memcpy (boot_Ip_address, ip, 15);
    }
}

char *
boot_get_ip (void)
{
#if !defined (SERVER_MODE)
  /* the folded server resolved it once at its boot (boot_initialize_client_modules) */
  boot_initialize_ip ();
#endif

  return boot_Ip_address;
}


/*
 * boot_get_server_session_key () -
 */
char *
boot_get_server_session_key (void)
{
  return boot_Server_credential.server_session_key;
}

/*
 * boot_set_server_session_key () -
 */
void
boot_set_server_session_key (const char *key)
{
  memcpy (boot_Server_credential.server_session_key, key, SERVER_SESSION_KEY_SIZE);
}



/*
 * boot_client_find_and_cache_class_oids () - Cache class OID's on client for
 *					      fast class mop identifying.
 *
 * return    : Error code.
 */
static int
boot_client_find_and_cache_class_oids (void)
{
  MOP class_mop = NULL;
  int error;

  class_mop = sm_find_class (CT_SERIAL_NAME);
  if (class_mop == NULL)
    {
      error = er_errid ();
      if (error != NO_ERROR)
	{
	  return error;
	}
      /* a session's failed catalog lookup is that session's error; in the
       * merged server a FATAL severity would take the whole process down */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }
  oid_set_cached_class_oid (OID_CACHE_SERIAL_CLASS_ID, &class_mop->oid_info.oid);

  class_mop = sm_find_class (CT_HA_APPLY_INFO_NAME);
  if (class_mop == NULL)
    {
      error = er_errid ();
      if (error != NO_ERROR)
	{
	  return error;
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }
  oid_set_cached_class_oid (OID_CACHE_HA_APPLY_INFO_CLASS_ID, &class_mop->oid_info.oid);

  return NO_ERROR;
}
