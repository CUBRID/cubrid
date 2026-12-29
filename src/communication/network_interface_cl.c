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
 * network_interface_cl.c - Interface functions for client requests.
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <limits.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <unordered_set>

#include "porting.h"
#include "network.h"
#include "network_interface_cl.h"
#include "fault_injection.h"
#include "memory_alloc.h"
#include "mem_block.hpp"
#include "storage_common.h"
#include "xserver_interface.h"
#include "boot_sr.h"
#include "locator_sr.h"
#include "query_executor.h"
#include "transaction_sr.h"
#include "pl_sr.h"
#include "vacuum.h"
#include "internal_lob_file.hpp"
#include "serial.h"
#if defined (SERVER_MODE)
#include "adoption.hpp"		// registry_histogram_stub_begin
#include "network_interface_sr.h"
#include "log_manager.h"
#include "load_class_registry.hpp"
#include "load_session.hpp"
#include "connection_sr.h"
#include "log_impl.h"
#include "schema_manager.h"
#include "list_file.h"
#include "session.h"
#include "server_support.h"
#include "critical_section.h"
#include "lock_manager.h"
#include "page_buffer.h"
#endif /* SERVER_MODE */
#include "client_session_context.hpp"
#include "oid.h"
#include "error_manager.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "authenticate.h"
#include "authenticate_password.hpp"
#include "log_comm.h"
#include "log_writer.h"
#include "arithmetic.h"
#include "transaction_cl.h"
#include "language_support.h"
#include "statistics.h"
#include "histogram_sampler_sr.hpp"
/* heap_file.h is server-only; the SA path below needs it, CS path does not */
#include "heap_file.h"
#include "xasl_cache.h"
#include "system_parameter.h"
#include "replication.h"
#include "es.h"
#include "es_posix.h"
#include "db.h"
#include "db_query.h"
#include "dbtype.h"
#include "compile_context.h"

#include "thread_manager.hpp"
#include "pl_compile_handler.hpp"
#include "pl_executor.hpp"
#include "session.h"
#include "stream_handle.hpp"
#include "sp_context_rules.hpp"

#include "xasl.h"
#include "xasl_stream.hpp"
#include "lob_locator.hpp"
#include "crypt_opfunc.h"
#include "method_error.hpp"
#include "message_catalog.h"
#include "utility.h"
#include "sp_constants.hpp"
#include "locator_cl.h"
#include "execute_schema.h"
#include "internal_lob_marker.h"
#include "internal_lob_stream_kind.h"	/* STREAM_KIND_INTERNAL_LOB_DML */
#include "authenticate.h"
#include "stream_client.h"
#include "stream_session.hpp"
#include "xa_xid.h"
#if defined (CUBRID_UNIT_TEST_ENABLED)
#include "runtime_memory.h"
#endif

#if defined (SERVER_MODE)
/* what the client printed on its own stdout and stderr goes to the client half's streams */
#define CSC_CLIENT_CONSOLE
#include "client_session_context.hpp"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/*
 * Use db_clear_private_heap instead of db_destroy_private_heap
 */

#define NET_COPY_AREA_SENDRECV_SIZE (OR_INT_SIZE * 3)
#define NET_SENDRECV_BUFFSIZE (OR_INT_SIZE)


/*
 * Flag to indicate whether we've crossed the client/server boundary.
 * It really only comes into play in standalone.
 */
#if defined (SERVER_MODE)
/* defined thread_local in network_interface_sr.cpp */
extern thread_local unsigned int db_on_server;
#else
unsigned int db_on_server = 0;
#endif

static void enter_server_no_thread_entry (void);
static THREAD_ENTRY *enter_server (int request = -1);
static void exit_server_no_thread_entry (void);
static void exit_server (const THREAD_ENTRY & thread_ref, bool aborted = false);
static DB_VALUE *qmgr_server_db_values (THREAD_ENTRY * thread_p, int dbval_cnt, const DB_VALUE * dbvals, bool * error);
static void qmgr_free_server_db_values (THREAD_ENTRY * thread_p, int dbval_cnt, DB_VALUE * server_db_values);
#if defined (SERVER_MODE)
static bool stmt_fail_lets_through (int request);
#endif

//
// enter_server_no_thread_entry () - enter server mode without getting a thread entry (e.g. when "starting" server).
//
/* SERVER_MODE (a session thread of the folded client half): the calling thread is already a server worker
 * with its own private heap; only the boundary flag and error stack change.
 */
static void
enter_server_no_thread_entry (void)
{
  db_on_server++;
  er_stack_push_if_exists ();

#if defined (SA_MODE)
  if (private_heap_id == 0)
    {
      assert (db_on_server == 1);
      private_heap_id = db_create_private_heap ();
    }
#endif
}

//
// enter_server () - start simulating server mode
//
// return : pointer to thread entry
//
#if defined (SERVER_MODE)
/* how deep this thread's in-process requests nest under the one that took the transaction's execution token: a
 * callback's requests run inside the request that raised it, and the outermost one holds the token, as a request
 * off the wire does (net_server_request) */
static thread_local int fold_exec_token_depth = 0;
/* the outermost in-process request holds a concurrency slot of the request worker pool, as the task of a request
 * off the wire does: max_request_concurrency bounds both, and a lock wait lends the slot */
static thread_local int fold_request_depth = 0;

#if defined (CUBRID_UNIT_TEST_ENABLED)

/*
 * bridge_request_end_heap_footprint () - a unit test reads how large a session thread's private heap is at the end
 *   of each of its outermost requests: one line in the file CUBRID_UNIT_TEST_REQUEST_END_HEAP_FILE names
 *   (0 when the thread has no private heap, as under use_system_malloc)
 */
static void
bridge_request_end_heap_footprint (THREAD_ENTRY * thread_p)
{
  static const char *path = getenv ("CUBRID_UNIT_TEST_REQUEST_END_HEAP_FILE");
  if (path == NULL)
    {
      return;
    }
  FILE *file = fopen (path, "a");
  if (file != NULL)
    {
      HL_HEAPID heap_id = thread_p->private_heap_id;
      fprintf (file, "%zu\n", rtmem_heap_get_held_bytes (heap_id));
      fclose (file);
    }
}
#endif
static thread_local void *fold_request_slot_pool = NULL;
/* the request enter_server last entered when the request table marks it for a DBA client, until its stub asks
 * RETURN_IF_AUTHORIZATION_REFUSED: exit_server finds a stub that did not ask */
static thread_local int fold_unasked_request = -1;
#if !defined (NDEBUG)
/* the request a stub last asked STMT_FAIL_REFUSES about, until enter_server enters it */
static thread_local int fold_stmt_fail_asked = -1;
#endif
#endif

#if defined (SERVER_MODE)
/* the limits of the session's broker for the driver request about to run, and its reply buffer */
void
session_memory_request_begin (const int *net_buf_alloc_size, size_t soft_limit, size_t hard_limit)
{
  client_session_context *const ctx = csc_current ();

  ctx->net_buf_alloc_size = net_buf_alloc_size;
  ctx->mem_soft_limit = soft_limit;
  ctx->mem_hard_limit = hard_limit;
}

/* the session's request loop ends: its reply buffer goes */
void
session_memory_loop_end (void)
{
  client_session_context *const ctx = csc_current ();

  ctx->net_buf_alloc_size = NULL;
  ctx->mem_hard_limit = 0;
}

size_t
session_memory_bytes (void)
{
  return csc_memory_bytes (csc_current ());
}

/* the last look before the reply: whether the request went over the hard limit, at a server call or since.  If so the
 * interrupt that stopped its server work is cleared and the session reclaims at its next safe point. */
bool
session_memory_hard_take (size_t * used, size_t * limit)
{
  client_session_context *const ctx = csc_current ();

  *limit = ctx->mem_hard_limit;
  if (*limit == 0)
    {
      return false;
    }
  *used = csc_memory_bytes (ctx);
  if (!ctx->mem_hard_hit && *used <= *limit)
    {
      return false;
    }
  if (ctx->mem_hard_hit && ctx->mem_hard_used > *used)
    {
      /* what the server call saw: the statement's own memory may be gone by its reply */
      *used = ctx->mem_hard_used;
    }
  (void) logtb_set_tran_index_interrupt (thread_get_thread_entry_info (), tm_Tran_index, false);
  ctx->mem_hard_hit = false;
  /* the reply's rollback calls the server too: it must neither stop again nor leave the interrupt set */
  ctx->mem_hard_limit = 0;
  ctx->mem_reclaim_due = true;
  return true;
}

/* at a safe point: whether the session gives its client half back now, after a hard-limit failure or over its soft
 * limit */
bool
session_memory_reclaim_take (bool * after_hard, size_t * used, size_t * soft_limit)
{
  client_session_context *const ctx = csc_current ();

  *after_hard = ctx->mem_reclaim_due;
  *used = csc_memory_bytes (ctx);
  *soft_limit = ctx->mem_soft_limit;
  ctx->mem_reclaim_due = false;
  return *after_hard || (*soft_limit != 0 && *used > *soft_limit);
}

/* over the soft limit, or past 80% of it (near: a CAS process's restart_is_near) */
bool
session_memory_over_soft (bool near)
{
  client_session_context *const ctx = csc_current ();
  const size_t soft = ctx->mem_soft_limit;

  return soft != 0 && csc_memory_bytes (ctx) > (near ? soft / 5 * 4 : soft);
}

/* the server is at max_server_memory_size and the session's user is outside the DBA group */
bool
session_memory_server_refuses (int *used_mb, int *limit_mb)
{
  return session_server_memory_refuses (used_mb, limit_mb) && !au_is_dba_group_member (Au_user);
}

/* the crash handler: no in-process request of this thread is open, so it runs the client half */
bool
fold_in_client_half (void)
{
  return fold_request_depth == 0;
}
#endif /* SERVER_MODE */

static THREAD_ENTRY *
enter_server (int request)
{
#if defined (SERVER_MODE)
  /* the stub of a request a failing statement may not send asks STMT_FAIL_REFUSES right before it enters */
  assert (request < 0 || fold_stmt_fail_asked == request || stmt_fail_lets_through (request));
#if !defined (NDEBUG)
  fold_stmt_fail_asked = -1;
#endif
#endif
  enter_server_no_thread_entry ();
#if defined (SERVER_MODE)
  er_stmt_fail_server_enter ();
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();

  if (csc_bracket_is_active ())
    {
      client_session_context *const ctx = csc_current ();

      /* a session over APPL_SERVER_MAX_SIZE_HARD_LIMIT stops its statement at any server call: the interrupt ends the
       * server's work, and the CAS speaker answers ER_SESSION_MEMORY_HARD_LIMIT (cas_server_memory_hard_reply) */
      if (ctx->mem_hard_limit != 0 && !ctx->mem_hard_hit)
	{
	  const size_t used = csc_memory_bytes (ctx);

	  if (used > ctx->mem_hard_limit)
	    {
	      ctx->mem_hard_hit = true;
	      ctx->mem_hard_used = used;
	      (void) logtb_set_tran_index_interrupt (thread_p, thread_p->tran_index, true);
	    }
	}
    }

  if (fold_request_depth++ == 0)
    {
      /* what a request off the wire starts with: the state of a worker a task recycled, and
       * css_internal_request_handler's css_set_thread_info */
      thread_p->m_status = cubthread::entry::status::TS_RUN;
      thread_p->in_process_request = true;
      /* not the resume status of a wait in the session's last request (or the last session on this entry): a log
       * writer reads THREAD_RESUME_DUE_TO_INTERRUPT left there as an interrupt of its own wait */
      thread_p->resume_status = THREAD_RESUME_NONE;
      memset (&thread_p->event_stats, 0, sizeof (thread_p->event_stats));
      css_set_thread_info (thread_p, thread_p->client_id, thread_p->rid, thread_p->tran_index, request);
      fold_request_slot_pool = css_request_slot_enter (thread_p);
    }
  else
    {
      /* a callback's request: off the wire it has a worker of its own */
      lock_nested_request_begin (thread_p);
    }
  net_server_request_begin (thread_p, request);
  fold_unasked_request = net_server_request_needs_dba (request) ? request : -1;
  /* csql's histogram counts the client's requests */
  cubconn::adoption::registry_histogram_stub_begin (request);

  if (fold_exec_token_depth > 0)
    {
      fold_exec_token_depth++;
    }
  else if (thread_p->exec_token == NULL)
    {
      logtb_exec_begin (thread_p);
      if (thread_p->exec_token != NULL)
	{
	  fold_exec_token_depth = 1;
	}
    }

  /* a CS client asks this of its next request with NET_HEADER_FLAG_INVALIDATE_SNAPSHOT (see net_server_request) */
  if (tm_Tran_invalidate_snapshot)
    {
      (void) logtb_invalidate_snapshot_data (thread_p);
      tm_Tran_invalidate_snapshot = 0;
    }
  return thread_p;
#else
  return thread_get_thread_entry_info ();
#endif
}

//
// exit_server_no_thread_entry () - exit server mode without getting a thread entry (e.g. when "starting" server).
//
static void
exit_server_no_thread_entry (void)
{
#if defined (SA_MODE)
  if ((db_on_server - 1) == 0 && private_heap_id != 0)
    {
      db_clear_private_heap (NULL, private_heap_id);
    }
#endif
  er_restore_last_error ();
  db_on_server--;
}

//
// exit_server () - exit server mode simulation
//
// thread_ref (in) : reference to thread entry used to enter server mode
//
static void
exit_server (const THREAD_ENTRY & thread_ref, bool aborted)
{
#if defined (SERVER_MODE)
  /* a CS client gets a failed request's error through return_error_to_client, which first rolls back a transaction
   * the request left to be aborted; not once more when the request ended it as an abort itself (aborted) */
  if (er_errid () != NO_ERROR)
    {
      int errid;

      (void) abort_tran_on_error (const_cast < THREAD_ENTRY * >(&thread_ref), TRAN_UNACTIVE_UNKNOWN, &errid, aborted);
      if (errid == ER_DB_NO_MODIFICATIONS && thread_ref.conn_entry != NULL)
	{
	  /* as return_error_to_client: the reset table closes a normal client on a standby at its next boundary */
	  thread_ref.conn_entry->reset_on_commit = true;
	}
      /* the client got the error in the reply and logged it in its own log */
      er_log_returned ();
    }
  er_stmt_fail_server_exit ();
#else
  (void) thread_ref;		// not really used; just to force caller declare obtain thread entry
  (void) aborted;
#endif

  exit_server_no_thread_entry ();

#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = const_cast < THREAD_ENTRY * >(&thread_ref);
  const bool outermost = fold_request_depth == 1;

  cubconn::adoption::registry_histogram_stub_end ();

  /* the stub of a request for a DBA client runs RETURN_IF_AUTHORIZATION_REFUSED before its work */
  assert (fold_unasked_request < 0);
  fold_unasked_request = -1;

  /* the end of a request off the wire, in the order of net_server_request and css_internal_request_handler; a
   * callback's request ends inside the one that raised it, whose pages and private memory stay */
  thread_p->pop_resource_tracks ();
  if (outermost)
    {
      /* defence code: let other threads continue. */
      pgbuf_unfix_all (thread_p);
    }
  if (fold_exec_token_depth > 0 && --fold_exec_token_depth == 0)
    {
      logtb_exec_end (thread_p);
    }
  --fold_request_depth;
  if (outermost)
    {
      db_clear_private_heap (thread_p, 0);
      /* no statement's account outlives the request (entry_manager::recycle_context ()) */
      rtmem_heap_bind_account (thread_p->private_heap_id, NULL);
#if defined (CUBRID_UNIT_TEST_ENABLED)
      bridge_request_end_heap_footprint (thread_p);
#endif
      lock_deferred_wake_on_request_end (thread_p);
      css_set_thread_info (thread_p, thread_p->client_id, thread_p->rid, thread_p->tran_index, -1);
      css_request_slot_leave (thread_p, fold_request_slot_pool);
      fold_request_slot_pool = NULL;
      /* no request runs on this thread: as a worker between two tasks */
      thread_p->m_status = cubthread::entry::status::TS_FREE;
      thread_p->in_process_request = false;
    }
  else
    {
      lock_nested_request_end (thread_p);
    }
#endif
}

/*
 * failed_state_error () - the error a CS client has after a reply whose transaction state says the request failed
 *
 * Note: the server sends its error along with such a state (return_error_to_client) even when it set none, and the
 *       client's er_set_area_error () makes that one ER_FAILED. The callers (tran_commit, tm_2pc_prepare) take the
 *       error from er_errid ().
 */
static void
failed_state_error (void)
{
#if defined (SERVER_MODE)
  if (er_errid () == NO_ERROR)
    {
      OR_ALIGNED_BUF (1024) a_buffer;
      int length = 1024;

      (void) er_set_area_error (er_get_area_error (OR_ALIGNED_BUF_START (a_buffer), &length));
    }
#endif
}

#if defined (SERVER_MODE)
/*
 * callback_request_scope - a request that can call back the client half: what a callback caches and rolls back is freed
 *   at the callback's end when it was cached after the request began (ws_free_deferred_since (), method_dispatch ())
 */
// *INDENT-OFF*
class callback_request_scope
{
  public:
    callback_request_scope ()
      : m_ctx (csc_current ())
      , m_outer (m_ctx->callback_request_no)
    {
      m_ctx->callback_request_no = ws_begin_request ();
    }

    ~callback_request_scope ()
    {
      m_ctx->callback_request_no = m_outer;
    }

  private:
    client_session_context *m_ctx;
    unsigned int m_outer;
};
// *INDENT-ON*
#endif /* SERVER_MODE */

#if defined (SERVER_MODE)
/*
 * modification_is_refused () - the check net_server_request makes before a request marked CHECK_DB_MODIFICATION
 *
 * return : true when the transaction may not write; ER_LOG_2PC_PREPARED_ONLY_END or ER_DB_NO_MODIFICATIONS is set,
 *          and exit_server rolls back
 *
 * thread_p (in) : the thread that entered the server half
 */
static bool
modification_is_refused (THREAD_ENTRY * thread_p)
{
  int error;

  /* net_server_request refuses such a request in a prepared transaction first (CBRD-28900) */
  if (xtran_refuse_in_prepared_tran (thread_p) != NO_ERROR)
    {
      return true;
    }
  CHECK_MODIFICATION_NO_RETURN (thread_p, error);
  return error != NO_ERROR;
}

#define RETURN_IF_MODIFICATION_REFUSED(thread_p, ret) \
  do \
    { \
      if (modification_is_refused (thread_p)) \
	{ \
	  exit_server (*(thread_p)); \
	  return ret; \
	} \
    } \
  while (0)

/* the check net_server_request makes before a request marked CHECK_AUTHORIZATION, for the request enter_server
 * entered: a client that is not DBA gets ER_AU_DBA_ONLY */
#define RETURN_IF_AUTHORIZATION_REFUSED(thread_p, ret) \
  do \
    { \
      const int request_ = fold_unasked_request; \
      fold_unasked_request = -1; \
      if (request_ >= 0 && net_server_request_is_refused ((thread_p), request_)) \
	{ \
	  exit_server (*(thread_p)); \
	  return ret; \
	} \
    } \
  while (0)

/*
 * stmt_fail_lets_through () - may the request be entered by a statement that has to fail (CBRD-27549)
 *
 * return : true or false
 *
 * request (in) : the request a stub is about to enter
 *
 * Note: these requests only undo, clean up or restore what the failing statement set up, or end the connection.
 *       Refusing them would leave a savepoint not rolled back, a query or a session setting behind on the server.
 *       NET_SERVER_LC_DELETE_CLASSNAME is left out: the partial abort of the statement drops a class name it
 *       reserved, while a name deleted before that is taken by the abort for a class that existed.
 */
static bool
stmt_fail_lets_through (int request)
{
  switch (request)
    {
    case NET_SERVER_TM_SERVER_ABORT:
    case NET_SERVER_TM_SERVER_PARTIAL_ABORT:
    case NET_SERVER_QM_QUERY_END:
    case NET_SERVER_QM_QUERY_DROP_CLONES:
    case NET_SERVER_LOG_RESET_WAIT_MSECS:
    case NET_SERVER_LOG_RESET_ISOLATION:
    case NET_SERVER_LOG_SET_INTERRUPT:
      /* the statement turned the replication log off on the server; turning it back on restores it */
    case NET_SERVER_LOG_SET_SUPPRESS_REPL_ON_TRANSACTION:
      /* an insert that failed takes back the last insert id it set in the session */
    case NET_SERVER_SES_RESET_CUR_INSERT_ID:
      /* a PREPARE that failed drops the earlier statement of its name, so that EXECUTE does not run that one */
    case NET_SERVER_SES_DELETE_PREPARED_STATEMENT:
    case NET_SERVER_TDES_RESET_QUERY_START_INFO:
    case NET_SERVER_LC_DEMOTE_CLASS_LOCK:
    case NET_SERVER_HEAP_DESTROY_WHEN_NEW:
    case NET_SERVER_BO_UNREGISTER_CLIENT:
    case NET_SERVER_SES_END_SESSION:
    case NET_SERVER_PING:
    case NET_SERVER_LD_INTERRUPT:
    case NET_SERVER_LD_DESTROY:
      /* an upload given up is dropped and undone to its savepoint; a download handle is let go */
    case NET_SERVER_STREAM_ABORT:
    case NET_SERVER_STREAM_RELEASE:
      return true;

    default:
      return false;
    }
}

/*
 * stmt_fail_refuse () - refuse a request of a statement that has to fail (CBRD-27549)
 *
 * return : true when the request is refused; the marked error is then the current error
 *
 * request (in) : the request the stub is about to enter
 *
 * Note: the check a CS client makes before it sends a request. A lock timeout, an interrupt or a deadlock victim may
 *       have been cleared by the code that got it. Whatever the statement would ask after it must not reach the
 *       server: the server undid only the request that failed, or rolled the whole transaction back and would run
 *       the rest in a new one.
 */
static bool
stmt_fail_refuse (int request)
{
  if (stmt_fail_lets_through (request))
    {
      return false;
    }

#if !defined (NDEBUG)
  fold_stmt_fail_asked = -1;	/* the refused request does not enter */
#endif
  (void) er_stmt_fail_raise ();
  return true;
}

#if !defined (NDEBUG)
#define STMT_FAIL_ASKED(request) (fold_stmt_fail_asked = (request))
#else
#define STMT_FAIL_ASKED(request) ((void) 0)
#endif

/* every stub asks this right before enter_server; a statement that has to fail is marked rarely, and the request
 * goes in on one thread-local read */
#define STMT_FAIL_REFUSES(request) \
  (STMT_FAIL_ASKED (request), unlikely (er_stmt_fail_blocks_request ()) && stmt_fail_refuse (request))

#define RETURN_IF_STMT_FAIL_REFUSED(request, ret) \
  do \
    { \
      if (STMT_FAIL_REFUSES (request)) \
	{ \
	  return ret; \
	} \
    } \
  while (0)
#else
#define RETURN_IF_MODIFICATION_REFUSED(thread_p, ret)
#define RETURN_IF_AUTHORIZATION_REFUSED(thread_p, ret)
#define STMT_FAIL_REFUSES(request) false
#define RETURN_IF_STMT_FAIL_REFUSED(request, ret)
#endif


/*
 * locator_fetch -
 *
 * return:
 *
 *   oidp(in):
 *   chn(in):
 *   lock(in):
 *   fetch_type(in): fetch version type
 *   class_oid(in):
 *   class_chn(in):
 *   prefetch(in):
 *   fetch_copyarea(in):
 */
int
locator_fetch (OID * oidp, int chn, LOCK lock, LC_FETCH_VERSION_TYPE fetch_version_type, OID * class_oid, int class_chn,
	       int prefetch, LC_COPYAREA ** fetch_copyarea)
{
  int success = ER_FAILED;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_FETCH))
    {
      *fetch_copyarea = NULL;
      return ER_FAILED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_FETCH);

  success =
    xlocator_fetch (thread_p, oidp, chn, lock, fetch_version_type, fetch_version_type, class_oid, class_chn, prefetch,
		    fetch_copyarea);

  exit_server (*thread_p);

  return success;
}

/*
 * locator_get_class -
 *
 * return:
 *
 *   class_oid(in):
 *   class_chn(in):
 *   oid(in):
 *   lock(in):
 *   prefetching(in):
 *   fetch_copyarea(in):
 *
 * NOTE:
 */
int
locator_get_class (OID * class_oid, int class_chn, const OID * oid, LOCK lock, int prefetching,
		   LC_COPYAREA ** fetch_copyarea)
{
  int success = ER_FAILED;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_GET_CLASS))
    {
      *fetch_copyarea = NULL;
      return ER_FAILED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_GET_CLASS);

  success = xlocator_get_class (thread_p, class_oid, class_chn, oid, lock, prefetching, fetch_copyarea);

  exit_server (*thread_p);

  return success;
}

/*
 * locator_fetch_all -
 *
 * return:
 *
 *   hfid(in):
 *   lock(in):
 *   fetch_version_type(in): fetch version type
 *   class_oidp(in):
 *   nobjects(in):
 *   nfetched(in):
 *   last_oidp(in):
 *   fetch_copyarea(in):
 *
 * NOTE:
 */
int
locator_fetch_all (const HFID * hfid, LOCK * lock, LC_FETCH_VERSION_TYPE fetch_version_type, OID * class_oidp,
		   int *nobjects, int *nfetched, OID * last_oidp, LC_COPYAREA ** fetch_copyarea,
		   int request_pages, int nparallel_process, int nparallel_process_idx, int read_ahead_sectors,
		   bool keep_oos_locators)
{
  int success = ER_FAILED;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_FETCHALL))
    {
      *fetch_copyarea = NULL;
      return ER_FAILED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_FETCHALL);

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

  success =
    xlocator_fetch_all (thread_p, hfid, lock, fetch_version_type, class_oidp, nobjects, nfetched, last_oidp,
			fetch_copyarea, request_pages, nparallel_process >= 1, read_ahead_sectors, keep_oos_locators);

  if (nparallel_process > 1)
    {
      thread_p->_unload_cnt_parallel_process = NO_UNLOAD_PARALLEL_PROCESSIING;
      thread_p->_unload_parallel_process_idx = NO_UNLOAD_PARALLEL_PROCESSIING;
    }

  exit_server (*thread_p);

  return success;
}

/*
 * locator_does_exist -
 *
 * return:
 *
 *   oidp(in):
 *   chn(in):
 *   lock(in):
 *   class_oid(in):
 *   class_chn(in):
 *   need_fetching(in):
 *   prefetch(in):
 *   fetch_copyarea(in):
 *
 * NOTE:
 */
int
locator_does_exist (OID * oidp, int chn, LOCK lock, OID * class_oid, int class_chn, int need_fetching, int prefetch,
		    LC_COPYAREA ** fetch_copyarea, LC_FETCH_VERSION_TYPE fetch_version_type)
{
  int success = ER_FAILED;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_DOESEXIST))
    {
      if (fetch_copyarea != NULL)
	{
	  *fetch_copyarea = NULL;
	}
      return LC_ERROR;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_DOESEXIST);

  success =
    xlocator_does_exist (thread_p, oidp, chn, lock, fetch_version_type, class_oid, class_chn, need_fetching, prefetch,
			 fetch_copyarea);

  exit_server (*thread_p);

  return success;
}

/*
 * locator_notify_isolation_incons -
 *
 * return:
 *
 *   synch_copyarea(in):
 *
 * NOTE:
 */
int
locator_notify_isolation_incons (LC_COPYAREA ** synch_copyarea)
{
  int success = ER_FAILED;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_NOTIFY_ISOLATION_INCONS))
    {
      *synch_copyarea = NULL;
      return ER_FAILED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_NOTIFY_ISOLATION_INCONS);

  success = xlocator_notify_isolation_incons (thread_p, synch_copyarea);

  exit_server (*thread_p);

  return success;
}

/*
 * locator_repl_force - flush copy area containing replication objects and receive error occurred in server
 *
 * return:
 *
 *   copy_area(in):
 *   reply_copy_area(out):
 *
 * NOTE:
 */
int
locator_repl_force (LC_COPYAREA * copy_area, LC_COPYAREA ** reply_copy_area)
{
#if   defined (SERVER_MODE)
  LC_COPYAREA_MANYOBJS *mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (copy_area);
  LC_COPYAREA *copy_area_clone;
  char *reply_content_ptr = NULL;
  int error_code;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_REPL_FORCE, er_errid ());

  /* the objects are put back as they were after the server worked on them: with a connection it works on its own
   * copy. It reports the errors of the objects in an area that has OR_INT_SIZE more for each. */
  copy_area_clone = locator_allocate_copy_area_by_length (copy_area->length);
  if (copy_area_clone == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memcpy (copy_area_clone->mem, copy_area->mem, copy_area->length);

  *reply_copy_area =
    locator_recv_allocate_copyarea (mobjs->num_objs, &reply_content_ptr,
				    copy_area->length + OR_INT_SIZE * mobjs->num_objs);
  if (*reply_copy_area == NULL)
    {
      locator_free_copy_area (copy_area_clone);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  LC_MANYOBJS_PTR_IN_COPYAREA (*reply_copy_area)->num_objs = 0;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_REPL_FORCE);

  if (modification_is_refused (thread_p))
    {
      error_code = er_errid ();
    }
  else
    {
      error_code = xlocator_repl_force (thread_p, copy_area, reply_copy_area);
    }

  exit_server (*thread_p);

  memcpy (copy_area->mem, copy_area_clone->mem, copy_area->length);
  locator_free_copy_area (copy_area_clone);
  if (*reply_copy_area != NULL && LC_MANYOBJS_PTR_IN_COPYAREA (*reply_copy_area)->num_objs == 0)
    {
      locator_free_copy_area (*reply_copy_area);
      *reply_copy_area = NULL;
    }

  return error_code;
#else /* !SERVER_MODE */
  /* Not allowed in SA_MODE */
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * locator_force -
 *
 * return:
 *
 *   copy_area(in):
 *
 * NOTE:
 */
int
locator_force (LC_COPYAREA * copy_area, int num_ignore_error_list, int *ignore_error_list, int content_size)
{
  int error_code = ER_FAILED;
  LC_COPYAREA *copy_area_clone;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_FORCE))
    {
      /* the flag is off after the call, as when the request runs */
      LC_COPYAREA_MANYOBJS *mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (copy_area);
      if (locator_manyobj_flag_is_set (mobjs, START_MULTI_UPDATE))
	{
	  locator_manyobj_flag_remove (mobjs, START_MULTI_UPDATE);
	}
      return ER_FAILED;
    }

  /* If xlocator_force returns error, the original copy_area should not be changed. So copy_area_clone will be used. */
  copy_area_clone = locator_allocate_copy_area_by_length (copy_area->length);
  if (copy_area_clone == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  memcpy (copy_area_clone->mem, copy_area->mem, copy_area->length);

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_FORCE);

#if defined (SERVER_MODE)
  if (modification_is_refused (thread_p))
    {
      error_code = er_errid ();
    }
  else
#endif
    {
      error_code = xtran_refuse_in_prepared_tran (thread_p);
      if (error_code == NO_ERROR)
	{
	  error_code = xlocator_force (thread_p, copy_area, num_ignore_error_list, ignore_error_list);
	}
    }

  exit_server (*thread_p);

  /* unset start_multi_update flag after first request containing it set */
  LC_COPYAREA_MANYOBJS *mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (copy_area);
  if (locator_manyobj_flag_is_set (mobjs, START_MULTI_UPDATE))
    {
      locator_manyobj_flag_remove (mobjs, START_MULTI_UPDATE);
    }

  if (error_code != NO_ERROR)
    {
      /* Restore copy_area */
      memcpy (copy_area->mem, copy_area_clone->mem, copy_area->length);
    }

  locator_free_copy_area (copy_area_clone);

  return error_code;
}

/*
 * locator_fetch_lockset -
 *
 * return:
 *
 *   lockset(in):
 *   fetch_copyarea(in):
 *
 * NOTE:
 */
int
locator_fetch_lockset (LC_LOCKSET * lockset, LC_COPYAREA ** fetch_copyarea)
{
  int success = ER_FAILED;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_FETCH_LOCKSET))
    {
      *fetch_copyarea = NULL;
      lockset->first_fetch_lockset_call = false;
      return ER_FAILED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_FETCH_LOCKSET);

  success = xlocator_fetch_lockset (thread_p, lockset, fetch_copyarea);

  exit_server (*thread_p);

  return success;
}

/*
 * locator_fetch_all_reference_lockset -
 *
 * return:
 *
 *   oid(in):
 *   chn(in):
 *   class_oid(in):
 *   class_chn(in):
 *   lock(in):
 *   quit_on_errors(in):
 *   prune_level(in):
 *   lockset(in):
 *   fetch_copyarea(in):
 *
 * NOTE:
 */
