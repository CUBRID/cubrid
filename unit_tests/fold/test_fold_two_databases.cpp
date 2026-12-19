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

// One broker in front of two databases (A and B, each with its server): a driver's connection is
// handed to the server of the database it names. Sessions of the two do not hold each other up (the seats are each
// server's max_clients, #672), a database that is down or unknown is a connect error of its own, a cancel reaches
// only its session, and broker_changer reaches the sessions of both servers. Brokers: MAIN, AUTO
// (KEEP_CONNECTION=AUTO), SO (slave only), ONE; their MAX_NUM_APPL_SERVER no longer bounds their sessions.
// The sessions are CCI connections; Statement.cancel is the JDBC driver's (java/TwoDatabaseCancel).

#include "fold_test_cci.hpp"

#include <thread>

using namespace fold_test;

namespace
{
  enum { MAIN = 0, AUTO = 1, SO = 2, ONE = 3, JQ2 = 4 };
  const char *B = "ftwob";
  typedef std::chrono::steady_clock clock_type;

  root &R ()
  {
    return server_environment::instance ();
  }

  const std::string &A ()
  {
    return R ().db;
  }

  std::string brokers (const root &r)
  {
    const auto slots = [] (int n)
    {
      return "MIN_NUM_APPL_SERVER=" + std::to_string (n) + "\nMAX_NUM_APPL_SERVER=" + std::to_string (
		     n) + "\nSESSION_TIMEOUT=300\n";
    };
    return r.broker_section ("TWOMAIN", MAIN, slots (5) + "KEEP_CONNECTION=ON\n")
	   + r.broker_section ("TWOAUTO", AUTO, slots (1) + "KEEP_CONNECTION=AUTO\n")
	   + r.broker_section ("TWOSO", SO, slots (2) + "KEEP_CONNECTION=ON\nACCESS_MODE=SO\n")
	   + r.broker_section ("TWOONE", ONE, slots (1) + "KEEP_CONNECTION=ON\n")
	   + r.broker_section ("TWOJQ2", JQ2, slots (3) + "KEEP_CONNECTION=AUTO\nJOB_QUEUE_SIZE=2\n");
  }

  int port (int broker)
  {
    return R ().broker_port + broker;
  }

  double seconds_since (clock_type::time_point from)
  {
    return std::chrono::duration<double> (clock_type::now () - from).count ();
  }

  // One connection and SELECT 1: "1", or the error.
  std::string select_one (int broker, const std::string &db, int limit_seconds = 30)
  {
    driver d;
    const auto connected = d.connect (db, port (broker), "dba", "",
				      "login_timeout=" + std::to_string (limit_seconds * 1000));
    if (!connected)
      {
	return "CONNECT ERR " + std::to_string (connected.code) + " " + connected.message;
      }
    const auto selected = d.sql ("SELECT 1");
    return selected ? selected.value () : "ERR " + std::to_string (selected.code) + " " + selected.message;
  }
}

class FoldTwoDatabases : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      ASSERT_NO_FATAL_FAILURE (R ().add_database (B));
      for (const std::string &db :
	   {
		   A (), std::string (B)
	   })
	{
	  const auto made = R ().run ({"csql", "-u", "dba", "-c", "CREATE TABLE b4c (a INT) DONT_REUSE_OID; "
				       "CREATE TABLE b4o (o b4c, s SET OF b4c, q SEQUENCE OF b4c); INSERT INTO b4c VALUES (1); "
				       "INSERT INTO b4o (o) SELECT b4c FROM b4c; CREATE TABLE b4big (s STRING)", db});
	  ASSERT_EQ (made.status, 0) << made.output;
	}
    }
};

// Sessions one after another, and two at once, resolve the object and set-of-object domains of one
// class: each gets the same answers.
TEST_F (FoldTwoDatabases, SessionsResolveObjectDomains)
{
  const auto domains = [] (int i)
  {
    const std::string x = "b4x" + std::to_string (i);
    std::string said;
    driver d;
    if (!d.connect (A (), port (MAIN)))
      {
	return std::string ("no connection");
      }
    d.autocommit (false);
    for (const std::string &statement :
	 {
		 std::string ("SELECT o.a FROM b4o"), std::string ("SELECT o, s, q FROM b4o"),
		 "CREATE TABLE " + x + " (o b4c, s SET OF b4c)",
		 "INSERT INTO " + x + " (o) SELECT b4c FROM b4c",
		 "SELECT COUNT(*) FROM " + x + " WHERE o IS NOT NULL", "SELECT o.a FROM " + x, "DROP TABLE " + x
	 })
      {
	const auto r = d.sql (statement);
	said += r ? "OK " + r.value () + "\n" : "ERR " + std::to_string (r.code) + " " + r.message + "\n";
      }
    d.commit ();
    return said;
  };
  const std::string first = domains (1);
  EXPECT_EQ (first.find ("ERR"), std::string::npos) << first;
  EXPECT_EQ (first.rfind ("OK 1\n", 0), 0u) << first;
  for (int i = 2; i <= 6; i++)
    {
      EXPECT_EQ (domains (i), first);
    }
  std::string seventh;
  std::thread other ([&] { seventh = domains (7); });
  const std::string eighth = domains (8);
  other.join ();
  EXPECT_EQ (seventh, first);
  EXPECT_EQ (eighth, first);
  EXPECT_GT (R ().server_pid_of (A ()), 0);	// a session's cached domain of a class of its workspace outlived no session
}

