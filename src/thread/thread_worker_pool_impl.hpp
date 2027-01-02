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
 * thread_worker_pool_impl.hpp
 */

#ifndef _THREAD_WORKER_POOL_IMPL_HPP_
#define _THREAD_WORKER_POOL_IMPL_HPP_

#if !defined (SERVER_MODE)
#error Wrong module
#endif // not SERVER_MODE

// same module include
#include "thread_compat.hpp"
#include "thread_task.hpp"
#include "thread_entry.hpp"
#include "thread_worker_pool.hpp"

// cubrid includes
#include "perf.hpp"
#include "resources.hpp"
#include "system_parameter.h"
#include "error_manager.h"

// system includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <new>
#include <optional>
#include <shared_mutex>
#include <algorithm>
#include <vector>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <sstream>
#include <cassert>
#include <cstring>
#include <pthread.h>

#ifndef TASK_COMM_LEN
#define TASK_COMM_LEN 16
#endif

namespace cubthread
{
  // cubthread::worker_pool_impl<Stats>
  //
  //  description
  //    a pool of threads to execute tasks in parallel
  //    for high-loads (more tasks than threads), stores tasks in queues to be executed when a thread is freed.
  //    for low-loads (fewer tasks than threads), retires thread when no new tasks are available and creates new
  //      threads when tasks are added again
  //    in high-loads, thread context is shared between task
  //
  // how to use
  //
  //    // define the task
  //    class custom_task : public task<custom_context>
  //    {
  //      void execute (Context &) override { ... }
  //      void create_context (void) override { ... }
  //      void retire_context (Context &) override { ... }
  //    };
  //
  //    // create worker pool
  //    cubthread::worker_pool<true> thread_pool (...);
  //    cubthread::worker_pool<false> thread_pool (...);
  //
  //    // push tasks
  //    for (std::size_t i = 0; i < task_count; i++)
  //      {
  //        thread_pool.execute (new custom_task ());   // tasks are deallocated after execution
  //
  //        // if you push more than worker pool can handle, assert is hit; release will wait for task to be pushed
  //      }
  //
  //    // on destroy, worker pools stops execution (jobs in queue are not executed) and joins any running threads
  //
  // interface
  //
  //    the worker pool can be partitioned into cores - a middle layer above a group of workers. this is an
  //    optimization for high-contention systems and only one core can be set if that's not the case.
  //
  //    core manages a number of workers, tracks available resource - free active workers and inactive workers and
  //    queues tasks that could not be executed immediately.
  //
  template <stats_t Stats>
  class worker_pool_impl : public worker_pool
  {
      // forward definition for nested core class
      friend class manager;

    public:
      // forward definition
      class core_impl;
      class wrapped_task;
      class task_queue;
      class stats_base;
      class stats;

      virtual ~worker_pool_impl ();

      // init
      void initialize (std::size_t worker_count, std::size_t core_count) override;

      // execute task; execution is guaranteed, even if maximum number of tasks is reached.
      void execute (task_type *work_arg, task_submission_options options) override;

      // execute on give core.
      void execute_on_core (task_type *work_arg, std::size_t core_hash,
			    task_submission_options options) override;

      // ensure every available worker has a live thread waiting for tasks.
      // workers currently executing a task are skipped — they already have a thread.
      void warmup (void) override;

      // stop worker pool; stop all running threads; discard any tasks in queue
      void stop_execution (void) override;

      // worker is stopped after stop_execution () is called
      bool is_running (void) const override;

      // get the number of threads that can run concurrently in this worker pool
      std::size_t get_pool_size (void) const override;
      // get the number of cores
      std::size_t get_core_count (void) const override;

      // get worker pool statistics
      void get_stats (cubperf::stat_value *stats_out) const override;
      // log stats to error log file

      void er_log_stats (void) const;

      bool get_pool_threads () const
      {
	return m_pool_threads;
      }

      //////////////////////////////////////////////////////////////////////////
      // context management
      //////////////////////////////////////////////////////////////////////////

      // map functions over all running contexts
      //
      // function signature is:
      //    cubthread::worker_pool::context_type & (in/out)    : running thread context
      //    bool & (in/out)                                    : input is usually false, output true to stop mapping
      //    typename ... args (in/out)                         : variadic arguments based on needs
      //
      // context publication pins a mapped context until the mapping function returns. The mapping function must still
      // avoid blocking for long periods because task completion waits for all pins to be released.
      //
      template <typename Func, typename ... Args>
      void map_running_contexts (Func &&func, Args &&... args);

      // map functions over all cores
      //
      // function signature is:
      //    const cubthread::worker_pool::core & (in) : core
      //    bool & (in/out)                           : input is usually false, output true to stop mapping
      //    typename ... args (in/out)                : variadic arguments based on needs
      //
      template <typename Func, typename ... Args>
      void map_cores (Func &&func, Args &&... args);

    protected:
      worker_pool_impl (std::size_t pool_size, std::size_t core_count, const char *name, entry_manager &entry_mgr,
			bool pool_threads = false, wait_seconds idle_timeout = std::chrono::seconds (5));

      // override this if want to change core type
      virtual std::unique_ptr<core> allocate_core (bool pool_threads);

      virtual void allocate_cores (std::size_t core_count);
      virtual void assign_workers_to_cores (std::size_t worker_count);

      // get next core by policy
      virtual std::size_t get_next_core (void);
      // get next core by round robin scheduling (default policy)
      std::size_t get_round_robin_core_hash (void);
      // get the index into m_cores of the core that core_hash maps to
      std::size_t get_core_index (std::size_t core_hash) const;

      bool begin_task_submission (void);
      void end_task_submission (void);
      void wait_for_task_submissions (void);

      // flags
      static constexpr std::uint64_t SUBMISSION_STOP_FLAG = std::uint64_t { 1 } << 63;
      static constexpr std::uint64_t SUBMISSION_COUNT_MASK = ~SUBMISSION_STOP_FLAG;

      // core variables
      std::vector<std::unique_ptr<core>> m_cores;

      // the number of workers
      std::size_t m_pool_size;

      // set to true when stopped
      std::atomic<bool> m_stopped;

      // stop closes the high bit before waiting for the admitted submission count to reach zero.
      // this makes task handoff and a subsequent queue-retirement pass linearizable.
      std::atomic<std::uint64_t> m_submission_state;
      std::mutex m_submission_mutex;
      std::condition_variable m_submission_cv;

      std::mutex m_stop_mutex;
      std::condition_variable m_stop_cv;
      bool m_stop_completed;
      std::thread::id m_stopping_thread;

      // [optional] round robin counter used to dispatch tasks on cores
      std::atomic<std::size_t> m_round_robin_counter;
  };

  // worker_pool_impl<Stats>::stats_base
  //
  // description
  //    empty if Stats is false
  //
  template <stats_t Stats>
  class worker_pool_impl<Stats>::stats_base
  {
    public:
      stats_base () = default;
      ~stats_base () = default;

      stats_base (const stats_base &) = delete;
      stats_base &operator= (const stats_base &) = delete;
      stats_base (stats_base &&) = default;
      stats_base &operator= (stats_base &&) = default;

      // empty base
  };

  template <>
  class worker_pool_impl<stats_t::on>::stats_base
  {
    public:
      stats_base ();
      ~stats_base ();

      stats_base (const stats_base &) = delete;
      stats_base &operator= (const stats_base &) = delete;

      stats_base (stats_base &&other);
      stats_base &operator= (stats_base &&other);

      // stats
      cubperf::statset *statset;
      // timing
      cubperf::time_point time;
  };

  // worker_pool_impl<Stats>::task_queue
  //
  // description
  //    a FIFO queue of wrapped tasks. the tasks are linked through their own entries (task_queue_entry), so that no
  //    operation allocates memory or fails.
  //
  template <stats_t Stats>
  class worker_pool_impl<Stats>::task_queue
  {
    public:
      task_queue ();
      ~task_queue ();

      task_queue (const task_queue &) = delete;
      task_queue &operator= (const task_queue &) = delete;

      bool empty (void) const;
      std::size_t size (void) const;

