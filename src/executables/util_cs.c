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
 * util_cs.c : Implementations of utilities that operate in both
 *             client/server and standalone modes.
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <signal.h>
#include <errno.h>
#include <assert.h>
#if !defined(WINDOWS)
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#endif

#include "utility.h"
#include "error_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "environment_variable.h"
#include "databases_file.h"
#include "boot_cl.h"
#include "boot_sr.h"
#include "db.h"
#include "authenticate.h"
#include "server_interface.h"
#include "object_representation.h"
#include "transaction_cl.h"
#include "porting.h"
#include "network_interface_cl.h"
#include "connection_defs.h"
#include "log_writer.h"
#include "log_applier.h"
#include "log_lsa.hpp"
#include "schema_manager.h"
#include "locator_cl.h"
#include "dynamic_array.h"
#include "util_func.h"
#include "xasl.h"
#include "log_volids.hpp"
#include "tde.h"
#include "flashback_cl.h"
#include "connection_support.hpp"
#include "memory_monitor_cl.hpp"
#include "execute_schema.h"
#if !defined(WINDOWS)
#include "heartbeat.h"
#endif
#include "network_histogram.hpp"
#include "xa_xid.h"
#include "cas_protocol.h"
#include "file_io_backup.h"
#if defined (SERVER_MODE)
#include "csql.h"
#include "driver_session.hpp"
#include "file_io.h"
#include "log_impl.h"
#include "server_support.h"
#include "thread_manager.hpp"
#include "flashback.h"
#include <string>
#else
#include "csql_wire.h"
#endif
#include "fault_injection.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define PASSBUF_SIZE 12
#define SPACEDB_NUM_VOL_PURPOSE 2
#define MAX_KILLTRAN_INDEX_LIST_NUM  64
#define MAX_DELVOL_ID_LIST_NUM       64

#define REPL_CHECK_RK        0x01
#define REPL_CHECK_FK        0x02

#define VOL_PURPOSE_STRING(VOL_PURPOSE)		\
	    ((VOL_PURPOSE == DB_PERMANENT_DATA_PURPOSE) ? "PERMANENT DATA"	\
	    : (VOL_PURPOSE == DB_TEMPORARY_DATA_PURPOSE) ? "TEMPORARY DATA"     \
	    : "UNKNOWN")

#if defined(WINDOWS)
#define STDIN_FILENO  _fileno (stdin)
#endif

#define PRINT_SECTION_TITLE(stream, title)                                    \
  do                                                                          \
    {                                                                         \
      fprintf ((stream), "< %s >\n", (title));                                \
    }                                                                         \
  while (0)

#define PRINT_BLANK_LINE(stream)                                              \
  do                                                                          \
    {                                                                         \
      fprintf((stream), "\n\n");                                              \
    }                                                                         \
  while (0)

#define PRINT_MESSAGE(stream, detail)  \
  do {                                                          \
    fprintf ((stream), "%s\n", detail);                                 \
  } while (0)                                                   \


#define RK_CONSTRAINT_VIOLATIONS_SECTION_TITLE  "Replication Key(PRIMARY KEY or NOT NULL UNIQUE KEY) Constraint Violations"
#define RK_CONSTRAINT_COMPLIANCE_MESSAGE        "All replicated tables comply with the replication key constraints."
#define FK_CONSTRAINT_VIOLATIONS_SECTION_TITLE  "Foreign Key Constraint Violations"
#define FK_CONSTRAINT_COMPLIANCE_MESSAGE        "All replicated tables comply with the foreign key constraints."

#define CONSTRAINT_VIOLATIONS_HOW_TO_FIX_TITLE                        "HOW TO FIX"

#define REPLICATION_KEY_VIOLATIONS_HOW_TO_FIX \
  "* Replication Key violations\n" \
  "  - Run in single mode and add a PRIMARY KEY or a NOT NULL UNIQUE constraint to the table.\n" \
  "  - Alternatively, set the table's replication option to OFF (data in the table will not be replicated)."

#define FOREIGN_KEY_VIOLATIONS_HOW_TO_FIX \
  "* Foreign Key violations\n" \
  "  - Run in single mode and remove the foreign key, OR\n" \
  "  - Change the replication option of the referenced table to ON."

typedef enum
{
  SPACEDB_SIZE_UNIT_PAGE = 0,
  SPACEDB_SIZE_UNIT_MBYTES,
  SPACEDB_SIZE_UNIT_GBYTES,
  SPACEDB_SIZE_UNIT_TBYTES,
  SPACEDB_SIZE_UNIT_HUMAN_READABLE
} T_SPACEDB_SIZE_UNIT;

typedef enum
{
  TRANDUMP_SUMMARY,
  TRANDUMP_QUERY_INFO,
  TRANDUMP_FULL_INFO
} TRANDUMP_LEVEL;

/* killtran's requests: KILLTRAN_REQ_RUN lists or kills, and with a verification answers KILLTRAN_STATUS_VERIFY after
 * it showed the transactions it would kill; KILLTRAN_REQ_KILL_VERIFIED then kills those. KILLTRAN_REQ_2PC ends a
 * prepared branch or forgets a decision (--commit-prepared, --rollback-prepared, --forget) the same way: with a
 * verification it shows the target, and KILLTRAN_REQ_KILL_VERIFIED then ends or forgets it */
enum
{
  KILLTRAN_REQ_RUN,
  KILLTRAN_REQ_KILL_VERIFIED,
  KILLTRAN_REQ_2PC
};
enum
{
  KILLTRAN_BY_NONE,
  KILLTRAN_BY_TRAN_INDEX,
  KILLTRAN_BY_USER,
  KILLTRAN_BY_HOST,
  KILLTRAN_BY_PROGRAM,
  KILLTRAN_BY_SQL_ID
};
#define KILLTRAN_SHOW_SUMMARY     0x01
#define KILLTRAN_SHOW_QUERY_INFO  0x02
#define KILLTRAN_STATUS_VERIFY    2

/* rkcheck's requests: is the replication option on (RKCHECK_STATUS_ENABLED), then the check itself */
enum
{
  RKCHECK_REQ_IS_ENABLED,
  RKCHECK_REQ_CHECK
};
#define RKCHECK_STATUS_ENABLED    2

/* applyinfo's requests: one for each part of its output. A reply ends with a line of the LSAs the tool computes
 * the delays from. */
enum
{
  APPLYINFO_REQ_APPLIED,
  APPLYINFO_REQ_COPIED,
  APPLYINFO_REQ_ACTIVE
};
#define APPLYINFO_FLAG_VERBOSE    1
#define APPLYINFO_FLAG_REPLICA    2
#define APPLYINFO_FLAG_PARALLEL   4
#define APPLYINFO_LSA_LINE        "\001LSA"

/* tde's requests: one for each of its operations */
enum
{
  TDE_REQ_GENERATE,
  TDE_REQ_SHOW,
  TDE_REQ_CHANGE,
  TDE_REQ_DELETE
};

/* flashback's requests. FLASHBACK_REQ_CHECK answers FLASHBACK_STATUS_BASE + 1 + the index of the first table that
 * is a system class (FLASHBACK_STATUS_BASE: none); FLASHBACK_REQ_SUMMARY shows the summary, keeps it in the session
 * and answers FLASHBACK_STATUS_BASE + the seconds the tool's prompt waits; FLASHBACK_REQ_SELECT picks a transaction
 * of the summary (FLASHBACK_STATUS_NO_TRANSACTION: not there, the tool asks again); FLASHBACK_REQ_LOGINFO prints its
 * statements. Below FLASHBACK_STATUS_BASE the first two answer the utility's exit status. */
enum
{
  FLASHBACK_REQ_CHECK,
  FLASHBACK_REQ_SUMMARY,
  FLASHBACK_REQ_SELECT,
  FLASHBACK_REQ_LOGINFO
};
#define FLASHBACK_STATUS_NO_TRANSACTION 2
#define FLASHBACK_STATUS_BASE           16

typedef enum
{
  SORT_COLUMN_TYPE_INT,
  SORT_COLUMN_TYPE_FLOAT,
  SORT_COLUMN_TYPE_STR,
} SORT_COLUMN_TYPE;


typedef int (*REPL_CONSTRAINT_CHECK_FUNC) (MOP classop, FILE * fp);

STATIC_INLINE char *
spacedb_get_size_str (char *buf, UINT64 num_pages, T_SPACEDB_SIZE_UNIT size_unit)
{
#define UNIT_STR(un) (((un) == SPACEDB_SIZE_UNIT_MBYTES) ? 'M' : ((un) == SPACEDB_SIZE_UNIT_GBYTES) ? 'G' : 'T')
  int pgsize, i;
  double size;

  assert (buf);

  if (size_unit == SPACEDB_SIZE_UNIT_PAGE)
    {
      sprintf (buf, "%13llu", (long long unsigned int) num_pages);
    }
  else
    {
      pgsize = IO_PAGESIZE / 1024;
      size = pgsize * ((double) num_pages);

      if (size_unit == SPACEDB_SIZE_UNIT_HUMAN_READABLE)
	{
	  for (i = SPACEDB_SIZE_UNIT_MBYTES; i <= SPACEDB_SIZE_UNIT_TBYTES; i++)
	    {
	      size /= 1024;

	      if (size < 1024)
		{
		  break;
		}
	    }
	  sprintf (buf, "%9.1f %c", size, UNIT_STR (i));
	}
      else
	{
	  for (i = size_unit; i > (int) SPACEDB_SIZE_UNIT_PAGE; i--)
	    {
	      size /= 1024;
	    }
	  sprintf (buf, "%9.1f %c", size, UNIT_STR (size_unit));
	}
    }

  return buf;
#undef UNIT_STR
}

/*
 * spacedb_print () - print the space usage of the database this client is connected to
 *   return: NO_ERROR, or the error the space information could not be read with
 */
static int
spacedb_print (FILE * outfp, const char *database_name, T_SPACEDB_SIZE_UNIT size_unit_type, bool summarize,
	       bool purpose)
{
#define SPACEDB_TO_SIZE_ARG(no, npage) spacedb_get_size_str (size_str_##no, npage, size_unit_type)

  int i;
  char io_size_str[64], log_size_str[64];

  SPACEDB_ALL all[SPACEDB_ALL_COUNT];
  SPACEDB_ONEVOL *vols = NULL;
  SPACEDB_ONEVOL **volsp = NULL;
  SPACEDB_FILES files[SPACEDB_FILE_COUNT];
  SPACEDB_FILES *filesp = NULL;

  char size_str_1[64];
  char size_str_2[64];
  char size_str_3[64];
  char size_str_4[64];

  /* in SPACEDB_FILE_TYPE order */
  const char *file_type_strings[] = {
    "INDEX", "HEAP", "OOS", "SYSTEM", "TEMP", "-"
  };
  static_assert (sizeof (file_type_strings) / sizeof (file_type_strings[0]) == SPACEDB_FILE_COUNT,
		 "file_type_strings must name every SPACEDB_FILE_TYPE");

  util_byte_to_size_string (io_size_str, 64, IO_PAGESIZE);
  util_byte_to_size_string (log_size_str, 64, LOG_PAGESIZE);

  if (!summarize)
    {
      /* we need space info per each volume. set volsp to non-NULL value */
      volsp = &vols;
    }
  if (purpose)
    {
      /* we need detailed space info for file usage. set filesp to non-NULL value */
      filesp = files;
    }

  if (netcl_spacedb (all, volsp, filesp) != NO_ERROR)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }

  /* print title */
  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_OUTPUT_TITLE), database_name,
	   io_size_str, log_size_str);
  fprintf (outfp, "\n");

  /* print aggregated info */
  /* print header */
  if (size_unit_type == SPACEDB_SIZE_UNIT_PAGE)
    {
      fprintf (outfp, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_ALL_HEADER_PAGES));
    }
  else
    {
      fprintf (outfp, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_ALL_HEADER_SIZE));
    }
  /* print values. the format is:
   * type, purpose, used pages/size, free pages/size, total pages/size */
  /* print perm perm values */
  for (i = 0; i < SPACEDB_ALL_COUNT; i++)
    {
      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_PERM_PERM_FORMAT + i),
	       all[i].nvols, SPACEDB_TO_SIZE_ARG (1, all[i].npage_used),
	       SPACEDB_TO_SIZE_ARG (2, all[i].npage_free),
	       SPACEDB_TO_SIZE_ARG (3, all[i].npage_used + all[i].npage_free));
    }
  fprintf (outfp, "\n");

  if (volsp != NULL)
    {
      /* print information on all volumes */
      MSGCAT_SPACEDB_MSG msg_vols_format;

      /* print title */
      fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_VOLS_TITLE));
      /* print header */
      if (size_unit_type == SPACEDB_SIZE_UNIT_PAGE)
	{
	  fprintf (outfp,
		   "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_VOLS_HEADER_PAGES));
	}
      else
	{
	  fprintf (outfp, "%s",
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_VOLS_HEADER_SIZE));
	}

      /* print each volume */
      for (i = 0; i < all[SPACEDB_TOTAL_ALL].nvols; i++)
	{
	  if (vols[i].type == DB_PERMANENT_VOLTYPE)
	    {
	      if (vols[i].purpose == DB_PERMANENT_DATA_PURPOSE)
		{
		  msg_vols_format = SPACEDB_MSG_VOLS_PERM_PERM_FORMAT;
		}
	      else
		{
		  msg_vols_format = SPACEDB_MSG_VOLS_PERM_TEMP_FORMAT;
		}
	    }
	  else
	    {
	      msg_vols_format = SPACEDB_MSG_VOLS_TEMP_TEMP_FORMAT;
	    }
	  /* the format is:
	   * volid, type, purpose, used pages/size, free pages/size, total pages/size, volume name */
	  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, msg_vols_format),
		   vols[i].volid, SPACEDB_TO_SIZE_ARG (1, vols[i].npage_used),
		   SPACEDB_TO_SIZE_ARG (2, vols[i].npage_free),
		   SPACEDB_TO_SIZE_ARG (3, vols[i].npage_used + vols[i].npage_free), vols[i].name);
	}
      fprintf (outfp, "\n");
    }

  if (filesp != NULL)
    {
      /* print detailed files information */

      /* print title */
      fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_FILES_TITLE));
      /* print header */
      if (size_unit_type == SPACEDB_SIZE_UNIT_PAGE)
	{
	  fprintf (outfp,
		   "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB,
					 SPACEDB_MSG_FILES_HEADER_PAGES));
	}
      else
	{
	  fprintf (outfp,
		   "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_FILES_HEADER_SIZE));
	}

      /* the format is:
       * data_type, file_count, used pages/size, ftab pages/size, reserved pages/size, total pages/size */
      for (i = 0; i < SPACEDB_FILE_COUNT; i++)
	{
	  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_FILES_FORMAT),
		   file_type_strings[i], files[i].nfile,
		   SPACEDB_TO_SIZE_ARG (1, files[i].npage_user), SPACEDB_TO_SIZE_ARG (2, files[i].npage_ftab),
		   SPACEDB_TO_SIZE_ARG (3, files[i].npage_reserved),
		   SPACEDB_TO_SIZE_ARG (4, files[i].npage_user + files[i].npage_ftab + files[i].npage_reserved));
	}
      fprintf (outfp, "\n");
    }

  if (!summarize)
    {
      fprintf (outfp, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_OUTPUT_TITLE_LOBFILE),
	       boot_get_lobfile_path ());
    }

  if (vols != NULL)
    {
      free_and_init (vols);
    }

  return NO_ERROR;

#undef SPACEDB_TO_SIZE_ARG
}

/*
 * paramdump_print_client () - print the client parameters of this process: of a standalone utility, or in the
 *                             server of the session that runs a thin command tool's paramdump
 */
static void
paramdump_print_client (FILE * outfp, unsigned int in_flags, SYSPRM_DUMP_CONDITION if_cond, unsigned int out_flags,
			bool old_style)
{
  fprintf (outfp, "%s",
	   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PARAMDUMP, PARAMDUMP_MSG_CLIENT_PARAMETER));
  sysprm_dump_parameters (outfp, 'C', in_flags, if_cond, out_flags, PRM_OR_CONDITION, old_style);
  fprintf (outfp, "\n");
}

/*
 * paramdump_print_server () - print the parameters of the server this client is connected to
 *   for_cm(in): the old style cubrid manager reads
 */
static void
paramdump_print_server (FILE * outfp, const char *database_name, bool for_cm, unsigned int added_in_flags,
			unsigned int out_flags)
{
  fprintf (outfp, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PARAMDUMP, PARAMDUMP_MSG_SERVER_PARAMETER),
	   database_name);
  if (for_cm)
    {
      sysprm_dump_server_parameters (outfp, PRM_FOR_SERVER | PRM_FOR_SERVER, PRM_OR_CONDITION, out_flags,
				     PRM_OR_CONDITION, true);
    }
  else
    {
      sysprm_dump_server_parameters (outfp, PRM_FOR_SERVER | added_in_flags, PRM_AND_CONDITION, out_flags,
				     PRM_OR_CONDITION, false);
    }
}

static OID *util_get_class_oids_and_index_btid (dynamic_array * darray, const char *index_name, BTID * index_btid);
static bool killtran_parse_xid (const char *arg, XID * xid, bool * is_coord, int *gtrid, int *bqual);

#if !defined (SERVER_MODE)
static bool is_Sigint_caught = false;
#if defined(WINDOWS)
static BOOL WINAPI intr_handler (int sig_no);
#else
static void intr_handler (int sig_no);
#endif

static void crash_handler (int sig_no);
static void backupdb_sig_interrupt_handler (int sig_no);
static char *generate_violation_list_file_name (char *out, char *database_name, const char *util_name);
static FILE *open_violation_list_file (const char *database_name, const char *util_name, char *file_path,
				       size_t file_path_size);
static int get_print_flags (UTIL_ARG_MAP * arg_map);
static int util_thin_connect (const char *command_name, const char *database_name, const char *dba_password,
			      bool trust_os_user, FILE * outfp);
static const char *util_thin_error (void);
static int util_thin_request8 (const int *int_args, const char *s0, const char *s1, const char *s2);
static int util_thin_request (int i0, int i1, int i2, int i3, const char *s0, const char *s1, const char *s2);
static char *util_thin_join_names (dynamic_array * darray);
static int flashback_thin_pager_rows (void);
#if defined(WINDOWS)
static BOOL WINAPI util_thin_intr_handler (int sig_no);
#else
static void util_thin_intr_handler (int sig_no);
#endif

/*
 * backupdb() - backupdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
backupdb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *backup_path = NULL;
  bool remove_log_archives = false;
  int backup_level = FILEIO_BACKUP_FULL_LEVEL;
  const char *backup_verbose_file = NULL;
  bool no_check = false;
  bool check = true;
  int backup_num_threads;
  bool no_compress_flag;
  bool sa_mode;
  bool separate_keys;
  FILEIO_ZIP_METHOD backup_zip_method = FILEIO_ZIP_LZ4_METHOD;
  FILEIO_ZIP_LEVEL backup_zip_level = FILEIO_ZIP_LZ4_DEFAULT_LEVEL;
  bool skip_activelog = false;
  int sleep_msecs;
  struct stat st_buf;
  char real_pathbuf[PATH_MAX];
  char verbose_file_realpath[PATH_MAX];
  const char *dba_password = NULL;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_backup_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_backup_usage;
    }

  backup_path = utility_get_option_string_value (arg_map, BACKUP_DESTINATION_PATH_S, 0);
  remove_log_archives = utility_get_option_bool_value (arg_map, BACKUP_REMOVE_ARCHIVE_S);
  backup_level = utility_get_option_int_value (arg_map, BACKUP_LEVEL_S);
  backup_verbose_file = utility_get_option_string_value (arg_map, BACKUP_OUTPUT_FILE_S, 0);
  no_check = utility_get_option_bool_value (arg_map, BACKUP_NO_CHECK_S);
  check = !no_check;
  backup_num_threads = utility_get_option_int_value (arg_map, BACKUP_THREAD_COUNT_S);
  no_compress_flag = utility_get_option_bool_value (arg_map, BACKUP_NO_COMPRESS_S);

  // BACKUP_EXCEPT_ACTIVE_LOG_S is obsoleted. This means backup will always include active log.
  skip_activelog = false;

  sleep_msecs = utility_get_option_int_value (arg_map, BACKUP_SLEEP_MSECS_S);
  sa_mode = utility_get_option_bool_value (arg_map, BACKUP_SA_MODE_S);
  separate_keys = utility_get_option_bool_value (arg_map, BACKUP_SEPARATE_KEYS_S);
  dba_password = utility_get_option_string_value (arg_map, BACKUP_DBA_PASSWORD_S, 0);

  /* Range checking of input */
  if (backup_level < 0 || backup_level >= FILEIO_BACKUP_UNDEFINED_LEVEL)
    {
      goto print_backup_usage;
    }

  if (sa_mode && backup_num_threads > 1)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_BACKUPDB,
					     BACKUPDB_INVALID_THREAD_NUM_OPT));
    }

  if (backup_num_threads < FILEIO_BACKUP_NUM_THREADS_AUTO)
    {
      goto print_backup_usage;
    }

  if (sleep_msecs < FILEIO_BACKUP_SLEEP_MSECS_AUTO)
    {
      goto print_backup_usage;
    }

  if (no_compress_flag)
    {
      backup_zip_method = FILEIO_ZIP_NONE_METHOD;
      backup_zip_level = FILEIO_ZIP_NONE_LEVEL;
    }

  /* extra validation */
  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  if (backup_path != NULL)
    {
      memset (real_pathbuf, 0, sizeof (real_pathbuf));
      if (realpath (backup_path, real_pathbuf) != NULL)
	{
	  backup_path = real_pathbuf;
	}

      // accept directory and FIFO (named pipe) file as backup destination.
      if (stat (backup_path, &st_buf) != 0)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_BACKUPDB,
						 BACKUPDB_INVALID_PATH));
	  goto error_exit;
	}
      else if (!S_ISDIR (st_buf.st_mode))
	{
#if !defined (WINDOWS)
	  // Unfortunately, Windows does not support FIFO file.
	  if (!S_ISFIFO (st_buf.st_mode))
#endif /* !WINDOWS */
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_BACKUPDB,
						     BACKUPDB_INVALID_PATH));
	      goto error_exit;
	    }
#if !defined (WINDOWS)
	  else if (separate_keys)	/* FIFO file and --separate_keys is exclusive */
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_BACKUPDB,
				      BACKUPDB_FIFO_KEYS_NOT_SUPPORTED));
	      goto error_exit;
	    }
#endif /* !WINDOWS */
	}
    }

  if (separate_keys)
    {
      util_log_write_warnstr ("%s", msgcat_message
			      (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_BACKUPDB, BACKUPDB_USING_SEPARATE_KEYS));
    }
  else
    {
      util_log_write_warnstr ("%s", msgcat_message
			      (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_BACKUPDB, BACKUPDB_NOT_USING_SEPARATE_KEYS));
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (backup_verbose_file && *backup_verbose_file && *backup_verbose_file != '/')
    {
      char dirname[PATH_MAX];

      /* resolve relative path */
      if (getcwd (dirname, PATH_MAX) != NULL)
	{
	  if (snprintf (verbose_file_realpath, PATH_MAX - 1, "%s/%s", dirname, backup_verbose_file) < 0)
	    {
	      assert (false);
	      goto error_exit;
	    }
	  backup_verbose_file = verbose_file_realpath;
	}
    }

  if (arg->thin)
    {
      const int int_args[CAS_CSQL_UTILITY_INT_ARGS] = {
	check, backup_level, remove_log_archives, backup_num_threads, backup_zip_method, backup_zip_level,
	sleep_msecs, separate_keys
      };
      int status;

      if (util_thin_connect (arg->command_name, database_name, dba_password, true, stdout) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
	  goto error_exit;
	}
      /* SIGINT stops the server's backup */
      (void) os_set_signal_handler (SIGINT, util_thin_intr_handler);
      status = util_thin_request8 (int_args, backup_path, backup_verbose_file, er_get_msglog_filename ());
      csql_wire_disconnect ();
      return status;
    }

  if (util_restart_as_dba (arg->command_name, database_name, dba_password, DB_CLIENT_TYPE_ADMIN_UTILITY) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  if (check)
    {
      int check_flag = 0;

      check_flag |= CHECKDB_FILE_TRACKER_CHECK;
      check_flag |= CHECKDB_HEAP_CHECK_ALLHEAPS;
      check_flag |= CHECKDB_CT_CHECK_CAT_CONSISTENCY;
      check_flag |= CHECKDB_BTREE_CHECK_ALL_BTREES;
      check_flag |= CHECKDB_LC_CHECK_CLASSNAMES;

      if (db_set_isolation (TRAN_READ_COMMITTED) != NO_ERROR
	  || boot_check_db_consistency (check_flag, 0, 0, NULL) != NO_ERROR)
	{
	  const char *tmpname;

	  tmpname = er_get_msglog_filename ();
	  if (tmpname == NULL)
	    {
	      tmpname = "/dev/null";
	    }
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHECKDB,
						 CHECKDB_MSG_INCONSISTENT), tmpname);
	  db_shutdown ();
	  goto error_exit;
	}
    }

  /* some other utilities may need interrupt handler too */
  if (os_set_signal_handler (SIGINT, backupdb_sig_interrupt_handler) == SIG_ERR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }

  if (boot_backup (backup_path, (FILEIO_BACKUP_LEVEL) backup_level, remove_log_archives, backup_verbose_file,
		   backup_num_threads, backup_zip_method, backup_zip_level, skip_activelog, sleep_msecs,
		   separate_keys) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }

  if (db_commit_transaction () != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
    }

  db_shutdown ();

  return EXIT_SUCCESS;

print_backup_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_BACKUPDB, BACKUPDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
}

/*
 * addvoldb() - addvoldb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
addvoldb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  UINT64 volext_size;
  UINT64 volext_max_writesize;
  const char *volext_string_purpose = NULL;
  const char *volext_string_voltype = NULL;
  const char *volext_npages_string = NULL;
  const char *volext_size_str = NULL;
  const char *volext_max_writesize_in_sec_str = NULL;
  char real_volext_path_buf[PATH_MAX];
  bool sa_mode;
  DBDEF_VOL_EXT_INFO ext_info;
  const char *dba_password = NULL;

  ext_info.overwrite = false;
  ext_info.max_npages = 0;
  if (utility_get_option_string_table_size (arg_map) < 1)
    {
      goto print_addvol_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_addvol_usage;
    }

  volext_npages_string = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 1);
  if (volext_npages_string)
    {
      util_print_deprecated ("number-of-pages");
      ext_info.max_npages = atoi (volext_npages_string);
    }

  volext_size = 0;
  volext_size_str = utility_get_option_string_value (arg_map, ADDVOL_VOLUME_SIZE_S, 0);
  if (volext_size_str)
    {
      if (util_size_string_to_byte (&volext_size, volext_size_str) != NO_ERROR)
	{
	  goto print_addvol_usage;
	}
    }

  volext_max_writesize_in_sec_str = utility_get_option_string_value (arg_map, ADDVOL_MAX_WRITESIZE_IN_SEC_S, 0);
  if (volext_max_writesize_in_sec_str)
    {
      if (util_size_string_to_byte (&volext_max_writesize, volext_max_writesize_in_sec_str) != NO_ERROR)
	{
	  goto print_addvol_usage;
	}
      /* convert bytes to kbytes before narrowing to int: casting first truncates 2G or more. Less than 1K stays 0 (no
       * limit) as before; more than INT_MAX kbytes is clamped, which the server does not throttle either */
      volext_max_writesize /= ONE_K;
      ext_info.max_writesize_in_sec = (int) MIN (volext_max_writesize, (UINT64) INT_MAX);
    }
  else
    {
      ext_info.max_writesize_in_sec = 0;
    }

  ext_info.name = utility_get_option_string_value (arg_map, ADDVOL_VOLUME_NAME_S, 0);
  ext_info.path = utility_get_option_string_value (arg_map, ADDVOL_FILE_PATH_S, 0);
  if (ext_info.path != NULL)
    {
      memset (real_volext_path_buf, 0, sizeof (real_volext_path_buf));
      if (realpath (ext_info.path, real_volext_path_buf) != NULL)
	{
	  ext_info.path = real_volext_path_buf;
	}
    }
  ext_info.comments = utility_get_option_string_value (arg_map, ADDVOL_COMMENT_S, 0);
  dba_password = utility_get_option_string_value (arg_map, ADDVOL_DBA_PASSWORD_S, 0);
  volext_string_purpose = utility_get_option_string_value (arg_map, ADDVOL_PURPOSE_S, 0);
  if (volext_string_purpose == NULL)
    {
      ext_info.purpose = DB_PERMANENT_DATA_PURPOSE;
    }
  else if (strcasecmp (volext_string_purpose, "data") == 0)
    {
      ext_info.purpose = DB_PERMANENT_DATA_PURPOSE;
    }
  else if (strcasecmp (volext_string_purpose, "index") == 0)
    {
      ext_info.purpose = DB_PERMANENT_DATA_PURPOSE;
    }
  else if (strcasecmp (volext_string_purpose, "temp") == 0)
    {
      ext_info.purpose = DB_TEMPORARY_DATA_PURPOSE;
    }
  else if (strcasecmp (volext_string_purpose, "generic") == 0)
    {
      ext_info.purpose = DB_PERMANENT_DATA_PURPOSE;
    }
  else
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB, ADDVOLDB_MSG_BAD_PURPOSE),
			     volext_string_purpose);

      goto error_exit;
    }

  sa_mode = utility_get_option_bool_value (arg_map, ADDVOL_SA_MODE_S);
  if (sa_mode && ext_info.max_writesize_in_sec > 0)
    {
      ext_info.max_writesize_in_sec = 0;
      fprintf (stderr,
	       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB,
				     ADDVOLDB_INVALID_MAX_WRITESIZE_IN_SEC));
    }

  volext_string_voltype = utility_get_option_string_value (arg_map, ADDVOL_VOLTYPE_S, 0);
  if (volext_string_voltype == NULL || strcasecmp (volext_string_voltype, "perm") == 0)
    {
      ext_info.voltype = DB_PERMANENT_VOLTYPE;
    }
  else if (strcasecmp (volext_string_voltype, "temp") == 0)
    {
      if (sa_mode)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB, ADDVOLDB_VOLTYPE_NOT_SUPPORT_SAMODE));
	  goto error_exit;
	}

      if (volext_string_purpose != NULL && ext_info.purpose != DB_TEMPORARY_DATA_PURPOSE)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB,
				  ADDVOLDB_VOLTYPE_MUSTBE_TEMP_PURPOSE));
	  goto error_exit;
	}
      else
	{
	  ext_info.purpose = DB_TEMPORARY_DATA_PURPOSE;
	}

      if (ext_info.name != NULL || ext_info.path != NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB, ADDVOLDB_VOLTYPE_NOT_USED_PATH_NAME));
	  goto error_exit;
	}

      ext_info.voltype = DB_TEMPORARY_VOLTYPE;
    }
  else
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB, ADDVOLDB_MSG_BAD_VOLTYPE),
			     volext_string_voltype);
      goto error_exit;
    }

  /* extra validation */
  if (check_database_name (database_name) || check_volume_name (ext_info.name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (arg->thin)
    {
      /* the size in two integers; which of the three strings were given, as an empty one is not a missing one */
      const int int_args[CAS_CSQL_UTILITY_INT_ARGS] = {
	ext_info.max_npages, ext_info.max_writesize_in_sec, ext_info.purpose, ext_info.voltype,
	(int) (volext_size & 0xffffffff), (int) (volext_size >> 32),
	(ext_info.name != NULL ? 1 : 0) | (ext_info.path != NULL ? 2 : 0) | (ext_info.comments != NULL ? 4 : 0)
      };
      int status;

      if (util_thin_connect (arg->command_name, database_name, dba_password, true, stdout) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
	  goto error_exit;
	}
      status = util_thin_request8 (int_args, ext_info.name, ext_info.path, ext_info.comments);
      csql_wire_disconnect ();
      return status;
    }

  /* tuning system parameters */
  sysprm_set_force (PRM_ID_PB_NBUFFERS, "1024");

  if (util_restart_as_dba (arg->command_name, database_name, dba_password, DB_CLIENT_TYPE_ADMIN_UTILITY) == NO_ERROR)
    {
      if (volext_size == 0)
	{
	  volext_size = prm_get_bigint_value (PRM_ID_DB_VOLUME_SIZE);
	}

      if (ext_info.max_npages == 0)
	{
	  ext_info.max_npages = (int) (volext_size / IO_PAGESIZE);
	}

      if (ext_info.max_npages <= 0)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB,
						 ADDVOLDB_MSG_BAD_NPAGES), ext_info.max_npages);
	  db_shutdown ();
	  goto error_exit;
	}

      if (db_add_volume_ex (&ext_info) == NO_ERROR)
	{
	  db_commit_transaction ();
	}
      else
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
      db_shutdown ();
    }
  else
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  return EXIT_SUCCESS;

