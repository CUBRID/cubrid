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

#if defined (SERVER_MODE)
#include "connection_defs.h"
#include "method_struct_invoke.hpp"
#include "network_callback_sr.hpp"
#include "server_support.h"

#include <chrono>
#endif

#include <algorithm>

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
    , m_channels_reserved (0)
    , m_channel_requests (0)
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
    destroy_pl_context_jvm ();

    std::lock_guard<std::mutex> lock (m_mutex_connection);
    m_session_connections.clear ();
    // TODO: delete other resources
  }

  /* Same-thread argument nesting still exists without SQL: in SELECT f(g(x)) the outer executor
   * remains alive while argument evaluation constructs the inner one on the same thread. Nesting
   * is bounded by the query text, and the unbounded SP -> SQL -> SP route is refused outright
   * (ER_SP_PARALLEL_ENABLE_NO_SQL), so keeping ER_SP_TOO_MANY_NESTED_CALL alive for px stacks
   * needs a per-thread counter and no session state at all. */
  static thread_local int tl_px_stack_depth = 0;

#if defined (SERVER_MODE)
  /* how long a scan waits for the helper connections its client started */
  static const int CHANNEL_START_WAIT_MSECS = 3000;
  /* the request this thread runs has asked its client for helper connections (session::reserve_callback_channels ()) */
  static thread_local bool tl_asked_channels = false;
