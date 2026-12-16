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
 * client_session_context.cpp - see client_session_context.hpp
 */

#if defined (SERVER_MODE)

#include "client_session_context.hpp"

#include "parser.h"		// pt_free_label_table
#include "authenticate.h"	// au_final
#include "db_query.h"		// db_final_client_query_result
#include "fault_injection.h"	// UNIT_TEST_STEP
#include "method_callback.hpp"	// cubmethod::callback_handler
#include "network_interface_cl.h"	// stream_from_final
#include "storage_common.h"	// DB_PAGESIZE
#include "utility.h"		// util_server_stdout
#include "customheaps.h"	// hl_lea_heap_footprint

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <cstring>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* client/server boundary flag (network_interface_sr.cpp) */
extern thread_local unsigned int db_on_server;

/* the builtin methods' runtime arguments of the session (query_method.cpp) */
extern void method_runtime_args_session_final (void);
extern void histogram_bind_session_final (void);

static thread_local client_session_context *tl_Csc_active = NULL;

static void csc_teardown (client_session_context *ctx);

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* the contexts that exist, for a unit test to see a delete */
static std::atomic<int> csc_Live_count { 0 };
#endif

client_session_context::client_session_context ()
{
#if defined (CUBRID_UNIT_TEST_ENABLED)
  csc_Live_count++;
#endif
  /* the CS build's static initializer of the credential; boot_client_common
   * fills it at registration */
  memset (&boot_server_credential, 0, sizeof (boot_server_credential));
  boot_server_credential.process_id = -1;
  OID_SET_NULL (&boot_server_credential.root_class_oid);
  HFID_SET_NULL (&boot_server_credential.root_class_hfid);
  boot_server_credential.page_size = -1;
  boot_server_credential.log_page_size = -1;
  boot_server_credential.ha_server_state = HA_SERVER_STATE_NA;
  memset (boot_server_credential.server_session_key, 0xFF, SERVER_SESSION_KEY_SIZE);
  boot_server_credential.db_charset = INTL_CODESET_NONE;
}

client_session_context::~client_session_context ()
{
#if defined (CUBRID_UNIT_TEST_ENABLED)
  csc_Live_count--;
#endif
  for (int i = 0; i < FIRST_PAGE_SLOTS; i++)
    {
      if (!first_page_slot_busy[i])
	{
	  free (first_page_slot[i]);
	}
    }
}

char *
csc_first_page_acquire (void)
{
  client_session_context *ctx = tl_Csc_active;

  if (ctx == NULL)
    {
      return NULL;
    }
  for (int i = 0; i < client_session_context::FIRST_PAGE_SLOTS; i++)
    {
      if (!ctx->first_page_slot_busy[i])
	{
	  if (ctx->first_page_slot[i] == NULL)
	    {
	      ctx->first_page_slot[i] = (char *) malloc (DB_PAGESIZE);
	      if (ctx->first_page_slot[i] == NULL)
		{
		  return NULL;
		}
	    }
	  ctx->first_page_slot_busy[i] = true;
	  return ctx->first_page_slot[i];
	}
    }
  return NULL;
}

/*
 * csc_first_page_release () - Take a first page back from the cursor that frees it
 *   return: false when the caller has to free it
 *
 * Note: a busy buffer freed outside its session's bracket stays busy; when malloc hands its address out again, it is
 *       to another first page of DB_PAGESIZE (the only blocks that come here), which this takes as the buffer.
 */
bool
csc_first_page_release (void *page)
{
  client_session_context *ctx = tl_Csc_active;

  if (ctx == NULL)
    {
      return false;
    }
  for (int i = 0; i < client_session_context::FIRST_PAGE_SLOTS; i++)
    {
      if (ctx->first_page_slot[i] == page && ctx->first_page_slot_busy[i])
	{
	  ctx->first_page_slot_busy[i] = false;
	  return true;
	}
    }
  return false;
}