print_addvol_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB, ADDVOLDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
error_exit:
  return EXIT_FAILURE;
}

/*
 * checkdb() - checkdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
checkdb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  char *fname;
  char *index_name = NULL;
  bool repair = false;
  bool repair_plink = false;
  int flag = 0;
  int i, num_tables;
  OID *oids = NULL;
  BTID index_btid;
  dynamic_array *darray = NULL;
  const char *dba_password = NULL;

  if (utility_get_option_string_table_size (arg_map) < 1)
    {
      goto print_check_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_check_usage;
    }

  /* extra validation */
  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  if (utility_get_option_bool_value (arg_map, CHECK_FILE_TRACKER_S))
    {
      flag |= CHECKDB_FILE_TRACKER_CHECK;
    }

  if (utility_get_option_bool_value (arg_map, CHECK_HEAP_ALLHEAPS_S))
    {
      flag |= CHECKDB_HEAP_CHECK_ALLHEAPS;
    }

  if (utility_get_option_bool_value (arg_map, CHECK_CAT_CONSISTENCY_S))
    {
      flag |= CHECKDB_CT_CHECK_CAT_CONSISTENCY;
    }

  if (utility_get_option_bool_value (arg_map, CHECK_BTREE_ALL_BTREES_S))
    {
      flag |= CHECKDB_BTREE_CHECK_ALL_BTREES;
    }

  if (utility_get_option_bool_value (arg_map, CHECK_LC_CLASSNAMES_S))
    {
      flag |= CHECKDB_LC_CHECK_CLASSNAMES;
    }

  if (utility_get_option_bool_value (arg_map, CHECK_LC_ALLENTRIES_OF_ALLBTREES_S))
    {
      flag |= CHECKDB_LC_CHECK_ALLENTRIES_OF_ALLBTREES;
    }

  repair_plink = utility_get_option_bool_value (arg_map, CHECK_REPAIR_PREV_LINK_S);
  if (repair_plink)
    {
      flag |= CHECKDB_REPAIR_PREV_LINK;
    }
  else if (utility_get_option_bool_value (arg_map, CHECK_CHECK_PREV_LINK_S))
    {
      flag |= CHECKDB_CHECK_PREV_LINK;
    }

  if (flag == 0)
    {
      flag = CHECKDB_ALL_CHECK_EXCEPT_PREV_LINK;
    }

  repair = utility_get_option_bool_value (arg_map, CHECK_REPAIR_S);
  if (repair)
    {
      flag |= CHECKDB_REPAIR;
    }

  fname = utility_get_option_string_value (arg_map, CHECK_INPUT_FILE_S, 0);
  index_name = utility_get_option_string_value (arg_map, CHECK_INDEXNAME_S, 0);
  dba_password = utility_get_option_string_value (arg_map, CHECK_DBA_PASSWORD_S, 0);
  num_tables = utility_get_option_string_table_size (arg_map);
  num_tables -= 1;

  if (index_name != NULL && num_tables != 1)
    {
      PRINT_AND_LOG_ERR_MSG ("Only one table is supported to check specific index.\n");
      goto error_exit;
    }

  darray = da_create (num_tables, SM_MAX_IDENTIFIER_LENGTH);
  if (darray == NULL)
    {
      perror ("calloc");
      util_log_write_errid (MSGCAT_UTIL_GENERIC_NO_MEM);
      goto error_exit;
    }

  if (num_tables > 0)
    {
      char class_name_buf[SM_MAX_IDENTIFIER_LENGTH];
      char *class_name;

      for (i = 0; i < num_tables; i++)
	{
	  class_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, i + 1);
	  if (class_name == NULL)
	    {
	      continue;
	    }

	  if (utility_check_class_name (class_name) != NO_ERROR)
	    {
	      goto error_exit;
	    }

	  strncpy_bufsize (class_name_buf, class_name);

	  if (da_add (darray, class_name_buf) != NO_ERROR)
	    {
	      util_log_write_errid (MSGCAT_UTIL_GENERIC_NO_MEM);
	      perror ("calloc");
	      goto error_exit;
	    }
	}
    }

  if (fname != NULL)
    {
      if (util_get_table_list_from_file (fname, darray) != NO_ERROR)
	{
	  goto error_exit;
	}
    }

  num_tables = da_size (darray);

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (arg->thin)
    {
      char *names = util_thin_join_names (darray);
      int status = EXIT_FAILURE;

      if (names == NULL)
	{
	  util_log_write_errid (MSGCAT_UTIL_GENERIC_NO_MEM);
	  goto error_exit;
	}
      if (util_thin_connect (arg->command_name, database_name, dba_password, true, stdout) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
	}
      else
	{
	  status = util_thin_request (flag, 0, 0, 0, names, index_name, er_get_msglog_filename ());
	  csql_wire_disconnect ();
	}
      free (names);
      da_destroy (darray);
      return status;
    }

  if (util_restart_as_dba (arg->command_name, database_name, dba_password, DB_CLIENT_TYPE_ADMIN_UTILITY) == NO_ERROR)
    {
      if (num_tables > 0)
	{
	  BTID_SET_NULL (&index_btid);
	  oids = util_get_class_oids_and_index_btid (darray, index_name, &index_btid);
	  if (oids == NULL)
	    {
	      db_shutdown ();
	      goto error_exit;
	    }
	}

      if (db_set_isolation (TRAN_READ_COMMITTED) != NO_ERROR
	  || boot_check_db_consistency (flag, oids, num_tables, &index_btid) != NO_ERROR)
	{
	  const char *tmpname;

	  if ((tmpname = er_get_msglog_filename ()) == NULL)
	    {
	      tmpname = "/dev/null";
	    }
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHECKDB,
						 CHECKDB_MSG_INCONSISTENT), tmpname);

	  if (repair_plink || repair)
	    {
	      db_commit_transaction ();
	    }
	  util_log_write_errstr ("%s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
      if (repair_plink || repair)
	{
	  db_commit_transaction ();
	}
      db_shutdown ();
    }
  else
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  if (darray != NULL)
    {
      da_destroy (darray);
    }
  if (oids != NULL)
    {
      free (oids);
    }

  return EXIT_SUCCESS;

print_check_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHECKDB, CHECKDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (darray != NULL)
    {
      da_destroy (darray);
    }
  if (oids != NULL)
    {
      free (oids);
    }

  return EXIT_FAILURE;
}


/*
 * A thin command tool: the utility's work runs in the server. The tool opens a session on the server's local
 * socket as DBA, sends the utility's requests and writes the text the server returns.
 */

/*
 * flashback_thin_pager_rows () - how the server pages flashback's summary
 *   return: -1 when the tool's input is not a terminal (no paging), the terminal's rows, 0 when they are unknown
 */
static int
flashback_thin_pager_rows (void)
{
#if !defined(WINDOWS)
  struct winsize w;

  if (!isatty (STDIN_FILENO))
    {
      return -1;
    }
  return (ioctl (STDOUT_FILENO, TIOCGWINSZ, &w) != 0) ? 0 : w.ws_row;
#else
  return -1;
#endif
}

/*
 * util_thin_prompt () - the server asks the operator in the middle of the utility's work
 *   return: NO_ERROR, or an error when there is no answer
 *   answer(out): at most CAS_CSQL_PROMPT_ANSWER_MAX bytes, terminated
 */
static int
util_thin_prompt (int kind, int range_low, int range_high, int reprompt_value, const char *prompt,
		  const char *failure_prompt, const char *secondary_prompt, char *answer)
{
  if (kind == CAS_CSQL_PROMPT_KEY)
    {
      int c;
#if !defined(WINDOWS)
      struct termios oldt, newt;

      fputs (prompt, stdout);
      fflush (stdout);
      tcgetattr (STDIN_FILENO, &oldt);
      newt = oldt;
      newt.c_lflag &= ~(ICANON);
      tcsetattr (STDIN_FILENO, TCSANOW, &newt);
      c = getchar ();
      tcsetattr (STDIN_FILENO, TCSANOW, &oldt);
#else
      fputs (prompt, stdout);
      fflush (stdout);
      c = getchar ();
#endif
      answer[0] = (c == EOF) ? '\0' : (char) c;
      answer[1] = '\0';
      return (c == EOF) ? ER_FAILED : NO_ERROR;
    }
#if defined(SA_MODE)
  /* the standalone way of asking is the one a tool needs: on its own terminal */
  return fileio_request_user_response (NULL, (FILEIO_REMOTE_PROMPT_TYPE) kind, prompt, answer, failure_prompt,
				       range_low, range_high, secondary_prompt, reprompt_value);
#else
  return ER_FAILED;
#endif
}

/*
 * util_thin_connect () - open the utility's session
 *   return: NO_ERROR, or the error the connection ended with (its message: util_thin_error ())
 *   command_name(in): the utility's name
 *   database_name(in):
 *   dba_password(in): NULL or "" for none
 *   trust_os_user(in): the utility ran as DBA without a password, and its OS user is taken for it
 *   outfp(in): where the utility's output goes
 */
static int
util_thin_connect (const char *command_name, const char *database_name, const char *dba_password, bool trust_os_user,
		   FILE * outfp)
{
  csql_wire_set_utility (command_name, trust_os_user);
  csql_wire_set_prompt_handler (util_thin_prompt);
  csql_Output_fp = outfp;
  csql_Error_fp = stderr;
  csql_Pager_cmd[0] = '\0';

  return csql_wire_connect (database_name, "DBA", (dba_password != NULL && dba_password[0] != '\0')
			    ? dba_password : NULL, DB_CLIENT_TYPE_ADMIN_UTILITY);
}

static const char *
util_thin_error (void)
{
  char *msg = NULL;

  (void) csql_wire_last_error (&msg);
  return msg != NULL ? msg : "";
}

/*
 * util_thin_request () - send one request of the utility and write the text of its reply
 *   return: the status the server ended the request with; EXIT_FAILURE, with the error printed, when the
 *           request did not reach the utility or its reply was lost
 *   int_args(in): CAS_CSQL_UTILITY_INT_ARGS integers
 */
static int
util_thin_request8 (const int *int_args, const char *s0, const char *s1, const char *s2)
{
  const char *const str_args[CAS_CSQL_UTILITY_STR_ARGS] = { s0, s1, s2 };
  int status;

  status = csql_wire_utility (int_args, str_args);
  if (csql_wire_last_error (NULL) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
      return EXIT_FAILURE;
    }
  return status;
}

/* util_thin_request () - util_thin_request8 () for a utility that needs at most 4 of the request's integers */
static int
util_thin_request (int i0, int i1, int i2, int i3, const char *s0, const char *s1, const char *s2)
{
  const int int_args[CAS_CSQL_UTILITY_INT_ARGS] = { i0, i1, i2, i3 };

  return util_thin_request8 (int_args, s0, s1, s2);
}

/*
 * util_thin_intr_handler() - SIGINT ends what the server is running for the tool
 */
#if defined(WINDOWS)
static BOOL WINAPI
#else
static void
#endif
util_thin_intr_handler (int sig_no)
{
  csql_wire_cancel ();
#if defined(WINDOWS)
  return TRUE;
#endif
}

/*
 * util_thin_join_names () - the names of a list in one string, a line each
 *   return: the string to free, NULL when out of memory
 */
static char *
util_thin_join_names (dynamic_array * darray)
{
  char name[SM_MAX_IDENTIFIER_LENGTH];
  int i, count = da_size (darray);
  char *names = (char *) malloc ((size_t) count * (SM_MAX_IDENTIFIER_LENGTH + 1) + 1);
  char *p = names;

  for (i = 0; names != NULL && i < count; i++)
    {
      name[0] = '\0';
      (void) da_get (darray, i, name);
      p += sprintf (p, "%s\n", name);
    }
  if (names != NULL)
    {
      *p = '\0';
    }
  return names;
}

/*
 * spacedb() - spacedb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
spacedb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *output_file = NULL;
  const char *size_unit;
  T_SPACEDB_SIZE_UNIT size_unit_type;

  bool summarize, purpose;
  FILE *outfp = NULL;
  const char *dba_password = NULL;

  /* todo: there is a lot of work to do here */

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_space_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_space_usage;
    }

  output_file = utility_get_option_string_value (arg_map, SPACE_OUTPUT_FILE_S, 0);
  size_unit = utility_get_option_string_value (arg_map, SPACE_SIZE_UNIT_S, 0);
  summarize = utility_get_option_bool_value (arg_map, SPACE_SUMMARIZE_S);
  purpose = utility_get_option_bool_value (arg_map, SPACE_PURPOSE_S);
  dba_password = utility_get_option_string_value (arg_map, SPACE_DBA_PASSWORD_S, 0);

  size_unit_type = SPACEDB_SIZE_UNIT_HUMAN_READABLE;

  if (size_unit != NULL)
    {
      if (strcasecmp (size_unit, "page") == 0)
	{
	  size_unit_type = SPACEDB_SIZE_UNIT_PAGE;
	}
      else if (strcasecmp (size_unit, "m") == 0)
	{
	  size_unit_type = SPACEDB_SIZE_UNIT_MBYTES;
	}
      else if (strcasecmp (size_unit, "g") == 0)
	{
	  size_unit_type = SPACEDB_SIZE_UNIT_GBYTES;
	}
      else if (strcasecmp (size_unit, "t") == 0)
	{
	  size_unit_type = SPACEDB_SIZE_UNIT_TBYTES;
	}
      else if (strcasecmp (size_unit, "h") != 0)
	{
	  /* invalid option string */
	  goto print_space_usage;
	}
    }

  if (output_file == NULL)
    {
      outfp = stdout;
    }
  else
    {
      outfp = fopen (output_file, "w");
      if (outfp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_BAD_OUTPUT),
				 output_file);
	  goto error_exit;
	}
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (arg->thin)
    {
      int status;

      if (util_thin_connect (arg->command_name, database_name, dba_password, true, outfp) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
	  goto error_exit;
	}
      status = util_thin_request (size_unit_type, summarize, purpose, 0, database_name, NULL, NULL);
      csql_wire_disconnect ();
      if (outfp != stdout)
	{
	  fclose (outfp);
	}
      return status;
    }

  /* tuning system parameters */
  sysprm_set_force (PRM_ID_PB_NBUFFERS, "1024");

  /* should have little copyright herald message ? */
  if (util_restart_as_dba (arg->command_name, database_name, dba_password, DB_CLIENT_TYPE_ADMIN_UTILITY) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (ER_WARNING_SEVERITY));
      goto error_exit;
    }

  if (spacedb_print (outfp, database_name, size_unit_type, summarize, purpose) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (ER_WARNING_SEVERITY));
      db_shutdown ();
      goto error_exit;
    }

  db_shutdown ();
  if (outfp != stdout)
    {
      fclose (outfp);
    }

  return EXIT_SUCCESS;

print_space_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_SPACEDB, SPACEDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (outfp != stdout && outfp != NULL)
    {
      fclose (outfp);
    }
  return EXIT_FAILURE;
}

/*
 * acldb() -
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
acldb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  bool reload;
  int ret_code = EXIT_SUCCESS;
  const char *dba_password = NULL;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_acl_usage;
    }

  reload = utility_get_option_bool_value (arg_map, ACLDB_RELOAD_S);
  dba_password = utility_get_option_string_value (arg_map, ACLDB_DBA_PASSWORD_S, 0);

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_acl_usage;
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* error message log file */
  sprintf (er_msg_file, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (util_thin_connect (arg->command_name, database_name, dba_password, true, stdout) != NO_ERROR)
    {
      fprintf (stderr, "%s\n", util_thin_error ());
      goto error_exit;
    }

  ret_code = util_thin_request (reload, 0, 0, 0, NULL, NULL, NULL);
  csql_wire_disconnect ();

  return ret_code;

print_acl_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ACLDB, ACLDB_MSG_USAGE),
	   basename (arg->argv0));
error_exit:
  return EXIT_FAILURE;
}

/*
 * lockdb() - lockdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
lockdb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *output_file = NULL;
  FILE *outfp = NULL;
  int is_contention;
  int status;
  const char *dba_password = NULL;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_lock_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_lock_usage;
    }

  is_contention = utility_get_option_bool_value (arg_map, LOCK_DISPLAY_CONTENTION_S);
  dba_password = utility_get_option_string_value (arg_map, LOCK_DBA_PASSWORD_S, 0);
  output_file = utility_get_option_string_value (arg_map, LOCK_OUTPUT_FILE_S, 0);
  if (output_file == NULL)
    {
      outfp = stdout;
    }
  else
    {
      outfp = fopen (output_file, "w");
      if (outfp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOCKDB, LOCKDB_MSG_BAD_OUTPUT),
				 output_file);
	  goto error_exit;
	}
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (util_thin_connect (arg->command_name, database_name, dba_password, true, outfp) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
      goto error_exit;
    }

  status = util_thin_request (is_contention, 0, 0, 0, NULL, NULL, NULL);
  csql_wire_disconnect ();

  if (outfp != stdout)
    {
      fclose (outfp);
    }

  return status;

print_lock_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOCKDB, LOCKDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (outfp != stdout && outfp != NULL)
    {
      fclose (outfp);
    }
  return EXIT_FAILURE;
}


/*
 * tranlist() -
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
tranlist (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
#if defined(NEED_PRIVILEGE_PASSWORD)
  const char *username;
  const char *password;
#endif
  int status;
  int sort_column;
  bool sort_desc;
  bool is_summary, full_sqltext = false, is_global;
  const char *dba_password = NULL;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_tranlist_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_tranlist_usage;
    }

#if defined(NEED_PRIVILEGE_PASSWORD)
  username = utility_get_option_string_value (arg_map, TRANLIST_USER_S, 0);
  password = utility_get_option_string_value (arg_map, TRANLIST_PASSWORD_S, 0);
#endif
  is_summary = utility_get_option_bool_value (arg_map, TRANLIST_SUMMARY_S);
  sort_column = utility_get_option_int_value (arg_map, TRANLIST_SORT_KEY_S);
  sort_desc = utility_get_option_bool_value (arg_map, TRANLIST_REVERSE_S);
  full_sqltext = utility_get_option_bool_value (arg_map, TRANLIST_FULL_SQL_S);
  dba_password = utility_get_option_string_value (arg_map, TRANLIST_DBA_PASSWORD_S, 0);
  is_global = utility_get_option_bool_value (arg_map, TRANLIST_GLOBAL_S);

#if defined(NEED_PRIVILEGE_PASSWORD)
  if (username == NULL)
    {
      /* default : DBA user */
      username = "DBA";
    }
#endif

  if (check_database_name (database_name) != NO_ERROR)
    {
      goto error_exit;
    }

  /* the sort key is for the transaction table only; --global does not use it */
  if (!is_global && (sort_column > 10 || sort_column < 0 || (is_summary && sort_column > 5)))
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST,
					     TRANLIST_MSG_INVALID_SORT_KEY), sort_column);
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (util_thin_connect (arg->command_name, database_name, dba_password, true, stdout) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s: %s. \n\n", arg->command_name, util_thin_error ());
      goto error_exit;
    }

  {
    const int int_args[CAS_CSQL_UTILITY_INT_ARGS] = { is_summary, sort_column, sort_desc, full_sqltext, is_global };

    status = util_thin_request8 (int_args, NULL, NULL, NULL);
  }
  csql_wire_disconnect ();
  return status;

print_tranlist_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
}

/*
 * killtran() - killtran main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
killtran (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *kill_tran_index;
  const char *kill_progname;
  const char *kill_user;
  const char *kill_host;
  const char *kill_sql_id;
  const char *dba_password;
  bool dump_trantab_flag;
  bool force = true;
  int isbatch;
  char *passbuf = NULL;
  bool include_query_exec_info;
  int error;
  int status;
  int kill_by = KILLTRAN_BY_NONE;
  const char *kill_value = NULL;
  bool commit_prepared, rollback_prepared, forget;
  const char *xid_arg;
  int op_2pc = 0, num_ops_2pc, tran_index_2pc = NULL_TRAN_INDEX, gtrid_2pc = 0, bqual_2pc = 0;
  XID xid_2pc;
  bool is_coord_2pc = false;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_killtran_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_killtran_usage;
    }

  kill_tran_index = utility_get_option_string_value (arg_map, KILLTRAN_KILL_TRANSACTION_INDEX_S, 0);
  kill_user = utility_get_option_string_value (arg_map, KILLTRAN_KILL_USER_NAME_S, 0);
  kill_host = utility_get_option_string_value (arg_map, KILLTRAN_KILL_HOST_NAME_S, 0);
  kill_progname = utility_get_option_string_value (arg_map, KILLTRAN_KILL_PROGRAM_NAME_S, 0);
  kill_sql_id = utility_get_option_string_value (arg_map, KILLTRAN_KILL_SQL_ID_S, 0);

  force = utility_get_option_bool_value (arg_map, KILLTRAN_FORCE_S);
  dba_password = utility_get_option_string_value (arg_map, KILLTRAN_DBA_PASSWORD_S, 0);
  dump_trantab_flag = utility_get_option_bool_value (arg_map, KILLTRAN_DISPLAY_INFORMATION_S);

  include_query_exec_info = utility_get_option_bool_value (arg_map, KILLTRAN_DISPLAY_QUERY_INFO_S);

  commit_prepared = utility_get_option_bool_value (arg_map, KILLTRAN_COMMIT_PREPARED_S);
  rollback_prepared = utility_get_option_bool_value (arg_map, KILLTRAN_ROLLBACK_PREPARED_S);
  forget = utility_get_option_bool_value (arg_map, KILLTRAN_FORGET_S);
  xid_arg = utility_get_option_string_value (arg_map, KILLTRAN_XID_S, 0);

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* a distributed (2PC) transaction: end a prepared branch, or forget a decision */
  num_ops_2pc = (commit_prepared ? 1 : 0) + (rollback_prepared ? 1 : 0) + (forget ? 1 : 0);
  if (num_ops_2pc > 1)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
					     KILLTRAN_MSG_2PC_MANY_ACTIONS));
      goto error_exit;
    }
  if (num_ops_2pc == 0 && xid_arg != NULL)
    {
      goto print_killtran_usage;
    }
  if (num_ops_2pc == 1)
    {
      bool has_index = (kill_tran_index != NULL && kill_tran_index[0] != '\0');
      bool has_xid = (xid_arg != NULL && xid_arg[0] != '\0');

      /* the options that select or list ordinary transactions do not go with it */
      if ((kill_user != NULL && kill_user[0] != '\0') || (kill_host != NULL && kill_host[0] != '\0')
	  || (kill_progname != NULL && kill_progname[0] != '\0') || (kill_sql_id != NULL && kill_sql_id[0] != '\0')
	  || dump_trantab_flag || include_query_exec_info)
	{
	  goto print_killtran_usage;
	}

      /* a prepared branch by its XID or its one transaction index; a forgotten decision by its XID only */
      if ((forget && (has_index || !has_xid)) || (!forget && has_index == has_xid)
	  || (has_index && parse_int (&tran_index_2pc, kill_tran_index, 10) != 0) || (has_index && tran_index_2pc <= 0))
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
						 KILLTRAN_MSG_2PC_BAD_TARGET));
	  goto error_exit;
	}

      /* <gtrid>:<bqual> is an undelivered decision of this database as a coordinator, for --forget only; the
       * server reads the XID again from the same text */
      if (has_xid && (!killtran_parse_xid (xid_arg, &xid_2pc, &is_coord_2pc, &gtrid_2pc, &bqual_2pc)
		      || (is_coord_2pc && !forget)))
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
						 KILLTRAN_MSG_2PC_INVALID_XID), xid_arg);
	  goto error_exit;
	}

      op_2pc = commit_prepared ? LOG_2PC_RESOLVE_COMMIT_PREPARED
	: (rollback_prepared ? LOG_2PC_RESOLVE_ROLLBACK_PREPARED : LOG_2PC_RESOLVE_FORGET);
    }

  isbatch = 0;
  if (kill_tran_index != NULL && strlen (kill_tran_index) != 0)
    {
      isbatch++;
    }
  if (kill_user != NULL && strlen (kill_user) != 0)
    {
      isbatch++;
    }
  if (kill_host != NULL && strlen (kill_host) != 0)
    {
      isbatch++;
    }
  if (kill_progname != NULL && strlen (kill_progname) != 0)
    {
      isbatch++;
    }
  if (kill_sql_id != NULL && strlen (kill_sql_id) != 0)
    {
      isbatch++;
    }

  if (isbatch > 1)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN, KILLTRAN_MSG_MANY_ARGS));
      goto error_exit;
    }
  if (op_2pc != 0)
    {
      /* it changes the database: connect as -i does, with -p */
      isbatch = 1;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (isbatch == 0)
    {
      /* -p goes only with a kill option. Without one, killtran only lists the transactions and connects as the
       * other admin utilities do, without a password */
      if (dba_password != NULL)
	{
	  goto print_killtran_usage;
	}
      error = util_thin_connect (arg->command_name, database_name, NULL, true, stdout);
    }
  else
    {
      /* first try with the password given (possibly none) */
      error = util_thin_connect (arg->command_name, database_name, dba_password, false, stdout);
      if (error != NO_ERROR && csql_wire_prompt_password () && (dba_password == NULL || strlen (dba_password) == 0))
	{
	  /* get password interactively and try again */
	  passbuf = getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
					     KILLTRAN_MSG_DBA_PASSWORD));
	  error = util_thin_connect (arg->command_name, database_name, passbuf, false, stdout);
	}
    }
  if (error != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
      goto error_exit;
    }

  /* only one of the kill options is given: the server gets which one, and its value */
  if (kill_tran_index != NULL && strlen (kill_tran_index) != 0)
    {
      kill_by = KILLTRAN_BY_TRAN_INDEX;
      kill_value = kill_tran_index;
    }
  else if (kill_user != NULL && strlen (kill_user) != 0)
    {
      kill_by = KILLTRAN_BY_USER;
      kill_value = kill_user;
    }
  else if (kill_host != NULL && strlen (kill_host) != 0)
    {
      kill_by = KILLTRAN_BY_HOST;
      kill_value = kill_host;
    }
  else if (kill_progname != NULL && strlen (kill_progname) != 0)
    {
      kill_by = KILLTRAN_BY_PROGRAM;
      kill_value = kill_progname;
    }
  else if (kill_sql_id != NULL && strlen (kill_sql_id) != 0)
    {
      kill_by = KILLTRAN_BY_SQL_ID;
      kill_value = kill_sql_id;
    }

  if (op_2pc != 0)
    {
      status = util_thin_request (KILLTRAN_REQ_2PC, op_2pc, !force, tran_index_2pc, xid_arg, NULL, NULL);
    }
  else
    {
      status = util_thin_request (KILLTRAN_REQ_RUN, kill_by, !force, (dump_trantab_flag ? KILLTRAN_SHOW_SUMMARY : 0)
				  | (include_query_exec_info ? KILLTRAN_SHOW_QUERY_INFO : 0), kill_value, NULL, NULL);
    }
  if (status == KILLTRAN_STATUS_VERIFY)
    {
      /* the server showed what it is about to kill and waits for the answer */
      int ch;

      fflush (stdout);
      ch = getc (stdin);
      status = EXIT_FAILURE;
      if (ch == 'Y' || ch == 'y')
	{
	  status = util_thin_request (KILLTRAN_REQ_KILL_VERIFIED, 0, 0, 0, NULL, NULL, NULL);
	}
      else if (op_2pc != 0)
	{
	  fprintf (stdout, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
						 KILLTRAN_MSG_2PC_CANCELED));
	}
    }
  csql_wire_disconnect ();
  return status;

print_killtran_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN, KILLTRAN_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
}

