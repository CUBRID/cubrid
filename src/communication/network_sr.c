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
 * network_sr.c - server side support functions.
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>
#include <assert.h>

#include "xserver_interface.h"
#include "boot_sr.h"
#include "connection_error.h"
#include "fault_injection.h"
#include "connection_sr.h"
#include "critical_section.h"
#include "event_log.h"
#include "log_impl.h"
#include "memory_alloc.h"
#include "message_catalog.h"
#include "network.h"
#include "network_interface_sr.h"
#include "perf_monitor.h"
#include "query_list.h"
#include "release_string.h"
#include "server_support.h"
#include "system_parameter.h"
#include "tz_support.h"
#include "util_func.h"
#if !defined(WINDOWS)
#include "tcp.h"
#else /* WINDOWS */
#include "wintcp.h"
#endif
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "session.h"
#include "network_request_def.hpp"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

static void net_server_init (void);
static int net_server_request (THREAD_ENTRY * thread_p, unsigned int rid, int request, int size, char *buffer);

static struct net_request net_Requests[NET_SERVER_REQUEST_END];

/*
 * net_server_init () - the request table: which request is for a DBA client (a folded session's request is asked
 *			this at the fold boundary), and the handlers the server still runs off the wire
 *   return:
 */
static void
net_server_init (void)
{
  struct net_request *req_p;

  req_p = &net_Requests[NET_SERVER_BO_BACKUP];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_BO_ADD_VOLEXT];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_BO_CHECK_DBCONSISTENCY];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_BO_CHANGE_HA_MODE];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_BO_NOTIFY_HA_LOG_APPLIER_STATE];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_BO_COMPACT_DB];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_BO_HEAP_COMPACT];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_HEAP_RECLAIM_ADDRESSES];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_MNT_SERVER_START_STATS];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_MNT_SERVER_STOP_STATS];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_MNT_SERVER_COPY_STATS];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_CSS_KILL_TRANSACTION];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_CSS_DUMP_CS_STAT];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_SHUTDOWN];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  req_p = &net_Requests[NET_SERVER_MNT_SERVER_COPY_GLOBAL_STATS];
  req_p->action_attribute = CHECK_AUTHORIZATION;

  /* for CDC */
  req_p = &net_Requests[NET_SERVER_CDC_START_SESSION];
  req_p->processing_function = scdc_start_session;

  req_p = &net_Requests[NET_SERVER_CDC_FIND_LSA];
  req_p->processing_function = scdc_find_lsa;

  req_p = &net_Requests[NET_SERVER_CDC_GET_LOGINFO_METADATA];
  req_p->processing_function = scdc_get_loginfo_metadata;

  req_p = &net_Requests[NET_SERVER_CDC_GET_LOGINFO];
  req_p->processing_function = scdc_get_loginfo;

  req_p = &net_Requests[NET_SERVER_CDC_END_SESSION];
  req_p->processing_function = scdc_end_session;

  /* the CDC channel authenticates itself with these two, so they run before any
   * authorization state exists on the connection */
  req_p = &net_Requests[NET_SERVER_CDC_AUTH_CHALLENGE];
  req_p->processing_function = scdc_auth_challenge;

  req_p = &net_Requests[NET_SERVER_CDC_AUTH_RESPONSE];
  req_p->processing_function = scdc_auth_response;
}

/*
 * net_server_request_runs_alongside () - whether a client sends the request while another request of it runs: it
 *   takes no execution token, or it would wait for the request it is to stop
 */
static bool
net_server_request_runs_alongside (int request)
{
  if (net_request_is_no_reply (request))
    {
      return true;
    }

  switch (request)
    {
    case NET_SERVER_TM_WAIT_SERVER_ACTIVE_TRANS:	/* db_shutdown () from a signal or atexit handler */
    case NET_SERVER_PING:
    case NET_SERVER_PING_WITH_HANDSHAKE:
    case NET_SERVER_SHUTDOWN:
      return true;
    default:
      return false;
    }
}

/*
 * net_server_request_needs_dba () - the request table marks the request CHECK_AUTHORIZATION: it is for a DBA client
 */
bool
net_server_request_needs_dba (int request)
{
  return request >= 0 && request < NET_SERVER_REQUEST_END
    && (net_Requests[request].action_attribute & CHECK_AUTHORIZATION) != 0;
}

/*
 * net_server_request_is_refused () - the request is for a DBA client and this one is not: ER_AU_DBA_ONLY is set. A
 *				      folded session's request is asked this at the fold boundary.
 */
