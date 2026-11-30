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
 * test_oos_sql_storage.cpp - STORAGE column option SQL tests (CBRD-26912, CBRD-26067)
 *
 * STORAGE PREFER_INLINE lowers a column's OOS demotion priority so the column stays
 * inline when possible. STORAGE FORCE_OUTLINE sends variable values larger than the
 * 24-byte OOS inline stub to OOS regardless of record size. STORAGE PREFER_OUTLINE is
 * equivalent to
 * STORAGE DEFAULT in this implementation. These tests assert the options' persistence:
 *   - SHOW CREATE TABLE          -> object_printer::describe_attribute emit
 *   - CREATE TABLE ... LIKE      -> classobj_copy_attribute_like flag copy
 *   - ALTER TABLE ... MODIFY     -> build_attr_change_map GAINED/LOST state machine
 *
 * FORCE_OUTLINE placement is observable through the OOS statistics of the heap: even a
 * small record with a value larger than the OOS stub creates an OOS file and value record.
 * PREFER_INLINE ordering is not observable from SQL (see test_oos_sql_boundary.cpp). The
 * unloaddb emit path (a separate utility binary) is not reachable from this in-process
 * harness and is left to a shell-level test.
 */

#include <iterator>
#include <string>
#include <vector>

#include "test_oos_sql_common.hpp"
#include "heap_oos.hpp"
#include "log_impl.h"
#include "object_representation.h"
#include "work_space.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace
{
  const char *const DIRECTIONAL_STORAGE_SETTINGS[] = { "PREFER_INLINE", "FORCE_OUTLINE", "PREFER_OUTLINE" };
  const char *const TYPE_DEFAULT_STORAGE_SETTINGS[] = { "DEFAULT", "FORCE_INLINE" };
  const char *const FIXED_TYPES[] = { "INT", "BIT(128)" };

  class scoped_oos_threshold
  {
    public:
      scoped_oos_threshold () : m_original (prm_get_bigint_value (PRM_ID_OOS_TRIGGER_THRESHOLD))
      {
      }
      ~scoped_oos_threshold ()
      {
	prm_set_bigint_value (PRM_ID_OOS_TRIGGER_THRESHOLD, m_original);
      }

    private:
      UINT64 m_original;
  };

  std::vector<std::string>
  all_storage_settings ()
  {
    std::vector<std::string> settings (std::begin (DIRECTIONAL_STORAGE_SETTINGS),
				       std::end (DIRECTIONAL_STORAGE_SETTINGS));
    settings.insert (settings.end (), std::begin (TYPE_DEFAULT_STORAGE_SETTINGS),
		     std::end (TYPE_DEFAULT_STORAGE_SETTINGS));
    return settings;
  }

  // SHOW CREATE TABLE returns one row with column 0 = table name and column 1 = the
  // CREATE TABLE statement. Read both columns directly (mirroring fetch_single_int's
  // fixed-index access) and concatenate the string values; the DDL lives in column 1.
  int
  get_create_table_ddl (const char *table_name, std::string &out_ddl)
  {
    char sql[256];
    snprintf (sql, sizeof (sql), "SHOW CREATE TABLE %s", table_name);

    DB_QUERY_RESULT *result = nullptr;
    int rc = exec_sql_with_result (sql, &result);
    if (rc < 0)
      {
	return rc;
      }
    if (result == nullptr)
      {
	return ER_FAILED;
      }

    rc = db_query_first_tuple (result);
    if (rc != DB_CURSOR_SUCCESS)
      {
	db_query_end (result);
	return ER_FAILED;
      }

    out_ddl.clear ();
    for (int c = 0; c <= 1; ++c)
      {
	DB_VALUE val;
	db_make_null (&val);
	if (db_query_get_tuple_value (result, c, &val) == NO_ERROR
	    && (db_value_type (&val) == DB_TYPE_STRING || db_value_type (&val) == DB_TYPE_CHAR)
	    && db_get_string (&val) != nullptr)
	  {
	    out_ddl += db_get_string (&val);
	    out_ddl += '\n';
	  }
	db_value_clear (&val);
      }

    db_query_end (result);
    return NO_ERROR;
  }

  bool
  ddl_has_prefer_inline (const std::string &ddl)
  {
    return ddl.find ("STORAGE PREFER_INLINE") != std::string::npos;
  }

  bool
  ddl_has_force_outline (const std::string &ddl)
  {
    return ddl.find ("STORAGE FORCE_OUTLINE") != std::string::npos;
  }

  bool
  ddl_has_force_inline (const std::string &ddl)
  {
    return ddl.find ("STORAGE FORCE_INLINE") != std::string::npos;
  }

  bool
  ddl_has_storage_clause (const std::string &ddl)
  {
    return ddl.find ("STORAGE") != std::string::npos;
  }

  std::string
  ddl_statement (const std::string &ddl)
  {
    return ddl.substr (ddl.find ('\n') + 1);
  }

  bool
  ddl_has_prefer_outline (const std::string &ddl)
  {
    return ddl.find ("STORAGE PREFER_OUTLINE") != std::string::npos;
  }

  bool
  ddl_has_storage_default (const std::string &ddl)
  {
    return ddl.find ("STORAGE DEFAULT") != std::string::npos;
  }

  int
  get_oos_stats (const char *table_name, OOS_STATS_INFO *out_stats)
  {
    DB_OBJECT *cls = db_find_class (table_name);
    if (cls == nullptr)
      {
	return er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
      }

    OID *class_oid = (OID *) db_identifier (cls);
    if (class_oid == nullptr)
      {
	return ER_FAILED;
      }

    return xoos_get_stats_by_class_oid (thread_get_thread_entry_info (), class_oid, out_stats);
  }

  std::string
  uncompressed_bit_varying (int n)
  {
    return "CAST(REPEAT('AA', " + std::to_string (n) + ") AS BIT VARYING)";
  }

  enum class storage_attribute_error
  {
    NON_NORMAL_ATTRIBUTE,
    STORAGE_NOT_ALLOWED
  };

  void
  expect_storage_attribute_error (storage_attribute_error expected_error)
  {
    const char *message = db_error_string (3);
    ASSERT_NE (message, nullptr);
    std::string error (message);
    const char *expected_message =
	    expected_error == storage_attribute_error::NON_NORMAL_ATTRIBUTE
	    ? "only normal attributes can set storage options"
	    : "STORAGE options apply only to normal attributes of a class";
    EXPECT_NE (error.find (expected_message), std::string::npos) << message;
  }
}

