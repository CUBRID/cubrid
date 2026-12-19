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
 * broker_direct.cpp - broker side of the server connection handoff (stage B1)
 *
 * Three moving parts, all connection-setup cold path:
 *
 * - peek engine: one epoll thread completing each parked client's db_info
 *   packet non-blockingly (#117 D2 — no head-of-line blocking), absorbing
 *   HEALTH_CHECK_DUMMY_DB, then enqueueing the job into the existing shm job
 *   queue (aging/rejection semantics untouched, #117 D3).
 * - channel manager: one persistent control channel per database (dial on
 *   demand to the server's adoption socket), a reader thread per channel that
 *   routes async SESSION_ENDs (slot release) and request replies.
 * - token table: a session's cancel token -> {dbname, client addr}; the
 *   anti-spoof check the pid scan used to do (#117 D4/D8).
 */

#define ADOPTION_PROTOCOL_ONLY

#include "broker_direct.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "adoption.hpp"
#include "broker_config.h"	/* KEEP_CON_AUTO */
#include "broker_filename.h"	/* get_cubrid_file, FID_SOCK_DIR */
#include "broker_shm.h"
#include "cas_common.h"		/* FN_STATUS_* */
#include "cas_error.h"
#include "cas_protocol.h"
#include "environment_variable.h"
#include "error_code.h"
#include "language_support.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "fault_injection.h"

namespace brd
{
  namespace adopt = cubconn::adoption;

  static const int DB_INFO_PEEK_TIMEOUT_SEC = 60;	/* inherited header-read budget */
  static const int SEAT_WAIT_TIMEOUT_SEC = 60;	/* how long a connection waits for a seat of its server */
  /* the sessions of one broker a server runs at most: its max_clients (at most 4000), its DBA reserve and its
   * admin seats; a RESYNC reply carries one entry per session */
  static const std::size_t SERVER_SESSIONS_MAX = 8192;
  static const int CHANNEL_REPLY_TIMEOUT_SEC = 5;

  /* cold-path diagnostics: set BRD_DEBUG_LOG=<path> in the broker's
   * environment to trace handoff/cancel decisions */
  static void
  brd_debug (const char *fmt, ...)
  {
    /* opened once, by whichever thread logs first (the lanes of several databases log) */
    static FILE *const fp = [] () -> FILE *
    {
      const char *path = getenv ("BRD_DEBUG_LOG");
      return path != NULL && path[0] != '\0' ? fopen (path, "a") : NULL;
    } ();
    if (fp == NULL)
      {
	return;
      }
    va_list ap;
    va_start (ap, fmt);
    vfprintf (fp, fmt, ap);
    va_end (ap);
    fputc ('\n', fp);
    fflush (fp);
  }

  /* ------------------------------------------------------------------ */
  /* small wire helpers                                                 */
  /* ------------------------------------------------------------------ */

  static int
  send_all (int fd, const void *buf, std::size_t len)
  {
    const char *p = static_cast<const char *> (buf);
    while (len > 0)
      {
	ssize_t n = send (fd, p, len, MSG_NOSIGNAL);
	if (n < 0)
	  {
	    if (errno == EINTR)
	      {
		continue;
	      }
	    return -1;
	  }
	p += n;
	len -= (std::size_t) n;
      }
    return 0;
  }

  static int
  recv_all (int fd, void *buf, std::size_t len)
  {
    char *p = static_cast<char *> (buf);
    while (len > 0)
      {
	ssize_t n = recv (fd, p, len, 0);
	if (n <= 0)
	  {
	    if (n < 0 && errno == EINTR)
	      {
		continue;
	      }
	    return -1;
	  }
	p += n;
	len -= (std::size_t) n;
      }
    return 0;
  }

  /* recv_all, keeping a descriptor that rides on any segment (SESSION_RETURN): the first in *received_fd, any
   * other closed */
  static int
  recv_all_fd (int fd, void *buf, std::size_t len, int *received_fd)
  {
    char *p = static_cast<char *> (buf);
    while (len > 0)
      {
	struct iovec iov;
	iov.iov_base = p;
	iov.iov_len = len;
	char control[CMSG_SPACE (sizeof (int))];
	struct msghdr msg;
	std::memset (&msg, 0, sizeof (msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = sizeof (control);
	ssize_t n = recvmsg (fd, &msg, MSG_CMSG_CLOEXEC);
	if (n <= 0)
	  {
	    if (n < 0 && errno == EINTR)
	      {
		continue;
	      }
	    return -1;
	  }
	for (struct cmsghdr *cmsg = CMSG_FIRSTHDR (&msg); cmsg != NULL; cmsg = CMSG_NXTHDR (&msg, cmsg))
	  {
	    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS && cmsg->cmsg_len >= CMSG_LEN (sizeof (int)))
	      {
		int new_fd;
		std::memcpy (&new_fd, CMSG_DATA (cmsg), sizeof (int));
		if (*received_fd < 0)
		  {
		    *received_fd = new_fd;
		  }
		else
		  {
		    close (new_fd);
		  }
	      }
	  }
	p += n;
	len -= (std::size_t) n;
      }
    return 0;
  }

  /* send_error_to_driver's conversion logic (broker.c keeps its own static);
   * direct mode is V12-single so the renewed-code branch always applies, but
   * the check stays faithful */
  static void
  send_error_code_to_driver (SOCKET fd, int error, const char *driver_info)
  {
    int write_val;
    if (error == 0)
      {
	write_val = 0;
      }
    else if ((driver_info[SRV_CON_MSG_IDX_PROTO_VERSION] & CAS_PROTO_INDICATOR)
	     && (driver_info[SRV_CON_MSG_IDX_FUNCTION_FLAG] & BROKER_RENEWED_ERROR_CODE))
      {
	write_val = htonl (error);
      }
    else
      {
	write_val = htonl (CAS_CONV_ERROR_TO_OLD (error));
      }
    (void) send_all (fd, &write_val, sizeof (int));
  }

  /* A cleartext driver got the broker's ack of its header (brd_park_client) and waits for the connect reply:
   * an error goes in that reply's frame, as a CAS wrote it (net_write_error).  A bare code would be read as
   * a length. */
  static void
  send_connect_error (SOCKET fd, int indicator, int code, const char *message)
  {
    const std::size_t msg_len = std::strlen (message) + 1;
    std::vector<char> reply (sizeof (int) + CAS_INFO_SIZE + 2 * sizeof (int) + msg_len);
    const char cas_info[CAS_INFO_SIZE] =
    { CAS_INFO_STATUS_INACTIVE, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT };
    char *ptr = reply.data ();
    int value = htonl ((int) (2 * sizeof (int) + msg_len));

    std::memcpy (ptr, &value, sizeof (value));
    ptr += sizeof (value);
    std::memcpy (ptr, cas_info, sizeof (cas_info));
    ptr += sizeof (cas_info);
    value = htonl (indicator);
    std::memcpy (ptr, &value, sizeof (value));
    ptr += sizeof (value);
    value = htonl (code);
    std::memcpy (ptr, &value, sizeof (value));
    ptr += sizeof (value);
    std::memcpy (ptr, message, msg_len);
    (void) send_all (fd, reply.data (), reply.size ());
  }

  /* the hosts of a database in databases.txt, "localhost" for one the file does not have: what a CAS named in
   * its connect failure.  Read here because cfg_find_db reports through an error module the broker never
   * starts. */
  static std::string
  database_hosts (const char *db_name)
  {
    std::string hosts = "localhost";
    const char *dir = envvar_get ("DATABASES");
    if (dir == NULL || *dir == '\0')
      {
	return hosts;
      }
    FILE *fp = fopen ((std::string (dir) + "/databases.txt").c_str (), "r");
    if (fp == NULL)
      {
	return hosts;
      }
    char line[4096];
    while (fgets (line, sizeof (line), fp) != NULL)
      {
	char name[256], vol[1024], host[1024];
	if (line[0] != '#' && sscanf (line, "%255s %1023s %1023s", name, vol, host) == 3
	    && std::strcmp (name, db_name) == 0)
	  {
	    hosts = host;
	    break;
	  }
      }
    fclose (fp);
    return hosts;
  }

  /* ------------------------------------------------------------------ */
  /* state                                                              */
  /* ------------------------------------------------------------------ */

  struct parked_client
  {
    SOCKET fd;
    T_MAX_HEAP_NODE job;
    char db_info[adopt::DRIVER_DB_INFO_SIZE];
    std::size_t got;
    std::size_t want;		/* the db_info, or the name an SSL driver sends before TLS */
    time_t deadline;
  };

  /* the driver names its database in cleartext before TLS (BROKER_SSL_DBNAME_BEFORE_TLS) */
  static bool
  ssl_names_db (const char *driver_info)
  {
    return IS_SSL_CLIENT (driver_info) && (driver_info[SRV_CON_MSG_IDX_FUNCTION_FLAG] & BROKER_SSL_DBNAME_BEFORE_TLS);
  }

  /* a job between its dequeue and its handoff: its db_info packet, and the wait for a seat when its server
   * refused it for want of one */
  struct pending_job
  {
    T_MAX_HEAP_NODE job;
    char db_info[adopt::DRIVER_DB_INFO_SIZE];
    bool waiting = false;	/* refused once: deadline and seen hold */
    time_t deadline = 0;
    std::uint32_t seen = 0;	/* the seat generation it waits to see pass */
    bool last = false;		/* its deadline passed: the next refusal is for good */
    bool normal_seat_only = false;	/* an earlier login found a user outside the DBA group */
  };

  /* the connections of one database that wait for a seat of its server, oldest first */
  struct seat_wait_list
  {
    std::deque<pending_job *> jobs;
    std::uint32_t generation = 0;	/* the last seat generation the server sent */
  };

  struct channel;

  struct token_info
  {
    std::string db_name;
    unsigned char clt_ip[4];
    unsigned short clt_port;
    /* the channel incarnation that admitted this token: only that channel's
     * SESSION_END releases it, a cancel or status probe goes only through it,
     * and its death drops it */
    std::uint64_t channel_gen = 0;
  };

  struct lane;

  struct manager
  {
    std::string broker_name;
    T_SHM_APPL_SERVER *shm = NULL;	/* the broker's conf, as broker_changer changes it */
    int shm_key = 0;
    std::string ssl_db;		/* DIRECT_HANDOFF_SSL_DB: where an SSL client that does not name its database goes */
    /* connection_timeout of cubrid.conf, read once: the receiver's dial threads read it with no thread entry */
    int connection_timeout = 5;

    /* broker_changer and broker reset reach the sessions through this socket */
    int control_fd = -1;
    std::string control_path;
    std::thread control_thread;
    /* a copy of the conf and its seq are taken together, so a larger seq is a later conf; the servers
     * order the copies by it (adoption.hpp), whatever order the messages that carry them arrive in */
    std::mutex config_mutex;
    std::uint64_t config_seq = 0;
    /* the seq of the first copy that saw the SQL_LOG setting of now, and the shared memory's change count it
     * saw (config_mutex): a session's own SQL_LOG mode stands until a copy with a later one reaches it */
    std::uint64_t sql_log_seq = 0;
    int sql_log_seen = 0;

    /* job queue plumbing owned by broker.c */
    T_MAX_HEAP_NODE *job_queue = NULL;
    int job_queue_size = 0;
    pthread_mutex_t *job_queue_mutex = NULL;
    pthread_cond_t *job_queue_cond = NULL;

    /* peek engine */
    int epoll_fd = -1;
    int wakeup_fd = -1;		/* eventfd: new parked fds + shutdown */
    std::thread peek_thread;
    std::mutex park_inbox_mutex;
    std::deque<parked_client *> park_inbox;
    std::unordered_map<parked_client *, bool> parked;	/* peek thread only: deadline sweep */
    std::atomic<bool> stopping { false };

    /* jobs in the queue, keyed by job id, consumed by dispatch */
    std::mutex db_info_mutex;
    std::unordered_map<int, std::unique_ptr<pending_job>> db_info_by_job;

    /* per database, the connections its full server refused (waits_mutex) */
    std::mutex waits_mutex;
    std::unordered_map<std::string, seat_wait_list> waits;

    /* the sessions of this broker, always the size of the token table: the owning channel's reader thread
     * applies every transition in wire order — HANDOFF_ACK and RESYNC_REPLY entries admit (+1), SESSION_END
     * releases (-1), the channel's death drops its admissions */
    std::atomic<int> slots_used { 0 };
    std::mutex slots_mutex;

    /* channels + tokens.  Token values restart with every server process and
     * differ per database, so the table is a multimap disambiguated by the
     * admitting channel */
    std::mutex channels_mutex;
    std::unordered_map<std::string, std::shared_ptr<channel>> channels;
    /* single-flight channel creation per database (codex F7), so one server's dial holds up only its own database;
     * an entry per database whose adoption socket existed (channels_mutex) */
    std::unordered_map<std::string, std::unique_ptr<std::mutex>> dial_mutexes;
    std::atomic<std::uint64_t> next_channel_gen { 1 };

    /* per database, the thread that hands its connections off and the jobs it has yet to take (lanes_mutex) */
    std::mutex lanes_mutex;
    std::unordered_map<std::string, std::unique_ptr<lane>> lanes;
    std::mutex tokens_mutex;
    std::condition_variable tokens_cv;
    std::unordered_multimap<unsigned int, token_info> tokens;
    /* tokens_mutex: the tokens the lanes drew whose HANDOFF has no answer yet: two lanes never draw one token */
    std::unordered_set<unsigned int> drawing;
  };

  /* the dispatch of one database: its server's dial, re-sync and handoff replies hold up only these jobs */
  struct lane
  {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<T_MAX_HEAP_NODE> jobs;
    int busy = 0;		/* a job taken and not yet handed, refused or put to wait */
  };

  static manager *brd_Manager = NULL;
#if defined (CUBRID_UNIT_TEST_ENABLED)
  /* a unit test's broker restart in the same process: the conf stays as the test set it */
  static bool bridge_restarting = false;
#endif

  struct channel
  {
    std::string db_name;
    std::uint64_t generation = 0;	/* scopes this channel's token admissions */
    int fd = -1;
    std::thread reader;
    std::mutex send_mutex;

    /* one outstanding request/reply at a time */
    std::mutex request_mutex;
    std::mutex reply_mutex;
    std::condition_variable reply_cv;
    bool reply_ready = false;
    adopt::msg_header reply_header;
    /* sized at dial: a RESYNC reply carries up to SERVER_SESSIONS_MAX token entries */
    std::vector<char> reply_body;

    std::atomic<bool> dead { false };
    /* the broker types the server refuses in its HA state, as its last ADMISSION said (admission_type_bit) */
    std::atomic<std::uint32_t> refused_types { 0 };
  };

  /* a client the dispatcher turns away after the header's ack.  An SSL client has no ack yet (the TLS
   * handshake starts on it), so it gets the bare code where it waits for the ack. */
  static void
  reject_client (manager &m, SOCKET fd, int error, const char *driver_info)
  {
    __atomic_add_fetch (&m.shm->brd_num_rejected, 1, __ATOMIC_RELAXED);
    if (IS_SSL_CLIENT (driver_info))
      {
	send_error_code_to_driver (fd, error, driver_info);
	return;
      }
    send_connect_error (fd, CAS_ERROR_INDICATOR, error, "Cannot hand off the connection to the database server");
  }

  /* no server listens for the database: the CAS's db_restart_ex failed with ER_BO_CONNECT_FAILED, the error a
   * driver goes to its next altHost on, with the message of the broker's own language */
  static void
  reject_client_no_server (manager &m, SOCKET fd, const char *db_name, const char *driver_info)
  {
    static std::once_flag once;
    static const char *format = NULL;

    if (IS_SSL_CLIENT (driver_info))
      {
	if (!ssl_names_db (driver_info))
	  {
	    reject_client (m, fd, CAS_ER_FREE_SERVER, driver_info);
	    return;
	  }
	/* a driver that named its database reads, where it waits for the ack, that the cleartext reply follows */
	const int follows = htonl (SRV_CON_SSL_ERROR_FOLLOWS);
	(void) send_all (fd, &follows, sizeof (follows));
      }
    __atomic_add_fetch (&m.shm->brd_num_rejected, 1, __ATOMIC_RELAXED);
    std::call_once (once, [] ()
    {
      /* lang_init () loads CUBRID_MSG_LANG so msgcat_message picks the broker's locale */
      (void) lang_init ();
      (void) msgcat_init ();
      format = msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_ERROR, -ER_BO_CONNECT_FAILED);
      if (format == NULL || *format == '\0')
	{
	  format = "Failed to connect to database server, '%1$s', on the following host(s): %2$s";
	}
    });
    char message[1024];
    snprintf (message, sizeof (message), format, db_name, database_hosts (db_name).c_str ());
    send_connect_error (fd, DBMS_ERROR_INDICATOR, ER_BO_CONNECT_FAILED, message);
  }

  /* ------------------------------------------------------------------ */
  /* token table (channel reader threads only, under tokens_mutex)      */
  /* ------------------------------------------------------------------ */

  static void
  slots_add (manager &m, int delta)
  {
    std::lock_guard<std::mutex> guard (m.slots_mutex);
    m.shm->brd_slots_used = m.slots_used.fetch_add (delta) + delta;
  }

#if defined (CUBRID_UNIT_TEST_ENABLED)
  static unsigned int (*token_source) (void) = NULL;	/* a unit test's draws */
#endif

  /* the token of a new session: random, so that a client cannot tell another session's token from its own;
   * positive, since a driver reads a negative pid in the connect reply as an error; and none of this broker's
   * sessions has it, whatever its database, since a cancel finds its session in this table by the token.
   * 0 when no random bytes could be had. */
  static unsigned int
  tokens_draw (manager &m)
  {
    for (;;)
      {
	std::uint32_t token = 0;
#if defined (CUBRID_UNIT_TEST_ENABLED)
	if (token_source != NULL)
	  {
	    token = token_source ();
	  }
	else
#endif
	  {
	    try
	      {
		std::random_device kernel ("/dev/urandom");
		token = kernel ();
	      }
	    catch (const std::exception &)
	      {
		return 0;
	      }
	  }
	token &= 0x7FFFFFFF;
	std::lock_guard<std::mutex> guard (m.tokens_mutex);
	if (token != 0 && m.tokens.count (token) == 0 && m.drawing.insert (token).second)
	  {
	    return token;
	  }
      }
  }

  /* the HANDOFF of a drawn token was answered (an ACK's token is in the table already) or failed */
  static void
  tokens_undraw (manager &m, unsigned int token)
  {
    {
      std::lock_guard<std::mutex> guard (m.tokens_mutex);
      m.drawing.erase (token);
    }
    m.tokens_cv.notify_all ();
  }

  /* a session the server reported on this channel: a HANDOFF_ACK or a
   * RESYNC_REPLY entry */
  static void
  tokens_admit (manager &m, const channel &ch, const adopt::resync_token_body &t)
  {
    token_info ti;
    ti.db_name = ch.db_name;
    std::memcpy (ti.clt_ip, &t.client_ip, 4);
    ti.clt_port = t.client_port;
    ti.channel_gen = ch.generation;
    {
      std::lock_guard<std::mutex> guard (m.tokens_mutex);
      m.tokens.emplace (t.token, ti);
      slots_add (m, 1);
      brd_debug ("admit db=%s gen=%llu token=%u slots=%d", ch.db_name.c_str (), (unsigned long long) ch.generation,
		 t.token, m.slots_used.load ());
    }
    m.tokens_cv.notify_all ();
  }

  /* SESSION_END on this channel releases the token this channel admitted.
   * An END of a token it never admitted (the session ended before the RESYNC
   * snapshot of this channel) holds nothing; the same value admitted by an
   * older channel of this database is another server process's or is dropped
   * with that channel. */
  static void
  tokens_end (manager &m, const channel &ch, unsigned int token)
  {
    std::lock_guard<std::mutex> guard (m.tokens_mutex);
    auto range = m.tokens.equal_range (token);
    for (auto it = range.first; it != range.second; ++it)
      {
	if (it->second.channel_gen == ch.generation)
	  {
	    m.tokens.erase (it);
	    slots_add (m, -1);
	    brd_debug ("end db=%s gen=%llu token=%u slots=%d", ch.db_name.c_str (), (unsigned long long) ch.generation,
		       token, m.slots_used.load ());
	    return;
	  }
      }
    brd_debug ("session end db=%s: token=%u unknown", ch.db_name.c_str (), token);
  }

  /* the channel died: its admissions go with it (#117 D7).  A successor
   * channel to a live server re-admits the survivors from its RESYNC. */
  static void
  tokens_drop_for_channel (manager &m, const channel &ch)
  {
    std::lock_guard<std::mutex> guard (m.tokens_mutex);
    for (auto it = m.tokens.begin (); it != m.tokens.end ();)
      {
	if (it->second.channel_gen == ch.generation)
	  {
	    it = m.tokens.erase (it);
	    slots_add (m, -1);
	  }
	else
	  {
	    ++it;
	  }
      }
  }

  /* the live channel that admitted a token, never a dial: a token whose
   * channel died belongs to sessions this broker no longer accounts */
  static std::shared_ptr<channel>
  channel_of_token (manager &m, const token_info &ti)
  {
    std::lock_guard<std::mutex> guard (m.channels_mutex);
    auto it = m.channels.find (ti.db_name);
    if (it == m.channels.end () || it->second->generation != ti.channel_gen || it->second->dead.load ())
      {
	return NULL;
      }
    return it->second;
  }

  /* ------------------------------------------------------------------ */
  /* the job queue and the seat waits                                   */
  /* ------------------------------------------------------------------ */

  /* into the job queue for the dispatch thread, with the same discipline as receiver_thr_f: spin on a transiently
   * full heap (the receiver's pre-check already rejected a full queue) */
  static void
  job_enqueue (manager &m, std::unique_ptr<pending_job> pj)
  {
    T_MAX_HEAP_NODE job = pj->job;
    {
      std::lock_guard<std::mutex> guard (m.db_info_mutex);
      m.db_info_by_job[job.id] = std::move (pj);
    }
    for (;;)
      {
	pthread_mutex_lock (m.job_queue_mutex);
	if (max_heap_insert (m.job_queue, m.job_queue_size, &job) < 0)
	  {
	    pthread_mutex_unlock (m.job_queue_mutex);
	    if (m.stopping.load ())
	      {
		break;
	      }
	    std::this_thread::sleep_for (std::chrono::milliseconds (100));
	  }
	else
	  {
	    pthread_cond_signal (m.job_queue_cond);
	    pthread_mutex_unlock (m.job_queue_mutex);
	    break;
	  }
      }
  }

  /* seat generations grow by one per seat given back and wrap: a is past b */
  static bool
  seat_generation_after (std::uint32_t a, std::uint32_t b)
  {
    return (std::int32_t) (a - b) > 0;
  }

  /* the server of db refused pj for want of a seat (pj->seen is the generation the refusal saw), or pj is a new
   * connection behind the ones already waiting: it waits for a later generation, or tries again now when one
   * came already.  The caller keeps nothing of pj. */
  static void
  seat_wait (manager &m, const char *db_name, std::unique_ptr<pending_job> pj)
  {
    {
      std::lock_guard<std::mutex> guard (m.waits_mutex);
      seat_wait_list &list = m.waits[db_name];
      if (!pj->waiting)
	{
	  pj->waiting = true;
	  pj->deadline = time (NULL) + SEAT_WAIT_TIMEOUT_SEC;
	}
      if (!seat_generation_after (list.generation, pj->seen))
	{
	  if (seat_generation_after (pj->seen, list.generation))
	    {
	      list.generation = pj->seen;
	    }
	  UNIT_TEST_STEP ("seat.parked");
	  list.jobs.push_back (pj.release ());
	  return;
	}
    }
    UNIT_TEST_STEP ("seat.passed");
    job_enqueue (m, std::move (pj));
  }

  /* a SEAT_HINT of db's server (generation), or its channel died (reset: the generations of its next process
   * start over, and the connections dial it again): the connections that wait for it try again */
  static void
  seat_wake (manager &m, const std::string &db_name, std::uint32_t generation, bool reset)
  {
    std::vector<pending_job *> woken;
    {
      std::lock_guard<std::mutex> guard (m.waits_mutex);
      /* kept also with no connection waiting: a refusal or a returned connection that arrives after this hint parks
       * on a generation it then sees passed */
      seat_wait_list &list = m.waits[db_name];
      if (reset)
	{
	  list.generation = 0;
	}
      else if (seat_generation_after (generation, list.generation))
	{
	  list.generation = generation;
	}
      for (auto job = list.jobs.begin (); job != list.jobs.end ();)
	{
	  if (reset || seat_generation_after (list.generation, (*job)->seen))
	    {
	      woken.push_back (*job);
	      job = list.jobs.erase (job);
	    }
	  else
	    {
	      ++job;
	    }
	}
    }
    UNIT_TEST_STEP ("seat.woken");
    for (pending_job *pj : woken)
      {
	job_enqueue (m, std::unique_ptr<pending_job> (pj));
      }
  }

  /* SESSION_RETURN: the login of a session found a user outside the DBA group and no normal seat; its connection,
   * whose driver still waits for the connect reply, waits here for a normal seat of the channel's server */
  static void
  seat_return (manager &m, const channel &ch, const adopt::session_return_body &back, int fd)
  {
    static std::atomic<int> returned_ids { 0 };
    std::unique_ptr<pending_job> pj (new pending_job ());

    std::memset (&pj->job, 0, sizeof (pj->job));
    /* below the receiver's ids (1..JOB_COUNT_MAX): the key of the job in db_info_by_job */
    pj->job.id = -1 - (returned_ids.fetch_add (1) & INT_MAX);
    pj->job.clt_sock_fd = fd;
    pj->job.recv_time = time (NULL);
    std::memcpy (pj->job.ip_addr, &back.client_ip, 4);
    pj->job.port = back.client_port;
    std::memcpy (pj->job.driver_info, back.driver_header, adopt::DRIVER_HEADER_SIZE);
    std::memcpy (pj->db_info, back.db_info, adopt::DRIVER_DB_INFO_SIZE);
    pj->normal_seat_only = true;
    pj->seen = back.seat_generation;
    if (back.wait_deadline != 0)
      {
	pj->waiting = true;
	pj->deadline = (time_t) back.wait_deadline;
      }
    UNIT_TEST_STEP ("seat.returned");
    seat_wait (m, ch.db_name.c_str (), std::move (pj));
  }

  /* a connection that waited got its seat: the next one of its database tries too.  One that joined the list behind
   * it without a try is unknown to the server: only its own refusal makes an idle session yield for it. */
  static void
  seat_pass_on (manager &m, const char *db_name)
  {
    pending_job *next = NULL;
    {
      std::lock_guard<std::mutex> guard (m.waits_mutex);
      auto it = m.waits.find (db_name);
      if (it != m.waits.end () && !it->second.jobs.empty ())
	{
	  next = it->second.jobs.front ();
	  it->second.jobs.pop_front ();
	}
    }
    if (next != NULL)
      {
	UNIT_TEST_STEP ("seat.passed_on");
	job_enqueue (m, std::unique_ptr<pending_job> (next));
      }
  }

  /* the peek thread, about once a second: a connection whose deadline passed tries once more, its last try */
  static void
  seat_wait_sweep (manager &m, time_t now)
  {
    std::vector<pending_job *> due;
    {
      std::lock_guard<std::mutex> guard (m.waits_mutex);
      for (auto &pair : m.waits)
	{
	  for (auto job = pair.second.jobs.begin (); job != pair.second.jobs.end ();)
	    {
	      if ((*job)->deadline <= now || UNIT_TEST_CHOICE ("brd.seat.expired", *job, false))
		{
		  (*job)->last = true;
		  due.push_back (*job);
		  job = pair.second.jobs.erase (job);
		}
	      else
		{
		  ++job;
		}
	    }
	}
    }
    for (pending_job *pj : due)
      {
	job_enqueue (m, std::unique_ptr<pending_job> (pj));
      }
  }

  /* ------------------------------------------------------------------ */
  /* channel manager                                                    */
  /* ------------------------------------------------------------------ */

  static int channel_send (channel &ch, adopt::msg_op op, const void *body, std::size_t body_len);

  static void
  brd_accumulate_session_totals (T_SHM_APPL_SERVER *shm, const adopt::session_end_totals &totals)
  {
    if (shm == NULL)
      {
	return;
      }
    __atomic_add_fetch (&shm->brd_num_tx, totals.num_transactions, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_qx, totals.num_queries, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_lt, totals.num_long_transactions, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_lq, totals.num_long_queries, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_eq, totals.num_errors, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_select, totals.num_selects, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_insert, totals.num_inserts, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_update, totals.num_updates, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_delete, totals.num_deletes, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_qr_prepare, totals.num_query_replace_prepare, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_qr_execute, totals.num_query_replace_execute, __ATOMIC_RELAXED);
    __atomic_add_fetch (&shm->brd_num_qr_fallback, totals.num_query_replace_fallback, __ATOMIC_RELAXED);
  }

  static void
  channel_reader_run (manager *m, std::shared_ptr<channel> ch)
  {
    std::vector<char> body (ch->reply_body.size ());
    for (;;)
      {
	adopt::msg_header header;
	int returned_fd = -1;
	if (recv_all_fd (ch->fd, &header, sizeof (header), &returned_fd) != 0)
	  {
	    if (returned_fd >= 0)
	      {
		close (returned_fd);
	      }
	    break;
	  }
	if (header.magic != adopt::PROTO_MAGIC || header.length > body.size ()
	    || (header.length > 0 && recv_all_fd (ch->fd, body.data (), header.length, &returned_fd) != 0))
	  {
	    if (returned_fd >= 0)
	      {
		close (returned_fd);
	      }
	    break;
	  }
	if ((adopt::msg_op) header.op == adopt::msg_op::SESSION_RETURN)
	  {
	    if (returned_fd >= 0 && header.length == sizeof (adopt::session_return_body))
	      {
		adopt::session_return_body back;
		std::memcpy (&back, body.data (), sizeof (back));
		seat_return (*m, *ch, back, returned_fd);
	      }
	    else if (returned_fd >= 0)
	      {
		close (returned_fd);
	      }
	    continue;
	  }
	if (returned_fd >= 0)
	  {
	    close (returned_fd);	/* no other message carries one */
	  }
	/* a message of the handoff protocol arrived; it is applied below */
	if ((adopt::msg_op) header.op == adopt::msg_op::HELLO_ACK || (adopt::msg_op) header.op == adopt::msg_op::HANDOFF_ACK
	    || (adopt::msg_op) header.op == adopt::msg_op::HANDOFF_REJECT
	    || (adopt::msg_op) header.op == adopt::msg_op::RESYNC_REPLY
	    || (adopt::msg_op) header.op == adopt::msg_op::SESSION_END)
	  {
	    UNIT_TEST_STEP ("brd.reader.recv");
	  }

	if ((adopt::msg_op) header.op == adopt::msg_op::SEAT_HINT)
	  {
	    if (header.length == sizeof (adopt::seat_hint_body))
	      {
		adopt::seat_hint_body hint;
		std::memcpy (&hint, body.data (), sizeof (hint));
		seat_wake (*m, ch->db_name, hint.seat_generation, false);
	      }
	    continue;
	  }
	if ((adopt::msg_op) header.op == adopt::msg_op::ADMISSION)
	  {
	    UNIT_TEST_STEP ("brd.reader.admission");
	    if (header.length == sizeof (adopt::admission_body))
	      {
		adopt::admission_body ab;
		std::memcpy (&ab, body.data (), sizeof (ab));
		ch->refused_types.store (ab.refused_types);
		UNIT_TEST_STEP ("brd.reader.stored");
		/* after the store: the server ends the sessions this verdict refuses only now, so their drivers
		 * reconnecting here meet it (ADR 0096) */
		(void) channel_send (*ch, adopt::msg_op::ADMISSION_ACK, &ab, sizeof (ab));
	      }
	    continue;
	  }
	if ((adopt::msg_op) header.op == adopt::msg_op::SESSION_END)
	  {
	    if (header.length == sizeof (adopt::session_end_body))
	      {
		adopt::session_end_body eb;
		std::memcpy (&eb, body.data (), sizeof (eb));
		brd_accumulate_session_totals (m->shm, eb.totals);
		tokens_end (*m, *ch, eb.token);
	      }
	    else if (header.length == sizeof (adopt::token_body))
	      {
		adopt::token_body tb;
		std::memcpy (&tb, body.data (), sizeof (tb));
		tokens_end (*m, *ch, tb.token);
	      }
	    continue;
	  }

	/* admissions are applied here, before the requester sees the reply,
	 * so they and the SESSION_ENDs that follow on this channel are applied
	 * in wire order by one thread.  A late ACK (the requester timed out
	 * and killed the channel) is a session the server still owns: it is
	 * admitted and dropped with the channel */
	if ((adopt::msg_op) header.op == adopt::msg_op::HANDOFF_ACK
	    && header.length == sizeof (adopt::resync_token_body))
	  {
	    adopt::resync_token_body t;
	    std::memcpy (&t, body.data (), sizeof (t));
	    tokens_admit (*m, *ch, t);
	  }
	else if ((adopt::msg_op) header.op == adopt::msg_op::RESYNC_REPLY
		 && header.length >= sizeof (adopt::resync_reply_body))
	  {
	    /* restart re-sync (#117 D7): the sessions of this broker the server
	     * still runs, with their tokens, so their SESSION_ENDs find them */
	    adopt::resync_reply_body resync;
	    std::memcpy (&resync, body.data (), sizeof (resync));
	    std::size_t trailing = (header.length - sizeof (resync)) / sizeof (adopt::resync_token_body);
	    std::size_t n = std::min (trailing, (std::size_t) resync.live_count);
	    for (std::size_t i = 0; i < n; i++)
	      {
		adopt::resync_token_body t;
		std::memcpy (&t, body.data () + sizeof (resync) + i * sizeof (t), sizeof (t));
		tokens_admit (*m, *ch, t);
	      }
	  }

	/* request reply: hand to the waiting requester */
	{
	  std::lock_guard<std::mutex> guard (ch->reply_mutex);
	  ch->reply_header = header;
	  std::memcpy (ch->reply_body.data (), body.data (), header.length);
	  ch->reply_ready = true;
	}
	ch->reply_cv.notify_one ();
      }

    /* channel death: server restart, protocol violation or a killed channel
     * (#117 D7) — the db is dialed again on the next dispatch */
    UNIT_TEST_STEP ("brd.reader.closed");
    ch->dead.store (true);
    ch->reply_cv.notify_all ();
    /* invalidate under send_mutex so no request/cancel thread can write a
     * closed (possibly reused) descriptor (codex F6) */
    {
      std::lock_guard<std::mutex> guard (ch->send_mutex);
      close (ch->fd);
      ch->fd = -1;
    }
    bool published = false;
    {
      std::lock_guard<std::mutex> guard (m->channels_mutex);
      auto it = m->channels.find (ch->db_name);
      if (it != m->channels.end () && it->second.get () == ch.get ())
	{
	  m->channels.erase (it);
	  published = true;
	}
    }
    UNIT_TEST_STEP ("brd.reader.erased");
    tokens_drop_for_channel (*m, *ch);
    UNIT_TEST_STEP ("brd.reader.dropped");
    if (published)
      {
	/* the server is dialed and re-synced again by the next connection of its own database */
	seat_wake (*m, ch->db_name, 0, true);
      }
  }

  /* mark the channel dead and wake its reader; the reader closes the fd.
   * Only through ch.fd under send_mutex: the reader may have closed and the
   * number been reused already */
  static void
  channel_kill (channel &ch)
  {
    ch.dead.store (true);
    std::lock_guard<std::mutex> send_guard (ch.send_mutex);
    if (ch.fd >= 0)
      {
	shutdown (ch.fd, SHUT_RDWR);
      }
  }

  /* send a request and wait for its reply (SESSION_ENDs are routed past the
   * mailbox by the reader).  Returns 0 and fills reply on success;
   * *fd_transferred tells whether the server received handoff_fd. */
  static int
  channel_request (channel &ch, adopt::msg_op op, const void *body, std::size_t body_len,
		   const void *handoff_payload, std::size_t handoff_payload_len, int handoff_fd,
		   adopt::msg_header *reply_header, void *reply_body, std::size_t reply_body_size,
		   bool *fd_transferred = NULL)
  {
    if (fd_transferred != NULL)
      {
	*fd_transferred = false;
      }
    std::lock_guard<std::mutex> request_guard (ch.request_mutex);
    if (UNIT_TEST_CHOICE ("chan.send.failed", &ch, false))
      {
	return -1;		/* the channel failed before anything left */
      }

    {
      std::lock_guard<std::mutex> guard (ch.reply_mutex);
      ch.reply_ready = false;
    }

    adopt::msg_header header;
    header.magic = adopt::PROTO_MAGIC;
    header.op = (std::uint32_t) op;
    header.length = (std::uint32_t) (body_len + handoff_payload_len);

    {
      std::lock_guard<std::mutex> send_guard (ch.send_mutex);
      if (ch.fd < 0)
	{
	  return -1;		/* invalidated by the reader (codex F6) */
	}
      if (handoff_fd >= 0)
	{
	  /* single sendmsg so SCM_RIGHTS rides with the message head */
	  struct iovec iov[3];
	  int iovcnt = 0;
	  iov[iovcnt].iov_base = &header;
	  iov[iovcnt++].iov_len = sizeof (header);
	  if (body_len > 0)
	    {
	      iov[iovcnt].iov_base = const_cast<void *> (body);
	      iov[iovcnt++].iov_len = body_len;
	    }
	  if (handoff_payload_len > 0)
	    {
	      iov[iovcnt].iov_base = const_cast<void *> (handoff_payload);
	      iov[iovcnt++].iov_len = handoff_payload_len;
	    }

	  char control[CMSG_SPACE (sizeof (int))];
	  std::memset (control, 0, sizeof (control));
	  struct msghdr msg;
	  std::memset (&msg, 0, sizeof (msg));
	  msg.msg_iov = iov;
	  msg.msg_iovlen = iovcnt;
	  msg.msg_control = control;
	  msg.msg_controllen = sizeof (control);
	  struct cmsghdr *cmsg = CMSG_FIRSTHDR (&msg);
	  cmsg->cmsg_level = SOL_SOCKET;
	  cmsg->cmsg_type = SCM_RIGHTS;
	  cmsg->cmsg_len = CMSG_LEN (sizeof (int));
	  std::memcpy (CMSG_DATA (cmsg), &handoff_fd, sizeof (int));

	  ssize_t sent;
	  do
	    {
	      sent = sendmsg (ch.fd, &msg, MSG_NOSIGNAL);
	    }
	  while (sent < 0 && errno == EINTR);	/* nothing transferred yet (codex F8) */
	  std::size_t total = sizeof (header) + body_len + handoff_payload_len;
	  if (sent < 0)
	    {
	      return -1;
	    }
	  if (fd_transferred != NULL)
	    {
	      *fd_transferred = true;
	    }
	  /* a short sendmsg still delivered the fd; finish the byte stream */
	  if ((std::size_t) sent < total)
	    {
	      char tail[sizeof (adopt::msg_header) + sizeof (adopt::handoff_body)];
	      char *w = tail;
	      std::memcpy (w, &header, sizeof (header));
	      w += sizeof (header);
	      if (body_len > 0)
		{
		  std::memcpy (w, body, body_len);
		  w += body_len;
		}
	      if (handoff_payload_len > 0)
		{
		  std::memcpy (w, handoff_payload, handoff_payload_len);
		  w += handoff_payload_len;
		}
	      if (send_all (ch.fd, tail + sent, total - (std::size_t) sent) != 0)
		{
		  return -1;
		}
	    }
	}
      else
	{
	  if (send_all (ch.fd, &header, sizeof (header)) != 0)
	    {
	      return -1;
	    }
	  if (body_len > 0 && send_all (ch.fd, body, body_len) != 0)
	    {
	      return -1;
	    }
	}
    }

    UNIT_TEST_STEP ("brd.req.sent");

    /* a driver's connection waits for the server as long as the legacy CAS waited for SERVER_CONNECTED: below
     * zero is no limit, zero takes only a reply that is already here */
    int timeout = CHANNEL_REPLY_TIMEOUT_SEC;
    if (op == adopt::msg_op::HELLO || op == adopt::msg_op::RESYNC || op == adopt::msg_op::HANDOFF)
      {
	timeout = brd_Manager != NULL ? brd_Manager->connection_timeout : prm_get_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT);
      }
    auto replied = [&ch] { return ch.reply_ready || ch.dead.load (); };

    std::unique_lock<std::mutex> lock (ch.reply_mutex);
    if (UNIT_TEST_CHOICE ("isl.chan.park", ch.db_name.c_str (), false))
      {
	UNIT_TEST_STEP_UNLOCKED ("isl.chan.wait", ch.reply_mutex.native_handle ());
      }
    if (timeout < 0)
      {
	ch.reply_cv.wait (lock, replied);
      }
    else if (UNIT_TEST_CHOICE ("chan.reply.expired", ch.db_name.c_str (), false)
	     || !ch.reply_cv.wait_for (lock, std::chrono::seconds (timeout), replied))
      {
	/* a late reply must never satisfy a LATER request on this channel:
	 * kill it — the next use redials (codex F5) */
	lock.unlock ();
	channel_kill (ch);
	return -1;
      }
    if (!ch.reply_ready)
      {
	return -1;		/* channel died */
      }
    *reply_header = ch.reply_header;
    if (ch.reply_header.length > 0 && reply_body != NULL)
      {
	if (ch.reply_header.length > reply_body_size)
	  {
	    /* a reply bigger than the caller's buffer is a protocol error */
	    assert (false);
	    return -1;
	  }
	std::memcpy (reply_body, ch.reply_body.data (), ch.reply_header.length);
      }
    return 0;
  }

  /* fire-and-forget (CANCEL) */
  static int
  channel_send (channel &ch, adopt::msg_op op, const void *body, std::size_t body_len)
  {
    adopt::msg_header header;
    header.magic = adopt::PROTO_MAGIC;
    header.op = (std::uint32_t) op;
    header.length = (std::uint32_t) body_len;

    std::lock_guard<std::mutex> guard (ch.send_mutex);
    if (ch.fd < 0)
      {
	return -1;		/* invalidated by the reader (codex F6) */
      }
    if (send_all (ch.fd, &header, sizeof (header)) != 0)
      {
	return -1;
      }
    return body_len > 0 ? send_all (ch.fd, body, body_len) : 0;
  }

  /* must byte-match the server's get_adoption_domain_path (adoption.cpp) */
  static std::string
  adoption_socket_path (const char *db_name)
  {
    const char *cubrid_tmp = envvar_get ("TMP");
    if (cubrid_tmp == NULL || cubrid_tmp[0] == '\0')
      {
	cubrid_tmp = "/tmp";
      }
    std::string path (cubrid_tmp);
    path += "/";
    path += envvar_prefix ();
    path += "_adopt_";
    path += db_name;
    return path;
  }

  /* dial + HELLO + RESYNC; returns NULL when the server is not up (#117 D5:
   * the caller rejects the driver retryably) */
  static std::shared_ptr<channel>
  channel_get_or_dial (manager &m, const std::string &db_name)
  {
    /* single-flight per database: without this, two threads can dial the same db, apply RESYNC accounting twice,
     * and orphan one live channel (codex F7) */
    std::mutex *dial_mutex;
    {
      std::lock_guard<std::mutex> guard (m.channels_mutex);
      auto it = m.channels.find (db_name);
      if (it != m.channels.end () && !it->second->dead.load ())
	{
	  return it->second;
	}
      std::unique_ptr<std::mutex> &slot = m.dial_mutexes[db_name];
      if (slot == NULL)
	{
	  slot.reset (new std::mutex ());
	}
      dial_mutex = slot.get ();
    }
    std::lock_guard<std::mutex> dial_guard (*dial_mutex);

    {
      std::lock_guard<std::mutex> guard (m.channels_mutex);
      auto it = m.channels.find (db_name);
      if (it != m.channels.end () && !it->second->dead.load ())
	{
	  return it->second;
	}
    }

    std::string path = adoption_socket_path (db_name.c_str ());
    struct sockaddr_un addr;
    if (path.length () >= sizeof (addr.sun_path))
      {
	return NULL;
      }
    int fd = socket (AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
      {
	return NULL;
      }
    std::memset (&addr, 0, sizeof (addr));
    addr.sun_family = AF_UNIX;
    std::strcpy (addr.sun_path, path.c_str ());
    if (connect (fd, (struct sockaddr *) &addr, sizeof (addr)) < 0)
      {
	close (fd);
	return NULL;
      }
    UNIT_TEST_STEP ("brd.dial.connected");

    std::shared_ptr<channel> ch;
    try
      {
	ch = std::make_shared<channel> ();
	ch->reply_body.resize (std::max (sizeof (adopt::resync_reply_body)
					 + SERVER_SESSIONS_MAX * sizeof (adopt::resync_token_body) + 64,
					 sizeof (adopt::session_status_reply_body)
					 + adopt::SESSION_STATUS_PAGE * sizeof (adopt::session_stat_row)));
	ch->db_name = db_name;
	ch->generation = m.next_channel_gen++;
	ch->fd = fd;
	ch->reader = std::thread (channel_reader_run, &m, ch);
      }
    catch (const std::exception &)
      {
	if (ch == NULL || !ch->reader.joinable ())
	  {
	    close (fd);	/* no reader owns it yet */
	    return NULL;
	  }
      }
    ch->reader.detach ();

    adopt::hello_body hello;
    std::memset (&hello, 0, sizeof (hello));
    hello.proto_version = adopt::PROTO_VERSION;
    strncpy (hello.broker_name, m.broker_name.c_str (), sizeof (hello.broker_name) - 1);

    adopt::msg_header reply_header;
    adopt::hello_ack_body hello_ack;
    if (channel_request (*ch, adopt::msg_op::HELLO, &hello, sizeof (hello), NULL, 0, -1,
			 &reply_header, &hello_ack, sizeof (hello_ack)) != 0
	|| (adopt::msg_op) reply_header.op != adopt::msg_op::HELLO_ACK
	|| reply_header.length != sizeof (hello_ack) || hello_ack.proto_version != adopt::PROTO_VERSION)
      {
	channel_kill (*ch);
	return NULL;
      }

    /* restart re-sync (#117 D7): the reader admits the snapshot as it arrives,
     * in wire order with the SESSION_ENDs that follow.  A channel that cannot
     * answer is useless: kill it so the next dispatch redials instead of
     * running unaccounted */
    adopt::resync_reply_body resync;
    if (channel_request (*ch, adopt::msg_op::RESYNC, NULL, 0, NULL, 0, -1, &reply_header, NULL, 0) != 0
	|| (adopt::msg_op) reply_header.op != adopt::msg_op::RESYNC_REPLY
	|| reply_header.length < sizeof (resync))
      {
	channel_kill (*ch);
	return NULL;
      }

    std::lock_guard<std::mutex> guard (m.channels_mutex);
    if (ch->dead.load ())
      {
	return NULL;	/* died after its reply: the reader already dropped it */
      }
    m.channels[db_name] = ch;
    UNIT_TEST_STEP_UNLOCKED ("brd.dial.published", m.channels_mutex.native_handle ());
    return ch;
  }

  /* ------------------------------------------------------------------ */
  /* peek engine                                                        */
  /* ------------------------------------------------------------------ */

  static void
  park_finish_health_check (parked_client *pc)
  {
    /* cas_common_main.c:225-233 verbatim: int 0, then active cas_info */
    int zero = 0;
    char cas_info[CAS_INFO_SIZE] =
    { CAS_INFO_STATUS_ACTIVE, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT, CAS_INFO_RESERVED_DEFAULT };
    (void) send_all (pc->fd, &zero, sizeof (int));
    (void) send_all (pc->fd, cas_info, sizeof (cas_info));
  }

  /* db_info complete: absorb health checks, else enqueue the job with the
   * packet stashed for the dispatch thread */
  static void
  park_complete (manager &m, parked_client *pc)
  {
    char db_name[33];
    std::size_t len = strnlen (pc->db_info, 32);
    std::memcpy (db_name, pc->db_info, len);
    db_name[len] = '\0';

    /* an SSL driver's health check is answered inside TLS, by a server (brd_dispatch_job) */
    if (std::strcmp (db_name, HEALTH_CHECK_DUMMY_DB) == 0 && !IS_SSL_CLIENT (pc->job.driver_info))
      {
	park_finish_health_check (pc);
	close (pc->fd);
	delete pc;
	return;
      }

    std::unique_ptr<pending_job> pj (new pending_job ());
    pj->job = pc->job;
    pj->job.clt_sock_fd = pc->fd;
    std::memcpy (pj->db_info, pc->db_info, adopt::DRIVER_DB_INFO_SIZE);
    delete pc;
    job_enqueue (m, std::move (pj));
  }

  static void
  park_drop (manager &m, parked_client *pc)
  {
    (void) m;
    close (pc->fd);
    delete pc;
  }

  static void
  peek_thread_run (manager *m)
  {
    for (;;)
      {
	struct epoll_event events[64];
	int n = epoll_wait (m->epoll_fd, events, 64, 1000);
	if (m->stopping.load ())
	  {
	    break;
	  }

	for (int i = 0; i < n; i++)
	  {
	    if (events[i].data.ptr == NULL)
	      {
		/* wakeup eventfd: drain and admit the inbox */
		std::uint64_t v;
		(void) read (m->wakeup_fd, &v, sizeof (v));
		std::deque<parked_client *> inbox;
		{
		  std::lock_guard<std::mutex> guard (m->park_inbox_mutex);
		  inbox.swap (m->park_inbox);
		}
		for (parked_client *pc : inbox)
		  {
		    struct epoll_event ev;
		    ev.events = EPOLLIN;
		    ev.data.ptr = pc;
		    if (epoll_ctl (m->epoll_fd, EPOLL_CTL_ADD, pc->fd, &ev) != 0)
		      {
			park_drop (*m, pc);
		      }
		    else
		      {
			m->parked[pc] = true;
		      }
		  }
		continue;
	      }

	    parked_client *pc = static_cast<parked_client *> (events[i].data.ptr);
	    bool done = false, drop = false;
	    for (;;)
	      {
		ssize_t r = recv (pc->fd, pc->db_info + pc->got, pc->want - pc->got, 0);
		if (r > 0)
		  {
		    pc->got += (std::size_t) r;
		    if (pc->got == pc->want)
		      {
			done = true;
			break;
		      }
		    continue;
		  }
		if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
		  {
		    drop = true;
		  }
		break;
	      }
	    if (done || drop)
	      {
		(void) epoll_ctl (m->epoll_fd, EPOLL_CTL_DEL, pc->fd, NULL);
		m->parked.erase (pc);
		if (done)
		  {
		    park_complete (*m, pc);
		  }
		else
		  {
		    park_drop (*m, pc);
		  }
	      }
	  }

	/* deadline sweep: a driver that never completes db_info is dropped,
	 * inheriting the old 60s header-read budget */
	time_t now = time (NULL);
	seat_wait_sweep (*m, now);
	for (auto it = m->parked.begin (); it != m->parked.end ();)
	  {
	    parked_client *pc = it->first;
	    if (pc->deadline <= now || UNIT_TEST_CHOICE ("peek.expired", pc, false))
	      {
		(void) epoll_ctl (m->epoll_fd, EPOLL_CTL_DEL, pc->fd, NULL);
		it = m->parked.erase (it);
		park_drop (*m, pc);
	      }
	    else
	      {
		++it;
	      }
	  }
      }

    /* shutdown: drop what is still parked */
    for (auto &pair : m->parked)
      {
	park_drop (*m, pair.first);
      }
    m->parked.clear ();
    close (m->epoll_fd);
    close (m->wakeup_fd);
  }

  static void
  config_path (char *out, std::size_t size, const char *path)
  {
    snprintf (out, size, "%s%s%s", IS_ABS_PATH (path) ? "" : get_cubrid_home (), IS_ABS_PATH (path) ? "" : "/", path);
  }

  static void
  config_snapshot (manager &m, adopt::session_config &config)
  {
    const T_SHM_APPL_SERVER *shm = m.shm;
    std::lock_guard<std::mutex> guard (m.config_mutex);

    std::memset (&config, 0, sizeof (config));
    config.seq = ++m.config_seq;
    if (shm->sql_log_change_count != m.sql_log_seen)
      {
	m.sql_log_seen = shm->sql_log_change_count;
	m.sql_log_seq = config.seq;
      }
    config.sql_log_seq = m.sql_log_seq;
    config.sql_log_mode = shm->sql_log_mode;
    snprintf (config.sql_log_user, sizeof (config.sql_log_user), "%s", shm->sql_log_user);
    snprintf (config.sql_log_client_ip, sizeof (config.sql_log_client_ip), "%s", shm->sql_log_client_ip);
    config.slow_log_mode = shm->slow_log_mode;
    config.sql_log2 = shm->sql_log2;
    config.sql_log_max_size = shm->sql_log_max_size;
    config.access_log = shm->access_log;
    config.access_log_max_size = shm->access_log_max_size;
    config.long_query_time = shm->long_query_time;
    config.long_transaction_time = shm->long_transaction_time;
    config.jdbc_cache = shm->jdbc_cache;
    config.jdbc_cache_only_hint = shm->jdbc_cache_only_hint;
    config.jdbc_cache_life_time = shm->jdbc_cache_life_time;
    config.statement_pooling = shm->statement_pooling;
    config.cci_default_autocommit = shm->cci_default_autocommit;
    config.max_prepared_stmt_count = shm->max_prepared_stmt_count;
    config.max_cached_stmt_count = shm->max_cached_stmt_count;
    config.session_timeout = shm->session_timeout;
    config.query_timeout = shm->query_timeout;
    config.max_string_length = shm->max_string_length;
    config.trigger_action_flag = shm->trigger_action_flag;
    config.stripped_column_name = shm->stripped_column_name;
    config.net_buf_size = shm->net_buf_size;
    config.appl_server_max_size = shm->appl_server_max_size;
    config.appl_server_hard_limit = shm->appl_server_hard_limit;
    config.query_replace_shm_key = shm->query_replace_shm_key;
    config.broker_shm_id = m.shm_key;
    config_path (config.log_dir, sizeof (config.log_dir), shm->log_dir);
    config_path (config.slow_log_dir, sizeof (config.slow_log_dir), shm->slow_log_dir);
    config_path (config.err_log_dir, sizeof (config.err_log_dir), shm->err_log_dir);
    config_path (config.access_log_file, sizeof (config.access_log_file), shm->access_log_file);
  }

  /* the databases whose server has an adoption socket on this host */
  static std::vector<std::string>
  listening_databases (void)
  {
    std::vector<std::string> names;
    std::string socket_prefix = adoption_socket_path ("");
    const std::size_t slash = socket_prefix.rfind ('/');
    const std::string directory = socket_prefix.substr (0, slash);
    const std::string prefix = socket_prefix.substr (slash + 1);

    DIR *dir = opendir (directory.c_str ());
    if (dir != NULL)
      {
	struct dirent *entry;
	while ((entry = readdir (dir)) != NULL)
	  {
	    if (std::strncmp (entry->d_name, prefix.c_str (), prefix.size ()) == 0
		&& entry->d_name[prefix.size ()] != '\0')
	      {
		names.push_back (entry->d_name + prefix.size ());
	      }
	  }
	closedir (dir);
      }
    return names;
  }

  /* a channel to every server that listens on this host: one whose sessions outlived this broker's restart, or
   * its channel's death, is in the token table again (RESYNC).  A socket nobody listens on is a server that
   * stopped: it holds no session. */
  static void
  dial_listening_servers (manager &m)
  {
    for (const std::string &name : listening_databases ())
      {
	(void) channel_get_or_dial (m, name);
      }
  }

  /* True when no server on this host would take a session of this broker: every server it has a channel to
   * refuses its type, or none listens.  With no channel the listening servers are dialed, all at once: one may
   * have started since the last client, and a server that does not answer holds up only its own dial.  A server
   * that takes the type makes it false whatever database the client will name: that is known only after the ack. */
  static bool
  no_server_admits (manager &m)
  {
    const std::uint32_t mine = adopt::admission_type_bit (m.shm->access_mode, m.shm->replica_only_flag);
    {
      bool any = false;
      std::lock_guard<std::mutex> guard (m.channels_mutex);
      for (const auto &pair : m.channels)
	{
	  if (pair.second->dead.load ())
	    {
	      continue;
	    }
	  if ((pair.second->refused_types.load () & mine) == 0)
	    {
	      return false;
	    }
	  any = true;
	}
      if (any)
	{
	  return true;
	}
    }

    struct dial_race
    {
      std::mutex mutex;
      std::condition_variable cv;
      std::size_t left = 0;
      bool admitted = false;
    };
    const std::vector<std::string> names = listening_databases ();
    if (names.empty ())
      {
	/* no server listens yet: let brd_park_client read db_info so reject_client_no_server
	 * returns ER_BO_CONNECT_FAILED (-677) in the broker's message language */
	return false;
      }
    std::shared_ptr<dial_race> race = std::make_shared<dial_race> ();
    race->left = names.size ();
    manager *mp = &m;
    for (const std::string &name : names)
      {
	auto dial = [mp, race, name, mine] ()
	{
	  std::shared_ptr<channel> ch = channel_get_or_dial (*mp, name);
	  const bool takes = ch != NULL && (ch->refused_types.load () & mine) == 0;
	  std::lock_guard<std::mutex> guard (race->mutex);
	  race->left--;
	  race->admitted = race->admitted || takes;
	  race->cv.notify_all ();
	};
	try
	  {
	    std::thread (dial).detach ();
	  }
	catch (const std::exception &)
	  {
	    dial ();
	  }
      }
    UNIT_TEST_STEP ("isl.recv.dialing");
    std::unique_lock<std::mutex> lock (race->mutex);
    race->cv.wait (lock, [&race] ()
    {
      return race->admitted || race->left == 0;
    });
    return !race->admitted;
  }

  /* An SSL driver's health check names no database and any server answers it inside TLS (driver_session.cpp):
   * DIRECT_HANDOFF_SSL_DB's server, else one that takes this broker's sessions.  None: the dummy name, which no
   * server listens for. */
  static std::string
  ssl_health_check_db (manager &m)
  {
    if (!m.ssl_db.empty ())
      {
	return m.ssl_db;
      }
    const std::uint32_t mine = adopt::admission_type_bit (m.shm->access_mode, m.shm->replica_only_flag);
    std::lock_guard<std::mutex> guard (m.channels_mutex);
    for (const auto &pair : m.channels)
      {
	if (!pair.second->dead.load () && (pair.second->refused_types.load () & mine) == 0)
	  {
	    return pair.first;
	  }
      }
    return HEALTH_CHECK_DUMMY_DB;
  }
  /* the server reads an SSL driver's health check inside TLS and checks only the name it was routed by (HANDOFF):
   * the dummy name in db_info becomes that route.  True when it did. */
  static bool
  route_ssl_health_check (manager &m, const char *driver_info, char *db_info)
  {
    if (!IS_SSL_CLIENT (driver_info) || strncmp (db_info, HEALTH_CHECK_DUMMY_DB, SRV_CON_DBNAME_SIZE) != 0)
      {
	return false;
      }
    const std::string route = ssl_health_check_db (m);
    std::memset (db_info, 0, SRV_CON_DBNAME_SIZE);
    std::strncpy (db_info, route.c_str (), SRV_CON_DBNAME_SIZE);
    return true;
  }


  /* A change or a reset goes to every server that may hold a session of this broker: the channels it has,
   * and the servers whose sessions outlived this broker's restart and to which no client was routed since.
   * Returns the sessions reached, or -1 when a server did not answer. */
  static int
  control_broadcast (manager &m, std::uint32_t op, const BRD_CONTROL_SESSION_LOG_BODY *session_log)
  {
    bool incomplete = false;
    int affected = 0;

    UNIT_TEST_STEP ("conf.ctl.begin");
    dial_listening_servers (m);

    std::vector<std::shared_ptr<channel>> targets;
    {
      std::lock_guard<std::mutex> guard (m.channels_mutex);
      for (const auto &pair : m.channels)
	{
	  if (!pair.second->dead.load ())
	    {
	      targets.push_back (pair.second);
	    }
	}
    }
    UNIT_TEST_STEP ("conf.ctl.start");

    adopt::session_config config;
    adopt::session_log_body log_body;
    const void *body = &config;
    std::size_t body_size = sizeof (config);
    adopt::msg_op body_op = adopt::msg_op::SESSION_CONFIG;
    if (op == BRD_CONTROL_SESSION_LOG)
      {
	std::memset (&log_body, 0, sizeof (log_body));
	{
	  std::lock_guard<std::mutex> guard (m.config_mutex);
	  log_body.seq = ++m.config_seq;
	}
	log_body.log_index = session_log->log_index;
	log_body.sql_log_mode = session_log->sql_log_mode;
	body = &log_body;
	body_size = sizeof (log_body);
	body_op = adopt::msg_op::SESSION_LOG;
      }
    else if (op == BRD_CONTROL_CONFIG)
      {
	config_snapshot (m, config);
      }
    UNIT_TEST_STEP ("conf.ctl.snap");
    for (const auto &ch : targets)
      {
	if (op == BRD_CONTROL_RESET)
	  {
	    if (channel_send (*ch, adopt::msg_op::RESET, NULL, 0) != 0)
	      {
		incomplete = true;
	      }
	    continue;
	  }
	adopt::msg_header header;
	adopt::session_change_reply reply = { 0 };
	if (channel_request (*ch, body_op, body, body_size, NULL, 0, -1, &header, &reply, sizeof (reply)) != 0
	    || (adopt::msg_op) header.op != adopt::msg_op::SESSION_CONFIG_REPLY || header.length != sizeof (reply))
	  {
	    incomplete = true;
	    UNIT_TEST_STEP ("conf.ctl.replied");
	    continue;
	  }
	affected += reply.affected;
	UNIT_TEST_STEP ("conf.ctl.replied");
      }
    return incomplete ? -1 : affected;
  }

  /* 'cubrid broker status': the rows of this broker's sessions, asked of every server as control_broadcast
   * reaches them. Returns false when a server did not answer; its sessions are not in rows. */
  static bool
  control_status (manager &m, std::vector<adopt::broker_status_row> &rows)
  {
    bool complete = true;

    dial_listening_servers (m);

    std::vector<std::shared_ptr<channel>> targets;
    {
      std::lock_guard<std::mutex> guard (m.channels_mutex);
      for (const auto &pair : m.channels)
	{
	  if (!pair.second->dead.load ())
	    {
	      targets.push_back (pair.second);
	    }
	}
    }

    std::vector<char> page (sizeof (adopt::session_status_reply_body)
			    + adopt::SESSION_STATUS_PAGE * sizeof (adopt::session_stat_row));
    for (const auto &ch : targets)
      {
	adopt::session_status_body body = { 0 };
	adopt::session_status_reply_body reply;
	do
	  {
	    adopt::msg_header header;
	    reply.more = 0;
	    if (channel_request (*ch, adopt::msg_op::SESSION_STATUS, &body, sizeof (body), NULL, 0, -1, &header,
				 page.data (), page.size ()) != 0
		|| (adopt::msg_op) header.op != adopt::msg_op::SESSION_STATUS_REPLY || header.length < sizeof (reply))
	      {
		complete = false;
		break;
	      }
	    std::memcpy (&reply, page.data (), sizeof (reply));
	    if (reply.count > adopt::SESSION_STATUS_PAGE
		|| header.length != sizeof (reply) + reply.count * sizeof (adopt::session_stat_row))
	      {
		complete = false;
		break;
	      }
	    for (std::uint32_t i = 0; i < reply.count; i++)
	      {
		adopt::broker_status_row row;
		std::memset (&row, 0, sizeof (row));
		std::memcpy (&row.row, page.data () + sizeof (reply) + i * sizeof (adopt::session_stat_row),
			     sizeof (row.row));
		row.server_pid = reply.server_pid;
		snprintf (row.db_name, sizeof (row.db_name), "%s", ch->db_name.c_str ());
		body.after_token = row.row.token;
		rows.push_back (row);
	      }
	    UNIT_TEST_STEP ("status.list.took");
	  }
	while (reply.more != 0 && reply.count > 0);
      }
    return complete;
  }

  static void
  control_thread_run (manager *m)
  {
    while (!m->stopping.load ())
      {
	struct pollfd pending = { m->control_fd, POLLIN, 0 };
	if (poll (&pending, 1, 1000) <= 0)
	  {
	    continue;
	  }
	int fd = accept4 (m->control_fd, NULL, NULL, SOCK_CLOEXEC);
	if (fd < 0)
	  {
	    continue;
	  }
	struct ucred peer;
	socklen_t size = sizeof (peer);
	struct timeval timeout = { 5, 0 };
	std::uint32_t op = 0;
	BRD_CONTROL_SESSION_LOG_BODY session_log;
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));
	(void) setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof (timeout));
	/* the socket file is 0600; the peer check keeps another user out when the directory is shared */
	if (getsockopt (fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 && peer.uid == geteuid ()
	    && recv_all (fd, &op, sizeof (op)) == 0)
	  {
	    if (op == BRD_CONTROL_CONFIG || op == BRD_CONTROL_RESET)
	      {
		std::int32_t result = control_broadcast (*m, op, NULL);
		(void) send_all (fd, &result, sizeof (result));
	      }
	    else if (op == BRD_CONTROL_STATUS)
	      {
		try
		  {
		    std::vector<adopt::broker_status_row> rows;
		    const bool complete = control_status (*m, rows);
		    std::int32_t result = complete ? (std::int32_t) rows.size () : - (std::int32_t) rows.size () - 1;
		    if (send_all (fd, &result, sizeof (result)) == 0 && !rows.empty ())
		      {
			(void) send_all (fd, rows.data (), rows.size () * sizeof (rows[0]));
		      }
		  }
		catch (const std::bad_alloc &)
		  {
		    /* no answer: the monitor shows the broker without its sessions */
		  }
	      }
	    else if (op == BRD_CONTROL_SESSION_LOG && recv_all (fd, &session_log, sizeof (session_log)) == 0)
	      {
		std::int32_t result = control_broadcast (*m, op, &session_log);
		(void) send_all (fd, &result, sizeof (result));
	      }
	  }
	close (fd);
      }
  }

  static int
  control_start (manager &m)
  {
    char path[BROKER_PATH_MAX];
    struct sockaddr_un address;

    char directory[BROKER_PATH_MAX];

    get_cubrid_file (FID_SOCK_DIR, directory, sizeof (directory));
    if ((std::size_t) snprintf (path, sizeof (path), BRD_CONTROL_SOCKET_FORMAT, directory, m.shm_key)
	>= sizeof (address.sun_path))
      {
	return -1;
      }
    std::memset (&address, 0, sizeof (address));
    address.sun_family = AF_UNIX;
    std::strcpy (address.sun_path, path);
    int fd = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
      {
	return -1;
      }
    (void) unlink (path);	/* this broker owns the shm key the name is made of */
    if (bind (fd, (struct sockaddr *) &address, sizeof (address)) != 0 || chmod (path, 0600) != 0
	|| listen (fd, SOMAXCONN) != 0)
      {
	close (fd);
	unlink (path);
	return -1;
      }
    m.control_fd = fd;
    m.control_path = path;
    m.control_thread = std::thread (control_thread_run, &m);
    return 0;
  }
}				/* namespace brd */

/* -------------------------------------------------------------------- */
/* C facade                                                             */
/* -------------------------------------------------------------------- */

using namespace brd;

int
brd_init (const char *broker_name, T_SHM_APPL_SERVER *shm_appl, int shm_key, const char *ssl_db,
	  T_MAX_HEAP_NODE *job_queue, int job_queue_size,
	  pthread_mutex_t *job_queue_mutex, pthread_cond_t *job_queue_cond)
{
  assert (brd_Manager == NULL);
  manager *m = new manager ();
  m->broker_name = broker_name;
  m->shm = shm_appl;
  shm_appl->brd_num_accepted = shm_appl->brd_num_handoffs = shm_appl->brd_num_rejected = 0;
  shm_appl->brd_num_tx = shm_appl->brd_num_qx = shm_appl->brd_num_lt = shm_appl->brd_num_lq = 0;
  shm_appl->brd_num_eq = shm_appl->brd_num_select = shm_appl->brd_num_insert = 0;
  shm_appl->brd_num_update = shm_appl->brd_num_delete = 0;
  shm_appl->brd_num_qr_prepare = shm_appl->brd_num_qr_execute = shm_appl->brd_num_qr_fallback = 0;
  shm_appl->brd_slots_used = 0;
  m->shm_key = shm_key;
  m->ssl_db = ssl_db;
  {
    /* above every seq of a broker of this name that ran before: shortcut: holds while the clock does not go
     * back across a restart; a seq kept in the broker's files would not depend on it */
    struct timeval now;

    gettimeofday (&now, NULL);
    m->config_seq = (std::uint64_t) now.tv_sec * 1000000 + (std::uint64_t) now.tv_usec;
    /* the conf of a started broker is its file's: above every session's own SQL_LOG mode the old process gave */
    m->sql_log_seq = ++m->config_seq;
    m->sql_log_seen = shm_appl->sql_log_change_count;
  }
  m->job_queue = job_queue;
  m->job_queue_size = job_queue_size;
  m->job_queue_mutex = job_queue_mutex;
  m->job_queue_cond = job_queue_cond;

  m->epoll_fd = epoll_create1 (EPOLL_CLOEXEC);
  m->wakeup_fd = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);
  struct epoll_event ev;
  ev.events = EPOLLIN;
  ev.data.ptr = NULL;		/* NULL tags the wakeup fd */
  if (m->epoll_fd < 0 || m->wakeup_fd < 0 || epoll_ctl (m->epoll_fd, EPOLL_CTL_ADD, m->wakeup_fd, &ev) != 0
      || control_start (*m) != 0)
    {
      if (m->epoll_fd >= 0)
	{
	  close (m->epoll_fd);
	}
      if (m->wakeup_fd >= 0)
	{
	  close (m->wakeup_fd);
	}
      delete m;
      return -1;
    }

  /* connection_timeout of cubrid.conf; shortcut: a [@database] section is not read, read it per channel when
   * one broker must wait differently per database */
#if defined (CUBRID_UNIT_TEST_ENABLED)
  if (!bridge_restarting)
#endif
    {
      (void) sysprm_load_and_init (NULL, NULL, SYSPRM_IGNORE_INTL_PARAMS);
    }
  m->connection_timeout = prm_get_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT);

  m->peek_thread = std::thread (peek_thread_run, m);
  brd_Manager = m;
  return 0;
}

