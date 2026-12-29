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
 * driver_session.cpp - adopted driver connection session thread
 *
 * The CAS per-connection sequence (cas_common_main.c main loop body and the
 * cas.c connect reply) on a server thread: the thread registers with the
 * thread manager, takes a client session context and a socketless conn
 * entry, boots the in-process client half, serves the driver's requests and
 * tears the session down.
 */

#if defined (SERVER_MODE)

#include "driver_session.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#if !defined (NDEBUG)
#include <cxxabi.h>
#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <algorithm>
#include <mutex>
#include <vector>
#endif
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "client_session_context.hpp"
#include "connection_defs.h"
#include "connection_sr.h"
#include "db.h"
#include "db_client_type.hpp"
#include "error_manager.h"
#include "lock_manager.h"	// lock_has_lock_transaction
#include "log_impl.h"		// logtb_find_state, TRAN_UNACTIVE_2PC_PREPARE
#include "network_interface_cl.h"	// boot_unregister_client
#include "server_support.h"	// css_ha_server_state
#include "session.h"		// session_adopt_client_context
#include "storage_common.h"	// NULL_TRAN_INDEX
#include "system_parameter.h"	// PRM_ID_ORACLE_COMPAT_NUMBER_BEHAVIOR
#include "thread_entry.hpp"
#include "thread_entry_task.hpp"	// entry_manager: the steps of a session thread's entry
#include "thread_manager.hpp"
#include "transaction_cl.h"	// tm_Tran_index

/* page_buffer.h (via the engine headers above) and cas_common.h both define
 * FREE; neither macro is used in this TU */
#undef FREE

#include "cas_common_execute.h"	// cas_log_error_handler_begin/end
#include "cas_common_vars.h"	// req_info (thread_local CAS globals)
#include "cas_dispatch.h"	// cas_process_request + server-support API
#include "boot.h"			// client type classes
#include "authenticate.h"	// AU_DISABLE_PASSWORDS
#include "boot_cl.h"		// boot_resume_client
#include "broker_config.h"	// KEEP_CON_AUTO
#include "broker_filename.h"	// APPL_SERVER_CAS_NAME
#include "cas.h"		// is_xa_prepared, unset_xa_prepare_flag
#include "cas_error.h"
#include "cas_execute.h"	// ux_get_default_setting, ux_adopted_password_forget
#include "cas_handle.h"		// hm_srv_handle_free_all
#include "cas_log.h"		// the session's SQL, slow and access logs
#include "cas_net_buf.h"
#include "cas_network.h"		// net_session_reset
#include "cas_protocol.h"
#include "cas_sql_log2.h"	// the session's SQL_LOG2 file
#include "cas_ssl.h"
#include "broker_util.h"	// ut_get_ipv4_string
#include "ddl_log.h"
#include "query_replace.h"
#include "trigger_manager.h"	// tr_set_execution_state
#include "utility.h"		// util_server_session_end, util_server_set_tool
#include "csql.h"			// csql_body_reset_thread
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

extern thread_local unsigned int db_on_server;	/* network_interface_sr.cpp */

namespace cubconn
{
  namespace adoption
  {
    /* the adoption protocol mirrors these cas_protocol.h facts; a driver
     * dialect change must be a deliberate protocol bump, not a drift */
    static_assert (DRIVER_HEADER_SIZE == SRV_CON_CLIENT_INFO_SIZE, "driver header size drift");
    static_assert (DRIVER_DB_INFO_SIZE == SRV_CON_DB_INFO_SIZE, "db_info size drift");
    static_assert (DRIVER_BROKER_INFO_SIZE == BROKER_INFO_SIZE, "broker_info size drift");

    static const std::size_t CONNECT_REPLY_BUF_SIZE =
	    sizeof (int) + CAS_INFO_SIZE + CAS_CONNECTION_REPLY_SIZE;
    static_assert (CAS_CONNECTION_REPLY_SIZE == 36, "V4 connect reply layout drift");

    /* request bodies larger than this are a protocol violation, not a query */
    static const std::uint32_t REQUEST_BODY_MAX = 16 * 1024 * 1024;

    /* ------------------------------------------------------------------ */
    /* blocking wire helpers (the session thread owns the fd)             */
    /* ------------------------------------------------------------------ */

    static int
    write_full (int fd, const void *buf, std::size_t len)
    {
      const char *p = static_cast<const char *> (buf);
      while (len > 0)
	{
	  /* after cas_init_ssl the connection's bytes go through its TLS channel, as in cas_network.c */
	  ssize_t n = ssl_client ? cas_ssl_write (fd, p, (int) len) : send (fd, p, len, MSG_NOSIGNAL);
	  if (n < 0)
	    {
	      if (errno == EINTR && !ssl_client)
		{
		  continue;
		}
	      return ER_FAILED;
	    }
	  if (n == 0 && ssl_client)
	    {
	      return ER_FAILED;
	    }
	  p += n;
	  len -= (std::size_t) n;
	}
      return NO_ERROR;
    }

    static int
    read_full (int fd, void *buf, std::size_t len)
    {
      char *p = static_cast<char *> (buf);
      while (len > 0)
	{
	  ssize_t n = ssl_client ? cas_ssl_read (fd, p, (int) len) : recv (fd, p, len, 0);
	  if (n == 0)
	    {
	      return ER_FAILED;	/* peer closed */
	    }
	  if (n < 0 && ssl_client)
	    {
	      return ER_FAILED;
	    }
	  if (n < 0)
	    {
	      if (errno == EINTR)
		{
		  continue;
		}
	      return ER_FAILED;
	    }
	  p += n;
	  len -= (std::size_t) n;
	}
      return NO_ERROR;
    }

    /* ------------------------------------------------------------------ */
    /* pure helpers (unit-tested)                                         */
    /* ------------------------------------------------------------------ */

    static void
    copy_field (char *dst, std::size_t dst_size, const char *src, std::size_t src_size)
    {
      /* the last byte of a field is its NUL, whatever the driver put there: a password that is longer than a
       * password can be goes on as its first 31 bytes */
      std::size_t n = strnlen (src, src_size - 1);
      assert (dst_size >= src_size);
      std::memcpy (dst, src, n);
      dst[n] = '\0';
    }

    int
    parse_db_info (const char *buf, std::size_t len, driver_conn_info &out)
    {
      if (buf == NULL || len != DRIVER_DB_INFO_SIZE)
	{
	  return ER_FAILED;
	}

      /* layout per cas_parse_db_info (cas_common_main.c): dbname[32],
       * user[32], passwd[32], url[512], session_id[20] */
      const char *p = buf;
      copy_field (out.db_name, sizeof (out.db_name), p, SRV_CON_DBNAME_SIZE);
      p += SRV_CON_DBNAME_SIZE;
      copy_field (out.db_user, sizeof (out.db_user), p, SRV_CON_DBUSER_SIZE);
      p += SRV_CON_DBUSER_SIZE;
      copy_field (out.db_passwd, sizeof (out.db_passwd), p, SRV_CON_DBPASSWD_SIZE);
      p += SRV_CON_DBPASSWD_SIZE;
      copy_field (out.url, sizeof (out.url), p, SRV_CON_URL_SIZE);
      /* a V5+ driver puts its version behind the url's NUL, with its length in front */
      out.driver_version[0] = '\0';
      const std::size_t url_size = std::strlen (out.url);
      if (url_size + 2 <= SRV_CON_URL_SIZE)
	{
	  const std::size_t version_size = (unsigned char) p[url_size + 1];
	  if (version_size > 0 && version_size < sizeof (out.driver_version)
	      && version_size <= SRV_CON_URL_SIZE - url_size - 2)
	    {
	      std::memcpy (out.driver_version, p + url_size + 2, version_size);
	      out.driver_version[version_size] = '\0';
	    }
	}
      /* csql puts the name of its host there, behind an empty version */
      out.client_host[0] = '\0';
      if (std::strcmp (out.url, CSQL_CONNECT_URL) == 0)
	{
	  copy_field (out.client_host, sizeof (out.client_host), p + sizeof (CSQL_CONNECT_URL) + 1,
		      sizeof (out.client_host));
	  for (const char *c = out.client_host; *c != '\0'; c++)
	    {
	      if (*c <= ' ' || *c > '~')
		{
		  out.client_host[0] = '\0';	/* no host name: the server's own is taken */
		  break;
		}
	    }
	}
      p += SRV_CON_URL_SIZE;
      std::memcpy (out.session_id, p, SRV_CON_DBSESS_ID_SIZE);

      if (out.db_user[0] == '\0')
	{
	  std::strcpy (out.db_user, "PUBLIC");
	}
      out.is_health_check = (std::strcmp (out.db_name, HEALTH_CHECK_DUMMY_DB) == 0);
      return NO_ERROR;
    }

    int
    synthesize_client_type (int access_mode, int replica_only)
    {
      if (access_mode == READ_ONLY_ACCESS_MODE)
	{
	  return replica_only ? DB_CLIENT_TYPE_RO_BROKER_REPLICA_ONLY : DB_CLIENT_TYPE_READ_ONLY_BROKER;
	}
      if (access_mode == SLAVE_ONLY_ACCESS_MODE)
	{
	  return replica_only ? DB_CLIENT_TYPE_SO_BROKER_REPLICA_ONLY : DB_CLIENT_TYPE_SLAVE_ONLY_BROKER;
	}
      return replica_only ? DB_CLIENT_TYPE_RW_BROKER_REPLICA_ONLY : DB_CLIENT_TYPE_BROKER;
    }