// A session of B that stays open over a broker restart holds a seat of B's server only: a connect to A does not wait
// for it.
TEST_F (FoldTwoDatabases, SurvivorOfBrokerRestartHoldsNoSeatOfOtherDatabase)
{
  driver holder;
  ASSERT_TRUE (holder.connect (B, port (ONE)));
  ASSERT_EQ (holder.sql ("SELECT 1").value (), "1");
  R ().stop_broker ();
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
  sleep (1);
  const auto from = clock_type::now ();
  std::thread release ([&holder]
  {
    sleep (5);
    EXPECT_EQ (holder.sql ("SELECT 2").value (), "2");	// the survivor still runs
    holder.disconnect ();
  });
  EXPECT_EQ (select_one (ONE, A (), 60), "1");
  EXPECT_LT (seconds_since (from), 4.0);
  release.join ();
}

// A database whose server is down, and one databases.txt lacks: the connect error names it; the
// other database goes on, and the stopped one works again after its start.
TEST_F (FoldTwoDatabases, DatabaseDownOrUnknownIsItsOwnConnectError)
{
  R ().stop_server_of (B);
  const std::string down = select_one (MAIN, B), unknown = select_one (MAIN, "nosuchdb");
  EXPECT_EQ (down.rfind ("CONNECT ERR -677 Failed to connect to database server, '" + std::string (
				 B) + "', on the following host(s): localhost", 0), 0u) << down;
  EXPECT_EQ (
	  unknown.rfind ("CONNECT ERR -677 Failed to connect to database server, 'nosuchdb', on the following host(s): localhost",
			 0), 0u) << unknown;
  EXPECT_EQ (select_one (MAIN, A ()), "1");
  ASSERT_NO_FATAL_FAILURE (R ().start_server_of (B));
  EXPECT_EQ (select_one (MAIN, B), "1");
}

// One client with a session of A and of B: the JDBC driver's cancel of A's statement ends A's, and
// B's runs to its end.
TEST_F (FoldTwoDatabases, CancelReachesOnlyItsSession)
{
  const std::string said = R ().java_output ("TwoDatabaseCancel", {std::to_string (port (MAIN)), A (), B});
  EXPECT_NE (said.find ("A cancelled early"), std::string::npos) << said;
  EXPECT_NE (said.find ("B completed late"), std::string::npos) << said;
}

// The broker shows the CAS header and, with no session left, no row; no cub_cas runs; a restart of
// an appl server is refused.
TEST_F (FoldTwoDatabases, BrokerHasNoCasProcess)
{
  EXPECT_EQ (select_one (MAIN, A ()), "1");
  sleep (1);
  const auto status = R ().run ({"broker_monitor", "twomain"});
  EXPECT_TRUE (std::regex_search (status.output, std::regex (" +ID +PID +QPS +LQS +PSIZE STATUS"))) << status.output;
  EXPECT_FALSE (std::regex_search (status.output, std::regex ("(^|\n) +[0-9]+ +[0-9]+ "))) << status.output;
  const auto restart = R ().run ({"cubrid_broker", "restart", "TWOMAIN", "1"});
  EXPECT_NE (restart.output.find ("hands its connections"), std::string::npos) << restart.output;
  int cas = 0;
  for (const auto &entry : fs::directory_iterator ("/proc"))
    {
      std::error_code ec;
      const std::string name = entry.path ().filename ().string ();
      if (name.find_first_not_of ("0123456789") == std::string::npos && read_file (entry.path () / "comm") == "cub_cas\n")
	{
	  cas += read_file (entry.path () / "environ").find ("CUBRID=" + R ().dir.string ()) != std::string::npos;
	}
    }
  EXPECT_EQ (cas, 0);
}

TEST_F (FoldTwoDatabases, SlaveOnlyBrokerRefusesSession)
{
  const std::string refused = select_one (SO, A ());
  EXPECT_EQ (refused.rfind ("CONNECT ERR -10017", 0), 0u) << refused;
}

// KEEP_CONNECTION=AUTO: a connect to A does not wait for an idle session of B, which keeps its session variable.
TEST_F (FoldTwoDatabases, IdleSessionOfOtherDatabaseHoldsNothingUp)
{
  driver b;
  ASSERT_TRUE (b.connect (B, port (AUTO), "dba", "", "login_timeout=60000"));
  b.autocommit (false);
  ASSERT_TRUE (b.sql ("SET @b4 = 8"));
  ASSERT_TRUE (b.commit ());
  sleep (2);
  const auto from = clock_type::now ();
  EXPECT_EQ (select_one (AUTO, A (), 60), "1");
  EXPECT_LT (seconds_since (from), 5.0);
  sleep (1);
  EXPECT_EQ (b.sql ("SELECT @b4").value (), "8");
}