void
brd_final (void)
{
  manager *m = brd_Manager;
  if (m == NULL)
    {
      return;
    }
  m->stopping.store (true);
  std::uint64_t one = 1;
  (void) write (m->wakeup_fd, &one, sizeof (one));
  if (m->peek_thread.joinable ())
    {
      m->peek_thread.join ();
    }
  if (m->control_thread.joinable ())
    {
      m->control_thread.join ();
    }
  close (m->control_fd);
  unlink (m->control_path.c_str ());
  brd_Manager = NULL;
  /* channels/threads are detached; the process is exiting */
}

void
brd_park_client (SOCKET clt_sock_fd, const T_MAX_HEAP_NODE *job)
{
  manager *m = brd_Manager;
  if (m == NULL)
    {
      close (clt_sock_fd);
      return;
    }

  m->shm->brd_num_accepted++;	/* the receiver thread only */

  /* Where the driver waits for the ack of its header is the only place a refusal sends every driver to its
   * next altHost: after the ack a JDBC driver ends its connect on any error. */
  if (no_server_admits (*m))
    {
      __atomic_add_fetch (&m->shm->brd_num_rejected, 1, __ATOMIC_RELAXED);
      send_error_code_to_driver (clt_sock_fd, CAS_ER_FREE_SERVER, job->driver_info);
      close (clt_sock_fd);
      return;
    }

  /* The db_info of an SSL client is encrypted; its server ends TLS and reads the packet.  No ack here: the driver
   * starts TLS on the ack and gives the ServerHello one second, so the ack is sent once a server holds the
   * connection (brd_dispatch_job), as the CAS sent it right before its SSL_accept. */
  int reply = 0;		/* the ack the CAS sent before reading db_info (cas_common_main.c:179) */
  std::size_t want = adopt::DRIVER_DB_INFO_SIZE;
  if (IS_SSL_CLIENT (job->driver_info))
    {
      if (ssl_names_db (job->driver_info))
	{
	  /* the driver sends the name in cleartext when asked */
	  reply = SRV_CON_SSL_DBNAME_REQUEST;
	  want = SRV_CON_DBNAME_SIZE;
	}
      else if (m->ssl_db.empty ())
	{
	  /* a driver that does not name its database has nowhere to go */
	  __atomic_add_fetch (&m->shm->brd_num_rejected, 1, __ATOMIC_RELAXED);
	  send_error_code_to_driver (clt_sock_fd, CAS_ER_SSL_TYPE_NOT_ALLOWED, job->driver_info);
	  close (clt_sock_fd);
	  return;
	}
      else
	{
	  /* it goes to DIRECT_HANDOFF_SSL_DB */
	  parked_client *ssl_pc = new parked_client ();
	  ssl_pc->fd = clt_sock_fd;
	  ssl_pc->job = *job;
	  std::strncpy (ssl_pc->db_info, m->ssl_db.c_str (), SRV_CON_DBNAME_SIZE);
	  park_complete (*m, ssl_pc);
	  return;
	}
    }

  reply = htonl (reply);
  if (send_all (clt_sock_fd, &reply, sizeof (reply)) != 0)
    {
      close (clt_sock_fd);
      return;
    }

  int flags = fcntl (clt_sock_fd, F_GETFL, 0);
  (void) fcntl (clt_sock_fd, F_SETFL, flags | O_NONBLOCK);

  parked_client *pc = new parked_client ();	/* value-initialized: db_info zero past what the driver sends */
  pc->fd = clt_sock_fd;
  pc->job = *job;
  pc->got = 0;
  pc->want = want;
  pc->deadline = time (NULL) + DB_INFO_PEEK_TIMEOUT_SEC;

  {
    std::lock_guard<std::mutex> guard (m->park_inbox_mutex);
    m->park_inbox.push_back (pc);
  }
  std::uint64_t one = 1;
  (void) write (m->wakeup_fd, &one, sizeof (one));
}

