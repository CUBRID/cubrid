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
 * test_oos_reclaim.cpp - the OOS reclaimer and reclaim intents (ADR-0008, CBRD-27781)
 *
 * A chain is reclaimed only after the unit that decided it is dead commits, with redo-only chunk deletes,
 * tail first and the head last; each link carries the next chunk's identity stamp. These tests check the
 * properties the design rests on, against the storage code:
 *
 *   - a reclaimed chunk is never restored, even when an enclosing unit aborts, so another insert may take
 *     its slot at once (the CBRD-27781 shape: an abort writing a chunk back over a reused slot);
 *   - a reclaim interrupted part way leaves a linked prefix with an intact head, and a rerun finishes it;
 *   - a rerun never follows a link into a slot that a later insert reused;
 *   - an intent of an aborted unit is discarded, and a failed reclaim of a committed intent is not
 *     reported as done (fail-stop);
 *   - a chain that a rerun cannot finish either, because it is malformed or a page of it cannot be read, is
 *     left and reported, and the other chains are reclaimed.
 *
 * Restart recovery's rerun of a durable intent after a real fail-stop is covered at the SQL level by
 * test_oos_sql_crash_recovery.
 */

#include "gtest/gtest.h"

#include <vector>

#include "log_manager.h"
#include "system_parameter.h"
#include "page_buffer.h"
#include "slotted_page.h"
#include "storage_common.h"
#include "oos_file.hpp"
#include "xserver_interface.h"
#include "test_oos_common.hpp"
#include "test_oos_error_log.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

int bridge_oos_get_max_chunk_size_within_page ();

namespace
{
  bool
  peek_header (const OID &oid, OOS_RECORD_HEADER &header_out)
  {
    VPID vpid = {oid.pageid, oid.volid};
    PAGE_PTR page_ptr = pgbuf_fix (thread_p, &vpid, OLD_PAGE_MAYBE_DEALLOCATED, PGBUF_LATCH_READ,
				   PGBUF_UNCONDITIONAL_LATCH);
    if (page_ptr == nullptr)
      {
	er_clear ();
	return false;
      }
    RECDES rec;
    const bool found = spage_get_record (thread_p, page_ptr, oid.slotid, &rec, PEEK) == S_SUCCESS
		       && rec.length >= OOS_RECORD_HEADER_SIZE;
    if (found)
      {
	std::memcpy (&header_out, rec.data, OOS_RECORD_HEADER_SIZE);
      }
    pgbuf_unfix_and_init (thread_p, page_ptr);
    er_clear ();
    return found;
  }

  /* The slot holds a chunk carrying exactly this stamp. */
  bool
  chunk_is_present (const oos_chain_ref &chunk)
  {
    OOS_RECORD_HEADER header;
    return peek_header (chunk.head_oid, header) && LSA_EQ (&header.identity_stamp, &chunk.identity_stamp);
  }

  /* Inserts a value of n_chunks chunks and returns every chunk with its stamp, head first. */
  void
  insert_chain (const VFID &oos_vfid, int n_chunks, std::vector<oos_chain_ref> &chunks_out)
  {
    const int max_chunk = bridge_oos_get_max_chunk_size_within_page ();
    const std::string value = test_oos_utils::make_repeated_pattern_string (max_chunk * (n_chunks - 1) + 50);
    RECDES rec {};
    ASSERT_EQ (test_oos_utils::from_string_into_recdes (value, rec), NO_ERROR);
    test_oos_utils::auto_freed_recdes_ptr defer (&rec, recdes_free_data_area);

    OID head = OID_INITIALIZER;
    ASSERT_EQ (test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec, head), NO_ERROR);

