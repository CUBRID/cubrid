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
 * log_applier_coordinator.cpp - implementation of the parallel apply coordinator
 */

#include "config.h"

#include "log_applier_coordinator.hpp"
#include "log_applier_clock.hpp"
#include "log_applier_debug.hpp"

#include "log_applier_gate.hpp"
#include "log_applier_pending.hpp"
#include "log_applier_result_queue.hpp"
#include "log_applier_stat.hpp"
#include "log_applier_task_queue.hpp"
#include "log_applier_worker.hpp"	/* LA_MAX_WORKER_COUNT */
#include "error_manager.h"
#include "memory_alloc.h"
#include "log_record.hpp"
#include "system_parameter.h"

#include <assert.h>
#include <stdlib.h>
#include <stdint.h>

#include "log_applier_run.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

typedef enum
{
  LA_SCHED_DISPATCHED = 0,
  LA_SCHED_RELEASED = 1,
  LA_SCHED_PARKED = 2
} LA_SCHED_STATUS;

#if !defined (SERVER_MODE)
static LA_COORDINATOR_CONFIG la_Coordinator_config;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static bool la_Coordinator_initialized = false;
#endif /* !SERVER_MODE */

/* position in la_Coordinator_live_workers where the next search for a worker starts */
#if !defined (SERVER_MODE)
static int la_Coordinator_next_worker = 0;
#endif /* !SERVER_MODE */

/* Indexes of the workers that take tasks, in increasing order. Every task goes to one of them: a worker that
 * failed to start never pops its queue, so a task given to it would stall the gap-free frontier for good. */
#if !defined (SERVER_MODE)
static int la_Coordinator_live_workers[LA_MAX_WORKER_COUNT];
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Coordinator_live_worker_count = 0;
#endif /* !SERVER_MODE */

/* What the last pass over the parked tasks saw. la_coordinator_pending_may_release compares it and skips the
 * rescan when nothing they wait for has changed, so that the coordinator does not spend its time rescanning the
 * whole list. */
/* false until the first pass, so there is nothing to compare with yet */
#if !defined (SERVER_MODE)
static bool la_Coordinator_pending_scan_valid = false;
#endif /* !SERVER_MODE */
/* gate completion version at the last pass; a change means a unit completed */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_pending_seen_completion = 0;
#endif /* !SERVER_MODE */
/* gate dispatch version at the last pass; a change means a unit went to a worker */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_pending_seen_dispatch = 0;
#endif /* !SERVER_MODE */
/* a task left in the last pass waits for an earlier unit to be dispatched */
#if !defined (SERVER_MODE)
static bool la_Coordinator_pending_waits_dispatch = false;
#endif /* !SERVER_MODE */
/* a task left in the last pass waits for units on several workers to complete, which needs those workers to commit */
#if !defined (SERVER_MODE)
static bool la_Coordinator_pending_waits_completion = false;
#endif /* !SERVER_MODE */
/* workers whose full queue left a task parked in the last pass, one bit per worker. Note that one bit per worker
 * in a UINT64 holds at most 64 workers; the static_assert below stops the build if the worker limit goes past it. */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_pending_room_workers = 0;
#endif /* !SERVER_MODE */
/* workers holding the unfinished predecessors of the tasks la_Coordinator_pending_waits_completion stands for, one
 * bit per worker (la_gate_get_wait_owners); the commit request for those tasks goes to them alone */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_pending_commit_workers = 0;
#endif /* !SERVER_MODE */
/* the latest dependency, as a position (la_gate_lsa_to_int), of those tasks: the workers are asked to commit once
 * they have applied up to it */
#if !defined (SERVER_MODE)
static std::int64_t la_Coordinator_pending_commit_pos = -1;
#endif /* !SERVER_MODE */
static_assert (LA_MAX_WORKER_COUNT <= 64, "la_Coordinator_pending_room_workers keeps one bit per worker");

/* tasks pushed to the worker queues so far */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_queued_count = 0;
#endif /* !SERVER_MODE */
/* when the coordinator last pushed a task to a worker queue (la_monotonic_now_ns), 0 before the first */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_last_queued_ns = 0;
#endif /* !SERVER_MODE */
/* Gate completion version and la_Coordinator_queued_count when the coordinator last asked the workers to commit.
 * Until a unit completes or a task is queued after a request, the request still reaches every open transaction a
 * parked task may wait for, so asking again would only make the workers commit again after their next task. */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_requested_completion = UINT64_MAX;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_requested_queued = UINT64_MAX;
#endif /* !SERVER_MODE */
/* the same for the requests to some workers only (la_coordinator_request_commit_workers), and the workers asked
 * since the completion version or queued count changed */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_targeted_completion = UINT64_MAX;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_targeted_queued = UINT64_MAX;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static UINT64 la_Coordinator_targeted_workers = 0;
#endif /* !SERVER_MODE */

/* the bit for worker w in la_Coordinator_pending_room_workers */
#define LA_COORDINATOR_WORKER_BIT(w) (1ULL << (w))

/* A worker whose full queue parked a task is looked at again once its queue holds this many tasks or fewer: the queue
 * then has room for half a queue of tasks, so one pass can release many of them instead of rescanning every parked
 * task each time a single slot frees. Half a queue is still waiting in it, so the worker does not run dry. The
 * queue is counted, not the worker's unanswered tasks, which also include its uncommitted batch and would keep the
 * parked tasks waiting until the worker commits. */
#define LA_COORDINATOR_ROOM_RESCAN_QUEUED LA_TASK_QUEUE_ROOM_WAKE_QUEUED

/* how long the coordinator waits at a time for room in a worker's queue before it checks for shutdown and collects
 * results */
#define LA_COORDINATOR_ROOM_WAIT_MSEC 100

/* the worker the last la_coordinator_route call had to send its task to but found with a full queue; -1 otherwise */
#if !defined (SERVER_MODE)
static int la_Coordinator_route_full_worker = -1;
#endif /* !SERVER_MODE */

/* Most tasks the pending list holds before the coordinator stops reading the log. A chain whose head is parked
 * parks every task after it, as each waits for the one before to be dispatched, and each pass over the list then
 * walks them all. Holding more tasks than a worker's queue does not apply them sooner: they are released only as
 * fast as the workers take them. */
#define LA_COORDINATOR_PENDING_MAX LA_TASK_QUEUE_CAPACITY
/* how long the coordinator waits at a time for the pending list to shrink before it looks again */
#define LA_COORDINATOR_PENDING_WAIT_MSEC 2

/* how long the coordinator waits at a time for the workers to apply items while the items read ahead are over their
 * share of the memory limit (la_coordinator_wait_for_read_ahead_budget). A worker hands its applied items back in
 * groups without a result to wake the coordinator, so the wait is a short poll. */
#define LA_COORDINATOR_BUDGET_WAIT_MSEC 10

