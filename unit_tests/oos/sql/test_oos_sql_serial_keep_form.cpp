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
 * test_oos_sql_serial_keep_form.cpp - the two keep-form branches of a _db_serial row write (CBRD-28273)
 *
 * heap_attrinfo_transform_to_disk_keep_form () keeps the storage form of the row it replaces. Two of its callers
 * have branches that test_oos_sql_serial and test_oos_sql_serial_rollback never reach, because those tests start
 * from a serial whose comment is inline:
 *
 *   OOS stub reuse : NEXT VALUE (serial_update_serial_object) rewrites a row whose comment is already in OOS, and
 *                    heap_attrinfo_keep_column_form () copies its 24-byte stub into the plan's reused_stub.
 *   DDL merge      : a DDL writes back a row it read before a NEXT VALUE moved current_val in place, and
 *                    serial_row_write_keep_value () builds the row with current_val and started from the page.
 *
 * A build with CBRD-28073 never writes an OOS _db_serial row through SQL, so the stub tests first lay the row out
 * again on the server through locator_attribute_info_force (), which demotes the comment as an earlier OOS build's
 * NEXT VALUE did. The DDL merge test issues the NEXT VALUE on the server between the ALTER SERIAL, which leaves its
 * row in the workspace, and the commit that flushes it, so the branch runs without a second session.
 *
 * The tests run in SA mode only. There NEXT VALUE always holds the serial's X_LOCK, so the SERVER_MODE branches of
 * serial_update_serial_object () (own system operation, flush mark, replication) are not reached, and the DDL merge
 * tests model a NEXT VALUE of the DDL's own transaction, not a second session that races it.
 *
 * A comment is at most 1024 bytes, so the row reaches OOS only on small pages; this binary shares oosserialdb,
 * created with 4K pages.
 */

#include "test_oos_sql_heap_fixture.hpp"

#include "btree.h"
#include "heap_oos.hpp"
#include "locator_sr.h"
#include "network_interface_cl.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "schema_system_catalog_constants.h"
#include "server_interface.h"

