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

// The command tools that look a running server up (lockdb, tranlist, killtran, plandump, paramdump,
// statdump, acldb, spacedb, memmon, changemode, rkcheck): each is a thin program whose work a
// session inside the server does. A case is one run of a tool; what it prints and how it exits
// are compared with golden/util_lookup/ (fold_test_golden.hpp).

#include "fold_test_golden.hpp"

using namespace fold_test;

namespace
{
  const char *SUITE = "util_lookup";

  root &R ()
  {
    return server_environment::instance ();
  }

  root::split_result tool (const std::string &name, std::vector<std::string> args, const std::string &input = "",
			   bool sorted = false, int seconds = 60)
  {
    return golden::tool (R (), SUITE, name, args, input, sorted, seconds);
  }

  std::string out_file (const std::string &name)
  {
    return (R ().dir / "tmp" / name).string ();
  }

  template <typename P> bool wait_for (P predicate, double seconds)
  {
    const auto deadline = std::chrono::steady_clock::now () + std::chrono::duration<double> (seconds);
    while (std::chrono::steady_clock::now () < deadline)
      {
	if (predicate ())
	  {
	    return true;
	  }
	usleep (200 * 1000);
      }
    return predicate ();
  }

  std::string transactions ()
  {
    return R ().run ({"cubrid", "tranlist", "-s", R ().db}).output;
  }

  int csql_transactions ()
  {
    int count = 0;
    for (const auto &line : lines (transactions ()))
      {
	count += line.find ("(ACTIVE)") != std::string::npos;	// a csql shows as a driver session
      }
    return count;
  }

  // A csql that holds a row lock until it goes out of scope.
  class holder
  {
    public:
      explicit holder (const std::vector<std::string> &options = {})
	: m_before (csql_transactions ()), m_terminal (R (), command (options))
      {
	std::string seen;
	EXPECT_TRUE (m_terminal.read_until ("csql>", 10, seen)) << seen;
	m_terminal.type (";autocommit off\n");
	m_terminal.type ("INSERT INTO u0t VALUES (1);\n");
	EXPECT_TRUE (m_terminal.read_until ("1 row affected", 10, seen)) << seen;
	EXPECT_TRUE (wait_for ([this] { return csql_transactions () > m_before; }, 10)) << transactions ();
      }

    private:
      int m_before;
      terminal m_terminal;

      static std::vector<std::string> command (const std::vector<std::string> &options)
      {
	std::vector<std::string> args = {"csql", "-u", "dba", "--no-pager"};
	args.insert (args.end (), options.begin (), options.end ());
	args.push_back (R ().db);
	return args;
      }
  };

  // The index of the first transaction tranlist shows.
  std::string first_transaction ()
  {
    const std::regex row (" *([0-9]+)(\\(.*)?( .*)?");
    for (const auto &line : lines (transactions ()))
      {
	std::smatch m;
	if (std::regex_match (line, m, row))
	  {
	    return m[1];
	  }
      }
    ADD_FAILURE () << "no transaction: " << transactions ();
    return "0";
  }
}

class FoldUtilLookup : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "CREATE TABLE u0t (a INT)"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

TEST_F (FoldUtilLookup, Lockdb)
{
  holder h;
  tool ("lock1", {"cubrid", "lockdb", R ().db}, "", true);
  tool ("lock2", {"cubrid", "lockdb", "--contention", R ().db}, "", true);
  tool ("lock3", {"cubrid", "lockdb", "-o", out_file ("lock3.file"), R ().db}, "", true);
  golden::written_file (R (), SUITE, "lock3", out_file ("lock3.file"), true);
}

TEST_F (FoldUtilLookup, Tranlist)
{
  holder h;
  tool ("tran1", {"cubrid", "tranlist", R ().db});
  tool ("tran2", {"cubrid", "tranlist", "-s", R ().db});
  tool ("tran3", {"cubrid", "tranlist", "--sort-key=4", "--reverse", R ().db});
  tool ("tran4", {"cubrid", "tranlist", "--sort-key=99", R ().db});
  tool ("tran5", {"cubrid", "tranlist", "-f", R ().db});
}

