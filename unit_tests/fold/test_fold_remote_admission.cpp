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

// What the server does with db@host connections by where they come from and whether they carry the
// password: the command tools and csql from another host and from this host's own address, without
// and with a DBA password; a tool's Ctrl-C from another host. The two hosts are two network
// namespaces (fold_test_remote.hpp, two_hosts): the test root's server and its own tools run in one,
// the other host's tools in the other, so the server sees a peer address that is not its host's. Each run's output and exit status are compared with golden/remote_admission/.

#include "fold_test_golden.hpp"
#include "fold_test_raw.hpp"

using namespace fold_test;

namespace
{
  const char *SUITE = "remote_admission";

  root &R ()
  {
    return server_environment::instance ();
  }

  // The test root as a program of the other host uses it: the same files, the other namespace.
  root &other_host ()
  {
    static root far = R ();
    far.wrap = remote::far_prefix ();
    return far;
  }

  std::string far_db ()
  {
    return R ().db + "@" + remote::NEAR_ADDRESS;
  }

  std::string lan_db ()
  {
    return R ().db + "@" + remote::NEAR_ADDRESS;	// from the server's host: its own address
  }

  std::vector<std::string> plus (std::vector<std::string> head, const std::vector<std::string> &tail)
  {
    head.insert (head.end (), tail.begin (), tail.end ());
    return head;
  }

  void far (const std::string &name, const std::vector<std::string> &args)
  {
    golden::tool (other_host (), SUITE, name, args, "", false, 40);
  }

  void here (const std::string &name, const std::vector<std::string> &args)
  {
    golden::tool (R (), SUITE, name, args, "", false, 40);
  }

  void sql (const std::string &statements, const std::string &password = "")
  {
    std::vector<std::string> options = {"-c", statements};
    if (!password.empty ())
      {
	options.insert (options.begin (), {"-p", password});
      }
    const auto r = R ().csql (options, "");
    ASSERT_EQ (r.status, 0) << r.output;
  }

  // The cases with the DBA password as it is now; `password` is what a caller who knows it passes.
  void phase (const std::string &t, const std::string &password)
  {
    const std::vector<std::string> pw = password.empty () ? std::vector<std::string> {} :
					std::vector<std::string> {"-p", password};
    const std::vector<std::string> kpw = password.empty () ? std::vector<std::string> {}
					 :
					 std::vector<std::string> {"--dba-password=" + password};
    const std::string db = far_db (), lan = lan_db ();
    const std::string object_file = (R ().dir / "tmp" / "l.obj").string ();
    std::ofstream (object_file) << "%class r682l (a)\n1\n2\n";
    const std::vector<std::string> csql = {"csql", "-u", "dba"};
    far (t + "-far-csql", plus (plus (csql, pw), {"-c", "SELECT a FROM r682t", db}));
    far (t + "-far-csql-nopw", plus (csql, {"-c", "SELECT a FROM r682t", db}));
    far (t + "-far-csql-badpw", plus (csql, {"-p", "wrong", "-c", "SELECT a FROM r682t", db}));
    far (t + "-far-csql-sysadm", plus (plus (csql, pw), {"--sysadm", "-c", "SELECT a FROM r682t", db}));
    far (t + "-far-csql-ro", plus (plus (csql, pw), {"--read-only", "-c", "INSERT INTO r682t VALUES (1)", db}));
    far (t + "-far-lockdb", {"cubrid", "lockdb", db});
    far (t + "-far-tranlist", {"cubrid", "tranlist", "-s", db});
    far (t + "-far-killtran", plus (plus ({"cubrid", "killtran"}, kpw), {"--kill-transaction-index=9999", "--force", db}));
    far (t + "-far-killtran-badpw", {"cubrid", "killtran", "--dba-password=wrong", "--kill-transaction-index=9999", "--force", db});
    far (t + "-far-statdump", {"cubrid", "statdump", db});
    far (t + "-far-plandump", {"cubrid", "plandump", db});
    far (t + "-far-paramdump", {"cubrid", "paramdump", db});
    far (t + "-far-acldb", {"cubrid", "acldb", db});
    far (t + "-far-spacedb", {"cubrid", "spacedb", db});
    far (t + "-far-changemode", {"cubrid", "changemode", db});
    far (t + "-far-rkcheck", {"cubrid", "rkcheck", db});
    far (t + "-far-checkdb", {"cubrid", "checkdb", "-C", db});
    far (t + "-far-vacuumdb", {"cubrid", "vacuumdb", "-C", "--dump", db});
    far (t + "-far-tranlist-f", {"cubrid", "tranlist", "-f", db});
    far (t + "-far-compactdb", plus (plus ({"cubrid", "compactdb", "-C"}, kpw), {db}));
    far (t + "-far-loaddb", plus (plus ({"cubrid", "loaddb", "-C", "-u", "dba"}, pw), {"-d", object_file, db}));
    far (t + "-far-loaddb-check", plus (plus (csql, pw), {"-c", "SELECT COUNT(*) FROM r682l", db}));
    far (t + "-far-unloaddb", plus (plus ({"cubrid", "unloaddb", "-C", "-u", "dba"}, pw), {"--output-prefix=ul" + t, db}));
    std::vector<std::string> unloaded;
    for (const auto &entry : fs::directory_iterator (R ().dir / "tmp" / "cwd"))
      {
	const std::string name = entry.path ().filename ().string ();
	if (name.rfind ("ul" + t, 0) == 0)
	  {
	    unloaded.push_back (name);
	  }
      }
    std::sort (unloaded.begin (), unloaded.end ());
    std::string names;
    for (const auto &n : unloaded)
      {
	names += n + " ";
      }
    golden::compare (SUITE, t + "-far-unloaddb.files", names + "\n");
    here (t + "-lan-lockdb", {"cubrid", "lockdb", lan});
    here (t + "-lan-csql-nopw", plus (csql, {"-c", "SELECT a FROM r682t", lan}));
    here (t + "-lan-csql-sysadm-nopw", plus (csql, {"--sysadm", "-c", "SELECT a FROM r682t", lan}));
    here (t + "-lan-statdump", {"cubrid", "statdump", lan});
  }

