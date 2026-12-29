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
 * cm_dep_tasks.c -
 */

#if defined(WINDOWS)
#include <process.h>
#include <io.h>
#else
#include <sys/shm.h>
#endif

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <float.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <errno.h>
#include <ctype.h>
#include <pthread.h>

#include "cm_dep.h"
#include "cm_utils.h"
#include "cm_defines.h"
#include "cm_portable.h"
#include "cm_execute_sa.h"
#include "perf_monitor.h"
#include "db_client_type.hpp"
#include "dbtype_def.h"
#include "error_code.h"
#include "utility.h"
#include "environment_variable.h"
#include "cm_stat.h"
#define ADOPTION_PROTOCOL_ONLY
#include "adoption.hpp"
/* dbtype_def.h (through perf_monitor.h) has the statement types, as in dblink_scan.c */
#define DBDEF_HEADER_
/* CCI defines its own memory macros */
#undef REALLOC
#undef FREE_MEM
#include "cas_cci.h"
#include "cci_handle_mng.h"
#include "cci_map.h"


#if defined(WINDOWS)
#define OP_SERVER_SHM_OPEN(SHM_KEY, HANDLE_PTR)            \
        op_server_shm_open(SHM_KEY, HANDLE_PTR)
#define OP_SERVER_SHM_DETACH(PTR, HMAP)		\
        do {                            \
          if (HMAP != NULL) {           \
            UnmapViewOfFile(PTR);       \
            CloseHandle(HMAP);          \
          }                             \
        } while (0)
static void *op_server_shm_open (int shm_key, HANDLE * hOut);
static void shm_key_to_name (int shm_key, char *name_str);
#else /* WINDOWS */
#define OP_SERVER_SHM_OPEN(SHM_KEY, HANDLE_PTR)            \
        op_server_shm_open(SHM_KEY)
#define OP_SERVER_SHM_DETACH(PTR, HMAP)    shmdt((void*)(PTR))
static void *op_server_shm_open (int shm_key);
#endif /* !WINDOWS */


#define SH_MODE 0644
#define MAX_SERVER_THREAD_COUNT         500



static int get_dbvoldir (char *vol_dir, size_t vol_dir_size, char *dbname);
static int getservershmid (char *dir, char *dbname);


#if defined(WINDOWS)
static void
shm_key_to_name (int shm_key, char *name_str)
{

  sprintf (name_str, "cubrid_shm_%d", shm_key);

}
#endif
#if defined(WINDOWS)
static void *
op_server_shm_open (int shm_key, HANDLE * hOut)
{
  LPVOID lpvMem = NULL;		/* address of shared memory */
  HANDLE hMapObject = NULL;
  char shm_name[64];

  *hOut = NULL;

  shm_key_to_name (shm_key, shm_name);

  hMapObject = OpenFileMapping (FILE_MAP_WRITE,	/* read/write access */
				FALSE,	/* inherit flag */
				shm_name);	/* name of map object */
  if (hMapObject == NULL)
    {
      return NULL;
    }

  /* Get a pointer to the file-mapped shared memory. */
  lpvMem = MapViewOfFile (hMapObject,	/* object to map view of */
			  FILE_MAP_WRITE,	/* read/write access */
			  0,	/* high offset: map from */
			  0,	/* low offset: beginning */
			  0);	/* default: map entire file */
  if (lpvMem == NULL)
    {
      CloseHandle (hMapObject);
      return NULL;
    }

  *hOut = hMapObject;
  return lpvMem;
}
#else
static void *
op_server_shm_open (int shm_key)
{
  int mid;
  void *p;

  if (shm_key < 0)
    {
      return NULL;
    }
  mid = shmget (shm_key, 0, SH_MODE);

  if (mid == -1)
    {
      return NULL;
    }

  p = shmat (mid, (char *) 0, SHM_RDONLY);
  if (p == (void *) -1)
    {
      return NULL;
    }

  return p;
}
#endif


int
cm_get_diag_data (T_CM_DIAG_MONITOR_DB_VALUE * ret_result, char *db_name, char *mon_db)
{
  int i;
  T_SHM_DIAG_INFO_SERVER *server_shm = NULL;
  T_DIAG_MONITOR_DB_VALUE server_result;

#if defined(WINDOWS)
  HANDLE shm_handle = NULL;
#endif

  if (db_name != NULL)
    {
      int server_shmid;
      char vol_dir[1024];

      if (get_dbvoldir (vol_dir, sizeof (vol_dir), db_name) != -1)
	{
	  server_shmid = getservershmid (vol_dir, db_name);
	  if (server_shmid > 0)
	    {
	      server_shm = (T_SHM_DIAG_INFO_SERVER *) OP_SERVER_SHM_OPEN (server_shmid, &shm_handle);
	    }
	}
    }

  if (server_shm && mon_db != NULL && strcmp (mon_db, "yes") == 0)
    {
      int numthread = server_shm->num_thread;
      memset (&server_result, 0, sizeof (server_result));
      for (i = 0; i < MAX_SERVER_THREAD_COUNT && i < numthread; i++)
	{
	  server_result.query_open_page += server_shm->thread[i].query_open_page;
	  server_result.query_opened_page += server_shm->thread[i].query_opened_page;
	  server_result.query_slow_query += server_shm->thread[i].query_slow_query;
	  server_result.query_full_scan += server_shm->thread[i].query_full_scan;
	  server_result.conn_cli_request += server_shm->thread[i].conn_cli_request;
	  server_result.conn_aborted_clients += server_shm->thread[i].conn_aborted_clients;
	  server_result.conn_conn_req += server_shm->thread[i].conn_conn_req;
	  server_result.conn_conn_reject += server_shm->thread[i].conn_conn_reject;
	  server_result.buffer_page_write += server_shm->thread[i].buffer_page_write;
	  server_result.buffer_page_read += server_shm->thread[i].buffer_page_read;
	  server_result.lock_deadlock += server_shm->thread[i].lock_deadlock;
	  server_result.lock_request += server_shm->thread[i].lock_request;
	}

      OP_SERVER_SHM_DETACH (server_shm, shm_handle);

      ret_result->query_open_page = server_result.query_open_page;
      ret_result->query_opened_page = server_result.query_opened_page;
      ret_result->query_slow_query = server_result.query_slow_query;
      ret_result->query_full_scan = server_result.query_full_scan;
      ret_result->lock_deadlock = server_result.lock_deadlock;
      ret_result->lock_request = server_result.lock_request;
      ret_result->conn_cli_request = server_result.conn_cli_request;
      ret_result->conn_aborted_clients = server_result.conn_aborted_clients;
      ret_result->conn_conn_req = server_result.conn_conn_req;
      ret_result->conn_conn_reject = server_result.conn_conn_reject;
      ret_result->buffer_page_write = server_result.buffer_page_write;
      ret_result->buffer_page_read = server_result.buffer_page_read;

      return 0;
    }

  return -1;

}

/*
 * The database tasks of CUBRID Manager. They used to log in with the db_* API of the client library, which is gone:
 * they now run SQL over CCI on a session they open on the local server's adoption socket (DIRECT_CONNECT, as the thin
 * csql does), so, as before, they need no broker. The server takes the socket only from its own OS user. A server
 * that is not running is still read by the stand-alone helpers cub_jobsa and cub_sainfo.
 */

#define ERROR_MSG_SIZE       (PATH_MAX)
#define DBMT_ERR_MSG_SET(ERR_BUF, MSG)	\
	strncpy(ERR_BUF, MSG, ERROR_MSG_SIZE - 1)
#define DBMT_ERROR_MSG_SIZE 5000	/* this is defined in cm_job_task.h on cubridmanager */
#define LINE_BUF_SIZE 1024
#define CM_SQL_MAX 8192
#define CM_VALUE_MAX 255	/* a type name or a default value is cut there, as before */
#define CM_NAME_MAX DB_MAX_IDENTIFIER_LENGTH
#define CM_DIRECT_TIMEOUT_SEC 5	/* the default connection_timeout: the wait for the server's first frame */

/* DB_AUTH bits of a grant entry; the grant option bits are the same shifted by 8 */
static const struct
{
  int bit;
  const char *name;
} cm_auth_names[] =
{
  {
  1, "SELECT"},
  {
  2, "INSERT"},
  {
  4, "UPDATE"},
  {
  8, "DELETE"},
  {
  16, "ALTER"},
  {
  32, "INDEX"},
  {
  64, "EXECUTE"}
};

#define CM_AUTH_ALL 127

/* the catalog views' type names and the names the db_* API gave the same types */
static const struct
{
  const char *view_name;
  const char *name;
} cm_type_names[] =
{
  {
  "INTEGER", "integer"},
  {
  "FLOAT", "float"},
  {
  "DOUBLE", "double"},
  {
  "STRING", "character varying"},
  {
  "OBJECT", "object"},
  {
  "SET", "set"},
  {
  "MULTISET", "multiset"},
  {
  "SEQUENCE", "sequence"},
  {
  "ELO", "*elo*"},
  {
  "TIME", "time"},
  {
  "TIMESTAMP", "timestamp"},
  {
  "DATE", "date"},
  {
  "MONETARY", "monetary"},
  {
  "SHORT", "smallint"},
  {
  "NUMERIC", "numeric"},
  {
  "BIT", "bit"},
  {
  "VARBIT", "bit varying"},
  {
  "CHAR", "character"},
  {
  "BIGINT", "bigint"},
  {
  "DATETIME", "datetime"},
  {
  "BLOB", "blob"},
  {
  "CLOB", "clob"},
  {
  "ENUM", "enum"},
  {
  "TIMESTAMPTZ", "timestamptz"},
  {
  "TIMESTAMPLTZ", "timestampltz"},
  {
  "DATETIMETZ", "datetimetz"},
  {
  "DATETIMELTZ", "datetimeltz"},
  {
  "JSON", "json"}
};

/* the default expressions a column can have (db_default_expression_string): the API gave them no default value */
static const char *cm_default_exprs[] = {
  "SYS_DATE", "SYS_DATETIME", "SYS_TIMESTAMP", "UNIX_TIMESTAMP()", "USER()", "CURRENT_USER", "CURRENT_DATETIME",
  "CURRENT_TIMESTAMP", "CURRENT_TIME", "CURRENT_DATE", "SYS_TIME", "SYS_GUID()", "UUID(4)", "UUID(7)"
};

#define CM_ARRAY_SIZE(a) ((int) (sizeof (a) / sizeof ((a)[0])))

/* the unique name of a class from db_class columns, as CAS builds it (cas_execute.c CLASS_UNIQUE_NAME_EXPR) */
#define CM_UNIQUE_NAME_EXPR(sys, owner, name) \
  "CASE WHEN " sys " = 'NO' OR " owner " = 'INFORMATION_SCHEMA' THEN LOWER (" owner ") || '.' || " name \
  " ELSE " name " END"

static int user_login_sa (nvplist * out, char *_dbmt_error, char *dbname, char *dbuser, char *dbpasswd);
static int class_info_sa (const char *dbname, const char *uid, const char *passwd, char *cli_ver_val, nvplist * out,
			  char *_dbmt_error);
static int trigger_info_sa (const char *dbname, const char *uid, const char *password, nvplist * res,
			    char *_dbmt_error);
static int read_file (char *filename, char **outbuf);
static bool cm_column_definition (const char *text, const char *attr, char *out, size_t size);
static void error_file_to_buf (const char *err_file, char *err_buf);
static T_EMGR_VERSION get_client_version (char *cli_ver_val);

/* ------------------------------------------------------------------ */
/* a CCI session on the local server's adoption socket                */
/* ------------------------------------------------------------------ */

static pthread_mutex_t cm_cci_handle_lock = PTHREAD_MUTEX_INITIALIZER;

/* the CCI error text without what CCI and CAS put around the server's message */
static void
cm_db_error (const T_CCI_ERROR * err, char *_dbmt_error)
{
  char msg[ERROR_MSG_SIZE];
  const char *p = err->err_msg;
  char *suffix;
  size_t len;

  /* the parser's errors reach CCI as "Syntax: ", "Semantic: " or "Execute: " and the message */
  if (err->err_code == ER_PT_SYNTAX || err->err_code == ER_PT_SEMANTIC || err->err_code == ER_PT_EXECUTE)
    {
      const char *colon = strstr (p, ": ");
      p = colon != NULL ? colon + 2 : p;
    }
  snprintf (msg, sizeof (msg), "%s", p);
  suffix = strstr (msg, "[CAS INFO-");
  if (suffix != NULL)
    {
      *suffix = '\0';
    }
  len = strlen (msg);
  if ((err->err_code == ER_PT_SYNTAX || err->err_code == ER_PT_SEMANTIC || err->err_code == ER_PT_EXECUTE) && len > 0
      && msg[len - 1] == ' ')
    {
      msg[len - 1] = '\0';
    }
  if (msg[0] == '\0')
    {
      snprintf (msg, sizeof (msg), "CCI error %d", err->err_code);
    }
  snprintf (_dbmt_error, ERROR_MSG_SIZE, "%s", msg);
}

static int
cm_fd_read (int fd, void *buf, size_t size)
{
  char *p = (char *) buf;

  while (size > 0)
    {
      ssize_t n = read (fd, p, size);
      if (n < 0 && errno == EINTR)
	{
	  continue;
	}
      if (n <= 0)
	{
	  return -1;
	}
      p += n;
      size -= (size_t) n;
    }
  return 0;
}

static int
cm_fd_write (int fd, const void *buf, size_t size)
{
  const char *p = (const char *) buf;

  while (size > 0)
    {
      ssize_t n = write (fd, p, size);
      if (n < 0 && errno == EINTR)
	{
	  continue;
	}
      if (n <= 0)
	{
	  return -1;
	}
      p += n;
      size -= (size_t) n;
    }
  return 0;
}

static void
cm_fd_set_timeout (int fd, int sec)
{
  struct timeval limit = { sec, 0 };

  (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
  (void) setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof (limit));
}

static void
cm_copy_field (char *dst, size_t size, const char *src)
{
  if (src != NULL)
    {
      size_t n = strnlen (src, size - 1);
      memcpy (dst, src, n);
    }
}

/*
 * cm_direct_connect () - opens a CAS session on the adoption socket of the local server of db_name and returns its
 *   socket with the session's connect reply read into reply (CAS_CONNECTION_REPLY_SIZE bytes) and cas_info, or -1
 *   with the reason in _dbmt_error. The frames are the thin csql's (csql_wire.c wire_connect_local).
 */