TEST_F (FoldUtilLookup, KilltranOptions)
{
  holder h;
  tool ("kill1", {"cubrid", "killtran", R ().db});
  tool ("kill2", {"cubrid", "killtran", "--query-exec-info", R ().db});
  tool ("kill3", {"cubrid", "killtran", "--kill-transaction-index=9999", "--force", R ().db});
  tool ("kill4", {"cubrid", "killtran", "--kill-transaction-index=abc", "--force", R ().db});
  tool ("kill5", {"cubrid", "killtran", "--kill-user-name=nobody_u0", R ().db});
  tool ("kill9", {"cubrid", "killtran", "--kill-transaction-index=1", "--kill-user-name=x", R ().db});
  tool ("kill10", {"cubrid", "killtran", "--dba-password=x", R ().db});
}

// killtran asks before it kills: "n" leaves the transaction, "y" ends it.
TEST_F (FoldUtilLookup, KilltranAsksBeforeKilling)
{
  holder h;
  const std::string index = first_transaction ();
  tool ("kill6", {"cubrid", "killtran", "--kill-transaction-index=" + index, R ().db}, "n\n");
  tool ("kill6-after", {"cubrid", "tranlist", "-s", R ().db});
  tool ("kill7", {"cubrid", "killtran", "--kill-transaction-index=" + index, R ().db}, "y\n");
  tool ("kill7-after", {"cubrid", "tranlist", "-s", R ().db});
}

TEST_F (FoldUtilLookup, KilltranForce)
{
  holder h;
  tool ("kill8", {"cubrid", "killtran", "--kill-transaction-index=" + first_transaction (), "--force", R ().db});
  tool ("kill8-after", {"cubrid", "tranlist", "-s", R ().db});
}

TEST_F (FoldUtilLookup, Plandump)
{
  // the plans of whatever ran before are dropped, so the dump holds the one statement below
  ASSERT_EQ (R ().run ({"cubrid", "plandump", "-d", R ().db}).status, 0);
  ASSERT_EQ (R ().csql ({"-c", "SELECT COUNT(*) FROM u0t WHERE a > 0"}, "").status, 0);
  tool ("plan1", {"cubrid", "plandump", R ().db});
  tool ("plan3", {"cubrid", "plandump", "-o", out_file ("plan3.file"), R ().db});
  golden::written_file (R (), SUITE, "plan3", out_file ("plan3.file"));
  tool ("plan2", {"cubrid", "plandump", "-d", R ().db});
}

TEST_F (FoldUtilLookup, Paramdump)
{
  tool ("param1", {"cubrid", "paramdump", R ().db});
  tool ("param2", {"cubrid", "paramdump", "-b", R ().db});
  tool ("param3", {"cubrid", "paramdump", "-o", out_file ("param3.file"), R ().db});
  golden::written_file (R (), SUITE, "param3", out_file ("param3.file"));
}

TEST_F (FoldUtilLookup, Statdump)
{
  tool ("stat1", {"cubrid", "statdump", R ().db});
  tool ("stat2", {"cubrid", "statdump", "-s", "lock", R ().db});
  tool ("stat3", {"cubrid", "statdump", "-o", out_file ("stat3.file"), R ().db});
  golden::written_file (R (), SUITE, "stat3", out_file ("stat3.file"));
}