class OosSqlStorage : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      exec_sql ("DROP TABLE IF EXISTS t_oos_stg_like");
      exec_sql ("DROP TABLE IF EXISTS t_oos_stg_sub");
      exec_sql ("DROP TABLE IF EXISTS t_oos_stg");
      db_commit_transaction ();
    }
    void TearDown () override
    {
      exec_sql ("DROP TABLE IF EXISTS t_oos_stg_like");
      exec_sql ("DROP TABLE IF EXISTS t_oos_stg_sub");
      exec_sql ("DROP TABLE IF EXISTS t_oos_stg");
      db_commit_transaction ();
    }
};

// CREATE TABLE with STORAGE PREFER_INLINE must keep the option in SHOW CREATE TABLE.
// Covers object_printer::describe_attribute emit and the parser round-trip.
TEST_F (OosSqlStorage, CreateTablePersistsPreferInline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  hot VARCHAR(4096) STORAGE PREFER_INLINE,"
		     "  cold VARCHAR(4096))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_prefer_inline (ddl)) << "DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, CreateTablePersistsForceOutline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  payload VARCHAR(4096) STORAGE FORCE_OUTLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_outline (ddl)) << "DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "DDL was:\n" << ddl;
}

// A column without the option must NOT emit any STORAGE clause (guards against a
// spurious or always-on emit).
TEST_F (OosSqlStorage, DefaultColumnHasNoStorageClause)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT PRIMARY KEY, cold VARCHAR(4096))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "DDL was:\n" << ddl;
}

// STORAGE PREFER_OUTLINE and STORAGE DEFAULT are the current default policy, so
// both clauses must parse through the SQL path but neither persists a separate
// schema flag.
TEST_F (OosSqlStorage, ExplicitDefaultStorageClausesActAsDefault)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  cold VARCHAR(4096) STORAGE PREFER_OUTLINE,"
		     "  warm VARCHAR(4096) STORAGE DEFAULT)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_outline (ddl)) << "DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_storage_default (ddl)) << "DDL was:\n" << ddl;
}

// CREATE TABLE ... LIKE must copy the option onto the cloned column. The option can
// only appear in the clone's DDL if classobj_copy_attribute_like copied the flag.
TEST_F (OosSqlStorage, CreateTableLikeCopiesPreferInline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  hot VARCHAR(4096) STORAGE PREFER_INLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("CREATE TABLE t_oos_stg_like LIKE t_oos_stg");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg_like", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_prefer_inline (ddl)) << "cloned DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, CreateTableLikeCopiesForceOutline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  payload VARCHAR(4096) STORAGE FORCE_OUTLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("CREATE TABLE t_oos_stg_like LIKE t_oos_stg");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg_like", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_outline (ddl)) << "cloned DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "cloned DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, SharedAttributeRejectsAllStorageSettings)
{
  for (const std::string &setting : all_storage_settings ())
    {
      SCOPED_TRACE (setting);
      std::string sql = "CREATE TABLE t_oos_stg (s VARCHAR(4096) SHARED 'x' STORAGE " + setting + ")";

      int rc = exec_sql (sql.c_str ());
      EXPECT_LT (rc, 0);
      expect_storage_attribute_error (storage_attribute_error::NON_NORMAL_ATTRIBUTE);
      db_abort_transaction ();
    }
}

TEST_F (OosSqlStorage, ClassAttributeRejectsAllStorageSettings)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (a INT, CLASS ca VARCHAR(100))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  for (const std::string &setting : all_storage_settings ())
    {
      SCOPED_TRACE (setting);
      std::string sql = "CREATE TABLE t_oos_stg_like CLASS ATTRIBUTE (c VARCHAR(4096) STORAGE " + setting + ")";
      rc = exec_sql (sql.c_str ());
      EXPECT_LT (rc, 0);
      expect_storage_attribute_error (storage_attribute_error::NON_NORMAL_ATTRIBUTE);
      db_abort_transaction ();

      sql = "ALTER TABLE t_oos_stg MODIFY CLASS ATTRIBUTE ca VARCHAR(4096) STORAGE " + setting;
      rc = exec_sql (sql.c_str ());
      EXPECT_LT (rc, 0);
      expect_storage_attribute_error (storage_attribute_error::NON_NORMAL_ATTRIBUTE);
      db_abort_transaction ();
    }
}

TEST_F (OosSqlStorage, FixedTypesAcceptTypeDefaultSettingsOnAllDdlPaths)
{
  for (const char *type : FIXED_TYPES)
    {
      for (const char *setting : TYPE_DEFAULT_STORAGE_SETTINGS)
	{
	  SCOPED_TRACE (std::string (type) + " STORAGE " + setting);
	  const std::string column = std::string ("c ") + type + " STORAGE " + setting;
	  std::string ddl;

	  exec_sql ("DROP TABLE IF EXISTS t_oos_stg");
	  db_commit_transaction ();
	  ASSERT_GE (exec_sql (("CREATE TABLE t_oos_stg (" + column + ")").c_str ()), 0) << "CREATE";
	  db_commit_transaction ();
	  ASSERT_EQ (get_create_table_ddl ("t_oos_stg", ddl), NO_ERROR);
	  EXPECT_FALSE (ddl_has_storage_clause (ddl)) << "after CREATE, DDL was:\n" << ddl;

	  exec_sql ("DROP TABLE IF EXISTS t_oos_stg");
	  db_commit_transaction ();
	  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_stg (id INT)"), 0);
	  ASSERT_GE (exec_sql (("ALTER TABLE t_oos_stg ADD ATTRIBUTE " + column).c_str ()), 0) << "ADD";
	  db_commit_transaction ();
	  ASSERT_EQ (get_create_table_ddl ("t_oos_stg", ddl), NO_ERROR);
	  EXPECT_FALSE (ddl_has_storage_clause (ddl)) << "after ADD, DDL was:\n" << ddl;

	  ASSERT_GE (exec_sql (("ALTER TABLE t_oos_stg MODIFY " + column).c_str ()), 0) << "MODIFY";
	  db_commit_transaction ();
	  ASSERT_EQ (get_create_table_ddl ("t_oos_stg", ddl), NO_ERROR);
	  EXPECT_FALSE (ddl_has_storage_clause (ddl)) << "after MODIFY, DDL was:\n" << ddl;

	  ASSERT_GE (exec_sql (("ALTER TABLE t_oos_stg CHANGE c " + column).c_str ()), 0) << "CHANGE";
	  db_commit_transaction ();
	  ASSERT_EQ (get_create_table_ddl ("t_oos_stg", ddl), NO_ERROR);
	  EXPECT_FALSE (ddl_has_storage_clause (ddl)) << "after CHANGE, DDL was:\n" << ddl;
	}
    }
}

