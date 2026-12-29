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
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>

#include "filesys.hpp"
#include "filesys_temp.hpp"
#include "porting.h"
#include "porting_inline.hpp"
#include "perf_monitor.h"
#include "memory_alloc.h"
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
#include "utility.h"
#include "pl_struct_compile.hpp"
#include "pl_compile_handler.hpp"
#include "pl_session.hpp"
#include "pl_executor.hpp"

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

/* This file is only included in the server.  So set the on_server flag on.
 * Per thread: a thread hosting the in-process client half sets it to 0 and lets enter_server/exit_server toggle it,
 * as SA does. */
thread_local unsigned int db_on_server = 1;


static bool need_to_abort_tran (THREAD_ENTRY *thread_p, int *errid);
static TRAN_STATE return_error_to_client_internal (THREAD_ENTRY *thread_p, unsigned int rid, bool aborted);
static int er_log_slow_query (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int time,
			      UINT64 *diff_stats, char *queryinfo_string);
static int trace_log_slow_query (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int bind_count, const DB_VALUE *binds,
				 int time, UINT64 *diff_stats, char *queryinfo_string, int trace_level);
static void event_log_many_ioreads (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int bind_count,
				    const DB_VALUE *binds, int time, UINT64 *diff_stats);
static void event_log_extend_pages (THREAD_ENTRY *thread_p, EXECUTION_INFO *info);
static void set_tdes_query_exec_info (int tran_index, char *sql_user_text);
static char *cdc_flashback_unpack_bounded_string (char *ptr, char *request, int reqlen, char **out_string);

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
 * abort_tran_on_error - before a failed request's error reaches its caller, roll back the transaction the request
 *                       left to be aborted and clear its abort reason
 *
 * return: the transaction state after the rollback, or tran_state when nothing was rolled back
 *
 *   thread_p(in): thread entry
 *   tran_state(in): the transaction state to return when nothing is rolled back
 *   errid(out): the latest error code
 *   aborted(in): the request ended the transaction as an abort: one more would end the next transaction
 */
TRAN_STATE
abort_tran_on_error (THREAD_ENTRY *thread_p, TRAN_STATE tran_state, int *errid, bool aborted)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

  /*
   * ER_LK_UNILATERALLY_ABORTED may have occurred due to deadlock.
   * If it happened, do server-side rollback of the transaction.
   * If ER_DB_NO_MODIFICATIONS error is occurred in server-side,
   * it means that the user tried to update the database
   * when the server was disabled to modify. (aka standby mode)
   */
  if (need_to_abort_tran (thread_p, errid) == true && !aborted)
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

  if (tdes != NULL)
    {
      tdes->tran_abort_reason = TRAN_NORMAL;
    }

  return tran_state;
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
  tran_state = abort_tran_on_error (thread_p, tran_state, &errid, aborted);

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

  return tran_state;
}

/*
 * server_ping_with_handshake - the first request of a client of the request protocol, which no client of this
 *				release sends: the client is refused as one of an earlier release
 *
 * return: CSS_UNPLANNED_SHUTDOWN
 *
 *   rid(in): request id
 *   request(in): the client's release string first
 *   reqlen(in):
 */
int
server_ping_with_handshake (THREAD_ENTRY *thread_p, unsigned int rid, char *request, int reqlen)
{
  OR_ALIGNED_BUF (REL_MAX_RELEASE_LENGTH + (OR_INT_SIZE * 3) + CUB_MAXHOSTNAMELEN) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr, *client_release = NULL;
  const char *server_release = rel_release_string ();
  int reply_size, strlen1, strlen2;

  /* the release string, when the request holds all of it */
  if (reqlen > OR_INT_SIZE && OR_GET_INT (request) > 0 && OR_GET_INT (request) <= reqlen - OR_INT_SIZE
      && request[OR_INT_SIZE + OR_GET_INT (request) - 1] == '\0')
    {
      (void) or_unpack_string_nocopy (request, &client_release);
    }

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DIFFERENT_RELEASE, 2, server_release,
	  client_release != NULL ? client_release : "");
  (void) return_error_to_client (thread_p, rid);

  /* the client reads the error after the reply, in the reply's form of the earlier releases */
  reply_size = (or_packed_string_length (server_release, &strlen1) + (OR_INT_SIZE * 3)
		+ or_packed_string_length (boot_Host_name, &strlen2));
  ptr = or_pack_string_with_length (reply, (char *) server_release, strlen1);
  ptr = or_pack_string (ptr, NULL);
  ptr = or_pack_int (ptr, 0);
  ptr = or_pack_int (ptr, rel_bit_platform ());
  ptr = or_pack_string_with_length (ptr, boot_Host_name, strlen2);
  css_send_data_to_client (thread_p->conn_entry, rid, reply, reply_size);

  return CSS_UNPLANNED_SHUTDOWN;
}

#if defined(ENABLE_UNUSED_FUNCTION)
#endif /* ENABLE_UNUSED_FUNCTION */
/*
 * xlog_supplement_statement - append the supplemental log record of a DDL statement
 *
 * return: error code
 */
