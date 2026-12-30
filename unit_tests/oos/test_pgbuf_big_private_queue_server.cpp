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
 * test_pgbuf_big_private_queue_server.cpp - SERVER_MODE tests of big_private_lrus_with_victims production,
 * quota-adjustment promotion, restricted consumption, and pgbuf_peek_stats NULL-queue initialization (CBRD-27267)
 */

#include "test_oos_server_common.hpp"

#include <vector>

#include "scope_exit.hpp"

bool bridge_pgbuf_private_queues_are_null (void);
int bridge_pgbuf_get_private_lru_count (void);
int bridge_pgbuf_lru_index_from_private (int private_id);
int bridge_pgbuf_find_idle_private_id (int max_private_id);
int bridge_pgbuf_set_thread_private_lru (THREAD_ENTRY *thread_p, int private_id);
void bridge_pgbuf_set_quota_adjusting (bool adjusting);
void bridge_pgbuf_drain_private_victim_queues (void);
void bridge_pgbuf_get_private_queue_sizes (int *big_size_out, int *prv_size_out);
void bridge_pgbuf_get_lru_info (int lru_idx, int *total_count_out, int *vict_cand_out, int *quota_out,
				bool *in_lfcq_out);
void bridge_pgbuf_configure_private_lru_quota (THREAD_ENTRY *thread_p, int lru_idx, int quota, int threshold_lru1,
    int threshold_lru2);
void bridge_pgbuf_trim_private_lru (THREAD_ENTRY *thread_p, int lru_idx, int target_count);
bool bridge_pgbuf_lfcq_add_lru_with_victims (int lru_idx);
bool bridge_pgbuf_lfcq_force_enqueue_ordinary_private (int lru_idx);
void bridge_pgbuf_lfcq_promote_big_private_lrus (void);
bool bridge_pgbuf_lfcq_get_victim_from_private_lru (THREAD_ENTRY *thread_p, bool restricted);
void bridge_pgbuf_collect_lru3_vpids (int lru_idx, VPID *vpids_out, int max_vpids, int *count_out);

namespace
{
  bool populate_clean_private_pages (const VFID &vfid, int private_id, int page_count)
  {
    const int lru_idx = bridge_pgbuf_lru_index_from_private (private_id);
    int prev_private = bridge_pgbuf_set_thread_private_lru (thread_p, private_id);
    scope_exit restore_private ([prev_private] ()
    {
      (void) bridge_pgbuf_set_thread_private_lru (thread_p, prev_private);
    });

    bridge_pgbuf_configure_private_lru_quota (thread_p, lru_idx, page_count + 500, page_count + 500, page_count + 500);

    for (int i = 0; i < page_count; i++)
      {
	PAGE_TYPE ptype = PAGE_OOS;
	VPID vpid;
	PAGE_PTR page = NULL;

	if (file_alloc (thread_p, &vfid, file_init_page_type, &ptype, &vpid, &page) != NO_ERROR || page == NULL)
	  {
	    return false;
	  }
	pgbuf_flush (thread_p, page, FREE);
      }
    return true;
  }

  class PrivateQueueTestGuard
  {
    public:
      PrivateQueueTestGuard ()
      {
	bridge_pgbuf_set_quota_adjusting (true);
	bridge_pgbuf_drain_private_victim_queues ();
	m_prev_private = thread_p->private_lru_index;
      }

      ~PrivateQueueTestGuard ()
      {
	bridge_pgbuf_drain_private_victim_queues ();
	(void) bridge_pgbuf_set_thread_private_lru (thread_p, m_prev_private);
	bridge_pgbuf_set_quota_adjusting (false);
      }

      PrivateQueueTestGuard (const PrivateQueueTestGuard &) = delete;
      PrivateQueueTestGuard &operator= (const PrivateQueueTestGuard &) = delete;

    private:
      int m_prev_private = -1;
  };
}