TEST_F (OosSqlStorage, FixedTypesRejectDirectionalSettingsOnAllDdlPaths)
{
  for (const char *type : FIXED_TYPES)
    {
      for (const char *setting : DIRECTIONAL_STORAGE_SETTINGS)
	{
	  SCOPED_TRACE (std::string (type) + " STORAGE " + setting);
	  const std::string column = std::string ("c ") + type + " STORAGE " + setting;

	  exec_sql ("DROP TABLE IF EXISTS t_oos_stg");
	  db_commit_transaction ();
	  EXPECT_LT (exec_sql (("CREATE TABLE t_oos_stg (" + column + ")").c_str ()), 0) << "CREATE";
	  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
	  db_abort_transaction ();

	  ASSERT_GE (exec_sql (("CREATE TABLE t_oos_stg (d " + std::string (type) + ")").c_str ()), 0);
	  db_commit_transaction ();

	  EXPECT_LT (exec_sql (("ALTER TABLE t_oos_stg ADD ATTRIBUTE " + column).c_str ()), 0) << "ADD";
	  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
	  db_abort_transaction ();

	  EXPECT_LT (exec_sql (("ALTER TABLE t_oos_stg MODIFY d " + std::string (type) + " STORAGE " + setting).c_str ()), 0)
	      << "MODIFY";
	  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
	  db_abort_transaction ();

	  EXPECT_LT (exec_sql (("ALTER TABLE t_oos_stg CHANGE d " + column).c_str ()), 0) << "CHANGE";
	  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
	  db_abort_transaction ();
	}
    }
}

TEST_F (OosSqlStorage, CreateAcceptsStorageForPhysicalVariableTypes)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  c CHAR(32) STORAGE PREFER_INLINE,"
		     "  v BIT VARYING STORAGE FORCE_OUTLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_prefer_inline (ddl)) << "DDL was:\n" << ddl;
  EXPECT_TRUE (ddl_has_force_outline (ddl)) << "DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, VclassRejectsAllStorageSettings)
{
  for (const std::string &setting : all_storage_settings ())
    {
      SCOPED_TRACE (setting);
      std::string sql = "CREATE VCLASS t_oos_stg_v (c VARCHAR(4096) STORAGE ";
      sql += setting;
      sql += ")";

      int rc = exec_sql (sql.c_str ());
      EXPECT_LT (rc, 0);
      expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
      db_abort_transaction ();
    }
}

TEST_F (OosSqlStorage, AlterRejectsDirectionalStorageSettingsForFixedTypes)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (c INT)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  for (const char *setting : DIRECTIONAL_STORAGE_SETTINGS)
    {
      SCOPED_TRACE (setting);
      std::string sql = "ALTER TABLE t_oos_stg MODIFY c INT STORAGE ";
      sql += setting;

      rc = exec_sql (sql.c_str ());
      EXPECT_LT (rc, 0);
      expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
      db_abort_transaction ();
    }

  rc = exec_sql ("ALTER TABLE t_oos_stg CHANGE c c INT STORAGE PREFER_INLINE");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
  db_abort_transaction ();
}

// ALTER ADD ATTRIBUTE runs the STORAGE eligibility check after the pre-existing template
// checks, so a duplicate attribute name must be reported instead of the STORAGE error
// (PR #7611 review). A non-duplicate fixed-type column still gets the STORAGE error.
TEST_F (OosSqlStorage, AlterAddDuplicateAttributeKeepsDuplicateErrorPrecedence)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (c INT)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg ADD ATTRIBUTE c INT STORAGE PREFER_INLINE");
  EXPECT_EQ (rc, ER_SM_NAME_RESERVED_BY_ATT);
  db_abort_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg ADD ATTRIBUTE c INT STORAGE FORCE_OUTLINE");
  EXPECT_EQ (rc, ER_SM_NAME_RESERVED_BY_ATT);
  db_abort_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg ADD ATTRIBUTE d INT STORAGE PREFER_INLINE");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
  db_abort_transaction ();
}

TEST_F (OosSqlStorage, AlterModifyClassAttributeReportsNonNormalAttributeError)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (a INT, CLASS ca VARCHAR(100))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY CLASS ATTRIBUTE ca VARCHAR(4096) STORAGE PREFER_INLINE");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::NON_NORMAL_ATTRIBUTE);
  db_abort_transaction ();
}

TEST_F (OosSqlStorage, AlterChangeClassAttributeReportsNonNormalAttributeError)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (a INT, CLASS ca VARCHAR(100))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg CHANGE CLASS ATTRIBUTE ca ca VARCHAR(4096) STORAGE PREFER_INLINE");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::NON_NORMAL_ATTRIBUTE);
  db_abort_transaction ();
}

TEST_F (OosSqlStorage, AlterChangeClassAttributePreservesConstraintValidation)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (a INT, CLASS ca INT)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg CHANGE CLASS ATTRIBUTE ca ca INT AUTO_INCREMENT");
  EXPECT_EQ (rc, ER_SM_INVALID_CONSTRAINT);
  db_abort_transaction ();
}