/* commit_lsa of the last submitted task; the next one carries it as prev_unit_lsa */
#if !defined (SERVER_MODE)
static LOG_LSA la_Coordinator_last_submitted_lsa = LSA_INITIALIZER;
#endif /* !SERVER_MODE */

#if defined (SERVER_MODE)
/* the module's part of the run of the applier the calling thread works for (log_applier_run.hpp) */
// *INDENT-OFF*
struct la_coordinator_run_part
{
  LA_COORDINATOR_CONFIG la_Coordinator_config {};
  bool la_Coordinator_initialized = false;
  int la_Coordinator_next_worker = 0;
  int la_Coordinator_live_workers[LA_MAX_WORKER_COUNT] {};
  int la_Coordinator_live_worker_count = 0;
  bool la_Coordinator_pending_scan_valid = false;
  UINT64 la_Coordinator_pending_seen_completion = 0;
  UINT64 la_Coordinator_pending_seen_dispatch = 0;
  bool la_Coordinator_pending_waits_dispatch = false;
  bool la_Coordinator_pending_waits_completion = false;
  UINT64 la_Coordinator_pending_room_workers = 0;
  UINT64 la_Coordinator_pending_commit_workers = 0;
  std::int64_t la_Coordinator_pending_commit_pos = -1;
  UINT64 la_Coordinator_queued_count = 0;
  UINT64 la_Coordinator_last_queued_ns = 0;
  UINT64 la_Coordinator_requested_completion = UINT64_MAX;
  UINT64 la_Coordinator_requested_queued = UINT64_MAX;
  UINT64 la_Coordinator_targeted_completion = UINT64_MAX;
  UINT64 la_Coordinator_targeted_queued = UINT64_MAX;
  UINT64 la_Coordinator_targeted_workers = 0;
  int la_Coordinator_route_full_worker = -1;
  LOG_LSA la_Coordinator_last_submitted_lsa = LSA_INITIALIZER;
};
// *INDENT-ON*
static la_run_module_part<la_coordinator_run_part> la_coordinator_run_part_registrar (LA_RUN_COORDINATOR);
#define LA_THIS_PART LA_RUN_PART (la_coordinator_run_part, LA_RUN_COORDINATOR)
#define la_Coordinator_config (LA_THIS_PART.la_Coordinator_config)
#define la_Coordinator_initialized (LA_THIS_PART.la_Coordinator_initialized)
#define la_Coordinator_next_worker (LA_THIS_PART.la_Coordinator_next_worker)
#define la_Coordinator_live_workers (LA_THIS_PART.la_Coordinator_live_workers)
#define la_Coordinator_live_worker_count (LA_THIS_PART.la_Coordinator_live_worker_count)
#define la_Coordinator_pending_scan_valid (LA_THIS_PART.la_Coordinator_pending_scan_valid)
#define la_Coordinator_pending_seen_completion (LA_THIS_PART.la_Coordinator_pending_seen_completion)
#define la_Coordinator_pending_seen_dispatch (LA_THIS_PART.la_Coordinator_pending_seen_dispatch)
#define la_Coordinator_pending_waits_dispatch (LA_THIS_PART.la_Coordinator_pending_waits_dispatch)
#define la_Coordinator_pending_waits_completion (LA_THIS_PART.la_Coordinator_pending_waits_completion)
#define la_Coordinator_pending_room_workers (LA_THIS_PART.la_Coordinator_pending_room_workers)
#define la_Coordinator_pending_commit_workers (LA_THIS_PART.la_Coordinator_pending_commit_workers)
#define la_Coordinator_pending_commit_pos (LA_THIS_PART.la_Coordinator_pending_commit_pos)
#define la_Coordinator_queued_count (LA_THIS_PART.la_Coordinator_queued_count)
#define la_Coordinator_last_queued_ns (LA_THIS_PART.la_Coordinator_last_queued_ns)
#define la_Coordinator_requested_completion (LA_THIS_PART.la_Coordinator_requested_completion)
#define la_Coordinator_requested_queued (LA_THIS_PART.la_Coordinator_requested_queued)
#define la_Coordinator_targeted_completion (LA_THIS_PART.la_Coordinator_targeted_completion)
#define la_Coordinator_targeted_queued (LA_THIS_PART.la_Coordinator_targeted_queued)
#define la_Coordinator_targeted_workers (LA_THIS_PART.la_Coordinator_targeted_workers)
#define la_Coordinator_route_full_worker (LA_THIS_PART.la_Coordinator_route_full_worker)
#define la_Coordinator_last_submitted_lsa (LA_THIS_PART.la_Coordinator_last_submitted_lsa)
#endif /* SERVER_MODE */

/* results la_coordinator_collect_results takes under one lock of the result queue */
#define LA_COORDINATOR_COLLECT_BATCH 64

/* Results collected and retired by one call on the paths that read the log and feed the workers
 * (la_coordinator_collect_and_retire_some). A worker reports the results of a whole commit at once: about 57,000 for
 * one row updated 400,000 times, while the coordinator reads about 1,900 log pages in the 0.59 s between two of those
 * commits, so about 30 results a page keep up. Retired all at once, or 2,048 a page, they kept the coordinator from
 * feeding for tens of milliseconds after each commit while the worker on the chain emptied its queue. */
#define LA_COORDINATOR_RETIRE_SLICE 64

static int la_coordinator_drain_ready (void);
static void la_coordinator_request_commit (void);
static void la_coordinator_request_commit_workers (UINT64 worker_mask, std::int64_t request_pos);
static int la_coordinator_wait_for_commit_order_slot (void);
static int la_coordinator_wait_for_pending_room (void);
static int la_coordinator_wait_for_read_ahead_budget (void);
static bool la_coordinator_queues_empty (void);
static int la_coordinator_enqueue_task (LA_TASK *task_in, LA_SCHED_STATUS sched_status, int worker);
static bool la_coordinator_route (const LA_TASK *task, int *worker);
static bool la_coordinator_queue_has_room (int worker);
static bool la_coordinator_any_queue_has_room (void);
static int la_coordinator_release_parked (LA_TASK *task, int worker);
static void la_coordinator_trace_schedule (const LA_TASK *task, LA_SCHED_STATUS sched_status, UINT64 dispatch_seq);
static int la_coordinator_collect_results (int limit);
static int la_coordinator_record_result (LA_RESULT *result);
static int la_coordinator_pop_result (LA_RESULT *result, bool request_commit);
static int la_coordinator_wait_until_retired (void);
static int la_coordinator_wait_for_inflight_slot (void);
static int la_coordinator_retire_results (int limit);
static int la_coordinator_run_alone (LA_TASK *task);

/*
 * la_coordinator_initialize - initialize coordinator-owned scheduling state
 *
 * return: NO_ERROR or an error code
 *
 *   config(in): queue capacities, callbacks and restart position
 *
 * Note: restart_lsa remains owned by the caller and is read when the first task is submitted.
 */
