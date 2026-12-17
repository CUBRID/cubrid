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

// KEEP_CONNECTION=AUTO with one free seat (max_clients=10, nine held by sessions inside a transaction): an idle
// session yields its seat to the next connect (its connection is closed, the session is kept), and its client resumes
// it with the session key and the password. The JDBC driver does the reconnect itself (java/KeepConnection.java); the key and
// the broker's control channel are driven by hand.

#include "fold_test_cci.hpp"
#include "fold_test_wire.hpp"

#include <iostream>
#include <sys/stat.h>

using namespace fold_test;

namespace
{
  const char *BROKER = "KEEPAUTO";

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section (BROKER, 0, "MIN_NUM_APPL_SERVER=1\nMAX_NUM_APPL_SERVER=1\nKEEP_CONNECTION=AUTO\n")
	   + r.broker_section ("KEEPSSL", 1, "KEEP_CONNECTION=AUTO\nSSL=ON\nDIRECT_HANDOFF_SSL_DB=" + r.db + "\n");
  }

  std::string jdbc_header ()
  {
    return std::string ("CUBRK") + std::string ("\x03\x4d\x00\x00\x00", 5);
  }

  struct attempt
  {
    wire::connection socket;
    bool accepted = false;
    std::string key;		// the 20 bytes of the session key (id and secret) of an accepted connect
    int code = 0;		// the error of a refused one
  };

  // A driver's connect; `key` resumes a kept session.
  attempt connect (const std::string &key = "", const std::string &password = "")
  {
    attempt a;
    a.socket = wire::connection::to_port (R ().broker_port, 90);
    a.socket.send (jdbc_header ());
    if (wire::get_be32 (a.socket.read (4), 0) != 0)
      {
	throw std::runtime_error ("broker ack is not 0");
      }
    std::string info = wire::db_info (R ().db, "dba", password);
    if (!key.empty ())
      {
	info.replace (608, 20, key);
      }
    a.socket.send (info);
    const std::string head = a.socket.read (8);
    const std::string body = a.socket.read (wire::get_be32 (head, 0));
    a.accepted = body.size () == 36;
    if (a.accepted)
      {
	a.key = body.substr (16, 20);
      }
    else
      {
	a.code = (int) wire::get_be32 (body, 4);
      }
    return a;
  }

  // END_TRAN (commit): after it the session is idle.
  void commit (wire::connection &c)
  {
    const std::string body = std::string (1, (char) 1) + wire::be32 (1) + std::string (1, (char) 1);
    c.send (wire::be32 ((uint32_t) body.size ()) + std::string ("\x00\xff\xff\xff", 4) + body);
    const std::string head = c.read (8);
    c.read (wire::get_be32 (head, 0));
  }

  // Whether the peer closes the connection (the yield).
  bool closed (wire::connection &c)
  {
    try
      {
	c.read (1);
	return false;
      }
    catch (const std::exception &e)
      {
	return std::string (e.what ()).find ("end of stream") != std::string::npos;
      }
  }

  void another_client_connects ()
  {
    driver d;
    const auto connected = d.connect (R ().db, R ().broker_port, "dba", "", "login_timeout=90000");
    ASSERT_TRUE (connected) << connected.text ();
    ASSERT_TRUE (d.sql ("SELECT COUNT(*) FROM db_root"));
  }

  std::string jdbc (const std::vector<std::string> &mode, int seconds = 300)
  {
    std::vector<std::string> args = {std::to_string (R ().broker_port), R ().db};
    args.insert (args.end (), mode.begin (), mode.end ());
    return R ().java_output ("KeepConnection", args, seconds);
  }
}

// Two JDBC clients share the one slot by yields, each keeps its session variable.
TEST (FoldKeepConnection, JdbcClientsShareOneSlotAndKeepTheirSessions)
{
  seat_holders hold (R ().db, R ().broker_port, 9);	// one seat left: a second connect needs a yield
  ASSERT_EQ (hold.held, 9);
  const std::string output = jdbc ({"resume"});
  EXPECT_NE (output.find ("KEEP: SUCCESS resume"), std::string::npos) << output;
}

// A session inside a transaction is not yielded: the second connect waits for the commit.
TEST (FoldKeepConnection, JdbcSessionInTransactionIsNotYielded)
{
  seat_holders hold (R ().db, R ().broker_port, 9);	// one seat left: a second connect needs a yield
  ASSERT_EQ (hold.held, 9);
  const std::string output = jdbc ({"intran"});
  EXPECT_NE (output.find ("KEEP: SUCCESS intran"), std::string::npos) << output;
}

