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
 * test_oos_real_vacuum_server.cpp - SERVER_MODE end-to-end tests for vacuum-based
 * OOS reclaim through the REAL vacuum pipeline.
 *
 * Unlike test_oos_vacuum_server.cpp (which calls the vacuum leaf functions
 * on crafted RECDES), these tests drive the
 * whole chain:
 *
 *   MVCC heap DML (heap_insert_logical / heap_delete_logical / heap_update_logical)
 *     -> MVCC op log records carrying vacuum info
 *     -> log block completion (unittestdb is created with vacuum_log_block_pages=4
 *        to keep the filler small, but the tests loop until the block actually
 *        closes, so they remain correct for any block size)
 *     -> vacuum_wakeup_master_daemon() - unit-test-only helper that wakes the
 *        vacuum master daemon in SERVER_MODE
 *     -> vacuum master -> worker -> vacuum_heap -> vacuum_heap_oos_log_reclaim_intent, and at the sysop
 *        commit the reclaim postpone -> oos_delete (REMOVE); or, for a committed UPDATE,
 *        RVOOS_NOTIFY_VACUUM -> vacuum_oos_reclaim_notified_chains -> oos_delete (ADR-0008)
 *
 * The tests verify the MVCC notion of "stale": vacuum must NOT reclaim an OOS
 * value still visible to a live snapshot, and must reclaim it COMPLETELY
 * (every chunk of every chain) once no live transaction can see it.
 *
 * The test heap is created under the class OID of an existing system class
 * (db_user) instead of a real user class: xheap_create must read the class
 * record for the TDE algorithm, so the OID has to resolve to a real record,
 * but everything past creation is catalog-free — vacuum reads the class OID
 * from the heap page chain, the HFID from the file descriptor
 * (vacuum_heap_get_hfid_and_file_type), and the OOS VFID from the heap header
 * page (heap_oos_find_vfid). db_user is MVCC-enabled (only root, _db_serial,
 * _db_collation and db_ha_apply_info are MVCC-disabled), so the DML produces
 * real vacuum-processable MVCC log records.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include "btree.h"
#include "fault_injection.h"
#include "mvcc.h"
#include "object_domain.h"
#include "object_representation.h"
#include "object_representation_sr.h"
#include "scope_exit.hpp"
#include "vacuum.h"
#include "vacuum_oos.hpp"
#include "xserver_interface.h"

#include "test_oos_server_common.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* bridge functions defined in oos_file.cpp and vacuum.c */
int bridge_oos_get_max_chunk_size_within_page ();
std::size_t bridge_vacuum_oos_retry_filter_tracked_count (void);
void bridge_vacuum_oos_retry_filter_set_before_rerun_hook (void (*hook) (VACUUM_LOG_BLOCKID));

// ============================================================================
// Heap RECDES builders
// ============================================================================
//
// Same binary layout as test_oos_vacuum_server.cpp, with one difference: the
// data area is over-allocated by 2 * OR_MVCCID_SIZE because the records go
// through real heap DML. heap_insert_adjust_recdes_header grows the header
// in-place by OR_MVCCID_SIZE for the insert MVCCID (and asserts the spare
// area exists); the MVCC update path may grow it again for the previous
// version LSA. VOT offsets are relative to the VOT start, so they stay valid
// when the MVCC header grows.
//

static const int HEAP_HDR_SIZE = 8;	/* OR_MVCC_REP_SIZE + OR_CHN_SIZE */
static const int VOT_ENTRY_SZ = 4;	/* OR_INT_SIZE (4-byte offset mode) */
static const int OOS_INLINE_SZ = OR_OOS_INLINE_SIZE;	/* OID + length + identity stamp */
static const int MVCC_HEADER_SPARE = 2 * OR_MVCCID_SIZE;

static int
build_heap_recdes_with_oos (const std::vector<OID> &oos_oids,
			    const std::vector<INT64> &oos_lengths,
			    RECDES &rec_out, int filler_size = 0)
{
  const int n_oos = (int) oos_oids.size ();
  assert (n_oos > 0);
  assert ((int) oos_lengths.size () == n_oos);

  /* Match the borrowed class representation at the logical-write validation boundary. */
  OID borrowed_class = OID_INITIALIZER;
  if (xlocator_find_class_oid (thread_p, "db_user", &borrowed_class, NULL_LOCK) != LC_CLASSNAME_EXIST)
    {
      return ER_FAILED;
    }
  int cache_index = -1;
  OR_CLASSREP *repr = heap_classrepr_get (thread_p, &borrowed_class, nullptr, NULL_REPRID, &cache_index);
  if (repr == nullptr)
    {
      return ER_FAILED;
    }
  const int n_var = repr->n_variable;
  const int repr_id = repr->id;
  heap_classrepr_free_and_init (repr, &cache_index);
  if (n_var < n_oos + (filler_size > 0 ? 1 : 0))
    {
      return ER_FAILED;
    }

  const int vot_bytes = (n_var + 1) * VOT_ENTRY_SZ;	/* one entry per attribute plus the terminator */
  const int data_bytes = n_oos * OOS_INLINE_SZ;
  const int total = HEAP_HDR_SIZE + vot_bytes + data_bytes + filler_size;

  int err = recdes_allocate_data_area (&rec_out, total + MVCC_HEADER_SPARE);
  if (err != NO_ERROR)
    {
      return err;
    }

  rec_out.type = REC_HOME;
  rec_out.length = total;
  std::memset (rec_out.data, 0, total);

  char *base = rec_out.data;

  /* 1. rep_and_flags: OOS flag + 4-byte offset size */
  int rep_and_flags = repr_id | (OR_RECORD_FLAG_HAS_OOS << OR_RECORD_FLAG_SHIFT_BITS) | OR_OFFSET_SIZE_4BYTE;
  OR_PUT_INT (base + OR_REP_OFFSET, rep_and_flags);

  /* 2. CHN = 0 (already zeroed) */

  /* 3. VOT entries — each stores (offset_from_vot_start | flags); the terminator entry after the last
   * attribute carries OR_VAR_BIT_LAST_ELEMENT and points at the end of the variable area, as the heap
   * writer lays the table out */
  char *vot = base + HEAP_HDR_SIZE;
  for (int i = 0; i < n_oos; i++)
    {
      OR_PUT_INT (vot + i * VOT_ENTRY_SZ, OR_SET_VAR_OOS (vot_bytes + i * OOS_INLINE_SZ));
    }
  for (int i = n_oos; i <= n_var; ++i)
    {
      /* an optional inline attribute of filler_size bytes follows the stubs, to control the record size */
      const int offset = vot_bytes + n_oos * OOS_INLINE_SZ + (i > n_oos ? filler_size : 0);
      OR_PUT_INT (vot + i * VOT_ENTRY_SZ, i == n_var ? OR_SET_VAR_LAST_ELEMENT (offset) : offset);
    }

  /* 4. OOS inline stub: OID (8b) + length (8b) + identity stamp (8b) per column. Every caller in
   * this file embeds OIDs of really inserted chunks, so the true stamp is always readable
   * (CBRD-26950). */
  char *oos_data = vot + vot_bytes;
  for (int i = 0; i < n_oos; i++)
    {
      char *slot = oos_data + i * OOS_INLINE_SZ;
      OR_PUT_OID (slot, &oos_oids[i]);
      INT64 len = oos_lengths[i];
      OR_PUT_BIGINT (slot + OR_OID_SIZE, &len);

      LOG_LSA identity_stamp = NULL_LSA;
      int stamp_err = oos_get_identity_stamp (thread_p, oos_oids[i], &identity_stamp);
      if (stamp_err != NO_ERROR)
	{
	  recdes_free_data_area (&rec_out);
	  return stamp_err;
	}
      INT64 packed_identity_stamp = oos_pack_identity_stamp (identity_stamp);
      OR_PUT_BIGINT (slot + OR_OID_SIZE + OR_BIGINT_SIZE, &packed_identity_stamp);
    }

  return NO_ERROR;
}

/* Plain (no OOS) heap record used as log filler. */
static int
build_plain_heap_recdes (int data_size, RECDES &rec_out)
{
  const int total = HEAP_HDR_SIZE + data_size;

  int err = recdes_allocate_data_area (&rec_out, total + MVCC_HEADER_SPARE);
  if (err != NO_ERROR)
    {
      return err;
    }

  rec_out.type = REC_HOME;
  rec_out.length = total;
  std::memset (rec_out.data, 0, total);
  OR_PUT_INT (rec_out.data + OR_REP_OFFSET, OR_OFFSET_SIZE_4BYTE);

  return NO_ERROR;
}

// ============================================================================
// MVCC DML + transaction helpers
// ============================================================================

static void
commit_current_tran ()
{
  TRAN_STATE state = xtran_server_commit (thread_p, false);
  ASSERT_EQ (state, TRAN_UNACTIVE_COMMITTED);
}

static int
heap_insert_mvcc (HFID &hfid, OID &class_oid, HEAP_SCANCACHE &scan_cache, RECDES &recdes, OID &oid_out)
{
  HEAP_OPERATION_CONTEXT ctx;
  heap_create_insert_context (&ctx, &hfid, &class_oid, &recdes, &scan_cache);
  int err = heap_insert_logical (thread_p, &ctx, NULL);
  if (err == NO_ERROR)
    {
      oid_out = ctx.res_oid;
    }
  return err;
}

static int
heap_delete_mvcc (HFID &hfid, OID &class_oid, HEAP_SCANCACHE &scan_cache, OID &oid)
{
  HEAP_OPERATION_CONTEXT ctx;
  heap_create_delete_context (&ctx, &hfid, &oid, &class_oid, &scan_cache);
  return heap_delete_logical (thread_p, &ctx);
}

static int
heap_update_mvcc (HFID &hfid, OID &class_oid, HEAP_SCANCACHE &scan_cache, OID &oid, RECDES &new_recdes)
{
  HEAP_OPERATION_CONTEXT ctx;
  heap_create_update_context (&ctx, &hfid, &oid, &class_oid, &new_recdes, &scan_cache, UPDATE_INPLACE_NONE);
  return heap_update_logical (thread_p, &ctx);
}

// ============================================================================
// Vacuum eligibility + polling helpers
// ============================================================================

static VACUUM_LOG_BLOCKID
current_log_blockid ()
{
  return vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid);
}

/* Flushes the log through the last appended record, as a commit does. prior_lsa is where the next record will go,
 * and the flushed end of the log never passes it until another record is appended. logpb_flush_pages waits for that
 * forever when no other thread writes the log (CBRD-28436). */
static void
flush_log_through_last_record ()
{
  LOG_LSA flush_lsa = log_Gl.prior_info.prev_lsa;
  logpb_flush_pages (thread_p, &flush_lsa);
}

/* Vacuum data entries are produced only when the log crosses a block boundary,
 * so the block containing the interesting MVCC op must be closed before the
 * master daemon can ever see it. On top of that, the master refuses entries
 * whose start_lsa page is within one page of the append head ("too close to
 * end of log", vacuum_master_task::is_cursor_entry_ready_to_vacuum), so push
 * the append head two full blocks past `blockid`, not just one. */
static void
close_log_block_containing (HFID &hfid, OID &class_oid, HEAP_SCANCACHE &scan_cache, VACUUM_LOG_BLOCKID blockid)
{
  const int FILLER_SIZE = 4096;
  int guard = 0;

  while (current_log_blockid () <= blockid + 1)
    {
      ASSERT_LT (guard++, 20000) << "log block did not close; filler ineffective?";

      RECDES filler {};
      ASSERT_EQ (build_plain_heap_recdes (FILLER_SIZE, filler), NO_ERROR);

      OID dummy = OID_INITIALIZER;
      int err = heap_insert_mvcc (hfid, class_oid, scan_cache, filler, dummy);
      recdes_free_data_area (&filler);
      ASSERT_EQ (err, NO_ERROR);
    }
  /* One commit for the whole filler: a commit per row forces a log flush per row, and under machine load those
   * flushes, not vacuum, dominated the case time. */
  commit_current_tran ();
}

/* Poll `pred`, nudging the vacuum master daemon each round (same entry point
 * csql ';vacuum' uses). Returns true as soon as pred holds. */
static bool
wait_for_vacuum (const std::function<bool ()> &pred, int timeout_sec)
{
  const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (timeout_sec);

  while (std::chrono::steady_clock::now () < deadline)
    {
      if (pred ())
	{
	  return true;
	}
      (void) vacuum_wakeup_master_daemon ();
      std::this_thread::sleep_for (std::chrono::milliseconds (100));
    }
  return pred ();
}

/* VFIDs as (volid, fileid) pairs */
using vfid_set = std::set<std::pair<int, int>>;

/* VFIDs of the heap files that the file tracker has marked deleted, which heap reuse can take. */
static vfid_set
marked_deleted_heap_files ()
{
  vfid_set vfids;
  FILE *dump_fp = tmpfile ();
  if (dump_fp == nullptr)
    {
      return vfids;
    }
  if (xfile_tracker_dump_file_list (thread_p, dump_fp, false) == NO_ERROR)
    {
      rewind (dump_fp);
      /* each file starts a line with "volid|fileid npages type", and a marked-deleted heap adds "Marked as deleted" */
      char line[1024];
      int volid, fileid;
      while (fgets (line, sizeof (line), dump_fp) != nullptr)
	{
	  if (strstr (line, "Marked as deleted") != nullptr && sscanf (line, "%d|%d", &volid, &fileid) == 2)
	    {
	      vfids.emplace (volid, fileid);
	    }
	}
    }
  fclose (dump_fp);
  return vfids;
}

/* Pre-shaped scancache so the DML paths never call heap_get_class_info:
 * the borrowed class OID maps to db_user's REAL heap in the hfid cache,
 * not to this test heap, so the class-info path must be avoided. */
static void
start_heap_scan_cache (HFID &hfid, const OID &class_oid, HEAP_SCANCACHE &scan_cache)
{
  heap_scancache_quick_start_with_class_hfid (thread_p, &scan_cache, &hfid);
  COPY_OID (&scan_cache.node.class_oid, &class_oid);
  scan_cache.file_type = FILE_HEAP;
  scan_cache.mvcc_disabled_class = false;
  scan_cache.page_latch = PGBUF_LATCH_WRITE;
  /* Never keep pages fixed between operations — the vacuum worker needs
   * write latches on these pages while the test polls. */
  scan_cache.cache_last_fix_page = false;
}

// ============================================================================
// Test fixture: real heap + attached OOS file per test
// ============================================================================

class OosRealVacuum : public ::testing::Test
{
  protected:
    HFID hfid;
    VFID oos_vfid;
    OID class_oid;
    HEAP_SCANCACHE scan_cache;

    /* A heap that reuses slots (FILE_HEAP_REUSE_SLOTS): vacuum frees removed slots for reuse and removes emptied
     * pages from the heap. */
    virtual bool heap_reuses_slots () const
    {
      return false;
    }

    void SetUp () override
    {
      HFID_SET_NULL (&hfid);
      VFID_SET_NULL (&oos_vfid);

      /* Borrow the OID of a real, MVCC-enabled system class: xheap_create reads
       * the class record (TDE algorithm), so the OID must resolve to a record. */
      OID_SET_NULL (&class_oid);
      ASSERT_EQ (xlocator_find_class_oid (thread_p, "db_user", &class_oid, NULL_LOCK), LC_CLASSNAME_EXIST);
      ASSERT_FALSE (OID_ISNULL (&class_oid));
      ASSERT_FALSE (mvcc_is_mvcc_disabled_class (&class_oid));

      ASSERT_EQ (xheap_create (thread_p, &hfid, &class_oid, heap_reuses_slots ()), NO_ERROR);
      ASSERT_TRUE (heap_oos_find_vfid (thread_p, &hfid, &oos_vfid, true));
      ASSERT_FALSE (VFID_ISNULL (&oos_vfid));
      commit_current_tran ();

      start_heap_scan_cache (hfid, class_oid, scan_cache);
    }

    void TearDown () override
    {
      (void) heap_scancache_end (thread_p, &scan_cache);
      if (!HFID_IS_NULL (&hfid))
	{
	  (void) xheap_destroy (thread_p, &hfid, &class_oid);
	  (void) xtran_server_commit (thread_p, false);
	}
    }

    /* Live OOS record count (each chunk of a chain is one record). -1 on error. */
    int oos_live_recs ()
    {
      OOS_STATS_INFO info;
      if (oos_get_stats_by_vfid (thread_p, oos_vfid, &info) != NO_ERROR)
	{
	  return -1;
	}
      return info.num_recs;
    }

    /* Insert one OOS payload + one heap row referencing it; commits. */
    void insert_row_with_oos (const std::string &payload, OID &heap_oid_out, OID &oos_oid_out)
    {
      RECDES oos_rec {};
      ASSERT_EQ (test_oos_utils::from_string_into_recdes (payload, oos_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);

      oos_oid_out = OID_INITIALIZER;
      ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid_out), NO_ERROR);

      RECDES heap_rec {};
      ASSERT_EQ (build_heap_recdes_with_oos ({oos_oid_out}, { (INT64) oos_rec.length}, heap_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_heap (&heap_rec, recdes_free_data_area);

      heap_oid_out = OID_INITIALIZER;
      ASSERT_EQ (heap_insert_mvcc (hfid, class_oid, scan_cache, heap_rec, heap_oid_out), NO_ERROR);
      ASSERT_FALSE (OID_ISNULL (&heap_oid_out));

      commit_current_tran ();
    }

    /* MVCC-delete a heap row, commit, and remember the block to close. */
    void delete_row_and_close_block (OID &heap_oid)
    {
      ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
      VACUUM_LOG_BLOCKID delete_block = current_log_blockid ();
      commit_current_tran ();

      close_log_block_containing (hfid, class_oid, scan_cache, delete_block);
    }

    /* MVCC-update heap_oid so it references a freshly inserted OOS payload;
     * commit and close the update's log block. The previous version's OOS
     * becomes update-superseded (reclaimed through the UPDATE notification). Returns
     * the new OOS OID via out param. Mirrors TC-R3's inline update sequence. */
    void update_row_to_new_oos (OID &heap_oid, const std::string &payload, OID &new_oos_oid_out)
    {
      RECDES new_oos_rec {};
      ASSERT_EQ (test_oos_utils::from_string_into_recdes (payload, new_oos_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_oos (&new_oos_rec, recdes_free_data_area);

      new_oos_oid_out = OID_INITIALIZER;
      ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, new_oos_rec, new_oos_oid_out), NO_ERROR);

      RECDES new_heap_rec {};
      ASSERT_EQ (build_heap_recdes_with_oos ({new_oos_oid_out}, { (INT64) new_oos_rec.length}, new_heap_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_heap (&new_heap_rec, recdes_free_data_area);

      ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, new_heap_rec), NO_ERROR);
      VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
      commit_current_tran ();

      close_log_block_containing (hfid, class_oid, scan_cache, update_block);
    }

    void expect_oos_gone (const OID &oos_oid, const char *what)
    {
      RECDES out {};
      int err = test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, out);
      EXPECT_NE (err, NO_ERROR) << what << " must be unreadable after vacuum";
      if (out.data != nullptr)
	{
	  recdes_free_data_area (&out);
	}
      er_clear ();
    }

    /* Race-free "is this OOS gone?" poll predicate. oos_read/oos_get_length use
     * an UNCONDITIONAL page latch, so a still-present record reads back
     * correctly even while a vacuum worker holds the page — unlike oos_live_recs()
     * (oos_get_stats_by_vfid uses a CONDITIONAL latch and skips busy pages, which
     * can transiently undercount mid-drain and falsely satisfy a non-zero target
     * count). Use this to wait for a specific dead OOS to actually disappear. */
    bool oos_unreadable (const OID &oos_oid)
    {
      RECDES out {};
      int err = test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, out);
      if (out.data != nullptr)
	{
	  recdes_free_data_area (&out);
	}
      er_clear ();
      return err != NO_ERROR;
    }

    /* Waits with an unconditional latch, so a busy page is not taken for an empty one. */
    bool chunk_present (const OID &oid)
    {
      bool exists = false;
      const int error = oos_chunk_exists (thread_p, oid, &exists);
      er_clear ();
      return error != NO_ERROR || exists;
    }

    /* Takes the free space of the header page, which also stores rows, so that a relocated row moves elsewhere. */
    void fill_header_page ()
    {
      VPID header_vpid = { hfid.hpgid, hfid.vfid.volid };
      PGBUF_WATCHER header_watcher;
      PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &hfid);
      ASSERT_EQ (pgbuf_ordered_fix (thread_p, &header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &header_watcher), NO_ERROR);
      RECDES filler_rec {};
      ASSERT_EQ (build_plain_heap_recdes (DB_ALIGN (spage_get_free_space (thread_p, header_watcher.pgptr) - 256,
					  INT_ALIGNMENT), filler_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_filler (&filler_rec, recdes_free_data_area);
      HEAP_OPERATION_CONTEXT ctx;
      heap_create_insert_context (&ctx, &hfid, &class_oid, &filler_rec, &scan_cache);
      ASSERT_EQ (heap_insert_logical (thread_p, &ctx, &header_watcher), NO_ERROR);
      ASSERT_EQ (ctx.res_oid.pageid, hfid.hpgid);
      commit_current_tran ();
    }
};

// ============================================================================
// TC-R1: Single row DELETE — real vacuum drains the OOS completely
// ============================================================================
TEST_F (OosRealVacuum, SingleRowDeleteDrainsCompletely)
{
  OID heap_oid, oos_oid;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, oos_oid);

  ASSERT_GT (oos_live_recs (), 0);

  delete_row_and_close_block (heap_oid);

  ASSERT_TRUE (wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 60))
      << "vacuum did not drain the stale OOS record; live recs = " << oos_live_recs ();

  expect_oos_gone (oos_oid, "single-chunk OOS");
}

// ============================================================================
// TC-R2: Multi-chunk chains (2-chunk + 160KB) — every chunk reclaimed
//
// oos_live_recs() counts each chunk as one record, so "== 0" proves the whole
// chain was reclaimed, not just the head.
// ============================================================================
TEST_F (OosRealVacuum, MultiChunkChainsDrainCompletely)
{
  const int max_chunk = bridge_oos_get_max_chunk_size_within_page ();

  OID heap_oid_two_chunks, oos_oid_two_chunks;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (max_chunk + 100),
		       heap_oid_two_chunks, oos_oid_two_chunks);

  OID heap_oid_large, oos_oid_large;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (160 * 1024),
		       heap_oid_large, oos_oid_large);

  int recs_before_delete = oos_live_recs ();
  ASSERT_GE (recs_before_delete, 3) << "expected at least 2 + 2 chunks before delete";

  delete_row_and_close_block (heap_oid_two_chunks);
  delete_row_and_close_block (heap_oid_large);

  ASSERT_TRUE (wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 60))
      << "vacuum left OOS chunks behind; live recs = " << oos_live_recs ();

  expect_oos_gone (oos_oid_two_chunks, "two-chunk OOS chain");
  expect_oos_gone (oos_oid_large, "160KB OOS chain");
}

// ============================================================================
// TC-R3: MVCC UPDATE — old version's OOS drained, new version survives
//
// Exercises the vacuum reclaim of update-superseded OOS through the committed UPDATE's
// RVOOS_NOTIFY_VACUUM (A', ADR-0008)
// (RVHF_UPDATE_NOTIFY_VACUUM path).
// ============================================================================
TEST_F (OosRealVacuum, UpdateStaleVersionDrainsNewSurvives)
{
  OID heap_oid, old_oos_oid;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, old_oos_oid);

  const int recs_one_row = oos_live_recs ();
  ASSERT_GT (recs_one_row, 0);

  /* New OOS value + MVCC update of the heap row to reference it. */
  RECDES new_oos_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096),
	     new_oos_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos (&new_oos_rec, recdes_free_data_area);

  OID new_oos_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, new_oos_rec, new_oos_oid), NO_ERROR);

  RECDES new_heap_rec {};
  ASSERT_EQ (build_heap_recdes_with_oos ({new_oos_oid}, { (INT64) new_oos_rec.length}, new_heap_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_heap (&new_heap_rec, recdes_free_data_area);

  ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, new_heap_rec), NO_ERROR);
  VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  commit_current_tran ();

  close_log_block_containing (hfid, class_oid, scan_cache, update_block);

  /* Old version OOS must drain; new version OOS must survive. */
  ASSERT_TRUE (wait_for_vacuum ([this, recs_one_row] { return oos_live_recs () == recs_one_row; }, 60))
      << "vacuum did not drain exactly the superseded OOS; live recs = " << oos_live_recs ();

  expect_oos_gone (old_oos_oid, "update-superseded OOS");

  RECDES survivor {};
  ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, new_oos_oid, survivor), NO_ERROR)
      << "new-version OOS must survive vacuum";
  ASSERT_EQ (survivor.length, new_oos_rec.length);
  recdes_free_data_area (&survivor);
}

