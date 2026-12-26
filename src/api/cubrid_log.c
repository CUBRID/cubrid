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
 * cubrid_log.c -
 */

#ident "$Id$"

#if defined(CS_MODE)

#if defined(WINDOWS)
#include <winsock2.h>
#include <windows.h>
#else /* WINDOWS */
#include <arpa/inet.h>
#endif /* WINDOWS */

#if defined(WINDOWS)
#include <io.h>
#else /* WINDOWS */
#include <unistd.h>
#endif /* WINDOWS */

#include <assert.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/stat.h>

#include "authenticate.h"
#include "client_support.h"
#include "authenticate_password.hpp"
#include "crypt_opfunc.h"
#include "connection_cl.h"
#include "connection_list_cl.h"
#include "cubrid_log.h"
#include "error_code.h"
#include "log_lsa.hpp"
#include "network.h"
#include "object_representation.h"
#include "dbi.h"
#include "dbtype_def.h"
#include "porting.h"
#include "internal_lob_unit.hpp"

#if defined(WINDOWS)
#include "wintcp.h"
#endif

void cubrid_log_tracelog (const char *filename, const int line_no, const char *function, bool is_error, int error,
			  const char *fmt, ...) __attribute__ ((format (printf, 6, 7)));
#define CUBRID_LOG_WRITE_TRACELOG(msg, ...) \
  do\
    {\
      if (msg) \
        { \
          cubrid_log_tracelog (__FILE__, __LINE__, __func__, false, 0, msg, ##__VA_ARGS__); \
        } \
    }\
  while(0)

#define CUBRID_LOG_ERROR_HANDLING(e, msg, ...) \
  do\
    {\
      (err_code) = (e); \
      if (msg) \
        { \
          cubrid_log_tracelog (__FILE__, __LINE__, __func__, true, e, msg, ##__VA_ARGS__); \
        } \
      goto cubrid_log_error; \
    }\
  while(0)

#ifndef S_ISDIR
#define S_ISDIR(mode)  (((mode) & S_IFMT) == S_IFDIR)
#endif

typedef enum
{
  CUBRID_LOG_STAGE_CONFIGURATION,
  CUBRID_LOG_STAGE_PREPARATION,
  CUBRID_LOG_STAGE_EXTRACTION,
  CUBRID_LOG_STAGE_FINALIZATION
} CUBRID_LOG_STAGE;

typedef enum
{
  DATA_ITEM_TYPE_DDL = 0,
  DATA_ITEM_TYPE_DML,
  DATA_ITEM_TYPE_DCL,
  DATA_ITEM_TYPE_TIMER,
  DATA_ITEM_TYPE_LOB_PIECE	/* bytes of an Internal LOB value a DML item before it names; never handed out */
} DATA_ITEM_TYPE;

CUBRID_LOG_STAGE g_stage = CUBRID_LOG_STAGE_CONFIGURATION;

CSS_CONN_ENTRY *g_conn_entry;

int g_connection_timeout = 300;	/* min/max: -1/360 (sec) */
int g_extraction_timeout = 300;	/* min/max: -1/360 (sec) */
int g_max_log_item = 512;	/* min/max: 1/1024 */
bool g_all_in_cond = false;
bool g_partial_rollback = false;

uint64_t *g_extraction_table;
int g_extraction_table_count = 0;

char **g_extraction_user;
int g_extraction_user_count = 0;

char g_dbname[CUBRID_LOG_MAX_DBNAME_LEN + 1] = "";

/* Authenticated db user, sent so the server can enforce DBA on the identity-less CDC channel. */
char g_db_user[DB_MAX_USER_LENGTH + 1] = "";

FILE *g_trace_log = NULL;
char g_trace_log_base[PATH_MAX + 1] = ".";
char g_trace_log_path[PATH_MAX + 1] = "";
char g_trace_log_path_old[PATH_MAX + 1] = "";
int g_trace_log_level = 0;
int g_num_trace_log = 0;
int64_t g_trace_log_filesize = 10 * 1024 * 1024;	/* 10 MB */

LOG_LSA g_next_lsa = LSA_INITIALIZER;

char *g_log_infos = NULL;
int g_log_infos_size = 0;

CUBRID_LOG_ITEM *g_log_items = NULL;
int g_log_items_count = 0;
/* cubrid_log_get_item_position: g_log_item_positions[i] is the one of g_log_items[i] */
uint64_t *g_log_item_positions = NULL;
static int g_log_items_capacity = 0;

/* An Internal LOB value a DML item names (CDC_PACK_LOB), put together from the CDC_LOB_PIECE items after the item:
 * the server sends a value of any size in pieces, and the item hands it out whole. */
typedef struct cubrid_log_lob_value CUBRID_LOG_LOB_VALUE;
struct cubrid_log_lob_value
{
  char *data;			/* the column data, NUL-terminated: CLOB text, BLOB as X'..' like a bit string */
  uint64_t length;		/* bytes of data without the NUL */
  uint64_t plain_length;	/* bytes of the value */
  uint64_t plain_received;
  int64_t bit_length;		/* BLOB: its length in bits; -1 for CLOB */
  bool done;
};

/* the LOB values the items of the current extraction name, in the order their pieces come */
static CUBRID_LOG_LOB_VALUE *g_lob_values = NULL;
static int g_lob_value_count = 0;
static int g_lob_value_capacity = 0;
static int g_lob_value_next = 0;	/* the first one still waiting for bytes */
static char *g_lob_plain = NULL;	/* a decoded unit */
static int g_lob_plain_size = 0;

/* the replies of the current extraction its items point into, but the one in g_log_infos */
static char **g_kept_log_infos = NULL;
static int g_kept_log_infos_count = 0;
static int g_kept_log_infos_capacity = 0;

/* cubrid_log_make_log_item () returns it for a CDC_LOB_PIECE item, which is no item of the list */
#define CUBRID_LOG_LOB_PIECE_TAKEN 100

/* extra time to wait for the server's answer to an extraction request beyond the server's own wait */
#define CUBRID_LOG_EXTRACTION_REPLY_MARGIN_MSEC 1000

/* how long to wait for the answer to NET_SERVER_CDC_GET_LOGINFO_METADATA: the server sleeps at least one second and
 * then up to g_extraction_timeout seconds before it answers ER_CDC_EXTRACTION_TIMEOUT */
static int
cubrid_log_extraction_reply_wait_msec (void)
{
  if (g_extraction_timeout < 0)
    {
      return -1;		/* no limit */
    }

  return (g_extraction_timeout > 1 ? g_extraction_timeout : 1) * 1000 + CUBRID_LOG_EXTRACTION_REPLY_MARGIN_MSEC;
}

const char *
data_item_type_to_string (int data_item_type)
{
  switch (data_item_type)
    {
    case 0:
      return "DDL";
    case 1:
      return "DML";
    case 2:
      return "DCL";
    case 3:
      return "TIMER";
    default:
      assert (0);
      return "";
    }
}

/*
 * cubrid_log_set_connection_timeout () -
 *   return:
 *   timeout(in):
 */
int
cubrid_log_set_connection_timeout (int timeout)
{
  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if (timeout < 0 || timeout > 360)
    {
      return CUBRID_LOG_INVALID_CONNECTION_TIMEOUT;
    }

  g_connection_timeout = timeout;

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_set_extraction_timeout () -
 *   return:
 *   timeout(in):
 */
int
cubrid_log_set_extraction_timeout (int timeout)
{
  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if (timeout < 0 || timeout > 360)
    {
      return CUBRID_LOG_INVALID_EXTRACTION_TIMEOUT;
    }

  g_extraction_timeout = timeout;

  return CUBRID_LOG_SUCCESS;
}

static void
cubrid_log_reset_tracelog ()
{
  if (g_trace_log != NULL)
    {
      fflush (g_trace_log);
      fclose (g_trace_log);
      g_trace_log = NULL;
    }

  memset (g_trace_log_base, 0, sizeof (g_trace_log_base));
  memset (g_trace_log_path, 0, sizeof (g_trace_log_path));
  memset (g_trace_log_path_old, 0, sizeof (g_trace_log_path_old));
  memset (g_dbname, 0, sizeof (g_dbname));

  strcpy (g_trace_log_base, ".");
  g_num_trace_log = 0;
  g_trace_log_level = 0;
  g_trace_log_filesize = 10 * 1024 * 1024;
}

static int
cubrid_log_make_new_tracelog ()
{
  time_t er_time;
  struct tm er_tm;
  struct tm *er_tm_p = &er_tm;
  struct timeval tv;

  int len = 0;

  char curr_time[14];

  if (g_dbname[0] == '\0')
    {
      return -1;
    }

  er_time = time (NULL);

  er_tm_p = localtime_r (&er_time, &er_tm);
  if (er_tm_p == NULL)
    {
      strcpy (curr_time, "00000000_0000");
    }
  else
    {
      strftime (curr_time, sizeof (curr_time), "%Y%m%d_%H%M", er_tm_p);
    }

  if (g_trace_log != NULL)
    {
      fclose (g_trace_log);
      g_trace_log = NULL;
    }

  if (g_num_trace_log == 2)
    {
      if (remove (g_trace_log_path_old) != 0)
	{
	  return -1;
	}
      memcpy (g_trace_log_path_old, g_trace_log_path, PATH_MAX + 1);
    }
  else
    {
      if (g_num_trace_log != 0)
	{
	  memcpy (g_trace_log_path_old, g_trace_log_path, PATH_MAX + 1);
	}
    }

  len = (int) (strlen (g_trace_log_base) + strlen (g_dbname) + strlen (curr_time)) + 17;
  if (len > PATH_MAX)
    {
      return -1;
    }

  if (snprintf (g_trace_log_path, sizeof (g_trace_log_path), "%s%c%s_cubridlog_%s.err",
		g_trace_log_base, PATH_SEPARATOR, g_dbname, curr_time) >= (int) sizeof (g_trace_log_path))
    {
      assert_release (false);
      g_trace_log_path[sizeof (g_trace_log_path) - 1] = '\0';
    }

  g_trace_log = fopen (g_trace_log_path, "a+");
  if (g_trace_log == NULL)
    {
      return -1;
    }

  if (g_num_trace_log < 2)
    {
      g_num_trace_log++;
    }

  assert (g_num_trace_log <= 2);

  return CUBRID_LOG_SUCCESS;
}

static int
cubrid_log_check_tracelog ()
{
  int64_t curr_size = 0;

  if (g_trace_log == NULL)
    {
      return cubrid_log_make_new_tracelog ();
    }
  else
    {
      curr_size = ftell (g_trace_log);
      if (curr_size >= g_trace_log_filesize)
	{
	  return cubrid_log_make_new_tracelog ();
	}
    }

  return CUBRID_LOG_SUCCESS;
}

static int
cubrid_log_check_tracelog_path (char *path)
{
  struct stat statbuf;

  if (access (path, F_OK) == 0)
    {
      /* Check if it is directory */
      stat (path, &statbuf);
      if (!S_ISDIR (statbuf.st_mode))
	{
	  return CUBRID_LOG_INVALID_PATH;
	}

      /* Directory exists */
      if (access (path, W_OK) < 0)
	{
	  /* Write permission */
	  return CUBRID_LOG_NO_FILE_PERMISSION;
	}
    }
  else
    {
      /* Directory not exist, then make directory */
      if (mkdir (path, 0777) < 0)
	{
	  return CUBRID_LOG_NO_FILE_PERMISSION;
	}
    }

  return CUBRID_LOG_SUCCESS;
}

void
cubrid_log_tracelog (const char *filename, const int line_no, const char *function, bool is_error, int error,
		     const char *fmt, ...)
{
  time_t er_time;
  struct tm er_tm;
  struct tm *er_tm_p = &er_tm;
  struct timeval tv;
  char curr_time[256];

  va_list arg_ptr;

  if (cubrid_log_check_tracelog () != CUBRID_LOG_SUCCESS)
    {
      return;
    }

  er_time = time (NULL);

  er_tm_p = localtime_r (&er_time, &er_tm);
  if (er_tm_p == NULL)
    {
      strcpy (curr_time, "00/00/00 00:00:00.000");
    }
  else
    {
      size_t len;

      gettimeofday (&tv, NULL);
      len = strftime (curr_time, sizeof (curr_time), "%m/%d/%y %H:%M:%S", er_tm_p);
      snprintf (curr_time + len, sizeof (curr_time) - len, ".%03ld", tv.tv_usec / 1000);
    }

  if (!is_error)
    {
      fprintf (g_trace_log, "[%s][FILE:%s][LINE:%d][FUNC:%s]\n", curr_time, filename, line_no, function);
    }
  else
    {
      fprintf (g_trace_log, "[%s][FILE:%s][LINE:%d][FUNC:%s][ERROR:%d]\n", curr_time, filename, line_no, function,
	       error);
    }

  va_start (arg_ptr, fmt);
  vfprintf (g_trace_log, fmt, arg_ptr);
  va_end (arg_ptr);
}

/*
 * cubrid_log_set_tracelog () -
 *   return:
 *   path(in):
 *   level(in):
 *   filesize(in):
 */
int
cubrid_log_set_tracelog (char *path, int level, int filesize)
{
  int err_code;

  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if (path == NULL || strlen (path) > PATH_MAX)
    {
      return CUBRID_LOG_INVALID_PATH;
    }
  else
    {
      if ((err_code = cubrid_log_check_tracelog_path (path)) != CUBRID_LOG_SUCCESS)
	{
	  return err_code;
	}
    }

  if (level < 0 || level > 1)
    {
      return CUBRID_LOG_INVALID_LEVEL;
    }

  if (filesize < 8 || filesize > 512)
    {
      if (filesize == -1)
	{
	  filesize = 10;
	}
      else
	{
	  return CUBRID_LOG_INVALID_FILESIZE;
	}
    }

  snprintf (g_trace_log_base, sizeof (g_trace_log_base), "%s", path);
  g_trace_log_level = level;
  g_trace_log_filesize = filesize * 1024 * 1024;

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_set_max_log_item () -
 *   return:
 *   max_log_item(in):
 */
int
cubrid_log_set_max_log_item (int max_log_item)
{
  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if (max_log_item < 1 || max_log_item > 1024)
    {
      return CUBRID_LOG_INVALID_MAX_LOG_ITEM;
    }

  g_max_log_item = max_log_item;

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_set_all_in_cond () -
 *   return:
 *   retrieve_all(in):
 */
int
cubrid_log_set_all_in_cond (int retrieve_all)
{
  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if (retrieve_all < 0 || retrieve_all > 1)
    {
      return CUBRID_LOG_INVALID_RETRIEVE_ALL;
    }

  g_all_in_cond = retrieve_all;

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_set_partial_rollback () - ask for the position of each item and the partial rollbacks of the transactions
 *   return:
 *   notify(in): 1 to ask, 0 not to
 *
 * NOTE: A server that can not tell them refuses the connection (CUBRID_LOG_UNSUPPORTED_PARTIAL_ROLLBACK), since
 *       without them the items a statement error or a ROLLBACK TO SAVEPOINT undid look committed.
 */
int
cubrid_log_set_partial_rollback (int notify)
{
  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if (notify < 0 || notify > 1)
    {
      return CUBRID_LOG_INVALID_PARTIAL_ROLLBACK;
    }

  g_partial_rollback = notify;

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_set_extraction_table () -
 *   return:
 *   classoid_arr(in):
 *   arr_size(in):
 */
int
cubrid_log_set_extraction_table (uint64_t * classoid_arr, int arr_size)
{
  uint64_t *new_extraction_table = NULL;

  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if ((classoid_arr == NULL && arr_size != 0) || (classoid_arr != NULL && arr_size == 0))
    {
      return CUBRID_LOG_INVALID_CLASSOID_ARR_SIZE;
    }

  if (arr_size > 0)
    {
      new_extraction_table = (uint64_t *) malloc (sizeof (uint64_t) * arr_size);
      if (new_extraction_table == NULL)
	{
	  return CUBRID_LOG_FAILED_MALLOC;
	}

      memcpy (new_extraction_table, classoid_arr, arr_size * sizeof (uint64_t));
    }

  free_and_init (g_extraction_table);
  g_extraction_table = new_extraction_table;
  g_extraction_table_count = arr_size;

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_set_extraction_user () -
 *   return:
 *   user_arr(in):
 *   arr_size(in):
 */
int
cubrid_log_set_extraction_user (char **user_arr, int arr_size)
{
  int i, j;
  char **new_extraction_user = NULL;

  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if ((user_arr == NULL && arr_size != 0) || (user_arr != NULL && arr_size == 0))
    {
      return CUBRID_LOG_INVALID_USER_ARR_SIZE;
    }

  for (i = 0; i < arr_size; i++)
    {
      if (user_arr[i] == NULL)
	{
	  return CUBRID_LOG_INVALID_USER;
	}
    }

  if (arr_size > 0)
    {
      new_extraction_user = (char **) malloc (sizeof (char *) * arr_size);
      if (new_extraction_user == NULL)
	{
	  return CUBRID_LOG_FAILED_MALLOC;
	}

      for (i = 0; i < arr_size; i++)
	{
	  new_extraction_user[i] = strdup (user_arr[i]);
	  if (new_extraction_user[i] == NULL)
	    {
	      for (j = 0; j < i; j++)
		{
		  free_and_init (new_extraction_user[j]);
		}
	      free_and_init (new_extraction_user);
	      return CUBRID_LOG_FAILED_MALLOC;
	    }
	}
    }

  if (g_extraction_user != NULL)
    {
      for (i = 0; i < g_extraction_user_count; i++)
	{
	  free_and_init (g_extraction_user[i]);
	}
      free_and_init (g_extraction_user);
    }

  g_extraction_user = new_extraction_user;
  g_extraction_user_count = arr_size;

  return CUBRID_LOG_SUCCESS;
}

static int
cubrid_log_connect_server_internal (char *host, int port, char *dbname)
{
  unsigned short rid = 0;

  char *recv_data = NULL;
  int recv_data_size;

  int reason;

  CSS_QUEUE_ENTRY *queue_entry;
  int err_code;

#if defined (WINDOWS)
  if (css_windows_startup () < 0)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "Failed to startup Windows socket\n");
    }
#endif

  g_conn_entry = __gv_cvar.css_make_conn (INVALID_SOCKET);
  if (g_conn_entry == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "Failed to make css_conn_entry to connect to the server\n");
    }

  if (__gv_cvar.css_connect_to_log_server (host, g_conn_entry, dbname, port, g_connection_timeout, &rid) == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Failed to connect to the server. host (%s), dbname (%s), port (%d), timeout (%d sec)\n",
				 host, dbname, port, g_connection_timeout);
    }

  if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size, g_connection_timeout * 1000) !=
      NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "Failed to receive data from server. (timeout : %d sec)\n",
				 g_connection_timeout);
    }

  if (recv_data == NULL || recv_data_size != sizeof (int))
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Failed to receive data from server. recv_data is %s, "
				 "recv_data_size : %d (should be %llu)\n",
				 recv_data ? "not null" : "null", recv_data_size, (unsigned long long) sizeof (int));
    }

  reason = ntohl (*(int *) recv_data);

  free_and_init (recv_data);

