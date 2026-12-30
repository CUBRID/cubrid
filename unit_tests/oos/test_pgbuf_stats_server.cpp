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
 * test_pgbuf_stats_server.cpp - SERVER_MODE unit tests for page buffer statistics semantics (CBRD-27266)
 */

#include "test_oos_server_common.hpp"

#include <fcntl.h>
#include <unistd.h>
#include <vector>

#include "double_write_buffer.hpp"
#include "file_io.h"
#include "perf_monitor.h"
#include "scope_exit.hpp"

/* bridge functions in src/storage/page_buffer.c */
int bridge_pgbuf_flush_unlatched_page (THREAD_ENTRY *thread_p, PAGE_PTR pgptr);
int bridge_pgbuf_scan_victim_candidate_pages (void);
bool bridge_pgbuf_test_toggle_lru3_victim_flags (THREAD_ENTRY *thread_p, PAGE_PTR pgptr, int set_flags,
    int clear_flags);

namespace
{
  constexpr int PGBUF_TEST_BCB_DIRTY_FLAG = static_cast<int> (0x80000000);
  constexpr int PGBUF_TEST_BCB_FLUSHING_TO_DISK_FLAG = static_cast<int> (0x40000000);
  constexpr int PGBUF_TEST_BCB_VICTIM_DIRECT_FLAG = static_cast<int> (0x20000000);

  class perf_watch_guard
  {
    public:
      explicit perf_watch_guard (THREAD_ENTRY *entry)
	: m_entry (entry)
      {
	perfmon_start_watch (m_entry);
      }

      ~perf_watch_guard ()
      {
	perfmon_stop_watch (m_entry);
      }

      perf_watch_guard (const perf_watch_guard &) = delete;
      perf_watch_guard &operator= (const perf_watch_guard &) = delete;

    private:
      THREAD_ENTRY *m_entry;
  };

  UINT64
  read_global_stat (PERF_STAT_ID psid)
  {
    const int offset = pstat_Metadata[psid].start_offset;
    return ATOMIC_INC_64 (& (pstat_Global.global_stats[offset]), 0ULL);
  }

  UINT64
  read_tran_stat (PERF_STAT_ID psid)
  {
    return perfmon_get_from_statistic (thread_p, psid);
  }

  UINT64
  peek_victim_candidates ()
  {
    UINT64 fixed, dirty, lru1, lru2, lru3, victim_candidates, avoid_dealloc, avoid_victim, private_quota, private_cnt;
    UINT64 waiter_high, waiter_med, waiter_low, lfcq_big_prv, lfcq_prv, lfcq_shr;

    pgbuf_peek_stats (&fixed, &dirty, &lru1, &lru2, &lru3, &victim_candidates, &avoid_dealloc, &avoid_victim,
		      &private_quota, &private_cnt, &waiter_high, &waiter_med, &waiter_low, &lfcq_big_prv, &lfcq_prv,
		      &lfcq_shr);
    return victim_candidates;
  }

  /* makes writes to a volume fail while alive; reads still succeed */
  class read_only_volume
  {
    public:
      explicit read_only_volume (VOLID volid)
	: m_fd (fileio_get_volume_descriptor (volid))
      {
	const char *label = fileio_get_volume_label (volid, PEEK);
	if (m_fd < 0 || label == NULL)
	  {
	    return;
	  }

	const int read_only_fd = open (label, O_RDONLY);
	if (read_only_fd < 0)
	  {
	    return;
	  }
	m_saved_fd = dup (m_fd);
	m_is_ready = m_saved_fd >= 0 && dup2 (read_only_fd, m_fd) == m_fd;
	close (read_only_fd);
      }

      ~read_only_volume ()
      {
	restore ();
      }

      void restore ()
      {
	if (m_is_ready)
	  {
	    (void) dup2 (m_saved_fd, m_fd);
	    m_is_ready = false;
	  }
	if (m_saved_fd >= 0)
	  {
	    close (m_saved_fd);
	    m_saved_fd = -1;
	  }
      }

      read_only_volume (const read_only_volume &) = delete;
      read_only_volume &operator= (const read_only_volume &) = delete;

      bool is_ready () const
      {
	return m_is_ready;
      }

    private:
      int m_fd;
      int m_saved_fd = -1;
      bool m_is_ready = false;
  };

  void
  dirty_existing_page (const VPID &vpid)
  {
    PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
    ASSERT_NE (page, nullptr);
    pgbuf_set_dirty (thread_p, page, FREE);
  }

  void
  set_dirty_and_unfix (PAGE_PTR page)
  {
    pgbuf_set_dirty (thread_p, page, DONT_FREE);
    pgbuf_unfix (thread_p, page);
  }
}