    const char *
    admission_check (int client_type, int ha_state, bool is_replica_server, bool repl_delayed)
    {
      /* A CAS ran its host list again after every reset and its first pass refused these, so it ended on a host
       * of the right state; the driver's altHosts do that now.  A server without HA is active: it refuses a
       * slave-only broker, as that broker's CAS failed to connect to it.  The brokers get the same verdicts for
       * every broker type (ADMISSION) and turn a driver away before the ack of its header. */
      if (BOOT_THIN_UTILITY_CLIENT_TYPE (client_type) && !BOOT_NORMAL_CLIENT_TYPE (client_type))
	{
	  /* an admin utility runs in every HA state; the registration refuses it while the server goes to standby */
	  return NULL;
	}
      if (client_type == DB_CLIENT_TYPE_LOG_COPIER)
	{
	  /* a peer's log receiver copies the log of a server in any HA state, a server in maintenance too */
	  return NULL;
	}
      if (BOOT_REPLICA_ONLY_BROKER_CLIENT_TYPE (client_type) && !is_replica_server)
	{
	  return "a replica-only broker needs a replica server";
	}
      switch (ha_state)
	{
	case HA_SERVER_STATE_MAINTENANCE:
	  if (!BOOT_CSQL_CLIENT_TYPE (client_type))
	    {
	      return "the server is in maintenance mode";
	    }
	  break;
	case HA_SERVER_STATE_TO_BE_STANDBY:
	  if (BOOT_NORMAL_CLIENT_TYPE (client_type))
	    {
	      return "Connection rejected. The server is changing to standby mode.";
	    }
	  break;
	case HA_SERVER_STATE_STANDBY:
	  if (client_type == DB_CLIENT_TYPE_BROKER)
	    {
	      return "a read-write broker on a standby server";
	    }
	  if (repl_delayed && !BOOT_CSQL_CLIENT_TYPE (client_type))
	    {
	      return "replication is delayed on this standby server";
	    }
	  break;
	case HA_SERVER_STATE_ACTIVE:
	  if (client_type == DB_CLIENT_TYPE_SLAVE_ONLY_BROKER)
	    {
	      return "a slave-only broker on an active server";
	    }
	  break;
	default:
	  break;
	}
      return NULL;
    }

    int
    parse_driver_protocol (const char (&driver_header)[DRIVER_HEADER_SIZE])
    {
      unsigned char ver = (unsigned char) driver_header[SRV_CON_MSG_IDX_PROTO_VERSION];
      if ((ver & CAS_PROTO_INDICATOR) == 0)
	{
	  /* pre-9.0 major/minor/patch dialect — not carried over (#116 D3) */
	  return -1;
	}
      return (int) (ver & CAS_PROTO_VER_MASK);
    }

    std::size_t
    build_connect_reply (std::uint32_t token, std::int32_t slot_idx,
			 const char (&broker_info)[DRIVER_BROKER_INFO_SIZE],
			 const char *session_20b, char *out, std::size_t out_size)
    {
      /* cas_send_connect_reply_to_driver, V4+ layout only (V12-single wire):
       * len | cas_info | token (pid slot, #117 D4) | broker_info |
       * slot_idx + 1 (shm_as_index + 1 slot) | 20-byte driver session */
      if (out_size < CONNECT_REPLY_BUF_SIZE)
	{
	  assert (false);
	  return 0;
	}

      char *p = out;
      int v = htonl (CAS_CONNECTION_REPLY_SIZE);
      std::memcpy (p, &v, sizeof (int));
      p += sizeof (int);

      char cas_info[CAS_INFO_SIZE] =
      { CAS_INFO_STATUS_ACTIVE, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT };
      std::memcpy (p, cas_info, CAS_INFO_SIZE);
      p += CAS_INFO_SIZE;

      v = htonl (token);
      std::memcpy (p, &v, CAS_PID_SIZE);
      p += CAS_PID_SIZE;
      std::memcpy (p, broker_info, DRIVER_BROKER_INFO_SIZE);
      p += DRIVER_BROKER_INFO_SIZE;
      v = htonl (slot_idx + 1);
      std::memcpy (p, &v, CAS_PID_SIZE);
      p += CAS_PID_SIZE;
      std::memcpy (p, session_20b, DRIVER_SESSION_SIZE);
      p += DRIVER_SESSION_SIZE;

      return (std::size_t) (p - out);
    }

    /* ------------------------------------------------------------------ */
    /* driver-facing replies                                              */
    /* ------------------------------------------------------------------ */

    /* net_write_error translation, V12-single: length-prefixed
     * cas_info | indicator | code | message.  No pre-V2 code conversion —
     * every V12 driver understands renewed error codes. */
    static void
    send_error_reply (int fd, char status, int indicator, int code, const char *msg, bool prompt_password = false)
    {
      assert (code != NO_ERROR);

      std::size_t msg_len = (msg != NULL && msg[0] != '\0') ? std::strlen (msg) + 1 : 0;
      int len = htonl ((int) (2 * sizeof (int) + msg_len));
      char cas_info[CAS_INFO_SIZE] =
      { status, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT };

      if (prompt_password)
	{
	  cas_info[CAS_INFO_RESERVED_1] = CSQL_CONNECT_PROMPT_PASSWORD;
	}

      if (write_full (fd, &len, sizeof (int)) != NO_ERROR || write_full (fd, cas_info, CAS_INFO_SIZE) != NO_ERROR)
	{
	  return;
	}
      int v = htonl (indicator);
      if (write_full (fd, &v, sizeof (int)) != NO_ERROR)
	{
	  return;
	}
      v = htonl (code);
      if (write_full (fd, &v, sizeof (int)) != NO_ERROR)
	{
	  return;
	}
      if (msg_len > 0)
	{
	  (void) write_full (fd, msg, msg_len);
	}
    }

    /* a connection that claimed no kept session gets a FRESH server session, whatever session key the driver
     * sent: a session is taken up again only by session_claim_kept_context, never by the login's key. */
    static void
    apply_driver_session_id (const char (&session_20b)[20])
    {
      static const char empty_key[SERVER_SESSION_KEY_SIZE] =
      { (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF, (char) 0xFF };

      (void) session_20b;
      db_set_server_session_key (empty_key);
      db_set_session_id (DB_EMPTY_SESSION);
    }

    /* a session kept without its client context: the connection logs in into it with the driver session its
     * client was given, which session_claim_kept_context checked; the login attaches it (session_check_session) */
    static void
    apply_kept_session_id (const char (&session_20b)[20])
    {
      SESSION_ID id;

      std::memcpy (&id, session_20b + SERVER_SESSION_KEY_SIZE, sizeof (id));
      db_set_server_session_key (session_20b);
      db_set_session_id (ntohl (id));
      db_set_session_secret (session_20b + SERVER_SESSION_KEY_SIZE + sizeof (SESSION_ID));
    }

    /* cas.c's cas_check_session_renewed: whether the client got the session it asked for; the SQL log and a
     * notification say why when it did not */
    static bool
    session_was_reused (const char *asked_session)
    {
      SESSION_ID asked;

      std::memcpy (&asked, asked_session + SERVER_SESSION_KEY_SIZE, sizeof (asked));
      asked = ntohl (asked);
      if (asked == DB_EMPTY_SESSION)
	{
	  return false;
	}

      const bool same_key = std::memcmp (asked_session, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE) == 0;
      if (same_key && asked == db_get_session_id ())
	{
	  return true;
	}

      /* the key changes when the server restarts; the driver may also have connected to another server (HA) */
      const char *const reason = same_key ? "expired or rejected" : "server restarted or changed";

      cas_log_write_and_end (0, false, "session renewed: %u -> %u (%s)", asked, db_get_session_id (), reason);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_SES_SESSION_RENEWED, 3, asked, db_get_session_id (), reason);
      er_clear ();
      return false;
    }

    /* cas_make_session_for_driver translation.  A broker's session is given its secret: it is what lets the client
     * take the session up again after a yield; a direct connection is its session. */
    static void
    make_session_for_driver (char *out, bool with_secret)
    {
      std::size_t size = 0;
      SESSION_ID session;

      std::memcpy (out + size, db_get_server_session_key (), SERVER_SESSION_KEY_SIZE);
      size += SERVER_SESSION_KEY_SIZE;
      session = db_get_session_id ();
      session = htonl (session);
      std::memcpy (out + size, &session, sizeof (SESSION_ID));
      size += sizeof (SESSION_ID);
      std::memset (out + size, 0, DRIVER_SESSION_SIZE - size);
      if (with_secret)
	{
	  std::memcpy (out + size, db_get_session_secret (), SESSION_SECRET_SIZE);
	}
    }

    /* ------------------------------------------------------------------ */
    /* request loop: the folded CAS speaker (B1-D9)                       */
    /* ------------------------------------------------------------------ */

    /* cas_common_main.c's inner request loop, translated: the CAS globals
     * (req_info, as_info, srv handles, net_buf scratch) are thread-local in
     * SERVER_MODE, so this thread IS the CAS process for its connection */
    /* the session's row of 'cubrid broker status': its statistics of now, published as one row */
    static void
    publish_stats (session_stat_row &row)
    {
      row.num_requests = as_info->num_requests_received;
      row.num_transactions = as_info->num_transactions_processed;
      row.num_queries = as_info->num_queries_processed;
      row.num_selects = as_info->num_select_queries;
      row.num_inserts = as_info->num_insert_queries;
      row.num_updates = as_info->num_update_queries;
      row.num_deletes = as_info->num_delete_queries;
      row.num_errors = as_info->num_error_queries;
      row.num_long_queries = as_info->num_long_queries;
      row.num_long_transactions = as_info->num_long_transactions;
      row.num_query_replace_prepare = as_info->num_query_replace_prepare;
      row.num_query_replace_execute = as_info->num_query_replace_execute;
      row.num_query_replace_fallback = as_info->num_query_replace_fallback;
      row.psize = (std::int64_t) (csc_memory_bytes (csc_current ()) / ONE_K);
      registry_publish_stats (row, as_info->con_status == CON_STATUS_IN_TRAN);
    }

    /* nothing of the connection outlives a detach here: no transaction, holdable result, KEEP mode, XA/2PC prepare,
     * method callback or stream (the safe point of a CAS process's restart_is_needed) */
    static bool
    is_tran_2pc_prepared (void)
    {
      return is_xa_prepared ()
	     || (tm_Tran_index != NULL_TRAN_INDEX && logtb_find_state (tm_Tran_index) == TRAN_UNACTIVE_2PC_PREPARE);
    }

    static void
    publish_retire_stats (session_stat_row &stats)
    {
      /* publish final counters before SESSION_END carries them to the broker's cumulative totals */
      if (as_info != NULL && stats.token != 0)
	{
	  publish_stats (stats);
	}
    }

    static bool
    retire_should_rollback (bool yielded)
    {
      return !yielded && !is_tran_2pc_prepared ();
    }

    /* The session of a csql has no transaction status of its own: each request leaves it in a transaction. It is out of
     * one while the transaction holds nothing: no log, no lock and no snapshot, as after a commit. */
    static void
    set_direct_tran_status (void)
    {
      THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
      const LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

      if (tdes != NULL && LSA_ISNULL (&tdes->head_lsa) && !tdes->mvccinfo.snapshot.valid
	  && !lock_has_lock_transaction (thread_p->tran_index))
	{
	  as_info->con_status = CON_STATUS_OUT_TRAN;
	}
    }

