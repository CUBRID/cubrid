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

/*
 * cas_server_support.cpp - what the CAS request code had from its broker and its process, given by cub_server
 *
 * A CAS read its configuration from broker shared memory (shm_appl) and kept its per-connection scratch in a
 * CAS slot (as_info).  In the server a session is a thread: as_info is the thread's slot, the configuration is
 * the session's copy of what its broker sent with the handoff (cas_session_cfg), and shm_appl is one read-only
 * stub for the fields no broker configures here.  The session's SQL, slow and DDL logs are named after its
 * broker and an index it holds while it writes them; the access log and the ACCESS_CONTROL check of a CAS are
 * here too.  sql_log2 stays off: it redirects fd 1, which is the process's.
 */

#if defined (SERVER_MODE)

#include <semaphore.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "broker_config.h"
#include "broker_filename.h"	/* make_abs_path */
#include "broker_shm.h"		/* uw_sem_* declarations */
#include "broker_util.h"	/* trim */
#include "cas_common.h"
#include "cas_common_function.h"	/* cas_common_bind_value_crash_dump */
#include "cas_common_main.h"	/* cas_shutdown_signo */
#include "cas_common_vars.h"
#include "cas_dispatch.h"	/* the server-support API declarations */
#include "cas_log.h"
#include "cas_net_buf.h"
#include "cas_sql_log2.h"
#include "environment_variable.h"
#include "fault_injection.h"	/* UNIT_TEST_STEP */
#include "system_parameter.h"
#include "trigger_manager.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* ------------------------------------------------------------------ */
/* shm stubs                                                          */
/* ------------------------------------------------------------------ */

static T_SHM_APPL_SERVER cas_Shm_stub;

/* cub_cas sets it from SIGTERM/SIGINT to leave its loops; a folded session is stopped through its transport instead */
volatile sig_atomic_t cas_shutdown_signo = 0;
static thread_local T_APPL_SERVER_INFO cas_As_slot;
static thread_local int cas_Log_lease_fd = -1;
#if defined (CUBRID_UNIT_TEST_ENABLED)
static thread_local int bridge_lease_next = 0;	/* the index (from 1) the session tries next */
#endif
/* which sessions write the SQL log: the session's user (empty until its db_info is read), its client address,
 * and the SQL_LOG mode broker_changer gave this session alone (seq 0: none) */
static thread_local char cas_Log_user[SRV_CON_DBUSER_SIZE + 1];
static thread_local char cas_Log_client_ip[16];
static thread_local cubconn::adoption::session_log_own cas_Log_own;

/* The statement a session executes, for the crash handler.  A session's thread owns one node of a list that
 * only grows: a node is never freed and its next never changes, so a handler in any thread walks the list
 * with no lock.  The owner publishes a statement as a pointer and a length, the length last, and takes the
 * length away before the memory is freed; the handler copies the bytes with a system call, which fails on
 * memory that is gone where a read through the pointer would fault. */
struct alignas (64) cas_crash_slot
{
  cas_crash_slot *next;
  std::atomic<int> in_use;
  std::atomic<unsigned int> session_id;
  std::atomic<int> tran_index;
  std::atomic<int> log_index;	/* N of the session's <broker>_<N>.sql.log, 0 when it has none */
  char db_user[SRV_CON_DBUSER_SIZE + 1];
  char client_ip[16];
  char broker_name[BROKER_NAME_LEN];
  std::atomic<const char *> sql;
  std::atomic<int> sql_size;
  std::atomic<bool> sql_framed;	/* sql is the request's arguments, each a size and a statement (execute_batch) */
  std::atomic<const char *> bind;	/* the request's bytes from its first bind argument on */
  std::atomic<int> bind_size;
};
static std::atomic<cas_crash_slot *> cas_Crash_slots { nullptr };
static thread_local cas_crash_slot *cas_Crash_slot = nullptr;
static const int CAS_CRASH_COPY_MAX = 16 * 1024;	/* of a statement, and of a request's bind values */

static void cas_server_crash_sql_dump (int fd);
static void cas_server_crash_slot_begin (const char *broker);
static void cas_server_crash_slot_end (void);
#if defined (CUBRID_UNIT_TEST_ENABLED)
static const void *bridge_crash_dump_node = nullptr;	/* the node the crash handler is at */
static const void *bridge_crash_new_node = nullptr;	/* the node a session allocated last */
#endif

