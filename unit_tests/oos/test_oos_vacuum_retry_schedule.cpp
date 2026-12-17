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
 * test_oos_vacuum_retry_schedule.cpp - pure unit tests for vacuum_retry_schedule (CBRD-28276).
 *
 * A failed OOS lookup or reclaim, like an allocation failure, interrupts the run of a log block, and the vacuum
 * master runs the block again later. Each interrupted run in a row doubles the block's wait, from 1 second up to
 * 5 minutes, and each block keeps its own wait. The clock is passed in, so these cases do not sleep.
 */

#include "gtest/gtest.h"

#include "vacuum_retry_schedule.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <new>
#include <vector>

namespace
{
  /* The next this many allocations of operator new fail, as in a server whose cub_alloc returns NULL. */
  std::atomic<int> failing_allocations { 0 };
  std::atomic<int> allocations { 0 };
}

void *
operator new (std::size_t size)
{
  allocations++;
  if (failing_allocations > 0)
    {
      failing_allocations--;
      throw std::bad_alloc ();
    }
  void *ptr = std::malloc (size != 0 ? size : 1);
  if (ptr == nullptr)
    {
      throw std::bad_alloc ();
    }
  return ptr;
}

/* The nothrow forms are replaced too, so that every operator delete frees memory from std::malloc (AddressSanitizer
 * checks it). The deletes are not inlined: inlined into std::map, GCC 11 and later report free () on memory from
 * operator new (-Werror=mismatched-new-delete in a release build). GCC 8 refuses noinline here (-Werror=attributes)
 * and has no such warning. */
#if defined (__GNUC__) && __GNUC__ >= 11
#define TEST_DELETE_NOT_INLINED __attribute__ ((noinline))
#else
#define TEST_DELETE_NOT_INLINED
#endif

void *
operator new (std::size_t size, const std::nothrow_t &) noexcept
{
  return std::malloc (size != 0 ? size : 1);
}

TEST_DELETE_NOT_INLINED void
operator delete (void *ptr) noexcept
{
  std::free (ptr);
}

TEST_DELETE_NOT_INLINED void
operator delete (void *ptr, std::size_t) noexcept
{
  std::free (ptr);
}

void
operator delete (void *ptr, const std::nothrow_t &) noexcept
{
  std::free (ptr);
}

namespace
{
  using schedule = vacuum_retry_schedule;
  using std::chrono::milliseconds;
  using std::chrono::seconds;

  const schedule::blockid_type BLOCK = 90;
  const schedule::blockid_type LATER_BLOCK = 91;

  /* The block is interrupted at once each time it runs; returns the wait after each run. */
  std::vector<milliseconds>
  run_and_fail (schedule &retries, schedule::blockid_type blockid, int runs, schedule::clock::time_point &now)
  {
    std::vector<milliseconds> waits;
    for (int i = 0; i < runs; i++)
      {
	retries.on_started (blockid);
	const schedule::interruption run = retries.on_interrupted (blockid, now);
	waits.push_back (run.wait);
	now += run.wait;
      }
    return waits;
  }

  /* on_interrupted while every allocation fails; counts the allocations it tried. */
  schedule::interruption
  interrupted_without_memory (schedule &retries, schedule::blockid_type blockid, schedule::clock::time_point now,
			      int &tried)
  {
    const int before = allocations;
    failing_allocations = 1000;
    const schedule::interruption run = retries.on_interrupted (blockid, now);
    failing_allocations = 0;
    tried = allocations - before;
    return run;
  }

  /* The runs, counted from 1, of a failure that lasts runs times that ask for an error line. */
  std::vector<int>
  runs_logged_as_error (schedule &retries, schedule::blockid_type blockid, int runs, schedule::clock::time_point &now)
  {
    std::vector<int> logged;
    for (int i = 0; i < runs; i++)
      {
	retries.on_started (blockid);
	const schedule::interruption run = retries.on_interrupted (blockid, now);
	if (run.log_as_error)
	  {
	    logged.push_back (run.runs);
	  }
	now += run.wait;
      }
    return logged;
  }
}

/* T1: the wait doubles from 1 second after each interrupted run in a row and stops growing at 5 minutes. */
TEST (OosVacuumRetrySchedule, WaitDoublesUpToFiveMinutes)
{
  schedule retries;
  schedule::clock::time_point now {};
  const std::vector<milliseconds> waits = run_and_fail (retries, BLOCK, 12, now);
  const std::vector<milliseconds> expected =
  {
    seconds (1), seconds (2), seconds (4), seconds (8), seconds (16), seconds (32), seconds (64), seconds (128),
    seconds (256), seconds (300), seconds (300), seconds (300)
  };
  EXPECT_EQ (waits, expected);
}

/* T1: in one hour of a failure that lasts, the block runs 20 times; one run a second would be 3600. */
TEST (OosVacuumRetrySchedule, LastingFailureRunsTwentyTimesAnHour)
{
  schedule retries;
  schedule::clock::time_point now {};
  const schedule::clock::time_point end = now + std::chrono::hours (1);
  int runs = 0;
  while (now < end)
    {
      ASSERT_TRUE (retries.is_due (BLOCK, now));
      retries.on_started (BLOCK);
      now += retries.on_interrupted (BLOCK, now).wait;
      runs++;
    }
  /* nine runs wait 1 + 2 + ... + 256 = 511 s in all, and then one run starts every 300 s: at 511 s, ..., 3511 s */
  EXPECT_EQ (runs, 20);
}

