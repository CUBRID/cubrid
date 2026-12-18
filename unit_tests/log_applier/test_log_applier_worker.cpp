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
 * test_log_applier_worker.cpp - worker start and stop over the sessions of the server
 *
 * The worker opens a session of its own with la_run_session_begin and closes it with la_run_session_end, on a
 * thread la_run_thread_create makes. A session needs a server, so this test defines them, together with the trigger
 * call the worker makes after the begin, in place of the server's: the executable's definitions take precedence. The
 * thread they make has a thread entry and its error context, as a thread of the server has.
 *
 * The batch tests apply tasks with stubs of the applier's callbacks and check when the worker commits its open slave
 * transaction (interval, task limit, statement, commit requests by count and by position) and what it hands back
 * when a task or a commit fails or the result queue is gone. A stub can hold one task in run_task, so the test can
 * queue the tasks after it while the worker is busy and know which of them it takes together.
 */

#include "catch2/catch.hpp"

#include "log_applier_worker.hpp"
#include "log_applier_task_queue.hpp"
#include "log_applier_result_queue.hpp"
#include "log_applier_gate.hpp"
#include "test_log_applier_common.hpp"

#include "dbi.h"
#include "error_code.h"
#include "error_manager.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "trigger_manager.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
  std::atomic<int> restart_calls;
  std::atomic<int> shutdown_calls;
  std::atomic<int> shutdown_requests;
  std::atomic<int> shutdown_error;	/* the error given with the last stop request */
  std::atomic<unsigned> fail_mask;	/* bit i: la_run_session_begin of sub index i fails */
  int blocked_from;		/* la_run_session_begin of this index and above waits for release_restart */

  std::mutex block_mutex;
  std::condition_variable block_cv;
  bool block_released;

  void
  reset_stubs (unsigned fail, int block_from)
  {
    restart_calls = 0;
    shutdown_calls = 0;
    shutdown_requests = 0;
    shutdown_error = NO_ERROR;
    fail_mask = fail;
    blocked_from = block_from;
    block_released = false;
  }

  void
  release_restart ()
  {
    std::lock_guard<std::mutex> lock (block_mutex);
    block_released = true;
    block_cv.notify_all ();
  }

  void
  run_task_never (LA_APPLY_WORKER_CONTEXT *, LA_TASK *, int, unsigned long long *, LA_RESULT *)
  {
    FAIL ("no task is queued in these tests");
  }

  int
  commit_batch_never (LA_APPLY_WORKER_CONTEXT *, int, unsigned long long, LA_RESULT *)
  {
    FAIL ("no task is queued in these tests");
    return NO_ERROR;
  }

  void
  abort_batch_noop (LA_APPLY_WORKER_CONTEXT *)
  {
  }

  bool
  shutdown_requested_never ()
  {
    return false;
  }

  void
  request_shutdown (int error)
  {
    shutdown_error = error;
    shutdown_requests++;
  }

  void
  end_context_noop (LA_APPLY_WORKER_CONTEXT *)
  {
  }

  LA_WORKER_CONFIG
  test_config ()
  {
    LA_WORKER_CONFIG config;

    config.db_page_size = 16 * 1024;
    config.recdes_pool_size = 4;
    config.trace_level = 0;
    config.run_task = run_task_never;
    config.commit_batch = commit_batch_never;
    config.abort_batch = abort_batch_noop;
    config.request_shutdown = request_shutdown;
    config.shutdown_requested = shutdown_requested_never;
    config.end_context = end_context_noop;
    config.task_class = NULL;
    config.idle = NULL;
    config.batch_max_msec = 100;
    config.batch_max_tasks = 10000;
    return config;
  }

  /* batch tests: tasks apply without a server, and what the worker does is recorded in order in events: "a<tranid>"
   * when it applies a task, "c<tranid>,<tranid>,..." when it commits the tasks of a batch and "x" when it rolls one
   * back with abort_batch */
  std::atomic<int> commits;
  std::atomic<int> committed_tasks;
  std::atomic<int> aborts;
  std::atomic<int> commit_fail_at;	/* the commit with this number (from 1) fails with commit_fail_error; 0: none */
  std::atomic<int> commit_fail_error;
  std::atomic<bool> close_result_queue_on_commit;	/* the coordinator stops while a commit is under way */
  std::atomic<int> fail_tranid;	/* run_task fails the task of this transaction with ER_LC_PARTIALLY_FAILED_TO_FLUSH */

  std::mutex events_mutex;
  std::vector<std::string> events;

  /* run_task holds the task of hold_tranid until release_held_task, so the test can queue the tasks after it while the
   * worker is busy and they are taken together */
  std::mutex hold_mutex;
  std::condition_variable hold_cv;
  int hold_tranid;
  bool held_entered;
  bool held_released;

  void
  record_event (const std::string &event)
  {
    std::lock_guard<std::mutex> lock (events_mutex);
    events.push_back (event);
  }

  std::vector<std::string>
  get_events ()
  {
    std::lock_guard<std::mutex> lock (events_mutex);
    return events;
  }

  int
  count_events (char kind)
  {
    std::lock_guard<std::mutex> lock (events_mutex);
    int n = 0;
    for (const std::string &event : events)
      {
	n += (event[0] == kind);
      }
    return n;
  }

  void
  reset_batch_stubs ()
  {
    commits = 0;
    committed_tasks = 0;
    aborts = 0;
    commit_fail_at = 0;
    commit_fail_error = NO_ERROR;
    close_result_queue_on_commit = false;
    fail_tranid = -1;
    {
      std::lock_guard<std::mutex> lock (events_mutex);
      events.clear ();
    }
    std::lock_guard<std::mutex> lock (hold_mutex);
    hold_tranid = -1;
    held_entered = false;
    held_released = false;
  }

  void
  hold_task_of (int tranid)
  {
    std::lock_guard<std::mutex> lock (hold_mutex);
    hold_tranid = tranid;
    held_entered = false;
    held_released = false;
  }

  /* wait until the worker is inside run_task for the held task */
  bool
  wait_held_task ()
  {
    std::unique_lock<std::mutex> lock (hold_mutex);
    return hold_cv.wait_for (lock, std::chrono::seconds (5), [] { return held_entered; });
  }

  void
  release_held_task ()
  {
    std::lock_guard<std::mutex> lock (hold_mutex);
    held_released = true;
    hold_cv.notify_all ();
  }

  void
  run_task_ok (LA_APPLY_WORKER_CONTEXT *, LA_TASK *task, int, unsigned long long *, LA_RESULT *result)
  {
    {
      std::unique_lock<std::mutex> lock (hold_mutex);
      if (task->tranid == hold_tranid)
	{
	  held_entered = true;
	  hold_cv.notify_all ();
	  hold_cv.wait (lock, [] { return held_released; });
	}
    }
    record_event ("a" + std::to_string (task->tranid));
    result->error = (task->tranid == fail_tranid) ? ER_LC_PARTIALLY_FAILED_TO_FLUSH : NO_ERROR;
  }

  /* the second task applied fails with a flush error, as when the slave server went away */
  std::atomic<int> applied_tasks;

  void
  run_task_fail_second (LA_APPLY_WORKER_CONTEXT *, LA_TASK *, int, unsigned long long *, LA_RESULT *result)
  {
    result->error = (++applied_tasks == 2) ? ER_LC_PARTIALLY_FAILED_TO_FLUSH : NO_ERROR;
  }

  int
  commit_batch_count (LA_APPLY_WORKER_CONTEXT *, int task_count, unsigned long long, LA_RESULT *results)
  {
    std::string event = "c";

    for (int i = 0; i < task_count; i++)
      {
	event += (i > 0 ? "," : "") + std::to_string (results[i].tranid);
      }
    record_event (event);

    if (++commits == commit_fail_at)
      {
	/* la_worker_commit_batch rolls the transaction back itself when its commit fails */
	return commit_fail_error;
      }
    committed_tasks += task_count;

    if (close_result_queue_on_commit)
      {
	la_result_queue_signal_shutdown ();
      }
    return NO_ERROR;
  }

  void
  abort_batch_count (LA_APPLY_WORKER_CONTEXT *)
  {
    record_event ("x");
    aborts++;
  }

  /* start count workers that apply with the stubs above and keep a batch open for up to 10 s, or until it holds
   * batch_max_tasks tasks */
  void
  start_batch_workers (LA_WORKER *workers, int count, LA_WORKER_RUN_TASK_FUNC run_task = run_task_ok,
		       int batch_max_tasks = 10000)
  {
    LA_WORKER_CONFIG config = test_config ();
    int live[LA_MAX_WORKER_COUNT], live_count;

    config.run_task = run_task;
    config.commit_batch = commit_batch_count;
    config.abort_batch = abort_batch_count;
    config.batch_max_msec = 10000;
    config.batch_max_tasks = batch_max_tasks;

    REQUIRE (la_task_queue_init (count) == NO_ERROR);
    REQUIRE (la_result_queue_init (4096) == NO_ERROR);
    REQUIRE (la_worker_start (workers, count, &config) == NO_ERROR);
    REQUIRE (la_worker_wait_started (workers, count, live, &live_count) == NO_ERROR);
    REQUIRE (live_count == count);
  }

  void
  start_batch_worker (LA_WORKER *workers, LA_WORKER_RUN_TASK_FUNC run_task = run_task_ok, int batch_max_tasks = 10000)
  {
    start_batch_workers (workers, 1, run_task, batch_max_tasks);
  }

  void
  stop_batch_workers (LA_WORKER *workers, int count)
  {
    la_task_queue_signal_shutdown ();
    la_result_queue_signal_shutdown ();
    la_worker_join (workers, count);
    la_task_queue_final ();
  }

  void
  stop_batch_worker (LA_WORKER *workers)
  {
    stop_batch_workers (workers, 1);
  }

  /* wait up to timeout_msec for condition */
  template <typename Condition>
  bool
  wait_for (Condition condition, int timeout_msec = 5000)
  {
    for (int i = 0; i < timeout_msec / 10 && !condition (); i++)
      {
	std::this_thread::sleep_for (std::chrono::milliseconds (10));
      }
    return condition ();
  }

  /* whether the worker thread ends on its own, with both queues still open, within timeout_msec; it is stopped
   * either way */
  bool
  worker_exits_by_itself (LA_WORKER *workers, int timeout_msec = 5000)
  {
    std::atomic<bool> joined (false);
    std::thread joiner ([&] { la_worker_join (workers, 1); joined = true; });
    bool exited = wait_for ([&] { return joined.load (); }, timeout_msec);

    if (!exited)
      {
	la_task_queue_signal_shutdown ();
	la_result_queue_signal_shutdown ();
      }
    joiner.join ();
    la_task_queue_final ();
    return exited;
  }

  /* take every result the worker handed back */
  std::vector<LA_RESULT>
  take_results ()
  {
    std::vector<LA_RESULT> results;
    LA_RESULT result;

    while (la_result_queue_try_pop (&result) == NO_ERROR)
      {
	results.push_back (result);
      }
    return results;
  }

  /* queue a task of tranid committed at log page pageid for worker w */
  void
  push_task (int tranid, LOG_PAGEID pageid, int w = 0, bool has_statement = false)
  {
    LA_TASK task = test_task (tranid, test_lsa (pageid), test_null_lsa ());

    task.has_statement = has_statement;
    REQUIRE (la_task_queue_push (&task, w) == NO_ERROR);
  }

  std::int64_t
  pos_of_page (LOG_PAGEID pageid)
  {
    LOG_LSA lsa = test_lsa (pageid);

    return la_gate_lsa_to_int (&lsa);
  }

  /* wait up to timeout_msec for at least n commits */
  bool
  wait_commits (int n, int timeout_msec)
  {
    for (int i = 0; i < timeout_msec / 10 && commits < n; i++)
      {
	std::this_thread::sleep_for (std::chrono::milliseconds (10));
      }
    return commits >= n;
  }

  /* start count workers, wait until each has started or failed, report the ones that started in live, then stop
   * the queues and join; returns what la_worker_wait_started returned */
  int
  start_and_stop (LA_WORKER *workers, int count, int *live, int *live_count)
  {
    LA_WORKER_CONFIG config = test_config ();
    int error;

    REQUIRE (la_task_queue_init (count) == NO_ERROR);
    REQUIRE (la_result_queue_init (16) == NO_ERROR);
    REQUIRE (la_worker_start (workers, count, &config) == NO_ERROR);

    error = la_worker_wait_started (workers, count, live, live_count);
    REQUIRE (restart_calls == count);

    la_task_queue_signal_shutdown ();
    la_result_queue_signal_shutdown ();
    la_worker_join (workers, count);
    la_task_queue_final ();

    return error;
  }
}

