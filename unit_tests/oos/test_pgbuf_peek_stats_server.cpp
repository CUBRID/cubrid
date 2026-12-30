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
 * test_pgbuf_peek_stats_server.cpp - SERVER_MODE test of pgbuf_peek_stats NULL-queue initialization (CBRD-27267)
 */

#include "test_oos_server_common.hpp"

bool bridge_pgbuf_private_queues_are_null (void);

/* pgbuf_peek_stats() initializes lfcq_big_prv_num and lfcq_prv_num to 0 even when private queues are NULL
 * (num_private_chains=0). */
TEST (PgbufPeekStats, PeekStatsInitializesPrivateQueueCountsToZero)
{
  ASSERT_TRUE (bridge_pgbuf_private_queues_are_null ()) << "run with CUBRID_NUM_PRIVATE_CHAINS=0";

  const UINT64 sentinel = 0xdeadbeefcafebabeULL;
  UINT64 fixed = sentinel, dirty = sentinel, lru1 = sentinel, lru2 = sentinel, lru3 = sentinel;
  UINT64 victim_candidates = sentinel, avoid_dealloc = sentinel, avoid_victim = sentinel;
  UINT64 private_quota = sentinel, private_cnt = sentinel, waiter_high = sentinel, waiter_med = sentinel;
  UINT64 direct_assign = sentinel, lfcq_big_prv = sentinel, lfcq_prv = sentinel, lfcq_shr = sentinel;

  pgbuf_peek_stats (&fixed, &dirty, &lru1, &lru2, &lru3, &victim_candidates, &avoid_dealloc, &avoid_victim,
		    &private_quota, &private_cnt, &waiter_high, &waiter_med, &direct_assign, &lfcq_big_prv, &lfcq_prv,
		    &lfcq_shr);

  EXPECT_EQ (lfcq_big_prv, 0ULL);
  EXPECT_EQ (lfcq_prv, 0ULL);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerModeEnv ());
  return RUN_ALL_TESTS ();
}