    chunks_out.clear ();
    oos_chain_ref chunk = {head, NULL_LSA};
    ASSERT_EQ (oos_get_identity_stamp (thread_p, head, &chunk.identity_stamp), NO_ERROR);
    while (true)
      {
	OOS_RECORD_HEADER header;
	ASSERT_TRUE (peek_header (chunk.head_oid, header));
	ASSERT_EQ (header.chunk_index, (int) chunks_out.size ());
	chunks_out.push_back (chunk);
	if (OID_ISNULL (&header.next_chunk_oid))
	  {
	    break;
	  }
	chunk = {header.next_chunk_oid, header.next_chunk_stamp};
      }
    ASSERT_EQ ((int) chunks_out.size (), n_chunks);
  }

  /* Rewrites a chunk's chunk_index in place, unlogged, as on-disk corruption would. */
  void
  corrupt_chunk_index (const OID &oid, int chunk_index)
  {
    VPID vpid = {oid.pageid, oid.volid};
    PAGE_PTR page_ptr = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
    ASSERT_NE (page_ptr, nullptr);
    RECDES rec;
    ASSERT_EQ (spage_get_record (thread_p, page_ptr, oid.slotid, &rec, PEEK), S_SUCCESS);
    OOS_RECORD_HEADER header;
    std::memcpy (&header, rec.data, OOS_RECORD_HEADER_SIZE);
    header.chunk_index = chunk_index;
    std::memcpy (rec.data, &header, OOS_RECORD_HEADER_SIZE);
    pgbuf_set_dirty (thread_p, page_ptr, FREE);
  }

  /* Rewrites a chunk's link fields in place, unlogged: forges a chain whose chunks share one page. */
  void
  forge_link (const OID &oid, int chunk_index, const OID &next_oid, const LOG_LSA &next_stamp)
  {
    VPID vpid = {oid.pageid, oid.volid};
    PAGE_PTR page_ptr = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
    ASSERT_NE (page_ptr, nullptr);
    RECDES rec;
    ASSERT_EQ (spage_get_record (thread_p, page_ptr, oid.slotid, &rec, PEEK), S_SUCCESS);
    OOS_RECORD_HEADER header;
    std::memcpy (&header, rec.data, OOS_RECORD_HEADER_SIZE);
    header.chunk_index = chunk_index;
    header.next_chunk_oid = next_oid;
    header.next_chunk_stamp = next_stamp;
    std::memcpy (rec.data, &header, OOS_RECORD_HEADER_SIZE);
    pgbuf_set_dirty (thread_p, page_ptr, FREE);
  }

  int g_fail_stops = 0;
  int g_fail_stop_error = NO_ERROR;

  void
  record_fail_stop (int error)
  {
    g_fail_stops++;
    g_fail_stop_error = error;
  }
}

class OosReclaimTest : public ::testing::Test
{
  protected:
    VFID oos_vfid;

    void SetUp () override
    {
      ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);
      g_fail_stops = 0;
      g_fail_stop_error = NO_ERROR;
    }

    void TearDown () override
    {
      pgbuf_test_clear_read_failures ();
      oos_test_fail_reclaim_after_chunk_deletes (-1);
      oos_test_fail_hint_error_level_pushes (0);
      oos_test_set_reclaim_fail_stop_hook (NULL);
      EXPECT_EQ (oos_remove_file (thread_p, oos_vfid), NO_ERROR);
      EXPECT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
    }
};

/* ADR-0008 decision 4: every link carries the next chunk's stamp; with the 64-bit total length of internal LOB the
 * chunk header is 40B. */
TEST_F (OosReclaimTest, EveryLinkCarriesTheStampTheNextChunkWasWrittenWith)
{
  EXPECT_EQ (OOS_RECORD_HEADER_SIZE, 40);

  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 4, chunks);
  for (std::size_t i = 0; i < chunks.size (); i++)
    {
      LOG_LSA stored = NULL_LSA;
      ASSERT_EQ (oos_get_identity_stamp (thread_p, chunks[i].head_oid, &stored), NO_ERROR);
      EXPECT_TRUE (LSA_EQ (&stored, &chunks[i].identity_stamp)) << "chunk " << i;
    }
  OOS_RECORD_HEADER tail;
  ASSERT_TRUE (peek_header (chunks.back ().head_oid, tail));
  EXPECT_TRUE (OID_ISNULL (&tail.next_chunk_oid));
  EXPECT_TRUE (LSA_ISNULL (&tail.next_chunk_stamp));
}

/* CBRD-27781: an abort of the enclosing unit must not write a reclaimed chunk back, because another insert
 * may already hold its slot. The reclaimer's deletes are redo-only. */