/* Allocation failure of a worker's batch results. The test is linked with --wrap=malloc (CMakeLists.txt), so the
 * malloc calls of the worker module compiled into it come here. Only a request of the batch results' size for
 * TEST_BATCH_ALLOC_FAULT_TASKS tasks fails, a size nothing else in the test asks for, and only as many times as
 * fail_batch_alloc allows; every other request goes to malloc. */
#define TEST_BATCH_ALLOC_FAULT_TASKS 4093

namespace
{
  std::atomic<int> batch_alloc_faults_left (0);
  std::atomic<int> batch_alloc_failures (0);

  void
  fail_batch_alloc (int times)
  {
    batch_alloc_failures = 0;
    batch_alloc_faults_left = times;
  }
}

extern "C" void *__real_malloc (size_t size);

extern "C" void *
__wrap_malloc (size_t size)
{
  if (size == sizeof (LA_RESULT) * TEST_BATCH_ALLOC_FAULT_TASKS && batch_alloc_faults_left.fetch_sub (1) > 0)
    {
      batch_alloc_failures++;
      return NULL;
    }
  return __real_malloc (size);
}

/* the server's session of a worker, as the worker sees it */
int
la_run_session_begin (int sub_index)
{
  restart_calls++;

  if (sub_index >= blocked_from)
    {
      std::unique_lock<std::mutex> lock (block_mutex);
      block_cv.wait (lock, [] { return block_released; });
    }

  if (fail_mask & (1u << sub_index))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_CANT_CONNECT_SERVER, 1, "test");
      return ER_NET_CANT_CONNECT_SERVER;
    }

  return NO_ERROR;
}