void
cas_server_speaker_boot_init (const char *db_name)
{
  T_SHM_APPL_SERVER *shm = &cas_Shm_stub;
  struct sigaction act;

  (void) db_name;

  std::memset (shm, 0, sizeof (*shm));

  /* what no broker configures for a session of the server; the rest is cas_session_cfg */
  std::strncpy (shm->broker_name, "cub_server", BROKER_NAME_LEN - 1);
  shm->keep_connection = KEEP_CON_ON;
  shm->sql_log2 = 0;
  shm->access_mode = READ_WRITE_ACCESS_MODE;
  shm->replica_only_flag = OFF;
  shm->cas_rctime = 0;
  shm->job_queue_size = 0;

  shm_appl = shm;
  program_name = "cub_server";
  cas_shard_flag = OFF;

  /* get_cubrid_file () fills the path table on first use: fill it here, before the sessions read it at once */
  {
    char tmp_dir[BROKER_PATH_MAX];
    (void) get_cubrid_file (FID_CAS_TMP_DIR, tmp_dir, BROKER_PATH_MAX);
  }

  /* the SQL log's flush timer of a session signals the session's thread (cas_log.c); the handler tells its
   * own signals by their value and returns on any other */
  std::memset (&act, 0, sizeof (act));
  act.sa_sigaction = cas_log_sigusr2_handler;
  sigemptyset (&act.sa_mask);
  act.sa_flags = SA_SIGINFO | SA_RESTART;
  (void) sigaction (SIGUSR2, &act, NULL);

  er_set_crash_dump_hook (cas_server_crash_sql_dump);
}

/* true when list, comma separated, is empty or has name; a list entry that ends in '*' names every name that
 * starts with what stands before it (a client address by its leading octets) */
static bool
cas_server_sql_log_list_has (const char *list, const char *name)
{
  if (list[0] == '\0')
    {
      return true;
    }
  for (const char *entry = list; *entry != '\0';)
    {
      const char *end = std::strchr (entry, ',');
      std::size_t length = end != NULL ? (std::size_t) (end - entry) : std::strlen (entry);

      while (length > 0 && std::isspace ((unsigned char) entry[0]))
	{
	  entry++, length--;
	}
      while (length > 0 && std::isspace ((unsigned char) entry[length - 1]))
	{
	  length--;
	}
      if (length > 0 && entry[length - 1] == '*'
	  ? strncasecmp (entry, name, length - 1) == 0
	  : (length > 0 && std::strlen (name) == length && strncasecmp (entry, name, length) == 0))
	{
	  return true;
	}
      if (end == NULL)
	{
	  break;
	}
      entry = end + 1;
    }
  return false;
}

/* the SQL_LOG mode this session works with: its own when broker_changer gave it one after the broker's SQL_LOG
 * setting last changed, else the broker's when the setting names its user and its address, else none */
static int
cas_server_sql_log_mode (const cubconn::adoption::session_config *config)
{
  if (cas_Log_own.seq > config->sql_log_seq)
    {
      return cas_Log_own.sql_log_mode;
    }
  if ((config->sql_log_user[0] != '\0'
       && (cas_Log_user[0] == '\0' || !cas_server_sql_log_list_has (config->sql_log_user, cas_Log_user)))
      || !cas_server_sql_log_list_has (config->sql_log_client_ip, cas_Log_client_ip))
    {
      return SQL_LOG_MODE_NONE;
    }
  return config->sql_log_mode;
}

/* the session takes the configuration its broker sent: at its start, and at a request boundary after
 * broker_changer changed it.  Only the session's thread reads and writes cas_session_cfg and its slot. */
static void
cas_server_session_config_apply (const cubconn::adoption::session_config *config, bool at_start)
{
  T_APPL_SERVER_INFO *slot = &cas_As_slot;
  const int sql_log_mode = cas_server_sql_log_mode (config);

  if (!at_start)
    {
      /* as broker_changer told every CAS: the logs are opened again at the mode and directory of now */
      if (slot->cur_sql_log_mode != sql_log_mode
	  || std::strcmp (cas_session_cfg.log_dir, config->log_dir) != 0)
	{
	  slot->cas_log_reset = CAS_LOG_RESET_REOPEN;
	}
      if (slot->cur_slow_log_mode != config->slow_log_mode
	  || std::strcmp (cas_session_cfg.slow_log_dir, config->slow_log_dir) != 0)
	{
	  slot->cas_slow_log_reset = CAS_LOG_RESET_REOPEN;
	}
      if (cas_session_cfg.trigger_action_flag != config->trigger_action_flag)
	{
	  (void) tr_set_execution_state (config->trigger_action_flag != 0);
	}
    }

  cas_session_cfg = *config;
  slot->cur_sql_log_mode = (char) sql_log_mode;
  slot->cur_slow_log_mode = (char) config->slow_log_mode;
  slot->cur_statement_pooling = config->statement_pooling ? ON : OFF;
  slot->cci_default_autocommit = (char) config->cci_default_autocommit;
  stripped_column_name = (char) config->stripped_column_name;
  set_net_buf_size ();
}

