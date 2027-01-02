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
 * network_interface_sr.cpp - Server side network interface functions
 *                          for client requests.
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>
#include <assert.h>

#include "filesys.hpp"
#include "filesys_temp.hpp"
#include "porting.h"
#include "porting_inline.hpp"
#include "perf_monitor.h"
#include "memory_alloc.h"
#include "memory_private_allocator.hpp"
#include "memory_segment.h"
#include "storage_common.h"
#include "xserver_interface.h"
#include "statistics_sr.h"
#include "btree_load.h"
#include "perf_monitor.h"
#include "log_impl.h"
#include "log_lsa.hpp"
#include "boot_sr.h"
#include "locator_sr.h"
#include "server_interface.h"
#include "oid.h"
#include "error_manager.h"
#include "object_representation.h"
#include "network.h"
#include "crypt_opfunc.h"
#include "authenticate_password.hpp"
#include "log_comm.h"
#include "network_interface_sr.h"
#include "qfile_tuple_layout.h"
#include "page_buffer.h"
#include "file_manager.h"
#include "boot_sr.h"
#include "arithmetic.h"
#include "serial.h"
#include "query_manager.h"
#include "transaction_sr.h"
#include "release_string.h"
#include "critical_section.h"
#include "statistics.h"
#include "histogram_sampler_sr.hpp"
#include "chartype.h"
#include "heap_file.h"
#include "internal_lob_file.hpp"
#include "internal_lob_stream_kind.h"	/* STREAM_KIND_INTERNAL_LOB_DML */
#include "pl_sr.h"
#include "replication.h"
#include "server_support.h"
#include "connection_sr.h"
#include "log_writer.h"
#include "databases_file.h"
#include "es.h"
#include "es_posix.h"
#include "event_log.h"
#include "trace_log.h"
#include "tsc_timer.h"
#include "vacuum.h"
#include "object_primitive.h"
#include "tz_support.h"
#include "dbtype.h"
#include "thread_manager.hpp"	// for thread_get_thread_entry_info
#include "compile_context.h"
#include "load_session.hpp"
#include "stream_session.hpp"
#include "stream_handle.hpp"
#include "session.h"
#include "xasl.h"
#include "xasl_cache.h"
#include "xasl_stream.hpp"
#include "elo.h"
#include "transaction_transient.hpp"
#include "method_invoke_group.hpp"
#include "log_manager.h"
#include "crypt_opfunc.h"
#include "flashback.h"
#include "pl_struct_compile.hpp"
#include "pl_compile_handler.hpp"
#include "pl_session.hpp"
#include "alloc_error.hpp"
#include "pl_executor.hpp"
#include "xa_xid.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

#define NET_COPY_AREA_SENDRECV_SIZE (OR_INT_SIZE * 3)
#define NET_SENDRECV_BUFFSIZE (OR_INT_SIZE)

#define STATDUMP_BUF_SIZE (2 * 16 * 1024)
#define QUERY_INFO_BUF_SIZE (2048 + STATDUMP_BUF_SIZE)

#define NET_DEFER_END_QUERIES_MAX 10

/* Query execution with commit. */
#define QEWC_SAFE_GUARD_SIZE 1024
// To have the safe area is just a safe guard to avoid potential issues of bad size calculation.
#define QEWC_MAX_DATA_SIZE  (DB_PAGESIZE - QEWC_SAFE_GUARD_SIZE)

/* This file is only included in the server.  So set the on_server flag on */
unsigned int db_on_server = 1;

STATIC_INLINE TRAN_STATE stran_server_commit_internal (THREAD_ENTRY *thread_p, unsigned int rid, bool retain_lock,
    bool *should_conn_reset) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE TRAN_STATE stran_server_abort_internal (THREAD_ENTRY *thread_p, unsigned int rid, bool retain_lock,
    bool *should_conn_reset) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE void stran_server_auto_commit_or_abort (THREAD_ENTRY *thread_p, unsigned int rid,
    QUERY_ID *p_end_queries, int n_query_ids, bool need_abort,
    bool has_updated, bool *end_query_allowed,
    TRAN_STATE *tran_state, bool *should_conn_reset)
__attribute__ ((ALWAYS_INLINE));
STATIC_INLINE int stran_can_end_after_query_execution (THREAD_ENTRY *thread_p, int query_flag, QFILE_LIST_ID *list_id,
    bool *can_end_transaction) __attribute__ ((ALWAYS_INLINE));

static bool need_to_abort_tran (THREAD_ENTRY *thread_p, int *errid);
static TRAN_STATE return_error_to_client_internal (THREAD_ENTRY *thread_p, unsigned int rid, bool aborted);
static int server_capabilities (void);
static int check_client_capabilities (THREAD_ENTRY *thread_p, int client_cap, int rel_compare,
				      REL_COMPATIBILITY *compatibility, const char *client_host);
static void sbtree_find_unique_internal (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen);
static int er_log_slow_query (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int time,
			      UINT64 *diff_stats, char *queryinfo_string);
static int trace_log_slow_query (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int bind_count, char *bind_data,
				 int time, UINT64 *diff_stats, char *queryinfo_string, int trace_level);
static void event_log_many_ioreads (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int bind_count, char *bind_data,
				    int time, UINT64 *diff_stats);
static void event_log_extend_pages (THREAD_ENTRY *thread_p, EXECUTION_INFO *info);
static void set_tdes_query_exec_info (int tran_index, char *sql_user_text);
static bool net_check_request_remaining (const char *request, int reqlen, const char *ptr, INT64 size);
static bool net_check_request_count (const char *request, int reqlen, const char *ptr, int count, int max_count,
				     int min_item_size, int item_align);
static bool net_check_packed_lockset (const char *packed, int packed_size);
static bool net_check_packed_lockhint (const char *packed, int packed_size);
static bool net_check_packed_oid_set (const char *request, int reqlen, const char *ptr);
static bool net_check_copyarea_sizes (int num_objs, int packed_desc_size, int content_size,
				      int extra_size_per_obj);
static bool auth_may_switch_user (THREAD_ENTRY *thread_p, const char *user_name);
static char *cdc_flashback_unpack_bounded_string (char *ptr, char *request, int reqlen, char **out_string);

template <typename Fn>
static bool
net_make_reply_deleter (std::function<void ()> &out_deleter, Fn &&fn, bool invoke_on_fail = true)
{
  using decay_fn = typename std::decay<Fn>::type;
  decay_fn *boxed = shmem_new_unlimited (SHMEM_ID_COMM_BUF, decay_fn, std::forward<Fn> (fn));
  if (boxed == NULL)
    {
      if (invoke_on_fail)
	{
	  fn ();
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (decay_fn));
	}
      return false;
    }
  out_deleter = [boxed]() noexcept
  {
    (*boxed) ();
    shmem_delete (SHMEM_ID_COMM_BUF, boxed);
  };
  return true;
}

/*
 * stran_server_commit_internal - commit transaction on server.
 *
 * return:
 *
 *   thread_p(in): thred entry.
 *   rid(in): request id.
 *   retain_lock(in): true, if retains lock.
 *   should_conn_reset(out): reset on commit.
 *
 * NOTE: This function must be called at transaction commit.
 */
STATIC_INLINE TRAN_STATE
stran_server_commit_internal (THREAD_ENTRY *thread_p, unsigned int rid, bool retain_lock, bool *should_conn_reset)
{
  bool has_updated;
  TRAN_STATE state;

  assert (should_conn_reset != NULL);
  has_updated = logtb_has_updated (thread_p);

  /* an open stream is one statement still running, and nothing commits inside it. Every client refuses first, but a
   * client that does not wait for a reply can still get here, so this is a refusal, not an assertion */
  if (session_has_stream_session (thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "commit inside an open stream session");
      state = TRAN_ACTIVE;
    }
  else
    {
      state = xtran_server_commit (thread_p, retain_lock);
    }

  PL_SESSION *session = cubpl::get_session_if_exists ();
  if (!session || session->is_sp_running () == false)
    {
      net_cleanup_server_queues (rid);
    }

  if (state != TRAN_UNACTIVE_COMMITTED && state != TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS)
    {
      /* Likely the commit failed.. somehow */
      (void) return_error_to_client_internal (thread_p, rid, state == TRAN_UNACTIVE_ABORTED
					      || state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS);
    }

  *should_conn_reset = xtran_should_connection_reset (thread_p, has_updated);

  return state;
}

/*
 * stran_server_abort_internal - abort transaction on server.
 *
 * return:
 *
 *   thread_p(in): thred entry.
 *   rid(in): request id.
 *   should_conn_reset(out): reset on commit.
 *
 * NOTE: This function must be called at transaction abort.
 */
STATIC_INLINE TRAN_STATE
stran_server_abort_internal (THREAD_ENTRY *thread_p, unsigned int rid, bool *should_conn_reset)
{
  TRAN_STATE state;
  bool has_updated;

  has_updated = logtb_has_updated (thread_p);

  /* the transaction ends here, and with it any stream session opened in it */
  session_end_stream_session (thread_p);

  state = xtran_server_abort (thread_p);

  PL_SESSION *session = cubpl::get_session_if_exists ();
  if (!session || session->is_sp_running () == false)
    {
      net_cleanup_server_queues (rid);
    }

  if (state != TRAN_UNACTIVE_ABORTED && state != TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS)
    {
      /* Likely the abort failed.. somehow */
      (void) return_error_to_client (thread_p, rid);
    }

  *should_conn_reset = xtran_should_connection_reset (thread_p, has_updated);

  return state;
}

/*
 * stran_server_auto_commit_or_abort - do server-side auto-commit or abort
 *
 * return: nothing
 *
 *   thread_p(in): thread entry
 *   rid(in): request id
 *   p_end_queries(in): queries to end
 *   n_query_ids(in): the number of queries to end
 *   need_abort(in): true, if need to abort
 *   has_updated(in):true, if has updated before abort
 *   end_query_allowed(in/out): true, if end query is allowed
 *   tran_state(in/out): transaction state
 *   should_conn_reset(in/out): reset on commit
 *
 * Note: This function must be called only when the query is executed with commit, soon after query execution.
 *       When we call this function, it is possible that transaction was aborted.
 */
STATIC_INLINE void
stran_server_auto_commit_or_abort (THREAD_ENTRY *thread_p, unsigned int rid, QUERY_ID *p_end_queries,
				   int n_query_ids, bool need_abort, bool has_updated, bool *end_query_allowed,
				   TRAN_STATE *tran_state, bool *should_conn_reset)
{
  int error_code, all_error_code, i;

  assert (tran_state != NULL && should_conn_reset != NULL && end_query_allowed != NULL);

  *should_conn_reset = false;

  if (*end_query_allowed == false)
    {
      if (prm_get_bool_value (PRM_ID_DEBUG_AUTOCOMMIT))
	{
	  _er_log_debug (ARG_FILE_LINE, "stran_server_auto_commit_or_abort: active transaction.\n");
	}
      return;
    }

  /* We commit/abort transaction, after ending queries. */
  all_error_code = NO_ERROR;
  if ((*tran_state != TRAN_UNACTIVE_ABORTED) && (*tran_state != TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS))
    {
      /* If not already aborted, ends the queries. */
      for (i = 0; i < n_query_ids; i++)
	{
	  if (p_end_queries[i] > 0)
	    {
	      error_code = xqmgr_end_query (thread_p, p_end_queries[i]);
	      if (error_code != NO_ERROR)
		{
		  all_error_code = error_code;
		  /* Continue to try to close as many queries as possible. */
		}
	    }
	}
    }

  if (all_error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      *end_query_allowed = false;
    }
  else if (need_abort == false)
    {
      /* Needs commit. */
      *tran_state = stran_server_commit_internal (thread_p, rid, false, should_conn_reset);
      if (prm_get_bool_value (PRM_ID_DEBUG_AUTOCOMMIT))
	{
	  _er_log_debug (ARG_FILE_LINE, "stran_server_auto_commit_or_abort: transaction committed. \n");
	}
    }
  else
    {
      /* Needs abort. */
      if ((*tran_state != TRAN_UNACTIVE_ABORTED) && (*tran_state != TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS))
	{
	  /* We have an error and the transaction was not aborted. Since is auto commit transaction, we can abort it.
	   * In this way, we can avoid abort request.
	   */
	  *tran_state = stran_server_abort_internal (thread_p, rid, should_conn_reset);
	  if (prm_get_bool_value (PRM_ID_DEBUG_AUTOCOMMIT))
	    {
	      _er_log_debug (ARG_FILE_LINE, "stran_server_auto_commit_or_abort: transaction aborted. \n");
	    }
	}
      else
	{
	  /* Transaction was already aborted. */
	  *should_conn_reset = xtran_should_connection_reset (thread_p, has_updated);
	}
    }
}

/*
 * need_to_abort_tran - check whether the transaction should be aborted
 *
 * return: true/false
 *
 *   thread_p(in): thread entry
 *   errid(out): the latest error code
 */
static bool
need_to_abort_tran (THREAD_ENTRY *thread_p, int *errid)
{
  LOG_TDES *tdes;
  bool flag_abort = false;

  assert (thread_p != NULL);

#if 0				/* TODO */
  assert (er_errid () != NO_ERROR);
#endif

  *errid = er_errid ();
  if (*errid == ER_LK_UNILATERALLY_ABORTED || *errid == ER_DB_NO_MODIFICATIONS)
    {
      flag_abort = true;
    }

  /*
   * DEFENCE CODE:
   *  below block means ER_LK_UNILATERALLY_ABORTED occurs but another error
   *  set after that.
   *  So, re-set that error to rollback in client side.
   *  An abort left to a section opener or to a PL callback's caller (logtb_is_abort_deferred ()) is done here too.
   */
  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  if (tdes != NULL && flag_abort == false
      && (tdes->tran_abort_reason != TRAN_NORMAL || logtb_is_abort_deferred (tdes->tran_index)))
    {
      flag_abort = true;

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_UNILATERALLY_ABORTED, 4, thread_p->tran_index,
	      tdes->client.get_db_user (), tdes->client.get_host_name (), tdes->client.process_id);
    }

  return flag_abort;
}

/*
 * return_error_to_client -
 *
 * return: state of operation
 *
 *   rid(in):
 *
 * NOTE:
 */
TRAN_STATE
return_error_to_client (THREAD_ENTRY *thread_p, unsigned int rid)
{
  return return_error_to_client_internal (thread_p, rid, false);
}

/*
 * return_error_to_client_internal - return_error_to_client (), or only the error for a request that has aborted the
 *				     transaction itself
 *
 * return: state of operation
 *
 *   rid(in):
 *   aborted(in): the request ended the transaction as an abort: one more would end the next transaction
 */
static TRAN_STATE
return_error_to_client_internal (THREAD_ENTRY *thread_p, unsigned int rid, bool aborted)
{
  LOG_TDES *tdes;
  int errid;
  bool flag_abort = false;
  char *area;
  OR_ALIGNED_BUF (1024) a_buffer;
  char *buffer;
  int length = 1024;
  TRAN_STATE tran_state = TRAN_UNACTIVE_UNKNOWN;

  CSS_CONN_ENTRY *conn;

  assert (thread_p != NULL);

  conn = thread_p->conn_entry;
  assert (conn != NULL);

  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  if (tdes != NULL)
    {
      tran_state = tdes->state;
    }
  flag_abort = need_to_abort_tran (thread_p, &errid) && !aborted;

  /* check some errors which require special actions */
  /*
   * ER_LK_UNILATERALLY_ABORTED may have occurred due to deadlock.
   * If it happened, do server-side rollback of the transaction.
   * If ER_DB_NO_MODIFICATIONS error is occurred in server-side,
   * it means that the user tried to update the database
   * when the server was disabled to modify. (aka standby mode)
   */
  if (flag_abort == true)
    {
      /* need to hide the previous error, ER_LK_UNILATERALLY_ABORTED to rollback the current transaction. */
      er_stack_push ();

      /* This is the one transaction end that does not arrive as a commit/abort request: a deadlock
       * victim is rolled back here, on its own worker. The stream session has to go with it for the
       * same reason as in stran_server_abort_internal () -- the next chunk would otherwise build on work
       * that was already rolled back. Before the rollback, so the session never sees a transaction
       * that has ended, and inside the pushed stack, because the error being reported to the client is
       * the one that has to survive whatever the stream's abort () sets. A request of the connection
       * still running on the session is waited for (session_take_stream_session). */
      session_end_stream_session (thread_p);

      tran_state = tran_server_unilaterally_abort_tran (thread_p);
      er_stack_pop ();
    }

  if (errid == ER_DB_NO_MODIFICATIONS)
    {
      conn->reset_on_commit = true;
    }

  buffer = OR_ALIGNED_BUF_START (a_buffer);
  area = er_get_area_error (buffer, &length);
  if (area != NULL)
    {
      conn->db_error = errid;
      css_send_error_to_client (conn, rid, area, length);
      conn->db_error = 0;
    }

  if (tdes != NULL)
    {
      tdes->tran_abort_reason = TRAN_NORMAL;
    }

  return tran_state;
}

/*
 * server_capabilities -
 *
 * return:
 */
static int
server_capabilities (void)
{
  int capabilities = 0;

  capabilities |= NET_CAP_INTERRUPT_ENABLED;
  if (db_Disable_modifications > 0)
    {
      capabilities |= NET_CAP_UPDATE_DISABLED;
    }
  if (boot_Server_status == BOOT_SERVER_MAINTENANCE)
    {
      capabilities |= NET_CAP_REMOTE_DISABLED;
    }
  if (css_is_ha_repl_delayed () == true)
    {
      capabilities |= NET_CAP_HA_REPL_DELAY;
    }
  if (HA_GET_MODE () == HA_MODE_REPLICA)
    {
      /* NET_CAP_HA_REPLICA depends only on ha_mode. A replica is not always in standby state; changemode can put it
       * into maintenance or to-be-standby. Connections in those states are decided by NET_CAP_REMOTE_DISABLED above
       * and by css_check_ha_server_state_for_client () in xboot_register_client (). */
      capabilities |= NET_CAP_HA_REPLICA;
    }

  return capabilities;
}

/*
 * check_client_capabilities -
 *
 * return:
 *   client_cap(in): client capability
 *
 */
static int
check_client_capabilities (THREAD_ENTRY *thread_p, int client_cap, int rel_compare, REL_COMPATIBILITY *compatibility,
			   const char *client_host)
{
  int server_cap;

  assert (compatibility != NULL);

  server_cap = server_capabilities ();
  /* interrupt-ability should be same */
  if ((server_cap ^ client_cap) & NET_CAP_INTERRUPT_ENABLED)
    {
      client_cap ^= NET_CAP_INTERRUPT_ENABLED;
    }
  /* network protocol compatibility */
  if (*compatibility == REL_NOT_COMPATIBLE)
    {
      if (rel_compare < 0 && (client_cap & NET_CAP_FORWARD_COMPATIBLE))
	{
	  /*
	   * The client is older than the server but the client has a forward
	   * compatible capability.
	   */
	  *compatibility = REL_FORWARD_COMPATIBLE;
	}
      if (rel_compare > 0 && (client_cap & NET_CAP_BACKWARD_COMPATIBLE))
	{
	  /*
	   * The client is newer than the server but the client has a backward
	   * compatible capability.
	   */
	  *compatibility = REL_BACKWARD_COMPATIBLE;
	}
    }
  /* remote connection capability */
  if (server_cap & NET_CAP_REMOTE_DISABLED)
    {
      /* do capability check on client side */
      er_log_debug (ARG_FILE_LINE, "NET_CAP_REMOTE_DISABLED server %s %d client %s %d\n", boot_Host_name,
		    server_cap & NET_CAP_REMOTE_DISABLED, client_host, client_cap & NET_CAP_REMOTE_DISABLED);
    }

  if (client_cap & NET_CAP_HA_IGNORE_REPL_DELAY)
    {
      thread_p->conn_entry->ignore_repl_delay = true;

      er_log_debug (ARG_FILE_LINE, "NET_CAP_HA_IGNORE_REPL_DELAY client %s %d\n", client_host,
		    client_cap & NET_CAP_HA_IGNORE_REPL_DELAY);
    }

  return client_cap;
}

/*
 * server_ping - return that the server is alive
 *   return:
 *   rid(in): request id
 */
void
server_ping (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int client_val, server_val;

  er_log_debug (ARG_FILE_LINE, "The server_ping() is called.");

  /* you can get something useful from the request */
  or_unpack_int (request, &client_val);

  /* you can envelope something useful into the reply */
  server_val = 0;
  or_pack_int (reply, server_val);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_INT_SIZE);
}

/*
 * server_ping_with_handshake -
 *
 * return:
 *
 *   rid(in): request id
 *   request(in):
 *   reqlen(in):
 *
 * NOTE: Handler for the SERVER_PING_WITH_HANDSHAKE request.
 *    We record the client's version string here and send back our own
 *    version string so the client can determine compatibility.
 */
int
server_ping_with_handshake (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (REL_MAX_RELEASE_LENGTH + (OR_INT_SIZE * 3) + CUB_MAXHOSTNAMELEN) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int reply_size = OR_ALIGNED_BUF_SIZE (a_reply);
  char *ptr, *client_release, *client_host;
  const char *server_release;
  int client_capabilities, client_bit_platform, status = CSS_NO_ERRORS;
  int client_type;
  int strlen1, strlen2;
  REL_COMPATIBILITY compat;

  server_release = rel_release_string ();

  if (reqlen > 0)
    {
      ptr = or_unpack_string_nocopy (request, &client_release);
      ptr = or_unpack_int (ptr, &client_capabilities);
      ptr = or_unpack_int (ptr, &client_bit_platform);
      ptr = or_unpack_int (ptr, &client_type);
      ptr = or_unpack_string_nocopy (ptr, &client_host);
      if (client_release != NULL)
	{
	  client_release = css_add_client_version_string (thread_p, client_release);
	}
    }
  else
    {
      client_release = NULL;
      client_bit_platform = 0;
      client_type = DB_CLIENT_TYPE_UNKNOWN;
      client_capabilities = 0;
      client_host = NULL;
    }

  /* check bits model */
  if (client_bit_platform != rel_bit_platform ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DIFFERENT_BIT_PLATFORM, 2, rel_bit_platform (),
	      client_bit_platform);
      (void) return_error_to_client (thread_p, rid);
      status = CSS_UNPLANNED_SHUTDOWN;
    }

  /* If we can't get the client version, we have to disconnect it. */
  if (client_release == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_HAND_SHAKE, 1, client_host);
      (void) return_error_to_client (thread_p, rid);
      status = CSS_UNPLANNED_SHUTDOWN;
    }
  else
    {
      /*
       * 1. get the result of compatibility check.
       * 2. check if the both capabilities of client and server are compatible.
       * 3. check if the client has a capability to make it compatible.
       */
      compat = rel_get_net_compatible (client_release, server_release);
      if (check_client_capabilities (thread_p, client_capabilities, rel_compare (client_release, server_release),
				     &compat, client_host) != client_capabilities)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_HAND_SHAKE, 1, client_host);
	  (void) return_error_to_client (thread_p, rid);
	}
      if (compat == REL_NOT_COMPATIBLE)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DIFFERENT_RELEASE, 2, server_release, client_release);
	  (void) return_error_to_client (thread_p, rid);
	  status = CSS_UNPLANNED_SHUTDOWN;
	}
    }

  /* update connection counters for reserved connections */
  if (thread_p->conn_entry->client_type != DB_CLIENT_TYPE_UNKNOWN)
    {
      if (thread_p->conn_entry->client_type != (BOOT_CLIENT_TYPE) client_type)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_HAND_SHAKE, 1, client_host);
	  (void) return_error_to_client (thread_p, rid);
	  status = CSS_UNPLANNED_SHUTDOWN;
	}
    }
  else if (css_increment_num_conn ((BOOT_CLIENT_TYPE) client_type) != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_CLIENTS_EXCEEDED, 1, NUM_NORMAL_TRANS);
      (void) return_error_to_client (thread_p, rid);
      status = CSS_UNPLANNED_SHUTDOWN;
    }
  else
    {
      thread_p->conn_entry->client_type = (BOOT_CLIENT_TYPE) client_type;
    }

  reply_size = (or_packed_string_length (server_release, &strlen1) + (OR_INT_SIZE * 3)
		+ or_packed_string_length (boot_Host_name, &strlen2));
  ptr = or_pack_string_with_length (reply, (char *) server_release, strlen1);
  ptr = or_pack_string (ptr, NULL);	/* for backward compatibility */
  ptr = or_pack_int (ptr, server_capabilities ());
  ptr = or_pack_int (ptr, rel_bit_platform ());
  ptr = or_pack_string_with_length (ptr, boot_Host_name, strlen2);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, reply_size);

  return status;
}

/*
 * slocator_fetch -
 *
 * return:
 *
 *   thrd(in):
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_fetch (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID oid;
  int chn;
  LOCK lock;
  OID class_oid;
  int class_chn;
  int prefetch;
  LC_COPYAREA *copy_area;
  char *ptr;
  int success;
  OR_ALIGNED_BUF (NET_COPY_AREA_SENDRECV_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *desc_ptr = NULL;
  int desc_size;
  char *content_ptr;
  int content_size;
  int num_objs = 0;
  int fetch_version_type;

  ptr = or_unpack_oid (request, &oid);
  ptr = or_unpack_int (ptr, &chn);
  ptr = or_unpack_lock (ptr, &lock);
  ptr = or_unpack_int (ptr, &fetch_version_type);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &class_chn);
  ptr = or_unpack_int (ptr, &prefetch);

  copy_area = NULL;
  success =
	  xlocator_fetch (thread_p, &oid, chn, lock, (LC_FETCH_VERSION_TYPE) fetch_version_type,
			  (LC_FETCH_VERSION_TYPE) fetch_version_type, &class_oid, class_chn, prefetch, &copy_area);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (copy_area != NULL)
    {
      num_objs = locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, true);
    }
  else
    {
      desc_ptr = NULL;
      desc_size = 0;
      content_ptr = NULL;
      content_size = 0;
    }

  /* Send sizes of databuffer and copy area (descriptor + content) */

  ptr = or_pack_int (reply, num_objs);
  ptr = or_pack_int (ptr, desc_size);
  ptr = or_pack_int (ptr, content_size);
  ptr = or_pack_int (ptr, success);

  if (copy_area == NULL)
    {
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      if (desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
    }
  else
    {
      if (!desc_size && desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
      if (!content_size && copy_area)
	{
	  locator_free_copy_area (copy_area);
	  copy_area = NULL;
	  content_ptr = NULL;
	}

      auto deleter = [desc_ptr, copy_area]() noexcept
      {
	if (desc_ptr)
	  {
	    shmem_heap_free (desc_ptr);
	  }
	if (copy_area)
	  {
	    locator_free_copy_area (copy_area);
	  }
      };
      css_send_reply_and_2_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), desc_ptr,
					   desc_size, content_ptr, content_size, std::move (deleter));
    }
}

/*
 * slocator_get_class -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_get_class (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID class_oid, oid;
  int class_chn;
  LOCK lock;
  int prefetching;
  LC_COPYAREA *copy_area;
  int success;
  char *ptr;
  OR_ALIGNED_BUF (NET_COPY_AREA_SENDRECV_SIZE + OR_OID_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *desc_ptr = NULL;
  int desc_size;
  char *content_ptr;
  int content_size;
  int num_objs = 0;

  ptr = or_unpack_oid (request, &class_oid);
  ptr = or_unpack_int (ptr, &class_chn);
  ptr = or_unpack_oid (ptr, &oid);
  ptr = or_unpack_lock (ptr, &lock);
  ptr = or_unpack_int (ptr, &prefetching);

  copy_area = NULL;
  success = xlocator_get_class (thread_p, &class_oid, class_chn, &oid, lock, prefetching, &copy_area);
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (copy_area != NULL)
    {
      num_objs = locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, true);
    }
  else
    {
      desc_ptr = NULL;
      desc_size = 0;
      content_ptr = NULL;
      content_size = 0;
    }

  /* Send sizes of databuffer and copy area (descriptor + content) */

  ptr = or_pack_int (reply, num_objs);
  ptr = or_pack_int (ptr, desc_size);
  ptr = or_pack_int (ptr, content_size);
  ptr = or_pack_oid (ptr, &class_oid);
  ptr = or_pack_int (ptr, success);

  if (copy_area == NULL)
    {
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      if (desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
    }
  else
    {
      if (!desc_size && desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
      if (!content_size && copy_area)
	{
	  locator_free_copy_area (copy_area);
	  copy_area = NULL;
	  content_ptr = NULL;
	}

      auto deleter = [copy_area, desc_ptr]() noexcept
      {
	if (desc_ptr)
	  {
	    shmem_heap_free (desc_ptr);
	  }
	if (copy_area)
	  {
	    locator_free_copy_area (copy_area);
	  }
      };
      css_send_reply_and_2_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), desc_ptr,
					   desc_size, content_ptr, content_size, std::move (deleter));
    }
}

/*
 * slocator_fetch_all -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_fetch_all (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  HFID hfid;
  LOCK lock;
  OID class_oid, last_oid;
  int nobjects, nfetched;
  LC_COPYAREA *copy_area;
  int success;
  char *ptr;
  int fetch_version_type;
  OR_ALIGNED_BUF (NET_COPY_AREA_SENDRECV_SIZE + (OR_INT_SIZE * 5) + OR_OID_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *desc_ptr = NULL;
  int desc_size;
  char *content_ptr;
  int content_size;
  int num_objs = 0;
  int nparallel_process, nparallel_process_idx, request_pages, read_ahead_sectors;
  int keep_oos_locators = 0;
  NET_ENDIAN server_endian = get_endian_type ();
  int client_endian;
  int encode_endian = 1;

  ptr = or_unpack_hfid (request, &hfid);
  ptr = or_unpack_lock (ptr, &lock);
  ptr = or_unpack_int (ptr, &fetch_version_type);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &nobjects);
  ptr = or_unpack_int (ptr, &nfetched);
  ptr = or_unpack_oid (ptr, &last_oid);
  ptr = or_unpack_int (ptr, &request_pages);
  ptr = or_unpack_int (ptr, &nparallel_process);
  ptr = or_unpack_int (ptr, &nparallel_process_idx);
  ptr = or_unpack_int (ptr, &read_ahead_sectors);
  ptr = or_unpack_int (ptr, &keep_oos_locators);
  ptr = or_unpack_int (ptr, &client_endian);

  if ((NET_ENDIAN) client_endian == server_endian && server_endian != NET_ENDIAN_UNKNOWN)
    {
      encode_endian = 0;
    }

  assert ((nparallel_process <= 1) || (nparallel_process_idx >= 0 && nparallel_process_idx < nparallel_process));

  if (nparallel_process > 1)
    {
      thread_p->_unload_cnt_parallel_process = nparallel_process;
      thread_p->_unload_parallel_process_idx = nparallel_process_idx;
    }
  else
    {
      thread_p->_unload_cnt_parallel_process = NO_UNLOAD_PARALLEL_PROCESSIING;
      thread_p->_unload_parallel_process_idx = NO_UNLOAD_PARALLEL_PROCESSIING;
    }

  copy_area = NULL;
  success =
	  xlocator_fetch_all (thread_p, &hfid, &lock, (LC_FETCH_VERSION_TYPE) fetch_version_type, &class_oid, &nobjects,
			      &nfetched, &last_oid, &copy_area, request_pages, nparallel_process >= 1, read_ahead_sectors,
			      keep_oos_locators != 0);

  if (nparallel_process > 1)
    {
      thread_p->_unload_cnt_parallel_process = NO_UNLOAD_PARALLEL_PROCESSIING;
      thread_p->_unload_parallel_process_idx = NO_UNLOAD_PARALLEL_PROCESSIING;
    }

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (copy_area != NULL)
    {
      num_objs =
	      locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, (bool) encode_endian);
    }
  else
    {
      desc_ptr = NULL;
      desc_size = 0;
      content_ptr = NULL;
      content_size = 0;
    }

  /* Send sizes of databuffer and copy area (descriptor + content) */

  ptr = or_pack_int (reply, num_objs);
  ptr = or_pack_int (ptr, desc_size);
  ptr = or_pack_int (ptr, content_size);
  ptr = or_pack_int (ptr, encode_endian);
  ptr = or_pack_lock (ptr, lock);
  ptr = or_pack_int (ptr, nobjects);
  ptr = or_pack_int (ptr, nfetched);
  ptr = or_pack_oid (ptr, &last_oid);
  ptr = or_pack_int (ptr, success);

  if (copy_area == NULL)
    {
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      if (encode_endian && desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
    }
  else
    {
      /* desc_ptr points a memory address somewhere in copy_area if encode_endian is 0 */
      if (!desc_size && desc_ptr)
	{
	  if (encode_endian)
	    {
	      shmem_heap_free (desc_ptr);
	    }
	  desc_ptr = NULL;
	}
      if (!content_size && copy_area)
	{
	  if (encode_endian || (!encode_endian && !desc_ptr))
	    {
	      locator_free_copy_area (copy_area);
	      copy_area = NULL;
	    }
	  content_ptr = NULL;
	}

      char *free_desc = encode_endian ? desc_ptr : NULL;
      auto deleter = [copy_area, free_desc]() noexcept
      {
	if (free_desc)
	  {
	    shmem_heap_free (free_desc);
	  }
	if (copy_area)
	  {
	    locator_free_copy_area (copy_area);
	  }
      };
      css_send_reply_and_2_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), desc_ptr,
					   desc_size, content_ptr, content_size, std::move (deleter));
    }
}

/*
 * slocator_does_exist -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_does_exist (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID oid, class_oid;
  int chn, class_chn, prefetch, doesexist;
  int need_fetching;
  LOCK lock;
  int fetch_version_type;
  LC_COPYAREA *copy_area;
  char *ptr;
  OR_ALIGNED_BUF (NET_COPY_AREA_SENDRECV_SIZE + OR_INT_SIZE + OR_OID_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *desc_ptr = NULL;
  int desc_size;
  char *content_ptr;
  int content_size;
  int num_objs = 0;

  ptr = or_unpack_oid (request, &oid);
  ptr = or_unpack_int (ptr, &chn);
  ptr = or_unpack_lock (ptr, &lock);
  ptr = or_unpack_int (ptr, &fetch_version_type);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &class_chn);
  ptr = or_unpack_int (ptr, &need_fetching);
  ptr = or_unpack_int (ptr, &prefetch);

  copy_area = NULL;
  doesexist =
	  xlocator_does_exist (thread_p, &oid, chn, lock, (LC_FETCH_VERSION_TYPE) fetch_version_type, &class_oid, class_chn,
			       need_fetching, prefetch, &copy_area);

  if (doesexist == LC_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (copy_area != NULL)
    {
      num_objs = locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, true);
    }
  else
    {
      desc_ptr = NULL;
      desc_size = 0;
      content_ptr = NULL;
      content_size = 0;
    }

  /* Send sizes of databuffer and copy area (descriptor + content) */

  ptr = or_pack_int (reply, num_objs);
  ptr = or_pack_int (ptr, desc_size);
  ptr = or_pack_int (ptr, content_size);
  ptr = or_pack_int (ptr, doesexist);
  ptr = or_pack_oid (ptr, &class_oid);

  if (copy_area == NULL)
    {
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      if (desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
    }
  else
    {
      if (!desc_size && desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
      if (!content_size && copy_area)
	{
	  locator_free_copy_area (copy_area);
	  copy_area = NULL;
	  content_ptr = NULL;
	}

      auto deleter = [copy_area, desc_ptr]() noexcept
      {
	if (copy_area)
	  {
	    locator_free_copy_area (copy_area);
	  }
	if (desc_ptr)
	  {
	    shmem_heap_free (desc_ptr);
	  }
      };
      css_send_reply_and_2_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), desc_ptr,
					   desc_size, content_ptr, content_size, std::move (deleter));
    }
}

/*
 * slocator_notify_isolation_incons -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_notify_isolation_incons (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  LC_COPYAREA *copy_area;
  char *ptr;
  int success;
  OR_ALIGNED_BUF (NET_COPY_AREA_SENDRECV_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *desc_ptr = NULL;
  int desc_size;
  char *content_ptr;
  int content_size;
  int num_objs = 0;

  copy_area = NULL;
  success = xlocator_notify_isolation_incons (thread_p, &copy_area);
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (copy_area != NULL)
    {
      num_objs = locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, true);
    }
  else
    {
      desc_ptr = NULL;
      desc_size = 0;
      content_ptr = NULL;
      content_size = 0;
    }

  /* Send sizes of databuffer and copy area (descriptor + content) */

  ptr = or_pack_int (reply, num_objs);
  ptr = or_pack_int (ptr, desc_size);
  ptr = or_pack_int (ptr, content_size);

  ptr = or_pack_int (ptr, success);

  if (copy_area == NULL)
    {
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      if (desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
    }
  else
    {
      if (!desc_size && desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
      if (!content_size && copy_area)
	{
	  locator_free_copy_area (copy_area);
	  copy_area = NULL;
	  content_ptr = NULL;
	}

      auto deleter = [copy_area, desc_ptr]() noexcept
      {
	if (copy_area)
	  {
	    locator_free_copy_area (copy_area);
	  }
	if (desc_ptr)
	  {
	    shmem_heap_free (desc_ptr);
	  }
      };
      css_send_reply_and_2_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), desc_ptr,
					   desc_size, content_ptr, content_size, std::move (deleter));
    }

}

/*
 * net_check_request_remaining - check that the request has enough bytes left to be read
 *
 * return: true if 'size' bytes can be read from 'ptr' within the request, false otherwise (the error is set)
 *
 *   request(in): start of the request buffer
 *   reqlen(in): length of the request buffer
 *   ptr(in): current read position in the request buffer
 *   size(in): number of bytes to be read from 'ptr'
 *
 * NOTE: The request is sent by the client and must not be trusted. Check the request with this function before
 *       unpacking from it, so that the unpacking never reads past the end of the request. 'ptr' may already be past
 *       the end of the request, so the positions are compared as integers.
 */
static bool
net_check_request_remaining (const char *request, int reqlen, const char *ptr, INT64 size)
{
  INT64 remain;

  remain = (INT64) reqlen - (INT64) ((UINTPTR) ptr - (UINTPTR) request);
  if ((UINTPTR) ptr < (UINTPTR) request || size < 0 || size > remain)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, (int) MIN (MAX (size, 0), INT_MAX),
	      (int) MIN (MAX (remain, 0), INT_MAX));
      return false;
    }

  return true;
}

/*
 * net_check_request_count - check a number of items that the client says follow in the request
 *
 * return: true if the count is valid, false otherwise (the error is set)
 *
 *   request(in): start of the request buffer
 *   reqlen(in): length of the request buffer
 *   ptr(in): current read position in the request buffer, where the items start
 *   count(in): number of items sent by the client
 *   max_count(in): maximum number of items the server can hold. INT_MAX if only the request size limits the count.
 *   min_item_size(in): minimum number of bytes one item takes in the request
 *   item_align(in): alignment of the first item, 1 if the items are not aligned. or_unpack_ptr () aligns to
 *                   PTR_ALIGNMENT before each pointer (e.g. query ids), so pass PTR_ALIGNMENT for pointers.
 *
 * NOTE: The count must not be negative, must not exceed what the server can hold, and the items must fit in the rest
 *       of the request. For an item of variable size, min_item_size gives only a lower bound of the bytes to be
 *       read, so the unpacking of each item must still be bounded by itself.
 *       When there is no item, nothing is read and the request may end before the aligned position. The aligned
 *       position is computed as an integer without PTR_ALIGN (), which clears the padding bytes in a debug build and
 *       so would write to the request before it is checked.
 */
static bool
net_check_request_count (const char *request, int reqlen, const char *ptr, int count, int max_count,
			 int min_item_size, int item_align)
{
  const char *items;

  assert (max_count >= 0 && min_item_size > 0 && item_align > 0);

  if (count < 0 || count > max_count)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, max_count, count);
      return false;
    }

  items = (count > 0) ? (const char *) DB_ALIGN ((UINTPTR) ptr, item_align) : ptr;
  return net_check_request_remaining (request, reqlen, items, (INT64) count * min_item_size);
}

/*
 * net_check_copyarea_sizes - check the sizes of a copy area that the client is about to send
 *
 * return: true if the sizes are valid, false otherwise (the error is set)
 *
 *   num_objs(in): number of objects in the copy area
 *   packed_desc_size(in): size of the packed object descriptors
 *   content_size(in): size of the object contents
 *   extra_size_per_obj(in): bytes the caller adds per object to a copy area of the same objects
 *
 * NOTE: The client packs the object descriptors with locator_send_copy_area (), so their size must be exactly
 *       num_objs * LC_AREA_ONEOBJ_PACKED_SIZE. The size of the copy area to receive them, which
 *       locator_recv_allocate_copyarea () computes in int, must not overflow.
 */
static bool
net_check_copyarea_sizes (int num_objs, int packed_desc_size, int content_size, int extra_size_per_obj)
{
  INT64 expected_desc_size;
  INT64 area_size, max_area_size;

  /* 0 is the smallest valid value */
  if (num_objs < 0 || content_size < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0,
	      (num_objs < 0) ? num_objs : content_size);
      return false;
    }

  expected_desc_size = (INT64) num_objs * LC_AREA_ONEOBJ_PACKED_SIZE;
  if (expected_desc_size != packed_desc_size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2,
	      (int) MIN (expected_desc_size, INT_MAX), packed_desc_size);
      return false;
    }

  /* the copy area is rounded up to the network page size, see locator_allocate_copy_area_by_length () */
  area_size = ((INT64) content_size + (INT64) sizeof (LC_COPYAREA) + (INT64) sizeof (LC_COPYAREA_MANYOBJS)
	       + ((INT64) sizeof (LC_COPYAREA_ONEOBJ) + extra_size_per_obj) * num_objs);
  max_area_size = (INT64) INT_MAX - db_network_page_size ();
  if (area_size > max_area_size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, (int) max_area_size,
	      (int) MIN (area_size, INT_MAX));
      return false;
    }

  return true;
}

/*
 * net_check_packed_lockset - check the counts of a lockset that the client packed with locator_pack_lockset ()
 *
 * return: true if the counts are valid, false otherwise (the error is set)
 *
 *   packed(in): packed lockset received from the client
 *   packed_size(in): size of the packed lockset
 *
 * NOTE: locator_allocate_and_unpack_lockset () allocates the lockset for max_reqobjs objects and classes, then unpacks
 *       num_classes_of_reqobjs classes and num_reqobjs objects into it. Check that they fit in the lockset and in the
 *       packed lockset, and that the size of the lockset does not overflow. xlocator_fetch_lockset () then starts from
 *       the processed counts and looks up the class of each object by class_index, so check them too.
 */
static bool
net_check_packed_lockset (const char *packed, int packed_size)
{
  /* locator_allocate_lockset () computes the size of the lockset in int */
  const int max_reqobjs_limit =
	  (int) ((INT_MAX - sizeof (LC_LOCKSET)) / (sizeof (LC_LOCKSET_CLASSOF) + sizeof (LC_LOCKSET_REQOBJ)));
  int max_reqobjs, num_reqobjs, num_reqobjs_processed, num_classes, num_classes_processed;
  int class_index, num_unknown_classes;
  const char *ptr;
  int i;

  /* header of 9 ints, see locator_unpack_lockset_header (): first_fetch_lockset_call, max_reqobjs, num_reqobjs,
   * num_reqobjs_processed, reqobj_inst_lock, reqobj_class_lock, num_classes_of_reqobjs,
   * num_classes_of_reqobjs_processed, quit_on_errors */
  if (!net_check_request_remaining (packed, packed_size, packed, OR_INT_SIZE * 9))
    {
      return false;
    }

  max_reqobjs = OR_GET_INT (packed + OR_INT_SIZE);
  num_reqobjs = OR_GET_INT (packed + OR_INT_SIZE * 2);
  num_reqobjs_processed = OR_GET_INT (packed + OR_INT_SIZE * 3);
  num_classes = OR_GET_INT (packed + OR_INT_SIZE * 6);
  num_classes_processed = OR_GET_INT (packed + OR_INT_SIZE * 7);

  /* the classes and the objects are stored in arrays of max_reqobjs */
  if (max_reqobjs < 0 || max_reqobjs > max_reqobjs_limit)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, max_reqobjs_limit, max_reqobjs);
      return false;
    }
  if (num_reqobjs < 0 || num_reqobjs > max_reqobjs)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, max_reqobjs, num_reqobjs);
      return false;
    }
  if (num_classes < 0 || num_classes > max_reqobjs)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, max_reqobjs, num_classes);
      return false;
    }

  /* -1 means the first call, and then xlocator_fetch_lockset () sets both processed counts to 0 */
  if (num_reqobjs_processed != -1)
    {
      if (num_reqobjs_processed < 0 || num_reqobjs_processed > num_reqobjs)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, num_reqobjs, num_reqobjs_processed);
	  return false;
	}
      if (num_classes_processed < 0 || num_classes_processed > num_classes)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, num_classes, num_classes_processed);
	  return false;
	}
    }

  /* classes and objects, see locator_unpack_lockset_classes () and locator_unpack_lockset_objects () */
  if (!net_check_request_remaining (packed, packed_size, packed + OR_INT_SIZE * 9,
				    (INT64) num_classes * (OR_OID_SIZE + OR_INT_SIZE)
				    + (INT64) num_reqobjs * (OR_OID_SIZE + OR_INT_SIZE * 2)))
    {
      return false;
    }

  /* each object is an OID, a chn and class_index. class_index is -1 when the class of the object is not known. */
  num_unknown_classes = 0;
  ptr = packed + OR_INT_SIZE * 9 + num_classes * (OR_OID_SIZE + OR_INT_SIZE);
  for (i = 0; i < num_reqobjs; i++)
    {
      class_index = OR_GET_INT (ptr + OR_OID_SIZE + OR_INT_SIZE);
      if (class_index < -1 || class_index >= num_classes)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, num_classes, class_index);
	  return false;
	}
      if (class_index == -1)
	{
	  num_unknown_classes++;
	}
      ptr += OR_OID_SIZE + OR_INT_SIZE * 2;
    }

  /* on the first call, locator_find_lockset_missing_class_oids () adds the class of each object of an unknown class to
   * the classes, which hold max_reqobjs. The client adds a class only for an object of a known class. */
  if (num_reqobjs_processed == -1 && (INT64) num_classes + num_unknown_classes > max_reqobjs)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, max_reqobjs,
	      num_classes + num_unknown_classes);
      return false;
    }

  return true;
}

/*
 * net_check_packed_lockhint - check the counts of a lockhint that the client packed with locator_pack_lockhint ()
 *
 * return: true if the counts are valid, false otherwise (the error is set)
 *
 *   packed(in): packed lockhint received from the client
 *   packed_size(in): size of the packed lockhint
 *
 * NOTE: locator_allocate_and_unpack_lockhint () allocates the lockhint for max_classes classes, then unpacks
 *       num_classes classes into it. Check that they fit in the lockhint and in the packed lockhint, and that the
 *       size of the lockhint does not overflow. xlocator_fetch_lockhint_classes () then starts from
 *       num_classes_processed, so check it too.
 */
static bool
net_check_packed_lockhint (const char *packed, int packed_size)
{
  /* locator_allocate_lockhint () computes the size of the lockhint in int */
  const int max_classes_limit = (int) ((INT_MAX - sizeof (LC_LOCKHINT)) / sizeof (LC_LOCKHINT_CLASS));
  int max_classes, num_classes, num_classes_processed;

  /* header of 4 ints, see locator_unpack_lockhint_header (): max_classes, num_classes, num_classes_processed,
   * quit_on_errors */
  if (!net_check_request_remaining (packed, packed_size, packed, OR_INT_SIZE * 4))
    {
      return false;
    }

  max_classes = OR_GET_INT (packed);
  num_classes = OR_GET_INT (packed + OR_INT_SIZE);
  num_classes_processed = OR_GET_INT (packed + OR_INT_SIZE * 2);

  if (max_classes < 0 || max_classes > max_classes_limit)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, max_classes_limit, max_classes);
      return false;
    }
  if (num_classes < 0 || num_classes > max_classes)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, max_classes, num_classes);
      return false;
    }

  /* -1 means the first call, and then xlocator_fetch_lockhint_classes () sets it to 0 */
  if (num_classes_processed < -1 || num_classes_processed > num_classes)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, num_classes, num_classes_processed);
      return false;
    }

  /* classes, see locator_unpack_lockhint_classes () */
  return net_check_request_remaining (packed, packed_size, packed + OR_INT_SIZE * 4,
				      (INT64) num_classes * (OR_OID_SIZE + OR_INT_SIZE * 3));
}

/*
 * net_check_packed_oid_set - check an oid set that the client packed with locator_pack_oid_set ()
 *
 * return: true if the oid set is valid, false otherwise (the error is set)
 *
 *   request(in): start of the request buffer
 *   reqlen(in): length of the request buffer
 *   ptr(in): current read position in the request buffer, where the oid set starts
 *
 * NOTE: locator_unpack_oid_set_to_new () trusts the counts in the request. Since the server packs the oid set back
 *       into the same request buffer, the whole oid set must lie within the request.
 */
static bool
net_check_packed_oid_set (const char *request, int reqlen, const char *ptr)
{
  int num_classes, num_oids;
  int c;

  if (!net_check_request_remaining (request, reqlen, ptr, OR_INT_SIZE))
    {
      return false;
    }
  num_classes = OR_GET_INT (ptr);
  ptr += OR_INT_SIZE;
  if (num_classes < 0)
    {
      /* 0 is the smallest valid value */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0, num_classes);
      return false;
    }

  /* every class takes some bytes, so the loop ends at the end of the request at the latest */
  for (c = 0; c < num_classes; c++)
    {
      if (!net_check_request_remaining (request, reqlen, ptr, OR_OID_SIZE + OR_HFID_SIZE + OR_INT_SIZE))
	{
	  return false;
	}
      num_oids = OR_GET_INT (ptr + OR_OID_SIZE + OR_HFID_SIZE);
      ptr += OR_OID_SIZE + OR_HFID_SIZE + OR_INT_SIZE;
      if (!net_check_request_count (request, reqlen, ptr, num_oids, INT_MAX, OR_OID_SIZE + OR_INT_SIZE, 1))
	{
	  return false;
	}
      ptr += num_oids * (OR_OID_SIZE + OR_INT_SIZE);
    }

  return true;
}

/*
 * slocator_repl_force - process log applier's request to replicate data
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_repl_force (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int size = 0, packed_size = 0;
  int success;
  LC_COPYAREA *copy_area = NULL, *reply_copy_area = NULL;
  char *ptr;
  int csserror;
  OR_ALIGNED_BUF (NET_COPY_AREA_SENDRECV_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int content_size;
  char *content_ptr = NULL, *new_content_ptr = NULL;
  char *reply_content_ptr = NULL;
  int num_objs;
  char *packed_desc = NULL;
  int packed_desc_size;
  LC_COPYAREA_MANYOBJS *mobjs, *reply_mobjs;
  char *desc_ptr = NULL;
  int desc_size;

  if (!net_check_request_remaining (request, reqlen, request, NET_COPY_AREA_SENDRECV_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &num_objs);
  ptr = or_unpack_int (ptr, &packed_desc_size);
  ptr = or_unpack_int (ptr, &content_size);

  /* the reply copy area below has OR_INT_SIZE more per object */
  if (!net_check_copyarea_sizes (num_objs, packed_desc_size, content_size, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  /* the client sends at least one object, and every object carries its key. xlocator_repl_force () needs the reply
   * copy area, which is made only when there is content. */
  if (num_objs == 0 || content_size == 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 1, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  csserror = 0;

  copy_area = locator_recv_allocate_copyarea (num_objs, &content_ptr, content_size);
  if (copy_area)
    {
      if (num_objs > 0)
	{
	  csserror = css_receive_data_from_client (thread_p->conn_entry, rid, &packed_desc, &packed_size);
	}

      if (csserror)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  goto exit_on_error;
	}
      else if (packed_size != packed_desc_size)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, packed_desc_size, packed_size);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  goto exit_on_error;
	}
      else
	{
	  locator_unpack_copy_area_descriptor (num_objs, copy_area, packed_desc, -1);
	  mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (copy_area);

	  if (content_size > 0)
	    {
	      csserror = css_receive_data_from_client (thread_p->conn_entry, rid, &new_content_ptr, &size);

	      if (new_content_ptr != NULL)
		{
		  /* the copy area has room for content_size bytes only */
		  if (!csserror && size == content_size)
		    {
		      memcpy (content_ptr, new_content_ptr, size);
		    }
		  thread_p->release_packet (new_content_ptr);
		  new_content_ptr = NULL;
		}

	      if (csserror)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
		  css_send_abort_to_client (thread_p->conn_entry, rid);
		  goto exit_on_error;
		}

	      if (size != content_size)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, content_size, size);
		  css_send_abort_to_client (thread_p->conn_entry, rid);
		  goto exit_on_error;
		}

	      /* make copy_area (estimated size) to report errors */
	      reply_copy_area =
		      locator_recv_allocate_copyarea (num_objs, &reply_content_ptr, content_size + OR_INT_SIZE * num_objs);
	      if (reply_copy_area == NULL)
		{
		  assert (er_errid () != NO_ERROR);
		  css_send_abort_to_client (thread_p->conn_entry, rid);
		  goto exit_on_error;
		}
	      reply_mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (reply_copy_area);
	      reply_mobjs->num_objs = 0;
	    }

	  success = xlocator_repl_force (thread_p, copy_area, &reply_copy_area);

	  /*
	   * Send the descriptor and content to handle errors
	   */

	  num_objs =
		  locator_send_copy_area (reply_copy_area, &reply_content_ptr, &content_size, &desc_ptr, &desc_size, true);

	  ptr = or_pack_int (reply, num_objs);
	  ptr = or_pack_int (ptr, desc_size);
	  ptr = or_pack_int (ptr, content_size);
	  ptr = or_pack_int (ptr, success);

	  if (success != NO_ERROR && success != ER_LC_PARTIALLY_FAILED_TO_FLUSH)
	    {
	      (void) return_error_to_client (thread_p, rid);
	    }

	  if (!desc_size && desc_ptr)
	    {
	      shmem_heap_free (desc_ptr);
	      desc_ptr = NULL;
	    }
	  if (!content_size && reply_copy_area)
	    {
	      locator_free_copy_area (reply_copy_area);
	      reply_copy_area = NULL;
	      reply_content_ptr = NULL;
	    }

	  auto deleter = [desc_ptr, reply_copy_area]() noexcept
	  {
	    if (reply_copy_area)
	      {
		locator_free_copy_area (reply_copy_area);
	      }
	    if (desc_ptr)
	      {
		shmem_heap_free (desc_ptr);
	      }
	  };
	  css_send_reply_and_2_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
					       desc_ptr, desc_size, reply_content_ptr, content_size, std::move (deleter));
	}
    }

  if (packed_desc)
    {
      thread_p->release_packet (packed_desc);
      packed_desc = NULL;
    }
  if (copy_area != NULL)
    {
      locator_free_copy_area (copy_area);
    }
  return ;

exit_on_error:
  if (packed_desc)
    {
      thread_p->release_packet (packed_desc);
      packed_desc = NULL;
    }
  if (copy_area != NULL)
    {
      locator_free_copy_area (copy_area);
    }
  if (reply_copy_area != NULL)
    {
      locator_free_copy_area (reply_copy_area);
    }
  if (desc_ptr)
    {
      shmem_heap_free (desc_ptr);
      desc_ptr = NULL;
    }

  return;
}

/*
 * slocator_force -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_force (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int received_size = 0, packed_size = 0;
  int success;
  LC_COPYAREA *copy_area = NULL;
  char *ptr;
  int csserror;
  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int content_size;
  char *content_ptr = NULL, *new_content_ptr = NULL;
  int num_objs;
  char *packed_desc = NULL;
  int packed_desc_size;
  int multi_update_flags;
  LC_COPYAREA_MANYOBJS *mobjs;
  int i, num_ignore_error_list;
  int ignore_error_list[-ER_LAST_ERROR];

  /* num_objs, multi_update_flags, packed_desc_size, content_size and num_ignore_error_list */
  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE * 5))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &num_objs);
  ptr = or_unpack_int (ptr, &multi_update_flags);
  ptr = or_unpack_int (ptr, &packed_desc_size);
  ptr = or_unpack_int (ptr, &content_size);

  ptr = or_unpack_int (ptr, &num_ignore_error_list);
  if (!net_check_request_count (request, reqlen, ptr, num_ignore_error_list, DIM (ignore_error_list), OR_INT_SIZE, 1)
      || !net_check_copyarea_sizes (num_objs, packed_desc_size, content_size, 0))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  for (i = 0; i < num_ignore_error_list; i++)
    {
      ptr = or_unpack_int (ptr, &ignore_error_list[i]);
    }

  csserror = 0;

  /* receive the descriptor and the content before allocating the copy area, so that a failed allocation leaves no
   * packet of this request unread and can be replied with an error */
  if (num_objs > 0)
    {
      csserror = css_receive_data_from_client (thread_p->conn_entry, rid, &packed_desc, &packed_size);
      if (csserror)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  goto end;
	}
    }
  if (packed_size != packed_desc_size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, packed_desc_size, packed_size);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      goto end;
    }

  if (content_size > 0)
    {
      csserror = css_receive_data_from_client (thread_p->conn_entry, rid, &new_content_ptr, &received_size);
      if (csserror)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  goto end;
	}
      if (received_size != content_size)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, content_size, received_size);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  goto end;
	}
    }

  copy_area = locator_recv_allocate_copyarea (num_objs, &content_ptr, content_size);
  if (copy_area == NULL)
    {
      /* every packet of this request was read; the failed allocation has set the error */
      assert (er_errid () != NO_ERROR);
      success = er_errid ();
      ptr = or_pack_int (reply, success);
      ptr = or_pack_int (ptr, 0);
      ptr = or_pack_int (ptr, 0);
      (void) return_error_to_client (thread_p, rid);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      goto end;
    }

  if (new_content_ptr != NULL)
    {
      /* the copy area has room for content_size bytes, and received_size is content_size */
      memcpy (content_ptr, new_content_ptr, received_size);
      thread_p->release_packet (new_content_ptr);
      new_content_ptr = NULL;
    }

  locator_unpack_copy_area_descriptor (num_objs, copy_area, packed_desc, -1);
  mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (copy_area);
  mobjs->multi_update_flags = multi_update_flags;

  success = xlocator_force (thread_p, copy_area, num_ignore_error_list, ignore_error_list);

  /*
   * Send the descriptor part since some information about the objects
   * (e.g., OIDs) may be send back to client.
   * Don't need to send the content since it is not updated.
   */

  locator_pack_copy_area_descriptor (num_objs, copy_area, packed_desc, packed_desc_size);
  ptr = or_pack_int (reply, success);
  ptr = or_pack_int (ptr, packed_desc_size);
  ptr = or_pack_int (ptr, 0);

  if (success != NO_ERROR && success != ER_LC_PARTIALLY_FAILED_TO_FLUSH)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (!packed_desc_size && packed_desc)
    {
      thread_p->conn_entry->release_packet (packed_desc);
      packed_desc = NULL;
    }

  {
    auto deleter = [conn = thread_p->conn_entry, packed_desc]() noexcept
    {
      if (packed_desc)
	{
	  conn->release_packet (packed_desc);
	}
    };
    css_send_reply_and_2_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
					 packed_desc, packed_desc_size, NULL, 0, std::move (deleter));
  }
  /* the deleter owns it now */
  packed_desc = NULL;

end:
  if (new_content_ptr != NULL)
    {
      thread_p->release_packet (new_content_ptr);
      new_content_ptr = NULL;
    }
  if (packed_desc)
    {
      thread_p->release_packet (packed_desc);
      packed_desc = NULL;
    }
  if (copy_area != NULL)
    {
      locator_free_copy_area (copy_area);
    }
}

/*
 * slocator_fetch_lockset -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_fetch_lockset (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  LC_COPYAREA *copy_area;
  LC_LOCKSET *lockset;
  OR_ALIGNED_BUF (NET_SENDRECV_BUFFSIZE + NET_COPY_AREA_SENDRECV_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *desc_ptr, *content_ptr;
  int desc_size, content_size;
  char *packed = NULL;
  int packed_size;
  char *ptr;
  bool first_call;
  int num_objs;
  int send_size;

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &packed_size);

  if (packed_size == 0 || css_receive_data_from_client (thread_p->conn_entry, rid, &packed, (int *) &packed_size))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      if (packed)
	{
	  thread_p->release_packet (packed);
	}
      return;
    }

  /* packed_size is now the size that was actually received */
  if (!net_check_packed_lockset (packed, packed_size))
    {
      if (packed != NULL)
	{
	  thread_p->release_packet (packed);
	}
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  lockset = locator_allocate_and_unpack_lockset (packed, packed_size, true, true, false);
  thread_p->release_packet (packed);

  if ((lockset == NULL) || (lockset->length <= 0))
    {
      (void) return_error_to_client (thread_p, rid);
      ptr = or_pack_int (reply, 0);
      ptr = or_pack_int (ptr, 0);
      ptr = or_pack_int (ptr, 0);
      ptr = or_pack_int (ptr, 0);
      ptr = or_pack_int (ptr, ER_FAILED);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      return;
    }

  first_call = true;
  do
    {
      desc_ptr = NULL;
      num_objs = 0;

      copy_area = NULL;
      success = xlocator_fetch_lockset (thread_p, lockset, &copy_area);

      if (success != NO_ERROR)
	{
	  (void) return_error_to_client (thread_p, rid);
	}

      send_size = locator_pack_lockset (lockset, first_call, false);
      if (send_size == 0)
	{
	  /* no memory for it. With success alone the client would lose its connection, and this loop would not end */
	  if (success == NO_ERROR)
	    {
	      (void) return_error_to_client (thread_p, rid);
	    }
	  success = ER_FAILED;
	  if (copy_area != NULL)
	    {
	      /* an error carries no objects: the client would take them for the part that is missing */
	      locator_free_copy_area (copy_area);
	      copy_area = NULL;
	    }
	}

      if (copy_area != NULL)
	{
	  num_objs = locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, true);
	}
      else
	{
	  desc_ptr = NULL;
	  desc_size = 0;
	  content_ptr = NULL;
	  content_size = 0;
	}

      /* Send sizes of databuffer and copy area (descriptor + content) */

      packed = lockset->packed;
      packed_size = lockset->packed_size;

      ptr = or_pack_int (reply, send_size);
      ptr = or_pack_int (ptr, num_objs);
      ptr = or_pack_int (ptr, desc_size);
      ptr = or_pack_int (ptr, content_size);

      ptr = or_pack_int (ptr, success);

      if (copy_area == NULL && lockset == NULL)
	{
	  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
	  if (desc_ptr)
	    {
	      shmem_heap_free (desc_ptr);
	      desc_ptr = NULL;
	    }
	}
      else
	{
	  if (!send_size && packed)
	    {
	      locator_free_packed (packed, packed_size);
	      packed = NULL;
	      lockset->packed = NULL;
	      lockset->packed_size = 0;
	    }
	  if (!desc_size && desc_ptr)
	    {
	      shmem_heap_free (desc_ptr);
	      desc_ptr = NULL;
	    }
	  if (!content_size && copy_area)
	    {
	      locator_free_copy_area (copy_area);
	      copy_area = NULL;
	      content_ptr = NULL;
	    }

	  auto free_reply = [packed, packed_size, copy_area, desc_ptr]() noexcept
	  {
	    if (packed)
	      {
		locator_free_packed (packed, packed_size);
	      }
	    if (copy_area)
	      {
		locator_free_copy_area (copy_area);
	      }
	    if (desc_ptr)
	      {
		shmem_heap_free (desc_ptr);
	      }
	  };
	  std::function<void ()> deleter;
	  if (!net_make_reply_deleter (deleter, free_reply))
	    {
	      lockset->packed = NULL;
	      lockset->packed_size = 0;
	      css_send_abort_to_client (thread_p->conn_entry, rid);
	      break;
	    }
	  css_send_reply_and_3_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), packed,
					       send_size, desc_ptr, desc_size, content_ptr, content_size, std::move (deleter));
	  lockset->packed = NULL;
	  lockset->packed_size = 0;
	}
      first_call = false;
    }
  while (send_size > 0 && copy_area && lockset
	 && ((lockset->num_classes_of_reqobjs > lockset->num_classes_of_reqobjs_processed)
	     || (lockset->num_reqobjs > lockset->num_reqobjs_processed)));
  if (lockset)
    {
      locator_free_lockset (lockset);
    }
}

/*
 * slocator_fetch_all_reference_lockset -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_fetch_all_reference_lockset (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID oid;
  int chn;
  LOCK lock;
  OID class_oid;
  int class_chn;
  int prune_level;
  int quit_on_errors;
  int success;
  LC_COPYAREA *copy_area;
  LC_LOCKSET *lockset;
  OR_ALIGNED_BUF (NET_SENDRECV_BUFFSIZE + NET_COPY_AREA_SENDRECV_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *desc_ptr = NULL;
  int desc_size;
  char *content_ptr;
  int content_size;
  char *ptr;
  int num_objs = 0;
  char *packed = NULL;
  int packed_size;
  int send_size = 0;

  ptr = or_unpack_oid (request, &oid);
  ptr = or_unpack_int (ptr, &chn);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &class_chn);
  ptr = or_unpack_lock (ptr, &lock);
  ptr = or_unpack_int (ptr, &quit_on_errors);
  ptr = or_unpack_int (ptr, &prune_level);

  lockset = NULL;
  copy_area = NULL;

  success =
	  xlocator_fetch_all_reference_lockset (thread_p, &oid, chn, &class_oid, class_chn, lock, quit_on_errors, prune_level,
	      &lockset, &copy_area);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (lockset != NULL && lockset->length > 0)
    {
      send_size = locator_pack_lockset (lockset, true, true);

      packed = lockset->packed;
      packed_size = lockset->packed_size;

      if (!packed)
	{
	  (void) return_error_to_client (thread_p, rid);
	  success = ER_FAILED;
	  if (copy_area != NULL)
	    {
	      /* an error carries no objects: the client would take them for the part that is missing */
	      locator_free_copy_area (copy_area);
	      copy_area = NULL;
	    }
	}
    }

  if (copy_area != NULL)
    {
      num_objs = locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, true);
    }
  else
    {
      desc_ptr = NULL;
      desc_size = 0;
      content_ptr = NULL;
      content_size = 0;
    }

  /* Send sizes of databuffer and copy area (descriptor + content) */

  ptr = or_pack_int (reply, send_size);
  ptr = or_pack_int (ptr, num_objs);
  ptr = or_pack_int (ptr, desc_size);
  ptr = or_pack_int (ptr, content_size);

  ptr = or_pack_int (ptr, success);

  if (copy_area == NULL && lockset == NULL)
    {
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }
  else
    {
      if (!send_size && lockset)
	{
	  locator_free_lockset (lockset);
	  lockset = NULL;
	  packed = NULL;
	}
      if (!desc_size && desc_ptr)
	{
	  shmem_heap_free (desc_ptr);
	  desc_ptr = NULL;
	}
      if (!content_size && copy_area)
	{
	  locator_free_copy_area (copy_area);
	  copy_area = NULL;
	  content_ptr = NULL;
	}

      auto free_reply = [copy_area, desc_ptr, lockset]() noexcept
      {
	if (copy_area)
	  {
	    locator_free_copy_area (copy_area);
	  }
	if (desc_ptr)
	  {
	    shmem_heap_free (desc_ptr);
	  }
	if (lockset)
	  {
	    locator_free_lockset (lockset);
	  }
      };
      std::function<void ()> deleter;
      if (!net_make_reply_deleter (deleter, free_reply))
	{
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  return;
	}
      css_send_reply_and_3_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), packed,
					   send_size, desc_ptr, desc_size, content_ptr, content_size, std::move (deleter));
    }
}

/*
 * slocator_find_class_oid -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_find_class_oid (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  LC_FIND_CLASSNAME found;
  char *classname;
  OID class_oid;
  LOCK lock;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_OID_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_string_nocopy (request, &classname);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_lock (ptr, &lock);

  found = xlocator_find_class_oid (thread_p, classname, &class_oid, lock);

  if (found == LC_CLASSNAME_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, found);
  ptr = or_pack_oid (ptr, &class_oid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_reserve_classnames -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_reserve_classnames (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  LC_FIND_CLASSNAME reserved = LC_CLASSNAME_ERROR;
  int num_classes;
  char **classnames;
  OID *class_oids;
  char *ptr;
  int i;
  int malloc_size;
  char *malloc_area;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &num_classes);

  /* each class is a string and an OID. The string takes at least its length word. */
  if (!net_check_request_count (request, reqlen, ptr, num_classes, (int) (INT_MAX / (sizeof (char *) + sizeof (OID))),
				OR_INT_SIZE + OR_OID_SIZE, 1))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  malloc_size = ((sizeof (char *) + sizeof (OID)) * num_classes);
  malloc_area = (char *) db_private_alloc (thread_p, malloc_size);
  if (malloc_area != NULL)
    {
      classnames = (char **) malloc_area;
      class_oids = (OID *) ((char *) malloc_area + (sizeof (char *) * num_classes));
      for (i = 0; i < num_classes; i++)
	{
	  ptr = or_unpack_string_nocopy (ptr, &classnames[i]);
	  ptr = or_unpack_oid (ptr, &class_oids[i]);
	}
      reserved = xlocator_reserve_class_names (thread_p, num_classes, (const char **) classnames, class_oids);
    }

  if (reserved == LC_CLASSNAME_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, reserved);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  if (malloc_area)
    {
      db_private_free_and_init (thread_p, malloc_area);
    }
}

/*
 * slocator_get_reserved_class_name_oid () - Send to client whether class name was
 *					reserved by it.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 * rid (in)      : ??
 * request (in)  : Request data.
 * reqlen (in)   : Request.
 */
void
slocator_get_reserved_class_name_oid (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *classname;
  OID class_oid = OID_INITIALIZER;
  OR_ALIGNED_BUF (OR_OID_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int error = NO_ERROR;

  (void) or_unpack_string_nocopy (request, &classname);

  error = xlocator_get_reserved_class_name_oid (thread_p, classname, &class_oid);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      (void) return_error_to_client (thread_p, rid);
    }
  else
    {
      assert (!OID_ISNULL (&class_oid));
    }
  (void) or_pack_oid (reply, &class_oid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_delete_class_name -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_delete_class_name (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *classname;
  LC_FIND_CLASSNAME deleted;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_string_nocopy (request, &classname);

  deleted = xlocator_delete_class_name (thread_p, classname);
  if (deleted == LC_CLASSNAME_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, deleted);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_rename_class_name -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_rename_class_name (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *oldname, *newname;
  OID class_oid;
  LC_FIND_CLASSNAME renamed;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_string_nocopy (request, &oldname);
  ptr = or_unpack_string_nocopy (ptr, &newname);
  ptr = or_unpack_oid (ptr, &class_oid);

  renamed = xlocator_rename_class_name (thread_p, oldname, newname, &class_oid);
  if (renamed == LC_CLASSNAME_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, renamed);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_assign_oid -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_assign_oid (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  HFID hfid;
  int expected_length;
  OID class_oid, perm_oid;
  char *classname;
  int success;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_OID_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_hfid (request, &hfid);
  ptr = or_unpack_int (ptr, &expected_length);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_string_nocopy (ptr, &classname);

  success = ((xlocator_assign_oid (thread_p, &hfid, &perm_oid, expected_length, &class_oid, classname) == NO_ERROR)
	     ? NO_ERROR : ER_FAILED);
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, success);
  ptr = or_pack_oid (ptr, &perm_oid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sqst_server_get_statistics -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sqst_server_get_statistics (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID classoid;
  unsigned int timestamp;
  char *ptr;
  char *buffer;
  int buffer_length;
  int error = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_oid (request, &classoid);
  ptr = or_unpack_int (ptr, (int *) &timestamp);

  buffer = xstats_get_statistics_from_server (thread_p, &classoid, timestamp, &buffer_length);
  if (buffer == NULL && buffer_length < 0)
    {
      (void) return_error_to_client (thread_p, rid);
      error = (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
      buffer_length = 0;
    }

  /* no statistics and no error: the client has the latest ones */
  ptr = or_pack_int (reply, buffer_length);
  (void) or_pack_int (ptr, error);

  auto deleter = [buffer]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), buffer,
				     buffer_length, std::move (deleter));
}

/*
 * sqst_histogram_build_by_reservoir - server handler: build a column histogram by a
 *   single full heap scan + reservoir sampling, returning the blob + exact null frequency.
 */
void
sqst_histogram_build_by_reservoir (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID class_oid;
  HFID hfid;
  int max_buckets = 0, sample_size = 0, attr_cnt = 0;
  int i;
  char *ptr;
  char *send_buf = NULL;
  int send_len = 0;
  int status = NO_ERROR;
  int with_fullscan = 0;
  INT64 sample_seed = 0;
  ATTR_ID *attr_ids = NULL;
  DB_TYPE *attr_types = NULL;
  double *null_freqs = NULL;
  char **blobs = NULL;
  int *blob_lens = NULL;
  INT64 *ndvs = NULL;
  int *attr_unique = NULL;
  INT64 total_rows = 0;
  INT64 pages_seen = 0, pages_kept = 0;
  CLASS_ATTR_NDV parts = CLASS_ATTR_NDV_INITIALIZER;
  int part_values = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  /* fixed request header size, INCLUDING the alignment padding or_pack_int64 () inserts
   * before the seed: OID + 3 ints, aligned up to MAX_ALIGNMENT, + int64 + attr_cnt int.
   * Without the padding a 4-byte-short packet passes the check and attr_cnt is read past
   * the end of the receive buffer. */
  const int fixed_request_size =
	  DB_ALIGN (OR_OID_SIZE + 3 * OR_INT_SIZE, MAX_ALIGNMENT) + OR_INT64_SIZE + OR_INT_SIZE;

  if (reqlen < fixed_request_size)
    {
      /* short packet: the fixed header must be length-checked before it is unpacked */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      status = ER_OBJ_INVALID_ARGUMENTS;
      (void) return_error_to_client (thread_p, rid);
      goto send;
    }

  ptr = or_unpack_oid (request, &class_oid);
  ptr = or_unpack_int (ptr, &max_buckets);
  ptr = or_unpack_int (ptr, &sample_size);
  ptr = or_unpack_int (ptr, &with_fullscan);
  ptr = or_unpack_int64 (ptr, &sample_seed);
  ptr = or_unpack_int (ptr, &attr_cnt);

  if (attr_cnt <= 0
      || (INT64) fixed_request_size + (INT64) attr_cnt * (3 * OR_INT_SIZE) > (INT64) reqlen)
    {
      /* also rejects a corrupt/hostile attr_cnt whose per-column triples could not possibly fit in
       * the received request -- prevents unpacking past the request buffer and absurd allocations */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      status = ER_OBJ_INVALID_ARGUMENTS;
      (void) return_error_to_client (thread_p, rid);
      goto send;
    }

  attr_ids = (ATTR_ID *) db_private_alloc (thread_p, sizeof (ATTR_ID) * attr_cnt);
  attr_types = (DB_TYPE *) db_private_alloc (thread_p, sizeof (DB_TYPE) * attr_cnt);
  null_freqs = (double *) db_private_alloc (thread_p, sizeof (double) * attr_cnt);
  blobs = (char **) db_private_alloc (thread_p, sizeof (char *) * attr_cnt);
  blob_lens = (int *) db_private_alloc (thread_p, sizeof (int) * attr_cnt);
  ndvs = (INT64 *) db_private_alloc (thread_p, sizeof (INT64) * attr_cnt);
  attr_unique = (int *) db_private_alloc (thread_p, sizeof (int) * attr_cnt);
  if (blobs != NULL)
    {
      /* cleanup frees blobs[i]; a partial allocation failure below would otherwise hand
       * uninitialized garbage pointers to db_private_free */
      memset (blobs, 0, sizeof (char *) * attr_cnt);
    }
  if (attr_ids == NULL || attr_types == NULL || null_freqs == NULL || blobs == NULL || blob_lens == NULL
      || ndvs == NULL || attr_unique == NULL)
    {
      status = ER_OUT_OF_VIRTUAL_MEMORY;
      (void) return_error_to_client (thread_p, rid);
      goto cleanup;
    }
  for (i = 0; i < attr_cnt; i++)
    {
      int id = 0, t = 0, uq = 0;
      ptr = or_unpack_int (ptr, &id);
      ptr = or_unpack_int (ptr, &t);
      ptr = or_unpack_int (ptr, &uq);
      attr_ids[i] = (ATTR_ID) id;
      attr_types[i] = (DB_TYPE) t;
      attr_unique[i] = uq;
      blobs[i] = NULL;
      blob_lens[i] = 0;
      null_freqs[i] = 0.0;
    }

  if (heap_get_class_hfid (thread_p, &class_oid, &hfid, NULL) != NO_ERROR)
    {
      status = ER_FAILED;
      (void) return_error_to_client (thread_p, rid);
      goto cleanup;
    }

  /* TODO(CBRD-26936 follow-up): enforce per-class authorization on the server here.
   * The client SQL/API paths (do_update_histogram/do_drop_histogram, do_update_stats) already
   * check AU_ALTER + AU_SELECT before issuing this request, so no legitimate client bypasses it.
   * A client crafting the raw request directly, however, could pass a class OID it lacks rights
   * on and infer that class's data distribution (MCV values, bucket bounds) or trigger repeated
   * full scans. CUBRID authorization is client-side only (the server has no au_ layer and even
   * DBA checks are passed as client-computed flags), so closing this needs a new server-side
   * _db_auth reader that evaluates owner / direct grant / PUBLIC / DBA for (current user,
   * class_oid) -- deferred to a dedicated security follow-up PR. */

  status = xhistogram_build_multi_by_fullscan_reservoir (thread_p, &class_oid, &hfid, attr_ids, attr_types,
	   attr_unique, attr_cnt, max_buckets, sample_size, with_fullscan != 0, (UINT64) sample_seed, null_freqs,
	   blobs, blob_lens, ndvs, &total_rows, &pages_seen, &pages_kept, &parts);
  if (status != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      goto cleanup;
    }

  /* reply var-data (8-byte items first for natural alignment):
   *   total_rows (int64), pages_seen (int64), pages_kept (int64) -- realized scan coverage, so
   *   the client trace can report whether sampling actually happened -- part_cnt (int64), then
   *   attr_cnt NDV (int64), STATS_PARTITION_NDV_SIZE (attr_cnt) values for each partition (int64),
   *   attr_cnt null_frequency (double), part_cnt class OIDs, attr_cnt blob_length (int), then the
   *   blobs concatenated in column order. */
  part_values = parts.part_cnt * STATS_PARTITION_NDV_SIZE (attr_cnt);
  send_len = (4 + attr_cnt + part_values) * OR_INT64_SIZE + attr_cnt * OR_DOUBLE_SIZE + parts.part_cnt * OR_OID_SIZE
	     + attr_cnt * OR_INT_SIZE;
  for (i = 0; i < attr_cnt; i++)
    {
      if (blob_lens[i] > 0)
	{
	  send_len += blob_lens[i];
	}
    }
  send_buf = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, (size_t) send_len);
  if (send_buf != NULL)
    {
      char *sp = send_buf;
      sp = or_pack_int64 (sp, total_rows);
      sp = or_pack_int64 (sp, pages_seen);
      sp = or_pack_int64 (sp, pages_kept);
      sp = or_pack_int64 (sp, parts.part_cnt);
      for (i = 0; i < attr_cnt; i++)
	{
	  sp = or_pack_int64 (sp, ndvs[i]);
	}
      for (i = 0; i < part_values; i++)
	{
	  sp = or_pack_int64 (sp, parts.part_ndv[i]);
	}
      for (i = 0; i < attr_cnt; i++)
	{
	  sp = or_pack_double (sp, null_freqs[i]);
	}
      for (i = 0; i < parts.part_cnt; i++)
	{
	  sp = or_pack_oid (sp, &parts.part_oids[i]);
	}
      for (i = 0; i < attr_cnt; i++)
	{
	  sp = or_pack_int (sp, blob_lens[i] > 0 ? blob_lens[i] : 0);
	}
      for (i = 0; i < attr_cnt; i++)
	{
	  if (blob_lens[i] > 0 && blobs[i] != NULL)
	    {
	      memcpy (sp, blobs[i], (size_t) blob_lens[i]);
	      sp += blob_lens[i];
	    }
	}
    }
  else
    {
      /* reply buffer allocation failed: return an explicit error instead of a zero-length reply,
       * which the client would otherwise accept as "no data" and silently keep a stale histogram. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) send_len);
      status = ER_OUT_OF_VIRTUAL_MEMORY;
      (void) return_error_to_client (thread_p, rid);
      send_len = 0;
    }

cleanup:
  stats_free_partition_ndv (&parts);
  if (blobs != NULL)
    {
      for (i = 0; i < attr_cnt; i++)
	{
	  if (blobs[i] != NULL)
	    {
	      db_private_free_and_init (thread_p, blobs[i]);
	    }
	}
      db_private_free_and_init (thread_p, blobs);
    }
  if (attr_ids != NULL)
    {
      db_private_free_and_init (thread_p, attr_ids);
    }
  if (attr_types != NULL)
    {
      db_private_free_and_init (thread_p, attr_types);
    }
  if (null_freqs != NULL)
    {
      db_private_free_and_init (thread_p, null_freqs);
    }
  if (blob_lens != NULL)
    {
      db_private_free_and_init (thread_p, blob_lens);
    }
  if (ndvs != NULL)
    {
      db_private_free_and_init (thread_p, ndvs);
    }
  if (attr_unique != NULL)
    {
      db_private_free_and_init (thread_p, attr_unique);
    }

send:
  /* protocol: net_client_request2 requires the FIRST int of the reply to be the length of
   * the variable-length data block that follows */
  ptr = or_pack_int (reply, send_len);
  ptr = or_pack_int (ptr, status);

  {
    auto deleter = [send_buf]() noexcept
    {
      if (send_buf != NULL)
	{
	  shmem_heap_free (send_buf);
	}
    };
    css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), send_buf,
				       send_len, std::move (deleter));
  }
}

/*
 * slog_checkpoint -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slog_checkpoint (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  log_wakeup_checkpoint_daemon ();

  /* just send back a dummy message */
  (void) or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * slogtb_has_updated -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slogtb_has_updated (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int has_updated;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  has_updated = logtb_has_updated (thread_p);

  (void) or_pack_int (reply, has_updated);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}
#endif /* ENABLE_UNUSED_FUNCTION */
/*
 * slogtb_set_interrupt -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slogtb_set_interrupt (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int set;

  (void) or_unpack_int (request, &set);
  xlogtb_set_interrupt (thread_p, set);

  /*
   *  No reply expected...
   */
}

/*
 * slogtb_set_suppress_repl_on_transaction -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slogtb_set_suppress_repl_on_transaction (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int set;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &set);
  xlogtb_set_suppress_repl_on_transaction (thread_p, set);

  /* always success */
  (void) or_pack_int (reply, NO_ERROR);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slogtb_reset_wait_msecs -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slogtb_reset_wait_msecs (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int wait_msecs;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &wait_msecs);

  wait_msecs = xlogtb_reset_wait_msecs (thread_p, wait_msecs);

  (void) or_pack_int (reply, wait_msecs);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slogtb_reset_isolation -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slogtb_reset_isolation (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int isolation, error_code;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_int (request, &isolation);

  error_code = (int) xlogtb_reset_isolation (thread_p, (TRAN_ISOLATION) isolation);

  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, error_code);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slogpb_dump_stat -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slogpb_dump_stat (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int send_size;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &buffer_size);

  buffer = (char *) db_private_alloc (NULL, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("logpb_dump_stat_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (NULL, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());

  xlogpb_dump_stat (outfp);
  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }
  fclose (outfp);
  db_private_free_and_init (NULL, buffer);
}

/*
 * slog_find_lob_locator -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slog_find_lob_locator (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *locator;
  /*ES_URI real_locator;*/
  std::byte *real_locator;
  int real_loc_size;
  LOB_LOCATOR_STATE state;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  (void) or_unpack_string_nocopy (request, &locator);

  real_locator = static_cast<std::byte *> (shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, ES_MAX_URI_LEN + 1));
  if (real_locator == NULL)
    {
      state = LOB_UNKNOWN;
      real_loc_size = 0;
      (void) return_error_to_client (thread_p, rid);
    }
  else
    {
      state = xtx_find_lob_locator (thread_p, locator, (char *) real_locator);
      real_loc_size = strlen ((char *) real_locator) + 1;
    }

  ptr = or_pack_int (reply, real_loc_size);
  (void) or_pack_int (ptr, (int) state);

  auto deleter = [real_locator]() noexcept
  {
    if (real_locator != NULL)
      {
	shmem_heap_free (real_locator);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
				     (char *) real_locator,
				     real_loc_size, std::move (deleter));
}

/*
 * slog_add_lob_locator -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slog_add_lob_locator (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *locator;
  LOB_LOCATOR_STATE state;
  int tmp_int, error;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &locator);
  ptr = or_unpack_int (ptr, &tmp_int);
  state = (LOB_LOCATOR_STATE) tmp_int;

  error = xtx_add_lob_locator (thread_p, locator, state);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  or_pack_int (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slog_change_state_of_locator -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slog_change_state_of_locator (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *locator, *new_locator;
  LOB_LOCATOR_STATE state;
  int tmp_int, error;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &locator);
  ptr = or_unpack_string_nocopy (ptr, &new_locator);
  ptr = or_unpack_int (ptr, &tmp_int);
  state = (LOB_LOCATOR_STATE) tmp_int;

  error = xtx_change_state_of_locator (thread_p, locator, new_locator, state);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  or_pack_int (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slog_drop_lob_locator -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slog_drop_lob_locator (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *locator;
  int error;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &locator);

  error = xtx_drop_lob_locator (thread_p, locator);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  or_pack_int (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

void
slog_supplement_statement (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr, *start_ptr;

  int ddl_type;
  int obj_type;
  OID classoid;
  OID oid;
  char *stmt_text;

  char *supplemental_data;
  int data_len;
  LOG_TDES *tdes;

  /* CAS and Server are able to have different parameter value, when broker restarted with changed parameter value */
  if (prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG) == 1)
    {
      ptr = or_unpack_int (request, &ddl_type);
      ptr = or_unpack_int (ptr, &obj_type);

      ptr = or_unpack_oid (ptr, &classoid);
      ptr = or_unpack_oid (ptr, &oid);

      or_unpack_string_nocopy (ptr, &stmt_text);

      /* ddl_type | obj_type | class OID | OID | stmt_text len | stmt_text */
      data_len =
	      OR_INT_SIZE + OR_INT_SIZE + OR_OID_SIZE + OR_OID_SIZE + OR_INT_SIZE + or_packed_string_length (stmt_text, NULL);

      supplemental_data = (char *) db_private_alloc (thread_p, data_len + MAX_ALIGNMENT);
      if (supplemental_data == NULL)
	{
	  success = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto end;
	}

      ptr = start_ptr = supplemental_data;

      ptr = or_pack_int (ptr, ddl_type);
      ptr = or_pack_int (ptr, obj_type);
      ptr = or_pack_oid (ptr, &classoid);
      ptr = or_pack_oid (ptr, &oid);
      ptr = or_pack_int (ptr, strlen (stmt_text));
      ptr = or_pack_string (ptr, stmt_text);

      data_len = ptr - start_ptr;

      success = log_prior_reserve_record (thread_p, data_len);
      if (success != NO_ERROR)
	{
	  db_private_free_and_init (thread_p, supplemental_data);
	  goto end;
	}

      tdes = LOG_FIND_CURRENT_TDES (thread_p);

      if (!tdes->has_supplemental_log)
	{
	  log_append_supplemental_info (thread_p, LOG_SUPPLEMENT_TRAN_USER, strlen (tdes->client.get_db_user ()),
					tdes->client.get_db_user ());
	  tdes->has_supplemental_log = true;
	}

      log_append_supplemental_info (thread_p, LOG_SUPPLEMENT_DDL, data_len, (void *) supplemental_data);

      db_private_free_and_init (thread_p, supplemental_data);
    }

end:
  (void) or_pack_int (reply, success);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sacl_reload -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sacl_reload (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  error = xacl_reload (thread_p);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sacl_dump -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sacl_dump (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int send_size;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &buffer_size);

  buffer = (char *) db_private_alloc (thread_p, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("acl_dump_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());
  xacl_dump (thread_p, outfp);
  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }
  fclose (outfp);
  db_private_free_and_init (thread_p, buffer);
}

/*
 * slock_dump -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slock_dump (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int is_contention;
  int send_size;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_int (request, &buffer_size);
  ptr = or_unpack_int (ptr, &is_contention);

  buffer = (char *) db_private_alloc (thread_p, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("lock_dump_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());

  xlock_dump (thread_p, outfp, is_contention);
  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size, TIMEOUT_INFINITE);
    }
  fclose (outfp);
  db_private_free_and_init (thread_p, buffer);
}

/*
 * shf_create -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
shf_create (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  HFID hfid;
  char *ptr;
  OID class_oid;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_HFID_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int reuse_oid = 0;

  ptr = or_unpack_hfid (request, &hfid);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &reuse_oid);

  error = xheap_create (thread_p, &hfid, &class_oid, (bool) reuse_oid);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_errcode (reply, error);
  ptr = or_pack_hfid (ptr, &hfid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * shf_destroy -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
shf_destroy (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
#if defined(ENABLE_UNUSED_FUNCTION)
  int error;
  HFID hfid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_hfid (request, &hfid);

  error = xheap_destroy (thread_p, &hfid, NULL);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
#endif /* ENABLE_UNUSED_FUNCTION */
}

/*
 * shf_destroy_when_new -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
shf_destroy_when_new (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  HFID hfid;
  OID class_oid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_hfid (request, &hfid);
  ptr = or_unpack_oid (ptr, &class_oid);

  error = xheap_destroy_newly_created (thread_p, &hfid, &class_oid);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * shf_heap_reclaim_addresses -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
shf_heap_reclaim_addresses (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  HFID hfid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = NULL;

  if (boot_can_compact (thread_p) == false)
    {
      (void) or_pack_errcode (reply, ER_COMPACTDB_ALREADY_STARTED);

      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

      return;
    }

  ptr = or_unpack_hfid (request, &hfid);

  error = xheap_reclaim_addresses (thread_p, &hfid);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_errcode (reply, error);
  if (css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply)) != NO_ERROR)
    {
      boot_compact_stop (thread_p);
    }

}

/*
 * shf_get_maxslotted_reclength -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
shf_get_maxslotted_reclength (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int maxslotted_reclength;

  (void) xheap_get_maxslotted_reclength (maxslotted_reclength);

  reply = OR_ALIGNED_BUF_START (a_reply);
  (void) or_pack_int (reply, maxslotted_reclength);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sfile_apply_tde_to_class_files -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sfile_apply_tde_to_class_files (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  char *ptr;
  OID class_oid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_oid (request, &class_oid);

  error = xfile_apply_tde_to_class_files (thread_p, &class_oid);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

void
stde_get_data_keys (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int area_size = -1;
  char *reply, *area, *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  int err = NO_ERROR;

  reply = OR_ALIGNED_BUF_START (a_reply);

  if (!tde_is_loaded ())
    {
      (void) return_error_to_client (thread_p, rid);
      area = NULL;
      area_size = 0;
      err = ER_TDE_CIPHER_IS_NOT_LOADED;
    }
  else
    {
      area_size = 3 * or_packed_stream_length (TDE_DATA_KEY_LENGTH);

      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, area_size);
      if (area == NULL)
	{
	  (void) return_error_to_client (thread_p, rid);
	  area_size = 0;
	}
      else
	{
	  ptr = or_pack_stream (area, (char *) tde_Cipher.data_keys.perm_key, TDE_DATA_KEY_LENGTH);
	  ptr = or_pack_stream (ptr, (char *) tde_Cipher.data_keys.temp_key, TDE_DATA_KEY_LENGTH);
	  ptr = or_pack_stream (ptr, (char *) tde_Cipher.data_keys.log_key, TDE_DATA_KEY_LENGTH);
	}
    }

  ptr = or_pack_int (reply, area_size);
  ptr = or_pack_int (ptr, err);

  auto deleter = [area]() noexcept
  {
    if (area != NULL)
      {
	shmem_heap_free (area);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area, area_size,
				     std::move (deleter));
}

/*
 * stde_is_loaded -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stde_is_loaded (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_pack_int (reply, tde_is_loaded ());
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stde_get_mk_file_path -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stde_get_mk_file_path (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char mk_path[PATH_MAX] = { 0, };
  int pathlen = 0;
  int area_size = -1;
  char *reply, *area, *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  int err = NO_ERROR;

  reply = OR_ALIGNED_BUF_START (a_reply);

  tde_make_keys_file_fullname (mk_path, boot_db_full_name (), false);

  area_size = or_packed_string_length (mk_path, &pathlen);

  area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, area_size);
  if (area == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      area_size = 0;
    }
  else
    {
      ptr = or_pack_string_with_length (area, (char *) mk_path, pathlen);
    }

  ptr = or_pack_int (reply, area_size);
  ptr = or_pack_int (ptr, err);

  auto deleter = [area]() noexcept
  {
    if (area != NULL)
      {
	shmem_heap_free (area);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area, area_size,
				     std::move (deleter));
}

/*
 * stde_get_set_mk_info -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stde_get_mk_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  char *ptr;
  int mk_index;
  time_t created_time, set_time;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE + OR_BIGINT_SIZE + OR_BIGINT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  error = xtde_get_mk_info (thread_p, &mk_index, &created_time, &set_time);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_errcode (reply, error);
  ptr = or_pack_int (ptr, mk_index);
  ptr = or_pack_int64 (ptr, created_time);
  ptr = or_pack_int64 (ptr, set_time);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stde_change_mk_on_server -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stde_change_mk_on_server (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  char *ptr;
  int mk_index;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_int (request, &mk_index);

  error = xtde_change_mk_without_flock (thread_p, mk_index);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_commit -
 *
 * return:
 *
 *   thrd(in):
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_commit (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  TRAN_STATE state;
  int xretain_lock;
  bool retain_lock, should_conn_reset = false;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int row_count = DB_ROW_COUNT_NOT_SET;
  int n_query_ids = 0, i = 0;
  QUERY_ID query_id;

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE * 3))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &xretain_lock);
  ptr = or_unpack_int (ptr, &row_count);

  /* First end deferred queries */
  ptr = or_unpack_int (ptr, &n_query_ids);
  if (!net_check_request_count (request, reqlen, ptr, n_query_ids, INT_MAX, OR_PTR_SIZE, PTR_ALIGNMENT))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }
  for (i = 0; i < n_query_ids; i++)
    {
      ptr = or_unpack_ptr (ptr, &query_id);
      if (query_id > 0)
	{
	  (void) xqmgr_end_query (thread_p, query_id);
	}
    }

  retain_lock = (bool) xretain_lock;

  /* set row count */
  xsession_set_row_count (thread_p, row_count);

  state = stran_server_commit_internal (thread_p, rid, retain_lock, &should_conn_reset);

  ptr = or_pack_int (reply, (int) state);
  ptr = or_pack_int (ptr, (int) should_conn_reset);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_abort -
 *
 * return:
 *
 *   thrd(in):
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_abort (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  TRAN_STATE state;
  bool should_conn_reset = false, has_updated;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  has_updated = logtb_has_updated (thread_p);

  state = stran_server_abort_internal (thread_p, rid, &should_conn_reset);

  ptr = or_pack_int (reply, state);
  ptr = or_pack_int (ptr, (int) should_conn_reset);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_has_updated -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_has_updated (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int has_updated;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  has_updated = xtran_server_has_updated (thread_p);

  (void) or_pack_int (reply, has_updated);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_start_topop -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_start_topop (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  LOG_LSA topop_lsa;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  success = (xtran_server_start_topop (thread_p, &topop_lsa) == NO_ERROR) ? NO_ERROR : ER_FAILED;
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, success);
  ptr = or_pack_log_lsa (ptr, &topop_lsa);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_end_topop -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_end_topop (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  TRAN_STATE state;
  LOG_LSA topop_lsa;
  int xresult;
  LOG_RESULT_TOPOP result;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  (void) or_unpack_int (request, &xresult);
  result = (LOG_RESULT_TOPOP) xresult;

  state = xtran_server_end_topop (thread_p, result, &topop_lsa);

  ptr = or_pack_int (reply, (int) state);
  ptr = or_pack_log_lsa (ptr, &topop_lsa);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_savepoint -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_savepoint (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  char *savept_name;
  LOG_LSA topop_lsa;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &savept_name);

  success = (xtran_server_savepoint (thread_p, savept_name, &topop_lsa) == NO_ERROR) ? NO_ERROR : ER_FAILED;
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, success);
  ptr = or_pack_log_lsa (ptr, &topop_lsa);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_partial_abort -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_partial_abort (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  TRAN_STATE state;
  char *savept_name;
  LOG_LSA savept_lsa;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &savept_name);

  /* for the reasons stran_server_commit_internal () gives: the savepoint may predate the stream */
  if (session_has_stream_session (thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
	      "rollback to a savepoint inside an open stream session");
      state = TRAN_ACTIVE;
      LSA_SET_NULL (&savept_lsa);
    }
  else
    {
      state = xtran_server_partial_abort (thread_p, savept_name, &savept_lsa);
    }
  if (state != TRAN_UNACTIVE_ABORTED)
    {
      /* Likely the abort failed.. somehow */
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, (int) state);
  ptr = or_pack_log_lsa (ptr, &savept_lsa);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_is_active_and_has_updated -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_is_active_and_has_updated (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int isactive_has_updated;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  isactive_has_updated = xtran_server_is_active_and_has_updated (thread_p);

  (void) or_pack_int (reply, isactive_has_updated);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_wait_server_active_trans -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_wait_server_active_trans (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int status;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  status = xtran_wait_server_active_trans (thread_p);

  (void) or_pack_int (reply, status);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_is_blocked -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_is_blocked (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int tran_index;
  bool blocked;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &tran_index);

  blocked = xtran_is_blocked (thread_p, tran_index);

  (void) or_pack_int (reply, blocked ? 1 : 0);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_set_global_tran_info -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_set_global_tran_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  int gtrid;
  void *info;
  int size;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &gtrid);

  if (css_receive_data_from_client (thread_p->conn_entry, rid, (char **) &info, (int *) &size))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  success = (xtran_server_set_global_tran_info (thread_p, gtrid, info, size) == NO_ERROR) ? NO_ERROR : ER_FAILED;
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  if (info != NULL)
    {
      thread_p->release_packet (info);
    }
}

/*
 * stran_server_get_global_tran_info -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_get_global_tran_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  int gtrid;
  void *buffer;
  int size;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply), *ptr;

  ptr = or_unpack_int (request, &gtrid);
  ptr = or_unpack_int (ptr, &size);

  buffer = shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, size);
  if (buffer == NULL)
    {
      shmem_set_alloc_error (ARG_FILE_LINE, size);
      (void) return_error_to_client (thread_p, rid);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  success = (xtran_server_get_global_tran_info (thread_p, gtrid, buffer, size) == NO_ERROR) ? NO_ERROR : ER_FAILED;
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      /* no data goes with the reply: a buffer must not be sent with size 0 (css_send_reply_and_data_to_client) */
      shmem_heap_free (buffer);
      buffer = NULL;
      size = 0;
    }

  ptr = or_pack_int (reply, size);
  ptr = or_pack_int (ptr, success);

  auto deleter = [buffer]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), (char *) buffer,
				     size, std::move (deleter));
}

/*
 * stran_server_2pc_start -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_2pc_start (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int gtrid = NULL_TRANID;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  gtrid = xtran_server_2pc_start (thread_p);
  if (gtrid < 0)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, gtrid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_2pc_prepare -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_2pc_prepare (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  TRAN_STATE state = TRAN_UNACTIVE_UNKNOWN;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  state = xtran_server_2pc_prepare (thread_p);
  if (state != TRAN_UNACTIVE_2PC_PREPARE && state != TRAN_UNACTIVE_COMMITTED)
    {
      /* the prepare failed. */
      (void) return_error_to_client_internal (thread_p, rid, state == TRAN_UNACTIVE_ABORTED
					      || state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS);
    }

  (void) or_pack_int (reply, state);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_2pc_recovery_prepared -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_2pc_recovery_prepared (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int count, *gtrids, size, i;
  const int max_size = (INT_MAX - OR_INT_SIZE) / OR_INT_SIZE;
  int reply_size;
  char *reply, *ptr;

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  (void) or_unpack_int (request, &size);

  /* size is the number of ids the client can receive. The reply size computed from it in int must not overflow. */
  if (size < 0 || size > max_size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, max_size, size);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  gtrids = (int *) db_private_alloc (thread_p, sizeof (int) * size);
  if (gtrids == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  count = xtran_server_2pc_recovery_prepared (thread_p, gtrids, size);
  if (count < 0 || count > size)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  reply_size = OR_INT_SIZE + (OR_INT_SIZE * size);
  reply = (char *) db_private_alloc (thread_p, reply_size);
  if (reply == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, gtrids);
      return;
    }
  (void) memset (reply, 0, reply_size);
  ptr = or_pack_int (reply, count);
  for (i = 0; i < count; i++)
    {
      ptr = or_pack_int (ptr, gtrids[i]);
    }
  css_send_data_to_client (thread_p->conn_entry, rid, reply, reply_size);

  db_private_free_and_init (thread_p, gtrids);
  db_private_free_and_init (thread_p, reply);
}

/*
 * stran_server_2pc_attach_global_tran -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_2pc_attach_global_tran (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int gtrid;
  int tran_index;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &gtrid);

  tran_index = xtran_server_2pc_attach_global_tran (thread_p, gtrid);
  if (tran_index == NULL_TRAN_INDEX)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, tran_index);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_server_2pc_prepare_global_tran -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_server_2pc_prepare_global_tran (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  TRAN_STATE state;
  int gtrid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &gtrid);

  state = xtran_server_2pc_prepare_global_tran (thread_p, gtrid);
  if (state != TRAN_UNACTIVE_2PC_PREPARE && state != TRAN_UNACTIVE_COMMITTED)
    {
      /* Likely the prepare failed.. somehow */
      (void) return_error_to_client_internal (thread_p, rid, state == TRAN_UNACTIVE_ABORTED
					      || state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS);
    }

  (void) or_pack_int (reply, state);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_lock_rep_read -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_lock_rep_read (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int lock_rr_tran;
  int success;

  ptr = request;
  ptr = or_unpack_int (ptr, &lock_rr_tran);

  success = xtran_lock_rep_read (thread_p, (LOCK) lock_rr_tran);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_initialize_server -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_initialize_server (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  css_send_abort_to_client (thread_p->conn_entry, rid);
}

/*
 * sboot_register_client -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_register_client (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int xint;
  BOOT_CLIENT_CREDENTIAL client_credential;
  BOOT_SERVER_CREDENTIAL server_credential;
  int tran_index, client_lock_wait;
  TRAN_ISOLATION client_isolation;
  TRAN_STATE tran_state;
  int area_size, strlen1, strlen2, strlen3, strlen4;
  char *reply, *area, *ptr;
  packing_unpacker unpacker;

  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;

  reply = OR_ALIGNED_BUF_START (a_reply);

  memset (&server_credential, 0, sizeof (server_credential));

  unpacker.set_buffer (request, (size_t) reqlen);
  unpacker.unpack_all (client_credential, client_lock_wait, xint);
  client_isolation = (TRAN_ISOLATION) xint;

  tran_index = xboot_register_client (thread_p, &client_credential, client_lock_wait, client_isolation, &tran_state,
				      &server_credential);
  if (tran_index == NULL_TRAN_INDEX)
    {
      (void) return_error_to_client (thread_p, rid);
      area = NULL;
      area_size = 0;
    }
  else
    {
      area_size = (OR_INT_SIZE	/* tran_index */
		   + OR_INT_SIZE	/* tran_state */
		   + or_packed_string_length (server_credential.db_full_name, &strlen1)	/* db_full_name */
		   + or_packed_string_length (server_credential.host_name, &strlen2)	/* host_name */
		   + or_packed_string_length (server_credential.lobfile_path, &strlen3)	/* lobfile_path */
		   + OR_INT_SIZE	/* process_id */
		   + OR_OID_SIZE	/* root_class_oid */
		   + OR_HFID_SIZE	/* root_class_hfid */
		   + OR_INT_SIZE	/* page_size */
		   + OR_INT_SIZE	/* log_page_size */
		   + OR_FLOAT_SIZE	/* disk_compatibility */
		   + OR_INT_SIZE	/* ha_server_state */
		   + OR_INT_SIZE	/* db_charset */
		   + or_packed_string_length (server_credential.db_lang, &strlen4) /* db_lang */ );

      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, area_size);
      if (area == NULL)
	{
	  (void) return_error_to_client (thread_p, rid);
	  area_size = 0;
	}
      else
	{
	  ptr = or_pack_int (area, tran_index);
	  ptr = or_pack_int (ptr, (int) tran_state);
	  ptr = or_pack_string_with_length (ptr, server_credential.db_full_name, strlen1);
	  ptr = or_pack_string_with_length (ptr, server_credential.host_name, strlen2);
	  ptr = or_pack_string_with_length (ptr, server_credential.lobfile_path, strlen3);
	  ptr = or_pack_int (ptr, server_credential.process_id);
	  ptr = or_pack_oid (ptr, &server_credential.root_class_oid);
	  ptr = or_pack_hfid (ptr, &server_credential.root_class_hfid);
	  ptr = or_pack_int (ptr, (int) server_credential.page_size);
	  ptr = or_pack_int (ptr, (int) server_credential.log_page_size);
	  ptr = or_pack_float (ptr, server_credential.disk_compatibility);
	  ptr = or_pack_int (ptr, (int) server_credential.ha_server_state);
	  ptr = or_pack_int (ptr, server_credential.db_charset);
	  ptr = or_pack_string_with_length (ptr, server_credential.db_lang, strlen4);
	}
    }

  ptr = or_pack_int (reply, area_size);

  auto deleter = [area]() noexcept
  {
    if (area != NULL)
      {
	shmem_heap_free (area);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area, area_size,
				     std::move (deleter));
}

/*
 * sboot_notify_unregister_client -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_notify_unregister_client (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  CSS_CONN_ENTRY *conn;
  int tran_index;
  int success = NO_ERROR;
  int r;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &tran_index);

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
      if (thread_p == NULL)
	{
	  return;
	}
    }
  conn = thread_p->conn_entry;
  assert (conn != NULL);

  /* There's an interesting race condition among client, worker thread and connection handler.
   * Please find CBRD-21375 for detail.
   *
   * It is important to synchronize worker thread with connection handler to avoid the race condition.
   * To change conn->status and send reply to client should be atomic.
   * Otherwise, connection handler may disconnect the connection and it prevents client from receiving the reply.
   */
  r = rmutex_lock (thread_p, &conn->rmutex);
  assert (r == NO_ERROR);

  xboot_notify_unregister_client (thread_p, tran_index);

  (void) or_pack_int (reply, success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  r = rmutex_unlock (thread_p, &conn->rmutex);
  assert (r == NO_ERROR);
}

/*
 * sboot_backup -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_backup (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  char *backup_path;
  FILEIO_BACKUP_LEVEL backup_level;
  int delete_unneeded_logarchives;
  char *backup_verbose_file;
  int num_threads;
  FILEIO_ZIP_METHOD zip_method;
  FILEIO_ZIP_LEVEL zip_level;
  int skip_activelog;
  int sleep_msecs;
  int separate_keys;

  ptr = or_unpack_string_nocopy (request, &backup_path);
  ptr = or_unpack_int (ptr, (int *) &backup_level);
  ptr = or_unpack_int (ptr, &delete_unneeded_logarchives);
  ptr = or_unpack_string_nocopy (ptr, &backup_verbose_file);
  ptr = or_unpack_int (ptr, &num_threads);
  ptr = or_unpack_int (ptr, (int *) &zip_method);
  ptr = or_unpack_int (ptr, (int *) &zip_level);
  ptr = or_unpack_int (ptr, (int *) &skip_activelog);
  ptr = or_unpack_int (ptr, (int *) &sleep_msecs);
  ptr = or_unpack_int (ptr, (int *) &separate_keys);

  success =
	  xboot_backup (thread_p, backup_path, backup_level, delete_unneeded_logarchives, backup_verbose_file, num_threads,
			zip_method, zip_level, skip_activelog, sleep_msecs, separate_keys);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  /*
   * To indicate results we really only need 2 ints, but the remote
   * bo and callback routine was expecting to receive 3 ints.
   */
  ptr = or_pack_int (reply, (int) END_CALLBACK);
  ptr = or_pack_int (ptr, success);
  ptr = or_pack_int (ptr, 0xEEABCDFFL);	/* padding, not used */

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_add_volume_extension -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_add_volume_extension (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  DBDEF_VOL_EXT_INFO ext_info;
  int tmp;
  VOLID volid;
  char *unpack_char;		/* to suppress warning */

  ptr = or_unpack_string_nocopy (request, &unpack_char);
  ext_info.path = unpack_char;
  ptr = or_unpack_string_nocopy (ptr, &unpack_char);
  ext_info.name = unpack_char;
  ptr = or_unpack_string_nocopy (ptr, &unpack_char);
  ext_info.comments = unpack_char;
  ptr = or_unpack_int (ptr, &ext_info.max_npages);
  ptr = or_unpack_int (ptr, &ext_info.max_writesize_in_sec);
  ptr = or_unpack_int (ptr, &tmp);
  ext_info.purpose = (DB_VOLPURPOSE) tmp;
  ptr = or_unpack_int (ptr, &tmp);
  ext_info.overwrite = (bool) tmp;
  ptr = or_unpack_int (ptr, &tmp);
  ext_info.voltype = (DB_VOLTYPE) tmp;

  volid = xboot_add_volume_extension (thread_p, &ext_info);

  if (volid == NULL_VOLID)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, (int) volid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_check_db_consistency -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_check_db_consistency (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int check_flag;
  int num = 0, i;
  OID *oids = NULL;
  BTID index_btid;

  if (request == NULL)
    {
      check_flag = CHECKDB_ALL_CHECK_EXCEPT_PREV_LINK;
    }
  else
    {
      if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE * 2))
	{
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  return;
	}

      ptr = or_unpack_int (request, &check_flag);
      ptr = or_unpack_int (ptr, &num);

      /* num OIDs and a BTID follow */
      if (!net_check_request_count (request, reqlen, ptr, num, INT_MAX, OR_OID_SIZE, 1)
	  || !net_check_request_remaining (request, reqlen, ptr + num * OR_OID_SIZE, OR_BTID_ALIGNED_SIZE))
	{
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  return;
	}

      oids = (OID *) db_private_alloc (thread_p, sizeof (OID) * num);
      if (oids == NULL)
	{
	  success = ER_FAILED;
	  goto function_exit;
	}
      for (i = 0; i < num; i++)
	{
	  ptr = or_unpack_oid (ptr, &oids[i]);
	}
      ptr = or_unpack_btid (ptr, &index_btid);
    }

  success = xboot_check_db_consistency (thread_p, check_flag, oids, num, &index_btid);
  success = success == NO_ERROR ? NO_ERROR : ER_FAILED;
  db_private_free_and_init (thread_p, oids);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

function_exit:
  /*
   * To indicate results we really only need 2 ints, but the remote
   * bo and callback routine was expecting to receive 3 ints.
   */
  ptr = or_pack_int (reply, (int) END_CALLBACK);
  ptr = or_pack_int (ptr, success);
  ptr = or_pack_int (ptr, 0xEEABCDFFL);	/* padding, not used */
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_find_number_permanent_volumes -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_find_number_permanent_volumes (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int nvols;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  nvols = xboot_find_number_permanent_volumes (thread_p);

  (void) or_pack_int (reply, nvols);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_find_number_temp_volumes -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_find_number_temp_volumes (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int nvols;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  nvols = xboot_find_number_temp_volumes (thread_p);

  (void) or_pack_int (reply, nvols);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_find_last_permanent -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_find_last_permanent (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  VOLID volid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  volid = xboot_find_last_permanent (thread_p);

  (void) or_pack_int (reply, (int) volid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_find_last_temp -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_find_last_temp (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int nvols;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  nvols = xboot_find_last_temp (thread_p);

  (void) or_pack_int (reply, nvols);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_change_ha_mode -
 */
void
sboot_change_ha_mode (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int req_state, force, timeout;
  HA_SERVER_STATE state;
  DB_INFO *db;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_int (request, &req_state);
  state = (HA_SERVER_STATE) req_state;
  ptr = or_unpack_int (ptr, &force);
  ptr = or_unpack_int (ptr, &timeout);

  if (state > HA_SERVER_STATE_IDLE && state < HA_SERVER_STATE_DEAD)
    {
      if (css_change_ha_server_state (thread_p, state, force, timeout, false) != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_FROM_SERVER, 1, "Cannot change server HA mode");
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  /* it is good chance to call 'css_set_ha_num_of_hosts' */
	  db = cfg_find_db (boot_db_name ());
	  if (db != NULL)
	    {
	      css_set_ha_num_of_hosts (db->num_hosts);
	      cfg_free_directory (db);
	    }
	}
    }

  state = css_ha_server_state ();
  or_pack_int (reply, (int) state);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_notify_ha_log_applier_state -
 */
void
sboot_notify_ha_log_applier_state (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int i, status;
  HA_LOG_APPLIER_STATE state;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_int (request, &i);
  state = (HA_LOG_APPLIER_STATE) i;

  if (state >= HA_LOG_APPLIER_STATE_UNREGISTERED && state <= HA_LOG_APPLIER_STATE_ERROR)
    {
      status = css_notify_ha_log_applier_state (thread_p, state);
      if (status != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_FROM_SERVER, 1, "Error in log applier state");
	  (void) return_error_to_client (thread_p, rid);
	}
    }
  else
    {
      status = ER_FAILED;
    }
  or_pack_int (reply, status);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sqst_update_statistics -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sqst_update_statistics (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error, with_fullscan;
  int part_cnt = 0;
  OID classoid;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  CLASS_ATTR_NDV class_attr_ndv = CLASS_ATTR_NDV_INITIALIZER;

  if (reqlen < OR_INT_SIZE)
    {
      /* short packet: the fixed header must be length-checked before it is unpacked */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      error = ER_OBJ_INVALID_ARGUMENTS;
      (void) return_error_to_client (thread_p, rid);
      goto send;
    }

  ptr = or_unpack_int (request, &class_attr_ndv.attr_cnt);

  if (class_attr_ndv.attr_cnt < 0
      || (INT64) OR_INT_SIZE + (INT64) sizeof (ATTR_NDV) * ((INT64) class_attr_ndv.attr_cnt + 1)
      + OR_OID_SIZE + 2 * OR_INT_SIZE > (INT64) reqlen)
    {
      /* the body must fit in the received request: attr_cnt + 1 (id, ndv) entries followed by the
       * class OID, the fullscan flag and the number of partitions (the sender sizes the request with sizeof (ATTR_NDV) per
       * entry, an upper bound of the wire cost). Also rejects a corrupt/hostile attr_cnt whose
       * entries could not possibly fit -- prevents unpacking past the request buffer and absurd
       * allocations below. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      error = ER_OBJ_INVALID_ARGUMENTS;
      (void) return_error_to_client (thread_p, rid);
      goto send;
    }

  class_attr_ndv.attr_ndv = (ATTR_NDV *) db_private_alloc (thread_p, sizeof (ATTR_NDV) * (class_attr_ndv.attr_cnt + 1));
  if (class_attr_ndv.attr_ndv == NULL)
    {
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      (void) return_error_to_client (thread_p, rid);
      goto send;
    }

  for (int i = 0; i < class_attr_ndv.attr_cnt + 1; i++)
    {
      ptr = or_unpack_int (ptr, &class_attr_ndv.attr_ndv[i].id);
      ptr = or_unpack_int64 (ptr, &class_attr_ndv.attr_ndv[i].ndv);
    }
  /* the trailing sentinel entry's ndv carries the row count of the caller's scan */
  class_attr_ndv.total_rows = class_attr_ndv.attr_ndv[class_attr_ndv.attr_cnt].ndv;
  ptr = or_unpack_oid (ptr, &classoid);
  ptr = or_unpack_int (ptr, &with_fullscan);
  ptr = or_unpack_int (ptr, &part_cnt);

  if (part_cnt != 0)
    {
      const INT64 value_cnt = (INT64) part_cnt * STATS_PARTITION_NDV_SIZE ((INT64) class_attr_ndv.attr_cnt);

      if (part_cnt < 0
	  || (INT64) (ptr - request) + (INT64) part_cnt * OR_OID_SIZE + (INT64) MAX_ALIGNMENT
	  + value_cnt * OR_INT64_SIZE > (INT64) reqlen)
	{
	  /* the values of the partitions must fit in the received request too */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
	  error = ER_OBJ_INVALID_ARGUMENTS;
	  (void) return_error_to_client (thread_p, rid);
	  goto send;
	}
      error = stats_alloc_partition_ndv (&class_attr_ndv, part_cnt, class_attr_ndv.attr_cnt);
      if (error != NO_ERROR)
	{
	  (void) return_error_to_client (thread_p, rid);
	  goto send;
	}
      for (int i = 0; i < part_cnt; i++)
	{
	  ptr = or_unpack_oid (ptr, &class_attr_ndv.part_oids[i]);
	}
      for (INT64 i = 0; i < value_cnt; i++)
	{
	  ptr = or_unpack_int64 (ptr, &class_attr_ndv.part_ndv[i]);
	}
    }

  error =
	  xstats_update_statistics (thread_p, &classoid, (with_fullscan ? STATS_WITH_FULLSCAN : STATS_WITH_SAMPLING),
				    &class_attr_ndv);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

send:
  (void) or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  if (class_attr_ndv.attr_ndv != NULL)
    {
      db_private_free_and_init (thread_p, class_attr_ndv.attr_ndv);
    }
  stats_free_partition_ndv (&class_attr_ndv);
}

/*
 * sqst_update_new_index_statistics - collect the statistics of the indexes that DDL made on a class
 *
 * return:
 *
 *   rid(in):
 *   request(in): class oid
 *   reqlen(in):
 */
void
sqst_update_new_index_statistics (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID class_oid;
  int error;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  if (!net_check_request_remaining (request, reqlen, request, OR_OID_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  (void) or_unpack_oid (request, &class_oid);
  error = xstats_update_new_index_statistics (thread_p, &class_oid);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sqst_log_stats_progress - write the progress of UPDATE STATISTICS ON ALL CLASSES to the event log
 *
 * return:
 *
 *   rid(in):
 *   request(in): class oid, phase, state, seq, total, class_ms, elapsed_ms, error
 *   reqlen(in):
 *
 * NOTE: the event log is written regardless of error_log_level, so the progress of a long run can be followed in
 *       production. Nothing here may fail the run: a failure to log is dropped.
 */
void
sqst_log_stats_progress (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID classoid;
  int phase, state, seq, total, class_ms, elapsed_ms, error;
  char *class_name = NULL;
  FILE *log_fp;
  int indent = 2;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  if (reqlen >= OR_OID_SIZE + OR_INT_SIZE * 7)
    {
      ptr = or_unpack_oid (request, &classoid);
      ptr = or_unpack_int (ptr, &phase);
      ptr = or_unpack_int (ptr, &state);
      ptr = or_unpack_int (ptr, &seq);
      ptr = or_unpack_int (ptr, &total);
      ptr = or_unpack_int (ptr, &class_ms);
      ptr = or_unpack_int (ptr, &elapsed_ms);
      ptr = or_unpack_int (ptr, &error);

      /* keep whatever the logging sets (e.g. the event log file cannot be reopened) away from the caller */
      er_stack_push ();

      if (heap_get_class_name (thread_p, &classoid, &class_name) != NO_ERROR)
	{
	  class_name = NULL;
	}

      log_fp = event_log_start (thread_p, "UPDATE_STATISTICS");
      if (log_fp != NULL)
	{
	  event_log_print_client_info (LOG_FIND_THREAD_TRAN_INDEX (thread_p), indent);
	  fprintf (log_fp, "%*cclass: %s\n", indent, ' ', class_name ? class_name : "*UNKNOWN-CLASS*");
	  if (state == STATS_PROGRESS_STARTED)
	    {
	      fprintf (log_fp, "%*cprogress: %s started %d/%d, elapsed: %.3f sec\n\n", indent, ' ',
		       phase == STATS_PROGRESS_HISTOGRAM ? "histogram" : "statistics", seq, total, elapsed_ms / 1000.0);
	    }
	  else
	    {
	      fprintf (log_fp, "%*cprogress: %s finished %d/%d, error: %d, time: %.3f sec, elapsed: %.3f sec\n\n",
		       indent, ' ', phase == STATS_PROGRESS_HISTOGRAM ? "histogram" : "statistics", seq, total, error,
		       class_ms / 1000.0, elapsed_ms / 1000.0);
	    }
	  event_log_end (thread_p);
	}

      if (class_name != NULL)
	{
	  shmem_free_and_init (class_name);
	}

      er_stack_pop ();
    }

  (void) or_pack_int (reply, NO_ERROR);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sbtree_add_index -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sbtree_add_index (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BTID btid;
  BTID *return_btid = NULL;
  TP_DOMAIN *key_type;
  OID class_oid;
  int attr_id, unique_pk;
  char *ptr;

  OR_ALIGNED_BUF (OR_INT_SIZE + OR_BTID_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_btid (request, &btid);
  ptr = or_unpack_domain (ptr, &key_type, 0);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &attr_id);
  ptr = or_unpack_int (ptr, &unique_pk);

  return_btid = xbtree_add_index (thread_p, &btid, key_type, &class_oid, attr_id, unique_pk, 0, 0, 0);
  if (return_btid == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      ptr = or_pack_int (reply, er_errid ());
    }
  else
    {
      ptr = or_pack_int (reply, NO_ERROR);
    }
  ptr = or_pack_btid (ptr, &btid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sbtree_load_index -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sbtree_load_index (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BTID btid;
  BTID *return_btid = NULL;
  OID *class_oids = NULL;
  HFID *hfids = NULL;
  int unique_pk, not_null_flag;
  OID fk_refcls_oid;
  BTID fk_refcls_pk_btid;
  char *bt_name, *fk_name;
  int n_classes, n_attrs, *attr_ids = NULL;
  int *attr_prefix_lengths = NULL;
  TP_DOMAIN *key_type;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2 + OR_BTID_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *pred_stream = NULL;
  int pred_stream_size = 0, expr_stream_size = 0;
  int pred_stream_received, expr_stream_received;
  int func_col_id = -1, func_attr_index_start = -1;
  int index_info_type;
  char *expr_stream = NULL;
  int csserror;
  int index_status = 0;
  int ib_thread_count = 0;

  if (!net_check_request_remaining (request, reqlen, request, OR_BTID_ALIGNED_SIZE + OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_btid (request, &btid);
  ptr = or_unpack_string_nocopy (ptr, &bt_name);
  ptr = or_unpack_domain (ptr, &key_type, 0);

  if (!net_check_request_remaining (request, reqlen, ptr, OR_INT_SIZE * 2))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (ptr, &n_classes);
  ptr = or_unpack_int (ptr, &n_attrs);

  /* n_classes OIDs, n_classes * n_attrs attribute ids, n_attrs prefix lengths for a single class and n_classes HFIDs
   * follow, and then unique_pk, not_null_flag, the OID and BTID of the referenced class and the length of fk_name.
   * Bounding each count by the request first keeps the size computed below in range. Since the attribute ids must
   * fit in the request, their number computed in int does not overflow either. An index has at least one class and
   * one attribute, and or_unpack_int_array () fails without an error for none. */
  if (n_classes < 1 || n_attrs < 1)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 1, (n_classes < 1) ? n_classes : n_attrs);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }
  if (!net_check_request_count (request, reqlen, ptr, n_classes, INT_MAX, OR_OID_SIZE + OR_HFID_SIZE, 1)
      || !net_check_request_count (request, reqlen, ptr, n_attrs, INT_MAX, OR_INT_SIZE, 1)
      || !net_check_request_remaining (request, reqlen, ptr,
				       (INT64) n_classes * (OR_OID_SIZE + OR_HFID_SIZE + (INT64) n_attrs * OR_INT_SIZE)
				       + (INT64) ((n_classes == 1) ? n_attrs : 0) * OR_INT_SIZE
				       + OR_INT_SIZE * 2 + OR_OID_SIZE + OR_BTID_ALIGNED_SIZE + OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_oid_array (ptr, n_classes, &class_oids);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      goto end;
    }

  ptr = or_unpack_int_array (ptr, (n_classes * n_attrs), &attr_ids);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      goto end;
    }

  if (n_classes == 1)
    {
      ptr = or_unpack_int_array (ptr, n_attrs, &attr_prefix_lengths);
      if (ptr == NULL)
	{
	  (void) return_error_to_client (thread_p, rid);
	  goto end;
	}
    }

  ptr = or_unpack_hfid_array (ptr, n_classes, &hfids);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      goto end;
    }

  ptr = or_unpack_int (ptr, &unique_pk);
  ptr = or_unpack_int (ptr, &not_null_flag);

  ptr = or_unpack_oid (ptr, &fk_refcls_oid);
  ptr = or_unpack_btid (ptr, &fk_refcls_pk_btid);
  ptr = or_unpack_string_nocopy (ptr, &fk_name);

  /* index_info_type, its fields (1 for a filter predicate, 3 for a function index), index_status and
   * ib_thread_count */
  if (!net_check_request_remaining (request, reqlen, ptr, OR_INT_SIZE))
    {
      (void) return_error_to_client (thread_p, rid);
      goto end;
    }
  ptr = or_unpack_int (ptr, &index_info_type);
  if (!net_check_request_remaining (request, reqlen, ptr,
				    OR_INT_SIZE * ((index_info_type == 0) ? 1 : (index_info_type == 1) ? 3 : 0)
				    + OR_INT_SIZE * 2))
    {
      (void) return_error_to_client (thread_p, rid);
      goto end;
    }
  switch (index_info_type)
    {
    case 0:
      ptr = or_unpack_int (ptr, &pred_stream_size);
      if (pred_stream_size > 0)
	{
	  csserror =
		  css_receive_data_from_client (thread_p->conn_entry, rid, (char **) &pred_stream, &pred_stream_received);
	  if (csserror)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	      css_send_abort_to_client (thread_p->conn_entry, rid);
	      goto end;
	    }
	  if (pred_stream_received != pred_stream_size)
	    {
	      /* the stream is unpacked with the size the client declared */
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, pred_stream_size,
		      pred_stream_received);
	      (void) return_error_to_client (thread_p, rid);
	      goto end;
	    }
	}
      break;

    case 1:
      ptr = or_unpack_int (ptr, &expr_stream_size);
      ptr = or_unpack_int (ptr, &func_col_id);
      ptr = or_unpack_int (ptr, &func_attr_index_start);

      if (expr_stream_size > 0)
	{
	  csserror =
		  css_receive_data_from_client (thread_p->conn_entry, rid, (char **) &expr_stream, &expr_stream_received);
	  if (csserror)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	      css_send_abort_to_client (thread_p->conn_entry, rid);
	      goto end;
	    }
	  if (expr_stream_received != expr_stream_size)
	    {
	      /* the stream is unpacked with the size the client declared */
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, expr_stream_size,
		      expr_stream_received);
	      (void) return_error_to_client (thread_p, rid);
	      goto end;
	    }
	}

      break;
    default:
      break;
    }

  ptr = or_unpack_int (ptr, &index_status);	/* Get index status. */
  ptr = or_unpack_int (ptr, &ib_thread_count);	/* Get thread count. */

  if (index_status == OR_ONLINE_INDEX_BUILDING_IN_PROGRESS)
    {
      return_btid =
	      xbtree_load_online_index (thread_p, &btid, bt_name, key_type, class_oids, n_classes, n_attrs, attr_ids,
					attr_prefix_lengths, hfids, unique_pk, not_null_flag, &fk_refcls_oid,
					&fk_refcls_pk_btid, fk_name, pred_stream, pred_stream_size, expr_stream,
					expr_stream_size, func_col_id, func_attr_index_start, ib_thread_count);
    }
  else
    {
      return_btid =
	      xbtree_load_index (thread_p, &btid, bt_name, key_type, class_oids, n_classes, n_attrs, attr_ids,
				 attr_prefix_lengths, hfids, unique_pk, not_null_flag, &fk_refcls_oid, &fk_refcls_pk_btid,
				 fk_name, pred_stream, pred_stream_size, expr_stream, expr_stream_size, func_col_id,
				 func_attr_index_start, ib_thread_count);
    }

  if (return_btid == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
    }

end:

  int err;

  if (return_btid == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      ptr = or_pack_int (reply, err);
    }
  else
    {
      err = NO_ERROR;
      ptr = or_pack_int (reply, err);
    }

  if (index_status == OR_ONLINE_INDEX_BUILDING_IN_PROGRESS)
    {
      // it may not be really necessary. it just help things don't go worse that client keep caching ex-lock.
      int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
      LOCK cls_lock = lock_get_object_lock (&class_oids[0], oid_Root_class_oid);

      // in case of shutdown, index loader might be interrupted and got error
      // otherwise, it should restore SCH_M_LOCK
      assert ((err != NO_ERROR && css_is_shutdowning_server ()) || cls_lock == SCH_M_LOCK);
      ptr = or_pack_int (ptr, (int) cls_lock);
    }
  else
    {
      ptr = or_pack_int (ptr, SCH_M_LOCK);	// irrelevant
    }

  ptr = or_pack_btid (ptr, &btid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  if (class_oids != NULL)
    {
      db_private_free_and_init (thread_p, class_oids);
    }

  if (attr_ids != NULL)
    {
      db_private_free_and_init (thread_p, attr_ids);
    }

  if (attr_prefix_lengths != NULL)
    {
      db_private_free_and_init (thread_p, attr_prefix_lengths);
    }

  if (hfids != NULL)
    {
      db_private_free_and_init (thread_p, hfids);
    }

  if (expr_stream != NULL)
    {
      thread_p->release_packet (expr_stream);
    }

  if (pred_stream)
    {
      thread_p->release_packet (pred_stream);
    }
}

/*
 * sbtree_delete_index -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sbtree_delete_index (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BTID btid;
  int success;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_btid (request, &btid);

  success = (xbtree_delete_index (thread_p, &btid) == NO_ERROR) ? NO_ERROR : ER_FAILED;
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, (int) success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_remove_class_from_index -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_remove_class_from_index (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID oid;
  BTID btid;
  HFID hfid;
  int success;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_oid (request, &oid);
  ptr = or_unpack_btid (ptr, &btid);
  ptr = or_unpack_hfid (ptr, &hfid);

  success = (xlocator_remove_class_from_index (thread_p, &oid, &btid, &hfid) == NO_ERROR) ? NO_ERROR : ER_FAILED;
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, (int) success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sbtree_find_unique -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sbtree_find_unique (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  sbtree_find_unique_internal (thread_p, rid, request, reqlen);
}

static void
sbtree_find_unique_internal (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BTID btid;
  OID class_oid;
  OID oid;
  DB_VALUE key;
  char *ptr;
  int success;
  OR_ALIGNED_BUF (OR_OID_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = request;
  ptr = or_unpack_value (ptr, &key);
  OID_SET_NULL (&oid);
  success = BTREE_ERROR_OCCURRED;
  if (ptr != NULL)
    {
      ptr = or_unpack_oid (ptr, &class_oid);
      ptr = or_unpack_btid (ptr, &btid);
      success = xbtree_find_unique (thread_p, &btid, S_SELECT_WITH_LOCK, &key, &class_oid, &oid, false);
    }
  if (success == BTREE_ERROR_OCCURRED)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  /* free storage if the key was a string */
  pr_clear_value (&key);

  ptr = or_pack_int (reply, success);
  ptr = or_pack_oid (ptr, &oid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sbtree_find_multi_uniques -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sbtree_find_multi_uniques (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  std::function<void ()> deleter;
  OID class_oid;
  OR_ALIGNED_BUF (2 * OR_INT_SIZE) a_reply;
  char *ptr = NULL, *area = NULL;
  BTID *btids = NULL;
  DB_VALUE *keys = NULL;
  OID *oids = NULL;
  int count, needs_pruning, i, found = 0, area_size = 0;
  SCAN_OPERATION_TYPE op_type;
  int error = NO_ERROR;
  BTREE_SEARCH result = BTREE_KEY_FOUND;

  if (!net_check_request_remaining (request, reqlen, request, OR_OID_SIZE + OR_INT_SIZE * 3))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_oid (request, &class_oid);
  ptr = or_unpack_int (ptr, &needs_pruning);
  ptr = or_unpack_int (ptr, &i);
  op_type = (SCAN_OPERATION_TYPE) i;
  ptr = or_unpack_int (ptr, &count);

  if (count <= 0)
    {
      assert_release (count > 0);
      error = ER_FAILED;
      goto cleanup;
    }

  /* count BTIDs and count values follow. A packed value takes at least one int, and or_unpack_db_value () must still
   * bound each value by itself. */
  if (!net_check_request_count (request, reqlen, ptr, count, INT_MAX, OR_BTID_ALIGNED_SIZE + OR_INT_SIZE, 1))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  btids = (BTID *) db_private_alloc (thread_p, count * sizeof (BTID));
  if (btids == NULL)
    {
      error = ER_FAILED;
      goto cleanup;
    }
  for (i = 0; i < count; i++)
    {
      ptr = or_unpack_btid (ptr, &btids[i]);
    }
  keys = (DB_VALUE *) db_private_alloc (thread_p, count * sizeof (DB_VALUE));
  if (keys == NULL)
    {
      error = ER_FAILED;
      goto cleanup;
    }
  for (i = 0; i < count; i++)
    {
      ptr = or_unpack_db_value (ptr, &keys[i]);
      if (ptr == NULL)
	{
	  count = i;		/* the keys to clear */
	  error = ER_FAILED;
	  goto cleanup;
	}
    }
  result = xbtree_find_multi_uniques (thread_p, &class_oid, needs_pruning, btids, keys, count, op_type, &oids, &found);
  if (result == BTREE_ERROR_OCCURRED)
    {
      error = ER_FAILED;
      goto cleanup;
    }

  /* start packing result */
  if (found > 0)
    {
      /* area size is (int:number of OIDs) + size of packed OIDs */
      area_size = OR_INT_SIZE + (found * sizeof (OID));
      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, area_size);
      if (area == NULL)
	{
	  error = ER_FAILED;
	  goto cleanup;
	}
      ptr = or_pack_int (area, found);
      for (i = 0; i < found; i++)
	{
	  ptr = or_pack_oid (ptr, &oids[i]);
	}
    }
  else
    {
      area_size = 0;
      area = NULL;
    }

  /* pack area size */
  ptr = or_pack_int (OR_ALIGNED_BUF_START (a_reply), area_size);
  /* pack error (should be NO_ERROR here) */
  ptr = or_pack_int (ptr, error);

  deleter = [area]() noexcept
  {
    if (area != NULL)
      {
	shmem_heap_free (area);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply),
				     OR_ALIGNED_BUF_SIZE (a_reply), area, area_size, std::move (deleter));

cleanup:
  if (btids != NULL)
    {
      db_private_free (thread_p, btids);
    }
  if (keys != NULL)
    {
      for (i = 0; i < count; i++)
	{
	  pr_clear_value (&keys[i]);
	}
      db_private_free (thread_p, keys);
    }
  if (oids != NULL)
    {
      db_private_free (thread_p, oids);
    }

  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      ptr = or_pack_int (OR_ALIGNED_BUF_START (a_reply), 0);
      ptr = or_pack_int (ptr, error);
      ptr = or_pack_int (ptr, 0);
      css_send_reply_and_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply),
      OR_ALIGNED_BUF_SIZE (a_reply), NULL, 0, []() noexcept {});
    }
}

/*
 * sbtree_class_test_unique -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sbtree_class_test_unique (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  success = xbtree_class_test_unique (thread_p, request, reqlen);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, (int) success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sbtree_compact_overflow () - CBRD-27401: ALTER INDEX ... COMPACT. Compacts the overflow OID chains of an index.
 *
 * return :
 * thread_p (in) :
 * rid (in) :
 * request (in) : packed BTID and fill factor
 * reqlen (in) :
 */
void
sbtree_compact_overflow (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BTID btid;
  int fill_factor;
  INT64 keys_compacted = 0;
  INT64 pages_freed = 0;
  INT64 pairs_skipped = 0;
  int error;
  /* status, alignment padding before the first INT64 (or_pack_int64 () aligns to MAX_ALIGNMENT), three INT64 */
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE + OR_INT64_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_btid (request, &btid);
  ptr = or_unpack_int (ptr, &fill_factor);

  error = xbtree_compact_overflow (thread_p, &btid, fill_factor, &keys_compacted, &pages_freed, &pairs_skipped);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, error);
  ptr = or_pack_int64 (ptr, keys_compacted);
  ptr = or_pack_int64 (ptr, pages_freed);
  ptr = or_pack_int64 (ptr, pairs_skipped);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sdk_totalpgs -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sdk_totalpgs (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  DKNPAGES npages;
  VOLID volid;
  int int_volid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &int_volid);
  volid = (VOLID) int_volid;

  npages = xdisk_get_total_numpages (thread_p, volid);
  if (npages < 0)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, npages);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sdk_freepgs -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sdk_freepgs (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  DKNPAGES npages;
  VOLID volid;
  int int_volid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &int_volid);
  volid = (VOLID) int_volid;

  npages = xdisk_get_free_numpages (thread_p, volid);
  if (npages < 0)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, npages);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sdk_remarks -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sdk_remarks (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int int_volid;
  char *remark;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int area_length, strlen;
  char *area;

  (void) or_unpack_int (request, &int_volid);

  remark = xdisk_get_remarks (thread_p, (VOLID) int_volid);
  if (remark == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      area_length = 0;
      area = NULL;
    }
  else
    {
      area_length = or_packed_string_length (remark, &strlen);
      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, area_length);
      if (area == NULL)
	{
	  (void) return_error_to_client (thread_p, rid);
	  area_length = 0;
	}
      else
	{
	  (void) or_pack_string_with_length (area, remark, strlen);
	}
    }

  (void) or_pack_int (reply, area_length);

  auto deleter = [area]() noexcept
  {
    if (area != NULL)
      {
	shmem_heap_free (area);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area,
				     area_length, std::move (deleter));
  if (remark != NULL)
    {
      /* since this was copied to the client, we don't need it on the server */
      shmem_heap_free (remark);
      remark = NULL;
    }
}

/*
 * sdk_vlabel -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sdk_vlabel (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (PATH_MAX) a_vol_fullname;
  char *vol_fullname = OR_ALIGNED_BUF_START (a_vol_fullname);
  int int_volid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int area_length, strlen;
  char *area;

  (void) or_unpack_int (request, &int_volid);

  if (xdisk_get_fullname (thread_p, (VOLID) int_volid, vol_fullname) == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      area_length = 0;
      area = NULL;
    }
  else
    {
      area_length = or_packed_string_length (vol_fullname, &strlen);
      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, area_length);
      if (area == NULL)
	{
	  (void) return_error_to_client (thread_p, rid);
	  area_length = 0;
	}
      else
	{
	  (void) or_pack_string_with_length (area, vol_fullname, strlen);
	}
    }

  (void) or_pack_int (reply, area_length);

  auto deleter = [area]() noexcept
  {
    if (area != NULL)
      {
	shmem_heap_free (area);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area,
				     area_length, std::move (deleter));
}

/*
 * sqfile_get_list_file_page -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sqfile_get_list_file_page (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  std::function<void ()> deleter;
  QUERY_ID query_id;
  int volid, pageid;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *aligned_page_buf;
  int page_size;
  int error = NO_ERROR;

  aligned_page_buf = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, IO_MAX_PAGE_SIZE);
  if (aligned_page_buf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) IO_MAX_PAGE_SIZE);
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      (void) return_error_to_client (thread_p, rid);
      page_size = 0;
      ptr = or_pack_int (reply, page_size);
      ptr = or_pack_int (ptr, error);
      css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
					 NULL, 0, nullptr);
      return;
    }
  // cppcheck-suppress uninitdata
  deleter = [aligned_page_buf]() noexcept
  {
    if (aligned_page_buf != NULL)
      {
	shmem_heap_free (aligned_page_buf);
      }
  };

  ptr = or_unpack_ptr (request, &query_id);
  ptr = or_unpack_int (ptr, &volid);
  ptr = or_unpack_int (ptr, &pageid);

  if (volid == NULL_VOLID && pageid == NULL_PAGEID)
    {
      goto empty_page;
    }

  error = xqfile_get_list_file_page (thread_p, query_id, volid, pageid, aligned_page_buf, &page_size);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      goto empty_page;
    }

  if (page_size == 0)
    {
      goto empty_page;
    }

  ptr = or_pack_int (reply, page_size);
  ptr = or_pack_int (ptr, error);

  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), aligned_page_buf,
				     page_size, std::move (deleter));
  return;

empty_page:
  /* setup empty list file page and return it */
  qmgr_setup_empty_list_file (aligned_page_buf);
  page_size = QFILE_PAGE_HEADER_SIZE;
  ptr = or_pack_int (reply, page_size);
  ptr = or_pack_int (ptr, error);
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), aligned_page_buf,
				     page_size, std::move (deleter));
}

/*
 * sqmgr_prepare_query - Process a SERVER_QM_PREPARE request
 *
 * return:
 *
 *   thrd(in):
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 * Receive XASL stream and return XASL file id (QFILE_LIST_ID) as a result.
 * If xasl_buffer == NULL, the server will look up the XASL cache and then
 * return the cached XASL file id if found, otherwise return NULL QFILE_LIST_ID.
 * This function is a counter part to qmgr_prepare_query().
 */
void
sqmgr_prepare_query (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  XASL_ID xasl_id;
  char *ptr = NULL;
  char *reply = NULL, *reply_buffer = NULL;
  int csserror, reply_buffer_size = 0, get_xasl_header = 0, get_stmt_info = 0;
  int xasl_cache_pinned = 0, recompile_xasl_cache_pinned = 0;
  int recompile_xasl = 0;
  XASL_NODE_HEADER xasl_header;
  XASL_STMT_INFO stmt_info;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE + OR_XASL_ID_SIZE) a_reply;
  int error = NO_ERROR;
  COMPILE_CONTEXT context = { NULL, NULL, 0, NULL, NULL, NULL, 0, false, false, false, SHA1_HASH_INITIALIZER };
  XASL_STREAM stream = { NULL, NULL, NULL, 0, NULL };
  bool was_recompile_xasl = false;
  bool force_recompile = false;
  char *buffer = NULL;

  reply = OR_ALIGNED_BUF_START (a_reply);

  /* unpack query alias string from the request data */
  ptr = or_unpack_string_nocopy (request, &context.sql_hash_text);

  /* unpack query plan from the request data */
  ptr = or_unpack_string_nocopy (ptr, &context.sql_plan_text);

  /* unpack query string from the request data */
  ptr = or_unpack_string_nocopy (ptr, &context.sql_user_text);

  /* unpack size of XASL stream */
  ptr = or_unpack_int (ptr, &stream.buffer_size);
  /* unpack get XASL node header boolean */
  ptr = or_unpack_int (ptr, &get_xasl_header);
  ptr = or_unpack_int (ptr, &get_stmt_info);
  /* unpack pinned xasl cache flag boolean */
  ptr = or_unpack_int (ptr, &xasl_cache_pinned);
  context.is_xasl_pinned_reference = (bool) xasl_cache_pinned;
  /* unpack recompile flag boolean */
  ptr = or_unpack_int (ptr, &recompile_xasl_cache_pinned);
  context.recompile_xasl_pinned = (bool) recompile_xasl_cache_pinned;
  /* unpack recompile_xasl flag boolean */
  ptr = or_unpack_int (ptr, &recompile_xasl);
  context.recompile_xasl = (bool) recompile_xasl;
  /* unpack sha1 */
  ptr = or_unpack_sha1 (ptr, &context.sha1);

  if (get_xasl_header)
    {
      /* need to get XASL node header */
      stream.xasl_header = &xasl_header;
      INIT_XASL_NODE_HEADER (stream.xasl_header);
    }

  if (get_stmt_info)
    {
      stream.stmt_info = &stmt_info;
    }

  if (stream.buffer_size > 0)
    {
      /* receive XASL stream from the client */
      csserror = css_receive_data_from_client (thread_p->conn_entry, rid, &buffer, &stream.buffer_size);
      if (csserror)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  if (buffer)
	    {
	      thread_p->release_packet (buffer);
	    }
	  return;
	}
      stream.buffer = xcache_alloc_block (stream.buffer_size);
      if (stream.buffer != NULL)
	{
	  memcpy (stream.buffer, buffer, stream.buffer_size);
	}
      thread_p->release_packet (buffer);
      if (stream.buffer == NULL)
	{
	  /* without the error the client takes the abort for a dead server and gives up its connection */
	  (void) cubmem::ensure_out_of_memory_error ();
	  (void) return_error_to_client (thread_p, rid);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  return;
	}
    }

  /* call the server routine of query prepare */
  stream.xasl_id = &xasl_id;
  XASL_ID_SET_NULL (stream.xasl_id);

  /* Force recompile must be set to true if client did not intend to recompile, but must reconsider. This can happen
   * if recompile threshold is checked and if one of the related classes suffered significant changes to justify the
   * recompiling.
   * If client already means to recompile, force_recompile is not required.
   * xqmgr_prepare_query will change context.recompile_xasl if force recompile is required.
   */
  was_recompile_xasl = context.recompile_xasl;

  error = xqmgr_prepare_query (thread_p, &context, &stream);
  if (stream.buffer)
    {
      xcache_free_block (stream.buffer);
      stream.buffer = NULL;
    }
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      (void) return_error_to_client (thread_p, rid);

      ptr = or_pack_int (reply, 0);
      ptr = or_pack_int (ptr, error);
    }
  else
    {
      /* Check if we need to force client to recompile. */
      force_recompile = !was_recompile_xasl && context.recompile_xasl;
      if (stream.xasl_id != NULL && !XASL_ID_IS_NULL (stream.xasl_id)
	  && (get_xasl_header || get_stmt_info || force_recompile))
	{
	  /* pack XASL node header */
	  reply_buffer_size = get_xasl_header ? XASL_NODE_HEADER_SIZE : 0;
	  if (get_stmt_info)
	    {
	      reply_buffer_size += xasl_stmt_info_get_packed_size (stmt_info);
	    }
	  reply_buffer_size += force_recompile ? OR_INT_SIZE : 0;
	  assert (reply_buffer_size > 0);

	  reply_buffer = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, reply_buffer_size);
	  if (reply_buffer == NULL)
	    {
	      reply_buffer_size = 0;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) reply_buffer_size);
	      error = ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  else
	    {
	      ptr = reply_buffer;
	      if (get_xasl_header)
		{
		  OR_PACK_XASL_NODE_HEADER (ptr, stream.xasl_header);
		}
	      if (get_stmt_info)
		{
		  ptr = xasl_stmt_info_pack (ptr, stmt_info);
		}
	      if (force_recompile)
		{
		  /* Doesn't really matter what we pack... */
		  ptr = or_pack_int (ptr, 1);
		}
	    }
	}

      ptr = or_pack_int (reply, reply_buffer_size);
      ptr = or_pack_int (ptr, NO_ERROR);
      /* pack XASL file id as a reply */
      OR_PACK_XASL_ID (ptr, stream.xasl_id);
    }

  auto deleter = [reply_buffer]() noexcept
  {
    if (reply_buffer != NULL)
      {
	shmem_heap_free (reply_buffer);
      }
  };
  /* send reply and data to the client */
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), reply_buffer,
				     reply_buffer_size, std::move (deleter));
}

/*
 * stran_can_end_after_query_execution - Check whether can end transaction after query execution.
 *
 * return:error code
 *
 *   thread_p(in): thread entry
 *   query_flag(in): query flag
 *   list_id(in): list id
 *   can_end_transaction(out): true, if transaction can be safely ended
 *
 */
STATIC_INLINE int
stran_can_end_after_query_execution (THREAD_ENTRY *thread_p, int query_flag, QFILE_LIST_ID *list_id,
				     bool *can_end_transaction)
{
  QFILE_LIST_SCAN_ID scan_id;
  QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE qp_scan;
  OR_BUF buf;
  TP_DOMAIN **domains;
  const PR_TYPE *pr_type;
  int i, compressed_size = 0, decompressed_size = 0, diff_size, val_length;
  bool is_null;
  char *tuple_p;
  bool found_compressible_string_domain, exceed_a_page;

  assert (list_id != NULL && list_id->type_list.domp != NULL && can_end_transaction != NULL);

  *can_end_transaction = false;

  if (query_flag & INTERNAL_LOB_STREAM_TO_CLIENT)
    {
      /* The client reads a streamed output column after this reply, in this transaction. */
      return NO_ERROR;
    }

  if (list_id->page_cnt != 1)
    {
      /* Needs fetch request. Do not allow ending transaction. */
      return NO_ERROR;
    }

  if (list_id->last_offset >= QEWC_MAX_DATA_SIZE)
    {
      /* Needs fetch request. Do not allow ending transaction. */
      return NO_ERROR;
    }

  if (query_flag & RESULT_HOLDABLE)
    {
      /* Holdable result, do not check for compression. */
      *can_end_transaction = true;
      return NO_ERROR;
    }

  domains = list_id->type_list.domp;
  found_compressible_string_domain = false;
  for (i = 0; i < list_id->type_list.type_cnt; i++)
    {
      pr_type = domains[i]->type;
      assert (pr_type != NULL);

      if (TP_IS_CHAR_TYPE (pr_type->id) || pr_type->id == DB_TYPE_CLOB)
	{
	  found_compressible_string_domain = true;
	  break;
	}
    }

  if (!found_compressible_string_domain)
    {
      /* Not compressible domains, do not check for compression. */
      *can_end_transaction = true;
      return NO_ERROR;
    }

  if (qfile_open_list_scan (list_id, &scan_id) != NO_ERROR)
    {
      return ER_FAILED;
    }

  /* Estimates the data and header information. */
  diff_size = 0;
  exceed_a_page = false;
  while (!exceed_a_page)
    {
      qp_scan = qfile_scan_list_next (thread_p, &scan_id, &tuple_record, PEEK);
      if (qp_scan != S_SUCCESS)
	{
	  break;
	}

      for (i = 0; i < list_id->type_list.type_cnt; i++)
	{
	  pr_type = domains[i]->type;
	  if (! (TP_IS_CHAR_TYPE (pr_type->id) || pr_type->id == DB_TYPE_CLOB))
	    {
	      continue;
	    }

	  /* the body carries the same compression prefix that or_get_varchar_compression_lengths () expects */
	  tuple_p = (char *) qfile_slot_get_column_data (&tuple_record, i, &val_length, &is_null);
	  if (!is_null)
	    {
	      or_init (&buf, tuple_p, val_length);
	      or_get_varchar_compression_lengths (&buf, &compressed_size, &decompressed_size);
	      if (compressed_size != 0)
		{
		  /* Compression used. */
		  diff_size += decompressed_size - compressed_size;
		  if (list_id->last_offset + diff_size >= QEWC_MAX_DATA_SIZE)
		    {
		      /* Needs fetch request. Do not allow ending transaction. */
		      exceed_a_page = true;
		      break;
		    }
		}
	    }
	}
    }

  qfile_close_scan (thread_p, &scan_id);

  if (qp_scan == S_ERROR)
    {
      // might be interrupted
      return ER_FAILED;
    }

  *can_end_transaction = !exceed_a_page;

  return NO_ERROR;
}

/*
 * sqmgr_end_queries_of_refused_execute - end the closed queries that came with an execute the server does not run
 *
 *   thrd(in):
 *   request(in): the request of sqmgr_execute_query ()
 *   reqlen(in):
 *
 * NOTE: The client forgets them when it sends the execute, and cannot tell a refused one from one that ran and failed.
 *       It keeps them only for an execute that commits. The error of the caller stays.
 */
void
sqmgr_end_queries_of_refused_execute (THREAD_ENTRY *thread_p, char *request, int reqlen)
{
  QUERY_FLAG query_flag;
  QUERY_ID query_id;
  int n_query_ids = 0, i;
  char *ptr;

  er_stack_push ();

  if (net_check_request_remaining (request, reqlen, request, OR_XASL_ID_SIZE + OR_INT_SIZE * 5 + OR_CACHE_TIME_SIZE))
    {
      /* skip XASL_ID, dbval_cnt and data_size, then the cache time and query_timeout */
      ptr = or_unpack_int (request + OR_XASL_ID_SIZE + OR_INT_SIZE * 2, &query_flag);
      ptr = or_unpack_int (ptr + OR_CACHE_TIME_SIZE + OR_INT_SIZE, &n_query_ids);
      if (!IS_QUERY_EXECUTE_WITH_COMMIT (query_flag)
	  && net_check_request_count (request, reqlen, ptr, n_query_ids, INT_MAX, OR_PTR_SIZE, PTR_ALIGNMENT))
	{
	  for (i = 0; i < n_query_ids; i++)
	    {
	      ptr = or_unpack_ptr (ptr, &query_id);
	      if (query_id > 0)
		{
		  (void) xqmgr_end_query (thread_p, query_id);
		}
	    }
	}
    }

  er_stack_pop ();
}

/*
 * net_drop_data_of_refused_request - take the data packet that follows a request the server does not run
 *
 *   thrd(in):
 *   rid(in):
 *   request_code(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE: css_send_abort_to_client () drops a packet that is here already. One that comes later would stay with the
 *       connection until the transaction ends. The error of the caller stays.
 *       shortcut: not for the filter or function of a CREATE INDEX, which is small, until it is not.
 */
void
net_drop_data_of_refused_request (THREAD_ENTRY *thread_p, unsigned int rid, int request_code, char *request,
				  int reqlen)
{
  int n_packets = 0, count = 0, size = 0;
  QUERY_FLAG query_flag;
  char *name, *ptr, *data;

  if (request == NULL || reqlen < OR_INT_SIZE)
    {
      return;
    }

  er_stack_push ();

  switch (request_code)
    {
    case NET_SERVER_QM_QUERY_EXECUTE:
      if (net_check_request_remaining (request, reqlen, request, OR_XASL_ID_SIZE + OR_INT_SIZE * 3))
	{
	  ptr = or_unpack_int (request + OR_XASL_ID_SIZE, &count);
	  ptr = or_unpack_int (ptr, &size);
	  ptr = or_unpack_int (ptr, &query_flag);
	  n_packets = (!IS_QUERY_EXECUTED_WITHOUT_DATA_BUFFERS (query_flag) && count > 0) ? 1 : 0;
	}
      break;
    case NET_SERVER_QM_QUERY_PREPARE_AND_EXECUTE:
      if (net_check_request_remaining (request, reqlen, request, OR_INT_SIZE * 2))
	{
	  ptr = or_unpack_int (request, &count);
	  ptr = or_unpack_int (ptr, &size);
	  n_packets = (count != 0 && size != 0) ? 2 : 1;
	}
      break;
    case NET_SERVER_QM_QUERY_PREPARE:
      ptr = or_unpack_string_nocopy (request, &name);
      ptr = or_unpack_string_nocopy (ptr, &name);
      ptr = or_unpack_string_nocopy (ptr, &name);
      ptr = or_unpack_int (ptr, &size);
      n_packets = (size > 0) ? 1 : 0;
      break;
    case NET_SERVER_SES_CREATE_PREPARED_STATEMENT:
      ptr = or_unpack_string_nocopy (request, &name);
      ptr = or_unpack_string_nocopy (ptr, &name);
      ptr = or_unpack_int (ptr, &size);
      n_packets = (size > 0) ? 1 : 0;
      break;
    case NET_SERVER_SES_SET_SESSION_VARIABLES:
      ptr = or_unpack_int (request, &count);
      n_packets = (count > 0 && count % 2 == 0) ? 1 : 0;
      break;
    default:
      break;
    }

  while (n_packets-- > 0)
    {
      data = NULL;
      if (css_receive_data_from_client (thread_p->conn_entry, rid, &data, &size) != 0)
	{
	  /* the connection is gone */
	  n_packets = 0;
	}
      if (data != NULL)
	{
	  thread_p->release_packet (data);
	}
    }

  er_stack_pop ();
}

/*
 * sqmgr_execute_query - Process a SERVER_QM_EXECUTE request
 *
 * return:error or no error
 *
 *   thrd(in):
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 * Receive XASL file id and parameter values if exist and return list file id
 * that contains query result. If an error occurs, return NULL QFILE_LIST_ID.
 * This function is a counter part to qmgr_execute_query().
 */
void
sqmgr_execute_query (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  std::function<void ()> deleter;

  XASL_ID xasl_id;
  QFILE_LIST_ID *list_id;
  int csserror, dbval_cnt, data_size, replydata_size, page_size;
  QUERY_ID query_id = NULL_QUERY_ID;
  char *ptr, *data = NULL, *reply, *replydata = NULL;
  PAGE_PTR page_ptr;
  char *aligned_page_buf;
  QUERY_FLAG query_flag;
  OR_ALIGNED_BUF (OR_INT_SIZE * 7 + OR_PTR_ALIGNED_SIZE + OR_CACHE_TIME_SIZE) a_reply;
  CACHE_TIME clt_cache_time;
  CACHE_TIME srv_cache_time;
  int query_timeout;
  XASL_CACHE_ENTRY *xasl_cache_entry_p = NULL;
  char data_buf[EXECUTE_QUERY_MAX_ARGUMENT_DATA_SIZE + MAX_ALIGNMENT], *aligned_data_buf = NULL;
  bool has_updated;

  int queryinfo_string_length = 0;
  char *queryinfo_string = NULL;

  NET_EXEC_LOG exec_log;
  int error_code = NO_ERROR, all_error_code = NO_ERROR, log_error = NO_ERROR;
  bool tran_abort = false, has_xasl_entry = false;

  EXECUTION_INFO info = { NULL, NULL, NULL };
  QUERY_ID net_Deferred_end_queries[NET_DEFER_END_QUERIES_MAX], *p_net_Deferred_end_queries = net_Deferred_end_queries;
  int n_query_ids = 0, i = 0;
  bool end_query_allowed, should_conn_reset;
  LOG_TDES *tdes;
  TRAN_STATE tran_state;
  bool is_tran_auto_commit;

  /* XASL_ID, dbval_cnt, data_size, query_flag, cache time, query_timeout and the number of queries to end */
  if (!net_check_request_remaining (request, reqlen, request, OR_XASL_ID_SIZE + OR_INT_SIZE * 5 + OR_CACHE_TIME_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  if (net_exec_log_start (thread_p, &exec_log) != NO_ERROR)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  reply = OR_ALIGNED_BUF_START (a_reply);

  /* unpack XASL file id (XASL_ID), number of parameter values, size of the recieved data, and query execution mode
   * flag from the request data */
  ptr = request;
  OR_UNPACK_XASL_ID (ptr, &xasl_id);
  ptr = or_unpack_int (ptr, &dbval_cnt);
  ptr = or_unpack_int (ptr, &data_size);
  ptr = or_unpack_int (ptr, &query_flag);
  OR_UNPACK_CACHE_TIME (ptr, &clt_cache_time);
  ptr = or_unpack_int (ptr, &query_timeout);

  ptr = or_unpack_int (ptr, &n_query_ids);
  if (!net_check_request_count (request, reqlen, ptr, n_query_ids, INT_MAX, OR_PTR_SIZE, PTR_ALIGNMENT))
    {
      goto abort_request;
    }
  if (n_query_ids + 1 > NET_DEFER_END_QUERIES_MAX)
    {
      p_net_Deferred_end_queries = (QUERY_ID *) db_private_alloc (thread_p, (n_query_ids + 1) * sizeof (QUERY_ID));
      if (p_net_Deferred_end_queries == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) (n_query_ids + 1) * sizeof (QUERY_ID));
	  goto abort_request;
	}
    }

  for (i = 0; i < n_query_ids; i++)
    {
      ptr = or_unpack_ptr (ptr, p_net_Deferred_end_queries + i);
    }

  if (IS_QUERY_EXECUTED_WITHOUT_DATA_BUFFERS (query_flag))
    {
      /* the data follows in the request and is copied to data_buf. The client sends it this way only when it is
       * smaller than EXECUTE_QUERY_MAX_ARGUMENT_DATA_SIZE. */
      if (!net_check_request_count (request, reqlen, ptr, data_size, EXECUTE_QUERY_MAX_ARGUMENT_DATA_SIZE - 1, 1, 1))
	{
	  goto abort_request;
	}
      aligned_data_buf = PTR_ALIGN (data_buf, MAX_ALIGNMENT);
      data = aligned_data_buf;
      memcpy (data, ptr, data_size);
    }
  else if (0 < dbval_cnt)
    {
      /* receive parameter values (DB_VALUE) from the client */
      csserror = css_receive_data_from_client (thread_p->conn_entry, rid, &data, &data_size);
      if (csserror || data == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	  goto abort_request;
	}
    }

  /* xqmgr_execute_query () unpacks dbval_cnt values from the data. A packed value takes at least one int. */
  if (dbval_cnt != 0 && !net_check_request_count (data, data_size, data, dbval_cnt, INT_MAX, OR_INT_SIZE, 1))
    {
      goto abort_request;
    }

  /* the request is valid. Set the session state only now, so that a rejected request does not change it. */
  is_tran_auto_commit = IS_TRAN_AUTO_COMMIT (query_flag);
  xsession_set_tran_auto_commit (thread_p, is_tran_auto_commit);

  CACHE_TIME_RESET (&srv_cache_time);

  /* call the server routine of query execute */
  list_id = xqmgr_execute_query (thread_p, &xasl_id, &query_id, dbval_cnt, data, &query_flag, &clt_cache_time,
				 &srv_cache_time, query_timeout, &xasl_cache_entry_p);

  if (xasl_cache_entry_p != NULL)
    {
      info = xasl_cache_entry_p->sql_info;
    }

  end_query_allowed = IS_QUERY_EXECUTE_WITH_COMMIT (query_flag);
  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  tran_state = tdes->state;
  has_updated = false;

null_list:
  if (list_id == NULL && !CACHE_TIME_EQ (&clt_cache_time, &srv_cache_time))
    {
      ASSERT_ERROR_AND_SET (error_code);

      if (error_code != NO_ERROR)
	{
	  net_exec_log_error (thread_p, &info, error_code);
	}

      tran_abort = need_to_abort_tran (thread_p, &error_code);
      if (tran_abort)
	{
	  if (xasl_cache_entry_p != NULL)
	    {
	      /* Remove transaction id from xasl cache entry before return_error_to_client, where current transaction
	       * may be aborted. Otherwise, another transaction may be resumed and xasl_cache_entry_p may be removed by
	       * that transaction, during class deletion. */
	      has_xasl_entry = true;
	      xcache_unfix (thread_p, xasl_cache_entry_p);
	      xasl_cache_entry_p = NULL;
	    }
	}

      if (IS_QUERY_EXECUTE_WITH_COMMIT (query_flag))
	{
	  /* Get has update before aborting transaction. */
	  has_updated = logtb_has_updated (thread_p);
	}

      tran_state = return_error_to_client (thread_p, rid);
    }

  page_size = 0;
  page_ptr = NULL;
  if (list_id != NULL)
    {
      /* get the first page of the list file */
      if (VPID_ISNULL (& (list_id->first_vpid)))
	{
	  // Note that not all list files have a page, for instance, insert.
	  page_ptr = NULL;
	}
      else
	{
	  page_ptr = qmgr_get_old_page_read_only (thread_p, & (list_id->first_vpid), list_id->tfile_vfid);

	  if (page_ptr != NULL)
	    {
	      /* calculate page size */
	      if (QFILE_GET_TUPLE_COUNT (page_ptr) == -2 || QFILE_GET_OVERFLOW_PAGE_ID (page_ptr) != NULL_PAGEID)
		{
		  page_size = DB_PAGESIZE;
		}
	      else
		{
		  int offset = QFILE_GET_LAST_TUPLE_OFFSET (page_ptr);

		  page_size = (offset + QFILE_GET_TUPLE_LENGTH (page_ptr + offset));
		}

	      aligned_page_buf = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, page_size);
	      if (aligned_page_buf == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) page_size);
		  qmgr_free_old_page_and_init (thread_p, page_ptr, list_id->tfile_vfid);
		  page_size = 0;
		  QFILE_FREE_AND_INIT_LIST_ID (list_id);

		  goto null_list;
		}
	      memcpy (aligned_page_buf, page_ptr, page_size);
	      qmgr_free_old_page_and_init (thread_p, page_ptr, list_id->tfile_vfid);
	      page_ptr = aligned_page_buf;

	      /* for now, allow end query if there is only one page and more ... */
	      if (stran_can_end_after_query_execution (thread_p, query_flag, list_id, &end_query_allowed) != NO_ERROR)
		{
		  (void) return_error_to_client (thread_p, rid);
		}

	      // When !end_query_allowed, it means this execution request is followed by fetch request(s).
	    }
	  else
	    {
	      // might be interrupted to fetch query result
	      ASSERT_ERROR ();
	      QFILE_FREE_AND_INIT_LIST_ID (list_id);

	      goto null_list;
	    }
	}
    }

  replydata_size = list_id ? or_listid_length (list_id) : 0;
  if (0 < replydata_size)
    {
      /* pack list file id as a reply data */
      replydata = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, replydata_size);
      if (replydata != NULL)
	{
	  (void) or_pack_listid (replydata, list_id);
	}
      else
	{
	  replydata_size = 0;
	  (void) return_error_to_client (thread_p, rid);
	}
    }

  /* We may release the xasl cache entry when the transaction aborted. To refer the contents of the freed entry for
   * the case will cause defects. */
  if (tran_abort == false)
    {
      log_error = net_exec_log_end (thread_p, &exec_log, &info, dbval_cnt, data, &queryinfo_string,
				    &queryinfo_string_length);
    }
  if (data != NULL && data != aligned_data_buf)
    {
      thread_p->release_packet (data);
    }
  if (log_error != NO_ERROR)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      goto exit;
    }

  if (xasl_cache_entry_p != NULL)
    {
      has_xasl_entry = true;
      xcache_unfix (thread_p, xasl_cache_entry_p);
      xasl_cache_entry_p = NULL;
    }

  if (queryinfo_string != NULL)
    {
      auto free_reply = [replydata, page_ptr, queryinfo_string]() noexcept
      {
	if (replydata)
	  {
	    shmem_heap_free (replydata);
	  }
	if (page_ptr)
	  {
	    shmem_heap_free (page_ptr);
	  }
	shmem_heap_free (queryinfo_string);
      };
      if (!net_make_reply_deleter (deleter, free_reply, false))
	{
	  /* drop slow-query text rather than aborting after commit; replydata and page_ptr fit inline below */
	  shmem_heap_free (queryinfo_string);
	  queryinfo_string = NULL;
	  queryinfo_string_length = 0;
	}
    }

  /* pack 'QUERY_END' as a first argument of the reply */
  ptr = or_pack_int (reply, QUERY_END);
  /* pack size of list file id to return as a second argument of the reply */
  ptr = or_pack_int (ptr, replydata_size);
  /* pack size of a page to return as a third argumnet of the reply */
  ptr = or_pack_int (ptr, page_size);
  ptr = or_pack_int (ptr, queryinfo_string_length);

  /* query id to return as a fourth argument of the reply */
  ptr = or_pack_ptr (ptr, query_id);
  /* result cache created time */
  OR_PACK_CACHE_TIME (ptr, &srv_cache_time);

  if (IS_QUERY_EXECUTE_WITH_COMMIT (query_flag))
    {
      /* Try to end transaction and pack the result. */
      p_net_Deferred_end_queries[n_query_ids++] = query_id;
      if (error_code != NO_ERROR)
	{
	  if (error_code != ER_INTERRUPTED && has_xasl_entry)
	    {
	      tran_abort = true;
	      assert (end_query_allowed == true);
	    }
	  else
	    {
	      /* Do not abort the transaction, since XASL cache does not exists, so other fetch may be requested.
	       * Or, the execution was interrupted.
	       */
	      end_query_allowed = false;
	    }
	}

      stran_server_auto_commit_or_abort (thread_p, rid, p_net_Deferred_end_queries, n_query_ids,
					 tran_abort, has_updated, &end_query_allowed, &tran_state, &should_conn_reset);
      /* pack end query result */
      if (end_query_allowed == true)
	{
	  /* query ended */
	  ptr = or_pack_int (ptr, NO_ERROR);
	}
      else
	{
	  /* query not ended */
	  ptr = or_pack_int (ptr, !NO_ERROR);
	}

      /* pack commit/abart/active result */
      ptr = or_pack_int (ptr, (int) tran_state);
      ptr = or_pack_int (ptr, (int) should_conn_reset);
    }
  else
    {
      /* only now: until they end, they keep the cached results that this execution may have read */
      for (i = 0; i < n_query_ids; i++)
	{
	  if (p_net_Deferred_end_queries[i] > 0)
	    {
	      (void) xqmgr_end_query (thread_p, p_net_Deferred_end_queries[i]);
	    }
	}
    }

#if !defined(NDEBUG)
  /* suppress valgrind UMW error */
  memset (ptr, 0, OR_ALIGNED_BUF_SIZE (a_reply) - (ptr - reply));
#endif

  if (!deleter && (replydata != NULL || page_ptr != NULL))
    {
      /* two pointers fit inline in std::function; no allocation after commit */
      deleter = [replydata, page_ptr]() noexcept
      {
	if (replydata)
	  {
	    shmem_heap_free (replydata);
	  }
	if (page_ptr)
	  {
	    shmem_heap_free (page_ptr);
	  }
      };
    }
  css_send_reply_and_3_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), replydata,
				       replydata_size, page_ptr, page_size, queryinfo_string, queryinfo_string_length, std::move (deleter));

  /* free QFILE_LIST_ID duplicated by xqmgr_execute_query() */
  if (list_id != NULL)
    {
      QFILE_FREE_AND_INIT_LIST_ID (list_id);
    }

exit:
  if (p_net_Deferred_end_queries != net_Deferred_end_queries)
    {
      db_private_free_and_init (thread_p, p_net_Deferred_end_queries);
    }
  net_exec_log_free (&exec_log);
  return;

abort_request:
  /* the request is rejected before anything has been executed for it */
  if (data != NULL && data != aligned_data_buf)
    {
      thread_p->release_packet (data);
    }
  if (exec_log.base_stats != NULL)
    {
      perfmon_stop_watch (thread_p);
    }
  css_send_abort_to_client (thread_p->conn_entry, rid);
  goto exit;
}

/*
 * net_exec_log_start () - Start what an execution logs about itself: the slow query trace and many ioreads take
 *			   their base stats and start time here
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 */
int
net_exec_log_start (THREAD_ENTRY *thread_p, NET_EXEC_LOG *exec_log)
{
  exec_log->trace_level = prm_get_integer_value (PRM_ID_SQL_TRACE_EXECUTION_PLAN);
  exec_log->trace_slow_msec = prm_get_integer_value (PRM_ID_SQL_TRACE_SLOW_MSECS);
  exec_log->trace_ioreads = prm_get_integer_value (PRM_ID_SQL_TRACE_IOREADS);
  exec_log->base_stats = NULL;

  if (exec_log->trace_slow_msec >= 0 || exec_log->trace_ioreads > 0)
    {
      perfmon_start_watch (thread_p);

      exec_log->base_stats = perfmon_allocate_values ();
      if (exec_log->base_stats == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (exec_log->trace_level != TRACE_LOG_LEVEL_OFF)
	{
	  xperfmon_server_copy_stats (thread_p, exec_log->base_stats, false);
	}
      else
	{
	  xperfmon_server_copy_stats_for_trace (thread_p, exec_log->base_stats);
	}

      tsc_getticks (&exec_log->start_tick);

      if (exec_log->trace_slow_msec >= 0)
	{
	  thread_p->event_stats.trace_slow_query = true;
	}
    }

  return NO_ERROR;
}

/*
 * net_exec_log_error () - Report a failed execution with its SQL id and user text (ER_QUERY_EXECUTION_ERROR)
 */
void
net_exec_log_error (THREAD_ENTRY *thread_p, const EXECUTION_INFO *info, int error_code)
{
  char *sql_id = NULL;

  if (info->sql_hash_text != NULL)
    {
      if (qmgr_get_sql_id (thread_p, &sql_id, info->sql_hash_text, strlen (info->sql_hash_text)) != NO_ERROR)
	{
	  sql_id = NULL;
	}
    }

  if (error_code != ER_QPROC_XASLNODE_RECOMPILE_REQUESTED)
    {
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_QUERY_EXECUTION_ERROR, 3, error_code,
	      sql_id ? sql_id : "(UNKNOWN SQL_ID)", info->sql_user_text ? info->sql_user_text : "(UNKNOWN USER_TEXT)");
    }

  if (sql_id != NULL)
    {
      shmem_heap_free (sql_id);
      sql_id = NULL;
    }
}

/*
 * net_exec_log_end () - Write the slow query trace, many ioreads and volume extension logs of the execution
 *			 net_exec_log_start () started
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 *   bind_data(in): the bind_count bind values as the client packed them
 *   queryinfo_string(out): the slow query text for the client, if one was logged; the caller frees it
 */
int
net_exec_log_end (THREAD_ENTRY *thread_p, NET_EXEC_LOG *exec_log, EXECUTION_INFO *info, int bind_count, char *bind_data,
		  char **queryinfo_string, int *queryinfo_string_length)
{
  TSC_TICKS end_tick;
  TSCTIMEVAL tv_diff;
  int response_time;
  UINT64 *current_stats;
  UINT64 *diff_stats;

  if (exec_log->trace_slow_msec >= 0 || exec_log->trace_ioreads > 0)
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&tv_diff, end_tick, exec_log->start_tick);
      response_time = (tv_diff.tv_sec * 1000) + (tv_diff.tv_usec / 1000);

      current_stats = perfmon_allocate_values ();
      if (current_stats == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      diff_stats = perfmon_allocate_values ();
      if (diff_stats == NULL)
	{
	  perfmon_free_values (current_stats);
	  current_stats = NULL;
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      if (exec_log->trace_level != TRACE_LOG_LEVEL_OFF)
	{
	  bool need_pgbuf_stat = (exec_log->trace_level == TRACE_LOG_LEVEL_DETAIL
				  && response_time >= exec_log->trace_slow_msec);

	  xperfmon_server_copy_stats (thread_p, current_stats, need_pgbuf_stat);
	  perfmon_calc_diff_stats (diff_stats, current_stats, exec_log->base_stats, need_pgbuf_stat);
	}
      else
	{
	  xperfmon_server_copy_stats_for_trace (thread_p, current_stats);
	  perfmon_calc_diff_stats_for_trace (diff_stats, current_stats, exec_log->base_stats);
	}

      if (response_time >= exec_log->trace_slow_msec)
	{
	  *queryinfo_string = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, QUERY_INFO_BUF_SIZE);
	  if (*queryinfo_string != NULL)
	    {
	      *queryinfo_string_length =
		      trace_log_slow_query (thread_p, info, bind_count, bind_data, response_time, diff_stats,
					    *queryinfo_string, exec_log->trace_level);
	    }
	  else
	    {
	      *queryinfo_string_length = 0;
	    }
	}

      if (exec_log->trace_ioreads > 0
	  && diff_stats[pstat_Metadata[PSTAT_PB_NUM_IOREADS].start_offset] >= (UINT64) exec_log->trace_ioreads)
	{
	  event_log_many_ioreads (thread_p, info, bind_count, bind_data, response_time, diff_stats);
	}

      perfmon_stop_watch (thread_p);
      perfmon_free_values (current_stats);
      current_stats = NULL;
      perfmon_free_values (diff_stats);
      diff_stats = NULL;
    }

  if (thread_p->event_stats.extend_pages > 0)
    {
      event_log_extend_pages (thread_p, info);
    }

  return NO_ERROR;
}

/*
 * net_exec_log_free () - Free what net_exec_log_start () allocated
 */
void
net_exec_log_free (NET_EXEC_LOG *exec_log)
{
  if (exec_log->base_stats != NULL)
    {
      perfmon_free_values (exec_log->base_stats);
      exec_log->base_stats = NULL;
    }
}

/*
 * trace_log_slow_query - log slow query to trace log file
 * return:
 *   thread_p(in):
 *   info(in):
 *   time(in):
 *   diff_stats(in):
 */
static int
trace_log_slow_query (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int bind_count, char *bind_data, int time,
		      UINT64 *diff_stats, char *queryinfo_string, int trace_level)
{
  FILE *log_fp;
  char stat_buf[STATDUMP_BUF_SIZE];
  char *sql_id;
  int indent = 2;
  int tran_index;
  int queryinfo_string_length = 0;
  const char *line = "--------------------------------------------------------------------------------";
  const char *title = "SLOW_QUERY";
  LOG_TDES *tdes;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);

  if (tdes == NULL)
    {
      return 0;
    }

  if (trace_level != TRACE_LOG_LEVEL_OFF)
    {
      perfmon_trace_dump_stats_to_buffer (diff_stats, stat_buf, STATDUMP_BUF_SIZE, trace_level);
    }
  else
    {
      info->sql_plan_text = NULL;
      stat_buf[0] = '\0';
    }

  if (info->sql_hash_text == NULL
      || qmgr_get_sql_id (thread_p, &sql_id, info->sql_hash_text, strlen (info->sql_hash_text)) != NO_ERROR)
    {
      sql_id = NULL;
    }

  log_fp = trace_log_start (thread_p, title);
  if (log_fp == NULL)
    {
      return 0;
    }

  trace_log_print_client_info (tran_index, indent);

  queryinfo_string_length =
	  snprintf (queryinfo_string, QUERY_INFO_BUF_SIZE, "%s\n%s\n%s\n %s\n\n SQL_ID: %s\n  sql: %s\n", line, title, line,
		    info->sql_user_text ? info->sql_user_text : "(UNKNOWN USER_TEXT)", sql_id ? sql_id : "(UNKNOWN SQL_ID)",
		    info->sql_hash_text ? info->sql_hash_text : "(UNKNOWN HASH_TEXT)");

  fprintf (log_fp, "%*c%s\n", indent, ' ', info->sql_plan_text ? info->sql_plan_text : "");

  if (tdes->num_exec_queries <= MAX_NUM_EXEC_QUERY_HISTORY)
    {
      trace_log_bind_values (thread_p, log_fp, bind_count, bind_data);
    }

  fprintf (log_fp, "%*ctime: %dmsec\n", indent, ' ', time);
  fprintf (log_fp, "\n\n%s%s%s\n", queryinfo_string, stat_buf, line);

  trace_log_end (thread_p);

  if (sql_id != NULL)
    {
      shmem_heap_free (sql_id);
    }

  if (queryinfo_string_length >= QUERY_INFO_BUF_SIZE)
    {
      /* string is truncated */
      queryinfo_string_length = QUERY_INFO_BUF_SIZE - 1;
      queryinfo_string[queryinfo_string_length] = '\0';
    }

  return queryinfo_string_length;
}

/*
 * event_log_many_ioreads - log many ioreads to event log file
 * return:
 *   thread_p(in):
 *   info(in):
 *   time(in):
 *   diff_stats(in):
 *   num_bind_vals(in):
 *   bind_vals(in):
 */
static void
event_log_many_ioreads (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int bind_count, char *bind_data, int time,
			UINT64 *diff_stats)
{
  FILE *log_fp;
  int indent = 2;
  LOG_TDES *tdes;
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  log_fp = event_log_start (thread_p, "MANY_IOREADS");

  if (tdes == NULL || log_fp == NULL)
    {
      return;
    }

  event_log_print_client_info (tran_index, indent);
  event_log_sql_without_user_oid (log_fp, "%*csql: %s\n", indent,
				  info->sql_hash_text ? info->sql_hash_text : "(UNKNOWN HASH_TEXT)");

  if (tdes->num_exec_queries <= MAX_NUM_EXEC_QUERY_HISTORY)
    {
      trace_log_bind_values (thread_p, log_fp, bind_count, bind_data);
    }

  fprintf (log_fp, "%*ctime: %d\n", indent, ' ', time);
  fprintf (log_fp, "%*cioreads: %lld\n\n", indent, ' ',
	   (long long int) diff_stats[pstat_Metadata[PSTAT_PB_NUM_IOREADS].start_offset]);

  event_log_end (thread_p);
}

/*
 * event_log_extend_pages - log volume extend pages to event log file
 * return:
 *   thread_p(in):
 *   info(in):
 *   num_bind_vals(in):
 *   bind_vals(in):
 */
static void
event_log_extend_pages (THREAD_ENTRY *thread_p, EXECUTION_INFO *info)
{
  FILE *log_fp;
  int indent = 2;
  LOG_TDES *tdes;
  int tran_index;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  log_fp = event_log_start (thread_p, "EXTEND_VOLUME_INFO");

  if (tdes == NULL || log_fp == NULL)
    {
      return;
    }

  event_log_print_client_info (tran_index, indent);
  event_log_sql_without_user_oid (log_fp, "%*csql: %s\n", indent,
				  info->sql_hash_text ? info->sql_hash_text : "(UNKNOWN HASH_TEXT)");

  fprintf (log_fp, "%*ctime: %dms\n", indent, ' ', TO_MSEC (thread_p->event_stats.extend_time));
  fprintf (log_fp, "%*cpages: %d\n\n", indent, ' ', thread_p->event_stats.extend_pages);

  /* printing bind values for placeholders (?) is skipped due to performance issues when logging long column values (e.g. LOB) in event_log_bind_values(). */

  event_log_end (thread_p);
}

/*
 * sqmgr_prepare_and_execute_query -
 *
 * return:
 *
 *   thrd(in):
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sqmgr_prepare_and_execute_query (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  std::function<void ()> deleter;
  int var_count, var_datasize, var_actual_datasize;
  QUERY_ID query_id;
  QFILE_LIST_ID *q_result;
  int csserror, listid_length;
  char *xasl_stream;
  int xasl_stream_size;
  char *ptr, *var_data, *list_data;
  OR_ALIGNED_BUF (OR_INT_SIZE * 4 + OR_PTR_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  PAGE_PTR page_ptr;
  int page_size;
  int dummy_plan_size = 0;
  char *aligned_page_buf = NULL;
  QUERY_FLAG flag;
  int query_timeout;
  bool is_tran_auto_commit;

  xasl_stream = NULL;
  xasl_stream_size = 0;

  var_data = NULL;
  var_datasize = 0;
  list_data = NULL;
  page_ptr = NULL;
  page_size = 0;
  q_result = NULL;

  csserror = css_receive_data_from_client (thread_p->conn_entry, rid, &xasl_stream, (int *) &xasl_stream_size);
  if (csserror)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      goto cleanup;
    }

  ptr = or_unpack_int (request, &var_count);
  ptr = or_unpack_int (ptr, &var_datasize);
  ptr = or_unpack_int (ptr, &flag);
  ptr = or_unpack_int (ptr, &query_timeout);

  if (var_count && var_datasize)
    {
      csserror = css_receive_data_from_client (thread_p->conn_entry, rid, &var_data, (int *) &var_actual_datasize);
      if (csserror)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  goto cleanup;
	}
    }

  is_tran_auto_commit = IS_TRAN_AUTO_COMMIT (flag);
  xsession_set_tran_auto_commit (thread_p, is_tran_auto_commit);

  /*
   * After this point, xqmgr_prepare_and_execute_query has assumed
   * responsibility for freeing xasl_stream...
   */
  q_result =
	  xqmgr_prepare_and_execute_query (thread_p, xasl_stream, xasl_stream_size, &query_id, var_count, var_data, &flag,
	      query_timeout);
  if (var_data)
    {
      thread_p->release_packet (var_data);
      var_data = NULL;
    }

  if (xasl_stream)
    {
      thread_p->release_packet (xasl_stream);
      xasl_stream = NULL;
    }

  if (q_result == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      listid_length = 0;
    }
  else
    {
      listid_length = or_listid_length (q_result);
    }

  /* listid_length can be reset after pb_fetch() return move this after reset statement ptr = or_pack_int(ptr,
   * listid_length); */

  if (listid_length)
    {
      if (VPID_ISNULL (&q_result->first_vpid))
	{
	  page_ptr = NULL;
	}
      else
	{
	  page_ptr = qmgr_get_old_page_read_only (thread_p, &q_result->first_vpid, q_result->tfile_vfid);
	}

      if (page_ptr)
	{
	  if ((QFILE_GET_TUPLE_COUNT (page_ptr) == -2) || (QFILE_GET_OVERFLOW_PAGE_ID (page_ptr) != NULL_PAGEID))
	    {
	      page_size = DB_PAGESIZE;
	    }
	  else
	    {
	      int offset = QFILE_GET_LAST_TUPLE_OFFSET (page_ptr);

	      page_size = (offset + QFILE_GET_TUPLE_LENGTH (page_ptr + offset));
	    }

	  /* to free page_ptr early */
	  aligned_page_buf = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, page_size);
	  if (aligned_page_buf != NULL)
	    {
	      memcpy (aligned_page_buf, page_ptr, page_size);
	    }
	  else
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) page_size);
	      (void) return_error_to_client (thread_p, rid);
	      page_size = 0;
	      listid_length = 0;
	    }
	  qmgr_free_old_page_and_init (thread_p, page_ptr, q_result->tfile_vfid);
	}
      else
	{
	  /*
	   * During query execution, ER_LK_UNILATERALLY_ABORTED may have
	   * occurred.
	   * xqmgr_sync_query() had set this error
	   * so that the transaction will be rolled back.
	   */
	  if (er_errid () < 0)
	    {
	      (void) return_error_to_client (thread_p, rid);
	      listid_length = 0;
	    }
	  /* if query type is not select, page ptr can be null */
	}

      if ((page_size > DB_PAGESIZE) || (page_size < 0))
	{
	  page_size = 0;
	}

      if (listid_length > 0)
	{
	  list_data = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, listid_length);
	  if (list_data == NULL)
	    {
	      listid_length = 0;
	    }
	}

      if (list_data)
	{
	  or_pack_listid (list_data, q_result);
	}
    }
  else
    {
      /* pack a couple of zeros for page_size and query_id since the client will unpack them. */
      listid_length = 0;
      page_size = 0;
      query_id = 0;
    }

  ptr = or_pack_int (reply, (int) QUERY_END);
  ptr = or_pack_int (ptr, listid_length);
  ptr = or_pack_int (ptr, page_size);
  ptr = or_pack_int (ptr, dummy_plan_size);
  ptr = or_pack_ptr (ptr, query_id);

#if !defined(NDEBUG)
  /* suppress valgrind UMW error */
  memset (ptr, 0, OR_ALIGNED_BUF_SIZE (a_reply) - (ptr - reply));
#endif

  deleter = [list_data, aligned_page_buf]() noexcept
  {
    if (list_data)
      {
	shmem_heap_free (list_data);
      }
    if (aligned_page_buf)
      {
	shmem_heap_free (aligned_page_buf);
      }
  };
  css_send_reply_and_2_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), list_data,
				       listid_length, aligned_page_buf, page_size, std::move (deleter));

cleanup:
  if (xasl_stream)
    {
      thread_p->release_packet (xasl_stream);
    }

  if (var_data)
    {
      thread_p->release_packet (var_data);
    }

  /* since the listid was copied over to the client, we don't need this one on the server */
  if (q_result)
    {
      QFILE_FREE_AND_INIT_LIST_ID (q_result);
    }
}

/*
 * sqmgr_end_query -
 *
 * return:
 *
 *   thrd(in):
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sqmgr_end_query (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  QUERY_ID query_id;
  int error_code = NO_ERROR;
  int all_error_code = NO_ERROR;
  int n_query_ids = 0, i = 0;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &n_query_ids);
  if (!net_check_request_count (request, reqlen, ptr, n_query_ids, INT_MAX, OR_PTR_SIZE, PTR_ALIGNMENT))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  for (i = 0; i < n_query_ids; i++)
    {
      ptr = or_unpack_ptr (ptr, &query_id);
      if (query_id > 0)
	{
	  error_code = xqmgr_end_query (thread_p, query_id);
	  if (error_code != NO_ERROR)
	    {
	      all_error_code = error_code;
	      /* Continue to try to close as many queries as possible. */
	    }
	}
    }
  if (all_error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, all_error_code);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sqmgr_drop_all_query_plans - Process a SERVER_QM_DROP_ALL_PLANS request
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 * Clear all XASL cache entires out upon request of the client.
 * This function is a counter part to qmgr_drop_all_query_plans().
 */
void
sqmgr_drop_all_query_plans (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int status;
  char *reply;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;

  reply = OR_ALIGNED_BUF_START (a_reply);

  /* call the server routine of query drop plan */
  status = xqmgr_drop_all_query_plans (thread_p);
  if (status != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  /* pack status (DB_IN32) as a reply */
  (void) or_pack_int (reply, status);

  /* send reply and data to the client */
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sqmgr_bind_variant - Process a NET_SERVER_QM_BIND_VARIANT request: find or reserve the plan
 *   variant of a cached query that suits a fingerprint, or register the plan a reserved variant
 *   compiled to.
 *   This function is a counter part to qmgr_bind_variant().
 *
 * return:
 *
 *   rid(in):
 *   request(in): packed BIND_VARIANT_REQUEST
 *   reqlen(in):
 */
void
sqmgr_bind_variant (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BIND_VARIANT_REQUEST req;
  BIND_VARIANT_REPLY reply;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_BIND_VARIANT_REPLY_SIZE) a_reply;
  char *reply_buf = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  INT64 sig = 0;
  int status, i, j;

  memset (&req, 0, sizeof (req));
  memset (&reply, 0, sizeof (reply));

  ptr = or_unpack_sha1 (request, &req.sha1);
  OR_UNPACK_CACHE_TIME (ptr, &req.time_stored);
  ptr = or_unpack_int (ptr, &req.op);
  ptr = or_unpack_int (ptr, &req.limit);
  ptr = or_unpack_int (ptr, &req.variant);
  ptr = or_unpack_int (ptr, &req.fp.terms);
  ptr = or_unpack_int64 (ptr, &sig);
  req.plan_sig = (UINT64) sig;
  ptr = or_unpack_double (ptr, &req.band);
  ptr = or_unpack_double (ptr, &req.floor);
  for (i = 0; i < BIND_WATCH_MAX_TERMS; i++)
    {
      ptr = or_unpack_double (ptr, &req.fp.rows[i]);
    }
  if (req.fp.terms < 0 || req.fp.terms > BIND_WATCH_MAX_TERMS)
    {
      req.fp.terms = 0;
    }

  status = xcache_bind_variant (thread_p, &req, &reply);
  if (status != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply_buf, status);
  ptr = or_pack_int (ptr, reply.result);
  ptr = or_pack_int (ptr, reply.variant);
  ptr = or_pack_int (ptr, reply.state);
  ptr = or_pack_int (ptr, reply.compiles);
  ptr = or_pack_int (ptr, reply.plans);
  ptr = or_pack_int (ptr, reply.pending);
  ptr = or_pack_int (ptr, reply.n_records);
  for (i = 0; i < BIND_VARIANT_MAX_COMPILES; i++)
    {
      ptr = or_pack_int (ptr, (i < reply.n_records) ? reply.records[i].variant : -1);
      ptr = or_pack_int (ptr, (i < reply.n_records) ? reply.records[i].fp.terms : 0);
    }
  for (i = 0; i < BIND_VARIANT_MAX_COMPILES; i++)
    {
      for (j = 0; j < BIND_WATCH_MAX_TERMS; j++)
	{
	  ptr = or_pack_double (ptr, (i < reply.n_records) ? reply.records[i].fp.rows[j] : 0.0);
	}
    }

  css_send_data_to_client (thread_p->conn_entry, rid, reply_buf, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sqmgr_drop_query_plans_by_sha1 - Process a NET_SERVER_QM_QUERY_DROP_SHA1_PLANS request
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 * Clear sha1 XASL cache entries out upon request of the client.
 * This function is a counter part to qmgr_drop_query_plans_by_sha1().
 */
void
sqmgr_drop_query_plans_by_sha1 (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int status;
  char *reply, *sha1;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;

  reply = OR_ALIGNED_BUF_START (a_reply);
  or_unpack_string_nocopy (request, &sha1);

  /* call the server routine of query drop plan */
  status = xqmgr_drop_query_plans_by_sha1 (thread_p, sha1);
  if (status != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  /* pack status (DB_IN32) as a reply */
  (void) or_pack_int (reply, status);

  /* send reply and data to the client */
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sqmgr_get_xasl_stmt_info - Process a NET_SERVER_QM_QUERY_GET_STMT_INFO request
 *
 * return:
 *
 *   rid(in):
 *   request(in): the XASL_ID
 *   reqlen(in):
 *
 * NOTE: This function is a counter part to qmgr_get_xasl_stmt_info().
 */
void
sqmgr_get_xasl_stmt_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  XASL_ID xasl_id;
  XASL_STMT_INFO stmt_info;
  bool found = false;
  char *ptr, *reply, *reply_buffer = NULL;
  int reply_buffer_size = 0;
  int error;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE + OR_INT_SIZE) a_reply;

  reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = request;
  OR_UNPACK_XASL_ID (ptr, &xasl_id);

  error = xqmgr_get_xasl_stmt_info (thread_p, &xasl_id, &stmt_info, &found);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      found = false;
    }
  else if (found)
    {
      reply_buffer_size = xasl_stmt_info_get_packed_size (stmt_info);
      reply_buffer = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, reply_buffer_size);
      if (reply_buffer == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) reply_buffer_size);
	  (void) return_error_to_client (thread_p, rid);
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  reply_buffer_size = 0;
	  found = false;
	}
      else
	{
	  (void) xasl_stmt_info_pack (reply_buffer, stmt_info);
	}
    }

  ptr = or_pack_int (reply, reply_buffer_size);
  ptr = or_pack_int (ptr, error);
  ptr = or_pack_int (ptr, found ? 1 : 0);

  auto deleter = [reply_buffer]() noexcept
  {
    if (reply_buffer != NULL)
      {
	shmem_heap_free (reply_buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), reply_buffer,
				     reply_buffer_size, std::move (deleter));
}

/*
 * sqmgr_drop_query_clones - Process a NET_SERVER_QM_QUERY_DROP_CLONES request
 *
 * return:
 *
 *   rid(in):
 *   request(in): sha1 of the plans whose clones are dropped; NULL for all plans
 *   reqlen(in):
 */
void
sqmgr_drop_query_clones (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int status;
  char *reply, *sha1;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;

  reply = OR_ALIGNED_BUF_START (a_reply);
  or_unpack_string_nocopy (request, &sha1);

  status = xqmgr_drop_query_clones (thread_p, sha1);
  if (status != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  /* pack status (DB_IN32) as a reply */
  (void) or_pack_int (reply, status);

  /* send reply and data to the client */
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}


/*
 * sqmgr_dump_query_plans -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sqmgr_dump_query_plans (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int send_size;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &buffer_size);

  buffer = (char *) db_private_alloc (thread_p, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("qplan_dump_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());

  xqmgr_dump_query_plans (thread_p, outfp);
  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }

  fclose (outfp);
  db_private_free_and_init (thread_p, buffer);
}

/*
 * sqmgr_dump_query_cache -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sqmgr_dump_query_cache (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int send_size;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &buffer_size);

  buffer = (char *) db_private_alloc (thread_p, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("qcache_dump_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());

  xqmgr_dump_query_cache (thread_p, outfp);
  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }
  fclose (outfp);
  db_private_free_and_init (thread_p, buffer);
}

/*
 * sqp_get_sys_timestamp -
 *
 * return:
 *
 *   rid(in):
 *
 * NOTE:
 */
void
sqp_get_sys_timestamp (THREAD_ENTRY *thread_p, unsigned int rid, char *request_ignore, int reqlen_ignore)
{
#if defined(ENABLE_UNUSED_FUNCTION)
  OR_ALIGNED_BUF (OR_UTIME_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  DB_VALUE sys_timestamp;

  db_sys_timestamp (&sys_timestamp);
  (void) or_pack_utime (reply, * (DB_TIMESTAMP *) db_get_timestamp (&sys_timestamp));
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
#endif /* ENABLE_UNUSED_FUNCTION */
}

/*
 * sserial_get_current_value -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sserial_get_current_value (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error_status = NO_ERROR;
  DB_VALUE cur_val;
  OID oid;
  int cached_num;
  int buffer_length;
  char *buffer;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *p;

  p = or_unpack_oid (request, &oid);
  p = or_unpack_int (p, &cached_num);

  error_status = xserial_get_current_value (thread_p, &cur_val, &oid, cached_num);
  if (error_status != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      error_status = er_errid ();
      buffer_length = 0;
      buffer = NULL;
    }
  else
    {
      buffer_length = or_db_value_size (&cur_val);
      buffer = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, buffer_length);
      if (buffer == NULL)
	{
	  error_status = ER_OUT_OF_VIRTUAL_MEMORY;
	  buffer_length = 0;
	}
    }
  p = or_pack_int (reply, buffer_length);
  p = or_pack_int (p, error_status);

  if (buffer == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      buffer_length = 0;
    }
  else
    {
      (void) or_pack_value (buffer, &cur_val);
      db_value_clear (&cur_val);
    }

  auto deleter = [buffer]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), buffer,
				     buffer_length, std::move (deleter));
}

/*
 * sserial_get_next_value -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sserial_get_next_value (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  DB_VALUE next_val;
  OID oid;
  char *buffer;
  int cached_num, num_alloc, is_auto_increment;
  int buffer_length, errid;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *p;

  p = or_unpack_oid (request, &oid);
  p = or_unpack_int (p, &cached_num);
  p = or_unpack_int (p, &num_alloc);
  p = or_unpack_int (p, &is_auto_increment);

  /*
   * If a client wants to generate AUTO_INCREMENT value during client-side
   * insertion, a server should update LAST_INSERT_ID on a session.
   */
  errid = xserial_get_next_value (thread_p, &next_val, &oid, cached_num, num_alloc, is_auto_increment, true);

  if (errid != NO_ERROR)
    {
      buffer_length = 0;
      buffer = NULL;
    }
  else
    {
      buffer_length = or_db_value_size (&next_val);
      buffer = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, buffer_length);
      if (buffer == NULL)
	{
	  buffer_length = 0;
	  errid = ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  p = or_pack_int (reply, buffer_length);
  p = or_pack_int (p, errid);

  if (buffer == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
    }
  else
    {
      (void) or_pack_value (buffer, &next_val);
      db_value_clear (&next_val);
    }

  auto deleter = [buffer]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), buffer,
				     buffer_length, std::move (deleter));
}

/*
 * sserial_decache -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sserial_decache (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID oid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_oid (request, &oid);
  xserial_decache (thread_p, &oid);

  (void) or_pack_int (reply, NO_ERROR);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssynonym_remove_xasl_by_oid -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ssynonym_remove_xasl_by_oid (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID oid;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_oid (request, &oid);
  xsynonym_remove_xasl_by_oid (thread_p, &oid);

  (void) or_pack_int (reply, NO_ERROR);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * smnt_server_start_stats -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
smnt_server_start_stats (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  perfmon_start_watch (thread_p);

  (void) or_pack_int (reply, NO_ERROR);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * smnt_server_stop_stats -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
smnt_server_stop_stats (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  perfmon_stop_watch (thread_p);
  /* dummy reply message */
  (void) or_pack_int (reply, 1);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * smnt_server_copy_stats -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
smnt_server_copy_stats (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *reply = NULL;
  int nr_statistic_values;
  UINT64 *stats = NULL;

  nr_statistic_values = perfmon_get_number_of_statistic_values ();
  stats = perfmon_allocate_values ();

  if (stats == NULL)
    {
      ASSERT_ERROR ();
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  reply = perfmon_allocate_packed_values_buffer ();
  if (reply == NULL)
    {
      ASSERT_ERROR ();
      perfmon_free_values (stats);
      stats = NULL;
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  xperfmon_server_copy_stats (thread_p, stats, true);
  perfmon_pack_stats (reply, stats);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, nr_statistic_values * sizeof (UINT64));
  perfmon_free_values (stats);
  stats = NULL;
  perfmon_free_packed_values_buffer (reply);
  reply = NULL;
}

/*
 * smnt_server_copy_global_stats -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
smnt_server_copy_global_stats (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *reply = NULL;
  int nr_statistic_values;
  UINT64 *stats = NULL;

  nr_statistic_values = perfmon_get_number_of_statistic_values ();
  stats = perfmon_allocate_values ();
  if (stats == NULL)
    {
      ASSERT_ERROR ();
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  reply = perfmon_allocate_packed_values_buffer ();
  if (reply == NULL)
    {
      ASSERT_ERROR ();
      perfmon_free_values (stats);
      stats = NULL;
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  xperfmon_server_copy_global_stats (stats);
  perfmon_pack_stats (reply, stats);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, nr_statistic_values * sizeof (UINT64));
  perfmon_free_values (stats);
  stats = NULL;
  perfmon_free_packed_values_buffer (reply);
  reply = NULL;
}

/*
 * sct_check_rep_dir -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sct_check_rep_dir (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID classoid;
  OID rep_dir;
  int success;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_OID_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_oid (request, &classoid);
  OID_SET_NULL (&rep_dir);	/* init */

  success = xcatalog_check_rep_dir (thread_p, &classoid, &rep_dir);
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  assert (success != NO_ERROR || !OID_ISNULL (&rep_dir));

  ptr = or_pack_int (reply, (int) success);
  ptr = or_pack_oid (ptr, &rep_dir);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * xs_receive_data_from_client -
 *
 * return:
 *
 *   area(in):
 *   datasize(in):
 *
 * NOTE:
 */
int
xs_receive_data_from_client (THREAD_ENTRY *thread_p, char **area, int *datasize)
{
  return xs_receive_data_from_client_with_timeout (thread_p, area, datasize, -1);
}

/*
 * xs_receive_data_from_client_with_timeout -
 *
 * return:
 *
 *   area(in):
 *   datasize(in):
 *   timeout (in):
 *
 * NOTE:
 */
int
xs_receive_data_from_client_with_timeout (THREAD_ENTRY *thread_p, char **area, int *datasize, int timeout)
{
  unsigned int rid;
  int rc = 0;
  bool continue_checking = true;

  if (*area)
    {
      thread_p->release_packet (*area);
      *area = NULL;
    }
  rid = css_get_comm_request_id (thread_p);

  rc = css_receive_data_from_client_with_timeout (thread_p->conn_entry, rid, area, (int *) datasize, timeout);

  if (rc == TIMEDOUT_ON_QUEUE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATA_RECEIVE_TIMEDOUT, 0);
      return ER_NET_DATA_RECEIVE_TIMEDOUT;
    }
  else if (rc != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      return ER_FAILED;
    }

  if (logtb_is_interrupted (thread_p, false, &continue_checking))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * slocator_assign_oid_batch -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_assign_oid_batch (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  LC_OIDSET *oidset = NULL;

  /* the oid set is packed back into the request, so it must lie within the request */
  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE)
      || !net_check_packed_oid_set (request, reqlen, request + OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  /* skip over the word at the front reserved for the return code */
  oidset = locator_unpack_oid_set_to_new (thread_p, request + OR_INT_SIZE);
  if (oidset == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      /* the client waits for a reply after the error */
      or_pack_int (request, ER_FAILED);
      css_send_data_to_client (thread_p->conn_entry, rid, request, reqlen);
      return;
    }

  success = xlocator_assign_oid_batch (thread_p, oidset);

  /* the buffer we send back is identical in size to the buffer that was received so we can reuse it. */

  /* first word is reserved for return code */
  or_pack_int (request, success);
  if (success == NO_ERROR)
    {
      if (locator_pack_oid_set (request + OR_INT_SIZE, oidset) == NULL)
	{
	  /* trouble packing oidset for the return trip, severe error */
	  success = ER_FAILED;
	  or_pack_int (request, success);
	}
    }

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  css_send_data_to_client (thread_p->conn_entry, rid, request, reqlen);

  locator_free_oid_set (thread_p, oidset);
}

/*
 * slocator_find_lockhint_class_oids -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_find_lockhint_class_oids (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int num_classes;
  char **many_classnames;
  LOCK *many_locks = NULL;
  int *many_need_subclasses = NULL;
  OID *guessed_class_oids = NULL;
  int *guessed_class_chns = NULL;
  LC_PREFETCH_FLAGS *many_flags = NULL;
  int quit_on_errors, lock_rr_tran;
  LC_FIND_CLASSNAME allfind = LC_CLASSNAME_ERROR;
  LC_LOCKHINT *found_lockhint;
  LC_COPYAREA *copy_area;
  char *desc_ptr = NULL;
  int desc_size;
  char *content_ptr;
  int content_size;
  char *ptr;
  int num_objs = 0;
  char *packed = NULL;
  int packed_size;
  int send_size = 0;
  int i;
  int malloc_size;
  const size_t malloc_size_per_class = (sizeof (char *) + sizeof (LOCK) + sizeof (int) + sizeof (int) + sizeof (OID)
					+ sizeof (int));
  char *malloc_area;
  bool auth_own_change;
  INT64 auth_epoch;
  OR_ALIGNED_BUF (NET_SENDRECV_BUFFSIZE + NET_COPY_AREA_SENDRECV_SIZE + OR_INT_SIZE + OR_INT_SIZE
		  + OR_INT64_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  found_lockhint = NULL;
  copy_area = NULL;

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE * 3))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &num_classes);
  ptr = or_unpack_int (ptr, &quit_on_errors);
  ptr = or_unpack_int (ptr, &lock_rr_tran);

  /* each class is a string, a lock, three ints and an OID in the request. The string takes at least its length word.
   * malloc_size is an int, so it must not overflow. */
  if (!net_check_request_count (request, reqlen, ptr, num_classes, (int) (INT_MAX / malloc_size_per_class),
				OR_INT_SIZE * 5 + OR_OID_SIZE, 1))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  malloc_size = (int) (malloc_size_per_class * num_classes);

  malloc_area = (char *) db_private_alloc (thread_p, malloc_size);
  if (malloc_area != NULL)
    {
      many_classnames = (char **) malloc_area;
      many_locks = (LOCK *) ((char *) malloc_area + (sizeof (char *) * num_classes));
      many_need_subclasses = (int *) ((char *) many_locks + (sizeof (LOCK) * num_classes));
      many_flags = (LC_PREFETCH_FLAGS *) ((char *) many_need_subclasses + (sizeof (int) * num_classes));
      guessed_class_oids = (OID *) ((char *) many_flags + (sizeof (int) * num_classes));
      guessed_class_chns = (int *) ((char *) guessed_class_oids + (sizeof (OID) * num_classes));

      for (i = 0; i < num_classes; i++)
	{
	  ptr = or_unpack_string_nocopy (ptr, &many_classnames[i]);
	  ptr = or_unpack_lock (ptr, &many_locks[i]);
	  ptr = or_unpack_int (ptr, &many_need_subclasses[i]);
	  ptr = or_unpack_int (ptr, (int *) &many_flags[i]);
	  ptr = or_unpack_oid (ptr, &guessed_class_oids[i]);
	  ptr = or_unpack_int (ptr, &guessed_class_chns[i]);
	}

      allfind =
	      xlocator_find_lockhint_class_oids (thread_p, num_classes, (const char **) many_classnames, many_locks,
		  many_need_subclasses, many_flags, guessed_class_oids, guessed_class_chns,
		  quit_on_errors, &found_lockhint, &copy_area);
    }
  if (allfind != LC_CLASSNAME_EXIST)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if ((LOCK) lock_rr_tran != NULL_LOCK)
    {
      /* lock the object common for RR transactions. This is used in ALTER TABLE ADD COLUMN NOT NULL scenarios */
      if (xtran_lock_rep_read (thread_p, (LOCK) lock_rr_tran) != NO_ERROR)
	{
	  /* the client takes LC_CLASSNAME_EXIST to mean that it holds this lock */
	  allfind = LC_CLASSNAME_ERROR;
	  (void) return_error_to_client (thread_p, rid);
	}
    }

  if (found_lockhint != NULL && found_lockhint->length > 0)
    {
      send_size = locator_pack_lockhint (found_lockhint, true);

      packed = found_lockhint->packed;
      packed_size = found_lockhint->packed_size;

      if (!packed)
	{
	  (void) return_error_to_client (thread_p, rid);
	  allfind = LC_CLASSNAME_ERROR;
	  if (copy_area != NULL)
	    {
	      /* an error carries no objects: the client would take them for the part that is missing */
	      locator_free_copy_area (copy_area);
	      copy_area = NULL;
	    }
	}
    }

  if (copy_area != NULL)
    {
      num_objs = locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, true);
    }
  else
    {
      desc_ptr = NULL;
      desc_size = 0;
      content_ptr = NULL;
      content_size = 0;
    }

  /* Send sizes of databuffer and copy area (descriptor + content) */

  ptr = or_pack_int (reply, send_size);
  ptr = or_pack_int (ptr, num_objs);
  ptr = or_pack_int (ptr, desc_size);
  ptr = or_pack_int (ptr, content_size);

  ptr = or_pack_int (ptr, allfind);

  /* the authorization epoch that the transaction's reads see, so that the client can keep the privileges it computed
   * in an earlier transaction while no authorization change has committed since */
  auth_epoch = logtb_get_auth_epoch_of_view (thread_p, &auth_own_change);
  ptr = or_pack_int (ptr, auth_own_change ? 1 : 0);
  ptr = or_pack_int64 (ptr, auth_epoch);

  if (copy_area == NULL && found_lockhint == NULL)
    {
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }
  else
    {
      auto free_reply = [copy_area, found_lockhint, desc_ptr]() noexcept
      {
	if (copy_area)
	  {
	    locator_free_copy_area (copy_area);
	  }
	if (found_lockhint)
	  {
	    locator_free_lockhint (found_lockhint);
	  }
	if (desc_ptr)
	  {
	    shmem_heap_free (desc_ptr);
	  }
      };
      std::function<void ()> deleter;
      if (!net_make_reply_deleter (deleter, free_reply))
	{
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	}
      else
	{
	  css_send_reply_and_3_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), packed,
					       send_size, desc_ptr, desc_size, content_ptr, content_size, std::move (deleter));
	}
    }

  if (malloc_area)
    {
      db_private_free_and_init (thread_p, malloc_area);
    }
}

/*
 * slocator_fetch_lockhint_classes -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_fetch_lockhint_classes (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  LC_COPYAREA *copy_area;
  LC_LOCKHINT *lockhint;
  OR_ALIGNED_BUF (NET_SENDRECV_BUFFSIZE + NET_COPY_AREA_SENDRECV_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *desc_ptr, *content_ptr;
  int desc_size, content_size;
  char *packed = NULL;
  int packed_size;
  char *ptr;
  bool first_call;
  int num_objs;

  int send_size;

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &packed_size);

  if (packed_size == 0 || css_receive_data_from_client (thread_p->conn_entry, rid, &packed, (int *) &packed_size))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      if (packed)
	{
	  thread_p->release_packet (packed);
	}
      return;
    }

  /* packed_size is now the size that was actually received */
  if (!net_check_packed_lockhint (packed, packed_size))
    {
      if (packed != NULL)
	{
	  thread_p->release_packet (packed);
	}
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  lockhint = locator_allocate_and_unpack_lockhint (packed, packed_size, true, false);
  thread_p->release_packet (packed);

  if ((lockhint == NULL) || (lockhint->length <= 0))
    {
      (void) return_error_to_client (thread_p, rid);
      ptr = or_pack_int (reply, 0);
      ptr = or_pack_int (ptr, 0);
      ptr = or_pack_int (ptr, 0);
      ptr = or_pack_int (ptr, 0);
      ptr = or_pack_int (ptr, ER_FAILED);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      return;
    }

  first_call = true;
  do
    {
      desc_ptr = NULL;
      num_objs = 0;

      copy_area = NULL;
      success = xlocator_fetch_lockhint_classes (thread_p, lockhint, &copy_area);
      if (success != NO_ERROR)
	{
	  (void) return_error_to_client (thread_p, rid);
	}

      send_size = locator_pack_lockhint (lockhint, first_call);
      if (send_size == 0)
	{
	  /* no memory for it. With success alone the client would lose its connection, and this loop would not end */
	  if (success == NO_ERROR)
	    {
	      (void) return_error_to_client (thread_p, rid);
	    }
	  success = ER_FAILED;
	  if (copy_area != NULL)
	    {
	      /* an error carries no objects: the client would take them for the part that is missing */
	      locator_free_copy_area (copy_area);
	      copy_area = NULL;
	    }
	}

      if (copy_area != NULL)
	{
	  num_objs = locator_send_copy_area (copy_area, &content_ptr, &content_size, &desc_ptr, &desc_size, true);
	}
      else
	{
	  desc_ptr = NULL;
	  desc_size = 0;
	  content_ptr = NULL;
	  content_size = 0;
	}

      /* Send sizes of databuffer and copy area (descriptor + content) */

      packed = lockhint->packed;
      packed_size = lockhint->packed_size;

      ptr = or_pack_int (reply, send_size);
      ptr = or_pack_int (ptr, num_objs);
      ptr = or_pack_int (ptr, desc_size);
      ptr = or_pack_int (ptr, content_size);

      ptr = or_pack_int (ptr, success);

      if (copy_area == NULL && lockhint == NULL)
	{
	  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
	}
      else
	{
	  auto free_reply = [packed, packed_size, copy_area, desc_ptr]() noexcept
	  {
	    if (packed)
	      {
		locator_free_packed (packed, packed_size);
	      }
	    if (copy_area)
	      {
		locator_free_copy_area (copy_area);
	      }
	    if (desc_ptr)
	      {
		shmem_heap_free (desc_ptr);
	      }
	  };
	  std::function<void ()> deleter;
	  if (!net_make_reply_deleter (deleter, free_reply))
	    {
	      lockhint->packed = NULL;
	      lockhint->packed_size = 0;
	      css_send_abort_to_client (thread_p->conn_entry, rid);
	      break;
	    }
	  css_send_reply_and_3_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), packed,
					       send_size, desc_ptr, desc_size, content_ptr, content_size, std::move (deleter));
	  /* packed area must not be shared */
	  lockhint->packed = NULL;
	  lockhint->packed_size = 0;
	}
      first_call = false;
    }
  while (send_size > 0 && copy_area && lockhint && ((lockhint->num_classes > lockhint->num_classes_processed)));

  if (lockhint)
    {
      locator_free_lockhint (lockhint);
    }
}

/*
 * sthread_kill_tran_index -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sthread_kill_tran_index (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success;
  int kill_tran_index;
  int kill_pid;
  char *kill_user;
  char *kill_host;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_int (request, &kill_tran_index);
  ptr = or_unpack_string_nocopy (ptr, &kill_user);
  ptr = or_unpack_string_nocopy (ptr, &kill_host);
  ptr = or_unpack_int (ptr, &kill_pid);

  success = (xlogtb_kill_tran_index (thread_p, kill_tran_index, kill_user, kill_host, kill_pid)
	     == NO_ERROR) ? NO_ERROR : ER_FAILED;
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sthread_kill_or_interrupt_tran -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sthread_kill_or_interrupt_tran (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success = NO_ERROR;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int i = 0;
  int *tran_index_list = NULL;
  int num_tran_index = 0, interrupt_only = 0;
  int num_killed_tran = 0;
  int client_claims_dba_group = 0;

  /* read only to stay in step with the request; the server decides */
  if (reqlen >= OR_INT_SIZE * 3)
    {
      ptr = or_unpack_int (request, &client_claims_dba_group);
      ptr = or_unpack_int (ptr, &num_tran_index);
    }

  /* the request is the flag, the count, the indexes and interrupt_only, so its
   * length is fixed by the count; a crafted count would otherwise read past the
   * buffer or free an uninitialised pointer */
  if (num_tran_index <= 0 || (reqlen - OR_INT_SIZE * 3) % OR_INT_SIZE != 0
      || num_tran_index != (reqlen - OR_INT_SIZE * 3) / OR_INT_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT_SIZE * 3, reqlen);
      (void) return_error_to_client (thread_p, rid);
      ptr = or_pack_int (reply, ER_NET_DATASIZE_MISMATCH);
      ptr = or_pack_int (ptr, 0);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      return;
    }

  ptr = or_unpack_int_array (ptr, num_tran_index, &tran_index_list);
  if (ptr == NULL)
    {
      /* allocation failure */
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }
  ptr = or_unpack_int (ptr, &interrupt_only);

  for (i = 0; i < num_tran_index; i++)
    {
      success = xlogtb_kill_or_interrupt_tran (thread_p, tran_index_list[i], (bool) interrupt_only);
      if (success == NO_ERROR)
	{
	  num_killed_tran++;
	}
      else if (success == ER_KILL_TR_NOT_ALLOWED)
	{
	  (void) return_error_to_client (thread_p, rid);
	  break;
	}
      else
	{
	  /* error not related with authorization is ignored and keep running */
	  success = NO_ERROR;
	}
    }

  ptr = or_pack_int (reply, success);
  ptr = or_pack_int (ptr, num_killed_tran);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  if (tran_index_list)
    {
      db_private_free (NULL, tran_index_list);
    }
}

/*
 * sthread_dump_cs_stat -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sthread_dump_cs_stat (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int send_size;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &buffer_size);

  buffer = (char *) db_private_alloc (NULL, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("thread_cs_dump_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (NULL, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());

  sync_dump_statistics (outfp, SYNC_TYPE_ALL);

  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }
  fclose (outfp);
  db_private_free_and_init (NULL, buffer);
}

/*
 * slogtb_get_pack_tran_table -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 */
void
slogtb_get_pack_tran_table (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *buffer, *ptr;
  int size;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int error;
  int include_query_exec_info;

  (void) or_unpack_int (request, &include_query_exec_info);

  error = xlogtb_get_pack_tran_table (thread_p, &buffer, &size, include_query_exec_info);

  if (error != NO_ERROR)
    {
      ptr = or_pack_int (reply, 0);
      ptr = or_pack_int (ptr, error);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }
  else
    {
      ptr = or_pack_int (reply, size);
      ptr = or_pack_int (ptr, error);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, size);
#if !defined (NDEBUG)
      assert (workmem_thread_heap_owned_by_self (thread_p->private_heap_id));
#endif
      db_private_free_and_init (thread_p, buffer);
    }
}

/*
 * slog_2pc_get_pack_global_tran_info - distributed (2PC) transaction information for tranlist --global
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 */
void
slog_2pc_get_pack_global_tran_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *buffer = NULL, *ptr;
  int size = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int error;

  error = xlog_2pc_get_pack_global_tran_info (thread_p, &buffer, &size);

  if (error != NO_ERROR)
    {
      ptr = or_pack_int (reply, 0);
      ptr = or_pack_int (ptr, error);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }
  else
    {
      ptr = or_pack_int (reply, size);
      ptr = or_pack_int (ptr, error);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, size);
      db_private_free_and_init (thread_p, buffer);
    }
}

/*
 * net_unpack_2pc_xid - unpack the XID of NET_SERVER_LOG_2PC_RESOLVE and NET_SERVER_LOG_2PC_CHECK_HEURISTIC:
 *                      formatID, gtrid_length and bqual_length as ints, then the XIDDATASIZE bytes of data
 *
 * return: the request past the XID, or NULL if the XID is not valid
 */
static char *
net_unpack_2pc_xid (char *ptr, XID *xid)
{
  int format_id, gtrid_length, bqual_length;

  ptr = or_unpack_int (ptr, &format_id);
  ptr = or_unpack_int (ptr, &gtrid_length);
  ptr = or_unpack_int (ptr, &bqual_length);

  memset (xid, 0, sizeof (XID));
  if (gtrid_length < 0 || gtrid_length > MAXGTRIDSIZE || bqual_length < 0 || bqual_length > MAXBQUALSIZE)
    {
      return NULL;
    }
  xid->formatID = format_id;
  xid->gtrid_length = gtrid_length;
  xid->bqual_length = bqual_length;
  memcpy (xid->data, ptr, (size_t) (gtrid_length + bqual_length));

  return ptr + XIDDATASIZE;
}

/*
 * slog_2pc_resolve - cubrid killtran on a distributed (2PC) transaction
 *
 * return:
 *
 *   rid(in):
 *   request(in): op, tran_index, has_xid, gtrid, bqual, then the XID (net_unpack_2pc_xid)
 *   reqlen(in):
 *
 * NOTE: the reply is the error code and the transaction index the client runs under afterwards.
 */
void
slog_2pc_resolve (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int op, tran_index, has_xid, gtrid, bqual;
  int new_tran_index = NULL_TRAN_INDEX;
  int error = NO_ERROR;
  XID xid;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE * 8 + XIDDATASIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &op);
  ptr = or_unpack_int (ptr, &tran_index);
  ptr = or_unpack_int (ptr, &has_xid);
  ptr = or_unpack_int (ptr, &gtrid);
  ptr = or_unpack_int (ptr, &bqual);
  ptr = net_unpack_2pc_xid (ptr, &xid);
  if (ptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      error = ER_OBJ_INVALID_ARGUMENTS;
    }
  else
    {
      switch (op)
	{
	case LOG_2PC_RESOLVE_COMMIT_PREPARED:
	case LOG_2PC_RESOLVE_ROLLBACK_PREPARED:
	  error = xlog_2pc_heuristic_end (thread_p, has_xid ? NULL_TRAN_INDEX : tran_index, has_xid ? &xid : NULL, gtrid,
					  op == LOG_2PC_RESOLVE_COMMIT_PREPARED, &new_tran_index);
	  break;
	case LOG_2PC_RESOLVE_FORGET:
	  error = xlog_2pc_forget (thread_p, has_xid ? &xid : NULL, gtrid, bqual);
	  break;
	default:
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
	  error = ER_OBJ_INVALID_ARGUMENTS;
	  break;
	}
    }

  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, error);
  ptr = or_pack_int (ptr, new_tran_index);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slog_2pc_check_heuristic - the CAS checks a decision of a coordinator against a heuristic decision
 *
 * return:
 *
 *   rid(in):
 *   request(in): commit, then the XID (net_unpack_2pc_xid)
 *   reqlen(in):
 */
void
slog_2pc_check_heuristic (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int commit;
  int error;
  XID xid;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE * 4 + XIDDATASIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &commit);
  ptr = net_unpack_2pc_xid (ptr, &xid);
  if (ptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      error = ER_OBJ_INVALID_ARGUMENTS;
    }
  else
    {
      error = xlog_2pc_check_heuristic (thread_p, &xid, commit != 0);
    }

  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slogtb_dump_trantable -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 */
void
slogtb_dump_trantable (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int send_size;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &buffer_size);

  buffer = (char *) db_private_alloc (thread_p, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("logtb_dump_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());

  xlogtb_dump_trantable (thread_p, outfp);
  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }
  fclose (outfp);
  db_private_free_and_init (thread_p, buffer);
}

/*
 * xcallback_console_print -
 *
 * return:
 *
 *   print_str(in):
 */
int
xcallback_console_print (THREAD_ENTRY *thread_p, char *print_str)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  unsigned int rid, rc;
  int data_len, print_len;
  char *ptr;
  char *databuf;

  rid = css_get_comm_request_id (thread_p);
  data_len = or_packed_string_length (print_str, &print_len);

  ptr = or_pack_int (reply, (int) CONSOLE_OUTPUT);
  ptr = or_pack_int (ptr, NO_ERROR);
  ptr = or_pack_int (ptr, data_len);

  databuf = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, data_len);
  if (databuf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) data_len);
      return ER_FAILED;
    }
  ptr = or_pack_string_with_length (databuf, print_str, print_len);

  auto deleter = [buffer = databuf]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  rc =
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), databuf,
	      data_len, std::move (deleter));

  if (rc)
    {
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * xio_send_user_prompt_to_client -
 *
 * return:
 *
 *   prompt_id(in):
 *   prompt(in):
 *   failure_prompt(in):
 *   range_low(in):
 *   range_high(in):
 *   secondary_prompt(in):
 *   reprompt_value(in):
 *
 * NOTE:
 * can be called only in the context of a net_client_callback
 * that is waiting for the size of 3 integers to be returned.
 * presently, on the client side that is bo_backup.
 */
int
xio_send_user_prompt_to_client (THREAD_ENTRY *thread_p, FILEIO_REMOTE_PROMPT_TYPE prompt_id, const char *prompt,
				const char *failure_prompt, int range_low, int range_high, const char *secondary_prompt,
				int reprompt_value)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int prompt_length, strlen1, strlen2, strlen3;
  unsigned int rid, rc;
  char *ptr;
  char *databuf;

  rid = css_get_comm_request_id (thread_p);
  /* need to know length of prompt string we are sending */
  prompt_length = (or_packed_string_length (prompt, &strlen1) + or_packed_string_length (failure_prompt, &strlen2)
		   + OR_INT_SIZE * 2 + or_packed_string_length (secondary_prompt, &strlen3) + OR_INT_SIZE);

  /*
   * Client side caller must be expecting a reply/callback followed
   * by 2 ints, otherwise client will abort due to protocol error
   * Prompt_length tells the receiver how big the followon message is.
   */
  ptr = or_pack_int (reply, (int) ASYNC_OBTAIN_USER_INPUT);
  ptr = or_pack_int (ptr, (int) prompt_id);
  ptr = or_pack_int (ptr, prompt_length);

  databuf = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, prompt_length);
  if (databuf == NULL)
    {
      return ER_FAILED;
    }

  ptr = or_pack_string_with_length (databuf, prompt, strlen1);
  ptr = or_pack_string_with_length (ptr, failure_prompt, strlen2);
  ptr = or_pack_int (ptr, range_low);
  ptr = or_pack_int (ptr, range_high);
  ptr = or_pack_string_with_length (ptr, secondary_prompt, strlen3);
  ptr = or_pack_int (ptr, reprompt_value);

  auto deleter = [buffer = databuf]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  rc =
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), databuf,
	      prompt_length, std::move (deleter));

  if (rc)
    {
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * xlog_send_log_pages_to_client -
 *
 * return:
 * NOTE:
 */
int
xlog_send_log_pages_to_client (THREAD_ENTRY *thread_p, char *logpg_area, int area_size, LOGWR_MODE mode)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  unsigned int rid, rc;
  char *ptr;

  rid = css_get_comm_request_id (thread_p);

  /*
   * Client side caller must be expecting a reply/callback followed
   * by 2 ints, otherwise client will abort due to protocol error
   * Prompt_length tells the receiver how big the followon message is.
   */
  ptr = or_pack_int (reply, (int) GET_NEXT_LOG_PAGES);
  ptr = or_pack_int (ptr, (int) area_size);

  rc =
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), logpg_area,
	      area_size, nullptr);
  if (rc)
    {
      return ER_FAILED;
    }

  er_log_debug (ARG_FILE_LINE, "xlog_send_log_pages_to_client\n");

  return NO_ERROR;
}

/*
 * xlog_get_page_request_with_reply
 *
 * return:
 * NOTE:
 */
int
xlog_get_page_request_with_reply (THREAD_ENTRY *thread_p, LOG_PAGEID *fpageid_ptr, LOGWR_MODE *mode_ptr, int timeout)
{
  char *reply = NULL;
  int reply_size;
  LOG_PAGEID first_pageid;
  int mode;
  char *ptr;
  int error;
  int remote_error;

  /* Obtain success message from the client, without blocking the server. */
  error = xs_receive_data_from_client_with_timeout (thread_p, &reply, &reply_size, timeout);
  if (error != NO_ERROR)
    {
      if (reply)
	{
	  thread_p->release_packet (reply);
	}

      return error;
    }

  assert (reply != NULL);
  ptr = or_unpack_int64 (reply, &first_pageid);
  ptr = or_unpack_int (ptr, &mode);
  ptr = or_unpack_int (ptr, &remote_error);
  thread_p->release_packet (reply);

  *fpageid_ptr = first_pageid;
  *mode_ptr = (LOGWR_MODE) mode;

  er_log_debug (ARG_FILE_LINE, "xlog_get_page_request_with_reply, " "fpageid(%lld), mode(%s)\n",
		(long long) first_pageid,
		mode == LOGWR_MODE_SYNC ? "sync" : (mode == LOGWR_MODE_ASYNC ? "async" : "semisync"));
  return (remote_error != NO_ERROR) ? remote_error : error;
}

/*
 * shf_get_class_num_objs_and_pages -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
shf_get_class_num_objs_and_pages (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  HFID hfid;
  int success, approximation, nobjs, npages;
  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_hfid (request, &hfid);
  ptr = or_unpack_int (ptr, &approximation);

  success = ((xheap_get_class_num_objects_pages (thread_p, &hfid, approximation, &nobjs, &npages) == NO_ERROR)
	     ? NO_ERROR : ER_FAILED);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, (int) success);
  ptr = or_pack_int (ptr, (int) nobjs);
  ptr = or_pack_int (ptr, (int) npages);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sbtree_get_statistics -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sbtree_get_statistics (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BTREE_STATS stat_info;
  int success;
  OR_ALIGNED_BUF (OR_INT_SIZE * 4 + OR_INT64_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_btid (request, &stat_info.btid);
  assert_release (!BTID_IS_NULL (&stat_info.btid));

  /* the reply packs these whatever btree_get_stats () returns; a failure must not send stack bytes */
  stat_info.leafs = 0;
  stat_info.pages = 0;
  stat_info.height = 0;
  stat_info.keys = 0;
  stat_info.pkeys_size = 0;	/* do not request pkeys info */
  stat_info.pkeys = NULL;

  success = btree_get_stats (thread_p, &stat_info, STATS_WITH_SAMPLING);
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, success);
  ptr = or_pack_int (ptr, stat_info.leafs);
  ptr = or_pack_int (ptr, stat_info.pages);
  ptr = or_pack_int (ptr, stat_info.height);
  ptr = or_pack_int64 (ptr, stat_info.keys);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sbtree_get_min_or_max_key () - the smallest or largest key of an index b-tree (xbtree_get_min_or_max_key ())
 *
 * request : BTID, int find_min_key
 * reply   : int data size, int error; data = the packed key (size 0 when the index has no visible key)
 */
void
sbtree_get_min_or_max_key (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BTID btid;
  int find_min_key = 0;
  int error;
  DB_VALUE key;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *buffer = NULL;
  int buffer_length = 0;
  char *ptr;

  db_make_null (&key);

  ptr = or_unpack_btid (request, &btid);
  ptr = or_unpack_int (ptr, &find_min_key);
  assert_release (!BTID_IS_NULL (&btid));

  error = xbtree_get_min_or_max_key (thread_p, &btid, &key, find_min_key);
  if (error != NO_ERROR)
    {
      error = (er_errid () != NO_ERROR) ? er_errid () : error;
    }
  else if (!DB_IS_NULL (&key))
    {
      buffer_length = or_db_value_size (&key);
      buffer = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, buffer_length);
      if (buffer == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) buffer_length);
	  buffer_length = 0;
	}
      else
	{
	  (void) or_pack_value (buffer, &key);
	}
    }
  pr_clear_value (&key);

  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, buffer_length);
  ptr = or_pack_int (ptr, error);

  auto deleter = [buffer]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), buffer,
				     buffer_length, std::move (deleter));
}

/*
 * sbtree_get_key_type () - Obtains key type from index b-tree.
 *
 * return :
 * thread_p (in) :
 * rid (in) :
 * request (in) :
 * int reqlen (in) :
 */
void
sbtree_get_key_type (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  BTID btid;
  int error;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *reply_data = NULL;
  char *ptr;
  int reply_data_size;
  TP_DOMAIN *key_type = NULL;

  /* Unpack BTID */
  ptr = or_unpack_btid (request, &btid);
  assert_release (!BTID_IS_NULL (&btid));

  /* Get key type */
  error = xbtree_get_key_type (thread_p, btid, &key_type);
  if (error != NO_ERROR && er_errid () != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (key_type != NULL)
    {
      /* Send key type to client */
      reply_data_size = or_packed_domain_size (key_type, 0);
      reply_data = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, reply_data_size);
      if (reply_data == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) reply_data_size);
	  reply_data_size = 0;
	}
      else
	{
	  (void) or_pack_domain (reply_data, key_type, 0, 0);
	}
    }
  else
    {
      reply_data_size = 0;
      reply_data = NULL;
      error = (error == NO_ERROR) ? ER_FAILED : error;
    }

  ptr = or_pack_int (reply, reply_data_size);
  ptr = or_pack_int (ptr, error);

  auto deleter = [buffer = reply_data]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), reply_data,
				     reply_data_size, std::move (deleter));
}

/*
 * sqp_get_server_info -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sqp_get_server_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  std::function<void ()> deleter;
  int success = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr, *buffer = NULL;
  int buffer_length;
  int server_info_bits;

  DB_VALUE dt_dbval, ts_dbval;	/* SI_SYS_DATETIME */
  DB_VALUE lt_dbval;		/* SI_LOCAL_TRANSACTION_ID */

  ptr = or_unpack_int (request, &server_info_bits);

  buffer_length = 0;

  if (server_info_bits & SI_SYS_DATETIME)
    {
      success = db_sys_date_and_epoch_time (&dt_dbval, &ts_dbval);
      if (success != NO_ERROR)
	{
	  goto error_exit;
	}
      buffer_length += OR_VALUE_ALIGNED_SIZE (&dt_dbval);
      buffer_length += OR_VALUE_ALIGNED_SIZE (&ts_dbval);
    }

  if (server_info_bits & SI_LOCAL_TRANSACTION_ID)
    {
      success = xtran_get_local_transaction_id (thread_p, &lt_dbval);
      if (success != NO_ERROR)
	{
	  goto error_exit;
	}
      buffer_length += OR_VALUE_ALIGNED_SIZE (&lt_dbval);
    }

  buffer = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, buffer_length);
  if (buffer == NULL)
    {
      success = ER_OUT_OF_VIRTUAL_MEMORY;
      goto error_exit;
    }

  ptr = buffer;

  if (server_info_bits & SI_SYS_DATETIME)
    {
      ptr = or_pack_value (ptr, &dt_dbval);
      ptr = or_pack_value (ptr, &ts_dbval);
    }

  if (server_info_bits & SI_LOCAL_TRANSACTION_ID)
    {
      ptr = or_pack_value (ptr, &lt_dbval);
    }

#if !defined(NDEBUG)
  /* suppress valgrind UMW error */
  memset (ptr, 0, buffer_length - (ptr - buffer));
#endif

exit:
  ptr = or_pack_int (reply, buffer_length);
  ptr = or_pack_int (ptr, success);

  deleter = [buffer]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), buffer,
				     buffer_length, std::move (deleter));
  return;

error_exit:
  buffer_length = 0;
  (void) return_error_to_client (thread_p, rid);

  goto exit;
}

/*
 * sprm_server_change_parameters () - Changes server's system parameter
 *				      values.
 *
 * return	 :
 * thread_p (in) :
 * rid (in)      :
 * request (in)  :
 * reqlen (in)   :
 */
void
sprm_server_change_parameters (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  SYSPRM_ASSIGN_VALUE *assignments = NULL;
  SYSPRM_ERR rc = PRM_ERR_NO_ERROR;
  bool need_dba = false;

  /* the client checked the changes, but the server must not trust the request: check again before any change */
  if (sysprm_unpack_assign_values (request, &assignments) == NULL)
    {
      rc = PRM_ERR_BAD_VALUE;
    }
  else
    {
      rc = sysprm_check_server_assignments (assignments, &need_dba);
      if (rc == PRM_ERR_NO_ERROR && need_dba && !logtb_am_i_dba_group_client (thread_p))
	{
	  rc = PRM_ERR_NOT_FOR_CLIENT;
	}
    }

  if (rc == PRM_ERR_NO_ERROR)
    {
      xsysprm_change_server_parameters (assignments);
    }

  (void) or_pack_int (reply, rc);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  sysprm_free_assign_values (&assignments);
}

/*
 * sprm_server_get_force_parameters () - Obtains values for server's system
 *					 parameters that are marked with
 *					 PRM_FORCE_SERVER flag.
 *
 * return	 :
 * thread_p (in) :
 * rid (in)	 :
 * request (in)	 :
 * reqlen (in)	 :
 */
void
sprm_server_get_force_parameters (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  SYSPRM_ASSIGN_VALUE *change_values;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int area_size;
  char *area = NULL, *ptr = NULL;

  change_values = xsysprm_get_force_server_parameters ();
  if (change_values == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      area_size = 0;
    }
  else
    {
      area_size = sysprm_packed_assign_values_length (change_values, 0);
      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, area_size);
      if (area == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) area_size);
	  (void) return_error_to_client (thread_p, rid);
	  area_size = 0;
	}
    }
  ptr = or_pack_int (reply, area_size);
  ptr = or_pack_int (ptr, er_errid ());

  if (area != NULL)
    {
      (void) sysprm_pack_assign_values (area, change_values);
    }

  auto deleter = [buffer = area]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area, area_size,
				     std::move (deleter));
  sysprm_free_assign_values (&change_values);
}

/*
 * sprm_server_obtain_parameters () - Obtains server's system parameter values
 *				      for the requested parameters.
 *
 * return	 :
 * thread_p (in) :
 * rid (in)	 :
 * request (in)	 :
 * reqlen (in)	 :
 */
void
sprm_server_obtain_parameters (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  SYSPRM_ERR rc = PRM_ERR_NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = NULL, *reply_data = NULL;
  int reply_data_size;
  SYSPRM_ASSIGN_VALUE *prm_values = NULL;

  if (sysprm_unpack_assign_values (request, &prm_values) == NULL)
    {
      /* reply the error with an empty list */
      rc = PRM_ERR_BAD_VALUE;
    }
  else if (xsysprm_obtain_server_parameters (prm_values) != NO_ERROR)
    {
      rc = PRM_ERR_NO_MEM_FOR_PRM;
    }
  if (rc == PRM_ERR_NO_ERROR)
    {
      reply_data_size = sysprm_packed_assign_values_length (prm_values, 0);
      reply_data = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, reply_data_size);
      if (reply_data == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) reply_data_size);
	  rc = PRM_ERR_NO_MEM_FOR_PRM;
	  reply_data_size = 0;
	}
      else
	{
	  (void) sysprm_pack_assign_values (reply_data, prm_values);
	}
    }
  else
    {
      reply_data_size = 0;
    }
  ptr = or_pack_int (reply, reply_data_size);
  ptr = or_pack_int (ptr, rc);

  auto deleter = [buffer = reply_data]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), reply_data,
				     reply_data_size, std::move (deleter));
  if (prm_values != NULL)
    {
      sysprm_free_assign_values (&prm_values);
    }
}

/*
 * sprm_server_dump_parameters -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 */
void
sprm_server_dump_parameters (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int in_flags, if_cond, out_flags, of_cond, old_style;
  int send_size;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_int (request, &buffer_size);
  ptr = or_unpack_int (ptr, &in_flags);
  ptr = or_unpack_int (ptr, &if_cond);
  ptr = or_unpack_int (ptr, &out_flags);
  ptr = or_unpack_int (ptr, &of_cond);
  ptr = or_unpack_int (ptr, &old_style);

  buffer = (char *) db_private_alloc (thread_p, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("prm_dump_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());

  xsysprm_dump_server_parameters (outfp, (unsigned int) in_flags, (SYSPRM_DUMP_CONDITION) if_cond,
				  (unsigned int) out_flags, (SYSPRM_DUMP_CONDITION) of_cond, (bool) old_style);
  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }

  fclose (outfp);
  db_private_free_and_init (thread_p, buffer);
}

/*
 * shf_has_instance -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
shf_has_instance (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  HFID hfid;
  OID class_oid;
  int r;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int has_visible_instance;

  ptr = or_unpack_hfid (request, &hfid);
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &has_visible_instance);

  r = xheap_has_instance (thread_p, &hfid, &class_oid, has_visible_instance);

  if (r == -1)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, (int) r);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stran_get_local_transaction_id -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
stran_get_local_transaction_id (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  DB_VALUE val;
  int success, trid;

  success = (xtran_get_local_transaction_id (thread_p, &val) == NO_ERROR) ? NO_ERROR : ER_FAILED;
  trid = db_get_int (&val);
  ptr = or_pack_int (reply, success);
  ptr = or_pack_int (ptr, trid);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * spl_get_server_port -
 *
 * return:
 *
 *   rid(in):
 *
 * NOTE:
 */
void
spl_get_server_port (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_pack_int (reply, pl_server_port_from_info ());
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * srepl_set_info -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
srepl_set_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  REPL_INFO repl_info = { NULL, 0, false };
  REPL_INFO_SBR repl_schema = { 0, NULL, NULL, NULL, NULL };

  if (!LOG_CHECK_LOG_APPLIER (thread_p) && log_does_allow_replication () == true)
    {
      ptr = or_unpack_int (request, &repl_info.repl_info_type);
      switch (repl_info.repl_info_type)
	{
	case REPL_INFO_TYPE_SBR:
	{
	  ptr = or_unpack_int (ptr, &repl_schema.statement_type);
	  ptr = or_unpack_string_nocopy (ptr, &repl_schema.name);
	  ptr = or_unpack_string_nocopy (ptr, &repl_schema.stmt_text);
	  ptr = or_unpack_string_nocopy (ptr, &repl_schema.db_user);
	  ptr = or_unpack_string_nocopy (ptr, &repl_schema.sys_prm_context);

	  repl_info.info = (char *) &repl_schema;
	  break;
	}
	default:
	  success = ER_FAILED;
	  break;
	}

      if (success == NO_ERROR)
	{
	  success = xrepl_set_info (thread_p, &repl_info);
	}
    }

  (void) or_pack_int (reply, success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * srepl_log_get_append_lsa -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
srepl_log_get_append_lsa (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_LOG_LSA_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  LOG_LSA lsa;

  lsa = xrepl_log_get_append_lsa ();

  reply = OR_ALIGNED_BUF_START (a_reply);
  (void) or_pack_log_lsa (reply, &lsa);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_check_fk_validity -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_check_fk_validity (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OID class_oid;
  HFID hfid;
  OID pk_cls_oid;
  BTID pk_btid;
  int n_attrs, *attr_ids = NULL;
  TP_DOMAIN *key_type;
  char *fk_name = NULL;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  if (!net_check_request_remaining (request, reqlen, request, OR_OID_SIZE + OR_HFID_SIZE + OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_oid (request, &class_oid);
  ptr = or_unpack_hfid (ptr, &hfid);
  ptr = or_unpack_domain (ptr, &key_type, 0);

  if (!net_check_request_remaining (request, reqlen, ptr, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (ptr, &n_attrs);

  /* a foreign key has at least one attribute, and or_unpack_int_array () fails without an error for none */
  if (n_attrs < 1)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 1, n_attrs);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  /* n_attrs attribute ids follow, and then the OID and BTID of the primary key class and the length of fk_name */
  if (!net_check_request_count (request, reqlen, ptr, n_attrs, INT_MAX, OR_INT_SIZE, 1)
      || !net_check_request_remaining (request, reqlen, ptr + n_attrs * OR_INT_SIZE,
				       OR_OID_SIZE + OR_BTID_ALIGNED_SIZE + OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int_array (ptr, n_attrs, &attr_ids);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      goto end;
    }

  ptr = or_unpack_oid (ptr, &pk_cls_oid);
  ptr = or_unpack_btid (ptr, &pk_btid);
  ptr = or_unpack_string (ptr, &fk_name);

  if (xlocator_check_fk_validity (thread_p, &class_oid, &hfid, key_type, n_attrs, attr_ids, &pk_cls_oid, &pk_btid,
				  fk_name) != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

end:

  ptr = or_pack_int (reply, er_errid ());
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  if (attr_ids != NULL)
    {
      db_private_free_and_init (thread_p, attr_ids);
    }

  if (fk_name != NULL)
    {
      db_private_free_and_init (thread_p, fk_name);
    }
}

/*
 * slogwr_get_log_pages -
 *
 * return:
 *
 *   thread_p(in):
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * Note:
 */
void
slogwr_get_log_pages (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  LOG_PAGEID first_pageid;
  LOGWR_MODE mode;
  int m, error, remote_error;

  ptr = or_unpack_int64 (request, &first_pageid);
  ptr = or_unpack_int (ptr, &m);
  mode = (LOGWR_MODE) m;
  ptr = or_unpack_int (ptr, &remote_error);

  error = xlogwr_get_log_pages (thread_p, first_pageid, mode);
  if (error == ER_INTERRUPTED)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  if (error == ER_NET_DATA_RECEIVE_TIMEDOUT)
    {
      css_end_server_request (thread_p->conn_entry);
    }
  else
    {
      ptr = or_pack_int (reply, (int) END_CALLBACK);
      ptr = or_pack_int (ptr, error);
      (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }

  return;
}



/*
 * sboot_compact_db -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_compact_db (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success, n_classes, reply_size, i;
  char *reply = NULL;
  OID *class_oids = NULL;
  int *ids_repr = NULL;
  char *ptr = NULL;
  int space_to_process = 0, instance_lock_timeout = 0, delete_old_repr = 0;
  int class_lock_timeout = 0;
  OID last_processed_class_oid, last_processed_oid;
  int *total_objects = NULL, *failed_objects = NULL;
  int *modified_objects = NULL, *big_objects = NULL;

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int (request, &n_classes);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      return;
    }

  /* n_classes OIDs, 4 ints, 2 OIDs and 5 int arrays of n_classes follow */
  if (!net_check_request_count (request, reqlen, ptr, n_classes, INT_MAX, OR_OID_SIZE + OR_INT_SIZE * 5, 1)
      || !net_check_request_remaining (request, reqlen, ptr + n_classes * (OR_OID_SIZE + OR_INT_SIZE * 5),
				       OR_INT_SIZE * 4 + OR_OID_SIZE * 2))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_oid_array (ptr, n_classes, &class_oids);
  if (ptr == NULL)
    {
      goto out_of_memory;
    }

  ptr = or_unpack_int (ptr, &space_to_process);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      return;
    }

  ptr = or_unpack_int (ptr, &instance_lock_timeout);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      return;
    }

  ptr = or_unpack_int (ptr, &class_lock_timeout);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      return;
    }

  ptr = or_unpack_int (ptr, &delete_old_repr);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      return;
    }

  ptr = or_unpack_oid (ptr, &last_processed_class_oid);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      return;
    }

  ptr = or_unpack_oid (ptr, &last_processed_oid);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      return;
    }

  ptr = or_unpack_int_array (ptr, n_classes, &total_objects);
  if (ptr == NULL)
    {
      goto out_of_memory;
    }

  ptr = or_unpack_int_array (ptr, n_classes, &failed_objects);
  if (ptr == NULL)
    {
      goto out_of_memory;
    }

  ptr = or_unpack_int_array (ptr, n_classes, &modified_objects);
  if (ptr == NULL)
    {
      goto out_of_memory;
    }

  ptr = or_unpack_int_array (ptr, n_classes, &big_objects);
  if (ptr == NULL)
    {
      goto out_of_memory;
    }

  ptr = or_unpack_int_array (ptr, n_classes, &ids_repr);
  if (ptr == NULL)
    {
      goto out_of_memory;
    }

  success =
	  xboot_compact_db (thread_p, class_oids, n_classes, space_to_process, instance_lock_timeout, class_lock_timeout,
			    (bool) delete_old_repr, &last_processed_class_oid, &last_processed_oid, total_objects,
			    failed_objects, modified_objects, big_objects, ids_repr);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  reply_size = OR_OID_SIZE * 2 + OR_INT_SIZE * (5 * n_classes + 1);
  reply = (char *) db_private_alloc (thread_p, reply_size);
  if (reply == NULL)
    {
      goto out_of_memory;
    }

  ptr = or_pack_int (reply, success);
  ptr = or_pack_oid (ptr, &last_processed_class_oid);
  ptr = or_pack_oid (ptr, &last_processed_oid);

  for (i = 0; i < n_classes; i++)
    {
      ptr = or_pack_int (ptr, total_objects[i]);
    }

  for (i = 0; i < n_classes; i++)
    {
      ptr = or_pack_int (ptr, failed_objects[i]);
    }

  for (i = 0; i < n_classes; i++)
    {
      ptr = or_pack_int (ptr, modified_objects[i]);
    }

  for (i = 0; i < n_classes; i++)
    {
      ptr = or_pack_int (ptr, big_objects[i]);
    }

  for (i = 0; i < n_classes; i++)
    {
      ptr = or_pack_int (ptr, ids_repr[i]);
    }

  if (css_send_data_to_client (thread_p->conn_entry, rid, reply, reply_size) != NO_ERROR)
    {
      boot_compact_stop (thread_p);
    }

  db_private_free_and_init (thread_p, class_oids);
  db_private_free_and_init (thread_p, ids_repr);
  db_private_free_and_init (thread_p, failed_objects);
  db_private_free_and_init (thread_p, modified_objects);
  db_private_free_and_init (thread_p, big_objects);
  db_private_free_and_init (thread_p, total_objects);

  db_private_free_and_init (thread_p, reply);
  return;

out_of_memory:
  /* the client waits for a reply after the error; it is shorter than the request */
  (void) return_error_to_client (thread_p, rid);
  or_pack_int (request, ER_OUT_OF_VIRTUAL_MEMORY);
  css_send_data_to_client (thread_p->conn_entry, rid, request,
			   OR_OID_SIZE * 2 + OR_INT_SIZE * (5 * n_classes + 1));
  db_private_free_and_init (thread_p, class_oids);
  db_private_free_and_init (thread_p, ids_repr);
  db_private_free_and_init (thread_p, failed_objects);
  db_private_free_and_init (thread_p, modified_objects);
  db_private_free_and_init (thread_p, big_objects);
  db_private_free_and_init (thread_p, total_objects);
}

/*
 * sboot_heap_compact -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_heap_compact (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int success;
  OID class_oid;

  ptr = or_unpack_oid (request, &class_oid);
  if (ptr == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      return;
    }

  success = xboot_heap_compact (thread_p, &class_oid);
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  or_pack_int (reply, success);

  if (css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply)) != NO_ERROR)
    {
      boot_compact_stop (thread_p);
    }
}

/*
 * sboot_compact_start -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_compact_start (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int success;

  success = xboot_compact_start (thread_p);
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  or_pack_int (reply, success);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_compact_stop -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sboot_compact_stop (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int success;

  success = xboot_compact_stop (thread_p);
  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  or_pack_int (reply, success);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ses_posix_create_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ses_posix_create_file (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *new_path;
  int path_size = 0, ret;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  new_path = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, PATH_MAX);
  if (new_path == NULL)
    {
      ret = ER_OUT_OF_VIRTUAL_MEMORY;
    }
  else
    {
      ret = xes_posix_create_file (new_path);
    }
  if (ret != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      /* send no data on failure: css_send_reply_and_data_to_client requires a buffer to come with its size */
      shmem_heap_free (new_path);
      new_path = NULL;
    }
  else
    {
      path_size = strlen (new_path) + 1;
    }

  ptr = or_pack_int (reply, path_size);
  ptr = or_pack_int (ptr, ret);

  auto deleter = [buffer = new_path]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), new_path,
				     path_size, std::move (deleter));
}

/*
 * ses_posix_write_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ses_posix_write_file (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *path;
  void *buf = NULL;
  off_t offset;
  size_t count;
  INT64 ret, tmp_int64;
  int csserror, buf_size;
  OR_ALIGNED_BUF (OR_INT64_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &path);
  ptr = or_unpack_int64 (ptr, &tmp_int64);
  offset = (off_t) tmp_int64;
  ptr = or_unpack_int64 (ptr, &tmp_int64);
  count = (size_t) tmp_int64;

  csserror = css_receive_data_from_client (thread_p->conn_entry, rid, (char **) &buf, &buf_size);
  if (csserror)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
    }
  else
    {
      ret = xes_posix_write_file (path, buf, count, offset);
      if (ret != NO_ERROR)
	{
	  (void) return_error_to_client (thread_p, rid);
	}

      ptr = or_pack_int64 (reply, (INT64) ret);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }
  if (buf != NULL)
    {
      thread_p->release_packet (buf);
    }
}

/*
 * ses_posix_read_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ses_posix_read_file (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *path;
  void *buf;
  off_t offset;
  size_t count;
  INT64 ret, tmp_int64;
  OR_ALIGNED_BUF (OR_INT64_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &path);
  ptr = or_unpack_int64 (ptr, &tmp_int64);
  offset = (off_t) tmp_int64;
  ptr = or_unpack_int64 (ptr, &tmp_int64);
  count = (size_t) tmp_int64;

  buf = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, count);
  if (buf == NULL)
    {
      shmem_set_alloc_error (ARG_FILE_LINE, count);
      (void) return_error_to_client (thread_p, rid);
      css_send_abort_to_client (thread_p->conn_entry, rid);
    }
  else
    {
      ret = xes_posix_read_file (path, buf, count, offset);
      if (ret != NO_ERROR)
	{
	  (void) return_error_to_client (thread_p, rid);
	}

      ptr = or_pack_int64 (reply, (INT64) ret);

      auto deleter = [buffer = buf]() noexcept
      {
	if (buffer != NULL)
	  {
	    shmem_heap_free (buffer);
	  }
      };
      css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), (char *) buf,
					 (int) count, std::move (deleter));
    }
}

/*
 * ses_posix_delete_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ses_posix_delete_file (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *path;
  int ret;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &path);

  ret = xes_posix_delete_file (path);
  if (ret != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, ret);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ses_posix_copy_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ses_posix_copy_file (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *src_path, *metaname, *new_path;
  int path_size = 0, ret;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &src_path);
  ptr = or_unpack_string_nocopy (ptr, &metaname);

  new_path = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, PATH_MAX);
  if (new_path == NULL)
    {
      ret = ER_OUT_OF_VIRTUAL_MEMORY;
    }
  else
    {
      ret = xes_posix_copy_file (src_path, metaname, new_path);
    }
  if (ret != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      /* send no data on failure: css_send_reply_and_data_to_client requires a buffer to come with its size */
      shmem_heap_free (new_path);
      new_path = NULL;
    }
  else
    {
      path_size = strlen (new_path) + 1;
    }

  ptr = or_pack_int (reply, path_size);
  ptr = or_pack_int (ptr, ret);

  auto deleter = [buffer = new_path]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), new_path,
				     path_size, std::move (deleter));
}

/*
 * ses_posix_rename_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ses_posix_rename_file (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *src_path, *metaname, *new_path;
  int path_size = 0, ret;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &src_path);
  ptr = or_unpack_string_nocopy (ptr, &metaname);

  new_path = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, PATH_MAX);
  if (new_path == NULL)
    {
      ret = ER_OUT_OF_VIRTUAL_MEMORY;
    }
  else
    {
      ret = xes_posix_rename_file (src_path, metaname, new_path);
    }
  if (ret != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      /* send no data on failure: css_send_reply_and_data_to_client requires a buffer to come with its size */
      shmem_heap_free (new_path);
      new_path = NULL;
    }
  else
    {
      path_size = strlen (new_path) + 1;
    }

  ptr = or_pack_int (reply, path_size);
  ptr = or_pack_int (ptr, ret);

  auto deleter = [buffer = new_path]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), new_path,
				     path_size, std::move (deleter));
}

/*
 * ses_posix_read_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ses_posix_get_file_size (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *path;
  off_t file_size;
  OR_ALIGNED_BUF (OR_INT64_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_string_nocopy (request, &path);

  file_size = xes_posix_get_file_size (path);
  if (file_size < 0)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int64 (reply, (INT64) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_upgrade_instances_domain -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_upgrade_instances_domain (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  OID class_oid;
  int attr_id;
  int check_only;
  int success;

  ptr = request;
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &attr_id);
  ptr = or_unpack_int (ptr, &check_only);

  success = xlocator_upgrade_instances_domain (thread_p, &class_oid, attr_id, check_only != 0);

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_relocate_lobs - see xlocator_relocate_lobs ()
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 */
void
slocator_relocate_lobs (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  OID class_oid;
  int error;

  (void) or_unpack_oid (request, &class_oid);

  error = xlocator_relocate_lobs (thread_p, &class_oid);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssession_find_or_create_session -
 *
 * return: void
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE: This function checks if a session is still active and creates a new
 * one if needed
 */
void
ssession_find_or_create_session (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  SESSION_ID id = DB_EMPTY_SESSION;
  int row_count = -1, area_size = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = NULL, *area = NULL;
  char *db_user = NULL, *host = NULL, *program_name = NULL;
  char db_user_upper[CSS_AU_NAME_SIZE] = { '\0' };
  char server_session_key[SERVER_SESSION_KEY_SIZE];
  char session_secret[SESSION_SECRET_SIZE];
  SESSION_PARAM *session_params = NULL;
  bool session_params_owned = false;
  bool db_user_has_str = false, host_has_str = false, program_name_has_str = false;
  int error = NO_ERROR, update_parameter_values = 0;

  ptr = or_unpack_int (request, (int *) &id);
  ptr = or_unpack_stream (ptr, server_session_key, SERVER_SESSION_KEY_SIZE);
  ptr = sysprm_unpack_session_parameters (ptr, &session_params);
  if (ptr == NULL)
    {
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) sizeof (SESSION_PARAM));
	}
      error = er_errid ();
      (void) return_error_to_client (thread_p, rid);
      goto send_reply;
    }
  session_params_owned = true;
  db_user_has_str = (OR_GET_INT (ptr) != -1);
  ptr = or_unpack_string_alloc (ptr, &db_user);
  host_has_str = (OR_GET_INT (ptr) != -1);
  ptr = or_unpack_string_alloc (ptr, &host);
  program_name_has_str = (OR_GET_INT (ptr) != -1);
  ptr = or_unpack_string_alloc (ptr, &program_name);
  if ((db_user_has_str && db_user == NULL) || (host_has_str && host == NULL)
      || (program_name_has_str && program_name == NULL))
    {
      error = cubmem::ensure_out_of_memory_error ();
      (void) return_error_to_client (thread_p, rid);
      goto send_reply;
    }
  ptr = or_unpack_stream (ptr, session_secret, SESSION_SECRET_SIZE);

  if (id == DB_EMPTY_SESSION
      || memcmp (server_session_key, xboot_get_server_session_key (), SERVER_SESSION_KEY_SIZE) != 0
      || (error = xsession_check_session (thread_p, id, session_secret)) != NO_ERROR)
    {
      /* not an error yet */
      er_clear ();
      /* create new session */
      if (!shmem_admit_request_limited (0U))
	{
	  error = er_errid ();
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  error = xsession_create_new (thread_p, &id, session_secret);
	  if (error != NO_ERROR)
	    {
	      (void) return_error_to_client (thread_p, rid);
	    }
	}
    }

  if (error == NO_ERROR)
    {
      /* get row count: without a session it would set ER_SES_SESSION_EXPIRED over the reason */
      xsession_get_row_count (thread_p, &row_count);

      error = sysprm_session_init_session_parameters (&session_params, &update_parameter_values);
      if (error != NO_ERROR)
	{
	  error = sysprm_set_error ((SYSPRM_ERR) error, NULL);
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  /* Both branches of sysprm_session_init_session_parameters () transfer ownership to session state. */
	  session_params_owned = false;
	}
    }

  area_size = 0;
  if (error == NO_ERROR)
    {
      /* key.id */
      area_size = OR_INT_SIZE;

      /* row_count */
      area_size += OR_INT_SIZE;

      /* server session key */
      area_size += or_packed_stream_length (SERVER_SESSION_KEY_SIZE);

      /* update_parameter_values */
      area_size += OR_INT_SIZE;

      if (update_parameter_values)
	{
	  /* session params */
	  area_size += sysprm_packed_session_parameters_length (session_params, area_size);
	}

      /* session secret */
      area_size += or_packed_stream_length (SESSION_SECRET_SIZE);

      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, area_size);
      if (area != NULL)
	{
	  ptr = or_pack_int (area, id);
	  ptr = or_pack_int (ptr, row_count);
	  ptr = or_pack_stream (ptr, xboot_get_server_session_key (), SERVER_SESSION_KEY_SIZE);
	  ptr = or_pack_int (ptr, update_parameter_values);
	  if (update_parameter_values)
	    {
	      ptr = sysprm_pack_session_parameters (ptr, session_params);
	    }
	  ptr = or_pack_stream (ptr, session_secret, SESSION_SECRET_SIZE);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) area_size);
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  area_size = 0;
	  (void) return_error_to_client (thread_p, rid);
	}
    }

  if (db_user != NULL)
    {
      assert (host != NULL);
      assert (program_name != NULL);

      const char *current_user = logtb_find_current_client_name (thread_p);

      if (strlen (db_user) < DB_MAX_USER_LENGTH)
	{
	  intl_identifier_upper (db_user, db_user_upper);
	}

      if (db_user_upper[0] == '\0'
	  || (current_user != NULL && intl_identifier_casecmp (current_user, db_user_upper) == 0))
	{
	  /* no switch, but spend a proof made for it so none is left on the connection */
	  (void) css_consume_auth_proof (thread_p->conn_entry, db_user_upper, NULL);
	}
      /* same rule as slogin_user () */
      else if (auth_may_switch_user (thread_p, db_user_upper))
	{
	  logtb_set_current_user_name (thread_p, db_user_upper);
	  current_user = db_user_upper;
	}
      else if (error == NO_ERROR)
	{
	  /* refused, and said so as slogin_user () does, so the client does not go on as
	   * a user the server did not switch to */
	  error = ER_AU_INVALID_PASSWORD;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	  (void) return_error_to_client (thread_p, rid);
	  /* an error reply carries no data, as on the other error paths here */
	  shmem_heap_free (area);
	  area = NULL;
	  area_size = 0;
	}

      if (current_user != NULL)
	{
	  css_set_user_access_status (current_user, host, program_name);
	}
    }

send_reply:
  if (session_params_owned && session_params != NULL)
    {
      sysprm_free_session_parameters (&session_params);
    }
  shmem_heap_free (db_user);
  db_user = NULL;
  shmem_heap_free (host);
  host = NULL;
  shmem_heap_free (program_name);
  program_name = NULL;

  ptr = or_pack_int (reply, area_size);
  ptr = or_pack_int (ptr, error);

  auto deleter = [buffer = area]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area, area_size,
				     std::move (deleter));
}

/*
 * ssession_end_session -
 *
 * return: void
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE: This function ends the session with the id contained in the request
 */
void
ssession_end_session (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  int is_keep_session;
  SESSION_ID id;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = NULL;

  ptr = or_unpack_int (request, (int *) &id);
  ptr = or_unpack_int (ptr, &is_keep_session);

  err = xsession_end_session (thread_p, id, (bool) is_keep_session);

  ptr = or_pack_int (reply, err);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssession_set_row_count - set the count of affected rows for a session
 *
 * return: void
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
ssession_set_row_count (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  int row_count = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = NULL;

  (void) or_unpack_int (request, &row_count);

  err = xsession_set_row_count (thread_p, row_count);
  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, err);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssession_get_row_count - get the count of affected rows for a session
 * return: void
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 * NOTE:
 */
void
ssession_get_row_count (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  int row_count = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = NULL;

  err = xsession_get_row_count (thread_p, &row_count);
  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, row_count);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssession_get_last_insert_id  - get the value of the last update serial
 * return: error code or NO_ERROR
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 * NOTE:
 */
void
ssession_get_last_insert_id (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  DB_VALUE lid;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *data_reply = NULL;
  int data_size = 0;
  char *ptr = NULL;
  int update_last_insert_id;

  (void) or_unpack_int (request, &update_last_insert_id);

  err = xsession_get_last_insert_id (thread_p, &lid, (bool) update_last_insert_id);
  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      data_size = 0;
      goto end;
    }

  data_size = OR_VALUE_ALIGNED_SIZE (&lid);

  data_reply = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, data_size);
  if (data_reply == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      err = ER_FAILED;
      data_size = 0;
      goto end;
    }
  or_pack_value (data_reply, &lid);

end:
  ptr = or_pack_int (reply, data_size);
  ptr = or_pack_int (ptr, err);

  auto deleter = [buffer = data_reply]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply),
				     OR_ALIGNED_BUF_SIZE (a_reply), data_reply, data_size, std::move (deleter));
}

/*
 * ssession_reset_cur_insert_id  - reset the current insert id as NULL
 * return: error code or NO_ERROR
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 * NOTE:
 */
void
ssession_reset_cur_insert_id (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = NULL;

  err = xsession_reset_cur_insert_id (thread_p);
  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, err);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssession_create_prepared_statement - create a prepared statement
 * return: error code or NO_ERROR
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 * NOTE:
 */
void
ssession_create_prepared_statement (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  /* request data */
  char *name = NULL, *alias_print = NULL;
  char *reply = NULL, *ptr = NULL;
  char *data_request = NULL;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  int data_size = 0, err = 0;
  SHA1Hash alias_sha1 = SHA1_HASH_INITIALIZER;

  reply = OR_ALIGNED_BUF_START (a_reply);

  /* name */
  ptr = or_unpack_string_nocopy (request, &name);
  /* alias_print */
  ptr = or_unpack_string_nocopy (ptr, &alias_print);
  /* data_size */
  ptr = or_unpack_int (ptr, &data_size);
  if (data_size <= 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      goto error;
    }
  if (alias_print != NULL)
    {
      /* alias_sha1 */
      ptr = or_unpack_sha1 (ptr, &alias_sha1);
    }

  err = css_receive_data_from_client (thread_p->conn_entry, rid, &data_request, &data_size);
  if (err != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      goto error;
    }

  /* For prepared statements, on the server side, we only use the user OID, the statement name and the alias print.
   * User OID and alias_print are needed as XASL cache key and the statement name is the identifier for the statement.
   * The rest of the information will be kept unpacked and sent back to the client when requested.
   * xsession_create_prepared_statement () copies name, alias_print, and data_request into the session heap. */
  err = xsession_create_prepared_statement (thread_p, name, alias_print, &alias_sha1, data_request, data_size);

  if (err != NO_ERROR)
    {
      goto error;
    }

  or_pack_int (reply, err);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  if (data_request != NULL)
    {
      thread_p->release_packet (data_request);
    }

  return;

error:
  (void) return_error_to_client (thread_p, rid);
  or_pack_int (reply, err);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  /* free data */
  if (data_request != NULL)
    {
      thread_p->release_packet (data_request);
    }
}

/*
 * ssession_get_prepared_statement - create a prepared statement
 * return: error code or NO_ERROR
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 * NOTE:
 */
void
ssession_get_prepared_statement (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  std::function<void ()> deleter;
  char *name = NULL, *stmt_info = NULL;
  int info_len = 0;
  char *reply = NULL, *ptr = NULL, *data_reply = NULL;
  int err = NO_ERROR, reply_size = 0;
  XASL_ID xasl_id;
  /* return code + data length */
  OR_ALIGNED_BUF (OR_INT_SIZE * 2 + OR_XASL_ID_SIZE) a_reply;
  int get_xasl_header = 0;
  XASL_NODE_HEADER xasl_header, *xasl_header_p = NULL;

  /* unpack prepared statement name */
  ptr = or_unpack_string (request, &name);
  /* unpack get XASL node header boolean */
  ptr = or_unpack_int (ptr, &get_xasl_header);
  if (get_xasl_header)
    {
      /* need to get XASL node header too */
      xasl_header_p = &xasl_header;
      INIT_XASL_NODE_HEADER (xasl_header_p);
    }

  err = xsession_get_prepared_statement (thread_p, name, &stmt_info, &info_len, &xasl_id, xasl_header_p);
  if (err != NO_ERROR)
    {
      goto error;
    }

  /* pack reply buffer */
  reply_size = or_packed_stream_length (info_len);	/* smt_info */
  if (get_xasl_header)
    {
      reply_size += XASL_NODE_HEADER_SIZE;	/* xasl node header */
    }
  data_reply = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, reply_size);
  if (data_reply == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) reply_size);
      err = ER_FAILED;
      goto error;
    }

  ptr = or_pack_stream (data_reply, stmt_info, info_len);
  if (get_xasl_header)
    {
      /* pack XASL node header */
      OR_PACK_XASL_NODE_HEADER (ptr, xasl_header_p);
    }

  reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_pack_int (reply, reply_size);
  ptr = or_pack_int (ptr, err);
  OR_PACK_XASL_ID (ptr, &xasl_id);

  deleter = [buffer = data_reply]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  err =
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply),
	      OR_ALIGNED_BUF_SIZE (a_reply), data_reply, reply_size, std::move (deleter));
  goto cleanup;

error:
  reply_size = 0;
  if (data_reply != NULL)
    {
      shmem_heap_free (data_reply);
      data_reply = NULL;
    }
  ptr = OR_ALIGNED_BUF_START (a_reply);
  ptr = or_pack_int (ptr, 0);
  or_pack_int (ptr, err);

  (void) return_error_to_client (thread_p, rid);

  err =
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply),
  OR_ALIGNED_BUF_SIZE (a_reply), NULL, 0, []() noexcept { });
  goto cleanup;

cleanup:
  if (stmt_info != NULL)
    {
      db_private_free_and_init (thread_p, stmt_info);
    }
  if (name != NULL)
    {
      db_private_free_and_init (thread_p, name);
    }
}

/*
 * ssession_delete_prepared_statement - get prepared statement info
 * return: error code or NO_ERROR
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 * NOTE:
 */
void
ssession_delete_prepared_statement (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *name = NULL;

  or_unpack_string_nocopy (request, &name);
  if (name == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      err = ER_FAILED;
    }
  else
    {
      err = xsession_delete_prepared_statement (thread_p, name);
      if (err != NO_ERROR)
	{
	  (void) return_error_to_client (thread_p, rid);
	}
    }

  or_pack_int (reply, err);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slogin_user - login user
 * return: error code or NO_ERROR
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 */
void
slogin_user (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *username = NULL;

  if (request == NULL || cdc_flashback_unpack_bounded_string (request, request, reqlen, &username) == NULL
      || username == NULL)
    {
      (void) return_error_to_client (thread_p, rid);
      err = ER_FAILED;
    }
  /* switch only with a proof of the new account's password, or as DBA */
  else if (!auth_may_switch_user (thread_p, username))
    {
      err = ER_AU_INVALID_PASSWORD;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
      (void) return_error_to_client (thread_p, rid);
    }
  else
    {
      err = xlogin_user (thread_p, username);
      if (err != NO_ERROR)
	{
	  (void) return_error_to_client (thread_p, rid);
	}
    }

  or_pack_int (reply, err);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssession_set_session_variables () - set session variables
 * return :void
 * thread_p (in) :
 * rid (in) :
 * request (in) :
 * reqlen (in) :
 */
void
ssession_set_session_variables (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int count = 0, err = NO_ERROR, data_size = 0, i = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = NULL, *ptr = NULL, *data_request = NULL;
  DB_VALUE *values = NULL;

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  /* Unpack count of variables from request */
  ptr = or_unpack_int (request, &count);
  if (count <= 0)
    {
      goto cleanup;
    }

  /* the values are pairs of a name and a value, see session_set_session_variables () */
  if (count % 2 != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, count - 1, count);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  /* fetch the values */
  err = css_receive_data_from_client (thread_p->conn_entry, rid, &data_request, &data_size);
  if (err != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      goto cleanup;
    }

  /* a packed value takes at least one int, and or_unpack_db_value () must still bound each value by itself */
  if (!net_check_request_count (data_request, data_size, data_request, count, INT_MAX, OR_INT_SIZE, 1))
    {
      if (data_request != NULL)
	{
	  thread_p->release_packet (data_request);
	}
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  values = (DB_VALUE *) db_private_alloc (thread_p, count * sizeof (DB_VALUE));
  if (values == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, count * sizeof (DB_VALUE));
      err = ER_FAILED;
      goto cleanup;
    }

  ptr = data_request;

  /* session variables are packed into an array containing DB_VALUE objects of the form name1, value1, name2, value2,
   * name3, value 3... */
  for (i = 0; i < count; i++)
    {
      ptr = or_unpack_db_value (ptr, &values[i]);
      if (ptr == NULL)
	{
	  count = i;		/* the values to clear */
	  err = er_errid ();
	  goto cleanup;
	}
    }

  err = xsession_set_session_variables (thread_p, values, count);

cleanup:
  if (values != NULL)
    {
      for (i = 0; i < count; i++)
	{
	  pr_clear_value (&values[i]);
	}
      db_private_free_and_init (thread_p, values);
    }

  if (data_request != NULL)
    {
      thread_p->release_packet (data_request);
    }

  reply = OR_ALIGNED_BUF_START (a_reply);

  or_pack_int (reply, err);

  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  css_send_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply), OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssession_get_session_variable () - get the value of a session variable
 * return : void
 * thread_p (in) :
 * rid (in) :
 * request (in) :
 * reqlen (in) :
 */
void
ssession_get_session_variable (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = NULL, *ptr = NULL, *data_reply = NULL;
  DB_VALUE result, name;
  int size = 0;

  db_make_null (&result);
  db_make_null (&name);

  reply = OR_ALIGNED_BUF_START (a_reply);

  err = or_unpack_db_value (request, &name) != NULL
	? xsession_get_session_variable (thread_p, &name, &result) : er_errid ();
  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  size = or_db_value_size (&result);
  data_reply = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, size);
  if (data_reply != NULL)
    {
      or_pack_db_value (data_reply, &result);
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) size);
      (void) return_error_to_client (thread_p, rid);
      size = 0;
      err = ER_FAILED;
    }

  ptr = or_pack_int (reply, size);
  ptr = or_pack_int (ptr, err);

  auto deleter = [buffer = data_reply]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), data_reply, size,
				     std::move (deleter));

  pr_clear_value (&result);
  pr_clear_value (&name);
}

/*
 * svacuum () - Calls vacuum function.
 *
 * return	 :
 * thread_p (in) :
 * rid (in)	 :
 * request (in)	 :
 * reqlen (in)	 :
 */
void
svacuum (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = NULL;

  reply = OR_ALIGNED_BUF_START (a_reply);

  /* Call vacuum */
  err = xvacuum (thread_p);

  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  /* Send error code as reply */
  (void) or_pack_int (reply, err);

  /* For now no results are required, just fail/success */
  css_send_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply), OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stream_reply_error_code () - Send the reply of a stream request whose reply is only its error code.
 *   On error the error (code + message) is staged first so it travels with the reply.
 */
static void
stream_reply_error_code (THREAD_ENTRY *thread_p, unsigned int rid, int error_code)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }
  (void) or_pack_int (reply, error_code);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sinternal_lob_upload_release - Drop the staged payload of an upload whose statement was closed.
 *   Request : token (int64)
 *   Reply   : err (int)
 */
void
sinternal_lob_upload_release (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  INT64 token = 0;
  int err = NO_ERROR;

  if (reqlen != OR_INT64_SIZE)
    {
      err = ER_OBJ_INVALID_ARGUMENTS;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
    }
  else
    {
      (void) or_unpack_int64 (request, &token);
      err = xinternal_lob_upload_release (thread_p, token);
    }

  stream_reply_error_code (thread_p, rid, err);
}

/*
 * sinternal_lob_issued - Keep locators the session's client was given, or tell whether it was given one.
 *   Request : op (int, INTERNAL_LOB_ISSUED_KEEP or _FIND), count (int), count keys (int64); FIND has one key
 *   Reply   : err (int), found (int)
 */
void
sinternal_lob_issued (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = request;
  internal_lob_issued_locators *issued = NULL;
  int op = -1;
  int count = 0;
  bool found = false;
  int err = NO_ERROR;

  if (reqlen >= OR_INT_SIZE * 2)
    {
      ptr = or_unpack_int (ptr, &op);
      ptr = or_unpack_int (ptr, &count);
    }
  if (count <= 0 || (INT64) count * OR_INT64_SIZE != (INT64) reqlen - OR_INT_SIZE * 2
      || (op != INTERNAL_LOB_ISSUED_KEEP && op != INTERNAL_LOB_ISSUED_FIND)
      || (op == INTERNAL_LOB_ISSUED_FIND && count != 1))
    {
      err = ER_OBJ_INVALID_ARGUMENTS;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
    }
  else if ((issued = session_internal_lob_issued (thread_p)) == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
    }

  for (int i = 0; err == NO_ERROR && i < count; i++)
    {
      INT64 key;

      ptr = or_unpack_int64 (ptr, &key);
      if (op == INTERNAL_LOB_ISSUED_FIND)
	{
	  found = issued->has ((std::uint64_t) key);
	}
      else
	{
	  issued->add ((std::uint64_t) key);
	}
    }

  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }
  ptr = or_pack_int (reply, err);
  (void) or_pack_int (ptr, found ? 1 : 0);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sinternal_lob_read - Give the content of small internal LOB values, whole and with no stream.
 *   Request : count (int), count locator text sizes (int), the texts one after the other
 *   Reply   : data size (int), err (int); data: count value sizes (int, -1 for a value not given), the contents
 */
void
sinternal_lob_read (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = request;
  cubmem::vector<const char *> texts (cubmem::req_heap_id (SHMEM_ID_COMM_BUF));
  cubmem::vector<int> text_sizes (cubmem::req_heap_id (SHMEM_ID_COMM_BUF));
  cubmem::vector<int> sizes (cubmem::req_heap_id (SHMEM_ID_COMM_BUF));
  char *data = NULL;
  int data_size = 0;
  int count = 0;
  INT64 text_total = 0;
  int err = NO_ERROR;

  if (reqlen >= OR_INT_SIZE)
    {
      ptr = or_unpack_int (ptr, &count);
    }
  if (count <= 0 || count > INTERNAL_LOB_READ_MAX_COUNT || reqlen < (count + 1) * OR_INT_SIZE)
    {
      err = ER_OBJ_INVALID_ARGUMENTS;
    }
  else
    {
      const char *text = request + (count + 1) * OR_INT_SIZE;

      texts.resize (count);
      text_sizes.resize (count);
      sizes.assign (count, -1);
      for (int i = 0; i < count && err == NO_ERROR; i++)
	{
	  ptr = or_unpack_int (ptr, &text_sizes[i]);
	  texts[i] = text + text_total;
	  text_total += text_sizes[i];
	  if (text_sizes[i] <= 0 || text_total > (INT64) reqlen - (count + 1) * OR_INT_SIZE)
	    {
	      err = ER_OBJ_INVALID_ARGUMENTS;
	    }
	}
    }
  if (err != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
    }
  else
    {
      const int sizes_size = count * OR_INT_SIZE;
      const int contents_size = internal_lob_read_small_values_bytes (count, texts.data (), text_sizes.data ());

      data = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, (size_t) sizes_size + contents_size);
      if (data == NULL)
	{
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, (size_t) sizes_size + contents_size);
	}
      else
	{
	  err = internal_lob_read_small_values (thread_p, count, texts.data (), text_sizes.data (), data + sizes_size,
						contents_size, sizes.data ());
	}
      if (err == NO_ERROR)
	{
	  ptr = data;
	  data_size = sizes_size;
	  for (int size : sizes)
	    {
	      ptr = or_pack_int (ptr, size);
	      data_size += MAX (size, 0);
	    }
	}
    }

  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }
  ptr = or_pack_int (reply, data_size);
  (void) or_pack_int (ptr, err);

  auto deleter = [data]() noexcept
  {
    if (data != NULL)
      {
	shmem_heap_free (data);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
				     data_size > 0 ? data : NULL, data_size, std::move (deleter));
}

/*
 * svacuum_dump -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
svacuum_dump (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int file_size;
  char *buffer;
  int buffer_size;
  int send_size;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_int (request, &buffer_size);

  buffer = (char *) db_private_alloc (thread_p, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  auto[filename, outfp] = filesys::open_temp_file ("vacuum_dump_", "w+b");
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, buffer);
      return;
    }

  filesys::auto_delete_file file_del (filename.c_str ());

  xvacuum_dump (thread_p, outfp);
  file_size = ftell (outfp);

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  (void) or_pack_int (reply, (int) file_size);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }
  fclose (outfp);
  db_private_free_and_init (thread_p, buffer);
}

/*
 * slogtb_get_mvcc_snapshot () - Get MVCC Snapshot.
 *
 * return	 :
 * thread_p (in) :
 * rid (in)	 :
 * request (in)  :
 * reqlen (in)	 :
 */
void
slogtb_get_mvcc_snapshot (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = NULL;
  int err;

  err = xlogtb_get_mvcc_snapshot (thread_p);

  reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_pack_int (reply, err);

  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  css_send_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply), OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slogtb_export_mvcc_snapshot () - pin the snapshot of the transaction for the other connections of the client
 *
 * reply: [int error][int tran_index][int trid]
 */
void
slogtb_export_mvcc_snapshot (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int tran_index = NULL_TRAN_INDEX;
  int trid = NULL_TRANID;
  int err;

  err = xlogtb_export_mvcc_snapshot (thread_p, &tran_index, &trid);
  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, err);
  ptr = or_pack_int (ptr, tran_index);
  (void) or_pack_int (ptr, trid);

  css_send_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply), OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slogtb_import_mvcc_snapshot () - take over the snapshot another connection of the client exported
 *
 * request: [int tran_index][int trid], reply: [int error]
 */
void
slogtb_import_mvcc_snapshot (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int tran_index, trid;
  int err;

  ptr = or_unpack_int (request, &tran_index);
  (void) or_unpack_int (ptr, &trid);

  err = xlogtb_import_mvcc_snapshot (thread_p, tran_index, trid);
  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, err);

  css_send_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply), OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * ssession_drop_session_variables () - drop session variables
 * return : void
 * thread_p (in) :
 * rid (in) :
 * request (in) :
 * reqlen (in) :
 */
void
ssession_drop_session_variables (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int count = 0, err = NO_ERROR, data_size = 0, i = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = NULL, *ptr = NULL, *data_request = NULL;
  DB_VALUE *values = NULL;

  if (!net_check_request_remaining (request, reqlen, request, OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  /* Unpack count of variables from request */
  ptr = or_unpack_int (request, &count);
  if (count <= 0)
    {
      goto cleanup;
    }

  /* fetch the values */
  err = css_receive_data_from_client (thread_p->conn_entry, rid, &data_request, &data_size);
  if (err != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      goto cleanup;
    }

  /* a packed value takes at least one int, and or_unpack_db_value () must still bound each value by itself */
  if (!net_check_request_count (data_request, data_size, data_request, count, INT_MAX, OR_INT_SIZE, 1))
    {
      if (data_request != NULL)
	{
	  thread_p->release_packet (data_request);
	}
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  values = (DB_VALUE *) db_private_alloc (thread_p, count * sizeof (DB_VALUE));
  if (values == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, count * sizeof (DB_VALUE));
      err = ER_FAILED;
      goto cleanup;
    }

  ptr = data_request;
  for (i = 0; i < count; i++)
    {
      ptr = or_unpack_db_value (ptr, &values[i]);
      if (ptr == NULL)
	{
	  count = i;		/* the values to clear */
	  err = er_errid ();
	  goto cleanup;
	}
    }

  err = xsession_drop_session_variables (thread_p, values, count);

cleanup:
  if (values != NULL)
    {
      for (i = 0; i < count; i++)
	{
	  pr_clear_value (&values[i]);
	}
      db_private_free_and_init (thread_p, values);
    }

  if (data_request != NULL)
    {
      thread_p->release_packet (data_request);
    }

  reply = OR_ALIGNED_BUF_START (a_reply);

  or_pack_int (reply, err);

  if (err != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  css_send_data_to_client (thread_p->conn_entry, rid, OR_ALIGNED_BUF_START (a_reply), OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sboot_get_locales_info () - get info about locales
 * return : void
 * thread_p (in) :
 * rid (in) :
 * request (in) :
 * reqlen (in) :
 */
void
sboot_get_locales_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  OR_ALIGNED_BUF (2 * OR_INT_SIZE) a_reply;
  char *reply = NULL, *ptr = NULL, *data_reply = NULL;
  int size = 0, i;
  int len_str;
  const int collation_cnt = lang_collation_count ();
  const int lang_cnt = lang_locales_count (false);
  const int locales_cnt = lang_locales_count (true);
  int found_coll = 0;

  reply = OR_ALIGNED_BUF_START (a_reply);

  /* compute size of packed information */
  for (i = 0; i < LANG_MAX_COLLATIONS; i++)
    {
      LANG_COLLATION *lc = lang_get_collation (i);

      assert (lc != NULL);
      if (i != 0 && lc->coll.coll_id == LANG_COLL_DEFAULT)
	{
	  /* iso88591 binary collation added only once */
	  continue;
	}
      found_coll++;

      size += 2 * OR_INT_SIZE;	/* collation id , codeset */
      size += or_packed_string_length (lc->coll.coll_name, &len_str);
      size += or_packed_string_length (lc->coll.checksum, &len_str);
    }

  assert (found_coll == collation_cnt);

  for (i = 0; i < lang_cnt; i++)
    {
      const LANG_LOCALE_DATA *lld = lang_get_first_locale_for_lang (i);

      assert (lld != NULL);

      do
	{
	  size += or_packed_string_length (lld->lang_name, &len_str);
	  size += OR_INT_SIZE;	/* codeset */
	  size += or_packed_string_length (lld->checksum, &len_str);

	  lld = lld->next_lld;
	}
      while (lld != NULL);
    }

  size += 2 * OR_INT_SIZE;	/* collation_cnt, locales_cnt */

  data_reply = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, size);
  if (data_reply != NULL)
    {
      ptr = or_pack_int (data_reply, collation_cnt);
      ptr = or_pack_int (ptr, locales_cnt);
      found_coll = 0;

      /* pack collation information : */
      for (i = 0; i < LANG_MAX_COLLATIONS; i++)
	{
	  LANG_COLLATION *lc = lang_get_collation (i);

	  assert (lc != NULL);

	  if (i != 0 && lc->coll.coll_id == LANG_COLL_DEFAULT)
	    {
	      continue;
	    }

	  found_coll++;

	  ptr = or_pack_int (ptr, lc->coll.coll_id);

	  len_str = strlen (lc->coll.coll_name);
	  ptr = or_pack_string_with_length (ptr, lc->coll.coll_name, len_str);

	  ptr = or_pack_int (ptr, (int) lc->codeset);

	  len_str = strlen (lc->coll.checksum);
	  ptr = or_pack_string_with_length (ptr, lc->coll.checksum, len_str);
	}
      assert (found_coll == collation_cnt);

      /* pack locale information : */
      for (i = 0; i < lang_cnt; i++)
	{
	  const LANG_LOCALE_DATA *lld = lang_get_first_locale_for_lang (i);

	  assert (lld != NULL);

	  do
	    {
	      len_str = strlen (lld->lang_name);
	      ptr = or_pack_string_with_length (ptr, lld->lang_name, len_str);

	      ptr = or_pack_int (ptr, lld->codeset);

	      len_str = strlen (lld->checksum);
	      ptr = or_pack_string_with_length (ptr, lld->checksum, len_str);

	      lld = lld->next_lld;
	    }
	  while (lld != NULL);
	}
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) size);
      (void) return_error_to_client (thread_p, rid);
      size = 0;
      err = ER_FAILED;
    }

  ptr = or_pack_int (reply, size);
  ptr = or_pack_int (ptr, err);

  auto deleter = [buffer = data_reply]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), data_reply, size,
				     std::move (deleter));
}

/*
 * sboot_get_timezone_checksum () - get the timezone library checksum
 * return : void
 * thread_p (in) :
 * rid (in) :
 * request (in) :
 * reqlen (in) :
 */
void
sboot_get_timezone_checksum (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int err = NO_ERROR;
  OR_ALIGNED_BUF (2 * OR_INT_SIZE) a_reply;
  char *reply = NULL, *ptr = NULL, *data_reply = NULL;
  int size = 0;
  int len_str;
  const TZ_DATA *tzd;

  tzd = tz_get_data ();

  assert (tzd != NULL);
  reply = OR_ALIGNED_BUF_START (a_reply);

  size += or_packed_string_length (tzd->checksum, &len_str);

  data_reply = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, size);

  if (data_reply != NULL)
    {
      len_str = strlen (tzd->checksum);
      ptr = or_pack_string_with_length (data_reply, tzd->checksum, len_str);
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      (void) return_error_to_client (thread_p, rid);
      size = 0;
      err = ER_FAILED;
    }

  ptr = or_pack_int (reply, size);
  ptr = or_pack_int (ptr, err);

  auto deleter = [buffer = data_reply]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), data_reply, size,
				     std::move (deleter));
}

/*
 * schksum_insert_repl_log_and_demote_table_lock -
 *
 * return: error code
 *
 * NOTE: insert replication log and demote the read lock of the table
 */
void
schksum_insert_repl_log_and_demote_table_lock (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int success = NO_ERROR;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  OID class_oid;
  REPL_INFO repl_info = { NULL, 0, false };
  REPL_INFO_SBR repl_stmt = { 0, NULL, NULL, NULL, NULL };

  ptr = or_unpack_oid (request, &class_oid);
  ptr = or_unpack_int (ptr, &repl_info.repl_info_type);
  switch (repl_info.repl_info_type)
    {
    case REPL_INFO_TYPE_SBR:
    {
      ptr = or_unpack_int (ptr, &repl_stmt.statement_type);
      ptr = or_unpack_string_nocopy (ptr, &repl_stmt.name);
      ptr = or_unpack_string_nocopy (ptr, &repl_stmt.stmt_text);
      ptr = or_unpack_string_nocopy (ptr, &repl_stmt.db_user);
      ptr = or_unpack_string_nocopy (ptr, &repl_stmt.sys_prm_context);

      repl_info.info = (char *) &repl_stmt;
      break;
    }
    default:
      success = ER_FAILED;
      break;
    }

  if (success == NO_ERROR)
    {
      success = xchksum_insert_repl_log_and_demote_table_lock (thread_p, &repl_info, &class_oid);
    }

  (void) or_pack_int (reply, success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slogtb_does_active_user_exist -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slogtb_does_active_user_exist (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *user_name;
  bool existed;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_string_nocopy (request, &user_name);
  existed = xlogtb_does_active_user_exist (thread_p, user_name);

  (void) or_pack_int (reply, (int) existed);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * slocator_redistribute_partition_data () -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
slocator_redistribute_partition_data (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  OID *oid_list;
  int nr_oids;
  int success = NO_ERROR;
  int i;
  OID class_oid;

  if (!net_check_request_remaining (request, reqlen, request, OR_OID_SIZE + OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = request;
  ptr = or_unpack_oid (ptr, &class_oid);
  ptr = or_unpack_int (ptr, &nr_oids);

  if (nr_oids < 1)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INVALID_PARTITION_REQUEST, 0);
      (void) return_error_to_client (thread_p, rid);
      success = ER_INVALID_PARTITION_REQUEST;
      goto end;
    }

  if (!net_check_request_count (request, reqlen, ptr, nr_oids, INT_MAX, OR_OID_SIZE, 1))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  oid_list = (OID *) db_private_alloc (thread_p, nr_oids * sizeof (OID));
  if (oid_list == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, nr_oids * sizeof (OID));
      (void) return_error_to_client (thread_p, rid);
      success = ER_OUT_OF_VIRTUAL_MEMORY;
      goto end;
    }

  for (i = 0; i < nr_oids; i++)
    {
      ptr = or_unpack_oid (ptr, &oid_list[i]);
    }

  success = xlocator_redistribute_partition_data (thread_p, &class_oid, nr_oids, oid_list);

  if (oid_list != NULL)
    {
      db_private_free_and_init (thread_p, oid_list);
    }

  if (success != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

end:
  ptr = or_pack_int (reply, success);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * netsr_spacedb () - server-side function to get database space info
 *
 * return        : void
 * thread_p (in) : thread entry
 * rid (in)      : request ID
 * request (in)  : request data
 * reqlen (in)   : request data length
 */
void
netsr_spacedb (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  SPACEDB_ALL all[SPACEDB_ALL_COUNT];
  SPACEDB_ONEVOL *vols = NULL;
  SPACEDB_FILES files[SPACEDB_FILE_COUNT];

  int get_vols = 0;
  int get_files = 0;
  SPACEDB_ONEVOL **volsp = NULL;
  SPACEDB_FILES *filesp = NULL;

  OR_ALIGNED_BUF (2 * OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *data_reply = NULL;
  int data_reply_length = 0;

  char *ptr;

  int error_code = NO_ERROR;

  /* do we need space information on all volumes? */
  ptr = or_unpack_int (request, &get_vols);
  if (get_vols)
    {
      volsp = &vols;
    }
  /* do we need detailed file information? */
  ptr = or_unpack_int (ptr, &get_files);
  if (get_files)
    {
      filesp = files;
    }

  /* get info from disk manager */
  error_code = disk_spacedb (thread_p, all, volsp);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
    }
  else if (get_files)
    {
      /* get info from file manager */
      error_code = file_spacedb (thread_p, filesp);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	}
    }

  if (error_code == NO_ERROR)
    {
      /* success. pack space info */
      data_reply_length = or_packed_spacedb_size (all, vols, filesp);
      data_reply = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, data_reply_length);
      if (data_reply == NULL)
	{
	  data_reply_length = 0;
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  ptr = or_pack_spacedb (data_reply, all, vols, filesp);
	  assert (ptr - data_reply == data_reply_length);
	}
    }
  else
    {
      /* error */
      (void) return_error_to_client (thread_p, rid);
    }

  /* send result to client */
  ptr = or_pack_int (reply, data_reply_length);
  ptr = or_pack_int (ptr, error_code);

  auto deleter = [buffer = data_reply]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), data_reply,
				     data_reply_length, std::move (deleter));
  if (vols != NULL)
    {
      db_private_free_and_init (thread_p, vols);
    }
}

void
slocator_demote_class_lock (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  OID class_oid;
  LOCK lock, ex_lock;
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  ptr = or_unpack_oid (request, &class_oid);
  ptr = or_unpack_lock (ptr, &lock);

  error = xlocator_demote_class_lock (thread_p, &class_oid, lock, &ex_lock);

  if (error != NO_ERROR)
    {
      return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_int (reply, error);
  ptr = or_pack_lock (ptr, ex_lock);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

void
sloaddb_init (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  /* with the error itself: loaddb prints nothing without it, and the allocator names the limit that refused */
  auto send_reply = [thread_p, rid] (int error_code)
  {
    if (error_code != NO_ERROR)
      {
	if (er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (load_session));
	  }
	(void) return_error_to_client (thread_p, rid);
      }
    OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
    char *reply = OR_ALIGNED_BUF_START (a_reply);
    or_pack_int (reply, error_code);
    css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
  };

  cubmem::heap_id heap_id (session_get_workmem_heap_id (thread_p));
  if (heap_id.value == 0)
    {
      send_reply (ER_OUT_OF_VIRTUAL_MEMORY);
      return;
    }

  packing_unpacker unpacker (request, (size_t) reqlen);
  cubload::load_args args;

  args.unpack (unpacker);

  load_session *session = NULL;
  try
    {
      session = load_new (heap_id, load_session, args, heap_id);
    }
  catch (const std::bad_alloc &)
    {
      session = NULL;
    }
  if (session == NULL)
    {
      send_reply (ER_OUT_OF_VIRTUAL_MEMORY);
      return;
    }
  session->set_client_type (thread_p->conn_entry->client_type);

  int error_code = session_set_load_session (thread_p, session);
  if (error_code != NO_ERROR)
    {
      load_delete (heap_id, session);
    }

  send_reply (error_code);
}

void
sloaddb_install_class (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  packing_unpacker unpacker (request, (size_t) reqlen);
  bool is_ignored = false;
  cubload::batch batch;

  batch.unpack (unpacker);

  load_session *session = NULL;
  int error_code = session_get_load_session (thread_p, session);
  cubload::load_str cls_name (cubload::load_heap_id ());
  if (error_code == NO_ERROR)
    {
      assert (session != NULL);
      error_code = session->install_class (*thread_p, batch, is_ignored, cls_name);
    }
  else
    {
      if (er_errid () == NO_ERROR || !er_has_error ())
	{
	  error_code = ER_LDR_INVALID_STATE;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
	}

      return_error_to_client (thread_p, rid);
    }

  // Error code and is_ignored.
  OR_ALIGNED_BUF (3 * OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int buf_sz = (int) cls_name.length ();
  char *mem_cls_name = NULL;

  if (buf_sz > 0)
    {
      mem_cls_name = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, cls_name.length () + 1);
      if (mem_cls_name == NULL)
	{
	  buf_sz = 0;
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  std::memcpy (mem_cls_name, (char *) cls_name.c_str (), cls_name.length () + 1);
	}
    }

  ptr = or_pack_int (reply, buf_sz);
  ptr = or_pack_int (ptr, error_code);
  ptr = or_pack_int (ptr, (is_ignored ? 1 : 0));

  auto deleter = [buffer = mem_cls_name]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
				     (char *) mem_cls_name, buf_sz, std::move (deleter));
}

void
sloaddb_load_batch (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  packing_unpacker unpacker (request, (size_t) reqlen);
  cubload::batch *batch = NULL;
  load_status status;
  packing_packer packer;
  cubmem::extensible_block eb;

  char *reply_data = NULL;
  int reply_data_size = 0;
  int error_code = NO_ERROR;
  bool is_batch_accepted = false;
  load_session *session = NULL;
  char *mem_reply = NULL;

  bool use_temp_batch = false;
  unpacker.unpack_bool (use_temp_batch);
  if (!use_temp_batch)
    {
      batch = load_new (cubload::load_heap_id (), cubload::batch);
      if (batch == NULL)
	{
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, sizeof (cubload::batch));
	  (void) return_error_to_client (thread_p, rid);
	  goto send_reply;
	}
      batch->unpack (unpacker);
    }

  error_code = session_get_load_session (thread_p, session);
  if (error_code == NO_ERROR)
    {
      assert (session != NULL);
      error_code = session->load_batch (*thread_p, batch, use_temp_batch, is_batch_accepted, status);

      packer.set_buffer_and_pack_all (eb, status);

      reply_data = eb.get_ptr ();
      reply_data_size = (int) packer.get_current_size ();
    }
  else
    {
      if (batch != NULL)
	{
	  load_delete (cubload::load_heap_id (), batch);
	  batch = NULL;
	}
      if (er_errid () == NO_ERROR || !er_has_error ())
	{
	  error_code = ER_LDR_INVALID_STATE;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
	}

      return_error_to_client (thread_p, rid);
    }

  if (reply_data_size > 0)
    {
      mem_reply = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, reply_data_size);
      if (mem_reply == NULL)
	{
	  size_t alloc_size = (size_t) reply_data_size;
	  reply_data_size = 0;
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, alloc_size);
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  std::memcpy (mem_reply, reply_data, reply_data_size);
	}
    }

send_reply:
  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  char *ptr = or_pack_int (reply, reply_data_size);
  ptr = or_pack_int (ptr, error_code);
  or_pack_int (ptr, (is_batch_accepted ? 1 : 0));
  auto deleter = [buffer = mem_reply]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), mem_reply,
				     reply_data_size, std::move (deleter));
}

void
sloaddb_fetch_status (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  packing_packer packer;
  cubmem::extensible_block eb;

  char *buffer = NULL;
  int buffer_size = 0;

  load_session *session = NULL;
  int error_code = session_get_load_session (thread_p, session);
  if (error_code == NO_ERROR)
    {
      assert (session != NULL);
      load_status status;
      session->fetch_status (status, false);
      packer.set_buffer_and_pack_all (eb, status);

      buffer = eb.get_ptr ();
      buffer_size = (int) packer.get_current_size ();
    }
  else
    {
      if (er_errid () == NO_ERROR || !er_has_error ())
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INVALID_STATE, 0);
	}

      return_error_to_client (thread_p, rid);
    }

  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *mem_buffer = NULL;

  if (buffer_size > 0)
    {
      mem_buffer = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, buffer_size);
      if (mem_buffer == NULL)
	{
	  buffer_size = 0;
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  std::memcpy (mem_buffer, buffer, buffer_size);
	}
    }

  or_pack_int (reply, buffer_size);
  auto deleter = [buffer = mem_buffer]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), mem_buffer,
				     buffer_size, std::move (deleter));
}

void
sloaddb_destroy (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  load_session *session = NULL;
  int error_code = session_get_load_session (thread_p, session);
  if (error_code == NO_ERROR)
    {
      assert (session != NULL);

      session->wait_for_completion ();
      load_delete (session->get_heap_id (), session);
      session_set_load_session (thread_p, NULL);
    }

  if (er_errid () != NO_ERROR || er_has_error ())
    {
      return_error_to_client (thread_p, rid);
    }

  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  or_pack_int (reply, error_code);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

void
sloaddb_interrupt (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  load_session *session = NULL;
  int error_code = session_get_load_session (thread_p, session);
  if (error_code == NO_ERROR)
    {
      assert (session != NULL);

      session->interrupt ();
    }
  else
    {
      // what to do, what to do...
    }
}

/* The data of a reply that carries its error as a code only. When there is no memory, the error goes to the client before
 * the reply: with the code alone the utility would end without a text. */
static char *
alloc_reply_data (THREAD_ENTRY *thread_p, unsigned int rid, UINT64 size)
{
  char *data = (size <= INT_MAX) ? (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, (size_t) size) : NULL;
  if (data == NULL)
    {
      if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) size);
	}
      (void) return_error_to_client (thread_p, rid);
    }
  return data;
}

void
sloaddb_update_stats (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *buffer = NULL, *ptr = NULL;
  int buffer_size = 0;
  int oid_cnt = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  load_session *session = NULL;
  int error_code = session_get_load_session (thread_p, session);
  cubload::load_vec < const cubload::class_entry * >class_entries (cubload::load_heap_id ());
  cubmem::vector < OID > class_oids (cubmem::req_heap_id (SHMEM_ID_COMM_BUF));

  if (error_code != NO_ERROR)
    {
      goto end;
    }
  assert (session != NULL);

  /* check disable_statistics */
  if (session->get_args ().disable_statistics || session->get_args ().syntax_check)
    {
      error_code = NO_ERROR;
      goto end;
    }

  session->get_class_registry ().get_all_class_entries (class_entries);

  /* With --repartitioning, several class names of the object file may be loaded into one class: update it once. */
  for (const cubload::class_entry *class_entry:class_entries)
    {
      bool is_listed = false;

      if (class_entry->is_ignored ())
	{
	  continue;
	}
      for (const OID &class_oid:class_oids)
	{
	  if (OID_EQ (&class_oid, &class_entry->get_class_oid ()))
	    {
	      is_listed = true;
	      break;
	    }
	}
      if (!is_listed)
	{
	  class_oids.push_back (class_entry->get_class_oid ());
	}
    }
  oid_cnt = (int) class_oids.size ();

  /* start packing result */
  /* buffer_size is (int:number of OIDs) + size of packed OIDs */
  buffer_size = OR_INT_SIZE + (oid_cnt * sizeof (OID));
  buffer = alloc_reply_data (thread_p, rid, buffer_size);
  if (buffer == NULL)
    {
      buffer_size = 0;
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      goto end;
    }
  ptr = or_pack_int (buffer, oid_cnt);
  for (OID &class_oid:class_oids)
    {
      ptr = or_pack_oid (ptr, &class_oid);
    }

end:
  char *ptr2 = or_pack_int (reply, buffer_size);
  ptr2 = or_pack_int (ptr2, error_code);

  auto deleter = [buffer]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), buffer,
				     buffer_size, std::move (deleter));
}

void
ssession_stop_attached_threads (THREAD_ENTRY *thread_p, void *session)
{
  session_stop_attached_threads (thread_p, session);
}

void
ssession_interrupt_attached_threads (THREAD_ENTRY *thread_p, void *session)
{
  session_interrupt_attached_threads (thread_p, session);
}

void
ssession_destroy_attached_sessions (THREAD_ENTRY *thread_p, void *session, int client_id)
{
  session_destroy_attached_sessions (thread_p, session, client_id);
}

#if defined (ENABLE_UNUSED_FUNCTION)
static bool
cdc_check_client_connection ()
{
  /* is the connection that opened the CDC session alive? */
  return log_extract_owner_is_active (&cdc_Session_owner);
}
#endif /* ENABLE_UNUSED_FUNCTION */

void
spl_call (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error_code = NO_ERROR;
  packing_unpacker unpacker (request, (size_t) reqlen);

  DB_VALUE ret_value;
  db_make_null (&ret_value);

  /* 1) unpack arguments */
  cubpl::pl_signature sig;
  cubmem::vector < DB_VALUE > args (cubmem::req_heap_id (SHMEM_ID_COMM_BUF));
  int query_timeout = 0;
  unpacker.unpack_all (sig, args, query_timeout);
  if (unpacker.has_error ())
    {
      /* the procedure must not run with an argument that could not be read */
      error_code = er_errid ();
    }

  cubpl::pl_vec < std::reference_wrapper < DB_VALUE >> ref_args (cubpl::pl_heap_id (), args.begin (), args.end ());

  /* 2) invoke */
  cubpl::executor executor (sig);

  /* The client query timeout bounds the whole CALL. A nested CALL keeps the deadline of the outermost one and gives the
   * previous value back when it ends. */
  cubpl::session *session = (executor.get_stack () != nullptr) ? cubpl::get_session_if_exists () : nullptr;
  INT64 outer_deadline = 0;
  bool is_interrupted = false;
  if (session != nullptr)
    {
      outer_deadline = session->get_call_deadline ();
      if (outer_deadline == 0 && query_timeout != 0)
	{
	  session->set_call_deadline (log_get_clock_msec () + MAX (query_timeout, 0));
	}
    }

  if (error_code == NO_ERROR)
    {
      error_code = executor.fetch_args_peek (ref_args);
    }
  if (error_code == NO_ERROR)
    {
      error_code = executor.execute (ret_value);
    }

  if (session != nullptr)
    {
      /* a CALL that failed by the interrupt reports it as itself, not as an error of the procedure */
      is_interrupted = error_code != NO_ERROR
		       && (session->is_call_deadline_passed () || session->get_interrupt_id () == ER_INTERRUPTED);
      if (is_interrupted)
	{
	  error_code = ER_INTERRUPTED;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	}
      session->set_call_deadline (outer_deadline);
    }

  packing_packer packer;
  cubmem::extensible_block eb;
  if (error_code == NO_ERROR)
    {
      /* 3) pack. A large value can be refused; a CALL in a function may run inside the topop of an outer statement */
      error_code = cubmem::catch_alloc_error ([&] ()
      {
	packer.set_buffer_and_pack_all (eb, ret_value, executor.get_out_args ());
      });
    }
  if (error_code != NO_ERROR)
    {
      cubmem::string err_msg (cubmem::req_heap_id (SHMEM_ID_COMM_BUF));
      if (executor.get_stack ())
	{
	  const cubpl::pl_str &stack_err = executor.get_stack ()->get_error_message ();
	  err_msg.assign (stack_err.data (), stack_err.size ());
	}
      if (err_msg.empty () && error_code != ER_SP_EXECUTE_ERROR)
	{
	  err_msg.assign (er_msg ());
	}

      if (error_code !=
	  ER_SM_INVALID_METHOD_ENV	/* FIXME: error possibly occured in builtin method, It should be handled at CAS */
	  && error_code != ER_OUT_OF_VIRTUAL_MEMORY && !is_interrupted)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_EXECUTE_ERROR, 1, err_msg.c_str ());
	}
      (void) return_error_to_client (thread_p, rid);
      /* packed after the reply has decided the abort: a transaction it aborted (need_to_abort_tran ()) is reported as
       * ER_LK_UNILATERALLY_ABORTED, which pl_call () keeps, so the client ends the transaction too */
      packer.set_buffer_and_pack_all (eb, er_errid (), err_msg);
    }

  char *reply_data = eb.get_ptr ();
  int reply_data_size = (int) packer.get_current_size ();

  char *mem_reply = NULL;

  if (reply_data_size > 0)
    {
      /* without the block of an error the client sets one of its own, and the text of the procedure's error is lost */
      mem_reply = (char *) (error_code == NO_ERROR
			    ? shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, reply_data_size)
			    : shmem_heap_alloc_never_refused (SHMEM_ID_COMM_BUF, reply_data_size));
      if (mem_reply == NULL)
	{
	  size_t alloc_size = (size_t) reply_data_size;
	  reply_data_size = 0;
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 1, alloc_size);
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  std::memcpy (mem_reply, reply_data, reply_data_size);
	}
    }

  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = or_pack_int (reply, (int) END_CALLBACK);
  ptr = or_pack_int (ptr, reply_data_size);
  ptr = or_pack_int (ptr, error_code);

  auto deleter = [buffer = mem_reply]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), mem_reply,
				     reply_data_size, std::move (deleter));

  /*
    if (top_on_stack)
      {
        rctx->pop_stack (thread_p, top_on_stack);
      }
  */

  pr_clear_value_vector (args);
  db_value_clear (&ret_value);
}

#if 0
void
smethod_invoke_fold_constants (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  packing_unpacker unpacker (request, (size_t) reqlen);

  /* 1) unpack arguments */
  method_sig_list sig_list;
  cubmem::vector < DB_VALUE > args (cubmem::req_heap_id (SHMEM_ID_COMM_BUF));
  unpacker.unpack_all (sig_list, args);

  cubpl::pl_vec < std::reference_wrapper < DB_VALUE >> ref_args (cubpl::pl_heap_id (), args.begin (), args.end ());

  /* 2) invoke method */
  DB_VALUE ret_value;
  db_make_null (&ret_value);
  int error_code = xmethod_invoke_fold_constants (thread_p, sig_list, ref_args, ret_value);

  cubmethod::runtime_context *rctx = cubmethod::get_rctx (thread_p);
  cubmethod::method_invoke_group *top_on_stack = NULL;
  if (rctx)
    {
      top_on_stack = rctx->top_stack ();
    }

  if (rctx == NULL || top_on_stack == NULL)
    {
      /* might be interrupted and session is already freed */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      error_code = ER_INTERRUPTED;
      assert (false);		// oops
    }

  packing_packer packer;
  cubmem::extensible_block eb;
  if (error_code == NO_ERROR)
    {
      /* 3) make out arguments */

      method_sig_node *sig = sig_list.method_sig;
      DB_VALUE dummy_null;
      db_make_null (&dummy_null);
      cubmem::vector<std::reference_wrapper<DB_VALUE>> out_args (cubmem::req_heap_id (SHMEM_ID_PL_SERVER),
	  sig->num_method_args, dummy_null);
      for (int i = 0; i < sig->num_method_args; i++)
	{
	  if (sig->arg_info->arg_mode[i] == METHOD_ARG_MODE_IN)
	    {
	      continue;
	    }

	  int pos = sig->method_arg_pos[i];
	  out_args[pos] = std::ref (args[pos]);
	}

      /* 4) pack */
      packer.set_buffer_and_pack_all (eb, ret_value, out_args);
    }
  else
    {
      if (rctx->is_interrupted ())
	{
	  rctx->set_local_error_for_interrupt ();
	}
      else if (error_code !=
	       ER_SM_INVALID_METHOD_ENV)	/* FIXME: error possibly occured in builtin method, It should be handled at CAS */
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_EXECUTE_ERROR, 1, top_on_stack->get_error_msg ().c_str ());
	}
      else
	{
	  // error is already set
	  assert (er_errid () != NO_ERROR);
	}

      cubmem::string err_msg (cubmem::req_heap_id (SHMEM_ID_COMM_BUF));

      if (er_errid () == ER_SP_EXECUTE_ERROR)
	{
	  err_msg.assign (top_on_stack->get_error_msg ());
	}
      else if (er_msg ())
	{
	  err_msg.assign (er_msg ());
	}

      if (er_has_error ())
	{
	  error_code = er_errid ();
	}

      packer.set_buffer_and_pack_all (eb, er_errid (), err_msg);
      (void) return_error_to_client (thread_p, rid);
    }

  char *reply_data = eb.get_ptr ();
  int reply_data_size = (int) packer.get_current_size ();

  OR_ALIGNED_BUF (OR_INT_SIZE * 3) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = or_pack_int (reply, (int) END_CALLBACK);
  ptr = or_pack_int (ptr, reply_data_size);
  ptr = or_pack_int (ptr, error_code);

  // clear
  if (top_on_stack)
    {
      top_on_stack->reset (true);
      top_on_stack->end ();
    }

  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), reply_data,
				     reply_data_size);

  if (top_on_stack)
    {
      rctx->pop_stack (thread_p, top_on_stack);
    }

  pr_clear_value_vector (args);
  db_value_clear (&ret_value);
  sig_list.freemem ();
}
#endif

/*
 * CDC_FLASHBACK_CHECK_REQ_REMAINING () - reject a request with fewer than
 *   'needed' bytes left to unpack. Used before each fixed-size field, so a
 *   truncated or crafted request cannot be read past its own buffer.
 *
 * Expects the enclosing handler's 'error_code' and 'error' label, which every
 * CDC and flashback request handler below already has.
 */
#define CDC_FLASHBACK_CHECK_REQ_REMAINING(ptr, request, reqlen, needed) \
  do \
    { \
      if ((reqlen) - (int) ((ptr) - (request)) < (needed)) \
	{ \
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, \
		  (needed), ((reqlen) - (int) ((ptr) - (request)))); \
	  error_code = ER_NET_DATASIZE_MISMATCH; \
	  goto error; \
	} \
    } \
  while (0)

/*
 * CDC_FLASHBACK_CHECK_REQ_COUNT () - reject a client-supplied element count the
 *   rest of the request could not possibly hold. Each element needs at least
 *   'elem_size' bytes, so the bytes left over cap the count. The comparison is
 *   widened to INT64 so a huge count cannot overflow it.
 */
#define CDC_FLASHBACK_CHECK_REQ_COUNT(count, ptr, request, reqlen, elem_size) \
  do \
    { \
      if ((count) < 0 || (INT64) (count) > (INT64) ((reqlen) - (int) ((ptr) - (request))) / (elem_size)) \
	{ \
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, \
		  (int) (((reqlen) - (int) ((ptr) - (request))) / (elem_size)), (count)); \
	  error_code = ER_NET_DATASIZE_MISMATCH; \
	  goto error; \
	} \
    } \
  while (0)

/*
 * cdc_flashback_unpack_bounded_string () - unpack a length-prefixed string,
 *   rejecting a length that would read past the request or misalign later unpacks.
 *   return: advanced pointer on success, NULL if the length is out of range.
 *   ptr (in)         : position at the length prefix
 *   request (in)     : start of the request buffer
 *   reqlen (in)      : total request length
 *   out_string (out) : set on success
 *
 * or_unpack_string_nocopy() trusts its length prefix unconditionally; a
 * legitimate peer's length is always -1 or a multiple of OR_INT_SIZE, so
 * require that here too.
 */
static char *
cdc_flashback_unpack_bounded_string (char *ptr, char *request, int reqlen, char **out_string)
{
  int declared_len;
  char *after_len;

  if (reqlen - (int) (ptr - request) < OR_INT_SIZE)
    {
      return NULL;
    }

  after_len = or_unpack_int (ptr, &declared_len);

  if (declared_len != -1
      && (declared_len < OR_INT_SIZE || declared_len > (reqlen - (int) (after_len - request))
	  || declared_len % OR_INT_SIZE != 0
	  /* or_pack_string() always NUL-terminates before padding to declared_len, so a
	   * legitimate peer's string always has a NUL within its own declared span; a
	   * crafted one without it would let every downstream strlen()/strcmp() consumer
	   * (and, on the classname-not-found error path, the byte count sent back to the
	   * client) run past this buffer into adjacent heap memory. */
	  || memchr (after_len, '\0', declared_len) == NULL))
    {
      return NULL;
    }

  return or_unpack_string_nocopy (ptr, out_string);
}

/*
 * cdc_auth_make_response () - digest that answers a CDC challenge.
 *   return: NO_ERROR, or an error from the hash function.
 *   thread_p (in):
 *   nonce (in)         : challenge, as hex
 *   stored_password (in): password exactly as db_password holds it
 *   response (out)     : hex digest, CSS_CDC_AUTH_RESPONSE_SIZE bytes
 *
 * The client computes the same digest from the password the user typed, so the
 * password never crosses the channel and a recorded answer dies with its nonce.
 */
static int
cdc_auth_make_response (THREAD_ENTRY *thread_p, const char *nonce, const char *stored_password, char *response)
{
  char buffer[CSS_CDC_AUTH_NONCE_SIZE + AU_MAX_PASSWORD_BUF + 4];
  char *digest = NULL;
  int digest_len, error;

  snprintf (buffer, sizeof (buffer), "%s%s", nonce, stored_password);

  error = crypt_sha_two (thread_p, buffer, (int) strlen (buffer), 256, &digest, &digest_len, false);
  if (error != NO_ERROR || digest == NULL)
    {
      return (error != NO_ERROR) ? error : ER_FAILED;
    }

  strncpy (response, digest, CSS_CDC_AUTH_RESPONSE_SIZE - 1);
  response[CSS_CDC_AUTH_RESPONSE_SIZE - 1] = '\0';

  db_private_free_and_init (thread_p, digest);

  return NO_ERROR;
}

/* a challenge stays answerable this long; the client caps its handshake wait at 30 seconds too */
#define CDC_AUTH_CHALLENGE_TTL_SEC 30

/* key that signs CDC challenges, made once per server run */
static char cdc_Auth_key[32];
static bool cdc_Auth_key_ready = false;
static pthread_once_t cdc_Auth_key_once = PTHREAD_ONCE_INIT;

static void
cdc_auth_init_key (void)
{
  cdc_Auth_key_ready = (crypt_generate_random_bytes (cdc_Auth_key, sizeof (cdc_Auth_key)) == NO_ERROR);
}

/* what a signed challenge is for: a tag issued for one purpose must not pass for
 * another, so the CDC channel handshake and the login/user-switch proof cannot
 * borrow each other's tags */
#define CDC_AUTH_PURPOSE_CDC "cdc"
#define CDC_AUTH_PURPOSE_LOGIN "login"

/*
 * cdc_auth_sign () - tag that ties a challenge to its purpose, this connection,
 *   account and issue time, so the server can recognise its own challenge
 *   without storing it.
 *   purpose (in): what the challenge is for (CDC channel or login proof)
 *   tag (out): CSS_CDC_AUTH_RESPONSE_SIZE bytes of hex
 */
static int
cdc_auth_sign (CSS_CONN_ENTRY *conn, const char *purpose, const char *user_name, const char *nonce, INT64 issued_at,
	       char *tag)
{
  char msg[CSS_CDC_AUTH_NONCE_SIZE + DB_MAX_USER_LENGTH + 64];
  int len;

  (void) pthread_once (&cdc_Auth_key_once, cdc_auth_init_key);
  if (!cdc_Auth_key_ready)
    {
      return ER_FAILED;
    }

  len = snprintf (msg, sizeof (msg), "%s|%s|%d|%d|%s|%lld", purpose, nonce, (int) conn->fd, conn->client_id, user_name,
		  (long long) issued_at);
  if (len < 0 || len >= (int) sizeof (msg))
    {
      return ER_FAILED;
    }

  return crypt_hmac_sha256_hex (cdc_Auth_key, sizeof (cdc_Auth_key), msg, len, tag, CSS_CDC_AUTH_RESPONSE_SIZE);
}

/*
 * cdc_auth_lookup () - read an account's stored password and DBA-group
 *   membership, at most one lookup at a time per connection (each borrows a
 *   transaction index, so overlapping requests could otherwise hold many).
 *   return: NO_ERROR, ER_AU_AUTHORIZATION_FAILURE if a lookup is already running
 *           on this connection, ER_AU_INVALID_USER if there is no such account,
 *           or another error if the account could not be read.
 *   is_loginable (out): whether the account may log in; may be NULL
 *
 * Shared by the CDC handshake and the login password proof.
 */
static int
cdc_auth_lookup (THREAD_ENTRY *thread_p, const char *user_name, char *stored, int stored_size, bool *is_dba,
		 bool *is_loginable)
{
  int error;

  if (!ATOMIC_CAS (&thread_p->conn_entry->cdc_auth_busy, 0, 1))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_AUTHORIZATION_FAILURE, 0);
      return ER_AU_AUTHORIZATION_FAILURE;
    }

  error = cdc_find_user_info (thread_p, user_name, stored, stored_size, is_dba, is_loginable);
  (void) ATOMIC_TAS (&thread_p->conn_entry->cdc_auth_busy, 0);

  return error;
}

/*
 * scdc_auth_challenge () - first half of the CDC channel handshake.
 *
 * Sends a fresh nonce, the scheme the password is stored under, the issue time
 * and a tag over them; nothing is kept on the server. An account that does not
 * exist gets the same reply shape (scheme 0), and the response step refuses it.
 */
void
scdc_auth_challenge (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 4 + OR_BIGINT_SIZE + CSS_CDC_AUTH_NONCE_SIZE + CSS_CDC_AUTH_RESPONSE_SIZE +
		  2 * MAX_ALIGNMENT) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  char *user_name = NULL;
  char stored[AU_MAX_PASSWORD_BUF + 4] = { '\0' };
  char nonce_bytes[CSS_CDC_AUTH_NONCE_SIZE / 2];
  char nonce[CSS_CDC_AUTH_NONCE_SIZE];
  char tag[CSS_CDC_AUTH_RESPONSE_SIZE];
  INT64 issued_at;
  bool is_dba = false;
  int scheme = 0;

  if (request == NULL || cdc_flashback_unpack_bounded_string (request, request, reqlen, &user_name) == NULL
      || user_name == NULL || strlen (user_name) >= DB_MAX_USER_LENGTH)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT_SIZE, reqlen);
      goto error;
    }

  if (crypt_generate_random_bytes (nonce_bytes, sizeof (nonce_bytes)) != NO_ERROR)
    {
      goto error;
    }
  str_to_hex_prealloced (nonce_bytes, sizeof (nonce_bytes), nonce, sizeof (nonce), HEX_UPPERCASE);

  if (cdc_auth_lookup (thread_p, user_name, stored, sizeof (stored), &is_dba, NULL) == NO_ERROR)
    {
      scheme = IS_ENCODED_ANY (stored) ? (int) stored[0] : 0;
    }
  else if (er_errid () == ER_AU_AUTHORIZATION_FAILURE)
    {
      goto error;		/* another handshake step is running on this connection */
    }
  memset (stored, 0, sizeof (stored));

  issued_at = (INT64) time (NULL);
  if (cdc_auth_sign (thread_p->conn_entry, CDC_AUTH_PURPOSE_CDC, user_name, nonce, issued_at, tag) != NO_ERROR)
    {
      goto error;
    }

  ptr = or_pack_int (reply, NO_ERROR);
  ptr = or_pack_int (ptr, scheme);
  ptr = or_pack_string (ptr, nonce);
  ptr = or_pack_int64 (ptr, issued_at);
  ptr = or_pack_string (ptr, tag);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, (int) (ptr - reply));

  return;

error:

  return_error_to_client (thread_p, rid);
  css_send_abort_to_client (thread_p->conn_entry, rid);
}

/*
 * cdc_auth_response_matches () - compare two hex digests without leaking how
 *   far they agree.
 *   return: true if they are identical.
 */
static bool
cdc_auth_response_matches (const char *expected, const char *given)
{
  int i, diff = 0;

  if (strlen (given) != CSS_CDC_AUTH_RESPONSE_SIZE - 1)
    {
      return false;
    }

  for (i = 0; i < CSS_CDC_AUTH_RESPONSE_SIZE - 1; i++)
    {
      diff |= (expected[i] ^ given[i]);
    }

  return (diff == 0);
}

/*
 * scdc_auth_response () - second half of the CDC channel handshake.
 *
 * The request carries everything to judge it: account, nonce, issue time, tag
 * and answer. The tag proves the challenge came from this server for this
 * connection and account; the answer proves the password; the account must be
 * DBA or in its group. Only then is the connection marked authenticated.
 */
void
scdc_auth_response (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  char *user_name = NULL, *nonce = NULL, *tag = NULL, *answer = NULL;
  char expected[CSS_CDC_AUTH_RESPONSE_SIZE];
  char stored[AU_MAX_PASSWORD_BUF + 4] = { '\0' };
  INT64 issued_at = 0, now;
  bool is_dba = false;
  int error_code = ER_AU_AUTHORIZATION_FAILURE;

  /* request: user | nonce | issued_at | tag | answer */
  ptr = (request != NULL) ? cdc_flashback_unpack_bounded_string (request, request, reqlen, &user_name) : NULL;
  ptr = (ptr != NULL) ? cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &nonce) : NULL;
  /* or_unpack_int64 () aligns first, so check the room from the aligned position */
  if (ptr != NULL && reqlen - (int) (PTR_ALIGN (ptr, MAX_ALIGNMENT) - request) >= OR_BIGINT_SIZE)
    {
      ptr = or_unpack_int64 (ptr, &issued_at);
      ptr = cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &tag);
      ptr = (ptr != NULL) ? cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &answer) : NULL;
    }
  else
    {
      ptr = NULL;
    }

  if (ptr == NULL || user_name == NULL || nonce == NULL || tag == NULL || answer == NULL
      || strlen (user_name) >= DB_MAX_USER_LENGTH || strlen (nonce) != CSS_CDC_AUTH_NONCE_SIZE - 1)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT_SIZE, reqlen);
      return_error_to_client (thread_p, rid);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  now = (INT64) time (NULL);
  if (cdc_auth_sign (thread_p->conn_entry, CDC_AUTH_PURPOSE_CDC, user_name, nonce, issued_at, expected) != NO_ERROR
      || !cdc_auth_response_matches (expected, tag) || issued_at > now || now - issued_at > CDC_AUTH_CHALLENGE_TTL_SEC)
    {
      /* not a challenge this server issued to this connection for this account, or expired */
    }
  else if (cdc_auth_lookup (thread_p, user_name, stored, sizeof (stored), &is_dba, NULL) != NO_ERROR
	   || cdc_auth_make_response (thread_p, nonce, stored, expected) != NO_ERROR
	   || !cdc_auth_response_matches (expected, answer))
    {
      /* unknown account, unreadable password, or a wrong answer */
    }
  else if (!is_dba)
    {
      /* the password was right, the account just has no business driving CDC */
      error_code = ER_AU_DBA_ONLY;
    }
  else
    {
      error_code = NO_ERROR;
      thread_p->conn_entry->cdc_auth_done = true;
    }
  memset (stored, 0, sizeof (stored));

  if (error_code == ER_AU_DBA_ONLY)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
    }
  else if (error_code != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_AUTHORIZATION_FAILURE, 0);
    }

  (void) or_pack_int (reply, error_code);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * auth_may_switch_user () - may this session become user_name? It may if it
 *   just proved that account's password, or if the session is already DBA or a
 *   DBA group member, who may switch users without one (CALL LOGIN spec).
 */
static bool
auth_may_switch_user (THREAD_ENTRY *thread_p, const char *user_name)
{
  char password[AU_MAX_PASSWORD_BUF + 4];
  bool is_dba_group = false;
  bool found;

  if (css_consume_auth_proof (thread_p->conn_entry, user_name, NULL))
    {
      return true;
    }

  found = cdc_get_user_info (thread_p, logtb_find_current_client_name (thread_p), password, sizeof (password),
			     &is_dba_group);
  memset (password, 0, sizeof (password));

  return (found && is_dba_group);
}

/*
 * sau_challenge () - first half of proving a password before a client login or
 *   user switch, signed the way the CDC handshake is.
 *
 * Sends a fresh nonce, the scheme the password is stored under, the issue time
 * and a tag over them; nothing is kept on the server. Unlike the CDC channel, an
 * unknown account is reported (ER_AU_INVALID_USER), as a client login always did,
 * and so is an account that may not log in (ER_AU_LOGIN_DISABLED), before any
 * password, the order perform_login () checks them in.
 */
void
sau_challenge (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (CSS_AU_CHALLENGE_REPLY_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  char *user_name = NULL;
  char stored[AU_MAX_PASSWORD_BUF + 4] = { '\0' };
  char nonce_bytes[CSS_CDC_AUTH_NONCE_SIZE / 2];
  char nonce[CSS_CDC_AUTH_NONCE_SIZE] = { '\0' };
  char tag[CSS_CDC_AUTH_RESPONSE_SIZE] = { '\0' };
  char salt[CSS_AU_SALT_SIZE] = { '\0' };
  char stored_name[CSS_AU_NAME_SIZE] = { '\0' };
  INT64 issued_at = 0;
  bool is_dba = false, is_loginable = true;
  int scheme = 0, error;

  if (request == NULL || cdc_flashback_unpack_bounded_string (request, request, reqlen, &user_name) == NULL
      || user_name == NULL || strlen (user_name) >= DB_MAX_USER_LENGTH)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT_SIZE, reqlen);
      error = ER_NET_DATASIZE_MISMATCH;
    }
  else if (crypt_generate_random_bytes (nonce_bytes, sizeof (nonce_bytes)) != NO_ERROR)
    {
      error = ER_FAILED;
    }
  else
    {
      str_to_hex_prealloced (nonce_bytes, sizeof (nonce_bytes), nonce, sizeof (nonce), HEX_UPPERCASE);

      error = cdc_auth_lookup (thread_p, user_name, stored, sizeof (stored), &is_dba, &is_loginable);
      if (error == ER_AU_INVALID_USER)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_INVALID_USER, 1, user_name);
	}
      else if (error == NO_ERROR && !is_loginable)
	{
	  error = ER_AU_LOGIN_DISABLED;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, user_name);
	}
      else if (error == NO_ERROR)
	{
	  scheme = IS_ENCODED_ANY (stored) ? (int) stored[0] : 0;
	  /* a salted password: the client needs its salt and the name as stored to build
	   * the same stored form. Neither is secret; the salt is stored in the clear in
	   * front of the hash. The client cannot upper-case the name itself before boot. */
	  if (scheme == ENCODE_PREFIX_SHA2_512_SALT && strlen (stored + 1) > CSS_AU_SALT_SIZE - 1)
	    {
	      memcpy (salt, stored + 1, CSS_AU_SALT_SIZE - 1);
	      salt[CSS_AU_SALT_SIZE - 1] = '\0';
	      intl_identifier_upper (user_name, stored_name);
	    }
	  issued_at = (INT64) time (NULL);
	  error = cdc_auth_sign (thread_p->conn_entry, CDC_AUTH_PURPOSE_LOGIN, user_name, nonce, issued_at, tag);
	}
      memset (stored, 0, sizeof (stored));
    }

  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  /* the client reads a fixed-size reply; zero it so no stale stack bytes go out */
  memset (reply, 0, OR_ALIGNED_BUF_SIZE (a_reply));
  ptr = or_pack_int (reply, error);
  ptr = or_pack_int (ptr, scheme);
  ptr = or_pack_string (ptr, nonce);
  ptr = or_pack_int64 (ptr, issued_at);
  ptr = or_pack_string (ptr, tag);
  ptr = or_pack_string (ptr, salt);
  ptr = or_pack_string (ptr, stored_name);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sau_response () - second half. The request carries the account,
 *   nonce, issue time, tag and answer: a fresh tag from this server for this
 *   connection and account plus the right answer prove the password, which the
 *   next login or user switch then spends (css_consume_auth_proof ()).
 */
void
sau_response (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  char *user_name = NULL, *nonce = NULL, *tag = NULL, *answer = NULL;
  char expected[CSS_CDC_AUTH_RESPONSE_SIZE];
  char stored[AU_MAX_PASSWORD_BUF + 4] = { '\0' };
  INT64 issued_at = 0, now;
  bool is_dba = false;
  int error = ER_AU_INVALID_PASSWORD;

  /* a new attempt spends whatever this connection proved before */
  css_set_auth_proof (thread_p->conn_entry, NULL, false);

  /* request: user | nonce | issued_at | tag | answer */
  ptr = (request != NULL) ? cdc_flashback_unpack_bounded_string (request, request, reqlen, &user_name) : NULL;
  ptr = (ptr != NULL) ? cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &nonce) : NULL;
  /* or_unpack_int64 () aligns first, so check the room from the aligned position */
  if (ptr != NULL && reqlen - (int) (PTR_ALIGN (ptr, MAX_ALIGNMENT) - request) >= OR_BIGINT_SIZE)
    {
      ptr = or_unpack_int64 (ptr, &issued_at);
      ptr = cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &tag);
      ptr = (ptr != NULL) ? cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &answer) : NULL;
    }
  else
    {
      ptr = NULL;
    }

  now = (INT64) time (NULL);
  if (ptr == NULL || user_name == NULL || nonce == NULL || tag == NULL || answer == NULL
      || strlen (user_name) >= DB_MAX_USER_LENGTH || strlen (nonce) != CSS_CDC_AUTH_NONCE_SIZE - 1)
    {
      /* malformed */
    }
  else if (cdc_auth_sign (thread_p->conn_entry, CDC_AUTH_PURPOSE_LOGIN, user_name, nonce, issued_at, expected) != NO_ERROR
	   || !cdc_auth_response_matches (expected, tag) || issued_at > now
	   || now - issued_at > CDC_AUTH_CHALLENGE_TTL_SEC)
    {
      /* not a challenge this server issued to this connection for this account, or expired */
    }
  else if (cdc_auth_lookup (thread_p, user_name, stored, sizeof (stored), &is_dba, NULL) != NO_ERROR
	   || cdc_auth_make_response (thread_p, nonce, stored, expected) != NO_ERROR
	   || !cdc_auth_response_matches (expected, answer))
    {
      /* unknown account, unreadable password, or a wrong answer */
    }
  else
    {
      error = NO_ERROR;
      css_set_auth_proof (thread_p->conn_entry, user_name, is_dba);
    }
  memset (stored, 0, sizeof (stored));

  if (error != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_INVALID_PASSWORD, 0);
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_int (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

void
scdc_start_session (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int error_code;
  int max_log_item, extraction_timeout, all_in_cond, num_extraction_user, num_extraction_class;
  int client_capabilities = 0;
  uint64_t *extraction_classoids = NULL;
  char **extraction_user = NULL;

  char *dummy_user = NULL;
  char *cdc_db_user = NULL;

  SOCKET prev_fd = INVALID_SOCKET;
  int prev_client_id = -1;
  bool session_claimed = false;

  if (prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG) == 0)
    {
      error_code = ER_CDC_NOT_AVAILABLE;
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_CDC_NOT_AVAILABLE, 0);
      goto error;
    }

  /* CBRD-27436: no client identity on this channel, so CHECK_AUTHORIZATION can't
   * gate it -- require the challenge-response instead. The db user still leads
   * the request, but is now only a field to step over. */
  if (request == NULL || reqlen < OR_INT_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT_SIZE, reqlen);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  ptr = cdc_flashback_unpack_bounded_string (request, request, reqlen, &cdc_db_user);
  if (ptr == NULL || cdc_db_user == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0, -1);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }
  if (!log_extract_check_authorization (thread_p, LOG_EXTRACT_CDC))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
      error_code = ER_AU_DBA_ONLY;
      goto error;
    }

  /* CBRD-27436: not yet fully validated -- nothing below may affect *other*
   * connections' state yet (see the deferred takeover before the success reply). */

  /* These 4 ints are unpacked unconditionally and weren't covered by the
   * db_user check above -- a short-but-valid request would otherwise read
   * past the buffer here. */
  CDC_FLASHBACK_CHECK_REQ_REMAINING (ptr, request, reqlen, 4 * OR_INT_SIZE);

  ptr = or_unpack_int (ptr, &max_log_item);
  ptr = or_unpack_int (ptr, &extraction_timeout);
  ptr = or_unpack_int (ptr, &all_in_cond);
  ptr = or_unpack_int (ptr, &num_extraction_user);

  /* Bound the count against the remaining request length before the unpack
   * loop -- each user needs at least a length prefix. */
  CDC_FLASHBACK_CHECK_REQ_COUNT (num_extraction_user, ptr, request, reqlen, OR_INT_SIZE);

  if (num_extraction_user > 0)
    {
      /* calloc, not malloc: on an early exit (below) the error path frees every
       * slot up to num_extraction_user, including ones a failed strdup() never
       * reached -- those must start out NULL, not uninitialized heap. */
      extraction_user = (char **) shmem_heap_alloc_unlimited (SHMEM_ID_CDC, num_extraction_user * sizeof (char *));
      if (extraction_user == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (char *) * num_extraction_user);
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto error;
	}
      memset (extraction_user, 0, num_extraction_user * sizeof (char *));

      for (int i = 0; i < num_extraction_user; i++)
	{
	  ptr = cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &dummy_user);
	  if (ptr == NULL || dummy_user == NULL)
	    {
	      /* NULL covers both an out-of-range length and a declared-NULL (-1)
	       * entry -- either way strdup (NULL) would be undefined behavior. */
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0, -1);
	      error_code = ER_NET_DATASIZE_MISMATCH;
	      goto error;
	    }

	  extraction_user[i] = shmem_heap_strdup_unlimited (SHMEM_ID_CDC, dummy_user);
	  if (extraction_user[i] == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, strlen (dummy_user));
	      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	      goto error;
	    }
	}
    }

  /* Unpacked unconditionally right after a loop that may have already
   * consumed all remaining bytes -- check before reading it. */
  CDC_FLASHBACK_CHECK_REQ_REMAINING (ptr, request, reqlen, OR_INT_SIZE);

  ptr = or_unpack_int (ptr, &num_extraction_class);

  if (num_extraction_class < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0, num_extraction_class);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  if (num_extraction_class > 0)
    {
      /* Bound the count against the remaining request length -- each class oid
       * is packed as an int64. or_unpack_int64() aligns the pointer up to
       * MAX_ALIGNMENT before reading, and the first read also consumes that
       * padding, so measure from the aligned position; counting from the
       * unaligned pointer would let the loop read up to MAX_ALIGNMENT-1 bytes
       * past the request. */
      char *aligned_ptr = PTR_ALIGN (ptr, MAX_ALIGNMENT);

      if ((INT64) num_extraction_class > (INT64) (reqlen - (int) (aligned_ptr - request)) / OR_BIGINT_SIZE)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2,
		  (int) ((reqlen - (int) (aligned_ptr - request)) / OR_BIGINT_SIZE), num_extraction_class);
	  error_code = ER_NET_DATASIZE_MISMATCH;
	  goto error;
	}

      extraction_classoids = (UINT64 *) shmem_heap_alloc_unlimited (SHMEM_ID_CDC, sizeof (UINT64) * num_extraction_class);
      if (extraction_classoids == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  sizeof (UINT64) * num_extraction_class);
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto error;
	}

      for (int i = 0; i < num_extraction_class; i++)
	{
	  ptr = or_unpack_int64 (ptr, (INT64 *) & extraction_classoids[i]);
	}
    }

  /* A client library that puts Internal LOB values together from CDC_LOB_PIECE items says so last; an older one
   * stops before, and gets each value whole in the DML item. */
  if (reqlen - (int) (PTR_ALIGN (ptr, INT_ALIGNMENT) - request) >= OR_INT_SIZE)
    {
      ptr = or_unpack_int (ptr, &client_capabilities);
    }

  cdc_log
  ("%s : max_log_item (%d), extraction_timeout (%d), all_in_cond (%d), num_extraction_user (%d), num_extraction_class (%d)",
   __func__, max_log_item, extraction_timeout, all_in_cond, num_extraction_user, num_extraction_class);

  /* Only now, fully validated, do we affect *other* connections: take the session
   * (checked by log_extract_owner_is_owner () for every other CDC opcode) and close
   * an incumbent one. Doing this earlier would let a request that fails a later
   * check still kill a running consumer for nothing. CDC takes a session over
   * even from a live owner: a restarted client must be able to reconnect.
   *
   * The producer has to be paused before cdc_set_configuration() below, which
   * frees the extraction filter the producer reads in cdc_is_filtered_user()
   * and cdc_is_filtered_class().
   *
   * scdc_start_session may be called again without a preceding scdc_end_session when the previous CDC client
   * terminated abnormally (e.g. killed with Ctrl+C) and therefore could not request NET_SERVER_CDC_END_SESSION.
   * In that case always accept the new connection and forcibly shut down the previous connection (its socket)
   * so that a restarted client can reconnect. */
  cdc_session_lock ();
  (void) log_extract_owner_claim (&cdc_Session_owner, thread_p, true, &prev_fd, &prev_client_id);
  session_claimed = true;

  if (prev_fd != INVALID_SOCKET)
    {
      if (thread_p->conn_entry->fd != prev_fd)
	{
	  /* A new client is requesting a session while the previous one still holds the CDC connection.
	   * Verify client_id as well as fd since a stale fd may be reused by an unrelated client. */
	  CSS_CONN_ENTRY *prev_conn = css_find_conn_from_fd (prev_fd);

	  if (prev_conn != NULL && prev_conn != thread_p->conn_entry)
	    {
	      int r = rmutex_lock (NULL, &prev_conn->rmutex);
	      assert (r == NO_ERROR);

	      if (prev_conn->status == CONN_OPEN && prev_conn->fd == prev_fd && prev_conn->client_id == prev_client_id)
		{
		  cdc_log ("%s : forcibly shut down the previous CDC connection (fd %d, client_id %d) "
			   "for the new client (fd %d)", __func__, prev_fd, prev_client_id, thread_p->conn_entry->fd);

		  /* 0 == cubconn::connection::ignore_level::DONT_IGNORE; no wait */
		  css_request_shutdown_conn (prev_conn, 0, false, 0);
		}

	      r = rmutex_unlock (NULL, &prev_conn->rmutex);
	      assert (r == NO_ERROR);
	    }
	}

      /* the previous session is being replaced; pause loginfo producer thread (cdc). */
      if (cdc_Gl.producer.state != CDC_PRODUCER_STATE_WAIT)
	{
	  cdc_pause_producer ();
	}

      LSA_SET_NULL (&cdc_Gl.consumer.next_lsa);
    }

  error_code =
	  cdc_set_configuration (max_log_item, extraction_timeout, all_in_cond, extraction_user, num_extraction_user,
				 extraction_classoids, num_extraction_class,
				 (client_capabilities & CDC_CLIENT_LOB_IN_PIECES) != 0);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  log_extract_owner_end_request (&cdc_Session_owner, thread_p);
  cdc_session_unlock ();

  or_pack_int (reply, error_code);

  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  return;

error:

  if (session_claimed)
    {
      /* The session was taken but could not be set up; leave it ownerless rather
       * than owned by a connection the client was just told failed. */
      (void) log_extract_owner_release (&cdc_Session_owner, thread_p);
      cdc_session_unlock ();
    }

  if (extraction_user != NULL)
    {
      for (int i = 0; i < num_extraction_user; i++)
	{
	  if (extraction_user[i] != NULL)
	    {
	      shmem_heap_free (extraction_user[i]);
	      extraction_user[i] = NULL;
	    }
	}

      shmem_heap_free (extraction_user);
      extraction_user = NULL;
    }

  if (extraction_classoids != NULL)
    {
      shmem_heap_free (extraction_classoids);
      extraction_classoids = NULL;
    }

  or_pack_int (reply, error_code);

  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  return;
}

void
scdc_find_lsa (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_LOG_LSA_ALIGNED_SIZE + OR_INT64_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  LOG_LSA start_lsa;
  time_t input_time;
  int error_code;

  /* CBRD-27436: unlike scdc_start_session(), this request had no identity
   * check at all -- a client could skip START_SESSION and reach it directly. */
  if (!log_extract_owner_is_owner (&cdc_Session_owner, thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
      error_code = ER_AU_DBA_ONLY;
      goto error;
    }

  /* Never checked before this unconditional unpack -- a short/absent request
   * reads past a too-small buffer. */
  if (request == NULL || reqlen < OR_INT64_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT64_SIZE, reqlen);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  ptr = or_unpack_int64 (request, &input_time);
  //if scdc_find_lsa() is called more than once, it should pause running cdc_loginfo_producer_execute() thread

  cdc_log ("%s : input time (%lld)", __func__, (long long) input_time);

  error_code = cdc_find_lsa (thread_p, &input_time, &start_lsa);
  if (error_code == NO_ERROR || error_code == ER_CDC_ADJUSTED_LSA)
    {
      /* the search may take long: the session may have gone to another client meanwhile */
      if (!cdc_session_lock_as_owner (thread_p))
	{
	  error_code = ER_AU_DBA_ONLY;
	  goto error;
	}

      // check producer is sleep, and if not
      // make producer sleep, and producer request consumer to be sleep
      // if request is set to consumer to be sleep, go into spinlock
      // checks request is set to none, then if it is none,
      if (cdc_Gl.producer.state != CDC_PRODUCER_STATE_WAIT)
	{
	  cdc_pause_producer ();
	}

      cdc_set_extraction_lsa (&start_lsa, false);

      /* The client is about to be told to resume from here, so the volume holding that position has to be
       * kept from now on. Waiting for the first bundle leaves a window: extraction can come back as
       * ER_CDC_EXTRACTION_TIMEOUT before the volume is ever recorded, and archive removal is free to run
       * in between. */
      cdc_update_arv_num_to_keep (thread_p, &start_lsa);

      cdc_reinitialize_queue (&start_lsa);

      cdc_wakeup_producer ();
      cdc_session_unlock ();

      ptr = or_pack_int (reply, error_code);
      ptr = or_pack_log_lsa (ptr, &start_lsa);
      or_pack_int64 (ptr, input_time);

      cdc_log ("%s : reply contains start lsa (%lld|%d), output time (%lld)", __func__, LSA_AS_ARGS (&start_lsa),
	       (long long) input_time);

      (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

      return;
    }
  else
    {
      goto error;
    }

error:

  or_pack_int (reply, error_code);

  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

void
scdc_get_loginfo_metadata (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 3 + OR_LOG_LSA_ALIGNED_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  LOG_LSA start_lsa;
  LOG_LSA next_lsa;

  int total_length;
  char *log_info_list;
  int error_code = NO_ERROR;
  int num_log_info;
  LOG_EXTRACT_LSA_MATCH lsa_match;
  bool session_locked = false;

  int rc;

  /* CBRD-27436: unguarded -- a client could skip CDC_START_SESSION entirely
   * and reach it directly (see scdc_find_lsa()). */
  if (!log_extract_owner_is_owner (&cdc_Session_owner, thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
      error_code = ER_AU_DBA_ONLY;
      goto error;
    }

  /* Never checked before this unconditional unpack -- a short/absent request
   * reads past a too-small buffer. */
  if (request == NULL || reqlen < OR_LOG_LSA_ALIGNED_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_LOG_LSA_ALIGNED_SIZE, reqlen);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  or_unpack_log_lsa (request, &start_lsa);

  cdc_log ("%s : request from client contains start_lsa (%lld|%d)", __func__, LSA_AS_ARGS (&start_lsa));

  /* From here to the end of the bundle, what the request finds in the session stays as it is: two requests that both set
   * the session up would each delete the queue. cdc_make_loginfo () lets go of it while it waits for the producer. */
  if (!cdc_session_lock_as_owner (thread_p))
    {
      error_code = ER_AU_DBA_ONLY;
      goto error;
    }
  session_locked = true;

  if (LSA_ISNULL (&cdc_Gl.consumer.next_lsa))
    {
      /* if server is restarted while cdc is running, and client immediately calls extraction without scdc_find_lsa() */

      error_code = cdc_validate_lsa (thread_p, &start_lsa);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      if (cdc_Gl.producer.state != CDC_PRODUCER_STATE_WAIT)
	{
	  cdc_pause_producer ();
	}

      cdc_set_extraction_lsa (&start_lsa, true);

      /* Same window as in scdc_find_lsa(): record the volume before the first bundle is attempted. */
      cdc_update_arv_num_to_keep (thread_p, &start_lsa);

      cdc_reinitialize_queue (&start_lsa);

      cdc_wakeup_producer ();
    }

  /* the client resumes from the next position handed out, or asks for the last bundle again */
  lsa_match = log_extract_match_lsa (&start_lsa, &cdc_Gl.consumer.next_lsa, &cdc_Gl.consumer.start_lsa, NULL, NULL);
  if (lsa_match == LOG_EXTRACT_LSA_ISSUED)
    {
      error_code = cdc_make_loginfo (thread_p, &start_lsa);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      error_code = cdc_get_loginfo_metadata (&next_lsa, &total_length, &num_log_info);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
    }
  else if (lsa_match == LOG_EXTRACT_LSA_PREVIOUS && cdc_Gl.consumer.lob_failed
	   && cdc_restart_call (thread_p, &start_lsa) == NO_ERROR)
    {
      /* the last bundle told that a LOB value could not be read: produce it again rather than send it again */
      error_code = cdc_make_loginfo (thread_p, &start_lsa);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      error_code = cdc_get_loginfo_metadata (&next_lsa, &total_length, &num_log_info);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
    }
  else if (lsa_match == LOG_EXTRACT_LSA_PREVIOUS)
    {
      /* Send again; only the case, where cdc client re-request loginfo metadata requested last time due to a problem like shutdown, will be dealt. */
      error_code = cdc_get_loginfo_metadata (&next_lsa, &total_length, &num_log_info);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
    }
  else if (cdc_restart_call (thread_p, &start_lsa) == NO_ERROR)
    {
      /* the client failed in the middle of a LOB value and asks for its extraction call again */
      error_code = cdc_make_loginfo (thread_p, &start_lsa);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}

      error_code = cdc_get_loginfo_metadata (&next_lsa, &total_length, &num_log_info);
      if (error_code != NO_ERROR)
	{
	  goto error;
	}
    }
  else
    {
      _er_log_debug (ARG_FILE_LINE,
		     "requested extract lsa is (%lld | %d) is not in a range of previously requested lsa (%lld | %d) and next lsa to extract (%lld | %d)",
		     LSA_AS_ARGS (&start_lsa), LSA_AS_ARGS (&cdc_Gl.consumer.start_lsa),
		     LSA_AS_ARGS (&cdc_Gl.consumer.next_lsa));

      er_clear ();
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_CDC_INVALID_LOG_LSA, 1, LSA_AS_ARGS (&start_lsa));
      error_code = ER_CDC_INVALID_LOG_LSA;
      goto error;
    }

  cdc_session_unlock ();
  session_locked = false;

  ptr = or_pack_int (reply, error_code);

  ptr = or_pack_log_lsa (ptr, &next_lsa);
  ptr = or_pack_int (ptr, num_log_info);
  ptr = or_pack_int (ptr, total_length);

  cdc_log ("%s : reply contains next lsa (%lld|%d), num log info (%d), total length (%d)", __func__,
	   LSA_AS_ARGS (&next_lsa), num_log_info, total_length);

  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
  return;

error:

  if (session_locked)
    {
      cdc_session_unlock ();
    }

  or_pack_int (reply, error_code);

  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

void
scdc_get_loginfo (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  /* CBRD-27436: unguarded, reachable by skipping START_SESSION (see
   * scdc_find_lsa()). This reply carries no error-code framing, so report the
   * rejection in the packet header and answer with an empty buffer: the caller
   * fails immediately instead of waiting out its extraction timeout. */
  if (!log_extract_owner_is_owner (&cdc_Session_owner, thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
      thread_p->conn_entry->db_error = ER_AU_DBA_ONLY;
      (void) css_send_data_to_client (thread_p->conn_entry, rid, NULL, 0);
      thread_p->conn_entry->db_error = 0;
      return;
    }

  cdc_log ("%s : size of log info is %d", __func__, cdc_Gl.consumer.log_info_size);

  (void) css_send_data_to_client (thread_p->conn_entry, rid, cdc_Gl.consumer.log_info, cdc_Gl.consumer.log_info_size);

  return;
}

void
scdc_end_session (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int error_code;

  /* CBRD-27436: unguarded -- any client could end a session it never started,
   * force-disconnecting a legitimate consumer. Check ownership first. */
  if (!cdc_session_lock_as_owner (thread_p))
    {
      error_code = ER_AU_DBA_ONLY;
      or_pack_int (reply, error_code);
      (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      return;
    }

  error_code = cdc_cleanup (thread_p);

  cdc_log ("%s : clean up for cdc thread has done.", __func__);

  (void) log_extract_owner_release (&cdc_Session_owner, thread_p);
  cdc_session_unlock ();

  or_pack_int (reply, error_code);
  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  return;
}

/*
 * flashback_check_requester () - may the requester run flashback?
 *   return: true if so; otherwise the request has been refused and no session
 *           state touched.
 *
 * Decided by log_extract_check_authorization (), the function CDC uses too, and
 * refused the way CHECK_AUTHORIZATION refuses, so the client sees the same reply.
 */
static bool
flashback_check_requester (THREAD_ENTRY *thread_p, unsigned int rid)
{
  if (log_extract_check_authorization (thread_p, LOG_EXTRACT_FLASHBACK))
    {
      return true;
    }

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "");
  return_error_to_client (thread_p, rid);
  css_send_abort_to_client (thread_p->conn_entry, rid);

  return false;
}

/* The functions below flashback make -1 of a refused block of 1 MiB or more, and the reply has no text. */
static void
flashback_report_refusal (THREAD_ENTRY *thread_p, unsigned int rid, int *error_code)
{
  if (*error_code == ER_FAILED && er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      *error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      (void) return_error_to_client (thread_p, rid);
    }
}

void
sflashback_get_summary (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  std::function<void ()> deleter;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *area = NULL;
  int area_size = 0;
  UINT64 area_size64 = 0;

  int error_code = NO_ERROR;
  char *ptr;
  char *aligned_ptr;
  char *start_ptr;

  char *num_ptr;		//pointer in which 'number of summary' is located
  int tmp_num = 0;

  LC_FIND_CLASSNAME status;

  FLASHBACK_SUMMARY_CONTEXT context = { LSA_INITIALIZER, LSA_INITIALIZER, NULL, 0, 0 };

  time_t start_time = 0;
  time_t end_time = 0;

  char *classname = NULL;

  if (!flashback_check_requester (thread_p, rid))
    {
      return;
    }

  error_code = flashback_initialize (thread_p);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  /* A too-short (or NULL) request would otherwise dereference NULL / read
   * past a zero-byte allocation at the unconditional unpack below. */
  if (request == NULL || reqlen < OR_INT_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT_SIZE, reqlen);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  ptr = or_unpack_int (request, &context.num_class);

  /* Bound the count against the remaining request length -- each class name
   * is packed as a string. */
  CDC_FLASHBACK_CHECK_REQ_COUNT (context.num_class, ptr, request, reqlen, OR_INT_SIZE);

  for (int i = 0; i < context.num_class; i++)
    {
      OID classoid = OID_INITIALIZER;

      ptr = cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &classname);
      if (ptr == NULL || classname == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0, -1);
	  error_code = ER_NET_DATASIZE_MISMATCH;
	  goto error;
	}

      status = xlocator_find_class_oid (thread_p, classname, &classoid, NULL_LOCK);
      if (status != LC_CLASSNAME_EXIST)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FLASHBACK_INVALID_CLASS, 1, classname);
	  error_code = ER_FLASHBACK_INVALID_CLASS;
	  goto error;
	}

      context.classoids.emplace_back (classoid);
    }

  ptr = cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &context.user);
  if (ptr == NULL || context.user == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0, -1);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }
  /* Unpacked unconditionally right after a variable-length string field --
   * a request crafted to exactly exhaust reqlen there would otherwise read
   * these two int64s past the buffer. or_unpack_int64() aligns the pointer up
   * to MAX_ALIGNMENT before reading, so the reads can consume that padding on
   * top of 2 * OR_INT64_SIZE; measure the remaining bytes from the aligned
   * position to avoid reading past the request. */
  aligned_ptr = PTR_ALIGN (ptr, MAX_ALIGNMENT);
  if (reqlen - (int) (aligned_ptr - request) < 2 * OR_INT64_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2,
	      2 * OR_INT64_SIZE, (reqlen - (int) (aligned_ptr - request)));
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  ptr = or_unpack_int64 (ptr, &start_time);
  ptr = or_unpack_int64 (ptr, &end_time);

  error_code = flashback_verify_time (thread_p, &start_time, &end_time, &context.start_lsa, &context.end_lsa);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  assert (!LSA_ISNULL (&context.start_lsa));

  flashback_set_session_range (thread_p, &context.start_lsa, &context.end_lsa);
  flashback_set_min_log_pageid_to_keep (thread_p, &context.start_lsa);

  /* get summary list */
  error_code = flashback_make_summary_list (thread_p, &context);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  /* area : | class oid list | summary start time | summary end time | num summary | summary entry list |
   * summary entry : | trid | user | start/end time | num insert/update/delete | num class | class oid list |
   * OR_OID_SIZE * context.num_class means maximum class oid list size per summary entry */

  /* Computed in UINT64: num_class is bounded only by the request length and
   * num_summary by flashback_max_transaction (INT_MAX by default), so the
   * product overflows an int -- and would under-allocate the area the summary
   * entries are packed into -- long before it can overflow 64 bits. */
  area_size64 = OR_OID_SIZE * (UINT64) context.num_class + OR_INT64_SIZE + OR_INT64_SIZE + OR_INT_SIZE
		+ ((UINT64) OR_SUMMARY_ENTRY_SIZE_WITHOUT_CLASS + (UINT64) OR_OID_SIZE * context.num_class) * context.num_summary;

  area = alloc_reply_data (thread_p, rid, area_size64);
  if (area == NULL)
    {
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      goto error;
    }
  area_size = (int) area_size64;

  /* reply packing : error_code | area size */
  ptr = or_pack_int (reply, area_size);
  ptr = or_pack_int (ptr, error_code);

  /* area packing : OID list | num summary | summary info list */
  ptr = area;

  for (auto iter : context.classoids)
    {
      ptr = or_pack_oid (ptr, &iter);
    }

  ptr = or_pack_int64 (ptr, start_time);
  ptr = or_pack_int64 (ptr, end_time);

  num_ptr = ptr;

  ptr = or_pack_int (ptr, context.num_summary);
  ptr = flashback_pack_summary_entry (ptr, context, &tmp_num);

  if (context.num_summary != tmp_num)
    {
      or_pack_int (num_ptr, tmp_num);
    }

  deleter = [buffer = area]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  /* Release the request before the reply goes out: the client may send its
   * GET_LOGINFO as soon as it has the summary, and that request must not find
   * this one still being served. The session itself stays open for it. */
  flashback_end_request (thread_p);

  error_code =
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area,
	      area_size, std::move (deleter));

  if (error_code != NO_ERROR)
    {
      goto css_send_error;
    }

  return;
error:

  flashback_report_refusal (thread_p, rid, &error_code);
  if (error_code == ER_FLASHBACK_INVALID_CLASS)
    {
      char *mem_classname = alloc_reply_data (thread_p, rid, strlen (classname) + 1);
      if (mem_classname == NULL)
	{
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  ptr = or_pack_int (reply, 0);
	  or_pack_int (ptr, error_code);
	  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
	}
      else
	{
	  ptr = or_pack_int (reply, strlen (classname));
	  or_pack_int (ptr, error_code);

	  std::memcpy (mem_classname, classname, strlen (classname) + 1);
	  deleter = [buffer = mem_classname]() noexcept
	  {
	    if (buffer != NULL)
	      {
		shmem_heap_free (buffer);
	      }
	  };
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
					     mem_classname, strlen (classname), std::move (deleter));
	}
    }
  else if (error_code == ER_FLASHBACK_INVALID_TIME)
    {
      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, OR_INT64_SIZE);
      if (area == NULL)
	{
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  ptr = or_pack_int (reply, 0);
	  or_pack_int (ptr, error_code);
	  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
	}
      else
	{
	  ptr = or_pack_int (reply, OR_INT64_SIZE);
	  or_pack_int (ptr, error_code);

	  or_pack_int64 (area, log_Gl.hdr.db_creation);

	  deleter = [buffer = area]() noexcept
	  {
	    if (buffer != NULL)
	      {
		shmem_heap_free (buffer);
	      }
	  };
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area,
					     OR_INT64_SIZE, std::move (deleter));
	}
    }
  else
    {
      ptr = or_pack_int (reply, 0);
      or_pack_int (ptr, error_code);

      (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }

  if (error_code != ER_FLASHBACK_DUPLICATED_REQUEST)
    {
      /* if flashback variables are reset by duplicated request error,
       * variables for existing connection (valid connection) can be reset */
      flashback_reset_if_owner (thread_p);
    }

  return;

css_send_error:
  flashback_reset_if_owner (thread_p);

  return;
}

void
sflashback_get_loginfo (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  std::function<void ()> deleter;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *area = NULL;
  int area_size = 0;
  UINT64 area_size64 = 0;

  int error_code = NO_ERROR;
  char *ptr;
  char *start_ptr;

  int threshold_to_remove_archive = 0;
  bool request_begun = false;

  FLASHBACK_LOGINFO_CONTEXT context = { -1, NULL, LSA_INITIALIZER, LSA_INITIALIZER, 0, 0, false, 0, OID_INITIALIZER };

  /* request : trid | user | num_class | table oid list | start_lsa | end_lsa | num_item | forward/backward */

  if (!flashback_check_requester (thread_p, rid))
    {
      return;
    }

  /* Only the connection that opened the session with GET_SUMMARY may read log
   * info under it, one request at a time. Without this, a GET_LOGINFO from
   * anywhere else scans the log and, reading forward, moves
   * flashback_Min_log_pageid away from the archives the real session still
   * needs. A request refused here leaves the session as it is. */
  if (!flashback_begin_request (thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FLASHBACK_DUPLICATED_REQUEST, 0);
      error_code = ER_FLASHBACK_DUPLICATED_REQUEST;
      goto error;
    }
  request_begun = true;

  /* A too-short (or NULL) request would otherwise dereference NULL / read
   * past a zero-byte allocation at the unconditional unpack below. */
  if (request == NULL || reqlen < OR_INT_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT_SIZE, reqlen);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  ptr = or_unpack_int (request, &context.trid);
  ptr = cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &context.user);
  if (ptr == NULL || context.user == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0, -1);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }
  /* Unpacked unconditionally right after a variable-length string field --
   * a request crafted to exactly exhaust reqlen there would otherwise read
   * this past the buffer. */
  CDC_FLASHBACK_CHECK_REQ_REMAINING (ptr, request, reqlen, OR_INT_SIZE);

  ptr = or_unpack_int (ptr, &context.num_class);

  /* Bound the count against the remaining request length -- each class oid
   * is packed as an OID. */
  CDC_FLASHBACK_CHECK_REQ_COUNT (context.num_class, ptr, request, reqlen, OR_OID_SIZE);

  for (int i = 0; i < context.num_class; i++)
    {
      OID classoid;
      ptr = or_unpack_oid (ptr, &classoid);
      context.classoid_set.emplace (classoid);
    }

  /* The class-oid loop above may exhaust the request buffer well before this
   * point (e.g. context.num_class == 0); the four fields below are unpacked
   * unconditionally, so check for all of them together first. */
  if (reqlen - (int) (ptr - request) < 2 * OR_LOG_LSA_ALIGNED_SIZE + 2 * OR_INT_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2,
	      2 * OR_LOG_LSA_ALIGNED_SIZE + 2 * OR_INT_SIZE, (reqlen - (int) (ptr - request)));
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  ptr = or_unpack_log_lsa (ptr, &context.start_lsa);
  ptr = or_unpack_log_lsa (ptr, &context.end_lsa);
  ptr = or_unpack_int (ptr, &context.num_loginfo);
  if (context.num_loginfo < 0 || context.num_loginfo > FLASHBACK_MAX_NUM_LOGINFO_PER_REQUEST)
    {
      /* A requested-batch-size, not a buffer count, so this is bounded by its
       * own limit rather than by reqlen. The cap matters because the generation
       * loop keeps scanning past the requested range while it is short of this
       * count, so an inflated value turns into unbounded log reads. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2,
	      FLASHBACK_MAX_NUM_LOGINFO_PER_REQUEST, context.num_loginfo);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }
  ptr = or_unpack_int (ptr, &context.forward);

  /* the client sends back the positions it was handed; check them against what
   * the session remembers before any log page is read for them */
  if (!flashback_check_resume_lsa (thread_p, &context.start_lsa, &context.end_lsa))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CDC_INVALID_LOG_LSA, 2, LSA_AS_ARGS (&context.start_lsa));
      error_code = ER_CDC_INVALID_LOG_LSA;
      goto error;
    }

  error_code = flashback_make_loginfo (thread_p, &context);
  if (error_code != NO_ERROR)
    {
      goto error;
    }

  /* log info entries are chunks of memory that already packed together, and they need to be aligned
   * | lsa | lsa | num item | align | log info 1 | align | log info 2 | align | log info 3 | ..
   *
   * Computed in UINT64: queue_size is the total length actually generated, which
   * the requested batch size does not bound, so a huge transaction can push it
   * past INT_MAX. */
  area_size64 = 2 * (UINT64) OR_LOG_LSA_ALIGNED_SIZE + OR_INT_SIZE
		+ (UINT64) context.queue_size + (UINT64) context.num_loginfo * MAX_ALIGNMENT;

  area = alloc_reply_data (thread_p, rid, area_size64);
  if (area == NULL)
    {
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      /* nothing has been packed yet, so the generated entries are still only in the queue */
      flashback_free_loginfo_queue (thread_p, &context);
      goto error;
    }
  area_size = (int) area_size64;

  /* reply packing :  area size | error_code */
  ptr = or_pack_int (reply, area_size);
  or_pack_int (ptr, error_code);

  /* area packing : start lsa | end lsa | num item | item list */
  ptr = or_pack_log_lsa (area, &context.start_lsa);
  ptr = or_pack_log_lsa (ptr, &context.end_lsa);
  ptr = or_pack_int (ptr, context.num_loginfo);

  ptr = flashback_pack_loginfo (thread_p, ptr, context);

  deleter = [buffer = area]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  /* Settle the session before the reply goes out, as GET_SUMMARY does: the
   * client may send its next GET_LOGINFO as soon as it has this reply, and
   * that request must not find this one still being served. */
  if (flashback_is_loginfo_generation_finished (&context.start_lsa, &context.end_lsa))
    {
      flashback_reset_if_owner (thread_p);
    }
  else
    {
      /* the next GET_LOGINFO resumes from the positions just sent */
      flashback_set_issued_lsa (thread_p, &context.start_lsa, &context.end_lsa);

      if (context.forward)
	{
	  /* start_lsa is increased only if direction is forward */
	  flashback_set_min_log_pageid_to_keep (thread_p, &context.start_lsa);
	}

      flashback_end_request (thread_p);
    }

  error_code =
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area,
	      area_size, std::move (deleter));
  if (error_code != NO_ERROR)
    {
      goto css_send_error;
    }

  return;
error:

  flashback_report_refusal (thread_p, rid, &error_code);
  if (error_code == ER_FLASHBACK_SCHEMA_CHANGED)
    {
      area = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, OR_OID_SIZE);
      if (area == NULL)
	{
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  ptr = or_pack_int (reply, 0);
	  or_pack_int (ptr, error_code);
	  (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
	}
      else
	{
	  ptr = or_pack_int (reply, OR_OID_SIZE);
	  or_pack_int (ptr, error_code);
	  or_pack_oid (area, &context.invalid_class);

	  deleter = [buffer = area]() noexcept
	  {
	    if (buffer != NULL)
	      {
		shmem_heap_free (buffer);
	      }
	  };
	  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), area,
					     OR_OID_SIZE, std::move (deleter));
	}
    }
  else
    {
      ptr = or_pack_int (reply, 0);
      or_pack_int (ptr, error_code);
      (void) css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }

  if (request_begun)
    {
      flashback_reset_if_owner (thread_p);
    }

  return;
css_send_error:

  flashback_reset_if_owner (thread_p);
  return;
}


void
splcsql_compile (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error = ER_FAILED;
  PLCSQL_COMPILE_REQUEST compile_request;

  packing_unpacker unpacker (request, (size_t) reqlen);

  cubmem::extensible_block ext_blk;
  {
    cubpl::compile_handler compile_handler;
    error = cubmem::catch_alloc_error ([&] ()
    {
      unpacker.unpack_all (compile_request);
      return compile_handler.compile (compile_request, ext_blk);
    });
  }
  if (error == ER_LK_UNILATERALLY_ABORTED || (error == ER_OUT_OF_VIRTUAL_MEMORY && ext_blk.get_size () == 0))
    {
      /* the deferred abort the compile failed on: done here, its stack popped, and its error sent as by any request.
       * A refusal has no response that could carry its error either */
      (void) return_error_to_client (thread_p, rid);
    }

  char *mem_ext_blk = NULL;
  int ext_blk_size = ext_blk.get_size ();
  if (ext_blk_size > 0)
    {
      mem_ext_blk = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, ext_blk_size);
      if (mem_ext_blk == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  ext_blk_size = 0;
	  (void) return_error_to_client (thread_p, rid);
	}
      else
	{
	  std::memcpy (mem_ext_blk, ext_blk.get_ptr (), ext_blk_size);
	}
    }

  OR_ALIGNED_BUF (3 * OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr = or_pack_int (reply, (int) END_CALLBACK);
  ptr = or_pack_int (ptr, ext_blk_size);
  ptr = or_pack_int (ptr, error);

  auto deleter = [buffer = mem_ext_blk]() noexcept
  {
    if (buffer != NULL)
      {
	shmem_heap_free (buffer);
      }
  };
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
				     mem_ext_blk, ext_blk_size, std::move (deleter));
}

/*
 * smmon_get_server_info - get memory usage info from memory monitor
 *
 * return:
 *
 *  rid(in):
 *  request(in):
 *  reqlen(in):
 */
void
smmon_get_server_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *buffer_a = NULL, *buffer, *ptr;
  int size = 0;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int error = NO_ERROR;
#if !defined(WINDOWS)
  int top_n = 50;
  int req_flags = 0;
  if (request != NULL && reqlen >= OR_INT_SIZE)
    {
      char *rptr = or_unpack_int (request, &top_n);
      if (reqlen >= OR_INT_SIZE * 2)
	{
	  (void) or_unpack_int (rptr, &req_flags);
	}
    }
  if (!mmon_is_memory_monitor_enabled ())
    {
      static pthread_mutex_t g_mmon_rpc_lock = PTHREAD_MUTEX_INITIALIZER;
      static pthread_cond_t g_mmon_rpc_cv = PTHREAD_COND_INITIALIZER;
      static bool g_mmon_rpc_busy = false;
      alignas (8) static char g_mmon_rpc_buf[256 * 1024];
      static char g_mmon_text_buf[240 * 1024];
      struct timespec deadline;
      int wait_rc = 0;

      clock_gettime (CLOCK_REALTIME, &deadline);
      deadline.tv_sec += 5;
      pthread_mutex_lock (&g_mmon_rpc_lock);
      while (g_mmon_rpc_busy && wait_rc == 0)
	{
	  wait_rc = pthread_cond_timedwait (&g_mmon_rpc_cv, &g_mmon_rpc_lock, &deadline);
	}
      if (g_mmon_rpc_busy)
	{
	  pthread_mutex_unlock (&g_mmon_rpc_lock);
	  ptr = or_pack_int (reply, 0);
	  ptr = or_pack_int (ptr, ER_INTERFACE_HANDLE_TIMEOUT);
	  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
	  return;
	}
      g_mmon_rpc_busy = true;
      pthread_mutex_unlock (&g_mmon_rpc_lock);
      auto release_buf = [] () noexcept
      {
	pthread_mutex_lock (&g_mmon_rpc_lock);
	g_mmon_rpc_busy = false;
	pthread_cond_signal (&g_mmon_rpc_cv);
	pthread_mutex_unlock (&g_mmon_rpc_lock);
      };
      (void) mmon_build_summary (g_mmon_text_buf, sizeof (g_mmon_text_buf), top_n, (req_flags & 1) != 0);
      const char *sname = mmon_get_server_name ();
      int need = or_packed_string_length (sname, NULL);
      need = need % MAX_ALIGNMENT ? need + INT_ALIGNMENT : need;
      need += OR_INT64_SIZE + OR_INT64_SIZE + OR_INT_SIZE + or_packed_string_length (g_mmon_text_buf, NULL);
      if (need > (int) sizeof (g_mmon_rpc_buf))
	{
	  release_buf ();
	  ptr = or_pack_int (reply, 0);
	  ptr = or_pack_int (ptr, ER_OUT_OF_VIRTUAL_MEMORY);
	  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
	  return;
	}
      ptr = g_mmon_rpc_buf;
      ptr = or_pack_string (ptr, sname);
      ptr = or_pack_int64 (ptr, 0);
      ptr = or_pack_int64 (ptr, 0);
      ptr = or_pack_int (ptr, -1);
      ptr = or_pack_string (ptr, g_mmon_text_buf);
      size = (int) (ptr - g_mmon_rpc_buf);
      ptr = or_pack_int (reply, size);
      ptr = or_pack_int (ptr, NO_ERROR);
      css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
					 g_mmon_rpc_buf, size, std::move (release_buf));
      return;
    }

  MMON_SERVER_INFO server_info;
  mmon_aggregate_server_info (server_info);

  // Size of server name
  size += or_packed_string_length (server_info.server_name, NULL);
  size = size % MAX_ALIGNMENT ? size + INT_ALIGNMENT : size;

  // Size of total_mem_usage
  size += OR_INT64_SIZE;

  // Size of total_metainfo_mem_usage
  size += OR_INT64_SIZE;

  // Size of num_stat
  size += OR_INT_SIZE;

  // Size of stat name and memory usage
  for (const auto &s_info : server_info.stat_info)
    {
      // Size of filename
      size += or_packed_string_length (s_info.first.c_str (), NULL);
      size = size % MAX_ALIGNMENT ? size + INT_ALIGNMENT : size;

      // Size of memory usage
      size += OR_INT64_SIZE;
    }

  buffer_a = alloc_reply_data (thread_p, rid, size + MAX_ALIGNMENT);
  if (buffer_a == NULL)
    {
      error = ER_OUT_OF_VIRTUAL_MEMORY;
    }
  else
    {
      buffer = PTR_ALIGN (buffer_a, MAX_ALIGNMENT);

      ptr = buffer;

      ptr = or_pack_string (ptr, server_info.server_name);
      ptr = or_pack_int64 (ptr, server_info.total_mem_usage);
      ptr = or_pack_int64 (ptr, server_info.total_metainfo_mem_usage);
      ptr = or_pack_int (ptr, server_info.num_stat);

      for (const auto &s_info : server_info.stat_info)
	{
	  ptr = or_pack_string (ptr, s_info.first.c_str ());
	  ptr = or_pack_int64 (ptr, s_info.second);
	}
      assert (size == (int) (ptr - buffer));
    }

end:
  if (error != NO_ERROR)
    {
      ptr = or_pack_int (reply, 0);
      ptr = or_pack_int (ptr, error);
      css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
      shmem_heap_free (buffer_a);
    }
  else
    {
      ptr = or_pack_int (reply, size);
      ptr = or_pack_int (ptr, error);

      auto deleter = [buffer = buffer_a]() noexcept
      {
	if (buffer != NULL)
	  {
	    shmem_heap_free (buffer);
	  }
      };
      css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply), buffer, size,
					 std::move (deleter));
    }
#else // WINDOWS
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERFACE_NOT_SUPPORTED_OPERATION, 0);
  error = ER_INTERFACE_NOT_SUPPORTED_OPERATION;

  // send error
  ptr = or_pack_int (reply, 0);
  ptr = or_pack_int (ptr, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
#endif // !WINDOWS
}

/*
 * smmon_disable_force - disable memory_monitor forcely
 *
 * return:
 *
 *  rid(in):
 *  request(in):
 *  reqlen(in):
 */
void
smmon_disable_force (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE + OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  int error = NO_ERROR;
#if !defined(WINDOWS)
  mmon_disabled = true;

  ptr = or_pack_int (reply, 0);
  ptr = or_pack_int (ptr, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
#else // WINDOWS
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERFACE_NOT_SUPPORTED_OPERATION, 0);
  error = ER_INTERFACE_NOT_SUPPORTED_OPERATION;

  // send error
  ptr = or_pack_int (reply, 0);
  ptr = or_pack_int (ptr, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
#endif // !WINDOWS
}

/*
 * stdes_set_query_start_info - set the start time and sql text of the transaction
 *   thread_p(in): the thread pointer
 *   rid(in): the request id
 *   request(in): the request
 *   reqlen(in): the request length
 */
void
stdes_set_query_start_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *sql_user_text = NULL;
  char *new_text = NULL;
  char *old_text = NULL;
  int tran_index = -1;
  LOG_TDES *tdes_p;

  or_unpack_string_nocopy (request, &sql_user_text);
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  tdes_p = LOG_FIND_TDES (tran_index);
  assert (tdes_p != NULL);
  if (tdes_p)
    {
      if (sql_user_text)
	{
	  new_text = shmem_heap_strdup_unlimited (SHMEM_ID_TRAN_TABLE, sql_user_text);
	}

      /* tranlist copies the text under TR_TABLE_CS read mode, so swap it in write mode and free the old one after */
      TR_TABLE_CS_ENTER (thread_p);
      tdes_p->query_start_time = log_get_clock_msec ();

      if (tdes_p->tran_start_time == 0)
	{
	  tdes_p->tran_start_time = tdes_p->query_start_time;
	}

      old_text = tdes_p->ddl_sql_user_text;
      tdes_p->ddl_sql_user_text = new_text;
      tdes_p->ddl_start_time = tdes_p->query_start_time;
      TR_TABLE_CS_EXIT (thread_p);

      if (old_text != NULL)
	{
	  shmem_heap_free (old_text);
	  old_text = NULL;
	}
    }

  css_send_data_to_client (thread_p->conn_entry, rid, NULL, 0);
}

/*
 * stdes_reset_query_start_info - reset the query start time and sql text set by stdes_set_query_start_info ()
 *   thread_p(in): the thread pointer
 *   rid(in): the request id
 *   request(in): the request
 *   reqlen(in): the request length
 */
void
stdes_reset_query_start_info (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *old_text = NULL;
  int tran_index = -1;
  LOG_TDES *tdes_p;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  tdes_p = LOG_FIND_TDES (tran_index);
  assert (tdes_p != NULL);

  if (tdes_p)
    {
      TR_TABLE_CS_ENTER (thread_p);
      tdes_p->query_start_time = 0;
      tdes_p->ddl_start_time = 0;
      old_text = tdes_p->ddl_sql_user_text;
      tdes_p->ddl_sql_user_text = NULL;
      TR_TABLE_CS_EXIT (thread_p);

      if (old_text != NULL)
	{
	  shmem_heap_free (old_text);
	  old_text = NULL;
	}
    }

  css_send_data_to_client (thread_p->conn_entry, rid, NULL, 0);
}

/*
 * slob_create_dir - Called when a request is sent from the client to the server.
 *                   Invokes xlob_create_dir() to create the LOB directory
 *
 *   thread_p(in): the thread pointer
 *   rid(in): the request id
 *   request(in): the request
 *   reqlen(in): the request length
 */
void
slob_create_dir (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  HFID hfid;
  int *attrid_arr = NULL;
  int attrid_arr_length = 0;
  int error = NO_ERROR;

  if (!net_check_request_remaining (request, reqlen, request, OR_HFID_SIZE + OR_INT_SIZE))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_hfid (request, &hfid);
  ptr = or_unpack_int (ptr, &attrid_arr_length);

  if (!net_check_request_count (request, reqlen, ptr, attrid_arr_length, INT_MAX, OR_INT_SIZE, 1))
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  ptr = or_unpack_int_array (ptr, attrid_arr_length, &attrid_arr);
  if (attrid_arr_length > 0 && ptr == NULL)
    {
      /* allocation failure */
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  error = xlob_create_dir (thread_p, &hfid, attrid_arr, attrid_arr_length);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  db_private_free_and_init (thread_p, attrid_arr);

  ptr = or_pack_errcode (reply, error);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  return;
}

/*
 * slob_remove_dir - Called when a request is sent from the client to the server.
 *                   Invokes xlob_remove_dir() to remove the LOB directory
 *
 *   thread_p(in): the thread pointer
 *   rid(in): the request id
 *   request(in): the request
 *   reqlen(in): the request length
 */
void
slob_remove_dir (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *ptr;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  HFID hfid;
  int attrid;
  int error = NO_ERROR;

  ptr = or_unpack_hfid (request, &hfid);
  ptr = or_unpack_int (ptr, &attrid);

  error = xlob_remove_dir (thread_p, &hfid, attrid);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_errcode (reply, error);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  return;
}

/*
 * sfile_tracker_dump_file_list -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sfile_tracker_dump_file_list (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  FILE *outfp;
  int file_size;
  char *buffer;
  int buffer_size;
  int send_size;
  int invalid_only;
  int error;
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  ptr = or_unpack_int (request, &buffer_size);
  ptr = or_unpack_int (ptr, &invalid_only);

  buffer = (char *) db_private_alloc (thread_p, buffer_size);
  if (buffer == NULL)
    {
      css_send_abort_to_client (thread_p->conn_entry, rid);
      return;
    }

  outfp = tmpfile ();
  if (outfp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      css_send_abort_to_client (thread_p->conn_entry, rid);
      db_private_free_and_init (thread_p, buffer);
      return;
    }

  error = xfile_tracker_dump_file_list (thread_p, outfp, (bool) invalid_only);
  if (error != NO_ERROR)
    {
      /* Send the error instead of a list cut short by it. */
      (void) return_error_to_client (thread_p, rid);
      file_size = 0;
    }
  else
    {
      file_size = ftell (outfp);
    }

  /*
   * Send the file in pieces
   */
  rewind (outfp);

  /* the client reads the file size, then the error code (file_dump_file_list) */
  ptr = or_pack_int (reply, (int) file_size);
  (void) or_pack_errcode (ptr, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));

  while (file_size > 0)
    {
      if (file_size > buffer_size)
	{
	  send_size = buffer_size;
	}
      else
	{
	  send_size = file_size;
	}

      file_size -= send_size;
      if (fread (buffer, 1, send_size, outfp) == 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  css_send_abort_to_client (thread_p->conn_entry, rid);
	  /*
	   * Continue sending the stuff that was prmoised to client. In this case
	   * junk (i.e., whatever it is in the buffers) is sent.
	   */
	}
      css_send_data_to_client (thread_p->conn_entry, rid, buffer, send_size);
    }
  fclose (outfp);
  db_private_free_and_init (thread_p, buffer);
}

/*
 * sfile_tracker_clean_invalid_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sfile_tracker_clean_invalid_file (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int heap = 0, heap_ovf = 0, btree = 0, btree_ovf = 0;
  int error;
  OR_ALIGNED_BUF (OR_INT_SIZE * 5) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  error = xfile_tracker_clean_invalid_file (thread_p, &heap, &heap_ovf, &btree, &btree_ovf);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  ptr = or_pack_errcode (reply, error);
  ptr = or_pack_int (ptr, heap);
  ptr = or_pack_int (ptr, heap_ovf);
  ptr = or_pack_int (ptr, btree);
  ptr = or_pack_int (ptr, btree_ovf);

  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

#if !defined(NDEBUG)
/*
 * sfile_tracker_delete_target_file -
 *
 * return:
 *
 *   rid(in):
 *   request(in):
 *   reqlen(in):
 *
 * NOTE:
 */
void
sfile_tracker_delete_target_file (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error;
  char *target_vfid_str;
  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  (void) or_unpack_string_nocopy (request, &target_vfid_str);

  error = xfile_tracker_delete_target_file (thread_p, target_vfid_str);
  if (error != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  (void) or_pack_errcode (reply, error);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}
#endif


/*
 * stream_drop_session () - Take the stream session out of the slot and free it
 *   aborted(in): true when it did not finish, so whatever it holds is discarded first
 */
static void
stream_drop_session (THREAD_ENTRY *thread_p, session_state *held, stream_session *session, bool aborted)
{
  if (aborted)
    {
      /* the abort discards what the session had not flushed, and may set and
       * clear errors of its own; the error that ended the stream is the one
       * the reply has to carry */
      er_stack_push ();
      session->abort (thread_p);
      er_stack_pop ();
    }
  shmem_delete (SHMEM_ID_SESSION_TABLE, session);
  session_clear_stream_session (thread_p, held);
}

/*
 * stream_check_interrupt () - ER_INTERRUPTED if the client cancelled
 *
 * While an upload is open the CAS does not clear a cancel at the start of a request, so one that arrived between
 * two requests is still set here.
 */
static int
stream_check_interrupt (THREAD_ENTRY *thread_p)
{
  bool continue_checking = true;

  if (!logtb_is_interrupted (thread_p, true, &continue_checking))
    {
      return NO_ERROR;
    }

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
  return ER_INTERRUPTED;
}

/*
 * stream_receive () - Hand one chunk to the open session; a chunk it cannot consume, or a cancel, ends the stream
 */
static int
stream_receive (THREAD_ENTRY *thread_p, session_state *held, stream_session *session, const char *data, int data_len)
{
  int error_code = stream_check_interrupt (thread_p);

  if (error_code == NO_ERROR)
    {
      error_code = session->receive_chunk (thread_p, data, data_len);
    }
  if (error_code != NO_ERROR)
    {
      stream_drop_session (thread_p, held, session, true);
    }

  return error_code;
}

/*
 * stream_finish () - End the stream and produce what END returns
 *   count(out): the binding's count
 *
 * END, and the FINAL flag of a bundled INIT or SEND_DATA, all come here, so a
 * bundled request and separate ones are one path the consumer cannot tell apart.
 */
static int
stream_finish (THREAD_ENTRY *thread_p, session_state *held, stream_session *session, INT64 *count)
{
  stream_result result = { 0 };
  int error_code;

  *count = 0;

  /* an END that carries no chunk still ends a cancelled stream rather than finishing it */
  error_code = stream_check_interrupt (thread_p);
  if (error_code == NO_ERROR)
    {
      error_code = session->finish (thread_p, &result);	/* the binding may still have buffered work */
    }
  stream_drop_session (thread_p, held, session, error_code != NO_ERROR);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  *count = (INT64) result.count;
  return NO_ERROR;
}

/*
 * sstream_from_init () - Open a client->server byte-stream session
 *   request format: stream_kind (int), flags (int), config_len (int), config blob, first chunk (rest, may be empty)
 *   reply format: error_code (int), ends_unit_of_work (int), count (int64) -- with STREAM_FLAG_FINAL, END's count
 */
void
sstream_from_init (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  const int header_size = 3 * OR_INT_SIZE;
  char *ptr = request;
  int stream_kind = 0;
  int flags = 0;
  int config_len = 0;
  int error_code = NO_ERROR;
  INT64 count = 0;
  const stream_kind_desc *opened = NULL;
  stream_session *session = NULL;
  session_state *held = NULL;

  if (reqlen >= header_size)
    {
      ptr = or_unpack_int (ptr, &stream_kind);
      ptr = or_unpack_int (ptr, &flags);
      ptr = or_unpack_int (ptr, &config_len);
    }
  if (reqlen < header_size || config_len < 0 || config_len > reqlen - header_size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "truncated stream session request");
      error_code = ER_STREAM_INVALID_USE;
      goto send_reply;
    }
  if ((flags & ~STREAM_FLAG_FINAL) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "unknown stream request flags");
      error_code = ER_STREAM_INVALID_USE;
      goto send_reply;
    }

  /* before the factory runs: what it acquires for the transaction, deleting the session does not give back, and a
   * commit or rollback sent behind this request must find the open in progress */
  error_code = session_reserve_stream_slot (thread_p, &held);
  if (error_code != NO_ERROR)
    {
      goto send_reply;
    }

  /* from here on the kind's factory may put work into the transaction */
  opened = stream_kind_find (stream_kind);
  session = stream_session_create (thread_p, stream_kind, ptr, config_len, &error_code);
  if (session == NULL)
    {
      if (error_code == NO_ERROR)
	{
	  /* a factory lives outside the transport and cannot be checked at compile
	   * time; without this the client would read "opened" and start sending */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_SESSION_ERROR, 1, "stream session was not opened");
	  error_code = ER_STREAM_SESSION_ERROR;
	}
      goto send_reply;
    }

  error_code = session_set_stream_session (thread_p, held, session, stream_kind);
  if (error_code != NO_ERROR)
    {
      stream_drop_session (thread_p, held, session, true);
      goto send_reply;
    }

  if (reqlen - header_size - config_len > 0)
    {
      error_code = stream_receive (thread_p, held, session, ptr + config_len, reqlen - header_size - config_len);
    }
  if (error_code == NO_ERROR && (flags & STREAM_FLAG_FINAL))
    {
      error_code = stream_finish (thread_p, held, session, &count);
    }

send_reply:
  /* before the reply: the client's next request must find the slot free */
  session_unuse_stream_session (thread_p, held);

  /* On error, stage the error (code + message) so it travels with the reply;
   * the reply itself is always sent (the request/reply protocol requires it). */
  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  {
    /* The kind's answer rides back so the CAS knows, without naming the consumer,
     * whether this stream's END finishes a statement -- on a failure too, once the
     * factory has run, since it or a first chunk may have put work into the transaction. */
    OR_ALIGNED_BUF (2 * OR_INT_SIZE + OR_BIGINT_SIZE) a_reply;
    char *reply = OR_ALIGNED_BUF_START (a_reply);
    char *ptr_reply;

    ptr_reply = or_pack_int (reply, error_code);
    ptr_reply = or_pack_int (ptr_reply, (opened != NULL && opened->ends_unit_of_work) ? 1 : 0);
    ptr_reply = or_pack_int64 (ptr_reply, count);
    css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
  }
}

/*
 * stream_use_session () - Hold the connection's active stream session for this request, or NULL with the error set
 *
 * The request lets it go with session_unuse_stream_session () before it replies.
 */
static stream_session *
stream_use_session (THREAD_ENTRY *thread_p, int *kind, session_state **held, int *error_code)
{
  stream_session *session = NULL;

  *error_code = session_use_stream_session (thread_p, session, kind, held);
  if (*error_code == NO_ERROR && session == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_NOT_OPEN, 1, "no active stream session");
      *error_code = ER_STREAM_NOT_OPEN;
    }

  return session;
}

/*
 * sstream_send_data () - Hand one chunk of the byte stream to the open session
 *   request format: raw binary data
 *   reply format: error_code (int)
 */
void
sstream_send_data (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error_code = NO_ERROR;
  session_state *held = NULL;
  stream_session *session = stream_use_session (thread_p, NULL, &held, &error_code);

  if (session != NULL)
    {
      error_code = stream_receive (thread_p, held, session, request, reqlen);
    }

  /* before the reply: the client's next request must find the slot free */
  session_unuse_stream_session (thread_p, held);

  /* On error, stage the error (code + message) so it travels with the reply;
   * the reply itself is always sent (the request/reply protocol requires it). */
  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  or_pack_int (reply, error_code);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sstream_end () - End the stream and report the session's result
 *   request format: the last chunk (raw, may be empty) -- what a FINAL SEND_DATA carries on the driver wire
 *   reply format: error_code (int), padding (int), count (int64) -- rows for COPY and LOB DML; the binding
 *                 interprets it
 *
 * The last chunk rides here rather than as a flag on SEND_DATA so that every
 * other chunk still reaches the session as the request buffer itself.
 */
void
sstream_end (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error_code = NO_ERROR;
  int kind = -1;
  INT64 count = 0;
  session_state *held = NULL;
  stream_session *session = stream_use_session (thread_p, &kind, &held, &error_code);

  if (session != NULL)
    {
      if (reqlen > 0)
	{
	  error_code = stream_receive (thread_p, held, session, request, reqlen);
	}
      if (error_code == NO_ERROR)
	{
	  error_code = stream_finish (thread_p, held, session, &count);
	}
    }

  /* before the reply: the client's next request must find the slot free */
  session_unuse_stream_session (thread_p, held);

  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  {
    /* two ints ahead of the count, so or_pack_int64 () lands on its alignment */
    OR_ALIGNED_BUF (2 * OR_INT_SIZE + OR_BIGINT_SIZE) a_reply;
    char *reply = OR_ALIGNED_BUF_START (a_reply);
    char *ptr;

    ptr = or_pack_int (reply, error_code);
    ptr = or_pack_int (ptr, 0);
    ptr = or_pack_int64 (ptr, count);
    css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
  }
}

/*
 * sstream_abort () - Drop the open stream session at the client's request
 *   request format: (empty)
 *   reply format: error_code (int)
 *
 * The server already drops the session on a chunk it cannot consume. This is the
 * other direction: the consumer's client half failed -- its encoder threw, the
 * user cancelled -- and there is nothing left to send. Without it the session
 * would sit in the connection until the transaction ended, refusing the next
 * statement's open with "a stream session is already active".
 */
void
sstream_abort (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error_code = NO_ERROR;
  bool continue_checking = true;
  session_state *held = NULL;
  stream_session *session = stream_use_session (thread_p, NULL, &held, &error_code);

  if (session != NULL)
    {
      /* a cancel the CAS left for the stream is answered by this abort, which must not see it */
      (void) logtb_is_interrupted (thread_p, true, &continue_checking);
      stream_drop_session (thread_p, held, session, true);
    }

  /* before the reply: the client's next request must find the slot free */
  session_unuse_stream_session (thread_p, held);

  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  or_pack_int (reply, error_code);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * stream_send_read_reply () - The reply of READ_OPEN and READ, with the bytes as its data
 *   reply format: nread (int), error_code (int), flags (int) [, padding (int), handle (int64) for READ_OPEN]
 */
static void
stream_send_read_reply (THREAD_ENTRY *thread_p, unsigned int rid, int error_code, char *buf, int nread,
			int reply_flags, const INT64 *handle)
{
  OR_ALIGNED_BUF (4 * OR_INT_SIZE + OR_BIGINT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;

  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
      nread = 0;
    }

  /* net_client_request2 () reads the first int as the size of the data that follows */
  ptr = or_pack_int (reply, nread);
  ptr = or_pack_int (ptr, error_code);
  ptr = or_pack_int (ptr, reply_flags);
  if (handle != NULL)
    {
      ptr = or_pack_int (ptr, 0);
      ptr = or_pack_int64 (ptr, *handle);
    }

  auto deleter = [buf]() noexcept
  {
    if (buf != NULL)
      {
	shmem_heap_free (buf);
      }
  };
  /* css_send_reply_and_data_to_client () asserts !!buffer == !!buffer_size; the deleter frees buf either way */
  css_send_reply_and_data_to_client (thread_p->conn_entry, rid, reply, (int) (ptr - reply), nread > 0 ? buf : NULL,
				     nread, std::move (deleter));
}

/*
 * stream_read_buffer () - The buffer a read fills: the core's, bounded by STREAM_READ_MAX_CHUNK
 *   return: NULL when nothing is to be read, or on an allocation failure (with *error_code set)
 */
static char *
stream_read_buffer (int max, int *error_code)
{
  char *buf;

  if (max <= 0)
    {
      return NULL;
    }

  buf = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_COMM_BUF, (size_t) stream_read_bound (max));
  if (buf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) stream_read_bound (max));
      *error_code = ER_OUT_OF_VIRTUAL_MEMORY;
    }

  return buf;
}

/*
 * sstream_read_open () - Open a server->client byte stream, with its first piece in the same call
 *   request format: stream_kind (int), first_max (int), flags (int), config blob (rest)
 *   reply format: nread (int), error_code (int), flags (int), padding (int), handle (int64); data: the bytes
 */
void
sstream_read_open (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  const int header_size = 3 * OR_INT_SIZE;
  char *ptr = request;
  int stream_kind = 0;
  int first_max = 0;
  int flags = 0;
  int error_code = NO_ERROR;
  int nread = 0;
  int reply_flags = 0;
  INT64 handle = 0;
  char *buf = NULL;
  stream_handle_table *handles;

  if (reqlen < header_size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "truncated stream session request");
      stream_send_read_reply (thread_p, rid, ER_STREAM_INVALID_USE, NULL, 0, 0, &handle);
      return;
    }

  ptr = or_unpack_int (ptr, &stream_kind);
  ptr = or_unpack_int (ptr, &first_max);
  ptr = or_unpack_int (ptr, &flags);
  if ((flags & ~STREAM_FLAG_RELEASE_AT_EOF) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "unknown stream request flags");
      stream_send_read_reply (thread_p, rid, ER_STREAM_INVALID_USE, NULL, 0, 0, &handle);
      return;
    }

  error_code = session_get_stream_handles (thread_p, true, &handles);
  if (error_code == NO_ERROR)
    {
      /* Before the factory runs: a transaction's first snapshot holds vacuum back until the transaction ends, so
       * what the source can see now stays for as long as its handle can live. */
      (void) logtb_get_mvcc_snapshot (thread_p);

      buf = stream_read_buffer (first_max, &error_code);
      if (error_code == NO_ERROR)
	{
	  error_code = stream_download_open (thread_p, *handles, stream_kind, ptr, reqlen - header_size,
					     LOG_FIND_THREAD_TRAN_INDEX (thread_p), logtb_find_current_tranid (thread_p),
					     session_stream_client_id (thread_p), first_max, flags, buf, &nread, &reply_flags,
					     &handle);
	}
    }

  stream_send_read_reply (thread_p, rid, error_code, buf, nread, reply_flags, &handle);
}

/*
 * sstream_read () - Read the next piece of an open download
 *   request format: handle (int64), max (int), flags (int)
 *   reply format: nread (int), error_code (int), flags (int); data: the bytes
 */
void
sstream_read (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  char *ptr = request;
  INT64 handle = 0;
  int max = 0;
  int flags = 0;
  int error_code = NO_ERROR;
  int nread = 0;
  int reply_flags = 0;
  char *buf = NULL;
  stream_handle_table *handles;

  if (reqlen < OR_BIGINT_SIZE + 2 * OR_INT_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "truncated stream session request");
      stream_send_read_reply (thread_p, rid, ER_STREAM_INVALID_USE, NULL, 0, 0, NULL);
      return;
    }

  ptr = or_unpack_int64 (ptr, &handle);
  ptr = or_unpack_int (ptr, &max);
  ptr = or_unpack_int (ptr, &flags);
  if ((flags & ~STREAM_FLAG_RELEASE_AT_EOF) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "unknown stream request flags");
      stream_send_read_reply (thread_p, rid, ER_STREAM_INVALID_USE, NULL, 0, 0, NULL);
      return;
    }

  error_code = session_get_stream_handles (thread_p, false, &handles);
  if (error_code == NO_ERROR && handles == NULL)
    {
      /* the session never opened a download */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_NOT_OPEN, 1, "unknown stream handle");
      error_code = ER_STREAM_NOT_OPEN;
    }
  else if (error_code == NO_ERROR)
    {
      buf = stream_read_buffer (max, &error_code);
      if (error_code == NO_ERROR)
	{
	  error_code = stream_download_read (thread_p, *handles, handle, LOG_FIND_THREAD_TRAN_INDEX (thread_p),
					     logtb_find_current_tranid (thread_p), max, flags, buf, &nread, &reply_flags);
	}
    }

  stream_send_read_reply (thread_p, rid, error_code, buf, nread, reply_flags, NULL);
}

/*
 * sstream_release () - Release a download handle the client held
 *   request format: handle (int64)
 *   reply format: error_code (int)
 *
 * A handle the session no longer has is released already -- a purge may have
 * run first -- so that is not an error, nor is one of another transaction.
 */
void
sstream_release (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  INT64 handle = 0;
  int error_code = NO_ERROR;
  stream_handle_table *handles;

  if (reqlen < OR_BIGINT_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "truncated stream session request");
      error_code = ER_STREAM_INVALID_USE;
    }
  else
    {
      (void) or_unpack_int64 (request, &handle);

      /* no table: the session never downloaded, and a handle that does not resolve is no error */
      error_code = session_get_stream_handles (thread_p, false, &handles);
      if (handles != NULL)
	{
	  handles->release (thread_p, handle, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
	}
    }

  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  OR_ALIGNED_BUF (OR_INT_SIZE) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  or_pack_int (reply, error_code);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
}

/*
 * sinternal_lob_dml_end () - sstream_end () for STREAM_KIND_INTERNAL_LOB_DML, whose END runs the statement
 *   request format: the last chunk (raw, may be empty)
 *   reply format: END_CALLBACK (int), error_code (int), count (int64) -- the statement's row count
 *
 * The statement may call a stored procedure that calls back to the client (METHOD_CALL) before this reply, so the
 * reply leads with END_CALLBACK as an execute's does. The slot is held as sstream_end () holds it.
 */
void
sinternal_lob_dml_end (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  int error_code = NO_ERROR;
  int kind = -1;
  INT64 count = 0;
  session_state *held = NULL;
  stream_session *session = stream_use_session (thread_p, &kind, &held, &error_code);

  if (session != NULL && kind != STREAM_KIND_INTERNAL_LOB_DML)
    {
      /* any other kind ends with sstream_end (); its session stays open */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "not a LOB DML stream session");
      error_code = ER_STREAM_INVALID_USE;
    }
  else if (session != NULL)
    {
      if (reqlen > 0)
	{
	  error_code = stream_receive (thread_p, held, session, request, reqlen);
	}
      if (error_code == NO_ERROR)
	{
	  error_code = stream_finish (thread_p, held, session, &count);
	}
    }

  /* before the reply: the client's next request must find the slot free */
  session_unuse_stream_session (thread_p, held);

  if (error_code != NO_ERROR)
    {
      (void) return_error_to_client (thread_p, rid);
    }

  {
    OR_ALIGNED_BUF (2 * OR_INT_SIZE + OR_BIGINT_SIZE) a_reply;
    char *reply = OR_ALIGNED_BUF_START (a_reply);
    char *ptr;

    ptr = or_pack_int (reply, (int) END_CALLBACK);
    ptr = or_pack_int (ptr, error_code);
    ptr = or_pack_int64 (ptr, count);
    css_send_data_to_client (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply));
  }
}