/*
 * plandump() - plandump main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
plandump (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *output_file = NULL;
  char *sha1 = NULL;
  bool drop_flag = false;
  bool drop_clone_flag = false;
  FILE *outfp = NULL;
  int status;
  const char *dba_password = NULL;

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_plandump_usage;
    }

  drop_flag = utility_get_option_bool_value (arg_map, PLANDUMP_DROP_S);
  output_file = utility_get_option_string_value (arg_map, PLANDUMP_OUTPUT_FILE_S, 0);
  sha1 = utility_get_option_string_value (arg_map, PLANDUMP_SHA1_S, 0);
  drop_clone_flag = utility_get_option_bool_value (arg_map, PLANDUMP_DROP_CLONE_S);
  dba_password = utility_get_option_string_value (arg_map, PLANDUMP_DBA_PASSWORD_S, 0);

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_plandump_usage;
    }

  if (drop_clone_flag && drop_flag)
    {
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PLANDUMP, PLANDUMP_MSG_BAD_OPTION));
      goto print_plandump_usage;
    }

  if (output_file == NULL)
    {
      outfp = stdout;
    }
  else
    {
      outfp = fopen (output_file, "w");
      if (outfp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PLANDUMP,
						 PLANDUMP_MSG_BAD_OUTPUT), output_file);
	  goto error_exit;
	}
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (util_thin_connect (arg->command_name, database_name, dba_password, true, outfp) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
      goto error_exit;
    }

  status = util_thin_request (drop_clone_flag, drop_flag, sha1 != NULL, 0, sha1, NULL, NULL);
  csql_wire_disconnect ();
  if (status != EXIT_SUCCESS)
    {
      goto error_exit;
    }

  if (outfp != stdout)
    {
      fclose (outfp);
    }

  return EXIT_SUCCESS;

print_plandump_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PLANDUMP, PLANDUMP_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (outfp != stdout && outfp != NULL)
    {
      fclose (outfp);
    }
  return EXIT_FAILURE;
}

/*
 * paramdump() - paramdump main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
paramdump (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *output_file = NULL;
  bool both_flag = false;
  bool ha_only_flag = false;
  bool exclude_ha_flag = false;
  bool for_cm_flag = false;
  const char *hexa_string;
  FILE *outfp = NULL;
  unsigned int added_in_flags, out_flags, dump_flags;
  const char *dba_password = NULL;
  const char *error_string;
  int error;
  int status = EXIT_SUCCESS;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_dumpparam_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_dumpparam_usage;
    }

  output_file = utility_get_option_string_value (arg_map, PARAMDUMP_OUTPUT_FILE_S, 0);
  both_flag = utility_get_option_bool_value (arg_map, PARAMDUMP_BOTH_S);
  ha_only_flag = utility_get_option_bool_value (arg_map, PARAMDUMP_HA_ONLY_S);
  exclude_ha_flag = utility_get_option_bool_value (arg_map, PARAMDUMP_EXCLUDE_HA_S);
  dba_password = utility_get_option_string_value (arg_map, PARAMDUMP_DBA_PASSWORD_S, 0);

  /* --dump-flag is hidden option intended for developers or technical supoort */
  hexa_string = utility_get_option_string_value (arg_map, PARAMDUMP_DUMP_FLAG_S, 0);

  /* --for-cm is hidden option to maintain compatibility with cubrid manager */
  for_cm_flag = utility_get_option_bool_value (arg_map, PARAMDUMP_FOR_CM_S);

  if (ha_only_flag && exclude_ha_flag)
    {
      fprintf (stderr, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PARAMDUMP, PARAMDUMP_MSG_BAD_OPTION));
      goto print_dumpparam_usage;
    }

  if (output_file == NULL)
    {
      outfp = stdout;
    }
  else
    {
      outfp = fopen (output_file, "w");
      if (outfp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PARAMDUMP,
						 PARAMDUMP_MSG_BAD_OUTPUT), output_file);
	  goto error_exit;
	}
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  added_in_flags = PRM_EMPTY_FLAG;
  out_flags = PRM_HIDDEN;

  /* ignore another options and print old style, when using --for-cm (that is, for_cm_flag is true.)  */
  if (for_cm_flag == false)
    {
      if (ha_only_flag)
	{
	  added_in_flags |= PRM_FOR_HA;
	}
      else if (exclude_ha_flag)
	{
	  out_flags |= PRM_FOR_HA;
	}

      if (hexa_string != NULL)
	{
	  dump_flags = (unsigned int) strtoul (hexa_string, NULL, 16);
	  added_in_flags |= dump_flags;
	  out_flags &= ~dump_flags;
	}
    }

  if (arg->thin)
    {
      error = util_thin_connect (arg->command_name, database_name, dba_password, true, outfp);
      error_string = util_thin_error ();
    }
  else
    {
      error = util_restart_as_dba (arg->command_name, database_name, dba_password, DB_CLIENT_TYPE_ADMIN_UTILITY);
      error_string = db_error_string (3);
    }
  if (error != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", error_string);
      goto error_exit;
    }

  if (!arg->thin)
    {
      if (for_cm_flag)
	{
	  fprintf (outfp, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PARAMDUMP,
						PARAMDUMP_MSG_STANDALONE_PARAMETER));
	  sysprm_dump_parameters (outfp, ' ', PRM_FOR_CLIENT | PRM_FOR_SERVER, PRM_OR_CONDITION, out_flags,
				  PRM_OR_CONDITION, true);
	}
      else
	{
	  paramdump_print_client (outfp, PRM_FOR_CLIENT | added_in_flags, PRM_AND_CONDITION, out_flags, false);
	  paramdump_print_server (outfp, database_name, false, added_in_flags, out_flags);
	}
      db_shutdown ();
    }
  else
    {
      status = util_thin_request (for_cm_flag, (int) added_in_flags, (int) out_flags, both_flag, database_name, NULL,
				  NULL);
      csql_wire_disconnect ();
    }

  if (outfp != stdout)
    {
      fclose (outfp);
    }

  return status;

print_dumpparam_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_PARAMDUMP, PARAMDUMP_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (outfp != stdout && outfp != NULL)
    {
      fclose (outfp);
    }
  return EXIT_FAILURE;
}

/*
 * statdump() - statdump main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
statdump (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *output_file = NULL;
  int interval;
  bool cumulative;
  const char *substr;
  FILE *outfp = NULL;
  const char *dba_password = NULL;
  int status;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_statdump_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_statdump_usage;
    }

  output_file = utility_get_option_string_value (arg_map, STATDUMP_OUTPUT_FILE_S, 0);
  interval = utility_get_option_int_value (arg_map, STATDUMP_INTERVAL_S);
  if (interval < 0)
    {
      goto print_statdump_usage;
    }
  cumulative = utility_get_option_bool_value (arg_map, STATDUMP_CUMULATIVE_S);
  substr = utility_get_option_string_value (arg_map, STATDUMP_SUBSTR_S, 0);
  dba_password = utility_get_option_string_value (arg_map, STATDUMP_DBA_PASSWORD_S, 0);

  if (interval == 0)
    {
      cumulative = true;
    }

  if (output_file == NULL)
    {
      outfp = stdout;
    }
  else
    {
      outfp = fopen (output_file, "w");
      if (outfp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_STATDUMP,
						 STATDUMP_MSG_BAD_OUTPUT), output_file);
	  goto error_exit;
	}
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (util_thin_connect (arg->command_name, database_name, dba_password, true, outfp) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
      goto error_exit;
    }

  if (interval > 0)
    {
      /* the server prints at every interval until the request is cancelled */
#if defined(WINDOWS)
      SetConsoleCtrlHandler ((PHANDLER_ROUTINE) util_thin_intr_handler, TRUE);
#else
      os_set_signal_handler (SIGINT, util_thin_intr_handler);
#endif
    }

  status = util_thin_request (interval, cumulative, substr != NULL, 0, substr, NULL, NULL);
  csql_wire_disconnect ();
  if (status != EXIT_SUCCESS)
    {
      goto error_exit;
    }

  if (outfp != stdout)
    {
      fclose (outfp);
    }

  return EXIT_SUCCESS;

print_statdump_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_STATDUMP, STATDUMP_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (outfp != stdout && outfp != NULL)
    {
      fclose (outfp);
    }
  return EXIT_FAILURE;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/* check ha_mode is turned on in the server */
static int
check_server_ha_mode (void)
{
  char prm_buf[LINE_MAX], *prm_val;

  strcpy (prm_buf, prm_get_name (PRM_ID_HA_MODE));
  if (db_get_system_parameters (prm_buf, LINE_MAX - 1) != NO_ERROR)
    {
      return ER_FAILED;
    }
  prm_val = strchr (prm_buf, '=');
  if (prm_val == NULL)
    {
      return ER_FAILED;
    }
  if (strcmp (prm_val + 1, "y") != 0)
    {
      return ER_FAILED;
    }
  return NO_ERROR;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * changemode() - changemode main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 *
 * TODO: this is really confusing. changemode utility actually changes HA state and not HA mode. They are two different
 *       things.
 */
int
changemode (UTIL_FUNCTION_ARG * arg)
{
#if defined (WINDOWS)
  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHANGEMODE,
					 CHANGEMODE_MSG_HA_NOT_SUPPORT), basename (arg->argv0));

  return EXIT_FAILURE;
#else /* WINDOWS */
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  char *mode_name;
  int status;
  HA_SERVER_STATE ha_state = HA_SERVER_STATE_NA;
  bool force;
  int timeout;
  const char *dba_password = NULL;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_changemode_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_changemode_usage;
    }

  mode_name = utility_get_option_string_value (arg_map, CHANGEMODE_MODE_S, 0);
  force = utility_get_option_bool_value (arg_map, CHANGEMODE_FORCE_S);
  timeout = utility_get_option_int_value (arg_map, CHANGEMODE_TIMEOUT_S);
  dba_password = utility_get_option_string_value (arg_map, CHANGEMODE_DBA_PASSWORD_S, 0);

  if (timeout == -1)
    {
      timeout = HA_CHANGE_MODE_DEFAULT_TIMEOUT_IN_SECS;
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* check mode_name option argument */
  if (mode_name != NULL)
    {
      int keyval = -1;
      if (changemode_keyword (&keyval, &mode_name) != NO_ERROR)
	{
	  if (sscanf (mode_name, "%d", &keyval) != 1)
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHANGEMODE,
						     CHANGEMODE_MSG_BAD_MODE), mode_name);
	      goto error_exit;
	    }
	}
      ha_state = (HA_SERVER_STATE) keyval;
      if (!(ha_state == HA_SERVER_STATE_ACTIVE || ha_state == HA_SERVER_STATE_STANDBY
	    || ha_state == HA_SERVER_STATE_MAINTENANCE))
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHANGEMODE,
						 CHANGEMODE_MSG_BAD_MODE), mode_name);
	  goto error_exit;
	}
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (util_thin_connect (arg->command_name, database_name, dba_password, true, stdout) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
      goto error_exit;
    }

  status = util_thin_request (mode_name != NULL, (int) ha_state, force, timeout, database_name, NULL, NULL);
  csql_wire_disconnect ();
  return status;

print_changemode_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHANGEMODE, CHANGEMODE_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  return EXIT_FAILURE;
#endif /* !WINDOWS */
}

static char *
generate_violation_list_file_name (char *out, char *database_name, const char *util_name)
{
  time_t log_time;
  struct tm log_tm, *log_tm_p = &log_tm;

  log_time = time (NULL);
  log_tm_p = localtime_r (&log_time, &log_tm);
  if (log_tm_p != NULL)
    {
      snprintf (out, PATH_MAX - 1, "%s_%s_%04d%02d%02d_%02d%02d.list",
		database_name, util_name, log_tm_p->tm_year + 1900, log_tm_p->tm_mon + 1, log_tm_p->tm_mday,
		log_tm_p->tm_hour, log_tm_p->tm_min);
    }
  return out;
}

static FILE *
open_violation_list_file (const char *database_name, const char *util_name, char *file_path, size_t file_path_size)
{
  char violation_list_file[PATH_MAX];
  envvar_logdir_file (file_path, file_path_size,
		      generate_violation_list_file_name (violation_list_file, (char *) database_name, util_name));
  file_path[file_path_size - 1] = '\0';

  return fopen (file_path, "w");
}

static int
get_repl_check_flags (UTIL_ARG_MAP * arg_map)
{
  bool rk_flag = false, fk_flag = false;
  int repl_check_flags = 0;

  rk_flag = utility_get_option_bool_value (arg_map, RKCHECK_CHECK_RK_CONSTRAINT_S);
  fk_flag = utility_get_option_bool_value (arg_map, RKCHECK_CHECK_FK_CONSTRAINT_S);

  if (rk_flag)
    {
      repl_check_flags |= REPL_CHECK_RK;
    }

  if (fk_flag)
    {
      repl_check_flags |= REPL_CHECK_FK;
    }

  if (repl_check_flags == 0)
    {
      repl_check_flags = REPL_CHECK_RK | REPL_CHECK_FK;
    }

  return repl_check_flags;
}


/*
 * rkcheck() - rkcheck(replication key check) main routine
 *   return: 
 */
int
rkcheck (UTIL_FUNCTION_ARG * arg)
{
  int err = NO_ERROR;
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char *database_name = NULL;
  char tmp_database_name[CUB_MAXHOSTNAMELEN];
  char er_msg_file[PATH_MAX];
  char violation_list_file[PATH_MAX];
  FILE *fp = NULL;
  int repl_check_flags = 0;

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      err = EXIT_FAILURE;
      goto print_rkcheck_usage;
    }

  repl_check_flags = get_repl_check_flags (arg_map);

  /* error message log file */
  snprintf (er_msg_file, PATH_MAX, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (strchr (database_name, '@') == NULL)
    {
      /* TODO: Handle truncation explicitly here; keep this in sync with applyinfo() local_database_name build path. */
      snprintf (tmp_database_name, sizeof (tmp_database_name), "%s@localhost", database_name);
      database_name = tmp_database_name;
    }

  if (check_database_name (database_name))
    {
      err = ER_FAILED;
      goto end2;
    }

  if (util_thin_connect (arg->command_name, database_name, NULL, true, stdout) != NO_ERROR)
    {
      err = ER_FAILED;
      PRINT_AND_LOG_ERR_MSG ("%s: %s\n", arg->command_name, util_thin_error ());
      goto end2;
    }

  err = util_thin_request (RKCHECK_REQ_IS_ENABLED, 0, 0, 0, NULL, NULL, NULL);
  if (err != RKCHECK_STATUS_ENABLED)
    {
      /* the replication option is off (nothing to check), or the request failed */
      err = (err == EXIT_SUCCESS) ? NO_ERROR : ER_FAILED;
      goto end1;
    }

  /* Create the list file only after the server is confirmed to be running
   * normally, in order to avoid generating unnecessary files.
   */
  fp = open_violation_list_file (database_name, arg->command_name, violation_list_file, PATH_MAX);
  if (fp == NULL)
    {
      err = ER_FAILED;
      PRINT_AND_LOG_ERR_MSG (utility_get_generic_message (MSGCAT_UTIL_GENERIC_FILEOPEN_ERROR), violation_list_file);
      goto end1;
    }

  /* the list goes to the file, the summary to the terminal */
  csql_Output_fp = fp;
  err = util_thin_request (RKCHECK_REQ_CHECK, repl_check_flags, 0, 0, violation_list_file, NULL, NULL);
  if (err == EXIT_FAILURE)
    {
      err = ER_FAILED;
    }

end1:
  csql_wire_disconnect ();

  if (fp != NULL)
    {
      fclose (fp);
    }

end2:
  er_final (ER_ALL_FINAL);

  return err;

print_rkcheck_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_RKCHECK, RKCHECK_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

  return err;
}

#if !defined (WINDOWS)
/*
 * The hand-run copylogdb and applylogdb. The log receiver and the log applier are HA thread groups of the node's
 * server, which cub_master starts and stops: the tool asks cub_master for the group and stays until the group's
 * entry is gone. SIGTERM and SIGINT ask cub_master to stop the group.
 */
static volatile sig_atomic_t ha_tool_stop = 0;

static void
ha_tool_stop_handler (int sig_no)
{
  ha_tool_stop = 1;
}

/* ha_tool_commdb () - run cub_commdb with one option and its argument; its exit status */
static int
ha_tool_commdb (const char *option, const char *args)
{
  char path[PATH_MAX];
  pid_t pid;
  int status, fd;

  (void) envvar_bindir_file (path, PATH_MAX, UTIL_COMMDB_NAME);
  pid = fork ();
  if (pid == 0)
    {
      fd = open ("/dev/null", O_WRONLY);
      if (fd >= 0)
	{
	  (void) dup2 (fd, STDOUT_FILENO);
	}
      execl (path, UTIL_COMMDB_NAME, option, args, (char *) NULL);
      _exit (EXIT_FAILURE);
    }
  if (pid < 0)
    {
      return EXIT_FAILURE;
    }
  while (waitpid (pid, &status, 0) != pid)
    {
      if (errno != EINTR)
	{
	  return EXIT_FAILURE;
	}
    }
  return WIFEXITED (status) ? WEXITSTATUS (status) : EXIT_FAILURE;
}

/*
 * ha_tool_run () - ask cub_master for the HA thread group of the arguments and stay while its entry is there
 *   return: what the process returned: EXIT_FAILURE after a stop (it ended "by signal") or an error,
 *           EXIT_SUCCESS when a copy asked for once is done
 *   args(in): the group's arguments, as 'cubrid heartbeat start' writes them
 *   once(in): the group ends by itself when its work is done
 */
static int
ha_tool_run (const char *args, bool once)
{
  (void) os_set_signal_handler (SIGTERM, ha_tool_stop_handler);
  (void) os_set_signal_handler (SIGINT, ha_tool_stop_handler);

  if (ha_tool_commdb (COMMDB_HA_START_UTIL_PROCESS, args) != EXIT_SUCCESS)
    {
      PRINT_AND_LOG_ERR_MSG ("cub_master did not start it: it has no server of the database to start it in. (%s)\n",
			     args);
      return EXIT_FAILURE;
    }

  /* shortcut: one cub_commdb a second, a connection of the tool's own to cub_master when that costs */
  while (ha_tool_commdb (COMMDB_IS_REG, args) == EXIT_SUCCESS)
    {
      if (ha_tool_stop == 1)
	{
	  ha_tool_stop = 2;
	  (void) ha_tool_commdb (COMMDB_HA_DEREG_BY_ARGS, args);
	}
      (void) sleep (1);
    }
  return (once && ha_tool_stop == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int
copylogdb_thin (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  const char *database_name, *log_path, *path;
  char *mode_name, *keyword;
  char log_path_buf[PATH_MAX], start_page[64] = "", args[HB_MAX_SZ_PROC_ARGS];
  int mode = -1;
  INT64 start_pageid;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_copylog_usage;
    }
  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_copylog_usage;
    }
  log_path = utility_get_option_string_value (arg_map, COPYLOG_LOG_PATH_S, 0);
  mode_name = utility_get_option_string_value (arg_map, COPYLOG_MODE_S, 0);
  if (check_database_name (database_name))
    {
      return EXIT_FAILURE;
    }
  if (log_path == NULL)
    {
      goto print_copylog_usage;
    }
  /* check mode_name option argument */
  keyword = mode_name;
  if (mode_name != NULL && ((copylogdb_keyword (&mode, &keyword) != NO_ERROR && sscanf (mode_name, "%d", &mode) != 1)
			    || !(mode >= LOGWR_MODE_ASYNC && mode <= LOGWR_MODE_SYNC)))
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COPYLOGDB, COPYLOGDB_MSG_BAD_MODE),
			     mode_name);
      return EXIT_FAILURE;
    }
  start_pageid = utility_get_option_bigint_value (arg_map, COPYLOG_START_PAGEID_S);
  if (start_pageid >= NULL_PAGEID)
    {
      snprintf (start_page, sizeof (start_page), "-S %lld ", (long long) start_pageid);
    }

  /* the server opens the path, which the tool's directory may not be */
  path = realpath (log_path, log_path_buf);
  if (snprintf (args, sizeof (args), "%s %s -L %s -m %s %s%s ", UTIL_ADMIN_NAME, arg->command_name,
		path != NULL ? path : log_path, mode_name != NULL ? mode_name : "sync", start_page, database_name)
      >= (int) sizeof (args))
    {
      goto print_copylog_usage;
    }
  return ha_tool_run (args, start_pageid >= NULL_PAGEID);

print_copylog_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COPYLOGDB, COPYLOGDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
  return EXIT_FAILURE;
}

static int
applylogdb_thin (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  const char *database_name, *log_path;
  char log_path_buf[PATH_MAX], args[HB_MAX_SZ_PROC_ARGS];
  char *replica_time_bound_str;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_applylog_usage;
    }
  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_applylog_usage;
    }
  log_path = utility_get_option_string_value (arg_map, APPLYLOG_LOG_PATH_S, 0);
  if (check_database_name (database_name))
    {
      return EXIT_FAILURE;
    }
  if (log_path != NULL)
    {
      log_path = realpath (log_path, log_path_buf);
    }
  if (log_path == NULL)
    {
      goto print_applylog_usage;
    }

  /* initialize system parameters */
  if (sysprm_load_and_init (database_name, NULL, SYSPRM_LOAD_ALL) != NO_ERROR)
    {
      util_log_write_errid (MSGCAT_UTIL_GENERIC_SERVICE_PROPERTY_FAIL);
      return EXIT_FAILURE;
    }
  if (util_get_ha_mode_for_sa_utils () == HA_MODE_OFF)
    {
      fprintf (stderr, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYLOGDB, APPLYLOGDB_MSG_NOT_HA_MODE));
      return EXIT_FAILURE;
    }
  replica_time_bound_str = prm_get_string_value (PRM_ID_HA_REPLICA_TIME_BOUND);
  if (util_get_ha_mode_for_sa_utils () == HA_MODE_REPLICA && replica_time_bound_str != NULL
      && util_str_to_time_since_epoch (replica_time_bound_str) == 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GENERIC,
					     MSGCAT_UTIL_GENERIC_INVALID_PARAMETER),
			     prm_get_name (PRM_ID_HA_REPLICA_TIME_BOUND), "(the correct format: YYYY-MM-DD hh:mm:ss)");
      return EXIT_FAILURE;
    }

  if (snprintf (args, sizeof (args), "%s %s -L %s --%s=%d %s ", UTIL_ADMIN_NAME, arg->command_name, log_path,
		APPLYLOG_MAX_MEM_SIZE_L, utility_get_option_int_value (arg_map, APPLYLOG_MAX_MEM_SIZE_S), database_name)
      >= (int) sizeof (args))
    {
      goto print_applylog_usage;
    }
  return ha_tool_run (args, false);

print_applylog_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYLOGDB, APPLYLOGDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
  return EXIT_FAILURE;
}

/* the server refused the login: a wrong or missing password, or an account that may not log in */
#define APPLYINFO_THIN_LOGIN_REFUSED(error) \
  ((error) == ER_AU_REJECT_LOGIN || (error) == ER_AU_INVALID_PASSWORD || (error) == ER_AU_LOGIN_DISABLED)

/*
 * applyinfo_request () - one part of applyinfo's output from the server the tool is connected to
 *   return: the status the server ended the request with
 *   lsa1(out), lsa2(out): the LSAs of the reply's last line
 */
static int
applyinfo_request (int request, int flags, INT64 pageid, const char *database_name, const char *log_path,
		   LOG_LSA * lsa1, LOG_LSA * lsa2)
{
  char *text = NULL, *line;
  size_t size = 0;
  FILE *fp;
  long long page1, page2;
  int offset1, offset2;
  int status;

  fp = open_memstream (&text, &size);
  if (fp == NULL)
    {
      return EXIT_FAILURE;
    }
  csql_Output_fp = fp;
  status = util_thin_request (request, flags, (int) (pageid >> 32), (int) pageid, database_name, log_path, NULL);
  csql_Output_fp = stdout;
  fclose (fp);

  line = (text != NULL) ? strstr (text, APPLYINFO_LSA_LINE) : NULL;
  if (line == NULL)
    {
      status = EXIT_FAILURE;
    }
  else
    {
      if (sscanf (line + strlen (APPLYINFO_LSA_LINE), "%lld %d %lld %d", &page1, &offset1, &page2, &offset2) == 4)
	{
	  lsa1->pageid = page1;
	  lsa1->offset = offset1;
	  lsa2->pageid = page2;
	  lsa2->offset = offset2;
	}
      *line = '\0';
    }
  if (text != NULL)
    {
      fputs (text, stdout);
      free (text);
    }
  return status;
}

static void
applyinfo_print_delay (LOG_LSA working_lsa, LOG_LSA target_lsa, float process_rate)
{
  INT64 delayed_page_count = target_lsa.pageid - working_lsa.pageid;

  printf ("%-30s : %lld\n", "Delayed log page count", (long long int) delayed_page_count);
  if (process_rate == 0.0f)
    {
      printf ("%-30s : - second(s)\n", "Estimated Delay");
    }
  else
    {
      printf ("%-30s : %ld second(s)\n", "Estimated Delay", (long) (INT64) (delayed_page_count / process_rate));
    }
}

/*
 * applyinfo_thin () - applyinfo as a thin command tool: the node's server prints the applied and the copied log
 *                     info, the server of the -r host prints its log header, the tool computes the delays
 */
static int
applyinfo_thin (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name, *master_node_name, *log_path, *path, *dba_password;
  char local_database_name[CUB_MAXHOSTNAMELEN + 16];
  char master_database_name[CUB_MAXHOSTNAMELEN * 2];
  char log_path_buf[PATH_MAX];
  bool check_applied_info, check_applied_info_temp, check_copied_info, check_copied_info_temp;
  bool check_master_info, check_master_info_temp, check_replica_info;
  bool verbose;
  bool print_parallel_info;
  int error, flags, interval;
  INT64 pageid;
  float process_rate = 0.0f;
  char *replica_time_bound_str;
  LOG_LSA master_eof_lsa, applied_final_lsa, copied_append_lsa, copied_eof_lsa, unused_lsa;
  LOG_LSA initial_copied_append_lsa, initial_applied_final_lsa;
  time_t start_time, cur_time;

  start_time = time (NULL);

  LSA_SET_NULL (&master_eof_lsa);
  LSA_SET_NULL (&applied_final_lsa);
  LSA_SET_NULL (&copied_append_lsa);
  LSA_SET_NULL (&copied_eof_lsa);
  LSA_SET_NULL (&unused_lsa);
  LSA_SET_NULL (&initial_copied_append_lsa);
  LSA_SET_NULL (&initial_applied_final_lsa);

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_applyinfo_usage;
    }
  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_applyinfo_usage;
    }

  /* initialize system parameters */
  if (sysprm_load_and_init (database_name, NULL, SYSPRM_LOAD_ALL) != NO_ERROR)
    {
      util_log_write_errid (MSGCAT_UTIL_GENERIC_SERVICE_PROPERTY_FAIL);
      return EXIT_FAILURE;
    }

  master_node_name = utility_get_option_string_value (arg_map, APPLYINFO_REMOTE_NAME_S, 0);
  check_master_info = (master_node_name != NULL);
  check_applied_info = utility_get_option_bool_value (arg_map, APPLYINFO_APPLIED_INFO_S);
  log_path = utility_get_option_string_value (arg_map, APPLYINFO_COPIED_LOG_PATH_S, 0);
  check_copied_info = (log_path != NULL);
  if ((!check_copied_info && !check_master_info) || (!check_copied_info && check_applied_info))
    {
      goto print_applyinfo_usage;
    }
  if (log_path != NULL)
    {
      /* the server opens the path, which the tool's directory may not be */
      path = realpath (log_path, log_path_buf);
      log_path = (path != NULL) ? path : log_path;
    }

  check_replica_info = (util_get_ha_mode_for_sa_utils () == HA_MODE_REPLICA);
  pageid = utility_get_option_bigint_value (arg_map, APPLYINFO_PAGE_S);
  verbose = utility_get_option_bool_value (arg_map, APPLYINFO_VERBOSE_S);
  dba_password = utility_get_option_string_value (arg_map, APPLYINFO_DBA_PASSWORD_S, 0);
  /* --parallel adds the Parallel Apply Info section to the applied information, so it needs -a */
  print_parallel_info = utility_get_option_bool_value (arg_map, APPLYINFO_PARALLEL_S);
  if (print_parallel_info && !check_applied_info)
    {
      goto print_applyinfo_usage;
    }
  interval = utility_get_option_int_value (arg_map, APPLYINFO_INTERVAL_S);
  if (interval < 0)
    {
      goto print_applyinfo_usage;
    }
  flags = ((verbose ? APPLYINFO_FLAG_VERBOSE : 0) | (check_replica_info ? APPLYINFO_FLAG_REPLICA : 0)
	   | (print_parallel_info ? APPLYINFO_FLAG_PARALLEL : 0));

  replica_time_bound_str = prm_get_string_value (PRM_ID_HA_REPLICA_TIME_BOUND);
  if (check_replica_info && replica_time_bound_str != NULL
      && util_str_to_time_since_epoch (replica_time_bound_str) == 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GENERIC,
					     MSGCAT_UTIL_GENERIC_INVALID_PARAMETER),
			     prm_get_name (PRM_ID_HA_REPLICA_TIME_BOUND), "(the correct format: YYYY-MM-DD hh:mm:ss)");
      return EXIT_FAILURE;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file), "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  is_Sigint_caught = false;
  os_set_signal_handler (SIGINT, intr_handler);

  snprintf (local_database_name, sizeof (local_database_name), "%s@localhost", database_name);
  do
    {
      check_applied_info_temp = check_applied_info;
      check_copied_info_temp = check_copied_info;
      check_master_info_temp = check_master_info;

      /* the node's server prints the applied info and the copied log info */
      if (check_applied_info_temp)
	{
	  printf ("\n *** Applied Info. *** \n");
	}
      if (check_applied_info_temp || check_copied_info_temp)
	{
	  error = check_database_name (local_database_name) ? ER_FAILED
	    : util_thin_connect (arg->command_name, local_database_name, dba_password, true, stdout);
	  if (error != NO_ERROR)
	    {
	      if (error != ER_FAILED)
		{
		  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
		}
	      if (APPLYINFO_THIN_LOGIN_REFUSED (error))
		{
		  /* unlike a server that is down, a refused login fails the run, so that a script sees it */
		  return EXIT_FAILURE;
		}
	      check_applied_info_temp = check_copied_info_temp = false;
	    }
	  if (check_applied_info_temp
	      && applyinfo_request (APPLYINFO_REQ_APPLIED, flags, pageid, database_name, log_path, &applied_final_lsa,
				    &unused_lsa) != EXIT_SUCCESS)
	    {
	      check_applied_info_temp = false;
	    }
	  if (check_copied_info_temp
	      && applyinfo_request (APPLYINFO_REQ_COPIED, flags, pageid, database_name, log_path, &copied_eof_lsa,
				    &copied_append_lsa) != EXIT_SUCCESS)
	    {
	      check_copied_info_temp = false;
	    }
	  if (error == NO_ERROR)
	    {
	      csql_wire_disconnect ();
	    }
	}

      /* the server of the -r host prints its log header */
      if (check_master_info_temp)
	{
	  printf ("\n ***  Active Info. *** \n");
	  snprintf (master_database_name, sizeof (master_database_name), "%s@%s", database_name, master_node_name);
	  error = check_database_name (master_database_name) ? ER_FAILED
	    : util_thin_connect (arg->command_name, master_database_name, dba_password, true, stdout);
	  if (error != NO_ERROR)
	    {
	      if (error != ER_FAILED)
		{
		  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
		}
	      if (APPLYINFO_THIN_LOGIN_REFUSED (error))
		{
		  return EXIT_FAILURE;
		}
	      check_master_info_temp = false;
	    }
	  else
	    {
	      if (applyinfo_request (APPLYINFO_REQ_ACTIVE, flags, pageid, database_name, NULL, &master_eof_lsa,
				     &unused_lsa) != EXIT_SUCCESS)
		{
		  check_master_info_temp = false;
		}
	      csql_wire_disconnect ();
	    }
	}

      /* print delay info */
      cur_time = time (NULL);
      if (check_copied_info_temp && check_master_info_temp)
	{
	  if (!LSA_ISNULL (&initial_copied_append_lsa))
	    {
	      process_rate =
		(float) (copied_append_lsa.pageid - initial_copied_append_lsa.pageid) / (cur_time - start_time);
	    }
	  else
	    {
	      initial_copied_append_lsa = copied_append_lsa;
	      process_rate = 0.0f;
	    }

	  printf ("\n *** Delay in Copying Active Log *** \n");
	  applyinfo_print_delay (copied_append_lsa, master_eof_lsa, process_rate);
	}

      if (check_applied_info_temp)
	{
	  if (!LSA_ISNULL (&initial_applied_final_lsa))
	    {
	      process_rate =
		(float) (applied_final_lsa.pageid - initial_applied_final_lsa.pageid) / (cur_time - start_time);
	    }
	  else
	    {
	      initial_applied_final_lsa = applied_final_lsa;
	      process_rate = 0.0f;
	    }

	  printf ("\n *** Delay in Applying Copied Log *** \n");
	  applyinfo_print_delay (applied_final_lsa, copied_eof_lsa, process_rate);
	}

      sleep (interval);
    }
  while (interval > 0 && !is_Sigint_caught);

  return EXIT_SUCCESS;

