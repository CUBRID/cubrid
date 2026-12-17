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
 * test_oos_sql_read_ahead.cpp - Zero-copy sliding-window OOS read-ahead SQL tests (CBRD-27791)
 */

#include "test_oos_sql_heap_fixture.hpp"

#include "heap_file.h"
#include "page_buffer.h"
#include "perf_monitor.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace
{
  static int
  exec_scalar_bigint (const char *sql, DB_BIGINT *out_val)
  {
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

    DB_VALUE val;
    db_make_null (&val);
    rc = db_query_get_tuple_value (result, 0, &val);
    if (rc == NO_ERROR)
      {
	DB_TYPE type = db_value_type (&val);
	if (type == DB_TYPE_BIGINT)
	  {
	    *out_val = db_get_bigint (&val);
	  }
	else if (type == DB_TYPE_INTEGER)
	  {
	    *out_val = (DB_BIGINT) db_get_int (&val);
	  }
	else if (type == DB_TYPE_DOUBLE)
	  {
	    *out_val = (DB_BIGINT) db_get_double (&val);
	  }
	else
	  {
	    rc = ER_FAILED;
	  }
      }

    db_value_clear (&val);
    db_query_end (result);
    return rc;
  }

  /* Pages the read-ahead handed to the OS for one query; ahead_fixes gets the heap pages it looked at for that, the
   * cost a scan without OOS values to hint must not pay. */
  static UINT64
  measure_read_ahead_for_query (const char *sql, DB_BIGINT *out_val, int *ahead_fixes = nullptr, bool cold = true)
  {
    THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
    EXPECT_NE (thread_p, nullptr);

    if (cold)
      {
	EXPECT_EQ (pgbuf_flush_all (thread_p, NULL_VOLID), NO_ERROR);
	EXPECT_EQ (pgbuf_invalidate_all (thread_p, NULL_VOLID), NO_ERROR);
      }

    (void) heap_test_exchange_ahead_fixes (0);
    UINT64 before = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_READ_AHEAD);
    EXPECT_EQ (exec_scalar_bigint (sql, out_val), NO_ERROR);
    UINT64 after = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_READ_AHEAD);
    if (ahead_fixes != nullptr)
      {
	*ahead_fixes = heap_test_exchange_ahead_fixes (0);
      }
    return (after >= before) ? (after - before) : 0;
  }

  /* cold_1 takes a third of an OOS page.  With cold_2, which fills most of a page, the cold_1 values of a window lie on
   * pages with gaps between them; without it (contiguous) they lie on one run of pages. */
  static void
  create_oos_scan_table (const char *table_name, int n_rows, bool contiguous = false)
  {
    char buf[1024];
    snprintf (buf, sizeof (buf),
	      "CREATE TABLE %s (id INT, hot_col INT, pad1 BIT VARYING, cold_1 BIT VARYING, cold_2 BIT VARYING)",
	      table_name);
    ASSERT_GE (exec_sql (buf), 0);

    snprintf (buf, sizeof (buf),
	      "INSERT INTO %s "
	      "SELECT LEVEL, LEVEL, CAST(REPEAT(X'11', 1200) AS BIT VARYING), "
	      "CAST(REPEAT(X'AA', 5000) AS BIT VARYING), %s "
	      "FROM db_root CONNECT BY LEVEL <= %d",
	      table_name, contiguous ? "NULL" : "CAST(REPEAT(X'BB', 12000) AS BIT VARYING)", n_rows);
    ASSERT_GE (exec_sql (buf), 0);
    ASSERT_EQ (db_commit_transaction (), NO_ERROR);
  }
}

class OosSqlReadAhead : public OosSqlHeapFixture
{
  protected:
    void SetUp () override
    {
      OosSqlHeapFixture::SetUp ();
      m_saved_ra_pages = prm_get_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES);
      m_perf_started = (perfmon_start_stats (true) == NO_ERROR);
      cleanup_tables ();
    }

    void TearDown () override
    {
      cleanup_tables ();
      prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, m_saved_ra_pages);
      if (m_perf_started)
	{
	  (void) perfmon_stop_stats ();
	}
      OosSqlHeapFixture::TearDown ();
    }

  private:
    void cleanup_tables ()
    {
      exec_sql ("DROP TABLE IF EXISTS t_oos_ra");
      exec_sql ("DROP TABLE IF EXISTS t_oos_ra_inline");
      exec_sql ("DROP TABLE IF EXISTS t_oos_ra_alter");
      exec_sql ("DROP TABLE IF EXISTS t_oos_ra_outer");
      exec_sql ("DROP TABLE IF EXISTS t_oos_ra_lob");
      db_commit_transaction ();
    }

    int m_saved_ra_pages = 16;
    bool m_perf_started = false;
};

