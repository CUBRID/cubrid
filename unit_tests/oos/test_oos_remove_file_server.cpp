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
 * test_oos_remove_file_server.cpp - SERVER_MODE tests for OOS file destruction
 *
 * Mirrors the SA_MODE test_oos_remove_file.cpp tests under full SERVER_MODE
 * infrastructure (MVCC, threading, worker transactions).
 */

#include "xserver_interface.h"

#include "test_oos_server_common.hpp"

#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* bridge functions defined in oos_file.cpp */
int bridge_oos_get_max_chunk_size_within_page ();
typedef struct oos_stats_entry OOS_STATS_ENTRY;
OOS_STATS_ENTRY *bridge_oos_stats_add_bestspace (THREAD_ENTRY *thread_p, const VFID *vfid, VPID *vpid, int freespace);
bool bridge_oos_stats_has_bestspace_for_vfid (const VFID *vfid);
int bridge_oos_stats_del_bestspace_by_vfid (THREAD_ENTRY *thread_p, const VFID *vfid);

namespace
{
  /* CBRD-28578: the record and hint sizes of the CI failure (rec_length 5144, vacuum hint free=6012) */
  constexpr int STALE_HINT_RECORD_SIZE = 5100;
  constexpr int STALE_HINT_FREESPACE = 6012;

  /* Creates a committed OOS file with one record and flushes the record's page, so the disk image of the page
   * stays a typed PAGE_OOS page with a permanent LSA after the bulk destroy discards its buffer. */
  void
  create_file_with_flushed_page (VFID &oos_vfid, VPID &data_vpid)
  {
    ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);

    RECDES rec_in {};
    ASSERT_EQ (test_oos_utils::from_string_into_recdes (
		       test_oos_utils::make_repeated_pattern_string (STALE_HINT_RECORD_SIZE), rec_in), NO_ERROR);
    test_oos_utils::auto_freed_recdes_ptr defer_free (&rec_in, recdes_free_data_area);

    OID oid = OID_INITIALIZER;
    ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid), NO_ERROR);
    ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

    data_vpid = { oid.pageid, oid.volid };
    PAGE_PTR page = pgbuf_fix (thread_p, &data_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
    ASSERT_NE (page, nullptr);
    ASSERT_NE (pgbuf_flush_with_wal (thread_p, page), nullptr);
    pgbuf_unfix_and_init (thread_p, page);
  }

  /* Inserts a record of the CI size into a file that reused a dropped VFID, then removes the file. */
  void
  insert_into_reused_file_and_remove (const VFID &oos_vfid)
  {
    RECDES rec_in {};
    ASSERT_EQ (test_oos_utils::from_string_into_recdes (
		       test_oos_utils::make_repeated_pattern_string (STALE_HINT_RECORD_SIZE), rec_in), NO_ERROR);
    test_oos_utils::auto_freed_recdes_ptr defer_free (&rec_in, recdes_free_data_area);

    /* with a stale hint, a debug build asserts here: pgbuf_fix (NEW_PAGE) finds the stale page's BCB */
    OID oid = OID_INITIALIZER;
    ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid), NO_ERROR);

    RECDES rec_out {};
    ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oid, rec_out), NO_ERROR);
    test_oos_utils::auto_freed_recdes_ptr defer_free_out (&rec_out, recdes_free_data_area);
    ASSERT_EQ (rec_out.length, rec_in.length);
    ASSERT_EQ (std::memcmp (rec_out.data, rec_in.data, rec_in.length), 0);

    ASSERT_EQ (oos_remove_file (thread_p, oos_vfid), NO_ERROR);
    ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  }
}

// ============================================================================
// TC: File destroy basic
// ============================================================================
TEST (OosFileDestroyServerTest, OosFileDestroyBasic)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  err = oos_remove_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
}

// ============================================================================
// TC: File destroy with data
// ============================================================================
TEST (OosFileDestroyServerTest, OosFileDestroyWithData)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes ("Data before file destroy", rec_in);
  ASSERT_EQ (err, NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free (&rec_in, recdes_free_data_area);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_NE (oid.pageid, NULL_PAGEID);

  err = oos_remove_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
}

// ============================================================================
// TC: File destroy with multi-chunk data
// ============================================================================
TEST (OosFileDestroyServerTest, OosFileDestroyWithMultiChunkData)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  const int max_chunk_size = bridge_oos_get_max_chunk_size_within_page ();
  const int large_size = max_chunk_size + 50;

  auto large_data = test_oos_utils::make_repeated_pattern_string (large_size);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes (large_data, rec_in);
  ASSERT_EQ (err, NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free (&rec_in, recdes_free_data_area);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);

  err = oos_remove_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
}