  // The command from the namespace, SIGINT after `seconds`: how it ended, and that it ended soon.
  void far_interrupted (const std::string &name, int seconds, const std::vector<std::string> &args)
  {
    std::string file;
    const auto from = std::chrono::steady_clock::now ();
    const pid_t tool = other_host ().spawn (args, file, "", 50, R ().dir / "tmp" / "cwd", {}, true);
    ASSERT_GT (tool, 0);
    sleep ((unsigned) seconds);
    kill (tool, SIGINT);
    const int status = root::wait (tool);
    EXPECT_LT (std::chrono::duration<double> (std::chrono::steady_clock::now () - from).count (), 15.0) << name;
    golden::compare (SUITE, name + ".out", golden::normalize (R (), read_file (file)));
    golden::compare (SUITE, name + ".err", golden::normalize (R (), read_file (file + ".err")));
    golden::compare (SUITE, name + ".rc", std::to_string (status) + "\n");
  }
}

class FoldRemoteAdmission : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      fs::create_directories (R ().dir / "tmp" / "cwd");
      sql ("CREATE TABLE r682t (a INT); INSERT INTO r682t VALUES (682); CREATE TABLE r682l (a INT)");
    }
};

TEST_F (FoldRemoteAdmission, WithoutDbaPassword)
{
  phase ("nopw", "");
  here ("alive-after", {"csql", "-u", "dba", "-c", "SELECT a FROM r682t", R ().db});
}

TEST_F (FoldRemoteAdmission, WithDbaPassword)
{
  sql ("ALTER USER dba PASSWORD 'r682pw'");
  phase ("pw", "r682pw");
  here ("alive-at-end", {"csql", "-u", "dba", "-p", "r682pw", "-c", "SELECT a FROM r682t", R ().db});
  sql ("ALTER USER dba PASSWORD ''", "r682pw");
}

// A tool's Ctrl-C from another host ends it soon.
TEST_F (FoldRemoteAdmission, InterruptFromAnotherHost)
{
  far_interrupted ("int-far-csql", 3, {"csql", "-u", "dba", "-c", "SELECT SLEEP(30)", far_db ()});
  far_interrupted ("int-far-statdump", 3, {"cubrid", "statdump", "-i", "1", far_db ()});
  here ("alive-after-interrupt", {"cubrid", "tranlist", "-s", R ().db});
}

