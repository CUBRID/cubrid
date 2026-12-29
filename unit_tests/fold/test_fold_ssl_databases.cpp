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

// One SSL broker in front of two databases (A and B): a driver that names its database in cleartext before TLS
// (BROKER_SSL_DBNAME_BEFORE_TLS) is handed to the server of the database it names, and gets develop's connect error
// for a database no server runs; a driver that names none goes to DIRECT_HANDOFF_SSL_DB, or is refused with -10103
// when the broker has none; a health check that names no database is answered by a server inside TLS.
// Brokers: NONE (SSL, no DIRECT_HANDOFF_SSL_DB), DEF (SSL, DIRECT_HANDOFF_SSL_DB = A). The sessions are CCI
// connections (the driver names its database); the drivers that name none are hand-made headers.

#include "fold_test_cci.hpp"
#include "fold_test_raw.hpp"

#include "broker_cas_error.h"
#include "broker_cas_protocol.h"

using namespace fold_test;
using raw_client::field;
using raw_client::take;

namespace
{
  enum { NONE = 0, DEF = 1 };
  const char *B = "ftslb";

  root &R ()
  {
    return server_environment::instance ();
  }

  const std::string &A ()
  {
    return R ().db;
  }

  std::string brokers (const root &r)
  {
    const std::string tls = "MIN_NUM_APPL_SERVER=2\nMAX_NUM_APPL_SERVER=2\nSSL=ON\n";
    return r.broker_section ("SSLNONE", NONE, tls) + r.broker_section ("SSLDEF", DEF,
	   tls + "DIRECT_HANDOFF_SSL_DB=" + r.db + "\n");
  }

  int port (int broker)
  {
    return R ().broker_port + broker;
  }

  // One TLS connection and SELECT 1: "1", or the error.
  std::string select_one (int broker, const std::string &db)
  {
    driver d;
    const auto connected = d.connect (db, port (broker), "dba", "", "useSSL=true&login_timeout=30000");
    if (!connected)
      {
	return "CONNECT ERR " + std::to_string (connected.code) + " " + connected.message;
      }
    const auto selected = d.sql ("SELECT 1");
    return selected ? selected.value () : "ERR " + std::to_string (selected.code) + " " + selected.message;
  }

  // What a hand-made TLS connect reads where it waits for the ack: the reply to its header and, when it names
  // `db` and the broker asks for the name, the reply to the name; "end" when the stream ended first.
  std::vector<std::string> ssl_replies (int broker, bool names, const std::string &db)
  {
    std::vector<std::string> replies;
    const int fd = socket (AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {};
    address.sin_family = AF_INET;
    address.sin_port = htons ((uint16_t) port (broker));
    address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
    struct timeval limit = {20, 0};
    setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
    if (connect (fd, (struct sockaddr *) &address, sizeof (address)) != 0)
      {
	close (fd);
	return {"no connection"};
      }
    std::string header (SRV_CON_CLIENT_MAGIC_STR_SSL, SRV_CON_CLIENT_MAGIC_LEN);
    header += (char) CAS_CLIENT_JDBC;
    header += (char) (CAS_PROTO_INDICATOR | PROTOCOL_V13);
    header += (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT | (names ? BROKER_SSL_DBNAME_BEFORE_TLS :
		      0));
    header += std::string (2, '\0');
    const auto reply = [fd] ()
    {
      bool timed_out = false;
      const std::string bytes = take (fd, 4, timed_out);
      if (bytes.size () < 4)
	{
	  return std::string (timed_out ? "timeout" : "end");
	}
      uint32_t v;
      memcpy (&v, bytes.data (), 4);
      return std::to_string ((int) ntohl (v));
    };
    if (send (fd, header.data (), header.size (), MSG_NOSIGNAL) == (ssize_t) header.size ())
      {
	replies.push_back (reply ());
	if (names && replies.back () == std::to_string (SRV_CON_SSL_DBNAME_REQUEST))
	  {
	    const std::string name = field (db, SRV_CON_DBNAME_SIZE);
	    (void) send (fd, name.data (), name.size (), MSG_NOSIGNAL);
	    replies.push_back (reply ());
	  }
      }
    close (fd);
    return replies;
  }

  const std::string REQUEST = std::to_string (SRV_CON_SSL_DBNAME_REQUEST);
}

class FoldSslDatabases : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      ASSERT_NO_FATAL_FAILURE (R ().add_database (B));
    }
};

// A driver that names its database reaches each of the two over TLS, through a broker with no default database and
// through one whose default is the other database.
TEST_F (FoldSslDatabases, NamedDatabaseIsReachedOverTls)
{
  EXPECT_EQ (select_one (NONE, A ()), "1");
  EXPECT_EQ (select_one (NONE, B), "1");
  EXPECT_EQ (select_one (DEF, B), "1");
}

// A database no server runs is develop's connect error, sent in cleartext before TLS.
TEST_F (FoldSslDatabases, UnknownDatabaseIsDevelopsConnectError)
{
  const std::string unknown = select_one (NONE, "nosuchdb");
  EXPECT_EQ (
	  unknown.rfind ("CONNECT ERR -677 Failed to connect to database server, 'nosuchdb', on the following host(s): localhost",
			 0), 0u)
      << unknown;
  EXPECT_EQ (ssl_replies (NONE, true, "nosuchdb"), (std::vector<std::string> {REQUEST, std::to_string (SRV_CON_SSL_ERROR_FOLLOWS)}));
}

// A driver that names no database goes to DIRECT_HANDOFF_SSL_DB: the ack comes once its server holds the
// connection.  With no DIRECT_HANDOFF_SSL_DB it is refused where it waits for the ack.
TEST_F (FoldSslDatabases, DriverNamingNoDatabaseGoesToDefaultOrIsRefused)
{
  EXPECT_EQ (ssl_replies (DEF, false, ""), std::vector<std::string> {"0"});
  EXPECT_EQ (ssl_replies (NONE, false, ""), std::vector<std::string> {std::to_string (CAS_ER_SSL_TYPE_NOT_ALLOWED)});
}

// A health check names no database: the broker hands it to a server, which answers it inside TLS (the ack shows the
// server holds it), with or without a default database.
TEST_F (FoldSslDatabases, HealthCheckIsHandedToAServer)
{
  EXPECT_EQ (ssl_replies (NONE, true, HEALTH_CHECK_DUMMY_DB), (std::vector<std::string> {REQUEST, "0"}));
  EXPECT_EQ (ssl_replies (DEF, true, HEALTH_CHECK_DUMMY_DB), (std::vector<std::string> {REQUEST, "0"}));
}

int
main (int argc, char **argv)
{
  auto *environment = new server_environment ("ftsla", root::SESSION_PARAMETERS, brokers);
  environment->before_start = [] (root &r)
  {
    // the SSL broker wants a private key only its owner reads
    const auto made = r.run ({"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=ftsl",
			      "-keyout", (r.dir / "conf" / "cas_ssl_cert.key").string (), "-out", (r.dir / "conf" / "cas_ssl_cert.crt").string ()});
    ASSERT_EQ (made.status, 0) << made.output;
    chmod ((r.dir / "conf" / "cas_ssl_cert.key").c_str (), 0600);
  };
  return fold_test::run_all (argc, argv, environment);
}