// ============================================================================
// TC-R3b: A notification whose MVCCID is older than its block's oldest visible MVCCID
//
// The commit postpone logs RVOOS_NOTIFY_VACUUM after logtb_complete_mvcc, so the global
// oldest visible MVCCID may already have passed the UPDATE's MVCCID when the record lands in a
// block. The notification must not lower that block's oldest visible MVCCID below the one of an
// earlier block (vacuum keeps them non-decreasing), and vacuum must still reclaim the chains.
// ============================================================================
TEST_F (OosRealVacuum, NotifyOlderThanBlockOldestKeepsBlockOrderAndDrains)
{
  /* A committed transaction with MVCCID m0 that leaves a chain no row references. */
  RECDES oos_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096), oos_rec),
	     NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);
  OID oos_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid), NO_ERROR);
  const MVCCID m0 = logtb_get_current_mvccid (thread_p);
  ASSERT_TRUE (MVCCID_IS_VALID (m0));
  commit_current_tran ();

  LOG_LSA stamp = NULL_LSA;
  ASSERT_EQ (oos_get_identity_stamp (thread_p, oos_oid, &stamp), NO_ERROR);

  /* Let the vacuum master move the global oldest visible MVCCID past m0, then fill whole blocks whose
   * oldest visible MVCCID is above m0. */
  ASSERT_TRUE (wait_for_vacuum ([m0] { return log_Gl.mvcc_table.get_global_oldest_visible () > m0; }, 30));
  close_log_block_containing (hfid, class_oid, scan_cache, current_log_blockid ());

  /* Another transaction opens the next block, then the notification arrives with m0. */
  RECDES filler {};
  ASSERT_EQ (build_plain_heap_recdes (4096, filler), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_filler (&filler, recdes_free_data_area);
  OID filler_oid = OID_INITIALIZER;
  ASSERT_EQ (heap_insert_mvcc (hfid, class_oid, scan_cache, filler, filler_oid), NO_ERROR);
  const MVCCID block_oldest = log_Gl.hdr.oldest_visible_mvccid;
  ASSERT_GT (block_oldest, m0);

  std::vector<char> payload = oos_test_make_reclaim_intent_payload (oos_vfid, { oos_chain_ref { oos_oid, stamp } });
  LOG_DATA_ADDR addr (&hfid.vfid, NULL, -1);
  log_append_mvcc_undo_data_with_mvccid (thread_p, RVOOS_NOTIFY_VACUUM, &addr, (int) payload.size (),
					 payload.data (), m0);
  EXPECT_EQ (log_Gl.hdr.oldest_visible_mvccid, block_oldest)
      << "the notification lowered its block's oldest visible MVCCID";
  VACUUM_LOG_BLOCKID notify_block = current_log_blockid ();
  commit_current_tran ();

  close_log_block_containing (hfid, class_oid, scan_cache, notify_block);

  ASSERT_TRUE (wait_for_vacuum ([this, oos_oid] { return oos_unreadable (oos_oid); }, 60))
      << "vacuum did not reclaim the chain of the notification";
}

// ============================================================================
// TC-R3c: A log block that holds only notifications
//
// A bulk UPDATE's commit postpone can fill a whole block with notifications whose MVCCID precedes
// the block's oldest visible MVCCID, so the block's newest MVCCID is below its oldest. Vacuum must
// produce that block and reclaim the chains its notifications name.
// ============================================================================
TEST_F (OosRealVacuum, NotificationOnlyBlockIsProducedAndVacuumed)
{
  RECDES oos_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096), oos_rec),
	     NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);
  OID oos_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid), NO_ERROR);
  const MVCCID m0 = logtb_get_current_mvccid (thread_p);
  ASSERT_TRUE (MVCCID_IS_VALID (m0));
  commit_current_tran ();

  LOG_LSA stamp = NULL_LSA;
  ASSERT_EQ (oos_get_identity_stamp (thread_p, oos_oid, &stamp), NO_ERROR);

  ASSERT_TRUE (wait_for_vacuum ([m0] { return log_Gl.mvcc_table.get_global_oldest_visible () > m0; }, 30));
  close_log_block_containing (hfid, class_oid, scan_cache, current_log_blockid ());

  /* Notifications only, from the middle of one block to the start of the block after next: the block in between
   * holds nothing else, and its first notification names the chain. */
  LOG_DATA_ADDR addr (&hfid.vfid, NULL, -1);
  std::vector<char> empty_payload = oos_test_make_reclaim_intent_payload (oos_vfid, {});
  std::vector<char> chain_payload = oos_test_make_reclaim_intent_payload (oos_vfid, { oos_chain_ref { oos_oid, stamp } });
  auto append_notify = [&] (const std::vector<char> &payload)
  {
    log_append_mvcc_undo_data_with_mvccid (thread_p, RVOOS_NOTIFY_VACUUM, &addr, (int) payload.size (),
					   payload.data (), m0);
  };

  const VACUUM_LOG_BLOCKID first_block = current_log_blockid ();
  int guard = 0;
  while (current_log_blockid () == first_block)
    {
      ASSERT_LT (guard++, 1000000) << "the notifications did not cross a block";
      append_notify (empty_payload);
    }
  const VACUUM_LOG_BLOCKID notify_only_block = current_log_blockid ();
  append_notify (chain_payload);
  while (current_log_blockid () == notify_only_block)
    {
      ASSERT_LT (guard++, 1000000) << "the notifications did not cross a block";
      append_notify (empty_payload);
    }
  VACUUM_LOG_BLOCKID last_block = current_log_blockid ();
  commit_current_tran ();

  close_log_block_containing (hfid, class_oid, scan_cache, last_block);

  ASSERT_TRUE (wait_for_vacuum ([this, oos_oid] { return oos_unreadable (oos_oid); }, 60))
      << "vacuum did not reclaim the chain named in the notification-only block";
}

// ============================================================================
// TC-R4: A live snapshot blocks reclaim; releasing it lets vacuum drain
//
// This is the definition of "stale": vacuum may only reclaim OOS no alive
// transaction can view.
// ============================================================================
TEST_F (OosRealVacuum, SnapshotBlocksReclaimThenDrains)
{
  OID heap_oid, oos_oid;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, oos_oid);

  /* Open a reader transaction with a snapshot that predates the delete. */
  int worker_idx = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  TRAN_STATE reader_state;
  int reader_idx = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, &reader_state,
		   TRAN_LOCK_INFINITE_WAIT, TRAN_REPEATABLE_READ);
  ASSERT_NE (reader_idx, NULL_TRAN_INDEX);
  ASSERT_NE (logtb_get_mvcc_snapshot (thread_p), nullptr);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  delete_row_and_close_block (heap_oid);

  /* Grace window: vacuum must hold back while the snapshot is alive. */
  bool drained_early = wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 3);
  EXPECT_FALSE (drained_early) << "vacuum reclaimed an OOS value still visible to a live snapshot";

  RECDES still_there {};
  ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, still_there), NO_ERROR)
      << "OOS visible to a live snapshot must remain readable";
  recdes_free_data_area (&still_there);

  /* Release the reader; the value becomes truly stale. */
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, reader_idx);
  (void) log_abort (thread_p, reader_idx);
  logtb_release_tran_index (thread_p, reader_idx);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  ASSERT_TRUE (wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 60))
      << "vacuum did not drain after the blocking snapshot was released";

  expect_oos_gone (oos_oid, "post-snapshot stale OOS");
}

// ============================================================================
// TC-R5: Two readers — vacuum respects the OLDEST live snapshot, not "any gone"
//
// TC-R4 opens a single reader, so "reader released" coincides with "horizon
// advanced" and cannot distinguish "oldest snapshot respected" from "any
// snapshot gone". Here two snapshots are taken before the DELETE; releasing the
// NEWER one (B) must NOT unblock reclaim, because the OLDER one (A) still pins
// the global-oldest-visible horizon below the delete MVCCID.
// ============================================================================
TEST_F (OosRealVacuum, TwoReadersOldestSnapshotGatesReclaim)
{
  OID heap_oid, oos_oid;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, oos_oid);

  int worker_idx = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  /* Reader A — snapshot taken first; predates the delete. */
  TRAN_STATE st_a;
  int reader_a = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, &st_a,
					  TRAN_LOCK_INFINITE_WAIT, TRAN_REPEATABLE_READ);
  ASSERT_NE (reader_a, NULL_TRAN_INDEX);
  ASSERT_NE (logtb_get_mvcc_snapshot (thread_p), nullptr);	/* under reader_a */
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  /* Reader B — also predates the delete, but its snapshot is newer than A's. */
  TRAN_STATE st_b;
  int reader_b = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, &st_b,
					  TRAN_LOCK_INFINITE_WAIT, TRAN_REPEATABLE_READ);
  ASSERT_NE (reader_b, NULL_TRAN_INDEX);
  ASSERT_NE (logtb_get_mvcc_snapshot (thread_p), nullptr);	/* under reader_b */
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  delete_row_and_close_block (heap_oid);

  /* Release the NEWER reader (B); the OLDER reader (A) still sees the row, so
   * the global horizon must NOT advance past the delete. */
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, reader_b);
  (void) log_abort (thread_p, reader_b);
  logtb_release_tran_index (thread_p, reader_b);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  bool drained_after_b = wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 3);
  EXPECT_FALSE (drained_after_b)
      << "vacuum reclaimed while an older snapshot (reader A) could still see the OOS";

  RECDES still_there {};
  ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, still_there), NO_ERROR)
      << "OOS visible to the older snapshot must remain readable";
  recdes_free_data_area (&still_there);

  /* Release the OLDER reader (A) — now no live snapshot can see it. */
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, reader_a);
  (void) log_abort (thread_p, reader_a);
  logtb_release_tran_index (thread_p, reader_a);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  ASSERT_TRUE (wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 60))
      << "vacuum did not drain after the oldest snapshot was released; live recs = " << oos_live_recs ();
  expect_oos_gone (oos_oid, "post-two-reader stale OOS");
}

// ============================================================================
// TC-R6: A live snapshot gates the UPDATE notification reclaim too
//
// TC-R4 only gates the DELETE/REMOVE path. The UPDATE path (RVOOS_NOTIFY_VACUUM under the UPDATE's
// MVCCID, exercised by TC-R3) has its own visibility check;
// this pins that a reader whose snapshot predates the UPDATE keeps the
// superseded old-version OOS alive until the reader is released.
// ============================================================================
TEST_F (OosRealVacuum, UpdateSnapshotBlocksOldVersionReclaim)
{
  OID heap_oid, oos1_oid;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, oos1_oid);

  const int recs_one_row = oos_live_recs ();
  ASSERT_GT (recs_one_row, 0);

  /* Open a reader whose snapshot predates the UPDATE — it still sees oos1. */
  int worker_idx = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  TRAN_STATE reader_state;
  int reader_idx = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, &reader_state,
		   TRAN_LOCK_INFINITE_WAIT, TRAN_REPEATABLE_READ);
  ASSERT_NE (reader_idx, NULL_TRAN_INDEX);
  ASSERT_NE (logtb_get_mvcc_snapshot (thread_p), nullptr);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  /* UPDATE the row onto a new OOS (oos2); oos1 becomes update-superseded. */
  OID oos2_oid;
  update_row_to_new_oos (heap_oid, test_oos_utils::make_repeated_pattern_string (4096), oos2_oid);

  /* Grace window: while the pre-update reader is alive, oos1 must survive — the
   * total must not fall back to a single row's worth of chunks. */
  bool drained_early = wait_for_vacuum ([this, recs_one_row] { return oos_live_recs () == recs_one_row; }, 3);
  EXPECT_FALSE (drained_early)
      << "vacuum reclaimed the update-superseded OOS still visible to a live snapshot";

  RECDES still_there {};
  ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oos1_oid, still_there), NO_ERROR)
      << "old-version OOS visible to a live snapshot must remain readable";
  recdes_free_data_area (&still_there);

  /* Release the reader; the old version becomes truly stale. */
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, reader_idx);
  (void) log_abort (thread_p, reader_idx);
  logtb_release_tran_index (thread_p, reader_idx);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  ASSERT_TRUE (wait_for_vacuum ([this, &oos1_oid] { return oos_unreadable (oos1_oid); }, 60))
      << "vacuum did not drain the superseded OOS after the snapshot was released; live recs = "
      << oos_live_recs ();

  expect_oos_gone (oos1_oid, "update-superseded OOS (gated by snapshot)");

  RECDES survivor {};
  ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oos2_oid, survivor), NO_ERROR)
      << "new-version OOS must survive vacuum";
  recdes_free_data_area (&survivor);
}

// ============================================================================
// TC-R6b: An UPDATE by a transaction older than a heap DROP is reclaimed in a new heap (CBRD-27982)
//
// DROP TABLE of a DONT_REUSE_OID class keeps its FILE_HEAP file, marks it deleted for reuse, and adds the
// dropped-file entry (VFID, D), where D is the next MVCCID at the drop's commit. Vacuum skips every record of that
// VFID whose MVCCID precedes D. A transaction T that took its MVCCID before the drop and is still active can write
// a heap created after the drop. If that heap reused the dropped file, the RVOOS_NOTIFY_VACUUM of T's UPDATE
// carries the dropped VFID and an MVCCID before D: vacuum skipped it and the dropped chain leaked. The dropped
// file must not be reused while T is active, and must be reusable again after T ends.
// ============================================================================
TEST_F (OosRealVacuum, PreDropTransactionUpdateInNewHeapIsReclaimed)
{
  const int worker_idx = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  /* T takes its MVCCID before the drop and stays active through it. */
  TRAN_STATE t_state;
  const int t_idx = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, &t_state,
		    TRAN_LOCK_INFINITE_WAIT, TRAN_READ_COMMITTED);
  ASSERT_NE (t_idx, NULL_TRAN_INDEX);
  const MVCCID t_mvccid = logtb_get_current_mvccid (thread_p);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);

  /* Release T and destroy the new heaps also when an ASSERT ends the test early. */
  bool t_released = false;
  std::vector<HFID> new_hfids;
  scope_exit end_t_and_destroy_new_heaps ([&] () noexcept
  {
    if (!t_released)
      {
	LOG_SET_CURRENT_TRAN_INDEX (thread_p, t_idx);
	(void) log_abort (thread_p, t_idx);
	logtb_release_tran_index (thread_p, t_idx);
	LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);
      }
    for (const HFID &new_hfid : new_hfids)
      {
	(void) xheap_destroy (thread_p, &new_hfid, &class_oid);
	(void) xtran_server_commit (thread_p, false);
      }
  });

  /* Drop a FILE_HEAP heap as DROP TABLE does (locator_remove_class): its file is marked deleted, not destroyed. */
  HFID dropped_hfid;
  ASSERT_EQ (xheap_create (thread_p, &dropped_hfid, &class_oid, false), NO_ERROR);
  commit_current_tran ();
  ASSERT_EQ (xheap_destroy_newly_created (thread_p, &dropped_hfid, &class_oid), NO_ERROR);
  commit_current_tran ();

  bool t_records_skipped = false;
  ASSERT_EQ (vacuum_is_file_dropped (thread_p, &t_records_skipped, &dropped_hfid.vfid, t_mvccid), NO_ERROR);
  ASSERT_TRUE (t_records_skipped) << "vacuum must treat T's records of the dropped VFID as the dropped file's";

  /* Heap reuse scans the marked-deleted heap files in tracker order and takes the first one it may reuse, so the
   * ones that other tests left can come before the dropped file. Take them as the reuse candidates. */
  const vfid_set candidates = marked_deleted_heap_files ();
  ASSERT_EQ (candidates.count ({dropped_hfid.vfid.volid, dropped_hfid.vfid.fileid}), 1U)
      << "the dropped heap file is not in the tracker dump as marked deleted";

  auto create_heap =[this, &new_hfids] ()
  {
    HFID new_hfid;
    if (xheap_create (thread_p, &new_hfid, &class_oid, false) != NO_ERROR)
      {
	return false;
      }
    (void) xtran_server_commit (thread_p, false);
    new_hfids.push_back (new_hfid);
    return true;
  };

  /* Each new heap that reuses another candidate removes it. A new heap that is not a candidate is a new file: the
   * scan rejected every candidate, the dropped file included. So the loop examines the dropped file before it
   * ends, whatever the number of candidates before it. */
  bool reused_while_t_active = false;
  bool dropped_file_rejected = false;
  for (size_t i = 0; i <= candidates.size () && !reused_while_t_active && !dropped_file_rejected; i++)
    {
      ASSERT_TRUE (create_heap ());
      const VFID &new_vfid = new_hfids.back ().vfid;
      reused_while_t_active = VFID_EQ (&new_vfid, &dropped_hfid.vfid);
      dropped_file_rejected = candidates.count ({new_vfid.volid, new_vfid.fileid}) == 0;
    }
  ASSERT_TRUE (reused_while_t_active || dropped_file_rejected) << "no new heap examined the dropped heap file";

  /* The fixture works on the last new heap from here. TearDown destroys it; the scope guard destroys the fixture's
   * own heap with the other new heaps. */
  (void) heap_scancache_end (thread_p, &scan_cache);
  std::swap (hfid, new_hfids.back ());
  ASSERT_TRUE (heap_oos_find_vfid (thread_p, &hfid, &oos_vfid, true));
  commit_current_tran ();
  start_heap_scan_cache (hfid, class_oid, scan_cache);

  OID heap_oid, old_oos_oid;
  ASSERT_NO_FATAL_FAILURE (insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid,
			   old_oos_oid));

  /* T updates the row and commits, which logs RVOOS_NOTIFY_VACUUM for the old chain under T's MVCCID. On a fatal
   * failure in the helper, the test ends here and the scope guard aborts and releases T. */
  OID new_oos_oid;
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, t_idx);
  ASSERT_NO_FATAL_FAILURE (update_row_to_new_oos (heap_oid, test_oos_utils::make_repeated_pattern_string (4096),
			   new_oos_oid));
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, worker_idx);
  logtb_release_tran_index (thread_p, t_idx);
  t_released = true;

  EXPECT_TRUE (wait_for_vacuum ([this, &old_oos_oid] { return oos_unreadable (old_oos_oid); }, 30))
      << "vacuum skipped the chain that T's UPDATE dropped in heap file " << hfid.vfid.volid << "|" << hfid.vfid.fileid
      << (VFID_EQ (&hfid.vfid, &dropped_hfid.vfid) ? ", which reuses the dropped file" : "");
  EXPECT_FALSE (oos_unreadable (new_oos_oid)) << "vacuum reclaimed the chain of the row's live version";
  EXPECT_FALSE (reused_while_t_active)
      << "a new heap reused the dropped heap file while T, whose MVCCID precedes the drop, was active";
  if (reused_while_t_active)
    {
      /* the dropped file is in use, so the check below that it is reusable again would only add a false failure */
      return;
    }

  /* With T gone, the dropped file is reusable again once the oldest visible MVCCID passes the drop. Wait with the
   * check that heap reuse makes. */
  EXPECT_TRUE (wait_for_vacuum ([&dropped_hfid]
  {
    bool is_dropped = true;
    return (vacuum_is_file_dropped (thread_p, &is_dropped, &dropped_hfid.vfid,
				    log_Gl.mvcc_table.get_global_oldest_visible ()) == NO_ERROR && !is_dropped);
  }, 30));
  bool reused_after_t = false;
  for (size_t i = 0; i <= candidates.size () && !reused_after_t; i++)
    {
      ASSERT_TRUE (create_heap ());
      reused_after_t = VFID_EQ (&new_hfids.back ().vfid, &dropped_hfid.vfid);
    }
  EXPECT_TRUE (reused_after_t) << "the dropped heap file was not reused after T ended";
}

// ============================================================================
// TC-R7: Negative control — a live (never-deleted) row's OOS is never reclaimed
//
// Nothing else proves the drains are CAUSED by vacuum reclaiming dead versions
// rather than some incidental eager path. Closing several blocks and nudging
// the daemon must leave a live row's OOS fully intact.
// ============================================================================
TEST_F (OosRealVacuum, LiveRowNeverReclaimed)
{
  OID heap_oid, oos_oid;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, oos_oid);

  const int recs_one_row = oos_live_recs ();
  ASSERT_GT (recs_one_row, 0);

  /* Close several log blocks so the daemon has plenty of completed work to chew,
   * but never delete the row. */
  for (int i = 0; i < 3; i++)
    {
      close_log_block_containing (hfid, class_oid, scan_cache, current_log_blockid ());
    }

  /* A live row's OOS must NOT vanish no matter how often the daemon runs. */
  bool wrongly_drained = wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 3);
  EXPECT_FALSE (wrongly_drained) << "vacuum reclaimed the OOS of a live (undeleted) row";
  EXPECT_GE (oos_live_recs (), recs_one_row) << "live row's OOS record count shrank";

  RECDES still_there {};
  ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, still_there), NO_ERROR)
      << "live row's OOS must remain readable the whole time";
  ASSERT_GT (still_there.length, 0);
  recdes_free_data_area (&still_there);
}

// ============================================================================
// TC-R8: Multi-version forward chain — every stale version drains, newest lives
//
// Generalizes TC-R3's single stale version: INSERT(oos1) -> UPDATE(oos2) ->
// UPDATE(oos3) leaves TWO stale versions. Vacuum must reclaim oos1 AND oos2
// (the whole stale lineage), not just the immediately previous version.
// ============================================================================
TEST_F (OosRealVacuum, MultiVersionForwardChainDrains)
{
  OID heap_oid, oos1_oid;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, oos1_oid);

  const int recs_one_row = oos_live_recs ();
  ASSERT_GT (recs_one_row, 0);

  /* Pre-insert BOTH replacement OOS payloads before either update creates a dead
   * version. With every oos_insert finished before the first reclaim can happen,
   * the live daemon can never recycle a freed slot into a later insert — which
   * would otherwise alias an earlier OID onto a live record and make this test
   * flaky. The updates below only rewrite the heap row; they never insert OOS. */
  RECDES oos2_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096),
	     oos2_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos2 (&oos2_rec, recdes_free_data_area);
  OID oos2_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos2_rec, oos2_oid), NO_ERROR);

  RECDES oos3_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096),
	     oos3_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos3 (&oos3_rec, recdes_free_data_area);
  OID oos3_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos3_rec, oos3_oid), NO_ERROR);

  /* v1 -> v2 (now references oos2): the original version's oos1 becomes stale. */
  RECDES heap_rec_v2 {};
  ASSERT_EQ (build_heap_recdes_with_oos ({oos2_oid}, { (INT64) oos2_rec.length}, heap_rec_v2), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_v2 (&heap_rec_v2, recdes_free_data_area);
  ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, heap_rec_v2), NO_ERROR);
  commit_current_tran ();

  /* v2 -> v3 (now references oos3): oos2 becomes stale too — two stale versions. */
  RECDES heap_rec_v3 {};
  ASSERT_EQ (build_heap_recdes_with_oos ({oos3_oid}, { (INT64) oos3_rec.length}, heap_rec_v3), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_v3 (&heap_rec_v3, recdes_free_data_area);
  ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, heap_rec_v3), NO_ERROR);
  VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  commit_current_tran ();

  close_log_block_containing (hfid, class_oid, scan_cache, update_block);

  /* Both superseded versions (oos1, oos2) drain; only the newest (oos3) remains.
   * Poll on the records actually disappearing rather than the live-rec count: the
   * two concurrent chunk deletions can transiently undercount the stats walk. */
  ASSERT_TRUE (wait_for_vacuum ([this, &oos1_oid, &oos2_oid]
  {
    return oos_unreadable (oos1_oid) && oos_unreadable (oos2_oid);
  }, 60))
      << "vacuum did not drain the full stale lineage; live recs = " << oos_live_recs ();

  expect_oos_gone (oos1_oid, "first stale version OOS");
  expect_oos_gone (oos2_oid, "second stale version OOS");

  RECDES survivor {};
  ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oos3_oid, survivor), NO_ERROR)
      << "newest-version OOS must survive vacuum";
  recdes_free_data_area (&survivor);
}

// ============================================================================
// TC-R9: Chunk-boundary arithmetic — exactly one chunk vs. one byte over
//
// oos_insert keeps a single in-page chunk while stored length <= max_chunk and
// spills across pages otherwise. from_string_into_recdes appends a NUL byte, so
// a string of length N stores N+1 bytes: (max_chunk - 1) stores exactly
// max_chunk (1 chunk) and max_chunk stores max_chunk + 1 (spills to 2 chunks).
// oos_live_recs() counts one record per chunk, so this pins the count arithmetic
// at the boundary on both the insert and the reclaim walk.
// ============================================================================
TEST_F (OosRealVacuum, ChunkBoundaryExactSizes)
{
  const int max_chunk = bridge_oos_get_max_chunk_size_within_page ();
  ASSERT_GT (max_chunk, 1);

  OID heap_exact, oos_exact;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (max_chunk - 1), heap_exact, oos_exact);
  ASSERT_EQ (oos_live_recs (), 1) << "payload at the exact single-chunk boundary must be one chunk";

  OID heap_plus1, oos_plus1;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (max_chunk), heap_plus1, oos_plus1);
  ASSERT_EQ (oos_live_recs (), 3) << "payload one byte over the boundary must spill to two chunks";

  delete_row_and_close_block (heap_exact);
  delete_row_and_close_block (heap_plus1);

  ASSERT_TRUE (wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 60))
      << "boundary-sized OOS chains not fully reclaimed; live recs = " << oos_live_recs ();

  expect_oos_gone (oos_exact, "exact single-chunk-boundary OOS");
  expect_oos_gone (oos_plus1, "one-over-boundary 2-chunk OOS");
}

