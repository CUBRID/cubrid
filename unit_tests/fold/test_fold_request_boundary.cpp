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

// The end of a session's request does what the end of a wire request does: it wakes the lock waiters
// a rollback to a savepoint left behind (also at the end of a nested request, a PL/CSQL procedure's
// statement), a next statement waits with the whole lock timeout again, the request is counted, and
// SHOW THREADS names the request a session runs.

#include "fold_test_env.hpp"

using namespace fold_test;

namespace
{
  typedef std::chrono::steady_clock clock_type;

  root &R ()
  {
    return server_environment::instance ();
  }

  double seconds_since (clock_type::time_point from)
  {
    return std::chrono::duration<double> (clock_type::now () - from).count ();
  }

  // A csql session fed by this process.
  struct session
  {
    pid_t pid = -1;
    int fd = -1;
    std::string file;

    session ()
    {
      pid = R ().spawn_piped ({"csql", "-u", "dba", "--no-auto-commit", R ().db}, file, fd);
    }

    void say (const std::string &statements)
    {
      EXPECT_EQ (write (fd, statements.data (), statements.size ()), (ssize_t) statements.size ());
    }

    std::string end ()
    {
      if (pid > 0)
	{
	  close (fd);
	  root::wait (pid);
	  pid = -1;
	}
      return read_file (file) + read_file (file + ".err");
    }

    ~session ()
    {
      end ();
    }
  };

  void sql (const std::string &statements)
  {
    const auto r = R ().csql ({"-c", statements}, "");
    ASSERT_EQ (r.status, 0) << r.output;
  }

  std::string value_of_row (int id)
  {
    const auto r = R ().run ({"csql", "-u", "dba", "-l", "-c", "select v from t where id = " + std::to_string (id), R ().db});
    const size_t at = r.output.find ("v: ");
    return at == std::string::npos ? r.output : r.output.substr (at + 3, r.output.find ('\n', at) - at - 3);
  }

  // The words of the SHOW THREADS rows of user transactions: {Tran_index, Status, Request}.
  std::vector<std::vector<std::string>> user_threads ()
  {
    std::vector<std::vector<std::string>> rows;
    for (const auto &line : lines (R ().csql ({"-c", "show threads"}, "").output))
      {
	std::istringstream fields (line);
	std::vector<std::string> words;
	for (std::string word; fields >> word;)
	  {
	    words.push_back (word);
	  }
	if (words.size () >= 8 && words[3].find_first_not_of ("0123456789") == std::string::npos
	    && atoi (words[3].c_str ()) > 0)
	  {
	    rows.push_back ({words[3], words[5], words[7]});
	  }
      }
    return rows;
  }

  int threads_with (const std::vector<std::vector<std::string>> &rows, const std::string &status,
		    const std::string &request)
  {
    int count = 0;
    for (const auto &row : rows)
      {
	count += row[1] == "'" + status + "'" && row[2] == request;
      }
    return count;
  }
}

class FoldRequestBoundary : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      sql ("create table t (id int primary key, v int); insert into t values (1,0),(2,0),(3,0)");
    }

    void SetUp () override
    {
      sql ("update t set v=0");
    }
};

// A takes row 1 after a savepoint and rolls back to it; B, waiting for row 1, goes on at the end of
// A's next row write and not at A's commit.
TEST_F (FoldRequestBoundary, WaiterWakesAtEndOfNextRequest)
{
  session a;
  a.say ("savepoint sp1;\nupdate t set v=v+1 where id=1;\n");
  sleep (1);
  std::string file;
  const pid_t b = R ().spawn ({"csql", "-u", "dba", "-c", "update t set v=v+10 where id=1", R ().db}, file);
  sleep (1);
  const auto released = clock_type::now ();
  a.say ("rollback to savepoint sp1;\nupdate t set v=v+1 where id=2;\n");
  EXPECT_EQ (root::wait (b), 0);
  EXPECT_LT (seconds_since (released), 2.5);	// A has not committed
  EXPECT_NE (read_file (file).find ("1 row affected"), std::string::npos) << read_file (file);
  a.say ("commit;\n");
  EXPECT_EQ (a.end ().find ("ERROR"), std::string::npos);
  EXPECT_EQ (value_of_row (1), "10");
  EXPECT_EQ (value_of_row (2), "1");
}

