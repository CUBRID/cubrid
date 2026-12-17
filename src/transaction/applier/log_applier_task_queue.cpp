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
 * log_applier_task_queue.cpp - implementation of the coordinator-to-worker task queues
 *
 * Every worker has a queue of its own. The coordinator chooses the worker of each task when it dispatches it: a task
 * whose predecessors are all applied goes to the least busy worker, and a task whose unfinished predecessors are all
 * in one worker's queue or open slave transaction goes to that worker, which applies it after them in the same
 * transaction (see la_coordinator_route). With one worker every task goes to worker 0 in commit order.
 * One mutex guards every queue; each worker waits on its own condition variable. No thread holds this mutex and
 * the result queue's at the same time, so the two cannot deadlock.
 */

#include "config.h"

#include "log_applier_task_queue.hpp"
#include "log_applier_result_queue.hpp"
#include "log_applier_clock.hpp"
#include "error_manager.h"
#include "heartbeat.h"		/* HB_MAX_APPLY_WORKER_COUNT */
#include "memory_alloc.h"	/* free_and_init */
#include "porting.h"

#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <atomic>

#include "log_applier_run.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

typedef struct la_task_queue LA_TASK_QUEUE;
struct la_task_queue
{
  LA_TASK tasks[LA_TASK_QUEUE_CAPACITY];
  int head;
  int tail;
  int count;
  std::atomic<int> queued;	/* count, published for la_task_queue_get_queued to read without the lock */
  pthread_cond_t not_empty;
  int waiters;			/* workers waiting on not_empty; a push signals only when there is one */
  pthread_cond_t not_full;	/* the coordinator waits on it for room (la_task_queue_wait_room) */
};

/* how long a worker looks for the next task on an empty queue before it sleeps on the condition variable */
#define LA_TASK_QUEUE_SPIN_NSEC (50 * 1000ULL)

static inline void
la_task_queue_cpu_relax (void)
{
#if defined (__x86_64__) || defined (__i386__)
  __builtin_ia32_pause ();
#elif defined (__aarch64__)
  __asm__ __volatile__ ("yield");
#endif
}

#if !defined (SERVER_MODE)
static LA_TASK_QUEUE *la_Task_queues = NULL;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Task_queue_count = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Task_queue_total = 0;	/* tasks in all the queues; kept with the queues under la_Task_queue_mutex */
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Task_queue_max_total = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static pthread_mutex_t la_Task_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static bool la_Task_queue_shutdown = false;
#endif /* !SERVER_MODE */
/* bumped by la_task_queue_wake_holding and la_task_queue_request_commit; a worker keeping its batch open on an empty
 * queue stops waiting when it changes */
#if !defined (SERVER_MODE)
alignas (64) static std::atomic<UINT64> la_Task_queue_wake_seq (0);
#endif /* !SERVER_MODE */
/* bumped by la_task_queue_request_commit; a worker whose open transaction began before the last bump commits it as
 * soon as its queue is empty. A worker reads it after every task: it is kept off the cache line of the queue mutex
 * and counters the coordinator writes for every task it queues. */
#if !defined (SERVER_MODE)
alignas (64) static std::atomic<UINT64> la_Task_queue_commit_request_seq (0);
#endif /* !SERVER_MODE */
/* Requests meant for some workers only (la_task_queue_request_commit_workers). They do not move the global count
 * above. Each says up to which position the worker has to commit: the latest dependency of the parked tasks that wait
 * for it. A worker commits once it holds a task at or before that position and has applied its queue up to it, so a
 * request repeated at every completion does not make it commit after every task, and the other workers are not
 * asked. A worker waits on the sum of la_Task_queue_wake_seq and its own wake count here. One cache line each:
 * worker w reads its own after every task, and the coordinator writes only the ones it targets. */
#define LA_TASK_QUEUE_MAX_WORKERS HB_MAX_APPLY_WORKER_COUNT
struct alignas (64) la_task_queue_worker_request
{
  std::atomic<std::int64_t> pos;	/* -1 when nothing was asked */
  std::atomic<UINT64> wake_seq;
};
#if !defined (SERVER_MODE)
static la_task_queue_worker_request la_Task_queue_worker_request[LA_TASK_QUEUE_MAX_WORKERS];
#endif /* !SERVER_MODE */
/* set while the coordinator has read all of the copied log and has handed out no task for LA_CAUGHT_UP_SETTLE_MSECS
 * (la_coordinator_wait_caught_up); a worker that runs out of tasks then commits at once (la_task_queue_set_caught_up) */
