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

// A statement whose interrupt, lock timeout or deadlock was cleared by the code that got it sends nothing more to
// the server (CBRD-27549): the request is refused with the cleared error, so the statement changed nothing, and
// the transaction commits what came before it. The next statement starts afresh. A thin tool runs no statement
// that could be refused. What the server handles itself (the lock timeout a click counter ignores) fails nothing.
//
// fault_injection_ids=1100000 makes the client half set an interrupt and clear it right before each query it
// asks the server to execute.

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  const std::string FI_ON = "set system parameters 'fault_injection_ids=1100000'";
  const std::string FI_OFF = "set system parameters 'fault_injection_ids=0'";

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("STMTFAIL", 0);
  }

  void sql (const std::string &statements)
  {
    const auto r = R ().csql ({"-c", statements}, "");
    ASSERT_EQ (r.status, 0) << r.output;
  }

  std::string ids ()
  {
    const auto r = R ().csql ({"-l", "-c", "select group_concat (id order by id) as ids from t"}, "");
    const size_t at = r.output.find ("ids: ");
    return at == std::string::npos ? r.output : r.output.substr (at + 5, r.output.find ('\n', at) - at - 5);
  }
}

class FoldStmtFail : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      sql ("create table t (id int primary key, c int); create serial s747");
    }

    void SetUp () override
    {
      sql ("delete from t; insert into t values (100, 0)");
    }

    void TearDown () override
    {
      sql (FI_OFF);
    }
};

// csql, no auto commit: the INSERT whose execution request is refused fails with the interrupt and leaves nothing
// to undo, so the COMMIT keeps the rows before and after it. Without the refusal the row reaches the server and the
// COMMIT is refused with -1418.
TEST_F (FoldStmtFail, CsqlStatementSendsNothingAfterClearedError)
{
  const auto r = R ().csql ({"--no-auto-commit"},
			    "insert into t values (1, 0);\n" + FI_ON + ";\ninsert into t values (2, 0);\n" + FI_OFF
			    + ";\ninsert into t values (3, 0);\ncommit;\n");
  EXPECT_NE (lower (r.output).find ("interrupted"), std::string::npos) << r.output;
  EXPECT_EQ (r.output.find ("-1418"), std::string::npos) << r.output;
  EXPECT_EQ (ids (), "'1,3,100'") << r.output;
}

// The same through a driver session: the CAS statement fails with the interrupt and the commit keeps the first row.
TEST_F (FoldStmtFail, DriverStatementSendsNothingAfterClearedError)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, R ().broker_port));
  ASSERT_TRUE (d.autocommit (false));
  ASSERT_TRUE (d.sql ("insert into t values (1, 0)"));
  ASSERT_TRUE (d.sql (FI_ON));
  const auto refused = d.sql ("insert into t values (2, 0)");
  ASSERT_TRUE (d.sql (FI_OFF));
  EXPECT_FALSE (refused);
  EXPECT_NE (lower (refused.message).find ("interrupted"), std::string::npos) << refused.text ();
  const auto committed = d.commit ();
  EXPECT_TRUE (committed) << committed.text ();
  EXPECT_EQ (ids (), "'1,100'");
}

// A thin unloaddb asks the server to execute its own queries (the serials) and opens no statement scope, as a tool
// on a connection of its own: nothing refuses them.
TEST_F (FoldStmtFail, ThinToolHasNoStatementToFail)
{
  sql (FI_ON);
  const fs::path out = R ().dir / "unload747";
  fs::create_directories (out);
  const auto r = R ().run ({"cubrid", "unloaddb", "-C", "-u", "dba", "--schema-only", "-O", out.string (), R ().db});
  sql (FI_OFF);
  EXPECT_EQ (r.status, 0) << r.output;
  EXPECT_NE (read_file (out / (R ().db + "_schema")).find ("s747"), std::string::npos) << r.output;
}

// SELECT INCR waits for the row another transaction holds, times out, and the server ignores the timeout, as it
// does for a click counter: the statement succeeds (no row) and the counter stays. Without auto commit, so that no
// commit at the end of the execution hides a failure.
TEST_F (FoldStmtFail, LockTimeoutTheServerIgnoresFailsNothing)
{
  driver holder;
  ASSERT_TRUE (holder.connect (R ().db, R ().broker_port));
  ASSERT_TRUE (holder.autocommit (false));
  ASSERT_TRUE (holder.sql ("update t set c = c where id = 100"));
  const auto r = R ().csql ({"--no-auto-commit"},
			    "set transaction lock timeout 1;\nselect incr (c) from t where id = 100;\nrollback;\n");
  ASSERT_TRUE (holder.rollback ());
  EXPECT_EQ (r.output.find ("ERROR"), std::string::npos) << r.output;
  EXPECT_NE (r.output.find ("0 row selected"), std::string::npos) << r.output;
}

// A thin csql that goes on after errors (-e) and ends on a failed statement leaves its failure count, which the next
// request of a csql sets again: the session thread ends without complaint and the server takes the next session.
TEST_F (FoldStmtFail, ContinueOnErrorCsqlEndsOnAFailedStatement)
{
  const auto r = R ().csql ({"-e"}, "select * from no_such_table;\n");
  EXPECT_NE (r.output.find ("no_such_table"), std::string::npos) << r.output;
  const auto after = R ().csql ({"-c", "select 1 from db_root"}, "");
  EXPECT_EQ (after.status, 0) << after.output;
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fstmtf", std::string (root::SESSION_PARAMETERS),
			     brokers));
}
