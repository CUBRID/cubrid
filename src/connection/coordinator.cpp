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
 * coordinator.cpp
 */

#include <random>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <sys/epoll.h>

#include "resources.hpp"
#include "system_parameter.h"
#include "thread_manager.hpp"
#include "connection_pool.hpp"
#include "coordinator.hpp"
#include "connection_sr.h"
#if defined (ENABLE_CONTROLLER)
#include "filesys_temp.hpp"
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if 0
#define er_log_conn(...) er_log_debug (__VA_ARGS__)
#else
#define er_log_conn(...)
#endif

namespace cubconn::connection
{
  REGISTER_CONNECTION (coordinator, 1);

  coordinator::coordinator (pool *pool, std::shared_ptr<thread_watcher> watcher, std::size_t core,
			    std::uint32_t max_worker) :
    m_parent (pool),
    m_watcher (watcher),
    m_core (core),
    m_stop (false),
    m_queue (cubmem::heap_allocator<message> (shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE))),
    m_max_worker (max_worker),
    m_statistics (shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE), max_worker),
    m_contexts (shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE), max_worker,
		placement::connections (shmem_heap_id_unlimited (SHMEM_ID_CONN_TABLE))),
    m_streaks { 0, 0 }
  {
    std::size_t i;

#if defined (ENABLE_CONTROLLER)
    /* external controller */
    char controller_path[PATH_MAX];
    std::snprintf (controller_path, sizeof (controller_path), "%s/cub_server_%d_coordinator.sock",
		   filesys::temp_directory_path ().c_str (), (int) getpid ());
    if (!m_controller.open (controller_path, SOCK_NONBLOCK | SOCK_CLOEXEC))
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator: failed to attach controller: %s\n", strerror (errno));
	assert_release (false);
      }
    m_ctrlfd = m_controller.get_fd ();
#endif

    /* notifier */
    m_eventfd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);
    m_timerfd = timerfd_create (CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (m_eventfd < 0 || m_timerfd < 0)
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator: failed to create fd. %s\n", strerror (errno));
	assert_release (false);
      }

    if (!this->eventfd_register (m_eventfd) ||
	!this->eventfd_register (m_timerfd))
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator: failed to register fd\n");
	assert_release (false);
      }

#if defined (ENABLE_CONTROLLER)
    if (!this->eventfd_register (m_ctrlfd))
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator: failed to register fd\n");
	assert_release (false);
      }
