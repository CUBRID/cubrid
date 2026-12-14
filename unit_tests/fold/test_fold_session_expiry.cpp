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

// A kept session nobody resumes expires: its client gets a new session, without the session
// variable it had set. A server waits 60 seconds at least for the session timeout and for the
// period of its control daemon; the server of this binary is given 3 seconds and 1 second by its
// environment, which a unit test build reads (session.c). The client is the JDBC driver
// (java/KeepConnection.java, "expire"). Its second connection takes the one seat left (max_clients=10, nine held by
// sessions inside a transaction) only by a yield.

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  std::string brokers (const root &r)
  {
    return r.broker_section ("EXPIRY", 0, "MIN_NUM_APPL_SERVER=1\nMAX_NUM_APPL_SERVER=1\nKEEP_CONNECTION=AUTO\n");
  }
}

TEST (FoldSessionExpiry, JdbcKeptSessionExpires)
{
  const root &r = server_environment::instance ();
  seat_holders hold (r.db, r.broker_port, 9);
  ASSERT_EQ (hold.held, 9);
  const std::string output = r.java_output ("KeepConnection", {std::to_string (r.broker_port), r.db, "expire", "8"});
  EXPECT_NE (output.find ("after the timeout A read"), std::string::npos) << output;
  EXPECT_NE (output.find ("KEEP: SUCCESS expire"), std::string::npos) << output;
}

int
main (int argc, char **argv)
{
  // FOLD_TEST_REAL_SESSION_TIMEOUT=1 leaves the server its 60 seconds: the test must then fail (the control
  // that the shortened times change how long the test takes, not what it judges).
  if (env_or ("FOLD_TEST_REAL_SESSION_TIMEOUT", "0") != "1")
    {
      server_environment::instance ().server_extra = {{"CUBRID_UNIT_TEST_SESSION_STATE_TIMEOUT", "3"},
	{"CUBRID_UNIT_TEST_SESSION_CONTROL_PERIOD", "1"}
      };
    }
  return fold_test::run_all (argc, argv, new server_environment ("fexpire", std::string (root::SESSION_PARAMETERS)
							       + "max_clients=10\nreserved_dba_clients=0\n", brokers));
}
