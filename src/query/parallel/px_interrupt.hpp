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
#include <mutex>
#include <new>
#include <vector>
#include "error_context.hpp"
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
      er_message *m_first_message;	// made here: the error of the worker may be that there is no memory
      err_messages_with_lock()
	:m_mutex (),
	 m_error_messages (),
	 m_first_message (nullptr)
      {
	try
	  {
	    m_error_messages.reserve (1);
	    m_first_message = new er_message (s_no_logging);
	  }
	catch (const std::bad_alloc &)
	  {
	    // move_top_error_message_to_this () tries again
	  }
      }
      ~err_messages_with_lock()
      {
	delete m_first_message;
	for (auto *msg : m_error_messages)
	  {
	    delete msg;
	  }
	m_error_messages.clear();
      }
      inline int move_top_error_message_to_this ()
      {
	auto &err_level = cuberr::context::get_thread_local_context ().get_current_error_level ();
	if (err_level.err_id == 0)
	  {
	    return 0;
	  }
	std::lock_guard<std::mutex> lock (m_mutex);
	int err_id = err_level.err_id;
	if (m_first_message != nullptr)
	  {
	    m_error_messages.push_back (m_first_message);
	    m_first_message = nullptr;
	  }
	else
	  {
	    try
	      {
		m_error_messages.reserve (m_error_messages.size () + 1);
		m_error_messages.push_back (new er_message (s_no_logging));
	      }
	    catch (const std::bad_alloc &)
	      {
		// the leader has the error of another worker
		err_level.clear_error ();
		return err_id;
	      }
	  }
	m_error_messages.back()->swap (err_level);
	return err_id;
      }
  };
}

#endif