print_applyinfo_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYINFO, APPLYINFO_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

  return EXIT_FAILURE;
}
#endif /* !WINDOWS */

/*
 * copylogdb() - copylogdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
copylogdb (UTIL_FUNCTION_ARG * arg)
{
#if defined (WINDOWS)
  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COPYLOGDB, COPYLOGDB_MSG_HA_NOT_SUPPORT),
			 basename (arg->argv0));
  return EXIT_FAILURE;
#else /* WINDOWS */
  if (arg->thin)
    {
      return copylogdb_thin (arg);
    }
  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_COPYLOGDB,
					 COPYLOGDB_MSG_NOT_IN_STANDALONE), basename (arg->argv0));
  return EXIT_FAILURE;
#endif /* !WINDOWS */
}

/*
 * applylogdb() - applylogdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
applylogdb (UTIL_FUNCTION_ARG * arg)
{
#if defined (WINDOWS)
  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYLOGDB,
					 APPLYLOGDB_MSG_HA_NOT_SUPPORT), basename (arg->argv0));

  return EXIT_FAILURE;
#else /* WINDOWS */
  if (arg->thin)
    {
      return applylogdb_thin (arg);
    }
  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYLOGDB,
					 APPLYLOGDB_MSG_NOT_IN_STANDALONE), basename (arg->argv0));

  return EXIT_FAILURE;
#endif /* !WINDOWS */
}

/*
 * sig_interrupt() -
 *   return: none
 *   sig_no(in)
 */
static void
backupdb_sig_interrupt_handler (int sig_no)
{
  db_set_interrupt (1);
}

/* the server refused the login: a wrong or missing password, or an account that may not log in */
#define APPLYINFO_LOGIN_REFUSED(error) \
  ((error) == ER_AU_REJECT_LOGIN || (error) == ER_AU_INVALID_PASSWORD || (error) == ER_AU_LOGIN_DISABLED)

/*
 * applyinfo() - ApplyInfo main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
applyinfo (UTIL_FUNCTION_ARG * arg)
{
#if defined (WINDOWS)
  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYINFO, APPLYINFO_MSG_HA_NOT_SUPPORT),
			 basename (arg->argv0));

  return EXIT_FAILURE;
#else /* WINDOWS */
  if (arg->thin)
    {
      return applyinfo_thin (arg);
    }
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYINFO, APPLYINFO_MSG_NOT_IN_STANDALONE),
	   basename (arg->argv0));
  return EXIT_FAILURE;
#endif /* !WINDOWS */
}

/*
 * intr_handler() - Interrupt handler for utility
 *   return: none
 *   sig_no(in)
 */
#if defined(WINDOWS)
static BOOL WINAPI
#else
static void
#endif
intr_handler (int sig_no)
{
  is_Sigint_caught = true;

#if defined(WINDOWS)
  if (sig_no == CTRL_C_EVENT)
    {
      return TRUE;
    }

  return FALSE;
#endif /* WINDOWS */
}

/*
 * crash_handler() - print call stack for occurring crash
 *    return: none
 *    sig_no(in)
 */
static void
crash_handler (int sig_no)
{
  if (os_set_signal_handler (sig_no, SIG_DFL) == SIG_ERR)
    {
      return;
    }

  er_print_crash_callstack (sig_no);
}

/*
 * vacuumdb() - vacuumdb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
vacuumdb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name, *output_file = NULL;
  bool dump_flag;
  FILE *outfp = NULL;
  const char *dba_password = NULL;
#if defined(SA_MODE)
  int client_type;
#endif

  if (utility_get_option_string_table_size (arg_map) < 1)
    {
      goto print_check_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_check_usage;
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  dump_flag = utility_get_option_bool_value (arg_map, VACUUM_DUMP_S);
  dba_password = utility_get_option_string_value (arg_map, VACUUM_DBA_PASSWORD_S, 0);

  if (dump_flag)
    {
      output_file = utility_get_option_string_value (arg_map, VACUUM_OUTPUT_FILE_S, 0);
      if (output_file == NULL)
	{
	  outfp = stdout;
	}
      else
	{
	  outfp = fopen (output_file, "w");
	  if (outfp == NULL)
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_VACUUMDB, VACUUMDB_MSG_BAD_OUTPUT),
				     output_file);
	      goto error_exit;
	    }
	}
    }

  if (arg->thin)
    {
      if (!dump_flag)
	{
	  fprintf (stderr,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_VACUUMDB,
				   VACUUMDB_MSG_CLIENT_SERVER_NOT_AVAILABLE), basename (arg->argv0));
	  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
	  return EXIT_SUCCESS;
	}

      /* error message log file */
      snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
      er_init (er_msg_file, ER_NEVER_EXIT);

      if (util_thin_connect (arg->command_name, database_name, dba_password, true, outfp) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
	  goto error_exit;
	}
      (void) util_thin_request (0, 0, 0, 0, NULL, NULL, NULL);
      csql_wire_disconnect ();
      if (outfp != stdout)
	{
	  fclose (outfp);
	}
      return EXIT_SUCCESS;
    }

#if defined(SA_MODE)
  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (dump_flag)
    {
      client_type = DB_CLIENT_TYPE_SKIP_VACUUM_ADMIN_CSQL;
    }
  else
    {
      sysprm_set_force (PRM_ID_DISABLE_VACUUM, "no");
      client_type = DB_CLIENT_TYPE_ADMIN_UTILITY;
    }
  if (util_restart_as_dba (arg->command_name, database_name, dba_password, client_type) == NO_ERROR)
    {
      (void) db_set_isolation (TRAN_READ_COMMITTED);

      if (dump_flag)
	{
	  vacuum_dump (outfp);

	  if (outfp != stdout)
	    {
	      fclose (outfp);
	    }
	}
      else
	{
	  if (cvacuum () != NO_ERROR)
	    {
	      const char *tmpname;

	      if ((tmpname = er_get_msglog_filename ()) == NULL)
		{
		  tmpname = "/dev/null";
		}
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_VACUUMDB, VACUUMDB_MSG_FAILED), tmpname);

	      util_log_write_errstr ("%s\n", db_error_string (3));
	      db_shutdown ();
	      goto error_exit;
	    }
	}
      db_shutdown ();
    }
  else
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  return EXIT_SUCCESS;
#else
  if (dump_flag)
    {
      /* error message log file */
      snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
      er_init (er_msg_file, ER_NEVER_EXIT);

      if (util_restart_as_dba (arg->command_name, database_name, dba_password, DB_CLIENT_TYPE_ADMIN_UTILITY) !=
	  NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  goto error_exit;
	}

      (void) db_set_isolation (TRAN_READ_COMMITTED);

      vacuum_dump (outfp);
      db_shutdown ();

      if (outfp != stdout)
	{
	  fclose (outfp);
	}
    }
  else
    {
      fprintf (stderr,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_VACUUMDB,
			       VACUUMDB_MSG_CLIENT_SERVER_NOT_AVAILABLE), basename (arg->argv0));
      util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
    }

  return EXIT_SUCCESS;
#endif
print_check_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_VACUUMDB, VACUUMDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:

  return EXIT_FAILURE;
}

/*
 * tde() - tde main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
tde (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  char mk_path[PATH_MAX] = { 0, };
  const char *database_name;
  const char *dba_password;
  char *passbuf;
  int error = NO_ERROR;
  int vdes = NULL_VOLDES;
  bool gen_op;
  bool show_op;
  bool print_val;
  int change_op_idx;
  int delete_op_idx;
  int op_cnt = 0;

  if (utility_get_option_string_table_size (arg_map) != 1)
    {
      goto print_tde_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_tde_usage;
    }

  gen_op = utility_get_option_bool_value (arg_map, TDE_GENERATE_KEY_S);
  show_op = utility_get_option_bool_value (arg_map, TDE_SHOW_KEYS_S);
  change_op_idx = utility_get_option_int_value (arg_map, TDE_CHANGE_KEY_S);
  delete_op_idx = utility_get_option_int_value (arg_map, TDE_DELETE_KEY_S);

  print_val = utility_get_option_bool_value (arg_map, TDE_PRINT_KEY_VALUE_S);
  dba_password = utility_get_option_string_value (arg_map, TDE_DBA_PASSWORD_S, 0);

  if (gen_op)
    {
      op_cnt++;
    }
  if (show_op)
    {
      op_cnt++;
    }
  if (change_op_idx != -1)
    {
      op_cnt++;
    }
  if (delete_op_idx != -1)
    {
      op_cnt++;
    }

  if (op_cnt != 1)
    {
      /* Only one and at least one operation has to be given */
      /* -c -1 -d -1 -n is now allowed, but it's trivial */
      goto print_tde_usage;
    }

  /* Checking input range, -1 means not the operation case */
  if (change_op_idx < -1)
    {
      goto print_tde_usage;
    }
  if (delete_op_idx < -1)
    {
      goto print_tde_usage;
    }

  /* extra validation */
  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (arg->thin)
    {
      int op, key_index = 0, status;

      /* first try with the password given (possibly none) */
      error = util_thin_connect (arg->command_name, database_name, dba_password, false, stdout);
      if (error != NO_ERROR && csql_wire_prompt_password () && (dba_password == NULL || strlen (dba_password) == 0))
	{
	  /* get password interactively and try again */
	  passbuf = getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_DBA_PASSWORD));
	  error = util_thin_connect (arg->command_name, database_name, passbuf, false, stdout);
	}
      if (error != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
	  goto error_exit;
	}

      if (gen_op)
	{
	  op = TDE_REQ_GENERATE;
	}
      else if (show_op)
	{
	  op = TDE_REQ_SHOW;
	}
      else if (change_op_idx != -1)
	{
	  op = TDE_REQ_CHANGE;
	  key_index = change_op_idx;
	}
      else
	{
	  op = TDE_REQ_DELETE;
	  key_index = delete_op_idx;
	}
      status = util_thin_request (op, key_index, print_val, 0, database_name, NULL, NULL);
      csql_wire_disconnect ();
      return status;
    }

  db_set_client_type (DB_CLIENT_TYPE_ADMIN_UTILITY);
  if (db_login ("DBA", dba_password) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  /* first try to restart with the password given (possibly none) */
  error = db_restart (arg->command_name, TRUE, database_name);
  if (error)
    {
      if ((error == ER_AU_REJECT_LOGIN && use_console_password) && (dba_password == NULL || strlen (dba_password) == 0))
	{
	  /*
	   * prompt for a valid password and try again, need a reusable
	   * password prompter so we can use getpass() on platforms that
	   * support it.
	   */

	  /* get password interactively if interactive mode */
	  passbuf = getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_DBA_PASSWORD));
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
	  else
	    {
	      error = db_restart (arg->command_name, TRUE, database_name);
	    }
	}

      if (error)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  goto error_exit;
	}
    }

  if (tde_get_mk_file_path (mk_path) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }

  printf ("Key File: %s\n", mk_path);

  /* 
   * The file lock here is necessary to provide exclusiveness with backupdb in the current design.
   */
  vdes = fileio_mount (NULL, database_name, mk_path, LOG_DBTDE_KEYS_VOLID, 1, false);
  if (vdes == NULL_VOLDES)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      db_shutdown ();
      goto error_exit;
    }
  /* 
   * There is no need to call fileio_dismount() for 'vdes' later in this function
   * because it is dismounted in db_shutdown() 
   * */

  printf ("\n");
  if (gen_op)
    {
      unsigned char master_key[TDE_MASTER_KEY_LENGTH];
      int mk_index = -1;
      time_t created_time;
      char ctime_buf[CTIME_MAX];

      if (tde_create_mk (master_key, &created_time) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
      if (tde_add_mk (vdes, master_key, created_time, &mk_index) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
      ctime_r (&created_time, ctime_buf);
      printf ("SUCCESS: ");
      printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_MK_GENERATED), mk_index, ctime_buf);
      if (print_val)
	{
	  printf ("Key: ");
	  tde_print_mk (stdout, master_key);
	  printf ("\n");
	}
    }
  else if (show_op)
    {
      int mk_index;
      time_t created_time, set_time;
      char ctime_buf1[CTIME_MAX];
      char ctime_buf2[CTIME_MAX];

      printf ("The current key set on %s:\n", database_name);
      if (tde_get_mk_info (&mk_index, &created_time, &set_time) == NO_ERROR)
	{
	  ctime_r (&created_time, ctime_buf1);
	  ctime_r (&set_time, ctime_buf2);

	  printf ("Key Index: %d\n", mk_index);
	  printf ("Created on %s", ctime_buf1);
	  printf ("Set     on %s", ctime_buf2);
	}
      else
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_NO_SET_MK_INFO));
	}
      printf ("\n");
      if (tde_dump_mks (stdout, vdes, print_val) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
    }
  else if (change_op_idx != -1)
    {
      int prev_mk_idx;
      time_t created_time, set_time;

      if (tde_get_mk_info (&prev_mk_idx, &created_time, &set_time) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}

      printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_MK_CHANGING), prev_mk_idx,
	      change_op_idx);
      /* no need to check if the previous key exists or not. It is going to be checked on changing on server */
      if (tde_change_mk_on_server (change_op_idx) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}

      if (db_commit_transaction () != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}

      printf ("SUCCESS: ");
      printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_MK_CHANGED), prev_mk_idx,
	      change_op_idx);
    }
  else if (delete_op_idx != -1)
    {
      int mk_index;
      time_t created_time, set_time;

      if (tde_get_mk_info (&mk_index, &created_time, &set_time) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
      if (mk_index == delete_op_idx)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s",
				 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE,
						 TDE_MSG_MK_SET_ON_DATABASE_DELETE));
	  db_shutdown ();
	  goto error_exit;
	}
      if (tde_delete_mk (vdes, delete_op_idx) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  db_shutdown ();
	  goto error_exit;
	}
      printf ("SUCCESS: ");
      printf (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_MK_DELETED), delete_op_idx);
    }

  db_shutdown ();

  return EXIT_SUCCESS;

print_tde_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_USAGE), basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
error_exit:
  return EXIT_FAILURE;
}

static void
clean_stdin ()
{
  int c;

  /* consumes all the values in the input buffer */
  do
    {
      c = getchar ();
    }
  while (c != '\n' && c != EOF);
}

static time_t
parse_date_string_to_time (char *date_string)
{
  assert (date_string != NULL);

  time_t result = 0;
  struct tm time_data = { };

  if (sscanf
      (date_string, "%d-%d-%d:%d:%d:%d", &time_data.tm_mday, &time_data.tm_mon, &time_data.tm_year, &time_data.tm_hour,
       &time_data.tm_min, &time_data.tm_sec) != 6)
    {
      return 0;
    }

  if (time_data.tm_mday < 1 || time_data.tm_mday > 31
      || time_data.tm_mon < 1 || time_data.tm_mon > 12
      || time_data.tm_year < 1900
      || time_data.tm_hour < 0 || time_data.tm_hour > 23
      || time_data.tm_min < 0 || time_data.tm_min > 59 || time_data.tm_sec < 0 || time_data.tm_sec > 59)
    {
      return 0;
    }

  time_data.tm_mon -= 1;
  time_data.tm_year -= 1900;
  time_data.tm_isdst = -1;

  result = mktime (&time_data);

  return result < 0 ? 0 : result;
}

int
flashback (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];

  const char *database_name = NULL;
  int num_tables = 0;
  dynamic_array *darray = NULL;
  int i = 0;
  char table_name_buf[SM_MAX_IDENTIFIER_LENGTH];
  char *table_name = NULL;

  char *invalid_class = NULL;
  int invalid_class_idx = 0;

  time_t invalid_time = 0;

  OID *oid_list = NULL;

  const char *output_file = NULL;
  FILE *outfp = NULL;
  char *user = NULL;
  const char *dba_password = NULL;

  char *start_date = NULL;
  char *end_date = NULL;
  time_t start_time = 0;
  time_t end_time = 0;

  bool is_detail = false;
  bool is_oldest = false;

  char *passbuf = NULL;
  int error = NO_ERROR;

  int trid = 0;

  int num_item = 5;
  char *loginfo_list = NULL;

  FLASHBACK_SUMMARY_INFO_MAP summary_info;
  FLASHBACK_SUMMARY_INFO *summary_entry = NULL;

  bool need_shutdown = false;

  LOG_LSA start_lsa = LSA_INITIALIZER;
  LOG_LSA end_lsa = LSA_INITIALIZER;

  int timeout = 0;

  /* exit code returned via the error_exit cleanup path; EXIT_SUCCESS only for a clean non-interactive quit */
  int exit_status = EXIT_FAILURE;

  time_t current_time = time (NULL);

  num_tables = utility_get_option_string_table_size (arg_map) - 1;
  if (num_tables < 1)
    {
      goto print_flashback_usage;
    }

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_flashback_usage;
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  output_file = utility_get_option_string_value (arg_map, FLASHBACK_OUTPUT_S, 0);
  user = utility_get_option_string_value (arg_map, FLASHBACK_USER_S, 0);
  dba_password = utility_get_option_string_value (arg_map, FLASHBACK_DBA_PASSWORD_S, 0);
  start_date = utility_get_option_string_value (arg_map, FLASHBACK_START_DATE_S, 0);
  end_date = utility_get_option_string_value (arg_map, FLASHBACK_END_DATE_S, 0);
  is_detail = utility_get_option_bool_value (arg_map, FLASHBACK_DETAIL_S);
  is_oldest = utility_get_option_bool_value (arg_map, FLASHBACK_OLDEST_S);

  /* create table list */
  /* class existence and classoid will be found at server side. if is checked at utility side, it needs addtional access to the server through locator */
  darray = da_create (num_tables, SM_MAX_IDENTIFIER_LENGTH);
  if (darray == NULL)
    {
      util_log_write_errid (MSGCAT_UTIL_GENERIC_NO_MEM);
      goto error_exit;
    }

  /* start date check */
  if (start_date != NULL && strlen (start_date) > 0)
    {
      start_time = parse_date_string_to_time (start_date);
      if (start_time == 0)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_INVALID_DATE_FORMAT));
	  goto error_exit;
	}
    }

  /* end date check */
  if (end_date != NULL && strlen (end_date) > 0)
    {
      end_time = parse_date_string_to_time (end_date);
      if (end_time == 0)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_INVALID_DATE_FORMAT));
	  goto error_exit;
	}
    }

  /* start time and end time setting.
   * 1. 10 minutes before end time, if only end time is specified
   * 2. 10 minutes after start time, if only start time is specified
   * 3. if no time is specified, then get current execution time for end time */

  if (start_time == 0 && end_time != 0)
    {
      start_time = end_time - 600;
    }
  else if (start_time != 0 && end_time == 0)
    {
      end_time = start_time + 600;
    }
  else if (start_time == 0 && end_time == 0)
    {
      end_time = time (NULL);
      start_time = end_time - 600;
    }

  /* 1. start time < end time
   * 2. start time is required to be set after db_creation time (server side check)
   * 3. start time, and end time are required to be set within the log volume range (server side check) */
  if (start_time >= end_time)
    {
      char sdate_buf[20];
      char edate_buf[20];

      if (start_date == NULL)
	{
	  strftime (sdate_buf, 20, "%d-%m-%Y:%H:%M:%S", localtime (&start_time));
	  start_date = sdate_buf;
	}

      if (end_date == NULL)
	{
	  strftime (edate_buf, 20, "%d-%m-%Y:%H:%M:%S", localtime (&end_time));
	  end_date = edate_buf;
	}

      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_INVALID_DATE_RANGE),
			     start_date, end_date);
      goto error_exit;
    }

  /* output file check */
  if (output_file == NULL)
    {
      outfp = stdout;
    }
  else
    {
      outfp = fopen (output_file, "w");
      if (outfp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_BAD_OUTPUT),
				 output_file);

	  goto error_exit;
	}
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (arg->thin)
    {
      const int int_args[CAS_CSQL_UTILITY_INT_ARGS] = {
	FLASHBACK_REQ_SUMMARY, (int) ((INT64) start_time >> 32), (int) ((INT64) start_time & 0xffffffff),
	(int) ((INT64) end_time >> 32), (int) ((INT64) end_time & 0xffffffff), is_detail, is_oldest,
	flashback_thin_pager_rows ()
      };
      char *names = NULL;
      int system_class, status;

      /* first try with the password given (possibly none) */
      error = util_thin_connect (arg->command_name, database_name, dba_password, false, outfp);
      if (error != NO_ERROR && csql_wire_prompt_password () && (dba_password == NULL || strlen (dba_password) == 0))
	{
	  /* get password interactively and try again */
	  passbuf =
	    getpass (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_DBA_PASSWORD));
	  error = util_thin_connect (arg->command_name, database_name, passbuf, false, outfp);
	}
      if (error != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
	  goto error_exit;
	}
      need_shutdown = true;

      for (i = 0; i < num_tables; i++)
	{
	  table_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, i + 1);
	  strncpy_bufsize (table_name_buf, table_name);
	  if (da_add (darray, table_name_buf) != NO_ERROR)
	    {
	      util_log_write_errid (MSGCAT_UTIL_GENERIC_NO_MEM);
	      goto error_exit;
	    }
	}
      names = util_thin_join_names (darray);
      if (names == NULL)
	{
	  util_log_write_errid (MSGCAT_UTIL_GENERIC_NO_MEM);
	  goto error_exit;
	}

      /* the server says whether the supplemental log is on, and which of the tables is the first system class */
      status = util_thin_request (FLASHBACK_REQ_CHECK, 0, 0, 0, names, NULL, NULL);
      if (status < FLASHBACK_STATUS_BASE)
	{
	  free (names);
	  goto error_exit;
	}
      system_class = status - FLASHBACK_STATUS_BASE - 1;
      for (i = 0; i < num_tables; i++)
	{
	  table_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, i + 1);
	  if (i == system_class)
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK,
				      FLASHBACK_MSG_SYSTEM_CLASS_NOT_SUPPORTED), table_name);
	      free (names);
	      goto error_exit;
	    }
	  if (utility_check_class_name (table_name) != NO_ERROR)
	    {
	      free (names);
	      goto error_exit;
	    }
	}

      /* the summary: the server keeps it for the requests that follow, and says how long the prompt waits */
      status = util_thin_request8 (int_args, names, user, NULL);
      free (names);
      if (status < FLASHBACK_STATUS_BASE)
	{
	  goto error_exit;
	}
      timeout = status - FLASHBACK_STATUS_BASE;

      for (;;)
	{
	  POLL_FD input_fd = { STDIN_FILENO, POLLIN | POLLPRI, 0 };

	  printf ("Enter transaction id (press -1 to quit): ");
	  fflush (stdout);

	  if (poll (&input_fd, 1, timeout * 1000))
	    {
	      int scan_ret = scanf ("%d", &trid);
	      if (scan_ret == EOF)
		{
		  /* nothing to select on a stdin that ended: quit normally */
		  exit_status = EXIT_SUCCESS;
		  goto error_exit;
		}
	      if (scan_ret != 1)
		{
		  /* When non integer value is input, the input buffer must be flushed. */
		  clean_stdin ();

		  continue;
		}
	    }
	  else
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_TIMEOUT), timeout);

	      goto error_exit;
	    }

	  if (trid == -1)
	    {
	      goto error_exit;
	    }

	  /* an id that is not in the summary gets the server's message, and the prompt again */
	  status = util_thin_request (FLASHBACK_REQ_SELECT, trid, 0, 0, NULL, NULL, NULL);
	  if (status != EXIT_SUCCESS && status != FLASHBACK_STATUS_NO_TRANSACTION)
	    {
	      goto error_exit;
	    }

	  printf ("\n");
	  if (status == EXIT_SUCCESS)
	    {
	      break;
	    }
	}

      exit_status = util_thin_request (FLASHBACK_REQ_LOGINFO, 0, 0, 0, NULL, NULL, NULL);
      goto error_exit;
    }

  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_NOT_IN_STANDALONE),
	   basename (arg->argv0));
  goto error_exit;

print_flashback_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
error_exit:

  if (need_shutdown)
    {
      if (arg->thin)
	{
	  csql_wire_disconnect ();
	}
      else
	{
	  db_shutdown ();
	}
    }

  if (darray != NULL)
    {
      da_destroy (darray);
    }

  if (oid_list != NULL)
    {
      free_and_init (oid_list);
    }

  if (loginfo_list != NULL)
    {
      free_and_init (loginfo_list);
    }

  /* EXIT_FAILURE for every error path; EXIT_SUCCESS only when set for a clean non-interactive quit */
  return exit_status;
}

int
memmon (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *database_name;
  const char *outfile_name;
  bool disable_force = false;
  FILE *outfile_fp = NULL;
  int status;
  const char *dba_password = NULL;

  outfile_name = utility_get_option_string_value (arg_map, MEMMON_OUTPUT_S, 0);
  disable_force = utility_get_option_bool_value (arg_map, MEMMON_DISABLE_FORCE_S);
  dba_password = utility_get_option_string_value (arg_map, MEMMON_DBA_PASSWORD_S, 0);

  database_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (database_name == NULL)
    {
      goto print_memmon_usage;
    }

  if (check_database_name (database_name))
    {
      goto error_exit;
    }

  if (outfile_name && disable_force)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message
			     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MEMMON,
			      MEMMON_MSG_CANNOT_USE_DISABLE_FORCE_WITH_OTHER_OPTION));
      goto error_exit;
    }

  if (outfile_name)
    {
      outfile_fp = fopen (outfile_name, "w+");
      if (outfile_fp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MEMMON, MEMMON_MSG_CANNOT_OPEN_OUTPUT_FILE),
				 outfile_name);
	  goto error_exit;
	}
    }
  else
    {
      outfile_fp = stdout;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", database_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (util_thin_connect (arg->command_name, database_name, dba_password, true, outfile_fp) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s: %s. \n\n", arg->command_name, util_thin_error ());
      goto error_exit;
    }

  status = util_thin_request (disable_force, 0, 0, 0, NULL, NULL, NULL);
  csql_wire_disconnect ();
  if (status != EXIT_SUCCESS)
    {
      goto error_exit;
    }

  fclose (outfile_fp);

  return EXIT_SUCCESS;

print_memmon_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MEMMON, MEMMON_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (outfile_fp)
    {
      fclose (outfile_fp);
    }

  return EXIT_FAILURE;
}

/*
 * cleanfiledb() - cleanfiledb main routine
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
int
cleanfiledb (UTIL_FUNCTION_ARG * arg)
{
  UTIL_ARG_MAP *arg_map = arg->arg_map;
  char er_msg_file[PATH_MAX];
  const char *db_name;
#if !defined(NDEBUG)
  const char *target_vfid_str = NULL;
#endif
  const char *output_file = NULL;
  FILE *outfp = NULL;
  bool is_dump_file_list;
  bool is_clean_invalid_file;
  const char *dba_password = NULL;

  db_name = utility_get_option_string_value (arg_map, OPTION_STRING_TABLE, 0);
  if (db_name == NULL)
    {
      goto print_cleanfiledb_usage;
    }

  output_file = utility_get_option_string_value (arg_map, CLEANFILEDB_OUTPUT_FILE_S, 0);
  if (output_file == NULL)
    {
      outfp = stdout;
    }
  else
    {
      outfp = fopen (output_file, "w");
      if (outfp == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CLEANFILEDB, CLEANFILEDB_MSG_BAD_OUTPUT),
				 output_file);
	  goto error_exit;
	}
    }

  is_dump_file_list = utility_get_option_bool_value (arg_map, CLEANFILEDB_DUMP_FILE_LIST_S);
  is_clean_invalid_file = utility_get_option_bool_value (arg_map, CLEANFILEDB_CLEAN_INVALID_FILE_S);
  dba_password = utility_get_option_string_value (arg_map, CLEANFILEDB_DBA_PASSWORD_S, 0);
#if !defined(NDEBUG)
  /*
   * INFO: Hidden option for debugging.
   * Usage: -t, --clean-target-file=VFID
   * Format: "fileid|volid" (e.g., "123|1")
   */
  target_vfid_str = utility_get_option_string_value (arg_map, CLEANFILEDB_DELETE_TARGET_FILE_S, 0);
