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
 * test_sleep.cpp - a request or a stop that comes right before a looper puts its waiter to sleep must not be lost
 *                  (CBRD-29299)
 */

#include "thread_looper.hpp"
#include "thread_waiter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace test_thread
{
  using clock = std::chrono::steady_clock;

  static double
  ms_since (clock::time_point start)
  {
    return std::chrono::duration<double, std::milli> (clock::now () - start).count ();
  }

  // the period function runs right before the sleep: what it does there falls into the window where a wakeup is dropped
  static int
  test_request_before_sleep ()
  {
    cubthread::waiter waiter;
    std::atomic_bool request { false };
    cubthread::looper looper ([&] (bool &is_timed, cubthread::delta_time &period)
    {
      is_timed = true;
      period = std::chrono::seconds (3);
      request = true;
      waiter.wakeup ();
    }, [&] { return request.load (); });

    clock::time_point start = clock::now ();
    looper.put_to_sleep (waiter);
    double ms = ms_since (start);
    std::cout << "  request before the sleep: slept " << ms << " ms" << std::endl;
    return (ms < 1000 && looper.was_woken_up ()) ? 0 : 1;
  }

  // without a request the sleep lasts its period, and a wakeup during the sleep still ends it
  static int
  test_sleep_and_wakeup ()
  {
    cubthread::waiter waiter;
    std::atomic_bool request { false };
    std::chrono::milliseconds wait (100);
    cubthread::looper looper ([&] (bool &is_timed, cubthread::delta_time &period)
    {
      is_timed = true;
      period = wait;
    }, [&] { return request.load (); });

    clock::time_point start = clock::now ();
    looper.put_to_sleep (waiter);
    double timed = ms_since (start);
    bool woken_by_timeout = looper.was_woken_up ();

    wait = std::chrono::milliseconds (10000);
    std::thread other ([&]
    {
      std::this_thread::sleep_for (std::chrono::milliseconds (100));
      request = true;
      waiter.wakeup ();
    });
    start = clock::now ();
    looper.put_to_sleep (waiter);
    double woken = ms_since (start);
    other.join ();
    std::cout << "  no request: slept " << timed << " ms; wakeup during the sleep: " << woken << " ms" << std::endl;
    return (timed >= 90 && !woken_by_timeout && woken < 5000 && looper.was_woken_up ()) ? 0 : 1;
  }

  // daemon::stop_execution () stops the looper, wakes the waiter and joins: a dropped wakeup would hang the join
  static int
  test_stop_before_infinite_sleep ()
  {
    cubthread::waiter waiter;
    cubthread::looper *self = nullptr;
    cubthread::looper looper ([&] (bool &is_timed, cubthread::delta_time &period)
    {
      is_timed = false;
      (void) self->stop ();
      waiter.wakeup ();
    });
    std::atomic_bool done { false };

    self = &looper;
    std::thread daemon ([&] { looper.put_to_sleep (waiter); done = true; });
    for (int i = 0; i < 500 && !done; i++)
      {
	std::this_thread::sleep_for (std::chrono::milliseconds (10));
      }
    std::cout << "  stop before an infinite sleep: " << (done ? "ended" : "still sleeping after 5 s") << std::endl;
    if (!done)
      {
	std::exit (1);	// the thread sleeps for good; cannot join it
      }
    daemon.join ();
    return 0;
  }

  // one request at a time, each made at a different moment of the daemon's cycle, with nobody else to wake it
  static int
  test_handover ()
  {
    const int count = 200000;
    cubthread::waiter waiter;
    std::atomic_bool request { false };
    std::atomic<int> served { 0 };
    std::atomic_bool stop { false };
    double longest = 0;

    std::thread daemon ([&]
    {
      cubthread::looper looper ([&] (bool &is_timed, cubthread::delta_time &period)
      {
	is_timed = true;
	period = request ? std::chrono::milliseconds (0) : std::chrono::milliseconds (1000);
      }, [&] { return request.load (); });

      while (!stop)
	{
	  if (request.exchange (false))
	    {
	      served++;
	    }
	  looper.put_to_sleep (waiter);
	}
    });
    for (int i = 1; i <= count; i++)
      {
	clock::time_point start = clock::now ();
	request = true;
	waiter.wakeup ();
	while (served < i)
	  {
	    std::this_thread::yield ();
	  }
	longest = std::max (longest, ms_since (start));
	for (volatile int spin = i % 200; spin > 0; spin = spin - 1)
	  {
	    ;
	  }
      }
    stop = true;
    request = true;
    waiter.wakeup ();
    daemon.join ();
    std::cout << "  " << count << " requests: the longest took " << longest << " ms" << std::endl;
    return longest < 900 ? 0 : 1;
  }
}

int
main (int, char **)
{
  int failures = 0;

  failures += test_thread::test_request_before_sleep ();
  failures += test_thread::test_sleep_and_wakeup ();
  failures += test_thread::test_handover ();
  failures += test_thread::test_stop_before_infinite_sleep ();
  std::cout << (failures == 0 ? "  PASS" : "  FAIL") << std::endl;
  return failures == 0 ? 0 : 1;
}
