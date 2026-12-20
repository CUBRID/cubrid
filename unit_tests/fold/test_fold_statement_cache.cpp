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

// The statement cache of a driver session (CBRD-28482): a closed statement's compilation is kept
// and taken again when the same text is prepared. In a session inside the server the store belongs
// to the session, and the broker's MAX_CACHED_STMT_COUNT reaches it. The client is the JDBC driver
// (java/StatementCache.java): it prepares, executes and closes the same text N times.

#include "fold_test_env.hpp"

#include <set>

using namespace fold_test;

namespace
{
  const int N = 600;

  root &R ()
  {
    return server_environment::instance ();
  }

  enum { CACHE = 0, NO_CACHE = 1, AUTO = 2 };

  std::string brokers (const root &r)
  {
    const char *two = "MIN_NUM_APPL_SERVER=2\nMAX_NUM_APPL_SERVER=2\n";
    return r.broker_section ("SC", CACHE, two)
	   + r.broker_section ("SCOFF", NO_CACHE, std::string (two) + "MAX_CACHED_STMT_COUNT=0\n")
	   + r.broker_section ("SCAUTO", AUTO, "MIN_NUM_APPL_SERVER=1\nMAX_NUM_APPL_SERVER=1\nKEEP_CONNECTION=AUTO\n");
  }

  // The last line the client prints for `mode`.
  std::string jdbc (int broker, const std::string &mode, const std::vector<std::string> &more = {})
  {
    std::vector<std::string> args = {std::to_string (R ().broker_port + broker), R ().db, mode, std::to_string (N)};
    args.insert (args.end (), more.begin (), more.end ());
    const auto all = lines (R ().java_output ("StatementCache", args));
    return all.empty () ? "" : all.back ();
  }

  // The loop's line, and in `lookups` the plan cache lookups the server counted while it ran (the
  // server counts only while a statdump watches, so one runs beside the loop).
  std::string watched_loop (int broker, long &lookups)
  {
    std::string out;
    const pid_t watcher = R ().spawn ({"cubrid", "statdump", "-i", "1", "-c", R ().db}, out, "", 120);
    usleep (2000 * 1000);
    const std::string line = jdbc (broker, "loop");
    usleep (3000 * 1000);
    kill (watcher, SIGTERM);
    root::wait (watcher);
    lookups = 0;
    for (const auto &l : matching_lines (read_file (out), "Num_plan_cache_lookup += +[0-9]+.*"))
      {
	lookups = std::stol (l.substr (l.find ('=') + 1));
      }
    return line;
  }

  std::set<std::string> distinct (const std::string &list, char separator)
  {
    std::set<std::string> values;
    std::istringstream stream (list);
    for (std::string value; std::getline (stream, value, separator);)
      {
	values.insert (value);
      }
    return values;
  }
}

class FoldStatementCache : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "CREATE TABLE m664t (a INT); INSERT INTO m664t VALUES (0), (1), (2); "
				    "CREATE TABLE m664d (a INT); INSERT INTO m664d VALUES (1), (2)"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

// N prepares of one text: with the cache the server looks its plan cache up less than half as
// often as with MAX_CACHED_STMT_COUNT=0, and both answer the same.
TEST_F (FoldStatementCache, RepeatedPrepareSkipsPlanCacheLookups)
{
  long on = 0, off = 0;
  const std::string with_cache = watched_loop (CACHE, on);
  const std::string without = watched_loop (NO_CACHE, off);
  EXPECT_EQ (with_cache, without);
  EXPECT_EQ (with_cache.rfind ("LOOP sum=", 0), 0u) << with_cache;
  EXPECT_GT (on, 0);
  EXPECT_LT (on * 2, off);
  EXPECT_GE (off, N);
}

// Another session's ALTER between the prepares: the next prepare describes the new columns.
TEST_F (FoldStatementCache, OtherSessionsDdlIsSeenByNextPrepare)
{
  const std::string line = jdbc (CACHE, "ddl");
  EXPECT_EQ (line.rfind ("DDL cols=1,2,1 ", 0), 0u) << line;
}

TEST_F (FoldStatementCache, TwoSessionsPrepareSameTextAroundDdl)
{
  const std::string line = jdbc (CACHE, "two");
  ASSERT_EQ (line.rfind ("TWO sum=", 0), 0u) << line;
  const auto bar = line.find (" | ");
  ASSERT_NE (bar, std::string::npos) << line;
  EXPECT_EQ (line.substr (4, bar - 4), line.substr (bar + 3)) << line;
}

// A session with kept compilations yields its slot and is resumed on another thread: the same
// answers and its session variable.
TEST_F (FoldStatementCache, KeptCompilationsSurviveResume)
{
  const std::string line = jdbc (CACHE, "auto", {std::to_string (R ().broker_port + AUTO)});
  const std::string head = "AUTO sums=", tail = " var=7";
  ASSERT_EQ (line.rfind (head, 0), 0u) << line;
  ASSERT_GE (line.size (), head.size () + tail.size ()) << line;
  ASSERT_EQ (line.substr (line.size () - tail.size ()), tail) << line;
  EXPECT_EQ (distinct (line.substr (head.size (), line.size () - head.size () - tail.size ()), ',').size (), 1u) << line;
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fstmt", root::SESSION_PARAMETERS, brokers));
}