#endif

  if (check_database_name (db_name))
    {
      goto error_exit;
    }

  /* error message log file */
  snprintf (er_msg_file, sizeof (er_msg_file) - 1, "%s_%s.err", db_name, arg->command_name);
  er_init (er_msg_file, ER_NEVER_EXIT);

  if (arg->thin)
    {
      const char *target = NULL;
      int status;

#if !defined(NDEBUG)
      target = target_vfid_str;
#endif
      if (util_thin_connect (arg->command_name, db_name, dba_password, true, outfp) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", util_thin_error ());
	  goto error_exit;
	}
      status = util_thin_request (is_dump_file_list, is_clean_invalid_file, target != NULL, 0, db_name, target, NULL);
      csql_wire_disconnect ();
      if (status != EXIT_SUCCESS)
	{
	  goto error_exit;
	}
      if (output_file != NULL && outfp != NULL && outfp != stdout)
	{
	  fclose (outfp);
	}
      return EXIT_SUCCESS;
    }

  if (util_restart_as_dba (arg->command_name, db_name, dba_password, DB_CLIENT_TYPE_ADMIN_UTILITY) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto error_exit;
    }

  // Execute with default settings (no command-line options provided)
  if (!is_dump_file_list && !is_clean_invalid_file
#if !defined(NDEBUG)
      && target_vfid_str == NULL
#endif
    )
    {
      (void) file_dump_file_list (outfp, true);

      fflush (outfp);
    }
  else
    {
      if (is_dump_file_list)
	{
	  (void) file_dump_file_list (outfp, false);

	  fflush (outfp);
	}

      if (is_clean_invalid_file)
	{
	  int heap = 0, heap_ovf = 0, btree = 0, btree_ovf = 0;
	  int total;

	  if (file_clean_invalid_file (&heap, &heap_ovf, &btree, &btree_ovf) != NO_ERROR)
	    {
	      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	      db_shutdown ();
	      goto error_exit;
	    }

	  total = heap + heap_ovf + btree + btree_ovf;

	  fprintf (outfp,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CLEANFILEDB, CLEANFILEDB_MSG_CLEAN_SUMMARY),
		   db_name, heap, heap_ovf, btree, btree_ovf, total);

	  fflush (outfp);
	}
#if !defined(NDEBUG)
      else if (target_vfid_str != NULL)
	{
	  (void) file_delete_target_file (target_vfid_str);
	}
#endif
    }

  db_shutdown ();

  if (output_file != NULL && outfp != NULL && outfp != stdout)
    {
      fclose (outfp);
    }

  return EXIT_SUCCESS;

print_cleanfiledb_usage:
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CLEANFILEDB, CLEANFILEDB_MSG_USAGE),
	   basename (arg->argv0));
  util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);

error_exit:
  if (output_file != NULL && outfp != NULL && outfp != stdout)
    {
      fclose (outfp);
    }

  return EXIT_FAILURE;
}
#endif /* !SERVER_MODE */

#if defined (SERVER_MODE)
/*
 * The utilities a thin command tool asks the server to run (util_server_request ()). Each runs on the thread of
 * the tool's session, as the in-process client of that session, and writes to the streams of the request: what
 * the tool prints into its output file or stdout, onto its stdout, onto its stderr, and into its utility log.
 */
static thread_local FILE *util_Sv_out = NULL;
static thread_local FILE *util_Sv_stdout = NULL;
static thread_local FILE *util_Sv_err = NULL;
static thread_local FILE *util_Sv_log = NULL;

#undef PRINT_AND_LOG_ERR_MSG
#define PRINT_AND_LOG_ERR_MSG(...) \
  do {\
    _Pragma("GCC diagnostic push") \
    _Pragma("GCC diagnostic ignored \"-Wformat-security\"") \
    fprintf (util_Sv_err, __VA_ARGS__);\
    fprintf (util_Sv_log, __VA_ARGS__);\
    _Pragma("GCC diagnostic pop") \
  } while (0)

#endif /* SERVER_MODE */

/* what the standalone utilities and the server's utilities share comes after the server's PRINT_AND_LOG_ERR_MSG */

/*
 * util_get_class_oids_and_index_btid() -
 *   return: OID array/NULL
 *   index_name(in)
 *   index_btid(out)
 */
static OID *
util_get_class_oids_and_index_btid (dynamic_array * darray, const char *index_name, BTID * index_btid)
{
  MOP cls_mop;
  OID *oids;
  OID *cls_oid;
  SM_CLASS *cls_sm;
  SM_CLASS_CONSTRAINT *constraint;
  char table[SM_MAX_IDENTIFIER_LENGTH];
  char name[SM_MAX_IDENTIFIER_LENGTH];
  int i;
  int num_tables = da_size (darray);
  MOBJ *obj;

  oids = (OID *) malloc (sizeof (OID) * num_tables);
  if (oids == NULL)
    {
#if defined (SERVER_MODE)
      fprintf (util_Sv_err, "malloc: %s\n", strerror (errno));
      util_server_log_write ("%s", utility_get_generic_message (MSGCAT_UTIL_GENERIC_NO_MEM));
#else
      perror ("malloc");
      util_log_write_errid (MSGCAT_UTIL_GENERIC_NO_MEM);
#endif
      return NULL;
    }

  for (i = 0; i < num_tables; i++)
    {
      const char *class_name_p = NULL;
      const char *class_name_only = NULL;
      char owner_name[DB_MAX_USER_LENGTH] = { '\0' };

      if (da_get (darray, i, table) != NO_ERROR)
	{
	  free (oids);
	  return NULL;
	}

      OID_SET_NULL (&oids[i]);
      if (table[0] == '\0')
	{
	  continue;
	}

      sm_qualifier_name (table, owner_name, DB_MAX_USER_LENGTH);
      class_name_only = sm_remove_qualifier_name (table);
      if (strcasecmp (owner_name, "dba") == 0 && sm_check_system_class_by_name (class_name_only))
	{
	  class_name_p = class_name_only;
	}
      else
	{
	  class_name_p = table;
	}

      sm_user_specified_name (class_name_p, name, SM_MAX_IDENTIFIER_LENGTH);
      cls_mop = locator_find_class (name);

      obj = (MOBJ *) & cls_sm;
      ws_find (cls_mop, obj);
      if (cls_sm == NULL || cls_sm->class_type != SM_CLASS_CT)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHECKDB,
						 CHECKDB_MSG_NO_SUCH_CLASS), table);
	  continue;
	}

      cls_oid = ws_oid (cls_mop);
      if (cls_oid)
	{
	  oids[i] = *cls_oid;
	}
      else
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHECKDB,
						 CHECKDB_MSG_NO_SUCH_CLASS), table);
	  continue;
	}

      if (index_name != NULL)
	{
	  constraint = classobj_find_class_index (cls_sm, index_name);
	  if (constraint == NULL)
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHECKDB,
						     CHECKDB_MSG_NO_SUCH_INDEX), index_name, name);
	      free_and_init (oids);
	      return NULL;
	    }

	  db_constraint_index (constraint, index_btid);

	  assert (i == 0);
	}
    }

  return oids;
}

/*
 * killtran_parse_xid_part() - read a gtrid or bqual in the notation of tranlist --global
 *   return: true if it is valid
 *   text(in): decimal (4 bytes, as an int of this machine) or "0x" followed by an even number of hex digits
 *   bytes(out), length(out): the bytes of the part
 */
static bool
killtran_parse_xid_part (const char *text, char *bytes, int max_length, long *length)
{
  int value, i, n;

  if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
    {
      text += 2;
      n = (int) strlen (text);
      if (n % 2 != 0 || n / 2 > max_length)
	{
	  return false;
	}
      for (i = 0; i < n / 2; i++)
	{
	  char hex[3] = { text[2 * i], text[2 * i + 1], '\0' };

	  if (!isxdigit ((unsigned char) hex[0]) || !isxdigit ((unsigned char) hex[1]))
	    {
	      return false;
	    }
	  bytes[i] = (char) strtol (hex, NULL, 16);
	}
      *length = n / 2;
      return true;
    }

  if (text[0] == '\0' || parse_int (&value, text, 10) != 0)
    {
      return false;
    }
  memcpy (bytes, &value, sizeof (int));
  *length = sizeof (int);
  return true;
}

/*
 * killtran_parse_xid() - read the --xid argument of killtran
 *   return: true if it is valid
 *   arg(in): "<format id>:<gtrid>:<bqual>" of a branch, as tranlist --global shows it, or "<gtrid>:<bqual>" of an
 *            undelivered decision of a coordinator
 *   xid(out): the XID, for three parts
 *   is_coord(out): true for two parts
 *   gtrid(out), bqual(out): for two parts
 */
static bool
killtran_parse_xid (const char *arg, XID * xid, bool * is_coord, int *gtrid, int *bqual)
{
  char buf[2 * (2 + 2 * MAXGTRIDSIZE) + 32];
  char *parts[3];
  char *p;
  int num_parts = 0, format_id;
  long gtrid_length, bqual_length;

  memset (xid, 0, sizeof (XID));
  *is_coord = false;

  if (strlen (arg) >= sizeof (buf))
    {
      return false;
    }
  strcpy (buf, arg);

  parts[num_parts++] = buf;
  for (p = buf; *p != '\0'; p++)
    {
      if (*p == ':')
	{
	  if (num_parts == 3)
	    {
	      return false;
	    }
	  *p = '\0';
	  parts[num_parts++] = p + 1;
	}
    }

  if (num_parts == 2)
    {
      *is_coord = true;
      return parts[0][0] != '\0' && parts[1][0] != '\0' && parse_int (gtrid, parts[0], 10) == 0
	&& parse_int (bqual, parts[1], 10) == 0;
    }

  if (num_parts != 3 || parts[0][0] == '\0' || parse_int (&format_id, parts[0], 10) != 0)
    {
      return false;
    }
  if (!killtran_parse_xid_part (parts[1], xid->data, MAXGTRIDSIZE, &gtrid_length)
      || !killtran_parse_xid_part (parts[2], xid->data + gtrid_length, MAXBQUALSIZE, &bqual_length))
    {
      return false;
    }
  xid->formatID = format_id;
  xid->gtrid_length = gtrid_length;
  xid->bqual_length = bqual_length;

  return true;
}

#if defined (SERVER_MODE)
/* the steps of kill_transactions () */
typedef enum
{
  KILLTRAN_STEP_KILL,		/* kill what matches */
  KILLTRAN_STEP_SHOW,		/* show what matches and ask for the verification */
  KILLTRAN_STEP_KILL_SHOWN	/* kill what was shown */
} KILLTRAN_STEP;

/* what killtran showed for the verification, kept for the request that follows the tool's answer */
static thread_local struct
{
  TRANS_INFO *info;
  int tran_index_list[MAX_KILLTRAN_INDEX_LIST_NUM];
  int list_size;
  int kill_by;
  char *value;
  int op_2pc;			/* LOG_2PC_RESOLVE_OP of KILLTRAN_REQ_2PC, 0 for the other requests */
  int tran_index_2pc;
  bool has_xid_2pc;
  XID xid_2pc;
  bool is_coord_2pc;
  int gtrid_2pc;
  int bqual_2pc;
  int shown_gtrid_2pc;		/* the global transaction id of the branch -i showed, or -1 (LOG_2PC_NULL_GTRID) */
} util_Sv_killtran;

static thread_local int tranlist_Sort_column = 0;
static thread_local bool tranlist_Sort_desc = false;

static int print_tran_entry (const ONE_TRAN_INFO * tran_info, TRANDUMP_LEVEL dump_level, bool full_sqltext);
static int tranlist_cmp_f (const void *p1, const void *p2);

/*
 * isvalid_transaction() - test if transaction is valid
 *   return: non-zero if valid transaction
 *   tran(in)
 */
static int
isvalid_transaction (const ONE_TRAN_INFO * tran)
{
  int valid;

  valid = (tran != NULL && tran->tran_index != -1 && tran->tran_index != tm_Tran_index);

  return valid;
}

/*
 * doesmatch_transaction() - test if matching transaction
 *   return: non-zero if the information matches this transaction
 *   tran(in)
 *   tran_index_list(in)
 *   index_list_size(in)
 *   user_name(in)
 *   hostname(in)
 *   progname(in)
 */
static bool
doesmatch_transaction (const ONE_TRAN_INFO * tran, int *tran_index_list, int index_list_size, const char *username,
		       const char *hostname, const char *progname, const char *sql_id)
{
  int i;

  if (!isvalid_transaction (tran))
    {
      return false;
    }

  if ((username != NULL && strcmp (tran->login_name, username) == 0)
      || (hostname != NULL && strcmp (tran->host_name, hostname) == 0)
      || (progname != NULL && strcmp (tran->program_name, progname) == 0)
      || (sql_id != NULL && tran->query_exec_info.sql_id != NULL && strcmp (tran->query_exec_info.sql_id, sql_id) == 0))
    {
      return true;
    }

  for (i = 0; i < index_list_size; i++)
    {
      if (tran->tran_index == tran_index_list[i])
	{
	  return true;
	}
    }

  return false;
}

/*
 * dump_trantb() - Displays information about all the currently
 *                 active transactions
 *   return: none
 *   info(in) :
 *   dump_level(in) :
 */
static void
dump_trantb (TRANS_INFO * info, TRANDUMP_LEVEL dump_level, bool full_sqltext)
{
  int i;
  int num_valid = 0;
  MSGCAT_TRANLIST_MSG header = TRANLIST_MSG_SUMMARY_HEADER;
  MSGCAT_TRANLIST_MSG underscore = TRANLIST_MSG_SUMMARY_UNDERSCORE;

  if (dump_level == TRANDUMP_FULL_INFO)
    {
      header = TRANLIST_MSG_FULL_INFO_HEADER;
      underscore = TRANLIST_MSG_FULL_INFO_UNDERSCORE;
    }
  else if (dump_level == TRANDUMP_QUERY_INFO)
    {
      header = TRANLIST_MSG_QUERY_INFO_HEADER;
      underscore = TRANLIST_MSG_QUERY_INFO_UNDERSCORE;
    }

  if (info != NULL && info->num_trans > 0)
    {
      /*
       * remember that we have to print the messages one at a time, mts_
       * reuses the message buffer on each call.
       */
      for (i = 0; i < info->num_trans; i++)
	{
	  /*
	   * Display transactions in transaction table that seems to be valid
	   */
	  if (isvalid_transaction (&info->tran[i]))
	    {
	      if (num_valid == 0)
		{
		  /* Dump table header */
		  fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, header));
		  fprintf (util_Sv_out, "%s",
			   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, underscore));
		}

	      num_valid++;
	      print_tran_entry (&info->tran[i], dump_level, full_sqltext);
	    }
	}
    }

  if (num_valid > 0)
    {
      fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, underscore));
    }
  else
    {
      fprintf (util_Sv_out,
	       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_NONE_TABLE_ENTRIES));
    }

  if (info != NULL && (dump_level == TRANDUMP_QUERY_INFO || dump_level == TRANDUMP_FULL_INFO))
    {
      int j;

      fprintf (util_Sv_out, "\n");
      /* print query string info */
      for (i = 0; i < info->num_trans; i++)
	{
	  if (isvalid_transaction (&info->tran[i]) && !XASL_ID_IS_NULL (&info->tran[i].query_exec_info.xasl_id))
	    {
	      fprintf (util_Sv_out,
		       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_SQL_ID),
		       info->tran[i].query_exec_info.sql_id);
	      fprintf (util_Sv_out,
		       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_TRAN_INDEX),
		       info->tran[i].tran_index);

	      for (j = i + 1; j < info->num_trans; j++)
		{
		  if (isvalid_transaction (&info->tran[j])
		      && XASL_ID_EQ (&info->tran[i].query_exec_info.xasl_id, &info->tran[j].query_exec_info.xasl_id))
		    {
		      /* same query */
		      fprintf (util_Sv_out, ", %d", info->tran[j].tran_index);
		      /* reset xasl to skip in next search */
		      XASL_ID_SET_NULL (&info->tran[j].query_exec_info.xasl_id);
		    }
		}
	      fprintf (util_Sv_out, "\n");

	      /* print query statement */
	      fprintf (util_Sv_out, "%s\n\n", info->tran[i].query_exec_info.query_stmt);
	    }
	}
    }
}

/*
 * kill_transactions() - kill transaction(s)
 *   return: number of killed transactions
 *   info(in/out)
 *   tran_index(in)
 *   username(in)
 *   hostname(in)
 *   progname(in)
 *   step(in)
 *
 * Note: Kill one or several transactions identified only one of the
 *       above parameters.
 *
 *       if tran_index_list != NULL && != ""
 *         kill transactions in the tran_index comma list.
 *       else if username != NULL && != ""
 *         kill all transactions associated with given user.
 *       else if hostname != NULL && != ""
 *         kill all transactions associated with given host.
 *       else if progname != NULL && != ""
 *         kill all transactions associated with given program.
 *       else
 *         error.
 *
 *    KILLTRAN_STEP_SHOW shows the transactions for the tool's verification
 *    prompt and returns 1 when there is one; KILLTRAN_STEP_KILL_SHOWN then
 *    kills them on the same transaction information.
 */
static int
kill_transactions (TRANS_INFO * info, int *tran_index_list, int list_size, const char *username, const char *hostname,
		   const char *progname, const char *sql_id, KILLTRAN_STEP step)
{
  int i, ok;
  int nkills = 0, nfailures = 0;
  MSGCAT_TRANLIST_MSG header = TRANLIST_MSG_SUMMARY_HEADER;
  MSGCAT_TRANLIST_MSG underscore = TRANLIST_MSG_SUMMARY_UNDERSCORE;
  TRANDUMP_LEVEL dump_level = TRANDUMP_SUMMARY;

  if (sql_id != NULL)
    {
      /* print --query-exec-info table format */
      header = TRANLIST_MSG_QUERY_INFO_HEADER;
      underscore = TRANLIST_MSG_QUERY_INFO_UNDERSCORE;
      dump_level = TRANDUMP_QUERY_INFO;
    }

  /* see if we have anything do do */
  for (i = 0; i < info->num_trans; i++)
    {
      if (doesmatch_transaction (&info->tran[i], tran_index_list, list_size, username, hostname, progname, sql_id))
	{
	  break;
	}
    }

  if (i >= info->num_trans)
    {
      /*
       * There is not matches
       */
      if (step != KILLTRAN_STEP_KILL_SHOWN)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
						 KILLTRAN_MSG_NO_MATCHES));
	}
    }
  else
    {
      if (step != KILLTRAN_STEP_SHOW)
	{
	  ok = 1;
	}
      else
	{
	  ok = 0;
	  /*
	   * display the transactin identifiers that we are about to kill
	   */
	  fprintf (util_Sv_out, "%s",
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN, KILLTRAN_MSG_READY_TO_KILL));

	  fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, header));
	  fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, underscore));

	  for (i = 0; i < info->num_trans; i++)
	    {
	      if (doesmatch_transaction (&info->tran[i], tran_index_list, list_size, username, hostname, progname,
					 sql_id))
		{
		  print_tran_entry (&info->tran[i], dump_level, false);
		}
	    }
	  fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, underscore));

	  fprintf (util_Sv_out, "%s",
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN, KILLTRAN_MSG_VERIFY));

	  /* the tool reads the answer; one transaction to verify counts as the result of this step */
	  return 1;
	}

      if (ok)
	{
	  for (i = 0; i < info->num_trans; i++)
	    {
	      if (doesmatch_transaction (&info->tran[i], tran_index_list, list_size, username, hostname, progname,
					 sql_id))
		{
		  fprintf (util_Sv_out,
			   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN, KILLTRAN_MSG_KILLING),
			   info->tran[i].tran_index);
		  if (thread_kill_tran_index (info->tran[i].tran_index, info->tran[i].db_user, info->tran[i].host_name,
					      info->tran[i].process_id) == NO_ERROR)
		    {
		      info->tran[i].tran_index = -1;	/* Gone */
		      nkills++;
		    }
		  else
		    {
		      /*
		       * Fail to kill the transaction
		       */
		      if (nfailures == 0)
			{
			  fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
								      KILLTRAN_MSG_KILL_FAILED));
			  fprintf (util_Sv_out, "%s",
				   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, header));
			  fprintf (util_Sv_out, "%s",
				   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, underscore));
			}

		      print_tran_entry (&info->tran[i], dump_level, false);

		      if (er_errid () != NO_ERROR)
			{
			  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
			}
		      else	/* probably it is the case of timeout */
			{
			  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
								 KILLTRAN_MSG_KILL_TIMEOUT));
			}
		      nfailures++;
		    }
		}
	    }

	  if (nfailures > 0)
	    {
	      fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, underscore));
	    }
	}
    }

  return nkills;
}

/*
 * print_tran_entry()
 *   return: NO_ERROR
 *   tran_info(in) :
 *   include_query_info(in) :
 */
static int
print_tran_entry (const ONE_TRAN_INFO * tran_info, TRANDUMP_LEVEL dump_level, bool full_sqltext)
{
  char *buf = NULL;
  char *query_buf;
  char tmp_query_buf[32];

  if (tran_info == NULL)
    {
      assert_release (0);
      return ER_FAILED;
    }

  assert_release (dump_level <= TRANDUMP_FULL_INFO);

  if (dump_level == TRANDUMP_FULL_INFO || dump_level == TRANDUMP_QUERY_INFO)
    {
      buf = tran_info->query_exec_info.wait_for_tran_index_string;

      if (tran_info->query_exec_info.query_stmt != NULL)
	{
	  /* print 31 string */
	  if (full_sqltext == true)
	    {
	      query_buf = tran_info->query_exec_info.query_stmt;
	    }
	  else
	    {
	      strncpy (tmp_query_buf, tran_info->query_exec_info.query_stmt, 32);
	      tmp_query_buf[31] = '\0';
	      query_buf = tmp_query_buf;
	    }
	}
    }

  if (dump_level == TRANDUMP_FULL_INFO)
    {
      fprintf (util_Sv_out,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_FULL_INFO_ENTRY),
	       tran_info->tran_index, tran_get_tranlist_state_name (tran_info->state), tran_info->db_user,
	       tran_info->host_name, tran_info->process_id, tran_info->program_name,
	       tran_info->query_exec_info.query_time, tran_info->query_exec_info.tran_time, (buf == NULL ? "-1" : buf),
	       ((tran_info->query_exec_info.sql_id) ? tran_info->query_exec_info.sql_id : "*** empty ***"),
	       ((tran_info->query_exec_info.query_stmt) ? query_buf : " "));
    }
  else if (dump_level == TRANDUMP_QUERY_INFO)
    {
      fprintf (util_Sv_out,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_QUERY_INFO_ENTRY),
	       tran_info->tran_index, tran_get_tranlist_state_name (tran_info->state), tran_info->process_id,
	       tran_info->program_name, tran_info->query_exec_info.query_time, tran_info->query_exec_info.tran_time,
	       (buf == NULL ? "-1" : buf),
	       ((tran_info->query_exec_info.sql_id) ? tran_info->query_exec_info.sql_id : "*** empty ***"),
	       ((tran_info->query_exec_info.query_stmt) ? query_buf : " "));
    }
  else
    {
      fprintf (util_Sv_out, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_SUMMARY_ENTRY),
	       tran_info->tran_index, tran_get_tranlist_state_name (tran_info->state), tran_info->db_user,
	       tran_info->host_name, tran_info->process_id, tran_info->program_name);
    }

  return NO_ERROR;
}

/*
 * tranlist_cmp_f() - qsort compare function used in tranlist().
 *   return:
 */
static int
tranlist_cmp_f (const void *p1, const void *p2)
{
  int ret;
  SORT_COLUMN_TYPE column_type;
  const ONE_TRAN_INFO *info1, *info2;
  const char *str_key1 = NULL, *str_key2 = NULL;
  double number_key1 = 0, number_key2 = 0;

  info1 = (ONE_TRAN_INFO *) p1;
  info2 = (ONE_TRAN_INFO *) p2;

  switch (tranlist_Sort_column)
    {
    case 0:
    case 1:
      number_key1 = info1->tran_index;
      number_key2 = info2->tran_index;
      column_type = SORT_COLUMN_TYPE_INT;
      break;
    case 2:
      str_key1 = info1->db_user;
      str_key2 = info2->db_user;
      column_type = SORT_COLUMN_TYPE_STR;
      break;
    case 3:
      str_key1 = info1->host_name;
      str_key2 = info2->host_name;
      column_type = SORT_COLUMN_TYPE_STR;
      break;
    case 4:
      number_key1 = info1->process_id;
      number_key2 = info2->process_id;
      column_type = SORT_COLUMN_TYPE_INT;
      break;
    case 5:
      str_key1 = info1->program_name;
      str_key2 = info2->program_name;
      column_type = SORT_COLUMN_TYPE_STR;
      break;
    case 6:
      number_key1 = info1->query_exec_info.query_time;
      number_key2 = info2->query_exec_info.query_time;
      column_type = SORT_COLUMN_TYPE_FLOAT;
      break;
    case 7:
      number_key1 = info1->query_exec_info.tran_time;
      number_key2 = info2->query_exec_info.tran_time;
      column_type = SORT_COLUMN_TYPE_FLOAT;
      break;
    case 8:
      str_key1 = info1->query_exec_info.wait_for_tran_index_string;
      str_key2 = info2->query_exec_info.wait_for_tran_index_string;
      column_type = SORT_COLUMN_TYPE_STR;
      break;
    case 9:
      str_key1 = info1->query_exec_info.sql_id;
      str_key2 = info2->query_exec_info.sql_id;
      column_type = SORT_COLUMN_TYPE_STR;
      break;
    case 10:
      str_key1 = info1->query_exec_info.query_stmt;
      str_key2 = info2->query_exec_info.query_stmt;
      column_type = SORT_COLUMN_TYPE_STR;
      break;
    default:
      assert (0);
      return 0;
    }

  switch (column_type)
    {
    case SORT_COLUMN_TYPE_INT:
    case SORT_COLUMN_TYPE_FLOAT:
      {
	if (number_key1 == number_key2)
	  {
	    ret = 0;
	  }
	else if (number_key1 > number_key2)
	  {
	    ret = 1;
	  }
	else
	  {
	    ret = -1;
	  }
      }
      break;
    case SORT_COLUMN_TYPE_STR:
      {
	if (str_key1 == NULL && str_key2 == NULL)
	  {
	    ret = 0;
	  }
	else if (str_key1 == NULL && str_key2 != NULL)
	  {
	    ret = -1;
	  }
	else if (str_key1 != NULL && str_key2 == NULL)
	  {
	    ret = 1;
	  }
	else
	  {
	    ret = strcmp (str_key1, str_key2);
	  }
      }
      break;
    default:
      assert (0);
      ret = 0;
    }

  if (tranlist_Sort_desc == true)
    {
      ret *= (-1);
    }

  return ret;
}

static void
print_timestamp (FILE * outfp)
{
  time_t tloc;
  struct tm tmloc;
  char str[80];

  tloc = time (NULL);
  utility_localtime (&tloc, &tmloc);
  strftime (str, 80, "%a %B %d %H:%M:%S %Z %Y", &tmloc);
  fprintf (outfp, "\n\t%s\n", str);
}

/*
 * check_rk_constraint - Check replication key constraint of a class.
 *
 * return: 1 if replication key constraint is missing, otherwise 0.
 */
static int
check_rk_constraint (MOP classop, FILE * fp)
{
  if (!classobj_has_class_repl_key_constraint (db_get_constraints (classop)))
    {
      fprintf (fp, "%s\n", sm_get_ch_name (classop));
      return 1;
    }

  return 0;
}

static int
check_fk_constraint (MOP classop, FILE * fp)
{
  return log_ha_repl_fk_ref_all_replicated (classop, fp);
}

/*
 * check_repl_constraint_violations - Check replication constraint violations
 *                                   for replicated user classes.
 *
 * return: NO_ERROR on success, error code otherwise.
 *
 * NOTE:
 *   - System classes are skipped.
 *   - Only replication-enabled classes are checked.
 *   - Vclasses are skipped because they can be created with replication ON,
 *     but do not have replication constraints to validate.
 */
static int
check_repl_constraint_violations (DB_OBJLIST * classes, FILE * fp, REPL_CONSTRAINT_CHECK_FUNC check_func,
				  int *violation_count)
{
  DB_OBJLIST *c;
  int is_vclass;
  int check_result;

  for (c = classes; c != NULL; c = c->next)
    {
      is_vclass = db_is_vclass (c->op);
      if (is_vclass < 0)
	{
	  return is_vclass;
	}

      if (db_is_system_class (c->op) || is_vclass > 0 || !sm_is_replication_class (c->op))
	{
	  continue;
	}

      check_result = check_func (c->op, fp);
      if (check_result < 0)
	{
	  return check_result;
	}

      *violation_count += check_result;
    }
  return NO_ERROR;
}


/*
 * util_sv_killtran_forget () - free what killtran kept for a verification
 */
static void
util_sv_killtran_forget (void)
{
  if (util_Sv_killtran.info != NULL)
    {
      logtb_free_trans_info (util_Sv_killtran.info);
      util_Sv_killtran.info = NULL;
    }
  if (util_Sv_killtran.value != NULL)
    {
      free_and_init (util_Sv_killtran.value);
    }
  /* the thread's next session starts from nothing of this one */
  memset (&util_Sv_killtran, 0, sizeof (util_Sv_killtran));
}

static int
util_sv_killtran_matches (KILLTRAN_STEP step)
{
  const char *value = util_Sv_killtran.value;
  int kill_by = util_Sv_killtran.kill_by;

  return kill_transactions (util_Sv_killtran.info, util_Sv_killtran.tran_index_list, util_Sv_killtran.list_size,
			    kill_by == KILLTRAN_BY_USER ? value : NULL, kill_by == KILLTRAN_BY_HOST ? value : NULL,
			    kill_by == KILLTRAN_BY_PROGRAM ? value : NULL, kill_by == KILLTRAN_BY_SQL_ID ? value : NULL,
			    step);
}

