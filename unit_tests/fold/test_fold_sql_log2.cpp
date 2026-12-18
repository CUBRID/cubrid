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

// The broker's SQL_LOG2 (the query plan log) of a driver connection: a CAS opened query/<broker>.<its number>.<time>.<n>
// under the SQL log directory when its client connected, wrote the plan of every statement it executed there, named
// the file in its SQL log when the client left, and took a SQL_LOG2 value broker_changer gave at the end of a
// transaction. A session of the server does the same with its own file. A case compares the names of those files,
// their text and the SQL log lines after each disconnect with golden/sql_log2/ (fold_test_golden.hpp), which a main
// line install wrote (FOLD_TEST_GOLDEN_BASELINE=golden) with its plan log path fixed: it joined the SQL log directory
// with the absolute plan log directory and opened nothing.
// Brokers: PLAN (SQL_LOG2=1 from its start) and LATER (SQL_LOG2=0, turned on and off by broker_changer).

#include "fold_test_cci.hpp"
#include "fold_test_golden.hpp"

using namespace fold_test;

namespace
{
  const char *SUITE = "sql_log2";
  enum { PLAN = 0, LATER = 1 };

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("FPLAN", PLAN, "SQL_LOG=ON\nSQL_LOG2=1\n")
	   + r.broker_section ("FLATER", LATER, "SQL_LOG=ON\nSQL_LOG2=0\n");
  }

  int port (int broker)
  {
    return R ().broker_port + broker;
  }

  fs::path sql_log_dir ()
  {
    return R ().dir / "log" / "broker" / "sql_log";
  }

  // The plan log files of `broker` (query/<broker>.<n>.<time>.<n> under the SQL log directory), by name.
  std::vector<fs::path> plan_logs (const std::string &broker)
  {
    std::vector<fs::path> files;
    if (fs::exists (sql_log_dir () / "query"))
      {
	for (const auto &entry : fs::directory_iterator (sql_log_dir () / "query"))
	  {
	    if (entry.path ().filename ().string ().rfind (broker + ".", 0) == 0)
	      {
		files.push_back (entry.path ());
	      }
	  }
      }
    std::sort (files.begin (), files.end ());
    return files;
  }

  // The names of the plan log files, then the text of each.
  void compare_plan_logs (const std::string &name, const std::string &broker)
  {
    std::string names, text;
    for (const auto &file : plan_logs (broker))
      {
	names += file.filename ().string () + "\n";
	text += "== " + file.filename ().string () + "\n" + read_file (file);
      }
    golden::compare (SUITE, name + ".files", golden::normalize (R (), names));
    golden::compare (SUITE, name + ".plan", golden::normalize (R (), text));
  }

  // The two lines of the broker's SQL logs after each "disconnect": the plan log file the session wrote (an empty line
  // when it wrote none) and its idle state.
  void compare_sql_log_lines (const std::string &name, const std::string &broker)
  {
    std::string named;
    if (fs::exists (sql_log_dir ()))
      {
	std::vector<fs::path> logs;
	for (const auto &entry : fs::directory_iterator (sql_log_dir ()))
	  {
	    const std::string file = entry.path ().filename ().string ();
	    if (file.rfind (broker + "_", 0) == 0 && file.find (".sql.log") != std::string::npos)
	      {
		logs.push_back (entry.path ());
	      }
	  }
	std::sort (logs.begin (), logs.end ());
	for (const auto &log : logs)
	  {
	    const std::vector<std::string> text = lines (read_file (log));
	    for (size_t i = 0; i < text.size (); i++)
	      {
		if (text[i].find ("disconnect") != std::string::npos)
		  {
		    for (size_t j = i + 1; j < text.size () && j <= i + 2; j++)
		      {
			named += text[j] + "\n";
		      }
		  }
	      }
	  }
      }
    golden::compare (SUITE, name + ".sqllog", golden::normalize (R (), named));
  }

  // Waits until the session's SQL log has its last line (a CAS wrote it after its reply to the close).
  void wait_closed (const std::string &broker, int sessions = 1)
  {
    for (int i = 0; i < 100; i++)
      {
	int closed = 0;
	for (int index = 1; index <= sessions; index++)
	  {
	    closed += read_file (sql_log_dir () / (broker + "_" + std::to_string (index) + ".sql.log")).find ("disconnect")
		      != std::string::npos;
	  }
	if (closed == sessions)
	  {
	    break;
	  }
	usleep (100 * 1000);
      }
    usleep (500 * 1000);	// the lines a CAS writes after "disconnect"
  }

  void change (const std::string &value)
  {
    const auto changed = R ().run ({"broker_changer", "FLATER", "SQL_LOG2", value});
    EXPECT_EQ (changed.status, 0) << changed.output;
  }
}

