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

// The command tools whose work the server does (checkdb, vacuumdb, cleanfiledb, addvoldb, tde,
// flashback, checksumdb, backupdb): each is a thin program that asks a session inside the server.
// A case is one run of a tool; what it prints, how it exits and the files it leaves are compared
// with golden/util_work/ (fold_test_golden.hpp). Every ctest item runs one test on a database of
// its own, so a case sees the volumes and keys of its own test only.

#include "fold_test_golden.hpp"

#include <sys/stat.h>
#include <thread>

using namespace fold_test;

namespace
{
  const char *SUITE = "util_work";
  const char *STATE_SUITE = "util_work_after";	// cases on a database other tools have worked on

  root &R ()
  {
    return server_environment::instance ();
  }

  const std::string &DB ()
  {
    return R ().db;
  }

  std::string out (const std::string &name)
  {
    return (R ().dir / "tmp" / name).string ();
  }

  root::split_result tool (const std::string &name, std::vector<std::string> args, const std::string &input = "")
  {
    return golden::tool (R (), SUITE, name, args, input, false, 55);
  }

  void files (const std::string &name, const fs::path &dir)
  {
    golden::directory (R (), SUITE, name, dir);
  }

  void volumes (const std::string &name)
  {
    files (name, R ().dir / "databases" / DB ());
  }

  void written (const std::string &name, const std::string &file)
  {
    golden::compare (SUITE, name + ".file", fs::exists (file) ? golden::normalize (R (), read_file (file)) : "(none)\n");
  }

  // The tool's own error log: is it there, is it empty.
  void error_log (const std::string &name, const std::string &tool_name)
  {
    const fs::path file = R ().dir / "log" / (DB () + "_" + tool_name + ".err");
    golden::compare (SUITE, name + ".errlog",
		     !fs::exists (file) ? "none\n" : fs::file_size (file) > 0 ? "nonempty\n" : "empty\n");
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

  void compare_run (const std::string &name, const std::string &out_file, int status)
  {
    golden::compare (SUITE, name + ".out", golden::normalize (R (), read_file (out_file)));
    golden::compare (SUITE, name + ".err", golden::normalize (R (), read_file (out_file + ".err")));
    golden::compare (SUITE, name + ".rc", std::to_string (status) + "\n");
  }

  // The tool at its prompt with nothing typed for `seconds`, then the end of its input.
  void left_at_prompt (const std::string &name, const std::vector<std::string> &args, int seconds)
  {
    std::string file;
    int fd = -1;
    const pid_t pid = R ().spawn_piped (args, file, fd);
    ASSERT_GT (pid, 0);
    sleep ((unsigned) seconds);
    close (fd);
    compare_run (name, file, root::wait (pid));
  }

  // The tool on a terminal, `keys` typed once its pager waits for a key (it prints its question first). With
  // `input_ends` the terminal's input then ends once the prompt reads a line, where a pager would take it for a key.
  void on_terminal (const char *suite, const std::string &name, const std::vector<std::string> &args,
		    const std::string &keys, bool input_ends = false)
  {
    terminal t (R (), args);
    std::string shown, prompted, all;
    EXPECT_TRUE (t.read_until ("to continue", 20, shown));	// the pager's question: the keys answer it
    EXPECT_TRUE (wait_for ([&t] { return t.reads_keys (); }, 20));
    t.type (keys);
    if (input_ends)
      {
	EXPECT_TRUE (t.read_until ("Enter transaction id", 20, prompted));
	t.end_input ();
      }
    const int status = t.finish (15, all);
    all = shown + prompted + all;
    std::string text;
    for (char ch : all)
      {
	if (ch != '\r')
	  {
	    text += ch;
	  }
      }
    golden::replace_all (text, "\x1b[2K", "<ERASE>");
    golden::compare (suite, name + ".tty", golden::normalize (R (), text));
    golden::compare (suite, name + ".rc", std::to_string (status) + "\n");
  }

  void make_tables ()
  {
    sql ("CREATE TABLE t1 (a INT PRIMARY KEY, b VARCHAR(10)); CREATE INDEX i1 ON t1 (b); CREATE TABLE t2 (a INT)");
    sql ("INSERT INTO t1 VALUES (1, 'a'), (2, 'b')");
    sql ("UPDATE t1 SET b = 'c' WHERE a = 1");
    sql ("DELETE FROM t1 WHERE a = 2");
    sql ("INSERT INTO t2 SELECT ROWNUM FROM db_class a, db_class b LIMIT 2000");
    sql ("CREATE USER u1");
  }
}

class FoldUtilWork : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      make_tables ();
    }
};