static int
cm_direct_connect (const char *db_name, const char *user, const char *passwd, char *cas_info, char *reply,
		   char *_dbmt_error)
{
  struct sockaddr_un addr;
  cubconn::adoption::msg_header header;
  cubconn::adoption::direct_connect_body body;
  const char *tmp = envvar_get ("TMP");
  unsigned int head[3];
  int fd, length;

  memset (&addr, 0, sizeof (addr));
  addr.sun_family = AF_UNIX;
  snprintf (addr.sun_path, sizeof (addr.sun_path), "%s/%s_adopt_%s", (tmp != NULL && tmp[0] != '\0') ? tmp : "/tmp",
	    envvar_prefix (), db_name);

  fd = socket (AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    {
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "cannot create a socket: %s", strerror (errno));
      return -1;
    }
  cm_fd_set_timeout (fd, CM_DIRECT_TIMEOUT_SEC);
  if (connect (fd, (struct sockaddr *) &addr, sizeof (addr)) != 0)
    {
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "Failed to connect to database server, '%s', on the following host(s): "
		"localhost", db_name);
      close (fd);
      return -1;
    }

  memset (&body, 0, sizeof (body));
  header.magic = cubconn::adoption::PROTO_MAGIC;
  header.op = (unsigned int) cubconn::adoption::msg_op::DIRECT_CONNECT;
  header.length = (unsigned int) sizeof (body);
  body.client_type = (unsigned char) DB_CLIENT_TYPE_ADMIN_UTILITY;
  memcpy (body.driver_header, SRV_CON_CLIENT_MAGIC_STR, SRV_CON_CLIENT_MAGIC_LEN);
  body.driver_header[SRV_CON_MSG_IDX_CLIENT_TYPE] = (char) CAS_CLIENT_CCI;
  body.driver_header[SRV_CON_MSG_IDX_PROTO_VERSION] = (char) CAS_PROTO_PACK_CURRENT_NET_VER;
  body.driver_header[SRV_CON_MSG_IDX_FUNCTION_FLAG] =
    (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);
  cm_copy_field (body.db_info, SRV_CON_DBNAME_SIZE, db_name);
  cm_copy_field (body.db_info + SRV_CON_DBNAME_SIZE, SRV_CON_DBUSER_SIZE, user);
  cm_copy_field (body.db_info + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE, SRV_CON_DBPASSWD_SIZE, passwd);
  cm_copy_field (body.db_info + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE, SRV_CON_URL_SIZE,
		 "cubrid_manager");

  if (cm_fd_write (fd, &header, sizeof (header)) != 0 || cm_fd_write (fd, &body, sizeof (body)) != 0)
    {
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "cannot send the connect request to the server of '%s'", db_name);
      close (fd);
      return -1;
    }

  /* DIRECT_ACCEPT, or a HANDOFF_REJECT frame, or (from a server that sends neither) the connect reply */
  if (recv (fd, head, sizeof (head), MSG_PEEK | MSG_WAITALL) != (ssize_t) sizeof (head))
    {
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "Failed to connect to database server, '%s', on the following host(s): "
		"localhost", db_name);
      close (fd);
      return -1;
    }
  if (head[0] == cubconn::adoption::PROTO_MAGIC && head[1] == (unsigned int) cubconn::adoption::msg_op::DIRECT_ACCEPT)
    {
      (void) cm_fd_read (fd, head, sizeof (head));
    }
  else if (head[0] == cubconn::adoption::PROTO_MAGIC)
    {
      int reason = 0;
      cubconn::adoption::reject_body body;

      (void) cm_fd_read (fd, head, sizeof (head));
      if (head[2] == sizeof (body) && cm_fd_read (fd, &body, sizeof (body)) == 0)
	{
	  reason = body.reason;
	}
      if (reason == (int) cubconn::adoption::reject_reason::NOT_AUTHORIZED)
	{
	  snprintf (_dbmt_error, ERROR_MSG_SIZE, "the server of '%s' takes a local connection only from the OS user "
		    "that started it", db_name);
	}
      else
	{
	  snprintf (_dbmt_error, ERROR_MSG_SIZE, "the server of '%s' refused the connection (reason %d)", db_name,
		    reason);
	}
      close (fd);
      return -1;
    }

  cm_fd_set_timeout (fd, 0);
  if (cm_fd_read (fd, &length, sizeof (length)) != 0 || cm_fd_read (fd, cas_info, CAS_INFO_SIZE) != 0)
    {
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "connection to the server of '%s' closed during connect", db_name);
      close (fd);
      return -1;
    }
  length = (int) ntohl ((unsigned int) length);
  if (length != CAS_CONNECTION_REPLY_SIZE)
    {
      /* an error frame: [indicator][code][message] */
      char msg[ERROR_MSG_SIZE] = "";
      int indicator_code[2];
      int msg_len = (length < 0 ? -length : length) - (int) sizeof (indicator_code);

      if (msg_len < 0 || cm_fd_read (fd, indicator_code, sizeof (indicator_code)) != 0)
	{
	  snprintf (_dbmt_error, ERROR_MSG_SIZE, "malformed connect reply from the server of '%s'", db_name);
	}
      else
	{
	  if (msg_len >= (int) sizeof (msg))
	    {
	      msg_len = (int) sizeof (msg) - 1;
	    }
	  if (msg_len > 0 && cm_fd_read (fd, msg, (size_t) msg_len) == 0)
	    {
	      msg[msg_len] = '\0';
	    }
	  if (msg[0] == '\0')
	    {
	      snprintf (msg, sizeof (msg), "connect error %d", (int) ntohl ((unsigned int) indicator_code[1]));
	    }
	  snprintf (_dbmt_error, ERROR_MSG_SIZE, "%s", msg);
	}
      close (fd);
      return -1;
    }
  if (cm_fd_read (fd, reply, CAS_CONNECTION_REPLY_SIZE) != 0)
    {
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "connection to the server of '%s' closed during connect", db_name);
      close (fd);
      return -1;
    }
  return fd;
}

/*
 * cm_db_connect () - a CCI connection to the local server of db_name as user, set up as the tasks' login was: no
 *   autocommit, READ COMMITTED, a lock timeout of one second. Returns the connection or -1 with _dbmt_error set.
 *   CCI gets the socket cm_direct_connect () opened in place of the broker's handoff (net_connect_srv () reads the
 *   same reply); it is CCI's own copy linked into this library, so its handle table is this library's alone.
 */
static int
cm_db_connect (const char *db_name, const char *user, const char *passwd, char *_dbmt_error)
{
  char cas_info[CAS_INFO_SIZE], reply[CAS_CONNECTION_REPLY_SIZE];
  T_CON_HANDLE *con_handle;
  T_CCI_CONN mapped;
  T_CCI_ERROR err;
  const char *p;
  int fd, cas_id;

  fd = cm_direct_connect (db_name, user, passwd, cas_info, reply, _dbmt_error);
  if (fd < 0)
    {
      return -1;
    }

  pthread_mutex_lock (&cm_cci_handle_lock);
  con_handle = hm_con_handle_alloc ((char *) "127.0.0.1", 0, (char *) db_name, (char *) (user ? user : ""),
				    (char *) (passwd ? passwd : ""), false);
  pthread_mutex_unlock (&cm_cci_handle_lock);
  if (con_handle == NULL)
    {
      close (fd);
      strcpy (_dbmt_error, "out of CCI connection handles");
      return -1;
    }
  snprintf (con_handle->url, SRV_CON_URL_SIZE, "cci:cubrid:localhost:0:%s:%s:********:", db_name, user ? user : "");
  memcpy (con_handle->cas_info, cas_info, CAS_INFO_SIZE);
  p = reply;
  memcpy (&con_handle->cas_pid, p, CAS_PID_SIZE);
  con_handle->cas_pid = (int) ntohl ((unsigned int) con_handle->cas_pid);
  p += CAS_PID_SIZE;
  memcpy (con_handle->broker_info, p, BROKER_INFO_SIZE);
  p += BROKER_INFO_SIZE;
  memcpy (&cas_id, p, CAS_PID_SIZE);
  con_handle->cas_id = (int) ntohl ((unsigned int) cas_id);
  p += CAS_PID_SIZE;
  memcpy (con_handle->session_id.id, p, DRIVER_SESSION_SIZE);
  con_handle->sock_fd = fd;
  con_handle->con_status = CCI_CON_STATUS_OUT_TRAN;
  /* no other host to go to: CCI must not reconnect over TCP to the placeholder address */
  con_handle->is_retry = 0;

  if (map_open_otc (con_handle->id, &mapped) != CCI_ER_NO_ERROR)
    {
      hm_con_handle_free (con_handle);
      strcpy (_dbmt_error, "out of CCI connection handles");
      return -1;
    }

  if (cci_set_autocommit (mapped, CCI_AUTOCOMMIT_FALSE) < 0
      || cci_set_isolation_level (mapped, TRAN_READ_COMMITTED, &err) < 0
      || cci_set_lock_timeout (mapped, 1000, &err) < 0)
    {
      cm_db_error (&err, _dbmt_error);
      cci_disconnect (mapped, &err);
      return -1;
    }
  return mapped;
}

static void
cm_db_close (int con)
{
  T_CCI_ERROR err;

  (void) cci_disconnect (con, &err);
}

/* the session of a task that names its login in _DBNAME, _DBID and _DBPASSWD */
static int
cm_db_login (nvplist * in, char *_dbmt_error)
{
  return cm_db_connect (nv_get_val (in, "_DBNAME"), nv_get_val (in, "_DBID"), nv_get_val (in, "_DBPASSWD"),
			_dbmt_error);
}

static int
cm_db_exec (int con, const char *sql, T_CCI_ERROR * err)
{
  int req, n;

  req = cci_prepare (con, (char *) sql, 0, err);
  if (req < 0)
    {
      return req;
    }
  n = cci_execute (req, 0, 0, err);
  cci_close_req_handle (req);
  return n < 0 ? n : 0;
}

static int
cm_db_commit (int con, char *_dbmt_error)
{
  T_CCI_ERROR err;

  if (cci_end_tran (con, CCI_TRAN_COMMIT, &err) < 0)
    {
      cm_db_error (&err, _dbmt_error);
      return -1;
    }
  return 0;
}

/* runs a query and calls row (req, arg) on each row; returns 0, or -1 with _dbmt_error set */
typedef int (*CM_ROW_FN) (int req, void *arg);

static int
cm_db_query (int con, const char *sql, CM_ROW_FN row, void *arg, char *_dbmt_error)
{
  T_CCI_ERROR err;
  int req, res = 0;

  req = cci_prepare (con, (char *) sql, 0, &err);
  if (req < 0 || cci_execute (req, 0, 0, &err) < 0)
    {
      cm_db_error (&err, _dbmt_error);
      if (req >= 0)
	{
	  cci_close_req_handle (req);
	}
      return -1;
    }
  while (true)
    {
      int r = cci_cursor (req, 1, CCI_CURSOR_CURRENT, &err);
      if (r == CCI_ER_NO_MORE_DATA)
	{
	  break;
	}
      if (r < 0 || cci_fetch (req, &err) < 0)
	{
	  cm_db_error (&err, _dbmt_error);
	  res = -1;
	  break;
	}
      if (row (req, arg) < 0)
	{
	  res = -1;
	  break;
	}
    }
  cci_close_req_handle (req);
  return res;
}

/* column col of the current row as a string, NULL for a NULL */
static const char *
cm_db_str (int req, int col)
{
  char *value = NULL;
  int ind = 0;

  if (cci_get_data (req, col, CCI_A_TYPE_STR, &value, &ind) < 0 || ind < 0)
    {
      return NULL;
    }
  return value;
}

static int
cm_db_int (int req, int col)
{
  int value = 0, ind = 0;

  if (cci_get_data (req, col, CCI_A_TYPE_INT, &value, &ind) < 0 || ind < 0)
    {
      return 0;
    }
  return value;
}

static bool
cm_str_eq (const char *s, const char *t)
{
  return s != NULL && strcmp (s, t) == 0;
}

static bool
cm_str_ieq (const char *s, const char *t)
{
  return s != NULL && t != NULL && strcasecmp (s, t) == 0;
}

/* s with every ' doubled into out, for a string literal */
static const char *
cm_sql_quote (const char *s, char *out, size_t size)
{
  size_t i = 0;

  for (; s != NULL && *s != '\0' && i + 2 < size; s++)
    {
      if (*s == '\'')
	{
	  out[i++] = '\'';
	}
      out[i++] = *s;
    }
  out[i] = '\0';
  return out;
}

static int
cm_row_count (int req, void *arg)
{
  *(int *) arg = cm_db_int (req, 1);
  return 0;
}

/* whether the login is DBA or in the DBA group: then the catalog classes, ordered as the db_* API gave them, are read */
static bool
cm_db_is_dba (int con)
{
  char err[ERROR_MSG_SIZE];
  int n = 0;

  if (cm_db_query (con, "SELECT COUNT (*) FROM [db_user] WHERE [name] = CURRENT_USER "
		   "AND ([name] = 'DBA' OR {'DBA'} SUBSETEQ [groups])", cm_row_count, &n, err) < 0)
    {
      return false;
    }
  return n > 0;
}

/* the owner and the name of a class named by its unique name ("dba.t", or "db_root" for a system class) */
typedef struct cm_class
{
  char unique_name[CM_NAME_MAX * 2];
  char owner[CM_NAME_MAX];
  char name[CM_NAME_MAX];
  bool is_system;
  bool is_view;
  bool found;
} CM_CLASS;

static int
cm_class_row (int req, void *arg)
{
  CM_CLASS *cls = (CM_CLASS *) arg;
  const char *v;

  snprintf (cls->unique_name, sizeof (cls->unique_name), "%s", (v = cm_db_str (req, 1)) ? v : "");
  snprintf (cls->owner, sizeof (cls->owner), "%s", (v = cm_db_str (req, 2)) ? v : "");
  snprintf (cls->name, sizeof (cls->name), "%s", (v = cm_db_str (req, 3)) ? v : "");
  cls->is_system = cm_str_eq (cm_db_str (req, 4), "YES");
  cls->is_view = cm_str_eq (cm_db_str (req, 5), "VCLASS");
  cls->found = true;
  return 0;
}

/* looks the class up as db_find_class () did: -1 with _dbmt_error set when there is none the login can see */
static int
cm_db_find_class (int con, const char *unique_name, CM_CLASS * cls, char *_dbmt_error)
{
  char sql[CM_SQL_MAX], q[CM_NAME_MAX * 4];

  memset (cls, 0, sizeof (*cls));
  snprintf (sql, sizeof (sql),
	    "SELECT " CM_UNIQUE_NAME_EXPR ("[is_system_class]", "[owner_name]", "[class_name]") ", [owner_name], "
	    "[class_name], [is_system_class], [class_type] FROM [db_class] WHERE "
	    CM_UNIQUE_NAME_EXPR ("[is_system_class]", "[owner_name]",
				 "[class_name]") " = LOWER ('%s') OR " CM_UNIQUE_NAME_EXPR ("[is_system_class]",
											    "[owner_name]",
											    "[class_name]") " = '%s'",
	    cm_sql_quote (unique_name, q, sizeof (q)), q);
  if (cm_db_query (con, sql, cm_class_row, cls, _dbmt_error) < 0)
    {
      return -1;
    }
  if (!cls->found)
    {
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "Unknown class \"%s\".", unique_name ? unique_name : "");
      return -1;
    }
  return 0;
}

/* ------------------------------------------------------------------ */
/* type names and default values as the db_* API printed them         */
/* ------------------------------------------------------------------ */

static const char *
cm_type_name (const char *view_name)
{
  for (int i = 0; i < CM_ARRAY_SIZE (cm_type_names); i++)
    {
      if (cm_str_eq (view_name, cm_type_names[i].view_name))
	{
	  return cm_type_names[i].name;
	}
    }
  return view_name != NULL ? view_name : "";
}

static bool
cm_is_set_type (const char *view_name)
{
  return cm_str_eq (view_name, "SET") || cm_str_eq (view_name, "MULTISET") || cm_str_eq (view_name, "SEQUENCE");
}

/* a domain as _op_get_type_name () printed it: the type name, (precision) or (precision,scale), the class of an object
 * domain, "<collection>_of(<element types>)" */
typedef struct cm_domain
{
  char type[32];
  int prec;			/* -1: NULL */
  int scale;
  char class_name[CM_NAME_MAX * 2];
} CM_DOMAIN;

static void
cm_domain_from_row (int req, int col, CM_DOMAIN * d)
{
  const char *v = cm_db_str (req, col);
  const char *prec = cm_db_str (req, col + 1);

  snprintf (d->type, sizeof (d->type), "%s", v ? v : "");
  d->prec = prec != NULL ? atoi (prec) : -1;
  d->scale = cm_db_int (req, col + 2);
  v = cm_db_str (req, col + 3);
  snprintf (d->class_name, sizeof (d->class_name), "%s", v ? v : "");
}

static void
cm_domain_name (const CM_DOMAIN * d, char *out, size_t size)
{
  if (cm_str_eq (d->type, "OBJECT"))
    {
      snprintf (out, size, "%.*s", (int) size - 1, d->class_name);
    }
  else if (cm_str_eq (d->type, "NUMERIC"))
    {
      /* the default precision (DB_DEFAULT_NUMERIC_PRECISION) the view shows as NULL */
      if (d->prec < 0 || d->prec == DB_DEFAULT_NUMERIC_PRECISION)
	{
	  snprintf (out, size, "%s", cm_type_name (d->type));
	}
      else
	{
	  snprintf (out, size, "%s(%d,%d)", cm_type_name (d->type), d->prec, d->scale);
	}
    }
  else if (d->prec > 0)
    {
      snprintf (out, size, "%s(%d)", cm_type_name (d->type), d->prec);
    }
  else
    {
      snprintf (out, size, "%s", cm_type_name (d->type));
    }
}

/* the element domains of a collection attribute or method argument */
typedef struct cm_domain_list
{
  CM_DOMAIN elem[16];
  int count;
} CM_DOMAIN_LIST;

static int
cm_domain_list_row (int req, void *arg)
{
  CM_DOMAIN_LIST *list = (CM_DOMAIN_LIST *) arg;

  if (list->count < CM_ARRAY_SIZE (list->elem))
    {
      cm_domain_from_row (req, 1, &list->elem[list->count++]);
    }
  return 0;
}