TEST_F (OosReclaimTest, EnclosingAbortRestoresNoReclaimedChunkEvenAfterSlotReuse)
{
  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 1, chunks);

  log_sysop_start (thread_p);
  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, chunks[0], &outcome), NO_ERROR);
  EXPECT_EQ (outcome, OOS_DELETE_RECLAIMED);

  /* Another unit takes the freed slot and commits: a nested system operation stands for it here, because
   * its commit makes the insert permanent whatever the enclosing unit does next. */
  std::vector<oos_chain_ref> occupant;
  bool reused = false;
  for (int i = 0; i < 2000 && !reused; i++)
    {
      log_sysop_start (thread_p);
      insert_chain (oos_vfid, 1, occupant);
      log_sysop_commit (thread_p);
      reused = OID_EQ (&occupant[0].head_oid, &chunks[0].head_oid);
    }
  ASSERT_TRUE (reused) << "no insert reused the freed slot";

  /* Before ADR-0008 this abort replayed the delete's undo into the occupied slot. */
  log_sysop_abort (thread_p);

  EXPECT_FALSE (chunk_is_present (chunks[0])) << "an abort restored a reclaimed chunk";
  EXPECT_TRUE (chunk_is_present (occupant[0])) << "the abort damaged the committed occupant of the slot";
}

TEST_F (OosReclaimTest, RerunAfterAReclaimInterruptedPartWayFinishesTheChain)
{
  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 4, chunks);

  oos_test_fail_reclaim_after_chunk_deletes (2);
  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
  EXPECT_EQ (oos_delete (thread_p, oos_vfid, chunks[0], &outcome), ER_GENERIC_ERROR);
  er_clear ();
  EXPECT_EQ (outcome, OOS_DELETE_OUTCOME_UNKNOWN);

  /* Tail first: chunks 3 and 2 are gone, 0 and 1 still form a linked prefix from an intact head. */
  EXPECT_TRUE (chunk_is_present (chunks[0]));
  EXPECT_TRUE (chunk_is_present (chunks[1]));
  EXPECT_FALSE (chunk_is_present (chunks[2]));
  EXPECT_FALSE (chunk_is_present (chunks[3]));

  ASSERT_EQ (oos_delete (thread_p, oos_vfid, chunks[0], &outcome), NO_ERROR);
  EXPECT_EQ (outcome, OOS_DELETE_RECLAIMED);
  for (std::size_t i = 0; i < chunks.size (); i++)
    {
      EXPECT_FALSE (chunk_is_present (chunks[i])) << "chunk " << i;
    }

  /* A third run finds nothing left and skips. */
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, chunks[0], &outcome), NO_ERROR);
  EXPECT_NE (outcome, OOS_DELETE_RECLAIMED);
}

TEST_F (OosReclaimTest, RerunDoesNotFollowALinkIntoASlotALaterInsertReused)
{
  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 2, chunks);

  /* The first run deletes the tail and fails before the head. */
  oos_test_fail_reclaim_after_chunk_deletes (1);
  EXPECT_EQ (oos_delete (thread_p, oos_vfid, chunks[0]), ER_GENERIC_ERROR);
  er_clear ();
  ASSERT_TRUE (chunk_is_present (chunks[0]));
  ASSERT_FALSE (chunk_is_present (chunks[1]));

  /* A later insert takes the tail's slot; the head's link still names that slot. */
  std::vector<oos_chain_ref> occupant;
  bool reused = false;
  for (int i = 0; i < 2000 && !reused; i++)
    {
      insert_chain (oos_vfid, 1, occupant);
      reused = OID_EQ (&occupant[0].head_oid, &chunks[1].head_oid);
    }
  ASSERT_TRUE (reused) << "no insert reused the freed tail slot";
  ASSERT_FALSE (LSA_EQ (&occupant[0].identity_stamp, &chunks[1].identity_stamp));

  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, chunks[0], &outcome), NO_ERROR);
  EXPECT_EQ (outcome, OOS_DELETE_RECLAIMED);
  EXPECT_FALSE (chunk_is_present (chunks[0]));
  EXPECT_TRUE (chunk_is_present (occupant[0])) << "the rerun followed a stale link and deleted another value";
}

