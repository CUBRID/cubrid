/*
 *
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
 * csql_wire.c - thin csql transport; see csql_wire.h
 */

#ident "$Id$"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "csql_wire.h"

#include "cas_protocol.h"
#include "cas_error.h"
#include "connection_defs.h"
#include "connection_globals.h"
#include "connection_support.hpp"
#include "databases_file.h"
#include "db_client_type.hpp"
#include "environment_variable.h"
#include "error_code.h"
#include "error_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "tcp.h"
#if !defined (CSQL_THIN)
#include "tz_support.h"
#endif
#include "util_func.h"
#include "utility.h"

#define ADOPTION_PROTOCOL_ONLY
#include "adoption.hpp"
#include "db.h"			/* db_Connect_status — the legacy connected contract */

#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/time.h>

#define WIRE_ERR_MSG_MAX 2048
#define WIRE_DEFAULT_BROKER_PORT 33000
#define WIRE_CANCEL_TIMEOUT_SEC 5
/* server render cap is 32 MiB (CSQL_CAPTURE_LIMIT); allow framing headroom */
#define WIRE_REPLY_LIMIT (64 * 1024 * 1024)

/* single-connection client state (the csql process holds one session) */
#if defined (CSQL_THIN)
/* the csql executable has no client library, so the connected flag its session commands read is defined here */
CUB_THREAD_LOCAL int db_Connect_status = DB_CONNECTION_STATUS_NOT_CONNECTED;
#endif /* CSQL_THIN */

static int wire_Fd = -1;
static unsigned int wire_Token = 0;
static unsigned int wire_Session_id = 0;
static bool wire_Local = false;
static bool wire_Master = false;	/* connected through the host's cub_master (remote adoption) */
static bool wire_No_triggers = false;	/* csql_wire_set_no_triggers () */
static bool wire_Cdc = false;	/* the connection is the CDC API's (csql_wire_connect_cdc) */
static char wire_Host[256];
static int wire_Port = 0;
static char wire_Db[64];
static char wire_User[64];
static char wire_Passwd[128];
static int wire_Client_type = 0;
/* the server session's current user for the \u prompt (login () changes it) */
static char wire_Session_user[DB_MAX_USER_LENGTH];
/* the database codeset for the multibyte prompt check; -1 (INTL_CODESET_NONE) if unknown */
static int wire_Db_codeset = -1;

static int wire_Err_code = 0;
static char wire_Err_msg[WIRE_ERR_MSG_MAX];
static bool wire_Prompt_password = false;
static bool wire_Tran_dirty = false;
static bool wire_Lost_before_send = false;

static bool wire_Time_on = true;
static bool wire_Echo_on = false;
static bool wire_Trace_on = false;
static bool wire_Interactive = false;
/* the utility a thin command tool runs; empty for csql */
static char wire_Utility[64];
static bool wire_Utility_trust_os_user = false;
static CSQL_WIRE_PROMPT_HANDLER wire_Prompt_handler = NULL;
/* the files this tool has open for the server of another host; they end with the request */
static CSQL_WIRE_FILE_CHECKER wire_File_checker = NULL;
static int wire_File_fd[16] = { -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1 };

/* SIGINT cancel plumbing (PR 7837): the signal handler may only call
 * async-signal-safe functions, so it records the active request generation
 * and posts a semaphore; this dedicated thread snapshots connection state
 * under wire_Cancel_mutex, sends CANCEL, and waits for the reply.  The next
 * roundtrip and wire_close_fd wait for wire_Cancel_inflight to drain so a
 * late cancel for request N can never race into request N+1 or a closed fd. */
static sem_t wire_Cancel_sem;
static volatile sig_atomic_t wire_Cancel_thread_up = 0;
static pthread_mutex_t wire_Cancel_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wire_Cancel_cv = PTHREAD_COND_INITIALIZER;
static bool wire_Cancel_inflight = false;
static sig_atomic_t wire_Next_gen = 0;
/* non-zero only while a request awaits its final reply (kept across
 * CAS_CSQL_CHUNK_MORE partial frames); generation prevents a stale wakeup
 * from cancelling a later request */
static volatile sig_atomic_t wire_Active_gen = 0;
static volatile sig_atomic_t wire_Cancel_gen = 0;

static void wire_cancel_send (void);
static int wire_apply_statement_blocks (void);
static int wire_apply_locale_parameters (void);
static int wire_apply_compile_parameters (void);

static void *
wire_cancel_thread_run (void *arg)
{
  (void) arg;
  for (;;)
    {
      while (sem_wait (&wire_Cancel_sem) != 0 && errno == EINTR)
	;
      wire_cancel_send ();
    }
  return NULL;
}

static void
wire_cancel_thread_start (void)
{
  pthread_t tid;

  if (wire_Cancel_thread_up)
    {
      return;
    }
  if (sem_init (&wire_Cancel_sem, 0, 0) != 0)
    {
      return;
    }
  pthread_attr_t attr;
  pthread_attr_init (&attr);
  pthread_attr_setdetachstate (&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create (&tid, &attr, wire_cancel_thread_run, NULL) == 0)
    {
      wire_Cancel_thread_up = 1;
    }
  pthread_attr_destroy (&attr);
}

/* ------------------------------------------------------------------ */
/* low-level i/o                                                      */
/* ------------------------------------------------------------------ */

static int
wire_read_exact (int fd, void *buf, size_t n)
{
  char *p = (char *) buf;
  while (n > 0)
    {
      ssize_t r = read (fd, p, n);
      if (r < 0)
	{
	  if (errno == EINTR)
	    {
	      continue;
	    }
	  return ER_FAILED;
	}
      if (r == 0)
	{
	  return ER_FAILED;
	}
      p += r;
      n -= (size_t) r;
    }
  return NO_ERROR;
}

static int
wire_write_exact (int fd, const void *buf, size_t n)
{
  const char *p = (const char *) buf;
  while (n > 0)
    {
      /* A disconnected server is a transport error, not a fatal SIGPIPE in
       * the interactive client (including the cancellation sender). */
      ssize_t w = send (fd, p, n, MSG_NOSIGNAL);
      if (w < 0)
	{
	  if (errno == EINTR)
	    {
	      continue;
	    }
	  return ER_FAILED;
	}
      p += w;
      n -= (size_t) w;
    }
  return NO_ERROR;
}

/* explicit truncating copy (keeps -Werror=stringop-truncation quiet) */
static void
wire_copy (char *dst, size_t dst_size, const char *src)
{
  size_t n = strlen (src);
  if (n >= dst_size)
    {
      n = dst_size - 1;
    }
  memcpy (dst, src, n);
  dst[n] = '\0';
}

static unsigned int
wire_get_be32 (const char *p)
{
  return ((unsigned int) (unsigned char) p[0] << 24) | ((unsigned int) (unsigned char) p[1] << 16)
    | ((unsigned int) (unsigned char) p[2] << 8) | (unsigned int) (unsigned char) p[3];
}

static void
wire_put_be32 (char *p, unsigned int v)
{
  p[0] = (char) (v >> 24);
  p[1] = (char) (v >> 16);
  p[2] = (char) (v >> 8);
  p[3] = (char) v;
}

static void
wire_set_error (int code, const char *msg)
{
  wire_Err_code = code;
  if (msg != NULL)
    {
      wire_copy (wire_Err_msg, sizeof (wire_Err_msg), msg);
    }
  else
    {
      wire_Err_msg[0] = '\0';
    }
}

static void
wire_clear_active_request (void)
{
  size_t i;

  pthread_mutex_lock (&wire_Cancel_mutex);
  wire_Active_gen = 0;
  pthread_mutex_unlock (&wire_Cancel_mutex);
  /* a request that was given up closed nothing */
  for (i = 0; i < sizeof (wire_File_fd) / sizeof (wire_File_fd[0]); i++)
    {
      if (wire_File_fd[i] >= 0)
	{
	  close (wire_File_fd[i]);
	  wire_File_fd[i] = -1;
	}
    }
}

/*
 * wire_file_op () - do a file operation the server of another host asks for, on this host
 *   return: the result (a handle, a count), or a negative errno
 *   body(in): the chunk past its head; a terminated path for the operations that take one
 *   answer(out): what was read, CAS_CSQL_FILE_IO_MAX bytes
 *   answer_size(out):
 *
 * The server's word is not enough to touch a file: the path must be one the command line names, and a file it
 * names for reading is only read.
 */
static int
wire_file_op (int op, int handle, int arg1, int arg2, off_t offset, const char *body, int body_size, char *answer,
	      int *answer_size)
{
  const int slots = (int) (sizeof (wire_File_fd) / sizeof (wire_File_fd[0]));
  CSQL_WIRE_FILE_CLASS cls = CSQL_WIRE_FILE_OTHER;
  struct stat st;
  ssize_t n;
  int fd, flags, done;

  *answer_size = 0;
  switch (op)
    {
    case CAS_CSQL_FILE_OPEN:
    case CAS_CSQL_FILE_REMOVE:
    case CAS_CSQL_FILE_ACCESS:
    case CAS_CSQL_FILE_CREATE_CHECK:
      if (body_size <= 0 || body[body_size - 1] != '\0')
	{
	  return -EINVAL;
	}
      if (wire_File_checker != NULL)
	{
	  cls = (*wire_File_checker) (body);
	}
      if (op == CAS_CSQL_FILE_CREATE_CHECK)
	{
	  if (cls != CSQL_WIRE_FILE_WORK)
	    {
	      return -EACCES;
	    }
	  fd = open (body, O_RDWR | O_CREAT | O_TRUNC, 0600);
	  if (fd < 0)
	    {
	      return -errno;
	    }
	  close (fd);
	  (void) unlink (body);
	  return 0;
	}
      if (cls != CSQL_WIRE_FILE_OUTPUT && (cls != CSQL_WIRE_FILE_INPUT || op == CAS_CSQL_FILE_REMOVE
					   || (op == CAS_CSQL_FILE_OPEN && arg1 != CAS_CSQL_FILE_O_READ)))
	{
	  return -EACCES;
	}
      if (op == CAS_CSQL_FILE_REMOVE)
	{
	  return remove (body) == 0 ? 0 : -errno;
	}
      if (op == CAS_CSQL_FILE_ACCESS)
	{
	  if (arg1 == CAS_CSQL_FILE_A_REGULAR)
	    {
	      return stat (body, &st) != 0 ? -errno : S_ISREG (st.st_mode) ? 0 : -EINVAL;
	    }
	  return access (body, arg1) == 0 ? 0 : -errno;
	}
      for (handle = 0; handle < slots && wire_File_fd[handle] >= 0; handle++)
	;
      if (handle == slots)
	{
	  return -EMFILE;
	}
      flags = O_RDONLY;
      if ((arg1 & CAS_CSQL_FILE_O_WRITE) != 0)
	{
	  flags = ((arg1 & CAS_CSQL_FILE_O_READ) != 0 ? O_RDWR : O_WRONLY) | O_CREAT
	    | ((arg1 & CAS_CSQL_FILE_O_APPEND) != 0 ? O_APPEND : O_TRUNC);
	}
      /* a new file takes this process's umask */
      fd = open (body, flags, (mode_t) (arg2 & 0777));
      if (fd < 0)
	{
	  return -errno;
	}
      wire_File_fd[handle] = fd;
      wire_put_be32 (answer, fstat (fd, &st) == 0 ? (unsigned int) ((unsigned long long) st.st_size >> 32) : 0);
      wire_put_be32 (answer + 4, fstat (fd, &st) == 0 ? (unsigned int) (st.st_size & 0xffffffff) : 0);
      *answer_size = 8;
      return handle;

    case CAS_CSQL_FILE_READ:
    case CAS_CSQL_FILE_WRITE:
    case CAS_CSQL_FILE_CLOSE:
      if (handle < 0 || handle >= slots || wire_File_fd[handle] < 0)
	{
	  return -EBADF;
	}
      fd = wire_File_fd[handle];
      if (op == CAS_CSQL_FILE_CLOSE)
	{
	  wire_File_fd[handle] = -1;
	  return close (fd) == 0 ? 0 : -errno;
	}
      if (op == CAS_CSQL_FILE_READ)
	{
	  if (arg1 < 0 || arg1 > CAS_CSQL_FILE_IO_MAX)
	    {
	      return -EINVAL;
	    }
	  do
	    {
	      n = pread (fd, answer, (size_t) arg1, offset);
	    }
	  while (n < 0 && errno == EINTR);
	  if (n < 0)
	    {
	      return -errno;
	    }
	  *answer_size = (int) n;
	  return (int) n;
	}
      for (done = 0; done < body_size; done += (int) n)
	{
	  /* arg1 1: at the offset (a utility that seeks in the file it writes) */
	  n = arg1 != 0 ? pwrite (fd, body + done, (size_t) (body_size - done), offset + done)
	    : write (fd, body + done, (size_t) (body_size - done));
	  if (n < 0 && errno == EINTR)
	    {
	      n = 0;
	    }
	  else if (n <= 0)
	    {
	      return n < 0 ? -errno : -EIO;
	    }
	}
      return body_size;

    default:
      return -EINVAL;
    }
}