TEST_F (FoldUtilWork, Checkdb)
{
  tool ("chk1", {"cubrid", "checkdb", DB ()});
  error_log ("chk1", "checkdb");
  tool ("chk2", {"cubrid", "checkdb", "-C", DB (), "dba.t1", "dba.nosuch"});
  tool ("chk3", {"cubrid", "checkdb", "-C", DB (), "t1"});
  tool ("chk4", {"cubrid", "checkdb", "-C", "-I", "i1", DB (), "dba.t1"});
  tool ("chk5", {"cubrid", "checkdb", "-C", "-I", "nix", DB (), "dba.t1"});
  tool ("chk6", {"cubrid", "checkdb", "-C", "-I", "i1", DB (), "dba.t1", "dba.t2"});
  std::ofstream (out ("tables.txt")) << "dba.t1\ndba.t2\n";
  tool ("chk7", {"cubrid", "checkdb", "-C", "-i", out ("tables.txt"), DB ()});
  tool ("chk8", {"cubrid", "checkdb", "-C", "-i", out ("nofile.txt"), DB ()});
  tool ("chk9", {"cubrid", "checkdb", "-C", "-r", DB ()});
  tool ("chk10", {"cubrid", "checkdb", "-C", "--check-prev-link", DB ()});
  tool ("chk11", {"cubrid", "checkdb", "-C", "--repair-prev-link", DB ()});
  tool ("chk12", {"cubrid", "checkdb", "-C", "--check-file-tracker", "--check-heap", "--check-catalog", "--check-btree",
		  "--check-class-name", DB ()
		 });
  tool ("chk13", {"cubrid", "checkdb", "-C", "--check-btree", DB (), "dba.t1"});
  tool ("chk14", {"cubrid", "checkdb", "-C", DB (), "db_class"});
  tool ("chk15", {"cubrid", "checkdb", "-C", "-r", DB (), "dba.t1"});
}

TEST_F (FoldUtilWork, Vacuumdb)
{
  tool ("vac1", {"cubrid", "vacuumdb", "-C", DB ()});
  tool ("vac2", {"cubrid", "vacuumdb", "-C", "--dump", DB ()});
  tool ("vac3", {"cubrid", "vacuumdb", "-C", "--dump", "-o", out ("vac3.file"), DB ()});
  written ("vac3", out ("vac3.file"));
  tool ("vac4", {"cubrid", "vacuumdb", "-C", "--dump", "-o", out ("nodir/x"), DB ()});
  tool ("vac5", {"cubrid", "vacuumdb", "-C", "-o", out ("vac5.file"), DB ()});
  written ("vac5", out ("vac5.file"));
}

TEST_F (FoldUtilWork, Cleanfiledb)
{
  tool ("cln1", {"cubrid", "cleanfiledb", "-C", DB ()});
  tool ("cln2", {"cubrid", "cleanfiledb", "-C", "-l", DB ()});
  tool ("cln3", {"cubrid", "cleanfiledb", "-C", "-c", DB ()});
  tool ("cln4", {"cubrid", "cleanfiledb", "-C", "-l", "-c", "-o", out ("cln4.file"), DB ()});
  written ("cln4", out ("cln4.file"));
  tool ("cln5", {"cubrid", "cleanfiledb", "-C", "-o", out ("nodir/x"), DB ()});
  tool ("cln6", {"cubrid", "cleanfiledb", "-C"});
}

