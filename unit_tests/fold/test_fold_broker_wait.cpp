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

// A broker with DIRECT_HANDOFF=ON hands a driver's connection to the server and waits for the server
// to take it. A server that does not answer (stopped by SIGSTOP) holds the driver for
// connection_timeout (2 seconds in this root's conf; the default is 5) and no longer, while no
// connection of the broker has reached the server. After its CASes served connections, the wait is
// the driver's own (login_timeout), as with a broker of the main line. When the server answers
// again, the next connection works.

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  const char *BROKER = "FBWAIT";
  const double LIMIT = 2.0;	// connection_timeout of this root

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section (BROKER, 0,
			     "MIN_NUM_APPL_SERVER     =2\nMAX_NUM_APPL_SERVER     =2\nKEEP_CONNECTION         =ON\n");
  }

  struct attempt
  {
    bool connected;
    bool answered;	// SELECT 1 came back
    double seconds;
    std::string message;
  };

  // One driver connection through the broker and SELECT 1.
  attempt connect_and_select (int driver_limit_seconds = 30)
  {
    const auto from = std::chrono::steady_clock::now ();
    driver d;
    const auto connected = d.connect (R ().db, R ().broker_port, "dba", "",
				      "login_timeout=" + std::to_string (driver_limit_seconds * 1000));
    attempt a = { (bool) connected, false, 0, connected.message};
    if (connected)
      {
	const auto selected = d.sql ("SELECT 1");
	a.answered = (bool) selected && selected.value () == "1";
	a.message = selected.message;
      }
    a.seconds = std::chrono::duration<double> (std::chrono::steady_clock::now () - from).count ();
    return a;
  }

  void expect_served (const std::string &when)
  {
    const auto a = connect_and_select ();
    EXPECT_TRUE (a.answered) << when << ": " << a.message;
    EXPECT_LT (a.seconds, 1.5) << when;
  }

  // The driver got an error, at the limit: the broker waited for the server, and gave up.
  void expect_given_up (const std::string &when)
  {
    const auto a = connect_and_select ();
    EXPECT_FALSE (a.answered) << when;
    EXPECT_GE (a.seconds, LIMIT - 0.5) << when << ": " << a.message;
    EXPECT_LE (a.seconds, LIMIT + 2.5) << when << ": " << a.message;
  }

  // The driver's own limit ended the wait.
  void expect_driver_gave_up (const std::string &when, int driver_limit_seconds)
  {
    const auto a = connect_and_select (driver_limit_seconds);
    EXPECT_FALSE (a.answered) << when;
    EXPECT_GE (a.seconds, driver_limit_seconds - 0.5) << when << ": " << a.message;
    EXPECT_LE (a.seconds, driver_limit_seconds + 2.5) << when << ": " << a.message;
  }
}

TEST (FoldBrokerWait, ServerThatDoesNotTakeTheHandoff)
{
  const pid_t server = R ().server_pid ();
  ASSERT_GT (server, 0);

  // first: no connection of this broker has reached the server yet
  kill (server, SIGSTOP);
  expect_given_up ("stopped, first connection");
  kill (server, SIGCONT);
  sleep (1);
  expect_served ("after the first stop");

  // warm: the broker's CASes served connections to this database before
  expect_served ("warm");
  expect_served ("warm again");
  kill (server, SIGSTOP);
  expect_driver_gave_up ("stopped, warm", 5);
  kill (server, SIGCONT);
  sleep (1);
  expect_served ("after the second stop");
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fbwait", std::string (root::SESSION_PARAMETERS)
			     + "connection_timeout=2\n", brokers));
}
