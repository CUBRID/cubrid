/*
 *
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
 * px_worker_manager_global.cpp - module that manages parallel worker threads.
 */

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "px_worker_manager_global.hpp"
#include "memory_alloc.h"
#include "memory_context.h"
#include "system_parameter.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_query
{
#if defined (SERVER_MODE)
  /*
   * worker_entry_manager - the entry manager of the parallel-query pool: each task is a request bracket of its own
   *
   * A task's private memory comes from the worker's request context (memctx_request_begin ()), and goes when the task
   * is over (the pool calls on_recycle () after the task's execute () and retire ()), with the private heap if it
   * served the task -- as a request worker's goes at the end of each request.  Before, a worker's private heap was
   * never cleared: what a task left there stayed for the thread's life.  What a task hands to the leader or to
   * another task is malloc'd or made in a global heap window (private heap id 0), never the worker's private memory
   * (the audit of the pool's tasks: px_scan, the aptr jobs, the hash join's, the parallel GROUP BY's, sort, index
   * load, merge join), so nothing reads it after the task.  The pool's thread entries are its own while it runs; the
   * request pool's (the default entry manager) are not affected.
   */
  class worker_entry_manager : public cubthread::entry_manager
  {
    protected:
      void on_create (cubthread::entry &context) override
      {
	memctx_request_begin (&context);
      }

      void on_recycle (cubthread::entry &context) override
      {
	/* the task just run: its bracket ends, the next task's opens */
	db_clear_private_heap (&context, 0);
	memctx_request_begin (&context);
      }

      void on_retire (cubthread::entry &context) override
      {
	db_clear_private_heap (&context, 0);
      }
  };

  static worker_entry_manager worker_Entry_manager;
#endif /* SERVER_MODE */

  worker_manager_global::worker_manager_global()
    : m_worker_pool (nullptr),
      m_init_flag (),
      m_available (0),
      m_capacity (0)
  {
  }

  worker_manager_global::~worker_manager_global()
  {
    destroy();
  }

  REGISTER_WORKERPOOL (parallel_query, []()
  {
    return prm_get_integer_value (PRM_ID_MAX_PARALLEL_WORKERS);
  });

  void worker_manager_global::init()
  {
    std::call_once (m_init_flag, [this] ()
    {
      int max_parallel_workers = prm_get_integer_value (PRM_ID_MAX_PARALLEL_WORKERS);
      if (max_parallel_workers < 2)
	{
	  /* parallel execution requires at least 2 workers */
	  assert (m_worker_pool == nullptr);
	  return;
	}

      int pool_size = max_parallel_workers;

      assert (m_worker_pool == nullptr);

#if defined (SERVER_MODE)
      m_worker_pool = thread_create_worker_pool (pool_size, 1, "parallel-query", worker_Entry_manager);
#else /* SA_MODE: no pool threads */
      m_worker_pool = thread_create_worker_pool (pool_size, 1, "parallel-query", thread_get_entry_manager ());
#endif /* SA_MODE */
      if (m_worker_pool == nullptr)
	{
	  return;
	}

      m_capacity = max_parallel_workers;
      m_available = max_parallel_workers;
    });
  }

  void worker_manager_global::destroy()
  {
    if (m_worker_pool == nullptr)
      {
	/* init() was not called or failed */
	return;
      }

    /* all workers should be released before destroy */
    assert (m_available.load () == m_capacity);

    cubthread::get_manager()->destroy_worker_pool (m_worker_pool);
    m_worker_pool = nullptr;
  }

  int worker_manager_global::try_reserve_workers (const int num_workers)
  {
    assert (num_workers > 0);
    assert (num_workers <= PRM_MAX_PARALLELISM);

    /* safe-guard */
    if (num_workers <= 0)
      {
	return 0;
      }

    /* safe-guard */
    int requested = MIN (num_workers, PRM_MAX_PARALLELISM);

    /* minimum parallel degree:
     * - 2 for parallel execution (heap scan, hash join, sort)
     * - 1 for parallel subquery (main thread + 1 worker for uncorrelated subquery)
     */
    const int min_degree = (requested == 1) ? 1 : 2;

    int available = m_available.load ();

    while (true)
      {
	/* check if enough workers available */
	if (available < min_degree)
	  {
	    return 0;
	  }

	/* reserve as many as possible, up to requested */
	int reserved = (requested <= available) ? requested : available;

	if (m_available.compare_exchange_weak (available, available - reserved))
	  {
	    return reserved;
	  }

	/* CAS failed: available is updated with actual value, retry */
	std::this_thread::yield ();
      }
  }

  void worker_manager_global::release_workers (const int num_workers)
  {
    assert (num_workers > 0);
    assert (m_worker_pool != nullptr);
    assert (m_available.load () + num_workers <= m_capacity);

    /* safe-guard */
    if (num_workers <= 0)
      {
	return;
      }

    m_available.fetch_add (num_workers);
  }

  void worker_manager_global::push_task (cubthread::entry_task *task)
  {
    assert (task != nullptr);
    assert (m_worker_pool != nullptr);
    cubthread::get_manager()->push_task (m_worker_pool, task);
  }
}