TEST_F (FoldUtilWork, Addvoldb)
{
  tool ("add1", {"cubrid", "addvoldb", "-C", "--db-volume-size=20M", DB ()});
  volumes ("add1");
  tool ("add2", {"cubrid", "addvoldb", "-C", "-p", "temp", "--db-volume-size=20M", "-n", "tv1", "-F", ".", "--comment",
		 "a comment", DB ()
		});
  volumes ("add2");
  files ("add2-cwd", R ().dir / "tmp" / "cwd");
  tool ("add3", {"cubrid", "addvoldb", "-C", "--purpose=bad", DB ()});
  tool ("add4", {"cubrid", "addvoldb", "-C", "--voltype=temp", "--db-volume-size=20M", DB ()});
  volumes ("add4");
  tool ("add5", {"cubrid", "addvoldb", "-C", "--voltype=temp", "-p", "data", DB ()});
  tool ("add6", {"cubrid", "addvoldb", "-C", "--voltype=temp", "-n", "x", DB ()});
  tool ("add7", {"cubrid", "addvoldb", "-C", "--voltype=bad", DB ()});
  tool ("add8", {"cubrid", "addvoldb", "-C", DB (), "1000"});
  volumes ("add8");
  tool ("add9", {"cubrid", "addvoldb", "-C", "--db-volume-size=1K", DB ()});
  tool ("add10", {"cubrid", "addvoldb", "-C", "--db-volume-size=xx", DB ()});
  // the write rate is honoured: 20M at 8M a second (the tool's output does not carry the time)
  tool ("add11", {"cubrid", "addvoldb", "-C", "--max-writesize-in-sec=8M", "--db-volume-size=20M", "-p", "index", DB ()});
  volumes ("add11");
  tool ("add12", {"cubrid", "addvoldb", "-C", "--db-volume-size=20M", "-F", out ("nodir"), DB ()});
  tool ("add13", {"cubrid", "addvoldb", "-C", "-n", "bad name", "--db-volume-size=20M", DB ()});
  tool ("add14", {"cubrid", "addvoldb", "-C", "-n", "tv1", "-F", out ("cwd"), "--db-volume-size=20M", DB ()});
  tool ("add15", {"cubrid", "addvoldb", "-C", "-p", "generic", DB ()});
  volumes ("add15");
  tool ("add-space", {"cubrid", "spacedb", "-p", DB ()});
}

TEST_F (FoldUtilWork, Tde)
{
  const std::vector<std::string> tde = {"cubrid", "tde", "--CS-mode"};
  const auto run = [&tde] (const std::string &name, std::vector<std::string> more)
  {
    std::vector<std::string> args = tde;
    args.insert (args.end (), more.begin (), more.end ());
    args.push_back (DB ());
    tool (name, args);
  };
  run ("tde1", {"-s"});
  run ("tde2", {"-n"});
  run ("tde3", {"-n", "--print-value"});
  run ("tde4", {"-s"});
  run ("tde5", {"-s", "--print-value"});
  run ("tde6", {"-c", "1"});
  run ("tde7", {"-d", "1"});
  run ("tde8", {"-d", "0"});
  run ("tde9", {"-d", "7"});
  run ("tde10", {"-c", "7"});
  run ("tde11", {"-c", "1"});
  run ("tde12", {"-s", "-n"});
  run ("tde13", {});
  run ("tde14", {"-c", "-5"});
  run ("tde15", {"-s"});
  sql ("CREATE TABLE te (a INT) ENCRYPT; INSERT INTO te VALUES (1)");
  run ("tde16", {"-n"});
  run ("tde17", {"-c", "2"});
  tool ("tde18", {"csql", "-u", "dba", "-c", "SELECT a FROM te", DB ()});
}

// Six key generations at once: each one makes a key of its own or is refused because another holds
// the key file; how many get through differs from run to run.
TEST_F (FoldUtilWork, TdeKeyGenerationsAtOnce)
{
  std::vector<pid_t> pids;
  std::vector<std::string> outs (6);
  for (int i = 0; i < 6; i++)
    {
      pids.push_back (R ().spawn ({"cubrid", "tde", "--CS-mode", "-n", DB ()}, outs[ (size_t) i]));
    }
  std::vector<std::string> generated;
  for (int i = 0; i < 6; i++)
    {
      const int status = root::wait (pids[ (size_t) i]);
      const std::string text = read_file (outs[ (size_t) i]);
      std::smatch m;
      if (text.rfind ("SUCCESS", 0) == 0 || text.find ("\nSUCCESS") != std::string::npos)
	{
	  EXPECT_EQ (status, 0) << text;
	  if (std::regex_search (text, m, std::regex ("key index: ([0-9]+)")))
	    {
	      generated.push_back (m[1]);
	    }
	}
      else
	{
	  EXPECT_EQ (status, 1) << text;
	  EXPECT_TRUE (std::regex_search (text, std::regex ("Unable to mount disk volume .*_keys.* is in use by user"))) << text;
	}
    }
  EXPECT_FALSE (generated.empty ());
  auto distinct = generated;
  std::sort (distinct.begin (), distinct.end ());
  distinct.erase (std::unique (distinct.begin (), distinct.end ()), distinct.end ());
  EXPECT_EQ (distinct.size (), generated.size ()) << "two generations got the same key index";
  for (const auto &index : generated)
    {
      const auto deleted = R ().run ({"cubrid", "tde", "--CS-mode", "-d", index, DB ()});
      EXPECT_NE (deleted.output.find ("SUCCESS"), std::string::npos) << deleted.output;
    }
  tool ("tde20", {"cubrid", "tde", "--CS-mode", "-s", DB ()});
}

