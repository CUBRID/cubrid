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

#include "network_callback_sr.hpp"

#include "error_manager.h" /* er_errid() */
#include "network.h" /* METHOD_CALL */
#include "network_interface_sr.h" /* xs_receive_data_from_client() */
#include "object_representation.h" /* OR_ */
#include "server_support.h"	/* css_send_reply_and_data_to_client(), css_get_comm_request_id() */

#include "query_method.hpp"
#include "method_callback.hpp"

#if defined (SERVER_MODE)
#include "client_session_context.hpp"
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined (SERVER_MODE)
void
xs_callback_begin_wait (cubthread::entry *thread_p)
{
  if (thread_p != NULL && thread_p->conn_entry != NULL)
    {
      thread_p->conn_entry->begin_method_callback ();
    }
}

void
xs_callback_end_wait (cubthread::entry *thread_p)
{
  if (thread_p != NULL && thread_p->conn_entry != NULL)
    {
      thread_p->conn_entry->end_method_callback ();
    }
}

int xs_callback_send (cubthread::entry *thread_p, const cubmem::extensible_block &mem)
{
  /* a folded session: the client half is this very thread's (its bracket is thread-local), so the callback
   * ends here, the SA shape; a thread without a bracket serves a CAS over the wire */
  if (csc_bracket_is_active ())
    {
      packing_unpacker unpacker (mem.get_read_ptr (), mem.get_size ());
      int error = method_dispatch (unpacker);
      if (error != NO_ERROR && er_errid () != NO_ERROR)
	{
	  /* CS sent er_errid (), not the dispatch status, back in METHOD_ERROR (network_cl.c); the invoke loop
	   * passes ER_SM_INVALID_METHOD_ENV through by that id */
	  error = er_errid ();
	}
      return error;
    }

  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  /* pack headers */
  char *ptr = or_pack_int (reply, (int) METHOD_CALL);
  ptr = or_pack_int (ptr, (int) mem.get_size ());

#if !defined(NDEBUG)
  /* suppress valgrind UMW error */
  memset (ptr, 0, OR_ALIGNED_BUF_SIZE (a_reply) - (ptr - reply));
#endif

  if (thread_p == NULL || thread_p->conn_entry == NULL)
    {
      return ER_FAILED;
    }

  /* send */
  unsigned int rid = css_get_comm_request_id (thread_p);
  return css_send_reply_and_data_to_client_direct (thread_p->conn_entry, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
	 (char *) mem.get_read_ptr (), (int) mem.get_size ());
}

/* The client reads callbacks in order, so its answer to one means it has read every callback sent before. A routine
 * sends METHOD_REQUEST_END only after an answered callback, and a METHOD_REQUEST_INVOKE that waits for an answer
 * follows METHOD_REQUEST_ARG_PREPARE, so at most two go unanswered while the client answers. More means a one-way
 * callback that repeats on its own, which fills the connection's send queue as the rights change around every call
 * once did (CBRD-28782): let it wait for an answer, or carry its content on a callback that does. */
static const int XS_CALLBACK_MAX_UNANSWERED = 2;

void
xs_callback_note_one_way (cubthread::entry *thread_p)
{
  int unanswered;

  /* a folded session's callback ends in its own call (xs_callback_send): none waits for an answer */
  if (thread_p == NULL || thread_p->conn_entry == NULL || csc_bracket_is_active ())
    {
      return;
    }

  unanswered = __atomic_add_fetch (&thread_p->conn_entry->unanswered_callbacks, 1, __ATOMIC_RELAXED);
  assert (unanswered <= XS_CALLBACK_MAX_UNANSWERED);
}

int xs_callback_receive (cubthread::entry *thread_p, const xs_callback_func &func)
{
  if (csc_bracket_is_active ())
    {
      /* the in-process dispatch above queued its response on the session's handler */
      std::queue <cubmem::extensible_block> &queue = cubmethod::get_callback_handler ()->get_data_queue ();

      assert (!queue.empty ());

      cubmem::extensible_block &blk = queue.front ();
      cubmem::block in_proc_buffer (blk.get_size (), blk.get_ptr ());
      int in_proc_error = func (in_proc_buffer);

      queue.pop ();
      return in_proc_error;
    }

  cubmem::block buffer (0, nullptr);

  int error = xs_receive_data_from_client (thread_p, &buffer.ptr, (int *) &buffer.dim);
  /* A failed receive resets the count too: either an interrupt came after the answer, or the client is gone and will
   * answer nothing. Nested routines then end one at a time, each sending METHOD_REQUEST_END after its own receive. */
  if (thread_p != NULL && thread_p->conn_entry != NULL)
    {
      __atomic_store_n (&thread_p->conn_entry->unanswered_callbacks, 0, __ATOMIC_RELAXED);
    }
  if (error == NO_ERROR && er_errid () == NO_ERROR)
    {
      error = func (buffer);
    }
  else
    {
      if (error == NO_ERROR)
	{
	  error = er_errid (); // ER_SP_TOO_MANY_NESTED_CALL, ER_INTERRUPTED... (interrupt reasons)
	}
    }

  if (buffer.ptr != NULL)
    {
      thread_p->release_packet (buffer.ptr);
    }
  return error;
}
#else
/* SA_MODE runs the callback in this process, so nothing waits in a send queue */
void
xs_callback_note_one_way (cubthread::entry *thread_p)
{
  (void) thread_p;
}

void
xs_callback_begin_wait (cubthread::entry *thread_p)
{
  (void) thread_p;
}

void
xs_callback_end_wait (cubthread::entry *thread_p)
{
  (void) thread_p;
}

static std::queue <cubmem::extensible_block> &
xs_get_data_queue_from_cl ()
{
  return cubmethod::get_callback_handler()->get_data_queue ();
}

int xs_callback_send (cubthread::entry *thread_p, const cubmem::extensible_block &ext_blk)
{
  packing_unpacker unpacker (ext_blk.get_read_ptr (), ext_blk.get_size ());
  return method_dispatch (unpacker);
}

int xs_callback_receive (cubthread::entry *thread_p, const xs_callback_func &func)
{
  std::queue <cubmem::extensible_block> &queue = xs_get_data_queue_from_cl ();

  assert (!queue.empty());

  cubmem::extensible_block &blk = queue.front ();
  cubmem::block buffer (blk.get_size(), blk.get_ptr());
  int error = func (buffer);

  queue.pop ();
  return error;
}
#endif
