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

// HA with the log receiver and the log applier as thread groups of the server: two nodes
// (fold_test_ha.hpp) start, replicate and report; each group stops and starts; a tool started by hand
// ends by SIGTERM; a receiver attaches to a server in maintenance; a slave's server dies and comes
// back; the master node dies, the slave takes over and the old master returns as a slave. What the
// tools print is compared with golden/ha/.

#include "fold_test_golden.hpp"
#include "fold_test_ha.hpp"
#include "fold_test_raw.hpp"

#include <set>
#include <sys/stat.h>

using namespace fold_test;

namespace
{
  const char *SUITE = "ha";

  ha::cluster &C ()
  {
    return ha::environment::instance ();
  }

  std::string joined (const std::vector<std::string> &all)
  {
    std::string text;
    for (const auto &line : all)
      {
	text += line + "\n";
      }
    return text;
  }

  void observe (const std::string &name, int k, const std::string &text)
  {
    golden::compare (SUITE, name, C ().normalize (k, text));
  }

  void observe_processes (const std::string &name, int k)
  {
    observe (name, k, joined (C ().processes (k)));
  }

  // `cubrid heartbeat <args>` on node k: what it printed and its exit status.
  void heartbeat (const std::string &name, int k, const std::vector<std::string> &args)
  {
    std::vector<std::string> all = {"cubrid", "heartbeat"};
    all.insert (all.end (), args.begin (), args.end ());
    const auto r = C ().node[k].run (all, "", 120);
    observe (name, k, r.output + "rc=" + std::to_string (r.status) + "\n");
  }

  // The table of the tests, 1000 rows on both nodes; rows added after are counted by each test.
  int rows = 0;

  void seeded ()
  {
    if (rows == 0)
      {
	// (a server that has just said "active" refuses updates for a moment more)
	result made;
	ASSERT_TRUE (ha::until (20, [&made]
	{
	  made = C ().sql (0, "create table t (id int primary key, v varchar(20)); "
			   "insert into t select rownum, 'seed' from db_class a, db_class b where rownum <= 1000");
	  return made.status == 0 || made.output.find ("updates are disabled") == std::string::npos;
	})) << made.output;
	ASSERT_EQ (made.status, 0) << made.output;
	rows = 1000;
      }
    ASSERT_TRUE (ha::until (30, [] { return C ().count (1, "t") == rows; })) << C ().count (1, "t");
  }

  void one_more_row_reaches (int from, int to, const std::string &what)
  {
    const auto added = C ().sql (from, "insert into t values (" + std::to_string (2000 + rows) + ", '" + what + "')");
    ASSERT_EQ (added.status, 0) << added.output;
    rows++;
    EXPECT_TRUE (ha::until (40, [to] { return C ().count (to, "t") == rows; })) << what << ": " << C ().count (to,
	"t") << " of " << rows;
    const std::string all = "select id, v from t order by id";
    const auto sent = matching_lines (C ().sql (from, all).output, " +[0-9]+ +'.*' *");
    EXPECT_EQ ((int) sent.size (), rows) << what;
    EXPECT_TRUE (sent == matching_lines (C ().sql (to, all).output, " +[0-9]+ +'.*' *")) << what << ": the rows differ";
  }

  std::string applyinfo (int k, const std::vector<std::string> &options)
  {
    std::vector<std::string> all = {"cubrid", "applyinfo", "-L", C ().copy_log (k)};
    all.insert (all.end (), options.begin (), options.end ());
    all.push_back (ha::DB);
    const auto r = C ().node[k].run (all, "", 120);
    return r.output + "rc=" + std::to_string (r.status) + "\n";
  }

  std::string error_codes (int k, const std::string &file, const std::string &dropped)
  {
    std::set<std::string> codes;
    const std::string text = read_file (C ().node[k].dir / "log" / file);
    const std::regex code ("ERROR CODE = -[0-9]+");
    for (std::sregex_iterator it (text.begin (), text.end (), code), end; it != end; ++it)
      {
	if (it->str () != dropped)
	  {
	    codes.insert (it->str ());
	  }
      }
    std::string all;
    for (const auto &c : codes)
      {
	all += c + "\n";
      }
    return all;
  }
}