// loaddb and unloaddb of a user outside the DBA group, by the local socket.
TEST_F (FoldRemoteAdmission, LoadAndUnloadOfPublicUser)
{
  std::ofstream (R ().dir / "tmp" / "l.obj") << "%class r682l (a)\n1\n2\n";
  here ("loc-unloaddb-public", {"cubrid", "unloaddb", "-C", "-u", "public", "--output-prefix=ulpub", R ().db});
  golden::directory (R (), SUITE, "loc-unloaddb-public", R ().dir / "tmp" / "cwd");
  here ("loc-loaddb-public", {"cubrid", "loaddb", "-C", "-u", "public", "-d", (R ().dir / "tmp" / "l.obj").string (), R ().db});
}

namespace
{
  using raw_client::request;
  using raw_client::raw_request;

  std::string raw (bool from_another_host, const raw_request &r)
  {
    return raw_client::from_namespace (from_another_host ? remote::far_holder : remote::near_holder, R ().db, R ().port,
				       remote::NEAR_ADDRESS, "", r);
  }

  void expect_raw (const std::string &name, bool from_another_host, const raw_request &r)
  {
    golden::compare (SUITE, name + ".raw", raw (from_another_host, r) + "\n");
  }
}

// The first frame of a connection cub_master hands over, from another host: nothing, a broker's op, a cancel that
// names no session; a connection of the log copier's client type; utility requests on a session of a user outside
// the DBA group and of DBA; a request whose files the server would open.
TEST_F (FoldRemoteAdmission, FirstFrameFromAnotherHost)
{
  expect_raw ("raw-far-silent", true, request ("silent"));
  expect_raw ("raw-far-hello", true, request ("hello"));
  expect_raw ("raw-far-badcancel", true, request ("badcancel"));
  expect_raw ("raw-far-nosidcancel", true, request ("nosidcancel"));
  expect_raw ("raw-far-copier", true, request ("connect", 9));
  expect_raw ("raw-lan-copier", false, request ("connect", 9));
  expect_raw ("raw-far-util-public", true, request ("utility", 7, "public"));
  expect_raw ("raw-far-util-dba", true, request ("utility", 7, "dba"));
  // develop's tools log in as DBA: what the server would do for them, with the key file, the file tracker, the plan
  // cache, the ACL and the transaction table of the server's host, is the DBA group's
  expect_raw ("raw-far-util-public-tde-show", true, request ("utility", 7, "public", "", 0, "tde", {1, 0, 1}, R ().db));
  expect_raw ("raw-far-util-public-tde-delete", true, request ("utility", 7, "public", "", 0, "tde", {3, 1, 0}, R ().db));
  expect_raw ("raw-far-util-public-cleanfiledb", true, request ("utility", 7, "public", "", 0, "cleanfiledb", {1},
	      R ().db));
  expect_raw ("raw-far-util-public-plandump", true, request ("utility", 7, "public", "", 0, "plandump", {0, 1}));
  expect_raw ("raw-far-util-public-acldb", true, request ("utility", 7, "public", "", 0, "acldb", {1}));
  expect_raw ("raw-far-util-public-tranlist", true, request ("utility", 7, "public", "", 0, "tranlist"));
  expect_raw ("raw-far-util-unloaddb", true, request ("utility", 7, "dba", "", 0, "unloaddb"));
  expect_raw ("raw-far-util-loaddb", true, request ("utility", 7, "dba", "", 0, "loaddb"));
  here ("alive-after-raw", {"csql", "-u", "dba", "-c", "SELECT a FROM r682t", R ().db});
}

// The mark "DBA on the word of my OS user" with a DBA password set is taken from the server's own address only.
TEST_F (FoldRemoteAdmission, WordOfOsUserIsTakenFromOwnAddressOnly)
{
  sql ("ALTER USER dba PASSWORD 'r682pw'");
  expect_raw ("raw-pw-far-trust", true, request ("connect", 7, "dba", "", 2));
  expect_raw ("raw-pw-lan-trust", false, request ("connect", 7, "dba", "", 2));
  expect_raw ("raw-pw-far-password", true, request ("connect", 7, "dba", "r682pw", 0));
  expect_raw ("raw-pw-far-user", true, request ("connect", 7, "public", "", 0));
  sql ("ALTER USER dba PASSWORD ''", "r682pw");
}

int
main (int argc, char **argv)
{
  if (!remote::two_hosts ())
    {
      fprintf (stderr, "the two network namespaces could not be made\n");
      return 1;
    }
  server_environment::instance ().wrap = remote::near_prefix ();
  return fold_test::run_all (argc, argv, new server_environment ("fradm"));
}