#include <array>
#include <climits>
#include <cstring>
#include <random>
#include <string>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace
{
  const char *SERIAL_DB_NAME = "oosserialdb";

  const char *const SERIAL_NAMES[] = { "s_keep_stub", "s_keep_cached", "s_merge_inline", "s_merge_oos", "s_merge_first" };

  /* CUBRID compresses long strings, so a repetitive comment would stay inline. */
  std::string
  incompressible_comment (size_t length)
  {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    std::mt19937 gen (28273);
    std::uniform_int_distribution<size_t> pick (0, sizeof (alphabet) - 2);
    std::string comment;

    for (size_t i = 0; i < length; i++)
      {
	comment.push_back (alphabet[pick (gen)]);
      }
    return comment;
  }

  int
  serial_oos_record_count ()
  {
    DB_QUERY_RESULT *result = nullptr;
    int num_recs = -1;

    if (show_heap_oos_query ("SHOW HEAP OOS OF _db_serial", &result) != NO_ERROR)
      {
	return -1;
      }
    if (get_int_column (result, COL_OOS_NUM_RECS, &num_recs) != NO_ERROR)
      {
	num_recs = -1;
      }
    db_query_end (result);
    return num_recs;
  }

  struct serial_class
  {
    OID class_oid;
    HFID hfid;
    ATTR_ID name_id;
    ATTR_ID comment_id;
    ATTR_ID current_val_id;
    ATTR_ID started_id;
    ATTR_ID increment_val_id;
  };

  void
  find_serial_class (serial_class &out)
  {
    DB_OBJECT *cls = db_find_class (CT_SERIAL_NAME);
    ASSERT_NE (cls, nullptr);
    out.class_oid = *db_identifier (cls);
    ASSERT_EQ (heap_get_class_hfid (thread_get_thread_entry_info (), &out.class_oid, &out.hfid, nullptr), NO_ERROR);

    const struct
    {
      const char *name;
      ATTR_ID *id;
    } attrs[] =
    {
      { SERIAL_ATTR_NAME, &out.name_id },
      { SERIAL_ATTR_COMMENT, &out.comment_id },
      { SERIAL_ATTR_CURRENT_VAL, &out.current_val_id },
      { SERIAL_ATTR_STARTED, &out.started_id },
      { SERIAL_ATTR_INCREMENT_VAL, &out.increment_val_id },
    };
    for (const auto &attr : attrs)
      {
	DB_ATTRIBUTE *found = db_get_attribute (cls, attr.name);
	ASSERT_NE (found, nullptr) << attr.name;
	*attr.id = db_attribute_id (found);
      }
  }

  int
  value_as_int (const DB_VALUE *value)
  {
    DB_VALUE coerced;
    int result = INT_MIN;

    db_make_null (&coerced);
    if (value != nullptr && !DB_IS_NULL (value) && db_value_coerce (value, &coerced, &tp_Integer_domain) == NO_ERROR)
      {
	result = db_get_int (&coerced);
      }
    pr_clear_value (&coerced);
    return result;
  }

  /* the _db_serial row as it is on its heap page, read on the server without resolving its OOS stubs */
  struct serial_row
  {
    bool found = false;
    OID oid = OID_INITIALIZER;
    int repid = -1;
    bool has_oos = false;		/* the record's HAS_OOS flag */
    bool comment_is_oos = false;	/* the IS_OOS bit of comment's variable offset table entry */
    bool stub_parsed = false;	/* heap_oos_parse_inline_ref () accepted the stub */
    std::array<char, OR_OOS_INLINE_SIZE> stub {};
    bool readable = false;	/* every value, comment included, was read back */
    std::string comment;
    int current_val = INT_MIN;
    int started = INT_MIN;
    int increment_val = INT_MIN;
  };

  void
  read_serial_row (const char *name, serial_row &out)
  {
    THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
    serial_class cls;
    ASSERT_NO_FATAL_FAILURE (find_serial_class (cls));

    HEAP_CACHE_ATTRINFO info;
    ASSERT_EQ (heap_attrinfo_start (thread_p, &cls.class_oid, -1, nullptr, &info), NO_ERROR);
    HEAP_SCANCACHE scan;
    if (heap_scancache_start (thread_p, &scan, &cls.hfid, &cls.class_oid, true, nullptr) != NO_ERROR)
      {
	heap_attrinfo_end (thread_p, &info);
	FAIL () << "heap_scancache_start on _db_serial";
      }
    struct scan_end
    {
      THREAD_ENTRY *thread_p;
      HEAP_SCANCACHE *scan;
      HEAP_CACHE_ATTRINFO *info;
      ~scan_end ()
      {
	heap_scancache_end (thread_p, scan);
	heap_attrinfo_end (thread_p, info);
      }
    } end { thread_p, &scan, &info };

    std::vector<char> bytes (IO_MAX_PAGE_SIZE);
    OID oid = OID_INITIALIZER;
    out = serial_row ();
    for (;;)
      {
	RECDES record = { static_cast<int> (bytes.size ()), 0, REC_HOME, bytes.data () };
	const SCAN_CODE scan_code = heap_next (thread_p, &cls.hfid, &cls.class_oid, &oid, &record, &scan, COPY,
					       HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	if (scan_code == S_END)
	  {
	    return;
	  }
	ASSERT_EQ (scan_code, S_SUCCESS);

	/* read only the name, which is short and inline, so a row that is not the one asked for resolves no OOS value */
	HEAP_CACHE_ATTRINFO name_info;
	ATTR_ID name_id = cls.name_id;
	ASSERT_EQ (heap_attrinfo_start (thread_p, &cls.class_oid, 1, &name_id, &name_info), NO_ERROR);
	bool match = false;
	if (heap_attrinfo_read_dbvalues (thread_p, &oid, &record, &name_info) == NO_ERROR)
	  {
	    DB_VALUE *value = heap_attrinfo_access (cls.name_id, &name_info);
	    match = value != nullptr && !DB_IS_NULL (value) && strcmp (db_get_string (value), name) == 0;
	  }
	heap_attrinfo_end (thread_p, &name_info);
	if (!match)
	  {
	    continue;
	  }

	ASSERT_EQ (record.type, REC_HOME);
	out.found = true;
	out.oid = oid;
	out.repid = or_rep_id (&record);
	out.has_oos = heap_recdes_contains_oos (&record);

	HEAP_ATTRVALUE *comment_value = heap_attrvalue_locate (cls.comment_id, &info);
	ASSERT_NE (comment_value, nullptr);
	const int location = comment_value->last_attrepr->location;
	int entry = 0, next_entry = 0;
	ASSERT_EQ (heap_recdes_get_var_offset_pair (&record, location, &entry, &next_entry), NO_ERROR);
	out.comment_is_oos = OR_GET_VAR_OFFSET (entry) != OR_GET_VAR_OFFSET (next_entry) && OR_IS_OOS (entry);
	if (out.comment_is_oos)
	  {
	    oos_chain_ref ref;
	    DB_BIGINT full_length = 0;
	    out.stub_parsed = heap_oos_parse_inline_ref (&record, location, &ref, &full_length) == NO_ERROR;
	    char *stub = nullptr;
	    ASSERT_EQ (heap_recdes_get_oos_inline_stub (&record, location, &stub), NO_ERROR);
	    memcpy (out.stub.data (), stub, OR_OOS_INLINE_SIZE);
	  }

	/* reads comment through its OOS chain when the row holds a stub */
	if (heap_attrinfo_read_dbvalues (thread_p, &oid, &record, &info) != NO_ERROR)
	  {
	    er_clear ();
	    return;
	  }
	DB_VALUE *comment = heap_attrinfo_access (cls.comment_id, &info);
	if (comment != nullptr && !DB_IS_NULL (comment))
	  {
	    out.comment.assign (db_get_string (comment), db_get_string_size (comment));
	  }
	out.current_val = value_as_int (heap_attrinfo_access (cls.current_val_id, &info));
	out.started = value_as_int (heap_attrinfo_access (cls.started_id, &info));
	out.increment_val = value_as_int (heap_attrinfo_access (cls.increment_val_id, &info));
	out.readable = true;
	return;
      }
  }

  /*
   * Write the row again on the server from its values, through the default layout, as an OOS build before
   * CBRD-28073 wrote it on every NEXT VALUE: the comment, the largest variable column, moves to a new OOS chain.
   * This is an ordinary logged update, so the commit makes the OOS row durable.
   */
  void
  lay_out_comment_in_oos (const char *name)
  {
    THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
    serial_class cls;
    ASSERT_NO_FATAL_FAILURE (find_serial_class (cls));
    serial_row row;
    ASSERT_NO_FATAL_FAILURE (read_serial_row (name, row));
    ASSERT_TRUE (row.found && row.readable);
    ASSERT_FALSE (row.has_oos) << "the row is already in OOS";

    HEAP_SCANCACHE scan;
    ASSERT_EQ (heap_scancache_start_modify (thread_p, &scan, &cls.hfid, &cls.class_oid, SINGLE_ROW_UPDATE, nullptr),
	       NO_ERROR);
    HEAP_CACHE_ATTRINFO info;
    if (heap_attrinfo_start (thread_p, &cls.class_oid, -1, nullptr, &info) != NO_ERROR)
      {
	heap_scancache_end_modify (thread_p, &scan);
	FAIL () << "heap_attrinfo_start on _db_serial";
      }

    std::vector<char> bytes (IO_MAX_PAGE_SIZE);
    RECDES record = { static_cast<int> (bytes.size ()), 0, REC_HOME, bytes.data () };
    int error = NO_ERROR;
    if (heap_get_visible_version (thread_p, &row.oid, &cls.class_oid, &record, &scan, COPY, NULL_CHN,
				  HEAP_RECDES_DONT_CONSUME_RAW_BYTES) != S_SUCCESS)
      {
	error = ER_FAILED;
      }
    if (error == NO_ERROR)
      {
	error = heap_attrinfo_read_dbvalues (thread_p, &row.oid, &record, &info);
      }
    DB_VALUE comment;
    db_make_string (&comment, row.comment.c_str ());
    if (error == NO_ERROR)
      {
	error = heap_attrinfo_set (&row.oid, cls.comment_id, &comment, &info);
      }
    int force_count = 0;
    if (error == NO_ERROR)
      {
	error = locator_attribute_info_force (thread_p, &cls.hfid, &row.oid, &info, nullptr, 0, LC_FLUSH_UPDATE,
					      SINGLE_ROW_UPDATE, &scan, &force_count, true, REPL_INFO_TYPE_RBR_NORMAL,
					      DB_NOT_PARTITIONED_CLASS, nullptr, nullptr, nullptr, UPDATE_INPLACE_NONE,
					      nullptr, LOCATOR_LOCK_AT_SELECT);
      }
    heap_attrinfo_end (thread_p, &info);
    heap_scancache_end_modify (thread_p, &scan);
    ASSERT_EQ (error, NO_ERROR) << er_msg ();
    ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  }

  void
  create_serial (const char *name, const char *options, const std::string &comment)
  {
    std::string sql = std::string ("CREATE SERIAL ") + name + " " + options + " COMMENT '" + comment + "'";
    ASSERT_GE (exec_sql (sql.c_str ()), 0) << db_error_string (1);
    ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  }

  int
  next_value (const char *name)
  {
    std::string sql = std::string ("SELECT CAST (") + name + ".NEXT_VALUE AS INT)";
    int value = INT_MIN;
    EXPECT_EQ (fetch_single_int (sql.c_str (), &value), NO_ERROR) << db_error_string (1);
    return value;
  }

  void
  restart_database ()
  {
    ASSERT_EQ (db_shutdown (), NO_ERROR);
    db_set_client_type (DB_CLIENT_TYPE_MAX);
    ASSERT_EQ (db_login ("dba", NULL), NO_ERROR);
    ASSERT_EQ (db_restart ("unit_test", TRUE, SERIAL_DB_NAME), NO_ERROR);
  }

  /* the row from lay_out_comment_in_oos (), as a row an earlier OOS build wrote */
  void
  expect_oos_row (const char *name, const std::string &comment, serial_row &row)
  {
    serial_class cls;
    ASSERT_NO_FATAL_FAILURE (find_serial_class (cls));
    ASSERT_NO_FATAL_FAILURE (read_serial_row (name, row));
    ASSERT_TRUE (row.found);
    ASSERT_EQ (row.repid, heap_get_class_repr_id (thread_get_thread_entry_info (), &cls.class_oid));
    ASSERT_TRUE (row.has_oos) << "the comment was not moved to OOS; the test would not reach the stub branch";
    ASSERT_TRUE (row.comment_is_oos);
    ASSERT_TRUE (row.stub_parsed);
    ASSERT_TRUE (row.readable);
    ASSERT_EQ (row.comment, comment);
  }

  /* the write kept the stub byte for byte, wrote no chain, and the comment still reads through the stub */
  void
  expect_same_stub (const char *name, const std::string &comment, const serial_row &before, int oos_records,
		    int current_val, const char *step)
  {
    serial_row row;
    ASSERT_NO_FATAL_FAILURE (read_serial_row (name, row));
    ASSERT_TRUE (row.found) << step;
    EXPECT_TRUE (row.has_oos) << step;
    EXPECT_TRUE (row.comment_is_oos) << step;
    EXPECT_TRUE (row.stub_parsed) << step << ": the row holds a stub that names no OOS chain";
    EXPECT_EQ (0, memcmp (row.stub.data (), before.stub.data (), OR_OOS_INLINE_SIZE))
	<< step << ": the 24-byte stub changed; keep-form must copy it unchanged (reused_stub)";
    EXPECT_EQ (serial_oos_record_count (), oos_records) << step << ": the write inserted or lost an OOS chunk";
    ASSERT_TRUE (row.readable) << step << ": the comment cannot be read through the row's stub";
    EXPECT_EQ (row.comment, comment) << step;
    EXPECT_EQ (row.current_val, current_val) << step;
  }
}

class OosSqlSerialKeepForm : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      drop_serials ();
      oos_records_at_start = serial_oos_record_count ();
      ASSERT_GE (oos_records_at_start, 0);
    }

    void TearDown () override
    {
      db_abort_transaction ();
      drop_serials ();
      /* oosserialdb is shared with the other serial binaries, which count the OOS records of _db_serial */
      EXPECT_EQ (serial_oos_record_count (), oos_records_at_start) << "DROP SERIAL left an OOS chain behind";
    }

    int oos_records_at_start = -1;

  private:
    static void drop_serials ()
    {
      for (const char *name : SERIAL_NAMES)
	{
	  std::string sql = std::string ("DROP SERIAL IF EXISTS ") + name;
	  exec_sql (sql.c_str ());
	}
      db_commit_transaction ();
    }
};