// The nodes' modes and groups after the start, replication of a table, applyinfo with and without the
// master's log header, and the error log files of the two groups.
TEST (FoldHa, StartsReplicatesAndReports)
{
  observe ("start-mode-n1", 0, C ().mode (0));
  observe ("start-mode-n2", 1, C ().mode (1));
  EXPECT_TRUE (ha::until (30, [] { return C ().registered (0) == 3 && C ().registered (1) == 3; }));
  // (cub_master shows the master's server as to-be-active for a moment after the server itself says active)
  EXPECT_TRUE (ha::until (30, [] { return joined (C ().processes (0)).find ("registered_and_active") != std::string::npos
					  && joined (C ().processes (1)).find ("registered_and_standby") != std::string::npos;
				 }));
  observe_processes ("start-procs-n1", 0);
  observe_processes ("start-procs-n2", 1);
  if (rows == 0)
    {
      // before the first statement the applier has applied nothing
      observe ("applyinfo-start-n2", 1, joined (matching_lines (applyinfo (1, {"-a"}), ".*(count|rc=).*")));
    }
  ASSERT_NO_FATAL_FAILURE (seeded ());
  observe ("repl-count-n2", 1, std::to_string (C ().count (1, "t")) + "\n");
  // the applier is a page behind for a moment after the rows are seen
  EXPECT_TRUE (ha::until (20, [] { return std::regex_search (applyinfo (1, {"-a"}), std::regex ("Insert count +: 1000")); }));
  // the output the wait accepted is the one compared: the master may write a page before each applyinfo, and the
  // applier is behind the copied log for a moment after the copier takes it
  const auto caught_up = [] (const std::vector<std::string> &options)
  {
    std::string out;
    EXPECT_TRUE (ha::until (20, [&out, &options]
    {
      out = applyinfo (1, options);
      return !std::regex_search (out, std::regex ("Delayed log page count +: [1-9]"));
    })) << out;
    return out;
  };
  observe ("applyinfo-n2", 1, caught_up ({"-r", ha::cluster::name_of (0), "-a"}));
  observe ("applyinfo-local-n2", 1, caught_up ({"-a"}));
  std::vector<std::string> files;
  for (const auto &entry : fs::directory_iterator (C ().node[1].dir / "log"))
    {
      const std::string name = entry.path ().filename ().string ();
      if (name.find ("copylogdb") != std::string::npos || name.find ("applylogdb") != std::string::npos)
	{
	  files.push_back (name);
	}
    }
  std::sort (files.begin (), files.end ());
  observe ("erfiles-n2", 1, joined (files));
  // -191 (the peer's server cannot be reached) is logged when a retry falls into a moment the peer is not up yet,
  // -82 (the copy log is not there yet) by which group started first
  observe ("ercodes-copylogdb-n2", 1, error_codes (1, std::string (ha::DB) + "@hanode1_copylogdb.err",
	   "ERROR CODE = -191"));
  observe ("ercodes-applylogdb-n2", 1, error_codes (1, std::string (ha::DB) + "@localhost_applylogdb_hadb_hanode1.err",
	   "ERROR CODE = -82"));
}

namespace
{
  // The group of the slave stops and starts by `cubrid heartbeat`, and replication goes on.
  void group_stops_and_starts (const std::string &group)
  {
    ASSERT_NO_FATAL_FAILURE (seeded ());
    heartbeat (group + "-stop", 1, {group, "stop", ha::DB, "hanode1"});
    EXPECT_TRUE (ha::until (20, [] { return C ().registered (1) == 2; }));
    observe_processes (group + "-stop-procs", 1);
    heartbeat (group + "-start", 1, {group, "start", ha::DB, "hanode1"});
    EXPECT_TRUE (ha::until (20, [] { return C ().registered (1) == 3; }));
    observe_processes (group + "-start-procs", 1);
    one_more_row_reaches (0, 1, "after-restart");
  }

  // The group started by a user's own command registers, ends by SIGTERM with the exit status 1, and cub_master's
  // own start works again after it.
  void group_started_by_hand (const std::string &group)
  {
    ASSERT_NO_FATAL_FAILURE (seeded ());
    ASSERT_EQ (C ().node[1].run ({"cubrid", "heartbeat", group, "stop", ha::DB, "hanode1"}, "", 120).status, 0);
    ASSERT_TRUE (ha::until (20, [] { return C ().registered (1) == 2; }));
    const std::vector<std::string> command = group == "copylogdb"
	? std::vector<std::string> {"cub_admin", "copylogdb", "-L", C ().copy_log (1), "-m", "sync", std::string (ha::DB) + "@hanode1"}
	:
	std::vector<std::string> {"cub_admin", "applylogdb", "-L", C ().copy_log (1), "--max-mem-size=500", std::string (ha::DB) + "@localhost"};
    std::string file;
    const pid_t tool = C ().node[1].spawn (command, file, "", 55);
    ASSERT_GT (tool, 0);
    EXPECT_TRUE (ha::until (20, [] { return C ().registered (1) == 3; }));
    observe_processes ("hand-" + group + "-procs", 1);
    kill (tool, SIGTERM);
    const int status = root::wait (tool);
    observe ("hand-" + group + "-exit", 1, read_file (file) + "rc=" + std::to_string (status) + "\n");
    EXPECT_TRUE (ha::until (20, [] { return C ().registered (1) == 2; }));
    observe_processes ("hand-" + group + "-after-term", 1);
    C ().node[1].run ({"cubrid", "heartbeat", group, "stop", ha::DB, "hanode1"}, "", 120);
    ASSERT_EQ (C ().node[1].run ({"cubrid", "heartbeat", group, "start", ha::DB, "hanode1"}, "", 120).status, 0);
    ASSERT_TRUE (ha::until (20, [] { return C ().registered (1) == 3; }));
    observe_processes ("hand-procs-restored", 1);
    one_more_row_reaches (0, 1, "after-hand");
  }
}