static void
wire_close_fd (void)
{
  pthread_mutex_lock (&wire_Cancel_mutex);
  wire_Active_gen = 0;
  while (wire_Cancel_inflight)
    {
      pthread_cond_wait (&wire_Cancel_cv, &wire_Cancel_mutex);
    }
  if (wire_Fd >= 0)
    {
      close (wire_Fd);
      wire_Fd = -1;
    }
  wire_Token = 0;
  wire_Session_id = 0;
  pthread_mutex_unlock (&wire_Cancel_mutex);
}

/* ------------------------------------------------------------------ */
/* connect                                                            */
/* ------------------------------------------------------------------ */

static void
wire_build_driver_header (char *header, const char *passwd)
{
  memset (header, 0, cubconn::adoption::DRIVER_HEADER_SIZE);
  memcpy (header, "CUBRK", 5);
  header[5] = (char) CAS_CLIENT_CCI;
  header[6] = (char) (CAS_PROTO_INDICATOR | CURRENT_PROTOCOL);
  header[7] = (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);
  if (wire_Utility[0] != '\0')
    {
      if (passwd == NULL || passwd[0] == '\0')
	{
	  header[SRV_CON_MSG_IDX_RESERVED2] =
	    wire_Utility_trust_os_user ? UTIL_CONNECT_TRUST_OS_USER : CSQL_CONNECT_PROMPT_PASSWORD;
	}
    }
  else if (wire_Interactive && passwd == NULL)
    {
      header[SRV_CON_MSG_IDX_RESERVED2] = CSQL_CONNECT_PROMPT_PASSWORD;
    }
}

static void
wire_build_db_info (char *buf, const char *db, const char *user, const char *passwd)
{
  char url[sizeof (UTIL_CONNECT_URL_PREFIX) + sizeof (wire_Utility)] = CSQL_CONNECT_URL;
  char *url_field = buf + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE;

  if (wire_Cdc)
    {
      snprintf (url, sizeof (url), "%s", CDC_CONNECT_URL_PREFIX);
    }
  else if (wire_Utility[0] != '\0')
    {
      snprintf (url, sizeof (url), "%s%s", UTIL_CONNECT_URL_PREFIX, wire_Utility);
    }
  memset (buf, 0, cubconn::adoption::DRIVER_DB_INFO_SIZE);
  wire_copy (buf, SRV_CON_DBNAME_SIZE, db);
  wire_copy (buf + SRV_CON_DBNAME_SIZE, SRV_CON_DBUSER_SIZE, user != NULL ? user : "");
  wire_copy (buf + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE, SRV_CON_DBPASSWD_SIZE, passwd != NULL ? passwd : "");
  wire_copy (url_field, SRV_CON_URL_SIZE, url);
  if (!wire_Cdc && wire_Utility[0] == '\0')
    {
      /* behind the url: a driver's version, which csql leaves empty, and the host of csql for USER () */
      char *host = url_field + sizeof (CSQL_CONNECT_URL) + 1;

      if (GETHOSTNAME (host, CUB_MAXHOSTNAMELEN) != 0)
	{
	  host[0] = '\0';
	}
      host[CUB_MAXHOSTNAMELEN - 1] = '\0';
    }
}

static void
wire_adoption_socket_path (const char *db, char *out, size_t out_size)
{
  const char *tmp = envvar_get ("TMP");
  if (tmp == NULL || tmp[0] == '\0')
    {
      tmp = "/tmp";
    }
  snprintf (out, out_size, "%s/%s_adopt_%s", tmp, envvar_prefix (), db);
}

/* parse the CAS connect reply already positioned after the 4-byte length;
 * returns NO_ERROR and sets wire_Token, or maps the error frame */
static int
wire_read_connect_reply (int fd, int length)
{
  char cas_info[4];
  if (wire_read_exact (fd, cas_info, 4) != NO_ERROR)
    {
      wire_set_error (ER_FAILED, "connection closed during connect");
      return ER_FAILED;
    }
  if (length < 0 || length != CAS_CONNECTION_REPLY_SIZE)
    {
      /* error frame: [indicator][code][msg].  The server-side admission
       * reject (driver_session send_error_reply) encodes the same frame
       * with a POSITIVE length, so any size that is not the 36-byte
       * connect reply is decoded as an error, not dropped (a standby
       * rejection surfaces with its server error code) */
      char head[8];
      long long body_len = length < 0 ? -(long long) length : length;
      if (body_len < 8 || body_len > WIRE_REPLY_LIMIT || wire_read_exact (fd, head, 8) != NO_ERROR)
	{
	  wire_set_error (ER_FAILED, "malformed connect error frame");
	  return ER_FAILED;
	}
      int code = (int) wire_get_be32 (head + 4);
      int msg_len = (int) body_len - 8;
      char *msg = NULL;
      if (msg_len > 0)
	{
	  msg = (char *) malloc ((size_t) msg_len + 1);
	  if (msg == NULL || wire_read_exact (fd, msg, (size_t) msg_len) != NO_ERROR)
	    {
	      free (msg);
	      wire_set_error (ER_FAILED, "incomplete connect error frame");
	      return ER_FAILED;
	    }
	  msg[msg_len] = '\0';
	}
      wire_set_error (code, msg != NULL ? msg : "connect refused");
      wire_Prompt_password = ((int) wire_get_be32 (head) == DBMS_ERROR_INDICATOR
			      && (code == ER_AU_INVALID_PASSWORD
				  || (code == ER_AU_REJECT_LOGIN
				      && cas_info[CAS_INFO_RESERVED_1] == CSQL_CONNECT_PROMPT_PASSWORD)));
      free (msg);
      return code != 0 ? code : ER_FAILED;
    }

  char body[CAS_CONNECTION_REPLY_SIZE];
  if (wire_read_exact (fd, body, sizeof (body)) != NO_ERROR)
    {
      wire_set_error (ER_FAILED, "connection closed during connect reply");
      return ER_FAILED;
    }
  wire_Token = wire_get_be32 (body);
  wire_Session_id = wire_get_be32 (body + CAS_PID_SIZE + BROKER_INFO_SIZE + CAS_PID_SIZE + SERVER_SESSION_KEY_SIZE);
  return NO_ERROR;
}

/*
 * wire_set_limit () - bound every wait on the socket by connection_timeout, or by nothing
 */
static void
wire_set_limit (int fd, bool on)
{
  int timeout = on ? prm_get_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT) : 0;
  struct timeval limit = { timeout > 0 ? timeout : 0, 0 };

  (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
  (void) setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof (limit));
}

/*
 * wire_wait_first_frame () - wait for the peer's first frame as long as the legacy client waited for
 *                            SERVER_CONNECTED, and take it off the socket when it is the server's DIRECT_ACCEPT
 *   return: false when no frame came within connection_timeout, or cub_master answered that it has no such server
 *
 * Note: the session's connect reply, which follows a DIRECT_ACCEPT, has no limit: a busy server's login is waited
 *       for. cub_master's own answer (css_reject_client_request ()) is a data packet, whose first words are the
 *       size of a NET_HEADER and DATA_TYPE.
 */
static bool
wire_wait_first_frame (int fd)
{
  unsigned int head[3];
  ssize_t n;

  wire_set_limit (fd, true);
  do
    {
      n = recv (fd, head, sizeof (head), MSG_PEEK | MSG_WAITALL);
    }
  while (n < 0 && errno == EINTR);
  wire_set_limit (fd, false);

  if (n != (ssize_t) sizeof (head) || (ntohl (head[0]) == sizeof (NET_HEADER) && ntohl (head[1]) == DATA_TYPE))
    {
      return false;
    }
  if (head[0] == cubconn::adoption::PROTO_MAGIC && head[1] == (unsigned int) cubconn::adoption::msg_op::DIRECT_ACCEPT)
    {
      (void) wire_read_exact (fd, head, sizeof (head));
    }
  return true;
}

/* the connect reply length word doubles as the discriminator: a local
 * DIRECT_CONNECT refusal arrives as an adoption HANDOFF_REJECT frame whose
 * first bytes are the "ADOP" magic in host order */
