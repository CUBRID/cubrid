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

// The crash block record: a fault of a session thread in the client half while it compiles a driver's statement
// writes a line for that statement into <log path>/<db>_crash_block before the server ends; a server booted with two
// lines of its build for a statement refuses it at prepare (or a whole execute_batch request) with
// ER_CRASH_BLOCKED_STATEMENT. A fault in the server half and a signal a user sends write no line; removing the lines
// and restarting lets the statement run again, and another build's lines do not count. The record is made by its
// first line and removed with its database. The faults are real: gdb
// stops the first thread that enters a function and sends it to address 0 (a segmentation fault of its own) or into
// abort (), or queues it a SIGABRT (a user's signal). The sessions are CCI connections.

#include "fold_test_cci.hpp"

#include <sys/resource.h>
#include <sys/wait.h>

#include <cstdint>

using namespace fold_test;

namespace
{
  const char *BROKER = "FUNIT";
  const int ER_CRASH_BLOCKED_STATEMENT = -1455;

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section (BROKER, 0, "MIN_NUM_APPL_SERVER=4\nMAX_NUM_APPL_SERVER=4\n");
  }

  fs::path record ()
  {
    return R ().dir / "databases" / R ().db / (R ().db + "_crash_block");
  }

  // A line is "<build> <hash> <time> <text>".
  std::vector<std::string> fields (const std::string &line)
  {
    std::vector<std::string> out;
    size_t at = 0;
    for (int i = 0; i < 3; i++)
      {
	const size_t space = line.find (' ', at);
	if (space == std::string::npos)
	  {
	    return {};
	  }
	out.push_back (line.substr (at, space - at));
	at = space + 1;
      }
    out.push_back (line.substr (at));
    return out;
  }

  // The lines of the record whose text starts with `text`.
  std::vector<std::string> lines_of (const std::string &text)
  {
    std::vector<std::string> out;
    for (const auto &line : lines (read_file (record ())))
      {
	const auto f = fields (line);
	if (f.size () == 4 && f[3].rfind (text, 0) == 0)
	  {
	    out.push_back (line);
	  }
      }
    return out;
  }

  // The build field this install writes: "<version>-<build type>", a space as '_' (cubrid_rel:
  // "CUBRID 11.5 (11.5.0.1234-abcdef0) (64bit optdebug build for Linux)").
  std::string own_build ()
  {
    const std::string rel = R ().run ({"cubrid_rel"}).output;
    std::smatch m;
    if (!std::regex_search (rel, m, std::regex ("\\(([^)]+)\\) \\([0-9]+bit (.+) build for")))
      {
	ADD_FAILURE () << rel;
	return "";
      }
    std::string build = m[1].str () + "-" + m[2].str ();
    for (auto &c : build)
      {
	c = c == ' ' ? '_' : c;
      }
    return build;
  }

  // FNV-1a over the statement's bytes, as the record keys a statement.
  std::string hash_of (const std::string &bytes)
  {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : bytes)
      {
	hash ^= c;
	hash *= 1099511628211ULL;
      }
    char text[17];
    snprintf (text, sizeof (text), "%016llx", (unsigned long long) hash);
    return text;
  }

  // An execute_batch request as the record keys it: each statement after its size (with its NUL), big-endian.
  std::string framed (const std::vector<std::string> &statements)
  {
    std::string bytes;
    for (const auto &s : statements)
      {
	const uint32_t size = (uint32_t) s.size () + 1;
	bytes += (char) (size >> 24);
	bytes += (char) (size >> 16);
	bytes += (char) (size >> 8);
	bytes += (char) size;
	bytes += s;
	bytes += '\0';
      }
    return bytes;
  }

  void append_record (const std::string &line)
  {
    std::ofstream (record (), std::ios::app) << line << "\n";
  }

  // gdb stops the first thread that enters `function` and does `then` to it, then detaches: "set $pc = 0" (a
  // segmentation fault of its own), "set $pc = abort" (its own abort ()), "queue-signal SIGABRT" (a SIGABRT as a
  // user's kill sends it). Returns gdb's pid; its output says ATTACHED once the breakpoint is set.
  pid_t gdb_at (const std::string &function, const std::string &then, std::string &out)
  {
    const pid_t gdb = R ().spawn ({"gdb", "-batch", "-nx", "-readnever", "-iex", "set sysroot /", "-p", std::to_string (R ().server_pid ()),
				   "-ex", "set pagination off", "-ex", "handle SIGUSR2 nostop noprint pass",
				   "-ex", "break " + function, "-ex", "echo ATTACHED\\n", "-ex", "continue",
				   "-ex", "info symbol $pc", "-ex", then, "-ex", "detach", "-ex", "quit"}, out, "", 120);
    for (int i = 0; i < 600 && read_file (out).find ("ATTACHED") == std::string::npos; i++)
      {
	usleep (100 * 1000);
      }
    EXPECT_NE (read_file (out).find ("ATTACHED"), std::string::npos) << read_file (out);
    return gdb;
  }

  // A child process whose session runs `statements` (one: prepare and execute; more: one execute_batch).
  pid_t client (const std::vector<std::string> &statements)
  {
    fflush (nullptr);
    const pid_t child = fork ();
    if (child == 0)
      {
	driver d;
	if (d.connect (R ().db, R ().broker_port))
	  {
	    if (statements.size () == 1)
	      {
		d.sql (statements[0]);
	      }
	    else
	      {
		std::vector<char *> texts;
		for (const auto &s : statements)
		  {
		    texts.push_back (const_cast<char *> (s.c_str ()));
		  }
		T_CCI_QUERY_RESULT *result = nullptr;
		T_CCI_ERROR error = {};
		cci_execute_batch (d.handle (), (int) texts.size (), texts.data (), &result, &error);
	      }
	  }
	_exit (0);
      }
    return child;
  }

  bool wait_dead (pid_t server)
  {
    for (int i = 0; i < 600 && kill (server, 0) == 0; i++)
      {
	usleep (100 * 1000);
      }
    return kill (server, 0) != 0;
  }

  void end_child (pid_t child)
  {
    kill (child, SIGKILL);
    waitpid (child, nullptr, 0);
  }

  // The server again (it boots and reads the record), registered with cub_master.
  void server_again ()
  {
    for (int i = 0; i < 60; i++)
      {
	if (R ().run ({"cubrid", "server", "status"}).output.find ("Server " + R ().db) != std::string::npos)
	  {
	    return;
	  }
	if (i % 10 == 0)
	  {
	    R ().run ({"cubrid", "server", "start", R ().db}, "", 120, fs::path (), R ().server_extra);
	  }
	usleep (500 * 1000);
      }
    ADD_FAILURE () << "no server after the crash";
  }

  void restart_server ()
  {
    R ().stop_broker ();
    R ().stop_server ();
    ASSERT_NO_FATAL_FAILURE (R ().start_server ());
    ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
  }

  // `statements` reach the server while gdb holds `function` and does `then`; the server dies of it.
  void crash_in (const std::string &function, const std::string &then, const std::vector<std::string> &statements)
  {
    const pid_t server = R ().server_pid ();
    std::string out;
    const pid_t gdb = gdb_at (function, then, out);
    const pid_t child = client (statements);
    EXPECT_TRUE (wait_dead (server)) << "the server did not die: " << read_file (out);
    end_child (child);
    waitpid (gdb, nullptr, 0);
    EXPECT_NE (read_file (out).find ("in section .text"), std::string::npos) << read_file (out);
    server_again ();
  }

  std::string server_error_logs ()
  {
    std::string text;
    const fs::path dir = R ().dir / "log" / "server";
    if (fs::exists (dir))
      {
	for (const auto &entry : fs::directory_iterator (dir))
	  {
	    text += entry.path ().extension () == ".err" ? read_file (entry.path ()) : "";
	  }
      }
    return text;
  }

  cci_outcome run (const std::string &statement)
  {
    driver d;
    cci_outcome o;
    if (!d.connect (R ().db, R ().broker_port))
      {
	o.code = -1;
	o.message = "no connection";
	return o;
      }
    return d.sql (statement);
  }

  cci_outcome run_batch (const std::vector<std::string> &statements)
  {
    driver d;
    cci_outcome o;
    if (!d.connect (R ().db, R ().broker_port))
      {
	o.code = -1;
	o.message = "no connection";
	return o;
      }
    std::vector<char *> texts;
    for (const auto &s : statements)
      {
	texts.push_back (const_cast<char *> (s.c_str ()));
      }
    T_CCI_QUERY_RESULT *result = nullptr;
    T_CCI_ERROR error = {};
    const int done = cci_execute_batch (d.handle (), (int) texts.size (), texts.data (), &result, &error);
    if (done < 0)
      {
	o.code = error.err_code != 0 ? error.err_code : done;
	o.message = error.err_msg;
      }
    if (result != nullptr)
      {
	cci_query_result_free (result, done < 0 ? 0 : done);
      }
    return o;
  }
}