void
brd_dispatch_job (T_MAX_HEAP_NODE *job)
{
  manager *m = brd_Manager;
  if (m == NULL)
    {
      return;
    }

  std::unique_ptr<pending_job> pj;
  {
    std::lock_guard<std::mutex> guard (m->db_info_mutex);
    auto it = m->db_info_by_job.find (job->id);
    if (it != m->db_info_by_job.end ())
      {
	pj = std::move (it->second);
	m->db_info_by_job.erase (it);
      }
  }
  if (pj == NULL)
    {
      brd_debug ("dispatch job=%d: no db_info", job->id);
      reject_client (*m, job->clt_sock_fd, CAS_ER_FREE_SERVER, job->driver_info);
      close (job->clt_sock_fd);
      return;
    }
  pj->job = *job;	/* the dequeued node: what a wait for a seat puts back into the queue */

  char db_name[33];
  std::size_t len = strnlen (pj->db_info, 32);
  std::memcpy (db_name, pj->db_info, len);
  db_name[len] = '\0';

  UNIT_TEST_STEP ("brd.disp.start");

  /* only this database's server is dialed and re-synced (its channel's RESYNC): a server of another database
   * that has not been re-synced since this broker started may hold a session with the token drawn below */
  if (route_ssl_health_check (*m, job->driver_info, pj->db_info))
    {
      std::snprintf (db_name, sizeof (db_name), "%.*s", SRV_CON_DBNAME_SIZE, pj->db_info);
    }
  std::shared_ptr<channel> ch = channel_get_or_dial (*m, db_name);
  if (UNIT_TEST_CHOICE ("disp.server_down", m, false) || ch == NULL)
    {
      /* server not up: immediate retryable rejection (#117 D5/D7) */
      reject_client_no_server (*m, job->clt_sock_fd, db_name, job->driver_info);
      close (job->clt_sock_fd);
      return;
    }
  UNIT_TEST_STEP ("brd.disp.channel");

  /* a new connection waits behind those of its database already waiting for a seat; another database's go on.  Ones
   * that went back after their login wait for a normal seat only: a new one, which may be a DBA's for the reserve,
   * tries past them, and a non-DBA one goes back behind them after its own login */
  if (!pj->waiting)
    {
      bool behind = false;
      {
	std::lock_guard<std::mutex> guard (m->waits_mutex);
	auto it = m->waits.find (db_name);
	const auto refused = [] (const pending_job *w)
	{
	  return !w->normal_seat_only;
	};
	if (it != m->waits.end () && std::any_of (it->second.jobs.begin (), it->second.jobs.end (), refused))
	  {
	    pj->seen = it->second.generation;
	    behind = true;
	  }
      }
      if (behind)
	{
	  seat_wait (*m, db_name, std::move (pj));
	  return;
	}
    }
  brd_debug ("dispatch db=%s gen=%llu sessions=%d", db_name, (unsigned long long) ch->generation,
	     m->slots_used.load ());
  if (UNIT_TEST_CHOICE ("brd.seat.gave_up", m, false))
    {
      /* a unit test: the connection's wait for a seat ended at its deadline, the driver gets the retryable error */
      reject_client (*m, job->clt_sock_fd, CAS_ER_FREE_SERVER, job->driver_info);
      close (job->clt_sock_fd);
      return;
    }

  UNIT_TEST_STEP ("brd.disp.admitted");

  adopt::handoff_body body;
  std::memset (&body, 0, sizeof (body));
  config_snapshot (*m, body.config);
  UNIT_TEST_STEP ("conf.disp.snap");
  std::memcpy (&body.client_ip, job->ip_addr, 4);
  body.client_port = job->port;
  body.slot_idx = 0;	/* per-slot identity retired with the CAS pool */
  /* broker-owned connect-reply facts (cas_bi_make_broker_info bytes 0-3);
   * the server overwrites its own bytes 4-7 (proto version, function
   * flags, system-param bits) when it builds the reply */
  body.broker_info[BROKER_INFO_DBMS_TYPE] = CAS_DBMS_CUBRID;
  body.broker_info[BROKER_INFO_KEEP_CONNECTION] = CAS_KEEP_CONNECTION_ON;
  body.broker_info[BROKER_INFO_STATEMENT_POOLING] =
	  m->shm->statement_pooling ? CAS_STATEMENT_POOLING_ON : CAS_STATEMENT_POOLING_OFF;
  body.broker_info[BROKER_INFO_CCI_PCONNECT] = m->shm->cci_pconnect ? CCI_PCONNECT_ON : CCI_PCONNECT_OFF;
  body.keep_con_auto = m->shm->keep_connection == KEEP_CON_AUTO ? 1 : 0;
  body.access_mode = (std::uint8_t) m->shm->access_mode;
  body.replica_only = m->shm->replica_only_flag ? 1 : 0;
  body.normal_seat_only = pj->normal_seat_only ? 1 : 0;
  body.wait_deadline = pj->waiting ? (std::int64_t) pj->deadline : 0;
  std::memcpy (body.driver_header, job->driver_info, adopt::DRIVER_HEADER_SIZE);
  std::memcpy (body.db_info, pj->db_info, adopt::DRIVER_DB_INFO_SIZE);

  adopt::msg_header reply_header;
  char reply_body[64];
  bool fd_transferred = false;
  int handoff_result;
  for (;;)
    {
      body.token = tokens_draw (*m);
      if (body.token == 0)
	{
	  reject_client (*m, job->clt_sock_fd, CAS_ER_FREE_SERVER, job->driver_info);
	  close (job->clt_sock_fd);
	  return;
	}
      fd_transferred = false;
      handoff_result = channel_request (*ch, adopt::msg_op::HANDOFF, &body, sizeof (body), NULL, 0,
					job->clt_sock_fd, &reply_header, reply_body, sizeof (reply_body),
					&fd_transferred);
      tokens_undraw (*m, body.token);
      /* a session of another broker, or of a DIRECT_CONNECT, has the token on that server: it closed its copy of
       * the connection, and the handoff goes again with another token */
      adopt::reject_body reject = { 0, 0 };
      if (handoff_result != 0 || (adopt::msg_op) reply_header.op != adopt::msg_op::HANDOFF_REJECT
	  || reply_header.length != sizeof (reject))
	{
	  break;
	}
      std::memcpy (&reject, reply_body, sizeof (reject));
      if (reject.reason != (std::int32_t) adopt::reject_reason::TOKEN_TAKEN)
	{
	  break;
	}
      UNIT_TEST_STEP ("brd.disp.taken");
    }
  if (handoff_result != 0)
    {
      brd_debug ("handoff db=%s: request failed/timeout", db_name);
      if (!fd_transferred)
	{
	  reject_client (*m, job->clt_sock_fd, CAS_ER_FREE_SERVER, job->driver_info);
	}
      /* else the server holds the connection: it serves the driver, or drops
       * it when this broker no longer reads the channel */
      close (job->clt_sock_fd);
      return;
    }

  brd_debug ("handoff db=%s: reply op=%u len=%u", db_name, reply_header.op, reply_header.length);
  if ((adopt::msg_op) reply_header.op == adopt::msg_op::HANDOFF_ACK
      && reply_header.length == sizeof (adopt::resync_token_body))
    {
      /* the channel reader admitted the token (slot + table) before it
       * released this reply */
      if (IS_SSL_CLIENT (job->driver_info))
	{
	  /* the ack brd_park_client held back: the TLS handshake starts against the session that has the fd */
	  int zero = 0;
	  (void) send_all (job->clt_sock_fd, &zero, sizeof (int));
	}
      __atomic_add_fetch (&m->shm->brd_num_handoffs, 1, __ATOMIC_RELAXED);	/* the lanes of every database */
      close (job->clt_sock_fd);	/* the server owns the connection now */
      if (pj->waiting)
	{
	  seat_pass_on (*m, db_name);
	}
      return;
    }

  /* HANDOFF_REJECT for want of a seat: the connection waits in its database's list until a seat is given back,
   * or its deadline after its last try */
  adopt::reject_body reject = { 0, 0 };
  if ((adopt::msg_op) reply_header.op == adopt::msg_op::HANDOFF_REJECT && reply_header.length == sizeof (reject))
    {
      std::memcpy (&reject, reply_body, sizeof (reject));
    }
  if (reject.reason == (std::int32_t) adopt::reject_reason::CLIENTS_EXCEEDED && !pj->last)
    {
      pj->seen = reject.seat_generation;
      seat_wait (*m, db_name, std::move (pj));
      return;
    }

  /* shutting down, a malformed handoff, or no seat by the deadline — a negative ACK proves no session was
   * started, so the driver gets the retryable error */
  brd_debug ("handoff db=%s: refused op=%u reason=%d last=%d", db_name, reply_header.op, reject.reason, pj->last);
  reject_client (*m, job->clt_sock_fd, CAS_ER_FREE_SERVER, job->driver_info);
  close (job->clt_sock_fd);
}

