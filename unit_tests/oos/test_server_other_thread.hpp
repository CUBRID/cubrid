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
 * test_server_other_thread.hpp - run a function of a SERVER_MODE test on a thread entry of its own
 */

#ifndef _TEST_SERVER_OTHER_THREAD_HPP_
#define _TEST_SERVER_OTHER_THREAD_HPP_

#include <functional>
#include <future>
#include <memory>

#include "error_manager.h"
#include "log_impl.h"
#include "scope_exit.hpp"
#include "thread_entry_task.hpp"
#include "thread_manager.hpp"

/* Runs functions on the thread entry of a dedicated one-worker pool, one at a time. */
class other_thread
{
  public:
    explicit other_thread (const char *name)
    {
      m_pool = thread_create_worker_pool (1, 1, name, thread_get_entry_manager ());
    }

    ~other_thread ()
    {
      thread_get_manager ()->destroy_worker_pool (m_pool);
    }

    other_thread (const other_thread &) = delete;
    other_thread &operator= (const other_thread &) = delete;

    bool is_ready () const
    {
      return m_pool != NULL;
    }

    /* starts func and returns at once; the future is ready when func has returned */
    std::future<void> start (const std::function<void (THREAD_ENTRY &)> &func)
    {
      std::shared_ptr<std::promise<void>> done = std::make_shared<std::promise<void>> ();
      std::future<void> done_future = done->get_future ();

      auto exec = [func, done] (cubthread::entry &context)
      {
	/* a pool worker has no transaction of its own; act in the system transaction */
	const int save_tran_index = context.tran_index;
	context.tran_index = LOG_SYSTEM_TRAN_INDEX;
	/* restore the worker and release the caller on any exit from func */
	scope_exit finish ([&context, &done, save_tran_index] ()
	{
	  er_clear ();
	  context.tran_index = save_tran_index;
	  done->set_value ();
	});
	func (context);
      };
      thread_get_manager ()->push_task (m_pool, new cubthread::entry_callable_task (std::move (exec)));
      return done_future;
    }

    /* runs func and waits for it */
    void run (const std::function<void (THREAD_ENTRY &)> &func)
    {
      start (func).wait ();
    }

  private:
    worker_pool_type<> *m_pool = NULL;
};

#endif /* _TEST_SERVER_OTHER_THREAD_HPP_ */
