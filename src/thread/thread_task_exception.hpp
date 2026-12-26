/*
 * Copyright 2008 Search Solution Corporation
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
 * thread_task_exception.hpp - what a task does after an exception
 *
 * Most tasks have somebody who waits for them: a leader for its workers, a client for its reply. Such a task must come
 * to its normal end also when an exception cuts its work short, or the wait never ends or takes a part for the whole.
 * The task runs its work through catch_task_exception () and goes on as after any other error of the work.
 */

#ifndef _THREAD_TASK_EXCEPTION_HPP_
#define _THREAD_TASK_EXCEPTION_HPP_

#if !defined (SERVER_MODE)
#error Wrong module
#endif // not SERVER_MODE

#include "alloc_error.hpp"
#include "error_code.h"
#include "error_context.hpp"
#include "error_manager.h"
#include "memory_alloc.h"
#include "thread_entry.hpp"

#include <cstddef>
#include <exception>
#include <type_traits>
#include <utility>

namespace cubthread
{
  /*
   * catch_task_exception () - run a part of a task, and turn an exception that it lets out into an error code
   *
   *   return           : what f () returns (NO_ERROR if it returns void), or the code of the error set for the exception:
   *                      ER_OUT_OF_VIRTUAL_MEMORY after an allocation failure
   *   thread_ref (in)  : entry of the current thread
   *   f (in)           : callable taking no argument, returning void or int
   *   has_thrown (out) : optional: whether f () was cut short. what it was changing may then be half done
   *
   * The C-style functions between the throw and this call gave nothing back. The caller releases the pages, scans, lists
   * and locks that the part may hold; here is put back only what they change for a while in the thread itself.
   */
  template <typename F>
  int
  catch_task_exception (entry &thread_ref, F &&f, bool *has_thrown = nullptr)
  {
    const HL_HEAPID heap_id = thread_ref.private_heap_id;
    const bool check_interrupt = thread_ref.check_interrupt;
    const int xasl_recursion_depth = thread_ref.xasl_recursion_depth;
    const int wait_msecs_override = thread_ref.wait_msecs_override;
    const bool no_logging = thread_ref.no_logging;
    const bool no_supplemental_log = thread_ref.no_supplemental_log;
    const bool trigger_involved = thread_ref.trigger_involved;
    const bool serial_restart = thread_ref.serial_restart;
    const bool on_trace = thread_ref.on_trace;
    const bool trace_plan_detail = thread_ref.trace_plan_detail;
    const bool sort_stats_active = thread_ref.sort_stats_active;
    auto *const serial_repl_apply = thread_ref.serial_repl_apply;
    auto *const xasl_unpack_info_ptr = thread_ref.xasl_unpack_info_ptr;
    const std::size_t error_stack_size = cuberr::context::get_thread_local_context ().get_error_stack_size ();
    bool has_returned = false;
    int error = NO_ERROR;

    auto work = [&f, &has_returned] () -> int
    {
      int work_error = NO_ERROR;

      if constexpr (std::is_same_v<std::invoke_result_t<F>, void>)
	{
	  std::forward<F> (f) ();
	}
      else
	{
	  work_error = std::forward<F> (f) ();
	}
      has_returned = true;
      return work_error;
    };

    try
      {
	error = cubmem::catch_alloc_error (work);
      }
    catch (const std::exception &e)
      {
	// not a lack of memory but a broken invariant
	_er_log_debug (ARG_FILE_LINE, "a task was cut short by an exception: %s\n", e.what ());
	assert_release_error (false);
	error = ER_FAILED_ASSERTION;
      }
    catch (...)
      {
	assert_release_error (false);
	error = ER_FAILED_ASSERTION;
      }

    if (!has_returned)
      {
	(void) db_change_private_heap (&thread_ref, heap_id);
	thread_ref.check_interrupt = check_interrupt;
	thread_ref.xasl_recursion_depth = xasl_recursion_depth;
	thread_ref.wait_msecs_override = wait_msecs_override;
	thread_ref.no_logging = no_logging;
	thread_ref.no_supplemental_log = no_supplemental_log;
	thread_ref.trigger_involved = trigger_involved;
	thread_ref.serial_restart = serial_restart;
	thread_ref.on_trace = on_trace;
	thread_ref.trace_plan_detail = trace_plan_detail;
	thread_ref.sort_stats_active = sort_stats_active;
	thread_ref.serial_repl_apply = serial_repl_apply;
	thread_ref.xasl_unpack_info_ptr = xasl_unpack_info_ptr;
	while (cuberr::context::get_thread_local_context ().get_error_stack_size () > error_stack_size)
	  {
	    er_stack_pop_and_keep_error ();
	  }
      }
    if (has_thrown != nullptr)
      {
	*has_thrown = !has_returned;
      }
    return error;
  }
} // namespace cubthread

#endif // _THREAD_TASK_EXCEPTION_HPP_
