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
 * log_applier_task.hpp - apply task assembled by the coordinator
 */

#ifndef _LOG_APPLIER_TASK_HPP_
#define _LOG_APPLIER_TASK_HPP_

#include "porting.h"
#include "log_lsa.hpp"
#include "storage_common.h"

#include <time.h>

/* repl_list that the coordinator pre-maps into each task; defined in log_applier.c. The task
 * only holds a pointer to it, so a forward declaration is enough here. */
typedef struct la_apply LA_APPLY;

/* Apply unit: ends at LOG_COMMIT or an independently applied LOG_SYSOP_END.
 * SYSOP fragment: replication items separated from the outer transaction at that SYSOP_END.
 * Task: one worker submission of a COMMIT's items or one or more SYSOP fragments.
 * Result: the outcome of processing a task, including errors; retired by the coordinator in dispatch order. */
typedef struct la_task LA_TASK;
#define LA_TASK_GAP_LSA(task) ((task)->dependency_exact ? &(task)->gap_lsa : (const LOG_LSA *) NULL)

struct la_task
{
  UINT64 dispatch_seq;		/* integer assigned at dispatch; matches the result to its in-flight entry */
  int tranid;
  int rectype;
  LOG_LSA commit_lsa;
  time_t log_record_time;
  LA_APPLY *apply;		/* repl_list pre-mapped by the coordinator so the worker never calls
				 * la_find_apply_list, avoiding the la_Info.repl_lists realloc / slot-reuse race */
  LOG_LSA hold_lsa;		/* apply->start_lsa when the task was made, NULL without a slot: the oldest log
				 * position the task may still read, kept by the pending list for required_lsa */
  bool has_items;		/* false for a commit without replicated items; the worker does not trace it */
  bool is_heavy;		/* the unit takes long to apply: a long transaction (more items than the applier keeps
				 * in memory) or one with LA_GATE_HEAVY_ITEMS items or more (la_gate_set_owner) */
  bool has_statement;		/* the transaction has a statement item (DDL); the worker applies the task in a slave
				 * transaction of its own, because the statement takes la_sql_compile_mutex and the
				 * worker must not hold a lock from other tasks then */
  LOG_LSA dependency_lsa;	/* master's dependency from LOG_DUMMY_WSET_LABEL before COMMIT or independent
				 * SYSOP_END; parallel dispatch waits until frontier reaches this LSA.
				 * NULL = no dependency */
  LOG_LSA gap_lsa;		/* CBRD-28762: with dependency_exact, the task needs only the unit at dependency_lsa and
				 * every unit up to gap_lsa (NULL: none), not the units between them */
  bool dependency_exact;	/* gap_lsa is in use; false: every unit up to dependency_lsa is needed */
  LOG_LSA prev_unit_lsa;	/* commit_lsa of the task submitted just before this one, set by
				 * la_coordinator_submit_task; NULL for the first. A worker that applied that task
				 * last in its open transaction knows no other worker applies anything between them,
				 * so one marker range covers both. Units without items are never submitted. */

  UINT64 commit_request_seq;	/* la_task_queue_get_commit_request_seq_of when the task entered its worker's queue; a
				 * commit request made after that counts for the batch the task opens, however late
				 * the worker takes the task */

  /* Monotonic timestamps used only for parallel-apply statistics. */
  UINT64 created_ns;		/* coordinator assembled the task */
  UINT64 pending_begin_ns;	/* dependency wait began; 0 when the task never waited for its dependency */
  UINT64 ready_ns;		/* dependency was satisfied; worker-capacity wait begins here */
  UINT64 queue_enter_ns;	/* task entered the shared task queue */
};

#endif /* _LOG_APPLIER_TASK_HPP_ */
