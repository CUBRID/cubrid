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
 * px_query_executor.cpp
 */

#include "px_query_executor.hpp"
#include "error_manager.h"
#include "lock_manager.h"		/* lock_group_has_open_section, lock_group_clear_interrupt */
#include "xasl.h"
#include "xasl_cache.h"
#include "xasl_iteration.hpp"
#include "px_query_task.hpp"
#include "session.h"

#if !defined(NDEBUG)
#include <sys/syscall.h>

#endif

#include "memory_private_allocator.hpp"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_query_execute
{
  query_executor::query_executor (THREAD_ENTRY *root_thread_p, worker_manager *worker_manager_p, int parallelism,
				  int estimated_jobs, bool on_trace, xasl_state *xasl_state)
    :m_root_thread_p (root_thread_p),
     m_workmem_account (workmem_heap_get_account (root_thread_p->private_heap_id)),
     m_worker_manager_p (worker_manager_p),
     m_job_execution_queue (shmem_new_unlimited (SHMEM_ID_THREAD_MGR, queue, estimated_jobs,
			    cubmem::qctx_heap_id (xasl_state != nullptr ? xasl_state->qctx : nullptr,
				SHMEM_ID_QUERY_MGR))),
     m_wake_event_p (shmem_new_unlimited (SHMEM_ID_THREAD_MGR, wake_event)),
     m_is_task_running_p (shmem_new_unlimited (SHMEM_ID_THREAD_MGR, bool, false)),
     m_interrupt_p (shmem_new_unlimited (SHMEM_ID_THREAD_MGR, interrupt)),
     m_error_messages_p (shmem_new_unlimited (SHMEM_ID_THREAD_MGR, err_messages_with_lock,
			 cubmem::qctx_heap_id (xasl_state != nullptr ? xasl_state->qctx : nullptr,
			     SHMEM_ID_ERROR_MGR))),
     m_parallelism (parallelism),
     m_xasl_state (qexec_deep_copy_xasl_state (root_thread_p, xasl_state)),
     m_join_context (),
     m_trace_context (cubmem::qctx_heap_id (m_xasl_state != nullptr ? m_xasl_state->qctx : nullptr,
					    SHMEM_ID_PERFMON)),
     m_is_root_executor (true),
     m_job (),
     m_has_job (false),
     m_on_trace (on_trace),
     m_ran_after_workers (false),
     m_cleared_px_error_interrupt (false)
  {
    /* m_xasl_state is NULL when it could not be copied: make_parallel_query_executor_recursively () looks at it */
    m_stats = {{0, 0}, 0, 0, 0};
    if (m_wake_event_p != nullptr)
      {
	m_join_context.set_wake_event (m_wake_event_p);
      }
  }

  query_executor::query_executor (query_executor *parent_executor_p)
    :m_root_thread_p (parent_executor_p->m_root_thread_p),
     m_workmem_account (parent_executor_p->m_workmem_account),
     m_worker_manager_p (parent_executor_p->m_worker_manager_p),
     m_job_execution_queue (parent_executor_p->m_job_execution_queue),
     m_wake_event_p (parent_executor_p->m_wake_event_p),
     m_is_task_running_p (parent_executor_p->m_is_task_running_p),
     m_interrupt_p (parent_executor_p->m_interrupt_p),
     m_error_messages_p (parent_executor_p->m_error_messages_p),
     m_parallelism (parent_executor_p->m_parallelism),
     m_xasl_state (parent_executor_p->m_xasl_state),
     m_join_context (),
     m_trace_context (cubmem::qctx_heap_id (m_xasl_state != nullptr ? m_xasl_state->qctx : nullptr,
					    SHMEM_ID_PERFMON)),
     m_is_root_executor (false),
     m_job (),
     m_has_job (false),
     m_on_trace (parent_executor_p->m_on_trace),
     m_ran_after_workers (false),
     m_cleared_px_error_interrupt (false)
  {
    m_stats = {{0, 0}, 0, 0, 0};
    if (m_wake_event_p != nullptr)
      {
	m_join_context.set_wake_event (m_wake_event_p);
      }
  }
  query_executor::~query_executor()
  {
    if (m_is_root_executor)
      {
	interrupt::interrupt_code code = interrupt::interrupt_code::NO_INTERRUPT;
	if (m_interrupt_p != nullptr)
	  {
	    code = m_interrupt_p->get_code ();
	    m_interrupt_p->set_code (interrupt::interrupt_code::USER_INTERRUPTED_FROM_MAIN_THREAD);
	  }
	/* the workers end before the queue and the wake event they wait on go away */
	if (m_wake_event_p != nullptr)
	  {
	    m_wake_event_p->stop_workers();
	  }
	if (m_worker_manager_p != nullptr)
	  {
	    m_worker_manager_p->release_workers ();
	    m_worker_manager_p = nullptr;
	  }
	if (!m_cleared_px_error_interrupt
	    && (code == interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD
		|| code == interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD))
	  {
	    /* a CTE or late child executor raised a px-internal error without the root's run_jobs () clearing
	     * the tran/pl_session interrupt: clear it, as in step 6 of run_jobs () */
	    lock_group_clear_interrupt (m_root_thread_p, m_root_thread_p->tran_index);
	    session_clear_pl_session_interrupt (m_root_thread_p);
	  }
	if (m_job_execution_queue != nullptr)
	  {
	    m_job_execution_queue->push_last();
	  }
	shmem_delete (SHMEM_ID_THREAD_MGR, m_job_execution_queue);
	shmem_delete (SHMEM_ID_THREAD_MGR, m_wake_event_p);
	shmem_delete (SHMEM_ID_THREAD_MGR, m_is_task_running_p);
	shmem_delete (SHMEM_ID_THREAD_MGR, m_interrupt_p);
	shmem_delete (SHMEM_ID_THREAD_MGR, m_error_messages_p);
	if (m_root_thread_p->m_uses_px_stats)
	  {
	    /* an error ended the query before run_jobs () drained the root's array; drain it here so later
	     * statements of this thread count to the transaction again */
	    m_root_thread_p->m_uses_px_stats = false;
	    perfmon_add_values_to_local (m_root_thread_p, m_root_thread_p->m_px_stats);
	    perfmon_destroy_parallel_stats (m_root_thread_p);
	    m_root_thread_p->m_px_orig_thread_entry = nullptr;
	  }
	qexec_free_xasl_state (m_root_thread_p, m_xasl_state);
      }
  }
  bool query_executor::add_job (THREAD_ENTRY *thread_p, xasl_node *xasl, xasl_state *xasl_state)
  {
    if (!m_has_job)
      {
	m_job = job (xasl, m_xasl_state, &m_join_context, &m_trace_context);
	m_join_context.add_running_jobs();
	m_has_job = true;
	return true;
      }
    /* a job raised the interrupt: the statement fails, so this job is not queued */
    if (m_interrupt_p->get_code () != interrupt::interrupt_code::NO_INTERRUPT)
      {
	return true;
      }
    /* count only what the queue took, or run_jobs () would wait for a job nobody runs. A full queue never
     * blocks this thread (the queue sleeps without a timeout, and after an interrupt nobody pops): the
     * caller runs the job itself. */
    if (!m_job_execution_queue->try_push (job (xasl, m_xasl_state, &m_join_context, &m_trace_context)))
      {
	return false;
      }
    m_join_context.add_running_jobs();
    m_wake_event_p->wake_all();
    return true;
  }
  /*
   * end_jobs_on_error () - the block of this executor failed before run_jobs (): its jobs are stopped, and this thread
   *			    waits until none of them runs, as the clear of the block reaches the subqueries of the jobs
   *			    (an aptr run inline on this thread is cleared with its own aptrs)
   */
  void query_executor::end_jobs_on_error (THREAD_ENTRY *thread_p)
  {
    job j;

    if (m_has_job)
      {
	/* the pre-popped job was counted but never ran */
	m_has_job = false;
	m_job = job ();
	m_join_context.sub_running_jobs();
      }

    if (m_join_context.get_running_jobs() == 0)
      {
	return;
      }

    /* a job not started yet ends at once. For an error, a running one sees the interrupt of the transaction, as when
     * a job fails (execute_job_internal ()), which the root executor clears (~query_executor ()); a cancel has set it
     * already. */
    if (m_interrupt_p->get_code () == interrupt::interrupt_code::NO_INTERRUPT)
      {
	if (er_errid () == ER_INTERRUPTED)
	  {
	    m_interrupt_p->set_code (interrupt::interrupt_code::USER_INTERRUPTED_FROM_MAIN_THREAD);
	  }
	else
	  {
	    m_interrupt_p->set_code (interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	    logtb_set_tran_index_interrupt (thread_p, m_root_thread_p->tran_index, true);
	  }
      }

    /* as step 4 of run_jobs (): a queued job may have no worker to run it. It is only ended, as
     * execute_job_internal () ends a job under an interrupt, without its ER_INTERRUPTED: that would replace the error
     * this thread holds. */
    while (m_join_context.get_running_jobs() > 0)
      {
	if (m_job_execution_queue->try_pop (j))
	  {
	    j.m_join_context->sub_running_jobs();
	    continue;
	  }
	std::uint64_t seen_epoch = m_wake_event_p->get_epoch();
	if (m_join_context.get_running_jobs() == 0)
	  {
	    break;
	  }
	if (!m_job_execution_queue->is_empty())
	  {
	    continue;
	  }
	m_wake_event_p->wait (seen_epoch);
      }
  }

  int query_executor::run_jobs (THREAD_ENTRY *thread_p)
  {
    job j;
    int err_code = NO_ERROR;
    TSC_TICKS start_tick, end_tick;
    TSCTIMEVAL tv_diff;
    if (m_on_trace)
      {
	tsc_getticks (&start_tick);
      }

    m_ran_after_workers = m_wake_event_p->is_workers_stopped();

    /* 2. if no task is running, create a new task */
    if (!*m_is_task_running_p)
      {
	task *new_task = shmem_new_unlimited (SHMEM_ID_THREAD_MGR, task, m_root_thread_p, m_workmem_account,
					      m_job_execution_queue, m_wake_event_p, m_error_messages_p, m_interrupt_p, m_worker_manager_p);
	if (new_task == nullptr)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (task));
	    if (m_is_root_executor)
	      {
		m_wake_event_p->stop_workers ();
		m_worker_manager_p->release_workers ();
		m_worker_manager_p = nullptr;
	      }
	    return ER_OUT_OF_VIRTUAL_MEMORY;
	  }
	*m_is_task_running_p = true;
	m_worker_manager_p->push_task (new_task);
      }
    /* 3. execute the job pre-popped */
    if (m_has_job)
      {
	j = m_job;
	/* clear before executing so a repeated invocation of a child executor does not push its first job to the
	 * queue and run this stale job concurrently on the calling thread */
	m_has_job = false;
	m_job = job ();
	err_code = execute_job_internal (thread_p, m_root_thread_p, m_workmem_account, j.m_xasl, j.m_xasl_state,
					 m_error_messages_p, m_interrupt_p, j.m_join_context, j.m_trace_context);
      }

    /* 4. until every job of this executor ended, run any queued job of the statement; when the queue is
     *    empty, sleep on the statement's wake event. The epoch is read before the last look at the count
     *    and the queue, so a push or a job end after that look wakes this thread. */
    while (m_join_context.get_running_jobs() > 0)
      {
	if (m_job_execution_queue->try_pop (j))
	  {
	    err_code = execute_job_internal (thread_p, m_root_thread_p, m_workmem_account, j.m_xasl, j.m_xasl_state,
					     m_error_messages_p, m_interrupt_p, j.m_join_context, j.m_trace_context);
	    continue;
	  }
	std::uint64_t seen_epoch = m_wake_event_p->get_epoch();
	if (m_join_context.get_running_jobs() == 0)
	  {
	    break;
	  }
	if (!m_job_execution_queue->is_empty())
	  {
	    continue;
	  }
	m_wake_event_p->wait (seen_epoch);
      }

    /* 5. the root's jobs ended: the workers stop. The queue stays open: an executor that runs after this one
     *    (a WHERE subquery evaluated during the scan) pushes its jobs and runs them itself. */
    if (m_is_root_executor)
      {
	m_wake_event_p->stop_workers();
	m_worker_manager_p->release_workers ();
	m_worker_manager_p = nullptr;
      }

    /* 6. check interrupt */
    if (m_interrupt_p->get_code() != interrupt::interrupt_code::NO_INTERRUPT)
      {
	switch (m_interrupt_p->get_code())
	  {
	  case interrupt::interrupt_code::USER_INTERRUPTED_FROM_MAIN_THREAD:
	  case interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD:
	  case interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD:
	  case interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD:
	  {
	    if (m_is_root_executor)
	      {
		if (m_interrupt_p->get_code() == interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD
		    || m_interrupt_p->get_code() == interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD)
		  {
		    /* The tran-index interrupt raised above for error propagation also interrupted the
		     * pl session (TT_WORKER hook in logtb_set_tran_index_interrupt). Left set, it poisons
		     * every later pl access of this session (session_get_pl_session rejects, new stacks are
		     * blocked) even after the failed query is gone. Clear it for px-internal errors only;
		     * a user cancel (USER_INTERRUPTED_*) must keep interrupting a surrounding SP chain. */
		    session_clear_pl_session_interrupt (thread_p);
		    m_cleared_px_error_interrupt = true;
		  }
	      }
	    std::lock_guard<std::mutex> lock (m_error_messages_p->m_mutex);
	    bool found_error = false;
	    cuberr::er_message *fallback_msg = nullptr;
	    for (auto *msg : m_error_messages_p->m_error_messages)
	      {
		if (msg->err_id != NO_ERROR)
		  {
		    if (msg->err_id != ER_INTERRUPTED)
		      {
			cuberr::context::get_thread_local_context ().get_current_error_level ().swap (*msg);
			found_error = true;
			break;
		      }
		    if (fallback_msg == nullptr)
		      {
			fallback_msg = msg;
		      }
		  }
	      }
	    if (!found_error && fallback_msg != nullptr)
	      {
		cuberr::context::get_thread_local_context ().get_current_error_level ().swap (*fallback_msg);
	      }
	    /* an error of a job raised the interrupt for the other jobs, which are done. A cancel stays set while an outer
	     * section is open, as in task_manager::clear_interrupt () */
	    if (m_is_root_executor && (found_error || !lock_group_has_open_section (thread_p->tran_index)))
	      {
		lock_group_clear_interrupt (thread_p, thread_p->tran_index);
	      }
	    err_code = ER_FAILED;
	  }
	  break;
	  case interrupt::interrupt_code::INST_NUM_SATISFIED:
	    assert (false);
	    break;
	  default:
	    break;
	  }
      }
    /* 8. merge stats */
    UINT64 old_fetches = 0, old_ioreads = 0, old_fetch_time = 0;
    if (m_on_trace)
      {
	old_fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
	old_ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
	old_fetch_time = perfmon_get_from_statistic (thread_p, PSTAT_PB_PAGE_FIX_ACQUIRE_TIME_10USEC)/1000;
      }

    pthread_mutex_lock (&thread_p->m_px_stats_mutex);
    {
      /* everything the jobs counted goes to this thread: the root's own array (drained below), or the job array
       * of the worker that runs this nested executor */
      std::lock_guard<std::mutex> lock (m_trace_context.m_mutex);
      if (m_trace_context.m_px_stats != nullptr)
	{
	  perfmon_add_values_to_local (thread_p, m_trace_context.m_px_stats);
	  memset (m_trace_context.m_px_stats, 0, perfmon_get_number_of_statistic_values () * sizeof (UINT64));
	}
    }
    pthread_mutex_unlock (&thread_p->m_px_stats_mutex);

    if (m_on_trace)
      {
	m_stats.fetches += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - old_fetches;
	m_stats.ioreads += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - old_ioreads;
	m_stats.fetch_time += perfmon_get_from_statistic (thread_p,
			      PSTAT_PB_PAGE_FIX_ACQUIRE_TIME_10USEC)/1000 - old_fetch_time;
      }

    if (m_is_root_executor && thread_p->m_uses_px_stats)
      {
	/* the root counted into its own array since make_parallel_query_executor_recursively (); all of it goes to
	 * the transaction's statistics */
	thread_p->m_uses_px_stats = false;
	perfmon_add_values_to_local (thread_p, thread_p->m_px_stats);
	perfmon_destroy_parallel_stats (thread_p);
      }

    if (m_on_trace)
      {
	tsc_getticks (&end_tick);
	tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
	TSC_ADD_TIMEVAL (m_stats.elapsed_time, tv_diff);
      }

    if (m_is_root_executor)
      {
	thread_p->m_px_orig_thread_entry = nullptr;
	thread_p->m_uses_px_stats = false;
      }
    return err_code;
  }
}

