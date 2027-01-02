/*
 *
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

//
// master_server_monitor.cpp - Server Revive monitoring module
//

#include <sstream>
#include <algorithm>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

#include "system_parameter.h"
#include "error_context.hpp"
#include "error_manager.h"
#include "fault_injection.h"
#include "master_util.h"
#include "master_server_monitor.hpp"
#include "process_util.h"

std::unique_ptr<server_monitor> master_Server_monitor = nullptr;
bool auto_Restart_server = false;

server_monitor::server_monitor ()
{

  m_server_entry_map = std::unordered_map<std::string, server_entry> ();

  {
    std::lock_guard<std::mutex> lock (m_server_monitor_mutex);
    m_thread_shutdown = false;
  }

  start_monitoring_thread ();
  er_log_debug (ARG_FILE_LINE, "[Server Monitor] Monitoring started.");
}

// In server_monitor destructor, it should guarentee that
// m_monitoring_thread is terminated before m_monitor_list is deleted.
server_monitor::~server_monitor ()
{
  stop_monitoring_thread ();
  er_log_debug (ARG_FILE_LINE, "[Server Monitor] Monitoring finished.");
}

void
server_monitor::start_monitoring_thread ()
{
  sigset_t term_signals;

  /* SIGTERM and SIGINT run css_master_cleanup (), which calls exit (). exit () destroys master_Server_monitor,
   * and its destructor joins the monitoring thread. If the kernel delivered one of these signals to the
   * monitoring thread itself, the thread would join itself and cub_master would abort. The new thread inherits
   * the signal mask of this thread, so block them here while the thread is created and restore the mask after. */
  sigemptyset (&term_signals);
  sigaddset (&term_signals, SIGTERM);
  sigaddset (&term_signals, SIGINT);
  pthread_sigmask (SIG_BLOCK, &term_signals, &m_child_sigmask);

  m_monitoring_thread = std::make_unique<std::thread> (&server_monitor::server_monitor_thread_worker, this);

  pthread_sigmask (SIG_SETMASK, &m_child_sigmask, NULL);
}

void
server_monitor::stop_monitoring_thread ()
{
  {
    std::lock_guard<std::mutex> lock (m_server_monitor_mutex);
    m_thread_shutdown = true;
  }
  m_monitor_cv_consumer.notify_all();

  m_monitoring_thread->join();

  /* The thread ends without the jobs left in the queue. A stop request among them must still stop a server that is
   * being revived: it would finish its boot (recovery included) before it finds that it cannot register. Process
   * the registrations and stop requests in their order; do not revive or wait for a server any more.
   * Take the jobs out under the lock and process them without it, because processing a job may lock it. */
  std::queue<job> remaining_jobs;
  {
    std::lock_guard<std::mutex> lock (m_server_monitor_mutex);
    remaining_jobs.swap (m_job_queue);
  }
  while (!remaining_jobs.empty ())
    {
      job job = std::move (remaining_jobs.front ());

      remaining_jobs.pop ();
      if (job.get_job_type () == job_type::REGISTER_SERVER || job.get_job_type () == job_type::UNREGISTER_SERVER)
	{
	  process_job (job);
	}
    }
}

void
server_monitor::server_monitor_thread_worker ()
{
  job job;
  /* this thread reports errors with er_set (MASTER_ER_SET), which needs an error context of its own */
  cuberr::context er_context (true);

  while (true)
    {
      {
	std::unique_lock<std::mutex> lock (m_server_monitor_mutex);

	m_monitor_cv_consumer.wait (lock, [this]
	{
	  return !m_job_queue.empty () || m_thread_shutdown;
	});

	if (m_thread_shutdown)
	  {
	    break;
	  }
	else
	  {
	    assert (!m_job_queue.empty ());
	    consume_job (job);

	    /* the main thread stops this thread while it holds css_Master_socket_anchor_lock (cubrid service stop),
	     * so the job runs only after that, and must not wait for the lock */
	    if (job.get_job_type () == job_type::UNREGISTER_SERVER
		&& FI_INSERTED (FI_TEST_MASTER_MONITOR_UNREGISTER_JOB_HOLD))
	      {
		_er_log_debug (ARG_FILE_LINE, "fault injection: the server monitor holds the job of %s until it stops\n",
			       job.get_server_name ().c_str ());
		m_monitor_cv_consumer.wait (lock, [this]
		{
		  return m_thread_shutdown;
		});
	      }
	  }
      }
      process_job (job);
    }
}

