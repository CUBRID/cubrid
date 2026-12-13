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
#include <unordered_set>
#include <map>

#include "dbtype_def.h"
#include "error_manager.h"
#include "query_list.h"
#include "query_executor.h"
#include "mem_block.hpp"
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
  struct callback_channel;

  class execution_stack
  {
    protected:
      PL_STACK_ID m_id;
      TRANID m_tid;

      cubthread::entry *m_thread_p;
      session *m_session;
      const void *m_chain;	/* the connection whose call this is: one chain of nested calls (session::m_exec_stack) */

      /* resources */
      connection_view m_connection;

      std::unordered_set <int> m_stack_handler_id;
      std::unordered_set <std::uint64_t> m_stack_cursor_id;
      std::map <std::uint64_t, int> m_stack_cursor_map;

      /* error */
      std::string m_error_message;

      bool m_is_running;

      /* A PARALLEL_ENABLE declaration forbids server-side SQL in both serial and parallel
       * execution. The parallel checkers admit only declared SPs to worker execution. */
      bool m_is_parallel_enabled_sp;
      /* Decided once, at construction: the px marker is owned by the parallel task that set it,
       * and code that runs after the SP returns must reach the same verdict as code that ran
       * before it. */
      bool m_is_px_worker;
      /* The helper connection of the session that a stack of a px worker sends its callbacks through, from its first
       * callback on; nullptr for none. It is the one of the worker (claim_channel ()), which keeps it over the
       * procedures it calls. A procedure that sends no callback uses none. */
      callback_channel *m_channel;
      /* the execution rights to change to when the channel is taken (defer_exec_rights ()); nullptr for none */
      const char *m_deferred_auth;

      int reject_client_callback (bool reply_to_java);
#if defined (SERVER_MODE)
      bool claim_channel ();
      int send_through_channel (const cubmem::extensible_block &mem);
      int send_through_channel (const xs_callback_func &func, const cubmem::extensible_block &mem);
#endif

      int interrupt_handler ();

    public:
      execution_stack () = delete; // Not DefaultConstructible
      execution_stack (cubthread::entry *thread_p, session *sess);

      execution_stack (execution_stack &&other) = delete; // Not MoveConstructible
      execution_stack (const execution_stack &copy) = delete; // Not CopyConstructible

      /* ends the statement whose CALL deadline passed or whose session is interrupted,
       * before serving a request of the PL server */
      int check_interrupt ();

      execution_stack &operator= (execution_stack &&other) = delete; // Not MoveAssignable
      execution_stack &operator= (const execution_stack &copy) = delete; // Not CopyAssignable

      ~execution_stack ();

#if defined (SERVER_MODE)
      bool defer_exec_rights (const char *auth_name);
#endif

      /* getters */
      PL_STACK_ID get_id () const;
      TRANID get_tran_id ();

      /* session and thread */
      cubthread::entry *get_thread_entry () const;
      const void *get_chain () const
      {
	return m_chain;
      }

      /* connection */
      connection_view &get_connection ();
      std::queue<cubmem::block> &get_data_queue ();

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

      const std::unordered_set <int> *get_stack_query_handler () const;
      const std::unordered_set <std::uint64_t> *get_stack_cursor () const;

      // runtime (temporary)
      std::queue<cubmem::block> m_data_queue;

      cubmethod::header m_client_header; // header sending to cubridcs
      cubmethod::header m_java_header; // header sending to cub_javasp
      bool m_transaction_control;

      bool is_px_worker_stack () const
      {
	return m_is_px_worker;
      }

      /* One predicate, enforced at both ends: the server refuses the callback, and the PL server
       * is told up front so it refuses jdbc:default:connection before a Connection object is
       * created. */
      bool is_server_side_sql_forbidden () const
      {
	/* CAS answers only the request id of its own thread, which a px worker does not have, so a callback of a px
	 * worker would wait forever (CBRD-27596). An SP not declared PARALLEL_ENABLE gets to a px worker only in a
	 * scan that set helper connections aside for its workers (ACCESS_SPEC_FLAG_PARALLEL_NEEDS_HELPER); its
	 * callbacks go to one of them (claim_channel ()), and are refused if there is none. */
	return m_is_parallel_enabled_sp;
      }

      void set_parallel_enabled_sp (bool is_parallel_enabled)
      {
	m_is_parallel_enabled_sp = is_parallel_enabled;
      }

      /* The two entry points below are the single chokepoint for everything this stack sends to
       * CAS; guarding them covers today's callbacks and any added later, with no way around. */

      template <typename ... Args>
      int send_data_to_client_no_reply (Args &&... args)
      {
	if (is_server_side_sql_forbidden ())
	  {
	    assert (false);
	    return reject_client_callback (false);
	  }

#if defined (SERVER_MODE)
	if (m_is_px_worker)
	  {
	    if (m_channel == nullptr && !claim_channel ())
	      {
		return reject_client_callback (false);
	      }
	    return send_through_channel (pack_data (m_client_header, std::forward<Args> (args)...));
	  }
#endif
	return xs_callback_send_no_receive (m_thread_p, m_client_header, std::forward<Args> (args)...);
      }

      template <typename ... Args>
      int send_data_to_client_recv (const xs_callback_func &func, Args &&... args)
      {
	if (is_server_side_sql_forbidden ())
	  {
	    assert (false);
	    return reject_client_callback (true);
	  }

#if defined (SERVER_MODE)
	if (m_is_px_worker)
	  {
	    if (m_channel == nullptr && !claim_channel ())
	      {
		return reject_client_callback (true);
	      }
	    return send_through_channel (func, pack_data (m_client_header, std::forward<Args> (args)...));
	  }
#endif
	return xs_callback_send_and_receive (m_thread_p, func, m_client_header, std::forward<Args> (args)...);
      }

      template <typename ... Args>
      int send_data_to_java (Args &&... args)
      {
	connection_view &conn = get_connection();
	if (!conn)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_CANNOT_CONNECT_PL_SERVER, 1, "connection pool");
	    return ER_SP_CANNOT_CONNECT_PL_SERVER; // Handle the case where connection is unavailable
	  }

	return conn->send_buffer_args (m_java_header, std::forward<Args> (args)...);
      }

      int
      read_data_from_java (cubmem::block &b)
      {
	connection_view &conn = get_connection();
	if (!conn)
	  {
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
#endif

	int error = conn->receive_buffer (b, &interrupt_func, 500);

#if defined (SERVER_MODE)
	thread_slot_remote_wait_end (m_thread_p, holder);
#endif

	return error;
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

      std::string m_error_msg;
      void set_error_message (std::string error_msg)
      {
	m_error_message = error_msg;
      }

      std::string get_error_message ()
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