    static bool
    connection_is_detachable (void)
    {
      return (as_info->con_status == CON_STATUS_OUT_TRAN && as_info->num_holdable_results == 0
	      && as_info->cas_change_mode == CAS_CHANGE_MODE_AUTO && !is_tran_2pc_prepared ()
	      && !csc_has_method_callback_state () && !stream_from_is_open () && !stream_from_holds_download ()
	      && !hm_has_result_tied_to_tran ());
    }

    /* reclaim: set when the loop ended for the session memory where a CAS process restarted itself */
    static void
    request_loop (int fd, int client_version, const char (&driver_header)[DRIVER_HEADER_SIZE], int wake_fd,
		  std::uint32_t token, bool direct, session_stat_row &stats, bool &reclaim)
    {
      T_NET_BUF net_buf;

      std::memset (&net_buf, 0, sizeof (net_buf));
      net_buf_init (&net_buf, client_version);
      net_buf.data = (char *) malloc (NET_BUF_ALLOC_SIZE);
      if (net_buf.data == NULL)
	{
	  send_error_reply (fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_NO_MORE_MEMORY, NULL);
	  return;
	}
      net_buf.alloc_size = NET_BUF_ALLOC_SIZE;

      std::memset (&req_info, 0, sizeof (req_info));
      req_info.client_version = client_version;
      std::memcpy (req_info.driver_info, driver_header, DRIVER_HEADER_SIZE);
      req_info.need_rollback = TRUE;

      cas_log_error_handler_begin ();

      FN_RETURN fn_ret = FN_KEEP_CONN;
      while (fn_ret == FN_KEEP_CONN)
	{
	  /* the SIGUSR1 (re)arming of the CAS loop is retired: cancel arrives
	   * as a tran interrupt via the control channel (#117 D4) */
	  if (wake_fd >= 0 && direct)
	    {
	      set_direct_tran_status ();
	    }
	  if (wake_fd >= 0 && connection_is_detachable ())
	    {
	      /* nothing of this connection outlives a detach here: the session may be yielded while it waits */
	      registry_auto_ready ();
	    }
	  porting_stack_give_back ();
	  fn_ret = cas_process_request (fd, &net_buf, &req_info, wake_fd);
	  registry_set_fn_status (token, FN_STATUS_PROBE_DONE);
	  /* as the CAS main loop: only the connection's first request is answered as out of a transaction
	   * whatever it found; later a request that starts none (a cursor close) leaves the status as it was */
	  is_first_request = false;
	  cas_log_error_handler_clear ();
	  publish_stats (stats);
	  if (fn_ret == FN_KEEP_CONN && connection_is_detachable () && cas_server_memory_reclaim_due ())
	    {
	      /* the connection closes after its reply and the client reconnects; an AUTO session stays kept */
	      reclaim = true;
	      registry_auto_reclaim ();
	      break;
	    }
	}
      if (fn_ret == FN_KEEP_SESS && wake_fd >= 0 && connection_is_detachable () && !registry_auto_is_yielded ())
	{
	  /* cas.c's FN_KEEP_SESS of a reset at a transaction's end (a yield's own is kept already): the connection
	   * closes and the session is kept */
	  registry_auto_reclaim ();
	}

      registry_set_fn_status (token, FN_STATUS_PROBE_IDLE);
      cas_server_memory_loop_end ();
      cas_log_error_handler_end ();
      net_buf_destroy (&net_buf);
      cas_request_body_final ();
    }

    /* ------------------------------------------------------------------ */
    /* the session thread                                                 */
    /* ------------------------------------------------------------------ */

#if !defined (NDEBUG)
    /* The check of a session thread's TLS: at the end of each session, after the reset, every TLS variable of this
     * library holds what it held when the thread was made, but those that are set before they are read at a
     * session's start, or kept with the thread on purpose (tools/fold-v2/harness/r672/reset-list.md in the tooling
     * repository).  A variable a change adds to the session's state and to no reset fails it. */
    struct tls_symbol
    {
      std::string name;
      std::size_t offset;
      std::size_t size;
    };

    struct tls_layout
    {
      std::size_t memsz = 0;
      std::uintptr_t base = 0;	/* the library's load address */
      std::vector<tls_symbol> symbols;
    };

