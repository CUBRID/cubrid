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

// The thin csql: a csql that sends its lines to a session inside the server, through the server's
// local socket (DIRECT_CONNECT) or, for database@host, through a broker.

#include "fold_test_wire.hpp"

#include <thread>

using namespace fold_test;

namespace
{
  const char *LARGE_RESULT = "WITH RECURSIVE cte(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM cte WHERE n < 1500) "
			     "SELECT n, REPEAT('A', 1000) FROM cte;";

  root &R ()
  {
    return server_environment::instance ();
  }

  root::environment remote ()
  {
    return {{"CUBRID_CSQL_BROKER_PORT", std::to_string (R ().broker_port)}};
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("THIN", 0);
  }

  double seconds_since (std::chrono::steady_clock::time_point start)
  {
    return std::chrono::duration<double> (std::chrono::steady_clock::now () - start).count ();
  }

  // Types SELECT SLEEP(10), interrupts it after 1.2 s and expects the prompt back inside 6 s with
  // an interrupt message; then a statement that must run with no interrupt left over.
  void cancel_sleep_and_go_on (terminal &t, const std::string &marker)
  {
    std::string seen;
    const auto start = std::chrono::steady_clock::now ();
    t.type ("SELECT SLEEP(10);\n");
    usleep (1200 * 1000);
    t.interrupt ();
    ASSERT_TRUE (t.read_until ("csql>", 8, seen)) << seen;
    EXPECT_LT (seconds_since (start), 6.0);
    EXPECT_TRUE (lower (seen).find ("interrupt") != std::string::npos || lower (seen).find ("abort") != std::string::npos)
	<< seen;
    t.type ("SELECT " + marker + ";\n");
    ASSERT_TRUE (t.read_until (marker, 8, seen)) << seen;
    EXPECT_EQ (lower (seen).find ("interrupt"), std::string::npos) << seen;
  }
}

class FoldThinCsql : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "DROP TABLE IF EXISTS t_b5; CREATE TABLE t_b5(id INT, v VARCHAR(64)); "
				    "INSERT INTO t_b5 VALUES (1, 'hello'), (2, 'world'); "
				    "CREATE USER u_b5_pw PASSWORD 'pw_b5';"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

TEST_F (FoldThinCsql, LocalStatementsRun)
{
  const auto r = R ().csql ({"-c", "SELECT id, v FROM t_b5 ORDER BY id;"}, "");
  EXPECT_EQ (r.status, 0) << r.output;
  EXPECT_NE (r.output.find ("hello"), std::string::npos) << r.output;
}

// The session of a local csql takes no SQL log slot.
TEST_F (FoldThinCsql, LocalSessionTakesNoLogSlot)
{
  const auto r = R ().csql ({"-c", "SELECT 1"}, "");
  EXPECT_EQ (r.status, 0) << r.output;
  int slots = 0;
  if (fs::exists (R ().dir / "var" / "cas_log_slots"))
    {
      for (const auto &entry : fs::directory_iterator (R ().dir / "var" / "cas_log_slots"))
	{
	  slots += entry.path ().filename ().string ().find ("__direct__") != std::string::npos;
	}
    }
  EXPECT_EQ (slots, 0);
}

TEST_F (FoldThinCsql, SessionCommandsRun)
{
  const auto r = R ().csql ({}, ";schema t_b5\n;database\n;get isolation_level\n;plan simple\n"
			    "SELECT * FROM t_b5 WHERE id=1;\n;trace on\nSELECT * FROM t_b5 WHERE id=2;\n;exit\n");
  EXPECT_NE (r.output.find ("t_b5"), std::string::npos) << r.output;
  EXPECT_NE (lower (r.output).find ("trace statistics"), std::string::npos) << r.output;
}

// CBRD-27809: the line number of an error counts the session command lines before it.
TEST_F (FoldThinCsql, ErrorLineNumberCountsSessionCommandLines)
{
  const auto file = R ().dir / "tmp" / "line_number.sql";
  std::ofstream (file) << "-- leading comment line 1\n\nSELECT 1;\n-- comment line 4\nSELECT\n;echo off\n"
		       "  no_such_col_b5\nFROM db_root;\n";
  const auto r = R ().csql ({"-s", "-i", file.string ()}, "");
  EXPECT_NE (r.output.find ("line 7,"), std::string::npos) << r.output;
}

