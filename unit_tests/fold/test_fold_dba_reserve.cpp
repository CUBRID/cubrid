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

// The DBA reserve (reserved_dba_clients, #671): with every normal seat taken (max_clients=10), a member of the DBA
// group still connects, through the broker and with a thin csql, until the reserve is full; any other user's broker
// connection is sent back to the broker after its login and waits there for a normal seat (#672), a thin csql of
// any other user is refused with -669; an admin tool keeps its own seat. A DBA session in the reserve moves to a
// normal seat a session gives back, so the reserve is free again for the next DBA, until a public connection takes
// that normal seat at its login.

#include "fold_test_cci.hpp"

#include <thread>

using namespace fold_test;

namespace
{
  const char *BROKER = "FRESV";

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section (BROKER, 0, "MIN_NUM_APPL_SERVER     =20\nMAX_NUM_APPL_SERVER     =20\nKEEP_CONNECTION         =ON\n");
  }

  // A broker session of `user` that holds its seat until the end of the scope; empty when it was refused.
  std::unique_ptr<driver> session (const std::string &user, std::string *refusal = nullptr, int login_ms = 5000)
  {
    std::unique_ptr<driver> d (new driver);
    cci_outcome o = d->connect (R ().db, R ().broker_port, user, "", "login_timeout=" + std::to_string (login_ms));
    if (o)
      {
	o = d->sql ("select 1");
      }
    if (!o)
      {
	if (refusal != nullptr)
	  {
	    *refusal = o.text ();
	  }
	return nullptr;
      }
    return d;
  }

  // Ten public sessions: every normal seat taken.
  std::vector<std::unique_ptr<driver>> fill ()
  {
    std::vector<std::unique_ptr<driver>> seats;
    for (int i = 0; i < 10; i++)
      {
	seats.push_back (session ("public"));
	EXPECT_NE (seats.back (), nullptr) << "normal seat " << i;
      }
    return seats;
  }

  template <typename P> bool wait_for (P predicate, double seconds)
  {
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::duration<double> (seconds);
    while (std::chrono::steady_clock::now () < deadline)
      {
	if (predicate ())
	  {
	    return true;
	  }
	usleep (200 * 1000);
      }
    return predicate ();
  }

  bool refused_as_exceeded (const std::string &text)
  {
    return text.find ("-669") != std::string::npos || lower (text).find ("max clients") != std::string::npos
	   || lower (text).find ("clients exceeded") != std::string::npos;
  }

  class FoldDbaReserve : public ::testing::Test
  {
    protected:
      void SetUp () override
      {
	static bool users = false;
	if (!users)
	  {
	    // dbm is a member of the DBA group, not the dba user
	    ASSERT_EQ (R ().csql ({"-c", "create user dbm groups dba"}, "").status, 0);
	    users = true;
	  }
      }
  };
}

// Every normal seat taken: the DBA connects, through the broker, with a thin csql, and as a member of the DBA
// group; public does not: its broker connection waits for a seat until the driver's login timeout, its thin csql is
// refused with -669.
TEST_F (FoldDbaReserve, DbaConnectsWhenNormalSeatsAreFull)
{
  auto seats = fill ();

  std::string refusal;
  EXPECT_EQ (session ("public", &refusal), nullptr);
  EXPECT_FALSE (refused_as_exceeded (refusal)) << "waits, is not refused at its login: " << refusal;

  const auto csql_public = R ().csql ({"-c", "select 1"}, "", "public");
  EXPECT_NE (csql_public.status, 0) << csql_public.output;
  EXPECT_TRUE (refused_as_exceeded (csql_public.output)) << csql_public.output;

  {
    auto dba = session ("dba");
    EXPECT_NE (dba, nullptr);
    const auto csql_dba = R ().csql ({"-c", "select 1"}, "");
    EXPECT_EQ (csql_dba.status, 0) << csql_dba.output;
  }
  {
    auto dbm = session ("dbm", &refusal);
    EXPECT_NE (dbm, nullptr) << refusal;
  }
  // the reserve seats came back: a DBA still connects, public still does not
  EXPECT_NE (session ("dba"), nullptr);
  EXPECT_EQ (session ("public"), nullptr);
}

// The reserve full (reserved_dba_clients=2): the next DBA waits in the broker for a seat; an admin tool keeps its seat.
TEST_F (FoldDbaReserve, ReserveFullRefusesTheNextDba)
{
  auto seats = fill ();
  auto first = session ("dba");
  auto second = session ("dbm");
  ASSERT_NE (first, nullptr);
  ASSERT_NE (second, nullptr);

  std::string refusal;
  EXPECT_EQ (session ("dba", &refusal), nullptr);
  const auto csql_dba = R ().csql ({"-c", "select 1"}, "");
  EXPECT_NE (csql_dba.status, 0) << csql_dba.output;

  const auto lock = R ().run ({"cubrid", "lockdb", "-o", "/dev/null", R ().db});
  EXPECT_EQ (lock.status, 0) << lock.output;
}

// A public session ends: a DBA session of the reserve moves to its normal seat, so the reserve has a seat for the next
// DBA; a public connection that comes takes that normal seat at its login and the DBA counts in the reserve again.
// The non-DBA sessions stay at max_clients, and the reserve is a DBA's only.
TEST_F (FoldDbaReserve, ReservedDbaMovesToAFreedNormalSeat)
{
  auto seats = fill ();
  auto first = session ("dba");
  auto second = session ("dbm");
  ASSERT_NE (first, nullptr);
  ASSERT_NE (second, nullptr);
  ASSERT_EQ (session ("dba"), nullptr) << "the reserve is full";

  seats.pop_back ();		// a public session ends
  ASSERT_TRUE (wait_for ([] { return session ("dba") != nullptr; }, 10)) << "the reserve has a seat again";
  auto retaken = session ("public");
  ASSERT_NE (retaken, nullptr) << "the normal seat goes to the next public connection";
  EXPECT_EQ (session ("dba"), nullptr) << "the DBA counts in the reserve again: it is full";
  EXPECT_EQ (session ("public"), nullptr) << "the normal seats are full";
  retaken.reset ();
  EXPECT_TRUE (wait_for ([] { return session ("dba") != nullptr; }, 10)) << "the reserve has a seat again";
}

// Every normal seat taken: a public broker connection waits (its login in the reserve sends it back to the broker),
// and gets the normal seat a session gives back, within the driver's login timeout.
TEST_F (FoldDbaReserve, PublicWaitsForTheSeatGivenBack)
{
  auto seats = fill ();
  const auto started = std::chrono::steady_clock::now ();
  std::thread give_back ([&seats] { sleep (3); seats.pop_back (); });
  std::string refusal;
  auto waited = session ("public", &refusal, 30000);
  give_back.join ();
  EXPECT_NE (waited, nullptr) << refusal;
  EXPECT_GE (std::chrono::steady_clock::now () - started, std::chrono::seconds (3)) << "it waited for the seat";
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fresv", std::string (root::SESSION_PARAMETERS)
							       + "max_clients=10\nreserved_dba_clients=2\n", brokers));
}