static int
wire_finish_connect (int fd, const char *db, const char *host)
{
  char first4[4];
  if (wire_read_exact (fd, first4, 4) != NO_ERROR)
    {
      wire_set_error (ER_FAILED, "connection closed during connect");
      return ER_FAILED;
    }

  unsigned int host_word;
  memcpy (&host_word, first4, 4);
  if (host_word == cubconn::adoption::PROTO_MAGIC)
    {
      char rest[8];
      int reason = 0;
      if (wire_read_exact (fd, rest, 8) == NO_ERROR)
	{
	  unsigned int len;
	  memcpy (&len, rest + 4, 4);
	  if (len == sizeof (cubconn::adoption::reject_body))
	    {
	      cubconn::adoption::reject_body rb;
	      if (wire_read_exact (fd, (char *) &rb, sizeof (rb)) == NO_ERROR)
		{
		  reason = rb.reason;
		}
	    }
	}
      switch ((cubconn::adoption::reject_reason) reason)
	{
	case cubconn::adoption::reject_reason::CLIENTS_EXCEEDED:
	  {
	    /* boot_restart_client folded ER_CSS_CLIENTS_EXCEEDED into the
	     * connect failure it reports for every unreachable host (-677),
	     * matching csql's connect error behavior */
	    char msg[WIRE_ERR_MSG_MAX];
	    snprintf (msg, sizeof (msg),
		      msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR, -ER_BO_CONNECT_FAILED), db, host);
	    wire_set_error (ER_BO_CONNECT_FAILED, msg);
	  }
	  break;
	case cubconn::adoption::reject_reason::DBNAME_MISMATCH:
	  wire_set_error (ER_FAILED, "database name does not match this server");
	  break;
	case cubconn::adoption::reject_reason::INACCESSIBLE_IP:
	  {
	    /* the server names the address it saw; this side knows the one it connected from */
	    struct sockaddr_in self;
	    socklen_t self_len = sizeof (self);
	    char ip[INET_ADDRSTRLEN] = "unknown";
	    char msg[WIRE_ERR_MSG_MAX];

	    if (getsockname (fd, (struct sockaddr *) &self, &self_len) == 0)
	      {
		(void) inet_ntop (AF_INET, &self.sin_addr, ip, sizeof (ip));
	      }
	    snprintf (msg, sizeof (msg), msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR, -ER_INACCESSIBLE_IP),
		      ip);
	    wire_set_error (ER_INACCESSIBLE_IP, msg);
	  }
	  break;
	case cubconn::adoption::reject_reason::NOT_AUTHORIZED:
	  wire_set_error (ER_FAILED, "direct connection refused (not authorized)");
	  break;
	default:
	  wire_set_error (ER_FAILED, "direct connection refused");
	  break;
	}
      return ER_FAILED;
    }

  return wire_read_connect_reply (fd, (int) wire_get_be32 (first4));
}

static int
wire_connect_local (const char *db, const char *user, const char *passwd, int client_type)
{
  char path[512];
  struct sockaddr_un addr;
  size_t path_len;

  wire_adoption_socket_path (db, path, sizeof (path));
  path_len = strlen (path);
  if (path_len >= sizeof (addr.sun_path))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_UNIX_SOCKET_PATH_TOO_LONG, 3, path, (int) path_len,
	      (int) (sizeof (addr.sun_path) - 1));
      wire_set_error (ER_CSS_UNIX_SOCKET_PATH_TOO_LONG, er_msg ());
      return ER_CSS_UNIX_SOCKET_PATH_TOO_LONG;
    }

  int fd = socket (AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    {
      wire_set_error (ER_FAILED, "cannot create socket");
      return ER_FAILED;
    }
  memset (&addr, 0, sizeof (addr));
  addr.sun_family = AF_UNIX;
  wire_copy (addr.sun_path, sizeof (addr.sun_path), path);
  /* a server that does not take its connections fills the socket's queue, and connect () waits for a place */
  wire_set_limit (fd, true);
  if (connect (fd, (struct sockaddr *) &addr, sizeof (addr)) != 0)
    {
      close (fd);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CONNECT_FAILED, 2, db, "localhost");
      wire_set_error (ER_BO_CONNECT_FAILED, er_msg ());
      return ER_BO_CONNECT_FAILED;
    }

  cubconn::adoption::msg_header header;
  cubconn::adoption::direct_connect_body body;
  memset (&body, 0, sizeof (body));
  header.magic = cubconn::adoption::PROTO_MAGIC;
  header.op = (unsigned int) cubconn::adoption::msg_op::DIRECT_CONNECT;
  header.length = (unsigned int) sizeof (body);
  body.client_type = (unsigned char) client_type;
  wire_build_driver_header (body.driver_header, passwd);
  wire_build_db_info (body.db_info, db, user, passwd);

  if (wire_write_exact (fd, &header, sizeof (header)) != NO_ERROR
      || wire_write_exact (fd, &body, sizeof (body)) != NO_ERROR)
    {
      close (fd);
      wire_set_error (ER_FAILED, "cannot send direct connect frame");
      return ER_FAILED;
    }
  if (!wire_wait_first_frame (fd))
    {
      close (fd);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CONNECT_FAILED, 2, db, "localhost");
      wire_set_error (ER_BO_CONNECT_FAILED, er_msg ());
      return ER_BO_CONNECT_FAILED;
    }

  int err = wire_finish_connect (fd, db, "localhost");
  if (err != NO_ERROR)
    {
      close (fd);
      return err;
    }
  wire_Fd = fd;
  wire_Local = true;
  wire_Master = false;
  return NO_ERROR;
}

/* db@host naming this machine (its host name or one of its addresses) is local, as it was for the legacy
 * csql, which reached the local cub_master; only a genuinely remote host needs a broker */
static bool
wire_host_is_local (const char *host)
{
  struct addrinfo hints, *res = NULL, *ai;
  struct ifaddrs *ifaddr, *ifa;
  bool is_local = false;

  if (host[0] == '\0' || strcmp (host, "localhost") == 0)
    {
      return true;
    }
  memset (&hints, 0, sizeof (hints));
  hints.ai_family = AF_INET;
  if (getaddrinfo (host, NULL, &hints, &res) != 0)
    {
      return false;
    }
  if (getifaddrs (&ifaddr) == 0)
    {
      for (ai = res; ai != NULL && !is_local; ai = ai->ai_next)
	{
	  struct in_addr addr = ((struct sockaddr_in *) ai->ai_addr)->sin_addr;

	  is_local = (ntohl (addr.s_addr) >> 24) == 127;
	  for (ifa = ifaddr; ifa != NULL && !is_local; ifa = ifa->ifa_next)
	    {
	      is_local = (ifa->ifa_addr != NULL && ifa->ifa_addr->sa_family == AF_INET
			  && ((struct sockaddr_in *) ifa->ifa_addr)->sin_addr.s_addr == addr.s_addr);
	    }
	}
      freeifaddrs (ifaddr);
    }
  freeaddrinfo (res);
  return is_local;
}

/* the legacy csql reached db@host through that host's cub_master, so an address naming this machine that
 * refuses the master port (127.255.255.255) failed the connection */
static bool
wire_master_reachable (const char *host)
{
  struct addrinfo hints, *res = NULL;
  char port_str[16];
  bool reachable = false;

  memset (&hints, 0, sizeof (hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  snprintf (port_str, sizeof (port_str), "%d", prm_get_master_port_id ());
  if (getaddrinfo (host, port_str, &hints, &res) == 0 && res != NULL)
    {
      int fd = socket (res->ai_family, res->ai_socktype, res->ai_protocol);
      if (fd >= 0)
	{
	  reachable = connect (fd, res->ai_addr, res->ai_addrlen) == 0;
	  close (fd);
	}
      freeaddrinfo (res);
    }
  return reachable;
}

/* a TCP connection to another host, given up after connection_timeout seconds as css_common_connect () of the
 * legacy client did; -1 when it is not made */
static int
wire_tcp_open (const char *host, int port)
{
  int timeout = prm_get_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT);
  int fd = (timeout > 0 ? css_tcp_client_open_with_timeout (host, port, timeout * 1000)
	    : css_tcp_client_open_with_retry (host, port, true));

  if (fd >= 0)
    {
      /* the timed open leaves the socket non-blocking; this transport reads and writes blocking */
      (void) fcntl (fd, F_SETFL, fcntl (fd, F_GETFL) & ~O_NONBLOCK);
    }
  return fd;
}

static int
wire_connect_broker (const char *host, int port, const char *db, const char *user, const char *passwd)
{
  int fd = wire_tcp_open (host, port);
  if (fd < 0)
    {
      wire_set_error (ER_FAILED, "cannot connect to the broker");
      return ER_FAILED;
    }

  char header[cubconn::adoption::DRIVER_HEADER_SIZE];
  wire_build_driver_header (header, passwd);
  if (wire_write_exact (fd, header, sizeof (header)) != NO_ERROR)
    {
      close (fd);
      wire_set_error (ER_FAILED, "cannot send driver header");
      return ER_FAILED;
    }
  char ack[4];
  if (wire_read_exact (fd, ack, 4) != NO_ERROR)
    {
      close (fd);
      wire_set_error (ER_FAILED, "broker closed the connection");
      return ER_FAILED;
    }
  int ack_val = (int) wire_get_be32 (ack);
  if (ack_val != 0)
    {
      /* the broker's port-redirect dialect is not carried into the thin
       * csql (DIRECT_HANDOFF brokers always answer 0) */
      close (fd);
      wire_set_error (ack_val < 0 ? ack_val : ER_FAILED, "broker refused the connection");
      return ER_FAILED;
    }

  char db_info[cubconn::adoption::DRIVER_DB_INFO_SIZE];
  wire_build_db_info (db_info, db, user, passwd);
  if (wire_write_exact (fd, db_info, sizeof (db_info)) != NO_ERROR)
    {
      close (fd);
      wire_set_error (ER_FAILED, "cannot send db info");
      return ER_FAILED;
    }

  char len4[4];
  if (wire_read_exact (fd, len4, 4) != NO_ERROR)
    {
      close (fd);
      wire_set_error (ER_FAILED, "connection closed during connect");
      return ER_FAILED;
    }
  int err = wire_read_connect_reply (fd, (int) wire_get_be32 (len4));
  if (err != NO_ERROR)
    {
      close (fd);
      return err;
    }
  wire_Fd = fd;
  wire_Local = false;
  wire_Master = false;
  return NO_ERROR;
}

/* db@host of another machine: that host's cub_master hands this connection to its database server, which
 * takes it as a remote adoption channel. Sends cub_master's magic and the request; -1 when it is not reached. */
static int
wire_master_open (const char *host, int port, const char *db, int client_type)
{
  char arg[64 + sizeof (int)];
  NET_HEADER magic, command, data;
  int be_header = htonl ((int) sizeof (NET_HEADER));
  int arg_len = (int) strlen (db) + 1;
  int be_type = htonl (client_type);
  int be_arg, fd;

  if (arg_len > 64)
    {
      return -1;
    }
  fd = wire_tcp_open (host, port);
  if (fd < 0)
    {
      return -1;
    }

  /* css_send_magic () and css_send_request () of the legacy client, on a bare socket: every part goes with
   * its length in front, and the request's argument is the server name and the client type */
  memset (&magic, 0, sizeof (magic));
  memcpy (&magic, css_Net_magic, sizeof (css_Net_magic));
  memcpy (arg, db, arg_len);
  memcpy (arg + arg_len, &be_type, sizeof (be_type));
  arg_len += (int) sizeof (be_type);
  be_arg = htonl (arg_len);
  memset (&command, 0, sizeof (command));
  memset (&data, 0, sizeof (data));
  css_set_net_header (&command, COMMAND_TYPE, FOLD_REQUEST, 1, arg_len, -1, 0, 0);
  css_set_net_header (&data, DATA_TYPE, 0, 1, arg_len, -1, 0, 0);
  if (wire_write_exact (fd, &be_header, sizeof (be_header)) != NO_ERROR
      || wire_write_exact (fd, &magic, sizeof (magic)) != NO_ERROR
      || wire_write_exact (fd, &be_header, sizeof (be_header)) != NO_ERROR
      || wire_write_exact (fd, &command, sizeof (command)) != NO_ERROR
      || wire_write_exact (fd, &be_header, sizeof (be_header)) != NO_ERROR
      || wire_write_exact (fd, &data, sizeof (data)) != NO_ERROR
      || wire_write_exact (fd, &be_arg, sizeof (be_arg)) != NO_ERROR || wire_write_exact (fd, arg, arg_len) != NO_ERROR)
    {
      close (fd);
      return -1;
    }
  return fd;
}

static int
wire_connect_master (const char *host, int port, const char *db, const char *user, const char *passwd, int client_type)
{
  char msg[WIRE_ERR_MSG_MAX];
  int fd = wire_master_open (host, port, db, client_type);

  snprintf (msg, sizeof (msg), msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR, -ER_BO_CONNECT_FAILED), db,
	    host);
  if (fd < 0)
    {
      /* boot_client_initialize_css () of the legacy client set this error and returned the connection's own */
      wire_set_error (ER_BO_CONNECT_FAILED, msg);
      return errno == ETIMEDOUT ? ERR_CSS_TCP_CONNECT_TIMEDOUT : ERR_CSS_TCP_CANNOT_CONNECT_TO_MASTER;
    }

  /* the frame waits in the socket until the server reads it as the channel's first */
  cubconn::adoption::msg_header header;
  cubconn::adoption::direct_connect_body body;
  memset (&body, 0, sizeof (body));
  header.magic = cubconn::adoption::PROTO_MAGIC;
  header.op = (unsigned int) cubconn::adoption::msg_op::DIRECT_CONNECT;
  header.length = (unsigned int) sizeof (body);
  body.client_type = (unsigned char) client_type;
  wire_build_driver_header (body.driver_header, passwd);
  wire_build_db_info (body.db_info, db, user, passwd);
  if (wire_write_exact (fd, &header, sizeof (header)) != NO_ERROR
      || wire_write_exact (fd, &body, sizeof (body)) != NO_ERROR)
    {
      close (fd);
      wire_set_error (ER_BO_CONNECT_FAILED, msg);
      return ER_BO_CONNECT_FAILED;
    }

  if (!wire_wait_first_frame (fd))
    {
      close (fd);
      wire_set_error (ER_BO_CONNECT_FAILED, msg);
      return ER_BO_CONNECT_FAILED;
    }

  int err = wire_finish_connect (fd, db, host);
  if (err != NO_ERROR)
    {
      close (fd);
      return err;
    }
  wire_Fd = fd;
  wire_Local = false;
  wire_Master = true;
  return NO_ERROR;
}