      void push_back (wrapped_task &&task_ref);
      void push_front (wrapped_task &&task_ref);
      wrapped_task pop_front (void);
      // moves all tasks of the other queue behind the tasks of this one
      void append (task_queue &other);

      std::chrono::steady_clock::time_point get_front_submission_time (void) const;
      bool has_lock_owner (void) const;

    private:
      task_type *m_head;
      task_type *m_tail;
      std::size_t m_size;
  };

  // worker_pool_impl<Stats>::core
  //
  // description
  //    a worker pool core execution. manages a sub-group of workers.
  //    acts as middleman between worker pool and workers
  //
  //    task in: execute_task
  //    task out: execute_task (immediately execute) or get_task_or_become_available (queued task)
  //
  template <stats_t Stats>
  class worker_pool_impl<Stats>::core_impl : public worker_pool::core
  {
      friend class worker_pool_impl;

    protected:
      // forward definition
      class snapshot_guard;

    public:
      // forward definition of nested class worker
      class worker_impl;

      virtual ~core_impl (void);

      void initialize (std::size_t worker_count) override;

      // execute task
      void execute_task (task_type *task_p, task_submission_options options) override;

      // ensure every available worker has a live thread waiting for tasks.
      // workers currently executing a task are skipped — they already have a thread.
      void warmup (void) override;

      // notify workers to stop; if any of core's workers are still running, returns true
      bool stop_execution (void) override;
      // moves the queued tasks into the given queue
      virtual void take_queued_tasks (task_queue &taken);

      // get a task or add worker to free active list (still running, but ready to execute another task)
      std::optional<wrapped_task> get_task_or_become_available (worker &worker_arg);
      void become_available (worker &worker_arg);

      // is worker available?
      void check_worker_not_available (const worker &worker_arg);

      std::size_t get_worker_count (void) const override;

      // stats
      void get_stats (cubperf::stat_value *stats_out) const override;

      // context management
      // map function to all workers (and their contexts)
      template <typename Func, typename ... Args>
      void map_running_contexts (bool &stop, Func &&func, Args &&... args) const;

    protected:
      core_impl (bool pool_threads);

      // override this if want to change worker type
      virtual std::unique_ptr<worker> allocate_worker ();

      // initialize
      virtual void allocate_workers (std::size_t worker_count);
      virtual void initialize_workers ();

      virtual void initialize_persistent_worker (worker *w);

      // snapshot
      std::vector<worker *> fix_workers_snapshot () const;
      std::vector<worker *> fix_workers_snapshot (std::unique_lock<std::mutex> &ulock) const;
      void release_workers_snapshot () const;
      bool has_workers_snapshot_readers () const;

      virtual worker *get_available_worker ();

      void try_execute_task (worker_impl *worker_p, wrapped_task &&task_ref);

      // support reading from snapshot
      std::vector<std::unique_ptr<worker>> m_workers;
      mutable std::size_t m_workers_readers;
      mutable std::condition_variable m_workers_readers_cv;

      std::vector<worker *> m_available_workers;
      task_queue m_task_queue;

      // guards the members in core
      mutable std::mutex m_core_mutex;
      // both m_core_mutex and th_entry_lock can be held simultaneously.
      // to avoid deadlocks, you must follow a consistent locking order; th_entry_lock should be acquired first.
  };

  // worker_pool_impl<Stats>::core_impl::snapshot
  //
  // description
  //    workers snapshot helper
  //
  template <stats_t Stats>
  class worker_pool_impl<Stats>::core_impl::snapshot_guard
  {
    public:
      explicit snapshot_guard (const core_impl *core);
      explicit snapshot_guard (const core_impl *core, std::unique_lock<std::mutex> &ulock);
      ~snapshot_guard ();

      snapshot_guard (const snapshot_guard &) = delete;
      snapshot_guard &operator= (const snapshot_guard &) = delete;

      snapshot_guard (snapshot_guard &&) = delete;
      snapshot_guard &operator= (snapshot_guard &&) = delete;

      const std::vector<worker *> &get_snapshot () const;

    private:
      const core_impl *m_core;
      std::vector<worker *> m_snapshot;
  };

  // worker_pool_impl<Stats>::core_impl::worker_impl
  //
  // description
  //    the worker is a worker pool nested class and represents one instance of execution. its purpose is to store the
  //    context, manage multiple task executions of a single thread and collect statistics.
  //
  template <stats_t Stats>
  class worker_pool_impl<Stats>::core_impl::worker_impl : public worker_pool::core::worker
  {
      friend class core_impl;

    public:
      virtual ~worker_impl (void);

      // init
      void initialize () override;

      // persistent worker
      void set_persistent ();

      // start thread for current worker
      bool start_thread (void);
      bool has_thread (void);

      // assign task to worker; wake a running thread or start a new one.
      std::optional<wrapped_task> assign_task (wrapped_task &&task_ref);
      // [optional] used only to prestart pooled threads.
      bool assign_task (void);

      // stop execution; if worker has a thread running, returns true
      bool stop_execution (void) override;

      std::mutex &get_mutex (void)
      {
	return m_task_mutex;
      }

      // stats
      void get_stats (cubperf::stat_value *stats_out) const override;

      // map function to context (if a task is running and if context is available)
      //
      // note - sometimes a thread has a context assigned, but it is waiting for tasks. if that's the case, the
      //        function will not be applied, since it is not considered a "running" context.
      //
      template <typename Func, typename ... Args>
      void map_context_if_running (bool &stop, Func &&func, Args &&... args);

    protected:
      worker_impl ();

      // run function invoked by spawned thread
      virtual void run (void);
      void run_in_thread (void);
      virtual void on_thread_exit (void);
      std::size_t decrement_active_thread_count (void);
      bool has_active_threads (void) const;

      // run initialization (creating execution context)
      void init_run (void);
      // finishing initialization (retiring execution context, worker becomes inactive)
      void finish_run (void);

      // execute m_wrapped_task
      void execute_current_task (void);
      virtual void before_task_execution (void);
      virtual void after_task_execution (void);

      // retire m_wrapped_task
      virtual void retire_current_task (void);
      void publish_running_context (void);
      void unpublish_running_context (void);
      bool try_pin_running_context (void);
      void unpin_running_context (void);
      // get new task from 1. worker pool task queue or 2. wait for incoming tasks
      virtual bool get_new_task (void);
      template <typename P>
      void wait_while_idle (std::unique_lock<std::mutex> &ulock, P is_woken_up);

      context_type *m_context_p;		    // execution context (same lifetime as spawned thread)
      std::optional<wrapped_task> m_wrapped_task;   // current task and metadata

      // synchronization on task wait
      std::condition_variable m_task_cv;	    // condition variable used to notify when a task is assigned or when
      // worker is stopped
      std::mutex m_task_mutex;			    // mutex to protect waiting task condition

      static constexpr std::uint32_t RUNNING_CONTEXT_FLAG = std::uint32_t { 1 } << 31;
      static constexpr std::uint32_t RUNNING_CONTEXT_READER_MASK = ~RUNNING_CONTEXT_FLAG;
      std::atomic<std::uint32_t> m_running_context_state;
      mutable std::shared_mutex m_context_mutex;

      std::atomic<bool> m_stop;			    // stop execution (set to true when worker pool is stopped)
      bool m_persistent;			    // this worker always has the own thread
      bool m_has_thread;			    // true if worker has a thread running
      // detached thread entries that have not completely returned
      std::atomic<std::size_t> m_active_thread_count;

      stats_base m_stats;			    // bool if Stats is false
  };

  // worker_pool_impl<Stats>::wrapped_task
  //
  // description
  //    wrapper task for timing.
  //
  template <stats_t Stats>
  class worker_pool_impl<Stats>::wrapped_task
  {
      friend class task_queue;

    private:
      struct task_only
      {
	task_type *task;
      };

      struct task_with_stats
      {
	task_type *task;

	cubperf::time_point time;

	// Other stats might be added here
      };

      using inner_type = typename std::conditional_t<Stats == stats_t::on, task_with_stats, task_only>;

