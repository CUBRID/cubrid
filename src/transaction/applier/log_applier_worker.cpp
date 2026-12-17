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
 * log_applier_worker.cpp - implementation of parallel apply worker threads
 */

#include "config.h"

#include "log_applier_worker.hpp"
#include "log_applier.h"	/* LA_IS_FLUSH_ERROR */
#include "log_applier_task_queue.hpp"
#include "log_applier_gate.hpp"	/* la_gate_lsa_to_int */
#include "log_applier_clock.hpp"
#include "log_applier_result_queue.hpp"
#include "log_applier_debug.hpp"
#include "error_manager.h"
#include "error_context.hpp"
#include "db.h"
#include "locator_cl.h"
#include "trigger_manager.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <atomic>

#include "log_applier_run.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined (SERVER_MODE)
static pthread_mutex_t la_Worker_session_mutex = PTHREAD_MUTEX_INITIALIZER;	/* brings sessions up one at a time */
#endif /* !SERVER_MODE */

#if !defined (SERVER_MODE)
static LA_WORKER_CONFIG la_Worker_config;	/* copied at start; read by every worker thread */
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Worker_count = 0;	/* workers started */
#endif /* !SERVER_MODE */

/* workers that can take tasks. Set to the number started; a worker that cannot open its session or apply
 * context takes itself out. Only when the last one is gone does the applier stop. The coordinator waits until
 * every worker has started or failed (la_worker_wait_started) and then sends tasks only to the workers that
 * started, so fewer workers only cost parallelism, never correctness. */
#if !defined (SERVER_MODE)
static volatile INT32 la_Live_worker_count = 0;
#endif /* !SERVER_MODE */

/* how far each worker got in its startup; la_worker_wait_started waits until none is still starting */
typedef enum
{
  LA_WORKER_STARTING = 0,
  LA_WORKER_LIVE,
  LA_WORKER_START_FAILED
} LA_WORKER_START_STATE;

#if !defined (SERVER_MODE)
static pthread_mutex_t la_Worker_start_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static pthread_cond_t la_Worker_start_cond = PTHREAD_COND_INITIALIZER;	/* on CLOCK_MONOTONIC from la_worker_start */
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static LA_WORKER_START_STATE la_Worker_start_state[LA_MAX_WORKER_COUNT];
#endif /* !SERVER_MODE */

/* the commit interval in milliseconds: LA_WORKER_CONFIG.batch_max_msec at start, then what the coordinator adapts it
 * to (la_worker_set_commit_interval); read by every worker for its open transaction */
#if !defined (SERVER_MODE)
static std::atomic<int> la_Worker_commit_interval_msec (0);
#endif /* !SERVER_MODE */

#if defined (SERVER_MODE)
/* the module's part of the run of the applier the calling thread works for (log_applier_run.hpp) */
// *INDENT-OFF*
struct la_worker_run_part
{
  pthread_mutex_t la_Worker_session_mutex = PTHREAD_MUTEX_INITIALIZER;	/* brings sessions up one at a time */
  LA_WORKER_CONFIG la_Worker_config {};	/* copied at start; read by every worker thread */
  int la_Worker_count = 0;	/* workers started */
  volatile INT32 la_Live_worker_count = 0;
  pthread_mutex_t la_Worker_start_mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t la_Worker_start_cond = PTHREAD_COND_INITIALIZER;	/* on CLOCK_MONOTONIC from la_worker_start */
  LA_WORKER_START_STATE la_Worker_start_state[LA_MAX_WORKER_COUNT] {};
  std::atomic<int> la_Worker_commit_interval_msec {0};
};
// *INDENT-ON*
static la_run_module_part<la_worker_run_part> la_worker_run_part_registrar (LA_RUN_WORKER);
#define LA_THIS_PART LA_RUN_PART (la_worker_run_part, LA_RUN_WORKER)
#define la_Worker_session_mutex (LA_THIS_PART.la_Worker_session_mutex)
#define la_Worker_config (LA_THIS_PART.la_Worker_config)
#define la_Worker_count (LA_THIS_PART.la_Worker_count)
#define la_Live_worker_count (LA_THIS_PART.la_Live_worker_count)
#define la_Worker_start_mutex (LA_THIS_PART.la_Worker_start_mutex)
#define la_Worker_start_cond (LA_THIS_PART.la_Worker_start_cond)
#define la_Worker_start_state (LA_THIS_PART.la_Worker_start_state)
#define la_Worker_commit_interval_msec (LA_THIS_PART.la_Worker_commit_interval_msec)
#endif /* SERVER_MODE */

/* how often la_worker_wait_started looks at the shutdown request while a worker is still starting */
#define LA_WORKER_START_WAIT_MSEC 100

