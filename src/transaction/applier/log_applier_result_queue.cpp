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
 * log_applier_result_queue.cpp - implementation of the shared worker-to-coordinator result queue
 *
 * The queue has its own mutex and condition variables; no thread holds this mutex and the task queue's
 * at the same time.
 */

#include "config.h"

#include "log_applier_result_queue.hpp"
#include "log_applier_clock.hpp"
#include "log_applier_worker.hpp"
#include "log_applier_debug.hpp"
#include "error_manager.h"
#include "porting.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

#include "log_applier_run.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* Every queued result belongs to a dispatched, unretired transaction, and there are never more of those than the
 * commit-order capacity, so a queue of that size never fills and a worker never blocks on it. The queue starts
 * smaller and doubles up to that size when a push finds it full. A ring of the full size, several hundred MB, is
 * written once over a whole catch-up, so each result landed on a page never touched before and the worker paid a
 * page fault for it; a smaller ring keeps reusing the pages it already touched. */
#define LA_RESULT_QUEUE_INITIAL_CAPACITY 65536

typedef struct la_result_queue LA_RESULT_QUEUE;
struct la_result_queue
{
  LA_RESULT *results;
  int capacity;
  int max_capacity;		/* the commit-order capacity; the queue never grows beyond it */
  int head;
  int tail;
  int count;
};

#if !defined (SERVER_MODE)
static LA_RESULT_QUEUE la_Shared_result_queue = { NULL, 0, 0, 0, 0, 0 };
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static pthread_mutex_t la_Shared_result_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static pthread_cond_t la_Shared_result_not_empty = PTHREAD_COND_INITIALIZER;	/* the coordinator waits for a result;
										 * on CLOCK_MONOTONIC from init */
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static pthread_cond_t la_Shared_result_not_full = PTHREAD_COND_INITIALIZER;	/* workers wait for a free slot */
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static bool la_Shared_result_shutdown = false;
#endif /* !SERVER_MODE */
/* la_result_queue_wake_waiter was called since the coordinator last waited; ends its wait without a result */
#if !defined (SERVER_MODE)
static bool la_Shared_result_woken = false;
#endif /* !SERVER_MODE */

#if defined (SERVER_MODE)
/* the module's part of the run of the applier the calling thread works for (log_applier_run.hpp) */
// *INDENT-OFF*
struct la_result_queue_run_part
{
  LA_RESULT_QUEUE la_Shared_result_queue = { NULL, 0, 0, 0, 0, 0 };
  pthread_mutex_t la_Shared_result_mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t la_Shared_result_not_empty = PTHREAD_COND_INITIALIZER;
  pthread_cond_t la_Shared_result_not_full = PTHREAD_COND_INITIALIZER;	/* workers wait for a free slot */
  bool la_Shared_result_shutdown = false;
  bool la_Shared_result_woken = false;
};
// *INDENT-ON*
static la_run_module_part<la_result_queue_run_part> la_result_queue_run_part_registrar (LA_RUN_RESULT_QUEUE);
#define LA_THIS_PART LA_RUN_PART (la_result_queue_run_part, LA_RUN_RESULT_QUEUE)
#define la_Shared_result_queue (LA_THIS_PART.la_Shared_result_queue)
#define la_Shared_result_mutex (LA_THIS_PART.la_Shared_result_mutex)
#define la_Shared_result_not_empty (LA_THIS_PART.la_Shared_result_not_empty)
#define la_Shared_result_not_full (LA_THIS_PART.la_Shared_result_not_full)
#define la_Shared_result_shutdown (LA_THIS_PART.la_Shared_result_shutdown)
#define la_Shared_result_woken (LA_THIS_PART.la_Shared_result_woken)
#endif /* SERVER_MODE */

/*
 * la_result_queue_init() - allocate the queue for the commit-order capacity
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *   capacity(in): most results the queue must hold at once, the commit-order capacity
 *
 * Note:
 *   Called before the workers start, so no lock is needed. A previous allocation is released.
 */
int
la_result_queue_init (int capacity)
{
  assert (capacity > 0);

  la_result_queue_final ();

  /* the coordinator's timed wait for a result reads its deadline on the monotonic clock */
  (void) pthread_cond_destroy (&la_Shared_result_not_empty);
  la_cond_init_monotonic (&la_Shared_result_not_empty);

  int initial = MIN (capacity, LA_RESULT_QUEUE_INITIAL_CAPACITY);

  la_Shared_result_queue.results = (LA_RESULT *) malloc ((size_t) initial * sizeof (LA_RESULT));
  if (la_Shared_result_queue.results == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) initial * sizeof (LA_RESULT));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  la_Shared_result_queue.capacity = initial;
  la_Shared_result_queue.max_capacity = capacity;
  la_Shared_result_queue.head = 0;
  la_Shared_result_queue.tail = 0;
  la_Shared_result_queue.count = 0;
  la_Shared_result_shutdown = false;
  la_Shared_result_woken = false;

  return NO_ERROR;
}

