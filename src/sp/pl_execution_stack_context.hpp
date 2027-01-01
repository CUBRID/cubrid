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
 * pl_execution_stack_context.hpp: managing subprograms of a server task
 */

#ifndef _PL_EXECUTION_STACK_HPP_
#define _PL_EXECUTION_STACK_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include <cassert>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <vector>

#include "dbtype_def.h"
#include "error_manager.h"
#include "query_list.h"
#include "query_executor.h"
#include "mem_block.hpp"
#include "scope_exit.hpp"
#include "memory_alloc.h"
#include "packer.hpp"

#if defined (SERVER_MODE)
#include "thread_manager.hpp"
#endif

#include "network_callback_sr.hpp"
#include "method_struct_invoke.hpp"
#include "pl_connection.hpp"

// thread_entry.hpp
namespace cubthread
{
  class entry;
}

using PL_STACK_ID = uint64_t;

namespace cubpl
{
  class session;
  class query_cursor;

  class execution_stack
  {
    protected:
      cubmem::heap_id m_heap_id;
      PL_STACK_ID m_id;
      TRANID m_tid;

      cubthread::entry *m_thread_p;
      session *m_session;

      /* resources */
      connection_view m_connection;

      pl_uset <int> m_stack_handler_id;
      pl_uset <std::uint64_t> m_stack_cursor_id;
      pl_map <std::uint64_t, int> m_stack_cursor_map;
      pl_umap <int, pl_vec<std::uint64_t>> m_handler_cursors; // <handler ID -> query IDs>

      /* error */
      pl_str m_error_message;

      bool m_is_running;

      /* A PARALLEL_ENABLE declaration forbids server-side SQL in both serial and parallel
       * execution. The parallel checkers admit only declared SPs to worker execution. */
      bool m_is_parallel_enabled_sp;
      /* Decided once, at construction: the px marker is owned by the parallel task that set it,
       * and code that runs after the SP returns must reach the same verdict as code that ran
       * before it. */
      bool m_is_px_worker;
      bool m_is_registered;

      int reject_client_callback (bool reply_to_java);

      int interrupt_handler ();

    public:
      execution_stack () = delete; // Not DefaultConstructible
      execution_stack (cubmem::heap_id heap_id, cubthread::entry *thread_p, session *sess);

      execution_stack (execution_stack &&other) = delete; // Not MoveConstructible
      execution_stack (const execution_stack &copy) = delete; // Not CopyConstructible

      /* ends the statement whose CALL deadline or query deadline passed or whose session is interrupted,
       * before serving a request of the PL server */
      int check_interrupt ();
      /* ends the call when a statement inside it was ended for the work memory limit, before the routine hears of it */
      int check_memory_limit ();

      execution_stack &operator= (execution_stack &&other) = delete; // Not MoveAssignable
      execution_stack &operator= (const execution_stack &copy) = delete; // Not CopyAssignable

      ~execution_stack ();

      /* getters */
      cubmem::heap_id get_heap_id () const noexcept
      {
	return m_heap_id;
      }
      PL_STACK_ID get_id () const;
      TRANID get_tran_id ();

      /* session and thread */
      cubthread::entry *get_thread_entry () const;

      /* connection */
      connection_view &get_connection ();
      pl_queue<cubmem::block> &get_data_queue ();

      /* resource management */
      int add_cursor (int handler_id, QUERY_ID query_id, bool oid_included);
      void remove_cursor (QUERY_ID query_id);
      query_cursor *get_cursor (QUERY_ID query_id);
      void promote_to_session_cursor (QUERY_ID query_id);
      void destory_all_cursors (session *sess);

      /* query handler */
      void add_query_handler (int handler_id);
      void remove_query_handler (int handler_id);
      int reset_query_handlers ();
      int release_query_handlers (const pl_vec<int> &handler_ids);

      const pl_uset <int> *get_stack_query_handler () const;
      const pl_uset <std::uint64_t> *get_stack_cursor () const;

      // runtime (temporary)
      pl_queue<cubmem::block> m_data_queue;

      cubmethod::header m_client_header; // header sending to cubridcs
      cubmethod::header m_java_header; // header sending to cub_javasp

      /* the user whose rights CAS runs this stack's callbacks with; empty runs them as the user of its request */
      pl_str m_client_auth;
      bool m_transaction_control;

      bool is_px_worker_stack () const
      {
	return m_is_px_worker;
      }