    public:
      explicit wrapped_task (task_type *task_p, task_submission_options options = {});
      ~wrapped_task ();

      wrapped_task (const wrapped_task &) = delete;
      wrapped_task &operator= (const wrapped_task &) = delete;

      wrapped_task (wrapped_task &&other);
      wrapped_task &operator= (wrapped_task &&other) = delete;

      cubperf::time_point &get_time (void);
      task_admission get_admission (void) const;
      bool is_lock_owner (void) const;

      // helper
      void execute (context_type &thread_ref);
      void retire (void);

    private:
      // from the queue
      explicit wrapped_task (task_type &queued_task);
      // to the queue; the queue owns the task afterwards
      task_type *move_to_queue_entry (void);

      inner_type m_inner;
      task_submission_options m_options;
      std::chrono::steady_clock::time_point m_submission_time;
  };

  //////////////////////////////////////////////////////////////////////////
  // statistics
  //////////////////////////////////////////////////////////////////////////

  template <stats_t Stats>
  class worker_pool_impl<Stats>::stats
  {
    public:
      enum class id : cubperf::stat_id
      {
	start_thread = 0,
	create_context = 1,
	execute_task = 2,
	retire_task = 3,
	found_in_queue = 4,
	wakeup_with_task = 5,
	recycle_context = 6,
	retire_context = 7,

	// must be last
	type_count
      };

      static const cubperf::statset_definition statdef;

      static constexpr cubperf::stat_definition make_def (id stat_id, cubperf::stat_definition::type stat_type,
	  const char *first_name, const char *second_name);

      static stats_base create (void);
      static void destroy (stats_base &base);

      static void time_and_increment (stats_base &base, id stat_id);
      static void time_and_increment (stats_base &base, id stat_id, cubperf::duration d);
      static void accumulate (const stats_base &base, cubperf::stat_value *where);
      static void accumulate (const stats_base &base, stats_base &where);

      static std::size_t get_count (void);
      static const char *get_name (std::size_t stat_index);

    private:
      stats () = delete;
  };

  //////////////////////////////////////////////////////////////////////////
  // base functions
  //////////////////////////////////////////////////////////////////////////

  // system_core_count - return system core counts or 1 (if system core count cannot be obtained).
  //
  // use it as core count if the task execution must be highly tuned.
  // does not return 0
  std::size_t system_core_count (void);

  // log that a task let out an exception
  void wp_report_task_out_of_memory (const std::string &pool_name);
  void wp_report_task_exception (const std::string &pool_name, const char *what);

  bool wp_is_thread_always_alive_forced ();
  void wp_set_force_thread_always_alive ();

} // namespace cubthread

namespace cubthread
{
  //////////////////////////////////////////////////////////////////////////
  // worker_pool_impl<Stats>
  //////////////////////////////////////////////////////////////////////////