int
xlog_supplement_statement (THREAD_ENTRY *thread_p, int ddl_type, int obj_type, const OID *classoid, const OID *oid,
			   const char *stmt_text)
{
  char *ptr, *start_ptr;
  char *supplemental_data;
  int data_len;
  LOG_TDES *tdes;

  /* CAS and Server are able to have different parameter value, when broker restarted with changed parameter value */
  if (prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG) == 1)
    {
      /* ddl_type | obj_type | class OID | OID | stmt_text len | stmt_text */
      data_len =
	      OR_INT_SIZE + OR_INT_SIZE + OR_OID_SIZE + OR_OID_SIZE + OR_INT_SIZE + or_packed_string_length (stmt_text, NULL);

      supplemental_data = (char *) malloc (data_len + MAX_ALIGNMENT);
      if (supplemental_data == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      ptr = start_ptr = supplemental_data;

      ptr = or_pack_int (ptr, ddl_type);
      ptr = or_pack_int (ptr, obj_type);
      ptr = or_pack_oid (ptr, classoid);
      ptr = or_pack_oid (ptr, oid);
      ptr = or_pack_int (ptr, strlen (stmt_text));
      ptr = or_pack_string (ptr, stmt_text);

      data_len = ptr - start_ptr;

      int error = log_prior_reserve_record (thread_p, data_len);
      if (error != NO_ERROR)
	{
	  free_and_init (supplemental_data);
	  return error;
	}

      tdes = LOG_FIND_CURRENT_TDES (thread_p);

      if (!tdes->has_supplemental_log)
	{
	  log_append_supplemental_info (thread_p, LOG_SUPPLEMENT_TRAN_USER, strlen (tdes->client.get_db_user ()),
					tdes->client.get_db_user ());
	  tdes->has_supplemental_log = true;
	}

      log_append_supplemental_info (thread_p, LOG_SUPPLEMENT_DDL, data_len, (void *) supplemental_data);

      free_and_init (supplemental_data);
    }

  return NO_ERROR;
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
xqst_log_stats_progress (THREAD_ENTRY *thread_p, const OID *classoid, int phase, int state, int seq, int total,
			 int class_ms, int elapsed_ms, int error)
{
  char *class_name = NULL;
  FILE *log_fp;
  int indent = 2;

  /* keep whatever the logging sets (e.g. the event log file cannot be reopened) away from the caller */
  er_stack_push ();

  if (heap_get_class_name (thread_p, classoid, &class_name) != NO_ERROR)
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
      free_and_init (class_name);
    }

  er_stack_pop ();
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
      free_and_init (sql_id);
    }
}

/*
 * net_exec_log_end () - Write the slow query trace, many ioreads and volume extension logs of the execution
 *			 net_exec_log_start () started
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 *   queryinfo_string(out): the slow query text for the client, if one was logged; the caller frees it
 */
