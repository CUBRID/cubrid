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
 * cas.c -
 */

#ident "$Id$"

#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <assert.h>

#if defined(WINDOWS)
#include <winsock2.h>
#include <windows.h>
#include <process.h>
#include <sys/timeb.h>
#include <dbgHelp.h>
#else /* WINDOWS */
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif /* WINDOWS */

#include "cas_common.h"
#include "cas_common_main.h"
#include "cas_common_vars.h"
#include "broker_shm.h"
#include "broker_util.h"
#include "broker_env_def.h"
#include "broker_filename.h"
#include "cas_log.h"
#include "cas_common_execute.h"
#include "perf_monitor.h"
#include "cas_sql_log2.h"
#include "error_manager.h"
#include "transaction_cl.h"
#include "ddl_log.h"

#include "cas.h"
#include "cas_network.h"
#include "cas_function.h"
#include "cas_net_buf.h"
#include "query_replace.h"
#include "cas_execute.h"
#include "cas_helper.h"
#include "connection_support.hpp"
#include "method_callback.hpp"
#include "network_interface_cl.h"
#include "broker_process_size.h"
#include "cas_ssl.h"
#include "release_string.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

static char cas_db_name[MAX_HA_DBINFO_LENGTH];
static char cas_db_user[SRV_CON_DBUSER_SIZE];
static char cas_db_passwd[SRV_CON_DBPASSWD_SIZE];

/* ========================================================================
 * Function Tables
 * ======================================================================== */
static T_SERVER_FUNC server_fn_table[] = {
  fn_end_tran,			/* CAS_FC_END_TRAN */
  fn_prepare,			/* CAS_FC_PREPARE */
  fn_execute,			/* CAS_FC_EXECUTE */
  fn_get_db_parameter,		/* CAS_FC_GET_DB_PARAMETER */
  fn_set_db_parameter,		/* CAS_FC_SET_DB_PARAMETER */
  fn_close_req_handle,		/* CAS_FC_CLOSE_REQ_HANDLE */
  fn_cursor,			/* CAS_FC_CURSOR */
  fn_fetch,			/* CAS_FC_FETCH */
  fn_schema_info,		/* CAS_FC_SCHEMA_INFO */
  fn_oid_get,			/* CAS_FC_OID_GET */
  fn_oid_put,			/* CAS_FC_OID_SET */
  fn_deprecated,		/* CAS_FC_DEPRECATED1 *//* fn_glo_new */
  fn_deprecated,		/* CAS_FC_DEPRECATED2 *//* fn_glo_save */
  fn_deprecated,		/* CAS_FC_DEPRECATED3 *//* fn_glo_load */
  fn_get_db_version,		/* CAS_FC_GET_DB_VERSION */
  fn_get_class_num_objs,	/* CAS_FC_GET_CLASS_NUM_OBJS */
  fn_oid,			/* CAS_FC_OID_CMD */
  fn_collection,		/* CAS_FC_COLLECTION */
  fn_next_result,		/* CAS_FC_NEXT_RESULT */
  fn_execute_batch,		/* CAS_FC_EXECUTE_BATCH */
  fn_execute_array,		/* CAS_FC_EXECUTE_ARRAY */
  fn_cursor_update,		/* CAS_FC_CURSOR_UPDATE */
  fn_get_attr_type_str,		/* CAS_FC_GET_ATTR_TYPE_STR */
  fn_get_query_info,		/* CAS_FC_GET_QUERY_INFO */
  fn_deprecated,		/* CAS_FC_DEPRECATED4 *//* fn_glo_cmd */
  fn_savepoint,			/* CAS_FC_SAVEPOINT */
  fn_parameter_info,		/* CAS_FC_PARAMETER_INFO */
  fn_xa_prepare,		/* CAS_FC_XA_PREPARE */
  fn_xa_recover,		/* CAS_FC_XA_RECOVER */
  fn_xa_end_tran,		/* CAS_FC_XA_END_TRAN */
  fn_con_close,			/* CAS_FC_CON_CLOSE */
  fn_check_cas,			/* CAS_FC_CHECK_CAS */
  fn_make_out_rs,		/* CAS_FC_MAKE_OUT_RS */
  fn_get_generated_keys,	/* CAS_FC_GET_GENERATED_KEYS */
  fn_lob_new,			/* CAS_FC_LOB_NEW */
  fn_lob_write,			/* CAS_FC_LOB_WRITE */
  fn_lob_read,			/* CAS_FC_LOB_READ */
  fn_end_session,		/* CAS_FC_END_SESSION */
  fn_get_row_count,		/* CAS_FC_GET_ROW_COUNT */
  fn_get_last_insert_id,	/* CAS_FC_GET_LAST_INSERT_ID */
  fn_prepare_and_execute,	/* CAS_FC_PREPARE_AND_EXECUTE */
  fn_cursor_close,		/* CAS_FC_CURSOR_CLOSE */
  fn_not_supported,		/* CAS_FC_GET_SHARD_INFO */
  fn_set_cas_change_mode,	/* CAS_FC_SET_CAS_CHANGE_MODE */
  fn_stream_send_data,		/* CAS_FC_STREAM_SEND_DATA */
  fn_stream_end,		/* CAS_FC_STREAM_END */
  fn_stream_init,		/* CAS_FC_STREAM_INIT */
  fn_stream_abort,		/* CAS_FC_STREAM_ABORT */
  fn_stream_read_open,		/* CAS_FC_STREAM_READ_OPEN */
  fn_stream_read,		/* CAS_FC_STREAM_READ */
  fn_stream_release		/* CAS_FC_STREAM_RELEASE */
};

static const char *server_func_name[] = {
  "end_tran",
  "prepare",
  "execute",
  "get_db_parameter",
  "set_db_parameter",
  "close_req_handle",
  "cursor",
  "fetch",
  "schema_info",
  "oid_get",
  "oid_put",
  "glo_new(deprecated)",
  "glo_save(deprecated)",
  "glo_load(deprecated)",
  "get_db_version",
  "get_class_num_objs",
  "oid",
  "collection",
  "next_result",
  "execute_batch",
  "execute_array",
  "cursor_update",
  "get_attr_type_str",
  "get_query_info",
  "glo_cmd(deprecated)",
  "savepoint",
  "parameter_info",
  "xa_prepare",
  "xa_recover",
  "xa_end_tran",
  "con_close",
  "check_cas",
  "fn_make_out_rs",
  "fn_get_generated_keys",
  "fn_lob_new",
  "fn_lob_write",
  "fn_lob_read",
  "fn_end_session",
  "fn_get_row_count",
  "fn_get_last_insert_id",
  "fn_prepare_and_execute",
  "fn_cursor_close",
  "fn_get_shard_info",
  "fn_set_cas_change_mode",
  "fn_stream_send_data",
  "fn_stream_end",
  "fn_stream_init",
  "fn_stream_abort",
  "fn_stream_read_open",
  "fn_stream_read",
  "fn_stream_release"
};

static_assert (sizeof (server_fn_table) / sizeof (server_fn_table[0]) == CAS_FC_MAX - 1,
	       "server_fn_table must have one entry per CAS function code");
static_assert (sizeof (server_func_name) / sizeof (server_func_name[0]) == CAS_FC_MAX - 1,
	       "server_func_name must have one entry per CAS function code");


static void set_db_connection_info (void);
static void clear_db_connection_info (void);
static bool need_database_reconnect (void);
static FN_RETURN process_request (SOCKET sock_fd, T_NET_BUF * net_buf, T_REQ_INFO * req_info, SOCKET srv_sock_fd);
static void cas_apply_stmt_fail (int func_code, T_NET_BUF * net_buf, T_REQ_INFO * req_info);

#if defined(WINDOWS)
LONG WINAPI CreateMiniDump (struct _EXCEPTION_POINTERS *pException);
#endif /* WINDOWS */

/* Main functions */
static int cas_main (void);
static int shard_cas_main (void);
static int cas_init (void);
static int cas_init_shm (void);
static int cas_register_to_proxy (SOCKET proxy_sock_fd);
static int net_read_process (SOCKET proxy_sock_fd, MSG_HEADER * client_msg_header, T_REQ_INFO * req_info);
static void set_db_parameter (void);