// ============================================================================
// TC-R10: Re-vacuum after a full drain is idempotent (no-crash double pass)
//
// After a drain, waking the daemon again over the now-empty chains must keep
// the count at 0 and must not crash. Guards the double-pass path (distinct from
// crash recovery, which is out of scope for this file).
// ============================================================================
TEST_F (OosRealVacuum, ReVacuumAfterDrainIsIdempotent)
{
  OID heap_oid, oos_oid;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, oos_oid);
  ASSERT_GT (oos_live_recs (), 0);

  delete_row_and_close_block (heap_oid);
  ASSERT_TRUE (wait_for_vacuum ([this] { return oos_live_recs () == 0; }, 60))
      << "vacuum did not drain; live recs = " << oos_live_recs ();
  expect_oos_gone (oos_oid, "drained OOS");

  /* Wake the daemon repeatedly over the already-empty chains. */
  for (int i = 0; i < 20; i++)
    {
      (void) vacuum_wakeup_master_daemon ();
      std::this_thread::sleep_for (std::chrono::milliseconds (50));
    }

  EXPECT_EQ (oos_live_recs (), 0) << "re-vacuum after drain disturbed the empty OOS file";
  expect_oos_gone (oos_oid, "drained OOS after re-vacuum");
}

static bool
insert_id_vacuumed (const OID &oid)
{
  VPID vpid;
  VPID_GET_FROM_OID (&vpid, &oid);
  PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (page == NULL)
    {
      er_clear ();
      return false;
    }
  RECDES rec {};
  MVCC_REC_HEADER mvcc_header;
  bool vacuumed = spage_get_record (thread_p, page, oid.slotid, &rec, PEEK) == S_SUCCESS
		  && or_mvcc_get_header (&rec, &mvcc_header) == NO_ERROR
		  && !MVCC_IS_FLAG_SET (&mvcc_header, OR_MVCC_FLAG_VALID_INSID);
  pgbuf_unfix_and_init (thread_p, page);
  return vacuumed;
}

// ============================================================================
// TC-R11: Vacuum waits for the heap header without holding the last heap page
//
// heap_alloc_new_pages holds the heap header and then latches the last heap page. Page latches have
// no deadlock detection, so a vacuum worker that holds the last page while it waits for the header
// stalls both sides until the latch timeout. The test thread plays the allocator: it holds the header
// until the vacuum worker queues on it, then checks that the last page is free and that the real
// allocator finishes.
// ============================================================================
static int slot_record_type (const OID &oid);
static bool row_removed (int record_type);

TEST_F (OosRealVacuum, VacuumWaitsForHeapHeaderWithoutHoldingLastPage)
{
  RECDES oos_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096), oos_rec),
	     NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);
  OID oos_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid), NO_ERROR);

  RECDES heap_rec {};
  ASSERT_EQ (build_heap_recdes_with_oos ({oos_oid}, { (INT64) oos_rec.length}, heap_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_heap (&heap_rec, recdes_free_data_area);

  VPID last_vpid = VPID_INITIALIZER;
  PGBUF_WATCHER last_watcher;
  ASSERT_EQ (heap_alloc_new_pages (thread_p, &hfid, 1, &last_vpid, &last_watcher, NULL), NO_ERROR);
  HEAP_OPERATION_CONTEXT insert_ctx;
  heap_create_insert_context (&insert_ctx, &hfid, &class_oid, &heap_rec, &scan_cache);
  ASSERT_EQ (heap_insert_logical (thread_p, &insert_ctx, &last_watcher), NO_ERROR);
  OID heap_oid = insert_ctx.res_oid;
  ASSERT_EQ (heap_oid.pageid, last_vpid.pageid);
  ASSERT_EQ (heap_oid.volid, last_vpid.volid);

  /* Keep a second live row on last_vpid so deleting heap_oid does not deallocate the page. */
  PGBUF_WATCHER anchor_watcher;
  PGBUF_INIT_WATCHER (&anchor_watcher, PGBUF_ORDERED_HEAP_NORMAL, &hfid);
  ASSERT_EQ (pgbuf_ordered_fix (thread_p, &last_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &anchor_watcher), NO_ERROR);
  RECDES anchor_rec {};
  ASSERT_EQ (build_plain_heap_recdes (64, anchor_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_anchor (&anchor_rec, recdes_free_data_area);
  HEAP_OPERATION_CONTEXT anchor_ctx;
  heap_create_insert_context (&anchor_ctx, &hfid, &class_oid, &anchor_rec, &scan_cache);
  ASSERT_EQ (heap_insert_logical (thread_p, &anchor_ctx, &anchor_watcher), NO_ERROR);
  ASSERT_EQ (anchor_ctx.res_oid.pageid, last_vpid.pageid);
  commit_current_tran ();

  /* Delete the OOS row so vacuum reaches VACUUM_RECORD_REMOVE and needs the OOS VFID from the heap header. */
  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
  VACUUM_LOG_BLOCKID delete_block = current_log_blockid ();
  commit_current_tran ();

  /* Take the header before the delete's log block closes, so vacuum cannot reach the row first. */
  VPID header_vpid;
  header_vpid.volid = hfid.vfid.volid;
  header_vpid.pageid = hfid.hpgid;
  PGBUF_WATCHER header_watcher;
  PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &hfid);
  ASSERT_EQ (pgbuf_ordered_fix (thread_p, &header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &header_watcher), NO_ERROR);

  /* Ending a transaction requires that it hold no pages, so close the delete's log block with OOS
   * inserts, which are not MVCC operations, and with the log flush a commit would do. Vacuum skips
   * blocks near the end of the flushed log. */
  bool log_advanced = true;
  for (int guard = 0; log_advanced && current_log_blockid () <= delete_block + 1; guard++)
    {
      OID filler_oid = OID_INITIALIZER;
      log_advanced = guard < 20000
		     && test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, filler_oid) == NO_ERROR;
    }
  if (log_advanced)
    {
      flush_log_through_last_record ();
    }

  const bool vacuum_waits_for_header = log_advanced
				       && wait_for_vacuum ([&header_watcher] { return pgbuf_has_any_waiters (header_watcher.pgptr); }, 60);
  bool last_page_free = false;
  bool allocation_finished = false;
  if (vacuum_waits_for_header)
    {
      PAGE_PTR last_page = pgbuf_fix (thread_p, &last_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_CONDITIONAL_LATCH);
      last_page_free = last_page != NULL;
      if (last_page_free)
	{
	  pgbuf_unfix_and_init (thread_p, last_page);

	  /* Only now is the allocator safe to run: with the last page held by vacuum it would block. */
	  VPID next_vpid = VPID_INITIALIZER;
	  PGBUF_WATCHER next_watcher;
	  allocation_finished = heap_alloc_new_pages (thread_p, &hfid, 1, &next_vpid, &next_watcher, NULL) == NO_ERROR;
	  if (allocation_finished)
	    {
	      pgbuf_ordered_unfix (thread_p, &next_watcher);
	    }
	}
      er_clear ();
    }
  pgbuf_ordered_unfix (thread_p, &header_watcher);
  commit_current_tran ();

  ASSERT_TRUE (log_advanced) << "OOS filler failed to close the delete's log block";
  ASSERT_TRUE (vacuum_waits_for_header) << "vacuum never queued on the heap header";
  EXPECT_TRUE (last_page_free)
      << "vacuum held the last heap page while it waited for the heap header; an allocator holding the header "
      "would wait for that page until the latch timeout";
  EXPECT_TRUE (!last_page_free || allocation_finished) << "heap_alloc_new_pages failed while vacuum waited";

  EXPECT_TRUE (wait_for_vacuum ([&heap_oid] { return row_removed (slot_record_type (heap_oid)); }, 60))
      << "vacuum did not remove the deleted row after the header was released";
  EXPECT_TRUE (wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, 60))
      << "vacuum did not reclaim the deleted row's OOS value after the header was released";
}

/* Record type in the row's slot. REC_UNKNOWN means the slot is gone, and -1 means the page cannot be fixed. */
static int
slot_record_type (const OID &oid)
{
  VPID vpid;
  VPID_GET_FROM_OID (&vpid, &oid);
  PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (page == NULL)
    {
      er_clear ();
      return -1;
    }
  SPAGE_SLOT *slot = spage_get_slot (page, oid.slotid);
  int type = slot != NULL ? (int) slot->record_type : (int) REC_UNKNOWN;
  pgbuf_unfix_and_init (thread_p, page);
  return type;
}

/* OID of the forward record a REC_RELOCATION slot points to, or the null OID. */
static OID
forward_oid_of (const OID &oid)
{
  VPID vpid;
  VPID_GET_FROM_OID (&vpid, &oid);
  PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (page == NULL)
    {
      er_clear ();
      return oid_Null_oid;
    }
  OID forward_oid = OID_INITIALIZER;
  RECDES forward_recdes;
  forward_recdes.data = (char *) &forward_oid;
  forward_recdes.area_size = sizeof (forward_oid);
  const bool copied = spage_get_record (thread_p, page, oid.slotid, &forward_recdes, COPY) == S_SUCCESS;
  pgbuf_unfix_and_init (thread_p, page);
  return copied ? forward_oid : oid_Null_oid;
}

/* Page of the forward record a REC_RELOCATION slot points to, or NULL_PAGEID. */
static PAGEID
forward_page_of (const OID &oid)
{
  return forward_oid_of (oid).pageid;
}

static bool
row_removed (int record_type)
{
  return record_type == REC_UNKNOWN || record_type == REC_MARKDELETED || record_type == REC_DELETED_WILL_REUSE;
}

/* HEAP_PAGE_VACUUM_STATUS of the row's page, or -1 if the page cannot be fixed. */
static int
page_vacuum_status (const OID &oid)
{
  VPID vpid;
  VPID_GET_FROM_OID (&vpid, &oid);
  PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
  if (page == NULL)
    {
      er_clear ();
      return -1;
    }
  int status = (int) heap_page_get_vacuum_status (thread_p, page);
  pgbuf_unfix_and_init (thread_p, page);
  return status;
}

/* What vacuum did with a deleted row while the test held the row's heap header past the page latch timeout. */
struct header_hold_observation
{
  VACUUM_LOG_BLOCKID delete_block = VACUUM_NULL_LOG_BLOCKID;
  bool log_advanced = false;
  bool vacuum_queued = false;
  bool header_lookup_failed = false;
  bool vacuum_still_waits = false;
  int type_while_held = -1;
  bool oos_readable_while_held = false;
  int type_after = -1;
  bool oos_reclaimed = false;
  int page_status_while_held = -1;
  int page_status_after = -1;
};

/* A plain row of a second heap, deleted by the same transaction in the log block after the OOS row's delete, or with
 * same_block in the same log block. Vacuum never needs an OOS file for it, so only the order of vacuum work decides
 * when it goes. */
struct unrelated_row
{
  HFID hfid = HFID_INITIALIZER;
  HEAP_SCANCACHE scan_cache;
  bool scan_started = false;
  OID oid = OID_INITIALIZER;
  bool same_block = false;
  VACUUM_LOG_BLOCKID delete_block = VACUUM_NULL_LOG_BLOCKID;
  long long removed_during_hold_ms = -1;
  bool removed_after_release = false;
};

constexpr int VACUUM_NARROW_RETRY_LOG_MASK =
	VACUUM_ER_LOG_ERROR | VACUUM_ER_LOG_BTREE | VACUUM_ER_LOG_HEAP | VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_JOBS;

static bool
has_narrow_retry_vacuum_logs ()
{
  return (prm_get_integer_value (PRM_ID_ER_LOG_VACUUM) & VACUUM_NARROW_RETRY_LOG_MASK)
	 == VACUUM_NARROW_RETRY_LOG_MASK;
}

static int
count_occurrences (const std::string &text, const std::string &needle)
{
  int n = 0;
  for (size_t pos = text.find (needle); pos != std::string::npos; pos = text.find (needle, pos + needle.size ()))
    {
      n++;
    }
  return n;
}

// ============================================================================
// TC-R12: A failed heap header lookup must not leak the OOS value of a deleted row (CBRD-27933)
//
// Runs with a short page latch timeout (CTest test_oos_real_vacuum_latch_timeout). The test thread holds the
// heap header past that timeout, so the vacuum worker's wait for the header fails while it prepares the
// deleted row. Vacuum must not remove the row's heap slot while it keeps the OOS value. Once the header is free
// again, both must be gone. Debug builds stop at a page latch timeout, because pgbuf_timed_sleep asserts when a
// thread with an infinite lock wait times out. There the fault injection FI_TEST_VACUUM_OOS_HEADER_WAIT_TIMEOUT
// makes the wait for the held header fail at once instead.
// ============================================================================
class OosRealVacuumHeaderHeld : public OosRealVacuum
{
  protected:
    int latch_timeout_msecs = 0;
    size_t server_log_start = 0;

    void SetUp () override
    {
      OosRealVacuum::SetUp ();
      latch_timeout_msecs = prm_get_integer_value (PRM_ID_PAGE_LATCH_TIMEOUT_IN_MSECS);
      if (latch_timeout_msecs > 10 * 1000)
	{
	  GTEST_SKIP () << "page latch timeout " << latch_timeout_msecs << " ms; set CUBRID_PAGE_LATCH_TIMEOUT_IN_MSECS";
	}
#if !defined (NDEBUG)
      ASSERT_TRUE (FI_INSERTED (FI_TEST_VACUUM_OOS_HEADER_WAIT_TIMEOUT))
	  << "a debug build stops at the page latch timeout; set CUBRID_FAULT_INJECTION_IDS="
	  << FI_TEST_VACUUM_OOS_HEADER_WAIT_TIMEOUT;
#endif
      server_log_start = server_log ().size ();
    }

    /* The server error log written since this case started. A boot in the same minute appends to the same file. */
    std::string server_log ()
    {
      std::ifstream in (er_get_msglog_filename ());
      std::string text ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char> ());
      return text.size () >= server_log_start ? text.substr (server_log_start) : text;
    }

    /* Each failed OOS file lookup of a vacuum worker logs one ER_VACUUM_OOS_LOOKUP_DEFERRED. */
    int deferrals ()
    {
      return count_occurrences (server_log (), "CODE = " + std::to_string (ER_VACUUM_OOS_LOOKUP_DEFERRED) + ",");
    }

    int interrupted_runs (VACUUM_LOG_BLOCKID block)
    {
      return count_occurrences (server_log (), "Processing log block " + std::to_string (block) + " is interrupted");
    }

    /* Seconds to wait for the next run of block: the master waits 1 second after its first interrupted run and twice as
     * long after each further one, up to 5 minutes (CBRD-28276), so a fixed window misses a rerun that comes after a
     * few interrupted runs. A run that is ending may not have logged its line yet, so the window covers the wait after
     * one more interrupted run. Call it when the cause of the interruption is removed. */
    int next_rerun_window_sec (VACUUM_LOG_BLOCKID block, int slack_sec)
    {
      const int shift = std::min (interrupted_runs (block), 9);
      const long long wait_sec = std::min (1LL << shift, 300LL);
      return (int) wait_sec + slack_sec;
    }

    /* Reads the server log every 5 ms and returns when each "interrupted" line of block appeared, in milliseconds
     * after the first. Waits at most first_within for the first line, and then window. The log's Time: stamps are not
     * used: they take the seconds from time () and the milliseconds from gettimeofday (), so a stamp can be one
     * second early. */
    std::vector<long long> watch_interrupted_runs (VACUUM_LOG_BLOCKID block, std::chrono::seconds first_within,
	std::chrono::seconds window)
    {
      using steady = std::chrono::steady_clock;
      const std::string line = "Processing log block " + std::to_string (block) + " is interrupted (";
      std::vector<long long> times;
      steady::time_point first {};
      steady::time_point deadline = steady::now () + first_within;
      std::streamoff offset = (std::streamoff) server_log_start;
      std::string pending;
      while (steady::now () < deadline)
	{
	  std::ifstream in (er_get_msglog_filename ());
	  in.seekg (0, std::ios::end);
	  if (in.tellg () < offset)
	    {
	      offset = 0;
	    }
	  in.seekg (offset);
	  const std::string chunk ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char> ());
	  const steady::time_point now = steady::now ();
	  offset += (std::streamoff) chunk.size ();
	  pending += chunk;
	  const size_t complete = pending.rfind ('\n');
	  if (complete != std::string::npos)
	    {
	      for (int found = count_occurrences (pending.substr (0, complete + 1), line); found > 0; found--)
		{
		  if (times.empty ())
		    {
		      first = now;
		      deadline = now + window;
		    }
		  times.push_back (std::chrono::duration_cast<std::chrono::milliseconds> (now - first).count ());
		}
	      pending.erase (0, complete + 1);
	    }
	  if (times.empty ())
	    {
	      (void) vacuum_wakeup_master_daemon ();
	    }
	  std::this_thread::sleep_for (std::chrono::milliseconds (5));
	}
      return times;
    }

    /* Release builds see vacuum queue on the held header. Debug builds never wait there, so they see the first
     * deferral instead. */
    bool vacuum_met_header (PAGE_PTR header_page, int deferrals_before)
    {
#if defined (NDEBUG)
      return pgbuf_has_any_waiters (header_page);
#else
      return deferrals () > deferrals_before;
#endif
    }

    /* OOS inserts are not MVCC operations, so they move the log past a block without giving vacuum work. */
    bool fill_log_past (VACUUM_LOG_BLOCKID block)
    {
      RECDES filler_rec {};
      if (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096), filler_rec)
	  != NO_ERROR)
	{
	  return false;
	}
      test_oos_utils::auto_freed_recdes_ptr defer_filler (&filler_rec, recdes_free_data_area);
      for (int guard = 0; current_log_blockid () <= block; guard++)
	{
	  OID filler_oid = OID_INITIALIZER;
	  if (guard >= 20000
	      || test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, filler_rec, filler_oid) != NO_ERROR)
	    {
	      return false;
	    }
	}
      return true;
    }

    /* Vacuum skips log blocks near the end of the flushed log. */
    static void flush_log ()
    {
      flush_log_through_last_record ();
    }

    bool close_block_with_oos_fillers (VACUUM_LOG_BLOCKID block)
    {
      if (!fill_log_past (block + 1))
	{
	  return false;
	}
      commit_current_tran ();
      flush_log ();
      return true;
    }

    /* Holds the heap header while the log blocks up to last_block close. A transaction must hold no pages when it
     * ends, so this one stays open until release_header. */
    bool hold_header_and_close_blocks (PGBUF_WATCHER &header_watcher, VACUUM_LOG_BLOCKID last_block)
    {
      VPID header_vpid = { hfid.hpgid, hfid.vfid.volid };
      PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &hfid);
      if (pgbuf_ordered_fix (thread_p, &header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &header_watcher) != NO_ERROR
	  || !fill_log_past (last_block + 1))
	{
	  return false;
	}
      flush_log ();
      return true;
    }

    void release_header (PGBUF_WATCHER &header_watcher)
    {
      er_clear ();
      if (header_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &header_watcher);
	}
      commit_current_tran ();
    }

    /* A second heap with one live plain row, plus a row with an OOS value on a new page of this heap. Both inserts
     * are vacuumed. vacuum_heap walks heaps in file id order, and the second heap comes after this one. */
    void prepare_unrelated_row (unrelated_row &other, OID &heap_oid, OID &oos_oid)
    {
      std::vector<HFID> lower;
      for (int attempt = 0; attempt < 20; attempt++)
	{
	  ASSERT_EQ (xheap_create (thread_p, &other.hfid, &class_oid, false), NO_ERROR);
	  if (other.hfid.vfid.fileid > hfid.vfid.fileid)
	    {
	      break;
	    }
	  lower.push_back (other.hfid);
	}
      for (HFID &h : lower)
	{
	  (void) xheap_destroy (thread_p, &h, &class_oid);
	}
      commit_current_tran ();
      ASSERT_GT (other.hfid.vfid.fileid, hfid.vfid.fileid);
      start_heap_scan_cache (other.hfid, class_oid, other.scan_cache);
      other.scan_started = true;
      RECDES plain_rec {};
      ASSERT_EQ (build_plain_heap_recdes (64, plain_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_plain (&plain_rec, recdes_free_data_area);
      ASSERT_EQ (heap_insert_mvcc (other.hfid, class_oid, other.scan_cache, plain_rec, other.oid), NO_ERROR);
      commit_current_tran ();

      insert_row_on_new_page (false, heap_oid, oos_oid);
      ASSERT_FALSE (HasFatalFailure ());

      /* Vacuum the inserts first, so the delete is the only vacuum the OOS row's page expects. The fillers go to the
       * second heap and leave that page alone. */
      close_log_block_containing (other.hfid, class_oid, other.scan_cache, current_log_blockid ());
      ASSERT_TRUE (wait_for_vacuum ([&heap_oid, &other]
      {
	return insert_id_vacuumed (heap_oid) && insert_id_vacuumed (other.oid);
      }, 60)) << "vacuum did not finish the inserts";
    }

    void drop_unrelated_row (unrelated_row &other)
    {
      if (other.scan_started)
	{
	  (void) heap_scancache_end (thread_p, &other.scan_cache);
	  other.scan_started = false;
	}
      if (!HFID_IS_NULL (&other.hfid))
	{
	  (void) xheap_destroy (thread_p, &other.hfid, &class_oid);
	  HFID_SET_NULL (&other.hfid);
	  commit_current_tran ();
	}
    }

    /* Inserts a row with a new OOS value on a new heap page. The header page also stores rows, and holding the
     * header would then block vacuum on the home page itself. A live row without OOS shares the page, so vacuum
     * never empties the page and removes it. With fill_page that row takes all but 256 bytes, so the first row
     * cannot grow in place. */
    void insert_row_on_new_page_for (HFID *target_hfid, VFID &target_oos_vfid, HEAP_SCANCACHE &target_scan,
				     bool fill_page, OID &heap_oid_out, OID &oos_oid_out)
    {
      RECDES oos_rec {};
      ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096),
		 oos_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);
      ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, target_oos_vfid, oos_rec, oos_oid_out), NO_ERROR);

      RECDES heap_rec {};
      ASSERT_EQ (build_heap_recdes_with_oos ({oos_oid_out}, { (INT64) oos_rec.length}, heap_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_heap (&heap_rec, recdes_free_data_area);

      VPID home_vpid = VPID_INITIALIZER;
      PGBUF_WATCHER home_watcher;
      ASSERT_EQ (heap_alloc_new_pages (thread_p, target_hfid, 1, &home_vpid, &home_watcher, NULL), NO_ERROR);
      HEAP_OPERATION_CONTEXT insert_ctx;
      heap_create_insert_context (&insert_ctx, target_hfid, &class_oid, &heap_rec, &target_scan);
      ASSERT_EQ (heap_insert_logical (thread_p, &insert_ctx, &home_watcher), NO_ERROR);
      heap_oid_out = insert_ctx.res_oid;
      ASSERT_EQ (heap_oid_out.pageid, home_vpid.pageid);
      ASSERT_EQ (heap_oid_out.volid, home_vpid.volid);

      PGBUF_WATCHER anchor_watcher;
      PGBUF_INIT_WATCHER (&anchor_watcher, PGBUF_ORDERED_HEAP_NORMAL, target_hfid);
      ASSERT_EQ (pgbuf_ordered_fix (thread_p, &home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &anchor_watcher), NO_ERROR);
      const int anchor_size = fill_page ? DB_ALIGN (spage_get_free_space (thread_p, anchor_watcher.pgptr) - 256,
			      INT_ALIGNMENT) : 64;
      RECDES anchor_rec {};
      ASSERT_EQ (build_plain_heap_recdes (anchor_size, anchor_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_anchor (&anchor_rec, recdes_free_data_area);
      HEAP_OPERATION_CONTEXT anchor_ctx;
      heap_create_insert_context (&anchor_ctx, target_hfid, &class_oid, &anchor_rec, &target_scan);
      ASSERT_EQ (heap_insert_logical (thread_p, &anchor_ctx, &anchor_watcher), NO_ERROR);
      ASSERT_EQ (anchor_ctx.res_oid.pageid, home_vpid.pageid);
      commit_current_tran ();
    }

    void insert_row_on_new_page (bool fill_page, OID &heap_oid_out, OID &oos_oid_out)
    {
      insert_row_on_new_page_for (&hfid, oos_vfid, scan_cache, fill_page, heap_oid_out, oos_oid_out);
    }

    header_hold_observation observe_delete_with_header_held (const char *label, OID &heap_oid, const OID &oos_oid,
	bool stop_vacuum = false, unrelated_row *other = nullptr)
    {
      const char *hold_env = std::getenv ("OOS_TEST_HEADER_HOLD_MSECS");
      const int hold_msecs = hold_env != NULL ? std::atoi (hold_env) : other != nullptr ? 60 * 1000 :
			     3 * latch_timeout_msecs;
      header_hold_observation obs;

      /* Read before the delete. With an unrelated row in the next block, vacuum can take the delete's block as soon as
       * it commits, so nothing slow may run between the commit and the header fix. */
      const int deferrals_before = deferrals ();
      /* Two deletes fit in a log block that they start. */
      if (other != nullptr && other->same_block && !fill_log_past (current_log_blockid ()))
	{
	  return obs;
	}
      if (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid) != NO_ERROR)
	{
	  return obs;
	}
      const VACUUM_LOG_BLOCKID delete_block = obs.delete_block = current_log_blockid ();
      VACUUM_LOG_BLOCKID last_block = delete_block;
      if (other != nullptr)
	{
	  /* The open transaction keeps vacuum off the first block until the header is held. */
	  if (!other->same_block && !fill_log_past (delete_block))
	    {
	      return obs;
	    }
	  if (heap_delete_mvcc (other->hfid, class_oid, other->scan_cache, other->oid) != NO_ERROR)
	    {
	      return obs;
	    }
	  other->delete_block = last_block = current_log_blockid ();
	}
      commit_current_tran ();

      VPID header_vpid;
      header_vpid.volid = hfid.vfid.volid;
      header_vpid.pageid = hfid.hpgid;
      PGBUF_WATCHER header_watcher;
      PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &hfid);
      if (pgbuf_ordered_fix (thread_p, &header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &header_watcher) != NO_ERROR)
	{
	  return obs;
	}

      /* A transaction must hold no pages when it ends, so OOS inserts and a log flush close the block. */
      obs.log_advanced = fill_log_past (last_block + 1);
      if (obs.log_advanced)
	{
	  flush_log ();
	}

      obs.vacuum_queued = obs.log_advanced && wait_for_vacuum ([this, &header_watcher, deferrals_before]
      {
	return vacuum_met_header (header_watcher.pgptr, deferrals_before);
      }, 60);
      obs.page_status_while_held = page_vacuum_status (heap_oid);
      printf ("[CBRD-27933] %s: page latch timeout %d ms; vacuum workers %d; delete log block %lld; "
	      "page vacuum status %d; vacuum queued on heap header %d|%d: %d\n", label, latch_timeout_msecs,
	      prm_get_integer_value (PRM_ID_VACUUM_WORKER_COUNT), (long long) delete_block, obs.page_status_while_held,
	      header_vpid.volid, header_vpid.pageid, (int) obs.vacuum_queued);
      if (other != nullptr)
	{
	  printf ("[CBRD-27933] %s: unrelated row %d|%d|%d of heap %d|%d|%d deleted in log block %lld\n", label,
		  other->oid.volid, other->oid.pageid, other->oid.slotid, other->hfid.hpgid, other->hfid.vfid.volid,
		  other->hfid.vfid.fileid, (long long) other->delete_block);
	}
      fflush (stdout);
      const auto hold_start = std::chrono::steady_clock::now ();
      auto held_for = [&hold_start]
      {
	return (long long) std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now ()
	    - hold_start).count ();
      };
      if (obs.vacuum_queued && stop_vacuum)
	{
	  /* Stopping the workers does not wake a worker that waits for a page latch. The call returns after that wait
	   * ends. */
	  vacuum_stop_workers (thread_p);
	}
      else if (obs.vacuum_queued)
	{
	  while (held_for () < hold_msecs)
	    {
	      if (other != nullptr && other->removed_during_hold_ms < 0 && row_removed (slot_record_type (other->oid)))
		{
		  other->removed_during_hold_ms = held_for ();
		}
	      if (other != nullptr && other->removed_during_hold_ms >= 0 && deferrals () > deferrals_before)
		{
		  break;
		}
	      std::this_thread::sleep_for (std::chrono::milliseconds (std::min (100LL, hold_msecs - held_for ())));
	    }
	}
      const long long held_ms = held_for ();
      obs.header_lookup_failed = deferrals () > deferrals_before;
      obs.vacuum_still_waits = pgbuf_has_any_waiters (header_watcher.pgptr);
      obs.type_while_held = slot_record_type (heap_oid);
      obs.oos_readable_while_held = !oos_unreadable (oos_oid);
      printf ("[CBRD-27933] %s: header held for %lld ms%s: vacuum waits=%d, slot type=%d, oos readable=%d\n", label,
	      held_ms, stop_vacuum ? " until vacuum workers stopped" : "", (int) obs.vacuum_still_waits,
	      obs.type_while_held, (int) obs.oos_readable_while_held);
      if (other != nullptr)
	{
	  printf ("[CBRD-27933] %s: unrelated row removed during hold: %d, after %lld ms of %lld\n", label,
		  (int) (other->removed_during_hold_ms >= 0), other->removed_during_hold_ms, held_ms);
	}
      fflush (stdout);
      er_clear ();
      pgbuf_ordered_unfix (thread_p, &header_watcher);
      commit_current_tran ();

      obs.oos_reclaimed = stop_vacuum ? oos_unreadable (oos_oid)
			  : wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, 30);
      obs.type_after = slot_record_type (heap_oid);
      obs.page_status_after = page_vacuum_status (heap_oid);
      printf ("[CBRD-27933] %s: header released: slot type=%d, oos reclaimed=%d, page vacuum status %d\n", label,
	      obs.type_after, (int) obs.oos_reclaimed, obs.page_status_after);
      if (other != nullptr)
	{
	  other->removed_after_release = wait_for_vacuum ([other] { return row_removed (slot_record_type (other->oid)); },
					 30);
	  printf ("[CBRD-27933] %s: unrelated row removed after release: %d\n", label, (int) other->removed_after_release);
	}
      fflush (stdout);
      return obs;
    }

    static void expect_no_leak (const header_hold_observation &obs)
    {
      ASSERT_TRUE (obs.log_advanced) << "OOS filler failed to close the delete's log block";
      ASSERT_TRUE (obs.vacuum_queued) << "vacuum never queued on the heap header";
      EXPECT_FALSE (row_removed (obs.type_while_held) && obs.oos_readable_while_held)
	  << "vacuum removed the deleted row's heap slot while its OOS value stayed stored";
      EXPECT_TRUE (row_removed (obs.type_after)) << "vacuum never removed the deleted row";
      EXPECT_TRUE (obs.oos_reclaimed) << "vacuum never reclaimed the deleted row's OOS value";
    }

    /* Deletes the row on its own page and the unrelated row in one log block, then holds the row's home page, not the
     * header, past the page latch timeout (CBRD-27979). The unrelated heap comes after this one, so vacuum reaches
     * its row during the hold only if it skips the page whose fix timed out. Returns the hold time at which the
     * unrelated row went, or -1. */
    long long observe_delete_with_home_page_held (OID &heap_oid, unrelated_row &other, bool &vacuum_queued)
    {
      vacuum_queued = false;
      /* Two deletes fit in a log block that they start. */
      if (!fill_log_past (current_log_blockid ())
	  || heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid) != NO_ERROR
	  || heap_delete_mvcc (other.hfid, class_oid, other.scan_cache, other.oid) != NO_ERROR)
	{
	  return -1;
	}
      const VACUUM_LOG_BLOCKID block = current_log_blockid ();
      commit_current_tran ();

      VPID home_vpid = { heap_oid.pageid, heap_oid.volid };
      PGBUF_WATCHER home_watcher;
      PGBUF_INIT_WATCHER (&home_watcher, PGBUF_ORDERED_HEAP_NORMAL, &hfid);
      if (pgbuf_ordered_fix (thread_p, &home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &home_watcher) != NO_ERROR)
	{
	  return -1;
	}
      vacuum_queued = fill_log_past (block + 1);
      if (vacuum_queued)
	{
	  flush_log ();
	  vacuum_queued = wait_for_vacuum ([&home_watcher] { return pgbuf_has_any_waiters (home_watcher.pgptr); }, 60);
	}
      const auto hold_start = std::chrono::steady_clock::now ();
      long long held_ms = 0;
      long long removed_ms = -1;
      while (vacuum_queued && held_ms < 60 * 1000)
	{
	  if (row_removed (slot_record_type (other.oid)))
	    {
	      removed_ms = held_ms;
	      break;
	    }
	  std::this_thread::sleep_for (std::chrono::milliseconds (100));
	  held_ms = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now ()
		    - hold_start).count ();
	}
      printf ("[CBRD-27979] home page held: latch timeout %d ms, vacuum queued %d, unrelated row removed after %lld ms"
	      " (-1: not during the hold), held row slot type %d\n", latch_timeout_msecs, (int) vacuum_queued,
	      removed_ms, slot_record_type (heap_oid));
      fflush (stdout);
      er_clear ();
      pgbuf_ordered_unfix (thread_p, &home_watcher);
      commit_current_tran ();
      return removed_ms;
    }
};