int
net_exec_log_end (THREAD_ENTRY *thread_p, NET_EXEC_LOG *exec_log, EXECUTION_INFO *info, int bind_count,
		  const DB_VALUE *binds, char **queryinfo_string, int *queryinfo_string_length)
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
	  free_and_init (current_stats);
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
	  *queryinfo_string = (char *) malloc (QUERY_INFO_BUF_SIZE);
	  *queryinfo_string_length =
		  trace_log_slow_query (thread_p, info, bind_count, binds, response_time, diff_stats, *queryinfo_string,
					exec_log->trace_level);
	}

      if (exec_log->trace_ioreads > 0
	  && diff_stats[pstat_Metadata[PSTAT_PB_NUM_IOREADS].start_offset] >= (UINT64) exec_log->trace_ioreads)
	{
	  event_log_many_ioreads (thread_p, info, bind_count, binds, response_time, diff_stats);
	}

      perfmon_stop_watch (thread_p);
      free_and_init (current_stats);
      free_and_init (diff_stats);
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
      free_and_init (exec_log->base_stats);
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
trace_log_slow_query (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int bind_count, const DB_VALUE *binds, int time,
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
      trace_log_bind_values (thread_p, log_fp, bind_count, binds);
    }

  fprintf (log_fp, "%*ctime: %dmsec\n", indent, ' ', time);
  fprintf (log_fp, "\n\n%s%s%s\n", queryinfo_string, stat_buf, line);

  trace_log_end (thread_p);

  if (sql_id != NULL)
    {
      free (sql_id);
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
event_log_many_ioreads (THREAD_ENTRY *thread_p, EXECUTION_INFO *info, int bind_count, const DB_VALUE *binds, int time,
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
      trace_log_bind_values (thread_p, log_fp, bind_count, binds);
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
 * sqmgr_execute_query_inprocess - xqmgr_execute_query with what sqmgr_execute_query does around it for the
 *                                 error log and the client: the query execution error notification, the slow
 *                                 query and many-ioreads traces, the page extension event
 *
 * return: the list id of xqmgr_execute_query
 *
 *   query_info(out): the slow query text sqmgr_execute_query sends with its reply, malloc'ed; NULL when none
 *   query_info_length(out):
 *
 * NOTE: for a driver session, whose client half calls the server half without the request handler.
 */
QFILE_LIST_ID *
sqmgr_execute_query_inprocess (THREAD_ENTRY *thread_p, const XASL_ID *xasl_id, QUERY_ID *query_id,
			       int dbval_count, DB_VALUE *dbvals, QUERY_FLAG *flag, CACHE_TIME *client_cache_time,
			       CACHE_TIME *server_cache_time, int query_timeout, char **query_info,
			       int *query_info_length)
{
  const int trace_level = prm_get_integer_value (PRM_ID_SQL_TRACE_EXECUTION_PLAN);
  const int trace_slow_msec = prm_get_integer_value (PRM_ID_SQL_TRACE_SLOW_MSECS);
  const int trace_ioreads = prm_get_integer_value (PRM_ID_SQL_TRACE_IOREADS);
  const bool collect = trace_slow_msec >= 0 || trace_ioreads > 0;
  const bool was_watching = collect && perfmon_server_is_stats_on (thread_p);
  const bool was_tracing_slow = thread_p->event_stats.trace_slow_query;
  const int initial_extend_pages = thread_p->event_stats.extend_pages;
  const struct timeval initial_extend_time = thread_p->event_stats.extend_time;
  UINT64 *base_stats = NULL, *current_stats = NULL, *diff_stats = NULL;
  char *trace_text = NULL;
  XASL_CACHE_ENTRY *cache_entry = NULL;
  QFILE_LIST_ID *list_id = NULL;
  EXECUTION_INFO info = { NULL, NULL, NULL };
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed;
  bool started_watch = false;
  int execution_error;

  *query_info = NULL;
  *query_info_length = 0;
  if (collect)
    {
      base_stats = perfmon_allocate_values ();
      current_stats = perfmon_allocate_values ();
      diff_stats = perfmon_allocate_values ();
      if (trace_slow_msec >= 0)
	{
	  trace_text = (char *) malloc (QUERY_INFO_BUF_SIZE);
	}
      if (base_stats == NULL || current_stats == NULL || diff_stats == NULL
	  || (trace_slow_msec >= 0 && trace_text == NULL))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) QUERY_INFO_BUF_SIZE);
	  *query_id = NULL_QUERY_ID;
	  goto cleanup;
	}

      perfmon_start_watch (thread_p);
      started_watch = true;
      if (trace_level != TRACE_LOG_LEVEL_OFF)
	{
	  xperfmon_server_copy_stats (thread_p, base_stats, false);
	}
      else
	{
	  xperfmon_server_copy_stats_for_trace (thread_p, base_stats);
	}
      thread_p->event_stats.trace_slow_query = was_tracing_slow || trace_slow_msec >= 0;
      tsc_getticks (&start_tick);
    }

  list_id = xqmgr_execute_query (thread_p, xasl_id, query_id, dbval_count, dbvals, flag, client_cache_time,
				 server_cache_time, query_timeout, &cache_entry);
  execution_error = er_errid ();
  if (cache_entry != NULL)
    {
      info = cache_entry->sql_info;
    }

  if (execution_error != NO_ERROR || collect || thread_p->event_stats.extend_pages > initial_extend_pages)
    {
      /* Diagnostic allocation/I/O must not replace the query's actual error. */
      er_stack_push ();
      if (list_id == NULL && execution_error != NO_ERROR
	  && execution_error != ER_QPROC_XASLNODE_RECOMPILE_REQUESTED)
	{
	  char *sql_id = NULL;
	  if (info.sql_hash_text != NULL)
	    {
	      (void) qmgr_get_sql_id (thread_p, &sql_id, info.sql_hash_text, strlen (info.sql_hash_text));
	    }
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_QUERY_EXECUTION_ERROR, 3, execution_error,
		  sql_id != NULL ? sql_id : "(UNKNOWN SQL_ID)",
		  info.sql_user_text != NULL ? info.sql_user_text : "(UNKNOWN USER_TEXT)");
	  free_and_init (sql_id);
	}

      if (collect && cache_entry != NULL)
	{
	  tsc_getticks (&end_tick);
	  tsc_elapsed_time_usec (&elapsed, end_tick, start_tick);
	  int response_time = elapsed.tv_sec * 1000 + elapsed.tv_usec / 1000;
	  if (trace_level != TRACE_LOG_LEVEL_OFF)
	    {
	      bool detailed = trace_level == TRACE_LOG_LEVEL_DETAIL && trace_slow_msec >= 0
			      && response_time >= trace_slow_msec;
	      xperfmon_server_copy_stats (thread_p, current_stats, detailed);
	      perfmon_calc_diff_stats (diff_stats, current_stats, base_stats, detailed);
	    }
	  else
	    {
	      xperfmon_server_copy_stats_for_trace (thread_p, current_stats);
	      perfmon_calc_diff_stats_for_trace (diff_stats, current_stats, base_stats);
	    }
	  if (trace_slow_msec >= 0 && response_time >= trace_slow_msec)
	    {
	      *query_info_length = trace_log_slow_query (thread_p, &info, dbval_count, dbvals, response_time,
				   diff_stats, trace_text, trace_level);
	      if (*query_info_length > 0)
		{
		  *query_info = trace_text;
		  trace_text = NULL;
		}
	    }
	  if (trace_ioreads > 0
	      && diff_stats[pstat_Metadata[PSTAT_PB_NUM_IOREADS].start_offset] >= (UINT64) trace_ioreads)
	    {
	      event_log_many_ioreads (thread_p, &info, dbval_count, dbvals, response_time, diff_stats);
	    }
	}

      if (thread_p->event_stats.extend_pages > initial_extend_pages)
	{
	  /* A driver thread lives across requests and can nest PL callbacks.
	   * Log this query's delta while preserving the enclosing totals. */
	  EVENT_STAT totals = thread_p->event_stats;
	  thread_p->event_stats.extend_pages -= initial_extend_pages;
	  thread_p->event_stats.extend_time.tv_sec = totals.extend_time.tv_sec - initial_extend_time.tv_sec;
	  thread_p->event_stats.extend_time.tv_usec = totals.extend_time.tv_usec - initial_extend_time.tv_usec;
	  if (thread_p->event_stats.extend_time.tv_usec < 0)
	    {
	      thread_p->event_stats.extend_time.tv_sec--;
	      thread_p->event_stats.extend_time.tv_usec += 1000000;
	    }
	  event_log_extend_pages (thread_p, &info);
	  thread_p->event_stats = totals;
	}
      er_stack_pop ();
    }

cleanup:
  if (cache_entry != NULL)
    {
      xcache_unfix (thread_p, cache_entry);
    }
  if (started_watch && !was_watching)
    {
      perfmon_stop_watch (thread_p);
    }
  thread_p->event_stats.trace_slow_query = was_tracing_slow;
  free_and_init (base_stats);
  free_and_init (current_stats);
  free_and_init (diff_stats);
  free_and_init (trace_text);
  return list_id;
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
      free_and_init (*area);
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

  if (util_server_stdout () != NULL)
    {
      /* a thin command tool's utility: its session prints for the tool */
      fputs (print_str, util_server_stdout ());
      return NO_ERROR;
    }

  rid = css_get_comm_request_id (thread_p);
  data_len = or_packed_string_length (print_str, &print_len);

  ptr = or_pack_int (reply, (int) CONSOLE_OUTPUT);
  ptr = or_pack_int (ptr, NO_ERROR);
  ptr = or_pack_int (ptr, data_len);

  databuf = (char *) malloc (data_len);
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
	free (buffer);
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

  databuf = (char *) malloc (prompt_length);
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
	free (buffer);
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

