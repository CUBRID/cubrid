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

#include <chrono>
#include <vector>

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

/* T3: the master logs an interrupted run at the error level only when the wait grows: ten lines for a failure that
 * lasts, and none after the wait reached 5 minutes. */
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

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
