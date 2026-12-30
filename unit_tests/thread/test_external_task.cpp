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
 * test_external_task.cpp - inline css_push_external_task must preserve caller thread context (CBRD-29494)
 */

#define SERVER_MODE
#include "connection_defs.h"
#include "server_support.h"
#include "thread_entry.hpp"
#include "thread_entry_task.hpp"
#include "thread_manager.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <iostream>
#include <thread>

namespace test_thread
{
  class mock_external_task : public cubthread::entry_task
  {
    public:
      mock_external_task (bool &executed, bool &retired, cubthread::entry::status &seen_status,
			  CSS_CONN_ENTRY *&seen_conn, int &seen_lru, int new_tran_index)
	: m_executed (executed)
	, m_retired (retired)
	, m_seen_status (seen_status)
	, m_seen_conn (seen_conn)
	, m_seen_lru (seen_lru)
	, m_new_tran_index (new_tran_index)
      {
      }

      void execute (cubthread::entry &thread_ref) override
      {
	m_executed = true;
	m_seen_status = thread_ref.m_status;
	m_seen_conn = thread_ref.conn_entry;
	m_seen_lru = thread_ref.private_lru_index;
	pthread_mutex_unlock (&thread_ref.tran_index_lock);
	thread_ref.tran_index = m_new_tran_index;
      }

      void retire () override
      {
	m_retired = true;
	cubthread::entry_task::retire ();
      }

    private:
      bool &m_executed;
      bool &m_retired;
      cubthread::entry::status &m_seen_status;
      CSS_CONN_ENTRY *&m_seen_conn;
      int &m_seen_lru;
      int m_new_tran_index;
  };

  static struct timespec
  deadline_after_ms (long msec)
  {
    auto deadline = std::chrono::system_clock::now () + std::chrono::milliseconds (msec);
    auto secs = std::chrono::floor<std::chrono::seconds> (deadline);
    auto nsecs = std::chrono::duration_cast<std::chrono::nanoseconds> (deadline - secs);

    struct timespec to;
    to.tv_sec = static_cast<time_t> (secs.time_since_epoch ().count ());
    to.tv_nsec = static_cast<long> (nsecs.count ());
    return to;
  }

  static int
  test_dwb_suspend_after_inline_task (cubthread::entry *main_entry)
  {
    // 1. Timeout path (mirrors dwb_wait_for_block_completion timing out after 20 ms)
    struct timespec to = deadline_after_ms (10);
    thread_lock_entry (main_entry);
    int r = thread_suspend_timeout_wakeup_and_unlock_entry (main_entry, &to, THREAD_DWB_QUEUE_SUSPENDED);
    if (r != ER_CSS_PTHREAD_COND_TIMEDOUT)
      {
	std::cout << "  FAIL: timeout suspend returned " << r << " (expected " << ER_CSS_PTHREAD_COND_TIMEDOUT << ")"
		  << std::endl;
	return 1;
      }
    if (main_entry->m_status != cubthread::entry::status::TS_RUN)
      {
	std::cout << "  FAIL: status after timeout suspend is " << thread_status_to_string (main_entry->m_status)
		  << " (expected RUN)" << std::endl;
	return 1;
      }

    // 2. Woken path (mirrors dwb_signal_waiting_thread waking main thread with THREAD_DWB_QUEUE_RESUMED)
    std::atomic<bool> woken (false);
    std::thread waker ([&] ()
    {
      for (int i = 0; i < 5000 && !woken; i++)
	{
	  thread_lock_entry (main_entry);
	  if (main_entry->m_status == cubthread::entry::status::TS_WAIT)
	    {
	      thread_wakeup_already_had_mutex (main_entry, THREAD_DWB_QUEUE_RESUMED);
	      woken = true;
	    }
	  thread_unlock_entry (main_entry);
	  if (!woken)
	    {
	      std::this_thread::sleep_for (std::chrono::milliseconds (1));
	    }
	}
    });

    to = deadline_after_ms (5000);
    thread_lock_entry (main_entry);
    r = thread_suspend_timeout_wakeup_and_unlock_entry (main_entry, &to, THREAD_DWB_QUEUE_SUSPENDED);
    waker.join ();

    if (!woken || r != NO_ERROR || main_entry->resume_status != THREAD_DWB_QUEUE_RESUMED)
      {
	std::cout << "  FAIL: woken suspend woken=" << woken << " r=" << r
		  << " resume_status=" << main_entry->resume_status << std::endl;
	return 1;
      }
    if (main_entry->m_status != cubthread::entry::status::TS_RUN)
      {
	std::cout << "  FAIL: status after woken suspend is " << thread_status_to_string (main_entry->m_status)
		  << " (expected RUN)" << std::endl;
	return 1;
      }
    return 0;
  }

