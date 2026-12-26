/*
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

#ifndef _PX_INTERRUPT_HPP_
#define _PX_INTERRUPT_HPP_

#include <atomic>
#include <memory>
#include <mutex>
#include <new>
#include <vector>
#include "error_code.h"
#include "error_context.hpp"
#include "error_manager.h"
namespace parallel_query
{
  class interrupt
  {
    public:
      enum class interrupt_code
      {
	NO_INTERRUPT,
	USER_INTERRUPTED_FROM_MAIN_THREAD,
	USER_INTERRUPTED_FROM_WORKER_THREAD,
	ERROR_INTERRUPTED_FROM_MAIN_THREAD,
	ERROR_INTERRUPTED_FROM_WORKER_THREAD,
	INST_NUM_SATISFIED,
	JOB_ENDED,
      };
      std::atomic<interrupt_code> m_code;

      inline interrupt_code get_code() const noexcept
      {
	return m_code.load (std::memory_order_acquire);
      }
      inline void set_code (interrupt_code code) noexcept
      {
	m_code.store (code, std::memory_order_release);
      }
      inline void clear() noexcept
      {
	m_code.store (interrupt_code::NO_INTERRUPT, std::memory_order_release);
      }
      inline interrupt (interrupt_code code) : m_code (code) {}
      inline interrupt() : m_code (interrupt_code::NO_INTERRUPT) {}
  };

  class err_messages_with_lock
  {
      using er_message = cuberr::er_message;
    public:
      // er_message stores logging as `const bool&`; bind to static storage to avoid dangling temporary.
      static constexpr bool s_no_logging = false;
      std::mutex m_mutex;
      std::vector<er_message *> m_error_messages;
      std::atomic<bool> m_has_lost_message;	/* a worker had no memory to pass its message on */
      err_messages_with_lock()
	:m_mutex (),
	 m_error_messages (),
	 m_has_lost_message (false)
      {}
      ~err_messages_with_lock()
      {
	for (auto *msg : m_error_messages)
	  {
	    delete msg;
	  }
	m_error_messages.clear();
      }
      /* does not throw: the callers raise the interrupt next, which the other threads must see */
      inline int move_top_error_message_to_this ()
      {
	auto &err_level = cuberr::context::get_thread_local_context ().get_current_error_level ();
	if (err_level.err_id == 0)
	  {
	    return 0;
	  }
	int err_id = err_level.err_id;
	std::lock_guard<std::mutex> lock (m_mutex);
	try
	  {
	    std::unique_ptr<er_message> message (new cuberr::er_message (s_no_logging));
	    m_error_messages.push_back (message.get ());
	    message.release ()->swap (err_level);
	  }
	catch (const std::bad_alloc &)
	  {
	    m_has_lost_message.store (true);
	  }
	return err_id;
      }
      /* the leader calls it after it looked for a message: a query that failed must not end without an error */
      inline void set_error_if_message_lost () const
      {
	if (m_has_lost_message.load () && er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (cuberr::er_message));
	  }
      }
  };
}

#endif