/*
 * la_result_queue_final() - release the queue
 *
 * Note: called with no worker thread left, so no lock is taken.
 */
void
la_result_queue_final (void)
{
  if (la_Shared_result_queue.results != NULL)
    {
      free_and_init (la_Shared_result_queue.results);
    }
  la_Shared_result_queue.capacity = 0;
  la_Shared_result_queue.max_capacity = 0;
  la_Shared_result_queue.head = 0;
  la_Shared_result_queue.tail = 0;
  la_Shared_result_queue.count = 0;
}

/*
 * la_result_queue_grow() - double the queue, up to the commit-order capacity, keeping the queued results in order
 *   return: true when the queue has more room now
 *
 * Note: called with la_Shared_result_mutex held. When the queue is at its full size or the allocation fails, the
 *       caller waits for room as before.
 */
static bool
la_result_queue_grow (void)
{
  LA_RESULT_QUEUE *q = &la_Shared_result_queue;
  int new_capacity;
  int first;
  LA_RESULT *results;

  if (q->capacity >= q->max_capacity)
    {
      return false;
    }

  new_capacity = (q->capacity > q->max_capacity / 2) ? q->max_capacity : q->capacity * 2;
  results = (LA_RESULT *) malloc ((size_t) new_capacity * sizeof (LA_RESULT));
  if (results == NULL)
    {
      return false;
    }

  /* the queued results may wrap around the end of the old ring; lay them out from slot 0 */
  first = MIN (q->count, q->capacity - q->head);
  memcpy (results, q->results + q->head, (size_t) first * sizeof (LA_RESULT));
  memcpy (results + first, q->results, (size_t) (q->count - first) * sizeof (LA_RESULT));

  free_and_init (q->results);
  q->results = results;
  q->capacity = new_capacity;
  q->head = 0;
  q->tail = q->count;

  return true;
}

/*
 * la_result_queue_push() - hand the result of a finished transaction to the coordinator
 *   return: NO_ERROR, or ER_FAILED when the queue is shutting down
 *   result(in): result to deliver; queued as a copy
 *
 * Note:
 *   The queue can hold every unretired transaction's result, so it does not fill.
 *   If it ever does, the worker waits instead of dropping the result, because
 *   retire would stop at the missing result forever.
 */
int
la_result_queue_push (const LA_RESULT *result)
{
  assert (result != NULL);

  pthread_mutex_lock (&la_Shared_result_mutex);

  /* safeguard only: at its full size the queue never fills (see LA_RESULT_QUEUE_INITIAL_CAPACITY) */
  while (la_Shared_result_queue.count >= la_Shared_result_queue.capacity && la_Shared_result_shutdown == false
	 && la_result_queue_grow () == false)
    {
      pthread_cond_wait (&la_Shared_result_not_full, &la_Shared_result_mutex);
    }

  if (la_Shared_result_shutdown)
    {
      pthread_mutex_unlock (&la_Shared_result_mutex);
      return ER_FAILED;
    }

  la_Shared_result_queue.results[la_Shared_result_queue.tail] = *result;
  la_Shared_result_queue.tail = (la_Shared_result_queue.tail + 1) % la_Shared_result_queue.capacity;
  la_Shared_result_queue.count++;

  pthread_cond_signal (&la_Shared_result_not_empty);
  pthread_mutex_unlock (&la_Shared_result_mutex);

  return NO_ERROR;
}

/*
 * la_result_queue_push_many() - hand the results of the transactions one slave commit made durable to the coordinator
 *   return: NO_ERROR, or ER_FAILED when the queue shut down before all of them were queued
 *   results(in): results to deliver, in the order the tasks were taken; queued as copies
 *   count(in): number of results
 *   pushed(out): how many were queued
 *
 * Note: one lock and one wakeup for the whole commit instead of one per result. Waits like la_result_queue_push
 *       if the queue is ever full.
 */
int
la_result_queue_push_many (const LA_RESULT *results, int count, int *pushed)
{
  LA_RESULT_QUEUE *q = &la_Shared_result_queue;
  int i = 0;

  assert (results != NULL);
  assert (pushed != NULL);
  assert (count >= 0);

  *pushed = 0;

  pthread_mutex_lock (&la_Shared_result_mutex);

  while (i < count)
    {
      int n;

      /* safeguard only: at its full size the queue never fills (see LA_RESULT_QUEUE_INITIAL_CAPACITY) */
      while (q->count >= q->capacity && la_Shared_result_shutdown == false && la_result_queue_grow () == false)
	{
	  pthread_cond_signal (&la_Shared_result_not_empty);
	  pthread_cond_wait (&la_Shared_result_not_full, &la_Shared_result_mutex);
	}

      if (la_Shared_result_shutdown)
	{
	  break;
	}

      /* copy as many as fit before the end of the ring at once */
      n = MIN (count - i, q->capacity - q->count);
      n = MIN (n, q->capacity - q->tail);
      memcpy (q->results + q->tail, results + i, (size_t) n * sizeof (LA_RESULT));
      q->tail = (q->tail + n) % q->capacity;
      q->count += n;
      i += n;
    }

  *pushed = i;
  if (i > 0)
    {
      pthread_cond_signal (&la_Shared_result_not_empty);
    }
  pthread_mutex_unlock (&la_Shared_result_mutex);

  return (i == count) ? NO_ERROR : ER_FAILED;
}