int
la_coordinator_initialize (const LA_COORDINATOR_CONFIG *config)
{
  int error;

  assert (config != NULL);
  assert (config->commit_order_capacity > 0);
  assert (config->worker_count > 0);
  assert (config->restart_lsa != NULL);
  assert (config->before_dispatch != NULL);
  assert (config->retire_entry != NULL);
  assert (config->store_progress != NULL);
  assert (config->shutdown_requested != NULL);
  assert (config->discard_task != NULL);

  la_Coordinator_config = *config;

  error = la_task_queue_init (config->worker_count);
  if (error != NO_ERROR)
    {
      return error;
    }
  la_pending_reset ();
  for (int i = 0; i < config->worker_count; i++)
    {
      la_Coordinator_live_workers[i] = i;
    }
  la_Coordinator_live_worker_count = config->worker_count;
  la_Coordinator_next_worker = 0;
  la_Coordinator_pending_scan_valid = false;
  la_Coordinator_queued_count = 0;
  la_Coordinator_last_queued_ns = 0;
  la_Coordinator_requested_completion = UINT64_MAX;
  la_Coordinator_requested_queued = UINT64_MAX;
  la_Coordinator_targeted_completion = UINT64_MAX;
  la_Coordinator_targeted_queued = UINT64_MAX;
  la_Coordinator_targeted_workers = 0;
  la_Coordinator_pending_commit_workers = 0;
  la_Coordinator_pending_commit_pos = -1;
  LSA_SET_NULL (&la_Coordinator_last_submitted_lsa);
  la_Coordinator_pending_room_workers = 0;

  error = la_result_queue_init (config->commit_order_capacity);
  if (error != NO_ERROR)
    {
      return error;
    }

  error = la_inflight_init (config->commit_order_capacity);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* one worker takes every task in commit order: no task is parked or routed (la_coordinator_submit_task) */
  error = la_gate_init (config->commit_order_capacity, config->worker_count > 1);
  if (error != NO_ERROR)
    {
      return error;
    }

  la_Coordinator_initialized = true;

  return NO_ERROR;
}

/*
 * la_coordinator_signal_shutdown - wake every worker waiting on a coordinator queue so that it stops
 *
 * return: none
 *
 * Note: a worker waits for a task in its queue, or for room in the result queue; both see the shutdown flag
 *       once woken and leave their loop. Called before the workers are joined.
 */
void
la_coordinator_signal_shutdown (void)
{
  la_task_queue_signal_shutdown ();
  la_result_queue_signal_shutdown ();
}

/*
 * la_coordinator_finalize - release the coordinator's queues
 *
 * return: none
 *
 * Note: called after the workers are joined. Tasks still queued are dropped; they were never retired, so a
 *       restart reads them again.
 */
void
la_coordinator_finalize (void)
{
  la_task_queue_final ();
  la_result_queue_final ();
  la_Coordinator_initialized = false;
}

/*
 * la_coordinator_set_live_workers - limit dispatch to the workers that started
 *
 * return: none
 *
 *   live_workers(in): indexes of the workers that started, in increasing order
 *   live_worker_count(in): number of entries in live_workers; at least one
 *
 * Note: called once after the workers have started and before the first task is submitted; until then every
 *       configured worker is taken as live.
 */
void
la_coordinator_set_live_workers (const int *live_workers, int live_worker_count)
{
  assert (la_Coordinator_initialized);
  assert (live_workers != NULL);
  assert (live_worker_count > 0 && live_worker_count <= la_Coordinator_config.worker_count);

  for (int i = 0; i < live_worker_count; i++)
    {
      assert (live_workers[i] >= 0 && live_workers[i] < la_Coordinator_config.worker_count);
      la_Coordinator_live_workers[i] = live_workers[i];
    }
  la_Coordinator_live_worker_count = live_worker_count;
  la_Coordinator_next_worker = 0;
}

/*
 * la_coordinator_pending_may_release - whether a pass over the parked tasks may release one now
 *
 * return: true when something a parked task waits for may have changed since the last pass
 *
 * Note: a parked task is released by a completion, by the dispatch of an earlier task it waits for, or by room
 *       in a worker queue. The checks below, in order:
 *       1. No pass has run since the coordinator started, so there is nothing to compare with.
 *       2. A task waits for room in a worker queue, and that worker's queue has dropped to
 *          LA_COORDINATOR_ROOM_RESCAN_QUEUED tasks.
 *       3. A task waits for units on several workers to complete, and a task completed since the last pass.
 *       4. A task waits for an earlier task to be dispatched, and a task was dispatched since the last pass.
 *          Dispatches happen on almost every call, so they count only while such a task waits.
 */
static bool
la_coordinator_pending_may_release (void)
{
  if (!la_Coordinator_pending_scan_valid)
    {
      return true;
    }

  for (int w = 0; la_Coordinator_pending_room_workers != 0 && w < la_Coordinator_config.worker_count; w++)
    {
      if ((la_Coordinator_pending_room_workers & LA_COORDINATOR_WORKER_BIT (w))
	  && la_task_queue_get_queued (w) <= LA_COORDINATOR_ROOM_RESCAN_QUEUED)
	{
	  return true;
	}
    }

  /* a completion matters only to a task waiting for units on several workers; under a chain parked for room,
   * every taskless unit the coordinator completes would otherwise walk the whole list again */
  if (la_Coordinator_pending_waits_completion
      && la_Coordinator_pending_seen_completion != la_gate_get_completion_version ())
    {
      return true;
    }

  if (la_Coordinator_pending_waits_dispatch
      && la_Coordinator_pending_seen_dispatch != la_gate_get_dispatch_version ())
    {
      return true;
    }

  return false;
}

/*
 * la_coordinator_drain_ready - dispatch the parked tasks that may run now
 *
 * return: NO_ERROR or an error code
 *
 * Note: a parked task runs now when its earlier units are all applied (any worker), or when the unfinished ones
 *       are all on one worker (that worker). Tasks are released in pending-list order.
 */
static int
la_coordinator_drain_ready (void)
{
  bool behind_parked;
  UINT64 pass_completion;
  int error;

  /* la_coordinator_pending_may_release compares what the parked tasks wait for (completions, dispatches, queue
   * room) with what the last pass saw; no change, or no parked task at all, means a pass would release nothing */
  if (la_pending_is_empty () || !la_coordinator_pending_may_release ())
    {
      return NO_ERROR;
    }

  /* A dispatch in this pass can wait for an in-flight slot (la_coordinator_wait_for_inflight_slot) and record a
   * completion there. A task the pass already left parked may wait for it, so the pass counts only the completions
   * recorded before it started; a later one makes the next call pass again. */
  pass_completion = la_gate_get_completion_version ();

  /* the route calls of this pass record what the tasks left parked wait for */
  la_Coordinator_pending_waits_dispatch = false;
  la_Coordinator_pending_waits_completion = false;
  la_Coordinator_pending_commit_workers = 0;
  la_Coordinator_pending_commit_pos = -1;
  la_Coordinator_pending_room_workers = 0;
  error = la_pending_release_routable (la_coordinator_route, la_coordinator_any_queue_has_room,
				       la_coordinator_release_parked, &behind_parked);
  if (error != NO_ERROR)
    {
      return error;
    }
  /* A task passed over behind an earlier parked one needs no wakeup of its own: that one is released only by a
   * pass, which goes on to the tasks behind it. Counting it as waiting for a dispatch made every later dispatch
   * walk the list again. */
  (void) behind_parked;
  if (la_Coordinator_pending_waits_completion)
    {
      /* the workers holding those units would keep them uncommitted to the end of the commit interval; the other
       * workers go on with their batches */
      la_coordinator_request_commit_workers (la_Coordinator_pending_commit_workers, la_Coordinator_pending_commit_pos);
    }

  /* a task left parked waits for a completion, for queue room, or for the dispatch of an earlier task that is
   * itself still parked; the completions are compared from the start of the pass (above), the dispatches from now */
  la_Coordinator_pending_seen_completion = pass_completion;
  la_Coordinator_pending_seen_dispatch = la_gate_get_dispatch_version ();
  la_Coordinator_pending_scan_valid = true;

  return NO_ERROR;
}

