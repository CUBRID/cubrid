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

// 'cubrid broker status [-f]' shows the sessions of a DIRECT_HANDOFF broker as it showed the CASes:
// the state of each (BUSY, CLIENT_WAIT, CLOSE_WAIT), its times and the SQL it runs, with the header
// of the main line and no line of the fold's own; also when every max_clients seat of the server is
// taken by this broker's sessions. The sessions are CCI connections (a driver connection is all a
// row needs).

#include "fold_test_cci.hpp"

#include <thread>

using namespace fold_test;

namespace
{
  const char *BROKER = "FBSTAT";
  const std::string TIME = "[0-9]{4}/[0-9]{2}/[0-9]{2} [0-9:]{8}";

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section (BROKER, 0,
			     "MIN_NUM_APPL_SERVER     =20\nMAX_NUM_APPL_SERVER     =20\nKEEP_CONNECTION         =ON\n");
  }

  int lines_like (const std::string &text, const std::string &pattern)
  {
    const std::regex re (pattern);
    int count = 0;
    for (const auto &line : lines (text))
      {
	count += std::regex_match (line, re);
      }
    return count;
  }

  // A row of 'broker status -f' in the state `status`.
  std::string row_of (const std::string &status)
  {
    // PSIZE is the session's memory in KB
    return " +[0-9]+ +[0-9]+ +[0-9]+ +[0-9]+ +[1-9][0-9]* " + status + " +" + TIME + " +" + R ().db + " +localhost +" + TIME
	   + " +127\\.0\\.0\\.1 +[0-9.]+ +- +" + TIME + " +1 +0 ";
  }
}

TEST (FoldBrokerStatus, SessionsAreShownAsRows)
{
  if (env_or ("FOLD_TEST_MAX_CLIENTS", "").empty () == false)
    {
      FAIL () << "an item of the default server";
    }
  ASSERT_EQ (R ().csql ({"-c", "create table t679 (a int)"}, "").status, 0);
  driver busy, in_transaction, idle;
  ASSERT_TRUE (busy.connect (R ().db, R ().broker_port));
  ASSERT_TRUE (in_transaction.connect (R ().db, R ().broker_port));
  ASSERT_TRUE (idle.connect (R ().db, R ().broker_port));
  std::thread running ([&busy]
  {
    EXPECT_TRUE (busy.sql ("select /* jbusy679 */ sleep(5)"));
  });
  EXPECT_TRUE (in_transaction.autocommit (false));
  EXPECT_TRUE (in_transaction.sql ("insert /* jtran679 */ into t679 values (2)"));
  EXPECT_TRUE (idle.sql ("select /* jidle679 */ 1"));
  sleep (2);
  const auto brief = R ().run ({"cubrid", "broker", "status"});
  const auto full = R ().run ({"cubrid", "broker", "status", "-f"});
  const auto brokers_only = R ().run ({"cubrid", "broker", "status", "-b"});
  running.join ();
  EXPECT_TRUE (in_transaction.rollback ());
  busy.disconnect ();
  in_transaction.disconnect ();
  idle.disconnect ();

  EXPECT_EQ (brief.status, 0);
  EXPECT_EQ (lines_like (brief.output, "        ID   PID                  QPS        LQS   PSIZE STATUS       "),
	     1) << brief.output;
  EXPECT_EQ (lines_like (brief.output, "SQL: execute select /\\* jbusy679 \\*/ sleep\\(5\\)"), 1) << brief.output;
  EXPECT_EQ (full.status, 0);
  EXPECT_EQ (lines_like (full.output,
			 "        ID   PID                  QPS        LQS   PSIZE STATUS          LAST ACCESS TIME .*"), 1)
      << full.output;
  EXPECT_EQ (lines_like (full.output, row_of ("BUSY")), 1) << full.output;
  EXPECT_EQ (lines_like (full.output, row_of ("CLIENT_WAIT")), 1) << full.output;
  EXPECT_EQ (lines_like (full.output, row_of ("CLOSE_WAIT")), 1) << full.output;
  EXPECT_EQ (lines_like (full.output, "SQL: .*"), 3) << full.output;	// a SQL line under each row
  EXPECT_EQ (lines_like (full.output, "SQL: "), 2) << full.output;	// empty under the two waiting rows
  EXPECT_EQ (lines_like (full.output, ".*(ACCEPTED|HANDOFFS|SLOTS).*"), 0) << full.output;
  // -b: one line for the broker, with the main line's columns and no row of a session
  EXPECT_EQ (brokers_only.status, 0);
  EXPECT_EQ (lines_like (brokers_only.output,
			 " *NAME +PID +PORT +AS +JQ +TPS +QPS +SELECT +INSERT +UPDATE +DELETE +OTHERS +LONG-T +LONG-Q +ERR-Q +UNIQUE-ERR-Q +#CONNECT +#REJECT *"),
	     1)
      << brokers_only.output;
  EXPECT_EQ (lines_like (brokers_only.output, "\\* +fbstat +[0-9]+ +[0-9]+ +[0-9]+ .*"), 1) << brokers_only.output;
  EXPECT_EQ (lines_like (brokers_only.output, ".*(BUSY|_WAIT).*"), 0) << brokers_only.output;

  sleep (1);
  const auto after = R ().run ({"cubrid", "broker", "status", "-f"});
  EXPECT_EQ (after.status, 0);
  EXPECT_EQ (lines_like (after.output, ".*(BUSY|_WAIT).*|SQL:.*"), 0) << after.output;
  EXPECT_EQ (lines_like (after.output, ".*PSIZE STATUS.*"), 1) << after.output;
  const auto show = R ().csql ({"-c", "show session status"}, "");
  EXPECT_NE (show.output.find ("Syntax error"), std::string::npos) << show.output;
}

// max_clients=10 with no DBA reserve and twelve connections: ten get a seat, a csql is refused, and broker status
// lists the ten sessions.
TEST (FoldBrokerStatus, SessionsOfFullServerAreListed)
{
  ASSERT_EQ (env_or ("FOLD_TEST_MAX_CLIENTS", ""), "10") << "an item of the server with max_clients=10";
  std::vector<std::unique_ptr<driver>> sessions;
  int seated = 0;
  for (int i = 0; i < 12; i++)
    {
      sessions.emplace_back (new driver);
      seated += sessions.back ()->connect (R ().db, R ().broker_port, "dba", "", "login_timeout=5000")
		&& sessions.back ()->sql ("select /* jidle679 */ 1");
    }
  EXPECT_EQ (seated, 10);
  sleep (1);
  EXPECT_NE (R ().csql ({"-c", "select 1"}, "").status, 0);
  const auto full = R ().run ({"cubrid", "broker", "status", "-f"});
  EXPECT_EQ (full.status, 0);
  EXPECT_EQ (lines_like (full.output, ".* CLOSE_WAIT .*"), 10) << full.output;
}

int
main (int argc, char **argv)
{
  const std::string seats = env_or ("FOLD_TEST_MAX_CLIENTS", "");
  return fold_test::run_all (argc, argv, new server_environment ("fbstat", std::string (root::SESSION_PARAMETERS)
			     + (seats.empty () ? "" : "max_clients=" + seats
				+ "\nreserved_dba_clients=0\n"), brokers));
}