TEST_F (OosSqlReadAhead, FiresWhenEnabled)
{
  create_oos_scan_table ("t_oos_ra", 180);
  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  DB_BIGINT count_val = -1;
  int ahead_fixes = 0;
  UINT64 hinted = measure_read_ahead_for_query (
			  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(*) "
			  "FROM t_oos_ra WHERE cold_1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING)",
			  &count_val, &ahead_fixes);
  EXPECT_EQ (count_val, 180);
  EXPECT_GT (hinted, 0U);
  EXPECT_GT (ahead_fixes, 0);
}

TEST_F (OosSqlReadAhead, StaysOffWhenDisabled)
{
  create_oos_scan_table ("t_oos_ra", 180);
  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 0);

  DB_BIGINT count_val = -1;
  UINT64 hinted = measure_read_ahead_for_query (
			  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(*) "
			  "FROM t_oos_ra WHERE cold_1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING)",
			  &count_val);
  EXPECT_EQ (count_val, 180);
  EXPECT_EQ (hinted, 0U);
}

TEST_F (OosSqlReadAhead, SkippedOnLimit1)
{
  create_oos_scan_table ("t_oos_ra", 180);
  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  DB_BIGINT id_val = -1;
  int ahead_fixes = -1;
  UINT64 hinted = measure_read_ahead_for_query (
			  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ id "
			  "FROM t_oos_ra WHERE cold_1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING) LIMIT 1",
			  &id_val, &ahead_fixes);
  EXPECT_EQ (id_val, 1);
  EXPECT_EQ (hinted, 0U);
  EXPECT_EQ (ahead_fixes, 0);
}

TEST_F (OosSqlReadAhead, SkippedOnFixedColsAndShortCircuit)
{
  create_oos_scan_table ("t_oos_ra", 180);
  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  DB_BIGINT sum_val = -1;
  UINT64 hinted_fixed = measure_read_ahead_for_query (
				"SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ CAST(SUM(id) AS BIGINT) FROM t_oos_ra",
				&sum_val);
  EXPECT_EQ (sum_val, 180 * 181 / 2);
  EXPECT_EQ (hinted_fixed, 0U);

  DB_BIGINT sc_count = -1;
  UINT64 hinted_sc = measure_read_ahead_for_query (
			     "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(*) "
			     "FROM t_oos_ra WHERE hot_col = -1 AND cold_1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING)",
			     &sc_count);
  EXPECT_EQ (sc_count, 0);
  EXPECT_EQ (hinted_sc, 0U);
}

TEST_F (OosSqlReadAhead, SkippedOnNonOosTable)
{
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_ra_inline (id INT, s VARCHAR(256))"), 0);
  ASSERT_GE (exec_sql ("INSERT INTO t_oos_ra_inline SELECT LEVEL, REPEAT('X', 200) FROM db_root CONNECT BY LEVEL <= 200"),
	     0);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);

  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  DB_BIGINT count_val = -1;
  int ahead_fixes = -1;
  UINT64 hinted = measure_read_ahead_for_query (
			  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(*) "
			  "FROM t_oos_ra_inline WHERE s = REPEAT('X', 200)",
			  &count_val, &ahead_fixes);
  EXPECT_EQ (count_val, 200);
  EXPECT_EQ (hinted, 0U);
  EXPECT_EQ (ahead_fixes, 0);
}

/* The table has OOS records, but the column the scan reads for every row never holds an OOS value. */
TEST_F (OosSqlReadAhead, SkippedOnInlineColumnOfOosTable)
{
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_ra (id INT, name VARCHAR(64), pad1 BIT VARYING, cold_1 BIT VARYING)"), 0);
  ASSERT_GE (exec_sql ("INSERT INTO t_oos_ra SELECT LEVEL, 'name', CAST(REPEAT(X'11', 1200) AS BIT VARYING), "
		       "CAST(REPEAT(X'AA', 5000) AS BIT VARYING) FROM db_root CONNECT BY LEVEL <= 180"), 0);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);

  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  DB_BIGINT count_val = -1;
  int ahead_fixes = -1;
  UINT64 hinted = measure_read_ahead_for_query (
			  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(*) "
			  "FROM t_oos_ra WHERE name LIKE '%am%'",
			  &count_val, &ahead_fixes);
  EXPECT_EQ (count_val, 180);
  EXPECT_EQ (hinted, 0U);
  EXPECT_EQ (ahead_fixes, 0);
}

