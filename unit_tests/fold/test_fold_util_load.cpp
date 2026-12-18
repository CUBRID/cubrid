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

// compactdb, loaddb and unloaddb: thin programs whose work a session inside the server does, with
// the files read and written on the tool's side. A case is one run of a tool; what it prints, how
// it exits, the files it leaves and the rows it leaves in the database are compared with
// golden/util_load/ (fold_test_golden.hpp). Every ctest item runs one test on a database of its own.

#include "fold_test_golden.hpp"
#include "fold_test_remote.hpp"

#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>

using namespace fold_test;

namespace
{
  // FOLD_TEST_REMOTE=1: every loaddb and unloaddb runs as a tool of another host, inside a network namespace of
  // its own (a user namespace with slirp4netns, no privilege), against <db>@<the address this host has there>.
  // The namespace shares this host's files, so the files a command line names are the same on both sides and
  // the golden files (golden/util_load_remote/) tell whether they were read and written on the tool's side.
  const bool REMOTE = env_or ("FOLD_TEST_REMOTE", "0") == "1";
  const std::string SUITE = REMOTE ? "util_load_remote" : "util_load";

  root &R ()
  {
    return server_environment::instance ();
  }

  const std::string &DB ()
  {
    return R ().db;
  }

  fs::path tmp (const std::string &name = "")
  {
    return R ().dir / "tmp" / name;
  }

  std::string P (const std::string &name)
  {
    return tmp (name).string ();
  }

  fs::path cwd ()
  {
    return tmp ("cwd");
  }

  // The database as the tools of this run name it.
  std::string T (const std::string &name = "")
  {
    return (name.empty () ? DB () : name) + (REMOTE ? std::string ("@") + remote::HOST_FROM_NAMESPACE : "");
  }

  // A loaddb or unloaddb command line as this run starts it: inside the namespace, with no capability (the tool
  // is uid 0 of the user namespace, and a file it may not read stays one).
  std::vector<std::string> placed (std::vector<std::string> args)
  {
    if (!REMOTE)
      {
	return args;
      }
    for (size_t i = 0; i + 1 < args.size (); i++)
      {
	if ((args[i] == "cubrid" || args[i] == "cub_admin") && (args[i + 1] == "loaddb" || args[i + 1] == "unloaddb"))
	  {
	    const std::vector<std::string> inside = {"nsenter", "-U", "-n", "--preserve-credentials", "-t",
						     std::to_string (remote::the_namespace ()), "setpriv", "--bounding-set=-all"
						    };
	    args.insert (args.begin () + (long) i, inside.begin (), inside.end ());
	    break;
	  }
      }
    return args;
  }

  void put (const std::string &name, const std::string &text)
  {
    fs::create_directories (tmp (name).parent_path ());
    std::ofstream (tmp (name), std::ios::binary) << text;
  }

  std::vector<std::string> plus (std::vector<std::string> head, const std::vector<std::string> &tail)
  {
    head.insert (head.end (), tail.begin (), tail.end ());
    return head;
  }

  root::split_result tool (const std::string &name, std::vector<std::string> args)
  {
    return golden::tool (R (), SUITE, name, placed (args), "", false, 58);
  }

  void files (const std::string &name, const fs::path &dir)
  {
    golden::directory (R (), SUITE, name, dir);
  }