#if defined (WINDOWS)
  if (reason == SERVER_CONNECTED_NEW)
    {
      if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size, g_connection_timeout * 1000) !=
	  NO_ERRORS)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				     "Failed to receive the server port id from the master.\n");
	}

      if (recv_data != NULL)
	{
	  assert (recv_data_size == sizeof (int));

	  int port_id = ntohl (*((int *) recv_data));

	  __gv_cvar.css_close_conn (g_conn_entry);

	  g_conn_entry = __gv_cvar.css_server_connect_part_two (host, g_conn_entry, port_id, &rid,
								DB_CLIENT_TYPE_UNKNOWN);
	  if (g_conn_entry == NULL)
	    {
	      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
					 "Failed to connect to the server with new port id (%d)\n", port_id);
	    }

	  free_and_init (recv_data);
	}
      else
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				     "Failed to get server port id (recv_data = %s , recv_data_size = %d) \n",
				     recv_data, recv_data_size);
	}
    }
  else
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "Failed to connect to the server (reason : %d) \n", reason);
    }
#else
  if (reason != SERVER_CONNECTED)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "Failed to connect to the server (reason : %d) \n", reason);
    }
#endif

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  if (recv_data != NULL)
    {
      free_and_init (recv_data);
    }

  if (g_conn_entry != NULL)
    {
      __gv_cvar.css_queue_find_and_remove_header_entry_ptr (g_conn_entry, rid);

      __gv_cvar.css_free_conn (g_conn_entry);
      g_conn_entry = NULL;
    }

#if defined (WINDOWS)
  (void) css_windows_shutdown ();
#endif

  return err_code;
}

static int
cubrid_log_send_configurations (void)
{
  unsigned short rid = 0;

  char *a_request;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *request, *ptr;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int request_size, i;
  int reply_size = OR_ALIGNED_BUF_SIZE (a_reply), reply_code;
  int capabilities = CDC_CLIENT_LOB_IN_PIECES, granted = 0;

  char *recv_data = NULL;
  int recv_data_size;

  CSS_QUEUE_ENTRY *queue_entry;
  int err_code;

  request_size = OR_INT_SIZE * 5;
  request_size += or_packed_string_length (g_db_user, NULL);

  for (i = 0; i < g_extraction_user_count; i++)
    {
      request_size += or_packed_string_length (g_extraction_user[i], NULL);
    }

  request_size += (OR_BIGINT_SIZE * g_extraction_table_count);
  request_size += OR_INT_SIZE;	/* what this library can do */

  if (g_partial_rollback)
    {
      capabilities |= CDC_CLIENT_PARTIAL_ROLLBACK;
    }

  a_request = (char *) malloc (request_size + MAX_ALIGNMENT);
  if (a_request == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC, "Failed to malloc for request. (size : %llu)\n",
				 (unsigned long long) (request_size + MAX_ALIGNMENT));
    }

  request = PTR_ALIGN (a_request, MAX_ALIGNMENT);

  ptr = or_pack_string (request, g_db_user);
  ptr = or_pack_int (ptr, g_max_log_item);
  ptr = or_pack_int (ptr, g_extraction_timeout);
  ptr = or_pack_int (ptr, g_all_in_cond);
  ptr = or_pack_int (ptr, g_extraction_user_count);

  for (i = 0; i < g_extraction_user_count; i++)
    {
      ptr = or_pack_string (ptr, g_extraction_user[i]);
    }

  ptr = or_pack_int (ptr, g_extraction_table_count);

  for (i = 0; i < g_extraction_table_count; i++)
    {
      ptr = or_pack_int64 (ptr, (INT64) g_extraction_table[i]);
    }

  /* this library always puts an Internal LOB value together from the pieces the server sends it in */
  ptr = or_pack_int (ptr, capabilities);

  request_size = (int) (ptr - request);

  if (__gv_cvar.css_send_request_with_data_buffer_with_padding
      (g_conn_entry, NET_SERVER_CDC_START_SESSION, &rid, request, request_size, reply, reply_size) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Request(NET_SERVER_CDC_START_SESSION) failed. request size (%d), reply_sze (%d)\n",
				 request_size, reply_size);
    }

  if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size, g_connection_timeout * 1000) !=
      NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "receive data from the request(NET_SERVER_CDC_START_SESSION) failed. (timeout : %d sec)\n",
				 g_connection_timeout);
    }

  /* the error code, and what the server granted if we asked for the partial rollbacks and it can tell them */
  if (recv_data == NULL
      || !(recv_data_size == OR_INT_SIZE || (g_partial_rollback && recv_data_size == OR_INT_SIZE * 2)))
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "recv_data is %s, receive data size : %d (should be %llu)\n",
				 recv_data ? "not null" : "null", recv_data_size, (unsigned long long) sizeof (int));
    }

  ptr = or_unpack_int (recv_data, &reply_code);
  if (recv_data_size == OR_INT_SIZE * 2)
    {
      or_unpack_int (ptr, &granted);
    }

  if (reply_code == ER_CDC_NOT_AVAILABLE)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_UNAVAILABLE_CDC_SERVER,
				 "Failed to connect to the server. Please check 'supplemental_log' parameter\n");
    }
  else if (reply_code != NO_ERROR)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Failed to connect to the server. reply code from server is %d\n", reply_code);
    }

  if (g_partial_rollback && (granted & CDC_CLIENT_PARTIAL_ROLLBACK) == 0)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_UNSUPPORTED_PARTIAL_ROLLBACK,
				 "The server can not tell the partial rollbacks (granted %d)\n", granted);
    }

  free_and_init (a_request);

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  if (recv_data != NULL && recv_data != reply)
    {
      free_and_init (recv_data);
    }

  __gv_cvar.css_queue_find_and_remove_header_entry_ptr (g_conn_entry, rid);

  if (a_request != NULL)
    {
      free_and_init (a_request);
    }

  return err_code;
}

