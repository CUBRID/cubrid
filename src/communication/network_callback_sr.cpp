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

#include "network.h" /* METHOD_CALL */
#include "network_interface_sr.h" /* xs_receive_data_from_client() */
#include "object_representation.h" /* OR_ */
#include "server_support.h"	/* css_send_reply_and_data_to_client(), css_get_comm_request_id() */
#if defined (SERVER_MODE)
#include "connection_defs.h"
#include "log_impl.h"		/* logtb_is_interrupted () */
#endif

#if !defined (SERVER_MODE)
#include "query_method.hpp"
#include "method_callback.hpp"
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
  if (thread_p == NULL || thread_p->conn_entry == NULL)
    {
      return ER_FAILED;
    }

  return xs_channel_send (thread_p->conn_entry, css_get_comm_request_id (thread_p), mem);
}

int xs_channel_send (css_conn_entry *conn, unsigned int rid, const cubmem::extensible_block &mem)
{
  OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
  char *reply = OR_ALIGNED_BUF_START (a_reply);

  /* pack headers */
  char *ptr = or_pack_int (reply, (int) METHOD_CALL);
  ptr = or_pack_int (ptr, (int) mem.get_size ());

#if !defined(NDEBUG)
  /* suppress valgrind UMW error */
  memset (ptr, 0, OR_ALIGNED_BUF_SIZE (a_reply) - (ptr - reply));
#endif

  /* send */
  return css_send_reply_and_data_to_client_direct (conn, rid, reply, OR_ALIGNED_BUF_SIZE (a_reply),
	 (char *) mem.get_read_ptr (), (int) mem.get_size ());
}

/*
 * xs_channel_send_and_receive () - xs_callback_send_and_receive () through a callback channel: the connection and
 *   the request of a helper, not the ones of thread_p
 */
int xs_channel_send_and_receive (cubthread::entry *thread_p, css_conn_entry *conn, unsigned int rid,
				 const xs_callback_func &func, const cubmem::extensible_block &mem)
{
  cubmem::block buffer (0, nullptr);
  bool continue_checking = true;
  int error;

  conn->begin_method_callback ();
  error = xs_channel_send (conn, rid, mem);
  if (error == NO_ERROR)
    {
      if (css_receive_data_from_client (conn, rid, &buffer.ptr, (int *) &buffer.dim) != 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_DATA_RECEIVE, 0);
	  error = ER_FAILED;
	}
      else if (logtb_is_interrupted (thread_p, false, &continue_checking) || buffer.ptr == NULL)
	{
	  /* no reply also when the wait was interrupted just as the reply came: the wait gives it up, and another
	   * thread of the transaction (its leader, the other workers) may have cleared the interrupt meanwhile */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	  error = ER_FAILED;
	}
      else if (er_errid () != NO_ERROR)
	{
	  error = er_errid ();
	}
      else
	{
	  error = func (buffer);
	}
    }
  conn->end_method_callback ();

  if (buffer.ptr != NULL)
    {
      conn->release_packet (buffer.ptr);
    }
  return error;
}

int xs_callback_receive (cubthread::entry *thread_p, const xs_callback_func &func)
{
  cubmem::block buffer (0, nullptr);

  int error = xs_receive_data_from_client (thread_p, &buffer.ptr, (int *) &buffer.dim);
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