static void
cm_full_type_name (const CM_DOMAIN * d, const CM_DOMAIN_LIST * elems, char *out, size_t size)
{
  if (cm_is_set_type (d->type) && d->prec <= 0)
    {
      char elem[CM_VALUE_MAX + 1];
      size_t n = (size_t) snprintf (out, size, "%s_of(", cm_type_name (d->type));

      for (int i = 0; i < elems->count && n < size; i++)
	{
	  cm_domain_name (&elems->elem[i], elem, sizeof (elem));
	  n += (size_t) snprintf (out + n, size - n, "%s%s", i > 0 ? "," : "", elem);
	}
      if (n < size)
	{
	  snprintf (out + n, size - n, ")");
	}
    }
  else
    {
      cm_domain_name (d, out, size);
    }
}

static bool
cm_is_default_expr (const char *s)
{
  for (int i = 0; i < CM_ARRAY_SIZE (cm_default_exprs); i++)
    {
      if (strcmp (s, cm_default_exprs[i]) == 0)
	{
	  return true;
	}
    }
  return strncmp (s, "TO_CHAR(", 8) == 0;
}

/* one value of type (a view type name) from the catalog's string of it, as _op_get_value_string () printed it */
static void
cm_value_string (const char *type, const char *s, char *out, size_t size)
{
  if (cm_str_eq (type, "DOUBLE"))
    {
      snprintf (out, size, "%f", strtod (s, NULL));
    }
  else if (cm_str_eq (type, "FLOAT"))
    {
      snprintf (out, size, "%f", (double) (float) strtod (s, NULL));
    }
  else if (cm_str_eq (type, "MONETARY"))
    {
      /* the catalog puts the currency symbol in front */
      while (*s != '\0' && !isdigit ((unsigned char) *s) && *s != '-' && *s != '.')
	{
	  s++;
	}
      snprintf (out, size, "%.2f", strtod (s, NULL));
    }
  else if (cm_str_eq (type, "CHAR") || cm_str_eq (type, "STRING"))
    {
      /* the catalog doubles a quote, as in a literal */
      size_t n = 0;
      for (; *s != '\0' && n + 1 < size; s++)
	{
	  out[n++] = *s;
	  if (s[0] == '\'' && s[1] == '\'')
	    {
	      s++;
	    }
	}
      out[n] = '\0';
    }
  else if (cm_str_eq (type, "ENUM") || cm_str_eq (type, "JSON") || cm_str_eq (type, "BLOB") || cm_str_eq (type, "CLOB")
	   || cm_str_eq (type, "OBJECT") || cm_str_eq (type, "ELO"))
    {
      out[0] = '\0';
    }
  else
    {
      snprintf (out, size, "%s", s);
    }
}

/* an element of a collection as _op_get_set_value () printed it */
static void
cm_set_value_string (const char *type, const char *s, char *out, size_t size)
{
  static const struct
  {
    const char *type;
    const char *prefix;
  } quoted[] =
  {
    {
    "CHAR", "'"},
    {
    "STRING", "'"},
    {
    "DATE", "date '"},
    {
    "TIME", "time '"},
    {
    "TIMESTAMP", "timestamp '"},
    {
    "TIMESTAMPTZ", "timestamptz '"},
    {
    "TIMESTAMPLTZ", "timestampltz '"},
    {
    "DATETIME", "datetime '"},
    {
    "DATETIMETZ", "datetimetz '"},
    {
    "DATETIMELTZ", "datetimeltz '"},
    {
    "BIT", "X'"},
    {
    "VARBIT", "X'"},
    {
    "BLOB", "BLOB'"},
    {
    "CLOB", "CLOB'"}
  };
  char value[CM_VALUE_MAX + 1];

  cm_value_string (type, s, value, sizeof (value));
  for (int i = 0; i < CM_ARRAY_SIZE (quoted); i++)
    {
      if (cm_str_eq (type, quoted[i].type))
	{
	  snprintf (out, size, "%s%.*s'", quoted[i].prefix, (int) (size > 16 ? size - 16 : 0), value);
	  return;
	}
    }
  snprintf (out, size, "%s", value);
}

/* the type of a collection element printed without its type: a number if it reads as one */
static const char *
cm_guess_elem_type (const CM_DOMAIN_LIST * elems, const char *s)
{
  char *end;

  if (elems->count == 1)
    {
      return elems->elem[0].type;
    }
  (void) strtod (s, &end);
  return (*s != '\0' && *end == '\0') ? "NUMERIC" : "STRING";
}

/*
 * cm_default_string () - the default of an attribute of type d as db_attribute_default () printed it, from the
 *   catalog's string of it; is_expr says whether it is a default expression, which had no default value. The catalog
 *   prints a collection as "{e1, e2}" without quoting its elements.
 *   shortcut: an element holding ", " is split there; read the default typed (DEFAULT ()) if a CM user meets one.
 */
static void
cm_default_string (const CM_DOMAIN * d, const CM_DOMAIN_LIST * elems, const char *s, bool is_expr, char *out,
		   size_t size)
{
  out[0] = '\0';
  if (s == NULL || is_expr)
    {
      return;
    }
  if (!cm_is_set_type (d->type))
    {
      cm_value_string (d->type, s, out, size);
      return;
    }

  size_t len = strlen (s), n = 0;
  if (len < 2 || s[0] != '{' || s[len - 1] != '}')
    {
      return;
    }
  char body[CM_SQL_MAX], elem[CM_VALUE_MAX + 1];
  snprintf (body, sizeof (body), "%.*s", (int) (len - 2), s + 1);
  n = (size_t) snprintf (out, size, "{");
  char *p = body;
  for (int i = 0; body[0] != '\0' && p != NULL && n < size; i++)
    {
      char *next = strstr (p, ", ");
      if (next != NULL)
	{
	  *next = '\0';
	  next += 2;
	}
      cm_set_value_string (cm_guess_elem_type (elems, p), p, elem, sizeof (elem));
      n += (size_t) snprintf (out + n, size - n, "%s%s", i > 0 ? "," : "", elem);
      p = next;
    }
  if (n < size)
    {
      snprintf (out + n, size - n, "}");
    }
  if (n + 1 >= size && size > 5)
    {
      strcpy (out + size - 5, "...}");
    }
}

/* ------------------------------------------------------------------ */
/* tasks                                                              */
/* ------------------------------------------------------------------ */

int
cm_ts_delete_user (nvplist * req, nvplist * res, char *_dbmt_error)
{
  char *newdbusername = nv_get_val (req, "username");
  int ha_mode = 0, con;
  char *dbname;
  T_DB_SERVICE_MODE db_mode;
  char sql[CM_SQL_MAX];
  T_CCI_ERROR err;

  dbname = nv_get_val (req, "_DBNAME");
  if (dbname == NULL)
    {
      return ERR_PARAM_MISSING;
    }

  db_mode = uDatabaseMode (dbname, &ha_mode);
  if (db_mode != DB_SERVICE_MODE_CS)
    {
      sprintf (_dbmt_error, "%s", dbname);
      return db_mode == DB_SERVICE_MODE_SA ? ERR_STANDALONE_MODE : ERR_DB_INACTIVE;
    }

  if ((con = cm_db_login (req, _dbmt_error)) < 0)
    {
      return ERR_WITH_MSG;
    }
  snprintf (sql, sizeof (sql), "DROP USER [%s]", newdbusername ? newdbusername : "");
  if (cm_db_exec (con, sql, &err) < 0)
    {
      cm_db_error (&err, _dbmt_error);
      cm_db_close (con);
      return ERR_WITH_MSG;
    }
  if (cm_db_commit (con, _dbmt_error) < 0)
    {
      cm_db_close (con);
      return ERR_WITH_MSG;
    }
  cm_db_close (con);
  return ERR_NO_ERROR;
}

int
cm_tsDBMTUserLogin (nvplist * in, nvplist * out, char *_dbmt_error)
{
  int ha_mode = 0, con, n = 0;
  char *targetid, *dbname, *dbuser, *dbpasswd;
  T_DB_SERVICE_MODE db_mode = DB_SERVICE_MODE_NONE;

  targetid = nv_get_val (in, "targetid");
  dbname = nv_get_val (in, "dbname");
  dbuser = nv_get_val (in, "dbuser");
  dbpasswd = nv_get_val (in, "dbpasswd");

  if (dbname == NULL)
    {
      return ERR_PARAM_MISSING;
    }

  db_mode = uDatabaseMode (dbname, &ha_mode);
  if (db_mode == DB_SERVICE_MODE_SA)
    {
      sprintf (_dbmt_error, "%s", dbname);
      return ERR_STANDALONE_MODE;
    }

  nv_add_nvp (out, "targetid", targetid);
  nv_add_nvp (out, "dbname", dbname);

  if (db_mode == DB_SERVICE_MODE_NONE)
    {
      return (user_login_sa (out, _dbmt_error, dbname, dbuser, dbpasswd));
    }

  if ((con = cm_db_connect (dbname, dbuser, dbpasswd, _dbmt_error)) < 0)
    {
      return ERR_WITH_MSG;
    }
  if (cm_str_ieq (dbuser, "DBA"))
    {
      nv_add_nvp (out, "authority", "isdba");
      cm_db_close (con);
      return ERR_NO_ERROR;
    }
  if (cm_db_query (con, "SELECT COUNT (*) FROM [db_user] WHERE [name] = CURRENT_USER AND {'DBA'} SUBSETEQ [groups]",
		   cm_row_count, &n, _dbmt_error) < 0)
    {
      cm_db_close (con);
      return ERR_WITH_MSG;
    }
  nv_add_nvp (out, "authority", n > 0 ? "isdba" : "isnotdba");
  cm_db_close (con);
  return ERR_NO_ERROR;
}

int
cm_ts_optimizedb (nvplist * req, nvplist * res, char *_dbmt_error)
{
  char *dbname, *classname;
  T_DB_SERVICE_MODE db_mode;
  int ha_mode = 0;

  if ((dbname = nv_get_val (req, "_DBNAME")) == NULL)
    {
      sprintf (_dbmt_error, "%s", "database name");
      return ERR_PARAM_MISSING;
    }

  db_mode = uDatabaseMode (dbname, &ha_mode);
  if (db_mode == DB_SERVICE_MODE_SA)
    {
      sprintf (_dbmt_error, "%s", dbname);
      return ERR_STANDALONE_MODE;
    }
  classname = nv_get_val (req, "classname");

  if (db_mode == DB_SERVICE_MODE_NONE)
    {
      char cmd_name[PATH_MAX];
      const char *argv[6];
      int argc = 0;
      int exit_code = 0;
      char cubrid_err_file[PATH_MAX];

      (void) envvar_bindir_file (cmd_name, PATH_MAX, UTIL_CUBRID);
      make_temp_filename (cubrid_err_file, "optimizedb.", PATH_MAX);

      argv[argc++] = cmd_name;
      argv[argc++] = UTIL_OPTION_OPTIMIZEDB;
      if (classname != NULL)
	{
	  argv[argc++] = "--" OPTIMIZE_CLASS_NAME_L;
	  argv[argc++] = classname;
	}
      argv[argc++] = dbname;
      argv[argc++] = NULL;

      if (run_child (argv, 1, NULL, NULL, cubrid_err_file, &exit_code) < 0)
	{			/* optimizedb */
	  strcpy (_dbmt_error, argv[0]);
	  return ERR_SYSTEM_CALL;
	}

      if (exit_code != 0)
	{
	  error_file_to_buf (cubrid_err_file, _dbmt_error);
	  return ERR_WITH_MSG;
	}
    }
  else
    {
      char sql[CM_SQL_MAX];
      T_CCI_ERROR err;
      int con;

      if ((con = cm_db_login (req, _dbmt_error)) < 0)
	{
	  return ERR_WITH_MSG;
	}
      if (classname == NULL)
	{
	  strcpy (sql, "UPDATE STATISTICS ON ALL CLASSES");
	}
      else
	{
	  snprintf (sql, sizeof (sql) - 1, "UPDATE STATISTICS ON \"%s\"", classname);
	}
      if (cm_db_exec (con, sql, &err) < 0)
	{
	  cm_db_error (&err, _dbmt_error);
	  cm_db_close (con);
	  return ERR_WITH_MSG;
	}
      if (cm_db_commit (con, _dbmt_error) < 0)
	{
	  cm_db_close (con);
	  return ERR_WITH_MSG;
	}
      cm_db_close (con);
    }
  return ERR_NO_ERROR;
}

/* the classes of class_info, read once and printed in two sections */
typedef struct cm_class_list
{
  CM_CLASS *cls;
  int count, size;
} CM_CLASS_LIST;

static int
cm_class_list_row (int req, void *arg)
{
  CM_CLASS_LIST *list = (CM_CLASS_LIST *) arg;

  if (list->count == list->size)
    {
      int size = list->size > 0 ? list->size * 2 : 64;
      CM_CLASS *cls = (CM_CLASS *) realloc (list->cls, sizeof (CM_CLASS) * size);
      if (cls == NULL)
	{
	  return -1;
	}
      list->cls = cls;
      list->size = size;
    }
  return cm_class_row (req, &list->cls[list->count++]);
}

typedef struct cm_nvp_arg
{
  nvplist *out;
  const char *name;
} CM_NVP_ARG;

/* adds column 1 of the row under name */
static int
cm_nvp_row (int req, void *arg)
{
  CM_NVP_ARG *a = (CM_NVP_ARG *) arg;
  const char *v = cm_db_str (req, 1);

  nv_add_nvp (a->out, a->name, v ? v : "");
  return 0;
}

/* the direct super- or subclasses of cls: in the order the class holds them for DBA, else in the view's */
static int
cm_db_class_relatives (int con, bool dba, const CM_CLASS * cls, bool supers, nvplist * out, char *_dbmt_error)
{
  char sql[CM_SQL_MAX], q[CM_NAME_MAX * 4], q2[CM_NAME_MAX * 2];
  CM_NVP_ARG arg = { out, supers ? "superclass" : "subclass" };

  if (dba)
    {
      snprintf (sql, sizeof (sql), "SELECT [s].[unique_name] FROM [_db_class] [c], TABLE ([c].[%s]) AS [t] ([s]) "
		"WHERE [c].[unique_name] = '%s'", supers ? "super_classes" : "sub_classes",
		cm_sql_quote (cls->unique_name, q, sizeof (q)));
    }
  else if (supers)
    {
      snprintf (sql, sizeof (sql), "SELECT LOWER ([super_owner_name]) || '.' || [super_class_name] "
		"FROM [db_direct_super_class] WHERE [class_name] = '%s' AND [owner_name] = '%s'",
		cm_sql_quote (cls->name, q, sizeof (q)), cm_sql_quote (cls->owner, q2, sizeof (q2)));
    }
  else
    {
      snprintf (sql, sizeof (sql), "SELECT LOWER ([owner_name]) || '.' || [class_name] "
		"FROM [db_direct_super_class] WHERE [super_class_name] = '%s' AND [super_owner_name] = '%s'",
		cm_sql_quote (cls->name, q, sizeof (q)), cm_sql_quote (cls->owner, q2, sizeof (q2)));
    }
  return cm_db_query (con, sql, cm_nvp_row, &arg, _dbmt_error);
}