  template <stats_t Stats>
  worker_pool_impl<Stats>::worker_pool_impl (std::size_t pool_size, std::size_t core_count, const char *name,
      entry_manager &entry_mgr, bool pool_threads, wait_seconds idle_timeout)
    : worker_pool (name, entry_mgr, pool_threads, idle_timeout)
    , m_pool_size (pool_size)
    , m_stopped (false)
    , m_submission_state (0)
    , m_stop_completed (false)
    , m_stopping_thread ()
    , m_round_robin_counter (0)
  {
    assert (core_count > 0 && core_count <= pool_size);

    // [optional] this option must be useful using perf
    if (wp_is_thread_always_alive_forced ())
      {
	// override pooling/wait time options to keep threads always alive
	m_pool_threads = true;
	m_idle_timeout.set_infinite_wait ();
      }
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::~worker_pool_impl ()
  {
    // not safe to destroy running pools
    assert (m_stopped);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::initialize (std::size_t worker_count, std::size_t core_count)
  {
    allocate_cores (core_count);
    assign_workers_to_cores (worker_count);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::execute (task_type *work_arg, task_submission_options options)
  {
    assert (work_arg != nullptr);

    if (!begin_task_submission ())
      {
	work_arg->retire ();
	return;
      }

    std::size_t core_index = get_next_core () % m_cores.size ();
    m_cores[core_index]->execute_task (work_arg, options);

    end_task_submission ();
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::execute_on_core (task_type *work_arg, std::size_t core_hash,
      task_submission_options options)
  {
    assert (work_arg != nullptr);

    if (!begin_task_submission ())
      {
	work_arg->retire ();
	return;
      }

    std::size_t core_index = get_core_index (core_hash);
    m_cores[core_index]->execute_task (work_arg, options);

    end_task_submission ();
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::begin_task_submission (void)
  {
    std::uint64_t state;

    state = m_submission_state.load (std::memory_order_acquire);
    while ((state & SUBMISSION_STOP_FLAG) == 0)
      {
	assert ((state & SUBMISSION_COUNT_MASK) != SUBMISSION_COUNT_MASK);
	if (m_submission_state.compare_exchange_weak (state, state + 1, std::memory_order_acq_rel,
	    std::memory_order_acquire))
	  {
	    return true;
	  }
      }

    return false;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::end_task_submission (void)
  {
    std::uint64_t previous;

    previous = m_submission_state.fetch_sub (1, std::memory_order_acq_rel);
    assert ((previous & SUBMISSION_COUNT_MASK) > 0);

    if ((previous & SUBMISSION_STOP_FLAG) != 0 && (previous & SUBMISSION_COUNT_MASK) == 1)
      {
	{
	  std::lock_guard<std::mutex> lock (m_submission_mutex);
	}
	m_submission_cv.notify_all ();
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::wait_for_task_submissions (void)
  {
    std::unique_lock<std::mutex> ulock (m_submission_mutex);

    m_submission_cv.wait (ulock, [this] ()
    {
      return (m_submission_state.load (std::memory_order_acquire) & SUBMISSION_COUNT_MASK) == 0;
    });
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::is_running (void) const
  {
    return !m_stopped;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::warmup (void)
  {
    for (auto &it : m_cores)
      {
	it->warmup ();
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::stop_execution (void)
  {
    bool called_from_worker = is_current_thread_worker ();
    assert_release_error (!called_from_worker);
    if (called_from_worker)
      {
	// synchronous shutdown cannot wait for the detached thread that is executing this call. keep the pool alive and
	// let the owner retry shutdown from an external thread.
	return;
      }

    {
      std::unique_lock<std::mutex> ulock (m_stop_mutex);

      if (m_stopped.load (std::memory_order_acquire))
	{
	  if (m_stopping_thread == std::this_thread::get_id ())
	    {
	      return;
	    }

	  m_stop_cv.wait (ulock, [this] ()
	  {
	    return m_stop_completed;
	  });
	  return;
	}

      m_stopped.store (true, std::memory_order_release);
      m_stopping_thread = std::this_thread::get_id ();
    }

    m_submission_state.fetch_or (SUBMISSION_STOP_FLAG, std::memory_order_acq_rel);
    wait_for_task_submissions ();

    // all submissions admitted before the stop flag are now completely handed off or requeued. New submissions are
    // rejected before touching a core, so this is the only queue-drain pass required.
    task_queue queued_tasks;
    for (const auto &it : m_cores)
      {
	assert (dynamic_cast<core_impl *> (it.get ()));

	static_cast<core_impl *> (it.get ())->take_queued_tasks (queued_tasks);
      }

    // publish worker stop requests before invoking arbitrary task retirement callbacks. slow callback must not delay
    // cancellation of currently running work; m_stopped already prevents every worker from dequeuing drained work.
    for (const auto &it : m_cores)
      {
	(void) it->stop_execution ();
      }

    while (!queued_tasks.empty ())
      {
	wrapped_task queued_task = queued_tasks.pop_front ();
	queued_task.retire ();
      }

#if defined (NDEBUG)
    const std::chrono::seconds time_wait_to_thread_stop (30);   // timeout duration = 30 secs on release mode
    const std::chrono::milliseconds time_spin_sleep (10);       // sleep between spins for 10 milliseconds
#else // DEBUG
    const std::chrono::seconds time_wait_to_thread_stop (60);   // timeout duration = 60 secs on debug mode
    const std::chrono::milliseconds time_spin_sleep (10);       // sleep between spins for 10 milliseconds
#endif

    auto timeout = std::chrono::steady_clock::now () + time_wait_to_thread_stop;
    bool has_running_workers;

    while (true)
      {
	// notify all cores to stop
	has_running_workers = false;

	for (const auto &it : m_cores)
	  {
	    // notify all workers to stop. if any worker is still running, is_not_stopped = true is output
	    has_running_workers |= it->stop_execution ();
	  }

	if (!has_running_workers)
	  {
	    // all stopped
	    break;
	  }

	if (std::chrono::steady_clock::now () > timeout)
	  {
	    // returning here would let the caller destroy objects still used by detached threads.
	    // keep waiting in release builds and periodically report the stalled shutdown
	    // debug builds retain the assertion for diagnosis.
	    er_log_debug (ARG_FILE_LINE, "worker pool '%s' is still stopping\n", m_name.c_str ());
	    assert (false);
	    timeout = std::chrono::steady_clock::now () + time_wait_to_thread_stop;
	  }

	// sleep for a while to give running threads a chance to finish
	std::this_thread::sleep_for (time_spin_sleep);
      }

    {
      std::lock_guard<std::mutex> lock (m_stop_mutex);
      m_stop_completed = true;
      m_stopping_thread = std::thread::id ();
    }
    m_stop_cv.notify_all ();
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::get_pool_size (void) const
  {
    return m_pool_size;
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::get_core_count (void) const
  {
    return m_cores.size ();
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::get_stats (cubperf::stat_value *stats_out) const
  {
    for (const auto &it : m_cores)
      {
	it->get_stats (stats_out);
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::er_log_stats (void) const
  {
    if constexpr (Stats == stats_t::on)
      {
	std::vector<cubperf::stat_value> statset (stats::get_count (), 0);
	std::stringstream ss;

	std::memset (statset.data (), 0, stats::get_count () * sizeof (cubperf::stat_value));
	get_stats (statset.data ());

	ss << "Worker pool statistics: " << m_name << std::endl;

	for (std::size_t index = 0; index < stats::get_count (); index++)
	  {
	    ss << "\t" << stats::get_name (index) << ": ";
	    ss << statset[index] << std::endl;
	  }

	_er_log_debug (ARG_FILE_LINE, "%s", ss.str ().c_str ());
      }
  }

  template <stats_t Stats>
  template <typename Func, typename ... Args>
  void
  worker_pool_impl<Stats>::map_running_contexts (Func &&func, Args &&... args)
  {
    bool stop = false;
    for (const auto &it : m_cores)
      {
	assert (dynamic_cast<core_impl *> (it.get ()));

	static_cast<core_impl *> (it.get ())->map_running_contexts (stop, func, args...);
	if (stop)
	  {
	    // mapping is stopped
	    return;
	  }
      }
  }

  template <stats_t Stats>
  template <typename Func, typename ... Args>
  void
  worker_pool_impl<Stats>::map_cores (Func &&func, Args &&... args)
  {
    bool stop = false;
    for (const auto &it : m_cores)
      {
	func (*static_cast<core_impl *> (it.get ()), stop, args...);
	if (stop)
	  {
	    // mapping is stopped
	    return;
	  }
      }
  }

  template <stats_t Stats>
  std::unique_ptr<typename worker_pool::core>
  worker_pool_impl<Stats>::allocate_core (bool pool_threads)
  {
    return std::unique_ptr<core> (new core_impl (pool_threads));
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::allocate_cores (std::size_t core_count)
  {
    std::size_t it;

    m_cores.reserve (core_count);
    for (it = 0; it < core_count; it++)
      {
	m_cores.push_back (allocate_core (m_pool_threads));
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::assign_workers_to_cores (std::size_t worker_count)
  {
    std::size_t quotient, remainder;
    std::size_t it;

    quotient = worker_count / m_cores.size ();
    remainder = worker_count % m_cores.size ();

    // core may publish itself to a daemon from initialize (). make every parent pointer valid before the first core
    // becomes externally visible.
    for (it = 0; it < m_cores.size (); ++it)
      {
	m_cores[it]->set_parent_pool (*this);
      }

    for (it = 0; it < remainder; it++)
      {
	m_cores[it]->initialize (quotient + 1);
      }
    for (; it < m_cores.size (); it++)
      {
	m_cores[it]->initialize (quotient);
      }
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::get_next_core (void)
  {
    return get_round_robin_core_hash ();
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::get_round_robin_core_hash (void)
  {
    // cores are not necessarily equal, so we try to preserve the assignments proportional to their size.
    // if the worker pool size is 15 and there are four cores, three of them will have four workers and one only three.
    // task are dispatched in this order:
    //
    // core 1  |  core 2  |  core 3  |  core 4
    //      1  |       2  |       3  |       4
    //      5  |       6  |       7  |       8
    //      9  |      10  |      11  |      12
    //     13  |      14  |      15                   // last one is skipped this round to keep proportions
    //     16  |      17  |      18  |      19
    //  ...
    //

    // get a core index atomically
    std::size_t index;
    std::size_t next_index;

    while (true)
      {
	index = m_round_robin_counter;

	next_index = index + 1;
	if (next_index == m_pool_size)
	  {
	    next_index = 0;
	  }

	if (m_round_robin_counter.compare_exchange_strong (index, next_index))
	  {
	    // my index is found
	    break;
	  }
      }

    return index;
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::get_core_index (std::size_t core_hash) const
  {
    return core_hash % m_cores.size ();
  }

  //////////////////////////////////////////////////////////////////////////
  // worker_pool_impl<Stats>::stats_base
  //////////////////////////////////////////////////////////////////////////

  inline
  worker_pool_impl<stats_t::on>::stats_base::stats_base ()
    : statset (nullptr)
    , time ()
  {
  }

  inline
  worker_pool_impl<stats_t::on>::stats_base::~stats_base ()
  {
  }

  inline
  worker_pool_impl<stats_t::on>::stats_base::stats_base (stats_base &&other)
    : statset (other.statset)
    , time (other.time)
  {
    other.statset = nullptr;
  }

  inline worker_pool_impl<stats_t::on>::stats_base &
  worker_pool_impl<stats_t::on>::stats_base::operator= (stats_base &&other)
  {
    if (this != &other)
      {
	delete statset;
	statset = other.statset;
	time = other.time;
	other.statset = nullptr;
      }
    return *this;
  }

  //////////////////////////////////////////////////////////////////////////
  // worker_pool_impl<Stats>::core_impl
  //////////////////////////////////////////////////////////////////////////

  template <stats_t Stats>
  worker_pool_impl<Stats>::core_impl::core_impl (bool pool_threads)
    : worker_pool::core (pool_threads)
    , m_workers_readers (0)
  {
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::core_impl::~core_impl ()
  {
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::initialize (std::size_t worker_count)
  {
    assert (worker_count > 0);

    // resources reserve
    m_available_workers.reserve (worker_count);

    // workers
    allocate_workers (worker_count);
    initialize_workers ();
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::execute_task (task_type *task_p, task_submission_options options)
  {
    // find an available worker
    // 1. one already active is preferable
    // 2. inactive will do too
    // 3. if no workers, enqueue the task

    assert (task_p != nullptr);

    worker_impl *worker_p = nullptr;

    wrapped_task task_ref (task_p, options);
    std::unique_lock<std::mutex> ulock (m_core_mutex);

    if (!m_parent_pool->is_running ())
      {
	// this submission was admitted before the stop gate closed.
	// queue it so stop_execution () retires it only after the submission count is released.
	// invoking arbitrary retire callbacks here could deadlock a reentrant stop.
	m_task_queue.push_back (std::move (task_ref));
	return;
      }

    worker_p = static_cast<worker_impl *> (get_available_worker ());
    if (worker_p)
      {
	// preserve FIFO order when queued tasks already exist
	if (!m_task_queue.empty ())
	  {
	    // enqueue the new task behind existing work
	    m_task_queue.push_back (std::move (task_ref));

	    // dispatch the oldest queued task first
	    wrapped_task queued_task = m_task_queue.pop_front ();

	    ulock.unlock ();

	    try_execute_task (worker_p, std::move (queued_task));
	  }
	else
	  {
	    ulock.unlock ();

	    try_execute_task (worker_p, std::move (task_ref));
	  }
      }
    else
      {
	// save to queue
	m_task_queue.push_back (std::move (task_ref));
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::warmup (void)
  {
    std::lock_guard<std::mutex> lock (m_core_mutex);
    worker_impl *w;

    if (!m_parent_pool->is_running ())
      {
	return;
      }

    for (auto it = m_available_workers.begin (); it != m_available_workers.end (); )
      {
	assert (dynamic_cast<worker_impl *> (*it));
	w = static_cast<worker_impl *> (*it);
	if (!w->has_thread ())
	  {
	    if (w->assign_task ())
	      {
		it = m_available_workers.erase (it);
	      }
	    else
	      {
		++it;
	      }
	  }
	else
	  {
	    ++it;
	  }
      }
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::stop_execution (void)
  {
    bool has_running_workers = false;

    snapshot_guard snapshot (this);

    // tell all workers to stop
    for (const auto &it : snapshot.get_snapshot ())
      {
	has_running_workers |= it->stop_execution ();
      }

    return has_running_workers;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::take_queued_tasks (task_queue &taken)
  {
    std::lock_guard<std::mutex> lock (m_core_mutex);

    taken.append (m_task_queue);
  }

  template <stats_t Stats>
  std::optional<typename worker_pool_impl<Stats>::wrapped_task>
  worker_pool_impl<Stats>::core_impl::get_task_or_become_available (worker &worker_arg)
  {
    std::unique_lock<std::mutex> ulock (m_core_mutex);

    if (m_parent_pool->is_running () && !m_task_queue.empty ())
      {
	wrapped_task queued_task = m_task_queue.pop_front ();

	return std::optional<wrapped_task> (std::in_place, std::move (queued_task));
      }

    m_available_workers.push_back (&worker_arg);
    assert (m_available_workers.size () <= m_workers.size ());

    return std::nullopt;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::become_available (worker &worker_arg)
  {
    std::unique_lock<std::mutex> ulock (m_core_mutex);

    m_available_workers.push_back (&worker_arg);
    assert (m_available_workers.size () <= m_workers.size ());
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::check_worker_not_available (const worker &worker_arg)
  {
#if !defined (NDEBUG)
    std::unique_lock<std::mutex> ulock (m_core_mutex);

    for (const auto it : m_available_workers)
      {
	assert (it != &worker_arg);
      }
#endif // DEBUG
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::core_impl::get_worker_count (void) const
  {
    std::lock_guard<std::mutex> lock (m_core_mutex);
    return m_workers.size ();
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::get_stats (cubperf::stat_value *stats_out) const
  {
    snapshot_guard snapshot (this);

    for (const auto &it : snapshot.get_snapshot ())
      {
	it->get_stats (stats_out);
      }
  }

  template <stats_t Stats>
  template <typename Func, typename ... Args>
  void
  worker_pool_impl<Stats>::core_impl::map_running_contexts (bool &stop, Func &&func, Args &&... args) const
  {
    snapshot_guard snapshot (this);

    for (const auto &it : snapshot.get_snapshot ())
      {
	assert (dynamic_cast<worker_impl *> (it));

	static_cast<worker_impl *> (it)->map_context_if_running (stop, func, args...);
	if (stop)
	  {
	    // stop mapping
	    return;
	  }
      }
  }

  template <stats_t Stats>
  std::unique_ptr<typename worker_pool::core::worker>
  worker_pool_impl<Stats>::core_impl::allocate_worker ()
  {
    return std::unique_ptr<worker> (new worker_impl ());
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::allocate_workers (std::size_t worker_count)
  {
    std::size_t it;

    m_workers.reserve (worker_count);
    for (it = 0; it < worker_count; it++)
      {
	m_workers.push_back (allocate_worker ());
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::initialize_workers ()
  {
    std::lock_guard<std::mutex> lock (m_core_mutex);

    assert (m_workers.begin () != m_workers.end ());

    initialize_persistent_worker (m_workers.begin ()->get ());

    for (auto it = ++m_workers.begin (); it != m_workers.end (); it++)
      {
	(*it)->set_parent_core (*this);

	if (m_pool_threads)
	  {
	    assert (dynamic_cast<worker_impl *> (it->get ()));

	    // assign task / start thread
	    // it will add itself to available workers
	    if (!static_cast<worker_impl *> (it->get ())->assign_task ())
	      {
		// add to available workers
		m_available_workers.push_back (it->get ());
	      }
	  }
	else
	  {
	    // add to available workers
	    m_available_workers.push_back (it->get ());
	  }
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::initialize_persistent_worker (worker *w)
  {
    // at least one worker must have active thread
    static_cast<worker_impl *> (w)->set_parent_core (*this);
    static_cast<worker_impl *> (w)->set_persistent ();
    if (!static_cast<worker_impl *> (w)->assign_task ())
      {
	// add to available workers
	m_available_workers.push_back (w);
      }
  }

  template <stats_t Stats>
  std::vector<worker_pool::core::worker *>
  worker_pool_impl<Stats>::core_impl::fix_workers_snapshot () const
  {
    std::unique_lock<std::mutex> ulock (m_core_mutex);

    return fix_workers_snapshot (ulock);
  }

  template <stats_t Stats>
  std::vector<worker_pool::core::worker *>
  worker_pool_impl<Stats>::core_impl::fix_workers_snapshot (std::unique_lock<std::mutex> &ulock) const
  {
    assert (ulock.owns_lock ());

    std::vector<worker *> snapshot;

    snapshot.reserve (m_workers.size ());
    // fix
    ++m_workers_readers;
    // copy
    for (auto &it : m_workers)
      {
	snapshot.push_back (it.get ());
      }

    return snapshot;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::release_workers_snapshot () const
  {
    bool notify = false;

    {
      std::lock_guard<std::mutex> lock (m_core_mutex);

      assert (m_workers_readers > 0);
      --m_workers_readers;
      notify = m_workers_readers == 0;
    }

    if (notify)
      {
	m_workers_readers_cv.notify_all ();
      }
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::has_workers_snapshot_readers () const
  {
    // should hold m_core_mutex in caller scope
    return m_workers_readers > 0;
  }

  template <stats_t Stats>
  worker_pool::core::worker *
  worker_pool_impl<Stats>::core_impl::get_available_worker ()
  {
    // must be called holding m_core_mutex.
    // it calls has_thread (), which locks m_task_mutex; caller must not hold m_task_mutex

    worker *worker_p;

    if (m_available_workers.empty ())
      {
	return nullptr;
      }

    // the most recently returned worker first: its cache is warm, and the rest idle long enough to end their threads
    for (auto it = m_available_workers.rbegin (); it != m_available_workers.rend (); it++)
      {
	if (static_cast<worker_impl *> (*it)->has_thread ())
	  {
	    worker_p = *it;
	    m_available_workers.erase (std::prev (it.base ()));

	    return worker_p;
	  }
      }

    worker_p = m_available_workers.back ();
    m_available_workers.pop_back ();

    return worker_p;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::try_execute_task (worker_impl *worker_p, wrapped_task &&task_ref)
  {
    std::optional<wrapped_task> unexecuted_task = worker_p->assign_task (std::move (task_ref));
    if (unexecuted_task.has_value ())
      {
	// failed to start new thread
	std::unique_lock<std::mutex> ulock (this->m_core_mutex);
	// requeue the task at the front to preserve FIFO order
	m_task_queue.push_front (std::move (*unexecuted_task));
	// return the worker back
	m_available_workers.push_back (worker_p);

	// a thread that became idle while the task was out of the queue did not see it, and waits to be notified
	worker_p = static_cast<worker_impl *> (get_available_worker ());
	if (!m_parent_pool->is_running () || !worker_p->has_thread ())
	  {
	    m_available_workers.push_back (worker_p);
	    return;
	  }

	wrapped_task queued_task = m_task_queue.pop_front ();

	ulock.unlock ();

	try_execute_task (worker_p, std::move (queued_task));
      }
  }

  //////////////////////////////////////////////////////////////////////////
  // worker_pool_impl<Stats>::core_impl::snapshot
  //////////////////////////////////////////////////////////////////////////

  template <stats_t Stats>
  worker_pool_impl<Stats>::core_impl::snapshot_guard::snapshot_guard (const core_impl *core)
    : m_core (core)
  {
    assert (m_core);

    m_snapshot = m_core->fix_workers_snapshot ();
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::core_impl::snapshot_guard::snapshot_guard (const core_impl *core,
      std::unique_lock<std::mutex> &ulock)
    : m_core (core)
  {
    assert (m_core);
    assert (ulock.owns_lock ());

    m_snapshot = m_core->fix_workers_snapshot (ulock);
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::core_impl::snapshot_guard::~snapshot_guard ()
  {
    m_core->release_workers_snapshot ();
  }

  template <stats_t Stats>
  const std::vector<worker_pool::core::worker *> &
  worker_pool_impl<Stats>::core_impl::snapshot_guard::get_snapshot () const
  {
    return m_snapshot;
  }

  //////////////////////////////////////////////////////////////////////////
  // worker_pool_impl<Stats>::core_impl::worker_impl
  //////////////////////////////////////////////////////////////////////////

  template <stats_t Stats>
  worker_pool_impl<Stats>::core_impl::worker_impl::worker_impl ()
    : worker_pool::core::worker ()
    , m_context_p (nullptr)
    , m_wrapped_task (std::nullopt)
    , m_running_context_state (0)
    , m_stop (false)
    , m_persistent (false)
    , m_has_thread (false)
    , m_active_thread_count (0)
    , m_stats (stats::create ())
  {
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::core_impl::worker_impl::~worker_impl (void)
  {
    assert (!has_active_threads ());
    stats::destroy (m_stats);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::initialize (void)
  {
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::set_persistent ()
  {
    m_persistent = true;
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::worker_impl::start_thread (void)
  {
    std::thread thread;

    assert (m_has_thread);
    m_active_thread_count.fetch_add (1, std::memory_order_acq_rel);

    try
      {
	thread = std::thread (&worker_impl::run_in_thread, this);
	thread.detach ();
      }
    catch (const std::exception &e)
      {
	// no thread (std::system_error), or no memory for its start (std::bad_alloc)
	std::size_t previous = m_active_thread_count.fetch_sub (1, std::memory_order_acq_rel);
	assert (previous > 0);
	// er_set ( ... )
	er_log_debug (ARG_FILE_LINE, "failed to start the thread: %s\n", e.what ());
	return false;
      }
    return true;
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::worker_impl::has_thread (void)
  {
    std::unique_lock<std::mutex> ulock (m_task_mutex);

    return m_has_thread;
  }

  template <stats_t Stats>
  std::optional<typename worker_pool_impl<Stats>::wrapped_task>
  worker_pool_impl<Stats>::core_impl::worker_impl::assign_task (wrapped_task &&task_ref)
  {
    std::unique_lock<std::mutex> ulock (m_task_mutex);

    assert (!m_wrapped_task.has_value ());

    // save task
    m_wrapped_task.emplace (std::move (task_ref));

    if (m_has_thread)
      {
	ulock.unlock ();

	// notify waiting thread
	m_task_cv.notify_one ();

	return std::nullopt;
      }

    assert (!m_has_thread);

    m_has_thread = true;

    ulock.unlock ();

    assert (m_context_p == nullptr);

    if (!start_thread ())
      {
	ulock.lock ();

	std::optional<wrapped_task> unexecuted_task (std::in_place, std::move (*m_wrapped_task));
	m_wrapped_task = std::nullopt;

	m_has_thread = false;

	return unexecuted_task;
      }
    return std::nullopt;
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::worker_impl::assign_task (void)
  {
    std::unique_lock<std::mutex> ulock (m_task_mutex);

    assert (!m_wrapped_task.has_value ());

    if (!m_has_thread)
      {
	m_has_thread = true;

	ulock.unlock ();

	assert (m_context_p == nullptr);

	if (!start_thread ())
	  {
	    ulock.lock ();

	    m_has_thread = false;

	    return false;
	  }
      }

    return true;
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::worker_impl::stop_execution (void)
  {
    bool has_thread = false;

    {
      std::unique_lock<std::mutex> ulock (m_task_mutex);

      if (has_active_threads ())
	{
	  // at least one detached thread entry has not completely returned yet.
	  has_thread = true;
	}

      // publish the stop condition before invoking an entry-manager callback. workers cannot dequeue another task
      // while a callback on an earlier worker is still running.
      m_stop = true;
    }
    m_task_cv.notify_one ();

    // context creation and retirement are rare. keep their lock separate from task handoff so periodic context
    // inspection cannot contend with the normal task path.
    {
      std::shared_lock<std::shared_mutex> context_lock (m_context_mutex);
      if (m_context_p != nullptr)
	{
	  // notify context to stop
	  m_parent_core->get_entry_manager ().stop_execution (*m_context_p);
	}
    }
    return has_thread;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::get_stats (cubperf::stat_value *stats_out) const
  {
    stats::accumulate (m_stats, stats_out);
  }

  template <stats_t Stats>
  template <typename Func, typename ... Args>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::map_context_if_running (bool &stop, Func &&func, Args &&... args)
  {
    if (!try_pin_running_context ())
      {
	return;
      }

    context_type *ctxp = m_context_p;

    if (ctxp != nullptr)
      {
	func (*ctxp, stop, args...);
      }

    unpin_running_context ();
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::run (void)
  {
    // clear the affinity at start
    os::resources::cpu::clearaffinity ();
    pthread_setname_np (pthread_self (), m_parent_core->get_parent_pool ()->get_name ().c_str ());

    // do stuff at the beginning like creating context
    init_run ();

    if (!m_wrapped_task.has_value ())
      {
	// started without task; get one
	if (get_new_task ())
	  {
	    assert (m_wrapped_task.has_value ());
	  }
      }

    if (m_wrapped_task.has_value ())
      {
	// loop and execute as many tasks as possible
	do
	  {
	    execute_current_task ();
	  }
	while (get_new_task ());
      }
    else
      {
	// never got a task
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::run_in_thread (void)
  {
    worker_pool *pool = m_parent_core->get_parent_pool ();
    pool->register_current_worker_thread ();
    run ();
    pool->unregister_current_worker_thread ();
    on_thread_exit ();
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::on_thread_exit (void)
  {
    (void) decrement_active_thread_count ();
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::core_impl::worker_impl::decrement_active_thread_count (void)
  {
    std::size_t previous = m_active_thread_count.fetch_sub (1, std::memory_order_acq_rel);
    assert (previous > 0);
    return previous - 1;
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::worker_impl::has_active_threads (void) const
  {
    return m_active_thread_count.load (std::memory_order_acquire) > 0;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::init_run (void)
  {
#if !defined (NDEBUG)
    // safe-guard - threads should [no longer] be available
    assert (dynamic_cast<core_impl *> (m_parent_core));

    static_cast<core_impl *> (m_parent_core)->check_worker_not_available (*this);
#endif

    {
      std::lock_guard<std::mutex> lock (m_task_mutex);

      // safe-guard - we have a thread
      assert (m_has_thread);
    }

    // stats: start thread
    stats::time_and_increment (m_stats, stats::id::start_thread);

    // a context is required
    {
      std::unique_lock<std::shared_mutex> ulock (m_context_mutex);
      m_context_p = &m_parent_core->get_entry_manager ().create_context ();
    }

    // stats: context create
    stats::time_and_increment (m_stats, stats::id::create_context);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::finish_run (void)
  {
    assert (!m_wrapped_task.has_value ());
    assert (m_context_p != nullptr);
    assert (m_running_context_state.load (std::memory_order_acquire) == 0);

    {
      std::unique_lock<std::shared_mutex> ulock (m_context_mutex);

      // retire context
      m_parent_core->get_entry_manager ().retire_context (*m_context_p);
      m_context_p = nullptr;
    }

    // stats: context retire
    stats::time_and_increment (m_stats, stats::id::retire_context);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::execute_current_task (void)
  {
    assert (m_wrapped_task.has_value ());

    before_task_execution ();

    publish_running_context ();

    // execute task
    // a task must handle its own exceptions, since only the task can tell its submitter that it failed. the catch blocks
    // keep the thread, and the task is retired as after a normal end
    try
      {
	m_wrapped_task->execute (*m_context_p);
      }
    catch (const std::bad_alloc &)
      {
	wp_report_task_out_of_memory (m_parent_core->get_parent_pool ()->get_name ());
      }
    catch (const std::exception &e)
      {
	wp_report_task_exception (m_parent_core->get_parent_pool ()->get_name (), e.what ());
      }
    catch (...)
      {
	wp_report_task_exception (m_parent_core->get_parent_pool ()->get_name (), "unknown exception");
      }

    // first, since the slot daemon reads the slot of a published context, which the next call takes away
    unpublish_running_context ();

    after_task_execution ();

    // stats: execute task
    stats::time_and_increment (m_stats, stats::id::execute_task);

    // and retire task
    retire_current_task ();

    // and recycle context before getting another task
    m_parent_core->get_entry_manager ().recycle_context (*m_context_p);
    // stats: context recycle
    stats::time_and_increment (m_stats, stats::id::recycle_context);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::before_task_execution (void)
  {
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::after_task_execution (void)
  {
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::retire_current_task (void)
  {
    assert (m_wrapped_task.has_value ());

    // retire task
    m_wrapped_task->retire ();
    m_wrapped_task = std::nullopt;

    // stats: retire task
    stats::time_and_increment (m_stats, stats::id::retire_task);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::publish_running_context (void)
  {
    assert (m_context_p != nullptr);
    assert (m_running_context_state.load (std::memory_order_relaxed) == 0);
    m_running_context_state.store (RUNNING_CONTEXT_FLAG, std::memory_order_release);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::unpublish_running_context (void)
  {
    std::uint32_t previous = m_running_context_state.fetch_and (RUNNING_CONTEXT_READER_MASK,
			     std::memory_order_acq_rel);
    assert ((previous & RUNNING_CONTEXT_FLAG) != 0);

    while (m_running_context_state.load (std::memory_order_acquire) != 0)
      {
	std::this_thread::yield ();
      }
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::worker_impl::try_pin_running_context (void)
  {
    std::uint32_t state = m_running_context_state.load (std::memory_order_acquire);
    while ((state & RUNNING_CONTEXT_FLAG) != 0)
      {
	assert ((state & RUNNING_CONTEXT_READER_MASK) != RUNNING_CONTEXT_READER_MASK);
	if (m_running_context_state.compare_exchange_weak (state, state + 1, std::memory_order_acquire,
	    std::memory_order_relaxed))
	  {
	    return true;
	  }
      }
    return false;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::unpin_running_context (void)
  {
    std::uint32_t previous = m_running_context_state.fetch_sub (1, std::memory_order_release);
    assert ((previous & RUNNING_CONTEXT_READER_MASK) > 0);
  }

  // wait_while_idle () - wait until the worker is woken up or, unless it is persistent, the idle timeout of its pool
  //
  // is_woken_up (in) : tested with the lock held; whoever makes it true takes the lock and notifies
  //
  // note: a worker that stays idle gives back the free memory of its context once, with the lock released. what comes
  //       meanwhile is found by is_woken_up before the second wait.
  template <stats_t Stats>
  template <typename P>
  void
  worker_pool_impl<Stats>::core_impl::worker_impl::wait_while_idle (std::unique_lock<std::mutex> &ulock, P is_woken_up)
  {
    const std::chrono::seconds trim_after (5);	// not between the requests of a busy session
    wait_seconds idle_timeout = m_persistent ? wait_seconds () : m_parent_core->get_parent_pool ()->get_idle_timeout ();

    if (idle_timeout.m_infinite || idle_timeout.m_duration > trim_after)
      {
	if (condvar_wait (m_task_cv, ulock, wait_seconds (trim_after), is_woken_up))
	  {
	    return;
	  }

	ulock.unlock ();
	m_parent_core->get_entry_manager ().trim_idle_context (*m_context_p);
	ulock.lock ();

	idle_timeout.m_duration -= trim_after;	// of no meaning when infinite
      }
    condvar_wait (m_task_cv, ulock, idle_timeout, is_woken_up);
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::core_impl::worker_impl::get_new_task (void)
  {
    assert (!m_wrapped_task.has_value ());
    assert (dynamic_cast<core_impl *> (m_parent_core));

    std::unique_lock<std::mutex> ulock (m_task_mutex, std::defer_lock);

    // check stop condition
    if (!m_stop)
      {
	// get a queued task or wait for one to come

	// either get a queued task or add to free active list
	// note: returned task cannot be saved directly to m_task_p. if worker is added to wait queue and nullptr is returned,
	//       current thread may be preempted. worker is then claimed from free active list and worker is assigned
	//       a task. this changes expected behavior and can have unwanted consequences.

	std::optional<wrapped_task> queued_task =
		static_cast<core_impl *> (m_parent_core)->get_task_or_become_available (*this);
	if (queued_task.has_value ())
	  {
	    // stats: found in queue
	    stats::time_and_increment (m_stats, stats::id::found_in_queue);

	    m_wrapped_task.emplace (std::move (*queued_task));
	    return true;
	  }

	// wait for task
	ulock.lock ();
	if (!m_wrapped_task.has_value () && !m_stop)
	  {
	    wait_while_idle (ulock, [this] () -> bool { return m_wrapped_task.has_value () || m_stop; });
	  }
	else
	  {
	    // no need to wait
	  }
      }
    else
      {
	// we need to add to available list
	static_cast<core_impl *> (m_parent_core)->become_available (*this);

	ulock.lock ();
      }

    // did I get a task?
    if (!m_wrapped_task.has_value ())
      {
	// no; this thread will stop. from this point forward, if a new task is assigned, a new thread must be spawned
	m_has_thread = false;

	// we need to retire context before another thread uses this worker
	finish_run ();

	return false;
      }
    else
      {
	// unlock mutex
	ulock.unlock ();

	// safe-guard - threads should no longer be available
	static_cast<core_impl *> (m_parent_core)->check_worker_not_available (*this);

	// stats: wake up with task
	stats::time_and_increment (m_stats, stats::id::wakeup_with_task);

	// found task
	return true;
      }
  }

  //////////////////////////////////////////////////////////////////////////
  // worker_pool_impl<Stats>::wrapped_task
  //////////////////////////////////////////////////////////////////////////

  template <stats_t Stats>
  worker_pool_impl<Stats>::wrapped_task::wrapped_task (task_type *task_p, task_submission_options options)
    : m_options (options)
    , m_submission_time (std::chrono::steady_clock::now ())
  {
    assert (task_p != nullptr);

    m_inner.task = task_p;
    if constexpr (Stats == stats_t::on)
      {
	m_inner.time = cubperf::clock::now ();
      }
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::wrapped_task::wrapped_task (task_type &queued_task)
    : m_options (queued_task.m_queue_entry.options)
    , m_submission_time (queued_task.m_queue_entry.submission_time)
  {
    m_inner.task = &queued_task;
    if constexpr (Stats == stats_t::on)
      {
	m_inner.time = queued_task.m_queue_entry.stats_time;
      }
  }

  template <stats_t Stats>
  typename worker_pool::task_type *
  worker_pool_impl<Stats>::wrapped_task::move_to_queue_entry (void)
  {
    assert (m_inner.task != nullptr);

    task_type *task_p = m_inner.task;

    task_p->m_queue_entry.options = m_options;
    task_p->m_queue_entry.submission_time = m_submission_time;
    if constexpr (Stats == stats_t::on)
      {
	task_p->m_queue_entry.stats_time = m_inner.time;
      }

    m_inner.task = nullptr;
    return task_p;
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::wrapped_task::~wrapped_task (void)
  {
    assert (m_inner.task == nullptr);
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::wrapped_task::wrapped_task (wrapped_task &&other)
    : m_options (other.m_options)
    , m_submission_time (other.m_submission_time)
  {
    m_inner.task = other.m_inner.task;
    other.m_inner.task = nullptr;

    if constexpr (Stats == stats_t::on)
      {
	m_inner.time = other.m_inner.time;
      }
  }

  template <stats_t Stats>
  task_admission
  worker_pool_impl<Stats>::wrapped_task::get_admission (void) const
  {
    return m_options.admission;
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::wrapped_task::is_lock_owner (void) const
  {
    return m_inner.task->is_lock_owner ();
  }

  template <stats_t Stats>
  cubperf::time_point &
  worker_pool_impl<Stats>::wrapped_task::get_time (void)
  {
    static_assert (Stats == stats_t::on, "get_time() requires Stats == stats_t::on");

    return m_inner.time;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::wrapped_task::execute (context_type &thread_ref)
  {
    assert (m_inner.task != nullptr);

    m_inner.task->execute (thread_ref);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::wrapped_task::retire (void)
  {
    assert (m_inner.task != nullptr);

    m_inner.task->retire ();
    m_inner.task = nullptr;
  }

  //////////////////////////////////////////////////////////////////////////
  // worker_pool_impl<Stats>::task_queue
  //////////////////////////////////////////////////////////////////////////

  template <stats_t Stats>
  worker_pool_impl<Stats>::task_queue::task_queue (void)
    : m_head (nullptr)
    , m_tail (nullptr)
    , m_size (0)
  {
  }

  template <stats_t Stats>
  worker_pool_impl<Stats>::task_queue::~task_queue (void)
  {
    assert (empty ());
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::task_queue::empty (void) const
  {
    return m_head == nullptr;
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::task_queue::size (void) const
  {
    return m_size;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::task_queue::push_back (wrapped_task &&task_ref)
  {
    task_type *task_p = task_ref.move_to_queue_entry ();

    task_p->m_queue_entry.next = nullptr;
    if (m_tail == nullptr)
      {
	m_head = task_p;
      }
    else
      {
	m_tail->m_queue_entry.next = task_p;
      }
    m_tail = task_p;
    ++m_size;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::task_queue::push_front (wrapped_task &&task_ref)
  {
    task_type *task_p = task_ref.move_to_queue_entry ();

    task_p->m_queue_entry.next = m_head;
    m_head = task_p;
    if (m_tail == nullptr)
      {
	m_tail = task_p;
      }
    ++m_size;
  }

  template <stats_t Stats>
  typename worker_pool_impl<Stats>::wrapped_task
  worker_pool_impl<Stats>::task_queue::pop_front (void)
  {
    assert (!empty ());

    task_type *task_p = m_head;

    m_head = task_p->m_queue_entry.next;
    if (m_head == nullptr)
      {
	m_tail = nullptr;
      }
    --m_size;

    return wrapped_task (*task_p);
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::task_queue::append (task_queue &other)
  {
    if (other.empty ())
      {
	return;
      }

    if (m_tail == nullptr)
      {
	m_head = other.m_head;
      }
    else
      {
	m_tail->m_queue_entry.next = other.m_head;
      }
    m_tail = other.m_tail;
    m_size += other.m_size;

    other.m_head = nullptr;
    other.m_tail = nullptr;
    other.m_size = 0;
  }

  template <stats_t Stats>
  std::chrono::steady_clock::time_point
  worker_pool_impl<Stats>::task_queue::get_front_submission_time (void) const
  {
    assert (!empty ());

    return m_head->m_queue_entry.submission_time;
  }

  template <stats_t Stats>
  bool
  worker_pool_impl<Stats>::task_queue::has_lock_owner (void) const
  {
    for (const task_type *task_p = m_head; task_p != nullptr; task_p = task_p->m_queue_entry.next)
      {
	if (task_p->is_lock_owner ())
	  {
	    return true;
	  }
      }
    return false;
  }

  //////////////////////////////////////////////////////////////////////////
  // statistics
  //////////////////////////////////////////////////////////////////////////

  template <stats_t Stats>
  constexpr cubperf::stat_definition worker_pool_impl<Stats>::stats::make_def (id stat_id,
      cubperf::stat_definition::type stat_type, const char *first_name, const char *second_name)
  {
    return cubperf::stat_definition (static_cast<cubperf::stat_id> (stat_id), stat_type, first_name, second_name);
  }

  template <stats_t Stats>
  inline const cubperf::statset_definition worker_pool_impl<Stats>::stats::statdef =
  {
    make_def (id::start_thread, cubperf::stat_definition::COUNTER_AND_TIMER,
	      "Counter_start_thread", "Timer_start_thread"),
    make_def (id::create_context, cubperf::stat_definition::COUNTER_AND_TIMER,
	      "Counter_create_context", "Timer_create_context"),
    make_def (id::execute_task, cubperf::stat_definition::COUNTER_AND_TIMER,
	      "Counter_execute_task", "Timer_execute_task"),
    make_def (id::retire_task, cubperf::stat_definition::COUNTER_AND_TIMER,
	      "Counter_retire_task", "Timer_retire_task"),
    make_def (id::found_in_queue, cubperf::stat_definition::COUNTER_AND_TIMER,
	      "Counter_found_task_in_queue", "Timer_found_task_in_queue"),
    make_def (id::wakeup_with_task, cubperf::stat_definition::COUNTER_AND_TIMER,
	      "Counter_wakeup_with_task", "Timer_wakeup_with_task"),
    make_def (id::recycle_context, cubperf::stat_definition::COUNTER_AND_TIMER,
	      "Counter_recycle_context", "Timer_recycle_context"),
    make_def (id::retire_context, cubperf::stat_definition::COUNTER_AND_TIMER,
	      "Counter_retire_context", "Timer_retire_context")
  };

  template <stats_t Stats>
  typename worker_pool_impl<Stats>::stats_base
  worker_pool_impl<Stats>::stats::create (void)
  {
    stats_base base;

    if constexpr (Stats == stats_t::on)
      {
	base.statset = statdef.create_statset ();
	base.time = cubperf::clock::now ();
      }
    return base;
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::stats::destroy (stats_base &base)
  {
    if constexpr (Stats == stats_t::on)
      {
	delete base.statset;
	base.statset = nullptr;
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::stats::time_and_increment (stats_base &base, id stat_id)
  {
    if constexpr (Stats == stats_t::on)
      {
	base.statset->m_timept = base.time;
	statdef.time_and_increment (*base.statset, static_cast<cubperf::stat_id> (stat_id));
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::stats::time_and_increment (stats_base &base, id stat_id, cubperf::duration d)
  {
    if constexpr (Stats == stats_t::on)
      {
	base.statset->m_timept = base.time;
	statdef.time_and_increment (*base.statset, static_cast<cubperf::stat_id> (stat_id), d);
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::stats::accumulate (const stats_base &base, cubperf::stat_value *where)
  {
    if constexpr (Stats == stats_t::on)
      {
	statdef.add_stat_values_with_converted_timers<std::chrono::microseconds> (*base.statset, where);
      }
  }

  template <stats_t Stats>
  void
  worker_pool_impl<Stats>::stats::accumulate (const stats_base &base, stats_base &where)
  {
    if constexpr (Stats == stats_t::on)
      {
	statdef.add_stat_values (*base.statset, where.statset->m_values);
      }
  }

  template <stats_t Stats>
  std::size_t
  worker_pool_impl<Stats>::stats::get_count (void)
  {
    if constexpr (Stats == stats_t::on)
      {
	return statdef.get_value_count ();
      }
    else
      {
	return 0;
      }
  }

  template <stats_t Stats>
  const char *
  worker_pool_impl<Stats>::stats::get_name (std::size_t stat_index)
  {
    if constexpr (Stats == stats_t::on)
      {
	return statdef.get_value_name (stat_index);
      }
    else
      {
	return nullptr;
      }
  }

} // namespace cubthread

#endif // _THREAD_WORKER_POOL_IMPL_HPP_