int
locator_fetch_all_reference_lockset (OID * oid, int chn, OID * class_oid, int class_chn, LOCK lock, int quit_on_errors,
				     int prune_level, LC_LOCKSET ** lockset, LC_COPYAREA ** fetch_copyarea)
{
  int success = ER_FAILED;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_FETCH_ALLREFS_LOCKSET))
    {
      *lockset = NULL;
      *fetch_copyarea = NULL;
      return ER_FAILED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_FETCH_ALLREFS_LOCKSET);

  success =
    xlocator_fetch_all_reference_lockset (thread_p, oid, chn, class_oid, class_chn, lock, quit_on_errors, prune_level,
					  lockset, fetch_copyarea);

  exit_server (*thread_p);

  return success;
}

/*
 * locator_find_class_oid -
 *
 * return:
 *
 *   class_name(in):
 *   class_oid(in):
 *   lock(in):
 *
 * NOTE:
 */
LC_FIND_CLASSNAME
locator_find_class_oid (const char *class_name, OID * class_oid, LOCK lock)
{
  LC_FIND_CLASSNAME found = LC_CLASSNAME_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_FIND_CLASSOID, LC_CLASSNAME_ERROR);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_FIND_CLASSOID);

  found = xlocator_find_class_oid (thread_p, class_name, class_oid, lock);

  exit_server (*thread_p);

  return found;
}

/*
 * locator_reserve_class_names -
 *
 * return:
 *
 *   num_classes(in)
 *   class_names(in):
 *   class_oids(in):
 *
 * NOTE:
 */
LC_FIND_CLASSNAME
locator_reserve_class_names (const int num_classes, const char **class_names, OID * class_oids)
{
  LC_FIND_CLASSNAME reserved = LC_CLASSNAME_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_RESERVE_CLASSNAME, LC_CLASSNAME_ERROR);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_RESERVE_CLASSNAME);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, LC_CLASSNAME_ERROR);

  reserved = xlocator_reserve_class_names (thread_p, num_classes, class_names, class_oids);

  exit_server (*thread_p);

  return reserved;
}

/*
 * locator_get_reserved_class_name_oid () - Get OID of reserved class.
 *
 * return	   : Error code.
 * classname (in)  : Class name.
 * class_oid (out) : Class OID.
 */
int
locator_get_reserved_class_name_oid (const char *classname, OID * class_oid)
{
  int is_reserved;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_RESERVE_CLASSNAME_GET_OID))
    {
      OID_SET_NULL (class_oid);
      return er_errid ();
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_RESERVE_CLASSNAME_GET_OID);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_DB_NO_MODIFICATIONS);

  is_reserved = xlocator_get_reserved_class_name_oid (thread_p, classname, class_oid);

  exit_server (*thread_p);

  return is_reserved;
}

/*
 * locator_delete_class_name -
 *
 * return:
 *
 *   class_name(in):
 *
 * NOTE:
 */
LC_FIND_CLASSNAME
locator_delete_class_name (const char *class_name)
{
  LC_FIND_CLASSNAME deleted = LC_CLASSNAME_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_DELETE_CLASSNAME, LC_CLASSNAME_ERROR);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_DELETE_CLASSNAME);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, LC_CLASSNAME_ERROR);

  deleted = xlocator_delete_class_name (thread_p, class_name);

  exit_server (*thread_p);

  return deleted;
}

/*
 * locator_rename_class_name -
 *
 * return:
 *
 *   old_name(in):
 *   new_name(in):
 *   class_oid(in):
 *
 * NOTE:
 */
LC_FIND_CLASSNAME
locator_rename_class_name (const char *old_name, const char *new_name, OID * class_oid)
{
  LC_FIND_CLASSNAME renamed = LC_CLASSNAME_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_RENAME_CLASSNAME, LC_CLASSNAME_ERROR);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_RENAME_CLASSNAME);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, LC_CLASSNAME_ERROR);

  renamed = xlocator_rename_class_name (thread_p, old_name, new_name, class_oid);

  exit_server (*thread_p);

  return renamed;
}

/*
 * locator_assign_oid -
 *
 * return:
 *
 *   hfid(in):
 *   perm_oid(in):
 *   expected_length(in):
 *   class_oid(in):
 *   class_name(in):
 *
 * NOTE:
 */
int
locator_assign_oid (const HFID * hfid, OID * perm_oid, int expected_length, OID * class_oid, const char *class_name)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_ASSIGN_OID, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_ASSIGN_OID);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xlocator_assign_oid (thread_p, hfid, perm_oid, expected_length, class_oid, class_name);

  exit_server (*thread_p);

  return success;
}

/*
 * locator_assign_oid_batch -
 *
 * return:
 *
 *   oidset(in):
 *
 * NOTE:
 */
int
locator_assign_oid_batch (LC_OIDSET * oidset)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_ASSIGN_OID_BATCH, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_ASSIGN_OID_BATCH);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xlocator_assign_oid_batch (thread_p, oidset);

  exit_server (*thread_p);

  return (success);
}

/*
 * locator_find_lockhint_class_oids -
 *
 * return:
 *
 *   num_classes(in):
 *   many_classnames(in):
 *   many_locks(in):
 *   many_need_subclasses(in):
 *   many_flags(in):
 *   guessed_class_oids(in):
 *   guessed_class_chns(in):
 *   quit_on_errors(in):
 *   lock_rr_tran(in):
 *   lockhint(in):
 *   fetch_copyarea(in):
 *
 * NOTE:
 */
LC_FIND_CLASSNAME
locator_find_lockhint_class_oids (int num_classes, const char **many_classnames, LOCK * many_locks,
				  int *many_need_subclasses, LC_PREFETCH_FLAGS * many_flags, OID * guessed_class_oids,
				  int *guessed_class_chns, int quit_on_errors, LOCK lock_rr_tran,
				  LC_LOCKHINT ** lockhint, LC_COPYAREA ** fetch_copyarea)
{
  LC_FIND_CLASSNAME allfind = LC_CLASSNAME_ERROR;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_FIND_LOCKHINT_CLASSOIDS))
    {
      *lockhint = NULL;
      *fetch_copyarea = NULL;
      return LC_CLASSNAME_ERROR;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_FIND_LOCKHINT_CLASSOIDS);

  allfind =
    xlocator_find_lockhint_class_oids (thread_p, num_classes, many_classnames, many_locks, many_need_subclasses,
				       many_flags, guessed_class_oids, guessed_class_chns, quit_on_errors, lockhint,
				       fetch_copyarea);

#if defined (SERVER_MODE)
  /* the RR transaction lock rides this request on the wire path (see slocator_find_lockhint_class_oids), which rolls
   * a deadlock victim back before it; here exit_server does, so a victim must not take (and wait for) the lock */
  if (lock_rr_tran != NULL_LOCK && er_errid () != ER_LK_UNILATERALLY_ABORTED
      && LOG_FIND_CURRENT_TDES (thread_p)->tran_abort_reason == TRAN_NORMAL
      && xtran_lock_rep_read (thread_p, lock_rr_tran) != NO_ERROR)
    {
      /* the whole hint fails with the error of the lock */
      allfind = LC_CLASSNAME_ERROR;
    }
  if (lock_rr_tran != NULL_LOCK && allfind == LC_CLASSNAME_EXIST)
    {
      tm_Tran_rep_read_lock = lock_rr_tran;
    }

  /* the authorization epoch of the transaction's view, which a CS client gets with this reply (CBRD-28724) */
  {
    bool auth_own_change = false;

    tm_Tran_auth_epoch = logtb_get_auth_epoch_of_view (thread_p, &auth_own_change);
    tm_Tran_auth_own_change = tm_Tran_auth_own_change || auth_own_change;
  }
#endif /* SERVER_MODE */

  exit_server (*thread_p);

  return allfind;
}

/*
 * locator_fetch_lockhint_classes -
 *
 * return:
 *
 *   lockhint(in):
 *   fetch_copyarea(in):
 *
 * NOTE:
 */
int
locator_fetch_lockhint_classes (LC_LOCKHINT * lockhint, LC_COPYAREA ** fetch_copyarea)
{
  int success = ER_FAILED;

  if (STMT_FAIL_REFUSES (NET_SERVER_LC_FETCH_LOCKHINT_CLASSES))
    {
      *fetch_copyarea = NULL;
      lockhint->first_fetch_lockhint_call = false;
      return ER_FAILED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_FETCH_LOCKHINT_CLASSES);

  success = xlocator_fetch_lockhint_classes (thread_p, lockhint, fetch_copyarea);

  exit_server (*thread_p);

  return success;
}

/*
 * heap_create -
 *
 * return:
 *
 *   hfid(in):
 *   class_oid(in):
 *   reuse_oid(in):
 *
 * NOTE:
 */
int
heap_create (HFID * hfid, const OID * class_oid, bool reuse_oid)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_HEAP_CREATE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_HEAP_CREATE);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xheap_create (thread_p, hfid, class_oid, reuse_oid);

  exit_server (*thread_p);

  return success;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * heap_destroy -
 *
 * return:
 *
 *   hfid(in):
 *
 * NOTE:
 */
int
heap_destroy (const HFID * hfid)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_HEAP_DESTROY, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_HEAP_DESTROY);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xheap_destroy (thread_p, hfid, NULL);

  exit_server (*thread_p);

  return success;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * heap_destroy_newly_created -
 *
 * return:
 *
 *   hfid(in):
 *
 * NOTE:
 */
int
heap_destroy_newly_created (const HFID * hfid, const OID * class_oid)
{
  int success = ER_FAILED;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_HEAP_DESTROY_WHEN_NEW);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xheap_destroy_newly_created (thread_p, hfid, class_oid);

  exit_server (*thread_p);

  return success;
}

/*
 * heap_get_class_num_objects_pages -
 *
 * return:
 *
 *   hfid(in):
 *   approximation(in):
 *   nobjs(in):
 *   npages(in):
 *
 * NOTE:
 */
int
heap_get_class_num_objects_pages (HFID * hfid, int approximation, int *nobjs, int *npages)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_HEAP_GET_CLASS_NOBJS_AND_NPAGES, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_HEAP_GET_CLASS_NOBJS_AND_NPAGES);

  success = xheap_get_class_num_objects_pages (thread_p, hfid, approximation, nobjs, npages);

  exit_server (*thread_p);

  return success;
}

/*
 * heap_has_instance -
 *
 * return:
 *
 *   hfid(in):
 *   class_oid(in):
 *   has_visible_instance(in): true if we need to check for a visible record
 *
 * NOTE:
 */
int
heap_has_instance (HFID * hfid, OID * class_oid, int has_visible_instance)
{
  int r = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_HEAP_HAS_INSTANCE, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_HEAP_HAS_INSTANCE);
  r = xheap_has_instance (thread_p, hfid, class_oid, has_visible_instance);
  exit_server (*thread_p);

  return r;
}

#if defined (SA_MODE)
/*
 * boot_compact_rewrite_instance - rewrite an instance in the last representation of its class, for the standalone
 *				   compactdb
 *
 * return: NO_ERROR or error code
 *
 *   hfid(in): the heap of the class
 *   class_oid(in): the class of the instance
 *   oid(in): the instance
 *
 * NOTE: Entering the server makes the attribute layer read every object reference, also one in a collection, as an
 *	 OID, so that the rewrite sets a reference to a deleted object to NULL.
 */
int
boot_compact_rewrite_instance (const HFID * hfid, OID * class_oid, OID * oid)
{
  int error;

  THREAD_ENTRY *thread_p = enter_server ();

  error = xboot_compact_rewrite_instance (thread_p, hfid, class_oid, oid);

  exit_server (*thread_p);

  return error;
}
#endif /* SA_MODE */

/*
 * heap_reclaim_addresses -
 *
 * return:
 *
 *   hfid(in):
 *   reclaim_mvcc_next_versions(in):
 *
 * NOTE:
 */
int
heap_reclaim_addresses (const HFID * hfid)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_HEAP_RECLAIM_ADDRESSES, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_HEAP_RECLAIM_ADDRESSES);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xheap_reclaim_addresses (thread_p, hfid);

  exit_server (*thread_p);

  return success;
}

/*
 * heap_get_maxslotted_reclength -
 *
 * return:
 *
 *   maxslotted_reclength(out):
 *
 * NOTE:
 */
int
heap_get_maxslotted_reclength (int &maxslotted_reclength)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_HEAP_GET_MAXSLOTTED_RECLENGTH, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_HEAP_GET_MAXSLOTTED_RECLENGTH);

  success = xheap_get_maxslotted_reclength (maxslotted_reclength);

  exit_server (*thread_p);

  return success;
}

/*
 * file_apply_tde_to_class_files -
 *
 * return:
 *
 *   class_oid(in):
 *
 * NOTE:
 */
int
file_apply_tde_to_class_files (const OID * class_oid)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_FILE_APPLY_TDE_TO_CLASS_FILES, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_FILE_APPLY_TDE_TO_CLASS_FILES);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xfile_apply_tde_to_class_files (thread_p, class_oid);

  exit_server (*thread_p);

  return success;
}

#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
/*
 * tde_get_data_keys -
 *
 * return:
 *
 *   dks(out):
 *
 * NOTE:
 */
int
tde_get_data_keys ()
{
  return NO_ERROR;
}
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */

/*
 * tde_is_loaded -
 *
 * return:
 *
 */
int
tde_is_loaded (int *is_loaded)
{

  *is_loaded = tde_is_loaded ();

  return NO_ERROR;
}

/*
 * tde_get_mk_file_path -
 *
 * return:
 *
 *   dks(out):
 *
 * NOTE:
 */
int
tde_get_mk_file_path (char *mk_path)
{
  tde_make_keys_file_fullname (mk_path, boot_db_full_name (), false);
  return NO_ERROR;
}

/*
 * tde_get_set_mk_info -
 *
 * return:
 *
 *   dks(out):
 *
 * NOTE:
 */
int
tde_get_mk_info (int *mk_index, time_t * created_time, time_t * set_time)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TDE_GET_MK_INFO, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TDE_GET_MK_INFO);

  success = xtde_get_mk_info (thread_p, mk_index, created_time, set_time);

  exit_server (*thread_p);

  return success;
}

/*
 * tde_change_mk_server -
 *
 * return:
 *
 *   dks(out):
 *
 * NOTE:
 */
int
tde_change_mk_on_server (int mk_index)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TDE_CHANGE_MK_ON_SERVER, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TDE_CHANGE_MK_ON_SERVER);

  success = xtde_change_mk_without_flock (thread_p, mk_index);

  exit_server (*thread_p);

  return success;
}

/*
 * disk_get_total_numpages -
 *
 * return:
 *
 *   volid(in):
 *
 * NOTE:
 */
DKNPAGES
disk_get_total_numpages (VOLID volid)
{
  DKNPAGES npages = 0;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_DISK_TOTALPGS, 0);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_DISK_TOTALPGS);

  npages = xdisk_get_total_numpages (thread_p, volid);

  exit_server (*thread_p);

  return npages;
}

/*
 * disk_get_free_numpages -
 *
 * return:
 *
 *   volid(in):
 *
 * NOTE:
 */
DKNPAGES
disk_get_free_numpages (VOLID volid)
{
  DKNPAGES npages = 0;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_DISK_FREEPGS, 0);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_DISK_FREEPGS);

  npages = xdisk_get_free_numpages (thread_p, volid);

  exit_server (*thread_p);

  return npages;
}

/*
 * disk_get_remarks -
 *
 * return:
 *
 *   volid(in):
 *
 * NOTE:
 */
char *
disk_get_remarks (VOLID volid)
{
  char *remark = NULL;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_DISK_REMARKS, NULL);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_DISK_REMARKS);

  remark = xdisk_get_remarks (thread_p, volid);

  exit_server (*thread_p);

  return remark;
}

/*
 * disk_get_fullname -
 *
 * return:
 *
 *   volid(in):
 *   vol_fullname(in):
 *
 * NOTE:
 */
char *
disk_get_fullname (VOLID volid, char *vol_fullname)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_DISK_VLABEL, NULL);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_DISK_VLABEL);

  vol_fullname = xdisk_get_fullname (thread_p, volid, vol_fullname);

  exit_server (*thread_p);

  return vol_fullname;
}

/*
 * log_reset_wait_msecs -
 *
 * return:
 *
 *   wait_msecs(in):    in milliseconds
 *
 * NOTE:
 */
int
log_reset_wait_msecs (int wait_msecs)
{
  int wait = -1;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_RESET_WAIT_MSECS);

  wait = xlogtb_reset_wait_msecs (thread_p, wait_msecs);

  exit_server (*thread_p);

  return wait;
}

/*
 * log_reset_isolation -
 *
 * return:
 *
 *   isolation(in):
 *
 * NOTE:
 */
int
log_reset_isolation (TRAN_ISOLATION isolation)
{
  int error_code = NO_ERROR;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_RESET_ISOLATION);

  error_code = xlogtb_reset_isolation (thread_p, isolation);

  exit_server (*thread_p);

  return error_code;
}

/*
 * log_set_interrupt -
 *
 * return:
 *
 *   set(in):
 *
 * NOTE:
 */
void
log_set_interrupt (int set)
{
#if defined (SERVER_MODE)
  if (set == 0)
    {
      /* a clear changes the transaction's flag alone: the client half makes it in place, as registry_request_end
       * does, and no request runs for it. It clears only the interrupt the session's cancel set: another
       * transaction's KILL QUERY stays for the session's next request, as with a client process */
      THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();

      logtb_clear_tran_index_cancel (thread_p, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
      return;
    }
#endif

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_SET_INTERRUPT);

  xlogtb_set_interrupt (thread_p, set);

  exit_server (*thread_p);
}

/*
 * log_checkpoint -
 *
 * return:
 *
 * NOTE:
 */
int
log_checkpoint (void)
{
#if defined (SERVER_MODE)
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_CHECKPOINT, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_CHECKPOINT);

  log_wakeup_checkpoint_daemon ();

  exit_server (*thread_p);

  return NO_ERROR;
#else
  /* Cannot run in standalone mode */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "checkpoint");

  return ER_NOT_IN_STANDALONE;
#endif
}

/*
 * log_dump_stat -
 *
 * return:
 *
 *   outfp(in):
 *
 * NOTE:
 */
void
log_dump_stat (FILE * outfp)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_DUMP_STAT,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_DUMP_STAT);

  xlogpb_dump_stat (outfp);

  exit_server (*thread_p);
}

/*
 * log_set_suppress_repl_on_transaction -
 *
 * return:
 *
 *   set(in):
 *
 * NOTE:
 */
int
log_set_suppress_repl_on_transaction (int set)
{
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_SET_SUPPRESS_REPL_ON_TRANSACTION);

  xlogtb_set_suppress_repl_on_transaction (thread_p, set);

  exit_server (*thread_p);

  return NO_ERROR;
}


int
log_supplement_statement (int ddl_type, int objtype, OID * classoid, OID * objoid, const char *stmt_text)
{
#if   defined (SERVER_MODE)
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SUPPLEMENT_STMT, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SUPPLEMENT_STMT);

  int error = xlog_supplement_statement (thread_p, ddl_type, objtype, classoid, objoid, stmt_text);

  exit_server (*thread_p);

  return error;
#else
  return ER_NOT_IN_STANDALONE;
#endif
}

#if defined (SERVER_MODE)
/*
 * qmgr_take_deferred_queries () - take the queries the session deferred (qmgr_end_query) off its list, to end them
 *   return: how many
 *   query_ids(out): DEFERRED_END_QUERIES places
 */
static int
qmgr_take_deferred_queries (QUERY_ID * query_ids)
{
  if (!csc_bracket_is_active ())
    {
      return 0;
    }

  client_session_context *const ctx = csc_current ();
  /* the session registered again since: the server ended those of the old registration */
  const int count = (ctx->end_query_tran_index == tm_Tran_index) ? ctx->deferred_end_query_count : 0;

  memcpy (query_ids, ctx->deferred_end_queries, count * sizeof (QUERY_ID));
  ctx->deferred_end_query_count = 0;
  return count;
}

/*
 * qmgr_end_deferred_queries () - end, inside a request, the queries the session deferred (qmgr_end_query)
 *
 * return: NO_ERROR, or the error of the last query that failed to end (the others are ended all the same)
 */
static int
qmgr_end_deferred_queries (THREAD_ENTRY * thread_p)
{
  int error = NO_ERROR;
  QUERY_ID closed_queries[client_session_context::DEFERRED_END_QUERIES];
  const int count = qmgr_take_deferred_queries (closed_queries);

  for (int i = 0; i < count; i++)
    {
      const int rc = xqmgr_end_query (thread_p, closed_queries[i]);
      if (rc != NO_ERROR)
	{
	  error = rc;
	}
    }
  return error;
}
#endif /* SERVER_MODE */

/*
 * tran_server_commit -
 *
 * return:
 *
 *   retain_lock(in):
 *
 * NOTE:
 */
TRAN_STATE
tran_server_commit (bool retain_lock)
{
  TRAN_STATE tran_state = TRAN_UNACTIVE_UNKNOWN;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_COMMIT, TRAN_UNACTIVE_UNKNOWN);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_COMMIT);

#if defined (SERVER_MODE)
  const bool has_updated = logtb_has_updated (thread_p);

  /* net_server_request refuses the commit of a transaction that wrote and may not write any more; the commit is the
   * decision of a prepared transaction, which the refusal of requests in a prepared transaction lets through */
  if (has_updated)
    {
      int error;

      CHECK_MODIFICATION_NO_RETURN (thread_p, error);
      if (error != NO_ERROR)
	{
	  exit_server (*thread_p);
	  return TRAN_UNACTIVE_UNKNOWN;
	}
    }

  /* the deferred query ends ride the commit, whose outcome they do not change (stran_server_commit) */
  er_stack_push ();
  (void) qmgr_end_deferred_queries (thread_p);
  er_stack_pop ();

  /* an open stream is one statement still running, and nothing commits inside it (stran_server_commit_internal) */
  if (session_has_stream_session (thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "commit inside an open stream session");
      tran_state = TRAN_ACTIVE;
    }
  else
    {
      /* the row count rides the commit request on the wire path (see stran_server_commit) */
      (void) xsession_set_row_count (thread_p, db_get_row_count_cache ());
      tran_state = xtran_server_commit (thread_p, retain_lock);
    }

  /* the reply of a CS commit carries this; its client is reset, and a session is that client */
  if (xtran_should_connection_reset (thread_p, has_updated))
    {
      db_Connect_status = DB_CONNECTION_STATUS_RESET;
    }
#else /* !SERVER_MODE */
  tran_state = xtran_server_commit (thread_p, retain_lock);
#endif /* SERVER_MODE */

  exit_server (*thread_p, tran_state == TRAN_UNACTIVE_ABORTED
	       || tran_state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS);
  if (tran_state != TRAN_UNACTIVE_COMMITTED && tran_state != TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS)
    {
      failed_state_error ();
    }

  return tran_state;
}

/*
 * tran_server_abort -
 *
 * return:
 *
 * NOTE:
 */
TRAN_STATE
tran_server_abort (void)
{
  TRAN_STATE tran_state = TRAN_UNACTIVE_UNKNOWN;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_ABORT);

#if defined (SERVER_MODE)
  const bool has_updated = logtb_has_updated (thread_p);

  /* the transaction ends here, and with it any stream session opened in it (stran_server_abort_internal) */
  session_end_stream_session (thread_p);
  /* the abort ends the transaction's own queries; not a holdable result of an earlier one the session closed */
  er_stack_push ();
  (void) qmgr_end_deferred_queries (thread_p);
  er_stack_pop ();
#endif /* SERVER_MODE */

  tran_state = xtran_server_abort (thread_p);

#if defined (SERVER_MODE)
  if (xtran_should_connection_reset (thread_p, has_updated))
    {
      db_Connect_status = DB_CONNECTION_STATUS_RESET;
    }
#endif /* SERVER_MODE */

  exit_server (*thread_p);

  return tran_state;
}

const char *
tran_get_tranlist_state_name (TRAN_STATE state)
{
  // You should also change the messages:
  // MSGCAT_UTIL_SET_TRANLIST.TRANLIST_MSG_QUERY_INFO_ENTRY, MSGCAT_UTIL_SET_TRANLIST.TRANLIST_MSG_FULL_INFO_ENTRY,
  // MSGCAT_UTIL_SET_TRANLIST.TRANLIST_MSG_SUMMARY_ENTRY and their headings and underscores,
  // when you add a state longer than the current longest, "(COMMITTING)".

  switch (state)
    {
    case TRAN_RECOVERY:
      return "(RECOVERY)";
    case TRAN_ACTIVE:
      return "(ACTIVE)";
    case TRAN_UNACTIVE_COMMITTED:
      return "(COMMITTED)";
    case TRAN_UNACTIVE_WILL_COMMIT:
      return "(COMMITTING)";
    case TRAN_UNACTIVE_COMMITTED_WITH_POSTPONE:
      return "(COMMITTED1)";
    case TRAN_UNACTIVE_TOPOPE_COMMITTED_WITH_POSTPONE:
      return "(COMMITTED3)";
    case TRAN_UNACTIVE_ABORTED:
      return "(ABORTED)";
    case TRAN_UNACTIVE_UNILATERALLY_ABORTED:
      return "(KILLED)";
    case TRAN_UNACTIVE_2PC_PREPARE:
      return "(2PC1)";
    case TRAN_UNACTIVE_2PC_COLLECTING_PARTICIPANT_VOTES:
      return "(2PC2)";
    case TRAN_UNACTIVE_2PC_ABORT_DECISION:
      return "(2PC3)";
    case TRAN_UNACTIVE_2PC_COMMIT_DECISION:
      return "(2PC4)";
    case TRAN_UNACTIVE_COMMITTED_INFORMING_PARTICIPANTS:
      return "(COMMITTED5)";
    case TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS:
      return "(ABORTED3)";
    case TRAN_UNACTIVE_UNKNOWN:
    default:
      return "(UNKNOWN)";
    }

  return "(UNKNOWN)";
}

/*
 * tran_is_blocked -
 *
 * return:
 *
 *   tran_index(in):
 *
 * NOTE:
 */
bool
tran_is_blocked (int tran_index)
{
  bool blocked = false;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_ISBLOCKED, false);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_ISBLOCKED);

  blocked = xtran_is_blocked (thread_p, tran_index);

  exit_server (*thread_p);

  return blocked;
}

/*
 * tran_server_has_updated -
 *
 * return:
 *
 * NOTE:
 */
int
tran_server_has_updated (void)
{
  int has_updated = 0;		/* TODO */

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_HAS_UPDATED, 0);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_HAS_UPDATED);

  has_updated = xtran_server_has_updated (thread_p);

  exit_server (*thread_p);

  return has_updated;
}

/*
 * tran_server_is_active_and_has_updated -
 *
 * return:
 *
 * NOTE:
 */
int
tran_server_is_active_and_has_updated (void)
{
  int isactive_and_has_updated = 0;	/* TODO */

  if (!BO_IS_SERVER_RESTARTED ())
    {
      // server is killed already
      return 0;
    }

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_ISACTIVE_AND_HAS_UPDATED, 0);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_ISACTIVE_AND_HAS_UPDATED);

  isactive_and_has_updated = xtran_server_is_active_and_has_updated (thread_p);

  exit_server (*thread_p);

  return (isactive_and_has_updated);
}

/*
 * tran_wait_server_active_trans -
 *
 * return:
 *
 * NOTE:
 */
int
tran_wait_server_active_trans (void)
{
  return 0;
}

/*
 * tran_server_set_global_tran_info -
 *
 * return:
 *
 *   gtrid(in):
 *   info(in):
 *   size(in):
 *
 * NOTE:
 */
int
tran_server_set_global_tran_info (int gtrid, void *info, int size)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_SET_GTRINFO, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_SET_GTRINFO);

  success = xtran_server_set_global_tran_info (thread_p, gtrid, info, size);

  exit_server (*thread_p);

  return success;
}

/*
 * tran_server_get_global_tran_info -
 *
 * return:
 *
 *   gtrid(in):
 *   buffer(in):
 *   size(in):
 *
 * NOTE:
 */
int
tran_server_get_global_tran_info (int gtrid, void *buffer, int size)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_GET_GTRINFO, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_GET_GTRINFO);

  success = xtran_server_get_global_tran_info (thread_p, gtrid, buffer, size);

  exit_server (*thread_p);

  return success;
}

/*
 * tran_server_2pc_start -
 *
 * return:
 *
 * NOTE:
 */
int
tran_server_2pc_start (void)
{
  int gtrid = NULL_TRANID;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_2PC_START, NULL_TRANID);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_2PC_START);

  gtrid = xtran_server_2pc_start (thread_p);

  exit_server (*thread_p);

  return gtrid;
}

/*
 * tran_server_2pc_prepare -
 *
 * return:
 *
 * NOTE:
 */
TRAN_STATE
tran_server_2pc_prepare (void)
{
  TRAN_STATE state = TRAN_UNACTIVE_UNKNOWN;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_2PC_PREPARE, TRAN_UNACTIVE_UNKNOWN);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_2PC_PREPARE);

  state = xtran_server_2pc_prepare (thread_p);

  exit_server (*thread_p, state == TRAN_UNACTIVE_ABORTED || state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS);
  if (state != TRAN_UNACTIVE_2PC_PREPARE && state != TRAN_UNACTIVE_COMMITTED)
    {
      failed_state_error ();
    }

  return (state);
}

/*
 * tran_server_2pc_recovery_prepared -
 *
 * return:
 *
 *   gtrids(in):
 *   size(in):
 *
 * NOTE:
 */
int
tran_server_2pc_recovery_prepared (int gtrids[], int size)
{
  int count;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_2PC_RECOVERY_PREPARED, -1);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_2PC_RECOVERY_PREPARED);

  count = xtran_server_2pc_recovery_prepared (thread_p, gtrids, size);

  exit_server (*thread_p);

  return count;
}

/*
 * tran_server_2pc_attach_global_tran -
 *
 * return:
 *
 *   gtrid(in):
 *
 * NOTE:
 */
int
tran_server_2pc_attach_global_tran (int gtrid)
{
  int tran_index = NULL_TRAN_INDEX;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_2PC_ATTACH_GT, NULL_TRAN_INDEX);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_2PC_ATTACH_GT);

  tran_index = xtran_server_2pc_attach_global_tran (thread_p, gtrid);

  exit_server (*thread_p);

  return tran_index;
}

/*
 * tran_server_2pc_prepare_global_tran -
 *
 * return:
 *
 *   gtrid(in):
 *
 * NOTE:
 */
TRAN_STATE
tran_server_2pc_prepare_global_tran (int gtrid)
{
  TRAN_STATE tran_state = TRAN_UNACTIVE_UNKNOWN;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_2PC_PREPARE_GT, TRAN_UNACTIVE_UNKNOWN);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_2PC_PREPARE_GT);

  tran_state = xtran_server_2pc_prepare_global_tran (thread_p, gtrid);

  exit_server (*thread_p, tran_state == TRAN_UNACTIVE_ABORTED
	       || tran_state == TRAN_UNACTIVE_ABORTED_INFORMING_PARTICIPANTS);
  if (tran_state != TRAN_UNACTIVE_2PC_PREPARE && tran_state != TRAN_UNACTIVE_COMMITTED)
    {
      failed_state_error ();
    }

  return tran_state;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * tran_server_start_topop -
 *
 * return:
 *
 *   topop_lsa(in):
 *
 * NOTE:
 */
int
tran_server_start_topop (LOG_LSA * topop_lsa)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_START_TOPOP, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_START_TOPOP);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  if (xtran_server_start_topop (thread_p, topop_lsa) != NO_ERROR)
    {
      success = ER_FAILED;
    }
  else
    {
      success = NO_ERROR;
    }

  exit_server (*thread_p);

  return success;
}

/*
 * tran_server_end_topop -
 *
 * return:
 *
 *   result(in):
 *   topop_lsa(in):
 *
 * NOTE:
 */
TRAN_STATE
tran_server_end_topop (LOG_RESULT_TOPOP result, LOG_LSA * topop_lsa)
{
  TRAN_STATE tran_state = TRAN_UNACTIVE_UNKNOWN;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_END_TOPOP, TRAN_UNACTIVE_UNKNOWN);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_END_TOPOP);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, TRAN_UNACTIVE_UNKNOWN);

  tran_state = xtran_server_end_topop (thread_p, result, topop_lsa);

  exit_server (*thread_p);

  return (tran_state);
}
#endif

/*
 * tran_server_savepoint -
 *
 * return:
 *
 *   savept_name(in):
 *   savept_lsa(in):
 *
 * NOTE:
 */
int
tran_server_savepoint (const char *savept_name, LOG_LSA * savept_lsa)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_SERVER_SAVEPOINT, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_SAVEPOINT);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xtran_refuse_in_prepared_tran (thread_p);
  if (success == NO_ERROR)
    {
      success = xtran_server_savepoint (thread_p, savept_name, savept_lsa);
    }

  exit_server (*thread_p);

  return success;
}

/*
 * tran_server_partial_abort -
 *
 * return:
 *
 *   savept_name(in):
 *   savept_lsa(in):
 *
 * NOTE:
 */
