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

// KEEP_CONNECTION=ON: which end of an idle connection keeps its session, as a CAS of develop keeps it. A broker reset
// closes the connection and keeps the session; the driver's reconnect finds the session variable, the isolation and
// the lock timeout it set. A socket failure, KILL TRANSACTION and SESSION_TIMEOUT outside a transaction end the
// session: the reconnect gets a new one. The client is java/KeepOn.java, whose reconnect is the JDBC driver's.

#include "fold_test_env.hpp"

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  enum { ON = 0, PROBE = 1, TIMEOUT = 2 };

  std::string brokers (const root &r)
  {
    const std::string on = "MIN_NUM_APPL_SERVER=2\nMAX_NUM_APPL_SERVER=2\nSQL_LOG=ON\nKEEP_CONNECTION=ON\n";
    return r.broker_section ("KONON", ON, on) + r.broker_section ("KONPROBE", PROBE, on)
	   + r.broker_section ("KONTO", TIMEOUT, on + "SESSION_TIMEOUT=5\n");
  }

  // Runs java/KeepOn.java on the broker, ends its connection by `end` once it is READY, and returns its
  // observations on one line, "name value|name value|...| <number of DONE lines>".
  std::string scenario (int broker, const std::function<void ()> &end, bool drop = false)
  {
    const fs::path source = fs::path (env_or ("FOLD_TEST_SOURCE_DIR", "")) / "java" / "KeepOn.java";
    const std::string jar = (R ().install / "jdbc" / "cubrid_jdbc.jar").string ();
    const fs::path classes = R ().dir / "tmp" / "java";
    if (!fs::exists (classes / "KeepOn.class"))
      {
	fs::create_directories (classes);
	const auto compiled = R ().run ({"javac", "-cp", jar, "-d", classes.string (), source.string ()}, "", 120);
	EXPECT_EQ (compiled.status, 0) << compiled.output;
      }
    const fs::path go = R ().dir / "tmp" / "kon.go";
    std::error_code ignored;
    fs::remove (go, ignored);
    std::vector<std::string> command = {"java", "-cp", classes.string () + ":" + jar, "KeepOn",
					std::to_string (R ().broker_port + broker),
					std::to_string (R ().broker_port + PROBE), R ().db, go.string ()
				       };
    if (drop)
      {
	command.push_back ("drop");
      }
    std::string out;
    const pid_t pid = R ().spawn (command, out, "", 180);
    EXPECT_GT (pid, 0);
    for (int t = 0; t < 900 && read_file (out).find ("\nREADY\n") == std::string::npos; t++)
      {
	usleep (100 * 1000);
      }
    end ();
    std::ofstream (go.string ()) << "go\n";
    EXPECT_EQ (root::wait (pid), 0) << read_file (out);
    std::string line;
    int done = 0;
    for (const auto &l : lines (read_file (out)))
      {
	if (l.rfind ("OBS ", 0) == 0)
	  {
	    line += l.substr (4) + "|";
	  }
	done += l.rfind ("DONE", 0) == 0;
      }
    // a server that crashed ends the session too, and its cub_master starts it again before the reconnect unless
    // the host is loaded: the crash record is the only sign of it
    const fs::path dumps = R ().dir / "log" / "coredump";
    if (fs::exists (dumps))
      {
	for (const auto &dump : fs::directory_iterator (dumps))
	  {
	    ADD_FAILURE () << "the server crashed: " << read_file (dump.path ());
	  }
      }
    return line + " " + std::to_string (done);
  }

  const std::string BEFORE = "set OK OK OK\\|before 7 rr wait 3s ERR -73\\|idle 1\\|first 1\\|";
  const std::string KEPT = BEFORE + "after 7 rr wait 3s ERR -73\\| 1$";
  const std::string ENDED = BEFORE + "after ERR -1070 rc wait 6s OK\\| 1$";

  void expect (const std::string &line, const std::string &pattern)
  {
    EXPECT_TRUE (std::regex_search (line, std::regex (pattern))) << line << "\nwanted: " << pattern;
  }

  // Kills the transaction of every driver session (A's alone is left at READY: its probe closed its own).
  void kill_sessions ()
  {
    for (const auto &row : matching_lines (R ().run ({"cubrid", "tranlist", R ().db}).output,
					   " *[0-9]+\\(.*driver_session.*"))
      {
	const auto killed = R ().run ({"cubrid", "killtran", "-i", std::to_string (atoi (row.c_str ())), "-f", R ().db});
	EXPECT_EQ (killed.status, 0) << killed.output;
      }
  }
}

TEST (FoldKeepOn, IdleConnectionKeepsItsSession)
{
  expect (scenario (ON, [] { }), KEPT);
}

TEST (FoldKeepOn, BrokerResetKeepsSession)
{
  expect (scenario (ON, []
  {
    const auto reset = R ().run ({"cubrid", "broker", "reset", "konon"});
    EXPECT_EQ (reset.status, 0) << reset.output;
    usleep (2 * 1000 * 1000);
  }), KEPT);
}

TEST (FoldKeepOn, SocketFailureEndsSession)
{
  expect (scenario (ON, [] { usleep (2 * 1000 * 1000); }, true), ENDED);
}

TEST (FoldKeepOn, KillTransactionEndsSession)
{
  expect (scenario (ON, [] { kill_sessions (); usleep (2 * 1000 * 1000); }), ENDED);
}

TEST (FoldKeepOn, SessionTimeoutOutsideTransactionEndsSession)
{
  expect (scenario (TIMEOUT, [] { usleep (10 * 1000 * 1000); }), ENDED);
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fkon", root::SESSION_PARAMETERS, brokers));
}
