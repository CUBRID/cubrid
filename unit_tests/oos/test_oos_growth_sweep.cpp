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

// Growth-side reuse (ADR-0009, ADR-0010, ADR-0012): when the OOS file is about to allocate a new page
// while its emptied-page set holds an empty page, it writes into that page in place instead. While the
// file is unknown after a restart or a set loss, each growth also runs one step of a lap that looks for
// empty pages, over a bounded number of pages. Every test first calls simulate_hint_loss: with
// bestspace hints alive an emptied page is reused through bestspace and the growth path is never
// entered.

#include "gtest/gtest.h"
#include <algorithm>
#include <chrono>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "error_context.hpp"
#include "error_manager.h"
#include "file_manager.h"
#include "log_impl.h"
#include "page_buffer.h"
#include "storage_common.h"
#include "thread_manager.hpp"
#include "xserver_interface.h"
#include "oos_file.hpp"
#include "test_oos_common.hpp"
#include "oos_log.hpp"
#include "test_oos_log.hpp"

using namespace test_oos_log;

// bridge functions to access static functions in oos_file.cpp
int bridge_oos_get_max_chunk_size_within_page ();
void bridge_oos_debug_counters_reset ();
oos_debug_counters bridge_oos_debug_counters_get ();
int bridge_oos_stats_del_bestspace_by_vfid (THREAD_ENTRY *thread_p, const VFID *vfid);
OOS_HDR_STATS *bridge_oos_get_header_stats_ptr (THREAD_ENTRY *thread_p, PAGE_PTR page_header);

namespace
{

  int count_user_pages (const VFID &oos_vfid)
  {
    OOS_STATS_INFO info;
    int err = oos_get_stats_by_vfid (thread_p, oos_vfid, &info);
    EXPECT_EQ (err, NO_ERROR);
    return info.num_user_pages;
  }

  // num_other_high_best must also be zeroed, or the tier-3 sync scan refills the hints and the
  // insert never reaches the growth path. force_sync_scan instead sets num_other_high_best / num_pages
  // above the sync threshold, so the next search misses the hints and runs the sync scan first.
  void simulate_hint_loss (const VFID &oos_vfid, bool force_sync_scan = false)
  {
    (void) bridge_oos_stats_del_bestspace_by_vfid (thread_p, &oos_vfid);

    VPID hdr_vpid = VPID_INITIALIZER;
    ASSERT_EQ (file_get_sticky_first_page (thread_p, &oos_vfid, &hdr_vpid), NO_ERROR);

    PAGE_PTR hdr_page = pgbuf_fix (thread_p, &hdr_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
    ASSERT_NE (hdr_page, nullptr);
    test_oos_utils::auto_unfixed_page_ptr hdr_unfixer (hdr_page, test_oos_utils::page_auto_unfix {thread_p});

    OOS_HDR_STATS *oos_hdr = bridge_oos_get_header_stats_ptr (thread_p, hdr_page);
    ASSERT_NE (oos_hdr, nullptr);

    for (int i = 0; i < OOS_NUM_BEST_SPACESTATS; i++)
      {
	VPID_SET_NULL (&oos_hdr->estimates.best[i].vpid);
	oos_hdr->estimates.best[i].freespace = 0;
	VPID_SET_NULL (&oos_hdr->estimates.second_best[i]);
      }
    oos_hdr->estimates.num_second_best = 0;
    oos_hdr->estimates.head_second_best = 0;
    oos_hdr->estimates.tail_second_best = 0;
    oos_hdr->estimates.num_other_high_best = 0;
    if (force_sync_scan)
      {
	// Only the sync scan sets these estimates, so the header may still hold zeros.
	oos_hdr->estimates.num_pages = 1;
	oos_hdr->estimates.num_other_high_best = 1;
      }

    LOG_DATA_ADDR addr;
    addr.vfid = NULL;
    addr.pgptr = hdr_page;
    addr.offset = 0;
    log_skip_logging (thread_p, &addr);
    pgbuf_set_dirty (thread_p, hdr_page, DONT_FREE);
  }

  // A single-chunk record that nearly fills a page, so every insert without a reusable empty
  // page needs a page of its own (same sizing as the bestspace tests).
  std::string page_filling_pattern ()
  {
    const int max_chunk = bridge_oos_get_max_chunk_size_within_page ();
    return test_oos_utils::make_repeated_pattern_string (max_chunk - 50);
  }

  int insert_page_filling_record (const VFID &oos_vfid, OID &oid)
  {
    std::string data = page_filling_pattern ();
    RECDES rec{};
    int err = test_oos_utils::from_string_into_recdes (data, rec);
    if (err != NO_ERROR)
      {
	return err;
      }
    test_oos_utils::auto_freed_recdes_ptr defer_free (&rec, recdes_free_data_area);
    return test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec, oid);
  }

  int insert_small_record (const VFID &oos_vfid, OID &oid)
  {
    std::string data = test_oos_utils::make_repeated_pattern_string (100);
    RECDES rec{};
    int err = test_oos_utils::from_string_into_recdes (data, rec);
    if (err != NO_ERROR)
      {
	return err;
      }
    test_oos_utils::auto_freed_recdes_ptr defer_free (&rec, recdes_free_data_area);
    return test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec, oid);
  }

  void assert_value_intact (const OID &oid)
  {
    RECDES rec_out{};
    ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oid, rec_out), NO_ERROR);
    ASSERT_STREQ (rec_out.data, page_filling_pattern ().c_str ());
    recdes_free_data_area (&rec_out);
  }

  // Leave no committed orphan file behind: a later binary's file-tracker dump would try to
  // resolve this file's synthetic owner class OID against a non-heap page and assert.
  struct claim_result
  {
    int error;
    int errid;
  };

  // A growth step on another thread, as a second grower of the same file. The thread needs an error context of its
  // own, and the interrupt check reads the thread's entry (the SA-mode entry that every thread of this test shares).
  std::future<claim_result> start_concurrent_growth (const VFID &oos_vfid)
  {
    return std::async (std::launch::async, [oos_vfid] ()
    {
      cuberr::context er_context (true);
      cubthread::set_thread_local_entry (*thread_p);
      int error = oos_test_reclaim_claim_growth (thread_p, oos_vfid);
      claim_result result { error, er_errid () };
      cubthread::clear_thread_local_entry ();
      return result;
    });
  }

  // Waits until a grower waits for the growth lock, or the grower has returned, and returns the waiter count it
  // saw. Assert on that value: the count drops to 0 each time a waiter wakes up to check for an interrupt, so a
  // later read can miss a grower that still waits.
  template <typename T>
  int wait_for_growth_waiter (std::future<T> &grower)
  {
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (5);
    int waiters = oos_test_reclaim_waiter_count ();
    while (waiters == 0
	   && grower.wait_for (std::chrono::milliseconds (0)) == std::future_status::timeout
	   && std::chrono::steady_clock::now () < deadline)
      {
	std::this_thread::yield ();
	waiters = oos_test_reclaim_waiter_count ();
      }
    return waiters;
  }

  void raise_interrupt ()
  {
    ASSERT_TRUE (logtb_set_tran_index_interrupt (thread_p, LOG_FIND_THREAD_TRAN_INDEX (thread_p), true));
  }

  // Reads the interrupt flag of the transaction and clears it.
  bool take_interrupt ()
  {
    bool continue_checking = true;
    return logtb_is_interrupted (thread_p, true, &continue_checking);
  }

  void remove_file_and_commit (const VFID &oos_vfid)
  {
    ASSERT_EQ (oos_remove_file (thread_p, oos_vfid), NO_ERROR);
    ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  }

} // namespace