// B's server does not answer (SIGSTOP): a connect to B fails, A goes on; after SIGCONT, B's old
// session and a new one run. Also covers #675 ISO2 (broker restart while B is stopped: A connects
// promptly) and ISO3 (JOB_QUEUE_SIZE=2 with B stopped: 3rd connect to B is refused while A connects).
TEST_F (FoldTwoDatabases, StoppedServerHoldsUpOnlyItsDatabase)
{
  driver old;
  ASSERT_TRUE (old.connect (B, port (MAIN)));
  old.autocommit (false);
  ASSERT_EQ (old.sql ("SELECT 1").value (), "1");
  ASSERT_TRUE (old.commit ());
  const pid_t server = R ().server_pid_of (B);
  ASSERT_GT (server, 0);
  kill (server, SIGSTOP);
  const std::string stopped = select_one (MAIN, B, 6);
  const std::string a = select_one (MAIN, A ());
  // ISO2: broker restarted while B is still stopped: first connect to A succeeds promptly.
  R ().stop_broker ();
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
  const auto t0 = clock_type::now ();
  const std::string a_after_restart = select_one (MAIN, A (), 15);
  const double restart_secs = seconds_since (t0);
  // ISO3: JOB_QUEUE_SIZE=2 with B stopped: 3 concurrent connects to B overflow its queue while A still connects.
  std::string jq_b[3];
  std::thread t_b[3];
  for (int i = 0; i < 3; i++)
    {
      t_b[i] = std::thread ([ &, i] { jq_b[i] = select_one (JQ2, B, 8); });
      usleep (200 * 1000);
    }
  const std::string a_during_jq = select_one (JQ2, A (), 15);
  kill (server, SIGCONT);
  for (int i = 0; i < 3; i++)
    {
      t_b[i].join ();
    }
  EXPECT_EQ (stopped.rfind ("CONNECT ERR", 0), 0u) << stopped;
  EXPECT_EQ (a, "1");
  EXPECT_EQ (a_after_restart, "1");
  EXPECT_LT (restart_secs, 8.0);
  EXPECT_EQ (a_during_jq, "1");
  int refused = 0;
  for (int i = 0; i < 3; i++)
    {
      refused += jq_b[i].rfind ("CONNECT ERR", 0) == 0;
    }
  EXPECT_GE (refused, 1) << jq_b[0] << " | " << jq_b[1] << " | " << jq_b[2];
  EXPECT_EQ (select_one (MAIN, B), "1");
  EXPECT_EQ (old.sql ("SELECT 2").value (), "2");
}

// broker_changer SQL_LOG ON reaches the sessions of both servers: each writes its statements from
// then on.
TEST_F (FoldTwoDatabases, BrokerChangerReachesSessionsOfBothServers)
{
  const fs::path logs = R ().dir / "log" / "broker" / "sql_log";
  driver a, b;
  ASSERT_TRUE (a.connect (A (), port (MAIN)));
  ASSERT_TRUE (b.connect (B, port (MAIN)));
  ASSERT_TRUE (a.sql ("SELECT 1001 FROM db_root"));
  ASSERT_TRUE (b.sql ("SELECT 2001 FROM db_root"));
  const auto changed = R ().run ({"broker_changer", "TWOMAIN", "SQL_LOG", "ON"});
  EXPECT_EQ (changed.status, 0) << changed.output;
  sleep (2);
  ASSERT_TRUE (a.sql ("SELECT 1002 FROM db_root"));
  ASSERT_TRUE (b.sql ("SELECT 2002 FROM db_root"));
  a.disconnect ();
  b.disconnect ();
  sleep (1);
  std::string written;
  if (fs::exists (logs))
    {
      for (const auto &entry : fs::directory_iterator (logs))
	{
	  written += read_file (entry.path ());
	}
    }
  R ().run ({"broker_changer", "TWOMAIN", "SQL_LOG", "OFF"});
  EXPECT_NE (written.find ("SELECT 1002"), std::string::npos) << written;
  EXPECT_NE (written.find ("SELECT 2002"), std::string::npos) << written;
  EXPECT_EQ (written.find ("SELECT 1001"), std::string::npos);
  EXPECT_EQ (written.find ("SELECT 2001"), std::string::npos);
}

TEST_F (FoldTwoDatabases, BoundStringOfTwentyMebibytes)
{
  driver d;
  ASSERT_TRUE (d.connect (A (), port (MAIN)));
  d.autocommit (false);
  const auto inserted = d.sql ("INSERT INTO b4big VALUES (?)", {std::string (20 * 1024 * 1024, 'x')});
  EXPECT_TRUE (inserted) << inserted.message;
  EXPECT_EQ (d.sql ("SELECT LENGTH(s) FROM b4big").value (), "20971520");
  d.rollback ();
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("ftwoa", root::SESSION_PARAMETERS, brokers));
}