  void fact (const std::string &name, const std::string &text)
  {
    golden::compare (SUITE, name, text + "\n");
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

  // The rows of a query, the numbers kept: what a load or a compaction left in the database.
  void rows (const std::string &name, const std::string &query)
  {
    const auto r = R ().run ({"csql", "-u", "dba", "-l", "-c", query, DB ()});
    std::string kept;
    for (const auto &line : lines (r.output))
      {
	if (line.find_first_not_of (' ') != std::string::npos && line.find ("selected") == std::string::npos
	    && line.find ("===") == std::string::npos)
	  {
	    kept += line + "\n";
	  }
      }
    golden::compare (SUITE, name + ".rows", kept);
  }

  void compare_run (const std::string &name, const std::string &out_file, int status)
  {
    golden::compare (SUITE, name + ".out", golden::normalize (R (), read_file (out_file)));
    golden::compare (SUITE, name + ".err", golden::normalize (R (), read_file (out_file + ".err")));
    golden::compare (SUITE, name + ".rc", std::to_string (status) + "\n");
  }

  pid_t start (const std::vector<std::string> &args, std::string &file, const fs::path &dir = fs::path ())
  {
    fs::create_directories (dir.empty () ? cwd () : dir);
    return R ().spawn (placed (args), file, "", 58, dir.empty () ? cwd () : dir, {}, true);
  }

  // The tool in a directory of its own.
  void tool_in (const std::string &name, const fs::path &dir, const std::vector<std::string> &args)
  {
    std::string file;
    const pid_t pid = start (args, file, dir);
    ASSERT_GT (pid, 0);
    compare_run (name, file, root::wait (pid));
  }

  void error_log (const std::string &name, const std::string &tool_name)
  {
    const fs::path file = R ().dir / "log" / (DB () + "_" + tool_name + ".err");
    fact (name + ".errlog", !fs::exists (file) ? "none" : fs::file_size (file) > 0 ? "nonempty" : "empty");
  }

  void who_is_connected (const std::string &name)
  {
    tool (name, {"cubrid", "tranlist", "-s", DB ()});
  }

  // The running tool is the thin one: it maps the standalone library and not the client one.
  void expect_thin (pid_t pid)
  {
    if (env_or ("FOLD_TEST_GOLDEN_BASELINE", "").empty ())	// on a main line install the tool is the client library's
      {
	const std::string maps = read_file ("/proc/" + std::to_string (pid) + "/maps");
	EXPECT_EQ (maps.find ("libcubridcs"), std::string::npos);
	EXPECT_NE (maps.find ("libcubridsa"), std::string::npos);
      }
  }

  // A transaction that keeps its locks until release ().
  struct holder
  {
    pid_t pid = -1;
    int fd = -1;

    holder (const std::string &statement, const std::string &password = "")
    {
      std::vector<std::string> args = {"csql", "-u", "dba", "--no-auto-commit", DB ()};
      if (!password.empty ())
	{
	  args.insert (args.begin () + 3, {"-p", password});
	}
      std::string file;
      pid = R ().spawn_piped (args, file, fd);
      const std::string text = statement + ";\n";
      EXPECT_EQ (write (fd, text.data (), text.size ()), (ssize_t) text.size ());
      sleep (2);
    }

    void release ()
    {
      if (pid > 0)
	{
	  close (fd);
	  root::wait (pid);
	  pid = -1;
	}
    }

    ~holder ()
    {
      release ();
    }
  };

  void make_tables ()
  {
    sql ("CREATE TABLE t1 (a INT PRIMARY KEY, b VARCHAR(10)); CREATE INDEX i1 ON t1 (b); CREATE TABLE t2 (a INT)");
    sql ("INSERT INTO t1 VALUES (1, 'a'), (2, 'b'), (3, 'c')");
    sql ("INSERT INTO t2 SELECT ROWNUM FROM db_class a, db_class b LIMIT 3000");
    sql ("CREATE USER u1; CREATE TABLE u1.t3 (a INT); INSERT INTO u1.t3 VALUES (1)");
    sql ("CREATE VIEW v1 AS SELECT * FROM t1");
  }

  // ---- loaddb

  std::string L (const std::string &name)
  {
    return P ("ld/" + name);
  }

  // The log file a load leaves in the directory it ran in.
  void remove_load_log (const fs::path &dir)
  {
    fs::remove (dir / (T () + "_loaddb.log"));
  }

  void load_log (const std::string &name, const fs::path &dir)
  {
    const fs::path file = dir / (T () + "_loaddb.log");
    golden::compare (SUITE, name + "-log.file", fs::exists (file) ? golden::normalize (R (),
		     read_file (file)) : "(none)\n");
    fs::remove (file);
  }

  void ld (const std::string &name, const std::vector<std::string> &args)
  {
    tool (name, plus ({"cubrid", "loaddb", "-C"}, args));
    load_log (name, cwd ());
  }

  std::string numbered (const std::string &head, int count, const std::function<std::string (int)> &row)
  {
    std::string text = head + "\n";
    for (int i = 1; i <= count; i++)
      {
	text += row (i) + "\n";
      }
    return text;
  }

  void make_load_files ()
  {
    put ("ld/sch",
	 "CREATE TABLE lt1 (a INT PRIMARY KEY, b VARCHAR(20));\nCREATE TABLE lt2 (a INT, c DATE, d VARCHAR(4000));\n"
	 "CREATE SERIAL ls1 START WITH 5;\nCREATE TABLE lt3 (a INT, b VARCHAR(20));\n");
    put ("ld/idx", "CREATE INDEX li1 ON lt1 (b);\nCREATE INDEX li2 ON lt2 (a);\n");
    put ("ld/trg", "CREATE TRIGGER ltr1 BEFORE INSERT ON lt2 EXECUTE REJECT;\n");
    put ("ld/obj", numbered ("%class [lt1] ([a] [b])", 3000, [] (int i)
    {
      return std::to_string (i) + " 'v" + std::to_string (i) + "'";
    }) + numbered ("%class [lt2] ([a] [c] [d])", 1500, [] (int i)
    {
      return std::to_string (i) + " date '2020-01-02' 'x" + std::to_string (i) + "'";
    }));
    put ("ld/obj-table", "11 'p'\n12 'q'\n");
    put ("ld/obj-arg", "%class [lt3] ([a] [b])\n21 'r'\n");
  }

  // The classes of ld/sch, made by a load.
  void load_schema ()
  {
    make_load_files ();
    ASSERT_EQ (R ().run ({"cubrid", "loaddb", "-C", "-u", "dba", "-s", L ("sch"), DB ()}, "", 58, cwd ()).status, 0);
    fs::remove (cwd () / (DB () + "_loaddb.log"));
  }

  // ---- unloaddb

  std::string U (const std::string &name)
  {
    return P ("ul/" + name);
  }

  std::string md5 (const std::string &bytes)
  {
    return R ().run ({"md5sum"}, bytes).output.substr (0, 12);
  }

  std::string mode_of (const fs::path &file)
  {
    struct stat st;
    char text[16] = "?";
    if (stat (file.c_str (), &st) == 0)
      {
	snprintf (text, sizeof (text), "%o", (unsigned) (st.st_mode & 07777));
      }
    return text;
  }

  // What differs from run to run in an unloaded file: the log's LSA, the salt of a password.
  std::string masked (const std::string &text)
  {
    static const std::regex salt ("(set_password_encoded[a-z0-9_]*\\]\\(')[^']*");
    std::string all;
    for (const auto &line : lines (text))
      {
	all += (line.rfind ("LSA : ", 0) == 0 ? std::string ("LSA : N N") : std::regex_replace (line, salt, "$1HEX")) + "\n";
      }
    return all;
  }

  std::string sorted_lines (const std::string &text)
  {
    auto all = lines (text);
    std::sort (all.begin (), all.end ());
    std::string joined;
    for (const auto &line : all)
      {
	joined += line + "\n";
      }
    return joined;
  }

  bool is_objects (const std::string &file)
  {
    return file.find ("_objects") != std::string::npos;
  }

  // The files an unload wrote: each with the checksum of its bytes and of its sorted lines (the rows
  // of a class may come in another order), its size and mode, and the text of the small ones.
  // binary: 1 = an object file of rows that are not lines (its size), 2 = compressed (its mode only).
  void unloaded (const std::string &name, const fs::path &dir, int binary = 0)
  {
    files (name, dir);
    std::vector<std::string> names;
    if (fs::exists (dir))
      {
	for (const auto &entry : fs::directory_iterator (dir))
	  {
	    names.push_back (entry.path ().filename ().string ());
	  }
      }
    std::sort (names.begin (), names.end ());
    std::string sums, text;
    for (const auto &f : names)
      {
	const std::string shown = f.rfind (T (), 0) == 0 ? "DB" + f.substr (T ().size ()) : f;
	const std::string raw = read_file (dir / f);
	if (is_objects (f) && binary != 0)
	  {
	    sums += shown + ": " + (binary == 1 ? "bytes " + std::to_string (raw.size ()) + " " : "") + "mode " + mode_of (
			    dir / f) + "\n";
	    continue;
	  }
	const std::string bytes = masked (raw);
	sums += shown + ": " + (is_objects (f) ? "" : md5 (bytes) + " ") + "sorted " + md5 (sorted_lines (bytes)) + " bytes "
		+ std::to_string (bytes.size ()) + " mode " + mode_of (dir / f) + "\n";
	if (!is_objects (f) && f.find (".bin") == std::string::npos && raw.size () < 20000)
	  {
	    for (const auto &line : lines (bytes))
	      {
		if (line.find_first_not_of (' ') != std::string::npos)
		  {
		    text += shown + ": " + line + "\n";
		  }
	      }
	  }
      }
    golden::compare (SUITE, name + ".sums", sums);
    golden::compare (SUITE, name + ".text", text);
  }

  void ul (const std::string &name, const std::vector<std::string> &args, int binary = 0)
  {
    fs::create_directories (U (name));
    tool (name, plus ({"cubrid", "unloaddb", "-C", "-O", U (name)}, args));
    unloaded (name, U (name), binary);
  }

  void make_unload_tables ()
  {
    const auto made = R ().run ({"csql", "-u", "dba", "-i",
				 (fs::path (env_or ("FOLD_TEST_SOURCE_DIR", "")) / "sql" / "util_load_unload_tables.sql").string (), DB ()});
    ASSERT_EQ (made.status, 0) << made.output;
    ASSERT_EQ (lower (made.output).find ("error"), std::string::npos) << made.output;
    put ("ul/classes", "dba.ut1\ndba.ut3\n");
    put ("ul/classes2", "dba.ut2\n");
    put ("ul/classes-bad", "dba.nosuch\n");
    put ("ul/classes-empty", "");
  }

  // A class of 240,000 rows (43 MB unloaded): an unload of it runs long enough to be stopped in the middle.
  void make_big_table ()
  {
    sql ("CREATE TABLE ut5 (a INT, b VARCHAR(200))");
    for (int i = 0; i < 4; i++)
      {
	sql ("INSERT INTO ut5 SELECT ROWNUM, 'row' || ROWNUM || REPEAT('x', 150) FROM db_class a, db_class b, db_class c LIMIT 60000");
      }
  }

  const uintmax_t WHOLE_OBJECTS = 40 * 1000 * 1000;	// below this, the object file of the big class is not whole

  // Waits until the unload has written 5 MB of the file.
  void midway (const fs::path &file)
  {
    for (int i = 0; i < 400; i++)
      {
	std::error_code ec;
	if (fs::exists (file) && fs::file_size (file, ec) > 5000000)
	  {
	    return;
	  }
	usleep (20 * 1000);
      }
    ADD_FAILURE () << file << " did not grow";
  }

  std::string part_or_whole (const fs::path &file)
  {
    return fs::exists (file) && fs::file_size (file) < WHOLE_OBJECTS ? "partial" : "whole";
  }

  // The extractor and writer threads of an unload the server still has (it names them).
  int unload_threads_left ()
  {
    int count = 0;
    const fs::path tasks = "/proc/" + std::to_string (R ().server_pid ()) + "/task";
    if (fs::exists (tasks))
      {
	for (const auto &entry : fs::directory_iterator (tasks))
	  {
	    count += read_file (entry.path () / "comm").rfind ("unload_", 0) == 0;
	  }
      }
    return count;
  }

  int scratch_files ()
  {
    int count = 0;
    for (const fs::path &dir :
	 {
		 fs::path ("/tmp"), tmp ()
	 })
      {
	if (fs::exists (dir))
	  {
	    for (const auto &entry : fs::directory_iterator (dir))
	      {
		count += entry.path ().filename ().string ().find ("fhash_") != std::string::npos;
	      }
	  }
      }
    return count;
  }

  std::string all_objects_sorted (const std::vector<fs::path> &dirs, size_t &line_count)
  {
    std::string all;
    for (const auto &dir : dirs)
      {
	for (const auto &entry : fs::directory_iterator (dir))
	  {
	    if (is_objects (entry.path ().filename ().string ()))
	      {
		all += read_file (entry.path ());
	      }
	  }
      }
    line_count = lines (all).size ();
    return md5 (sorted_lines (all));
  }
}

class FoldUtilLoad : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      fs::create_directories (cwd ());
      make_tables ();
    }
};