TEST (OosGrowthSweepTest, SweepReclaimsAfterCommittedDeleteBurst)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID oid1 = OID_INITIALIZER, oid2 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid2), NO_ERROR);
  const int pages_full = count_user_pages (oos_vfid);
  ASSERT_EQ (pages_full, 3);	// header + one page per record

  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid2), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), pages_full);	// deletes alone deallocate nothing

  simulate_hint_loss (oos_vfid);

  bridge_oos_debug_counters_reset ();
  OID oid3 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid3), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), pages_full)
      << "growth gate did not reuse an emptied page — the file grew";
  EXPECT_TRUE (oid3.pageid == oid1.pageid || oid3.pageid == oid2.pageid) << "the insert went to a new page";
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_reused_pages, 1ULL);
  assert_value_intact (oid3);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, TransientWriteLatchMissKeepsReclaimDebt)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID emptied_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, emptied_oid), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, emptied_oid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 2);

  simulate_hint_loss (oos_vfid);
  oos_test_fail_next_reclaim_write_fix ();

  OID first_growth_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, first_growth_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3)
      << "the forced latch miss should make this growth allocate";

  simulate_hint_loss (oos_vfid);

  OID retry_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, retry_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3)
      << "the transient latch miss dropped the empty page from the set";
  ASSERT_EQ (retry_oid.pageid, emptied_oid.pageid);
  assert_value_intact (first_growth_oid);
  assert_value_intact (retry_oid);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, ConcurrentGrowerWaitsForActiveSweep)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  oos_test_reclaim_force_sweep_in_progress (oos_vfid);
  auto concurrent_sweep = std::async (std::launch::async, [&] ()
  {
    return oos_test_reclaim_claim_growth (thread_p, oos_vfid);
  });

  EXPECT_EQ (wait_for_growth_waiter (concurrent_sweep), 1);
  EXPECT_EQ (concurrent_sweep.wait_for (std::chrono::milliseconds (0)), std::future_status::timeout)
      << "a concurrent grower bypassed the active reclaim sweep";

  oos_test_reclaim_release_sweep (oos_vfid);
  ASSERT_EQ (concurrent_sweep.get (), NO_ERROR);

  remove_file_and_commit (oos_vfid);
}

// CBRD-28036: a grower that waits for another grower of the same file stops waiting on a query cancel or a
// server shutdown (both raise the transaction's interrupt). It leaves without the growth lock, and the lock
// stays with the grower that holds it.
TEST (OosGrowthSweepTest, InterruptStopsAGrowerWaitingForTheGrowthLock)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);
  ASSERT_FALSE (take_interrupt ());

  oos_test_reclaim_force_sweep_in_progress (oos_vfid);
  auto waiter = start_concurrent_growth (oos_vfid);
  ASSERT_EQ (wait_for_growth_waiter (waiter), 1);

  const auto interrupted_at = std::chrono::steady_clock::now ();
  raise_interrupt ();
  ASSERT_EQ (waiter.wait_for (std::chrono::seconds (5)), std::future_status::ready)
      << "the waiter did not respond to the interrupt while the growth lock was held";
  // The waiter checks for an interrupt every 100 ms. The limit allows for a slow test machine, but it fails a
  // response that takes seconds.
  const auto response_ms = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now ()
			   - interrupted_at).count ();
  EXPECT_LT (response_ms, 1000) << "the waiter took " << response_ms << " ms to respond to the interrupt";
  const claim_result result = waiter.get ();
  EXPECT_EQ (result.error, ER_INTERRUPTED);
  EXPECT_EQ (result.errid, ER_INTERRUPTED);
  EXPECT_EQ (oos_test_reclaim_waiter_count (), 0);
  EXPECT_FALSE (take_interrupt ()) << "the waiter that reported the interrupt did not clear it";

  // The growth lock is still held: a new grower waits for it again.
  auto next_grower = start_concurrent_growth (oos_vfid);
  EXPECT_EQ (wait_for_growth_waiter (next_grower), 1);
  EXPECT_EQ (next_grower.wait_for (std::chrono::milliseconds (0)), std::future_status::timeout)
      << "the interrupted waiter released the growth lock of another grower";

  oos_test_reclaim_release_sweep (oos_vfid);
  ASSERT_EQ (next_grower.wait_for (std::chrono::seconds (5)), std::future_status::ready);
  EXPECT_EQ (next_grower.get ().error, NO_ERROR);

  // The lock is free again: a grower on this thread takes it without waiting.
  EXPECT_EQ (oos_test_reclaim_claim_growth (thread_p, oos_vfid), NO_ERROR);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, InterruptRaisedBeforeTheWaitStopsTheGrowerAtOnce)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);
  ASSERT_FALSE (take_interrupt ());

  oos_test_reclaim_force_sweep_in_progress (oos_vfid);
  raise_interrupt ();
  auto waiter = start_concurrent_growth (oos_vfid);
  ASSERT_EQ (waiter.wait_for (std::chrono::seconds (5)), std::future_status::ready);
  const claim_result result = waiter.get ();
  EXPECT_EQ (result.error, ER_INTERRUPTED);
  EXPECT_EQ (result.errid, ER_INTERRUPTED);
  EXPECT_EQ (oos_test_reclaim_waiter_count (), 0);

  oos_test_reclaim_release_sweep (oos_vfid);

  // A free growth lock is taken even with an interrupt pending: only a wait checks for one.
  raise_interrupt ();
  EXPECT_EQ (oos_test_reclaim_claim_growth (thread_p, oos_vfid), NO_ERROR);
  EXPECT_TRUE (take_interrupt ());

  remove_file_and_commit (oos_vfid);
}

// A thread that must not be interrupted keeps waiting until the grower releases the lock.
TEST (OosGrowthSweepTest, GrowerThatIgnoresInterruptsWaitsForTheRelease)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);
  ASSERT_FALSE (take_interrupt ());

  const bool save_check_interrupt = logtb_set_check_interrupt (thread_p, false);
  oos_test_reclaim_force_sweep_in_progress (oos_vfid);
  raise_interrupt ();
  auto waiter = start_concurrent_growth (oos_vfid);
  EXPECT_EQ (wait_for_growth_waiter (waiter), 1);

  // Several wait periods pass without the waiter leaving.
  EXPECT_EQ (waiter.wait_for (std::chrono::milliseconds (500)), std::future_status::timeout)
      << "a grower that must not be interrupted stopped waiting";

  oos_test_reclaim_release_sweep (oos_vfid);
  ASSERT_EQ (waiter.wait_for (std::chrono::seconds (5)), std::future_status::ready);
  EXPECT_EQ (waiter.get ().error, NO_ERROR);

  (void) logtb_set_check_interrupt (thread_p, save_check_interrupt);
  EXPECT_TRUE (take_interrupt ()) << "the interrupt was consumed by a grower that ignores interrupts";

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, SweepLeavesTheChainOfAnAbortedReclaimIntentAlone)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID oid1 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 2);

  // Decide the chain is dead, then abort: the intent is discarded and nothing was deleted (ADR-0008).
  oos_chain_ref ref;
  ASSERT_EQ (test_oos_utils::oos_current_chain_ref (thread_p, oid1, ref), NO_ERROR);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, oid_Null_oid, 0, "unit test", {ref}), NO_ERROR);
  ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);

  bool exists = false;
  ASSERT_EQ (oos_chunk_exists (thread_p, oid1, &exists), NO_ERROR);
  ASSERT_TRUE (exists);

  simulate_hint_loss (oos_vfid);

  // No page became empty, so growth proceeds and the count rises by one.
  OID oid2 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid2), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  assert_value_intact (oid1);
  assert_value_intact (oid2);

  remove_file_and_commit (oos_vfid);
}

