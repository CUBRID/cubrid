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

// Which sessions write the SQL log (SQL_LOG_USER, SQL_LOG_CLIENT_IP, and one session by the number of
// its SQL log file), and the SQL a dying server leaves in its crash callstack file: the statements
// in execution with their bind values and sessions, not an idle session's, and not a statement with
// a password. The sessions are CCI connections.

#include "fold_test_cci.hpp"

#include <sys/resource.h>
#include <sys/wait.h>

#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>

using namespace fold_test;

namespace
{
  const char *BROKER = "FUNIT";

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string broker_with (const std::string &more)
  {
    return R ().broker_section (BROKER, 0,
				"MIN_NUM_APPL_SERVER=8\nMAX_NUM_APPL_SERVER=8\nSLOW_LOG=OFF\nKEEP_CONNECTION=ON\n" + more);
  }

  std::string brokers (const root &)
  {
    return broker_with ("SQL_LOG=OFF\n");
  }

  // The broker again, with other lines in its section; the SQL log files of before are removed.
  void restart_broker (const std::string &more)
  {
    R ().stop_broker ();
    std::error_code ignored;
    fs::remove_all (R ().dir / "log" / "broker" / "sql_log", ignored);
    ASSERT_NO_FATAL_FAILURE (R ().start_broker (broker_with (more)));
  }

  std::string log_file (int index)
  {
    return read_file (R ().dir / "log" / "broker" / "sql_log" / ("funit_" + std::to_string (index) + ".sql.log"));
  }

  // In how many SQL log files the text is.
  int logged (const std::string &text)
  {
    int files = 0;
    const fs::path dir = R ().dir / "log" / "broker" / "sql_log";
    if (fs::exists (dir))
      {
	for (const auto &entry : fs::directory_iterator (dir))
	  {
	    files += entry.path ().filename ().string ().find (".sql.log") != std::string::npos
		     && read_file (entry.path ()).find (text) != std::string::npos;
	  }
      }
    return files;
  }

  // One connection of `user` that selects the marker and closes; the log is flushed at the close.
  void select_marker (const std::string &user, const std::string &marker)
  {
    driver d;
    ASSERT_TRUE (d.connect (R ().db, R ().broker_port, user, ""));
    ASSERT_EQ (d.sql ("SELECT '" + marker + "' FROM db_root").value (), marker);
    d.disconnect ();
    usleep (500 * 1000);
  }

  std::string changer (const std::vector<std::string> &args)
  {
    std::vector<std::string> all = {"broker_changer", BROKER};
    all.insert (all.end (), args.begin (), args.end ());
    return R ().run (all).output;
  }

  bool said_ok (const std::string &output)
  {
    return std::regex_search (output, std::regex ("(^|\n)OK(\n|$)"));
  }

  // A child process whose session of u1 is in SELECT SLEEP(?), ?, ?, ? with bind values of four types.
  pid_t sleeper_with_binds ()
  {
    fflush (nullptr);
    const pid_t child = fork ();
    if (child == 0)
      {
	std::string url = "cci:cubrid:127.0.0.1:" + std::to_string (R ().broker_port) + ":" + R ().db +
			  ":::?login_timeout=20000";
	std::string user = "u1", password, text = "bindtext-r677";
	T_CCI_ERROR error = {};
	const int handle = cci_connect_with_url_ex (url.data (), user.data (), password.data (), &error);
	const int request = handle < 0 ? -1 : cci_prepare (handle, "SELECT SLEEP(?), ?, ?, ? FROM db_root", 0, &error);
	double seconds = 60;
	int number = 4711;
	T_CCI_DATE moment = {};
	moment.yr = 2026;
	moment.mon = 12;
	moment.day = 9;
	moment.hh = 1;
	moment.mm = 2;
	moment.ss = 3;
	if (request < 0 || cci_bind_param (request, 1, CCI_A_TYPE_DOUBLE, &seconds, CCI_U_TYPE_DOUBLE, 0) < 0
	    || cci_bind_param (request, 2, CCI_A_TYPE_INT, &number, CCI_U_TYPE_INT, 0) < 0
	    || cci_bind_param (request, 3, CCI_A_TYPE_STR, &text[0], CCI_U_TYPE_STRING, 0) < 0
	    || cci_bind_param (request, 4, CCI_A_TYPE_DATE, &moment, CCI_U_TYPE_DATETIME, 0) < 0)
	  {
	    _exit (3);
	  }
	cci_execute (request, 0, 0, &error);
	_exit (0);
      }
    return child;
  }