/*
 * NEXT VALUE on a row whose comment is in OOS: committed, rolled back, and after a restart. Each write goes through
 * heap_attrinfo_keep_column_form (), which must hand the writer the stub it found; a writer that gets a zeroed
 * reused_stub writes a stub with a null OID, and the comment can no longer be read.
 */
TEST_F (OosSqlSerialKeepForm, NextValueKeepsTheStubOfAnOosComment)
{
  const char *name = "s_keep_stub";
  const std::string comment = incompressible_comment (1000);
  ASSERT_NO_FATAL_FAILURE (create_serial (name, "NOCACHE", comment));
  ASSERT_EQ (next_value (name), 1);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);

  ASSERT_NO_FATAL_FAILURE (lay_out_comment_in_oos (name));
  serial_row oos_row;
  ASSERT_NO_FATAL_FAILURE (expect_oos_row (name, comment, oos_row));
  const int oos_records = serial_oos_record_count ();
  ASSERT_EQ (oos_records, oos_records_at_start + 1);

  for (int i = 2; i <= 4; i++)
    {
      ASSERT_EQ (next_value (name), i);
      ASSERT_EQ (db_commit_transaction (), NO_ERROR);
    }
  ASSERT_NO_FATAL_FAILURE (expect_same_stub (name, comment, oos_row, oos_records, 4, "committed NEXT VALUE"));

  for (int i = 5; i <= 7; i++)
    {
      ASSERT_EQ (next_value (name), i);
    }
  ASSERT_EQ (db_abort_transaction (), NO_ERROR);
  /* the row is logged redo-only, so a rollback keeps the values issued */
  ASSERT_NO_FATAL_FAILURE (expect_same_stub (name, comment, oos_row, oos_records, 7, "rolled-back NEXT VALUE"));

  ASSERT_NO_FATAL_FAILURE (restart_database ());
  ASSERT_NO_FATAL_FAILURE (expect_same_stub (name, comment, oos_row, oos_records, 7, "after a restart"));
  ASSERT_EQ (next_value (name), 8);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  ASSERT_NO_FATAL_FAILURE (expect_same_stub (name, comment, oos_row, oos_records, 8, "NEXT VALUE after a restart"));
}