class FoldUtilWorkFlashback : public FoldUtilWork
{
  protected:
    std::vector<std::string> trids;	// the transactions the summary lists

    void SetUp () override
    {
      sleep (2);	// the summary's range ends at the second the tool starts in: the fixture's statements are before it
      const auto first = tool ("fb1", {"cubrid", "flashback", DB (), "dba.t1"}, "-1\n");
      for (const auto &line : lines (first.out))
	{
	  std::istringstream fields (line);
	  std::vector<std::string> words;
	  for (std::string word; fields >> word;)
	    {
	      words.push_back (word);
	    }
	  if (words.size () >= 8 && words[0].find_first_not_of ("0123456789") == std::string::npos)
	    {
	      trids.push_back (words[0]);
	    }
	}
      ASSERT_GE (trids.size (), 3u) << first.out << first.err;
    }
};

TEST_F (FoldUtilWorkFlashback, Options)
{
  tool ("fb2", {"cubrid", "flashback", DB (), "dba.t1"});
  tool ("fb3", {"cubrid", "flashback", "--detail", DB (), "dba.t1"}, "abc\n99999\n" + trids[1] + "\n");
  tool ("fb4", {"cubrid", "flashback", "--oldest", "-o", out ("fb4.file"), DB (), "dba.t1"}, trids[0] + "\n");
  written ("fb4", out ("fb4.file"));
  tool ("fb5", {"cubrid", "flashback", DB (), "dba.t1", "dba.t2"}, trids[2] + "\n");
  tool ("fb6", {"cubrid", "flashback", "-u", "dba", DB (), "dba.t1"}, trids[0] + "\n");
  tool ("fb7", {"cubrid", "flashback", "-u", "nouser", DB (), "dba.t1"});
  tool ("fb8", {"cubrid", "flashback", "-s", "01-01-2020:00:00:00", DB (), "dba.t1"});
  tool ("fb9", {"cubrid", "flashback", "-s", "xx", DB (), "dba.t1"});
  tool ("fb10", {"cubrid", "flashback", "-e", "01-01-2020:00:00:00", "-s", "01-01-2021:00:00:00", DB (), "dba.t1"});
  tool ("fb11", {"cubrid", "flashback", DB (), "dba.nosuch"});
  tool ("fb12", {"cubrid", "flashback", DB (), "db_class"});
  tool ("fb13", {"cubrid", "flashback", DB ()});
  tool ("fb14", {"cubrid", "flashback", "-o", out ("nodir/x"), DB (), "dba.t1"});
  tool ("fb15", {"cubrid", "flashback", DB (), "t1"});
  error_log ("fb", "flashback");
}

// The prompt: nothing typed ends it after flashback_timeout (4 seconds here); a second flashback
// while one waits at its prompt is a duplicated request; the first one's end, or its death, frees it.
TEST_F (FoldUtilWorkFlashback, PromptHoldsTheRequest)
{
  left_at_prompt ("fb16", {"cubrid", "flashback", DB (), "dba.t1"}, 9);

  std::string file;
  int fd = -1;
  pid_t waiting = R ().spawn_piped ({"cubrid", "flashback", DB (), "dba.t1"}, file, fd);
  ASSERT_GT (waiting, 0);
  sleep (1);
  tool ("fb17", {"cubrid", "flashback", DB (), "dba.t1"});
  close (fd);
  root::wait (waiting);
  tool ("fb18", {"cubrid", "flashback", DB (), "dba.t1"}, "-1\n");

  waiting = R ().spawn_piped ({"cub_admin", "flashback", DB (), "dba.t1"}, file, fd);
  ASSERT_GT (waiting, 0);
  sleep (2);
  kill (waiting, SIGKILL);
  root::wait (waiting);
  close (fd);
  sleep (2);
  tool ("fb19", {"cubrid", "flashback", DB (), "dba.t1"}, "-1\n");
}

// On a terminal the summary is paged (flashback_win_size=6): a key goes on, q stops the listing,
// and the prompt follows either way.
TEST_F (FoldUtilWorkFlashback, SummaryIsPagedOnTerminal)
{
  for (int a = 11; a <= 16; a++)
    {
      sql ("INSERT INTO t1 VALUES (" + std::to_string (a) + ", 'k')");
    }
  sleep (2);	// the summary's range ends at the second the tool starts in
  on_terminal (SUITE, "fb20", {"cubrid", "flashback", DB (), "dba.t1"}, "x-1\n");
  on_terminal (SUITE, "fb21", {"cubrid", "flashback", DB (), "dba.t1"}, "q-1\n");
  on_terminal (SUITE, "fb22", {"cubrid", "flashback", DB (), "dba.t1"}, "x" + trids[0] + "\n");
}

