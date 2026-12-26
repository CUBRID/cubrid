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
 * px_callable_task.hpp
 */

#ifndef _PX_CALLABLE_TASK_HPP_
#define _PX_CALLABLE_TASK_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Wrong module
#endif // not SERVER_MODE and not SA_MODE

#include "alloc_error.hpp"
#include "fault_injection.h"
#include "px_worker_manager.hpp"
#include "system_parameter.h"
#include "thread_task.hpp"
#include "thread_entry.hpp"
#include <functional>
#include <new>

namespace parallel_query
{
  class callable_task : public cubthread::task<cubthread::entry>
  {
    public:
      using exec_func_type = std::function<void (cubthread::entry &)>;
      using retire_func_type = std::function<void (void)>;

      callable_task () = delete;

      // constructor with default retire (delete/do nothing)
      template <typename F>
      callable_task (worker_manager *worker_manager_p, const F &f, bool delete_on_retire = true);
      template <typename F>
      callable_task (worker_manager *worker_manager_p, F &&f, bool delete_on_retire = true);

      // constructor with custom retire
      template <typename FuncExec, typename FuncRetire>
      callable_task (worker_manager *worker_manager_p, const FuncExec &fe, const FuncRetire &fr);
      template <typename FuncExec, typename FuncRetire>
      callable_task (worker_manager *worker_manager_p, FuncExec &&fe, FuncRetire &&fr);

      // noexcept: a function that lets an exception out has not told its leader, which would wait forever or take a
      // part of the result for all of it. the function has to turn it into an error; if it does not, the server ends
      void execute (cubthread::entry &context) noexcept override;
      void retire () override;

    private:
      exec_func_type m_exec_f;
      retire_func_type m_retire_f;
      worker_manager *m_worker_manager_p;
  };

  template <typename F>
  callable_task::callable_task (worker_manager *worker_manager_p, const F &f, bool delete_on_retire)
    : m_exec_f (f)
    , m_worker_manager_p (worker_manager_p)
  {
    if (delete_on_retire)
      {
	m_retire_f = [this] { delete this; };
      }
    else
      {
	m_retire_f = [] {};  // do nothing
      }
  }

  template <typename F>
  callable_task::callable_task (worker_manager *worker_manager_p, F &&f, bool delete_on_retire)
    : m_exec_f (std::move (f))
    , m_worker_manager_p (worker_manager_p)
  {
    if (delete_on_retire)
      {
	m_retire_f = [this] { delete this; };
      }
    else
      {
	m_retire_f = [] {};  // do nothing
      }
  }

  template <typename FuncExec, typename FuncRetire>
  callable_task::callable_task (worker_manager *worker_manager_p, const FuncExec &fe, const FuncRetire &fr)
    : m_exec_f (fe)
    , m_retire_f (fr)
    , m_worker_manager_p (worker_manager_p)
  {
  }

  template <typename FuncExec, typename FuncRetire>
  callable_task::callable_task (worker_manager *worker_manager_p, FuncExec &&fe, FuncRetire &&fr)
    : m_exec_f (std::move (fe))
    , m_retire_f (std::move (fr))
    , m_worker_manager_p (worker_manager_p)
  {
  }

  // lets a test end a worker's work with the exception of a failed allocation
  inline void
  throw_bad_alloc_fi (cubthread::entry *thread_p, FI_TEST_CODE fi_code)
  {
    (void) fi_code;	// FI_TEST does not use it in a release build
    if (FI_TEST (thread_p, fi_code, 0) != NO_ERROR)
      {
	throw std::bad_alloc ();
      }
  }

  /*
   * push_worker_tasks () - run func (thread, &args[i]) on n of the reserved workers, one task for each i
   *
   *   return       : NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY when no task was pushed
   *   fi_code (in) : fault injection code that fails the allocation of the last task
   *
   * Every task is created before the first one is pushed, and a push needs no memory. So when an allocation fails, no
   * worker uses args yet and the caller has nothing to wait for. After NO_ERROR all n tasks run.
   */
  template <typename ARG>
  int
  push_worker_tasks (worker_manager *worker_manager_p, int n, void (*func) (cubthread::entry &, ARG *), ARG *args,
		     FI_TEST_CODE fi_code)
  {
    callable_task *tasks[PRM_MAX_PARALLELISM];
    int i;

    assert (n <= PRM_MAX_PARALLELISM);
    (void) fi_code;	// FI_TEST does not use it in a release build

    for (i = 0; i < n; i++)
      {
	ARG *arg = &args[i];

	tasks[i] = NULL;
	if (i < n - 1 || FI_TEST (NULL, fi_code, 0) == NO_ERROR)
	  {
	    // two pointers fit in std::function, which allocates nothing for them
	    tasks[i] = cubmem::new_nothrow<callable_task> (ARG_FILE_LINE, worker_manager_p,
		       [func, arg] (cubthread::entry &thread_ref)
	    {
	      func (thread_ref, arg);
	    });
	  }
	if (tasks[i] == NULL)
	  {
	    // not retire (): it takes a pushed task off the manager's count
	    while (--i >= 0)
	      {
		delete tasks[i];
	      }
	    return ER_OUT_OF_VIRTUAL_MEMORY;
	  }
      }

    for (i = 0; i < n; i++)
      {
	worker_manager_p->push_task (tasks[i]);
      }
    return NO_ERROR;
  }
} // namespace parallel_query

#endif // _PX_CALLABLE_TASK_HPP_
