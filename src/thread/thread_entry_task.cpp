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
 * thread_entry_task.cpp - implementation of entry_task and entry_manager
 */

#include "thread_entry_task.hpp"

#include "error_manager.h"
#include "log_compress.h"
#include "log_impl.h"
#include "log_prior_inflight.hpp"
#include "perf_monitor.h"	/* pstat_Metadata, PSTAT_...*/
#include "porting.h"
#include "memory_segment.h"
#include "tde.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"

#include <cstring>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubthread
{

  entry &
  entry_manager::create_context (void)
  {
    entry &context = *get_manager ()->claim_entry ();

    // for backward compatibility
    context.register_id ();
    context.type = TT_WORKER;
#if defined (SERVER_MODE)
    context.m_status = entry::status::TS_RUN;
    context.shutdown = false;
    context.m_px_orig_thread_entry = NULL;
    context.m_uses_px_stats = false;
    context.m_px_stats = NULL;
#endif // SERVER_MODE

    context.get_error_context ().register_thread_local ();

    on_create (context);
    return context;
  }

  void
  entry_manager::retire_context (entry &context)
  {
    on_retire (context);

    tde_free_thread_cipher_ctx ();

    // clear error messages
    context.get_error_context ().deregister_thread_local ();

    assert (!context.m_pending_record_scratch.in_use);

    context.end_resource_tracks ();

    // todo: here we should do more operations to clear thread entry before being reused
    context.unregister_id ();
    context.tran_index = NULL_TRAN_INDEX;
    context.check_interrupt = true;
    context.wait_msecs_override = LK_WAIT_NOT_OVERRIDDEN;
    context.private_lru_index = -1;
    context.m_is_private_lru_enabled = false;
#if defined (SERVER_MODE)
    context.free_log_scratch ();
    workmem_heap_bind_account (context.private_heap_id, NULL);
    workmem_heap_release_all (context.private_heap_id);
    shmem_tcache_flush (context.shared_tcache);
    log_prior_chunk_close (context.log_chunk);
    log_prior_release_reserve (&context, false);
    context.m_status = entry::status::TS_FREE;
    context.resume_status = THREAD_RESUME_NONE;
    context.m_px_orig_thread_entry = NULL;
    perfmon_destroy_parallel_stats (&context);
    context.m_uses_px_stats = false;
#endif // SERVER_MODE

    get_manager ()->retire_entry (context);
  }

  void
  entry_manager::recycle_context (entry &context)
  {
    er_clear ();    // clear errors
    assert (!context.m_pending_record_scratch.in_use);
    assert (context.get_csect_hold_count () == 0);
    context.end_resource_tracks ();
    std::memset (&context.event_stats, 0, sizeof (context.event_stats));  // clear even stats
    context.tran_index = NULL_TRAN_INDEX;    // clear transaction ID
    // a task restores the waiting time override it set (see logtb_set_thread_wait_msecs); never pass one on
    assert (context.wait_msecs_override == LK_WAIT_NOT_OVERRIDDEN);
    context.wait_msecs_override = LK_WAIT_NOT_OVERRIDDEN;
    context.private_lru_index = -1;
#if defined (SERVER_MODE)
    static const int LOG_SCRATCH_KEEP_MAX = 32768;
    if (__builtin_expect (context.log_data_length > LOG_SCRATCH_KEEP_MAX
			  || (context.log_zip_undo != NULL && context.log_zip_undo->buf_size > LOG_SCRATCH_KEEP_MAX)
			  || (context.log_zip_redo != NULL && context.log_zip_redo->buf_size > LOG_SCRATCH_KEEP_MAX)
			  || (context.log_unzip_undo != NULL
			      && context.log_unzip_undo->buf_size > LOG_SCRATCH_KEEP_MAX),
			  0))
      {
	context.free_log_scratch ();
      }
    workmem_heap_clear (context.private_heap_id);
    workmem_heap_bind_account (context.private_heap_id, NULL);
    context.resume_status = THREAD_RESUME_NONE;
    context.shutdown = false;
    context.m_px_orig_thread_entry = NULL;
    perfmon_destroy_parallel_stats (&context);
    context.m_uses_px_stats = false;
#endif // SERVER_MODE

    /* Set clearly for safety.
     * In fact, it is processed in functions that call xlocator_fetch_all().
     */
    context._unload_parallel_process_idx = NO_UNLOAD_PARALLEL_PROCESSIING;
    context._unload_cnt_parallel_process = NO_UNLOAD_PARALLEL_PROCESSIING;

    on_recycle (context);
  }

  void
  entry_manager::trim_idle_context (entry &context)
  {
#if defined (SERVER_MODE)
    context.free_log_scratch ();
    shmem_tcache_flush (context.shared_tcache);
    log_prior_chunk_close (context.log_chunk);
    log_prior_release_reserve (&context, false);
#endif // SERVER_MODE
  }

  void
  entry_manager::trim_idle_workmem (entry &context)
  {
#if defined (SERVER_MODE)
    workmem_heap_trim_idle (context.private_heap_id);
#else
    (void) context;
#endif // SERVER_MODE
  }

  void
  entry_manager::stop_execution (entry &context)
  {
    context.shutdown = true;
  }

  void
  daemon_entry_manager::on_create (entry &context)
  {
    context.type = TT_DAEMON;
    context.tran_index = LOG_SYSTEM_TRAN_INDEX;

    on_daemon_create (context);
  }

  void
  daemon_entry_manager::on_retire (entry &context)
  {
#if defined (SERVER_MODE)
    context.m_status = entry::status::TS_DEAD;
    shmem_tcache_flush (context.shared_tcache);
#endif // SERVER_MODE

    context.unregister_id ();  // unregister thread ID

    on_daemon_retire (context);
  }

  system_worker_entry_manager::system_worker_entry_manager (thread_type a_thread_type)
    : m_thread_type { a_thread_type }
  {
  }

  void
  system_worker_entry_manager::on_create (entry &context)
  {
    context.type = m_thread_type;
    context.tran_index = LOG_SYSTEM_TRAN_INDEX;
  }

  void
  system_worker_entry_manager::on_recycle (entry &context)
  {
    // thread type is 'not' reset in the parent, checked here
    assert (context.type == m_thread_type);
    // transaction index is reset in parent
    context.tran_index = LOG_SYSTEM_TRAN_INDEX;
  }
} // namespace cubthread