bool
net_server_request_is_refused (THREAD_ENTRY * thread_p, int request)
{
  if (!net_server_request_needs_dba (request) || logtb_am_i_dba_client (thread_p))
    {
      return false;
    }
  er_log_debug (ARG_FILE_LINE, "net_server_request(): CHECK_AUTHORIZATION error" " request %s\n",
		get_net_request_name (request));
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "");
  return true;
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* a unit test that boots the server without its network layer fills the request table */
void
bridge_net_server_init (void)
{
  net_server_init ();
}
#endif

/*
 * net_server_request_begin () - count and trace a request that is about to run, and start its resource tracking;
 *				 the request ends the tracking with pop_resource_tracks ()
 *
 *   request(in): request constant, or -1 for an in-process request that has none
 */
void
net_server_request_begin (THREAD_ENTRY * thread_p, int request)
{
  if (thread_p->tran_index > 0)
    {
      perfmon_inc_stat (thread_p, PSTAT_NET_NUM_REQUESTS);
    }
  if (request != -1 && prm_get_bool_value (PRM_ID_TRACK_REQUESTS))
    {
      _er_log_debug (ARG_FILE_LINE, "net_server_request(): request %s\n", get_net_request_name (request));
    }

  thread_p->push_resource_tracks ();
}

/*
 * net_server_request () - The main server request dispatch handler
 *   return: error status
 *   thrd(in): this thread handle
 *   rid(in): CSS request id
 *   request(in): request constant
 *   size(in): size of argument buffer
 *   buffer(in): argument buffer
 */
static int
net_server_request (THREAD_ENTRY * thread_p, unsigned int rid, int request, int size, char *buffer)
{
  net_server_func func;
  int status = CSS_NO_ERRORS;
  int lost_tran_index;
  CSS_CONN_ENTRY *conn;

  conn = thread_p->conn_entry;
  assert (conn != NULL);

  /* check if the conn is valid */
  if (IS_INVALID_SOCKET (conn->fd) || conn->status != CONN_OPEN)
    {
      /* have nothing to do because the client has gone */
      goto end;
    }

  /* before any error path: return_error_to_client () may abort the transaction */
  if (!net_server_request_runs_alongside (request))
    {
      logtb_exec_begin (thread_p);
    }

  if (buffer == NULL && size > 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_CANT_ALLOC_BUFFER, 0);
      return_error_to_client (thread_p, rid);
      status = CSS_UNPLANNED_SHUTDOWN;
      goto end;
    }

  /* a client of this release talks to the server on a fold session, so the one that sends the request protocol's
   * handshake is of an earlier release: it is refused there */
  if (request == NET_SERVER_PING_WITH_HANDSHAKE)
    {
      status = server_ping_with_handshake (thread_p, rid, buffer, size);
      goto end;
    }

  if (request <= NET_SERVER_REQUEST_START || request >= NET_SERVER_REQUEST_END
      || net_Requests[request].processing_function == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_NET_UNKNOWN_SERVER_REQ, 0);
      return_error_to_client (thread_p, rid);
      goto end;
    }

  /* the connection's transaction has moved to another connection (2PC attach), so it has
   * no transaction to run the request in */
  lost_tran_index = conn->get_lost_tran_index ();
  if (lost_tran_index != NULL_TRAN_INDEX)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, lost_tran_index);
      return_error_to_client (thread_p, rid);
      css_send_abort_to_client (conn, rid);
      goto end;
    }

  if (net_server_request_is_refused (thread_p, request))
    {
      return_error_to_client (thread_p, rid);
      css_send_abort_to_client (conn, rid);
      goto end;
    }

  /* call a request processing function */
  func = net_Requests[request].processing_function;
  net_server_request_begin (thread_p, request);

  if (conn->invalidate_snapshot != 0)
    {
      logtb_invalidate_snapshot_data (thread_p);
    }
  (*func) (thread_p, rid, buffer, size);

  thread_p->pop_resource_tracks ();

  /* defence code: let other threads continue. */
  pgbuf_unfix_all (thread_p);

end:
  logtb_exec_end (thread_p);

  if (buffer != NULL && size > 0)
    {
      thread_p->release_packet (buffer);
    }

  /* clear memory to be used at request handling */
  db_clear_private_heap (thread_p, 0);

  return (status);
}