#endif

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

    /* the calls nested in the chain of this thread: the chains of the helper connections of the session nest
     * beside each other, and each has the depth one chain has */
    if (chain_depth (thread_p->conn_entry) > METHOD_MAX_RECURSION_DEPTH)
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
    else if (m_interrupt_id != NO_ERROR)
      {
	// block creating a new stack
	set_local_error_for_interrupt ();
	return nullptr;
      }

    execution_stack *stack = new execution_stack (thread_p, this);
    if (stack)
      {
	// push to exec_stack
	PL_STACK_ID stack_id = stack->get_id ();
	m_stack_map [stack_id] = stack;
	m_exec_stack.emplace_back (stack_id);

	// update stack index
	m_stack_idx = (int) m_exec_stack.size () - 1;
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
    else if (m_interrupt_id != NO_ERROR)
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
      // condition to check: the stack is the last one of its chain
      const void *chain = m_stack_map[sid]->get_chain ();

      for (auto it = m_exec_stack.rbegin (); it != m_exec_stack.rend (); ++it)
	{
	  if (*it == sid)
	    {
	      return true;
	    }
	  if (m_stack_map[*it]->get_chain () == chain)
	    {
	      return false;
	    }
	}
      assert (false);
      return true;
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
    m_exec_stack.erase (std::find (m_exec_stack.begin (), m_exec_stack.end (), sid));
    m_stack_idx = (int) m_exec_stack.size () - 1;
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

  /* the stacks of the ordered stack that belong to a chain of nested calls: the calls of one connection */
  int
  session::chain_depth (const void *chain)
  {
    int depth = 0;

    for (PL_STACK_ID stack_id : m_exec_stack)
      {
	if (m_stack_map[stack_id]->get_chain () == chain)
	  {
	    depth++;
	  }
      }
    return depth;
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

#if defined (SERVER_MODE)
  /*
   * session::serve_callback_channel () - lend the connection of the request rid to the session, until the
   *   connection closes or the server shuts down
   */
  void
  session::serve_callback_channel (cubthread::entry *thread_p, unsigned int rid, bool on_request)
  {
    callback_channel channel = { thread_p->conn_entry, rid, false, on_request, false };
    auto is_over = [&channel] ()
    {
      return !channel.in_use && (channel.sent_back || channel.conn->status != CONN_OPEN
				 || css_is_shutdowning_server ());
    };
    void *holder = nullptr;

    /* the wait is as long as the helper connection lives: the slot is given up when the worker pool needs it */
    thread_slot_remote_wait_begin (thread_p, holder);

    {
      std::unique_lock<std::mutex> ulock (m_mutex_channel);

      /* one that comes after the request that asked for it ended goes back at once */
      channel.sent_back = on_request && m_channel_requests == 0;
      m_channels.push_back (&channel);
      m_cond_channel.notify_all ();
      /* nothing tells of a connection that closes, so it is looked at every while */
      while (!is_over ())
	{
	  m_cond_channel.wait_for (ulock, std::chrono::milliseconds (100));
	}
      m_channels.erase (std::find (m_channels.begin (), m_channels.end (), &channel));
    }

    thread_slot_remote_wait_end (thread_p, holder);
  }

  /*
   * session::claim_callback_channel () - take a channel for a stack of thread_p, and attach its connection to the
   *   transaction of thread_p
   *   return: the channel, or nullptr if the session has none or thread_p is interrupted
   *
   * Note: it waits for a channel as long as the session has one, so the stacks take turns.
   */
  callback_channel *
  session::claim_callback_channel (cubthread::entry *thread_p)
  {
    std::unique_lock<std::mutex> ulock (m_mutex_channel);
    bool dummy;

    while (!m_channels.empty ())
      {
	for (callback_channel *channel : m_channels)
	  {
	    if (!channel->in_use && !channel->sent_back && channel->conn->status == CONN_OPEN)
	      {
		channel->in_use = true;
		channel->conn->attach_tran_index (thread_p->tran_index, thread_p->m_px_orig_thread_entry);
		return channel;
	      }
	  }
	if (is_interrupted () || logtb_is_interrupted (thread_p, false, &dummy))
	  {
	    break;
	  }
	m_cond_channel.wait_for (ulock, std::chrono::milliseconds (100));
      }

    return nullptr;
  }

  /*
   * session::reserve_callback_channels () - set channels aside for the workers of a parallel scan, one for each
   *   return: how many, up to count; 0, with none set aside, if fewer than min_count are left
   *
   * Note: a worker takes and gives back a channel for each call of a stored procedure
   *   (claim_callback_channel ()); this counts them, so that the scans of the session together have no more
   *   workers that need one than the session has channels. For the ones the session lacks, the client of thread_p
   *   is asked once in a request (request_callback_channels ()).
   */
  int
  session::reserve_callback_channels (cubthread::entry *thread_p, int count, int min_count)
  {
    std::unique_lock<std::mutex> ulock (m_mutex_channel);
    int free_count = count_free_channels ();

    if (free_count < count && !tl_asked_channels)
      {
	int started;

	tl_asked_channels = true;
	m_channel_requests++;
	ulock.unlock ();
	started = request_callback_channels (thread_p, count - free_count);
	ulock.lock ();
	if (started > 0)
	  {
	    /* they connect and send their requests (serve_callback_channel ()) */
	    const auto deadline = std::chrono::steady_clock::now () + std::chrono::milliseconds (CHANNEL_START_WAIT_MSECS);
	    const int wanted = std::min (count, free_count + started);

	    m_cond_channel.wait_until (ulock, deadline, [this, wanted] ()
	    {
	      return count_free_channels () >= wanted;
	    });
	  }
	free_count = count_free_channels ();
      }

    count = std::min (count, free_count);
    if (count < min_count)
      {
	if (m_channels_reserved == 0)
	  {
	    /* too few came for this scan and no scan holds any: the ones the client started go back now, not at the
	     * end of the request, for another session to take */
	    for (callback_channel *channel : m_channels)
	      {
		if (channel->on_request)
		  {
		    channel->sent_back = true;
		  }
	      }
	    m_cond_channel.notify_all ();
	  }
	return 0;
      }
    m_channels_reserved += count;
    return count;
  }

  /* the open channels no scan has set aside; under m_mutex_channel */
  int
  session::count_free_channels ()
  {
    int open = 0;

    for (callback_channel *channel : m_channels)
      {
	if (channel->conn->status == CONN_OPEN && !channel->sent_back)
	  {
	    open++;
	  }
      }
    return open - m_channels_reserved;
  }

  /*
   * session::request_callback_channels () - ask the client of the request thread_p runs to start helper connections
   *   return: how many it started; they are yet to come
   *   count (in): how many are asked for
   *
   * Note: the client that can have helper connections started (a CAS, from its broker) joins them to the session;
   *   each sends its request as one on_request. Any other client starts none.
   */
  int
  session::request_callback_channels (cubthread::entry *thread_p, int count)
  {
    cubmethod::header header (m_id, METHOD_REQUEST_CALLBACK);
    int started = 0;
    auto get_started = [&started] (const cubmem::block & b)
    {
      packing_unpacker unpacker (b.ptr, (size_t) b.dim);
      int res_code;

      unpacker.unpack_int (res_code);
      if (res_code == METHOD_RESPONSE_SUCCESS)
	{
	  unpacker.unpack_int (started);
	}
      return NO_ERROR;
    };

    if (xs_callback_send_and_receive (thread_p, get_started, header, METHOD_CALLBACK_START_HELPERS, count) != NO_ERROR)
      {
	/* the scan runs serially; what broke the callback (an interrupt, the client gone) stops the query */
	return 0;
      }
    return started;
  }

  /*
   * session::end_channel_request () - a request that asked the client for channels ends: when no such request is
   *   left, the channels the client started go back to it
   */
  void
  session::end_channel_request ()
  {
    std::lock_guard<std::mutex> lock (m_mutex_channel);

    assert (m_channel_requests > 0);
    if (--m_channel_requests == 0)
      {
	for (callback_channel *channel : m_channels)
	  {
	    if (channel->on_request)
	      {
		channel->sent_back = true;
	      }
	  }
	m_cond_channel.notify_all ();
      }
  }

  void
  session::unreserve_callback_channels (int count)
  {
    std::lock_guard<std::mutex> lock (m_mutex_channel);

    assert (count <= m_channels_reserved);
    m_channels_reserved -= count;
  }

  void
  session::release_callback_channel (callback_channel *channel)
  {
    /* the requests the helper sent for the stack run in the transaction of the stack: wait for the ones that still
     * run before the connection leaves it. One working task is the request the helper waits in. */
    while (channel->conn->get_working_task_count () > 1)
      {
	thread_sleep (1);
      }

    std::lock_guard<std::mutex> lock (m_mutex_channel);

    channel->conn->detach_tran_index ();
    channel->in_use = false;
    m_cond_channel.notify_all ();
  }
#endif /* SERVER_MODE */

  /*
   * end_channel_request () - the request thread_p ran ends: the helper connections it asked its client for, if it
   *   did, go back
   */
  void
  end_channel_request (cubthread::entry *thread_p)
  {
#if defined (SERVER_MODE)
    if (tl_asked_channels)
      {
	session *sess = get_session ();

	tl_asked_channels = false;
	if (sess != nullptr)
	  {
	    sess->end_channel_request ();
	  }
      }
#endif
  }

  /* thread_p serves a PL call: the outermost call of its chain (the first of its connection in m_exec_stack) is
   * another thread's, which waits for the reply */
  bool
  session::is_callback_thread (cubthread::entry *thread_p)
  {
    std::lock_guard<std::mutex> lock (m_mutex_stack);
    cubthread::entry *outermost = NULL;
    bool found = false;

    for (PL_STACK_ID stack_id : m_exec_stack)
      {
	auto it = m_stack_map.find (stack_id);
	if (it == m_stack_map.end ())
	  {
	    assert (false);		/* both are pushed and popped together */
	    return false;
	  }
	if (it->second->get_chain () == thread_p->conn_entry)
	  {
	    outermost = it->second->get_thread_entry ();
	    found = true;
	    break;
	  }
      }
    if (!found)
      {
	return false;
      }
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

    destroy_pl_context_jvm ();
  }

  void
  session::set_local_error_for_interrupt ()
  {
    cubmethod::handle_method_error (get_interrupt_id (), get_interrupt_msg ());
  }

  bool
  session::is_interrupted ()
  {
    return m_interrupt_id != NO_ERROR;
  }

  int
  session::get_interrupt_id ()
  {
    return m_interrupt_id;
  }

  std::string
  session::get_interrupt_msg ()
  {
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

	cursor->change_owner (thread_p);
	return cursor;
      }
    else
      {
	// not found, create a new server-side cursor
	cursor = new query_cursor (thread_p, query_id, is_oid_included);

	// store a new cursor in map
	m_cursor_map [query_id] = cursor;

	assert (cursor != nullptr);
      }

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
	delete search->second;  // search->second cannot be null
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
	    delete cursor;
	  }
      }
    m_cursor_map.clear ();
    m_session_cursors.clear ();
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
