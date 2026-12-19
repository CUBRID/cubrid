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

// A statement with a long list on a session thread: a walk that went down a list by recursion used the thread's stack
// per element, and a list of some 140000 values ran out of the 8 MB stack and ended cub_server, where a CAS process
// ended alone. The server here runs with a 512 KB stack, where such a walk ran out at a few thousand values; the
// statements have twenty to a hundred thousand, and the server is the same process after them.

#include "fold_test_cci.hpp"

#include <sys/resource.h>

using namespace fold_test;

namespace
{
  const rlim_t SESSION_STACK = 512 * 1024;
  const int ER_MAX_RECURSION_SQL_DEPTH = -1137;
  struct rlimit saved_stack;

  root &R ()
  {
    return server_environment::instance ();
  }

  // The stack limit of a process, from /proc/<pid>/limits; 0 when it cannot be read.
  unsigned long stack_limit (pid_t pid)
  {
    for (const auto &l : lines (read_file ("/proc/" + std::to_string (pid) + "/limits")))
      {
	if (l.rfind ("Max stack size", 0) == 0)
	  {
	    return std::stoul (l.substr (std::string ("Max stack size").size ()));
	  }
      }
    return 0;
  }

  std::string numbers (int n, const char *before, const char *after)
  {
    std::string text;
    for (int i = 0; i < n; i++)
      {
	text += (i > 0 ? "," : "") + std::string (before) + std::to_string (i) + after;
      }
    return text;
  }
}

class FoldLongList : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      // the server started with the small stack; what starts from here has the stack it had
      ASSERT_EQ (setrlimit (RLIMIT_STACK, &saved_stack), 0);
      ASSERT_EQ (stack_limit (R ().server_pid ()), SESSION_STACK);
      ASSERT_NO_FATAL_FAILURE (R ().start_broker (R ().broker_section ("LONGLIST", 0,
			       "APPL_SERVER_MAX_SIZE_HARD_LIMIT=2G\n")));
      const auto made = R ().csql ({"-c", "create table t731 (id int primary key); insert into t731 select rownum "
				    "from db_class a, db_class b limit 2000; create table v731 (id int);"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }

    // The statement's first row, and the server must be the process it was before it.
    static std::string run (const std::string &statement)
    {
      const pid_t server = R ().server_pid ();
      driver d;
      const auto connected = d.connect (R ().db, R ().broker_port);
      EXPECT_TRUE (connected) << connected.text ();
      const auto result = d.sql (statement);
      EXPECT_TRUE (result) << result.text ();
      EXPECT_TRUE (d.commit ());
      EXPECT_EQ (R ().server_pid (), server) << "the statement ended the server";
      return result.value ();
    }
};

// A multi-row INSERT: its rows are a 'next' list.
TEST_F (FoldLongList, ValuesListInserts)
{
  run ("insert into v731 values " + numbers (100000, "(", ")"));
  EXPECT_EQ (run ("select count(*) from v731"), "100000");
}

// An IN list: the values become ranges, an 'or_next' list, and the ranges an OR of predicates.
TEST_F (FoldLongList, InListSelects)
{
  EXPECT_EQ (run ("select count(*) from t731 where id in (" + numbers (20000, "", "") + ")"), "2000");
}