class FoldCrashBlock : public ::testing::Test
{
};

// A segmentation fault of the thread that compiles the statement writes one line of this build for it: the hash of
// its bytes and its text. One line does not block it; a second line of this build does, from the next boot on, at
// prepare with ER_CRASH_BLOCKED_STATEMENT, written to the error log at the boot. The same statement with other bytes
// (a space more) and another statement run.
TEST_F (FoldCrashBlock, ClientHalfCrashBlocksAtSecondLine)
{
  const std::string statement = "SELECT 'r678-block' FROM db_root";
  ASSERT_NO_FATAL_FAILURE (crash_in ("db_compile_statement", "set $pc = 0", {statement}));
  const auto mine = lines_of (statement);
  ASSERT_EQ (mine.size (), 1u) << read_file (record ());
  const auto f = fields (mine[0]);
  EXPECT_EQ (f[0], own_build ());
  EXPECT_EQ (f[1], hash_of (statement));
  EXPECT_EQ (run (statement).value (), "r678-block");

  append_record (mine[0]);
  ASSERT_NO_FATAL_FAILURE (restart_server ());
  const cci_outcome refused = run (statement);
  EXPECT_EQ (refused.code, ER_CRASH_BLOCKED_STATEMENT) << refused.text ();
  EXPECT_NE (refused.message.find (hash_of (statement)), std::string::npos) << refused.text ();
  EXPECT_NE (refused.message.find (record ().string ()), std::string::npos) << refused.text ();
  EXPECT_EQ (run ("SELECT  'r678-block' FROM db_root").value (), "r678-block");
  EXPECT_EQ (run ("SELECT 'r678-other' FROM db_root").value (), "r678-other");
  EXPECT_NE (server_error_logs ().find ("(hash " + hash_of (statement) + ") is refused: it ended the server 2 times"),
	     std::string::npos);
}

