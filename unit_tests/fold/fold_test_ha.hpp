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

// Two HA nodes without containers: one user namespace, and per node a network, mount, UTS and IPC namespace
// (a host name and an /etc/hosts of its own), a veth pair between them, and a test root of its own over the
// install. The two roots hold the same database name and the same ports.

#ifndef _FOLD_TEST_HA_HPP_
#define _FOLD_TEST_HA_HPP_

#include "fold_test_env.hpp"

#include <sys/wait.h>

namespace fold_test
{
  namespace ha
  {
    const char *const DB = "hadb";

    template <typename F>
    bool until (double seconds, F done)
    {
      const auto end = std::chrono::steady_clock::now () + std::chrono::duration<double> (seconds);
      while (!done ())
	{
	  if (std::chrono::steady_clock::now () > end)
	    {
	      return false;
	    }
	  usleep (200 * 1000);
	}
      return true;
    }

    class cluster
    {
      public:
	root node[2];
	pid_t holder[2] = {-1, -1};

	static std::string name_of (int k)
	{
	  return "hanode" + std::to_string (k + 1);
	}

	static std::string address_of (int k)
	{
	  return "10.89.0.1" + std::to_string (k + 1);
	}

	std::vector<std::string> prefix (int k) const
	{
	  return {"nsenter", "-U", "-n", "-m", "-u", "-i", "--preserve-credentials", "-t", std::to_string (holder[k])};
	}

	// extra_ha: lines added to [common] of cubrid_ha.conf (shorter timers of an item); extra_conf: lines added to
	// cubrid.conf of both nodes, which their servers boot with.
	void create (const std::string &extra_ha = "", const std::string &extra_conf = "")
	{
	  root::sweep_port_slot ();	// before this item's own files appear in the run directory
	  holder[0] = hold ({"unshare", "-r", "-n", "-m", "-u", "-i", "sleep", "600"});
	  ASSERT_GT (holder[0], 0);
	  holder[1] = hold ({"nsenter", "-U", "--preserve-credentials", "-t", std::to_string (holder[0]),
			     "unshare", "-n", "-m", "-u", "-i", "sleep", "600"});
	  ASSERT_GT (holder[1], 0);
	  const fs::path hosts = fs::path (env_or ("FOLD_TEST_RUN_DIR", "")) / ("fha-hosts-" + env_or ("FOLD_TEST_PORT", "0"));
	  std::ofstream (hosts) << "127.0.0.1 localhost\n" << address_of (0) << " " << name_of (0) << "\n"
				<< address_of (1) << " " << name_of (1) << "\n";
	  ASSERT_TRUE (in (0, "/usr/sbin/ip link add fha0 type veth peer name fha1"));
	  ASSERT_TRUE (in (0, "/usr/sbin/ip link set fha1 netns /proc/" + std::to_string (holder[1]) + "/ns/net"));
	  for (int k = 0; k < 2; k++)
	    {
	      const std::string device = "fha" + std::to_string (k);
	      ASSERT_TRUE (in (k, "/usr/sbin/ip addr add " + address_of (k) + "/24 dev " + device));
	      ASSERT_TRUE (in (k, "/usr/sbin/ip link set " + device + " up"));
	      ASSERT_TRUE (in (k, "/usr/sbin/ip link set lo up"));
	      ASSERT_TRUE (in (k, "hostname " + name_of (k)));
	      ASSERT_TRUE (in (k, "mount --bind " + hosts.string () + " /etc/hosts"));
	      node[k].wrap = prefix (k);
	      ASSERT_NO_FATAL_FAILURE (node[k].create (DB,
				       "ha_mode=on\nstored_procedure=no\ncall_stack_dump_activation_list=0\nforce_remove_log_archives=no\nlog_max_archives=10\n"
				       + extra_conf,
				       "fhan" + std::to_string (k + 1)));
	      std::ofstream conf (node[k].dir / "conf" / "cubrid_ha.conf");
	      conf << "[common]\nha_port_id=" << node[k].port + 50 << "\nha_node_list=hagrp@" << name_of (0) << ":" << name_of (1)
		   << "\nha_db_list=" << DB << "\nha_copy_sync_mode=sync:sync\n"
		   // a key given twice keeps its first value: an item's own limit replaces this one
		   << (extra_ha.find ("ha_apply_max_mem_size=") == std::string::npos ? "ha_apply_max_mem_size=500\n" : "")
		   << "ha_init_timer_in_msec=1000\nha_heartbeat_interval_in_msecs=200\n"
		   << "ha_calc_score_interval_in_msecs=500\nha_failover_wait_time_in_msecs=500\n"
		   << "ha_process_start_confirm_interval_in_msecs=500\nha_changemode_interval_in_msecs=1000\n" << extra_ha;
	      conf.close ();
	      ASSERT_TRUE (conf);
	    }
	}

	// heartbeat start on both nodes at once (one start takes 13 seconds); node 1, the first of ha_node_list,
	// becomes the master.
	void start ()
	{
	  std::string out[2];
	  pid_t starting[2];
	  for (int k = 0; k < 2; k++)
	    {
	      starting[k] = node[k].spawn ({"cubrid", "heartbeat", "start"}, out[k], "", 120);
	      ASSERT_GT (starting[k], 0);
	    }
	  for (int k = 0; k < 2; k++)
	    {
	      ASSERT_EQ (root::wait (starting[k]), 0) << read_file (out[k]);
	    }
	  ASSERT_TRUE (until (60, [this] { return mode (0).find ("is active") != std::string::npos; })) << mode (0);
	}

