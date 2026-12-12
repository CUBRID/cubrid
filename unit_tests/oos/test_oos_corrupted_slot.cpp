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
 * test_oos_corrupted_slot.cpp - an occupied OOS slot whose record cannot be read (CBRD-28277)
 *
 * oos_is_slot_empty tells an empty slot from an occupied one by the record type alone. A slot that is not
 * deleted but whose record spage_get_record cannot read exists only on a corrupted page. Before CBRD-28277
 * the probes took such a slot for an empty one and went on without a report (OOS_CHUNK_SLOT_EMPTY, "gone").
 * They now report a corrupted chain (ER_HEAP_OOS_CORRUPTED_RECORD), which the committed reclaim reports and
 * skips (oos_reclaim_skip_if_permanent). The probes must neither assert nor fail with another error: restart
 * recovery reruns a committed reclaim, so the server would stop at the same slot on every restart.
 *
 * The tests corrupt the record offset of a slot in the buffered page, without logging the change or setting
 * the page dirty, and restore it before they finish. If the process dies in between and the page was
 * already dirty, a flush can still write the corrupted slot to disk, so this binary owns its database
 * (ooscorruptdb) instead of sharing the unittestdb fixture with the rest of the OOS suite.
 */

#include "gtest/gtest.h"
#include <cstring>
#include <string>
#include <vector>

#include "error_manager.h"
#include "log_lsa.hpp"
#include "log_manager.h"
#include "oos_file.hpp"
#include "oos_log.hpp"
#include "page_buffer.h"
#include "slotted_page.h"
#include "storage_common.h"
#include "xserver_interface.h"
#include "test_oos_common.hpp"
#include "test_oos_error_log.hpp"
#include "test_oos_log.hpp"

using test_oos_error_log::error_log_contains_since;
using test_oos_error_log::error_log_size;

namespace
{
  int g_fail_stops = 0;
  int g_fail_stop_error = NO_ERROR;

  void
  record_fail_stop (int error)
  {
    g_fail_stops++;
    g_fail_stop_error = error;
  }
}

class OosCorruptedSlot : public ::testing::Test
{
  protected:
    VFID oos_vfid;

    void SetUp () override
    {
      ASSERT_EQ (oos_create_file (thread_p, oos_vfid), NO_ERROR);
      g_fail_stops = 0;
      g_fail_stop_error = NO_ERROR;
      ASSERT_GE (error_log_size (), 0) << "the fixture requires a readable server error log";
      er_clear ();
    }

    void TearDown () override
    {
      oos_test_set_reclaim_fail_stop_hook (NULL);
      EXPECT_EQ (oos_remove_file (thread_p, oos_vfid), NO_ERROR);
      EXPECT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
    }

    /* Inserts payload as one OOS value chain and returns the reference the owning record would store. */
    void insert_chain (const std::string &payload, oos_chain_ref &ref_out)
    {
      RECDES rec{};
      ASSERT_EQ (test_oos_utils::from_string_into_recdes (payload, rec), NO_ERROR);
      test_oos_utils::auto_freed_recdes_ptr defer (&rec, recdes_free_data_area);
      ref_out.head_oid = OID_INITIALIZER;
      ref_out.identity_stamp = NULL_LSA;
      ASSERT_EQ (oos_insert (thread_p, oos_vfid, oos_buffer (rec.data, (std::size_t) rec.length), ref_out.head_oid,
			     &ref_out.identity_stamp), NO_ERROR);
    }

    /* Reads the chain through ref into a buffer of the given length. */
    int read_chain (const oos_chain_ref &ref, std::size_t length, std::string &out)
    {
      out.assign (length, '?');
      return oos_read (thread_p, ref, oos_buffer (out.data (), out.size ()));
    }

    bool chunk_present (const OID &oid)
    {
      LOG_LSA stamp = NULL_LSA;
      const bool present = (oos_get_identity_stamp (thread_p, oid, &stamp) == NO_ERROR);
      er_clear ();
      return present;
    }