// ---- compactdb

TEST_F (FoldUtilLoad, Compactdb)
{
  const std::vector<std::string> c = {"cubrid", "compactdb", "-C"};
  tool ("cmp1", plus (c, {DB ()}));
  error_log ("cmp1", "compactdb");
  tool ("cmp2", plus (c, {"-v", DB ()}));
  tool ("cmp3", plus (c, {"-v", DB (), "dba.t1", "dba.t2"}));
  tool ("cmp4", plus (c, {"-v", DB (), "dba.nosuch", "u1.t3", "dba.v1", "dba.db_class"}));
  tool ("cmp4b", plus (c, {"-v", DB (), "t1"}));
  tool ("cmp5", plus (c, {DB (), "bad name"}));
  put ("classes.txt", "dba.t1\ndba.t2\n");
  put ("classes-blank.txt", "dba.t1\n\ndba.t2\n");
  put ("classes-empty.txt", "");
  put ("classes-bad.txt", "dba.t1\nbad name\n");
  put ("classes-nosuch.txt", "dba.nosuch\n  dba.t2  \n");
  tool ("cmp6", plus (c, {"-v", "-i", P ("classes.txt"), DB ()}));
  tool ("cmp7", plus (c, {"-v", "-i", P ("nofile.txt"), DB ()}));
  tool ("cmp8", plus (c, {"-v", "-i", P ("classes-empty.txt"), DB ()}));
  tool ("cmp9", plus (c, {"-v", "-i", P ("classes-blank.txt"), DB ()}));
  tool ("cmp10", plus (c, {"-v", "-i", P ("classes-bad.txt"), DB ()}));
  tool ("cmp11", plus (c, {"-v", "-i", P ("classes-nosuch.txt"), DB ()}));
  tool ("cmp12", plus (c, {"-i", P ("classes.txt"), DB (), "dba.t1"}));
  tool ("cmp13", c);
  const std::vector<std::vector<std::string>> options =
  {
    {"-p", "0"}, {"-p", "21"}, {"-p", "5"}, {"--instance-lock-timeout", "0"}, {"--instance-lock-timeout", "11"},
    {"--instance-lock-timeout", "5"}, {"--class-lock-timeout", "0"}, {"--class-lock-timeout", "11"},
    {"--class-lock-timeout", "5"}, {"-p", "x"}
  };
  for (const auto &o : options)
    {
      tool ("cmp14" + o[0] + o[1], plus (plus (plus (c, {"-v"}), o), {DB (), "dba.t1"}));
    }
  // old representations and deleted rows to compact
  sql ("ALTER TABLE t2 ADD COLUMN c INT");
  sql ("DELETE FROM t2 WHERE a > 100");
  sql ("UPDATE t2 SET c = 1 WHERE a < 50");
  tool ("cmp15", plus (c, {"-v", DB (), "dba.t2"}));
  tool ("cmp16", plus (c, {"-v", "-d", DB (), "dba.t2"}));
  rows ("cmp16", "SELECT COUNT(*), SUM(a), SUM(c) FROM t2");
  tool ("cmp17", plus (c, {"-v", "--standby", DB (), "dba.t1"}));
  tool ("cmp-err1", plus (c, {"nodb_u2"}));
  tool ("cmp-err2", plus (c, {DB () + "@localhost", "dba.t1"}));
}

// A class another transaction holds: the compaction waits for the lock's timeout; a second
// compactdb runs meanwhile.
TEST_F (FoldUtilLoad, CompactdbWhileClassIsLocked)
{
  holder held ("ALTER TABLE t1 ADD COLUMN z INT");
  std::string file;
  const pid_t waiting = start ({"cub_admin", "compactdb", "-v", "--class-lock-timeout", "4", DB (), "dba.t1"}, file);
  ASSERT_GT (waiting, 0);
  sleep (1);
  tool ("cmp18", {"cubrid", "compactdb", "-C", "-v", DB (), "dba.t2"});
  compare_run ("cmp18a", file, root::wait (waiting));
}

TEST_F (FoldUtilLoad, CompactdbDbaPassword)
{
  sql ("ALTER USER dba PASSWORD 'u2pw'");
  tool ("cmp-pw-none", {"cubrid", "compactdb", "-C", DB (), "dba.t1"});
  tool ("cmp-pw-good", {"cubrid", "compactdb", "-C", "--dba-password=u2pw", DB (), "dba.t1"});
  tool ("cmp-pw-bad", {"cubrid", "compactdb", "-C", "--dba-password=wrong", DB (), "dba.t1"});
  sql ("ALTER USER dba PASSWORD ''", "u2pw");
}

// The tool is interrupted, then killed, while its compaction waits for a lock: the server's work
// ends with it, and the next compaction runs.
TEST_F (FoldUtilLoad, CompactdbToolInterruptedAndKilled)
{
  {
    holder held ("ALTER TABLE t1 ADD COLUMN y INT");
    std::string file;
    const pid_t waiting = start ({"cub_admin", "compactdb", "-v", "--class-lock-timeout", "10", DB (), "dba.t1"}, file);
    ASSERT_GT (waiting, 0);
    sleep (2);
    kill (waiting, SIGINT);
    compare_run ("cmp19", file, root::wait (waiting));
    sleep (3);
    who_is_connected ("cmp19-after");
    tool ("cmp19b", {"cubrid", "compactdb", "-C", "-v", DB (), "dba.t2"});
  }
  {
    holder held ("ALTER TABLE t1 ADD COLUMN x INT");
    std::string file;
    const pid_t waiting = start ({"cub_admin", "compactdb", "-v", "--class-lock-timeout", "10", DB (), "dba.t1"}, file);
    ASSERT_GT (waiting, 0);
    sleep (2);
    expect_thin (waiting);
    kill (waiting, SIGKILL);
    root::wait (waiting);
    sleep (3);
    who_is_connected ("cmp20-killed");
  }
  sleep (6);
  who_is_connected ("cmp20-after");
  tool ("cmp21", {"cubrid", "compactdb", "-C", "-v", DB (), "dba.t1"});
  rows ("cmp21", "SELECT COUNT(*), SUM(a) FROM t1");
}

// ---- loaddb