static void la_worker_init (LA_WORKER *worker, int index);
static void *la_worker_main (void *arg);
static int la_worker_run (LA_WORKER *worker, LA_APPLY_WORKER_CONTEXT *context, LA_RESULT *batch_results,
			  unsigned long long *worker_applied_item_count);
static void la_worker_startup_failed (const LA_WORKER *worker, const char *reason, int error);
static void la_worker_set_start_state (int index, LA_WORKER_START_STATE state);

/*
 * la_worker_batch_max_tasks() - the most tasks one worker keeps in an open transaction
 *   return: the limit, between LA_WORKER_BATCH_MIN_TASKS and LA_WORKER_BATCH_LIMIT_TASKS
 *   max_mem_size_mb(in): ha_apply_max_mem_size, in MB
 *   worker_count(in): number of workers
 *
 * Note: LA_WORKER_BATCH_MEM_PERCENT of the memory limit is shared by the workers' uncommitted tasks, each costing
 *       LA_WORKER_TASK_BOOKKEEPING_BYTES, after every worker's full task queue is counted in. The result is the
 *       per-worker limit the commit-order ring is sized with (LA_COMMIT_ORDER_CAPACITY), so the ring, the in-flight
 *       list, the result queue and the batches stay within that share. With the default 500 MB and one worker it is
 *       about 220,000 tasks, so the commit interval, not this limit, normally decides the commit.
 */
int
la_worker_batch_max_tasks (int max_mem_size_mb, int worker_count)
{
  UINT64 budget;
  UINT64 per_worker;

  assert (worker_count > 0);

  budget = (UINT64) MAX (max_mem_size_mb, 1) * ONE_M * LA_WORKER_BATCH_MEM_PERCENT / 100;
  per_worker = budget / LA_WORKER_TASK_BOOKKEEPING_BYTES / (UINT64) worker_count;
  if (per_worker < (UINT64) (LA_TASK_QUEUE_CAPACITY + LA_WORKER_BATCH_MIN_TASKS))
    {
      return LA_WORKER_BATCH_MIN_TASKS;
    }

  return (int) MIN (per_worker - LA_TASK_QUEUE_CAPACITY, (UINT64) LA_WORKER_BATCH_LIMIT_TASKS);
}

/*
 * la_read_ahead_item_budget_bytes() - the most bytes of items the coordinator keeps read ahead
 *   return: LA_READ_AHEAD_ITEM_MEM_PERCENT of the memory limit, in bytes
 *   max_mem_size_mb(in): ha_apply_max_mem_size, in MB
 *
 * Note: the items the coordinator has made and not freed yet are charged as it makes them, and it stops submitting
 *       units while they are over this (la_coordinator_wait_for_read_ahead_budget). See the shares of
 *       ha_apply_max_mem_size in log_applier_worker.hpp.
 */
UINT64
la_read_ahead_item_budget_bytes (int max_mem_size_mb)
{
  return (UINT64) MAX (max_mem_size_mb, 1) * ONE_M * LA_READ_AHEAD_ITEM_MEM_PERCENT / 100;
}

/*
 * la_worker_start() - reset the worker slots and start one thread per slot
 *   return: NO_ERROR, or ER_FAILED when a thread cannot be created
 *   workers(out): worker slots to start
 *   count(in): number of slots
 *   config(in): what every worker needs: buffer sizes, trace level and the applier's callbacks
 *
 * Note:
 *   Returns without waiting for the workers to open their sessions. Before it hands out the first task, the
 *   caller waits with la_worker_wait_started and gives tasks only to the workers that started; a worker that
 *   cannot start steps out on its own (la_worker_startup_failed), so fewer workers only cost parallelism.
 *   On failure the threads already started keep running; they are marked started, so the caller's
 *   shutdown path still joins them through la_worker_join.
 */
int
la_worker_start (LA_WORKER *workers, int count, const LA_WORKER_CONFIG *config)
{
  int i;

  assert (workers != NULL && config != NULL);
  assert (config->run_task != NULL && config->commit_batch != NULL && config->abort_batch != NULL
	  && config->request_shutdown != NULL && config->shutdown_requested != NULL && config->end_context != NULL);
  assert (config->batch_max_msec > 0);
  assert (config->batch_max_tasks > 0);
  assert (count > 0 && count <= LA_MAX_WORKER_COUNT);

  la_Worker_config = *config;
  la_Worker_commit_interval_msec.store (config->batch_max_msec);
  la_Worker_count = count;
  la_Live_worker_count = count;

  /* no worker thread exists yet, so nothing waits on the condition while it is set up again */
  (void) pthread_cond_destroy (&la_Worker_start_cond);
  la_cond_init_monotonic (&la_Worker_start_cond);

  pthread_mutex_lock (&la_Worker_start_mutex);
  for (i = 0; i < count; i++)
    {
      la_Worker_start_state[i] = LA_WORKER_STARTING;
    }
  pthread_mutex_unlock (&la_Worker_start_mutex);

  for (i = 0; i < count; i++)
    {
      assert (workers[i].started == false);

      la_worker_init (&workers[i], i);

      if (LA_THREAD_CREATE (&workers[i].tid, la_worker_main, &workers[i]) != 0)
	{
	  return ER_FAILED;
	}

      workers[i].started = true;
    }

  return NO_ERROR;
}

