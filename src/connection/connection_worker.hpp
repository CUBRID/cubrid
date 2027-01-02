/*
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
 * connection_worker.hpp
 */

#ifndef _CONNECTION_WORKER_HPP_
#define _CONNECTION_WORKER_HPP_

#include "memory_segment.h"
#include "memory_private_allocator.hpp"

#include <atomic>
#include <thread>
#include <array>
#include <tuple>
#include <functional>
#include <unordered_set>
#include <unordered_map>
#include <condition_variable>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/epoll.h>

#include "tbb/concurrent_queue.h"
#include "connection_defs.h"
#include "connection_context.hpp"
#include "connection_statistics.hpp"
#include "receiver.hpp"
#include "transmitter.hpp"
#include "epoll.hpp"

namespace cubconn::connection
{
  class pool;
  class coordinator;

  class worker
  {
    private:
      enum class status
      {
	READY,
	RUNNING,
	TERMINATING
      };

      enum class timer_type : uint32_t
      {
	NA,
	STATISTICS,
	QUEUE,
	HA,

	TYPE_COUNT
      };

      enum class timer_latency : uint64_t
      {
	NA = 0, /* off */
	LOW_LATENCY = static_cast<uint64_t> (1 * 1e6), /* 1 msec */
	MEDIUM_LATENCY = static_cast<uint64_t> (1 * 1e9), /* 1 sec */
	HIGH_LATENCY = static_cast<uint64_t> (2 * 1e9) /* 2 sec */
      };

      struct timer_handle
      {
	bool valid;
	timer_latency latency;
	std::function<bool ()> function;
	uint64_t last_time;
      };

      struct exhausted_context
      {
	bool prepared;
	uint32_t events;
	context *ctx;
      };

    public:
      static constexpr std::size_t MAX_DIRECT_PACKET_COUNT = 8;

      enum class queue_type : uint8_t
      {
	IMMEDIATE,
	LAZY,

	TYPE_COUNT
      };

      enum class message_type
      {
	/* WORKER */

	START,

	SHUTDOWN,

	/* CLIENT */

	NEW_CLIENT,
	HANDOFF_CLIENT, /* lazy queue */
	TAKEOVER_CLIENT,
	SHUTDOWN_CLIENT, /* lazy queue */
	RELEASE_PACKET,

	TYPE_COUNT
      };

      struct message
      {
	public:
	  message () :
	    id (0),
	    ctx (nullptr),
	    conn (nullptr),
	    packet (nullptr),
	    worker_ptr (nullptr),
	    worker_index (-1),
	    ignore (ignore_level::DONT_IGNORE),
	    retry (false),
	    waiter_handle (nullptr)
	  {
	  }
	  ~message () = default;

	  message (const message &) = delete;
	  message &operator= (const message &) = delete;

	  message (message &&) noexcept = default;
	  message &operator= (message &&) noexcept = default;

	  message_type type;

	  uint64_t id;
	  context *ctx;
	  css_conn_entry *conn;

	  /* the members below are used to deliver a target data */
	  /* each comment is a message_type using that member */

	  /* RELEASE_PACKET */
	  std::byte *packet;

	  /* HANDOFF_CLIENT */
	  worker *worker_ptr;
	  int worker_index;

	  /* SHUTDOWN_CLIENT */
	  ignore_level ignore;
	  bool retry;

	  /* waiter handle (implemented only for START, SHUTDOWN_CLIENT) */
	  /* START	     */
	  /* SHUTDOWN_CLIENT */
	  std::shared_ptr<message_blocker> waiter_handle;

	  /* debug purpose */
#if !defined (NDEBUG)
	  uint64_t message_id;
#endif
      };

    public:
      worker (pool *pool, std::shared_ptr<coordinator> coord, std::shared_ptr<thread_watcher> watcher, std::size_t core,
	      std::size_t index);
      ~worker ();

      void initialize ();

      void finalize ();
      void finalize_resources ();

      bool run ();

      void attach ();

      /* may_wait_for_room: wait up to send_queue_room_wait_msecs for room before closing the connection. Only the
       * callback channel passes true; other senders can still meet a queue it filled, and close at once. */
      static unsigned int send_packet (css_conn_entry *conn, const cubbase::span<std::byte> *packet,
				       std::size_t packet_count, const bool *retain_packet,
				       std::function<void ()> &&deleter, int wait_time,
				       bool may_wait_for_room = false);

