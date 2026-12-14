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

#include "pl_execution_stack_context.hpp"

#include "session.h"
#include "pl_sr.h"
#include "pl_comm.h"
#include "pl_connection.hpp"
#include "pl_query_cursor.hpp"

#include "log_impl.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"	/* thread_get_thread_entry_info () */

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"
namespace cubpl
{
  execution_stack::execution_stack (cubthread::entry *thread_p, session *sess)
    : m_id ((std::uint64_t) this)
    , m_thread_p (thread_p)
    , m_session (sess)
    , m_chain (thread_p != nullptr ? thread_p->conn_entry : nullptr)
    , m_connection {nullptr}
    , m_client_header (-1,  METHOD_REQUEST_CALLBACK /* default */)
    , m_java_header (-1,  SP_CODE_INTERNAL_JDBC /* default */)
  {
    m_tid = logtb_find_current_tranid (thread_p);
    m_is_running = false;
    m_is_parallel_enabled_sp = false;
    /* m_px_orig_thread_entry points at the query's leader thread; the leader sets it to itself
     * while it runs a job inline, so "set and not me" is exactly "I am a px worker". */
    m_is_px_worker = (thread_p != nullptr && thread_p->m_px_orig_thread_entry != nullptr
		      && thread_p->m_px_orig_thread_entry != thread_p);
    m_client_header.id = sess->get_id ();
    m_java_header.id = sess->get_id ();

    m_channel = nullptr;
    m_deferred_auth = nullptr;
  }

#if defined (SERVER_MODE)
  /*
   * execution_stack::defer_exec_rights () - leave the change of the execution rights to the time the stack takes
   *   its channel
   *   return: true if the change is left (the caller does not send it)
   *   auth_name (in): the rights to change to, or NULL to restore them
   *
   * Note: the rights are changed in the client that answers the callbacks, which a stack of a px worker has only
   *   from its first callback on. A procedure that sends none changes no rights and takes no channel.
   */
  bool
  execution_stack::defer_exec_rights (const char *auth_name)
  {
    if (!m_is_px_worker || m_channel != nullptr)
      {
	return false;
      }
    m_deferred_auth = auth_name;
    return true;
  }

  /* The helper connection a px worker has taken, and the session it is of. The worker takes one at the first
   * callback of a stored procedure it calls and keeps it over its later calls, to the end of its task
   * (release_worker_channel ()): the scan set one aside for each of its workers
   * (session::reserve_callback_channels ()). */
  struct worker_channel
  {
    session *sess;
    callback_channel *channel;
  };
  static thread_local worker_channel tl_worker_channel = { nullptr, nullptr };

  /* a stack of a px worker takes the helper connection of its worker at its first callback, and changes the execution
   * rights there. Out of session::m_mutex_stack: the worker may wait for a channel, and what has one takes that
   * mutex.
   *   return: false if the session has no channel or the thread is interrupted */
  bool
  execution_stack::claim_channel ()
  {
    assert (m_is_px_worker && m_channel == nullptr);
    if (tl_worker_channel.channel == nullptr)
      {
	callback_channel *channel = m_session->claim_callback_channel (m_thread_p);
	if (channel == nullptr)
	  {
	    return false;
	  }
	tl_worker_channel = { m_session, channel };
      }
    assert (tl_worker_channel.sess == m_session);
    m_channel = tl_worker_channel.channel;

    if (m_deferred_auth != nullptr)
      {
	cubmethod::header header (m_client_header.id, METHOD_REQUEST_CALLBACK);
	(void) send_through_channel (pack_data (header, METHOD_CALLBACK_CHANGE_RIGHTS, 0, std::string (m_deferred_auth)));
	m_deferred_auth = nullptr;
      }
    return true;
  }

  int
  execution_stack::send_through_channel (const cubmem::extensible_block &mem)
  {
    return xs_channel_send (m_channel->conn, m_channel->rid, mem);
  }

  int
  execution_stack::send_through_channel (const xs_callback_func &func, const cubmem::extensible_block &mem)
  {
    return xs_channel_send_and_receive (m_thread_p, m_channel->conn, m_channel->rid, func, mem);
  }

#endif