void
server_monitor::register_server_entry (int pid, const std::string &exec_path, const std::string &args,
				       const std::string &server_name
				      )
{
  auto entry = m_server_entry_map.find (server_name);

  set_reviving_pid (server_name, 0);

  if (entry != m_server_entry_map.end () && entry->second.get_stop_requested ())
    {
      bool is_stopped_process = (pid == entry->second.get_pid ());

      m_server_entry_map.erase (entry);
      if (is_stopped_process)
	{
	  /* the revived process connected after the stop request, which sent it SIGTERM. it is ending or has ended, so
	   * do not watch it: when master reports its exit, the request to revive it finds no entry. */
	  er_log_debug (ARG_FILE_LINE,
			"[Server Monitor] [%s] Do not watch the revived server that is stopping. (pid : %d)",
			server_name.c_str(), pid);
	  return;
	}

      /* a server started after the stop. watch it as a new one, without the revive history of the stopped server. */
      entry = m_server_entry_map.end ();
    }

  if (entry != m_server_entry_map.end ())
    {
      entry->second.set_pid (pid);
      entry->second.set_need_revive (false);
      entry->second.set_last_revived_time (std::chrono::steady_clock::now ());
      er_log_debug (ARG_FILE_LINE,
		    "[Server Monitor] [%s] Server entry has been registered. (pid : %d)",
		    server_name.c_str(), pid);
    }
  else
    {
      m_server_entry_map.emplace (std::move (server_name), server_entry (pid, exec_path, args,
				  std::chrono::steady_clock::time_point ()));

      er_log_debug (ARG_FILE_LINE,
		    "[Server Monitor] [%s] Server entry has been registered newly. (pid : %d)",
		    server_name.c_str(), pid);
    }
}

void
server_monitor::remove_server_entry (const std::string &server_name)
{
  auto entry = m_server_entry_map.find (server_name);

  // When the stop command for the same CUBRID server is invoked concurrently,
  // the corresponding server entry may have already been removed.
  // Therefore, the assertion should be skipped to avoid unnecessary failures.
  if (entry != m_server_entry_map.end ())
    {
      if (entry->second.get_need_revive ())
	{
	  /* the server is being revived and has not connected to master yet, so the stop request could not reach
	   * it. stop the revived process with SIGTERM. keep the entry until a server registers with this name, so
	   * that neither the registration nor the exit of the process starts to watch or revive it again. */
	  er_log_debug (ARG_FILE_LINE,
			"[Server Monitor] [%s] Stop the server that is being revived. (pid : %d)",
			server_name.c_str(), entry->second.get_pid());

	  /* only a live child of this process: the pid of a revived server that has exited, or of the exited server
	   * when the fork for it failed, may belong to another process by now (SIGCHLD is ignored, so an exited child
	   * is reaped at once and waitpid () fails for it) */
	  if (entry->second.get_pid () > 0 && waitpid (entry->second.get_pid (), NULL, WNOHANG) == 0)
	    {
	      (void) kill (entry->second.get_pid (), SIGTERM);
	    }
	  entry->second.set_stop_requested (true);
	  return;
	}

      er_log_debug (ARG_FILE_LINE,
		    "[Server Monitor] [%s] Server entry has been unregistered. (pid : %d)",
		    server_name.c_str(), entry->second.get_pid());

      m_server_entry_map.erase (entry);
    }
}