int
cm_ts_class_info (nvplist * in, nvplist * out, char *_dbmt_error)
{
  char *dbstatus, *dbname;
  T_DB_SERVICE_MODE db_mode;
  int ha_mode = 0;

  dbstatus = nv_get_val (in, "dbstatus");
  dbname = nv_get_val (in, "_DBNAME");
  if (dbname == NULL)
    {
      return ERR_PARAM_MISSING;
    }

  db_mode = uDatabaseMode (dbname, &ha_mode);
  if (db_mode == DB_SERVICE_MODE_SA)
    {
      sprintf (_dbmt_error, "%s", dbname);
      return ERR_STANDALONE_MODE;
    }

  if (db_mode == DB_SERVICE_MODE_NONE)
    {
      char *uid = nv_get_val (in, "_DBID");
      char *passwd = nv_get_val (in, "_DBPASSWD");
      char *cli_ver_val = nv_get_val (in, "_CLIENT_VERSION");
      return (class_info_sa (dbname, uid, passwd, cli_ver_val, out, _dbmt_error));
    }

  CM_CLASS_LIST list = { NULL, 0, 0 };
  int con = cm_db_login (in, _dbmt_error);
  bool dba;
  int ret = ERR_NO_ERROR;

  if (con < 0)
    {
      return ERR_WITH_MSG;
    }
  dba = cm_db_is_dba (con);
  /* DBA reads the classes in their OID order, the order db_get_all_classes () gave; the view filters by SELECT
   * authorization as db_check_authorization () did */
  if (cm_db_query (con, dba ?
		   "SELECT [c].[unique_name], [c].[owner].[name], [c].[class_name], "
		   "CASE WHEN [c].[is_system_class] = 1 THEN 'YES' ELSE 'NO' END, "
		   "CASE [c].[class_type] WHEN 1 THEN 'VCLASS' ELSE 'CLASS' END FROM [_db_class] [c] "
		   "ORDER BY [c].[class_of]" :
		   "SELECT " CM_UNIQUE_NAME_EXPR ("[is_system_class]", "[owner_name]",
						  "[class_name]") ", [owner_name], "
		   "[class_name], [is_system_class], [class_type] FROM [db_class]", cm_class_list_row, &list,
		   _dbmt_error) < 0)
    {
      ret = ERR_WITH_MSG;
      goto end;
    }

  nv_add_nvp (out, "dbname", dbname);
  for (int section = 0; section < 2; section++)
    {
      nv_add_nvp (out, "open", section == 0 ? "systemclass" : "userclass");
      for (int i = 0; i < list.count; i++)
	{
	  CM_CLASS *cls = &list.cls[i];
	  if (cls->is_system != (section == 0))
	    {
	      continue;
	    }
	  nv_add_nvp (out, "open", "class");
	  nv_add_nvp (out, "classname", cls->unique_name);
	  nv_add_nvp (out, "owner", cls->owner);
	  if (!cls->is_system && cm_db_class_relatives (con, dba, cls, true, out, _dbmt_error) < 0)
	    {
	      ret = ERR_WITH_MSG;
	      goto end;
	    }
	  nv_add_nvp (out, "virtual", cls->is_view ? "view" : "normal");
	  nv_add_nvp (out, "close", "class");
	}
      nv_add_nvp (out, "close", section == 0 ? "systemclass" : "userclass");
    }

  if (cm_db_commit (con, _dbmt_error) < 0)
    {
      ret = ERR_WITH_MSG;
    }

end:
  free (list.cls);
  cm_db_close (con);
  return ret;
}

/* the attributes of a class with what their output needs */
typedef struct cm_attr
{
  char name[CM_NAME_MAX];
  char inherit[CM_NAME_MAX * 2];
  bool is_class, is_shared, not_null, indexed, unique;
  CM_DOMAIN domain;
  CM_DOMAIN_LIST elems;
  char *default_value;
} CM_ATTR;

typedef struct cm_attr_list
{
  CM_ATTR *attr;
  int count, size;
  const CM_CLASS *cls;
} CM_ATTR_LIST;

static int
cm_attr_row (int req, void *arg)
{
  CM_ATTR_LIST *list = (CM_ATTR_LIST *) arg;
  CM_ATTR *a;
  const char *v, *from_owner;

  if (list->count == list->size)
    {
      int size = list->size > 0 ? list->size * 2 : 32;
      CM_ATTR *attr = (CM_ATTR *) realloc (list->attr, sizeof (CM_ATTR) * size);
      if (attr == NULL)
	{
	  return -1;
	}
      list->attr = attr;
      list->size = size;
    }
  a = &list->attr[list->count++];
  memset (a, 0, sizeof (*a));
  snprintf (a->name, sizeof (a->name), "%s", (v = cm_db_str (req, 1)) ? v : "");
  a->is_class = cm_str_eq (cm_db_str (req, 2), "CLASS");
  a->is_shared = cm_str_eq (cm_db_str (req, 2), "SHARED");
  v = cm_db_str (req, 3);
  from_owner = cm_db_str (req, 4);
  if (v == NULL)
    {
      snprintf (a->inherit, sizeof (a->inherit), "%s", list->cls->unique_name);
    }
  else
    {
      char owner[CM_NAME_MAX] = "";
      for (int i = 0; from_owner != NULL && from_owner[i] != '\0' && i < (int) sizeof (owner) - 1; i++)
	{
	  owner[i] = (char) tolower ((unsigned char) from_owner[i]);
	}
      snprintf (a->inherit, sizeof (a->inherit), "%s.%s", owner, v);
    }
  cm_domain_from_row (req, 5, &a->domain);
  v = cm_db_str (req, 9);
  a->default_value = v != NULL ? strdup (v) : NULL;
  a->not_null = cm_str_eq (cm_db_str (req, 10), "NO");
  return 0;
}

static void
cm_attr_list_free (CM_ATTR_LIST * list)
{
  for (int i = 0; i < list->count; i++)
    {
      free (list->attr[i].default_value);
    }
  free (list->attr);
}

/* an index of a class with its key attributes */
typedef struct cm_index
{
  char name[CM_NAME_MAX];
  int rank;			/* the order of the class's constraint list: PK, UNIQUE, REVERSE UNIQUE, INDEX, REVERSE INDEX, FK */
  bool unique;
  char ref_class[CM_NAME_MAX * 2];
  char delete_rule[32], update_rule[32];
  char key[32][CM_NAME_MAX];
  char asc_desc[32][8];
  int key_count;
} CM_INDEX;

typedef struct cm_index_list
{
  CM_INDEX *idx;
  int count, size;
} CM_INDEX_LIST;

static const char *cm_index_type_names[] =
  { "PRIMARY KEY", "UNIQUE", "REVERSE UNIQUE", "INDEX", "REVERSE INDEX", "FOREIGN KEY" };

static int
cm_index_row (int req, void *arg)
{
  CM_INDEX_LIST *list = (CM_INDEX_LIST *) arg;
  const char *name = cm_db_str (req, 1), *v;
  CM_INDEX *idx = list->count > 0 ? &list->idx[list->count - 1] : NULL;

  if (idx == NULL || !cm_str_eq (name, idx->name))
    {
      if (list->count == list->size)
	{
	  int size = list->size > 0 ? list->size * 2 : 16;
	  CM_INDEX *p = (CM_INDEX *) realloc (list->idx, sizeof (CM_INDEX) * size);
	  if (p == NULL)
	    {
	      return -1;
	    }
	  list->idx = p;
	  list->size = size;
	}
      idx = &list->idx[list->count++];
      memset (idx, 0, sizeof (*idx));
      snprintf (idx->name, sizeof (idx->name), "%s", name ? name : "");
      bool is_unique = cm_str_eq (cm_db_str (req, 2), "YES"), is_reverse = cm_str_eq (cm_db_str (req, 3), "YES");
      if (cm_str_eq (cm_db_str (req, 4), "YES"))
	{
	  idx->rank = 0;
	}
      else if (cm_str_eq (cm_db_str (req, 5), "YES"))
	{
	  idx->rank = 5;
	}
      else if (is_unique)
	{
	  idx->rank = is_reverse ? 2 : 1;
	}
      else
	{
	  idx->rank = is_reverse ? 4 : 3;
	}
      idx->unique = idx->rank <= 1;
      if (idx->rank == 5)
	{
	  char owner[CM_NAME_MAX] = "";
	  const char *o = cm_db_str (req, 6);
	  for (int i = 0; o != NULL && o[i] != '\0' && i < (int) sizeof (owner) - 1; i++)
	    {
	      owner[i] = (char) tolower ((unsigned char) o[i]);
	    }
	  snprintf (idx->ref_class, sizeof (idx->ref_class), "%s.%s", owner, (v = cm_db_str (req, 7)) ? v : "");
	  snprintf (idx->delete_rule, sizeof (idx->delete_rule), "%s", (v = cm_db_str (req, 8)) ? v : "");
	  snprintf (idx->update_rule, sizeof (idx->update_rule), "%s", (v = cm_db_str (req, 9)) ? v : "");
	}
    }
  if (idx->key_count < CM_ARRAY_SIZE (idx->key) && (v = cm_db_str (req, 10)) != NULL)
    {
      snprintf (idx->key[idx->key_count], sizeof (idx->key[0]), "%s", v);
      snprintf (idx->asc_desc[idx->key_count], sizeof (idx->asc_desc[0]), "%s", (v = cm_db_str (req, 11)) ? v : "");
      idx->key_count++;
    }
  return 0;
}

/* a method and its argument domains */
typedef struct cm_method_arg
{
  nvplist *out;
  int con;
  const CM_CLASS *cls;
  char *err;
  int failed;
} CM_METHOD_ARG;

typedef struct cm_arg_list
{
  CM_DOMAIN arg[64];
  bool present[64];
  int count;
} CM_ARG_LIST;

static int
cm_arg_row (int req, void *arg)
{
  CM_ARG_LIST *list = (CM_ARG_LIST *) arg;
  int index = cm_db_int (req, 1);

  if (index >= 0 && index < CM_ARRAY_SIZE (list->arg))
    {
      cm_domain_from_row (req, 2, &list->arg[index]);
      list->present[index] = true;
      if (index + 1 > list->count)
	{
	  list->count = index + 1;
	}
    }
  return 0;
}

static int
cm_method_row (int req, void *arg)
{
  CM_METHOD_ARG *m = (CM_METHOD_ARG *) arg;
  const char *name = cm_db_str (req, 1), *type = cm_db_str (req, 2), *from = cm_db_str (req, 3);
  const char *from_owner = cm_db_str (req, 4), *func = cm_db_str (req, 5);
  bool is_class = cm_str_eq (type, "CLASS");
  char inherit[CM_NAME_MAX * 2], sql[CM_SQL_MAX], q1[CM_NAME_MAX * 2];
  char q2[CM_NAME_MAX * 2], q3[CM_NAME_MAX * 2], tname[CM_VALUE_MAX + 1];
  CM_ARG_LIST args;
  CM_DOMAIN_LIST no_elems;

  if (from == NULL)
    {
      snprintf (inherit, sizeof (inherit), "%s", m->cls->unique_name);
    }
  else
    {
      char owner[CM_NAME_MAX] = "";
      for (int i = 0; from_owner != NULL && from_owner[i] != '\0' && i < (int) sizeof (owner) - 1; i++)
	{
	  owner[i] = (char) tolower ((unsigned char) from_owner[i]);
	}
      snprintf (inherit, sizeof (inherit), "%s.%s", owner, from);
    }

  nv_add_nvp (m->out, "open", is_class ? "classmethod" : "method");
  nv_add_nvp (m->out, "name", name ? name : "");
  nv_add_nvp (m->out, "inherit", inherit);

  /* the return domain is argument 0; an argument without a domain printed as void.
   * shortcut: a collection argument prints without its element types; read db_meth_arg_setdomain_elm if one appears */
  memset (&args, 0, sizeof (args));
  memset (&no_elems, 0, sizeof (no_elems));
  snprintf (sql, sizeof (sql), "SELECT [index_of], [data_type], [prec], [scale], "
	    "LOWER ([domain_owner_name]) || '.' || [domain_class_name] FROM [db_meth_arg] WHERE [meth_name] = '%s' "
	    "AND [class_name] = '%s' AND [owner_name] = '%s' AND [meth_type] = '%s' ORDER BY [index_of]",
	    cm_sql_quote (name, q1, sizeof (q1)), cm_sql_quote (m->cls->name, q2, sizeof (q2)),
	    cm_sql_quote (m->cls->owner, q3, sizeof (q3)), type ? type : "");
  if (cm_db_query (m->con, sql, cm_arg_row, &args, m->err) < 0)
    {
      m->failed = 1;
      return -1;
    }
  for (int i = 0; i < (args.count > 0 ? args.count : 1); i++)
    {
      if (args.present[i])
	{
	  cm_full_type_name (&args.arg[i], &no_elems, tname, sizeof (tname));
	  nv_add_nvp (m->out, "argument", tname);
	}
      else
	{
	  nv_add_nvp (m->out, "argument", "void");
	}
    }
  nv_add_nvp (m->out, "function", func ? func : "");
  nv_add_nvp (m->out, "close", is_class ? "classmethod" : "method");
  return 0;
}

/* the INHERIT clause of SHOW CREATE TABLE: "[x] of [dba.p] as [y], ..." */
static int
cm_create_table_row (int req, void *arg)
{
  char **text = (char **) arg;
  const char *v = cm_db_str (req, 2);

  *text = v != NULL ? strdup (v) : NULL;
  return 0;
}

/* an identifier "[x]" at *p (brackets doubled inside), copied to out; *p moves past it */
static bool
cm_scan_identifier (const char **p, char *out, size_t size)
{
  const char *s = *p;
  size_t n = 0;

  if (*s != '[')
    {
      return false;
    }
  for (s++; *s != '\0'; s++)
    {
      if (*s == ']')
	{
	  if (s[1] != ']')
	    {
	      break;
	    }
	  s++;
	}
      if (n + 1 < size)
	{
	  out[n++] = *s;
	}
    }
  out[n] = '\0';
  if (*s != ']')
    {
      return false;
    }
  *p = s + 1;
  return true;
}

/*
 * cm_db_resolutions () - the resolutions of a class, from SHOW CREATE TABLE.
 *   shortcut: SHOW CREATE TABLE writes a class attribute's resolution as it writes an attribute's, so every one prints
 *   as a resolution; read the class's representation over a server call if CM ever shows class resolutions apart.
 */
static int
cm_db_resolutions (int con, const CM_CLASS * cls, nvplist * out, char *_dbmt_error)
{
  char sql[CM_SQL_MAX], q[CM_NAME_MAX * 4];
  char *text = NULL;
  const char *p;

  snprintf (sql, sizeof (sql), "SHOW CREATE TABLE [%s]", cm_sql_quote (cls->unique_name, q, sizeof (q)));
  if (cm_db_query (con, sql, cm_create_table_row, &text, _dbmt_error) < 0)
    {
      return -1;
    }
  /* the clause comes after the table's parenthesized body, outside any quoted text */
  p = text;
  for (bool in_quote = false; p != NULL && *p != '\0'; p++)
    {
      if (*p == '\'')
	{
	  in_quote = !in_quote;
	}
      else if (!in_quote && strncmp (p, " INHERIT [", 10) == 0)
	{
	  break;
	}
    }
  if (p != NULL && *p != '\0')
    {
      p += 9;
      while (*p == '[')
	{
	  char name[CM_NAME_MAX], cls_name[CM_NAME_MAX * 2], alias[CM_NAME_MAX] = "";

	  if (!cm_scan_identifier (&p, name, sizeof (name)) || strncmp (p, " of ", 4) != 0)
	    {
	      break;
	    }
	  p += 4;
	  if (!cm_scan_identifier (&p, cls_name, sizeof (cls_name)))
	    {
	      break;
	    }
	  if (strncmp (p, " as ", 4) == 0)
	    {
	      p += 4;
	      if (!cm_scan_identifier (&p, alias, sizeof (alias)))
		{
		  break;
		}
	    }
	  nv_add_nvp (out, "open", "resolution");
	  nv_add_nvp (out, "name", name);
	  nv_add_nvp (out, "classname", cls_name);
	  nv_add_nvp (out, "alias", alias);
	  nv_add_nvp (out, "close", "resolution");
	  if (strncmp (p, ", ", 2) != 0)
	    {
	      break;
	    }
	  p += 2;
	}
    }
  free (text);
  return 0;
}

typedef struct cm_name_list
{
  char (*name)[CM_NAME_MAX];
  int count, size;
} CM_NAME_LIST;

static int
cm_name_row (int req, void *arg)
{
  CM_NAME_LIST *list = (CM_NAME_LIST *) arg;
  const char *v = cm_db_str (req, 1);

  if (list->count == list->size)
    {
      int size = list->size > 0 ? list->size * 2 : 32;
      char (*p)[CM_NAME_MAX] = (char (*)[CM_NAME_MAX]) realloc (list->name, sizeof (list->name[0]) * size);
      if (p == NULL)
	{
	  return -1;
	}
      list->name = p;
      list->size = size;
    }
  snprintf (list->name[list->count++], sizeof (list->name[0]), "%s", v ? v : "");
  return 0;
}

/* the NOT NULL constraint name sm_produce_constraint_name () gives */
static void
cm_not_null_name (const CM_CLASS * cls, const char *attr, char *out, size_t size)
{
  snprintf (out, size, "n_%.*s_%.*s", (int) (size / 2 - 2), cls->name, (int) (size / 2 - 2), attr);
}