TRAN_STATE
tran_server_partial_abort (const char *savept_name, LOG_LSA * savept_lsa)
{
  TRAN_STATE tran_state = TRAN_UNACTIVE_UNKNOWN;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_SERVER_PARTIAL_ABORT);

#if defined (SERVER_MODE)
  /* for the reasons stran_server_partial_abort () gives: the savepoint may predate the stream */
  if (session_has_stream_session (thread_p))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1,
	      "rollback to a savepoint inside an open stream session");
      tran_state = TRAN_ACTIVE;
      LSA_SET_NULL (savept_lsa);
    }
  else
#endif /* SERVER_MODE */
  if (xtran_refuse_in_prepared_tran (thread_p) == NO_ERROR)
    {
      tran_state = xtran_server_partial_abort (thread_p, savept_name, savept_lsa);
    }

  exit_server (*thread_p);

  return tran_state;
}

/*
 * acl_reload -
 *
 * return:
 *
 */
int
acl_reload ()
{
#if   defined(SERVER_MODE)
  int error;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_ACL_RELOAD, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_ACL_RELOAD);

  error = xacl_reload (thread_p);

  exit_server (*thread_p);

  return error;
#else
  return NO_ERROR;
#endif /* SERVER_MODE */
}

/*
 * acl_dump -
 *
 * return:
 *
 *   outfp(in):
 */
void
acl_dump (FILE * outfp)
{
#if   defined(SERVER_MODE)
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_ACL_DUMP,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_ACL_DUMP);

  xacl_dump (thread_p, outfp);

  exit_server (*thread_p);
#endif /* SERVER_MODE */
}

/*
 * lock_dump -
 *
 * return:
 *
 *   outfp(in):
 */
void
lock_dump (FILE * outfp, int is_contention)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LK_DUMP,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LK_DUMP);

  xlock_dump (thread_p, outfp, is_contention);

  exit_server (*thread_p);
}

/*
 * boot_initialize_server -
 *
 * return:
 *
 *   print_version(in):
 *   db_overwrite(in):
 *   db_desired_pagesize(in):
 *   db_name(in):
 *   db_path(in):
 *   vol_path(in):
 *   db_comments(in):
 *   db_npages(in):
 *   file_addmore_vols(in):
 *   db_server_host(in):
 *   log_path(in):
 *   log_npages(in):
 *   rootclass_oid(in):
 *   rootclass_hfid(in):
 *   client_prog_name(in):
 *   client_user_name(in):
 *   client_host_name(in):
 *   client_process_id(in):
 *   client_lock_wait(in):
 *   client_isolation(in):
 *
 * NOTE:
 */
int
boot_initialize_server (const BOOT_CLIENT_CREDENTIAL * client_credential, BOOT_DB_PATH_INFO * db_path_info,
			bool db_overwrite, const char *file_addmore_vols, DKNPAGES db_npages,
			PGLENGTH db_desired_pagesize, DKNPAGES log_npages, PGLENGTH db_desired_log_page_size,
			OID * rootclass_oid, HFID * rootclass_hfid, int client_lock_wait,
			TRAN_ISOLATION client_isolation)
{
  int tran_index = NULL_TRAN_INDEX;

  enter_server_no_thread_entry ();

  tran_index =
    xboot_initialize_server (client_credential, db_path_info, db_overwrite, file_addmore_vols, db_npages,
			     db_desired_pagesize, log_npages, db_desired_log_page_size, rootclass_oid, rootclass_hfid,
			     client_lock_wait, client_isolation);

  exit_server_no_thread_entry ();

  return (tran_index);
}

/*
 * boot_register_client -
 *
 * return:
 *
 *   client_credential(in)
 *   client_lock_wait(in):
 *   client_isolation(in):
 *   tran_state(out):
 *   server_credential(out):
 */
int
boot_register_client (BOOT_CLIENT_CREDENTIAL * client_credential, int client_lock_wait, TRAN_ISOLATION client_isolation,
		      TRAN_STATE * tran_state, BOOT_SERVER_CREDENTIAL * server_credential)
{
  int tran_index = NULL_TRAN_INDEX;

#if defined (SERVER_MODE)
  /* in-process client — the server half needs the real thread entry
   * (conn_entry carries connection state); NULL was an SA-only assumption */
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_REGISTER_CLIENT, NULL_TRAN_INDEX);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_REGISTER_CLIENT);

  /* the server registers a user only on a connection that proved its password. This client half is the
   * server's own code: its login checks the password in this process right after the registration
   * (perform_login ()) and a failed login unregisters, so the connection vouches for itself. It vouches
   * as a DBA group member too: an admin client type reaches a session only through a local csql of the
   * server's own OS user, which the server lets in from this host whatever the group. */
  if (thread_p->conn_entry != NULL)
    {
      css_set_auth_proof (thread_p->conn_entry, client_credential->get_db_user (), true);
    }

  tran_index =
    xboot_register_client (thread_p, client_credential, client_lock_wait, client_isolation, tran_state,
			   server_credential);
  exit_server (*thread_p);
#else /* SA_MODE */
  enter_server_no_thread_entry ();

  tran_index =
    xboot_register_client (NULL, client_credential, client_lock_wait, client_isolation, tran_state, server_credential);
  exit_server_no_thread_entry ();
#endif

  return tran_index;
}

/*
 * boot_unregister_client -
 *
 * return:
 *
 *   tran_index(in):
 *
 * NOTE:
 */
int
boot_unregister_client (int tran_index)
{
  int error_code = NO_ERROR;

  if (!BO_IS_SERVER_RESTARTED ())
    {
      // server is killed already
      return NO_ERROR;
    }

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_UNREGISTER_CLIENT);

  error_code = xboot_unregister_client (thread_p, tran_index);
  if (tran_index == NULL_TRAN_INDEX)
    {
      assert (thread_p == NULL);
      exit_server_no_thread_entry ();
    }
  else
    {
      exit_server (*thread_p);
    }

  return error_code;
}

/*
 * boot_backup -
 *
 * return:
 *
 *   backup_path(in):
 *   backup_level(in):
 *   delete_unneeded_logarchives(in):
 *   backup_verbose_file(in):
 *   num_threads(in):
 *   zip_method(in):
 *   zip_level(in):
 *   skip_activelog(in):
 *   sleep_msecs(in):
 *
 * NOTE:
 */
int
boot_backup (const char *backup_path, FILEIO_BACKUP_LEVEL backup_level, bool delete_unneeded_logarchives,
	     const char *backup_verbose_file, int num_threads, FILEIO_ZIP_METHOD zip_method, FILEIO_ZIP_LEVEL zip_level,
	     int skip_activelog, int sleep_msecs, bool separate_keys)
{
  int success = false;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_BACKUP, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_BACKUP);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);

  success = xboot_backup (thread_p, backup_path, backup_level, delete_unneeded_logarchives, backup_verbose_file,
			  num_threads, zip_method, zip_level, skip_activelog, sleep_msecs, separate_keys);

  exit_server (*thread_p);

  return success;
}

/*
 * boot_add_volume_extension -
 *
 * return:
 *
 *   ext_info(in):
 *
 * NOTE:
 */
VOLID
boot_add_volume_extension (DBDEF_VOL_EXT_INFO * ext_info)
{
  VOLID volid;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_ADD_VOLEXT, NULL_VOLID);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_ADD_VOLEXT);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, NULL_VOLID);

  volid = xboot_add_volume_extension (thread_p, ext_info);

  exit_server (*thread_p);

  return volid;
}

/*
 * boot_check_db_consistency -
 *
 * return:
 *
 *   check_flag(in):
 *
 * NOTE:
 */
int
boot_check_db_consistency (int check_flag, OID * oids, int num_oids, BTID * index_btid)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_CHECK_DBCONSISTENCY, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_CHECK_DBCONSISTENCY);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);

  success = xboot_check_db_consistency (thread_p, check_flag, oids, num_oids, index_btid);

  exit_server (*thread_p);

  return success;
}

/*
 * boot_find_number_permanent_volumes -
 *
 * return:
 *
 * NOTE:
 */
int
boot_find_number_permanent_volumes (void)
{
  int nvols = -1;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_FIND_NPERM_VOLS, -1);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_FIND_NPERM_VOLS);

  nvols = xboot_find_number_permanent_volumes (thread_p);

  exit_server (*thread_p);

  return nvols;
}

/*
 * boot_find_number_temp_volumes -
 *
 * return:
 *
 * NOTE:
 */
int
boot_find_number_temp_volumes (void)
{
  int nvols = -1;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_FIND_NTEMP_VOLS, -1);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_FIND_NTEMP_VOLS);

  nvols = xboot_find_number_temp_volumes (thread_p);

  exit_server (*thread_p);

  return nvols;
}

/*
 * boot_find_last_permanant -
 *
 * return:
 *
 * NOTE:
 */
VOLID
boot_find_last_permanent (void)
{
  VOLID volid = NULL_VOLID;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_FIND_LAST_PERM, NULL_VOLID);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_FIND_LAST_PERM);

  volid = xboot_find_last_permanent (thread_p);

  exit_server (*thread_p);

  return volid;
}

/*
 * boot_find_last_temp -
 *
 * return:
 *
 * NOTE:
 */
int
boot_find_last_temp (void)
{
  int nvols = -1;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_FIND_LAST_TEMP, -1);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_FIND_LAST_TEMP);

  nvols = xboot_find_last_temp (thread_p);

  exit_server (*thread_p);

  return nvols;
}

/*
 * boot_delete -
 *
 * return:
 *
 * NOTE:
 */
int
boot_delete (const char *db_name, bool force_delete)
{
  int error_code;

  enter_server_no_thread_entry ();

  error_code = xboot_delete (db_name, force_delete, BOOT_SHUTDOWN_EXCEPT_COMMON_MODULES);

  exit_server_no_thread_entry ();

  return error_code;
}

#if defined (SA_MODE)
/*
 * boot_restart_from_backup -
 *
 * return:
 *
 * NOTE:
 */
int
boot_restart_from_backup (int print_restart, const char *db_name, bo_restart_arg * r_args)
{
  int tran_index;

  enter_server_no_thread_entry ();

  tran_index = xboot_restart_from_backup (NULL, print_restart, db_name, r_args);

  exit_server_no_thread_entry ();

  return tran_index;
}
#endif /* SA_MODE */

/*
 * boot_shutdown_server -
 *
 * return:
 *
 * NOTE:
 */
bool
boot_shutdown_server (ER_FINAL_CODE iserfinal)
{
  bool result;

  THREAD_ENTRY *thread_p = enter_server ();

  result = xboot_shutdown_server (thread_p, iserfinal);
  assert (thread_p == NULL);

  exit_server_no_thread_entry ();

  return result;
}

/*
 * csession_find_or_create_session - check if session is still active
 *                                     if not, create a new session
 *
 * return	   : error code or NO_ERROR
 * session_id (in/out) : the id of the session to end
 * row_count (out)     : the value of row count for this session
 * server_session_key (in/out) :
 * session_secret (in/out) :
 */
int
csession_find_or_create_session (SESSION_ID * session_id, int *row_count, char *server_session_key,
				 char *session_secret, const char *db_user, const char *host, const char *program_name)
{
  int result = NO_ERROR;
  SESSION_ID id;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SES_CHECK_SESSION, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_CHECK_SESSION);

  if (db_Session_id == DB_EMPTY_SESSION)
    {
      result = xsession_create_new (thread_p, &id, session_secret);
    }
  else
    {
      id = db_Session_id;
      if (xsession_check_session (thread_p, id, session_secret) != NO_ERROR)
	{
	  /* create new session */
	  if (xsession_create_new (thread_p, &id, session_secret) != NO_ERROR)
	    {
	      result = ER_FAILED;
	    }
	}
    }

  db_Session_id = id;
  *session_id = db_Session_id;

#if defined (SERVER_MODE)
  /* a real CS client hands its session-parameter array to the server
   * in this request and the server stores it on the session state
   * (network_interface_sr -> sysprm_session_init_session_parameters).  The
   * in-process client must do the same, or session_parameters stays NULL and
   * the first prm_get_*_value on the compile path reads through it
   * (session_get_session_parameter, session.c:2828). */
  if (result != ER_FAILED)
    {
      SESSION_PARAM *session_params = sysprm_alloc_session_parameters_from_defaults ();

      if (session_params == NULL)
	{
	  result = ER_FAILED;
	}
      else
	{
	  int found_session_params = 0;

	  /* ownership: stored on the session state, or replaced by the
	   * session's existing array (which frees ours) — but its error
	   * paths return without taking the array, so free it there */
	  if (sysprm_session_init_session_parameters (&session_params, &found_session_params) != NO_ERROR)
	    {
	      sysprm_free_session_parameters (&session_params);
	      result = ER_FAILED;
	    }
	}
    }

  /* the user's last access, which SHOW ACCESS STATUS shows: the server recorded it as it set up the session */
  if (db_user != NULL && host != NULL && program_name != NULL)
    {
      const char *current_user = logtb_find_current_client_name (thread_p);

      if (current_user != NULL)
	{
	  css_set_user_access_status (current_user, host, program_name);
	}
    }
#endif /* SERVER_MODE */

  /* get row count */
  if (result == NO_ERROR)
    {
      xsession_get_row_count (thread_p, row_count);
    }

  exit_server (*thread_p);

  return result;
}

/*
 * csession_end_session - end the session identified by session_id
 *
 * return	   : error code or NO_ERROR
 * session_id (in) : the id of the session to end
 */
int
csession_end_session (SESSION_ID session_id, bool is_keep_session)
{
  int result = NO_ERROR;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_END_SESSION);

  result = xsession_end_session (thread_p, session_id, is_keep_session);

  exit_server (*thread_p);

  return result;
}

/*
 * csession_set_row_count - set affected rows count for the current
 *				session
 * return    : error code or NO_ERROR
 * rows (in) : the count of affected rows
 * NOTE : the affected rows count is the number of rows affected by the last
 * INSERT, UPDATE or DELETE statement
 */
int
csession_set_row_count (int rows)
{
  int result = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SES_SET_ROW_COUNT, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_SET_ROW_COUNT);

  result = xsession_set_row_count (thread_p, rows);

  exit_server (*thread_p);

  return result;
}

/*
 * csession_get_row_count - get affected rows count for the current
 *			    session
 * return    : error code or NO_ERROR
 * rows (out): the count of affected rows
 * NOTE : the affected rows count is the number of rows affected by the last
 * INSERT, UPDATE or DELETE statement
 */
int
csession_get_row_count (int *rows)
{
  int result = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SES_GET_ROW_COUNT, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_GET_ROW_COUNT);

  result = xsession_get_row_count (thread_p, rows);

  exit_server (*thread_p);

  return result;
}

/*
 * csession_get_last_insert_id - get the value of the last update serial
 * return   : error code or NO_ERROR
 * value (out) : the value of the last insert id
 * update_last_insert_id(in): whether update the last insert id
 */
int
csession_get_last_insert_id (DB_VALUE * value, bool update_last_insert_id)
{
  int result = NO_ERROR;
  if (STMT_FAIL_REFUSES (NET_SERVER_SES_GET_LAST_INSERT_ID))
    {
      db_make_null (value);
      return ER_FAILED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_GET_LAST_INSERT_ID);

  result = xsession_get_last_insert_id (thread_p, value, update_last_insert_id);

  exit_server (*thread_p);

  return result;
}

/*
 * csession_reset_cur_insert_id - reset cur insert id as NULL
 * return   : error code or NO_ERROR
 */
int
csession_reset_cur_insert_id (void)
{
  int result = NO_ERROR;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_RESET_CUR_INSERT_ID);

  result = xsession_reset_cur_insert_id (thread_p);

  exit_server (*thread_p);

  return result;
}

/* the statement that bound the upload is closed: the server drops its staged payload now */
int
internal_lob_upload_release_from_server (INT64 token)
{
  int err = NO_ERROR;

  if (token <= 0)
    {
      return ER_OBJ_INVALID_ARGUMENTS;
    }

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_INTERNAL_LOB_UPLOAD_RELEASE, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_INTERNAL_LOB_UPLOAD_RELEASE);

  err = xinternal_lob_upload_release (thread_p, token);

  exit_server (*thread_p);

  return err;
}

/*
 * csession_create_prepared_statement () - create a prepared session statement
 * return	  : error code or NO_ERROR
 * name (in)	  : the name of the prepared statement
 * alias_print(in): the compiled statement string
 * stmt_info (in) : serialized prepared statement information
 * info_length(in): the size of the serialized buffer
 */
int
csession_create_prepared_statement (const char *name, const char *alias_print, char *stmt_info, int info_length)
{
  int result = NO_ERROR;
  char *local_name = NULL;
  char *local_alias_print = NULL;
  char *local_stmt_info = NULL;
  size_t len = 0;
  SHA1Hash alias_sha1 = SHA1_HASH_INITIALIZER;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SES_CREATE_PREPARED_STATEMENT, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_CREATE_PREPARED_STATEMENT);

  /* The server keeps a packed version of the prepared statement information and we need to pack it here */

  /* copy name */
  if (name != NULL)
    {
      len = strlen (name);
      local_name = (char *) malloc (len + 1);
      if (local_name == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, len + 1);
	  result = ER_FAILED;
	  goto error;
	}
      memcpy (local_name, name, len);
      local_name[len] = 0;
    }

  /* copy alias print */
  if (alias_print != NULL)
    {
      len = strlen (alias_print);
      local_alias_print = (char *) malloc (len + 1);
      if (local_alias_print == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, len + 1);
	  result = ER_FAILED;
	  goto error;
	}
      memcpy (local_alias_print, alias_print, len);
      local_alias_print[len] = 0;

      result = SHA1Compute ((const unsigned char *) alias_print, (unsigned) strlen (alias_print), &alias_sha1);
      if (result != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto error;
	}
    }

  /* copy stmt_info */
  if (stmt_info != NULL)
    {
      local_stmt_info = (char *) malloc (info_length);
      if (local_stmt_info == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) info_length);
	  result = ER_FAILED;
	  goto error;
	}
      memcpy (local_stmt_info, stmt_info, info_length);
    }

  result =
    xsession_create_prepared_statement (thread_p, local_name, local_alias_print, &alias_sha1, local_stmt_info,
					info_length);
  if (result != NO_ERROR)
    {
      goto error;
    }

  exit_server (*thread_p);

  return result;

error:

  if (local_name != NULL)
    {
      free_and_init (local_name);
    }
  if (local_alias_print != NULL)
    {
      free_and_init (local_alias_print);
    }
  if (local_stmt_info != NULL)
    {
      free_and_init (local_stmt_info);
    }

  exit_server (*thread_p);

  return result;
}

/*
 * csession_get_prepared_statement () - get information about a prepared session statement
 * return	       : error code or no error
 * name (in)	       : the name of the prepared statement
 * xasl_id (out)       : XASL id
 * stmt_info (out)     : serialized prepared statement information
 * xasl_header_p (out) : if pointer is not null, request XASL node header along with XASL_ID.
 */
int
csession_get_prepared_statement (const char *name, XASL_ID * xasl_id, char **stmt_info,
				 xasl_node_header * xasl_header_p)
{
  int result = NO_ERROR;
  int stmt_info_len = 0;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SES_GET_PREPARED_STATEMENT, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_GET_PREPARED_STATEMENT);

  INIT_XASL_NODE_HEADER (xasl_header_p);
  result = xsession_get_prepared_statement (thread_p, name, stmt_info, &stmt_info_len, xasl_id, xasl_header_p);

  exit_server (*thread_p);

  return result;
}

/*
 * csession_delete_prepared_statement () - delete a prepared session statement
 * return    : error code or no error
 * name (in) : name of the prepared statement
 */
int
csession_delete_prepared_statement (const char *name)
{
  int result = NO_ERROR;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_DELETE_PREPARED_STATEMENT);

  result = xsession_delete_prepared_statement (thread_p, name);

  exit_server (*thread_p);

  return result;
}


/*
 * cau_challenge () - ask the server for a one-time password challenge.
 *   return: NO_ERROR, or the server's error (ER_AU_INVALID_USER for an unknown account,
 *           ER_AU_LOGIN_DISABLED for one that may not log in)
 *   user_name (in) : account to prove
 *   scheme (out)   : form its password is stored in, 0 if none
 *   nonce (out)    : the challenge
 *   nonce_size (in): size of nonce
 *   issued_at (out): when the server issued it
 *   tag (out)      : the server's signature over it, sent back with the answer
 *   tag_size (in)  : size of tag
 *   salt (out)     : the salt of a salted password, empty otherwise
 *   salt_size (in) : size of salt
 *   stored_name (out): the account name as stored, for a salted password
 *   stored_name_size (in): size of stored_name
 */
int
cau_challenge (const char *user_name, int *scheme, char *nonce, int nonce_size, INT64 * issued_at, char *tag,
	       int tag_size, char *salt, int salt_size, char *stored_name, int stored_name_size)
{
  return NO_ERROR;
}

/*
 * cau_response () - answer a challenge. The challenge goes back
 *   with the answer, so the server can recognise its own without storing it.
 *   return: NO_ERROR if the server accepted it, else ER_AU_INVALID_PASSWORD
 *   user_name (in) : account the challenge was issued for
 *   nonce (in)     : the challenge
 *   issued_at (in) : when the server issued it
 *   tag (in)       : the server's signature over it
 *   answer (in)    : digest over the challenge and the password's stored form
 */
int
cau_response (const char *user_name, const char *nonce, INT64 issued_at, const char *tag, const char *answer)
{
  return NO_ERROR;
}

/*
 * clogin_user () - login user
 * return	  : error code or NO_ERROR
 * username (in) : name of the user
 */
int
clogin_user (const char *username)
{
  int result = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_AU_LOGIN_USER, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_AU_LOGIN_USER);

  result = xlogin_user (thread_p, username);

  exit_server (*thread_p);

  return result;
}

/*
 * csession_set_session_variables () - set session variables
 * return	  : error code or NO_ERROR
 * variables (in) : variables
 * count (in)	  : count
 */
int
csession_set_session_variables (DB_VALUE * variables, const int count)
{
  int err = 0;
  bool error;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SES_SET_SESSION_VARIABLES, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_SET_SESSION_VARIABLES);

  /* the session keeps an object as its OID, as the client's packing sends it in CS mode: a later read in the
   * server cannot take a MOP */
  DB_VALUE *server_values = qmgr_server_db_values (thread_p, count, variables, &error);
  if (error)
    {
      err = er_errid () != NO_ERROR ? er_errid () : ER_OUT_OF_VIRTUAL_MEMORY;
    }
  else
    {
      err = xsession_set_session_variables (thread_p, server_values, count);
    }
  qmgr_free_server_db_values (thread_p, count, server_values);

  exit_server (*thread_p);

  return err;
}

/*
 * csession_drop_session_variables () - drop session variables
 * return	  : error code or NO_ERROR
 * variables (in) : variables
 * count (in)	  : count
 */
int
csession_drop_session_variables (DB_VALUE * variables, const int count)
{
  int err = 0;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SES_DROP_SESSION_VARIABLES, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_DROP_SESSION_VARIABLES);

  err = xsession_drop_session_variables (thread_p, variables, count);

  exit_server (*thread_p);

  return err;
}

/*
 * csession_get_variable () - get the value of a session variable
 * return : error code or NO_ERROR
 * name (in)	: the name of the session variable
 * value (out)	: the value of the session variable
 */
int
csession_get_variable (DB_VALUE * name, DB_VALUE * value)
{
  int err = NO_ERROR;
  DB_VALUE *val_ref = NULL;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SES_GET_SESSION_VARIABLE, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SES_GET_SESSION_VARIABLE);
  /* we cannot use the allocation methods from the server context so we will just get a reference here */
  err = xsession_get_session_variable_no_copy (thread_p, name, &val_ref);

  exit_server (*thread_p);

  if (err == NO_ERROR)
    {
      assert (val_ref != NULL);
      /* create a clone of this value to be used in the client scope */
      pr_clone_value (val_ref, value);
    }
  else
    {
      db_make_null (value);
    }
  return err;
}

/*
 * boot_soft_rename -
 *
 * return:
 *
 * NOTE:
 */
int
boot_soft_rename (const char *old_db_name, const char *new_db_name, const char *new_db_path, const char *new_log_path,
		  const char *new_db_server_host, const char *new_volext_path, const char *fileof_vols_and_renamepaths,
		  bool new_db_overwrite, bool extern_rename, bool force_delete)
{
  int error_code;

  THREAD_ENTRY *thread_p = enter_server ();

  error_code =
    xboot_soft_rename (thread_p, old_db_name, new_db_name, new_db_path, new_log_path, new_db_server_host,
		       new_volext_path, fileof_vols_and_renamepaths, new_db_overwrite, extern_rename, force_delete);

  exit_server (*thread_p);

  return error_code;
}

/*
 * boot_copy () - copy the database to a new destination
 *
 * return : NO_ERROR if all OK, ER_ status otherwise
 *
 *   fromdb_name(in): The database from where the copy is made.
 *   newdb_name(in): Name of new database
 *   newdb_path(in): Directory where the new database will reside
 *   newlog_path(in): Directory where the log volumes of the new database will reside
 *   new_lobfile_path(in): Directory where the lobfile volumes of the new database will reside
 *   newdb_server_host(in): Server host where the new database reside
 *   new_volext_path(in): A path is included if all volumes are placed in one place/directory. If NULL is given,
 *                        - If file "fileof_vols_and_wherepaths" is given, the path is found in this file.
 *                        - Each volume is copied to same place where the volume resides.
 *                      Note: This parameter should be NULL, if the above file is given.
 *   fileof_vols_and_wherepaths(in): A file is given when the user decides to control the copy/rename of the volume by
 *                               individual bases. That is, user decides to spread the volumes over several locations and
 *                               or to label the volumes with specific names.
 *                               Each volume entry consists of: volid from_fullvolname to_fullvolname
 *   newdb_overwrite(in): Whether to overwrite the new database if it already exist.
 */
int
boot_copy (const char *from_dbname, const char *new_db_name, const char *new_db_path, const char *new_log_path,
	   const char *new_lobfile_path, const char *new_db_server_host,
	   const char *new_volext_path, const char *fileof_vols_and_copypaths, bool new_db_overwrite)
{
  int error_code;

  THREAD_ENTRY *thread_p = enter_server ();

  error_code =
    xboot_copy (thread_p, from_dbname, new_db_name, new_db_path, new_log_path, new_lobfile_path, new_db_server_host,
		new_volext_path, fileof_vols_and_copypaths, new_db_overwrite);
  assert (thread_p == NULL);

  exit_server_no_thread_entry ();

  return error_code;
}

/*
 * boot_emergency_patch -
 *
 * return:
 *
 * NOTE:
 */
int
boot_emergency_patch (const char *db_name, bool recreate_log, DKNPAGES log_npages, const char *db_locale, FILE * out_fp)
{
  int error_code;

  enter_server_no_thread_entry ();

  error_code = xboot_emergency_patch (db_name, recreate_log, log_npages, db_locale, out_fp);

  exit_server_no_thread_entry ();

  return error_code;
}

/*
 * boot_change_ha_mode - change server's HA state
 *   return: new state
 */
HA_SERVER_STATE
boot_change_ha_mode (HA_SERVER_STATE state, bool force, int timeout)
{
#if   defined(SERVER_MODE)
  HA_SERVER_STATE cur_state;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_CHANGE_HA_MODE, HA_SERVER_STATE_NA);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_CHANGE_HA_MODE);
  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, HA_SERVER_STATE_NA);

  /* sboot_change_ha_mode's work; its error reply is the NA state a failed request gave the client */
  if (state > HA_SERVER_STATE_IDLE && state < HA_SERVER_STATE_DEAD)
    {
      if (css_change_ha_server_state (thread_p, state, force, timeout, false) != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_FROM_SERVER, 1, "Cannot change server HA mode");
	  exit_server (*thread_p);
	  return HA_SERVER_STATE_NA;
	}

      DB_INFO *db = cfg_find_db (boot_db_name ());
      if (db != NULL)
	{
	  css_set_ha_num_of_hosts (db->num_hosts);
	  cfg_free_directory (db);
	}
    }
  cur_state = css_ha_server_state ();

  exit_server (*thread_p);

  return cur_state;
#else /* !SERVER_MODE */
  /* Cannot run in standalone mode */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "changemode");
  return HA_SERVER_STATE_NA;
#endif /* SERVER_MODE */
}

/*
 * boot_notify_ha_log_applier_state - notify log applier's state to the server
 *   return: NO_ERROR or ER_FAILED
 */
int
boot_notify_ha_log_applier_state (HA_LOG_APPLIER_STATE state)
{
#if   defined(SERVER_MODE)
  /* the log applier is a session of this server */
  int status = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_NOTIFY_HA_LOG_APPLIER_STATE, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_NOTIFY_HA_LOG_APPLIER_STATE);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);

  if (state >= HA_LOG_APPLIER_STATE_UNREGISTERED && state <= HA_LOG_APPLIER_STATE_ERROR)
    {
      status = css_notify_ha_log_applier_state (thread_p, state);
      if (status != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ERR_CSS_ERROR_FROM_SERVER, 1, "Error in log applier state");
	}
    }

  exit_server (*thread_p);

  return status;
#else /* !SERVER_MODE */
  /* Cannot run in standalone mode */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "log applier");
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * stats_get_statistics_from_server () -
 *
 * return: error code
 *
 *   classoid(in):
 *   timestamp(in):
 *   length_ptr(in):
 *   stats_buffer(in/out):
 *
 * NOTE:
 */
int
stats_get_statistics_from_server (OID * classoid, unsigned int timestamp, int *length_ptr, char **stats_buffer)
{
  int error = NO_ERROR;

  if (STMT_FAIL_REFUSES (NET_SERVER_QST_GET_STATISTICS))
    {
      *stats_buffer = NULL;
      return er_errid ();
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QST_GET_STATISTICS);

  *stats_buffer = xstats_get_statistics_from_server (thread_p, classoid, timestamp, length_ptr);
  if (*stats_buffer == NULL && *length_ptr < 0)
    {
      error = (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
    }

  exit_server (*thread_p);

  return error;
}

/*
 * histogram_build_by_reservoir_request () - ask the server to build a column histogram
 *   by a single full heap scan + reservoir sampling. Returns the blob (malloc'd; caller
 *   frees with free()) and the exact null frequency. No SQL query is issued.
 */
int
histogram_build_by_reservoir_request (OID * class_oid, int attr_id, int attr_type, int attr_unique, int max_buckets,
				      int sample_size, int with_fullscan, UINT64 sample_seed, double *null_frequency,
				      char **blob, int *blob_length)
{
  /* The server handler is multi-column only. Issue a 1-column multi request so single-column
   * (named-attribute) histogram builds use the same wire protocol; this avoids the request/reply
   * format mismatch that broke `... update histogram on <col>`. */
  int ids[1];
  int types[1];
  int uniq[1];
  double nf[1] = { 0.0 };
  char *blobs[1] = { NULL };
  int blens[1] = { 0 };
  INT64 ndv[1] = { -1 };
  INT64 total_rows = 0;
  int status;

  ids[0] = attr_id;
  types[0] = attr_type;
  uniq[0] = attr_unique;

  status =
    histogram_build_multi_by_reservoir_request (class_oid, 1, ids, types, uniq, max_buckets, sample_size,
						with_fullscan, sample_seed, nf, blobs, blens, ndv, &total_rows,
						NULL, NULL);

  *null_frequency = nf[0];
  *blob = blobs[0];
  *blob_length = blens[0];
  return status;
}

/*
 * histogram_build_multi_by_reservoir_request - single-scan, multi-column histogram build.
 *   Sends all columns in one request; the server reads the heap once and returns one blob
 *   per column. Output arrays (sized attr_cnt) are filled by the caller's storage.
 *
 *   reply variable-data layout: total_rows / pages_seen / pages_kept / part_cnt (int64), attr_cnt
 *   NDV (int64), STATS_PARTITION_NDV_SIZE (attr_cnt) values for each partition (int64), attr_cnt
 *   doubles (null_frequency), part_cnt class OIDs, then attr_cnt ints (blob_length), then the
 *   blobs concatenated in column order. out_pages_seen / out_pages_kept (may be NULL) report
 *   the realized scan coverage: kept == seen means a full scan, kept < seen page sampling.
 *   out_parts (may be NULL) receives the values of the partitions; the caller frees it with
 *   stats_free_partition_ndv ().
 */
int
histogram_build_multi_by_reservoir_request (OID * class_oid, int attr_cnt, const int *attr_ids,
					    const int *attr_types, const int *attr_unique, int max_buckets,
					    int sample_size, int with_fullscan, UINT64 sample_seed,
					    double *null_frequency, char **blob, int *blob_length, INT64 * out_ndv,
					    INT64 * out_total_rows, INT64 * out_pages_seen, INT64 * out_pages_kept,
					    CLASS_ATTR_NDV * out_parts)
{
  int i;

  *out_total_rows = 0;
  if (out_pages_seen != NULL)
    {
      *out_pages_seen = 0;
    }
  if (out_pages_kept != NULL)
    {
      *out_pages_kept = 0;
    }
  for (i = 0; i < attr_cnt; i++)
    {
      blob[i] = NULL;
      blob_length[i] = 0;
      null_frequency[i] = 0.0;
      out_ndv[i] = -1;
    }

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QST_HISTOGRAM_BUILD_BY_RESERVOIR, er_errid ());

  int status;
  HFID hfid;
  THREAD_ENTRY *thread_p;
  char **priv_blobs = (char **) calloc ((size_t) (attr_cnt > 0 ? attr_cnt : 1), sizeof (char *));

  if (priv_blobs == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) attr_cnt * sizeof (char *));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  thread_p = enter_server (NET_SERVER_QST_HISTOGRAM_BUILD_BY_RESERVOIR);

  if (heap_get_class_hfid (thread_p, class_oid, &hfid, NULL) != NO_ERROR)
    {
      exit_server (*thread_p);
      free (priv_blobs);
      return ER_FAILED;
    }
  status =
    xhistogram_build_multi_by_fullscan_reservoir (thread_p, class_oid, &hfid, (const ATTR_ID *) attr_ids,
						  (const DB_TYPE *) attr_types, attr_unique, attr_cnt, max_buckets,
						  sample_size, with_fullscan != 0, sample_seed, null_frequency,
						  priv_blobs, blob_length, out_ndv, out_total_rows, out_pages_seen,
						  out_pages_kept, out_parts);
  if (status == NO_ERROR)
    {
      for (i = 0; i < attr_cnt; i++)
	{
	  if (priv_blobs[i] != NULL && blob_length[i] > 0)
	    {
	      blob[i] = (char *) malloc ((size_t) blob_length[i]);
	      if (blob[i] == NULL)
		{
		  /* Propagate the allocation failure instead of silently zeroing the length: the caller
		   * would otherwise treat ANALYZE as successful and leave a stale histogram in place. */
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) blob_length[i]);
		  status = ER_OUT_OF_VIRTUAL_MEMORY;
		  break;
		}
	      memcpy (blob[i], priv_blobs[i], (size_t) blob_length[i]);
	    }
	}
    }
  for (i = 0; i < attr_cnt; i++)
    {
      if (priv_blobs[i] != NULL)
	{
	  db_private_free_and_init (thread_p, priv_blobs[i]);
	}
    }
  exit_server (*thread_p);
  free (priv_blobs);
  return status;
}