/* er_errid () is overwritten with ER_BO_CONNECT_FAILED at the end of every connect failure path
 * (boot_client_initialize_css), so the cause of a db_restart () failure must be taken from its
 * return value. The CUBRID_LOG_FAILED_CONNECT set mirrors the codes that boot_client_initialize_css
 * classifies as connect errors. Unmapped errors keep CUBRID_LOG_FAILED_LOGIN so that authentication
 * failures (e.g. ER_AU_INVALID_PASSWORD) are reported as before. */
static int
cubrid_log_map_connect_error (int error)
{
  switch (error)
    {
    case ERR_CSS_TCP_HOST_NAME_ERROR:
      return CUBRID_LOG_INVALID_HOST;
    case ER_BO_UNKNOWN_DATABASE:
      return CUBRID_LOG_INVALID_DBNAME;
    case ER_NET_SERVER_HAND_SHAKE:
    case ER_NET_HS_UNKNOWN_SERVER_REL:
    case ER_NET_DIFFERENT_RELEASE:
    case ER_NET_NO_SERVER_HOST:
    case ER_NET_CANT_CONNECT_SERVER:
    case ER_NET_NO_MASTER:
    case ER_NET_SERVER_CRASHED:
    case ER_BO_CONNECT_FAILED:
    case ERR_CSS_TCP_CANNOT_CONNECT_TO_MASTER:
    case ERR_CSS_TCP_CONNECT_TIMEDOUT:
    case ERR_CSS_ERROR_FROM_SERVER:
    case ER_CSS_CLIENTS_EXCEEDED:
      return CUBRID_LOG_FAILED_CONNECT;
    default:
      return CUBRID_LOG_FAILED_LOGIN;
    }
}

static int
cubrid_log_db_login (char *hostname, char *dbname, char *username, char *password)
{
  MOP user;
  char dbname_at_hostname[CUB_MAXHOSTNAMELEN + CUBRID_LOG_MAX_DBNAME_LEN + 2] = { '\0', };
  int restart_error, err_code;

  snprintf (dbname_at_hostname, sizeof (dbname_at_hostname), "%s@%s", dbname, hostname);

  if (au_login (username, password, true) != NO_ERROR)
    {
      cubrid_log_tracelog (__FILE__, __LINE__, __func__, true, CUBRID_LOG_FAILED_LOGIN, "Failed to login\n");
      goto error;
    }

  restart_error = db_restart ("cubrid_log_api", 0, dbname_at_hostname);
  if (restart_error != NO_ERROR)
    {
      err_code = cubrid_log_map_connect_error (restart_error);
      cubrid_log_tracelog (__FILE__, __LINE__, __func__, true, err_code,
			   "db_restart failed to connect to %s (error = %d)\n", dbname_at_hostname, restart_error);
      return err_code;
    }

  user = au_find_user (username);
  if (user == NULL)
    {
      cubrid_log_tracelog (__FILE__, __LINE__, __func__, true, CUBRID_LOG_FAILED_LOGIN, "can not find user %s\n",
			   username);
      goto error;
    }

  if (!au_is_dba_group_member (user))
    {
      cubrid_log_tracelog (__FILE__, __LINE__, __func__, true, CUBRID_LOG_FAILED_LOGIN,
			   "DBA authorization failed. %s is not a member of DBA group\n", username);
      goto error;
    }

  /* remember the account so cubrid_log_authenticate () can prove it to the server
   * once the CDC channel is open */
  strncpy (g_db_user, username, DB_MAX_USER_LENGTH);
  g_db_user[DB_MAX_USER_LENGTH] = '\0';

  db_shutdown ();

  return CUBRID_LOG_SUCCESS;

error:

  db_shutdown ();

  return CUBRID_LOG_FAILED_LOGIN;
}

/* what the server sent for a challenge; returned as is with the answer */
typedef struct cubrid_log_challenge CUBRID_LOG_CHALLENGE;
struct cubrid_log_challenge
{
  int scheme;			/* form the stored password is kept in */
  char nonce[CSS_CDC_AUTH_NONCE_SIZE];
  INT64 issued_at;
  char tag[CSS_CDC_AUTH_RESPONSE_SIZE];	/* the server's signature over the challenge */
};

/*
 * cubrid_log_copy_reply_string () - copy one length-prefixed string out of a
 *   server reply, checking the prefix against the received size first so a
 *   short or corrupt reply cannot be read past its end.
 *   return: the position after the string, or NULL if it is malformed
 *   out_len (in): exact length the string must have
 */
static char *
cubrid_log_copy_reply_string (char *ptr, char *recv_data, int recv_data_size, char *out, int out_len)
{
  int declared_len;
  char *after_len, *str = NULL;

  if (recv_data_size - (int) (ptr - recv_data) < OR_INT_SIZE)
    {
      return NULL;
    }

  after_len = or_unpack_int (ptr, &declared_len);
  if (declared_len < 0 || declared_len > (recv_data_size - (int) (after_len - recv_data))
      || memchr (after_len, '\0', declared_len) == NULL)
    {
      return NULL;
    }

  ptr = or_unpack_string_nocopy (ptr, &str);
  if (str == NULL || (int) strlen (str) != out_len)
    {
      return NULL;
    }

  memcpy (out, str, out_len + 1);
  return ptr;
}

/*
 * cubrid_log_request_challenge () - ask the server for a one-time challenge.
 *   return: CUBRID_LOG_SUCCESS, or a CUBRID_LOG_* error code.
 *   timeout(in)    : how long to wait for the reply, in milliseconds
 *   challenge(out) : scheme, nonce, issue time and the server's tag
 */
static int
cubrid_log_request_challenge (int timeout, CUBRID_LOG_CHALLENGE * challenge)
{
  unsigned short rid = 0;

  char *a_request = NULL;
  char *request, *ptr;
  int request_size;

  OR_ALIGNED_BUF (OR_INT_SIZE * 4 + OR_BIGINT_SIZE + CSS_CDC_AUTH_NONCE_SIZE + CSS_CDC_AUTH_RESPONSE_SIZE +
		  2 * MAX_ALIGNMENT) a_challenge_reply;
  char *challenge_reply = OR_ALIGNED_BUF_START (a_challenge_reply);

  char *recv_data = NULL;
  int recv_data_size;
  int reply_code;

  int err_code;

  request_size = or_packed_string_length (g_db_user, NULL);

  a_request = (char *) malloc (request_size + MAX_ALIGNMENT);
  if (a_request == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC, "Failed to malloc for request. (size : %llu)\n",
				 (unsigned long long) (request_size + MAX_ALIGNMENT));
    }

  request = PTR_ALIGN (a_request, MAX_ALIGNMENT);
  ptr = or_pack_string (request, g_db_user);
  request_size = (int) (ptr - request);

  if (__gv_cvar.css_send_request_with_data_buffer_with_padding
      (g_conn_entry, NET_SERVER_CDC_AUTH_CHALLENGE, &rid, request, request_size, challenge_reply,
       OR_ALIGNED_BUF_SIZE (a_challenge_reply)) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Request(NET_SERVER_CDC_AUTH_CHALLENGE) failed. request size (%d)\n", request_size);
    }

  if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size, timeout) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN,
				 "receive data from the request(NET_SERVER_CDC_AUTH_CHALLENGE) failed. The server may "
				 "predate CDC channel authentication. (timeout : %d sec)\n", timeout / 1000);
    }

  if (recv_data == NULL || recv_data_size < OR_INT_SIZE * 3)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN, "recv_data is %s, receive data size : %d\n",
				 recv_data ? "not null" : "null", recv_data_size);
    }

  ptr = or_unpack_int (recv_data, &reply_code);
  if (reply_code != NO_ERROR)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN, "reply code from server is %d\n", reply_code);
    }

  /* reply: code | scheme | nonce | issued_at | tag */
  ptr = or_unpack_int (ptr, &challenge->scheme);
  ptr = cubrid_log_copy_reply_string (ptr, recv_data, recv_data_size, challenge->nonce, CSS_CDC_AUTH_NONCE_SIZE - 1);
  if (ptr == NULL || recv_data_size - (int) (PTR_ALIGN (ptr, MAX_ALIGNMENT) - recv_data) < OR_BIGINT_SIZE)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN, "Server sent a malformed authentication challenge\n");
    }
  ptr = or_unpack_int64 (ptr, &challenge->issued_at);
  if (cubrid_log_copy_reply_string (ptr, recv_data, recv_data_size, challenge->tag, CSS_CDC_AUTH_RESPONSE_SIZE - 1)
      == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN, "Server sent a malformed authentication challenge\n");
    }

  /* css_receive_data () hands back the caller's own buffer when the reply fits in it */
  if (recv_data != challenge_reply)
    {
      free_and_init (recv_data);
    }

  free_and_init (a_request);

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  if (recv_data != NULL && recv_data != challenge_reply)
    {
      free_and_init (recv_data);
    }

  __gv_cvar.css_queue_find_and_remove_header_entry_ptr (g_conn_entry, rid);

  if (a_request != NULL)
    {
      free_and_init (a_request);
    }

  return err_code;
}

/*
 * cubrid_log_make_auth_digest () - compute the answer to a challenge.
 *   return: CUBRID_LOG_SUCCESS, or a CUBRID_LOG_* error code.
 *   password(in): the password the caller supplied, in plain text
 *   scheme(in)  : the form the stored password is kept in
 *   nonce(in)   : the challenge the server sent
 *   digest(out) : the answer, released by the caller with db_private_free_and_init ()
 *
 * The password is first put into the same form the server has stored, so the
 * digest matches the one the server computes without the password being sent.
 */
static int
cubrid_log_make_auth_digest (char *password, int scheme, const char *nonce, char **digest)
{
  char encrypted[AU_MAX_PASSWORD_BUF + 4] = { '\0' };
  char plain_buffer[CSS_CDC_AUTH_NONCE_SIZE + AU_MAX_PASSWORD_BUF + 4];
  int digest_len;
  int err_code;

  switch (scheme)
    {
    case ENCODE_PREFIX_DES:
      encrypt_password (password, 1, encrypted);
      break;
    case ENCODE_PREFIX_SHA1:
      encrypt_password_sha1 (password, 1, encrypted);
      break;
    case ENCODE_PREFIX_SHA2_512:
      encrypt_password_sha2_512 (password, encrypted);
      break;
    default:
      /* stored unencrypted, or the account has no password at all */
      strncpy (encrypted, password, sizeof (encrypted) - 1);
      break;
    }

  snprintf (plain_buffer, sizeof (plain_buffer), "%s%s", nonce, encrypted);

  if (crypt_sha_two (NULL, plain_buffer, (int) strlen (plain_buffer), 256, digest, &digest_len, false) != NO_ERROR
      || *digest == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN, "Failed to compute the authentication response\n");
    }

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