void
server_monitor::revive_server (const std::string &server_name, int pid)
{
  int error_code;

  // Unacceptable revive time difference is set to be 120 seconds
  // as the timediff of server restart mechanism of heartbeat.
  constexpr int SERVER_MONITOR_UNACCEPTABLE_REVIVE_TIMEDIFF_IN_SECS = 120;
  // give up when the revived server exits within the time difference above this many times in a row,
  // so that one unlucky exit just after a crash does not stop the revive at once. the revives are not
  // delayed, so a server that exits right away uses up all of them within a few seconds.
  constexpr int SERVER_MONITOR_MAX_QUICK_REVIVE_FAILURES = 3;
  std::chrono::steady_clock::time_point tv;
  int out_pid;

  auto entry = m_server_entry_map.find (server_name);

  if (entry != m_server_entry_map.end ())
    {
      if (pid != -1 && pid != entry->second.get_pid ())
	{
	  /* a request for a process that has already been replaced (registered or revived again). one exit may be
	   * reported more than once (e.g. by master and by the confirm job), and must be revived only once. */
	  er_log_debug (ARG_FILE_LINE, "[Server Monitor] [%s] Ignore the stale request to revive server. (pid : %d)",
			entry->first.c_str(), pid);
	  return;
	}

      /* the process has exited */
      set_reviving_pid (server_name, 0);

      if (entry->second.get_stop_requested ())
	{
	  /* the revived process ended on the stop request, or the fork for it failed. keep the entry: master may have
	   * accepted the process before it ended and queue its registration only after this job. register_server_entry ()
	   * removes the entry then, or when another server registers with this name. */
	  er_log_debug (ARG_FILE_LINE, "[Server Monitor] [%s] Do not revive the server that was stopped. (pid : %d)",
			entry->first.c_str(), entry->second.get_pid ());
	  return;
	}

      entry->second.set_need_revive (true);

      tv = std::chrono::steady_clock::now ();
      auto timediff = std::chrono::duration_cast<std::chrono::seconds> (tv -
		      entry->second.get_last_revived_time()).count();
      bool revived_before = entry->second.get_last_revived_time () != std::chrono::steady_clock::time_point ();

      // If the revived server terminates abnormally again within a short time, it is considered a repeated failure.
      // For HA server, heartbeat handles this case by demoting the server from master to slave and keeps trying to
      // revive it. The server_monitor, however, gives up reviving the server after
      // SERVER_MONITOR_MAX_QUICK_REVIVE_FAILURES such failures in a row, for the following reasons.
      // 1. preventing repeated creation of core files.
      // 2. The service cannot be recovered even if revived if the server keeps terminating abnormally within a
      //    short time.

      // The revive time is also recorded when the server is forked below, so a revived server that exits before
      // registering counts as a quick failure too. One that takes longer than the time difference to fail is
      // revived each time, as before.
      bool quick_failure = revived_before && timediff <= SERVER_MONITOR_UNACCEPTABLE_REVIVE_TIMEDIFF_IN_SECS;
      int quick_revive_count = quick_failure ? entry->second.get_quick_revive_count () + 1 : 0;

      if (quick_revive_count < SERVER_MONITOR_MAX_QUICK_REVIVE_FAILURES)
	{
	  out_pid = try_revive_server (entry->second.get_exec_path(), entry->second.get_argv());
	  if (out_pid == -1)
	    {
	      er_log_debug (ARG_FILE_LINE,
			    "[Server Monitor] [%s] Failed to fork server process. Server monitor try to revive server again.",
			    entry->first.c_str());
	      produce_job_internal (job_type::REVIVE_SERVER, pid, "", "", entry->first);
	    }
	  else
	    {
	      entry->second.set_pid (out_pid);
	      set_reviving_pid (server_name, out_pid);
	      /* record the revive time now, not only when the revived server registers. otherwise a revived server
	       * that exits before registering (e.g. it cannot register to master) is revived again and again. */
	      entry->second.set_last_revived_time (std::chrono::steady_clock::now ());
	      /* counted only when forked. a fork failure above is retried without counting it. */
	      entry->second.set_quick_revive_count (quick_revive_count);
	      er_log_debug (ARG_FILE_LINE,
			    "[Server Monitor] [%s] Server monitor is waiting for server to be registered. (pid : %d)",
			    entry->first.c_str(), entry->second.get_pid());
	      produce_job_internal (job_type::CONFIRM_REVIVE_SERVER, out_pid, "", "",
				    entry->first);
	    }
	  return;
	}
      else
	{
	  /* not a debug log: in a release build an operator must be able to see why the server is not revived */
	  std::string event = "Server " + entry->first + " exited within "
			      + std::to_string (SERVER_MONITOR_UNACCEPTABLE_REVIVE_TIMEDIFF_IN_SECS)
			      + " seconds after it was revived, "
			      + std::to_string (SERVER_MONITOR_MAX_QUICK_REVIVE_FAILURES) + " times in a row."
			      + " It will no longer be revived automatically; start it manually if it is not running";
	  std::string detail = "(last pid: " + std::to_string (entry->second.get_pid ()) + ")";
	  MASTER_ER_SET (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HB_PROCESS_EVENT, 2, event.c_str (), detail.c_str ());
	  m_server_entry_map.erase (entry);
	  return;
	}
    }
}