// IN-list semantic parity and index-scan plan checks (#731, migrated from r731/inlist-sql.py):
// short and long lists on non-indexed/indexed/PK columns, NULLs, collations, dates, multi-column IN,
// OR/AND merges, subqueries, partitions, prepared host variables, and ;plan simple index scans.
TEST_F (FoldLongList, InListSemanticsAndIndexPlans)
{
  auto ints = [] (int n, int start = 0, int step = 1)
  {
    std::string s;
    for (int i = 0; i < n; i++)
      {
	if (i > 0)
	  {
	    s += ",";
	  }
	s += std::to_string (start + i * step);
      }
    return s;
  };
  auto strs = [] (const std::string &prefix, int count, int step = 1)
  {
    std::string s;
    for (int i = 0; i < count; i++)
      {
	if (i > 0)
	  {
	    s += ",";
	  }
	s += "'" + prefix + std::to_string (i * step) + "'";
      }
    return s;
  };

  const std::string schema =
	  "create table in_t (id int primary key, i int, j int, n int, "
	  "s varchar(20) collate utf8_en_ci, b varchar(20) collate utf8_bin, "
	  "d date, dt datetime, f double);\n"
	  "create index in_t_j on in_t (j);\n"
	  "create index in_t_s on in_t (s);\n"
	  "create index in_t_ij on in_t (i, j);\n"
	  "insert into in_t select rownum, mod(rownum, 97), mod(rownum * 7, 113), "
	  "case when mod(rownum, 5) = 0 then null else mod(rownum, 13) end, "
	  "case mod(rownum, 4) when 0 then 'a' || mod(rownum, 50) when 1 then 'A' || mod(rownum, 50) "
	  "when 2 then 'b' || mod(rownum, 30) else null end, "
	  "case mod(rownum, 3) when 0 then 'x' || mod(rownum, 40) when 1 then 'X' || mod(rownum, 40) "
	  "else 'y' || mod(rownum, 20) end, "
	  "date'2020-01-01' + mod(rownum, 400), datetime'2020-01-01 00:00:00' + mod(rownum, 300) * 3600000, "
	  "mod(rownum, 31) / 4.0 from db_class a, db_class b, db_class c limit 3000;\n"
	  "create table in_p (id int, k int) partition by hash (k) partitions 4;\n"
	  "insert into in_p select rownum, mod(rownum, 50) from db_class a, db_class b limit 2000;\n"
	  "create table in_r (id int, k int) partition by range (k) "
	  "(partition p0 values less than (10), partition p1 values less than (20), "
	  "partition p2 values less than maxvalue);\n"
	  "insert into in_r select rownum, mod(rownum, 30) from db_class a, db_class b limit 2000;\n"
	  "update statistics on all classes;\n";
  const auto made = R ().csql ({}, schema);
  ASSERT_EQ (made.status, 0) << made.output;
  ASSERT_EQ (made.output.find ("ERROR"), std::string::npos) << made.output;

  const pid_t server = R ().server_pid ();
  std::string pairs;
  for (int k = 1; k < 400; k++)
    {
      if (k > 1)
	{
	  pairs += ",";
	}
      pairs += "(" + std::to_string (k % 97) + "," + std::to_string ((k * 7) % 113) + ")";
    }

  std::vector<std::string> queries =
  {
    // short and long lists on i, j, id
    "select count(*), sum(i) from in_t where i in (1, 2, 3)",
    "select count(*), sum(j) from in_t where j in (1, 2, 3)",
    "select count(*), sum(id) from in_t where id in (1, 2, 3)",
    "select count(*), sum(id) from in_t where i in (" + ints (500, 1, 3) + ")",
    "select count(*), sum(id) from in_t where j in (" + ints (500, 1, 3) + ")",
    "select count(*), sum(id) from in_t where id in (" + ints (500, 1, 3) + ")",
    "select count(*), sum(id) from in_t where id in (" + ints (5000, -100, 1) + ")",
    "select count(*), sum(id) from in_t where id not in (" + ints (500, 1, 3) + ")",
    // NULLs
    "select count(*), sum(id) from in_t where i in (1, null, 3)",
    "select count(*) from in_t where i not in (1, null, 3)",
    "select count(*), sum(id) from in_t where n in (" + ints (10) + ", null)",
    "select count(*) from in_t where n in (null)",
    "select count(*) from in_t where (n in (" + ints (7) + ")) is null",
    // collations
    "select count(*), sum(id) from in_t where s in ('a1', 'A2', 'b3')",
    "select count(*), sum(id) from in_t where b in ('x1', 'X2', 'y3')",
    "select count(*), sum(id) from in_t where s collate utf8_bin in ('a1', 'A2', 'b3')",
    "select count(*), sum(id) from in_t where b collate utf8_en_ci in ('x1', 'X2', 'y3')",
    "select count(*), sum(id) from in_t where s in (" + strs ("a", 30, 2) + ")",
    "select count(*), sum(id) from in_t where b not in (" + strs ("X", 40, 1) + ")",
    // dates, datetimes, doubles, multi-column IN
    "select count(*), sum(id) from in_t where d in (date'2020-01-02', date'2020-02-01', date'2020-12-31')",
    "select count(*), sum(id) from in_t where d in ('2020-01-02', '2020-02-01')",
    "select count(*), sum(id) from in_t where dt in (datetime'2020-01-01 05:00:00', datetime'2020-01-03 01:00:00')",
    "select count(*), sum(id) from in_t where f in (0.25, 1.5, 7, 7.75)",
    "select count(*), sum(id) from in_t where (i, j) in (" + pairs + ")",
    "select count(*), sum(id) from in_t where (i, n) in ((1, 1), (2, null), (5, 5))",
    "select count(*), sum(id) from in_t where (i, j) not in ((1, 7), (2, 14))",
    // OR/AND merges, subqueries, partitions
    "select count(*), sum(id) from in_t where id in (" + ints (300, 1, 7) + ") or id between 1000 and 1100 or j in ("
    + ints (40) + ")",
    "select count(*), sum(id) from in_t where not (i in (1, 2, 3) or j in (4, 5))",
    "select count(*) from in_t a where a.i in (select j from in_t b where b.id in (1, 2, 3, 4, 5))",
    "select count(*), sum(id) from in_p where k in (" + ints (30, 0, 2) + ")",
    "select count(*), sum(id) from in_r where k in (1, 15, 25)",
    "select count(*), sum(id) from in_r where k in (1, 2) or k between 21 and 22",
    "prepare st from 'select count(*), sum(id) from in_t where i in (?, ?, ?, ?) or j in (?, ?)'",
    "execute st using 1, 2, 3, 4, 5, 6",
    "execute st using 10, null, 12, 13, 14, 15",
    "deallocate prepare st",
  };
  std::string batch;
  for (const auto &q : queries)
    {
      batch += q + ";\n";
    }
  const auto qres = R ().csql ({}, batch);
  EXPECT_EQ (qres.status, 0) << qres.output;
  EXPECT_EQ (qres.output.find ("ERROR"), std::string::npos) << qres.output;

  // Verify exact counts on representative predicates.
  EXPECT_EQ (run ("select count(*) from in_t where id in (1, 2, 3)"), "3");
  EXPECT_EQ (run ("select count(*) from in_t where id in (" + ints (5000, -100, 1) + ")"), "3000");
  EXPECT_EQ (run ("select count(*) from in_t where i not in (1, null, 3)"), "0");
  EXPECT_EQ (run ("select count(*) from in_t where n in (null)"), "0");
  EXPECT_EQ (run ("select count(*) from in_t where id in (" + ints (500, 1, 3) + ")"), "500");
  EXPECT_EQ (run ("select count(*) from in_t where id not in (" + ints (500, 1, 3) + ")"), "2500");

  // Five of the six statements use an index scan under ;plan simple (matching develop).
  const std::string plan_sql =
	  ";plan simple\n"
	  "select count(*) from in_t where id in (1, 2, 3, 4, 5);\n"
	  "select count(*) from in_t where id in (" + ints (200, 1, 3) + ");\n"
	  "select count(*) from in_t where j in (5, 6, 7, 8);\n"
	  "select count(*) from in_t where id between 1 and 5 or id between 10 and 15 or id in (20, 30, 40);\n"
	  "select count(*) from in_t where s in ('a1', 'A2', 'b3', 'b4');\n"
	  "select count(*) from in_t where (i, j) in ((1, 7), (2, 14), (3, 21), (4, 28));\n";
  const auto pres = R ().csql ({}, plan_sql);
  EXPECT_EQ (pres.status, 0) << pres.output;
  EXPECT_EQ (pres.output.find ("ERROR"), std::string::npos) << pres.output;
  int index_scans = 0;
  for (size_t pos = pres.output.find ("Index scan("); pos != std::string::npos;
       pos = pres.output.find ("Index scan(", pos + 11))
    {
      index_scans++;
    }
  EXPECT_EQ (index_scans, 5) << pres.output;
  EXPECT_EQ (R ().server_pid (), server);
}

