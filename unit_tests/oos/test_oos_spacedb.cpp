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
 * spacedb accounts FILE_OOS under its own category, SPACEDB_OOS_FILE (CBRD-27350).
 *
 * - file_spacedb () counts an OOS file and its pages under OOS, not under HEAP, and the TOTAL
 *   category stays the sum of the others.
 * - or_pack_spacedb () / or_unpack_spacedb (), the client-server reply of spacedb, carry every
 *   file category, OOS included.
 */

#include "gtest/gtest.h"
#include <cstdlib>
#include <cstring>

#include "file_manager.h"
#include "object_representation.h"
#include "storage_common.h"
#include "oos_file.hpp"
#include "test_oos_common.hpp"

// bridge function to a static function in oos_file.cpp
int bridge_oos_get_max_chunk_size_within_page ();

namespace
{
  /* One spacedb snapshot of every file category. */
  struct spacedb_files_snapshot
  {
    SPACEDB_FILES files[SPACEDB_FILE_COUNT];
  };

  int
  take_spacedb (spacedb_files_snapshot &snap)
  {
    return file_spacedb (thread_p, snap.files);
  }

  /* TOTAL holds the sum of the categories before it, for each of the four counters. */
  void
  expect_total_is_sum (const spacedb_files_snapshot &snap)
  {
    SPACEDB_FILES sum{};

    for (int i = 0; i < SPACEDB_TOTAL_FILE; i++)
      {
	sum.nfile += snap.files[i].nfile;
	sum.npage_user += snap.files[i].npage_user;
	sum.npage_ftab += snap.files[i].npage_ftab;
	sum.npage_reserved += snap.files[i].npage_reserved;
      }

    EXPECT_EQ (snap.files[SPACEDB_TOTAL_FILE].nfile, sum.nfile);
    EXPECT_EQ (snap.files[SPACEDB_TOTAL_FILE].npage_user, sum.npage_user);
    EXPECT_EQ (snap.files[SPACEDB_TOTAL_FILE].npage_ftab, sum.npage_ftab);
    EXPECT_EQ (snap.files[SPACEDB_TOTAL_FILE].npage_reserved, sum.npage_reserved);
  }

  void
  expect_same_category (const SPACEDB_FILES &before, const SPACEDB_FILES &after)
  {
    EXPECT_EQ (after.nfile, before.nfile);
    EXPECT_EQ (after.npage_user, before.npage_user);
    EXPECT_EQ (after.npage_ftab, before.npage_ftab);
    EXPECT_EQ (after.npage_reserved, before.npage_reserved);
  }
}


// ===========================================================================
// TEST: OosCategorySitsBetweenHeapAndSystem
//
// The client prints the categories in enum order and the reply packs them in that order, so OOS
// takes the slot after HEAP and before SYSTEM, and TOTAL stays last.
// ===========================================================================
TEST (OosSpacedbTest, OosCategorySitsBetweenHeapAndSystem)
{
  EXPECT_EQ (SPACEDB_INDEX_FILE, 0);
  EXPECT_EQ (SPACEDB_HEAP_FILE, 1);
  EXPECT_EQ (SPACEDB_OOS_FILE, 2);
  EXPECT_EQ (SPACEDB_SYSTEM_FILE, 3);
  EXPECT_EQ (SPACEDB_TEMP_FILE, 4);
  EXPECT_EQ (SPACEDB_TOTAL_FILE, 5);
  EXPECT_EQ (SPACEDB_FILE_COUNT, 6);
}


