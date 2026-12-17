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

// A broker hands a driver's connection to the server, which runs its session. What the driver
// sees on the wire (the connect reply, the broker's health check, the out-of-band cancel), and
// what happens to a seat of the server (max_clients=10) when the broker or the server restarts under a session.

#include "fold_test_cci.hpp"
#include "fold_test_wire.hpp"

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("HANDOFF", 0, "MIN_NUM_APPL_SERVER=1\nMAX_NUM_APPL_SERVER=1\n")
	   + r.broker_section ("HANDOFF2", 1, "MIN_NUM_APPL_SERVER=1\nMAX_NUM_APPL_SERVER=1\n");
  }

  // The header of a JDBC driver of protocol version 13, without the session cancel flag.
  std::string jdbc_header ()
  {
    return std::string ("CUBRK") + std::string ("\x03\x4d\x00\x00\x00", 5);
  }

  struct raw_session
  {
    wire::connection socket;
    std::string state;		// the 4 bytes after the length
    std::string reply;		// the 36 bytes of the connect reply
  };

  raw_session raw_connect (int broker_index = 0)
  {
    raw_session s;
    s.socket = wire::connection::to_port (R ().broker_port + broker_index);
    s.socket.send (jdbc_header ());
    if (wire::get_be32 (s.socket.read (4), 0) != 0)
      {
	throw std::runtime_error ("broker ack is not 0");
      }
    s.socket.send (wire::db_info (R ().db));
    const std::string head = s.socket.read (8);
    if (wire::get_be32 (head, 0) != 36)
      {
	throw std::runtime_error ("connect reply of " + std::to_string ((int) wire::get_be32 (head, 0)) + " bytes");
      }
    s.state = head.substr (4);
    s.reply = s.socket.read (36);
    return s;
  }

  // An old driver's cancel: "QC", the token, the client's port, no session id.
  int cancel_by_token (uint32_t token, int client_port)
  {
    auto c = wire::connection::to_port (R ().broker_port, 10);
    c.send ("QC" + wire::be32 (token) + wire::be16 ((uint16_t) client_port) + std::string (2, '\0'));
    return (int) wire::get_be32 (c.read (4), 0);
  }

  double seconds_since (std::chrono::steady_clock::time_point start)
  {
    return std::chrono::duration<double> (std::chrono::steady_clock::now () - start).count ();
  }

  cci_outcome connect_and_read (driver &d, int login_seconds = 90)
  {
    const auto connected = d.connect (R ().db, R ().broker_port, "dba", "",
				      "login_timeout=" + std::to_string (login_seconds * 1000));
    return connected ? d.sql ("SELECT COUNT(*) FROM db_root") : connected;
  }
}