class PgbufStatsNoDwb : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      ASSERT_FALSE (dwb_is_created ()) << "run with CUBRID_DOUBLE_WRITE_BUFFER_SIZE=0";
      ASSERT_EQ (oos_create_file (thread_p, m_vfid), NO_ERROR);
    }

    VFID m_vfid;
};

/* Item F: non-DWB write failure must not increment PSTAT_PB_NUM_IOWRITES or PSTAT_PB_FLUSH_PAGE_FLUSHED;
 * subsequent successful write increments both even under default extended_statistics_activation. */
TEST_F (PgbufStatsNoDwb, FailedWriteDoesNotIncrementIoWritesOrLogicalWrites)
{
  VPID vpid;
  PAGE_TYPE ptype = PAGE_OOS;
  PAGE_PTR page = nullptr;
  ASSERT_EQ (file_alloc (thread_p, &m_vfid, file_init_page_type, &ptype, &vpid, &page), NO_ERROR);
  set_dirty_and_unfix (page);

  perf_watch_guard watch (thread_p);
  const UINT64 iowrites_before = read_tran_stat (PSTAT_PB_NUM_IOWRITES);
  const UINT64 writes_before = read_tran_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED);

  read_only_volume read_only (vpid.volid);
  ASSERT_TRUE (read_only.is_ready ());

  const int flush_err = bridge_pgbuf_flush_unlatched_page (thread_p, page);
  EXPECT_NE (flush_err, NO_ERROR);
  er_clear ();
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_IOWRITES), iowrites_before);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED), writes_before);

  read_only.restore ();
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page), NO_ERROR);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_IOWRITES) - iowrites_before, 1ULL);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED) - writes_before, 1ULL);
}

/* Item G: failed read must not increment PSTAT_PB_NUM_IOREADS or PSTAT_PB_NUM_FETCHES;
 * subsequent successful read increments both by 1. */
TEST_F (PgbufStatsNoDwb, FailedReadDoesNotIncrementIoReadsOrFetches)
{
  VPID vpid;
  PAGE_TYPE ptype = PAGE_OOS;
  PAGE_PTR page = nullptr;
  ASSERT_EQ (file_alloc (thread_p, &m_vfid, file_init_page_type, &ptype, &vpid, &page), NO_ERROR);
  set_dirty_and_unfix (page);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page), NO_ERROR);

  page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
  ASSERT_NE (page, nullptr);
  ASSERT_EQ (pgbuf_invalidate (thread_p, page), NO_ERROR);

  scope_exit clear_failures ([] ()
  {
    pgbuf_test_clear_read_failures ();
  });
  pgbuf_test_fail_reads_of_page (&vpid);

  perf_watch_guard watch (thread_p);
  const UINT64 ioreads_before = read_tran_stat (PSTAT_PB_NUM_IOREADS);
  const UINT64 fetches_before = read_tran_stat (PSTAT_PB_NUM_FETCHES);

  PAGE_PTR failed_page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  EXPECT_EQ (failed_page, nullptr);
  er_clear ();
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_IOREADS), ioreads_before);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_FETCHES), fetches_before);

  pgbuf_test_clear_read_failures ();
  PAGE_PTR ok_page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  ASSERT_NE (ok_page, nullptr);
  pgbuf_unfix_and_init (thread_p, ok_page);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_IOREADS) - ioreads_before, 1ULL);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_FETCHES) - fetches_before, 1ULL);
}

class PgbufStatsDwb : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      ASSERT_TRUE (dwb_is_created ()) << "run with default DWB enabled";
      ASSERT_EQ (oos_create_file (thread_p, m_vfid), NO_ERROR);
    }

    VFID m_vfid;
};