int
csql_wire_connect (const char *db_name, const char *user_name, const char *passwd, int client_type)
{
  char db[64];
  char host[256];
  const char *at;

  wire_close_fd ();
  wire_set_error (0, NULL);
  wire_Prompt_password = false;
  wire_Tran_dirty = false;
  wire_Lost_before_send = false;

  if (db_name == NULL || db_name[0] == '\0')
    {
      wire_set_error (ER_FAILED, "no database name");
      return ER_FAILED;
    }
  if (user_name != NULL && strlen (user_name) >= DB_MAX_USER_LENGTH)
    {
      /* au_login's check, which csql previously hit before any network I/O;
       * the wire's db_info user field would silently truncate it */
      wire_set_error (ER_USER_NAME_TOO_LONG,
		      msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR, -ER_USER_NAME_TOO_LONG));
      return ER_USER_NAME_TOO_LONG;
    }
  at = strchr (db_name, '@');
  bool explicit_host = false;
  if (at != NULL)
    {
      size_t n = (size_t) (at - db_name);
      if (n >= sizeof (db))
	{
	  n = sizeof (db) - 1;
	}
      memcpy (db, db_name, n);
      db[n] = '\0';
      wire_copy (host, sizeof (host), at + 1);
      explicit_host = (host[0] != '\0');
    }
  else
    {
      wire_copy (db, sizeof (db), db_name);
      host[0] = '\0';
    }

  /* The thin path bypasses boot_client_initialize, including its client
   * configuration load. Restore that load before establishing a session. */
  if (sysprm_load_and_init_client (db, NULL) != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANT_LOAD_SYSPRM, 0);
      wire_set_error (ER_BO_CANT_LOAD_SYSPRM, er_msg ());
      return ER_BO_CANT_LOAD_SYSPRM;
    }

  if (host[0] == '\0')
    {
      /* a bare name takes its server host from databases.txt, as the legacy csql's boot did */
      DB_INFO *dir = cfg_find_db (db);
      if (dir != NULL && dir->num_hosts > 1)
	{
	  cfg_free_directory (dir);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_NO_EXPLICIT_SERVER_HOST, 0);
	  wire_set_error (ER_NET_NO_EXPLICIT_SERVER_HOST, er_msg ());
	  return ER_NET_NO_EXPLICIT_SERVER_HOST;
	}
      if (dir != NULL && dir->num_hosts == 1 && dir->hosts[0] != NULL)
	{
	  wire_copy (host, sizeof (host), dir->hosts[0]);
	}
      if (dir != NULL)
	{
	  cfg_free_directory (dir);
	}
    }

  int err;
  const char *env = getenv ("CUBRID_CSQL_BROKER_PORT");
  /* an explicit non-loopback host goes through cub_master so access_ip_control sees its IP;
   * an explicit broker port asks for the broker even when db@host names this machine */
  if (host[0] == '\0' || strcmp (host, "localhost") == 0
      || (env == NULL && (strcmp (host, "127.0.0.1") == 0 || (!explicit_host && wire_host_is_local (host)))))
    {
      if (host[0] != '\0' && strcmp (host, "localhost") != 0 && !wire_master_reachable (host))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CONNECT_FAILED, 2, db, host);
	  wire_set_error (ER_BO_CONNECT_FAILED, er_msg ());
	  return ER_BO_CONNECT_FAILED;
	}
      err = wire_connect_local (db, user_name, passwd, client_type);
    }
  else if (wire_Utility[0] != '\0' || env == NULL)
    {
      /* another host: through its cub_master, as the legacy client went. A thin command tool never goes through
       * a broker; a csql does when CUBRID_CSQL_BROKER_PORT names one. */
      err = wire_connect_master (host, prm_get_master_port_id (), db, user_name, passwd, client_type);
      wire_Port = prm_get_master_port_id ();
    }
  else
    {
      /* The broker handoff synthesizes the client type from ACCESS_MODE (a
       * broker property), so a remote thin csql cannot carry --read-only /
       * --sysadm / --skip-vacuum semantics, and the server lets no broker
       * session switch its triggers off.  Refuse those modes for db@host
       * rather than silently degrading to a plain RW broker session. */
      if (client_type != DB_CLIENT_TYPE_CSQL || wire_No_triggers)
	{
	  wire_set_error (ER_FAILED,
			  "--sysadm / --read-only / --skip-vacuum / --no-trigger-action are not supported for a remote "
			  "connection (db@host); use them on a local connection");
	  return ER_FAILED;
	}
      int port = (env != NULL && atoi (env) > 0) ? atoi (env) : WIRE_DEFAULT_BROKER_PORT;
      err = wire_connect_broker (host, port, db, user_name, passwd);
      wire_Port = port;
    }
  if (err != NO_ERROR)
    {
      return err;
    }

  wire_copy (wire_Db, sizeof (wire_Db), db);
  wire_copy (wire_Host, sizeof (wire_Host), host);
  wire_copy (wire_User, sizeof (wire_User), user_name != NULL ? user_name : "");
  wire_copy (wire_Passwd, sizeof (wire_Passwd), passwd != NULL ? passwd : "");
  wire_Client_type = client_type;
  /* the legacy client set db_Connect_status in db_restart; the wire
   * connection is its thin equivalent, and csql session commands gate on
   * this global (csql_session.c CMD_CHECK_CONNECT) */
  db_Connect_status = DB_CONNECTION_STATUS_CONNECTED;
  /* the statement blocks and the locale settings go through csql session commands, which a utility never runs */
  if (wire_apply_compile_parameters () != NO_ERROR
      || (wire_Utility[0] == '\0'
	  && (wire_apply_statement_blocks () != NO_ERROR || wire_apply_locale_parameters () != NO_ERROR)))
    {
      csql_wire_disconnect ();
      return wire_Err_code;
    }
  wire_cancel_thread_start ();
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_BO_CONNECTED_TO, 5,
	  wire_Utility[0] != '\0' ? wire_Utility : "csql", (int) getpid (), db, wire_Local ? "localhost" : host,
	  wire_Local ? 0 : wire_Port);
  return NO_ERROR;
}

void
csql_wire_disconnect (void)
{
  db_Connect_status = DB_CONNECTION_STATUS_NOT_CONNECTED;
  wire_Lost_before_send = false;
  wire_close_fd ();
}

bool
csql_wire_is_connected (void)
{
  return wire_Fd >= 0;
}

bool
csql_wire_lost_before_send (void)
{
  return wire_Lost_before_send;
}

int
csql_wire_last_error (char **msg)
{
  if (msg != NULL)
    {
      *msg = wire_Err_msg;
    }
  return wire_Err_code;
}

bool
csql_wire_tran_dirty (void)
{
  return wire_Tran_dirty;
}

bool
csql_wire_prompt_password (void)
{
  return wire_Prompt_password;
}

void
csql_wire_set_time_on (bool on)
{
  wire_Time_on = on;
}

void
csql_wire_set_echo_on (bool on)
{
  wire_Echo_on = on;
}

void
csql_wire_set_trace (bool on)
{
  wire_Trace_on = on;
}

void
csql_wire_set_interactive (bool on)
{
  wire_Interactive = on;
}

/* the session runs without triggers (csql --no-trigger-action) */
void
csql_wire_set_no_triggers (bool no_triggers)
{
  wire_No_triggers = no_triggers;
}

void
csql_wire_set_utility (const char *name, bool trust_os_user)
{
  wire_copy (wire_Utility, sizeof (wire_Utility), name);
  wire_Utility_trust_os_user = trust_os_user;
}

/*
 * csql_wire_tool_path () - a path of the tool's command line as the server, another process of this host, opens it
 *   return: path, or buf with /proc/<this process's id>/ for a file of this process's own (a pipe of the shell's
 *           process substitution, its standard input)
 *   buf(out): PATH_MAX bytes
 */
const char *
csql_wire_tool_path (const char *path, char *buf)
{
  /* this process's own names, and the same files under /proc/<pid>/; a name that ends in '/' is a prefix */
  static const char *const own[] = { "/dev/fd/", "/proc/self/", "/dev/stdin", "/dev/stdout", "/dev/stderr" };
  static const char *const proc[] = { "fd/", "", "fd/0", "fd/1", "fd/2" };

  for (size_t i = 0; path != NULL && i < sizeof (own) / sizeof (own[0]); i++)
    {
      const size_t length = strlen (own[i]);
      const bool prefix = own[i][length - 1] == '/';

      if (prefix ? strncmp (path, own[i], length) == 0 : strcmp (path, own[i]) == 0)
	{
	  snprintf (buf, PATH_MAX, "/proc/%d/%s%s", (int) getpid (), proc[i], prefix ? path + length : "");
	  return buf;
	}
    }
  return path;
}