/* Callback functions for cas_main_loop() */
static int cas_init_specific (void);
static int cas_db_connect (SOCKET client_sock_fd, const char *db_name, const char *db_user, const char *db_passwd,
			   const char *url, T_REQ_INFO * req_info, char *cas_info);
static void cas_post_db_connect (void *context, struct timeval *cas_start_time, int shm_as_index, int client_ip_addr,
				 char *db_name, char *db_user, const char *url, bool is_new_connection);
static void cas_cleanup_session (void);
static FN_RETURN cas_serve_helper (void);

/* Protocol functions */
static void cas_send_connect_reply_to_driver (T_BROKER_VERSION protocol, SOCKET client_sock_fd, char *cas_info);
static void cas_make_session_for_driver (char *out);
static void cas_set_session_id (T_BROKER_VERSION protocol, char *session);
static bool cas_check_session_renewed (SESSION_ID session_id);

/* the session the driver asked for (cas_set_session_id ()); DB_EMPTY_SESSION if none */
static SESSION_ID cas_requested_session_id = DB_EMPTY_SESSION;
static char cas_requested_session_key[SERVER_SESSION_KEY_SIZE];

#if defined(WINDOWS)
int WINAPI
WinMain (HINSTANCE hInstance,	// handle to current instance
	 HINSTANCE hPrevInstance,	// handle to previous instance
	 LPSTR lpCmdLine,	// pointer to command line
	 int nShowCmd		// show state of window
  )
#else /* WINDOWS */
int
main (int argc, char *argv[])
#endif
{
  int res = 0;

#if !defined(WINDOWS)
  cas_register_signal_handlers ();
#endif /* WINDOWS */

  if (cas_init () < 0)
    {
      fprintf (stderr, "CAS initialization failed. Exiting.\n");
      return -1;
    }

#if !defined(WINDOWS)
  program_name = argv[0];
  if (argc == 2 && strcmp (argv[1], "--version") == 0)
    {
      printf ("%s\n", rel_build_number ());
      return 0;
    }
#else /* !WINDOWS */
  program_name = APPL_SERVER_CAS_NAME;
#endif /* !WINDOWS */

  memset (&req_info, 0, sizeof (req_info));

  set_cubrid_home ();

  if (cas_shard_flag == ON)
    {
      res = shard_cas_main ();
    }
  else
    {
      res = cas_main ();
    }

  return res;
}

/* once-per-process initialization for the non-shard CAS (cub_cas).
 * invoked by cas_main_loop() before the request loop. */
static int
cas_init_specific (void)
{
  /* attach to the query replace rule segment built by the broker.  a shard or CGW broker
   * never publishes one (broker_shm.c leaves query_replace_shm_key at 0), so this is a
   * no-op there.  the CAS_FOR_CGW guard is defensive: cas.c is built only into cub_cas. */
#if !defined(CAS_FOR_CGW)
  qr_init (shm_appl);
#endif
  ux_stmt_cache_lend_to_routines ();
  cubmethod::set_helper_starter (ux_start_helpers);
  return 0;
}

/*
 * cas_apply_stmt_fail - fail the reply of a request whose statement has to fail
 *   return: none
 *   func_code(in): function code of the request
 *   net_buf(in/out): reply
 *   req_info(in/out): request information
 *
 * Note: the engine may clear an error (lock timeout, interrupt, server down, deadlock victim) and still report
 *       success, or report another error. The reply is replaced before the auto commit is decided, so that a
 *       failed statement is rolled back instead of committed, and a server down still makes CAS reconnect.
 *       A statement the server has already committed keeps its reply: it can no longer be rolled back.
 *       Otherwise a statement that succeeded keeps its changes, so the transaction must not commit.
 */
static void
cas_apply_stmt_fail (int func_code, T_NET_BUF * net_buf, T_REQ_INFO * req_info)
{
  int mark = er_stmt_fail_get ();

  if (mark == NO_ERROR)
    {
      return;
    }

  if (ER_IS_SERVER_DOWN_ERROR (mark))
    {
      /* reconnect, also when the reply stands below */
      as_info->reset_flag = TRUE;
    }

  /* batch and array execution report each query on its own */
  if (func_code == CAS_FC_EXECUTE_BATCH || func_code == CAS_FC_EXECUTE_ARRAY)
    {
      return;
    }

  if (tran_was_latest_query_committed ())
    {
      /* the server committed the statement at the end of its execution (auto commit). A failure after that cannot
       * undo it, so the reply stands; the error is only logged. See er_stmt_fail_forget_committed (). */
      (void) er_stmt_fail_forget_committed ();
      return;
    }

  if (err_info.err_indicator == DBMS_ERROR_INDICATOR && er_stmt_fail_is_reported_by (err_info.err_number))
    {
      return;
    }

  /* err_info is cleared for each request; net_buf->err_code is not the statement's result */
  if (err_info.err_number == 0 && ux_executed_may_write ())
    {
      /* a statement that succeeded fails after its changes were made; see tran_stmt_fail_resolve () */
      tran_set_rollback_required ();
    }

  (void) er_stmt_fail_raise ();
  (void) ERROR_INFO_SET_FORCE (mark, DBMS_ERROR_INDICATOR);
  NET_BUF_ERR_SET (net_buf);

  if (req_info->need_auto_commit == TRAN_AUTOCOMMIT)
    {
      req_info->need_auto_commit = TRAN_AUTOROLLBACK;
    }
}

static int
cas_main (void)
{
  CAS_MAIN_OPS ops = {
    .init_specific = cas_init_specific,	/* attach query replace rule segment, lend the statement cache */
    .pre_db_connect = NULL,	/* No pre-connect processing for cas.c */
    .db_connect = cas_db_connect,
    .post_db_connect = cas_post_db_connect,
    .cleanup_session = cas_cleanup_session,
    .process_request = process_request,
    .set_session_id = cas_set_session_id,
    .send_connect_reply = cas_send_connect_reply_to_driver,
    .serve_helper = cas_serve_helper,
    .context = NULL
  };

  return cas_main_loop (&ops);
}

static_assert (SERVER_SESSION_KEY_SIZE + sizeof (SESSION_ID) + SESSION_SECRET_SIZE == DRIVER_SESSION_SIZE,
	       "server session key + session id + session secret must be exactly the driver session id size");

static void
cas_make_session_for_driver (char *out)
{
  size_t size = 0;
  SESSION_ID session;


  memcpy (out + size, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE);
  size += SERVER_SESSION_KEY_SIZE;
  session = db_get_session_id ();
  session = htonl (session);
  memcpy (out + size, &session, sizeof (SESSION_ID));
  size += sizeof (SESSION_ID);
  memcpy (out + size, db_get_session_secret (), SESSION_SECRET_SIZE);
}

static void
cas_set_session_id (T_BROKER_VERSION protocol, char *session)
{
  SESSION_ID id = DB_EMPTY_SESSION;

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (protocol, PROTOCOL_V3))
    {
      id = *(SESSION_ID *) (session + SERVER_SESSION_KEY_SIZE);
      id = ntohl (id);
      cas_requested_session_id = id;
      memcpy (cas_requested_session_key, session, SERVER_SESSION_KEY_SIZE);
      db_set_server_session_key (session);
      db_set_session_secret (session + SERVER_SESSION_KEY_SIZE + sizeof (SESSION_ID));
      db_set_session_id (id);
      cas_log_write_and_end (0, false, "session id for connection %u", id);
    }
  else
    {
      /* always create new session for old drivers */
      char key[] =
	{ (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF };
      char secret[SESSION_SECRET_SIZE] = { 0 };

      cas_log_write_and_end (0, false, "session id (old protocol) for connection 0");
      cas_requested_session_id = DB_EMPTY_SESSION;
      db_set_server_session_key (key);
      db_set_session_secret (secret);
      db_set_session_id (DB_EMPTY_SESSION);
    }
}