/*
 * cubrid_log_send_auth_response () - answer the challenge and read the verdict.
 *   return: CUBRID_LOG_SUCCESS, or a CUBRID_LOG_* error code.
 *   challenge(in): what the server sent, returned as is
 *   digest(in)   : the answer computed for it
 *   timeout(in)  : how long to wait for the reply, in milliseconds
 */
static int
cubrid_log_send_auth_response (const CUBRID_LOG_CHALLENGE * challenge, const char *digest, int timeout)
{
  unsigned short rid = 0;

  char *a_request = NULL;
  char *request, *ptr;
  int request_size;

  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  char *recv_data = NULL;
  int recv_data_size;
  int reply_code;

  int err_code;

  /* request: user | nonce | issued_at | tag | answer */
  request_size = or_packed_string_length (g_db_user, NULL) + or_packed_string_length (challenge->nonce, NULL)
    + MAX_ALIGNMENT + OR_BIGINT_SIZE + or_packed_string_length (challenge->tag, NULL)
    + or_packed_string_length (digest, NULL);

  a_request = (char *) malloc (request_size + MAX_ALIGNMENT);
  if (a_request == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC, "Failed to malloc for request. (size : %llu)\n",
				 (unsigned long long) (request_size + MAX_ALIGNMENT));
    }

  request = PTR_ALIGN (a_request, MAX_ALIGNMENT);
  ptr = or_pack_string (request, g_db_user);
  ptr = or_pack_string (ptr, challenge->nonce);
  ptr = or_pack_int64 (ptr, challenge->issued_at);
  ptr = or_pack_string (ptr, challenge->tag);
  ptr = or_pack_string (ptr, digest);
  request_size = (int) (ptr - request);

  if (__gv_cvar.css_send_request_with_data_buffer_with_padding
      (g_conn_entry, NET_SERVER_CDC_AUTH_RESPONSE, &rid, request, request_size, reply,
       OR_ALIGNED_BUF_SIZE (a_reply)) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Request(NET_SERVER_CDC_AUTH_RESPONSE) failed. request size (%d)\n", request_size);
    }

  if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size, timeout) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN,
				 "receive data from the request(NET_SERVER_CDC_AUTH_RESPONSE) failed. "
				 "(timeout : %d sec)\n", timeout / 1000);
    }

  if (recv_data == NULL || recv_data_size != OR_INT_SIZE)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN, "recv_data is %s, receive data size : %d (should be %d)\n",
				 recv_data ? "not null" : "null", recv_data_size, OR_INT_SIZE);
    }

  or_unpack_int (recv_data, &reply_code);
  if (reply_code != NO_ERROR)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN,
				 "The server did not accept %s on the CDC channel. reply code is %d\n", g_db_user,
				 reply_code);
    }

  if (recv_data != reply)
    {
      free_and_init (recv_data);
    }

  free_and_init (a_request);

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  if (recv_data != NULL && recv_data != reply)
    {
      free_and_init (recv_data);
    }

  __gv_cvar.css_queue_find_and_remove_header_entry_ptr (g_conn_entry, rid);

  if (a_request != NULL)
    {
      free_and_init (a_request);
    }

  return err_code;
}

/*
 * cubrid_log_authenticate () - prove to the server which account this channel runs as.
 *   return: CUBRID_LOG_SUCCESS, or a CUBRID_LOG_* error code.
 *   password(in): the password the caller supplied, in plain text
 *
 * The CDC channel is opened after db_shutdown(), so the server sees no registered
 * client on it and cannot tell who is asking. Two exchanges settle that: the
 * server sends a signed one-time challenge together with the scheme its stored
 * password uses, and this returns the challenge with a digest over it and the
 * password in that same stored form. The password itself is never sent.
 */
static int
cubrid_log_authenticate (char *password)
{
  CUBRID_LOG_CHALLENGE challenge;
  char *digest = NULL;
  int err_code;

  /* A server that predates these requests answers with an error packet, which
   * css_receive_data () does not recognise and simply keeps waiting through. The
   * handshake is two small round trips on an already-open connection, so cap the
   * wait well below the connect timeout to turn that into a prompt failure. */
  int timeout = ((g_connection_timeout < 30) ? g_connection_timeout : 30) * 1000;

  err_code = cubrid_log_request_challenge (timeout, &challenge);
  if (err_code != CUBRID_LOG_SUCCESS)
    {
      return err_code;
    }

  err_code = cubrid_log_make_auth_digest (password, challenge.scheme, challenge.nonce, &digest);
  if (err_code != CUBRID_LOG_SUCCESS)
    {
      return err_code;
    }

  err_code = cubrid_log_send_auth_response (&challenge, digest, timeout);

  db_private_free_and_init (NULL, digest);

  return err_code;
}

/*
 * cubrid_log_connect_server () -
 *   return:
 *   host(in):
 *   port(in):
 *   dbname(in):
 */
int
cubrid_log_connect_server (char *host, int port, char *dbname, char *user, char *password)
{
  int err_code;

  if (dbname != NULL)
    {
      strncpy (g_dbname, dbname, CUBRID_LOG_MAX_DBNAME_LEN);
    }
  else
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_DBNAME, "dbname must not be null\n");
    }

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[INPUT] stage (%d), host (%s), port (%d), dbname (%s), user (%s)\n", g_stage, host,
				 port, dbname, user);
    }

  if (g_stage != CUBRID_LOG_STAGE_CONFIGURATION)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_FUNC_CALL_STAGE,
				 "stage required for this step : %d, but current stage : %d\n",
				 CUBRID_LOG_STAGE_CONFIGURATION, g_stage);
    }

  if (host == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_HOST, "host must not be null\n");
    }

  if (port <= 0 || port > USHRT_MAX)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_PORT,
				 "invalid port number : %d, port must be greater than 0 and less than %d\n", port,
				 USHRT_MAX);
    }

  if (user == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_USER, "user must not be null\n");
    }

  if (password == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_PASSWORD, "password must not be null\n");
    }

  err_code = cubrid_log_db_login (host, dbname, user, password);
  if (err_code != CUBRID_LOG_SUCCESS)
    {
      CUBRID_LOG_ERROR_HANDLING (err_code, NULL);
    }

  if (er_init (NULL, ER_NEVER_EXIT) != NO_ERROR)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "error initialization failed\n");
    }

  if (cubrid_log_connect_server_internal (host, port, dbname) != CUBRID_LOG_SUCCESS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, NULL);
    }

  err_code = cubrid_log_authenticate (password);
  if (err_code != CUBRID_LOG_SUCCESS)
    {
      CUBRID_LOG_ERROR_HANDLING (err_code, NULL);
    }

  err_code = cubrid_log_send_configurations ();
  if (err_code != CUBRID_LOG_SUCCESS)
    {
      /* an application that asked for partial rollbacks has to know the server can not tell them */
      CUBRID_LOG_ERROR_HANDLING (err_code == CUBRID_LOG_UNSUPPORTED_PARTIAL_ROLLBACK ? err_code
				 : CUBRID_LOG_FAILED_CONNECT, NULL);
    }

  g_stage = CUBRID_LOG_STAGE_PREPARATION;

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  /* a connection made above but refused later (authentication, configuration)
   * is closed here: the stage stays CONFIGURATION, where cubrid_log_finalize ()
   * is not callable, so nothing else could release it */
  if (g_conn_entry != NULL)
    {
      __gv_cvar.css_free_conn (g_conn_entry);
      g_conn_entry = NULL;
    }

  return err_code;
}

static int
cubrid_log_find_start_lsa (time_t * timestamp, LOG_LSA * lsa)
{
  unsigned short rid = 0;

  OR_ALIGNED_BUF (OR_BIGINT_SIZE) a_request;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE + OR_INT64_SIZE) a_reply;
  char *request = OR_ALIGNED_BUF_START (a_request), *ptr;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int request_size = OR_ALIGNED_BUF_SIZE (a_request);
  int reply_size = OR_ALIGNED_BUF_SIZE (a_reply), reply_code;

  char *recv_data = NULL;
  int recv_data_size;

  CSS_QUEUE_ENTRY *queue_entry;
  int err_code;

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[INPUT] timestamp (%lld)\n", (long long) *timestamp);
    }

  or_pack_int64 (request, (INT64) (*timestamp));

  if (__gv_cvar.css_send_request_with_data_buffer_with_padding
      (g_conn_entry, NET_SERVER_CDC_FIND_LSA, &rid, request, request_size, reply, reply_size) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Request(NET_SERVER_CDC_FIND_LSA) failed. request size (%d), reply_sze (%d)\n",
				 request_size, reply_size);
    }

  /* extraction timeout will be replaced when it is defined */
  if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size, g_extraction_timeout * 1000) !=
      NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "receive data from the request(NET_SERVER_CDC_FIND_LSA) failed. (timeout : %d sec)\n",
				 g_connection_timeout);
    }

  if (recv_data == NULL || recv_data_size != OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE + OR_INT64_SIZE)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "recv_data is %s | recv_data_size = %d (should be %d)\n",
				 recv_data ? "not null" : "null", recv_data_size,
				 OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE + OR_INT64_SIZE);
    }

  ptr = or_unpack_int (recv_data, &reply_code);

  if (reply_code == NO_ERROR)
    {
      ptr = or_unpack_log_lsa (ptr, lsa);
      or_unpack_int64 (ptr, timestamp);

      if (recv_data != NULL && recv_data != reply)
	{
	  free_and_init (recv_data);
	}

      return CUBRID_LOG_SUCCESS;
    }
  else if (reply_code == ER_CDC_ADJUSTED_LSA)
    {
      ptr = or_unpack_log_lsa (ptr, lsa);
      or_unpack_int64 (ptr, timestamp);

      if (recv_data != NULL && recv_data != reply)
	{
	  free_and_init (recv_data);
	}

      return CUBRID_LOG_SUCCESS_WITH_ADJUSTED_LSA;
    }
  else
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_LSA_NOT_FOUND, "LOG LSA is not found at the time %lld\n",
				 (long long) *timestamp);
    }

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[OUTPUT] timestamp (%lld), lsa (%lld | %d)\n", (long long) *timestamp,
				 LSA_AS_ARGS (lsa));
    }

cubrid_log_error:

  if (recv_data != NULL && recv_data != reply)
    {
      free_and_init (recv_data);
    }

  __gv_cvar.css_queue_find_and_remove_header_entry_ptr (g_conn_entry, rid);

  return err_code;
}

/*
 * cubrid_log_find_lsa () - find the position in the log to start the extraction from
 *   return: CUBRID_LOG_SUCCESS, CUBRID_LOG_SUCCESS_WITH_ADJUSTED_LSA if the given time is outside the times recorded
 *           in the log and the server chose the oldest or the latest position instead, or an error code
 *   timestamp(in/out): time to start from, replaced with the time of the position found, or with the current time of
 *                      the server if the latest position was chosen
 *   lsa(out): position found
 *
 * Note: if the position is already set, it is returned with CUBRID_LOG_SUCCESS and timestamp is left as it is.
 */