/*
 * la_result_queue_try_pop() - take the oldest result without waiting
 *   return: NO_ERROR when a result was taken, ER_FAILED when the queue is empty
 *   result(out): the dequeued result
 */
int
la_result_queue_try_pop (LA_RESULT *result)
{
  assert (result != NULL);

  pthread_mutex_lock (&la_Shared_result_mutex);

  if (la_Shared_result_queue.count == 0)
    {
      pthread_mutex_unlock (&la_Shared_result_mutex);
      return ER_FAILED;
    }

  *result = la_Shared_result_queue.results[la_Shared_result_queue.head];
  la_Shared_result_queue.head = (la_Shared_result_queue.head + 1) % la_Shared_result_queue.capacity;
  la_Shared_result_queue.count--;

  pthread_cond_signal (&la_Shared_result_not_full);
  pthread_mutex_unlock (&la_Shared_result_mutex);

  return NO_ERROR;
}

/*
 * la_result_queue_try_pop_many() - take up to max of the oldest results without waiting
 *   return: NO_ERROR when at least one result was taken, ER_FAILED when the queue is empty
 *   results(out): the dequeued results, oldest first
 *   max(in): room in results
 *   count(out): how many were taken
 *
 * Note: one lock for all the results a collection takes, as la_result_queue_push_many does on the worker side.
 */
int
la_result_queue_try_pop_many (LA_RESULT *results, int max, int *count)
{
  int n;

  assert (results != NULL);
  assert (count != NULL);
  assert (max > 0);

  pthread_mutex_lock (&la_Shared_result_mutex);

  n = MIN (la_Shared_result_queue.count, max);
  for (int i = 0; i < n; i++)
    {
      results[i] = la_Shared_result_queue.results[la_Shared_result_queue.head];
      la_Shared_result_queue.head = (la_Shared_result_queue.head + 1) % la_Shared_result_queue.capacity;
    }
  la_Shared_result_queue.count -= n;

  if (n > 0)
    {
      pthread_cond_signal (&la_Shared_result_not_full);
    }
  pthread_mutex_unlock (&la_Shared_result_mutex);

  *count = n;

  return (n > 0) ? NO_ERROR : ER_FAILED;
}

/*
 * la_result_queue_wait_for_result() - wait at most timeout_msec for a worker to queue a result, without dequeuing it
 *   return: true when a result is queued or the queue is shutting down, false on timeout or a wakeup without result
 *   timeout_msec(in): longest time to wait
 *
 * Note: la_result_queue_wake_waiter also ends the wait.
 */
bool
la_result_queue_wait_for_result (int timeout_msec)
{
  struct timespec abstime;
  bool available;

  la_monotonic_deadline ((UINT64) timeout_msec * 1000000ULL, &abstime);

  pthread_mutex_lock (&la_Shared_result_mutex);

  while (la_Shared_result_queue.count == 0 && la_Shared_result_shutdown == false && la_Shared_result_woken == false)
    {
      if (pthread_cond_timedwait (&la_Shared_result_not_empty, &la_Shared_result_mutex, &abstime) == ETIMEDOUT)
	{
	  break;
	}
    }
  la_Shared_result_woken = false;

  available = (la_Shared_result_queue.count > 0 || la_Shared_result_shutdown);
  pthread_mutex_unlock (&la_Shared_result_mutex);

  return available;
}

/*
 * la_result_queue_wake_waiter() - end the coordinator's wait for a result although no result came
 *
 * Note: called by a worker whose task queue has room again. The coordinator waits for results while its parked tasks
 *       wait for queue room, and a worker reports results only when it commits, so without this the parked tasks
 *       would stay parked until the wait times out while the worker runs out of tasks.
 */
void
la_result_queue_wake_waiter (void)
{
  pthread_mutex_lock (&la_Shared_result_mutex);
  la_Shared_result_woken = true;
  pthread_cond_signal (&la_Shared_result_not_empty);
  pthread_mutex_unlock (&la_Shared_result_mutex);
}

/*
 * la_result_queue_signal_shutdown() - mark the queue as shutting down and wake every waiter
 */
void
la_result_queue_signal_shutdown (void)
{
  pthread_mutex_lock (&la_Shared_result_mutex);

  la_Shared_result_shutdown = true;

  pthread_cond_broadcast (&la_Shared_result_not_empty);
  pthread_cond_broadcast (&la_Shared_result_not_full);
  pthread_mutex_unlock (&la_Shared_result_mutex);
}

/*
 * la_result_queue_get_count() - return the current queue depth
 *
 * Note:
 *   Read without the lock, so the value may be stale; it is used only for status output.
 */
int
la_result_queue_get_count (void)
{
  return la_Shared_result_queue.count;
}