static void
cas_send_connect_reply_to_driver (T_BROKER_VERSION protocol, SOCKET client_sock_fd, char *cas_info)
{
  char msgbuf[CAS_CONNECTION_REPLY_SIZE + 8];
  char *p = msgbuf;
  char sessid[DRIVER_SESSION_SIZE];
  int v;

  cas_make_session_for_driver (sessid);

  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (protocol, PROTOCOL_V4))
    {
      v = htonl (CAS_CONNECTION_REPLY_SIZE);
    }
  else if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (protocol, PROTOCOL_V3))
    {
      v = htonl (CAS_CONNECTION_REPLY_SIZE_V3);
    }
  else
    {
      v = htonl (CAS_CONNECTION_REPLY_SIZE_PRIOR_PROTOCOL_V3);
    }
  memcpy (p, &v, sizeof (int));
  p += sizeof (int);
  if (cas_info_size > 0)
    {
      memcpy (p, cas_info, cas_info_size);
      p += cas_info_size;
    }
  v = htonl (getpid ());
  memcpy (p, &v, CAS_PID_SIZE);
  p += CAS_PID_SIZE;
  memcpy (p, cas_bi_get_broker_info (), BROKER_INFO_SIZE);
  p += BROKER_INFO_SIZE;
  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (protocol, PROTOCOL_V4))
    {
      v = htonl (shm_as_index + 1);
      memcpy (p, &v, CAS_PID_SIZE);
      p += CAS_PID_SIZE;
    }
  if (DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (protocol, PROTOCOL_V3))
    {
      memcpy (p, sessid, DRIVER_SESSION_SIZE);
      p += DRIVER_SESSION_SIZE;
    }
  else
    {
      v = htonl (db_get_session_id ());
      memcpy (p, &v, SESSION_ID_SIZE);
      p += SESSION_ID_SIZE;
    }
  net_write_stream (client_sock_fd, msgbuf, p - msgbuf);
}

static int
cas_db_connect (SOCKET client_sock_fd, const char *db_name, const char *db_user, const char *db_passwd, const char *url,
		T_REQ_INFO * req_info, char *cas_info)
{
  int err_code;
  char *db_err_msg = NULL;
  err_code = ux_database_connect ((char *) db_name, (char *) db_user, (char *) db_passwd, &db_err_msg);
  if (err_code >= 0)
    {
      /* give the client the state it had in its session; a login user that cannot be given back refuses the
       * connection, rather than run the client as another user */
      err_code = ux_restore_session_state (cas_check_session_renewed (db_get_session_id ()));
      if (err_code < 0)
	{
	  db_err_msg = strdup (err_info.err_string);
	}
    }
  if (err_code < 0)
    {
      char msg_buf[LINE_MAX];
      cas_info[CAS_INFO_STATUS] = CAS_INFO_STATUS_INACTIVE;

      net_write_error (client_sock_fd, req_info->client_version, req_info->driver_info, cas_info, cas_info_size,
		       err_info.err_indicator, err_info.err_number, db_err_msg);
      if (db_err_msg == NULL)
	{
	  snprintf (msg_buf, LINE_MAX, "connect db %s user %s url %s, error:%d.", db_name, db_user, url,
		    err_info.err_number);
	}
      else
	{
	  snprintf (msg_buf, LINE_MAX, "connect db %s user %s url %s, error:%d, %s", db_name, db_user, url,
		    err_info.err_number, db_err_msg);
	}

      cas_log_write_and_end (0, false, "%s", msg_buf);
      cas_slow_log_write_and_end (NULL, 0, "%s", msg_buf);
      cas_finish_session (client_sock_fd, ssl_client);
      FREE_MEM (db_err_msg);
      return -1;
    }

  qr_load_dbuser_has_rules (as_info->database_name, db_user);

  return err_code;
}

static void
cas_post_db_connect (void *context, struct timeval *cas_start_time, int shm_as_index, int client_ip_addr, char *db_name,
		     char *db_user, const char *url, bool is_new_connection)
{
  SESSION_ID session_id;

  session_id = db_get_session_id ();
  as_info->session_id = session_id;

  if (shm_appl->access_log == ON)
    {
      ACCESS_LOG_TYPE type = (is_new_connection) ? NEW_CONNECTION : CLIENT_CHANGED;

      cas_access_log (cas_start_time, shm_as_index, client_ip_addr, db_name, db_user, type);
    }

  cas_log_write_and_end (0, false, "connect db %s@%s user %s url %s" " session id %u", as_info->database_name,
			 as_info->database_host, db_user, url, session_id);
}

/*
 * cas_check_session_renewed () - log it when the client did not get the session it asked for
 *
 * return : true if the client reconnected to its session
 * session_id (in) : the session the client got
 */
static bool
cas_check_session_renewed (SESSION_ID session_id)
{
  const char *reason;

  if (cas_requested_session_id == DB_EMPTY_SESSION)
    {
      return false;
    }

  if (cas_requested_session_id == session_id
      && memcmp (cas_requested_session_key, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE) == 0)
    {
      return true;
    }

  /* the key changes when the server restarts; the driver may also have connected to another server (HA) */
  if (memcmp (cas_requested_session_key, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE) != 0)
    {
      reason = "server restarted or changed";
    }
  else
    {
      reason = "expired or rejected";
    }

  cas_log_write_and_end (0, false, "session renewed: %u -> %u (%s)", cas_requested_session_id, session_id, reason);

  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_RENEWED, 3, cas_requested_session_id, session_id,
	  reason);
  er_clear ();

  return false;
}

typedef struct
{
  FN_RETURN fn_ret;
} CAS_CLEANUP_CONTEXT;

/* Get fn_ret from cas_main_loop() */
extern FN_RETURN cas_main_fn_ret;

static void
cas_cleanup_session (void)
{
  if (!is_xa_prepared ())
    {
      if (ux_end_tran (CCI_TRAN_ROLLBACK, false, true) < 0)
	{
	  as_info->reset_flag = TRUE;
	}
    }

  if (cas_shutdown_signo)
    {
      /*
       * Shutting down due to a signal.
       * Leaves the server-side session intact so the client can restore it upon 
       * reconnecting to another CAS; cas_final() disconnects without sending 
       * a session termination request to the server.
       */
      return;
    }

  if (cas_main_fn_ret != FN_KEEP_SESS)
    {
      ux_end_session ();
      /* the server session, and with it any stream session it held, is gone */
      ux_stream_reset ();
    }

  if (is_xa_prepared ())
    {
      ux_database_shutdown (true);
      /* Note: db_name, db_user, db_passwd should be available from context */
    }

  if (as_info->reset_flag == TRUE)
    {
      ux_database_shutdown (true);
      as_info->reset_flag = FALSE;
      cas_set_db_connect_status (-1);	/* DB_CONNECTION_STATUS_RESET */
    }
}

/*
 * cas_serve_helper () - serve the session of the client, a CAS of this broker, as a helper connection of it: run
 *			 the SQL of the stored procedures that the parallel workers of that session call
 *
 * return : FN_CLOSE_CONN, or FN_KEEP_SESS to keep the session at cas_cleanup_session ()
 *
 * Note: the client connected with its own session (cas_set_session_id ()), and this CAS has the state the session
 *	 keeps for its client (ux_restore_session_state ()). The server sends this CAS back when the request that
 *	 asked for helper connections ends. This CAS then takes a session of its own again: ending the session at
 *	 cas_cleanup_session () must not end the one it served.
 */
static FN_RETURN
cas_serve_helper (void)
{
  /* the server gives a session of its own to a connection it does not let into the one asked for */
  if (!cas_check_session_renewed (db_get_session_id ()))
    {
      return FN_CLOSE_CONN;
    }

  cas_log_write_and_end (0, false, "helper connection of session %u", db_get_session_id ());
  /* shown as BUSY by the broker monitor, not as one that waits for a request of its client */
  strcpy (as_info->log_msg, "helper connection");
  as_info->fn_status = FN_STATUS_BUSY;
  if (db_commit_transaction () == NO_ERROR)
    {
      (void) pl_serve_callback (true);
    }
  as_info->log_msg[0] = '\0';
  cas_log_write_and_end (0, false, "helper connection sent back");

  if (ux_leave_session () < 0)
    {
      as_info->reset_flag = TRUE;
      return FN_KEEP_SESS;
    }
  return FN_CLOSE_CONN;
}