/*
 * stats_update_statistics -
 *
 * return:
 *
 *   classoid(in):
 *   with_fullscan(in):
 *
 * NOTE:
 */
int
stats_update_statistics (MOP classop, int with_fullscan, CLASS_ATTR_NDV * provided_ndv)
{
  /* provided_ndv (optional): per-column NDV already computed elsewhere (the histogram full scan).
   * When present the server reuses it and skips its own NDV scan; otherwise an empty placeholder
   * is sent and the server computes NDV itself. The wire format always carries attr_cnt+1 entries
   * (a trailing sentinel), so populate that layout here. What the scan counted in each partition of
   * a partitioned class follows. */
  int provided_cnt = (provided_ndv != NULL && provided_ndv->attr_cnt > 0) ? provided_ndv->attr_cnt : 0;
  INT64 prov_rows = (provided_cnt > 0) ? provided_ndv->total_rows : 0;
  int part_cnt = (provided_cnt > 0) ? provided_ndv->part_cnt : 0;
  int error = NO_ERROR;
  CLASS_ATTR_NDV class_attr_ndv = CLASS_ATTR_NDV_INITIALIZER;
  THREAD_ENTRY *thread_p;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QST_UPDATE_STATISTICS, ER_NET_CLIENT_DATA_RECEIVE);

  class_attr_ndv.attr_cnt = provided_cnt;
  class_attr_ndv.attr_ndv = (ATTR_NDV *) malloc (sizeof (ATTR_NDV) * (provided_cnt + 1));
  if (class_attr_ndv.attr_ndv == NULL)
    {
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto end;
    }
  for (int i = 0; i < provided_cnt; i++)
    {
      class_attr_ndv.attr_ndv[i] = provided_ndv->attr_ndv[i];
    }
  class_attr_ndv.attr_ndv[provided_cnt].id = -1;	/* trailing sentinel carries total_rows */
  class_attr_ndv.attr_ndv[provided_cnt].ndv = prov_rows;
  class_attr_ndv.total_rows = prov_rows;
  if (part_cnt > 0)
    {
      /* only read there; they stay the caller's */
      class_attr_ndv.part_cnt = part_cnt;
      class_attr_ndv.part_oids = provided_ndv->part_oids;
      class_attr_ndv.part_ndv = provided_ndv->part_ndv;
    }

  thread_p = enter_server (NET_SERVER_QST_UPDATE_STATISTICS);
#if defined (SERVER_MODE)
  if (modification_is_refused (thread_p))
    {
      error = er_errid ();
    }
  else
#endif
    {
      error = xstats_update_statistics (thread_p, WS_OID (classop), with_fullscan, &class_attr_ndv);
    }
  exit_server (*thread_p);

end:
  if (class_attr_ndv.attr_ndv != NULL)
    {
      free_and_init (class_attr_ndv.attr_ndv);
    }

  return error;
}

/*
 * stats_update_new_index_statistics - collect the statistics of the indexes that DDL made on a class
 *
 * return: NO_ERROR or error code
 *
 *   class_oid(in): the class, whose changed schema is flushed
 */
int
stats_update_new_index_statistics (OID * class_oid)
{
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QST_UPDATE_NEW_INDEX_STATISTICS, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QST_UPDATE_NEW_INDEX_STATISTICS);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_DB_NO_MODIFICATIONS);

  int error = xstats_update_new_index_statistics (thread_p, class_oid);

  exit_server (*thread_p);

  return error;
}

/*
 * stats_get_top_level_classes () - the classes of UPDATE STATISTICS ON ALL CLASSES: every table, and not its partitions
 *   return: list of the class MOPs, to free with locator_free_list_mops (), or NULL on error
 *
 * NOTE: _db_class is read under a snapshot, so a class that another transaction has dropped and not committed is still
 *       in the list, and its turn waits for the end of that transaction. The heap of the root class has no versions: the
 *       record of such a class is not there any more, and a DROP that is rolled back would leave the class with its old
 *       statistics.
 */
static LIST_MOPS *
stats_get_top_level_classes (void)
{
  const char *query = "SELECT [c].[class_of] FROM [" CT_CLASS_NAME "] [c] WHERE [c].[class_type] = 0 "
    "AND ([c].[partition] IS NULL OR EXISTS (SELECT 1 FROM TABLE ([c].[partition]) AS [p] ([x]) "
    "WHERE [p].[x].[pname] IS NULL))";
  DB_QUERY_RESULT *result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE value;
  LIST_MOPS *lmops = NULL;
  int count, error, save;

  AU_SAVE_AND_DISABLE (save);

  count = db_compile_and_execute_local (query, &result, &query_error);
  if (count < 0)
    {
      goto end;
    }

  lmops = (LIST_MOPS *) malloc (sizeof (LIST_MOPS) + count * sizeof (MOP));
  if (lmops == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LIST_MOPS) + count * sizeof (MOP));
      goto end;
    }
  lmops->num = 0;

  for (error = db_query_first_tuple (result); error == DB_CURSOR_SUCCESS && lmops->num < count;
       error = db_query_next_tuple (result))
    {
      error = db_query_get_tuple_value (result, 0, &value);
      if (error != NO_ERROR)
	{
	  break;
	}
      if (!DB_IS_NULL (&value))
	{
	  lmops->mops[lmops->num++] = db_get_object (&value);
	}
    }
  if (error < 0)
    {
      locator_free_list_mops (lmops);
      lmops = NULL;
    }

end:
  if (result != NULL)
    {
      db_query_end (result);
    }
  AU_RESTORE (save);
  return lmops;
}

/*
 * stats_fetch_listed_class () - lock and fetch a class of stats_get_top_level_classes () at its turn
 *   return: NO_ERROR or error code
 *   classop(in):
 *   is_dropped(out): the class was dropped after the list was taken: it has no statistics left to update, and the run
 *                    goes on without it (CBRD-28234), the error cleared and returned for the progress. Any other
 *                    failure (a lock timeout, for one) is the run's.
 */
static int
stats_fetch_listed_class (MOP classop, bool * is_dropped)
{
  int error = NO_ERROR;

  /* the MOP may not be known as a class yet: au_fetch_class_force () would fetch it as an instance first, under a lock
   * that is stronger than a class needs */
  if (locator_fetch_class (classop, DB_FETCH_READ) == NULL)
    {
      /* no error is set for a class that the workspace already knows as deleted */
      error = er_errid ();
      if (error == NO_ERROR)
	{
	  error = ER_FAILED;
	}
    }

  *is_dropped = (error != NO_ERROR && WS_IS_DELETED (classop));
  if (*is_dropped)
    {
      er_clear ();
    }
  return error;
}

/*
 * stats_progress_clock_msec - monotonic clock for the progress of UPDATE STATISTICS ON ALL CLASSES
 *
 * return: msec from an arbitrary origin
 */
INT64
stats_progress_clock_msec (void)
{
  return std::chrono::duration_cast < std::chrono::milliseconds >
    (std::chrono::steady_clock::now ().time_since_epoch ()).count ();
}

/*
 * stats_log_update_progress - report the progress of UPDATE STATISTICS ON ALL CLASSES to the server event log
 *
 * return: none; a failure to report never fails the run and leaves the current error as it was
 *
 *   classop(in):
 *   phase(in): STATS_PROGRESS_STATISTICS or STATS_PROGRESS_HISTOGRAM
 *   state(in): STATS_PROGRESS_STARTED or STATS_PROGRESS_FINISHED
 *   seq(in): 1-based position of the class in the phase
 *   total(in): number of classes in the phase
 *   class_start_msec(in): stats_progress_clock_msec () when the class started
 *   run_start_msec(in): stats_progress_clock_msec () when the run started
 *   error(in): result of the class (finished only)
 */
void
stats_log_update_progress (MOP classop, int phase, int state, int seq, int total, INT64 class_start_msec,
			   INT64 run_start_msec, int error)
{
#if   defined (SERVER_MODE)
  INT64 now = stats_progress_clock_msec ();
  int class_ms = (int) std::min (now - class_start_msec, (INT64) INT_MAX);
  int elapsed_ms = (int) std::min (now - run_start_msec, (INT64) INT_MAX);

  /* a refused report leaves the current error too */
  er_stack_push ();
  const bool refused = STMT_FAIL_REFUSES (NET_SERVER_QST_LOG_STATS_PROGRESS);
  er_stack_pop ();
  if (refused)
    {
      return;
    }

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QST_LOG_STATS_PROGRESS);

  xqst_log_stats_progress (thread_p, WS_OID (classop), phase, state, seq, total, class_ms, elapsed_ms, error);

  exit_server (*thread_p);
#endif /* SERVER_MODE */
  /* SA_MODE has no server event log */
}

/*
 * stats_update_all_statistics -
 *
 * return:
 *   with_fullscan(in): true iff WITH FULLSCAN
 *   print_summary(in): print the summary line here; true only for WITH NO HISTOGRAM, which skips the
 *                      histogram pass that normally prints it
 *   run_start_msec(in): stats_progress_clock_msec () when the run started
 *
 * NOTE: the progress of each class goes to the server event log.
 */
int
stats_update_all_statistics (int with_fullscan, int print_summary, INT64 run_start_msec)
{
  int error = NO_ERROR;
  MOP class_mop = NULL;
  LIST_MOPS *lmops = NULL;
  int n_tables = 0, n_cols = 0;

  lmops = stats_get_top_level_classes ();
  if (lmops == NULL)
    {
      return ER_FAILED;
    }

  for (int i = 0; i < lmops->num; i++)
    {
      bool is_dropped;

      class_mop = lmops->mops[i];
      error = stats_fetch_listed_class (class_mop, &is_dropped);
      if (is_dropped)
	{
	  error = NO_ERROR;
	}
      else if (error != NO_ERROR)
	{
	  break;
	}
      else
	{
	  INT64 class_start_msec = stats_progress_clock_msec ();

	  stats_log_update_progress (class_mop, STATS_PROGRESS_STATISTICS, STATS_PROGRESS_STARTED, i + 1, lmops->num,
				     class_start_msec, run_start_msec, NO_ERROR);
	  error = stats_update_statistics (class_mop, with_fullscan);
	  stats_log_update_progress (class_mop, STATS_PROGRESS_STATISTICS, STATS_PROGRESS_FINISHED, i + 1, lmops->num,
				     class_start_msec, run_start_msec, error);
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	  n_tables++;
	  for (DB_ATTRIBUTE * att = db_get_attributes_force (class_mop); att != NULL; att = db_attribute_next (att))
	    {
	      n_cols++;
	    }
	}
    }

  locator_free_list_mops (lmops);

  if (error == NO_ERROR && print_summary && n_tables > 0)
    {
      /* WITH NO HISTOGRAM skips the histogram pass that normally prints this summary */
      fprintf (stdout, "Statistics updated successfully: %d table%s, %d column%s.\n", n_tables,
	       (n_tables == 1) ? "" : "s", n_cols, (n_cols == 1) ? "" : "s");
      fflush (stdout);
    }

  return error;
}

/*
 * update_histogram_for_all_classes () - update the statistics and build the histograms of every top-level class
 *                                       (UPDATE STATISTICS ON ALL CLASSES / optimizedb)
 *   return: NO_ERROR or error code
 *   with_fullscan(in): true iff WITH FULLSCAN
 *   random_seed(in): sampling seed
 *   skip_mops(in): classes to leave out of the histogram build (optimizedb --no-histogram-classes). Their
 *                  statistics are still updated and their existing histograms are kept as they are. NULL if none
 *   n_skip(in): number of entries in skip_mops
 *   run_start_msec(in): stats_progress_clock_msec () when the run started
 *
 * NOTE: each class is done once, the way UPDATE STATISTICS ON <class> does it: the histogram scan also updates
 *       the class statistics, from the same scan and in the caller's mode. A statistics pass ahead of it would
 *       only be overwritten. The progress of each class goes to the server event log as one statistics event
 *       pair.
 */
int
update_histogram_for_all_classes (int with_fullscan, int random_seed, MOP * skip_mops, int n_skip, INT64 run_start_msec)
{
  int error = NO_ERROR;
  MOP class_mop = NULL;
  LIST_MOPS *lmops = NULL;
  PT_HISTOGRAM_INFO histogram_info;
  int save;
  AU_SAVE_AND_DISABLE (save);

  lmops = stats_get_top_level_classes ();
  if (lmops == NULL)
    {
      AU_RESTORE (save);
      return ER_FAILED;
    }

  int n_tables = 0, n_cols = 0, n_hist_skipped = 0, n_excluded = 0;

  for (int i = 0; i < lmops->num; i++)
    {
      bool excluded = false;

      class_mop = lmops->mops[i];

      /* compare by OID rather than MOP pointer: the caller resolved its list through db_find_class (),
       * which yields the same MOP for a cached class but the OID is what identifies it */
      for (int k = 0; k < n_skip && skip_mops != NULL; k++)
	{
	  if (skip_mops[k] != NULL && OID_EQ (WS_OID (class_mop), WS_OID (skip_mops[k])))
	    {
	      excluded = true;
	      break;
	    }
	}
      INT64 class_start_msec = stats_progress_clock_msec ();

      stats_log_update_progress (class_mop, STATS_PROGRESS_STATISTICS, STATS_PROGRESS_STARTED, i + 1, lmops->num,
				 class_start_msec, run_start_msec, NO_ERROR);

      bool is_dropped;

      error = stats_fetch_listed_class (class_mop, &is_dropped);
      if (error != NO_ERROR)
	{
	  stats_log_update_progress (class_mop, STATS_PROGRESS_STATISTICS, STATS_PROGRESS_FINISHED, i + 1,
				     lmops->num, class_start_msec, run_start_msec, error);
	  if (is_dropped)
	    {
	      error = NO_ERROR;
	      /* a class of the skip list counts as excluded, or the warning below would call it not a top-level class */
	      if (excluded)
		{
		  n_excluded++;
		}
	      continue;
	    }
	  AU_RESTORE (save);
	  locator_free_list_mops (lmops);
	  return error;
	}

      if (excluded)
	{
	  /* no histogram scan updates the statistics of this class */
	  error = sm_update_statistics (class_mop, with_fullscan);
	}
      else
	{
	  histogram_info.target_columns = NULL;
	  histogram_info.bucket_count = -1;
	  /* the histogram scan rewrites the class statistics as well, so it runs in the caller's mode: fixed to
	   * sampling, it replaced the full-scan B-tree statistics of WITH FULLSCAN with sampled ones (CBRD-27836) */
	  histogram_info.with_fullscan = with_fullscan;
	  histogram_info.random_seed = random_seed;
	  int hist_skipped = 0;

	  error =
	    update_or_drop_histogram_helper (NULL, class_mop, true /* quiet */ , &histogram_info, DO_HISTOGRAM_CREATE,
					     &hist_skipped);
	  n_hist_skipped += hist_skipped;
	  if (error == ER_OBJ_INVALID_ARGUMENTS)
	    {
	      /* kept for parity with UPDATE STATISTICS ON <class>; the all-columns build does not return this today
	       * (a class with no histogrammable column is handled inside the helper, which updates its statistics) */
	      error = sm_update_statistics (class_mop, with_fullscan);
	    }
	}
      stats_log_update_progress (class_mop, STATS_PROGRESS_STATISTICS, STATS_PROGRESS_FINISHED, i + 1, lmops->num,
				 class_start_msec, run_start_msec, error);
      if (error != NO_ERROR)
	{
	  AU_RESTORE (save);
	  locator_free_list_mops (lmops);
	  return error;
	}

      if (excluded)
	{
	  n_excluded++;
	  continue;
	}

      n_tables++;
      for (DB_ATTRIBUTE * att = db_get_attributes_force (class_mop); att != NULL; att = db_attribute_next (att))
	{
	  n_cols++;
	}
    }
  AU_RESTORE (save);
  locator_free_list_mops (lmops);

  if (n_excluded < n_skip)
    {
      /* an entry that is a class but not a top-level one (a partition of a partitioned class) never
       * matches the list above; say so instead of dropping it silently */
      int n_missed = n_skip - n_excluded;

      fprintf (stderr, "Warning: %d of the %d classes to exclude %s and %s ignored.\n", n_missed, n_skip,
	       (n_missed == 1) ? "is not a top-level class" : "are not top-level classes",
	       (n_missed == 1) ? "was" : "were");
      fflush (stderr);
    }

  if (error == NO_ERROR && (n_tables > 0 || n_excluded > 0))
    {
      fprintf (stdout, "Statistics updated successfully: %d table%s, %d column%s", n_tables,
	       (n_tables == 1) ? "" : "s", n_cols, (n_cols == 1) ? "" : "s");
      if (n_hist_skipped > 0)
	{
	  fprintf (stdout, " (%d skipped: histogram type not supported)", n_hist_skipped);
	}
      if (n_excluded > 0)
	{
	  /* classes named by --no-histogram-classes: counted neither in the tables above nor as skipped */
	  fprintf (stdout, " (%d excluded)", n_excluded);
	}
      fprintf (stdout, ".\n");
      fflush (stdout);
    }

  return error;
}


/*
 * btree_add_index () -
 *
 * return:
 *
 *   btid(in):
 *   key_type(in):
 *   class_oid(in):
 *   attr_id(in):
 *   unique_pk(in):
 *
 * NOTE:
 */
int
btree_add_index (BTID * btid, TP_DOMAIN * key_type, OID * class_oid, int attr_id, int unique_pk)
{
  int error = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BTREE_ADDINDEX, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_ADDINDEX);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_DB_NO_MODIFICATIONS);

  btid = xbtree_add_index (thread_p, btid, key_type, class_oid, attr_id, unique_pk, 0, 0, 0);
  if (btid == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
    }

  exit_server (*thread_p);

  return error;
}

/*
 * btree_load_index -
 *
 * return:
 *
 *   btid(in):
 *   bt_name(in):
 *   key_type(in):
 *   class_oids(in):
 *   n_classes(in):
 *   n_attrs(in):
 *   attr_ids(in):
 *   hfids(in):
 *   unique_pk(in):
 *   fk_refcls_oid(in):
 *   fk_refcls_pk_btid(in):
 *   fk_name(in):
 *
 * NOTE:
 */
int
btree_load_index (BTID * btid, const char *bt_name, TP_DOMAIN * key_type, OID * class_oids, int n_classes, int n_attrs,
		  int *attr_ids, int *attrs_prefix_length, HFID * hfids, int unique_pk, int not_null_flag,
		  OID * fk_refcls_oid, BTID * fk_refcls_pk_btid, const char *fk_name, char *pred_stream,
		  int pred_stream_size, char *expr_stream, int expr_stream_size, int func_col_id,
		  int func_attr_index_start, SM_INDEX_STATUS index_status)
{
  int error = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BTREE_LOADINDEX, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_LOADINDEX);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_DB_NO_MODIFICATIONS);

  if (index_status == SM_ONLINE_INDEX_BUILDING_IN_PROGRESS)
    {
      /* the online loader rewrites its btid for each class in turn; like the CS path, keep the caller's btid */
      BTID local_btid = *btid;

      if (xbtree_load_online_index (thread_p, &local_btid, bt_name, key_type, class_oids, n_classes, n_attrs,
				    attr_ids, attrs_prefix_length, hfids, unique_pk, not_null_flag, fk_refcls_oid,
				    fk_refcls_pk_btid, fk_name, pred_stream, pred_stream_size, expr_stream,
				    expr_stream_size, func_col_id, func_attr_index_start,
#if defined (SERVER_MODE)
				    ib_get_thread_count (true)
#else
				    1
#endif
	  ) == NULL)
	{
	  btid = NULL;
	}
    }
  else
    {
      btid =
	xbtree_load_index (thread_p, btid, bt_name, key_type, class_oids, n_classes, n_attrs, attr_ids,
			   attrs_prefix_length, hfids, unique_pk, not_null_flag, fk_refcls_oid, fk_refcls_pk_btid,
			   fk_name, pred_stream, pred_stream_size, expr_stream, expr_stream_size, func_col_id,
			   func_attr_index_start, ib_get_thread_count (false));
    }

  if (btid == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
    }
  else
    {
      error = NO_ERROR;
    }

  exit_server (*thread_p);

  return error;
}

/*
 * btree_delete_index -
 *
 * return:
 *
 *   btid(in):
 *
 * NOTE:
 */
int
btree_delete_index (BTID * btid)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BTREE_DELINDEX, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_DELINDEX);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xbtree_delete_index (thread_p, btid);

  exit_server (*thread_p);

  return success;
}

/*
 * locator_log_force_nologging -
 *
 * return:
 *
 * NOTE:
 */
int
locator_log_force_nologging (void)
{
  int success = ER_FAILED;

  THREAD_ENTRY *thread_p = enter_server ();

  success = log_set_no_logging ();

  exit_server (*thread_p);

  return success;
}

/*
 * locator_remove_class_from_index -
 *
 * return:
 *
 *   oid(in):
 *   btid(in):
 *   hfid(in):
 *
 * NOTE:
 */
int
locator_remove_class_from_index (OID * oid, BTID * btid, HFID * hfid)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_REM_CLASS_FROM_INDEX, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_REM_CLASS_FROM_INDEX);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xlocator_remove_class_from_index (thread_p, oid, btid, hfid);

  exit_server (*thread_p);

  return success;
}

/*
 * btree_find_unique -
 *
 * return:
 *
 *   btid(in):
 *   key(in):
 *   class_oid(in):
 *   oid(in):
 *
 * NOTE:
 */
BTREE_SEARCH
btree_find_unique (BTID * btid, DB_VALUE * key, OID * class_oid, OID * oid)
{
  BTREE_SEARCH status = BTREE_ERROR_OCCURRED;

  if (btid == NULL || key == NULL || class_oid == NULL || oid == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return BTREE_ERROR_OCCURRED;
    }

  if (STMT_FAIL_REFUSES (NET_SERVER_BTREE_FIND_UNIQUE))
    {
      OID_SET_NULL (oid);
      return BTREE_ERROR_OCCURRED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_FIND_UNIQUE);
  status = xbtree_find_unique (thread_p, btid, S_SELECT_WITH_LOCK, key, class_oid, oid, false);
  exit_server (*thread_p);
  return status;

}

/*
 * btree_find_multi_uniques () - search a list of indexes of a specified class for a list of values
 * return: index search result or BTREE_ERROR_OCCURRED
 * class_oid (in) : class OID
 * pruning_type (in) : pruning type
 * btids (in)	  : list of indexes to search
 * keys (in)	  : list of values to search for
 * count (in)	  : number of indexes
 * op_type (in)	  : operation type
 * oids (in/out)  : found OIDs
 * oids_count (in/out) : number of OIDs found
 */
BTREE_SEARCH
btree_find_multi_uniques (OID * class_oid, int pruning_type, BTID * btids, DB_VALUE * keys, int count,
			  SCAN_OPERATION_TYPE op_type, OID ** oids, int *oids_count)
{
  BTREE_SEARCH result = BTREE_KEY_NOTFOUND;
  OID *local_oids = NULL;
  int local_count = 0;

  if (STMT_FAIL_REFUSES (NET_SERVER_BTREE_FIND_MULTI_UNIQUES))
    {
      *oids_count = 0;
      *oids = NULL;
      return BTREE_ERROR_OCCURRED;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_FIND_MULTI_UNIQUES);

  result =
    xbtree_find_multi_uniques (thread_p, class_oid, pruning_type, btids, keys, count, op_type, &local_oids,
			       &local_count);
  if (result == BTREE_ERROR_OCCURRED)
    {
      exit_server (*thread_p);
      return result;
    }

  /* need to copy memory from server context to local context */
  if (local_count > 0)
    {
      *oids = (OID *) malloc (local_count * sizeof (OID));
      if (*oids == NULL)
	{
	  db_private_free (thread_p, local_oids);
	  exit_server (*thread_p);
	  return BTREE_ERROR_OCCURRED;
	}
      *oids_count = local_count;
      memcpy (*oids, local_oids, local_count * sizeof (OID));
      db_private_free (thread_p, local_oids);
    }

  exit_server (*thread_p);

  return result;
}

/*
 * btree_class_test_unique -
 *
 * return:
 *
 *   buf(in):
 *   buf_size(in):
 *
 * NOTE:
 */
int
btree_class_test_unique (char *buf, int buf_size)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BTREE_CLASS_UNIQUE_TEST, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_CLASS_UNIQUE_TEST);

  success = xbtree_class_test_unique (thread_p, buf, buf_size);

  exit_server (*thread_p);

  return success;
}

/*
 * btree_compact_overflow () - CBRD-27401: ALTER INDEX ... COMPACT. Compacts the overflow OID chains of an index on
 *			       the server.
 *
 * return		: Error code.
 * btid (in)		: B-tree identifier.
 * fill_factor (in)	: Target fill ratio in percent.
 * keys_compacted (out) : Number of keys whose chain lost at least one page.
 * pages_freed (out)	: Number of overflow pages deallocated.
 * pairs_skipped (out)	: Number of page pairs and keys that could not be compacted until vacuum catches up (no OID
 *			  boundary in a page pair, or no stable object in a key's leaf record).
 */
int
btree_compact_overflow (BTID * btid, int fill_factor, INT64 * keys_compacted, INT64 * pages_freed,
			INT64 * pairs_skipped)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BTREE_COMPACT_OVERFLOW, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_COMPACT_OVERFLOW);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xbtree_compact_overflow (thread_p, btid, fill_factor, keys_compacted, pages_freed, pairs_skipped);

  exit_server (*thread_p);

  return success;
}

/*
 * qfile_get_list_file_page -
 *
 * return:
 *
 *   query_id(in):
 *   volid(in):
 *   pageid(in):
 *   buffer(in):
 *   buffer_size(in):
 *
 * NOTE:
 */
int
qfile_get_list_file_page (QUERY_ID query_id, VOLID volid, PAGEID pageid, char *buffer, int *buffer_size)
{
  int success;
  int page_size;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LS_GET_LIST_FILE_PAGE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LS_GET_LIST_FILE_PAGE);

  success = xqfile_get_list_file_page (thread_p, query_id, volid, pageid, buffer, &page_size);

  exit_server (*thread_p);

  return success;
}

/*
 * qmgr_prepare_query - Send a SERVER_QM_PREPARE request to the server
 *
 * Send XASL stream and receive XASL file id (XASL_ID) as a result.
 * If xasl_buffer == NULL, the server will look up the XASL cache and then
 * return the cached XASL file id if found, otherwise return NULL.
 * This function is a counter part to sqmgr_prepare_query().
 *
 * return: Error Code.
 *
 *   context(in): query string & plan
 *   stream(in/out): xasl stream, size, xasl ID & xasl_header
 *
 * NOTE: If xasl_header_p is not null, also XASL node header will be requested
 */
int
qmgr_prepare_query (COMPILE_CONTEXT * context, xasl_stream * stream)
{
  int error_code = NO_ERROR;
  XASL_STREAM server_stream;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QM_QUERY_PREPARE, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_PREPARE);

  /* We cannot use the stream created on client context. XASL cache will save the stream in cache entry, and what an
   * entry keeps is a block of the plan pool.
   * Duplicate the stream for server context.
   */
  server_stream.xasl_id = stream->xasl_id;
  server_stream.xasl_header = stream->xasl_header;
  server_stream.stmt_info = stream->stmt_info;
  server_stream.buffer_size = stream->buffer_size;
  if (stream->buffer_size > 0)
    {
      server_stream.buffer = xcache_alloc_block (stream->buffer_size);
      if (server_stream.buffer == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  exit_server (*thread_p);
	  return error_code;
	}
      memcpy (server_stream.buffer, stream->buffer, stream->buffer_size);
    }
  else
    {
      /* No stream. This is just a lookup for existing entry. */
      server_stream.buffer = NULL;
    }

  INIT_XASL_NODE_HEADER (server_stream.xasl_header);

  /* call the server routine of query prepare */
  error_code = xqmgr_prepare_query (thread_p, context, &server_stream);
  if (server_stream.buffer != NULL)
    {
      xcache_free_block (server_stream.buffer);
      server_stream.buffer = NULL;
    }
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
    }

  exit_server (*thread_p);

  return error_code;

}

/* free the values qmgr_server_db_values made */
static void
qmgr_free_server_db_values (THREAD_ENTRY * thread_p, int dbval_cnt, DB_VALUE * server_db_values)
{
  if (server_db_values != NULL)
    {
      for (int i = 0; i < dbval_cnt; i++)
	{
	  db_value_clear (&server_db_values[i]);
	}
      db_private_free (thread_p, server_db_values);
    }
}

/*
 * qmgr_server_db_values () - the bound values as the server takes them, in the server's allocation: an object as its
 *   OID, as the client's packing sends it in CS mode (CBRD-27583: the plans the server makes before the rows take an
 *   object's values as OIDs)
 *   return: the values, NULL without values or on error (when *error is set)
 */
static DB_VALUE *
qmgr_server_db_values (THREAD_ENTRY * thread_p, int dbval_cnt, const DB_VALUE * dbvals, bool * error)
{
  DB_VALUE *server_db_values;
  OID *oid;
  int i;

  *error = false;
  if (dbval_cnt <= 0)
    {
      return NULL;
    }

  server_db_values = (DB_VALUE *) db_private_alloc (thread_p, dbval_cnt * sizeof (DB_VALUE));
  if (server_db_values == NULL)
    {
      *error = true;
      return NULL;
    }
  for (i = 0; i < dbval_cnt; i++)
    {
      db_make_null (&server_db_values[i]);
    }
  for (i = 0; i < dbval_cnt; i++)
    {
      switch (DB_VALUE_TYPE (&dbvals[i]))
	{
	case DB_TYPE_OBJECT:
	  /* server cannot handle objects, convert to OID instead */
	  oid = ws_identifier (db_get_object (&dbvals[i]));
	  if (oid != NULL)
	    {
	      db_make_oid (&server_db_values[i], oid);
	    }
	  break;

	default:
	  /* Clone value */
	  if (db_value_clone ((DB_VALUE *) (&dbvals[i]), &server_db_values[i]) != NO_ERROR)
	    {
	      qmgr_free_server_db_values (thread_p, dbval_cnt, server_db_values);
	      *error = true;
	      return NULL;
	    }
	  break;
	}
    }
  return server_db_values;
}


