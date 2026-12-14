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
 * test_oos_read_time_bound.cpp - pure unit tests for scan_bound_oos_read_time () (CBRD-28074).
 *
 * A parallel scan adds its longest worker's OOS read time to the leader's scan, whose time is only the leader's.
 * The bound keeps the OOS time a part of the scan's time and leaves the OOS page counts alone.
 */

#include "gtest/gtest.h"

#include "scan_manager.h"

namespace
{
  OOS_READ_STATS make_oos_reads (long sec, long usec, UINT64 fetches, UINT64 ioreads)
  {
    OOS_READ_STATS oos_reads = {};
    oos_reads.elapsed.tv_sec = sec;
    oos_reads.elapsed.tv_usec = usec;
    oos_reads.fetches = fetches;
    oos_reads.ioreads = ioreads;
    return oos_reads;
  }

  struct timeval make_timeval (long sec, long usec)
  {
    struct timeval tv = {};
    tv.tv_sec = sec;
    tv.tv_usec = usec;
    return tv;
  }
}

/* the repro of CBRD-28074: workers read OOS values for 471 ms while the leader stayed 236 ms in the scan */
TEST (OosReadTimeBound, LongerThanTheScanStopsAtTheScanTime)
{
  OOS_READ_STATS oos_reads = make_oos_reads (0, 471000, 90000, 18000);
  struct timeval elapsed_scan = make_timeval (0, 236000);

  scan_bound_oos_read_time (&oos_reads, &elapsed_scan);

  EXPECT_EQ (oos_reads.elapsed.tv_sec, 0);
  EXPECT_EQ (oos_reads.elapsed.tv_usec, 236000);
  EXPECT_EQ (TO_MSEC (oos_reads.elapsed), TO_MSEC (elapsed_scan));
  EXPECT_EQ (oos_reads.fetches, 90000U);
  EXPECT_EQ (oos_reads.ioreads, 18000U);
}

TEST (OosReadTimeBound, ShorterThanTheScanIsKept)
{
  OOS_READ_STATS oos_reads = make_oos_reads (0, 192000, 90000, 18000);
  struct timeval elapsed_scan = make_timeval (0, 210000);

  scan_bound_oos_read_time (&oos_reads, &elapsed_scan);

  EXPECT_EQ (oos_reads.elapsed.tv_sec, 0);
  EXPECT_EQ (oos_reads.elapsed.tv_usec, 192000);
  EXPECT_EQ (oos_reads.fetches, 90000U);
  EXPECT_EQ (oos_reads.ioreads, 18000U);
}

TEST (OosReadTimeBound, EqualToTheScanIsKept)
{
  OOS_READ_STATS oos_reads = make_oos_reads (2, 500, 7, 3);
  struct timeval elapsed_scan = make_timeval (2, 500);

  scan_bound_oos_read_time (&oos_reads, &elapsed_scan);

  EXPECT_EQ (oos_reads.elapsed.tv_sec, 2);
  EXPECT_EQ (oos_reads.elapsed.tv_usec, 500);
}

/* seconds compare first, microseconds only within the same second */
TEST (OosReadTimeBound, ComparesSecondsBeforeMicroseconds)
{
  OOS_READ_STATS same_second = make_oos_reads (1, 2, 1, 0);
  struct timeval elapsed_scan = make_timeval (1, 1);

  scan_bound_oos_read_time (&same_second, &elapsed_scan);

  EXPECT_EQ (same_second.elapsed.tv_sec, 1);
  EXPECT_EQ (same_second.elapsed.tv_usec, 1);

  OOS_READ_STATS fewer_seconds = make_oos_reads (0, 999999, 1, 0);
  elapsed_scan = make_timeval (1, 0);

  scan_bound_oos_read_time (&fewer_seconds, &elapsed_scan);

  EXPECT_EQ (fewer_seconds.elapsed.tv_sec, 0);
  EXPECT_EQ (fewer_seconds.elapsed.tv_usec, 999999);
}

/* a scan that never traced: nothing to bound */
TEST (OosReadTimeBound, ZeroStaysZero)
{
  OOS_READ_STATS oos_reads = {};
  struct timeval elapsed_scan = {};

  scan_bound_oos_read_time (&oos_reads, &elapsed_scan);

  EXPECT_EQ (oos_reads.elapsed.tv_sec, 0);
  EXPECT_EQ (oos_reads.elapsed.tv_usec, 0);
  EXPECT_EQ (oos_reads.fetches, 0U);
  EXPECT_EQ (oos_reads.ioreads, 0U);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
