/*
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
 * test_worker_pool.cpp - a worker pool takes every task, runs it once and keeps its threads when memory runs out
 */

// testing server mode
#define SERVER_MODE
#include "thread_entry_task.hpp"
#include "thread_manager.hpp"

#include "error_manager.h"
#include "lock_free.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

// operator new of this executable, which the pools created here use. it fails on request, for the calling thread only
static thread_local bool Fail_new = false;

void *
operator new (std::size_t size)
{
  void *p = Fail_new ? nullptr : std::malloc (size > 0 ? size : 1);

  if (p == nullptr)
    {
      throw std::bad_alloc ();
    }
  return p;
}

void
operator delete (void *p) noexcept
{
  std::free (p);
}

void
operator delete (void *p, std::size_t) noexcept
{
  std::free (p);
}

namespace test_thread
{
  using elastic_pool = worker_pool_type<cubthread::stats_t::on, cubthread::pool_t::elastic>;

  static const int POOL_ENTRY_COUNT = 4;

  REGISTER_WORKERPOOL (test_worker_pool, []()
  {
    return POOL_ENTRY_COUNT;
  });

  static std::mutex Executed_mutex;
  static std::vector<int> Executed;
  static std::atomic<int> Retired { 0 };

  class test_task : public cubthread::entry_task
  {
    public:
      explicit test_task (int id)
	: m_id (id)
      {
      }

      void execute (cubthread::entry &) override
      {
	std::lock_guard<std::mutex> lock (Executed_mutex);
	Executed.push_back (m_id);
      }

      void retire (void) override
      {
	++Retired;
	delete this;
      }

    private:
      int m_id;
  };

  class throwing_task : public test_task
  {
    public:
      using test_task::test_task;

      void execute (cubthread::entry &context) override
      {
	test_task::execute (context);
	er_stack_push ();	// not popped: a debug build checks at the end of the thread that no level is left
	throw std::bad_alloc ();
      }
  };

  // keeps its worker until the gate opens
  class gate_task : public test_task
  {
    public:
      gate_task (int id, std::atomic<bool> &started, std::atomic<bool> &open)
	: test_task (id)
	, m_started (started)
	, m_open (open)
      {
      }

      void execute (cubthread::entry &context) override
      {
	test_task::execute (context);
	m_started = true;
	while (!m_open)
	  {
	    std::this_thread::sleep_for (std::chrono::milliseconds (1));
	  }
      }

    private:
      std::atomic<bool> &m_started;
      std::atomic<bool> &m_open;
  };

  template <typename Pred>
  static bool
  wait_until (Pred pred)
  {
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (30);

    while (!pred ())
      {
	if (std::chrono::steady_clock::now () >= deadline)
	  {
	    return false;
	  }
	std::this_thread::sleep_for (std::chrono::milliseconds (1));
      }
    return true;
  }

  static void
  push_without_memory (cubthread::worker_pool *pool, cubthread::entry_task *task,
		       cubthread::task_submission_options options = {})
  {
    Fail_new = true;
    cubthread::get_manager ()->push_task (pool, task, options);
    Fail_new = false;
  }

  static int
  check_all_done (const char *name, int task_count)
  {
    if (!wait_until ([task_count] { return Retired >= task_count; }))
      {
	std::cout << "  FAIL: " << name << ": " << Retired << " of " << task_count << " tasks were retired" << std::endl;
	std::exit (1);	// a task is lost; the pool cannot be destroyed safely
      }

    std::lock_guard<std::mutex> lock (Executed_mutex);
    for (int i = 0; i < task_count; i++)
      {
	if ((int) Executed.size () != task_count || Executed[i] != i)
	  {
	    std::cout << "  FAIL: " << name << ": the tasks did not run once and in order" << std::endl;
	    return 1;
	  }
      }
    Executed.clear ();
    Retired = 0;
    return 0;
  }

  // the only worker that may run is busy, so the other tasks are queued
  static int
  test_queueing (const char *name, cubthread::worker_pool *pool)
  {
    const int TASK_COUNT = 1000;
    std::atomic<bool> started (false);
    std::atomic<bool> open (false);

    cubthread::get_manager ()->push_task (pool, new gate_task (0, started, open));
    (void) wait_until ([&started] { return started.load (); });
    for (int i = 1; i < TASK_COUNT; i++)
      {
	push_without_memory (pool, new test_task (i));
      }
    open = true;

    return check_all_done (name, TASK_COUNT);
  }