/* the socket of the session whose thread serves a peer's log receiver (xlog_serve_log_pages); -1 on any other
 * thread, whose log writer client is on its connection entry */
static thread_local int xlog_Session_fd = -1;

static bool
xlog_session_write (const char *buf, int size)
{
  while (size > 0)
    {
      ssize_t n = send (xlog_Session_fd, buf, size, MSG_NOSIGNAL);

      if (n < 0 && errno == EINTR)
	{
	  continue;
	}
      if (n <= 0)
	{
	  return false;
	}
      buf += n;
      size -= (int) n;
    }
  return true;
}

/*
 * xlog_session_read () - read the receiver's next page request from the session's socket
 *   return: NO_ERROR, ER_NET_DATA_RECEIVE_TIMEDOUT, ER_FAILED (the receiver is gone, or an interrupt)
 *   timeout(in): seconds, negative for no limit
 */
static int
xlog_session_read (THREAD_ENTRY *thread_p, char *buf, int size, int timeout)
{
  bool continue_checking = true;
  int waited = 0;

  while (size > 0)
    {
      struct pollfd pfd = { xlog_Session_fd, POLLIN, 0 };
      int n = poll (&pfd, 1, 1000);

      if (n == 0 || (n < 0 && errno == EINTR))
	{
	  if (logtb_is_interrupted (thread_p, false, &continue_checking))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	      return ER_FAILED;
	    }
	  if (n == 0 && timeout >= 0 && ++waited >= timeout)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATA_RECEIVE_TIMEDOUT, 0);
	      return ER_NET_DATA_RECEIVE_TIMEDOUT;
	    }
	  continue;
	}
      ssize_t got = n < 0 ? -1 : recv (xlog_Session_fd, buf, size, 0);
      if (got < 0 && errno == EINTR)
	{
	  continue;
	}
      if (got <= 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	  return ER_FAILED;
	}
      buf += got;
      size -= (int) got;
    }
  return NO_ERROR;
}

/*
 * xlog_serve_log_pages () - a session's thread serves the log receiver on its socket until the exchange ends
 *   return: the error the exchange ended with
 *   fd(in): the session's socket
 *
 * What slogwr_get_log_pages () does for a log writer client on a connection entry.
 */
int
xlog_serve_log_pages (THREAD_ENTRY *thread_p, int fd, LOG_PAGEID first_pageid, LOGWR_MODE mode)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);
  char *ptr;
  int error;

  xlog_Session_fd = fd;
  error = xlogwr_get_log_pages (thread_p, first_pageid, mode);
  if (error != ER_NET_DATA_RECEIVE_TIMEDOUT)
    {
      ptr = or_pack_int (reply, (int) END_CALLBACK);
      ptr = or_pack_int (ptr, error);
      (void) xlog_session_write (reply, OR_ALIGNED_BUF_SIZE (a_reply));
    }
  xlog_Session_fd = -1;

  return error;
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

  if (xlog_Session_fd >= 0)
    {
      ptr = or_pack_int (reply, (int) GET_NEXT_LOG_PAGES);
      ptr = or_pack_int (ptr, (int) area_size);
      return (xlog_session_write (reply, OR_ALIGNED_BUF_SIZE (a_reply))
	      && xlog_session_write (logpg_area, area_size)) ? NO_ERROR : ER_FAILED;
    }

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
  OR_ALIGNED_BUF (OR_INT64_SIZE + OR_INT_SIZE * 2) a_request;

  if (xlog_Session_fd >= 0)
    {
      reply = OR_ALIGNED_BUF_START (a_request);
      error = xlog_session_read (thread_p, reply, OR_ALIGNED_BUF_SIZE (a_request), timeout);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  else
    {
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
    }

  assert (reply != NULL);
  ptr = or_unpack_int64 (reply, &first_pageid);
  ptr = or_unpack_int (ptr, &mode);
  ptr = or_unpack_int (ptr, &remote_error);
  if (xlog_Session_fd < 0)
    {
      thread_p->release_packet (reply);
    }

  *fpageid_ptr = first_pageid;
  *mode_ptr = (LOGWR_MODE) mode;

  er_log_debug (ARG_FILE_LINE, "xlog_get_page_request_with_reply, " "fpageid(%lld), mode(%s)\n", (long long) first_pageid,
		mode == LOGWR_MODE_SYNC ? "sync" : (mode == LOGWR_MODE_ASYNC ? "async" : "semisync"));
  return (remote_error != NO_ERROR) ? remote_error : error;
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
#endif /* ENABLE_UNUSED_FUNCTION */

#if 0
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
 * xcdc_start_session () - take the server's CDC session for the calling fold session and set its extraction
 *   return: the error code the client gets
 *   request(in): db user | max_log_item | extraction_timeout | all_in_cond | users | classes
 *   reply(out): CDC_REPLY_SIZE_MAX aligned bytes; *reply_size_p is set
 *
 * The caller (the CDC request of a fold session, cas_csql.cpp) has checked the session's user is in the DBA group.
 * A START takes the session over from any earlier owner, live or gone, so that a restarted client can reconnect; it
 * does nothing to the earlier owner's connection: that session ends itself at its next CDC request, or before the
 * reply of the one it is serving (docs/tla/CBRD-27430-cdc).
 */
int
xcdc_start_session (THREAD_ENTRY *thread_p, char *request, int reqlen, char *reply, int *reply_size_p)
{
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

  /* the db user still leads the request; the session's own login is the identity that counts */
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

  /* nothing below may affect another session's state until the request is fully validated */

  CDC_FLASHBACK_CHECK_REQ_REMAINING (ptr, request, reqlen, 4 * OR_INT_SIZE);

  ptr = or_unpack_int (ptr, &max_log_item);
  ptr = or_unpack_int (ptr, &extraction_timeout);
  ptr = or_unpack_int (ptr, &all_in_cond);
  ptr = or_unpack_int (ptr, &num_extraction_user);

  /* each user needs at least a length prefix */
  CDC_FLASHBACK_CHECK_REQ_COUNT (num_extraction_user, ptr, request, reqlen, OR_INT_SIZE);

  if (num_extraction_user > 0)
    {
      /* calloc: the error path frees every slot up to num_extraction_user, a failed strdup () included */
      extraction_user = (char **) calloc (num_extraction_user, sizeof (char *));
      if (extraction_user == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (char *) * num_extraction_user);
	  error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto error;
	}

      for (int i = 0; i < num_extraction_user; i++)
	{
	  ptr = cdc_flashback_unpack_bounded_string (ptr, request, reqlen, &dummy_user);
	  if (ptr == NULL || dummy_user == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, 0, -1);
	      error_code = ER_NET_DATASIZE_MISMATCH;
	      goto error;
	    }

	  extraction_user[i] = strdup (dummy_user);
	  if (extraction_user[i] == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, strlen (dummy_user));
	      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	      goto error;
	    }
	}
    }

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
      /* or_unpack_int64 () aligns the pointer before it reads: measure from the aligned position */
      char *aligned_ptr = PTR_ALIGN (ptr, MAX_ALIGNMENT);

      if ((INT64) num_extraction_class > (INT64) (reqlen - (int) (aligned_ptr - request)) / OR_BIGINT_SIZE)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2,
		  (int) ((reqlen - (int) (aligned_ptr - request)) / OR_BIGINT_SIZE), num_extraction_class);
	  error_code = ER_NET_DATASIZE_MISMATCH;
	  goto error;
	}

      extraction_classoids = (UINT64 *) malloc (sizeof (UINT64) * num_extraction_class);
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

  /* Fully validated: take the session over. The producer is paused before cdc_set_configuration (), which frees the
   * extraction filter the producer reads (cdc_is_filtered_user (), cdc_is_filtered_class ()). An earlier owner, even
   * this session's own earlier START or one whose client went away without END_SESSION, leaves a configuration and a
   * resume position that are replaced here. */
  cdc_session_lock ();
  (void) log_extract_owner_claim (&cdc_Session_owner, thread_p, true, &prev_fd, &prev_client_id);
  session_claimed = true;

  if (prev_client_id != -1)
    {
      cdc_log ("%s : the CDC session of client %d is taken over by client %d", __func__, prev_client_id,
	       thread_p->conn_entry->client_id);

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

  *reply_size_p = (int) (or_pack_int (reply, error_code) - reply);
  return error_code;

error:

  if (session_claimed)
    {
      /* taken but not set up: leave it ownerless rather than owned by a session told it failed */
      (void) log_extract_owner_release (&cdc_Session_owner, thread_p);
      cdc_session_unlock ();
    }

  if (extraction_user != NULL)
    {
      for (int i = 0; i < num_extraction_user; i++)
	{
	  if (extraction_user[i] != NULL)
	    {
	      free_and_init (extraction_user[i]);
	    }
	}

      free_and_init (extraction_user);
    }

  if (extraction_classoids != NULL)
    {
      free_and_init (extraction_classoids);
    }

  *reply_size_p = (int) (or_pack_int (reply, error_code) - reply);
  return error_code;
}