void
csql_wire_set_file_checker (CSQL_WIRE_FILE_CHECKER checker)
{
  wire_File_checker = checker;
}

void
csql_wire_set_prompt_handler (CSQL_WIRE_PROMPT_HANDLER handler)
{
  wire_Prompt_handler = handler;
}

/* ------------------------------------------------------------------ */
/* CAS_FC_CSQL_REQUEST                                                */
/* ------------------------------------------------------------------ */

typedef struct
{
  char *buf;
  size_t len;
  size_t cap;
} wire_body;

static int
wire_body_append (wire_body * b, const void *data, size_t n)
{
  if (b->len + n > b->cap)
    {
      size_t new_cap = (b->cap == 0) ? 4096 : b->cap;
      while (b->len + n > new_cap)
	{
	  new_cap *= 2;
	}
      char *nb = (char *) realloc (b->buf, new_cap);
      if (nb == NULL)
	{
	  return ER_FAILED;
	}
      b->buf = nb;
      b->cap = new_cap;
    }
  memcpy (b->buf + b->len, data, n);
  b->len += n;
  return NO_ERROR;
}

static int
wire_arg_int (wire_body * b, int v)
{
  char tmp[8];
  wire_put_be32 (tmp, 4);
  wire_put_be32 (tmp + 4, (unsigned int) v);
  return wire_body_append (b, tmp, 8);
}

static int
wire_arg_char (wire_body * b, char c)
{
  char tmp[5];
  wire_put_be32 (tmp, 1);
  tmp[4] = c;
  return wire_body_append (b, tmp, 5);
}

static int
wire_arg_str (wire_body * b, const char *s)
{
  size_t n = strlen (s) + 1;
  char tmp[4];
  wire_put_be32 (tmp, (unsigned int) n);
  if (wire_body_append (b, tmp, 4) != NO_ERROR)
    {
      return ER_FAILED;
    }
  return wire_body_append (b, s, n);
}

static int
wire_flags_from_arg (const CSQL_ARGUMENT * a)
{
  int flags = 0;
  if (a->auto_commit)
    flags |= CAS_CSQL_FLAG_AUTO_COMMIT;
  if (a->continue_on_error)
    flags |= CAS_CSQL_FLAG_CONTINUE_ON_ERROR;
  if (a->plain_output)
    flags |= CAS_CSQL_FLAG_PLAIN_OUTPUT;
  if (a->skip_column_names)
    flags |= CAS_CSQL_FLAG_SKIP_COLUMN_NAMES;
  if (a->line_output)
    flags |= CAS_CSQL_FLAG_LINE_OUTPUT;
  if (a->query_output)
    flags |= CAS_CSQL_FLAG_QUERY_OUTPUT;
  if (a->loaddb_output)
    flags |= CAS_CSQL_FLAG_LOADDB_OUTPUT;
  if (wire_Echo_on)
    flags |= CAS_CSQL_FLAG_ECHO;
  if (wire_Time_on)
    flags |= CAS_CSQL_FLAG_TIME_ON;
  if (wire_Trace_on)
    flags |= CAS_CSQL_FLAG_QUERY_TRACE;
  if (a->sysadm)
    flags |= CAS_CSQL_FLAG_SYSADM;
  if (a->write_on_standby)
    flags |= CAS_CSQL_FLAG_WRITE_ON_STANDBY;
  if (a->midxkey_print)
    flags |= CAS_CSQL_FLAG_MIDXKEY_PRINT;
  if (a->pl_server_output)
    flags |= CAS_CSQL_FLAG_PL_SERVER_OUTPUT;
  if (a->trigger_action_flag)
    flags |= CAS_CSQL_FLAG_TRIGGER_ACTION;
  if (a->single_line_execution)
    flags |= CAS_CSQL_FLAG_SINGLE_LINE;
  if (a->read_only)
    flags |= CAS_CSQL_FLAG_READ_ONLY;
  if (wire_Interactive)
    flags |= CAS_CSQL_FLAG_INTERACTIVE;
  return flags;
}

/* Keep a result's pager open across log-only chunks, and close it before
 * replaying a different visible output channel. */
typedef struct
{
  FILE *stream;
  void (*previous_sigpipe) (int);
} wire_output;

static FILE *
wire_open_output (wire_output * output)
{
  if (output->stream == NULL)
    {
      output->stream = csql_popen (csql_Pager_cmd, csql_Output_fp);
      if (output->stream != csql_Output_fp)
	{
	  /* Quitting the pager is not a fatal broken pipe in csql. Socket
	   * sends on the cancellation thread already use MSG_NOSIGNAL. */
	  output->previous_sigpipe = signal (SIGPIPE, SIG_IGN);
	}
    }
  return output->stream;
}

static void
wire_close_output (wire_output * output)
{
  if (output->stream != NULL)
    {
      /* a pager pipe is flushed by its pclose; without a pager the stream is
       * csql_Output_fp, which keeps the fat client's stdio buffering */
      csql_pclose (output->stream, csql_Output_fp);
      output->stream = NULL;
    }
  if (output->previous_sigpipe != SIG_ERR)
    {
      signal (SIGPIPE, output->previous_sigpipe);
      output->previous_sigpipe = SIG_ERR;
    }
}

/* the server ended the session while no request was in flight, and said so: each later statement has this error */
static bool wire_Session_ended = false;

/* the error that the server sent for the end of an idle session, if there is one */
static bool
wire_take_session_end (void)
{
  char head[8], text[WIRE_ERR_MSG_MAX];
  char *reply = NULL;
  char c;
  int length;

  if (wire_Fd < 0 || recv (wire_Fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) != 1)
    {
      return wire_Session_ended;
    }
  if (wire_read_exact (wire_Fd, head, 8) == NO_ERROR && (length = (int) wire_get_be32 (head)) > 8
      && length <= WIRE_REPLY_LIMIT && (reply = (char *) malloc ((size_t) length)) != NULL
      && wire_read_exact (wire_Fd, reply, (size_t) length) == NO_ERROR && (int) wire_get_be32 (reply) < 0)
    {
      snprintf (text, sizeof (text), "%.*s", length - 8, reply + 8);
      wire_set_error ((int) wire_get_be32 (reply + 4), text);
      wire_Session_ended = true;
    }
  free (reply);
  wire_close_fd ();
  return wire_Session_ended;
}

/* the server closed the connection while no request was in flight */
static bool
wire_peer_closed (void)
{
  char c;
  ssize_t n = recv (wire_Fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);

  return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
}

static void
wire_set_lost_error (void)
{
  /* Thin csql matches the legacy client's boot_server_die_or_changed() ->
   * tran_abort_only_client(true) error (-111); thin command utilities keep -199
   * (unloaddb translates it and loaddb reports it). */
  int code = (wire_Utility[0] != '\0') ? ER_NET_SERVER_CRASHED : ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED;

  wire_set_error (code, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR, -code));
}

/* Send the assembled body and replay the reply; return the server status or
 * a negative code on a wire/server error. */
static int
wire_roundtrip (wire_body * b, bool replay)
{
  char head[8];
  int status = ER_FAILED;

  wire_Lost_before_send = false;
  if (wire_take_session_end ())
    {
      return ER_FAILED;		/* the error of the first statement stays */
    }
  wire_set_error (NO_ERROR, NULL);
  if (wire_Fd < 0 || wire_peer_closed ())
    {
      /* a request after the connection was lost, or after the server closed it while idle
       * (server stop): the fat client's server-down abort */
      wire_Lost_before_send = true;
      wire_close_fd ();
      wire_set_error (ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED,
		      msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR,
				      -ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED));
      return ER_FAILED;
    }

  wire_put_be32 (head, (unsigned int) b->len);
  memset (head + 4, 0xff, 4);

  pthread_mutex_lock (&wire_Cancel_mutex);
  while (wire_Cancel_inflight)
    {
      pthread_cond_wait (&wire_Cancel_cv, &wire_Cancel_mutex);
    }
  if (wire_Cancel_thread_up)
    {
      for (;;)
	{
	  if (sem_trywait (&wire_Cancel_sem) == 0)
	    {
	      continue;
	    }
	  if (errno == EINTR)
	    {
	      continue;
	    }
	  break;
	}
    }
  wire_Next_gen = (wire_Next_gen <= 0 || wire_Next_gen >= INT_MAX) ? 1 : wire_Next_gen + 1;
  wire_Active_gen = wire_Next_gen;
  pthread_mutex_unlock (&wire_Cancel_mutex);

  if (wire_write_exact (wire_Fd, head, 8) != NO_ERROR || wire_write_exact (wire_Fd, b->buf, b->len) != NO_ERROR)
    {
      wire_set_lost_error ();
      wire_close_fd ();
      return ER_FAILED;
    }

  wire_output output = { NULL, SIG_ERR };
