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
 * coordinator.hpp
 */

#ifndef _COORDINATOR_HPP_
#define _COORDINATOR_HPP_

#include "memory_segment.h"
#include "memory_private_allocator.hpp"

#include <thread>
#include <optional>
#include <vector>
#include <utility>
#include <unordered_set>

#include "tbb/concurrent_queue.h"
#include "epoll.hpp"
#include "connection_context.hpp"
#include "placement.hpp"
#if defined (ENABLE_CONTROLLER)
#include "controller.hpp"
#endif

namespace cubconn::connection
{
  class pool;

  class coordinator
  {
    private:
      struct worker_statistics
      {
	/* resource */
	double m_core;
	uint64_t m_last_cpu_time;

	/* immediate */
	uint64_t m_last_updated;
      };

      enum class timer_latency : uint64_t
      {
	NA = 0, /* off */
	LOW_LATENCY = static_cast<uint64_t> (1 * 1e9), /* 1 sec */
	MEDIUM_LATENCY = static_cast<uint64_t> (5 * 1e9) /* 5 sec */
      };

      enum class timer_type : uint32_t
      {
	NA,
	STATISTICS,
	REBALANCING,

	TYPE_COUNT
      };

      struct timer_handle
      {
	bool valid;
	timer_latency latency;
	std::function<bool ()> function;
	uint64_t last_time;
      };

#if defined (ENABLE_CONTROLLER)
      /* utils */
      enum class control_type : uint32_t
      {
	/* RECV */
	SHOW_STATS,

	CLIENT_MOVE,

	/* SEND */
	OK,
	NOK,

	TYPE_COUNT
      };

      struct control_recv
      {
	control_type type;
	int from;
	int to;
	int id;
      };

      struct control_send
      {
	control_type type;
      };
#endif

    public:
      enum class message_type
      {
	START,

	NEW_CLIENT,
	RETURN_TO_POOL,

	HANDOFF_REPLY,

	STATISTICS,

	SHUTDOWN,

	TYPE_COUNT
      };

      struct message
      {
	public:
	  message () = default;
	  ~message () = default;

	  message (const message &) = delete;
	  message &operator= (const message &) = delete;

	  message (message &&) noexcept = default;
	  message &operator= (message &&) noexcept = default;

	  message_type type;

	  /* NEW_CLIENT */
	  css_conn_entry *conn;

	  /* RETURN_TO_POOL */
	  cubmem::vector<context *> resource { shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE) };

	  /* HANDOFF_REPLY */
	  bool transferred;
	  int from;
	  int to;
	  uint64_t id;

	  /* STATISTICS */
	  struct
	  {
	    uint64_t cpu_time_ns;
	    uint64_t time_ns;
	    std::pair<std::size_t, statistics::metrics<statistics::worker>> worker;
	    using ctx_metric_pair = std::pair<uint64_t, statistics::metrics<statistics::context>>;
	    cubmem::vector<ctx_metric_pair> contexts { shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE) };
	  } statistics;
      };

    public:
      coordinator (pool *pool, std::shared_ptr<thread_watcher> watcher, std::size_t core, std::uint32_t max_worker);
      ~coordinator ();

      void initialize ();

      void finalize ();
      void finalize_resources ();

      bool run ();

      void attach ();

      /* used for control from other threads */
      void enqueue (message &&item);
      bool notify ();

    private:
      /* connection pool */
      pool *m_parent;
      std::shared_ptr<thread_watcher> m_watcher;

      /* thread handle */
      std::thread m_thread;
      std::size_t m_core;
      bool m_stop;

      cubthread::entry *m_entry;

      /* eventfds */
      cubsocket::epoll m_events;
      /* event based */
      int m_eventfd;
      /* timer based */
      int m_timerfd;
      uint64_t m_timens;
      std::array<timer_handle, static_cast<std::size_t> (timer_type::TYPE_COUNT)> m_timer_handler;

#if defined (ENABLE_CONTROLLER)
      /* controller */
      controller<control_recv, control_send> m_controller;
      int m_ctrlfd;
#endif

      /* this is a multi-producer single-consumer queue, so */
      /* data can be put into the queue from anywhere, but  */
      /* consumption must happen from only one thread.	    */
      /* shortcut: tbb::concurrent_queue stays broken when the OS itself gives no memory, as before;
       * an intrusive queue whose push allocates nothing removes this. */
      using message_queue = tbb::concurrent_queue<message, cubmem::heap_allocator<message>>;
      message_queue m_queue;
      /* use a counter to ensure that the handler only processes	*/
      /* requests currently in the queue. this is essential to prevent	*/
      /* starvation.							*/
      std::atomic<uint64_t> m_queue_size;

      /* workers */
      std::uint32_t m_max_worker;

      /* rebalancing, in flight client id set (hand-off - take over) */
      cubmem::unordered_set<uint64_t> m_migrating { shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE) };

      /* statistics */
      cubmem::vector<worker_statistics> m_statistics;

      /* placement: each worker's connections, including one in flight from or to it */
      cubmem::vector<placement::connections> m_contexts;
      placement::streaks m_streaks;
      uint64_t m_last_bad_alloc_log_ns = 0;
      std::optional<message> m_pending_retry;
      bool m_retry_pending = false;

      /* --------------------------------------------------------------------------- */
      /* utility								     */
      /* --------------------------------------------------------------------------- */
      uint64_t get_monotonic_ns ();
      bool random_bit ();
      void log_bad_alloc (const char *where) noexcept;

      /* --------------------------------------------------------------------------- */
      /* transfer								     */
      /* --------------------------------------------------------------------------- */
      bool transfer_connection (uint64_t id, int from, int to);

      /* --------------------------------------------------------------------------- */
      /* statistics								     */
      /* --------------------------------------------------------------------------- */
      bool statistics_update ();

      bool statistics_rebalancing ();

      void statistics_print ();

      /* --------------------------------------------------------------------------- */
      /* event fd								     */
      /* --------------------------------------------------------------------------- */
      bool eventfd_register (int fd);
      bool eventfd_clear (int fd);

      bool eventfd_settimer (int fd, uint64_t sec, uint64_t nsec);
      bool eventfd_settimer (int fd, timer_latency latency);

      bool eventfd_starttimer ();
      bool eventfd_stoptimer ();
      bool eventfd_addtimer (timer_type type, timer_latency latency, std::function<bool ()> handle);
      bool eventfd_removetimer (timer_type type);

      /* --------------------------------------------------------------------------- */
      /* message queue based interface						     */
      /* --------------------------------------------------------------------------- */
      bool handle_message_queue_start (message &item);

      bool handle_message_queue_new_client (message &item);
      bool handle_message_queue_return_to_pool (message &item);
      bool handle_message_queue_handoff_reply (message &item);

      bool handle_message_queue_statistics (message &item);

      bool handle_message_queue_shutdown (message &item);

      bool handle_message_queue ();

#if defined (ENABLE_CONTROLLER)
      /* --------------------------------------------------------------------------- */
      /* controller								     */
      /* --------------------------------------------------------------------------- */
      bool handle_controller_request (control_recv &rx, control_send &tx);
      bool handle_controller ();
#endif
  };
}

#endif