#if !defined (SERVER_MODE)
alignas (64) static std::atomic<bool> la_Task_queue_caught_up (false);
#endif /* !SERVER_MODE */

#if defined (SERVER_MODE)
/* the module's part of the run of the applier the calling thread works for (log_applier_run.hpp) */
// *INDENT-OFF*
struct la_task_queue_run_part
{
  LA_TASK_QUEUE *la_Task_queues = NULL;
  int la_Task_queue_count = 0;
  int la_Task_queue_total = 0;	/* tasks in all the queues; kept with the queues under la_Task_queue_mutex */
  int la_Task_queue_max_total = 0;
  pthread_mutex_t la_Task_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
  bool la_Task_queue_shutdown = false;
  alignas (64) std::atomic<UINT64> la_Task_queue_wake_seq {0};
  alignas (64) std::atomic<UINT64> la_Task_queue_commit_request_seq {0};
  la_task_queue_worker_request la_Task_queue_worker_request[LA_TASK_QUEUE_MAX_WORKERS] {};
  alignas (64) std::atomic<bool> la_Task_queue_caught_up {false};
};
// *INDENT-ON*
static la_run_module_part<la_task_queue_run_part> la_task_queue_run_part_registrar (LA_RUN_TASK_QUEUE);
#define LA_THIS_PART LA_RUN_PART (la_task_queue_run_part, LA_RUN_TASK_QUEUE)
#define la_Task_queues (LA_THIS_PART.la_Task_queues)
#define la_Task_queue_count (LA_THIS_PART.la_Task_queue_count)
#define la_Task_queue_total (LA_THIS_PART.la_Task_queue_total)
#define la_Task_queue_max_total (LA_THIS_PART.la_Task_queue_max_total)
#define la_Task_queue_mutex (LA_THIS_PART.la_Task_queue_mutex)
#define la_Task_queue_shutdown (LA_THIS_PART.la_Task_queue_shutdown)
#define la_Task_queue_wake_seq (LA_THIS_PART.la_Task_queue_wake_seq)
#define la_Task_queue_commit_request_seq (LA_THIS_PART.la_Task_queue_commit_request_seq)
#define la_Task_queue_worker_request (LA_THIS_PART.la_Task_queue_worker_request)
#define la_Task_queue_caught_up (LA_THIS_PART.la_Task_queue_caught_up)
#endif /* SERVER_MODE */

/*
 * la_task_queue_init() - allocate and empty one queue per worker before the workers start
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *   worker_count(in): number of workers
 *
 * Note: called by the coordinator before any worker thread exists, so no lock is taken.
 */
int
la_task_queue_init (int worker_count)
{
  assert (worker_count > 0);

  la_task_queue_final ();

  la_Task_queues = (LA_TASK_QUEUE *) malloc (sizeof (LA_TASK_QUEUE) * worker_count);
  if (la_Task_queues == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LA_TASK_QUEUE) * worker_count);
      la_Task_queue_count = 0;
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  assert (worker_count <= LA_TASK_QUEUE_MAX_WORKERS);
  for (int i = 0; i < LA_TASK_QUEUE_MAX_WORKERS; i++)
    {
      la_Task_queue_worker_request[i].pos.store (-1, std::memory_order_relaxed);
      la_Task_queue_worker_request[i].wake_seq.store (0, std::memory_order_relaxed);
    }
  for (int i = 0; i < worker_count; i++)
    {
      la_Task_queues[i].head = 0;
      la_Task_queues[i].tail = 0;
      la_Task_queues[i].count = 0;
      la_Task_queues[i].queued.store (0);
      la_Task_queues[i].waiters = 0;
      la_cond_init_monotonic (&la_Task_queues[i].not_empty);
      la_cond_init_monotonic (&la_Task_queues[i].not_full);
    }
  la_Task_queue_count = worker_count;
  la_Task_queue_total = 0;
  la_Task_queue_max_total = 0;
  la_Task_queue_shutdown = false;
  la_Task_queue_caught_up.store (false, std::memory_order_relaxed);

  return NO_ERROR;
}

/*
 * la_task_queue_final() - release the queues
 *
 * Note: called with no worker thread left, so no lock is taken. Tasks still queued are dropped; they were
 *       never retired, so a restart reads them again.
 */