      static bool eager_poll_and_receive (css_conn_entry &conn, cubthread::entry *entry, int window_ms, int &count_out,
					  context *&ctx_out);
      static void eager_finish (context *ctx);

      /* used for control from other threads; nothing else wakes the worker for the message */
      bool enqueue_and_notify (queue_type type, message &&item, std::function<void ()> func = nullptr,
			       int wait_time = 0 /* no wait */);

    private:
      /* only a close retry enqueues without notify (): the QUEUE timer wakes the worker for it */
      void enqueue (queue_type type, message &&item);
      bool notify ();

      /* connection pool */
      pool *m_parent;
      std::shared_ptr<coordinator> m_coordinator;
      std::shared_ptr<thread_watcher> m_watcher;

      /* thread handle */
      std::thread m_thread;
      std::size_t m_core;
      status m_status;
      bool m_stop;

      cubthread::entry *m_entry;
      cubmem::unordered_set<context *> m_context { shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE) };

      std::size_t m_index;

      /* eventfds */
      cubsocket::epoll m_events;
      /* event based */
      int m_eventfd;
      /* timer based */
      int m_timerfd;
      uint64_t m_timens;

      /* dummy contexts registered to epoll for m_eventfd and m_timerfd.
       * they are owned by this worker and are NOT tracked in m_context.
       * their m_conn does not point to a real connection entry. see eventfd_register ().
       */
      context *m_eventfd_contexts[2] = { };

      /* index is a type of timer handle block */
      std::array<timer_handle, static_cast<std::size_t> (timer_type::TYPE_COUNT)> m_timer_handler;

      /* true while an eventfd notification is pending or being handled */
      std::atomic<bool> m_notified;

      /* this is a multi-producer single-consumer queue, so */
      /* data can be put into the queue from anywhere, but  */
      /* consumption must happen from only one thread.	    */
      /* shortcut: tbb::concurrent_queue stays broken when the OS itself gives no memory, as before;
       * an intrusive queue whose push allocates nothing removes this. */
      using message_queue = tbb::concurrent_queue<message, cubmem::heap_allocator<message>>;
      message_queue m_queue[static_cast<std::size_t> (queue_type::TYPE_COUNT)];
      /* use a counter to ensure that the handler only processes	*/
      /* requests currently in the queue. this is essential to prevent	*/
      /* starvation.							*/
      std::atomic<uint64_t> m_queue_size[static_cast<std::size_t> (queue_type::TYPE_COUNT)];