TEST (FoldHa, ReceiverStopsAndStarts)
{
  group_stops_and_starts ("copylogdb");
}

TEST (FoldHa, ApplierStopsAndStarts)
{
  group_stops_and_starts ("applylogdb");
}

// cubrid_ha.conf changed on the slave is the applier's at its restart, as the new applylogdb process read the files:
// SQL logging turned on there writes the next replicated row into the copy log's sql_log
TEST (FoldHa, ApplierRestartReadsConf)
{
  ASSERT_NO_FATAL_FAILURE (seeded ());
  const fs::path sql_log = fs::path (C ().copy_log (1)) / "sql_log";
  ASSERT_FALSE (fs::exists (sql_log));
  std::ofstream (C ().node[1].dir / "conf" / "cubrid_ha.conf", std::ios::app) << "ha_enable_sql_logging=yes\n";
  ASSERT_EQ (C ().node[1].run ({"cubrid", "heartbeat", "applylogdb", "stop", ha::DB, "hanode1"}, "", 120).status, 0);
  ASSERT_TRUE (ha::until (20, [] { return C ().registered (1) == 2; }));
  ASSERT_EQ (C ().node[1].run ({"cubrid", "heartbeat", "applylogdb", "start", ha::DB, "hanode1"}, "", 120).status, 0);
  ASSERT_TRUE (ha::until (20, [] { return C ().registered (1) == 3; }));
  ASSERT_NO_FATAL_FAILURE (one_more_row_reaches (0, 1, "conf-reread"));
  const auto logged = [&sql_log]
  {
    std::error_code ignored;
    for (const auto &entry : fs::directory_iterator (sql_log, ignored))
      {
	if (read_file (entry.path ()).find ("conf-reread") != std::string::npos)
	  {
	    return true;
	  }
      }
    return false;
  };
  EXPECT_TRUE (ha::until (20, logged)) << sql_log;
}

// cubrid_ha.conf changed on the slave is what applyinfo shows, as the new applyinfo process read the files: the
// replica part (asked by a tool whose own ha_mode is replica) shows the new ha_replica_delay
TEST (FoldHa, ApplyinfoReadsConf)
{
  ASSERT_NO_FATAL_FAILURE (seeded ());
  std::ofstream (C ().node[1].dir / "conf" / "cubrid_ha.conf", std::ios::app) << "ha_replica_delay=7s\n";
  const auto r = C ().node[1].run ({"cubrid", "applyinfo", "-L", C ().copy_log (1), "-a", ha::DB}, "", 120, fs::path (),
  {{"CUBRID_HA_MODE", "replica"}});
  EXPECT_TRUE (std::regex_search (r.output, std::regex ("Deliberate lag +: 7 second\\(s\\)"))) << r.output;
}

// The applier ends on its memory limit (ha_apply_max_mem_size, which counts the sessions of its workers too) with
// ER_HA_LA_EXCEED_MAX_MEM_SIZE, as the applylogdb process did, and cub_master starts it again: ER_HA_LA_STARTED after
// the limit's error in the applier's error log is the next applier. The item boots the cluster with a limit of 3 MB
// (FOLD_TEST_HA_HA_CONF), below what an applier holds once its first 10 seconds are over.
TEST (FoldHa, ApplierRestartsAfterMemoryLimit)
{
  const fs::path error_log = C ().node[1].dir / "log" / (std::string (ha::DB) + "@localhost_applylogdb_hadb_hanode1.err");
  std::string::size_type limit_at = std::string::npos;
  ASSERT_TRUE (ha::until (40, [&]
  {
    limit_at = read_file (error_log).find ("ERROR CODE = -1035");
    return limit_at != std::string::npos;
  })) << read_file (error_log);
  EXPECT_TRUE (ha::until (40, [&]
  {
    return read_file (error_log).find ("ERROR CODE = -1038", limit_at) != std::string::npos;
  })) << read_file (error_log).substr (limit_at);
}