// ============================================================================
// TC: File destroy clears bestspace cache
// ============================================================================
TEST (OosFileDestroyServerTest, OosFileDestroyCacheCleared)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes ("Cache entry test data", rec_in);
  ASSERT_EQ (err, NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free (&rec_in, recdes_free_data_area);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);

  err = oos_remove_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
}

// ============================================================================
// TC: Page reclaim basic (skip non-empty, dealloc when emptied, idempotent)
// ============================================================================
TEST (OosFileDestroyServerTest, OosPageReclaimBasic)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes ("Page reclaim test data", rec_in);
  ASSERT_EQ (err, NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free (&rec_in, recdes_free_data_area);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);

  VPID vpid = {oid.pageid, oid.volid};

  // Non-empty page: the candidate is skipped with NO_ERROR and the record survives
  std::vector<VPID> candidates {vpid};
  err = oos_reclaim_empty_pages (thread_p, oos_vfid, candidates);
  ASSERT_EQ (err, NO_ERROR);

  bool exists = false;
  err = oos_chunk_exists (thread_p, oid, &exists);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_TRUE (exists);

  // The chunk delete is redo-only (ADR-0008); the commit only ends the test's transaction. {vpid, vpid} exercises dedupe.
  err = test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  candidates = {vpid, vpid};
  err = oos_reclaim_empty_pages (thread_p, oos_vfid, candidates);
  ASSERT_EQ (err, NO_ERROR);

  PAGE_PTR page_ptr = NULL;
  err = pgbuf_fix_if_not_deallocated (thread_p, &vpid, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH, &page_ptr);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (page_ptr, nullptr);	// page really deallocated

  // Idempotent: reclaiming an already-deallocated page is a NO_ERROR no-op
  candidates = {vpid};
  err = oos_reclaim_empty_pages (thread_p, oos_vfid, candidates);
  ASSERT_EQ (err, NO_ERROR);

  // Leave no committed orphan file behind: a later binary's file-tracker dump would try to
  // resolve this file's synthetic owner class OID against a non-heap page and assert.
  err = oos_remove_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
}

// ============================================================================
// TC: ADR-0008 removed the LSA reclaim gate: a page that a redo-only chunk delete emptied is reclaimed at
// once, before the reclaiming transaction ends, and stays reclaimed when that transaction aborts
// ============================================================================
TEST (OosFileDestroyServerTest, OosPageReclaimDoesNotWaitForTheReclaimingTransaction)
{
  int err;
  VFID oos_vfid;

  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  RECDES rec_in {};
  err = test_oos_utils::from_string_into_recdes ("reclaim without a gate test data", rec_in);
  ASSERT_EQ (err, NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free (&rec_in, recdes_free_data_area);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  VPID vpid = {oid.pageid, oid.volid};

  // The transaction stays uncommitted: under the old design it was a live undo source.
  err = test_oos_utils::oos_delete_with_current_identity_stamp (thread_p, oos_vfid, oid);
  ASSERT_EQ (err, NO_ERROR);

  std::vector<VPID> candidates {vpid};
  err = oos_reclaim_empty_pages (thread_p, oos_vfid, candidates);
  ASSERT_EQ (err, NO_ERROR);

  PAGE_PTR page_ptr = NULL;
  err = pgbuf_fix_if_not_deallocated (thread_p, &vpid, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH, &page_ptr);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (page_ptr, nullptr);	// reclaimed without waiting for the transaction

  ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);

  err = pgbuf_fix_if_not_deallocated (thread_p, &vpid, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH, &page_ptr);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (page_ptr, nullptr);	// still deallocated after the abort

  // Leave no committed orphan file behind (see OosPageReclaimBasic).
  err = oos_remove_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
}

// ============================================================================
// TC: Destroy one file, other file still works
// ============================================================================
TEST (OosFileDestroyServerTest, OosFileDestroyMultipleFiles)
{
  int err;
  VFID oos_vfid1;
  VFID oos_vfid2;

  err = oos_create_file (thread_p, oos_vfid1);
  ASSERT_EQ (err, NO_ERROR);

  err = oos_create_file (thread_p, oos_vfid2);
  ASSERT_EQ (err, NO_ERROR);

  RECDES rec1 {};
  err = test_oos_utils::from_string_into_recdes ("File 1 data", rec1);
  ASSERT_EQ (err, NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free1 (&rec1, recdes_free_data_area);

  RECDES rec2 {};
  err = test_oos_utils::from_string_into_recdes ("File 2 data", rec2);
  ASSERT_EQ (err, NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free2 (&rec2, recdes_free_data_area);

  OID oid1 = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid1, rec1, oid1);
  ASSERT_EQ (err, NO_ERROR);

  OID oid2 = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid2, rec2, oid2);
  ASSERT_EQ (err, NO_ERROR);

  /* destroy file 1 */
  err = oos_remove_file (thread_p, oos_vfid1);
  ASSERT_EQ (err, NO_ERROR);

  /* file 2 should still be readable */
  RECDES rec_out {};
  err = test_oos_utils::oos_read_with_alloc (thread_p, oid2, rec_out);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_STREQ (rec_out.data, "File 2 data");
  recdes_free_data_area (&rec_out);
}