TEST_F (OosReclaimTest, IntentOfAnAbortedUnitIsDiscardedAndOfACommittedUnitReclaims)
{
  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 3, chunks);
  const OID owner = OID_INITIALIZER;

  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {chunks[0]}), NO_ERROR);
  EXPECT_TRUE (chunk_is_present (chunks[0])) << "an intent must not reclaim before its unit commits";
  log_sysop_abort (thread_p);
  for (std::size_t i = 0; i < chunks.size (); i++)
    {
      EXPECT_TRUE (chunk_is_present (chunks[i])) << "an aborted unit reclaimed chunk " << i;
    }

  const std::size_t emptied_before = oos_test_reclaim_emptied_count (oos_vfid);
  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {chunks[0]}), NO_ERROR);
  log_sysop_commit (thread_p);
  for (std::size_t i = 0; i < chunks.size (); i++)
    {
      EXPECT_FALSE (chunk_is_present (chunks[i])) << "a committed intent left chunk " << i;
    }
  /* Each chunk of a multi-page value fills its own page, so the reclaim emptied pages the next growth reuses. */
  EXPECT_GT (oos_test_reclaim_emptied_count (oos_vfid), emptied_before);
}

TEST_F (OosReclaimTest, FailedReclaimOfACommittedIntentFailStopsInsteadOfReportingDone)
{
  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 3, chunks);
  const OID owner = OID_INITIALIZER;

  oos_test_set_reclaim_fail_stop_hook (record_fail_stop);
  oos_test_fail_reclaim_after_chunk_deletes (1);

  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {chunks[0]}), NO_ERROR);
  log_sysop_commit (thread_p);

  EXPECT_EQ (g_fail_stops, 1) << "a failed reclaim of a committed intent must stop the server";
  EXPECT_EQ (g_fail_stop_error, ER_GENERIC_ERROR);
  er_clear ();

  /* What the stopped server leaves for restart recovery: a linked prefix from an intact head. */
  EXPECT_TRUE (chunk_is_present (chunks[0]));
  EXPECT_TRUE (chunk_is_present (chunks[1]));
  EXPECT_FALSE (chunk_is_present (chunks[2]));

  /* The rerun recovery performs. */
  oos_test_set_reclaim_fail_stop_hook (NULL);
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, chunks[0]), NO_ERROR);
  for (std::size_t i = 0; i < chunks.size (); i++)
    {
      EXPECT_FALSE (chunk_is_present (chunks[i])) << "chunk " << i;
    }
}

/* A committed intent runs as a postpone, which has no later run to be left to, so even an error vacuum's notification
 * consumer treats as transient stops the server there. Only that consumer leaves it to a later run of its log block
 * (CBRD-28377). A real page wait does not time out in a postpone (the transaction is not active, so it waits again);
 * the injected ER_PB_FREE_BUFFER_TIMEDOUT stands for any error the consumer would leave to a later run. */
TEST_F (OosReclaimTest, TransientErrorInTheReclaimOfACommittedIntentStillFailStops)
{
  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 3, chunks);
  const OID owner = OID_INITIALIZER;

  oos_test_set_reclaim_fail_stop_hook (record_fail_stop);
  oos_test_fail_reclaim_after_chunk_deletes (1, ER_PB_FREE_BUFFER_TIMEDOUT);

  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {chunks[0]}), NO_ERROR);
  log_sysop_commit (thread_p);

  EXPECT_EQ (g_fail_stops, 1) << "a transient error in a committed intent's reclaim must stop the server";
  EXPECT_EQ (g_fail_stop_error, ER_PB_FREE_BUFFER_TIMEDOUT);
  er_clear ();

  /* What the stopped server leaves for restart recovery: a linked prefix from an intact head. */
  EXPECT_TRUE (chunk_is_present (chunks[0]));
  EXPECT_TRUE (chunk_is_present (chunks[1]));
  EXPECT_FALSE (chunk_is_present (chunks[2]));

  /* The rerun restart recovery performs finishes the linked prefix. */
  oos_test_set_reclaim_fail_stop_hook (NULL);
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, chunks[0]), NO_ERROR);
  for (std::size_t i = 0; i < chunks.size (); i++)
    {
      EXPECT_FALSE (chunk_is_present (chunks[i])) << "chunk " << i;
    }
}