static int
shard_cas_main (void)
{
  T_NET_BUF net_buf;
  SOCKET proxy_sock_fd = INVALID_SOCKET;
  int err_code;
  int one = 1;
  FN_RETURN fn_ret = FN_KEEP_CONN;

  struct timeval cas_start_time;

  int error;

  bool is_first = true;

  net_buf_init (&net_buf, cas_get_client_version ());
  net_buf.data = (char *) MALLOC (SHARD_NET_BUF_ALLOC_SIZE);
  if (net_buf.data == NULL)
    {
      return -1;
    }
  net_buf.alloc_size = SHARD_NET_BUF_ALLOC_SIZE;

  as_info->service_ready_flag = TRUE;
  as_info->con_status = CON_STATUS_IN_TRAN;
  as_info->cur_keep_con = KEEP_CON_DEFAULT;
  errors_in_transaction = 0;
#if !defined(WINDOWS)
  psize_at_start = as_info->psize = getsize (getpid ());
#endif /* !WINDOWS */

  stripped_column_name = shm_appl->stripped_column_name;

conn_retry:
  if (is_first == false)
    {
      do
	{
	  SLEEP_SEC (1);
	  /*
	   * Waits for the RESTART/STOP status set on our slot by the broker to clear.
	   * Because sleep() returns early upon receiving a signal, we must check for 
	   * shutdown signals here; otherwise, the wait will simply resume and the 
	   * shutdown request will be ignored without being acted on.
	   */
	  if (cas_shutdown_signo)
	    {
	      cas_final ();	/* does not return */
	    }
	}
      while (as_info->uts_status == UTS_STATUS_RESTART || as_info->uts_status == UTS_STATUS_STOP);
    }
  is_first = false;

  net_timeout_set (-1);

  cas_log_open (broker_name);
  cas_slow_log_open (broker_name);
  cas_log_write_and_end (0, true, "CAS STARTED pid %d", getpid ());

  /* This is a only use in proxy-cas internal message */
  req_info.client_version = CAS_PROTO_CURRENT_VER;

  set_cas_info_size ();

  gettimeofday (&cas_start_time, NULL);

  int ret;
  ret = snprintf (cas_db_name, MAX_HA_DBINFO_LENGTH - 1, "%s@%s", shm_appl->shard_conn_info[shm_shard_id].db_name,
		  shm_appl->shard_conn_info[shm_shard_id].db_host);

  if (ret < 0)
    {
      assert (false);
      FREE (net_buf.data);
      return -1;
    }

  set_db_connection_info ();

  if (as_info->reset_flag == TRUE)
    {
      cas_set_db_connect_status (-1);	/* DB_CONNECTION_STATUS_RESET */
      as_info->reset_flag = FALSE;
    }

#if defined(WINDOWS)
  __try
  {
#endif /* WINDOWS */

    if (cas_db_user[0] != '\0')
      {
	err_code = ux_database_connect (cas_db_name, cas_db_user, cas_db_passwd, NULL);
	if (err_code < 0)
	  {
	    clear_db_connection_info ();
	    SLEEP_SEC (1);
	    goto finish_cas;
	  }

	ux_set_default_setting ();

	cas_log_write_and_end (0, false, "connect db %s user %s", cas_db_name, cas_db_user);
      }

    as_info->uts_status = UTS_STATUS_IDLE;

  conn_proxy_retry:
    /*
     * Both retry branches below sleep and jump back here. Without this check,
     * a shutdown signal arriving while the proxy is unreachable would be ignored.
     */
    if (cas_shutdown_signo)
      {
	cas_final ();		/* does not return */
      }

    net_timeout_set (NET_DEFAULT_TIMEOUT);

#if defined(WINDOWS)
    proxy_sock_fd = net_connect_proxy (shm_proxy_id);
#else /* WINDOWS */
    proxy_sock_fd = net_connect_proxy ();
#endif /* !WINDOWS */

    if (IS_INVALID_SOCKET (proxy_sock_fd))
      {
	SLEEP_SEC (1);
	goto conn_proxy_retry;
      }

    net_timeout_set (-1);

    setsockopt (proxy_sock_fd, IPPROTO_TCP, TCP_NODELAY, (char *) &one, sizeof (one));

    error = cas_register_to_proxy (proxy_sock_fd);
    if (error)
      {
	CLOSE_SOCKET (proxy_sock_fd);
	SLEEP_SEC (1);
	goto conn_proxy_retry;
      }

#if defined(WINDOWS)
    as_info->uts_status = UTS_STATUS_BUSY;
#endif /* WINDOWS */
    errors_in_transaction = 0;

    net_timeout_set (NET_DEFAULT_TIMEOUT);

    as_info->cur_sql_log2 = shm_appl->sql_log2;
    sql_log2_init (broker_name, shm_as_index, as_info->cur_sql_log2, false);
    setsockopt (proxy_sock_fd, IPPROTO_TCP, TCP_NODELAY, (char *) &one, sizeof (one));

    if (IS_INVALID_SOCKET (proxy_sock_fd))
      {
	goto conn_proxy_retry;
      }

    as_info->auto_commit_mode = FALSE;
    cas_log_write_and_end (0, false, "DEFAULT isolation_level %d, " "lock_timeout %d", cas_default_isolation_level,
			   cas_default_lock_timeout);

    if (shm_appl->statement_pooling)
      {
	as_info->cur_statement_pooling = ON;
      }
    else
      {
	as_info->cur_statement_pooling = OFF;
      }
/* TODO : SHARD, assume KEEP_CON_ON*/
    as_info->cur_keep_con = KEEP_CON_ON;

    as_info->cci_default_autocommit = shm_appl->cci_default_autocommit;
    req_info.need_rollback = TRUE;

    gettimeofday (&tran_start_time, NULL);
    gettimeofday (&query_start_time, NULL);
    tran_timeout = 0;
    query_timeout = 0;

    er_init (NULL, ER_NEVER_EXIT);

    for (;;)
      {
	cas_log_error_handler_begin ();
	fn_ret = FN_KEEP_CONN;
	as_info->con_status = CON_STATUS_OUT_TRAN;
	/* keeping a session was decided for the previous connection's session, do not carry it over */
	db_set_keep_session (false);

	while (fn_ret == FN_KEEP_CONN && !cas_shutdown_signo)
	  {
#if !defined(WINDOWS)
	    signal (SIGUSR1, query_cancel);
#endif /* !WINDOWS */

	    fn_ret = process_request (proxy_sock_fd, &net_buf, &req_info, INVALID_SOCKET);
	    cas_log_error_handler_clear ();
#if !defined(WINDOWS)
	    signal (SIGUSR1, SIG_IGN);
#endif /* !WINDOWS */
	    as_info->last_access_time = time (NULL);

	    if (as_info->con_status == CON_STATUS_OUT_TRAN
		&& hm_srv_handle_get_current_count () >= shm_appl->max_prepared_stmt_count)
	      {
		fn_ret = FN_CLOSE_CONN;
	      }
	  }
	/* This is a only use in proxy-cas internal message */
	req_info.client_version = CAS_PROTO_CURRENT_VER;

	if (as_info->cur_statement_pooling)
	  {
	    hm_srv_handle_free_all (true);
	  }

	if (!is_xa_prepared ())
	  {
	    ux_end_tran (CCI_TRAN_ROLLBACK, false, true);
	  }

	/* On a shutdown signal, keep the session on the server alone. See cas_cleanup_session (). */
	if (fn_ret != FN_KEEP_SESS && !cas_shutdown_signo)
	  {
	    ux_end_session ();
	  }

	if ((as_info->reset_flag == TRUE || is_xa_prepared ()) && !cas_shutdown_signo)
	  {
	    ux_database_shutdown (true);
	    as_info->reset_flag = FALSE;
	    cas_set_db_connect_status (-1);	/* DB_CONNECTION_STATUS_RESET */
	  }

	cas_log_error_handler_end ();
      finish_cas:
#if defined(WINDOWS)
	as_info->close_flag = 1;
#endif /* WINDOWS */

	cas_log_write_and_end (0, true, "disconnect");
	cas_log_write2 (sql_log2_get_filename ());
	cas_log_write_and_end (0, false, "STATE idle");
	cas_log_close (true);
	cas_slow_log_close ();
	sql_log2_end (true);

#if defined(WINDOWS)
	cas_req_count++;
#endif /* WINDOWS */
	CLOSE_SOCKET (proxy_sock_fd);

	if (restart_is_needed () || cas_shutdown_signo)
	  {
	    cas_final ();
	    return 0;
	  }
	else if (fn_ret == FN_GRACEFUL_DOWN)
	  {
	    as_info->uts_status = UTS_STATUS_STOP;
	  }
	else
	  {
	    as_info->uts_status = UTS_STATUS_CON_WAIT;
	  }

	goto conn_retry;
      }
#if defined(WINDOWS)
  }
  __except (CreateMiniDump (GetExceptionInformation ()))
  {
  }
#endif /* WINDOWS */

  return 0;
}