// SIGINT ends an interval statdump: it printed a timestamp a second until then and exits with 0.
TEST_F (FoldUtilLookup, StatdumpIntervalEndsOnInterrupt)
{
  std::string out;
  const pid_t dump = R ().spawn ({"cub_admin", "statdump", "-i", "1", "-s", "Num_data_page_fix", R ().db}, out, "", 60,
				 fs::path (), {}, true);
  ASSERT_GT (dump, 0);
  EXPECT_TRUE (wait_for ([&out] { return matching_lines (read_file (out), ".(Mon|Tue|Wed|Thu|Fri|Sat|Sun) .*").size () >= 3; },
			 10));
  kill (dump, SIGINT);
  EXPECT_EQ (root::wait (dump), 0);
  golden::compare (SUITE, "stat4.err", golden::normalize (R (), read_file (out + ".err")));
}

TEST_F (FoldUtilLookup, Acldb)
{
  tool ("acl1", {"cub_admin", "acldb", R ().db});
  tool ("acl2", {"cub_admin", "acldb", "-r", R ().db});
}

TEST_F (FoldUtilLookup, Spacedb)
{
  tool ("space1", {"cubrid", "spacedb", R ().db});
  tool ("space2", {"cubrid", "spacedb", "-s", "-p", R ().db});
  tool ("space3", {"cubrid", "spacedb", "--size-unit=page", R ().db});
  tool ("space4", {"cubrid", "spacedb", "-o", out_file ("space4.file"), R ().db});
  golden::written_file (R (), SUITE, "space4", out_file ("space4.file"));
  tool ("space5", {"cubrid", "spacedb", "--size-unit=x", R ().db});
}

// memmon lists the source files that allocated; which they are differs with the build, so only
// the head of the report is compared.
TEST_F (FoldUtilLookup, Memmon)
{
  const auto ran = R ().run_split ({"cubrid", "memmon", R ().db});
  EXPECT_EQ (ran.status, 0) << ran.err;
  const auto all = lines (ran.out);
  EXPECT_GT (all.size (), 20u);
  std::string head;
  for (size_t i = 0; i < all.size () && i < 8; i++)
    {
      if (all[i].find (" Bytes(") == std::string::npos)
	{
	  head += all[i] + "\n";
	}
    }
  golden::compare (SUITE, "mem1.out", golden::normalize (R (), head));
  golden::compare (SUITE, "mem1.err", golden::normalize (R (), ran.err));
  tool ("mem2", {"cubrid", "memmon", "-o", out_file ("mem2.file"), R ().db});
  EXPECT_GT (lines (read_file (out_file ("mem2.file"))).size (), 20u);
}

TEST_F (FoldUtilLookup, Changemode)
{
  tool ("chg1", {"cubrid", "changemode", R ().db});
  tool ("chg2", {"cubrid", "changemode", "-m", "badmode", R ().db});
}

TEST_F (FoldUtilLookup, Rkcheck)
{
  tool ("rk1", {"cub_admin", "rkcheck", R ().db});
  tool ("rk2", {"cub_admin", "rkcheck", "-r", R ().db});
}

TEST_F (FoldUtilLookup, DatabaseNameErrors)
{
  char host[256] = "";
  gethostname (host, sizeof (host) - 1);
  tool ("err1", {"cubrid", "lockdb", "nodb_u0"});
  tool ("err2", {"cubrid", "lockdb"});
  tool ("err3", {"cubrid", "lockdb", R ().db + "@localhost"}, "", true);
  tool ("err4", {"cubrid", "lockdb", R ().db + "@" + host}, "", true);
}

// A running tool maps the server-side library of a thin program, not the client library; a second
// admin tool runs beside it; killed, its transaction goes away.
TEST_F (FoldUtilLookup, RunningToolAndItsDeath)
{
  std::string out;
  const pid_t dump = R ().spawn ({"cub_admin", "statdump", "-i", "1", R ().db}, out);
  ASSERT_GT (dump, 0);
  ASSERT_TRUE (wait_for ([&out] { return !read_file (out).empty (); }, 10));
  const std::string maps = read_file ("/proc/" + std::to_string (dump) + "/maps");
  if (env_or ("FOLD_TEST_GOLDEN_BASELINE", "").empty ())	// on a main line install the tool is the client library's
    {
      EXPECT_EQ (maps.find ("libcubridcs"), std::string::npos);
      EXPECT_NE (maps.find ("libcubridsa"), std::string::npos);
    }
  tool ("admin2", {"cubrid", "lockdb", "-o", "/dev/null", R ().db});
  const std::string before = transactions ();
  kill (dump, SIGKILL);
  root::wait (dump);
  EXPECT_TRUE (wait_for ([&before] { return lines (transactions ()).size () < lines (before).size (); }, 10))
      << transactions ();
  tool ("die-after", {"cubrid", "tranlist", "-s", R ().db});
}