/*
 * la_worker_wait_started() - wait until every started worker has either started or failed to start
 *   return: NO_ERROR, ER_HA_GENERIC_ERROR when no worker started, or ER_INTERRUPTED when the applier is
 *           shutting down
 *   workers(in): worker slots passed to la_worker_start
 *   count(in): number of slots
 *   live(out): indexes of the workers that started, in increasing order; at least count entries
 *   live_count(out): number of entries in live
 *
 * Note:
 *   A worker has started once its session and apply context are open and it is about to take tasks. A task
 *   given to a worker that failed to start would never be taken, and the tasks after it would wait for it
 *   forever, so the caller must hand out no task before this returns and then only to the workers in live.
 *   A worker that is still opening its session may wait for the server, so the shutdown request is checked
 *   every LA_WORKER_START_WAIT_MSEC; the caller then stops the applier as for any other startup error.
 */
int
la_worker_wait_started (const LA_WORKER *workers, int count, int *live, int *live_count)
{
  int starting;
  int i;

  assert (workers != NULL && live != NULL && live_count != NULL);
  assert (count > 0 && count <= LA_MAX_WORKER_COUNT);

  *live_count = 0;

  pthread_mutex_lock (&la_Worker_start_mutex);
  while (true)
    {
      struct timespec abstime;

      starting = 0;
      for (i = 0; i < count; i++)
	{
	  if (workers[i].started && la_Worker_start_state[i] == LA_WORKER_STARTING)
	    {
	      starting++;
	    }
	}
      if (starting == 0)
	{
	  break;
	}

      if (la_Worker_config.shutdown_requested ())
	{
	  pthread_mutex_unlock (&la_Worker_start_mutex);
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	  return ER_INTERRUPTED;
	}

      la_monotonic_deadline ((UINT64) LA_WORKER_START_WAIT_MSEC * 1000000ULL, &abstime);
      (void) pthread_cond_timedwait (&la_Worker_start_cond, &la_Worker_start_mutex, &abstime);
    }

  for (i = 0; i < count; i++)
    {
      if (workers[i].started && la_Worker_start_state[i] == LA_WORKER_LIVE)
	{
	  live[ (*live_count)++] = i;
	}
    }
  pthread_mutex_unlock (&la_Worker_start_mutex);

  if (*live_count == 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "no apply worker could start");
      return ER_HA_GENERIC_ERROR;
    }

  return NO_ERROR;
}

/*
 * la_worker_set_start_state() - record how far a worker got in its startup and wake la_worker_wait_started
 *   index(in): the worker's slot number
 *   state(in): LA_WORKER_LIVE or LA_WORKER_START_FAILED
 */
static void
la_worker_set_start_state (int index, LA_WORKER_START_STATE state)
{
  assert (index >= 0 && index < LA_MAX_WORKER_COUNT);

  pthread_mutex_lock (&la_Worker_start_mutex);
  la_Worker_start_state[index] = state;
  pthread_cond_broadcast (&la_Worker_start_cond);
  pthread_mutex_unlock (&la_Worker_start_mutex);
}

/*
 * la_worker_join() - wait for every started worker thread to exit
 *   workers(in/out): worker slots; slots that were never started are left alone
 *   count(in): number of slots
 */
void
la_worker_join (LA_WORKER *workers, int count)
{
  int i;

  assert (workers != NULL);

  for (i = 0; i < count; i++)
    {
      if (workers[i].started == false)
	{
	  continue;
	}

      pthread_join (workers[i].tid, NULL);
      workers[i].started = false;
    }
}

/*
 * la_worker_start_session() - open the calling worker thread's own client connection
 *   return: NO_ERROR or the error from db_restart_sub
 *   session(out): session state of the worker
 *   sub_index(in): sub-client index, the worker's slot number
 *
 * Note:
 *   db_restart_sub leaves trigger initialization out, so the worker sets triggers up and then
 *   disables them itself; replication must not fire triggers again on the slave.
 */