// The thread's own abort () in the client half (an assertion of the compiler) is a fault of its own: one line.
TEST_F (FoldCrashBlock, OwnAbortInClientHalfIsRecorded)
{
  const std::string statement = "SELECT 'r678-abort' FROM db_root";
  ASSERT_NO_FATAL_FAILURE (crash_in ("db_compile_statement", "set $pc = abort", {statement}));
  EXPECT_EQ (lines_of (statement).size (), 1u) << read_file (record ());
}

// A segmentation fault in the server half of the statement (inside the request that executes it) writes no line.
TEST_F (FoldCrashBlock, ServerHalfCrashIsNotRecorded)
{
  const std::string statement = "SELECT 'r678-server' FROM db_root";
  ASSERT_NO_FATAL_FAILURE (crash_in ("xqmgr_execute_query", "set $pc = 0", {statement}));
  EXPECT_EQ (lines (read_file (record ())).size (), 0u) << read_file (record ());
}

// A SIGABRT a user sends, landing on the thread while it compiles the statement, writes no line. (A release server
// writes its crash callstack file and runs on; an optdebug server's abort handler ends it.)
TEST_F (FoldCrashBlock, UserSignalIsNotRecorded)
{
  const std::string statement = "SELECT 'r678-user' FROM db_root";
  const pid_t server = R ().server_pid ();
  std::string out;
  const pid_t gdb = gdb_at ("db_compile_statement", "queue-signal SIGABRT", out);
  const pid_t child = client ({statement});
  waitpid (gdb, nullptr, 0);
  for (int i = 0; i < 100 && waitpid (child, nullptr, WNOHANG) == 0 && kill (server, 0) == 0; i++)
    {
      usleep (100 * 1000);
    }
  end_child (child);
  if (kill (server, 0) != 0)
    {
      server_again ();
    }
  EXPECT_EQ (lines (read_file (record ())).size (), 0u) << read_file (record ()) << read_file (out);
}