TEST_F (FoldUtilLoad, Loaddb)
{
  make_load_files ();
  const std::string db = T ();
  ld ("ld1", {"-u", "dba", "-s", L ("sch"), "-i", L ("idx"), "-d", L ("obj"), "--trigger-file", L ("trg"), db});
  error_log ("ld1", "loaddb");
  rows ("ld1", "SELECT COUNT(*), SUM(a) FROM lt1 UNION ALL SELECT COUNT(*), SUM(a) FROM lt2");
  rows ("ld1-index", "SELECT class_name, index_name FROM db_index WHERE class_name LIKE 'lt%' ORDER BY 1, 2");
  rows ("ld1-more", "SELECT COUNT(*) FROM db_trigger; SELECT current_val FROM db_serial WHERE name = 'ls1'");
  sql ("DELETE FROM lt1; DELETE FROM lt2 WHERE a < 0");
  sql ("DROP TRIGGER ltr1");
  ld ("ld2", {"-u", "dba", "-v", "-c", "1000", "-d", L ("obj"), db});
  rows ("ld2", "SELECT COUNT(*), SUM(a) FROM lt1 UNION ALL SELECT COUNT(*), SUM(a) FROM lt2");
  ld ("ld3", {"-d", L ("obj"), db});	// no user: PUBLIC
  ld ("ld4", {"-u", "u1", "-d", L ("obj"), db});	// a user without the right to insert
  put ("ld/obj-u1", "%class [t3] ([a])\n7\n8\n");
  ld ("ld5", {"-u", "u1", "-d", L ("obj-u1"), db});
  rows ("ld5", "SELECT COUNT(*), SUM(a) FROM u1.t3");
  ld ("ld6", {"-u", "dba", "--table", "lt3", "-d", L ("obj-table"), db});
  rows ("ld6", "SELECT COUNT(*), SUM(a) FROM lt3");
  ld ("ld7", {"-u", "dba", "--table", "nosuch", "-d", L ("obj-table"), db});
  ld ("ld8", {"-u", "dba", db, L ("obj-table")});	// the object file as an argument: no class line
  ld ("ld9", {"-u", "dba", db, L ("obj-arg")});
  rows ("ld9", "SELECT COUNT(*), SUM(a) FROM lt3");
  // errors in the object file: a line that does not parse, a key twice, an unknown class and attribute
  put ("ld/obj-syntax", "%class [lt3] ([a] [b])\n31 's'\n32 's' extra 'x\n33 't'\n");
  ld ("ld10", {"-u", "dba", "-d", L ("obj-syntax"), db});
  rows ("ld10", "SELECT COUNT(*), SUM(a) FROM lt3");
  put ("ld/obj-dup", "%class [lt1] ([a] [b])\n5001 'k'\n5001 'k'\n5002 'k'\n");
  ld ("ld11", {"-u", "dba", "-d", L ("obj-dup"), db});
  rows ("ld11", "SELECT COUNT(*) FROM lt1 WHERE a > 5000");
  put ("ld/errctl", "-670\n");
  ld ("ld12", {"-u", "dba", "-e", L ("errctl"), "-d", L ("obj-dup"), db});
  rows ("ld12", "SELECT COUNT(*) FROM lt1 WHERE a > 5000");
  ld ("ld13", {"-u", "dba", "-e", L ("nofile"), "-d", L ("obj-dup"), db});
  put ("ld/obj-noclass", "%class [nosuch] ([a])\n1\n");
  put ("ld/obj-noattr", "%class [lt3] ([a] [zz])\n1 2\n");
  ld ("ld14", {"-u", "dba", "-d", L ("obj-noclass"), db});
  ld ("ld15", {"-u", "dba", "-d", L ("obj-noattr"), db});
  ld ("ld16", {"-u", "dba", "--data-file-check-only", "-d", L ("obj-syntax"), db});
  ld ("ld17", {"-u", "dba", "--data-file-check-only", "-d", L ("obj"), db});
  ld ("ld18", {"-u", "dba", "--load-only", "-d", L ("obj-arg"), db});
  ld ("ld19", {"-u", "dba", "--load-only", "--data-file-check-only", "-d", L ("obj-arg"), db});
  ld ("ld20", {"-u", "dba", "--data-file-check-only", "-e", L ("errctl"), "-d", L ("obj-arg"), db});
  // files that are not there
  ld ("ld21", {"-u", "dba", "-d", L ("nofile"), db});
  ld ("ld22", {"-u", "dba", "-s", L ("nofile"), "-d", L ("obj-arg"), db});
  ld ("ld23", {"-u", "dba", "-i", L ("nofile"), "-d", L ("obj-arg"), db});
  ld ("ld24", {"-u", "dba", "--trigger-file", L ("nofile"), "-d", L ("obj-arg"), db});
  ld ("ld25", {"-u", "dba", "--ignore-class-file", L ("nofile"), "-d", L ("obj-arg"), db});
  ld ("ld26", {"-u", "dba", "--schema-file-list", L ("nofile"), db});
  // the classes to skip; a list of schema files, the files beside it
  put ("ld/ignore", "lt2\n");
  sql ("DELETE FROM lt1");
  ld ("ld27", {"-u", "dba", "-v", "--ignore-class-file", L ("ignore"), "-d", L ("obj"), db});
  rows ("ld27", "SELECT COUNT(*) FROM lt1 UNION ALL SELECT COUNT(*) FROM lt2");
  put ("ld/sch-a", "CREATE TABLE lt4 (a INT);\n");
  put ("ld/sch-b", "CREATE TABLE lt5 (a INT);\nCREATE VIEW lv5 AS SELECT * FROM lt5;\n");
  put ("ld/schlist", "sch-a\n\nsch-b\n");
  put ("ld/schlist-bad", "sch-a\nsch-none\n");
  put ("ld/schlist-empty", "");
  ld ("ld28", {"-u", "dba", "-v", "--schema-file-list", L ("schlist"), db});
  rows ("ld28", "SELECT class_name FROM db_class WHERE class_name IN ('lt4', 'lt5', 'lv5') ORDER BY 1");
  ld ("ld29", {"-u", "dba", "--schema-file-list", L ("schlist-bad"), db});
  ld ("ld30", {"-u", "dba", "--schema-file-list", L ("schlist-empty"), db});
  ld ("ld31", {"-u", "dba", "--schema-file-list", L ("schlist"), "-s", L ("sch"), db});
  // a schema file that fails at a line, and the restart from that line
  put ("ld/sch-err", "CREATE TABLE lt6 (a INT);\nCREATE TABLE lt6 (a INT);\nCREATE TABLE lt7 (a INT);\n");
  ld ("ld32", {"-u", "dba", "-v", "-s", L ("sch-err"), db});
  ld ("ld33", {"-u", "dba", "-v", "-s", L ("sch-err") + ":3", db});
  rows ("ld33", "SELECT class_name FROM db_class WHERE class_name IN ('lt6', 'lt7') ORDER BY 1");
  ld ("ld34", {"-u", "dba", "-s", L ("sch-err") + ":9", db});
  put ("ld/idx-err", "CREATE INDEX li3 ON lt3 (a);\nCREATE INDEX li3 ON lt3 (a);\n");
  ld ("ld35", {"-u", "dba", "-v", "-i", L ("idx-err"), db});
  put ("ld/trg-err", "CREATE TRIGGER ltr2 BEFORE INSERT ON nosuch EXECUTE REJECT;\n");
  ld ("ld36", {"-u", "dba", "-i", L ("idx"), "--trigger-file", L ("trg-err"), db});
  // the options of a load
  sql ("DELETE FROM lt1; DELETE FROM lt2");
  ld ("ld37", {"-u", "dba", "--no-statistics", "--no-oid", "--estimated-size", "1000", "-c", "500", "-d", L ("obj"), db});
  rows ("ld37", "SELECT COUNT(*) FROM lt1 UNION ALL SELECT COUNT(*) FROM lt2");
  sql ("DELETE FROM lt1; DELETE FROM lt2");
  ld ("ld38", {"-u", "dba", "--no-logging", "-d", L ("obj"), db});
  rows ("ld38", "SELECT COUNT(*) FROM lt1 UNION ALL SELECT COUNT(*) FROM lt2");
  sql ("DROP INDEX li1 ON lt1; DROP INDEX li2 ON lt2");
  ld ("ld39", {"-u", "dba", "-v", "--no-logging-index", "-i", L ("idx"), db});
  rows ("ld39", "SELECT COUNT(*) FROM lt1 WHERE b > 'v2'");
  put ("ld/sch-cmp", "CREATE TABLE lt8 (a INT, b INT);\n");
  ld ("ld40", {"-u", "dba", "--compare-storage-order", "-s", L ("sch-cmp"), db});
  put ("ld/sch-nous", "CREATE TABLE lt9 (a INT);\n");
  put ("ld/obj-nous", "%class [lt9] ([a])\n1\n");
  ld ("ld41", {"-u", "dba", "--no-user-specified-name", "-v", "-s", L ("sch-nous"), "-d", L ("obj-nous"), db});
  rows ("ld41", "SELECT COUNT(*) FROM lt9");
  ld ("ld42", {"-u", "dba", "-c", "0", "-d", L ("obj-arg"), db});
  ld ("ld43", {"-u", "dba", "-c", "x", "-d", L ("obj-arg"), db});
  tool ("ld44", {"cubrid", "loaddb", "-C"});
  tool ("ld45", {"cubrid", "loaddb", "-C", "-u", "dba", db});
  ld ("ld46", {"-u", "dba", "-d", L ("obj-arg"), db, L ("obj-table")});
  ld ("ld47", {"-u", "nosuch", "-d", L ("obj-arg"), db});
  // a long line, and a file without a last new line
  put ("ld/obj-long", "%class [lt2] ([a] [c] [d])\n9001 date '2020-01-02' '" + std::string (3500,
       'z') + "'\n9002 date '2020-01-02' 'e'");
  ld ("ld48", {"-u", "dba", "-d", L ("obj-long"), db});
  rows ("ld48", "SELECT a, LENGTH(d) FROM lt2 WHERE a > 9000 ORDER BY a");
  // an empty object file: no class, no row, no statistics to update
  put ("ld/obj-empty", "");
  ld ("ld55", {"-u", "dba", "-d", L ("obj-empty"), db});
  // relative paths are the directory's the tool runs in, and the messages name the files as they were typed
  sql ("DELETE FROM lt3");
  tool_in ("ld53", tmp ("ld"), {"cubrid", "loaddb", "-C", "-u", "dba", "-v", "-s", "sch-err:3", "-i", "idx-err", "-d", "obj-arg",
				"--ignore-class-file", "ignore", "-e", "errctl", db
			       });
  load_log ("ld53", tmp ("ld"));
  tool_in ("ld54", tmp ("ld"), {"cubrid", "loaddb", "-C", "-u", "dba", "--schema-file-list", "schlist-bad", db});
  remove_load_log (tmp ("ld"));
  rows ("ld53", "SELECT COUNT(*), SUM(a) FROM lt3");
}