/*
 * la_coordinator_request_commit - ask the workers to commit their open transactions, unless the last request still
 *                                 covers every unit
 *
 * Note: a worker answers a request by committing its open transaction after its current task. The request does not
 *       reach a task queued after it (LA_TASK.commit_request_seq), nor the tasks a worker takes after answering it
 *       (LA_WORKER_BATCH.answered_request_seq), whose commit shows as a completion. A request is sent again only
 *       after one of the two.
 */
static void
la_coordinator_request_commit (void)
{
  UINT64 completion = la_gate_get_completion_version ();

  if (completion == la_Coordinator_requested_completion
      && la_Coordinator_queued_count == la_Coordinator_requested_queued)
    {
      return;
    }

  la_Coordinator_requested_completion = completion;
  la_Coordinator_requested_queued = la_Coordinator_queued_count;
  la_task_queue_request_commit ();
}

/*
 * la_coordinator_request_commit_workers - ask the workers in worker_mask to commit their open transactions, unless a
 *                                         request since the last completion or queued task already asked each of them
 *   worker_mask(in): bit w for worker w
 *   request_pos(in): the latest dependency, as a position (la_gate_lsa_to_int), of the parked tasks waiting for them
 *
 * Note: a task parked behind units on several workers waits only for the workers holding those units, so only they
 *       are asked. Asking every worker (la_coordinator_request_commit) would end the batch of every worker at each
 *       completion while tasks keep parking, and the workers would commit after every task or so.
 */
static void
la_coordinator_request_commit_workers (UINT64 worker_mask, std::int64_t request_pos)
{
  UINT64 completion = la_gate_get_completion_version ();

  if (completion != la_Coordinator_targeted_completion || la_Coordinator_queued_count != la_Coordinator_targeted_queued)
    {
      la_Coordinator_targeted_completion = completion;
      la_Coordinator_targeted_queued = la_Coordinator_queued_count;
      la_Coordinator_targeted_workers = 0;
    }

  worker_mask &= ~la_Coordinator_targeted_workers;
  if (worker_mask == 0)
    {
      return;
    }

  la_Coordinator_targeted_workers |= worker_mask;
  la_task_queue_request_commit_workers (worker_mask, request_pos);
}

/*
 * la_coordinator_wait_for_commit_order_slot - make room in the commit-order ring
 *
 * return: NO_ERROR or an error code
 *
 * Note: the coordinator stops accepting new commits but keeps collecting results so the frontier can advance.
 */
static int
la_coordinator_wait_for_commit_order_slot (void)
{
  int error;

  while (la_gate_order_get_count () >= la_Coordinator_config.commit_order_capacity)
    {
      if (la_Coordinator_config.shutdown_requested (la_Coordinator_config.context))
	{
	  return ER_FAILED;
	}

      error = la_coordinator_collect_and_retire ();
      if (error != NO_ERROR)
	{
	  return error;
	}

      if (la_gate_order_get_count () >= la_Coordinator_config.commit_order_capacity)
	{
	  /* the frontier moves when the workers commit */
	  la_coordinator_request_commit ();
	  (void) la_result_queue_wait_for_result (100);
	}
    }

  return NO_ERROR;
}

/*
 * la_coordinator_wait_for_pending_room - wait until the pending list holds fewer than LA_COORDINATOR_PENDING_MAX tasks
 *
 * return: NO_ERROR or an error code
 *
 * Note: the parked tasks wait only for units read before them (completions, dispatches or queue room), so they are
 *       released without the tasks not read yet, and waiting here cannot stop them.
 */
static int
la_coordinator_wait_for_pending_room (void)
{
  int error;

  while (la_pending_get_count () >= LA_COORDINATOR_PENDING_MAX)
    {
      if (la_Coordinator_config.shutdown_requested (la_Coordinator_config.context))
	{
	  return ER_FAILED;
	}

      error = la_coordinator_collect_and_retire ();
      if (error != NO_ERROR)
	{
	  return error;
	}

      error = la_coordinator_drain_ready ();
      if (error != NO_ERROR)
	{
	  return error;
	}

      if (la_pending_get_count () >= LA_COORDINATOR_PENDING_MAX)
	{
	  /* a result means a completion; queue room comes without one, so the wait is short. A pass that leaves a
	   * task waiting for units on several workers has asked them to commit (la_coordinator_drain_ready). */
	  (void) la_result_queue_wait_for_result (LA_COORDINATOR_PENDING_WAIT_MSEC);
	}
    }

  return NO_ERROR;
}

/*
 * la_coordinator_queues_empty - check whether every live worker's queue is empty
 *
 * return: true when no task waits in a queue
 */
static bool
la_coordinator_queues_empty (void)
{
  for (int i = 0; i < la_Coordinator_live_worker_count; i++)
    {
      if (la_task_queue_get_queued (la_Coordinator_live_workers[i]) > 0)
	{
	  return false;
	}
    }

  return true;
}

/*
 * la_coordinator_wait_for_read_ahead_budget - before a unit is submitted, wait while the items read ahead are over
 *                                             their share of the memory limit
 *
 * return: NO_ERROR or an error code
 *
 * Note: The coordinator reads ahead as far as the queues, the pending list and the ring allow, and every unit it
 *       reads keeps its items until a worker has applied them. Their memory is not in the bookkeeping the ring is
 *       sized by, so the coordinator stops reading here while it is over budget (read_ahead_over_budget).
 *
 *       A worker frees the items of a unit as it applies them (handing them back to this thread), not when it
 *       commits, so the wait mostly waits for the queued units to be applied. It keeps collecting and retiring
 *       results meanwhile, as the other waits do, and stops on a shutdown request or on a worker's error result.
 *       Once no task is left in a queue, what is still charged belongs to units being applied, in the workers' open
 *       transactions, or to the transactions not submitted yet; the workers are then asked to commit, so that the
 *       units in flight retire instead of waiting for the commit interval.
 *
 *       The wait ends as soon as a unit in flight retires, not when all of them have: over the budget, one unit
 *       goes for each one that retires, so the units in flight stay as many as when the budget was reached and the
 *       workers keep applying them side by side. Waiting for all of them would apply one unit at a time when the
 *       charge is held by what waiting cannot free (open master transactions, parked tasks, the items a worker has
 *       not handed back yet). It also ends when no unit is in flight: nothing would free an item then, and the unit
 *       at hand must go. A unit larger than the whole budget therefore goes alone, and a long transaction keeps only
 *       its first item.
 */
