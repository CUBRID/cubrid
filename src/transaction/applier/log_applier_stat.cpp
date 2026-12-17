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
 * log_applier_stat.cpp - implementation of in-memory parallel apply statistics
 */

#include "config.h"

#include "log_applier_stat.hpp"
#include "log_applier_stat_internal.hpp"
#include "log_applier_clock.hpp"
#include "log_record.hpp"		/* LOG_COMMIT */

#include <assert.h>
#include <string.h>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined (SERVER_MODE)
LA_APPLY_STAT la_Apply_stat;
LA_WORKER_LIVE la_Worker_live[LA_MAX_WORKER_COUNT];
pthread_mutex_t la_Worker_live_lock = PTHREAD_MUTEX_INITIALIZER;
struct la_worker_live_seq la_Worker_live_seq[LA_MAX_WORKER_COUNT];
pthread_mutex_t la_Apply_stat_lock = PTHREAD_MUTEX_INITIALIZER;
#else /* !SERVER_MODE */
// *INDENT-OFF*
static la_run_module_part<la_stat_run_part> la_stat_run_part_registrar (LA_RUN_STAT);
// *INDENT-ON*
#endif /* SERVER_MODE */

/* the worker begins changing its own la_Worker_live entry: the sequence turns odd */
static void
la_stat_live_write_begin (int worker_idx)
{
  std::atomic<UINT64> *seq = &la_Worker_live_seq[worker_idx].seq;

  seq->store (seq->load (std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  std::atomic_thread_fence (std::memory_order_release);
}

/* the worker has changed its own la_Worker_live entry: the sequence turns even again */
static void
la_stat_live_write_end (int worker_idx)
{
  std::atomic<UINT64> *seq = &la_Worker_live_seq[worker_idx].seq;

  seq->store (seq->load (std::memory_order_relaxed) + 1, std::memory_order_release);
}

/*
 * la_stat_copy_worker_live() - copy one worker's live entry while the worker may be changing it
 *   worker_idx(in): the worker
 *   copy(out): an entry the worker had written completely
 */
void
la_stat_copy_worker_live (int worker_idx, LA_WORKER_LIVE *copy)
{
  std::atomic<UINT64> *seq = &la_Worker_live_seq[worker_idx].seq;
  UINT64 before, after;

  assert (worker_idx >= 0 && worker_idx < LA_MAX_WORKER_COUNT);

  do
    {
      before = seq->load (std::memory_order_acquire);
      *copy = la_Worker_live[worker_idx];
      std::atomic_thread_fence (std::memory_order_acquire);
      after = seq->load (std::memory_order_relaxed);
    }
  while ((before & 1) != 0 || before != after);
}

void
la_stat_account_concurrency (UINT64 now_ns)
{
  if (now_ns >= la_Apply_stat.last_concurrency_change_ns
      && la_Apply_stat.running_worker_count >= 0
      && la_Apply_stat.running_worker_count <= LA_MAX_WORKER_COUNT)
    {
      la_Apply_stat.concurrency_usec[la_Apply_stat.running_worker_count]
      += (now_ns - la_Apply_stat.last_concurrency_change_ns) / 1000ULL;
    }
  la_Apply_stat.last_concurrency_change_ns = now_ns;
}

/*
 * la_stat_reset() - start the statistics of an applier run from 0
 *
 * Note: called when an applier run starts, before any worker exists.
 */
void
la_stat_reset (void)
{
  memset (&la_Apply_stat, 0, sizeof (la_Apply_stat));
  la_Apply_stat.run_start_ns = la_monotonic_now_ns ();
  la_Apply_stat.last_concurrency_change_ns = la_Apply_stat.run_start_ns;
  LSA_SET_NULL (&la_Apply_stat.max_completed_lsa);

  pthread_mutex_lock (&la_Worker_live_lock);
  memset (la_Worker_live, 0, sizeof (la_Worker_live));
  pthread_mutex_unlock (&la_Worker_live_lock);
}

/*
 * la_stat_count_commit_read() - count a commit with replicated items read from the log
 */
void
la_stat_count_commit_read (void)
{
  pthread_mutex_lock (&la_Apply_stat_lock);
  la_Apply_stat.commit_read_count++;
  pthread_mutex_unlock (&la_Apply_stat_lock);
}

/*
 * la_stat_count_dispatch_direct() - count a commit handed to a worker as soon as it was read
 */
void
la_stat_count_dispatch_direct (void)
{
  pthread_mutex_lock (&la_Apply_stat_lock);
  la_Apply_stat.dispatch_direct_count++;
  pthread_mutex_unlock (&la_Apply_stat_lock);
}

/*
 * la_stat_count_dispatch_parked() - count a commit parked for dependency or task-queue capacity
 */
void
la_stat_count_dispatch_parked (void)
{
  pthread_mutex_lock (&la_Apply_stat_lock);
  la_Apply_stat.dispatch_parked_count++;
  pthread_mutex_unlock (&la_Apply_stat_lock);
}

void
la_stat_note_result_collected (const LA_RESULT *result)
{
  assert (result != NULL);

  pthread_mutex_lock (&la_Apply_stat_lock);
  la_Apply_stat.task_count++;

  if (result->pending_begin_ns != 0 && result->ready_ns >= result->pending_begin_ns)
    {
      la_Apply_stat.dependency_wait_count++;
      la_Apply_stat.dependency_wait_usec += (result->ready_ns - result->pending_begin_ns) / 1000ULL;
    }
  if (result->ready_ns != 0 && result->dequeue_ns >= result->ready_ns)
    {
      la_Apply_stat.worker_wait_count++;
      la_Apply_stat.worker_wait_usec += (result->dequeue_ns - result->ready_ns) / 1000ULL;
    }
  if (result->queue_enter_ns != 0 && result->dequeue_ns >= result->queue_enter_ns)
    {
      la_Apply_stat.queue_wait_usec += (result->dequeue_ns - result->queue_enter_ns) / 1000ULL;
    }
  if (result->apply_end_ns != 0 && result->collected_ns >= result->apply_end_ns)
    {
      la_Apply_stat.result_collect_wait_usec += (result->collected_ns - result->apply_end_ns) / 1000ULL;
    }
  if (result->created_ns != 0 && result->collected_ns >= result->created_ns)
    {
      la_Apply_stat.total_task_usec += (result->collected_ns - result->created_ns) / 1000ULL;
    }

  if (result->has_items)
    {
      la_Apply_stat.total_worker_busy_usec += result->busy_usec;
    }
  if (!LSA_ISNULL (&la_Apply_stat.max_completed_lsa)
      && LSA_LT (&result->commit_lsa, &la_Apply_stat.max_completed_lsa))
    {
      la_Apply_stat.out_of_order_completion_count++;
    }
  if (LSA_ISNULL (&la_Apply_stat.max_completed_lsa)
      || LSA_GT (&result->commit_lsa, &la_Apply_stat.max_completed_lsa))
    {
      LSA_COPY (&la_Apply_stat.max_completed_lsa, &result->commit_lsa);
    }
  pthread_mutex_unlock (&la_Apply_stat_lock);
}

/*
 * la_stat_worker_begin() - show a task with items as the worker's current task
 *   worker_idx(in): the worker
 *   task(in): the task it begins
 *   begin(in): when it began
 *   begin_ns(in): the same event on CLOCK_MONOTONIC
 */
void
la_stat_worker_begin (int worker_idx, const LA_TASK *task, const struct timeval *begin, UINT64 begin_ns)
{
  bool starts_applying;

  assert (worker_idx >= 0 && worker_idx < LA_MAX_WORKER_COUNT);

  /* only this worker writes its entry, so it reads its own flag without a lock; the shared lock is taken only when the
   * worker starts a busy stretch, not for every task of it */
  starts_applying = !la_Worker_live[worker_idx].applying;
  if (starts_applying)
    {
      pthread_mutex_lock (&la_Worker_live_lock);
      la_stat_account_concurrency (begin_ns);
      la_Apply_stat.running_worker_count++;
      la_Apply_stat.max_running_worker_count = MAX (la_Apply_stat.max_running_worker_count,
	  la_Apply_stat.running_worker_count);
    }

  la_stat_live_write_begin (worker_idx);
  la_Worker_live[worker_idx].applying = true;
  LSA_COPY (&la_Worker_live[worker_idx].commit_lsa, &task->commit_lsa);
  la_Worker_live[worker_idx].master_commit_time = task->log_record_time;
  la_Worker_live[worker_idx].since = *begin;
  la_stat_live_write_end (worker_idx);

  if (starts_applying)
    {
      pthread_mutex_unlock (&la_Worker_live_lock);
    }
}

/*
 * la_stat_worker_end() - the worker has no current task any more
 *   worker_idx(in): the worker
 *   end_ns(in): completion on CLOCK_MONOTONIC
 */
void
la_stat_worker_end (int worker_idx, UINT64 end_ns)
{
  assert (worker_idx >= 0 && worker_idx < LA_MAX_WORKER_COUNT);

  if (!la_Worker_live[worker_idx].applying)
    {
      return;
    }

  pthread_mutex_lock (&la_Worker_live_lock);
  la_stat_account_concurrency (end_ns);
  assert (la_Apply_stat.running_worker_count > 0);
  la_Apply_stat.running_worker_count--;
  la_stat_live_write_begin (worker_idx);
  la_Worker_live[worker_idx].applying = false;
  la_stat_live_write_end (worker_idx);
  pthread_mutex_unlock (&la_Worker_live_lock);
}

/*
 * la_stat_add_result() - add a retired task to its worker's statistics
 *   result(in): result of the retired task
 *
 * Note: an empty commit applies nothing and is not counted as the worker's work.
 */
void
la_stat_add_result (const LA_RESULT *result)
{
  LA_WORKER_STAT *worker;

  if (!result->has_items || result->worker_idx < 0 || result->worker_idx >= LA_MAX_WORKER_COUNT)
    {
      return;
    }

  pthread_mutex_lock (&la_Apply_stat_lock);
  worker = &la_Apply_stat.workers[result->worker_idx];
  worker->applied_task_count++;
  worker->applied_row_count += result->stats.insert_counter + result->stats.update_counter
			       + result->stats.delete_counter + result->stats.schema_counter;
  worker->busy_usec += result->busy_usec;
  if (result->queue_enter_ns != 0 && result->dequeue_ns >= result->queue_enter_ns)
    {
      worker->queue_wait_usec += (result->dequeue_ns - result->queue_enter_ns) / 1000ULL;
    }
  if (result->error != NO_ERROR || result->stats.last_error_code != NO_ERROR)
    {
      worker->error_count++;
    }

  /* A SYSOP fragment has no master COMMIT time; these fields track only LOG_COMMIT tasks. */
  if (result->rectype == LOG_COMMIT)
    {
      LSA_COPY (&worker->last_applied_commit_lsa, &result->commit_lsa);
      worker->last_applied_master_commit_time = result->log_record_time;
      worker->last_applied_time = result->apply_end_time;
    }

  if (result->stats.last_error_code != NO_ERROR)
    {
      worker->last_error_code = result->stats.last_error_code;
      worker->last_error_time = result->stats.last_error_time;
    }
  pthread_mutex_unlock (&la_Apply_stat_lock);
}

/*
 * la_stat_note_error() - count an item that failed to apply and remember it as the last error
 *   stats(in/out): the transaction's apply statistics
 *   error(in): the error code
 */
void
la_stat_note_error (LA_STATS *stats, int error)
{
  stats->fail_counter++;
  stats->last_error_code = error;
  stats->last_error_time = time (NULL);
}