void
la_run_session_end (void)
{
  shutdown_calls++;
}

void
la_run_publish_session_bytes (size_t other_bytes)
{
  (void) other_bytes;
}

namespace
{
  struct test_thread_start
  {
    void * (*body) (void *);
    void *arg;
  };

  /* a thread of the run: a thread entry of the server, as la_run_thread claims one, with its error context */
  void *
  test_run_thread (void *arg)
  {
    test_thread_start start = * (test_thread_start *) arg;
    cubthread::entry entry;
    void *ret;

    delete (test_thread_start *) arg;
    entry.tran_index = 0;
    cubthread::set_thread_local_entry (entry);
    entry.get_error_context ().register_thread_local ();
    ret = (*start.body) (start.arg);
    entry.get_error_context ().deregister_thread_local ();
    cubthread::clear_thread_local_entry ();
    return ret;
  }
}

int
la_run_thread_create (pthread_t *tid, void * (*body) (void *), void *arg)
{
  test_thread_start *start = new test_thread_start { body, arg };
  int error = pthread_create (tid, NULL, test_run_thread, start);

  if (error != 0)
    {
      delete start;
    }
  return error;
}

extern "C" bool
db_disable_trigger (void)
{
  return true;
}

void
tr_init (void)
{
}

TEST_CASE ("every worker closes the sub-client it opened", "[log_applier_worker]")
{
  LA_WORKER workers[4] = {};
  int live[4], live_count;

  reset_stubs (0, 1000);
  REQUIRE (start_and_stop (workers, 4, live, &live_count) == NO_ERROR);
  REQUIRE (live_count == 4);

  REQUIRE (shutdown_calls == 4);
  REQUIRE (shutdown_requests == 0);
}