// The receiver takes the parameters of the server alone at their defaults, as the copylogdb process did: under a
// server booted with log_file_sweep_clean=no (FOLD_TEST_HA_CONF of the item) the copy of the active log is still
// written through when it is made, not left sparse
TEST (FoldHa, ReceiverFormatsCopyLogAsCopylogdb)
{
  ASSERT_NO_FATAL_FAILURE (seeded ());
  struct stat st;
  const fs::path active = fs::path (C ().copy_log (1)) / (std::string (ha::DB) + "_lgat");
  ASSERT_EQ (stat (active.c_str (), &st), 0) << active;
  EXPECT_GE ((long long) st.st_blocks * 512, (long long) st.st_size / 2) << "allocated " << st.st_blocks * 512
      << " of " << st.st_size;
}

TEST (FoldHa, ReceiverStartedByHand)
{
  group_started_by_hand ("copylogdb");
}

TEST (FoldHa, ApplierStartedByHand)
{
  group_started_by_hand ("applylogdb");
}

// A log receiver attaches to a server in maintenance.
TEST (FoldHa, ReceiverAttachesToServerInMaintenance)
{
  ASSERT_NO_FATAL_FAILURE (seeded ());
  C ().node[1].run ({"cubrid", "changemode", "-m", "maintenance", std::string (ha::DB) + "@localhost"});
  observe ("maint-mode-n2", 1, C ().mode (1));
  ASSERT_EQ (C ().node[0].run ({"cubrid", "heartbeat", "copylogdb", "stop", ha::DB, "hanode2"}, "", 120).status, 0);
  EXPECT_TRUE (ha::until (20, [] { return C ().registered (0) == 2; }));
  ASSERT_EQ (C ().node[0].run ({"cubrid", "heartbeat", "copylogdb", "start", ha::DB, "hanode2"}, "", 120).status, 0);
  EXPECT_TRUE (ha::until (20, [] { return C ().registered (0) == 3; }));
  observe_processes ("maint-procs-n1", 0);
  const auto state = [] { return joined (matching_lines (applyinfo (0, {}), ".*(HA server state|rc=).*")); };
  EXPECT_TRUE (ha::until (20, [&state] { return state ().find ("maintenance") != std::string::npos; }));
  observe ("maint-applyinfo-n1", 0, state ());
  C ().node[1].run ({"cubrid", "changemode", "-m", "standby", std::string (ha::DB) + "@localhost"});
  EXPECT_TRUE (ha::until (20, [] { return C ().mode (1).find ("is standby") != std::string::npos; }));
  observe ("maint-back-n2", 1, C ().mode (1));
}

// The slave's server dies: cub_master starts it and its groups again, and replication goes on.
TEST (FoldHa, SlaveServerDiesAndComesBack)
{
  ASSERT_NO_FATAL_FAILURE (seeded ());
  const pid_t server = C ().node[1].server_pid ();
  ASSERT_GT (server, 0);
  kill (server, SIGKILL);
  EXPECT_TRUE (ha::until (50, [server]
  {
    const pid_t now = C ().node[1].server_pid ();
    if (now <= 0 || now == server)
      {
	return false;
      }
    const auto procs = C ().processes (1);
    int reg = 0;
    bool standby = false;
    for (const auto &line : procs)
      {
	if (line.find ("state registered") != std::string::npos)
	  {
	    reg++;
	  }
	if (line.find ("registered_and_standby") != std::string::npos)
	  {
	    standby = true;
	  }
      }
    return reg == 3 && standby;
  }));
  observe_processes ("crash-procs-n2", 1);
  one_more_row_reaches (0, 1, "after-crash");
}