TEST_F (OosRealVacuumHeaderHeld, HomeRowOosReclaimedAfterHeaderLookupFailure)
{
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  insert_row_on_new_page (false, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_EQ (slot_record_type (heap_oid), (int) REC_HOME);

  expect_no_leak (observe_delete_with_header_held ("REC_HOME", heap_oid, oos_oid));
}

// A header lookup that fails while the server shuts down must leave the deleted row for vacuum after restart.
TEST_F (OosRealVacuumHeaderHeld, ShutdownDuringHeaderLookupFailureLeavesHomeRowToVacuum)
{
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  insert_row_on_new_page (false, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  const header_hold_observation obs = observe_delete_with_header_held ("REC_HOME shutdown", heap_oid, oos_oid, true);
  ASSERT_TRUE (obs.log_advanced) << "OOS filler failed to close the delete's log block";
  ASSERT_TRUE (obs.vacuum_queued) << "vacuum never queued on the heap header";
  EXPECT_FALSE (row_removed (obs.type_after) && !obs.oos_reclaimed)
      << "vacuum stopped with the deleted row's heap slot removed and its OOS value still stored";
}

TEST_F (OosRealVacuumHeaderHeld, RelocatedRowOosReclaimedAfterHeaderLookupFailure)
{
  /* A forward record on the header page would make vacuum wait for the header to latch the forward page,
   * before it reaches the OOS lookup. */
  fill_header_page ();
  ASSERT_FALSE (HasFatalFailure ());
  OID heap_oid = OID_INITIALIZER, old_oos_oid = OID_INITIALIZER;
  insert_row_on_new_page (true, heap_oid, old_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  /* The heap relocates a row that grows past the free space of its page. */
  RECDES oos_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096), oos_rec),
	     NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);
  OID oos_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid), NO_ERROR);
  RECDES grown_rec {};
  ASSERT_EQ (build_heap_recdes_with_oos ({oos_oid}, { (INT64) oos_rec.length}, grown_rec, 2048), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_grown (&grown_rec, recdes_free_data_area);
  ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, grown_rec), NO_ERROR);
  const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  commit_current_tran ();
  ASSERT_EQ (slot_record_type (heap_oid), (int) REC_RELOCATION);
  ASSERT_NE (forward_page_of (heap_oid), hfid.hpgid) << "the forward record must not live on the header page";

  /* Let vacuum finish the update first, so the only header lookup left is the one for the delete. */
  close_log_block_containing (hfid, class_oid, scan_cache, update_block);
  ASSERT_TRUE (wait_for_vacuum ([this, &old_oos_oid] { return oos_unreadable (old_oos_oid); }, 60))
      << "vacuum did not reclaim the superseded version's OOS value";

  expect_no_leak (observe_delete_with_header_held ("REC_RELOCATION", heap_oid, oos_oid));
}

// While the OOS lookup of one heap keeps failing, vacuum must still reach a later log block of another heap. With one
// vacuum worker (CUBRID_VACUUM_WORKER_COUNT=1), a worker that retries the failing page in place never gets there.
TEST_F (OosRealVacuumHeaderHeld, UnrelatedHeapVacuumedWhileHeaderLookupKeepsFailing)
{
  unrelated_row other;
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  prepare_unrelated_row (other, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  const header_hold_observation obs = observe_delete_with_header_held ("unrelated heap", heap_oid, oos_oid, false,
				      &other);
  drop_unrelated_row (other);

  expect_no_leak (obs);
  EXPECT_TRUE (obs.header_lookup_failed) << "vacuum did not fail the OOS lookup while the header was held";
  EXPECT_GE (other.removed_during_hold_ms, 0)
      << "vacuum never reached the unrelated heap's later log block while the OOS lookup kept failing";
}

// A failed OOS file lookup leaves the rest of its log block to vacuum. The unrelated heap comes after the failing
// one, so a worker that gave up the block at the failure would not reach its row until the header is free.
TEST_F (OosRealVacuumHeaderHeld, UnrelatedRowInSameBlockVacuumedWhileHeaderLookupKeepsFailing)
{
  unrelated_row other;
  other.same_block = true;
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  prepare_unrelated_row (other, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  const header_hold_observation obs = observe_delete_with_header_held ("unrelated row in the same block", heap_oid,
				      oos_oid, false, &other);
  drop_unrelated_row (other);

  ASSERT_EQ (other.delete_block, obs.delete_block) << "both deletes must share one log block";
  expect_no_leak (obs);
  EXPECT_TRUE (obs.header_lookup_failed) << "vacuum did not fail the OOS lookup while the header was held";
  EXPECT_GE (other.removed_during_hold_ms, 0)
      << "vacuum left the rest of the log block while the OOS lookup of another heap kept failing";
  EXPECT_TRUE (other.removed_after_release);
}

// A heap page whose fix times out leaves the rest of its log block to vacuum, and the next run of the block vacuums
// the page (CBRD-27979). The test holds the deleted row's home page, so the heap header and the OOS lookup are free.
// With one vacuum worker, a worker that retried the page in place or gave up the block at the failure would not reach
// the unrelated heap, which comes after this one, until the page is free. Debug builds stop at a page latch timeout.
TEST_F (OosRealVacuumHeaderHeld, UnrelatedRowInSameBlockVacuumedWhileHomePageFixTimesOut)
{
#if !defined (NDEBUG)
  GTEST_SKIP () << "a debug build stops at the page latch timeout";
#endif
  unrelated_row other;
  other.same_block = true;
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  prepare_unrelated_row (other, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  bool vacuum_queued = false;
  const long long removed_ms = observe_delete_with_home_page_held (heap_oid, other, vacuum_queued);
  const bool held_row_vacuumed = wait_for_vacuum ([this, &heap_oid, &oos_oid]
  {
    return row_removed (slot_record_type (heap_oid)) && oos_unreadable (oos_oid);
  }, 30);
  printf ("[CBRD-27979] home page released: slot type %d, oos reclaimed %d\n", slot_record_type (heap_oid),
	  (int) oos_unreadable (oos_oid));
  drop_unrelated_row (other);

  ASSERT_TRUE (vacuum_queued) << "vacuum never queued on the held home page";
  EXPECT_GE (removed_ms, latch_timeout_msecs / 2)
      << "vacuum did not reach the unrelated row of the same log block while the home page fix timed out";
  EXPECT_TRUE (held_row_vacuumed) << "a later run of the block did not vacuum the skipped page";
}

// One run of a log block defers the OOS lookup of one heap and skips a page of another. A rerun limited to the
// deferred heap (CBRD-28819) would complete the block without the skipped page, so its row must go in a rerun while
// the lookup of the first heap still fails (CBRD-27979). Debug builds stop at a page latch timeout.
TEST_F (OosRealVacuumHeaderHeld, SkippedPageIsVacuumedWhileHeaderLookupOfAnotherHeapKeepsFailing)
{
#if !defined (NDEBUG)
  GTEST_SKIP () << "a debug build stops at the page latch timeout";
#endif
  unrelated_row other;
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  prepare_unrelated_row (other, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  /* Two deletes fit in a log block that they start. */
  ASSERT_TRUE (fill_log_past (current_log_blockid ()));
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
  ASSERT_EQ (heap_delete_mvcc (other.hfid, class_oid, other.scan_cache, other.oid), NO_ERROR);
  ASSERT_EQ (current_log_blockid (), block) << "both deletes must share one log block";
  commit_current_tran ();

  VPID other_vpid = { other.oid.pageid, other.oid.volid };
  PGBUF_WATCHER header_watcher, other_watcher;
  PGBUF_INIT_WATCHER (&other_watcher, PGBUF_ORDERED_HEAP_NORMAL, &other.hfid);
  const bool other_held = pgbuf_ordered_fix (thread_p, &other_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &other_watcher)
			  == NO_ERROR;
  const bool header_held = hold_header_and_close_blocks (header_watcher, block);
  const bool interrupted = other_held && header_held
			   && wait_for_vacuum ([this, block] { return interrupted_runs (block) >= 1; }, 60);
  const int rerun_window = next_rerun_window_sec (block, 10);
  if (other_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &other_watcher);
    }
  const bool removed_in_rerun = interrupted && wait_for_vacuum ([&other]
  {
    return row_removed (slot_record_type (other.oid));
  }, rerun_window);
  const int last_window = next_rerun_window_sec (block, 10);
  release_header (header_watcher);
  const bool oos_reclaimed = wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, last_window);
  const int lookups_deferred = deferrals ();
  printf ("[CBRD-27979] skipped page and deferred heap: interrupted %d, skipped row removed in a rerun %d,"
	  " deferrals %d, oos reclaimed %d\n", (int) interrupted, (int) removed_in_rerun, lookups_deferred,
	  (int) oos_reclaimed);
  drop_unrelated_row (other);

  ASSERT_TRUE (interrupted) << "vacuum never left the block for a later run";
  EXPECT_GE (lookups_deferred, 1) << "vacuum did not fail the OOS lookup while the header was held";
  EXPECT_TRUE (removed_in_rerun) << "the rerun of the block left out the skipped page";
  EXPECT_TRUE (oos_reclaimed);
}

// Every page of a heap repeats the OOS file lookup. While it fails, a run of the log block must look up that heap
// once, not once per page. With a real latch timeout each lookup waits for the header.
TEST_F (OosRealVacuumHeaderHeld, FailingHeapCostsOneLookupPerRun)
{
  OID heap_oids[2], oos_oids[2];
  for (int i = 0; i < 2; i++)
    {
      insert_row_on_new_page (false, heap_oids[i], oos_oids[i]);
      ASSERT_FALSE (HasFatalFailure ());
    }
  ASSERT_NE (heap_oids[0].pageid, heap_oids[1].pageid);
  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&heap_oids]
  {
    return insert_id_vacuumed (heap_oids[0]) && insert_id_vacuumed (heap_oids[1]);
  }, 60)) << "vacuum did not finish the inserts";

  /* Two deletes fit in a log block that they start. */
  ASSERT_TRUE (fill_log_past (current_log_blockid ()));
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  for (OID &heap_oid : heap_oids)
    {
      ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
    }
  ASSERT_EQ (current_log_blockid (), block) << "both deletes must share one log block";
  commit_current_tran ();

  PGBUF_WATCHER header_watcher;
  const bool held = hold_header_and_close_blocks (header_watcher, block);
  const bool rerun = held && wait_for_vacuum ([this, block] { return interrupted_runs (block) >= 3; }, 120);
  bool kept = true;
  for (int i = 0; i < 2; i++)
    {
      kept = kept && !row_removed (slot_record_type (heap_oids[i])) && !oos_unreadable (oos_oids[i]);
    }
  release_header (header_watcher);

  ASSERT_TRUE (held) << "OOS filler failed to close the delete's log block";
  ASSERT_TRUE (rerun) << "vacuum did not run the delete's log block three times while the header was held";
  EXPECT_TRUE (kept) << "vacuum removed a deleted row of the failing heap, or its OOS value, while the header was held";
  EXPECT_TRUE (wait_for_vacuum ([this, &oos_oids]
  {
    return oos_unreadable (oos_oids[0]) && oos_unreadable (oos_oids[1]);
  }, 30)) << "vacuum never reclaimed the OOS values after the header was released";
  for (OID &heap_oid : heap_oids)
    {
      EXPECT_TRUE (row_removed (slot_record_type (heap_oid))) << "vacuum never removed a deleted row";
    }
  const int runs = interrupted_runs (block);
  const int lookups = deferrals ();
  printf ("[CBRD-27933] one lookup per run: block %lld interrupted %d times, %d deferred lookups\n", (long long) block,
	  runs, lookups);
  fflush (stdout);
  EXPECT_EQ (lookups, runs) << "a run of the log block looked up the failing heap's OOS file once per page";
}

// A failure that comes back at once must not run its log block again about once a second for as long as it lasts
// (CBRD-28276). The block waits 1 second after its first interrupted run and twice as long after each further one, so
// it runs at 0, 1, 3 and 7 seconds and next at 15. The master logs each run here at the error level, because the wait
// grows each time, and the worker does not log it again.
TEST_F (OosRealVacuumHeaderHeld, LastingFailureWaitsTwiceAsLongAfterEachRun)
{
#if defined (NDEBUG)
  GTEST_SKIP () << "a real page latch timeout adds its own wait to each run";
#endif
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  insert_row_on_new_page (false, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&heap_oid] { return insert_id_vacuumed (heap_oid); }, 60))
      << "vacuum did not finish the insert";

  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  commit_current_tran ();

  PGBUF_WATCHER header_watcher;
  const bool held = hold_header_and_close_blocks (header_watcher, block);
  /* With one run a second, 10 or 11 runs would start in this window. */
  const int window_s = 10;
  const std::vector<long long> times = held ? watch_interrupted_runs (block, std::chrono::seconds (30),
				       std::chrono::seconds (window_s)) : std::vector<long long> ();
  const bool failed = !times.empty ();
  const int lookups = deferrals ();
  const std::string log = server_log ();
  const bool kept = !row_removed (slot_record_type (heap_oid)) && !oos_unreadable (oos_oid);
  release_header (header_watcher);

  std::string gaps;
  for (size_t i = 1; i < times.size (); i++)
    {
      gaps += " " + std::to_string (times[i] - times[i - 1]);
    }
  printf ("[CBRD-28276] lasting failure: block %lld interrupted %zu times in %d s after its first run, %d deferred "
	  "lookups, ms between runs:%s\n", (long long) block, times.size (), window_s, lookups, gaps.c_str ());
  fflush (stdout);

  ASSERT_TRUE (held) << "OOS filler failed to close the delete's log block";
  ASSERT_TRUE (failed) << "vacuum did not run the delete's log block while the header was held";
  EXPECT_GE (times.size (), 3u) << "vacuum stopped running the interrupted log block";
  EXPECT_LE (times.size (), 4u) << "vacuum ran the interrupted log block more often than at 0, 1, 3 and 7 s";
  /* The master logs a run when it learns of it and lets the next one start after the wait, so the next line comes
   * at least the wait later, less the time the master takes to write the line and the 5 ms between reads. */
  for (size_t i = 1; i < times.size (); i++)
    {
      const long long wait_ms = 1000LL << (i - 1);
      EXPECT_GE (times[i] - times[i - 1], wait_ms - 50)
	  << "run " << i + 1 << " of the log block started before its wait of " << wait_ms << " ms was over";
    }
  /* One deferred lookup per run, and one error line per run while the wait grows. */
  EXPECT_EQ (lookups, (int) times.size ());
  for (size_t i = 0; i < times.size (); i++)
    {
      const std::string line = "Processing log block " + std::to_string (block)
			       + " is interrupted (interrupted runs in a row: " + std::to_string (i + 1)
			       + "). It runs again in " + std::to_string (1000LL << i) + " ms";
      EXPECT_EQ (count_occurrences (log, line), 1) << line;
    }
  EXPECT_EQ (count_occurrences (log, "Processing log block " + std::to_string (block) + " is interrupted!"), 0)
      << "a vacuum worker logged its interrupted run at the error level";
  EXPECT_TRUE (kept) << "vacuum removed the deleted row or its OOS value while the header was held";

  /* The next run, at 15 s, finishes the block. */
  EXPECT_TRUE (wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, 20))
      << "vacuum never reclaimed the OOS value after the header was released";
  EXPECT_TRUE (row_removed (slot_record_type (heap_oid))) << "vacuum never removed the deleted row";
}