void
csc_activate (client_session_context *ctx)
{
  assert (ctx != NULL);
  if (tl_Csc_active != NULL)
    {
      /* a nested bracket would self-deadlock on the non-recursive mutex in a
       * release build; fail fast instead */
      assert (false);
      abort ();
    }
  ctx->bracket_mutex.lock ();
  tl_Csc_active = ctx;
}

void
csc_deactivate (void)
{
  client_session_context *ctx = tl_Csc_active;

  assert (ctx != NULL);
  /* read while the bracket still holds the context: once unlocked, a thread
   * retiring it may delete it */
  const bool orphaned = ctx->orphaned;
  if (orphaned)
    {
      csc_teardown (ctx);
    }
  tl_Csc_active = NULL;
  UNIT_TEST_STEP ("csc.deact");
  ctx->bracket_mutex.unlock ();
  UNIT_TEST_STEP ("csc.unlocked");
  if (orphaned)
    {
      /* the session is gone, so no other thread can reach this context */
      delete ctx;
    }
}

client_session_context *
csc_current (void)
{
  assert (tl_Csc_active != NULL);
  return tl_Csc_active;
}

/* the session memory: the workspace heap, the parser blocks and the request buffer of the context */
size_t
csc_memory_bytes (const client_session_context *ctx)
{
  const HL_HEAPID heap_id = ctx->ws.heap_id;

  return ((heap_id != 0 ? hl_lea_heap_footprint (heap_id) : 0) + ctx->parser_block_bytes
	  + (ctx->net_buf_alloc_size != nullptr ? (size_t) *ctx->net_buf_alloc_size : 0));
}

bool
csc_bracket_is_active (void)
{
  return tl_Csc_active != NULL;
}

int
csc_er_stack_floor (void)
{
  return tl_Csc_active != NULL ? tl_Csc_active->er_dispatch_floor : 0;
}

bool
csc_in_method_dispatch (void)
{
  return tl_Csc_active != NULL && tl_Csc_active->tm.libcas_depth > 0;
}

bool
csc_has_method_callback_state (void)
{
  return tl_Csc_active != NULL && tl_Csc_active->method_callback_handler != nullptr
	 && tl_Csc_active->method_callback_handler->has_retained_resources ();
}

ws_context *
csc_ws (void)
{
  return &csc_current ()->ws;
}

tm_context *
csc_tm (void)
{
  return &csc_current ()->tm;
}

sm_context *
csc_sm (void)
{
  return &csc_current ()->sm;
}

tr_context *
csc_tr (void)
{
  return &csc_current ()->tr;
}

obt_context *
csc_obt (void)
{
  return &csc_current ()->obt;
}

db_cl_context *
csc_db (void)
{
  return &csc_current ()->db;
}

int *
csc_db_connect_status (void)
{
  /* a server thread outside any bracket sees the server's own status */
  static int server_connect_status = DB_CONNECTION_STATUS_NOT_CONNECTED;

  return tl_Csc_active != NULL ? &tl_Csc_active->db.connect_status : &server_connect_status;
}

PAGEID *
csc_next_tempid (void)
{
  return &csc_current ()->ws.next_tempid;
}

FILE **
csc_render_stdout_slot (void)
{
  return &csc_current ()->render_stdout;
}

FILE **
csc_render_stderr_slot (void)
{
  return &csc_current ()->render_stderr;
}

FILE **
csc_sql_log2_stdout_slot (void)
{
  return &csc_current ()->sql_log2_stdout;
}

extern void csql_capture_mark_flush (void);	/* cas_csql.cpp */

int
csc_render_fflush (FILE *fp)
{
  int rc = fflush (fp);
  if (fp != NULL && fp == csc_render_stdout ())
    {
      csql_capture_mark_flush ();
    }
  return rc;
}