    static const char *const tls_Kept[] =
    {
      "cubconn::adoption::tls_Made",
      /* set at a request's begin before its end reads them */
      "cubconn::adoption::histogram_stub_request", "cubconn::adoption::histogram_stub_generation",
      "cubconn::adoption::histogram_stub_started",
      "is_first_request",
      "cas_Log_own", "stream_Log",
      "(anonymous namespace)::crypt_Md_ctx_pool", "__tls_guard", "_net_buf_size", "base_client_timeb",
      "base_server_epoch", "base_server_timeb", "broker_name", "cas_As_slot", "cas_Log_client_ip", "cas_Log_user",
      "cas_client_type",
      "cas_db_sys_param", "cas_default_isolation_level", "cas_log_buffer", "cas_log_fd_status", "cas_restore",
      "cas_session_cfg", "con_status_before_check_cas", "csql_Jmp_buf", "csql_Server_request_env", "csql_yychar",
      "csql_yyin", "csql_yyleng", "csql_yylineno", "csql_yylloc", "csql_yylval", "csql_yyout", "csql_yytext",
      "cubcompress::lz4_stream()::context", "cubstorage::bestspace_registry::TLS_cache",
      "cubthread::entry::register_id()::tl_crash_stack",
      "cursor_open(cursor_id*, qfile_list_id*, bool, bool)::empty_list_id", "database_name", "database_user",
      "db_Sysprm_generation", "db_compile_statement_local_internal(db_session*)::seed", "db_on_server", "dbcs_Unget_buf",
      "ddl_audit_handle", "er_Stmt_fail_saved", "errors_in_transaction", "g_msg", "g_original_buffer_len", "g_plcsql_text_pos",
      "g_query_string", "g_query_string_len", "g_query_string_pos",
      "guard variable for cubcompress::lz4_stream()::context",
      "guard variable for cubstorage::bestspace_registry::TLS_cache",
      "guard variable for cubthread::entry::register_id()::tl_crash_stack",
      "guard variable for parser_yy_thread_start()::cleanup",
      "guard variable for pt_alloc_packing_buf(int)::cleanup", "heap_Classrepr_pins", "heap_bsmap_unloaded_cache",
      "hint_table_lead_offset", "infos_allocated", "infos_deallocated", "iq_Jmp_buf", "lk_outer_request_states",
      "log_buffers", "log_filepath", "null_int", "null_oid", "packing_heap", "packing_heap_num_slot",
      "parallel_scan::xasl_check_cache", "parallel_scan::xasl_processing_set",
      "parallel_scan::xasl_sibling_check_cache", "parser_attr_def_one_saved", "parser_attr_type",
      "parser_cannot_cache", "parser_cannot_cache_stack", "parser_cannot_cache_stack_default", "parser_cbrc_stack",
      "parser_cbrc_stack_default", "parser_function_code", "parser_groupby_exception", "parser_groupbynum_stack",
      "parser_groupbynum_stack_default", "parser_hint_node_stack", "parser_hint_node_stack_default",
      "parser_hint_table", "parser_hvar_stack", "parser_input_host_index", "parser_instnum_stack",
      "parser_instnum_stack_default", "parser_join_type_stack", "parser_oracle_stack", "parser_orderby_node_sp",
      "parser_orderby_node_stack", "parser_orderby_node_stack_default", "parser_orderbynum_stack",
      "parser_orderbynum_stack_default", "parser_prc_stack", "parser_prc_stack_default", "parser_pseudoc_stack",
      "parser_pseudoc_stack_default", "parser_select_node_stack", "parser_select_node_stack_default",
      "parser_serc_stack", "parser_serc_stack_default", "parser_sqc_stack", "parser_sqc_stack_default",
      "parser_statement_OK", "parser_sysc_stack", "parser_sysc_stack_default", "parser_wjc_stack",
      "perfmon_Stat_info", "plcsql_nest_level", "pt_initialize_hint::was_initialized", "pwd_info",
      "qo_plans_allocated", "qo_plans_deallocated", "qo_plans_demalloced", "qo_plans_malloced",
      "query_sequence_num", "query_start_time", "req_info", "saved_temp_stmt_newline", "scratch_filepath",
      "scratch_log_fd", "slow_log_fd", "slow_log_filepath", "sp_Allowed_writes", "sp_Frames", "sp_Frames_version",
      "sp_Xasl_writes", "sql_log_fd", "sql_log_timer", "std::__once_call", "std::__once_callable",
      "stream_Status_before_request", "stripped_column_name", "this_parser", "tran_start_time",
      "ut_time_string(char*, timeval*)::cached_buf",
      "ut_time_string(char*, timeval*)::cached_msec", "ut_time_string(char*, timeval*)::cached_sec",
      "ux_Executed_may_write", "xts_Has_sp_call", "xts_Ptr_blocks", "xts_Ptr_max", "xts_id_serial", "yy_buffer_stack",
      "yy_buffer_stack_max", "query_set_one_shot_plan_key(compile_context*)::one_shot_count",
      "yy_c_buf_p", "yy_init", "yy_last_accepting_cpos", "yy_last_accepting_state", "yy_n_chars", "yy_start",
      "yybuffer_pos", "yyline_start_pos_bk", "yylineno_prev", "yytoken_start_column", "yytoken_start_line",
      "msg_ptr", "load_interrupted", "yyline_start_pos", "csql_yynerrs", "parser_alter_node_saved",
      "parser_hvar_stack_default", "csql_Is_interactive", "csql_Query_trace", "ddl_logging_enabled",
      "ddl_logging_size", "query_set_one_shot_plan_key(compile_context*)::hash_text",
      "filter_ignore_init", "filter_ignore_errors", "tranlist_Sort_column", "tranlist_Sort_desc",
      "util_Sv_flashback_summary", "chksum_result_Table_name", "chksum_schema_Table_name",
      "chksum_result_Table_name_delimited", "chksum_schema_Table_name_delimited", "sql_log2_file",
      "porting_Stack_end", "porting_Stack_deepest",
      /* cleared at the end of each run; the map keeps its bucket array */
      "internal_lob_unload_ahead",
      "cas_log_query_plan_file(int)::plan_file_name", "qr_conn_db", "qr_conn_user", "qr_hash_db_user",
      "qr_conn_has_rules", "fn_execute_internal(int, int, void**, t_net_buf*, t_req_info*, int*)::remap_argv",
      "cubmem::mmon_stat_id_cache", "(anonymous namespace)::tde_Cipher_ctx_pool",
      "cas_default_lock_timeout", "cas_default_ansi_quotes", "cas_default_no_backslash_escapes",
      /* the failures of a csql request's statements: csql_server_request_begin () sets it again for the next one */
      "csql_Num_failures",
      /* the thread's pool of trace JSON nodes, emptied whenever the last node its owners hold is freed */
      "(anonymous namespace)::arena_get()::arena", "guard variable for (anonymous namespace)::arena_get()::arena",
      /* cleared by qdump_begin_stats () at the start of each trace dump */
      "qdump_Stats_hash_builds",
      /* a parse stopped by an error inside a USING list leaves it one up: each later push is popped by its own
       * restore, and each statement sets parser_hostvar_check again */
      "parser_hvar_sp",
      /* the thread's number as the owner of runtime memory */
      "tls_rtmem_tid",
      /* the second this thread converted last: the server has one time zone for local time */
      "qexec_get_local_datetime(long, db_datetime*)::last_datetime",
      "qexec_get_local_datetime(long, db_datetime*)::last_sec",
      /* emptied by scan_check_parallel_scan_possible (); its buckets stay */
      "parallel_scan::order_unobserved_set",
      /* set by a statement's text before it reads them */
      "g_trigger_condition_text_start", "is_parsing_package", "plcsql_local_block_state",
      "plcsql_routine_param_paren_balance",
      /* a parse stopped by an error leaves them where it stopped: the start of every statement (the stmt rule and
       * parser_initialize_parser_context ()) sets each before the statement reads it */
      "parser_select_node_sp", "parser_oracle_sp", "parser_orderbynum_sp", "parser_groupbynum_sp",
      "parser_instnum_sp", "parser_wjc_sp", "parser_cannot_cache_sp", "parser_hint_node_sp",
      "parser_is_reverse_saved", "parser_instnum_check", "parser_groupbynum_check", "parser_orderbynum_check",
      "parser_within_join_condition", "parser_sysconnectbypath_check", "parser_prior_check",
      "parser_connectbyroot_check", "parser_serial_check", "parser_pseudocolumn_check", "parser_subquery_check",
      "parser_hostvar_check", "parser_select_level", "parser_hidden_incr_list", "allow_attribute_ordering",
      "is_in_sp_func_type", "parser_si_datetime", "parser_si_datetime_saved", "parser_si_tran_id",
      "parser_si_tran_id_saved", "parser_cannot_prepare", "parser_cannot_prepare_saved",
      "parser_has_internal_lob_file_prepare_blocker", "parser_has_internal_lob_file_prepare_blocker_saved",
      "parser_has_other_prepare_blocker", "parser_has_other_prepare_blocker_saved",
      /* save/restore stacks a parse stopped by an error leaves up, as parser_hvar_sp: each later push is popped by
       * its own restore, and each statement sets the flags they save */
      "parser_sysc_sp", "parser_prc_sp", "parser_cbrc_sp", "parser_serc_sp", "parser_pseudoc_sp", "parser_sqc_sp",
      "parser_join_type_sp",
      /* the parser's stack storage, kept with the thread like the stacks above: every push writes a default array,
       * and a stack that outgrew it keeps its size until parser_free_grown_stacks () at thread exit */
      "parser_wjc_stack_default", "parser_oracle_stack_default", "parser_join_type_stack_default",
      "parser_cannot_cache_limit", "parser_wjc_limit", "parser_instnum_limit", "parser_groupbynum_limit",
      "parser_orderbynum_limit", "parser_sysc_limit", "parser_prc_limit", "parser_cbrc_limit", "parser_serc_limit",
      "parser_pseudoc_limit", "parser_sqc_limit", "parser_hvar_limit", "parser_oracle_limit",
      "parser_orderby_node_limit", "parser_select_node_limit", "parser_hint_node_limit", "parser_join_type_limit",
      /* set by the OVER clause of each function before the function's own rule reads it */
      "is_analytic_function",
      /* the double-byte reader: dbcs_start_input () resets its pointer, flag and status for every parse, and the
       * buffer below the pointer and the latter byte are read only after they are written */
      "DBCS_UNGET_BUF", "dbcs_Latter_byte", "dbcs_Latter_flag", "dbcs_Input_status",
      /* init_plcsql_lexing () sets them at the start of every PL/CSQL body, as plcsql_nest_level */
      "plcsql_begin_end_balance", "from_plcsql_text",
      /* only makes the savepoint names of a multi-statement execution unique, as a CAS process's count did */
      "ux_execute_all(t_srv_handle*, char, int, int, int, void**, t_net_buf*, t_req_info*, cache_time*, int*)"
      "::savepoint_count",
      /* csql_server_request_begin () sets the echo of every request, and only csql () reads the exit status after
       * csql_exit_init () */
      "csql_Is_echo_on", "csql_Exit_status",
      /* set by each bind check before its caller reads it */
      "bind_refresh_last_aborted",
      /* set by the DDL classification of each statement before the DDL audit log reads it */
      "has_password_type",
      /* parser, lexer and XASL stream state the start of every parse, statement or stream sets before it is read */
      "expecting_pl_lang_spec", "expecting_trigger_plcsql_block", "is_dblink_query_string", "parser_output_host_index",
      "parser_found_Oracle_outer", "json_table_column_count", "g_yyinput_type", "parser_yyinput_single_mode",
      "yy_buffer_stack_top", "yy_did_buffer_switch_on_eof", "yy_hold_char", "saved_yy_start", "cycle_buffer",
      "top_cycle", "xasl_Supp_info", "xts_Free_offset_in_stream", "xts_Index_stream", "xts_Stream_buffer",
      "xts_Stream_size", "xts_Xasl_errcode", "db_Statement_datetime",
      /* written only: nothing reads it */
      "qp_Packing_er_code",
      /* what the thread keeps for itself: a random engine, cleanup objects for its exit, a reused buffer, the client
       * parameters ux_init_client_prms () frees and builds again at every connect, a retry clock */
      "(anonymous namespace)::get_global()::global", "encrypt_salt_generate(char*, int)::engine",
      "guard variable for encrypt_salt_generate(char*, int)::engine", "parser_yy_thread_start()::cleanup",
      "pt_alloc_packing_buf(int)::cleanup", "get_error_log_eids(int)::buffer", "get_error_log_eids(int)::pending_alloc",
      "cas_client_prms", "cas_num_client_prms", "arm_flush_timer()::last_try",
      /* the start of each session, request or tool run sets them before they are read */
      "csql_Db_name", "csql_Input_fp", "cas_db_name", "cas_db_user", "cas_db_passwd", "cas_info_size",
      "cas_send_result_flag", "query_cancel_flag", "query_cancel_time", "er_Stmt_fail_saved_count",
      "er_Thread_msglog_filename", "fold_stmt_fail_asked", "interrupt_query", "sp_Allowed_writes_depth",
      "sp_Allowed_writes_version", "prev_ha_server_state", "util_Sv_flashback",
      /* logddl_init () clears it at the session's start: an XA-prepared transaction ends its session with it set */
      "is_executed_ddl_for_trans",
      /* each scanning thread's init sets them before its scan reads them */
      "parallel_scan::input_handler_heap::m_tl_ftab", "parallel_scan::input_handler_heap::m_tl_ftab_set",
      "parallel_scan::input_handler_heap::m_tl_pgoffset", "parallel_scan::input_handler_heap::m_tl_scan_cache",
      "parallel_scan::input_handler_heap::m_tl_vpid", "parallel_scan::input_handler_list::m_tl_bitmap",
      "parallel_scan::input_handler_list::m_tl_current_tfile", "parallel_scan::input_handler_list::m_tl_is_membuf_worker",
      "parallel_scan::input_handler_list::m_tl_membuf_pageid", "parallel_scan::input_handler_list::m_tl_vsid",
      "parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)3>::tl_agg_p",
      "parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)3>::tl_or_buf",
      "parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)3>::tl_outptr_list_p",
      "parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)3>::tl_tpl_buf",
      "parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)3>::tl_vd",
      "parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)3>::tl_xasl_p",
      /* counters that only make the names of a method translation unique */
      "meth_attr_number", "meth_table_number",
      /* a parallel scan's scratch: read_initialize () and write_initialize () set it before the scan reads it */
      "parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)1>::tl",
      "parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)2>::tl",
      "guard variable for parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)1>::tl",
      "guard variable for parallel_scan::result_handler<(parallel_scan::RESULT_TYPE)2>::tl",
      /* re2 points it at the RE2 of each match before the match's hooks can read it */
      "re2::hooks::context",
    };

    static tls_layout tls_Layout;
    static std::once_flag tls_Layout_once;
    static thread_local std::vector<unsigned char> tls_Made;	/* the thread's TLS block when it was made */

    struct tls_phdr_query
    {
      std::uintptr_t base;
      void *data;
      std::size_t *memsz;
    };

    static int
    tls_block_of (struct dl_phdr_info *info, size_t, void *arg)
    {
      tls_phdr_query *found = static_cast<tls_phdr_query *> (arg);
      if ((std::uintptr_t) info->dlpi_addr == found->base)
	{
	  found->data = info->dlpi_tls_data;
	  if (found->memsz != nullptr)
	    {
	      for (int i = 0; i < info->dlpi_phnum; i++)
		{
		  if (info->dlpi_phdr[i].p_type == PT_TLS)
		    {
		      *found->memsz = info->dlpi_phdr[i].p_memsz;
		    }
		}
	    }
	  return 1;
	}
      return 0;
    }

    /* this thread's TLS block of the library, NULL when it has none */
    static unsigned char *
    tls_block (void)
    {
      tls_phdr_query found = { tls_Layout.base, nullptr, nullptr };
      (void) dl_iterate_phdr (tls_block_of, &found);
      return static_cast<unsigned char *> (found.data);
    }