// The same keys on a terminal whose input then ends, as script(1) fed by a pipe ends it: the prompt reads the end
// of input where the test above lets it time out.
TEST_F (FoldUtilWorkFlashback, SummaryOnTerminalWhoseInputEnds)
{
  for (int a = 11; a <= 16; a++)
    {
      sql ("INSERT INTO t1 VALUES (" + std::to_string (a) + ", 'k')");
    }
  sleep (2);	// the summary's range ends at the second the tool starts in
  on_terminal (STATE_SUITE, "fb20", {"cubrid", "flashback", DB (), "dba.t1"}, "x-1\n", true);
  on_terminal (STATE_SUITE, "fb21", {"cubrid", "flashback", DB (), "dba.t1"}, "q-1\n", true);
  on_terminal (STATE_SUITE, "fb22", {"cubrid", "flashback", DB (), "dba.t1"}, "x" + trids[0] + "\n", true);
}

TEST_F (FoldUtilWork, Checksumdb)
{
  const fs::path report = R ().dir / "log" / "checksumdb_report.log";
  const auto report_lines = [&report]
  {
    return lines (read_file (report));
  };
  tool ("sum1", {"cubrid", "checksumdb", DB ()});
  tool ("sum2", {"cubrid", "checksumdb", "-r", DB ()});
  tool ("sum3", {"cubrid", "checksumdb", "--schema-only", DB ()});
  tool ("sum4", {"cubrid", "checksumdb", "-c", "100", "-s", "1", "-t", "5000", DB ()});
  tool ("sum5", {"cubrid", "checksumdb", "-r", DB ()});
  std::ofstream (out ("incl.txt")) << "dba.t1\n";
  tool ("sum6", {"cubrid", "checksumdb", "-i", out ("incl.txt"), DB ()});
  tool ("sum7", {"cubrid", "checksumdb", "-e", out ("incl.txt"), DB ()});
  tool ("sum8", {"cubrid", "checksumdb", "-i", out ("incl.txt"), "-e", out ("incl.txt"), DB ()});
  tool ("sum9", {"cubrid", "checksumdb", "-i", out ("nofile.txt"), DB ()});
  tool ("sum10", {"cubrid", "checksumdb", "--resume", DB ()});
  tool ("sum11", {"cubrid", "checksumdb", "-n", "mysum", DB ()});
  tool ("sum11a", {"cubrid", "checksumdb", "-n", "dba.mysum", DB ()});
  tool ("sum11b", {"cubrid", "checksumdb", "-n", "u1.mysum", DB ()});
  size_t before = report_lines ().size ();
  tool ("sum12", {"cubrid", "checksumdb", "-r", "-n", "dba.mysum", DB ()});
  std::string added;
  const auto after = report_lines ();
  for (size_t i = before; i < after.size (); i++)
    {
      added += after[i] + "\n";
    }
  golden::compare (SUITE, "sum12.file", golden::normalize (R (), added));
  before = after.size ();
  tool ("sum13", {"cubrid", "checksumdb", "-r", "-n", "dba.nosum", DB ()});
  golden::compare (SUITE, "sum13.report", std::to_string (report_lines ().size () - before) + "\n");
  tool ("sum14", {"cubrid", "checksumdb", "--cont-on-error", DB ()});
  tool ("sum15", {"cubrid", "checksumdb", "-c", "1", DB ()});
  tool ("sum16", {"csql", "-u", "dba", "-c",
		  "SELECT class_name, COUNT(*) FROM db_ha_checksum GROUP BY class_name ORDER BY 1", DB ()
		 });
}

namespace
{
  root::split_result tool_after (const std::string &name, std::vector<std::string> args, const std::string &input = "")
  {
    return golden::tool (R (), STATE_SUITE, name, args, input, false, 55);
  }

  void backups_of_every_kind ();
}

TEST_F (FoldUtilWork, Backupdb)
{
  backups_of_every_kind ();
}