/* the lane takes its next job (waiting for one, or false when it has none) and hands it off */
static bool
lane_dispatch_one (lane *ln, bool wait)
{
  T_MAX_HEAP_NODE job;
  {
    std::unique_lock<std::mutex> lock (ln->mutex);
    if (wait)
      {
	ln->cv.wait (lock, [ln] ()
	{
	  return !ln->jobs.empty ();
	});
      }
    else if (ln->jobs.empty ())
      {
	return false;
      }
    job = ln->jobs.front ();
    ln->jobs.pop_front ();
    ln->busy = 1;
  }
  brd_dispatch_job (&job);
  std::lock_guard<std::mutex> guard (ln->mutex);
  ln->busy = 0;
  return true;
}

/* a lane's thread: it takes its database's jobs one at a time, for the broker's life */
static void
lane_run (lane *ln)
{
  for (;;)
    {
      (void) lane_dispatch_one (ln, true);
    }
}

void
brd_route_job (T_MAX_HEAP_NODE *job)
{
  manager *m = brd_Manager;
  if (m == NULL)
    {
      return;
    }

  char db_name[SRV_CON_DBNAME_SIZE + 1];
  bool counted;
  {
    std::lock_guard<std::mutex> guard (m->db_info_mutex);
    auto it = m->db_info_by_job.find (job->id);
    if (it == m->db_info_by_job.end ())
      {
	brd_dispatch_job (job);	/* refuses it at once */
	return;
      }
    pending_job &pj = *it->second;
    (void) route_ssl_health_check (*m, job->driver_info, pj.db_info);
    std::snprintf (db_name, sizeof (db_name), "%.*s", SRV_CON_DBNAME_SIZE, pj.db_info);
    /* one that waited for a seat, or came back from its login, was counted when it arrived */
    counted = !pj.waiting && !pj.normal_seat_only;
  }

  /* a database whose server has no adoption socket gets no lane: a lane per name a client sends would have no
   * bound */
  lane *ln = NULL;
  {
    std::lock_guard<std::mutex> guard (m->lanes_mutex);
    auto it = m->lanes.find (db_name);
    if (it != m->lanes.end ())
      {
	ln = it->second.get ();
      }
  }
  if (ln == NULL)
    {
      if (access (adoption_socket_path (db_name).c_str (), F_OK) != 0)
	{
	  {
	    std::lock_guard<std::mutex> guard (m->db_info_mutex);
	    m->db_info_by_job.erase (job->id);
	  }
	  reject_client_no_server (*m, job->clt_sock_fd, db_name, job->driver_info);
	  close (job->clt_sock_fd);
	  return;
	}
      std::lock_guard<std::mutex> guard (m->lanes_mutex);
      std::unique_ptr<lane> &slot = m->lanes[db_name];
      if (slot == NULL)
	{
	  std::unique_ptr<lane> made (new lane ());
	  try
	    {
	      /* a unit test's lane is an actor of the test (bridge_brd_lane_run_one) */
	      if (!UNIT_TEST_CHOICE ("isl.route.no_thread", m, false))
		{
		  std::thread (lane_run, made.get ()).detach ();
		}
	    }
	  catch (const std::exception &)
	    {
	      m->lanes.erase (db_name);
	      brd_dispatch_job (job);	/* shortcut: dispatched here when no thread can be made */
	      return;
	    }
	  slot = std::move (made);
	}
      ln = slot.get ();
    }

  /* JOB_QUEUE_SIZE bounds the connections one database holds: those its lane has and those waiting for a seat */
  std::size_t waiting = 0;
  if (counted)
    {
      std::lock_guard<std::mutex> guard (m->waits_mutex);
      auto it = m->waits.find (db_name);
      waiting = it == m->waits.end () ? 0 : it->second.jobs.size ();
    }
  {
    std::lock_guard<std::mutex> guard (ln->mutex);
    if (!counted || ln->jobs.size () + ln->busy + waiting < (std::size_t) m->job_queue_size)
      {
	ln->jobs.push_back (*job);
	ln->cv.notify_one ();
	return;
      }
  }
  brd_debug ("route db=%s: %d connections held", db_name, m->job_queue_size);
  {
    std::lock_guard<std::mutex> guard (m->db_info_mutex);
    m->db_info_by_job.erase (job->id);
  }
  reject_client (*m, job->clt_sock_fd, CAS_ER_FREE_SERVER, job->driver_info);
  close (job->clt_sock_fd);
}

