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

// Logins of driver sessions and of a csql: the server checks the password by a challenge
// (CBRD-27445), and a session inside the server logs in through the same check.

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("LOGIN", 0, "MIN_NUM_APPL_SERVER=2\nMAX_NUM_APPL_SERVER=2\n");
  }

  // The user a new driver session runs as, or "ERR <code> <message>".
  std::string login (const std::string &user, const std::string &password)
  {
    driver d;
    const auto connected = d.connect (R ().db, R ().broker_port, user, password);
    if (!connected)
      {
	return "ERR " + connected.text ();
      }
    const auto current = d.sql ("SELECT CURRENT_USER");
    return current ? current.value () : "ERR " + current.text ();
  }

  int transactions_of (const std::string &user)
  {
    const auto list = R ().run ({"cubrid", "tranlist", R ().db});
    EXPECT_EQ (list.status, 0) << list.output;
    int count = 0;
    for (const auto &line : lines (lower (list.output)))
      {
	count += line.find (user) != std::string::npos;
      }
    return count;
  }
}

class FoldLogin : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "CREATE USER u647 PASSWORD 'pw647'; CREATE USER n647;"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

TEST_F (FoldLogin, UserWithPassword)
{
  EXPECT_EQ (login ("u647", "pw647"), "U647");
}

TEST_F (FoldLogin, UserWithoutPassword)
{
  EXPECT_EQ (login ("n647", ""), "N647");
}

TEST_F (FoldLogin, Dba)
{
  EXPECT_EQ (login ("dba", ""), "DBA");
}

TEST_F (FoldLogin, WrongPasswordIsRefused)
{
  EXPECT_EQ (login ("u647", "wrong").rfind ("ERR ", 0), 0u);
}

TEST_F (FoldLogin, PasswordForUserWithoutOneIsRefused)
{
  EXPECT_EQ (login ("n647", "extra").rfind ("ERR ", 0), 0u);
}

TEST_F (FoldLogin, UnknownUserIsRefused)
{
  EXPECT_EQ (login ("nobody647", "x").rfind ("ERR ", 0), 0u);
}

TEST_F (FoldLogin, EmptyPasswordForUserWithOneIsRefused)
{
  EXPECT_EQ (login ("u647", "").rfind ("ERR ", 0), 0u);
}

// Ten refused logins leave no transaction of that user, and the next right login works. The
// control: an open session of the user is counted by the same look.
TEST_F (FoldLogin, RefusedLoginsLeaveNoTransaction)
{
  for (int i = 1; i <= 10; i++)
    {
      EXPECT_EQ (login ("u647", "bad" + std::to_string (i)).rfind ("ERR ", 0), 0u);
    }
  EXPECT_EQ (transactions_of ("u647"), 0);
  EXPECT_EQ (login ("u647", "pw647"), "U647");
  driver held;
  ASSERT_TRUE (held.connect (R ().db, R ().broker_port, "u647", "pw647"));
  ASSERT_TRUE (held.sql ("SELECT CURRENT_USER"));
  EXPECT_GE (transactions_of ("u647"), 1);
}

TEST_F (FoldLogin, CsqlWithRightPassword)
{
  const auto r = R ().csql ({"-p", "pw647", "-c", "SELECT CURRENT_USER"}, "", "u647");
  EXPECT_NE (r.output.find ("U647"), std::string::npos) << r.output;
}

TEST_F (FoldLogin, CsqlWithWrongPasswordIsRefused)
{
  const auto r = R ().csql ({"-p", "wrong", "-c", "SELECT CURRENT_USER"}, "", "u647");
  EXPECT_NE (r.status, 0) << r.output;
  EXPECT_EQ (r.output.find ("U647"), std::string::npos) << r.output;
}

// login () inside a session: a user who is not DBA switches with the right password only.
TEST_F (FoldLogin, SwitchUserWithRightPassword)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, R ().broker_port, "n647", ""));
  const auto switched = d.sql ("CALL login ('u647', 'pw647') ON CLASS db_user");
  EXPECT_TRUE (switched) << switched.text ();
  EXPECT_EQ (d.sql ("SELECT CURRENT_USER").value (), "U647");
}

TEST_F (FoldLogin, SwitchUserWithWrongPasswordStays)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, R ().broker_port, "n647", ""));
  EXPECT_FALSE (d.sql ("CALL login ('u647', 'wrong') ON CLASS db_user"));
  EXPECT_EQ (d.sql ("SELECT CURRENT_USER").value (), "N647");
}

TEST_F (FoldLogin, DbaSwitchesWithoutPassword)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, R ().broker_port, "dba", ""));
  const auto switched = d.sql ("CALL login ('u647', '') ON CLASS db_user");
  EXPECT_TRUE (switched) << switched.text ();
  EXPECT_EQ (d.sql ("SELECT CURRENT_USER").value (), "U647");
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("flogin", root::SESSION_PARAMETERS, brokers));
}