int
cubrid_log_find_lsa (time_t * timestamp, uint64_t * lsa)
{
  int err_code = CUBRID_LOG_SUCCESS;

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[INPUT] stage (%d), timestamp (%lld)\n", g_stage,
				 timestamp ? (long long) *timestamp : 0LL);
    }

  if (g_stage != CUBRID_LOG_STAGE_PREPARATION)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_FUNC_CALL_STAGE,
				 "stage required for this step : %d, but current stage : %d\n",
				 CUBRID_LOG_STAGE_PREPARATION, g_stage);
    }

  if (timestamp == NULL || *timestamp < 0)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_TIMESTAMP,
				 "timestamp must be greater or equal than 0. Input timestamp is %s, and value is %lld\n",
				 timestamp ? "not null" : "null", timestamp ? (long long) *timestamp : 0LL);
    }

  if (lsa == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_OUT_PARAM, "Input lsa must not be null\n");
    }

  if (LSA_ISNULL (&g_next_lsa))
    {
      err_code = cubrid_log_find_start_lsa (timestamp, &g_next_lsa);
      if (err_code != CUBRID_LOG_SUCCESS && err_code != CUBRID_LOG_SUCCESS_WITH_ADJUSTED_LSA)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_LSA_NOT_FOUND, NULL);
	}
    }

  memcpy (lsa, &g_next_lsa, sizeof (uint64_t));

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[OUTPUT] timestamp (%lld), lsa (%lld|%d)\n", (long long) *timestamp,
				 LSA_AS_ARGS (&g_next_lsa));
    }

  return err_code;

cubrid_log_error:

  return err_code;
}

static int
cubrid_log_extract_internal (LOG_LSA * next_lsa, int *num_infos, int *total_length)
{
  unsigned short rid = 0;

  OR_ALIGNED_BUF (OR_LOG_LSA_ALIGNED_SIZE) a_request;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE + OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *request = OR_ALIGNED_BUF_START (a_request), *ptr;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int request_size = OR_ALIGNED_BUF_SIZE (a_request);
  int reply_size = OR_ALIGNED_BUF_SIZE (a_reply), reply_code;

  char *recv_data = NULL;
  int recv_data_size;

  CSS_QUEUE_ENTRY *queue_entry;
  int err_code;
  int rc = NO_ERROR;

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[INPUT] lsa (%lld | %d)\n", LSA_AS_ARGS (next_lsa));
    }

  or_pack_log_lsa (request, next_lsa);

  /* protocol name will be modified */
  if (__gv_cvar.css_send_request_with_data_buffer_with_padding
      (g_conn_entry, NET_SERVER_CDC_GET_LOGINFO_METADATA, &rid, request, request_size, reply, reply_size) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Request(NET_SERVER_CDC_GET_LOGINFO_METADATA) failed. request size (%d), reply_sze (%d)\n",
				 request_size, reply_size);
    }

  /* The server holds this request until a log item is ready, and answers ER_CDC_EXTRACTION_TIMEOUT only after it has
   * waited g_extraction_timeout seconds itself (cdc_make_loginfo). Its wait starts after ours, so a deadline of the
   * same length expires before that answer arrives and an idle extraction would be reported as a lost connection.
   * Wait longer than the server does. */
  if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size,
				  cubrid_log_extraction_reply_wait_msec ()) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "receive data from the request(NET_SERVER_CDC_GET_LOGINFO_METADATA) failed. (timeout : %d sec)\n",
				 g_connection_timeout);
    }

  if (recv_data == NULL || recv_data_size != OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE + OR_INT_SIZE + OR_INT_SIZE)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "recv_data is %s | recv_data_size = %d (should be %d)\n",
				 recv_data ? "not null" : "null", recv_data_size,
				 OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE + OR_INT_SIZE + OR_INT_SIZE);
    }

  ptr = or_unpack_int (recv_data, &reply_code);

  if (reply_code != NO_ERROR)
    {
      if (reply_code == ER_CDC_EXTRACTION_TIMEOUT)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_EXTRACTION_TIMEOUT, "Extraction timeout (timeout : %d sec)\n",
				     g_extraction_timeout);
	}
      else if (reply_code == ER_CDC_INVALID_LOG_LSA)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_LSA,
				     "Input lsa is not valid (%lld|%d)\n", LSA_AS_ARGS (next_lsa));
	}
      else
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT,
				     "Failed to extract log info metadata. reply code from server is %d\n", reply_code);
	}
    }

  ptr = or_unpack_log_lsa (ptr, next_lsa);

  ptr = or_unpack_int (ptr, num_infos);
  or_unpack_int (ptr, total_length);

  if (recv_data != NULL && recv_data != reply)
    {
      free_and_init (recv_data);
    }

  if (*num_infos < 0 || *total_length < 0 || (*num_infos > 0 && *total_length <= 0))
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT,
				 "Invalid log info metadata. num_infos (%d), total_length (%d)\n", *num_infos,
				 *total_length);
    }

  if (*num_infos == 0)
    {
      rc = CUBRID_LOG_SUCCESS_WITH_NO_LOGITEM;
      goto cubrid_log_end;
    }

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[MID] extract infos are next_lsa (%lld | %d), num_infos (%d), total_length (%d)\n",
				 LSA_AS_ARGS (next_lsa), *num_infos, *total_length);
    }

  if (g_log_infos_size < *total_length)
    {
      char *tmp_log_infos = NULL;

      tmp_log_infos = (char *) realloc ((void *) g_log_infos, *total_length + MAX_ALIGNMENT);
      if (tmp_log_infos == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for storing temporary log infos (size : %llu)\n",
				     (unsigned long long) (*total_length + MAX_ALIGNMENT));
	}
      else
	{
	  g_log_infos = tmp_log_infos;
	}

      g_log_infos_size = *total_length;
    }

  reply = PTR_ALIGN (g_log_infos, MAX_ALIGNMENT);
  reply_size = *total_length;
  recv_data = NULL;

  if (*total_length > 0)
    {
      if (__gv_cvar.css_send_request_with_data_buffer_with_padding
	  (g_conn_entry, NET_SERVER_CDC_GET_LOGINFO, &rid, NULL, 0, reply, reply_size) != NO_ERRORS)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				     "Request(NET_SERVER_CDC_GET_LOGINFO) failed. reply_sze (%d)\n", reply_size);
	}

      /* extraction timeout will be modified when it is defined */
      if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size, g_extraction_timeout * 1000)
	  != NO_ERRORS)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				     "receive data from the request(NET_SERVER_CDC_GET_LOGINFO) failed. (timeout : %d sec)\n",
				     g_extraction_timeout);
	}

      /* CBRD-27436: the server rejects a caller that does not own the CDC
       * session with an empty buffer, and reports why in the packet header
       * (this reply has no error-code framing of its own). */
      if (g_conn_entry->db_error == ER_AU_DBA_ONLY)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_LOGIN,
				     "this connection does not own the CDC session (DBA authorization required)\n");
	}

      if (recv_data == NULL || recv_data_size != *total_length)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				     "recv_data is %s | recv_data_size = %d (should be %d)\n",
				     recv_data ? "not null" : "null", recv_data_size, *total_length);
	}
    }

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[END]\n");
    }

  return CUBRID_LOG_SUCCESS;

cubrid_log_end:

  return rc;

cubrid_log_error:

  if (recv_data != NULL && recv_data != reply)
    {
      free_and_init (recv_data);
    }

  __gv_cvar.css_queue_find_and_remove_header_entry_ptr (g_conn_entry, rid);

  return err_code;
}

inline static int
cubrid_log_make_ddl (char **data_info, DDL * ddl)
{
  char *ptr;

  ptr = *data_info;

  ptr = or_unpack_int (ptr, &ddl->ddl_type);
  ptr = or_unpack_int (ptr, &ddl->object_type);
  ptr = or_unpack_int64 (ptr, (INT64 *) & ddl->oid);
  ptr = or_unpack_int64 (ptr, (INT64 *) & ddl->classoid);
  ptr = or_unpack_int (ptr, &ddl->statement_length);
  ptr = or_unpack_string_nocopy (ptr, &ddl->statement);

  *data_info = ptr;

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_release_lob_values () - Free the LOB values and the kept replies of the last extraction
 */
static void
cubrid_log_release_lob_values (void)
{
  int i;

  for (i = 0; i < g_lob_value_count; i++)
    {
      free_and_init (g_lob_values[i].data);
    }
  g_lob_value_count = 0;
  g_lob_value_next = 0;

  for (i = 0; i < g_kept_log_infos_count; i++)
    {
      free_and_init (g_kept_log_infos[i]);
    }
  g_kept_log_infos_count = 0;
}

static bool
cubrid_log_lob_pending (void)
{
  while (g_lob_value_next < g_lob_value_count && g_lob_values[g_lob_value_next].done)
    {
      g_lob_value_next++;
    }
  return g_lob_value_next < g_lob_value_count;
}

static void
cubrid_log_finish_lob_value (CUBRID_LOG_LOB_VALUE * value)
{
  if (value->bit_length >= 0)
    {
      /* a binary literal holds a bit a character, a hexadecimal one 4 (cubrid_log_make_lob_value) */
      const uint64_t digits =
	(value->bit_length % 4 != 0) ? (uint64_t) value->bit_length : ((uint64_t) value->bit_length + 3) / 4;

      value->data[2 + digits] = '\'';
      value->data[3 + digits] = '\0';
    }
  else
    {
      value->data[value->plain_length] = '\0';
    }
  value->done = true;
}

/*
 * cubrid_log_make_lob_value () - Unpack a LOB value a DML item names (CDC_PACK_LOB) and make the column data its pieces
 *                                fill
 *   data(out): the column data
 *   data_len(out): its length, or -1 when it is over INT_MAX (cubrid_log_get_column_data_length)
 */
static int
cubrid_log_make_lob_value (char **data_info, char **data, int *data_len)
{
  char *ptr = *data_info;
  int is_blob;
  INT64 logical_length;
  CUBRID_LOG_LOB_VALUE value;
  int err_code;

  ptr = or_unpack_int (ptr, &is_blob);
  ptr = or_unpack_int64 (ptr, &logical_length);
  *data_info = ptr;

  if (logical_length < 0)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT, "Invalid LOB length (%lld)\n", (long long) logical_length);
    }

  if (g_lob_value_count == g_lob_value_capacity)
    {
      int capacity = g_lob_value_capacity == 0 ? 16 : g_lob_value_capacity * 2;
      CUBRID_LOG_LOB_VALUE *values =
	(CUBRID_LOG_LOB_VALUE *) realloc (g_lob_values, sizeof (CUBRID_LOG_LOB_VALUE) * capacity);
      if (values == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC, "Malloc failed for LOB values (size : %llu)\n",
				     (unsigned long long) (sizeof (CUBRID_LOG_LOB_VALUE) * capacity));
	}
      g_lob_values = values;
      g_lob_value_capacity = capacity;
    }

  if (is_blob)
    {
      /* as the server writes a BLOB (cdc_put_blob_to_loginfo): X'...', or B'...' when the bit count is not a multiple
       * of 4, which a hexadecimal literal cannot hold */
      value.bit_length = logical_length;
      value.plain_length = ((uint64_t) logical_length + 7) / 8;
      value.length = 2 + ((logical_length % 4 != 0) ? (uint64_t) logical_length : ((uint64_t) logical_length + 3) / 4)
	+ 1;
    }
  else
    {
      value.bit_length = -1;
      value.plain_length = (uint64_t) logical_length;
      value.length = (uint64_t) logical_length;
    }
  value.plain_received = 0;
  value.done = false;

  /* one more byte for the NUL, and for the low nibble of a BLOB whose last byte gives one digit */
  value.data = (char *) malloc ((size_t) value.length + 2);
  if (value.data == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC, "Malloc failed for a LOB value (size : %llu)\n",
				 (unsigned long long) value.length + 2);
    }
  if (is_blob)
    {
      value.data[0] = (logical_length % 4 != 0) ? 'B' : 'X';
      value.data[1] = '\'';
    }
  if (value.plain_length == 0)
    {
      /* an empty value has no piece */
      cubrid_log_finish_lob_value (&value);
    }

  g_lob_values[g_lob_value_count++] = value;

  *data = value.data;
  *data_len = value.length <= (uint64_t) INT_MAX ? (int) value.length : -1;

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