static int
cas_init ()
{
  if (cas_init_shm () < 0)
    {
      return -1;
    }

  assert (sizeof (broker_name) == sizeof (shm_appl->broker_name));
  strcpy (broker_name, shm_appl->broker_name);

  set_cubrid_file (FID_SQL_LOG_DIR, shm_appl->log_dir);
  set_cubrid_file (FID_SLOW_LOG_DIR, shm_appl->slow_log_dir);
  set_cubrid_file (FID_CUBRID_ERR_DIR, shm_appl->err_log_dir);

  as_pid_file_create (broker_name, as_info->as_id);
  as_db_err_log_set (broker_name, shm_proxy_id, shm_shard_id, shm_shard_cas_id, shm_as_index, cas_shard_flag);

  /* Set database shutdown callback for cas.c specific implementation */
  cas_set_database_shutdown_callback (ux_database_shutdown);

  /*
   * Registered unconditionally: a shard CAS must notice a shutdown request while
   * waiting on the server, just as a CAS does.
   */
  css_register_abort_server_wait_fn (cas_abort_server_wait);

  if (cas_shard_flag == OFF)
    {
      css_register_check_server_alive_fn (check_server_alive);
      css_register_server_timeout_fn (set_hang_check_time);
    }
  return 0;
}

static int
cas_init_shm (void)
{
  char *p;
  int as_shm_key;
  int pxy_id, shd_id, shard_cas_id, as_id;

  p = getenv (APPL_SERVER_SHM_KEY_STR);
  if (p == NULL)
    {
      goto return_error;
    }

  parse_int (&as_shm_key, p, 10);
  SHARD_ERR ("<CAS> APPL_SERVER_SHM_KEY_STR:[%d:%x]\n", as_shm_key, as_shm_key);
  shm_appl = (T_SHM_APPL_SERVER *) uw_shm_open (as_shm_key, SHM_APPL_SERVER, SHM_MODE_ADMIN);

  if (shm_appl == NULL)
    {
      goto return_error;
    }

  p = getenv (AS_ID_ENV_STR);
  if (p == NULL)
    {
      goto return_error;
    }

  parse_int (&as_id, p, 10);
  SHARD_ERR ("<CAS> AS_ID_ENV_STR:[%d]\n", as_id);
  as_info = &shm_appl->as_info[as_id];

  shm_as_index = as_id;

  cas_shard_flag = shm_appl->shard_flag;

  if (cas_shard_flag == OFF)
    {
      return 0;
    }

  pxy_id = as_info->proxy_id;
  SHARD_ERR ("<CAS> PROXY_ID:[%d]\n", pxy_id);
  shm_proxy_id = pxy_id;

  shd_id = as_info->shard_id;
  SHARD_ERR ("<CAS> SHARD_ID:[%d]\n", shd_id);
  shm_shard_id = shd_id;

  shard_cas_id = as_info->shard_cas_id;
  SHARD_ERR ("<CAS> SHARD_CAS_ID:[%d]\n", shard_cas_id);
  shm_shard_cas_id = shard_cas_id;

  return 0;

#if 1
  /* SHARD TODO : tuning cur_keep_con parameter */
  as_info->cur_keep_con = 1;
#endif

  return 0;
return_error:

  if (shm_appl)
    {
      uw_shm_detach (shm_appl);
      shm_appl = NULL;
    }

  return -1;
}