#if defined (SERVER_MODE)
/*
 * qmgr_attach_first_page_copy - give a driver session's client half the first page of its result, as
 *                               sqmgr_execute_query sends it to a client
 *
 *   list_id(in/out): the copy goes to last_pgptr, a buffer of the session while one is idle, which the result's
 *                    cursor takes over and cursor_free_list_id gives back or frees
 *
 * NOTE: the cursor reads that page after the query ended (the generated keys of an autocommit insert), when
 *       the page of the list file is gone.  Without the copy the read goes to the list file, which works
 *       while the query is alive.
 */
static void
qmgr_attach_first_page_copy (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id)
{
  PAGE_PTR page_ptr;
  char *page_copy;

  if (list_id == NULL || VPID_ISNULL (&list_id->first_vpid) || list_id->tfile_vfid == NULL
      || list_id->last_pgptr != NULL)
    {
      return;
    }

  page_copy = csc_first_page_acquire ();
  if (page_copy == NULL)
    {
      page_copy = (char *) malloc (DB_PAGESIZE);
      if (page_copy == NULL)
	{
	  return;
	}
    }

  page_ptr = qmgr_get_old_page (thread_p, &list_id->first_vpid, list_id->tfile_vfid);
  if (page_ptr == NULL)
    {
      cursor_free_first_page (page_copy);
      return;
    }

  memcpy (page_copy, page_ptr, DB_PAGESIZE);
  qmgr_free_old_page_and_init (thread_p, page_ptr, list_id->tfile_vfid);

  list_id->last_pgptr = page_copy;
}
#endif /* SERVER_MODE */

/*
 * qmgr_execute_query - Send a SERVER_QM_EXECUTE request to the server
 *
 * Send XASL file id and parameter values if exist and receive list file id
 * that contains query result. If an error occurs, return NULL QFILE_LIST_ID.
 * This function is a counter part to sqmgr_execute_query().
 */
/*
 * qmgr_execute_query -
 *
 * return:
 *
 *   xasl_id(in):
 *   query_idp(in):
 *   dbval_cnt(in):
 *   dbvals(in):
 *   flag(in):
 *   clt_cache_time(in):
 *   srv_cache_time(in):
 *   query_timeout(in):
 *   end_of_queries(in):
 *
 * NOTE:
 */
QFILE_LIST_ID *
qmgr_execute_query (const XASL_ID * xasl_id, QUERY_ID * query_idp, int dbval_cnt, const DB_VALUE * dbvals,
		    QUERY_FLAG flag, CACHE_TIME * clt_cache_time, CACHE_TIME * srv_cache_time, int query_timeout)
{
  QFILE_LIST_ID *list_id = NULL;
  bool error;
  bool save_query_request;

#if defined (SERVER_MODE)
  char *query_info = NULL;
  int query_info_length = 0;

  /* a locator among the host variables must be one this client was given, or name a table the user may read */
  for (int i = 0; i < dbval_cnt; i++)
    {
      if (internal_lob_locator_check_value (&dbvals[i]) != NO_ERROR)
	{
	  return NULL;
	}
    }

  /* nothing commits inside a stream (tran_commit), the server's own auto-commit included */
  if (stream_from_is_open ())
    {
      flag &= ~(TRAN_AUTO_COMMIT | EXECUTE_QUERY_WITH_COMMIT);
    }
#endif

  if (FI_INSERTED (FI_TEST_QMGR_EXECUTE_INTERRUPT_CLEARED))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      er_clear ();
    }
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QM_QUERY_EXECUTE, NULL);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_EXECUTE);

  /* reallocate dbvals to use server allocation */
  DB_VALUE *server_db_values = qmgr_server_db_values (thread_p, dbval_cnt, dbvals, &error);
  if (!error && xtran_refuse_in_prepared_tran (thread_p) == NO_ERROR)
    {
      /* call the server routine of query execute */
      save_query_request = sp_Sa_query_request;
      sp_Sa_query_request = true;
#if defined (SERVER_MODE)
      /* the execute ends the queries the session closed, but for those a statement holds. They are taken off the list
       * first: a stored procedure the query calls closes queries of its own meanwhile */
      QUERY_ID closed_queries[client_session_context::DEFERRED_END_QUERIES];
      const int closed_count = qmgr_closed_queries_held ()? 0 : qmgr_take_deferred_queries (closed_queries);
      callback_request_scope callbacks;

      list_id =
	sqmgr_execute_query_inprocess (thread_p, xasl_id, query_idp, dbval_cnt, server_db_values, &flag, clt_cache_time,
				       srv_cache_time, query_timeout, &query_info, &query_info_length);
      qmgr_attach_first_page_copy (thread_p, list_id);
      if (closed_count > 0)
	{
	  /* only now: until they end, they keep the cached results that this execution may have read */
	  er_stack_push ();
	  for (int i = 0; i < closed_count; i++)
	    {
	      (void) xqmgr_end_query (thread_p, closed_queries[i]);
	    }
	  er_stack_pop ();
	}
#else
      list_id =
	xqmgr_execute_query (thread_p, xasl_id, query_idp, dbval_cnt, server_db_values, &flag, clt_cache_time,
			     srv_cache_time, query_timeout, NULL);
#endif
      sp_Sa_query_request = save_query_request;
    }
  qmgr_free_server_db_values (thread_p, dbval_cnt, server_db_values);

#if defined (SERVER_MODE)
  /* the client half frees this clone without qfile_clear_list_id (cursor_free_list_id), as it frees a list it
   * unpacked from the wire: the server's count of it ends here */
  qfile_update_qlist_count (thread_p, list_id, -1);
#endif

  exit_server (*thread_p);

#if defined (SERVER_MODE)
  if (query_info != NULL)
    {
      /* the slow query text of the reply, which the driver session writes to its SQL log */
      db_set_execution_plan (query_info, query_info_length);
      free_and_init (query_info);
    }
#endif

  return list_id;
}

/*
 * qmgr_prepare_and_execute_query -
 *
 * return:
 *
 *   xasl_stream(in):
 *   xasl_stream_size(in):
 *   query_id(in):
 *   dbval_cnt(in):
 *   dbval_ptr(in):
 *   flag(in):
 *   query_timeout(in):
 *
 * NOTE:
 */
QFILE_LIST_ID *
qmgr_prepare_and_execute_query (char *xasl_stream, int xasl_stream_size, QUERY_ID * query_idp, int dbval_cnt,
				DB_VALUE * dbval_ptr, QUERY_FLAG flag, int query_timeout)
{
  QFILE_LIST_ID *regu_result = NULL;
  bool error;

#if defined (SERVER_MODE)
  /* a locator among the host variables must be one this client was given, or name a table the user may read */
  for (int i = 0; i < dbval_cnt; i++)
    {
      if (internal_lob_locator_check_value (&dbval_ptr[i]) != NO_ERROR)
	{
	  return NULL;
	}
    }
#endif

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QM_QUERY_PREPARE_AND_EXECUTE, NULL);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_PREPARE_AND_EXECUTE);
  bool save_query_request = sp_Sa_query_request;

  /* CBRD-27583: an object as its OID, as qmgr_execute_query sends it */
  DB_VALUE *server_db_values = qmgr_server_db_values (thread_p, dbval_cnt, dbval_ptr, &error);
  if (!error && xtran_refuse_in_prepared_tran (thread_p) == NO_ERROR)
    {
      sp_Sa_query_request = true;
      regu_result =
	xqmgr_prepare_and_execute_query (thread_p, xasl_stream, xasl_stream_size, query_idp, dbval_cnt,
					 server_db_values, &flag, query_timeout);
      sp_Sa_query_request = save_query_request;
#if defined (SERVER_MODE)
      qmgr_attach_first_page_copy (thread_p, regu_result);
#endif
    }
  qmgr_free_server_db_values (thread_p, dbval_cnt, server_db_values);

#if defined (SERVER_MODE)
  /* freed by the client half without qfile_clear_list_id, as qmgr_execute_query's */
  qfile_update_qlist_count (thread_p, regu_result, -1);
#endif

  exit_server (*thread_p);

  return regu_result;
}

/*
 * qmgr_end_query -
 *
 * return:
 *
 *   query_id(in):
 *
 * NOTE:
 */
int
qmgr_end_query (QUERY_ID query_id)
{
  int success = ER_FAILED;

#if defined (SERVER_MODE)
  if (csc_bracket_is_active ())
    {
      client_session_context *const ctx = csc_current ();

      if (ctx->end_query_tran_index != tm_Tran_index)
	{
	  /* the session registered again since: the server ended those with the old registration */
	  ctx->deferred_end_query_count = 0;
	  ctx->end_query_tran_index = tm_Tran_index;
	}
      ctx->deferred_end_queries[ctx->deferred_end_query_count++] = query_id;
      if (ctx->deferred_end_query_count < client_session_context::DEFERRED_END_QUERIES)
	{
	  return NO_ERROR;
	}

      THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_END);

      success = qmgr_end_deferred_queries (thread_p);

      exit_server (*thread_p);

      return success;
    }
#endif

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_END);

  success = xqmgr_end_query (thread_p, query_id);

  exit_server (*thread_p);

  return success;
}

/*
 * qmgr_hold_closed_queries () - hold the closed queries off the execute requests that do not commit, or stop
 *   hold(in): whether to hold them
 *
 * The query of a cached subquery keeps its cache entry in use, and a full cache may delete the entry once the query
 * ends. The statement reads the entry after the subquery, maybe after other requests of its own (a MERGE that the
 * client runs in parts), so its subqueries hold the closed queries until the statement has run.
 */
void
qmgr_hold_closed_queries (bool hold)
{
#if defined (SERVER_MODE)
  if (csc_bracket_is_active ())
    {
      csc_current ()->deferred_end_queries_held = hold;
    }
#endif
}

/*
 * qmgr_closed_queries_held () - whether the closed queries are held (qmgr_hold_closed_queries ())
 *   return: true while they are held
 */
bool
qmgr_closed_queries_held (void)
{
#if defined (SERVER_MODE)
  return csc_bracket_is_active () && csc_current ()->deferred_end_queries_held;
#else
  return false;
#endif
}

/*
 * qm_query_drop_all_plan - Send a SERVER_QM_DROP_ALL_PLAN request to the server
 *
 * Request the server to clear all XASL cache entires out. When the client
 * want to delete all cached query plans, this function will be used.
 * This function is a counter part to sqmgr_drop_all_query_plans().
 */
/*
 * qmgr_drop_all_query_plans -
 *
 * return:
 *
 * NOTE:
 */
int
qmgr_drop_all_query_plans (void)
{
  int status;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QM_QUERY_DROP_ALL_PLANS, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_DROP_ALL_PLANS);

  /* call the server routine of query drop plan */
  status = xqmgr_drop_all_query_plans (thread_p);

  exit_server (*thread_p);

  return status;
}

/*
 * qmgr_bind_variant - Send a NET_SERVER_QM_BIND_VARIANT request: find or reserve the plan
 *   variant of a cached query that suits a fingerprint, or register the plan a reserved variant
 *   compiled to
 *   (bind_variant.h). This function is a counter part to sqmgr_bind_variant().
 *
 * return     : error code
 * req (in)   : the request
 * reply (out): the outcome and the query's variant directory
 */
int
qmgr_bind_variant (const BIND_VARIANT_REQUEST * req, BIND_VARIANT_REPLY * reply)
{
  int status;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QM_BIND_VARIANT, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_BIND_VARIANT);

  status = xcache_bind_variant (thread_p, req, reply);

  exit_server (*thread_p);

  return status;
}

/*
 * qmgr_drop_query_plans_by_sha1 - Send a SERVER_QM_DROP_BY_SHA1 request to the server
 *
 * Request the server to clear sha1 XASL cache entries out. When the client
 * want to delete cached query plans for sha1, this function will be used.
 * This function is a counter part to sqmgr_drop_query_plans_by_sha1().
 */
/*
 * qmgr_drop_query_plans_by_sha1 -
 *
 * return:
 *
 * NOTE:
 */
int
qmgr_drop_query_plans_by_sha1 (const char *sha1)
{
  int status;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QM_QUERY_DROP_SHA1_PLANS, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_DROP_SHA1_PLANS);

  /* call the server routine of query drop plan */
  status = xqmgr_drop_query_plans_by_sha1 (thread_p, sha1);

  exit_server (*thread_p);

  return status;
}

/*
 * qmgr_get_xasl_stmt_info - Send a NET_SERVER_QM_QUERY_GET_STMT_INFO request to the server
 *
 * return: NO_ERROR or error code
 *
 *   xasl_id(in): the XASL
 *   stmt_info(out): its stmt_flags and the classes it writes
 *   found(out): whether the XASL cache still has the XASL
 *
 * NOTE: This function is a counter part to sqmgr_get_xasl_stmt_info().
 */
int
qmgr_get_xasl_stmt_info (const XASL_ID * xasl_id, XASL_STMT_INFO * stmt_info, bool * found)
{
  int error;

  if (STMT_FAIL_REFUSES (NET_SERVER_QM_QUERY_GET_STMT_INFO))
    {
      *found = false;
      return er_errid ();
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_GET_STMT_INFO);

  error = xqmgr_get_xasl_stmt_info (thread_p, xasl_id, stmt_info, found);

  exit_server (*thread_p);

  return error;
}

/*
 * qmgr_drop_query_clones - Send a NET_SERVER_QM_QUERY_DROP_CLONES request to the server
 *
 * return: NO_ERROR or error code
 *
 *   sha1(in): sha1 of the plans whose clones are dropped; NULL for all plans
 */
int
qmgr_drop_query_clones (const char *sha1)
{
  int status;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_DROP_CLONES);

  status = xqmgr_drop_query_clones (thread_p, sha1);

  exit_server (*thread_p);

  return status;
}

/*
 * qmgr_dump_query_plans -
 *
 * return:
 *
 *   outfp(in):
 *
 * NOTE:
 */
void
qmgr_dump_query_plans (FILE * outfp)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QM_QUERY_DUMP_PLANS,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_DUMP_PLANS);

  xqmgr_dump_query_plans (thread_p, outfp);

  exit_server (*thread_p);
}

/*
 * qmgr_dump_query_cache -
 *
 * return:
 *
 *   outfp(in):
 *
 * NOTE:
 */
void
qmgr_dump_query_cache (FILE * outfp)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QM_QUERY_DUMP_CACHE,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QM_QUERY_DUMP_CACHE);

  xqmgr_dump_query_cache (thread_p, outfp);

  exit_server (*thread_p);
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * qp_get_sys_timestamp -
 *
 * return:
 *
 *   value(in):
 *
 * NOTE:
 */
int
qp_get_sys_timestamp (DB_VALUE * value)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QPROC_GET_SYS_TIMESTAMP, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QPROC_GET_SYS_TIMESTAMP);

  db_sys_timestamp (value);

  exit_server (*thread_p);

  return NO_ERROR;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * serial_get_current_value -
 *
 * return:
 *
 *   value(in):
 *   oid(in):
 *
 * NOTE:
 */
int
serial_get_current_value (DB_VALUE * value, OID * oid_p, int cached_num)
{
  int error = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QPROC_GET_CURRENT_VALUE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QPROC_GET_CURRENT_VALUE);

  error = xserial_get_current_value (thread_p, value, oid_p, cached_num);

  exit_server (*thread_p);

  return error;
}

/*
 * serial_get_next_value -
 *
 * return:
 *
 *   value(in):
 *   oid(in):
 *
 * NOTE:
 */
int
serial_get_next_value (DB_VALUE * value, OID * oid_p, int cached_num, int num_alloc, int is_auto_increment)
{
  int error;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QPROC_GET_NEXT_VALUE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QPROC_GET_NEXT_VALUE);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_DB_NO_MODIFICATIONS);

  /*
   * If a client wants to generate AUTO_INCREMENT value during client-side
   * insertion, a server should update LAST_INSERT_ID on a session.
   */
  error = xserial_get_next_value (thread_p, value, oid_p, cached_num, num_alloc, is_auto_increment, true);

  exit_server (*thread_p);

  return error;
}

/*
 * serial_decache -
 *
 * return: NO_ERROR or error status
 *
 *   oid(in):
 *
 * NOTE:
 */
int
serial_decache (OID * oid)
{
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SERIAL_DECACHE, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SERIAL_DECACHE);

  xserial_decache (thread_p, oid);

  exit_server (*thread_p);

  return NO_ERROR;
}

/*
 * synonym_remove_xasl_by_oid -
 *
 * return: NO_ERROR or error status
 *
 *   oid(in):
 *
 * NOTE:
 */
int
synonym_remove_xasl_by_oid (OID * oid)
{
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SYNONYM_REMOVE_XASL_BY_OID, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SYNONYM_REMOVE_XASL_BY_OID);

  assert (oid != NULL);
  xsynonym_remove_xasl_by_oid (thread_p, oid);

  exit_server (*thread_p);

  return NO_ERROR;
}

/*
 * perfmon_server_start_stats -
 *
 * return:
 *
 * NOTE:
 */
int
perfmon_server_start_stats (void)
{
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_MNT_SERVER_START_STATS, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_MNT_SERVER_START_STATS);
  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);

  perfmon_start_watch (thread_p);

  exit_server (*thread_p);

  return NO_ERROR;
}

/*
 * perfmon_server_stop_stats -
 *
 * return:
 *
 * NOTE:
 */
int
perfmon_server_stop_stats (void)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_MNT_SERVER_STOP_STATS, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_MNT_SERVER_STOP_STATS);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);

  perfmon_stop_watch (thread_p);

  exit_server (*thread_p);
  return NO_ERROR;
}

/*
 * perfmon_server_copy_stats -
 *
 * return:
 *
 *   to_stats(in):
 *
 * NOTE:
 */
int
perfmon_server_copy_stats (UINT64 * to_stats)
{

  if (STMT_FAIL_REFUSES (NET_SERVER_MNT_SERVER_COPY_STATS))
    {
      disable_perfmon_start_stats ();
      return er_errid ();
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_MNT_SERVER_COPY_STATS);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);

  xperfmon_server_copy_stats (thread_p, to_stats, true);

  exit_server (*thread_p);
  return NO_ERROR;
}

/*
 * perfmon_server_copy_global_stats -
 *
 * return:
 *
 *   to_stats(in):
 *
 * NOTE:
 */
int
perfmon_server_copy_global_stats (UINT64 * to_stats)
{

  if (STMT_FAIL_REFUSES (NET_SERVER_MNT_SERVER_COPY_GLOBAL_STATS))
    {
      disable_perfmon_start_stats ();
      return er_errid ();
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_MNT_SERVER_COPY_GLOBAL_STATS);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);

  xperfmon_server_copy_global_stats (to_stats);

  exit_server (*thread_p);
  return NO_ERROR;
}

/*
 * catalog_check_rep_dir -
 *
 * return:
 *
 *   class_id(in):
 *   rep_dir_p(out):
 *
 * NOTE:
 */
int
catalog_check_rep_dir (OID * class_id, OID * rep_dir_p)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_CT_CHECK_REP_DIR, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_CT_CHECK_REP_DIR);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_FAILED);

  success = xcatalog_check_rep_dir (thread_p, class_id, rep_dir_p);

  exit_server (*thread_p);

  return success;
}

/*
 * thread_kill_tran_index -
 *
 * return:
 *
 *   kill_tran_index(in):
 *   kill_user(in):
 *   kill_host(in):
 *   kill_pid(in):
 *
 * NOTE:
 */
int
thread_kill_tran_index (int kill_tran_index, char *kill_user, char *kill_host, int kill_pid)
{
#if   defined(SERVER_MODE)
  int success;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_CSS_KILL_TRANSACTION, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_CSS_KILL_TRANSACTION);
  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);

  success = (xlogtb_kill_tran_index (thread_p, kill_tran_index, kill_user, kill_host, kill_pid) == NO_ERROR
	     ? NO_ERROR : ER_FAILED);

  exit_server (*thread_p);

  return success;
#else /* !SERVER_MODE */
  er_log_debug (ARG_FILE_LINE, "css_kill_client: THIS IS ONLY a C/S function");
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * thread_kill_or_interrupt_tran -
 *
 * return:
 *
 *   tran_index_list(in):
 *   num_tran_index(in):
 *   is_dba_group_member(in):
 *   interrupt_only(in):
 *   num_killed(out):
 *
 * NOTE:
 */
int
thread_kill_or_interrupt_tran (int *tran_index_list, int num_tran_index, bool is_dba_group_member, bool interrupt_only,
			       int *num_killed)
{
#if   defined (SERVER_MODE)
  /* the loop of sthread_kill_or_interrupt_tran; the victims' errors land on this thread, not on a request worker */
  int success = NO_ERROR;
  int i;
  bool killed_self = false;
  /* only a csql session reports killing its own transaction as server-down abort */
  bool is_csql = BOOT_CSQL_CLIENT_TYPE (db_get_client_type ())
    || (csc_bracket_is_active () && *csc_render_stdout_slot () != NULL);

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_CSS_KILL_OR_INTERRUPT_TRANSACTION, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_CSS_KILL_OR_INTERRUPT_TRANSACTION);

  *num_killed = 0;
  for (i = 0; i < num_tran_index; i++)
    {
      /* the server decides the DBA group membership from the session's registered user (CBRD-27447) */
      int error = xlogtb_kill_or_interrupt_tran (thread_p, tran_index_list[i], interrupt_only);
      if (error == ER_KILL_TR_NOT_ALLOWED)
	{
	  success = error;
	  break;
	}
      if (error == NO_ERROR)
	{
	  (*num_killed)++;
	  killed_self = killed_self || (is_csql && !interrupt_only && tran_index_list[i] == thread_p->tran_index);
	}
      er_clear ();
    }

  if (killed_self && success == NO_ERROR)
    {
      success = ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, success, 0);
    }

  exit_server (*thread_p);

  return success;
#else /* SA_MODE */
  er_log_debug (ARG_FILE_LINE, "thread_kill_or_interrupt_tran: THIS IS ONLY a C/S function");
  return ER_FAILED;
#endif /* SA_MODE */
}

/*
 * thread_dump_cs_stat -
 *
 * return:
 *
 *   outfp(in):
 */
void
thread_dump_cs_stat (FILE * outfp)
{
#if defined (SERVER_MODE)
  csect_dump_statistics (outfp);
#else
  er_log_debug (ARG_FILE_LINE, "thread_dump_cs_stat: THIS IS ONLY a C/S function");
#endif
  return;
}

/*
 * logtb_get_pack_tran_table -
 *
 * return:
 *
 *   buffer_p(in):
 *   size_p(in):
 *   include_query_exec_info(in):
 *
 * NOTE:
 */
int
logtb_get_pack_tran_table (char **buffer_p, int *size_p, bool include_query_exec_info)
{
  int error;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_GETPACK_TRANTB, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_GETPACK_TRANTB);

  error = xlogtb_get_pack_tran_table (thread_p, buffer_p, size_p, include_query_exec_info);

  exit_server (*thread_p);

  return error;
}

/*
 * logtb_free_trans_info - Free transaction table information
 *   return: none
 *   info(in): TRANS_INFO to be freed
 */
void
logtb_free_trans_info (TRANS_INFO * info)
{
  int i;

  if (info == NULL)
    {
      return;
    }

  for (i = 0; i < info->num_trans; i++)
    {
      if (info->tran[i].db_user != NULL)
	{
	  db_private_free_and_init (NULL, info->tran[i].db_user);
	}
      if (info->tran[i].program_name != NULL)
	{
	  db_private_free_and_init (NULL, info->tran[i].program_name);
	}
      if (info->tran[i].login_name != NULL)
	{
	  db_private_free_and_init (NULL, info->tran[i].login_name);
	}
      if (info->tran[i].host_name != NULL)
	{
	  db_private_free_and_init (NULL, info->tran[i].host_name);
	}

      if (info->include_query_exec_info)
	{
	  if (info->tran[i].query_exec_info.query_stmt)
	    {
	      db_private_free_and_init (NULL, info->tran[i].query_exec_info.query_stmt);
	    }
	  if (info->tran[i].query_exec_info.wait_for_tran_index_string)
	    {
	      db_private_free_and_init (NULL, info->tran[i].query_exec_info.wait_for_tran_index_string);
	    }
	  if (info->tran[i].query_exec_info.sql_id)
	    {
	      db_private_free_and_init (NULL, info->tran[i].query_exec_info.sql_id);
	    }
	}
      else
	{
	  assert_release (info->tran[i].query_exec_info.query_stmt == NULL);
	  assert_release (info->tran[i].query_exec_info.wait_for_tran_index_string == NULL);
	}
    }
  free_and_init (info);
}

/*
 * logtb_get_trans_info - Get transaction table information which identifies
 *                        active transactions
 * include_query_exec_info(in) :
 *   return: TRANS_INFO array or NULL
 */
TRANS_INFO *
logtb_get_trans_info (bool include_query_exec_info)
{
  TRANS_INFO *info = NULL;
  char *buffer, *ptr;
  int num_trans, bufsize, i;
  int error;

  error = logtb_get_pack_tran_table (&buffer, &bufsize, include_query_exec_info);
  if (error != NO_ERROR || buffer == NULL)
    {
      return NULL;
    }

  ptr = buffer;
  ptr = or_unpack_int (ptr, &num_trans);

  if (num_trans == 0)
    {
      /* can't happen, there must be at least one transaction */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      goto error;
    }

  i = sizeof (TRANS_INFO) + ((num_trans - 1) * sizeof (ONE_TRAN_INFO));
  info = (TRANS_INFO *) malloc (i);
  if (info == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) i);
      goto error;
    }
  memset (info, '\0', i);

  info->num_trans = num_trans;
  info->include_query_exec_info = include_query_exec_info;
  for (i = 0; i < num_trans; i++)
    {
      int unpack_int_value;
      ptr = or_unpack_int (ptr, &info->tran[i].tran_index);
      ptr = or_unpack_int (ptr, &unpack_int_value);
      info->tran[i].state = (TRAN_STATE) unpack_int_value;
      ptr = or_unpack_int (ptr, &info->tran[i].process_id);
      ptr = or_unpack_string (ptr, &info->tran[i].db_user);
      ptr = or_unpack_string (ptr, &info->tran[i].program_name);
      ptr = or_unpack_string (ptr, &info->tran[i].login_name);
      ptr = or_unpack_string (ptr, &info->tran[i].host_name);
      if (ptr == NULL)
	{
	  assert (false);
	  goto error;
	}

      if (include_query_exec_info)
	{
	  ptr = or_unpack_float (ptr, &info->tran[i].query_exec_info.query_time);
	  ptr = or_unpack_float (ptr, &info->tran[i].query_exec_info.tran_time);
	  ptr = or_unpack_string (ptr, &info->tran[i].query_exec_info.wait_for_tran_index_string);
	  ptr = or_unpack_string (ptr, &info->tran[i].query_exec_info.query_stmt);
	  ptr = or_unpack_string (ptr, &info->tran[i].query_exec_info.sql_id);
	  if (ptr == NULL)
	    {
	      assert (false);
	      goto error;
	    }
	  OR_UNPACK_XASL_ID (ptr, &info->tran[i].query_exec_info.xasl_id);
	}
    }

  if (((int) (ptr - buffer)) != bufsize)
    {
      /* unpacking didn't match size, garbage */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      goto error;
    }

  free_and_init (buffer);

  return info;

error:
  if (buffer != NULL)
    {
      free_and_init (buffer);
    }

  if (info != NULL)
    {
      logtb_free_trans_info (info);
    }

  return NULL;
}

/*
 * logtb_unpack_time - unpack a msec time packed as two ints (xlog_2pc_get_pack_global_tran_info)
 */
static char *
logtb_unpack_time (char *ptr, INT64 * msec)
{
  int high, low;

  ptr = or_unpack_int (ptr, &high);
  ptr = or_unpack_int (ptr, &low);
  *msec = (((INT64) high) << 32) | (INT64) (unsigned int) low;

  return ptr;
}

/*
 * logtb_get_global_tran_info - get the distributed (2PC) transaction information of the server
 *
 * return: the information, or NULL on error; free it with logtb_free_global_tran_info
 */
GLOBAL_TRAN_INFO *
logtb_get_global_tran_info (void)
{
  GLOBAL_TRAN_INFO *info = NULL;
  char *buffer = NULL, *ptr;
  int bufsize = 0, i, ival, error;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_GETPACK_GLOBAL_TRAN, NULL);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_GETPACK_GLOBAL_TRAN);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, NULL);

  error = xlog_2pc_get_pack_global_tran_info (thread_p, &buffer, &bufsize);

  exit_server (*thread_p);

  if (error != NO_ERROR || buffer == NULL)
    {
      if (error == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	}
      goto error;
    }

  info = (GLOBAL_TRAN_INFO *) calloc (1, sizeof (GLOBAL_TRAN_INFO));
  if (info == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (GLOBAL_TRAN_INFO));
      goto error;
    }
  info->buffer = buffer;
  buffer = NULL;

  ptr = logtb_unpack_time (info->buffer, &info->server_time);

  ptr = or_unpack_int (ptr, &info->num_branches);
  if (info->num_branches > 0)
    {
      info->branches = (GLOBAL_TRAN_BRANCH *) calloc (info->num_branches, sizeof (GLOBAL_TRAN_BRANCH));
      if (info->branches == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  info->num_branches * sizeof (GLOBAL_TRAN_BRANCH));
	  goto error;
	}
    }
  for (i = 0; i < info->num_branches; i++)
    {
      GLOBAL_TRAN_BRANCH *branch = &info->branches[i];

      ptr = or_unpack_int (ptr, &branch->tran_index);
      ptr = or_unpack_int (ptr, &ival);
      branch->state = (TRAN_STATE) ival;
      ptr = or_unpack_int (ptr, &branch->local_gtrid);
      ptr = or_unpack_int (ptr, &ival);
      branch->loose_end = (ival != 0);
      ptr = or_unpack_int (ptr, &ival);
      branch->restored = (ival != 0);
      ptr = or_unpack_int (ptr, &branch->process_id);
      ptr = or_unpack_int (ptr, &branch->format_id);
      ptr = or_unpack_int (ptr, &ival);
      branch->heuristic_decision = (char) ival;
      ptr = logtb_unpack_time (ptr, &branch->prepare_time);
      ptr = or_unpack_string_nocopy (ptr, &branch->gtrid);
      ptr = or_unpack_string_nocopy (ptr, &branch->bqual);
      ptr = or_unpack_string_nocopy (ptr, &branch->db_user);
      ptr = or_unpack_string_nocopy (ptr, &branch->host_name);
      ptr = or_unpack_string_nocopy (ptr, &branch->program_name);
    }

  ptr = or_unpack_int (ptr, &info->num_coords);
  if (info->num_coords > 0)
    {
      info->coords = (GLOBAL_TRAN_COORD *) calloc (info->num_coords, sizeof (GLOBAL_TRAN_COORD));
      if (info->coords == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  info->num_coords * sizeof (GLOBAL_TRAN_COORD));
	  goto error;
	}
    }
  for (i = 0; i < info->num_coords; i++)
    {
      GLOBAL_TRAN_COORD *coord = &info->coords[i];

      ptr = or_unpack_int (ptr, &coord->tran_index);
      ptr = or_unpack_int (ptr, &ival);
      coord->state = (TRAN_STATE) ival;
      ptr = or_unpack_int (ptr, &coord->gtrid);
      ptr = or_unpack_int (ptr, &coord->bqual);
      ptr = or_unpack_string_nocopy (ptr, &coord->conn_url);
      ptr = or_unpack_string_nocopy (ptr, &coord->user_name);
    }

  ptr = or_unpack_int (ptr, &info->num_pending);
  if (info->num_pending > 0)
    {
      info->pending = (GLOBAL_TRAN_PENDING *) calloc (info->num_pending, sizeof (GLOBAL_TRAN_PENDING));
      if (info->pending == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  info->num_pending * sizeof (GLOBAL_TRAN_PENDING));
	  goto error;
	}
    }
  for (i = 0; i < info->num_pending; i++)
    {
      GLOBAL_TRAN_PENDING *pending = &info->pending[i];

      ptr = or_unpack_int (ptr, &pending->gtrid);
      ptr = or_unpack_int (ptr, &pending->bqual);
      ptr = or_unpack_int (ptr, &ival);
      pending->decision = (char) ival;
      ptr = or_unpack_int (ptr, &ival);
      pending->in_flight = (ival != 0);
      ptr = or_unpack_int (ptr, &pending->fail_count);
      ptr = or_unpack_int (ptr, &pending->last_error);
      ptr = logtb_unpack_time (ptr, &pending->queued_time);
      ptr = logtb_unpack_time (ptr, &pending->last_try_time);
      ptr = or_unpack_string_nocopy (ptr, &pending->conn_url);
      ptr = or_unpack_string_nocopy (ptr, &pending->user_name);
      ptr = or_unpack_string_nocopy (ptr, &pending->last_error_msg);
    }

  ptr = or_unpack_int (ptr, &info->num_heuristics);
  if (info->num_heuristics > 0)
    {
      info->heuristics = (GLOBAL_TRAN_HEURISTIC *) calloc (info->num_heuristics, sizeof (GLOBAL_TRAN_HEURISTIC));
      if (info->heuristics == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  info->num_heuristics * sizeof (GLOBAL_TRAN_HEURISTIC));
	  goto error;
	}
    }
  for (i = 0; i < info->num_heuristics; i++)
    {
      GLOBAL_TRAN_HEURISTIC *heuristic = &info->heuristics[i];

      ptr = or_unpack_int (ptr, &heuristic->format_id);
      ptr = or_unpack_int (ptr, &ival);
      heuristic->decision = (char) ival;
      ptr = or_unpack_int (ptr, &heuristic->tran_index);
      ptr = or_unpack_int (ptr, &heuristic->conflict_count);
      ptr = logtb_unpack_time (ptr, &heuristic->decided_time);
      ptr = logtb_unpack_time (ptr, &heuristic->last_conflict_time);
      ptr = or_unpack_string_nocopy (ptr, &heuristic->gtrid);
      ptr = or_unpack_string_nocopy (ptr, &heuristic->bqual);
    }

  if (ptr == NULL || (int) (ptr - info->buffer) != bufsize)
    {
      /* unpacking didn't match size, garbage */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      goto error;
    }

  return info;