TEST_F (OosSqlStorage, ForceOutlineRejectsUnsupportedAttributes)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (c INT STORAGE FORCE_OUTLINE)");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
  db_abort_transaction ();

  rc = exec_sql ("CREATE TABLE t_oos_stg (c VARCHAR(4096) SHARED 'x' STORAGE FORCE_OUTLINE)");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::NON_NORMAL_ATTRIBUTE);
  db_abort_transaction ();

  rc = exec_sql ("CREATE TABLE t_oos_stg CLASS ATTRIBUTE (c VARCHAR(4096) STORAGE FORCE_OUTLINE)");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::NON_NORMAL_ATTRIBUTE);
  db_abort_transaction ();

  rc = exec_sql ("CREATE TABLE t_oos_stg (c INT)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c INT STORAGE FORCE_OUTLINE");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
  db_abort_transaction ();

  rc = exec_sql ("CREATE VCLASS t_oos_stg_v (c VARCHAR(4096) STORAGE FORCE_OUTLINE)");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
  db_abort_transaction ();
}

// ALTER TABLE ... MODIFY must add the option, and MODIFY ... STORAGE DEFAULT must drop
// it. Covers the build_attr_change_map GAINED/LOST path plus persistence.
TEST_F (OosSqlStorage, AlterModifyAddsAndDropsPreferInline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT PRIMARY KEY, c VARCHAR(4096))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_FALSE (ddl_has_prefer_inline (ddl)) << "initial DDL was:\n" << ddl;

  // GAINED: plain column -> STORAGE PREFER_INLINE
  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(4096) STORAGE PREFER_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_prefer_inline (ddl)) << "after MODIFY PREFER_INLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_prefer_inline (ddl)) << "after omitted STORAGE clause, DDL was:\n" << ddl;

  // LOST: STORAGE PREFER_INLINE -> STORAGE DEFAULT
  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE DEFAULT");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "after MODIFY DEFAULT, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_outline (ddl)) << "after MODIFY DEFAULT, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_storage_default (ddl)) << "after MODIFY DEFAULT, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(4096) STORAGE PREFER_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_TRUE (ddl_has_prefer_inline (ddl)) << "after second MODIFY PREFER_INLINE, DDL was:\n" << ddl;

  // LOST: STORAGE PREFER_INLINE -> STORAGE PREFER_OUTLINE
  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(4096) STORAGE PREFER_OUTLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "after MODIFY PREFER_OUTLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_outline (ddl)) << "after MODIFY PREFER_OUTLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_storage_default (ddl)) << "after MODIFY PREFER_OUTLINE, DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, AlterModifyPreservesAndTransitionsForceOutline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT PRIMARY KEY, c VARCHAR(4096) STORAGE FORCE_OUTLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_TRUE (ddl_has_force_outline (ddl)) << "initial DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_outline (ddl)) << "after omitted STORAGE clause, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE PREFER_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_prefer_inline (ddl)) << "after MODIFY PREFER_INLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_force_outline (ddl)) << "after MODIFY PREFER_INLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE FORCE_OUTLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_outline (ddl)) << "after MODIFY FORCE_OUTLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "after MODIFY FORCE_OUTLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg CHANGE c c VARCHAR(8192) STORAGE PREFER_OUTLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_force_outline (ddl)) << "after CHANGE PREFER_OUTLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "after CHANGE PREFER_OUTLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE FORCE_OUTLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE DEFAULT");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_force_outline (ddl)) << "after MODIFY DEFAULT, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "after MODIFY DEFAULT, DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, AlterModifyDropsForceOutlineForFixedType)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (c VARCHAR(4) STORAGE FORCE_OUTLINE)");
  ASSERT_GE (rc, 0);

  rc = exec_sql ("INSERT INTO t_oos_stg VALUES (1234)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c INT");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_force_outline (ddl)) << "after MODIFY to fixed type, DDL was:\n" << ddl;

  int value = 0;
  rc = fetch_single_int ("SELECT c FROM t_oos_stg", &value);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (value, 1234);
}

TEST_F (OosSqlStorage, AlterModifyDropsPreferInlineForFixedType)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (c VARCHAR(4) STORAGE PREFER_INLINE)");
  ASSERT_GE (rc, 0);

  rc = exec_sql ("INSERT INTO t_oos_stg VALUES ('1234')");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c INT");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "after MODIFY to fixed type, DDL was:\n" << ddl;

  int value = 0;
  rc = fetch_single_int ("SELECT c FROM t_oos_stg", &value);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (value, 1234);
}

TEST_F (OosSqlStorage, FailedExplicitFixedTypeAlterPreservesSchemaAndData)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (c VARCHAR(4) STORAGE PREFER_INLINE)");
  ASSERT_GE (rc, 0);
  rc = exec_sql ("INSERT INTO t_oos_stg VALUES ('1234')");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c INT STORAGE PREFER_OUTLINE");
  EXPECT_LT (rc, 0);
  expect_storage_attribute_error (storage_attribute_error::STORAGE_NOT_ALLOWED);
  db_abort_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_prefer_inline (ddl)) << "after failed ALTER, DDL was:\n" << ddl;

  int value = 0;
  rc = fetch_single_int ("SELECT CAST(c AS INT) FROM t_oos_stg", &value);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (value, 1234);
}

TEST_F (OosSqlStorage, ForceOutlineBypassesRecordGateOnlyAboveInlineStubSize)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  payload VARCHAR(4096) STORAGE FORCE_OUTLINE)");
  ASSERT_GE (rc, 0);

  /* Packed VARCHAR includes its length prefix, terminator, and alignment: n characters occupy n + 2
   * rounded up to 4 bytes on disk, so 22 characters occupy 24 bytes while 23 characters occupy 28.
   * The profitability boundary is the 24-byte OOS inline stub (OID + length + identity stamp,
   * CBRD-26950): a value is demoted only when it is strictly larger than the stub replacing it. */
  rc = exec_sql ("INSERT INTO t_oos_stg VALUES "
		 "(1, REPEAT('x', 3000)), (2, 'y'), (3, REPEAT('z', 22)), (4, REPEAT('w', 23)), (5, NULL)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.has_oos_file, 1);
  EXPECT_EQ (stats.num_recs, 2);

  int length = 0;
  rc = fetch_single_int ("SELECT LENGTH(payload) FROM t_oos_stg WHERE id = 1", &length);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (length, 3000);

  rc = fetch_single_int ("SELECT LENGTH(payload) FROM t_oos_stg WHERE id = 2", &length);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (length, 1);

  rc = fetch_single_int ("SELECT LENGTH(payload) FROM t_oos_stg WHERE id = 3", &length);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (length, 22);

  rc = fetch_single_int ("SELECT DISK_SIZE(payload) FROM t_oos_stg WHERE id = 3", &length);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (length, 24);

  rc = fetch_single_int ("SELECT LENGTH(payload) FROM t_oos_stg WHERE id = 4", &length);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (length, 23);

  rc = fetch_single_int ("SELECT DISK_SIZE(payload) FROM t_oos_stg WHERE id = 4", &length);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_GT (length, 24);

  int null_count = 0;
  rc = fetch_single_int ("SELECT COUNT(*) FROM t_oos_stg WHERE id = 5 AND payload IS NULL", &null_count);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (null_count, 1);
}