	std::string mode (int k) const
	{
	  return node[k].run ({"cubrid", "changemode", std::string (DB) + "@localhost"}).output;
	}

	result sql (int k, const std::string &statements) const
	{
	  return node[k].run ({"csql", "-u", "dba", std::string (DB) + "@localhost", "-c", statements}, "", 120);
	}

	// count(*) of the table, -1 when the statement failed.
	int count (int k, const std::string &table) const
	{
	  const auto r = sql (k, "select count(*) from " + table);
	  const auto found = matching_lines (r.output, " +[0-9]+ *");
	  return r.status == 0 && found.size () == 1 ? std::stoi (found[0]) : -1;
	}

	// The lines of `heartbeat status` for the server and its two groups, sorted.
	std::vector<std::string> processes (int k) const
	{
	  auto found = matching_lines (node[k].run ({"cubrid", "heartbeat", "status"}).output,
				       " +(Applylogdb|Copylogdb|Server) .*");
	  std::sort (found.begin (), found.end ());
	  return found;
	}

	int registered (int k) const
	{
	  int n = 0;
	  for (const auto &line : processes (k))
	    {
	      n += line.find ("state registered") != std::string::npos;
	    }
	  return n;
	}

	// The copy log directory node k keeps of its peer.
	std::string copy_log (int k) const
	{
	  return (node[k].dir / "databases" / (std::string (DB) + "_" + name_of (1 - k))).string ();
	}

	// Pids, times, log addresses and the node's root are not compared.
	std::string normalize (int k, std::string text) const
	{
	  for (size_t at; (at = text.find (node[k].dir.string ())) != std::string::npos;)
	    {
	      text.replace (at, node[k].dir.string ().size (), "ROOT");
	    }
	  text = std::regex_replace (text, std::regex ("pid [0-9]+"), "pid N");
	  text = std::regex_replace (text, std::regex ("[0-9]{2}:[0-9]{2}:[0-9]{2}\\.[0-9]+ (AM|PM) [0-9/]+ \\([0-9]+\\)"),
				     "TIME");
	  text = std::regex_replace (text, std::regex ("[0-9]+ \\| +[0-9]+"), "LSA");
	  text = std::regex_replace (text, std::regex ("\\([0-9.]+ sec\\)"), "(T sec)");
	  text = std::regex_replace (text, std::regex ("(Commit count +: )[0-9]+"), "$1N");
	  text = std::regex_replace (text, std::regex ("[ \t]+"), " ");
	  std::string kept;
	  for (const auto &line : lines (text))
	    {
	      if (line.find_first_not_of (' ') != std::string::npos)
		{
		  kept += line + "\n";
		}
	    }
	  return kept;
	}

	void destroy ()
	{
	  for (int k = 0; k < 2; k++)
	    {
	      if (!node[k].dir.empty ())
		{
		  node[k].destroy ();
		}
	    }
	  std::error_code ignored;
	  fs::remove (fs::path (env_or ("FOLD_TEST_RUN_DIR", "")) / ("fha-hosts-" + env_or ("FOLD_TEST_PORT", "0")), ignored);
	  for (pid_t pid : holder)
	    {
	      if (pid > 0)
		{
		  kill (pid, SIGKILL);
		  waitpid (pid, nullptr, 0);
		}
	    }
	}

	// A command in node k's namespaces as the root of the user namespace (an address, a link).
	bool in (int k, const std::string &command) const
	{
	  std::string line;
	  for (const auto &word : prefix (k))
	    {
	      line += word + " ";
	    }
	  return system ((line + command + " > /dev/null 2>&1").c_str ()) == 0;
	}

      private:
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
    };

    // The cluster of a test binary: started before its tests, heartbeat stopped on both nodes after them.
    class environment : public ::testing::Environment
    {
      public:
	static cluster &instance ()
	{
	  static cluster c;
	  return c;
	}

	explicit environment (std::string extra_ha = "", std::string extra_conf = "")
	  : m_extra_ha (std::move (extra_ha)), m_extra_conf (std::move (extra_conf))
	{
	}

	void SetUp () override
	{
	  ASSERT_NO_FATAL_FAILURE (instance ().create (m_extra_ha, m_extra_conf));
	  ASSERT_NO_FATAL_FAILURE (instance ().start ());
	}

	// heartbeat stop on both nodes at once, as start (): one after the other, a loaded run's HA item ran into
	// its TIMEOUT
	void TearDown () override
	{
	  std::string out[2];
	  pid_t stopping[2] = {-1, -1};
	  for (int k = 0; k < 2; k++)
	    {
	      if (!instance ().node[k].dir.empty () && instance ().node[k].master_pid () > 0)
		{
		  stopping[k] = instance ().node[k].spawn ({"cubrid", "heartbeat", "stop"}, out[k], "", 120);
		}
	    }
	  for (int k = 0; k < 2; k++)
	    {
	      if (stopping[k] > 0)
		{
		  root::wait (stopping[k]);
		  const std::string output = read_file (out[k]);
		  EXPECT_NE (output.find ("++ cubrid heartbeat stop: success"), std::string::npos) << output;
		}
	    }
	  instance ().destroy ();
	}

      private:
	std::string m_extra_ha;
	std::string m_extra_conf;
    };
  }
}

#endif // _FOLD_TEST_HA_HPP_