/*
 * xcdc_find_lsa () - the log position of a time, where the session's extraction starts
 *   return: the error code the client gets; ER_AU_DBA_ONLY when the session does not own CDC
 *   request(in): time
 *   reply(out): code | start lsa | the time found
 */
int
xcdc_find_lsa (THREAD_ENTRY *thread_p, char *request, int reqlen, char *reply, int *reply_size_p)
{
  char *ptr;
  LOG_LSA start_lsa;
  time_t input_time;
  int error_code;

  if (!log_extract_owner_is_owner (&cdc_Session_owner, thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
      error_code = ER_AU_DBA_ONLY;
      goto error;
    }

  if (request == NULL || reqlen < OR_INT64_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, OR_INT64_SIZE, reqlen);
      error_code = ER_NET_DATASIZE_MISMATCH;
      goto error;
    }

  ptr = or_unpack_int64 (request, &input_time);

  cdc_log ("%s : input time (%lld)", __func__, (long long) input_time);

  error_code = cdc_find_lsa (thread_p, &input_time, &start_lsa);
  if (error_code != NO_ERROR && error_code != ER_CDC_ADJUSTED_LSA)
    {
      goto error;
    }

  /* the search may take long: the session may have gone to another client meanwhile */
  if (!cdc_session_lock_as_owner (thread_p))
    {
      error_code = ER_AU_DBA_ONLY;
      goto error;
    }

  if (cdc_Gl.producer.state != CDC_PRODUCER_STATE_WAIT)
    {
      cdc_pause_producer ();
    }

  cdc_set_extraction_lsa (&start_lsa, false);

  /* The client is about to be told to resume from here, so the volume holding that position is kept from now on:
   * waiting for the first bundle leaves a window in which archive removal could run. */
  cdc_update_arv_num_to_keep (thread_p, &start_lsa);

  cdc_reinitialize_queue (&start_lsa);

  cdc_wakeup_producer ();
  cdc_session_unlock ();

  ptr = or_pack_int (reply, error_code);
  ptr = or_pack_log_lsa (ptr, &start_lsa);
  ptr = or_pack_int64 (ptr, input_time);
  *reply_size_p = (int) (ptr - reply);

  cdc_log ("%s : reply contains start lsa (%lld|%d), output time (%lld)", __func__, LSA_AS_ARGS (&start_lsa),
	   (long long) input_time);

  return error_code;

error:

  *reply_size_p = (int) (or_pack_int (reply, error_code) - reply);
  return error_code;
}