  // Mirrors log_abort_all_active_transaction() during xboot_shutdown_server() after css_init() destroyed
  // css_Server_request_worker_pool: css_push_external_task() runs inline on Main_entry_p, and log_final() later
  // waits on DWB via thread_suspend_timeout_wakeup_and_unlock_entry(..., THREAD_DWB_QUEUE_SUSPENDED).
  static int
  test_main_thread_preserves_state_and_suspends (cubthread::entry *main_entry)
  {
    bool executed = false;
    bool retired = false;
    cubthread::entry::status seen_status = cubthread::entry::status::TS_DEAD;
    CSS_CONN_ENTRY *seen_conn = reinterpret_cast<CSS_CONN_ENTRY *> (1);
    int seen_lru = 99;

    css_push_external_task (NULL, new mock_external_task (executed, retired, seen_status, seen_conn, seen_lru, 3));

    // Exercise DWB-style suspension immediately; before the fix m_status was TS_FREE and debug builds asserted.
    if (test_dwb_suspend_after_inline_task (main_entry) != 0)
      {
	return 1;
      }

    if (!executed || !retired)
      {
	std::cout << "  FAIL: inline task executed=" << executed << " retired=" << retired << std::endl;
	return 1;
      }
    if (seen_status != cubthread::entry::status::TS_RUN || seen_conn != NULL || seen_lru != -1)
      {
	std::cout << "  FAIL: task saw status=" << thread_status_to_string (seen_status)
		  << " conn=" << seen_conn << " lru=" << seen_lru << std::endl;
	return 1;
      }
    if (main_entry->m_status != cubthread::entry::status::TS_RUN || main_entry->tran_index != 0
	|| main_entry->conn_entry != NULL || main_entry->private_lru_index != -1)
      {
	std::cout << "  FAIL: caller state corrupted: status=" << thread_status_to_string (main_entry->m_status)
		  << " tran_index=" << main_entry->tran_index << " conn=" << main_entry->conn_entry
		  << " lru=" << main_entry->private_lru_index << std::endl;
	return 1;
      }

    return 0;
  }

  static int
  test_preserves_check_status_and_caller_fields (cubthread::entry *main_entry)
  {
    CSS_CONN_ENTRY caller_conn {};
    CSS_CONN_ENTRY task_conn {};
    task_conn.session_p = NULL;

    main_entry->m_status = cubthread::entry::status::TS_CHECK;
    main_entry->tran_index = 7;
    main_entry->private_lru_index = 2;
    main_entry->conn_entry = &caller_conn;

    bool executed = false;
    bool retired = false;
    cubthread::entry::status seen_status = cubthread::entry::status::TS_DEAD;
    CSS_CONN_ENTRY *seen_conn = NULL;
    int seen_lru = 99;

    css_push_external_task (&task_conn,
			    new mock_external_task (executed, retired, seen_status, seen_conn, seen_lru, 9));

    int failed = 0;
    if (!executed || !retired)
      {
	std::cout << "  FAIL: TS_CHECK case executed=" << executed << " retired=" << retired << std::endl;
	failed = 1;
      }
    if (seen_status != cubthread::entry::status::TS_CHECK || seen_conn != &task_conn || seen_lru != -1)
      {
	std::cout << "  FAIL: TS_CHECK task saw status=" << thread_status_to_string (seen_status)
		  << " conn=" << seen_conn << " lru=" << seen_lru << std::endl;
	failed = 1;
      }
    if (main_entry->m_status != cubthread::entry::status::TS_CHECK || main_entry->tran_index != 7
	|| main_entry->private_lru_index != 2 || main_entry->conn_entry != &caller_conn)
      {
	std::cout << "  FAIL: TS_CHECK caller state not restored: status="
		  << thread_status_to_string (main_entry->m_status) << " tran_index=" << main_entry->tran_index
		  << " lru=" << main_entry->private_lru_index << " conn=" << main_entry->conn_entry << std::endl;
	failed = 1;
      }

    // Restore clean defaults for subsequent tests
    main_entry->m_status = cubthread::entry::status::TS_RUN;
    main_entry->tran_index = 0;
    main_entry->private_lru_index = -1;
    main_entry->conn_entry = NULL;
    return failed;
  }