// Every seat held inside a transaction: a JDBC connect waits for a seat until its connectTimeout, and ends after
// that time with "Request timed out". A plaintext driver waits after the broker's ack (the broker reads db_info to
// choose the database's wait list), so the code is -21141 where develop's driver, still waiting for a CAS's ack, gets
// -21024; a TLS driver is acked once a server holds it, so it waits for the ack and gets -21024 (#729).
static void
busy_connect_times_out (const std::vector<std::string> &mode, int code, long expected_ms)
{
  seat_holders hold (R ().db, R ().broker_port, 10);
  ASSERT_EQ (hold.held, 10);
  std::vector<std::string> args = {std::to_string (R ().broker_port + (mode.back () == "ssl" ? 1 : 0)), R ().db};
  args.insert (args.end (), mode.begin (), mode.end ());
  const std::string output = R ().java_output ("KeepConnection", args, 120);
  const std::string mark = "KEEP: busy " + std::to_string (code) + " after ";
  const auto at = output.find (mark);
  ASSERT_NE (at, std::string::npos) << output;
  std::cout << output.substr (at, output.find ('\n', at) - at) << std::endl;
  const long waited = std::stol (output.substr (at + mark.size ()));
  EXPECT_GE (waited, expected_ms) << output;
  EXPECT_LT (waited, expected_ms + 3000) << output;
  EXPECT_NE (output.find ("Request timed out"), std::string::npos) << output;
}

TEST (FoldKeepConnection, BusyServerConnectTimesOutAtConnectTimeout)
{
  busy_connect_times_out ({"busy", "10"}, -21141, 10000);
}

TEST (FoldKeepConnection, BusyServerConnectTimesOutAtDefaultConnectTimeout)
{
  busy_connect_times_out ({"busy", "default"}, -21141, 30000);
}

TEST (FoldKeepConnection, BusyServerTlsConnectTimesOutWaitingForTheAck)
{
  busy_connect_times_out ({"busy", "10", "dba", "ssl"}, -21024, 10000);
}

// The yield closes the idle connection; a resume needs the right secret and the right password,
// and answers the same session.
TEST (FoldKeepConnection, ResumeNeedsSecretAndPassword)
{
  seat_holders hold (R ().db, R ().broker_port, 9);	// one seat left: a second connect needs a yield
  ASSERT_EQ (hold.held, 9);
  try
    {
      auto first = connect ();
      ASSERT_TRUE (first.accepted) << first.code;
      ASSERT_NE (first.key.substr (12, 8), std::string (8, '\0')) << "a session of an AUTO broker has no secret";
      commit (first.socket);
      ASSERT_NO_FATAL_FAILURE (another_client_connects ());
      EXPECT_TRUE (closed (first.socket)) << "the idle session was not yielded";

      EXPECT_FALSE (connect (first.key, "wrong").accepted);
      std::string bad = first.key;
      bad[19] ^= 0x5A;
      EXPECT_FALSE (connect (bad).accepted);
      auto resumed = connect (first.key);
      ASSERT_TRUE (resumed.accepted) << resumed.code;
      EXPECT_EQ (resumed.key, first.key);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A RESET on the broker's control channel yields the idle session, and after a restart of the
// broker the session is still its client's.
TEST (FoldKeepConnection, ResetYieldsAndSessionOutlivesBrokerRestart)
{
  seat_holders hold (R ().db, R ().broker_port, 9);	// one seat left: a second connect needs a yield
  ASSERT_EQ (hold.held, 9);
  std::string key;
  try
    {
      auto first = connect ();
      ASSERT_TRUE (first.accepted) << first.code;
      key = first.key;
      commit (first.socket);
      auto control = wire::connection::to_unix (wire::local_socket_path (R ()));
      std::string name (32, '\0');
      name.replace (0, strlen (BROKER), lower (BROKER));		// a broker names itself in lower case
      control.send (wire::local_frame (1, wire::le32 (1) + name));	// HELLO of a broker of that name
      control.read (16);
      control.send (wire::local_frame (8, ""));				// RESET
      EXPECT_TRUE (closed (first.socket)) << "the idle session was not yielded by the reset";
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
  // the hand-made channel took the broker's place: a restarted broker opens its own again
  R ().stop_broker ();
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
  try
    {
      auto resumed = connect (key);
      ASSERT_TRUE (resumed.accepted) << resumed.code;
      EXPECT_EQ (resumed.key, key);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A server stop with a kept session and an open one ends both and the server.
TEST (FoldKeepConnection, ServerStopsWithKeptAndOpenSession)
{
  seat_holders hold (R ().db, R ().broker_port, 9);	// one seat left: a second connect needs a yield
  ASSERT_EQ (hold.held, 9);
  try
    {
      auto kept = connect ();
      ASSERT_TRUE (kept.accepted);
      commit (kept.socket);
      driver open;
      ASSERT_TRUE (open.connect (R ().db, R ().broker_port, "dba", "", "login_timeout=90000"));
      ASSERT_TRUE (open.sql ("SELECT COUNT(*) FROM db_root"));
      R ().stop_server ();
      EXPECT_EQ (R ().server_pid (), 0);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
}

int
main (int argc, char **argv)
{
  auto *environment = new server_environment ("fkeep", std::string (root::SESSION_PARAMETERS)
      + "max_clients=10\nreserved_dba_clients=0\n", brokers);
  environment->before_start = [] (root &r)
  {
    // the SSL broker wants a private key only its owner reads
    const auto made = r.run ({"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=fkeep",
			      "-keyout", (r.dir / "conf" / "cas_ssl_cert.key").string (), "-out", (r.dir / "conf" / "cas_ssl_cert.crt").string ()});
    ASSERT_EQ (made.status, 0) << made.output;
    chmod ((r.dir / "conf" / "cas_ssl_cert.key").c_str (), 0600);
  };
  return fold_test::run_all (argc, argv, environment);
}