int
la_worker_start_session (LA_WORKER_SESSION *session, int sub_index)
{
  int error = NO_ERROR;

  assert (session != NULL);

  pthread_mutex_lock (&la_Worker_session_mutex);

#if defined(CS_MODE) && defined(MULTI_CONN_TO_A_SERVER)
  memset (session, 0, sizeof (*session));

  /* db_shutdown_sub must follow db_restart_sub whether it succeeds or not: a failed restart keeps the
   * thread's error context so that the caller can report the error, and only db_shutdown_sub releases it */
  session->client_context_started = true;

  error = db_restart_sub (sub_index);
  if (error != NO_ERROR)
    {
      pthread_mutex_unlock (&la_Worker_session_mutex);
      return error;
    }

  tr_init ();
  (void) db_disable_trigger ();
#elif defined (SERVER_MODE)
  /* a session of the server of its own, as the applier's coordinator has; its client boot sets triggers up */
  memset (session, 0, sizeof (*session));
  session->client_context_started = true;

  error = la_run_session_begin (sub_index);
  if (error != NO_ERROR)
    {
      pthread_mutex_unlock (&la_Worker_session_mutex);
      return error;
    }

  (void) db_disable_trigger ();
#endif

  __gv_loc_repl.ws_init_repl_objs ();

  pthread_mutex_unlock (&la_Worker_session_mutex);

  return error;
}

/*
 * la_worker_end_session() - close the calling worker thread's client connection
 *   session(in/out): session state of the worker
 */
void
la_worker_end_session (LA_WORKER_SESSION *session)
{
  assert (session != NULL);

  __gv_loc_repl.ws_clear_all_repl_objs ();
  __gv_loc_repl.ws_clear_all_repl_errors_of_error_link ();

#if defined(CS_MODE) && defined(MULTI_CONN_TO_A_SERVER)
  if (session->client_context_started)
    {
      (void) db_shutdown_sub ();
      session->client_context_started = false;
    }
#elif defined (SERVER_MODE)
  if (session->client_context_started)
    {
      la_run_session_end ();
      session->client_context_started = false;
    }
#endif
}

/*
 * la_worker_init() - reset a worker slot before its thread starts
 *   worker(out): worker slot to reset
 *   index(in): slot number in the worker array
 */
static void
la_worker_init (LA_WORKER *worker, int index)
{
  memset (worker, 0, sizeof (*worker));
  worker->index = index;
}

/*
 * la_worker_main() - thread body of one worker: open the session and context, run the task loop, clean up
 *   arg(in): the worker's slot (LA_WORKER *)
 *
 * Note:
 *   A startup failure takes this worker out of the pool and the thread exits; the others keep
 *   applying. An apply failure asks the whole applier to stop.
 */
static void *
la_worker_main (void *arg)
{
  LA_WORKER *worker = (LA_WORKER *) arg;
  LA_WORKER_SESSION session;
  LA_APPLY_WORKER_CONTEXT worker_context;
#if !defined (SERVER_MODE) && (!defined(CS_MODE) || !defined(MULTI_CONN_TO_A_SERVER))
  cuberr::context *er_context_p = NULL;
#endif
  bool session_started = false;
  bool worker_context_started = false;
  LA_RESULT *batch_results = NULL;
  int error = NO_ERROR;
  unsigned long long worker_applied_item_count = 0;
  const char *exit_reason = "normal_shutdown";

#if !defined (SERVER_MODE) && (!defined(CS_MODE) || !defined(MULTI_CONN_TO_A_SERVER))
  /* with sub-clients, db_restart_sub creates and registers this thread's error context, and db_shutdown_sub
   * destroys it; a second one registered here would collide with it. In the server the thread entry has it. */
  er_context_p = new cuberr::context ();
  er_context_p->register_thread_local ();
#endif

  error = la_worker_start_session (&session, worker->index);

  /* closed at the end even when it failed to start; until then the failed sub-client keeps the error context
   * the failure is reported through */
  session_started = true;

  if (error != NO_ERROR)
    {
      exit_reason = "start_session_failed";
      la_worker_startup_failed (worker, exit_reason, error);
      goto end;
    }

  /* allocated before the worker counts as started: a failure takes this worker out of the pool, as the failures
   * above do, instead of stopping the applier */
  batch_results = (LA_RESULT *) malloc (sizeof (LA_RESULT) * la_Worker_config.batch_max_tasks);
  if (batch_results == NULL)
    {
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, sizeof (LA_RESULT) * la_Worker_config.batch_max_tasks);
      exit_reason = "batch_alloc_failed";
      la_worker_startup_failed (worker, exit_reason, error);
      goto end;
    }

  error = la_worker_context_init (&worker_context, la_Worker_config.db_page_size, la_Worker_config.recdes_pool_size);
  if (error != NO_ERROR)
    {
      exit_reason = "worker_context_init_failed";
      la_worker_startup_failed (worker, exit_reason, error);
      goto end;
    }

  worker_context.worker_idx = worker->index;
  worker_context_started = true;
#if defined (SERVER_MODE)
  /* the record pool counts toward the applier's memory limit from now, not from the first batch */
  la_run_publish_session_bytes ((size_t) worker_context.recdes_pool.num_recdes
				* (size_t) worker_context.recdes_pool.db_page_size);