TEST_CASE ("a worker whose sub-client fails to start closes it and the others keep running", "[log_applier_worker]")
{
  LA_WORKER workers[4] = {};
  int live[4], live_count;

  /* sub-client indexes are the worker slots */
  reset_stubs (1u << 2, 1000);
  REQUIRE (start_and_stop (workers, 4, live, &live_count) == NO_ERROR);

  /* the coordinator is given only the workers that started */
  REQUIRE (live_count == 3);
  REQUIRE (live[0] == 0);
  REQUIRE (live[1] == 1);
  REQUIRE (live[2] == 3);

  /* the failed one too: la_run_session_end releases what a failed la_run_session_begin left */
  REQUIRE (shutdown_calls == 4);
  REQUIRE (shutdown_requests == 0);
}

TEST_CASE ("when no worker can start the applier is told to stop", "[log_applier_worker]")
{
  LA_WORKER workers[3] = {};
  int live[3], live_count;

  reset_stubs (0x7, 1000);
  REQUIRE (start_and_stop (workers, 3, live, &live_count) == ER_HA_GENERIC_ERROR);
  REQUIRE (live_count == 0);

  REQUIRE (shutdown_calls == 3);
  REQUIRE (shutdown_requests == 1);
  /* the stop carries the error of the last worker that could not start */
  REQUIRE (shutdown_error != NO_ERROR);
}

TEST_CASE ("a stop while workers are still opening their sub-clients waits for them and closes every one",
	   "[log_applier_worker]")
{
  LA_WORKER workers[4] = {};
  LA_WORKER_CONFIG config = test_config ();

  /* the workers open their sub-clients one at a time; the first one in is held inside la_run_session_begin and the
   * others wait for their turn */
  reset_stubs (0, 0);
  REQUIRE (la_task_queue_init (4) == NO_ERROR);
  REQUIRE (la_result_queue_init (16) == NO_ERROR);
  REQUIRE (la_worker_start (workers, 4, &config) == NO_ERROR);

  for (int i = 0; i < 500 && restart_calls < 1; i++)
    {
      std::this_thread::sleep_for (std::chrono::milliseconds (10));
    }
  CHECK (restart_calls == 1);

  /* the applier stops before any worker has its sub-client */
  la_task_queue_signal_shutdown ();
  la_result_queue_signal_shutdown ();

  std::thread joiner ([&workers] { la_worker_join (workers, 4); });
  release_restart ();
  joiner.join ();

  REQUIRE (restart_calls == 4);
  REQUIRE (shutdown_calls == 4);
  REQUIRE (shutdown_requests == 0);
  la_task_queue_final ();
}

