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

// The LOB requests of a driver session (create, write, read of a LOB's storage) under the write
// gates: a session inside the server asks the same check as a statement does. Through a read-write
// and a read-only broker, on a normal server and on a read_only=yes server.

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  const int ER_DB_NO_MODIFICATIONS = -581;

  root &R ()
  {
    return server_environment::instance ();
  }

  enum { RW = 0, RO = 1 };

  std::string brokers (const root &r)
  {
    const char *slots = "MIN_NUM_APPL_SERVER=3\nMAX_NUM_APPL_SERVER=3\n";
    return r.broker_section ("LOBRW", RW, std::string (slots) + "ACCESS_MODE=RW\n")
	   + r.broker_section ("LOBRO", RO, std::string (slots) + "ACCESS_MODE=RO\n");
  }

  void open (driver &d, int broker)
  {
    const auto connected = d.connect (R ().db, R ().broker_port + broker);
    ASSERT_TRUE (connected) << connected.text ();
    ASSERT_TRUE (d.autocommit (false));
  }

  int lob_files ()
  {
    int count = 0;
    const auto lob = R ().dir / "databases" / R ().db / "lobfile";
    if (fs::exists (lob))
      {
	for (const auto &entry : fs::recursive_directory_iterator (lob))
	  {
	    count += entry.is_regular_file ();
	  }
      }
    return count;
  }

  struct lob_step
  {
    std::string at;		// the driver call that failed: new, write, insert, select, read; "" when none did
    int code = 0;
    long long length = -1;
    long long sum = -1;
  };

  // The driver's calls of a LOB write: a new LOB, its bytes, an INSERT with the locator.
  lob_step lob_write (driver &d, const std::string &table, int id, int bytes)
  {
    lob_step step;
    T_CCI_ERROR error = {};
    T_CCI_BLOB blob = nullptr;
    std::string data ((size_t) bytes, '\0');
    for (int k = 0; k < bytes; k++)
      {
	data[ (size_t) k] = (char) (k * 7 + 1);
      }
    int rc = cci_blob_new (d.handle (), &blob, &error);
    step.at = "new";
    if (rc >= 0)
      {
	rc = cci_blob_write (d.handle (), blob, 0, bytes, data.data (), &error);
	step.at = "write";
      }
    if (rc >= 0)
      {
	step.at = "insert";
	const std::string statement = "INSERT INTO " + table + " VALUES (" + std::to_string (id) + ", ?)";
	const int request = cci_prepare (d.handle (), statement.c_str (), 0, &error);
	rc = request;
	if (rc >= 0)
	  {
	    rc = cci_bind_param (request, 1, CCI_A_TYPE_BLOB, blob, CCI_U_TYPE_BLOB, CCI_BIND_PTR);
	  }
	if (rc >= 0)
	  {
	    rc = cci_execute (request, 0, 0, &error);
	  }
	if (request >= 0)
	  {
	    cci_close_req_handle (request);
	  }
      }
    if (blob != nullptr)
      {
	cci_blob_free (blob);
      }
    if (rc >= 0)
      {
	step.at.clear ();
      }
    else
      {
	step.code = error.err_code != 0 ? error.err_code : rc;
      }
    return step;
  }

  // The driver's calls of a LOB read: SELECT the locator, read its bytes.
  lob_step lob_read (driver &d, const std::string &table, int id)
  {
    lob_step step;
    T_CCI_ERROR error = {};
    T_CCI_BLOB blob = nullptr;
    int indicator = 0;
    step.at = "select";
    const std::string statement = "SELECT b FROM " + table + " WHERE id = " + std::to_string (id);
    const int request = cci_prepare (d.handle (), statement.c_str (), 0, &error);
    int rc = request;
    if (rc >= 0 && (rc = cci_execute (request, 0, 0, &error)) >= 0
	&& (rc = cci_cursor (request, 1, CCI_CURSOR_FIRST, &error)) >= 0 && (rc = cci_fetch (request, &error)) >= 0
	&& (rc = cci_get_data (request, 1, CCI_A_TYPE_BLOB, &blob, &indicator)) >= 0)
      {
	step.at = "read";
	step.length = cci_blob_size (blob);
	std::string data ((size_t) step.length, '\0');
	rc = cci_blob_read (d.handle (), blob, 0, (int) step.length, data.data (), &error);
	if (rc >= 0)
	  {
	    step.sum = 0;
	    for (int k = 0; k < rc; k++)
	      {
		step.sum += (unsigned char) data[ (size_t) k];
	      }
	  }
      }
    if (request >= 0)
      {
	cci_close_req_handle (request);
      }
    if (blob != nullptr)
      {
	cci_blob_free (blob);
      }
    if (rc >= 0)
      {
	step.at.clear ();
      }
    else
      {
	step.code = error.err_code != 0 ? error.err_code : rc;
      }
    return step;
  }

  const long long SUM_3000 = 382356;	// the bytes lob_write makes for 3000

  // A read-write session's LOB work on a normal server; leaves rows 1, 2 and 11 in `table`.
  void write_scenario (const std::string &table)
  {
    const auto made = R ().csql ({"-c", "CREATE TABLE " + table + " (id INT PRIMARY KEY, b BLOB);"}, "");
    ASSERT_EQ (made.status, 0) << made.output;
    driver d;
    ASSERT_NO_FATAL_FAILURE (open (d, RW));
    auto step = lob_write (d, table, 1, 3000);
    ASSERT_EQ (step.at, "") << step.code;
    ASSERT_TRUE (d.commit ());
    step = lob_read (d, table, 1);
    ASSERT_EQ (step.at, "") << step.code;
    EXPECT_EQ (step.length, 3000);
    EXPECT_EQ (step.sum, SUM_3000);
    EXPECT_TRUE (d.sql ("INSERT INTO " + table + " VALUES (2, BIT_TO_BLOB(X'0102'))"));
    EXPECT_EQ (d.sql ("SELECT BLOB_TO_BIT(b) FROM " + table + " WHERE id = 2").value (), "0102");
    EXPECT_TRUE (d.sql ("INSERT INTO " + table + " SELECT id + 10, b FROM " + table));
    EXPECT_TRUE (d.sql ("UPDATE " + table + " SET b = BIT_TO_BLOB(X'03') WHERE id = 2"));
    EXPECT_TRUE (d.sql ("DELETE FROM " + table + " WHERE id = 12"));
    ASSERT_TRUE (d.commit ());
    step = lob_read (d, table, 11);
    EXPECT_EQ (step.at, "") << step.code;
    EXPECT_EQ (step.sum, SUM_3000);
    EXPECT_EQ (d.sql ("SELECT COUNT(*) FROM " + table).value (), "3");
    step = lob_write (d, table, 4, 500);
    EXPECT_EQ (step.at, "") << step.code;
    ASSERT_TRUE (d.rollback ());
    EXPECT_EQ (d.sql ("SELECT COUNT(*) FROM " + table).value (), "3");
  }
}