// A failure that ends after the first run still lets the next run finish the block a second later, as before
// (CBRD-28276). The master then logs that the block is complete.
TEST_F (OosRealVacuumHeaderHeld, ShortFailureLeavesTheBlockToARunOneSecondLater)
{
#if defined (NDEBUG)
  GTEST_SKIP () << "a real page latch timeout adds its own wait to the run";
#endif
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  insert_row_on_new_page (false, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&heap_oid] { return insert_id_vacuumed (heap_oid); }, 60))
      << "vacuum did not finish the insert";

  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  commit_current_tran ();

  PGBUF_WATCHER header_watcher;
  const bool held = hold_header_and_close_blocks (header_watcher, block);
  const bool failed = held && wait_for_vacuum ([this, block] { return interrupted_runs (block) >= 1; }, 30);
  release_header (header_watcher);
  const auto released = std::chrono::steady_clock::now ();

  ASSERT_TRUE (held) << "OOS filler failed to close the delete's log block";
  ASSERT_TRUE (failed) << "vacuum did not run the delete's log block while the header was held";
  const bool reclaimed = wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, 10);
  const long long reclaimed_ms = (long long) std::chrono::duration_cast<std::chrono::milliseconds>
				 (std::chrono::steady_clock::now () - released).count ();
  printf ("[CBRD-28276] short failure: block %lld interrupted %d times, OOS value reclaimed %lld ms after the "
	  "header was released\n", (long long) block, interrupted_runs (block), reclaimed_ms);
  fflush (stdout);

  EXPECT_TRUE (reclaimed) << "vacuum never reclaimed the OOS value after the header was released";
  EXPECT_LT (reclaimed_ms, 3000) << "the next run did not come about a second after the interrupted one";
  EXPECT_EQ (interrupted_runs (block), 1);
  EXPECT_TRUE (row_removed (slot_record_type (heap_oid))) << "vacuum never removed the deleted row";
  const std::string complete = "Processing log block " + std::to_string (block)
			       + " is complete (interrupted runs before: 1)";
  EXPECT_TRUE (wait_for_vacuum ([this, &complete] { return count_occurrences (server_log (), complete) == 1; }, 5))
      << complete;
}

// A committed UPDATE's notification names only the heap; vacuum looks up its OOS file at the heap header. A failed
// lookup leaves the block for a later run instead of stopping the server, and the chain is reclaimed once the
// header is free (ADR-0008 with CBRD-27933).
TEST_F (OosRealVacuumHeaderHeld, UpdateNotificationDeferredWhileHeaderHeldThenReclaimed)
{
  OID heap_oid = OID_INITIALIZER, old_oos_oid = OID_INITIALIZER;
  insert_row_on_new_page (false, heap_oid, old_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  RECDES new_oos_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096),
	     new_oos_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos (&new_oos_rec, recdes_free_data_area);
  OID new_oos_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, new_oos_rec, new_oos_oid), NO_ERROR);
  RECDES new_heap_rec {};
  ASSERT_EQ (build_heap_recdes_with_oos ({new_oos_oid}, { (INT64) new_oos_rec.length}, new_heap_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_heap (&new_heap_rec, recdes_free_data_area);

  const int deferrals_before = deferrals ();
  ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, new_heap_rec), NO_ERROR);
  const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  commit_current_tran ();

  PGBUF_WATCHER header_watcher;
  ASSERT_TRUE (hold_header_and_close_blocks (header_watcher, update_block)) << "the update's log block did not close";
  const bool deferred = wait_for_vacuum ([this, deferrals_before] { return deferrals () > deferrals_before; }, 60);
  const bool old_kept_while_held = !oos_unreadable (old_oos_oid);
  release_header (header_watcher);

  EXPECT_TRUE (deferred) << "vacuum never deferred the block on the held heap header";
  EXPECT_TRUE (old_kept_while_held) << "the dropped chain was reclaimed although the header lookup failed";
  EXPECT_TRUE (wait_for_vacuum ([this, &old_oos_oid] { return oos_unreadable (old_oos_oid); }, 60))
      << "vacuum never reclaimed the UPDATE's dropped chain after the header was released";
  EXPECT_FALSE (oos_unreadable (new_oos_oid)) << "the new version's chain must survive";
}

// A deferred notification must not hold back the rest of its log block. Another heap's deleted row in the same block
// is vacuumed while the header lookup keeps failing; a worker that gave up the block at the notification would leave
// it until the header is free (CBRD-27953, as CBRD-27933 for heap records).
TEST_F (OosRealVacuumHeaderHeld, UpdateNotificationDeferralLeavesRestOfBlockToVacuum)
{
  unrelated_row other;
  OID heap_oid = OID_INITIALIZER, old_oos_oid = OID_INITIALIZER;
  prepare_unrelated_row (other, heap_oid, old_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  RECDES plain_rec {};
  ASSERT_EQ (build_plain_heap_recdes (64, plain_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_plain (&plain_rec, recdes_free_data_area);

  /* The update, its notification at commit and the other heap's delete fit in a log block that they start. */
  ASSERT_TRUE (fill_log_past (current_log_blockid ()));
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, plain_rec), NO_ERROR);
  ASSERT_EQ (heap_delete_mvcc (other.hfid, class_oid, other.scan_cache, other.oid), NO_ERROR);
  commit_current_tran ();
  ASSERT_EQ (current_log_blockid (), block) << "the update, its notification and the delete must share one log block";

  const int deferrals_before = deferrals ();
  PGBUF_WATCHER header_watcher;
  const bool held = hold_header_and_close_blocks (header_watcher, block);
  const bool deferred = held && wait_for_vacuum ([this, deferrals_before] { return deferrals () > deferrals_before; },
			60);
  const bool other_removed = deferred && wait_for_vacuum ([&other]
  {
    return row_removed (slot_record_type (other.oid));
  }, 20);
  const bool old_kept_while_held = !oos_unreadable (old_oos_oid);
  const int runs = interrupted_runs (block);
  release_header (header_watcher);
  const bool reclaimed = wait_for_vacuum ([this, &old_oos_oid] { return oos_unreadable (old_oos_oid); }, 60);
  printf ("[CBRD-27953] notification and unrelated row: block %lld interrupted %d times, unrelated row removed "
	  "while held %d, dropped chain kept while held %d, reclaimed after release %d\n", (long long) block, runs,
	  (int) other_removed, (int) old_kept_while_held, (int) reclaimed);
  fflush (stdout);
  drop_unrelated_row (other);

  ASSERT_TRUE (held) << "OOS filler failed to close the update's log block";
  EXPECT_TRUE (deferred) << "vacuum never deferred the block on the held heap header";
  EXPECT_TRUE (other_removed) << "vacuum left the rest of the log block while the notification's lookup failed";
  EXPECT_TRUE (old_kept_while_held) << "the dropped chain was reclaimed although the header lookup failed";
  EXPECT_TRUE (reclaimed) << "vacuum never reclaimed the UPDATE's dropped chain after the header was released";
}

// Several notifications of one heap in a log block fail their lookup together: one lookup per run, not one per
// notification. With a real latch timeout each lookup waits for the header.
TEST_F (OosRealVacuumHeaderHeld, FailingHeapNotificationsCostOneLookupPerRun)
{
  OID heap_oids[2], oos_oids[2];
  for (int i = 0; i < 2; i++)
    {
      insert_row_on_new_page (false, heap_oids[i], oos_oids[i]);
      ASSERT_FALSE (HasFatalFailure ());
    }
  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&heap_oids]
  {
    return insert_id_vacuumed (heap_oids[0]) && insert_id_vacuumed (heap_oids[1]);
  }, 60)) << "vacuum did not finish the inserts";

  RECDES plain_rec {};
  ASSERT_EQ (build_plain_heap_recdes (64, plain_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_plain (&plain_rec, recdes_free_data_area);

  /* Two updates and their notifications fit in a log block that they start. The new versions have no OOS value, so
   * vacuum_heap never looks up the heap's OOS file and every lookup in the block is a notification's. */
  ASSERT_TRUE (fill_log_past (current_log_blockid ()));
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  for (OID &heap_oid : heap_oids)
    {
      ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, plain_rec), NO_ERROR);
    }
  commit_current_tran ();
  ASSERT_EQ (current_log_blockid (), block) << "both updates and their notifications must share one log block";

  const int deferrals_before = deferrals ();
  PGBUF_WATCHER header_watcher;
  const bool held = hold_header_and_close_blocks (header_watcher, block);
  const bool rerun = held && wait_for_vacuum ([this, block] { return interrupted_runs (block) >= 2; }, 120);
  const bool kept = !oos_unreadable (oos_oids[0]) && !oos_unreadable (oos_oids[1]);
  /* One read of the log for both counts. A run logs its deferral before its interruption, so a run in progress
   * counts one lookup more than the finished runs. */
  const std::string held_log = server_log ();
  const int runs = count_occurrences (held_log, "Processing log block " + std::to_string (block) + " is interrupted");
  const int lookups = count_occurrences (held_log, "CODE = " + std::to_string (ER_VACUUM_OOS_LOOKUP_DEFERRED) + ",")
		      - deferrals_before;
  release_header (header_watcher);
  const bool reclaimed = wait_for_vacuum ([this, &oos_oids]
  {
    return oos_unreadable (oos_oids[0]) && oos_unreadable (oos_oids[1]);
  }, 60);
  printf ("[CBRD-27953] two notifications: block %lld interrupted %d times, %d deferred lookups, dropped chains "
	  "kept while held %d, reclaimed after release %d\n", (long long) block, runs, lookups, (int) kept,
	  (int) reclaimed);
  fflush (stdout);

  ASSERT_TRUE (held) << "OOS filler failed to close the updates' log block";
  ASSERT_TRUE (rerun) << "vacuum did not leave the updates' log block for a later run";
  EXPECT_TRUE (kept) << "a dropped chain was reclaimed although the header lookup failed";
  EXPECT_GE (lookups, runs) << "a run of the log block left the block without a failed lookup";
  EXPECT_LE (lookups, runs + 1) << "a run of the log block looked up the failing heap once per notification";
  EXPECT_TRUE (reclaimed) << "vacuum never reclaimed the dropped chains after the header was released";
}

// A heap OOS lookup deferral narrows later reruns of that block to only the deferred heap, so B-tree vacuum and
// unrelated heaps run only once (CBRD-28819).
TEST_F (OosRealVacuumHeaderHeld, DeferredHeapRerunSkipsUnrelatedHeapAndBtree)
{
  if (!has_narrow_retry_vacuum_logs ())
    {
      GTEST_SKIP () << "er_log_vacuum mask " << prm_get_integer_value (PRM_ID_ER_LOG_VACUUM)
		    << " missing required bits (" << VACUUM_NARROW_RETRY_LOG_MASK
		    << "); set CUBRID_ER_LOG_VACUUM=" << VACUUM_NARROW_RETRY_LOG_MASK;
    }

  unrelated_row other;
  BTID btid = BTID_INITIALIZER;
  bool btree_created = false;
  PGBUF_WATCHER header_watcher;
  PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &hfid);
  scope_exit cleanup ([&] () noexcept
  {
    er_clear ();
    if (header_watcher.pgptr != NULL)
      {
	pgbuf_ordered_unfix (thread_p, &header_watcher);
      }
    if (btree_created)
      {
	(void) xbtree_delete_index (thread_p, &btid);
	btree_created = false;
      }
    if (other.scan_started)
      {
	(void) heap_scancache_end (thread_p, &other.scan_cache);
	other.scan_started = false;
      }
    if (!HFID_IS_NULL (&other.hfid))
      {
	(void) xheap_destroy (thread_p, &other.hfid, &class_oid);
	HFID_SET_NULL (&other.hfid);
      }
    (void) xtran_server_commit (thread_p, false);
  });

  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  prepare_unrelated_row (other, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  btid.vfid.volid = hfid.vfid.volid;
  ASSERT_NE (xbtree_add_index (thread_p, &btid, &tp_Integer_domain, &class_oid, 0, 0, 0, 0, 0), nullptr);
  btree_created = true;
  commit_current_tran ();

  DB_VALUE key;
  db_make_int (&key, 100);
  MVCCID ins_mvccid = logtb_get_current_mvccid (thread_p);
  ASSERT_TRUE (MVCCID_IS_VALID (ins_mvccid));
  MVCC_REC_HEADER btree_ins_hdr = MVCC_REC_HEADER_INITIALIZER;
  btree_set_mvcc_header_ids_for_update (thread_p, false, true, &ins_mvccid, &btree_ins_hdr);
  int unique = 0;
  ASSERT_EQ (btree_insert (thread_p, &btid, &key, &class_oid, &other.oid, SINGLE_ROW_INSERT, NULL, &unique,
			   &btree_ins_hdr), NO_ERROR);

  RECDES dummy_rec {};
  ASSERT_EQ (build_plain_heap_recdes (64, dummy_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_dummy (&dummy_rec, recdes_free_data_area);
  OID dummy_oid = OID_INITIALIZER;
  ASSERT_EQ (heap_insert_mvcc (other.hfid, class_oid, other.scan_cache, dummy_rec, dummy_oid), NO_ERROR);
  commit_current_tran ();

  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&dummy_oid] { return insert_id_vacuumed (dummy_oid); }, 10))
      << "vacuum did not finish the b-tree insert";

  const size_t log_before = server_log ().size ();

  ASSERT_TRUE (fill_log_past (current_log_blockid ()));
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
  ASSERT_EQ (heap_delete_mvcc (other.hfid, class_oid, other.scan_cache, other.oid), NO_ERROR);
  MVCCID del_mvccid = logtb_get_current_mvccid (thread_p);
  ASSERT_TRUE (MVCCID_IS_VALID (del_mvccid));
  MVCC_REC_HEADER btree_del_hdr = MVCC_REC_HEADER_INITIALIZER;
  btree_set_mvcc_header_ids_for_update (thread_p, true, false, &del_mvccid, &btree_del_hdr);
  ASSERT_EQ (btree_mvcc_delete (thread_p, &btid, &key, &class_oid, &other.oid, SINGLE_ROW_DELETE, NULL, &unique,
				&btree_del_hdr), NO_ERROR);
  ASSERT_EQ (current_log_blockid (), block) << "heap deletes and b-tree delete must share one log block";
  commit_current_tran ();

  const bool held = hold_header_and_close_blocks (header_watcher, block);
  const bool rerun = held && wait_for_vacuum ([this, block] { return interrupted_runs (block) >= 3; }, 18);
  const bool other_removed_during_hold = rerun && wait_for_vacuum ([&other]
  {
    return row_removed (slot_record_type (other.oid));
  }, 6);
  const std::string delta_log = server_log ().substr (log_before);
  const std::size_t tracked_while_held = bridge_vacuum_oos_retry_filter_tracked_count ();
  const int rerun_window = next_rerun_window_sec (block, 4);
  release_header (header_watcher);

  const bool oos_reclaimed = wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, rerun_window);
  const bool heap_removed = wait_for_vacuum ([&heap_oid] { return row_removed (slot_record_type (heap_oid)); }, 4);
  const bool filter_cleared = wait_for_vacuum ([] { return bridge_vacuum_oos_retry_filter_tracked_count () == 0U; }, 4);

  const std::string btree_tag = "vacuum from b-tree: btidp(" + std::to_string (btid.root_pageid) + ", "
				+ std::to_string (btid.vfid.volid) + "|" + std::to_string (btid.vfid.fileid) + ")";
  const std::string other_tag = "in file " + std::to_string (other.hfid.vfid.volid) + "|"
				+ std::to_string (other.hfid.vfid.fileid) + ",";
  const std::string rerun_tag = "rerun block " + std::to_string (block) + " for 1 deferred heap(s).";

  ASSERT_TRUE (held);
  ASSERT_TRUE (rerun);
  EXPECT_TRUE (other_removed_during_hold);
  EXPECT_GE (tracked_while_held, 1U);

  EXPECT_EQ (count_occurrences (delta_log, btree_tag), 1);
  EXPECT_EQ (count_occurrences (delta_log, other_tag), 1);
  EXPECT_GE (count_occurrences (delta_log, rerun_tag), 2);
  EXPECT_TRUE (oos_reclaimed);
  EXPECT_TRUE (heap_removed);
  EXPECT_TRUE (filter_cleared);
}

// An RVOOS_NOTIFY_VACUUM lookup deferral also narrows later reruns of that block to only the deferred heap, so
// B-tree vacuum and unrelated heaps run only once (CBRD-28819).
TEST_F (OosRealVacuumHeaderHeld, DeferredNotificationRerunSkipsUnrelatedHeapAndBtree)
{
  if (!has_narrow_retry_vacuum_logs ())
    {
      GTEST_SKIP () << "er_log_vacuum mask " << prm_get_integer_value (PRM_ID_ER_LOG_VACUUM)
		    << " missing required bits (" << VACUUM_NARROW_RETRY_LOG_MASK
		    << "); set CUBRID_ER_LOG_VACUUM=" << VACUUM_NARROW_RETRY_LOG_MASK;
    }

  unrelated_row other;
  BTID btid = BTID_INITIALIZER;
  bool btree_created = false;
  PGBUF_WATCHER header_watcher;
  PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &hfid);
  scope_exit cleanup ([&] () noexcept
  {
    er_clear ();
    if (header_watcher.pgptr != NULL)
      {
	pgbuf_ordered_unfix (thread_p, &header_watcher);
      }
    if (btree_created)
      {
	(void) xbtree_delete_index (thread_p, &btid);
	btree_created = false;
      }
    if (other.scan_started)
      {
	(void) heap_scancache_end (thread_p, &other.scan_cache);
	other.scan_started = false;
      }
    if (!HFID_IS_NULL (&other.hfid))
      {
	(void) xheap_destroy (thread_p, &other.hfid, &class_oid);
	HFID_SET_NULL (&other.hfid);
      }
    (void) xtran_server_commit (thread_p, false);
  });

  OID heap_oid = OID_INITIALIZER, old_oos_oid = OID_INITIALIZER;
  prepare_unrelated_row (other, heap_oid, old_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  btid.vfid.volid = hfid.vfid.volid;
  ASSERT_NE (xbtree_add_index (thread_p, &btid, &tp_Integer_domain, &class_oid, 0, 0, 0, 0, 0), nullptr);
  btree_created = true;
  commit_current_tran ();

  DB_VALUE key;
  db_make_int (&key, 200);
  MVCCID ins_mvccid = logtb_get_current_mvccid (thread_p);
  ASSERT_TRUE (MVCCID_IS_VALID (ins_mvccid));
  MVCC_REC_HEADER btree_ins_hdr = MVCC_REC_HEADER_INITIALIZER;
  btree_set_mvcc_header_ids_for_update (thread_p, false, true, &ins_mvccid, &btree_ins_hdr);
  int unique = 0;
  ASSERT_EQ (btree_insert (thread_p, &btid, &key, &class_oid, &other.oid, SINGLE_ROW_INSERT, NULL, &unique,
			   &btree_ins_hdr), NO_ERROR);

  RECDES dummy_rec {};
  ASSERT_EQ (build_plain_heap_recdes (64, dummy_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_dummy (&dummy_rec, recdes_free_data_area);
  OID dummy_oid = OID_INITIALIZER;
  ASSERT_EQ (heap_insert_mvcc (other.hfid, class_oid, other.scan_cache, dummy_rec, dummy_oid), NO_ERROR);
  commit_current_tran ();

  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&dummy_oid] { return insert_id_vacuumed (dummy_oid); }, 10))
      << "vacuum did not finish the b-tree insert";

  RECDES plain_rec {};
  ASSERT_EQ (build_plain_heap_recdes (64, plain_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_plain (&plain_rec, recdes_free_data_area);

  const size_t log_before = server_log ().size ();

  ASSERT_TRUE (fill_log_past (current_log_blockid ()));
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, plain_rec), NO_ERROR);
  ASSERT_EQ (heap_delete_mvcc (other.hfid, class_oid, other.scan_cache, other.oid), NO_ERROR);
  MVCCID del_mvccid = logtb_get_current_mvccid (thread_p);
  ASSERT_TRUE (MVCCID_IS_VALID (del_mvccid));
  MVCC_REC_HEADER btree_del_hdr = MVCC_REC_HEADER_INITIALIZER;
  btree_set_mvcc_header_ids_for_update (thread_p, true, false, &del_mvccid, &btree_del_hdr);
  ASSERT_EQ (btree_mvcc_delete (thread_p, &btid, &key, &class_oid, &other.oid, SINGLE_ROW_DELETE, NULL, &unique,
				&btree_del_hdr), NO_ERROR);
  ASSERT_EQ (current_log_blockid (), block) << "update, notification, delete and b-tree delete must share one block";
  commit_current_tran ();

  const bool held = hold_header_and_close_blocks (header_watcher, block);
  const bool rerun = held && wait_for_vacuum ([this, block] { return interrupted_runs (block) >= 3; }, 18);
  const bool other_removed_during_hold = rerun && wait_for_vacuum ([&other]
  {
    return row_removed (slot_record_type (other.oid));
  }, 6);
  const bool old_kept = !oos_unreadable (old_oos_oid);
  const std::string delta_log = server_log ().substr (log_before);
  const std::size_t tracked_while_held = bridge_vacuum_oos_retry_filter_tracked_count ();
  const int rerun_window = next_rerun_window_sec (block, 6);
  release_header (header_watcher);

  const bool reclaimed = wait_for_vacuum ([this, &old_oos_oid] { return oos_unreadable (old_oos_oid); },
					  rerun_window);
  const bool filter_cleared = wait_for_vacuum ([] { return bridge_vacuum_oos_retry_filter_tracked_count () == 0U; }, 6);

  const std::string btree_tag = "vacuum from b-tree: btidp(" + std::to_string (btid.root_pageid) + ", "
				+ std::to_string (btid.vfid.volid) + "|" + std::to_string (btid.vfid.fileid) + ")";
  const std::string other_tag = "in file " + std::to_string (other.hfid.vfid.volid) + "|"
				+ std::to_string (other.hfid.vfid.fileid) + ",";
  const std::string rerun_tag = "rerun block " + std::to_string (block) + " for 1 deferred heap(s).";

  ASSERT_TRUE (held);
  ASSERT_TRUE (rerun);
  EXPECT_TRUE (other_removed_during_hold);
  EXPECT_TRUE (old_kept);
  EXPECT_GE (tracked_while_held, 1U);

  EXPECT_EQ (count_occurrences (delta_log, btree_tag), 1);
  EXPECT_EQ (count_occurrences (delta_log, other_tag), 1);
  EXPECT_GE (count_occurrences (delta_log, rerun_tag), 2);
  EXPECT_TRUE (reclaimed);
  EXPECT_TRUE (filter_cleared);
}