// The master node dies: the slave becomes active and takes a row; the old master comes back as a slave and
// catches up.
TEST (FoldHa, MasterNodeDiesAndComesBackAsSlave)
{
  ASSERT_NO_FATAL_FAILURE (seeded ());
  C ().node[0].kill_all ();
  EXPECT_TRUE (ha::until (50, [] { return C ().mode (1).find ("is active") != std::string::npos; }));
  observe ("failover-mode-n2", 1, C ().mode (1));
  const auto added = C ().sql (1, "insert into t values (2999, 'after-failover')");
  rows++;
  observe ("failover-insert-n2", 1, joined (matching_lines (added.output,
	   ".*(affected|ERROR).*")) + "rc=" + std::to_string (added.status) + "\n");
  ASSERT_EQ (C ().node[0].run ({"cubrid", "heartbeat", "start"}, "", 120).status, 0);
  EXPECT_TRUE (ha::until (50, [] { return C ().mode (0).find ("is standby") != std::string::npos; }));
  observe ("failback-mode-n1", 0, C ().mode (0));
  EXPECT_TRUE (ha::until (40, [] { return C ().count (0, "t") == rows; })) << C ().count (0, "t") << " of " << rows;
  EXPECT_TRUE (ha::until (30, [] { return C ().registered (0) == 3; }));
  EXPECT_TRUE (ha::until (30, [] { return joined (C ().processes (0)).find ("registered_and_standby") != std::string::npos; }));
  observe_processes ("failback-procs-n1", 0);
}

// With a DBA password set, a connection from an HA node's address is taken as one from this host: a utility
// that runs as DBA without the password, the mark "DBA on the word of my OS user" and the log copier's client type
// are accepted from node 2's address and refused from an address that is no node's.
TEST (FoldHa, NodeAddressIsTrustedLikeOwnHost)
{
  ASSERT_NO_FATAL_FAILURE (seeded ());
  const std::string db = std::string (ha::DB) + "@" + ha::cluster::name_of (0), stranger = "10.89.0.13";
  ASSERT_TRUE (C ().in (1, "/usr/sbin/ip addr add " + stranger + "/24 dev fha1"));
  ASSERT_EQ (C ().sql (0, "ALTER USER dba PASSWORD 'r682pw'").status, 0);
  const auto lockdb = C ().node[1].run ({"cubrid", "lockdb", db});
  EXPECT_EQ (lockdb.status, 0) << lockdb.output;
  EXPECT_NE (lockdb.output.find ("Lock Table Dump"), std::string::npos) << lockdb.output;
  const auto statdump = C ().node[1].run ({"cubrid", "statdump", db});
  EXPECT_EQ (statdump.status, 0) << statdump.output;
  const auto without = C ().node[1].run ({"csql", "-u", "dba", "-c", "SELECT COUNT(*) FROM t", db});
  EXPECT_NE (without.status, 0);
  EXPECT_NE (without.output.find ("Invalid username or password"), std::string::npos) << without.output;
  const auto with = C ().node[1].run ({"csql", "-u", "dba", "-p", "r682pw", "-c", "SELECT COUNT(*) FROM t", db});
  EXPECT_EQ (with.status, 0) << with.output;

  const auto raw = [] (const std::string &from, const raw_client::raw_request &r)
  {
    return raw_client::from_namespace (C ().holder[1], ha::DB, C ().node[0].port, ha::cluster::address_of (0), from, r);
  };
  const std::string node = ha::cluster::address_of (1);
  EXPECT_EQ (raw (node, raw_client::request ("connect", 7, "dba", "", 2)), "REPLY session fast");
  EXPECT_EQ (raw (stranger, raw_client::request ("connect", 7, "dba", "", 2)), "REPLY error -1385 fast");
  EXPECT_EQ (raw (node, raw_client::request ("connect", 9)), "REPLY session fast");
  EXPECT_EQ (raw (stranger, raw_client::request ("connect", 9)), "FRAME op 11 value 8 fast");
  EXPECT_EQ (raw (stranger, raw_client::request ("connect", 7, "dba", "r682pw", 0)), "REPLY session fast");

  EXPECT_EQ (C ().node[0].run ({"csql", "-u", "dba", "-p", "r682pw", std::string (ha::DB) + "@localhost", "-c", "ALTER USER dba PASSWORD ''"}).status,
	     0);
  EXPECT_TRUE (ha::until (20, [] { return C ().count (1, "t") == rows; }));	// the slave takes the password change
}

int
main (int argc, char **argv)
{
  // FOLD_TEST_HA_HA_CONF: lines of cubrid_ha.conf of an item, separated by commas (the workers of the applier, its
  // memory limit); FOLD_TEST_HA_CONF: a line of cubrid.conf
  std::string ha_conf = env_or ("FOLD_TEST_HA_HA_CONF", "");
  std::replace (ha_conf.begin (), ha_conf.end (), ',', '\n');
  const std::string conf = env_or ("FOLD_TEST_HA_CONF", "");
  return fold_test::run_all (argc, argv, new ha::environment (ha_conf.empty () ? ha_conf : ha_conf + "\n",
			     conf.empty () ? conf : conf + "\n"));
}