void
server_monitor::check_server_revived (const std::string &server_name, int pid)
{
  int error_code;
  auto entry = m_server_entry_map.find (server_name);

  if (entry != m_server_entry_map.end ())
    {
      if (pid != entry->second.get_pid ())
	{
	  /* the process this job watches has been replaced. another job watches the current one. */
	  return;
	}

      error_code = kill (entry->second.get_pid (), 0);
      if (error_code)
	{
	  if (errno == ESRCH)
	    {
	      /* with the pid. if master also reports the exit, revive_server () ignores the second request. */
	      er_log_debug (ARG_FILE_LINE,
			    "[Server Monitor] [%s] Revived server process can not be found. Server monitor will try to revive server again. (pid : %d)",
			    entry->first.c_str(), entry->second.get_pid());
	      produce_job_internal (job_type::REVIVE_SERVER, pid, "", "", entry->first);
	    }
	  else
	    {
	      er_log_debug (ARG_FILE_LINE,
			    "[Server Monitor] [%s] Failed to revive server due to unknown error from kill() function. It will no longer be revived automatically. (pid : %d)",
			    entry->first.c_str(), entry->second.get_pid());
	      kill (entry->second.get_pid (), SIGKILL);
	      set_reviving_pid (server_name, 0);
	      m_server_entry_map.erase (entry);
	    }
	}
      else if (entry->second.get_need_revive ())
	{
	  // Server revive confirm interval is set to be 1 second to avoid busy waiting.
	  constexpr int SERVER_MONITOR_CONFIRM_REVIVE_INTERVAL_IN_SECS = 1;

	  std::this_thread::sleep_for (std::chrono::seconds (SERVER_MONITOR_CONFIRM_REVIVE_INTERVAL_IN_SECS));

	  produce_job_internal (job_type::CONFIRM_REVIVE_SERVER, pid, "", "",
				entry->first);

	}
      else
	{
	  er_log_debug (ARG_FILE_LINE, "[Server Monitor] [%s] Server revive success. (pid : %d)",
			entry->first.c_str(),
			entry->second.get_pid());
	}
      return;
    }
}

int
server_monitor::try_revive_server (const std::string &exec_path, char *const *argv)
{
  pid_t pid;
  PROCESS_DETACH_INFO detach_info;

  process_detach_prepare (&detach_info, NULL);
  pid = fork ();
  if (pid < 0)
    {
      return -1;
    }
  else if (pid == 0)
    {
      struct sigaction default_action;

      /* this child is a copy of the monitoring thread, which blocks SIGTERM and SIGINT. execv () keeps the signal
       * mask, so give the server the mask cub_master had before the thread was created. Reset the two signals to
       * their default action first: execv () would do it anyway, and until then a signal must not run the handler
       * of cub_master in this copy, which would unlink the unix domain socket file that cub_master still listens on
       * and call exit (), whose destructor would join this copy of the monitoring thread from itself. */
      memset (&default_action, 0, sizeof (default_action));
      default_action.sa_handler = SIG_DFL;
      sigemptyset (&default_action.sa_mask);
      (void) sigaction (SIGTERM, &default_action, NULL);
      (void) sigaction (SIGINT, &default_action, NULL);
      (void) pthread_sigmask (SIG_SETMASK, &m_child_sigmask, NULL);

      /* none of the master's descriptors; the output stays the master's (its console log when the master runs in
       * the background) (CBRD-27443) */
      process_detach_child (&detach_info);
      execv (exec_path.c_str (), argv);
      /* the exec failed. end this copy of cub_master at once, without its atexit handlers or destructors.
       * the parent sees the exit as a quick failure of the revive. */
      _exit (127);
    }
  else
    {
      return pid;
    }
}
void
server_monitor::produce_job_internal (job_type job_type, int pid, const std::string &exec_path,
				      const std::string &args, const std::string &server_name)
{
  std::lock_guard<std::mutex> lock (m_server_monitor_mutex);
  m_job_queue.emplace (job_type, pid, exec_path, args, server_name);
}

void
server_monitor::produce_job (job_type job_type, int pid, const std::string &exec_path,
			     const std::string &args, const std::string &server_name)
{
  produce_job_internal (job_type, pid, exec_path, args, server_name);
  m_monitor_cv_consumer.notify_all();
}

/*
 * get_reviving_pid () - pid of the revived process of a server that has not registered yet
 *   return: pid, or 0 if there is no such process
 *
 * Note: any thread may call it. m_server_entry_map belongs to the monitoring thread.
 */
int
server_monitor::get_reviving_pid (const std::string &server_name)
{
  std::lock_guard<std::mutex> lock (m_server_monitor_mutex);
  auto reviving = m_reviving_pids.find (server_name);

  return reviving != m_reviving_pids.end () ? reviving->second : 0;
}

/*
 * set_reviving_pid () - set the pid that get_reviving_pid () returns. 0 when the process has registered or exited.
 */