next_frame:
  char rh[8];
  int read_status = wire_read_exact (wire_Fd, rh, 8);
  if (read_status != NO_ERROR)
    {
      wire_clear_active_request ();
      wire_close_output (&output);
      wire_set_lost_error ();
      wire_close_fd ();
      return ER_FAILED;
    }
  /* Bound the reply so a broken endpoint cannot force an unbounded malloc.
   * The server caps its render at 32 MiB (CSQL_CAPTURE_LIMIT); allow generous
   * framing headroom above that. */
  int length = (int) wire_get_be32 (rh);
  if (length < 4 || length > WIRE_REPLY_LIMIT)
    {
      wire_clear_active_request ();
      wire_close_output (&output);
      wire_set_error (ER_FAILED, "malformed reply");
      wire_close_fd ();
      return ER_FAILED;
    }
  char *reply = (char *) malloc ((size_t) length);
  if (reply == NULL || wire_read_exact (wire_Fd, reply, (size_t) length) != NO_ERROR)
    {
      wire_clear_active_request ();
      wire_close_output (&output);
      free (reply);
      wire_set_lost_error ();
      wire_close_fd ();
      return ER_FAILED;
    }

  int first = (int) wire_get_be32 (reply);
  if (first < 0)
    {
      wire_clear_active_request ();
      wire_close_output (&output);
      /* error frame: [indicator][code][msg]; msg is not guaranteed
       * NUL-terminated, so copy it with an explicit bounded length */
      int code = (length >= 8) ? (int) wire_get_be32 (reply + 4) : ER_FAILED;
      if (length > 8)
	{
	  int mlen = length - 8;
	  char tmp[WIRE_ERR_MSG_MAX];
	  int n = (mlen < (int) sizeof (tmp) - 1) ? mlen : (int) sizeof (tmp) - 1;
	  memcpy (tmp, reply + 8, (size_t) n);
	  tmp[n] = '\0';
	  wire_set_error (code, tmp);
	}
      else
	{
	  wire_set_error (code, "server error");
	}
      free (reply);
      return code < 0 ? code : ER_FAILED;
    }
  if (length < 9)
    {
      wire_clear_active_request ();
      wire_close_output (&output);
      free (reply);
      wire_set_error (ER_FAILED, "short reply");
      wire_close_fd ();
      return ER_FAILED;
    }
  status = (int) wire_get_be32 (reply + 4);
  wire_Tran_dirty = (reply[8] != 0);

  /* replay ordered out/err chunks (size_t arithmetic: no signed overflow) */
  size_t pos = 9;
  size_t ulength = (size_t) length;
  bool saw_end = false;
  bool saw_more = false;
  bool lost = false;		/* the server gave the request up: this reply is the session's last */
  bool framing_error = false;
  while (pos < ulength)
    {
      int tag = (unsigned char) reply[pos];
      pos += 1;
      if (tag == CAS_CSQL_CHUNK_END)
	{
	  saw_end = true;
	  break;
	}
      if (tag == CAS_CSQL_CHUNK_MORE)
	{
	  saw_more = true;
	  break;
	}
      if (tag != CAS_CSQL_CHUNK_OUT && tag != CAS_CSQL_CHUNK_ERR && tag != CAS_CSQL_CHUNK_LOG
	  && tag != CAS_CSQL_CHUNK_STDOUT && tag != CAS_CSQL_CHUNK_USER && tag != CAS_CSQL_CHUNK_CODESET
	  && tag != CAS_CSQL_CHUNK_FLUSH && tag != CAS_CSQL_CHUNK_UTIL_LOG && tag != CAS_CSQL_CHUNK_PROMPT
	  && tag != CAS_CSQL_CHUNK_FILE && tag != CAS_CSQL_CHUNK_LOST)
	{
	  framing_error = true;
	  break;
	}
      if (pos + 4 > ulength)
	{
	  framing_error = true;
	  break;
	}
      int clen_i = (int) wire_get_be32 (reply + pos);
      pos += 4;
      if (clen_i < 0 || (size_t) clen_i > ulength - pos)
	{
	  framing_error = true;
	  break;
	}
      int clen = clen_i;
      if (tag == CAS_CSQL_CHUNK_LOG)
	{
	  /* er_set_area_error expects three aligned ints and a terminated
	   * message. Validate the wire record before handing it to the logger. */
	  if (clen < 13 || (int) wire_get_be32 (reply + pos) >= NO_ERROR
	      || (int) wire_get_be32 (reply + pos) <= ER_LAST_ERROR
	      || wire_get_be32 (reply + pos + 4) > ER_MAX_SEVERITY
	      || wire_get_be32 (reply + pos + 8) != (unsigned int) clen || reply[pos + clen - 1] != '\0')
	    {
	      framing_error = true;
	      break;
	    }
	  char *area = (char *) malloc ((size_t) clen);
	  if (area == NULL)
	    {
	      wire_close_output (&output);
	      free (reply);
	      wire_set_error (ER_OUT_OF_VIRTUAL_MEMORY, "out of memory while receiving error log");
	      wire_close_fd ();
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  memcpy (area, reply + pos, (size_t) clen);
	  (void) er_set_area_error (area);
	  free (area);
	  pos += (size_t) clen;
	  continue;
	}
      if (tag == CAS_CSQL_CHUNK_USER)
	{
	  /* au_login rejects names of DB_MAX_USER_LENGTH bytes or more */
	  size_t n = ((size_t) clen < sizeof (wire_Session_user)) ? (size_t) clen : sizeof (wire_Session_user) - 1;
	  memcpy (wire_Session_user, reply + pos, n);
	  wire_Session_user[n] = '\0';
	  pos += (size_t) clen;
	  continue;
	}
      if (tag == CAS_CSQL_CHUNK_CODESET)
	{
	  char num[16];
	  size_t n = ((size_t) clen < sizeof (num)) ? (size_t) clen : sizeof (num) - 1;
	  memcpy (num, reply + pos, n);
	  num[n] = '\0';
	  wire_Db_codeset = atoi (num);
	  pos += (size_t) clen;
	  continue;
	}
      if (tag == CAS_CSQL_CHUNK_UTIL_LOG)
	{
	  /* what the utility wrote into its log beside, or without, its stderr */
	  if (replay && clen > 0)
	    {
	      util_log_write_errstr ("%.*s", clen, reply + pos);
	    }
	  pos += (size_t) clen;
	  continue;
	}
      if (tag == CAS_CSQL_CHUNK_PROMPT)
	{
	  /* the server waits for the answer: 4 ints and 3 terminated strings */
	  const char *text[3] = { "", "", "" };
	  char answer[CAS_CSQL_PROMPT_ANSWER_MAX + 1] = "";
	  char frame[12];
	  size_t at = pos + 16;
	  int prompt_status = ER_FAILED;
	  int i;

	  for (i = 0; i < 3 && clen >= 16 && reply[pos + clen - 1] == '\0' && at < pos + (size_t) clen; i++)
	    {
	      text[i] = reply + at;
	      at += strlen (text[i]) + 1;
	    }
	  if (i < 3)
	    {
	      framing_error = true;
	      break;
	    }
	  wire_close_output (&output);
	  if (wire_Prompt_handler != NULL)
	    {
	      prompt_status = (*wire_Prompt_handler) ((int) wire_get_be32 (reply + pos),
						      (int) wire_get_be32 (reply + pos + 4),
						      (int) wire_get_be32 (reply + pos + 8),
						      (int) wire_get_be32 (reply + pos + 12), text[0], text[1], text[2],
						      answer);
	    }
	  wire_put_be32 (frame, (unsigned int) (4 + strlen (answer)));
	  memset (frame + 4, 0xff, 4);
	  wire_put_be32 (frame + 8, (unsigned int) prompt_status);
	  if (wire_write_exact (wire_Fd, frame, sizeof (frame)) != NO_ERROR
	      || wire_write_exact (wire_Fd, answer, strlen (answer)) != NO_ERROR)
	    {
	      framing_error = true;
	      break;
	    }
	  pos += (size_t) clen;
	  continue;
	}
      if (tag == CAS_CSQL_CHUNK_FILE)
	{
	  /* the server waits for the answer: a status, then what was read */
	  char *answer;
	  char frame[12];
	  int answer_size = 0, file_status;

	  if (clen < CAS_CSQL_FILE_HEAD_SIZE || (answer = (char *) malloc (CAS_CSQL_FILE_IO_MAX)) == NULL)
	    {
	      framing_error = true;
	      break;
	    }
	  file_status = wire_file_op ((int) wire_get_be32 (reply + pos), (int) wire_get_be32 (reply + pos + 4),
				      (int) wire_get_be32 (reply + pos + 8), (int) wire_get_be32 (reply + pos + 12),
				      (off_t) (((unsigned long long) wire_get_be32 (reply + pos + 16) << 32)
					       | wire_get_be32 (reply + pos + 20)),
				      reply + pos + CAS_CSQL_FILE_HEAD_SIZE, clen - CAS_CSQL_FILE_HEAD_SIZE, answer,
				      &answer_size);
	  wire_put_be32 (frame, (unsigned int) (4 + answer_size));
	  memset (frame + 4, 0xff, 4);
	  wire_put_be32 (frame + 8, (unsigned int) file_status);
	  /* an answer the server no longer takes (it gave the request up) is not an error here: its last reply,
	   * or the end of the connection, is read next */
	  if (wire_write_exact (wire_Fd, frame, sizeof (frame)) == NO_ERROR)
	    {
	      (void) wire_write_exact (wire_Fd, answer, (size_t) answer_size);
	    }
	  free (answer);
	  pos += (size_t) clen;
	  continue;
	}
      if (tag == CAS_CSQL_CHUNK_LOST)
	{
	  lost = true;
	  pos += (size_t) clen;
	  continue;
	}
      if (tag == CAS_CSQL_CHUNK_FLUSH)
	{
	  /* the fat client flushed its stdout here (plan dumps), which places a later error in 2>&1 */
	  if (replay)
	    {
	      fflush (stdout);
	    }
	  pos += (size_t) clen;
	  continue;
	}
      FILE *fp = (tag == CAS_CSQL_CHUNK_ERR) ? csql_Error_fp : (tag == CAS_CSQL_CHUNK_STDOUT) ? stdout : csql_Output_fp;
      if (replay && tag != CAS_CSQL_CHUNK_OUT)
	{
	  wire_close_output (&output);
	}
      if (replay && tag == CAS_CSQL_CHUNK_OUT && fp != NULL)
	{
	  fp = wire_open_output (&output);
	}
      if (!replay && tag == CAS_CSQL_CHUNK_ERR && clen > 0)
	{
	  char msg[WIRE_ERR_MSG_MAX];
	  size_t n = ((size_t) clen < sizeof (msg) - 1) ? (size_t) clen : sizeof (msg) - 1;
	  memcpy (msg, reply + pos, n);
	  msg[n] = '\0';
	  wire_set_error (ER_FAILED, msg);
	}
      if (replay && fp != NULL && clen > 0)
	{
	  /* server text is UTF-8; apply the console conversion the fat
	   * client would have applied while rendering */
	  if (csql_text_utf8_to_console != NULL)
	    {
	      char *con_buf = NULL;
	      int con_size = 0;
	      if ((*csql_text_utf8_to_console) (reply + pos, clen, &con_buf, &con_size) == NO_ERROR && con_buf != NULL)
		{
		  fwrite (con_buf, 1, (size_t) con_size, fp);
		  free (con_buf);
		}
	      else
		{
		  fwrite (reply + pos, 1, (size_t) clen, fp);
		}
	    }
	  else
	    {
	      fwrite (reply + pos, 1, (size_t) clen, fp);
	    }
	  /* fat csql parity: only the error stream is unbuffered; results stay in the stdio
	   * buffer until the reply ends, so a later statement's error precedes them in 2>&1 */
	  if (tag == CAS_CSQL_CHUNK_ERR)
	    {
	      fflush (fp);
	    }
	}
      pos += (size_t) clen;
    }
  if (saw_more && !framing_error)
    {
      if (wire_Utility[0] != '\0' && csql_Output_fp != NULL)
	{
	  /* a utility flushed what it printed at each step (statdump -i, loaddb log) */
	  fflush (csql_Output_fp);
	}
      /* keep the pager open and the request active: the next frame continues this reply */
      free (reply);
      goto next_frame;
    }
  wire_clear_active_request ();
  wire_close_output (&output);
  if (csql_Output_fp != NULL)
    {
      fflush (csql_Output_fp);
    }
  if (csql_Error_fp != NULL)
    {
      fflush (csql_Error_fp);
    }
  fflush (stdout);

  free (reply);

  /* a truncated/garbled frame must not read as a successful statement */
  if (framing_error || !saw_end)
    {
      wire_set_error (ER_FAILED, "malformed reply framing");
      wire_close_fd ();
      return ER_FAILED;
    }
  if (lost)
    {
      /* what the server still printed is shown; then as a reply that never came */
      wire_set_error (ER_NET_SERVER_CRASHED,
		      msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR, -ER_NET_SERVER_CRASHED));
      wire_close_fd ();
      return ER_FAILED;
    }
  return status;
}