    /* the library's TLS symbols, from its symbol table */
    static void
    tls_layout_load (void)
    {
      Dl_info self;
      if (dladdr ((void *) &driver_session_thread_begin, &self) == 0 || self.dli_fname == NULL)
	{
	  return;
	}
      tls_Layout.base = (std::uintptr_t) self.dli_fbase;
      int fd = open (self.dli_fname, O_RDONLY | O_CLOEXEC);
      if (fd < 0)
	{
	  return;
	}
      struct stat st;
      void *map = fstat (fd, &st) == 0 ? mmap (NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
      close (fd);
      if (map == MAP_FAILED)
	{
	  return;
	}
      const unsigned char *image = static_cast<const unsigned char *> (map);
      const ElfW (Ehdr) *ehdr = reinterpret_cast<const ElfW (Ehdr) *> (image);
      const ElfW (Shdr) *shdr = reinterpret_cast<const ElfW (Shdr) *> (image + ehdr->e_shoff);
      for (int i = 0; i < ehdr->e_shnum; i++)
	{
	  if (shdr[i].sh_type != SHT_SYMTAB)
	    {
	      continue;
	    }
	  const ElfW (Sym) *sym = reinterpret_cast<const ElfW (Sym) *> (image + shdr[i].sh_offset);
	  const char *names = reinterpret_cast<const char *> (image + shdr[shdr[i].sh_link].sh_offset);
	  for (std::size_t k = 0; k < shdr[i].sh_size / sizeof (ElfW (Sym)); k++)
	    {
	      if (ELF64_ST_TYPE (sym[k].st_info) != STT_TLS || sym[k].st_size == 0)
		{
		  continue;
		}
	      int status = 0;
	      char *demangled = abi::__cxa_demangle (names + sym[k].st_name, NULL, NULL, &status);
	      tls_Layout.symbols.push_back ({ status == 0 ? demangled : names + sym[k].st_name, sym[k].st_value,
					      sym[k].st_size });
	      (free) (demangled);	/* the C library's: __cxa_demangle allocates with its malloc */
	    }
	}
      munmap (map, st.st_size);
      tls_phdr_query found = { tls_Layout.base, nullptr, &tls_Layout.memsz };
      (void) dl_iterate_phdr (tls_block_of, &found);
    }

    static void
    tls_check_begin (void)
    {
      std::call_once (tls_Layout_once, tls_layout_load);
      const unsigned char *block = tls_block ();
      if (block != NULL && tls_Layout.memsz > 0)
	{
	  tls_Made.assign (block, block + tls_Layout.memsz);
	}
    }

    static void
    tls_check_end (void)
    {
      const unsigned char *block = tls_block ();
      if (block == NULL || tls_Made.size () != tls_Layout.memsz)
	{
	  return;
	}
      bool left = false;	/* every such variable is named before the assert */
      for (const tls_symbol &symbol : tls_Layout.symbols)
	{
	  if (symbol.offset + symbol.size > tls_Made.size ()
	      || std::memcmp (block + symbol.offset, tls_Made.data () + symbol.offset, symbol.size) == 0
	      || std::find (std::begin (tls_Kept), std::end (tls_Kept), symbol.name) != std::end (tls_Kept))
	    {
	      continue;
	    }
	  er_log_debug (ARG_FILE_LINE, "session thread: TLS variable %s is left as the last session set it\n",
			symbol.name.c_str ());
	  left = true;
	}
      assert (!left);
    }
#endif /* !NDEBUG */

    /* the steps of the worker pool's entry_manager (create_context, recycle_context, retire_context) for a session
     * thread, whose entry is a TT_SERVER one and may not be had */
    static cubthread::entry_manager session_Entry_manager;

    cubthread::entry *
    driver_session_thread_begin (void)
    {
      cubthread::entry *entry_p = cubthread::get_manager ()->claim_entry ();
      if (entry_p == NULL)
	{
	  return NULL;
	}
      entry_p->register_id ();
      entry_p->type = TT_SERVER;
      entry_p->tran_index = -1;
      entry_p->m_status = cubthread::entry::status::TS_RUN;
      entry_p->shutdown = false;
      entry_p->get_error_context ().register_thread_local ();
#if !defined (NDEBUG)
      tls_check_begin ();
#endif
      return entry_p;
    }

    void
    driver_session_thread_reset (cubthread::entry *entry_p)
    {
      /* what a session left in the thread's own state that the next one on it must not see: the rest is set by the
       * next session's start before it is read, or is a cache kept with the thread on purpose */
      net_session_reset ();
      query_timeout = 0;
      util_server_set_tool (-1, NULL);
      csql_body_reset_thread ();
      ux_adopted_password_forget ();
      unset_xa_prepare_flag ();
      forget_saved_optimization_level ();
      er_set_cas_msglog (NULL);
      memset (&err_info, 0, sizeof (err_info));	/* a failed login's error is not the next session's */
      session_Entry_manager.recycle_context (*entry_p);
      entry_p->type = TT_SERVER;
      entry_p->m_status = cubthread::entry::status::TS_RUN;
#if !defined (NDEBUG)
      tls_check_end ();
#endif
    }

    /* the session has been idle for a while: what worker_impl::wait_while_idle () gives back then */
    void
    driver_session_thread_trim_idle (void)
    {
      session_Entry_manager.trim_idle_context (cubthread::get_entry ());
    }

    void
    driver_session_thread_end (cubthread::entry *entry_p)
    {
      session_Entry_manager.retire_context (*entry_p);
    }

    void
    server_thread_end (cubthread::entry *entry_p)
    {
      session_Entry_manager.recycle_context (*entry_p);
      session_Entry_manager.retire_context (*entry_p);
    }

    void
    driver_session_run (session_params params, cubthread::entry *entry_p)
    {
      int err;
      bool registered = false;
      bool adopted = false;
      bool resumed = false;
      bool cold_resume = false;	/* the claimed session was kept without its client context */
      bool yielded = false;
      bool reclaim = false;	/* the request loop ended to give the session memory back */
      bool drop_context = false;
      SESSION_ID kept_session = DB_EMPTY_SESSION;
      bool login_refused = false;
      bool returned = false;	/* the connection goes back to the broker to wait for a normal seat */
      bool tran_lost = false;	/* the connection's index went with a 2PC branch it ended */
      char seat_refusal[LINE_MAX] = "";	/* the -669 message, should the broker be gone */
      std::uint32_t seat_generation = 0;
      bool is_utility = false;	/* a thin command tool's session */
      int wake_fd = -1;
      CSS_CONN_ENTRY *conn = NULL;
      client_session_context *ctx = NULL;
      driver_conn_info info;
      char session_blob[DRIVER_SESSION_SIZE];
      char reply[CONNECT_REPLY_BUF_SIZE];
      std::size_t reply_size;
      const bool is_ssl = IS_SSL_CLIENT (params.driver_header);
      const unsigned char *const client_ip = (const unsigned char *) &params.client_ip;
      char client_ip_str[16];
      struct timeval session_start;
      session_stat_row stats = {};


      /* a routine's SQL takes its statements from the session's statement cache (CBRD-28483): the CAS did this once
       * at its start, the folded sessions share the operations */
      static std::once_flag stmt_cache_lent;
      std::call_once (stmt_cache_lent, ux_stmt_cache_lend_to_routines);

#if defined (CUBRID_UNIT_TEST_ENABLED)
      /* a login that takes long: what a client's connection_timeout covers ends before it */
      if (getenv ("CUBRID_UNIT_TEST_LOGIN_HOLD_MSECS") != NULL)
	{
	  thread_sleep (atoi (getenv ("CUBRID_UNIT_TEST_LOGIN_HOLD_MSECS")));
	}
#endif

      gettimeofday (&session_start, NULL);	/* the access log's time of the connection */
      ut_get_ipv4_string (client_ip_str, sizeof (client_ip_str), client_ip);

      /* the broker's peek engine set O_NONBLOCK, and an SCM_RIGHTS-passed fd
       * shares the open file description — restore blocking mode, this
       * thread's loop owns the fd exclusively */
      {
	int flags = fcntl (params.client_fd, F_GETFL, 0);
	if (flags >= 0)
	  {
	    (void) fcntl (params.client_fd, F_SETFL, flags & ~O_NONBLOCK);
	  }
      }

      /* the thread's entry, kept from one session to the next (driver_session_thread_begin) */
      if (entry_p == NULL)
	{
	  registry_begin_session_cleanup (params.token);
	  css_decrement_num_conn_fold ((BOOT_CLIENT_TYPE) params.client_type, params.seat);	/* the adoption's */
	  registry_session_finished (params.token);
	  registry_seat_given_back ();
	  close (params.client_fd);
	  return;
	}
      entry_p->tran_index = -1;

      /* session-scoped client context; adopted by the server session after
       * registration, freed with it (session_state_uninit) */
      ctx = new client_session_context ();
      csc_activate (ctx);

      /* socketless conn entry: the CAS wire lives on params.client_fd, the
       * in-process client half anchors on thread_p->conn_entry */
      conn = css_make_conn (INVALID_SOCKET);
      if (conn == NULL)
	{
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_FREE_SERVER, NULL);
	  goto retire;
	}
      /* pairs with the adoption channel's css_increment_num_conn_fold: css_free_conn
       * gives the seat back by conn->fold_seat on every exit path */
      conn->client_type = (BOOT_CLIENT_TYPE) params.client_type;
      conn->fold_seat = params.seat;
      conn->fold_peer_near = params.direct && params.peer_near;
      conn->fold_remote = params.remote;
      css_insert_into_active_conn_list (conn);
      entry_p->conn_entry = conn;

      /* this thread now acts as the in-process client (D5) */
      db_on_server = 0;

      /* The session's CAS slot with its broker's conf, and its log files, first: what goes wrong from here
       * is written to the session's SQL log, as a CAS wrote it to its own. */
      (void) registry_session_begin (params.token, entry_p);
      cas_server_session_slot_begin (params.driver_header[SRV_CON_MSG_IDX_CLIENT_TYPE],
				     CAS_MAKE_PROTO_VER (params.driver_header), params.driver_header,
				     params.broker_name.c_str (), client_ip_str, &params.config);
      std::memcpy (as_info->cas_clt_ip, client_ip, sizeof (as_info->cas_clt_ip));
      as_info->cas_clt_port = params.client_port;
      if (params.direct)
	{
	  /* DIRECT_CONNECT (local thin csql) writes no CAS SQL/slow/access logs and holds no log slot lease. */
	  shm_as_index = -1;
	}
      else
	{
	  if (cas_server_session_log_begin () != 0)
	    {
	      if (!is_ssl)
		{
		  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_INTERNAL,
				    "Cannot take a session log index");
		}
	      goto retire;
	    }
	  cas_log_open (broker_name);
	  cas_slow_log_open (broker_name);
	  as_info->cur_sql_log2 = CAS_SHM_CFG (sql_log2);
	  sql_log2_init (broker_name, shm_as_index, as_info->cur_sql_log2, false);
	  cas_log_write_client_ip (client_ip);
	}