static int
la_coordinator_wait_for_read_ahead_budget (void)
{
  int error;
  int inflight_at_start;

  if (la_Coordinator_config.read_ahead_over_budget == NULL)
    {
      return NO_ERROR;
    }

  inflight_at_start = la_inflight_get_count ();
  while (inflight_at_start > 0 && la_Coordinator_config.read_ahead_over_budget (la_Coordinator_config.context))
    {
      if (la_Coordinator_config.shutdown_requested (la_Coordinator_config.context))
	{
	  return ER_FAILED;
	}

      error = la_coordinator_collect_and_retire ();
      if (error != NO_ERROR)
	{
	  return error;
	}

      if (la_inflight_get_count () < inflight_at_start
	  || !la_Coordinator_config.read_ahead_over_budget (la_Coordinator_config.context))
	{
	  break;
	}

      if (la_coordinator_queues_empty ())
	{
	  la_coordinator_request_commit ();
	}
      (void) la_result_queue_wait_for_result (LA_COORDINATOR_BUDGET_WAIT_MSEC);
    }

  return NO_ERROR;
}

/*
 * la_coordinator_enqueue_task - record and enqueue one runnable task
 *
 * return: NO_ERROR or an error code
 *
 *   task_in(in/out): task to dispatch; apply is cleared when in-flight takes ownership
 *   sched_status(in): reason the task is being dispatched
 *   worker(in): the worker whose queue takes the task
 *
 * Note: the steps, in order:
 *       1. Lock the slave DB name through before_dispatch when the task applies rows not yet committed.
 *       2. Wait until the in-flight list has a free entry, retiring worker results meanwhile.
 *       3. Record the worker as the owner of the task on the commit-order ring.
 *       4. Push the task into the in-flight list, which takes its apply and gives the dispatch number.
 *       5. Count one more queued task (la_Coordinator_queued_count) and push the task into the worker's queue.
 */
static int
la_coordinator_enqueue_task (LA_TASK *task_in, LA_SCHED_STATUS sched_status, int worker)
{
  LA_TASK task;
  UINT64 dispatch_seq = 0;
  int error;

  assert (task_in != NULL);

  task = *task_in;
  if (task.ready_ns == 0)
    {
      task.ready_ns = la_monotonic_now_ns ();
    }

  error = la_Coordinator_config.before_dispatch (la_Coordinator_config.context, &task);
  if (error != NO_ERROR)
    {
      return error;
    }

  error = la_coordinator_wait_for_inflight_slot ();
  if (error != NO_ERROR)
    {
      return error;
    }

  /* record the owner on the ring, so a later unit waiting for this one can follow it to the same worker; before
   * the in-flight list takes the task, so a failure leaves the task with the caller */
  assert (worker >= 0 && worker < la_Coordinator_config.worker_count);
  error = la_gate_set_owner (&task.commit_lsa, worker, task.is_heavy);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* before the queue push, so every worker result has a matching dispatch number */
  error = la_inflight_push (task.apply, task.tranid, task.rectype, &dispatch_seq);
  if (error != NO_ERROR)
    {
      return error;
    }
  task_in->apply = NULL;
  task.dispatch_seq = dispatch_seq;

  if (sched_status == LA_SCHED_DISPATCHED && task.has_items && task.rectype == LOG_COMMIT)
    {
      la_stat_count_dispatch_direct ();
    }
  la_coordinator_trace_schedule (&task, sched_status, dispatch_seq);

  task.queue_enter_ns = la_monotonic_now_ns ();
  /* a commit request made after this counts for the batch the task opens (see LA_TASK.commit_request_seq) */
  task.commit_request_seq = la_task_queue_get_commit_request_seq ();
  /* the log is being read again: workers go back to holding their transactions on an empty queue */
  la_task_queue_set_caught_up (false);

  la_Coordinator_queued_count++;
  la_Coordinator_last_queued_ns = task.queue_enter_ns;

  return la_task_queue_push (&task, worker);
}

/*
 * la_coordinator_queue_has_room - check whether one more task fits in a worker's queue
 *
 * return: true when the task queue of worker has room
 *
 *   worker(in): the worker
 *
 * Note: reads the queue's count without the lock the workers take tasks under. Only the coordinator pushes, so the
 *       count it reads is never below the real one, and room it sees is still there when it pushes.
 */
static bool
la_coordinator_queue_has_room (int worker)
{
  return la_task_queue_get_queued (worker) < LA_TASK_QUEUE_CAPACITY;
}

/*
 * la_coordinator_any_queue_has_room - check whether some live worker's queue has room for one more task
 *
 * return: true when at least one live worker can take a task
 *
 * Note: a released task always goes into a queue, so with every queue full a pass over the parked tasks stops.
 *       The tasks it did not reach wait for room, like those la_coordinator_route finds with every queue full.
 */
static bool
la_coordinator_any_queue_has_room (void)
{
  for (int k = 0; k < la_Coordinator_live_worker_count; k++)
    {
      if (la_coordinator_queue_has_room (la_Coordinator_live_workers[k]))
	{
	  return true;
	}
    }

  for (int k = 0; k < la_Coordinator_live_worker_count; k++)
    {
      la_Coordinator_pending_room_workers |= LA_COORDINATOR_WORKER_BIT (la_Coordinator_live_workers[k]);
    }

  return false;
}

/*
 * la_coordinator_release_parked - dispatch a parked task that la_coordinator_route let go
 *
 * return: NO_ERROR or an error code
 *
 *   task(in/out): the released task; dropped when it cannot be queued
 *   worker(in): the worker route chose
 */
static int
la_coordinator_release_parked (LA_TASK *task, int worker)
{
  int error = la_coordinator_enqueue_task (task, LA_SCHED_RELEASED, worker);

  /* the task is already off the pending list, so nothing else frees its items; the applier stops on the error and
   * the next run reads the transaction again after committed_lsa */
  if (error != NO_ERROR && task->apply != NULL)
    {
      la_Coordinator_config.discard_task (la_Coordinator_config.context, task);
    }

  return error;
}