static int
util_sv_spacedb (const char *name, const int *iv, const char *const *sv)
{
  if (iv[0] < SPACEDB_SIZE_UNIT_PAGE || iv[0] > SPACEDB_SIZE_UNIT_HUMAN_READABLE)
    {
      return EXIT_FAILURE;
    }
  if (spacedb_print (util_Sv_out, sv[0], (T_SPACEDB_SIZE_UNIT) iv[0], iv[1] != 0, iv[2] != 0) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (ER_WARNING_SEVERITY));
      return EXIT_FAILURE;
    }
  return EXIT_SUCCESS;
}

static int
util_sv_acldb (const char *name, const int *iv, const char *const *sv)
{
  int ret_code = EXIT_SUCCESS;

  if (iv[0] != 0)
    {
      ret_code = acl_reload ();
      if (ret_code != NO_ERROR)
	{
	  fprintf (util_Sv_err, "%s\n", db_error_string (3));
	}
    }
  else
    {
      acl_dump (util_Sv_out);
    }
  return ret_code;
}

/*
 * global_tran_format_time() - format a msec wall clock time as local "YYYY-MM-DD HH:MM:SS", or "-" for 0
 */
static const char *
global_tran_format_time (INT64 msec, char *buf, size_t size)
{
  time_t sec;
  struct tm tm_val;

  if (msec <= 0)
    {
      snprintf (buf, size, "-");
      return buf;
    }

  sec = (time_t) (msec / 1000);
  if (localtime_r (&sec, &tm_val) == NULL || strftime (buf, size, "%Y-%m-%d %H:%M:%S", &tm_val) == 0)
    {
      snprintf (buf, size, "-");
    }

  return buf;
}

/*
 * global_tran_text() - a text column, "-" when it is empty, so that every row has every column
 */
static const char *
global_tran_text (const char *text)
{
  return (text != NULL && text[0] != '\0') ? text : "-";
}

/*
 * global_tran_branch_state() - what a branch in 2PC waits for
 */
static const char *
global_tran_branch_state (TRAN_STATE state, char heuristic_decision)
{
  /* cubrid killtran is ending it */
  if (heuristic_decision == 'C')
    {
      return "heuristic_committing";
    }
  if (heuristic_decision == 'A')
    {
      return "heuristic_aborting";
    }

  switch (state)
    {
    case TRAN_UNACTIVE_2PC_PREPARE:
      return "prepared";
    case TRAN_UNACTIVE_2PC_COLLECTING_PARTICIPANT_VOTES:
      return "preparing";
    case TRAN_UNACTIVE_2PC_COMMIT_DECISION:
    case TRAN_UNACTIVE_WILL_COMMIT:
    case TRAN_UNACTIVE_COMMITTED_WITH_POSTPONE:
    case TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS:
      return "committing";
    case TRAN_UNACTIVE_2PC_ABORT_DECISION:
    case TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS:
      return "aborting";
    default:
      return "active";
    }
}

/*
 * print_global_tran_branch() - one row of the branch table of tranlist --global
 */
static void
print_global_tran_branch (const GLOBAL_TRAN_INFO * info, const GLOBAL_TRAN_BRANCH * branch)
{
  char time_buf[32], elapsed_buf[32], format_buf[16];
  const char *conn;
  const char *state = global_tran_branch_state (branch->state, branch->heuristic_decision);

  if (!branch->loose_end)
    {
      conn = "attached";
    }
  else if (branch->restored)
    {
      conn = "restored";
    }
  else
    {
      conn = "loose_end";
    }

  if (branch->prepare_time > 0 && info->server_time >= branch->prepare_time)
    {
      snprintf (elapsed_buf, sizeof (elapsed_buf), "%lld",
		(long long) ((info->server_time - branch->prepare_time) / 1000));
    }
  else
    {
      snprintf (elapsed_buf, sizeof (elapsed_buf), "-");
    }

  /* any format id of an XID is shown, negative ones too; the gtrid text is empty only without an XID */
  if (branch->gtrid != NULL && branch->gtrid[0] != '\0')
    {
      snprintf (format_buf, sizeof (format_buf), "%d", branch->format_id);
    }
  else
    {
      snprintf (format_buf, sizeof (format_buf), "-");
    }

  fprintf (util_Sv_out,
	   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_GLOBAL_BRANCH_ENTRY),
	   branch->tran_index, tran_get_tranlist_state_name (branch->state), state, conn, format_buf,
	   global_tran_text (branch->gtrid), global_tran_text (branch->bqual),
	   global_tran_format_time (branch->prepare_time, time_buf, sizeof (time_buf)), elapsed_buf,
	   global_tran_text (branch->db_user), global_tran_text (branch->host_name),
	   global_tran_text (branch->program_name));
}

/*
 * print_global_tran_pending() - one row of the undelivered decision table of tranlist --global
 */
static void
print_global_tran_pending (const GLOBAL_TRAN_PENDING * pending)
{
  char time_buf[32], time_buf2[32];

  fprintf (util_Sv_out,
	   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_GLOBAL_PENDING_ENTRY),
	   pending->gtrid, pending->bqual, (pending->decision == 'C') ? "commit" : "abort",
	   pending->in_flight ? "sending" : "queued",
	   global_tran_format_time (pending->queued_time, time_buf, sizeof (time_buf)), pending->fail_count,
	   global_tran_format_time (pending->last_try_time, time_buf2, sizeof (time_buf2)),
	   global_tran_text (pending->user_name), global_tran_text (pending->conn_url),
	   global_tran_text (pending->last_error_msg));
}

/*
 * print_global_tran_heuristic() - one row of the heuristic decision table of tranlist --global
 */
static void
print_global_tran_heuristic (const GLOBAL_TRAN_HEURISTIC * heuristic)
{
  char time_buf[32], time_buf2[32];

  fprintf (util_Sv_out,
	   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_GLOBAL_HEURISTIC_ENTRY),
	   heuristic->format_id, global_tran_text (heuristic->gtrid), global_tran_text (heuristic->bqual),
	   (heuristic->decision == 'C') ? "heuristic_committed" : "heuristic_aborted",
	   global_tran_format_time (heuristic->decided_time, time_buf, sizeof (time_buf)), heuristic->tran_index,
	   heuristic->conflict_count, global_tran_format_time (heuristic->last_conflict_time, time_buf2,
							       sizeof (time_buf2)));
}

/*
 * print_global_tran_table() - the title and header of a table of tranlist --global, or its underscore line
 */
static void
print_global_tran_table (int title, int header, int underscore)
{
  if (title > 0)
    {
      fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, title));
    }
  if (header > 0)
    {
      fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, header));
    }
  fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, underscore));
}

/*
 * dump_global_tran() - Display the distributed (2PC) transactions of the server (tranlist --global)
 *   return: none
 *   info(in) :
 *
 * Note: four tables, each shown only when it has a row:
 *         - branches in 2PC on this database as a participant (XA branches, DBLink participants)
 *         - participants of the transactions this database coordinates, while they run their 2PC
 *         - the decisions this database, as a DBLink coordinator, has not delivered yet
 *         - the branches that cubrid killtran ended (heuristic decisions), until the decision of their coordinator
 *           arrives or they are forgotten
 *       GTRID and BQUAL of a branch are those of its XID; for DBLink they are the GTRID and BQUAL of the
 *       coordinator's tables, so a branch can be matched with the coordinator transaction it belongs to.
 */
static void
dump_global_tran (const GLOBAL_TRAN_INFO * info)
{
  int i;

  if (info->num_branches == 0 && info->num_coords == 0 && info->num_pending == 0 && info->num_heuristics == 0)
    {
      fprintf (util_Sv_out, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_GLOBAL_NONE));
      return;
    }

  if (info->num_branches > 0)
    {
      print_global_tran_table (TRANLIST_MSG_GLOBAL_BRANCH_TITLE, TRANLIST_MSG_GLOBAL_BRANCH_HEADER,
			       TRANLIST_MSG_GLOBAL_BRANCH_UNDERSCORE);
      for (i = 0; i < info->num_branches; i++)
	{
	  print_global_tran_branch (info, &info->branches[i]);
	}
      print_global_tran_table (0, 0, TRANLIST_MSG_GLOBAL_BRANCH_UNDERSCORE);
    }

  if (info->num_coords > 0)
    {
      print_global_tran_table (TRANLIST_MSG_GLOBAL_COORD_TITLE, TRANLIST_MSG_GLOBAL_COORD_HEADER,
			       TRANLIST_MSG_GLOBAL_COORD_UNDERSCORE);
      for (i = 0; i < info->num_coords; i++)
	{
	  const GLOBAL_TRAN_COORD *coord = &info->coords[i];

	  fprintf (util_Sv_out,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TRANLIST, TRANLIST_MSG_GLOBAL_COORD_ENTRY),
		   coord->tran_index, tran_get_tranlist_state_name (coord->state), coord->gtrid, coord->bqual,
		   global_tran_text (coord->user_name), global_tran_text (coord->conn_url));
	}
      print_global_tran_table (0, 0, TRANLIST_MSG_GLOBAL_COORD_UNDERSCORE);
    }

  if (info->num_pending > 0)
    {
      print_global_tran_table (TRANLIST_MSG_GLOBAL_PENDING_TITLE, TRANLIST_MSG_GLOBAL_PENDING_HEADER,
			       TRANLIST_MSG_GLOBAL_PENDING_UNDERSCORE);
      for (i = 0; i < info->num_pending; i++)
	{
	  print_global_tran_pending (&info->pending[i]);
	}
      print_global_tran_table (0, 0, TRANLIST_MSG_GLOBAL_PENDING_UNDERSCORE);
    }

  if (info->num_heuristics > 0)
    {
      print_global_tran_table (TRANLIST_MSG_GLOBAL_HEURISTIC_TITLE, TRANLIST_MSG_GLOBAL_HEURISTIC_HEADER,
			       TRANLIST_MSG_GLOBAL_HEURISTIC_UNDERSCORE);
      for (i = 0; i < info->num_heuristics; i++)
	{
	  print_global_tran_heuristic (&info->heuristics[i]);
	}
      print_global_tran_table (0, 0, TRANLIST_MSG_GLOBAL_HEURISTIC_UNDERSCORE);
    }
}

static int
util_sv_lockdb (const char *name, const int *iv, const char *const *sv)
{
  (void) db_set_isolation (TRAN_READ_COMMITTED);

  lock_dump (util_Sv_out, iv[0]);
  return EXIT_SUCCESS;
}

static int
util_sv_tranlist (const char *name, const int *iv, const char *const *sv)
{
  bool is_summary = iv[0] != 0;
  TRANS_INFO *info;

  /* the tool's own check, for a request that did not come from it; --global does not use the sort key */
  if (iv[4] == 0 && (iv[1] > 10 || iv[1] < 0 || (is_summary && iv[1] > 5)))
    {
      return EXIT_FAILURE;
    }
  if (iv[4] != 0)
    {
      /* tranlist --global: only the distributed transactions; the other options are for the transaction table */
      GLOBAL_TRAN_INFO *global_info = logtb_get_global_tran_info ();

      if (global_info == NULL)
	{
	  fprintf (util_Sv_log, "%s\n", db_error_string (3));
	  return EXIT_FAILURE;
	}
      dump_global_tran (global_info);
      logtb_free_global_tran_info (global_info);
      return EXIT_SUCCESS;
    }

  tranlist_Sort_column = iv[1];
  tranlist_Sort_desc = iv[2] != 0;

  /*
   * Get the current state of transaction table information. The
   * transaction information may be changed back in the server if there
   * are new transactions starting and finishing.
   */
  info = logtb_get_trans_info (!is_summary);
  if (info == NULL)
    {
      fprintf (util_Sv_log, "%s\n", db_error_string (3));
      return EXIT_FAILURE;
    }

  if (tranlist_Sort_column > 0 || tranlist_Sort_desc == true)
    {
      qsort ((void *) info->tran, info->num_trans, sizeof (ONE_TRAN_INFO), tranlist_cmp_f);
    }

  (void) dump_trantb (info, is_summary ? TRANDUMP_SUMMARY : TRANDUMP_FULL_INFO, iv[3] != 0);

  logtb_free_trans_info (info);
  return EXIT_SUCCESS;
}

/*
 * util_sv_killtran_2pc () - cubrid killtran --commit-prepared, --rollback-prepared or --forget on the target
 *			     util_Sv_killtran keeps
 *   return: EXIT_SUCCESS/EXIT_FAILURE, or KILLTRAN_STATUS_VERIFY after it showed the target
 *   verify(in): show the rows of tranlist --global that the target matches, for the tool's prompt
 */
static int
util_sv_killtran_2pc (bool verify)
{
  const int op = util_Sv_killtran.op_2pc;
  const int tran_index = util_Sv_killtran.tran_index_2pc;
  const XID *xid = util_Sv_killtran.has_xid_2pc ? &util_Sv_killtran.xid_2pc : NULL;
  GLOBAL_TRAN_INFO *info;
  char target[2 * (2 + 2 * MAXGTRIDSIZE) + 64];
  char gtrid_text[2 + 2 * MAXGTRIDSIZE + 1], bqual_text[2 + 2 * MAXBQUALSIZE + 1];
  int ready_msg, done_msg, error, gtrid, i;

  if (xid != NULL)
    {
      log_2pc_xid_part_text (xid->data, (int) xid->gtrid_length, gtrid_text, (int) sizeof (gtrid_text));
      log_2pc_xid_part_text (xid->data + xid->gtrid_length, (int) xid->bqual_length, bqual_text,
			     (int) sizeof (bqual_text));
      snprintf (target, sizeof (target), "XID %ld:%s:%s", xid->formatID, gtrid_text, bqual_text);
    }
  else if (util_Sv_killtran.is_coord_2pc)
    {
      snprintf (target, sizeof (target), "GTRID %d, BQUAL %d", util_Sv_killtran.gtrid_2pc, util_Sv_killtran.bqual_2pc);
    }
  else
    {
      snprintf (target, sizeof (target), "transaction index %d", tran_index);
    }

  switch (op)
    {
    case LOG_2PC_RESOLVE_COMMIT_PREPARED:
      ready_msg = KILLTRAN_MSG_2PC_READY_COMMIT;
      done_msg = KILLTRAN_MSG_2PC_COMMITTED;
      break;
    case LOG_2PC_RESOLVE_ROLLBACK_PREPARED:
      ready_msg = KILLTRAN_MSG_2PC_READY_ROLLBACK;
      done_msg = KILLTRAN_MSG_2PC_ROLLED_BACK;
      break;
    default:
      ready_msg = KILLTRAN_MSG_2PC_READY_FORGET;
      done_msg = KILLTRAN_MSG_2PC_FORGOT;
      break;
    }

  if (verify)
    {
      fprintf (util_Sv_out, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN, ready_msg), target);

      /* what it is about to change, as tranlist --global shows it; the request that follows finds the target again */
      info = logtb_get_global_tran_info ();
      if (info != NULL)
	{
	  if (op != LOG_2PC_RESOLVE_FORGET)
	    {
	      print_global_tran_table (0, TRANLIST_MSG_GLOBAL_BRANCH_HEADER, TRANLIST_MSG_GLOBAL_BRANCH_UNDERSCORE);
	      for (i = 0; i < info->num_branches; i++)
		{
		  const GLOBAL_TRAN_BRANCH *branch = &info->branches[i];

		  if ((xid == NULL && branch->tran_index == tran_index)
		      || (xid != NULL && branch->gtrid != NULL && branch->bqual != NULL
			  && branch->format_id == (int) xid->formatID && strcmp (branch->gtrid, gtrid_text) == 0
			  && strcmp (branch->bqual, bqual_text) == 0))
		    {
		      print_global_tran_branch (info, branch);
		      if (xid == NULL)
			{
			  /* the server ends this branch only: the index may be taken by another branch meanwhile */
			  util_Sv_killtran.shown_gtrid_2pc = branch->local_gtrid;
			}
		    }
		}
	      print_global_tran_table (0, 0, TRANLIST_MSG_GLOBAL_BRANCH_UNDERSCORE);
	    }
	  else if (util_Sv_killtran.is_coord_2pc)
	    {
	      print_global_tran_table (0, TRANLIST_MSG_GLOBAL_PENDING_HEADER, TRANLIST_MSG_GLOBAL_PENDING_UNDERSCORE);
	      for (i = 0; i < info->num_pending; i++)
		{
		  if (info->pending[i].gtrid == util_Sv_killtran.gtrid_2pc
		      && info->pending[i].bqual == util_Sv_killtran.bqual_2pc)
		    {
		      print_global_tran_pending (&info->pending[i]);
		    }
		}
	      print_global_tran_table (0, 0, TRANLIST_MSG_GLOBAL_PENDING_UNDERSCORE);
	    }
	  else
	    {
	      print_global_tran_table (0, TRANLIST_MSG_GLOBAL_HEURISTIC_HEADER,
				       TRANLIST_MSG_GLOBAL_HEURISTIC_UNDERSCORE);
	      for (i = 0; i < info->num_heuristics; i++)
		{
		  const GLOBAL_TRAN_HEURISTIC *heuristic = &info->heuristics[i];

		  if (heuristic->gtrid != NULL && heuristic->bqual != NULL
		      && heuristic->format_id == (int) xid->formatID && strcmp (heuristic->gtrid, gtrid_text) == 0
		      && strcmp (heuristic->bqual, bqual_text) == 0)
		    {
		      print_global_tran_heuristic (heuristic);
		    }
		}
	      print_global_tran_table (0, 0, TRANLIST_MSG_GLOBAL_HEURISTIC_UNDERSCORE);
	    }
	  logtb_free_global_tran_info (info);
	}

      fprintf (util_Sv_out, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN, KILLTRAN_MSG_VERIFY));
      return KILLTRAN_STATUS_VERIFY;
    }

  /* the server commits the delete of the _db_global_tran row of a forgotten decision by itself */
  /* by -i after the prompt, the request carries the global transaction id of the branch the prompt showed */
  gtrid = (op == LOG_2PC_RESOLVE_FORGET) ? util_Sv_killtran.gtrid_2pc : util_Sv_killtran.shown_gtrid_2pc;
  error = tran_2pc_resolve (op, tran_index, xid, gtrid, util_Sv_killtran.bqual_2pc);
  if (error != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
					     KILLTRAN_MSG_2PC_FAILED), target, db_error_string (3));
      return EXIT_FAILURE;
    }

  fprintf (util_Sv_out, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN, done_msg), target);
  return EXIT_SUCCESS;
}

static int
util_sv_killtran (const char *name, const int *iv, const char *const *sv)
{
  int kill_by = iv[1];
  bool verify = iv[2] != 0;
  bool include_query_exec_info = (iv[3] & KILLTRAN_SHOW_QUERY_INFO) != 0;
  int nkills, status;

  if (iv[0] == KILLTRAN_REQ_KILL_VERIFIED)
    {
      if (util_Sv_killtran.op_2pc != 0)
	{
	  status = util_sv_killtran_2pc (false);
	  util_sv_killtran_forget ();
	  return status;
	}
      if (util_Sv_killtran.info == NULL)
	{
	  return EXIT_FAILURE;
	}
      nkills = util_sv_killtran_matches (KILLTRAN_STEP_KILL_SHOWN);
      util_sv_killtran_forget ();
      return nkills > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
    }

  util_sv_killtran_forget ();
  if (iv[0] == KILLTRAN_REQ_2PC)
    {
      const int op = iv[1];
      const bool has_xid_text = (sv[0] != NULL && sv[0][0] != '\0');

      /* the tool's own checks, for a request that did not come from it */
      if (op < LOG_2PC_RESOLVE_COMMIT_PREPARED || op > LOG_2PC_RESOLVE_FORGET
	  || (has_xid_text
	      && (!killtran_parse_xid (sv[0], &util_Sv_killtran.xid_2pc, &util_Sv_killtran.is_coord_2pc,
				       &util_Sv_killtran.gtrid_2pc, &util_Sv_killtran.bqual_2pc)
		  || (util_Sv_killtran.is_coord_2pc && op != LOG_2PC_RESOLVE_FORGET)))
	  || (!has_xid_text && (op == LOG_2PC_RESOLVE_FORGET || iv[3] <= 0)))
	{
	  util_sv_killtran_forget ();
	  return EXIT_FAILURE;
	}
      util_Sv_killtran.op_2pc = op;
      util_Sv_killtran.tran_index_2pc = has_xid_text ? NULL_TRAN_INDEX : iv[3];
      util_Sv_killtran.has_xid_2pc = has_xid_text && !util_Sv_killtran.is_coord_2pc;
      util_Sv_killtran.shown_gtrid_2pc = -1;

      status = util_sv_killtran_2pc (verify);
      if (status != KILLTRAN_STATUS_VERIFY)
	{
	  util_sv_killtran_forget ();
	}
      return status;
    }
  if (kill_by < KILLTRAN_BY_NONE || kill_by > KILLTRAN_BY_SQL_ID)
    {
      return EXIT_FAILURE;
    }

  /*
   * Get the current state of transaction table information. All the
   * transaction kills are going to be based on this information. The
   * transaction information may be changed back in the server if there
   * are new transactions starting and finishing. We need to do this way
   * since verification is required at this level, and we cannot freeze the
   * state of the server ()transaction table).
   */
  util_Sv_killtran.info = logtb_get_trans_info (include_query_exec_info || kill_by == KILLTRAN_BY_SQL_ID);
  if (util_Sv_killtran.info == NULL)
    {
      fprintf (util_Sv_log, "%s\n", db_error_string (3));
      return EXIT_FAILURE;
    }

  if (iv[3] != 0 || kill_by == KILLTRAN_BY_NONE)
    {
      dump_trantb (util_Sv_killtran.info, include_query_exec_info ? TRANDUMP_QUERY_INFO : TRANDUMP_SUMMARY, false);
      util_sv_killtran_forget ();
      return EXIT_SUCCESS;
    }

  util_Sv_killtran.kill_by = kill_by;
  util_Sv_killtran.list_size = 0;
  util_Sv_killtran.value = strdup (sv[0]);
  if (util_Sv_killtran.value == NULL)
    {
      util_sv_killtran_forget ();
      return EXIT_FAILURE;
    }

  if (kill_by == KILLTRAN_BY_TRAN_INDEX)
    {
      /* a comma list of transaction indexes */
      char *ptr = util_Sv_killtran.value;
      char *tmp;
      int value;

      do
	{
	  tmp = strchr (ptr, ',');
	  if (tmp != NULL && util_Sv_killtran.list_size >= MAX_KILLTRAN_INDEX_LIST_NUM)
	    {
	      /* the list is full: what is left is read as one index, and refused */
	      tmp = NULL;
	    }
	  if (tmp != NULL)
	    {
	      *tmp = '\0';
	    }
	  if (parse_int (&value, ptr, 10) != 0 || value <= 0)
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_KILLTRAN,
						     KILLTRAN_MSG_INVALID_TRANINDEX), ptr);
	      util_sv_killtran_forget ();
	      return EXIT_FAILURE;
	    }
	  if (util_Sv_killtran.list_size < MAX_KILLTRAN_INDEX_LIST_NUM)
	    {
	      util_Sv_killtran.tran_index_list[util_Sv_killtran.list_size++] = value;
	    }
	  if (tmp != NULL)
	    {
	      ptr = tmp + 1;
	    }
	}
      while (tmp != NULL);
    }

  /* some piece of transaction identifier was entered, try to use it */
  if (verify)
    {
      if (util_sv_killtran_matches (KILLTRAN_STEP_SHOW) <= 0)
	{
	  util_sv_killtran_forget ();
	  return EXIT_FAILURE;
	}
      return KILLTRAN_STATUS_VERIFY;
    }

  nkills = util_sv_killtran_matches (KILLTRAN_STEP_KILL);
  util_sv_killtran_forget ();
  return nkills > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int
util_sv_plandump (const char *name, const int *iv, const char *const *sv)
{
  const char *sha1 = iv[2] != 0 ? sv[0] : NULL;
  int error = NO_ERROR;

  if (iv[0] != 0)
    {
      error = qmgr_drop_query_clones (sha1);
    }
  else if (sha1 != NULL)
    {
      error = qmgr_drop_query_plans_by_sha1 (sha1);
    }
  else if (iv[1] != 0)
    {
      error = qmgr_drop_all_query_plans ();
    }
  if (error != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      return EXIT_FAILURE;
    }
  qmgr_dump_query_plans (util_Sv_out);
  return EXIT_SUCCESS;
}

static int
util_sv_paramdump (const char *name, const int *iv, const char *const *sv)
{
  bool for_cm = iv[0] != 0;
  unsigned int added_in_flags = (unsigned int) iv[1];
  unsigned int out_flags = (unsigned int) iv[2];

  /* the client half of the tool's session is in this process: its client parameters are the session's */
  if (!for_cm)
    {
      paramdump_print_client (util_Sv_out, PRM_FOR_CLIENT | added_in_flags, PRM_AND_CONDITION, out_flags, false);
    }
  else if (iv[3] != 0)
    {
      paramdump_print_client (util_Sv_out, PRM_FOR_CLIENT | PRM_FOR_SERVER, PRM_OR_CONDITION, out_flags, true);
    }
  paramdump_print_server (util_Sv_out, sv[0], for_cm, added_in_flags, out_flags);
  return EXIT_SUCCESS;
}

static int
util_sv_statdump (const char *name, const int *iv, const char *const *sv)
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  int interval = iv[0];
  const char *substr = iv[2] != 0 ? sv[0] : NULL;
  bool interrupted = false;
  bool continue_checking = true;
  int waited;

  if (histo_start (true) != NO_ERROR)
    {
      return EXIT_FAILURE;
    }

  do
    {
      print_timestamp (util_Sv_out);
      if (histo_print_global_stats (util_Sv_out, iv[1] != 0, substr) != NO_ERROR)
	{
	  histo_stop ();
	  return EXIT_FAILURE;
	}
      /* the tool gets each interval's statistics as they are printed */
      csql_capture_send_now ();

      /* the tool's SIGINT cancels the request, and a tool that died interrupts it */
      for (waited = 0; waited / 10 < interval && !interrupted; waited++)
	{
	  thread_sleep (100);
	  interrupted = logtb_is_interrupted (thread_p, true, &continue_checking);
	}
    }
  while (interval > 0 && !interrupted);

  histo_stop ();
  return EXIT_SUCCESS;
}

static int
util_sv_changemode (const char *name, const int *iv, const char *const *sv)
{
  HA_SERVER_STATE ha_state;
  char *mode_name = NULL;
  int keyval;

  if (HA_DISABLED ())
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHANGEMODE,
					     CHANGEMODE_MSG_NOT_HA_MODE));
      return EXIT_FAILURE;
    }

  if (iv[0] == 0)
    {
      /* display the value of current ha_state */
      ha_state = boot_change_ha_mode (HA_SERVER_STATE_NA, false, iv[3]);
    }
  else
    {
      /* change server's HA state */
      ha_state = boot_change_ha_mode ((HA_SERVER_STATE) iv[1], iv[2] != 0, iv[3]);
    }
  if (ha_state == HA_SERVER_STATE_NA)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      return EXIT_FAILURE;
    }

  keyval = (int) ha_state;
  if (changemode_keyword (&keyval, &mode_name) != NO_ERROR)
    {
      fprintf (util_Sv_err, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHANGEMODE, CHANGEMODE_MSG_BAD_MODE),
	       (mode_name ? mode_name : "unknown"));
    }
  else
    {
      fprintf (util_Sv_out, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHANGEMODE,
					    CHANGEMODE_MSG_SERVER_MODE), sv[0], mode_name);
    }
  return EXIT_SUCCESS;
}

/*
 * util_ha_conf - what an HA process (copylogdb, applylogdb, applyinfo) loaded from the files at its start, read again
 *   by the server thread that does its work: the HA client parameters the work reads, and the server's own parameters
 *   it reads (the process took their defaults). prm_get_value () gives them to the code doing the process's work:
 *   the whole receiver's thread, the client half of the applier's and applyinfo's. ha_mode, last in the applier's
 *   list, is not given that way: the applier's own decisions read it (the in-process client reads the server's).
 */
static const PARAM_ID util_Ha_applier_prm_ids[] = {
  PRM_ID_HA_APPLYLOGDB_IGNORE_ERROR_LIST, PRM_ID_HA_APPLYLOGDB_RETRY_ERROR_LIST, PRM_ID_HA_REPLICA_TIME_BOUND,
  PRM_ID_HA_REPLICA_DELAY_IN_SECS, PRM_ID_HA_COPY_LOG_MAX_ARCHIVES, PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS,
  PRM_ID_HA_REPL_FILTER_TYPE, PRM_ID_HA_REPL_FILTER_FILE, PRM_ID_HA_SQL_LOGGING, PRM_ID_HA_SQL_LOG_MAX_SIZE_IN_MB,
  PRM_ID_HA_SQL_LOG_MAX_COUNT, PRM_ID_HA_SQL_LOG_PATH, PRM_ID_HA_APPLYLOGDB_LOG_WAIT_TIME_IN_SECS,
  PRM_ID_REMOVE_LOG_ARCHIVES_INTERVAL, PRM_ID_DBFILES_PROTECT, PRM_ID_ER_LOG_DEBUG, PRM_ID_MAX_RECURSION_SQL_DEPTH,
  PRM_ID_HA_APPLY_WORKER_COUNT, PRM_ID_HA_WRITESET_TRACE_LEVEL,
  PRM_ID_HA_MODE		/* last: not given to the thread */
};

static const PARAM_ID util_Ha_receiver_prm_ids[] = {
  PRM_ID_LOG_SWEEP_CLEAN, PRM_ID_IO_LOCKF_ENABLE, PRM_ID_DBFILES_PROTECT, PRM_ID_MNT_WAITING_THREAD,
  PRM_ID_ER_LOG_DEBUG, PRM_ID_SUPPRESS_FSYNC, PRM_ID_PB_SYNC_ON_NFLUSH, PRM_ID_FAULT_INJECTION_IDS
};

struct util_ha_conf
{
  SYSPRM_VALUE values[MAX (DIM (util_Ha_applier_prm_ids), DIM (util_Ha_receiver_prm_ids))];
  SYSPRM_CLIENT_VALUES all;
  SYSPRM_CLIENT_VALUES thread;	/* what prm_get_value () gives the thread */
  int ha_mode;			/* the files' (applier and applyinfo) */
};

