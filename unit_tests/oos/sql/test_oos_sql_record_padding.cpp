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
 * test_oos_sql_record_padding.cpp - a heap record does not depend on what its buffer held before (CBRD-29211)
 *
 * heap_attrinfo_transform_to_disk () builds a record in a buffer that nobody clears. The columns do not cover all of
 * it: the variable offset table and the fixed columns are padded to 4 bytes, and the bound bits fill whole words.
 * A serial row write logs the bytes that differ from the stored row, so leftover bytes there were logged as changes.
 *
 * Each test builds the same record in a buffer filled with 0xA5 and in one filled with 0x5A. The patterns differ in
 * every bit, so a bit that the transform does not write differs between the two records.
 */

#include "test_oos_sql_common.hpp"

#include "object_representation.h"
#include "record_descriptor.hpp"
#include "schema_system_catalog_constants.h"

#include <cstring>
#include <string>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace
{
  using record_bytes = std::vector<char>;

  const char FILL_A = static_cast<char> (0xA5);
  const char FILL_B = static_cast<char> (0x5A);

  /* the offsets at which two records of the same length differ */
  std::vector<size_t>
  different_offsets (const record_bytes &a, const record_bytes &b)
  {
    std::vector<size_t> offsets;
    for (size_t i = 0; i < a.size () && i < b.size (); i++)
      {
	if (a[i] != b[i])
	  {
	    offsets.push_back (i);
	  }
      }
    return offsets;
  }

  /* build the record of info's values in a buffer filled with fill; old_row is the row it replaces, or NULL */
  void
  build_record (HEAP_CACHE_ATTRINFO &info, RECDES *old_row, char fill, record_bytes &out)
  {
    THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
    /* a record that does not fit at first is built again in a buffer one page larger */
    std::vector<char> buffer (2 * IO_MAX_PAGE_SIZE, fill);
    record_descriptor record;

    record.set_external_buffer (buffer.data (), buffer.size ());
    const SCAN_CODE scan = old_row == nullptr
			   ? heap_attrinfo_transform_to_disk (thread_p, &info, nullptr, &record)
			   : heap_attrinfo_transform_to_disk_keep_form (thread_p, &info, old_row, &record);
    ASSERT_EQ (scan, S_SUCCESS) << er_msg ();
    ASSERT_EQ (record.get_recdes ().data, buffer.data ()) << "the record was not built in the filled buffer";
    out.assign (record.get_data (), record.get_data () + record.get_size ());
  }

  /* the record an INSERT of (1, NULL, text, text) builds for t_record_padding */
  void
  build_table_record (const std::string &text, char fill, record_bytes &out)
  {
    THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
    DB_OBJECT *cls = db_find_class ("t_record_padding");
    ASSERT_NE (cls, nullptr);
    OID class_oid = *db_identifier (cls);
    OID inst_oid = OID_INITIALIZER;
    HEAP_CACHE_ATTRINFO info;
    DB_VALUE values[4];
    const char *const names[] = { "s", "n", "v1", "v2" };

    db_make_short (&values[0], 1);
    db_make_null (&values[1]);
    db_make_string (&values[2], text.c_str ());
    db_make_string (&values[3], text.c_str ());

    ASSERT_EQ (heap_attrinfo_start (thread_p, &class_oid, -1, nullptr, &info), NO_ERROR);
    int error = NO_ERROR;
    for (int i = 0; i < 4 && error == NO_ERROR; i++)
      {
	DB_ATTRIBUTE *attr = db_get_attribute (cls, names[i]);
	error = attr == nullptr ? ER_FAILED : heap_attrinfo_set (&inst_oid, db_attribute_id (attr), &values[i], &info);
      }
    EXPECT_EQ (error, NO_ERROR);
    if (error == NO_ERROR)
      {
	build_record (info, nullptr, fill, out);
      }
    heap_attrinfo_end (thread_p, &info);
  }

  /* copy the stored _db_serial row of a serial */
  void
  read_serial_row (const char *name, OID &class_oid, OID &oid, record_bytes &row)
  {
    THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
    DB_OBJECT *cls = db_find_class (CT_SERIAL_NAME);
    ASSERT_NE (cls, nullptr);
    class_oid = *db_identifier (cls);
    DB_ATTRIBUTE *name_attr = db_get_attribute (cls, SERIAL_ATTR_NAME);
    ASSERT_NE (name_attr, nullptr);
    ATTR_ID name_id = db_attribute_id (name_attr);
    HFID hfid;
    ASSERT_EQ (heap_get_class_hfid (thread_p, &class_oid, &hfid, nullptr), NO_ERROR);

    HEAP_SCANCACHE scan;
    ASSERT_EQ (heap_scancache_start (thread_p, &scan, &hfid, &class_oid, true, nullptr), NO_ERROR);
    std::vector<char> bytes (IO_MAX_PAGE_SIZE);
    bool found = false;
    OID_SET_NULL (&oid);
    while (!found)
      {
	RECDES record = { static_cast<int> (bytes.size ()), 0, REC_HOME, bytes.data () };
	if (heap_next (thread_p, &hfid, &class_oid, &oid, &record, &scan, COPY, HEAP_RECDES_DONT_CONSUME_RAW_BYTES)
	    != S_SUCCESS)
	  {
	    break;
	  }
	HEAP_CACHE_ATTRINFO info;
	if (heap_attrinfo_start (thread_p, &class_oid, 1, &name_id, &info) != NO_ERROR)
	  {
	    break;
	  }
	if (heap_attrinfo_read_dbvalues (thread_p, &oid, &record, &info) == NO_ERROR)
	  {
	    DB_VALUE *value = heap_attrinfo_access (name_id, &info);
	    found = value != nullptr && !DB_IS_NULL (value) && strcmp (db_get_string (value), name) == 0;
	  }
	heap_attrinfo_end (thread_p, &info);
	if (found)
	  {
	    row.assign (record.data, record.data + record.length);
	  }
      }
    heap_scancache_end (thread_p, &scan);
    ASSERT_TRUE (found) << name;
  }

  /* the record a write of the stored serial row builds when it changes no column */
  void
  build_serial_record (const OID &class_oid, const OID &oid, record_bytes stored, char fill, record_bytes &out)
  {
    THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
    RECDES row = { static_cast<int> (stored.size ()), static_cast<int> (stored.size ()), REC_HOME, stored.data () };
    HEAP_CACHE_ATTRINFO info;

    ASSERT_EQ (heap_attrinfo_start (thread_p, &class_oid, -1, nullptr, &info), NO_ERROR);
    const int error = heap_attrinfo_read_dbvalues (thread_p, &oid, &row, &info);
    EXPECT_EQ (error, NO_ERROR);
    if (error == NO_ERROR)
      {
	build_record (info, &row, fill, out);
      }
    heap_attrinfo_end (thread_p, &info);
  }

  /* a serial write that changes no column changes the CHN only, whatever its buffer held */
  void
  check_serial_row (const char *name)
  {
    /* the first write sets started; the second one replaces a row that the server wrote */
    int value = 0;
    const std::string sql = std::string ("SELECT CAST (") + name + ".NEXT_VALUE AS INT)";
    ASSERT_EQ (fetch_single_int (sql.c_str (), &value), NO_ERROR) << db_error_string (1);
    ASSERT_EQ (fetch_single_int (sql.c_str (), &value), NO_ERROR) << db_error_string (1);

    OID class_oid, oid;
    record_bytes stored, a, b;
    ASSERT_NO_FATAL_FAILURE (read_serial_row (name, class_oid, oid, stored));
    ASSERT_NO_FATAL_FAILURE (build_serial_record (class_oid, oid, stored, FILL_A, a));
    ASSERT_NO_FATAL_FAILURE (build_serial_record (class_oid, oid, stored, FILL_B, b));
    ASSERT_EQ (a.size (), stored.size ());
    ASSERT_EQ (b.size (), stored.size ());
    EXPECT_EQ (different_offsets (a, b), std::vector<size_t> ());

    for (size_t offset : different_offsets (stored, a))
      {
	EXPECT_TRUE (offset >= OR_CHN_OFFSET && offset < OR_CHN_OFFSET + OR_INT_SIZE)
	    << "a write that changes no column changed the byte at " << offset;
      }
  }
}