// A line of the object file that the split of the server's session rejects: its message reaches the tool's stderr
// and the tool's utility log, as the client that split the file printed it (#714)
TEST_F (FoldUtilLoad, LoaddbFileErrorReachesTool)
{
  sql ("CREATE TABLE lc1 (a INT)");
  put ("ld/obj-format", "%class [lc1] ([a])\n%format x\n1\n");
  ld ("ldc1", {"-u", "dba", "-d", L ("obj-format"), T ()});
  rows ("ldc1", "SELECT COUNT(*) FROM lc1");
}

TEST_F (FoldUtilLoad, LoaddbTwoAtOnce)
{
  sql ("CREATE TABLE lt4 (a INT); CREATE TABLE lt5 (a INT)");
  const auto numbers = [] (int i)
  {
    return std::to_string (i);
  };
  put ("ld/obj-big4", numbered ("%class [lt4] ([a])", 20000, numbers));
  put ("ld/obj-big5", numbered ("%class [lt5] ([a])", 20000, numbers));
  std::string file;
  const pid_t other = start ({"cub_admin", "loaddb", "-C", "-u", "dba", "-c", "1000", "-d", L ("obj-big4"), T ()}, file,
			     cwd () / "two");
  ASSERT_GT (other, 0);
  tool ("ld49", {"cubrid", "loaddb", "-C", "-u", "dba", "-c", "1000", "-d", L ("obj-big5"), T ()});
  compare_run ("ld49a", file, root::wait (other));
  rows ("ld49", "SELECT COUNT(*), SUM(a) FROM lt4 UNION ALL SELECT COUNT(*), SUM(a) FROM lt5");
}

// An index another session builds while a load builds one without logging is logged: the no-logging build is the
// load's alone (develop: the server takes the request from a loaddb client type alone, network_interface_sr.cpp
// sbtree_load_index), so the other build's pages go into the log as they do with no load running. The load's build
// is held after it registered (fault injection 300002, 20 s); the other session's build is measured by how far the
// log's append page moves.
TEST_F (FoldUtilLoad, LoaddbNoLoggingIndexLeavesOtherSessionsLogged)
{
  sql ("CREATE TABLE lt10 (a INT, b VARCHAR(64)); CREATE TABLE lt11 (a INT)");
  sql ("INSERT INTO lt10 SELECT ROWNUM, REPEAT ('x', 40) || ROWNUM FROM db_class a, db_class b, db_class c "
       "WHERE ROWNUM <= 60000; INSERT INTO lt11 SELECT ROWNUM FROM db_class a, db_class b WHERE ROWNUM <= 2000");
  const auto append_page = [] ()
  {
    const auto r = R ().run ({"csql", "-u", "dba", "-l", "-c", "SHOW LOG HEADER", DB ()});
    const auto found = matching_lines (r.output, ".*Current_append.*");
    EXPECT_EQ (found.size (), 1u) << r.output;
    if (found.empty ())
      {
	return -1L;
      }
    const std::string &line = found[0];
    const size_t open = line.find ('(');
    return open == std::string::npos ? -1L : std::stol (line.substr (open + 1));
  };
  const auto index_pages = [&append_page] (const std::string &statement)
  {
    const long before = append_page ();
    sql (statement);
    return append_page () - before;
  };

  const long logged = index_pages ("CREATE INDEX li10 ON lt10 (b)");
  sql ("DROP INDEX li10 ON lt10");
  ASSERT_GT (logged, 20) << "an index of 60000 keys moves the log by its pages";

  put ("ld/idx-nli", "CREATE INDEX li11 ON lt11 (a);\n");
  sql ("SET SYSTEM PARAMETERS 'fault_injection_ids=300002'");
  std::string file;
  const pid_t load = start ({"cub_admin", "loaddb", "-C", "-u", "dba", "--no-logging-index", "-i", L ("idx-nli"), T ()},
			    file, cwd () / "nli");
  ASSERT_GT (load, 0);
  // the load holds its schema lock on lt11 from the start of its build until it ends
  bool held = false;
  for (int i = 0; i < 100 && !held; i++)
    {
      const auto r = R ().run ({"csql", "-u", "dba", "-c", "SET LOCK TIMEOUT 0; SELECT COUNT(*) FROM lt11", DB ()});
      held = r.status != 0;
      if (!held)
	{
	  usleep (100 * 1000);
	}
    }
  ASSERT_TRUE (held) << "the load's index build did not start";
  sleep (1);
  const long during = index_pages ("CREATE INDEX li10 ON lt10 (b)");
  std::cout << "log pages of the index: " << logged << " alone, " << during << " during the load" << std::endl;
  EXPECT_GE (during * 2, logged) << "the other session's build wrote " << during << " log pages, " << logged
				 << " without a load: it was built without logging";
  sql ("SET SYSTEM PARAMETERS 'fault_injection_ids=0'");
  EXPECT_EQ (root::wait (load), 0) << read_file (file);
}

TEST_F (FoldUtilLoad, LoaddbDbaPasswordAndDatabaseNames)
{
  load_schema ();
  sql ("ALTER USER dba PASSWORD 'u2pw'");
  ld ("ld-pw-none", {"-u", "dba", "-d", L ("obj-arg"), T ()});
  ld ("ld-pw-good", {"-u", "dba", "-p", "u2pw", "-d", L ("obj-arg"), T ()});
  ld ("ld-pw-bad", {"-u", "dba", "-p", "wrong", "-d", L ("obj-arg"), T ()});
  sql ("ALTER USER dba PASSWORD ''", "u2pw");
  ld ("ld-err1", {"-u", "dba", "-d", L ("obj-arg"), T ("nodb_u2")});
  if (!REMOTE)
    {
      ld ("ld-err2", {"-u", "dba", "-d", L ("obj-arg"), DB () + "@localhost"});
    }
}

// The tool is interrupted, then killed, in the middle of a load: what was committed stays, the
// session ends, and the next load runs.
TEST_F (FoldUtilLoad, LoaddbToolInterruptedAndKilled)
{
  load_schema ();
  sql ("CREATE TABLE lt8 (a INT, b INT)");
  std::string huge = "%class [lt8] ([a] [b])\n";
  huge.reserve (48 * 1000 * 1000);
  for (int i = 1; i <= 3000000; i++)
    {
      const std::string n = std::to_string (i);
      huge += n + " " + n + "\n";
    }
  put ("ld/obj-huge", huge);
  std::string file;
  pid_t loading = start ({"cub_admin", "loaddb", "-C", "-u", "dba", "-c", "1000", "-d", L ("obj-huge"), T ()}, file);
  ASSERT_GT (loading, 0);
  sleep (2);
  kill (loading, SIGINT);
  const int interrupted = root::wait (loading);
  // a load thread that was in the middle of a batch says "Has been interrupted" too: by the moment, not every run
  std::string errors;
  for (const auto &line : lines (read_file (file + ".err")))
    {
      errors += line.find ("Has been interrupted") == std::string::npos ? line + "\n" : "";
    }
  golden::compare (SUITE, "ld50.out", golden::normalize (R (), read_file (file)));
  golden::compare (SUITE, "ld50.err", golden::normalize (R (), errors));
  fact ("ld50.rc", std::to_string (interrupted));
  sleep (3);
  who_is_connected ("ld50-after");
  rows ("ld50", "SELECT CASE WHEN COUNT(*) BETWEEN 1 AND 2999999 THEN 'some' ELSE 'all or none' END FROM lt8");

  loading = start ({"cub_admin", "loaddb", "-C", "-u", "dba", "-c", "1000", "-d", L ("obj-huge"), T ()}, file);
  ASSERT_GT (loading, 0);
  sleep (2);
  expect_thin (loading);
  kill (loading, SIGKILL);
  root::wait (loading);
  sleep (5);
  who_is_connected ("ld51-after");
  remove_load_log (cwd ());
  ld ("ld52", {"-u", "dba", "-d", L ("obj-arg"), T ()});
}