// When two heaps defer in one block and one header clears first, the filter shrinks in place from 2 heaps to 1, and
// clears completely once the second heap finishes (CBRD-28819).
TEST_F (OosRealVacuumHeaderHeld, TwoDeferredHeapsNarrowToRemainingHeapThenFinish)
{
  if (!has_narrow_retry_vacuum_logs ())
    {
      GTEST_SKIP () << "er_log_vacuum mask " << prm_get_integer_value (PRM_ID_ER_LOG_VACUUM)
		    << " missing required bits (" << VACUUM_NARROW_RETRY_LOG_MASK
		    << "); set CUBRID_ER_LOG_VACUUM=" << VACUUM_NARROW_RETRY_LOG_MASK;
    }

  unrelated_row other;
  HFID h2_hfid = HFID_INITIALIZER;
  HEAP_SCANCACHE h2_scan_cache;
  bool h2_scan_started = false;
  PGBUF_WATCHER w1, w2;
  PGBUF_INIT_WATCHER (&w1, PGBUF_ORDERED_HEAP_HDR, &hfid);
  PGBUF_INIT_WATCHER (&w2, PGBUF_ORDERED_HEAP_HDR, &h2_hfid);
  scope_exit cleanup ([&] () noexcept
  {
    er_clear ();
    if (w1.pgptr != NULL)
      {
	pgbuf_ordered_unfix (thread_p, &w1);
      }
    if (w2.pgptr != NULL)
      {
	pgbuf_ordered_unfix (thread_p, &w2);
      }
    if (h2_scan_started)
      {
	(void) heap_scancache_end (thread_p, &h2_scan_cache);
	h2_scan_started = false;
      }
    if (!HFID_IS_NULL (&h2_hfid))
      {
	(void) xheap_destroy (thread_p, &h2_hfid, &class_oid);
	HFID_SET_NULL (&h2_hfid);
      }
    if (other.scan_started)
      {
	(void) heap_scancache_end (thread_p, &other.scan_cache);
	other.scan_started = false;
      }
    if (!HFID_IS_NULL (&other.hfid))
      {
	(void) xheap_destroy (thread_p, &other.hfid, &class_oid);
	HFID_SET_NULL (&other.hfid);
      }
    (void) xtran_server_commit (thread_p, false);
  });

  OID h1_oid = OID_INITIALIZER, h1_oos_oid = OID_INITIALIZER;
  prepare_unrelated_row (other, h1_oid, h1_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  VFID h2_oos_vfid = VFID_INITIALIZER;
  ASSERT_EQ (xheap_create (thread_p, &h2_hfid, &class_oid, false), NO_ERROR);
  ASSERT_TRUE (heap_oos_find_vfid (thread_p, &h2_hfid, &h2_oos_vfid, true));
  ASSERT_FALSE (VFID_ISNULL (&h2_oos_vfid));
  commit_current_tran ();
  start_heap_scan_cache (h2_hfid, class_oid, h2_scan_cache);
  h2_scan_started = true;

  OID h2_oid = OID_INITIALIZER, h2_oos_oid = OID_INITIALIZER;
  insert_row_on_new_page_for (&h2_hfid, h2_oos_vfid, h2_scan_cache, false, h2_oid, h2_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&h2_oid] { return insert_id_vacuumed (h2_oid); }, 8))
      << "vacuum did not finish the second heap insert";

  const size_t log_before = server_log ().size ();

  ASSERT_TRUE (fill_log_past (current_log_blockid ()));
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, h1_oid), NO_ERROR);
  ASSERT_EQ (heap_delete_mvcc (h2_hfid, class_oid, h2_scan_cache, h2_oid), NO_ERROR);
  ASSERT_EQ (heap_delete_mvcc (other.hfid, class_oid, other.scan_cache, other.oid), NO_ERROR);
  ASSERT_EQ (current_log_blockid (), block) << "all three deletes must share one log block";
  commit_current_tran ();

  VPID v1 = { hfid.hpgid, hfid.vfid.volid };
  VPID v2 = { h2_hfid.hpgid, h2_hfid.vfid.volid };
  PGBUF_INIT_WATCHER (&w1, PGBUF_ORDERED_HEAP_HDR, &hfid);
  PGBUF_INIT_WATCHER (&w2, PGBUF_ORDERED_HEAP_HDR, &h2_hfid);
  const bool h1_first = (v1.volid < v2.volid) || (v1.volid == v2.volid && v1.pageid <= v2.pageid);
  if (h1_first)
    {
      ASSERT_EQ (pgbuf_ordered_fix (thread_p, &v1, OLD_PAGE, PGBUF_LATCH_WRITE, &w1), NO_ERROR);
      ASSERT_EQ (pgbuf_ordered_fix (thread_p, &v2, OLD_PAGE, PGBUF_LATCH_WRITE, &w2), NO_ERROR);
    }
  else
    {
      ASSERT_EQ (pgbuf_ordered_fix (thread_p, &v2, OLD_PAGE, PGBUF_LATCH_WRITE, &w2), NO_ERROR);
      ASSERT_EQ (pgbuf_ordered_fix (thread_p, &v1, OLD_PAGE, PGBUF_LATCH_WRITE, &w1), NO_ERROR);
    }
  ASSERT_TRUE (fill_log_past (block + 1));
  flush_log ();

  const std::string rerun_two_tag = "rerun block " + std::to_string (block) + " for 2 deferred heap(s).";
  const bool ran_two = wait_for_vacuum ([this, block, log_before, &rerun_two_tag]
  {
    return interrupted_runs (block) >= 2
    && count_occurrences (server_log ().substr (log_before), rerun_two_tag) >= 1;
  }, 14);

  /* Release only the first heap header while keeping h2 held. */
  er_clear ();
  const int h1_window = next_rerun_window_sec (block, 4);
  pgbuf_ordered_unfix (thread_p, &w1);
  const bool h1_reclaimed = ran_two && wait_for_vacuum ([this, &h1_oos_oid]
  {
    return oos_unreadable (h1_oos_oid);
  }, h1_window);
  const std::string rerun_one_tag = "rerun block " + std::to_string (block) + " for 1 deferred heap(s).";
  const bool ran_one = h1_reclaimed && wait_for_vacuum ([this, log_before, &rerun_one_tag]
  {
    return count_occurrences (server_log ().substr (log_before), rerun_one_tag) >= 1;
  }, next_rerun_window_sec (block, 4));
  const bool h2_kept = !oos_unreadable (h2_oos_oid);
  const std::string delta_log = server_log ().substr (log_before);

  /* Release the second heap header and let the block finish cleanly. */
  const int h2_window = next_rerun_window_sec (block, 4);
  release_header (w2);
  const bool h2_reclaimed = wait_for_vacuum ([this, &h2_oos_oid] { return oos_unreadable (h2_oos_oid); }, h2_window);
  const bool filter_cleared = wait_for_vacuum ([] { return bridge_vacuum_oos_retry_filter_tracked_count () == 0U; }, 5);

  ASSERT_TRUE (ran_two);
  EXPECT_TRUE (h1_reclaimed);
  EXPECT_TRUE (ran_one);
  EXPECT_TRUE (h2_kept);
  const std::string other_tag = "in file " + std::to_string (other.hfid.vfid.volid) + "|"
				+ std::to_string (other.hfid.vfid.fileid) + ",";
  EXPECT_EQ (count_occurrences (delta_log, other_tag), 1);
  EXPECT_TRUE (h2_reclaimed);
  EXPECT_TRUE (filter_cleared);
}

// Dropping the only deferred heap before a narrowed rerun lets the block finish via dropped-file skip and removes
// its entry from the retry filter (CBRD-28819).
TEST_F (OosRealVacuumHeaderHeld, DroppedDeferredHeapCompletesBlockAndClearsFilter)
{
  if (!has_narrow_retry_vacuum_logs ())
    {
      GTEST_SKIP () << "er_log_vacuum mask " << prm_get_integer_value (PRM_ID_ER_LOG_VACUUM)
		    << " missing required bits (" << VACUUM_NARROW_RETRY_LOG_MASK
		    << "); set CUBRID_ER_LOG_VACUUM=" << VACUUM_NARROW_RETRY_LOG_MASK;
    }

  static std::mutex drop_sync_mutex;
  static std::condition_variable drop_sync_cv;
  static VACUUM_LOG_BLOCKID drop_sync_block = VACUUM_NULL_LOG_BLOCKID;
  static bool drop_sync_paused = false;
  static bool drop_sync_released = false;

  auto pause_before_rerun = [] (VACUUM_LOG_BLOCKID rerun_block)
  {
    std::unique_lock<std::mutex> lock (drop_sync_mutex);
    if (rerun_block != drop_sync_block)
      {
	return;
      }
    drop_sync_paused = true;
    drop_sync_cv.notify_all ();
    drop_sync_cv.wait_for (lock, std::chrono::seconds (20), [] { return drop_sync_released; });
  };

  HFID tmp_hfid = HFID_INITIALIZER;
  HEAP_SCANCACHE tmp_scan_cache;
  bool tmp_scan_started = false;
  PGBUF_WATCHER header_watcher;
  PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &tmp_hfid);
  scope_exit cleanup ([&] () noexcept
  {
    bridge_vacuum_oos_retry_filter_set_before_rerun_hook (NULL);
    {
      std::lock_guard<std::mutex> lock (drop_sync_mutex);
      drop_sync_released = true;
    }
    drop_sync_cv.notify_all ();
    er_clear ();
    if (header_watcher.pgptr != NULL)
      {
	pgbuf_ordered_unfix (thread_p, &header_watcher);
      }
    if (tmp_scan_started)
      {
	(void) heap_scancache_end (thread_p, &tmp_scan_cache);
	tmp_scan_started = false;
      }
    if (!HFID_IS_NULL (&tmp_hfid))
      {
	(void) xheap_destroy (thread_p, &tmp_hfid, &class_oid);
	HFID_SET_NULL (&tmp_hfid);
      }
    (void) xtran_server_commit (thread_p, false);
  });

  VFID tmp_oos_vfid = VFID_INITIALIZER;
  ASSERT_EQ (xheap_create (thread_p, &tmp_hfid, &class_oid, false), NO_ERROR);
  ASSERT_TRUE (heap_oos_find_vfid (thread_p, &tmp_hfid, &tmp_oos_vfid, true));
  ASSERT_FALSE (VFID_ISNULL (&tmp_oos_vfid));
  commit_current_tran ();
  start_heap_scan_cache (tmp_hfid, class_oid, tmp_scan_cache);
  tmp_scan_started = true;

  OID tmp_oid = OID_INITIALIZER, tmp_oos_oid = OID_INITIALIZER;
  insert_row_on_new_page_for (&tmp_hfid, tmp_oos_vfid, tmp_scan_cache, false, tmp_oid, tmp_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&tmp_oid] { return insert_id_vacuumed (tmp_oid); }, 10))
      << "vacuum did not finish the temporary heap insert";

  ASSERT_TRUE (fill_log_past (current_log_blockid ()));
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  ASSERT_EQ (heap_delete_mvcc (tmp_hfid, class_oid, tmp_scan_cache, tmp_oid), NO_ERROR);
  commit_current_tran ();

  VPID tmp_header_vpid = { tmp_hfid.hpgid, tmp_hfid.vfid.volid };
  PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &tmp_hfid);
  ASSERT_EQ (pgbuf_ordered_fix (thread_p, &tmp_header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &header_watcher), NO_ERROR);
  {
    std::lock_guard<std::mutex> lock (drop_sync_mutex);
    drop_sync_block = block;
    drop_sync_paused = false;
    drop_sync_released = false;
  }
  bridge_vacuum_oos_retry_filter_set_before_rerun_hook (pause_before_rerun);
  ASSERT_TRUE (fill_log_past (block + 1));
  flush_log ();

  const bool paused_before_rerun = wait_for_vacuum ([&]
  {
    std::lock_guard<std::mutex> lock (drop_sync_mutex);
    return drop_sync_paused;
  }, 20);
  const std::size_t tracked_while_held = bridge_vacuum_oos_retry_filter_tracked_count ();

  const std::string dropped_file_tag = "in file " + std::to_string (tmp_hfid.vfid.volid) + "|"
				       + std::to_string (tmp_hfid.vfid.fileid) + ". Log record info:";
  const std::string rerun_tag = "rerun block " + std::to_string (block) + " for 1 deferred heap(s).";

  /* End scan cache and drop the heap while the narrowed rerun is paused before its log-record scan. */
  (void) heap_scancache_end (thread_p, &tmp_scan_cache);
  tmp_scan_started = false;
  const size_t log_before_drop = server_log ().size ();

  er_clear ();
  pgbuf_ordered_unfix (thread_p, &header_watcher);
  ASSERT_EQ (xheap_destroy (thread_p, &tmp_hfid, &class_oid), NO_ERROR);
  HFID_SET_NULL (&tmp_hfid);
  commit_current_tran ();

  bridge_vacuum_oos_retry_filter_set_before_rerun_hook (NULL);
  {
    std::lock_guard<std::mutex> lock (drop_sync_mutex);
    drop_sync_released = true;
  }
  drop_sync_cv.notify_all ();

  const bool filter_cleared = wait_for_vacuum ([] { return bridge_vacuum_oos_retry_filter_tracked_count () == 0U; }, 15);
  const std::string drop_log = server_log ().substr (log_before_drop);

  ASSERT_TRUE (paused_before_rerun);
  EXPECT_GE (tracked_while_held, 1U);
  EXPECT_TRUE (filter_cleared);
  EXPECT_GE (count_occurrences (drop_log, rerun_tag), 1);
  EXPECT_GE (count_occurrences (drop_log, "Skip vacuuming based on "), 1);
  EXPECT_GE (count_occurrences (drop_log, dropped_file_tag), 1);
}

// ============================================================================
// TC-R15..R17: A' UPDATE notification (ADR-0008, CBRD-27237)
//
// An MVCC UPDATE records the chains it drops as a postpone. Only the committed UPDATE hands them to
// vacuum (RVOOS_NOTIFY_VACUUM under the UPDATE's MVCCID); a transaction or savepoint rollback discards
// the postpone, and the restored version keeps its chain. The undo-image forward-walk that deleted the
// live chain of a rolled-back UPDATE is gone.
//
// A rollback test cannot observe "vacuum never deletes" directly. A witness row is deleted, by a committed
// transaction, in the same log block as the rolled-back UPDATE; vacuum processes a block as one job, so
// once the witness's OOS drained, the job that saw the UPDATE's log records has finished.
// ============================================================================
class OosRealVacuumUpdateNotify : public OosRealVacuum
{
  protected:
    /* Inserts a new OOS payload and updates heap_oid to reference it, without committing. */
    void update_row_uncommitted (OID &heap_oid, const std::string &payload, OID &new_oos_oid_out)
    {
      RECDES new_oos_rec {};
      ASSERT_EQ (test_oos_utils::from_string_into_recdes (payload, new_oos_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_oos (&new_oos_rec, recdes_free_data_area);

      new_oos_oid_out = OID_INITIALIZER;
      ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, new_oos_rec, new_oos_oid_out), NO_ERROR);

      RECDES new_heap_rec {};
      ASSERT_EQ (build_heap_recdes_with_oos ({new_oos_oid_out}, { (INT64) new_oos_rec.length}, new_heap_rec),
		 NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_heap (&new_heap_rec, recdes_free_data_area);

      ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, new_heap_rec), NO_ERROR);
    }

    /* Commits filler rows until the log enters a new block. A case that needs its UPDATE, its rollback and the
     * witness delete in one block starts there, so they fit whatever the log held before: on a new database the
     * case can start near the end of a block, and the witness delete then falls into the next one. */
    void start_new_log_block ()
    {
      const VACUUM_LOG_BLOCKID block = current_log_blockid ();
      for (int guard = 0; current_log_blockid () == block; guard++)
	{
	  ASSERT_LT (guard, 20000) << "the log did not enter a new block; filler ineffective?";

	  RECDES filler {};
	  ASSERT_EQ (build_plain_heap_recdes (4096, filler), NO_ERROR);
	  OID dummy = OID_INITIALIZER;
	  const int err = heap_insert_mvcc (hfid, class_oid, scan_cache, filler, dummy);
	  recdes_free_data_area (&filler);
	  ASSERT_EQ (err, NO_ERROR);
	}
      commit_current_tran ();
    }

    /* Deletes the witness row in the current log block, commits, closes the block, and waits until vacuum
     * reclaimed the witness's OOS. Returns the block. */
    VACUUM_LOG_BLOCKID delete_witness_and_wait (OID &witness_heap_oid, const OID &witness_oos_oid,
	VACUUM_LOG_BLOCKID expected_block)
    {
      EXPECT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, witness_heap_oid), NO_ERROR);
      VACUUM_LOG_BLOCKID block = current_log_blockid ();
      EXPECT_EQ (block, expected_block) << "the witness must share the rolled-back UPDATE's log block";
      commit_current_tran ();
      close_log_block_containing (hfid, class_oid, scan_cache, block);
      EXPECT_TRUE (wait_for_vacuum ([this, &witness_oos_oid] { return oos_unreadable (witness_oos_oid); }, 60))
	  << "vacuum did not process the witness's block";
      return block;
    }

    /* length counts the terminating NUL that from_string_into_recdes stores with the payload. */
    void expect_value (const OID &oos_oid, int length, const char *what)
    {
      RECDES out {};
      ASSERT_EQ (test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, out), NO_ERROR) << what;
      EXPECT_EQ (out.length, length) << what;
      recdes_free_data_area (&out);
    }
};

TEST_F (OosRealVacuumUpdateNotify, RolledBackUpdateKeepsTheRestoredVersionsChainThroughVacuum)
{
  const std::string value = test_oos_utils::make_repeated_pattern_string (4096);
  OID heap_oid, old_oos_oid, witness_heap_oid, witness_oos_oid;
  insert_row_with_oos (value, heap_oid, old_oos_oid);
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (3000), witness_heap_oid, witness_oos_oid);
  ASSERT_NO_FATAL_FAILURE (start_new_log_block ());

  OID new_oos_oid;
  update_row_uncommitted (heap_oid, test_oos_utils::make_repeated_pattern_string (5000), new_oos_oid);
  const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  ASSERT_EQ (xtran_server_abort (thread_p), TRAN_UNACTIVE_ABORTED);

  delete_witness_and_wait (witness_heap_oid, witness_oos_oid, update_block);

  expect_value (old_oos_oid, (int) value.size () + 1, "the rolled-back UPDATE's restored version must keep its chain");
  expect_oos_gone (new_oos_oid, "the rolled-back UPDATE's own new chain (undone by the rollback)");
}

TEST_F (OosRealVacuumUpdateNotify, SavepointRolledBackUpdateKeepsItsChainAndLaterCommitDoesNotReclaimIt)
{
  const std::string value = test_oos_utils::make_repeated_pattern_string (4096);
  OID heap_oid, old_oos_oid, witness_heap_oid, witness_oos_oid;
  insert_row_with_oos (value, heap_oid, old_oos_oid);
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (3000), witness_heap_oid, witness_oos_oid);
  ASSERT_NO_FATAL_FAILURE (start_new_log_block ());

  LOG_LSA savept_lsa;
  ASSERT_EQ (xtran_server_savepoint (thread_p, "oos_sp", &savept_lsa), NO_ERROR);
  OID new_oos_oid;
  update_row_uncommitted (heap_oid, test_oos_utils::make_repeated_pattern_string (5000), new_oos_oid);
  const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  ASSERT_EQ (xtran_server_partial_abort (thread_p, "oos_sp", &savept_lsa), TRAN_UNACTIVE_ABORTED);

  /* The same transaction commits with the witness delete: the discarded postpone must not run. */
  delete_witness_and_wait (witness_heap_oid, witness_oos_oid, update_block);

  expect_value (old_oos_oid, (int) value.size () + 1, "a savepoint rollback must discard the UPDATE's drop postpone");
  expect_oos_gone (new_oos_oid, "the rolled-back UPDATE's own new chain (undone by the rollback)");
}

/* A page the notification consumer empties is the next growth's page (Work818 F3): a chain that filled a page by
 * itself leaves that page to the next insert, which takes it instead of growing the file. */
TEST_F (OosRealVacuumUpdateNotify, CommittedUpdateLeavesThePageItsDroppedChainEmptiedToTheNextInsert)
{
  /* A string of max_chunk - 1 characters stores exactly max_chunk bytes: one chunk that fills a page. */
  const int max_chunk = bridge_oos_get_max_chunk_size_within_page ();
  const std::string page_filling = test_oos_utils::make_repeated_pattern_string (max_chunk - 1);
  OID heap_oid, old_oos_oid;
  insert_row_with_oos (page_filling, heap_oid, old_oos_oid);

  OID new_oos_oid;
  update_row_uncommitted (heap_oid, page_filling, new_oos_oid);
  const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  commit_current_tran ();

  close_log_block_containing (hfid, class_oid, scan_cache, update_block);
  ASSERT_TRUE (wait_for_vacuum ([this, &old_oos_oid] { return oos_unreadable (old_oos_oid); }, 60))
      << "vacuum did not reclaim the committed UPDATE's dropped chain";

  OOS_STATS_INFO before;
  ASSERT_EQ (oos_get_stats_by_vfid (thread_p, oos_vfid, &before), NO_ERROR);
  OID next_heap_oid, next_oos_oid;
  insert_row_with_oos (page_filling, next_heap_oid, next_oos_oid);
  OOS_STATS_INFO after;
  ASSERT_EQ (oos_get_stats_by_vfid (thread_p, oos_vfid, &after), NO_ERROR);
  EXPECT_EQ (after.num_user_pages, before.num_user_pages) << "the insert grew the file past the page vacuum emptied";
  EXPECT_EQ (next_oos_oid.pageid, old_oos_oid.pageid) << "the insert did not take the page vacuum emptied";
  expect_value (new_oos_oid, max_chunk, "the new version's chain must survive");
  expect_value (next_oos_oid, max_chunk, "the chain in the reused page must be readable");
}

// ============================================================================
// TC-R16: A wait that times out while vacuum reclaims a committed UPDATE's dropped chain leaves the log block for
// a later run instead of stopping the server; any other reclaim failure still stops it (CBRD-28377)
//
// QA saw a vacuum worker wait 300 seconds for a free page buffer in the reclaimer, get ER_CSS_PTHREAD_COND_TIMEDOUT
// (-1123), and stop the server (LOG FATAL ERROR). Leaving the block unfinished reruns the reclaimer, which finishes
// the linked prefix the failure left (ADR-0008 decision 3), just as restart recovery would. That wait now reports
// ER_PB_FREE_BUFFER_TIMEDOUT (-1456) instead (CBRD-28525).
// ============================================================================
class OosRealVacuumReclaimFault : public OosRealVacuumUpdateNotify
{
  protected:
    size_t server_log_start = 0;

    /* Written by the vacuum worker through the hook, read by the test thread. */
    static std::atomic<int> fail_stops;
    static std::atomic<int> fail_stop_error;

    static void record_fail_stop (int error)
    {
      fail_stops++;
      fail_stop_error = error;
    }

    void SetUp () override
    {
      OosRealVacuumUpdateNotify::SetUp ();
      server_log_start = server_log ().size ();
      fail_stops = 0;
      fail_stop_error = NO_ERROR;
      /* The hook replaces the server stop, so a case that expects no stop still runs to its end if one happens. */
      oos_test_set_reclaim_fail_stop_hook (record_fail_stop);
    }

    void TearDown () override
    {
      oos_test_fail_reclaim_after_chunk_deletes (-1);
      oos_test_set_reclaim_fail_stop_hook (NULL);
      OosRealVacuumUpdateNotify::TearDown ();
    }

    /* The server error log written since this case started. */
    std::string server_log ()
    {
      std::ifstream in (er_get_msglog_filename ());
      std::string text ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char> ());
      return text.size () >= server_log_start ? text.substr (server_log_start) : text;
    }

    int reclaim_deferrals ()
    {
      return count_occurrences (server_log (), "CODE = " + std::to_string (ER_VACUUM_OOS_RECLAIM_DEFERRED) + ",");
    }

    /* The OOS OIDs of a chain's chunks, head first, read from its links. */
    std::vector<OID> chain_chunk_oids (const OID &head)
    {
      std::vector<OID> oids;
      for (OID oid = head; !OID_ISNULL (&oid) && oids.size () < 16;)
	{
	  oids.push_back (oid);
	  VPID vpid = {oid.pageid, oid.volid};
	  PAGE_PTR page_ptr = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
	  if (page_ptr == NULL)
	    {
	      ADD_FAILURE () << "cannot fix the page of chunk " << oids.size () - 1;
	      break;
	    }
	  RECDES chunk;
	  OOS_RECORD_HEADER header;
	  const bool found = spage_get_record (thread_p, page_ptr, oid.slotid, &chunk, PEEK) == S_SUCCESS;
	  if (found)
	    {
	      std::memcpy (&header, chunk.data, OOS_RECORD_HEADER_SIZE);
	    }
	  pgbuf_unfix_and_init (thread_p, page_ptr);
	  if (!found)
	    {
	      ADD_FAILURE () << "chunk " << oids.size () - 1 << " is missing";
	      break;
	    }
	  oid = header.next_chunk_oid;
	}
      return oids;
    }

    bool all_chunks_gone (const std::vector<OID> &chunks)
    {
      for (const OID &oid : chunks)
	{
	  if (chunk_present (oid))
	    {
	      return false;
	    }
	}
      return true;
    }

    /* Updates a row whose value takes three chunks, commits, arms a failure with error after the reclaimer deleted
     * the tail chunk, and closes the UPDATE's log block. The failure leaves the head and the middle chunk, which only
     * a rerun of the block deletes. */
    void update_three_chunk_row_failing_after_tail (int error, std::vector<OID> &old_chunks, OID &new_oos_oid)
    {
      const int max_chunk = bridge_oos_get_max_chunk_size_within_page ();
      const std::string value = test_oos_utils::make_repeated_pattern_string (2 * max_chunk + 100);
      OID heap_oid, old_oos_oid;
      insert_row_with_oos (value, heap_oid, old_oos_oid);
      old_chunks = chain_chunk_oids (old_oos_oid);
      ASSERT_EQ (old_chunks.size (), 3U) << "the value must take three chunks";

      update_row_uncommitted (heap_oid, value, new_oos_oid);
      const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
      commit_current_tran ();
      /* Vacuum reaches the UPDATE's notification only after the block closes. The filler inserts plain rows, so no
       * other reclaim consumes the one-shot failure first. */
      oos_test_fail_reclaim_after_chunk_deletes (1, error);
      close_log_block_containing (hfid, class_oid, scan_cache, update_block);
    }
};

std::atomic<int> OosRealVacuumReclaimFault::fail_stops { 0 };
std::atomic<int> OosRealVacuumReclaimFault::fail_stop_error { NO_ERROR };