/* the token's admitting channel after the legacy anti-spoof check: the
 * client ip must match, and the port too when the request carries one */
static std::shared_ptr<channel>
brd_token_channel (manager &m, unsigned int token, const unsigned char *clt_ip, unsigned short clt_port)
{
  token_info found;
  bool have = false;
  {
    std::unique_lock<std::mutex> guard (m.tokens_mutex);
    /* The server starts serving the client right after writing HANDOFF_ACK, so a cancel can reach the broker
     * before channel_reader admits the token into m.tokens; wait while this token's HANDOFF is still in flight. */
    if (m.tokens.count (token) == 0 && m.drawing.count (token) != 0)
      {
	m.tokens_cv.wait_for (guard, std::chrono::seconds (5),
			      [&m, token] { return m.tokens.count (token) != 0 || m.drawing.count (token) == 0; });
      }
    auto range = m.tokens.equal_range (token);
    for (auto it = range.first; it != range.second; ++it)
      {
	if ((clt_ip == NULL || std::memcmp (it->second.clt_ip, clt_ip, 4) == 0)
	    && (clt_port == 0 || it->second.clt_port == clt_port))
	  {
	    if (have)
	      {
		return NULL;	/* ambiguous: never pick an arbitrary session */
	      }
	    found = it->second;
	    have = true;
	  }
      }
  }
  if (!have)
    {
      brd_debug ("token=%u: unknown or spoof check failed", token);
      return NULL;
    }
  return channel_of_token (m, found);
}

