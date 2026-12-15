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