      if (is_ssl)
	{
	  /* the broker could not read the encrypted db_info: TLS ends here and the packet is read here.
	   * cas_init_ssl writes a certificate or handshake problem to the SQL log. */
	  if (cas_init_ssl (params.client_fd) < 0
	      || read_full (params.client_fd, params.db_info, sizeof (params.db_info)) != NO_ERROR)
	    {
	      goto retire;
	    }
	}

      if (parse_db_info (params.db_info, sizeof (params.db_info), info) != NO_ERROR)
	{
	  /* the broker validates a cleartext db_info: a malformed handoff, or a malformed encrypted packet */
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_COMMUNICATION,
			    NULL);
	  goto retire;
	}
      cas_server_session_user (info.db_user);
      is_utility = (params.direct && BOOT_THIN_UTILITY_CLIENT_TYPE (params.client_type)
		    && std::strncmp (info.url, UTIL_CONNECT_URL_PREFIX, std::strlen (UTIL_CONNECT_URL_PREFIX)) == 0);
      if (info.is_health_check)
	{
	  if (is_ssl)
	    {
	      /* the broker answers a cleartext health check; an encrypted one arrives here */
	      const int zero = 0;
	      const char cas_info[CAS_INFO_SIZE] =
	      { CAS_INFO_STATUS_ACTIVE, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT };

	      cas_log_write_and_end (0, false, "Incoming health check request from client.");
	      if (write_full (params.client_fd, &zero, sizeof (zero)) == NO_ERROR)
		{
		  (void) write_full (params.client_fd, cas_info, sizeof (cas_info));
		}
	    }
	  else
	    {
	      send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_COMMUNICATION,
				NULL);
	    }
	  goto retire;
	}

      if (parse_driver_protocol (params.driver_header) < PROTOCOL_V13)
	{
	  /* a driver below PROTOCOL_V13 cannot read this server's BLOB/CLOB columns, as a CAS refuses it */
	  char err_msg[1024];
	  char version[SRV_CON_VER_STR_MAX_SIZE];

	  if (info.driver_version[0] != '\0')
	    {
	      snprintf (version, sizeof (version), "%s", info.driver_version);
	    }
	  else
	    {
	      snprintf (version, sizeof (version), "PROTOCOL V%d", parse_driver_protocol (params.driver_header));
	    }
	  snprintf (err_msg, sizeof (err_msg), CAS_OLD_DRIVER_ERR_MSG_FMT, version);
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR, CAS_ER_VERSION, err_msg);
	  cas_log_write_and_end (0, false, "connect db %s user %s url %s - rejected: %s", info.db_name, info.db_user,
				 info.url, err_msg);
	  goto retire;
	}

      /* The broker routed a cleartext client by its dbname: a mismatch is the broker's bug.  An SSL client came by
       * the name its driver sent before TLS, which this packet may contradict, or to DIRECT_HANDOFF_SSL_DB when
       * its driver sends none, and may ask for another. */
      if (params.server_name != info.db_name)
	{
	  assert (is_ssl);
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_FREE_SERVER,
			    "this broker sends SSL connections to another database");
	  goto retire;
	}

      if (info.driver_version[0] != '\0')
	{
	  snprintf (as_info->driver_version, sizeof (as_info->driver_version), "%s", info.driver_version);
	}
      else
	{
	  snprintf (as_info->driver_version, sizeof (as_info->driver_version), "PROTOCOL V%d",
		    parse_driver_protocol (params.driver_header));
	}
      cas_log_write_and_end (0, false, "CLIENT VERSION %s", as_info->driver_version);
      {
	/* cas_set_session_id's line: the session the driver asks for, 0 for a new one */
	SESSION_ID asked;

	std::memcpy (&asked, info.session_id + SERVER_SESSION_KEY_SIZE, sizeof (asked));
	cas_log_write_and_end (0, false, "session id for connection %u", ntohl (asked));
      }

      /* the db:dbuser:ip check a CAS made before it connected to the database;
       * DIRECT_CONNECT replaces it with the same-uid SO_PEERCRED gate. */
      if (!params.direct && cas_server_acl_check (CAS_SHM_CFG (broker_shm_id), info.db_name, info.db_user, client_ip) < 0)
	{
	  as_info->num_connect_rejected++;
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR,
			    CAS_ER_NOT_AUTHORIZED_CLIENT, "Authorization error.(Address is rejected)");
	  cas_log_write_and_end (0, false, "connect db %s user %s url %s - rejected", info.db_name, info.db_user,
				 info.url);
	  if (CAS_SHM_CFG (access_log) == ON)
	    {
	      (void) cas_server_access_log (&session_start, (int) params.client_ip, info.db_name, info.db_user,
					    ACL_REJECTED);
	    }
	  goto retire;
	}

      {
	const char *const deny = admission_check (params.client_type, (int) css_ha_server_state (),
				 HA_GET_MODE () == HA_MODE_REPLICA, css_is_ha_repl_delayed ());
	if (deny != NULL)
	  {
	    /* The broker acked the header on an ADMISSION older than this state, or another server of its host
	     * takes its type.  After the ack only a CCI driver goes to its next altHost, on CAS_ER_FREE_SERVER. */
	    send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_FREE_SERVER,
			      deny);
	    cas_log_write_and_end (0, false, "connect db %s user %s url %s - refused: %s", info.db_name,
				   info.db_user, info.url, deny);
	    goto retire;
	  }
      }

      /* a thin csql audits its DDL as the csql process did (csql_<db>_ddl.log), a broker's session as its CAS */
      logddl_init (params.direct && BOOT_CSQL_CLIENT_TYPE (params.client_type) ? APP_NAME_CSQL : APP_NAME_CAS);
      logddl_check_ddl_audit_param ();
      logddl_set_broker_info (shm_as_index, broker_name);
      logddl_set_ip (client_ip_str);

      if (!params.direct || BOOT_NORMAL_CLIENT_TYPE (params.client_type))
	{
	  /* an AUTO session idles to yield and be resumed; an ON session for the HA idle close and a broker reset, the
	   * session of a csql for the HA idle close */
	  wake_fd = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
	  if (wake_fd < 0 || !registry_auto_enable (params.token, wake_fd))
	    {
	      send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_FREE_SERVER,
				NULL);
	      goto retire;
	    }
	}
      if (params.keep_con_auto)
	{
	  as_info->cur_keep_con = KEEP_CON_AUTO;
	}
      if (!params.direct)
	{
	  SESSION_ID session_id;

	  /* the driver session the client was given before a yield: server key | session id | secret */
	  std::memcpy (&session_id, info.session_id + SERVER_SESSION_KEY_SIZE, sizeof (SESSION_ID));
	  session_id = ntohl (session_id);
	  if (session_id != DB_EMPTY_SESSION)
	    {
	      client_session_context *kept = NULL;

	      err = session_claim_kept_context (entry_p, session_id, info.session_id,
						info.session_id + SERVER_SESSION_KEY_SIZE + sizeof (SESSION_ID),
						&kept);
	      if (err == NO_ERROR && kept == NULL)
		{
		  /* kept without its context: this connection logs in afresh into the session, as a client did into
		   * the session it kept across a CAS restart */
		  cold_resume = true;
		}
	      else if (err == NO_ERROR)
		{
		  /* this thread goes on in the context the session kept, once its previous connection left it */
		  csc_deactivate ();
		  csc_retire_and_delete (ctx);
		  ctx = kept;
		  csc_activate (ctx);
		  adopted = true;
		  resumed = true;
		}
	      else if (err != ER_SES_SESSION_EXPIRED)
		{
		  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR, err,
				    er_msg () != NULL ? er_msg () : "");
		  goto retire;
		}
	      /* else the session is gone: a new one, as for a client whose session expired */
	    }
	}

      /* the name the transaction table shows is the client develop ran: the thin csql's, or for a broker's client
       * the CAS process the session stands in for (<broker>_cub_cas_<n>, n the number of its SQL log) */
      char cas_name[BROKER_NAME_LEN + sizeof (APPL_SERVER_CAS_NAME) + 16];
      const char *program_name;	/* no initializer: an earlier goto retire jumps over it */

      program_name = "driver_session";
      if (!params.direct)
	{
	  snprintf (cas_name, sizeof (cas_name), "%s_%s_%d", broker_name, APPL_SERVER_CAS_NAME, shm_as_index + 1);
	  program_name = cas_name;
	}
      else if (std::strcmp (info.url, CSQL_CONNECT_URL) == 0)
	{
	  program_name = UTIL_CSQL_NAME;
	  /* USER () and the transaction table name the host that csql runs on */
	  std::memcpy (ctx->client_host, info.client_host, sizeof (ctx->client_host));
	}

      if (resumed)
	{
	  BOOT_CLIENT_CREDENTIAL credential;

	  credential.client_type = (BOOT_CLIENT_TYPE) params.client_type;
	  credential.db_name = info.db_name;
	  credential.db_user = info.db_user;
	  credential.program_name = program_name;
	  credential.process_id = -1;
	  err = boot_resume_client (&credential, info.db_passwd);
	}
      else
	{
	  if (cold_resume)
	    {
	      apply_kept_session_id (info.session_id);
	    }
	  else
	    {
	      apply_driver_session_id (info.session_id);
	    }

	  if (is_utility)
	    {
	      /* a thin command tool: the transaction table names the utility, and one that ran as DBA without a
	       * password is taken on the word of its OS user, the server's own (SO_PEERCRED) */
	      program_name = info.url + std::strlen (UTIL_CONNECT_URL_PREFIX);
	      if (BOOT_PROOF_EXEMPT_CLIENT_TYPE (params.client_type)
		  && params.driver_header[SRV_CON_MSG_IDX_RESERVED2] == UTIL_CONNECT_TRUST_OS_USER
		  && info.db_passwd[0] == '\0' && params.peer_near)
		{
		  /* from another host: only from this host's address or an HA node's, as the admission by
		   * address of an admin client that has no proof */
		  AU_DISABLE_PASSWORDS ();
		}
	    }
	  else if (params.remote && params.client_type == DB_CLIENT_TYPE_LOG_COPIER)
	    {
	      /* the log receiver of an HA peer was let in by its address (handle_direct_connect) */
	      AU_DISABLE_PASSWORDS ();
	    }
	  else if (params.direct && params.client_type == DB_CLIENT_TYPE_DEFAULT)
	    {
	      /* the CDC API's session (handle_direct_connect), named as develop's CDC login named its client */
	      program_name = "cubrid_log_api";
	    }

	  /* client-half boot with the driver's credentials; serialization is the
	   * engine's own (boot_restart_client) since A5 */
	  err = db_restart_ex (program_name, info.db_name, info.db_user, info.db_passwd, NULL, params.client_type);
	  if (err == NO_ERROR && !params.peer_near && BOOT_ADMIN_CLIENT_TYPE (params.client_type)
	      && BOOT_WRITE_ON_STANDY_CLIENT_TYPE (params.client_type) && !au_is_dba_group_member (Au_user))
	    {
	      /* the registration vouched for the DBA group (network_interface_cl.c), which holds for a client on
	       * this host or an HA node; from elsewhere lifting the standby's read-only state is the group's alone */
	      (void) db_shutdown ();
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "write on standby");
	      err = ER_AU_DBA_ONLY;
	    }
	}
      if (err != NO_ERROR)
	{
	  /* cas_db_connect failure path: DBMS error straight to the driver, and its line in the SQL and slow
	   * logs */
	  const char *const message = er_msg () != NULL ? er_msg () : "";
	  char msg_buf[LINE_MAX];

	  if (err == ERR_CSS_ERROR_FROM_SERVER)
	    {
	      /* the server went to to-be-standby after the admission check and refused the registration
	       * (css_check_ha_server_state_for_client): a CCI driver goes to its next altHost on this, on a DBMS
	       * error it would not */
	      send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_FREE_SERVER,
				message);
	    }
	  else
	    {
	      const bool prompt_pw =
		      (err == ER_AU_REJECT_LOGIN && ctx->au_context.prompt_password && info.db_passwd[0] == '\0'
		       && (std::strcmp (info.url, CSQL_CONNECT_URL) == 0 || is_utility)
		       && params.driver_header[SRV_CON_MSG_IDX_RESERVED2] == CSQL_CONNECT_PROMPT_PASSWORD);
	      send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR, err, message,
				prompt_pw);
	    }
	  snprintf (msg_buf, sizeof (msg_buf), "connect db %s user %s url %s, error:%d%s%s", info.db_name,
		    info.db_user, info.url, err, message[0] != '\0' ? ", " : ".", message);
	  cas_log_write_and_end (0, false, "%s", msg_buf);
	  cas_slow_log_write_and_end (NULL, 0, "%s", msg_buf);
	  goto retire;
	}
      registered = true;

      /* at max_server_memory_size only the DBA group connects; a resumed session stays kept for its client */
      int memory_used_mb, memory_limit_mb;
      if (BOOT_NORMAL_CLIENT_TYPE (params.client_type) && !is_utility
	  && session_memory_server_refuses (&memory_used_mb, &memory_limit_mb))
	{
	  char msg_buf[LINE_MAX];

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SERVER_MEMORY_LIMIT, 2, memory_used_mb, memory_limit_mb);
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR, ER_SERVER_MEMORY_LIMIT,
			    er_msg ());
	  snprintf (msg_buf, sizeof (msg_buf), "connect db %s user %s url %s, error:%d, %s", info.db_name,
		    info.db_user, info.url, ER_SERVER_MEMORY_LIMIT, er_msg ());
	  cas_log_write_and_end (0, false, "%s", msg_buf);
	  login_refused = resumed || cold_resume;
	  goto retire;
	}

      /* a session admitted into the DBA reserve stays there only for a member of the DBA group; another user moves to
       * a normal seat given back since */
      if (conn->fold_seat == CSS_FOLD_SEAT_DBA_RESERVE && is_ssl && !au_is_dba_group_member (Au_user)
	  && css_fold_seat_wait_begin ())
	{
	  /* an SSL connection cannot go back to its broker: it waits in its reserve seat, while fewer than
	   * reserved_dba_clients - 1 others do, so that a DBA still finds one */
	  const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (60);

	  seat_generation = 0;
	  while (!css_take_moved_fold_seat (&conn->fold_seat) && registry_seat_wait (&seat_generation, deadline))
	    {
	    }
	  css_fold_seat_wait_end ();
	}
      if (conn->fold_seat == CSS_FOLD_SEAT_DBA_RESERVE
	  && registry_settle_seat (&conn->fold_seat, au_is_dba_group_member (Au_user), &seat_generation) != NO_ERROR)
	{
	  char msg_buf[LINE_MAX];

	  if (!is_ssl && !params.direct)
	    {
	      /* nothing went to the driver yet: the connection waits in its broker for a normal seat, and its next
	       * handoff logs in again */
	      cas_log_write_and_end (0, false, "connect db %s user %s url %s - waits for a seat", info.db_name,
				     info.db_user, info.url);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_CLIENTS_EXCEEDED, 1, NUM_NORMAL_TRANS);
	      snprintf (seat_refusal, sizeof (seat_refusal), "%s", er_msg () != NULL ? er_msg () : "");
	      er_clear ();
	      returned = true;
	      login_refused = resumed || cold_resume;
	      goto retire;
	    }

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_CLIENTS_EXCEEDED, 1, NUM_NORMAL_TRANS);
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR, ER_CSS_CLIENTS_EXCEEDED,
			    er_msg ());
	  snprintf (msg_buf, sizeof (msg_buf), "connect db %s user %s url %s, error:%d, %s", info.db_name,
		    info.db_user, info.url, ER_CSS_CLIENTS_EXCEEDED, er_msg ());
	  cas_log_write_and_end (0, false, "%s", msg_buf);
	  cas_slow_log_write_and_end (NULL, 0, "%s", msg_buf);
	  login_refused = resumed || cold_resume;
	  goto retire;
	}
      if (params.direct && params.client_type == DB_CLIENT_TYPE_DEFAULT && conn->fold_seat != CSS_FOLD_SEAT_NONE)
	{
	  /* the CDC API's session: develop's CDC client held a seat only for its login, its channel none */
	  css_decrement_num_conn_fold (conn->client_type, conn->fold_seat);
	  conn->fold_seat = CSS_FOLD_SEAT_NONE;
	  registry_seat_given_back ();
	}
      db_set_client_ip_addr (client_ip_str);

      /* replay ux_database_connect's connected-identity bookkeeping the
       * direct db_restart_ex boot skipped, so CHECK_CAS answers correctly
       * on this OUT_TRAN adopted connection (B2-D11) */
      ux_adopted_identity_record (info.db_name, info.db_user, info.db_passwd);

      /* the session created during registration becomes the durable owner of
       * the client context (#123 D3); a resumed session owns it already */
      if (resumed || session_adopt_client_context (entry_p, ctx) == NO_ERROR)
	{
	  adopted = true;
	}
      else
	{
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, CAS_ERROR_INDICATOR, CAS_ER_FREE_SERVER, NULL);
	  goto retire;
	}

      /* cancel arrives on the control channel as a tran interrupt (#117 D4) */
      registry_set_tran_index (params.token, tm_Tran_index, db_get_session_id (),
			       DOES_CLIENT_UNDERSTAND_THE_PROTOCOL (CAS_MAKE_PROTO_VER (params.driver_header),
				   PROTOCOL_V13));
      registry_set_fn_status (params.token, FN_STATUS_PROBE_CONN);
      cas_server_crash_slot_session (db_get_session_id (), tm_Tran_index);

      /* the new-connection defaults capture ux_database_connect performs
       * (cas_execute.c:493): isolation/lock-timeout baselines + sys params */
      ux_get_default_setting ();
      (void) tr_set_execution_state (CAS_SHM_CFG (trigger_action_flag) != 0);

      if (!resumed)
	{
	  char *const user_name = db_get_user_name ();

	  snprintf (ctx->connect_user, sizeof (ctx->connect_user), "%s", user_name != NULL ? user_name : "");
	  db_string_free (user_name);
	}
      /* cas_db_connect: the client gets back what it changed in the session it reconnected to; a login () user
       * that cannot be given back refuses the connection, and the session stays kept for the client */
      if (ux_restore_session_state (session_was_reused (info.session_id)) < 0)
	{
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR, err_info.err_number,
			    err_info.err_string);
	  login_refused = resumed || cold_resume;
	  goto retire;
	}

      /* the broker's query replace rules: the segment is the broker's, the lookup state the session's */
      (void) qr_init_key (CAS_SHM_CFG (query_replace_shm_key));
      qr_load_dbuser_has_rules (as_info->database_name, info.db_user);

      /* cas_post_db_connect: the access log's line and the SQL log's.  A resume goes on with a connection
       * the access log has, as a CAS's CHANGE CLIENT did. */
      as_info->session_id = db_get_session_id ();
      if (CAS_SHM_CFG (access_log) == ON && !resumed)
	{
	  (void) cas_server_access_log (&session_start, (int) params.client_ip, info.db_name, info.db_user,
					NEW_CONNECTION);
	}
      cas_log_write_and_end (0, false, "connect db %s@%s user %s url %s session id %u", as_info->database_name,
			     as_info->database_host, info.db_user, info.url, as_info->session_id);
      cas_log_write_and_end (0, false, "DEFAULT isolation_level %d, lock_timeout %d", cas_default_isolation_level,
			     cas_default_lock_timeout);

      /* the broker filled its own connect-reply facts (bytes 0-3:
       * dbms/keep_con/statement pooling/pconnect); the server owns the
       * protocol bytes (cas_bi_make_broker_info split, B1-D5) */
      params.broker_info[BROKER_INFO_PROTO_VERSION] = CAS_PROTO_PACK_CURRENT_NET_VER;
      params.broker_info[BROKER_INFO_FUNCTION_FLAG] = (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);
      params.broker_info[BROKER_INFO_SYSTEM_PARAM] =
	      prm_get_bool_value (PRM_ID_ORACLE_COMPAT_NUMBER_BEHAVIOR) ? MASK_ORACLE_COMPAT_NUMBER_BEHAVIOR : 0;
      params.broker_info[BROKER_INFO_RESERVED3] = 0;

      make_session_for_driver (session_blob, !params.direct);
      reply_size = build_connect_reply (params.token, shm_as_index, params.broker_info, session_blob,
					reply, sizeof (reply));
      if (write_full (params.client_fd, reply, reply_size) != NO_ERROR)
	{
	  goto retire;
	}

      std::memset (&stats, 0, sizeof (stats));
      stats.token = params.token;
      stats.log_index = shm_as_index + 1;
      stats.client_ip = params.client_ip;
      stats.connect_time = session_start.tv_sec;
      snprintf (stats.broker_name, sizeof (stats.broker_name), "%.*s", (int) sizeof (stats.broker_name) - 1, broker_name);
      snprintf (stats.client_version, sizeof (stats.client_version), "%s", as_info->driver_version);
      publish_stats (stats);

      request_loop (params.client_fd, CAS_MAKE_PROTO_VER (params.driver_header), params.driver_header, wake_fd,
		    params.token, params.direct, stats, reclaim);