// An INSERT rollback also empties an allocated page; repeated rollbacks must keep reusing it.
TEST (OosGrowthSweepTest, InsertRollbackAddsEmptiedPage)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID live_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, live_oid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 2);

  OID aborted_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, aborted_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);

  for (int i = 0; i < 3; i++)
    {
      simulate_hint_loss (oos_vfid);

      OID retry_oid = OID_INITIALIZER;
      ASSERT_EQ (insert_page_filling_record (oos_vfid, retry_oid), NO_ERROR);
      ASSERT_EQ (count_user_pages (oos_vfid), 3)
	  << "rollback cycle " << i << " stranded an empty page";
      ASSERT_EQ (retry_oid.pageid, aborted_oid.pageid) << "rollback cycle " << i;
      ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);
    }

  simulate_hint_loss (oos_vfid);
  OID committed_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, committed_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  assert_value_intact (live_oid);
  assert_value_intact (committed_oid);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, SweepIsIncrementalWithCursorContinuation)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  std::vector<OID> oids (3, OID_INITIALIZER);
  for (OID &oid : oids)
    {
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oid), NO_ERROR);
    }
  const int pages_full = count_user_pages (oos_vfid);
  ASSERT_EQ (pages_full, 4);

  for (const OID &oid : oids)
    {
      ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid), NO_ERROR);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  simulate_hint_loss (oos_vfid);

  // An eager full sweep would deallocate all three at once and the count would drop to 2.
  for (int i = 0; i < 3; i++)
    {
      OID oid = OID_INITIALIZER;
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oid), NO_ERROR);
      ASSERT_EQ (count_user_pages (oos_vfid), pages_full)
	  << "insert " << i << " changed the page count — sweep was not incremental";
    }

  OID oid_growth = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid_growth), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), pages_full + 1);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, SweepCursorWrapsAcrossSectorBoundary)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  /* The sticky header consumes one sector bit, so this many single-page records guarantees
   * that the OOS data pages span at least two sectors. */
  std::vector<OID> oids (FILE_ALLOC_BITMAP_NBITS + 2, OID_INITIALIZER);
  for (OID &oid : oids)
    {
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oid), NO_ERROR);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  auto oid_less = [] (const OID &left, const OID &right)
  {
    return OID_LT (&left, &right);
  };
  auto extremes = std::minmax_element (oids.begin (), oids.end (), oid_less);
  const OID low_oid = *extremes.first;
  const OID high_oid = *extremes.second;
  ASSERT_NE (SECTOR_FROM_PAGEID (low_oid.pageid), SECTOR_FROM_PAGEID (high_oid.pageid));

  const int pages_full = count_user_pages (oos_vfid);
  ASSERT_EQ (pages_full, (int) oids.size () + 1);  // records + sticky header

  /* Reclaim the highest VPID first. Its VPID becomes the saved sweep cursor. */
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, high_oid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  simulate_hint_loss (oos_vfid);

  OID high_replacement = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, high_replacement), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), pages_full);
  ASSERT_EQ (high_replacement.pageid, high_oid.pageid);

  /* The only empty page is now below the cursor in another sector. The next sweep must walk
   * past the end of the sorted sector bitmap, wrap, and reclaim it before allocating. */
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, low_oid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  simulate_hint_loss (oos_vfid);

  OID low_replacement = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, low_replacement), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), pages_full)
      << "the sector-bitmap cursor failed to wrap and the OOS file grew";
  ASSERT_EQ (low_replacement.pageid, low_oid.pageid);
  assert_value_intact (high_replacement);
  assert_value_intact (low_replacement);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, EmptySetGrowsAndALaterDeleteAddsAgain)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID oid1 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  simulate_hint_loss (oos_vfid);

  // Growth 1 reclaims the emptied page (count stays 2); the set is then empty, so growth 2
  // grows the file (count 3).
  OID oid2 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid2), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 2);

  OID oid3 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid3), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);

  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid2), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  simulate_hint_loss (oos_vfid);

  OID oid4 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid4), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3)
      << "the page emptied after the set drained was not reused";
  assert_value_intact (oid3);
  assert_value_intact (oid4);

  remove_file_and_commit (oos_vfid);
}

// ADR-0008 removed the LSA reclaim gate: a reclaim is redo-only and never undone, so the pages it empties are
// reclaimable at once, even while the reclaiming transaction is still running.
TEST (OosGrowthSweepTest, SweepReusesPagesAReclaimEmptiedBeforeItsTransactionEnds)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID oid1 = OID_INITIALIZER, oid2 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid2), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);

  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid2), NO_ERROR);
  simulate_hint_loss (oos_vfid);

  OID oid3 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid3), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3) << "growth reserved a page while a reclaimed one was empty";

  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  simulate_hint_loss (oos_vfid);

  OID oid4 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid4), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3) << "the second emptied page was not reused";
  assert_value_intact (oid3);
  assert_value_intact (oid4);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, BootRuleSweepsUnconditionallyAfterRestart)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  std::vector<OID> oids (2, OID_INITIALIZER);
  for (OID &oid : oids)
    {
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oid), NO_ERROR);
    }
  for (const OID &oid : oids)
    {
      ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid), NO_ERROR);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);

  // Simulate a restart: all in-memory reclaim bookkeeping is gone; the truth stays on disk.
  oos_test_reclaim_reset_side_map ();
  simulate_hint_loss (oos_vfid);

  OID oid_a = OID_INITIALIZER, oid_b = OID_INITIALIZER, oid_c = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid_a), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3)
      << "boot rule did not sweep on the first growth after a (simulated) restart";
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid_b), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3)
      << "the second previous-boot empty page was not recovered";
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid_c), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 4);

  // The lap that found nothing cleared the unknown mark, so the next growth checks no page.
  simulate_hint_loss (oos_vfid);
  bridge_oos_debug_counters_reset ();
  OID oid_d = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid_d), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 5);
  const oos_debug_counters counters = bridge_oos_debug_counters_get ();
  EXPECT_EQ (counters.reclaim_growth_laps, 0ULL) << "a completed lap left the file unknown";
  EXPECT_EQ (counters.reclaim_growth_examined_pages, 0ULL);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, SweepSkipsRefilledPageAndNeverReclaimsHeader)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  VPID hdr_vpid = VPID_INITIALIZER;
  ASSERT_EQ (file_get_sticky_first_page (thread_p, &oos_vfid, &hdr_vpid), NO_ERROR);

  OID oid1 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  // Hints are still alive: this insert refills the emptied page through bestspace, which drops it
  // from the emptied-page set.
  OID oid2 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid2), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 2);
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 0U) << "a refilled page stayed a candidate";

  // The refilled page must not be reclaimed.
  simulate_hint_loss (oos_vfid);
  OID oid3 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid3), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  assert_value_intact (oid2);

  // Empty EVERY data page, then grow: growth may reclaim only data pages, and the sticky first
  // page survives.
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid2), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid3), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  simulate_hint_loss (oos_vfid);

  OID oid4 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid4), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  /* Nothing deallocates a data page any more, so check that the growth left the stats record alone: the header
   * page still holds exactly that record, and it still names this file. */
  PAGE_PTR hdr_check = pgbuf_fix (thread_p, &hdr_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  ASSERT_NE (hdr_check, nullptr);
  test_oos_utils::auto_unfixed_page_ptr hdr_unfixer (hdr_check, test_oos_utils::page_auto_unfix {thread_p});
  EXPECT_EQ (pgbuf_get_page_ptype (thread_p, hdr_check), PAGE_OOS);
  EXPECT_EQ (spage_number_of_records (hdr_check), 1);
  RECDES stats_rec{};
  ASSERT_EQ (spage_get_record (thread_p, hdr_check, 0, &stats_rec, PEEK), S_SUCCESS);
  EXPECT_EQ (stats_rec.length, (int) sizeof (OOS_HDR_STATS));
  const OOS_HDR_STATS *stats = bridge_oos_get_header_stats_ptr (thread_p, hdr_check);
  ASSERT_NE (stats, nullptr);
  EXPECT_TRUE (VFID_EQ (&stats->oos_vfid, &oos_vfid)) << "the growth overwrote the stats record";
  hdr_unfixer.reset ();
  assert_value_intact (oid4);

  remove_file_and_commit (oos_vfid);
}