/* With every page in the buffer there is nothing to hint: the read-ahead rests longer and longer instead of visiting
 * each heap page a second time. */
TEST_F (OosSqlReadAhead, RestsWhenBufferHoldsThePages)
{
  create_oos_scan_table ("t_oos_ra", 1500);
  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  const char *sql = "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(*) "
		    "FROM t_oos_ra WHERE cold_1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING)";
  DB_BIGINT count_val = -1;
  int cold_fixes = 0;
  int warm_fixes = 0;
  EXPECT_GT (measure_read_ahead_for_query (sql, &count_val, &cold_fixes), 0U);
  EXPECT_EQ (count_val, 1500);
  EXPECT_EQ (measure_read_ahead_for_query (sql, &count_val, &warm_fixes, false), 0U);
  EXPECT_EQ (count_val, 1500);
  EXPECT_GT (cold_fixes, 100);
  EXPECT_GT (warm_fixes, 0);
  EXPECT_LT (warm_fixes, cold_fixes / 2);
}

/* The kernel's own readahead serves OOS pages that form one run: no hint, and the windows count as idle, so the scan
 * does not keep visiting its heap pages twice. */
TEST_F (OosSqlReadAhead, RestsOnContiguousOosPages)
{
  create_oos_scan_table ("t_oos_ra", 1500, true);
  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  DB_BIGINT count_val = -1;
  int ahead_fixes = 0;
  UINT64 hinted = measure_read_ahead_for_query (
			  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(*) "
			  "FROM t_oos_ra WHERE cold_1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING)",
			  &count_val, &ahead_fixes);
  EXPECT_EQ (count_val, 1500);
  /* a run is broken only where the OOS file skips a page, so not every window is free of hints */
  EXPECT_LT (hinted, 100U);
  EXPECT_GT (ahead_fixes, 0);
  EXPECT_LT (ahead_fixes, 60);
}

/* A window with one OOS page gets no hint: it would gain less than the look-ahead costs. */
TEST_F (OosSqlReadAhead, RestsOnOneOosPagePerWindow)
{
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_ra (id INT, pad1 BIT VARYING, cold_1 BIT VARYING)"), 0);
  /* about one row in eight heap pages has an OOS value */
  ASSERT_GE (exec_sql ("INSERT INTO t_oos_ra SELECT LEVEL, CAST(REPEAT(X'11', 1000) AS BIT VARYING), "
		       "CASE WHEN MOD(LEVEL, 120) = 0 THEN CAST(REPEAT(X'AA', 12000) AS BIT VARYING) END "
		       "FROM db_root CONNECT BY LEVEL <= 6000"), 0);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);

  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  DB_BIGINT count_val = -1;
  int ahead_fixes = 0;
  UINT64 hinted = measure_read_ahead_for_query (
			  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(*) "
			  "FROM t_oos_ra WHERE cold_1 = CAST(REPEAT(X'AA', 12000) AS BIT VARYING)",
			  &count_val, &ahead_fixes);
  EXPECT_EQ (count_val, 50);
  EXPECT_EQ (hinted, 0U);
  EXPECT_GT (ahead_fixes, 0);
  EXPECT_LT (ahead_fixes, 200);
}

/* A scan hands out an Internal LOB as a locator and reads none of its chain: no hint for it, and the OOS column beside
 * it is still hinted. */
TEST_F (OosSqlReadAhead, LeavesInternalLobOut)
{
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_ra_lob (id INT, c CLOB STORAGE FORCE_OUTLINE, pad1 BIT VARYING, "
		       "cold_1 BIT VARYING, cold_2 BIT VARYING)"), 0);
  ASSERT_GE (exec_sql ("INSERT INTO t_oos_ra_lob SELECT LEVEL, CHAR_TO_CLOB(REPEAT('c', 3000)), "
		       "CAST(REPEAT(X'11', 1200) AS BIT VARYING), CAST(REPEAT(X'AA', 5000) AS BIT VARYING), "
		       "CAST(REPEAT(X'BB', 12000) AS BIT VARYING) FROM db_root CONNECT BY LEVEL <= 180"), 0);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);

  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 16);

  DB_BIGINT count_val = -1;
  int ahead_fixes = -1;
  UINT64 hinted_lob = measure_read_ahead_for_query (
			      "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ COUNT(c) FROM t_oos_ra_lob",
			      &count_val, &ahead_fixes);
  EXPECT_EQ (count_val, 180);
  EXPECT_EQ (hinted_lob, 0U);
  EXPECT_EQ (ahead_fixes, 0);

  UINT64 hinted_both = measure_read_ahead_for_query (
			       "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ "
			       "COUNT(CASE WHEN c IS NOT NULL AND cold_1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING) THEN 1 END) "
			       "FROM t_oos_ra_lob",
			       &count_val, &ahead_fixes);
  EXPECT_EQ (count_val, 180);
  EXPECT_GT (hinted_both, 0U);
  EXPECT_GT (ahead_fixes, 0);
}