/*
 * cm_db_default_is_expr () - whether the default of attribute a is a default expression. The catalog writes the
 *   expression's name, which a character column can also have as its literal default: SHOW CREATE TABLE tells them
 *   apart (DEFAULT SYS_DATE, DEFAULT 'SYS_DATE'), read once into *create_table when needed.
 */
static bool
cm_db_default_is_expr (int con, const CM_CLASS * cls, const CM_ATTR * a, char **create_table)
{
  char sql[CM_SQL_MAX], q[CM_NAME_MAX * 4], def[CM_SQL_MAX / 2], err[ERROR_MSG_SIZE];

  if (a->default_value == NULL || !cm_is_default_expr (a->default_value))
    {
      return false;
    }
  if (!cm_str_eq (a->domain.type, "CHAR") && !cm_str_eq (a->domain.type, "STRING"))
    {
      return true;
    }
  if (*create_table == NULL)
    {
      snprintf (sql, sizeof (sql), "SHOW CREATE TABLE [%s]", cm_sql_quote (cls->unique_name, q, sizeof (q)));
      if (cm_db_query (con, sql, cm_create_table_row, create_table, err) < 0 || *create_table == NULL)
	{
	  return true;
	}
    }
  return !(cm_column_definition (*create_table, a->name, def, sizeof (def)) && strstr (def, " DEFAULT '") != NULL);
}

/*
 * cm_db_class_detail () - what _op_get_detailed_class_info () printed for the class: its header, class attributes,
 *   attributes, class methods, methods, method files, resolutions, constraints and query specs.
 */
static int
cm_db_class_detail (int con, const CM_CLASS * cls, const char *dbname, nvplist * out, char *_dbmt_error)
{
  char sql[CM_SQL_MAX], qn[CM_NAME_MAX * 2], qo[CM_NAME_MAX * 2];
  char value[CM_VALUE_MAX + 1], name[CM_NAME_MAX * 3];
  CM_ATTR_LIST attrs = { NULL, 0, 0, cls };
  CM_INDEX_LIST indexes = { NULL, 0, 0 };
  CM_NAME_LIST not_null = { NULL, 0, 0 };
  CM_NVP_ARG nvp;
  CM_METHOD_ARG marg = { out, con, cls, _dbmt_error, 0 };
  bool dba = cm_db_is_dba (con);
  char *create_table = NULL;
  int ret = -1;

  cm_sql_quote (cls->name, qn, sizeof (qn));
  cm_sql_quote (cls->owner, qo, sizeof (qo));

  nv_add_nvp (out, "open", "classinfo");
  nv_add_nvp (out, "dbname", dbname);
  nv_add_nvp (out, "classname", cls->unique_name);
  nv_add_nvp (out, "type", cls->is_system ? "system" : "user");
  nv_add_nvp (out, "owner", cls->owner);
  if (cm_db_class_relatives (con, dba, cls, true, out, _dbmt_error) < 0
      || cm_db_class_relatives (con, dba, cls, false, out, _dbmt_error) < 0)
    {
      goto end;
    }
  nv_add_nvp (out, "virtual", cls->is_view ? "view" : "normal");

  /* class attributes first, then the attributes and shared attributes in their definition order */
  snprintf (sql, sizeof (sql), "SELECT [a].[attr_name], [a].[attr_type], [a].[from_class_name], [a].[from_owner_name], "
	    "[a].[data_type], [a].[prec], [a].[scale], "
	    "NVL ((SELECT " CM_UNIQUE_NAME_EXPR ("[d].[is_system_class]", "[d].[owner_name]", "[d].[class_name]")
	    " FROM [db_class] [d] WHERE [d].[class_name] = [a].[domain_class_name] "
	    "AND [d].[owner_name] = [a].[domain_owner_name]), "
	    "LOWER ([a].[domain_owner_name]) || '.' || [a].[domain_class_name]), "
	    "[a].[default_value], [a].[is_nullable] FROM [db_attribute] [a] "
	    "WHERE [a].[class_name] = '%s' AND [a].[owner_name] = '%s' "
	    "ORDER BY CASE [a].[attr_type] WHEN 'CLASS' THEN 0 ELSE 1 END, [a].[def_order]", qn, qo);
  if (cm_db_query (con, sql, cm_attr_row, &attrs, _dbmt_error) < 0)
    {
      goto end;
    }

  /* the indexes in the order of the class's constraint list, each with its key attributes in key order */
  snprintf (sql, sizeof (sql), "SELECT [i].[index_name], [i].[is_unique], [i].[is_reverse], [i].[is_primary_key], "
	    "[i].[is_foreign_key], [i].[referential_index_class_owner_name], [i].[referential_index_class_name], "
	    "[i].[delete_rule], [i].[update_rule], [k].[key_attr_name], [k].[asc_desc] "
	    "FROM [db_index] [i] LEFT OUTER JOIN [db_index_key] [k] ON [k].[index_name] = [i].[index_name] "
	    "AND [k].[class_name] = [i].[class_name] AND [k].[owner_name] = [i].[owner_name] "
	    "WHERE [i].[class_name] = '%s' AND [i].[owner_name] = '%s' "
	    "ORDER BY CASE WHEN [i].[is_primary_key] = 'YES' THEN 0 WHEN [i].[is_foreign_key] = 'YES' THEN 5 "
	    "WHEN [i].[is_unique] = 'YES' THEN (CASE WHEN [i].[is_reverse] = 'YES' THEN 2 ELSE 1 END) "
	    "WHEN [i].[is_reverse] = 'YES' THEN 4 ELSE 3 END, [i].[created_time], [i].[index_name], [k].[key_order]",
	    qn, qo);
  if (cm_db_query (con, sql, cm_index_row, &indexes, _dbmt_error) < 0)
    {
      goto end;
    }
  /* DBA reads the order the class holds its constraints in; the view's order by kind is the order of the kinds */
  if (dba && indexes.count > 1)
    {
      CM_NAME_LIST order = { NULL, 0, 0 };
      int next = 0;

      snprintf (sql, sizeof (sql), "SELECT [i].[index_name] FROM [_db_class] [c], TABLE ([c].[indexes]) AS [t] ([i]) "
		"WHERE [c].[unique_name] = '%s'", cm_sql_quote (cls->unique_name, name, sizeof (name)));
      if (cm_db_query (con, sql, cm_name_row, &order, _dbmt_error) < 0)
	{
	  free (order.name);
	  goto end;
	}
      for (int o = 0; o < order.count; o++)
	{
	  for (int i = next; i < indexes.count; i++)
	    {
	      if (strcmp (indexes.idx[i].name, order.name[o]) == 0)
		{
		  CM_INDEX t = indexes.idx[i];
		  memmove (&indexes.idx[next + 1], &indexes.idx[next], sizeof (CM_INDEX) * (i - next));
		  indexes.idx[next++] = t;
		  break;
		}
	    }
	}
      free (order.name);
    }
  for (int i = 0; i < indexes.count; i++)
    {
      for (int k = 0; k < indexes.idx[i].key_count; k++)
	{
	  for (int a = 0; a < attrs.count; a++)
	    {
	      if (!attrs.attr[a].is_class && strcmp (attrs.attr[a].name, indexes.idx[i].key[k]) == 0)
		{
		  attrs.attr[a].indexed = true;
		  attrs.attr[a].unique = attrs.attr[a].unique || indexes.idx[i].unique;
		}
	    }
	}
    }

  for (int i = 0; i < attrs.count; i++)
    {
      CM_ATTR *a = &attrs.attr[i];

      if (cm_is_set_type (a->domain.type))
	{
	  snprintf (sql, sizeof (sql), "SELECT [e].[data_type], [e].[prec], [e].[scale], "
		    "NVL ((SELECT " CM_UNIQUE_NAME_EXPR ("[d].[is_system_class]", "[d].[owner_name]",
							 "[d].[class_name]")
		    " FROM [db_class] [d] WHERE [d].[class_name] = [e].[domain_class_name] "
		    "AND [d].[owner_name] = [e].[domain_owner_name]), "
		    "LOWER ([e].[domain_owner_name]) || '.' || [e].[domain_class_name]) FROM [db_attr_setdomain_elm] [e] "
		    "WHERE [e].[attr_name] = '%s' AND [e].[class_name] = '%s' AND [e].[owner_name] = '%s' "
		    "AND [e].[attr_type] = '%s'", cm_sql_quote (a->name, name, sizeof (name)), qn, qo,
		    a->is_class ? "CLASS" : (a->is_shared ? "SHARED" : "INSTANCE"));
	  if (cm_db_query (con, sql, cm_domain_list_row, &a->elems, _dbmt_error) < 0)
	    {
	      goto end;
	    }
	}
      nv_add_nvp (out, "open", a->is_class ? "classattribute" : "attribute");
      nv_add_nvp (out, "name", a->name);
      cm_full_type_name (&a->domain, &a->elems, value, sizeof (value));
      nv_add_nvp (out, "type", value);
      nv_add_nvp (out, "inherit", a->inherit);
      nv_add_nvp (out, "indexed", a->indexed ? "y" : "n");
      nv_add_nvp (out, "notnull", a->not_null ? "y" : "n");
      nv_add_nvp (out, "shared", a->is_shared ? "y" : "n");
      nv_add_nvp (out, "unique", a->unique ? "y" : "n");
      cm_default_string (&a->domain, &a->elems, a->default_value, cm_db_default_is_expr (con, cls, a, &create_table),
			 value, sizeof (value));
      nv_add_nvp (out, "default", value);
      nv_add_nvp (out, "close", a->is_class ? "classattribute" : "attribute");
    }

  /* class methods, then methods */
  snprintf (sql, sizeof (sql), "SELECT [meth_name], [meth_type], [from_class_name], [from_owner_name], [func_name] "
	    "FROM [db_method] WHERE [class_name] = '%s' AND [owner_name] = '%s' "
	    "ORDER BY CASE [meth_type] WHEN 'CLASS' THEN 0 ELSE 1 END", qn, qo);
  if (cm_db_query (con, sql, cm_method_row, &marg, _dbmt_error) < 0)
    {
      goto end;
    }

  nvp.out = out;
  nvp.name = "methodfile";
  snprintf (sql, sizeof (sql),
	    "SELECT [path_name] FROM [db_meth_file] WHERE [class_name] = '%s' AND [owner_name] = '%s'", qn, qo);
  if (cm_db_query (con, sql, cm_nvp_row, &nvp, _dbmt_error) < 0)
    {
      goto end;
    }

  /* only a class with superclasses has resolutions */
  if (!cls->is_view && !cls->is_system)
    {
      int supers = 0;
      snprintf (sql, sizeof (sql), "SELECT COUNT (*) FROM [db_direct_super_class] WHERE [class_name] = '%s' "
		"AND [owner_name] = '%s'", qn, qo);
      if (cm_db_query (con, sql, cm_row_count, &supers, _dbmt_error) < 0
	  || (supers > 0 && cm_db_resolutions (con, cls, out, _dbmt_error) < 0))
	{
	  goto end;
	}
    }

  for (int i = 0; i < indexes.count; i++)
    {
      CM_INDEX *idx = &indexes.idx[i];

      nv_add_nvp (out, "open", "constraint");
      nv_add_nvp (out, "type", cm_index_type_names[idx->rank]);
      nv_add_nvp (out, "name", idx->name);
      for (int k = 0; k < idx->key_count; k++)
	{
	  nv_add_nvp (out, "attribute", idx->key[k]);
	}
      if (idx->rank == 1 || idx->rank == 3)
	{
	  for (int k = 0; k < idx->key_count; k++)
	    {
	      snprintf (value, sizeof (value), "%s %s", idx->key[k], idx->asc_desc[k]);
	      nv_add_nvp (out, "rule", value);
	    }
	}
      if (idx->rank == 5)
	{
	  snprintf (value, sizeof (value), "REFERENCES %s", idx->ref_class);
	  nv_add_nvp (out, "rule", value);
	  snprintf (value, sizeof (value), "ON DELETE %s", idx->delete_rule);
	  nv_add_nvp (out, "rule", value);
	  snprintf (value, sizeof (value), "ON UPDATE %s", idx->update_rule);
	  nv_add_nvp (out, "rule", value);
	}
      nv_add_nvp (out, "close", "constraint");
    }

  /* the NOT NULL constraints follow the class's attribute list, which DBA reads; others get the definition order */
  if (dba)
    {
      snprintf (sql, sizeof (sql), "SELECT [a].[attr_name] FROM [_db_class] [c], TABLE ([c].[inst_attrs]) AS [t] ([a]) "
		"WHERE [c].[unique_name] = '%s' AND [a].[is_nullable] = 0",
		cm_sql_quote (cls->unique_name, name, sizeof (name)));
      if (cm_db_query (con, sql, cm_name_row, &not_null, _dbmt_error) < 0)
	{
	  goto end;
	}
    }
  else
    {
      for (int i = 0; i < attrs.count; i++)
	{
	  if (!attrs.attr[i].is_class && !attrs.attr[i].is_shared && attrs.attr[i].not_null)
	    {
	      CM_NAME_LIST *l = &not_null;
	      if (l->count == l->size)
		{
		  int size = l->size > 0 ? l->size * 2 : 32;
		  char (*p)[CM_NAME_MAX] = (char (*)[CM_NAME_MAX]) realloc (l->name, sizeof (l->name[0]) * size);
		  if (p == NULL)
		    {
		      goto end;
		    }
		  l->name = p;
		  l->size = size;
		}
	      snprintf (l->name[l->count++], sizeof (l->name[0]), "%s", attrs.attr[i].name);
	    }
	}
    }
  for (int i = 0; i < not_null.count; i++)
    {
      cm_not_null_name (cls, not_null.name[i], value, sizeof (value));
      nv_add_nvp (out, "open", "constraint");
      nv_add_nvp (out, "type", "NOT NULL");
      nv_add_nvp (out, "name", value);
      nv_add_nvp (out, "attribute", not_null.name[i]);
      nv_add_nvp (out, "close", "constraint");
    }

  if (cls->is_view)
    {
      nvp.name = "queryspec";
      snprintf (sql, sizeof (sql), "SELECT [vclass_def] FROM [db_vclass] WHERE [vclass_name] = '%s' "
		"AND [owner_name] = '%s'", qn, qo);
      if (cm_db_query (con, sql, cm_nvp_row, &nvp, _dbmt_error) < 0)
	{
	  goto end;
	}
    }

  nv_add_nvp (out, "close", "classinfo");
  ret = 0;

end:
  cm_attr_list_free (&attrs);
  free (indexes.idx);
  free (not_null.name);
  free (create_table);
  return ret;
}

int
cm_ts_class (nvplist * in, nvplist * out, char *_dbmt_error)
{
  char *dbname;
  int ha_mode = 0, con, ret = ERR_NO_ERROR;
  T_DB_SERVICE_MODE db_mode;
  CM_CLASS cls;

  dbname = nv_get_val (in, "_DBNAME");
  if (dbname == NULL)
    {
      return ERR_PARAM_MISSING;
    }

  db_mode = uDatabaseMode (dbname, &ha_mode);
  if (db_mode != DB_SERVICE_MODE_CS)
    {
      sprintf (_dbmt_error, "%s", dbname);
      return db_mode == DB_SERVICE_MODE_SA ? ERR_STANDALONE_MODE : ERR_DB_INACTIVE;
    }

  if ((con = cm_db_login (in, _dbmt_error)) < 0)
    {
      return ERR_WITH_MSG;
    }
  if (cm_db_find_class (con, nv_get_val (in, "classname"), &cls, _dbmt_error) < 0
      || cm_db_class_detail (con, &cls, dbname, out, _dbmt_error) < 0 || cm_db_commit (con, _dbmt_error) < 0)
    {
      ret = ERR_WITH_MSG;
    }
  cm_db_close (con);
  return ret;
}