TEST_F (OosSqlStorage, AlterForceOutlineAppliesOnlyAfterRewrite)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT PRIMARY KEY, payload VARCHAR(4096))");
  ASSERT_GE (rc, 0);
  rc = exec_sql ("INSERT INTO t_oos_stg VALUES (1, REPEAT('a', 3000))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_EQ (stats.has_oos_file, 0);

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY payload VARCHAR(4096) STORAGE FORCE_OUTLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.has_oos_file, 0);

  rc = exec_sql ("UPDATE t_oos_stg SET payload = CONCAT(payload, 'b') WHERE id = 1");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.has_oos_file, 1);
  EXPECT_EQ (stats.num_recs, 1);

  int length = 0;
  rc = fetch_single_int ("SELECT LENGTH(payload) FROM t_oos_stg WHERE id = 1", &length);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (length, 3001);
}

TEST_F (OosSqlStorage, ForceOutlineRemainsNonReservedIdentifier)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (force_outline INT)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("INSERT INTO t_oos_stg (force_outline) VALUES (7)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  int value = 0;
  rc = fetch_single_int ("SELECT force_outline FROM t_oos_stg", &value);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (value, 7);
}

// Functional non-regression: a PREFER_INLINE column round-trips a large value through
// the demotion path. The record (two ~3000 B variable columns) exceeds the four-record target, so
// demotion runs. Placement is not asserted (not observable via SQL); this guards data
// integrity of the new demote sort, not which column was demoted.
TEST_F (OosSqlStorage, PreferInlineColumnRoundTripsLargeValue)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  hot BIT VARYING STORAGE PREFER_INLINE,"
		     "  cold BIT VARYING)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  // REPEAT(X'xx', N) yields an N-byte value; LENGTH() reports 2*N (hex-nibble count),
  // matching the convention used in test_oos_sql_boundary.cpp.
  rc = exec_sql ("INSERT INTO t_oos_stg VALUES (1, REPEAT(X'AA', 3000), REPEAT(X'BB', 3000))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  int len = 0;
  rc = fetch_single_int ("SELECT LENGTH(hot) FROM t_oos_stg WHERE id = 1", &len);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (len, 6000);

  rc = fetch_single_int ("SELECT LENGTH(cold) FROM t_oos_stg WHERE id = 1", &len);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (len, 6000);
}

TEST_F (OosSqlStorage, AlterModifyToFixedTypeWithTypeDefaultSettingClearsPolicy)
{
  for (const char *setting : TYPE_DEFAULT_STORAGE_SETTINGS)
    {
      SCOPED_TRACE (setting);
      exec_sql ("DROP TABLE IF EXISTS t_oos_stg");
      ASSERT_GE (exec_sql ("CREATE TABLE t_oos_stg (c VARCHAR(4) STORAGE PREFER_INLINE)"), 0);
      ASSERT_GE (exec_sql ("INSERT INTO t_oos_stg VALUES ('1234')"), 0);
      db_commit_transaction ();

      std::string sql = "ALTER TABLE t_oos_stg MODIFY c INT STORAGE ";
      sql += setting;
      ASSERT_GE (exec_sql (sql.c_str ()), 0);
      db_commit_transaction ();

      std::string ddl;
      ASSERT_EQ (get_create_table_ddl ("t_oos_stg", ddl), NO_ERROR);
      EXPECT_FALSE (ddl_has_storage_clause (ddl)) << "after MODIFY to fixed type, DDL was:\n" << ddl;

      int value = 0;
      ASSERT_EQ (fetch_single_int ("SELECT c FROM t_oos_stg", &value), NO_ERROR);
      EXPECT_EQ (value, 1234);
    }
}

TEST_F (OosSqlStorage, CreateTablePersistsForceInline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  payload VARCHAR(4096) STORAGE FORCE_INLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_inline (ddl)) << "DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_force_outline (ddl)) << "DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, CreateTableLikeCopiesForceInline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  payload VARCHAR(4096) STORAGE FORCE_INLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("CREATE TABLE t_oos_stg_like LIKE t_oos_stg");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg_like", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_inline (ddl)) << "cloned DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, ForceInlineSurvivesDdlRoundTrip)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg ("
		     "  id INT PRIMARY KEY,"
		     "  payload VARCHAR(4096) STORAGE FORCE_INLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_TRUE (ddl_has_force_inline (ddl)) << "DDL was:\n" << ddl;
  const std::string statement = ddl_statement (ddl);

  rc = exec_sql ("DROP TABLE t_oos_stg");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (statement.c_str ());
  ASSERT_GE (rc, 0) << "statement was:\n" << statement;
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_inline (ddl)) << "recreated DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, AlterModifyTransitionsForceInline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT PRIMARY KEY, c VARCHAR(4096))");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  ASSERT_FALSE (ddl_has_storage_clause (ddl)) << "initial DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(4096) STORAGE FORCE_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_inline (ddl)) << "after MODIFY FORCE_INLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_inline (ddl)) << "after omitted STORAGE clause, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE PREFER_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_prefer_inline (ddl)) << "after MODIFY PREFER_INLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_force_inline (ddl)) << "after MODIFY PREFER_INLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE FORCE_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_inline (ddl)) << "after MODIFY FORCE_INLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_prefer_inline (ddl)) << "after MODIFY FORCE_INLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE FORCE_OUTLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_outline (ddl)) << "after MODIFY FORCE_OUTLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_force_inline (ddl)) << "after MODIFY FORCE_OUTLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE FORCE_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_inline (ddl)) << "after MODIFY FORCE_INLINE, DDL was:\n" << ddl;
  EXPECT_FALSE (ddl_has_force_outline (ddl)) << "after MODIFY FORCE_INLINE, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(8192) STORAGE DEFAULT");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_storage_clause (ddl)) << "after MODIFY DEFAULT, DDL was:\n" << ddl;
}