// A chain of set operations: each operation lies one level below the next, so the walk goes down a frame per
// operation, and five thousand of them ran out of the stack before the executor refused the chain. The parser
// refuses a chain deeper than max_recursion_sql_depth with the executor's error, and reads the session's value.
TEST_F (FoldLongList, SetOperationChainsStopAtTheRecursionLimit)
{
  auto chain = [] (int n)
  {
    std::string text = "select 0";
    for (int i = 1; i < n; i++)
      {
	text += " union all select " + std::to_string (i);
      }
    return text + " order by 1 desc limit 1";
  };
  const pid_t server = R ().server_pid ();
  driver d;
  const auto connected = d.connect (R ().db, R ().broker_port);
  ASSERT_TRUE (connected) << connected.text ();

  const auto refused = d.sql (chain (5000));
  EXPECT_EQ (refused.code, ER_MAX_RECURSION_SQL_DEPTH) << refused.text ();
  EXPECT_NE (refused.message.find ("maximum allowed nesting level(400)"), std::string::npos) << refused.text ();
  EXPECT_EQ (R ().server_pid (), server) << "the chain ended the server";

  EXPECT_EQ (d.sql (chain (100)).value (), "99");
  ASSERT_TRUE (d.sql ("set system parameters 'max_recursion_sql_depth=50'"));
  EXPECT_EQ (d.sql (chain (51)).value (), "50");
  const auto past = d.sql (chain (52));
  EXPECT_EQ (past.code, ER_MAX_RECURSION_SQL_DEPTH) << past.text ();
  EXPECT_NE (past.message.find ("maximum allowed nesting level(50)"), std::string::npos) << past.text ();
  ASSERT_TRUE (d.sql ("set system parameters 'max_recursion_sql_depth=400'"));
  EXPECT_EQ (R ().server_pid (), server);
}

int
main (int argc, char **argv)
{
  if (getrlimit (RLIMIT_STACK, &saved_stack) != 0)
    {
      return 1;
    }
  server_environment *environment = new server_environment ("flong");
  environment->before_start = [] (root &)
  {
    struct rlimit small = saved_stack;
    small.rlim_cur = SESSION_STACK;
    ASSERT_EQ (setrlimit (RLIMIT_STACK, &small), 0);
  };
  return fold_test::run_all (argc, argv, environment);
}