/* T1: the block does not run before its wait is over, nor while a run of it has not ended. */
TEST (OosVacuumRetrySchedule, BlockIsDueOnlyAfterItsWait)
{
  schedule retries;
  schedule::clock::time_point now {};
  EXPECT_TRUE (retries.is_due (BLOCK, now)) << "a block that never failed must run";
  EXPECT_EQ (retries.first_due (now), schedule::NULL_BLOCKID);

  retries.on_started (BLOCK);
  const schedule::interruption run = retries.on_interrupted (BLOCK, now);
  ASSERT_EQ (run.wait, seconds (1));
  EXPECT_FALSE (retries.is_due (BLOCK, now + milliseconds (999)));
  EXPECT_EQ (retries.first_due (now + milliseconds (999)), schedule::NULL_BLOCKID);
  EXPECT_TRUE (retries.is_due (BLOCK, now + seconds (1)));
  EXPECT_EQ (retries.first_due (now + seconds (1)), BLOCK);

  retries.on_started (BLOCK);
  EXPECT_FALSE (retries.is_due (BLOCK, now + seconds (10))) << "a block whose run has not ended must not run again";
  EXPECT_EQ (retries.first_due (now + seconds (10)), schedule::NULL_BLOCKID);
}

/* T2: a block that is vacuumed after a failure is forgotten. A new failure of it waits 1 second again. */
TEST (OosVacuumRetrySchedule, VacuumedBlockStartsOverAtOneSecond)
{
  schedule retries;
  schedule::clock::time_point now {};
  (void) run_and_fail (retries, BLOCK, 3, now);

  retries.on_started (BLOCK);
  EXPECT_EQ (retries.on_vacuumed (BLOCK), 3) << "the interrupted runs before the one that vacuumed the block";
  EXPECT_TRUE (retries.empty ());
  EXPECT_EQ (retries.on_vacuumed (BLOCK), 0);

  const schedule::interruption run = retries.on_interrupted (BLOCK, now);
  EXPECT_EQ (run.runs, 1);
  EXPECT_EQ (run.wait, seconds (1));
  EXPECT_TRUE (run.wait_grew);
}

/* T2: each block has its own wait. A block that keeps failing does not delay a block that failed once. */
TEST (OosVacuumRetrySchedule, EachBlockHasItsOwnWait)
{
  schedule retries;
  schedule::clock::time_point now {};
  (void) run_and_fail (retries, BLOCK, 7, now);
  retries.on_started (BLOCK);
  ASSERT_EQ (retries.on_interrupted (BLOCK, now).wait, seconds (128));

  retries.on_started (LATER_BLOCK);
  ASSERT_EQ (retries.on_interrupted (LATER_BLOCK, now).wait, seconds (1));
  EXPECT_FALSE (retries.is_due (BLOCK, now + seconds (1)));
  EXPECT_TRUE (retries.is_due (LATER_BLOCK, now + seconds (1)));
  EXPECT_EQ (retries.first_due (now + seconds (1)), LATER_BLOCK);
  EXPECT_EQ (retries.first_due (now), schedule::NULL_BLOCKID);
  EXPECT_EQ (retries.first_due (now + seconds (128)), BLOCK) << "the earliest due block comes first";
}

/* T3: the wait grows on the first ten runs of a failure that lasts, and never after it reached 5 minutes. */
TEST (OosVacuumRetrySchedule, WaitGrowsTenTimes)
{
  schedule retries;
  schedule::clock::time_point now {};
  int grew = 0;
  for (int i = 0; i < 30; i++)
    {
      retries.on_started (BLOCK);
      const schedule::interruption run = retries.on_interrupted (BLOCK, now);
      EXPECT_EQ (run.runs, i + 1);
      EXPECT_EQ (run.wait_grew, i < 10) << "run " << run.runs;
      grew += run.wait_grew ? 1 : 0;
      now += run.wait;
    }
  EXPECT_EQ (grew, 10);
}

/* T3: an interrupted run asks for an error line when its wait grows (runs 1 to 10), and then on every 12th run at
 * 5 minutes counted from run 10, the first at 5 minutes: runs 22, 34, ..., about one line an hour. */
TEST (OosVacuumRetrySchedule, ErrorLineAgainOnEveryTwelfthRunAtFiveMinutes)
{
  schedule retries;
  schedule::clock::time_point now {};
  const std::vector<int> logged = runs_logged_as_error (retries, BLOCK, 46, now);
  const std::vector<int> expected = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 22, 34, 46 };
  EXPECT_EQ (logged, expected);
  EXPECT_EQ (schedule::MAX_WAIT * schedule::RUNS_AT_MAX_WAIT_PER_ERROR_LINE, std::chrono::hours (1));
}