/* log_do_postpone, the path a transaction takes when its postpones overflow the postpone cache (and the one
 * restart recovery takes), skipped a postpone whose LSA is the last parent of a system operation that started
 * right after it. An UPDATE that drops a chain followed by an OOS page allocation, as in a bulk UPDATE, lost its
 * reclaim this way and leaked the chain. */
TEST_F (OosReclaimTest, PostponeRightBeforeASystemOperationRunsWhenTheCacheOverflows)
{
  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 1, chunks);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  const OID owner = OID_INITIALIZER;

  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {chunks[0]}), NO_ERROR);

  /* A committed system operation whose last parent is the postpone above. */
  std::vector<oos_chain_ref> other;
  log_sysop_start (thread_p);
  insert_chain (oos_vfid, 1, other);
  log_sysop_commit (thread_p);

  /* Overflow the postpone cache so the commit falls back to log_do_postpone. The references are stale: their
   * reclaim skips. */
  oos_chain_ref stale = other[0];
  stale.identity_stamp.offset++;
  const int overflow = prm_get_integer_value (PRM_ID_LOG_POSTPONE_CACHE_SIZE) + 8;
  for (int i = 0; i < overflow; i++)
    {
      ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {stale}), NO_ERROR);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  EXPECT_FALSE (chunk_is_present (chunks[0])) << "the postpone right before the system operation did not run";
  EXPECT_TRUE (chunk_is_present (other[0])) << "a stale reference reclaimed a live chain";
}

/* A reclaim that a malformed chain rejects before modifying anything fails the same way on every rerun, so
 * stopping the server would make restart recovery stop again and the database would never open. The
 * reclaim leaves that chain, reports it, and reclaims the others; a rerun does the same. */
TEST_F (OosReclaimTest, MalformedChainIsLeftAndReportedWhileTheOtherChainsAreReclaimed)
{
  std::vector<oos_chain_ref> bad, good;
  insert_chain (oos_vfid, 3, bad);
  insert_chain (oos_vfid, 3, good);
  corrupt_chunk_index (bad[1].head_oid, 6);
  const OID owner = OID_INITIALIZER;
  oos_test_set_reclaim_fail_stop_hook (record_fail_stop);

  for (int run = 0; run < 2; run++)
    {
      /* The second run is the rerun restart recovery performs: it reads the same intent from the log. */
      const long log_offset = test_oos_error_log::error_log_size ();
      ASSERT_GE (log_offset, 0) << "the test requires the error log to be a readable file";
      log_sysop_start (thread_p);
      ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {bad[0], good[0]}), NO_ERROR);
      log_sysop_commit (thread_p);

      EXPECT_EQ (g_fail_stops, 0) << "run " << run << ": a malformed chain must not stop the server";
      EXPECT_EQ (er_errid (), NO_ERROR) << "run " << run;
      EXPECT_TRUE (test_oos_error_log::error_log_contains_since (log_offset, "skipped a malformed chain"))
	  << "run " << run << ": the skipped chain must be reported";
      for (std::size_t i = 0; i < bad.size (); i++)
	{
	  EXPECT_TRUE (chunk_is_present (bad[i])) << "run " << run << ": malformed chunk " << i << " was touched";
	  EXPECT_FALSE (chunk_is_present (good[i])) << "run " << run << ": chunk " << i << " of the other chain";
	}
    }

  /* Let TearDown remove the file without the corrupted chunk in it. */
  corrupt_chunk_index (bad[1].head_oid, 1);
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, bad[0]), NO_ERROR);
}