/*
 * cubrid_log_put_lob_bytes () - Put plain bytes of a LOB value in its column data
 */
static int
cubrid_log_put_lob_bytes (CUBRID_LOG_LOB_VALUE * value, const char *plain, int length)
{
  static const char hex[] = "0123456789abcdef";
  int err_code;
  int i;

  if (value->plain_received + (uint64_t) length > value->plain_length)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT, "LOB pieces longer than the value (%llu)\n",
				 (unsigned long long) value->plain_length);
    }

  if (value->bit_length >= 0 && value->bit_length % 4 != 0)
    {
      /* B'...': the bits of each byte, most significant first, up to the bit count */
      uint64_t bit = value->plain_received * 8;
      char *out = value->data + 2;

      for (i = 0; i < length; i++)
	{
	  int j;

	  for (j = 7; j >= 0 && bit < (uint64_t) value->bit_length; j--, bit++)
	    {
	      out[bit] = (((unsigned char) plain[i]) >> j) & 1 ? '1' : '0';
	    }
	}
    }
  else if (value->bit_length >= 0)
    {
      char *out = value->data + 2 + value->plain_received * 2;

      for (i = 0; i < length; i++)
	{
	  out[i * 2] = hex[((unsigned char) plain[i]) >> 4];
	  out[i * 2 + 1] = hex[((unsigned char) plain[i]) & 0x0f];
	}
    }
  else
    {
      memcpy (value->data + value->plain_received, plain, (size_t) length);
    }
  value->plain_received += (uint64_t) length;

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

/*
 * cubrid_log_take_lob_piece () - Take a CDC_LOB_PIECE item into the LOB value waiting for its bytes
 */
static int
cubrid_log_take_lob_piece (char **data_info)
{
  char *ptr = *data_info;
  int value_index, flags, length;
  const char *bytes;
  CUBRID_LOG_LOB_VALUE *value;
  int err_code;
  int rc;

  ptr = or_unpack_int (ptr, &value_index);
  ptr = or_unpack_int (ptr, &flags);
  ptr = or_unpack_int (ptr, &length);
  bytes = ptr;
  if (length < 0)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT, "Invalid LOB piece length (%d)\n", length);
    }
  *data_info = ptr + length;

  if (flags & CDC_LOB_PIECE_ERROR)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT,
				 "The server could not read LOB value %d of a DML item. Extract from the same LSA again\n",
				 value_index);
    }

  if (!cubrid_log_lob_pending ())
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT, "A LOB piece came for no LOB value\n");
    }
  value = &g_lob_values[g_lob_value_next];

  if (flags & CDC_LOB_PIECE_UNITS)
    {
      /* whole stored units (internal_lob_unit.hpp), as the server read them from its log */
      int pos = 0;

      while (pos < length)
	{
	  internal_lob_unit_header unit;

	  if (length - pos < INTERNAL_LOB_UNIT_HEADER_SIZE
	      || !internal_lob_unit_get_header (bytes + pos,
						(std::int64_t) (value->plain_length - value->plain_received), unit)
	      || length - pos - INTERNAL_LOB_UNIT_HEADER_SIZE < unit.stored_length)
	    {
	      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT, "Invalid LOB unit in a piece\n");
	    }
	  pos += INTERNAL_LOB_UNIT_HEADER_SIZE;

	  if (!unit.compressed)
	    {
	      rc = cubrid_log_put_lob_bytes (value, bytes + pos, unit.plain_length);
	    }
	  else
	    {
	      if (g_lob_plain_size < unit.plain_length)
		{
		  char *plain = (char *) realloc (g_lob_plain, unit.plain_length);
		  if (plain == NULL)
		    {
		      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC, "Malloc failed for a LOB unit (size : %d)\n",
						 unit.plain_length);
		    }
		  g_lob_plain = plain;
		  g_lob_plain_size = unit.plain_length;
		}
	      if (internal_lob_unit_decode (unit, bytes + pos, g_lob_plain) != NO_ERROR)
		{
		  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT, "Failed to decompress a LOB unit\n");
		}
	      rc = cubrid_log_put_lob_bytes (value, g_lob_plain, unit.plain_length);
	    }
	  if (rc != CUBRID_LOG_SUCCESS)
	    {
	      CUBRID_LOG_ERROR_HANDLING (rc, NULL);
	    }
	  pos += unit.stored_length;
	}
    }
  else if ((rc = cubrid_log_put_lob_bytes (value, bytes, length)) != CUBRID_LOG_SUCCESS)
    {
      CUBRID_LOG_ERROR_HANDLING (rc, NULL);
    }

  if (flags & CDC_LOB_PIECE_LAST)
    {
      if (value->plain_received != value->plain_length)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT, "LOB value ended short (%llu of %llu bytes)\n",
				     (unsigned long long) value->plain_received,
				     (unsigned long long) value->plain_length);
	}
      cubrid_log_finish_lob_value (value);
      g_lob_value_next++;
    }

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

/*
 * cubrid_log_get_column_data_length () - The length of a column value of a DML item in bytes, also when it is over
 *                                        INT_MAX and the item says -1
 */
int
cubrid_log_get_column_data_length (CUBRID_LOG_ITEM * log_item, int is_cond_column, int index, uint64_t * length)
{
  DML *dml;
  char *data;
  int data_len;
  int i;
  int err_code;

  if (log_item == NULL || length == NULL || log_item->data_item_type != DATA_ITEM_TYPE_DML)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_OUT_PARAM, "log_item must be a DML item and length not null\n");
    }

  dml = &log_item->data_item.dml;
  if (index < 0 || index >= (is_cond_column ? dml->num_cond_column : dml->num_changed_column))
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_OUT_PARAM, "index (%d) out of the columns\n", index);
    }
  data = is_cond_column ? dml->cond_column_data[index] : dml->changed_column_data[index];
  data_len = is_cond_column ? dml->cond_column_data_len[index] : dml->changed_column_data_len[index];

  for (i = 0; data != NULL && i < g_lob_value_count; i++)
    {
      if (g_lob_values[i].data == data)
	{
	  *length = g_lob_values[i].length;
	  return CUBRID_LOG_SUCCESS;
	}
    }

  *length = data_len < 0 ? 0 : (uint64_t) data_len;
  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

inline static int
cubrid_log_make_dml (char **data_info, DML * dml)
{
  char *ptr;

  int i, pack_func_code;
  int err_code;
  int rc;

  ptr = *data_info;

  dml->changed_column_index = NULL;
  dml->changed_column_data = NULL;
  dml->changed_column_data_len = NULL;
  dml->cond_column_index = NULL;
  dml->cond_column_data = NULL;
  dml->cond_column_data_len = NULL;

  ptr = or_unpack_int (ptr, &dml->dml_type);
  ptr = or_unpack_int64 (ptr, (INT64 *) & dml->classoid);
  ptr = or_unpack_int (ptr, &dml->num_changed_column);

  if (dml->num_changed_column)
    {
      // now, just malloc for validation and later, optimize it.
      dml->changed_column_index = (int *) malloc (sizeof (int) * dml->num_changed_column);
      if (dml->changed_column_index == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for dml->changed_column_index (size : %llu)\n",
				     (unsigned long long) (sizeof (int) * dml->num_changed_column));
	}

      for (i = 0; i < dml->num_changed_column; i++)
	{
	  ptr = or_unpack_int (ptr, &dml->changed_column_index[i]);
	}

      dml->changed_column_data = (char **) malloc (sizeof (char *) * dml->num_changed_column);
      if (dml->changed_column_data == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for dml->changed_column_data (size : %llu)\n",
				     (unsigned long long) (sizeof (char *) * dml->num_changed_column));
	}

      dml->changed_column_data_len = (int *) malloc (sizeof (int) * dml->num_changed_column);
      if (dml->changed_column_data_len == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for dml->changed_column_data_len (size : %llu)\n",
				     (unsigned long long) (sizeof (int) * dml->num_changed_column));
	}

      for (i = 0; i < dml->num_changed_column; i++)
	{
	  ptr = or_unpack_int (ptr, &pack_func_code);

	  switch (pack_func_code)
	    {
	    case 0:
	      dml->changed_column_data[i] = ptr;
	      ptr = or_unpack_int (ptr, (int *) dml->changed_column_data[i]);
	      dml->changed_column_data_len[i] = OR_INT_SIZE;
	      break;

	    case 1:
	      dml->changed_column_data[i] = ptr;
	      ptr = or_unpack_int64 (ptr, (INT64 *) dml->changed_column_data[i]);
	      dml->changed_column_data_len[i] = OR_INT64_SIZE;
	      break;

	    case 2:
	      dml->changed_column_data[i] = ptr;
	      ptr = or_unpack_float (ptr, (float *) dml->changed_column_data[i]);
	      dml->changed_column_data_len[i] = OR_FLOAT_SIZE;
	      break;

	    case 3:
	      dml->changed_column_data[i] = ptr;
	      ptr = or_unpack_double (ptr, (double *) dml->changed_column_data[i]);
	      dml->changed_column_data_len[i] = OR_DOUBLE_SIZE;
	      break;

	    case 4:
	      dml->changed_column_data[i] = ptr;
	      ptr = or_unpack_short (ptr, (short *) dml->changed_column_data[i]);
	      dml->changed_column_data_len[i] = OR_SHORT_SIZE;
	      break;

	    case 5:
	      dml->changed_column_data[i] = ptr;
	      ptr = or_unpack_string_nocopy (ptr, &dml->changed_column_data[i]);
	      dml->changed_column_data_len[i] = (int) strlen (dml->changed_column_data[i]);
	      break;
	    case 6:
	      assert (0);	// unused pack func code: or_pack_stream()
	      break;

	    case 7:
	      dml->changed_column_data[i] = ptr;
	      ptr = or_unpack_string_nocopy (ptr, &dml->changed_column_data[i]);
	      if (dml->changed_column_data[i] == NULL)
		{
		  dml->changed_column_data_len[i] = 0;
		}
	      else
		{
		  dml->changed_column_data_len[i] = (int) strlen (dml->changed_column_data[i]);
		}
	      break;

	    case 8:
	      dml->changed_column_data[i] = ptr;
	      ptr = or_unpack_string_nocopy (ptr, &dml->changed_column_data[i]);
	      dml->changed_column_data_len[i] = (int) strlen (dml->changed_column_data[i]);
	      break;

	    case CDC_PACK_LOB:
	      if ((rc = cubrid_log_make_lob_value (&ptr, &dml->changed_column_data[i],
						   &dml->changed_column_data_len[i])) != CUBRID_LOG_SUCCESS)
		{
		  CUBRID_LOG_ERROR_HANDLING (rc, NULL);
		}
	      break;

	    default:
	      assert (0);

	    }
	}
    }

  ptr = or_unpack_int (ptr, &dml->num_cond_column);

  if (dml->num_cond_column)
    {
      // now, just malloc for validation and later, optimize it.
      dml->cond_column_index = (int *) malloc (sizeof (int) * dml->num_cond_column);
      if (dml->cond_column_index == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for dml->cond_column_index (size : %llu)\n",
				     (unsigned long long) (sizeof (int) * dml->num_cond_column));
	}

      for (i = 0; i < dml->num_cond_column; i++)
	{
	  ptr = or_unpack_int (ptr, &dml->cond_column_index[i]);
	}

      dml->cond_column_data = (char **) malloc (sizeof (char *) * dml->num_cond_column);
      if (dml->cond_column_data == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for dml->cond_column_data (size : %llu)\n",
				     (unsigned long long) (sizeof (char *) * dml->num_cond_column));
	}

      dml->cond_column_data_len = (int *) malloc (sizeof (int) * dml->num_cond_column);
      if (dml->cond_column_data_len == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for dml->cond_column_data_len (size : %llu)\n",
				     (unsigned long long) (sizeof (int) * dml->num_cond_column));
	}

      for (i = 0; i < dml->num_cond_column; i++)
	{
	  ptr = or_unpack_int (ptr, &pack_func_code);

	  switch (pack_func_code)
	    {
	    case 0:
	      dml->cond_column_data[i] = ptr;
	      ptr = or_unpack_int (ptr, (int *) dml->cond_column_data[i]);
	      dml->cond_column_data_len[i] = OR_INT_SIZE;
	      break;

	    case 1:
	      dml->cond_column_data[i] = ptr;
	      ptr = or_unpack_int64 (ptr, (INT64 *) dml->cond_column_data[i]);
	      dml->cond_column_data_len[i] = OR_BIGINT_SIZE;
	      break;

	    case 2:
	      dml->cond_column_data[i] = ptr;
	      ptr = or_unpack_float (ptr, (float *) dml->cond_column_data[i]);
	      dml->cond_column_data_len[i] = OR_FLOAT_SIZE;
	      break;

	    case 3:
	      dml->cond_column_data[i] = ptr;
	      ptr = or_unpack_double (ptr, (double *) dml->cond_column_data[i]);
	      dml->cond_column_data_len[i] = OR_DOUBLE_SIZE;
	      break;

	    case 4:
	      dml->cond_column_data[i] = ptr;
	      ptr = or_unpack_short (ptr, (short *) dml->cond_column_data[i]);
	      dml->cond_column_data_len[i] = OR_SHORT_SIZE;
	      break;

	    case 5:
	      dml->cond_column_data[i] = ptr;
	      ptr = or_unpack_string_nocopy (ptr, &dml->cond_column_data[i]);
	      dml->cond_column_data_len[i] = (int) strlen (dml->cond_column_data[i]);
	      break;
	    case 6:
	      assert (0);	// unused pack func code: or_pack_stream()
	      break;

	    case 7:
	      dml->cond_column_data[i] = ptr;
	      ptr = or_unpack_string_nocopy (ptr, &dml->cond_column_data[i]);
	      if (dml->cond_column_data[i] == NULL)
		{
		  dml->cond_column_data_len[i] = 0;
		}
	      else
		{
		  dml->cond_column_data_len[i] = (int) strlen (dml->cond_column_data[i]);
		}

	      break;

	    case 8:
	      dml->cond_column_data[i] = ptr;
	      ptr = or_unpack_string_nocopy (ptr, &dml->cond_column_data[i]);
	      dml->cond_column_data_len[i] = (int) strlen (dml->cond_column_data[i]);
	      break;

	    case CDC_PACK_LOB:
	      if ((rc = cubrid_log_make_lob_value (&ptr, &dml->cond_column_data[i],
						   &dml->cond_column_data_len[i])) != CUBRID_LOG_SUCCESS)
		{
		  CUBRID_LOG_ERROR_HANDLING (rc, NULL);
		}
	      break;

	    default:
	      assert (0);

	    }
	}
    }

  *data_info = ptr;

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  free_and_init (dml->changed_column_index);
  free_and_init (dml->changed_column_data);
  free_and_init (dml->changed_column_data_len);
  free_and_init (dml->cond_column_index);
  free_and_init (dml->cond_column_data);
  free_and_init (dml->cond_column_data_len);

  return err_code;
}