  std::vector<fs::path> dumps ()
  {
    std::vector<fs::path> all;
    const fs::path dir = R ().dir / "log" / "coredump";
    if (fs::exists (dir))
      {
	for (const auto &entry : fs::directory_iterator (dir))
	  {
	    all.push_back (entry.path ());
	  }
      }
    return all;
  }

  // SIGABRT ends the server; what its crash callstack file holds. (A release server writes the file at the first
  // SIGABRT and runs on: a second one ends it.)
  // The thread goes on at address 0: a segmentation fault of its own, as a wild jump gives. (A SIGSEGV sent to
  // the thread is no fault: the handler returns into the statement.)
  bool fault_thread (pid_t thread)
  {
    int status = 0;
    struct user_regs_struct registers;
    if (ptrace (PTRACE_ATTACH, thread, nullptr, nullptr) != 0 || waitpid (thread, &status, __WALL) != thread
	|| ptrace (PTRACE_GETREGS, thread, nullptr, &registers) != 0)
      {
	return false;
      }
    registers.rip = 0;
    registers.orig_rax = (unsigned long long) -1;	// no restart of the system call it was in
    return ptrace (PTRACE_SETREGS, thread, nullptr, &registers) == 0
	   && ptrace (PTRACE_DETACH, thread, nullptr, nullptr) == 0;
  }

  // thread: the server's thread that faults (0: SIGABRT to the process).
  std::string dump_of_killed_server (pid_t thread = 0)
  {
    const pid_t server = R ().server_pid ();
    EXPECT_GT (server, 0);
    const auto send = [server, thread]
    {
      return thread > 0 ? (fault_thread (thread) ? 0 : -1) : kill (server, SIGABRT);
    };
    EXPECT_EQ (send (), 0) << strerror (errno);
    for (int i = 0; i < 600 && kill (server, 0) == 0; i++)
      {
	if (i == 75 && thread == 0)
	  {
	    send ();
	  }
	usleep (200 * 1000);
      }
    EXPECT_NE (kill (server, 0), 0) << "the server did not die";
    std::string text;
    for (const auto &file : dumps ())
      {
	text += read_file (file);
      }
    return text;
  }

  // The session thread of the server that is inside a statement: of the threads named "session", the one that
  // does not wait on its client's socket. 0 when there is not exactly one.
  pid_t thread_in_statement (std::string &seen)
  {
    std::vector<pid_t> found;
    const fs::path tasks = fs::path ("/proc") / std::to_string (R ().server_pid ()) / "task";
    for (const auto &entry : fs::directory_iterator (tasks))
      {
	if (read_file (entry.path () / "comm") != "session\n")
	  {
	    continue;
	  }
	const std::string call = read_file (entry.path () / "syscall");
	const long number = strtol (call.c_str (), nullptr, 10);
	seen += entry.path ().filename ().string () + ":" + std::to_string (number) + " ";
	// read, poll, recvfrom, recvmsg, epoll_wait, ppoll, epoll_pwait: an idle session waits for its next request
	if (number != SYS_read && number != SYS_poll && number != SYS_recvfrom && number != SYS_recvmsg
	    && number != SYS_epoll_wait
	    && number != SYS_ppoll && number != SYS_epoll_pwait)
	  {
	    found.push_back ((pid_t) std::stoi (entry.path ().filename ().string ()));
	  }
      }
    return found.size () == 1 ? found[0] : 0;
  }

  // The test's end stops a server: one is there again, registered with cub_master (which may itself start a
  // server that died again).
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
	    R ().run ({"cubrid", "server", "start", R ().db}, "", 120);
	  }
	usleep (500 * 1000);
      }
    ADD_FAILURE () << "no server after the kill";
  }

  void end_child (pid_t child)
  {
    kill (child, SIGKILL);
    waitpid (child, nullptr, 0);
  }
}

class FoldSqlLogUnits : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      ASSERT_EQ (R ().csql ({"-c", "create user u1; create user u2"}, "").status, 0);
    }
};

// SQL_LOG_USER in the conf: u1's session writes its SQL log, u2's writes none.
TEST_F (FoldSqlLogUnits, OnlyNamedUsersAreLogged)
{
  ASSERT_NO_FATAL_FAILURE (restart_broker ("SQL_LOG=ON\nSQL_LOG_USER=u1\n"));
  ASSERT_NO_FATAL_FAILURE (select_marker ("u1", "c1-u1-marker"));
  ASSERT_NO_FATAL_FAILURE (select_marker ("u2", "c1-u2-marker"));
  EXPECT_EQ (logged ("c1-u1-marker"), 1);
  EXPECT_EQ (logged ("c1-u2-marker"), 0);
}