#endif

    /* timer: eventfd_addtimer () takes the first base time from m_timens */
    m_timens = this->get_monotonic_ns ();
    for (i = 0; i < static_cast<std::size_t> (timer_type::TYPE_COUNT); i++)
      {
	m_timer_handler[i].valid = false;
	m_timer_handler[i].latency = timer_latency::NA;
	m_timer_handler[i].function = nullptr;
	m_timer_handler[i].last_time = 0;
      }
    if (!this->eventfd_addtimer (timer_type::STATISTICS, timer_latency::LOW_LATENCY,
				 std::bind (&coordinator::statistics_update, this)))
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator: failed to add timer\n");
	assert_release (false);
      }
    if (!this->eventfd_addtimer (timer_type::REBALANCING, timer_latency::MEDIUM_LATENCY,
				 std::bind (&coordinator::statistics_rebalancing, this)))
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator: failed to add timer\n");
	assert_release (false);
      }

    /* request queue */
    m_queue_size.store (0, std::memory_order_relaxed);

    /* connection statistics */
    for (i = 0; i < max_worker; i++)
      {
	m_statistics[i].m_core = 0;
	m_statistics[i].m_last_cpu_time = 0;

	m_statistics[i].m_last_updated = 0;

	/* this doesn't use much memory */
	m_contexts[i].reserve (256);
      }

    m_thread = std::thread (&coordinator::attach, this);
  }

  coordinator::~coordinator ()
  {
    if (m_thread.joinable ())
      {
	m_thread.join ();
      }
    ::close (m_eventfd);
    ::close (m_timerfd);
  }

  void coordinator::enqueue (message &&item)
  {
    m_queue.push (std::move (item));
    m_queue_size.fetch_add (1, std::memory_order_release);
  }

  bool coordinator::notify ()
  {
    std::uint64_t u;
    ssize_t bytes;

    u = 1;
    while (true)
      {
	bytes = ::write (m_eventfd, &u, sizeof (u));
	if (bytes == sizeof (u))
	  {
	    break;
	  }

	if (bytes == 0 || (bytes > 0 && static_cast<unsigned long> (bytes) < sizeof (u)))
	  {
	    return false;
	  }

	assert (bytes < 0);

	if (errno == EINTR)
	  {
	    continue;
	  }
	if (errno == EAGAIN)
	  {
	    break;
	  }
	return false;
      }

    return true;
  }

  uint64_t coordinator::get_monotonic_ns ()
  {
    struct timespec ts;

    if (clock_gettime (CLOCK_MONOTONIC, &ts) == -1)
      {
	er_log_conn (__FILE__, __LINE__, "clock_gettime (CLOCK_MONOTONIC) failed: %s\n", strerror (errno));
	return 0;
      }

    return (uint64_t) ts.tv_sec * 1000000000ULL + ts.tv_nsec;
  }

  bool coordinator::random_bit ()
  {
    static std::mt19937 gen (std::random_device { } ());
    static std::bernoulli_distribution d (0.5);

    return d (gen);
  }

  bool coordinator::transfer_connection (uint64_t id, int from, int to)
  {
    cubmem::vector<std::unique_ptr<worker>> &workers = m_parent->get_workers ();
    connection::worker::message request;

    assert (static_cast<std::size_t> (from) < m_max_worker);
    assert (static_cast<std::size_t> (to) < m_max_worker);
    assert (from != to);
    assert (id > 0);

    if (m_migrating.find (id) != m_migrating.end ())
      {
	/* already in flight */
	return false;
      }
    m_migrating.insert (id);

    assert (m_contexts[from].find (id) != m_contexts[from].end ());
    assert (m_contexts[to].find (id) == m_contexts[to].end ());

    auto stats = m_contexts[from].find (id);
    m_contexts[to].emplace (stats->first, stats->second);
    /* the stats in worker[from] are removed when the worker responds. */

    request.type = connection::worker::message_type::HANDOFF_CLIENT;
    request.id = stats->first;
    request.worker_ptr = workers[to].get ();
    request.worker_index = to;

    if (!workers[from]->enqueue_and_notify (cubconn::connection::worker::queue_type::LAZY, std::move (request)))
      {
	assert_release (false);
      }

    return true;
  }

  bool coordinator::statistics_update ()
  {
    this->handle_message_queue ();

    return true;
  }

  bool coordinator::statistics_rebalancing ()
  {
    placement::move move;

    move = placement::rebalance (m_contexts, m_migrating, m_streaks);
    if (move.id != 0)
      {
	this->transfer_connection (move.id, move.from, move.to);
      }

    return true;
  }

  void coordinator::statistics_print ()
  {
    placement::load load;
    double core;
    std::size_t i;

    core = 0;

    printf ("\033[2J\033[H");
    for (i = 0; i < m_max_worker; i++)
      {
	if (m_contexts[i].size () == 0)
	  {
	    continue;
	  }

	printf ("------ worker %d (%d) ------\n", static_cast<int> (i), static_cast<int> (m_contexts[i].size ()));

	core += m_statistics[i].m_core;

	load = placement::measure (m_contexts[i], m_migrating);
	printf ("ACTIVE: %0.2lf, CONNECTIONS: %d\n", static_cast<double> (load.active) / placement::SHARE_UNIT,
		static_cast<int> (load.count));
      }

    printf ("------ summary ------\n");
    printf ("WORKER COUNT         : %d\n", m_max_worker);
    printf ("CORE USAGE           : %0.4lf / %d\n", core, m_max_worker);
    printf ("CORE USAGE PER WORKER: %0.4lf\n\n", core / m_max_worker);
  }

  bool coordinator::eventfd_register (int fd)
  {
    if (!m_events.add_descriptor (fd, EPOLLET | EPOLLIN))
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator->eventfd_register: add_descriptor failed\n");

	return false;
      }

    return true;
  }

  bool coordinator::eventfd_clear (int fd)
  {
    ssize_t bytes;
    uint64_t u;

    /* read counter */
    while (true)
      {
	bytes = ::read (fd, &u, sizeof (u));
	if (bytes == sizeof (u))
	  {
	    break;
	  }

	if (bytes == 0 || (bytes > 0 && static_cast<unsigned long> (bytes) < sizeof (u)))
	  {
	    return false;
	  }

	assert (bytes < 0);

	if (errno == EINTR)
	  {
	    continue;
	  }
	if (errno == EAGAIN)
	  {
	    break;
	  }
	return false;
      }
    return true;
  }

  bool coordinator::eventfd_settimer (int fd, uint64_t sec, uint64_t nsec)
  {
    struct itimerspec its;

    memset (&its, 0, sizeof (its));
    its.it_value.tv_sec = sec;
    its.it_value.tv_nsec = nsec;
    its.it_interval.tv_sec = sec;
    its.it_interval.tv_nsec = nsec;

    if (timerfd_settime (fd, 0, &its, NULL) < 0)
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator->eventfd_settimer: %s\n", strerror (errno));
	return false;
      }

    return true;
  }

  bool coordinator::eventfd_settimer (int fd, timer_latency latency)
  {
    uint64_t sec, nsec;

    sec = static_cast<uint64_t> (latency) / static_cast<uint64_t> (1e9);
    nsec = static_cast<uint64_t> (latency) % static_cast<uint64_t> (1e9);
    if (eventfd_settimer (fd, sec, nsec))
      {
	return true;
      }
    return false;
  }

  bool coordinator::eventfd_starttimer ()
  {
    timer_latency min;
    std::size_t i;

    min = timer_latency::NA;
    for (i = 0; i < static_cast<std::size_t> (timer_type::TYPE_COUNT); i++)
      {
	if (m_timer_handler[i].valid)
	  {
	    if (min == timer_latency::NA || static_cast<uint64_t> (min) > static_cast<uint64_t> (m_timer_handler[i].latency))
	      {
		min = m_timer_handler[i].latency;
	      }
	  }
      }

    if (min != timer_latency::NA)
      {
	return this->eventfd_settimer (m_timerfd, min);
      }
    return this->eventfd_stoptimer ();
  }

  bool coordinator::eventfd_stoptimer ()
  {
    return eventfd_settimer (m_timerfd, 0, 0);
  }

  bool coordinator::eventfd_addtimer (timer_type type, timer_latency latency, std::function<bool ()> handle)
  {
    timer_latency min;
    std::size_t i;

    if (m_timer_handler[static_cast<std::size_t> (type)].valid)
      {
	return true;
      }

    m_timer_handler[static_cast<std::size_t> (type)].valid = true;
    m_timer_handler[static_cast<std::size_t> (type)].latency = latency;
    m_timer_handler[static_cast<std::size_t> (type)].function = handle;
    m_timer_handler[static_cast<std::size_t> (type)].last_time = this->m_timens;

    min = timer_latency::NA;
    for (i = 0; i < static_cast<std::size_t> (timer_type::TYPE_COUNT); i++)
      {
	if (m_timer_handler[i].valid)
	  {
	    if (min == timer_latency::NA || static_cast<uint64_t> (min) > static_cast<uint64_t> (m_timer_handler[i].latency))
	      {
		min = m_timer_handler[i].latency;
	      }
	  }
      }

    assert (min != timer_latency::NA);

    return this->eventfd_settimer (m_timerfd, min);
  }

  bool coordinator::eventfd_removetimer (timer_type type)
  {
    timer_latency min;
    std::size_t i;

    /* avoid resetting the timerfd unnecessarily */
    if (!m_timer_handler[static_cast<std::size_t> (type)].valid)
      {
	return true;
      }

    m_timer_handler[static_cast<std::size_t> (type)].valid = false;

    min = timer_latency::NA;
    for (i = 0; i < static_cast<std::size_t> (timer_type::TYPE_COUNT); i++)
      {
	if (m_timer_handler[i].valid)
	  {
	    if (min == timer_latency::NA || static_cast<uint64_t> (min) > static_cast<uint64_t> (m_timer_handler[i].latency))
	      {
		min = m_timer_handler[i].latency;
	      }
	  }
      }

    if (min != timer_latency::NA)
      {
	return this->eventfd_settimer (m_timerfd, min);
      }
    return this->eventfd_stoptimer ();
  }

  bool coordinator::handle_message_queue_start (message &item)
  {
    return true;
  }

  void coordinator::log_bad_alloc (const char *where) noexcept
  {
    constexpr uint64_t LOG_INTERVAL_NS = 1000000000ULL;
    if (m_last_bad_alloc_log_ns == 0 || m_timens < m_last_bad_alloc_log_ns
	|| (m_timens - m_last_bad_alloc_log_ns) >= LOG_INTERVAL_NS)
      {
	m_last_bad_alloc_log_ns = m_timens;
	er_log_conn (__FILE__, __LINE__, "connection::coordinator: std::bad_alloc in %s\n", where);
      }
  }

  bool coordinator::handle_message_queue_new_client (message &item)
  {
    static uint64_t id = 1;

    cubmem::vector<std::unique_ptr<worker>> &workers = m_parent->get_workers ();
    connection::worker::message request;
    std::size_t worker;
    context *ctx;
    uint64_t new_id;

    ctx = m_parent->claim_context ();
    if (!ctx)
      {
	/* failed to allocate the resources */
	css_prepare_shutdown_conn (item.conn);
	css_free_conn (item.conn);

	/* just ignore */
	return true;
      }

    worker = placement::choose_worker (m_contexts, m_migrating);
    new_id = id;

    assert (m_contexts[worker].find (new_id) == m_contexts[worker].end ());

    try
      {
	m_contexts[worker].emplace (new_id, placement::activity { });
      }
    catch (const std::bad_alloc &)
      {
	m_parent->retire_context (ctx);
	throw;
      }

    request.type = connection::worker::message_type::NEW_CLIENT;
    request.ctx = ctx;
    request.ctx->m_worker = worker;
    request.ctx->m_id = new_id;
    request.conn = item.conn;

    try
      {
	if (!workers[worker]->enqueue_and_notify (cubconn::connection::worker::queue_type::IMMEDIATE, std::move (request)))
	  {
	    assert_release (false);
	  }
      }
    catch (const std::bad_alloc &)
      {
	m_contexts[worker].erase (new_id);
	m_parent->retire_context (ctx);
	throw;
      }
    id++;

    return true;
  }

  bool coordinator::handle_message_queue_return_to_pool (message &item)
  {
    std::size_t i;

    for (context *ctx : item.resource)
      {
	/* remove all stats with id as m_id */
	for (i = 0; i < m_max_worker; i++)
	  {
	    m_contexts[i].erase (ctx->m_id);
	  }

	/* release the conneciton */
	css_free_conn (ctx->m_conn);
	m_parent->retire_context (ctx);
      }

    return true;
  }

  bool coordinator::handle_message_queue_handoff_reply (message &item)
  {
    assert (static_cast<std::size_t> (item.from) < m_max_worker);
    assert (static_cast<std::size_t> (item.to) < m_max_worker);
    assert (item.id > 0);
    assert (m_migrating.find (item.id) != m_migrating.end ());

    /* remove from in flight list */
    m_migrating.erase (item.id);

    if (m_contexts[item.from].find (item.id) == m_contexts[item.from].end () &&
	m_contexts[item.to].find (item.id) == m_contexts[item.to].end ())
      {
	/* this stats has already been cleard in return_to_pool routine */

	return true;
      }

    if (!item.transferred)
      {
	goto not_transferred;
      }

    assert (m_contexts[item.from].find (item.id) != m_contexts[item.from].end ());

    m_contexts[item.from].erase (item.id);

    return true;

not_transferred:
    assert (m_contexts[item.to].find (item.id) != m_contexts[item.to].end ());

    /* revert */
    m_contexts[item.to].erase (item.id);

    return true;
  }

  bool coordinator::handle_message_queue_statistics (message &item)
  {
    std::size_t index;
    uint64_t delta;

    index = item.statistics.worker.first;
    delta = item.statistics.time_ns - m_statistics[index].m_last_updated;

    /* update stats */
    m_statistics[index].m_core = static_cast <double> (item.statistics.cpu_time_ns - m_statistics[index].m_last_cpu_time) /
				 delta;

    for (auto &stats : item.statistics.contexts)
      {
	auto it = m_contexts[index].find (stats.first);

	assert (it != m_contexts[index].end ());
	if (it != m_contexts[index].end ())
	  {
	    placement::record_tick (it->second, stats.second.get (statistics::context::LAST_ACTIVE_NS),
				    m_statistics[index].m_last_updated);
	  }
      }

    m_statistics[index].m_last_cpu_time = item.statistics.cpu_time_ns;
    m_statistics[index].m_last_updated = item.statistics.time_ns;

    return true;
  }

  bool coordinator::handle_message_queue_shutdown (message &item)
  {
    m_stop = true;

    return true;
  }

  bool coordinator::handle_message_queue ()
  {
    static constexpr std::array<
    bool (coordinator::*) (message &), static_cast<std::size_t> (message_type::TYPE_COUNT)
    > handler =
    {
      /* START		*/ &coordinator::handle_message_queue_start,
      /* NEW_CLIENT	*/ &coordinator::handle_message_queue_new_client,
      /* RETURN_TO_POOL */ &coordinator::handle_message_queue_return_to_pool,
      /* HANDOFF_REPLY	*/ &coordinator::handle_message_queue_handoff_reply,
      /* STATISTICS	*/ &coordinator::handle_message_queue_statistics,
      /* SHUTDOWN	*/ &coordinator::handle_message_queue_shutdown
    };
    message request;
    uint64_t size, i;

    static_assert (static_cast<int> (message_type::START) == 0, "message_type must start at 0");
    static_assert (static_cast<int> (message_type::TYPE_COUNT) == handler.size (), "handler table size must match");
    static_assert (static_cast<int> (message_type::TYPE_COUNT) == 6, "this must be modified");

    if (m_pending_retry.has_value ())
      {
	try
	  {
	    if (! (this->*handler[static_cast <std::size_t> (m_pending_retry->type)]) (*m_pending_retry))
	      {
		m_pending_retry.reset ();
		return false;
	      }
	    m_pending_retry.reset ();
	  }
	catch (const std::bad_alloc &)
	  {
	    this->log_bad_alloc ("pending_retry");
	    m_retry_pending = true;
	  }
      }

    i = 0;
    size = m_queue_size.exchange (0, std::memory_order_acquire);
    while (i++ < size && m_queue.try_pop (request))
      {
	if (! (message_type::START <= request.type && message_type::TYPE_COUNT > request.type))
	  {
	    er_log_conn (__FILE__, __LINE__,
			 "connection::coordinator->handle_message_queue: received unknown event from eventfd\n");
	    assert_release (false);
	    continue;
	  }
	try
	  {
	    if (! (this->*handler[static_cast <std::size_t> (request.type)]) (request))
	      {
		return false;
	      }
	  }
	catch (const std::bad_alloc &)
	  {
	    this->log_bad_alloc ("message_queue");
	    m_retry_pending = true;
	    try
	      {
		this->enqueue (std::move (request));
	      }
	    catch (const std::bad_alloc &)
	      {
		if (!m_pending_retry.has_value ())
		  {
		    m_pending_retry.emplace (std::move (request));
		  }
		else if (request.type == message_type::NEW_CLIENT && request.conn != nullptr)
		  {
		    css_prepare_shutdown_conn (request.conn);
		    css_free_conn (request.conn);
		  }
	      }
	  }
      }

    return true;
  }

