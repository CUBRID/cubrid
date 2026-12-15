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

// HA idle session close on state change (#680, ADR 0096): three HA nodes (hanode1 active, hanode2
// and hanode3 standby) in unprivileged namespaces joined by a Linux bridge, each running two
// slave-only brokers (KEEP_CONNECTION=AUTO and KEEP_CONNECTION=ON, SQL_LOG=ON). Table `whoami` has
// no primary key so HA does not replicate its rows and each node holds its own name. JDBC and CCI
// clients with altHosts connect to hanode2 and hanode3, read whoami, go idle, and read again after
// hanode1 dies and one standby becomes active: every second read reaches the remaining standby with
// no error, and the new active's SQL log records the refusal warning for each closed idle session.

#include "fold_test_cci.hpp"
#include "fold_test_ha.hpp"

#include <sys/stat.h>

using namespace fold_test;

namespace
{
  const int NODES = 3;

  struct three_node_cluster
  {
    root node[NODES];
    pid_t bridge_holder = -1;
    pid_t holder[NODES] = {-1, -1, -1};

    static std::string name_of (int k)
    {
      return "hanode" + std::to_string (k + 1);
    }

    static std::string address_of (int k)
    {
      return "10.89.1.1" + std::to_string (k + 1);
    }

    std::vector<std::string> prefix (pid_t target) const
    {
      return {"nsenter", "-U", "-n", "-m", "-u", "-i", "--preserve-credentials", "-t", std::to_string (target)};
    }

    bool in_target (pid_t target, const std::string &command) const
    {
      std::string line;
      for (const auto &word : prefix (target))
	{
	  line += word + " ";
	}
      return system ((line + command + " > /dev/null 2>&1").c_str ()) == 0;
    }

    static pid_t hold (std::vector<std::string> args)
    {
      std::vector<char *> argv;
      for (auto &arg : args)
	{
	  argv.push_back (&arg[0]);
	}
      argv.push_back (nullptr);
      fflush (nullptr);
      const pid_t pid = fork ();
      if (pid == 0)
	{
	  execvp (argv[0], argv.data ());
	  _exit (127);
	}
      for (int i = 0; i < 200 && read_file ("/proc/" + std::to_string (pid) + "/comm") != "sleep\n"; i++)
	{
	  usleep (20 * 1000);
	}
      return read_file ("/proc/" + std::to_string (pid) + "/comm") == "sleep\n" ? pid : -1;
    }