// B waited three seconds for A in one statement; its next statement waits for A with the whole lock
// timeout (4 seconds) again, not with what the first one left.
TEST_F (FoldRequestBoundary, NextStatementWaitsWholeLockTimeout)
{
  session a;
  a.say ("savepoint sp1;\nupdate t set v=v+1 where id=1;\n");
  sleep (1);
  const auto started = clock_type::now ();
  session b;
  b.say ("set transaction lock timeout 4;\nupdate t set v=v+10 where id=1;\nupdate t set v=v+10 where id=2;\nrollback;\n");
  sleep (3);
  a.say ("rollback to savepoint sp1;\nupdate t set v=v+1 where id=2;\n");
  const std::string said = b.end ();
  EXPECT_GE (seconds_since (started), 6.0) << said;
  EXPECT_NE (lower (said).find ("timed out"), std::string::npos) << said;
  a.say ("commit;\n");
}

// As the first test, but A's second row write is the UPDATE of a PL/CSQL procedure that then spins
// for seconds: B goes on at the end of that nested request, not at the end of A's statement.
TEST_F (FoldRequestBoundary, WaiterWakesAtEndOfNestedRequest)
{
  sql ("create or replace procedure spin_after_update(n int) as x int := 0; "
       "begin update t set v=v+1 where id=2; for i in 1..n loop x := x + 1; end loop; end;");
  const auto alone = clock_type::now ();
  sql ("call spin_after_update(500000000)");
  const double spin = seconds_since (alone);
  ASSERT_GE (spin, 3.0) << "the procedure must run long enough to tell";
  sql ("update t set v=0");

  session a;
  a.say ("savepoint sp1;\nupdate t set v=v+1 where id=1;\n");
  sleep (1);
  std::string file;
  const pid_t b = R ().spawn ({"csql", "-u", "dba", "-c", "update t set v=v+10 where id=1", R ().db}, file);
  sleep (1);
  const auto released = clock_type::now ();
  a.say ("rollback to savepoint sp1;\ncall spin_after_update(500000000);\ncommit;\n");
  EXPECT_EQ (root::wait (b), 0);
  EXPECT_LT (seconds_since (released), spin / 2);
  EXPECT_EQ (a.end ().find ("ERROR"), std::string::npos);
}

// The statements of a session are counted as requests (the counter moves while a statdump watches).
TEST_F (FoldRequestBoundary, StatementsAreCountedAsRequests)
{
  std::string file;
  const pid_t watch = R ().spawn ({"cubrid", "statdump", "-i", "1", "-c", R ().db}, file);
  const auto last = [&file]
  {
    const std::string text = read_file (file);
    const size_t at = text.rfind ("Num_network_requests ");
    return at == std::string::npos ? 0L : atol (text.c_str () + text.find ('=', at) + 1);
  };
  sleep (3);
  const long n0 = last ();
  sleep (3);
  const long n1 = last ();
  std::string twenty;
  for (int i = 1; i <= 20; i++)
    {
      twenty += "select " + std::to_string (i) + ";\n";
    }
  EXPECT_EQ (R ().csql ({}, twenty).status, 0);
  sleep (3);
  const long n2 = last ();
  kill (watch, SIGTERM);
  root::wait (watch);
  EXPECT_GE ((n2 - n1) - (n1 - n0), 20) << n0 << " " << n1 << " " << n2;
}