/*
 * cubrid_log_lsa_order () - turn an lsa from the server into a value whose integer order is the log order
 *
 * NOTE: The null lsa (a partial rollback back to the start of the transaction) is 0.
 */
static uint64_t
cubrid_log_lsa_order (const LOG_LSA * lsa)
{
  if (LSA_ISNULL (lsa))
    {
      return 0;
    }

  return ((uint64_t) lsa->pageid << 16) | (uint16_t) lsa->offset;
}

inline static int
cubrid_log_make_dcl (char **data_info, DCL * dcl)
{
  char *ptr;

  ptr = *data_info;

  ptr = or_unpack_int (ptr, &dcl->dcl_type);
  ptr = or_unpack_int64 (ptr, &dcl->timestamp);

  dcl->rollback_start_lsa = 0;
  dcl->num_kept_ranges = 0;
  dcl->kept_ranges = NULL;
  if (dcl->dcl_type == CUBRID_LOG_DCL_ROLLBACK_TO)
    {
      LOG_LSA lsa;
      int num_kept, i;

      ptr = or_unpack_log_lsa (ptr, &lsa);
      dcl->rollback_start_lsa = cubrid_log_lsa_order (&lsa);

      ptr = or_unpack_int (ptr, &num_kept);
      if (num_kept > 0)
	{
	  dcl->kept_ranges = (uint64_t *) malloc (sizeof (uint64_t) * 2 * num_kept);
	  if (dcl->kept_ranges == NULL)
	    {
	      return CUBRID_LOG_FAILED_MALLOC;
	    }
	  for (i = 0; i < 2 * num_kept; i++)
	    {
	      ptr = or_unpack_log_lsa (ptr, &lsa);
	      dcl->kept_ranges[i] = cubrid_log_lsa_order (&lsa);
	    }
	  dcl->num_kept_ranges = num_kept;
	}
    }

  *data_info = ptr;

  return CUBRID_LOG_SUCCESS;
}

inline static int
cubrid_log_make_timer (char **data_info, TIMER * timer)
{
  char *ptr;

  ptr = *data_info;

  ptr = or_unpack_int64 (ptr, &timer->timestamp);

  *data_info = ptr;

  return CUBRID_LOG_SUCCESS;
}

static int
cubrid_log_make_data_item (char **data_info, DATA_ITEM_TYPE data_item_type, CUBRID_DATA_ITEM * data_item)
{
  int err_code;

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[INPUT] data item type (%s)\n", data_item_type_to_string (data_item_type));
    }

  switch (data_item_type)
    {
    case DATA_ITEM_TYPE_DDL:
      if ((err_code = cubrid_log_make_ddl (data_info, &data_item->ddl)) != CUBRID_LOG_SUCCESS)
	{
	  CUBRID_LOG_ERROR_HANDLING (err_code, NULL);
	}

      break;

    case DATA_ITEM_TYPE_DML:
      if ((err_code = cubrid_log_make_dml (data_info, &data_item->dml)) != CUBRID_LOG_SUCCESS)
	{
	  CUBRID_LOG_ERROR_HANDLING (err_code, NULL);
	}

      break;

    case DATA_ITEM_TYPE_DCL:
      if ((err_code = cubrid_log_make_dcl (data_info, &data_item->dcl)) != CUBRID_LOG_SUCCESS)
	{
	  CUBRID_LOG_ERROR_HANDLING (err_code, NULL);
	}

      break;

    case DATA_ITEM_TYPE_TIMER:
      if ((err_code = cubrid_log_make_timer (data_info, &data_item->timer)) != CUBRID_LOG_SUCCESS)
	{
	  CUBRID_LOG_ERROR_HANDLING (err_code, NULL);
	}

      break;

    default:
      assert (0);
    }

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

static int
cubrid_log_make_log_item (char **log_info, CUBRID_LOG_ITEM * log_item, uint64_t * position)
{
  char *ptr;

  int log_info_len;
  int err_code;
  int rc;

  ptr = *log_info;

  ptr = or_unpack_int (ptr, &log_info_len);

  ptr = or_unpack_int (ptr, &log_item->transaction_id);
  ptr = or_unpack_string_nocopy (ptr, &log_item->user);
  ptr = or_unpack_int (ptr, &log_item->data_item_type);

  if (log_item->data_item_type == DATA_ITEM_TYPE_LOB_PIECE)
    {
      if ((rc = cubrid_log_take_lob_piece (&ptr)) != CUBRID_LOG_SUCCESS)
	{
	  CUBRID_LOG_ERROR_HANDLING (rc, NULL);
	}
      *log_info = ptr;
      return CUBRID_LOG_LOB_PIECE_TAKEN;
    }

  if ((rc = cubrid_log_make_data_item (&ptr, (DATA_ITEM_TYPE) log_item->data_item_type, &log_item->data_item)) !=
      CUBRID_LOG_SUCCESS)
    {
      CUBRID_LOG_ERROR_HANDLING (rc, NULL);
    }

  *position = 0;
  if (g_partial_rollback)
    {
      LOG_LSA item_lsa;

      /* the server puts it after the item, aligned, for a session that asked for the partial rollbacks; a LOB piece
       * has none */
      ptr = or_unpack_log_lsa (PTR_ALIGN (ptr, MAX_ALIGNMENT), &item_lsa);
      *position = cubrid_log_lsa_order (&item_lsa);
    }

  *log_info = ptr;

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

static int cubrid_log_clear_data_item (DATA_ITEM_TYPE data_item_type, CUBRID_DATA_ITEM * data_item);

/*
 * cubrid_log_take_reply () - Take the log infos of the reply in g_log_infos: an item goes to g_log_items, a LOB piece
 *                            into the LOB value it fills
 *   item_count(in/out): the items of the extraction so far
 *   has_items(out): whether the reply gave an item, whose data may point into the reply
 */
static int
cubrid_log_take_reply (int num_infos, int total_length, int *item_count, bool * has_items)
{
  char *ptr;
  int i;
  int err_code;
  int rc;

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[INPUT] num_infos (%d), total_length (%d)\n", num_infos, total_length);
    }

  *has_items = false;

  if (num_infos <= 0)
    {
      return CUBRID_LOG_SUCCESS;
    }

  if (total_length <= 0)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_EXTRACT,
				 "Invalid log item list metadata. num_infos (%d), total_length (%d)\n", num_infos,
				 total_length);
    }

  if (g_log_items_capacity < *item_count + num_infos)
    {
      CUBRID_LOG_ITEM *tmp_log_items = NULL;
      uint64_t *tmp_positions = NULL;

      tmp_log_items =
	(CUBRID_LOG_ITEM *) realloc ((void *) g_log_items, sizeof (CUBRID_LOG_ITEM) * (*item_count + num_infos));
      if (tmp_log_items == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for storing temporary log items (size : %llu)\n",
				     (unsigned long long) (sizeof (CUBRID_LOG_ITEM) * (*item_count + num_infos)));
	}
      g_log_items = tmp_log_items;

      tmp_positions =
	(uint64_t *) realloc ((void *) g_log_item_positions, sizeof (uint64_t) * (*item_count + num_infos));
      if (tmp_positions == NULL)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC,
				     "Malloc failed for storing temporary log item positions (size : %llu)\n",
				     (unsigned long long) (sizeof (uint64_t) * (*item_count + num_infos)));
	}
      g_log_item_positions = tmp_positions;

      g_log_items_capacity = *item_count + num_infos;
    }

  ptr = PTR_ALIGN (g_log_infos, MAX_ALIGNMENT);

  for (i = 0; i < num_infos; i++)
    {
      rc = cubrid_log_make_log_item (&ptr, &g_log_items[*item_count], &g_log_item_positions[*item_count]);
      if (rc == CUBRID_LOG_SUCCESS)
	{
	  (*item_count)++;
	  *has_items = true;
	}
      else if (rc != CUBRID_LOG_LOB_PIECE_TAKEN)
	{
	  CUBRID_LOG_ERROR_HANDLING (rc, NULL);
	}

      ptr = PTR_ALIGN (ptr, MAX_ALIGNMENT);
    }

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

/*
 * cubrid_log_extract () -
 *   return:
 *   lsa(in/out):
 *   log_item_list(out):
 *   list_size(out):
 *
 * NOTE: An item that names Internal LOB values is handed out once their bytes, which follow it in pieces, are all
 *       in: the extraction asks the server again until then, and the lsa it gives back is past the item only then.
 */
