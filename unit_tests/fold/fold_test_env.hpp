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

/*
 * fold_test_env.hpp - a CUBRID root of its own for one test binary of unit_tests/fold
 *
 * The tests run the installed binaries ($CUBRID/bin) against a root directory that only this
 * process uses: conf/, var/, log/, tmp/ and databases/ are real directories, everything else is
 * a symbolic link into the install. So two test binaries never share a configuration file, a
 * socket directory or a database, and the install is not written. The ports come from the ctest
 * item (FOLD_TEST_PORT, FOLD_TEST_BROKER_PORT), which holds a RESOURCE_LOCK on them.
 */

#ifndef _FOLD_TEST_ENV_HPP_
#define _FOLD_TEST_ENV_HPP_

#include "gtest/gtest.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <fcntl.h>
#include <map>
#include <pty.h>
#include <poll.h>
#include <regex>
#include <sys/shm.h>
#include <sstream>
#include <string>
#include <chrono>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fold_test
{
  namespace fs = std::filesystem;

  struct result
  {
    int status = -1;		// exit status; 128 + signal when a signal ended the child
    std::string output;		// stdout and stderr, in the order written
  };

  inline std::string env_or (const char *name, const std::string &fallback)
  {
    const char *value = getenv (name);
    return (value != nullptr && value[0] != '\0') ? value : fallback;
  }

  // The file's bytes; what could be read of a file that goes away meanwhile (an entry of /proc).
  inline std::string read_file (const fs::path &path)
  {
    std::string bytes;
    try
      {
	std::ifstream stream (path, std::ios::binary);
	bytes.assign (std::istreambuf_iterator<char> (stream), std::istreambuf_iterator<char> ());
      }
    catch (const std::exception &)
      {
      }
    return bytes;
  }

  inline std::vector<std::string> lines (const std::string &text)
  {
    std::vector<std::string> all;
    std::istringstream stream (text);
    for (std::string line; std::getline (stream, line);)
      {
	all.push_back (line);
      }
    return all;
  }

  // The lines of `text` that match `pattern` as a whole (std::regex has no multi-line anchors before C++17).
  // Polls `predicate` until it holds or `seconds` pass: a test waits for what it checks, not for a time.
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

  inline std::vector<std::string> matching_lines (const std::string &text, const std::string &pattern)
  {
    const std::regex re (pattern);
    std::vector<std::string> found;
    for (const auto &line : lines (text))
      {
	if (std::regex_match (line, re))
	  {
	    found.push_back (line);
	  }
      }
    return found;
  }

  class root
  {
    public:
      // What the fold harness's session configuration carried on top of the defaults.
      static constexpr const char *SESSION_PARAMETERS =
	      "session_state_timeout=60\nupdate_use_attribute_references=yes\ntest_mode=yes\n";

      fs::path dir;
      fs::path install;
      std::string db;
      int port = 0;
      int broker_port = 0;
      bool memcheck = false;
      std::map<std::string, std::string> server_extra;	// added to the environment of the server
      bool foreign = false;	// a root over another install: see create_over
      std::vector<std::string> wrap;	// put before every command line of this root (a namespace to run in)
      bool crashes_expected = false;	// its tests crash its programs on purpose: no crash check at the end

      // Builds the root and creates the database. extra_conf: lines added to [common].
      // directory_stem: the root's directory name when it is not the database's (two roots of one database name).
      void create (const std::string &name, const std::string &extra_conf = SESSION_PARAMETERS,
		   const std::string &directory_stem = "")
      {
	install = env_or ("CUBRID", "");
	ASSERT_FALSE (install.empty ()) << "CUBRID is not set";
	ASSERT_TRUE (fs::exists (install / "bin" / "cub_server")) << install;
	port = std::stoi (env_or ("FOLD_TEST_PORT", "0"));
	broker_port = std::stoi (env_or ("FOLD_TEST_BROKER_PORT", "0"));
	ASSERT_GT (port, 0) << "FOLD_TEST_PORT is not set: run through ctest";
	memcheck = env_or ("FOLD_TEST_MEMCHECK", "0") == "1";
	db = name;

	// one root per port: the ctest item holds the port, so no other process uses this directory
	dir = fs::path (env_or ("FOLD_TEST_RUN_DIR",
				"")) / ((directory_stem.empty () ? name : directory_stem) + "-" + std::to_string (port));
	// a unix socket path holds 108 bytes, and the socket files live under tmp/ and var/CUBRID_SOCK/
	ASSERT_LT (dir.string ().size (), 60u) << "FOLD_TEST_RUN_DIR is too long: " << dir;
	sweep_port_slot ();
	destroy_processes ();
	fs::remove_all (dir);
	for (const char *own :
	     {"conf", "var", "log", "tmp", "databases"
	     })
	  {
	    fs::create_directories (dir / own);
	  }
	for (const auto &entry : fs::directory_iterator (install))
	  {
	    const auto base = entry.path ().filename ();
	    if (!fs::exists (dir / base))
	      {
		fs::create_symlink (entry.path (), dir / base);
	      }
	  }
	for (const auto &entry : fs::directory_iterator (install / "conf"))
	  {
	    if (entry.is_regular_file ())
	      {
		fs::copy_file (entry.path (), dir / "conf" / entry.path ().filename ());
	      }
	  }
	std::ofstream conf (dir / "conf" / "cubrid.conf");
	conf << "[service]\nservice=server\n[common]\ndata_buffer_size=512M\nlog_buffer_size=64M\n"
	     "sort_buffer_size=2M\n" << (extra_conf.find ("max_clients=") == std::string::npos ? "max_clients=100\n" : "")
	     << "db_volume_size=64M\nlog_volume_size=64M\n"
	     "log_max_archives=0\ndouble_write_buffer_size=0\ncubrid_port_id=" << port << "\n"
	     // a server that died stays dead, so the test's next request fails (an HA node's heartbeat still restarts it)
	     "auto_restart_server=no\n"
	     << (memcheck ? "use_system_malloc=yes\n" : "") << extra_conf;
	conf.close ();
	ASSERT_TRUE (conf);

	fs::create_directories (dir / "databases" / db);
	const auto made = run ({"cubrid", "createdb", "-F", (dir / "databases" / db).string (),
				"-L", (dir / "databases" / db).string (), db, "en_US.utf8"}, "", 120,
			       dir / "databases");
	ASSERT_EQ (made.status, 0) << made.output;
      }

      void start_server ()
      {
	const auto started = run ({"cubrid", "server", "start", db}, "", 120, fs::path (), server_extra);
	ASSERT_EQ (started.status, 0) << started.output;
	ASSERT_GT (server_pid (), 0) << started.output;
      }

      // A root over another install (an earlier release as the far end of a link): its own cubrid_port_id and
      // broker port, and the install's libraries by LD_LIBRARY_PATH (a release archive is not built for its place).
      void create_over (const fs::path &other_install, const std::string &name, int engine_port, int broker)
      {
	const std::string cubrid = env_or ("CUBRID", ""), engine = env_or ("FOLD_TEST_PORT", ""),
			  brokers = env_or ("FOLD_TEST_BROKER_PORT", "");
	foreign = true;
	install = other_install;
	setenv ("CUBRID", other_install.c_str (), 1);
	setenv ("FOLD_TEST_PORT", std::to_string (engine_port).c_str (), 1);
	setenv ("FOLD_TEST_BROKER_PORT", std::to_string (broker).c_str (), 1);
	create (name, "");
	setenv ("CUBRID", cubrid.c_str (), 1);
	setenv ("FOLD_TEST_PORT", engine.c_str (), 1);
	setenv ("FOLD_TEST_BROKER_PORT", brokers.c_str (), 1);
      }

      // A second database of this root, its server started.
      void add_database (const std::string &name)
      {
	fs::create_directories (dir / "databases" / name);
	const auto made = run ({"cubrid", "createdb", "-F", (dir / "databases" / name).string (),
				"-L", (dir / "databases" / name).string (), name, "en_US.utf8"}, "", 120,
			       dir / "databases");
	ASSERT_EQ (made.status, 0) << made.output;
	start_server_of (name);
      }

      void start_server_of (const std::string &name)
      {
	const auto started = run ({"cubrid", "server", "start", name}, "", 120, fs::path (), server_extra);
	ASSERT_EQ (started.status, 0) << started.output;
	ASSERT_GT (server_pid_of (name), 0) << started.output;
      }

      void stop_server_of (const std::string &name)
      {
	const auto stopped = run ({"cubrid", "server", "stop", name}, "", 120);
	EXPECT_EQ (stopped.status, 0) << stopped.output;
      }

      // The server of the database `name` of this root.
      pid_t server_pid_of (const std::string &name) const
      {
	const std::string mark = "CUBRID=" + dir.string ();
	for (const auto &entry : fs::directory_iterator ("/proc"))
	  {
	    const std::string pid = entry.path ().filename ().string ();
	    if (pid.find_first_not_of ("0123456789") != std::string::npos
		|| read_file (entry.path () / "comm").rfind ("cub_server", 0) != 0)
	      {
		continue;
	      }
	    const std::string command = read_file (entry.path () / "cmdline");
	    const size_t second = strlen (command.c_str ()) + 1;
	    if (second >= command.size () || name != command.c_str () + second)
	      {
		continue;
	      }
	    const std::string environment = read_file (entry.path () / "environ");
	    for (size_t at = 0; at < environment.size (); at += strlen (environment.c_str () + at) + 1)
	      {
		if (mark == environment.c_str () + at)
		  {
		    return (pid_t) std::stoi (pid);
		  }
	      }
	  }
	return 0;
      }

      // Adds lines to [common] of cubrid.conf; a running server reads them at its next start.
      void append_conf (const std::string &text)
      {
	std::ofstream conf (dir / "conf" / "cubrid.conf", std::ios::app);
	conf << text;
	conf.close ();
	ASSERT_TRUE (conf);
      }

      // The server must have lived until here: a test that crashed it fails even when its own
      // statements looked right.
      void stop_server ()
      {
	EXPECT_GT (server_pid (), 0) << "the server is gone before its stop";
	const auto stopped = run ({"cubrid", "server", "stop", db}, "", 120);
	EXPECT_EQ (stopped.status, 0) << stopped.output;
      }

      // What an item that was killed at its TIMEOUT left on this item's port slot: the processes of every root of
      // the slot, whatever its name, end and the roots go. Once per test binary (its own roots come after).
      static void sweep_port_slot ()
      {
	static bool swept = false;
	const fs::path run_dir = env_or ("FOLD_TEST_RUN_DIR", "");
	const std::string slot = "-" + env_or ("FOLD_TEST_PORT", "0");
	if (swept || run_dir.empty () || !fs::is_directory (run_dir))
	  {
	    return;
	  }
	swept = true;
	std::vector<fs::path> left;
	for (const auto &entry : fs::directory_iterator (run_dir))
	  {
	    const std::string name = entry.path ().filename ().string ();
	    if (name.size () > slot.size () && name.compare (name.size () - slot.size (), slot.size (), slot) == 0)
	      {
		left.push_back (entry.path ());
	      }
	  }
	// a namespace holder of a killed test binary (fold_test_remote.hpp, fold_test_ha.hpp) carries the item's
	// environment
	const std::string port_mark = "FOLD_TEST_PORT=" + env_or ("FOLD_TEST_PORT", "0"),
			  dir_mark = "FOLD_TEST_RUN_DIR=" + run_dir.string ();
	for (const auto &entry : fs::directory_iterator ("/proc"))
	  {
	    const std::string name = entry.path ().filename ().string ();
	    if (name.find_first_not_of ("0123456789") != std::string::npos || std::stoi (name) == getpid ()
		|| read_file (entry.path () / "comm") != "sleep\n")
	      {
		continue;
	      }
	    // (not a holder this binary made before its first root: that one is a child of this process)
	    const std::string stat = read_file (entry.path () / "stat");
	    const size_t after_name = stat.rfind (')');
	    int parent = 0;
	    if (after_name == std::string::npos || sscanf (stat.c_str () + after_name + 1, " %*c %d", &parent) != 1
		|| parent == getpid ())
	      {
		continue;
	      }
	    const std::string environment = std::string (1, '\0') + read_file (entry.path () / "environ");
	    if (environment.find (std::string (1, '\0') + port_mark + std::string (1, '\0')) != std::string::npos
		&& environment.find (std::string (1, '\0') + dir_mark + std::string (1, '\0')) != std::string::npos)
	      {
		kill ((pid_t) std::stoi (name), SIGKILL);
	      }
	  }
	for (const auto &path : left)
	  {
	    root old;
	    old.dir = path;
	    pid_t pid;
	    for (int tries = 0; tries < 200 && (pid = old.find_process ("")) > 0; tries++)
	      {
		kill (pid, SIGKILL);
		usleep (20 * 1000);
	      }
	    std::error_code ignored;
	    fs::remove_all (path, ignored);
	  }
      }

      // Every program of this root dies at once (a node that loses power).
      void kill_all () const
      {
	destroy_processes ();
      }

      void destroy ()
      {
	// A program of this root that crashed wrote its record (er_print_crash_callstack), also one outside the server
	// or after the test's last request.
	std::error_code none;
	for (const auto &record : fs::directory_iterator (dir / "log" / "coredump", none))
	  {
	    EXPECT_TRUE (crashes_expected) << "a program of " << dir << " crashed: " << read_file (record.path ());
	  }
	destroy_processes ();
	remove_broker_memory ();
	// No program of this root is left and none comes back (a server its cub_master starts again): watched until
	// no process at all carries this root (nothing is left to start one), for 3 seconds at most.
	for (int looks = 0; looks < 15; looks++)
	  {
	    const pid_t any = find_process ("");
	    if (any == 0)
	      {
		break;
	      }
	    const pid_t left = find_process ("cub_");
	    if (left > 0)
	      {
		ADD_FAILURE () << "a process of " << dir << " is left: " << read_file ("/proc/" + std::to_string (left) + "/cmdline");
		break;
	      }
	    usleep (200 * 1000);
	  }
	// a failed run keeps its root (the outputs of its programs are in tmp/)
	if (::testing::UnitTest::GetInstance ()->failed_test_count () == 0 && !::testing::Test::HasFailure ()
	    && env_or ("FOLD_TEST_KEEP", "0") != "1")
	  {
	    std::error_code ignored;
	    fs::remove_all (dir, ignored);
	  }
      }

      pid_t server_pid () const
      {
	return find_process ("cub_server");
      }

      pid_t master_pid () const
      {
	return find_process ("cub_master");
      }

      typedef std::map<std::string, std::string> environment;

      // Runs an installed program with this root as its CUBRID. Arguments go as argv, never
      // through a shell. The child is killed after `seconds`.
      result run (const std::vector<std::string> &args, const std::string &input = "", int seconds = 60,
		  const fs::path &cwd = fs::path (), const environment &extra = {}) const
      {
	std::string out;
	const pid_t pid = spawn (args, out, input, seconds, cwd, extra);
	result r;
	if (pid > 0)
	  {
	    r.status = wait (pid);
	    r.output = read_file (out);
	  }
	return r;
      }

      struct split_result
      {
	int status = -1;
	std::string out;
	std::string err;
      };

      // As run, with the standard output and the standard error apart, in the directory tmp/cwd.
      split_result run_split (const std::vector<std::string> &args, const std::string &input = "", int seconds = 60) const
      {
	split_result r;
	std::string out;
	fs::create_directories (dir / "tmp" / "cwd");
	const pid_t pid = spawn (args, out, input, seconds, dir / "tmp" / "cwd", {}, true);
	if (pid > 0)
	  {
	    r.status = wait (pid);
	    r.out = read_file (out);
	    r.err = read_file (out + ".err");
	  }
	return r;
      }

      // Starts the program and returns at once; `out` is the file its output goes to.
      pid_t spawn (std::vector<std::string> args, std::string &out, const std::string &input = "",
		   int seconds = 60, const fs::path &cwd = fs::path (), const environment &extra = {},
		   bool split = false) const
      {
	static int sequence = 0;
	args.insert (args.begin (), wrap.begin (), wrap.end ());
	const auto stem = dir / "tmp" / ("run" + std::to_string (++sequence));
	const std::string in = stem.string () + ".in";
	out = stem.string () + ".out";
	std::ofstream (in) << input;
	std::vector<char *> argv;
	for (auto &arg : args)
	  {
	    argv.push_back (arg.data ());
	  }
	argv.push_back (nullptr);
	fflush (nullptr);
	const pid_t pid = fork ();
	if (pid == 0)
	  {
	    (void) setsid ();
	    if (!enter (cwd, extra)
		|| freopen (in.c_str (), "r", stdin) == nullptr
		|| freopen (out.c_str (), "w", stdout) == nullptr
		|| (split ? freopen ((out + ".err").c_str (), "w", stderr) == nullptr
		    : dup2 (STDOUT_FILENO, STDERR_FILENO) < 0))
	      {
		_exit (126);
	      }
	    alarm (seconds);
	    execvp (argv[0], argv.data ());
	    _exit (127);
	  }
	if (pid < 0)
	  {
	    ADD_FAILURE () << "fork failed: " << errno;
	  }
	return pid;
      }

      // As spawn with the outputs apart, but the program's standard input is a pipe this process holds:
      // the program waits at its prompt until `write_fd` is written or closed.
      pid_t spawn_piped (std::vector<std::string> args, std::string &out, int &write_fd, int seconds = 60) const
      {
	static int sequence = 0;
	args.insert (args.begin (), wrap.begin (), wrap.end ());
	out = (dir / "tmp" / ("piped" + std::to_string (++sequence) + ".out")).string ();
	fs::create_directories (dir / "tmp" / "cwd");
	std::vector<char *> argv;
	for (auto &arg : args)
	  {
	    argv.push_back (arg.data ());
	  }
	argv.push_back (nullptr);
	int fds[2];
	if (pipe (fds) != 0)
	  {
	    ADD_FAILURE () << "pipe failed: " << errno;
	    return -1;
	  }
	fflush (nullptr);
	const pid_t pid = fork ();
	if (pid == 0)
	  {
	    (void) setsid ();
	    close (fds[1]);
	    if (!enter (dir / "tmp" / "cwd") || dup2 (fds[0], STDIN_FILENO) < 0
		|| freopen (out.c_str (), "w", stdout) == nullptr
		|| freopen ((out + ".err").c_str (), "w", stderr) == nullptr)
	      {
		_exit (126);
	      }
	    close (fds[0]);
	    alarm (seconds);
	    execvp (argv[0], argv.data ());
	    _exit (127);
	  }
	close (fds[0]);
	write_fd = fds[1];
	fcntl (write_fd, F_SETFD, FD_CLOEXEC);
	return pid;
      }

      // Has a spawned program not ended yet? (Leaves an ended one to wait.)
      static bool running (pid_t pid)
      {
	siginfo_t info = {};
	return waitid (P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid == 0;
      }

      // The exit status of a spawned program; 128 + signal when a signal ended it.
      static int wait (pid_t pid)
      {
	int status = 0;
	pid_t waited;
	do
	  {
	    waited = waitpid (pid, &status, 0);
	  }
	while (waited < 0 && errno == EINTR);
	return WIFEXITED (status) ? WEXITSTATUS (status) : 128 + WTERMSIG (status);
      }

      // In a forked child: the environment and directory of a program of this root.
      bool enter (const fs::path &cwd = fs::path (), const environment &extra = {}) const
      {
	const std::string path = (install / "bin").string () + ":" + env_or ("PATH", "/usr/bin:/bin");
	if (chdir ((cwd.empty () ? dir : cwd).c_str ()) != 0
	    || setenv ("CUBRID", dir.c_str (), 1) != 0
	    || setenv ("CUBRID_DATABASES", (dir / "databases").c_str (), 1) != 0
	    || setenv ("CUBRID_TMP", (dir / "tmp").c_str (), 1) != 0
	    || setenv ("PATH", path.c_str (), 1) != 0
	    || setenv ("LC_ALL", "C", 1) != 0
	    || (foreign
		&& setenv ("LD_LIBRARY_PATH", ((install / "lib").string () + ":" + (install / "cci" / "lib").string ()).c_str (),
			   1) != 0)
	    || (memcheck && (setenv ("MALLOC_CHECK_", "3", 1) != 0 || setenv ("MALLOC_PERTURB_", "165", 1) != 0)))
	  {
	    return false;
	  }
	for (const auto &variable : extra)
	  {
	    if (setenv (variable.first.c_str (), variable.second.c_str (), 1) != 0)
	      {
		return false;
	      }
	  }
	return true;
      }

      // Brokers of this root. `sections` are the [%NAME] sections; the shared memory keys of the
      // broker master and of the n-th section are broker_port + 90 and broker_port + 91 + n, so a
      // section writes APPL_SERVER_SHM_ID = broker_port + 91 + n itself.
      // The shared memory of this slot's brokers that no process is attached to: brokers that were killed leave it,
      // and `cubrid broker start` takes it for a running broker. (The conf's ids are read as hexadecimal keys.)
      void remove_broker_memory () const
      {
	for (int n = 0; broker_port > 0 && n < 10; n++)
	  {
	    const int id = shmget ((key_t) std::stol (std::to_string (broker_port + 90 + n), nullptr, 16), 0, 0);
	    struct shmid_ds state;
	    if (id >= 0 && shmctl (id, IPC_STAT, &state) == 0 && state.shm_nattch == 0)
	      {
		shmctl (id, IPC_RMID, nullptr);
	      }
	  }
      }

      void start_broker (const std::string &sections)
      {
	std::ofstream conf (dir / "conf" / "cubrid_broker.conf");
	conf << "[broker]\nMASTER_SHM_ID=" << broker_port + 90 << "\nADMIN_LOG_FILE=log/broker/cubrid_broker.log\n"
	     << sections;
	conf.close ();
	ASSERT_TRUE (conf);
	remove_broker_memory ();
	const auto started = run ({"cubrid", "broker", "start"});
	ASSERT_EQ (started.status, 0) << started.output;
	m_broker = true;
      }

      void stop_broker ()
      {
	if (m_broker)
	  {
	    const auto stopped = run ({"cubrid", "broker", "stop"});
	    EXPECT_EQ (stopped.status, 0) << stopped.output;
	    m_broker = false;
	  }
      }

      // A section of a broker that hands every driver connection to the server (a session there).
      std::string broker_section (const std::string &name, int index, const std::string &more = "") const
      {
	std::ostringstream text;
	text << "[%" << name << "]\nSERVICE=ON\nBROKER_PORT=" << broker_port + index
	     << "\nMIN_NUM_APPL_SERVER=4\nMAX_NUM_APPL_SERVER=8\nAPPL_SERVER_SHM_ID=" << broker_port + 91 + index
	     << "\nLOG_DIR=log/broker/sql_log\nERROR_LOG_DIR=log/broker/error_log\nSQL_LOG=OFF\n"
	     "SESSION_TIMEOUT=300\nKEEP_CONNECTION=ON\n"
	     // (a run on a main line install, whose broker has CAS processes and no such line: fold_test_golden.hpp)
	     << (env_or ("FOLD_TEST_GOLDEN_BASELINE", "").empty () ? "DIRECT_HANDOFF=ON\n" : "") << more;
	return text.str ();
      }

      // Everything a Java client of unit_tests/fold/java prints (what the JDBC driver did):
      // <class>.java is compiled against the install's JDBC driver and run with `args`.
      std::string java_output (const std::string &klass, const std::vector<std::string> &args, int seconds = 300) const
      {
	const fs::path source = fs::path (env_or ("FOLD_TEST_SOURCE_DIR", "")) / "java" / (klass + ".java");
	const std::string jar = (install / "jdbc" / "cubrid_jdbc.jar").string ();
	const fs::path classes = dir / "tmp" / "java";
	EXPECT_TRUE (fs::exists (source)) << source;
	EXPECT_TRUE (fs::exists (jar)) << jar;
	if (!fs::exists (classes / (klass + ".class")))
	  {
	    fs::create_directories (classes);
	    const auto compiled = run ({"javac", "-cp", jar, "-d", classes.string (), source.string ()}, "", 120);
	    EXPECT_EQ (compiled.status, 0) << compiled.output;
	  }
	std::vector<std::string> command = {"java", "-cp", classes.string () + ":" + jar, klass};
	command.insert (command.end (), args.begin (), args.end ());
	const auto ran = run (command, "", seconds);
	EXPECT_EQ (ran.status, 0) << ran.output;
	return ran.output;
      }

      // Its first line.
      std::string java (const std::string &klass, const std::vector<std::string> &args, int seconds = 120) const
      {
	const auto all = lines (java_output (klass, args, seconds));
	return all.empty () ? "" : all[0];
      }

      // csql with the given options, the statements on its standard input.
      result csql (const std::vector<std::string> &options, const std::string &statements,
		   const std::string &user = "dba") const
      {
	std::vector<std::string> args = {"csql", "-u", user};
	args.insert (args.end (), options.begin (), options.end ());
	args.push_back (db);
	return run (args, statements);
      }

    private:
      bool m_broker = false;

      // A process of this root: its environment names the root as CUBRID.
      pid_t find_process (const std::string &program) const
      {
	const std::string mark = "CUBRID=" + dir.string ();
	for (const auto &entry : fs::directory_iterator ("/proc"))
	  {
	    const std::string name = entry.path ().filename ().string ();
	    if (name.find_first_not_of ("0123456789") != std::string::npos)
	      {
		continue;
	      }
	    if (read_file (entry.path () / "comm").rfind (program, 0) != 0)
	      {
		continue;
	      }
	    const std::string environment = read_file (entry.path () / "environ");
	    for (size_t at = 0; at < environment.size (); at += strlen (environment.c_str () + at) + 1)
	      {
		if (mark == environment.c_str () + at)
		  {
		    return (pid_t) std::stoi (name);
		  }
	      }
	  }
	return 0;
      }

      // What a failed or killed run of this root left behind, the master last.
      void destroy_processes () const
      {
	if (dir.empty ())
	  {
	    return;
	  }
	// cub_master first: an HA node's heartbeat starts a server that was killed again
	for (const char *program :
	     {"cub_master", "cub_broker", "cub_cas", "cub_admin", "cub_server", "cub_pl"
	     })
	  {
	    pid_t pid;
	    for (int tries = 0; tries < 100 && (pid = find_process (program)) > 0; tries++)
	      {
		kill (pid, SIGKILL);
		usleep (100 * 1000);
	      }
	  }
      }
  };

  // One root, database and running server for every test of the binary.
  class server_environment : public ::testing::Environment
  {
    public:
      static root &instance ()
      {
	static root r;
	return r;
      }

      // broker_sections: given the root, the [%NAME] sections of the brokers to start ("" for none).
      explicit server_environment (std::string name, std::string extra_conf = root::SESSION_PARAMETERS,
				   std::string (*broker_sections) (const root &) = nullptr)
	: m_name (std::move (name)), m_extra_conf (std::move (extra_conf)), m_broker_sections (broker_sections)
      {
      }

      // The files a server or a broker reads at its start, written into the root once it exists.
      std::function<void (root &)> before_start;

      void SetUp () override
      {
	ASSERT_NO_FATAL_FAILURE (instance ().create (m_name, m_extra_conf));
	if (before_start)
	  {
	    ASSERT_NO_FATAL_FAILURE (before_start (instance ()));
	  }
	ASSERT_NO_FATAL_FAILURE (instance ().start_server ());
	if (m_broker_sections != nullptr)
	  {
	    ASSERT_NO_FATAL_FAILURE (instance ().start_broker (m_broker_sections (instance ())));
	  }
      }

      void TearDown () override
      {
	if (instance ().port > 0 && !instance ().dir.empty ())
	  {
	    instance ().stop_broker ();
	    instance ().stop_server ();
	    instance ().destroy ();
	  }
      }

    private:
      std::string m_name;
      std::string m_extra_conf;
      std::string (*m_broker_sections) (const root &);
  };

  // A program on a terminal of its own: what a user at an interactive csql types and sees.
  class terminal
  {
    public:
      pid_t pid = -1;

      terminal (const root &r, std::vector<std::string> args, const root::environment &extra = {})
      {
	std::vector<char *> argv;
	for (auto &arg : args)
	  {
	    argv.push_back (arg.data ());
	  }
	argv.push_back (nullptr);
	fflush (nullptr);
	pid = forkpty (&m_fd, nullptr, nullptr, nullptr);
	if (pid == 0)
	  {
	    if (!r.enter (fs::path (), extra))
	      {
		_exit (126);
	      }
	    alarm (120);
	    execvp (argv[0], argv.data ());
	    _exit (127);
	  }
      }

      ~terminal ()
      {
	if (pid > 0)
	  {
	    type (";exit\n");
	    for (int i = 0; i < 30 && waitpid (pid, nullptr, WNOHANG) == 0; i++)
	      {
		usleep (100 * 1000);
	      }
	    kill (pid, SIGKILL);
	    waitpid (pid, nullptr, 0);
	  }
	if (m_fd >= 0)
	  {
	    close (m_fd);
	  }
      }

      void type (const std::string &text)
      {
	if (write (m_fd, text.data (), text.size ()) < 0)
	  {
	    ADD_FAILURE () << "write to the terminal failed: " << errno;
	  }
      }

      void interrupt ()
      {
	kill (pid, SIGINT);
      }

      // Does the program read its terminal a key at a time (ICANON off), as a pager waits for a key?
      bool reads_keys () const
      {
	struct termios mode;
	return tcgetattr (m_fd, &mode) == 0 && (mode.c_lflag & ICANON) == 0;
      }

      // Ends the terminal's input as script(1) does when its own input ends: VEOF, which a line read takes for the
      // end of input. A program that has ended already has no input to end.
      void end_input ()
      {
	const char eof = 4;
	(void) !write (m_fd, &eof, 1);
      }

      // Reads until the program ends (or `seconds` pass) and returns its exit status; `all` gets what it printed.
      int finish (double seconds, std::string &all)
      {
	std::string seen;
	read_until ("", seconds, seen, (size_t) -1);
	all = seen;
	int status = 0;
	for (int i = 0; i < 50 && waitpid (pid, &status, WNOHANG) == 0; i++)
	  {
	    usleep (100 * 1000);
	  }
	if (waitpid (pid, &status, WNOHANG) == 0)
	  {
	    kill (pid, SIGKILL);
	    waitpid (pid, &status, 0);
	  }
	pid = -1;
	return WIFEXITED (status) ? WEXITSTATUS (status) : 128 + WTERMSIG (status);
      }

      // Reads until `needle` shows up or `seconds` pass (or `bytes` came, when given). `seen` gets everything read.
      bool read_until (const std::string &needle, double seconds, std::string &seen, size_t bytes = 0)
      {
	const auto deadline = std::chrono::steady_clock::now () + std::chrono::duration<double> (seconds);
	seen.clear ();
	while (std::chrono::steady_clock::now () < deadline)
	  {
	    struct pollfd p = {m_fd, POLLIN, 0};
	    if (poll (&p, 1, 100) > 0)
	      {
		char buffer[65536];
		const ssize_t n = read (m_fd, buffer, sizeof (buffer));
		if (n <= 0)
		  {
		    break;
		  }
		seen.append (buffer, (size_t) n);
		if ((bytes > 0 && seen.size () > bytes) || (bytes == 0 && seen.find (needle) != std::string::npos))
		  {
		    return true;
		  }
	      }
	  }
	return false;
      }

    private:
      int m_fd = -1;
  };

  // An item killed at its ctest TIMEOUT leaves no trace of where it stood: a binary still running after
  // FOLD_TEST_STACKS_AFTER seconds (50, under the TIMEOUT of 60) lists its children and the programs of its slot's
  // roots and prints its own and its children's stacks (gdb); the roots' daemons, servers first, only 4 s later,
  // since gdb stops a process while it reads it and a loaded HA item passes at up to 59 s.
  inline void stacks_on_hang ()
  {
    std::thread ([]
    {
      std::this_thread::sleep_for (std::chrono::seconds (std::stoi (env_or ("FOLD_TEST_STACKS_AFTER", "50"))));
      const auto daemons_at = std::chrono::steady_clock::now () + std::chrono::seconds (4);
      const std::string self = std::to_string (getpid ()), root_mark = "CUBRID=" + env_or ("FOLD_TEST_RUN_DIR", "") + "/",
      slot = "-" + env_or ("FOLD_TEST_PORT", "0");
      std::vector<std::string> pids = {self}, daemons;
      fprintf (stderr, "fold_test: process %s still runs; its children and the programs of its roots:\n", self.c_str ());
      for (const auto &entry : fs::directory_iterator ("/proc"))
	{
	  const std::string pid = entry.path ().filename ().string ();
	  if (pid.find_first_not_of ("0123456789") != std::string::npos || pid == self)
	    {
	      continue;
	    }
	  const std::string stat = read_file (entry.path () / "stat");
	  const size_t after_name = stat.rfind (')');
	  int parent = 0;
	  bool ours = after_name != std::string::npos && sscanf (stat.c_str () + after_name + 1, " %*c %d", &parent) == 1
		      && std::to_string (parent) == self;
	  const std::string environment = read_file (entry.path () / "environ");
	  for (size_t at = 0; !ours && at < environment.size (); at += strlen (environment.c_str () + at) + 1)
	    {
	      const std::string variable = environment.c_str () + at;
	      ours = variable.rfind (root_mark, 0) == 0 && variable.size () > slot.size ()
		     && variable.compare (variable.size () - slot.size (), slot.size (), slot) == 0;
	    }
	  if (ours)
	    {
	      std::string command = read_file (entry.path () / "cmdline");
	      std::replace (command.begin (), command.end (), '\0', ' ');
	      fprintf (stderr, "  pid %s ppid %d wchan %s: %s\n", pid.c_str (), parent,
		       read_file (entry.path () / "wchan").c_str (), command.c_str ());
	      if (std::to_string (parent) == self)
		{
		  pids.push_back (pid);
		}
	      else
		{
		  daemons.insert (read_file (entry.path () / "comm") == "cub_server\n" ? daemons.begin () : daemons.end (), pid);
		}
	    }
	}
      const auto print_stacks = [] (const std::vector<std::string> &of)
      {
	for (const auto &pid : of)
	  {
	    fprintf (stderr, "fold_test: the stacks of %s:\n", pid.c_str ());
	    fflush (NULL);
	    const pid_t child = fork ();
	    if (child == 0)
	      {
		// sysroot /: a program in a namespace of its own (an HA node) is read from this view of its files
		execlp ("gdb", "gdb", "-batch", "-nx", "-iex", "set sysroot /", "-p", pid.c_str (), "-ex", "set pagination off",
			"-ex", "thread apply all bt 30", (char *) NULL);
		_exit (127);
	      }
	    if (child > 0)
	      {
		(void) waitpid (child, NULL, 0);
	      }
	  }
      };
      print_stacks (pids);
      std::this_thread::sleep_until (daemons_at);
      print_stacks (daemons);
    }).detach ();
  }

  // main () of a test binary: a skipped test (a fixture that failed) is a failure, never a pass.
  inline int run_all (int argc, char **argv, ::testing::Environment *environment)
  {
    ::testing::InitGoogleTest (&argc, argv);
    stacks_on_hang ();
    ::testing::AddGlobalTestEnvironment (environment);
    const int failed = RUN_ALL_TESTS ();
    const auto *unit = ::testing::UnitTest::GetInstance ();
    if (unit->skipped_test_count () > 0 || unit->successful_test_count () == 0)
      {
	fprintf (stderr, "%d tests skipped, %d passed: not a pass\n", unit->skipped_test_count (),
		 unit->successful_test_count ());
	return 1;
      }
    return failed;
  }

  inline std::string lower (std::string text)
  {
    for (auto &c : text)
      {
	c = (char) tolower ((unsigned char) c);
      }
    return text;
  }
}

#endif // _FOLD_TEST_ENV_HPP_
