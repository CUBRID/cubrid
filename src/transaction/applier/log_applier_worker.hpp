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
 * log_applier_worker.hpp - interface for parallel apply worker threads
 *
 * A worker owns one thread and one server connection. This module manages thread and session life
 * cycles and the task loop. Worker-local apply buffers are managed by log_applier_worker_context;
 * log_applier.c supplies the operation that applies one task.
 */

#ifndef _LOG_APPLIER_WORKER_HPP_
#define _LOG_APPLIER_WORKER_HPP_

#include <pthread.h>

#include "porting.h"
#include "heartbeat.h"		/* HB_MAX_APPLY_WORKER_COUNT */
#include "log_applier_task.hpp"
#include "log_applier_task_queue.hpp"	/* LA_TASK_QUEUE_CAPACITY */
#include "log_applier_result.hpp"
#include "log_applier_worker_context.hpp"

#define LA_MAX_WORKER_COUNT         HB_MAX_APPLY_WORKER_COUNT	/* per-worker arrays are this long; the number of
								 * workers actually started is ha_apply_worker_count */

/* A worker applies the tasks it takes into one open slave transaction and commits them together, so a
 * transaction on the master does not cost a commit and a log flush on the slave. It commits when:
 *   - the transaction has been open for the commit interval, whether tasks are still queued or the queue is empty.
 *     The interval is the one the serial applier commits at: the coordinator adapts it to the apply delay up to
 *     ha_applylogdb_max_commit_interval_in_msecs (la_get_adaptive_time_commit_interval) and hands it to the
 *     workers (la_worker_set_commit_interval), so a slave behind commits about once per maximum interval
 *   - the transaction holds LA_WORKER_CONFIG.batch_max_tasks tasks, a memory bound (la_worker_batch_max_tasks) that
 *     a backlog should not reach before the commit interval
 *   - a statement task comes, which runs in a transaction of its own: the open transaction is committed before it
 *     and the statement's own after it
 *   - the coordinator asked every worker to commit (la_task_queue_request_commit): at the points the serial applier
 *     committed at (no transaction left half read, a change of the applier state), when it waits for every task to
 *     retire, or when the commit-order ring is full. The worker commits after the task at hand, or on an empty queue
 *   - the coordinator asked this worker to commit up to a position (la_task_queue_request_commit_workers), for
 *     parked tasks that wait for its units: when the transaction holds a task at or before that position, before
 *     the first task past it, or on an empty queue. Committing after that task instead would keep the parked tasks
 *     waiting for it
 *   - its queue is empty after the coordinator has read all of the copied log and has handed out no task for
 *     LA_CAUGHT_UP_SETTLE_MSECS (la_task_queue_set_caught_up), so a slave that has caught up shows the last
 *     transactions without waiting for the interval, while transactions that keep coming are committed at the
 *     interval
 * The interval bounds how late the changes show on the slave and how long their locks are held, as in the serial
 * applier; a commit costs a log flush, so on a device with slow syncs committing more often slows the apply.
 *
 * The task limit only bounds memory: every task a worker has not committed keeps a result in the worker's batch,
 * an in-flight entry and a slot in the result queue and on the commit-order ring until it retires. A fixed count
 * would decide the commit instead of the interval on a fast slave, so the limit is derived from
 * ha_apply_max_mem_size instead and set once at start (la_worker_batch_max_tasks).
 *
 * ha_apply_max_mem_size is shared as follows:
 *   - LA_WORKER_BATCH_MEM_PERCENT (30%) for the bookkeeping of the tasks not retired yet. The ring, the in-flight
 *     list and the result queue are allocated at start, so this share is already in the virtual size the memory
 *     check (la_check_mem_size) takes as its baseline.
 *   - LA_READ_AHEAD_ITEM_MEM_PERCENT (20%) for the replication items the coordinator has made and not freed yet:
 *     those of the transactions it is still reading and of the tasks parked, queued or being applied. The bookkeeping
 *     above does not count them, and a task holds up to LA_MAX_REPL_ITEMS (1,000) of them before it becomes a long
 *     transaction that keeps only its first, so without a bound of their own a backlog of 999-row transactions
 *     filled the worker queues with items and took applylogdb past its memory limit. The coordinator charges each
 *     item it makes with the bytes it allocated for it and, before it submits a unit, waits while the charge is over
 *     this share (la_coordinator_wait_for_read_ahead_budget).
 *   - the rest (50%) for the process itself: the client library, the log page buffer and a malloc arena per worker,
 *     and the items of the one unit the coordinator always lets through when none of its units is in flight.
 * With the default 500 MB that is 150 MB of bookkeeping and 100 MB of items, about 400,000 small items.
 */
/* share of ha_apply_max_mem_size, in percent, for the bookkeeping of tasks not committed yet */
#define LA_WORKER_BATCH_MEM_PERCENT 30
/* bounds of the per-worker task limit derived from it */
#define LA_WORKER_BATCH_MIN_TASKS 1024
#define LA_WORKER_BATCH_LIMIT_TASKS 1000000
/* share of ha_apply_max_mem_size, in percent, for the items the coordinator has made and not freed yet */
#define LA_READ_AHEAD_ITEM_MEM_PERCENT 20
/* bookkeeping bytes per uncommitted task: its result in the batch, in the result queue and in the in-flight entry,
 * plus the entry's own fields and the commit-order ring slot */