void
la_task_queue_final (void)
{
  if (la_Task_queues == NULL)
    {
      return;
    }

  for (int i = 0; i < la_Task_queue_count; i++)
    {
      pthread_cond_destroy (&la_Task_queues[i].not_empty);
      pthread_cond_destroy (&la_Task_queues[i].not_full);
    }
  free_and_init (la_Task_queues);
  la_Task_queue_count = 0;
}

/*
 * la_task_queue_push() - enqueue a task for one worker
 *   return: NO_ERROR, or ER_FAILED when the queues are shutting down or that queue is full
 *   task(in): task to dispatch; copied into the queue
 *   worker(in): index of the worker that applies it
 *
 * Note: the push never waits. Only the coordinator pushes, so a room it saw (la_coordinator_queue_has_room) cannot
 *       be taken by anyone else before it pushes.
 */
int
la_task_queue_push (const LA_TASK *task, int worker)
{
  LA_TASK_QUEUE *queue;

  assert (task != NULL);
  assert (worker >= 0 && worker < la_Task_queue_count);

  pthread_mutex_lock (&la_Task_queue_mutex);

  if (la_Task_queue_shutdown)
    {
      pthread_mutex_unlock (&la_Task_queue_mutex);
      return ER_FAILED;
    }

  queue = &la_Task_queues[worker];
  if (queue->count >= LA_TASK_QUEUE_CAPACITY)
    {
      pthread_mutex_unlock (&la_Task_queue_mutex);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "task queue full");
      assert (false);
      return ER_FAILED;
    }

  queue->tasks[queue->tail] = *task;
  queue->tail = (queue->tail + 1) % LA_TASK_QUEUE_CAPACITY;
  queue->count++;
  queue->queued.store (queue->count, std::memory_order_relaxed);
  la_Task_queue_total++;
  la_Task_queue_max_total = MAX (la_Task_queue_max_total, la_Task_queue_total);

  /* a worker taking tasks without waiting needs no wakeup; signalling every push woke the worker for one task at a
   * time and made it take the mutex as often as the coordinator */
  if (queue->waiters > 0)
    {
      pthread_cond_signal (&queue->not_empty);
    }
  pthread_mutex_unlock (&la_Task_queue_mutex);

  return NO_ERROR;
}

/*
 * la_task_queue_is_full() - check whether one more task fits in a worker's queue
 *
 * Note: takes the queue mutex the workers pop under. Only the unit tests call it; the coordinator reads the count
 *       without the mutex (la_coordinator_queue_has_room, la_task_queue_get_queued).
 */
bool
la_task_queue_is_full (int worker)
{
  bool full;

  assert (worker >= 0 && worker < la_Task_queue_count);

  pthread_mutex_lock (&la_Task_queue_mutex);
  full = (la_Task_queues[worker].count >= LA_TASK_QUEUE_CAPACITY);
  pthread_mutex_unlock (&la_Task_queue_mutex);

  return full;
}

/*
 * la_task_queue_get_queued() - number of tasks waiting in a worker's queue, read without the lock
 *   return: the count as of the last push or take; never below the real count when read by the only thread that
 *           pushes (the coordinator), since the workers can only lower it
 *   worker(in): the worker
 *
 * Note: lets the coordinator check for room on every dispatch without taking the lock the workers take tasks under.
 */
int
la_task_queue_get_queued (int worker)
{
  assert (worker >= 0 && worker < la_Task_queue_count);

  return la_Task_queues[worker].queued.load (std::memory_order_relaxed);
}

/*
 * la_task_queue_wait_room() - wait a while for a worker's queue to have room for one more task
 *   return: NO_ERROR, or ER_FAILED when the queues are shutting down
 *   worker(in): the worker
 *   timeout_msec(in): longest wait
 *   has_room(out): true when the queue has room
 *
 * Note: the coordinator waits here when the only worker a task can go to has a full queue: with one worker every
 *       task goes to it, and with several a task that follows a chain on one worker can go only to that worker.
 *       The worker frees a slot each time it takes a task, whether or not it has committed the ones before. The
 *       wait is bounded because a worker that stops on an error never frees a slot again: the caller checks for
 *       shutdown and collects results between waits.
 */