TEST_F (OosSqlReadAhead, HandlesAlterTableAndCorrelatedRescan)
{
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_ra_alter (id INT, tag INT, pad1 BIT VARYING, b1 BIT VARYING, "
		       "gap BIT VARYING)"), 0);
  ASSERT_GE (exec_sql (
		     "INSERT INTO t_oos_ra_alter "
		     "SELECT LEVEL, MOD(LEVEL, 3), CAST(REPEAT(X'11', 1200) AS BIT VARYING), "
		     "CAST(REPEAT(X'AA', 5000) AS BIT VARYING), CAST(REPEAT(X'CC', 12000) AS BIT VARYING) "
		     "FROM db_root CONNECT BY LEVEL <= 90"),
	     0);
  ASSERT_GE (exec_sql ("ALTER TABLE t_oos_ra_alter ADD COLUMN extra INT DEFAULT 7"), 0);
  ASSERT_GE (exec_sql ("ALTER TABLE t_oos_ra_alter ADD COLUMN b2 BIT VARYING"), 0);
  ASSERT_GE (exec_sql (
		     "INSERT INTO t_oos_ra_alter (id, tag, pad1, b1, gap, extra, b2) "
		     "SELECT 90 + LEVEL, MOD(90 + LEVEL, 3), CAST(REPEAT(X'11', 1200) AS BIT VARYING), "
		     "CAST(REPEAT(X'AA', 5000) AS BIT VARYING), CAST(REPEAT(X'CC', 12000) AS BIT VARYING), 9, "
		     "CAST(REPEAT(X'BB', 5000) AS BIT VARYING) "
		     "FROM db_root CONNECT BY LEVEL <= 90"),
	     0);
  ASSERT_GE (exec_sql ("CREATE TABLE t_oos_ra_outer (k INT)"), 0);
  ASSERT_GE (exec_sql ("INSERT INTO t_oos_ra_outer SELECT LEVEL FROM db_root CONNECT BY LEVEL <= 4"), 0);
  ASSERT_EQ (db_commit_transaction (), NO_ERROR);

  const char *alter_sql =
	  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ "
	  "CAST(SUM(CASE WHEN b1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING) "
	  "AND (extra = 7 OR b2 = CAST(REPEAT(X'BB', 5000) AS BIT VARYING)) THEN 1 ELSE 0 END) AS BIGINT) "
	  "FROM t_oos_ra_alter";
  const char *rescan_sql =
	  "SELECT /*+ NO_MERGE RECOMPILE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ "
	  "CAST(SUM((SELECT /*+ NO_MERGE PARALLEL(0) NO_PARALLEL_HEAP_SCAN */ "
	  "COUNT(CASE WHEN a.tag = MOD(o.k, 3) AND a.b1 = CAST(REPEAT(X'AA', 5000) AS BIT VARYING) THEN 1 END) "
	  "FROM t_oos_ra_alter a)) AS BIGINT) FROM t_oos_ra_outer o";

  DB_BIGINT base_alter = -1, base_rescan = -1;
  prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, 0);
  ASSERT_EQ (exec_scalar_bigint (alter_sql, &base_alter), NO_ERROR);
  ASSERT_EQ (exec_scalar_bigint (rescan_sql, &base_rescan), NO_ERROR);
  EXPECT_EQ (base_alter, 180);
  EXPECT_EQ (base_rescan, 240);

  for (int pages :
       {
	       1, 16
       })
    {
      prm_set_integer_value (PRM_ID_OOS_READ_AHEAD_PAGES, pages);
      DB_BIGINT alter_val = -1, rescan_val = -1;
      UINT64 h1 = measure_read_ahead_for_query (alter_sql, &alter_val);
      UINT64 h2 = measure_read_ahead_for_query (rescan_sql, &rescan_val);
      EXPECT_EQ (alter_val, base_alter);
      EXPECT_EQ (rescan_val, base_rescan);
      EXPECT_GT (h1, 0U);
      EXPECT_GT (h2, 0U);
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (db_login ("DBA", NULL) != NO_ERROR)
    {
      fprintf (stderr, "db_login failed\n");
      return EXIT_FAILURE;
    }
  ::testing::AddGlobalTestEnvironment (new SqlServerEnv ());
  return RUN_ALL_TESTS ();
}