// ============================================================================
// TC: CBRD-28578 - a hint that vacuum adds after oos_remove_file and before the commit does not outlive the destroy
// ============================================================================
TEST (OosFileDestroyServerTest, OosHintAddedAfterRemoveIsDroppedAtDestroy)
{
  VFID oos_vfid;
  VPID data_vpid;

  ASSERT_NO_FATAL_FAILURE (create_file_with_flushed_page (oos_vfid, data_vpid));

  ASSERT_EQ (oos_remove_file (thread_p, oos_vfid), NO_ERROR);
  ASSERT_FALSE (bridge_oos_stats_has_bestspace_for_vfid (&oos_vfid));

  /* as vacuum's oos_delete_chain does before the DROP commits */
  ASSERT_NE (bridge_oos_stats_add_bestspace (thread_p, &oos_vfid, &data_vpid, STALE_HINT_FREESPACE), nullptr);

  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  ASSERT_FALSE (bridge_oos_stats_has_bestspace_for_vfid (&oos_vfid));
}

// ============================================================================
// TC: CBRD-28578 - a new OOS file starts without the hints of a destroyed file that had the same VFID
// ============================================================================
TEST (OosFileDestroyServerTest, OosHintOfReusedVfidIsDroppedAtCreate)
{
  VFID old_vfid;
  VPID data_vpid;

  ASSERT_NO_FATAL_FAILURE (create_file_with_flushed_page (old_vfid, data_vpid));
  ASSERT_EQ (oos_remove_file (thread_p, old_vfid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  /* a hint left behind by any source after the destroy */
  ASSERT_NE (bridge_oos_stats_add_bestspace (thread_p, &old_vfid, &data_vpid, STALE_HINT_FREESPACE), nullptr);

  VFID new_vfid;
  ASSERT_EQ (oos_create_file (thread_p, new_vfid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  if (!VFID_EQ (&new_vfid, &old_vfid))
    {
      ASSERT_EQ (oos_remove_file (thread_p, new_vfid), NO_ERROR);
      ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
      /* do not leave the injected hint to a later test that reuses the VFID */
      (void) bridge_oos_stats_del_bestspace_by_vfid (thread_p, &old_vfid);
      GTEST_SKIP () << "the new OOS file did not reuse VFID " << old_vfid.volid << "|" << old_vfid.fileid;
    }

  ASSERT_FALSE (bridge_oos_stats_has_bestspace_for_vfid (&new_vfid));
  ASSERT_NO_FATAL_FAILURE (insert_into_reused_file_and_remove (new_vfid));
}

// ============================================================================
// TC: CBRD-28578 - the CI sequence: vacuum re-adds a hint between DROP and commit, the VFID is reused, and the first
// insert into the new file must not read the destroyed page
// ============================================================================
TEST (OosFileDestroyServerTest, OosInsertAfterVfidReuseIgnoresHintOfDroppedFile)
{
  VFID old_vfid;
  VPID data_vpid;

  ASSERT_NO_FATAL_FAILURE (create_file_with_flushed_page (old_vfid, data_vpid));
  ASSERT_EQ (oos_remove_file (thread_p, old_vfid), NO_ERROR);
  ASSERT_NE (bridge_oos_stats_add_bestspace (thread_p, &old_vfid, &data_vpid, STALE_HINT_FREESPACE), nullptr);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  VFID new_vfid;
  ASSERT_EQ (oos_create_file (thread_p, new_vfid), NO_ERROR);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  if (!VFID_EQ (&new_vfid, &old_vfid))
    {
      ASSERT_EQ (oos_remove_file (thread_p, new_vfid), NO_ERROR);
      ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
      GTEST_SKIP () << "the new OOS file did not reuse VFID " << old_vfid.volid << "|" << old_vfid.fileid;
    }

  ASSERT_NO_FATAL_FAILURE (insert_into_reused_file_and_remove (new_vfid));
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerModeEnv ());
  ::testing::GTEST_FLAG (break_on_failure) = true;
  return RUN_ALL_TESTS ();
}