TEST_CASE ("a worker keeps its batch open on an empty queue until the commit interval, and a shorter one wakes it",
	   "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  start_batch_worker (workers);

  for (int t = 0; t < 3; t++)
    {
      LA_TASK task = test_task (t, test_lsa (t + 1), test_null_lsa ());
      REQUIRE (la_task_queue_push (&task, 0) == NO_ERROR);
    }

  /* an empty queue does not end the batch before the commit interval (10 s) */
  std::this_thread::sleep_for (std::chrono::milliseconds (300));
  CHECK (commits == 0);
  CHECK (la_result_queue_get_count () == 0);

  /* the coordinator shortens the interval, as when the slave has caught up; the holding worker commits by it */
  la_worker_set_commit_interval (50);
  REQUIRE (wait_commits (1, 2000));
  REQUIRE (commits == 1);
  REQUIRE (committed_tasks == 3);
  REQUIRE (la_result_queue_get_count () == 3);

  stop_batch_worker (workers);
}

TEST_CASE ("a worker commits its open batch once its queue is empty after the coordinator asks for commits",
	   "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  start_batch_worker (workers);

  LA_TASK first = test_task (0, test_lsa (1), test_null_lsa ());
  REQUIRE (la_task_queue_push (&first, 0) == NO_ERROR);

  /* held for the commit interval (10 s) */
  std::this_thread::sleep_for (std::chrono::milliseconds (300));
  CHECK (commits == 0);

  /* a parked task waits for this worker's units: the coordinator asks, and the holding worker commits now */
  la_task_queue_request_commit ();
  REQUIRE (wait_commits (1, 2000));
  REQUIRE (committed_tasks == 1);

  /* a batch begun after the request is held again for the interval */
  LA_TASK second = test_task (1, test_lsa (2), test_null_lsa ());
  REQUIRE (la_task_queue_push (&second, 0) == NO_ERROR);
  std::this_thread::sleep_for (std::chrono::milliseconds (300));
  CHECK (commits == 1);

  stop_batch_worker (workers);
}

TEST_CASE ("a worker whose queue never runs dry commits at the commit interval", "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};
  std::atomic<bool> feeding (true);

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  start_batch_worker (workers);

  std::thread feeder ([&feeding] ()
  {
    for (int t = 0; feeding && t < 1000; t++)
      {
	LA_TASK task = test_task (t, test_lsa (t + 1), test_null_lsa ());
	if (la_task_queue_push (&task, 0) != NO_ERROR)
	  {
	    break;
	  }
	std::this_thread::sleep_for (std::chrono::milliseconds (5));
      }
  });

  /* the batch stays open while tasks keep coming and the commit interval (10 s) has not passed */
  std::this_thread::sleep_for (std::chrono::milliseconds (300));
  CHECK (commits == 0);

  /* with a 100 ms interval the batch, open for longer, commits with the next task although the queue is not empty */
  la_worker_set_commit_interval (100);
  REQUIRE (wait_commits (1, 1000));

  feeding = false;
  feeder.join ();
  stop_batch_worker (workers);
}

TEST_CASE ("a worker that fails a task tells the applier to stop with that error", "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  applied_tasks = 0;
  start_batch_worker (workers, run_task_fail_second);

  for (int t = 0; t < 3; t++)
    {
      LA_TASK task = test_task (t, test_lsa (t + 1), test_null_lsa ());
      REQUIRE (la_task_queue_push (&task, 0) == NO_ERROR);
    }

  for (int i = 0; i < 200 && shutdown_requests == 0; i++)
    {
      std::this_thread::sleep_for (std::chrono::milliseconds (10));
    }

  /* the applier gets the worker's own error, so it can return it and decide whether to connect again */
  REQUIRE (shutdown_requests == 1);
  REQUIRE (shutdown_error == ER_LC_PARTIALLY_FAILED_TO_FLUSH);
  REQUIRE (commits == 0);

  stop_batch_worker (workers);
  /* a worker leaving because the queues shut down is not a failure: no second request */
  REQUIRE (shutdown_requests == 1);
}