// ADR-0010 consequence 5: an INSERT rollback empties a page and still holds its latch when a growth
// checks it (Work818). The forced WRITE-fix miss stands in for that latch; the page must stay a
// candidate, so the next growth reuses it.
TEST (OosGrowthSweepTest, PageLatchedByRollbackStaysCandidate)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID live_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, live_oid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  OID aborted_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, aborted_oid), NO_ERROR);
  ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 1U);

  simulate_hint_loss (oos_vfid);
  oos_test_fail_next_reclaim_write_fix ();
  OID grown_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, grown_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 4) << "the busy page should make this growth allocate";
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 1U) << "a busy page left the set";

  simulate_hint_loss (oos_vfid);
  OID reuse_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, reuse_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 4) << "the page a rollback emptied was stranded";
  ASSERT_EQ (reuse_oid.pageid, aborted_oid.pageid);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  assert_value_intact (live_oid);
  assert_value_intact (grown_oid);
  assert_value_intact (reuse_oid);

  remove_file_and_commit (oos_vfid);
}

// A page the lap finds busy is still reused when an earlier step left ER_PB_BAD_PAGEID set: the failed
// conditional fix of a latched page sets no error, so that error must not mark the page deallocated, which would
// keep it out of the set and make the file grow (PR #8434 review U-2).
TEST (OosGrowthSweepTest, StaleBadPageIdErrorDoesNotStrandABusyPage)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID oid1 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 2);

  oos_test_reclaim_reset_side_map ();
  simulate_hint_loss (oos_vfid);

  // The lap's READ fix of the emptied page fails as for a latched page, with no error of its own.
  oos_test_fail_next_reclaim_read_fix ();
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PB_BAD_PAGEID, 2, oid1.pageid, "stale volume");
  OID oid2 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid2), NO_ERROR);
  er_clear ();
  ASSERT_EQ (count_user_pages (oos_vfid), 2) << "a stale error made the busy page look deallocated";
  ASSERT_EQ (oid2.pageid, oid1.pageid);
  assert_value_intact (oid2);

  remove_file_and_commit (oos_vfid);
}

// ADR-0010 consequence 5: a delete that leaves records on its page arms nothing, so the next growth
// checks no page.
TEST (OosGrowthSweepTest, DeleteThatEmptiesNoPageCostsGrowthNothing)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID kept_oid = OID_INITIALIZER, deleted_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_small_record (oos_vfid, kept_oid), NO_ERROR);
  ASSERT_EQ (insert_small_record (oos_vfid, deleted_oid), NO_ERROR);
  ASSERT_EQ (kept_oid.pageid, deleted_oid.pageid);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, deleted_oid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 0U);

  simulate_hint_loss (oos_vfid);
  bridge_oos_debug_counters_reset ();
  OID grown_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, grown_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  const oos_debug_counters counters = bridge_oos_debug_counters_get ();
  EXPECT_EQ (counters.reclaim_growth_examined_pages, 0ULL) << "growth checked pages although none was empty";
  EXPECT_EQ (counters.reclaim_growth_laps, 0ULL);

  remove_file_and_commit (oos_vfid);
}

// ADR-0010 decision 4: a page the lap finds busy enters the set, and the same growth checks the set
// again after the lap, so the page is reused as soon as it is free. The completed lap clears the
// unknown mark.
TEST (OosGrowthSweepTest, LapAfterRestartRechecksBusyPage)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID oid1 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 2);

  oos_test_reclaim_reset_side_map ();
  simulate_hint_loss (oos_vfid);

  // The lap's first page is the sticky header, which is skipped without a fix; the next fix is the
  // emptied page, and it fails once.
  oos_test_fail_next_reclaim_read_fix ();
  bridge_oos_debug_counters_reset ();
  OID oid2 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid2), NO_ERROR);
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_laps, 1ULL);
  ASSERT_EQ (count_user_pages (oos_vfid), 2) << "the page the lap found busy was not rechecked after the lap";
  ASSERT_EQ (oid2.pageid, oid1.pageid);
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 0U);

  simulate_hint_loss (oos_vfid);
  bridge_oos_debug_counters_reset ();
  OID oid3 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid3), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_laps, 0ULL) << "the completed lap left the file unknown";
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_examined_pages, 0ULL);
  assert_value_intact (oid2);
  assert_value_intact (oid3);

  remove_file_and_commit (oos_vfid);
}

// ADR-0010 consequence 5: emptied pages beyond the set limit mark the file unknown, and the lap that
// follows still reuses every one of them before the file grows.
TEST (OosGrowthSweepTest, SetOverflowFallsBackToOneLap)
{
  oos_test_reclaim_set_emptied_limit (1);
  struct limit_restorer
  {
    ~limit_restorer ()
    {
      oos_test_reclaim_set_emptied_limit (0);
    }
  } restore_limit;

  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  std::vector<OID> oids (3, OID_INITIALIZER);
  for (OID &oid : oids)
    {
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oid), NO_ERROR);
    }
  for (const OID &oid : oids)
    {
      ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid), NO_ERROR);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  const int pages_full = count_user_pages (oos_vfid);
  ASSERT_EQ (pages_full, 4);
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 1U);

  bridge_oos_debug_counters_reset ();
  for (int i = 0; i < 3; i++)
    {
      simulate_hint_loss (oos_vfid);
      OID oid = OID_INITIALIZER;
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oid), NO_ERROR);
      ASSERT_EQ (count_user_pages (oos_vfid), pages_full) << "growth " << i << " stranded an emptied page";
    }
  EXPECT_GE (bridge_oos_debug_counters_get ().reclaim_growth_laps, 1ULL) << "overflow did not mark the file unknown";

  simulate_hint_loss (oos_vfid);
  OID grown_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, grown_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), pages_full + 1);

  simulate_hint_loss (oos_vfid);
  bridge_oos_debug_counters_reset ();
  OID after_lap_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, after_lap_oid), NO_ERROR);
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_laps, 0ULL) << "the completed lap left the file unknown";

  remove_file_and_commit (oos_vfid);
}