/*
 * A cached serial writes its row when NEXT VALUE takes a new block, and writes the unused tail back at shutdown
 * (serial_update_serial_object () with a prior value). Both writes keep the stub.
 */
TEST_F (OosSqlSerialKeepForm, CachedBlockWritesKeepTheStubOfAnOosComment)
{
  const char *name = "s_keep_cached";
  const std::string comment = incompressible_comment (1000);
  ASSERT_NO_FATAL_FAILURE (create_serial (name, "CACHE 3", comment));

  ASSERT_NO_FATAL_FAILURE (lay_out_comment_in_oos (name));
  serial_row oos_row;
  ASSERT_NO_FATAL_FAILURE (expect_oos_row (name, comment, oos_row));
  const int oos_records = serial_oos_record_count ();
  ASSERT_EQ (oos_records, oos_records_at_start + 1);

  ASSERT_EQ (next_value (name), 1);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  ASSERT_NO_FATAL_FAILURE (expect_same_stub (name, comment, oos_row, oos_records, 3, "first cache block"));

  for (int i = 2; i <= 4; i++)
    {
      ASSERT_EQ (next_value (name), i);
      ASSERT_EQ (db_commit_transaction (), NO_ERROR);
    }
  ASSERT_NO_FATAL_FAILURE (expect_same_stub (name, comment, oos_row, oos_records, 6, "second cache block"));

  ASSERT_NO_FATAL_FAILURE (restart_database ());
  ASSERT_NO_FATAL_FAILURE (expect_same_stub (name, comment, oos_row, oos_records, 4, "write-back at shutdown"));
  ASSERT_EQ (next_value (name), 5);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
}