#endif /* SERVER_MODE */

  la_worker_set_start_state (worker->index, LA_WORKER_LIVE);

  error = la_worker_run (worker, &worker_context, batch_results, &worker_applied_item_count);
  if (error != NO_ERROR)
    {
      exit_reason = "apply_failed";
      la_Worker_config.request_shutdown (error);
    }

end:
  er_log_debug (ARG_FILE_LINE, "ws_worker exit worker=%d reason=%s error=%d applied=%llu\n",
		worker->index, exit_reason, error, worker_applied_item_count);

  if (worker_context_started)
    {
      la_Worker_config.end_context (&worker_context);
      la_worker_context_final (&worker_context);
    }

  if (session_started)
    {
      la_worker_end_session (&session);
    }

  if (batch_results != NULL)
    {
      free_and_init (batch_results);
    }

  /* The locator area cache is one per process and shared by every worker; it is released once by the
   * client finalization after all workers have been joined. */

#if !defined (SERVER_MODE) && (!defined(CS_MODE) || !defined(MULTI_CONN_TO_A_SERVER))
  er_context_p->deregister_thread_local ();
  delete er_context_p;
#endif

  return NULL;
}

/* tasks a worker takes from its queue under one lock; the queue lock is shared with the coordinator's pushes */
#define LA_WORKER_TAKE_MAX_TASKS 64

/* tasks a worker has applied into its open slave transaction and not committed yet */
typedef struct la_worker_batch LA_WORKER_BATCH;
struct la_worker_batch
{
  LA_RESULT *results;		/* LA_WORKER_CONFIG.batch_max_tasks slots, in the order the tasks were taken */
  int count;
  UINT64 begin_ns;		/* when the first of them was applied */
  UINT64 commit_request_seq;	/* the commit requests made up to this number are answered for this batch: when its
				 * first task entered the queue, or the worker's last commit if that is later */
  UINT64 answered_request_seq;	/* la_task_queue_get_commit_request_seq when the worker's last commit began; that
				 * commit answered every request made up to then */
  std::int64_t first_pos;	/* the earliest position (la_gate_lsa_to_int) of the tasks in the batch; a request
				 * for this worker up to a position before it does not concern the batch */
};

/*
 * la_worker_set_commit_interval() - set the interval the workers commit their open transactions at
 *   msec(in): the interval; the coordinator adapts it to the apply delay as the serial applier does
 *
 * Note: called by the coordinator. A shorter interval wakes the workers waiting on an empty queue, so a transaction
 *       held for the longer one is committed by the new deadline.
 */
void
la_worker_set_commit_interval (int msec)
{
  int old_msec = la_Worker_commit_interval_msec.exchange (MAX (msec, 0));

  if (msec < old_msec)
    {
      la_task_queue_wake_holding ();
    }
}

/*
 * la_worker_batch_deadline_ns() - when the open batch is due for its commit
 *   return: monotonic nanoseconds
 *   batch(in): the open batch
 */
static UINT64
la_worker_batch_deadline_ns (const LA_WORKER_BATCH *batch)
{
  return batch->begin_ns + (UINT64) la_Worker_commit_interval_msec.load () * 1000000ULL;
}

/*
 * la_worker_empty_hold_nsec() - how long an open batch may wait on an empty queue before it is committed
 *   return: nanoseconds to wait for another task, 0 to commit now
 *   batch(in): the open batch
 */
static UINT64
la_worker_empty_hold_nsec (const LA_WORKER_BATCH *batch)
{
  UINT64 now_ns = la_monotonic_now_ns ();
  UINT64 deadline_ns = la_worker_batch_deadline_ns (batch);

  return (now_ns < deadline_ns) ? deadline_ns - now_ns : 0;
}

/*
 * la_worker_commit_and_report() - commit the worker's open slave transaction and hand back the results of its tasks
 *   return: NO_ERROR, or the commit error
 *   context(in): the worker's apply context
 *   batch(in/out): the uncommitted tasks; empty on return
 *   worker_applied_item_count(in): items this worker has applied so far
 *   queue_closed(out): the result queue shut down while the results were handed back
 *
 * Note:
 *   Results go back only after the commit, so no task is completed while the slave could still lose it; the
 *   commit time counts as busy time of the last task. A failed commit reports the first task with the error and
 *   stops the worker; a restart applies them all again. Results the closed result queue cannot take are dropped:
 *   their changes and markers are committed, so a restart skips them.
 */