/* Item H: DWB block flush, same-VPID deduplication, temp-volume 1:1 bypass, and Option A DWB memory read. */
TEST_F (PgbufStatsDwb, DwbFlushDeduplicationAndTempBypass)
{
  bool all_sync = false;
  ASSERT_EQ (dwb_flush_force (thread_p, &all_sync), NO_ERROR);

  VPID vpid1, vpid2;
  PAGE_TYPE ptype = PAGE_OOS;
  PAGE_PTR page1 = nullptr, page2 = nullptr;
  ASSERT_EQ (file_alloc (thread_p, &m_vfid, file_init_page_type, &ptype, &vpid1, &page1), NO_ERROR);
  set_dirty_and_unfix (page1);
  ASSERT_EQ (file_alloc (thread_p, &m_vfid, file_init_page_type, &ptype, &vpid2, &page2), NO_ERROR);
  set_dirty_and_unfix (page2);

  perf_watch_guard watch (thread_p);

  /* 1. Single permanent page flush into DWB: logical write increments immediately; DWB block not full yet. */
  const UINT64 writes_0 = read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED);
  const UINT64 iowrites_0 = read_global_stat (PSTAT_PB_NUM_IOWRITES);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page1), NO_ERROR);
  EXPECT_EQ (read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED) - writes_0, 1ULL);

  ASSERT_EQ (dwb_flush_force (thread_p, &all_sync), NO_ERROR);
  const UINT64 single_block_iowrites = read_global_stat (PSTAT_PB_NUM_IOWRITES) - iowrites_0;
  EXPECT_GE (single_block_iowrites, 2ULL);

  /* 2. Duplicate same-VPID flushes before block flush: 2 logical flushes, same physical iowrites as 1 unique page. */
  const UINT64 writes_1 = read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED);
  const UINT64 iowrites_1 = read_global_stat (PSTAT_PB_NUM_IOWRITES);
  dirty_existing_page (vpid1);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page1), NO_ERROR);
  dirty_existing_page (vpid1);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page1), NO_ERROR);
  EXPECT_EQ (read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED) - writes_1, 2ULL);

  ASSERT_EQ (dwb_flush_force (thread_p, &all_sync), NO_ERROR);
  const UINT64 dup_block_iowrites = read_global_stat (PSTAT_PB_NUM_IOWRITES) - iowrites_1;
  EXPECT_EQ (dup_block_iowrites, single_block_iowrites);

  /* 3. Two distinct permanent pages flushed: physical iowrites adds exactly 1 more original-volume write. */
  const UINT64 writes_2 = read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED);
  const UINT64 iowrites_2 = read_global_stat (PSTAT_PB_NUM_IOWRITES);
  dirty_existing_page (vpid1);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page1), NO_ERROR);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page2), NO_ERROR);
  EXPECT_EQ (read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED) - writes_2, 2ULL);

  ASSERT_EQ (dwb_flush_force (thread_p, &all_sync), NO_ERROR);
  EXPECT_EQ (read_global_stat (PSTAT_PB_NUM_IOWRITES) - iowrites_2, single_block_iowrites + 1ULL);

  /* 4. Option A: DWB memory copy on non-resident page counts as page-buffer miss (ioreads +1, file_ioreads +0). */
  dirty_existing_page (vpid1);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page1), NO_ERROR);
  PAGE_PTR clean_p1 = pgbuf_fix (thread_p, &vpid1, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
  ASSERT_NE (clean_p1, nullptr);
  ASSERT_EQ (pgbuf_invalidate (thread_p, clean_p1), NO_ERROR);

  const UINT64 file_ioreads_before = read_tran_stat (PSTAT_FILE_NUM_IOREADS);
  const UINT64 pb_ioreads_before = read_tran_stat (PSTAT_PB_NUM_IOREADS);
  const UINT64 pb_fetches_before = read_tran_stat (PSTAT_PB_NUM_FETCHES);
  PAGE_PTR dwb_hit = pgbuf_fix (thread_p, &vpid1, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  ASSERT_NE (dwb_hit, nullptr);
  pgbuf_unfix_and_init (thread_p, dwb_hit);
  EXPECT_EQ (read_tran_stat (PSTAT_FILE_NUM_IOREADS) - file_ioreads_before, 0ULL);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_IOREADS) - pb_ioreads_before, 1ULL);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_FETCHES) - pb_fetches_before, 1ULL);
  ASSERT_EQ (dwb_flush_force (thread_p, &all_sync), NO_ERROR);

  /* 5. Temp volume bypasses DWB: immediate 1:1 logical flush and physical iowrite. */
  VFID temp_vfid;
  ASSERT_EQ (file_create_temp (thread_p, 1, &temp_vfid), NO_ERROR);
  scope_exit destroy_temp ([&temp_vfid] ()
  {
    (void) file_temp_retire (thread_p, &temp_vfid);
  });
  VPID temp_vpid;
  PAGE_PTR temp_page = nullptr;
  PAGE_TYPE area_type = PAGE_AREA;
  ASSERT_EQ (file_alloc (thread_p, &temp_vfid, file_init_temp_page_type, &area_type, &temp_vpid, &temp_page), NO_ERROR);
  set_dirty_and_unfix (temp_page);

  const UINT64 temp_writes_before = read_tran_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED);
  const UINT64 temp_iowrites_before = read_tran_stat (PSTAT_PB_NUM_IOWRITES);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, temp_page), NO_ERROR);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED) - temp_writes_before, 1ULL);
  EXPECT_EQ (read_tran_stat (PSTAT_PB_NUM_IOWRITES) - temp_iowrites_before, 1ULL);
}