error:
  if (buffer != NULL)
    {
      free_and_init (buffer);
    }
  if (info != NULL)
    {
      logtb_free_global_tran_info (info);
    }

  return NULL;
}

/*
 * logtb_free_global_tran_info - free what logtb_get_global_tran_info returned
 */
void
logtb_free_global_tran_info (GLOBAL_TRAN_INFO * info)
{
  if (info == NULL)
    {
      return;
    }

  if (info->branches != NULL)
    {
      free_and_init (info->branches);
    }
  if (info->coords != NULL)
    {
      free_and_init (info->coords);
    }
  if (info->pending != NULL)
    {
      free_and_init (info->pending);
    }
  if (info->heuristics != NULL)
    {
      free_and_init (info->heuristics);
    }
  if (info->buffer != NULL)
    {
      free_and_init (info->buffer);
    }
  free_and_init (info);
}

/*
 * log_2pc_resolve - cubrid killtran on a distributed (2PC) transaction
 *
 * return: NO_ERROR or error code
 *
 *   op(in): LOG_2PC_RESOLVE_OP
 *   tran_index(in): transaction index of a prepared branch, when xid is NULL (commit or rollback)
 *   xid(in): XID of a prepared branch or of a heuristic decision, or NULL
 *   gtrid(in), bqual(in): when xid is NULL, the undelivered decision of a coordinator (forget)
 *   new_tran_index(out): the transaction index of the client afterwards; NULL_TRAN_INDEX when it does not change
 */
int
log_2pc_resolve (int op, int tran_index, const XID * xid, int gtrid, int bqual, int *new_tran_index)
{
  int error = NO_ERROR;

  *new_tran_index = NULL_TRAN_INDEX;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_2PC_RESOLVE, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_2PC_RESOLVE);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, er_errid ());

  switch (op)
    {
    case LOG_2PC_RESOLVE_COMMIT_PREPARED:
    case LOG_2PC_RESOLVE_ROLLBACK_PREPARED:
      error = xlog_2pc_heuristic_end (thread_p, (xid != NULL) ? NULL_TRAN_INDEX : tran_index, xid, gtrid,
				      op == LOG_2PC_RESOLVE_COMMIT_PREPARED, new_tran_index);
      break;
    case LOG_2PC_RESOLVE_FORGET:
      error = xlog_2pc_forget (thread_p, xid, gtrid, bqual);
      break;
    default:
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      error = ER_OBJ_INVALID_ARGUMENTS;
      break;
    }

  exit_server (*thread_p);

  return error;
}

/*
 * log_2pc_check_heuristic - check the decision of a coordinator for a branch that is no longer prepared against the
 *                           heuristic decision cubrid killtran made for it
 *
 * return: NO_ERROR, or ER_LOG_2PC_HEURISTIC_MISMATCH when the decisions disagree
 *
 *   xid(in): XID of the branch
 *   commit(in): the decision of the coordinator
 */
int
log_2pc_check_heuristic (const XID * xid, bool commit)
{
  int error = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_2PC_CHECK_HEURISTIC, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_2PC_CHECK_HEURISTIC);

  error = xlog_2pc_check_heuristic (thread_p, xid, commit);

  exit_server (*thread_p);

  return error;
}

/*
 * logtb_dump_trantable -
 *
 * return:
 *
 *   outfp(in):
 */
void
logtb_dump_trantable (FILE * outfp)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_DUMP_TRANTB,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_DUMP_TRANTB);

  xlogtb_dump_trantable (thread_p, outfp);

  exit_server (*thread_p);
}

/*
 * btree_get_statistics -
 *
 * return:
 *
 *   btid(in):
 *   stat_info(in):
 *
 * NOTE:
 */
int
btree_get_statistics (BTID * btid, BTREE_STATS * stat_info)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BTREE_GET_STATISTICS, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_GET_STATISTICS);

  assert_release (!BTID_IS_NULL (btid));
  assert_release (stat_info->keys == 0);
  assert_release (stat_info->pkeys_size == 0);
  assert_release (stat_info->pkeys == NULL);

  BTID_COPY (&stat_info->btid, btid);
  if (stat_info->pkeys_size != 0)
    {
      stat_info->pkeys_size = 0;	/* do not request pkeys info */
    }

  success = btree_get_stats (thread_p, stat_info, STATS_WITH_SAMPLING);

  assert_release (stat_info->leafs > 0);
  assert_release (stat_info->pages > 0);
  assert_release (stat_info->height > 0);
  assert_release (stat_info->keys >= 0);

  exit_server (*thread_p);

  return success;
}

/*
 * btree_get_index_key_type () - Get index key type.
 *
 * return	    : Error code.
 * btid (in)	    : Index b-tree identifier.
 * key_type_p (out) : Index key type.
 */
int
btree_get_index_key_type (BTID btid, TP_DOMAIN ** key_type_p)
{
  int error = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BTREE_GET_KEY_TYPE, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_GET_KEY_TYPE);

  assert_release (!BTID_IS_NULL (&btid));
  assert_release (key_type_p != NULL);

  error = xbtree_get_key_type (thread_p, btid, key_type_p);

  exit_server (*thread_p);

  return error;
}

/*
 * btree_get_min_or_max_key () - the smallest or largest visible key of an index, its first column for a
 *				  multi-column index
 *   return: error code
 *   btid(in): index
 *   key(out): the key, NULL when the index holds no visible non-NULL key; the caller clears it
 *   find_min_key(in): nonzero for the smallest key, zero for the largest
 */
int
btree_get_min_or_max_key (BTID * btid, DB_VALUE * key, int find_min_key)
{
  int error;
  if (STMT_FAIL_REFUSES (NET_SERVER_BTREE_GET_MIN_OR_MAX_KEY))
    {
      db_make_null (key);
      return er_errid ();
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BTREE_GET_MIN_OR_MAX_KEY);
  DB_VALUE server_key;
  char *buffer = NULL;

  /* The server makes the key in its own heap, and the caller clears it as a value of the client: a string key
   * cleared that way did not come back from the workspace's free. Hand it over packed, as the client-server
   * request does. */
  db_make_null (key);
  db_make_null (&server_key);
  error = xbtree_get_min_or_max_key (thread_p, btid, &server_key, find_min_key);
  if (error == NO_ERROR && !DB_IS_NULL (&server_key))
    {
      buffer = (char *) malloc (or_db_value_size (&server_key));
      if (buffer == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) or_db_value_size (&server_key));
	}
      else
	{
	  (void) or_pack_value (buffer, &server_key);
	}
    }
  pr_clear_value (&server_key);

  exit_server (*thread_p);

  if (buffer != NULL)
    {
      if (or_unpack_value (buffer, key) == NULL)
	{
	  error = er_errid ();
	}
      free (buffer);
    }
  return error;
}

/*
 * db_local_transaction_id -
 *
 * return:
 *
 *   result_trid(in):
 *
 * NOTE:
 */
int
db_local_transaction_id (DB_VALUE * result_trid)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TM_LOCAL_TRANSACTION_ID, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TM_LOCAL_TRANSACTION_ID);

  success = xtran_get_local_transaction_id (thread_p, result_trid);

  exit_server (*thread_p);

  return success;
}

/*
 * qp_get_server_info -
 *
 * return:
 *
 *   server_info(in):
 *
 * NOTE:
 */
int
qp_get_server_info (PARSER_CONTEXT * parser, int server_info_bits)
{
  int success = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_QPROC_GET_SERVER_INFO, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_QPROC_GET_SERVER_INFO);

  if (server_info_bits & SI_SYS_DATETIME)
    {
      success = db_sys_date_and_epoch_time (&(parser->sys_datetime), &(parser->sys_epochtime));
      if (success != NO_ERROR)
	{
	  goto error_exit;
	}
    }

  if (server_info_bits & SI_LOCAL_TRANSACTION_ID)
    {
      success = db_local_transaction_id (&parser->local_transaction_id);
    }

error_exit:
  exit_server (*thread_p);
  return success;
}

/*
 * sysprm_change_server_parameters () - Sends a list of assignments to server in order to change system parameter
 *					values.
 *
 * return	    : SYSPRM_ERR code.
 * assignments (in) : list of assignments.
 */
SYSPRM_ERR
sysprm_change_server_parameters (const SYSPRM_ASSIGN_VALUE * assignments)
{
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_PRM_SET_PARAMETERS, PRM_ERR_COMM_ERR);
  SYSPRM_ERR rc = PRM_ERR_NO_ERROR;
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_PRM_SET_PARAMETERS);

#if defined (SERVER_MODE)
  bool need_dba = false;

  /* the rules of the server, which the client half did not check (the limit of the memory against its target) */
  rc = sysprm_check_server_assignments (assignments, &need_dba);
  if (rc == PRM_ERR_NO_ERROR && need_dba && !logtb_am_i_dba_group_client (thread_p))
    {
      rc = PRM_ERR_NOT_FOR_CLIENT;
    }
#endif
  if (rc == PRM_ERR_NO_ERROR)
    {
      xsysprm_change_server_parameters (assignments);
    }

  exit_server (*thread_p);

  return rc;
}

/*
 * sysprm_obtain_server_parameters () - Obtain values for system parameters from server.
 *
 * return		   : SYSPRM_ERR code.
 * prm_values_ptr (in/out) : list of parameter values.
 */
SYSPRM_ERR
sysprm_obtain_server_parameters (SYSPRM_ASSIGN_VALUE ** prm_values_ptr)
{
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_PRM_GET_PARAMETERS, PRM_ERR_COMM_ERR);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_PRM_GET_PARAMETERS);
  xsysprm_obtain_server_parameters (*prm_values_ptr);
  exit_server (*thread_p);

  return PRM_ERR_NO_ERROR;
}

/*
 * sysprm_get_force_server_parameters () - Get from server values for system parameters marked with
 *					   PRM_FORCE_SERVER flag.
 *
 * return	       : error code
 * change_values (out) : list of parameter values.
 */
int
sysprm_get_force_server_parameters (SYSPRM_ASSIGN_VALUE ** change_values)
{
  assert (change_values != NULL);
  *change_values = NULL;
  return NO_ERROR;
}

/*
 * sysprm_dump_server_parameters -
 *
 * return:
 */
void
sysprm_dump_server_parameters (FILE * outfp, unsigned int in_flags, SYSPRM_DUMP_CONDITION if_cond,
			       unsigned int out_flags, SYSPRM_DUMP_CONDITION of_cond, bool old_style)
{
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_PRM_DUMP_PARAMETERS,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_PRM_DUMP_PARAMETERS);

  xsysprm_dump_server_parameters (outfp, in_flags, if_cond, out_flags, of_cond, old_style);

  exit_server (*thread_p);
}

/*
 * pl_get_server_port -
 *
 * return:
 *
 * NOTE:
 */
int
pl_get_server_port (void)
{
  int port;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_JSP_GET_SERVER_PORT, -1);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_JSP_GET_SERVER_PORT);
  port = pl_server_port_from_info ();
  exit_server (*thread_p);
  return port;
}

/*
 * repl_log_get_append_lsa -
 *
 * return:
 *
 *   lsa(in):
 *
 * NOTE:
 */
int
repl_log_get_append_lsa (LOG_LSA * lsa)
{
  int r = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_REPL_LOG_GET_APPEND_LSA, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_REPL_LOG_GET_APPEND_LSA);
  if (lsa != NULL)
    {
      *lsa = xrepl_log_get_append_lsa ();
      r = NO_ERROR;
    }
  exit_server (*thread_p);

  return r;
}

/*
 * repl_set_info -
 *
 * return:
 *
 *   repl_info(in):
 *
 * NOTE:
 */
int
repl_set_info (REPL_INFO * repl_info)
{
  int r = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_REPL_INFO, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_REPL_INFO);
  r = xrepl_set_info (thread_p, repl_info);
  exit_server (*thread_p);
  return r;
}

/*
 * locator_check_fk_validity -
 *
 * return:
 *
 *   cls_oid(in):
 *   hfid(in):
 *   key_type(in):
 *   n_attrs(in):
 *   attr_ids(in):
 *   pk_cls_oid(in):
 *   pk_btid(in):
 *   fk_name(in):
 *
 * NOTE:
 */
int
locator_check_fk_validity (OID * cls_oid, HFID * hfid, TP_DOMAIN * key_type, int n_attrs, int *attr_ids,
			   OID * pk_cls_oid, BTID * pk_btid, char *fk_name)
{
  int error = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_CHECK_FK_VALIDITY, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_CHECK_FK_VALIDITY);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_DB_NO_MODIFICATIONS);

  error =
    xlocator_check_fk_validity (thread_p, cls_oid, hfid, key_type, n_attrs, attr_ids, pk_cls_oid, pk_btid, fk_name);

  exit_server (*thread_p);
  return error;
}

#if defined(SERVER_MODE)
/*
 * logwr_serve_log_pages () - the session of a peer's log receiver hands its socket to the log writer
 *   return: the error the exchange ended with
 *   fd(in): the session's socket
 *   request(in): the receiver's first page request (first page id, mode, its last error)
 */
int
logwr_serve_log_pages (int fd, const char *request)
{
  OR_ALIGNED_BUF (OR_INT64_SIZE + OR_INT_SIZE * 2) a_request;
  char *ptr;
  LOG_PAGEID first_pageid;
  int mode, remote_error, error;

  memcpy (OR_ALIGNED_BUF_START (a_request), request, OR_ALIGNED_BUF_SIZE (a_request));
  ptr = or_unpack_int64 (OR_ALIGNED_BUF_START (a_request), &first_pageid);
  ptr = or_unpack_int (ptr, &mode);
  ptr = or_unpack_int (ptr, &remote_error);

  THREAD_ENTRY *thread_p = enter_server ();

  error = xlog_serve_log_pages (thread_p, fd, first_pageid, (LOGWR_MODE) mode);

  exit_server (*thread_p);

  return error;
}
#endif /* SERVER_MODE */

/*
 * logwr_get_log_pages -
 *
 * return:
 *
 *   rc_ptr(in/out): request context
 *
 * NOTE:
 */
int
logwr_get_log_pages (LOGWR_CONTEXT * ctx_ptr)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "copylog database");
  return ER_NOT_IN_STANDALONE;
}

/*
 * boot_compact_classes () - compact specified classes
 *
 * return : NO_ERROR if all OK, ER_ status otherwise
 *
 *   class_oids(in): the class oids list to process
 *   n_classes(in): the length of class_oids
 *   space_to_process(in): the maximum space to process
 *   instance_lock_timeout(in): the lock timeout for instances
 *   class_lock_timeout(in): the lock timeout for classes
 *   delete_old_repr(in): true if old class representations must be deleted
 *   last_processed_class_oid(in,out): last processed class oid
 *   last_processed_oid(in,out): last processed oid
 *   total_objects(in,out): count processed objects for each class
 *   failed_objects(in,out): count failed objects for each class
 *   modified_objects(in,out): count modified objects for each class
 *   big_objects(in,out): count big objects for each class
 *   initial_last_repr_id(in,out): the list of last class representation
 *
 * Note:
 */
int
boot_compact_classes (OID ** class_oids, int num_classes, int space_to_process, int instance_lock_timeout,
		      int class_lock_timeout, bool delete_old_repr, OID * last_processed_class_oid,
		      OID * last_processed_oid, int *total_objects, int *failed_objects, int *modified_objects,
		      int *big_objects, int *ids_repr)
{
#if   defined (SERVER_MODE)
  /* the folded client half of compactdb */
  int success = ER_FAILED, i;
  OID *oids;
  THREAD_ENTRY *thread_p;

  if (class_oids == NULL || num_classes < 0 || space_to_process < 0 || last_processed_class_oid == NULL
      || last_processed_oid == NULL || total_objects == NULL || failed_objects == NULL || modified_objects == NULL
      || big_objects == NULL || ids_repr == NULL)
    {
      return ER_QPROC_INVALID_PARAMETER;
    }

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_COMPACT_DB, ER_FAILED);

  oids = (OID *) malloc (sizeof (OID) * MAX (num_classes, 1));
  if (oids == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (OID) * MAX (num_classes, 1));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (i = 0; i < num_classes; i++)
    {
      COPY_OID (&oids[i], class_oids[i]);
    }

  thread_p = enter_server (NET_SERVER_BO_COMPACT_DB);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);
  if (!modification_is_refused (thread_p))
    {
      success = xboot_compact_db (thread_p, oids, num_classes, space_to_process, instance_lock_timeout,
				  class_lock_timeout, delete_old_repr, last_processed_class_oid, last_processed_oid,
				  total_objects, failed_objects, modified_objects, big_objects, ids_repr);
    }
  exit_server (*thread_p);
  free (oids);

  return success;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * boot_heap_compact () - compact heap file of gived class
 *
 * return : NO_ERROR if all OK, ER_ status otherwise
 *
 *   class_oid(in): the class oid of heap to compact
 *
 * Note:
 */
int
boot_heap_compact (OID * class_oid)
{
#if   defined (SERVER_MODE)
  int success = ER_FAILED;
  THREAD_ENTRY *thread_p;

  if (class_oid == NULL)
    {
      return ER_QPROC_INVALID_PARAMETER;
    }

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_HEAP_COMPACT, ER_FAILED);
  thread_p = enter_server (NET_SERVER_BO_HEAP_COMPACT);

  RETURN_IF_AUTHORIZATION_REFUSED (thread_p, ER_FAILED);
  if (!modification_is_refused (thread_p))
    {
      success = xboot_heap_compact (thread_p, class_oid);
    }
  exit_server (*thread_p);

  return success;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * compact_db_start () -  start database compaction
 *
 * return : error code
 *
 */
int
compact_db_start (void)
{
#if   defined (SERVER_MODE)
  int success;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_COMPACT_DB_START, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_COMPACT_DB_START);

  success = xboot_compact_start (thread_p);
  exit_server (*thread_p);

  return success;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * compact_db_stop () - stop database compaction
 *
 * return :error code
 *
 */
int
compact_db_stop (void)
{
#if   defined (SERVER_MODE)
  int success;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_BO_COMPACT_DB_STOP, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_BO_COMPACT_DB_STOP);

  success = xboot_compact_stop (thread_p);
  exit_server (*thread_p);

  return success;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * es_posix_create_file () - create an external file in a posix storage
 *
 * return :error code
 *
 */
int
es_posix_create_file (char *new_path)
{
#if   defined (SERVER_MODE)
  /* a refused request returns what a CS client's does, with the server's error set */
  int ret = ER_NET_CLIENT_DATA_RECEIVE;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_ES_CREATE_FILE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_ES_CREATE_FILE);

  if (!modification_is_refused (thread_p))
    {
      ret = xes_posix_create_file (new_path);
    }

  exit_server (*thread_p);

  return ret;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * es_posix_write_file () - write data in an esternal file
 *
 * return :error code
 * path(in):
 * buf(in):
 * count(in):
 * offset(in):
 */
ssize_t
es_posix_write_file (const char *path, const void *buf, size_t count, off_t offset)
{
#if   defined (SERVER_MODE)
  /* a refused request returns what a CS client's does, with the server's error set */
  ssize_t ret = ER_NET_CLIENT_DATA_RECEIVE;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_ES_WRITE_FILE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_ES_WRITE_FILE);

  if (!modification_is_refused (thread_p))
    {
      ret = xes_posix_write_file (path, buf, count, offset);
    }

  exit_server (*thread_p);

  return ret;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif /* SERVER_MODE */
}

/*
 * es_posix_read_file () - read data from an esternal file
 *
 * return :error code
 * path(in):
 * buf(out):
 * count(in):
 * offset(in):
 */
ssize_t
es_posix_read_file (const char *path, void *buf, size_t count, off_t offset)
{
#if   defined (SERVER_MODE)
  /* a refused request returns what a CS client's does, with the server's error set */
  ssize_t ret = ER_NET_CLIENT_DATA_RECEIVE;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_ES_READ_FILE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_ES_READ_FILE);

  if (!modification_is_refused (thread_p))
    {
      ret = xes_posix_read_file (path, buf, count, offset);
    }

  exit_server (*thread_p);

  return ret;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif
}

/*
 * es_posix_delete_file () - delete an external file
 *
 * return :error code
 * path(in):
 */
int
es_posix_delete_file (const char *path)
{
#if   defined (SERVER_MODE)
  /* a refused request returns what a CS client's does, with the server's error set */
  int ret = ER_NET_CLIENT_DATA_RECEIVE;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_ES_DELETE_FILE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_ES_DELETE_FILE);

  if (!modification_is_refused (thread_p))
    {
      ret = xes_posix_delete_file (path);
    }

  exit_server (*thread_p);

  return ret;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif
}

/*
 * es_posix_copy_file () - copy an external file
 *
 * return :error code
 * src_path(in):
 * metaname(in):
 * new_path(out):
 */
int
es_posix_copy_file (const char *src_path, const char *metaname, char *new_path)
{
#if   defined (SERVER_MODE)
  /* a refused request returns what a CS client's does, with the server's error set */
  int ret = ER_NET_CLIENT_DATA_RECEIVE;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_ES_COPY_FILE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_ES_COPY_FILE);

  if (!modification_is_refused (thread_p))
    {
      ret = xes_posix_copy_file (src_path, (char *) metaname, new_path);
    }

  exit_server (*thread_p);

  return ret;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif
}

/*
 * es_posix_rename_file () - rename an external file
 *
 * return :error code
 * src_path(in):
 * metaname(in):
 * new_path(out):
 */
int
es_posix_rename_file (const char *src_path, const char *metaname, char *new_path)
{
#if   defined (SERVER_MODE)
  /* a refused request returns what a CS client's does, with the server's error set */
  int ret = ER_NET_CLIENT_DATA_RECEIVE;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_ES_RENAME_FILE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_ES_RENAME_FILE);

  if (!modification_is_refused (thread_p))
    {
      ret = xes_posix_rename_file (src_path, metaname, new_path);
    }

  exit_server (*thread_p);

  return ret;
#else /* !SERVER_MODE */
  return ER_FAILED;
#endif
}

/*
 * es_posix_get_file_size () - get the size of an esternal file
 *
 * return : file size or -1 on error
 * path(in):
 */
off_t
es_posix_get_file_size (const char *path)
{
  return -1;
}

/*
 * cvacuum () - Client side function for vacuuming.
 *
 * return	    : Error code.
 */
int
cvacuum (void)
{
  int err;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_VACUUM, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_VACUUM);

  /* Call server function for vacuuming */
  err = xvacuum (thread_p);

  exit_server (*thread_p);

  return err;
}

/*
 * vacuum_dump -
 *
 * return:
 *
 *   outfp(in):
 */
void
vacuum_dump (FILE * outfp)
{

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_VACUUM_DUMP,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_VACUUM_DUMP);

  xvacuum_dump (thread_p, outfp);

  exit_server (*thread_p);
}

/*
 * log_get_mvcc_snapshot () - Get MVCC snapshot on server.
 *
 * return : Error code.
 */
int
log_get_mvcc_snapshot (void)
{
  int err;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_GET_MVCC_SNAPSHOT, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_GET_MVCC_SNAPSHOT);

  err = xlogtb_get_mvcc_snapshot (thread_p);

  exit_server (*thread_p);

  return err;
}

/*
 * log_export_mvcc_snapshot () - pin the snapshot of the transaction for the other connections of this client
 *
 * return : error code
 * tran_index (out) : the transaction, for log_import_mvcc_snapshot ()
 * trid (out) : its id
 */
int
log_export_mvcc_snapshot (int *tran_index, int *trid)
{
  int err;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_EXPORT_MVCC_SNAPSHOT, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_EXPORT_MVCC_SNAPSHOT);

  err = xlogtb_export_mvcc_snapshot (thread_p, tran_index, trid);

  exit_server (*thread_p);

  return err;
}

/*
 * log_import_mvcc_snapshot () - take over the snapshot another connection of this client exported
 *
 * return : error code
 * tran_index (in) : from log_export_mvcc_snapshot ()
 * trid (in) : likewise
 */
int
log_import_mvcc_snapshot (int tran_index, int trid)
{
  int err;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOG_IMPORT_MVCC_SNAPSHOT, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOG_IMPORT_MVCC_SNAPSHOT);

  err = xlogtb_import_mvcc_snapshot (thread_p, tran_index, trid);

  exit_server (*thread_p);

  return err;
}

/*
 * locator_upgrade_instances_domain () - performs an upgrade of domain for
 *					 instances of a class
 * return : NO_ERROR if all OK, error status otherwise
 * class_oid(in) : class whose instances must be upgraded
 * attribute_id(in) : id attribute which must be upgraded
 * check_only(in) : only check that every instance fits the latest representation
 *
 * Note: Used on ALTER CHANGE (with type change syntax) context
 */
int
locator_upgrade_instances_domain (OID * class_oid, int attribute_id, bool check_only)
{
  int error = NO_ERROR;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_UPGRADE_INSTANCES_DOMAIN, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_UPGRADE_INSTANCES_DOMAIN);
  RETURN_IF_MODIFICATION_REFUSED (thread_p, ER_DB_NO_MODIFICATIONS);

  error = xlocator_upgrade_instances_domain (thread_p, class_oid, attribute_id, check_only);

  exit_server (*thread_p);
  return error;
}

/*
 * boot_get_server_locales () - get information about server locales
 *
 * return : error code or no error
 */
int
boot_get_server_locales (LANG_COLL_COMPAT ** server_collations, LANG_LOCALE_COMPAT ** server_locales,
			 int *server_coll_cnt, int *server_locales_cnt)
{
  return -1;
}

/*
 * tran_lock_rep_read () - Lock the object that is common to all RR transactions
 * return : NO_ERROR if all OK, error status otherwise
 * lock_rr_tran(in) : type of lock
 *
 * Note: This is used in ALTER TABLE ... ADD COLUMN ... NOT NULL scenarios
 */
int
tran_lock_rep_read (LOCK lock_rr_tran)
{
#if   defined (SERVER_MODE)
  if (lock_rr_tran == NULL_LOCK)
    {
      return NO_ERROR;
    }

  /* other sessions share the lock space, so the lock is really taken */
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOCK_RR, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOCK_RR);

  int req_error = xtran_lock_rep_read (thread_p, lock_rr_tran);

  exit_server (*thread_p);

  if (req_error == NO_ERROR)
    {
      tm_Tran_rep_read_lock = lock_rr_tran;
    }
  else if (er_errid () == ER_LK_UNILATERALLY_ABORTED)
    {
      /* exit_server () has rolled back the deadlock victim */
      (void) tran_abort_only_client (false);
    }
  return req_error;
#else /* SA_MODE */
  return NO_ERROR;		/* No need to lock */
#endif /* SA_MODE */
}

/*
 * boot_get_server_timezone_checksum () - get the timezone checksum from the
 *					  server
 *
 * return : error code or no error
 */
int
boot_get_server_timezone_checksum (char *timezone_checksum)
{
  return -1;
}

int
chksum_insert_repl_log_and_demote_table_lock (REPL_INFO * repl_info, const OID * class_oidp)
{
  int r = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_CHKSUM_REPL, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_CHKSUM_REPL);

  r = xchksum_insert_repl_log_and_demote_table_lock (thread_p, repl_info, class_oidp);

  exit_server (*thread_p);

  return r;
}

/*
 * log_does_active_user_exist () - Cbeck the specified user is an
 * 			active user or not
 *   return: error code
 *   user_name(in) :
 *   existed (out) : true mean user is an active user
 */
int
log_does_active_user_exist (const char *user_name, bool * existed)
{
#if   defined (SERVER_MODE)
  if (STMT_FAIL_REFUSES (NET_SERVER_AU_DOES_ACTIVE_USER_EXIST))
    {
      *existed = false;
      return er_errid ();
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_AU_DOES_ACTIVE_USER_EXIST);

  *existed = xlogtb_does_active_user_exist (thread_p, user_name);

  exit_server (*thread_p);

  return NO_ERROR;
#else /* SA_MODE */
  /* in SA_MODE, no other active user */
  *existed = false;
  return NO_ERROR;
#endif /* SA_MODE */
}

/*
 * locator_redistribute_partition_data () - redistribute partition data
 *
 * return : error code
 *
 * thread_p (in)      :
 * class_oid (in)     : parent class OID
 * no_oids (in)	      : number of OIDs in the list (promoted partitions)
 * oid_list (in)      : partition OID list (promoted partitions)
 */
int
locator_redistribute_partition_data (OID * class_oid, int no_oids, OID * oid_list)
{
  int success = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LC_REDISTRIBUTE_PARTITION_DATA, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LC_REDISTRIBUTE_PARTITION_DATA);

  success = xlocator_redistribute_partition_data (thread_p, class_oid, no_oids, oid_list);

  exit_server (*thread_p);

  return success;
}

/*
 * netcl_spacedb () - client-side function to get database space info
 *
 * return           : error code
 * spaceall (out)   : output aggregated space information
 * spacevols (out)  : if not NULL, output space information per volume
 * spacefiles (out) : if not NULL, out detailed space information on file usage
 */
int
netcl_spacedb (SPACEDB_ALL * spaceall, SPACEDB_ONEVOL ** spacevols, SPACEDB_FILES * spacefiles)
{
  int error_code = ER_FAILED;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_SPACEDB, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_SPACEDB);
  error_code = disk_spacedb (thread_p, spaceall, spacevols);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
    }
  else if (spacefiles != NULL)
    {
      error_code = file_spacedb (thread_p, spacefiles);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	}
    }
  exit_server (*thread_p);

  return error_code;
}

int
locator_demote_class_lock (const OID * class_oid, LOCK lock, LOCK * ex_lock)
{
  return NO_ERROR;
}

int
loaddb_init (cubload::load_args & args)
{
#if   defined (SERVER_MODE)
  /* the folded client half of loaddb: what the server's handler of the request does, on the session's thread */
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LD_INIT, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LD_INIT);
  load_session *session = new load_session (args);
  int error_code;

  session->set_client_type (logtb_find_client_type (thread_p->tran_index));
  error_code = session_set_load_session (thread_p, session);
  if (error_code != NO_ERROR)
    {
      delete session;
    }
  exit_server (*thread_p);

  return error_code;
#else /* !SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

int
loaddb_install_class (const cubload::batch & batch, bool & class_is_ignored, std::string & class_name)
{
#if   defined (SERVER_MODE)
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LD_INSTALL_CLASS, ER_FAILED);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LD_INSTALL_CLASS);
  load_session *session = NULL;
  int error_code = session_get_load_session (thread_p, session);

  if (error_code == NO_ERROR)
    {
      error_code = session->install_class (*thread_p, batch, class_is_ignored, class_name);
      /* the session reports through the status: the request gave the client its return value, no error */
      er_clear ();
    }
  else if (er_errid () == NO_ERROR)
    {
      error_code = ER_LDR_INVALID_STATE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
    }
  exit_server (*thread_p);

  return error_code;
#else /* !SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

int
loaddb_load_batch (const cubload::batch & batch, bool use_temp_batch, bool & is_batch_accepted, load_status & status)
{
#if   defined (SERVER_MODE)
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LD_LOAD_BATCH, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LD_LOAD_BATCH);
  load_session *session = NULL;
  cubload::batch * copy = NULL;
  int error_code = session_get_load_session (thread_p, session);

  if (error_code == NO_ERROR)
    {
      if (!use_temp_batch)
	{
	  /* the session owns the batch it loads: a copy, as the request's unpacking made one */
	  packing_packer packer;
	  cubmem::extensible_block eb;

	  packer.set_buffer_and_pack_all (eb, batch);
	  packing_unpacker unpacker (eb.get_ptr (), packer.get_current_size ());
	  copy = new cubload::batch ();
	  copy->unpack (unpacker);
	}
      error_code = session->load_batch (*thread_p, copy, use_temp_batch, is_batch_accepted, status);
      /* the session reports through the status: the request gave the client its return value, no error */
      er_clear ();
    }
  else if (er_errid () == NO_ERROR)
    {
      error_code = ER_LDR_INVALID_STATE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
    }
  exit_server (*thread_p);

  return error_code;
