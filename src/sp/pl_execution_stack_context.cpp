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
    : m_heap_id (sess->get_heap_id ())
    , m_id ((std::uint64_t) this)
    , m_thread_p (thread_p)
    , m_connection {nullptr}
    , m_stack_handler_id (m_heap_id)
    , m_stack_cursor_id (m_heap_id)
    , m_stack_cursor_map (m_heap_id)
    , m_handler_cursors (m_heap_id)
    , m_error_message (m_heap_id)
    , m_data_queue (m_heap_id)
    , m_client_header (-1,  METHOD_REQUEST_CALLBACK /* default */)
    , m_java_header (-1,  SP_CODE_INTERNAL_JDBC /* default */)
    , m_client_auth (m_heap_id)
  {
    m_tid = logtb_find_current_tranid (thread_p);
    m_is_running = false;
    m_is_parallel_enabled_sp = false;
    /* m_px_orig_thread_entry points at the query's leader thread; the leader sets it to itself
     * while it runs a job inline, so "set and not me" is exactly "I am a px worker". */
    m_is_px_worker = (thread_p != nullptr && thread_p->m_px_orig_thread_entry != nullptr
		      && thread_p->m_px_orig_thread_entry != thread_p);
    m_is_registered = false;
    m_client_header.id = sess->get_id ();
    m_java_header.id = sess->get_id ();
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
					 pl_str (m_heap_id, "cannot execute SQL on the server-side connection: the stored procedure is"
					     " declared PARALLEL_ENABLE or is running in a parallel query worker"),
					 ARG_FILE_LINE);
    int error = send_data_to_java (blk);
    cubmem::PL_SERVER_BLOCK_ALLOCATOR.m_dealloc_f (blk);

    return error;
  }

  execution_stack::~execution_stack ()
  {
    /* A px stack counts its depth in a thread_local (see create_px_stack ()), so it must be
     * destroyed on the thread that created it. It is: cubpl::executor is an automatic object
     * (fetch.c), its constructor opens the stack and this destructor closes it in the same
     * scope, so the stack cannot outlive the frame or cross a thread. */
    assert (!is_px_worker_stack () || m_thread_p == thread_get_thread_entry_info ());

    while (!m_data_queue.empty ())
      {
	m_data_queue.pop ();
      }

    if (!m_is_registered)
      {
	return;
      }

    // use local variable
    session *sess = get_session_if_exists ();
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
    pl_vec<int> handler_vec (m_heap_id, m_stack_handler_id.begin (), m_stack_handler_id.end ());
    int error = send_request_end (handler_vec);
    m_stack_handler_id.clear ();

    // restore to callback mode
    set_cs_command (METHOD_REQUEST_CALLBACK);
    return error;
  }

  // does for the given handlers what the end of the stack does for all of them
  int
  execution_stack::release_query_handlers (const pl_vec<int> &handler_ids)
  {
    session *sess = get_session ();
    pl_vec<int> released (m_heap_id);

    for (int handler_id : handler_ids)
      {
	if (m_stack_handler_id.erase (handler_id) == 0)
	  {
	    // a handler of another stack, or one whose cursor is returned to the caller
	    continue;
	  }
	released.push_back (handler_id);

	auto hc_it = m_handler_cursors.find (handler_id);
	if (hc_it != m_handler_cursors.end ())
	  {
	    for (std::uint64_t query_id : hc_it->second)
	      {
		auto it = m_stack_cursor_map.find (query_id);
		if (it == m_stack_cursor_map.end () || it->second != handler_id)
		  {
		    // the query ID was given to another statement since
		    continue;
		  }
		m_stack_cursor_map.erase (it);
		if (m_stack_cursor_id.erase (query_id) > 0 && sess != nullptr)
		  {
		    sess->destroy_cursor (m_thread_p, query_id);
		  }
	      }
	    m_handler_cursors.erase (hc_it);
	  }
      }

    if (released.empty ())
      {
	return NO_ERROR;
      }

    set_cs_command (METHOD_REQUEST_END);
    int error = send_request_end (released);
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
    auto hc_res = m_handler_cursors.emplace (handler_id, pl_vec<std::uint64_t> (m_heap_id));
    hc_res.first->second.push_back (query_id);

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


  const pl_uset <int> *
  execution_stack::get_stack_query_handler () const
  {
    return &m_stack_handler_id;
  }

  const pl_uset <std::uint64_t> *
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

  pl_queue<cubmem::block> &
  execution_stack::get_data_queue ()
  {
    return m_data_queue;
  }

  int
  execution_stack::check_interrupt ()
  {
    LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (m_thread_p);
    INT64 now;
    session *sess = get_session ();
    if (sess == nullptr || (!sess->is_call_deadline_passed () && !sess->is_interrupted ()
			    && (tdes == nullptr || !logtb_is_query_deadline_passed (tdes, &now))))
      {
	return NO_ERROR;
      }

    return interrupt_handler ();
  }

  int
  execution_stack::check_memory_limit ()
  {
    session *sess = get_session ();
    return (sess != nullptr && sess->get_interrupt_id () == ER_OUT_OF_VIRTUAL_MEMORY) ? interrupt_handler () : NO_ERROR;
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

    /* The tran flag is cleared as the parallel section that found it closes (lock_group::section_end ()),
     * so an SP blocked on the PL server could miss a cancel delivered while parallel jobs were
     * draining. The session pl interrupt is non-consuming and covers that window. */
    if (!interrupted && sess != nullptr && sess->is_interrupted ())
      {
	interrupted = true;
      }

    if (interrupted)
      {
	if (m_connection != nullptr)
	  {
	    m_connection->invalidate ();
	  }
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
