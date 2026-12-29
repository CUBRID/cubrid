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

// A driver with altHosts and a broker that refuses its session. A slave-only broker on a server
// without HA refuses at the header's ack, where a driver goes on to its next host; a refusal after
// the ack (a database no server of the host has) is the application's error. The JDBC driver is
// run as it is (java/AltHosts.java); the CCI driver is linked.

#include "fold_test_cci.hpp"
#include "fold_test_wire.hpp"

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  enum { RW = 0, SO = 2, ALT = 50 };

  std::string brokers (const root &r)
  {
    const char *slots = "MIN_NUM_APPL_SERVER=3\nMAX_NUM_APPL_SERVER=3\n";
    return r.broker_section ("AHRW", RW, std::string (slots) + "ACCESS_MODE=RW\n")
	   + r.broker_section ("AHSO", SO, std::string (slots) + "ACCESS_MODE=SO\n");
  }

  int port (int broker)
  {
    return R ().broker_port + broker;
  }

  std::string jdbc (int broker, const std::string &db, int alt = -1)
  {
    return R ().java ("AltHosts", {std::to_string (port (broker)), db, alt < 0 ? "-" : std::to_string (port (alt))});
  }

  // "OK <value>" or "ERR <code>": SELECT 1 on a CCI connection with altHosts.
  std::string cci (int broker, const std::string &db, int alt = -1)
  {
    driver d;
    const auto connected = d.connect (db, port (broker), "dba", "", std::string ("login_timeout=10000")
				      + (alt < 0 ? "" : "&altHosts=127.0.0.1:" + std::to_string (port (alt))));
    if (!connected)
      {
	return "ERR " + std::to_string (connected.code);
      }
    const auto one = d.sql ("SELECT 1");
    return one ? "OK " + one.value () : "ERR " + std::to_string (one.code);
  }

  bool starts_with (const std::string &text, const std::string &prefix)
  {
    return text.rfind (prefix, 0) == 0;
  }
}

TEST (FoldAltHosts, JdbcReadWriteBroker)
{
  EXPECT_EQ (jdbc (RW, R ().db), "OK 1");
}

TEST (FoldAltHosts, CciReadWriteBroker)
{
  EXPECT_EQ (cci (RW, R ().db), "OK 1");
}

TEST (FoldAltHosts, JdbcGoesToAltHostWhenSlaveOnlyBrokerRefuses)
{
  EXPECT_EQ (jdbc (SO, R ().db, RW), "OK 1");
}

TEST (FoldAltHosts, CciGoesToAltHostWhenSlaveOnlyBrokerRefuses)
{
  EXPECT_EQ (cci (SO, R ().db, RW), "OK 1");
}

// A database no server of the host has: the refusal comes after the ack, the alternate host is not dialed.
TEST (FoldAltHosts, JdbcUnknownDatabaseIsTheApplicationsError)
{
  wire::dial_counter alt (port (ALT));
  EXPECT_TRUE (starts_with (jdbc (RW, "nosuchdb", ALT), "ERR -677 ")) << jdbc (RW, "nosuchdb", ALT);
  EXPECT_EQ (alt.take (), 0);
}

TEST (FoldAltHosts, CciUnknownDatabaseIsTheApplicationsError)
{
  wire::dial_counter alt (port (ALT));
  EXPECT_EQ (cci (RW, "nosuchdb", ALT), "ERR -677");
  EXPECT_EQ (alt.take (), 0);
}

// Without altHosts the application sees the refusal of the slave-only broker.
TEST (FoldAltHosts, JdbcSlaveOnlyRefusalWithoutAltHosts)
{
  EXPECT_TRUE (starts_with (jdbc (SO, R ().db), "ERR -10017")) << jdbc (SO, R ().db);
}

TEST (FoldAltHosts, CciSlaveOnlyRefusalWithoutAltHosts)
{
  EXPECT_EQ (cci (SO, R ().db), "ERR -10017");
}

// The server stopped: no server of the host takes the broker's sessions, so both drivers dial
// their alternate host. Started again, the brokers serve as before.
TEST (FoldAltHostsServerDown, DriversDialAltHostThenServeAgain)
{
  wire::dial_counter alt (port (ALT));
  R ().stop_server ();
  EXPECT_TRUE (starts_with (jdbc (RW, R ().db, ALT), "ERR ")) << jdbc (RW, R ().db, ALT);
  EXPECT_GE (alt.take (), 1);
  EXPECT_TRUE (starts_with (cci (RW, R ().db, ALT), "ERR "));
  EXPECT_GE (alt.take (), 1);
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
  EXPECT_EQ (jdbc (RW, R ().db), "OK 1");
  EXPECT_EQ (cci (RW, R ().db), "OK 1");
  EXPECT_EQ (jdbc (SO, R ().db, RW), "OK 1");
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("falt", root::SESSION_PARAMETERS, brokers));
}