/* Item I: SHOW Victim_candidate_pages matches pgbuf_peek_stats() victim_candidates across invalidation flags. */
TEST_F (PgbufStatsDwb, ShowVictimCandidateMatchesPeekStatsAcrossFlags)
{
  /* Allocate a small batch and unfix at LRU bottom so pages enter LRU3. */
  constexpr int kPages = 16;
  std::vector<PAGE_PTR> pages (kPages, nullptr);
  PAGE_TYPE ptype = PAGE_OOS;

  for (int i = 0; i < kPages; i++)
    {
      VPID vpid;
      ASSERT_EQ (file_alloc (thread_p, &m_vfid, file_init_page_type, &ptype, &vpid, &pages[i]), NO_ERROR);
      pgbuf_set_dirty (thread_p, pages[i], DONT_FREE);
      pgbuf_mark_page_for_lru_bottom (thread_p, pages[i]);
      pgbuf_unfix (thread_p, pages[i]);
      ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, pages[i]), NO_ERROR);
    }

  PAGE_PTR target = nullptr;
  for (int i = 0; i < kPages; i++)
    {
      if (bridge_pgbuf_test_toggle_lru3_victim_flags (thread_p, pages[i], 0, 0))
	{
	  target = pages[i];
	  break;
	}
    }
  ASSERT_NE (target, nullptr) << "failed to place a clean page in LRU3";

  int held_flag = 0;
  scope_exit restore_flag ([&] ()
  {
    if (held_flag != 0)
      {
	(void) bridge_pgbuf_test_toggle_lru3_victim_flags (thread_p, target, 0, held_flag);
      }
  });

  const UINT64 base_peek = peek_victim_candidates ();
  const int base_show = bridge_pgbuf_scan_victim_candidate_pages ();
  EXPECT_EQ (static_cast<UINT64> (base_show), base_peek);
  EXPECT_GE (base_show, 1);

  /* Setting FLUSHING_TO_DISK_FLAG removes target from both SHOW and peek victim candidates. */
  ASSERT_TRUE (bridge_pgbuf_test_toggle_lru3_victim_flags (thread_p, target, PGBUF_TEST_BCB_FLUSHING_TO_DISK_FLAG, 0));
  held_flag = PGBUF_TEST_BCB_FLUSHING_TO_DISK_FLAG;
  EXPECT_EQ (static_cast<UINT64> (bridge_pgbuf_scan_victim_candidate_pages ()), peek_victim_candidates ());
  EXPECT_EQ (bridge_pgbuf_scan_victim_candidate_pages (), base_show - 1);

  /* Switching to VICTIM_DIRECT_FLAG keeps target excluded in both. */
  ASSERT_TRUE (bridge_pgbuf_test_toggle_lru3_victim_flags (thread_p, target, PGBUF_TEST_BCB_VICTIM_DIRECT_FLAG,
	       PGBUF_TEST_BCB_FLUSHING_TO_DISK_FLAG));
  held_flag = PGBUF_TEST_BCB_VICTIM_DIRECT_FLAG;
  EXPECT_EQ (static_cast<UINT64> (bridge_pgbuf_scan_victim_candidate_pages ()), peek_victim_candidates ());
  EXPECT_EQ (bridge_pgbuf_scan_victim_candidate_pages (), base_show - 1);

  /* Switching to DIRTY_FLAG also keeps target excluded in both (previously SHOW counted dirty LRU3!). */
  ASSERT_TRUE (bridge_pgbuf_test_toggle_lru3_victim_flags (thread_p, target, PGBUF_TEST_BCB_DIRTY_FLAG,
	       PGBUF_TEST_BCB_VICTIM_DIRECT_FLAG));
  held_flag = PGBUF_TEST_BCB_DIRTY_FLAG;
  EXPECT_EQ (static_cast<UINT64> (bridge_pgbuf_scan_victim_candidate_pages ()), peek_victim_candidates ());
  EXPECT_EQ (bridge_pgbuf_scan_victim_candidate_pages (), base_show - 1);

  /* Clearing DIRTY_FLAG restores target as a valid victim candidate in both. */
  ASSERT_TRUE (bridge_pgbuf_test_toggle_lru3_victim_flags (thread_p, target, 0, PGBUF_TEST_BCB_DIRTY_FLAG));
  held_flag = 0;
  EXPECT_EQ (static_cast<UINT64> (bridge_pgbuf_scan_victim_candidate_pages ()), peek_victim_candidates ());
  EXPECT_EQ (bridge_pgbuf_scan_victim_candidate_pages (), base_show);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerModeEnv ());
  return RUN_ALL_TESTS ();
}