class PgbufBigPrivateQueue : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      ASSERT_FALSE (bridge_pgbuf_private_queues_are_null ())
	  << "private victim queues must be enabled for this suite";
      ASSERT_EQ (oos_create_file (thread_p, m_vfid), NO_ERROR);
    }

    VFID m_vfid;
};

/* Verification Item A: pgbuf_lfcq_add_lru_with_victims() routes qualifying big private lists directly into
 * big_private_lrus_with_victims, honors strict >100, >2*quota, and >1 victim candidate boundaries, and prevents
 * duplicate queue tokens via PGBUF_LRU_VICTIM_LFCQ_FLAG. */
TEST_F (PgbufBigPrivateQueue, AddRoutesBigPrivateDirectlyAndRespectsBoundaries)
{
  PrivateQueueTestGuard guard;

  const int max_prv = bridge_pgbuf_get_private_lru_count ();
  const int prv1 = bridge_pgbuf_find_idle_private_id (max_prv);
  ASSERT_GE (prv1, 0);
  const int prv2 = bridge_pgbuf_find_idle_private_id (prv1);
  ASSERT_GE (prv2, 0);

  const int lru1 = bridge_pgbuf_lru_index_from_private (prv1);
  const int lru2 = bridge_pgbuf_lru_index_from_private (prv2);

  /* Populate lru1 with 110 clean pages (kept in zone 1 initially) and lru2 with 100 clean pages. */
  ASSERT_TRUE (populate_clean_private_pages (m_vfid, prv1, 110));
  ASSERT_TRUE (populate_clean_private_pages (m_vfid, prv2, 100));

  int total1 = 0, vict1 = 0, quota1 = 0;
  bool in_lfcq1 = false;
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  ASSERT_GE (total1, 110);
  /* Ensure even total1 for exact count == 2 * quota boundary check. */
  if ((total1 % 2) != 0)
    {
      ASSERT_TRUE (populate_clean_private_pages (m_vfid, prv1, 1));
      bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
    }
  ASSERT_EQ (total1 % 2, 0);

  bridge_pgbuf_configure_private_lru_quota (thread_p, lru2, 0, 0, 0);
  bridge_pgbuf_trim_private_lru (thread_p, lru2, 100);
  int total2 = 0, vict2 = 0, quota2 = 0;
  bool in_lfcq2 = false;
  bridge_pgbuf_get_lru_info (lru2, &total2, &vict2, &quota2, &in_lfcq2);
  ASSERT_EQ (total2, 100);
  ASSERT_EQ (vict2, 100);

  /* Boundary 1: count_vict_cand == 1 (<= 1) must route to ordinary private queue, not big queue. */
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, 0, total1 - 1, 0);
  bridge_pgbuf_drain_private_victim_queues ();
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  ASSERT_EQ (vict1, 1);
  ASSERT_FALSE (in_lfcq1);

  int big_sz = -1, prv_sz = -1;
  EXPECT_TRUE (bridge_pgbuf_lfcq_add_lru_with_victims (lru1));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 0);
  EXPECT_EQ (prv_sz, 1);
  EXPECT_FALSE (bridge_pgbuf_lfcq_add_lru_with_victims (lru1));

  /* Boundary 2: count == 2 * quota (not strictly > 2 * quota) must route to ordinary private queue. */
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, total1 / 2, 0, 0);
  bridge_pgbuf_drain_private_victim_queues ();
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  ASSERT_EQ (total1, 2 * quota1);
  ASSERT_GT (vict1, 1);

  EXPECT_TRUE (bridge_pgbuf_lfcq_add_lru_with_victims (lru1));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 0);
  EXPECT_EQ (prv_sz, 1);

  /* Boundary 3: count == 100 (not strictly > 100) must route to ordinary private queue. */
  bridge_pgbuf_drain_private_victim_queues ();
  EXPECT_TRUE (bridge_pgbuf_lfcq_add_lru_with_victims (lru2));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 0);
  EXPECT_EQ (prv_sz, 1);

  /* Positive: total1 > 100, total1 > 2 * quota, vict1 > 1 -> routes directly to big queue; duplicate blocked. */
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, (total1 / 2) - 1, 0, 0);
  bridge_pgbuf_drain_private_victim_queues ();
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  ASSERT_GT (total1, 100);
  ASSERT_GT (total1, 2 * quota1);
  ASSERT_GT (vict1, 1);

  EXPECT_TRUE (bridge_pgbuf_lfcq_add_lru_with_victims (lru1));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 1);
  EXPECT_EQ (prv_sz, 0);
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  EXPECT_TRUE (in_lfcq1);

  EXPECT_FALSE (bridge_pgbuf_lfcq_add_lru_with_victims (lru1));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 1);
  EXPECT_EQ (prv_sz, 0);
}