/* a trigger as op_get_trigger_information () printed it, from the columns of CCI_SCH_TRIGGER */
static int
cm_trigger_row (int req, void *arg)
{
  nvplist *res = (nvplist *) arg;
  const char *name = cm_db_str (req, 1), *status = cm_db_str (req, 2), *event = cm_db_str (req, 3);
  const char *target = cm_db_str (req, 4), *attr = cm_db_str (req, 5), *action_time = cm_db_str (req, 6);
  const char *action = cm_db_str (req, 7), *condition_time = cm_db_str (req, 9), *condition = cm_db_str (req, 10);
  const char *comment = cm_db_str (req, 11);
  static const char *events[] = { "UPDATE", "STATEMENT_UPDATE", "DELETE", "STATEMENT_DELETE", "INSERT",
    "STATEMENT_INSERT", "COMMIT", "ROLLBACK"
  };
  double priority = 0;
  float fpriority = 0;
  int ind;
  char buf[64];

  nv_add_nvp (res, "open", "triggerinfo");
  nv_add_nvp (res, "name", name ? name : "");
  if (condition_time != NULL && condition_time[0] != '\0')
    {
      nv_add_nvp (res, "conditiontime", condition_time);
    }
  for (int i = 0; i < CM_ARRAY_SIZE (events); i++)
    {
      if (cm_str_eq (event, events[i]))
	{
	  snprintf (buf, sizeof (buf), "%s", event);
	  for (char *p = buf; *p != '\0'; p++)
	    {
	      *p = (*p == '_') ? ' ' : *p;
	    }
	  nv_add_nvp (res, "eventtype", buf);
	}
    }
  if (action != NULL && action[0] != '\0')
    {
      nv_add_nvp (res, "action", action);
    }
  if (target != NULL && target[0] != '\0')
    {
      nv_add_nvp (res, "target_class", target);
    }
  if (attr != NULL && attr[0] != '\0')
    {
      nv_add_nvp (res, "target_att", attr);
    }
  if (condition != NULL && condition[0] != '\0')
    {
      nv_add_nvp (res, "condition", condition);
    }
  if (action_time != NULL && action_time[0] != '\0')
    {
      nv_add_nvp (res, "actiontime", action_time);
    }
  if (status != NULL && status[0] != '\0')
    {
      nv_add_nvp (res, "status", status);
    }
  if (cci_get_data (req, 8, CCI_A_TYPE_FLOAT, &fpriority, &ind) == 0 && ind >= 0)
    {
      priority = fpriority;
    }
  snprintf (buf, sizeof (buf) - 1, "%4.5f", priority);
  nv_add_nvp (res, "priority", buf);
  if (comment != NULL && comment[0] != '\0')
    {
      nv_add_nvp (res, "comment", comment);
    }
  nv_add_nvp (res, "close", "triggerinfo");
  return 0;
}

int
cm_ts_get_triggerinfo (nvplist * req, nvplist * res, char *_dbmt_error)
{
  T_DB_SERVICE_MODE db_mode;
  char *dbname;
  int ha_mode = 0, con, sch;
  T_CCI_ERROR err;

  dbname = nv_get_val (req, "_DBNAME");
  if (dbname == NULL)
    {
      return ERR_PARAM_MISSING;
    }

  db_mode = uDatabaseMode (dbname, &ha_mode);
  if (db_mode == DB_SERVICE_MODE_SA)
    {
      sprintf (_dbmt_error, "%s", dbname);
      return ERR_STANDALONE_MODE;
    }

  if (db_mode == DB_SERVICE_MODE_NONE)
    {
      /* use ts_get_triggerinfo_sa funtion */
      char *uid;
      char *password;
      uid = nv_get_val (req, "_DBID");
      password = nv_get_val (req, "_DBPASSWD");
      return (trigger_info_sa (dbname, uid, password, res, _dbmt_error));
    }

  if ((con = cm_db_login (req, _dbmt_error)) < 0)
    {
      return ERR_WITH_MSG;
    }
  /* every trigger the login can see, in the order db_find_all_triggers () gives */
  sch = cci_schema_info (con, CCI_SCH_TRIGGER, NULL, NULL, CCI_CLASS_NAME_PATTERN_MATCH, &err);
  if (sch < 0)
    {
      cm_db_error (&err, _dbmt_error);
      cm_db_close (con);
      return ERR_WITH_MSG;
    }

  nv_add_nvp (res, "dbname", dbname);
  nv_add_nvp (res, "open", "triggerlist");
  while (cci_cursor (sch, 1, CCI_CURSOR_CURRENT, &err) == CCI_ER_NO_ERROR)
    {
      if (cci_fetch (sch, &err) < 0)
	{
	  cm_db_error (&err, _dbmt_error);
	  cci_close_req_handle (sch);
	  cm_db_close (con);
	  return ERR_WITH_MSG;
	}
      (void) cm_trigger_row (sch, res);
    }
  nv_add_nvp (res, "close", "triggerlist");
  cci_close_req_handle (sch);
  cm_db_close (con);
  return ERR_NO_ERROR;
}

/* the privileges of bits as a GRANT names them */
static void
cm_auth_list (int bits, char *out, size_t size)
{
  size_t n = 0;

  out[0] = '\0';
  for (int i = 0; i < CM_ARRAY_SIZE (cm_auth_names); i++)
    {
      if ((bits & cm_auth_names[i].bit) != 0 && n < size)
	{
	  n += (size_t) snprintf (out + n, size - n, "%s%s", n > 0 ? ", " : "", cm_auth_names[i].name);
	}
    }
}

/* grants the privileges of an authorization entry (DB_AUTH bits, the grant option ones shifted by 8) as db_grant ()
 * did, ignoring a refused grant */
static void
cm_db_grant (int con, const char *user, const char *class_name, int anum)
{
  char sql[CM_SQL_MAX], privs[128];
  T_CCI_ERROR err;

  cm_auth_list (anum & CM_AUTH_ALL, privs, sizeof (privs));
  if (privs[0] == '\0')
    {
      return;
    }
  snprintf (sql, sizeof (sql), "GRANT %s ON [%s] TO [%s]", privs, class_name, user);
  if (cm_db_exec (con, sql, &err) < 0)
    {
      return;
    }
  cm_auth_list ((anum >> 8) & CM_AUTH_ALL, privs, sizeof (privs));
  if (privs[0] != '\0')
    {
      snprintf (sql, sizeof (sql), "GRANT %s ON [%s] TO [%s] WITH GRANT OPTION", privs, class_name, user);
      (void) cm_db_exec (con, sql, &err);
    }
}

/* a member-list statement for each name of section in req; stop_on_error as db_add_member () failures were */
static int
cm_db_members (int con, nvplist * req, const char *section, const char *fmt, const char *user, bool stop_on_error,
	       char *_dbmt_error)
{
  int sect, sect_len;
  char *tval, sql[CM_SQL_MAX];
  T_CCI_ERROR err;

  nv_locate (req, section, &sect, &sect_len);
  for (int i = 0; sect >= 0 && i < sect_len; ++i)
    {
      nv_lookup (req, sect + i, NULL, &tval);
      if (tval == NULL)
	{
	  continue;
	}
      /* fmt names the group first, the member second */
      snprintf (sql, sizeof (sql), fmt, strcmp (section, "groups") == 0 ? tval : user,
		strcmp (section, "groups") == 0 ? user : tval);
      if (cm_db_exec (con, sql, &err) < 0 && stop_on_error && err.err_code != ER_AU_INVALID_USER)
	{
	  cm_db_error (&err, _dbmt_error);
	  return -1;
	}
    }
  return 0;
}

/* the grants of the authorization section of req, skipping a class that is not there and, if skip_system, a system
 * class */
static int
cm_db_grants (int con, nvplist * req, const char *user, bool skip_system, char *_dbmt_error)
{
  int sect, sect_len;
  char *tval, *sval;
  CM_CLASS cls;
  char err[ERROR_MSG_SIZE];

  nv_locate (req, "authorization", &sect, &sect_len);
  for (int i = 0; sect >= 0 && i < sect_len; ++i)
    {
      nv_lookup (req, sect + i, &sval, &tval);
      if (cm_db_find_class (con, sval, &cls, err) < 0 || (skip_system && cls.is_system) || tval == NULL
	  || atoi (tval) == 0)
	{
	  continue;
	}
      cm_db_grant (con, user, cls.unique_name, atoi (tval));
    }
  return 0;
}

int
cm_ts_update_user (nvplist * req, nvplist * res, char *_dbmt_error)
{
  int ha_mode = 0, con, sect, sect_len;
  T_DB_SERVICE_MODE db_mode;
  const char *db_name, *new_db_user_name, *new_db_user_pass;
  char sql[CM_SQL_MAX], q[CM_NAME_MAX * 4], qp[ERROR_MSG_SIZE];
  CM_NAME_LIST groups = { NULL, 0, 0 };
  T_CCI_ERROR err;

  db_name = nv_get_val (req, "_DBNAME");
  new_db_user_name = nv_get_val (req, "username");
  new_db_user_pass = nv_get_val (req, "userpass");

  if (db_name == NULL)
    {
      return ERR_WITH_MSG;
    }

  db_mode = uDatabaseMode ((char *) db_name, &ha_mode);
  if (db_mode != DB_SERVICE_MODE_CS)
    {
      sprintf (_dbmt_error, "%s", db_name);
      return db_mode == DB_SERVICE_MODE_SA ? ERR_STANDALONE_MODE : ERR_DB_INACTIVE;
    }

  if ((con = cm_db_login (req, _dbmt_error)) < 0)
    {
      return ERR_WITH_MSG;
    }

  /* the user's groups; db_find_user () refused a user that is not there */
  snprintf (sql, sizeof (sql), "SELECT [g] FROM [db_user] [u], TABLE ([u].[direct_groups]) AS [t] ([g]) "
	    "WHERE [u].[name] = UPPER ('%s')", cm_sql_quote (new_db_user_name, q, sizeof (q)));
  int found = 0;
  char sql2[CM_SQL_MAX];
  snprintf (sql2, sizeof (sql2), "SELECT COUNT (*) FROM [db_user] WHERE [name] = UPPER ('%s')", q);
  if (cm_db_query (con, sql2, cm_row_count, &found, _dbmt_error) < 0)
    {
      goto error_return;
    }
  if (found == 0)
    {
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "User \"%s\" is invalid.", new_db_user_name ? new_db_user_name : "");
      goto error_return;
    }
  if (cm_db_query (con, sql, cm_name_row, &groups, _dbmt_error) < 0)
    {
      goto error_return;
    }

  if (new_db_user_pass != NULL)
    {				/* if password need to be changed ... */
      if (uStringEqual (new_db_user_pass, "__NULL__"))
	{
	  new_db_user_pass = "";
	}
      snprintf (sql, sizeof (sql), "ALTER USER [%s] PASSWORD '%s'", new_db_user_name,
		cm_sql_quote (new_db_user_pass, qp, sizeof (qp)));
      if (cm_db_exec (con, sql, &err) < 0)
	{
	  cm_db_error (&err, _dbmt_error);
	  goto error_return;
	}
    }

  /* the user ends in the groups of the request that exist, as when it left all its groups and joined those; only the
   * memberships that change are changed, each with the login's authority */
  nv_locate (req, "groups", &sect, &sect_len);
  for (int pass = 0; pass < 2; pass++)
    {
      int count = pass == 0 ? groups.count : (sect >= 0 ? sect_len : 0);
      for (int i = 0; i < count; i++)
	{
	  char *g = NULL;
	  bool keep = false;
	  int n = 0;

	  if (pass == 0)
	    {
	      g = groups.name[i];
	      for (int j = 0; sect >= 0 && j < sect_len && !keep; j++)
		{
		  char *tval;
		  nv_lookup (req, sect + j, NULL, &tval);
		  keep = cm_str_ieq (tval, g);
		}
	    }
	  else
	    {
	      nv_lookup (req, sect + i, NULL, &g);
	      for (int j = 0; g != NULL && j < groups.count && !keep; j++)
		{
		  keep = cm_str_ieq (groups.name[j], g);
		}
	      snprintf (sql2, sizeof (sql2), "SELECT COUNT (*) FROM [db_user] WHERE [name] = UPPER ('%s')",
			cm_sql_quote (g, qp, sizeof (qp)));
	      if (g == NULL || keep || cm_db_query (con, sql2, cm_row_count, &n, _dbmt_error) < 0 || n == 0)
		{
		  continue;
		}
	    }
	  if (keep)
	    {
	      continue;
	    }
	  snprintf (sql, sizeof (sql), "ALTER USER [%s] %s MEMBERS [%s]", g, pass == 0 ? "DROP" : "ADD",
		    new_db_user_name);
	  if (cm_db_exec (con, sql, &err) < 0)
	    {
	      cm_db_error (&err, _dbmt_error);
	      goto error_return;
	    }
	}
    }

  /* the member sections remove and add members of this group */
  if (cm_db_members (con, req, "removemembers", "ALTER USER [%s] DROP MEMBERS [%s]", new_db_user_name, true,
		     _dbmt_error) < 0
      || cm_db_members (con, req, "addmembers", "ALTER USER [%s] ADD MEMBERS [%s]", new_db_user_name, true,
			_dbmt_error) < 0)
    {
      goto error_return;
    }

  /* add authorization info: the user's privileges on user classes are replaced */
  nv_locate (req, "authorization", &sect, &sect_len);
  if (sect >= 0)
    {
      CM_NAME_LIST classes = { NULL, 0, 0 };

      snprintf (sql, sizeof (sql), "SELECT DISTINCT LOWER ([a].[owner_name]) || '.' || [a].[object_name] "
		"FROM [db_auth] [a], [db_class] [c] WHERE [a].[grantee_name] = UPPER ('%s') "
		"AND [a].[object_type] IN ('CLASS', 'VCLASS') AND [c].[class_name] = [a].[object_name] "
		"AND [c].[owner_name] = [a].[owner_name] AND [c].[is_system_class] = 'NO'", q);
      if (cm_db_query (con, sql, cm_name_row, &classes, _dbmt_error) < 0)
	{
	  free (classes.name);
	  goto error_return;
	}
      for (int i = 0; i < classes.count; i++)
	{
	  snprintf (sql, sizeof (sql), "REVOKE ALL PRIVILEGES ON [%s] FROM [%s]", classes.name[i], new_db_user_name);
	  (void) cm_db_exec (con, sql, &err);
	}
      free (classes.name);
      (void) cm_db_grants (con, req, new_db_user_name, true, _dbmt_error);
    }

  if (cm_db_commit (con, _dbmt_error) < 0)
    {
      goto error_return;
    }
  free (groups.name);
  cm_db_close (con);
  return ERR_NO_ERROR;

error_return:
  free (groups.name);
  cm_db_close (con);
  return ERR_WITH_MSG;
}

int
cm_ts_create_user (nvplist * req, nvplist * res, char *_dbmt_error)
{
  char *dbname;
  int ha_mode = 0, con;
  T_DB_SERVICE_MODE db_mode;
  const char *new_db_user_name, *new_db_user_pass;
  char sql[CM_SQL_MAX], qp[ERROR_MSG_SIZE];
  T_CCI_ERROR err;

  dbname = nv_get_val (req, "_DBNAME");
  if (dbname == NULL)
    {
      return ERR_PARAM_MISSING;
    }

  db_mode = uDatabaseMode (dbname, &ha_mode);
  if (db_mode != DB_SERVICE_MODE_CS)
    {
      sprintf (_dbmt_error, "%s", dbname);
      return db_mode == DB_SERVICE_MODE_SA ? ERR_STANDALONE_MODE : ERR_DB_INACTIVE;
    }

  if ((con = cm_db_login (req, _dbmt_error)) < 0)
    {
      return ERR_WITH_MSG;
    }
  new_db_user_name = nv_get_val (req, "username");
  new_db_user_pass = nv_get_val (req, "userpass");

  if (uStringEqual (new_db_user_pass, "__NULL__"))
    new_db_user_pass = "";

  /* create the user with its password at once: enable_account_policy refuses a user without one */
  snprintf (sql, sizeof (sql), "CREATE USER [%s] PASSWORD '%s'", new_db_user_name ? new_db_user_name : "",
	    cm_sql_quote (new_db_user_pass, qp, sizeof (qp)));
  if (cm_db_exec (con, sql, &err) < 0)
    {
      cm_db_error (&err, _dbmt_error);
      cm_db_close (con);
      return ERR_WITH_MSG;
    }

  /* make itself a member of other groups, add members to this group: a refusal is ignored, as before */
  (void) cm_db_members (con, req, "groups", "ALTER USER [%s] ADD MEMBERS [%s]", new_db_user_name, false, _dbmt_error);
  (void) cm_db_members (con, req, "addmembers", "ALTER USER [%s] ADD MEMBERS [%s]", new_db_user_name, false,
			_dbmt_error);
  (void) cm_db_grants (con, req, new_db_user_name, false, _dbmt_error);

  if (cm_db_commit (con, _dbmt_error) < 0)
    {
      cm_db_close (con);
      return ERR_WITH_MSG;
    }
  cm_db_close (con);
  return ERR_NO_ERROR;
}