/* A vacuumed block starts over: its next failure is logged on runs 1 to 10 and 22 again. */
TEST (OosVacuumRetrySchedule, VacuumedBlockStartsOverItsErrorLines)
{
  schedule retries;
  schedule::clock::time_point now {};
  (void) runs_logged_as_error (retries, BLOCK, 30, now);
  retries.on_started (BLOCK);
  EXPECT_EQ (retries.on_vacuumed (BLOCK), 30);

  const std::vector<int> logged = runs_logged_as_error (retries, BLOCK, 23, now);
  const std::vector<int> expected = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 22 };
  EXPECT_EQ (logged, expected);
}

/* Blocks that vacuum data no longer holds are forgotten, so the master never goes back to them. */
TEST (OosVacuumRetrySchedule, ForgetsBlocksBeforeTheFirstOfVacuumData)
{
  schedule retries;
  schedule::clock::time_point now {};
  retries.on_started (BLOCK);
  (void) retries.on_interrupted (BLOCK, now);
  retries.on_started (LATER_BLOCK);
  (void) retries.on_interrupted (LATER_BLOCK, now);

  retries.forget_before (LATER_BLOCK);
  EXPECT_EQ (retries.first_due (now + seconds (1)), LATER_BLOCK);
  retries.forget_before (LATER_BLOCK + 1);
  EXPECT_TRUE (retries.empty ());
}

/* A block that is interrupted again needs no memory to get its next wait. If it did and the memory ran out, the block
 * would stay marked running and never run again until a restart. */
TEST (OosVacuumRetrySchedule, BlockInterruptedAgainNeedsNoMemory)
{
  schedule retries;
  schedule::clock::time_point now {};
  retries.on_started (BLOCK);
  now += retries.on_interrupted (BLOCK, now).wait;
  ASSERT_TRUE (retries.is_due (BLOCK, now));

  retries.on_started (BLOCK);
  int tried = 0;
  const schedule::interruption run = interrupted_without_memory (retries, BLOCK, now, tried);
  EXPECT_EQ (tried, 0) << "on_interrupted allocated for a block that has a state";
  EXPECT_EQ (run.runs, 2);
  EXPECT_EQ (run.wait, seconds (2));
  EXPECT_FALSE (retries.is_due (BLOCK, now + milliseconds (1999)));
  EXPECT_TRUE (retries.is_due (BLOCK, now + seconds (2))) << "the block never runs again";
  EXPECT_EQ (retries.first_due (now + seconds (2)), BLOCK);
}

/* A block whose first interrupted run finds no memory for its state runs again 1 second later, as without a schedule,
 * and the earliest such block is the one the master goes back to. */
TEST (OosVacuumRetrySchedule, BlockWithoutMemoryForItsStateRunsAgainAfterOneSecond)
{
  schedule retries;
  schedule::clock::time_point now {};
  retries.on_started (LATER_BLOCK);
  int tried = 0;
  schedule::interruption run = interrupted_without_memory (retries, LATER_BLOCK, now, tried);
  EXPECT_GT (tried, 0);
  EXPECT_EQ (run.runs, 1);
  EXPECT_EQ (run.wait, seconds (1));
  EXPECT_TRUE (run.wait_grew);
  EXPECT_TRUE (run.log_as_error);
  retries.on_started (BLOCK);
  run = interrupted_without_memory (retries, BLOCK, now, tried);
  EXPECT_EQ (run.wait, seconds (1));

  EXPECT_FALSE (retries.empty ());
  EXPECT_FALSE (retries.is_due (BLOCK, now + milliseconds (999)));
  EXPECT_EQ (retries.first_due (now + milliseconds (999)), schedule::NULL_BLOCKID);
  EXPECT_TRUE (retries.is_due (BLOCK, now + seconds (1)));
  EXPECT_EQ (retries.first_due (now + seconds (1)), BLOCK);

  /* With memory back, the next interrupted run of the block gets a state. */
  retries.on_started (BLOCK);
  EXPECT_TRUE (retries.empty ());
  run = retries.on_interrupted (BLOCK, now + seconds (1));
  EXPECT_EQ (run.runs, 1);
  EXPECT_EQ (retries.on_vacuumed (BLOCK), 1);
  EXPECT_TRUE (retries.empty ());
}

/* A later block that finds no memory for its state does not push back the wait of the earliest such block. */
TEST (OosVacuumRetrySchedule, LaterBlockWithoutMemoryKeepsTheWaitOfTheEarliest)
{
  schedule retries;
  schedule::clock::time_point now {};
  int tried = 0;
  retries.on_started (BLOCK);
  (void) interrupted_without_memory (retries, BLOCK, now, tried);
  retries.on_started (LATER_BLOCK);
  (void) interrupted_without_memory (retries, LATER_BLOCK, now + milliseconds (900), tried);

  EXPECT_FALSE (retries.is_due (BLOCK, now + milliseconds (999)));
  EXPECT_TRUE (retries.is_due (BLOCK, now + seconds (1))) << "the later block pushed back the wait";
  EXPECT_EQ (retries.first_due (now + seconds (1)), BLOCK);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