/*
 * la_coordinator_route - decide whether a task may be dispatched now, and to which worker
 *
 * return: true with *worker set when the task may be dispatched now
 *
 *   task(in): task to dispatch
 *   worker(out): the chosen worker
 *
 * Note:
 *   A task whose predecessors are all applied goes to the live worker with the fewest tasks in its queue, among
 *   those whose queue has room. A task whose unfinished predecessors were all dispatched to one worker goes to
 *   that worker: it applies its queue in order on one connection, so the task runs after them, in the same open slave
 *   transaction or a later one. Otherwise the task waits. A task waiting for units on several workers asks only
 *   the workers that hold them to commit once they have applied up to its dependency
 *   (la_coordinator_request_commit_workers); the other workers commit by their own batch limits, so independent
 *   tasks keep filling their batches.
 *
 *   Sending a task to another worker never breaks the order: while a predecessor is unfinished on worker A, the
 *   task can go only to A, and it may go elsewhere only after every predecessor is committed, so their changes
 *   are visible to any worker. What another worker costs is waiting: each worker applies in its own slave
 *   transaction, so a task on worker B cannot see A's uncommitted changes and has to wait until A commits by its
 *   own batch limits. Keeping a chain on one worker lets it continue in the same open transaction and commit in
 *   one batch.
 */
static bool
la_coordinator_route (const LA_TASK *task, int *worker)
{
  int live_worker_count = la_Coordinator_live_worker_count;
  int wait_reason;
  LA_GATE_ROUTE route;
  int chosen = -1;

  assert (task != NULL);
  assert (worker != NULL);
  /* with one worker, la_coordinator_submit_task dispatches every task directly and nothing is parked */
  assert (la_Coordinator_config.worker_count > 1);

  la_Coordinator_route_full_worker = -1;
  route = la_gate_route (&task->dependency_lsa, worker, &wait_reason, LA_TASK_GAP_LSA (task));
  if (route == LA_GATE_ROUTE_WORKER)
    {
      if (!la_coordinator_queue_has_room (*worker))
	{
	  la_Coordinator_pending_room_workers |= LA_COORDINATOR_WORKER_BIT (*worker);
	  la_Coordinator_route_full_worker = *worker;
	  return false;
	}

      return true;
    }

  if (route == LA_GATE_ROUTE_WAIT)
    {
      LA_WSET_TRACE (2, "coordinator route wait trid=%d commit_lsa=%lld|%d type=%d dependency=%lld|%d reason=%d\n",
		     task->tranid, LSA_AS_ARGS (&task->commit_lsa), task->rectype, LSA_AS_ARGS (&task->dependency_lsa),
		     wait_reason);
      if (wait_reason & 1)
	{
	  la_Coordinator_pending_waits_dispatch = true;
	}
      if (wait_reason & (2 | 4))
	{
	  la_Coordinator_pending_waits_completion = true;
	  la_Coordinator_pending_commit_workers |= la_gate_get_wait_owners ();
	  la_Coordinator_pending_commit_pos = MAX (la_Coordinator_pending_commit_pos,
					      la_gate_lsa_to_int (&task->dependency_lsa));
	}

      return false;
    }

  /* the live worker with room and the shortest queue; ties go round-robin */
  *worker = -1;
  for (int k = 0; k < live_worker_count; k++)
    {
      int pos = (la_Coordinator_next_worker + k) % live_worker_count;
      int i = la_Coordinator_live_workers[pos];

      if (!la_coordinator_queue_has_room (i))
	{
	  continue;
	}

      /* the first worker with room becomes the candidate; a later one replaces it only with fewer tasks queued, so
       * on a tie the worker met first from la_Coordinator_next_worker stays. The queue is compared, not the
       * unanswered tasks: those include the tasks in the worker's open transaction, which a worker that committed
       * last has few of, so comparing them would send every task to that worker while the others run dry. */
      if (*worker < 0 || la_task_queue_get_queued (i) < la_task_queue_get_queued (*worker))
	{
	  *worker = i;
	  chosen = pos;
	}
    }
  if (*worker < 0)
    {
      /* every live worker's queue is full */
      for (int k = 0; k < live_worker_count; k++)
	{
	  la_Coordinator_pending_room_workers |= LA_COORDINATOR_WORKER_BIT (la_Coordinator_live_workers[k]);
	}

      return false;
    }
  la_Coordinator_next_worker = (chosen + 1) % live_worker_count;

  return true;
}

/*
 * la_coordinator_trace_schedule - trace one scheduling decision
 *
 * return: none
 */
static void
la_coordinator_trace_schedule (const LA_TASK *task, LA_SCHED_STATUS sched_status, UINT64 dispatch_seq)
{
  LA_WSET_TRACE (1, "coordinator schedule trid=%d commit_lsa=%lld|%d type=%d dependency=%lld|%d "
		 "status=%d dispatch=%llu\n",
		 task->tranid, LSA_AS_ARGS (&task->commit_lsa), task->rectype,
		 LSA_AS_ARGS (&task->dependency_lsa), (int) sched_status,
		 (unsigned long long) dispatch_seq);
}

/*
 * la_coordinator_drain_complete - check whether all accepted work is retired
 *
 * return: true if pending, in-flight and commit-order state are empty
 */
bool
la_coordinator_drain_complete (void)
{
  return (la_pending_is_empty () && la_inflight_get_count () == 0 && la_gate_order_get_count () == 0);
}

/*
 * la_coordinator_collect_and_retire - collect results and retire the completed dispatch prefix
 *
 * return: NO_ERROR or an error code
 */
int
la_coordinator_collect_and_retire (void)
{
  int error;

  error = la_coordinator_collect_results (0);
  if (error != NO_ERROR)
    {
      return error;
    }

  return la_coordinator_retire_results (0);
}

/*
 * la_coordinator_collect_and_retire_some - collect and retire up to LA_COORDINATOR_RETIRE_SLICE results
 *
 * return: NO_ERROR or an error code
 *
 * Note: for the calls between log records and submits; the rest is taken by the next call. The result queue holds
 *       every result of the commit-order capacity, so a worker never waits for room there meanwhile.
 */
int
la_coordinator_collect_and_retire_some (void)
{
  int error;

  error = la_coordinator_collect_results (LA_COORDINATOR_RETIRE_SLICE);
  if (error != NO_ERROR)
    {
      return error;
    }

  return la_coordinator_retire_results (LA_COORDINATOR_RETIRE_SLICE);
}

/*
 * la_coordinator_collect_results - consume the currently queued worker results
 *
 * return: NO_ERROR or an error code
 * limit(in): most results to take, or 0 for all of them
 */