void
net_server_wakeup_workers (THREAD_ENTRY * thread_p, int tran_index, int client_id)
{
  THREAD_ENTRY *suspended_p;
  size_t active_workers;
  bool continue_check;

  /* count and interrupt if possible */
  active_workers = css_count_transaction_worker_threads (thread_p, tran_index, client_id);
  UNIT_TEST_STEP ("wakeup.counted");
  if (active_workers > 0)
    {
      if (!logtb_is_interrupted_tran (thread_p, false, &continue_check, tran_index))
	{
	  logtb_set_tran_index_interrupt (thread_p, tran_index, true);
	}

      /* never try to wake non TRAN_ACTIVE state trans. note that non-TRAN_ACTIVE trans will not be interrupted. */
      if (logtb_is_interrupted_tran (thread_p, false, &continue_check, tran_index))
	{
	  suspended_p = logtb_find_thread_by_tran_index_except_me (tran_index);
	  if (suspended_p != NULL)
	    {
	      bool wakeup_now = false;
	      bool flush_start_locked = false;

	      thread_lock_entry (suspended_p);
	      if (suspended_p->resume_status == THREAD_LOGWR_SUSPENDED)
		{
		  /* a log writer waits on flush_start_mutex, which it holds from its status to its wait: wake it holding
		   * that mutex, as the log flush does (the same lock order), or the signal can come between the two and be
		   * lost with the status already changed */
		  thread_unlock_entry (suspended_p);
		  pthread_mutex_lock (&log_Gl.writer_info->flush_start_mutex);
		  flush_start_locked = true;
		  thread_lock_entry (suspended_p);
		}

	      if (suspended_p->check_interrupt)
		{
		  switch (suspended_p->resume_status)
		    {
		    case THREAD_CSECT_READER_SUSPENDED:
		    case THREAD_CSECT_WRITER_SUSPENDED:
		    case THREAD_CSECT_PROMOTER_SUSPENDED:
		    case THREAD_LOCK_SUSPENDED:
		    case THREAD_JOB_QUEUE_SUSPENDED:
		      /* never try to wake thread up while the thread is waiting for a critical section or a lock. */
		      wakeup_now = false;
		      break;
		    case THREAD_CSS_QUEUE_SUSPENDED:
		    case THREAD_HEAP_CLSREPR_SUSPENDED:
		    case THREAD_LOGWR_SUSPENDED:
		    case THREAD_ALLOC_BCB_SUSPENDED:
		    case THREAD_DWB_QUEUE_SUSPENDED:
		    case THREAD_PGBUF_SUSPENDED:
		    case THREAD_SLEEP_FUNC_SUSPENDED:
		    case THREAD_CONCURRENCY_SLOT_SUSPENDED:
		      wakeup_now = true;
		      break;

		    case THREAD_RESUME_NONE:
		    case THREAD_RESUME_DUE_TO_INTERRUPT:
		    case THREAD_RESUME_DUE_TO_SHUTDOWN:
		    case THREAD_PGBUF_RESUMED:
		    case THREAD_JOB_QUEUE_RESUMED:
		    case THREAD_CSECT_READER_RESUMED:
		    case THREAD_CSECT_WRITER_RESUMED:
		    case THREAD_CSECT_PROMOTER_RESUMED:
		    case THREAD_CSS_QUEUE_RESUMED:
		    case THREAD_HEAP_CLSREPR_RESUMED:
		    case THREAD_LOCK_RESUMED:
		    case THREAD_LOGWR_RESUMED:
		    case THREAD_ALLOC_BCB_RESUMED:
		    case THREAD_DWB_QUEUE_RESUMED:
		    case THREAD_CONCURRENCY_SLOT_RESUMED:
		      /* thread is in resumed status, we don't need to wake up */
		      wakeup_now = false;
		      break;
		    default:
		      assert (false);
		      wakeup_now = false;
		      break;
		    }
		}

	      if (wakeup_now == true)
		{
		  thread_wakeup_already_had_mutex (suspended_p, THREAD_RESUME_DUE_TO_INTERRUPT);
		}
	      thread_unlock_entry (suspended_p);
	      if (flush_start_locked)
		{
		  pthread_mutex_unlock (&log_Gl.writer_info->flush_start_mutex);
		}
	    }
	}
    }
}

int
net_server_active_workers (THREAD_ENTRY * thread_p, void *arg, int tran_index, int client_id)
{
  size_t active_workers;
  CSS_CONN_ENTRY *conn;

  assert (arg);

  conn = (CSS_CONN_ENTRY *) arg;
  active_workers = css_count_transaction_worker_threads (thread_p, tran_index, client_id);
  if (active_workers > 0)
    {
      /* retry */
      return active_workers;
    }

  if (conn->has_pending_request () && !css_is_shutdowning_server ())
    {
      /* need to wait for pending request */
      /* retry */
      return 1;
    }

  return 0;
}