/* the users and the grants each holds: name, then grantor and class of each grant with its privileges */
typedef struct cm_user_out
{
  nvplist *out;
  int con;
  bool dba;
  char *err;
} CM_USER_OUT;

typedef struct cm_grant
{
  char grantor[CM_NAME_MAX];
  char cls[CM_NAME_MAX * 2];
  int bits;
} CM_GRANT;

typedef struct cm_grant_list
{
  CM_GRANT *g;
  int count, size;
} CM_GRANT_LIST;

static int
cm_grant_row (int req, void *arg)
{
  CM_GRANT_LIST *list = (CM_GRANT_LIST *) arg;
  const char *grantor = cm_db_str (req, 1), *cls = cm_db_str (req, 2), *auth = cm_db_str (req, 3);
  bool grantable = cm_str_eq (cm_db_str (req, 4), "YES");
  int bit = 0, i;

  for (i = 0; i < CM_ARRAY_SIZE (cm_auth_names); i++)
    {
      if (cm_str_eq (auth, cm_auth_names[i].name))
	{
	  bit = cm_auth_names[i].bit;
	}
    }
  /* one entry per grantor and class, as the grants of the user's authorization hold them */
  for (i = 0; i < list->count; i++)
    {
      if (cm_str_eq (grantor, list->g[i].grantor) && cm_str_eq (cls, list->g[i].cls))
	{
	  break;
	}
    }
  if (i == list->count)
    {
      if (list->count == list->size)
	{
	  int size = list->size > 0 ? list->size * 2 : 32;
	  CM_GRANT *p = (CM_GRANT *) realloc (list->g, sizeof (CM_GRANT) * size);
	  if (p == NULL)
	    {
	      return -1;
	    }
	  list->g = p;
	  list->size = size;
	}
      memset (&list->g[i], 0, sizeof (CM_GRANT));
      snprintf (list->g[i].grantor, sizeof (list->g[i].grantor), "%s", grantor ? grantor : "");
      snprintf (list->g[i].cls, sizeof (list->g[i].cls), "%s", cls ? cls : "");
      list->count++;
    }
  list->g[i].bits |= bit | (grantable ? bit << 8 : 0);
  return 0;
}

static int
cm_user_out (CM_USER_OUT * u, const char *name, const char *id)
{
  char sql[CM_SQL_MAX], q[CM_NAME_MAX * 4], buf[32];
  CM_NVP_ARG nvp = { u->out, "group" };
  CM_GRANT_LIST grants = { NULL, 0, 0 };

  nv_add_nvp (u->out, "open", "user");
  nv_add_nvp (u->out, "name", name ? name : "");
  nv_add_nvp (u->out, "id", id ? id : "");

  cm_sql_quote (name, q, sizeof (q));
  nv_add_nvp (u->out, "open", "groups");
  /* the groups in the order of the user's set of them for DBA; the view has their names only */
  snprintf (sql, sizeof (sql),
	    u->dba ? "SELECT [g].[name] FROM [_db_user] [u], TABLE ([u].[direct_groups]) AS [t] ([g]) "
	    "WHERE [u].[name] = '%s'" : "SELECT [g] FROM [db_user] [u], TABLE ([u].[direct_groups]) AS [t] ([g]) "
	    "WHERE [u].[name] = '%s'", q);
  if (cm_db_query (u->con, sql, cm_nvp_row, &nvp, u->err) < 0)
    {
      return -1;
    }
  nv_add_nvp (u->out, "close", "groups");

  nv_add_nvp (u->out, "open", "authorization");
  /* the grants in the order the user's authorization holds them, for DBA. That sequence does not reach CCI (CAS sends
   * a sequence of mixed types as NULL); the order of the grants is that of _db_auth, the grants the catalog install
   * made on system classes excepted, which come first, in class order.
   * shortcut: a later grant on a system class is placed with those; read the sequence once CAS sends it. */
  if (u->dba)
    {
      snprintf (sql, sizeof (sql), "SELECT [a].[grantor].[name], [c].[unique_name], [a].[auth_type], "
		"CASE [a].[is_grantable] WHEN 0 THEN 'NO' ELSE 'YES' END FROM [_db_auth] [a], [_db_class] [c] "
		"WHERE [a].[grantee].[name] = '%s' AND [a].[object_type] = 0 AND [c].[class_of] = [a].[object_of] "
		"AND [c].[is_system_class] = 1 ORDER BY [c].[class_of]", q);
      if (cm_db_query (u->con, sql, cm_grant_row, &grants, u->err) < 0)
	{
	  free (grants.g);
	  return -1;
	}
      snprintf (sql, sizeof (sql), "SELECT [a].[grantor].[name], (SELECT [c].[unique_name] FROM [_db_class] [c] "
		"WHERE [c].[class_of] = [a].[object_of]), [a].[auth_type], "
		"CASE [a].[is_grantable] WHEN 0 THEN 'NO' ELSE 'YES' END FROM [_db_auth] [a] "
		"WHERE [a].[grantee].[name] = '%s' AND [a].[object_type] = 0 AND (SELECT [c].[is_system_class] "
		"FROM [_db_class] [c] WHERE [c].[class_of] = [a].[object_of]) <> 1", q);
    }
  else
    {
      snprintf (sql, sizeof (sql), "SELECT [a].[grantor_name], "
		"NVL ((SELECT " CM_UNIQUE_NAME_EXPR ("[c].[is_system_class]", "[c].[owner_name]", "[c].[class_name]")
		" FROM [db_class] [c] WHERE [c].[class_name] = [a].[object_name] AND [c].[owner_name] = [a].[owner_name]), "
		"LOWER ([a].[owner_name]) || '.' || [a].[object_name]), [a].[auth_type], [a].[is_grantable] "
		"FROM [db_auth] [a] WHERE [a].[grantee_name] = '%s' AND [a].[object_type] IN ('CLASS', 'VCLASS')", q);
    }
  if (cm_db_query (u->con, sql, cm_grant_row, &grants, u->err) < 0)
    {
      free (grants.g);
      return -1;
    }
  for (int i = 0; i < grants.count; i++)
    {
      snprintf (buf, sizeof (buf) - 1, "%d", grants.g[i].bits);
      nv_add_nvp (u->out, grants.g[i].cls, buf);
    }
  free (grants.g);
  nv_add_nvp (u->out, "close", "authorization");
  nv_add_nvp (u->out, "close", "user");
  return 0;
}

int
cm_ts_userinfo (nvplist * in, nvplist * out, char *_dbmt_error)
{
  char *db_name;
  int ha_mode = 0, con;
  T_DB_SERVICE_MODE db_mode;
  CM_USER_OUT u;

  db_name = nv_get_val (in, "dbname");
  if (db_name == NULL)
    {
      return ERR_WITH_MSG;
    }
  db_mode = uDatabaseMode (db_name, &ha_mode);
  if (db_mode != DB_SERVICE_MODE_CS)
    {
      sprintf (_dbmt_error, "%s", db_name);
      return db_mode == DB_SERVICE_MODE_SA ? ERR_STANDALONE_MODE : ERR_DB_INACTIVE;
    }

  if ((con = cm_db_login (in, _dbmt_error)) < 0)
    {
      return ERR_WITH_MSG;
    }
  nv_add_nvp (out, "dbname", db_name);
  u.out = out;
  u.con = con;
  u.err = _dbmt_error;
  u.dba = cm_db_is_dba (con);
  /* the users in the order db_get_all_objects () gave them, the heap's reversed; the view shows what the login may
   * see */
  CM_NAME_LIST names = { NULL, 0, 0 }
  , ids =
  {
  NULL, 0, 0};
  int ret = ERR_NO_ERROR;
  if (cm_db_query (con, u.dba ? "SELECT [name] FROM [_db_user]" : "SELECT [name] FROM [db_user]", cm_name_row, &names,
		   _dbmt_error) < 0
      || cm_db_query (con, u.dba ? "SELECT NVL (CAST ([id] AS VARCHAR), '') FROM [_db_user]" :
		      "SELECT NVL (CAST ([id] AS VARCHAR), '') FROM [db_user]", cm_name_row, &ids, _dbmt_error) < 0)
    {
      ret = ERR_WITH_MSG;
    }
  for (int i = names.count - 1; ret == ERR_NO_ERROR && i >= 0; i--)
    {
      if (cm_user_out (&u, names.name[i], i < ids.count ? ids.name[i] : "") < 0)
	{
	  ret = ERR_WITH_MSG;
	}
    }
  if (ret == ERR_NO_ERROR && cm_db_commit (con, _dbmt_error) < 0)
    {
      ret = ERR_WITH_MSG;
    }
  free (names.name);
  free (ids.name);
  cm_db_close (con);
  return ret;
}

/* the column definition of attribute attr in SHOW CREATE TABLE text: "[attr] <type> ..." up to the next top-level
 * comma; NOT NULL is added or taken off it */
static bool
cm_column_definition (const char *text, const char *attr, char *out, size_t size)
{
  char head[CM_NAME_MAX + 4];
  const char *p, *end;
  int depth = 0;
  bool in_quote = false;

  snprintf (head, sizeof (head), "[%s] ", attr);
  for (p = text; *p != '\0'; p++)
    {
      if (*p == '\'')
	{
	  in_quote = !in_quote;
	}
      if (in_quote)
	{
	  continue;
	}
      if (*p == '(')
	{
	  depth++;
	}
      else if (*p == ')')
	{
	  depth--;
	}
      if (depth == 1 && (p[-1] == '(' || (p >= text + 2 && p[-2] == ',' && p[-1] == ' '))
	  && strncmp (p, head, strlen (head)) == 0)
	{
	  break;
	}
    }
  if (*p == '\0')
    {
      return false;
    }
  in_quote = false;
  for (end = p, depth = 0; *end != '\0'; end++)
    {
      if (*end == '\'')
	{
	  in_quote = !in_quote;
	}
      else if (!in_quote && *end == '(')
	{
	  depth++;
	}
      else if (!in_quote && *end == ')')
	{
	  if (depth == 0)
	    {
	      break;
	    }
	  depth--;
	}
      else if (!in_quote && depth == 0 && *end == ',')
	{
	  break;
	}
    }
  snprintf (out, size, "%.*s", (int) (end - p), p);
  return true;
}

/* NOT NULL on or off for attribute attr of cls, as db_constrain_non_null () did: the column is modified to its own
 * definition with or without NOT NULL */
static int
cm_db_set_not_null (int con, const CM_CLASS * cls, const char *attr, bool on, T_CCI_ERROR * err, char *_dbmt_error)
{
  char sql[CM_SQL_MAX], q[CM_NAME_MAX * 4], def[CM_SQL_MAX / 2], *text = NULL, *nn;

  snprintf (sql, sizeof (sql), "SHOW CREATE TABLE [%s]", cm_sql_quote (cls->unique_name, q, sizeof (q)));
  if (cm_db_query (con, sql, cm_create_table_row, &text, _dbmt_error) < 0)
    {
      return -1;
    }
  if (text == NULL || !cm_column_definition (text, attr, def, sizeof (def)))
    {
      free (text);
      snprintf (_dbmt_error, ERROR_MSG_SIZE, "attribute [%s] not exists.", attr);
      return -1;
    }
  free (text);
  nn = strstr (def, " NOT NULL");
  if (nn != NULL)
    {
      memmove (nn, nn + 9, strlen (nn + 9) + 1);
    }
  snprintf (sql, sizeof (sql), "ALTER [%s] MODIFY %s %s", cls->unique_name, def, on ? "NOT NULL" : "NULL");
  if (cm_db_exec (con, sql, err) < 0)
    {
      cm_db_error (err, _dbmt_error);
      return -1;
    }
  return 0;
}

typedef struct cm_attr_flags
{
  bool found, indexed, not_null, unique;
} CM_ATTR_FLAGS;

static int
cm_attr_flags_row (int req, void *arg)
{
  CM_ATTR_FLAGS *f = (CM_ATTR_FLAGS *) arg;

  f->found = true;
  f->not_null = cm_str_eq (cm_db_str (req, 1), "NO");
  f->indexed = cm_db_int (req, 2) > 0;
  f->unique = cm_db_int (req, 3) > 0;
  return 0;
}

/* the flags db_attribute_is_indexed (), _non_null () and _unique () read */
static int
cm_db_attr_flags (int con, const CM_CLASS * cls, const char *attr, bool is_class, CM_ATTR_FLAGS * f, char *_dbmt_error)
{
  char sql[CM_SQL_MAX], qa[CM_NAME_MAX * 2], qn[CM_NAME_MAX * 2];
  char qo[CM_NAME_MAX * 2];

  memset (f, 0, sizeof (*f));
  cm_sql_quote (attr, qa, sizeof (qa));
  cm_sql_quote (cls->name, qn, sizeof (qn));
  cm_sql_quote (cls->owner, qo, sizeof (qo));
  snprintf (sql, sizeof (sql), "SELECT [a].[is_nullable], "
	    "(SELECT COUNT (*) FROM [db_index_key] [k] WHERE [k].[class_name] = [a].[class_name] "
	    "AND [k].[owner_name] = [a].[owner_name] AND [k].[key_attr_name] = [a].[attr_name]), "
	    "(SELECT COUNT (*) FROM [db_index_key] [k], [db_index] [i] WHERE [k].[class_name] = [a].[class_name] "
	    "AND [k].[owner_name] = [a].[owner_name] AND [k].[key_attr_name] = [a].[attr_name] "
	    "AND [i].[index_name] = [k].[index_name] AND [i].[class_name] = [k].[class_name] "
	    "AND [i].[owner_name] = [k].[owner_name] AND [i].[is_unique] = 'YES' AND [i].[is_reverse] = 'NO') "
	    "FROM [db_attribute] [a] WHERE [a].[class_name] = '%s' AND [a].[owner_name] = '%s' "
	    "AND [a].[attr_name] = '%s' AND [a].[attr_type] %s 'CLASS'", qn, qo, qa, is_class ? "=" : "<>");
  return cm_db_query (con, sql, cm_attr_flags_row, f, _dbmt_error);
}