    void create ()
    {
      root::sweep_port_slot ();
      // One user namespace owns a bridge network namespace and three per-node namespaces.
      bridge_holder = hold ({"unshare", "-r", "-n", "-m", "-u", "-i", "sleep", "600"});
      ASSERT_GT (bridge_holder, 0);
      ASSERT_TRUE (in_target (bridge_holder, "/usr/sbin/ip link add fhabr0 type bridge"));
      ASSERT_TRUE (in_target (bridge_holder, "/usr/sbin/ip link set fhabr0 up"));
      ASSERT_TRUE (in_target (bridge_holder, "/usr/sbin/ip link set lo up"));

      const fs::path hosts =
	      fs::path (env_or ("FOLD_TEST_RUN_DIR", "")) / ("fha3-hosts-" + env_or ("FOLD_TEST_PORT", "0"));
      {
	std::ofstream h (hosts);
	h << "127.0.0.1 localhost\n";
	for (int k = 0; k < NODES; k++)
	  {
	    h << address_of (k) << " " << name_of (k) << "\n";
	  }
	ASSERT_TRUE (h);
      }

      for (int k = 0; k < NODES; k++)
	{
	  holder[k] = hold ({"nsenter", "-U", "--preserve-credentials", "-t", std::to_string (bridge_holder),
			     "unshare", "-n", "-m", "-u", "-i", "sleep", "600"});
	  ASSERT_GT (holder[k], 0);
	  const std::string veth = "fhav" + std::to_string (k);
	  const std::string brif = "fhab" + std::to_string (k);
	  ASSERT_TRUE (in_target (bridge_holder, "/usr/sbin/ip link add " + veth + " type veth peer name " + brif));
	  ASSERT_TRUE (in_target (bridge_holder, "/usr/sbin/ip link set " + brif + " master fhabr0"));
	  ASSERT_TRUE (in_target (bridge_holder, "/usr/sbin/ip link set " + brif + " up"));
	  ASSERT_TRUE (in_target (bridge_holder,
				  "/usr/sbin/ip link set " + veth + " netns /proc/" + std::to_string (holder[k]) + "/ns/net"));
	  ASSERT_TRUE (in_target (holder[k], "/usr/sbin/ip addr add " + address_of (k) + "/24 dev " + veth));
	  ASSERT_TRUE (in_target (holder[k], "/usr/sbin/ip link set " + veth + " up"));
	  ASSERT_TRUE (in_target (holder[k], "/usr/sbin/ip link set lo up"));
	  ASSERT_TRUE (in_target (holder[k], "hostname " + name_of (k)));
	  ASSERT_TRUE (in_target (holder[k], "mount --bind " + hosts.string () + " /etc/hosts"));

	  node[k].wrap = prefix (holder[k]);
	  ASSERT_NO_FATAL_FAILURE (node[k].create (ha::DB,
						   "ha_mode=on\nstored_procedure=no\ncall_stack_dump_activation_list=0\n"
						   "force_remove_log_archives=no\nlog_max_archives=10\n",
						   "fh3n" + std::to_string (k + 1)));
	  std::ofstream conf (node[k].dir / "conf" / "cubrid_ha.conf");
	  conf << "[common]\nha_port_id=" << node[k].port + 50
	       << "\nha_node_list=hagrp@" << name_of (0) << ":" << name_of (1) << ":" << name_of (2)
	       << "\nha_db_list=" << ha::DB
	       << "\nha_copy_sync_mode=sync:sync:sync\nha_apply_max_mem_size=500\n"
	       << "ha_init_timer_in_msec=1000\nha_heartbeat_interval_in_msecs=200\n"
	       << "ha_calc_score_interval_in_msecs=500\nha_failover_wait_time_in_msecs=500\n"
	       << "ha_process_start_confirm_interval_in_msecs=500\nha_changemode_interval_in_msecs=1000\n";
	  conf.close ();
	  ASSERT_TRUE (conf);
	}
    }

    void start ()
    {
      std::string out[NODES];
      pid_t starting[NODES];
      for (int k = 0; k < NODES; k++)
	{
	  starting[k] = node[k].spawn ({"cubrid", "heartbeat", "start"}, out[k], "", 120);
	  ASSERT_GT (starting[k], 0);
	}
      for (int k = 0; k < NODES; k++)
	{
	  ASSERT_EQ (root::wait (starting[k]), 0) << read_file (out[k]);
	}
      ASSERT_TRUE (ha::until (60, [this] { return mode (0).find ("is active") != std::string::npos; })) << mode (0);
      ASSERT_TRUE (ha::until (60, [this]
      {
	return mode (1).find ("is standby") != std::string::npos
	       && mode (2).find ("is standby") != std::string::npos;
      })) << mode (1) << mode (2);
    }

    std::string mode (int k) const
    {
      return node[k].run ({"cubrid", "changemode", std::string (ha::DB) + "@localhost"}).output;
    }

    result sql (int k, const std::string &statements, const std::vector<std::string> &extra_args = {}) const
    {
      std::vector<std::string> args = {"csql", "-u", "dba"};
      args.insert (args.end (), extra_args.begin (), extra_args.end ());
      args.push_back (std::string (ha::DB) + "@localhost");
      args.push_back ("-c");
      args.push_back (statements);
      return node[k].run (args, "", 120);
    }