static int
la_worker_commit_and_report (LA_APPLY_WORKER_CONTEXT *context, LA_WORKER_BATCH *batch,
			     unsigned long long worker_applied_item_count, bool *queue_closed)
{
  UINT64 commit_begin_ns;
  UINT64 commit_end_ns;
  int error;
  int pushed;

  assert (batch->count > 0);

  *queue_closed = false;

  if (la_Worker_config.idle != NULL)
    {
      la_Worker_config.idle (context);
    }

  /* this commit answers every commit request made so far (see LA_WORKER_BATCH.answered_request_seq) */
  batch->answered_request_seq = la_task_queue_get_commit_request_seq ();
  commit_begin_ns = la_monotonic_now_ns ();
  error = la_Worker_config.commit_batch (context, batch->count, worker_applied_item_count, batch->results);
  if (error != NO_ERROR)
    {
      batch->results[0].error = error;
      (void) la_result_queue_push (&batch->results[0]);
      batch->count = 0;
      return error;
    }

  commit_end_ns = la_monotonic_now_ns ();
  if (commit_end_ns >= commit_begin_ns)
    {
      batch->results[batch->count - 1].busy_usec += (commit_end_ns - commit_begin_ns) / 1000ULL;
    }

  if (la_result_queue_push_many (batch->results, batch->count, &pushed) != NO_ERROR)
    {
      /* the result queue shuts down only when the coordinator stops the workers */
      *queue_closed = true;
    }

  batch->count = 0;

  return NO_ERROR;
}

/*
 * la_worker_run() - take tasks from the task queue, apply them and hand their results back until shutdown
 *   return: NO_ERROR when a queue shuts down, or the error that stopped the worker
 *   worker(in/out): the calling worker; busy is set while a task is in hand
 *   context(in/out): the worker's apply context
 *   batch_results(in): LA_WORKER_CONFIG.batch_max_tasks result slots for the open batch, allocated by la_worker_main
 *   worker_applied_item_count(in/out): items this worker has applied so far
 *
 * Note:
 *   The worker applies the tasks it takes into one open slave transaction and commits them together when
 *   it has been open for the commit interval (la_worker_set_commit_interval), whether or not more tasks are queued,
 *   or when it holds batch_max_tasks of them. Each task's marker is in the
 *   same transaction as its changes, so a restart skips exactly the tasks that were committed. A task with a
 *   statement item is applied in a transaction of its own: the statement takes la_sql_compile_mutex, and the
 *   worker must not hold a lock of another task then (see la_sql_compile_mutex in log_applier.c).
 *
 *   Returns when either queue shuts down. Tasks not committed then are rolled back and results that cannot
 *   be queued are dropped; they were never retired, so the restart point stays behind them.
 *
 *   Any error stops the worker, as it stops the serial applier. A failed task rolls back the whole open
 *   transaction, so the tasks taken before it in that transaction are undone too. The first task of the
 *   transaction is reported with the error and the others not at all, so none of them is retired and a restart
 *   applies them again in order. Going on would let a later task commit while an earlier one was undone.
 */