TEST_F (OosSqlStorage, AlterModifyToFixedTypeDropsForceInlineForGood)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (c VARCHAR(4) STORAGE FORCE_INLINE)");
  ASSERT_GE (rc, 0);
  rc = exec_sql ("INSERT INTO t_oos_stg VALUES ('1234')");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c INT");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_storage_clause (ddl)) << "after MODIFY to fixed type, DDL was:\n" << ddl;

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY c VARCHAR(100)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_storage_clause (ddl)) << "after MODIFY back to variable type, DDL was:\n" << ddl;

  int value = 0;
  rc = fetch_single_int ("SELECT CAST(c AS INT) FROM t_oos_stg", &value);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (value, 1234);
}

TEST_F (OosSqlStorage, ConfiguredThresholdChangesPlacementAndPreservesValues)
{
  scoped_oos_threshold restore_threshold;
  auto expect_row = [] (int id, bool expect_oos)
  {
    int result = 0;
    std::string predicate = " FROM t_oos_stg WHERE id = " + std::to_string (id);
    ASSERT_EQ (fetch_single_int (("SELECT BIT_LENGTH(a)" + predicate).c_str (), &result), NO_ERROR);
    EXPECT_EQ (result, 8000 * 8);
    ASSERT_EQ (fetch_single_int (("SELECT COUNT(*)" + predicate + " AND a = "
				  + uncompressed_bit_varying (8000)).c_str (), &result), NO_ERROR);
    EXPECT_EQ (result, 1);

    DB_OBJECT *cls = db_find_class ("t_oos_stg");
    ASSERT_NE (cls, nullptr);
    OID class_oid = *WS_OID (cls);
    DB_OBJLIST *objects = db_fetch_all_objects (cls, DB_FETCH_READ);
    ASSERT_NE (objects, nullptr);
    const OID oid = *WS_OID (objects->op);
    db_objlist_free (objects);
    auto *thread = thread_get_thread_entry_info ();
    HFID hfid;
    ASSERT_EQ (heap_get_class_hfid (thread, &class_oid, &hfid, nullptr), NO_ERROR);
    HEAP_SCANCACHE scan_cache;
    ASSERT_EQ (heap_scancache_start (thread, &scan_cache, &hfid, &class_oid, true,
				     logtb_get_mvcc_snapshot (thread)), NO_ERROR);
    RECDES record = RECDES_INITIALIZER;
    const SCAN_CODE scan = heap_get_visible_version (thread, &oid, &class_oid, &record,
			   &scan_cache, COPY, NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
    if (scan == S_SUCCESS)
      {
	int offset = 0;
	EXPECT_EQ (heap_recdes_get_var_offset_entry (&record, 0, &offset), NO_ERROR);
	EXPECT_EQ (bool (OR_IS_OOS (offset)), expect_oos);
      }
    EXPECT_EQ (heap_scancache_end (thread, &scan_cache), NO_ERROR);
    ASSERT_EQ (scan, S_SUCCESS);
  };
  prm_set_bigint_value (PRM_ID_OOS_TRIGGER_THRESHOLD, 0);
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING)"), 0);
  ASSERT_GE (exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (8000) + ")").c_str ()), 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  ASSERT_EQ (get_oos_stats ("t_oos_stg", &stats), NO_ERROR);
  ASSERT_EQ (stats.num_recs, 1);
  ASSERT_NO_FATAL_FAILURE (expect_row (1, true));

  int max_size = 0;
  ASSERT_EQ (xheap_get_maxslotted_reclength (max_size), NO_ERROR);
  prm_set_bigint_value (PRM_ID_OOS_TRIGGER_THRESHOLD, max_size);

  ASSERT_GE (exec_sql ("UPDATE t_oos_stg SET id = 2 WHERE id = 1"), 0);
  db_commit_transaction ();
  ASSERT_NO_FATAL_FAILURE (expect_row (2, false));

  prm_set_bigint_value (PRM_ID_OOS_TRIGGER_THRESHOLD, 0);
  ASSERT_GE (exec_sql ("UPDATE t_oos_stg SET id = 3 WHERE id = 2"), 0);
  db_commit_transaction ();
  ASSERT_NO_FATAL_FAILURE (expect_row (3, true));
  prm_set_bigint_value (PRM_ID_OOS_TRIGGER_THRESHOLD, max_size);

  ASSERT_GE (exec_sql ("DROP TABLE t_oos_stg"), 0);
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING)"), 0);
  ASSERT_GE (exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (8000) + ")").c_str ()), 0);
  db_commit_transaction ();
  ASSERT_EQ (get_oos_stats ("t_oos_stg", &stats), NO_ERROR);
  EXPECT_EQ (stats.has_oos_file, 0);

  ASSERT_GE (exec_sql (("INSERT INTO t_oos_stg VALUES (2, " + uncompressed_bit_varying (17000) + ")").c_str ()), 0);
  db_commit_transaction ();
  ASSERT_EQ (get_oos_stats ("t_oos_stg", &stats), NO_ERROR);
  EXPECT_GE (stats.recs_sumlen, 17000);
  int bits = 0;
  ASSERT_EQ (fetch_single_int ("SELECT BIT_LENGTH(a) FROM t_oos_stg WHERE id = 2", &bits), NO_ERROR);
  EXPECT_EQ (bits, 17000 * 8);

  ASSERT_GE (exec_sql ("DROP TABLE t_oos_stg"), 0);
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_INLINE)"), 0);
  int rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (17000) + ")").c_str ());
  EXPECT_LT (rc, 0);
  EXPECT_EQ (er_errid (), ER_HEAP_OOS_OVERPASS_MAXOBJ_SIZE);
  db_abort_transaction ();
}