// ---- unloaddb

class FoldUtilUnload : public FoldUtilLoad
{
  protected:
    static void SetUpTestSuite ()
    {
      FoldUtilLoad::SetUpTestSuite ();
      make_unload_tables ();
    }
};

TEST_F (FoldUtilUnload, Unloaddb)
{
  const std::string db = T ();
  ul ("ul1", {db});
  error_log ("ul1", "unloaddb");
  ul ("ul2", {"-s", db});
  ul ("ul3", {"-d", db});
  ul ("ul4", {"-v", db});
  ul ("ul5", {"-i", U ("classes"), db});
  ul ("ul6", {"-i", U ("classes"), "--input-class-only", db});
  ul ("ul7", {"-i", U ("classes2"), "--include-reference", db});
  ul ("ul8", {"-i", U ("classes2"), "--input-class-only", "--include-reference", db});
  ul ("ul9", {"-i", U ("classes-bad"), db});
  ul ("ul10", {"-i", U ("classes-empty"), db});
  ul ("ul11", {"-i", U ("nofile"), db});
  ul ("ul12", {"--datafile-per-class", db});
  ul ("ul13", {"--output-prefix", "pfx", db});
  ul ("ul14", {"--split-schema-files", db});
  ul ("ul15", {"-u", "u1", db});
  ul ("ul16", {"-u", "u1", "--as-dba", db});
  ul ("ul17", {"--as-dba", db});
  ul ("ul18", {"--keep-storage-order", "-s", db});
  ul ("ul19", {"--latest-image", "-d", db});
  ul ("ul20", {"--estimated-size", "100", "--cached-pages", "10", "-d", db});
  ul ("ul21", {"--cached-pages", "0", "-d", db});
  ul ("ul22", {"--hash-file", U ("hashfile"), "-d", db});
  fact ("ul22.hashfile", fs::exists (U ("hashfile")) ? "left" : "none");
  ul ("ul23", {"--use-string-buffer", "-1", db});
  ul ("ul24", {"--use-string-buffer", "4000", "--use-request-pages", "10", "-d", db});
  ul ("ul25", {"--use-request-pages", "2000", db});
  ul ("ul26", {"--data-format", "1", "-d", db}, 1);
  ul ("ul27", {"--data-format", "2", "-d", db}, 2);
  ul ("ul28", {"--data-format", "9", db});
  ul ("ul29", {"--sampling-test", "10", "-d", db});
  ul ("ul30", {"-v", "--enhanced-estimates", "-d", db});
  ul ("ul31", {"--thread-count", "200", db});
}

// Extractor threads, and fetchers that share the pages of a class on one snapshot (CBRD-28240, which replaced the
// processes of --process): the rows of a class come in any order.
TEST_F (FoldUtilUnload, UnloaddbByThreadsAndProcesses)
{
  const std::string db = T ();
  fs::create_directories (U ("ul32"));
  tool ("ul32", {"cubrid", "unloaddb", "-C", "-O", U ("ul32"), "--thread-count", "4", "-d", db});
  files ("ul32", U ("ul32"));
  std::string sorted;
  for (const auto &f :
       {
	       db + "_objects", db + "_unloaddb.log"
       })
    {
      if (fs::exists (fs::path (U ("ul32")) / f))
	{
	  const std::string bytes = masked (read_file (fs::path (U ("ul32")) / f));
	  sorted += "DB" + f.substr (db.size ()) + ": " + md5 (sorted_lines (bytes)) + " bytes "
		    + std::to_string (bytes.size ()) + "\n";
	}
    }
  golden::compare (SUITE, "ul32.sorted", sorted);

  fs::create_directories (U ("ul33"));
  tool ("ul33", {"cubrid", "unloaddb", "-C", "-O", U ("ul33"), "--thread-count", "32", "--fetcher-count", "2", "-d", db});
  files ("ul33", U ("ul33"));
  size_t count = 0;
  const std::string sum = all_objects_sorted ({U ("ul33")}, count);
  fact ("ul33.rows", sum + " lines " + std::to_string (count));
  ul ("ul34", {"--fetcher-count", "9", db});
  ul ("ul35", {"--fetcher-count", "x", db});
}

// Where the files go: the output path, the directory the tool runs in, relative paths, a directory
// that cannot be written, and the mode a new file takes.
// A hash file whose path cannot be made: the message reaches the tool's stderr, as the client that made the file
// printed it (#714)
TEST_F (FoldUtilUnload, UnloaddbHashFileErrorReachesTool)
{
  ul ("ulc1", {"--hash-file", U ("nodir/hf"), "-d", T ()});
}

TEST_F (FoldUtilUnload, UnloaddbPathsAndModes)
{
  const std::string db = T ();
  tool ("ul36", {"cubrid", "unloaddb", "-C", "-O", U ("nodir"), db});
  tool_in ("ul37", cwd () / "rel", {"cub_admin", "unloaddb", "-C", db});	// no output path: the directory it runs in
  unloaded ("ul37", cwd () / "rel");
  tool ("ul38", {"cubrid", "unloaddb", "-C"});
  tool ("ul39", {"cubrid", "unloaddb", "-C", db, "extra"});
  fs::create_directories (U ("ro"));
  chmod (U ("ro").c_str (), 0555);
  tool ("ul40", {"cubrid", "unloaddb", "-C", "-O", U ("ro"), db});
  chmod (U ("ro").c_str (), 0755);
  files ("ul40", U ("ro"));
  fs::create_directories (U ("rel/out"));
  fs::create_directories (U ("um"));
  put ("ul/rel/cls", "dba.ut2\n");
  tool_in ("ul41", U ("rel"), {"cubrid", "unloaddb", "-C", "-O", "out", "-i", "cls", "--input-class-only", "--hash-file", "hf", db});
  unloaded ("ul41", U ("rel/out"));
  files ("ul41-dir", U ("rel"));
  tool_in ("ul42", U ("rel"), {"cubrid", "unloaddb", "-C", "-O", "nodir", "-i", "nocls", db});
  const auto modes = []
  {
    std::map<std::string, int> counts;
    for (const auto &entry : fs::directory_iterator (U ("um")))
      {
	counts[mode_of (entry.path ())]++;
      }
    std::string all;
    for (const auto &m : counts)
      {
	all += std::to_string (m.second) + " " + m.first + " ";
      }
    return all;
  };
  const std::vector<std::string> masked_run = {"bash", "-c", "umask 027; exec \"$@\"", "bash", "cubrid", "unloaddb", "-C", "-O", U ("um")};
  tool_in ("ul43", cwd (), plus (masked_run, {"--datafile-per-class", "--split-schema-files", db}));
  fact ("ul43.modes", modes ());
  tool_in ("ul44", cwd (), plus (masked_run, {db}));
  fact ("ul44.modes", modes ());	// the files that were there keep their mode
}

// What was unloaded loads again: text, binary and compressed.
TEST_F (FoldUtilUnload, UnloadedDataLoadsAgain)
{
  const std::string db = T ();
  for (const std::string format :
       {"0", "1", "2"
       })
    {
      const std::string name = "ul-rt" + format;
      fs::create_directories (U ("rt" + format));
      tool (name + "-unload", {"cubrid", "unloaddb", "-C", "-O", U ("rt" + format), "--data-format", format, "-i", U ("classes"),
			       "--input-class-only", db
			      });
      sql ("DELETE FROM ut3; DELETE FROM ut2; DELETE FROM ut1");
      tool (name + "-load", {"cubrid", "loaddb", "-C", "-u", "dba", "-d", U ("rt" + format) + "/" + db + "_objects", db});
      remove_load_log (cwd ());
      rows (name,
	    "SELECT COUNT(*), SUM(a), SUM(LENGTH(b)) FROM ut3 UNION ALL SELECT COUNT(*), SUM(a), SUM(LENGTH(b)) FROM ut1");
      rows (name + "-values", "SELECT a, b, c, d, e, f, g, h, j, k, l FROM ut1 ORDER BY a");
    }
}

