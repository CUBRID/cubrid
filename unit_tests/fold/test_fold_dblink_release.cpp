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

// DBLINK to a CUBRID of the same release works; to a CUBRID of an earlier release every statement is
// refused before anything reaches the far end. The far end of the first is a second database of this
// root behind this root's broker; of the second, a server and a broker of the install the build was
// given as FOLD_TEST_OLD_RELEASE (its item is registered only then).

#include "fold_test_env.hpp"

using namespace fold_test;

namespace
{
  const char *FAR = "fdblr";

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("FDBLINK", 0, "KEEP_CONNECTION=AUTO\nCCI_DEFAULT_AUTOCOMMIT=ON\n");
  }

  // The DBLINK statements through this root's server, against the broker on `far_port`.
  std::string linked (int far_port)
  {
    const std::string statements =
	    "drop server if exists srv681;\n"
	    "create server srv681 (host='127.0.0.1', port=" + std::to_string (far_port) + ", dbname=" + FAR + ", user=dba);\n"
	    "select * from dblink(srv681, 'select a, b from rt') as t(a int, b varchar(20));\n"
	    "select a, b from rt@srv681;\n"
	    "insert into rt@srv681 values (2, 'from-local');\n"
	    "select count(*) from rt@srv681;\n"
	    "delete from rt@srv681 where a = 2;\n"
	    "drop server srv681;\n";
    return R ().csql ({}, statements).output;
  }

  int count_of (const std::string &text, const std::string &what)
  {
    int count = 0;
    for (size_t at = text.find (what); at != std::string::npos; at = text.find (what, at + what.size ()))
      {
	count++;
      }
    return count;
  }

  void make_far_table (const root &r, const std::string &mark)
  {
    const auto made = r.run ({"csql", "-u", "dba", "-c", "create table rt (a int, b varchar(20)); insert into rt values (1, '" + mark + "')", FAR});
    ASSERT_EQ (made.status, 0) << made.output;
  }
}

TEST (FoldDblinkRelease, SameReleaseIsLinked)
{
  ASSERT_NO_FATAL_FAILURE (R ().add_database (FAR));
  make_far_table (R (), "remote-same");
  const std::string said = linked (R ().broker_port);
  EXPECT_EQ (said.find ("is older than"), std::string::npos) << said;
  EXPECT_EQ (count_of (said, "'remote-same'"), 2) << said;	// the two selects return the row
  EXPECT_EQ (count_of (said, "1 row affected"), 2) << said;	// the insert and the delete at the far end
}

TEST (FoldDblinkRelease, EarlierReleaseIsRefused)
{
  const std::string old_install = env_or ("FOLD_TEST_OLD_RELEASE", "");
  ASSERT_FALSE (old_install.empty ()) << "an item of a build configured with FOLD_TEST_OLD_RELEASE";
  root far;
  ASSERT_NO_FATAL_FAILURE (far.create_over (old_install, FAR, R ().broker_port + 80, R ().broker_port + 81));
  ASSERT_NO_FATAL_FAILURE (far.start_server ());
  make_far_table (far, "remote-old");
  std::ostringstream section;
  section << "[%FDBOLD]\nSERVICE=ON\nBROKER_PORT=" << far.broker_port <<
	  "\nMIN_NUM_APPL_SERVER=2\nMAX_NUM_APPL_SERVER=5\n"
	  "APPL_SERVER_SHM_ID=" << far.broker_port + 2 << "\nLOG_DIR=log/broker/sql_log\nERROR_LOG_DIR=log/broker/error_log\n"
	  "SQL_LOG=ON\nKEEP_CONNECTION=AUTO\nCCI_DEFAULT_AUTOCOMMIT=ON\n";
  ASSERT_NO_FATAL_FAILURE (far.start_broker (section.str ()));
  const std::string release = far.run ({"cubrid_rel"}).output;

  const std::string said = linked (far.broker_port);
  far.stop_broker ();
  far.stop_server ();
  const bool failed = ::testing::Test::HasFailure ();
  far.destroy ();
  ASSERT_FALSE (failed);

  std::smatch version;
  ASSERT_TRUE (std::regex_search (release, version, std::regex ("\\(([0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+)"))) << release;
  EXPECT_NE (said.find ("remote CUBRID " + version[1].str ()), std::string::npos) << said;
  EXPECT_EQ (count_of (said, "is older than this server"), 5) << said;	// every statement of the link
  EXPECT_EQ (said.find ("'remote-old'"), std::string::npos) << said;	// no row comes back
  EXPECT_EQ (said.find ("1 row affected"), std::string::npos) << said;	// nothing is written at the far end
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fdbll", root::SESSION_PARAMETERS, brokers));
}