namespace
{
// Full and incremental backups into several directories, with the options of a backup.
  void backups_of_every_kind ()
  {
    for (const char *d :
	 {"bk1", "bk3", "bk4", "bk5", "bk6"
	 })
      {
	fs::create_directories (out (d));
      }
    tool ("bk1", {"cubrid", "backupdb", "-D", out ("bk1"), DB ()});
    files ("bk1", out ("bk1"));
    error_log ("bk1", "backupdb");
    tool ("bk2", {"cubrid", "backupdb", "-D", out ("bk1"), "-l", "1", "-o", "vb.txt", DB ()});
    files ("bk2", out ("bk1"));
    written ("bk2", out ("cwd/vb.txt"));
    tool ("bk3", {"cubrid", "backupdb", "-C", "-D", out ("bk3"), "--no-check", "--no-compress", "-t", "2", "-r", "-o",
		  out ("bk3.file"), DB ()
		 });
    files ("bk3", out ("bk3"));
    written ("bk3", out ("bk3.file"));
    tool ("bk4", {"cubrid", "backupdb", "-C", "-D", out ("bk4"), "-k", "-z", "--sleep-msecs=1", DB ()});
    files ("bk4", out ("bk4"));
    tool ("bk5", {"cubrid", "backupdb", "-C", "-D", out ("bk5"), "-l", "2", DB ()});
    files ("bk5", out ("bk5"));
    tool ("bk6", {"cubrid", "backupdb", "-C", "-D", out ("nodir"), DB ()});
    std::ofstream (out ("tables.txt")) << "dba.t1\ndba.t2\n";
    tool ("bk7", {"cubrid", "backupdb", "-C", "-D", out ("tables.txt"), DB ()});
    tool ("bk8", {"cubrid", "backupdb", "-C", "-l", "5", DB ()});
    tool ("bk9", {"cubrid", "backupdb", "-C", "-t", "-5", DB ()});
    tool ("bk10", {"cubrid", "backupdb", "-C", "-e", "-D", out ("bk5"), DB ()});
    files ("bk10", out ("bk5"));
    fs::create_directories (out ("cwd/rel"));
    tool ("bk11", {"cubrid", "backupdb", "-C", "-D", "rel", DB ()});
    files ("bk11", out ("cwd/rel"));
    tool ("bk12", {"cubrid", "backupdb", "-C", DB ()});
    volumes ("bk12");
    tool ("bk15", {"cubrid", "backupdb", "-C", "-o", out ("nodir/x"), "-D", out ("bk6"), DB ()});
    files ("bk15", out ("bk6"));
  }
}

