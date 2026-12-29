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
 * adoption.cpp - broker->server connection adoption endpoint (stage B1, #117)
 *
 * The server end of the handoff contract: a per-database UNIX listen socket,
 * one thread per broker control channel, a token registry of adopted
 * sessions, and one detached session thread per adopted driver connection
 * (driver_session.cpp).  All of this is connection-setup cold path; the data
 * path is the session thread's own fd.
 */

#if defined (SERVER_MODE)

#include "adoption.hpp"
#include "driver_session.hpp"

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/resource.h>
#include <openssl/rand.h>

#include "cas_dispatch.h"	// cas_server_speaker_boot_init
#include "cas_net_buf.h"	// NET_BUF_ALLOC_SIZE
#include "cas_protocol.h"	// broker_info byte values for DIRECT_CONNECT
#undef FREE
#include "authenticate.h"
#include "boot.h"		// BOOT_CSQL_CLIENT_TYPE
#include "connection_defs.h"
#include "connection_sr.h"	// css_increment_num_conn
#include "db_client_type.hpp"
#include "environment_variable.h"
#include "error_manager.h"
#include "log_impl.h"		// logtb_set_tran_index_interrupt
#include "network.h"		// get_net_request_name, the request ids csql's histogram counts
#include "perf_monitor.h"
#include "porting.h"
#include "server_support.h"	// css_ha_server_state
#include "system_parameter.h"
#include "tcp.h"			// css_peer_is_this_host
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "xserver_interface.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubconn
{
  namespace adoption
  {
    struct channel
    {
      std::uint64_t id;
      int fd;			/* -1 once invalidated; guarded by send_mutex */
      char broker_name[BROKER_NAME_MAX];
      std::mutex send_mutex;	/* replies and async SESSION_ENDs interleave; also guards fd close */
      std::thread thread;	/* joinable: stop()/the accept reaper joins it */
      std::atomic<bool> dead { false };
      std::atomic<bool> hello_done { false };	/* a broker's channel: it gets ADMISSIONs */
      bool remote = false;	/* a socket cub_master handed over: one frame, a DIRECT_CONNECT or a CANCEL */

      channel () : id (0), fd (-1)
      {
	broker_name[0] = '\0';
      }
    };

    /* what a cancel or stop() reaches of a session: pinned under its mutex,
     * so the session's cleanup (registry_begin_session_cleanup) waits until no
     * cancel still holds its transaction index before releasing it */
    /* busy: serving a request, or waiting for one inside a transaction; idle: registry_auto_ready;
     * yielded: taken from idle for a handoff the full server refused, or by a reset; the session ends its
     * connection; closing: the connection ended */
    enum class execution_state { busy, idle, yielded, closing };

    /* a server request of the client half: the client counted each one it sent (its request id names the stub) */
    struct histogram_row
    {
      std::uint64_t count = 0, nanoseconds = 0;
    };

    struct session_histogram
    {
      std::mutex mutex;
      std::atomic<bool> enabled { false };
      std::uint64_t generation = 0;
      bool needs_baseline = true;
      /* Allocated only on explicit DBA opt-in. All shared data except enabled
       * is protected by mutex; only the owning driver touches perfmon. */
      std::vector<histogram_row> rows;	/* by request id */
      UINT64 *base = NULL;
      UINT64 *snapshot = NULL;
      /* the client's own execution statistics, of the session's thread: its CPU at the start and when last seen */
      struct timeval usr_base = { 0, 0 };
      struct timeval sys_base = { 0, 0 };
      struct timeval usr_now = { 0, 0 };
      struct timeval sys_now = { 0, 0 };
      time_t elapsed_base = 0;
      ~session_histogram ()
      {
	free_and_init (base);
	free_and_init (snapshot);
      }
    };

    struct session_binding
    {
      std::mutex mutex;
      std::condition_variable drained;
      int users = 0;
      bool closing = false;
      bool executing = false;	/* true only while a request is executing; guarded by mutex */
      bool upload_open = false;	/* the last request left an upload open; guarded by mutex */
      int tran_index = NULL_TRAN_INDEX;
      std::uint16_t client_port = 0;	/* the driver's port, as the handoff carried it */
      unsigned int session_id = 0;	/* with tran_index: what a cancel or status probe must name */
      bool session_id_required = false;
      int client_fd = -1;
      int wake_fd = -1;		/* a broker's session: wakes its wait for a request */
      cubthread::entry *thread = NULL;	/* the session's thread, from its begin to its cleanup; guarded by mutex */
      std::atomic<execution_state> state { execution_state::busy };
      std::atomic<bool> reset_requested { false };	/* a broker reset, until the session yields */
      std::atomic<std::int32_t> fn_status { FN_STATUS_PROBE_BUSY };	/* ST probe status (lock-free store by owner) */
      /* set at the registration (registry_mutex): KEEP_CONNECTION AUTO; an ON session idles only for the HA idle
       * close and a broker reset, never for a seat */
      bool keep_auto = true;
      std::uint32_t type_bit = 0;	/* admission_type_bit of the session's broker */
      /* the broker types whose idle sessions this broker's sessions end now (ADR 0096); NULL: not a broker's */
      std::shared_ptr<std::atomic<std::uint32_t>> ha_close;

      /* what the channel threads share with the session's thread */
      std::mutex control_mutex;
      session_config config;	/* the broker's conf for the session, as last sent */
      session_log_own log_own = { 0, 0 };	/* the session's own SQL_LOG mode, as last sent */
      /* a writer of config sets it after the write; the session clears it before it reads config */
      std::atomic<bool> config_changed { false };
      session_stat_row stats {};	/* the session's row as its thread last published it */
      bool stats_published = false;
      std::shared_ptr<session_histogram> histogram;
    };

    class binding_pin
    {
      public:
	explicit binding_pin (const std::shared_ptr<session_binding> &binding)
	  : m_binding (binding), tran_index (NULL_TRAN_INDEX), client_fd (-1), wake_fd (-1), thread (NULL)
	{
	  if (m_binding != nullptr)
	    {
	      std::lock_guard<std::mutex> guard (m_binding->mutex);
	      if (!m_binding->closing)
		{
		  m_binding->users++;
		  tran_index = m_binding->tran_index;
		  client_fd = m_binding->client_fd;
		  wake_fd = m_binding->wake_fd;
		  thread = m_binding->thread;
		  m_active = true;
		}
	    }
	}

	~binding_pin ()
	{
	  if (m_active)
	    {
	      std::lock_guard<std::mutex> guard (m_binding->mutex);
	      if (--m_binding->users == 0)
		{
		  m_binding->drained.notify_all ();
		}
	    }
	}

	binding_pin (const binding_pin &) = delete;
	binding_pin &operator= (const binding_pin &) = delete;

      private:
	std::shared_ptr<session_binding> m_binding;
	bool m_active = false;

      public:
	int tran_index;
	int client_fd;
	int wake_fd;
	cubthread::entry *thread;	/* valid while pinned: the session's cleanup waits for the pin */
    };

    struct session_entry
    {
      std::uint32_t token;
      char broker_name[BROKER_NAME_MAX];
      std::shared_ptr<session_binding> binding;
      std::uint32_t client_ip;
      std::uint16_t client_port;
      bool direct = false;	/* DIRECT_CONNECT session: no broker slot, no SESSION_END */
    };

    struct session_start;

    /* The session threads.  A handoff takes an idle thread of the pool or makes one; a thread whose session ended
     * clears what the session left in it and goes back to the pool, unless more threads live than max_clients or the
     * server stops.  Each thread holds the pool, which outlives the manager: the stop frees the manager without waiting
     * for a thread that still finishes its session's last steps. */
    struct session_pool
    {
      std::mutex mutex;
      std::vector<std::shared_ptr<session_start>> idle;	/* each the start an idle thread waits on */
      int threads = 0;		/* made and not yet ended */
      bool stopping = false;	/* the server's stop: a thread whose session ends ends too */
    };

    struct manager
    {
      std::string db_name;
      std::string socket_path;
      int listen_fd = -1;
      std::thread accept_thread;
      std::atomic<bool> stopping { false };	/* read again under registry_mutex before a registration */

      std::mutex channels_mutex;
      std::unordered_map<std::uint64_t, std::shared_ptr<channel>> channels;
      std::uint64_t next_channel_id = 1;
      /* per broker name, its newest channel (accept order) that completed
       * HELLO: the one SESSION_ENDs go to.  A broker dials a channel only
       * after its previous one to this database died, so every token it
       * still holds for this server was admitted on this channel or is
       * dropped with an older one */
      std::unordered_map<std::string, std::uint64_t> latest_channel;
      /* held from the read of the HA state to the send of its ADMISSION, so the last one a channel gets is
       * of the last state */
      std::mutex admission_mutex;

      std::mutex registry_mutex;
      std::condition_variable registry_cv;	/* signaled when a session signs off */
      std::unordered_map<std::uint32_t, session_entry> registry;
      /* per broker name, the conf with the largest seq a handoff or a SESSION_CONFIG of that broker brought:
       * the conf of a session handed over with an older one (registry_mutex) */
      std::unordered_map<std::string, session_config> latest_config;
      /* per broker name, the types whose idle sessions end on an HA state change: the verdict the broker
       * acknowledged, or the verdict of now while it has no channel (registry_mutex; ADR 0096) */
      std::unordered_map<std::string, std::shared_ptr<std::atomic<std::uint32_t>>> ha_close;
      /* the same for the sessions without a broker whose clients the server waits for on its way to standby
       * (logtb_count_clients ()): not 0 while it is to-be-standby */
      std::shared_ptr<std::atomic<std::uint32_t>> ha_close_direct = std::make_shared<std::atomic<std::uint32_t>> (0);

      /* The seat hints.  A handoff that finds no seat reads the generation under seat_mutex; a seat given back
       * grows the generation under it, after css_Conn_rules counted the seat free, and sends it to every broker.
       * So a refusal either sees the seat or is followed by a hint of a later generation, also for the
       * connections a broker parked behind it without a try.  seat_mutex is taken before css_Conn_rule_lock. */
      std::mutex seat_mutex;
      std::uint32_t seat_generation = 0;
      /* a handoff was refused since the last hint: a session that goes idle then yields (registry_auto_ready); set
       * before the refusal looks for an idle session, so one side sees the other */
      std::atomic<bool> seats_wanted { false };
      std::condition_variable seat_cv;	/* seat_mutex: a seat given back, or the stop */

      std::shared_ptr<session_pool> pool = std::make_shared<session_pool> ();

      /* sign-off callbacks still touching this manager after their registry
       * erase; stop() must not free the manager under them (codex review F2) */
      std::atomic<int> active_finishers { 0 };
    };

    static manager *adoption_Manager = NULL;
    /* the broker's session of this thread (AUTO, or ON for the HA idle close) */
    static thread_local std::shared_ptr<session_binding> current_binding;
    /* the session of this thread, AUTO or not */
    static thread_local std::shared_ptr<session_binding> current_session;
    static thread_local std::uint32_t current_session_token = 0;
    static thread_local std::shared_ptr<session_histogram> current_histogram;
    static thread_local bool histogram_owns_watch = false;
    /* the requests of the client half this thread is in, outermost first: a callback's request nests in another */
    constexpr int HISTOGRAM_STUB_NEST = 8;
    static thread_local int histogram_stub_depth = 0;
    static thread_local int histogram_stub_request[HISTOGRAM_STUB_NEST];	/* -1: not counted */
    static thread_local std::uint64_t histogram_stub_generation[HISTOGRAM_STUB_NEST];
    static thread_local std::chrono::steady_clock::time_point histogram_stub_started[HISTOGRAM_STUB_NEST];

    /* ------------------------------------------------------------------ */
    /* wire helpers                                                       */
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
	      return ER_FAILED;
	    }
	  p += n;
	  len -= (std::size_t) n;
	}
      return NO_ERROR;
    }

    /* one framed control message; the caller holds ch.send_mutex */
    static int
    send_message_locked (channel &ch, msg_op op, const void *body, std::size_t body_len)
    {
      msg_header header;
      header.magic = PROTO_MAGIC;
      header.op = (std::uint32_t) op;
      header.length = (std::uint32_t) body_len;

      if (ch.fd < 0)
	{
	  return ER_FAILED;	/* invalidated under this mutex; never write a reused fd */
	}
      if (send_all (ch.fd, &header, sizeof (header)) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      if (body_len > 0 && send_all (ch.fd, body, body_len) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      return NO_ERROR;
    }

    /* one framed control message under the channel's send mutex */
    static int
    send_message (channel &ch, msg_op op, const void *body, std::size_t body_len)
    {
      std::lock_guard<std::mutex> guard (ch.send_mutex);
      return send_message_locked (ch, op, body, body_len);
    }

    static void ha_close_set (manager &m, const std::string &broker_name, std::uint32_t refused_types);
    static void ha_close_idle (manager &m, const std::shared_ptr<std::atomic<std::uint32_t>> &verdict,
			       std::uint32_t refused_types);
    static bool broker_has_live_channel (manager &m, const std::string &broker_name);

    /* the broker types this server refuses now (admission_type_bit) */
    static std::uint32_t
    admission_refused_types (void)
    {
      const int ha_state = (int) css_ha_server_state ();
      const bool is_replica = HA_GET_MODE () == HA_MODE_REPLICA;
      const bool repl_delayed = css_is_ha_repl_delayed ();
      std::uint32_t refused_types = 0;

      for (int access_mode = 0; access_mode < 3; access_mode++)
	{
	  for (int replica_only = 0; replica_only < 2; replica_only++)
	    {
	      if (admission_check (synthesize_client_type (access_mode, replica_only), ha_state, is_replica,
				   repl_delayed) != NULL)
		{
		  refused_types |= admission_type_bit (access_mode, replica_only);
		}
	    }
	}
      return refused_types;
    }

    void
    admission_changed (void)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return;
	}
      m->active_finishers.fetch_add (1);	/* stop() does not free the manager under this */
      if (m->stopping.load ())
	{
	  m->active_finishers.fetch_sub (1);
	  return;
	}

      {
	std::lock_guard<std::mutex> guard (m->admission_mutex);
	std::vector<std::shared_ptr<channel>> brokers;
	{
	  std::lock_guard<std::mutex> channels_guard (m->channels_mutex);
	  for (const auto &pair : m->channels)
	    {
	      if (pair.second->hello_done.load ())
		{
		  brokers.push_back (pair.second);
		}
	    }
	}
	admission_body body;
	body.refused_types = admission_refused_types ();
	for (const auto &ch : brokers)
	  {
	    (void) send_message (*ch, msg_op::ADMISSION, &body, sizeof (body));
	  }
	/* a broker with sessions and no channel sends no ack, and no driver comes back through it before its next
	 * HELLO, whose ADMISSION is read after this: its idle sessions end on this verdict now (ADR 0096) */
	std::vector<std::string> names;
	{
	  std::lock_guard<std::mutex> registry_guard (m->registry_mutex);
	  ha_close_idle (*m, m->ha_close_direct, css_ha_server_state () == HA_SERVER_STATE_TO_BE_STANDBY ? 1 : 0);
	  for (const auto &pair : m->ha_close)
	    {
	      names.push_back (pair.first);
	    }
	}
	for (const std::string &name : names)
	  {
	    if (!broker_has_live_channel (*m, name))
	      {
		ha_close_set (*m, name, body.refused_types);
	      }
	  }
      }
      m->active_finishers.fetch_sub (1);
    }

    /* receive len bytes; SCM_RIGHTS fds may ride on any segment (the broker
     * sends header+body+fd in one sendmsg, but the stream may fragment) */
    static int
    recv_with_fd (int fd, void *buf, std::size_t len, int *received_fd)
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
	  if (n == 0)
	    {
	      return ER_FAILED;	/* peer closed */
	    }
	  if (n < 0)
	    {
	      if (errno == EINTR)
		{
		  continue;
		}
	      return ER_FAILED;
	    }

	  for (struct cmsghdr *cmsg = CMSG_FIRSTHDR (&msg); cmsg != NULL; cmsg = CMSG_NXTHDR (&msg, cmsg))
	    {
	      if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS
		  && cmsg->cmsg_len >= CMSG_LEN (sizeof (int)))
		{
		  int new_fd;
		  std::memcpy (&new_fd, CMSG_DATA (cmsg), sizeof (int));
		  if (received_fd != NULL && *received_fd < 0)
		    {
		      *received_fd = new_fd;
		    }
		  else
		    {
		      close (new_fd);	/* unexpected extra fd: don't leak it */
		    }
		}
	    }

	  p += n;
	  len -= (std::size_t) n;
	}
      return NO_ERROR;
    }

    /* ------------------------------------------------------------------ */
    /* registry                                                           */
    /* ------------------------------------------------------------------ */

    void
    registry_set_tran_index (std::uint32_t token, int tran_index, unsigned int session_id, bool session_id_required)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return;
	}
      std::lock_guard<std::mutex> guard (m->registry_mutex);
      auto it = m->registry.find (token);
      if (it != m->registry.end ())
	{
	  std::lock_guard<std::mutex> binding_guard (it->second.binding->mutex);
	  it->second.binding->tran_index = tran_index;
	  it->second.binding->session_id = session_id;
	  it->second.binding->session_id_required = session_id_required;
	}
    }

    /* broker.c's check of a query cancel and of a status probe: a session id the request carries must be the
     * session's, and a session whose driver always sends one is not reached without it (the token alone is a
     * number any client of the same address can try) */
    static bool
    binding_names_locked (const session_binding &binding, const session_ref_body &ref)
    {
      if (ref.client_port != 0 && ref.client_port != binding.client_port)
	{
	  return false;
	}
      if (ref.has_session_id)
	{
	  return ref.session_id == binding.session_id;
	}
      return !binding.session_id_required;
    }

    static bool
    binding_is_named_by (const std::shared_ptr<session_binding> &binding, const session_ref_body &ref)
    {
      std::lock_guard<std::mutex> guard (binding->mutex);
      return binding_names_locked (*binding, ref);
    }

    void
    registry_set_fn_status (std::uint32_t token, int fn_status)
    {
      if (current_session != nullptr && current_session_token == token)
	{
	  current_session->fn_status.store (fn_status, std::memory_order_release);
	  return;
	}
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return;
	}
      std::lock_guard<std::mutex> guard (m->registry_mutex);
      auto it = m->registry.find (token);
      if (it != m->registry.end ())
	{
	  it->second.binding->fn_status.store (fn_status, std::memory_order_release);
	}
    }

    /* the session is about to release its transaction: no new cancel or
     * stop() reaches it, and one that already pinned it finishes first */
    void
    registry_begin_session_cleanup (std::uint32_t token)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return;
	}
      std::shared_ptr<session_binding> binding;
      {
	std::lock_guard<std::mutex> guard (m->registry_mutex);
	auto it = m->registry.find (token);
	if (it != m->registry.end ())
	  {
	    binding = it->second.binding;
	  }
      }
      if (binding != nullptr)
	{
	  {
	    std::lock_guard<std::mutex> guard (binding->mutex);
	    binding->closing = true;
	  }
	  std::unique_lock<std::mutex> guard (binding->mutex);
	  binding->drained.wait (guard, [&binding] { return binding->users == 0; });
	  binding->tran_index = NULL_TRAN_INDEX;
	  binding->client_fd = -1;
	  binding->wake_fd = -1;
	  binding->thread = NULL;
	}
    }

    bool
    registry_session_begin (std::uint32_t token, cubthread::entry *thread_p)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return false;
	}
      std::lock_guard<std::mutex> guard (m->registry_mutex);
      auto it = m->registry.find (token);
      if (it == m->registry.end ())
	{
	  return false;
	}
      current_session = it->second.binding;
      current_session_token = token;
      {
	std::lock_guard<std::mutex> binding_guard (it->second.binding->mutex);
	it->second.binding->thread = thread_p;
      }
      it->second.binding->histogram = std::make_shared<session_histogram> ();
      current_histogram = it->second.binding->histogram;
      histogram_owns_watch = false;
      return true;
    }

    void
    registry_request_begin (void)
    {
      std::uint32_t token = 0;
      if (current_session != nullptr)
	{
	  std::lock_guard<std::mutex> guard (current_session->mutex);
	  current_session->executing = true;
	  token = current_session_token;
	}
      if (token != 0)
	{
	  registry_set_fn_status (token, FN_STATUS_PROBE_BUSY);
	}
    }

    void
    registry_request_end (int tran_index, bool upload_open)
    {
      if (current_session != nullptr)
	{
	  std::lock_guard<std::mutex> guard (current_session->mutex);
	  if (current_session->executing)
	    {
	      current_session->executing = false;
	      current_session->upload_open = upload_open;
	      /* an open upload is a statement still running: its next request takes the interrupt. Only the session's
	       * own cancel is cleared: another transaction's KILL QUERY stays for the session's next request */
	      if (!upload_open && tran_index != NULL_TRAN_INDEX)
		{
		  /* this thread ran the request: a NULL entry would scan every thread entry of the server */
		  logtb_clear_tran_index_cancel (thread_get_thread_entry_info (), tran_index);
		}
	    }
	}
    }

    /* Called by the owning session only, with its histogram locked. */
    static void
    histogram_snapshot (session_histogram &hist)
    {
      struct rusage usage;

      if (!perfmon_server_is_stats_on (NULL))
	{
	  perfmon_start_watch (NULL);
	  histogram_owns_watch = true;
	  hist.needs_baseline = true;
	}
      xperfmon_server_copy_stats (NULL, hist.snapshot, true);
      /* the CPU of the session's thread: the client process's own (RUSAGE_SELF) went to the client half */
      if (getrusage (RUSAGE_THREAD, &usage) == 0)
	{
	  hist.usr_now = usage.ru_utime;
	  hist.sys_now = usage.ru_stime;
	}
      if (hist.needs_baseline)
	{
	  perfmon_copy_values (hist.base, hist.snapshot);
	  hist.usr_base = hist.usr_now;
	  hist.sys_base = hist.sys_now;
	  hist.elapsed_base = time (NULL);
	  hist.needs_baseline = false;
	}
    }

    void
    registry_histogram_request_begin (void)
    {
      if (current_histogram == nullptr)
	{
	  return;
	}
      session_histogram &hist = *current_histogram;
      if (!hist.enabled.load (std::memory_order_acquire))
	{
	  if (histogram_owns_watch)
	    {
	      perfmon_stop_watch (NULL);
	      histogram_owns_watch = false;
	    }
	  return;
	}
      std::lock_guard<std::mutex> guard (hist.mutex);
      if (hist.enabled.load (std::memory_order_relaxed))
	{
	  histogram_snapshot (hist);
	}
    }

    void
    registry_histogram_request_end (void)
    {
      if (current_histogram != nullptr && current_histogram->enabled.load (std::memory_order_acquire))
	{
	  session_histogram &hist = *current_histogram;
	  std::lock_guard<std::mutex> guard (hist.mutex);
	  if (hist.enabled.load (std::memory_order_relaxed))
	    {
	      histogram_snapshot (hist);
	    }
	}
    }

    void
    registry_histogram_stub_begin (int request)
    {
      const int depth = histogram_stub_depth++;

      if (depth >= HISTOGRAM_STUB_NEST)
	{
	  return;
	}
      histogram_stub_request[depth] = -1;
      if (request <= NET_SERVER_REQUEST_START || request >= NET_SERVER_REQUEST_END || current_histogram == nullptr
	  || !current_histogram->enabled.load (std::memory_order_relaxed))
	{
	  return;
	}
      histogram_stub_request[depth] = request;
      histogram_stub_generation[depth] = current_histogram->generation;
      histogram_stub_started[depth] = std::chrono::steady_clock::now ();
    }

    void
    registry_histogram_stub_end (void)
    {
      const int depth = --histogram_stub_depth;

      assert (depth >= 0);
      if (depth >= HISTOGRAM_STUB_NEST || histogram_stub_request[depth] < 0 || current_histogram == nullptr)
	{
	  return;
	}
      const std::uint64_t nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>
					(std::chrono::steady_clock::now () - histogram_stub_started[depth]).count ();
      session_histogram &hist = *current_histogram;
      std::lock_guard<std::mutex> guard (hist.mutex);
      if (hist.enabled.load (std::memory_order_relaxed) && hist.generation == histogram_stub_generation[depth])
	{
	  histogram_row &row = hist.rows[histogram_stub_request[depth]];
	  row.count++;
	  row.nanoseconds += nanoseconds;
	}
    }

    /* a request the CS client sent for its histogram itself (to start the server's statistics, to copy them): the
     * owning session's snapshot does it here, and it is counted as the client counted the request */
    static void
    histogram_snapshot_counted (session_histogram &hist, int request)
    {
      const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now ();

      histogram_snapshot (hist);
      histogram_row &row = hist.rows[request];
      row.count++;
      row.nanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>
			 (std::chrono::steady_clock::now () - started).count ();
    }

    /* the dump of csql's histogram: network_histogram's print_histogram () and perfmon_print_stats () of the client */
    static void
    histogram_print (const session_histogram &hist, const UINT64 *diff, FILE *out)
    {
      int total_requests = 0;
      float total_server_time = 0;

      fprintf (out, "\nHistogram of client requests:\n");
      fprintf (out, "%-31s %6s  %10s %10s , %10s \n", "Name", "Rcount", "Sent size", "Recv size", "Server time");
      for (std::size_t i = 0; i < hist.rows.size (); i++)
	{
	  const histogram_row &row = hist.rows[i];
	  if (row.count > 0)
	    {
	      /* no packet carries a request of the client half: its sizes are 0 */
	      const float server_time = (float) row.nanoseconds / 1000000000 / (float) row.count;
	      fprintf (out, "%-29s %6d X %10d+%10d b, %10.6f s\n", get_net_request_name ((int) i), (int) row.count, 0,
		       0, server_time);
	      total_requests += (int) row.count;
	      total_server_time += server_time * row.count;
	    }
	}
      if (total_requests > 0)
	{
	  fprintf (out, "-------------------------------------------------------------" "--------------\n");
	  fprintf (out, "Totals:                       %6d X %10d+%10d b  " "%10.6f s\n", total_requests, 0, 0,
		   total_server_time);
	  fprintf (out, "\n Average server response time = %6.6f secs \n"
		   " Average time between client requests = %6.6f secs \n", total_server_time / total_requests, 0.0);
	}
      else
	{
	  fprintf (out, " No server requests made\n");
	}

      fprintf (out, "\n *** CLIENT EXECUTION STATISTICS ***\n");
      fprintf (out, "System CPU (sec)              = %10d\n", (int) (hist.sys_now.tv_sec - hist.sys_base.tv_sec));
      fprintf (out, "User CPU (sec)                = %10d\n", (int) (hist.usr_now.tv_sec - hist.usr_base.tv_sec));
      fprintf (out, "Elapsed (sec)                 = %10d\n", (int) (time (NULL) - hist.elapsed_base));
      perfmon_server_dump_stats (diff, out, NULL);
    }

    int
    registry_histogram_command (histogram_command command, const char *argument, FILE *out)
    {
      if (!prm_get_bool_value (PRM_ID_ENABLE_HISTO))
	{
	  fprintf (out, command == histogram_command::control
		   ? "Histogram is possible when the csql started with `communication_histogram=yes'\n"
		   : "Histogram on execution statistics is only allowed for the csql started with "
		   "`communication_histogram=yes'\n");
	  return NO_ERROR;
	}
      if (!au_is_dba_group_member (Au_user))
	{
	  /* as the csql process answered: only turning it on is refused, and it is off for every other command */
	  if (command != histogram_command::control)
	    {
	      fprintf (out, ".hist IS currently OFF\n");
	    }
	  else if (!strcasecmp (argument, "on"))
	    {
	      fprintf (out, "Histogram is allowed only for DBA\n");
	    }
	  else if (strcasecmp (argument, "off") != 0)
	    {
	      fprintf (out, ".hist IS OFF\n");
	    }
	  return NO_ERROR;
	}
      int toggle = -1;
      const char *rest = argument;
      if (command == histogram_command::control)
	{
	  if (!strncasecmp (rest, "on", 2) && (rest[2] == '\0' || isspace ((unsigned char) rest[2])))
	    {
	      toggle = 1;
	      rest += 2;
	    }
	  else if (!strncasecmp (rest, "off", 3) && (rest[3] == '\0' || isspace ((unsigned char) rest[3])))
	    {
	      toggle = 0;
	      rest += 3;
	    }
	}
      while (isspace ((unsigned char) *rest))
	{
	  rest++;
	}
      unsigned long target = 0;
      if (!strncasecmp (rest, "session", 7) && isspace ((unsigned char) rest[7]))
	{
	  rest += 7;
	  while (isspace ((unsigned char) *rest))
	    {
	      rest++;
	    }
	  char *end;
	  errno = 0;
	  target = strtoul (rest, &end, 10);
	  if (!isdigit ((unsigned char) *rest) || errno != 0 || target == 0 || target > UINT_MAX || *end != '\0')
	    {
	      fprintf (out, "Invalid histogram session id\n");
	      return ER_FAILED;
	    }
	}
      else if (*rest != '\0' && (command == histogram_command::control || !isdigit ((unsigned char) *rest)))
	{
	  fprintf (out, "Usage: .hist [on|off] [session ID]; .dump_hist/.clear_hist/.x_hist [session ID]\n");
	  return ER_FAILED;
	}

      std::shared_ptr<session_histogram> selected;
      manager *m = adoption_Manager;
      if (m != NULL)
	{
	  std::lock_guard<std::mutex> guard (m->registry_mutex);
	  for (const auto &item : m->registry)
	    {
	      if (target == 0)
		{
		  if (item.first == current_session_token)
		    {
		      selected = item.second.binding->histogram;
		      break;
		    }
		}
	      else
		{
		  std::lock_guard<std::mutex> binding_guard (item.second.binding->mutex);
		  if (!item.second.binding->closing && item.second.binding->session_id == target)
		    {
		      selected = item.second.binding->histogram;
		      break;
		    }
		}
	    }
	}
      if (selected == nullptr)
	{
	  fprintf (out, "Histogram target session is not connected\n");
	  return ER_FAILED;
	}
      session_histogram &hist = *selected;
      std::lock_guard<std::mutex> guard (hist.mutex);
      if (command == histogram_command::control)
	{
	  if (toggle == 1 && !hist.enabled.load (std::memory_order_relaxed))
	    {
	      if (hist.base == NULL)
		{
		  hist.base = perfmon_allocate_values ();
		}
	      if (hist.snapshot == NULL)
		{
		  hist.snapshot = perfmon_allocate_values ();
		}
	      if (hist.base == NULL || hist.snapshot == NULL)
		{
		  return ER_OUT_OF_VIRTUAL_MEMORY;
		}
	      hist.rows.assign (NET_SERVER_REQUEST_END, {});
	      memset (hist.base, 0, perfmon_get_number_of_statistic_values () * sizeof (UINT64));
	      memset (hist.snapshot, 0, perfmon_get_number_of_statistic_values () * sizeof (UINT64));
	      hist.needs_baseline = true;
	      hist.generation++;
	      hist.enabled.store (true, std::memory_order_release);
	      if (selected == current_histogram)
		{
		  /* perfmon_start_stats (): the server starts the statistics, and the client copies them for its base */
		  histogram_snapshot_counted (hist, NET_SERVER_MNT_SERVER_START_STATS);
		  histogram_snapshot_counted (hist, NET_SERVER_MNT_SERVER_COPY_STATS);
		}
	    }
	  else if (toggle == 0)
	    {
	      hist.enabled.store (false, std::memory_order_release);
	      hist.generation++;
	      if (selected == current_histogram && histogram_owns_watch)
		{
		  perfmon_stop_watch (NULL);
		  histogram_owns_watch = false;
		}
	    }
	  else if (toggle == -1)
	    {
	      fprintf (out, ".hist IS %s\n", hist.enabled.load () ? "ON" : "OFF");
	    }
	  return NO_ERROR;
	}
      if (!hist.enabled.load (std::memory_order_relaxed))
	{
	  fprintf (out, ".hist IS currently OFF\n");
	  return NO_ERROR;
	}
      if (selected == current_histogram)
	{
	  histogram_snapshot (hist);
	}
      if (command == histogram_command::dump || command == histogram_command::dump_clear)
	{
	  UINT64 *diff = perfmon_allocate_values ();
	  if (diff == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  int error = perfmon_calc_diff_stats (diff, hist.snapshot, hist.base, true);
	  if (error != NO_ERROR)
	    {
	      free_and_init (diff);
	      return error;
	    }
	  histogram_print (hist, diff, out);
	  free_and_init (diff);
	  if (selected == current_histogram)
	    {
	      /* the client copied the server's statistics after it printed its requests */
	      histogram_snapshot_counted (hist, NET_SERVER_MNT_SERVER_COPY_STATS);
	    }
	}
      if (command == histogram_command::clear || command == histogram_command::dump_clear)
	{
	  /* as perfmon_reset_stats (): the times start again too */
	  hist.rows.assign (NET_SERVER_REQUEST_END, {});
	  perfmon_copy_values (hist.base, hist.snapshot);
	  hist.usr_base = hist.usr_now;
	  hist.sys_base = hist.sys_now;
	  hist.elapsed_base = time (NULL);
	  hist.generation++;
	}
      return NO_ERROR;
    }

    bool
    registry_take_config (session_config &config, session_log_own &own)
    {
      /* the flag is cleared before config is read: a change written after this read sets it again */
      if (current_session == nullptr || !current_session->config_changed.exchange (false))
	{
	  return false;
	}
      std::lock_guard<std::mutex> guard (current_session->control_mutex);
      config = current_session->config;
      own = current_session->log_own;
      return true;
    }

    void
    registry_publish_stats (const session_stat_row &row, bool in_tran)
    {
      if (current_session != nullptr)
	{
	  std::lock_guard<std::mutex> guard (current_session->control_mutex);
	  session_stat_row &stats = current_session->stats;
	  /* the start of the last transaction stays after its end, as a CAS kept it for 'cubrid broker status' */
	  std::int64_t tran_start = stats.tran_start;

	  if (tran_start == 0)
	    {
	      tran_start = (std::int64_t) time (NULL);	/* the connection starts in a transaction */
	    }
	  const std::int64_t last_access = stats.request_start;

	  stats = row;
	  stats.status = in_tran ? SESSION_CLIENT_WAIT : SESSION_CLOSE_WAIT;
	  stats.request_start = last_access;
	  stats.tran_start = tran_start;
	  current_session->stats_published = true;
	}
    }

    void
    registry_publish_request (const char *name)
    {
      if (current_session != nullptr)
	{
	  const std::int64_t now = (std::int64_t) time (NULL);
	  std::lock_guard<std::mutex> guard (current_session->control_mutex);
	  session_stat_row &stats = current_session->stats;

	  if (stats.status == SESSION_CLOSE_WAIT)
	    {
	      stats.tran_start = now;	/* the request starts a transaction */
	    }
	  stats.status = SESSION_BUSY;
	  stats.request_start = now;
	  snprintf (stats.sql, sizeof (stats.sql), "%s", name);
	}
    }

    void
    registry_publish_sql (const char *msg)
    {
      if (current_session != nullptr)
	{
	  std::lock_guard<std::mutex> guard (current_session->control_mutex);
	  snprintf (current_session->stats.sql, sizeof (current_session->stats.sql), "%s", msg);
	}
    }

    std::size_t
    registry_stats_snapshot (session_stat_row *rows, std::size_t max_rows)
    {
      manager *m = adoption_Manager;
      std::size_t count = 0;

      if (m == NULL)
	{
	  return 0;
	}
      std::lock_guard<std::mutex> guard (m->registry_mutex);
      for (const auto &pair : m->registry)
	{
	  if (count >= max_rows)
	    {
	      break;
	    }
	  session_binding &binding = *pair.second.binding;
	  {
	    std::lock_guard<std::mutex> control_guard (binding.control_mutex);
	    if (binding.stats_published)
	      {
		rows[count++] = binding.stats;
	      }
	  }
	}
      return count;
    }

    bool
    registry_shutdown_session (int tran_index)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return false;
	}
      std::lock_guard<std::mutex> guard (m->registry_mutex);
      for (const auto &pair : m->registry)
	{
	  /* the pin holds the session's cleanup back: the descriptor is still the session's connection */
	  binding_pin pin (pair.second.binding);
	  if (pin.tran_index == tran_index && pin.client_fd >= 0)
	    {
	      /* the read side only: a statement the kill interrupted still sends its error to the driver */
	      shutdown (pin.client_fd, SHUT_RD);
	      return true;
	    }
	}
      return false;
    }

    static void
    wake_session (const std::shared_ptr<session_binding> &binding)
    {
      binding_pin pin (binding);
      if (pin.wake_fd >= 0)
	{
	  const std::uint64_t one = 1;
	  (void) write (pin.wake_fd, &one, sizeof (one));	/* an eventfd write does not block */
	}
    }

    /* a channel of the broker that completed HELLO and still runs */
    static bool
    broker_has_live_channel (manager &m, const std::string &broker_name)
    {
      std::lock_guard<std::mutex> guard (m.channels_mutex);
      for (const auto &pair : m.channels)
	{
	  const channel &ch = *pair.second;
	  if (ch.hello_done.load () && !ch.dead.load () && broker_name == ch.broker_name)
	    {
	      return true;
	    }
	}
      return false;
    }

    /* The HA idle close (ADR 0096): the verdict stored, then the idle sessions of a refused type that go by it yield
     * and are woken; the caller holds registry_mutex.  A session that goes idle later reads the verdict after its idle
     * store (registry_auto_ready), so one side sees the other.  The yield is the CAS from idle: a busy session is
     * never taken. */
    static void
    ha_close_idle (manager &m, const std::shared_ptr<std::atomic<std::uint32_t>> &verdict, std::uint32_t refused_types)
    {
      verdict->store (refused_types);
      for (const auto &pair : m.registry)
	{
	  const std::shared_ptr<session_binding> &binding = pair.second.binding;
	  if (refused_types == 0 || binding->ha_close != verdict || (refused_types & binding->type_bit) == 0)
	    {
	      continue;
	    }
	  execution_state expected = execution_state::idle;
	  if (binding->state.compare_exchange_strong (expected, execution_state::yielded))
	    {
	      wake_session (binding);	/* registry -> binding is the lock order of registry_set_tran_index */
	    }
	}
    }

    /* the verdict of a broker */
    static void
    ha_close_set (manager &m, const std::string &broker_name, std::uint32_t refused_types)
    {
      try
	{
	  std::lock_guard<std::mutex> guard (m.registry_mutex);
	  std::shared_ptr<std::atomic<std::uint32_t>> &verdict = m.ha_close[broker_name];
	  if (verdict == nullptr)
	    {
	      verdict = std::make_shared<std::atomic<std::uint32_t>> (0);
	    }
	  ha_close_idle (m, verdict, refused_types);
	}
      catch (const std::bad_alloc &)
	{
	  /* no verdict for a new broker name: its sessions end at their transaction boundary, as before */
	}
    }

    /* An idle AUTO session of this server, whatever its broker, yields for a handoff the full server refused: its
     * connection ends and its SESSION_END gives the seat back.  False when no session was idle. */
    static bool
    yield_idle_session (manager &m)
    {
      std::shared_ptr<session_binding> binding;
      {
	std::lock_guard<std::mutex> guard (m.registry_mutex);
	for (const auto &pair : m.registry)
	  {
	    if (!pair.second.binding->keep_auto)
	      {
		continue;	/* an ON session idles only for the HA idle close */
	      }
	    execution_state expected = execution_state::idle;
	    if (pair.second.binding->state.compare_exchange_strong (expected, execution_state::yielded))
	      {
		binding = pair.second.binding;
		break;
	      }
	  }
      }
      if (binding == nullptr)
	{
	  return false;
	}
      wake_session (binding);
      return true;
    }

    bool
    registry_auto_enable (std::uint32_t token, int wake_fd)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return false;
	}
      try
	{
	  std::lock_guard<std::mutex> guard (m->registry_mutex);
	  auto it = m->registry.find (token);
	  if (it == m->registry.end ())
	    {
	      return false;
	    }
	  current_binding = it->second.binding;
	  std::lock_guard<std::mutex> binding_guard (current_binding->mutex);
	  current_binding->wake_fd = wake_fd;
	  return true;
	}
      catch (const std::bad_alloc &)
	{
	  return false;
	}
    }

    void
    registry_auto_ready (void)
    {
      if (current_binding == nullptr)
	{
	  return;
	}
      /* idle is published before the reset request and the seat mark are read, and both requesters publish theirs
       * before they look for an idle session: one side always sees the other */
      current_binding->state.store (execution_state::idle);
      if (current_binding->reset_requested.load ())
	{
	  execution_state expected = execution_state::idle;
	  (void) current_binding->state.compare_exchange_strong (expected, execution_state::yielded);
	  wake_session (current_binding);
	  return;
	}
      if (current_binding->ha_close != nullptr && (current_binding->ha_close->load () & current_binding->type_bit) != 0)
	{
	  /* the HA idle close (ADR 0096): read after the idle store, as ha_close_set walks after its verdict store */
	  execution_state expected = execution_state::idle;
	  (void) current_binding->state.compare_exchange_strong (expected, execution_state::yielded);
	  wake_session (current_binding);
	  return;
	}
      if (!current_binding->keep_auto)
	{
	  return;		/* an ON session yields no seat */
	}
      manager *m = adoption_Manager;
      if (m != NULL && m->seats_wanted.exchange (false))
	{
	  /* a handoff waits for a seat: this session gives its own, one session per refusal */
	  /* only a refused handoff's scan or a reset yields it meanwhile, and that yield gives the seat too */
	  execution_state expected = execution_state::idle;
	  if (current_binding->state.compare_exchange_strong (expected, execution_state::yielded))
	    {
	      wake_session (current_binding);
	    }
	  return;
	}
    }

    bool
    registry_auto_begin_request (void)
    {
      if (current_binding == nullptr)
	{
	  return true;
	}
      execution_state expected = execution_state::idle;
      /* busy already: the session waited inside a transaction and was never a candidate */
      const bool taken = current_binding->state.compare_exchange_strong (expected, execution_state::busy)
			 || expected == execution_state::busy;
      return taken;
    }

    bool
    registry_auto_is_yielded (void)
    {
      return current_binding != nullptr && current_binding->state.load () == execution_state::yielded;
    }

    bool
    registry_auto_is_reset (void)
    {
      return current_binding != nullptr && current_binding->reset_requested.load ();
    }

    bool
    registry_auto_is_ha_close (void)
    {
      return current_binding != nullptr && current_binding->state.load () == execution_state::yielded
	     && current_binding->ha_close != nullptr
	     && (current_binding->ha_close->load () & current_binding->type_bit) != 0;
    }

    void
    registry_auto_reclaim (void)
    {
      if (current_binding != nullptr)
	{
	  /* the session's own thread at a request boundary: no scan or reset needs to wake it */
	  current_binding->state.store (execution_state::yielded);
	}
    }

    bool
    registry_auto_finish (void)
    {
      if (current_binding == nullptr)
	{
	  return false;
	}
      /* from here no refused handoff or reset takes this session */
      const bool yielded = current_binding->state.exchange (execution_state::closing) == execution_state::yielded;
      /* a yield keeps the session whatever the KEEP mode: only the server or the broker yields it, at a safe point */
      const bool keep = yielded;
      current_binding.reset ();
      return keep;
    }

    void
    registry_session_finished (std::uint32_t token)
    {
      if (token == current_session_token)
	{
	  current_histogram.reset ();
	  histogram_owns_watch = false;
	  current_session_token = 0;
	}
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return;
	}
      m->active_finishers.fetch_add (1);
      current_session.reset ();

      char owner_broker[BROKER_NAME_MAX];
      session_end_totals totals = {};
      bool found = false;
      bool direct = false;
      {
	std::lock_guard<std::mutex> guard (m->registry_mutex);
	auto it = m->registry.find (token);
	if (it != m->registry.end ())
	  {
	    std::memcpy (owner_broker, it->second.broker_name, sizeof (owner_broker));
	    direct = it->second.direct;
	    if (!direct && it->second.binding != NULL)
	      {
		session_binding &binding = *it->second.binding;
		std::lock_guard<std::mutex> control_guard (binding.control_mutex);
		if (binding.stats_published)
		  {
		    totals.num_transactions = binding.stats.num_transactions;
		    totals.num_queries = binding.stats.num_queries;
		    totals.num_long_transactions = binding.stats.num_long_transactions;
		    totals.num_long_queries = binding.stats.num_long_queries;
		    totals.num_errors = binding.stats.num_errors;
		    totals.num_selects = binding.stats.num_selects;
		    totals.num_inserts = binding.stats.num_inserts;
		    totals.num_updates = binding.stats.num_updates;
		    totals.num_deletes = binding.stats.num_deletes;
		    totals.num_query_replace_prepare = binding.stats.num_query_replace_prepare;
		    totals.num_query_replace_execute = binding.stats.num_query_replace_execute;
		    totals.num_query_replace_fallback = binding.stats.num_query_replace_fallback;
		  }
	      }
	    m->registry.erase (it);
	    found = true;
	  }
      }
      m->registry_cv.notify_all ();
      if (!found || direct)
	{
	  m->active_finishers.fetch_sub (1);
	  return;
	}

      /* frees the broker's slot (#117 D3) on the broker's newest channel: the
       * one whose admissions (its HANDOFF_ACKs, its RESYNC snapshot) can hold
       * this token.  The channel the session was handed off on may be dead
       * while its broker's successor re-synced the token. */
      std::shared_ptr<channel> ch;
      {
	std::lock_guard<std::mutex> guard (m->channels_mutex);
	auto latest = m->latest_channel.find (owner_broker);
	if (latest != m->latest_channel.end ())
	  {
	    auto it = m->channels.find (latest->second);
	    if (it != m->channels.end ())
	      {
		ch = it->second;
	      }
	  }
      }
      if (ch != NULL)
	{
	  session_end_body body = {};
	  body.token = token;
	  body.totals = totals;
	  (void) send_message (*ch, msg_op::SESSION_END, &body, sizeof (body));
	}
      m->active_finishers.fetch_sub (1);
    }

    void
    registry_seat_given_back (void)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return;
	}
      m->active_finishers.fetch_add (1);	/* stop() does not free the manager under this */
      seat_hint_body hint;
      {
	std::lock_guard<std::mutex> guard (m->seat_mutex);
	hint.seat_generation = ++m->seat_generation;
	m->seats_wanted.store (false);
      }
      m->seat_cv.notify_all ();
      if (!m->stopping.load ())
	{
	  std::vector<std::shared_ptr<channel>> brokers;
	  try
	    {
	      std::lock_guard<std::mutex> guard (m->channels_mutex);
	      for (const auto &pair : m->channels)
		{
		  if (pair.second->hello_done.load ())
		    {
		      brokers.push_back (pair.second);
		    }
		}
	    }
	  catch (const std::bad_alloc &)
	    {
	      /* a parked connection tries again at its deadline */
	    }
	  for (const auto &ch : brokers)
	    {
	      (void) send_message (*ch, msg_op::SEAT_HINT, &hint, sizeof (hint));
	    }
	}
      m->active_finishers.fetch_sub (1);
    }

    int
    registry_settle_seat (CSS_FOLD_SEAT *seat, bool is_dba, std::uint32_t *generation)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return css_settle_fold_seat (seat, is_dba);
	}
      std::lock_guard<std::mutex> guard (m->seat_mutex);
      const int error = css_settle_fold_seat (seat, is_dba);
      if (error != NO_ERROR)
	{
	  m->seats_wanted.store (true);
	  *generation = m->seat_generation;
	}
      return error;
    }

    bool
    registry_seat_wait (std::uint32_t *generation, std::chrono::steady_clock::time_point deadline)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return false;
	}
      {
	std::lock_guard<std::mutex> guard (m->seat_mutex);
	m->seats_wanted.store (true);
      }
      if (yield_idle_session (*m))
	{
	  m->seats_wanted.store (false);
	}
      std::unique_lock<std::mutex> guard (m->seat_mutex);
      const std::uint32_t seen = *generation;
      const bool given = m->seat_cv.wait_until (guard, deadline, [m, seen]
      {
	return m->seat_generation != seen || m->stopping.load ();
      });
      *generation = m->seat_generation;
      return given && !m->stopping.load ();
    }

    bool
    registry_return_connection (const char *broker_name, int fd, const session_return_body &body)
    {
      manager *m = adoption_Manager;
      if (m == NULL || m->stopping.load ())
	{
	  return false;
	}
      /* the channel the session's SESSION_END went to: the broker reads the END first */
      std::shared_ptr<channel> ch;
      {
	std::lock_guard<std::mutex> guard (m->channels_mutex);
	auto latest = m->latest_channel.find (broker_name);
	if (latest != m->latest_channel.end ())
	  {
	    auto it = m->channels.find (latest->second);
	    if (it != m->channels.end ())
	      {
		ch = it->second;
	      }
	  }
      }
      if (ch == nullptr)
	{
	  return false;
	}

      msg_header header;
      header.magic = PROTO_MAGIC;
      header.op = (std::uint32_t) msg_op::SESSION_RETURN;
      header.length = (std::uint32_t) sizeof (body);
      struct iovec iov[2];
      iov[0].iov_base = &header;
      iov[0].iov_len = sizeof (header);
      iov[1].iov_base = const_cast<session_return_body *> (&body);
      iov[1].iov_len = sizeof (body);
      char control[CMSG_SPACE (sizeof (int))];
      std::memset (control, 0, sizeof (control));
      struct msghdr msg;
      std::memset (&msg, 0, sizeof (msg));
      msg.msg_iov = iov;
      msg.msg_iovlen = 2;
      msg.msg_control = control;
      msg.msg_controllen = sizeof (control);
      struct cmsghdr *cmsg = CMSG_FIRSTHDR (&msg);
      cmsg->cmsg_level = SOL_SOCKET;
      cmsg->cmsg_type = SCM_RIGHTS;
      cmsg->cmsg_len = CMSG_LEN (sizeof (int));
      std::memcpy (CMSG_DATA (cmsg), &fd, sizeof (int));

      std::lock_guard<std::mutex> guard (ch->send_mutex);
      if (ch->fd < 0)
	{
	  return false;
	}
      ssize_t n;
      do
	{
	  n = sendmsg (ch->fd, &msg, MSG_NOSIGNAL);
	}
      while (n < 0 && errno == EINTR);
      if (n < 0)
	{
	  return false;
	}
      /* the descriptor rode on the first byte: the rest of a short write goes as plain bytes */
      const std::size_t total = sizeof (header) + sizeof (body);
      if ((std::size_t) n < total)
	{
	  char frame[sizeof (header) + sizeof (body)];
	  std::memcpy (frame, &header, sizeof (header));
	  std::memcpy (frame + sizeof (header), &body, sizeof (body));
	  (void) send_all (ch->fd, frame + n, total - (std::size_t) n);
	}
      return true;
    }

    /* ------------------------------------------------------------------ */
    /* control-channel message handlers                                   */
    /* ------------------------------------------------------------------ */

    /* a session's thread between its creation and the HANDOFF_ACK of its session */
    struct session_start
    {
      std::mutex mutex;
      std::condition_variable cv;
      int go = 0;		/* set by the channel thread: 1 run the session of params, -1 leave */
      session_params params;
    };

    /* a session thread: it keeps its thread entry for its life and runs one session after another */
    static void
    session_thread_run (std::shared_ptr<session_pool> pool, std::shared_ptr<session_start> start)
    {
      pthread_setname_np (pthread_self (), "session");
      cubthread::entry *entry_p = driver_session_thread_begin ();
      for (;;)
	{
	  bool ran = false;
	  {
	    std::unique_lock<std::mutex> guard (start->mutex);
	    start->cv.wait (guard, [&start] { return start->go != 0; });
	    if (start->go > 0)
	      {
		session_params params = std::move (start->params);
		guard.unlock ();
		driver_session_run (std::move (params), entry_p);
		ran = true;
	      }
	  }
	  if (entry_p == NULL)
	    {
	      break;		/* no thread entry: the session was refused, the thread ends */
	    }
	  if (ran)
	    {
	      driver_session_thread_reset (entry_p);
	    }

	  porting_stack_give_back ();	/* of the last request */

	  std::shared_ptr<session_start> next;
	  try
	    {
	      next = std::make_shared<session_start> ();
	    }
	  catch (const std::bad_alloc &)
	    {
	      break;
	    }
	  {
	    std::lock_guard<std::mutex> guard (pool->mutex);
	    if (pool->stopping || pool->threads > prm_get_integer_value (PRM_ID_CSS_MAX_CLIENTS))
	      {
		break;
	      }
	    pool->idle.push_back (next);
	  }
	  start = next;
	}
      if (entry_p != NULL)
	{
	  driver_session_thread_end (entry_p);
	}
      std::lock_guard<std::mutex> guard (pool->mutex);
      pool->threads--;
    }

    /* The parser and the walks of a statement go as deep as the statement: a statement that fits the 8 MB of the main
     * thread of a process fits here too, below the frames and the thread-local data of a session. The default of a
     * thread follows the limit of the server's process, and is 2 MB when that has none. */
    static constexpr std::size_t SESSION_STACK_SIZE = 16 * ONE_M;

    using session_thread_args = std::pair<std::shared_ptr<session_pool>, std::shared_ptr<session_start>>;

    static void *
    session_thread_main (void *arg)
    {
      std::unique_ptr<session_thread_args> args (static_cast<session_thread_args *> (arg));

      session_thread_run (std::move (args->first), std::move (args->second));
      return NULL;
    }

    /* a detached thread that runs session_thread_run (); throws when none can be had */
    static void
    session_thread_create (const std::shared_ptr<session_pool> &pool, const std::shared_ptr<session_start> &start)
    {
      std::unique_ptr<session_thread_args> args (new session_thread_args (pool, start));
      std::size_t size = 0;
      pthread_attr_t attr;
      pthread_t thread;
      int err = pthread_attr_init (&attr);

      if (err != 0)
	{
	  throw std::system_error (err, std::generic_category ());
	}
      (void) pthread_attr_setdetachstate (&attr, PTHREAD_CREATE_DETACHED);
      if (pthread_attr_getstacksize (&attr, &size) == 0 && size < SESSION_STACK_SIZE)
	{
	  (void) pthread_attr_setstacksize (&attr, SESSION_STACK_SIZE);
	}
      err = pthread_create (&thread, &attr, session_thread_main, args.get ());
      (void) pthread_attr_destroy (&attr);
      if (err != 0)
	{
	  throw std::system_error (err, std::generic_category ());
	}
      (void) args.release ();	/* the thread's */
    }

    /* the thread of a new session: an idle one of the pool, else a new one; throws when none can be had */
    static std::shared_ptr<session_start>
    session_thread_take (manager &m)
    {
      {
	std::lock_guard<std::mutex> guard (m.pool->mutex);
	if (!m.pool->idle.empty ())
	  {
	    std::shared_ptr<session_start> start = m.pool->idle.back ();
	    m.pool->idle.pop_back ();
	    return start;
	  }
	m.pool->threads++;
      }
      try
	{
	  std::shared_ptr<session_start> start = std::make_shared<session_start> ();
	  session_thread_create (m.pool, start);
	  return start;
	}
      catch (...)
	{
	  std::lock_guard<std::mutex> guard (m.pool->mutex);
	  m.pool->threads--;
	  throw;
	}
    }

    /* a HANDOFF's token names a new session only when no session of this server has it: a session another broker
     * handed over, or a DIRECT_CONNECT's, may have the token this broker drew */
    static bool
    handoff_token_taken (const std::unordered_map<std::uint32_t, session_entry> &registry, std::uint32_t token)
    {
      return registry.count (token) != 0;
    }

    /* The token of a session no broker handed over (DIRECT_CONNECT): the number its client names in a query
     * cancel.  Drawn at random, so that a client cannot tell another session's token from its own, as a broker
     * draws the token of a handoff; positive, since a driver reads a negative pid in the connect reply as an error.
     * 0 when no random bytes could be had.  The caller holds registry_mutex. */
    static std::uint32_t
    registry_new_token (const manager &m)
    {
      std::uint32_t token;
      do
	{
	  if (RAND_bytes ((unsigned char *) &token, sizeof (token)) != 1)
	    {
	      return 0;
	    }
	  token &= 0x7FFFFFFF;
	}
      while (token == 0 || m.registry.count (token) != 0);
      return token;
    }

    /* the ACK is out: the thread runs the session; or the adoption was refused or undone: it leaves */
    static void
    session_start_release (const std::shared_ptr<session_start> &start, session_params *params)
    {
      {
	std::lock_guard<std::mutex> guard (start->mutex);
	if (params != NULL)
	  {
	    start->params = std::move (*params);
	  }
	start->go = params != NULL ? 1 : -1;
      }
      start->cv.notify_all ();
    }

    static void
    handle_handoff (manager &m, channel &ch, const handoff_body &body, int client_fd)
    {
      reject_body reject;
      if (client_fd < 0 || body.token == 0 || body.token > INT32_MAX)
	{
	  if (client_fd >= 0)
	    {
	      close (client_fd);
	    }
	  reject.reason = (std::int32_t) reject_reason::MALFORMED;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return;
	}

      if (m.stopping.load ())
	{
	  reject.reason = (std::int32_t) reject_reason::SHUTDOWN;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  close (client_fd);
	  return;
	}

      /* the broker routed by the db_info dbname; verify before booting */
      char db_name[33];
      std::size_t name_len = strnlen (body.db_info, 32);
      std::memcpy (db_name, body.db_info, name_len);
      db_name[name_len] = '\0';
      if (m.db_name != db_name)
	{
	  reject.reason = (std::int32_t) reject_reason::DBNAME_MISMATCH;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  close (client_fd);
	  return;
	}

      std::shared_ptr<session_binding> binding;
      try
	{
	  binding = std::make_shared<session_binding> ();
	}
      catch (const std::bad_alloc &)
	{
	  reject.reason = (std::int32_t) reject_reason::NO_RESOURCES;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  close (client_fd);
	  return;
	}
      binding->client_fd = client_fd;
      binding->client_port = body.client_port;
      binding->config = body.config;

      /* the session is the client type a CAS of this broker was (ux_database_connect); it takes that type's
       * seat, and css_free_conn of the session's thread gives it back by conn->client_type */
      const int client_type = synthesize_client_type (body.access_mode, body.replica_only);
      CSS_FOLD_SEAT seat;
      bool exceeded;
      {
	std::lock_guard<std::mutex> guard (m.seat_mutex);
	exceeded = css_increment_num_conn_fold ((BOOT_CLIENT_TYPE) client_type, body.normal_seat_only != 0,
						&seat) != NO_ERROR;
	if (exceeded)
	  {
	    m.seats_wanted.store (true);
	    reject.seat_generation = m.seat_generation;
	  }
      }
      if (exceeded || seat == CSS_FOLD_SEAT_DBA_RESERVE)
	{
	  /* the normal seats are full: an idle session gives its own, for this connection or for the login in
	   * the reserve, whose user may not be of the DBA group; a refusal it served needs no other */
	  if (yield_idle_session (m) && exceeded)
	    {
	      m.seats_wanted.store (false);
	    }
	}
      if (exceeded)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_CLIENTS_EXCEEDED, 1, NUM_NORMAL_TRANS);
	  reject.reason = (std::int32_t) reject_reason::CLIENTS_EXCEEDED;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  close (client_fd);
	  return;
	}


      session_params params;
      params.client_fd = client_fd;
      params.slot_idx = body.slot_idx;
      params.client_ip = body.client_ip;
      params.client_port = body.client_port;
      std::memcpy (params.broker_info, body.broker_info, sizeof (params.broker_info));
      std::memcpy (params.driver_header, body.driver_header, sizeof (params.driver_header));
      std::memcpy (params.db_info, body.db_info, sizeof (params.db_info));
      params.keep_con_auto = body.keep_con_auto != 0;
      params.wait_deadline = body.wait_deadline;
      params.client_type = client_type;
      params.seat = seat;
      params.config = body.config;
      params.broker_name = ch.broker_name;
      params.server_name = m.db_name;

      /* the session's thread is made first and waits for the ACK below: a thread that cannot be made refuses the
       * adoption before the session is registered */
      std::shared_ptr<session_start> start;
      try
	{
	  start = session_thread_take (m);
	}
      catch (const std::exception &)
	{
	  css_decrement_num_conn_fold ((BOOT_CLIENT_TYPE) client_type, seat);
	  registry_seat_given_back ();
	  reject.reason = (std::int32_t) reject_reason::NO_RESOURCES;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  close (client_fd);
	  return;
	}
      /* register under registry_mutex, reading stopping again there: stop()
       * sets it before it walks the registry under the same mutex, so a
       * session is either refused here or seen (and shut down) by stop() */
      std::uint32_t token = 0;
      bool refused = false;
      {
	std::lock_guard<std::mutex> guard (m.registry_mutex);
	if (m.stopping.load ())
	  {
	    refused = true;
	    reject.reason = (std::int32_t) reject_reason::SHUTDOWN;
	  }
	else if (handoff_token_taken (m.registry, body.token))
	  {
	    refused = true;
	    reject.reason = (std::int32_t) reject_reason::TOKEN_TAKEN;
	  }
	else
	  {
	    token = body.token;
	    /* a handoff that carries an older conf than the broker has sent since takes the newer */
	    session_config &latest = m.latest_config[ch.broker_name];
	    if (latest.seq > params.config.seq)
	      {
		params.config = latest;
		binding->config = latest;
	      }
	    else
	      {
		latest = params.config;
	      }

	    binding->keep_auto = params.keep_con_auto;
	    binding->type_bit = admission_type_bit (body.access_mode, body.replica_only);
	    std::shared_ptr<std::atomic<std::uint32_t>> &verdict = m.ha_close[ch.broker_name];
	    if (verdict == nullptr)
	      {
		verdict = std::make_shared<std::atomic<std::uint32_t>> (0);
	      }
	    binding->ha_close = verdict;

	    session_entry entry;
	    entry.token = token;
	    std::memcpy (entry.broker_name, ch.broker_name, sizeof (entry.broker_name));
	    entry.binding = binding;
	    entry.client_ip = body.client_ip;
	    entry.client_port = body.client_port;
	    m.registry.emplace (token, entry);
	  }
      }
      if (refused)
	{
	  session_start_release (start, NULL);
	  css_decrement_num_conn_fold ((BOOT_CLIENT_TYPE) client_type, seat);
	  registry_seat_given_back ();
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  close (client_fd);
	  return;
	}
      params.token = token;

      /* ACK strictly before the session may exist: a session that dies fast
       * would otherwise emit SESSION_END ahead of the ACK on this channel
       * (codex review F1).  It carries the registered peer so the broker's
       * channel reader admits the token in wire order.  An ACK the broker no
       * longer reads means it gave the handoff up and counts no slot for it:
       * undo the adoption the way a session ends — its SESSION_END reaches a
       * successor channel that re-synced the token meanwhile */
      resync_token_body ack = {};
      ack.token = token;
      ack.client_ip = params.client_ip;
      ack.client_port = params.client_port;
      if (send_message (ch, msg_op::HANDOFF_ACK, &ack, sizeof (ack)) == NO_ERROR)
	{
	  session_start_release (start, &params);
	  return;
	}
      registry_begin_session_cleanup (token);
      css_decrement_num_conn_fold ((BOOT_CLIENT_TYPE) client_type, seat);
      registry_session_finished (token);
      registry_seat_given_back ();
      session_start_release (start, NULL);
      close (client_fd);
    }

    static_assert (sizeof (direct_connect_body) == 4 + DRIVER_HEADER_SIZE + DRIVER_DB_INFO_SIZE,
		   "direct_connect_body layout drifted");

    /* Default session configuration for a local DIRECT_CONNECT (thin csql) session:
     * no CAS SQL/slow/access logs, no session timeout. */
    static session_config
    default_direct_config (void)
    {
      session_config cfg = {};
      cfg.statement_pooling = 1;
      cfg.max_prepared_stmt_count = 1024;
      cfg.session_timeout = -1;
      cfg.max_string_length = -1;
      cfg.trigger_action_flag = 1;
      cfg.net_buf_size = NET_BUF_ALLOC_SIZE;
      return cfg;
    }

    /* DIRECT_CONNECT: a same-uid local csql turns its control connection into the
     * driver connection. Returns true when fd ownership moved to the session thread
     * (ch.fd == -1 under ch.send_mutex -> m.registry_mutex); false leaves ch.fd
     * owned by the channel with a HANDOFF_REJECT frame sent on refusal. */
    static bool
    handle_direct_connect (manager &m, channel &ch, const direct_connect_body &body)
    {
      reject_body reject;

      struct ucred cred;
      socklen_t cred_len = sizeof (cred);
      if (!ch.remote && (getsockopt (ch.fd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 || cred.uid != geteuid ()))
	{
	  reject.reason = (std::int32_t) reject_reason::NOT_AUTHORIZED;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      const int client_type = (int) body.client_type;
      /* csql, a thin command tool, from another host the log receiver of an HA peer, and the CDC API (the client type
       * of develop's CDC login, its url naming the API) */
      const bool log_copier = ch.remote && client_type == DB_CLIENT_TYPE_LOG_COPIER;
      const char *const url = body.db_info + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE;
      const bool cdc = client_type == DB_CLIENT_TYPE_DEFAULT
		       && strncmp (url, CDC_CONNECT_URL_PREFIX, sizeof (CDC_CONNECT_URL_PREFIX) - 1) == 0;
      if (!BOOT_CSQL_CLIENT_TYPE (client_type) && !BOOT_THIN_UTILITY_CLIENT_TYPE (client_type) && !log_copier && !cdc)
	{
	  reject.reason = (std::int32_t) reject_reason::NOT_AUTHORIZED;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      /* the admission of boot_check_client_admission () goes by the peer's address, which the session's
       * socketless conn entry does not have */
      const bool peer_near = !ch.remote || css_peer_is_this_host (ch.fd) || css_is_ha_node_address (ch.fd);
      struct sockaddr_in peer;
      socklen_t peer_len = sizeof (peer);
      std::memset (&peer, 0, sizeof (peer));
      if (ch.remote && getpeername (ch.fd, (struct sockaddr *) &peer, &peer_len) != 0)
	{
	  return false;		/* the peer is gone */
	}
      if (log_copier && !peer_near)
	{
	  /* a log replicator is let in only from this host or an HA node; a password does not stand in for that */
	  reject.reason = (std::int32_t) reject_reason::INACCESSIBLE_IP;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      if (m.stopping.load ())
	{
	  reject.reason = (std::int32_t) reject_reason::SHUTDOWN;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      char db_name[33];
      std::size_t name_len = strnlen (body.db_info, 32);
      std::memcpy (db_name, body.db_info, name_len);
      db_name[name_len] = '\0';
      if (m.db_name != db_name)
	{
	  reject.reason = (std::int32_t) reject_reason::DBNAME_MISMATCH;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      std::shared_ptr<session_binding> binding;
      try
	{
	  binding = std::make_shared<session_binding> ();
	}
      catch (const std::bad_alloc &)
	{
	  reject.reason = (std::int32_t) reject_reason::NO_RESOURCES;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      CSS_FOLD_SEAT seat;
      if (css_increment_num_conn_fold ((BOOT_CLIENT_TYPE) client_type, false, &seat) != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_CLIENTS_EXCEEDED, 1, NUM_NORMAL_TRANS);
	  reject.reason = (std::int32_t) reject_reason::CLIENTS_EXCEEDED;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      std::shared_ptr<session_start> start;
      try
	{
	  start = session_thread_take (m);
	}
      catch (const std::exception &)
	{
	  css_decrement_num_conn_fold ((BOOT_CLIENT_TYPE) client_type, seat);
	  registry_seat_given_back ();
	  reject.reason = (std::int32_t) reject_reason::NO_RESOURCES;
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      session_params params;
      params.client_fd = -1;
      params.slot_idx = -1;
      params.client_ip = ch.remote ? peer.sin_addr.s_addr : htonl (INADDR_LOOPBACK);
      params.client_port = ch.remote ? ntohs (peer.sin_port) : 0;
      params.keep_con_auto = false;
      params.direct = true;
      params.remote = ch.remote;
      params.peer_near = peer_near;
      params.client_type = client_type;
      params.seat = seat;
      params.config = default_direct_config ();
      params.broker_info[BROKER_INFO_DBMS_TYPE] = CAS_DBMS_CUBRID;
      params.broker_info[BROKER_INFO_KEEP_CONNECTION] = CAS_KEEP_CONNECTION_ON;
      params.broker_info[BROKER_INFO_STATEMENT_POOLING] = CAS_STATEMENT_POOLING_ON;
      params.broker_info[BROKER_INFO_CCI_PCONNECT] = CCI_PCONNECT_OFF;
      std::memset (params.broker_info + BROKER_INFO_PROTO_VERSION, 0,
		   sizeof (params.broker_info) - BROKER_INFO_PROTO_VERSION);
      std::memcpy (params.driver_header, body.driver_header, sizeof (params.driver_header));
      std::memcpy (params.db_info, body.db_info, sizeof (params.db_info));
      params.broker_name = "__direct__";
      params.server_name = m.db_name;
      binding->config = params.config;
      binding->keep_auto = false;
      if (BOOT_NORMAL_CLIENT_TYPE (client_type))
	{
	  binding->type_bit = 1;
	  binding->ha_close = m.ha_close_direct;
	}
      if (ch.remote)
	{
	  /* the first frame's time limit ends here: the session waits for its client as long as it takes */
	  struct timeval no_limit = { 0, 0 };
	  (void) setsockopt (ch.fd, SOL_SOCKET, SO_RCVTIMEO, &no_limit, sizeof (no_limit));
	  (void) setsockopt (ch.fd, SOL_SOCKET, SO_SNDTIMEO, &no_limit, sizeof (no_limit));
	}

      /* the peer waits connection_timeout for this, as a client waited for SERVER_CONNECTED, and as long as it
       * takes for the session's connect reply; sent before the session may write to the descriptor */
      (void) send_message (ch, msg_op::DIRECT_ACCEPT, NULL, 0);

      /* Lock order ch.send_mutex -> m.registry_mutex (same as handle_resync):
       * re-check m.stopping and transfer fd ownership atomically so stop()
       * sees the fd in either channels or registry, never neither or both. */
      bool refused = false;
      {
	std::lock_guard<std::mutex> send_guard (ch.send_mutex);
	std::lock_guard<std::mutex> reg_guard (m.registry_mutex);
	std::uint32_t token = 0;
	if (m.stopping.load () || ch.fd < 0)
	  {
	    refused = true;
	    reject.reason = (std::int32_t) reject_reason::SHUTDOWN;
	  }
	else if ((token = registry_new_token (m)) == 0)
	  {
	    refused = true;
	    reject.reason = (std::int32_t) reject_reason::NO_RESOURCES;
	  }
	else
	  {
	    params.token = token;
	    const int client_fd = ch.fd;
	    ch.fd = -1;
	    params.client_fd = client_fd;
	    binding->client_fd = client_fd;

	    session_entry entry;
	    entry.token = token;
	    std::memcpy (entry.broker_name, params.broker_name.c_str (), params.broker_name.size () + 1);
	    entry.binding = binding;
	    entry.client_ip = params.client_ip;
	    entry.client_port = params.client_port;
	    entry.direct = true;
	    m.registry.emplace (token, entry);
	  }
      }
      if (refused)
	{
	  session_start_release (start, NULL);
	  css_decrement_num_conn_fold ((BOOT_CLIENT_TYPE) client_type, seat);
	  registry_seat_given_back ();
	  (void) send_message (ch, msg_op::HANDOFF_REJECT, &reject, sizeof (reject));
	  return false;
	}

      session_start_release (start, &params);
      return true;
    }

    static void
    handle_cancel (manager &m, channel &ch, const session_ref_body &body)
    {
      std::shared_ptr<session_binding> binding;
      {
	std::lock_guard<std::mutex> guard (m.registry_mutex);
	auto it = m.registry.find (body.token);
	if (it != m.registry.end ())
	  {
	    binding = it->second.binding;
	  }
      }
      cancel_reply_body reply = { 0 };
      if (binding != nullptr)
	{
	  std::lock_guard<std::mutex> guard (binding->mutex);
	  if (!binding->closing && binding_names_locked (*binding, body))
	    {
	      /* an idle session accepts the cancel and has nothing to interrupt */
	      if (binding->tran_index != NULL_TRAN_INDEX && (binding->executing || binding->upload_open))
		{
		  (void) logtb_set_tran_index_cancel (NULL, binding->tran_index);
		}
	      reply.cancelled = 1;
	    }
	}
      (void) send_message (ch, msg_op::CANCEL_REPLY, &reply, sizeof (reply));
    }

    static void
    handle_status (manager &m, channel &ch, const session_ref_body &body)
    {
      status_reply_body reply;
      reply.fn_status = FN_STATUS_PROBE_NONE;
      {
	std::lock_guard<std::mutex> guard (m.registry_mutex);
	auto it = m.registry.find (body.token);
	if (it != m.registry.end () && binding_is_named_by (it->second.binding, body))
	  {
	    reply.fn_status = it->second.binding->fn_status.load (std::memory_order_acquire);
	  }
      }
      (void) send_message (ch, msg_op::STATUS_REPLY, &reply, sizeof (reply));
    }

    /* RESET (cubrid broker reset): the CAS dropped its idle client and kept the client's session.  Every
     * session of the broker is marked, AUTO and ON; an idle one yields now, a busy one when it is next idle
     * (registry_auto_ready). */
    static void
    handle_reset (manager &m, channel &ch)
    {
      std::lock_guard<std::mutex> guard (m.registry_mutex);
      for (const auto &pair : m.registry)
	{
	  const std::shared_ptr<session_binding> &binding = pair.second.binding;
	  if (std::strncmp (pair.second.broker_name, ch.broker_name, BROKER_NAME_MAX) != 0)
	    {
	      continue;
	    }
	  binding->reset_requested.store (true);
	  execution_state expected = execution_state::idle;
	  if (binding->state.compare_exchange_strong (expected, execution_state::yielded))
	    {
	      wake_session (binding);	/* registry -> binding is the lock order of registry_set_tran_index */
	    }
	}
    }

    /* SESSION_CONFIG: broker_changer changed the broker's conf.  Every session of the broker whose conf is
     * older gets it and takes it at its next request boundary (registry_take_config); a session handed over
     * later takes the newer of this and what its HANDOFF carries. */
    static void
    handle_session_config (manager &m, channel &ch, const session_config &config)
    {
      session_change_reply reply = { 0 };
      try
	{
	  std::lock_guard<std::mutex> guard (m.registry_mutex);
	  session_config &latest = m.latest_config[ch.broker_name];
	  if (config.seq > latest.seq)
	    {
	      latest = config;
	    }
	  for (const auto &pair : m.registry)
	    {
	      session_binding &binding = *pair.second.binding;
	      if (std::strncmp (pair.second.broker_name, ch.broker_name, BROKER_NAME_MAX) != 0)
		{
		  continue;
		}
	      reply.affected++;
	      bool newer;	/* the session has this conf or a later one when it is not newer */
	      {
		std::lock_guard<std::mutex> control_guard (binding.control_mutex);
		newer = config.seq > binding.config.seq;
		if (newer)
		  {
		    binding.config = config;
		  }
	      }
	      if (!newer)
		{
		  continue;
		}
	      binding.config_changed.store (true);
	    }
	}
      catch (const std::bad_alloc &)
	{
	  return;		/* no reply: the broker reports the change as not delivered */
	}
      (void) send_message (ch, msg_op::SESSION_CONFIG_REPLY, &reply, sizeof (reply));
    }

    /* SESSION_STATUS: 'cubrid broker status' asks for the rows of the broker's sessions, a page at a time. Each
     * row is what its session published last; a session that starts or ends between two pages is in the answer
     * or not. */
    static void
    handle_session_status (channel &ch, std::uint32_t after_token)
    {
      const std::size_t max_rows = css_get_max_connections () + 1;
      char *buffer = NULL;
      session_stat_row *rows;
      session_status_reply_body reply = { 0, 0, (std::int32_t) getpid () };
      std::size_t count, picked = 0;

      buffer = (char *) malloc (sizeof (reply) + max_rows * sizeof (session_stat_row));
      if (buffer == NULL)
	{
	  return;		/* no reply: the broker shows no session of this server */
	}
      rows = (session_stat_row *) (buffer + sizeof (reply));
      count = registry_stats_snapshot (rows, max_rows);

      /* the page: the SESSION_STATUS_PAGE smallest tokens above after_token, of this broker */
      for (std::size_t i = 0; i < count; i++)
	{
	  if (rows[i].token > after_token && std::strncmp (rows[i].broker_name, ch.broker_name, BROKER_NAME_MAX) == 0)
	    {
	      rows[picked++] = rows[i];
	    }
	}
      std::sort (rows, rows + picked, [] (const session_stat_row &a, const session_stat_row &b)
      {
	return a.token < b.token;
      });
      const std::size_t page = SESSION_STATUS_PAGE;
      reply.count = (std::uint32_t) std::min<std::size_t> (picked, page);
      reply.more = picked > page ? 1 : 0;
      std::memcpy (buffer, &reply, sizeof (reply));
      (void) send_message (ch, msg_op::SESSION_STATUS_REPLY, buffer,
			   sizeof (reply) + reply.count * sizeof (session_stat_row));
      free (buffer);
    }

    /* SESSION_LOG: broker_changer gave one session of the broker a SQL_LOG mode of its own.  The broker does not
     * know which server holds the session that writes <broker>_<N>.sql.log, so every server it reaches gets the
     * message; the one that has the session gives it the mode, which the session takes at its next request
     * boundary, unless it has a later one. */
    static void
    handle_session_log (manager &m, channel &ch, const session_log_body &body)
    {
      session_change_reply reply = { 0 };
      if (body.log_index > 0)
	{
	  std::lock_guard<std::mutex> guard (m.registry_mutex);
	  for (const auto &pair : m.registry)
	    {
	      session_binding &binding = *pair.second.binding;
	      if (std::strncmp (pair.second.broker_name, ch.broker_name, BROKER_NAME_MAX) != 0)
		{
		  continue;
		}
	      {
		std::lock_guard<std::mutex> binding_guard (binding.mutex);
		if (binding.closing)
		  {
		    continue;
		  }
	      }
	      bool newer;	/* the session has this one or a later one when it is not newer */
	      {
		std::lock_guard<std::mutex> control_guard (binding.control_mutex);
		/* the row is published after the login, and the index stays the session's until it ends */
		if (!binding.stats_published || binding.stats.log_index != body.log_index)
		  {
		    continue;
		  }
		reply.affected++;
		newer = body.seq > binding.log_own.seq;
		if (newer)
		  {
		    binding.log_own.seq = body.seq;
		    binding.log_own.sql_log_mode = body.sql_log_mode;
		  }
	      }
	      if (!newer)
		{
		  continue;
		}
	      binding.config_changed.store (true);
	    }
	}
      (void) send_message (ch, msg_op::SESSION_CONFIG_REPLY, &reply, sizeof (reply));
    }

    static void
    handle_resync (manager &m, channel &ch)
    {
      /* reply = resync_reply_body + live_count resync_token_body entries.  The
       * snapshot is taken and written while holding this channel's send_mutex,
       * so a SESSION_END of a token in it can only follow the reply on the wire
       * (a finisher erases under registry_mutex, then sends under send_mutex,
       * never holding both); a token erased before the snapshot is absent and
       * its END is unknown to the broker.  Lock order send_mutex ->
       * registry_mutex; nobody takes them the other way round. */
      std::vector<char> buf (sizeof (resync_reply_body));
      std::uint32_t live_count = 0;
      std::lock_guard<std::mutex> send_guard (ch.send_mutex);
      {
	std::lock_guard<std::mutex> guard (m.registry_mutex);
	for (const auto &pair : m.registry)
	  {
	    if (std::strncmp (pair.second.broker_name, ch.broker_name, BROKER_NAME_MAX) == 0)
	      {
		resync_token_body t = {};
		t.token = pair.first;
		t.client_ip = pair.second.client_ip;
		t.client_port = pair.second.client_port;
		const char *p = reinterpret_cast<const char *> (&t);
		buf.insert (buf.end (), p, p + sizeof (t));
		live_count++;
	      }
	  }
      }
      resync_reply_body reply;
      reply.live_count = live_count;
      std::memcpy (buf.data (), &reply, sizeof (reply));
      (void) send_message_locked (ch, msg_op::RESYNC_REPLY, buf.data (), buf.size ());
    }

    /* ------------------------------------------------------------------ */
    /* channel and accept threads                                         */
    /* ------------------------------------------------------------------ */

    static void
    channel_thread_run (manager *m, std::shared_ptr<channel> ch)
    {
      pthread_setname_np (pthread_self (), "adoption-chan");
      /* CANCEL handling lands in engine code that uses the thread-local
       * error context (logtb interrupt notification) — register this foreign
       * thread like the session threads do */
      cubthread::entry *entry_p = cubthread::get_manager ()->claim_entry ();
      if (entry_p != NULL)
	{
	  entry_p->register_id ();
	  entry_p->type = TT_SERVER;
	  entry_p->tran_index = -1;
	  entry_p->m_status = cubthread::entry::status::TS_RUN;
	  entry_p->shutdown = false;
	  entry_p->get_error_context ().register_thread_local ();
	}

      for (;;)
	{
	  msg_header header;
	  int handoff_fd = -1;

	  if (recv_with_fd (ch->fd, &header, sizeof (header), &handoff_fd) != NO_ERROR)
	    {
	      break;
	    }
	  if (header.magic != PROTO_MAGIC || header.length > sizeof (handoff_body))
	    {
	      if (handoff_fd >= 0)
		{
		  close (handoff_fd);
		}
	      break;		/* protocol violation: drop the channel */
	    }

	  char payload[sizeof (handoff_body)];
	  if (header.length > 0 && recv_with_fd (ch->fd, payload, header.length, &handoff_fd) != NO_ERROR)
	    {
	      if (handoff_fd >= 0)
		{
		  close (handoff_fd);
		}
	      break;
	    }

	  const bool protocol_op = (msg_op) header.op == msg_op::HELLO || (msg_op) header.op == msg_op::HANDOFF
				   || (msg_op) header.op == msg_op::CANCEL || (msg_op) header.op == msg_op::RESYNC
				   || (msg_op) header.op == msg_op::RESET;
	  const bool control_op = (msg_op) header.op == msg_op::RESET;
	  if (protocol_op)
	    {
	    }

	  if (ch->remote
	      && (((msg_op) header.op != msg_op::DIRECT_CONNECT && (msg_op) header.op != msg_op::CANCEL)
		  || ((msg_op) header.op == msg_op::CANCEL
		      && (header.length != sizeof (session_ref_body)
			  || !reinterpret_cast<const session_ref_body *> (payload)->has_session_id))))
	    {
	      /* the ops of a broker's channel are for the local socket, which its file mode keeps to this OS user;
	       * so is a cancel that names its session by the token alone, which a broker checked the peer of */
	      if (handoff_fd >= 0)
		{
		  close (handoff_fd);
		}
	      break;
	    }

	  switch ((msg_op) header.op)
	    {
	    case msg_op::HELLO:
	      if (header.length == sizeof (hello_body))
		{
		  const hello_body *hello = reinterpret_cast<const hello_body *> (payload);
		  std::memcpy (ch->broker_name, hello->broker_name, BROKER_NAME_MAX);
		  ch->broker_name[BROKER_NAME_MAX - 1] = '\0';
		  {
		    std::lock_guard<std::mutex> guard (m->channels_mutex);
		    std::uint64_t &latest = m->latest_channel[ch->broker_name];
		    latest = std::max (latest, ch->id);
		  }
		  hello_ack_body ack;
		  ack.proto_version = PROTO_VERSION;
		  (void) send_message (*ch, msg_op::HELLO_ACK, &ack, sizeof (ack));
		  /* before the broker's next request is read: it has the refused types when its dial returns */
		  ch->hello_done.store (true);
		  {
		    std::lock_guard<std::mutex> guard (m->admission_mutex);
		    admission_body admission;
		    admission.refused_types = admission_refused_types ();
		    (void) send_message (*ch, msg_op::ADMISSION, &admission, sizeof (admission));
		  }
		}
	      break;
	    case msg_op::HANDOFF:
	      if (header.length == sizeof (handoff_body))
		{
		  handoff_body body;
		  std::memcpy (&body, payload, sizeof (body));
		  handle_handoff (*m, *ch, body, handoff_fd);
		  handoff_fd = -1;	/* ownership transferred */
		}
	      else if (handoff_fd >= 0)
		{
		  close (handoff_fd);
		  handoff_fd = -1;
		}
	      break;
	    case msg_op::CANCEL:
	      if (header.length == sizeof (session_ref_body))
		{
		  session_ref_body body;
		  std::memcpy (&body, payload, sizeof (body));
		  handle_cancel (*m, *ch, body);
		}
	      break;
	    case msg_op::DIRECT_CONNECT:
	      if (header.length == sizeof (direct_connect_body))
		{
		  direct_connect_body body;
		  std::memcpy (&body, payload, sizeof (body));
		  if (handle_direct_connect (*m, *ch, body))
		    {
		      if (handoff_fd >= 0)
			{
			  close (handoff_fd);
			}
		      goto channel_done;
		    }
		}
	      break;
	    case msg_op::STATUS:
	      if (header.length == sizeof (session_ref_body))
		{
		  session_ref_body body;
		  std::memcpy (&body, payload, sizeof (body));
		  handle_status (*m, *ch, body);
		}
	      break;
	    case msg_op::RESYNC:
	      handle_resync (*m, *ch);
	      break;
	    case msg_op::RESET:
	      handle_reset (*m, *ch);
	      break;
	    case msg_op::ADMISSION_ACK:
	      if (header.length == sizeof (admission_body) && ch->hello_done.load ())
		{
		  admission_body body;
		  std::memcpy (&body, payload, sizeof (body));
		  ha_close_set (*m, ch->broker_name, body.refused_types);
		}
	      break;
	    case msg_op::SESSION_STATUS:
	      if (header.length == sizeof (session_status_body))
		{
		  session_status_body body;
		  std::memcpy (&body, payload, sizeof (body));
		  handle_session_status (*ch, body.after_token);
		}
	      break;
	    case msg_op::SESSION_CONFIG:
	      if (header.length == sizeof (session_config))
		{
		  session_config config;
		  std::memcpy (&config, payload, sizeof (config));
		  handle_session_config (*m, *ch, config);
		}
	      break;
	    case msg_op::SESSION_LOG:
	      if (header.length == sizeof (session_log_body))
		{
		  session_log_body body;
		  std::memcpy (&body, payload, sizeof (body));
		  handle_session_log (*m, *ch, body);
		}
	      break;
	    default:
	      break;		/* unknown ops are skipped for forward compatibility */
	    }
	  if (protocol_op)
	    {
	    }

	  if (handoff_fd >= 0)
	    {
	      close (handoff_fd);	/* fd arrived on a non-handoff message */
	    }
	  if (ch->remote)
	    {
	      break;		/* one frame: a refused DIRECT_CONNECT or an answered CANCEL ends the channel */
	    }
	}

channel_done:
      /* invalidate under send_mutex so no concurrent SESSION_END/reply can
       * write a closed (possibly reused) descriptor; fd is already -1 when a
       * DIRECT_CONNECT transferred ownership to the session thread */
      {
	std::lock_guard<std::mutex> guard (ch->send_mutex);
	if (ch->fd >= 0)
	  {
	    close (ch->fd);
	    ch->fd = -1;
	  }
      }
      ch->dead.store (true);
      if (ch->hello_done.load () && !m->stopping.load ())
	{
	  /* no driver comes back through this broker before its next channel, whose HELLO carries the verdict of
	   * then: its idle sessions end on the verdict of now without an ack (ADR 0096) */
	  std::lock_guard<std::mutex> guard (m->admission_mutex);
	  if (!broker_has_live_channel (*m, ch->broker_name))
	    {
	      ha_close_set (*m, ch->broker_name, admission_refused_types ());
	    }
	}

      if (entry_p != NULL)
	{
	  cubconn::adoption::server_thread_end (entry_p);
	}
    }

    /* enters a channel into the table and starts its thread. False when the table is full or no thread can
     * be made: the caller still owns ch->fd. */
    static bool
    channel_start (manager *m, const std::shared_ptr<channel> &ch)
    {
      std::lock_guard<std::mutex> guard (m->channels_mutex);
      /* reap finished channel threads (a dead entry appears once per broker restart or remote connection, so
       * this stays tiny) */
      for (auto it = m->channels.begin (); it != m->channels.end ();)
	{
	  if (it->second->dead.load ())
	    {
	      if (it->second->thread.joinable ())
		{
		  it->second->thread.join ();
		}
	      it = m->channels.erase (it);
	    }
	  else
	    {
	      ++it;
	    }
	}
      /* an unauthenticated peer can connect repeatedly; bound the pre-admission channels so thread exhaustion
       * cannot take the server down (reviewed: PR 7837) */
      if (m->channels.size () >= (std::size_t) NUM_NORMAL_TRANS + 16)
	{
	  return false;
	}
      ch->id = m->next_channel_id++;
      m->channels.emplace (ch->id, ch);
      try
	{
	  /* under channels_mutex: the accept thread and the master connector both reap, and a reaper reads
	   * ch->thread */
	  ch->thread = std::thread (channel_thread_run, m, ch);
	}
      catch (const std::system_error &)
	{
	  /* out of threads is a refused connection, not std::terminate */
	  m->channels.erase (ch->id);
	  return false;
	}
      return true;
    }

    static void
    accept_thread_run (manager *m)
    {
      pthread_setname_np (pthread_self (), "adoption-accept");
      for (;;)
	{
	  int fd = accept (m->listen_fd, NULL, NULL);
	  if (fd < 0)
	    {
	      if (errno == EINTR)
		{
		  continue;
		}
	      break;		/* listen socket closed: shutting down */
	    }
	  if (m->stopping.load ())
	    {
	      close (fd);
	      break;
	    }

	  auto ch = std::make_shared<channel> ();
	  ch->fd = fd;
	  if (!channel_start (m, ch))
	    {
	      std::lock_guard<std::mutex> send_guard (ch->send_mutex);
	      close (ch->fd);
	      ch->fd = -1;
	    }
	}
    }

    void
    adopt_remote (int fd, reject_reason refuse)
    {
      manager *m = adoption_Manager;
      std::shared_ptr<channel> ch;

      /* cub_master's descriptor is non-blocking and the passed one shares its open file description */
      int flags = fcntl (fd, F_GETFL, 0);
      if (flags >= 0)
	{
	  (void) fcntl (fd, F_SETFL, flags & ~O_NONBLOCK);
	}
      /* a peer that sends no first frame holds a channel, not a seat, and only this long */
      struct timeval limit = { prm_get_integer_value (PRM_ID_TCP_CONNECTION_TIMEOUT), 0 };
      if (limit.tv_sec > 0)
	{
	  (void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof (limit));
	  (void) setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof (limit));
	}

      if (refuse == (reject_reason) 0)
	{
	  if (m == NULL || m->stopping.load ())
	    {
	      refuse = reject_reason::SHUTDOWN;
	    }
	  else
	    {
	      try
		{
		  ch = std::make_shared<channel> ();
		  ch->fd = fd;
		  ch->remote = true;
		}
	      catch (const std::bad_alloc &)
		{
		  ch.reset ();
		}
	      if (ch == nullptr || !channel_start (m, ch))
		{
		  refuse = reject_reason::NO_RESOURCES;
		}
	    }
	}
      if (refuse != (reject_reason) 0)
	{
	  msg_header header;
	  reject_body reject;

	  header.magic = PROTO_MAGIC;
	  header.op = (std::uint32_t) msg_op::HANDOFF_REJECT;
	  header.length = sizeof (reject);
	  reject.reason = (std::int32_t) refuse;
	  if (send_all (fd, &header, sizeof (header)) == NO_ERROR)
	    {
	      (void) send_all (fd, &reject, sizeof (reject));
	    }
	  close (fd);
	}
    }

    /* ------------------------------------------------------------------ */
    /* lifecycle                                                          */
    /* ------------------------------------------------------------------ */

    /* <TMP>/<prefix>_adopt_<dbname> — same directory convention as the
     * master's well-known socket (css_get_master_domain_path) */
    static std::string
    get_adoption_domain_path (const char *db_name)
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

    int
    start (const char *db_name)
    {
      assert (adoption_Manager == NULL);

      manager *m = new manager ();
      m->db_name = db_name;
      m->socket_path = get_adoption_domain_path (db_name);

      struct sockaddr_un addr;
      if (m->socket_path.length () >= sizeof (addr.sun_path))
	{
	  er_log_debug (ARG_FILE_LINE, "adoption: socket path too long: %s\n", m->socket_path.c_str ());
	  delete m;
	  return ER_FAILED;
	}

      /* stale socket from a crashed server: remove it (tcp.c precedent) */
      struct stat stat_buf;
      if (stat (m->socket_path.c_str (), &stat_buf) == 0 && S_ISSOCK (stat_buf.st_mode))
	{
	  unlink (m->socket_path.c_str ());
	}

      m->listen_fd = socket (AF_UNIX, SOCK_STREAM, 0);
      if (m->listen_fd < 0)
	{
	  delete m;
	  return ER_FAILED;
	}

      std::memset (&addr, 0, sizeof (addr));
      addr.sun_family = AF_UNIX;
      std::strcpy (addr.sun_path, m->socket_path.c_str ());
      /* restrict the adoption socket to owner-only so cross-UID peers cannot connect */
      mode_t old_umask = umask (0077);
      int bind_rc = bind (m->listen_fd, (struct sockaddr *) &addr, sizeof (addr));
      umask (old_umask);
      if (bind_rc < 0 || listen (m->listen_fd, SOMAXCONN) < 0)
	{
	  close (m->listen_fd);
	  delete m;
	  return ER_FAILED;
	}

      /* the folded CAS speaker's process-wide config stub (cas_server_support) */
      cas_server_speaker_boot_init (db_name);

      m->accept_thread = std::thread (accept_thread_run, m);
      adoption_Manager = m;
      return NO_ERROR;
    }

    void
    stop_sessions (void)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return;
	}
      m->stopping.store (true);
      {
	/* a session that waits for a seat gives up */
	std::lock_guard<std::mutex> guard (m->seat_mutex);
      }
      m->seat_cv.notify_all ();
      {
	/* the idle session threads end, and each running one when its session ends */
	std::vector<std::shared_ptr<session_start>> idle;
	{
	  std::lock_guard<std::mutex> guard (m->pool->mutex);
	  m->pool->stopping = true;
	  idle.swap (m->pool->idle);
	}
	for (const auto &start : idle)
	  {
	    session_start_release (start, NULL);
	  }
      }

      /* wake the accept thread */
      shutdown (m->listen_fd, SHUT_RDWR);
      close (m->listen_fd);
      if (m->accept_thread.joinable ())
	{
	  m->accept_thread.join ();
	}

      /* wake the control-channel readers; their (joinable) threads mark
       * themselves dead and are joined below (codex review F3) */
      {
	std::lock_guard<std::mutex> guard (m->channels_mutex);
	for (auto &pair : m->channels)
	  {
	    std::lock_guard<std::mutex> send_guard (pair.second->send_mutex);
	    if (pair.second->fd >= 0)
	      {
		shutdown (pair.second->fd, SHUT_RDWR);
	      }
	  }
      }

      /* stop every adopted session as css_stop_all_workers () stops a request
       * worker, round after round until each has signed off (their loops block
       * on the client fd, their requests read the interrupt) — sessions must
       * unregister their trans while the server infrastructure is still up.
       * A session that serves a peer's log receiver stays, as develop's log
       * writers do, so that the peer gets the log of the rest of the shutdown:
       * stop_log_writers () ends it after the shutdown's last flush.  A handoff
       * registering concurrently re-reads stopping under registry_mutex, so
       * every session that will ever exist is in the registry now. */
      const int wait_secs = prm_get_integer_value (PRM_ID_SHUTDOWN_WAIT_TIME_IN_SECS);
      const auto deadline = std::chrono::steady_clock::now () + std::chrono::seconds (wait_secs);
      THREAD_ENTRY *stopper = thread_get_thread_entry_info ();
      bool drained = false;
      {
	std::unique_lock<std::mutex> lock (m->registry_mutex);
	for (bool first = true;; first = false)
	  {
	    bool left = false;	/* a session that is not a log writer is still registered */
	    for (auto &pair : m->registry)
	      {
		binding_pin pin (pair.second.binding);
		if (pin.thread != NULL && css_is_log_writer (*pin.thread))
		  {
		    continue;
		  }
		left = true;
		if (pin.client_fd >= 0)
		  {
		    shutdown (pin.client_fd, SHUT_RDWR);
		  }
		if (pin.tran_index != NULL_TRAN_INDEX)
		  {
		    /* a session mid-request won't see the fd close until it
		     * returns to the wire; interrupt its transaction too */
		    (void) logtb_set_tran_index_interrupt (NULL, pin.tran_index, true);
		  }
		if (pin.thread != NULL)
		  {
		    /* and wake it from a wait, or a lock wait (css_stop_non_log_writer) */
		    css_stop_session_thread (*stopper, *pin.thread, THREAD_STOP_WORKERS_EXCEPT_LOGWR);
		  }
	      }
	    if (first)
	      {
	      }
	    else
	      {
	      }
	    if (!left)
	      {
		drained = true;
		break;
	      }
	    if (std::chrono::steady_clock::now () >= deadline)
	      {
		break;
	      }
	    (void) m->registry_cv.wait_for (lock, std::chrono::milliseconds (50));
	  }
      }

      if (!drained)
	{
	  /* a session has not left its request within the shutdown's wait.  The server does not go on shutting down
	   * under a running thread: as css_stop_all_workers () when its workers do not stop, it exits, and the
	   * restart's recovery rolls the session's transaction back. */
	  er_log_debug (ARG_FILE_LINE, "adoption: sessions still registered after %d s; could not stop all sessions\n",
			wait_secs);
	  unlink (m->socket_path.c_str ());
	  _exit (0);
	}

    }

    void
    stop_log_writers (void)
    {
      manager *m = adoption_Manager;
      if (m == NULL)
	{
	  return;
	}

      /* the log writers' phase of css_stop_all_workers () for the sessions
       * stop_sessions () left: each round wakes a thread suspended in LOGWR
       * (css_stop_log_writer), which sends what it has not sent of the log and
       * ends, until every session has signed off */
      THREAD_ENTRY *stopper = thread_get_thread_entry_info ();
      {
	std::unique_lock<std::mutex> lock (m->registry_mutex);
	while (!m->registry.empty ())
	  {
	    for (auto &pair : m->registry)
	      {
		binding_pin pin (pair.second.binding);
		if (pin.thread != NULL)
		  {
		    css_stop_session_thread (*stopper, *pin.thread, THREAD_STOP_LOGWR);
		  }
	      }
	    if (css_is_shutdown_timeout_expired ())
	      {
		/* as css_stop_all_workers () when a log writer does not stop */
		er_log_debug (ARG_FILE_LINE, "adoption: could not stop the sessions of log receivers\n");
		unlink (m->socket_path.c_str ());
		_exit (0);
	      }
	    (void) m->registry_cv.wait_for (lock, std::chrono::milliseconds (50));
	  }
      }

      /* a sign-off may still be inside the manager after its registry erase
       * (SESSION_END notify); don't free the manager under it (codex F2) */
      while (m->active_finishers.load () > 0)
	{
	  std::this_thread::sleep_for (std::chrono::milliseconds (10));
	}

      /* join the channel threads outside channels_mutex: a handler that is
       * still running (HELLO, an undone handoff's sign-off) takes it */
      std::unordered_map<std::uint64_t, std::shared_ptr<channel>> channels;
      {
	std::lock_guard<std::mutex> guard (m->channels_mutex);
	channels.swap (m->channels);
      }
      for (auto &pair : channels)
	{
	  if (pair.second->thread.joinable ())
	    {
	      pair.second->thread.join ();
	    }
	}
      channels.clear ();

      unlink (m->socket_path.c_str ());
      adoption_Manager = NULL;
      delete m;
    }

    void
    stop (void)
    {
      stop_sessions ();
      stop_log_writers ();
    }
  }				/* namespace adoption */
}				/* namespace cubconn */

#endif /* SERVER_MODE */