TEST_F (OosSqlStorage, ConfiguredThresholdPreservesStoragePolicies)
{
  scoped_oos_threshold restore_threshold;
  prm_set_bigint_value (PRM_ID_OOS_TRIGGER_THRESHOLD, 7500);
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_INLINE, "
		       "b BIT VARYING STORAGE PREFER_INLINE, c BIT VARYING)"), 0);
  ASSERT_GE (exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (4000) + ", "
			+ uncompressed_bit_varying (3000) + ", " + uncompressed_bit_varying (2000) + ")").c_str ()), 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  ASSERT_EQ (get_oos_stats ("t_oos_stg", &stats), NO_ERROR);
  EXPECT_EQ (stats.num_recs, 1);
  EXPECT_GE (stats.recs_sumlen, 2000);
  EXPECT_LT (stats.recs_sumlen, 3000);

  ASSERT_GE (exec_sql ("DROP TABLE t_oos_stg"), 0);
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_OUTLINE)"), 0);
  ASSERT_GE (exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (100) + ")").c_str ()), 0);
  db_commit_transaction ();
  ASSERT_EQ (get_oos_stats ("t_oos_stg", &stats), NO_ERROR);
  EXPECT_EQ (stats.num_recs, 1);
}

TEST_F (OosSqlStorage, ConfiguredThresholdGateIsStrict)
{
  scoped_oos_threshold restore_threshold;
  prm_set_bigint_value (PRM_ID_OOS_TRIGGER_THRESHOLD, 8192);
  const int sizes[] = { 8143, 8144 };

  for (int i = 0; i < 2; ++i)
    {
      SCOPED_TRACE (sizes[i]);
      ASSERT_GE (exec_sql ("CREATE TABLE t_oos_stg (id INT, p BIT VARYING)"), 0);
      std::string sql = "INSERT INTO t_oos_stg VALUES (1, REPEAT(X'AB', " + std::to_string (sizes[i]) + "))";
      ASSERT_GE (exec_sql (sql.c_str ()), 0);
      db_commit_transaction ();

      OOS_STATS_INFO stats;
      ASSERT_EQ (get_oos_stats ("t_oos_stg", &stats), NO_ERROR);
      EXPECT_EQ (stats.has_oos_file, i);
      ASSERT_GE (exec_sql ("DROP TABLE t_oos_stg"), 0);
      db_commit_transaction ();
    }
}

TEST_F (OosSqlStorage, ForceInlineKeepsLargeValueOutOfOos)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_INLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (8000) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.has_oos_file, 0);

  int bits = 0;
  rc = fetch_single_int ("SELECT BIT_LENGTH(a) FROM t_oos_stg WHERE id = 1", &bits);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (bits, 8000 * 8);
}

TEST_F (OosSqlStorage, ForceInlineColumnIsSkippedWhenDemotingLargestFirst)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_INLINE, b BIT VARYING)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (8000) + ", "
		  + uncompressed_bit_varying (3000) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.num_recs, 1);
  EXPECT_LT (stats.recs_sumlen, 8000) << "the 8000-byte FORCE_INLINE value must not be the one that went out";

  int bits = 0;
  rc = fetch_single_int ("SELECT BIT_LENGTH(a) FROM t_oos_stg WHERE id = 1", &bits);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (bits, 8000 * 8);
  rc = fetch_single_int ("SELECT BIT_LENGTH(b) FROM t_oos_stg WHERE id = 1", &bits);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (bits, 3000 * 8);
}

TEST_F (OosSqlStorage, ForceInlineValueAssignedByUpdateStaysInline)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_INLINE)");
  ASSERT_GE (rc, 0);
  rc = exec_sql ("INSERT INTO t_oos_stg VALUES (1, NULL)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("UPDATE t_oos_stg SET a = " + uncompressed_bit_varying (8000) + " WHERE id = 1").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.has_oos_file, 0);

  int bits = 0;
  rc = fetch_single_int ("SELECT BIT_LENGTH(a) FROM t_oos_stg WHERE id = 1", &bits);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (bits, 8000 * 8);
}

TEST_F (OosSqlStorage, ForceInlineNonOosBigoneIsRejected)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_INLINE, b BIT VARYING)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (17000) + ", NULL)").c_str ());
  int errid = er_errid ();
  EXPECT_LT (rc, 0);
  EXPECT_EQ (errid, ER_HEAP_OOS_OVERPASS_MAXOBJ_SIZE);
  db_abort_transaction ();

  int count = -1;
  rc = fetch_single_int ("SELECT COUNT(*) FROM t_oos_stg", &count);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (count, 0);
}

/* A fixed-length column cannot move to OOS, so a table whose fixed-length part alone exceeds the limit could store
 * no record. DDL rejects it (CBRD-28051). */
TEST_F (OosSqlStorage, FixedTypeNonOosBigoneIsRejected)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT(136000))");
  int errid = er_errid ();
  EXPECT_LT (rc, 0);
  EXPECT_EQ (errid, ER_SM_FIXED_PART_EXCEEDS_MAX_RECORD_SIZE);
  db_abort_transaction ();

  int count = -1;
  rc = fetch_single_int ("SELECT COUNT(*) FROM db_class WHERE class_name = 't_oos_stg'", &count);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (count, 0);
}

TEST_F (OosSqlStorage, UpdateIntoNonOosBigoneIsRejected)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_INLINE)");
  ASSERT_GE (rc, 0);
  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (100) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("UPDATE t_oos_stg SET a = " + uncompressed_bit_varying (17000) + " WHERE id = 1").c_str ());
  int errid = er_errid ();
  EXPECT_LT (rc, 0);
  EXPECT_EQ (errid, ER_HEAP_OOS_OVERPASS_MAXOBJ_SIZE);
  db_abort_transaction ();

  int bits = 0;
  rc = fetch_single_int ("SELECT BIT_LENGTH(a) FROM t_oos_stg WHERE id = 1", &bits);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (bits, 100 * 8);
}