int
la_task_queue_wait_room (int worker, int timeout_msec, bool *has_room)
{
  LA_TASK_QUEUE *queue;
  struct timespec abstime;

  assert (worker >= 0 && worker < la_Task_queue_count);
  assert (has_room != NULL);
  assert (timeout_msec > 0);

  *has_room = false;

  pthread_mutex_lock (&la_Task_queue_mutex);

  queue = &la_Task_queues[worker];
  if (queue->count >= LA_TASK_QUEUE_CAPACITY && la_Task_queue_shutdown == false)
    {
      la_monotonic_deadline ((UINT64) timeout_msec * 1000000ULL, &abstime);
      while (queue->count >= LA_TASK_QUEUE_CAPACITY && la_Task_queue_shutdown == false)
	{
	  if (pthread_cond_timedwait (&queue->not_full, &la_Task_queue_mutex, &abstime) != 0)
	    {
	      break;
	    }
	}
    }

  if (la_Task_queue_shutdown)
    {
      pthread_mutex_unlock (&la_Task_queue_mutex);
      return ER_FAILED;
    }

  *has_room = (queue->count < LA_TASK_QUEUE_CAPACITY);

  pthread_mutex_unlock (&la_Task_queue_mutex);

  return NO_ERROR;
}

/*
 * la_task_queue_wake_holding() - wake the workers that keep an open transaction while their queue is empty
 *
 * Note: called when the commit interval gets shorter; a worker woken this way decides its hold again against the
 *       new deadline.
 */
void
la_task_queue_wake_holding (void)
{
  pthread_mutex_lock (&la_Task_queue_mutex);

  la_Task_queue_wake_seq.fetch_add (1, std::memory_order_relaxed);
  for (int i = 0; i < la_Task_queue_count; i++)
    {
      pthread_cond_broadcast (&la_Task_queues[i].not_empty);
    }

  pthread_mutex_unlock (&la_Task_queue_mutex);
}

/*
 * la_task_queue_request_commit() - ask every worker to commit its open transaction once its queue is empty
 *
 * Note: called by the coordinator when it cannot go on until workers commit: a parked task waits for units on other
 *       workers to complete, or the coordinator waits for tasks to retire. A worker that has applied everything
 *       queued commits then instead of holding its transaction to the end of the commit interval; one busy with
 *       queued tasks commits when it runs out of them.
 */
void
la_task_queue_request_commit (void)
{
  pthread_mutex_lock (&la_Task_queue_mutex);

  la_Task_queue_commit_request_seq.fetch_add (1, std::memory_order_relaxed);
  la_Task_queue_wake_seq.fetch_add (1, std::memory_order_relaxed);
  for (int i = 0; i < la_Task_queue_count; i++)
    {
      pthread_cond_broadcast (&la_Task_queues[i].not_empty);
    }

  pthread_mutex_unlock (&la_Task_queue_mutex);
}

/*
 * la_task_queue_request_commit_workers() - ask only the workers in worker_mask to commit their open transactions
 *                                          once they have applied their queues up to request_pos
 *   worker_mask(in): bit w for worker w
 *   request_pos(in): the latest dependency, as a position (la_gate_lsa_to_int), of the parked tasks waiting for them
 *
 * Note: a parked task waits for the workers that hold its unfinished predecessors; only they need to commit for it to
 *       move, and only after the predecessors. The others are neither asked nor woken (la_task_queue_get_wake_seq).
 *       A worker is woken only when its position rises; asking again for the same position changes nothing.
 */
void
la_task_queue_request_commit_workers (UINT64 worker_mask, std::int64_t request_pos)
{
  if (worker_mask == 0)
    {
      return;
    }

  pthread_mutex_lock (&la_Task_queue_mutex);

  for (int i = 0; i < la_Task_queue_count; i++)
    {
      if ((worker_mask & (1ULL << i))
	  && request_pos > la_Task_queue_worker_request[i].pos.load (std::memory_order_relaxed))
	{
	  la_Task_queue_worker_request[i].pos.store (request_pos, std::memory_order_relaxed);
	  la_Task_queue_worker_request[i].wake_seq.fetch_add (1, std::memory_order_relaxed);
	  pthread_cond_broadcast (&la_Task_queues[i].not_empty);
	}
    }

  pthread_mutex_unlock (&la_Task_queue_mutex);
}

/*
 * la_task_queue_set_caught_up() - tell the workers whether the coordinator has read all of the copied log
 *   caught_up(in): true when it waits for the log to grow, false when it hands out a task again
 *
 * Note: The serial applier committed as soon as it reached the end of the log. A worker keeps its last tasks in an
 *       open transaction to the end of the commit interval, and the coordinator, waiting for results that come only
 *       after a commit, asked for one up to its wait later; the slave showed the last changes that much later. Set,
 *       a worker that has applied everything queued commits right away. The coordinator sets it only after it has
 *       handed out no task for LA_CAUGHT_UP_SETTLE_MSECS, so a master that keeps writing does not make the workers
 *       commit every transaction. While tasks are queued nothing changes: a
 *       request would end the transaction after the task being applied, and a chain worker would commit every few
 *       tasks. Setting it wakes the workers holding an open transaction on an empty queue.
 */