  /*
   * release_worker_channel () - a px worker gives back the helper connection it has taken, if any, at the end of its
   *   task
   */
  void
  release_worker_channel (cubthread::entry *thread_p)
  {
#if defined (SERVER_MODE)
    if (tl_worker_channel.channel == nullptr)
      {
	return;
      }

    auto ignore_reply = [] (cubmem::block &)
    {
      return NO_ERROR;
    };

    /* The helper may still be handling the callbacks that wait for no reply, and what they make it request runs in
     * the transaction of the worker. Its answer to this one tells that it has sent all of those requests; the
     * session waits for them to end before the connection leaves the transaction. The error of the worker, if any,
     * is kept. */
    er_stack_push ();
    cubmethod::header header (tl_worker_channel.sess->get_id (), METHOD_REQUEST_SYNC);
    (void) xs_channel_send_and_receive (thread_p, tl_worker_channel.channel->conn, tl_worker_channel.channel->rid,
					ignore_reply, pack_data (header));
    er_stack_pop ();

    tl_worker_channel.sess->release_callback_channel (tl_worker_channel.channel);
    tl_worker_channel = { nullptr, nullptr };
#endif
  }

  int
  execution_stack::reject_client_callback (bool reply_to_java)
  {
    if (!reply_to_java)
      {
	/* No Java request is waiting for this notification, so fail locally without sending a reply. */
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_PARALLEL_ENABLE_NO_SQL, 0);
	return ER_SP_PARALLEL_ENABLE_NO_SQL;
      }

    /* Answer the callback ourselves with METHOD_RESPONSE_ERROR instead of going out to CAS. Java
     * is waiting for a reply to this very request, so replying keeps the protocol in sync and the
     * SP sees a plain SQLException; what it does with that exception is its own business. */
    cubmem::block blk = pack_data_block (METHOD_RESPONSE_ERROR, ER_SP_PARALLEL_ENABLE_NO_SQL,
					 std::string ("cannot execute SQL on the server-side connection: the stored procedure is"
					     " declared PARALLEL_ENABLE or is running in a parallel query worker"),
					 ARG_FILE_LINE);
    int error = send_data_to_java (blk);
    blk.freemem ();