      cubmem::vector<context *> m_removed_context { shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE) };

      /* limiter */
      size_t m_recv_budget;
      size_t m_send_budget;
      cubmem::unordered_map<uint64_t, exhausted_context> m_exhausted { shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE) };

      /* statistics */
      statistics::metrics<statistics::worker> m_stats;
      uint64_t m_last_bad_alloc_log_ns = 0;

      /* --------------------------------------------------------------------------- */
      /* utility								     */
      /* --------------------------------------------------------------------------- */
      uint64_t get_time_ns (clockid_t type);
      void log_bad_alloc (const char *where) noexcept;
      void close_on_bad_alloc (context *ctx) noexcept;

      void push_task_into_worker_pool (context *ctx);
      void purge_stale_contexts ();
      void wakeup_blocked_worker (std::shared_ptr<message_blocker> handle);
      bool register_connection (const message &item, int flags);
      void close_failed_takeover (context *ctx);

      /* --------------------------------------------------------------------------- */
      /* close connection							     */
      /* --------------------------------------------------------------------------- */
      bool requires_client_info (context *ctx);
      bool is_registering_client (context *ctx);

      bool must_defer_close_for_eager_receiver (context *ctx);
      bool has_remaining_tasks (context *ctx);

      std::pair<int, int> start_connection_close (context *ctx);
      void end_connection_close ();
      bool retry_connection_close (context *ctx, bool is_retry, std::shared_ptr<message_blocker> handle);

      bool handle_connection_close (context *ctx, bool is_retry = false, std::shared_ptr<message_blocker> handle = nullptr);

      /* --------------------------------------------------------------------------- */
      /* statistics								     */
      /* --------------------------------------------------------------------------- */
      bool statistics_metrics_to_coordinator ();

      /* --------------------------------------------------------------------------- */
      /* HA									     */
      /* --------------------------------------------------------------------------- */
      bool ha_close_all_connections ();

      /* --------------------------------------------------------------------------- */
      /* event fd								     */
      /* --------------------------------------------------------------------------- */
      bool eventfd_register (int fd);
      bool eventfd_clear (int fd);

      bool eventfd_settimer (int fd, uint64_t sec, uint64_t nsec) noexcept;
      bool eventfd_settimer (int fd, timer_latency latency) noexcept;

      bool eventfd_stoptimer ();
      bool eventfd_addtimer (timer_type type, timer_latency latency, std::function<bool ()> handle);
      bool eventfd_arm_queue_timer () noexcept;
      bool eventfd_removetimer (timer_type type);

      bool eventfd_handler (bool *eventfds);

      /* --------------------------------------------------------------------------- */
      /* message queue based interface						     */
      /* --------------------------------------------------------------------------- */
      bool validate_message_generation (const message &item, context *ctx) const;
      bool forward_message_to_successor (queue_type type, message &item, context *ctx);

      void handle_message_queue_release_packet (message &item);

      void handle_message_queue_new_client (message &item);
      void handle_message_queue_handoff_client (message &item);
      void handle_message_queue_takeover_client (message &item);
      void handle_message_queue_shutdown_client (message &item);

      void handle_message_queue_start (message &item);
      void handle_message_queue_shutdown (message &item);

      void handle_message_queue_by_index (queue_type type);
      void handle_message_queue ();

      /* --------------------------------------------------------------------------- */
      /* error									     */
      /* --------------------------------------------------------------------------- */
      void handle_hangup_or_error (context *ctx, bool err);

      /* --------------------------------------------------------------------------- */
      /* reception								     */
      /* --------------------------------------------------------------------------- */
      /* error */
      result handle_error_packet (context *ctx, cubbase::span<std::byte> &packet);

      /* data */
      result handle_data_packet (context *ctx, cubbase::span<std::byte> &packet);

      /* header */
      result handle_command_header_packet (context *ctx, cubbase::span<std::byte> &packet);
      result handle_header_packet (context *ctx, cubbase::span<std::byte> &packet);

      /* reception */
      /* handle_packet () also runs on the eager receiver through eager_drain (), so it and
       * everything it calls must not touch worker-private state (m_stats, m_exhausted, m_entry,
       * m_context, m_events, the message queues) or the connection-close path */
      result handle_packet (context *ctx, cubbase::span<std::byte> &packet);
      result handle_reception (context *ctx, bool in_exhausted);

      /* worker: claim the socket before receiving from it */
      bool claim_reading (context *ctx);
      void release_reading (context *ctx);
      result receive_if_free (context *ctx, bool in_exhausted);

      /* eager receiver: claim, drain and release the socket, in eager_poll_and_receive () */
      static context *eager_claim (css_conn_entry &conn, cubthread::entry *entry, worker *&owner_out, SOCKET &fd_out);
      result eager_drain (context *ctx, cubthread::entry *entry, statistics::metrics<statistics::context> &recv_stats,
			  int &count_out, bool &more_data_out);
      void eager_abort (context *ctx);
      void eager_flush_counted_to_pool (context *ctx);
      static void eager_release (css_conn_entry &conn, cubthread::entry *entry, context *ctx,
				 statistics::metrics<statistics::context> &recv_stats);
      static uint32_t eager_epoll_flags (context *ctx, bool with_epollin);

      /* --------------------------------------------------------------------------- */
      /* transmission								     */
      /* --------------------------------------------------------------------------- */
      result handle_transmission (context *ctx, bool in_exhausted);

      /* --------------------------------------------------------------------------- */
      /* exhausted								     */
      /* --------------------------------------------------------------------------- */
      void handle_exhausted_add_context (context *ctx, uint32_t event);
      bool handle_exhausted ();
  };
}

#endif