// Every normal connection taken (max_clients=10, no DBA reserve): an admin tool still connects, a csql does not.
TEST_F (FoldUtilLookup, AdminToolConnectsWhenServerIsFull)
{
  std::vector<std::unique_ptr<terminal>> sessions;
  for (int i = 0; i < 10; i++)
    {
      sessions.emplace_back (new terminal (R (), {"csql", "-u", "dba", "--no-pager", R ().db}));
    }
  for (auto &session : sessions)
    {
      std::string seen;
      session->read_until ("csql>", 10, seen);
    }
  tool ("full-csql", {"csql", "-u", "dba", "-c", "SELECT 1", R ().db});
  tool ("full-lock", {"cubrid", "lockdb", "-o", "/dev/null", R ().db});
  tool ("full-tran", {"cubrid", "tranlist", "-s", R ().db});
}

// DBA has a password: the tools that ran without one still do, a given one is checked, killtran
// needs it to kill.
TEST_F (FoldUtilLookup, DbaPassword)
{
  ASSERT_EQ (R ().csql ({"-c", "ALTER USER dba PASSWORD 'u0pw'"}, "").status, 0);
  tool ("pw-lock1", {"cubrid", "lockdb", "-o", "/dev/null", R ().db});
  tool ("pw-lock2", {"cubrid", "lockdb", "-o", "/dev/null", "--dba-password=u0pw", R ().db});
  tool ("pw-lock3", {"cubrid", "lockdb", "-o", "/dev/null", "--dba-password=wrong", R ().db});
  tool ("pw-tran3", {"cubrid", "tranlist", "-s", "--dba-password=wrong", R ().db});
  tool ("pw-kill1", {"cubrid", "killtran", R ().db});
  tool ("pw-kill2", {"cubrid", "killtran", "--kill-transaction-index=9999", "--force", R ().db});
  tool ("pw-kill3", {"cubrid", "killtran", "--kill-transaction-index=9999", "--force", "--dba-password=u0pw", R ().db});
  tool ("pw-kill4", {"cubrid", "killtran", "--kill-transaction-index=9999", "--force", "--dba-password=wrong", R ().db});
  tool ("pw-rk", {"cub_admin", "rkcheck", R ().db});
  EXPECT_EQ (R ().csql ({"-p", "u0pw", "-c", "ALTER USER dba PASSWORD ''"}, "").status, 0);
}

// The server stopped: a tool that needs it says so; a tool run in standalone mode works on the files.
TEST_F (FoldUtilLookup, ServerDown)
{
  R ().stop_server ();
  tool ("down1", {"cubrid", "lockdb", R ().db});
  tool ("down2", {"cubrid", "tranlist", R ().db});
  tool ("sa1", {"cubrid", "spacedb", "-S", R ().db});
  tool ("sa2", {"cubrid", "paramdump", "-S", R ().db});
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
}

int
main (int argc, char **argv)
{
  // no DBA reserve (test_fold_dba_reserve.cpp has it): a full server refuses the DBA's csql, as develop does
  return fold_test::run_all (argc, argv, new server_environment ("futil", "max_clients=10\nreserved_dba_clients=0\n"
							       "enable_memory_monitoring=yes\nparallelism=24\n"
							       "max_parallel_workers=100\nthread_worker_timeout_seconds=4\n"));
}