int
brd_cancel (unsigned int token, const unsigned char *clt_ip, unsigned short clt_port, bool has_session_id,
	    unsigned int session_id)
{
  manager *m = brd_Manager;
  if (m == NULL)
    {
      return -1;
    }

  std::shared_ptr<channel> ch = brd_token_channel (*m, token, clt_ip, clt_port);
  UNIT_TEST_STEP ("brd.cancel.looked");
  if (ch == NULL)
    {
      return -1;
    }
  UNIT_TEST_STEP ("tok.cancel.found");
  adopt::session_ref_body body = { token, session_id, clt_port, (std::uint8_t) (has_session_id ? 1 : 0), 0 };
  adopt::msg_header reply_header;
  adopt::cancel_reply_body reply;
  if (channel_request (*ch, adopt::msg_op::CANCEL, &body, sizeof (body), NULL, 0, -1,
		       &reply_header, &reply, sizeof (reply)) != 0
      || (adopt::msg_op) reply_header.op != adopt::msg_op::CANCEL_REPLY
      || reply_header.length != sizeof (adopt::cancel_reply_body))
    {
      return -1;
    }
  return reply.cancelled != 0 ? 0 : -1;
}

int
brd_status (unsigned int token, unsigned int session_id)
{
  manager *m = brd_Manager;
  if (m == NULL)
    {
      return FN_STATUS_NONE;
    }

  std::shared_ptr<channel> ch = brd_token_channel (*m, token, NULL, 0);
  if (ch == NULL)
    {
      return FN_STATUS_NONE;
    }
  adopt::session_ref_body body = { token, session_id, 0, 1, 0 };
  adopt::msg_header reply_header;
  adopt::status_reply_body status;
  if (channel_request (*ch, adopt::msg_op::STATUS, &body, sizeof (body), NULL, 0, -1,
		       &reply_header, &status, sizeof (status)) != 0
      || (adopt::msg_op) reply_header.op != adopt::msg_op::STATUS_REPLY
      || reply_header.length != sizeof (adopt::status_reply_body))
    {
      return FN_STATUS_NONE;
    }
  return status.fn_status;
}