// Empties more pages than the set holds (limit 4), optionally drops the in-memory state as a restart does,
// and refills every page. A lap step hands the empty pages it finds to the set and takes the next one itself
// once the set is full, so the refill costs one step per refill of the set, not one per growth (PR #8493
// review U-1). The last step walks the rest of the file and clears the unknown mark: a page that the full set
// refused but the step took is not a loss.
static void
refill_after_mass_empty_laps_once_per_set_refill (bool simulate_restart)
{
  const std::size_t limit = 4;
  oos_test_reclaim_set_emptied_limit (limit);
  struct limit_restorer
  {
    ~limit_restorer ()
    {
      oos_test_reclaim_set_emptied_limit (0);
    }
  } restore_limit;

  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  const int n_pages = 22;
  std::vector<OID> oids (n_pages, OID_INITIALIZER);
  for (OID &oid : oids)
    {
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oid), NO_ERROR);
    }
  for (const OID &oid : oids)
    {
      ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid), NO_ERROR);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  const int pages_full = count_user_pages (oos_vfid);
  ASSERT_EQ (pages_full, n_pages + 1);
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), limit);

  std::size_t beyond_set = n_pages - limit;
  if (simulate_restart)
    {
      oos_test_reclaim_reset_side_map ();
      beyond_set = n_pages;
    }

  bridge_oos_debug_counters_reset ();
  std::vector<OID> refills (n_pages, OID_INITIALIZER);
  for (int i = 0; i < n_pages; i++)
    {
      simulate_hint_loss (oos_vfid);
      ASSERT_EQ (insert_page_filling_record (oos_vfid, refills[i]), NO_ERROR);
      ASSERT_EQ (count_user_pages (oos_vfid), pages_full) << "growth " << i << " stranded an emptied page";
    }
  /* Each step hands limit pages to the set and takes one more itself. The file is smaller than the lap budget. */
  const unsigned long long max_laps = (beyond_set + limit) / (limit + 1);
  EXPECT_LE (bridge_oos_debug_counters_get ().reclaim_growth_laps, max_laps)
      << "growths after the set overflowed lapped once each instead of once per refill of the set";
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_reused_pages, (unsigned long long) n_pages);

  /* No empty page is left. The next growth allocates, after at most one lap that walks the rest of the file
   * when the last lap stopped at the full set, and the growth after it checks no page. */
  simulate_hint_loss (oos_vfid);
  bridge_oos_debug_counters_reset ();
  OID grown_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, grown_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), pages_full + 1);
  EXPECT_LE (bridge_oos_debug_counters_get ().reclaim_growth_laps, 1ULL);

  simulate_hint_loss (oos_vfid);
  bridge_oos_debug_counters_reset ();
  OID grown_again_oid = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, grown_again_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), pages_full + 2);
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_laps, 0ULL) << "the completed lap left the file unknown";
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_examined_pages, 0ULL);
  for (const OID &oid : refills)
    {
      assert_value_intact (oid);
    }
  assert_value_intact (grown_oid);
  assert_value_intact (grown_again_oid);

  remove_file_and_commit (oos_vfid);
}

TEST (OosGrowthSweepTest, SetOverflowLapsOncePerSetRefill)
{
  refill_after_mass_empty_laps_once_per_set_refill (false);
}

TEST (OosGrowthSweepTest, RestartWithMoreEmptyPagesThanTheSetLapsOncePerSetRefill)
{
  refill_after_mass_empty_laps_once_per_set_refill (true);
}

// ADR-0012: while a file is unknown, one growth checks at most the lap budget and the next one resumes there.
namespace
{
  // The lap budget and the set limit are process-wide: restore the defaults on every exit path of a test.
  struct lap_budget_guard
  {
    explicit lap_budget_guard (int n_pages)
    {
      oos_test_reclaim_set_lap_budget (n_pages);
    }
    ~lap_budget_guard ()
    {
      oos_test_reclaim_set_lap_budget (0);
    }
  };

  struct emptied_limit_guard
  {
    explicit emptied_limit_guard (std::size_t limit)
    {
      oos_test_reclaim_set_emptied_limit (limit);
    }
    ~emptied_limit_guard ()
    {
      oos_test_reclaim_set_emptied_limit (0);
    }
  };

  int ceil_div (int dividend, int divisor)
  {
    return (dividend + divisor - 1) / divisor;
  }

  int count_data_sectors (const VFID &oos_vfid)
  {
    int n_sectors = 0;
    EXPECT_EQ (file_get_num_data_sectors (thread_p, &oos_vfid, &n_sectors), NO_ERROR);
    return n_sectors;
  }

  // Creates a file with one record on each of n_pages data pages. oids is in VPID order, which is the order of
  // the lap after a restart.
  void create_file_with_full_pages (VFID &oos_vfid, std::vector<OID> &oids, int n_pages)
  {
    ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);
    oids.assign (n_pages, OID_INITIALIZER);
    for (OID &oid : oids)
      {
	ASSERT_EQ (insert_page_filling_record (oos_vfid, oid), NO_ERROR);
      }
    ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
    ASSERT_EQ (count_user_pages (oos_vfid), n_pages + 1);	// records + sticky header
    std::sort (oids.begin (), oids.end (), [] (const OID &left, const OID &right)
    {
      return OID_LT (&left, &right);
    });
  }

  void empty_page_of (const VFID &oos_vfid, const OID &oid)
  {
    ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid), NO_ERROR);
    ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  }

  struct growth_result
  {
    OID oid;
    bool allocated;	// the file got a new page; otherwise the growth reused one
    int steps;		// lap steps the growth ran: 0 or 1
    int examined;	// pages the growth checked, in the lap and from the set
  };

  // One INSERT that no bestspace hint can serve, so it is one growth.
  void grow_once (const VFID &oos_vfid, growth_result &result)
  {
    const int pages_before = count_user_pages (oos_vfid);
    simulate_hint_loss (oos_vfid);
    bridge_oos_debug_counters_reset ();
    result.oid = OID_INITIALIZER;
    ASSERT_EQ (insert_page_filling_record (oos_vfid, result.oid), NO_ERROR);
    const oos_debug_counters counters = bridge_oos_debug_counters_get ();
    ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
    const int pages_after = count_user_pages (oos_vfid);
    result.allocated = pages_after != pages_before;
    ASSERT_LE (pages_after, pages_before + 1);
    ASSERT_EQ (counters.reclaim_growth_reused_pages, result.allocated ? 0ULL : 1ULL);
    result.steps = (int) counters.reclaim_growth_laps;
    result.examined = (int) counters.reclaim_growth_examined_pages;
  }

  // Grows until a growth finds the file known and without an empty page: it checks nothing and allocates.
  // growths excludes that last one.
  void grow_until_known (const VFID &oos_vfid, int max_growths, std::vector<growth_result> &growths)
  {
    growths.clear ();
    while (true)
      {
	growth_result result;
	ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, result));
	if (result.allocated && result.examined == 0 && result.steps == 0)
	  {
	    return;
	  }
	growths.push_back (result);
	ASSERT_LE ((int) growths.size (), max_growths) << "the file is still unknown";
      }
  }

  int count_allocated (const std::vector<growth_result> &growths)
  {
    return (int) std::count_if (growths.begin (), growths.end (), [] (const growth_result &growth)
    {
      return growth.allocated;
    });
  }

  bool is_page_reused (const std::vector<growth_result> &growths, const OID &emptied_oid)
  {
    return std::any_of (growths.begin (), growths.end (), [&] (const growth_result &growth)
    {
      return growth.oid.volid == emptied_oid.volid && growth.oid.pageid == emptied_oid.pageid;
    });
  }
} // namespace