// The connect reply of a handed-over session: an active status, a token, protocol 12, a session key.
TEST (FoldHandoff, ConnectReplyOfHandedOverSession)
{
  try
    {
      auto s = raw_connect ();
      EXPECT_EQ (s.state[0], 1);
      EXPECT_NE (wire::get_be32 (s.reply, 0), 0u);
      EXPECT_TRUE ((s.reply[8] & 0x40) != 0 && (s.reply[8] & 0x3f) >= 12);
      EXPECT_NE (s.reply.substr (16, 20), std::string (20, '\0'));
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A health check (the dummy database name) is answered by the broker itself.
TEST (FoldHandoff, BrokerAnswersHealthCheck)
{
  try
    {
      auto c = wire::connection::to_port (R ().broker_port);
      c.send (jdbc_header ());
      EXPECT_EQ (wire::get_be32 (c.read (4), 0), 0u);
      std::string info (628, '\0');
      info.replace (0, 27, "___health_check_dummy_db___");
      c.send (info);
      EXPECT_EQ (wire::get_be32 (c.read (8), 0), 0u);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// The cancel of a protocol 13 driver carries its session id (the key's bytes 8..11): another token is refused, and so
// is the token alone, which broker.c refuses for a session whose driver always sends the id.
TEST (FoldHandoff, CancelNeedsTheSessionsToken)
{
  try
    {
      auto s = raw_connect ();
      const std::uint32_t token = wire::get_be32 (s.reply, 0);
      const std::uint32_t session_id = wire::get_be32 (s.reply, 16 + 8);
      const int port = s.socket.local_port ();
      EXPECT_EQ (wire::broker_cancel (R ().broker_port, token, port, session_id), 0);
      EXPECT_NE (wire::broker_cancel (R ().broker_port, token == 0x7FFFFFF0 ? 0x7FFFFFF1 : 0x7FFFFFF0, port,
				      session_id), 0);
      EXPECT_NE (cancel_by_token (token, port), 0);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A session's token is drawn at random (#673): positive (a driver reads a negative pid as an error),
// distinct across simultaneous live sessions (8 on one broker, and 8 across two brokers in front of
// one server), and none is a thread id of the server.
TEST (FoldHandoff, TokenIsNotAThreadOfTheServer)
{
  try
    {
      const std::string task_dir = "/proc/" + std::to_string (R ().server_pid ()) + "/task/";
      // 8 simultaneous live sessions through one broker: 8 distinct positive non-thread-id tokens.
      {
	std::vector<raw_session> live;
	std::vector<std::uint32_t> tokens;
	for (int i = 0; i < 8; i++)
	  {
	    live.push_back (raw_connect (0));
	    const std::uint32_t token = wire::get_be32 (live.back ().reply, 0);
	    EXPECT_GT (token, 0u);
	    EXPECT_LE (token, 0x7FFFFFFFu);
	    EXPECT_FALSE (fs::exists (task_dir + std::to_string (token)))
		<< "token " << token << " is a thread of the server";
	    tokens.push_back (token);
	  }
	std::sort (tokens.begin (), tokens.end ());
	EXPECT_EQ (std::unique (tokens.begin (), tokens.end ()), tokens.end ()) << "duplicate token among 8 live sessions";
      }
      // Two brokers in front of one server: 4 simultaneous sessions through each = 8 distinct tokens.
      {
	std::vector<raw_session> live;
	std::vector<std::uint32_t> tokens;
	for (int b = 0; b < 2; b++)
	  {
	    for (int i = 0; i < 4; i++)
	      {
		live.push_back (raw_connect (b));
		const std::uint32_t token = wire::get_be32 (live.back ().reply, 0);
		EXPECT_GT (token, 0u);
		EXPECT_LE (token, 0x7FFFFFFFu);
		EXPECT_FALSE (fs::exists (task_dir + std::to_string (token)))
		    << "token " << token << " is a thread of the server";
		tokens.push_back (token);
	      }
	  }
	std::sort (tokens.begin (), tokens.end ());
	EXPECT_EQ (std::unique (tokens.begin (), tokens.end ()), tokens.end ())
	    << "duplicate token across two brokers";
      }
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// The session answers a driver request (GET_DB_VERSION).
TEST (FoldHandoff, SessionAnswersRequest)
{
  try
    {
      auto s = raw_connect ();
      const std::string body = std::string (1, (char) 15) + wire::be32 (1) + std::string (1, '\0');
      s.socket.send (wire::be32 ((uint32_t) body.size ()) + std::string ("\x00\xff\xff\xff", 4) + body);
      const std::string head = s.socket.read (8);
      const std::string reply = s.socket.read (wire::get_be32 (head, 0));
      ASSERT_GE (reply.size (), 5u);
      EXPECT_GE ((int) wire::get_be32 (reply, 0), 0);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// The JDBC driver: DDL, bound DML, commit, Statement.cancel of a running statement, reconnect.
TEST (FoldHandoff, JdbcStatementsCancelAndReconnect)
{
  const std::string output = R ().java_output ("Handoff", {std::to_string (R ().broker_port), R ().db, "basic"});
  EXPECT_NE (output.find ("HANDOFF: cancel raised"), std::string::npos) << output;
  EXPECT_NE (output.find ("HANDOFF: SUCCESS basic"), std::string::npos) << output;
}

// Nine seats held, one left. A session that lives across a broker restart keeps the last seat, so a new connect
// waits at the new broker; the session's end gives the seat back to it (the seat hint reaches the new broker).
TEST (FoldHandoffRestart, SurvivorOfBrokerRestartHoldsItsSlot)
{
  seat_holders hold (R ().db, R ().broker_port, 9);
  ASSERT_EQ (hold.held, 9);
  auto survivor = std::make_unique<driver> ();
  ASSERT_TRUE (connect_and_read (*survivor));
  R ().stop_broker ();
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
  const auto start = std::chrono::steady_clock::now ();
  std::thread end_later ([&survivor]
  {
    usleep (15 * 1000 * 1000);
    EXPECT_TRUE (survivor->sql ("SELECT COUNT(*) FROM db_root"));
    survivor.reset ();
  });
  driver next;
  const auto read = connect_and_read (next);
  const double waited = seconds_since (start);
  end_later.join ();
  EXPECT_TRUE (read) << read.text ();
  EXPECT_GE (waited, 12.0);
  EXPECT_LT (waited, 55.0);
}

// Every seat taken: a server restart frees the seats of the sessions that died with it, and the broker sends the
// next connect to it.
TEST (FoldHandoffRestart, ServerRestartFreesDeadSessionsSlot)
{
  seat_holders hold (R ().db, R ().broker_port, 9);
  ASSERT_EQ (hold.held, 9);
  driver dead;
  ASSERT_TRUE (connect_and_read (dead));
  R ().stop_server ();
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
  const auto start = std::chrono::steady_clock::now ();
  driver next;
  const auto read = connect_and_read (next);
  EXPECT_TRUE (read) << read.text ();
  EXPECT_LT (seconds_since (start), 20.0);
}

// A server stop with an open session ends the session and the server.
TEST (FoldHandoffRestart, ServerStopsWithOpenSession)
{
  driver open;
  ASSERT_TRUE (connect_and_read (open));
  R ().stop_server ();
  EXPECT_EQ (R ().server_pid (), 0);
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fhand", std::string (root::SESSION_PARAMETERS)
							       + "max_clients=10\nreserved_dba_clients=0\n", brokers));
}