void
cas_server_session_config_take (void)
{
  cubconn::adoption::session_config config;

  if (cubconn::adoption::registry_take_config (config, cas_Log_own))
    {
      cas_server_session_config_apply (&config, false);
      UNIT_TEST_STEP ("conf.take.applied");
    }
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* the calling session thread's copies of its conf and its own SQL_LOG mode, and the mode it writes */
int
bridge_cas_session_conf (cubconn::adoption::session_config *config, cubconn::adoption::session_log_own *own)
{
  *config = cas_session_cfg;
  *own = cas_Log_own;
  return cas_As_slot.cur_sql_log_mode;
}
#endif

/* the session read its db_info: SQL_LOG_USER is decided from here on, and the crash handler names the user */
void
cas_server_session_user (const char *db_user)
{
  T_APPL_SERVER_INFO *slot = &cas_As_slot;

  snprintf (cas_Log_user, sizeof (cas_Log_user), "%s", db_user);
  if (cas_Crash_slot != nullptr)
    {
      std::memcpy (cas_Crash_slot->db_user, cas_Log_user, sizeof (cas_Log_user));
    }
  const int sql_log_mode = cas_server_sql_log_mode (&cas_session_cfg);
  if (slot->cur_sql_log_mode != sql_log_mode)
    {
      slot->cur_sql_log_mode = (char) sql_log_mode;
      if (shm_as_index >= 0)
	{
	  cas_log_open (broker_name);
	}
    }
}

/* per adopted session: point the CAS globals at this thread's slot */
void
cas_server_session_slot_begin (int client_type, int client_version, const char *driver_info, const char *broker,
			       const char *client_ip, const cubconn::adoption::session_config *config)
{
  T_APPL_SERVER_INFO *slot = &cas_As_slot;

  cas_Log_user[0] = '\0';
  snprintf (cas_Log_client_ip, sizeof (cas_Log_client_ip), "%s", client_ip);
  cas_Log_own = { 0, 0 };

  std::memset (slot, 0, sizeof (*slot));
  CON_STATUS_LOCK_INIT (slot);

  slot->service_flag = ON;
  slot->con_status = CON_STATUS_IN_TRAN;	/* connect starts in-tran (cas_common_main.c:136) */
  slot->cur_keep_con = KEEP_CON_ON;	/* driver_session raises it to AUTO for an AUTO broker's session */
  slot->cas_change_mode = CAS_CHANGE_MODE_DEFAULT;
  slot->auto_commit_mode = FALSE;
  slot->cur_sql_log2 = 0;
  slot->isolation_level = CAS_USE_DEFAULT_DB_PARAM;
  slot->lock_timeout = CAS_USE_DEFAULT_DB_PARAM;
  slot->clt_version = client_version;
  slot->cas_client_type = (char) client_type;
  std::memcpy (slot->driver_info, driver_info, SRV_CON_CLIENT_INFO_SIZE);
  slot->fn_status = FN_STATUS_CONN;

  as_info = slot;
  snprintf (broker_name, sizeof (broker_name), "%s", broker);
  shm_as_index = 0;
  cas_server_session_config_apply (config, true);
  cas_server_crash_slot_begin (broker);

  /* per-connection CAS globals that cas_common_main.c's session setup used
   * to (re)initialize */
  cas_client_type = (char) client_type;
  errors_in_transaction = 0;
  is_first_request = true;
  con_status_before_check_cas = -1;
  query_cancel_flag = 0;
  cas_info_size = CAS_INFO_SIZE;
}

/* A CAS wrote <broker>_<its number>.sql.log; a session writes <broker>_<N>.sql.log, N the lowest index no
 * session of that broker holds.  One broker hands sessions to several servers and its sessions outlive its
 * restart, so the index is held as a lock on a file of the host: flock belongs to the open file description,
 * which excludes the threads of one server as well as other servers, and the kernel drops it when a server
 * dies.  The files are never removed: a new inode would stand beside a held lock. */
int
cas_server_session_log_begin (void)
{
  char directory[BROKER_PATH_MAX];
  char path[BROKER_PATH_MAX];

  assert (cas_Log_lease_fd < 0);
  if (broker_name[0] == '\0' || std::strchr (broker_name, '/') != NULL)
    {
      return -1;
    }
  envvar_vardir_file (directory, sizeof (directory), "cas_log_slots");
  if (mkdir (directory, 0770) != 0 && errno != EEXIST)
    {
      return -1;
    }
#if defined (CUBRID_UNIT_TEST_ENABLED)
  bridge_lease_next = 1;
#endif
  UNIT_TEST_STEP ("lease.begun");

  for (int index = 0; index < INT_MAX; index++)
    {
      int result;

      if ((std::size_t) snprintf (path, sizeof (path), "%s/%s_%d.lock", directory, broker_name, index + 1)
	  >= sizeof (path))
	{
	  return -1;
	}
      int fd = open (path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0660);
      if (fd < 0)
	{
	  return -1;
	}
      do
	{
	  result = flock (fd, LOCK_EX | LOCK_NB);
	}
      while (result < 0 && errno == EINTR);
      if (result == 0)
	{
	  cas_Log_lease_fd = fd;
	  shm_as_index = index;
#if defined (CUBRID_UNIT_TEST_ENABLED)
	  bridge_lease_next = index + 1;
#endif
	  UNIT_TEST_STEP ("lease.tried");
	  return 0;
	}
      const int lock_errno = errno;
      close (fd);
#if defined (CUBRID_UNIT_TEST_ENABLED)
      bridge_lease_next = index + 2;
#endif
      UNIT_TEST_STEP ("lease.tried");
      if (lock_errno != EWOULDBLOCK)
	{
	  return -1;
	}
    }
  return -1;
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* a unit test reads the calling session thread's lease: held or not, its index (shm_as_index) and the next try */
bool
bridge_lease_state (int *index, int *next)
{
  *index = shm_as_index;
  *next = bridge_lease_next;
  return cas_Log_lease_fd >= 0;
}
#endif

/* the session closed its logs: its index is free for the next session of the broker */
void
cas_server_session_slot_end (void)
{
  if (as_info == &cas_As_slot)
    {
      cas_server_crash_slot_end ();
      cas_log_timer_final ();
      CON_STATUS_LOCK_DESTROY (&cas_As_slot);
      as_info = NULL;
      if (cas_Log_lease_fd >= 0)
	{
	  close (cas_Log_lease_fd);
	  cas_Log_lease_fd = -1;
	}
      shm_as_index = 0;
    }
}

/* ------------------------------------------------------------------ */
/* the statements in execution, for the crash handler                 */
/* ------------------------------------------------------------------ */

static void
cas_server_crash_slot_begin (const char *broker)
{
  cas_crash_slot *slot;

  assert (cas_Crash_slot == nullptr);
  for (slot = cas_Crash_slots.load (std::memory_order_acquire); slot != nullptr; slot = slot->next)
    {
      int unused = 0;
      if (slot->in_use.load (std::memory_order_relaxed) == 0
	  && slot->in_use.compare_exchange_strong (unused, 1, std::memory_order_acq_rel))
	{
	  UNIT_TEST_STEP ("crash.acquired");
	  break;
	}
    }
  if (slot == nullptr)
    {
      void *memory = NULL;

      if (posix_memalign (&memory, alignof (cas_crash_slot), sizeof (cas_crash_slot)) != 0)
	{
	  return;		/* the session's statements are not in a crash record */
	}
      slot = placement_new ((cas_crash_slot *) memory);
      slot->in_use.store (1, std::memory_order_relaxed);
#if defined (CUBRID_UNIT_TEST_ENABLED)
      bridge_crash_new_node = slot;
#endif
      UNIT_TEST_STEP ("crash.alloc");
      slot->next = cas_Crash_slots.load (std::memory_order_relaxed);
      while (!cas_Crash_slots.compare_exchange_weak (slot->next, slot, std::memory_order_acq_rel))
	{
	}
      UNIT_TEST_STEP ("crash.pushed");
    }
  slot->sql_size.store (0, std::memory_order_relaxed);
  slot->bind_size.store (0, std::memory_order_relaxed);
  slot->session_id.store (0, std::memory_order_relaxed);
  slot->tran_index.store (-1, std::memory_order_relaxed);
  slot->log_index.store (0, std::memory_order_relaxed);
  slot->db_user[0] = '\0';
  std::memcpy (slot->client_ip, cas_Log_client_ip, sizeof (slot->client_ip));
  snprintf (slot->broker_name, sizeof (slot->broker_name), "%s", broker);
  cas_Crash_slot = slot;
}

static void
cas_server_crash_slot_end (void)
{
  if (cas_Crash_slot != nullptr)
    {
      cas_server_crash_sql_end ();
      cas_Crash_slot->in_use.store (0, std::memory_order_release);
      cas_Crash_slot = nullptr;
      UNIT_TEST_STEP ("crash.release");
    }
}

/* the session logged in: its id, its transaction and the number of its SQL log file */
void
cas_server_crash_slot_session (unsigned int session_id, int tran_index)
{
  if (cas_Crash_slot != nullptr)
    {
      cas_Crash_slot->session_id.store (session_id, std::memory_order_relaxed);
      cas_Crash_slot->tran_index.store (tran_index, std::memory_order_relaxed);
      cas_Crash_slot->log_index.store (shm_as_index + 1, std::memory_order_relaxed);
      UNIT_TEST_STEP ("crash.ident");
    }
}

/* The session starts to compile or execute sql; bind is the request's bytes from its first bind argument on,
 * NULL when it has none.  Both stay allocated until cas_server_crash_sql_end. */
void
cas_server_crash_sql_begin (const char *sql, int sql_size, const char *bind, int bind_size, bool framed)
{
  cas_crash_slot *slot = cas_Crash_slot;

  if (slot == nullptr || sql == NULL || sql_size <= 0)
    {
      return;
    }
  slot->sql_size.store (0, std::memory_order_relaxed);
  slot->bind_size.store (0, std::memory_order_relaxed);
  UNIT_TEST_STEP ("crash.begin");
  slot->sql.store (sql, std::memory_order_relaxed);
  slot->sql_framed.store (framed, std::memory_order_relaxed);
  slot->bind.store (bind, std::memory_order_relaxed);
  slot->bind_size.store (bind != NULL && bind_size > 0 ? bind_size : 0, std::memory_order_relaxed);
  UNIT_TEST_STEP ("crash.ptr");
  slot->sql_size.store (sql_size, std::memory_order_release);
  UNIT_TEST_STEP ("crash.len");
}

/* before the statement's text or the request's buffer is freed or used again */
void
cas_server_crash_sql_end (void)
{
  cas_crash_slot *slot = cas_Crash_slot;

  if (slot != nullptr)
    {
      slot->sql_size.store (0, std::memory_order_release);
      slot->bind_size.store (0, std::memory_order_relaxed);
      UNIT_TEST_STEP ("crash.clear");
    }
}

static void
cas_server_crash_write (int fd, const char *text, std::size_t size)
{
  while (size > 0)
    {
      ssize_t n = write (fd, text, size);
      if (n <= 0)
	{
	  return;
	}
      text += n;
      size -= (std::size_t) n;
    }
}

/* copies size bytes at address, which another thread may have freed, into buffer through a pipe: write fails
 * on memory that is gone where a read through the pointer would fault.  The bytes copied, -1 when none could
 * be read. */
static int
cas_server_crash_copy (const int *pipe_fd, char *buffer, const char *address, int size)
{
  int copied = 0;

  while (copied < size)
    {
      /* a pipe holds a page at least */
      ssize_t written = write (pipe_fd[1], address + copied, (std::size_t) std::min (size - copied, 4096));
      if (written <= 0)
	{
	  break;
	}
      ssize_t taken = read (pipe_fd[0], buffer + copied, (std::size_t) written);
      if (taken != written)
	{
	  break;
	}
      copied += (int) taken;
    }
  return copied > 0 || size == 0 ? copied : -1;
}

/* er_print_crash_callstack's hook: the statements the sessions were executing, into the crash callstack file.
 * It runs in the signal handler of the thread that crashed while the other threads run on: it reads the
 * nodes, which are never freed, and copies what they point to with a system call.  A session that went on to
 * its next request meanwhile may be written with a cut or mixed statement; the thread that crashed is not
 * such a one. */
static void
cas_server_crash_sql_dump (int fd)
{
  /* one handler writes at a time: two threads that fault at once with different signals both get here, and the
   * copy buffer and the bind dump's are this function's; the later one leaves the statements out */
  static std::atomic_flag dumping = ATOMIC_FLAG_INIT;
  static char copy[CAS_CRASH_COPY_MAX];	/* a signal stack has no room for it */
  char line[256];
  int count = 0;
  int pipe_fd[2];

  if (dumping.test_and_set (std::memory_order_acquire))
    {
      return;
    }
  if (pipe (pipe_fd) != 0)
    {
      return;
    }

  cas_crash_slot *head = cas_Crash_slots.load (std::memory_order_acquire);
  UNIT_TEST_STEP ("crash.dump.head");
  for (cas_crash_slot *slot = head; slot != nullptr; slot = slot->next)
    {
#if defined (CUBRID_UNIT_TEST_ENABLED)
      bridge_crash_dump_node = slot;
#endif
      UNIT_TEST_STEP ("crash.dump.pick");
      const int in_use = slot->in_use.load (std::memory_order_acquire);
      UNIT_TEST_STEP (in_use != 0 ? "crash.dump.inuse" : "crash.dump.unused");
      if (in_use == 0)
	{
	  continue;
	}
      const int sql_size = slot->sql_size.load (std::memory_order_acquire);
      UNIT_TEST_STEP (sql_size > 0 ? "crash.dump.len" : "crash.dump.nolen");
      if (sql_size <= 0)
	{
	  continue;
	}
      const char *sql = slot->sql.load (std::memory_order_relaxed);
      const char *bind = slot->bind.load (std::memory_order_relaxed);
      const int bind_size = slot->bind_size.load (std::memory_order_relaxed);
      UNIT_TEST_STEP ("crash.dump.ptr");

      if (count++ == 0)
	{
	  static const char title[] = "SQL in execution :\n";
	  cas_server_crash_write (fd, title, sizeof (title) - 1);
	}
      int n = snprintf (line, sizeof (line), "session %u tran %d user %.*s client %.15s broker %.*s id %d sql (%d bytes)\n",
			slot->session_id.load (std::memory_order_relaxed),
			slot->tran_index.load (std::memory_order_relaxed), (int) sizeof (slot->db_user) - 1,
			slot->db_user, slot->client_ip, (int) sizeof (slot->broker_name) - 1, slot->broker_name,
			slot->log_index.load (std::memory_order_relaxed), sql_size);
      cas_server_crash_write (fd, line, (std::size_t) std::min (n, (int) sizeof (line) - 1));

      int copied = cas_server_crash_copy (pipe_fd, copy, sql, std::min (sql_size, CAS_CRASH_COPY_MAX));
      if (copied < 0)
	{
	  static const char gone[] = "(the statement could not be read)";
	  cas_server_crash_write (fd, gone, sizeof (gone) - 1);
	}
      else if (slot->sql_framed.load (std::memory_order_relaxed))
	{
	  /* execute_batch: a statement a line, each after its 4-byte size and ending in its NUL */
	  int pos = 0;
	  while (pos + 4 <= copied)
	    {
	      const unsigned char *size_bytes = (const unsigned char *) copy + pos;
	      const int size = (int) ((size_bytes[0] << 24) | (size_bytes[1] << 16) | (size_bytes[2] << 8) | size_bytes[3]);
	      if (size < 0 || size > copied - pos - 4)
		{
		  break;
		}
	      if (pos > 0)
		{
		  cas_server_crash_write (fd, "\n", 1);
		}
	      pos += 4;
	      cas_server_crash_write (fd, copy + pos, strnlen (copy + pos, (std::size_t) size));
	      pos += size;
	    }
	  if (copied < sql_size)
	    {
	      static const char cut[] = " ...(cut)";
	      cas_server_crash_write (fd, cut, sizeof (cut) - 1);
	    }
	}
      else
	{
	  cas_server_crash_write (fd, copy, (std::size_t) copied);
	  if (copied < sql_size)
	    {
	      static const char cut[] = " ...(cut)";
	      cas_server_crash_write (fd, cut, sizeof (cut) - 1);
	    }
	}
      cas_server_crash_write (fd, "\n", 1);

      if (bind_size > 0)
	{
	  copied = cas_server_crash_copy (pipe_fd, copy, bind, std::min (bind_size, CAS_CRASH_COPY_MAX));
	  if (copied > 0)
	    {
	      cas_common_bind_value_crash_dump (fd, copy, copied);
	    }
	  if (copied < bind_size)
	    {
	      n = snprintf (line, sizeof (line), " (bind values: %d of %d bytes read)\n", copied < 0 ? 0 : copied,
			    bind_size);
	      cas_server_crash_write (fd, line, (std::size_t) n);
	    }
	}
      UNIT_TEST_STEP ("crash.dump.copied");
    }
  UNIT_TEST_STEP ("crash.dump.done");
  if (count > 0)
    {
      cas_server_crash_write (fd, "\n", 1);
    }
  close (pipe_fd[0]);
  close (pipe_fd[1]);
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* a unit test drives a session's node and the crash handler as the session thread and the handler do */
void
bridge_crash_slot_begin (const char *broker)
{
  cas_server_crash_slot_begin (broker);
}

void
bridge_crash_slot_end (void)
{
  cas_server_crash_slot_end ();
}

void
bridge_crash_sql_dump (int fd)
{
  cas_server_crash_sql_dump (fd);
}

/* the calling thread's node (NULL: none) */
const void *
bridge_crash_slot_mine (void)
{
  return cas_Crash_slot;
}

/* the node a session allocated last, before it is in the list */
const void *
bridge_crash_slot_new (void)
{
  return bridge_crash_new_node;
}

/* the nodes of the list, from its head; their number */
std::size_t
bridge_crash_slots (const void **nodes, std::size_t max)
{
  std::size_t count = 0;
  for (cas_crash_slot *slot = cas_Crash_slots.load (std::memory_order_acquire); slot != nullptr && count < max;
       slot = slot->next)
    {
      nodes[count++] = slot;
    }
  return count;
}

/* what a node shows the handler */
void
bridge_crash_slot_read (const void *node, int *in_use, unsigned int *session_id, int *sql_size, const char **sql)
{
  const cas_crash_slot *slot = (const cas_crash_slot *) node;
  *in_use = slot->in_use.load ();
  *session_id = slot->session_id.load ();
  *sql_size = slot->sql_size.load ();
  *sql = slot->sql.load ();
}

std::size_t
bridge_crash_slot_size (void)
{
  return sizeof (cas_crash_slot);
}

/* the node a handler is at (NULL before its first) */
const void *
bridge_crash_dump_at (void)
{
  return bridge_crash_dump_node;
}
#endif

/* ------------------------------------------------------------------ */
/* ACCESS_CONTROL: the db:dbuser:ip check a CAS made, at session        */
/* establishment.  The file is a broker's ACCESS_CONTROL_FILE:          */
/* [%BROKER] sections of "dbname:dbuser:ipfile[,ipfile]" lines, ip      */
/* files under $CUBRID/conf.  Names match without case, '*' is any,     */
/* an ip matches by its leading octets, and 127.0.0.1 always passes.    */
/* A file that is missing or cannot be read in full allows nobody       */
/* else.                                                                */
/* ------------------------------------------------------------------ */

struct cas_acl_rule
{
  std::string dbname;
  std::string dbuser;
  std::vector<unsigned char> addresses;	/* IP_BYTE_COUNT bytes per entry */
};

typedef std::map<std::string, std::vector<cas_acl_rule>> cas_acl_table;	/* by broker section, lower case */

/* A check reads the table under cas_Acl_mutex.  A load reads the file with only cas_Acl_load_mutex held and
 * puts its table in under cas_Acl_mutex: a check is decided by one table as a whole and does not wait for
 * the file, and the loads take turns, so a later load's table is not replaced by an earlier load's. */
static std::mutex cas_Acl_load_mutex;
static std::mutex cas_Acl_mutex;
static cas_acl_table cas_Acl_table;
static bool cas_Acl_loaded = false;
static bool cas_Acl_load_failed = false;

static std::string
cas_acl_lower (const char *s)
{
  std::string out (s);
  for (char &c : out)
    {
      c = (char) tolower ((unsigned char) c);
    }
  return out;
}

/* one ip list file, same accept rules as access_control_read_ip_info */
static int
cas_acl_read_ip_file (const char *path, std::vector<unsigned char> &addresses)
{
  FILE *fp = fopen (path, "r");
  char buf[LINE_MAX];

  if (fp == NULL)
    {
      return -1;
    }

  while (fgets (buf, (int) sizeof (buf), fp) != NULL)
    {
      char *p = strchr (buf, '#');
      char *save = NULL;
      unsigned char entry[IP_BYTE_COUNT] = { 0, 0, 0, 0, 0 };
      int i;

      if (p != NULL)
	{
	  *p = '\0';
	}
      trim (buf);
      if (buf[0] == '\0')
	{
	  continue;
	}

      char *token = strtok_r (buf, ".", &save);
      for (i = 0; i < 4; i++)
	{
	  if (token == NULL)
	    {
	      fclose (fp);
	      return -1;
	    }
	  if (strcmp (token, "*") == 0)
	    {
	      break;
	    }
	  char *end = NULL;
	  long adr = strtol (token, &end, 10);
	  if (end == token || *end != '\0' || adr < 0 || adr > 255)
	    {
	      fclose (fp);
	      return -1;
	    }
	  entry[1 + i] = (unsigned char) adr;
	  token = strtok_r (NULL, ".", &save);
	}
      entry[0] = (unsigned char) i;	/* number of significant octets; 0 = any */

      addresses.insert (addresses.end (), entry, entry + IP_BYTE_COUNT);
    }

  fclose (fp);
  return 0;
}

/* read the whole ACCESS_CONTROL_FILE; false when it is missing or any part of it cannot be read */
static bool
cas_acl_parse (cas_acl_table &table)
{
  const char *file = prm_get_string_value (PRM_ID_CAS_ACCESS_CONTROL_FILE);
  char buf[1024];
  char path_buf[BROKER_PATH_MAX];
  std::string current_section;

  if (file == NULL || file[0] == '\0')
    {
      return false;
    }
  FILE *fp = fopen (file, "r");
  if (fp == NULL)
    {
      return false;
    }

  bool ok = true;
  while (ok && fgets (buf, (int) sizeof (buf), fp) != NULL)
    {
      char *p = strchr (buf, '#');
      if (p != NULL)
	{
	  *p = '\0';
	}
      trim (buf);
      if (buf[0] == '\0')
	{
	  continue;
	}

      size_t len = strlen (buf);
      if (strncmp (buf, "[%", 2) == 0 && buf[len - 1] == ']')
	{
	  buf[len - 1] = '\0';
	  current_section = cas_acl_lower (buf + 2);
	  continue;
	}

      char *save = NULL;
      char *dbname = strtok_r (buf, ":", &save);
      char *dbuser = (dbname != NULL) ? strtok_r (NULL, ":", &save) : NULL;
      char *ip_files = save;

      /* an entry before any [%BROKER] section is an error, as is one without its three parts */
      if (current_section.empty () || dbname == NULL || dbuser == NULL || ip_files == NULL || ip_files[0] == '\0')
	{
	  ok = false;
	  break;
	}

      cas_acl_rule rule;
      rule.dbname = dbname;
      rule.dbuser = dbuser;

      char *fsave = NULL;
      for (char *token = strtok_r (ip_files, ",", &fsave); token != NULL; token = strtok_r (NULL, ",", &fsave))
	{
	  trim (token);
	  if (make_abs_path (path_buf, "conf", token, BROKER_PATH_MAX) < 0
	      || cas_acl_read_ip_file (path_buf, rule.addresses) < 0)
	    {
	      ok = false;
	      break;
	    }
	}
      table[current_section].push_back (std::move (rule));
    }

  fclose (fp);
  return ok;
}

void
cas_server_acl_reload (void)
{
  cas_acl_table table;
  bool ok = false;
  std::unique_lock<std::mutex> load_guard (cas_Acl_load_mutex);
  UNIT_TEST_STEP ("acl.load.locked");

  try
    {
      ok = cas_acl_parse (table);
    }
  catch (const std::bad_alloc &)
    {
    }
  UNIT_TEST_STEP ("acl.load.parsed");

  {
    std::lock_guard<std::mutex> guard (cas_Acl_mutex);
    if (ok)
      {
	cas_Acl_table.swap (table);
      }
    else
      {
	cas_Acl_table.clear ();
      }
    cas_Acl_load_failed = !ok;
    cas_Acl_loaded = true;
  }
  load_guard.unlock ();
  UNIT_TEST_STEP ("acl.load.swapped");
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* what the last check of the calling thread read: the first rule's user of its section ("": no rule) and the mark */
static thread_local std::string bridge_acl_check_user;
static thread_local bool bridge_acl_check_failed = false;

static void
bridge_acl_checked (const cas_acl_table &table, const std::string &section, bool failed)
{
  auto it = table.find (section);
  bridge_acl_check_user = it != table.end () && !it->second.empty () ? it->second.front ().dbuser : "";
  bridge_acl_check_failed = failed;
}

/* a unit test reads what its thread's last check read, and the table in place (under cas_Acl_mutex); a user goes
 * into the caller's buffer (a std::string of the test binary is not this library's) */
void
bridge_acl_last_check (char *user, std::size_t size, bool *failed)
{
  snprintf (user, size, "%s", bridge_acl_check_user.c_str ());
  *failed = bridge_acl_check_failed;
}

void
bridge_acl_in_place (const char *broker, char *user, std::size_t size, bool *failed, bool *loaded)
{
  std::lock_guard<std::mutex> guard (cas_Acl_mutex);
  auto it = cas_Acl_table.find (cas_acl_lower (broker));
  snprintf (user, size, "%s", it != cas_Acl_table.end () && !it->second.empty () ? it->second.front ().dbuser.c_str () : "");
  *failed = cas_Acl_load_failed;
  *loaded = cas_Acl_loaded;
}
#endif

/* 0: allowed, -1: rejected.  address is the client's 4 bytes in network order */
int
cas_server_acl_check (const char *broker, const char *dbname, const char *dbuser, const unsigned char *address)
{
  const bool local_ip = (address[0] == 127 && address[1] == 0 && address[2] == 0 && address[3] == 1);

  if (!prm_get_bool_value (PRM_ID_CAS_ACCESS_CONTROL) || local_ip)
    {
      return 0;
    }

  std::string section;
  try
    {
      section = cas_acl_lower (broker);
    }
  catch (const std::bad_alloc &)
    {
      return -1;
    }

  std::unique_lock<std::mutex> guard (cas_Acl_mutex);
  if (!cas_Acl_loaded)
    {
      guard.unlock ();
      cas_server_acl_reload ();
      guard.lock ();
    }
#if defined (CUBRID_UNIT_TEST_ENABLED)
  bridge_acl_checked (cas_Acl_table, section, cas_Acl_load_failed);
#endif
  if (cas_Acl_load_failed)
    {
      return -1;
    }

  auto it = cas_Acl_table.find (section);
  if (it == cas_Acl_table.end () || it->second.empty ())
    {
      return prm_get_bool_value (PRM_ID_CAS_ACCESS_CONTROL_DEFAULT_ALLOW) ? 0 : -1;
    }

  /* dbname may carry an @host suffix; match only the name part */
  const char *at = strchr (dbname, '@');
  const size_t dbname_len = (at != NULL) ? (size_t) (at - dbname) : strlen (dbname);

  for (const cas_acl_rule &rule : it->second)
    {
      if (rule.dbname != "*"
	  && (rule.dbname.size () != dbname_len || strncasecmp (rule.dbname.c_str (), dbname, dbname_len) != 0))
	{
	  continue;
	}
      if (rule.dbuser != "*" && strcasecmp (rule.dbuser.c_str (), dbuser) != 0)
	{
	  continue;
	}
      for (size_t i = 0; i + IP_BYTE_COUNT <= rule.addresses.size (); i += IP_BYTE_COUNT)
	{
	  const unsigned char significant = rule.addresses[i];
	  if (significant == 0 || memcmp (&rule.addresses[i + 1], address, significant) == 0)
	    {
	      return 0;
	    }
	}
    }
  return -1;
}

/* ------------------------------------------------------------------ */
/* access log: the sessions of a broker append to its one file; its     */
/* size check, rename and reopen are not one step, so the writers of    */
/* the server take turns                                                */
/* ------------------------------------------------------------------ */

static std::mutex cas_Access_log_mutex;

int
cas_server_access_log (struct timeval *start_time, int client_ip_addr, char *dbname, char *dbuser, int log_type)
{
  std::lock_guard<std::mutex> guard (cas_Access_log_mutex);

  return cas_access_log (start_time, shm_as_index, client_ip_addr, dbname, dbuser, (ACCESS_LOG_TYPE) log_type);
}

/* ------------------------------------------------------------------ */
/* uw_sem wrappers (CON_STATUS_LOCK); broker_shm.c is not folded      */
/* ------------------------------------------------------------------ */

int
uw_sem_init (sem_t *sem)
{
  /* pshared=0: both sides of this lock live in cub_server now */
  return sem_init (sem, 0, 1);
}

int
uw_sem_wait (sem_t *sem)
{
  return sem_wait (sem);
}

int
uw_sem_post (sem_t *sem)
{
  return sem_post (sem);
}

int
uw_sem_destroy (sem_t *sem)
{
  return sem_destroy (sem);
}

/* ------------------------------------------------------------------ */
/* sql_log2: dup2 on fd 1 cannot be per-session — structurally off    */
/* (#B1 fold note R3); the stubs keep the folded call sites linkable  */
/* ------------------------------------------------------------------ */

void
sql_log2_init (char *, int, int, bool)
{
}

char *
sql_log2_get_filename (void)
{
  static char empty[] = "";
  return empty;
}

void
sql_log2_dup_stdout (void)
{
}

void
sql_log2_restore_stdout (void)
{
}

void
sql_log2_end (bool)
{
}

void
sql_log2_write (const char *, ...)
{
}

void
sql_log2_append_file (char *)
{
}

void
sql_log2_flush (void)
{
}

#endif /* SERVER_MODE */