TEST_F (OosReclaimTest, BatchIntentReclaimsSamePageSingleChunkAndMixedChains)
{
  std::vector<std::vector<oos_chain_ref>> singles (4);
  for (int i = 0; i < 4; ++i)
    {
      insert_chain (oos_vfid, 1, singles[i]);
    }
  /* All 4 small single-chunk values should share one OOS page. */
  const PAGEID shared_pageid = singles[0][0].head_oid.pageid;
  for (int i = 1; i < 4; ++i)
    {
      ASSERT_EQ (singles[i][0].head_oid.pageid, shared_pageid);
    }

  std::vector<oos_chain_ref> multi;
  insert_chain (oos_vfid, 2, multi);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  oos_chain_ref stale = singles[0][0];
  stale.identity_stamp.offset++;

  const OID owner = OID_INITIALIZER;
  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test",
  { singles[0][0], singles[1][0], stale, multi[0], singles[2][0], singles[3][0] }), NO_ERROR);
  log_sysop_commit (thread_p);

  for (int i = 0; i < 4; ++i)
    {
      EXPECT_FALSE (chunk_is_present (singles[i][0])) << "single-chunk " << i;
    }
  EXPECT_FALSE (chunk_is_present (multi[0]));
  EXPECT_FALSE (chunk_is_present (multi[1]));

  /* Bestspace cache and header best[] should allow inserting a new large chunk onto the freed page. */
  std::vector<oos_chain_ref> reused_page_chain;
  insert_chain (oos_vfid, 1, reused_page_chain);
  EXPECT_EQ (reused_page_chain[0].head_oid.pageid, shared_pageid);
}

TEST_F (OosReclaimTest, BatchIntentFailStopsAtExactChunkAndRerunFinishes)
{
  std::vector<std::vector<oos_chain_ref>> singles (4);
  for (int i = 0; i < 4; ++i)
    {
      insert_chain (oos_vfid, 1, singles[i]);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  const OID owner = OID_INITIALIZER;
  oos_test_set_reclaim_fail_stop_hook (record_fail_stop);
  oos_test_fail_reclaim_after_chunk_deletes (2);

  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test",
  { singles[0][0], singles[1][0], singles[2][0], singles[3][0] }), NO_ERROR);
  log_sysop_commit (thread_p);

  EXPECT_EQ (g_fail_stops, 1);
  EXPECT_EQ (g_fail_stop_error, ER_GENERIC_ERROR);
  er_clear ();
  EXPECT_FALSE (chunk_is_present (singles[0][0]));
  EXPECT_FALSE (chunk_is_present (singles[1][0]));
  EXPECT_TRUE (chunk_is_present (singles[2][0]));
  EXPECT_TRUE (chunk_is_present (singles[3][0]));

  oos_test_set_reclaim_fail_stop_hook (NULL);
  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test",
  { singles[0][0], singles[1][0], singles[2][0], singles[3][0] }), NO_ERROR);
  log_sysop_commit (thread_p);

  for (int i = 0; i < 4; ++i)
    {
      EXPECT_FALSE (chunk_is_present (singles[i][0])) << "single-chunk " << i;
    }
}

TEST_F (OosReclaimTest, ForgedSamePageChainsAreReclaimedTailFirstAndTheRerunFinishes)
{
  std::vector<std::vector<oos_chain_ref>> s (4);
  for (int i = 0; i < 4; ++i)
    {
      insert_chain (oos_vfid, 1, s[i]);
      ASSERT_EQ (s[i][0].head_oid.pageid, s[0][0].head_oid.pageid);
    }
  /* chain X = s0 -> s1, chain Y = s2 -> s3, all on one page */
  forge_link (s[1][0].head_oid, 1, oid_Null_oid, NULL_LSA);
  forge_link (s[0][0].head_oid, 0, s[1][0].head_oid, s[1][0].identity_stamp);
  forge_link (s[3][0].head_oid, 1, oid_Null_oid, NULL_LSA);
  forge_link (s[2][0].head_oid, 0, s[3][0].head_oid, s[3][0].identity_stamp);
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  const std::size_t emptied_before = oos_test_reclaim_emptied_count (oos_vfid);
  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, s[0][0], &outcome), NO_ERROR);
  EXPECT_EQ (outcome, OOS_DELETE_RECLAIMED);
  EXPECT_FALSE (chunk_is_present (s[0][0]));
  EXPECT_FALSE (chunk_is_present (s[1][0]));
  EXPECT_TRUE (chunk_is_present (s[2][0])) << "chain X's reclaim touched chain Y";
  EXPECT_TRUE (chunk_is_present (s[3][0]));
  EXPECT_EQ (oos_test_reclaim_emptied_count (oos_vfid), emptied_before);

  oos_test_fail_reclaim_after_chunk_deletes (1);
  EXPECT_EQ (oos_delete (thread_p, oos_vfid, s[2][0]), ER_GENERIC_ERROR);
  er_clear ();
  EXPECT_TRUE (chunk_is_present (s[2][0]));
  EXPECT_FALSE (chunk_is_present (s[3][0]));

  ASSERT_EQ (oos_delete (thread_p, oos_vfid, s[2][0], &outcome), NO_ERROR);
  EXPECT_EQ (outcome, OOS_DELETE_RECLAIMED);
  EXPECT_EQ (oos_test_reclaim_emptied_count (oos_vfid), emptied_before + 1);
}

