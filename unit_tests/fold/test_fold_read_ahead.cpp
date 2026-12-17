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

// A session reads a request's header and body with one read (#726): what a read brings past the bytes asked for is
// handed out by the connection's next reads before the socket is polled again, and goes with the connection. Each
// case is a driver connection made by hand on an AUTO broker; the bytes go out split, joined or two requests at once,
// and every request must get its reply in order. The read-ahead's own steps are the paths of
// docs/tla/CBRD-27430-readahead (unit_tests/tla_paths/CBRD-27430-readahead).

#include "fold_test_cci.hpp"
#include "fold_test_wire.hpp"

#include <chrono>
#include <sys/stat.h>
#include <thread>

using namespace fold_test;

namespace
{
  enum
  {
    AUTO = 0,			// KEEP_CONNECTION=AUTO
    TLS = 1,			// the same with SSL=ON
    SHORT = 2			// SESSION_TIMEOUT=2
  };

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("RAHEAD", AUTO, "KEEP_CONNECTION=AUTO\n")
	   + r.broker_section ("RAHEADSSL", TLS, "KEEP_CONNECTION=AUTO\nSSL=ON\nDIRECT_HANDOFF_SSL_DB=" + r.db + "\n")
	   + r.broker_section ("RAHEADSHORT", SHORT, "KEEP_CONNECTION=AUTO\nSESSION_TIMEOUT=2\n");
  }

  // a driver's connection of protocol version 13 on a broker, logged in
  wire::connection connect (int broker = AUTO)
  {
    wire::connection c = wire::connection::to_port (R ().broker_port + broker, 15);
    c.send (std::string ("CUBRK") + std::string ("\x03\x4d\x00\x00\x00", 5));
    if (wire::get_be32 (c.read (4), 0) != 0)
      {
	throw std::runtime_error ("broker ack is not 0");
      }
    c.send (wire::db_info (R ().db));
    const std::string head = c.read (8);
    if (c.read (wire::get_be32 (head, 0)).size () != 36)
      {
	throw std::runtime_error ("connect refused");
      }
    return c;
  }

  // END_TRAN (1) commit (1), its argument padded to `pad` more bytes (net_arg_get_char reads the first)
  std::string commit (std::size_t pad = 0)
  {
    const std::string body = std::string (1, (char) 1) + wire::be32 ((uint32_t) (1 + pad))
			     + std::string (1, (char) 1) + std::string (pad, '\0');
    return wire::be32 ((uint32_t) body.size ()) + std::string ("\x00\xff\xff\xff", 4) + body;
  }

  // one reply, its first word (0 for a commit that succeeded)
  int reply (wire::connection &c)
  {
    const std::string head = c.read (8);
    return (int) wire::get_be32 (c.read (wire::get_be32 (head, 0)), 0);
  }

  // whether the server closes the connection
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

  // a request the server still runs: the session thread that served a connection went back to its pool clean
  void next_connection_runs ()
  {
    wire::connection c = connect ();
    c.send (commit ());
    EXPECT_EQ (reply (c), 0);
  }
}