/* read the files as they are now and give the values to this thread; util_ha_conf_end () takes them back */
static int
util_ha_conf_begin (struct util_ha_conf *conf, const char *database_name, bool receiver)
{
  if (receiver)
    {
      conf->all =
      {
      util_Ha_receiver_prm_ids, DIM (util_Ha_receiver_prm_ids), conf->values, false};
    }
  else
    {
      conf->all =
      {
      util_Ha_applier_prm_ids, DIM (util_Ha_applier_prm_ids), conf->values, true};
    }
  if (sysprm_read_client_values (database_name, &conf->all) != NO_ERROR)
    {
      return ER_FAILED;
    }
  conf->thread = conf->all;
  conf->ha_mode = HA_GET_MODE ();
  if (!receiver)
    {
      conf->thread.count--;
      conf->ha_mode = conf->values[conf->thread.count].i;
    }
  sysprm_set_thread_client_values (&conf->thread);
  return NO_ERROR;
}

/* a value read from the files, for the work's code that runs before its client half (none when not read) */
static const SYSPRM_VALUE *
util_ha_conf_value (const struct util_ha_conf *conf, PARAM_ID prm_id)
{
  for (int i = 0; i < conf->all.count; i++)
    {
      if (conf->all.ids[i] == prm_id)
	{
	  return &conf->values[i];
	}
    }
  assert (false);
  return NULL;
}

static void
util_ha_conf_end (struct util_ha_conf *conf)
{
  sysprm_set_thread_client_values (NULL);
  sysprm_clear_client_values (&conf->all);
}

/*
 * util_sv_applyinfo () - one part of applyinfo's output, then the line of its LSAs
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
static int
util_sv_applyinfo (const char *name, const int *iv, const char *const *sv)
{
  const bool verbose = (iv[1] & APPLYINFO_FLAG_VERBOSE) != 0;
  const INT64 pageid = ((INT64) iv[2] << 32) | (unsigned int) iv[3];
  LOG_LSA lsa1, lsa2;
  struct util_ha_conf conf;
  int error = ER_FAILED;

  LSA_SET_NULL (&lsa1);
  LSA_SET_NULL (&lsa2);
  /* the applyinfo process loaded the files at its start */
  if (util_ha_conf_begin (&conf, sv[0], false) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      fprintf (util_Sv_out, APPLYINFO_LSA_LINE " %lld %d %lld %d\n", LSA_AS_ARGS (&lsa1), LSA_AS_ARGS (&lsa2));
      return EXIT_FAILURE;
    }
  la_set_applyinfo_out (util_Sv_out);
  switch (iv[0])
    {
    case APPLYINFO_REQ_APPLIED:
      if (conf.ha_mode == HA_MODE_OFF)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYINFO,
						 APPLYINFO_MSG_NOT_HA_MODE));
	}
      else if (sv[1] != NULL)
	{
	  error = la_get_applied_log_info (sv[0], sv[1], (iv[1] & APPLYINFO_FLAG_REPLICA) != 0, verbose,
					   (iv[1] & APPLYINFO_FLAG_PARALLEL) != 0, &lsa1);
	}
      break;
    case APPLYINFO_REQ_COPIED:
      if (sv[1] != NULL)
	{
	  error = la_get_copied_log_info (sv[0], sv[1], pageid, verbose, &lsa1, &lsa2);
	}
      break;
    case APPLYINFO_REQ_ACTIVE:
      error = logwr_copy_log_header_check (sv[0], verbose, &lsa1);
      break;
    default:
      break;
    }
  la_set_applyinfo_out (NULL);
  util_ha_conf_end (&conf);

  fprintf (util_Sv_out, APPLYINFO_LSA_LINE " %lld %d %lld %d\n", LSA_AS_ARGS (&lsa1), LSA_AS_ARGS (&lsa2));
  return error == NO_ERROR ? EXIT_SUCCESS : EXIT_FAILURE;
}

/*
 * util_sv_rkcheck () - the list goes to the output stream, the summary to the tool's stdout
 *   return: NO_ERROR or the error code rkcheck exits with
 */
static int
util_sv_rkcheck (const char *name, const int *iv, const char *const *sv)
{
  int err = NO_ERROR;
  DB_OBJLIST *classes = NULL;
  int rk_violation_count = 0, fk_violation_count = 0;
  int repl_check_flags = iv[1];
  FILE *fp = util_Sv_out;

  if (iv[0] == RKCHECK_REQ_IS_ENABLED)
    {
      return prm_get_bool_value (PRM_ID_HA_ENABLE_REPLICATION_OPTION) ? RKCHECK_STATUS_ENABLED : EXIT_SUCCESS;
    }

  classes = db_get_all_classes ();
  if (classes == NULL)
    {
      PRINT_AND_LOG_ERR_MSG ("%s: %s\n", name, db_error_string (3));
      return ER_FAILED;
    }

  if ((repl_check_flags & REPL_CHECK_RK) != 0)
    {
      PRINT_SECTION_TITLE (fp, RK_CONSTRAINT_VIOLATIONS_SECTION_TITLE);
      err = check_repl_constraint_violations (classes, fp, check_rk_constraint, &rk_violation_count);
      if (err != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s: RK constraint check failed (error=%d)\n", name, err);
	  goto end;
	}
      if (rk_violation_count == 0)
	{
	  PRINT_MESSAGE (fp, RK_CONSTRAINT_COMPLIANCE_MESSAGE);
	}
      PRINT_BLANK_LINE (fp);
    }

  if ((repl_check_flags & REPL_CHECK_FK) != 0)
    {
      PRINT_SECTION_TITLE (fp, FK_CONSTRAINT_VIOLATIONS_SECTION_TITLE);
      err = check_repl_constraint_violations (classes, fp, check_fk_constraint, &fk_violation_count);
      if (err != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s: FK constraint check failed (error=%d)\n", name, err);
	  goto end;
	}
      if (fk_violation_count == 0)
	{
	  PRINT_MESSAGE (fp, FK_CONSTRAINT_COMPLIANCE_MESSAGE);
	}
      PRINT_BLANK_LINE (fp);
    }

  if (rk_violation_count > 0 || fk_violation_count > 0)
    {
      // Print terminal
      fprintf (util_Sv_stdout, " - check ha constraints: failed.\n");
      if ((repl_check_flags & REPL_CHECK_RK) != 0)
	{
	  fprintf (util_Sv_stdout, " - Replication Key violations: %d\n", rk_violation_count);
	}
      if ((repl_check_flags & REPL_CHECK_FK) != 0)
	{
	  fprintf (util_Sv_stdout, " - Foreign Key violations: %d\n", fk_violation_count);
	}

      // Print how to fix (.list file)
      PRINT_SECTION_TITLE (fp, CONSTRAINT_VIOLATIONS_HOW_TO_FIX_TITLE);
      if ((repl_check_flags & REPL_CHECK_RK) != 0)
	{
	  PRINT_MESSAGE (fp, REPLICATION_KEY_VIOLATIONS_HOW_TO_FIX);
	}
      if ((repl_check_flags & REPL_CHECK_FK) != 0)
	{
	  PRINT_MESSAGE (fp, FOREIGN_KEY_VIOLATIONS_HOW_TO_FIX);
	}

      // Print .err file
      err = ER_HA_REPLICATION_CONSTRAINT_VIOLATION;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, rk_violation_count + fk_violation_count, sv[0]);

      goto end;
    }

  fprintf (util_Sv_stdout, "\nConstraint checks completed for all replication-enabled tables.\n\n");

end:
  db_objlist_free (classes);
  return err;
}

static int
util_sv_memmon (const char *name, const int *iv, const char *const *sv)
{
  int error_code = NO_ERROR;
  MMON_SERVER_INFO server_info;

  if (!prm_get_bool_value (PRM_ID_ENABLE_MEMORY_MONITORING))
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MEMMON, MEMMON_MSG_NOT_SUPPORTED));
      return EXIT_FAILURE;
    }

  if (iv[0] != 0)
    {
      error_code = mmon_disable_force ();
      if (error_code != NO_ERROR)
	{
	  if (error_code == ER_INTERFACE_NOT_SUPPORTED_OPERATION)
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MEMMON,
						     MEMMON_MSG_NOT_SUPPORTED_OS));
	    }
	  return EXIT_FAILURE;
	}
      fprintf (util_Sv_out, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MEMMON, MEMMON_MSG_DISABLE_SUCCESS));
      return EXIT_SUCCESS;
    }

  /* execute phase */
  error_code = mmon_get_server_info (server_info);
  if (error_code != NO_ERROR)
    {
      switch (error_code)
	{
	case ER_FAILED:
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MEMMON,
						 MEMMON_MSG_MEMORY_MONITOR_IS_DISABLED));
	  break;
	case ER_INTERFACE_NOT_SUPPORTED_OPERATION:
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MEMMON,
						 MEMMON_MSG_NOT_SUPPORTED_OS));
	  break;
	default:
	  break;
	}
      return EXIT_FAILURE;
    }

  mmon_print_server_info (server_info, util_Sv_out);
  return EXIT_SUCCESS;
}

/*
 * util_sv_split_names () - the list of names a tool sent in one string, a line each
 *   return: the list to destroy, NULL when out of memory
 */
static dynamic_array *
util_sv_split_names (const char *names)
{
  char name[SM_MAX_IDENTIFIER_LENGTH];
  dynamic_array *darray = da_create (1, SM_MAX_IDENTIFIER_LENGTH);
  const char *end;

  for (; darray != NULL && (end = strchr (names, '\n')) != NULL; names = end + 1)
    {
      size_t len = MIN ((size_t) (end - names), sizeof (name) - 1);

      memset (name, 0, sizeof (name));
      memcpy (name, names, len);
      if (da_add (darray, name) != NO_ERROR)
	{
	  da_destroy (darray);
	  darray = NULL;
	}
    }
  return darray;
}

/* the consistency check of checkdb and backupdb: the message names the tool's error log, as the tool's did */
static int
util_sv_check_consistency (int flag, OID * oids, int num_oids, BTID * index_btid, const char *tool_msglog)
{
  if (db_set_isolation (TRAN_READ_COMMITTED) != NO_ERROR
      || boot_check_db_consistency (flag, oids, num_oids, index_btid) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CHECKDB, CHECKDB_MSG_INCONSISTENT),
			     tool_msglog[0] != '\0' ? tool_msglog : "/dev/null");
      return ER_FAILED;
    }
  return NO_ERROR;
}

static int
util_sv_backupdb (const char *name, const int *iv, const char *const *sv)
{
  if (iv[1] < 0 || iv[1] >= FILEIO_BACKUP_UNDEFINED_LEVEL || iv[3] < FILEIO_BACKUP_NUM_THREADS_AUTO
      || iv[6] < FILEIO_BACKUP_SLEEP_MSECS_AUTO)
    {
      return EXIT_FAILURE;
    }

  if (iv[0] != 0
      && util_sv_check_consistency (CHECKDB_FILE_TRACKER_CHECK | CHECKDB_HEAP_CHECK_ALLHEAPS
				    | CHECKDB_CT_CHECK_CAT_CONSISTENCY | CHECKDB_BTREE_CHECK_ALL_BTREES
				    | CHECKDB_LC_CHECK_CLASSNAMES, 0, 0, NULL, sv[2]) != NO_ERROR)
    {
      return EXIT_FAILURE;
    }

  /* the tool's SIGINT interrupts the backup, as does a tool that died */
  if (boot_backup (sv[0][0] != '\0' ? sv[0] : NULL, (FILEIO_BACKUP_LEVEL) iv[1], iv[2] != 0,
		   sv[1][0] != '\0' ? sv[1] : NULL, iv[3], (FILEIO_ZIP_METHOD) iv[4], (FILEIO_ZIP_LEVEL) iv[5], false,
		   iv[6], iv[7] != 0) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      return EXIT_FAILURE;
    }

  if (db_commit_transaction () != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
    }
  return EXIT_SUCCESS;
}

static int
util_sv_addvoldb (const char *name, const int *iv, const char *const *sv)
{
  DBDEF_VOL_EXT_INFO ext_info;
  UINT64 volext_size = ((UINT64) (unsigned int) iv[5] << 32) | (unsigned int) iv[4];

  ext_info.name = (iv[6] & 1) != 0 ? sv[0] : NULL;
  ext_info.path = (iv[6] & 2) != 0 ? sv[1] : NULL;
  ext_info.comments = (iv[6] & 4) != 0 ? sv[2] : NULL;
  ext_info.max_npages = iv[0];
  ext_info.max_writesize_in_sec = iv[1];
  ext_info.purpose = (DB_VOLPURPOSE) iv[2];
  ext_info.voltype = (DB_VOLTYPE) iv[3];
  ext_info.overwrite = false;

  if (volext_size == 0)
    {
      volext_size = prm_get_bigint_value (PRM_ID_DB_VOLUME_SIZE);
    }
  if (ext_info.max_npages == 0)
    {
      ext_info.max_npages = (int) (volext_size / IO_PAGESIZE);
    }
  if (ext_info.max_npages <= 0)
    {
      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_ADDVOLDB, ADDVOLDB_MSG_BAD_NPAGES),
			     ext_info.max_npages);
      return EXIT_FAILURE;
    }

  if (db_add_volume_ex (&ext_info) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      return EXIT_FAILURE;
    }
  db_commit_transaction ();
  return EXIT_SUCCESS;
}

static int
util_sv_checkdb (const char *name, const int *iv, const char *const *sv)
{
  const char *index_name = sv[1][0] != '\0' ? sv[1] : NULL;
  bool repair = (iv[0] & (CHECKDB_REPAIR | CHECKDB_REPAIR_PREV_LINK)) != 0;
  dynamic_array *darray = util_sv_split_names (sv[0]);
  OID *oids = NULL;
  BTID index_btid;
  int num_tables;
  int status = EXIT_FAILURE;

  if (darray == NULL)
    {
      return EXIT_FAILURE;
    }
  num_tables = da_size (darray);
  if (num_tables > 0)
    {
      BTID_SET_NULL (&index_btid);
      oids = util_get_class_oids_and_index_btid (darray, index_name, &index_btid);
    }
  if (num_tables == 0 || oids != NULL)
    {
      if (util_sv_check_consistency (iv[0], oids, num_tables, &index_btid, sv[2]) == NO_ERROR)
	{
	  status = EXIT_SUCCESS;
	}
      else
	{
	  fprintf (util_Sv_log, "%s\n", db_error_string (3));
	}
      if (repair)
	{
	  db_commit_transaction ();
	}
    }

  da_destroy (darray);
  if (oids != NULL)
    {
      free (oids);
    }
  return status;
}

static int
util_sv_vacuumdb (const char *name, const int *iv, const char *const *sv)
{
  (void) db_set_isolation (TRAN_READ_COMMITTED);

  vacuum_dump (util_Sv_out);
  return EXIT_SUCCESS;
}

static int
util_sv_cleanfiledb (const char *name, const int *iv, const char *const *sv)
{
  bool is_dump_file_list = iv[0] != 0;
  bool is_clean_invalid_file = iv[1] != 0;

  // Execute with default settings (no command-line options provided)
  if (!is_dump_file_list && !is_clean_invalid_file && iv[2] == 0)
    {
      (void) file_dump_file_list (util_Sv_out, true);
      return EXIT_SUCCESS;
    }

  if (is_dump_file_list)
    {
      (void) file_dump_file_list (util_Sv_out, false);
    }

  if (is_clean_invalid_file)
    {
      int heap = 0, heap_ovf = 0, btree = 0, btree_ovf = 0;

      if (file_clean_invalid_file (&heap, &heap_ovf, &btree, &btree_ovf) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  return EXIT_FAILURE;
	}

      fprintf (util_Sv_out,
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_CLEANFILEDB, CLEANFILEDB_MSG_CLEAN_SUMMARY),
	       sv[0], heap, heap_ovf, btree, btree_ovf, heap + heap_ovf + btree + btree_ovf);
    }
#if !defined(NDEBUG)
  else if (iv[2] != 0)
    {
      (void) file_delete_target_file (sv[1]);
    }
#endif
  return EXIT_SUCCESS;
}

/* one tde utility at a time reads or changes the key file: the tool's process held a file lock on it, which
 * does not keep two threads of the server apart. A second one does not wait, as it did not for the file lock. */
static pthread_mutex_t util_Sv_tde_mutex = PTHREAD_MUTEX_INITIALIZER;
static INT64 util_Sv_tde_since = 0;	/* when the utility that holds the key file took it */

static int
util_sv_tde (const char *name, const int *iv, const char *const *sv)
{
  FILE *out = util_Sv_stdout;
  char mk_path[PATH_MAX] = { 0, };
  int key_index = iv[1];
  bool print_val = iv[2] != 0;
  int vdes = NULL_VOLDES;
  int status = EXIT_FAILURE;

  if (iv[0] < TDE_REQ_GENERATE || iv[0] > TDE_REQ_DELETE)
    {
      return EXIT_FAILURE;
    }
  if (tde_get_mk_file_path (mk_path) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      return EXIT_FAILURE;
    }

  fprintf (out, "Key File: %s\n", mk_path);

  if (pthread_mutex_trylock (&util_Sv_tde_mutex) != 0)
    {
      char host[CUB_MAXHOSTNAMELEN] = "???";
      char user[L_cuserid + 1] = "???";
      char since[CTIME_MAX];
      time_t since_time = (time_t) ATOMIC_LOAD_64 (&util_Sv_tde_since);

      (void) gethostname (host, sizeof (host) - 1);
      (void) getuserid (user, sizeof (user));
      (void) ctime_r (&since_time, since);
      since[strcspn (since, "\n")] = '\0';
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, mk_path, boot_db_name (), user, (int) getpid (),
	      host, since);
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      return EXIT_FAILURE;
    }
  ATOMIC_STORE_64 (&util_Sv_tde_since, (INT64) time (NULL));
  UNIT_TEST_STEP ("tde.locked");

  /* a descriptor of its own: the volume cache would hand out the one a running backup holds */
  vdes = fileio_open (mk_path, O_RDWR, 0);
  if (vdes == NULL_VOLDES)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, mk_path);
      PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
      goto end;
    }
  UNIT_TEST_STEP ("tde.opened");

  fprintf (out, "\n");
  if (iv[0] == TDE_REQ_GENERATE)
    {
      unsigned char master_key[TDE_MASTER_KEY_LENGTH];
      int mk_index = -1;
      time_t created_time;
      char ctime_buf[CTIME_MAX];

      if (tde_create_mk (master_key, &created_time) != NO_ERROR
	  || tde_add_mk (vdes, master_key, created_time, &mk_index) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  goto end;
	}
      UNIT_TEST_STEP ("tde.written");
      ctime_r (&created_time, ctime_buf);
      fprintf (out, "SUCCESS: ");
      fprintf (out, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_MK_GENERATED), mk_index,
	       ctime_buf);
      if (print_val)
	{
	  fprintf (out, "Key: ");
	  tde_print_mk (out, master_key);
	  fprintf (out, "\n");
	}
    }
  else if (iv[0] == TDE_REQ_SHOW)
    {
      int mk_index;
      time_t created_time, set_time;
      char ctime_buf1[CTIME_MAX];
      char ctime_buf2[CTIME_MAX];

      fprintf (out, "The current key set on %s:\n", sv[0]);
      if (tde_get_mk_info (&mk_index, &created_time, &set_time) == NO_ERROR)
	{
	  ctime_r (&created_time, ctime_buf1);
	  ctime_r (&set_time, ctime_buf2);

	  fprintf (out, "Key Index: %d\n", mk_index);
	  fprintf (out, "Created on %s", ctime_buf1);
	  fprintf (out, "Set     on %s", ctime_buf2);
	}
      else
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_NO_SET_MK_INFO));
	}
      fprintf (out, "\n");
      if (tde_dump_mks (out, vdes, print_val) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("%s\n", db_error_string (3));
	  goto end;
	}
    }
  else if (iv[0] == TDE_REQ_CHANGE)
    {
      int prev_mk_idx;
      time_t created_time, set_time;

      if (tde_get_mk_info (&prev_mk_idx, &created_time, &set_time) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  goto end;
	}

      fprintf (out, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_MK_CHANGING), prev_mk_idx,
	       key_index);
      /* no need to check if the previous key exists or not. It is going to be checked on changing */
      if (tde_change_mk_on_server (key_index) != NO_ERROR || db_commit_transaction () != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  goto end;
	}

      fprintf (out, "SUCCESS: ");
      fprintf (out, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_MK_CHANGED), prev_mk_idx,
	       key_index);
    }
  else
    {
      int mk_index;
      time_t created_time, set_time;

      if (tde_get_mk_info (&mk_index, &created_time, &set_time) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  goto end;
	}
      if (mk_index == key_index)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s",
				 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE,
						 TDE_MSG_MK_SET_ON_DATABASE_DELETE));
	  goto end;
	}
      if (tde_delete_mk (vdes, key_index) != NO_ERROR)
	{
	  PRINT_AND_LOG_ERR_MSG ("FAILURE: %s\n", db_error_string (3));
	  goto end;
	}
      fprintf (out, "SUCCESS: ");
      fprintf (out, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_TDE, TDE_MSG_MK_DELETED), key_index);
    }
  status = EXIT_SUCCESS;

end:
  if (vdes != NULL_VOLDES)
    {
      fileio_close (vdes);
    }
  pthread_mutex_unlock (&util_Sv_tde_mutex);
  return status;
}

/* what flashback keeps in the tool's session between its requests */
static thread_local struct
{
  dynamic_array *tables;
  OID *oids;
  FLASHBACK_SUMMARY_INFO *selected;	/* in util_Sv_flashback_summary */
  bool is_detail;
  bool is_oldest;
  int pager_rows;		/* -1: the summary is not paged */
} util_Sv_flashback =
{
NULL, NULL, NULL, false, false, -1};

static thread_local FLASHBACK_SUMMARY_INFO_MAP util_Sv_flashback_summary;

/*
 * util_sv_flashback_forget () - free what flashback kept, and give up the server's flashback session
 */
static void
util_sv_flashback_forget (void)
{
  /* the thread's next session starts from nothing of this one */
  util_Sv_flashback_summary.clear ();
  util_Sv_flashback.selected = NULL;
  util_Sv_flashback.is_detail = false;
  util_Sv_flashback.is_oldest = false;
  util_Sv_flashback.pager_rows = -1;
  if (util_Sv_flashback.tables == NULL)
    {
      return;
    }
  da_destroy (util_Sv_flashback.tables);
  util_Sv_flashback.tables = NULL;
  free_and_init (util_Sv_flashback.oids);

  /* the session's thread stands for the tool's connection: what a closed connection did for a flashback client */
  flashback_reset_if_owner (thread_get_thread_entry_info ());
}

static int
util_sv_flashback (const char *name, const int *iv, const char *const *sv)
{
  int error = NO_ERROR;
  int i;

  if (iv[0] == FLASHBACK_REQ_CHECK)
    {
      dynamic_array *tables;
      char table[SM_MAX_IDENTIFIER_LENGTH];
      int status = FLASHBACK_STATUS_BASE;

      if (!prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG))
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_NO_SUPPLEMENTAL_LOG));
	  return EXIT_FAILURE;
	}
      tables = util_sv_split_names (sv[0]);
      if (tables == NULL)
	{
	  return EXIT_FAILURE;
	}
      for (i = 0; i < da_size (tables) && status == FLASHBACK_STATUS_BASE; i++)
	{
	  if (da_get (tables, i, table) == NO_ERROR && sm_check_system_class_by_name (table))
	    {
	      status = FLASHBACK_STATUS_BASE + 1 + i;
	    }
	}
      da_destroy (tables);
      return status;
    }

  if (iv[0] == FLASHBACK_REQ_SUMMARY)
    {
      time_t start_time = (time_t) (((INT64) iv[1] << 32) | (unsigned int) iv[2]);
      time_t end_time = (time_t) (((INT64) iv[3] << 32) | (unsigned int) iv[4]);
      char *invalid_class = NULL;
      time_t invalid_time = 0;
      time_t current_time = time (NULL);

      util_sv_flashback_forget ();
      util_Sv_flashback.tables = util_sv_split_names (sv[0]);
      if (util_Sv_flashback.tables == NULL)
	{
	  return EXIT_FAILURE;
	}
      util_Sv_flashback.oids = (OID *) malloc (sizeof (OID) * MAX (da_size (util_Sv_flashback.tables), 1));
      if (util_Sv_flashback.oids == NULL)
	{
	  fprintf (util_Sv_log, "%s\n", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_GENERIC,
							MSGCAT_UTIL_GENERIC_NO_MEM));
	  return EXIT_FAILURE;
	}
      util_Sv_flashback.is_detail = iv[5] != 0;
      util_Sv_flashback.is_oldest = iv[6] != 0;
      util_Sv_flashback.pager_rows = iv[7];

      error = flashback_get_and_show_summary (util_Sv_flashback.tables, sv[1], start_time, end_time,
					      &util_Sv_flashback_summary, &util_Sv_flashback.oids, &invalid_class,
					      &invalid_time);
      util_Sv_flashback.pager_rows = -1;
      if (error != NO_ERROR)
	{
	  /* print error message */
	  switch (error)
	    {
	    case ER_FLASHBACK_INVALID_TIME:
	      {
		char db_creation_time[20];
		char current_time_buf[20];
		struct tm tm_buf;

		strftime (db_creation_time, 20, "%d-%m-%Y:%H:%M:%S", localtime_r (&invalid_time, &tm_buf));
		strftime (current_time_buf, 20, "%d-%m-%Y:%H:%M:%S", localtime_r (&current_time, &tm_buf));

		PRINT_AND_LOG_ERR_MSG (msgcat_message
				       (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_INVALID_TIME),
				       current_time_buf, db_creation_time);
		break;
	      }
	    case ER_FLASHBACK_INVALID_CLASS:
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_TABLE_NOT_EXIST),
				     invalid_class);
	      free_and_init (invalid_class);
	      break;
	    case ER_FLASHBACK_EXCEED_MAX_NUM_TRAN_TO_SUMMARY:
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK,
				      FLASHBACK_MSG_TOO_MANY_TRANSACTION));
	      break;
	    case ER_FLASHBACK_DUPLICATED_REQUEST:
	      PRINT_AND_LOG_ERR_MSG (msgcat_message
				     (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK,
				      FLASHBACK_MSG_DUPLICATED_REQUEST));
	    default:
	      break;
	    }
	  return EXIT_FAILURE;
	}
      if (util_Sv_flashback_summary.empty ())
	{
	  return EXIT_FAILURE;
	}
      return FLASHBACK_STATUS_BASE + MAX (prm_get_integer_value (PRM_ID_FLASHBACK_TIMEOUT), 0);
    }

  if (util_Sv_flashback.tables == NULL)
    {
      return EXIT_FAILURE;	/* no summary in this session */
    }

  if (iv[0] == FLASHBACK_REQ_SELECT)
    {
      FLASHBACK_FIND_SUMMARY_ENTRY (iv[1], util_Sv_flashback_summary, util_Sv_flashback.selected);
      if (util_Sv_flashback.selected == NULL)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK, FLASHBACK_MSG_INVALID_TRANSACTION),
				 iv[1]);
	  return FLASHBACK_STATUS_NO_TRANSACTION;
	}
      return EXIT_SUCCESS;
    }

  if (iv[0] == FLASHBACK_REQ_LOGINFO && util_Sv_flashback.selected != NULL)
    {
      LOG_LSA start_lsa = util_Sv_flashback.selected->start_lsa;
      LOG_LSA end_lsa = util_Sv_flashback.selected->end_lsa;
      int num_tables = da_size (util_Sv_flashback.tables);
      int invalid_class_idx = 0;
      int num_item = 5;
      char *loginfo_list = NULL;

      do
	{
	  error = flashback_get_loginfo (util_Sv_flashback.selected->trid, util_Sv_flashback.selected->user,
					 util_Sv_flashback.oids, num_tables, &start_lsa, &end_lsa, &num_item,
					 util_Sv_flashback.is_oldest, &loginfo_list, &invalid_class_idx);
	  if (error != NO_ERROR)
	    {
	      switch (error)
		{
		case ER_FLASHBACK_SCHEMA_CHANGED:
		  {
		    char classname[SM_MAX_IDENTIFIER_LENGTH];

		    da_get (util_Sv_flashback.tables, invalid_class_idx, classname);
		    PRINT_AND_LOG_ERR_MSG (msgcat_message
					   (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK,
					    FLASHBACK_MSG_TABLE_SCHEMA_CHANGED), classname);
		    break;
		  }
		case ER_FLASHBACK_LOG_NOT_EXIST:
		  PRINT_AND_LOG_ERR_MSG (msgcat_message
					 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_FLASHBACK,
					  FLASHBACK_MSG_LOG_VOLUME_NOT_EXIST));
		  break;
		default:
		  break;
		}
	      return EXIT_FAILURE;
	    }

	  error = flashback_print_loginfo (loginfo_list, num_item, util_Sv_flashback.tables, util_Sv_flashback.oids,
					   util_Sv_flashback.is_detail, util_Sv_out);
	  free_and_init (loginfo_list);
	  if (error != NO_ERROR)
	    {
	      return EXIT_FAILURE;
	    }
	}
      while (!LSA_ISNULL (&start_lsa) && !LSA_ISNULL (&end_lsa) && LSA_LT (&start_lsa, &end_lsa));

      return EXIT_SUCCESS;
    }

  return EXIT_FAILURE;
}

static int
util_sv_checksumdb (const char *name, const int *iv, const char *const *sv)
{
  return chksum_server_request (iv, sv, util_Sv_out, util_Sv_stdout, util_Sv_err, util_Sv_log);
}

static int
util_sv_compactdb (const char *name, const int *iv, const char *const *sv)
{
  return compactdb_server_request (iv, sv);
}

static int
util_sv_unloaddb (const char *name, const int *iv, const char *const *sv)
{
  return unloaddb_server_request (iv, sv);
}

static int
util_sv_loaddb (const char *name, const int *iv, const char *const *sv)
{
  return loaddb_server_request (iv, sv, util_Sv_out);
}

/*
 * util_server_stdout () - the stdout of the tool whose utility this thread is running, NULL when it runs none
 */
FILE *
util_server_stdout (void)
{
  return util_Sv_stdout;
}

extern void csql_capture_mark_flush (void);	/* cas_csql.cpp */

/*
 * util_server_fflush () - fflush (); a flush of the tool's stdout is where the tool flushes its own, so what it
 *                         prints on stderr after it follows it in 2>&1, as it did when the tool ran the utility
 */