extern "C" {
  bool make_parallel_query_executor_recursively (THREAD_ENTRY *thread_p, xasl_node *xasl,
      parallel_query::worker_manager *worker_manager_p, int parallelism, xasl_state *xasl_state)
  {
    if (!xcache_uses_clones())
      {
	worker_manager_p->release_workers ();
	return false;
      }
    using namespace parallel_query_execute;
    query_executor *executor_p = NULL;
    bool on_trace = thread_p->on_trace;
    int estimated_jobs = 0;
#if !defined(NDEBUG)
    xasl_dump_with_id (xasl);
#endif
    thread_p->m_px_orig_thread_entry = thread_p;
    if (perfmon_parallel_stats_needed (thread_p))
      {
	perfmon_initialize_parallel_stats (thread_p);
      }
    std::function<bool (xasl_node *)> estimated_jobs_iter = [&estimated_jobs] (xasl_node *xasl_p) -> bool
    {
      int estimated_jobs_local = 0;
      if (!XASL_IS_FLAGED (xasl_p, XASL_NO_PARALLEL_SUBQUERY) && (xasl_p->type == BUILDLIST_PROC || xasl_p->type == BUILDVALUE_PROC || xasl_p->type == UNION_PROC
	  || xasl_p->type == INTERSECTION_PROC || xasl_p->type == DIFFERENCE_PROC || xasl_p->type == MERGELIST_PROC || xasl_p->type == HASHBUILD_PROC))
	{
	  for (xasl_node *xptr = xasl_p; xptr != NULL; xptr = xptr->scan_ptr)
	    {
	      for (xasl_node *aptr = xptr->aptr_list; aptr != NULL; aptr = aptr->next)
		{
		  /* SP/method-containing subqueries, CTEs, and HASHBUILD_PROC run inline on the main thread
		   * (parallel_query_execute::execute_job_internal preserves only xasl->list_id and destroys
		   * build_state on clear). */
		  if (!XASL_IS_FLAGED (aptr, XASL_NO_PARALLEL_SUBQUERY) && aptr->type != CTE_PROC
		      && aptr->type != HASHBUILD_PROC)
		    {
		      estimated_jobs_local++;
		    }
		}
	    }
	}
      if (estimated_jobs_local >= 2)
	{
	  estimated_jobs += estimated_jobs_local;
	}
      return true;
    };
    cubxasl::iterate_xasl_tree (xasl, estimated_jobs_iter, true);

    bool child_oom = false;
    std::function<bool (xasl_node *)> executor_iter = [thread_p, worker_manager_p,
						parallelism, estimated_jobs, &on_trace, &executor_p, &child_oom,
						xasl_state] (xasl_node *xasl_p) -> bool
    {
      xasl_p->is_px_job = false;
      if (xasl_p->px_executor == NULL && !XASL_IS_FLAGED (xasl_p, XASL_NO_PARALLEL_SUBQUERY) && (xasl_p->type == BUILDLIST_PROC || xasl_p->type == BUILDVALUE_PROC || xasl_p->type == UNION_PROC
	  || xasl_p->type == INTERSECTION_PROC || xasl_p->type == DIFFERENCE_PROC || xasl_p->type == MERGELIST_PROC || xasl_p->type == HASHBUILD_PROC))
	{
	  int aptr_cnts = 0;
	  for (xasl_node *xptr = xasl_p; xptr != NULL; xptr = xptr->scan_ptr)
	    {
	      for (xasl_node *aptr = xptr->aptr_list; aptr != NULL; aptr = aptr->next)
		{
		  if (!XASL_IS_FLAGED (aptr, XASL_LINK_TO_REGU_VARIABLE)
		      && !XASL_IS_FLAGED (aptr, XASL_NO_PARALLEL_SUBQUERY) && aptr->type != CTE_PROC
		      && aptr->type != HASHBUILD_PROC)
		    {
		      aptr_cnts++;
		      if (aptr_cnts > 1)
			{
			  break;
			}
		    }
		}
	    }
	  if (aptr_cnts > 1)
	    {
	      if (executor_p == NULL)
		{
		  executor_p = shmem_new_unlimited (SHMEM_ID_THREAD_MGR, query_executor, thread_p, worker_manager_p, parallelism,
						    estimated_jobs, on_trace, xasl_state);
		  xasl_p->px_executor = executor_p;
		  if (executor_p == NULL || !executor_p->is_valid ())
		    {
		      if (er_errid () == NO_ERROR)
			{
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (query_executor));
			}
		      return false;
		    }
		}
	      else
		{
		  xasl_p->px_executor = shmem_new_unlimited (SHMEM_ID_THREAD_MGR, query_executor, executor_p);
		  if (xasl_p->px_executor == NULL)
		    {
		      child_oom = true;
		      if (er_errid () == NO_ERROR)
			{
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (query_executor));
			}
		      return false;
		    }
		}
	    }
	}
      return true;
    };
    cubxasl::iterate_xasl_tree (xasl, executor_iter, true);
    if (!executor_p)
      {
	worker_manager_p->release_workers ();
	/* The px-stats routing armed above (m_px_orig_thread_entry + perfmon_initialize_parallel_stats)
	 * is normally torn down by the root executor's run_jobs (); on this no-executor fallback nobody
	 * runs it, and a leaked m_uses_px_stats makes every later perfmon read/write of this thread hit
	 * the orphaned px_stats array instead of the transaction's counters - the next statement's
	 * old/new trace snapshots then straddle two different counter sets and go negative. Nothing has
	 * executed yet, so there is nothing to drain: just disarm. */
	perfmon_destroy_parallel_stats (thread_p);
	thread_p->m_px_orig_thread_entry = nullptr;
	return false;
      }
    if (!executor_p->is_valid () || child_oom)
      {
	/* Destroy root and any allocated children and disarm px-stats routing cleanly. */
	delete_parallel_query_executors (xasl);
	perfmon_destroy_parallel_stats (thread_p);
	thread_p->m_px_orig_thread_entry = nullptr;
	return false;
      }
    return true;
  }

  /* the end of the statement: every executor make_parallel_query_executor_recursively () put in the tree goes, also
   * on a block the clear does not reach (a CTE part a job left XASL_INITIALIZED), so that the next execution of the
   * plan makes its own. The root goes first: it stops the statement's workers and waits for them, and a child shares
   * its queue, wake event and interrupt. */
  void delete_parallel_query_executors (xasl_node *xasl)
  {
    bool has_child = false;
    std::function<bool (xasl_node *)> delete_root = [&has_child] (xasl_node *xasl_p) -> bool
    {
      if (xasl_p->px_executor != NULL)
	{
	  if (xasl_p->px_executor->is_root_executor ())
	    {
	      shmem_delete (SHMEM_ID_THREAD_MGR, xasl_p->px_executor);
	      xasl_p->px_executor = NULL;
	    }
	  else
	    {
	      has_child = true;
	    }
	}
      return true;
    };
    cubxasl::iterate_xasl_tree (xasl, delete_root, true);
    if (!has_child)
      {
	return;
      }
    std::function<bool (xasl_node *)> delete_child = [] (xasl_node *xasl_p) -> bool
    {
      if (xasl_p->px_executor != NULL)
	{
	  shmem_delete (SHMEM_ID_THREAD_MGR, xasl_p->px_executor);
	  xasl_p->px_executor = NULL;
	}
      return true;
    };
    cubxasl::iterate_xasl_tree (xasl, delete_child, true);
  }
}