TEST_CASE ("the per-worker task limit follows ha_apply_max_mem_size and the worker count", "[log_applier_worker]")
{
  int one = la_worker_batch_max_tasks (500, 1);
  int ten = la_worker_batch_max_tasks (500, 10);

  /* 30% of 500 MB over the bookkeeping of one task, less one queue */
  UINT64 per_worker = (UINT64) 500 * ONE_M * LA_WORKER_BATCH_MEM_PERCENT / 100 / LA_WORKER_TASK_BOOKKEEPING_BYTES;
  CHECK (one > 50000);
  CHECK ((UINT64) one == MIN (per_worker - LA_TASK_QUEUE_CAPACITY, (UINT64) LA_WORKER_BATCH_LIMIT_TASKS));
  /* ten workers share the same memory */
  CHECK (ten < one / 5);
  CHECK (la_worker_batch_max_tasks (4096, 1) > one);

  /* bounded on both sides */
  REQUIRE (la_worker_batch_max_tasks (1, 64) == LA_WORKER_BATCH_MIN_TASKS);
  REQUIRE (la_worker_batch_max_tasks (1000000, 1) == LA_WORKER_BATCH_LIMIT_TASKS);

  /* the ring then holds every worker's full queue and full open transaction within that share */
  UINT64 ring_bytes = (UINT64) LA_COMMIT_ORDER_CAPACITY (10, ten) * LA_WORKER_TASK_BOOKKEEPING_BYTES;
  CHECK (ring_bytes <= (UINT64) 500 * 1024 * 1024 * LA_WORKER_BATCH_MEM_PERCENT / 100);
}

TEST_CASE ("a statement task ends the open batch, is applied and committed alone, and a new batch follows it",
	   "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  start_batch_worker (workers);

  /* the worker is busy with the first task while the statement and the task after it are queued, so it takes them
   * together and only the statement rule ends the batches */
  hold_task_of (1);
  push_task (1, 1);
  REQUIRE (wait_held_task ());
  push_task (2, 2, 0, true);
  push_task (3, 3);
  release_held_task ();

  REQUIRE (wait_for ([] { return count_events ('a') == 3; }));
  /* the batch after the statement is held for the commit interval like any other */
  CHECK (get_events () == std::vector<std::string> ({ "a1", "c1", "a2", "c2", "a3" }));
  CHECK (la_result_queue_get_count () == 2);

  la_task_queue_request_commit ();
  REQUIRE (wait_for ([] { return commits == 3; }));
  CHECK (get_events ().back () == "c3");
  CHECK (la_result_queue_get_count () == 3);

  stop_batch_worker (workers);
  CHECK (aborts == 0);
  CHECK (shutdown_requests == 0);
}

TEST_CASE ("a worker commits its batch once it holds batch_max_tasks tasks", "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  start_batch_worker (workers, run_task_ok, 3);

  hold_task_of (1);
  push_task (1, 1);
  REQUIRE (wait_held_task ());
  for (int t = 2; t <= 7; t++)
    {
      push_task (t, t);
    }
  release_held_task ();

  REQUIRE (wait_for ([] { return count_events ('a') == 7; }));
  /* committed right after the task that fills the batch, not at the commit interval; the last one is held */
  CHECK (get_events () == std::vector<std::string> ({ "a1", "a2", "a3", "c1,2,3", "a4", "a5", "a6", "c4,5,6", "a7" }));
  CHECK (la_result_queue_get_count () == 6);

  la_task_queue_request_commit ();
  REQUIRE (wait_for ([] { return commits == 3; }));
  CHECK (get_events ().back () == "c7");

  stop_batch_worker (workers);
  CHECK (aborts == 0);
}

TEST_CASE ("a failed commit hands back only the batch's first task, with the commit error, and stops the worker",
	   "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  commit_fail_at = 1;
  commit_fail_error = ER_LK_UNILATERALLY_ABORTED;
  start_batch_worker (workers);

  hold_task_of (1);
  push_task (1, 1);
  REQUIRE (wait_held_task ());
  push_task (2, 2);
  push_task (3, 3);
  release_held_task ();
  REQUIRE (wait_for ([] { return count_events ('a') == 3; }));

  la_task_queue_request_commit ();
  REQUIRE (wait_for ([] { return shutdown_requests == 1; }));
  CHECK (shutdown_error == ER_LK_UNILATERALLY_ABORTED);
  CHECK (get_events () == std::vector<std::string> ({ "a1", "a2", "a3", "c1,2,3" }));

  /* the first task carries the error, so the frontier stops before the batch and none of its tasks is retired; the
   * others are not reported at all */
  std::vector<LA_RESULT> results = take_results ();
  REQUIRE (results.size () == 1);
  CHECK (results[0].tranid == 1);
  CHECK (results[0].error == ER_LK_UNILATERALLY_ABORTED);

  /* the worker leaves on its own; la_worker_commit_batch has rolled back the failed transaction, so the worker does
   * not abort it again, and a task queued now is not applied */
  push_task (4, 4);
  CHECK (worker_exits_by_itself (workers));
  CHECK (aborts == 0);
  CHECK (count_events ('a') == 3);
  CHECK (shutdown_requests == 1);
}