static int
la_worker_run (LA_WORKER *worker, LA_APPLY_WORKER_CONTEXT *context, LA_RESULT *batch_results,
	       unsigned long long *worker_applied_item_count)
{
  int trace_level = la_Worker_config.trace_level;
  LA_WORKER_BATCH batch;
  LA_TASK taken[LA_WORKER_TAKE_MAX_TASKS];	/* taken from the queue at once, applied from taken_next on */
  int taken_count;
  int taken_next;
  UINT64 taken_ns;
  UINT64 next_begin_ns;
  bool queue_closed = false;
  bool limit_noted = false;	/* the memory bound ended a transaction once already; logged only the first time */
  int error = NO_ERROR;

  batch.results = batch_results;
  batch.count = 0;
  batch.begin_ns = 0;
  batch.commit_request_seq = 0;
  batch.answered_request_seq = 0;
  batch.first_pos = INT64_MAX;
  taken_count = 0;
  taken_next = 0;
  /* clock readings shared by the tasks taken together: when they were taken, and where the next one starts (the end
   * of the one before it, or 0 after a commit, whose time must not count as the next task's) */
  taken_ns = 0;
  next_begin_ns = 0;

  while (true)
    {
      LA_TASK *task;
      LA_RESULT *result;
      struct timeval task_begin;
      bool trace_task;
      std::int64_t task_pos;
      std::int64_t request_pos;

      if (taken_next == taken_count)
	{
	  if (la_Worker_config.idle != NULL)
	    {
	      la_Worker_config.idle (context);
	    }

	  /* take every task waiting in the queue at once; they are applied in order below */
	  taken_next = 0;
	  if (batch.count > 0)
	    {
	      /* read before the hold is decided, so a wakeup sent after the decision ends the hold */
	      UINT64 wake_seq = la_task_queue_get_wake_seq ((int) context->worker_idx);
	      /* the coordinator waits for commits, or has read all of the log: do not hold the transaction once the
	       * queue is empty */
	      /* a request for this worker covers the batch when it asks up to a task the batch holds; the queue is
	       * empty, so every task up to that position that came to this worker is applied */
	      std::int64_t asked_pos = la_task_queue_get_commit_request_pos ((int) context->worker_idx);
	      bool commit_requested = (la_task_queue_get_commit_request_seq () != batch.commit_request_seq
				       || la_task_queue_is_caught_up () || asked_pos >= batch.first_pos);
	      UINT64 hold_nsec = commit_requested ? 0 : la_worker_empty_hold_nsec (&batch);

	      if (la_task_queue_pop_many (taken, LA_WORKER_TAKE_MAX_TASKS, &taken_count, context->worker_idx, false,
					  hold_nsec, wake_seq) != NO_ERROR)
		{
		  break;
		}

	      if (taken_count == 0)
		{
		  if (!commit_requested && la_monotonic_now_ns () < la_worker_batch_deadline_ns (&batch))
		    {
		      /* woken before its deadline by a shorter commit interval or a commit request: decide again */
		      continue;
		    }

		  /* nothing came during the interval, or the coordinator asked: commit rather than hold their locks */
		  error = la_worker_commit_and_report (context, &batch, *worker_applied_item_count, &queue_closed);
		  next_begin_ns = 0;
		  if (error != NO_ERROR || queue_closed)
		    {
		      break;
		    }
		  continue;
		}
	    }
	  else if (la_task_queue_pop_many (taken, LA_WORKER_TAKE_MAX_TASKS, &taken_count, context->worker_idx, true, 0,
					   0) != NO_ERROR)
	    {
	      break;
	    }
	}

      if (taken_next == 0)
	{
	  taken_ns = la_monotonic_now_ns ();
	  next_begin_ns = taken_ns;
	}
      task = &taken[taken_next++];

      worker->busy = true;

      /* A request for this worker alone asks it to commit the tasks up to a position, for parked tasks that wait for
       * them. It is answered before the first task past that position, not after it: that task does not concern the
       * parked ones and may take long to apply, and they would wait for it. */
      task_pos = la_gate_lsa_to_int (&task->commit_lsa);
      request_pos = la_task_queue_get_commit_request_pos ((int) context->worker_idx);
      if (batch.count > 0 && request_pos >= batch.first_pos && task_pos > request_pos)
	{
	  error = la_worker_commit_and_report (context, &batch, *worker_applied_item_count, &queue_closed);
	  next_begin_ns = 0;
	  if (error != NO_ERROR || queue_closed)
	    {
	      /* the task taken is dropped with the queued ones; it was never retired */
	      break;
	    }
	}

      if (task->has_statement && batch.count > 0)
	{
	  error = la_worker_commit_and_report (context, &batch, *worker_applied_item_count, &queue_closed);
	  next_begin_ns = 0;
	  if (error != NO_ERROR || queue_closed)
	    {
	      /* the task taken is dropped with the queued ones; it was never retired */
	      break;
	    }
	}

      /* the result is built in its slot of the batch, so taking it into the batch needs no copy */
      result = &batch.results[batch.count];
      la_result_init (result, task, context->worker_idx);
      result->dequeue_ns = taken_ns;

      /* A task without replicated items (an empty commit) is not traced: it applies nothing and would only
       * add lines. */
      trace_task = (trace_level >= 1 && task->has_items);

      if (trace_task)
	{
	  LA_TIME_BEGIN (task_begin);
	  LA_WSET_TRACE_IF (trace_task,
			    "worker apply begin trid=%d commit_lsa=%lld|%d type=%d worker=%zu dispatch=%llu\n",
			    task->tranid, LSA_AS_ARGS (&task->commit_lsa), task->rectype,
			    (size_t) context->worker_idx, (unsigned long long) task->dispatch_seq);
	}

      result->apply_begin_ns = (next_begin_ns != 0) ? next_begin_ns : la_monotonic_now_ns ();
      la_Worker_config.run_task (context, task, trace_level, worker_applied_item_count, result);
      next_begin_ns = result->apply_end_ns;

      if (trace_task)
	{
	  UINT64 elapsed_usec = 0;
	  /* the table is named only when the transaction touched exactly one; otherwise trid identifies it */
	  const char *class_name = (la_Worker_config.task_class != NULL) ? la_Worker_config.task_class () : NULL;
	  bool one_class = (class_name != NULL);

	  LA_TIME_ACCUM_USEC (task_begin, elapsed_usec);
	  LA_WSET_TRACE_IF (trace_task,
			    "worker apply done trid=%d commit_lsa=%lld|%d type=%d worker=%zu dispatch=%llu "
			    "error=%d elapsed_usec=%llu batch=%d%s%s\n",
			    task->tranid, LSA_AS_ARGS (&task->commit_lsa),
			    task->rectype, (size_t) context->worker_idx, (unsigned long long) task->dispatch_seq,
			    result->error,
			    (unsigned long long) elapsed_usec, batch.count + 1, one_class ? " class=" : "",
			    one_class ? class_name : "");
	}

      if (result->error != NO_ERROR)
	{
	  /* run_task rolled back the open transaction, the tasks taken before this one included */
	  if (batch.count > 0)
	    {
	      char buf[256];

	      /* The error goes back under the first task of the batch, the one retire reaches first; that result
	       * names another transaction, so log the one that failed. */
	      snprintf (buf, sizeof (buf), "apply worker %d: transaction %d (commit %lld|%d) failed with error %d; "
			"the %d tasks before it in the same slave transaction were rolled back with it",
			context->worker_idx, task->tranid, (long long) task->commit_lsa.pageid,
			(int) task->commit_lsa.offset, result->error, batch.count);
	      er_stack_push ();
	      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buf);
	      er_stack_pop ();

	      batch.results[0].error = result->error;
	      (void) la_result_queue_push (&batch.results[0]);
	      batch.count = 0;
	    }
	  else
	    {
	      (void) la_result_queue_push (result);
	    }
	  worker->busy = false;
	  error = result->error;
	  break;
	}

      if (batch.count == 0)
	{
	  batch.begin_ns = result->apply_begin_ns;
	  /* The request number when the task was queued, not now. The coordinator asks for commits as soon as it
	   * parks a task behind ones it has just queued, often before a worker takes them; read now, that request
	   * would count as already answered, and the batch would stay open to the end of the commit interval. A
	   * request the worker's last commit answered does not count again: tasks queued before it would otherwise
	   * each open a batch that is committed after one task. */
	  batch.commit_request_seq = MAX (task->commit_request_seq, batch.answered_request_seq);
	  batch.first_pos = INT64_MAX;
	}
      batch.first_pos = MIN (batch.first_pos, task_pos);
      batch.count++;

      worker->busy = false;

      if (batch.count >= la_Worker_config.batch_max_tasks && !limit_noted)
	{
	  char buf[256];

	  /* the commit interval should come first; reaching the memory bound means ha_apply_max_mem_size is small
	   * for this slave's apply rate, and the worker commits more often than the serial applier would */
	  snprintf (buf, sizeof (buf), "apply worker %d: open transaction reached %d tasks before the commit interval; "
		    "ha_apply_max_mem_size may be too small for this apply rate", context->worker_idx,
		    la_Worker_config.batch_max_tasks);
	  er_stack_push ();
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buf);
	  er_stack_pop ();
	  limit_noted = true;
	}

      /* A commit request is honoured here as well, not only on an empty queue. The coordinator asks when it cannot go
       * on without the workers' commits, for example when parked tasks wait for units on several workers; a worker
       * with tasks still queued does not reach the empty-queue check and would keep the parked tasks waiting to the
       * end of its commit interval. A request for this worker alone is answered before the next task past the
       * position it asks for (above) or on an empty queue, not after the task at hand: the coordinator asks again at
       * every completion while a task stays parked, so answering after each task would commit after every task of a
       * long queue before that position. */
      if (task->has_statement || batch.count >= la_Worker_config.batch_max_tasks
	  || la_monotonic_now_ns () >= la_worker_batch_deadline_ns (&batch)
	  || la_task_queue_get_commit_request_seq () != batch.commit_request_seq)
	{
	  error = la_worker_commit_and_report (context, &batch, *worker_applied_item_count, &queue_closed);
	  next_begin_ns = 0;
	  if (error != NO_ERROR || queue_closed)
	    {
	      break;
	    }
	}
    }

  if (la_Worker_config.idle != NULL)
    {
      la_Worker_config.idle (context);
    }

  if (batch.count > 0)
    {
      la_Worker_config.abort_batch (context);
      batch.count = 0;
    }

  return error;
}