int
csql_wire_execute (const CSQL_ARGUMENT * csql_arg, int input_type, int line_no, const char *text)
{
  wire_body b = { NULL, 0, 0 };
  char fc = (char) CAS_FC_CSQL_REQUEST;
  char widths[4096];
  char line_map[4096];
  char in_path[PATH_MAX];
  const char *in_file = "";

  csql_column_widths_serialize (widths, sizeof (widths));
  line_map[0] = '\0';
  if (input_type == 2)		/* EDITOR_INPUT */
    {
      csql_edit_contents_serialize_line_map (line_map, sizeof (line_map));
    }
  if (csql_arg->in_file_name != NULL)
    {
      /* the server's ddl audit copies the input file (logddl_file_backup) from its own working directory */
      in_file = realpath (csql_arg->in_file_name, in_path) != NULL ? in_path : csql_arg->in_file_name;
    }

  if (wire_body_append (&b, &fc, 1) != NO_ERROR
      || wire_arg_int (&b, CAS_CSQL_SUB_EXECUTE) != NO_ERROR
      || wire_arg_int (&b, wire_flags_from_arg (csql_arg)) != NO_ERROR
      || wire_arg_int (&b, input_type) != NO_ERROR
      || wire_arg_int (&b, line_no) != NO_ERROR || wire_arg_int (&b, csql_arg->string_width) != NO_ERROR)
    {
      free (b.buf);
      wire_set_error (ER_FAILED, "out of memory");
      return ER_FAILED;
    }
  char delims[3] = { csql_arg->column_delimiter, csql_arg->column_enclosure, '\0' };
  if (csql_arg->column_delimiter == -1 && csql_arg->column_enclosure == -1)
    {
      delims[0] = '\0';
    }
  if (wire_arg_str (&b, delims) != NO_ERROR
      || wire_arg_str (&b, widths) != NO_ERROR
      || wire_arg_str (&b, in_file) != NO_ERROR
      || wire_arg_str (&b, text) != NO_ERROR || wire_arg_str (&b, line_map) != NO_ERROR)
    {
      free (b.buf);
      wire_set_error (ER_FAILED, "out of memory");
      return ER_FAILED;
    }

  int status = wire_roundtrip (&b, true);
  free (b.buf);
  return status;
}

static int
wire_session_cmd (int flags, int string_width, const char *widths, const char *line, bool replay)
{
  wire_body b = { NULL, 0, 0 };
  char fc = (char) CAS_FC_CSQL_REQUEST;

  if (wire_body_append (&b, &fc, 1) != NO_ERROR
      || wire_arg_int (&b, CAS_CSQL_SUB_SESSION_CMD) != NO_ERROR
      || wire_arg_int (&b, flags) != NO_ERROR
      || wire_arg_int (&b, string_width) != NO_ERROR
      || wire_arg_str (&b, widths) != NO_ERROR || wire_arg_str (&b, line) != NO_ERROR)
    {
      free (b.buf);
      wire_set_error (ER_FAILED, "out of memory");
      return ER_FAILED;
    }

  int status = wire_roundtrip (&b, replay);
  free (b.buf);
  return status;
}

/*
 * csql_wire_connect_cdc () - open the CDC API's session on the server of db through host's cub_master at port, as
 *			      develop's CDC client reached its server
 *   return: NO_ERROR, or the error of the connection or of the login (csql_wire_last_error)
 */
int
csql_wire_connect_cdc (const char *host, int port, const char *db, const char *user, const char *passwd)
{
  int err;

  wire_close_fd ();
  wire_set_error (0, NULL);
  if (strlen (db) >= SRV_CON_DBNAME_SIZE || strlen (user) >= DB_MAX_USER_LENGTH
      || strlen (passwd) >= SRV_CON_DBPASSWD_SIZE)
    {
      wire_set_error (ER_FAILED, "a name or password too long for the connection");
      return ER_FAILED;
    }
  wire_Cdc = true;
  err = wire_connect_master (host, port, db, user, passwd, DB_CLIENT_TYPE_DEFAULT);
  wire_Cdc = false;
  return err;
}

/*
 * csql_wire_cdc () - one request of the CDC API on its session (CAS_CSQL_SUB_CDC)
 *   return: NO_ERROR with the server's packed answer in *answer (malloc'ed, the caller frees it);
 *	     ER_NET_SERVER_CRASHED when the connection is lost or the server ended the session (it no longer owns
 *	     CDC); another negative code for an error the server sent instead of an answer
 *   op(in): CAS_CSQL_CDC_*
 *   request(in): the packed request, request_size bytes
 */
int
csql_wire_cdc (int op, const char *request, int request_size, char **answer, int *answer_size)
{
  wire_body b = { NULL, 0, 0 };
  char fc = (char) CAS_FC_CSQL_REQUEST;
  char head[8], size_word[4];
  char *reply = NULL;
  int length, err = ER_NET_SERVER_CRASHED;
  size_t pos;

  *answer = NULL;
  *answer_size = 0;
  if (wire_Fd < 0)
    {
      return ER_NET_SERVER_CRASHED;
    }
  wire_put_be32 (size_word, (unsigned int) request_size);
  if (wire_body_append (&b, &fc, 1) != NO_ERROR || wire_arg_int (&b, CAS_CSQL_SUB_CDC) != NO_ERROR
      || wire_arg_int (&b, op) != NO_ERROR || wire_body_append (&b, size_word, 4) != NO_ERROR
      || (request_size > 0 && wire_body_append (&b, request, (size_t) request_size) != NO_ERROR))
    {
      free (b.buf);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  wire_put_be32 (head, (unsigned int) b.len);
  memset (head + 4, 0xff, 4);
  if (wire_write_exact (wire_Fd, head, 8) != NO_ERROR || wire_write_exact (wire_Fd, b.buf, b.len) != NO_ERROR)
    {
      free (b.buf);
      wire_close_fd ();
      return ER_NET_SERVER_CRASHED;
    }
  free (b.buf);

  /* the reply: its length and CAS info, then the result code, the status, the transaction byte and the chunks */
  if (wire_read_exact (wire_Fd, head, 8) != NO_ERROR)
    {
      wire_close_fd ();
      return ER_NET_SERVER_CRASHED;
    }
  length = (int) wire_get_be32 (head);
  if (length < 8 || length > WIRE_REPLY_LIMIT || (reply = (char *) malloc ((size_t) length)) == NULL
      || wire_read_exact (wire_Fd, reply, (size_t) length) != NO_ERROR)
    {
      free (reply);
      wire_close_fd ();
      return ER_NET_SERVER_CRASHED;
    }
  if ((int) wire_get_be32 (reply) < 0)
    {
      /* an error frame: [indicator][code][message] */
      err = (int) wire_get_be32 (reply + 4);
      free (reply);
      return err < 0 ? err : ER_FAILED;
    }
  for (pos = 9; length >= 9 && pos + 5 <= (size_t) length;)
    {
      const int tag = (unsigned char) reply[pos];
      const size_t chunk = wire_get_be32 (reply + pos + 1);

      if (tag == CAS_CSQL_CHUNK_END || chunk > (size_t) length - pos - 5)
	{
	  break;
	}
      if (tag == CAS_CSQL_CHUNK_CDC)
	{
	  /* malloc's alignment is the packing's: the answer is unpacked in place */
	  *answer = (char *) malloc (chunk > 0 ? chunk : 1);
	  if (*answer == NULL)
	    {
	      err = ER_OUT_OF_VIRTUAL_MEMORY;
	      break;
	    }
	  memcpy (*answer, reply + pos + 5, chunk);
	  *answer_size = (int) chunk;
	  err = NO_ERROR;
	  break;
	}
      pos += 5 + chunk;
    }
  free (reply);
  if (err == ER_NET_SERVER_CRASHED)
    {
      /* a reply without the answer is a broken stream */
      wire_close_fd ();
    }
  return err;
}

int
csql_wire_utility (const int *int_args, const char *const *str_args)
{
  wire_body b = { NULL, 0, 0 };
  char fc = (char) CAS_FC_CSQL_REQUEST;
  bool ok;
  int i;

  ok = (wire_body_append (&b, &fc, 1) == NO_ERROR && wire_arg_int (&b, CAS_CSQL_SUB_UTILITY) == NO_ERROR
	&& wire_arg_str (&b, wire_Utility) == NO_ERROR);
  for (i = 0; ok && i < CAS_CSQL_UTILITY_INT_ARGS; i++)
    {
      ok = wire_arg_int (&b, int_args[i]) == NO_ERROR;
    }
  for (i = 0; ok && i < CAS_CSQL_UTILITY_STR_ARGS; i++)
    {
      ok = wire_arg_str (&b, str_args[i] != NULL ? str_args[i] : "") == NO_ERROR;
    }
  if (!ok)
    {
      free (b.buf);
      wire_set_error (ER_FAILED, "out of memory");
      return ER_FAILED;
    }

  int status = wire_roundtrip (&b, true);
  free (b.buf);
  return status;
}

int
csql_wire_session_cmd (const CSQL_ARGUMENT * csql_arg, const char *line)
{
  char widths[4096];

  csql_column_widths_serialize (widths, sizeof (widths));
  return wire_session_cmd (wire_flags_from_arg (csql_arg), csql_arg->string_width, widths, line, true);
}

/* This must precede every other request: the server accepts file-only settings
 * during connection initialization, without relaxing the runtime SET policy. */
static int
wire_apply_compile_parameters (void)
{
  char parameters[LINE_MAX];
  wire_body body = { NULL, 0, 0 };
  char fc = (char) CAS_FC_CSQL_REQUEST;

  if (sysprm_print_client_compile_parameters (parameters, sizeof (parameters)) != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANT_LOAD_SYSPRM, 0);
      wire_set_error (ER_BO_CANT_LOAD_SYSPRM, er_msg ());
      return ER_BO_CANT_LOAD_SYSPRM;
    }
  if (wire_body_append (&body, &fc, 1) != NO_ERROR || wire_arg_int (&body, CAS_CSQL_SUB_INIT_PARAMETERS) != NO_ERROR
      || wire_arg_str (&body, parameters) != NO_ERROR
      || wire_arg_int (&body, prm_get_bool_value (PRM_ID_TEST_MODE) ? 1 : 0) != NO_ERROR)
    {
      free_and_init (body.buf);
      wire_set_error (ER_FAILED, "out of memory");
      return ER_FAILED;
    }
#if !defined (CSQL_THIN)
  if (strcmp (wire_Utility, "backupdb") == 0 || strcmp (wire_Utility, "unloaddb") == 0
      || strcmp (wire_Utility, "loaddb") == 0)
    {
      const TZ_DATA *tzd;

      if (tz_load () != NO_ERROR || (tzd = tz_get_data ()) == NULL)
	{
	  int tz_err = er_errid () != NO_ERROR ? er_errid () : ER_TZ_LOAD_ERROR;
	  wire_set_error (tz_err, er_msg ());
	  free_and_init (body.buf);
	  return tz_err;
	}
      if (wire_arg_str (&body, tzd->checksum) != NO_ERROR || wire_arg_str (&body, wire_Utility) != NO_ERROR)
	{
	  free_and_init (body.buf);
	  wire_set_error (ER_FAILED, "out of memory");
	  return ER_FAILED;
	}
    }
#endif
  int status = wire_roundtrip (&body, false);
  free_and_init (body.buf);
  if (status != NO_ERROR && wire_Err_code == NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANT_LOAD_SYSPRM, 0);
      wire_set_error (ER_BO_CANT_LOAD_SYSPRM, er_msg ());
    }
  return status;
}