#if defined (ENABLE_CONTROLLER)
  bool coordinator::handle_controller_request (control_recv &rx, control_send &tx)
  {
    const char *name_table[] =
    {
      "SHOW STATS",
      "CLIENT MOVE",
      "OK",
      "NOK"
    };

    static_assert (static_cast<int> (control_type::TYPE_COUNT) == sizeof (name_table) / sizeof (name_table[0]));

    printf ("\033[2J\033[H");
    printf ("controller\n");
    printf ("  type: %s\n", name_table[static_cast<std::size_t> (rx.type)]);
    printf ("  from: %d\n", rx.from);
    printf ("  to: %d\n", rx.to);
    printf ("  id: %d\n\n", rx.id);

    switch (rx.type)
      {
      case control_type::SHOW_STATS:
	this->statistics_print ();
	tx.type = control_type::OK;
	break;

      case control_type::CLIENT_MOVE:
	this->transfer_connection (rx.id, rx.from, rx.to);
	tx.type = control_type::OK;
	break;

      default:
	tx.type = control_type::NOK;
	break;
      }

    return true;
  }

  bool coordinator::handle_controller ()
  {
    sockaddr_un peer;
    socklen_t peerlen;
    control_recv rx;
    control_send tx;
    result status;

    while (true)
      {
	status = m_controller.recv (rx, peer, peerlen);
	if (status == result::Pending)
	  {
	    break;
	  }
	if (status == result::Error)
	  {
	    return false;
	  }

	assert (status == result::Ok);

	if (!this->handle_controller_request (rx, tx))
	  {
	    return false;
	  }

	m_controller.send (tx, peer, peerlen);
      }

    return true;
  }