static int
la_coordinator_collect_results (int limit)
{
  /* taken a few at a time under one lock; a worker queues the results of a whole commit at once */
  LA_RESULT results[LA_COORDINATOR_COLLECT_BATCH];
  int count;
  int collected = 0;
  int error;

  while ((limit == 0 || collected < limit)
	 && la_result_queue_try_pop_many (results, (limit == 0) ? LA_COORDINATOR_COLLECT_BATCH
					  : MIN (LA_COORDINATOR_COLLECT_BATCH, limit - collected), &count) == NO_ERROR)
    {
      collected += count;
      for (int i = 0; i < count; i++)
	{
	  error = la_coordinator_record_result (&results[i]);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  la_gate_advance_frontier ();

  return la_coordinator_drain_ready ();
}

/*
 * la_coordinator_record_result - attach one result and update completion state
 *
 * return: NO_ERROR or an error code
 */
static int
la_coordinator_record_result (LA_RESULT *result)
{
  int error;

  assert (result != NULL);
  assert (result->worker_idx >= 0 && result->worker_idx < la_Coordinator_config.worker_count);

  result->collected_ns = la_monotonic_now_ns ();

  error = la_inflight_attach_result (result);
  if (error != NO_ERROR)
    {
      return error;
    }

  la_stat_note_result_collected (result);

  if (result->error == NO_ERROR && (result->rectype == LOG_COMMIT || result->rectype == LOG_SYSOP_END))
    {
      la_gate_mark_completed (&result->commit_lsa);
    }

  return NO_ERROR;
}

/*
 * la_coordinator_complete_without_task - complete an apply unit that has nothing to apply
 *
 * return: NO_ERROR or an error code
 *
 *   lsa(in): position of the SYSOP_END or COMMIT to record and complete
 *
 * Note: the boundary still enters the commit-order ring so later dependencies can be released in order.
 */
int
la_coordinator_complete_without_task (const LOG_LSA *lsa)
{
  int error;

  assert (lsa != NULL);

  error = la_coordinator_wait_for_commit_order_slot ();
  if (error != NO_ERROR)
    {
      return error;
    }

  la_gate_set_initial_frontier (la_Coordinator_config.restart_lsa);

  error = la_gate_order_push (lsa);
  if (error != NO_ERROR)
    {
      return error;
    }

  la_gate_mark_without_task (lsa);
  la_gate_advance_frontier ();

  LA_WSET_TRACE (1, "coordinator complete_without_task lsa=%lld|%d\n",
		 LSA_AS_ARGS (lsa));

  return la_coordinator_drain_ready ();
}

/*
 * la_coordinator_pop_result - wait until one worker result can be removed
 *
 * return: NO_ERROR or ER_FAILED when shutdown is requested
 *   request_commit(in): ask the workers to commit their open transactions while waiting
 */
static int
la_coordinator_pop_result (LA_RESULT *result, bool request_commit)
{
  assert (result != NULL);

  while (true)
    {
      if (la_result_queue_try_pop (result) == NO_ERROR)
	{
	  return NO_ERROR;
	}

      if (la_Coordinator_config.shutdown_requested (la_Coordinator_config.context))
	{
	  return ER_FAILED;
	}

      /* a result arrives when its worker commits; one waiting for every task to retire asks the workers to commit
       * now rather than at the end of their commit interval */
      if (request_commit)
	{
	  la_coordinator_request_commit ();
	}
      (void) la_result_queue_wait_for_result (100);
    }
}

/*
 * la_coordinator_wait_until_retired - wait until every in-flight task is retired
 *
 * return: NO_ERROR or an error code
 */
static int
la_coordinator_wait_until_retired (void)
{
  LA_RESULT result;
  int error;

  while (la_inflight_get_count () > 0)
    {
      error = la_coordinator_pop_result (&result, true);
      if (error != NO_ERROR)
	{
	  return error;
	}

      error = la_coordinator_record_result (&result);
      if (error != NO_ERROR)
	{
	  return error;
	}

      la_gate_advance_frontier ();

      error = la_coordinator_retire_results (0);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  return NO_ERROR;
}

/*
 * la_coordinator_wait_for_inflight_slot - make room in the in-flight list
 *
 * return: NO_ERROR or an error code
 */
static int
la_coordinator_wait_for_inflight_slot (void)
{
  LA_RESULT result;
  int error;

  while (la_inflight_get_count () >= la_inflight_get_capacity ())
    {
      error = la_coordinator_retire_results (0);
      if (error != NO_ERROR)
	{
	  return error;
	}

      if (la_inflight_get_count () < la_inflight_get_capacity ())
	{
	  break;
	}

      error = la_coordinator_pop_result (&result, false);
      if (error != NO_ERROR)
	{
	  return error;
	}

      error = la_coordinator_record_result (&result);
      if (error != NO_ERROR)
	{
	  return error;
	}

      la_gate_advance_frontier ();

      error = la_coordinator_retire_results (0);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  return NO_ERROR;
}

/*
 * la_coordinator_retire_results - retire the completed prefix of the in-flight list
 *
 * return: NO_ERROR or an error code
 * limit(in): most entries to retire, or 0 for the whole completed prefix
 *
 * Note: a later result cannot release transaction state that precedes an unfinished entry.
 */
static int
la_coordinator_retire_results (int limit)
{
  LA_INFLIGHT_ENTRY *entry;
  const LA_RESULT *result;
  LOG_LSA frontier;
  bool has_frontier;
  int retired = 0;

  while ((limit == 0 || retired < limit) && (entry = la_inflight_peek ()) != NULL
	 && la_inflight_entry_has_result (entry))
    {
      retired++;
      result = la_inflight_entry_get_result (entry);
      assert (result != NULL);

      if (result->error != NO_ERROR)
	{
	  LA_WSET_TRACE (1, "coordinator result trid=%d commit_lsa=%lld|%d type=%d worker=%d error=%d\n",
			 result->tranid, LSA_AS_ARGS (&result->commit_lsa), result->rectype,
			 result->worker_idx, result->error);
	  if (retired > 1)
	    {
	      /* the entries before it did retire */
	      (void) la_Coordinator_config.store_progress (la_Coordinator_config.context);
	    }
	  return result->error;
	}

      LA_WSET_TRACE (1, "coordinator retire trid=%d commit_lsa=%lld|%d type=%d worker=%d dispatch=%llu\n",
		     result->tranid, LSA_AS_ARGS (&result->commit_lsa),
		     result->rectype, result->worker_idx,
		     (unsigned long long) la_inflight_entry_get_dispatch_seq (entry));

      /* the call must stay outside assert(): a release build drops the whole assert expression */
      has_frontier = la_gate_get_frontier (&frontier);
      assert (has_frontier);
      la_Coordinator_config.retire_entry (la_Coordinator_config.context, entry, has_frontier ? &frontier : NULL);
      la_inflight_pop ();
    }

  /* once for the entries retired here, not per entry: the store reads only the latest progress */
  if (retired > 0)
    {
      return la_Coordinator_config.store_progress (la_Coordinator_config.context);
    }

  return NO_ERROR;
}

/*
 * la_coordinator_drain - dispatch pending tasks and wait for all accepted work to retire
 *
 * return: NO_ERROR or an error code
 */
int
la_coordinator_drain (void)
{
  int error;

  do
    {
      error = la_coordinator_drain_ready ();
      if (error != NO_ERROR)
	{
	  return error;
	}

      error = la_coordinator_wait_until_retired ();
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  while (!la_pending_is_empty ());

  return NO_ERROR;
}

/*
 * la_coordinator_run_alone - drain existing work and run one task by itself
 *
 * return: NO_ERROR or an error code
 */
static int
la_coordinator_run_alone (LA_TASK *task)
{
  assert (task != NULL);

  int error = la_coordinator_drain ();
  if (error != NO_ERROR)
    {
      return error;
    }

  /* everything before it is retired, so any live worker may run it */
  error = la_coordinator_enqueue_task (task, LA_SCHED_DISPATCHED, la_Coordinator_live_workers[0]);
  if (error != NO_ERROR)
    {
      return error;
    }

  return la_coordinator_wait_until_retired ();
}

/*
 * la_coordinator_submit_task - register and schedule one assembled task
 *
 * return: NO_ERROR or an error code
 *
 *   task(in/out): task to dispatch now or retain until its dependency is complete
 *   commit_order(in): finish preceding work, then apply and retire this task before returning
 */
int
la_coordinator_submit_task (LA_TASK *task, bool commit_order)
{
  LOG_LSA dependency_lsa;
  bool dependency_ready;
  int worker;
  int error;

  assert (la_Coordinator_initialized);
  assert (task != NULL);

  task->created_ns = la_monotonic_now_ns ();

  error = la_coordinator_wait_for_read_ahead_budget ();
  if (error != NO_ERROR)
    {
      return error;
    }

  error = la_coordinator_wait_for_commit_order_slot ();
  if (error != NO_ERROR)
    {
      return error;
    }

  la_gate_set_initial_frontier (la_Coordinator_config.restart_lsa);

  LSA_COPY (&dependency_lsa, &task->dependency_lsa);
  if (la_gate_bound_dependency (&task->dependency_lsa))
    {
      task->dependency_exact = false;
      LA_WSET_TRACE (1, "coordinator label lowered trid=%d commit_lsa=%lld|%d label=%lld|%d "
		     "dependency=%lld|%d\n",
		     task->tranid, LSA_AS_ARGS (&task->commit_lsa),
		     LSA_AS_ARGS (&dependency_lsa), LSA_AS_ARGS (&task->dependency_lsa));
    }

  error = la_gate_order_push (&task->commit_lsa);
  if (error != NO_ERROR)
    {
      return error;
    }

  LSA_COPY (&task->prev_unit_lsa, &la_Coordinator_last_submitted_lsa);
  LSA_COPY (&la_Coordinator_last_submitted_lsa, &task->commit_lsa);

  if (commit_order)
    {
      return la_coordinator_run_alone (task);
    }

  if (la_Coordinator_config.worker_count == 1)
    {
      assert (la_pending_is_empty ());
      if (la_Coordinator_config.run_each_task_alone)
	{
	  return la_coordinator_run_alone (task);
	}
      /* the worker's queue is smaller than its share of the ring, which also holds its open transaction */
      while (!la_coordinator_queue_has_room (la_Coordinator_live_workers[0]))
	{
	  bool has_room;

	  error = la_task_queue_wait_room (la_Coordinator_live_workers[0], LA_COORDINATOR_ROOM_WAIT_MSEC, &has_room);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }

	  if (has_room)
	    {
	      break;
	    }

	  /* a worker that stopped on an error frees no slot: its result or the shutdown request ends the wait */
	  if (la_Coordinator_config.shutdown_requested (la_Coordinator_config.context))
	    {
	      return ER_FAILED;
	    }

	  error = la_coordinator_collect_and_retire ();
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
      return la_coordinator_enqueue_task (task, LA_SCHED_DISPATCHED, la_Coordinator_live_workers[0]);
    }

  error = la_coordinator_drain_ready ();
  if (error != NO_ERROR)
    {
      return error;
    }

  dependency_ready = la_gate_is_satisfied (&task->dependency_lsa, LA_TASK_GAP_LSA (task));
  if (dependency_ready)
    {
      task->ready_ns = la_monotonic_now_ns ();
    }

  /* dispatch now when the dependency is satisfied or every unfinished predecessor is in one
   * worker's queue or open slave transaction */
  for (;;)
    {
      bool has_room;

      if (la_coordinator_route (task, &worker))
	{
	  return la_coordinator_enqueue_task (task, LA_SCHED_DISPATCHED, worker);
	}

      /* A task that can go only to a worker whose queue is full waits here for room, as with one worker, instead of
       * being parked. That worker is already a full queue behind, so its pace bounds the apply anyway, and the
       * other workers keep a queue of their own. Parked, a chain on one worker (one serial, one row) would fill the
       * pending list with nearly every task read, and each pass over it would walk them all. */
      if (la_Coordinator_route_full_worker < 0)
	{
	  if (la_pending_get_count () < LA_COORDINATOR_PENDING_MAX)
	    {
	      break;
	    }

	  /* The task is routed first and waits for room in the pending list only when it has to be parked: a task
	   * that may go now is never held back by a full pending list. After the wait it is routed again before it
	   * is parked. The wait runs passes over the parked tasks, and a pass first clears what the earlier routes
	   * recorded (room bits, wait flags) and sets only those of the tasks already in the list. Parked on the
	   * route from before the wait, the task would be left with nothing to rescan it, and the gap-free frontier
	   * would stop at it while every later task is applied. */
	  error = la_coordinator_wait_for_pending_room ();
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  continue;
	}

      error = la_task_queue_wait_room (la_Coordinator_route_full_worker, LA_COORDINATOR_ROOM_WAIT_MSEC, &has_room);
      if (error != NO_ERROR)
	{
	  return error;
	}

      if (has_room)
	{
	  /* route again: the predecessors may have completed meanwhile, which lets the task go to any worker */
	  continue;
	}

      /* a worker that stopped on an error frees no slot: its result or the shutdown request ends the wait */
      if (la_Coordinator_config.shutdown_requested (la_Coordinator_config.context))
	{
	  return ER_FAILED;
	}

      error = la_coordinator_collect_and_retire_some ();
      if (error != NO_ERROR)
	{
	  return error;
	}

      error = la_coordinator_drain_ready ();
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  if (!dependency_ready)
    {
      task->pending_begin_ns = la_monotonic_now_ns ();
    }

  /* parked waiting for units on several workers: as after a pass, those workers would keep them uncommitted to the
   * end of the commit interval, and no completion would come to start the next pass */
  if (la_Coordinator_pending_waits_completion)
    {
      la_coordinator_request_commit_workers (la_Coordinator_pending_commit_workers, la_Coordinator_pending_commit_pos);
    }

  error = la_pending_push (task);
  if (error == NO_ERROR && task->has_items && task->rectype == LOG_COMMIT)
    {
      la_stat_count_dispatch_parked ();
    }
  la_coordinator_trace_schedule (task, LA_SCHED_PARKED, UINT64_MAX);

  return error;
}

/*
 * la_coordinator_last_queued_ns - when the coordinator last pushed a task to a worker queue
 *
 * return: la_monotonic_now_ns of the last push, 0 before the first
 */
UINT64
la_coordinator_last_queued_ns (void)
{
  return la_Coordinator_last_queued_ns;
}