TEST_F (OosReclaimTest, BatchStaleStampOnTheHeldPageDeletesNothingTheStampDoesNotName)
{
  std::vector<std::vector<oos_chain_ref>> s (3);
  for (int i = 0; i < 3; ++i)
    {
      insert_chain (oos_vfid, 1, s[i]);
      ASSERT_EQ (s[i][0].head_oid.pageid, s[0][0].head_oid.pageid);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
  oos_chain_ref stale_of_s1 = s[1][0];
  stale_of_s1.identity_stamp.offset++;
  const OID owner = OID_INITIALIZER;
  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test",
  { s[0][0], stale_of_s1, s[2][0] }), NO_ERROR);
  log_sysop_commit (thread_p);
  EXPECT_FALSE (chunk_is_present (s[0][0]));
  EXPECT_TRUE (chunk_is_present (s[1][0])) << "a stale stamp on the held page deleted another chunk";
  EXPECT_FALSE (chunk_is_present (s[2][0]));
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, s[1][0]), NO_ERROR);
}

/* An out-of-memory error-level push before a free-space hint update skips the hint: the failed reclaim keeps
 * its error, instead of std::bad_alloc escaping the scope_exit that flushes the owned header updates. */
TEST_F (OosReclaimTest, HintErrorLevelPushOutOfMemoryKeepsTheReclaimErrorAndSkipsTheHint)
{
  /* Keep a live chunk on the tail page so #8493 empty-page skipping still calls oos_stats_record_delete. */
  std::vector<oos_chain_ref> keeper;
  insert_chain (oos_vfid, 1, keeper);
  std::vector<oos_chain_ref> chunks;
  insert_chain (oos_vfid, 2, chunks);
  ASSERT_EQ (chunks[1].head_oid.pageid, keeper[0].head_oid.pageid);

  er_clear ();
  oos_test_fail_reclaim_after_chunk_deletes (1);
  /* The tail page's bestspace update, then the owned header best[] flush. */
  oos_test_fail_hint_error_level_pushes (2);
  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
  const int rc = oos_delete (thread_p, oos_vfid, chunks[0], &outcome);
  const int stacked = er_errid ();
  EXPECT_EQ (oos_test_fail_hint_error_level_pushes (0), 0) << "a hint update did not try its error-level push";

  EXPECT_EQ (rc, ER_GENERIC_ERROR);
  EXPECT_EQ (stacked, rc);
  EXPECT_TRUE (chunk_is_present (chunks[0]));
  EXPECT_FALSE (chunk_is_present (chunks[1]));

  er_clear ();
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, chunks[0], &outcome), NO_ERROR);
  EXPECT_EQ (outcome, OOS_DELETE_RECLAIMED);
  EXPECT_TRUE (chunk_is_present (keeper[0]));
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, keeper[0]), NO_ERROR);
}