void
la_task_queue_set_caught_up (bool caught_up)
{
  if (!caught_up)
    {
      /* read first: the coordinator clears it for every task it hands out, and a store on each would contend with
       * the workers reading it */
      if (la_Task_queue_caught_up.load (std::memory_order_relaxed))
	{
	  la_Task_queue_caught_up.store (false, std::memory_order_relaxed);
	}
      return;
    }

  if (la_Task_queue_caught_up.load (std::memory_order_relaxed))
    {
      return;
    }

  pthread_mutex_lock (&la_Task_queue_mutex);

  la_Task_queue_caught_up.store (true, std::memory_order_relaxed);
  la_Task_queue_wake_seq.fetch_add (1, std::memory_order_relaxed);
  for (int i = 0; i < la_Task_queue_count; i++)
    {
      pthread_cond_broadcast (&la_Task_queues[i].not_empty);
    }

  pthread_mutex_unlock (&la_Task_queue_mutex);
}

/*
 * la_task_queue_is_caught_up() - whether the coordinator has read all of the copied log (la_task_queue_set_caught_up)
 */
bool
la_task_queue_is_caught_up (void)
{
  return la_Task_queue_caught_up.load (std::memory_order_relaxed);
}

/*
 * la_task_queue_get_commit_request_seq() - read the count of la_task_queue_request_commit calls so far
 */
UINT64
la_task_queue_get_commit_request_seq (void)
{
  return la_Task_queue_commit_request_seq.load (std::memory_order_relaxed);
}

/*
 * la_task_queue_get_commit_request_pos() - the position up to which a worker was asked to commit
 *                                          (la_task_queue_request_commit_workers), or -1
 *   worker(in): index of the worker
 */
std::int64_t
la_task_queue_get_commit_request_pos (int worker)
{
  assert (worker >= 0 && worker < LA_TASK_QUEUE_MAX_WORKERS);
  return la_Task_queue_worker_request[worker].pos.load (std::memory_order_relaxed);
}

/*
 * la_task_queue_get_wake_seq() - read the wakeup count la_task_queue_pop_many compares against
 *   return: the wakeups for every worker so far plus the commit requests for this worker alone that raised its
 *           position
 *   worker(in): index of the worker
 */
UINT64
la_task_queue_get_wake_seq (int worker)
{
  /* bumped under la_Task_queue_mutex, which a holding worker takes before comparing, so no wakeup is lost; the read
   * itself needs no lock, which a worker took on every empty queue in the coordinator's way */
  assert (worker >= 0 && worker < LA_TASK_QUEUE_MAX_WORKERS);
  return (la_Task_queue_wake_seq.load (std::memory_order_relaxed)
	  + la_Task_queue_worker_request[worker].wake_seq.load (std::memory_order_relaxed));
}

/*
 * la_task_queue_pop_many() - take up to max of the oldest tasks of a worker's queue at once
 *   return: NO_ERROR, or ER_FAILED when the queues are shutting down
 *   tasks(out): the dequeued tasks, oldest first
 *   max(in): room in tasks
 *   count(out): number of tasks taken; 0 only when wait is false and none arrived within hold_nsec, or
 *               la_task_queue_wake_holding woke the worker first
 *   worker(in): index of the calling worker
 *   wait(in): wait until a task arrives (a worker with no uncommitted task)
 *   hold_nsec(in): without wait, how long to wait for a task on an empty queue, 0 for none
 *   wake_seq(in): la_task_queue_get_wake_seq read before hold_nsec was decided; the hold ends at once if it has
 *                 changed since, so a wakeup sent in between is not missed
 *
 * Note: a worker takes every waiting task under one lock instead of one lock per task, as the coordinator pushes
 *       them one by one under the same lock. Tasks taken but not yet applied when the queues shut down are dropped
 *       with the queued ones; they were never retired, so a restart reads them again.
 */