// A pipe of the shell (process substitution) as unloaddb's class list and as loaddb's schema file: /dev/fd/N names
// the tool's descriptor, which the server, another process, opens as the tool's (/proc/<pid>/fd/N), not as its own.
TEST_F (FoldUtilUnload, PipesOfTheShell)
{
  const std::string db = T ();
  const auto through_bash = [&db] (const std::string &pipe, std::vector<std::string> args)
  {
    args.insert (args.begin (), {"bash", "-c", "db=$1; shift; exec \"$@\" " + pipe + " \"$db\"", "bash", db});
    return R ().run (args, "", 58, cwd ());
  };

  // the same unload as of a list in a file
  put ("ul/classes-ut1", "dba.ut1\n");
  fs::create_directories (U ("pipe"));
  fs::create_directories (U ("file"));
  const auto from_file = R ().run ({"cubrid", "unloaddb", "-C", "-O", U ("file"), "-d", "--input-class-only", "-i",
				    U ("classes-ut1"), db}, "", 58, cwd ());
  ASSERT_EQ (from_file.status, 0) << from_file.output;
  const std::vector<std::string> unload = {"cubrid", "unloaddb", "-C", "-O", U ("pipe"), "-d", "--input-class-only"};
  const auto unloaded = through_bash ("-i <(echo dba.ut1)", unload);
  EXPECT_EQ (unloaded.status, 0) << unloaded.output;
  const std::string objects = read_file (fs::path (U ("pipe")) / (db + "_objects"));
  EXPECT_NE (objects.find ("%class [dba].[ut1]"), std::string::npos) << objects;
  EXPECT_EQ (objects, read_file (fs::path (U ("file")) / (db + "_objects")));

  // loaddb reads its schema file once, as develop's does: its statement runs
  const auto loaded = through_bash ("-s <(echo 'CREATE TABLE upipe (a INT);')", {"cubrid", "loaddb", "-C", "-u", "dba"});
  remove_load_log (cwd ());
  EXPECT_EQ (loaded.status, 0) << loaded.output;
  const std::string count = "SELECT COUNT(*) FROM db_class WHERE class_name = 'upipe'";
  const auto made = R ().run ({"csql", "-u", "dba", "-l", "-c", count, DB ()});
  EXPECT_NE (made.output.find ("count(*): 1"), std::string::npos) << loaded.output << made.output;
}

TEST_F (FoldUtilUnload, UnloaddbDbaPasswordAndDatabaseNames)
{
  const std::string db = T ();
  sql ("ALTER USER dba PASSWORD 'u2pw'");
  ul ("ul-pw-none", {"-s", db});
  ul ("ul-pw-good", {"-s", "-p", "u2pw", db});
  ul ("ul-pw-bad", {"-s", "-p", "wrong", db});
  ul ("ul-pw-user", {"-s", "-u", "u1", db});
  sql ("ALTER USER dba PASSWORD ''", "u2pw");
  ul ("ul-err1", {T ("nodb_u2")});
  if (!REMOTE)
    {
      ul ("ul-err2", {"-s", DB () + "@localhost"});
    }
  ul ("ul-user-bad", {"-u", "nosuch", db});
}

class FoldUtilUnloadBig : public FoldUtilUnload
{
  protected:
    static void SetUpTestSuite ()
    {
      FoldUtilUnload::SetUpTestSuite ();
      make_big_table ();
    }
};

// The tool is interrupted, then killed, in the middle of an unload: the session ends, no scratch
// file is left, and the next unload runs.
TEST_F (FoldUtilUnloadBig, UnloaddbToolInterruptedAndKilled)
{
  const std::string db = T ();
  const int scratch_before = scratch_files ();
  fs::create_directories (U ("int1"));
  fs::create_directories (U ("int2"));
  std::string file;
  pid_t unloading = start ({"cub_admin", "unloaddb", "-C", "-O", U ("int1"), "-d", db}, file);
  ASSERT_GT (unloading, 0);
  midway (fs::path (U ("int1")) / (db + "_objects"));
  kill (unloading, SIGINT);
  compare_run ("ul50", file, root::wait (unloading));
  files ("ul50", U ("int1"));
  fact ("ul50.objects", part_or_whole (fs::path (U ("int1")) / (db + "_objects")));
  sleep (3);
  who_is_connected ("ul50-after");

  unloading = start ({"cub_admin", "unloaddb", "-C", "-O", U ("int2"), "-d", db}, file);
  ASSERT_GT (unloading, 0);
  midway (fs::path (U ("int2")) / (db + "_objects"));
  expect_thin (unloading);
  kill (unloading, SIGKILL);
  root::wait (unloading);
  sleep (5);
  who_is_connected ("ul51-after");
  fact ("ul51.objects", part_or_whole (fs::path (U ("int2")) / (db + "_objects")));
  fact ("ul51.scratch", std::to_string (scratch_files () - scratch_before));
  ul ("ul52", {"-i", U ("classes2"), "--input-class-only", db});
}

// Extractor threads (--thread-count) on a large class: the sorted lines are compared, and the
// server keeps none of a run's threads.
TEST_F (FoldUtilUnloadBig, UnloaddbExtractorThreads)
{
  const std::string db = T ();
  ul ("ul60", {"--thread-count", "4", "-d", db});
  ul ("ul61", {"--thread-count", "4", "-d", db});
  fact ("ul61.threads", std::to_string (unload_threads_left ()));
}

TEST_F (FoldUtilUnloadBig, UnloaddbExtractorThreadsWithOptions)
{
  const std::string db = T ();
  ul ("ul62", {"--thread-count", "2", "--datafile-per-class", db});
  ul ("ul64", {"--thread-count", "8", "-i", U ("classes"), "--input-class-only", "-d", db});
  ul ("ul65", {"--thread-count", "1", "--use-request-pages", "3", "--use-string-buffer", "100", "-d", db});
}

TEST_F (FoldUtilUnloadBig, UnloaddbExtractorThreadsVerboseAndSampling)
{
  const std::string db = T ();
  fs::create_directories (U ("ul66"));
  std::string file;
  const pid_t verbose = start ({"cub_admin", "unloaddb", "-C", "-O", U ("ul66"), "--thread-count", "4", "-v", "-d", db},
			       file);
  ASSERT_GT (verbose, 0);
  fact ("ul66.rc", std::to_string (root::wait (verbose)));
  golden::compare (SUITE, "ul66.err", golden::normalize (R (), read_file (file + ".err")));
  fact ("ul66.gauge", matching_lines (read_file (file), ".*%.*").size () > 3 ? "some" : "none");
  unloaded ("ul66", U ("ul66"));
  fs::create_directories (U ("ul67"));
  tool ("ul67", {"cubrid", "unloaddb", "-C", "-O", U ("ul67"), "--thread-count", "4", "--sampling-test", "100", "-d", db});
  files ("ul67", U ("ul67"));
}

// Compressed blocks are cut where the threads' timing puts them: the file is compared by what it
// loads. Then fetchers with extractor threads.
TEST_F (FoldUtilUnloadBig, UnloaddbExtractorThreadsCompressedAndProcesses)
{
  const std::string db = T ();
  fs::create_directories (U ("ul63"));
  tool ("ul63", {"cubrid", "unloaddb", "-C", "-O", U ("ul63"), "--thread-count", "3", "--data-format", "2", "-i", U ("classes"),
		 "--input-class-only", "-d", db
		});
  files ("ul63", U ("ul63"));
  sql ("DELETE FROM ut3; DELETE FROM ut2; DELETE FROM ut1");
  tool ("ul63-load", {"cubrid", "loaddb", "-C", "-u", "dba", "-d", U ("ul63") + "/" + db + "_objects", db});
  remove_load_log (cwd ());
  rows ("ul63",
	"SELECT COUNT(*), SUM(a), SUM(LENGTH(b)) FROM ut3 UNION ALL SELECT COUNT(*), SUM(a), SUM(LENGTH(b)) FROM ut1");
  rows ("ul63-values", "SELECT a, b, c, d, e, f, g, h, j, k, l FROM ut1 ORDER BY a");

  fs::create_directories (U ("ul68"));
  tool ("ul68", {"cubrid", "unloaddb", "-C", "-O", U ("ul68"), "--thread-count", "32", "--fetcher-count", "2", "-d", db});
  size_t count = 0;
  const std::string sum = all_objects_sorted ({U ("ul68")}, count);
  fact ("ul68.rows", sum + " lines " + std::to_string (count));
}