// broker_changer SQL_LOG_CLIENT_IP: an address that is not the client's writes none, 127.0.0.* writes; with
// SQL_LOG_USER too, both must match; an empty SQL_LOG_USER clears it.
TEST_F (FoldSqlLogUnits, OnlyNamedClientAddressesAreLogged)
{
  ASSERT_NO_FATAL_FAILURE (restart_broker ("SQL_LOG=ON\n"));
  EXPECT_TRUE (said_ok (changer ({"SQL_LOG_CLIENT_IP", "10.9.9.9"})));
  ASSERT_NO_FATAL_FAILURE (select_marker ("u1", "c2-other-ip"));
  EXPECT_TRUE (said_ok (changer ({"SQL_LOG_CLIENT_IP", "127.0.0.*"})));
  ASSERT_NO_FATAL_FAILURE (select_marker ("u1", "c2-my-ip"));
  EXPECT_TRUE (said_ok (changer ({"SQL_LOG_USER", "dba, u1"})));
  ASSERT_NO_FATAL_FAILURE (select_marker ("u1", "c2-and-u1"));
  ASSERT_NO_FATAL_FAILURE (select_marker ("u2", "c2-and-u2"));
  EXPECT_TRUE (said_ok (changer ({"SQL_LOG_USER", ""})));
  ASSERT_NO_FATAL_FAILURE (select_marker ("u2", "c2-cleared-u2"));
  EXPECT_EQ (logged ("c2-other-ip"), 0);
  EXPECT_EQ (logged ("c2-my-ip"), 1);
  EXPECT_EQ (logged ("c2-and-u1"), 1);
  EXPECT_EQ (logged ("c2-and-u2"), 0);
  EXPECT_EQ (logged ("c2-cleared-u2"), 1);
}

// broker_changer <broker> <N> SQL_LOG ON turns on the session of SQL log file N; a number no session has is an
// error; a change of another parameter keeps it; a change of the broker's SQL_LOG ends it.
TEST_F (FoldSqlLogUnits, OneSessionIsTurnedOnByItsLogFileNumber)
{
  ASSERT_NO_FATAL_FAILURE (restart_broker ("SQL_LOG=OFF\n"));
  driver a, b;
  ASSERT_TRUE (a.connect (R ().db, R ().broker_port, "u1", ""));
  ASSERT_TRUE (b.connect (R ().db, R ().broker_port, "u2", ""));
  const auto both = [&a, &b] (const std::string &stage)
  {
    ASSERT_TRUE (a.sql ("SELECT 'c3-a-" + stage + "' FROM db_root"));
    ASSERT_TRUE (b.sql ("SELECT 'c3-b-" + stage + "' FROM db_root"));
  };
  ASSERT_NO_FATAL_FAILURE (both ("0"));
  EXPECT_TRUE (std::regex_search (changer ({"999", "SQL_LOG", "ON"}),
				  std::regex ("(^|\n)Invalid cas number : 999(\n|$)")));
  EXPECT_TRUE (std::regex_search (changer ({R ().db + ":1", "SQL_LOG", "ON"}),
				  std::regex ("(^|\n)Invalid cas number(\n|$)")));
  EXPECT_NE (changer ({"1", "SLOW_LOG", "ON"}).find ("Only SQL_LOG"), std::string::npos);
  EXPECT_TRUE (said_ok (changer ({"1", "SQL_LOG", "ON"})));
  ASSERT_NO_FATAL_FAILURE (both ("1"));
  changer ({"LONG_QUERY_TIME", "30"});
  EXPECT_TRUE (said_ok (changer ({"2", "SQL_LOG", "ON"})));
  ASSERT_NO_FATAL_FAILURE (both ("2"));
  changer ({"SQL_LOG", "OFF"});
  ASSERT_NO_FATAL_FAILURE (both ("3"));
  a.disconnect ();
  b.disconnect ();
  usleep (500 * 1000);
  const auto stages = [] (const std::string &session)
  {
    std::string seen;
    for (const char *stage :
	 {"0", "1", "2", "3"
	 })
      {
	seen += std::to_string (logged ("c3-" + session + "-" + stage));
      }
    return seen;
  };
  // the session of file 1 logs from the first ON, the one of file 2 from the second, neither after the broker's OFF;
  // which of the two sessions has which file is not asked from the server
  const std::string of_a = stages ("a"), of_b = stages ("b");
  EXPECT_TRUE ((of_a == "0110" && of_b == "0010") || (of_a == "0010" && of_b == "0110")) << "a " << of_a << " b " << of_b;
  EXPECT_TRUE (std::regex_search (log_file (1), std::regex ("c3-[ab]-1")));
  EXPECT_FALSE (std::regex_search (log_file (2), std::regex ("c3-[ab]-1")));
}