    /* Overwrites the record offset of a slot in the buffered page, without logging the change or setting the page
     * dirty, to model a corrupted page; old_offset_out receives the offset it replaced. The record type is kept, so
     * the slot still reads as occupied. */
    bool overwrite_slot_offset (const OID &oid, unsigned int offset, unsigned int &old_offset_out)
    {
      VPID vpid = { oid.pageid, oid.volid };
      PAGE_PTR page_ptr = pgbuf_fix (thread_p, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
      if (page_ptr == NULL)
	{
	  er_clear ();
	  return false;
	}
      SPAGE_SLOT *slot_p = spage_get_slot (page_ptr, oid.slotid);
      if (slot_p != NULL)
	{
	  old_offset_out = slot_p->offset_to_record;
	  slot_p->offset_to_record = offset;
	}
      pgbuf_unfix_and_init (thread_p, page_ptr);
      return slot_p != NULL;
    }

    /* Probes the head of a chain whose head slot has the given record offset, with the occupancy probe and with the
     * reclaimer, then repairs the slot: both report a corrupted chain, and nothing was deleted. */
    void expect_unreadable_head_is_a_corrupted_chain (unsigned int bad_offset)
    {
      const std::string payload = "an unreadable head chunk";
      oos_chain_ref ref;
      insert_chain (payload, ref);
      ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

      unsigned int saved_offset = 0;
      ASSERT_TRUE (overwrite_slot_offset (ref.head_oid, bad_offset, saved_offset));
      er_clear ();
      bool exists = true;
      const int exists_error = oos_chunk_exists (thread_p, ref.head_oid, &exists);
      er_clear ();
      oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
      const int delete_error = oos_delete (thread_p, oos_vfid, ref, NULL, &outcome);
      er_clear ();
      unsigned int corrupted_offset = 0;
      ASSERT_TRUE (overwrite_slot_offset (ref.head_oid, saved_offset, corrupted_offset));
      EXPECT_EQ (corrupted_offset, bad_offset);

      EXPECT_EQ (exists_error, ER_HEAP_OOS_CORRUPTED_RECORD);
      EXPECT_EQ (delete_error, ER_HEAP_OOS_CORRUPTED_RECORD);
      EXPECT_EQ (outcome, OOS_DELETE_OUTCOME_UNKNOWN);

      /* Nothing was deleted: the chain reads back once the page is repaired. */
      std::string out;
      ASSERT_EQ (read_chain (ref, payload.size () + 1, out), NO_ERROR);
      EXPECT_STREQ (out.c_str (), payload.c_str ());
      ASSERT_EQ (oos_delete (thread_p, oos_vfid, ref, NULL, NULL), NO_ERROR);
    }
};

TEST_F (OosCorruptedSlot, OccupiedSlotWithAnOffsetInsideThePageHeaderIsACorruptedChain)
{
  expect_unreadable_head_is_a_corrupted_chain (1);
}

TEST_F (OosCorruptedSlot, OccupiedSlotWithTheEmptyRecordOffsetIsACorruptedChain)
{
  /* Only a deleted slot has the empty record offset (SPAGE_EMPTY_OFFSET, 0). A slot that is not deleted but has it is
   * occupied on a corrupted page: it is reported, not asserted and not taken for an empty slot. */
  expect_unreadable_head_is_a_corrupted_chain (0);
}

/* The committed reclaim of a chain whose head slot is occupied but unreadable, as restart recovery reruns it after
 * a crash: it reports and leaves the chain and reclaims the other chains, on the first run and on the rerun alike. */
TEST_F (OosCorruptedSlot, CommittedReclaimLeavesAnUnreadableChainAndReclaimsTheOthers)
{
  const std::string bad_payload = "a chain on a corrupted slot";
  const std::string good_payload = "a chain on a sound slot";
  const OID owner = OID_INITIALIZER;
  oos_test_set_reclaim_fail_stop_hook (record_fail_stop);

  for (unsigned int bad_offset :
       {
	       0U, 1U
       })
    {
      oos_chain_ref bad, good;
      insert_chain (bad_payload, bad);
      insert_chain (good_payload, good);
      ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);

      unsigned int saved_offset = 0;
      ASSERT_TRUE (overwrite_slot_offset (bad.head_oid, bad_offset, saved_offset));
      for (int run = 0; run < 2; run++)
	{
	  /* The second run is the rerun that restart recovery performs: it reads the same intent from the log. */
	  const long log_offset = error_log_size ();
	  ASSERT_GE (log_offset, 0);
	  log_sysop_start (thread_p);
	  ASSERT_EQ (oos_log_reclaim_intent (thread_p, oos_vfid, owner, 0, "unit test", {bad, good}), NO_ERROR);
	  log_sysop_commit (thread_p);

	  EXPECT_EQ (g_fail_stops, 0) << "offset " << bad_offset << ", run " << run
				      << ": a corrupted chain must not stop the server (error " << g_fail_stop_error << ")";
	  EXPECT_EQ (er_errid (), NO_ERROR) << "offset " << bad_offset << ", run " << run;
	  EXPECT_TRUE (error_log_contains_since (log_offset, "skipped a malformed chain"))
	      << "offset " << bad_offset << ", run " << run << ": the skipped chain must be reported";
	  EXPECT_FALSE (chunk_present (good.head_oid)) << "offset " << bad_offset << ", run " << run;
	}
      unsigned int corrupted_offset = 0;
      ASSERT_TRUE (overwrite_slot_offset (bad.head_oid, saved_offset, corrupted_offset));
      EXPECT_EQ (corrupted_offset, bad_offset);

      /* The skipped chain was left in place: it reads back once the page is repaired. */
      std::string out;
      ASSERT_EQ (read_chain (bad, bad_payload.size () + 1, out), NO_ERROR);
      EXPECT_STREQ (out.c_str (), bad_payload.c_str ());
      ASSERT_EQ (oos_delete (thread_p, oos_vfid, bad, NULL, NULL), NO_ERROR);
      ASSERT_EQ (xtran_server_commit (thread_p, false), TRAN_UNACTIVE_COMMITTED);
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerEnv ("ooscorruptdb", "./test_oos_corrupted_slot_log"));
  ::testing::GTEST_FLAG (break_on_failure) = true;

  oos_log::oos_log_set_level (oos_log::OosLogLevel::INFO);
  test_oos_log_set_level (test_oos_log::TestOosLogLevel::INFO);
  return RUN_ALL_TESTS ();
}