int
cubrid_log_extract (uint64_t * lsa, CUBRID_LOG_ITEM ** log_item_list, int *list_size)
{
  int num_infos, total_length;
  int item_count = 0;
  bool has_items;
  bool released = false;
  int i;
  int err_code;
  int rc;

  if (g_stage != CUBRID_LOG_STAGE_PREPARATION && g_stage != CUBRID_LOG_STAGE_EXTRACTION)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_FUNC_CALL_STAGE,
				 "stage required for this step : %d, but current stage : %d\n",
				 CUBRID_LOG_STAGE_EXTRACTION, g_stage);
    }

  if (lsa == NULL || log_item_list == NULL || list_size == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_OUT_PARAM,
				 "lsa (%s), log_item_list(%s), list_size(%s) must not be null\n",
				 lsa ? "not null" : "null", log_item_list ? "not null" : "null",
				 list_size ? "not null" : "null");
    }

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[INPUT] current stage (%d), lsa (%lld)\n", g_stage, (long long) *lsa);
    }

  /* the items of the last extraction go with their LOB values and the replies they point into */
  cubrid_log_release_lob_values ();
  released = true;

  memcpy (&g_next_lsa, lsa, sizeof (LOG_LSA));

  do
    {
      rc = cubrid_log_extract_internal (&g_next_lsa, &num_infos, &total_length);

      if (rc != CUBRID_LOG_SUCCESS && rc != CUBRID_LOG_SUCCESS_WITH_NO_LOGITEM)
	{
	  CUBRID_LOG_ERROR_HANDLING (rc, NULL);
	}

      if (rc == CUBRID_LOG_SUCCESS)
	{
	  if ((rc = cubrid_log_take_reply (num_infos, total_length, &item_count, &has_items)) != CUBRID_LOG_SUCCESS)
	    {
	      CUBRID_LOG_ERROR_HANDLING (rc, NULL);
	    }

	  if (has_items && cubrid_log_lob_pending ())
	    {
	      /* the items point into this reply: keep it, and take the next one in another buffer */
	      if (g_kept_log_infos_count == g_kept_log_infos_capacity)
		{
		  int capacity = g_kept_log_infos_capacity == 0 ? 4 : g_kept_log_infos_capacity * 2;
		  char **kept = (char **) realloc (g_kept_log_infos, sizeof (char *) * capacity);
		  if (kept == NULL)
		    {
		      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_MALLOC, "Malloc failed for keeping a reply\n");
		    }
		  g_kept_log_infos = kept;
		  g_kept_log_infos_capacity = capacity;
		}
	      g_kept_log_infos[g_kept_log_infos_count++] = g_log_infos;
	      g_log_infos = NULL;
	      g_log_infos_size = 0;
	    }
	}
    }
  while (cubrid_log_lob_pending ());

  for (i = 0; i < item_count; i++)
    {
      g_log_items[i].next = (i + 1 < item_count) ? &g_log_items[i + 1] : NULL;
    }
  g_log_items_count = item_count;

  *log_item_list = item_count > 0 ? g_log_items : NULL;
  *list_size = item_count;

  memcpy (lsa, &g_next_lsa, sizeof (uint64_t));

  g_stage = CUBRID_LOG_STAGE_EXTRACTION;

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[OUTPUT] lsa (%lld), list_size (%d)\n", (long long) *lsa, *list_size);
    }

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  if (released)
    {
      for (i = 0; i < item_count; i++)
	{
	  (void) cubrid_log_clear_data_item ((DATA_ITEM_TYPE) g_log_items[i].data_item_type, &g_log_items[i].data_item);
	}
      g_log_items_count = 0;
      cubrid_log_release_lob_values ();
    }

  return err_code;
}

static int
cubrid_log_clear_data_item (DATA_ITEM_TYPE data_item_type, CUBRID_DATA_ITEM * data_item)
{
  int err_code;

  if (g_trace_log_level == 1)
    {
      CUBRID_LOG_WRITE_TRACELOG ("[INPUT] data item type (%s)\n", data_item_type_to_string (data_item_type));
    }

  switch (data_item_type)
    {
    case DATA_ITEM_TYPE_DDL:
      /* nothing to do */
      break;

    case DATA_ITEM_TYPE_DML:
      if (data_item->dml.num_changed_column > 0)
	{
	  free_and_init (data_item->dml.changed_column_index);
	  free_and_init (data_item->dml.changed_column_data);
	  free_and_init (data_item->dml.changed_column_data_len);
	  data_item->dml.num_changed_column = 0;
	}

      if (data_item->dml.num_cond_column > 0)
	{
	  free_and_init (data_item->dml.cond_column_index);
	  free_and_init (data_item->dml.cond_column_data);
	  free_and_init (data_item->dml.cond_column_data_len);
	  data_item->dml.num_cond_column = 0;
	}

      break;

    case DATA_ITEM_TYPE_DCL:
      if (data_item->dcl.kept_ranges != NULL)
	{
	  free_and_init (data_item->dcl.kept_ranges);
	}
      data_item->dcl.num_kept_ranges = 0;
      break;

    case DATA_ITEM_TYPE_TIMER:
      /* nothing to do */
      break;

    default:
      assert (0);
    }

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_get_item_position () - give the position a CUBRID_LOG_DCL_ROLLBACK_TO judges an item by
 *   return: CUBRID_LOG_SUCCESS, or an error code
 *   log_item(in): an item of the list cubrid_log_extract gave last
 *   position(out): in log order as an integer, to compare with rollback_start_lsa and kept_ranges of DCL
 *
 * NOTE: It is where the item was logged, but for a serial value ("SELECT SERIAL_NEXT_VALUE") where the transaction
 *       created the serial, or 0 when it did not, as the value stays then. It is not the lsa cubrid_log_extract takes.
 *       Only after cubrid_log_set_partial_rollback (1).
 */
int
cubrid_log_get_item_position (CUBRID_LOG_ITEM * log_item, uint64_t * position)
{
  if (g_stage != CUBRID_LOG_STAGE_EXTRACTION)
    {
      return CUBRID_LOG_INVALID_FUNC_CALL_STAGE;
    }

  if (!g_partial_rollback)
    {
      return CUBRID_LOG_INVALID_PARTIAL_ROLLBACK;
    }

  if (log_item == NULL || position == NULL || g_log_items == NULL || log_item < g_log_items
      || log_item >= g_log_items + g_log_items_count)
    {
      return CUBRID_LOG_INVALID_LOGITEM_LIST;
    }

  *position = g_log_item_positions[log_item - g_log_items];

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_clear_log_item () -
 *   return:
 *   log_item_list(in):
 */
int
cubrid_log_clear_log_item (CUBRID_LOG_ITEM * log_item_list)
{
  int i;
  int err_code;
  int rc;

  if (g_stage != CUBRID_LOG_STAGE_EXTRACTION)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_FUNC_CALL_STAGE,
				 "stage required for this step : %d, but current stage : %d\n",
				 CUBRID_LOG_STAGE_EXTRACTION, g_stage);
    }

  if (log_item_list == NULL)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_LOGITEM_LIST, "log_item_list must not be null\n");
    }

  for (i = 0; i < g_log_items_count; i++)	// if g_log_items_count == 0 then nothing to do
    {
      if ((rc =
	   cubrid_log_clear_data_item ((DATA_ITEM_TYPE) g_log_items[i].data_item_type,
				       &g_log_items[i].data_item)) != CUBRID_LOG_SUCCESS)
	{
	  CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_DEALLOC, NULL);
	}
    }

  g_log_items_count = 0;

  /* the LOB values the items named, and the replies they pointed into */
  cubrid_log_release_lob_values ();

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  return err_code;
}

static int
cubrid_log_disconnect_server (void)
{
  unsigned short rid = 0;

  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int reply_size = OR_ALIGNED_BUF_SIZE (a_reply), reply_code;

  char *recv_data = NULL;
  int recv_data_size;

  CSS_QUEUE_ENTRY *queue_entry;
  int err_code;

  if (__gv_cvar.css_send_request_with_data_buffer_with_padding
      (g_conn_entry, NET_SERVER_CDC_END_SESSION, &rid, NULL, 0, reply, reply_size) != NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "Request(NET_SERVER_CDC_END_SESSION) failed. reply_sze (%d)\n", reply_size);
    }

  if (__gv_cvar.css_receive_data (g_conn_entry, rid, &recv_data, &recv_data_size, g_extraction_timeout * 1000) !=
      NO_ERRORS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT,
				 "receive data from the request(NET_SERVER_CDC_END_SESSION) failed. (timeout : %d sec)\n",
				 g_extraction_timeout);
    }

  if (recv_data == NULL || recv_data_size != OR_INT_SIZE)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_CONNECT, "recv_data is %s | recv_data_size = %d (should be %d)\n",
				 recv_data ? "not null" : "null", recv_data_size, OR_INT_SIZE);
    }

  or_unpack_int (recv_data, &reply_code);

  if (reply_code != NO_ERROR)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_DISCONNECT, "Failed to disconnect. reply code : %d\n", reply_code);
    }

  if (recv_data != NULL && recv_data != reply)
    {
      free_and_init (recv_data);
    }

  __gv_cvar.css_free_conn (g_conn_entry);
  g_conn_entry = NULL;

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

  if (recv_data != NULL && recv_data != reply)
    {
      free_and_init (recv_data);
    }

  if (g_conn_entry != NULL)
    {
      __gv_cvar.css_queue_find_and_remove_header_entry_ptr (g_conn_entry, rid);
      __gv_cvar.css_free_conn (g_conn_entry);
      g_conn_entry = NULL;
    }

  return err_code;
}

static int
cubrid_log_reset_globals (void)
{
  int i;

  g_connection_timeout = 300;
  g_extraction_timeout = 300;
  g_max_log_item = 512;
  g_all_in_cond = false;
  g_partial_rollback = false;

  if (g_extraction_table != NULL)
    {
      free_and_init (g_extraction_table);
      g_extraction_table = NULL;
    }

  cubrid_log_reset_tracelog ();

  g_extraction_table_count = 0;

  if (g_extraction_user != NULL)
    {
      for (i = 0; i < g_extraction_user_count; i++)
	{
	  free_and_init (g_extraction_user[i]);
	}

      free_and_init (g_extraction_user);
      g_extraction_user = NULL;
    }

  g_extraction_user_count = 0;

  g_next_lsa = LSA_INITIALIZER;

  if (g_log_infos != NULL)
    {
      free_and_init (g_log_infos);
    }

  g_log_infos_size = 0;

  cubrid_log_release_lob_values ();
  free_and_init (g_lob_values);
  g_lob_value_capacity = 0;
  free_and_init (g_kept_log_infos);
  g_kept_log_infos_capacity = 0;
  free_and_init (g_lob_plain);
  g_lob_plain_size = 0;

  return CUBRID_LOG_SUCCESS;
}

/*
 * cubrid_log_finalize () -
 *   return:
 */
int
cubrid_log_finalize (void)
{
  int err_code;

  if (g_stage != CUBRID_LOG_STAGE_PREPARATION && g_stage != CUBRID_LOG_STAGE_EXTRACTION)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_INVALID_FUNC_CALL_STAGE,
				 "stage required for this step : %d or %d, but current stage : %d\n",
				 CUBRID_LOG_STAGE_PREPARATION, CUBRID_LOG_STAGE_EXTRACTION, g_stage);
    }

  if (cubrid_log_disconnect_server () != CUBRID_LOG_SUCCESS)
    {
      CUBRID_LOG_ERROR_HANDLING (CUBRID_LOG_FAILED_DISCONNECT, NULL);
    }

#if defined (WINDOWS)
  (void) css_windows_shutdown ();
#endif

  (void) cubrid_log_reset_globals ();

  g_stage = CUBRID_LOG_STAGE_CONFIGURATION;

  return CUBRID_LOG_SUCCESS;

cubrid_log_error:

#if defined (WINDOWS)
  (void) css_windows_shutdown ();
#endif

  (void) cubrid_log_reset_globals ();

  g_stage = CUBRID_LOG_STAGE_CONFIGURATION;

  return err_code;
}

#endif /* CS_MODE */
