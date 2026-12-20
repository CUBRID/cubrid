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

// What a CAS did for its connection, done by the server's session: the SQL log and the slow log of a
// connection (flushed while it is idle, one file per session index), the access log and the access
// control of client addresses, broker_changer and broker reset reaching a live session, the status
// row, killtran, a TLS client (the TLS ends in the server), the DDL audit log, generated keys, a
// batch's bind values in the slow log, and the broker's cap on prepared statements.
// Brokers: LOGS (cleartext, KEEP_CONNECTION=AUTO, SQL/slow/access logs) and TLS (SSL,
// DIRECT_HANDOFF_SSL_DB). The sessions are CCI connections; TLS, generated keys and a batch are the
// JDBC driver's (java/SessionLogs.java).

#include "fold_test_cci.hpp"

using namespace fold_test;

namespace
{
  enum { LOGS = 0, TLS = 1 };

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    // ACCESS_CONTROL of the [broker] section: the lines before the first broker's
    return "ACCESS_CONTROL=ON\nACCESS_CONTROL_FILE=" + (r.dir / "conf" / "b2_acl.txt").string () + "\n"
	   + r.broker_section ("FSLOG", LOGS, "MIN_NUM_APPL_SERVER=4\nMAX_NUM_APPL_SERVER=4\nSQL_LOG=ON\nSLOW_LOG=ON\n"
			       "LONG_QUERY_TIME=1\nACCESS_LOG=ON\nMAX_PREPARED_STMT_COUNT=10\nKEEP_CONNECTION=AUTO\n")
	   + r.broker_section ("FSTLS", TLS, "MIN_NUM_APPL_SERVER=2\nMAX_NUM_APPL_SERVER=2\nSQL_LOG=ON\nSSL=ON\n"
			       "DIRECT_HANDOFF_SSL_DB=" + r.db + "\n");
  }

  int port (int broker)
  {
    return R ().broker_port + broker;
  }

  fs::path log_dir ()
  {
    return R ().dir / "log" / "broker";
  }

  std::string sql_log (int index, const char *broker = "fslog", const char *kind = "sql")
  {
    return read_file (log_dir () / "sql_log" / (std::string (broker) + "_" + std::to_string (index) + "." + kind + ".log"));
  }

  std::string all_logs (const char *kind = "sql")
  {
    std::string all;
    if (fs::exists (log_dir () / "sql_log"))
      {
	for (const auto &entry : fs::directory_iterator (log_dir () / "sql_log"))
	  {
	    const std::string name = entry.path ().filename ().string ();
	    if (name.rfind ("fslog_", 0) == 0 && name.find (std::string (".") + kind + ".log") != std::string::npos)
	      {
		all += read_file (entry.path ());
	      }
	  }
      }
    return all;
  }

  bool has (const std::string &text, const std::string &pattern)
  {
    return std::regex_search (text, std::regex (pattern));
  }

  // Waits until `text ()` holds `what`.
  bool appears (const std::function<std::string ()> &text, const std::string &what, double seconds = 8)
  {
    for (int i = 0; i < seconds * 10; i++)
      {
	if (text ().find (what) != std::string::npos)
	  {
	    return true;
	  }
	usleep (100 * 1000);
      }
    return false;
  }

  // The first address of this host that is not the loopback's.
  std::string lan_address ()
  {
    const std::string all = R ().run ({"hostname", "-I"}).output;
    return all.substr (0, all.find_first_of (" \n"));
  }

  std::vector<std::string> status_rows (const std::vector<std::string> &options = {})
  {
    std::vector<std::string> args = {"cubrid", "broker", "status"};
    args.insert (args.end (), options.begin (), options.end ());
    args.push_back ("fslog");
    std::vector<std::string> rows;
    for (const auto &line : lines (R ().run (args).output))
      {
	if (std::regex_search (line, std::regex ("^ +[0-9]+ +[0-9]+ ")))
	  {
	    rows.push_back (line);
	  }
      }
    return rows;
  }

  std::vector<std::string> words (const std::string &line)
  {
    std::istringstream fields (line);
    std::vector<std::string> all;
    for (std::string word; fields >> word;)
      {
	all.push_back (word);
      }
    return all;
  }

  std::string java (const std::vector<std::string> &steps, int broker = LOGS, const std::string &flags = "-")
  {
    std::vector<std::string> args = {"127.0.0.1", std::to_string (port (broker)), R ().db, "dba", flags};
    args.insert (args.end (), steps.begin (), steps.end ());
    return R ().java_output ("SessionLogs", args);
  }
}

