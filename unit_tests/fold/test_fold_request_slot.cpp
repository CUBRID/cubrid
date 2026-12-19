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

// A session inside the server holds one of the request pool's concurrency slots while it runs
// (max_request_concurrency=2 here), and gives it back while it sleeps. So statements beyond the slots are not held
// up by the sleeping ones. (A lock waiter and a session waiting for the PL server are not tested here: the pool
// also adds a slot for a request that has waited 50 ms, so a test of statements cannot tell a waiter that keeps
// its slot from one that lends it. The lending itself is in tla_paths, the slot spec's paths.)

#include "fold_test_env.hpp"

#include <sched.h>

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  // A csql statement of the user u_sleep in the background.
  struct statement
  {
    pid_t pid = -1;
    std::string file;

    explicit statement (const std::string &sql)
    {
      pid = R ().spawn ({"csql", "-u", "u_sleep", "-c", sql, R ().db}, file);
    }

  };

  long statistic (const std::string &name)
  {
    for (const auto &line : lines (R ().run ({"cubrid", "statdump", R ().db}).output))
      {
	const size_t at = line.find ("Num_request_" + name + " ");
	if (at != std::string::npos)
	  {
	    return atol (line.c_str () + line.find ('=') + 1);
	  }
      }
    ADD_FAILURE () << "no statistic " << name;
    return -1;
  }

}

class FoldRequestSlot : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      ASSERT_EQ (R ().csql ({"-c", "create table t (id int primary key, v int); insert into t values (1,0),(2,0),(3,0); "
			     "create user u_sleep; grant select on t to u_sleep"}, "").status, 0);
    }
};

// Six statements that sleep on two slots: all six sleep in the server at once, a new statement runs while they
// sleep, and the pool is back at two slots once they end. No wall time is measured: the sleepers sleep until the
// test kills their transactions, so a statement held up by them would end only after one of them did.
TEST_F (FoldRequestSlot, SleepingStatementsHoldUpNobody)
{
  std::vector<statement> sleepers;
  for (int i = 0; i < 6; i++)
    {
      sleepers.emplace_back ("select sleep(v+60) from dba.t where id=2");
    }
  // a sleeper waiting for another's slot holds none, so the six are busy at once only when none waits
  EXPECT_TRUE (wait_for ([] { return statistic ("concurrency_busy") >= 6; }, 30));
  EXPECT_GE (statistic ("concurrency_total"), 6);
  EXPECT_EQ (R ().csql ({"-c", "select 1"}, "").status, 0);
  for (auto &s : sleepers)
    {
      EXPECT_TRUE (root::running (s.pid)) << read_file (s.file);
    }
  // the kill interrupts the sleeps (csql -c has no SIGINT handler: a signal ends csql, not its statement); tranlist
  // names the database user, killtran's --kill-user-name the OS login
  std::string indexes;
  for (const auto &line : lines (R ().run ({"cubrid", "tranlist", R ().db}).output))
    {
      if (line.find (" U_SLEEP ") != std::string::npos)
	{
	  indexes += (indexes.empty () ? "" : ",") + std::to_string (atoi (line.c_str ()));
	}
    }
  EXPECT_EQ (std::count (indexes.begin (), indexes.end (), ','), 5) << indexes;
  const auto killed = R ().run ({"cubrid", "killtran", "--kill-transaction-index=" + indexes, "--force", R ().db});
  EXPECT_EQ (killed.status, 0) << killed.output;
  for (auto &s : sleepers)
    {
      root::wait (s.pid);
    }
  EXPECT_TRUE (wait_for ([] { return statistic ("concurrency_total") == 2; }, 30));
}

// max_request_concurrency may not be below the number of CPUs the server sees: the server (and what it starts)
// is started on two of this process's CPUs; the statements of the tests run on all of them.
class two_cpu_server : public server_environment
{
  public:
    using server_environment::server_environment;

    void SetUp () override
    {
      cpu_set_t all, two;
      ASSERT_EQ (sched_getaffinity (0, sizeof (all), &all), 0);
      CPU_ZERO (&two);
      for (int cpu = 0, taken = 0; cpu < CPU_SETSIZE && taken < 2; cpu++)
	{
	  if (CPU_ISSET (cpu, &all))
	    {
	      CPU_SET (cpu, &two);
	      taken++;
	    }
	}
      ASSERT_EQ (sched_setaffinity (0, sizeof (two), &two), 0);
      server_environment::SetUp ();
      ASSERT_EQ (sched_setaffinity (0, sizeof (all), &all), 0);
    }
};

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new two_cpu_server ("fslot",
			     "max_request_concurrency=2\nstored_procedure=yes\n"));
}
