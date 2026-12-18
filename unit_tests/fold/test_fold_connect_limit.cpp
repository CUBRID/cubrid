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

// A tool's connect is bounded by connection_timeout (2 seconds here; the default is 5): a host that
// cannot be reached, a server that does not answer, and a cub_master that does not answer end in the
// connect failure within the limit. With cub_master not answering, a tool of this host still connects
// (it reaches the server by its local socket). A tool of another host runs inside the namespace of
// fold_test_remote.hpp.

#include "fold_test_remote.hpp"

using namespace fold_test;

namespace
{
  const double LIMIT = 2.0;	// connection_timeout of this root

  root &R ()
  {
    return server_environment::instance ();
  }

  struct outcome
  {
    int status;
    double seconds;
    std::string output;
  };

  outcome timed (std::vector<std::string> args, bool from_another_host = false)
  {
    if (from_another_host)
      {
	const std::vector<std::string> inside = {"nsenter", "-U", "-n", "--preserve-credentials", "-t",
						 std::to_string (remote::the_namespace ()), "setpriv", "--bounding-set=-all"
						};
	args.insert (args.begin (), inside.begin (), inside.end ());
      }
    const auto from = std::chrono::steady_clock::now ();
    const auto r = R ().run (args, "", 40);
    return {r.status, std::chrono::duration<double> (std::chrono::steady_clock::now () - from).count (), r.output};
  }

  // The connect failed, at the limit: not at once (it waited for the answer) and not later.
  void expect_limited (const outcome &o, const std::string &what)
  {
    EXPECT_NE (o.status, 0) << what;
    EXPECT_NE (o.output.find ("Failed to connect to database server"), std::string::npos) << what << ": " << o.output;
    EXPECT_GE (o.seconds, LIMIT - 0.5) << what;
    EXPECT_LE (o.seconds, LIMIT + 2.0) << what << ": " << o.output;
  }

  std::vector<std::vector<std::string>> tools_for (const std::string &target)
  {
    return {{"csql", "-u", "dba", "-c", "select 1", target}, {"cubrid", "lockdb", target}, {"cubrid", "compactdb", "-C", target}};
  }

  // A process of this root, stopped until the end of the scope.
  struct stopped
  {
    pid_t pid;

    explicit stopped (pid_t p) : pid (p)
    {
      EXPECT_GT (pid, 0);
      kill (pid, SIGSTOP);
    }

    ~stopped ()
    {
      kill (pid, SIGCONT);
    }
  };
}

TEST (FoldConnectLimit, HostThatCannotBeReached)
{
  const std::string target = "nodb@192.0.2.1";
  fs::create_directories (R ().dir / "tmp" / "ul");
  auto tools = tools_for (target);
  tools.push_back ({"cubrid", "checkdb", "-C", target});
  tools.push_back ({"cubrid", "unloaddb", "-C", "-s", "-O", (R ().dir / "tmp" / "ul").string (), target});
  tools.push_back ({"cubrid", "loaddb", "-C", "-u", "dba", "-d", "/dev/null", target});
  for (const auto &t : tools)
    {
      expect_limited (timed (t), t[0] + " " + t[1]);
    }
}

TEST (FoldConnectLimit, ServerThatDoesNotAnswer)
{
  const std::string far = R ().db + "@" + remote::HOST_FROM_NAMESPACE;
  ASSERT_EQ (timed ({"cubrid", "lockdb", far}, true).status, 0);
  {
    stopped server (R ().server_pid ());
    for (const auto &t : tools_for (R ().db))
      {
	expect_limited (timed (t), "here: " + t[0] + " " + t[1]);
      }
    for (const auto &t : tools_for (far))
      {
	expect_limited (timed (t, true), "another host: " + t[0] + " " + t[1]);
      }
  }
  EXPECT_EQ (timed ({"csql", "-u", "dba", "-c", "select 1", R ().db}).status, 0);
  EXPECT_EQ (timed ({"cubrid", "lockdb", far}, true).status, 0);
}

// A port nobody listens on refuses the connection: the tools fail at once, without waiting for the limit.
TEST (FoldConnectLimit, PortThatRefuses)
{
  // the namespace's own address: no cub_master there
  for (const auto &t : tools_for (R ().db + "@10.0.2.100"))
    {
      const outcome o = timed (t, true);
      EXPECT_NE (o.status, 0) << t[0] << " " << t[1];
      EXPECT_NE (o.output.find ("Failed to connect to database server"),
		 std::string::npos) << t[0] << " " << t[1] << ": " << o.output;
      EXPECT_LT (o.seconds, LIMIT - 0.5) << t[0] << " " << t[1] << ": " << o.output;
    }
}

// The limit ends when the server has taken the connection: a login that then takes twice the limit succeeds.
// (The item of this test starts the server with a held login: FOLD_TEST_LOGIN_HOLD_MSECS.)
TEST (FoldConnectLimit, LoginThatTakesLongerThanTheLimit)
{
  const double held = std::stod (env_or ("FOLD_TEST_LOGIN_HOLD_MSECS", "0")) / 1000;
  ASSERT_GT (held, LIMIT) << "an item with a held login";
  for (const bool far :
       {
	       false, true
       })
    {
      const outcome o = far ? timed ({"cubrid", "lockdb", R ().db + "@" + remote::HOST_FROM_NAMESPACE}, true)
			: timed ({"csql", "-u", "dba", "-c", "select 1", R ().db});
      EXPECT_EQ (o.status, 0) << far << ": " << o.output;
      EXPECT_GE (o.seconds, held - 0.2) << far;
    }
}

TEST (FoldConnectLimit, MasterThatDoesNotAnswer)
{
  const std::string far = R ().db + "@" + remote::HOST_FROM_NAMESPACE;
  {
    stopped master (R ().master_pid ());
    const auto local_csql = timed ({"csql", "-u", "dba", "-c", "select 1", R ().db});
    EXPECT_EQ (local_csql.status, 0) << local_csql.output;
    EXPECT_LT (local_csql.seconds, 1.5);
    EXPECT_EQ (timed ({"cubrid", "lockdb", R ().db}).status, 0);
    for (const auto &t : tools_for (far))
      {
	expect_limited (timed (t, true), "another host: " + t[0] + " " + t[1]);
      }
  }
  EXPECT_EQ (timed ({"cubrid", "lockdb", far}, true).status, 0);
}

int
main (int argc, char **argv)
{
  auto *environment = new server_environment ("fclim", "connection_timeout=2\n");
  const std::string hold = env_or ("FOLD_TEST_LOGIN_HOLD_MSECS", "");
  if (!hold.empty ())
    {
      environment->before_start = [hold] (root &r)
      {
	r.server_extra["CUBRID_UNIT_TEST_LOGIN_HOLD_MSECS"] = hold;
      };
    }
  return fold_test::run_all (argc, argv, environment);
}