#endif

  void coordinator::initialize ()
  {
    /* watch me */
    m_watcher->mtx.lock ();
    m_watcher->active++;
    m_watcher->mtx.unlock ();

    /* set name */
    pthread_setname_np (pthread_self (), "coordinator");

    if (prm_get_bool_value (PRM_ID_HARDWARE_AFFINITY))
      {
	/* pin the current thread to the core */
	os::resources::cpu::setaffinity (m_core);
      }

    /* entry */
    m_entry = cubthread::get_manager ()->claim_entry ();
    if (m_entry == nullptr)
      {
	er_log_conn (__FILE__, __LINE__, "connection::coordinator->initialize: claim_entry failed\n");
	assert_release (false);
      }
    m_entry->register_id ();
    m_entry->type = TT_SERVER;
    m_entry->tran_index = -1;
    m_entry->m_status = cubthread::entry::status::TS_RUN;
    m_entry->shutdown = false;

    m_entry->get_error_context ().register_thread_local ();

    m_parent->lock_resource ();
  }

  void coordinator::finalize ()
  {
    m_parent->release_resource ();

    m_entry->unregister_id ();
    cubthread::get_manager ()->retire_entry (*m_entry);

    /* remove the watcher */
    m_watcher->mtx.lock ();
    m_watcher->active--;
    m_watcher->mtx.unlock ();

    m_watcher->cv.notify_one ();
  }

  void coordinator::finalize_resources ()
  {
    auto release_message = [this] (message &request)
    {
      switch (request.type)
	{
	case message_type::NEW_CLIENT:
	  css_free_conn (request.conn);
	  break;

	case message_type::RETURN_TO_POOL:
	  handle_message_queue_return_to_pool (request);
	  break;

	case message_type::START:
	case message_type::HANDOFF_REPLY:
	case message_type::STATISTICS:
	case message_type::SHUTDOWN:
	case message_type::TYPE_COUNT:
	  break;
	}
    };

    if (m_pending_retry.has_value ())
      {
	release_message (*m_pending_retry);
	m_pending_retry.reset ();
      }

    message request;
    while (m_queue.try_pop (request))
      {
	release_message (request);
      }
  }

  bool coordinator::run ()
  {
    std::array<epoll_event, 4> events;
    int nfds, i, j;

    while (!m_stop)
      {
	int wait_ms = (m_retry_pending || m_pending_retry.has_value ()) ? 100 : TIMEOUT_INFINITE;
	nfds = m_events.wait (events.data (), events.size (), wait_ms);
	if (nfds < 0)
	  {
	    if (errno == EINTR)
	      {
		continue;
	      }
	    er_log_conn (__FILE__, __LINE__, "connection::coordinator->run: m_events->wait failed: %s", strerror (errno));
	    assert_release (false);
	    continue;
	  }

	/* criterion time to use during this loop */
	m_timens = this->get_monotonic_ns ();
	bool handled_queue = false;

	for (i = 0; i < nfds; i++)
	  {
	    assert (events[i].data.fd > 0);

	    try
	      {
		if (events[i].events & EPOLLIN)
		  {
		    if (events[i].data.fd == m_eventfd)
		      {
			/* a failed read costs at most a spurious wake-up; stopping leaves new connections unassigned */
			if (!this->eventfd_clear (m_eventfd))
			  {
			    _er_log_debug (ARG_FILE_LINE, "connection coordinator: failed to read the eventfd: %s\n",
					   strerror (errno));
			  }
			handled_queue = true;
			this->handle_message_queue ();
		      }
		    else if (events[i].data.fd == m_timerfd)
		      {
			for (j = 0; j < static_cast<int> (timer_type::TYPE_COUNT); j++)
			  {
			    if (!m_timer_handler[j].valid)
			      {
				continue;
			      }

			    if (m_timens - m_timer_handler[j].last_time > static_cast<uint64_t> (m_timer_handler[j].latency))
			      {
				try
				  {
				    if (!m_timer_handler[j].function ())
				      {
					return false;
				      }

				    m_timer_handler[j].last_time = m_timens;
				  }
				catch (const std::bad_alloc &)
				  {
				    this->log_bad_alloc ("timer");
				  }
			      }
			  }

			if (!this->eventfd_clear (m_timerfd))
			  {
			    _er_log_debug (ARG_FILE_LINE, "connection coordinator: failed to read the timerfd: %s\n",
					   strerror (errno));
			  }
		      }
#if defined (ENABLE_CONTROLLER)
		    else if (events[i].data.fd == m_ctrlfd)
		      {
			this->handle_controller ();
		      }
#endif
		  }
	      }
	    catch (const std::bad_alloc &)
	      {
		this->log_bad_alloc ("event");
	      }
	  }

	if (!handled_queue && (m_retry_pending || m_pending_retry.has_value ()))
	  {
	    m_retry_pending = false;
	    try
	      {
		this->handle_message_queue ();
	      }
	    catch (const std::bad_alloc &)
	      {
		this->log_bad_alloc ("retry_queue");
		m_retry_pending = true;
	      }
	  }
      }

    return true;
  }

  void coordinator::attach ()
  {
    this->initialize ();
    this->run ();
    this->finalize ();
  }
}