// The tool is killed, then interrupted, in the middle of an unload with extractor threads, and an
// object file cannot be written while they run: the session and its threads end each time.
TEST_F (FoldUtilUnloadBig, UnloaddbExtractorThreadsStopped)
{
  const std::string db = T ();
  fs::create_directories (U ("int3"));
  fs::create_directories (U ("int4"));
  std::string file;
  pid_t unloading = start ({"cub_admin", "unloaddb", "-C", "-O", U ("int3"), "--thread-count", "4", "-d", db}, file);
  ASSERT_GT (unloading, 0);
  midway (fs::path (U ("int3")) / (db + "_objects"));
  kill (unloading, SIGKILL);
  root::wait (unloading);
  sleep (5);
  who_is_connected ("ul69-after");
  fact ("ul69.objects", part_or_whole (fs::path (U ("int3")) / (db + "_objects")));
  fact ("ul69.threads", std::to_string (unload_threads_left ()));

  unloading = start ({"cub_admin", "unloaddb", "-C", "-O", U ("int4"), "--thread-count", "4", "-d", db}, file);
  ASSERT_GT (unloading, 0);
  midway (fs::path (U ("int4")) / (db + "_objects"));
  kill (unloading, SIGINT);
  const int status = root::wait (unloading);
  sleep (3);
  who_is_connected ("ul70-after");
  compare_run ("ul70", file, status);
  fact ("ul70.threads", std::to_string (unload_threads_left ()));

  fs::create_directories (U ("full"));
  ASSERT_EQ (symlink ("/dev/full", (U ("full") + "/" + db + "_objects").c_str ()), 0);
  tool ("ul71", {"cubrid", "unloaddb", "-C", "-O", U ("full"), "--thread-count", "4", "-d", db});
  fact ("ul71.threads", std::to_string (unload_threads_left ()));
  ul ("ul72", {"--thread-count", "4", "-i", U ("classes2"), "--input-class-only", db});
}

// A tool of another host: a hash file whose path cannot be made, an output directory that is a file, and an
// object file the tool may not read.
TEST_F (FoldUtilUnload, RemoteToolFilesThatCannotBeUsed)
{
  ASSERT_TRUE (REMOTE) << "an item of the remote run (FOLD_TEST_REMOTE=1)";
  load_schema ();
  fs::create_directories (P ("x/h"));
  tool ("x3", {"cubrid", "unloaddb", "-C", "-O", P ("x/h"), "--hash-file", P ("x/nodir/hf"), "-d", T ()});
  files ("x3", P ("x/h"));
  put ("x/notdir", "");
  tool ("x4", {"cubrid", "unloaddb", "-C", "-O", P ("x/notdir"), T ()});
  put ("x/obj-noread", "%class [lt3] ([a] [b])\n41 'u'\n");
  chmod (P ("x/obj-noread").c_str (), 0);
  tool ("x5", {"cubrid", "loaddb", "-C", "-u", "dba", "-d", P ("x/obj-noread"), T ()});
  chmod (P ("x/obj-noread").c_str (), 0644);
  remove_load_log (cwd ());
  // what the runs left beside the server: nothing in the database's directory
  int strangers = 0;
  for (const auto &entry : fs::directory_iterator (R ().dir / "databases" / DB ()))
    {
      const std::string f = entry.path ().filename ().string ();
      strangers += f.rfind (DB (), 0) != 0 && f != "lobfile" && f != "java";
    }
  fact ("x.database-directory", std::to_string (strangers));
}

namespace
{
  // The transaction index of a utility's session, as tranlist shows it here; empty when there is none.
  std::string transaction_of (const std::string &utility)
  {
    for (const auto &line : lines (R ().run ({"cubrid", "tranlist", "-s", DB ()}).output))
      {
	if (line.find (utility) != std::string::npos)
	  {
	    const size_t from = line.find_first_not_of (' ');
	    return line.substr (from, line.find ('(') - from);
	  }
      }
    return "";
  }

  // The tool of another host is stopped (SIGSTOP) in the middle of its work, and its transaction is killed here:
  // the server's side ends without the tool, and the tool, continued, is told.
  void stopped_tool_is_killed (const std::string &name, pid_t tool_pid, const std::string &file,
			       const std::string &utility)
  {
    kill (tool_pid, SIGSTOP);
    sleep (2);
    const std::string index = transaction_of (utility);
    fact (name + ".tranlist", index.empty () ? "no" : "yes");
    tool (name + "k", {"cubrid", "killtran", "-i", index.empty () ? "9999" : index, "-f", DB ()});
    sleep (5);
    who_is_connected (name + "-stopped");
    kill (tool_pid, SIGCONT);
    compare_run (name, file, root::wait (tool_pid));
    sleep (2);
    who_is_connected (name + "-after");
  }
}

TEST_F (FoldUtilUnloadBig, RemoteUnloaddbStoppedAndKilledHere)
{
  ASSERT_TRUE (REMOTE) << "an item of the remote run (FOLD_TEST_REMOTE=1)";
  fs::create_directories (P ("x/stop"));
  const fs::path objects = fs::path (P ("x/stop")) / (T () + "_objects");
  std::string file;
  const pid_t unloading = start ({"cub_admin", "unloaddb", "-C", "-O", P ("x/stop"), "-d", T ()}, file);
  ASSERT_GT (unloading, 0);
  midway (objects);
  kill (unloading, SIGSTOP);
  sleep (2);
  const auto size = fs::file_size (objects);
  sleep (2);
  fact ("x1.objects-while-stopped", size == fs::file_size (objects) ? "still" : "grows");
  stopped_tool_is_killed ("x1", unloading, file, "unloaddb");
  fact ("x1.objects", part_or_whole (objects));
}

TEST_F (FoldUtilLoad, RemoteLoaddbStoppedAndKilledHere)
{
  ASSERT_TRUE (REMOTE) << "an item of the remote run (FOLD_TEST_REMOTE=1)";
  sql ("CREATE TABLE lt8 (a INT, b INT)");
  std::string huge = "%class [lt8] ([a] [b])\n";
  huge.reserve (48 * 1000 * 1000);
  for (int i = 1; i <= 3000000; i++)
    {
      const std::string n = std::to_string (i);
      huge += n + " " + n + "\n";
    }
  put ("ld/obj-huge", huge);
  std::string file;
  const pid_t loading = start ({"cub_admin", "loaddb", "-C", "-u", "dba", "-c", "1000", "-d", L ("obj-huge"), T ()},
			       file);
  ASSERT_GT (loading, 0);
  sleep (3);
  stopped_tool_is_killed ("x2", loading, file, "loaddb");
}

// The server stopped: the tools say so; standalone runs work on the files as before.
TEST_F (FoldUtilUnload, ServerDownAndStandalone)
{
  const std::string db = DB ();
  load_schema ();
  R ().stop_server ();
  tool ("cmp-down", {"cubrid", "compactdb", "-C", db});
  tool ("cmp-sa", {"cubrid", "compactdb", "-S", "-v", db, "dba.t1"});
  tool ("ld-down", {"cubrid", "loaddb", "-C", "-u", "dba", "-d", L ("obj-arg"), db});
  remove_load_log (cwd ());
  tool ("ld-sa", {"cubrid", "loaddb", "-S", "-u", "dba", "-d", L ("obj-arg"), db});
  fs::create_directories (U ("down"));
  fs::create_directories (U ("sa"));
  tool ("ul-down", {"cubrid", "unloaddb", "-C", "-O", U ("down"), db});
  tool ("ul-sa", {"cubrid", "unloaddb", "-S", "-O", U ("sa"), "-i", U ("classes2"), "--input-class-only", db});
  files ("ul-sa", U ("sa"));
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("futll", "parallelism=24\nmax_parallel_workers=100\n"
			     "stored_procedure=yes\nthread_worker_timeout_seconds=4\n"));
}