// The server dies (SIGABRT) with SQL_LOG OFF: its crash callstack file has the statement in execution, its bind
// values and its session; the idle session is not in it.
TEST_F (FoldSqlLogUnits, DyingServerLeavesStatementsInExecution)
{
  driver idle;
  ASSERT_TRUE (idle.connect (R ().db, R ().broker_port, "u2", ""));
  ASSERT_TRUE (idle.sql ("SELECT 'c4-idle-marker' FROM db_root"));
  const pid_t sleeper = sleeper_with_binds ();
  sleep (3);
  const std::string dump = dump_of_killed_server ();
  end_child (sleeper);
  server_again ();
  EXPECT_NE (dump.find ("SQL in execution"), std::string::npos) << dump;
  EXPECT_NE (dump.find ("SELECT SLEEP(?), ?, ?, ? FROM db_root"), std::string::npos) << dump;
  EXPECT_TRUE (std::regex_search (dump,
				  std::regex ("(^|\n)session [0-9]+ tran [0-9]+ user u1 client 127\\.0\\.0\\.1 broker FUNIT id [0-9]+ sql ",
				      std::regex::icase))) << dump;
  EXPECT_NE (dump.find ("bind 2 : INT 4711"), std::string::npos) << dump;
  EXPECT_NE (dump.find ("bindtext-r677"), std::string::npos) << dump;
  EXPECT_TRUE (std::regex_search (dump, std::regex ("bind 4 : (DATETIME|TIMESTAMP) 2026-12-9 1:2:3"))) << dump;
  EXPECT_EQ (dump.find ("idle-marker"), std::string::npos) << dump;
}

// The same when the thread that runs the statement faults (a segmentation fault at address 0).
TEST_F (FoldSqlLogUnits, CrashOfStatementThreadLeavesStatementsInExecution)
{
  driver idle;
  ASSERT_TRUE (idle.connect (R ().db, R ().broker_port, "u2", ""));
  ASSERT_TRUE (idle.sql ("SELECT 'c5-idle-marker' FROM db_root"));
  const pid_t sleeper = sleeper_with_binds ();
  sleep (3);
  std::string seen;
  const pid_t thread = thread_in_statement (seen);
  ASSERT_GT (thread, 0) << "session threads and their system calls: " << seen;
  const std::string dump = dump_of_killed_server (thread);
  end_child (sleeper);
  server_again ();
  EXPECT_NE (dump.find ("SQL in execution"), std::string::npos) << dump;
  EXPECT_NE (dump.find ("SELECT SLEEP(?), ?, ?, ? FROM db_root"), std::string::npos) << dump;
  EXPECT_TRUE (std::regex_search (dump,
				  std::regex ("(^|\n)session [0-9]+ tran [0-9]+ user u1 client 127\\.0\\.0\\.1 broker FUNIT id [0-9]+ sql ",
				      std::regex::icase))) << dump;
  EXPECT_NE (dump.find ("bind 2 : INT 4711"), std::string::npos) << dump;
  EXPECT_NE (dump.find ("bindtext-r677"), std::string::npos) << dump;
  EXPECT_EQ (dump.find ("idle-marker"), std::string::npos) << dump;
}

// A statement with a password in execution when the server dies is not written; another session's is. (The
// password statement is held in execution by the lock of an uncommitted ALTER USER of the same user.)
TEST_F (FoldSqlLogUnits, DyingServerDoesNotWritePasswordStatement)
{
  const pid_t sleeper = sleeper_with_binds ();
  driver holder;
  ASSERT_TRUE (holder.connect (R ().db, R ().broker_port));
  holder.autocommit (false);
  ASSERT_TRUE (holder.sql ("ALTER USER u2 PASSWORD 'r677first'"));
  fflush (nullptr);
  const pid_t waiting = fork ();
  if (waiting == 0)
    {
      driver d;
      if (d.connect (R ().db, R ().broker_port))
	{
	  d.sql ("ALTER USER u2 PASSWORD 'r677secret'");
	}
      _exit (0);
    }
  sleep (3);
  EXPECT_EQ (waitpid (waiting, nullptr, WNOHANG), 0) << "the password statement is not in execution (it ended)";
  const std::string dump = dump_of_killed_server ();
  end_child (sleeper);
  end_child (waiting);
  server_again ();
  EXPECT_NE (dump.find ("SELECT SLEEP(?), ?, ?, ? FROM db_root"), std::string::npos) << dump;
  EXPECT_EQ (lower (dump).find ("r677secret"), std::string::npos) << dump;
  EXPECT_EQ (lower (dump).find ("alter user"), std::string::npos) << dump;
}