void
server_monitor::set_reviving_pid (const std::string &server_name, int pid)
{
  std::lock_guard<std::mutex> lock (m_server_monitor_mutex);

  if (pid > 0)
    {
      m_reviving_pids[server_name] = pid;
    }
  else
    {
      m_reviving_pids.erase (server_name);
    }
}

void
server_monitor::consume_job (job &consume_job)
{
  consume_job = std::move (m_job_queue.front ());
  m_job_queue.pop ();
}

void
server_monitor::process_job (job &consume_job)
{
  switch (consume_job.get_job_type ())
    {
    case job_type::REGISTER_SERVER:
      register_server_entry (consume_job.get_pid(), consume_job.get_exec_path(), consume_job.get_args(),
			     consume_job.get_server_name());

      break;
    case job_type::UNREGISTER_SERVER:
      remove_server_entry (consume_job.get_server_name());
      break;
    case job_type::REVIVE_SERVER:
      revive_server (consume_job.get_server_name(), consume_job.get_pid ());
      break;
    case job_type::CONFIRM_REVIVE_SERVER:
      check_server_revived (consume_job.get_server_name(), consume_job.get_pid ());
      break;
    case job_type::JOB_MAX:
    default:
      assert (false);
      break;
    }
}

server_monitor::job::
job (job_type job_type, int pid, const std::string &exec_path, const std::string &args,
     const std::string &server_name)
  : m_job_type {job_type}
  , m_pid {pid}
  , m_exec_path {exec_path}
  , m_args {args}
  , m_server_name {server_name}
{
}

server_monitor::job_type
server_monitor::job::get_job_type () const
{
  return m_job_type;
}

int
server_monitor::job::get_pid () const
{
  return m_pid;
}

std::string
server_monitor::job::get_exec_path () const
{
  return m_exec_path;
}

std::string
server_monitor::job::get_args () const
{
  return m_args;
}

std::string
server_monitor::job::get_server_name () const
{
  return m_server_name;
}

server_monitor::server_entry::
server_entry (int pid, const std::string &exec_path, const std::string &args,
	      std::chrono::steady_clock::time_point revive_time)
  : m_pid {pid}
  , m_exec_path {exec_path}
  , m_need_revive {false}
  , m_stop_requested {false}
  , m_last_revived_time {revive_time}
  , m_quick_revive_count {0}
{
  if (args.size() > 0)
    {
      proc_make_arg (args);
    }
}

server_monitor::server_entry::~server_entry ()
{
  if (m_argv)
    {
      for (int i = 0; m_argv[i] != nullptr; i++)
	{
	  delete[] m_argv[i];
	}
      m_argv.reset();
    }
}

int
server_monitor::server_entry::get_pid () const
{
  return m_pid;
}

std::string
server_monitor::server_entry::get_exec_path () const
{
  return m_exec_path;
}

char *const *
server_monitor::server_entry::get_argv () const
{
  return m_argv.get ();
}

bool
server_monitor::server_entry::get_need_revive () const
{
  return m_need_revive;
}

std::chrono::steady_clock::time_point
server_monitor::server_entry::get_last_revived_time () const
{
  return m_last_revived_time;
}

void
server_monitor::server_entry::set_pid (int pid)
{
  m_pid = pid;
}

void
server_monitor::server_entry::set_exec_path (const std::string &exec_path)
{
  m_exec_path = exec_path;
}

void
server_monitor::server_entry::set_need_revive (bool need_revive)
{
  m_need_revive = need_revive;
}

bool
server_monitor::server_entry::get_stop_requested () const
{
  return m_stop_requested;
}

void
server_monitor::server_entry::set_stop_requested (bool stop_requested)
{
  m_stop_requested = stop_requested;
}

void
server_monitor::server_entry::set_last_revived_time (std::chrono::steady_clock::time_point revive_time)
{
  m_last_revived_time = revive_time;
}

int
server_monitor::server_entry::get_quick_revive_count () const
{
  return m_quick_revive_count;
}

void
server_monitor::server_entry::set_quick_revive_count (int count)
{
  m_quick_revive_count = count;
}

void
server_monitor::server_entry::proc_make_arg (const std::string &args)
{
  //argv is type of std::unique_ptr<const char *[]>
  m_argv = std::make_unique<char *[]> (args.size () + 1);
  std::istringstream iss (args);
  std::string arg;
  int i = 0;
  while (std::getline (iss, arg, ' '))
    {
      m_argv[i] = new char[arg.size () + 1];
      std::copy (arg.begin (), arg.end (), m_argv[i]);
      m_argv[i][arg.size()] = '\0';
      i++;
    }
  m_argv[i] = NULL;
}