/* Verification Item B: pgbuf_adjust_quotas() reclassification promotes ordinary-queued lists once they become big,
 * restricted=true consumes and re-queues big lists without unrestricted traffic, preserves token/flag when victim
 * selection fails (all zone-3 pages fixed), demotes back to ordinary queue when no longer big, and clears stale
 * entries when under quota. */
TEST_F (PgbufBigPrivateQueue, PromoteOnQuotaAdjustAndRestrictedConsumeRequeueDemoteAndFail)
{
  PrivateQueueTestGuard guard;

  const int max_prv = bridge_pgbuf_get_private_lru_count ();
  const int prv1 = bridge_pgbuf_find_idle_private_id (max_prv);
  ASSERT_GE (prv1, 0);
  const int lru1 = bridge_pgbuf_lru_index_from_private (prv1);

  ASSERT_TRUE (populate_clean_private_pages (m_vfid, prv1, 110));

  int total1 = 0, vict1 = 0, quota1 = 0;
  bool in_lfcq1 = false;
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  ASSERT_GE (total1, 110);

  /* Place 4 pages in zone 3 with quota = total1 - 10 (over quota, not > 2*quota) -> ordinary private queue. */
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, total1 - 10, total1 - 4, 0);
  bridge_pgbuf_drain_private_victim_queues ();
  EXPECT_TRUE (bridge_pgbuf_lfcq_add_lru_with_victims (lru1));

  int big_sz = -1, prv_sz = -1;
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 0);
  EXPECT_EQ (prv_sz, 1);

  /* Lower quota to 0 while flag is already set; add() is a no-op, promote() moves it to big queue. */
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, 0, total1 - 4, 0);
  EXPECT_FALSE (bridge_pgbuf_lfcq_add_lru_with_victims (lru1));
  bridge_pgbuf_lfcq_promote_big_private_lrus ();

  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 1);
  EXPECT_EQ (prv_sz, 0);
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  EXPECT_TRUE (in_lfcq1);
  ASSERT_EQ (vict1, 4);

  /* Restricted consumption succeeds with zero prior unrestricted calls and re-queues in big queue. */
  EXPECT_TRUE (bridge_pgbuf_lfcq_get_victim_from_private_lru (thread_p, true));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 1);
  EXPECT_EQ (prv_sz, 0);

  /* Pin all 3 remaining zone-3 pages so big-queue consume succeeds, list re-queues in big, yet victim scan fails. */
  std::vector<VPID> zone3_vpids (8);
  int collected = 0;
  bridge_pgbuf_collect_lru3_vpids (lru1, zone3_vpids.data (), static_cast<int> (zone3_vpids.size ()), &collected);
  ASSERT_EQ (collected, 3);

  /* Bind thread_p to prv1 so unfixing later keeps pages in lru1. */
  (void) bridge_pgbuf_set_thread_private_lru (thread_p, prv1);
  std::vector<PAGE_PTR> fixed_pages;
  fixed_pages.reserve (collected);
  scope_exit unfix_all ([&fixed_pages] ()
  {
    for (PAGE_PTR &p : fixed_pages)
      {
	if (p != NULL)
	  {
	    pgbuf_unfix_and_init (thread_p, p);
	  }
      }
  });

  for (int i = 0; i < collected; i++)
    {
      PAGE_PTR p = pgbuf_fix (thread_p, &zone3_vpids[i], OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
      ASSERT_NE (p, nullptr);
      fixed_pages.push_back (p);
    }

  EXPECT_FALSE (bridge_pgbuf_lfcq_get_victim_from_private_lru (thread_p, true));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 1);
  EXPECT_EQ (prv_sz, 0);
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  EXPECT_TRUE (in_lfcq1);

  /* Unfix and push all pages back into zone 3, verify restricted consume succeeds again. */
  for (PAGE_PTR &p : fixed_pages)
    {
      pgbuf_unfix_and_init (thread_p, p);
    }
  fixed_pages.clear ();
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, 0, 0, 0);
  EXPECT_TRUE (bridge_pgbuf_lfcq_get_victim_from_private_lru (thread_p, true));

  /* Raise quota to total1 - 10 (over quota, no longer > 2*quota) -> consumes from big and demotes to ordinary. */
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  ASSERT_GT (total1, 100);
  const int non_big_over_quota = total1 - 10;
  ASSERT_GT (total1, non_big_over_quota);
  ASSERT_LE (total1, 2 * non_big_over_quota);
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, non_big_over_quota, 0, 0);

  EXPECT_TRUE (bridge_pgbuf_lfcq_get_victim_from_private_lru (thread_p, true));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 0);
  EXPECT_EQ (prv_sz, 1);
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  EXPECT_TRUE (in_lfcq1);

  /* Subsequent restricted call leaves ordinary queue untouched and returns false. */
  EXPECT_FALSE (bridge_pgbuf_lfcq_get_victim_from_private_lru (thread_p, true));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 0);
  EXPECT_EQ (prv_sz, 1);

  /* Under-quota stale entry is dropped and its LFCQ flag cleared on promote(). */
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, total1 + 50, 0, 0);
  bridge_pgbuf_lfcq_promote_big_private_lrus ();
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 0);
  EXPECT_EQ (prv_sz, 0);
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  EXPECT_FALSE (in_lfcq1);
}

