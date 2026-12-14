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

// What a JDBC client finds in its session after the session yielded its seat and was resumed
// (KEEP_CONNECTION=AUTO, max_clients=10 with eight seats held by sessions of the ON broker: the client's yield takes
// one seat inside a transaction and asks for the last one):
// transaction settings, client parameters and the login () user (CBRD-27950); a routine inside a statement
// (CBRD-27579); a routine's SQL as a deadlock victim (CBRD-26793). The reconnect is the JDBC driver's, so the client
// is java/KeptSession.java; each test judges the observations of one of its scenarios.

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  enum { AUTO = 0, ON = 1 };

  std::string brokers (const root &r)
  {
    return r.broker_section ("KSAUTO", AUTO, "MIN_NUM_APPL_SERVER=1\nMAX_NUM_APPL_SERVER=1\nSQL_LOG=ON\n"
			     "KEEP_CONNECTION=AUTO\n")
	   + r.broker_section ("KSON", ON, "MIN_NUM_APPL_SERVER=4\nMAX_NUM_APPL_SERVER=4\nSQL_LOG=ON\n");
  }

  // The scenario's observations on one line, "name value|name value|...| <number of DONE lines>".
  std::string scenario (int broker, const std::vector<std::string> &args)
  {
    std::vector<std::string> all = {std::to_string (R ().broker_port + broker), R ().db};
    all.insert (all.end (), args.begin (), args.end ());
    std::string line;
    int done = 0;
    for (const auto &l : lines (R ().java_output ("KeptSession", all)))
      {
	if (l.rfind ("OBS ", 0) == 0)
	  {
	    line += l.substr (4) + "|";
	  }
	done += l.rfind ("DONE", 0) == 0;
      }
    return line + " " + std::to_string (done);
  }

  void expect_scenario (int broker, const std::vector<std::string> &args, const std::string &pattern)
  {
    // an AUTO scenario's yield (KeptSession.java) gets the last seat only by a yield; its probe's second connection
    // fits in the two seats left
    std::unique_ptr<seat_holders> hold (broker == AUTO ? new seat_holders (R ().db, R ().broker_port + ON, 8)
					: nullptr);
    ASSERT_TRUE (hold == nullptr || hold->held == 8);
    const std::string line = scenario (broker, args);
    EXPECT_TRUE (std::regex_search (line, std::regex (pattern + "$"))) << line << "\nwanted: " << pattern;
  }
}

class FoldKeptSession : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "CREATE USER m653u; CREATE USER m653v PASSWORD 'pw1'; CREATE USER m653n;"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

TEST_F (FoldKeptSession, TransactionSettingsSurviveResume)
{
  expect_scenario (AUTO, {"tran"},
		   "before rc wait 5s OK\\|set OK OK\\|set_sql rr wait 3s ERR [-0-9]+\\|resumed rr wait 3s ERR [-0-9]+\\| 1");
}

TEST_F (FoldKeptSession, ClientParametersSurviveResume)
{
  expect_scenario (AUTO, {"prm"}, "q1 m653\\|q2 m653\\|q3 ERR [-0-9]+\\| 1");
}

TEST_F (FoldKeptSession, DbaLoginUserSurvivesResume)
{
  expect_scenario (AUTO, {"login", "dba", "", "m653u", ""}, "u1 M653U\\|u2 M653U\\|u3 M653U\\|u4 M653U\\| 1");
}

// A user who is not DBA switched with a password: the resume cannot log in again without it.
TEST_F (FoldKeptSession, PasswordLoginIsNotRestoredForNonDba)
{
  expect_scenario (AUTO, {"login", "m653n", "", "m653v", "pw1"},
		   "u1 M653V\\|u2 ERR -1422\\|u3 ERR -1422\\|u4 ERR -1422\\| 1");
}

TEST_F (FoldKeptSession, NonDbaLoginWithoutPasswordSurvivesResume)
{
  expect_scenario (AUTO, {"login", "m653n", "", "m653u", ""}, "u1 M653U\\|u2 M653U\\|u3 M653U\\|u4 M653U\\| 1");
}

TEST_F (FoldKeptSession, RoutineInsideStatement)
{
  expect_scenario (ON, {"sp"}, "commit_in_query ERR -889\\|dml_in_query ERR -889\\|write_other_in_dml OK\\|"
		   "write_same_in_dml ERR -889\\|call_alone OK\\|rows 1 2\\| 1");
}

TEST_F (FoldKeptSession, RoutineSqlAsDeadlockVictim)
{
  expect_scenario (ON, {"victim"}, "a_call (OK b_call ERR -72|ERR -72 b_call OK)\\|"
		   "commit (OK ERR -?[0-9]+|ERR -?[0-9]+ OK|OK OK)\\|rows (1 10|10 1)\\| 1");
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fkept", std::string (root::SESSION_PARAMETERS)
							       + "stored_procedure=yes\nmax_clients=10\nreserved_dba_clients=0\n",
							       brokers));
}
