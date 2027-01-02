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
 * process_util.c - functions for process manipulation
 */

#include "process_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

#if defined(WINDOWS)
#include <string>
#include <Windows.h>
#else
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <signal.h>
#include <time.h>

#include "environment_variable.h"
#include "error_code.h"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/*
 * create_child_process() - create a child process
 *   return: process id of the child process, or 1 if failed
 *   path(in): path to the executable
 *   argv(in): arguments for the executable
 *   wait_flag(in): flag to wait for the child process
 *   stdin_file(in): file name for standard input
 *   stdout_file(in): file name for standard output
 *   stderr_file(in): file name for standard error
 *   exit_status(out): exit status of the child process
 */
int
create_child_process (const char *path, const char *const argv[], int wait_flag, const char *stdin_file,
		      char *stdout_file, char *stderr_file, int *exit_status)
{
#if defined(WINDOWS)
  int new_pid;
  STARTUPINFO start_info;
  PROCESS_INFORMATION proc_info;
  BOOL res;
  int i, cmd_arg_len;
  std::string cmd_arg = "";
  char *cmd_arg_ptr;
  BOOL inherit_flag = FALSE;
  HANDLE hStdIn = INVALID_HANDLE_VALUE;
  HANDLE hStdOut = INVALID_HANDLE_VALUE;
  HANDLE hStdErr = INVALID_HANDLE_VALUE;
  BOOL rc;

  if (exit_status != NULL)
    {
      *exit_status = -1;
    }

  for (i = 0, cmd_arg_len = 0; argv[i]; i++)
    {
      std::string arg = "";

      arg += "\"";
      arg += argv[i];
      arg += "\" ";

      cmd_arg += arg;
      cmd_arg_len += arg.size ();
    }

  cmd_arg_ptr = strdup (cmd_arg.c_str ());

  GetStartupInfo (&start_info);
  start_info.wShowWindow = SW_HIDE;
  start_info.dwFlags = STARTF_USESTDHANDLES;

  if (stdin_file)
    {
      hStdIn = CreateFile (stdin_file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

      if (hStdIn == INVALID_HANDLE_VALUE)
	{
	  assert (false);
	  return 1;
	}

      SetHandleInformation (hStdIn, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
      start_info.hStdInput = hStdIn;
    }
  if (stdout_file)
    {
      hStdOut =
	CreateFile (stdout_file, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      if (hStdOut == INVALID_HANDLE_VALUE)
	{
	  assert (false);
	  return 1;
	}
      SetHandleInformation (hStdOut, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
      start_info.hStdOutput = hStdOut;
    }
  else
    {
      hStdOut = GetStdHandle (STD_OUTPUT_HANDLE);
      start_info.hStdOutput = hStdOut;
    }

  if (stderr_file)
    {
      hStdErr =
	CreateFile (stderr_file, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
		    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      if (hStdErr == INVALID_HANDLE_VALUE)
	{
	  assert (false);
	  return 1;
	}

      SetHandleInformation (hStdErr, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
      start_info.hStdError = hStdErr;
    }
  else
    {
      hStdErr = GetStdHandle (STD_ERROR_HANDLE);
      start_info.hStdError = hStdErr;
    }

  inherit_flag = true;

  res =
    CreateProcess (path, cmd_arg_ptr, NULL, NULL, inherit_flag, CREATE_NO_WINDOW, NULL, NULL, &start_info, &proc_info);
  free (cmd_arg_ptr);

  if (res == FALSE)
    {
      return 1;
    }

  if (hStdIn != INVALID_HANDLE_VALUE)
    {
      rc = CloseHandle (hStdIn);
      if (rc == FALSE)
	{
	  assert (false);
	  return 1;
	}
    }
  if (stdout_file && (hStdOut != INVALID_HANDLE_VALUE))
    {
      rc = CloseHandle (hStdOut);
      if (rc == FALSE)
	{
	  assert (false);
	  return 1;
	}
    }
  if (stderr_file && (hStdErr != INVALID_HANDLE_VALUE))
    {
      rc = CloseHandle (hStdErr);
      if (rc == FALSE)
	{
	  assert (false);
	  return 1;
	}
    }

  new_pid = proc_info.dwProcessId;

  if (wait_flag)
    {
      DWORD status = 0;

      status = WaitForSingleObject (proc_info.hProcess, INFINITE);
      if (status == WAIT_FAILED)
	{
	  assert (false);
	  return 1;
	}
      rc = GetExitCodeProcess (proc_info.hProcess, &status);
      if (rc == FALSE)
	{
	  assert (false);
	  return 1;
	}
      if (exit_status != NULL)
	{
	  *exit_status = status;
	}
      rc = CloseHandle (proc_info.hProcess);
      if (rc == FALSE)
	{
	  assert (false);
	  return 1;
	}
      rc = CloseHandle (proc_info.hThread);
      if (rc == FALSE)
	{
	  assert (false);
	  return 1;
	}
      return 0;
    }
  else
    {
      rc = CloseHandle (proc_info.hProcess);
      if (rc == FALSE)
	{
	  assert (false);
	  return 1;
	}
      rc = CloseHandle (proc_info.hThread);
      if (rc == FALSE)
	{
	  assert (false);
	  return 1;
	}
      return new_pid;
    }
}
#else
  int pid, rc;

  if (exit_status != NULL)
    {
      *exit_status = -1;
    }

  if (wait_flag)
    {
      if (signal (SIGCHLD, SIG_DFL) == SIG_ERR)
	{
	  assert (false);
	  return 1;
	}
    }
  else
    {
      if (signal (SIGCHLD, SIG_IGN) == SIG_ERR)
	{
	  assert (false);
	  return 1;
	}
    }

  pid = fork ();

  if (pid < 0)
    {
      return 1;
    }

  if (pid == 0)
    {
      FILE *fp;

      if (stdin_file != NULL)
	{
	  fp = fopen (stdin_file, "r");
	  if (fp == NULL)
	    {
	      assert (false);
	      return 1;
	    }

	  rc = dup2 (fileno (fp), 0);
	  if (rc == -1)
	    {
	      assert (false);
	      return 1;
	    }
	  rc = fclose (fp);
	  if (rc != 0)
	    {
	      assert (false);
	      return 1;
	    }
	}
      if (stdout_file != NULL)
	{
	  rc = unlink (stdout_file);
	  if (rc == -1)
	    {
	      assert (false);
	      return 1;
	    }
	  fp = fopen (stdout_file, "w");
	  if (fp == NULL)
	    {
	      assert (false);
	      return 1;
	    }
	  rc = dup2 (fileno (fp), 1);
	  if (rc == -1)
	    {
	      assert (false);
	      return 1;
	    }
	  rc = fclose (fp);
	  if (rc != 0)
	    {
	      assert (false);
	      return 1;
	    }
	}
      if (stderr_file != NULL)
	{
	  rc = unlink (stderr_file);
	  if (rc == -1)
	    {
	      assert (false);
	      return 1;
	    }
	  fp = fopen (stderr_file, "w");
	  if (fp == NULL)
	    {
	      assert (false);
	      return 1;
	    }
	  rc = dup2 (fileno (fp), 2);
	  if (rc == -1)
	    {
	      assert (false);
	      return 1;
	    }
	  rc = fclose (fp);
	  if (rc != 0)
	    {
	      assert (false);
	      return 1;
	    }
	}

      rc = execv (path, (char *const *) argv);
      assert (false);
      return rc;
    }

  if (wait_flag)
    {
      int status = 0;

      rc = waitpid (pid, &status, 0);
      if (rc == -1)
	{
	  assert (false);
	  return 1;
	}
      if (exit_status != NULL)
	{
	  if (WIFEXITED (status))
	    {
	      *exit_status = WEXITSTATUS (status);
	    }
	  else
	    {
	      *exit_status = -2;
	    }
	}
      return 0;
    }
  else
    {
      return pid;
    }
}
#endif

/*
 * is_terminated_process() - test if the process is terminated
 *   return: true if the process is terminated, otherwise false
 *   pid(in): process id
 */
bool
is_terminated_process (const int pid)
{
#if defined(WINDOWS)
  HANDLE h_process;

  h_process = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (h_process == NULL)
    {
      return true;
    }

  DWORD exit_code;
  if (GetExitCodeProcess (h_process, &exit_code))
    {
      CloseHandle (h_process);
      return (exit_code != STILL_ACTIVE);
    }
  else
    {
      CloseHandle (h_process);
      return true;
    }
#else /* WINDOWS */
  if (kill (pid, 0) == -1)
    {
      return true;
    }
  else
    {
      return false;
    }
#endif /* WINDOWS */
}

/*
 * terminate_process() - terminate the process of given pid
 *   return: void
 *   pid(in): process id
 */
void
terminate_process (int pid)
{
#if defined(WINDOWS)
  HANDLE phandle;

  phandle = OpenProcess (PROCESS_TERMINATE, FALSE, pid);
  if (phandle)
    {
      TerminateProcess (phandle, 0);
      CloseHandle (phandle);
    }
#else /* ! WINDOWS */
  kill (pid, SIGTERM);
#endif /* ! WINDOWS */
}

#if !defined(WINDOWS)
/* a console log larger than this is moved to <name>.old when a process that writes to it starts */
#define PROCESS_CONSOLE_LOG_MAX_SIZE (16 * 1024 * 1024)

/* the last fallback of process_close_from () closes descriptors below this when the limit of open files is higher
 * (or unlimited), so that it ends in time */
#define PROCESS_CLOSE_FALLBACK_MAX (1024 * 1024)

/* console log of this process relative to the log directory, when it was started in the background */
static char process_Console_name[PATH_MAX] = "";

static void process_close_from (unsigned int first, unsigned int limit);
static void process_drop_inherited (const PROCESS_DETACH_INFO * info, bool keep_stdin);
static void process_prepare_console (const char *path);
static void process_rotate_console_path (const char *path);
static bool process_lock_console (int fd);
static int process_open_console (const char *path);
static void process_dup_console (const char *path);

/*
 * process_console_path () - path of a console log under $CUBRID/log
 *   return: path
 *   path(out): buffer
 *   size(in): size of the buffer
 *   console_name(in): name relative to the log directory, e.g. "server/demodb_console.log"
 */
char *
process_console_path (char *path, size_t size, const char *console_name)
{
  return envvar_logdir_file (path, size, console_name);
}

/*
 * process_detach_prepare () - prepare process_detach_child () before fork
 *   info(out): what the child uses; the child must not allocate or look up anything
 *   console_name(in): console log of the child relative to the log directory, or NULL to keep its output
 */
void
process_detach_prepare (PROCESS_DETACH_INFO * info, const char *console_name)
{
  struct rlimit limit;

  info->fd_limit = PROCESS_CLOSE_FALLBACK_MAX;
  if (getrlimit (RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY
      && limit.rlim_cur < PROCESS_CLOSE_FALLBACK_MAX)
    {
      info->fd_limit = (unsigned int) limit.rlim_cur;
    }

  info->console_path[0] = '\0';
  if (console_name != NULL)
    {
      (void) process_console_path (info->console_path, sizeof (info->console_path), console_name);
      process_prepare_console (info->console_path);
    }
}

/*
 * process_prepare_console () - make a console log ready for a process that starts writing to it
 *   path(in): console log
 *
 * Note: not in a child between fork and exec. Creates the missing directories and tells the caller on its standard
 *       error when the log cannot be written (the output of the process is then dropped). A log that is too large and
 *       that no live process writes to is moved first, so that this creates the new one: the server narrows its umask
 *       later.
 */
static void
process_prepare_console (const char *path)
{
  char dir[PATH_MAX];
  char *slash;
  int fd;

  if (snprintf (dir, sizeof (dir), "%s", path) < (int) sizeof (dir))
    {
      for (slash = strchr (dir + 1, '/'); slash != NULL; slash = strchr (slash + 1, '/'))
	{
	  *slash = '\0';
	  /* the umask decides, as for the directories of the other logs */
	  (void) mkdir (dir, 0777);
	  *slash = '/';
	}
    }

  process_rotate_console_path (path);

  fd = open (path, O_WRONLY | O_CREAT | O_APPEND, 0664);
  if (fd < 0)
    {
      fprintf (stderr, "cannot open the console log %s: %s\n", path, strerror (errno));
      return;
    }
  (void) close (fd);
}

/*
 * process_rotate_console_path () - keep one older file when a console log is too large
 *   path(in): console log
 *
 * Note: every process that writes to a console log holds a shared lock on it (process_open_console), so the
 *       exclusive lock tells that no live process would keep writing to the moved file.
 */
static void
process_rotate_console_path (const char *path)
{
  char old_path[PATH_MAX];
  struct stat opened, current;
  int fd;

  if (snprintf (old_path, sizeof (old_path), "%s.old", path) >= (int) sizeof (old_path))
    {
      return;
    }

  fd = open (path, O_RDWR | O_CLOEXEC);
  if (fd < 0)
    {
      return;
    }
  /* compare the files after locking: another process may have moved this one meanwhile */
  if (fstat (fd, &opened) == 0 && opened.st_size > PROCESS_CONSOLE_LOG_MAX_SIZE && flock (fd, LOCK_EX | LOCK_NB) == 0
      && stat (path, &current) == 0 && current.st_ino == opened.st_ino && current.st_dev == opened.st_dev)
    {
      (void) rename (path, old_path);
    }
  (void) close (fd);
}

/*
 * process_lock_console () - take a shared lock on a console log
 *   return: true if the lock is held
 *   fd(in): descriptor of the log
 *
 * Note: async-signal-safe. Whoever moves the log holds the exclusive lock only for a rename. Anyone who can read the log
 *       can hold it longer, and that must not stop a server or a child, so this gives up after a second.
 */
static bool
process_lock_console (int fd)
{
  struct timespec interval = { 0, 10 * 1000 * 1000 };
  int retry;

  for (retry = 0; retry < 100; retry++)
    {
      if (flock (fd, LOCK_SH | LOCK_NB) == 0)
	{
	  return true;
	}
      if (errno != EWOULDBLOCK && errno != EINTR)
	{
	  return false;
	}
      (void) nanosleep (&interval, NULL);
    }
  return false;
}

/*
 * process_open_console () - open a console log for writing
 *   return: descriptor that holds a shared lock on the log, or -1
 *   path(in): console log
 *
 * Note: async-signal-safe. The lock lasts until every copy of the descriptor is closed, so it also covers what the
 *       process hands to its children. A log that cannot be locked is still used.
 */
static int
process_open_console (const char *path)
{
  struct stat opened, current;
  int fd;
  int retry;

  for (retry = 0;; retry++)
    {
      /* O_RDWR: a shared lock needs a readable descriptor on NFS */
      fd = open (path, O_RDWR | O_CREAT | O_APPEND, 0664);
      if (fd < 0 || !process_lock_console (fd) || retry >= 3)
	{
	  return fd;
	}
      if (fstat (fd, &opened) == 0 && stat (path, &current) == 0 && current.st_ino == opened.st_ino
	  && current.st_dev == opened.st_dev)
	{
	  return fd;
	}
      /* moved between open and flock */
      (void) close (fd);
    }
}

/*
 * process_dup_console () - make a console log the standard output and error
 *   path(in): console log
 *
 * Note: async-signal-safe. When the log cannot be opened the output goes to /dev/null; only when neither can be
 *       opened (the system is out of open files) do standard output and error stay as they were.
 */
static void
process_dup_console (const char *path)
{
  int fd;

  fd = process_open_console (path);
  if (fd < 0)
    {
      fd = open ("/dev/null", O_WRONLY);
    }
  if (fd >= 0)
    {
      (void) dup2 (fd, STDOUT_FILENO);
      (void) dup2 (fd, STDERR_FILENO);
      if (fd > STDERR_FILENO)
	{
	  (void) close (fd);
	}
    }
}

/*
 * process_detach_child () - drop the descriptors of whoever started a background process
 *   info(in): from process_detach_prepare ()
 *
 * Note: called in the child between fork and exec, so only async-signal-safe calls. Standard input becomes
 *       /dev/null, standard output and error the console log (or stay as they are), and every other descriptor
 *       is closed. A failure leaves that descriptor as it was; the exec goes on.
 */
void
process_detach_child (const PROCESS_DETACH_INFO * info)
{
  process_drop_inherited (info, false);
}

/*
 * process_drop_inherited () - the steps of process_detach_child ()
 *   info(in): from process_detach_prepare ()
 *   keep_stdin(in): true when the child reads a pipe on its standard input
 */
static void
process_drop_inherited (const PROCESS_DETACH_INFO * info, bool keep_stdin)
{
  int fd;

  /* close the inherited descriptors before opening any, so that a parent at its limit of open files does not
   * leave a standard descriptor closed or inherited */
  process_close_from (STDERR_FILENO + 1, info->fd_limit);

  /* a closed 0, 1 or 2 would be taken by the next open and receive the output meant for it */
  process_fill_stdio ();

  fd = keep_stdin ? -1 : open ("/dev/null", O_RDONLY);
  if (fd >= 0)
    {
      if (fd != STDIN_FILENO)
	{
	  (void) dup2 (fd, STDIN_FILENO);
	  (void) close (fd);
	}
    }

  if (info->console_path[0] != '\0')
    {
      process_dup_console (info->console_path);
    }
}

/*
 * process_close_from () - close every descriptor from first
 *   first(in): lowest descriptor to close
 *   limit(in): limit of open files, for the last fallback
 *
 * Note: async-signal-safe: raw system calls and stack storage only.
 */
static void
process_close_from (unsigned int first, unsigned int limit)
{
  unsigned int fd;

#if defined(SYS_close_range)
  if (syscall (SYS_close_range, first, ~0U, 0) == 0)
    {
      return;
    }
#endif

#if defined(SYS_getdents64)
  /* close_range is missing or blocked (old kernel, seccomp). list the descriptors the child really has. close first
   * before that: open () needs a free descriptor below the limit of open files, and the caller may have used them
   * all */
  (void) close ((int) first);
  int dir_fd = open ("/proc/self/fd", O_RDONLY | O_DIRECTORY);
  if (dir_fd >= 0)
    {
      char entries[4096] __attribute__ ((aligned (8)));
      long length;
      bool closed_any = true;
      bool listed_all = false;

      /* closing while listing may skip entries, so list again until a pass closes nothing */
      while (closed_any)
	{
	  closed_any = false;
	  if (lseek (dir_fd, 0, SEEK_SET) < 0)
	    {
	      break;
	    }
	  while ((length = syscall (SYS_getdents64, dir_fd, entries, sizeof (entries))) > 0)
	    {
	      long offset = 0;

	      while (offset < length)
		{
		  struct dirent64 *entry = (struct dirent64 *) (entries + offset);
		  const char *digit = entry->d_name;
		  bool numeric = (*digit != '\0');

		  fd = 0;
		  for (; *digit != '\0'; digit++)
		    {
		      if (*digit < '0' || *digit > '9')
			{
			  numeric = false;
			  break;
			}
		      fd = fd * 10 + (unsigned int) (*digit - '0');
		    }
		  if (numeric && fd >= first && fd != (unsigned int) dir_fd)
		    {
		      /* a descriptor that stays in the list because close () fails must not keep this loop going
		       * (valgrind lists its own descriptors and refuses to close them) */
		      if (close ((int) fd) == 0)
			{
			  closed_any = true;
			}
		    }
		  offset += entry->d_reclen;
		}
	    }
	  if (length < 0)
	    {
	      break;
	    }
	  listed_all = !closed_any;
	}
      (void) close (dir_fd);
      if (listed_all)
	{
	  return;
	}
    }
#endif

  for (fd = first; fd < limit; fd++)
    {
      (void) close ((int) fd);
    }
}

/*
 * process_fill_stdio () - open /dev/null on a closed standard descriptor
 *
 * Note: async-signal-safe. A process that calls process_redirect_console () must have the three descriptors open before
 *       it opens anything else. Otherwise a log or a socket gets the number of one of them, and the redirection closes it.
 */
void
process_fill_stdio (void)
{
  int fd;

  for (fd = STDIN_FILENO; fd <= STDERR_FILENO; fd++)
    {
      if (fcntl (fd, F_GETFD) < 0 && errno == EBADF)
	{
	  int null_fd = open ("/dev/null", fd == STDIN_FILENO ? O_RDONLY : O_WRONLY);

	  if (null_fd >= 0 && null_fd != fd)
	    {
	      (void) dup2 (null_fd, fd);
	      (void) close (null_fd);
	    }
	}
    }
}

/*
 * process_is_background () - whether this process runs in the background (PROCESS_BACKGROUND_ENV)
 */
bool
process_is_background (void)
{
  const char *value = getenv (PROCESS_BACKGROUND_ENV);

  return value != NULL && value[0] != '\0';
}

/*
 * process_set_console_name () - name the console log of this process, when it was started in the background
 *   console_name(in): console log relative to the log directory
 *
 * Note: call it early in main, before anything starts a long-lived child (e.g. er_init for the event handler):
 *       the log is made ready here, so that the children and this process write to the same file.
 */
void
process_set_console_name (const char *console_name)
{
  char path[PATH_MAX];

  if (process_is_background ())
    {
      snprintf (process_Console_name, sizeof (process_Console_name), "%s", console_name);
      (void) process_console_path (path, sizeof (path), process_Console_name);
      process_prepare_console (path);
    }
}

/*
 * process_get_console_name () - console log of this process, or NULL when it runs in the foreground
 */
const char *
process_get_console_name (void)
{
  return process_Console_name[0] != '\0' ? process_Console_name : NULL;
}

/*
 * process_redirect_console () - move the standard output and error of a ready background process to its console log
 *   return: NO_ERROR (also when this process runs in the foreground and keeps its output), or ER_FAILED when the
 *           log cannot be opened (the output is then not logged, the process goes on)
 *
 * Note: what a process prints before it is ready (startup errors, recovery notes) still reaches whoever started
 *       it; what it prints afterwards goes to the log, so the starter's pipe sees EOF when the starter exits.
 */
int
process_redirect_console (void)
{
  char path[PATH_MAX];
  int fd;
  int error = NO_ERROR;

  if (process_get_console_name () == NULL)
    {
      return NO_ERROR;
    }
  (void) process_console_path (path, sizeof (path), process_Console_name);

  fflush (stdout);
  fflush (stderr);

  fd = process_open_console (path);
  if (fd < 0)
    {
      error = ER_FAILED;
      /* the last line that still reaches whoever started this process */
      fprintf (stderr, "Cannot open %s (%s); the output of this process is not logged.\n", path, strerror (errno));
      fflush (stderr);
      fd = open ("/dev/null", O_WRONLY);
      if (fd < 0)
	{
	  /* out of open files: the output stays where it was */
	  return error;
	}
    }

  (void) dup2 (fd, STDOUT_FILENO);
  (void) dup2 (fd, STDERR_FILENO);
  if (fd > STDERR_FILENO)
    {
      (void) close (fd);
    }

  fd = open ("/dev/null", O_RDONLY);
  if (fd >= 0 && fd != STDIN_FILENO)
    {
      (void) dup2 (fd, STDIN_FILENO);
      (void) close (fd);
    }

  return error;
}

/*
 * process_open_write_pipe () - popen (command, "w") for a long-lived child, without the caller's descriptors
 *   return: stream to the standard input of the child, or NULL
 *   command(in): shell command
 *   console_name(in): standard output and error of the child relative to the log directory, or NULL to keep them
 *   out_pid(out): pid of the child, for process_close_write_pipe ()
 */
FILE *
process_open_write_pipe (const char *command, const char *console_name, int *out_pid)
{
  PROCESS_DETACH_INFO info;
  int ends[2];
  pid_t pid;
  FILE *fp;

  *out_pid = -1;

  process_detach_prepare (&info, console_name);

  /* close-on-exec at once, so that no child another thread starts meanwhile keeps an end */
  if (pipe2 (ends, O_CLOEXEC) != 0)
    {
      return NULL;
    }

  pid = fork ();
  if (pid < 0)
    {
      (void) close (ends[0]);
      (void) close (ends[1]);
      return NULL;
    }

  if (pid == 0)
    {
      /* keep the read end as standard input; process_detach_child () would replace it with /dev/null */
      if (ends[0] == STDIN_FILENO)
	{
	  if (fcntl (STDIN_FILENO, F_SETFD, 0) < 0)
	    {
	      _exit (127);
	    }
	}
      else if (dup2 (ends[0], STDIN_FILENO) < 0)
	{
	  _exit (127);
	}
      /* an end that took a closed standard descriptor must not stay there: the write end would keep the child
       * from ever seeing EOF */
      if (ends[0] != STDIN_FILENO && ends[0] <= STDERR_FILENO)
	{
	  (void) close (ends[0]);
	}
      if (ends[1] <= STDERR_FILENO)
	{
	  (void) close (ends[1]);
	}
      process_drop_inherited (&info, true);
      execl ("/bin/sh", "sh", "-c", command, (char *) NULL);
      _exit (127);
    }

  (void) close (ends[0]);
  fp = fdopen (ends[1], "w");
  if (fp == NULL)
    {
      (void) close (ends[1]);
      (void) waitpid (pid, NULL, 0);
      return NULL;
    }

  *out_pid = (int) pid;
  return fp;
}

/*
 * create_background_process () - create a child process that outlives its parent's caller
 *   return: process id of the child, or 1 if failed (as create_child_process)
 *   path(in): path to the executable
 *   argv(in): arguments for the executable
 *   console_name(in): standard output and error of the child relative to the log directory, or NULL to keep them
 *
 * Note: the child is not waited for (SIGCHLD is ignored so that it leaves no zombie), gets /dev/null as standard
 *       input and none of the other descriptors of the parent.
 */
int
create_background_process (const char *path, const char *const argv[], const char *console_name)
{
  PROCESS_DETACH_INFO info;
  pid_t pid;

  if (signal (SIGCHLD, SIG_IGN) == SIG_ERR)
    {
      assert (false);
      return 1;
    }

  process_detach_prepare (&info, console_name);

  pid = fork ();
  if (pid < 0)
    {
      return 1;
    }

  if (pid == 0)
    {
      process_detach_child (&info);
      (void) execv (path, (char *const *) argv);
      _exit (127);
    }

  return (int) pid;
}

/*
 * process_close_write_pipe () - pclose () for process_open_write_pipe ()
 *   return: exit status of the child as waitpid reports it, or -1
 */
int
process_close_write_pipe (FILE * fp, int pid)
{
  int status = -1;

  (void) fclose (fp);
  if (pid > 0)
    {
      while (waitpid ((pid_t) pid, &status, 0) < 0 && errno == EINTR)
	{
	  ;
	}
    }

  return status;
}
#endif /* !WINDOWS */