int
la_task_queue_pop_many (LA_TASK *tasks, int max, int *count, int worker, bool wait, UINT64 hold_nsec, UINT64 wake_seq)
{
  LA_TASK_QUEUE *queue;
  int n;
  bool room_opened;

  assert (tasks != NULL);
  assert (count != NULL);
  assert (max > 0);
  assert (worker >= 0 && worker < la_Task_queue_count);

  *count = 0;

  queue = &la_Task_queues[worker];
  if ((wait || hold_nsec > 0) && queue->queued.load (std::memory_order_relaxed) == 0)
    {
      /* The next task usually comes within microseconds while the coordinator is reading a backlog. Sleeping on the
       * condition variable for it cost a futex wait and a wakeup per task, which a dependency chain on one worker
       * paid for every task. Look at the count for a short while first; it is written by the coordinator's push. */
      UINT64 until_ns = la_monotonic_now_ns () + LA_TASK_QUEUE_SPIN_NSEC;

      while (queue->queued.load (std::memory_order_relaxed) == 0
	     && (wait || la_task_queue_get_wake_seq (worker) == wake_seq)
	     && la_monotonic_now_ns () < until_ns)
	{
	  la_task_queue_cpu_relax ();
	}
    }

  pthread_mutex_lock (&la_Task_queue_mutex);

  if (wait)
    {
      while (queue->count == 0 && la_Task_queue_shutdown == false)
	{
	  queue->waiters++;
	  pthread_cond_wait (&queue->not_empty, &la_Task_queue_mutex);
	  queue->waiters--;
	}
    }
  else if (hold_nsec > 0 && queue->count == 0 && la_Task_queue_shutdown == false)
    {
      /* keep the batch open a little longer in case the next task is about to arrive */
      struct timespec abstime;

      la_monotonic_deadline (hold_nsec, &abstime);
      while (queue->count == 0 && la_Task_queue_shutdown == false
	     && la_task_queue_get_wake_seq (worker) == wake_seq)
	{
	  int rc;

	  queue->waiters++;
	  rc = pthread_cond_timedwait (&queue->not_empty, &la_Task_queue_mutex, &abstime);
	  queue->waiters--;
	  if (rc != 0)
	    {
	      break;
	    }
	}
    }

  if (la_Task_queue_shutdown)
    {
      pthread_mutex_unlock (&la_Task_queue_mutex);
      return ER_FAILED;
    }

  n = MIN (queue->count, max);
  /* the coordinator refills a queue once it is down to half (LA_COORDINATOR_ROOM_RESCAN_QUEUED); wake it then */
  room_opened = (queue->count > LA_TASK_QUEUE_ROOM_WAKE_QUEUED && queue->count - n <= LA_TASK_QUEUE_ROOM_WAKE_QUEUED);
  for (int i = 0; i < n; i++)
    {
      tasks[i] = queue->tasks[queue->head];
      queue->head = (queue->head + 1) % LA_TASK_QUEUE_CAPACITY;
    }
  queue->count -= n;
  queue->queued.store (queue->count, std::memory_order_relaxed);
  la_Task_queue_total -= n;
  if (n > 0)
    {
      pthread_cond_signal (&queue->not_full);
    }

  pthread_mutex_unlock (&la_Task_queue_mutex);

  if (room_opened)
    {
      la_result_queue_wake_waiter ();
    }

  *count = n;

  return NO_ERROR;
}

/*
 * la_task_queue_signal_shutdown() - mark the queues as shutting down and wake every waiting worker
 *
 * Note:
 *   A waiting thread cannot see the flag until it is woken. Without the broadcast an idle
 *   worker, or the coordinator waiting for room, would sleep forever and la_stop_apply_workers would hang in
 *   pthread_join.
 */
void
la_task_queue_signal_shutdown (void)
{
  pthread_mutex_lock (&la_Task_queue_mutex);

  la_Task_queue_shutdown = true;
  for (int i = 0; i < la_Task_queue_count; i++)
    {
      pthread_cond_broadcast (&la_Task_queues[i].not_empty);
      pthread_cond_broadcast (&la_Task_queues[i].not_full);
    }

  pthread_mutex_unlock (&la_Task_queue_mutex);
}

/*
 * la_task_queue_get_count() - return the number of queued tasks over all workers
 *
 * Note: read without the lock, so the value may be stale; it is used for status output and by the coordinator's
 *       wait at the end of the log, which reads it again on its next pass.
 */
int
la_task_queue_get_count (void)
{
  return la_Task_queues != NULL ? la_Task_queue_total : 0;
}

int
la_task_queue_get_max_count (void)
{
  return la_Task_queue_max_total;
}