/*
 * la_worker_startup_failed() - take a worker that could not start out of the pool
 *   worker(in): the worker leaving
 *   reason(in): which startup step failed
 *   error(in): its error
 *
 * Note:
 *   The remaining workers keep applying; the failure is only logged. The coordinator gives no task to this
 *   worker, since it hands out tasks only after la_worker_wait_started has seen every worker start or fail.
 *   When no worker is left nothing would ever take a task, so the applier is told to stop.
 *
 *   TODO: Start a replacement worker so that the configured worker count is kept, instead of running on
 *         with fewer workers. The replacement needs a retry interval and limit; a cause outside the
 *         process, such as an unreachable server, makes it fail again, and when it gives up the applier
 *         must still stop as it does now.
 */
static void
la_worker_startup_failed (const LA_WORKER *worker, const char *reason, int error)
{
  char buffer[256];
  INT32 remaining = ATOMIC_INC_32 (&la_Live_worker_count, -1);

  snprintf (buffer, sizeof (buffer), "apply worker %d could not start (%s, error %d); %d of %d workers remain",
	    worker->index, reason, error, (int) remaining, la_Worker_count);
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

  la_worker_set_start_state (worker->index, LA_WORKER_START_FAILED);

  if (remaining <= 0)
    {
      la_Worker_config.request_shutdown (error);
    }
}