  // the thread of the second worker cannot start; its task waits for the first worker
  static int
  test_thread_start (cubthread::worker_pool *pool)
  {
    std::atomic<bool> started (false);
    std::atomic<bool> open (false);

    cubthread::get_manager ()->push_task (pool, new gate_task (0, started, open));
    (void) wait_until ([&started] { return started.load (); });
    push_without_memory (pool, new test_task (1));
    open = true;

    return check_all_done ("thread start", 2);
  }

  // the worker over the concurrency target, for a blocking continuation, cannot be made. its reservation must be given
  // back, or the next continuation would find no worker either
  static int
  test_new_worker (elastic_pool *pool)
  {
    cubthread::task_submission_options options;
    std::atomic<bool> started (false);
    std::atomic<bool> open (false);

    options.admission = cubthread::task_admission::blocking_continuation;

    cubthread::get_manager ()->push_task (pool, new gate_task (0, started, open));
    (void) wait_until ([&started] { return started.load (); });
    push_without_memory (pool, new test_task (1), options);
    if (Retired != 0)
      {
	std::cout << "  FAIL: new worker: the allocation did not fail" << std::endl;
	open = true;
	return 1;
      }

    // both run now, although the first worker is still busy
    cubthread::get_manager ()->push_task (pool, new test_task (2), options);
    bool did_run = wait_until ([] { return Retired >= 2; });
    open = true;
    if (!did_run)
      {
	std::cout << "  FAIL: new worker: the reservation was not given back" << std::endl;
	(void) wait_until ([] { return Retired >= 3; });
	return 1;
      }
    return check_all_done ("new worker", 3);
  }

  // the exception must end neither the worker thread nor the process, and the task must still be retired
  static int
  test_throwing_task (const char *name, cubthread::worker_pool *pool)
  {
    cubthread::get_manager ()->push_task (pool, new throwing_task (0));
    cubthread::get_manager ()->push_task (pool, new test_task (1));

    return check_all_done (name, 2);
  }

  static int
  run (void)
  {
    cubthread::manager *thread_mgr = cubthread::get_manager ();
    int fail_count = 0;

    auto *single_pool = thread_create_worker_pool (1, 1, "single", thread_mgr->get_entry_manager ());
    auto *double_pool = thread_create_worker_pool (2, 1, "double", thread_mgr->get_entry_manager ());
    if (single_pool == nullptr || double_pool == nullptr)
      {
	std::cout << "  FAIL: thread_create_worker_pool () returned NULL" << std::endl;
	return 1;
      }

    fail_count += test_queueing ("queueing", single_pool);
    fail_count += test_throwing_task ("throwing task", single_pool);
    fail_count += test_thread_start (double_pool);

    thread_mgr->destroy_worker_pool (single_pool);
    thread_mgr->destroy_worker_pool (double_pool);

    // 1 slot, and 1 worker over it for the blocking continuations
    auto *pool = thread_create_worker_pool<cubthread::stats_t::on, cubthread::pool_t::elastic> (POOL_ENTRY_COUNT, 1, 1, 2,
		 "elastic", thread_mgr->get_entry_manager (), false, cubthread::wait_seconds (std::chrono::seconds (5)));
    if (pool == nullptr)
      {
	std::cout << "  FAIL: thread_create_worker_pool () returned NULL" << std::endl;
	return 1;
      }

    fail_count += test_queueing ("elastic queueing", pool);
    fail_count += test_throwing_task ("elastic throwing task", pool);
    fail_count += test_new_worker (pool);

    thread_mgr->destroy_worker_pool (pool);

    return fail_count;
  }
} // namespace test_thread

int
main (int, char **)
{
  cubthread::entry *main_entry = NULL;

  // as the server boot does (boot_sr.c). the worker reports the exception of a task through the error manager
  cubthread::initialize (main_entry);
  if (cubthread::initialize_thread_entries () != NO_ERROR
      || er_init ("./test_thread_worker_pool.err", ER_NEVER_EXIT) != NO_ERROR)
    {
      std::cout << "  FAIL: initialization" << std::endl;
      return 1;
    }

  int fail_count = test_thread::run ();

  cubthread::return_lock_free_transaction_entries ();
  lf_destroy_transaction_systems ();
  er_final (ER_ALL_FINAL);
  cubthread::finalize ();

  std::cout << (fail_count == 0 ? "test_thread_worker_pool: OK" : "test_thread_worker_pool: FAILED") << std::endl;
  return fail_count == 0 ? 0 : 1;
}