namespace
{
  /*
   * ALTER SERIAL ... INCREMENT BY 10 reads the row into the workspace and, below REPEATABLE READ, leaves it there
   * until the commit flushes it. A NEXT VALUE issued on the server in between advances current_val on the page, so
   * the ALTER's row carries the current_val before it: serial_row_write_keep_value () must take current_val from the
   * page and write the merged row in the ALTER's storage form, which is inline.
   */
  void
  alter_over_a_concurrent_next_value (const char *name, const std::string &comment, int oos_records_expected)
  {
    serial_row before;
    ASSERT_NO_FATAL_FAILURE (read_serial_row (name, before));
    ASSERT_TRUE (before.found && before.readable);
    ASSERT_EQ (before.current_val, 1);
    ASSERT_EQ (before.started, 1);

    ASSERT_GE (exec_sql ((std::string ("ALTER SERIAL ") + name + " INCREMENT BY 10").c_str ()), 0)
	<< db_error_string (1);
    serial_row unflushed;
    ASSERT_NO_FATAL_FAILURE (read_serial_row (name, unflushed));
    ASSERT_EQ (unflushed.increment_val, 1) << "the ALTER was written at once; the test would not reach the merge";

    /* issued on the server, without the query that would first flush the workspace */
    OID oid = before.oid;
    DB_VALUE issued;
    db_make_null (&issued);
    ASSERT_EQ (serial_get_next_value (&issued, &oid, 0, 1, GENERATE_SERIAL), NO_ERROR) << er_msg ();
    EXPECT_EQ (value_as_int (&issued), 2);
    pr_clear_value (&issued);
    serial_row issued_row;
    ASSERT_NO_FATAL_FAILURE (read_serial_row (name, issued_row));
    ASSERT_EQ (issued_row.current_val, 2);

    ASSERT_EQ (db_commit_transaction (), NO_ERROR) << er_msg ();

    serial_row merged;
    ASSERT_NO_FATAL_FAILURE (read_serial_row (name, merged));
    ASSERT_TRUE (merged.found);
    ASSERT_TRUE (merged.readable);
    /* without the merge the ALTER's current_val, 1, would replace the 2 issued and 2 would be issued again */
    EXPECT_EQ (merged.current_val, 2) << "the merge branch did not keep current_val from the page";
    EXPECT_EQ (merged.started, 1);
    EXPECT_EQ (merged.increment_val, 10) << "the ALTER was lost";
    EXPECT_FALSE (merged.has_oos) << "the merged row was laid out again and its comment moved to OOS";
    EXPECT_FALSE (merged.comment_is_oos);
    EXPECT_EQ (merged.comment, comment);
    EXPECT_EQ (serial_oos_record_count (), oos_records_expected);

    EXPECT_EQ (next_value (name), 12) << "a value issued before the ALTER was issued again";
    ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  }
}