TEST_CASE ("a worker whose result queue closes during a commit drops the results and leaves without an error",
	   "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  close_result_queue_on_commit = true;
  start_batch_worker (workers, run_task_ok, 2);

  hold_task_of (1);
  push_task (1, 1);
  REQUIRE (wait_held_task ());
  push_task (2, 2);
  push_task (3, 3);
  release_held_task ();

  /* the batch of tasks 1 and 2 commits, then the coordinator is gone: the results cannot be handed back, and the
   * worker stops before the next task. Their changes and markers are committed, so a restart skips them. */
  CHECK (worker_exits_by_itself (workers));
  CHECK (get_events () == std::vector<std::string> ({ "a1", "a2", "c1,2" }));
  CHECK (committed_tasks == 2);
  CHECK (la_result_queue_get_count () == 0);
  CHECK (aborts == 0);
  /* a stop by the coordinator is not a worker failure */
  CHECK (shutdown_requests == 0);
}

TEST_CASE ("a task that fails in an open batch reports the error under the batch's first task", "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  fail_tranid = 3;
  start_batch_worker (workers);

  hold_task_of (1);
  push_task (1, 1);
  REQUIRE (wait_held_task ());
  push_task (2, 2);
  push_task (3, 3);
  push_task (4, 4);
  release_held_task ();

  REQUIRE (wait_for ([] { return shutdown_requests == 1; }));
  CHECK (shutdown_error == ER_LC_PARTIALLY_FAILED_TO_FLUSH);

  /* run_task rolled back tasks 1 and 2 with task 3; the first of them, the one retire reaches first, carries the
   * error, and neither the others nor task 3 are reported */
  std::vector<LA_RESULT> results = take_results ();
  REQUIRE (results.size () == 1);
  CHECK (results[0].tranid == 1);
  CHECK (results[0].error == ER_LC_PARTIALLY_FAILED_TO_FLUSH);

  CHECK (worker_exits_by_itself (workers));
  CHECK (get_events () == std::vector<std::string> ({ "a1", "a2", "a3" }));
  CHECK (commits == 0);
  CHECK (aborts == 0);
}

TEST_CASE ("a task that fails first in a batch reports the error under itself, after the committed batches",
	   "[log_applier_worker]")
{
  LA_WORKER workers[1] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  fail_tranid = 3;
  start_batch_worker (workers, run_task_ok, 2);

  hold_task_of (1);
  push_task (1, 1);
  REQUIRE (wait_held_task ());
  push_task (2, 2);
  push_task (3, 3);
  release_held_task ();

  REQUIRE (wait_for ([] { return shutdown_requests == 1; }));
  CHECK (shutdown_error == ER_LC_PARTIALLY_FAILED_TO_FLUSH);

  std::vector<LA_RESULT> results = take_results ();
  REQUIRE (results.size () == 3);
  CHECK (results[0].tranid == 1);
  CHECK (results[0].error == NO_ERROR);
  CHECK (results[1].tranid == 2);
  CHECK (results[1].error == NO_ERROR);
  CHECK (results[2].tranid == 3);
  CHECK (results[2].error == ER_LC_PARTIALLY_FAILED_TO_FLUSH);

  CHECK (worker_exits_by_itself (workers));
  CHECK (get_events () == std::vector<std::string> ({ "a1", "a2", "c1,2", "a3" }));
}

