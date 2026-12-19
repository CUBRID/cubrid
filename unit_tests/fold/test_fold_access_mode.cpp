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

// The write gates of a driver session: the ACCESS_MODE of the broker it came through (RW, RO, SO)
// and the server's read_only. A session inside the server is the client type of its broker.

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  const int ER_DB_NO_MODIFICATIONS = -581;

  root &R ()
  {
    return server_environment::instance ();
  }

  enum { RW = 0, RO = 1, SO = 2 };

  std::string brokers (const root &r)
  {
    const char *slots = "MIN_NUM_APPL_SERVER=3\nMAX_NUM_APPL_SERVER=3\n";
    return r.broker_section ("AMRW", RW, std::string (slots) + "ACCESS_MODE=RW\n")
	   + r.broker_section ("AMRO", RO, std::string (slots) + "ACCESS_MODE=RO\n")
	   + r.broker_section ("AMSO", SO, std::string (slots) + "ACCESS_MODE=SO\n");
  }

  void make_tables ()
  {
    const auto made = R ().csql ({"-c", "CREATE TABLE b3t (a INT); CREATE SERIAL b3s; INSERT INTO b3t VALUES (0);"}, "");
    ASSERT_EQ (made.status, 0) << made.output;
  }

  // A driver session with autocommit off, as an application server pool opens it.
  void open (driver &d, int broker)
  {
    const auto connected = d.connect (R ().db, R ().broker_port + broker);
    ASSERT_TRUE (connected) << connected.text ();
    ASSERT_TRUE (d.autocommit (false));
  }
}

class FoldAccessMode : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      make_tables ();
    }
};

TEST_F (FoldAccessMode, ReadWriteBrokerRunsWrites)
{
  driver d;
  ASSERT_NO_FATAL_FAILURE (open (d, RW));
  const auto before = d.sql ("SELECT COUNT(*) FROM b3t").value ();
  EXPECT_TRUE (d.sql ("INSERT INTO b3t VALUES (1)"));
  EXPECT_TRUE (d.savepoint ("sp1"));
  EXPECT_TRUE (d.sql ("SELECT b3s.NEXT_VALUE"));
  EXPECT_TRUE (d.sql ("CREATE TABLE b3d (x INT)"));
  EXPECT_TRUE (d.sql ("DROP TABLE b3d"));
  EXPECT_TRUE (d.commit ());
  EXPECT_EQ (d.sql ("SELECT COUNT(*) FROM b3t").value (), std::to_string (std::stoi (before) + 1));
}

// INSERT and DDL are refused and the session goes on with its next statement.
TEST_F (FoldAccessMode, ReadOnlyBrokerRefusesWritesAndGoesOn)
{
  driver d;
  ASSERT_NO_FATAL_FAILURE (open (d, RO));
  EXPECT_TRUE (d.sql ("SELECT COUNT(*) FROM b3t"));
  EXPECT_EQ (d.sql ("INSERT INTO b3t VALUES (2)").code, ER_DB_NO_MODIFICATIONS);
  EXPECT_TRUE (d.sql ("SELECT COUNT(*) FROM b3t"));
  EXPECT_EQ (d.sql ("CREATE TABLE b3d (x INT)").code, ER_DB_NO_MODIFICATIONS);
  d.savepoint ("sp2");
  d.sql ("SELECT b3s.NEXT_VALUE");
  d.commit ();
  EXPECT_TRUE (d.sql ("SELECT COUNT(*) FROM b3t"));
}

// A server without HA is active: a slave-only broker's session is refused at connect with the
// error a driver goes to its next host on, and the next read-write connect works.
TEST_F (FoldAccessMode, SlaveOnlyBrokerRefusesSessionOnActiveServer)
{
  driver refused;
  const auto connected = refused.connect (R ().db, R ().broker_port + SO);
  EXPECT_EQ (connected.code, CAS_ER_FREE_SERVER) << connected.text ();
  driver d;
  ASSERT_NO_FATAL_FAILURE (open (d, RW));
  EXPECT_TRUE (d.sql ("SELECT COUNT(*) FROM b3t"));
}

// A read-only session that opens and ends beside a read-write session changes nothing for it.
TEST_F (FoldAccessMode, ReadOnlySessionLeavesReadWriteSessionAlone)
{
  driver writer;
  ASSERT_NO_FATAL_FAILURE (open (writer, RW));
  EXPECT_TRUE (writer.sql ("INSERT INTO b3t VALUES (41)"));
  EXPECT_TRUE (writer.commit ());
  {
    driver reader;
    ASSERT_NO_FATAL_FAILURE (open (reader, RO));
    EXPECT_TRUE (reader.sql ("SELECT 1"));
    EXPECT_TRUE (writer.sql ("INSERT INTO b3t VALUES (42)"));
    EXPECT_TRUE (writer.commit ());
    EXPECT_EQ (reader.sql ("INSERT INTO b3t VALUES (44)").code, ER_DB_NO_MODIFICATIONS);
    reader.commit ();
  }
  EXPECT_TRUE (writer.sql ("INSERT INTO b3t VALUES (43)"));
  EXPECT_TRUE (writer.sql ("CREATE TABLE b3d (x INT)"));
  EXPECT_TRUE (writer.sql ("DROP TABLE b3d"));
  EXPECT_TRUE (writer.commit ());
}

class FoldAccessModeReadOnlyServer : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      ASSERT_NO_FATAL_FAILURE (make_tables ());
      R ().stop_broker ();
      R ().stop_server ();
      ASSERT_NO_FATAL_FAILURE (R ().append_conf ("read_only=yes\n"));
      ASSERT_NO_FATAL_FAILURE (R ().start_server ());
      ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
    }
};

// On a read_only=yes server a read-write session's writes are refused, also after another session
// connected and logged out in between.
TEST_F (FoldAccessModeReadOnlyServer, ReadWriteSessionIsRefusedWrites)
{
  driver d;
  ASSERT_NO_FATAL_FAILURE (open (d, RW));
  EXPECT_EQ (d.sql ("INSERT INTO b3t VALUES (51)").code, ER_DB_NO_MODIFICATIONS);
  d.rollback ();
  {
    driver other;
    ASSERT_NO_FATAL_FAILURE (open (other, RW));
    EXPECT_TRUE (other.sql ("SELECT 1"));
  }
  EXPECT_EQ (d.sql ("INSERT INTO b3t VALUES (52)").code, ER_DB_NO_MODIFICATIONS);
  d.rollback ();
  EXPECT_EQ (d.sql ("INSERT INTO b3t VALUES (53)").code, ER_DB_NO_MODIFICATIONS);
  d.rollback ();
  EXPECT_EQ (d.sql ("CREATE TABLE b3d (x INT)").code, ER_DB_NO_MODIFICATIONS);
  d.rollback ();
  driver count;
  ASSERT_NO_FATAL_FAILURE (open (count, RW));
  EXPECT_EQ (count.sql ("SELECT COUNT(*) FROM b3t").value (), "1");
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("faccess", root::SESSION_PARAMETERS, brokers));
}