/* The merged row of a serial whose comment is inline stays inline: no OOS chain is written for it. */
TEST_F (OosSqlSerialKeepForm, AlterOverAConcurrentNextValueKeepsThePageValueInline)
{
  const char *name = "s_merge_inline";
  const std::string comment = incompressible_comment (1000);
  ASSERT_NO_FATAL_FAILURE (create_serial (name, "NOCACHE", comment));
  ASSERT_EQ (next_value (name), 1);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  ASSERT_EQ (serial_oos_record_count (), oos_records_at_start);

  ASSERT_NO_FATAL_FAILURE (alter_over_a_concurrent_next_value (name, comment, oos_records_at_start));
}

/*
 * The ALTER of a row whose comment is in OOS: the client reads the row with the comment resolved, so the merged row
 * is inline. The commit reclaims the replaced chain and writes no new one.
 */
TEST_F (OosSqlSerialKeepForm, AlterOverAConcurrentNextValueWritesAnOosRowInline)
{
  const char *name = "s_merge_oos";
  const std::string comment = incompressible_comment (1000);
  ASSERT_NO_FATAL_FAILURE (create_serial (name, "NOCACHE", comment));
  ASSERT_EQ (next_value (name), 1);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  ASSERT_NO_FATAL_FAILURE (lay_out_comment_in_oos (name));
  serial_row oos_row;
  ASSERT_NO_FATAL_FAILURE (expect_oos_row (name, comment, oos_row));
  ASSERT_EQ (serial_oos_record_count (), oos_records_at_start + 1);

  ASSERT_NO_FATAL_FAILURE (alter_over_a_concurrent_next_value (name, comment, oos_records_at_start));
}