TEST_CASE ("a worker asked to commit up to a position commits before the first task past it, and only once",
	   "[log_applier_worker]")
{
  LA_WORKER workers[2] = {};

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  start_batch_workers (workers, 2);

  /* worker 1 holds a batch at log page 1; it is not asked below, so it keeps it */
  push_task (100, 1, 1);
  REQUIRE (wait_for ([] { return count_events ('a') == 1; }));

  /* worker 0: tasks at pages 2, 3, 5 and 6, taken while the request up to page 3 is already made */
  hold_task_of (1);
  push_task (1, 2);
  REQUIRE (wait_held_task ());
  push_task (2, 3);
  push_task (3, 5);
  push_task (4, 6);
  la_task_queue_request_commit_workers (1ULL << 0, pos_of_page (3));
  CHECK (la_task_queue_get_commit_request_pos (0) == pos_of_page (3));
  CHECK (la_task_queue_get_commit_request_pos (1) == -1);
  release_held_task ();

  /* the tasks up to page 3 are committed before the one at page 5 is applied, not after it */
  REQUIRE (wait_for ([] { return count_events ('a') == 5; }));
  CHECK (get_events () == std::vector<std::string> ({ "a100", "a1", "a2", "c1,2", "a3", "a4" }));

  /* the same position again, or one before the open batch, does not concern the batch of pages 5 and 6 */
  la_task_queue_request_commit_workers (1ULL << 0, pos_of_page (3));
  la_task_queue_request_commit_workers (1ULL << 0, pos_of_page (4));
  std::this_thread::sleep_for (std::chrono::milliseconds (300));
  CHECK (commits == 1);

  /* a position the open batch holds a task at or before: committed on the empty queue */
  la_task_queue_request_commit_workers (1ULL << 0, pos_of_page (6));
  REQUIRE (wait_for ([] { return commits == 2; }));
  CHECK (get_events ().back () == "c3,4");

  /* worker 1 was never asked: its batch is still open and is rolled back at the stop */
  CHECK (la_result_queue_get_count () == 4);
  stop_batch_workers (workers, 2);
  CHECK (get_events ().back () == "x");
  CHECK (aborts == 1);
  CHECK (shutdown_requests == 0);
}

TEST_CASE ("a worker that cannot allocate its batch results leaves the pool before it counts as started",
	   "[log_applier_worker]")
{
  LA_WORKER workers[3] = {};
  LA_WORKER_CONFIG config = test_config ();
  int live[3], live_count;

  reset_stubs (0, 1000);
  reset_batch_stubs ();
  config.run_task = run_task_ok;
  config.commit_batch = commit_batch_count;
  config.abort_batch = abort_batch_count;
  config.batch_max_tasks = TEST_BATCH_ALLOC_FAULT_TASKS;

  /* the first of the three workers to allocate its batch results fails */
  fail_batch_alloc (1);
  REQUIRE (la_task_queue_init (3) == NO_ERROR);
  REQUIRE (la_result_queue_init (16) == NO_ERROR);
  REQUIRE (la_worker_start (workers, 3, &config) == NO_ERROR);
  REQUIRE (la_worker_wait_started (workers, 3, live, &live_count) == NO_ERROR);
  CHECK (batch_alloc_failures == 1);

  /* it is never given to the coordinator, and the applier is not told to stop */
  REQUIRE (live_count == 2);
  CHECK (shutdown_requests == 0);

  /* the two that started apply and commit */
  push_task (1, 1, live[0]);
  push_task (2, 2, live[1]);
  REQUIRE (wait_for ([] { return count_events ('a') == 2; }));
  la_task_queue_request_commit ();
  REQUIRE (wait_for ([] { return commits == 2; }));

  la_task_queue_signal_shutdown ();
  la_result_queue_signal_shutdown ();
  la_worker_join (workers, 3);
  la_task_queue_final ();

  /* every worker closed the sub-client it opened, the failed one too */
  CHECK (shutdown_calls == 3);
  CHECK (shutdown_requests == 0);
}

TEST_CASE ("when no worker can allocate its batch results the applier is told to stop", "[log_applier_worker]")
{
  LA_WORKER workers[2] = {};
  LA_WORKER_CONFIG config = test_config ();
  int live[2], live_count;

  reset_stubs (0, 1000);
  config.batch_max_tasks = TEST_BATCH_ALLOC_FAULT_TASKS;

  fail_batch_alloc (2);
  REQUIRE (la_task_queue_init (2) == NO_ERROR);
  REQUIRE (la_result_queue_init (16) == NO_ERROR);
  REQUIRE (la_worker_start (workers, 2, &config) == NO_ERROR);
  REQUIRE (la_worker_wait_started (workers, 2, live, &live_count) == ER_HA_GENERIC_ERROR);
  CHECK (live_count == 0);
  CHECK (batch_alloc_failures == 2);

  la_task_queue_signal_shutdown ();
  la_result_queue_signal_shutdown ();
  la_worker_join (workers, 2);
  la_task_queue_final ();

  CHECK (shutdown_calls == 2);
  REQUIRE (shutdown_requests == 1);
  CHECK (shutdown_error == ER_OUT_OF_VIRTUAL_MEMORY);
}