#else /* !SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

int
loaddb_fetch_status (load_status & status)
{
#if   defined (SERVER_MODE)
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LD_FETCH_STATUS, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LD_FETCH_STATUS);
  load_session *session = NULL;
  int error_code = session_get_load_session (thread_p, session);

  if (error_code == NO_ERROR)
    {
      session->fetch_status (status, false);
      /* the session reports through the status: the request gave the client its return value, no error */
      er_clear ();
    }
  else if (er_errid () == NO_ERROR)
    {
      error_code = ER_LDR_INVALID_STATE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error_code, 0);
    }
  exit_server (*thread_p);

  return error_code;
#else /* !SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

int
loaddb_destroy ()
{
#if   defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LD_DESTROY);
  load_session *session = NULL;
  int error_code = session_get_load_session (thread_p, session);

  if (error_code == NO_ERROR)
    {
      session->wait_for_completion ();
      delete session;
      session_set_load_session (thread_p, NULL);
    }
  exit_server (*thread_p);

  return error_code;
#else /* !SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

int
loaddb_interrupt ()
{
#if   defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LD_INTERRUPT);
  load_session *session = NULL;

  if (session_get_load_session (thread_p, session) == NO_ERROR)
    {
      session->interrupt ();
    }
  exit_server (*thread_p);

  return NO_ERROR;
#else /* !SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

int
loaddb_update_stats (bool verbose)
{
#if   defined (SERVER_MODE)
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LD_UPDATE_STATS, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LD_UPDATE_STATS);
  load_session *session = NULL;
  std::vector < const cubload::class_entry * >class_entries;
  std::vector < OID > class_oids;
  int error_code = session_get_load_session (thread_p, session);
  bool listed = false;		/* the classes were listed, none for a load of no class */

  if (error_code == NO_ERROR && !session->get_args ().disable_statistics && !session->get_args ().syntax_check)
    {
      listed = true;
      session->get_class_registry ().get_all_class_entries (class_entries);
      /* With --repartitioning, several class names of the object file may be loaded into one class: update it once. */
      /* *INDENT-OFF* */
      for (const cubload::class_entry *class_entry : class_entries)
	{
	  if (!class_entry->is_ignored ()
	      && std::none_of (class_oids.begin (), class_oids.end (), [class_entry] (const OID &oid)
			       {
				 return OID_EQ (&oid, &class_entry->get_class_oid ());
			       }))
	    {
	      class_oids.push_back (class_entry->get_class_oid ());
	    }
	}
      /* *INDENT-ON* */
    }
  exit_server (*thread_p);
  if (!listed)
    {
      /* as the client took a reply with no list */
      return ER_FAILED;
    }

  /* *INDENT-OFF* */
  for (OID &oid : class_oids)
  /* *INDENT-ON* */
  {
    MOP classop = ws_mop (&oid, NULL);

    assert (classop != NULL);
    if (classop != NULL)
      {
	const char *class_name_p = verbose ? db_get_class_name (classop) : NULL;

	if (class_name_p != NULL && util_server_stdout () != NULL)
	  {
	    fprintf (util_server_stdout (),
		     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_CLASS_TITLE),
		     class_name_p);
	    fflush (util_server_stdout ());
	  }
	stats_update_statistics (classop, STATS_WITH_SAMPLING);
      }
  }

  return NO_ERROR;
#else /* !SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

int
pl_call (const cubpl::pl_signature & sig, const std::vector < std::reference_wrapper < DB_VALUE >> &args,
	 std::vector < DB_VALUE > &out_args, DB_VALUE & result)
{
  int req_error = NO_ERROR;
  packing_packer packer;
  cubmem::extensible_block eb;
#if defined (SERVER_MODE)
  /* read in the client half, as a CS client sends it with NET_SERVER_PL_CALL */
  const int query_timeout = tran_get_query_timeout ();
  bool is_interrupted = false;
#endif
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_PL_CALL, er_errid ());
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_PL_CALL);
  bool save_query_request = sp_Sa_query_request;

  sp_Sa_query_request = false;
  {
    DB_VALUE ret_value;

    /* the error path skips execute () and still clears it */
    db_make_null (&ret_value);

    cubpl::executor executor ((cubpl::pl_signature &) sig);
#if defined (SERVER_MODE)
    /* as spl_call (): the client query timeout bounds the whole CALL, a nested CALL keeps the outermost deadline */
    cubpl::session * session = (executor.get_stack () != nullptr) ? cubpl::get_session () : nullptr;
    INT64 outer_deadline = 0;
    if (session != nullptr)
      {
	outer_deadline = session->get_call_deadline ();
	if (outer_deadline == 0 && query_timeout != 0)
	  {
	    session->set_call_deadline (log_get_clock_msec () + MAX (query_timeout, 0));
	  }
      }
#endif
    req_error = xtran_refuse_in_prepared_tran (thread_p);
    if (req_error == NO_ERROR)
      {
	req_error = executor.fetch_args_peek (args);
      }
    if (req_error == NO_ERROR)
      {
	req_error = executor.execute (ret_value);
      }
#if defined (SERVER_MODE)
    if (session != nullptr)
      {
	/* a CALL that failed by the interrupt reports it as itself, not as an error of the procedure */
	is_interrupted = req_error != NO_ERROR
	  && (session->is_call_deadline_passed () || session->get_interrupt_id () == ER_INTERRUPTED);
	if (is_interrupted)
	  {
	    req_error = ER_INTERRUPTED;
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	  }
	session->set_call_deadline (outer_deadline);
      }
#endif

    if (req_error == NO_ERROR)
      {
	/* 3) pack */
	packer.set_buffer_and_pack_all (eb, ret_value, executor.get_out_args ());
      }
    else
      {
	std::string err_msg;
	if (executor.get_stack ())
	  {
	    err_msg = executor.get_stack ()->get_error_message ();
	  }

	if (err_msg.empty () && req_error != ER_SP_EXECUTE_ERROR)
	  {
	    err_msg.assign (er_msg ());
	  }

	if (req_error != ER_SM_INVALID_METHOD_ENV	/* FIXME: error possibly occured in builtin method, It should be handled at CAS */
#if defined (SERVER_MODE)
	    && !is_interrupted
#endif
	    && req_error != ER_OUT_OF_VIRTUAL_MEMORY)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_EXECUTE_ERROR, 1, err_msg.c_str ());
	    req_error = ER_SP_EXECUTE_ERROR;
	  }

	packer.set_buffer_and_pack_all (eb, er_errid (), err_msg);
      }

    db_value_clear (&ret_value);
  }
  sp_Sa_query_request = save_query_request;

  exit_server (*thread_p);

  // unpack after exit_server (): ownership of the private allocated objects should be out of server mode
  packing_unpacker unpacker (eb.get_ptr (), (size_t) packer.get_current_size ());
  if (req_error == NO_ERROR)
    {
      db_make_null (&result);
      unpacker.unpack_all (result, out_args);
      if (unpacker.has_error ())
	{
	  pr_clear_value_vector (out_args);
	  req_error = er_errid ();
	}
    }
  else
    {
      int error_code;
      std::string error_msg;
      unpacker.unpack_all (error_code, error_msg);
#if defined (SERVER_MODE)
      /* spl_call () packs the error after the abort is decided: a transaction exit_server () rolled back is
       * reported as that, not as the routine's error, so the caller ends its transaction too */
      if (er_errid () == ER_LK_UNILATERALLY_ABORTED)
	{
	  return ER_LK_UNILATERALLY_ABORTED;
	}
#endif
      cubmethod::handle_method_error (error_code, error_msg);
    }

  return req_error;
}

/*
 * cdc_request () - one request of the CDC API's session (CAS_CSQL_SUB_CDC), the server's work in the request bracket
 *   return: the error code of the request, also packed at the head of every answer but GET_LOGINFO's
 *   request(in): NET_SERVER_CDC_*
 *   reply_buf(in): CDC_REPLY_SIZE_MAX aligned bytes the answer is packed into
 *   answer(out): the packed answer: reply_buf, or for GET_LOGINFO the consumer's bundle, valid until the session's
 *		  next request
 *   owner_lost(out): the session does not own the server's CDC session, or lost it to another session's START while
 *		      the request ran: it ends without a reply, as develop's START closed the earlier owner's connection
 *		      (docs/tla/CBRD-27430-cdc C4)
 */
int
cdc_request (int request, char *request_data, int request_size, char *reply_buf, const char **answer, int *answer_size,
	     bool * owner_lost)
{
#if defined (SERVER_MODE)
  /* the client half reads the user's groups, before the request enters the server */
  const bool dba_group = request != NET_SERVER_CDC_START_SESSION || au_is_dba_group_member (Au_user);
  /* the CDC API runs no statement whose failure would refuse its requests (its own connection off the fold) */
  STMT_FAIL_ASKED (request);
  THREAD_ENTRY *thread_p = enter_server (request);
  int error;

  *answer = reply_buf;
  *answer_size = 0;
  switch (request)
    {
    case NET_SERVER_CDC_START_SESSION:
      if (!dba_group)
	{
	  /* develop's API refused a user outside the DBA group at its own login */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, "cdc");
	  error = ER_AU_DBA_ONLY;
	  *answer_size = (int) (or_pack_int (reply_buf, error) - reply_buf);
	}
      else
	{
	  error = xcdc_start_session (thread_p, request_data, request_size, reply_buf, answer_size);
	}
      break;
    case NET_SERVER_CDC_FIND_LSA:
      error = xcdc_find_lsa (thread_p, request_data, request_size, reply_buf, answer_size);
      break;
    case NET_SERVER_CDC_GET_LOGINFO_METADATA:
      error = xcdc_get_loginfo_metadata (thread_p, request_data, request_size, reply_buf, answer_size);
      break;
    case NET_SERVER_CDC_GET_LOGINFO:
      error = xcdc_get_loginfo (thread_p, answer, answer_size);
      break;
    case NET_SERVER_CDC_END_SESSION:
      error = xcdc_end_session (thread_p, reply_buf, answer_size);
      break;
    default:
      assert (false);
      exit_server (*thread_p);
      *owner_lost = true;
      return ER_FAILED;
    }

  /* a START of another session may have taken CDC since the request was admitted: the owner is checked again */
  if (request == NET_SERVER_CDC_START_SESSION)
    {
      /* a START that failed owns nothing and is answered */
      *owner_lost = error == NO_ERROR && !log_extract_owner_is_owner (&cdc_Session_owner, thread_p);
    }
  else if (request == NET_SERVER_CDC_END_SESSION)
    {
      /* an END that released the session has nothing left to own */
      *owner_lost = error == ER_AU_DBA_ONLY;
    }
  else
    {
      *owner_lost = error == ER_AU_DBA_ONLY || !log_extract_owner_is_owner (&cdc_Session_owner, thread_p);
    }

  exit_server (*thread_p);
  return error;
#else /* SERVER_MODE */
  *owner_lost = true;
  return ER_NOT_IN_STANDALONE;
#endif /* SERVER_MODE */
}

/*
 * flashabck_get_and_show_summary () - client-side function to get and show flashback summary
 *
 * return           : error code
 * class_list (in)  : class name list to flashback
 * user (in)        : transaction user to flashback
 * start_time (in)  : flashback sql logs are extracted from 'start_time'
 * end_time (in)    : flashback sql logs are extracted until 'end_time'
 * summary (out)    : summary information retrieved from server
 * oid_list (out)   : class oid list that is extracted with 'class_list'
 */

int
flashback_get_and_show_summary (dynamic_array * class_list, const char *user, time_t start_time, time_t end_time,
				FLASHBACK_SUMMARY_INFO_MAP * summary, OID ** oid_list, char **invalid_class,
				time_t * invalid_time)
{
#if defined (SERVER_MODE)
  int error_code = ER_FAILED;

  int request_size = 0;
  char *request = NULL, *ptr, *start_ptr;
  int num_class = 0;

  int num_summary = 0;

  char classname[SM_MAX_IDENTIFIER_LENGTH];

  char *area = NULL;
  int area_size = 0;
  bool replied = false;

  num_class = da_size (class_list);

  /* request : num class | class name list | user | start_time | end_time */
  request_size = OR_INT_SIZE + or_packed_string_length (user, NULL) + OR_INT64_SIZE + OR_INT64_SIZE;

  for (int i = 0; i < num_class; i++)
    {
      if (da_get (class_list, i, classname) != NO_ERROR)
	{
	  /* TODO : er_set() */
	  return ER_FAILED;
	}
      request_size += or_packed_string_length (classname, NULL);
    }

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_FLASHBACK_GET_SUMMARY, er_errid ());

  request = (char *) malloc (request_size + MAX_ALIGNMENT);
  if (request == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) request_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  ptr = start_ptr = PTR_ALIGN (request, MAX_ALIGNMENT);

  ptr = or_pack_int (ptr, num_class);
  for (int i = 0; i < num_class; i++)
    {
      if (da_get (class_list, i, classname) != NO_ERROR)
	{
	  free_and_init (request);
	  return ER_FAILED;
	}
      ptr = or_pack_string (ptr, classname);
    }
  ptr = or_pack_string (ptr, user);
  ptr = or_pack_int64 (ptr, start_time);
  ptr = or_pack_int64 (ptr, end_time);

  request_size = ptr - start_ptr;

  {
    /* the session of a thin command tool is the connection the flashback session belongs to */
    THREAD_ENTRY *thread_p = enter_server (NET_SERVER_FLASHBACK_GET_SUMMARY);

    error_code = xflashback_get_summary (thread_p, start_ptr, request_size, &area, &area_size);
    replied = true;

    exit_server (*thread_p);
  }

  if (replied)
    {
      if (error_code == ER_FLASHBACK_INVALID_CLASS)
	{
	  *invalid_class = (char *) calloc (area_size + 1, sizeof (char));
	  if (*invalid_class == NULL)
	    {
	      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, area_size);
	    }

	  memcpy (*invalid_class, area, area_size);
	}
      else if (error_code == ER_FLASHBACK_INVALID_TIME)
	{
	  or_unpack_int64 (area, invalid_time);
	}
      else if (error_code == NO_ERROR)
	{
	  ptr = area;
	  /* area : OID list | summary info list  */
	  for (int i = 0; i < num_class; i++)
	    {
	      ptr = or_unpack_oid (ptr, &(*oid_list)[i]);
	    }

	  /* get summary info */
	  error_code = flashback_unpack_and_print_summary (&ptr, summary, class_list, *oid_list);
	}

      free_and_init (area);
    }

  free_and_init (request);

  return error_code;
#else /* !SERVER_MODE */
  return ER_NOT_IN_STANDALONE;
#endif
}

/*
 * flashback_get_loginfo () - client-side function to get flashback log info
 *
 * return             : error code
 * trid (in)          : specifies transactions to flashback
 * user (in)          : specifies transaction user
 * classlist (in)     : specifies classes to flashback
 * num_class (in)     : number of class in classlist
 * start_lsa (in/out) : start lsa to extract log record
 * end_lsa (in/out)   : end lsa to extract log record
 * num_info (in/out)  : number of log info to extract, and number of log info that is extracted
 * forward (in)       : direction of traversing log records
 * info_list (out)    : log info list
 */

int
flashback_get_loginfo (int trid, char *user, OID * classlist, int num_class, LOG_LSA * start_lsa, LOG_LSA * end_lsa,
		       int *num_item, bool forward, char **info_list, int *invalid_class_idx)
{
#if defined (SERVER_MODE)
  int error_code = ER_FAILED;
  int request_size = 0;
  char *request = NULL, *ptr, *start_ptr;

  char *area = NULL;
  int area_size = 0;
  bool replied = false;

  /* request with : tranid, user, num class, classlist, start_lsa, end_lsa, num_item, forward/backward */

  request_size =
    OR_INT_SIZE + or_packed_string_length (user,
					   NULL) + OR_INT_SIZE + OR_OID_SIZE * num_class + OR_LOG_LSA_ALIGNED_SIZE * 2 +
    OR_INT_SIZE + OR_INT_SIZE;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_FLASHBACK_GET_LOGINFO, er_errid ());

  request = (char *) malloc (request_size + MAX_ALIGNMENT);
  if (request == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) request_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  ptr = start_ptr = PTR_ALIGN (request, MAX_ALIGNMENT);

  ptr = or_pack_int (ptr, trid);
  ptr = or_pack_string (ptr, user);
  ptr = or_pack_int (ptr, num_class);
  for (int i = 0; i < num_class; i++)
    {
      ptr = or_pack_oid (ptr, &classlist[i]);
    }
  ptr = or_pack_log_lsa (ptr, start_lsa);
  ptr = or_pack_log_lsa (ptr, end_lsa);
  ptr = or_pack_int (ptr, *num_item);
  ptr = or_pack_int (ptr, (int) forward);

  request_size = ptr - start_ptr;

  {
    THREAD_ENTRY *thread_p = enter_server (NET_SERVER_FLASHBACK_GET_LOGINFO);

    error_code = xflashback_get_loginfo (thread_p, start_ptr, request_size, &area, &area_size);
    replied = true;

    exit_server (*thread_p);
  }

  if (replied)
    {
      if (error_code == ER_FLASHBACK_SCHEMA_CHANGED)
	{
	  OID invalid_classoid;

	  or_unpack_oid (area, &invalid_classoid);

	  *invalid_class_idx = flashback_find_class_index (classlist, num_class, invalid_classoid);
	}
      else if (error_code == NO_ERROR)
	{
	  /* area : start lsa | end lsa | num item | item list */
	  ptr = or_unpack_log_lsa (area, start_lsa);
	  ptr = or_unpack_log_lsa (ptr, end_lsa);
	  ptr = or_unpack_int (ptr, num_item);

	  ptr = PTR_ALIGN (ptr, MAX_ALIGNMENT);

	  *info_list = (char *) malloc (area_size - (ptr - area));
	  if (*info_list == NULL)
	    {
	      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, area_size - (ptr - area));
	    }

	  memcpy (*info_list, ptr, area_size - (ptr - area));
	}

      free_and_init (area);
    }

  free_and_init (request);

  return error_code;
#else /* !SERVER_MODE */
  return ER_NOT_IN_STANDALONE;
#endif
}

int
plcsql_compile (const PLCSQL_COMPILE_REQUEST & compile_request, PLCSQL_COMPILE_RESPONSE & compile_response)
{
  int req_error = NO_ERROR;
  int success = ER_FAILED;

  cubmem::extensible_block eb;
  if (STMT_FAIL_REFUSES (NET_SERVER_PLCSQL_COMPILE))
    {
      compile_response.err_code = er_errid ();
      compile_response.err_msg = er_msg ()? er_msg () : "unknown compile error";
      return er_errid ();
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_PLCSQL_COMPILE);

  {
    cubpl::compile_handler compile_handler;
    success = compile_handler.compile (compile_request, eb);
  }

  exit_server (*thread_p);

  // unpack after exit_server (): ownership of the private allocated objects should be out of server mode
  if (success == NO_ERROR)
    {
      packing_unpacker unpacker (eb.get_ptr (), eb.get_size ());
      if (eb.get_size () > 0)
	{
	  unpacker.unpack_all (compile_response);
	}
    }
  else
    {
      compile_response.err_code = (er_errid () != NO_ERROR) ? er_errid () : success;
      compile_response.err_msg = er_msg ()? er_msg () : "unknown compile error";
    }

  return success;
}

/*
 * mmon_get_server_info - request to server to get server memory usage info
 *
 * return : cubrid error
 *
 *   server_info(in/out): save memory usage information of the server
 */
int
mmon_get_server_info (MMON_SERVER_INFO & server_info)
{
#if   defined(SERVER_MODE) && !defined(WINDOWS)
  if (!mmon_is_memory_monitor_enabled ())
    {
      return ER_FAILED;
    }
  mmon_aggregate_server_info (server_info);
  return NO_ERROR;
#else /* !(SERVER_MODE && !WINDOWS) */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "memmon");
  return ER_NOT_IN_STANDALONE;
#endif /* SERVER_MODE && !WINDOWS */
}

/*
 * mmon_disable_force - request to server to disable memory_monitor forcely
 *
 * return : cubrid error
 */
int
mmon_disable_force ()
{
#if   defined(SERVER_MODE) && !defined(WINDOWS)
  mmon_disabled = true;
  return NO_ERROR;
#else /* !(SERVER_MODE && !WINDOWS) */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "memmon");
  return ER_NOT_IN_STANDALONE;
#endif /* SERVER_MODE && !WINDOWS */
}

/*
 * tdes_set_query_start_info () - set the start time and sql text of the transaction
 *   return:  none
 *   sql_user_text(in): the sql user text
 */
void
tdes_set_query_start_info (char *sql_user_text)
{
#if   defined (SERVER_MODE)
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_TDES_SET_QUERY_START_INFO,);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_TDES_SET_QUERY_START_INFO);

  xtdes_set_query_start_info (thread_p, sql_user_text);

  exit_server (*thread_p);
#endif
}

/*
 * tdes_reset_query_start_info () - reset the query start time and sql text set by tdes_set_query_start_info (),
 *                                  keeping the error of the caller
 *   return:  none
 */
void
tdes_reset_query_start_info (void)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p;

  /* as a CS client's best-effort request: a failure neither fails the statement nor changes its error */
  er_stack_push ();
  thread_p = enter_server (NET_SERVER_TDES_RESET_QUERY_START_INFO);
  xtdes_reset_query_start_info (thread_p);
  exit_server (*thread_p);
  er_stack_pop ();
#endif
}

/* lob_create_dir - create external lob directory
 *
 * return: error code
 *
 *   hfid(in): When creating the LOB directory, use each table's HFID as the directory name to distinguish them
 *   attrid_arr (in): An array that stores LOB attribute ids of the table.
 *                    When creating the LOB directory, each LOB attribute is distinguished by its id
 *   lob_attrid_arr_length(in): length of attrid_arr
 */
int
lob_create_dir (HFID * hfid, int *attrid_arr, int lob_attrid_arr_length)
{
  int error = NO_ERROR;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOB_CREATE_DIR, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOB_CREATE_DIR);

  error = xlob_create_dir (thread_p, hfid, attrid_arr, lob_attrid_arr_length);

  exit_server (*thread_p);

  return error;
}

/* lob_remove_dir - remove lob directory
 *
 * return: error code
 *
 *   hfid(in): Used to identify the table when removing the LOB directory
 *   attrid(in): Used to identify the table's LOB attribute when removing the LOB directory
 */
int
lob_remove_dir (HFID * hfid, int attrid)
{
  int error = NO_ERROR;
  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_LOB_REMOVE_DIR, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_LOB_REMOVE_DIR);

  error = xlob_remove_dir (thread_p, hfid, attrid);

  exit_server (*thread_p);

  return error;
}

/*
 * file_dump_file_list -
 *
 * return:
 *
 *   outfp(in):
 *   invalid_file_only(in):
 */
int
file_dump_file_list (FILE * outfp, bool invalid_only)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_CLEANFILEDB_DUMP_FILE_LIST, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_CLEANFILEDB_DUMP_FILE_LIST);

  success = xfile_tracker_dump_file_list (thread_p, outfp, invalid_only);

  exit_server (*thread_p);

  return success;
}

#if defined (SERVER_MODE)
/* In a folded session, client-half stream state lives in client_session_context so concurrent
 * sessions stay isolated and a yielded/expired session retires its own download list. */
#define stream_Is_open (csc_current ()->stream_is_open)
#define stream_Savepoint (csc_current ()->stream_savepoint)
#define stream_Downloads (csc_current ()->stream_downloads)
#define stream_Download_count (csc_current ()->stream_download_count)
#define stream_Download_capacity (csc_current ()->stream_download_capacity)

static int
stream_download_add (INT64 handle)
{
  if (stream_Download_count == stream_Download_capacity)
    {
      int capacity = stream_Download_capacity == 0 ? 16 : 2 * stream_Download_capacity;
      INT64 *grown = (INT64 *) realloc (stream_Downloads, capacity * sizeof (INT64));

      if (grown == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, capacity * sizeof (INT64));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      stream_Downloads = grown;
      stream_Download_capacity = capacity;
    }

  stream_Downloads[stream_Download_count++] = handle;
  return NO_ERROR;
}

static int
stream_download_find (INT64 handle)
{
  for (int i = 0; i < stream_Download_count; i++)
    {
      if (stream_Downloads[i] == handle)
	{
	  return i;
	}
    }
  return -1;
}

/*
 * stream_roll_back_given_up () - Undo what an upload given up without its END flushed, as for a failed statement
 *   reaches_transaction(in): false when the request failed on the wire, or the server already rolled back
 */
static void
stream_roll_back_given_up (bool reaches_transaction)
{
  const char *savepoint = stream_Savepoint;

  stream_Savepoint = NULL;
  if (savepoint == NULL || !reaches_transaction)
    {
      return;
    }

  /* the error that ended the upload is the one to report. A rollback that finds the transaction already aborted
   * by the server (killed) aborts it whole and clears the saved errors (tran_unilaterally_abort ()), so restore
   * only what is still saved: the abort error is then the one to report. */
  er_stack_push ();
  (void) tran_abort_upto_system_savepoint (savepoint);
  er_restore_last_error ();
}

static void
stream_download_remove (INT64 handle)
{
  int i = stream_download_find (handle);

  if (i >= 0)
    {
      stream_Downloads[i] = stream_Downloads[--stream_Download_count];
    }
}
#endif /* SERVER_MODE */

/*
 * stream_from_is_open () - Is a stream session open for this client?
 *   return: true between a successful stream_from_init () and stream_from_end ()
 */
bool
stream_from_is_open (void)
{
#if defined (SERVER_MODE)
#if defined(SERVER_MODE)
  if (!csc_bracket_is_active ())
    {
      return false;
    }
#endif /* SERVER_MODE */
  return stream_Is_open;
#else /* SA_MODE */
  return false;
#endif /* SA_MODE */
}

/*
 * stream_from_reset () - Forget the stream session this connection was holding
 *
 * Called where the server-side session or transaction is known to be gone: ending the
 * client session, shutting the database connection down, committing or rolling back.
 * A client that goes away mid-stream never sends END, and this flag would otherwise
 * survive into the next client the CAS process serves -- where do_commit_after_execute ()
 * would read it and defer every auto-commit forever. The server releases every download
 * handle with the transaction, so they go too.
 */
void
stream_from_reset (void)
{
#if defined (SERVER_MODE)
#if defined(SERVER_MODE)
  if (!csc_bracket_is_active ())
    {
      return;
    }
#endif /* SERVER_MODE */
  stream_Is_open = false;
  stream_Savepoint = NULL;
  stream_Download_count = 0;
#endif /* SERVER_MODE */
}

/*
 * stream_from_final () - Free this thread's download list, as a folded client_session_context finishes
 */
void
stream_from_final (void)
{
#if defined (SERVER_MODE)
#if defined(SERVER_MODE)
  if (!csc_bracket_is_active ())
    {
      return;
    }
#endif /* SERVER_MODE */
  free_and_init (stream_Downloads);
  stream_Download_count = 0;
  stream_Download_capacity = 0;
  stream_Is_open = false;
  stream_Savepoint = NULL;
#endif /* SERVER_MODE */
}

/*
 * stream_from_holds_download () - Does a download handle still tie this client's transaction?
 */
bool
stream_from_holds_download (void)
{
#if defined (SERVER_MODE)
#if defined(SERVER_MODE)
  if (!csc_bracket_is_active ())
    {
      return false;
    }
#endif /* SERVER_MODE */
  return stream_Download_count > 0;
#else /* SA_MODE */
  return false;
#endif /* SA_MODE */
}

/*
 * stream_from_holds_handle () - Is handle one of the downloads this client holds?
 */
bool
stream_from_holds_handle (INT64 handle)
{
#if defined (SERVER_MODE)
#if defined(SERVER_MODE)
  if (!csc_bracket_is_active ())
    {
      return false;
    }
#endif /* SERVER_MODE */
  return stream_download_find (handle) >= 0;
#else /* SA_MODE */
  return false;
#endif /* SA_MODE */
}

#if   defined(SERVER_MODE)
/*
 * stream_fold_error () - Align the folded client half with an error returned from the server half
 *   return: rc, or ER_LK_UNILATERALLY_ABORTED when exit_server () unilaterally rolled the transaction back
 *
 * exit_server () already ran abort_tran_on_error () on the server side, ending every upload and download of the
 * transaction on ER_LK_UNILATERALLY_ABORTED or ER_DB_NO_MODIFICATIONS. Bring the client half in line too while
 * preserving the error that caused it.
 */
static int
stream_fold_error (int rc)
{
  if (rc != NO_ERROR && er_errid () == ER_LK_UNILATERALLY_ABORTED)
    {
      rc = ER_LK_UNILATERALLY_ABORTED;
    }

  if (rc == ER_LK_UNILATERALLY_ABORTED || rc == ER_DB_NO_MODIFICATIONS)
    {
      er_stack_push ();
      (void) tran_abort_only_client (false);
      er_stack_pop ();
    }

  return rc;
}
#endif /* SERVER_MODE */

/*
 * stream_from_init () - Open a client->server byte-stream session on the server
 *   return: error code
 *   stream_kind(in): the consumer's own STREAM_KIND_* tag
 *   config(in): consumer-specific config blob (already or_pack_*'d by the caller)
 *   config_len(in): length of config in bytes
 *   flags(in): STREAM_FLAG_FINAL to end the stream with data in the same request
 *   data(in), data_len(in): the first chunk, or none
 *   count(out): with STREAM_FLAG_FINAL, what END would have returned
 *   ends_unit_of_work(out): does END of this kind finish the statement? Answered
 *                           on a refusal too, since the open may already have put
 *                           work into the transaction
 *
 * The server factory dispatches on stream_kind to build the matching session.
 * This entry is consumer-agnostic; the config blob is opaque here.
 */
int
stream_from_init (int stream_kind, const char *config, int config_len, int flags, const char *data, int data_len,
		  INT64 * count, bool * ends_unit_of_work)
{
#if   defined(SERVER_MODE)
  int rc = NO_ERROR;
  bool ends = false;
  INT64 final_count = 0;

  if (STMT_FAIL_REFUSES (NET_SERVER_STREAM_INIT))
    {
      if (count != NULL)
	{
	  *count = 0;
	}
      if (ends_unit_of_work != NULL)
	{
	  *ends_unit_of_work = false;
	}
      return stream_fold_error (er_errid ());
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_STREAM_INIT);

  if (modification_is_refused (thread_p))
    {
      rc = ER_DB_NO_MODIFICATIONS;
    }
  else
    {
      rc = xstream_from_init (thread_p, stream_kind, flags, config, config_len, data, data_len, &final_count, &ends);
    }

  exit_server (*thread_p);

  rc = stream_fold_error (rc);

  /* a refused open leaves whatever was open before it, and a FINAL one leaves nothing open */
  if (rc == NO_ERROR && !(flags & STREAM_FLAG_FINAL))
    {
      stream_Is_open = true;
      stream_Savepoint = NULL;
    }
  if (count != NULL)
    {
      *count = (rc == NO_ERROR) ? final_count : 0;
    }
  if (ends_unit_of_work != NULL)
    {
      *ends_unit_of_work = ends;
    }

  return rc;
#else /* SA_MODE */
  /* there is no client->server hop in standalone mode, and reporting success
   * would let a consumer stream into nothing and call it a zero-row load */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "stream session");
  return ER_NOT_IN_STANDALONE;
#endif /* SA_MODE */
}

/*
 * file_clean_invalid_file -
 *
 * return:
 *
 *   heap(out):
 *   heap_ovf(out):
 *   btree(out):
 *   btree_ovf(out):
 */
int
file_clean_invalid_file (int *heap, int *heap_ovf, int *btree, int *btree_ovf)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_CLEANFILEDB_CLEAN_INVALID_FILE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_CLEANFILEDB_CLEAN_INVALID_FILE);

  success = xfile_tracker_clean_invalid_file (thread_p, heap, heap_ovf, btree, btree_ovf);

  exit_server (*thread_p);

  return success;
}

int
internal_lob_dml_make_slot_value (DB_VALUE * value, DB_TYPE type, int slot)
{
  char marker_text[64];
  int marker_len;

  if (value == NULL || (type != DB_TYPE_BLOB && type != DB_TYPE_CLOB) || slot < 0)
    {
      return stream_session_set_error ("invalid LOB DML slot value");
    }

  marker_len = snprintf (marker_text, sizeof (marker_text), INTERNAL_LOB_DML_SLOT_PREFIX "%d", slot);
  if (marker_len <= 0 || marker_len >= (int) sizeof (marker_text))
    {
      return stream_session_set_error ("LOB DML slot value is too large");
    }

  return db_make_internal_lob_marker_value (value, type, marker_text, marker_len,
					    DB_VALUE_INTERNAL_LOB_MARKER_DML_SLOT);
}