/*
 * xcdc_get_loginfo_metadata () - make the next bundle of log items from a position the server handed out
 *   return: the error code the client gets; ER_AU_DBA_ONLY when the session does not own CDC
 *   request(in): start lsa
 *   reply(out): code | next lsa | number of items | total length
 *
 * Waits for the producer up to the session's extraction timeout.
 */
int
xcdc_get_loginfo_metadata (THREAD_ENTRY *thread_p, char *request, int reqlen, char *reply, int *reply_size_p)
{
  char *ptr;
  LOG_LSA start_lsa;
  LOG_LSA next_lsa;

  int total_length;
  int error_code = NO_ERROR;
  int num_log_info;
  LOG_EXTRACT_LSA_MATCH lsa_match;
  bool session_locked = false;

  if (!log_extract_owner_is_owner (&cdc_Session_owner, thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
      error_code = ER_AU_DBA_ONLY;
      goto error;
    }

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
      /* the server restarted while CDC ran, and the client extracts at once without asking for a position */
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

      /* the same window as in xcdc_find_lsa (): record the volume before the first bundle is attempted */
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
      /* sent again: a client that lost the last reply asks for the same bundle */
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
  *reply_size_p = (int) (ptr - reply);

  cdc_log ("%s : reply contains next lsa (%lld|%d), num log info (%d), total length (%d)", __func__,
	   LSA_AS_ARGS (&next_lsa), num_log_info, total_length);

  return error_code;

error:

  if (session_locked)
    {
      cdc_session_unlock ();
    }

  *reply_size_p = (int) (or_pack_int (reply, error_code) - reply);
  return error_code;
}

/*
 * xcdc_get_loginfo () - the bundle xcdc_get_loginfo_metadata () made
 *   return: NO_ERROR, or ER_AU_DBA_ONLY when the session does not own CDC
 *   loginfo_p(out): the bundle, borrowed from the consumer until its next request
 */
int
xcdc_get_loginfo (THREAD_ENTRY *thread_p, const char **loginfo_p, int *loginfo_size_p)
{
  if (!log_extract_owner_is_owner (&cdc_Session_owner, thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
      return ER_AU_DBA_ONLY;
    }

  cdc_log ("%s : size of log info is %d", __func__, cdc_Gl.consumer.log_info_size);

  *loginfo_p = cdc_Gl.consumer.log_info;
  *loginfo_size_p = cdc_Gl.consumer.log_info_size;
  return NO_ERROR;
}

/*
 * xcdc_end_session () - give the CDC session up and free what it kept
 *   return: the error code the client gets; ER_AU_DBA_ONLY when the session does not own CDC
 */
int
xcdc_end_session (THREAD_ENTRY *thread_p, char *reply, int *reply_size_p)
{
  int error_code;

  if (!cdc_session_lock_as_owner (thread_p))
    {
      error_code = ER_AU_DBA_ONLY;
    }
  else
    {
      error_code = cdc_cleanup (thread_p);

      cdc_log ("%s : clean up for cdc thread has done.", __func__);

      (void) log_extract_owner_release (&cdc_Session_owner, thread_p);
      cdc_session_unlock ();
    }

  *reply_size_p = (int) (or_pack_int (reply, error_code) - reply);
  return error_code;
}

/*
 * xflashback_get_summary () - open a flashback session for the calling connection and make its summary
 *   return: the error code the requester gets
 *   request(in): num class | class name list | user | start_time | end_time
 *   area_p(out): the data of the answer, to free: the summary, or what the error code comes with; NULL for none
 *   area_size_p(out):
 *
 * The connection is a client's (sflashback_get_summary) or the session of a thin command tool, which calls this
 * as the in-process client (flashback_get_and_show_summary).
 */
int
xflashback_get_summary (THREAD_ENTRY *thread_p, char *request, int reqlen, char **area_p, int *area_size_p)
{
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

  FLASHBACK_SUMMARY_CONTEXT context = { LSA_INITIALIZER, LSA_INITIALIZER, NULL, 0, 0, {}, {}, };

  time_t start_time = 0;
  time_t end_time = 0;

  char *classname = NULL;

  *area_p = NULL;
  *area_size_p = 0;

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

  if (area_size64 <= INT_MAX)
    {
      area_size = (int) area_size64;
      area = (char *) malloc (area_size);
    }
  if (area == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) area_size64);
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      goto error;
    }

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

  /* Release the request before the reply goes out: the client may send its
   * GET_LOGINFO as soon as it has the summary, and that request must not find
   * this one still being served. The session itself stays open for it. */
  flashback_end_request (thread_p);

  *area_p = area;
  *area_size_p = area_size;
  return NO_ERROR;

error:

  if (error_code == ER_FLASHBACK_INVALID_CLASS)
    {
      /* the class name, not terminated */
      *area_p = (char *) malloc (strlen (classname) + 1);
      if (*area_p != NULL)
	{
	  std::memcpy (*area_p, classname, strlen (classname) + 1);
	  *area_size_p = (int) strlen (classname);
	}
    }
  else if (error_code == ER_FLASHBACK_INVALID_TIME)
    {
      *area_p = (char *) malloc (OR_INT64_SIZE);
      if (*area_p != NULL)
	{
	  or_pack_int64 (*area_p, log_Gl.hdr.db_creation);
	  *area_size_p = OR_INT64_SIZE;
	}
    }

  if (error_code != ER_FLASHBACK_DUPLICATED_REQUEST)
    {
      /* if flashback variables are reset by duplicated request error,
       * variables for existing connection (valid connection) can be reset */
      flashback_reset_if_owner (thread_p);
    }

  return error_code;
}

/*
 * xflashback_get_loginfo () - the next log infos of the calling connection's flashback session
 *   return: the error code the requester gets
 *   request(in): trid | user | num_class | table oid list | start_lsa | end_lsa | num_item | forward/backward
 *   area_p(out): the data of the answer, to free: the log infos, or what the error code comes with; NULL for none
 *   area_size_p(out):
 */