int
util_server_fflush (FILE * fp)
{
  int rc = fflush (fp);

  if (fp != NULL && fp == util_Sv_stdout)
    {
      csql_capture_mark_flush ();
    }
  return rc;
}

/*
 * util_server_stderr () - the stderr of the tool whose utility this thread is running, the server's own when it
 *                         runs none
 */
FILE *
util_server_stderr (void)
{
  return util_Sv_err != NULL ? util_Sv_err : stderr;
}

bool
util_server_has_tool_stderr (void)
{
  return util_Sv_err != NULL;
}

/*
 * util_server_thread_console () - what a thread that a utility started prints goes into a text of its own; the
 *                                 tool's streams are the session thread's, which shows the text after the join
 *   return: false when the text cannot be kept
 *   text(out): the text and its size, set when the thread ends its console (text NULL); the caller frees it
 */
bool
util_server_thread_console (char **text, size_t * size)
{
  if (text == NULL)
    {
      if (util_Sv_err != NULL)
	{
	  fclose (util_Sv_err);
	}
      util_Sv_out = util_Sv_stdout = util_Sv_err = util_Sv_log = NULL;
      return true;
    }
  /* shortcut: one text for the four streams, upgrade when a thread's output must keep its stream */
  util_Sv_out = util_Sv_stdout = util_Sv_err = util_Sv_log = open_memstream (text, size);
  return util_Sv_err != NULL;
}

/*
 * util_server_log () - the utility log of the tool whose utility this thread is running, NULL when it runs none
 */
FILE *
util_server_log (void)
{
  return util_Sv_log;
}

/*
 * util_server_log_write () - util_log_write_errstr () for the utility this thread is running for a tool
 *   return: 0
 */
int
util_server_log_write (const char *format, ...)
{
  va_list ap;

  if (util_Sv_log != NULL)
    {
      va_start (ap, format);
      vfprintf (util_Sv_log, format, ap);
      va_end (ap);
    }
  return 0;
}

/* the umask and the directory of the tool whose utility this thread is running: the utility opens the files the
 * tool's command line names, and the ones it creates get the mode the tool's process would have given them */
static thread_local int util_Sv_umask = -1;
static thread_local char util_Sv_cwd[PATH_MAX];

/*
 * util_server_set_tool () - tell the umask and the directory of the tool this thread's utility runs for
 *   mask(in): the tool's umask, -1 for the server's own
 *   cwd(in): the tool's directory, NULL or "" for none
 */
void
util_server_set_tool (int mask, const char *cwd)
{
  util_Sv_umask = mask;
  memset (util_Sv_cwd, 0, sizeof (util_Sv_cwd));	/* no byte of an earlier tool's directory stays */
  snprintf (util_Sv_cwd, sizeof (util_Sv_cwd), "%s", cwd != NULL ? cwd : "");
}

/*
 * util_server_path () - the file a path of the tool's command line names
 *   return: path, or buf with the path in the tool's directory when it is relative
 *   buf(out): PATH_MAX bytes
 */
const char *
util_server_path (const char *path, char *buf)
{
  /* a tool of another host does the operation itself, by the path as its command line names it */
  if (path == NULL || path[0] == PATH_SEPARATOR || util_Sv_cwd[0] == '\0' || csql_tool_files ()
      || snprintf (buf, PATH_MAX, "%s%c%s", util_Sv_cwd, PATH_SEPARATOR, path) >= PATH_MAX)
    {
      return path;
    }
  return buf;
}

/*
 * The files of a tool whose session came through cub_master are its own host's (ADR 0083 decision 58): the tool
 * does each operation there and answers (csql_tool_file_op ()). A descriptor of such a file is the tool's handle
 * with UTIL_TOOL_FD set, a stream reads and writes through util_tool_file_*.
 */
#define UTIL_TOOL_FD 0x40000000

struct util_tool_file
{
  int handle;
  off64_t pos;
  off64_t size;			/* of a file opened for reading, else -1 */
  bool append;			/* written at its end only */
};

static int
util_tool_op (int op, int handle, int arg1, int arg2, off64_t offset, const void *data, size_t data_size,
	      void *answer, size_t answer_size)
{
  int got = 0;
  int n = csql_tool_file_op (op, handle, arg1, arg2, offset, data, (int) data_size, answer, (int) answer_size, &got);

  /* a tool is not trusted to answer what it was asked */
  if (n >= 0 && got != (op == CAS_CSQL_FILE_READ ? n : (int) answer_size))
    {
      n = -EPROTO;
    }
  if (n < 0)
    {
      errno = -n;
      return -1;
    }
  return n;
}

static int
util_tool_path_op (int op, int arg1, int arg2, const char *path, off64_t * size)
{
  unsigned int answer[2];	/* an open answers the file's size */
  int n = util_tool_op (op, 0, arg1, arg2, 0, path, strlen (path) + 1, answer,
			op == CAS_CSQL_FILE_OPEN ? sizeof (answer) : 0);

  if (n >= 0 && size != NULL)
    {
      *size = ((off64_t) ntohl (answer[0]) << 32) | ntohl (answer[1]);
    }
  if (n >= UTIL_TOOL_FD)
    {
      errno = EPROTO;
      return -1;
    }
  return n;
}

/* offset < 0: at the end of the file */
static ssize_t
util_tool_write (int handle, const char *buf, size_t size, off64_t offset)
{
  size_t done, piece;

  for (done = 0; done < size; done += piece)
    {
      piece = MIN (size - done, (size_t) CAS_CSQL_FILE_IO_MAX);
      int n = util_tool_op (CAS_CSQL_FILE_WRITE, handle, offset >= 0, 0, offset >= 0 ? offset + (off64_t) done : 0,
			    buf + done, piece, NULL, 0);

      if (n != (int) piece)
	{
	  if (n >= 0)
	    {
	      errno = EPROTO;
	    }
	  return -1;
	}
    }
  return (ssize_t) size;
}

static ssize_t
util_tool_file_read (void *cookie, char *buf, size_t size)
{
  util_tool_file *f = (util_tool_file *) cookie;
  int n;

  size = MIN (size, (size_t) CAS_CSQL_FILE_IO_MAX);
  n = util_tool_op (CAS_CSQL_FILE_READ, f->handle, (int) size, 0, f->pos, NULL, 0, buf, size);
  if (n > 0)
    {
      f->pos += n;
    }
  return n;
}

static ssize_t
util_tool_file_write (void *cookie, const char *buf, size_t size)
{
  util_tool_file *f = (util_tool_file *) cookie;

  /* a stream's write function returns 0 for an error */
  if (util_tool_write (f->handle, buf, size, f->append ? -1 : f->pos) < 0)
    {
      return 0;
    }
  f->pos += size;
  return (ssize_t) size;
}

static int
util_tool_file_seek (void *cookie, off64_t * offset, int whence)
{
  util_tool_file *f = (util_tool_file *) cookie;

  if (f->size < 0)
    {
      /* where the next write goes is all a file being written tells (ftell ()) */
      if (whence == SEEK_CUR && *offset == 0)
	{
	  *offset = f->pos;
	  return 0;
	}
      /* shortcut: no SEEK_END in a file being written (its size is the tool's), upgrade when a utility needs it */
      if (f->append || whence == SEEK_END || *offset + (whence == SEEK_CUR ? f->pos : 0) < 0)
	{
	  errno = f->append || whence == SEEK_END ? ESPIPE : EINVAL;
	  return -1;
	}
      /* the next writes go there: unloaddb rewrites the size of a LOB sidecar entry it has written */
      f->pos = *offset + (whence == SEEK_CUR ? f->pos : 0);
      *offset = f->pos;
      return 0;
    }
  f->pos = *offset + (whence == SEEK_SET ? 0 : whence == SEEK_CUR ? f->pos : f->size);
  *offset = f->pos;
  return 0;
}

static int
util_tool_file_close (void *cookie)
{
  util_tool_file *f = (util_tool_file *) cookie;
  int n = util_tool_op (CAS_CSQL_FILE_CLOSE, f->handle, 0, 0, 0, NULL, 0, NULL, 0);

  free (f);
  return n;
}

static FILE *
util_tool_fopen (const char *path, const char *mode)
{
  cookie_io_functions_t io = { util_tool_file_read, util_tool_file_write, util_tool_file_seek, util_tool_file_close };
  util_tool_file *f = (util_tool_file *) malloc (sizeof (util_tool_file));
  FILE *fp;
  int flags = mode[0] == 'r' ? CAS_CSQL_FILE_O_READ
    : CAS_CSQL_FILE_O_WRITE | (mode[0] == 'a' ? CAS_CSQL_FILE_O_APPEND : 0)
    | (strchr (mode, '+') != NULL ? CAS_CSQL_FILE_O_READ : 0);

  if (f == NULL)
    {
      return NULL;
    }
  f->pos = 0;
  f->size = -1;
  f->append = mode[0] == 'a';
  f->handle = util_tool_path_op (CAS_CSQL_FILE_OPEN, flags, 0666, path, &f->size);
  if (f->handle < 0)
    {
      free (f);
      return NULL;
    }
  if (mode[0] != 'r')
    {
      f->pos = mode[0] == 'a' ? f->size : 0;
      f->size = -1;
    }
  fp = fopencookie (f, mode[0] == 'r' ? "r" : "w", io);
  if (fp == NULL)
    {
      (void) util_tool_file_close (f);
      return NULL;
    }
  /* a round trip for each buffer */
  (void) setvbuf (fp, NULL, _IOFBF, CAS_CSQL_FILE_IO_MAX);
  return fp;
}

/*
 * util_server_open () - open () for the utility this thread runs for a tool
 *   return: the descriptor, or -1 with errno
 *   path(in): as the tool's command line names it
 *   flags(in), mode(in): as for open ()
 *
 * The server opens the file (ADR 0083 decision 23). A file created here gets the mode the tool's umask allows,
 * whatever the server's umask is. Write to the descriptor with util_server_write () and close it with
 * util_server_close (): it is the tool's when the tool is another host's.
 */
int
util_server_open (const char *path, int flags, mode_t mode)
{
  char buf[PATH_MAX];
  int fd;

  if (csql_tool_files ())
    {
      /* shortcut: a new file for writing is all a utility opens this way, upgrade with the flags it needs */
      assert (flags == (O_WRONLY | O_CREAT | O_TRUNC));
      fd = util_tool_path_op (CAS_CSQL_FILE_OPEN, CAS_CSQL_FILE_O_WRITE, (int) mode, path, NULL);
      return fd < 0 ? -1 : fd | UTIL_TOOL_FD;
    }
  path = util_server_path (path, buf);
  if ((flags & O_CREAT) != 0 && util_Sv_umask >= 0)
    {
      /* only a file that did not exist takes a mode */
      fd = open (path, (flags | O_EXCL) & ~O_TRUNC, mode);
      if (fd >= 0)
	{
	  (void) fchmod (fd, mode & ~(mode_t) util_Sv_umask);
	  return fd;
	}
      if (errno != EEXIST)
	{
	  return -1;
	}
    }
  return open (path, flags, mode);
}

/*
 * util_server_fopen () - fopen () for the utility this thread runs for a tool, see util_server_open ()
 *   return: the stream, or NULL with errno
 */
FILE *
util_server_fopen (const char *path, const char *mode)
{
  char buf[PATH_MAX];
  FILE *fp;
  int fd, flags;

  if (csql_tool_files ())
    {
      return util_tool_fopen (path, mode);
    }
  if (mode[0] == 'r')
    {
      return fopen (util_server_path (path, buf), mode);
    }
  flags = (strchr (mode, '+') != NULL ? O_RDWR : O_WRONLY) | O_CREAT | (mode[0] == 'a' ? O_APPEND : O_TRUNC);
  fd = util_server_open (path, flags, 0666);
  if (fd < 0)
    {
      return NULL;
    }
  fp = fdopen (fd, mode);
  if (fp == NULL)
    {
      close (fd);
    }
  return fp;
}

/* write () and close () for a descriptor of util_server_open () */
ssize_t
util_server_write (int fd, const void *buf, size_t size)
{
  if (fd >= UTIL_TOOL_FD)
    {
      return util_tool_write (fd & ~UTIL_TOOL_FD, (const char *) buf, size, -1);
    }
  return write (fd, buf, size);
}

int
util_server_close (int fd)
{
  if (fd >= UTIL_TOOL_FD)
    {
      return util_tool_op (CAS_CSQL_FILE_CLOSE, fd & ~UTIL_TOOL_FD, 0, 0, 0, NULL, 0, NULL, 0);
    }
  return close (fd);
}

/* remove () and access () for a path of the tool's command line */
int
util_server_remove (const char *path)
{
  char buf[PATH_MAX];

  if (csql_tool_files ())
    {
      return util_tool_path_op (CAS_CSQL_FILE_REMOVE, 0, 0, path, NULL);
    }
  return remove (util_server_path (path, buf));
}

int
util_server_access (const char *path, int mode)
{
  char buf[PATH_MAX];

  if (csql_tool_files ())
    {
      return util_tool_path_op (CAS_CSQL_FILE_ACCESS, mode, 0, path, NULL);
    }
  return access (util_server_path (path, buf), mode);
}

/*
 * util_server_tool_files () - true when the files of this thread's utility are its tool's host's, where the
 *                             server opens nothing and keeps its own work files (ADR 0083 decision 63)
 */
bool
util_server_tool_files (void)
{
  return csql_tool_files ();
}

/*
 * util_server_create_check () - have the tool create the name of a work file and remove it, for the error a
 *                               path it cannot create gave
 *   return: 0, or -1 with errno
 */
int
util_server_create_check (const char *path)
{
  return util_tool_path_op (CAS_CSQL_FILE_CREATE_CHECK, 0, 0, path, NULL);
}

/*
 * util_server_pager_rows () - the rows after which flashback's summary waits for a key, -1 for no paging
 */
int
util_server_pager_rows (void)
{
  int test_rows = prm_get_integer_value (PRM_ID_FLASHBACK_WIN_SIZE);

  if (util_Sv_flashback.pager_rows < 0)
    {
      return -1;
    }
  /* if window size is set for test purpose, then use it */
  return test_rows > 0 ? test_rows : util_Sv_flashback.pager_rows > 0 ? util_Sv_flashback.pager_rows : INT_MAX;
}

/*
 * util_server_prompt () - ask the operator of the tool whose utility this thread is running
 *   return: NO_ERROR, ER_FAILED when there is no answer
 *   kind(in): a FILEIO_REMOTE_PROMPT_TYPE, or CAS_CSQL_PROMPT_KEY for one key
 *   response(out): NULL, or a buffer of FILEIO_MAX_USER_RESPONSE_SIZE bytes
 *
 * The arguments are fileio_request_user_response ()'s, which asks this way for a thin command tool.
 */
int
util_server_prompt (int kind, const char *prompt, char *response, const char *failure_prompt, int range_low,
		    int range_high, const char *secondary_prompt, int reprompt_value)
{
  const int ints[4] = { htonl (kind), htonl (range_low), htonl (range_high), htonl (reprompt_value) };
  const char *const strings[3] = { prompt, failure_prompt, secondary_prompt };
  char answer[CAS_CSQL_PROMPT_ANSWER_MAX + 1];
  std::string question ((const char *) ints, sizeof (ints));
  int i;

  if (kind == FILEIO_PROMPT_DISPLAY_ONLY)
    {
      fprintf (util_Sv_stdout, "%s", prompt);
      return NO_ERROR;
    }

  for (i = 0; i < 3; i++)
    {
      question.append (strings[i] != NULL ? strings[i] : "");
      question.push_back ('\0');
    }
  if (!csql_capture_ask (question.data (), (int) question.size (), answer, sizeof (answer)))
    {
      return ER_FAILED;
    }
  if (response != NULL)
    {
      size_t size = MIN (strlen (answer), (size_t) FILEIO_MAX_USER_RESPONSE_SIZE - 1);

      memcpy (response, answer, size);
      response[size] = '\0';
    }
  return NO_ERROR;
}

/*
 * HA thread groups. The log receiver and the log applier this server runs for an HA peer do what the copylogdb
 * and applylogdb processes did, each on a thread of the server, with the arguments cub_master keeps for the
 * group's entry and the error log file the process had.
 */

/*
 * util_ha_copylogdb () - the log receiver's thread: copylogdb ()'s loop
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
static int
util_ha_copylogdb (const char *db_host, const char *log_path, int mode, INT64 start_pageid)
{
  int error;
  int sleep_nsecs = 1;
  bool connected_once = false;

  if (start_pageid >= NULL_PAGEID)
    {
      /* a copy from a page a user asked for once: cub_master does not start it again */
      css_ha_group_no_restart ();
    }

  while (true)
    {
      /* copylogdb loaded its parameters again after every connection it retried; a value that is not one ends the
       * group as it ended the process: cub_master starts it again */
      struct util_ha_conf conf;
      if (util_ha_conf_begin (&conf, db_host, true) != NO_ERROR)
	{
	  return EXIT_FAILURE;
	}
      error = logwr_copy_log_file (db_host, log_path, mode, start_pageid);
      util_ha_conf_end (&conf);
      if (error == NO_ERROR || css_ha_group_stop_requested ())
	{
	  return EXIT_SUCCESS;
	}
      /* a path test decides whether the receiver's error is one it waits out (a choice the model leaves open) */
      if (!UNIT_TEST_CHOICE ("hagroup.retry", NULL, ER_IS_SERVER_DOWN_ERROR (error)
			     || error == ERR_CSS_TCP_CANNOT_CONNECT_TO_MASTER || error == ERR_CSS_TCP_CONNECT_TIMEDOUT))
	{
	  return EXIT_FAILURE;
	}

      /* the peer's server is not there: wait and connect again. sleep 1, 2, 4, 8, etc; don't wait for more than
       * 1/2 min. A stop request ends the wait. */
      if (css_ha_group_sleep (sleep_nsecs * 1000))
	{
	  return EXIT_SUCCESS;
	}
      connected_once = connected_once || error != ER_NET_CANT_CONNECT_SERVER;
      if (connected_once)
	{
	  sleep_nsecs *= 2;
	  if (sleep_nsecs > 30)
	    {
	      sleep_nsecs = 1;
	    }
	}
    }
}

struct util_ha_applylogdb_arg
{
  const char *database_name;
  const char *log_path;
  int max_mem_size;
  int ha_mode;			/* the files' */
};

/* the log applier's work as the client of its session */
static int
util_ha_applylogdb_client (void *arg)
{
  const struct util_ha_applylogdb_arg *a = (const struct util_ha_applylogdb_arg *) arg;
  int error;

  /* applylogdb should not fire trigger action */
  db_disable_trigger ();
  /* set lock timeout to infinite */
  db_set_lock_timeout (-1);

  /* a stop request interrupts the session's transaction, which may wait for a lock without a limit */
  css_ha_group_add_tran_index (tm_Tran_index);
  error = la_apply_log_file (a->database_name, a->log_path, a->max_mem_size, a->ha_mode);
  css_ha_group_remove_tran_index (tm_Tran_index);

  return error;
}

/*
 * util_ha_applylogdb_run () - one start of the log applier: what an applylogdb process did from its parameter load
 *   return: EXIT_SUCCESS/EXIT_FAILURE, or -1 to start again after a wait
 */
static int
util_ha_applylogdb_run (struct util_ha_applylogdb_arg *arg, const char *db_name)
{
  struct util_ha_conf conf;
  char *time_bound;
  int error, status;

  /* a value that is not one ends the group as it ended the process: cub_master starts it again */
  if (util_ha_conf_begin (&conf, arg->database_name, false) != NO_ERROR)
    {
      return EXIT_FAILURE;
    }
  arg->ha_mode = conf.ha_mode;
  time_bound = util_ha_conf_value (&conf, PRM_ID_HA_REPLICA_TIME_BOUND)->str;

  if (conf.ha_mode == HA_MODE_OFF)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYLOGDB, APPLYLOGDB_MSG_NOT_HA_MODE));
      status = EXIT_FAILURE;
    }
  else if (conf.ha_mode == HA_MODE_REPLICA && time_bound != NULL && util_str_to_time_since_epoch (time_bound) == 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "ha_replica_time_bound is not a time (the correct format: YYYY-MM-DD hh:mm:ss)");
      css_ha_group_no_restart ();
      status = EXIT_FAILURE;
    }
  else
    {
      error = cubconn::adoption::internal_session_run (DB_CLIENT_TYPE_LOG_APPLIER, UTIL_APPLYLOGDB, db_name,
						       util_ha_applylogdb_client, arg);
      if (error == NO_ERROR || css_ha_group_stop_requested ())
	{
	  status = EXIT_SUCCESS;
	}
      else if (!ER_IS_SERVER_DOWN_ERROR (error) && error != ERR_CSS_TCP_CANNOT_CONNECT_TO_MASTER
	       && error != ER_NET_SERVER_COMM_ERROR && error != ER_LC_PARTIALLY_FAILED_TO_FLUSH)
	{
	  status = EXIT_FAILURE;
	}
      else
	{
	  status = -1;
	}
    }

  util_ha_conf_end (&conf);
  return status;
}

/*
 * util_ha_applylogdb () - the log applier's thread: applylogdb ()'s loop
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 */
static int
util_ha_applylogdb (const char *database_name, const char *log_path, int max_mem_size)
{
  struct util_ha_applylogdb_arg arg = { database_name, log_path, max_mem_size, HA_MODE_OFF };
  char db_name[DB_MAX_IDENTIFIER_LENGTH + 1];
  char log_path_buf[PATH_MAX];
  const char *at;
  int status;
  int sleep_nsecs = 1;

  arg.log_path = realpath (log_path, log_path_buf);
  if (arg.log_path == NULL)
    {
      return EXIT_FAILURE;
    }

  /* the session is this server's: the host part of the name is the applier's own */
  at = strchr (database_name, '@');
  snprintf (db_name, sizeof (db_name), "%.*s", at != NULL ? (int) (at - database_name) : (int) strlen (database_name),
	    database_name);

  /* applylogdb loaded its parameters again after every connection it retried */
  while ((status = util_ha_applylogdb_run (&arg, db_name)) < 0)
    {
      /* sleep 1, 2, 4, 8, etc; don't wait for more than 10 sec. A stop request ends the wait. */
      if (css_ha_group_sleep (sleep_nsecs * 1000))
	{
	  return EXIT_SUCCESS;
	}
      if ((sleep_nsecs *= 2) > 10)
	{
	  sleep_nsecs = 1;
	}
    }
  return status;
}

/*
 * util_server_ha_group () - the thread of an HA thread group of this server
 *   return: EXIT_SUCCESS/EXIT_FAILURE
 *   type(in): HB_PTYPE_COPYLOGDB or HB_PTYPE_APPLYLOGDB
 *   args(in): the group's arguments: "cub_admin copylogdb -L <log path> -m <mode> [-S <page>] <db>@<host>",
 *             "cub_admin applylogdb -L <log path> [--max-mem-size=<megabytes>] <db>[@localhost]"
 */
int
util_server_ha_group (int type, const char *args)
{
  char buf[HB_MAX_SZ_PROC_ARGS];
  char er_msg_file[PATH_MAX];
  char *tok, *save, *path_copy;
  const char *command = NULL, *log_path = NULL, *database_name = NULL;
  char *mode_name = NULL;
  int mode = -1;
  int max_mem_size = 0;
  INT64 start_pageid = -2;
  int status = EXIT_FAILURE;
  int i;

  strncpy_bufsize (buf, args);
  for (i = 0, tok = strtok_r (buf, " \t\n", &save); tok != NULL; i++, tok = strtok_r (NULL, " \t\n", &save))
    {
      if (i == 1)
	{
	  command = tok;
	}
      else if (strcmp (tok, "-L") == 0)
	{
	  log_path = strtok_r (NULL, " \t\n", &save);
	}
      else if (strcmp (tok, "-m") == 0)
	{
	  mode_name = strtok_r (NULL, " \t\n", &save);
	}
      else if (strcmp (tok, "-S") == 0)
	{
	  tok = strtok_r (NULL, " \t\n", &save);
	  start_pageid = tok != NULL ? atoll (tok) : start_pageid;
	}
      else if (strncmp (tok, "--" APPLYLOG_MAX_MEM_SIZE_L "=", strlen ("--" APPLYLOG_MAX_MEM_SIZE_L "=")) == 0)
	{
	  max_mem_size = atoi (tok + strlen ("--" APPLYLOG_MAX_MEM_SIZE_L "="));
	}
      else if (i > 1 && tok[0] != '-')
	{
	  database_name = tok;
	}
    }
  if (command == NULL || log_path == NULL || database_name == NULL)
    {
      return EXIT_FAILURE;
    }
  if (mode_name == NULL)
    {
      mode = LOGWR_MODE_SYNC;
    }
  else if (copylogdb_keyword (&mode, &mode_name) != NO_ERROR && sscanf (mode_name, "%d", &mode) != 1)
    {
      mode = -1;
    }
  /* 'SEMISYNC' is treated as 'SYNC'. */
  mode = (mode == LOGWR_MODE_SEMISYNC) ? LOGWR_MODE_SYNC : mode;

  /* error message log file */
  if (type == HB_PTYPE_COPYLOGDB)
    {
      snprintf (er_msg_file, sizeof (er_msg_file), "%s_%s.err", database_name, command);
    }
  else
    {
      path_copy = strdup (log_path);
      snprintf (er_msg_file, sizeof (er_msg_file), "%s_%s_%s.err", database_name, command,
		path_copy != NULL ? basename (path_copy) : "");
      free (path_copy);
    }
  er_set_thread_msglog (er_msg_file);

  if (type == HB_PTYPE_COPYLOGDB)
    {
      if (mode >= LOGWR_MODE_ASYNC && mode <= LOGWR_MODE_SYNC)
	{
	  /* the copy log has the volume numbers of this server's own log */
	  fileio_set_thread_keeps_own_volumes (true);
	  status = util_ha_copylogdb (database_name, log_path, mode, start_pageid);
	  fileio_set_thread_keeps_own_volumes (false);
	}
    }
  else
    {
      status = util_ha_applylogdb (database_name, log_path, max_mem_size);
    }

  er_set_thread_msglog (NULL);

  return status;
}

/*
 * util_server_request () - run one request of a thin command tool's utility
 *   return: the status the tool gets (the utility's exit status, unless the utility has its own vocabulary);
 *           EXIT_FAILURE for a utility the server does not run
 *   name(in): the utility's name
 *   iv(in): CAS_CSQL_UTILITY_INT_ARGS integers, their meaning the utility's
 *   sv(in): CAS_CSQL_UTILITY_STR_ARGS strings, likewise
 *   out(in): the tool's output file or stdout
 *   std(in): the tool's stdout
 *   err(in): the tool's stderr
 *   log(in): the tool's utility log
 */
int
util_server_request (const char *name, const int *iv, const char *const *sv, FILE * out, FILE * std, FILE * err,
		     FILE * log)
{
  static const struct
  {
    const char *name;
    int (*run) (const char *name, const int *iv, const char *const *sv);
  } utilities[] =
  {
    {
    UTIL_OPTION_SPACEDB, util_sv_spacedb},
    {
    UTIL_OPTION_ACLDB, util_sv_acldb},
    {
    UTIL_OPTION_LOCKDB, util_sv_lockdb},
    {
    UTIL_OPTION_TRANLIST, util_sv_tranlist},
    {
    UTIL_OPTION_KILLTRAN, util_sv_killtran},
    {
    UTIL_OPTION_PLANDUMP, util_sv_plandump},
    {
    UTIL_OPTION_PARAMDUMP, util_sv_paramdump},
    {
    UTIL_OPTION_STATDUMP, util_sv_statdump},
    {
    UTIL_OPTION_CHANGEMODE, util_sv_changemode},
    {
    UTIL_OPTION_RKCHECK, util_sv_rkcheck},
    {
    UTIL_OPTION_APPLYINFO, util_sv_applyinfo},
    {
    UTIL_OPTION_MEMMON, util_sv_memmon},
    {
    UTIL_OPTION_BACKUPDB, util_sv_backupdb},
    {
    UTIL_OPTION_ADDVOLDB, util_sv_addvoldb},
    {
    UTIL_OPTION_CHECKDB, util_sv_checkdb},
    {
    UTIL_OPTION_VACUUMDB, util_sv_vacuumdb},
    {
    UTIL_OPTION_CLEANFILEDB, util_sv_cleanfiledb},
    {
    UTIL_OPTION_TDE, util_sv_tde},
    {
    UTIL_OPTION_FLASHBACK, util_sv_flashback},
    {
    UTIL_OPTION_CHECKSUMDB, util_sv_checksumdb},
    {
    UTIL_OPTION_COMPACTDB, util_sv_compactdb},
    {
    UTIL_OPTION_LOADDB, util_sv_loaddb},
    {
    UTIL_OPTION_UNLOADDB, util_sv_unloaddb}
  };
  int status = EXIT_FAILURE;
  size_t i;

  util_Sv_out = out;
  util_Sv_stdout = std;
  util_Sv_err = err;
  util_Sv_log = log;
  for (i = 0; i < DIM (utilities); i++)
    {
      if (strcmp (name, utilities[i].name) == 0)
	{
	  status = utilities[i].run (name, iv, sv);
	  break;
	}
    }
  util_Sv_out = util_Sv_stdout = util_Sv_err = util_Sv_log = NULL;
  util_server_set_tool (-1, NULL);

  return status;
}

/*
 * util_server_session_end () - the session of a thin command tool ends: free what its utility kept between requests
 */
void
util_server_session_end (void)
{
  util_sv_killtran_forget ();
  util_sv_flashback_forget ();
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* how much the calling thread printed into the text of its own console (util_server_thread_console); -1 when it has
 * none */
long
bridge_util_server_thread_console_size (void)
{
  return util_Sv_err != NULL ? ftell (util_Sv_err) : -1;
}

/* does a tde utility hold the key file? */
bool
bridge_util_sv_tde_held (void)
{
  if (pthread_mutex_trylock (&util_Sv_tde_mutex) != 0)
    {
      return true;
    }
  pthread_mutex_unlock (&util_Sv_tde_mutex);
  return false;
}

/* what a flashback summary request of the calling session keeps before it claims the server's session */
void
bridge_util_sv_flashback_keep (const char *tables)
{
  util_sv_flashback_forget ();
  util_Sv_flashback.tables = util_sv_split_names (tables);
}
#endif /* CUBRID_UNIT_TEST_ENABLED */
#endif /* SERVER_MODE */