    void destroy ()
    {
      std::string out[NODES];
      pid_t stopping[NODES] = {-1, -1, -1};
      for (int k = 0; k < NODES; k++)
	{
	  if (!node[k].dir.empty ())
	    {
	      node[k].stop_broker ();
	      if (node[k].master_pid () > 0)
		{
		  stopping[k] = node[k].spawn ({"cubrid", "heartbeat", "stop"}, out[k], "", 120);
		}
	    }
	}
      for (int k = 0; k < NODES; k++)
	{
	  if (stopping[k] > 0)
	    {
	      root::wait (stopping[k]);
	    }
	}
      for (int k = 0; k < NODES; k++)
	{
	  if (!node[k].dir.empty ())
	    {
	      node[k].destroy ();
	    }
	}
      std::error_code ignored;
      fs::remove (fs::path (env_or ("FOLD_TEST_RUN_DIR", "")) / ("fha3-hosts-" + env_or ("FOLD_TEST_PORT", "0")),
		  ignored);
      for (int k = 0; k < NODES; k++)
	{
	  if (holder[k] > 0)
	    {
	      kill (holder[k], SIGKILL);
	      waitpid (holder[k], nullptr, 0);
	      holder[k] = -1;
	    }
	}
      if (bridge_holder > 0)
	{
	  kill (bridge_holder, SIGKILL);
	  waitpid (bridge_holder, nullptr, 0);
	  bridge_holder = -1;
	}
    }
  };

  class ThreeNodeEnv : public ::testing::Environment
  {
    public:
      static three_node_cluster &instance ()
      {
	static three_node_cluster c;
	return c;
      }

      void SetUp () override
      {
	ASSERT_NO_FATAL_FAILURE (instance ().create ());
	ASSERT_NO_FATAL_FAILURE (instance ().start ());
      }

      void TearDown () override
      {
	instance ().destroy ();
      }
  };

  three_node_cluster &C ()
  {
    return ThreeNodeEnv::instance ();
  }

  std::string who_cci (int con)
  {
    T_CCI_ERROR err = {};
    const int req = cci_prepare (con, "SELECT n FROM whoami", 0, &err);
    if (req < 0)
      {
	return "ERR " + std::to_string (err.err_code != 0 ? err.err_code : req) + " " + err.err_msg;
      }
    const int r = cci_execute (req, 0, 0, &err);
    if (r < 0)
      {
	cci_close_req_handle (req);
	return "ERR " + std::to_string (err.err_code != 0 ? err.err_code : r) + " " + err.err_msg;
      }
    char *v = nullptr;
    int ind = 0;
    std::string out;
    if (cci_cursor (req, 1, CCI_CURSOR_FIRST, &err) < 0 || cci_fetch (req, &err) < 0
	|| cci_get_data (req, 1, CCI_A_TYPE_STR, &v, &ind) < 0 || ind < 0 || v == nullptr)
      {
	out = "ERR " + std::to_string (err.err_code) + " " + err.err_msg;
      }
    else
      {
	out.assign (v, (size_t) ind);
      }
    cci_close_req_handle (req);
    return out;
  }

  std::string self_exe_path;

  int run_cci_client_mode (int argc, char **argv)
  {
    const char *go_file = argv[2];
    std::vector<int> cons;
    for (int i = 3; i < argc; i++)
      {
	T_CCI_ERROR err = {};
	std::string url = argv[i], user = "dba", pass;
	const int con = cci_connect_with_url_ex (url.data (), user.data (), pass.data (), &err);
	if (con < 0)
	  {
	    printf ("connect %d ERR %d %s\n", i - 2, err.err_code != 0 ? err.err_code : con, err.err_msg);
	    fflush (stdout);
	    return 1;
	  }
	cci_set_autocommit (con, CCI_AUTOCOMMIT_TRUE);
	printf ("before %d %s\n", i - 2, who_cci (con).c_str ());
	cons.push_back (con);
      }
    printf ("idle\n");
    fflush (stdout);
    for (int t = 0; t < 1200 && access (go_file, F_OK) != 0; t++)
      {
	usleep (100 * 1000);
      }
    for (size_t i = 0; i < cons.size (); i++)
      {
	T_CCI_ERROR err = {};
	printf ("after %zu %s\n", i + 1, who_cci (cons[i]).c_str ());
	cci_disconnect (cons[i], &err);
      }
    fflush (stdout);
    return 0;
  }
}