class FoldSessionLogs : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      ASSERT_EQ (R ().csql ({"-c", "CREATE TABLE b2t (id INT AUTO_INCREMENT PRIMARY KEY, v INT); INSERT INTO b2t (v) VALUES (1), (2)"},
			    "").status, 0);
    }
};

// The SQL log of a connection: its header lines and statements are in the file while the connection
// is idle (the flush timer), the rest at its close; the slow log has the statement past
// LONG_QUERY_TIME only. The access log has the connection's NEW line.
TEST_F (FoldSessionLogs, SqlLogSlowLogAndAccessLogOfConnection)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (LOGS)));
  ASSERT_TRUE (d.sql ("SELECT 4101 FROM db_root"));
  ASSERT_TRUE (d.sql ("SELECT SLEEP(2) + 4102 FROM db_root"));
  ASSERT_TRUE (appears ([] { return sql_log (1); }, "4102")) << "not flushed while the connection is idle";
  const std::string mid = sql_log (1);
  EXPECT_NE (mid.find ("CLIENT IP 127.0.0.1"), std::string::npos) << mid;
  EXPECT_NE (mid.find ("CLIENT VERSION"), std::string::npos) << mid;
  EXPECT_TRUE (has (mid, "connect db " + R ().db + "@.* user dba .* session id")) << mid;
  EXPECT_EQ (mid.find ("4103"), std::string::npos);
  ASSERT_TRUE (d.sql ("SELECT 4103 FROM db_root"));
  d.disconnect ();
  ASSERT_TRUE (appears ([] { return sql_log (1); }, "con_close"));
  EXPECT_NE (sql_log (1).find ("4103"), std::string::npos);
  const std::string slow = sql_log (1, "fslog", "slow");
  EXPECT_NE (slow.find ("4102"), std::string::npos) << slow;
  EXPECT_EQ (slow.find ("4101"), std::string::npos) << slow;
  EXPECT_TRUE (has (read_file (log_dir () / "fslog.access"),
		    "(^|\n)[0-9]+ 127\\.0\\.0\\.1 .* " + R ().db + " dba NEW [0-9]+"))
      << read_file (log_dir () / "fslog.access");
}

// Three sessions at once write the files of index 1, 2 and 3, and the status shows those ids; the
// next session takes index 1 again.
TEST_F (FoldSessionLogs, EverySessionWritesLogOfItsIndex)
{
  {
    driver a, b, c;
    ASSERT_TRUE (a.connect (R ().db, port (LOGS)));
    ASSERT_TRUE (a.sql ("SELECT 4201 FROM db_root"));
    ASSERT_TRUE (b.connect (R ().db, port (LOGS)));
    ASSERT_TRUE (b.sql ("SELECT 4202 FROM db_root"));
    ASSERT_TRUE (c.connect (R ().db, port (LOGS)));
    ASSERT_TRUE (c.sql ("SELECT 4203 FROM db_root"));
    std::vector<std::string> ids;
    for (const auto &row : status_rows ())
      {
	ids.push_back (words (row)[0]);
      }
    std::sort (ids.begin (), ids.end ());
    EXPECT_EQ (ids, (std::vector<std::string> {"1", "2", "3"}));
  }
  ASSERT_TRUE (appears ([] { return sql_log (3); }, "con_close"));
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (LOGS)));
  ASSERT_TRUE (d.sql ("SELECT 4204 FROM db_root"));
  d.disconnect ();
  ASSERT_TRUE (appears ([] { return sql_log (1); }, "4204"));
  EXPECT_NE (sql_log (1).find ("4201"), std::string::npos);
  EXPECT_NE (sql_log (2).find ("4202"), std::string::npos);
  EXPECT_NE (sql_log (3).find ("4203"), std::string::npos);
}