    return error;
  }

  execution_stack::~execution_stack ()
  {
    /* A px stack counts its depth in a thread_local (see create_px_stack ()), so it must be
     * destroyed on the thread that created it. It is: cubpl::executor is an automatic object
     * (fetch.c), its constructor opens the stack and this destructor closes it in the same
     * scope, so the stack cannot outlive the frame or cross a thread. */
    assert (!is_px_worker_stack () || m_thread_p == thread_get_thread_entry_info ());

    // use local variable
    session *sess = get_session ();
    if (sess)
      {
	destory_all_cursors (sess);

	if (m_connection)
	  {
	    if (sess->is_interrupted () || er_errid () != NO_ERROR)
	      {
		m_connection->invalidate ();
	      }
	    sess->release_connection (m_connection); // release connection to session
	  }

	sess->pop_and_destroy_stack (get_id (), is_px_worker_stack ());
      }
  }

  void
  execution_stack::add_query_handler (int handler_id)
  {
    m_stack_handler_id.insert (handler_id);
  }

  void
  execution_stack::remove_query_handler (int handler_id)
  {
    m_stack_handler_id.erase (handler_id);
  }

  int
  execution_stack::reset_query_handlers ()
  {
    if (m_stack_handler_id.empty ())
      {
	// do nothing
	return NO_ERROR;
      }

    set_cs_command (METHOD_REQUEST_END);
    std::vector<int> handler_vec (m_stack_handler_id.begin (), m_stack_handler_id.end ());
    int error = send_data_to_client_no_reply (handler_vec);
    m_stack_handler_id.clear ();

    // restore to callback mode
    set_cs_command (METHOD_REQUEST_CALLBACK);
    return error;
  }

  int
  execution_stack::add_cursor (int handler_id, QUERY_ID query_id, bool oid_included)
  {
    if (query_id == NULL_QUERY_ID || query_id >= SHRT_MAX)
      {
	// false query e.g) SELECT * FROM db_class WHERE 0 <> 0
	return ER_FAILED;
      }

    m_stack_cursor_id.insert (query_id);
    m_stack_cursor_map[query_id] = handler_id;

    query_cursor *cursor = nullptr;
    session *sess = get_session ();
    if (sess)
      {
	cursor = sess->create_cursor (m_thread_p, query_id, oid_included);
      }

    return cursor ? NO_ERROR : ER_FAILED;
  }

  query_cursor *
  execution_stack::get_cursor (QUERY_ID query_id)
  {
    query_cursor *cursor = nullptr;

    if (query_id == NULL_QUERY_ID || query_id >= SHRT_MAX)
      {
	// false query e.g) SELECT * FROM db_class WHERE 0 <> 0
	return cursor;
      }

    session *sess = get_session ();
    if (sess)
      {
	cursor = sess->get_cursor (m_thread_p, query_id);
	if (cursor == nullptr)
	  {
	    if (sess->is_session_cursor (query_id))
	      {
		cursor = sess->create_cursor (m_thread_p, query_id, false);
		if (cursor)
		  {
		    // add to the clearing list at the end of stack
		    sess->remove_session_cursor (m_thread_p, query_id);
		    m_stack_cursor_id.insert (query_id);
		  }
	      }
	  }
      }

    return cursor;
  }

  void
  execution_stack::promote_to_session_cursor (QUERY_ID query_id)
  {
    if (query_id == NULL_QUERY_ID)
      {
	return;
      }

    session *sess = get_session ();
    if (sess)
      {
	sess->add_session_cursor (m_thread_p, query_id);
      }

    // remove from stack resource
    m_stack_cursor_id.erase (query_id);
    m_stack_handler_id.erase (m_stack_cursor_map[query_id]);
  }

  void
  execution_stack::destory_all_cursors (session *sess)
  {
    for (auto &cursor_it : m_stack_cursor_id)
      {
	// If the cursor is received from the child function and is not returned to the parent function, the cursor remains in m_cursor_set.
	// So here trying to find the cursor Id in the global returning cursor storage and remove it if exists.
	sess->remove_session_cursor (m_thread_p, cursor_it);

	sess->destroy_cursor (m_thread_p, cursor_it);
      }

    m_stack_cursor_id.clear ();
  }

  connection_view &
  execution_stack::get_connection ()
  {
    if (m_connection == nullptr)
      {
	session *sess = get_session ();
	if (sess)
	  {
	    m_connection = sess->claim_connection ();
	  }
      }
    return m_connection;
  }

  PL_STACK_ID
  execution_stack::get_id () const
  {
    return m_id;
  }

  TRANID
  execution_stack::get_tran_id ()
  {
    m_tid = logtb_find_current_tranid (m_thread_p);
    return m_tid;
  }

  cubthread::entry *
  execution_stack::get_thread_entry () const
  {
    return m_thread_p;
  }


  const std::unordered_set <int> *
  execution_stack::get_stack_query_handler () const
  {
    return &m_stack_handler_id;
  }

  const std::unordered_set <std::uint64_t> *
  execution_stack::get_stack_cursor () const
  {
    return &m_stack_cursor_id;
  }

  void
  execution_stack::read_payload_block (cubpacking::unpacker &unpacker)
  {
    char *aligned_ptr = PTR_ALIGN (unpacker.get_curr_ptr(), MAX_ALIGNMENT);
    size_t payload_size = (size_t) (unpacker.get_buffer_end() - aligned_ptr);
    cubmem::block payload_blk (payload_size, aligned_ptr);
    m_data_queue.emplace (std::move (payload_blk));
  }

  std::queue<cubmem::block> &
  execution_stack::get_data_queue ()
  {
    return m_data_queue;
  }

  int
  execution_stack::check_interrupt ()
  {
    session *sess = get_session ();
    if (sess == nullptr || (!sess->is_call_deadline_passed () && !sess->is_interrupted ()))
      {
	return NO_ERROR;
      }

    return interrupt_handler ();
  }

  int
  execution_stack::interrupt_handler ()
  {
    bool dummy_continue;
    bool interrupted = logtb_is_interrupted (m_thread_p, true, &dummy_continue);
    session *sess = get_session ();

    if (sess != nullptr && sess->is_call_deadline_passed ())
      {
	sess->set_interrupt (ER_INTERRUPTED);
      }

    /* The tran flag is one-shot and px workers consume it (logtb_is_interrupted_tran with clear),
     * so an SP blocked on the PL server could miss a cancel delivered while parallel jobs were
     * draining. The session pl interrupt is non-consuming and covers that window. */
    if (!interrupted && sess != nullptr && sess->is_interrupted ())
      {
	interrupted = true;
      }

    if (interrupted)
      {
	m_connection->invalidate ();
	if (sess)
	  {
	    sess->set_local_error_for_interrupt ();
	    return sess->get_interrupt_id ();
	  }
	else
	  {
	    return ER_INTERRUPTING;
	  }
      }
    return NO_ERROR;
  }
}