/* ------------------------------------------------------------------ */
/* non-blocking control replies (receiver thread must never wait on   */
/* the server: dial 10 s / reply 5 s would stop accepting connections) */
/* ------------------------------------------------------------------ */

namespace
{
  /* legacy 4-byte reply of the receiver's CAS_SEND_ERROR_CODE */
  void
  brd_send_code (SOCKET fd, int value)
  {
    int write_val = htonl (value);
    (void) brd::send_all (fd, &write_val, sizeof (write_val));
  }

  /* broker.c send_error_to_driver: renewed error code for a V2 or
   * renewed-code-capable driver, CAS_CONV_ERROR_TO_OLD otherwise */
  void
  brd_send_cancel_frame (SOCKET fd, int error, const char *cas_req_header)
  {
    char driver_info[SRV_CON_CLIENT_INFO_SIZE];
    std::memset (driver_info, 0, sizeof (driver_info));
    driver_info[SRV_CON_MSG_IDX_PROTO_VERSION] = cas_req_header[2];
    driver_info[SRV_CON_MSG_IDX_FUNCTION_FLAG] = cas_req_header[3];
    int write_val;
    if (error == 0)
      {
	write_val = 0;
      }
    else if (CAS_MAKE_PROTO_VER (driver_info) == CAS_PROTO_MAKE_VER (PROTOCOL_V2)
	     || (driver_info[SRV_CON_MSG_IDX_FUNCTION_FLAG] & BROKER_RENEWED_ERROR_CODE))
      {
	write_val = htonl (error);
      }
    else
      {
	write_val = htonl (CAS_CONV_ERROR_TO_OLD (error));
      }
    (void) brd::send_all (fd, &write_val, sizeof (write_val));
  }