/* Verification Item C: existing VS-19 path remains intact (restricted=false consumes a big list that happens to
 * reside in the ordinary private queue and promotes it to big_private_lrus_with_victims). */
TEST_F (PgbufBigPrivateQueue, UnrestrictedConsumeStillPromotesOrdinaryQueueToBig)
{
  PrivateQueueTestGuard guard;

  const int max_prv = bridge_pgbuf_get_private_lru_count ();
  const int prv1 = bridge_pgbuf_find_idle_private_id (max_prv);
  ASSERT_GE (prv1, 0);
  const int lru1 = bridge_pgbuf_lru_index_from_private (prv1);

  ASSERT_TRUE (populate_clean_private_pages (m_vfid, prv1, 105));
  bridge_pgbuf_configure_private_lru_quota (thread_p, lru1, 0, 0, 0);
  bridge_pgbuf_drain_private_victim_queues ();

  ASSERT_TRUE (bridge_pgbuf_lfcq_force_enqueue_ordinary_private (lru1));
  int big_sz = -1, prv_sz = -1;
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  ASSERT_EQ (big_sz, 0);
  ASSERT_EQ (prv_sz, 1);

  EXPECT_TRUE (bridge_pgbuf_lfcq_get_victim_from_private_lru (thread_p, false));
  bridge_pgbuf_get_private_queue_sizes (&big_sz, &prv_sz);
  EXPECT_EQ (big_sz, 1);
  EXPECT_EQ (prv_sz, 0);

  int total1 = 0, vict1 = 0, quota1 = 0;
  bool in_lfcq1 = false;
  bridge_pgbuf_get_lru_info (lru1, &total1, &vict1, &quota1, &in_lfcq1);
  EXPECT_TRUE (in_lfcq1);
}

/* Verification Item D: pgbuf_peek_stats() initializes lfcq_big_prv_num and lfcq_prv_num to 0 even when private
 * queues are NULL (num_private_chains=0). */
TEST (PgbufBigPrivateQueueNullPrivateQueues, PeekStatsInitializesPrivateQueueCountsToZero)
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