TEST_F (OosRealVacuumReclaimFault, BufferWaitTimeoutDefersTheBlockAndTheRerunFinishesTheChain)
{
  std::vector<OID> old_chunks;
  OID new_oos_oid;
  update_three_chunk_row_failing_after_tail (ER_PB_FREE_BUFFER_TIMEDOUT, old_chunks, new_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  /* The failed run deleted only the tail; the head and the middle chunk go only in a rerun. */
  const bool reclaimed = wait_for_vacuum ([this, &old_chunks] { return all_chunks_gone (old_chunks); }, 60);
  const int deferrals = reclaim_deferrals ();
  printf ("[CBRD-28377] ER_PB_FREE_BUFFER_TIMEDOUT in the notification reclaim: "
	  "stops %d, deferrals %d, every chunk reclaimed %d\n",
	  fail_stops.load (), deferrals, (int) reclaimed);
  fflush (stdout);

  EXPECT_EQ (fail_stops, 0) << "a wait for a free buffer that timed out stopped the server (error "
			    << fail_stop_error << ")";
  EXPECT_GE (deferrals, 1) << "vacuum did not leave the log block for a later run";
  EXPECT_TRUE (reclaimed) << "the rerun did not finish the dropped chain";
  expect_value (new_oos_oid, 2 * bridge_oos_get_max_chunk_size_within_page () + 101,
		"the new version's chain must survive");
}

TEST_F (OosRealVacuumReclaimFault, PageLatchTimeoutDefersTheBlockAndTheRerunFinishesTheChain)
{
  std::vector<OID> old_chunks;
  OID new_oos_oid;
  /* What er_errid () holds after pgbuf_timed_sleep times out a page latch wait of a thread with an infinite wait. */
  update_three_chunk_row_failing_after_tail (ER_LK_UNILATERALLY_ABORTED, old_chunks, new_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  const bool reclaimed = wait_for_vacuum ([this, &old_chunks] { return all_chunks_gone (old_chunks); }, 60);

  EXPECT_EQ (fail_stops, 0) << "a page latch timeout stopped the server (error " << fail_stop_error << ")";
  EXPECT_GE (reclaim_deferrals (), 1) << "vacuum did not leave the log block for a later run";
  EXPECT_TRUE (reclaimed) << "the rerun did not finish the dropped chain";
  expect_value (new_oos_oid, 2 * bridge_oos_get_max_chunk_size_within_page () + 101,
		"the new version's chain must survive");
}

TEST_F (OosRealVacuumHeaderHeld, LiveOosRowInsidVacuumDoesNotWaitForHeldHeapHeader)
{
  OID oos_oid = OID_INITIALIZER;
  OID heap_oid = OID_INITIALIZER;
  insert_row_on_new_page (false, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_NE (heap_oid.pageid, hfid.hpgid);
  const VACUUM_LOG_BLOCKID insert_block = current_log_blockid ();

  const int deferrals_before = deferrals ();
  PGBUF_WATCHER header_watcher;
  ASSERT_TRUE (hold_header_and_close_blocks (header_watcher, insert_block));

  /* Live OOS row only needs VACUUM_RECORD_DELETE_INSID_PREV_VER; vacuum must not look up OOS VFID
   * on the held heap header or defer the block. */
  const bool vacuumed = wait_for_vacuum ([&heap_oid] { return insert_id_vacuumed (heap_oid); }, 60);
  const int deferrals_while_held = deferrals () - deferrals_before;
  release_header (header_watcher);

  EXPECT_TRUE (vacuumed) << "live OOS row insert-id vacuum was blocked by the held heap header";
  EXPECT_EQ (deferrals_while_held, 0) << "vacuum tried to look up the OOS file for INSID_PREV_VER";
  EXPECT_FALSE (oos_unreadable (oos_oid));
}

TEST_F (OosRealVacuumReclaimFault, OtherReclaimFailureStillStopsTheServer)
{
  std::vector<OID> old_chunks;
  OID new_oos_oid;
  update_three_chunk_row_failing_after_tail (ER_GENERIC_ERROR, old_chunks, new_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());

  const bool stopped = wait_for_vacuum ([] { return fail_stops > 0; }, 60);
  EXPECT_TRUE (stopped) << "a reclaim failure that is not a timed-out wait must stop the server";
  EXPECT_EQ (fail_stop_error, ER_GENERIC_ERROR);
  EXPECT_EQ (reclaim_deferrals (), 0) << "a reclaim failure that is not a timed-out wait was deferred";
  /* The hook returns where the server would stop. vacuum_oos_reclaim_notified_chains then takes the error for a
   * failed OOS file lookup and leaves the block for a later run, which here stands in for the run after the
   * restart. */
  EXPECT_TRUE (wait_for_vacuum ([this, &old_chunks] { return all_chunks_gone (old_chunks); }, 60))
      << "the rerun did not finish the dropped chain";
}

// An ER_VACUUM_OOS_RECLAIM_DEFERRED deferral during a block run also narrows the retry filter so the subsequent
// rerun skips B-tree vacuum and unrelated heaps while finishing the dropped chain (CBRD-28819).
class OosRealVacuumReclaimFaultNarrow : public OosRealVacuumReclaimFault
{
  protected:
    /* Non-MVCC OOS inserts advance the log past target_block without emitting heap or B-tree MVCC records. */
    bool fill_log_past_oos (VACUUM_LOG_BLOCKID target_block)
    {
      RECDES filler_rec {};
      if (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096), filler_rec)
	  != NO_ERROR)
	{
	  return false;
	}
      test_oos_utils::auto_freed_recdes_ptr defer_filler (&filler_rec, recdes_free_data_area);
      for (int guard = 0; current_log_blockid () <= target_block; guard++)
	{
	  OID filler_oid = OID_INITIALIZER;
	  if (guard >= 20000
	      || test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, filler_rec, filler_oid) != NO_ERROR)
	    {
	      return false;
	    }
	}
      return true;
    }
};

TEST_F (OosRealVacuumReclaimFaultNarrow, ReclaimDeferralRerunSkipsUnrelatedHeapAndBtree)
{
  if (!has_narrow_retry_vacuum_logs ())
    {
      GTEST_SKIP () << "er_log_vacuum mask " << prm_get_integer_value (PRM_ID_ER_LOG_VACUUM)
		    << " missing required bits (" << VACUUM_NARROW_RETRY_LOG_MASK
		    << "); set CUBRID_ER_LOG_VACUUM=" << VACUUM_NARROW_RETRY_LOG_MASK;
    }

  HFID other_hfid = HFID_INITIALIZER;
  HEAP_SCANCACHE other_scan_cache;
  bool other_scan_started = false;
  BTID btid = BTID_INITIALIZER;
  bool btree_created = false;
  scope_exit cleanup ([&] () noexcept
  {
    er_clear ();
    if (btree_created)
      {
	(void) xbtree_delete_index (thread_p, &btid);
	btree_created = false;
      }
    if (other_scan_started)
      {
	(void) heap_scancache_end (thread_p, &other_scan_cache);
	other_scan_started = false;
      }
    if (!HFID_IS_NULL (&other_hfid))
      {
	(void) xheap_destroy (thread_p, &other_hfid, &class_oid);
	HFID_SET_NULL (&other_hfid);
      }
    (void) xtran_server_commit (thread_p, false);
  });

  ASSERT_EQ (xheap_create (thread_p, &other_hfid, &class_oid, false), NO_ERROR);
  commit_current_tran ();
  start_heap_scan_cache (other_hfid, class_oid, other_scan_cache);
  other_scan_started = true;

  btid.vfid.volid = hfid.vfid.volid;
  ASSERT_NE (xbtree_add_index (thread_p, &btid, &tp_Integer_domain, &class_oid, 0, 0, 0, 0, 0), nullptr);
  btree_created = true;
  commit_current_tran ();

  const int max_chunk = bridge_oos_get_max_chunk_size_within_page ();
  const std::string value = test_oos_utils::make_repeated_pattern_string (2 * max_chunk + 100);
  OID heap_oid = OID_INITIALIZER, old_oos_oid = OID_INITIALIZER;
  insert_row_with_oos (value, heap_oid, old_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  const std::vector<OID> old_chunks = chain_chunk_oids (old_oos_oid);
  ASSERT_EQ (old_chunks.size (), 3U) << "the value must take three chunks";

  RECDES plain_rec {};
  ASSERT_EQ (build_plain_heap_recdes (64, plain_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_plain (&plain_rec, recdes_free_data_area);
  OID other_oid = OID_INITIALIZER;
  ASSERT_EQ (heap_insert_mvcc (other_hfid, class_oid, other_scan_cache, plain_rec, other_oid), NO_ERROR);

  DB_VALUE key;
  db_make_int (&key, 300);
  MVCCID ins_mvccid = logtb_get_current_mvccid (thread_p);
  ASSERT_TRUE (MVCCID_IS_VALID (ins_mvccid));
  MVCC_REC_HEADER btree_ins_hdr = MVCC_REC_HEADER_INITIALIZER;
  btree_set_mvcc_header_ids_for_update (thread_p, false, true, &ins_mvccid, &btree_ins_hdr);
  int unique = 0;
  ASSERT_EQ (btree_insert (thread_p, &btid, &key, &class_oid, &other_oid, SINGLE_ROW_INSERT, NULL, &unique,
			   &btree_ins_hdr), NO_ERROR);

  OID dummy_oid = OID_INITIALIZER;
  ASSERT_EQ (heap_insert_mvcc (other_hfid, class_oid, other_scan_cache, plain_rec, dummy_oid), NO_ERROR);
  commit_current_tran ();

  ASSERT_TRUE (fill_log_past_oos (current_log_blockid () + 1));
  commit_current_tran ();
  flush_log_through_last_record ();
  ASSERT_TRUE (wait_for_vacuum ([&heap_oid, &other_oid, &dummy_oid]
  {
    return insert_id_vacuumed (heap_oid) && insert_id_vacuumed (other_oid) && insert_id_vacuumed (dummy_oid);
  }, 10)) << "vacuum did not finish setup inserts";

  const size_t log_before = server_log ().size ();

  ASSERT_TRUE (fill_log_past_oos (current_log_blockid ()));
  commit_current_tran ();

  OID new_oos_oid = OID_INITIALIZER;
  update_row_uncommitted (heap_oid, value, new_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  ASSERT_EQ (heap_delete_mvcc (other_hfid, class_oid, other_scan_cache, other_oid), NO_ERROR);
  MVCCID del_mvccid = logtb_get_current_mvccid (thread_p);
  ASSERT_TRUE (MVCCID_IS_VALID (del_mvccid));
  MVCC_REC_HEADER btree_del_hdr = MVCC_REC_HEADER_INITIALIZER;
  btree_set_mvcc_header_ids_for_update (thread_p, true, false, &del_mvccid, &btree_del_hdr);
  ASSERT_EQ (btree_mvcc_delete (thread_p, &btid, &key, &class_oid, &other_oid, SINGLE_ROW_DELETE, NULL, &unique,
				&btree_del_hdr), NO_ERROR);
  ASSERT_EQ (current_log_blockid (), update_block) << "update, heap delete and b-tree delete must share one block";
  commit_current_tran ();
  ASSERT_EQ (current_log_blockid (), update_block) << "commit postpone must stay in the same log block";

  oos_test_fail_reclaim_after_chunk_deletes (1, ER_CSS_PTHREAD_COND_TIMEDOUT);
  ASSERT_TRUE (fill_log_past_oos (update_block + 1));
  commit_current_tran ();
  flush_log_through_last_record ();

  const bool reclaimed = wait_for_vacuum ([this, &old_chunks] { return all_chunks_gone (old_chunks); }, 25);
  const bool filter_cleared = wait_for_vacuum ([] { return bridge_vacuum_oos_retry_filter_tracked_count () == 0U; }, 10);
  const std::string delta_log = server_log ().substr (log_before);

  const std::string btree_tag = "vacuum from b-tree: btidp(" + std::to_string (btid.root_pageid) + ", "
				+ std::to_string (btid.vfid.volid) + "|" + std::to_string (btid.vfid.fileid) + ")";
  const std::string other_tag = "in file " + std::to_string (other_hfid.vfid.volid) + "|"
				+ std::to_string (other_hfid.vfid.fileid) + ",";
  const std::string rerun_tag = "rerun block " + std::to_string (update_block) + " for 1 deferred heap(s).";

  EXPECT_EQ (fail_stops, 0) << "a wait for a free buffer that timed out stopped the server (error "
			    << fail_stop_error << ")";
  EXPECT_GE (reclaim_deferrals (), 1);
  EXPECT_TRUE (reclaimed);
  EXPECT_TRUE (filter_cleared);
  EXPECT_EQ (count_occurrences (delta_log, btree_tag), 1);
  EXPECT_EQ (count_occurrences (delta_log, other_tag), 1);
  EXPECT_GE (count_occurrences (delta_log, rerun_tag), 1);
  expect_value (new_oos_oid, 2 * max_chunk + 101, "the new version's chain must survive");
}

// ============================================================================
// TC-R17: Vacuum releases the heap pages of a removed row before the row's OOS reclaim runs (CBRD-28022)
//
// The sysop that removes a row with OOS values runs the OOS reclaim as its commit postpone, and the reclaim deletes
// every chunk of the row's chains. Vacuum held the row's home page, and the forward page of a relocated row, until
// the reclaim ended. When the home page is the heap header page, every INSERT that allocates a heap page or
// synchronizes the best space waited for the whole reclaim. A unit-test hook holds the vacuum worker in the reclaim
// while the test thread latches the row's heap pages and allocates a heap page for an INSERT.
// ============================================================================
class OosRealVacuumReclaimHold : public OosRealVacuum
{
  public:
    /* The hold, which OosRealVacuumHeaderHeldReclaimHold also uses. Written by the vacuum worker through the hook and
     * by the test thread, under hold_mutex. */
    static std::mutex hold_mutex;
    static std::condition_variable hold_cv;
    static bool held;
    static bool released;

    /* Holds a vacuum worker's reclaim until the test releases it, at most 20 seconds so that a failed case still ends
     * within the ctest timeout. */
    static void hold_reclaim (THREAD_ENTRY *worker_thread_p)
    {
      if (!vacuum_is_thread_vacuum_worker (worker_thread_p))
	{
	  return;
	}
      std::unique_lock<std::mutex> lock (hold_mutex);
      held = true;
      hold_cv.notify_all ();
      hold_cv.wait_for (lock, std::chrono::seconds (20), [] { return released; });
    }

    static bool reclaim_held ()
    {
      std::lock_guard<std::mutex> lock (hold_mutex);
      return held;
    }

    static void release_reclaim ()
    {
      std::lock_guard<std::mutex> lock (hold_mutex);
      released = true;
      hold_cv.notify_all ();
    }

    static void reset_hold ()
    {
      std::lock_guard<std::mutex> lock (hold_mutex);
      held = false;
      released = false;
    }

  protected:
    void SetUp () override
    {
      OosRealVacuum::SetUp ();
      reset_hold ();
    }

    void TearDown () override
    {
      release_reclaim ();
      oos_test_set_reclaim_postpone_hook (NULL);
      OosRealVacuum::TearDown ();
    }

    /* Arms the hook, then deletes the row and waits until vacuum holds in its reclaim. */
    bool delete_and_hold_reclaim (OID &heap_oid)
    {
      oos_test_set_reclaim_postpone_hook (hold_reclaim);
      delete_row_and_close_block (heap_oid);
      return !HasFatalFailure () && wait_for_vacuum ([] { return reclaim_held (); }, 30);
    }

    /* True if a conditional WRITE latch on the page succeeds within msecs. A vacuum worker that holds the page through
     * the reclaim keeps it for the whole hold, so every try fails. */
    static bool page_latchable_within (const VPID &vpid, int msecs)
    {
      const auto deadline = std::chrono::steady_clock::now () + std::chrono::milliseconds (msecs);
      do
	{
	  PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_CONDITIONAL_LATCH);
	  if (page != NULL)
	    {
	      pgbuf_unfix_and_init (thread_p, page);
	      return true;
	    }
	  er_clear ();
	  std::this_thread::sleep_for (std::chrono::milliseconds (20));
	}
      while (std::chrono::steady_clock::now () < deadline);
      return false;
    }

    /* What an INSERT does when no heap page has room: allocate one, which latches the heap header and the last heap
     * page with WRITE latches and waits for them (heap_alloc_new_pages), then insert into it. Called only once the
     * header is known to be free, so a wrong release cannot hang the case. */
    bool insert_into_new_page (OID &oid_out)
    {
      RECDES plain_rec {};
      if (build_plain_heap_recdes (64, plain_rec) != NO_ERROR)
	{
	  return false;
	}
      test_oos_utils::auto_freed_recdes_ptr defer_plain (&plain_rec, recdes_free_data_area);
      return insert_into_new_page (plain_rec, oid_out);
    }

    bool insert_into_new_page (RECDES &rec, OID &oid_out)
    {
      VPID new_vpid = VPID_INITIALIZER;
      PGBUF_WATCHER new_watcher;
      if (heap_alloc_new_pages (thread_p, &hfid, 1, &new_vpid, &new_watcher, NULL) != NO_ERROR)
	{
	  er_clear ();
	  return false;
	}
      HEAP_OPERATION_CONTEXT insert_ctx;
      heap_create_insert_context (&insert_ctx, &hfid, &class_oid, &rec, &scan_cache);
      const bool inserted = heap_insert_logical (thread_p, &insert_ctx, &new_watcher) == NO_ERROR;
      if (new_watcher.pgptr != NULL)
	{
	  pgbuf_ordered_unfix (thread_p, &new_watcher);
	}
      oid_out = insert_ctx.res_oid;
      er_clear ();
      return inserted;
    }
};

std::mutex OosRealVacuumReclaimHold::hold_mutex;
std::condition_variable OosRealVacuumReclaimHold::hold_cv;
bool OosRealVacuumReclaimHold::held = false;
bool OosRealVacuumReclaimHold::released = false;

TEST_F (OosRealVacuumReclaimHold, HeaderPageHomeIsFreeWhileTheReclaimRuns)
{
  /* a chain of several chunks, so the reclaim has more than one delete to do */
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (3 * bridge_oos_get_max_chunk_size_within_page ()),
		       heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_EQ (heap_oid.pageid, hfid.hpgid) << "the row must live on the heap header page, as in the report";

  ASSERT_TRUE (delete_and_hold_reclaim (heap_oid)) << "vacuum never reached the OOS reclaim of the deleted row";

  const VPID header_vpid = { hfid.hpgid, hfid.vfid.volid };
  const bool header_free = page_latchable_within (header_vpid, 2000);
  OID new_oid = OID_INITIALIZER;
  bool inserted = false;
  double insert_secs = -1;
  if (header_free)
    {
      const auto start = std::chrono::steady_clock::now ();
      inserted = insert_into_new_page (new_oid);
      insert_secs = std::chrono::duration<double> (std::chrono::steady_clock::now () - start).count ();
    }
  const bool still_held = reclaim_held () && oos_live_recs () > 0;
  release_reclaim ();
  commit_current_tran ();

  EXPECT_TRUE (header_free) << "vacuum held the heap header page, the deleted row's home, through the OOS reclaim";
  EXPECT_TRUE (!header_free || inserted) << "an INSERT into a new heap page failed while the reclaim ran";
  EXPECT_LT (insert_secs, 10.0) << "the INSERT waited for the OOS reclaim";
  EXPECT_TRUE (still_held) << "the reclaim was not held while the test looked";

  EXPECT_TRUE (wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, 30))
      << "the reclaim did not finish after the hold";
  EXPECT_EQ (oos_live_recs (), 0) << "the reclaim left chunks of the chain";
  EXPECT_TRUE (row_removed (slot_record_type (heap_oid))) << "the deleted row is still in its slot";
  if (inserted)
    {
      EXPECT_EQ (slot_record_type (new_oid), (int) REC_HOME) << "the row inserted during the reclaim was lost";
    }
}

TEST_F (OosRealVacuumReclaimHold, RelocatedRowHomeAndForwardPagesAreFreeWhileTheReclaimRuns)
{
  OID heap_oid = OID_INITIALIZER, old_oos_oid = OID_INITIALIZER;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, old_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_EQ (heap_oid.pageid, hfid.hpgid) << "the row must live on the heap header page, as in the report";

  /* Take the rest of the header page, so the grown row moves to another page. */
  {
    const VPID header_vpid = { hfid.hpgid, hfid.vfid.volid };
    PGBUF_WATCHER header_watcher;
    PGBUF_INIT_WATCHER (&header_watcher, PGBUF_ORDERED_HEAP_HDR, &hfid);
    ASSERT_EQ (pgbuf_ordered_fix (thread_p, &header_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &header_watcher), NO_ERROR);
    RECDES filler_rec {};
    ASSERT_EQ (build_plain_heap_recdes (DB_ALIGN (spage_get_free_space (thread_p, header_watcher.pgptr) - 256,
					INT_ALIGNMENT), filler_rec), NO_ERROR);
    test_oos_utils::auto_freed_recdes_ptr defer_filler (&filler_rec, recdes_free_data_area);
    HEAP_OPERATION_CONTEXT ctx;
    heap_create_insert_context (&ctx, &hfid, &class_oid, &filler_rec, &scan_cache);
    ASSERT_EQ (heap_insert_logical (thread_p, &ctx, &header_watcher), NO_ERROR);
    ASSERT_EQ (ctx.res_oid.pageid, hfid.hpgid);
    commit_current_tran ();
  }

  /* The heap relocates a row that grows past the free space of its page. */
  RECDES oos_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (
		     3 * bridge_oos_get_max_chunk_size_within_page ()), oos_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);
  OID oos_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid), NO_ERROR);
  RECDES grown_rec {};
  ASSERT_EQ (build_heap_recdes_with_oos ({oos_oid}, { (INT64) oos_rec.length}, grown_rec, 2048), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_grown (&grown_rec, recdes_free_data_area);
  ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, grown_rec), NO_ERROR);
  const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
  commit_current_tran ();
  ASSERT_EQ (slot_record_type (heap_oid), (int) REC_RELOCATION);
  const PAGEID forward_pageid = forward_page_of (heap_oid);
  ASSERT_NE (forward_pageid, NULL_PAGEID);
  ASSERT_NE (forward_pageid, hfid.hpgid) << "the forward record must not live on the header page";

  /* Let vacuum finish the update first, so the only reclaim postpone left is the one of the delete. */
  close_log_block_containing (hfid, class_oid, scan_cache, update_block);
  ASSERT_TRUE (wait_for_vacuum ([this, &old_oos_oid] { return oos_unreadable (old_oos_oid); }, 30))
      << "vacuum did not reclaim the superseded version's OOS value";

  ASSERT_TRUE (delete_and_hold_reclaim (heap_oid)) << "vacuum never reached the OOS reclaim of the deleted row";

  const VPID home_vpid = { hfid.hpgid, hfid.vfid.volid };
  const VPID forward_vpid = { forward_pageid, hfid.vfid.volid };
  const bool home_free = page_latchable_within (home_vpid, 2000);
  const bool forward_free = page_latchable_within (forward_vpid, 2000);
  const bool still_held = reclaim_held () && !oos_unreadable (oos_oid);
  release_reclaim ();

  EXPECT_TRUE (home_free) << "vacuum held the relocated row's home page (the heap header) through the OOS reclaim";
  EXPECT_TRUE (forward_free) << "vacuum held the relocated row's forward page through the OOS reclaim";
  EXPECT_TRUE (still_held) << "the reclaim was not held while the test looked";

  EXPECT_TRUE (wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, 30))
      << "the reclaim did not finish after the hold";
  EXPECT_TRUE (row_removed (slot_record_type (heap_oid))) << "the deleted row is still in its home slot";
}

/* A heap that reuses slots, so that vacuum may remove a page that the removal of a record emptied. */
class OosRealVacuumReclaimHoldReusable : public OosRealVacuumReclaimHold
{
  protected:
    bool heap_reuses_slots () const override
    {
      return true;
    }
};