/* The guard counts the full MVCC header, so the largest accepted record leaves room for later header growth. */
TEST_F (OosSqlStorage, NonOosRecordSizeBoundary)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT PRIMARY KEY, a BIT VARYING STORAGE FORCE_INLINE)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (16187) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (2, " + uncompressed_bit_varying (16188) + ")").c_str ());
  int errid = er_errid ();
  EXPECT_LT (rc, 0);
  EXPECT_EQ (errid, ER_HEAP_OOS_OVERPASS_MAXOBJ_SIZE);
  db_abort_transaction ();

  rc = exec_sql ("DELETE FROM t_oos_stg WHERE id = 1");
  EXPECT_EQ (rc, 1);
  db_commit_transaction ();

  int count = -1;
  rc = fetch_single_int ("SELECT COUNT(*) FROM t_oos_stg", &count);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (count, 0);
}

TEST_F (OosSqlStorage, OosBackedLargeRecordIsStored)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (17000) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.has_oos_file, 1);
  EXPECT_GE (stats.recs_sumlen, 17000);
}

TEST_F (OosSqlStorage, ForceInlineWithOosBigoneIsRejectedWithoutOrphanChain)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING STORAGE FORCE_INLINE, b BIT VARYING)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (17000) + ", "
		  + uncompressed_bit_varying (1000) + ")").c_str ());
  int errid = er_errid ();
  EXPECT_LT (rc, 0);
  EXPECT_EQ (errid, ER_HEAP_OOS_OVERPASS_MAXOBJ_SIZE);
  db_abort_transaction ();

  int count = -1;
  rc = fetch_single_int ("SELECT COUNT(*) FROM t_oos_stg", &count);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (count, 0);

  OOS_STATS_INFO stats;
  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.num_recs, 0);
}

TEST_F (OosSqlStorage, AlterForceInlineAppliesOnlyToNewWrites)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, a BIT VARYING)");
  ASSERT_GE (rc, 0);
  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, " + uncompressed_bit_varying (8000) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  OOS_STATS_INFO stats;
  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  const auto oos_recs_before = stats.num_recs;
  ASSERT_GT (oos_recs_before, 0) << "the unrestricted 8000-byte value must have been demoted";

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY a BIT VARYING STORAGE FORCE_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.num_recs, oos_recs_before);

  int bits = 0;
  rc = fetch_single_int ("SELECT BIT_LENGTH(a) FROM t_oos_stg WHERE id = 1", &bits);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (bits, 8000 * 8);

  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (2, " + uncompressed_bit_varying (8000) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_oos_stats ("t_oos_stg", &stats);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (stats.num_recs, oos_recs_before);

  rc = fetch_single_int ("SELECT BIT_LENGTH(a) FROM t_oos_stg WHERE id = 2", &bits);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (bits, 8000 * 8);
}

/* An OOS value that would not fit inline makes the ALTER fail, so the row stays updatable and its unloaded data
 * stays loadable. */
TEST_F (OosSqlStorage, AlterForceInlineRejectsRowThatNoLongerFits)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, n INT, a BIT VARYING)");
  ASSERT_GE (rc, 0);
  rc = exec_sql (("INSERT INTO t_oos_stg VALUES (1, 0, " + uncompressed_bit_varying (20000) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY a BIT VARYING STORAGE FORCE_INLINE");
  int errid = er_errid ();
  EXPECT_LT (rc, 0);
  EXPECT_EQ (errid, ER_HEAP_OOS_OVERPASS_MAXOBJ_SIZE);
  db_abort_transaction ();

  std::string ddl;
  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_FALSE (ddl_has_force_inline (ddl)) << "after failed ALTER, DDL was:\n" << ddl;

  rc = exec_sql ("UPDATE t_oos_stg SET n = n + 1 WHERE id = 1");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("DELETE FROM t_oos_stg WHERE id = 1");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY a BIT VARYING STORAGE FORCE_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = get_create_table_ddl ("t_oos_stg", ddl);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_TRUE (ddl_has_force_inline (ddl)) << "after ALTER on an empty table, DDL was:\n" << ddl;
}

// A subclass inherits the policy, so its rows must fit too.
TEST_F (OosSqlStorage, AlterForceInlineRejectsSubclassRowThatNoLongerFits)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (id INT, n INT, a BIT VARYING)");
  ASSERT_GE (rc, 0);
  rc = exec_sql ("CREATE TABLE t_oos_stg_sub UNDER t_oos_stg");
  ASSERT_GE (rc, 0);
  rc = exec_sql (("INSERT INTO t_oos_stg_sub VALUES (1, 0, " + uncompressed_bit_varying (20000) + ")").c_str ());
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY a BIT VARYING STORAGE FORCE_INLINE");
  int errid = er_errid ();
  EXPECT_LT (rc, 0);
  EXPECT_EQ (errid, ER_HEAP_OOS_OVERPASS_MAXOBJ_SIZE);
  db_abort_transaction ();

  rc = exec_sql ("UPDATE t_oos_stg_sub SET n = n + 1 WHERE id = 1");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("DELETE FROM t_oos_stg_sub WHERE id = 1");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("ALTER TABLE t_oos_stg MODIFY a BIT VARYING STORAGE FORCE_INLINE");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  /* the subclass inherited FORCE_INLINE, so the same value no longer fits */
  rc = exec_sql (("INSERT INTO t_oos_stg_sub VALUES (2, 0, " + uncompressed_bit_varying (20000) + ")").c_str ());
  errid = er_errid ();
  EXPECT_LT (rc, 0);
  EXPECT_EQ (errid, ER_HEAP_OOS_OVERPASS_MAXOBJ_SIZE);
  db_abort_transaction ();
}

TEST_F (OosSqlStorage, ForceInlineRemainsNonReservedIdentifier)
{
  int rc = exec_sql ("CREATE TABLE t_oos_stg (force_inline INT)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  rc = exec_sql ("INSERT INTO t_oos_stg (force_inline) VALUES (7)");
  ASSERT_GE (rc, 0);
  db_commit_transaction ();

  int value = 0;
  rc = fetch_single_int ("SELECT force_inline FROM t_oos_stg", &value);
  ASSERT_EQ (rc, NO_ERROR);
  EXPECT_EQ (value, 7);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  ::testing::AddGlobalTestEnvironment (new SqlServerEnv ());
  return RUN_ALL_TESTS ();
}