class OosSqlRecordPadding : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      drop_all ();
    }
    void TearDown () override
    {
      db_abort_transaction ();
      drop_all ();
    }

  private:
    static void drop_all ()
    {
      exec_sql ("DROP TABLE IF EXISTS t_record_padding");
      exec_sql ("DROP SERIAL IF EXISTS s_record_padding");
      db_commit_transaction ();
    }
};

/*
 * SMALLINT and INT take 6 bytes, so the fixed area ends in 2 bytes of padding. Two variable columns need three
 * offsets: 3 bytes with 1 byte of padding in a short record, or 6 with 2 in a longer one.
 */
TEST_F (OosSqlRecordPadding, TableRecordDoesNotDependOnTheBuffer)
{
  ASSERT_GE (exec_sql ("CREATE TABLE t_record_padding (s SMALLINT, n INT, v1 VARCHAR (1000), v2 VARCHAR (1000))"), 0)
      << db_error_string (1);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);

  /* neither text is long enough to be compressed */
  const struct
  {
    size_t text_length;
    int offset_size;
  } cases[] = { { 10, OR_BYTE_SIZE }, { 200, OR_SHORT_SIZE } };
  for (const auto &c : cases)
    {
      SCOPED_TRACE (c.text_length);
      const std::string text (c.text_length, 'x');
      record_bytes a, b;
      ASSERT_NO_FATAL_FAILURE (build_table_record (text, FILL_A, a));
      ASSERT_NO_FATAL_FAILURE (build_table_record (text, FILL_B, b));
      ASSERT_EQ (OR_GET_OFFSET_SIZE (a.data ()), c.offset_size);
      ASSERT_EQ (a.size (), b.size ());
      EXPECT_EQ (different_offsets (a, b), std::vector<size_t> ());
    }
}

/* the fixed columns fill their area, so the leftover bytes are those of the offset table and of the bound bits */
TEST_F (OosSqlRecordPadding, SerialWriteChangesOnlyTheChn)
{
  ASSERT_GE (exec_sql ("CREATE SERIAL s_record_padding NOCACHE"), 0) << db_error_string (1);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  ASSERT_NO_FATAL_FAILURE (check_serial_row ("s_record_padding"));
}

/* a long comment moves the columns behind it, not the leftover bytes */
TEST_F (OosSqlRecordPadding, CommentedSerialWriteChangesOnlyTheChn)
{
  const std::string comment (1000, 'x');
  ASSERT_GE (exec_sql (("CREATE SERIAL s_record_padding NOCACHE COMMENT '" + comment + "'").c_str ()), 0)
      << db_error_string (1);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  ASSERT_NO_FATAL_FAILURE (check_serial_row ("s_record_padding"));
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  /* reading _db_serial needs DBA */
  db_login ("dba", NULL);
  ::testing::AddGlobalTestEnvironment (new SqlServerEnv ());
  return RUN_ALL_TESTS ();
}
