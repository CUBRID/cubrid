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
// KILL TRANSACTION reaches a driver session: the statement it runs ends with the interrupt, whether the
// session thread sleeps in it, waits for a row lock in it, or is idle inside its transaction. No
// connection worker closes a session's connection, so the kill itself raises the interrupt and wakes
// the thread. The threads of the sessions and of their adoption have names of their own.

#include "fold_test_cci.hpp"

#include <atomic>
#include <thread>

using namespace fold_test;

namespace
{
  typedef std::chrono::steady_clock clock_type;

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("KILL", 0);
  }

  double seconds_since (clock_type::time_point from)
  {
    return std::chrono::duration<double> (clock_type::now () - from).count ();
  }

  void sql (const std::string &statements)
  {
    const auto r = R ().csql ({"-c", statements}, "");
    ASSERT_EQ (r.status, 0) << r.output;
  }

  // The highest transaction index of a session of the broker KILL ("N(ACTIVE) ... kill_cub_cas_<n>" in cubrid
  // tranlist, the name of the CAS process it stands in for) whose columns after the program name match `after`, or
  // -1. A freed index is given out again first, so the highest index is the test's session only while no other
  // session of the broker is connected.
  int session_transaction (const std::string &after = ".*")
  {
    int last = -1;
    for (const auto &row : matching_lines (R ().run ({"cubrid", "tranlist", R ().db}).output,
					   " *[0-9]+\\(.* kill_cub_cas_[0-9]+" + after))
      {
	last = std::max (last, atoi (row.c_str ()));
      }
    return last;
  }

  // A statement of a driver session on a thread of this process: what it returned and when.
  struct statement
  {
    driver d;
    std::thread runner;
    std::atomic<bool> done {false};
    cci_outcome outcome;
    clock_type::time_point ended;

    bool open (const std::string &before)
    {
      return d.connect (R ().db, R ().broker_port) && d.autocommit (false) && (before.empty () || d.sql (before));
    }

    void run (const std::string &text)
    {
      runner = std::thread ([this, text]
      {
	outcome = d.sql (text);
	ended = clock_type::now ();
	done = true;
      });
    }

    // Waits for the statement; false when it has not ended by the deadline.
    bool ends_within (double seconds)
    {
      const auto from = clock_type::now ();
      while (!done && seconds_since (from) < seconds)
	{
	  usleep (10 * 1000);
	}
      return done;
    }

    ~statement ()
    {
      if (runner.joinable ())
	{
	  runner.join ();
	}
    }
  };

  template <typename Pred>
  bool wait_until (double seconds, Pred done)
  {
    const auto from = clock_type::now ();
    while (seconds_since (from) < seconds)
      {
	if (done ())
	  {
	    return true;
	  }
	usleep (50 * 1000);
      }
    return done ();
  }

  // Kills a session's transaction; the time of the kill.
  clock_type::time_point kill_session (int index)
  {
    const auto at = clock_type::now ();
    const auto killed = R ().csql ({"-c", "kill transaction " + std::to_string (index)}, "");
    EXPECT_EQ (killed.status, 0) << killed.output;
    EXPECT_NE (killed.output.find ("1 transaction killed"), std::string::npos) << killed.output;
    return at;
  }
}

class FoldKillTransaction : public ::testing::Test
{
  protected:
    void SetUp () override
    {
      ASSERT_NO_FATAL_FAILURE (sql ("drop table if exists t; create table t (id int primary key, v int);"
				    " insert into t values (1, 0), (2, 0);"));
    }
};

// A session asleep in SLEEP for 30 seconds ends its statement with the interrupt soon after the kill.
TEST_F (FoldKillTransaction, KillEndsSleepingStatement)
{
  statement s;
  ASSERT_TRUE (s.open (""));
  s.run ("select sleep (30) from db_root");
  int index = -1;
  ASSERT_TRUE (wait_until (15.0, [&index] { index = session_transaction (); return index > 0; }));
  const auto killed_at = kill_session (index);
  ASSERT_TRUE (s.ends_within (10)) << "the statement sleeps on after the kill";
  EXPECT_LT (std::chrono::duration<double> (s.ended - killed_at).count (), 5.0);
  EXPECT_LT (s.outcome.code, 0) << s.outcome.message;
  EXPECT_NE (s.outcome.message.find ("interrupted"), std::string::npos) << s.outcome.message;
}