/* no assert: message sites run on pure server threads too */
FILE *
csc_render_stdout (void)
{
  if (tl_Csc_active != NULL && tl_Csc_active->render_stdout != NULL)
    {
      return tl_Csc_active->render_stdout;
    }
  if (tl_Csc_active != NULL && tl_Csc_active->sql_log2_stdout != NULL)
    {
      return tl_Csc_active->sql_log2_stdout;
    }
  return util_server_stdout () != NULL ? util_server_stdout () : stdout;
}

FILE *
csc_render_stderr (void)
{
  if (tl_Csc_active != NULL && tl_Csc_active->render_stderr != NULL)
    {
      return tl_Csc_active->render_stderr;
    }
  return util_server_stderr ();
}

/* per-session teardown; the calling thread's bracket holds ctx */
static void
csc_teardown (client_session_context *ctx)
{
  assert (tl_Csc_active == ctx);

  /* client-half work: allocation routing must resolve to the session
   * workspace even when a server thread (session expiry) drives it */
  unsigned int save_on_server = db_on_server;
  db_on_server = 0;

  if (ctx->label_table != NULL)
    {
      pt_free_label_table ();
    }
  free_and_init (ctx->plan_dump_filename);
  free_and_init (ctx->obj_method_error_msg);
  free_and_init (ctx->db.execution_plan);
  stream_from_final ();

  if (ctx->ws.mop_table != NULL)
    {
      /* the session's client state, in the order the modules that refer to the workspace's MOPs need:
       * the modules that refer to the workspace's MOPs go before ws_final frees them */
      tran_free_savepoint_list ();
      tr_final ();
      au_final ();
      sm_final ();
      /* before the query results (a query handle ends its own) and ws_final (its host variables and the runtime
       * arguments are workspace values) */
      method_callback_session_final ();
      method_runtime_args_session_final ();
      histogram_bind_session_final ();
      db_final_client_query_result ();
      db_prepared_tree_free_all ();

      /* the MOP table, classname cache, resident classes and the session's
       * lea heap; the process-shared areas stay */
      ws_final ();
      UNIT_TEST_STEP ("dc.ws.final");
      /* after ws_final (): the workspace's classes point at these domains, and the domains at its MOPs */
      tp_free_sub_client_domains ();
      UNIT_TEST_STEP ("dc.lists.freed");
    }
  else if (ctx->ws.heap_id != 0)
    {
      /* boot failed between heap creation and table build */
      db_destroy_workspace_heap ();
    }

  db_on_server = save_on_server;
}

void
csc_retire_and_delete (client_session_context *ctx)
{
  assert (ctx != NULL);

  if (tl_Csc_active == ctx)
    {
      /* the session ended from inside this context (db_end_session): its
       * caller still works on it, and re-activating would self-deadlock */
      ctx->orphaned = true;
      return;
    }

  UNIT_TEST_STEP ("csc.retire");
  csc_activate (ctx);
  UNIT_TEST_STEP ("csc.retire.active");
  csc_teardown (ctx);
  tl_Csc_active = NULL;
  ctx->bracket_mutex.unlock ();
  UNIT_TEST_STEP ("csc.retire.torn");
  delete ctx;
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* a unit test reads a context's bracket state: the context of the calling thread's bracket, whether a thread holds
 * the bracket of ctx (not to be asked by the holder itself), and the orphan mark (stable while the asking test has
 * every thread that can write it parked) */
client_session_context *
bridge_csc_active (void)
{
  return tl_Csc_active;
}

bool
bridge_csc_bracket_is_held (client_session_context *ctx)
{
  if (ctx->bracket_mutex.try_lock ())
    {
      ctx->bracket_mutex.unlock ();
      return false;
    }
  return true;
}

bool
bridge_csc_is_orphaned (client_session_context *ctx)
{
  return ctx->orphaned;
}

int
bridge_csc_live_count (void)
{
  return csc_Live_count.load ();
}
#endif /* CUBRID_UNIT_TEST_ENABLED */

#endif /* SERVER_MODE */