class FoldSqlLog2 : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "CREATE TABLE p2t (a INT PRIMARY KEY, b INT); CREATE INDEX p2t_b ON p2t (b); "
				    "INSERT INTO p2t SELECT ROWNUM, MOD (ROWNUM, 13) FROM db_class x, db_class y LIMIT 300"},
				   "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

// SQL_LOG2=1: the session's file is there from its connect, holds the plan of each statement it executed, and is
// named in its SQL log when it disconnects.
TEST_F (FoldSqlLog2, SessionWritesPlanOfEachStatement)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (PLAN)));
  ASSERT_TRUE (d.sql ("SELECT 7101 FROM db_root"));
  EXPECT_EQ (plan_logs ("fplan").size (), 1u) << "no plan log file while the session is connected";
  ASSERT_TRUE (d.sql ("SELECT a, b FROM p2t WHERE b = 7 AND a > 100 ORDER BY a"));
  ASSERT_TRUE (d.sql ("SELECT /*+ RECOMPILE */ COUNT (*) FROM p2t x, p2t y WHERE x.a = y.b AND y.a < ?", {"50"}));
  ASSERT_TRUE (d.sql ("UPDATE p2t SET b = b WHERE a = 7102"));
  d.disconnect ();
  wait_closed ("fplan");
  compare_plan_logs ("session", "fplan");
  compare_sql_log_lines ("session", "fplan");
}

// Two sessions at once write two files, each the plans of its own statements.
TEST_F (FoldSqlLog2, TwoSessionsWriteTwoFiles)
{
  driver one, two;
  ASSERT_TRUE (one.connect (R ().db, port (PLAN)));
  ASSERT_TRUE (two.connect (R ().db, port (PLAN)));
  ASSERT_TRUE (one.sql ("SELECT a FROM p2t WHERE a = 7201"));
  ASSERT_TRUE (two.sql ("SELECT b FROM p2t WHERE b = 7202"));
  ASSERT_TRUE (one.sql ("SELECT a FROM p2t WHERE a = 7203"));
  one.disconnect ();
  two.disconnect ();
  wait_closed ("fplan", 2);
  compare_plan_logs ("two", "fplan");
  compare_sql_log_lines ("two", "fplan");
}

// broker_changer SQL_LOG2 reaches a connected session at the end of its next transaction: no file before, the
// statements after that end in the file; 0 stops the writing at a transaction end, and 1 again writes into the same
// file.
TEST_F (FoldSqlLog2, BrokerChangerTurnsPlanLogOnAndOff)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (LATER)));
  ASSERT_TRUE (d.sql ("SELECT a FROM p2t WHERE a = 7301"));
  EXPECT_TRUE (plan_logs ("flater").empty ());
  change ("1");
  ASSERT_TRUE (d.sql ("SELECT a FROM p2t WHERE a = 7302"));
  ASSERT_TRUE (d.sql ("SELECT a FROM p2t WHERE a = 7303"));
  change ("0");
  ASSERT_TRUE (d.sql ("SELECT a FROM p2t WHERE a = 7304"));
  ASSERT_TRUE (d.sql ("SELECT a FROM p2t WHERE a = 7305"));
  change ("1");
  ASSERT_TRUE (d.sql ("SELECT a FROM p2t WHERE a = 7306"));
  ASSERT_TRUE (d.sql ("SELECT a FROM p2t WHERE a = 7307"));
  d.disconnect ();
  wait_closed ("flater");
  compare_plan_logs ("changer", "flater");
  compare_sql_log_lines ("changer", "flater");
}

int
main (int argc, char **argv)
{
  // no XASL cache: a statement is compiled when it executes, so its plan goes into the file (with a cache, a CAS
  // compiled at prepare and wrote only the compile and execute lines)
  auto *environment = new server_environment ("fpl2",
      std::string (root::SESSION_PARAMETERS) + "max_plan_cache_entries=-1\n",
      brokers);
  // the directory an install has for the plan logs (log/broker/sql_log/query), which a root makes its own
  environment->before_start = [] (root &r)
  {
    fs::create_directories (r.dir / "log" / "broker" / "sql_log" / "query");
  };
  return fold_test::run_all (argc, argv, environment);
}