// After backups of every kind (the last full one went elsewhere), a backup into the directory of the
// first one: what the tool asks and removes there.
TEST_F (FoldUtilWork, BackupdbIntoDirectoryOfEarlierBackups)
{
  backups_of_every_kind ();
  tool_after ("bk20", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk1"), DB ()}, "n\n");
  golden::directory (R (), STATE_SUITE, "bk20", out ("bk1"));
  tool_after ("bk21", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk1"), DB ()}, "y\n");
  golden::directory (R (), STATE_SUITE, "bk21", out ("bk1"));
  tool_after ("bk22", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk1"), DB ()}, "maybe\nyes\n");
  golden::directory (R (), STATE_SUITE, "bk22", out ("bk1"));
  tool_after ("bk23", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk1"), DB ()});
  golden::directory (R (), STATE_SUITE, "bk23", out ("bk1"));
}

// A backup into a named pipe is a stream; a destination that is a pipe cannot keep archives (-k).
TEST_F (FoldUtilWork, BackupdbToPipe)
{
  const std::string fifo = out ("bk.fifo");
  ASSERT_EQ (mkfifo (fifo.c_str (), 0600), 0);
  size_t received = 0;
  std::thread reader ([&fifo, &received]
  {
    std::ifstream stream (fifo, std::ios::binary);
    char buffer[65536];
    while (stream.read (buffer, sizeof (buffer)) || stream.gcount () > 0)
      {
	received += (size_t) stream.gcount ();
      }
  });
  tool ("bk13", {"cubrid", "backupdb", "-C", "-D", fifo, DB ()});
  reader.join ();
  EXPECT_GT (received, 0u);
  tool ("bk14", {"cubrid", "backupdb", "-C", "-k", "-D", fifo, DB ()});
}

// A directory that holds a backup: the server asks before it removes it.
TEST_F (FoldUtilWork, BackupdbAsksBeforeRemovingBackup)
{
  // the directory holds a full backup and an incremental one of level 1
  fs::create_directories (out ("bk1"));
  ASSERT_EQ (R ().run ({"cubrid", "backupdb", "-D", out ("bk1"), DB ()}).status, 0);
  ASSERT_EQ (R ().run ({"cubrid", "backupdb", "-D", out ("bk1"), "-l", "1", DB ()}).status, 0);
  tool ("bk20", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk1"), DB ()}, "n\n");
  files ("bk20", out ("bk1"));
  tool ("bk21", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk1"), DB ()}, "y\n");
  files ("bk21", out ("bk1"));
  tool ("bk22", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk1"), DB ()}, "maybe\nyes\n");
  files ("bk22", out ("bk1"));
  tool ("bk23", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk1"), DB ()});
  files ("bk23", out ("bk1"));
}

// SIGINT stops the server's backup; what it had written is removed.
TEST_F (FoldUtilWork, BackupdbInterrupted)
{
  fs::create_directories (out ("bk7"));
  std::string file;
  const pid_t backup = R ().spawn ({"cub_admin", "backupdb", "--sleep-msecs=100", "--no-check", "-D", out ("bk7"), DB ()},
				   file, "", 60, R ().dir / "tmp" / "cwd", {}, true);
  ASSERT_GT (backup, 0);
  sleep (3);
  kill (backup, SIGINT);
  compare_run ("bk16", file, root::wait (backup));
  sleep (2);
  files ("bk16", out ("bk7"));
  tool ("bk16-after", {"cubrid", "tranlist", "-s", DB ()});
}

// The tool dies: the server gives the backup up, and the next backup runs.
TEST_F (FoldUtilWork, BackupdbToolDies)
{
  fs::create_directories (out ("bk8"));
  std::string file;
  const pid_t backup = R ().spawn ({"cub_admin", "backupdb", "--sleep-msecs=100", "--no-check", "-D", out ("bk8"), DB ()},
				   file);
  ASSERT_GT (backup, 0);
  sleep (3);
  if (env_or ("FOLD_TEST_GOLDEN_BASELINE", "").empty ())	// on a main line install the tool is the client library's
    {
      const std::string maps = read_file ("/proc/" + std::to_string (backup) + "/maps");
      EXPECT_EQ (maps.find ("libcubridcs"), std::string::npos);
      EXPECT_NE (maps.find ("libcubridsa"), std::string::npos);
    }
  kill (backup, SIGKILL);
  root::wait (backup);
  sleep (15);
  files ("bk17", out ("bk8"));
  tool ("bk17-after", {"cubrid", "tranlist", "-s", DB ()});
  tool ("bk18", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk8"), DB ()});
  files ("bk18", out ("bk8"));
}

// A backup while another runs.
TEST_F (FoldUtilWork, BackupdbWhileAnotherRuns)
{
  fs::create_directories (out ("bk6"));
  fs::create_directories (out ("bk7"));
  std::string file;
  const pid_t first = R ().spawn ({"cub_admin", "backupdb", "--sleep-msecs=50", "--no-check", "-D", out ("bk7"), DB ()},
				  file);
  ASSERT_GT (first, 0);
  sleep (2);
  tool ("bk19", {"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk6"), DB ()});
  tool ("bk19-tde", {"cubrid", "tde", "--CS-mode", "-s", DB ()});
  root::wait (first);
  golden::compare (SUITE, "bk19a.out", golden::normalize (R (), read_file (file)));
  files ("bk19", out ("bk7"));
}

TEST_F (FoldUtilWork, DatabaseNameErrorsAndClientServerOnly)
{
  char host[256] = "";
  gethostname (host, sizeof (host) - 1);
  fs::create_directories (out ("bk6"));
  tool ("err1", {"cubrid", "checkdb", "-C", "nodb_u1"});
  tool ("err2", {"cubrid", "checkdb"});
  tool ("err3", {"cubrid", "checkdb", "-C", DB () + "@localhost"});
  tool ("err4", {"cubrid", "backupdb", "-C", "-D", out ("bk6"), DB () + "@" + host});
  tool ("cs-only1", {"cubrid", "flashback", "-S", DB (), "dba.t1"});
  tool ("cs-only2", {"cubrid", "checksumdb", "-S", DB ()});
}

// DBA has a password: a given one is checked; without one the local tools still run; tde and
// flashback ask for it.
TEST_F (FoldUtilWork, DbaPassword)
{
  fs::create_directories (out ("bk6"));
  sql ("ALTER USER dba PASSWORD 'u1pw'");
  const std::vector<std::vector<std::string>> tools =
  {
    {"checkdb", "-C"}, {"vacuumdb", "-C", "--dump", "-o", "/dev/null"}, {"cleanfiledb", "-C", "-o", "/dev/null"},
    {"addvoldb", "-C", "--db-volume-size=20M"}, {"backupdb", "-C", "--no-check", "-D", out ("bk6")},
    {"tde", "--CS-mode", "-s"}, {"checksumdb", "-r"}
  };
  for (const auto &t : tools)
    {
      for (const char *kind :
	   {"none", "good", "bad"
	   })
	{
	  std::vector<std::string> args = {"cubrid"};
	  args.insert (args.end (), t.begin (), t.end ());
	  if (std::string (kind) != "none")
	    {
	      args.push_back (std::string ("--dba-password=") + (std::string (kind) == "good" ? "u1pw" : "wrong"));
	    }
	  args.push_back (DB ());
	  tool ("pw-" + t[0] + "-" + kind, args);
	}
    }
  tool ("pw-flashback-none", {"cubrid", "flashback", DB (), "dba.t1"}, "-1\n");
  tool ("pw-flashback-good", {"cubrid", "flashback", "--dba-password=u1pw", DB (), "dba.t1"}, "-1\n");
  tool ("pw-flashback-bad", {"cubrid", "flashback", "--dba-password=wrong", DB (), "dba.t1"}, "-1\n");
  sql ("ALTER USER dba PASSWORD ''", "u1pw");
}

// The same with a password on a database that has a backup in the directory and checksum tables.
TEST_F (FoldUtilWork, DbaPasswordOnWorkedDatabase)
{
  fs::create_directories (out ("bk6"));
  ASSERT_EQ (R ().run ({"cubrid", "backupdb", "-C", "--no-check", "-D", out ("bk6"), DB ()}).status, 0);
  ASSERT_EQ (R ().run ({"cubrid", "checksumdb", DB ()}).status, 0);
  ASSERT_EQ (R ().run ({"cubrid", "checksumdb", "-n", "dba.mysum", DB ()}).status, 0);
  sql ("ALTER USER dba PASSWORD 'u1pw'");
  const std::vector<std::vector<std::string>> tools =
  {
    {"backupdb", "-C", "--no-check", "-D", out ("bk6")}, {"checksumdb", "-r"}
  };
  for (const auto &t : tools)
    {
      for (const char *kind :
	   {"none", "good", "bad"
	   })
	{
	  std::vector<std::string> args = {"cubrid"};
	  args.insert (args.end (), t.begin (), t.end ());
	  if (std::string (kind) != "none")
	    {
	      args.push_back (std::string ("--dba-password=") + (std::string (kind) == "good" ? "u1pw" : "wrong"));
	    }
	  args.push_back (DB ());
	  tool_after ("pw-" + t[0] + "-" + kind, args);
	}
    }
  sql ("ALTER USER dba PASSWORD ''", "u1pw");
}

// The server stopped: the tools that need it say so; standalone runs work on the files as before.
TEST_F (FoldUtilWork, ServerDownAndStandalone)
{
  R ().stop_server ();
  const std::vector<std::vector<std::string>> tools =
  {
    {"checkdb", "-C"}, {"vacuumdb", "-C", "--dump"}, {"cleanfiledb", "-C"}, {"addvoldb", "-C"}, {"backupdb", "-C"},
    {"tde", "--CS-mode", "-s"}, {"checksumdb"}
  };
  for (const auto &t : tools)
    {
      std::vector<std::string> args = {"cubrid"};
      args.insert (args.end (), t.begin (), t.end ());
      args.push_back (DB ());
      tool ("down-" + t[0], args);
    }
  tool ("down-flashback", {"cubrid", "flashback", DB (), "dba.t1"});
  fs::create_directories (out ("bksa"));
  tool ("sa1", {"cubrid", "checkdb", "-S", DB ()});
  tool ("sa2", {"cubrid", "backupdb", "-S", "-D", out ("bksa"), DB ()});
  files ("sa2", out ("bksa"));
  tool ("sa3", {"cubrid", "addvoldb", "-S", "--db-volume-size=20M", DB ()});
  tool ("sa4", {"cubrid", "cleanfiledb", "-S", DB ()});
  tool ("sa5", {"cubrid", "tde", "-s", DB ()});
  tool ("sa6", {"cubrid", "vacuumdb", "-S", DB ()});
  volumes ("end");
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("futlw", "supplemental_log=1\nflashback_timeout=4\n"
			     "flashback_win_size=6\nparallelism=24\n"
			     "max_parallel_workers=100\nthread_worker_timeout_seconds=4\n"));
}