int
xflashback_get_loginfo (THREAD_ENTRY *thread_p, char *request, int reqlen, char **area_p, int *area_size_p)
{
  char *area = NULL;
  int area_size = 0;
  UINT64 area_size64 = 0;

  int error_code = NO_ERROR;
  char *ptr;
  char *start_ptr;

  int threshold_to_remove_archive = 0;
  bool request_begun = false;

  FLASHBACK_LOGINFO_CONTEXT context = { -1, NULL, LSA_INITIALIZER, LSA_INITIALIZER, 0, 0, false, 0, OID_INITIALIZER,
					{}, {},
				      };

  *area_p = NULL;
  *area_size_p = 0;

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

  if (area_size64 <= INT_MAX)
    {
      area_size = (int) area_size64;
      area = (char *) malloc (area_size);
    }
  if (area == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) area_size64);
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      /* nothing has been packed yet, so the generated entries are still only in the queue */
      flashback_free_loginfo_queue (thread_p, &context);
      goto error;
    }

  /* area packing : start lsa | end lsa | num item | item list */
  ptr = or_pack_log_lsa (area, &context.start_lsa);
  ptr = or_pack_log_lsa (ptr, &context.end_lsa);
  ptr = or_pack_int (ptr, context.num_loginfo);

  ptr = flashback_pack_loginfo (thread_p, ptr, context);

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

  *area_p = area;
  *area_size_p = area_size;
  return NO_ERROR;

error:

  if (error_code == ER_FLASHBACK_SCHEMA_CHANGED)
    {
      *area_p = (char *) malloc (OR_OID_SIZE);
      if (*area_p != NULL)
	{
	  or_pack_oid (*area_p, &context.invalid_class);
	  *area_size_p = OR_OID_SIZE;
	}
    }

  if (request_begun)
    {
      flashback_reset_if_owner (thread_p);
    }

  return error_code;
}


/*
 * stdes_set_query_start_info - set the start time and sql text of the transaction
 *   thread_p(in): the thread pointer
 *   rid(in): the request id
 *   request(in): the request
 *   reqlen(in): the request length
 */
void
xtdes_set_query_start_info (THREAD_ENTRY *thread_p, const char *sql_user_text)
{
  char *new_text = NULL;
  char *old_text = NULL;
  int tran_index = -1;
  LOG_TDES *tdes_p;

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  tdes_p = LOG_FIND_TDES (tran_index);
  assert (tdes_p != NULL);
  if (tdes_p)
    {
      if (sql_user_text)
	{
	  new_text = strdup (sql_user_text);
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
	  free_and_init (old_text);
	}
    }
}

/*
 * stdes_reset_query_start_info - reset the query start time and sql text set by stdes_set_query_start_info ()
 *   thread_p(in): the thread pointer
 *   rid(in): the request id
 *   request(in): the request
 *   reqlen(in): the request length
 */
void
xtdes_reset_query_start_info (THREAD_ENTRY *thread_p)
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
	  free_and_init (old_text);
	}
    }
}

#if !defined(NDEBUG)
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
  delete session;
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
 * xstream_from_init () - Open a client->server byte-stream session (shared by wire and in-process paths)
 */
int
xstream_from_init (THREAD_ENTRY *thread_p, int stream_kind, int flags, const char *config, int config_len,
		   const char *data, int data_len, INT64 *count, bool *ends_unit_of_work)
{
  int error_code = NO_ERROR;
  INT64 final_count = 0;
  const stream_kind_desc *opened = NULL;
  stream_session *session = NULL;
  session_state *held = NULL;

  if (count != NULL)
    {
      *count = 0;
    }
  if (ends_unit_of_work != NULL)
    {
      *ends_unit_of_work = false;
    }

  if (config_len < 0 || data_len < 0 || (config_len > 0 && config == NULL) || (data_len > 0 && data == NULL))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "truncated stream session request");
      return ER_STREAM_INVALID_USE;
    }
  if ((flags & ~STREAM_FLAG_FINAL) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "unknown stream request flags");
      return ER_STREAM_INVALID_USE;
    }

  /* before the factory runs: what it acquires for the transaction, deleting the session does not give back, and a
   * commit or rollback sent behind this request must find the open in progress */
  error_code = session_reserve_stream_slot (thread_p, &held);
  if (error_code != NO_ERROR)
    {
      goto end;
    }

  /* from here on the kind's factory may put work into the transaction */
  opened = stream_kind_find (stream_kind);
  session = stream_session_create (thread_p, stream_kind, config, config_len, &error_code);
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
      goto end;
    }

  error_code = session_set_stream_session (thread_p, held, session, stream_kind);
  if (error_code != NO_ERROR)
    {
      stream_drop_session (thread_p, held, session, true);
      goto end;
    }

  if (data_len > 0)
    {
      error_code = stream_receive (thread_p, held, session, data, data_len);
    }
  if (error_code == NO_ERROR && (flags & STREAM_FLAG_FINAL))
    {
      error_code = stream_finish (thread_p, held, session, &final_count);
    }

end:
  /* before returning or replying: the next request or error rollback must find the slot free */
  session_unuse_stream_session (thread_p, held);

  if (count != NULL)
    {
      *count = (error_code == NO_ERROR) ? final_count : 0;
    }
  /* The kind's answer rides back so the CAS knows, without naming the consumer,
   * whether this stream's END finishes a statement -- on a failure too, once the
   * factory has run, since it or a first chunk may have put work into the transaction. */
  if (ends_unit_of_work != NULL)
    {
      *ends_unit_of_work = (opened != NULL && opened->ends_unit_of_work);
    }

  return error_code;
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
 * xstream_send_data () - Hand one chunk of the byte stream to the open session (shared by wire and in-process paths)
 */