static FN_RETURN
process_request (SOCKET sock_fd, T_NET_BUF * net_buf, T_REQ_INFO * req_info, SOCKET srv_sock_fd)
{
  MSG_HEADER client_msg_header;
  MSG_HEADER cas_msg_header;
  char *read_msg;
  char func_code;
  int argc;
  void **argv = NULL;
  int err_code;

  int con_status_to_restore, old_con_status;
  T_SERVER_FUNC server_fn;
  FN_RETURN fn_ret = FN_KEEP_CONN;
  bool func_code_unknown;
  ER_STMT_FAIL_MARK stmt_fail_saved;

  error_info_clear ();
  init_msg_header (&client_msg_header);
  init_msg_header (&cas_msg_header);

  old_con_status = as_info->con_status;

  if (cas_shard_flag == ON)
    {
      /* set req_info->client_version in net_read_process */
      err_code = net_read_process (sock_fd, &client_msg_header, req_info);
      if (err_code < 0)
	{
	  const char *cas_log_msg = NULL;
	  net_write_error (sock_fd, req_info->client_version, req_info->driver_info, cas_msg_header.info_ptr,
			   cas_info_size, CAS_ERROR_INDICATOR, CAS_ER_COMMUNICATION, NULL);
	  fn_ret = FN_CLOSE_CONN;

	  if (is_net_timed_out ())
	    {
	      if (as_info->reset_flag == TRUE)
		{
		  cas_log_msg = "CONNECTION RESET";
		}
	      else if (cas_get_graceful_down_timeout () > 0)
		{
		  cas_log_msg = "SESSION TIMEOUT AND EXPIRE IDLE TIMEOUT";
		  fn_ret = FN_GRACEFUL_DOWN;
		}
	      else
		{
		  if (as_info->con_status == CON_STATUS_IN_TRAN)
		    {
		      cas_log_msg = "SESSION TIMEOUT";
		    }
		  else
		    {
		      cas_log_msg = "CONNECTION WAIT TIMEOUT";
		    }
		}
	    }
	  else
	    {
	      cas_log_msg = "COMMUNICATION ERROR net_read_header()";
	    }
	  cas_log_write_and_end (0, true, cas_log_msg);
	  return fn_ret;
	}
      else
	{
	  as_info->uts_status = UTS_STATUS_BUSY;

	  if (need_database_reconnect ())
	    {
	      assert (as_info->fixed_shard_user == false);

	      set_db_connection_info ();

	      err_code = ux_database_connect (cas_db_name, cas_db_user, cas_db_passwd, NULL);
	      if (err_code < 0)
		{
		  clear_db_connection_info ();
		  net_write_error (sock_fd, req_info->client_version, req_info->driver_info, cas_msg_header.info_ptr,
				   cas_info_size, err_info.err_indicator, err_info.err_number, err_info.err_string);
		  return FN_CLOSE_CONN;
		}

	      ux_set_default_setting ();

	      /* the db/user this CAS serves changed without going through
	       * cas_db_connect(); refresh the query replace (db,user) rule cache
	       * so lookups match the new connection instead of the previous one. */
	      qr_load_dbuser_has_rules (as_info->database_name, cas_db_user);

	      cas_log_write_and_end (0, false, "connect db %s user %s", cas_db_name, cas_db_user);
	    }
	}
    }
  else
    {
      unset_hang_check_time ();
      if (as_info->cur_keep_con == KEEP_CON_AUTO)
	{
	  err_code = net_read_int_keep_con_auto (sock_fd, &client_msg_header, req_info, srv_sock_fd);
	}
      else
	{
	  err_code = net_read_header_keep_con_on (sock_fd, &client_msg_header);

	  if (as_info->cur_keep_con == KEEP_CON_ON && as_info->con_status == CON_STATUS_OUT_TRAN)
	    {
	      as_info->con_status = CON_STATUS_IN_TRAN;
	      as_info->transaction_start_time = time (0);
	      errors_in_transaction = 0;
	    }
	}
      if (err_code < 0)
	{
	  const char *cas_log_msg = NULL;

	  fn_ret = FN_CLOSE_CONN;

	  if (as_info->reset_flag)
	    {
	      cas_log_msg = "RESET";
	      cas_log_write_and_end (0, true, cas_log_msg);
	      fn_ret = FN_KEEP_SESS;
	      db_set_keep_session (true);
	    }
	  if (as_info->con_status == CON_STATUS_CLOSE_AND_CONNECT)
	    {
	      cas_log_msg = "CHANGE CLIENT";
	      fn_ret = FN_KEEP_SESS;
	      db_set_keep_session (true);
	    }

	  if (cas_log_msg == NULL)
	    {
	      if (cas_shutdown_signo)
		{
		  cas_log_msg = "SHUTDOWN REQUESTED";
		}
	      else if (is_net_timed_out ())
		{
		  if (as_info->reset_flag == TRUE)
		    {
		      cas_log_msg = "CONNECTION RESET";
		    }
		  else
		    {
		      cas_log_msg = "SESSION TIMEOUT";
		    }
		}
	      else
		{
		  cas_log_msg = "COMMUNICATION ERROR net_read_header()";
		}
	    }
	  cas_log_write_and_end (0, true, cas_log_msg);
	  return fn_ret;
	}
    }

#if !defined(WINDOWS)
  /* Before start to execute a new request, try to reset a previous interrupt request we might have. The interrupt
   * request arrived too late to interrupt the previous request and still remains. Not while an upload is open: the
   * statement is still running, and the stream's next request carries the interrupt to the server, which ends it. */
  if (!ux_stream_is_open ())
    {
      db_set_interrupt (0);
    }
#endif /* !WINDOWS */

  if (cas_shard_flag == ON)
    {
      set_db_parameter ();
    }

  if (shm_appl->session_timeout < 0)
    net_timeout_set (NET_DEFAULT_TIMEOUT);
  else
    net_timeout_set (MIN (shm_appl->session_timeout, NET_DEFAULT_TIMEOUT));

  if (cas_shard_flag == ON && req_info->client_version == 0)
    {
      assert (0);
      req_info->client_version = CAS_PROTO_CURRENT_VER;
    }

  read_msg = (char *) MALLOC (*(client_msg_header.msg_body_size_ptr));
  if (read_msg == NULL)
    {
      net_write_error (sock_fd, req_info->client_version, req_info->driver_info, cas_msg_header.info_ptr, cas_info_size,
		       CAS_ERROR_INDICATOR, CAS_ER_NO_MORE_MEMORY, NULL);
      return FN_CLOSE_CONN;
    }
  if (net_read_stream (sock_fd, read_msg, *(client_msg_header.msg_body_size_ptr)) < 0)
    {
      FREE_MEM (read_msg);
      net_write_error (sock_fd, req_info->client_version, req_info->driver_info, cas_msg_header.info_ptr, cas_info_size,
		       CAS_ERROR_INDICATOR, CAS_ER_COMMUNICATION, NULL);
      cas_log_write_and_end (0, true, "COMMUNICATION ERROR net_read_stream()");
      return FN_CLOSE_CONN;
    }

  argc = net_decode_str (read_msg, *(client_msg_header.msg_body_size_ptr), &func_code, &argv);
  if (argc < 0)
    {
      FREE_MEM (read_msg);
      net_write_error (sock_fd, req_info->client_version, req_info->driver_info, cas_msg_header.info_ptr, cas_info_size,
		       CAS_ERROR_INDICATOR, CAS_ER_COMMUNICATION, NULL);
      return FN_CLOSE_CONN;
    }

  if (func_code <= 0 || func_code >= CAS_FC_PROBE_MAX)
    {
      FREE_MEM (argv);
      FREE_MEM (read_msg);
      net_write_error (sock_fd, req_info->client_version, req_info->driver_info, cas_msg_header.info_ptr, cas_info_size,
		       CAS_ERROR_INDICATOR, CAS_ER_COMMUNICATION, NULL);
      return FN_CLOSE_CONN;
    }
  /* a code a later release adds: answered as not implemented, and it does no work in the transaction */
  func_code_unknown = (func_code >= CAS_FC_MAX);

  /* PROTOCOL_V2 is used only 9.0.0 */
  if (DOES_CLIENT_MATCH_THE_PROTOCOL (req_info->client_version, PROTOCOL_V2))
    {
      switch (func_code)
	{
	case CAS_FC_PREPARE_AND_EXECUTE:
	  func_code = CAS_FC_PREPARE_AND_EXECUTE_FOR_PROTO_V2;
	  break;
	case CAS_FC_CURSOR_CLOSE:
	  func_code = CAS_FC_CURSOR_CLOSE_FOR_PROTO_V2;
	  break;
	default:
	  break;
	}
    }

  ux_stream_note_status_before (is_first_request ? CON_STATUS_OUT_TRAN
				: (con_status_before_check_cas != -1 ? con_status_before_check_cas : old_con_status));

  con_status_to_restore = -1;

  if (FUNC_NEEDS_RESTORING_CON_STATUS (func_code) || ux_stream_finds_no_upload (func_code) || func_code_unknown)
    {
      if (is_first_request == true)
	{
	  /* If this request is the first request after connection established, con_status should be
	   * CON_STATUS_OUT_TRAN. */
	  con_status_to_restore = CON_STATUS_OUT_TRAN;
	}
      else if (con_status_before_check_cas != -1)
	{
	  con_status_to_restore = con_status_before_check_cas;
	}
      else
	{
	  con_status_to_restore = old_con_status;
	}

      con_status_before_check_cas = -1;
    }
  else if (func_code == CAS_FC_CHECK_CAS)
    {
      con_status_before_check_cas = old_con_status;
    }
  else
    {
      con_status_before_check_cas = -1;
    }

  if (func_code_unknown)
    {
      strcpy (as_info->log_msg, "fn_not_supported");
      server_fn = fn_not_supported;
    }
  else
    {
      strcpy (as_info->log_msg, server_func_name[func_code - 1]);
      server_fn = server_fn_table[func_code - 1];
    }
  if (!func_code_unknown && !ux_stream_admits_request (func_code))
    {
      server_fn = fn_stream_refused;
    }

  req_info->need_auto_commit = TRAN_NOT_AUTOCOMMIT;

  cas_send_result_flag = TRUE;

  /* for 9.0 driver */
  if (DOES_CLIENT_MATCH_THE_PROTOCOL (req_info->client_version, PROTOCOL_V2))
    {
      ux_set_utype_for_enum (CCI_U_TYPE_STRING);
    }

  /* for driver less than 10.0 */
  if (!DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (req_info->client_version, PROTOCOL_V7))
    {
      ux_set_utype_for_datetimetz (CCI_U_TYPE_DATETIME);
      ux_set_utype_for_timestamptz (CCI_U_TYPE_TIMESTAMP);
      ux_set_utype_for_datetimeltz (CCI_U_TYPE_DATETIME);
      ux_set_utype_for_timestampltz (CCI_U_TYPE_TIMESTAMP);
    }

  /* driver version < 10.2 */
  if (!DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (req_info->client_version, PROTOCOL_V8))
    {
      ux_set_utype_for_json (CCI_U_TYPE_STRING);
    }

  as_info->fn_status = FN_STATUS_BUSY;

  if (cas_shard_flag == OFF && func_code != CAS_FC_SET_DB_PARAMETER)
    {
      ux_end_resend_window ();
    }

  net_buf->client_version = req_info->client_version;
  set_hang_check_time ();
  er_stmt_fail_begin (&stmt_fail_saved);
  ux_reset_executed ();
  fn_ret = (*server_fn) (sock_fd, argc, argv, net_buf, req_info);
  cas_helper_release ();
  if (fn_ret == FN_KEEP_CONN)
    {
      cas_apply_stmt_fail (func_code, net_buf, req_info);
    }
  er_stmt_fail_end (&stmt_fail_saved);
  set_hang_check_time ();
  if (err_info.err_number == CAS_ER_STMT_POOLING)
    {
      /* a compilation went stale: the ones the statement cache keeps may have too */
      hm_stmt_cache_clear ();
    }

  if (cas_shard_flag == OFF && ux_is_database_connected ())
    {
      ux_record_session_restore ();
    }

  /* set back original utype for enum, date-time, JSON */
  if (DOES_CLIENT_MATCH_THE_PROTOCOL (req_info->client_version, PROTOCOL_V2))
    {
      ux_set_utype_for_enum (CCI_U_TYPE_ENUM);
    }

  /* for driver less than 10.0 */
  if (!DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (req_info->client_version, PROTOCOL_V7))
    {
      ux_set_utype_for_datetimetz (CCI_U_TYPE_DATETIMETZ);
      ux_set_utype_for_timestamptz (CCI_U_TYPE_TIMESTAMPTZ);
      ux_set_utype_for_datetimeltz (CCI_U_TYPE_DATETIMETZ);
      ux_set_utype_for_timestampltz (CCI_U_TYPE_TIMESTAMPTZ);
    }

  /* driver version < 10.2 */
  if (!DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (req_info->client_version, PROTOCOL_V8))
    {
      ux_set_utype_for_json (CCI_U_TYPE_JSON);
    }

  if (con_status_to_restore != -1)
    {
      CON_STATUS_LOCK (as_info, CON_STATUS_LOCK_CAS);
      as_info->con_status = con_status_to_restore;
      CON_STATUS_UNLOCK (as_info, CON_STATUS_LOCK_CAS);
    }

  /* an upload given up leaves nothing in the transaction */
  con_status_to_restore = ux_stream_status_to_restore ();
  if (con_status_to_restore != -1)
    {
      CON_STATUS_LOCK (as_info, CON_STATUS_LOCK_CAS);
      as_info->con_status = con_status_to_restore;
      CON_STATUS_UNLOCK (as_info, CON_STATUS_LOCK_CAS);
    }


  if (cas_shard_flag == ON && (func_code == CAS_FC_PREPARE || func_code == CAS_FC_CHECK_CAS)
      && (client_msg_header.info_ptr[CAS_INFO_ADDITIONAL_FLAG] & CAS_INFO_FLAG_MASK_FORCE_OUT_TRAN))
    {
      /* for shard dummy prepare */
      /* for connection check */
      req_info->need_auto_commit = TRAN_AUTOROLLBACK;
    }


  if (fn_ret == FN_KEEP_CONN && net_buf->err_code == 0 && as_info->con_status == CON_STATUS_IN_TRAN
      && req_info->need_auto_commit != TRAN_NOT_AUTOCOMMIT && err_info.err_number != CAS_ER_STMT_POOLING)
    {
      /* no communication error and auto commit is needed */
      err_code = ux_auto_commit (net_buf, req_info);
      if (err_code < 0)
	{
	  fn_ret = FN_CLOSE_CONN;
	}
      else
	{
	  if (as_info->cas_log_reset)
	    {
	      cas_log_reset (broker_name);
	    }
	  if (as_info->cas_slow_log_reset)
	    {
	      cas_slow_log_reset (broker_name);
	    }
	  if (!ux_is_database_connected ())
	    {
	      fn_ret = FN_CLOSE_CONN;
	    }
	  else if (restart_is_needed ())
	    {
	      fn_ret = FN_KEEP_SESS;
	      db_set_keep_session (true);
	    }
	  if (shm_appl->sql_log2 != as_info->cur_sql_log2)
	    {
	      sql_log2_end (false);
	      as_info->cur_sql_log2 = shm_appl->sql_log2;
	      sql_log2_init (broker_name, shm_as_index, as_info->cur_sql_log2, true);
	    }
	}
      as_info->num_transactions_processed %= MAX_DIAG_DATA_VALUE;
      as_info->num_transactions_processed++;

      /* should be OUT_TRAN in auto commit */
      CON_STATUS_LOCK (as_info, CON_STATUS_LOCK_CAS);
      if (as_info->con_status == CON_STATUS_IN_TRAN)
	{
	  as_info->con_status = CON_STATUS_OUT_TRAN;
	}
      CON_STATUS_UNLOCK (as_info, CON_STATUS_LOCK_CAS);
    }

  if ((func_code == CAS_FC_EXECUTE) || (func_code == CAS_FC_SCHEMA_INFO))
    {
      as_info->num_requests_received %= MAX_DIAG_DATA_VALUE;
      as_info->num_requests_received++;
    }
  else if (func_code == CAS_FC_END_TRAN)
    {
      as_info->num_transactions_processed %= MAX_DIAG_DATA_VALUE;
      as_info->num_transactions_processed++;
    }

  as_info->log_msg[0] = '\0';
  if (as_info->con_status == CON_STATUS_IN_TRAN)
    {
      cas_msg_header.info_ptr[CAS_INFO_STATUS] = CAS_INFO_STATUS_ACTIVE;
    }
  else
    {
      cas_msg_header.info_ptr[CAS_INFO_STATUS] = CAS_INFO_STATUS_INACTIVE;
    }

  if (func_code == CAS_FC_EXECUTE || func_code == CAS_FC_EXECUTE_ARRAY || func_code == CAS_FC_EXECUTE_BATCH
      || err_info.err_number < 0)
    {
      logddl_write_end ();
    }

  if (net_buf->err_code)
    {
      net_write_error (sock_fd, req_info->client_version, req_info->driver_info, cas_msg_header.info_ptr, cas_info_size,
		       CAS_ERROR_INDICATOR, net_buf->err_code, NULL);
      fn_ret = FN_CLOSE_CONN;
      goto exit_on_end;
    }

  if (cas_send_result_flag && net_buf->data != NULL)
    {

      cas_msg_header.info_ptr[CAS_INFO_ADDITIONAL_FLAG] &= ~CAS_INFO_FLAG_MASK_AUTOCOMMIT;
      cas_msg_header.info_ptr[CAS_INFO_ADDITIONAL_FLAG] |=
	(as_info->cci_default_autocommit & CAS_INFO_FLAG_MASK_AUTOCOMMIT);

      /* init_msg_header () leaves it at 0 */
      if (ux_stream_is_open ())
	{
	  cas_msg_header.info_ptr[CAS_INFO_ADDITIONAL_FLAG] |= CAS_INFO_FLAG_MASK_STREAM_OPEN;
	}

      if (cas_shard_flag == ON)
	{
	  cas_msg_header.info_ptr[CAS_INFO_ADDITIONAL_FLAG] &= ~CAS_INFO_FLAG_MASK_FORCE_OUT_TRAN;
	}

      *(cas_msg_header.msg_body_size_ptr) = htonl (net_buf->data_size);
      memcpy (net_buf->data, cas_msg_header.msg_body_size_ptr, NET_BUF_HEADER_MSG_SIZE);

      if (cas_info_size > 0)
	{
	  memcpy (net_buf->data + NET_BUF_HEADER_MSG_SIZE, cas_msg_header.info_ptr, cas_info_size);
	}

      assert (NET_BUF_CURR_SIZE (net_buf) <= net_buf->alloc_size);
      if (net_write_stream (sock_fd, net_buf->data, NET_BUF_CURR_SIZE (net_buf)) < 0)
	{
	  cas_log_write_and_end (0, true, "COMMUNICATION ERROR net_write_stream()");
	}
    }

  if (cas_shard_flag == OFF && cas_send_result_flag && net_buf->post_send_file != NULL)
    {
      err_code = net_write_from_file (sock_fd, net_buf->post_file_size, net_buf->post_send_file);
      unlink (net_buf->post_send_file);
      if (err_code < 0)
	{
	  fn_ret = FN_CLOSE_CONN;
	  goto exit_on_end;
	}
    }


  if (as_info->reset_flag
      &&
      ((as_info->con_status != CON_STATUS_IN_TRAN && as_info->num_holdable_results < 1
	&& as_info->cas_change_mode == CAS_CHANGE_MODE_AUTO) || (cas_get_db_connect_status () == -1)))
    {
      fn_ret = FN_KEEP_SESS;
      db_set_keep_session (true);
      goto exit_on_end;
    }


exit_on_end:

  if (cas_shard_flag == ON && as_info->con_status != CON_STATUS_IN_TRAN && as_info->uts_status == UTS_STATUS_BUSY)
    {
      as_info->uts_status = UTS_STATUS_IDLE;
    }


  net_buf_clear (net_buf);

  FREE_MEM (read_msg);
  FREE_MEM (argv);

  return fn_ret;
}