// Two lines of this build block the statement; the operator removes them and restarts: it runs. Two lines of
// another build do not count.
TEST_F (FoldCrashBlock, RemovedLinesAndOtherBuildDoNotBlock)
{
  const std::string statement = "SELECT 'r678-unblock' FROM db_root";
  const std::string line = own_build () + " " + hash_of (statement) + " 1765000000 " + statement;
  append_record (line);
  append_record (line);
  ASSERT_NO_FATAL_FAILURE (restart_server ());
  EXPECT_EQ (run (statement).code, ER_CRASH_BLOCKED_STATEMENT);

  R ().stop_broker ();
  R ().stop_server ();
  const std::string other = "11.4.0.0001-0000000-release " + hash_of (statement) + " 1765000000 " + statement;
  std::ofstream (record (), std::ios::trunc) << other << "\n" << other << "\n";
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
  ASSERT_NO_FATAL_FAILURE (R ().start_broker (brokers (R ())));
  EXPECT_EQ (run (statement).value (), "r678-unblock");
}

// A fault while an execute_batch request compiles writes one line keyed by the whole request; with a second line
// the request is refused whole (no statement of it runs), and its statements run one by one.
TEST_F (FoldCrashBlock, BatchIsKeyedAndRefusedWhole)
{
  ASSERT_TRUE (run ("CREATE TABLE r678b (a INT)"));
  const std::vector<std::string> batch = {"INSERT INTO r678b VALUES (1)", "INSERT INTO r678b VALUES (2)"};
  ASSERT_NO_FATAL_FAILURE (crash_in ("db_compile_statement", "set $pc = 0", batch));
  const auto mine = lines_of (batch[0]);
  ASSERT_EQ (mine.size (), 1u) << read_file (record ());
  EXPECT_EQ (fields (mine[0])[1], hash_of (framed (batch)));

  append_record (mine[0]);
  ASSERT_NO_FATAL_FAILURE (restart_server ());
  const cci_outcome refused = run_batch (batch);
  EXPECT_EQ (refused.code, ER_CRASH_BLOCKED_STATEMENT) << refused.text ();
  EXPECT_EQ (run ("SELECT COUNT(*) FROM r678b").value (), "0");
  EXPECT_TRUE (run (batch[0]));
  EXPECT_EQ (run ("SELECT COUNT(*) FROM r678b").value (), "1");
}

// A server that boots without a record makes none (the log directory keeps its files); a record's lines go with
// the database: deletedb removes it, so a database created again under the name starts without them.
TEST_F (FoldCrashBlock, RecordIsMadeByTheFirstLineAndGoesWithTheDatabase)
{
  const std::string name = R ().db + "x";
  const fs::path file = R ().dir / "databases" / name / (name + "_crash_block");
  ASSERT_NO_FATAL_FAILURE (R ().add_database (name));
  EXPECT_FALSE (fs::exists (file));
  R ().stop_server_of (name);
  std::ofstream (file, std::ios::app) << own_build () << " " << hash_of ("SELECT 1") << " 0 SELECT 1\n";
  const auto deleted = R ().run ({"cubrid", "deletedb", name}, "", 120, R ().dir / "databases");
  ASSERT_EQ (deleted.status, 0) << deleted.output;
  EXPECT_FALSE (fs::exists (file));
}

int
main (int argc, char **argv)
{
  struct rlimit no_core = {0, 0};
  setrlimit (RLIMIT_CORE, &no_core);	// the tests kill the server: no core files
  server_environment::instance ().crashes_expected = true;
  return fold_test::run_all (argc, argv, new server_environment ("funit", root::SESSION_PARAMETERS, brokers));
}
