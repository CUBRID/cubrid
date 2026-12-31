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
 * test_oos_vacuum_retry_filter.cpp - Pure-logic tests for vacuum_oos_retry_filter (CBRD-28819)
 */

#include "gtest/gtest.h"

#include "vacuum_oos_retry_filter.hpp"

namespace
{
  VFID
  make_vfid (VOLID volid, FILEID fileid)
  {
    VFID vfid;
    vfid.volid = volid;
    vfid.fileid = fileid;
    return vfid;
  }

  cubmem::vector<VFID>
  make_heaps (std::initializer_list<VFID> init = {})
  {
    return cubmem::vector<VFID> (shmem_heap_id_unlimited (SHMEM_ID_VACUUM), init);
  }
}

TEST (OosVacuumRetryFilter, UntrackedBlockReturnsFalse)
{
  vacuum_oos_retry_filter filter;
  cubmem::vector<VFID> out = make_heaps ({ make_vfid (0, 10) });

  EXPECT_EQ (filter.tracked_block_count (), 0U);
  EXPECT_FALSE (filter.get_heaps (100, out));
  EXPECT_TRUE (out.empty ());
}

TEST (OosVacuumRetryFilter, AddHeapRejectsNullDeduplicatesAndEnforcesCap)
{
  cubmem::vector<VFID> heaps = make_heaps ();
  VFID null_vfid = VFID_INITIALIZER;
  VFID_SET_NULL (&null_vfid);

  EXPECT_FALSE (vacuum_oos_retry_filter::add_heap (heaps, null_vfid));
  EXPECT_TRUE (heaps.empty ());

  const VFID h1 = make_vfid (0, 101);
  EXPECT_TRUE (vacuum_oos_retry_filter::add_heap (heaps, h1));
  EXPECT_TRUE (vacuum_oos_retry_filter::add_heap (heaps, h1));
  EXPECT_EQ (heaps.size (), 1U);

  for (FILEID id = 102; heaps.size () < vacuum_oos_retry_filter::MAX_HEAPS_PER_BLOCK; id++)
    {
      EXPECT_TRUE (vacuum_oos_retry_filter::add_heap (heaps, make_vfid (0, id)));
    }
  EXPECT_EQ (heaps.size (), vacuum_oos_retry_filter::MAX_HEAPS_PER_BLOCK);
  EXPECT_TRUE (vacuum_oos_retry_filter::add_heap (heaps, h1));
  EXPECT_FALSE (vacuum_oos_retry_filter::add_heap (heaps, make_vfid (0, 9999)));
  EXPECT_EQ (heaps.size (), vacuum_oos_retry_filter::MAX_HEAPS_PER_BLOCK);
}

TEST (OosVacuumRetryFilter, OnDeferredStoresAndContainsMatchesOnlyDeferredHeaps)
{
  vacuum_oos_retry_filter filter;
  const VFID h1 = make_vfid (0, 10);
  const VFID h2 = make_vfid (1, 20);
  const VFID h3 = make_vfid (0, 30);
  VFID null_vfid = VFID_INITIALIZER;
  VFID_SET_NULL (&null_vfid);

  cubmem::vector<VFID> deferred = make_heaps ();
  ASSERT_TRUE (vacuum_oos_retry_filter::add_heap (deferred, h1));
  ASSERT_TRUE (vacuum_oos_retry_filter::add_heap (deferred, h2));

  filter.on_deferred (42, std::move (deferred));
  EXPECT_EQ (filter.tracked_block_count (), 1U);

  cubmem::vector<VFID> got = make_heaps ({ make_vfid (0, 999) });
  ASSERT_TRUE (filter.get_heaps (42, got));
  EXPECT_EQ (got.size (), 2U);
  EXPECT_FALSE (vacuum_oos_retry_filter::contains (got, make_vfid (0, 999)));
  EXPECT_TRUE (vacuum_oos_retry_filter::contains (got, h1));
  EXPECT_TRUE (vacuum_oos_retry_filter::contains (got, h2));
  EXPECT_FALSE (vacuum_oos_retry_filter::contains (got, h3));
  EXPECT_FALSE (vacuum_oos_retry_filter::contains (got, null_vfid));
}

TEST (OosVacuumRetryFilter, ProgressiveNarrowingReplacesInPlaceAndOnVacuumedErases)
{
  vacuum_oos_retry_filter filter;
  const VFID h1 = make_vfid (0, 10);
  const VFID h2 = make_vfid (0, 20);

  filter.on_deferred (7, make_heaps ({ h1, h2 }));
  filter.on_deferred (7, make_heaps ({ h2 }));

  cubmem::vector<VFID> got = make_heaps ();
  ASSERT_TRUE (filter.get_heaps (7, got));
  ASSERT_EQ (got.size (), 1U);
  EXPECT_TRUE (VFID_EQ (&got[0], &h2));

  filter.on_vacuumed (777);
  EXPECT_EQ (filter.tracked_block_count (), 1U);
  ASSERT_TRUE (filter.get_heaps (7, got));

  filter.on_vacuumed (7);
  EXPECT_EQ (filter.tracked_block_count (), 0U);
  EXPECT_FALSE (filter.get_heaps (7, got));
}