// CBRD-27872: the first growth after a restart checked every page of the file. Each growth now checks at most the
// budget, at any file size, and the lap covers a file without an empty page within ceil (pages / budget) growths.
TEST (OosGrowthSweepTest, RestartLapIsBoundedPerGrowth)
{
  const int budget = 4;
  lap_budget_guard budget_guard (budget);

  const std::vector<int> file_sizes { 3 * budget, 12 * budget };
  for (const int n_pages : file_sizes)
    {
      VFID oos_vfid;
      std::vector<OID> oids;
      ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
      oos_test_reclaim_reset_side_map ();

      std::vector<growth_result> growths;
      ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, 2 * n_pages, growths));
      int n_examined = 0;
      for (const growth_result &growth : growths)
	{
	  ASSERT_EQ (growth.steps, 1);
	  ASSERT_LE (growth.examined, budget) << "one growth checked more than the budget with " << n_pages << " pages";
	  n_examined += growth.examined;
	}
      /* The last step saw the original pages and the pages that the growths before it allocated. */
      const int pages_at_end = n_pages + (int) growths.size () - 1;
      EXPECT_EQ (n_examined, pages_at_end) << "the lap skipped a page or checked one twice";
      EXPECT_LE ((int) growths.size (), ceil_div (pages_at_end, budget));
      for (const OID &oid : oids)
	{
	  assert_value_intact (oid);
	}

      remove_file_and_commit (oos_vfid);
    }
}

// ADR-0012 decisions 3 and 4: a growth that uses up its budget leaves the file unknown, so the empty pages of the
// previous boot beyond the first steps are still found. Until then the file grows by at most ceil (pages / budget).
TEST (OosGrowthSweepTest, RestartLapReusesEveryPreviousBootEmptyPage)
{
  const int budget = 4;
  const int n_pages = 20;
  lap_budget_guard budget_guard (budget);

  VFID oos_vfid;
  std::vector<OID> oids;
  ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
  const std::vector<int> emptied { 2, 9, 10, 17, 19 };	// in the first step, in the middle, and the last page
  for (const int index : emptied)
    {
      ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[index]));
    }
  oos_test_reclaim_reset_side_map ();

  std::vector<growth_result> growths;
  ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, 2 * n_pages, growths));
  for (const int index : emptied)
    {
      EXPECT_TRUE (is_page_reused (growths, oids[index])) << "the empty page " << index << " was stranded";
    }
  const int n_allocated = count_allocated (growths);
  EXPECT_EQ ((int) growths.size () - n_allocated, (int) emptied.size ());
  EXPECT_LE (n_allocated, ceil_div (n_pages + n_allocated, budget));

  remove_file_and_commit (oos_vfid);
}

// ADR-0012 decision 5: when the file has no free page at the restart, the lap costs one expansion although an empty
// page exists beyond the first step, and only one. After the episode, the same refill with no restart adds no sector
// (decision 7).
TEST (OosGrowthSweepTest, RestartLapWithNoFreePageExpandsOnce)
{
  const int budget = 4;
  lap_budget_guard budget_guard (budget);

  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  // Fill the file up to an expansion, then fill the sector that the expansion reserved: no free page is left. An
  // expansion of a file this small reserves one sector.
  std::vector<OID> oids;
  const int sectors_at_create = count_data_sectors (oos_vfid);
  while (count_data_sectors (oos_vfid) == sectors_at_create)
    {
      ASSERT_LT (oids.size (), (std::size_t) 4 * FILE_ALLOC_BITMAP_NBITS);
      oids.push_back (OID_INITIALIZER);
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oids.back ()), NO_ERROR);
    }
  for (int i = 0; i < FILE_ALLOC_BITMAP_NBITS - 1; i++)
    {
      oids.push_back (OID_INITIALIZER);
      ASSERT_EQ (insert_page_filling_record (oos_vfid, oids.back ()), NO_ERROR);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  const int sectors_full = count_data_sectors (oos_vfid);
  ASSERT_EQ (sectors_full, sectors_at_create + 1);
  // ADR-0012 decision 7: an expansion adds max (1, sectors / 100) sectors, so one for a file this small.
  const int expansion = std::max (1, sectors_full / 100);

  std::sort (oids.begin (), oids.end (), [] (const OID &left, const OID &right)
  {
    return OID_LT (&left, &right);
  });
  const std::vector<OID> emptied (oids.end () - 3, oids.end ());
  for (const OID &oid : emptied)
    {
      ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oid));
    }
  oos_test_reclaim_reset_side_map ();

  growth_result first_growth;
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, first_growth));
  EXPECT_TRUE (first_growth.allocated);
  EXPECT_EQ (count_data_sectors (oos_vfid), sectors_full + expansion)
      << "the file still had a free page at the restart";

  std::vector<growth_result> growths;
  ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, (int) oids.size (), growths));
  for (const OID &oid : emptied)
    {
      EXPECT_TRUE (is_page_reused (growths, oid)) << "an empty page of the previous boot was stranded";
    }
  const int n_allocated = count_allocated (growths) + 1;
  EXPECT_LE (n_allocated, ceil_div ((int) oids.size () + n_allocated, budget));
  EXPECT_EQ (count_data_sectors (oos_vfid), sectors_full + expansion) << "the lap cost more than one expansion";

  // Empty the pages the episode reused and refill them with no restart. A refill that adds no page adds no sector.
  const int n_reused = (int) growths.size () - count_allocated (growths);
  for (const growth_result &growth : growths)
    {
      if (!growth.allocated)
	{
	  ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, growth.oid));
	}
    }
  for (int i = 0; i < n_reused; i++)
    {
      growth_result refill;
      ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, refill));
      EXPECT_FALSE (refill.allocated) << "a refill after the episode added a page";
    }

  // The refills drained the set, and the file is still known: the next growth checks no page and allocates.
  growth_result after_refill;
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, after_refill));
  EXPECT_TRUE (after_refill.allocated);
  EXPECT_EQ (after_refill.steps, 0) << "the file is unknown again after the refills";
  EXPECT_EQ (after_refill.examined, 0) << "an empty page is left after the refills";

  remove_file_and_commit (oos_vfid);
}

// ADR-0012 decision 3: a page the full set refuses behind the position of the lap is lost to that lap, so the lap does
// not clear the unknown mark when it ends, and the next lap finds the page.
TEST (OosGrowthSweepTest, OverflowDuringBudgetedLapKeepsFileUnknown)
{
  const int budget = 4;
  const int n_pages = 16;
  lap_budget_guard budget_guard (budget);
  emptied_limit_guard limit_guard (2);

  VFID oos_vfid;
  std::vector<OID> oids;
  ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
  oos_test_reclaim_reset_side_map ();

  growth_result first_growth;
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, first_growth));
  ASSERT_EQ (first_growth.examined, budget);

  for (int index = 0; index < 3; index++)
    {
      ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[index]));
    }
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 2U);

  std::vector<growth_result> growths;
  ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, 4 * n_pages, growths));
  for (int index = 0; index < 3; index++)
    {
      EXPECT_TRUE (is_page_reused (growths, oids[index])) << "the empty page " << index << " was stranded";
    }

  remove_file_and_commit (oos_vfid);
}

