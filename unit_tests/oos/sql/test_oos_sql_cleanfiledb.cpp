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
 * test_oos_sql_cleanfiledb.cpp - cleanfiledb on OOS and internal LOB files that no heap uses (CBRD-29469)
 *
 * Until CBRD-29468, the rollback of a CREATE TABLE left the OOS and internal LOB files of the table behind, and the
 * class OID could then go to a new class. The tests make such a file directly, with the class OID of a live class.
 */

#include <cstdio>
#include <cstdlib>
#include <string>

#include "test_oos_sql_common.hpp"
#include "log_manager.h"
#include "storage_common.h"
#include "xserver_interface.h"

class OosSqlCleanfiledb : public ::testing::Test
{
  protected:
    void TearDown () override
    {
      exec_sql ("DROP VIEW IF EXISTS v_clean");
      exec_sql ("DROP TABLE IF EXISTS t_clean");
      ASSERT_EQ (db_commit_transaction (), NO_ERROR);
    }

    static OID class_oid_of (const char *name)
    {
      OID class_oid = OID_INITIALIZER;
      DB_OBJECT *cls = db_find_class (name);
      if (cls != nullptr)
	{
	  class_oid = *reinterpret_cast<OID *> (db_identifier (cls));
	}
      return class_oid;
    }

    /* a file that names class_oid as its owner, but that no heap header names */
    static VFID make_unused_file (FILE_TYPE type, const HFID &hfid, const OID &class_oid)
    {
      THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
      VFID vfid = VFID_INITIALIZER;

      log_sysop_start (thread_p);
      EXPECT_EQ (oos_create_file_with_type (thread_p, type, hfid, class_oid, vfid), NO_ERROR);
      log_sysop_commit (thread_p);
      return vfid;
    }

    /* the line of the file in a file list, empty when the list does not have the file */
    static std::string list_line (const VFID &vfid, bool invalid_only)
    {
      std::string found;
      char line[1024];
      FILE *fp = std::tmpfile ();

      if (fp == nullptr)
	{
	  ADD_FAILURE () << "tmpfile failed";
	  return found;
	}
      EXPECT_EQ (xfile_tracker_dump_file_list (thread_get_thread_entry_info (), fp, invalid_only), NO_ERROR);
      std::rewind (fp);
      while (std::fgets (line, sizeof (line), fp) != nullptr)
	{
	  int volid, fileid;
	  if (std::sscanf (line, "%d|%d", &volid, &fileid) == 2 && volid == vfid.volid && fileid == vfid.fileid)
	    {
	      found = line;
	    }
	}
      std::fclose (fp);
      return found;
    }

    static int clean ()
    {
      int heap = 0, heap_ovf = 0, btree = 0, btree_ovf = 0;
      EXPECT_EQ (xfile_tracker_clean_invalid_file (thread_get_thread_entry_info (), &heap, &heap_ovf, &btree,
		 &btree_ovf), NO_ERROR);
      EXPECT_EQ (heap + btree + btree_ovf, 0);
      return heap_ovf;
    }
};

/* only the files that the heap of the live class does not use are invalid */
TEST_F (OosSqlCleanfiledb, RemovesUnusedFilesOfALiveClassOnly)
{
  ASSERT_GE (exec_sql ("CREATE TABLE t_clean (id INT, v BIT VARYING, c CLOB)"), 0);
  ASSERT_GE (exec_sql ("INSERT INTO t_clean VALUES (1, CAST (REPEAT ('A1', 30000) AS BIT VARYING),"
		       " CHAR_TO_CLOB (REPEAT ('L', 20000)))"), 0);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  clean ();

  const OID class_oid = class_oid_of ("t_clean");
  HFID hfid = HFID_INITIALIZER;
  VFID live_oos, live_lob;
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  ASSERT_EQ (heap_get_class_hfid (thread_p, &class_oid, &hfid, nullptr), NO_ERROR);
  ASSERT_TRUE (heap_oos_find_both_vfids (thread_p, &hfid, &live_oos, &live_lob));
  ASSERT_FALSE (VFID_ISNULL (&live_oos));
  ASSERT_FALSE (VFID_ISNULL (&live_lob));

  /* the HFID in the files is the one of the live heap: a new heap can get the file identifier of the old one too */
  const VFID unused_oos = make_unused_file (FILE_OOS, hfid, class_oid);
  const VFID unused_lob = make_unused_file (FILE_INTERNAL_LOB, hfid, class_oid);

  EXPECT_NE (list_line (unused_oos, true), "");
  EXPECT_NE (list_line (unused_lob, true), "");
  EXPECT_EQ (list_line (live_oos, true), "");
  EXPECT_EQ (list_line (live_lob, true), "");

  /* the full list does not name the live class as the owner of the unused files */
  EXPECT_NE (list_line (unused_oos, false).find ("*UNKNOWN-CLASS*"), std::string::npos);
  EXPECT_NE (list_line (unused_lob, false).find ("*UNKNOWN-CLASS*"), std::string::npos);
  EXPECT_NE (list_line (live_oos, false).find ("t_clean"), std::string::npos);
  EXPECT_NE (list_line (live_lob, false).find ("t_clean"), std::string::npos);

  EXPECT_EQ (clean (), 2);
  EXPECT_EQ (list_line (unused_oos, false), "");
  EXPECT_EQ (list_line (unused_lob, false), "");
  EXPECT_NE (list_line (live_oos, false), "");
  EXPECT_NE (list_line (live_lob, false), "");
  EXPECT_EQ (clean (), 0);

  int value = 0;
  ASSERT_EQ (fetch_single_int ("SELECT CAST (BIT_LENGTH (v) AS INT) FROM t_clean", &value), NO_ERROR);
  EXPECT_EQ (value, 240000);
  ASSERT_EQ (fetch_single_int ("SELECT CAST (CHAR_LENGTH (CLOB_TO_CHAR (c)) AS INT) FROM t_clean", &value), NO_ERROR);
  EXPECT_EQ (value, 20000);
}

/* a class without a heap uses no file */
TEST_F (OosSqlCleanfiledb, RemovesAFileWhoseClassOidWentToAView)
{
  ASSERT_GE (exec_sql ("CREATE VIEW v_clean AS SELECT 1 AS a FROM db_root"), 0);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  clean ();

  const HFID old_hfid = { { 1, 0 }, 1 };
  const VFID unused_oos = make_unused_file (FILE_OOS, old_hfid, class_oid_of ("v_clean"));

  EXPECT_NE (list_line (unused_oos, true), "");
  EXPECT_EQ (clean (), 1);
  EXPECT_EQ (list_line (unused_oos, false), "");
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new SqlServerEnv ());
  return RUN_ALL_TESTS ();
}