// A session that waits for a row lock does not get the lock after the kill: its statement ends with the interrupt.
TEST_F (FoldKillTransaction, KillEndsStatementWaitingForRowLock)
{
  // the waiter connects first: the holder's index is then the higher one, which a pick by index would kill
  statement s;
  ASSERT_TRUE (s.open ("set transaction lock timeout 15"));	// a statement the kill passes by ends by itself
  std::string holder_file;
  int holder_fd = -1;
  const pid_t holder = R ().spawn_piped ({"csql", "-u", "dba", "--no-auto-commit", R ().db}, holder_file, holder_fd);
  const std::string hold = "update t set v = 1 where id = 1;\n";
  ASSERT_EQ (write (holder_fd, hold.data (), hold.size ()), (ssize_t) hold.size ());
  ASSERT_TRUE (wait_until (20.0, [&holder_file]
  {
    return read_file (holder_file).find ("1 row affected") != std::string::npos;
  })) << "holder did not lock row 1:\n" << read_file (holder_file);

  s.run ("update t set v = 2 where id = 1");
  int index = -1;
  ASSERT_TRUE (wait_until (15.0, [&index]
  {
    // the waiter is the session whose "Wait for lock holder" column (after the query and tran times) is not -1
    index = session_transaction (" +[^ ]+ +[^ ]+ +[0-9].*");
    return index > 0;
  })) << "waiter did not block on row 1:\n" << R ().run ({"cubrid", "tranlist", R ().db}).output;
  const auto killed_at = kill_session (index);
  ASSERT_TRUE (s.ends_within (10)) << "the statement waits on after the kill";
  EXPECT_LT (std::chrono::duration<double> (s.ended - killed_at).count (), 5.0);
  EXPECT_LT (s.outcome.code, 0) << "the killed statement got the row";

  const std::string release = "rollback;\n";
  EXPECT_EQ (write (holder_fd, release.data (), release.size ()), (ssize_t) release.size ());
  close (holder_fd);
  root::wait (holder);
  const auto rows = R ().csql ({"-c", "select 'v=' || v from t where id = 1"}, "");
  EXPECT_NE (rows.output.find ("v=0"), std::string::npos) << rows.output;
}

// A session idle inside its transaction gives its row back when it is killed.
TEST_F (FoldKillTransaction, KillOfIdleSessionReleasesItsRow)
{
  statement s;
  ASSERT_TRUE (s.open ("update t set v = 7 where id = 2"));
  const int index = session_transaction ();
  ASSERT_GT (index, 0);
  kill_session (index);
  const auto from = clock_type::now ();
  ASSERT_NO_FATAL_FAILURE (sql ("update t set v = 8 where id = 2"));
  EXPECT_LT (seconds_since (from), 5.0);
  const auto rows = R ().csql ({"-c", "select 'v=' || v from t where id = 2"}, "");
  EXPECT_NE (rows.output.find ("v=8"), std::string::npos) << rows.output;
}

// The transaction table names a session as develop named its client: a thin csql "csql", a driver's session of the
// broker KILL "kill_cub_cas_<n>", the CAS process it stands in for. So killtran --kill-program-name=csql ends the
// csql's statement, and not the driver's.
TEST_F (FoldKillTransaction, TransactionsNameTheirClients)
{
  statement s;
  ASSERT_TRUE (s.open (""));
  s.run ("select sleep (30) from db_root");
  std::string out, rows;
  const pid_t csql = R ().spawn ({"csql", "-u", "dba", "-c", "select sleep (30) from db_root", R ().db}, out);
  EXPECT_TRUE (wait_until (15.0, [&rows]
  {
    rows = R ().run ({"cubrid", "tranlist", R ().db}).output;
    return matching_lines (rows, " *[0-9]+\\(.*sleep.*").size () == 2;
  })) << rows;
  EXPECT_EQ (matching_lines (rows, " *[0-9]+\\(ACTIVE\\) +DBA +[^ ]+ +[0-9]+ +csql .*sleep.*").size (), 1u) << rows;
  EXPECT_EQ (matching_lines (rows, " *[0-9]+\\(ACTIVE\\) +DBA +[^ ]+ +[0-9]+ +kill_cub_cas_[0-9]+ .*sleep.*").size (), 1u)
      << rows;
  const auto killed = R ().run ({"cubrid", "killtran", "--kill-program-name=csql", "--force", R ().db});
  EXPECT_EQ (killed.status, 0) << killed.output;
  EXPECT_EQ (root::wait (csql), 1);
  EXPECT_NE (read_file (out).find ("Has been interrupted."), std::string::npos) << read_file (out);
  EXPECT_FALSE (s.done) << "the kill of the csql ended the driver's statement";
  const int index = session_transaction ();
  ASSERT_GT (index, 0) << R ().run ({"cubrid", "tranlist", R ().db}).output;
  kill_session (index);
  EXPECT_TRUE (s.ends_within (10));
}

// ps -L tells a session's thread, the adoption's accept thread and a broker's channel thread from the rest.
TEST_F (FoldKillTransaction, SessionAndAdoptionThreadsAreNamed)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, R ().broker_port));
  ASSERT_TRUE (d.sql ("select 1 from db_root"));
  std::vector<std::string> names;
  for (const auto &task : fs::directory_iterator ("/proc/" + std::to_string (R ().server_pid ()) + "/task"))
    {
      names.push_back (read_file (task.path () / "comm"));
    }
  for (const std::string name :
       {"session\n", "adoption-accept\n", "adoption-chan\n"
       })
    {
      EXPECT_NE (std::find (names.begin (), names.end (), name), names.end ()) << name;
    }
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fkill", std::string (root::SESSION_PARAMETERS),
			     brokers));
}