// A page the full set refuses is lost as well when the step cannot take it itself, because another thread holds its
// latch. The step passes it, so only another lap can find it.
TEST (OosGrowthSweepTest, RefusedPageThatTheStepCannotTakeKeepsFileUnknown)
{
  const int budget = 4;
  const int n_pages = 10;
  lap_budget_guard budget_guard (budget);
  emptied_limit_guard limit_guard (1);

  VFID oos_vfid;
  std::vector<OID> oids;
  ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
  ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[0]));
  ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[1]));
  oos_test_reclaim_reset_side_map ();

  // Page 0 fills the set. The set refuses page 1, and the WRITE fix of the step finds it busy.
  oos_test_fail_next_reclaim_write_fix ();
  std::vector<growth_result> growths;
  ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, 4 * n_pages, growths));
  ASSERT_EQ (growths[0].oid.pageid, oids[0].pageid);
  EXPECT_TRUE (is_page_reused (growths, oids[1])) << "the refused page was stranded";

  remove_file_and_commit (oos_vfid);
}

// ADR-0012 decision 3: a page that empties behind the lap goes to the set, so the next growth takes it without a step,
// and the lap then resumes where it stopped.
TEST (OosGrowthSweepTest, PageEmptiedDuringEpisodeGoesToSetNotLap)
{
  const int budget = 4;
  const int n_pages = 12;
  lap_budget_guard budget_guard (budget);

  VFID oos_vfid;
  std::vector<OID> oids;
  ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
  oos_test_reclaim_reset_side_map ();

  growth_result growth;
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  ASSERT_EQ (growth.examined, budget);
  ASSERT_TRUE (growth.allocated);

  ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[1]));
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  EXPECT_EQ (growth.steps, 0) << "the growth ran a step although the set held an empty page";
  EXPECT_EQ (growth.examined, 1);
  EXPECT_EQ (growth.oid.pageid, oids[1].pageid);

  std::vector<growth_result> growths;
  ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, 2 * n_pages, growths));
  int n_examined = budget;
  for (const growth_result &later_growth : growths)
    {
      EXPECT_EQ (later_growth.steps, 1);
      n_examined += later_growth.examined;
    }
  EXPECT_EQ (n_examined, n_pages + (int) growths.size ()) << "the lap did not resume where it stopped";

  remove_file_and_commit (oos_vfid);
}

// ADR-0012 decision 2: a lap that starts in the middle of the file checks the pages after its start, wraps once, and
// ends at its start, over several growths.
TEST (OosGrowthSweepTest, BudgetedLapResumesAcrossGrowthsAndWrapsOnce)
{
  const int budget = 4;
  const int n_pages = 10;
  lap_budget_guard budget_guard (budget);

  VFID oos_vfid;
  std::vector<OID> oids;
  ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
  oos_test_reclaim_reset_side_map ();

  // The first lap ends at the last page, and the pages added later come after that position.
  std::vector<growth_result> growths;
  ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, 2 * n_pages, growths));
  std::vector<OID> added;
  for (int i = 0; i < 6; i++)
    {
      growth_result growth;
      ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
      ASSERT_TRUE (growth.allocated);
      ASSERT_TRUE (OID_GT (&growth.oid, &oids.back ()));
      added.push_back (growth.oid);
    }

  // Page 8 fills the set. The set refuses a page on each side of the start, so the file becomes unknown.
  const int pages_full = count_user_pages (oos_vfid);
  {
    emptied_limit_guard limit_guard (1);
    ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[8]));
    ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, added.back ()));
    ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[5]));
    ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 1U);
  }

  ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, 2 * pages_full, growths));
  EXPECT_TRUE (is_page_reused (growths, oids[8]));
  EXPECT_TRUE (is_page_reused (growths, added.back ())) << "the lap missed a page after its start";
  EXPECT_TRUE (is_page_reused (growths, oids[5])) << "the lap did not wrap";
  int n_examined = 0;
  for (const growth_result &growth : growths)
    {
      EXPECT_LE (growth.examined, budget + 1);	// the step, and the page taken from the set
      n_examined += growth.examined;
    }
  // Every data page once, and the three pages taken from the set.
  EXPECT_LE (n_examined, pages_full - 1 + count_allocated (growths) + 3) << "the lap wrapped more than once";

  remove_file_and_commit (oos_vfid);
}

// ADR-0012 decision 2: the lap ends at its start by VPID order, so it also ends when the page it started at is gone.
// No OOS code deallocates a page of a live file; the test does it directly.
TEST (OosGrowthSweepTest, LapEndsAtAStartPageThatNoLongerExists)
{
  const int n_pages = 10;
  VFID oos_vfid;
  std::vector<OID> oids;
  ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
  oos_test_reclaim_reset_side_map ();

  // One growth covers the file, because the default budget is larger. The last page is the start of the next lap.
  std::vector<growth_result> growths;
  ASSERT_NO_FATAL_FAILURE (grow_until_known (oos_vfid, 1, growths));
  ASSERT_EQ (growths.size (), 1U);
  ASSERT_EQ (growths[0].examined, n_pages);

  // The deallocated start page fills the set and stays there, so the set refuses page 3 and the file becomes unknown.
  emptied_limit_guard limit_guard (1);
  const VPID start_vpid = { oids.back ().pageid, oids.back ().volid };
  ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids.back ()));
  ASSERT_EQ (file_dealloc (thread_p, &oos_vfid, &start_vpid, FILE_OOS), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[3]));
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 1U);

  // The first growth checks the two pages after the start, wraps, and takes page 3 itself. The second one checks the
  // other pages before the start, and allocates. Each also tries the deallocated page in the set.
  growth_result growth;
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  EXPECT_EQ (growth.oid.pageid, oids[3].pageid);
  EXPECT_EQ (growth.examined, 1 + 2 + 4);
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  EXPECT_TRUE (growth.allocated);
  EXPECT_EQ (growth.steps, 1);
  EXPECT_EQ (growth.examined, 1 + 5);

  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  EXPECT_EQ (growth.steps, 0) << "the lap did not end at its start";

  remove_file_and_commit (oos_vfid);
}

// A page a step finds busy stays a candidate when the step ends at its budget.
TEST (OosGrowthSweepTest, BusyPageDuringBudgetedStepStaysCandidate)
{
  const int budget = 4;
  const int n_pages = 12;
  lap_budget_guard budget_guard (budget);

  VFID oos_vfid;
  std::vector<OID> oids;
  ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
  ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[0]));
  oos_test_reclaim_reset_side_map ();

  // The page is latched when the step checks it, and again when the growth tries the set after the step.
  oos_test_fail_next_reclaim_read_fix ();
  oos_test_fail_next_reclaim_write_fix ();
  growth_result growth;
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  EXPECT_TRUE (growth.allocated);
  EXPECT_EQ (growth.examined, budget + 1);
  EXPECT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 1U) << "the busy page left the set";

  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  EXPECT_EQ (growth.oid.pageid, oids[0].pageid) << "the busy page was stranded";
  EXPECT_EQ (growth.steps, 0);

  remove_file_and_commit (oos_vfid);
}

// An interrupt ends the INSERT, and the next growth resumes the lap at the page that the interrupted one did not
// finish.
TEST (OosGrowthSweepTest, InterruptDuringBudgetedLapKeepsProgress)
{
  const int budget = 4;
  const int n_pages = 12;
  lap_budget_guard budget_guard (budget);

  VFID oos_vfid;
  std::vector<OID> oids;
  ASSERT_NO_FATAL_FAILURE (create_file_with_full_pages (oos_vfid, oids, n_pages));
  ASSERT_NO_FATAL_FAILURE (empty_page_of (oos_vfid, oids[budget]));
  oos_test_reclaim_reset_side_map ();

  growth_result growth;
  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  ASSERT_TRUE (growth.allocated);
  ASSERT_EQ (growth.examined, budget);
  const int pages_before = count_user_pages (oos_vfid);

  simulate_hint_loss (oos_vfid);
  oos_test_fail_next_reclaim_read_fix (ER_INTERRUPTED);
  OID failed_oid = OID_INITIALIZER;
  EXPECT_EQ (insert_page_filling_record (oos_vfid, failed_oid), ER_INTERRUPTED);
  EXPECT_EQ (er_errid (), ER_INTERRUPTED);
  er_clear ();
  ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);
  EXPECT_EQ (count_user_pages (oos_vfid), pages_before) << "the interrupted growth allocated a page";

  ASSERT_NO_FATAL_FAILURE (grow_once (oos_vfid, growth));
  EXPECT_EQ (growth.steps, 1) << "the interrupt cleared the unknown mark";
  EXPECT_EQ (growth.oid.pageid, oids[budget].pageid) << "the lap passed the page it failed to check, or started over";

  remove_file_and_commit (oos_vfid);
}