/* Seed these client-only guards once per connection. Sending both false and
 * true preserves client configuration independently of the server defaults;
 * later explicit SETs on the same session remain effective. */
static int
wire_apply_statement_blocks (void)
{
  char line[128];

  snprintf (line, sizeof (line), ";set block_ddl_statement=%c;block_nowhere_statement=%c",
	    prm_get_bool_value (PRM_ID_BLOCK_DDL_STATEMENT) ? 'y' : 'n',
	    prm_get_bool_value (PRM_ID_BLOCK_NOWHERE_STATEMENT) ? 'y' : 'n');
  /* This configuration-only request must not disable triggers before the
   * first SQL request supplies the user's --no-trigger-action setting. */
  int status = wire_session_cmd (CAS_CSQL_FLAG_TRIGGER_ACTION, 0, "", line, false);
  if (status != NO_ERROR)
    {
      if (wire_Err_code == NO_ERROR)
	{
	  wire_set_error (ER_FAILED, "cannot apply csql statement-blocking configuration");
	}
      return wire_Err_code;
    }
  return NO_ERROR;
}

/* Explicit client locale settings used to reach the session through the fat
 * client's parameter handshake. Leave unset values to the DB-derived defaults,
 * and seed configured values once so later SETs remain local to the connection. */
static int
wire_apply_locale_parameters (void)
{
  const PARAM_ID params[] = { PRM_ID_INTL_DATE_LANG, PRM_ID_INTL_NUMBER_LANG, PRM_ID_INTL_COLLATION, PRM_ID_TIMEZONE };

  for (size_t i = 0; i < sizeof (params) / sizeof (params[0]); i++)
    {
      const char *value = prm_get_string_value (params[i]);
      char line[4096];
      size_t used;

      if (value == NULL)
	{
	  continue;
	}
      used = snprintf (line, sizeof (line), ";set %s=\"", prm_get_name (params[i]));
      for (const char *p = value; *p != '\0'; p++)
	{
	  if (used + 4 > sizeof (line))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANT_LOAD_SYSPRM, 0);
	      wire_set_error (ER_BO_CANT_LOAD_SYSPRM, er_msg ());
	      return ER_BO_CANT_LOAD_SYSPRM;
	    }
	  if (*p == '\\' || *p == '"')
	    {
	      line[used++] = '\\';
	    }
	  line[used++] = *p;
	}
      line[used++] = '"';
      line[used] = '\0';
      if (wire_session_cmd (CAS_CSQL_FLAG_TRIGGER_ACTION, 0, "", line, false) != NO_ERROR)
	{
	  if (wire_Err_code == NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANT_LOAD_SYSPRM, 0);
	      wire_set_error (ER_BO_CANT_LOAD_SYSPRM, er_msg ());
	    }
	  return wire_Err_code;
	}
    }
  return NO_ERROR;
}

int
csql_wire_tran (char op)
{
  wire_body b = { NULL, 0, 0 };
  char fc = (char) CAS_FC_CSQL_REQUEST;

  if (wire_body_append (&b, &fc, 1) != NO_ERROR
      || wire_arg_int (&b, CAS_CSQL_SUB_TRAN) != NO_ERROR || wire_arg_char (&b, op) != NO_ERROR)
    {
      free (b.buf);
      wire_set_error (ER_FAILED, "out of memory");
      return ER_FAILED;
    }

  int status = wire_roundtrip (&b, true);
  free (b.buf);
  return status;
}

/* The identity behind the \u \d \h prompt escapes.  The thin client never
 * runs db_restart, so db_get_user_name () and friends have nothing local to
 * report.  The user is asked per call, as the fat client asked per prompt,
 * because login () changes it on the server; NULL if the request failed. */
const char *
csql_wire_user_name (void)
{
  wire_body b = { NULL, 0, 0 };
  char fc = (char) CAS_FC_CSQL_REQUEST;

  if (wire_body_append (&b, &fc, 1) != NO_ERROR || wire_arg_int (&b, CAS_CSQL_SUB_USER_NAME) != NO_ERROR)
    {
      free (b.buf);
      wire_set_error (ER_FAILED, "out of memory");
      return NULL;
    }

  wire_Session_user[0] = '\0';
  int status = wire_roundtrip (&b, false);
  free (b.buf);
  return status < 0 ? NULL : wire_Session_user;
}

/* The fat client checked a multibyte prompt against lang_charset (), which
 * its boot took from the database; the thin client's comes from the
 * environment, so the server is asked.  -1 (INTL_CODESET_NONE) on failure. */
int
csql_wire_db_codeset (void)
{
  wire_body b = { NULL, 0, 0 };
  char fc = (char) CAS_FC_CSQL_REQUEST;

  if (wire_body_append (&b, &fc, 1) != NO_ERROR || wire_arg_int (&b, CAS_CSQL_SUB_DB_CODESET) != NO_ERROR)
    {
      free (b.buf);
      wire_set_error (ER_FAILED, "out of memory");
      return -1;
    }

  wire_Db_codeset = -1;
  int status = wire_roundtrip (&b, false);
  free (b.buf);
  return status < 0 ? -1 : wire_Db_codeset;
}

const char *
csql_wire_db_name (void)
{
  return wire_Db;
}

const char *
csql_wire_host_name (void)
{
  return wire_Local ? "localhost" : wire_Host;
}

/* ------------------------------------------------------------------ */
/* cancel                                                             */
/* ------------------------------------------------------------------ */

/* async-signal-safe: called from the SIGINT handler */
void
csql_wire_cancel (void)
{
  sig_atomic_t gen = wire_Active_gen;
  if (wire_Cancel_thread_up && gen != 0)
    {
      wire_Cancel_gen = gen;
      (void) sem_post (&wire_Cancel_sem);
    }
}

static void
wire_cancel_send (void)
{
  unsigned int token = 0;
  unsigned int session_id = 0;
  bool local = false, master = false;
  char db[64];
  char host[256];
  int port = 0;
  int client_type = 0;
  unsigned short client_port = 0;

  pthread_mutex_lock (&wire_Cancel_mutex);
  sig_atomic_t active = wire_Active_gen;
  sig_atomic_t target = wire_Cancel_gen;
  if (wire_Fd < 0 || wire_Token == 0 || active == 0 || target != active)
    {
      pthread_mutex_unlock (&wire_Cancel_mutex);
      return;
    }
  wire_Cancel_inflight = true;
  token = wire_Token;
  session_id = wire_Session_id;
  local = wire_Local;
  master = wire_Master;
  client_type = wire_Client_type;
  wire_copy (db, sizeof (db), wire_Db);
  wire_copy (host, sizeof (host), wire_Host);
  port = wire_Port;
  if (!local && !master)
    {
      struct sockaddr_in local_addr;
      socklen_t local_len = sizeof (local_addr);
      if (getsockname (wire_Fd, (struct sockaddr *) &local_addr, &local_len) == 0)
	{
	  client_port = ntohs (local_addr.sin_port);
	}
    }
  pthread_mutex_unlock (&wire_Cancel_mutex);

  struct timeval tv;
  tv.tv_sec = WIRE_CANCEL_TIMEOUT_SEC;
  tv.tv_usec = 0;

  if (local || master)
    {
      /* the cancel is the first frame of a second connection: to the server's own socket, or from another
       * host through its cub_master as a remote adoption channel */
      int fd = -1;
      bool connected;

      if (master)
	{
	  fd = wire_master_open (host, prm_get_master_port_id (), db, client_type);
	  connected = fd >= 0;
	}
      else
	{
	  char path[512];
	  struct sockaddr_un addr;

	  wire_adoption_socket_path (db, path, sizeof (path));
	  fd = socket (AF_UNIX, SOCK_STREAM, 0);
	  memset (&addr, 0, sizeof (addr));
	  addr.sun_family = AF_UNIX;
	  wire_copy (addr.sun_path, sizeof (addr.sun_path), path);
	  connected = fd >= 0 && connect (fd, (struct sockaddr *) &addr, sizeof (addr)) == 0;
	}
      if (fd >= 0)
	{
	  (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
	  (void) setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof (tv));
	  if (connected)
	    {
	      cubconn::adoption::msg_header header;
	      cubconn::adoption::session_ref_body body;
	      memset (&body, 0, sizeof (body));
	      header.magic = cubconn::adoption::PROTO_MAGIC;
	      header.op = (unsigned int) cubconn::adoption::msg_op::CANCEL;
	      header.length = (unsigned int) sizeof (body);
	      body.token = token;
	      body.session_id = session_id;
	      body.client_port = 0;
	      body.has_session_id = 1;
	      if (wire_write_exact (fd, &header, sizeof (header)) == NO_ERROR
		  && wire_write_exact (fd, &body, sizeof (body)) == NO_ERROR)
		{
		  cubconn::adoption::msg_header rheader;
		  cubconn::adoption::cancel_reply_body rbody;
		  if (wire_read_exact (fd, &rheader, sizeof (rheader)) == NO_ERROR
		      && rheader.magic == cubconn::adoption::PROTO_MAGIC
		      && rheader.op == (unsigned int) cubconn::adoption::msg_op::CANCEL_REPLY
		      && rheader.length == sizeof (rbody))
		    {
		      (void) wire_read_exact (fd, &rbody, sizeof (rbody));
		    }
		}
	    }
	  close (fd);
	}
    }
  else
    {
      /* "QC" cancel packet with session_id to the broker port */
      struct addrinfo hints, *res = NULL;
      char port_str[16];
      memset (&hints, 0, sizeof (hints));
      hints.ai_family = AF_INET;
      hints.ai_socktype = SOCK_STREAM;
      snprintf (port_str, sizeof (port_str), "%d", port);
      if (getaddrinfo (host, port_str, &hints, &res) == 0 && res != NULL)
	{
	  int fd = socket (res->ai_family, res->ai_socktype, res->ai_protocol);
	  if (fd >= 0)
	    {
	      (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
	      (void) setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof (tv));
	      if (connect (fd, res->ai_addr, res->ai_addrlen) == 0)
		{
		  char msg[10 + SESSION_ID_SIZE];
		  msg[0] = 'Q';
		  msg[1] = 'C';
		  wire_put_be32 (msg + 2, token);
		  msg[6] = (char) (client_port >> 8);
		  msg[7] = (char) client_port;
		  msg[8] = (char) BROKER_SUPPORT_SESSION_CANCEL;
		  msg[9] = 0;
		  wire_put_be32 (msg + 10, session_id);
		  if (wire_write_exact (fd, msg, sizeof (msg)) == NO_ERROR)
		    {
		      char reply[4];
		      (void) wire_read_exact (fd, reply, 4);
		    }
		}
	      close (fd);
	    }
	  freeaddrinfo (res);
	}
    }

  pthread_mutex_lock (&wire_Cancel_mutex);
  wire_Cancel_inflight = false;
  pthread_cond_broadcast (&wire_Cancel_cv);
  pthread_mutex_unlock (&wire_Cancel_mutex);
}
