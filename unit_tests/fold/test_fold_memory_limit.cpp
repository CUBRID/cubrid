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

// A session's memory against its broker's APPL_SERVER_MAX_SIZE and APPL_SERVER_MAX_SIZE_HARD_LIMIT: broker
// status shows it as PSIZE; over the soft limit a KEEP_CONNECTION=AUTO session gives its client half back at the next
// safe point and its client reconnects into the kept session (an ON session ends, until ON sessions are kept); over the hard limit
// the statement fails with -1433 and its transaction is rolled back. The client is java/MemoryLimit.java, whose
// reconnects are the JDBC driver's.

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  enum { SOFT_AUTO = 0, SOFT_ON = 1, HARD = 2 };

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("MLAUTO", SOFT_AUTO, "SQL_LOG=ON\nKEEP_CONNECTION=AUTO\nAPPL_SERVER_MAX_SIZE=1M\n")
	   + r.broker_section ("MLON", SOFT_ON, "SQL_LOG=ON\nKEEP_CONNECTION=ON\nAPPL_SERVER_MAX_SIZE=1M\n")
	   + r.broker_section ("MLHARD", HARD, "SQL_LOG=ON\nKEEP_CONNECTION=AUTO\nAPPL_SERVER_MAX_SIZE_HARD_LIMIT=2M\n");
  }

  // The client's observations, "name value|...|" and the number of DONE lines.
  std::string scenario (int broker, const std::vector<std::string> &args)
  {
    std::vector<std::string> all = {std::to_string (R ().broker_port + broker), R ().db, "u676"};
    all.insert (all.end (), args.begin (), args.end ());
    std::string line;
    int done = 0;
    for (const auto &l : lines (R ().java_output ("MemoryLimit", all)))
      {
	if (l.rfind ("OBS ", 0) == 0)
	  {
	    line += l.substr (4) + "|";
	  }
	done += l.rfind ("DONE", 0) == 0;
      }
    return line + " " + std::to_string (done);
  }

  // The lines of a broker's SQL logs that contain needle.
  int log_lines (const std::string &broker, const std::string &needle)
  {
    const fs::path dir = R ().dir / "log" / "broker" / "sql_log";
    int count = 0;
    if (fs::exists (dir))
      {
	for (const auto &entry : fs::directory_iterator (dir))
	  {
	    if (entry.path ().filename ().string ().rfind (broker + "_", 0) == 0)
	      {
		for (const auto &l : lines (read_file (entry.path ())))
		  {
		    count += l.find (needle) != std::string::npos;
		  }
	      }
	  }
      }
    return count;
  }
}

class FoldMemoryLimit : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "create user u676; create table t676 (id int primary key, v varchar(20)); "
				    "grant all on t676 to u676; insert into t676 select rownum, 'r' from db_class a, "
				    "db_class b limit 2000;"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

// PSIZE of a session's row is its session memory in KB, no longer 0.
TEST_F (FoldMemoryLimit, PsizeIsTheSessionMemory)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, R ().broker_port + HARD));
  ASSERT_TRUE (d.sql ("select count(*) from db_class"));
  const auto status = R ().run ({"cubrid", "broker", "status"});
  const std::regex row (" +[0-9]+ +[0-9]+ +[0-9]+ +[0-9]+ +([0-9]+) +[A-Z_]+ *");
  int rows = 0;
  for (const auto &l : lines (status.output))
    {
      std::smatch m;
      if (std::regex_match (l, m, row))
	{
	  rows++;
	  EXPECT_GT (std::stol (m[1]), 0) << l;
	  EXPECT_LT (std::stol (m[1]), 64 * 1024) << l;
	}
    }
  EXPECT_EQ (rows, 1) << status.output;
}

// Over APPL_SERVER_MAX_SIZE an AUTO session reclaims where a CAS restarted: the client sees no error, its handle
// prepared before is prepared again by the driver, and its session variable is still there.
TEST_F (FoldMemoryLimit, SoftLimitReclaimsAndKeepsAutoSession)
{
  const std::string line = scenario (SOFT_AUTO, {"soft"});
  EXPECT_EQ (line, "connect OK|errors 0|first 2000|var 676| 1");
  EXPECT_GT (log_lines ("mlauto", "HAS EXCEEDED MAX SIZE (1M)"), 0);
}

// An ON session ends at the reclaim, until ON sessions are kept: no error, but the session variable is gone.
TEST_F (FoldMemoryLimit, SoftLimitEndsOnSession)
{
  const std::string line = scenario (SOFT_ON, {"soft"});
  EXPECT_EQ (line, "connect OK|errors 0|first 2000|var ERR -1070| 1");
  EXPECT_GT (log_lines ("mlon", "HAS EXCEEDED MAX SIZE (1M)"), 0);
}

// Over APPL_SERVER_MAX_SIZE_HARD_LIMIT the statement fails with -1433, the transaction is rolled back, and the next
// statement runs in the same (kept) session.
TEST_F (FoldMemoryLimit, HardLimitStopsStatementAndRollsBack)
{
  const std::string line = scenario (HARD, {"hard", "20000"});
  EXPECT_EQ (line, "connect OK|big ERR -1433|inserted 0|var 676| 1");
  EXPECT_EQ (log_lines ("mlhard", "HAS EXCEEDED HARD LIMIT (2M)"), 1);
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fmem", root::SESSION_PARAMETERS, brokers));
}
