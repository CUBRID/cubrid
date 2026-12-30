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
 * test_pgbuf_stats.cpp - SA_MODE unit tests for page buffer statistics semantics (CBRD-27266)
 */

#include "test_oos_common.hpp"

#include "double_write_buffer.hpp"
#include "file_manager.h"
#include "perf_monitor.h"
#include "scope_exit.hpp"

/* bridge function in src/storage/page_buffer.c */
int bridge_pgbuf_flush_unlatched_page (THREAD_ENTRY *thread_p, PAGE_PTR pgptr);

namespace
{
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
}

class PgbufStatsSaMode : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      ASSERT_TRUE (dwb_is_created ()) << "run with default DWB enabled";
      ASSERT_EQ (oos_create_file (thread_p, m_vfid), NO_ERROR);
    }

    VFID m_vfid;
};

/* SA_MODE verification: logical flush without PB_VICTIMIZATION flag, DWB deduplication, temp bypass, and read fail. */
TEST_F (PgbufStatsSaMode, LogicalPhysicalAndFailedReadAccounting)
{
  bool all_sync = false;
  ASSERT_EQ (dwb_flush_force (thread_p, &all_sync), NO_ERROR);

  VPID vpid;
  PAGE_TYPE ptype = PAGE_OOS;
  PAGE_PTR page = nullptr;
  ASSERT_EQ (file_alloc (thread_p, &m_vfid, file_init_page_type, &ptype, &vpid, &page), NO_ERROR);
  pgbuf_set_dirty (thread_p, page, DONT_FREE);
  pgbuf_unfix (thread_p, page);

  perf_watch_guard watch (thread_p);

  const UINT64 writes_0 = read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED);
  const UINT64 iowrites_0 = read_global_stat (PSTAT_PB_NUM_IOWRITES);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, page), NO_ERROR);
  EXPECT_EQ (read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED) - writes_0, 1ULL);

  ASSERT_EQ (dwb_flush_force (thread_p, &all_sync), NO_ERROR);
  const UINT64 single_iowrites = read_global_stat (PSTAT_PB_NUM_IOWRITES) - iowrites_0;
  EXPECT_GE (single_iowrites, 2ULL);

  /* Duplicate same-VPID flush before dwb_flush_force */
  const UINT64 writes_1 = read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED);
  const UINT64 iowrites_1 = read_global_stat (PSTAT_PB_NUM_IOWRITES);
  for (int i = 0; i < 2; i++)
    {
      PAGE_PTR p = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
      ASSERT_NE (p, nullptr);
      pgbuf_set_dirty (thread_p, p, DONT_FREE);
      pgbuf_unfix (thread_p, p);
      ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, p), NO_ERROR);
    }
  EXPECT_EQ (read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED) - writes_1, 2ULL);
  ASSERT_EQ (dwb_flush_force (thread_p, &all_sync), NO_ERROR);
  EXPECT_EQ (read_global_stat (PSTAT_PB_NUM_IOWRITES) - iowrites_1, single_iowrites);

  /* Temp volume 1:1 bypass */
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
  pgbuf_set_dirty (thread_p, temp_page, DONT_FREE);
  pgbuf_unfix (thread_p, temp_page);

  const UINT64 temp_writes_before = read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED);
  const UINT64 temp_iowrites_before = read_global_stat (PSTAT_PB_NUM_IOWRITES);
  ASSERT_EQ (bridge_pgbuf_flush_unlatched_page (thread_p, temp_page), NO_ERROR);
  EXPECT_EQ (read_global_stat (PSTAT_PB_FLUSH_PAGE_FLUSHED) - temp_writes_before, 1ULL);
  EXPECT_EQ (read_global_stat (PSTAT_PB_NUM_IOWRITES) - temp_iowrites_before, 1ULL);

  /* Failed read must not increment PSTAT_PB_NUM_IOREADS or PSTAT_PB_NUM_FETCHES */
  PAGE_PTR clean_p = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
  ASSERT_NE (clean_p, nullptr);
  ASSERT_EQ (pgbuf_invalidate (thread_p, clean_p), NO_ERROR);

  scope_exit clear_failures ([] ()
  {
    pgbuf_test_clear_read_failures ();
  });
  pgbuf_test_fail_reads_of_page (&vpid);

  const UINT64 ioreads_before = read_global_stat (PSTAT_PB_NUM_IOREADS);
  const UINT64 fetches_before = read_global_stat (PSTAT_PB_NUM_FETCHES);
  EXPECT_EQ (pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH), nullptr);
  er_clear ();
  EXPECT_EQ (read_global_stat (PSTAT_PB_NUM_IOREADS), ioreads_before);
  EXPECT_EQ (read_global_stat (PSTAT_PB_NUM_FETCHES), fetches_before);

  pgbuf_test_clear_read_failures ();
  PAGE_PTR ok_p = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  ASSERT_NE (ok_p, nullptr);
  pgbuf_unfix_and_init (thread_p, ok_p);
  EXPECT_EQ (read_global_stat (PSTAT_PB_NUM_IOREADS) - ioreads_before, 1ULL);
  EXPECT_EQ (read_global_stat (PSTAT_PB_NUM_FETCHES) - fetches_before, 1ULL);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerEnv ());
  return RUN_ALL_TESTS ();
}