retire:
      publish_retire_stats (stats);
      if (params.direct && registry_auto_is_ha_close ())
	{
	  /* the answer to the statement that csql sends next: that of a client whose connection was reset */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_NO_CONNECT, 0);
	  send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR, ER_OBJ_NO_CONNECT, er_msg ());
	  er_clear ();
	}
      /* cas.c's end of a connection: a yield (CHANGE CLIENT, a broker reset) keeps the session for the client's
       * next connection and session_state_timeout runs from here; any other end rolls back and ends it */
      yielded = registry_auto_finish () && !params.direct;	/* a csql does not come back to its session */
      /* xa_end_tran ended a branch it attached to, and the connection's index went with it: the server refuses every
       * request of such a connection with ER_LOG_UNKNOWN_TRANINDEX (net_server_request), so its end sends none */
      tran_lost = conn != NULL && conn->get_lost_tran_index () != NULL_TRAN_INDEX;
      if (registered)
	{
	  if (retire_should_rollback (yielded))
	    {
	      (void) ux_end_tran (CCI_TRAN_ROLLBACK, false, true);
	    }
	  /* a reclaim, or a yield over the soft limit, gives the client context back: a CAS process's restart left the
	   * session alone in the server, a CHANGE CLIENT left the CAS warm */
	  drop_context = yielded && (reclaim || cas_server_memory_over_soft ());
	  if (drop_context)
	    {
	      kept_session = db_get_session_id ();
	      session_drop_client_context_begin (entry_p);
	    }
	  db_set_keep_session (yielded || login_refused);
	  if (!tran_lost)
	    {
	      (void) ux_end_session ();
	    }
	  if (!yielded && !login_refused)
	    {
	      /* the server session, and with it any stream session it held, is gone */
	      ux_stream_reset ();
	    }
	}
      else if (resumed || cold_resume)
	{
	  /* the login on the claimed session failed: it stays as its client left it */
	  session_rekeep_client_context (entry_p);
	}
      if (is_utility)
	{
	  util_server_session_end ();
	}
      registry_begin_session_cleanup (params.token);
      if (wake_fd >= 0)
	{
	  close (wake_fd);	/* after the cleanup: no refusal scan or reset still holds it */
	}
      qr_final ();
      if (as_info != NULL)
	{
	  hm_srv_handle_table_final ();
	  /* a CAS closed its logs when its client left; the session's files are its own until then.  A
	   * CON_CLOSE request wrote the line and closed the SQL log before its reply. */
	  if (cas_log_is_open ())
	    {
	      cas_log_write_and_end (0, true, "disconnect");
	      cas_log_write2 ("%s", sql_log2_get_filename ());
	      cas_log_write_and_end (0, false, "STATE idle");
	    }
	  logddl_destroy ();
	  cas_log_close (true);
	  cas_slow_log_close ();
	  sql_log2_end (true);
	}
      cas_server_session_slot_end ();
      /* teardown order: drop any stream session or download handle still tied to this connection
       * before unregistering its tran, scrub the conn entry, close the bracket, then retire the thread */
      if (conn != NULL && conn->session_p != NULL)
	{
	  db_on_server++;
	  session_destroy_attached_sessions (entry_p, conn->session_p, conn->client_id);
	  db_on_server--;
	}
      if (registered)
	{
	  if (conn != NULL)
	    {
	      css_begin_session_conn_end (conn);
	    }
	  if (!tran_lost)
	    {
	      (void) boot_unregister_client (tm_Tran_index);
	    }
	  tm_Tran_index = NULL_TRAN_INDEX;
	}
      if (conn != NULL)
	{
	  entry_p->conn_entry = NULL;
	  css_prepare_shutdown_conn (conn);
	  css_free_conn (conn);	/* gives the seat back by conn->fold_seat */
	}
      else
	{
	  /* never got a conn entry: pair the adoption channel's increment here */
	  css_decrement_num_conn_fold ((BOOT_CLIENT_TYPE) params.client_type, params.seat);
	}
      entry_p->tran_index = NULL_TRAN_INDEX;
      /* the session's private LRU list must not reach the thread's next session */
      entry_p->private_lru_index = -1;
      entry_p->m_is_private_lru_enabled = false;
      csc_deactivate ();
      if (!adopted)
	{
	  csc_retire_and_delete (ctx);
	}
      else if (drop_context && session_drop_client_context_end (entry_p, kept_session, ctx))
	{
	  /* the session is kept without it now, and may be taken up again */
	  csc_retire_and_delete (ctx);
	}

      /* drop the registry entry BEFORE closing the fd: stop() shuts down the
       * fds it finds in the registry, and a closed (possibly reused) number
       * must never be visible there */
      registry_session_finished (params.token);
      registry_seat_given_back ();	/* the seat css_free_conn gave back: the brokers hear of it */
      if (returned)
	{
	  session_return_body back;

	  std::memset (&back, 0, sizeof (back));
	  back.client_ip = params.client_ip;
	  back.client_port = params.client_port;
	  back.seat_generation = seat_generation;
	  back.wait_deadline = params.wait_deadline;
	  std::memcpy (back.driver_header, params.driver_header, sizeof (back.driver_header));
	  std::memcpy (back.db_info, params.db_info, sizeof (back.db_info));
	  if (!registry_return_connection (params.broker_name.c_str (), params.client_fd, back))
	    {
	      /* no broker to wait in: refused as a login in a full reserve was */
	      send_error_reply (params.client_fd, CAS_INFO_STATUS_INACTIVE, DBMS_ERROR_INDICATOR,
				ER_CSS_CLIENTS_EXCEEDED, seat_refusal);
	    }
	}
      if (ssl_client)
	{
	  cas_ssl_close (params.client_fd);
	  ssl_client = false;
	}
      close (params.client_fd);
    }

    /*
     * internal_session_run () - run body as the in-process client of a session that has no socket
     *   return: what body returned, or the error the session could not begin with
     *   client_type(in): the session's client type (a log applier)
     *   program_name(in): the name the transaction table shows
     *   body(in): the client's work, called once the client is registered
     *
     * The session is what driver_session_run () gives a driver, without the connection: the DBA of this host,
     * registered with no password as the applylogdb process was. The client is unregistered before the return.
     */
    struct internal_session
    {
      cubthread::entry *entry_p;
      client_session_context *ctx;
      CSS_CONN_ENTRY *conn;
      int saved_on_server;
      bool registered;
      bool adopted;
    };

    int
    internal_session_begin (int client_type, const char *program_name, const char *db_name,
			    internal_session **session)
    {
      internal_session *s = new internal_session ();
      int err = ER_FAILED;

      *session = NULL;
      s->entry_p = thread_get_thread_entry_info ();
      s->ctx = new client_session_context ();
      s->saved_on_server = db_on_server;
      csc_activate (s->ctx);

      if (css_increment_num_conn ((BOOT_CLIENT_TYPE) client_type) != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_CLIENTS_EXCEEDED, 1, NUM_NORMAL_TRANS);
	  err = ER_CSS_CLIENTS_EXCEEDED;
	  goto fail;
	}
      s->conn = css_make_conn (INVALID_SOCKET);
      if (s->conn == NULL)
	{
	  css_decrement_num_conn ((BOOT_CLIENT_TYPE) client_type);
	  goto fail;
	}
      /* css_free_conn decrements the counter by the conn's client type */
      s->conn->client_type = (BOOT_CLIENT_TYPE) client_type;
      s->conn->fold_peer_near = true;
      css_insert_into_active_conn_list (s->conn);
      s->entry_p->conn_entry = s->conn;

      /* this thread now acts as the in-process client */
      db_on_server = 0;

      AU_DISABLE_PASSWORDS ();
      err = db_restart_ex (program_name, db_name, "DBA", NULL, NULL, client_type);
      if (err != NO_ERROR)
	{
	  goto fail;
	}
      s->registered = true;
      if (session_adopt_client_context (s->entry_p, s->ctx) != NO_ERROR)
	{
	  err = ER_FAILED;
	  goto fail;
	}
      s->adopted = true;

      *session = s;
      return NO_ERROR;