TEST (FoldLobGate, ReadWriteBrokerWritesReadsAndRollsBack)
{
  write_scenario ("lobt_rw");
}

// Through a read-only broker a LOB is read; the write is refused and the session goes on.
TEST (FoldLobGate, ReadOnlyBrokerReadsAndRefusesWrites)
{
  ASSERT_NO_FATAL_FAILURE (write_scenario ("lobt_ro"));
  const int files = lob_files ();
  driver d;
  ASSERT_NO_FATAL_FAILURE (open (d, RO));
  EXPECT_EQ (lob_read (d, "lobt_ro", 1).sum, SUM_3000);
  EXPECT_EQ (lob_write (d, "lobt_ro", 5, 500).code, ER_DB_NO_MODIFICATIONS);
  EXPECT_EQ (lob_read (d, "lobt_ro", 1).sum, SUM_3000);
  EXPECT_EQ (d.sql ("INSERT INTO lobt_ro VALUES (6, BIT_TO_BLOB(X'06'))").code, ER_DB_NO_MODIFICATIONS);
  EXPECT_EQ (d.sql ("SELECT BLOB_TO_BIT(b) FROM lobt_ro WHERE id = 2").value (), "03");
  d.commit ();
  EXPECT_EQ (d.sql ("SELECT COUNT(*) FROM lobt_ro").value (), "3");
  EXPECT_EQ (lob_files (), files);
}

class FoldLobGateReadOnlyServer : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      ASSERT_NO_FATAL_FAILURE (write_scenario ("lobt_s"));
      R ().stop_broker ();
      R ().stop_server ();
      ASSERT_NO_FATAL_FAILURE (R ().append_conf ("read_only=yes\n"));
      ASSERT_NO_FATAL_FAILURE (R ().start_server ());
      ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
    }

    // On a read_only=yes server a LOB is read (an internal BLOB/CLOB, CBRD-26929, is read as any value), a new one
    // is refused where the statement takes it, and the connection goes on. A value of up to 64 KB is bound with the
    // statement (CBRD-28456) and the statement is refused; a larger one is uploaded by cci_bind_param, which fails.
    void reads_and_refuses_writes (int broker)
    {
      const int files = lob_files ();
      driver d;
      ASSERT_NO_FATAL_FAILURE (open (d, broker));
      EXPECT_EQ (d.sql ("SELECT COUNT(*) FROM lobt_s").value (), "3");
      auto step = lob_read (d, "lobt_s", 1);
      EXPECT_EQ (step.at, "") << step.code;
      EXPECT_EQ (step.sum, SUM_3000);
      EXPECT_EQ (d.sql ("SELECT COUNT(*) FROM lobt_s").value (), "3");
      d.rollback ();
      step = lob_write (d, "lobt_s", 7, 500);
      EXPECT_EQ (step.at, "insert");
      EXPECT_EQ (step.code, ER_DB_NO_MODIFICATIONS);
      EXPECT_EQ (d.sql ("SELECT COUNT(*) FROM lobt_s").value (), "3");
      d.rollback ();
      step = lob_write (d, "lobt_s", 7, 100000);
      EXPECT_EQ (step.at, "insert");
      EXPECT_EQ (step.code, CCI_ER_DBMS);
      EXPECT_EQ (d.sql ("SELECT COUNT(*) FROM lobt_s").value (), "3");
      d.rollback ();
      EXPECT_EQ (lob_files (), files);
    }
};

TEST_F (FoldLobGateReadOnlyServer, ReadWriteBrokerReadsAndRefusesWrites)
{
  reads_and_refuses_writes (RW);
  driver d;
  ASSERT_NO_FATAL_FAILURE (open (d, RW));
  EXPECT_EQ (d.sql ("SELECT BLOB_TO_BIT(b) FROM lobt_s WHERE id = 2").value (), "03");
  EXPECT_EQ (d.sql ("INSERT INTO lobt_s VALUES (8, BIT_TO_BLOB(X'08'))").code, ER_DB_NO_MODIFICATIONS);
}

TEST_F (FoldLobGateReadOnlyServer, ReadOnlyBrokerReadsAndRefusesWrites)
{
  reads_and_refuses_writes (RO);
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("flob", root::SESSION_PARAMETERS, brokers));
}