// A result larger than one frame (1 MiB) arrives whole.
TEST_F (FoldThinCsql, ResultLargerThanOneFrame)
{
  const auto r = R ().csql ({"-c", LARGE_RESULT}, "");
  EXPECT_EQ (r.status, 0);
  EXPECT_GT (r.output.size (), 1500000u);
  EXPECT_NE (r.output.find ("1500 rows selected"), std::string::npos);
}

TEST_F (FoldThinCsql, InterruptEndsRunningStatement)
{
  terminal t (R (), {"csql", "-u", "dba", "--no-pager", R ().db});
  std::string seen;
  ASSERT_TRUE (t.read_until ("csql>", 10, seen)) << seen;
  cancel_sleep_and_go_on (t, "4242");
}

// An interrupt at the idle prompt leaves nothing for the next statement.
TEST_F (FoldThinCsql, InterruptAtIdlePromptIsNotKept)
{
  terminal t (R (), {"csql", "-u", "dba", "--no-pager", R ().db});
  std::string seen;
  ASSERT_TRUE (t.read_until ("csql>", 10, seen)) << seen;
  t.interrupt ();
  usleep (500 * 1000);
  t.read_until ("", 0.3, seen, (size_t) -1);
  t.type ("SELECT 9999;\n");
  ASSERT_TRUE (t.read_until ("9999", 8, seen)) << seen;
  EXPECT_EQ (lower (seen).find ("interrupt"), std::string::npos) << seen;
}

// An interrupt after part of a large result was shown ends the statement that follows in the same line.
TEST_F (FoldThinCsql, InterruptAfterPartialResult)
{
  terminal t (R (), {"csql", "-u", "dba", "--no-pager", R ().db});
  std::string seen;
  ASSERT_TRUE (t.read_until ("csql>", 10, seen)) << seen;
  const auto start = std::chrono::steady_clock::now ();
  t.type (std::string (LARGE_RESULT) + " SELECT SLEEP(10);\n");
  ASSERT_TRUE (t.read_until ("", 10, seen, 100000)) << seen.size ();
  usleep (800 * 1000);
  t.interrupt ();
  ASSERT_TRUE (t.read_until ("csql>", 8, seen)) << seen.substr (seen.size () > 300 ? seen.size () - 300 : 0);
  EXPECT_LT (seconds_since (start), 7.0);
  EXPECT_TRUE (lower (seen).find ("interrupt") != std::string::npos || lower (seen).find ("abort") != std::string::npos);
  t.type ("SELECT 7777;\n");
  ASSERT_TRUE (t.read_until ("7777", 8, seen)) << seen;
  EXPECT_EQ (lower (seen).find ("interrupt"), std::string::npos) << seen;
}

