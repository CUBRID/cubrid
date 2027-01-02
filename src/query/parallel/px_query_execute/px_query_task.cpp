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
 * px_query_task.cpp
 */

#include "px_query_task.hpp"
#include "list_file.h"
#include "log_impl.h"
#include "page_buffer.h"
#include "perf_monitor.h"
#include "query_executor.h"
#include "scope_exit.hpp"
#include "memory_segment.h"
#include "session.h"

#if !defined(NDEBUG)
#include <unistd.h>
#include <sys/syscall.h>
#endif

#include "alloc_error.hpp"
#include "memory_private_allocator.hpp"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_query_execute
{
  /* not inline: the allocation macros of memory_wrapper.hpp do not work in a header */
  trace_context::~trace_context ()
  {
    if (m_px_stats != nullptr)
      {
#if defined (SERVER_MODE)
	(void) memseg_free (m_px_stats_heap_id, m_px_stats);
#else
	free (m_px_stats);
#endif
	m_px_stats = nullptr;
      }
  }

  task::task (THREAD_ENTRY *parent_thread_p, workmem_query_account_t *workmem_account, queue *job_execution_queue_p,
	      wake_event *wake_event_p, err_messages_with_lock *error_messages_p, interrupt *interrupt_p,
	      worker_manager *worker_manager_p)
    :m_args (parent_thread_p, workmem_account, job_execution_queue_p, wake_event_p, error_messages_p, interrupt_p,
	     worker_manager_p)
  {
  }
  task::~task()
  {
    m_args.m_worker_manager_p->pop_task ();
  }
  void task::execute (cubthread::entry &thread_ref)
  {
    init (thread_ref);
    /* run queued jobs; with none queued, sleep on the statement's wake event (the same wait as run_jobs ()) until
     * a push, or until the root's run_jobs () ended or a job raised the interrupt */
    try
      {
	while (!is_ended ())
	  {
	    job j;
	    if (m_args.m_job_execution_queue_p->try_pop (j))
	      {
		if (execute_job (thread_ref, j) != NO_ERROR)
		  {
		    m_args.m_wake_event_p->wake_all ();
		  }
		continue;
	      }
	    std::uint64_t seen_epoch = m_args.m_wake_event_p->get_epoch ();
	    if (is_ended ())
	      {
		break;
	      }
	    if (!m_args.m_job_execution_queue_p->is_empty ())
	      {
		continue;
	      }
	    m_args.m_wake_event_p->wait (seen_epoch);
	  }
      }
    catch (const std::bad_alloc &)
      {
	cubmem::ensure_out_of_memory_error ();
	m_args.m_error_messages_p->move_top_error_message_to_this ();
	m_args.m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	m_args.m_wake_event_p->wake_all ();
	pgbuf_unfix_all (&thread_ref);
      }
    end (thread_ref);
  }
  void task::retire()
  {
    shmem_delete (SHMEM_ID_THREAD_MGR, this);
  }

  void task::init (cubthread::entry &thread_ref)
  {
  }
  bool task::is_ended() const
  {
    return m_args.m_wake_event_p->is_workers_stopped()
	   || m_args.m_interrupt_p->get_code() != parallel_query::interrupt::interrupt_code::NO_INTERRUPT;
  }

  int task::execute_job (cubthread::entry &thread_ref, job &job)
  {
    int err_code = NO_ERROR;
    err_code = parallel_query_execute::execute_job_internal (&thread_ref, m_args.m_parent_thread_p,
	       m_args.m_workmem_account, job.m_xasl,
	       job.m_xasl_state,
	       m_args.m_error_messages_p, m_args.m_interrupt_p, job.m_join_context, job.m_trace_context);
    return err_code;
  }

  void task::end (cubthread::entry &thread_ref)
  {
  }

  int execute_job_internal (THREAD_ENTRY *cur_thread_p, THREAD_ENTRY *parent_thread_p,
			    workmem_query_account_t *workmem_account, XASL_NODE *xasl,
			    XASL_STATE *xasl_state, err_messages_with_lock *error_messages_p,
			    interrupt *interrupt_p, join_context *join_context_p, trace_context *trace_context_p)
  {
    int err_code = NO_ERROR;
    bool is_list_id_exists = false;
    bool is_on_root_thread = false;
    bool is_outer_worker = false;
    bool uses_px_stats = false;
    QFILE_LIST_ID list_id;
    UINT64 old_fetches = 0, old_ioreads = 0, old_fetch_time = 0;
    XASL_STATE *new_xasl_state;
    /* check interrupt */
    if (interrupt_p->get_code() != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	logtb_set_tran_index_interrupt (cur_thread_p, parent_thread_p->tran_index, true);
	join_context_p->sub_running_jobs();
	return ER_FAILED;
      }
    /* Constructed before mem_guard so sub_running_jobs () runs last on every exit path. */
    auto job_done_guard = make_scope_exit ([join_context_p] ()
    {
      join_context_p->sub_running_jobs ();
    });
    /* backup original values */
    css_conn_entry *conn_entry = cur_thread_p->conn_entry;
    int tran_index = cur_thread_p->tran_index;
    bool on_trace = cur_thread_p->on_trace;
    bool trace_plan_detail = cur_thread_p->trace_plan_detail;
    bool collect_stats = false;
    bool stats_merged = false;
    THREAD_ENTRY *px_orig_thread_entry = cur_thread_p->m_px_orig_thread_entry;
    UINT64 *px_stats = nullptr;
    uses_px_stats = cur_thread_p->m_uses_px_stats;
    /* set parent thread_entry values */
    cur_thread_p->conn_entry = parent_thread_p->conn_entry;
    cur_thread_p->tran_index = parent_thread_p->tran_index;
    cur_thread_p->on_trace = parent_thread_p->on_trace;
    cur_thread_p->trace_plan_detail = parent_thread_p->trace_plan_detail;
    cur_thread_p->m_px_orig_thread_entry = parent_thread_p;
    is_on_root_thread = cur_thread_p == parent_thread_p;
    is_outer_worker = !is_on_root_thread && px_orig_thread_entry == nullptr;
    workmem_worker_guard mem_guard ((!is_on_root_thread) ? cur_thread_p->private_heap_id : 0,
				    (!is_on_root_thread) ? workmem_account : nullptr,
				    (!is_on_root_thread) ? xasl_state->qctx : nullptr, is_outer_worker);
#if !defined (NDEBUG)
    if (is_outer_worker)
      {
	cur_thread_p->work = parent_thread_p->work;
	cur_thread_p->push_resource_tracks ();
      }
    auto track_guard = make_scope_exit ([cur_thread_p, is_outer_worker] ()
    {
      if (is_outer_worker)
	{
	  cur_thread_p->pop_resource_tracks ();
	}
    });
#endif // !NDEBUG
    new_xasl_state = nullptr;
    auto restore_guard = make_scope_exit ([&] ()
    {
      if (collect_stats && !stats_merged)
	{
	  pthread_mutex_lock (&cur_thread_p->m_px_stats_mutex);
	  perfmon_destroy_parallel_stats (cur_thread_p);
	  cur_thread_p->m_px_stats = px_stats;
	  pthread_mutex_unlock (&cur_thread_p->m_px_stats_mutex);
	}
      cur_thread_p->conn_entry = conn_entry;
      cur_thread_p->tran_index = tran_index;
      cur_thread_p->on_trace = on_trace;
      cur_thread_p->trace_plan_detail = trace_plan_detail;
      cur_thread_p->m_px_orig_thread_entry = px_orig_thread_entry;
      cur_thread_p->m_uses_px_stats = uses_px_stats;
      if (new_xasl_state != nullptr)
	{
	  qexec_free_xasl_state (cur_thread_p, new_xasl_state);
	  new_xasl_state = nullptr;
	}
    });
    /* job execution */
    /* a state copy that failed (no memory) fails the job as an execution error does */
    bool caught_bad_alloc = false;
    try
      {
	new_xasl_state = qexec_deep_copy_xasl_state (cur_thread_p, xasl_state);
	if (new_xasl_state == nullptr && er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	  }
	/* the job keeps its own statistics whenever anyone reads them, trace or not; they are handed over at its end */
	collect_stats = trace_context_p != nullptr && perfmon_parallel_stats_needed (cur_thread_p);
	if (collect_stats)
	  {
	    px_stats = cur_thread_p->m_px_stats;
	    cur_thread_p->m_px_stats = nullptr;
	    perfmon_initialize_parallel_stats (cur_thread_p);
	  }
#if !defined(NDEBUG)
	er_log_debug (ARG_FILE_LINE, "thread %8ld starts xasl : %3d",
		      syscall (SYS_gettid), xasl->header.id);
#endif
	err_code = new_xasl_state == nullptr ? ER_OUT_OF_VIRTUAL_MEMORY
		   : qexec_execute_mainblock (cur_thread_p, xasl, new_xasl_state, NULL);

	if (err_code == NO_ERROR && xasl->list_id && xasl->list_id->type_list.type_cnt > 0)
	  {
	    err_code = qfile_copy_list_id (&list_id, xasl->list_id, true, QFILE_MOVE_DEPENDENT);
	    if (err_code == NO_ERROR)
	      {
		is_list_id_exists = true;
		qfile_clear_list_id (xasl->list_id);
	      }
	  }
      }
    catch (const std::bad_alloc &)
      {
	err_code = cubmem::ensure_out_of_memory_error ();
	caught_bad_alloc = true;
      }

    /* check error */
    if (err_code != NO_ERROR)
      {
	bool dummy = false;
	/* read-only probe: consuming (clear=true) the one-shot tran flag here races with the
	 * sibling jobs' probes and the root executor's clear — a concurrent user cancel
	 * could be eaten by one failing job and mis-typed as ERROR_INTERRUPTED_* by the rest.
	 * The root executor is the only consumer: it clears the flag once in step 6 of run_jobs (), or
	 * in ~query_executor () for a px-internal error that run_jobs () did not clear. */
	bool is_interrupt = logtb_get_check_interrupt (cur_thread_p)
			    && logtb_is_interrupted_tran (cur_thread_p, false, &dummy, cur_thread_p->tran_index);
	/* logtb_set_tran_index_interrupt sets ER_INTERRUPTING with ER_NOTIFICATION_SEVERITY,
	 * so er_errid may return NO_ERROR in this case. */
	if (is_interrupt)
	  {
	    if (er_errid() != NO_ERROR)
	      {
		/* other thread set interrupt but error is not ER_INTERRUPTED */
	      }
	    else
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	      }
	  }
	if (workmem_account_ends_statement (workmem_account))
	  {
	    /* before the interrupt below, which would end a PL call around the statement as a cancelled one */
	    session_end_pl_call_for_workmem_limit (cur_thread_p, workmem_account_get_abort_bytes (workmem_account));
	  }
	err_code = error_messages_p->move_top_error_message_to_this();
	if (interrupt_p->get_code() == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    if (err_code == ER_INTERRUPTED)
	      {
		if (is_on_root_thread)
		  {
		    interrupt_p->set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_MAIN_THREAD);
		  }
		else
		  {
		    interrupt_p->set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
		  }
	      }
	    else
	      {
		if (is_on_root_thread)
		  {
		    interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
		  }
		else
		  {
		    interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
	      }
	  }
	logtb_set_tran_index_interrupt (cur_thread_p, cur_thread_p->tran_index, true);
      }
    /* clear contextual data */
#if !defined(NDEBUG)
    er_log_debug (ARG_FILE_LINE, "thread %8ld clears xasl : %p",
		  syscall (SYS_gettid), xasl);
#endif
    (void) qexec_clear_xasl_for_parallel_aptr (cur_thread_p, xasl, true);
    if (is_list_id_exists)
      {
	/* Transfer the saved descriptor back without allocating after error handling. */
	*xasl->list_id = list_id;
      }
    /* restore original values */
    if (collect_stats)
      {
	std::lock_guard<std::mutex> lock (trace_context_p->m_mutex);
	pthread_mutex_lock (&cur_thread_p->m_px_stats_mutex);
	/* everything this job counted (page fixes, SP calls, sorts, ...) */
	if (cur_thread_p->m_px_stats != nullptr)
	  {
	    if (trace_context_p->m_px_stats == nullptr)
	      {
		size_t bytes = (size_t) perfmon_get_number_of_statistic_values () * sizeof (UINT64);
#if defined (SERVER_MODE)
		trace_context_p->m_px_stats = (UINT64 *) memseg_alloc (trace_context_p->m_px_stats_heap_id, bytes);
#else
		trace_context_p->m_px_stats = (UINT64 *) malloc (bytes);
#endif
		if (trace_context_p->m_px_stats != nullptr)
		  {
		    memset (trace_context_p->m_px_stats, 0, bytes);
		  }
	      }
	    if (trace_context_p->m_px_stats != nullptr)
	      {
		perfmon_merge_values (trace_context_p->m_px_stats, cur_thread_p->m_px_stats);
	      }
	  }
	perfmon_destroy_parallel_stats (cur_thread_p);
	cur_thread_p->m_px_stats = px_stats;
	stats_merged = true;
	pthread_mutex_unlock (&cur_thread_p->m_px_stats_mutex);
      }
    cur_thread_p->conn_entry = conn_entry;
    cur_thread_p->tran_index = tran_index;
    cur_thread_p->on_trace = on_trace;
    cur_thread_p->trace_plan_detail = trace_plan_detail;
    cur_thread_p->m_px_orig_thread_entry = px_orig_thread_entry;
    cur_thread_p->m_uses_px_stats = uses_px_stats;
    if (new_xasl_state != nullptr)
      {
	qexec_free_xasl_state (cur_thread_p, new_xasl_state);
	new_xasl_state = nullptr;
      }
    if (caught_bad_alloc)
      {
	pgbuf_unfix_all (cur_thread_p);
      }
#if !defined(NDEBUG)
    er_log_debug (ARG_FILE_LINE, "thread %8ld ends xasl : %3d",
		  syscall (SYS_gettid), xasl->header.id);
#endif
    return err_code;
  }
}