int
cm_ts_update_attribute (nvplist * in, nvplist * out, char *_dbmt_error)
{
  char *class_name, *attr_name, *category, *index, *not_null, *unique, *defaultv, *old_attr_name, *dbname;
  int is_class, ha_mode = 0, con;
  T_DB_SERVICE_MODE db_mode;
  CM_CLASS cls;
  CM_ATTR_FLAGS flags;
  char sql[CM_SQL_MAX];
  T_CCI_ERROR err;

  dbname = nv_get_val (in, "_DBNAME");
  if (dbname == NULL)
    {
      return ERR_PARAM_MISSING;
    }

  db_mode = uDatabaseMode (dbname, &ha_mode);
  if (db_mode != DB_SERVICE_MODE_CS)
    {
      sprintf (_dbmt_error, "%s", dbname);
      return db_mode == DB_SERVICE_MODE_SA ? ERR_STANDALONE_MODE : ERR_DB_INACTIVE;
    }

  if ((con = cm_db_login (in, _dbmt_error)) < 0)
    {
      return ERR_WITH_MSG;
    }

  class_name = nv_get_val (in, "classname");
  attr_name = nv_get_val (in, "newattributename");
  index = nv_get_val (in, "index");
  not_null = nv_get_val (in, "notnull");
  unique = nv_get_val (in, "unique");
  defaultv = nv_get_val (in, "default");
  old_attr_name = nv_get_val (in, "oldattributename");
  category = nv_get_val (in, "category");

  if (cm_db_find_class (con, class_name, &cls, _dbmt_error) < 0)
    {
      snprintf (_dbmt_error, PATH_MAX - 1, "class [%s] not exists.", class_name);
      cm_db_close (con);
      return ERR_WITH_MSG;
    }

  is_class = !((category != NULL) && (strcmp (category, "instance") == 0));
  if (attr_name == NULL)
    {
      attr_name = (char *) "";
    }

  if ((old_attr_name != NULL) && (strcmp (attr_name, old_attr_name) != 0))
    {
      snprintf (sql, sizeof (sql), "ALTER [%s] RENAME %s [%s] AS [%s]", cls.unique_name,
		is_class ? "CLASS ATTRIBUTE" : "ATTRIBUTE", old_attr_name, attr_name);
      if (cm_db_exec (con, sql, &err) < 0)
	{
	  goto cci_error;
	}
    }

  /* the index, NOT NULL and UNIQUE constraints have the names db_add_index () and db_constrain_unique () gave them */
  if (cm_db_attr_flags (con, &cls, attr_name, is_class, &flags, _dbmt_error) < 0)
    {
      goto error_return;
    }
  if (index != NULL && (!flags.indexed && !strcmp (index, "y")))
    {
      snprintf (sql, sizeof (sql), "CREATE INDEX [i_%s_%s] ON [%s] ([%s])", cls.name, attr_name, cls.unique_name,
		attr_name);
      if (cm_db_exec (con, sql, &err) < 0)
	{
	  goto cci_error;
	}
    }
  else if (index != NULL && (flags.indexed && !strcmp (index, "n")))
    {
      snprintf (sql, sizeof (sql), "DROP INDEX [i_%s_%s] ON [%s]", cls.name, attr_name, cls.unique_name);
      if (cm_db_exec (con, sql, &err) < 0)
	{
	  goto cci_error;
	}
    }

  if (cm_db_attr_flags (con, &cls, attr_name, is_class, &flags, _dbmt_error) < 0)
    {
      goto error_return;
    }
  if (not_null != NULL && ((!flags.not_null && !strcmp (not_null, "y")) || (flags.not_null && !strcmp (not_null, "n"))))
    {
      if (cm_db_set_not_null (con, &cls, attr_name, !strcmp (not_null, "y"), &err, _dbmt_error) < 0)
	{
	  goto error_return;
	}
    }

  if (cm_db_attr_flags (con, &cls, attr_name, is_class, &flags, _dbmt_error) < 0)
    {
      goto error_return;
    }
  if (unique != NULL && (!flags.unique && !strcmp (unique, "y")))
    {
      snprintf (sql, sizeof (sql), "ALTER [%s] ADD CONSTRAINT [u_%s_%s] UNIQUE ([%s])", cls.unique_name, cls.name,
		attr_name, attr_name);
      if (cm_db_exec (con, sql, &err) < 0 && err.err_code != ER_SM_INDEX_EXISTS)
	{
	  goto cci_error;
	}
    }
  else if (unique != NULL && (flags.unique && !strcmp (unique, "n")))
    {
      snprintf (sql, sizeof (sql), "ALTER [%s] DROP CONSTRAINT [u_%s_%s]", cls.unique_name, cls.name, attr_name);
      if (cm_db_exec (con, sql, &err) < 0)
	{
	  goto cci_error;
	}
    }

  /* default value management */
  if (defaultv != NULL)
    {
      snprintf (sql, sizeof (sql) - 1, "ALTER \"%s\" ALTER %s\"%s\" SET DEFAULT %s", cls.unique_name,
		is_class ? "CLASS ATTRIBUTE " : "", attr_name, defaultv);
      if (cm_db_exec (con, sql, &err) < 0)
	{
	  goto cci_error;
	}
    }

  if (cm_db_class_detail (con, &cls, dbname, out, _dbmt_error) < 0 || cm_db_commit (con, _dbmt_error) < 0)
    {
      goto error_return;
    }
  cm_db_close (con);
  return ERR_NO_ERROR;

cci_error:
  cm_db_error (&err, _dbmt_error);
error_return:
  cm_db_close (con);
  return ERR_WITH_MSG;
}

/* ------------------------------------------------------------------ */
/* a server that is not running: the stand-alone helpers              */
/* ------------------------------------------------------------------ */

static int
user_login_sa (nvplist * out, char *_dbmt_error, char *dbname, char *dbuser, char *dbpasswd)
{
  char opcode[10];
  char outfile[PATH_MAX], errfile[PATH_MAX];
  char tmpfile[PATH_MAX];
  const char *argv[10];
  char cmd_name[PATH_MAX];
  char *outmsg = NULL, *errmsg = NULL;

  if (make_temp_filename (tmpfile, "DBMT_ems_sa.", PATH_MAX) < 0)
    {
      strcpy (_dbmt_error, "make_temp_filename: filename creation error");
      goto login_err;
    }


  (void) envvar_tmpdir_file (outfile, PATH_MAX, tmpfile);
  if (snprintf (errfile, PATH_MAX - 1, "%s.err", outfile) < 0)
    {
      assert (false);
      goto login_err;
    }

  unlink (outfile);
  unlink (errfile);

  snprintf (opcode, sizeof (opcode) - 1, "%d", EMS_SA_DBMT_USER_LOGIN);

  (void) envvar_bindir_file (cmd_name, PATH_MAX, "cub_jobsa" UTIL_EXE_EXT);

  argv[0] = cmd_name;
  argv[1] = opcode;
  argv[2] = outfile;
  argv[3] = errfile;
  argv[4] = (dbname ? dbname : "");
  argv[5] = (dbuser ? dbuser : "");
  argv[6] = (dbpasswd ? dbpasswd : "");
  argv[7] = NULL;

  if (run_child (argv, 1, NULL, NULL, NULL, NULL) < 0)
    {				/* cub_jobsa */
      strcpy (_dbmt_error, argv[0]);
      return ERR_SYSTEM_CALL;
    }

  if (read_file (outfile, &outmsg) < 0)
    {
      strcpy (_dbmt_error, "internal error");
      goto login_err;
    }
  if (read_file (errfile, &errmsg) < 0)
    {
      strcpy (_dbmt_error, "internal error");
      goto login_err;
    }

  ut_trim (errmsg);
  ut_trim (outmsg);

  if (errmsg != NULL && strlen (errmsg) > 0)
    {
      strcpy (_dbmt_error, errmsg);
      goto login_err;
    }


  if (uStringEqual (outmsg, "isdba"))
    {
      nv_add_nvp (out, "authority", "isdba");
    }
  else
    {
      nv_add_nvp (out, "authority", "isnotdba");
    }

  unlink (outfile);
  unlink (errfile);
  return ERR_NO_ERROR;

login_err:
  if (errmsg != NULL)
    {
      free (errmsg);
    }
  if (outmsg != NULL)
    {
      free (outmsg);
    }
  unlink (outfile);
  unlink (errfile);
  return ERR_WITH_MSG;
}

static int
read_file (char *filename, char **outbuf)
{
  struct stat statbuf;
  int size;
  char *buf;
  int fd;

  *outbuf = NULL;

  if (stat (filename, &statbuf) != 0)
    {
      return -1;
    }
  size = (int) statbuf.st_size;

  if (size <= 0)
    {
      return 0;
    }

  buf = (char *) malloc (size + 1);
  if (buf == NULL)
    {
      return -1;
    }
  fd = open (filename, O_RDONLY);
  if (fd < 0)
    {
      free (buf);
      return -1;
    }
#if defined(WINDOWS)
  if (setmode (fd, O_BINARY) == -1)
    {
      close (fd);
      free (buf);
      return -1;
    }
#endif

  read (fd, buf, size);
  buf[size] = '\0';
  close (fd);

  *outbuf = buf;
  return 0;
}

static int
class_info_sa (const char *dbname, const char *uid, const char *passwd, char *cli_ver_val, nvplist * out,
	       char *_dbmt_error)
{
  char strbuf[1024];
  char outfile[PATH_MAX], errfile[PATH_MAX];
  FILE *fp;
  int ret_val = ERR_NO_ERROR;
  char cmd_name[PATH_MAX];
  const char *argv[10];
  char cli_ver[10];
  char opcode[10];
  char tmpfile[PATH_MAX];

  if (make_temp_filename (tmpfile, "DBMT_class_info.", PATH_MAX) < 0)
    {
      return ERR_GENERAL_ERROR;
    }

  (void) envvar_tmpdir_file (outfile, PATH_MAX, tmpfile);
  if (snprintf (errfile, PATH_MAX - 1, "%s.err", outfile) < 0)
    {
      assert (false);
      return ERR_GENERAL_ERROR;
    }

  unlink (outfile);
  unlink (errfile);


  if (uid == NULL)
    {
      uid = "";
    }
  if (passwd == NULL)
    {
      passwd = "";
    }

  snprintf (cli_ver, sizeof (cli_ver) - 1, "%d", get_client_version (cli_ver_val));
  (void) envvar_bindir_file (cmd_name, PATH_MAX, "cub_jobsa" UTIL_EXE_EXT);
  snprintf (opcode, sizeof (opcode) - 1, "%d", EMS_SA_CLASS_INFO);
  argv[0] = cmd_name;
  argv[1] = opcode;
  argv[2] = dbname;
  argv[3] = uid;
  argv[4] = passwd;
  argv[5] = outfile;
  argv[6] = errfile;
  argv[7] = cli_ver;
  argv[8] = NULL;

  if (run_child (argv, 1, NULL, NULL, NULL, NULL) < 0)
    {				/* cub_jobsa */
      sprintf (_dbmt_error, "%s", argv[0]);
      return ERR_SYSTEM_CALL;
    }

  fp = fopen (errfile, "r");
  if (fp != NULL)
    {
      memset (strbuf, '0', sizeof (strbuf));
      fgets (strbuf, sizeof (strbuf), fp);
      DBMT_ERR_MSG_SET (_dbmt_error, strbuf);
      fclose (fp);
      ret_val = ERR_WITH_MSG;
      goto class_info_sa_finale;
    }

  fp = fopen (outfile, "r");
  if (fp == NULL)
    {
      sprintf (_dbmt_error, "class_info");
      ret_val = ERR_SYSTEM_CALL;
      goto class_info_sa_finale;
    }

  nv_add_nvp (out, "dbname", dbname);
  while (fgets (strbuf, sizeof (strbuf), fp))
    {
      char name[32], value[128];

      if (sscanf (strbuf, "%31s %127s", name, value) < 2)
	{
	  continue;
	}
      nv_add_nvp (out, name, value);
    }
  fclose (fp);

class_info_sa_finale:
  unlink (outfile);
  unlink (errfile);
  return ret_val;
}

static T_EMGR_VERSION
get_client_version (char *cli_ver_val)
{
  /* set CLIENT_VERSION */
  char *cli_ver;
  int major_ver, minor_ver;

  cli_ver = cli_ver_val;

  if (cli_ver == NULL)
    cli_ver = strdup ("1.0");

  make_version_info (cli_ver, &major_ver, &minor_ver);
  return EMGR_MAKE_VER (major_ver, minor_ver);

}

static int
trigger_info_sa (const char *dbname, const char *uid, const char *passwd, nvplist * out, char *_dbmt_error)
{
  char strbuf[1024];
  char outfile[PATH_MAX], errfile[PATH_MAX];
  FILE *fp;
  int ret_val = ERR_NO_ERROR;
  char cmd_name[PATH_MAX];
  const char *argv[10];
  char tmpfile[PATH_MAX];

  if (make_temp_filename (tmpfile, "DBMT_trigger_info.", PATH_MAX) < 0)
    {
      return ERR_GENERAL_ERROR;
    }

  (void) envvar_tmpdir_file (outfile, PATH_MAX, tmpfile);
  if (snprintf (errfile, PATH_MAX - 1, "%s.err", outfile) < 0)
    {
      assert (false);
      return ERR_GENERAL_ERROR;
    }

  unlink (outfile);
  unlink (errfile);


  if (uid == NULL)
    {
      uid = "";
    }
  if (passwd == NULL)
    {
      passwd = "";
    }

  (void) envvar_bindir_file (cmd_name, PATH_MAX, "cub_sainfo" UTIL_EXE_EXT);

  argv[0] = cmd_name;
  argv[1] = dbname;
  argv[2] = uid;
  argv[3] = passwd;
  argv[4] = outfile;
  argv[5] = errfile;
  argv[6] = NULL;

  if (run_child (argv, 1, NULL, NULL, NULL, NULL) < 0)
    {				/* cm_sainfo sa mode */
      sprintf (_dbmt_error, "%s", argv[0]);
      return ERR_SYSTEM_CALL;
    }

  fp = fopen (errfile, "r");
  if (fp != NULL)
    {
      memset (strbuf, '0', sizeof (strbuf));
      fgets (strbuf, sizeof (strbuf), fp);
      DBMT_ERR_MSG_SET (_dbmt_error, strbuf);
      fclose (fp);
      ret_val = ERR_WITH_MSG;
      goto trigger_info_sa_finale;
    }

  nv_add_nvp (out, "dbname", dbname);
  ret_val = nv_readfrom (out, outfile);
  if (ret_val < 0)
    {
      goto trigger_info_sa_finale;
    }
trigger_info_sa_finale:
  unlink (outfile);
  unlink (errfile);
  return ret_val;
}

/*
 * base code: read_error_file () at cm_dep_tasks.c on cubridmanager
 * fill error message from file to buffer
 */

static void
error_file_to_buf (const char *err_file, char *err_buf)
{
  FILE *fp;
  char buf[LINE_BUF_SIZE];
  int msg_size = 0;
  size_t i;
  char *ptr;

  if (err_buf == NULL)
    {
      return;
    }

  memset (err_buf, 0, DBMT_ERROR_MSG_SIZE);

  if ((fp = fopen (err_file, "r")) == NULL)
    {
      return;
    }

  while (1)
    {
      memset (buf, 0, LINE_BUF_SIZE);
      if (fgets (buf, LINE_BUF_SIZE - 1, fp) == NULL)
	{
	  break;
	}

      if ((ptr = strchr (buf, '\n')) != NULL)
	{
	  *ptr = '\0';
	}

      ut_trim (buf);

      if (buf[0] == '\0')
	{
	  continue;
	}

      if ((DBMT_ERROR_MSG_SIZE - msg_size - 1) > 0)
	{
	  snprintf (err_buf + msg_size, DBMT_ERROR_MSG_SIZE - msg_size - 1, "%s ", buf);
	}
      else
	{
	  break;
	}

      msg_size = strlen (err_buf);
    }

  if (msg_size > 0)
    {
      err_buf[msg_size - 1] = '\0';
    }

  fclose (fp);
  unlink (err_file);

  return;
}

static int
get_dbvoldir (char *vol_dir, size_t vol_dir_size, char *dbname)
{
  FILE *databases_txt;
  const char *envpath;
  char db_txt[1024];
  char cbuf[2048];
  char volname[1024];
  char scan_format[128];

  if (vol_dir == NULL || dbname == NULL)
    {
      return -1;
    }
  envpath = getenv (CUBRID_DATABASES_ENV);
  if (envpath == NULL || strlen (envpath) == 0)
    {
      return -1;
    }

  snprintf (db_txt, sizeof (db_txt) - 1, "%s/%s", envpath, CUBRID_DATABASE_TXT);
  databases_txt = fopen (db_txt, "r");
  if (databases_txt == NULL)
    {
      return -1;
    }

  snprintf (scan_format, sizeof (scan_format) - 1, "%%%lus %%%lus %%*s %%*s", (unsigned long) sizeof (volname) - 1,
	    (unsigned long) vol_dir_size - 1);

  while (fgets (cbuf, sizeof (cbuf), databases_txt))
    {
      if (sscanf (cbuf, scan_format, volname, vol_dir) < 2)
	{
	  continue;
	}
      if (strcmp (volname, dbname) == 0)
	{
	  fclose (databases_txt);
	  return 1;
	}
    }

  fclose (databases_txt);
  return -1;
}

static int
getservershmid (char *dir, char *dbname)
{
  int shm_key;
  int result = 0;
  char key_file[PATH_MAX], cbuf[1024];
  FILE *fdkey_file;

  if (dir == NULL || dbname == NULL)
    {
      return -1;
    }

  snprintf (key_file, PATH_MAX - 1, "%s/%s_shm.key", dir, dbname);
  fdkey_file = fopen (key_file, "r");
  if (fdkey_file == NULL)
    {
      return -1;
    }
  if (fgets (cbuf, sizeof (cbuf), fdkey_file) == NULL)
    {
      if (fdkey_file != nullptr)
	{
	  fclose (fdkey_file);
	}
      return -1;
    }

  result = parse_int (&shm_key, cbuf, 16);
  if (result != 0)
    {
      if (fdkey_file != nullptr)
	{
	  fclose (fdkey_file);
	}
      return -1;
    }

  fclose (fdkey_file);
  return shm_key;
}