TEST (OosVacuumRetryFilter, InvalidOnDeferredDoesNotOverwriteExistingOrTrackNewBlock)
{
  vacuum_oos_retry_filter filter;
  const VFID h1 = make_vfid (0, 10);
  VFID null_vfid = VFID_INITIALIZER;
  VFID_SET_NULL (&null_vfid);

  cubmem::vector<VFID> over_cap = make_heaps ();
  for (FILEID id = 1; over_cap.size () <= vacuum_oos_retry_filter::MAX_HEAPS_PER_BLOCK; id++)
    {
      over_cap.push_back (make_vfid (0, id));
    }
  ASSERT_GT (over_cap.size (), vacuum_oos_retry_filter::MAX_HEAPS_PER_BLOCK);

  filter.on_deferred (10, make_heaps ({}));
  filter.on_deferred (11, make_heaps ({ h1, null_vfid }));
  filter.on_deferred (12, cubmem::vector<VFID> (over_cap));
  EXPECT_EQ (filter.tracked_block_count (), 0U);

  cubmem::vector<VFID> got = make_heaps ();
  EXPECT_FALSE (filter.get_heaps (10, got));
  EXPECT_FALSE (filter.get_heaps (11, got));
  EXPECT_FALSE (filter.get_heaps (12, got));

  filter.on_deferred (9, make_heaps ({ h1 }));
  filter.on_deferred (9, make_heaps ({}));
  filter.on_deferred (9, make_heaps ({ h1, null_vfid }));
  filter.on_deferred (9, std::move (over_cap));
  EXPECT_EQ (filter.tracked_block_count (), 1U);

  ASSERT_TRUE (filter.get_heaps (9, got));
  ASSERT_EQ (got.size (), 1U);
  EXPECT_TRUE (VFID_EQ (&got[0], &h1));
}

TEST (OosVacuumRetryFilter, ClearDropsAllTrackedBlocks)
{
  vacuum_oos_retry_filter filter;
  filter.on_deferred (1, make_heaps ({ make_vfid (0, 10) }));
  filter.on_deferred (2, make_heaps ({ make_vfid (0, 20) }));
  EXPECT_EQ (filter.tracked_block_count (), 2U);

  filter.clear ();
  EXPECT_EQ (filter.tracked_block_count (), 0U);

  cubmem::vector<VFID> got = make_heaps ();
  EXPECT_FALSE (filter.get_heaps (1, got));
  EXPECT_FALSE (filter.get_heaps (2, got));
}

TEST (OosVacuumRetryFilter, MaxTrackedBlocksCapFallsBackSafely)
{
  vacuum_oos_retry_filter filter;
  const VFID h1 = make_vfid (0, 10);

  for (vacuum_oos_retry_filter::blockid_type b = 0;
       b < static_cast<vacuum_oos_retry_filter::blockid_type> (vacuum_oos_retry_filter::MAX_TRACKED_BLOCKS); b++)
    {
      filter.on_deferred (b, make_heaps ({ h1 }));
    }
  EXPECT_EQ (filter.tracked_block_count (), vacuum_oos_retry_filter::MAX_TRACKED_BLOCKS);

  /* A new block past MAX_TRACKED_BLOCKS is left untracked so it falls back to full-block rerun. */
  const vacuum_oos_retry_filter::blockid_type overflow_block =
	  static_cast<vacuum_oos_retry_filter::blockid_type> (vacuum_oos_retry_filter::MAX_TRACKED_BLOCKS);
  filter.on_deferred (overflow_block, make_heaps ({ h1 }));
  EXPECT_EQ (filter.tracked_block_count (), vacuum_oos_retry_filter::MAX_TRACKED_BLOCKS);

  cubmem::vector<VFID> got = make_heaps ();
  EXPECT_FALSE (filter.get_heaps (overflow_block, got));

  /* Existing tracked blocks can still narrow in place even when at capacity. */
  const VFID h2 = make_vfid (0, 20);
  filter.on_deferred (0, make_heaps ({ h2 }));
  ASSERT_TRUE (filter.get_heaps (0, got));
  ASSERT_EQ (got.size (), 1U);
  EXPECT_TRUE (VFID_EQ (&got[0], &h2));
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