TEST_F (OosRealVacuumReclaimHoldReusable, HomePageRemovedWhileTheReclaimRunsEndsTheJobCleanly)
{
  /* The row is the only record of a page other than the header page, so its removal empties the page. */
  RECDES oos_rec {};
  ASSERT_EQ (test_oos_utils::from_string_into_recdes (test_oos_utils::make_repeated_pattern_string (4096), oos_rec),
	     NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);
  OID oos_oid = OID_INITIALIZER;
  ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid), NO_ERROR);
  RECDES heap_rec {};
  ASSERT_EQ (build_heap_recdes_with_oos ({oos_oid}, { (INT64) oos_rec.length}, heap_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_heap (&heap_rec, recdes_free_data_area);
  OID heap_oid = OID_INITIALIZER;
  ASSERT_TRUE (insert_into_new_page (heap_rec, heap_oid));
  commit_current_tran ();
  ASSERT_NE (heap_oid.pageid, hfid.hpgid) << "the row must not live on the header page, which is never removed";
  const VPID home_vpid = { heap_oid.pageid, heap_oid.volid };

  /* The rows that move the log forward go to another heap, so the home page keeps only the row. */
  HFID filler_hfid = HFID_INITIALIZER;
  ASSERT_EQ (xheap_create (thread_p, &filler_hfid, &class_oid, false), NO_ERROR);
  commit_current_tran ();
  HEAP_SCANCACHE filler_cache;
  start_heap_scan_cache (filler_hfid, class_oid, filler_cache);

  oos_test_set_reclaim_postpone_hook (hold_reclaim);
  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
  const MVCCID delete_mvccid = logtb_get_current_mvccid (thread_p);
  const VACUUM_LOG_BLOCKID delete_block = current_log_blockid ();
  commit_current_tran ();
  close_log_block_containing (filler_hfid, class_oid, filler_cache, delete_block);
  const bool held_in_reclaim = !HasFatalFailure () && wait_for_vacuum ([] { return reclaim_held (); }, 30);

  /* What another vacuum worker does when it runs the block of the delete while this one reruns an interrupted block
   * that removes the same record: the page is empty, nobody waits for it, so heap_remove_page_on_vacuum removes it. */
  bool removed = false;
  if (held_in_reclaim)
    {
      /* a conditional latch, retried: the page is not held by the worker, but a flusher may hold it briefly */
      PAGE_PTR home_page = NULL;
      const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (2);
      while (home_page == NULL && std::chrono::steady_clock::now () < deadline)
	{
	  home_page = pgbuf_fix (thread_p, &home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_CONDITIONAL_LATCH);
	  if (home_page == NULL)
	    {
	      er_clear ();
	      std::this_thread::sleep_for (std::chrono::milliseconds (20));
	    }
	}
      if (home_page != NULL)
	{
	  if (spage_number_of_records (home_page) <= 1)
	    {
	      removed = heap_remove_page_on_vacuum (thread_p, &home_page, &hfid);
	    }
	  if (home_page != NULL)
	    {
	      pgbuf_unfix_and_init (thread_p, home_page);
	    }
	}
      er_clear ();
      commit_current_tran ();
    }
  PAGE_PTR probe_page = NULL;
  const bool deallocated = removed
			   && pgbuf_fix_if_not_deallocated (thread_p, &home_vpid, PGBUF_LATCH_READ,
			       PGBUF_UNCONDITIONAL_LATCH, &probe_page) == NO_ERROR && probe_page == NULL;
  if (probe_page != NULL)
    {
      pgbuf_unfix_and_init (thread_p, probe_page);
    }
  release_reclaim ();

  /* Wait for the job to end before any expectation can stop the process: a process stopped before vacuum records the
   * block as done leaves the shared database with a block to rerun on a page removed out of the page status protocol.
   * After the reclaim the worker fixes the home page again: a fix that expects the page to exist stops a debug server
   * there. The delete's MVCCID counts as vacuumed only once the oldest remaining block is newer than it, so move the
   * log past one more block of the filler heap and let vacuum take that block too. */
  const bool reclaimed = wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, 20);
  close_log_block_containing (filler_hfid, class_oid, filler_cache, current_log_blockid ());
  const bool job_ended = wait_for_vacuum ([delete_mvccid] { return vacuum_is_mvccid_vacuumed (delete_mvccid); }, 30);

  EXPECT_TRUE (held_in_reclaim) << "vacuum never reached the OOS reclaim of the deleted row";
  EXPECT_TRUE (removed) << "the emptied home page could not be removed while the reclaim ran";
  EXPECT_TRUE (deallocated) << "the removed home page is still allocated";
  EXPECT_TRUE (reclaimed) << "the reclaim did not finish after the hold";
  EXPECT_TRUE (job_ended) << "vacuum did not finish the job of the deleted row";

  (void) heap_scancache_end (thread_p, &filler_cache);
  (void) xheap_destroy (thread_p, &filler_hfid, &class_oid);
  commit_current_tran ();
}

// ============================================================================
// TC-R18: A failure to log the reclaim intent of a relocated row rolls vacuum's removal back without losing a row
//
// Vacuum removes REC_NEWHOME, then logs the row's OOS chains as a reclaim intent. When the intent cannot be logged,
// the sysop aborts and puts REC_NEWHOME back into its slot. Until CBRD-27858 vacuum had released the forward page by
// then, so an INSERT could take the vacuumed slot and the abort met an occupied slot. A unit-test hook holds the
// vacuum worker before it logs the intent, and fault injection 800002 (FI_TEST_VACUUM_OOS_RECLAIM_INTENT_FAIL) fails
// it, while the test thread inserts a row into the forward page.
// ============================================================================
class OosRealVacuumIntentFail : public OosRealVacuum
{
  protected:
    /* How far the INSERT of the test thread got. The vacuum worker reads it in the hook. */
    enum insert_progress
    {
      INSERT_NOT_STARTED,
      INSERT_FIXING_PAGE,
      INSERT_DONE
    };

    static OID target_oid;		/* the row whose removal the hook holds; set before the hook is armed */
    static THREAD_ENTRY *insert_thread;
    static std::atomic<int> progress;
    static std::atomic<int> intent_calls;	/* for target_oid, each run of its log block makes one */
    static std::atomic<bool> hold_ended;
    static std::atomic<bool> insert_waited;
    static std::atomic<bool> cancelled;

    HFID filler_hfid;			/* rows that move the log forward; they must not fill the forward page */
    HEAP_SCANCACHE filler_cache;

    /* Holds the first removal of target_oid until the INSERT waits for the forward page or is done, at most 20
     * seconds so that a failed case still ends within the ctest timeout. */
    static void hold_intent (THREAD_ENTRY *worker_thread_p, const OID *owner_oid)
    {
      if (!OID_EQ (owner_oid, &target_oid) || ++intent_calls > 1)
	{
	  return;
	}
      /* A log block that another case left behind may have used up the failure of this worker. */
      FI_RESET (worker_thread_p, FI_TEST_VACUUM_OOS_RECLAIM_INTENT_FAIL);

      const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (20);
      while (std::chrono::steady_clock::now () < deadline && !cancelled && progress != INSERT_DONE)
	{
	  /* The INSERT thread changes resume_status under its entry lock. */
	  thread_lock_entry (insert_thread);
	  const bool waiting = insert_thread->resume_status == THREAD_PGBUF_SUSPENDED;
	  thread_unlock_entry (insert_thread);
	  if (progress == INSERT_FIXING_PAGE && waiting)
	    {
	      insert_waited = true;
	      break;
	    }
	  std::this_thread::sleep_for (std::chrono::milliseconds (5));
	}
      hold_ended = true;
    }

    void SetUp () override
    {
      HFID_SET_NULL (&filler_hfid);
#if defined (NDEBUG)
      HFID_SET_NULL (&hfid);
      GTEST_SKIP () << "release builds have no fault injection";
#else
      OosRealVacuum::SetUp ();
      ASSERT_FALSE (HasFatalFailure ());
      ASSERT_TRUE (FI_INSERTED (FI_TEST_VACUUM_OOS_RECLAIM_INTENT_FAIL))
	  << "set CUBRID_FAULT_INJECTION_IDS=" << FI_TEST_VACUUM_OOS_RECLAIM_INTENT_FAIL;
      ASSERT_EQ (xheap_create (thread_p, &filler_hfid, &class_oid, false), NO_ERROR);
      commit_current_tran ();
      start_heap_scan_cache (filler_hfid, class_oid, filler_cache);

      insert_thread = thread_p;
      progress = INSERT_NOT_STARTED;
      intent_calls = 0;
      hold_ended = false;
      insert_waited = false;
      cancelled = false;
#endif
    }

    void TearDown () override
    {
#if !defined (NDEBUG)
      cancelled = true;
      vacuum_oos_test_set_reclaim_intent_hook (NULL);
      if (!HFID_IS_NULL (&filler_hfid))
	{
	  (void) heap_scancache_end (thread_p, &filler_cache);
	  (void) xheap_destroy (thread_p, &filler_hfid, &class_oid);
	  (void) xtran_server_commit (thread_p, false);
	}
      OosRealVacuum::TearDown ();
#endif
    }

    /* Grows the row past the free space of its page, which moves it to a forward page, and gives it a new OOS value.
     * Returns once vacuum has finished the UPDATE, so the only reclaim left is the one of a later DELETE. */
    void relocate_row (OID &heap_oid, const OID &old_oos_oid, const std::string &payload, OID &oos_oid_out,
		       OID &forward_oid_out)
    {
      RECDES oos_rec {};
      ASSERT_EQ (test_oos_utils::from_string_into_recdes (payload, oos_rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_oos (&oos_rec, recdes_free_data_area);
      ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, oos_rec, oos_oid_out), NO_ERROR);
      RECDES grown_rec {};
      ASSERT_EQ (build_heap_recdes_with_oos ({oos_oid_out}, { (INT64) oos_rec.length}, grown_rec, 2048), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer_grown (&grown_rec, recdes_free_data_area);
      ASSERT_EQ (heap_update_mvcc (hfid, class_oid, scan_cache, heap_oid, grown_rec), NO_ERROR);
      const VACUUM_LOG_BLOCKID update_block = current_log_blockid ();
      commit_current_tran ();

      ASSERT_EQ (slot_record_type (heap_oid), (int) REC_RELOCATION);
      forward_oid_out = forward_oid_of (heap_oid);
      ASSERT_FALSE (OID_ISNULL (&forward_oid_out));
      ASSERT_NE (forward_oid_out.pageid, heap_oid.pageid);

      close_log_block_containing (filler_hfid, class_oid, filler_cache, update_block);
      ASSERT_TRUE (wait_for_vacuum ([this, &old_oos_oid, &forward_oid_out]
      {
	return oos_unreadable (old_oos_oid) && insert_id_vacuumed (forward_oid_out);
      }, 30)) << "vacuum did not finish the UPDATE that relocated the row";
    }

    /* Type and bytes of the record in the slot. */
    static std::pair<int, std::string> slot_contents (PAGE_PTR page, PGSLOTID slotid)
    {
      RECDES rec {};
      SPAGE_SLOT *slot = spage_get_slot (page, slotid);
      const int type = slot != NULL ? (int) slot->record_type : (int) REC_UNKNOWN;
      if (row_removed (type) || spage_get_record (thread_p, page, slotid, &rec, PEEK) != S_SUCCESS)
	{
	  return { type, std::string () };
	}
      return { type, std::string (rec.data, rec.length) };
    }

    /* The same for a page the caller does not hold. With conditional set it does not wait for the page, so a caller
     * that holds another page cannot deadlock; it retries for 2 seconds. Type -1 means the page stayed busy. */
    static std::pair<int, std::string> slot_contents (const OID &oid, bool conditional)
    {
      VPID vpid;
      VPID_GET_FROM_OID (&vpid, &oid);
      const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (2);
      do
	{
	  PAGE_PTR page = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_READ,
				     conditional ? PGBUF_CONDITIONAL_LATCH : PGBUF_UNCONDITIONAL_LATCH);
	  if (page != NULL)
	    {
	      std::pair<int, std::string> contents = slot_contents (page, oid.slotid);
	      pgbuf_unfix_and_init (thread_p, page);
	      return contents;
	    }
	  er_clear ();
	  std::this_thread::sleep_for (std::chrono::milliseconds (5));
	}
      while (std::chrono::steady_clock::now () < deadline);
      return { -1, std::string () };
    }

    bool oos_value_is (const OID &oos_oid, const std::string &payload)
    {
      RECDES expected {}, out {};
      if (test_oos_utils::from_string_into_recdes (payload, expected) != NO_ERROR)
	{
	  return false;
	}
      const bool same = test_oos_utils::oos_read_with_alloc (thread_p, oos_oid, out) == NO_ERROR
			&& out.length == expected.length && std::memcmp (out.data, expected.data, out.length) == 0;
      recdes_free_data_area (&expected);
      if (out.data != nullptr)
	{
	  recdes_free_data_area (&out);
	}
      er_clear ();
      return same;
    }
};

OID OosRealVacuumIntentFail::target_oid = OID_INITIALIZER;
THREAD_ENTRY *OosRealVacuumIntentFail::insert_thread = NULL;
std::atomic<int> OosRealVacuumIntentFail::progress { OosRealVacuumIntentFail::INSERT_NOT_STARTED };
std::atomic<int> OosRealVacuumIntentFail::intent_calls { 0 };
std::atomic<bool> OosRealVacuumIntentFail::hold_ended { false };
std::atomic<bool> OosRealVacuumIntentFail::insert_waited { false };
std::atomic<bool> OosRealVacuumIntentFail::cancelled { false };

TEST_F (OosRealVacuumIntentFail, InsertWaitsForTheAbortAndBothRowsSurviveIt)
{
  const std::string payload = test_oos_utils::make_repeated_pattern_string (
				      3 * bridge_oos_get_max_chunk_size_within_page ());
  OID heap_oid = OID_INITIALIZER, old_oos_oid = OID_INITIALIZER;
  insert_row_with_oos (test_oos_utils::make_repeated_pattern_string (4096), heap_oid, old_oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_EQ (heap_oid.pageid, hfid.hpgid);
  fill_header_page ();
  ASSERT_FALSE (HasFatalFailure ());
  OID oos_oid = OID_INITIALIZER, forward_oid = OID_INITIALIZER;
  relocate_row (heap_oid, old_oos_oid, payload, oos_oid, forward_oid);
  ASSERT_FALSE (HasFatalFailure ());

  target_oid = heap_oid;
  vacuum_oos_test_set_reclaim_intent_hook (hold_intent);
  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
  const VACUUM_LOG_BLOCKID delete_block = current_log_blockid ();
  commit_current_tran ();
  /* vacuum cannot reach the row before its log block closes */
  const auto deleted_home = slot_contents (heap_oid, false);
  const auto deleted_forward = slot_contents (forward_oid, false);
  ASSERT_EQ (deleted_home.first, (int) REC_RELOCATION);
  ASSERT_EQ (deleted_forward.first, (int) REC_NEWHOME);
  close_log_block_containing (filler_hfid, class_oid, filler_cache, delete_block);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_TRUE (wait_for_vacuum ([] { return intent_calls > 0; }, 30))
      << "vacuum never reached the reclaim intent of the deleted row";

  /* An INSERT into the forward page. No expectation may end the case while it holds the page. */
  RECDES new_rec {};
  ASSERT_EQ (build_plain_heap_recdes (256, new_rec), NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_new (&new_rec, recdes_free_data_area);
  VPID forward_vpid;
  VPID_GET_FROM_OID (&forward_vpid, &forward_oid);
  PGBUF_WATCHER forward_watcher;
  PGBUF_INIT_WATCHER (&forward_watcher, PGBUF_ORDERED_HEAP_NORMAL, &hfid);
  progress = INSERT_FIXING_PAGE;
  ASSERT_EQ (pgbuf_ordered_fix (thread_p, &forward_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, &forward_watcher), NO_ERROR);

  /* The latch also keeps the rerun of the log block from removing the row. The rerun starts 1 second after the abort
   * and holds the home page while it waits for this latch. If this thread stalled that long, the home record cannot be
   * read here, so the case goes on without that check. */
  EXPECT_TRUE (hold_ended) << "the forward page was free while the removal of the row could still be rolled back";
  EXPECT_EQ (slot_contents (forward_watcher.pgptr, forward_oid.slotid), deleted_forward)
      << "the abort did not restore the forward record";
  const auto restored_home = slot_contents (heap_oid, true);
  if (restored_home.first != -1)
    {
      EXPECT_EQ (restored_home, deleted_home) << "the abort did not restore the home record";
    }
  else
    {
      std::cout << "the home page stayed busy: its restored record is not checked in this run" << std::endl;
    }
  EXPECT_TRUE (oos_value_is (oos_oid, payload)) << "the aborted removal lost the row's OOS value";

  HEAP_OPERATION_CONTEXT insert_ctx;
  heap_create_insert_context (&insert_ctx, &hfid, &class_oid, &new_rec, &scan_cache);
  const int insert_error = heap_insert_logical (thread_p, &insert_ctx, &forward_watcher);
  const OID new_oid = insert_ctx.res_oid;
  if (forward_watcher.pgptr != NULL)
    {
      pgbuf_ordered_unfix (thread_p, &forward_watcher);
    }
  commit_current_tran ();
  EXPECT_EQ (insert_error, NO_ERROR);
  EXPECT_EQ (new_oid.pageid, forward_oid.pageid) << "the INSERT did not use the forward page";
  EXPECT_NE (new_oid.slotid, forward_oid.slotid) << "the INSERT took the slot that the abort restores";
  const auto new_row = slot_contents (new_oid, false);
  EXPECT_EQ (new_row.first, (int) REC_HOME);
  /* Last, because a vacuum that released the page early aborts into the INSERT's slot now, which stops a debug
   * server. */
  progress = INSERT_DONE;

  /* The reclaim deletes the head chunk last, so the whole chain is gone once the head is. */
  EXPECT_TRUE (wait_for_vacuum ([this, &oos_oid, &heap_oid]
  {
    return !chunk_present (oos_oid) && row_removed (slot_record_type (heap_oid));
  }, 30)) << "the rerun of the log block did not remove the row";
  EXPECT_TRUE (insert_waited) << "the INSERT never waited for the forward page";
  EXPECT_GE (intent_calls, 2) << "the first run logged the intent, so nothing was rolled back";
  EXPECT_TRUE (row_removed (slot_record_type (forward_oid))) << "the rerun left the forward record";
  EXPECT_EQ (oos_live_recs (), 0) << "the rerun left chunks of the chain";
  EXPECT_EQ (slot_contents (new_oid, false), new_row) << "the rerun changed the inserted row";
}

// ============================================================================
// A vacuum worker that reruns an interrupted log block releases the home page while the OOS reclaim of a removed row
// runs. Another vacuum worker, which runs the log block that deleted the row, can finish the page meanwhile and set
// its vacuum status to HEAP_PAGE_VACUUM_NONE. The page keeps a live row, so it is not removed. The first worker then
// fixes the page again and reads that status: it must take the page as finished, not stop a debug server on the
// assertion that an interrupted rerun which vacuumed a record never sees HEAP_PAGE_VACUUM_NONE.
//
// A held heap header makes the first run of the delete's block fail its OOS file lookup, so the block is rerun as an
// interrupted block. The test thread then does what the other worker does to the page while the rerun holds in the
// reclaim. Runs with the environment of test_oos_real_vacuum_latch_timeout.
// ============================================================================
class OosRealVacuumHeaderHeldReclaimHold : public OosRealVacuumHeaderHeld
{
  protected:
    void SetUp () override
    {
      OosRealVacuumHeaderHeld::SetUp ();
      OosRealVacuumReclaimHold::reset_hold ();
    }

    void TearDown () override
    {
      OosRealVacuumReclaimHold::release_reclaim ();
      oos_test_set_reclaim_postpone_hook (NULL);
      OosRealVacuumHeaderHeld::TearDown ();
    }
};

TEST_F (OosRealVacuumHeaderHeldReclaimHold, InterruptedRerunFindsThePageFinishedAfterTheReclaim)
{
  /* The row shares its page with a live row, so the page is never emptied and removed. */
  OID heap_oid = OID_INITIALIZER, oos_oid = OID_INITIALIZER;
  insert_row_on_new_page (false, heap_oid, oos_oid);
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_TRUE (close_block_with_oos_fillers (current_log_blockid ()));
  ASSERT_TRUE (wait_for_vacuum ([&heap_oid] { return insert_id_vacuumed (heap_oid); }, 60))
      << "vacuum did not finish the insert";
  const VPID home_vpid = { heap_oid.pageid, heap_oid.volid };

  /* The two inserts left the page expecting an unknown number of vacuums (HEAP_PAGE_VACUUM_UNKNOWN). The delete makes it
   * expect one only if the inserts count as vacuumed, which needs a later log block vacuumed too. */
  MVCCID insert_mvccid = MVCCID_NULL;
  {
    PAGE_PTR home_page = pgbuf_fix (thread_p, &home_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
    ASSERT_NE (home_page, nullptr);
    insert_mvccid = heap_page_get_max_mvccid (thread_p, home_page);
    pgbuf_unfix_and_init (thread_p, home_page);
  }
  /* OOS inserts give vacuum no work, so the later block holds MVCC inserts of another heap, which leave the page
   * alone. */
  HFID filler_hfid = HFID_INITIALIZER;
  ASSERT_EQ (xheap_create (thread_p, &filler_hfid, &class_oid, false), NO_ERROR);
  commit_current_tran ();
  HEAP_SCANCACHE filler_cache;
  start_heap_scan_cache (filler_hfid, class_oid, filler_cache);
  close_log_block_containing (filler_hfid, class_oid, filler_cache, current_log_blockid ());
  ASSERT_FALSE (HasFatalFailure ());
  ASSERT_TRUE (wait_for_vacuum ([insert_mvccid] { return vacuum_is_mvccid_vacuumed (insert_mvccid); }, 30))
      << "the inserts never counted as vacuumed";

  /* The first run of the delete's block fails while the header is held, before it opens the removal's sysop. */
  oos_test_set_reclaim_postpone_hook (OosRealVacuumReclaimHold::hold_reclaim);
  ASSERT_EQ (heap_delete_mvcc (hfid, class_oid, scan_cache, heap_oid), NO_ERROR);
  const MVCCID delete_mvccid = logtb_get_current_mvccid (thread_p);
  const VACUUM_LOG_BLOCKID block = current_log_blockid ();
  commit_current_tran ();
  PGBUF_WATCHER header_watcher;
  const bool header_held = hold_header_and_close_blocks (header_watcher, block);
  const bool interrupted = header_held && wait_for_vacuum ([this, block] { return interrupted_runs (block) >= 1; },
			   60);
  const bool kept = !row_removed (slot_record_type (heap_oid));
  release_header (header_watcher);

  /* The rerun removes the row and holds in its reclaim, with the home page released. */
  const bool held_in_reclaim = interrupted
			       && wait_for_vacuum ([] { return OosRealVacuumReclaimHold::reclaim_held (); }, 30);

  /* What the other worker does at the end of its job: the page expected one vacuum (HEAP_PAGE_VACUUM_ONCE), so it sets
   * the status to HEAP_PAGE_VACUUM_NONE. That worker also logs the change; this case does not crash, so it does not. */
  int status_before = -1;
  bool finished = false;
  if (held_in_reclaim)
    {
      /* a conditional latch, retried: the page is not held by the worker, but a flusher may hold it briefly */
      PAGE_PTR home_page = NULL;
      const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (2);
      while (home_page == NULL && std::chrono::steady_clock::now () < deadline)
	{
	  home_page = pgbuf_fix (thread_p, &home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_CONDITIONAL_LATCH);
	  if (home_page == NULL)
	    {
	      er_clear ();
	      std::this_thread::sleep_for (std::chrono::milliseconds (20));
	    }
	}
      if (home_page != NULL)
	{
	  status_before = (int) heap_page_get_vacuum_status (thread_p, home_page);
	  if (status_before == HEAP_PAGE_VACUUM_ONCE)
	    {
	      heap_page_set_vacuum_status_none (thread_p, home_page);
	      pgbuf_set_dirty (thread_p, home_page, DONT_FREE);
	      finished = true;
	    }
	  pgbuf_unfix_and_init (thread_p, home_page);
	}
      er_clear ();
    }
  OosRealVacuumReclaimHold::release_reclaim ();

  /* Wait for the job to end before any expectation can stop the process. The delete's MVCCID counts as vacuumed only
   * once the oldest remaining block is newer than it, so close one more block. */
  const bool reclaimed = wait_for_vacuum ([this, &oos_oid] { return oos_unreadable (oos_oid); }, 20);
  close_log_block_containing (filler_hfid, class_oid, filler_cache, current_log_blockid ());
  const bool job_ended = wait_for_vacuum ([delete_mvccid] { return vacuum_is_mvccid_vacuumed (delete_mvccid); }, 20);
  const int status_after = page_vacuum_status (heap_oid);
  printf ("[CBRD-28022] interrupted rerun: block %lld interrupted %d times, page status %d before the other worker, "
	  "%d after the job\n", (long long) block, interrupted_runs (block), status_before, status_after);
  fflush (stdout);

  EXPECT_TRUE (header_held) << "OOS filler failed to close the delete's log block";
  EXPECT_TRUE (interrupted) << "the first run of the delete's log block was not interrupted";
  EXPECT_TRUE (kept) << "vacuum removed the deleted row while the header was held";
  EXPECT_TRUE (held_in_reclaim) << "the rerun never reached the OOS reclaim of the deleted row";
  EXPECT_TRUE (finished) << "the page did not expect one vacuum while the reclaim ran (status " << status_before << ")";
  EXPECT_TRUE (reclaimed) << "the reclaim did not finish after the hold";
  EXPECT_TRUE (job_ended) << "vacuum did not finish the job of the deleted row";
  EXPECT_TRUE (row_removed (slot_record_type (heap_oid))) << "the deleted row is still in its slot";
  EXPECT_EQ (status_after, (int) HEAP_PAGE_VACUUM_NONE) << "the finished page expects another vacuum";

  (void) heap_scancache_end (thread_p, &filler_cache);
  (void) xheap_destroy (thread_p, &filler_hfid, &class_oid);
  commit_current_tran ();
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerModeEnv ());
  ::testing::GTEST_FLAG (break_on_failure) = true;
  return RUN_ALL_TESTS ();
}