int
xstream_send_data (THREAD_ENTRY *thread_p, const char *data, int data_len)
{
  int error_code = NO_ERROR;
  session_state *held = NULL;
  stream_session *session = stream_use_session (thread_p, NULL, &held, &error_code);

  if (session != NULL)
    {
      error_code = stream_receive (thread_p, held, session, data, data_len);
    }

  /* before returning or replying: the next request or error rollback must find the slot free */
  session_unuse_stream_session (thread_p, held);
  return error_code;
}

/*
 * xstream_end () - End the stream and report the session's result (shared by wire and in-process paths)
 */
int
xstream_end (THREAD_ENTRY *thread_p, const char *data, int data_len, INT64 *count)
{
  int error_code = NO_ERROR;
  int kind = -1;
  session_state *held = NULL;
  stream_session *session = stream_use_session (thread_p, &kind, &held, &error_code);

  *count = 0;

  if (session != NULL)
    {
      if (data_len > 0)
	{
	  error_code = stream_receive (thread_p, held, session, data, data_len);
	}
      if (error_code == NO_ERROR)
	{
	  error_code = stream_finish (thread_p, held, session, count);
	}
    }

  /* before returning or replying: the next request or error rollback must find the slot free */
  session_unuse_stream_session (thread_p, held);
  return error_code;
}

/*
 * xstream_abort () - Drop the open stream session at the client's request (shared by wire and in-process paths)
 */
int
xstream_abort (THREAD_ENTRY *thread_p)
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

  /* before returning or replying: the next request or error rollback must find the slot free */
  session_unuse_stream_session (thread_p, held);
  return error_code;
}

/*
 * xstream_read_open () - Open a server->client byte stream, with its first piece (shared by wire and in-process paths)
 */
int
xstream_read_open (THREAD_ENTRY *thread_p, int stream_kind, const char *config, int config_len, int first_max,
		   int flags, char *buf, int *nread, int *reply_flags, INT64 *handle)
{
  int error_code = NO_ERROR;
  stream_handle_table *handles = NULL;

  *nread = 0;
  *reply_flags = 0;
  *handle = 0;

  if (config_len < 0 || (config_len > 0 && config == NULL))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "truncated stream session request");
      return ER_STREAM_INVALID_USE;
    }
  if ((flags & ~STREAM_FLAG_RELEASE_AT_EOF) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "unknown stream request flags");
      return ER_STREAM_INVALID_USE;
    }

  error_code = session_get_stream_handles (thread_p, true, &handles);
  if (error_code == NO_ERROR)
    {
      /* Before the factory runs: a transaction's first snapshot holds vacuum back until the transaction ends, so
       * what the source can see now stays for as long as its handle can live. */
      (void) logtb_get_mvcc_snapshot (thread_p);

      error_code = stream_download_open (thread_p, *handles, stream_kind, config, config_len,
					 LOG_FIND_THREAD_TRAN_INDEX (thread_p), logtb_find_current_tranid (thread_p),
					 session_stream_client_id (thread_p), first_max, flags, buf, nread, reply_flags,
					 handle);
    }

  return error_code;
}

/*
 * xstream_read () - Read the next piece of an open download (shared by wire and in-process paths)
 */
int
xstream_read (THREAD_ENTRY *thread_p, INT64 handle, int max, int flags, char *buf, int *nread, int *reply_flags)
{
  int error_code = NO_ERROR;
  stream_handle_table *handles = NULL;

  *nread = 0;
  *reply_flags = 0;

  if ((flags & ~STREAM_FLAG_RELEASE_AT_EOF) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "unknown stream request flags");
      return ER_STREAM_INVALID_USE;
    }

  error_code = session_get_stream_handles (thread_p, false, &handles);
  if (error_code == NO_ERROR && handles == NULL)
    {
      /* the session never opened a download */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_NOT_OPEN, 1, "unknown stream handle");
      return ER_STREAM_NOT_OPEN;
    }
  if (error_code == NO_ERROR)
    {
      error_code = stream_download_read (thread_p, *handles, handle, LOG_FIND_THREAD_TRAN_INDEX (thread_p),
					 logtb_find_current_tranid (thread_p), max, flags, buf, nread, reply_flags);
    }

  return error_code;
}

/*
 * xstream_release () - Release a download handle the client held (shared by wire and in-process paths)
 */
int
xstream_release (THREAD_ENTRY *thread_p, INT64 handle)
{
  stream_handle_table *handles = NULL;
  int error_code;

  /* no table: the session never downloaded, and a handle that does not resolve is no error */
  error_code = session_get_stream_handles (thread_p, false, &handles);
  if (handles != NULL)
    {
      handles->release (thread_p, handle, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
    }

  return error_code;
}

/*
 * xinternal_lob_dml_end () - xstream_end () for STREAM_KIND_INTERNAL_LOB_DML, whose END runs the statement
 *   count(out): the statement's row count
 */
int
xinternal_lob_dml_end (THREAD_ENTRY *thread_p, const char *data, int data_len, INT64 *count)
{
  int error_code = NO_ERROR;
  int kind = -1;
  session_state *held = NULL;
  stream_session *session = stream_use_session (thread_p, &kind, &held, &error_code);

  *count = 0;

  if (session != NULL && kind != STREAM_KIND_INTERNAL_LOB_DML)
    {
      /* any other kind ends with xstream_end (); its session stays open */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "not a LOB DML stream session");
      error_code = ER_STREAM_INVALID_USE;
    }
  else if (session != NULL)
    {
      if (data_len > 0)
	{
	  error_code = stream_receive (thread_p, held, session, data, data_len);
	}
      if (error_code == NO_ERROR)
	{
	  error_code = stream_finish (thread_p, held, session, count);
	}
    }

  /* before returning: the next request or error rollback must find the slot free */
  session_unuse_stream_session (thread_p, held);
  return error_code;
}