  /* run fn on a detached helper; on thread-creation failure reply inline
   * with the failure value so the driver is never left hanging */
  template <typename Fn>
  void
  brd_detach_or_inline (Fn fn, Fn fallback)
  {
    try
      {
	std::thread (fn).detach ();
      }
    catch (const std::system_error &)
      {
	fallback ();
      }
  }
}

void
brd_status_reply_async (SOCKET clt_sock_fd, unsigned int token, unsigned int session_id)
{
  brd_detach_or_inline<std::function<void ()>> (
	      [clt_sock_fd, token, session_id] ()
  {
    brd_send_code (clt_sock_fd, brd_status (token, session_id));
    close (clt_sock_fd);
  },
  [clt_sock_fd] ()
  {
    brd_send_code (clt_sock_fd, FN_STATUS_NONE);
    close (clt_sock_fd);
  });
}

void
brd_cancel_reply_async (SOCKET clt_sock_fd, unsigned int token, const unsigned char *clt_ip,
			unsigned short clt_port, bool has_session_id, unsigned int session_id, bool new_frame,
			const char *cas_req_header)
{
  unsigned char ip[4];
  std::memcpy (ip, clt_ip, sizeof (ip));
  char header[4];
  std::memcpy (header, cas_req_header, sizeof (header));
  auto reply = [clt_sock_fd, new_frame, header] (int ret_code)
  {
    if (new_frame)
      {
	brd_send_cancel_frame (clt_sock_fd, ret_code, header);
      }
    else
      {
	brd_send_code (clt_sock_fd, CAS_CONV_ERROR_TO_OLD (ret_code));
      }
    close (clt_sock_fd);
  };
  brd_detach_or_inline<std::function<void ()>> (
	      [reply, token, ip, clt_port, has_session_id, session_id] ()
  {
    reply (brd_cancel (token, ip, clt_port, has_session_id, session_id) == 0 ? 0 : CAS_ER_QUERY_CANCEL);
  },
  [reply] ()
  {
    reply (CAS_ER_QUERY_CANCEL);
  });
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* a unit test dials a database's server as a dispatch does: true when the channel is in the table */
bool
bridge_brd_dial (const char *db_name)
{
  return brd::brd_Manager != NULL && brd::channel_get_or_dial (*brd::brd_Manager, db_name) != NULL;
}

/* the channel of a database in the broker's table, and the broker types its server refuses as the broker has them */
bool
bridge_brd_channel (const char *db_name, std::uint32_t *refused_types)
{
  if (brd::brd_Manager == NULL)
    {
      return false;
    }
  std::lock_guard<std::mutex> guard (brd::brd_Manager->channels_mutex);
  auto it = brd::brd_Manager->channels.find (db_name);
  if (it == brd::brd_Manager->channels.end ())
    {
      return false;
    }
  *refused_types = it->second->refused_types.load ();
  return true;
}

/* the broker's slot count, the generation of the database's channel in its table (0: none) and its token table as
 * (token, admitting generation) pairs, each read under its own lock */
bool
bridge_brd_state (const char *db_name, int *slots, std::uint64_t *published_gen,
		  std::vector<std::pair<unsigned int, std::uint64_t>> *tokens)
{
  brd::manager *m = brd::brd_Manager;
  if (m == NULL)
    {
      return false;
    }
  *slots = m->slots_used.load ();
  *published_gen = 0;
  {
    std::lock_guard<std::mutex> guard (m->channels_mutex);
    auto it = m->channels.find (db_name);
    if (it != m->channels.end ())
      {
	*published_gen = it->second->generation;	/* a killed channel stays in the table until its reader ends */
      }
  }
  tokens->clear ();
  std::lock_guard<std::mutex> guard (m->tokens_mutex);
  for (const auto &pair : m->tokens)
    {
      tokens->emplace_back (pair.first, pair.second.channel_gen);
    }
  return true;
}

/* cubrid broker reset as the server of a database gets it: a RESET on its channel */
void
bridge_brd_reset_broker (void)
{
  brd::manager *m = brd::brd_Manager;
  if (m == NULL)
    {
      return;
    }
  std::vector<std::shared_ptr<brd::channel>> targets;
  {
    std::lock_guard<std::mutex> guard (m->channels_mutex);
    for (const auto &pair : m->channels)
      {
	targets.push_back (pair.second);
      }
  }
  for (const auto &ch : targets)
    {
      (void) brd::channel_send (*ch, adopt::msg_op::RESET, NULL, 0);
    }
}

/* the receiver's question before the ack: true when a server would take a session of this broker */
bool
bridge_brd_admits (void)
{
  return brd::brd_Manager != NULL && !brd::no_server_admits (*brd::brd_Manager);
}

/* the lane of the database takes its next job and hands it off; false when it has none (or no lane) */
bool
bridge_brd_lane_run_one (const char *db_name)
{
  brd::manager *m = brd::brd_Manager;
  brd::lane *ln = NULL;
  if (m != NULL)
    {
      std::lock_guard<std::mutex> guard (m->lanes_mutex);
      auto it = m->lanes.find (db_name);
      ln = it == m->lanes.end () ? NULL : it->second.get ();
    }
  return ln != NULL && lane_dispatch_one (ln, false);
}

/* the jobs the database's lane has, the one it holds included */
int
bridge_brd_lane_held (const char *db_name)
{
  brd::manager *m = brd::brd_Manager;
  if (m == NULL)
    {
      return 0;
    }
  std::lock_guard<std::mutex> guard (m->lanes_mutex);
  auto it = m->lanes.find (db_name);
  if (it == m->lanes.end ())
    {
      return 0;
    }
  std::lock_guard<std::mutex> lane_guard (it->second->mutex);
  return (int) it->second->jobs.size () + it->second->busy;
}

/* a driver's job as the peek thread leaves it for the dispatch: its db_info stored under the job's id */
bool
bridge_brd_queue_job (int job_id, const char *db_info)
{
  brd::manager *m = brd::brd_Manager;
  if (m == NULL)
    {
      return false;
    }
  std::unique_ptr<pending_job> pj (new pending_job ());
  std::memcpy (pj->db_info, db_info, adopt::DRIVER_DB_INFO_SIZE);
  std::lock_guard<std::mutex> guard (m->db_info_mutex);
  m->db_info_by_job[job_id] = std::move (pj);
  return true;
}

/* the broker process dies and starts again, in this process: the old manager stops as brd_final, its channels are shut
 * (each server reads the end of its channel), and a new manager starts empty and re-syncs at its first dispatch.
 * shortcut: the old manager is not freed and its threads end on it (a real restart takes them with the process) */
bool
bridge_brd_restart (void)
{
  brd::manager *old = brd::brd_Manager;
  if (old == NULL)
    {
      return false;
    }
  std::vector<std::shared_ptr<brd::channel>> channels;
  {
    std::lock_guard<std::mutex> guard (old->channels_mutex);
    for (const auto &pair : old->channels)
      {
	channels.push_back (pair.second);
      }
  }
  brd_final ();
  for (const auto &ch : channels)
    {
      brd::channel_kill (*ch);
    }
  brd::bridge_restarting = true;
  const int rc = brd_init (old->broker_name.c_str (), old->shm, old->shm_key, old->ssl_db.c_str (),
			   old->job_queue, old->job_queue_size, old->job_queue_mutex, old->job_queue_cond);
  brd::bridge_restarting = false;
  return rc == 0;
}

/* a request of broker_changer as the broker's control thread serves it (BRD_CONTROL_CONFIG, or BRD_CONTROL_SESSION_LOG
 * for the session of log number log_index): the sessions reached, -1 when a server did not answer */
int
bridge_brd_control (unsigned int op, int log_index, int sql_log_mode)
{
  BRD_CONTROL_SESSION_LOG_BODY body;
  std::memset (&body, 0, sizeof (body));
  body.log_index = log_index;
  body.sql_log_mode = sql_log_mode;
  return brd::brd_Manager != NULL ? brd::control_broadcast (*brd::brd_Manager, op, &body) : -1;
}

/* the broker's last seq, its sql_log_seq and the SQL_LOG change count its last snapshot saw, under config_mutex */
bool
bridge_brd_conf (std::uint64_t *seq, std::uint64_t *sql_log_seq, std::uint32_t *seen)
{
  brd::manager *m = brd::brd_Manager;
  if (m == NULL)
    {
      return false;
    }
  std::lock_guard<std::mutex> guard (m->config_mutex);
  *seq = m->config_seq;
  *sql_log_seq = m->sql_log_seq;
  *seen = (std::uint32_t) m->sql_log_seen;
  return true;
}

/* the databases the broker has a live channel to */
int
bridge_brd_channels (void)
{
  brd::manager *m = brd::brd_Manager;
  int live = 0;
  if (m != NULL)
    {
      std::lock_guard<std::mutex> guard (m->channels_mutex);
      for (const auto &pair : m->channels)
	{
	  live += pair.second->dead.load () ? 0 : 1;
	}
    }
  return live;
}

/* cubrid broker status of a DIRECT_HANDOFF broker as its control thread does it: false when a server did not answer */
bool
bridge_brd_status (std::vector<adopt::broker_status_row> *rows)
{
  return brd::brd_Manager != NULL && brd::control_status (*brd::brd_Manager, *rows);
}

/* the tokens the broker draws come from source (the path's), or at random again when it is NULL */
void
bridge_brd_token_source (unsigned int (*source) (void))
{
  brd::token_source = source;
}

/* the broker's token table and its slot count, each under its own lock */
bool
bridge_brd_table (std::vector<bridge_brd_entry> *entries, int *slots)
{
  brd::manager *m = brd::brd_Manager;
  if (m == NULL)
    {
      return false;
    }
  *slots = m->slots_used.load ();
  entries->clear ();
  std::lock_guard<std::mutex> guard (m->tokens_mutex);
  for (const auto &pair : m->tokens)
    {
      bridge_brd_entry e;
      std::memset (&e, 0, sizeof (e));
      e.token = pair.first;
      std::snprintf (e.db_name, sizeof (e.db_name), "%s", pair.second.db_name.c_str ());
      e.client_port = pair.second.clt_port;
      e.channel_gen = pair.second.channel_gen;
      entries->push_back (e);
    }
  return true;
}

/* the database's channel in the broker's table, when it is not dead, and its generation */
bool
bridge_brd_live (const char *db_name, std::uint64_t *generation)
{
  brd::manager *m = brd::brd_Manager;
  if (m == NULL)
    {
      return false;
    }
  std::lock_guard<std::mutex> guard (m->channels_mutex);
  auto it = m->channels.find (db_name);
  if (it == m->channels.end () || it->second->dead.load ())
    {
      return false;
    }
  *generation = it->second->generation;
  return true;
}

/* the broker ends a database's channel (channel_kill), as at a protocol violation */
void
bridge_brd_kill (const char *db_name)
{
  std::shared_ptr<brd::channel> ch;
  if (brd::brd_Manager != NULL)
    {
      std::lock_guard<std::mutex> guard (brd::brd_Manager->channels_mutex);
      auto it = brd::brd_Manager->channels.find (db_name);
      if (it != brd::brd_Manager->channels.end ())
	{
	  ch = it->second;
	}
    }
  if (ch != NULL)
    {
      brd::channel_kill (*ch);
    }
}

void
bridge_brd_accumulate_session_totals (T_SHM_APPL_SERVER *shm, const adopt::session_end_totals &totals)
{
  brd::brd_accumulate_session_totals (shm, totals);
}
#endif