static int
net_read_process (SOCKET proxy_sock_fd, MSG_HEADER * client_msg_header, T_REQ_INFO * req_info)
{
  int ret_value = 0;
  int timeout = 0, remained_timeout = 0;
  bool is_proxy_conn_wait_timeout = false;

  if (as_info->con_status == CON_STATUS_IN_TRAN)
    {
      net_timeout_set (shm_appl->session_timeout);
    }
  else
    {
      net_timeout_set (DEFAULT_CHECK_INTERVAL);

      timeout = cas_get_graceful_down_timeout ();
      if (timeout < 0 && as_info->database_user[0] != '\0')
	{
	  timeout = as_info->proxy_conn_wait_timeout;
	  is_proxy_conn_wait_timeout = true;
	}

      remained_timeout = timeout;
    }

  do
    {
      if (as_info->cas_log_reset)
	{
	  cas_log_reset (broker_name);
	}

      if (as_info->con_status == CON_STATUS_CLOSE)
	{
	  break;
	}
      else if (as_info->con_status == CON_STATUS_OUT_TRAN)
	{
	  remained_timeout -= DEFAULT_CHECK_INTERVAL;
	}

      /*
       * net_read_header error case. case 1 : disconnect with proxy_sock_fd case 2 : CON_STATUS_IN_TRAN &&
       * session_timeout case 3 : reset_flag is TRUE */
      if (net_read_header (proxy_sock_fd, client_msg_header) < 0)
	{
	  /* if in-transaction state, return network error */
	  if (as_info->con_status == CON_STATUS_IN_TRAN || !is_net_timed_out ())
	    {
	      ret_value = -1;
	      break;
	    }
	  /* if out-of-transaction state, check whether restart is needed */
	  if (as_info->con_status == CON_STATUS_OUT_TRAN && is_net_timed_out ())
	    {
	      if (as_info->reset_flag == TRUE)
		{
		  ret_value = -1;
		  break;
		}

	      if (restart_is_needed ())
		{
		  ret_value = -1;
		  break;
		}

	      /* this is not real timeout. try again. */
	      if (timeout < 0 || remained_timeout > 0)
		{
		  continue;
		}

	      if (is_proxy_conn_wait_timeout)
		{
		  as_info->database_user[0] = '\0';
		  as_info->database_passwd[0] = '\0';
		}

	      /* MYSQL_CONNECT_TIMEOUT case */
	      /* SHARD_CAS expire idle time and restart case */
	      ret_value = -1;
	      break;
	    }
	}
      else
	{
	  break;
	}
    }
  while (1);

  CON_STATUS_LOCK (as_info, CON_STATUS_LOCK_CAS);

  if (as_info->con_status == CON_STATUS_OUT_TRAN)
    {
      as_info->num_request++;
      gettimeofday (&tran_start_time, NULL);
      logddl_set_start_time (&tran_start_time);
    }

  if (as_info->con_status == CON_STATUS_CLOSE)
    {
      ret_value = -1;
    }
  else
    {
      if (as_info->con_status != CON_STATUS_IN_TRAN)
	{
	  if (ret_value >= 0)
	    {
	      as_info->con_status = CON_STATUS_IN_TRAN;
	      errors_in_transaction = 0;
	    }

	  cas_log_write_client_ip (as_info->cas_clt_ip);

	  /* This is a real client protocol version */
	  req_info->client_version = as_info->clt_version;
	  memcpy (req_info->driver_info, as_info->driver_info, SRV_CON_CLIENT_INFO_SIZE);
	  cas_log_write_and_end (0, false, "CLIENT VERSION %s", as_info->driver_version);
	}
    }

  CON_STATUS_UNLOCK (as_info, CON_STATUS_LOCK_CAS);

  return ret_value;
}