/* The batch reclaimer finishes its held page and flushes its header updates with both pushes failing. */
TEST_F (OosReclaimTest, BatchHintErrorLevelPushOutOfMemoryStillFinishesTheBatch)
{
  /* Keep s[3] live on the shared page so deleting s[0..2] still leaves records on the page and flushes hints. */
  std::vector<std::vector<oos_chain_ref>> s (4);
  for (int i = 0; i < 4; ++i)
    {
      insert_chain (oos_vfid, 1, s[i]);
      ASSERT_EQ (s[i][0].head_oid.pageid, s[0][0].head_oid.pageid);
    }
  ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

  const OID owner = OID_INITIALIZER;
  oos_test_set_reclaim_fail_stop_hook (record_fail_stop);
  oos_test_fail_hint_error_level_pushes (2);
  log_sysop_start (thread_p);
  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test",
  { s[0][0], s[1][0], s[2][0] }), NO_ERROR);
  log_sysop_commit (thread_p);
  EXPECT_EQ (oos_test_fail_hint_error_level_pushes (0), 0) << "a hint update did not try its error-level push";
  EXPECT_EQ (g_fail_stops, 0);
  for (int i = 0; i < 3; ++i)
    {
      EXPECT_FALSE (chunk_is_present (s[i][0])) << "chain " << i;
    }
  EXPECT_TRUE (chunk_is_present (s[3][0]));
  ASSERT_EQ (oos_delete (thread_p, oos_vfid, s[3][0]), NO_ERROR);
}

/* CBRD-29065: a page that cannot be read from its volume fails the same way on every rerun, like a malformed chain.
 * Stopping the server at it would stop the server again at the same page after every restart. The reclaim leaves
 * the chain, reports it, and reclaims the others. The walk that collects a chain reads every chunk before the first
 * delete, so an unreadable head, middle or tail chunk leaves the whole chain, not a prefix with its tail unlinked. */
TEST_F (OosReclaimTest, ChainWithAnUnreadablePageIsLeftAndReportedWhileTheOtherChainsAreReclaimed)
{
  const OID owner = OID_INITIALIZER;
  oos_test_set_reclaim_fail_stop_hook (record_fail_stop);

  for (int unreadable = 0; unreadable < 3; unreadable++)
    {
      std::vector<oos_chain_ref> bad, good;
      insert_chain (oos_vfid, 3, bad);
      insert_chain (oos_vfid, 3, good);
      for (const oos_chain_ref &chunk : good)
	{
	  /* Only the bad chain's chunk is unreadable. */
	  ASSERT_NE (chunk.head_oid.pageid, bad[unreadable].head_oid.pageid);
	}

      for (int run = 0; run < 2; run++)
	{
	  /* The second run is the rerun restart recovery performs: it finds the other chain gone, and leaves the
	   * unreadable one again, so the run-postpone system operation logs nothing of its own. */
	  ASSERT_TRUE (test_oos_utils::make_oid_page_unreadable (thread_p, bad[unreadable].head_oid))
	      << "chunk " << unreadable;
	  const long log_offset = test_oos_error_log::error_log_size ();
	  ASSERT_GE (log_offset, 0) << "the test requires the error log to be a readable file";
	  log_sysop_start (thread_p);
	  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {bad[0], good[0]}), NO_ERROR);
	  log_sysop_commit (thread_p);
	  pgbuf_test_clear_read_failures ();

	  EXPECT_EQ (g_fail_stops, 0) << "chunk " << unreadable << " run " << run
				      << ": an unreadable page must not stop the server";
	  EXPECT_EQ (er_errid (), NO_ERROR) << "chunk " << unreadable << " run " << run;
	  EXPECT_TRUE (test_oos_error_log::error_log_mentions_since (log_offset, ER_IO_READ))
	      << "chunk " << unreadable << " run " << run << ": the failed read must be reported";
	  EXPECT_TRUE (test_oos_error_log::error_log_contains_since (log_offset,
		       "skipped a chain with an unreadable page"))
	      << "chunk " << unreadable << " run " << run << ": the skipped chain must be reported";
	  for (std::size_t i = 0; i < bad.size (); i++)
	    {
	      EXPECT_TRUE (chunk_is_present (bad[i])) << "chunk " << unreadable << " run " << run
						      << ": chunk " << i << " of the chain with the unreadable page";
	      EXPECT_FALSE (chunk_is_present (good[i])) << "chunk " << unreadable << " run " << run
		  << ": chunk " << i << " of the other chain";
	    }
	}

      /* Once the page can be read again, the chain is whole and an ordinary reclaim takes it. */
      ASSERT_EQ (oos_delete (thread_p, oos_vfid, bad[0], NULL), NO_ERROR);
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerEnv ());
  return RUN_ALL_TESTS ();
}