// ACCESS_CONTROL of the broker's conf: a client address the file does not have is rejected and logged; after the
// file names it and `cubrid broker acl reload`, it is taken.
TEST_F (FoldSessionLogs, ClientAddressOutsideAccessFileIsRejected)
{
  const std::string address = lan_address ();
  ASSERT_FALSE (address.empty ());
  const auto connect_from_lan = [&address] (const std::string &statement)
  {
    std::string url = "cci:cubrid:" + address + ":" + std::to_string (port (LOGS)) + ":" + R ().db +
		      ":::?login_timeout=20000";
    std::string user = "dba", password;
    T_CCI_ERROR error = {};
    const int handle = cci_connect_with_url_ex (url.data (), user.data (), password.data (), &error);
    if (handle < 0)
      {
	return std::string ("CONNECT ERR ") + error.err_msg;
      }
    const int request = cci_prepare (handle, statement.c_str (), 0, &error);
    const int done = request < 0 ? request : cci_execute (request, 0, 0, &error);
    cci_disconnect (handle, &error);
    return std::string (done < 0 ? "ERR" : "OK");
  };
  const std::string refused = connect_from_lan ("SELECT 4401 FROM db_root");
  EXPECT_NE (refused.find ("Address is rejected"), std::string::npos) << refused;
  EXPECT_TRUE (appears ([] { return read_file (log_dir () / "fslog.access.denied"); }, " " + R ().db + " dba REJECT"));
  EXPECT_TRUE (has (read_file (log_dir () / "fslog.access.denied"), address + " .* " + R ().db + " dba REJECT"))
      << read_file (log_dir () / "fslog.access.denied");
  std::ofstream (R ().dir / "conf" / "b2_ip.txt") << address.substr (0, address.rfind ('.')) << ".*\n";
  const auto reloaded = R ().run ({"cubrid", "broker", "acl", "reload"});
  EXPECT_EQ (reloaded.status, 0) << reloaded.output;
  EXPECT_EQ (connect_from_lan ("SELECT 4402 FROM db_root"), "OK");
  // #675 ACL2: removing the address from the file takes effect only after `acl reload`.
  std::ofstream (R ().dir / "conf" / "b2_ip.txt") << "10.9.9.9\n";
  EXPECT_EQ (connect_from_lan ("SELECT 4403 FROM db_root"), "OK");
  const auto reloaded2 = R ().run ({"cubrid", "broker", "acl", "reload"});
  EXPECT_EQ (reloaded2.status, 0) << reloaded2.output;
  const std::string refused_again = connect_from_lan ("SELECT 4404 FROM db_root");
  EXPECT_NE (refused_again.find ("Address is rejected"), std::string::npos) << refused_again;
}