// SHOW THREADS names the request of a running session and tells it from an idle one.
TEST_F (FoldRequestBoundary, ShowThreadsNamesRequestOfSession)
{
  session idle;
  idle.say ("select 1;\n");
  std::string file;
  const pid_t sleeper = R ().spawn ({"csql", "-u", "dba", "-c", "select sleep(v+4) from t where id=1", R ().db}, file);
  sleep (2);
  const auto rows = user_threads ();
  EXPECT_EQ (threads_with (rows, "WAIT", "'QM_QUERY_EXECUTE'"), 1);	// the sleeping statement
  EXPECT_EQ (threads_with (rows, "RUN", "'QM_QUERY_EXECUTE'"), 1);	// the session that runs SHOW THREADS
  EXPECT_EQ (threads_with (rows, "RUN", "NULL"), 0);	// the idle session is not a running thread
  root::wait (sleeper);
}

// The private heap of a session's thread is cleared at the end of each request: after 2000 statements and a
// GROUP BY over 100000 rows of 200 bytes it is no larger than after the first statement. (The server writes the
// heap's size at each request end where CUBRID_UNIT_TEST_REQUEST_END_HEAP_FILE says; under use_system_malloc a
// thread has no private heap and every size is 0.)
TEST_F (FoldRequestBoundary, PrivateHeapIsClearedAtRequestEnd)
{
  const std::string sizes = env_or ("CUBRID_UNIT_TEST_REQUEST_END_HEAP_FILE", "");
  const auto last_size = [&sizes]
  {
    const auto all = lines (read_file (sizes));
    return all.empty () ? -1L : atol (all.back ().c_str ());
  };
  const auto wait_for_output = [] (const std::string &file, const std::string &mark)
  {
    for (int i = 0; i < 400 && read_file (file).find (mark) == std::string::npos; i++)
      {
	usleep (100 * 1000);
      }
    return read_file (file).find (mark) != std::string::npos;
  };
  int fd = -1;
  std::string file;
  const pid_t csql = R ().spawn_piped ({"csql", "-u", "dba", R ().db}, file, fd);
  ASSERT_GT (csql, 0);
  const auto say = [fd] (const std::string &text)
  {
    EXPECT_EQ (write (fd, text.data (), text.size ()), (ssize_t) text.size ());
  };
  say ("select 'mark0';\n");
  ASSERT_TRUE (wait_for_output (file, "mark0"));
  usleep (300 * 1000);
  const long after_first = last_size ();
  std::string many;
  for (int i = 1; i <= 2000; i++)
    {
      many += "select v from t where id = " + std::to_string (i % 3 + 1) + ";\n";
    }
  say (many + "select count(*) from (select level l, lpad(cast(level as varchar), 200, 'x') s from db_root "
       "connect by level <= 100000) x group by mod(l, 1000) order by 1 limit 1;\nselect 'mark1';\n");
  ASSERT_TRUE (wait_for_output (file, "mark1"));
  usleep (300 * 1000);
  const long after_all = last_size ();
  close (fd);
  root::wait (csql);
  EXPECT_GT ((long) lines (read_file (sizes)).size (), 2000);
  if (R ().memcheck)
    {
      // the system allocator: the heap holds nothing (an optdebug build) or its first block (a release build)
      EXPECT_EQ (after_all, after_first);
    }
  else
    {
      // a cleared heap keeps up to 1 MiB of what it had for the next request (RTMEM_RETAIN_CAP)
      EXPECT_GT (after_first, 0);
      EXPECT_LE (after_all, 1024 * 1024);
    }
}

int
main (int argc, char **argv)
{
  const std::string sizes = env_or ("FOLD_TEST_RUN_DIR", ".") + "/freqb-heap-" + env_or ("FOLD_TEST_PORT", "0") + ".txt";
  fs::remove (sizes);
  setenv ("CUBRID_UNIT_TEST_REQUEST_END_HEAP_FILE", sizes.c_str (), 1);
  server_environment::instance ().server_extra["CUBRID_UNIT_TEST_REQUEST_END_HEAP_FILE"] = sizes;
  const int status = fold_test::run_all (argc, argv, new server_environment ("freqb", "stored_procedure=yes\n"));
  fs::remove (sizes);
  return status;
}
