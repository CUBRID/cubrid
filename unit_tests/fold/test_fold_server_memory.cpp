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

// The server memory limit (max_server_memory_size, #676): the server runs over a limit below its RSS from its start,
// so a session outside the DBA group neither connects nor starts a statement (-1434), while a DBA session runs, and
// commit is never refused. The client is java/MemoryLimit.java.

#include "fold_test_env.hpp"

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("SMEM", 0, "KEEP_CONNECTION=AUTO\n");
  }

  std::string scenario (const std::string &user, const std::string &mode)
  {
    std::string line;
    int done = 0;
    for (const auto &l : lines (R ().java_output ("MemoryLimit", {std::to_string (R ().broker_port), R ().db, user, mode})))
      {
	if (l.rfind ("OBS ", 0) == 0)
	  {
	    line += l.substr (4) + "|";
	  }
	done += l.rfind ("DONE", 0) == 0;
      }
    return line + " " + std::to_string (done);
  }
}

class FoldServerMemory : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "create user u676; create table t676 (id int primary key, v varchar(20)); "
				    "grant all on t676 to u676;"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

TEST_F (FoldServerMemory, NonDbaConnectionIsRefused)
{
  EXPECT_EQ (scenario ("u676", "refuse"), "connect ERR -1434| 1");
}

TEST_F (FoldServerMemory, DbaSessionRunsAtTheLimit)
{
  EXPECT_EQ (scenario ("dba", "refuse"), "connect OK|execute OK|commit OK| 1");
}

// A session that became a user outside the DBA group (login (), which rolls back what the DBA did) starts no
// statement, and its commit is not refused.
TEST_F (FoldServerMemory, NonDbaSessionCommitsButStartsNoStatement)
{
  EXPECT_EQ (scenario ("dba", "switch"), "connect OK|execute ERR -1434|commit OK| 1");
}

int
main (int argc, char **argv)
{
  // the fixed areas are 20M: the server starts, and its RSS is over 24M from then on
  return fold_test::run_all (argc, argv, new server_environment ("fsmem", std::string (root::SESSION_PARAMETERS)
							       + "data_buffer_size=16M\nlog_buffer_size=4M\n"
							       "max_server_memory_size=24M\n", brokers));
}