// ===========================================================================
// TEST: PackUnpackKeepsEveryFileCategory
//
// Pack a reply whose counters are all distinct, unpack it, and compare every field. A category
// dropped or shifted by one in the wire format shows up as a mismatch.
// ===========================================================================
TEST (OosSpacedbTest, PackUnpackKeepsEveryFileCategory)
{
  SPACEDB_ALL all_in[SPACEDB_ALL_COUNT];
  SPACEDB_ONEVOL vol_in{};
  SPACEDB_FILES files_in[SPACEDB_FILE_COUNT];

  memset (all_in, 0, sizeof (all_in));
  for (int i = 0; i < SPACEDB_ALL_COUNT; i++)
    {
      all_in[i].nvols = 0;
      all_in[i].npage_used = 100 + i;
      all_in[i].npage_free = 200 + i;
    }
  /* one volume, so the per-volume part of the reply is packed as well */
  all_in[SPACEDB_TOTAL_ALL].nvols = 1;
  vol_in.volid = 0;
  vol_in.type = DB_PERMANENT_VOLTYPE;
  vol_in.purpose = DB_PERMANENT_DATA_PURPOSE;
  vol_in.npage_used = 300;
  vol_in.npage_free = 400;
  strncpy (vol_in.name, "spacedb_unit_test_vol", sizeof (vol_in.name) - 1);

  for (int i = 0; i < SPACEDB_FILE_COUNT; i++)
    {
      files_in[i].nfile = 1000 + i;
      files_in[i].npage_user = 2000 + i;
      files_in[i].npage_ftab = 3000 + i;
      files_in[i].npage_reserved = 4000 + i;
    }

  const int size = or_packed_spacedb_size (all_in, &vol_in, files_in);
  /* malloc returns memory aligned for the int stores of or_pack_int () */
  char *buf = (char *) malloc (size);
  ASSERT_NE (buf, nullptr);

  char *end = or_pack_spacedb (buf, all_in, &vol_in, files_in);
  ASSERT_EQ (end - buf, size);

  SPACEDB_ALL all_out[SPACEDB_ALL_COUNT];
  SPACEDB_ONEVOL *vols_out = NULL;
  SPACEDB_FILES files_out[SPACEDB_FILE_COUNT];
  memset (all_out, 0, sizeof (all_out));
  memset (files_out, 0, sizeof (files_out));

  end = or_unpack_spacedb (buf, all_out, &vols_out, files_out);
  ASSERT_NE (end, nullptr);
  ASSERT_EQ (end - buf, size);
  ASSERT_NE (vols_out, nullptr);

  for (int i = 0; i < SPACEDB_ALL_COUNT; i++)
    {
      EXPECT_EQ (all_out[i].nvols, all_in[i].nvols);
      EXPECT_EQ (all_out[i].npage_used, all_in[i].npage_used);
      EXPECT_EQ (all_out[i].npage_free, all_in[i].npage_free);
    }
  EXPECT_EQ (vols_out[0].npage_used, vol_in.npage_used);
  EXPECT_EQ (vols_out[0].npage_free, vol_in.npage_free);
  EXPECT_STREQ (vols_out[0].name, vol_in.name);

  for (int i = 0; i < SPACEDB_FILE_COUNT; i++)
    {
      EXPECT_EQ (files_out[i].nfile, files_in[i].nfile) << "category " << i;
      EXPECT_EQ (files_out[i].npage_user, files_in[i].npage_user) << "category " << i;
      EXPECT_EQ (files_out[i].npage_ftab, files_in[i].npage_ftab) << "category " << i;
      EXPECT_EQ (files_out[i].npage_reserved, files_in[i].npage_reserved) << "category " << i;
    }

  free (vols_out);
  free (buf);
}


// ===========================================================================
// TEST: OosFileIsCountedUnderOosNotHeap
//
// Create an OOS file and fill several pages. spacedb counts the new file and its user pages under
// OOS, leaves HEAP and INDEX as they were, and keeps TOTAL the sum of the categories.
// ===========================================================================
TEST (OosSpacedbTest, OosFileIsCountedUnderOosNotHeap)
{
  int err;
  spacedb_files_snapshot before, filled;

  err = take_spacedb (before);
  ASSERT_EQ (err, NO_ERROR);
  expect_total_is_sum (before);

  VFID oos_vfid;
  err = oos_create_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);

  /* a value of three full chunks and a bit fills at least four data pages */
  const int large_size = 3 * bridge_oos_get_max_chunk_size_within_page () + 100;
  auto large_data = test_oos_utils::make_repeated_pattern_string (large_size);

  RECDES rec_in{};
  err = test_oos_utils::from_string_into_recdes (large_data, rec_in);
  ASSERT_EQ (err, NO_ERROR);
  test_oos_utils::auto_freed_recdes_ptr defer_free (&rec_in, recdes_free_data_area);

  OID oid = OID_INITIALIZER;
  err = test_oos_utils::oos_insert_from_recdes (thread_p, oos_vfid, rec_in, oid);
  ASSERT_EQ (err, NO_ERROR);

  int oos_user_pages = 0;
  err = file_get_num_user_pages (thread_p, &oos_vfid, &oos_user_pages);
  ASSERT_EQ (err, NO_ERROR);
  ASSERT_GE (oos_user_pages, 4);

  err = take_spacedb (filled);
  ASSERT_EQ (err, NO_ERROR);

  /* the new file and its pages are under OOS */
  EXPECT_EQ (filled.files[SPACEDB_OOS_FILE].nfile, before.files[SPACEDB_OOS_FILE].nfile + 1);
  EXPECT_EQ (filled.files[SPACEDB_OOS_FILE].npage_user, before.files[SPACEDB_OOS_FILE].npage_user + oos_user_pages);
  EXPECT_GT (filled.files[SPACEDB_OOS_FILE].npage_ftab, before.files[SPACEDB_OOS_FILE].npage_ftab);

  /* and not under HEAP or INDEX */
  expect_same_category (before.files[SPACEDB_HEAP_FILE], filled.files[SPACEDB_HEAP_FILE]);
  expect_same_category (before.files[SPACEDB_INDEX_FILE], filled.files[SPACEDB_INDEX_FILE]);

  expect_total_is_sum (filled);

  /* oos_remove_file () postpones the destroy to commit, so the file stays counted until then */
  err = oos_remove_file (thread_p, oos_vfid);
  ASSERT_EQ (err, NO_ERROR);
}


int main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new ServerEnv());
  return RUN_ALL_TESTS();
}