static int
cas_register_to_proxy (SOCKET proxy_sock_fd)
{
  MSG_HEADER proxy_msg_header;
  char func_code = 0x01;

  /* proxy/cas connection handshake */
  init_msg_header (&proxy_msg_header);

  *(proxy_msg_header.msg_body_size_ptr) = sizeof (char) /* func_code */  +
    sizeof (int) /* shard_id */  +
    sizeof (int) /* cas_id */ ;

  if (net_write_header (proxy_sock_fd, &proxy_msg_header))
    {
      cas_log_write_and_end (0, false, "HANDSHAKE ERROR send msg_header");
      return -1;
    }

  if (net_write_stream (proxy_sock_fd, &func_code, 1) < 0)
    {
      cas_log_write_and_end (0, false, "HANDSHAKE ERROR send func_code");
      return -1;
    }

  if (net_write_int (proxy_sock_fd, shm_shard_id) < 0)
    {
      cas_log_write_and_end (0, false, "HANDSHAKE ERROR send shard_id");
      return -1;
    }

  if (net_write_int (proxy_sock_fd, shm_shard_cas_id) < 0)
    {
      cas_log_write_and_end (0, false, "HANDSHAKE ERROR send cas_id");
      return -1;
    }

  return 0;
}

static void
set_db_parameter (void)
{
  int cur_isolation_level;
  int cur_lock_timeout;
  int isolation_level = as_info->isolation_level;
  int lock_timeout = as_info->lock_timeout;

  if (isolation_level == CAS_USE_DEFAULT_DB_PARAM)
    {
      isolation_level = cas_default_isolation_level;
    }

  if (lock_timeout == CAS_USE_DEFAULT_DB_PARAM)
    {
      lock_timeout = cas_default_lock_timeout;
    }

  ux_get_tran_setting (&cur_lock_timeout, &cur_isolation_level);
  if (cur_lock_timeout != lock_timeout)
    {
      ux_set_lock_timeout (lock_timeout);

      cas_log_write_and_end (0, false, "set_db_parameter lock_timeout %d", lock_timeout);
    }

  if (cur_isolation_level != isolation_level)
    {
      ux_set_isolation_level (isolation_level, NULL);

      cas_log_write_and_end (0, false, "set_db_parameter isolation_level %d", isolation_level);
    }
}

static void
set_db_connection_info (void)
{
  if (as_info->fixed_shard_user)
    {
      strncpy (as_info->database_user, shm_appl->shard_conn_info[shm_shard_id].db_user, SRV_CON_DBUSER_SIZE - 1);
      as_info->database_user[SRV_CON_DBUSER_SIZE - 1] = '\0';

      strncpy (as_info->database_passwd, shm_appl->shard_conn_info[shm_shard_id].db_password,
	       SRV_CON_DBPASSWD_SIZE - 1);
      as_info->database_passwd[SRV_CON_DBUSER_SIZE - 1] = '\0';
    }

  strncpy (cas_db_user, as_info->database_user, SRV_CON_DBUSER_SIZE - 1);
  cas_db_user[SRV_CON_DBUSER_SIZE - 1] = '\0';

  strncpy (cas_db_passwd, as_info->database_passwd, SRV_CON_DBPASSWD_SIZE - 1);
  cas_db_passwd[SRV_CON_DBPASSWD_SIZE - 1] = '\0';
}

static void
clear_db_connection_info (void)
{
  if (as_info->fixed_shard_user)
    {
      return;
    }

  cas_db_user[0] = '\0';
  cas_db_passwd[0] = '\0';
  as_info->database_user[0] = '\0';
  as_info->database_passwd[0] = '\0';
}

static bool
need_database_reconnect (void)
{
  if (as_info->force_reconnect)
    {
      return true;
    }
  if (strcasecmp (cas_db_user, as_info->database_user))
    {
      return true;
    }

  if (strcmp (cas_db_passwd, as_info->database_passwd))
    {
      return true;
    }

  return false;
}
