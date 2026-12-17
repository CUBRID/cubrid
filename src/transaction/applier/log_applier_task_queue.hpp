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
 * log_applier_task_queue.hpp - interface for the coordinator-to-worker task queues (one per worker)
 */

#ifndef _LOG_APPLIER_TASK_QUEUE_HPP_
#define _LOG_APPLIER_TASK_QUEUE_HPP_

#include "log_applier_task.hpp"		/* LA_TASK */

#include <cstdint>

#define LA_TASK_QUEUE_CAPACITY      1024	/* tasks one worker's queue holds: dispatched but not yet taken */
/* a worker that takes its queue down to this many wakes the coordinator waiting for results, so the coordinator
 * refills it with parked tasks before it runs dry (la_result_queue_wake_waiter) */
#define LA_TASK_QUEUE_ROOM_WAKE_QUEUED (LA_TASK_QUEUE_CAPACITY / 2)

extern int la_task_queue_init (int worker_count);
extern void la_task_queue_final (void);
extern int la_task_queue_push (const LA_TASK *task, int worker);
extern bool la_task_queue_is_full (int worker);
extern int la_task_queue_get_queued (int worker);
extern int la_task_queue_wait_room (int worker, int timeout_msec, bool *has_room);
extern void la_task_queue_wake_holding (void);
extern UINT64 la_task_queue_get_wake_seq (int worker);
extern void la_task_queue_request_commit (void);
extern UINT64 la_task_queue_get_commit_request_seq (void);
extern void la_task_queue_request_commit_workers (UINT64 worker_mask, std::int64_t request_pos);
extern std::int64_t la_task_queue_get_commit_request_pos (int worker);
extern void la_task_queue_set_caught_up (bool caught_up);
extern bool la_task_queue_is_caught_up (void);
extern int la_task_queue_pop_many (LA_TASK *tasks, int max, int *count, int worker, bool wait,
				   UINT64 hold_nsec, UINT64 wake_seq);
extern void la_task_queue_signal_shutdown (void);
extern int la_task_queue_get_count (void);
extern int la_task_queue_get_max_count (void);

#endif /* _LOG_APPLIER_TASK_QUEUE_HPP_ */