// broker_changer SQL_LOG OFF hides the statements of a live session, ON brings them back, and a
// later session follows; a number names the session that writes that SQL log file.
TEST_F (FoldSessionLogs, BrokerChangerReachesLiveSession)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (LOGS)));
  ASSERT_TRUE (d.sql ("SELECT 4501 FROM db_root"));
  ASSERT_TRUE (appears ([] { return all_logs (); }, "4501"));
  EXPECT_EQ (R ().run ({"broker_changer", "FSLOG", "SQL_LOG", "OFF"}).status, 0);
  sleep (1);
  ASSERT_TRUE (d.sql ("SELECT 4502 FROM db_root"));
  EXPECT_EQ (R ().run ({"broker_changer", "FSLOG", "SQL_LOG", "ON"}).status, 0);
  const auto one = R ().run ({"broker_changer", "FSLOG", "1", "SQL_LOG", "ON"});
  EXPECT_TRUE (has (one.output, "(^|\n)OK(\n|$)")) << one.output;
  sleep (1);
  ASSERT_TRUE (d.sql ("SELECT 4503 FROM db_root"));
  d.disconnect ();
  driver later;
  ASSERT_TRUE (later.connect (R ().db, port (LOGS)));
  ASSERT_TRUE (later.sql ("SELECT 4504 FROM db_root"));
  later.disconnect ();
  ASSERT_TRUE (appears ([] { return all_logs (); }, "4504"));
  const std::string logged = all_logs ();
  EXPECT_EQ (logged.find ("4502"), std::string::npos);
  EXPECT_NE (logged.find ("4503"), std::string::npos);
}

// cubrid broker reset: an idle session of a KEEP_CONNECTION=AUTO broker yields (RESET in its SQL
// log) and its client goes on.
TEST_F (FoldSessionLogs, BrokerResetYieldsIdleSession)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (LOGS)));
  ASSERT_TRUE (d.sql ("SELECT 4601 FROM db_root"));
  sleep (2);
  const auto reset = R ().run ({"cubrid", "broker", "reset", "fslog"});
  EXPECT_EQ (reset.status, 0) << reset.output;
  EXPECT_TRUE (d.sql ("SELECT 4602 FROM db_root"));
  EXPECT_TRUE (appears ([] { return all_logs (); }, "RESET"));
}

// The 'broker status -f' row of an idle session, and killtran of its transaction: the session's row
// goes and the server stays.
TEST_F (FoldSessionLogs, StatusRowAndKilltranOfSession)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (LOGS)));
  ASSERT_TRUE (d.sql ("SELECT 4701 FROM db_root"));
  sleep (1);
  const auto rows = status_rows ({"-f"});
  ASSERT_EQ (rows.size (), 1u);
  // ID PID QPS LQS PSIZE STATUS LAST-ACCESS(2) DB HOST LAST-CONNECT(2) CLIENT-IP CLIENT-VERSION SQL_LOG_MODE STIME(2) #CONNECT #RESTART
  const auto w = words (rows[0]);
  ASSERT_GE (w.size (), 19u) << rows[0];
  EXPECT_GT (std::stol (w[4]), 0) << rows[0];	// PSIZE: the session memory in KB
  EXPECT_TRUE (has (w[5], "_WAIT$")) << rows[0];
  EXPECT_EQ (w[8], R ().db);
  EXPECT_EQ (w[9], "localhost");
  EXPECT_EQ (w[12], "127.0.0.1");
  EXPECT_EQ (w[17], "1");
  EXPECT_EQ (w[18], "0");

  std::string index;
  for (const auto &line : lines (R ().run ({"cubrid", "tranlist", R ().db + "@localhost"}).output))
    {
      if (line.find (" fslog_cub_cas_") != std::string::npos)
	{
	  const size_t from = line.find_first_not_of (' ');
	  index = line.substr (from, line.find ('(') - from);
	  break;
	}
    }
  ASSERT_FALSE (index.empty ());
  const auto killed = R ().run ({"cubrid", "killtran", "-i", index, "-f", R ().db + "@localhost"});
  EXPECT_EQ (killed.status, 0) << killed.output;
  sleep (1);
  EXPECT_EQ (status_rows ().size (), 0u);
  EXPECT_GT (R ().server_pid (), 0);
}

// A TLS client through DIRECT_HANDOFF_SSL_DB is served (the TLS ends in the server); a cleartext
// client of the SSL broker is refused.
TEST_F (FoldSessionLogs, TlsClientIsServedByServer)
{
  const std::string said = java ({"q:SELECT 4901 FROM db_root"}, TLS, "ssl");
  EXPECT_NE (said.find ("q 4901"), std::string::npos) << said;
  EXPECT_TRUE (appears ([] { return sql_log (1, "fstls"); }, "4901"));
  driver cleartext;
  EXPECT_FALSE (cleartext.connect (R ().db, port (TLS), "dba", "", "login_timeout=5000"));
}