// A page leaves the set under the latch it is taken with, so a growth after the set drained checks no
// page. A page that stayed in the set after its refill would cost every later growth a page fix.
TEST (OosGrowthSweepTest, ReusedPageLeavesTheSetAtOnce)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  OID oid1 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid1), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 1U);

  simulate_hint_loss (oos_vfid);
  OID oid2 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid2), NO_ERROR);
  ASSERT_EQ (oid2.pageid, oid1.pageid);
  EXPECT_EQ (oos_test_reclaim_emptied_count (oos_vfid), 0U) << "the reused page stayed in the set";

  simulate_hint_loss (oos_vfid);
  bridge_oos_debug_counters_reset ();
  OID oid3 = OID_INITIALIZER;
  ASSERT_EQ (insert_page_filling_record (oos_vfid, oid3), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 3);
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_examined_pages, 0ULL)
      << "a growth with no empty page checked a page";
  assert_value_intact (oid2);
  assert_value_intact (oid3);

  remove_file_and_commit (oos_vfid);
}

// An ANCHORED page keeps the slots of the chunks deleted from it, and with three or more of them a chunk of
// the maximum size no longer fits the empty page. The growth reinitializes the page and still reuses it.
TEST (OosGrowthSweepTest, EmptyPageWithDeadSlotsIsReinitializedForALargeChunk)
{
  VFID oos_vfid;
  ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

  std::vector<OID> small_oids (4, OID_INITIALIZER);
  for (OID &oid : small_oids)
    {
      ASSERT_EQ (insert_small_record (oos_vfid, oid), NO_ERROR);
      ASSERT_EQ (oid.pageid, small_oids[0].pageid) << "the scenario requires the small records to share a page";
    }
  for (const OID &oid : small_oids)
    {
      ASSERT_EQ (test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid), NO_ERROR);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_EQ (count_user_pages (oos_vfid), 2);

  /* A string of max_chunk - 1 characters stores exactly one chunk of the maximum size. */
  const std::string largest = test_oos_utils::make_repeated_pattern_string (bridge_oos_get_max_chunk_size_within_page ()
			      - 1);
  RECDES rec{};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (largest, rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free (&rec, recdes_free_data_area);

  simulate_hint_loss (oos_vfid);
  bridge_oos_debug_counters_reset ();
  OID large_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec, large_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 2) << "the empty page with dead slots was passed over and the file grew";
  ASSERT_EQ (large_oid.pageid, small_oids[0].pageid);
  EXPECT_EQ (bridge_oos_debug_counters_get ().reclaim_growth_reinit_pages, 1ULL);

  RECDES rec_out{};
  ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, large_oid, rec_out), NO_ERROR);
  EXPECT_STREQ (rec_out.data, largest.c_str ());
  recdes_free_data_area (&rec_out);

  /* The reinitialization is not part of the inserting transaction: its rollback leaves an empty OOS page that
   * the next growth reuses. */
  ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);
  simulate_hint_loss (oos_vfid);
  OID retry_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec, retry_oid), NO_ERROR);
  ASSERT_EQ (count_user_pages (oos_vfid), 2) << "the rollback undid the reinitialization and stranded the page";
  ASSERT_EQ (retry_oid.pageid, small_oids[0].pageid);

  remove_file_and_commit (oos_vfid);
}

// CBRD-28017: oos_find_best_page fixes the file's stats header before it looks for space. A failed fix
// (interrupt, query timeout, latch timeout, I/O error) must fail the INSERT with that error, not fall
// through to growth: the file must not grow, and the error must reach the caller.
//
// fail_refix fails the re-fix after the bestspace sync scan instead of the first fix: the first fix
// succeeds, the hints miss, and num_other_high_best forces the sync scan.
namespace
{
  void expect_header_fix_error_fails_insert (int injected_error, bool fail_refix = false)
  {
    VFID oos_vfid;
    ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

    OID live_oid = OID_INITIALIZER;
    ASSERT_EQ (insert_page_filling_record (oos_vfid, live_oid), NO_ERROR);
    ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
    ASSERT_EQ (count_user_pages (oos_vfid), 2);

    if (fail_refix)
      {
	simulate_hint_loss (oos_vfid, true);
      }

    er_clear ();
    oos_test_fail_next_find_best_page_header_fix (injected_error, fail_refix ? 1 : 0);
    OID failed_oid = OID_INITIALIZER;
    const int insert_error = insert_page_filling_record (oos_vfid, failed_oid);
    const int reported_error = er_errid ();
    er_clear ();
    // A search that never reached the armed fix leaves the hook armed; disarm it for later tests.
    oos_test_fail_next_find_best_page_header_fix (NO_ERROR);
    EXPECT_EQ (insert_error, injected_error) << "the header fix error did not reach the caller";
    EXPECT_EQ (reported_error, injected_error) << "the error area lost the header fix error";
    EXPECT_EQ (count_user_pages (oos_vfid), 2) << "a failed header fix fell through to growth";
    ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);

    // The fault was one-shot: the next INSERT finds the header and grows normally.
    OID retry_oid = OID_INITIALIZER;
    ASSERT_EQ (insert_page_filling_record (oos_vfid, retry_oid), NO_ERROR);
    ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
    ASSERT_EQ (count_user_pages (oos_vfid), 3);
    assert_value_intact (live_oid);
    assert_value_intact (retry_oid);

    remove_file_and_commit (oos_vfid);
  }
} // namespace

TEST (OosGrowthSweepTest, HeaderFixInterruptFailsInsertWithoutGrowth)
{
  expect_header_fix_error_fails_insert (ER_INTERRUPTED);
}

TEST (OosGrowthSweepTest, HeaderFixLatchTimeoutFailsInsertWithoutGrowth)
{
  expect_header_fix_error_fails_insert (ER_PAGE_LATCH_TIMEDOUT);
}

TEST (OosGrowthSweepTest, HeaderFixGenericErrorFailsInsertWithoutGrowth)
{
  expect_header_fix_error_fails_insert (ER_GENERIC_ERROR);
}

TEST (OosGrowthSweepTest, HeaderRefixInterruptFailsInsertWithoutGrowth)
{
  expect_header_fix_error_fails_insert (ER_INTERRUPTED, true);
}

TEST (OosGrowthSweepTest, HeaderRefixLatchTimeoutFailsInsertWithoutGrowth)
{
  expect_header_fix_error_fails_insert (ER_PAGE_LATCH_TIMEDOUT, true);
}

int main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerEnv());
  ::testing::GTEST_FLAG (break_on_failure) = true;

  oos_log::oos_log_set_level (oos_log::OosLogLevel::INFO);
  test_oos_log_set_level (test_oos_log::TestOosLogLevel::INFO);
  return RUN_ALL_TESTS();
}