/*
 * net_server_conn_down () - CSS callback function used when a connection to a
 *                       particular client went down
 *   return: 0
 *   arg(in): transaction id
 */
int
net_server_conn_down (THREAD_ENTRY * thread_p, int tran_index)
{
  assert (thread_p && tran_index != NULL_TRAN_INDEX);

  logtb_set_tran_index_interrupt (thread_p, tran_index, false);

  (void) xboot_unregister_client (thread_p, tran_index);
  session_remove_query_entry_all (thread_p);

  return NO_ERROR;
}

/*
 * net_server_start () - Starts the operation of a CUBRID server
 *   return: error status
 *   server_name(in): name of server
 */
int
net_server_start (const char *server_name)
{
  int error = NO_ERROR;
  int name_length;
  char *packed_name;
  int r, status = 0;
  CHECK_ARGS check_coll_and_timezone = { true, true };
  THREAD_ENTRY *thread_p = NULL;

  if (er_init (NULL, ER_NEVER_EXIT) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("Failed to initialize error manager\n");
      status = -1;
      goto end;
    }

  cubthread::initialize (thread_p);
  assert (thread_p == thread_get_thread_entry_info ());

#if defined(WINDOWS)
  if (css_windows_startup () < 0)
    {
      printf ("Winsock startup error\n");
      return -1;
    }
#endif /* WINDOWS */

  /* open the system message catalog, before prm_ ? */
  if (msgcat_init () != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("Failed to initialize message catalog\n");
      status = -1;
      goto end;
    }

  /* initialize time zone data, optional module */
  if (tz_load () != NO_ERROR)
    {
      status = -1;
      goto end;
    }

  sysprm_load_and_init (server_name, NULL, SYSPRM_LOAD_ALL);
  sysprm_set_er_log_file (server_name);

  if (sync_initialize_sync_stats () != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("Failed to initialize synchronization primitives monitor\n");
      status = -1;
      goto end;
    }
  if (csect_initialize_static_critical_sections () != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("Failed to initialize critical section\n");
      status = -1;
      goto end;
    }

  // we already initialize er_init with default values, we'll reload again after loading database parameters
  // this call looks unnecessary.
  // we can either remove this completely, or we can add an er_update to check if parameters are changed and do
  // whatever is necessary
  if (er_init (NULL, prm_get_integer_value (PRM_ID_ER_EXIT_ASK)) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("Failed to initialize error manager\n");
      status = -1;
      goto end;
    }

#if !defined(WINDOWS)
  if (mmon_initialize (server_name) != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("Failed to initialize memory_monitor\n");
      status = -1;
      goto end;
    }
#endif /* !WINDOWS */

  net_server_init ();
  css_initialize_server_interfaces (net_server_request);

  if (boot_restart_server (thread_p, true, server_name, false, &check_coll_and_timezone, NULL, false) != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
    }
  else
    {
      packed_name = css_pack_server_name (server_name, &name_length);

      r = css_init (thread_p, packed_name, name_length, prm_get_integer_value (PRM_ID_TCP_PORT_ID));
      free_and_init (packed_name);

      if (r < 0)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();

	  if (error == NO_ERROR)
	    {
	      error = ER_NET_NO_MASTER;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	    }

	  xboot_shutdown_server (thread_p, ER_THREAD_FINAL);
	}
      else
	{
	  (void) xboot_shutdown_server (thread_p, ER_THREAD_FINAL);
	}

      css_final_conn_list ();
      css_free_user_access_status ();
    }

  if (error != NO_ERROR)
    {
      PRINT_AND_LOG_ERR_MSG ("%s\n", er_msg ());
      fflush (stderr);
      status = 2;
    }

  cubthread::finalize ();
#if !defined(WINDOWS)
  mmon_finalize ();
#endif /* !WINDOWS */
  er_final (ER_ALL_FINAL);
  csect_finalize_static_critical_sections ();
  (void) sync_finalize_sync_stats ();

end:
#if defined(WINDOWS)
  css_windows_shutdown ();
#endif /* WINDOWS */

  return status;
}

/*
 * net_cleanup_server_queues () -
 *   return:
 *   rid(in):
 */
void
net_cleanup_server_queues (unsigned int rid)
{
  css_cleanup_server_queues (rid);
}