fail:
      internal_session_end (s);
      return err;
    }

    void
    internal_session_end (internal_session *s)
    {
      cubthread::entry *entry_p = s->entry_p;

      if (s->registered)
	{
	  (void) db_abort_transaction ();
	  db_set_keep_session (false);
	  (void) db_end_session ();
	}
      if (s->conn != NULL && s->conn->session_p != NULL)
	{
	  db_on_server++;
	  session_destroy_attached_sessions (entry_p, s->conn->session_p, s->conn->client_id);
	  db_on_server--;
	}
      if (s->registered)
	{
	  if (s->conn != NULL)
	    {
	      css_begin_session_conn_end (s->conn);
	    }
	  (void) boot_unregister_client (tm_Tran_index);
	  tm_Tran_index = NULL_TRAN_INDEX;
	}
      if (s->conn != NULL)
	{
	  entry_p->conn_entry = NULL;
	  css_prepare_shutdown_conn (s->conn);
	  css_free_conn (s->conn);
	}
      csc_deactivate ();
      if (!s->adopted)
	{
	  csc_retire_and_delete (s->ctx);
	}
      db_on_server = s->saved_on_server;
      delete s;
    }

    int
    internal_session_run (int client_type, const char *program_name, const char *db_name, int (*body) (void *),
			  void *arg)
    {
      internal_session *s;
      int err;

      err = internal_session_begin (client_type, program_name, db_name, &s);
      if (err != NO_ERROR)
	{
	  return err;
	}
      err = (*body) (arg);
      internal_session_end (s);
      return err;
    }
  }				/* namespace adoption */
}				/* namespace cubconn */

#endif /* SERVER_MODE */
