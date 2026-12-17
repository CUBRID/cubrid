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
 * log_applier_stat_internal.hpp - internal state shared by statistics modules
 */

#ifndef _LOG_APPLIER_STAT_INTERNAL_HPP_
#define _LOG_APPLIER_STAT_INTERNAL_HPP_

#include "log_applier_worker.hpp"

#include <pthread.h>
#include <atomic>
#include <sys/time.h>

typedef struct la_worker_live LA_WORKER_LIVE;
struct la_worker_live
{
  bool applying;
  LOG_LSA commit_lsa;
  time_t master_commit_time;
  struct timeval since;
};

typedef struct la_worker_stat LA_WORKER_STAT;
struct la_worker_stat
{
  UINT64 applied_task_count;
  UINT64 applied_row_count;
  UINT64 busy_usec;
  UINT64 queue_wait_usec;
  UINT64 error_count;
  LOG_LSA last_applied_commit_lsa;
  time_t last_applied_master_commit_time;
  struct timeval last_applied_time;
  int last_error_code;
  time_t last_error_time;

  bool stored;
  UINT64 stored_task_count;
  bool stored_applying;
  LOG_LSA stored_applying_lsa;
};

typedef struct la_apply_stat LA_APPLY_STAT;
struct la_apply_stat
{
  bool enabled;
  bool error_reported;
  UINT64 commit_read_count;
  UINT64 dispatch_direct_count;
  UINT64 dispatch_parked_count;
  UINT64 task_count;
  UINT64 dependency_wait_count;
  UINT64 dependency_wait_usec;
  UINT64 worker_wait_count;
  UINT64 worker_wait_usec;
  UINT64 queue_wait_usec;
  UINT64 result_collect_wait_usec;
  UINT64 total_task_usec;
  UINT64 total_worker_busy_usec;
  UINT64 out_of_order_completion_count;
  UINT64 run_start_ns;
  UINT64 last_concurrency_change_ns;
  UINT64 concurrency_usec[LA_MAX_WORKER_COUNT + 1];
  int running_worker_count;
  int max_running_worker_count;
  LOG_LSA max_completed_lsa;
  LA_WORKER_STAT workers[LA_MAX_WORKER_COUNT];
};

#if !defined (SERVER_MODE)
extern LA_APPLY_STAT la_Apply_stat;
extern LA_WORKER_LIVE la_Worker_live[LA_MAX_WORKER_COUNT];
/* Guards la_Worker_live[].applying together with the concurrency fields of la_Apply_stat. */
extern pthread_mutex_t la_Worker_live_lock;
#endif /* !SERVER_MODE */

/* Sequence of one la_Worker_live entry. Only the entry's own worker writes the entry: it makes the sequence odd,
 * writes, and makes it even again, so it takes no lock per task. A reader copies the entry and keeps the copy only
 * when the sequence was even and the same before and after (la_stat_copy_worker_live). */
struct alignas (64) la_worker_live_seq
{
  std::atomic<UINT64> seq;
};
#if !defined (SERVER_MODE)
extern struct la_worker_live_seq la_Worker_live_seq[LA_MAX_WORKER_COUNT];
#endif /* !SERVER_MODE */

extern void la_stat_copy_worker_live (int worker_idx, LA_WORKER_LIVE *copy);

/* Guards the counters the coordinator adds to as it reads, dispatches and retires tasks (la_Apply_stat, except the
 * concurrency fields under la_Worker_live_lock and the stored_* fields of the statistics store). The apply info
 * thread copies them under it to store the statistics rows while the coordinator keeps counting. */
#if !defined (SERVER_MODE)
extern pthread_mutex_t la_Apply_stat_lock;
#else /* !SERVER_MODE */
#include "log_applier_run.hpp"

/* the statistics of the run of the applier the calling thread works for (log_applier_run.hpp) */
// *INDENT-OFF*
struct la_stat_run_part
{
  LA_APPLY_STAT la_Apply_stat {};
  LA_WORKER_LIVE la_Worker_live[LA_MAX_WORKER_COUNT] {};
  pthread_mutex_t la_Worker_live_lock = PTHREAD_MUTEX_INITIALIZER;
  struct la_worker_live_seq la_Worker_live_seq[LA_MAX_WORKER_COUNT] {};
  pthread_mutex_t la_Apply_stat_lock = PTHREAD_MUTEX_INITIALIZER;
};
// *INDENT-ON*
#define LA_STAT_PART LA_RUN_PART (la_stat_run_part, LA_RUN_STAT)
#define la_Apply_stat (LA_STAT_PART.la_Apply_stat)
#define la_Worker_live (LA_STAT_PART.la_Worker_live)
#define la_Worker_live_lock (LA_STAT_PART.la_Worker_live_lock)
#define la_Worker_live_seq (LA_STAT_PART.la_Worker_live_seq)
#define la_Apply_stat_lock (LA_STAT_PART.la_Apply_stat_lock)
#endif /* SERVER_MODE */

extern void la_stat_account_concurrency (UINT64 now_ns);

#endif /* _LOG_APPLIER_STAT_INTERNAL_HPP_ */
