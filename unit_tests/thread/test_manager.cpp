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
 * test_manager.cpp - implementation for thread manager tests
 */

#include "test_manager.hpp"

#include "test_output.hpp"

// testing server mode
#define SERVER_MODE
#include "thread_entry_task.hpp"
#include "thread_task.hpp"
#include "thread_looper.hpp"
#include "thread_manager.hpp"

#include "lock_free.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <sstream>

namespace test_thread
{
  REGISTER_DAEMON (dummy);
  REGISTER_WORKERPOOL (dummy, []()
  {
    return 1;
  });

  static std::atomic<int> Dummy_exec_count { 0 };

  class dummy_exec : public cubthread::entry_task
  {
      void execute (cubthread::entry &context)
      {
	++Dummy_exec_count;

	std::stringstream ss;
	ss << "entry_p: " << &context << std::endl;
	test_common::sync_cout (ss.str ());
      }

      void retire ()
      {
	cubthread::entry_task::retire ();
	test_common::sync_cout ("dummy_retire\n");
      }
  };

  // thread_create_worker_pool () and entry_task use the global manager, so set up the global one as the server boot
  // does (boot_sr.c); REGISTER_DAEMON / REGISTER_WORKERPOOL above make room for this test's daemon and pool
  int
  prepare (void)
  {
    cubthread::entry *main_entry = NULL;

    cubthread::initialize (main_entry);
    return cubthread::initialize_thread_entries ();
  }

  // same order as the server shutdown (boot_server_all_finalize, then cubthread::finalize)
  void
  end (void)
  {
    cubthread::return_lock_free_transaction_entries ();
    lf_destroy_transaction_systems ();
    cubthread::finalize ();
  }

  int
  run (void)
  {
    cubthread::manager *thread_mgr = cubthread::get_manager ();

    auto *dummy_pool = thread_create_worker_pool (1, 1, nullptr, thread_mgr->get_entry_manager ());
    if (dummy_pool == nullptr)
      {
	std::cout << "  test_manager failed: thread_create_worker_pool () returned NULL" << std::endl;
	return 1;
      }
    thread_mgr->destroy_worker_pool (dummy_pool);

    auto *daemon = thread_mgr->create_daemon (cubthread::looper (), new dummy_exec ());
    if (daemon == nullptr)
      {
	std::cout << "  test_manager failed: create_daemon () returned NULL" << std::endl;
	return 1;
      }

    // wait for the daemon to execute its task; a loaded host can take a while to schedule it
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (30);
    while (Dummy_exec_count.load () == 0 && std::chrono::steady_clock::now () < deadline)
      {
	std::this_thread::sleep_for (std::chrono::milliseconds (10));
      }

    thread_mgr->destroy_daemon (daemon);

    if (Dummy_exec_count.load () == 0)
      {
	std::cout << "  test_manager failed: the daemon never executed its task" << std::endl;
	return 1;
      }

    std::cout << "  test_manager successful" << std::endl;
    return 0;
  }

  int
  test_manager (void)
  {
    int error_code = prepare ();
    if (error_code != NO_ERROR)
      {
	std::cout << "  test_manager failed: initialize_thread_entries () = " << error_code << std::endl;
	return error_code;
      }
    error_code = run ();
    end ();

    return error_code;
  }
} // namespace test_thread