/*
 * The first NEXT VALUE of a serial leaves current_val as it is and sets started from 0 to 1. An ALTER that read the
 * row before it carries started 0, so the merge must take started from the page too: a row written back with
 * started 0 would issue current_val, 1, again.
 */
TEST_F (OosSqlSerialKeepForm, AlterOverTheFirstNextValueKeepsStartedFromThePage)
{
  const char *name = "s_merge_first";
  const std::string comment = incompressible_comment (1000);
  ASSERT_NO_FATAL_FAILURE (create_serial (name, "NOCACHE", comment));

  serial_row before;
  ASSERT_NO_FATAL_FAILURE (read_serial_row (name, before));
  ASSERT_TRUE (before.found && before.readable);
  ASSERT_EQ (before.current_val, 1);
  ASSERT_EQ (before.started, 0);

  ASSERT_GE (exec_sql ((std::string ("ALTER SERIAL ") + name + " INCREMENT BY 10").c_str ()), 0)
      << db_error_string (1);
  serial_row unflushed;
  ASSERT_NO_FATAL_FAILURE (read_serial_row (name, unflushed));
  ASSERT_EQ (unflushed.increment_val, 1) << "the ALTER was written at once; the test would not reach the merge";

  /* issued on the server, without the query that would first flush the workspace */
  OID oid = before.oid;
  DB_VALUE issued;
  db_make_null (&issued);
  ASSERT_EQ (serial_get_next_value (&issued, &oid, 0, 1, GENERATE_SERIAL), NO_ERROR) << er_msg ();
  EXPECT_EQ (value_as_int (&issued), 1);
  pr_clear_value (&issued);
  serial_row issued_row;
  ASSERT_NO_FATAL_FAILURE (read_serial_row (name, issued_row));
  ASSERT_EQ (issued_row.current_val, 1);
  ASSERT_EQ (issued_row.started, 1);

  ASSERT_EQ (db_commit_transaction (), NO_ERROR) << er_msg ();

  serial_row merged;
  ASSERT_NO_FATAL_FAILURE (read_serial_row (name, merged));
  ASSERT_TRUE (merged.found);
  ASSERT_TRUE (merged.readable);
  EXPECT_EQ (merged.current_val, 1);
  EXPECT_EQ (merged.started, 1) << "the merge branch did not keep started from the page";
  EXPECT_EQ (merged.increment_val, 10) << "the ALTER was lost";
  EXPECT_FALSE (merged.has_oos);
  EXPECT_EQ (merged.comment, comment);
  EXPECT_EQ (serial_oos_record_count (), oos_records_at_start);

  EXPECT_EQ (next_value (name), 11) << "the value issued before the ALTER was issued again";
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  /* SHOW HEAP OOS OF _db_serial needs DBA */
  db_login ("dba", NULL);
  ::testing::AddGlobalTestEnvironment (new SqlServerEnv (SERIAL_DB_NAME));
  return RUN_ALL_TESTS ();
}