#define LA_WORKER_TASK_BOOKKEEPING_BYTES (3 * sizeof (LA_RESULT) + 64)

/* Size of the gate's commit-order ring: the most apply units read from the log that the gap-free frontier has
 * not passed yet, whether parked, queued, running, or finished but waiting behind an earlier one. Each worker may
 * hold a full queue and a full open transaction. The in-flight list and the result queue are sized by it too, so
 * none of them can fill. When the ring is full the coordinator stops reading the log and only collects results
 * until the frontier moves. */
#define LA_COMMIT_ORDER_CAPACITY(worker_count, batch_max_tasks) \
  ((worker_count) * (LA_TASK_QUEUE_CAPACITY + (batch_max_tasks)))

typedef struct la_worker LA_WORKER;
struct la_worker
{
  pthread_t tid;
  int index;			/* slot in the worker array, set at start; identifies the worker and attributes
				 * per-worker stats */
  bool started;			/* a thread exists for this slot and must be joined */

  /* debug only: loose hint for status output; drain decisions use the coordinator's in-flight list, so no
   * strict synchronization is needed */
  bool busy;
};

/* a worker thread's own client connection to the server */
typedef struct la_worker_session LA_WORKER_SESSION;
struct la_worker_session
{
  bool client_context_started;
};

/* Applies one transaction on the calling worker and fills in its result; owned by log_applier.c. */
typedef void (*LA_WORKER_RUN_TASK_FUNC) (LA_APPLY_WORKER_CONTEXT *context, LA_TASK *task, int trace_level,
    unsigned long long *applied_item_count, LA_RESULT *result);

/* Flushes and commits the tasks applied in the worker's open slave transaction; results are those of the tasks, in the
 * order they were applied. Owned by log_applier.c. */
typedef int (*LA_WORKER_COMMIT_BATCH_FUNC) (LA_APPLY_WORKER_CONTEXT *context, int task_count,
    unsigned long long applied_item_count, LA_RESULT *results);

/* Rolls back the worker's open slave transaction; owned by log_applier.c. */
typedef void (*LA_WORKER_ABORT_BATCH_FUNC) (LA_APPLY_WORKER_CONTEXT *context);

/* Tells the applier to stop: no worker is left, or a worker hit an error it cannot continue after. error is that
 * error; the applier returns the first one it is given when nothing else stopped it first. */
typedef void (*LA_WORKER_REQUEST_SHUTDOWN_FUNC) (int error);

/* Tells whether the applier is stopping, so a worker-module wait can give up; owned by log_applier.c. */
typedef bool (*LA_WORKER_SHUTDOWN_REQUESTED_FUNC) (void);

/* Releases what run_task kept in the context; called while the worker's connection is still open. */
typedef void (*LA_WORKER_END_CONTEXT_FUNC) (LA_APPLY_WORKER_CONTEXT *context);

/* The class the task being applied wrote rows of, for the worker's trace; NULL when none or more than one. Owned by
 * log_applier.c and kept per worker thread, not in the result, which crosses to the coordinator for every task. May
 * be left NULL in the config. */
typedef const char * (*LA_WORKER_TASK_CLASS_FUNC) (void);

/* The worker stops applying for a while: it is about to wait for tasks or to commit. run_task shows a task as the
 * worker's current one, and this ends that, so tasks applied back to back are not ended and begun one by one. */
typedef void (*LA_WORKER_IDLE_FUNC) (LA_APPLY_WORKER_CONTEXT *context);

typedef struct la_worker_config LA_WORKER_CONFIG;
struct la_worker_config
{
  int db_page_size;		/* sizes each worker's unzip buffers and record pool */
  int recdes_pool_size;		/* records per worker; the flush batch size */
  int trace_level;		/* ha_writeset_trace_level, read once at start */
  LA_WORKER_RUN_TASK_FUNC run_task;
  LA_WORKER_COMMIT_BATCH_FUNC commit_batch;
  LA_WORKER_ABORT_BATCH_FUNC abort_batch;
  LA_WORKER_REQUEST_SHUTDOWN_FUNC request_shutdown;
  LA_WORKER_SHUTDOWN_REQUESTED_FUNC shutdown_requested;
  LA_WORKER_END_CONTEXT_FUNC end_context;
  LA_WORKER_TASK_CLASS_FUNC task_class;
  LA_WORKER_IDLE_FUNC idle;	/* may be left NULL */
  int batch_max_msec;		/* commit interval until la_worker_set_commit_interval sets another:
				 * ha_applylogdb_max_commit_interval_in_msecs */
  int batch_max_tasks;		/* memory bound on an open transaction: la_worker_batch_max_tasks */
};

extern int la_worker_batch_max_tasks (int max_mem_size_mb, int worker_count);
extern UINT64 la_read_ahead_item_budget_bytes (int max_mem_size_mb);
extern void la_worker_set_commit_interval (int msec);
extern int la_worker_start (LA_WORKER *workers, int count, const LA_WORKER_CONFIG *config);
extern int la_worker_wait_started (const LA_WORKER *workers, int count, int *live, int *live_count);
extern void la_worker_join (LA_WORKER *workers, int count);
extern int la_worker_start_session (LA_WORKER_SESSION *session, int sub_index);
extern void la_worker_end_session (LA_WORKER_SESSION *session);

#endif /* _LOG_APPLIER_WORKER_HPP_ */