  static int
  test_consecutive_inline_tasks (cubthread::entry *main_entry)
  {
    for (int i = 0; i < 2; i++)
      {
	bool executed = false;
	bool retired = false;
	cubthread::entry::status seen_status = cubthread::entry::status::TS_DEAD;
	CSS_CONN_ENTRY *seen_conn = reinterpret_cast<CSS_CONN_ENTRY *> (1);
	int seen_lru = 99;

	css_push_external_task (NULL,
				new mock_external_task (executed, retired, seen_status, seen_conn, seen_lru, i + 4));

	if (!executed || !retired || seen_status != cubthread::entry::status::TS_RUN
	    || main_entry->m_status != cubthread::entry::status::TS_RUN || main_entry->tran_index != 0)
	  {
	    std::cout << "  FAIL: consecutive call #" << i << " status="
		      << thread_status_to_string (main_entry->m_status) << " tran_index=" << main_entry->tran_index
		      << std::endl;
	    return 1;
	  }
      }
    return 0;
  }

  static int
  test_promotes_free_caller_while_running (cubthread::entry *main_entry)
  {
    main_entry->m_status = cubthread::entry::status::TS_FREE;

    bool executed = false;
    bool retired = false;
    cubthread::entry::status seen_status = cubthread::entry::status::TS_DEAD;
    CSS_CONN_ENTRY *seen_conn = reinterpret_cast<CSS_CONN_ENTRY *> (1);
    int seen_lru = 99;

    css_push_external_task (NULL, new mock_external_task (executed, retired, seen_status, seen_conn, seen_lru, 5));

    int failed = 0;
    if (!executed || !retired || seen_status != cubthread::entry::status::TS_RUN)
      {
	std::cout << "  FAIL: TS_FREE caller task saw status=" << thread_status_to_string (seen_status)
		  << " executed=" << executed << " retired=" << retired << std::endl;
	failed = 1;
      }
    if (main_entry->m_status != cubthread::entry::status::TS_FREE || main_entry->tran_index != 0)
      {
	std::cout << "  FAIL: TS_FREE caller state not restored: status="
		  << thread_status_to_string (main_entry->m_status) << " tran_index=" << main_entry->tran_index
		  << std::endl;
	failed = 1;
      }

    main_entry->m_status = cubthread::entry::status::TS_RUN;
    return failed;
  }

  static int
  test_external_task (void)
  {
    cubthread::entry *main_entry = NULL;
    cubthread::initialize (main_entry);
    if (main_entry == NULL)
      {
	std::cout << "  FAIL: cubthread::initialize returned NULL" << std::endl;
	return 1;
      }

    int failures = 0;
    failures += test_main_thread_preserves_state_and_suspends (main_entry);
    failures += test_preserves_check_status_and_caller_fields (main_entry);
    failures += test_consecutive_inline_tasks (main_entry);
    failures += test_promotes_free_caller_while_running (main_entry);

    cubthread::finalize ();
    return failures == 0 ? 0 : 1;
  }
} // namespace test_thread

int
main (int, char **)
{
  return test_thread::test_external_task ();
}
