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

/*
 * px_task_manager.hpp - worker coordination shared by the parallel join operators
 */

#ifndef _PX_TASK_MANAGER_HPP_
#define _PX_TASK_MANAGER_HPP_

#include <atomic>
#include <condition_variable>
#include <mutex>

#include "error_context.hpp"		/* cuberr::context */
#include "px_worker_manager.hpp"	/* parallel_query::worker_manager */
#include "memory_segment.h"
#include "storage_common.h"		/* NULL_TRAN_INDEX */
#include "thread_entry.hpp"		/* cubthread::entry */
#include "thread_entry_task.hpp"	/* cubthread::entry_task */

namespace parallel_query
{
  /*
   * task_manager - tracks in-flight worker tasks and fans out error/interrupt state across them
   */

  class task_manager
  {
    public:
      task_manager (worker_manager *worker_manager, cubthread::entry &main_thread_ref);

      inline cubthread::entry &get_main_thread_ref () const noexcept
      {
	return m_main_thread_ref;
      }

      inline workmem_query_account_t *get_workmem_account () const noexcept
      {
	return m_workmem_account;
      }

      void push_task (cubthread::entry_task *task);
      void end_task ();
      void join ();

      inline bool has_error () const noexcept
      {
	return m_has_error.load (std::memory_order_acquire);
      }

      void handle_error (cubthread::entry &thread_ref);
      void notify_stop ();

      bool check_interrupt (cubthread::entry &thread_ref);
      void clear_interrupt (cubthread::entry &thread_ref);

    private:
      worker_manager *m_worker_manager;

      cubthread::entry &m_main_thread_ref;
      cuberr::context &m_main_error_context;
      workmem_query_account_t *m_workmem_account;

      std::condition_variable m_all_tasks_done_cv;
      std::mutex m_active_tasks_mutex;
      int m_active_tasks;

      std::atomic<bool> m_has_error;
  };

  /*
   * task_execution_guard - RAII helper that sets up worker thread context (main thread emulation and resource tracking)
   */

  class task_execution_guard
  {
    public:
      inline task_execution_guard (cubthread::entry &thread_ref, task_manager &task_manager)
	: m_thread_ref (thread_ref)
	, m_prev_orig_thread_entry (thread_ref.m_px_orig_thread_entry)
	, m_mem_guard ((&thread_ref != &task_manager.get_main_thread_ref ()) ? thread_ref.private_heap_id : 0,
		       (&thread_ref != &task_manager.get_main_thread_ref ())
		       ? task_manager.get_workmem_account ()
		       : nullptr,
		       nullptr,
		       (&thread_ref != &task_manager.get_main_thread_ref ())
		       && (thread_ref.m_px_orig_thread_entry == nullptr))
      {
	cubthread::entry &main_thread_ref = task_manager.get_main_thread_ref ();

	m_thread_ref.m_px_orig_thread_entry = &main_thread_ref;
	m_thread_ref.conn_entry = main_thread_ref.conn_entry;
	m_thread_ref.tran_index = main_thread_ref.tran_index;
	m_thread_ref.on_trace = main_thread_ref.on_trace;
	/* with on_trace: a pool thread a parallel scan worker ran on keeps the flag it inherited (px_scan_task.cpp) */
	m_thread_ref.trace_plan_detail = main_thread_ref.trace_plan_detail;

	assert (m_thread_ref.conn_entry != nullptr);
	assert (m_thread_ref.tran_index != NULL_TRAN_INDEX);

#if !defined (NDEBUG)
	m_thread_ref.work = main_thread_ref.work;
#endif
	m_thread_ref.push_resource_tracks ();
      }

      inline ~task_execution_guard ()
      {
	m_thread_ref.conn_entry = nullptr;
	m_thread_ref.on_trace = false;
	m_thread_ref.m_px_orig_thread_entry = m_prev_orig_thread_entry;
	m_thread_ref.trace_plan_detail = false;

	m_thread_ref.pop_resource_tracks ();
      }

    protected:
      cubthread::entry &m_thread_ref;
      cubthread::entry *m_prev_orig_thread_entry;
      workmem_worker_guard m_mem_guard;
  };
} /* namespace parallel_query */

#endif /* _PX_TASK_MANAGER_HPP_ */
