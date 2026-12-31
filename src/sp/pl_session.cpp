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

#include "pl_session.hpp"

#include "pl_comm.h"
#include "pl_query_cursor.hpp"
#include "pl_sr.h"
#include "log_impl.h"
#include "query_manager.h"
#include "session.h"
#include "xserver_interface.h"
#include "thread_manager.hpp"
#include "method_error.hpp"

#include "method_struct_parameter_info.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define CONN_EPOCH_NEVER    (-2)
#define CONN_EPOCH_NONE     (-1)

namespace cubpl
{
//////////////////////////////////////////////////////////////////////////
// Global interface
//////////////////////////////////////////////////////////////////////////

  session *get_session ()
  {
    session *s = nullptr;
    cubthread::entry *thread_p = thread_get_thread_entry_info ();
#if defined (SERVER_MODE)
    // only worker thread can access session
    if (thread_p && thread_p->type != TT_WORKER)
      {
	return nullptr;
      }
#endif

    int error = session_get_pl_session (thread_p, s);
    if (error != NO_ERROR)
      {
	// session expired or internal error
	er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTING, 1, thread_p->tran_index);
      }
    return s;   // s can be null on error cases, especially, on session expriation
  }

//////////////////////////////////////////////////////////////////////////
// Runtime Context
//////////////////////////////////////////////////////////////////////////

  session::session (SESSION_ID id)
    : m_mutex_stack ()
    , m_mutex_connection ()
    , m_mutex_cursor ()
    , m_session_cursors {}
    , m_stack_map {}
    , m_exec_stack {}
    , m_cursor_map {}
    , m_req_id {0}
    , m_param_info {nullptr}
    , m_all_session_params_required {true}
    , m_last_conn_epoch (CONN_EPOCH_NEVER)
    , m_stack_idx {-1}
    , m_interrupt_id (NO_ERROR)
    , m_call_deadline {0}
    , m_id (id)
  {
    m_exec_stack.reserve (METHOD_MAX_RECURSION_DEPTH + 1);
  }

  session::~session ()
  {
    er_log_debug (ARG_FILE_LINE, "pl_session (delete): %d\n", m_id);

    std::lock_guard<std::mutex> lock (m_mutex_connection);
    if (!m_session_connections.empty ())
      {
	/* The PL server keeps the context of the session until SP_CODE_DESTROY, also when a failed call closed the
	 * connection: send_buffer () connects again. */
	cubmethod::header header (m_id, SP_CODE_DESTROY);
	m_session_connections.front ()->send_buffer_args (header);
      }
    m_session_connections.clear ();
    // TODO: delete other resources
  }

  /* Same-thread argument nesting still exists without SQL: in SELECT f(g(x)) the outer executor
   * remains alive while argument evaluation constructs the inner one on the same thread. Nesting
   * is bounded by the query text, and the unbounded SP -> SQL -> SP route is refused outright
   * (ER_SP_PARALLEL_ENABLE_NO_SQL), so keeping ER_SP_TOO_MANY_NESTED_CALL alive for px stacks
   * needs a per-thread counter and no session state at all. */
  static thread_local int tl_px_stack_depth = 0;

  execution_stack *
  session::create_and_push_stack (cubthread::entry *thread_p)
  {
    if (thread_p == nullptr)
      {
	thread_p = thread_get_thread_entry_info ();
      }

    if (thread_p->m_px_orig_thread_entry != nullptr && thread_p->m_px_orig_thread_entry != thread_p)
      {
	return create_px_stack (thread_p);
      }

    std::lock_guard<std::mutex> lock (m_mutex_stack);

    if (m_stack_idx >= METHOD_MAX_RECURSION_DEPTH)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_TOO_MANY_NESTED_CALL, 0);
	set_interrupt (ER_SP_TOO_MANY_NESTED_CALL);
	return nullptr;
      }

    if (m_stack_idx == -1 && m_stack_map.empty ())
      {
	// nothing of this session is running: this push starts a new chain, so the previous
	// interrupt state is stale. px executions live in m_stack_map only, so an empty ordered
	// stack alone is not idle - clearing then would erase an interrupt the workers still owe.
	clear_interrupt ();
      }
    else if (is_interrupted ())
      {
	// block creating a new stack
	set_local_error_for_interrupt ();
	return nullptr;
      }

    execution_stack *stack = new execution_stack (thread_p, this);
    if (stack)
      {
	// update stack index
	m_stack_idx++;

	// push to exec_stack
	PL_STACK_ID stack_id = stack->get_id ();
	m_stack_map [stack_id] = stack;

	int stack_size = (int) m_exec_stack.size ();
	if (m_stack_idx < stack_size)
	  {
	    m_exec_stack [m_stack_idx] = stack_id;
	  }
	else
	  {
	    m_exec_stack.emplace_back (stack_id);
	  }
      }
    else
      {
	set_interrupt (ER_OUT_OF_VIRTUAL_MEMORY);
      }

    return stack;
  }

  execution_stack *
  session::create_px_stack (cubthread::entry *thread_p)
  {
    /* A px worker's SP call is not part of a call chain. Server-side SQL is refused for it, so it
     * cannot nest another SP through the session, and there is nothing for the ordered stack
     * (m_exec_stack / m_stack_idx / m_cond_target_stack_at_top) to order: that stack exists to
     * keep the SP <-> SQL nesting chain of one thread in LIFO shape. The px execution therefore
     * only registers in m_stack_map, which is what the three pieces of bookkeeping that must see
     * it read - is_thread_involved() (rmutex owner lookup), is_sp_running() and
     * wait_until_pl_session_done() (session teardown must not run out from under a worker). */
    std::lock_guard<std::mutex> lock (m_mutex_stack);

    if (tl_px_stack_depth >= METHOD_MAX_RECURSION_DEPTH)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SP_TOO_MANY_NESTED_CALL, 0);
	return nullptr;
      }

    if (m_stack_idx == -1 && m_stack_map.empty ())
      {
	/* Nothing of this session is running: a leftover interrupt belongs to a previous
	 * statement, not to this one, so it must not refuse this stack. Cancelling any query
	 * records ER_INTERRUPTED here even when no SP is involved (TT_WORKER hook of
	 * logtb_set_tran_index_interrupt / logtb_is_interrupted_tdes), and only stack creation
	 * clears it - a query whose first SP call lands on a px worker would otherwise be
	 * refused forever. Same idle rule as create_and_push_stack (); the cancel-erasing
	 * window this opens between a worker's destroy and a sibling's create already exists
	 * in destroy_px_stack (), and the tdes interrupt still stops such a worker upstream. */
	clear_interrupt ();
      }
    else if (is_interrupted ())
      {
	/* The session is busy, so the interrupt targets the statement in flight: refuse, so a
	 * cancelled query also stops the workers that have not started yet. */
	set_local_error_for_interrupt ();
	return nullptr;
      }

    execution_stack *stack = new execution_stack (thread_p, this);
    if (stack == nullptr)
      {
	set_interrupt (ER_OUT_OF_VIRTUAL_MEMORY);
	return nullptr;
      }

    m_stack_map [stack->get_id ()] = stack;
    tl_px_stack_depth++;

    return stack;
  }

  void
  session::destroy_px_stack (const PL_STACK_ID sid)
  {
    std::lock_guard<std::mutex> lock (m_mutex_stack);

    m_stack_map.erase (sid);
    tl_px_stack_depth--;
    assert (tl_px_stack_depth >= 0);

    if (m_stack_map.empty () && m_stack_idx == -1)
      {
	/* The session just went idle, and the interrupt is cleared by whichever path drains the
	 * last stack - here, or the ordered pop. Doing it only there would let a stale interrupt
	 * outlive a query whose SPs all ran on workers (the leader never pushes then), and every
	 * later worker would be refused by the check in create_px_stack (). Clearing is safe
	 * exactly because nothing of this session is running any more. */
	clear_interrupt ();
	m_cond_pl_session_done.notify_all ();
      }
  }

  void
  session::pop_and_destroy_stack (const PL_STACK_ID sid, bool is_px_stack)
  {
    auto target_stack_is_at_top = [&] () -> bool
    {
      // condition to check
      return m_exec_stack[m_stack_idx] == sid;
    };

    if (is_px_stack)
      {
	// never entered the ordered stack; see create_px_stack ()
	destroy_px_stack (sid);
	return;
      }

    std::unique_lock<std::mutex> ulock (m_mutex_stack);
    cubthread::entry *thread_p = thread_get_thread_entry_info ();
    bool yielded = false;

    // Guaranteed to be removed from the topmost element
    if (!target_stack_is_at_top ())
      {
	/* the stacks above belong to other requests of the transaction: let them have its execution token, and not
	 * from under this mutex, which they take */
	ulock.unlock ();
	yielded = logtb_exec_yield (thread_p);
	ulock.lock ();
	m_cond_target_stack_at_top.wait (ulock, target_stack_is_at_top);
      }

    assert (m_stack_idx >= 0);
    m_exec_stack[m_stack_idx] = -1;
    m_stack_idx--;
    m_cond_target_stack_at_top.notify_all();

    m_stack_map.erase (sid);

    if (m_stack_idx == -1 && m_stack_map.empty ())
      {
	clear_interrupt ();
	m_cond_pl_session_done.notify_all();
      }
    else
      {
	assert (m_stack_idx >= -1);
      }

    ulock.unlock ();
    logtb_exec_resume (thread_p, yielded);
  }

  execution_stack *
  session::top_stack ()
  {
    std::lock_guard<std::mutex> lock (m_mutex_stack);

    if (m_stack_idx == -1)
      {
	return nullptr;
      }

    assert (m_stack_idx >= 0);

    PL_STACK_ID top = m_exec_stack[m_stack_idx];
    const auto &it = m_stack_map.find (top);
    if (it == m_stack_map.end ())
      {
	// should not happended
	assert (false);
	return nullptr;
      }

    return it->second;
  }

  connection_view
  session::claim_connection ()
  {
    std::lock_guard<std::mutex> lock (m_mutex_connection);

    connection_view cv = nullptr;
    if (m_session_connections.empty ())
      {
	connection_pool *pool = get_connection_pool ();
	if (pool)
	  {
	    m_session_connections.emplace_back (pool->claim ());
	  }
      }

    if (!m_session_connections.empty ())
      {
	cv = std::move (m_session_connections.front());
	m_session_connections.pop_front();
      }

    if (check_reloading_pl_context_required (cv))
      {
	set_session_params_all_required (true);
      }

    return cv;
  }

  void
  session::release_connection (connection_view &conn)
  {
    std::lock_guard<std::mutex> lock (m_mutex_connection);

    if (conn != nullptr)
      {
	// if there was no error, update the connection epoch and session parameters state
	if (conn->get_last_error () == NO_ERROR)
	  {
	    if (m_last_conn_epoch == conn->get_epoch ())
	      {
		set_session_params_all_required (false);
	      }
	    m_last_conn_epoch = conn->get_epoch ();
	  }

	m_session_connections.emplace_back (std::move (conn));
      }
  }

  void
  session::destroy_pl_context_jvm ()
  {
    if (m_last_conn_epoch != CONN_EPOCH_NEVER)
      {

	cubmethod::header header (m_id, SP_CODE_DESTROY);
	m_last_conn_epoch = CONN_EPOCH_NONE;

	connection_view cv = claim_connection ();
	if (cv)
	  {
	    if (cv->is_valid ())
	      {
		cv->send_buffer_args (header);
	      }
	    release_connection (cv);
	  }
      }
  }

  /* thread_p serves a PL call: the outermost call (m_exec_stack[0]) is another thread's, which waits for the reply */
  bool
  session::is_callback_thread (cubthread::entry *thread_p)
  {
    std::lock_guard<std::mutex> lock (m_mutex_stack);

    if (m_stack_idx < 0)
      {
	return false;
      }
    auto it = m_stack_map.find (m_exec_stack[0]);
    if (it == m_stack_map.end ())
      {
	assert (false);		/* both are pushed and popped together */
	return false;
      }
    cubthread::entry *outermost = it->second->get_thread_entry ();
    /* an outermost call of another transaction came through another connection and waits for no reply of this one */
    return outermost != thread_p && (outermost == NULL || outermost->tran_index == thread_p->tran_index);
  }

  bool
  session::is_thread_involved (thread_id_t id)
  {
    std::lock_guard<std::mutex> lock (m_mutex_stack);

    for (const auto &it : m_stack_map)
      {
	execution_stack *stack = it.second;
	if (stack->get_thread_entry () && id == stack->get_thread_entry ()->get_id ())
	  {
	    return true;
	  }
      }

    return false;
  }

  void
  session::set_interrupt (int reason, std::string msg)
  {
    std::unique_lock<std::mutex> lock (m_mutex_interrupt);

    if (m_interrupt_id != NO_ERROR)
      {
	// do not overwrite interrupt
	return;
      }

    switch (reason)
      {
      /* no arg */
      case ER_INTERRUPTED:
      case ER_SP_TOO_MANY_NESTED_CALL:
      case ER_NET_SERVER_SHUTDOWN:
      case ER_SP_NOT_RUNNING_PL_SERVER:
      case ER_SES_SESSION_EXPIRED:
	m_interrupt_id = reason;
	m_interrupt_msg.assign ("");
	break;

      /* 1 arg */
      case ER_SP_CANNOT_CONNECT_PL_SERVER:
      case ER_SP_NETWORK_ERROR:
      case ER_OUT_OF_VIRTUAL_MEMORY:
	m_interrupt_id = reason;
	m_interrupt_msg.assign (msg);
	break;
      default:
	/* do nothing */
	break;
      }

#if !defined (NDEBUG)
    if (m_interrupt_id != NO_ERROR)
      {
	er_log_debug (ARG_FILE_LINE, "pl_session (interrupted): %d\n", m_id);
      }
#endif
    lock.unlock ();

    destroy_pl_context_jvm ();
  }

  void
  session::set_local_error_for_interrupt ()
  {
    int id;
    std::string msg;

    {
      std::lock_guard<std::mutex> lock (m_mutex_interrupt);

      id = m_interrupt_id;
      msg = m_interrupt_msg;
    }
    cubmethod::handle_method_error (id, msg);
  }

  bool
  session::is_interrupted ()
  {
    return get_interrupt_id () != NO_ERROR;
  }

  int
  session::get_interrupt_id ()
  {
    std::lock_guard<std::mutex> lock (m_mutex_interrupt);

    return m_interrupt_id;
  }

  std::string
  session::get_interrupt_msg ()
  {
    std::lock_guard<std::mutex> lock (m_mutex_interrupt);

    return m_interrupt_msg;
  }

  void
  session::clear_interrupt ()
  {
    clear_interrupt_reason ();
    m_call_deadline = 0;
  }

  void
  session::clear_interrupt_reason ()
  {
    std::lock_guard<std::mutex> lock (m_mutex_interrupt);

    m_interrupt_id = NO_ERROR;
    m_interrupt_msg.clear ();
  }

  void
  session::wait_until_pl_session_done ()
  {
    auto pl_session_is_not_running = [this] () -> bool
    {
      // condition of finish; m_stack_map, not m_stack_idx, because px executions are registered
      // there only (see create_px_stack ())
      return m_stack_map.empty (); // not running
    };

    std::unique_lock<std::mutex> ulock (m_mutex_stack);
    cubthread::entry *thread_p;
    bool yielded;

    if (pl_session_is_not_running ())
      {
	return;
      }

    /* the session-ending request holds the execution token the requests popping the stacks need */
    ulock.unlock ();
    thread_p = thread_get_thread_entry_info ();
    yielded = logtb_exec_yield (thread_p);
    ulock.lock ();
    m_cond_pl_session_done.wait (ulock, pl_session_is_not_running);
    ulock.unlock ();
    logtb_exec_resume (thread_p, yielded);
  }

  SESSION_ID
  session::get_id ()
  {
    return m_id;
  }

  bool
  session::is_sp_running ()
  {
    std::lock_guard<std::mutex> lock (m_mutex_stack);
    // px executions live in m_stack_map only (see create_px_stack ())
    return !m_stack_map.empty ();
  }

  INT64
  session::get_call_deadline ()
  {
    return m_call_deadline;
  }

  void
  session::set_call_deadline (INT64 deadline)
  {
    m_call_deadline = deadline;
  }

  bool
  session::is_call_deadline_passed ()
  {
    INT64 deadline = m_call_deadline;
    return deadline > 0 && deadline < log_get_clock_msec ();
  }

  query_cursor *
  session::get_cursor (cubthread::entry *thread_p, QUERY_ID query_id)
  {
    if (query_id == NULL_QUERY_ID)
      {
	return nullptr;
      }

    std::lock_guard<std::mutex> lock (m_mutex_cursor);

    // find in map
    auto search = m_cursor_map.find (query_id);
    if (search != m_cursor_map.end ())
      {
	// found
	return search->second;
      }

    return nullptr;
  }

  query_cursor *
  session::create_cursor (cubthread::entry *thread_p, QUERY_ID query_id, bool is_oid_included)
  {
    if (query_id == NULL_QUERY_ID || query_id >= SHRT_MAX)
      {
	// false query e.g) SELECT * FROM db_class WHERE 0 <> 0
	return nullptr;
      }

    std::lock_guard<std::mutex> lock (m_mutex_cursor);
    query_cursor *cursor = nullptr;

    // find in map
    auto search = m_cursor_map.find (query_id);
    if (search != m_cursor_map.end ())
      {
	// found
	cursor = search->second;
	assert (cursor != nullptr);

	if (cursor->holds_query ())
	  {
	    cursor->change_owner (thread_p);
	    return cursor;
	  }

	/* the cursor ended its query itself, or an abort or the client ended it, and the query id is used again by
	 * this new query: the cursor is of no use any more */
	delete cursor;
	m_cursor_map.erase (search);
      }

    // not found, create a new server-side cursor
    cursor = new query_cursor (thread_p, query_id, is_oid_included);

    // store a new cursor in map
    m_cursor_map [query_id] = cursor;
    // a cursor that a function returned and no SP received may have left the id, which names this new query now
    m_session_cursors.erase (query_id);

    assert (cursor != nullptr);

    return cursor;
  }

  void
  session::destroy_cursor (cubthread::entry *thread_p, QUERY_ID query_id)
  {
    if (query_id == NULL_QUERY_ID)
      {
	/* do nothing */
	return;
      }

    std::lock_guard<std::mutex> lock (m_mutex_cursor);

    // find in map
    auto search = m_cursor_map.find (query_id);
    if (search != m_cursor_map.end ())
      {
	// search->second cannot be null. Its owner may be the thread of a request that is over
	search->second->change_owner (thread_p);
	delete search->second;
	m_cursor_map.erase (search);
      }
  }

  void
  session::add_session_cursor (cubthread::entry *thread_p, QUERY_ID query_id)
  {
    if (query_id == NULL_QUERY_ID)
      {
	/* do nothing */
	return;
      }

    std::lock_guard<std::mutex> lock (m_mutex_cursor);
    m_session_cursors.insert (query_id);
  }

  void
  session::remove_session_cursor (cubthread::entry *thread_p, QUERY_ID query_id)
  {
    if (query_id == NULL_QUERY_ID)
      {
	/* do nothing */
	return;
      }

    std::lock_guard<std::mutex> lock (m_mutex_cursor);
    m_session_cursors.erase (query_id);
  }

  bool
  session::is_session_cursor (QUERY_ID query_id)
  {
    std::lock_guard<std::mutex> lock (m_mutex_cursor);
    return (m_session_cursors.find (query_id) != m_session_cursors.end ());
  }

  void
  session::destroy_all_cursors ()
  {
    std::lock_guard<std::mutex> lock (m_mutex_cursor);

    for (auto &it : m_cursor_map)
      {
	query_cursor *cursor = it.second;
	if (cursor)
	  {
	    cursor->change_owner (thread_get_thread_entry_info ());
	    delete cursor;
	  }
      }
    m_cursor_map.clear ();
    m_session_cursors.clear ();
  }

  /*
   * return_cursor () - a function returns the cursor of a query to its caller
   *   query_id(in):
   *   sid(in): the stack of the function
   *
   * Note: a calling SP may receive the cursor later (execution_stack::get_cursor ()), and reads it from the first
   *	   row. The client, which called the outermost function, reads the query itself, and no SP receives the cursor
   *	   any more: it is destroyed.
   */
  void
  session::return_cursor (cubthread::entry *thread_p, QUERY_ID query_id, PL_STACK_ID sid)
  {
    bool is_outermost;
    {
      std::lock_guard<std::mutex> lock (m_mutex_stack);
      is_outermost = m_stack_idx == 0 && m_exec_stack[0] == sid;
    }

    if (!is_outermost)
      {
	add_session_cursor (thread_p, query_id);

	/* the scan holds a page, which the end of the request of the function must not find fixed */
	std::lock_guard<std::mutex> lock (m_mutex_cursor);
	auto search = m_cursor_map.find (query_id);
	if (search != m_cursor_map.end ())
	  {
	    search->second->close_scan ();
	  }
	return;
      }

    std::lock_guard<std::mutex> lock (m_mutex_cursor);
    m_session_cursors.erase (query_id);
    auto search = m_cursor_map.find (query_id);
    if (search != m_cursor_map.end ())
      {
	search->second->leave_query_to_client ();
	delete search->second;
	m_cursor_map.erase (search);
      }
  }

  /*
   * leave_query_to_running_cursor () - whether a cursor of a running SP reads the query, and ends it itself
   *   return: true when the query is left to the cursor
   *   query_id(in): the query that an abort or the client ends
   *   sp_running(in): whether an SP of the session is running
   *
   * Note: m_mutex_cursor is held. A cursor stays in the map until its SP ends, also after it ended its query itself
   *	   (it read the result to the end), or an abort or the client ended it: such a cursor reads no query, and the
   *	   id may name another query of the transaction now. A cursor a function returned and no SP received yet
   *	   (m_session_cursors), or any cursor with no SP running, is not read by a running SP: it closes its scan and
   *	   forgets the query, which goes with the abort or the client, and a later fetch reports it closed.
   */
  bool
  session::leave_query_to_running_cursor (QUERY_ID query_id, bool sp_running)
  {
    auto search = m_cursor_map.find (query_id);
    if (search == m_cursor_map.end () || search->second == nullptr || !search->second->holds_query ())
      {
	return false;
      }

    if (sp_running && m_session_cursors.find (query_id) == m_session_cursors.end ())
      {
	search->second->set_ends_query_unopened ();
	return true;
      }

    search->second->end_scan_of_ended_query ();
    return false;
  }

  /*
   * leave_query_to_cursor () - whether a cursor of a running SP reads the query, which an abort would end otherwise
   *   return: true when the query is left to the cursor, which ends it when it is closed or destroyed
   *
   * Note: see leave_query_to_running_cursor ()
   */
  bool
  session::leave_query_to_cursor (QUERY_ID query_id)
  {
    bool sp_running = is_sp_running ();

    std::lock_guard<std::mutex> lock (m_mutex_cursor);
    return leave_query_to_running_cursor (query_id, sp_running);
  }

  /*
   * leave_client_end_to_cursor () - the client ends a query (it closed its result): whether a cursor reads the query
   *   return: true when a cursor of a running SP reads the query: the cursor ends it, and the client must not
   *
   * Note: The client closes its results before an abort (db_clear_client_query_result ()) and asks the server to end
   *	   their queries, NET_DEFER_END_QUERIES_MAX at a time, ahead of the abort; also the queries of the cursors of a
   *	   running SP, whose scans are open. Such a query is left to the cursor, as an abort leaves it
   *	   (leave_query_to_cursor ()): the cursor reads it on, or, when the abort ends it, closes its scan before that
   *	   (end_cursor_scans_before_abort ()). The other cursors in the map close their scans and forget the query,
   *	   which the client ends (leave_query_to_running_cursor ()).
   */
  bool
  session::leave_client_end_to_cursor (QUERY_ID query_id)
  {
    bool sp_running = is_sp_running ();

    std::lock_guard<std::mutex> lock (m_mutex_cursor);
    return leave_query_to_running_cursor (query_id, sp_running);
  }

  /*
   * end_cursor_scans_before_abort () - the transaction is about to abort, which ends its queries and frees their lists
   *   tran_index(in): the transaction
   *
   * Note: a cursor that reads such a query closes its scan now, while the list is still there, and forgets the query:
   *	   the abort ends it. A cursor of a holdable query that outlived a commit keeps its scan.
   */
  void
  session::end_cursor_scans_before_abort (cubthread::entry *thread_p, int tran_index)
  {
    std::lock_guard<std::mutex> lock (m_mutex_cursor);
    for (auto &it : m_cursor_map)
      {
	if (it.second != nullptr)
	  {
	    it.second->end_scan_before_abort (thread_p, tran_index);
	  }
      }
  }

  cubmethod::db_parameter_info *
  session::get_db_parameter_info () const
  {
    return m_param_info;
  }

  void
  session::set_db_parameter_info (cubmethod::db_parameter_info *param_info)
  {
    m_param_info = param_info;
  }

  bool
  session::check_reloading_pl_context_required (const connection_view &conn)
  {
    return m_last_conn_epoch < 0 || !conn || m_last_conn_epoch != conn->get_epoch () || !conn->is_valid ();
  }

  const std::vector <sys_param>
  session::obtain_session_parameters (const connection_view &conn)
  {
    std::vector<sys_param> changed_sys_params;

    /* Every px worker running an SP enters here concurrently, each with its own connection, so the
     * whole read-modify-write of the parameter state is held under one lock - the containers
     * themselves are not thread-safe. The values are identical for all of them, and the
     * all-required flag is only cleared by the release of a connection that already delivered
     * them, so serializing here opens no stale window. */
    std::lock_guard<std::mutex> lock (m_mutex_session_param);

    if (check_reloading_pl_context_required (conn))
      {
	set_session_params_all_required_unlocked (true);
      }

    if (m_session_param_changed_ids.size () == 0 && !m_all_session_params_required)
      {
	// there was no change in session parameters
	return changed_sys_params;
      }

    // obtain DB's session parameters
    SYSPRM_ASSIGN_VALUE *session_params = xsysprm_get_pl_context_parameters (PRM_USER_CHANGE | PRM_FOR_SESSION);
    SYSPRM_ASSIGN_VALUE *next_param = session_params;
    while (next_param != NULL)
      {
	bool is_param_changed = m_session_param_changed_ids.find (next_param->prm_id) != m_session_param_changed_ids.end ();
	if (m_all_session_params_required || is_param_changed)
	  {
	    changed_sys_params.emplace_back (next_param);
	  }

	next_param = next_param->next;
      }

    // obtain PL's session parameters
    auto to_int = [] (sys_param_id id)
    {
      return static_cast<std::underlying_type_t<sys_param_id>> (id);
    };

    for (auto i = to_int (sys_param_id::PRM_ID_BEGIN);
	 i < to_int (sys_param_id::PRM_ID_END); ++i)
      {
	bool is_param_changed = m_session_param_changed_ids.find (i) != m_session_param_changed_ids.end ();
	if (m_all_session_params_required || is_param_changed)
	  {
	    auto param = m_session_params.find (i);
	    if (param != m_session_params.end ())
	      {
		changed_sys_params.emplace_back (param->second);
	      }
	  }
      }

    if (session_params)
      {
	sysprm_free_assign_values (&session_params);
      }

    if (changed_sys_params.size () > 0)
      {
	for (auto &param : changed_sys_params)
	  {
	    set_session_param_unlocked (param);
	  }
      }

    return changed_sys_params;
  }

  void
  session::mark_session_param_changed (int prm_id)
  {
    std::lock_guard<std::mutex> lock (m_mutex_session_param);
    m_session_param_changed_ids.insert (prm_id);
  }

  void
  session::set_session_param (const sys_param &param)
  {
    std::lock_guard<std::mutex> lock (m_mutex_session_param);
    set_session_param_unlocked (param);
  }

  void
  session::set_session_param_unlocked (const sys_param &param)
  {
    m_session_params.insert_or_assign (param.prm_id, param);
  }

  void
  session::set_session_params_all_required (bool is_required)
  {
    std::lock_guard<std::mutex> lock (m_mutex_session_param);
    set_session_params_all_required_unlocked (is_required);
  }

  void
  session::set_session_params_all_required_unlocked (bool is_required)
  {
    m_all_session_params_required = is_required;
    if (!m_all_session_params_required)
      {
	m_session_param_changed_ids.clear ();
      }
  }

  sys_param::sys_param (const SYSPRM_ASSIGN_VALUE *db_param)
    : sys_param (GET_PRM (db_param->prm_id))
  {
    //
  }

  sys_param::sys_param (const SYSPRM_PARAM *db_param)
    : sys_param ((int) db_param->id, (int) GET_PRM (db_param->id)->datatype, "")
  {
    if (prm_id < static_cast<int> (sys_param_id::PRM_ID_BEGIN))
      {
	set_prm_value (db_param);
      }
  }

  sys_param::sys_param (int prm_id, int prm_type, std::string prm_value)
    : prm_id (prm_id), prm_type (prm_type), prm_value (prm_value)
  {

  }

  void
  sys_param::set_prm_value (const SYSPRM_PARAM *prm)
  {
    if (prm_type == PRM_BOOLEAN)
      {
	bool val = prm_get_bool_value (prm->id);
	prm_value = val ? "t" : "f";
      }
    else if (prm_type == PRM_STRING)
      {
	const char *val = prm_get_string_value (prm->id);
	if (val == NULL)
	  {
	    switch (prm->id)
	      {
	      case PRM_ID_INTL_COLLATION:
		val = lang_get_collation_name (LANG_GET_BINARY_COLLATION (LANG_SYS_CODESET));
		break;
	      case PRM_ID_INTL_DATE_LANG:
	      case PRM_ID_INTL_NUMBER_LANG:
		val = lang_get_Lang_name ();
		break;
	      case PRM_ID_TIMEZONE:
		val = prm_get_string_value (PRM_ID_SERVER_TIMEZONE);
		break;
	      default:
		/* do nothing */
		break;
	      }
	  }
	prm_value = val;
      }
    else if (prm_type == PRM_INTEGER)
      {
	int val = prm_get_integer_value (prm->id);
	prm_value = std::to_string (val);
      }
    else if (prm_type == PRM_BIGINT)
      {
	UINT64 val = prm_get_bigint_value (prm->id);
	prm_value = std::to_string (val);
      }
    else if (prm_type == PRM_FLOAT)
      {
	float val = prm_get_float_value (prm->id);
	prm_value = std::to_string (val);
      }
    else
      {
	assert (false);
	prm_value = "*unknown*";
      }
  }

#define SYS_PARAM_PACKER_ARGS() \
  prm_id, prm_type, prm_value

  void
  sys_param::pack (cubpacking::packer &serializator) const
  {
    serializator.pack_all (SYS_PARAM_PACKER_ARGS());
  }

  size_t
  sys_param::get_packed_size (cubpacking::packer &serializator, std::size_t start_offset) const
  {
    return serializator.get_all_packed_size_starting_offset (start_offset, SYS_PARAM_PACKER_ARGS ());
  }

  void
  sys_param::unpack (cubpacking::unpacker &deserializator)
  {
    deserializator.unpack_all (SYS_PARAM_PACKER_ARGS ());
  }
} // cubmethod