// The local socket takes a session only from a csql: another client type is refused.
TEST_F (FoldThinCsql, LocalSocketRefusesOtherClientType)
{
  try
    {
      auto c = wire::connection::to_unix (wire::local_socket_path (R ()), 5);
      c.send (wire::local_frame (wire::OP_DIRECT_CONNECT, wire::le32 (wire::CLIENT_TYPE_OTHER)
				 + wire::driver_header () + wire::db_info (R ().db)));
      const std::string reply = c.read (20);
      EXPECT_EQ (wire::get_le32 (reply, 0), wire::PROTO_MAGIC);
      EXPECT_EQ (wire::get_le32 (reply, 4), wire::OP_HANDOFF_REJECT);
      EXPECT_EQ (wire::get_le32 (reply, 8), 8u);
      EXPECT_EQ (wire::get_le32 (reply, 12), wire::REJECT_NOT_AUTHORIZED);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// An idle session accepts a cancel with its own session id; another session id reaches nothing.
TEST_F (FoldThinCsql, LocalCancelNeedsTheSessionId)
{
  try
    {
      auto s = wire::direct_connect (R (), wire::CLIENT_TYPE_CSQL);
      EXPECT_EQ (wire::local_cancel (R (), s.token, s.id), 1);
      EXPECT_EQ (wire::local_cancel (R (), s.token, s.id ^ 0x12345), 0);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// ";shell" sent by a hand-made client is not run by the server.
TEST_F (FoldThinCsql, ShellCommandIsRefusedByTheServer)
{
  try
    {
      auto s = wire::direct_connect (R (), wire::CLIENT_TYPE_CSQL);
      const auto reply = wire::session_command (s.socket, 0, ";shell echo PWNED_B5");
      EXPECT_EQ (reply.first, 0);
      EXPECT_EQ (reply.status, 1);
      EXPECT_EQ (reply.data.find ("PWNED_B5"), std::string::npos);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

TEST_F (FoldThinCsql, BrokerCancelNeedsTheSessionId)
{
  try
    {
      auto s = wire::broker_connect (R (), R ().broker_port);
      const int client_port = s.socket.local_port ();
      EXPECT_EQ (wire::broker_cancel (R ().broker_port, s.token, client_port, s.id), 9000);
      EXPECT_LT (wire::broker_cancel (R ().broker_port, s.token, client_port, s.id ^ 0x5555), 0);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A session that came through a broker cannot claim --sysadm by setting the flag itself.
TEST_F (FoldThinCsql, BrokerSessionCannotClaimSysadm)
{
  try
    {
      auto s = wire::broker_connect (R (), R ().broker_port);
      const auto reply = wire::session_command (s.socket, wire::CAS_CSQL_FLAG_SYSADM, ";checkpoint");
      EXPECT_NE (reply.data.find ("only allowed for the csql started with --sysadm"), std::string::npos) << reply.data;
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

TEST_F (FoldThinCsql, RemoteStatementsRunThroughBroker)
{
  const auto r = R ().run ({"csql", "-u", "dba", R ().db + "@127.0.0.1", "-c", "SELECT 8080;"}, "", 60, {}, remote ());
  EXPECT_EQ (r.status, 0) << r.output;
  EXPECT_NE (r.output.find ("8080"), std::string::npos) << r.output;
}

TEST_F (FoldThinCsql, RemoteReadOnlyIsRefused)
{
  const auto r = R ().run ({"csql", "-u", "dba", "--read-only", R ().db + "@127.0.0.1", "-c", "SELECT 1;"}, "", 60,
			   {}, remote ());
  EXPECT_NE (r.status, 0) << r.output;
  EXPECT_NE (lower (r.output).find ("not supported for a remote"), std::string::npos) << r.output;
}

TEST_F (FoldThinCsql, RemoteInterruptEndsRunningStatement)
{
  terminal t (R (), {"csql", "-u", "dba", R ().db + "@127.0.0.1"}, remote ());
  std::string seen;
  ASSERT_TRUE (t.read_until ("csql>", 10, seen)) << seen;
  cancel_sleep_and_go_on (t, "5555");
}

TEST_F (FoldThinCsql, ReadOnlyBlocksWrite)
{
  const auto r = R ().csql ({"--read-only", "-c", "INSERT INTO t_b5 VALUES (99, 'ro');"}, "");
  EXPECT_NE (r.status, 0) << r.output;
}

TEST_F (FoldThinCsql, SysadmCheckpointAndKilltran)
{
  const auto r = R ().csql ({"--sysadm"}, ";checkpoint\n;killtran\n;exit\n");
  EXPECT_EQ (r.status, 0) << r.output;
  EXPECT_NE (lower (r.output).find ("tran index"), std::string::npos) << r.output;
}

// The command tools of the allowlist are taken on the local socket.
TEST_F (FoldThinCsql, SpacedbIsAdmitted)
{
  const auto r = R ().run ({"cubrid", "spacedb", R ().db});
  EXPECT_EQ (r.status, 0) << r.output;
}

TEST_F (FoldThinCsql, TranlistIsAdmitted)
{
  const auto r = R ().run ({"cubrid", "tranlist", R ().db});
  EXPECT_EQ (r.status, 0) << r.output;
}

TEST_F (FoldThinCsql, InteractivePasswordPrompt)
{
  terminal t (R (), {"csql", "-u", "u_b5_pw", R ().db});
  std::string seen;
  ASSERT_TRUE (t.read_until ("Enter Password", 10, seen)) << seen;
  t.type ("pw_b5\n");
  ASSERT_TRUE (t.read_until ("csql>", 10, seen)) << seen;
  t.type ("SELECT USER;\n");
  EXPECT_TRUE (t.read_until ("U_B5_PW", 8, seen)) << seen;
}

// A csql killed in the middle of a statement: the server ends its transaction.
TEST_F (FoldThinCsql, KilledClientsTransactionEnds)
{
  std::string out;
  const pid_t client = R ().spawn ({"csql", "-u", "u_b5_pw", "-p", "pw_b5", R ().db, "-c", "SELECT SLEEP(15);"}, out);
  ASSERT_GT (client, 0);
  usleep (1200 * 1000);
  kill (client, SIGKILL);
  root::wait (client);
  bool gone = false;
  std::string list;
  for (int i = 0; i < 8 && !gone; i++)
    {
      list = R ().run ({"cubrid", "tranlist", R ().db}).output;
      gone = lower (list).find ("u_b5_pw") == std::string::npos;
      if (!gone)
	{
	  usleep (500 * 1000);
	}
    }
  EXPECT_TRUE (gone) << list;
}

// A server stop while a local csql runs a statement reports line + -111 and exits cleanly; the server starts again.
TEST_F (FoldThinCsql, ServerStopsWithRunningLocalSession)
{
  std::string out;
  const pid_t client = R ().spawn ({"csql", "-u", "dba", R ().db, "-c", "SELECT SLEEP(10);"}, out);
  ASSERT_GT (client, 0);
  usleep (1000 * 1000);
  R ().stop_broker ();
  R ().stop_server ();
  root::wait (client);
  const std::string text = read_file (out);
  EXPECT_NE (text.find ("In the command from line 1,"), std::string::npos) << text;
  EXPECT_NE (text.find ("Your transaction has been aborted by the system due to server failure or mode change."),
	     std::string::npos) << text;
  EXPECT_EQ (text.find ("Server no longer responding."), std::string::npos) << text;
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
}

// A server stop mid-file reports the failing statement's line number with -111 and exits.
TEST_F (FoldThinCsql, ServerStopsMidFileStatementReportsLineAndServerDown)
{
  const auto file = R ().dir / "tmp" / "server_down_line.sql";
  std::ofstream (file) << "-- comment line 1\n"
		       << "SELECT 1;\n"
		       << "SELECT SLEEP(10);\n"
		       << "SELECT 2;\n";
  std::string out;
  const pid_t client = R ().spawn ({"csql", "-u", "dba", R ().db, "-i", file.string ()}, out);
  ASSERT_GT (client, 0);
  usleep (1000 * 1000);
  R ().stop_broker ();
  R ().stop_server ();
  const int rc = root::wait (client);
  const std::string text = read_file (out);
  EXPECT_NE (rc, 0) << text;
  EXPECT_NE (text.find ("In the command from line 3,"), std::string::npos) << text;
  EXPECT_NE (text.find ("Your transaction has been aborted by the system due to server failure or mode change."),
	     std::string::npos) << text;
  EXPECT_NE (text.find ("Exiting ..."), std::string::npos) << text;
  EXPECT_EQ (text.find ("Server no longer responding."), std::string::npos) << text;
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
}

// A server stop while a piped local csql is idle between statements reports -111 exactly once (bug_bts_9010).
TEST_F (FoldThinCsql, ServerStopsWhileIdleReportsServerDownOnce)
{
  std::string out;
  const std::string cmd = "(echo 'SELECT 1;'; sleep 3; echo 'SELECT 2;') | csql -u dba '" + R ().db + "'";
  const pid_t client = R ().spawn ({"/bin/bash", "-c", cmd}, out);
  ASSERT_GT (client, 0);
  usleep (1000 * 1000);
  R ().stop_broker ();
  R ().stop_server ();
  const int rc = root::wait (client);
  const std::string text = read_file (out);
  const std::string needle = "Your transaction has been aborted by the system due to server failure or mode change.";
  size_t count = 0;
  size_t pos = 0;
  while ((pos = text.find (needle, pos)) != std::string::npos)
    {
      count++;
      pos += needle.size ();
    }
  EXPECT_NE (rc, 0) << text;
  EXPECT_EQ (count, 1u) << text;
  EXPECT_NE (text.find ("Exiting ..."), std::string::npos) << text;
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new fold_test::server_environment ("fthin", fold_test::root::SESSION_PARAMETERS,
			     brokers));
}