// One request in one packet: the header's read brings the body with it.
TEST (FoldReadAhead, RequestInOnePacket)
{
  try
    {
      wire::connection c = connect ();
      for (int i = 0; i < 3; i++)
	{
	  c.send (commit (i * 100));
	  EXPECT_EQ (reply (c), 0);
	}
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A request sent a byte at a time: every read brings one byte, the header too.
TEST (FoldReadAhead, RequestByteByByte)
{
  try
    {
      wire::connection c = connect ();
      const std::string bytes = commit (20);
      for (char b : bytes)
	{
	  c.send (std::string (1, b));
	  std::this_thread::sleep_for (std::chrono::milliseconds (2));
	}
      EXPECT_EQ (reply (c), 0);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// Two requests in one packet, and a header split before a body that comes with the next request: the second request
// waits in the read-ahead, and is run without a wait for more bytes.
TEST (FoldReadAhead, TwoRequestsInOnePacket)
{
  try
    {
      wire::connection c = connect ();
      c.send (commit (5) + commit (300));
      EXPECT_EQ (reply (c), 0);
      EXPECT_EQ (reply (c), 0);
      const std::string first = commit (40), second = commit (7);
      c.send (first.substr (0, 3));
      std::this_thread::sleep_for (std::chrono::milliseconds (50));
      c.send (first.substr (3) + second);
      EXPECT_EQ (reply (c), 0);
      EXPECT_EQ (reply (c), 0);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A body past the read-ahead and past CAS_REQUEST_BODY_KEEP_MAX (64 KB) with a request right behind it: the body's
// rest is read into the body, and the request behind it from the read-ahead.
TEST (FoldReadAhead, BodyPastSixtyFourKilobytes)
{
  try
    {
      wire::connection c = connect ();
      c.send (commit (70 * 1024) + commit (3));
      EXPECT_EQ (reply (c), 0);
      EXPECT_EQ (reply (c), 0);
      c.send (commit (16 * 1024 - 20) + commit (16 * 1024 + 20));
      EXPECT_EQ (reply (c), 0);
      EXPECT_EQ (reply (c), 0);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A connection that ends with bytes in the read-ahead (a header with a bad length and what came behind it) leaves
// them to no other connection: the thread's next session reads only its own.
TEST (FoldReadAhead, BytesLeftAtTheEndGoWithTheConnection)
{
  try
    {
      for (int i = 0; i < 4; i++)
	{
	  wire::connection c = connect ();
	  c.send (wire::be32 (0xffffffffu) + std::string ("\x00\xff\xff\xff", 4) + commit () + commit ());
	  EXPECT_LT (reply (c), 0);
	  EXPECT_TRUE (closed (c));
	  ASSERT_NO_FATAL_FAILURE (next_connection_runs ());
	}
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// The peer closes in the middle of a request: the end of the stream ends the connection.
TEST (FoldReadAhead, PeerClosesInTheMiddleOfARequest)
{
  try
    {
      wire::connection c = connect ();
      c.send (commit (30));
      EXPECT_EQ (reply (c), 0);
      const std::string bytes = commit (30);
      c.send (bytes.substr (0, bytes.size () / 2));
      c.close ();
      ASSERT_NO_FATAL_FAILURE (next_connection_runs ());
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// A body that stops coming: the session timeout ends the connection (an error reply, then the close), with part of the
// body read.
TEST (FoldReadAhead, SessionTimeoutInTheMiddleOfABody)
{
  try
    {
      wire::connection c = connect (SHORT);
      const std::string bytes = commit (30);
      const auto start = std::chrono::steady_clock::now ();
      c.send (bytes.substr (0, 12));
      EXPECT_LT (reply (c), 0);	// the communication error, then the close
      EXPECT_TRUE (closed (c));
      const auto waited = std::chrono::duration_cast<std::chrono::seconds> (std::chrono::steady_clock::now () - start);
      EXPECT_GE (waited.count (), 1);
      EXPECT_LE (waited.count (), 10);
      ASSERT_NO_FATAL_FAILURE (next_connection_runs ());
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

// Over TLS the read-ahead reads the TLS channel: statements of a CCI driver, small and past the read-ahead, run.
TEST (FoldReadAhead, TlsSessionRunsStatements)
{
  driver d;
  const auto connected = d.connect (R ().db, R ().broker_port + TLS, "dba", "", "useSSL=true&login_timeout=30000");
  ASSERT_TRUE (connected) << connected.text ();
  ASSERT_TRUE (d.sql ("SELECT 1"));
  ASSERT_TRUE (d.sql ("SELECT '" + std::string (40 * 1024, 'x') + "' FROM db_root"));
  ASSERT_TRUE (d.sql ("SELECT 2"));
}

int
main (int argc, char **argv)
{
  auto *environment = new server_environment ("fahead", std::string (root::SESSION_PARAMETERS), brokers);
  environment->before_start = [] (root &r)
  {
    // the SSL broker wants a private key only its owner reads
    const auto made = r.run ({"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=fahead",
			      "-keyout", (r.dir / "conf" / "cas_ssl_cert.key").string (), "-out", (r.dir / "conf" / "cas_ssl_cert.crt").string ()});
    ASSERT_EQ (made.status, 0) << made.output;
    chmod ((r.dir / "conf" / "cas_ssl_cert.key").c_str (), 0600);
  };
  return fold_test::run_all (argc, argv, environment);
}