TEST (FoldHaIdleClose, SlaveOnlyBrokerIdleSessionsCloseOnFailover)
{
  // Start AUTO (index 0) and ON (index 1) slave-only brokers on all three nodes.
  for (int k = 0; k < NODES; k++)
    {
      const std::string sections =
	      C ().node[k].broker_section ("R680SO", 0,
					   "MIN_NUM_APPL_SERVER=3\nMAX_NUM_APPL_SERVER=3\nSQL_LOG=ON\n"
					   "KEEP_CONNECTION=AUTO\nACCESS_MODE=SO\n")
	      + C ().node[k].broker_section ("R680SON", 1,
					     "MIN_NUM_APPL_SERVER=3\nMAX_NUM_APPL_SERVER=3\nSQL_LOG=ON\n"
					     "KEEP_CONNECTION=ON\nACCESS_MODE=SO\n");
      ASSERT_NO_FATAL_FAILURE (C ().node[k].start_broker (sections));
    }

  // Create unkeyed table `whoami` on active hanode1 (DDL replicates, unkeyed DML does not).
  result made;
  ASSERT_TRUE (ha::until (20, [&made]
  {
    made = C ().sql (0, "create table whoami (n varchar(8)); insert into whoami values ('n1');");
    return made.status == 0 || made.output.find ("updates are disabled") == std::string::npos;
  })) << made.output;
  ASSERT_EQ (made.status, 0) << made.output;

  for (int k = 1; k < NODES; k++)
    {
      ASSERT_TRUE (ha::until (30, [k]
      {
	const auto r = C ().sql (k, "select count(*) from db_class where class_name = 'whoami'");
	return r.status == 0 && !matching_lines (r.output, " +1 *").empty ();
      }));
      const auto ins = C ().sql (k, "insert into whoami values ('n" + std::to_string (k + 1) + "')",
				 {"--sysadm", "--write-on-standby"});
      ASSERT_EQ (ins.status, 0) << ins.output;
    }

  const int p_auto = C ().node[1].broker_port;
  const int p_on = C ().node[1].broker_port + 1;
  const fs::path go_file = C ().node[0].dir / "tmp" / "go";
  std::error_code ignored;
  fs::remove (go_file, ignored);

  // Compile HaIdleClose.java once in node 0's tmp/java.
  const fs::path java_src = fs::path (env_or ("FOLD_TEST_SOURCE_DIR", "")) / "java" / "HaIdleClose.java";
  const std::string jar = (C ().node[0].install / "jdbc" / "cubrid_jdbc.jar").string ();
  const fs::path classes = C ().node[0].dir / "tmp" / "java";
  fs::create_directories (classes);
  const auto compiled = C ().node[0].run ({"javac", "-cp", jar, "-d", classes.string (), java_src.string ()}, "", 120);
  ASSERT_EQ (compiled.status, 0) << compiled.output;

  const auto make_urls = [&] (const std::string &scheme) -> std::vector<std::string>
  {
    const std::string db = ha::DB;
    const std::string sa = std::to_string (p_auto), so = std::to_string (p_on);
    return {
      scheme + ":hanode2:" + sa + ":" + db + ":::?altHosts=hanode3:" + sa,
      scheme + ":hanode2:" + so + ":" + db + ":::?altHosts=hanode3:" + so,
      scheme + ":hanode3:" + sa + ":" + db + ":::?altHosts=hanode2:" + sa,
      scheme + ":hanode3:" + so + ":" + db + ":::?altHosts=hanode2:" + so,
    };
  };

  const auto jdbc_urls = make_urls ("jdbc:cubrid");
  const auto cci_urls = make_urls ("cci:CUBRID");

  std::vector<std::string> jdbc_cmd = {"java", "-cp", classes.string () + ":" + jar, "HaIdleClose", go_file.string ()};
  jdbc_cmd.insert (jdbc_cmd.end (), jdbc_urls.begin (), jdbc_urls.end ());
  std::string jdbc_out_file;
  const pid_t jdbc_pid = C ().node[0].spawn (jdbc_cmd, jdbc_out_file, "", 120);
  ASSERT_GT (jdbc_pid, 0);

  std::vector<std::string> cci_cmd = {self_exe_path, "--cci-client", go_file.string ()};
  cci_cmd.insert (cci_cmd.end (), cci_urls.begin (), cci_urls.end ());
  std::string cci_out_file;
  const pid_t cci_pid = C ().node[0].spawn (cci_cmd, cci_out_file, "", 120);
  ASSERT_GT (cci_pid, 0);

  // Wait until both clients have run their initial SELECTs and are idle.
  ASSERT_TRUE (ha::until (30, [&]
  {
    return read_file (jdbc_out_file).find ("\nidle\n") != std::string::npos
	   && read_file (cci_out_file).find ("\nidle\n") != std::string::npos;
  })) << "jdbc:\n" << read_file (jdbc_out_file) << "\ncci:\n" << read_file (cci_out_file);

  // Kill hanode1's master and server (simulating active node crash), wait for one standby to promote.
  C ().node[0].kill_all ();
  int act = -1;
  ASSERT_TRUE (ha::until (60, [&act]
  {
    for (int k = 1; k < NODES; k++)
      {
	if (C ().mode (k).find ("is active") != std::string::npos)
	  {
	    act = k;
	    return true;
	  }
      }
    return false;
  })) << "n2: " << C ().mode (1) << " n3: " << C ().mode (2);

  const int stb = 3 - act;	// 1 <-> 2
  const std::string want_stb = "n" + std::to_string (stb + 1);

  // Wait until the new active's SQL logs record the refusal warning for all 4 idle sessions
  // (2 JDBC + 2 CCI on that node's AUTO and ON slave-only brokers).
  const auto count_warns = [act] () -> int
  {
    int count = 0;
    const fs::path log_dir = C ().node[act].dir / "log" / "broker" / "sql_log";
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator (log_dir, ec))
      {
	const std::string text = read_file (entry.path ());
	const std::string needle = "HA state refuses this broker's type";
	for (size_t pos = text.find (needle); pos != std::string::npos; pos = text.find (needle, pos + needle.size ()))
	  {
	    count++;
	  }
      }
    return count;
  };
  EXPECT_TRUE (ha::until (15, [&] { return count_warns () >= 4; })) << "warn lines on n" << (act + 1) << ": " << count_warns ();

  // Signal both clients to execute their second SELECT.
  {
    std::ofstream go (go_file);
    go << "go\n";
    ASSERT_TRUE (go);
  }
  EXPECT_EQ (root::wait (jdbc_pid), 0) << read_file (jdbc_out_file);
  EXPECT_EQ (root::wait (cci_pid), 0) << read_file (cci_out_file);

  const std::string jdbc_out = read_file (jdbc_out_file);
  const std::string cci_out = read_file (cci_out_file);
  for (const auto &label_out : std::vector<std::pair<std::string, std::string>> {{"jdbc", jdbc_out}, {"cci", cci_out}})
    {
      const auto &label = label_out.first;
      const auto &out = label_out.second;
      EXPECT_EQ (matching_lines (out, "before [12] n2|before [34] n3").size (), 4u) << label << ":\n" << out;
      EXPECT_EQ (matching_lines (out, "after [1234] " + want_stb).size (), 4u) << label << " (new active n"
	  << (act + 1) << ", standby " << want_stb << "):\n" << out;
    }
  EXPECT_GE (count_warns (), 4);
}

int
main (int argc, char **argv)
{
  if (argc > 2 && strcmp (argv[1], "--cci-client") == 0)
    {
      return run_cci_client_mode (argc, argv);
    }
  self_exe_path = fs::canonical ("/proc/self/exe").string ();
  return fold_test::run_all (argc, argv, new ThreeNodeEnv ());
}