TEST_F (FoldSessionLogs, DdlAuditLogIsWrittenBySession)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (LOGS)));
  ASSERT_TRUE (d.sql ("CREATE TABLE b2ddl (x INT)"));
  ASSERT_TRUE (d.sql ("DROP TABLE b2ddl"));
  d.disconnect ();
  const auto audit = []
  {
    std::string all;
    const fs::path dir = R ().dir / "log" / "ddl_audit";
    if (fs::exists (dir))
      {
	for (const auto &entry : fs::recursive_directory_iterator (dir))
	  {
	    if (entry.is_regular_file ())
	      {
		all += lower (read_file (entry.path ()));
	      }
	  }
      }
    return all;
  };
  EXPECT_TRUE (appears (audit, "create table b2ddl"));
}

// The generated keys of an autocommit insert (the first page of the result outlives the query), and
// a batch past LONG_QUERY_TIME, whose bind values the slow log has: the JDBC driver's.
TEST_F (FoldSessionLogs, GeneratedKeysAndBatchBindsInSlowLog)
{
  const std::string keys = java ({"gk:INSERT INTO b2t (v) VALUES (11)", "gk:INSERT INTO b2t (v) VALUES (12)"});
  EXPECT_EQ (matching_lines (keys, "B2: gk [0-9]+.*").size (), 2u) << keys;
  EXPECT_EQ (keys.find ("ERR"), std::string::npos) << keys;
  const std::string batch = java ({"batch:UPDATE b2t SET v = v + SLEEP(1) WHERE id = ?|1|2"});
  EXPECT_NE (batch.find ("batch 2"), std::string::npos) << batch;
  const auto slow = [] { return all_logs ("slow"); };
  EXPECT_TRUE (appears (slow, "bind 2 : INT 2"));
  EXPECT_NE (slow ().find ("execute_array"), std::string::npos) << slow ();
  EXPECT_NE (slow ().find ("bind 1 : INT 1"), std::string::npos) << slow ();
}

// MAX_PREPARED_STMT_COUNT of the broker's conf caps the handles of a session: of fourteen prepares,
// ten are taken.
TEST_F (FoldSessionLogs, BrokerCapsPreparedStatements)
{
  driver d;
  ASSERT_TRUE (d.connect (R ().db, port (LOGS)));
  int taken = 0;
  for (int i = 0; i < 14; i++)
    {
      T_CCI_ERROR error = {};
      const std::string statement = "SELECT " + std::to_string (i) + " FROM db_root";
      taken += cci_prepare (d.handle (), statement.c_str (), 0, &error) >= 0;
    }
  EXPECT_EQ (taken, 10);
}

int
main (int argc, char **argv)
{
  auto *environment = new server_environment ("fslog", std::string (root::SESSION_PARAMETERS) + "ddl_audit_log=yes\n",
      brokers);
  environment->before_start = [] (root &r)
  {
    std::ofstream (r.dir / "conf" / "b2_acl.txt") << "[%FSLOG]\n" << r.db << ":dba:" <<
	(r.dir / "conf" / "b2_ip.txt").string ()
	<< "\n";
    std::ofstream (r.dir / "conf" / "b2_ip.txt") << "10.9.9.9\n";
    // the SSL broker wants a private key only its owner reads
    const auto made = r.run ({"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=fslog",
			      "-keyout", (r.dir / "conf" / "cas_ssl_cert.key").string (), "-out", (r.dir / "conf" / "cas_ssl_cert.crt").string ()});
    ASSERT_EQ (made.status, 0) << made.output;
    chmod ((r.dir / "conf" / "cas_ssl_cert.key").c_str (), 0600);
  };
  return fold_test::run_all (argc, argv, environment);
}