int
internal_lob_dml_from_init (const XASL_ID * xasl_id, int dbval_count, const DB_VALUE * dbvals,
			    QUERY_FLAG query_flag, const CACHE_TIME * client_cache_time, int query_timeout,
			    const internal_lob_dml_slot_config * slot_configs, int slot_count)
{
#if defined (SERVER_MODE)
  size_t packed_dbvals_size = 0;
  size_t config_size;
  char *config = NULL;
  char *packed_dbvals = NULL;
  char *ptr;
  char *packed_dbvals_size_ptr;
  char *packed_dbvals_ptr;
  int packed_dbvals_length;
  int error;

  if (xasl_id == NULL || XASL_ID_IS_NULL (xasl_id) || dbval_count < 0 || (dbval_count > 0 && dbvals == NULL)
      || client_cache_time == NULL || query_timeout < 0 || slot_configs == NULL || slot_count <= 0
      || slot_count > 1024 || IS_QUERY_EXECUTE_WITH_COMMIT (query_flag) || IS_TRAN_AUTO_COMMIT (query_flag))
    {
      return stream_session_set_error ("invalid LOB DML client configuration");
    }

  for (int i = 0; i < dbval_count; i++)
    {
      error = internal_lob_locator_check_value (&dbvals[i]);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  for (int i = 0; i < dbval_count; i++)
    {
      packed_dbvals_size += OR_VALUE_ALIGNED_SIZE ((DB_VALUE *) & dbvals[i]);
      if (packed_dbvals_size > INT_MAX)
	{
	  return stream_session_set_error ("LOB DML parameter data is too large");
	}
    }

  config_size = OR_INT_SIZE + OR_XASL_ID_SIZE + OR_INT_SIZE * 5 + OR_CACHE_TIME_SIZE
    + (size_t) slot_count *INTERNAL_LOB_DML_SLOT_CONFIG_SIZE + packed_dbvals_size;
  if (config_size > INT_MAX)
    {
      return stream_session_set_error ("LOB DML configuration is too large");
    }

  config = (char *) malloc (config_size);
  if (packed_dbvals_size > 0)
    {
      packed_dbvals = (char *) malloc (packed_dbvals_size);
    }
  if (config == NULL || (packed_dbvals_size > 0 && packed_dbvals == NULL))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, config_size);
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto exit;
    }

  ptr = or_pack_int (config, INTERNAL_LOB_DML_CONFIG_VERSION);
  OR_PACK_XASL_ID (ptr, xasl_id);
  ptr = or_pack_int (ptr, dbval_count);
  packed_dbvals_size_ptr = ptr;
  ptr = or_pack_int (ptr, 0);
  ptr = or_pack_int (ptr, query_flag);
  OR_PACK_CACHE_TIME (ptr, client_cache_time);
  ptr = or_pack_int (ptr, query_timeout);
  ptr = or_pack_int (ptr, slot_count);

  for (int i = 0; i < slot_count; i++)
    {
      INT64 data_length = (INT64) slot_configs[i].data_length;
      INT64 logical_length = (INT64) slot_configs[i].logical_length;

      ptr = or_pack_int (ptr, (int) slot_configs[i].type);
      OR_PUT_INT64 (ptr, &data_length);
      ptr += OR_INT64_SIZE;
      OR_PUT_INT64 (ptr, &logical_length);
      ptr += OR_INT64_SIZE;
      ptr = or_pack_int (ptr, slot_configs[i].flags);
      ptr = or_pack_oid (ptr, &slot_configs[i].class_oid);
    }

  packed_dbvals_ptr = packed_dbvals;
  for (int i = 0; i < dbval_count; i++)
    {
      packed_dbvals_ptr = or_pack_db_value (packed_dbvals_ptr, (DB_VALUE *) & dbvals[i]);
    }
  packed_dbvals_length = packed_dbvals_size > 0 ? CAST_BUFLEN (packed_dbvals_ptr - packed_dbvals) : 0;
  OR_PUT_INT (packed_dbvals_size_ptr, packed_dbvals_length);
  if (packed_dbvals_length > 0)
    {
      memcpy (ptr, packed_dbvals, (size_t) packed_dbvals_length);
      ptr += packed_dbvals_length;
    }

  error = stream_from_init (STREAM_KIND_INTERNAL_LOB_DML, config, CAST_BUFLEN (ptr - config));

exit:
  free_and_init (packed_dbvals);
  free_and_init (config);
  return error;
#else /* SA_MODE */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DB_UNIMPLEMENTED, 1,
	  "LOB DML stream is only used in client/server mode");
  return ER_DB_UNIMPLEMENTED;
#endif /* SERVER_MODE */
}

int
internal_lob_dml_from_send_data (int slot, DB_BIGINT offset, const char *data, int data_len)
{
#if defined (SERVER_MODE)
  const int frame_header_size = OR_INT_SIZE + OR_INT64_SIZE;
  char *frame;
  int error;
  INT64 packed_offset = (INT64) offset;

  if (slot < 0 || offset < 0 || data_len < 0 || (data_len > 0 && data == NULL)
      || data_len > INT_MAX - frame_header_size)
    {
      return stream_session_set_error ("invalid LOB DML payload frame");
    }

  frame = (char *) malloc ((size_t) frame_header_size + data_len);
  if (frame == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) frame_header_size + data_len);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  OR_PUT_INT (frame, slot);
  OR_PUT_INT64 (frame + OR_INT_SIZE, &packed_offset);
  if (data_len > 0)
    {
      memcpy (frame + frame_header_size, data, (size_t) data_len);
    }
  error = stream_from_send_data (frame, frame_header_size + data_len);
  free_and_init (frame);
  return error;
#else /* SA_MODE */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DB_UNIMPLEMENTED, 1,
	  "LOB DML stream is only used in client/server mode");
  return ER_DB_UNIMPLEMENTED;
#endif /* SERVER_MODE */
}

/*
 * internal_lob_dml_from_end () - stream_from_end () for STREAM_KIND_INTERNAL_LOB_DML, whose END runs the statement
 *   return: error code
 *   count(out): the statement's row count
 *
 * A stored procedure of the statement may call back here before the reply, so END is served as an execute is.
 */
int
internal_lob_dml_from_end (INT64 * count)
{
#if defined (SERVER_MODE)
  int rc = NO_ERROR;

  *count = 0;

  if (STMT_FAIL_REFUSES (NET_SERVER_INTERNAL_LOB_DML_END))
    {
      /* the end never reached the session: nothing is rolled back to its savepoint from here */
      stream_Is_open = false;
      rc = stream_fold_error (er_errid ());
      stream_roll_back_given_up (false);
      return rc;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_INTERNAL_LOB_DML_END);

  if (modification_is_refused (thread_p))
    {
      rc = ER_DB_NO_MODIFICATIONS;
    }
  else
    {
      rc = xinternal_lob_dml_end (thread_p, NULL, 0, count);
    }

  exit_server (*thread_p);

  /* as in stream_from_end (): the server drops the session on END whether or not it reported an error */
  stream_Is_open = false;

  rc = stream_fold_error (rc);
  if (rc != NO_ERROR)
    {
      *count = 0;
      stream_roll_back_given_up (rc != ER_LK_UNILATERALLY_ABORTED && rc != ER_DB_NO_MODIFICATIONS);
    }
  stream_Savepoint = NULL;

  return rc;
#else /* SA_MODE */
  *count = 0;
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_DB_UNIMPLEMENTED, 1,
	  "LOB DML stream is only used in client/server mode");
  return ER_DB_UNIMPLEMENTED;
#endif /* SERVER_MODE */
}

/*
 * Locators the server sent this client, in query results or fetched objects. A locator names only the base table,
 * so one this client was given (perhaps through a view) is usable as it is; any other must pass the SELECT
 * privilege of its table, the check an OID read gets.
 */
#if defined (SERVER_MODE)
/* the client half of a session: what it reads was sent to its client, and what it sends is the client's. The set of
 * locators lives in the session (session_internal_lob_issued ()), so a client that takes the session up again on
 * another connection keeps them, as a CAS hands them over when it lets the client go. */
static bool
internal_lob_in_client_half (void)
{
  return csc_bracket_is_active () && db_on_server == 0;
}
#endif /* SERVER_MODE */

/*
 * internal_lob_locator_note_issued () - Remember a locator the server sent this client.
 */
void
internal_lob_locator_note_issued (const char *locator, int size)
{
#if defined (SERVER_MODE)
  INTERNAL_LOB_MARKER_LOCATOR_FIELDS fields;
  internal_lob_issued_locators *issued;
  int consumed = 0;

  if (!internal_lob_in_client_half () || locator == NULL
      || !internal_lob_marker_parse_locator_fields (locator, size, &fields, &consumed))
    {
      return;
    }

  issued = session_internal_lob_issued (thread_get_thread_entry_info ());
  if (issued == NULL)
    {
      er_clear ();
      return;
    }
  issued->add (internal_lob_issued_locators::key (fields.volid, fields.pageid, fields.slotid, fields.stamp));
#endif /* SERVER_MODE */
}

/*
 * internal_lob_locator_forget_issued () - Forget them when the client session ends or a CAS takes the next client.
 *   A session's set ends with the session.
 */
void
internal_lob_locator_forget_issued (void)
{
}

/*
 * internal_lob_locator_hand_over_issued () - Move them to the client's server session; they are kept there already.
 */
int
internal_lob_locator_hand_over_issued (void)
{
  return NO_ERROR;
}

/*
 * internal_lob_locator_check_access () - May the current user read the value this locator names?
 *   return: NO_ERROR, or ER_AU_SELECT_FAILURE (or the error that stopped the check)
 */
int
internal_lob_locator_check_access (const char *locator, int size)
{
#if defined (SERVER_MODE)
  INTERNAL_LOB_MARKER_LOCATOR_FIELDS fields;
  internal_lob_issued_locators *issued;
  int consumed = 0;
  OID class_oid;
  MOP class_mop;
  SM_CLASS *class_ = NULL;
  int is_class;
  int au_save;
  int error;

  if (!internal_lob_in_client_half ())
    {
      return NO_ERROR;
    }

  if (locator == NULL || !internal_lob_marker_parse_locator_fields (locator, size, &fields, &consumed))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_SELECT_FAILURE, 0);
      return ER_AU_SELECT_FAILURE;
    }

  issued = session_internal_lob_issued (thread_get_thread_entry_info ());
  if (issued == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }
  if (issued->has (internal_lob_issued_locators::key (fields.volid, fields.pageid, fields.slotid, fields.stamp)))
    {
      return NO_ERROR;
    }

  /* not given to this client: its table must be readable, and must be a table (the locator text is the client's) */
  if (fields.class_pageid < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_SELECT_FAILURE, 0);
      return ER_AU_SELECT_FAILURE;
    }
  class_oid.volid = (short) fields.class_volid;
  class_oid.pageid = fields.class_pageid;
  class_oid.slotid = (short) fields.class_slotid;
  class_mop = ws_mop (&class_oid, NULL);
  is_class = (class_mop != NULL) ? locator_is_class (class_mop, DB_FETCH_READ) : 0;
  if (is_class <= 0)
    {
      if (is_class < 0)
	{
	  return is_class;
	}
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_SELECT_FAILURE, 0);
      return ER_AU_SELECT_FAILURE;
    }

  /* the user's own privilege even where authorization is off (a template applies values with it off) */
  AU_SAVE_AND_ENABLE (au_save);
  error = au_fetch_class (class_mop, &class_, AU_FETCH_READ, AU_SELECT);
  AU_RESTORE (au_save);
  return error;
#else /* SERVER_MODE */
  return NO_ERROR;
#endif /* SERVER_MODE */
}

/* The locator a value names: a column value (LOCATOR marker) or a top-level conversion result (STREAM marker). */
static bool
internal_lob_value_locator (const DB_VALUE * value, const char **locator, int *size)
{
  int marker = db_value_get_internal_lob_marker (value);

  if ((marker != DB_VALUE_INTERNAL_LOB_MARKER_LOCATOR && marker != DB_VALUE_INTERNAL_LOB_MARKER_STREAM)
      || !db_get_internal_lob_marker_text (value, marker, NULL, locator, size))
    {
      return false;
    }
  if (marker == DB_VALUE_INTERNAL_LOB_MARKER_STREAM)
    {
      return internal_lob_marker_parse_scalar_stream (*locator, *size, NULL, NULL, locator, size);
    }
  return true;
}

/*
 * internal_lob_locator_note_issued_value () - internal_lob_locator_note_issued () for a value read from the server.
 */
void
internal_lob_locator_note_issued_value (const DB_VALUE * value)
{
  const char *locator;
  int size;

  if (internal_lob_value_locator (value, &locator, &size))
    {
      internal_lob_locator_note_issued (locator, size);
    }
}

/*
 * internal_lob_locator_check_value () - internal_lob_locator_check_access () for a value the client sends.
 */
int
internal_lob_locator_check_value (const DB_VALUE * value)
{
  const char *locator;
  int size;

  if (!internal_lob_value_locator (value, &locator, &size))
    {
      return NO_ERROR;
    }
  return internal_lob_locator_check_access (locator, size);
}

/* The client half of STREAM_KIND_INTERNAL_LOB_READ. A driver may open it; the server takes the class lock, and the
 * reader must have been given the locator or be allowed to read its table. */
static int
internal_lob_read_authorize (const char *config, int config_len)
{
  INTERNAL_LOB_MARKER_LOCATOR_FIELDS fields;
  int locator_len = config_len - INTERNAL_LOB_READ_CONFIG_HEADER_SIZE;
  int consumed = 0;

  if (config == NULL || locator_len <= 0
      || !internal_lob_marker_parse_locator_fields (config + INTERNAL_LOB_READ_CONFIG_HEADER_SIZE, locator_len,
						    &fields, &consumed) || consumed != locator_len)
    {
      return stream_session_set_error ("invalid LOB read configuration");
    }

  return internal_lob_locator_check_access (config + INTERNAL_LOB_READ_CONFIG_HEADER_SIZE, locator_len);
}

/* The client half of STREAM_KIND_INTERNAL_LOB (upload). A driver may open it: the upload names no table, and the
 * statement that later binds its token is checked like any other. */
static int
internal_lob_upload_authorize (const char *config, int config_len)
{
  return NO_ERROR;
}

// *INDENT-OFF*
namespace
{
  struct internal_lob_read_client_registrar
  {
    internal_lob_read_client_registrar ()
    {
      stream_kind_client_desc desc = { true, internal_lob_read_authorize };
      stream_kind_client_desc upload_desc = { true, internal_lob_upload_authorize };

      if (stream_kind_client_register (STREAM_KIND_INTERNAL_LOB_READ, desc) != NO_ERROR
	  || stream_kind_client_register (STREAM_KIND_INTERNAL_LOB, upload_desc) != NO_ERROR)
	{
	  assert (false);
	}
    }
  };

  internal_lob_read_client_registrar internal_lob_read_client_registrar_instance;
}
// *INDENT-ON*

/*
 * internal_lob_read_from_open () - Open a download of one stored internal LOB value
 *   return: error code
 *   locator(in), locator_len(in): the locator text, without a NUL
 *   start_offset(in): bytes the server skips first
 *   first_max, flags, handle, buf, nread, reply_flags: as stream_from_read_open ()
 */
int
internal_lob_read_from_open (const char *locator, int locator_len, INT64 start_offset, int first_max, int flags,
			     INT64 * handle, char *buf, int *nread, int *reply_flags)
{
  char *config;
  int config_len;
  int error;

  *handle = 0;
  *nread = 0;
  *reply_flags = 0;

  if (locator == NULL || locator_len <= 0 || locator_len > INT_MAX - INTERNAL_LOB_READ_CONFIG_HEADER_SIZE)
    {
      return stream_session_set_error ("invalid LOB read configuration");
    }

  config_len = INTERNAL_LOB_READ_CONFIG_HEADER_SIZE + locator_len;
  config = (char *) malloc ((size_t) config_len);
  if (config == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) config_len);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  OR_PUT_INT (config, INTERNAL_LOB_READ_CONFIG_VERSION);
  OR_PUT_INT (config + OR_INT_SIZE, 0);
  OR_PUT_INT64 (config + OR_INT_SIZE * 2, &start_offset);
  memcpy (config + INTERNAL_LOB_READ_CONFIG_HEADER_SIZE, locator, (size_t) locator_len);

#if defined (SERVER_MODE)
  error = stream_from_read_open (STREAM_KIND_INTERNAL_LOB_READ, config, config_len, first_max, flags, handle, buf,
				 nread, reply_flags);
#else /* SERVER_MODE */
  error = stream_kind_client_authorize (STREAM_KIND_INTERNAL_LOB_READ, config, config_len);
  if (error == NO_ERROR)
    {
      /* SA runs the core in this process, on a table its transaction end purges (session_end_tran_streams) */
      THREAD_ENTRY *thread_p = enter_server ();
      stream_handle_table *handles = session_sa_stream_handles ();

      error = (handles == NULL) ? ER_FAILED : stream_download_open (thread_p, *handles, STREAM_KIND_INTERNAL_LOB_READ,
								    config, config_len,
								    LOG_FIND_THREAD_TRAN_INDEX (thread_p),
								    logtb_find_current_tranid (thread_p),
								    session_stream_client_id (thread_p), first_max,
								    flags, buf, nread, reply_flags, handle);
      exit_server (*thread_p);
    }
#endif /* !SERVER_MODE */
  free_and_init (config);
  return error;
}

/*
 * internal_lob_read_from_read () - stream_from_read () for a handle internal_lob_read_from_open () opened
 *   SA has no stream transport (stream_from_read () refuses it), so it reads from its own table here.
 */
int
internal_lob_read_from_read (INT64 handle, char *buf, int max, int flags, int *nread, int *reply_flags)
{
#if defined (SERVER_MODE)
  return stream_from_read (handle, buf, max, flags, nread, reply_flags);
#else /* SERVER_MODE */
  THREAD_ENTRY *thread_p;
  stream_handle_table *handles;
  int rc;

  *nread = 0;
  *reply_flags = 0;

  thread_p = enter_server ();
  handles = session_sa_stream_handles ();
  rc = (handles == NULL) ? ER_FAILED : stream_download_read (thread_p, *handles, handle,
							     LOG_FIND_THREAD_TRAN_INDEX (thread_p),
							     logtb_find_current_tranid (thread_p), max, flags, buf,
							     nread, reply_flags);
  exit_server (*thread_p);

  return rc;
#endif /* !SERVER_MODE */
}

/*
 * internal_lob_read_from_release () - stream_from_release () for a handle internal_lob_read_from_open () opened
 */
int
internal_lob_read_from_release (INT64 handle)
{
#if defined (SERVER_MODE)
  return stream_from_release (handle);
#else /* SERVER_MODE */
  THREAD_ENTRY *thread_p = enter_server ();
  stream_handle_table *handles = session_sa_stream_handles ();

  if (handles != NULL)
    {
      handles->release (thread_p, handle, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
    }
  exit_server (*thread_p);

  return NO_ERROR;
#endif /* !SERVER_MODE */
}

/*
 * internal_lob_read_values () - Read small internal LOB values whole, in one request and with no stream
 *   return: error code of the request
 *   count(in): 1 to INTERNAL_LOB_READ_MAX_COUNT
 *   locators(in), locator_lens(in): the locator texts, without a NUL
 *   contents(out): the bytes of the values given, one after the other; the caller frees it (free_and_init)
 *   sizes(out): the bytes of each value, or -1 for one not given: the user may not read it, it is gone, it has more
 *               than INTERNAL_LOB_NO_STREAM_MAX bytes, its table is locked, or the reply was full.
 *               internal_lob_read_from_open () reads that one, or reports why it cannot.
 */
int
internal_lob_read_values (int count, const char *const *locators, const int *locator_lens, char **contents, int *sizes)
{
  // *INDENT-OFF*
  std::vector<const char *> texts;
  std::vector<int> text_sizes;
  std::vector<int> asked;
  std::vector<int> given;
  // *INDENT-ON*
  int asked_count;
  int err = NO_ERROR;

  *contents = NULL;
  if (count <= 0 || count > INTERNAL_LOB_READ_MAX_COUNT)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_INVALID_ARGUMENTS, 0);
      return ER_OBJ_INVALID_ARGUMENTS;
    }

  for (int i = 0; i < count; i++)
    {
      sizes[i] = -1;
      err = internal_lob_locator_check_access (locators[i], locator_lens[i]);
      if (err == NO_ERROR)
	{
	  texts.push_back (locators[i]);
	  text_sizes.push_back (locator_lens[i]);
	  asked.push_back (i);
	}
      else if (err == ER_LK_UNILATERALLY_ABORTED || ER_IS_SERVER_DOWN_ERROR (err))
	{
	  return err;
	}
      else
	{
	  er_clear ();
	}
    }
  asked_count = (int) asked.size ();
  if (asked_count == 0)
    {
      return NO_ERROR;
    }
  given.assign (asked_count, -1);

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_INTERNAL_LOB_READ, er_errid ());

  int contents_size = internal_lob_read_small_values_bytes (asked_count, texts.data (), text_sizes.data ());
  char *data = (char *) malloc (MAX (contents_size, 1));
  THREAD_ENTRY *thread_p;

  if (data == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) MAX (contents_size, 1));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  thread_p = enter_server (NET_SERVER_INTERNAL_LOB_READ);
  err = internal_lob_read_small_values (thread_p, asked_count, texts.data (), text_sizes.data (), data, contents_size,
					given.data ());
  exit_server (*thread_p);
  if (err != NO_ERROR)
    {
      free_and_init (data);
      return err;
    }
  *contents = data;

  for (int i = 0; i < asked_count; i++)
    {
      sizes[asked[i]] = given[i];
    }
  return NO_ERROR;
}

#if !defined(NDEBUG)
/*
 * file_delete_target_file -
 *
 * return:
 */
int
file_delete_target_file (const char *target_vfid_str)
{
  int success;

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_CLEANFILEDB_DELETE_TARGET_FILE, ER_NET_CLIENT_DATA_RECEIVE);
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_CLEANFILEDB_DELETE_TARGET_FILE);

  success = xfile_tracker_delete_target_file (thread_p, target_vfid_str);

  exit_server (*thread_p);

  return success;
}
#endif

/*
 * stream_from_send_data () - Send one chunk of the byte stream to the server
 *   return: error code
 *   data(in): binary data buffer
 *   data_len(in): length of data in bytes
 */
int
stream_from_send_data (const char *data, int data_len)
{
#if   defined(SERVER_MODE)
  int rc = NO_ERROR;

  if (STMT_FAIL_REFUSES (NET_SERVER_STREAM_SEND_DATA))
    {
      /* the chunk never reached the session: nothing is rolled back to its savepoint from here */
      rc = stream_fold_error (er_errid ());
      stream_Is_open = false;
      stream_roll_back_given_up (false);
      return rc;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_STREAM_SEND_DATA);

  if (modification_is_refused (thread_p))
    {
      rc = ER_DB_NO_MODIFICATIONS;
    }
  else
    {
      rc = xstream_send_data (thread_p, data, data_len);
    }

  exit_server (*thread_p);

  rc = stream_fold_error (rc);
  if (rc != NO_ERROR)
    {
      /* the server drops the session on a failed chunk, so nothing is open here either */
      stream_Is_open = false;
      stream_roll_back_given_up (rc != ER_LK_UNILATERALLY_ABORTED && rc != ER_DB_NO_MODIFICATIONS);
    }

  return rc;
#else /* SA_MODE */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "stream session");
  return ER_NOT_IN_STANDALONE;
#endif /* SA_MODE */
}

/*
 * stream_from_end () - End the stream and retrieve the session's result
 *   return: error code
 *   count(out): the binding's count -- rows for COPY and LOB DML
 *   data(in), data_len(in): a last chunk to consume before ending, or none
 */
int
stream_from_end (INT64 * count, const char *data, int data_len)
{
#if   defined(SERVER_MODE)
  int rc = NO_ERROR;

  *count = 0;

  if (STMT_FAIL_REFUSES (NET_SERVER_STREAM_END))
    {
      /* the end never reached the session: nothing is rolled back to its savepoint from here */
      stream_Is_open = false;
      rc = stream_fold_error (er_errid ());
      stream_roll_back_given_up (false);
      return rc;
    }
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_STREAM_END);

  if (modification_is_refused (thread_p))
    {
      rc = ER_DB_NO_MODIFICATIONS;
    }
  else
    {
      rc = xstream_end (thread_p, data, data_len, count);
    }

  exit_server (*thread_p);

  /* the server drops the session on END whether or not it reported an error */
  stream_Is_open = false;

  rc = stream_fold_error (rc);
  if (rc != NO_ERROR)
    {
      stream_roll_back_given_up (rc != ER_LK_UNILATERALLY_ABORTED && rc != ER_DB_NO_MODIFICATIONS);
    }
  stream_Savepoint = NULL;

  return rc;
#else /* SA_MODE */
  *count = 0;
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "stream session");
  return ER_NOT_IN_STANDALONE;
#endif /* SA_MODE */
}

/*
 * stream_from_abort () - Drop the open stream session without ending it
 *   return: error code
 *
 * For the failure the server cannot see: the consumer's client half gave up
 * before it had a chunk to send -- its encoder failed, the statement it belongs
 * to unwound, the user cancelled. Sending a chunk just to make the server refuse
 * it would report the wrong error; this says so directly. What the session
 * flushed is undone back to the savepoint the statement named
 * (stream_from_set_savepoint ()), or else by the caller's rollback.
 */
int
stream_from_abort (void)
{
#if   defined(SERVER_MODE)
  int rc = NO_ERROR;

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_STREAM_ABORT);

  rc = xstream_abort (thread_p);

  exit_server (*thread_p);

  /* the session is gone either way: the server dropped it, or it was never there */
  stream_Is_open = false;

  rc = stream_fold_error (rc);
  stream_roll_back_given_up (rc != ER_LK_UNILATERALLY_ABORTED && rc != ER_DB_NO_MODIFICATIONS);

  return rc;
#else /* SA_MODE */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NOT_IN_STANDALONE, 1, "stream session");
  return ER_NOT_IN_STANDALONE;
#endif /* SA_MODE */
}

/*
 * stream_from_set_savepoint () - Name where giving the open upload up goes back to, as for a failed statement
 *   savepoint_name(in): a system savepoint the opening statement took before the open; it outlives the upload
 */
void
stream_from_set_savepoint (const char *savepoint_name)
{
#if defined (SERVER_MODE)
#if defined(SERVER_MODE)
  if (!csc_bracket_is_active ())
    {
      return;
    }
#endif /* SERVER_MODE */
  stream_Savepoint = stream_Is_open ? savepoint_name : NULL;
#endif /* SERVER_MODE */
}


/*
 * stream_from_read_open () - Open a server->client byte stream
 *   return: error code
 *   stream_kind(in): the consumer's own STREAM_KIND_* tag
 *   config(in), config_len(in): the kind's config blob, opaque here
 *   first_max(in): 0 to open only, or the bytes buf can take from a first read in the same request
 *   flags(in): STREAM_FLAG_RELEASE_AT_EOF
 *   handle(out): what READ and RELEASE name; 0 when the core released the source at eof
 *   buf(out), nread(out), reply_flags(out): the first piece, STREAM_FLAG_EOF / STREAM_FLAG_RELEASED
 *
 * The kind's authorize runs first, here, so that every client of this library
 * -- the CAS for a driver, csql, the utilities -- is checked the same way.
 */
int
stream_from_read_open (int stream_kind, const char *config, int config_len, int first_max, int flags,
		       INT64 * handle, char *buf, int *nread, int *reply_flags)
{
#if   defined(SERVER_MODE)
  int rc = NO_ERROR;
  int reply_nread = 0;

  *handle = 0;
  *nread = 0;
  *reply_flags = 0;

  rc = stream_kind_client_authorize (stream_kind, config, config_len);
  if (rc != NO_ERROR)
    {
      return rc;
    }

  if (first_max > 0 && buf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "null stream read buffer");
      return ER_STREAM_INVALID_USE;
    }

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_STREAM_READ_OPEN, stream_fold_error (er_errid ()));
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_STREAM_READ_OPEN);

  rc = xstream_read_open (thread_p, stream_kind, config, config_len, first_max, flags, buf, &reply_nread, reply_flags,
			  handle);

  exit_server (*thread_p);

  rc = stream_fold_error (rc);
  if (rc == NO_ERROR)
    {
      *nread = reply_nread;
    }
  if (*handle != 0)
    {
      if (rc == NO_ERROR)
	{
	  rc = stream_download_add (*handle);
	}
      /* a handle the caller is not told about would tie the transaction with nothing to release it */
      if (rc != NO_ERROR)
	{
	  (void) stream_from_release (*handle);
	  *handle = 0;
	  *nread = 0;
	}
    }

  return rc;
#else /* SA_MODE */
  THREAD_ENTRY *thread_p;
  int rc;

  *handle = 0;
  *nread = 0;
  *reply_flags = 0;

  rc = stream_kind_client_authorize (stream_kind, config, config_len);
  if (rc != NO_ERROR)
    {
      return rc;
    }
  if ((flags & ~STREAM_FLAG_RELEASE_AT_EOF) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "unknown stream request flags");
      return ER_STREAM_INVALID_USE;
    }

  /* SA runs the core here, as sstream_read_open () does, on the table session_end_tran_streams () purges */
  thread_p = enter_server (NET_SERVER_STREAM_READ_OPEN);
  (void) xlogtb_get_mvcc_snapshot (thread_p);
  rc = stream_download_open (thread_p, *session_sa_stream_handles (), stream_kind, config, config_len,
			     LOG_FIND_THREAD_TRAN_INDEX (thread_p), logtb_find_current_tranid (thread_p),
			     session_stream_client_id (thread_p), first_max, flags, buf, nread, reply_flags, handle);
  exit_server (*thread_p);

  return rc;
#endif /* SA_MODE */
}

/*
 * stream_from_read () - Read the next piece of an open download
 *   return: error code
 *   handle(in): what stream_from_read_open () returned
 *   buf(out), max(in): where the bytes go and how many it takes
 *   flags(in): STREAM_FLAG_RELEASE_AT_EOF
 *   nread(out), reply_flags(out): STREAM_FLAG_EOF / STREAM_FLAG_RELEASED -- on a failed read too, which
 *                                 releases the handle unless it never resolved
 */
int
stream_from_read (INT64 handle, char *buf, int max, int flags, int *nread, int *reply_flags)
{
#if   defined(SERVER_MODE)
  int rc = NO_ERROR;
  int reply_nread = 0;

  *nread = 0;
  *reply_flags = 0;

  if (max > 0 && buf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "null stream read buffer");
      return ER_STREAM_INVALID_USE;
    }

  RETURN_IF_STMT_FAIL_REFUSED (NET_SERVER_STREAM_READ, stream_fold_error (er_errid ()));
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_STREAM_READ);

  rc = xstream_read (thread_p, handle, max, flags, buf, &reply_nread, reply_flags);

  exit_server (*thread_p);

  rc = stream_fold_error (rc);
  if (*reply_flags & STREAM_FLAG_RELEASED)
    {
      stream_download_remove (handle);
    }
  if (rc == NO_ERROR)
    {
      *nread = reply_nread;
    }

  return rc;
#else /* SA_MODE */
  THREAD_ENTRY *thread_p;
  int rc;

  *nread = 0;
  *reply_flags = 0;

  if ((flags & ~STREAM_FLAG_RELEASE_AT_EOF) != 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_STREAM_INVALID_USE, 1, "unknown stream request flags");
      return ER_STREAM_INVALID_USE;
    }

  thread_p = enter_server (NET_SERVER_STREAM_READ);
  rc = stream_download_read (thread_p, *session_sa_stream_handles (), handle, LOG_FIND_THREAD_TRAN_INDEX (thread_p),
			     logtb_find_current_tranid (thread_p), max, flags, buf, nread, reply_flags);
  exit_server (*thread_p);

  return rc;
#endif /* SA_MODE */
}

/*
 * stream_from_release () - Release a download handle this client holds
 *   return: error code; a handle the server no longer has is not an error
 *   handle(in): a download handle
 */
int
stream_from_release (INT64 handle)
{
#if   defined(SERVER_MODE)
  int rc = NO_ERROR;

  stream_download_remove (handle);

  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_STREAM_RELEASE);

  rc = xstream_release (thread_p, handle);

  exit_server (*thread_p);

  return stream_fold_error (rc);
#else /* SA_MODE */
  THREAD_ENTRY *thread_p = enter_server (NET_SERVER_STREAM_RELEASE);

  /* as sstream_release (): a handle that does not resolve is released already */
  session_sa_stream_handles ()->release (thread_p, handle, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
  exit_server (*thread_p);

  return NO_ERROR;
#endif /* SA_MODE */
}

#if defined(SERVER_MODE)
#undef stream_Is_open
#undef stream_Savepoint
#undef stream_Downloads
#undef stream_Download_count
#undef stream_Download_capacity
#endif /* SERVER_MODE */