// The server dies while a session runs execute_array with one bind: the crash callstack file has the statement and
// its bind value (#712: the bind range ended one argument early, and the dump read "0 of 5 bytes").
TEST_F (FoldSqlLogUnits, DyingServerLeavesExecuteArrayBinds)
{
  {
    driver ddl;
    ASSERT_TRUE (ddl.connect (R ().db, R ().broker_port));
    ASSERT_TRUE (ddl.sql ("CREATE TABLE r712a (a INT)"));
  }
  fflush (nullptr);
  const pid_t child = fork ();
  if (child == 0)
    {
      std::string url = "cci:cubrid:127.0.0.1:" + std::to_string (R ().broker_port) + ":" + R ().db +
			":::?login_timeout=20000";
      std::string user = "dba", password;
      T_CCI_ERROR error = {};
      const int handle = cci_connect_with_url_ex (url.data (), user.data (), password.data (), &error);
      const int request = handle < 0 ? -1 : cci_prepare (handle, "INSERT INTO r712a (a) VALUES (SLEEP(?))", 0, &error);
      double seconds[1] = { 60.5 };
      int nulls[1] = { 0 };
      T_CCI_QUERY_RESULT *result = nullptr;
      if (request < 0 || cci_bind_param_array_size (request, 1) < 0
	  || cci_bind_param_array (request, 1, CCI_A_TYPE_DOUBLE, seconds, nulls, CCI_U_TYPE_DOUBLE) < 0)
	{
	  _exit (3);
	}
      cci_execute_array (request, &result, &error);
      _exit (0);
    }
  sleep (3);
  const std::string dump = dump_of_killed_server ();
  end_child (child);
  server_again ();
  EXPECT_NE (dump.find ("INSERT INTO r712a (a) VALUES (SLEEP(?))"), std::string::npos) << dump;
  EXPECT_NE (dump.find ("bind 1 : DOUBLE 6.050000000000000e+01"), std::string::npos) << dump;
  EXPECT_EQ (dump.find ("bytes read"), std::string::npos) << dump;
}

// The server dies while a session runs execute_batch: the crash callstack file has the batch's statements, a line
// each (#712: the request's bytes went to the file as they were, the sizes and NULs between the statements).
TEST_F (FoldSqlLogUnits, DyingServerLeavesBatchStatements)
{
  fflush (nullptr);
  const pid_t child = fork ();
  if (child == 0)
    {
      std::string url = "cci:cubrid:127.0.0.1:" + std::to_string (R ().broker_port) + ":" + R ().db +
			":::?login_timeout=20000";
      std::string user = "dba", password;
      T_CCI_ERROR error = {};
      const int handle = cci_connect_with_url_ex (url.data (), user.data (), password.data (), &error);
      char first[] = "SELECT SLEEP(60) FROM db_root", second[] = "SELECT 'r712-second' FROM db_root";
      char *statements[] = { first, second };
      T_CCI_QUERY_RESULT *result = nullptr;
      if (handle < 0)
	{
	  _exit (3);
	}
      cci_execute_batch (handle, 2, statements, &result, &error);
      _exit (0);
    }
  sleep (3);
  const std::string dump = dump_of_killed_server ();
  end_child (child);
  server_again ();
  EXPECT_NE (dump.find ("\nSELECT SLEEP(60) FROM db_root\nSELECT 'r712-second' FROM db_root\n"),
	     std::string::npos) << dump;
  EXPECT_EQ (dump.find (std::string (1, '\0')), std::string::npos) << "a NUL in the dump";
}

int
main (int argc, char **argv)
{
  struct rlimit no_core = {0, 0};
  setrlimit (RLIMIT_CORE, &no_core);	// the tests kill the server: no core files
  server_environment::instance ().crashes_expected = true;
  return fold_test::run_all (argc, argv, new server_environment ("funit", root::SESSION_PARAMETERS, brokers));
}