      /* One predicate, enforced at both ends: the server refuses the callback, and the PL server
       * is told up front so it refuses jdbc:default:connection before a Connection object is
       * created (that object is cached per session, so concurrent px workers would share one). */
      bool is_server_side_sql_forbidden () const
      {
	/* the parallel checkers keep an SP not declared PARALLEL_ENABLE out of px workers. One that
	 * gets there anyway is refused as well: CAS answers only the request id of its own thread,
	 * which a px worker does not have, so the query would wait forever holding its locks
	 * (CBRD-27596). */
	assert (m_is_parallel_enabled_sp || !m_is_px_worker);
	return m_is_parallel_enabled_sp || m_is_px_worker;
      }

      void set_parallel_enabled_sp (bool is_parallel_enabled)
      {
	m_is_parallel_enabled_sp = is_parallel_enabled;
      }

      void mark_registered () noexcept
      {
	m_is_registered = true;
      }

      /* The two entry points below are the single chokepoint for everything this stack sends to
       * CAS; guarding them covers today's callbacks and any added later, with no way around. */

      /* METHOD_REQUEST_END is the only message sent without waiting for CAS. A callback always waits for an answer
       * and carries the rights the routine runs with (m_client_auth): one sent one-way on every call would fill the
       * connection's send queue, which xs_callback_note_one_way () asserts against. */
      int send_request_end (pl_vec<int> &handlers)
      {
	assert (m_client_header.command == METHOD_REQUEST_END);
	if (is_server_side_sql_forbidden ())
	  {
	    assert (false);
	    return reject_client_callback (false);
	  }

	return xs_callback_send_no_receive (m_thread_p, m_client_header, handlers);
      }

      template <typename ... Args>
      int send_data_to_client_recv (const xs_callback_func &func, Args &&... args)
      {
	if (is_server_side_sql_forbidden ())
	  {
	    assert (false);
	    return reject_client_callback (true);
	  }

	assert (m_client_header.command == METHOD_REQUEST_CALLBACK);
	return xs_callback_send_and_receive (m_thread_p, func, m_client_header, m_client_auth,
					     std::forward<Args> (args)...);
      }

      template <typename ... Args>
      int send_data_to_java (Args &&... args)
      {
	connection_view &conn = get_connection();
	if (!conn)
	  {
	    if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	      {
		return ER_OUT_OF_VIRTUAL_MEMORY;
	      }
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_CANNOT_CONNECT_PL_SERVER, 1, "connection pool");
	    return ER_SP_CANNOT_CONNECT_PL_SERVER; // Handle the case where connection is unavailable
	  }

	int error = check_memory_limit ();
	if (error != NO_ERROR)
	  {
	    return error;
	  }

	return conn->send_buffer_args (m_java_header, std::forward<Args> (args)...);
      }

      /* Sends a block of pack_data_block () and frees it, also when it is refused: with the header it is packed once more,
       * which takes as much memory again and throws without it. */
      int
      send_block_to_java (cubmem::block &&blk)
      {
	auto free_blk = make_scope_exit ([&blk] ()
	{
	  cubmem::PL_SERVER_BLOCK_ALLOCATOR.m_dealloc_f (blk);
	});
	return send_data_to_java (blk);
      }

      int
      read_data_from_java (cubmem::block &b)
      {
	connection_view &conn = get_connection();
	if (!conn)
	  {
	    if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	      {
		return ER_OUT_OF_VIRTUAL_MEMORY;
	      }
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_CANNOT_CONNECT_PL_SERVER, 1, "connection pool");
	    return ER_SP_CANNOT_CONNECT_PL_SERVER; // Handle the case where connection is unavailable
	  }

	pl_callback_func interrupt_func = [this]()
	{
	  return interrupt_handler ();
	};

#if defined (SERVER_MODE)
	void *holder;
	thread_slot_remote_wait_begin (m_thread_p, holder);
	/* receive_buffer () throws when it gets no memory */
	auto end_wait = make_scope_exit ([this, &holder] ()
	{
	  thread_slot_remote_wait_end (m_thread_p, holder);
	});
#endif

	return conn->receive_buffer (b, &interrupt_func, 500);
      }

      void
      set_cs_command (int command)
      {
	m_client_header.command = command;
      }

      void
      set_java_command (int command)
      {
	m_java_header.command = command;
      }

      pl_str m_error_msg { pl_heap_id () };
      void set_error_message (pl_str error_msg)
      {
	m_error_message = error_msg;
      }

      /* no copy: a large message could be refused, and the callers are C code (see cubpl::executor::execute ()) */
      const pl_str &get_error_message ()
      {
	if (m_error_message.empty () && er_errid () != NO_ERROR)
	  {
	    m_error_message = er_msg ();
	  }
	return m_error_message;
      }

      void read_payload_block (cubpacking::unpacker &unpacker);
  };
}

using PL_EXECUTION_STACK = cubpl::execution_stack;

#endif //_PL_EXECUTION_STACK_HPP_
