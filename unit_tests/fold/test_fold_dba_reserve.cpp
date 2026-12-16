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

#include <iostream>
#include <sys/stat.h>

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
    return r.broker_section (BROKER, 0,
			     "MIN_NUM_APPL_SERVER     =20\nMAX_NUM_APPL_SERVER     =20\nKEEP_CONNECTION         =ON\n")
	   + r.broker_section ("FRESVSSL", 1, "KEEP_CONNECTION=ON\nSSL=ON\nDIRECT_HANDOFF_SSL_DB=" + r.db + "\n");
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

// #672 S2: when one database's max_clients normal seats are full (and a non-DBA is waiting for one),
// a connection to another database behind the same broker connects at once (per-database wait lists).
TEST_F (FoldDbaReserve, OtherDatabaseConnectsWhenFirstServerIsFull)
{
  const std::string other = "fresvb";
  ASSERT_NO_FATAL_FAILURE (R ().add_database (other));
  auto seats = fill ();
  std::thread waiter ([]
  {
    driver w;
    (void) w.connect (R ().db, R ().broker_port, "public", "", "login_timeout=5000");
  });
  usleep (500 * 1000);
  const auto t0 = std::chrono::steady_clock::now ();
  driver d;
  const auto connected = d.connect (other, R ().broker_port, "public", "", "login_timeout=10000");
  const double elapsed = std::chrono::duration<double> (std::chrono::steady_clock::now () - t0).count ();
  EXPECT_TRUE (connected) << connected.text ();
  EXPECT_EQ (d.sql ("select 1").value (), "1");
  EXPECT_LT (elapsed, 3.0);
  d.disconnect ();
  seats.clear ();
  waiter.join ();
}

// #672 S4: kill -9 of the broker while a returned non-DBA connection waits leaves the server healthy.
TEST_F (FoldDbaReserve, BrokerKilledWhileConnectionWaitsLeavesServerHealthy)
{
  const pid_t server_before = R ().server_pid ();
  auto seats = fill ();
  bool connect_ok = true;
  std::thread waiter ([&connect_ok]
  {
    driver w;
    connect_ok = (bool) w.connect (R ().db, R ().broker_port, "public", "", "login_timeout=20000");
  });
  sleep (2);

  // Find and SIGKILL cub_broker of this root and of BROKER (not the SSL one).
  pid_t bpid = 0;
  const std::string mark = "CUBRID=" + R ().dir.string ();
  const std::string port = "UTS_PORT=" + std::to_string (R ().broker_port) + std::string (1, '\0');
  for (const auto &entry : fs::directory_iterator ("/proc"))
    {
      const std::string name = entry.path ().filename ().string ();
      if (name.find_first_not_of ("0123456789") != std::string::npos
	  || read_file (entry.path () / "comm") != "cub_broker\n")
	{
	  continue;
	}
      const std::string env = read_file (entry.path () / "environ");
      if (env.find (mark + std::string (1, '\0')) != std::string::npos && env.find (port) != std::string::npos)
	{
	  bpid = (pid_t) std::stoi (name);
	  break;
	}
    }
  ASSERT_GT (bpid, 0) << "cub_broker pid not found";
  kill (bpid, SIGKILL);
  waiter.join ();
  EXPECT_FALSE (connect_ok);
  seats.clear ();

  EXPECT_EQ (R ().server_pid (), server_before);
  const auto ok = R ().csql ({"-c", "select 1"}, "");
  EXPECT_EQ (ok.status, 0) << ok.output;

  R ().stop_broker ();
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
}

// #672 S5: kill -9 of the server while a connection waits makes the broker turn the waiter away promptly.
TEST_F (FoldDbaReserve, ServerKilledWhileConnectionWaitsTurnsWaiterAway)
{
  auto seats = fill ();
  bool connect_ok = true;
  double wait_secs = 0.0;
  std::thread waiter ([&connect_ok, &wait_secs]
  {
    const auto t0 = std::chrono::steady_clock::now ();
    driver w;
    connect_ok = (bool) w.connect (R ().db, R ().broker_port, "public", "", "login_timeout=30000");
    wait_secs = std::chrono::duration<double> (std::chrono::steady_clock::now () - t0).count ();
  });
  sleep (2);
  const pid_t spid = R ().server_pid ();
  ASSERT_GT (spid, 0);
  kill (spid, SIGKILL);
  waiter.join ();
  seats.clear ();
  EXPECT_FALSE (connect_ok);
  EXPECT_LT (wait_secs, 15.0) << "waiter hung instead of being turned away when server died";

  // Ensure server is running cleanly again before TearDown.
  if (!wait_for ([] { return R ().server_pid () > 0; }, 5))
    {
      ASSERT_NO_FATAL_FAILURE (R ().start_server ());
    }
  R ().note_server (R ().db);
  EXPECT_TRUE (wait_for ([] { return R ().csql ({"-c", "select 1"}, "").status == 0; }, 15));
}

// Every normal seat taken: a public JDBC connect waits until its connectTimeout (#729). In plaintext it logs in on a
// reserve seat and goes back to the broker to wait, after the broker's ack: -21141 (develop -21024). Over TLS it waits
// on the reserve seat, after the ack a server sends once it holds the connection: -21141 as well.
static void
public_connect_times_out (bool tls)
{
  auto seats = fill ();
  std::vector<std::string> args = {std::to_string (R ().broker_port + (tls ? 1 : 0)), R ().db, "busy", "10", "public"};
  if (tls)
    {
      args.push_back ("ssl");
    }
  const std::string output = R ().java_output ("KeepConnection", args, 120);
  const std::string mark = "KEEP: busy -21141 after ";
  const auto at = output.find (mark);
  ASSERT_NE (at, std::string::npos) << output;
  std::cout << output.substr (at, output.find ('\n', at) - at) << std::endl;
  const long waited = std::stol (output.substr (at + mark.size ()));
  EXPECT_GE (waited, 10000) << output;
  EXPECT_LT (waited, 13000) << output;
}

TEST_F (FoldDbaReserve, PublicConnectTimesOutWaitingForANormalSeat)
{
  public_connect_times_out (false);
}

TEST_F (FoldDbaReserve, PublicTlsConnectTimesOutWaitingOnAReserveSeat)
{
  public_connect_times_out (true);
}

int
main (int argc, char **argv)
{
  auto *environment = new server_environment ("fresv", std::string (root::SESSION_PARAMETERS)
      + "max_clients=10\nreserved_dba_clients=2\n", brokers);
  environment->before_start = [] (root &r)
  {
    // the SSL broker wants a private key only its owner reads
    const auto made = r.run ({"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=fresv",
			      "-keyout", (r.dir / "conf" / "cas_ssl_cert.key").string (), "-out", (r.dir / "conf" / "cas_ssl_cert.crt").string ()});
    ASSERT_EQ (made.status, 0) << made.output;
    chmod ((r.dir / "conf" / "cas_ssl_cert.key").c_str (), 0600);
  };
  return fold_test::run_all (argc, argv, environment);
}
