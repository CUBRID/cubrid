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
 * concurrency_slot.cpp
 */

#include "concurrency_slot.hpp"
#include "connection_globals.h"
#include "thread_manager.hpp"
#include "server_support.h"
#include "system_parameter.h"
#include "error_manager.h"

#include <algorithm>
#include <utility>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubthread
{
  //////////////////////////////////////////////////////////////////////////
  // concurrency_slot_subscriber
  //////////////////////////////////////////////////////////////////////////

  concurrency_slot_subscriber::concurrency_slot_subscriber (concurrency_slot_publisher *pub)
    : m_publisher (pub)
    , m_identifier (nullptr)
  {
  }

  concurrency_slot_subscriber::~concurrency_slot_subscriber ()
  {
    deactivate ();
  }

  void
  concurrency_slot_subscriber::activate (void *identifier)
  {
    m_identifier = identifier;
    m_publisher->subscribe (identifier, this);
  }

  void
  concurrency_slot_subscriber::deactivate ()
  {
    if (m_identifier)
      {
	m_publisher->unsubscribe (m_identifier, this);
	m_identifier = nullptr;
      }
  }

  //////////////////////////////////////////////////////////////////////////
  // concurrency_slot_publisher
  //////////////////////////////////////////////////////////////////////////

  concurrency_slot_publisher::concurrency_slot_publisher ()
  {
  }

  concurrency_slot_publisher::~concurrency_slot_publisher ()
  {
  }

  void
  concurrency_slot_publisher::subscribe (void *identifier, concurrency_slot_subscriber *sub)
  {
    std::lock_guard<std::mutex> lock (m_mutex);

    auto &subs = m_subscribers.emplace (identifier, std::vector<concurrency_slot_subscriber *> ()).first->second;
    if (std::find (subs.begin (), subs.end (), sub) == subs.end ())
      {
	subs.push_back (sub);
      }
    else
      {
	assert_release (false);
      }
  }

  void
  concurrency_slot_publisher::unsubscribe (void *identifier, concurrency_slot_subscriber *sub)
  {
    std::lock_guard<std::mutex> lock (m_mutex);

    auto map_it = m_subscribers.find (identifier);
    if (map_it != m_subscribers.end ())
      {
	auto &subs = map_it->second;
	auto it = std::find (subs.begin (), subs.end (), sub);
	if (it != subs.end ())
	  {
	    subs.erase (it);
	    if (subs.empty ())
	      {
		m_subscribers.erase (identifier);
	      }
	    return;
	  }
      }

    assert_release (false);
  }

  //////////////////////////////////////////////////////////////////////////
  // concurrency_slot
  //////////////////////////////////////////////////////////////////////////

  concurrency_slot::concurrency_slot (concurrency_slot_pool *owner_pool)
    : m_owner_pool (owner_pool)
    , m_holder_pool (nullptr)
    , m_wait (false)
    , m_steal_on_demand (false)
    , m_wait_since ()
    , m_next_free (nullptr)
  {
  }

  concurrency_slot::~concurrency_slot ()
  {
  }

  void concurrency_slot::reset ()
  {
    m_holder_pool = nullptr;
    m_wait = false;
    m_steal_on_demand = false;
  }

  concurrency_slot_pool *
  concurrency_slot::get_owner_pool ()
  {
    return m_owner_pool;
  }

  void
  concurrency_slot::set_holder_pool (concurrency_slot_pool *holder_pool)
  {
    m_holder_pool = holder_pool;
  }

  concurrency_slot_pool *
  concurrency_slot::get_holder_pool ()
  {
    return m_holder_pool;
  }

  void
  concurrency_slot::return_to_pool (std::unique_ptr<concurrency_slot> slot)
  {
    assert (m_owner_pool && m_holder_pool);
    assert (slot.get () == this);

    auto returned_from_owner = m_owner_pool->return_slot (std::move (slot), false);
    if (returned_from_owner)
      {
	auto returned_from_holder = m_holder_pool->return_slot (std::move (returned_from_owner), false);
	if (returned_from_holder)
	  {
	    m_owner_pool->return_slot (std::move (returned_from_holder), true);
	  }
      }
  }

  void
  concurrency_slot::start_waiting (bool steal_on_demand)
  {
    m_wait = true;
    m_steal_on_demand = steal_on_demand;
    m_wait_since = std::chrono::steady_clock::now ();
  }

  void
  concurrency_slot::stop_waiting ()
  {
    m_wait = false;
  }

  bool
  concurrency_slot::has_wait_expired (const std::chrono::time_point<std::chrono::steady_clock> &now,
				      bool pool_needs_slot)
  {
    constexpr auto threshold = std::chrono::milliseconds (50);

    return m_wait && (pool_needs_slot || !m_steal_on_demand) && (now - m_wait_since >= threshold);
  }

  bool
  concurrency_slot::is_steal_on_demand () const
  {
    return m_steal_on_demand;
  }

  //////////////////////////////////////////////////////////////////////////
  // concurrency_slot_queue
  //////////////////////////////////////////////////////////////////////////

  concurrency_slot_queue::concurrency_slot_queue ()
    : m_head (nullptr)
    , m_tail (nullptr)
    , m_size (0)
  {
  }

  concurrency_slot_queue::~concurrency_slot_queue ()
  {
    while (!empty ())
      {
	(void) pop ();
      }
  }

  bool
  concurrency_slot_queue::empty () const
  {
    return m_size == 0;
  }

  std::size_t
  concurrency_slot_queue::size () const
  {
    return m_size;
  }

  void
  concurrency_slot_queue::push (std::unique_ptr<concurrency_slot> slot)
  {
    assert (slot && slot->m_next_free == nullptr);

    concurrency_slot *slot_p = slot.release ();
    (m_tail != nullptr ? m_tail->m_next_free : m_head) = slot_p;
    m_tail = slot_p;
    ++m_size;
  }

  std::unique_ptr<concurrency_slot>
  concurrency_slot_queue::pop ()
  {
    assert (!empty ());

    std::unique_ptr<concurrency_slot> slot (m_head);
    m_head = slot->m_next_free;
    if (m_head == nullptr)
      {
	m_tail = nullptr;
      }
    slot->m_next_free = nullptr;
    --m_size;
    return slot;
  }

  //////////////////////////////////////////////////////////////////////////
  // concurrency_slot_pool
  //////////////////////////////////////////////////////////////////////////

  concurrency_slot_pool::concurrency_slot_pool (void *parent, std::mutex &mtx)
    : concurrency_slot_subscriber (concurrency_slot_daemon::get_publisher ())
    , m_parent (parent)
    , m_available_slots ()
    , m_surplus (false)
    , m_surplus_since ()
    , m_slot_count (0)
    , m_target_count (0)
    , m_wait_queue ()
    , m_slotless_wait_count (0)
    , m_mutex (&mtx)
  {
  }

  concurrency_slot_pool::~concurrency_slot_pool ()
  {
  }

  void
  concurrency_slot_pool::initialize (void *identifier, std::size_t concurrency)
  {
    m_target_count = concurrency;
    while (m_slot_count < concurrency)
      {
	std::unique_ptr<concurrency_slot> slot (new concurrency_slot (this));
	if (!slot)
	  {
	    // no memory: start with fewer slots. the next growth of the pool makes the missing ones
	    break;
	  }
	m_available_slots.push (std::move (slot));
	m_slot_count++;
      }

    check_surplus_slots ();

    // attach to the daemon
    concurrency_slot_subscriber::activate (identifier);
  }

  bool
  concurrency_slot_pool::adjust_concurrency (std::size_t concurrency)
  {
    std::unique_lock<std::mutex> ulock (*m_mutex);

    return adjust_concurrency (concurrency, ulock);
  }

  bool
  concurrency_slot_pool::adjust_concurrency (std::size_t concurrency, std::unique_lock<std::mutex> &ulock)
  {
    m_target_count = concurrency;

    if (m_slot_count < concurrency)
      {
	// only a slot that was made is counted. release_slot () may drop the lock, so both counts are read each time
	while (m_slot_count < m_target_count)
	  {
	    std::unique_ptr<concurrency_slot> slot (new concurrency_slot (this));
	    if (!slot)
	      {
		return false;
	      }
	    m_slot_count++;
	    release_slot (std::move (slot), ulock);
	  }
      }
    else if (m_slot_count > concurrency)
      {
	concurrency_slot_queue bucket;

	while (m_slot_count > concurrency && !m_available_slots.empty ())
	  {
	    auto slot = m_available_slots.pop ();
	    if (slot->m_owner_pool == this)
	      {
		slot.reset ();

		m_slot_count--;
	      }
	    else
	      {
		bucket.push (std::move (slot));
	      }
	  }
	while (!bucket.empty ())
	  {
	    m_available_slots.push (bucket.pop ());
	  }

	check_surplus_slots ();
      }
    return true;
  }

  std::unique_ptr<concurrency_slot>
  concurrency_slot_pool::try_acquire_slot ()
  {
    std::unique_lock<std::mutex> ulock (*m_mutex);

    return try_acquire_slot (ulock);
  }

  std::unique_ptr<concurrency_slot>
  concurrency_slot_pool::try_acquire_slot (std::unique_lock<std::mutex> &ulock)
  {
    assert (ulock.owns_lock ());

    if (m_available_slots.empty ())
      {
	return nullptr;
      }

    std::unique_ptr<concurrency_slot> slot = m_available_slots.pop ();

    assert (slot);
    slot->set_holder_pool (this);
    assert (slot->get_owner_pool () && slot->get_holder_pool ());

    check_surplus_slots ();

    return slot;
  }

  std::unique_ptr<concurrency_slot>
  concurrency_slot_pool::acquire_temporary_slot (std::unique_lock<std::mutex> &ulock)
  {
    assert (ulock.owns_lock ());

    std::unique_ptr<concurrency_slot> slot (new concurrency_slot (this));
    if (!slot)
      {
	return nullptr;
      }
    ++m_slot_count;

    slot->set_holder_pool (this);
    assert (slot->get_owner_pool () && slot->get_holder_pool ());

    return slot;
  }

  bool
  concurrency_slot_pool::acquire_slot (cubthread::entry *thread_p)
  {
    std::unique_lock<std::mutex> ulock (*m_mutex);

    return acquire_slot (thread_p, ulock);
  }

  bool
  concurrency_slot_pool::acquire_slot (cubthread::entry *thread_p, std::unique_lock<std::mutex> &ulock)
  {
    assert (thread_p);
    assert (!thread_p->m_slot);
    assert (ulock.owns_lock ());

    thread_resume_suspend_status saved_status;

    if (!m_available_slots.empty ())
      {
	thread_p->m_slot = m_available_slots.pop ();

	assert (thread_p->m_slot);
	thread_p->m_slot->set_holder_pool (this);
	assert (thread_p->m_slot->get_owner_pool () && thread_p->m_slot->get_holder_pool ());

	check_surplus_slots ();
	return true;
      }

    // into waiting list
    try
      {
	m_wait_queue.push_back (thread_p);
      }
    catch (const std::bad_alloc &)
      {
	// no memory to wait: the entry goes on without a slot. the callers hold the lock of the entry, which an
	// exception would leave locked
	return false;
      }

    ulock.unlock ();

    saved_status = thread_p->resume_status;
    // a new wait, even when it follows the lock or queue wait of the same suspension; the caller stops the clock
    thread_p->start_wait_clock ();
    thread_p->resume_status = THREAD_CONCURRENCY_SLOT_SUSPENDED;

    // wait until the wakeup predicate is true
    while (thread_p->resume_status == THREAD_CONCURRENCY_SLOT_SUSPENDED)
      {
	pthread_cond_wait (&thread_p->wakeup_cond, &thread_p->th_entry_lock);
      }

    // the restore is intentional. resume_status must preserve the result of the original wait
    // (THREAD_LOCK_RESUMED / THREAD_CSS_QUEUE_RESUMED). the concurrency-slot wait is a nested
    // auxiliary wait; exposing THREAD_RESUME_DUE_TO_INTERRUPT from it would make LOCK/CSS believe
    // the original resource was not acquired even when it was already granted/received, which can
    // break their cleanup/wakeup ownership.

    // the interrupt is not lost; it remains recorded separately through the thread/transaction
    // interrupt state and is handled by the upper cancellation path. we should not overload
    // resume_status for the slot wait result here.

    if (thread_p->resume_status == THREAD_CONCURRENCY_SLOT_RESUMED)
      {
	assert (thread_p->m_slot);
	assert (thread_p->m_slot->get_owner_pool () && thread_p->m_slot->get_holder_pool ());

	thread_p->resume_status = saved_status;
	return true;
      }

    assert (thread_p->resume_status == THREAD_RESUME_DUE_TO_INTERRUPT);
    thread_p->resume_status = saved_status;

    ulock.lock ();

    if (thread_p->m_slot)
      {
	// I was handed over the slot and just after interrupted
	release_slot (std::move (thread_p->m_slot), ulock);
	thread_p->m_slot = nullptr;

	return false;
      }

    // remove myself from the waiter list
    auto it = std::find (m_wait_queue.begin (), m_wait_queue.end (), thread_p);
    if (it != m_wait_queue.end ())
      {
	m_wait_queue.erase (it);
      }
    else
      {
	// maybe I was removed in the release_slot loop as stale slot
      }

    ulock.unlock ();
    return false;
  }

  void
  concurrency_slot_pool::acquire_slot_without_wait (cubthread::entry *thread_p)
  {
    assert (thread_p);
    assert (!thread_p->m_slot);

    std::unique_lock<std::mutex> ulock (*m_mutex);

    thread_p->m_slot = try_acquire_slot (ulock);
    if (!thread_p->m_slot)
      {
	thread_p->m_slot = acquire_temporary_slot (ulock);
      }
  }

  void
  concurrency_slot_pool::release_slot (std::unique_ptr<concurrency_slot> slot)
  {
    std::unique_lock<std::mutex> ulock (*m_mutex);

    release_slot (std::move (slot), ulock);
  }

  void
  concurrency_slot_pool::release_slot (std::unique_ptr<concurrency_slot> slot, std::unique_lock<std::mutex> &ulock)
  {
    assert (slot);
    assert (ulock.owns_lock ());

    // reset
    slot->reset ();

    if (slot->m_owner_pool == this && m_target_count < m_slot_count)
      {
	slot.reset ();

	m_slot_count--;

	check_surplus_slots ();
	return;
      }

    slot = give_to_waiter (std::move (slot), ulock);
    if (slot)
      {
	m_available_slots.push (std::move (slot));
      }

    check_surplus_slots ();
  }

  // returns the slot when no entry waits for one. ulock is released while a waiter is woken
  std::unique_ptr<concurrency_slot>
  concurrency_slot_pool::give_to_waiter (std::unique_ptr<concurrency_slot> slot, std::unique_lock<std::mutex> &ulock)
  {
    assert (ulock.owns_lock ());

    entry *waiter;

    while (!m_wait_queue.empty ())
      {
	waiter = m_wait_queue.front ();
	m_wait_queue.pop_front ();

	ulock.unlock ();
	waiter->lock ();

	// give slot and wake up
	if (waiter->resume_status == THREAD_CONCURRENCY_SLOT_SUSPENDED)
	  {
	    assert (!waiter->m_slot);
	    waiter->m_slot = std::move (slot);
	    waiter->m_slot->set_holder_pool (this);

	    thread_wakeup_already_had_mutex (waiter, THREAD_CONCURRENCY_SLOT_RESUMED);

	    waiter->unlock ();
	    ulock.lock ();
	    return nullptr;
	  }

	// already INTERRUPTED
	waiter->unlock ();
	ulock.lock ();
      }

    return slot;
  }

  std::unique_ptr<concurrency_slot>
  concurrency_slot_pool::return_slot (std::unique_ptr<concurrency_slot> slot, bool force)
  {
    assert (slot);

    std::unique_lock<std::mutex> ulock (*m_mutex);

    if (has_queued_task (ulock) ||
	(m_available_slots.empty () && !m_wait_queue.empty ()) ||
	(slot->m_owner_pool == this && m_slot_count > m_target_count) ||
	force)
      {
	release_slot (std::move (slot), ulock);
	wakeup_workers (ulock);

	return nullptr;
      }
    return slot;
  }

  std::unique_ptr<concurrency_slot>
  concurrency_slot_pool::drop_surplus_slot (std::unique_ptr<concurrency_slot> slot)
  {
    assert (slot && slot->m_owner_pool == this);

    std::unique_lock<std::mutex> ulock (*m_mutex);

    if (m_target_count < m_slot_count)
      {
	slot.reset ();
	m_slot_count--;
      }
    return slot;
  }

  std::vector<std::unique_ptr<concurrency_slot>>
      concurrency_slot_pool::borrow_surplus_slots (const std::chrono::time_point<std::chrono::steady_clock> &now)
  {
    constexpr auto threshold = std::chrono::milliseconds (2000);
    std::vector<std::unique_ptr<concurrency_slot>> slots;

    std::unique_lock<std::mutex> ulock (*m_mutex);

    if (m_surplus &&
	now - m_surplus_since > threshold &&
	m_available_slots.size () >= SLOT_SURPLUS_THRESHOLD)
      {
	while (m_available_slots.size () >= SLOT_SURPLUS_THRESHOLD)
	  {
	    slots.emplace_back (m_available_slots.pop ());
	  }

	check_surplus_slots ();
      }

    return slots;
  }

  // slots this core is short of: its waiting entries, and one for its queued tasks when it has no free slot
  std::size_t
  concurrency_slot_pool::slot_demand ()
  {
    std::unique_lock<std::mutex> ulock (*m_mutex);

    return m_wait_queue.size () + (m_available_slots.empty () && has_queued_task (ulock) ? 1 : 0);
  }

  std::size_t
  concurrency_slot_pool::available_slots ()
  {
    return m_available_slots.size ();
  }

  bool
  concurrency_slot_pool::has_waiter (std::unique_lock<std::mutex> &ulock)
  {
    assert (ulock.owns_lock ());

    return !m_wait_queue.empty ();
  }

  std::size_t
  concurrency_slot_pool::unserved_waiter_count ()
  {
    std::lock_guard<std::mutex> lock (*m_mutex);

    return m_available_slots.empty () ? m_wait_queue.size () : 0;
  }

  std::size_t
  concurrency_slot_pool::spare_slot_count ()
  {
    std::unique_lock<std::mutex> ulock (*m_mutex);

    return m_wait_queue.empty () && !has_queued_task (ulock) ? m_available_slots.size () : 0;
  }

  std::unique_ptr<concurrency_slot>
  concurrency_slot_pool::lend_spare_slot ()
  {
    std::unique_lock<std::mutex> ulock (*m_mutex);

    if (m_available_slots.empty () || !m_wait_queue.empty () || has_queued_task (ulock))
      {
	return nullptr;
      }

    std::unique_ptr<concurrency_slot> slot = m_available_slots.pop ();
    check_surplus_slots ();

    return slot;
  }

  std::unique_ptr<concurrency_slot>
  concurrency_slot_pool::hand_to_waiter (std::unique_ptr<concurrency_slot> slot)
  {
    std::unique_lock<std::mutex> ulock (*m_mutex);

    slot->reset ();
    return give_to_waiter (std::move (slot), ulock);
  }

  void
  concurrency_slot_pool::begin_slotless_wait ()
  {
    m_slotless_wait_count.fetch_add (1);
  }

  void
  concurrency_slot_pool::end_slotless_wait ()
  {
    [[maybe_unused]] std::size_t previous = m_slotless_wait_count.fetch_sub (1);
    assert (previous > 0);
  }

  std::size_t
  concurrency_slot_pool::slotless_wait_count () const
  {
    return m_slotless_wait_count.load ();
  }

  const void *
  concurrency_slot_pool::get_parent ()
  {
    return m_parent;
  }

  float
  concurrency_slot_pool::get_score ()
  {
    std::lock_guard<std::mutex> lock (*m_mutex);

    return -static_cast<float> (m_available_slots.size ()) + m_wait_queue.size () * 2.0f;
  }

  void concurrency_slot_pool::get_runtime_stats (UINT64 &total_slots, UINT64 &target_slots, INT64 &busy_slots) const
  {
    total_slots += m_slot_count;
    target_slots += m_target_count;
    busy_slots += static_cast<INT64> (m_slot_count) - static_cast<INT64> (m_available_slots.size ());
  }

  void
  concurrency_slot_pool::check_surplus_slots ()
  {
    if (m_available_slots.size () >= SLOT_SURPLUS_THRESHOLD)
      {
	if (!m_surplus)
	  {
	    m_surplus_since = std::chrono::steady_clock::now ();
	    m_surplus = true;
	  }
      }
    else
      {
	m_surplus = false;
      }
  }

  void
  concurrency_slot_pool::wakeup_workers (std::unique_lock<std::mutex> &ulock)
  {
    // wake the workers up if there are available slots
    auto *base = static_cast<worker_pool::core *> (const_cast<void *> (m_parent));
    if (dynamic_cast<worker_pool_elastic<stats_t::on>::core_elastic *> (base))
      {
	static_cast<worker_pool_elastic<stats_t::on>::core_elastic *> (base)->adjust_workers (ulock);
      }
    else if (dynamic_cast<worker_pool_elastic<stats_t::off>::core_elastic *> (base))
      {
	static_cast<worker_pool_elastic<stats_t::off>::core_elastic *> (base)->adjust_workers (ulock);
      }
  }

  bool
  concurrency_slot_pool::has_queued_task (std::unique_lock<std::mutex> &ulock)
  {
    assert (ulock.owns_lock ());

    auto *base = static_cast<worker_pool::core *> (const_cast<void *> (m_parent));
    if (dynamic_cast<worker_pool_elastic<stats_t::on>::core_elastic *> (base))
      {
	return static_cast<worker_pool_elastic<stats_t::on>::core_elastic *> (base)->has_queued_task (ulock);
      }
    else if (dynamic_cast<worker_pool_elastic<stats_t::off>::core_elastic *> (base))
      {
	return static_cast<worker_pool_elastic<stats_t::off>::core_elastic *> (base)->has_queued_task (ulock);
      }
    return false;
  }

  //////////////////////////////////////////////////////////////////////////
  // concurrency_slot_daemon task
  //////////////////////////////////////////////////////////////////////////

  class concurrency_slot_daemon_task : public entry_task
  {
    public:
      concurrency_slot_daemon_task (concurrency_slot_publisher *publisher);
      ~concurrency_slot_daemon_task () = default;

      void execute (entry &thread_ref) override;

    private:
      std::size_t count_slot_demand (std::vector<concurrency_slot_subscriber *> &subs);
      void check_worker_progress (void *identifier);

      void lend_to_slot_waiters (std::vector<concurrency_slot_subscriber *> &subs);
      void steal_from_entries_if_excess (std::vector<std::unique_ptr<concurrency_slot>> &slots, void *identifier,
					 std::size_t slot_demand);
      void steal_from_cores_if_excess (std::vector<std::unique_ptr<concurrency_slot>> &slots,
				       std::vector<concurrency_slot_subscriber *> &subs);

      void distribute_slots (std::vector<std::unique_ptr<concurrency_slot>> &slots,
			     std::vector<concurrency_slot_subscriber *> &subs);

      void wakeup_workers (void *identifier, std::vector<concurrency_slot_subscriber *> &subs);

      void check_and_propagate_parameters ();

      concurrency_slot_publisher *m_publisher;

      std::size_t m_max_request_concurrency;
      std::size_t m_max_request_worker;
  };

  //////////////////////////////////////////////////////////////////////////
  // concurrency_slot_daemon task definition
  //////////////////////////////////////////////////////////////////////////

  concurrency_slot_daemon_task::concurrency_slot_daemon_task (concurrency_slot_publisher *publisher)
    : m_publisher (publisher)
    , m_max_request_concurrency (static_cast<std::size_t> (prm_get_integer_value (PRM_ID_MAX_REQUEST_CONCURRENCY)))
    , m_max_request_worker (static_cast<std::size_t> (prm_get_integer_value (PRM_ID_MAX_REQUEST_WORKER)))
  {
  }

  void
  concurrency_slot_daemon_task::execute (entry &thread_ref)
  {
    // 1. apply concurrency parameter changes at runtime.
    // 2. hand free slots of other cores to entries waiting to take a slot again.
    // 3. start queued tasks that others may depend on, and check whether queued work has stopped making progress.
    // 4. traverse all entries and steal the concurrency slot from any entry
    //    whose wait time exceeds the threshold. (identifier = worker pool pointer)
    // 5. take the slots from cores which has them over threshold time.
    // 6. rebalance slots across cores.
    // 7. wake the workers in each core if there are the tasks in wait queue

    // 1.
    check_and_propagate_parameters ();

    static_cast<concurrency_slot_daemon *> (m_publisher)->traverse_subscribers ([this] (void *identifier, auto subs)
    {
      std::vector<std::unique_ptr<concurrency_slot>> slots;

      assert (!subs.empty ());

      // 2. before 3, so that a free slot is used before stall recovery adds one
      lend_to_slot_waiters (subs);

      // 3.
      check_worker_progress (identifier);

      // 4.
      std::size_t slot_demand = count_slot_demand (subs);
      steal_from_entries_if_excess (slots, identifier, slot_demand);

      // 5.
      if (slot_demand > 0)
	{
	  steal_from_cores_if_excess (slots, subs);
	}

      // 6.
      distribute_slots (slots, subs);
      assert (slots.empty ());

      // 7.
      wakeup_workers (identifier, subs);
    });
  }

  std::size_t
  concurrency_slot_daemon_task::count_slot_demand (std::vector<concurrency_slot_subscriber *> &subs)
  {
    std::size_t demand = 0;

    for (auto &sub : subs)
      {
	demand += static_cast<concurrency_slot_pool *> (sub)->slot_demand ();
      }

    return demand;
  }

  void
  concurrency_slot_daemon_task::check_worker_progress (void *identifier)
  {
    auto *base = static_cast<worker_pool *> (identifier);

    if (auto *pool = dynamic_cast<worker_pool_elastic<stats_t::on> *> (base))
      {
	pool->check_progress ();
      }
    else if (auto *pool = dynamic_cast<worker_pool_elastic<stats_t::off> *> (base))
      {
	pool->check_progress ();
      }
  }

  void
  concurrency_slot_daemon_task::lend_to_slot_waiters (std::vector<concurrency_slot_subscriber *> &subs)
  {
    std::vector<std::size_t> spares;

    for (concurrency_slot_subscriber *sub : subs)
      {
	spares.push_back (static_cast<concurrency_slot_pool *> (sub)->spare_slot_count ());
      }

    for (std::size_t i = 0; i < subs.size (); i++)
      {
	auto *pool = static_cast<concurrency_slot_pool *> (subs[i]);

	for (std::size_t waiters = pool->unserved_waiter_count (); waiters > 0; waiters--)
	  {
	    std::size_t donor = i;

	    for (std::size_t j = 0; j < subs.size (); j++)
	      {
		if (j != i && spares[j] > (donor == i ? 0 : spares[donor]))
		  {
		    donor = j;
		  }
	      }
	    if (donor == i)
	      {
		return;
	      }
	    spares[donor]--;

	    auto *donor_pool = static_cast<concurrency_slot_pool *> (subs[donor]);
	    std::unique_ptr<concurrency_slot> slot = donor_pool->lend_spare_slot ();
	    if (slot)
	      {
		// hand_to_waiter () gives the slot back only when this core has no waiter left
		slot = pool->hand_to_waiter (std::move (slot));
		if (slot)
		  {
		    donor_pool->release_slot (std::move (slot));
		    break;
		  }
	      }
	  }
      }
  }

  void
  concurrency_slot_daemon_task::steal_from_entries_if_excess (std::vector<std::unique_ptr<concurrency_slot>> &slots,
      void *identifier, std::size_t slot_demand)
  {
    std::chrono::time_point<std::chrono::steady_clock> now = std::chrono::steady_clock::now ();
    // a wait that gives its slot up only on demand loses it only as many times as slots are short
    auto func = [&slots, &now, &slot_demand] (entry &thread_ref, bool &stop)
    {
      thread_ref.lock ();

      // a remote wait leaves its entry TS_RUN; the mark on its slot stands for the status
      if (thread_ref.m_slot && thread_ref.m_slot->has_wait_expired (now, slot_demand > 0)
	  && (thread_ref.m_status == cubthread::entry::status::TS_WAIT || thread_ref.m_slot->is_steal_on_demand ()))
	{
	  if (thread_ref.m_slot->is_steal_on_demand ())
	    {
	      slot_demand--;
	    }
	  thread_ref.m_slot->get_holder_pool ()->begin_slotless_wait ();
	  slots.emplace_back (std::move (thread_ref.m_slot));
	  thread_ref.m_slot = nullptr;

	  thread_ref.unlock ();
	}
      else
	{
	  thread_ref.unlock ();
	}
    };

    auto *base = static_cast<worker_pool *> (identifier);
    if (auto *pool = dynamic_cast<worker_pool_elastic<stats_t::on> *> (base))
      {
	pool->map_running_contexts (func);
      }
    else if (auto *pool = dynamic_cast<worker_pool_elastic<stats_t::off> *> (base))
      {
	pool->map_running_contexts (func);
      }
  }

  void
  concurrency_slot_daemon_task::steal_from_cores_if_excess (std::vector<std::unique_ptr<concurrency_slot>> &slots,
      std::vector<concurrency_slot_subscriber *> &subs)
  {
    std::chrono::time_point<std::chrono::steady_clock> now = std::chrono::steady_clock::now ();

    for (auto &sub : subs)
      {
	auto surplus_slots = static_cast<concurrency_slot_pool *> (sub)->borrow_surplus_slots (now);
	slots.insert (
		slots.end (),
		std::make_move_iterator (surplus_slots.begin ()),
		std::make_move_iterator (surplus_slots.end ())
	);
      }
  }

  void
  concurrency_slot_daemon_task::distribute_slots (std::vector<std::unique_ptr<concurrency_slot>> &slots,
      std::vector<concurrency_slot_subscriber *> &subs)
  {
    std::vector<std::pair<concurrency_slot_pool *, float>> scores;
    std::size_t i = 0;

    for (auto &sub : subs)
      {
	auto pool = static_cast<concurrency_slot_pool *> (sub);
	scores.emplace_back (pool, pool->get_score ());
      }
    subs.clear ();

    std::sort (scores.begin (), scores.end (), [] (const auto &a, const auto &b)
    {
      return a.second > b.second;
    });

    while (!slots.empty ())
      {
	auto slot = std::move (slots.back ());
	slots.pop_back ();

	// a core that does not need the slot could keep it long after the load that made it
	concurrency_slot_pool *owner = slot->get_owner_pool ();
	slot = owner->drop_surplus_slot (std::move (slot));
	if (!slot)
	  {
	    continue;
	  }

	auto pool = static_cast<concurrency_slot_pool *> (scores[i++ % scores.size ()].first);
	pool->release_slot (std::move (slot));
	if (std::find (subs.begin (), subs.end (), static_cast<concurrency_slot_subscriber *> (pool)) == subs.end ())
	  {
	    subs.push_back (pool);
	  }
      }
  }

  void
  concurrency_slot_daemon_task::wakeup_workers (void *identifier, std::vector<concurrency_slot_subscriber *> &subs)
  {
    auto *base = static_cast<worker_pool *> (identifier);
    if (dynamic_cast<worker_pool_elastic<stats_t::on> *> (base))
      {
	for (concurrency_slot_subscriber *it : subs)
	  {
	    auto parent = static_cast<concurrency_slot_pool *> (it)->get_parent ();
	    assert (parent);

	    static_cast<worker_pool_elastic<stats_t::on>::core_elastic *> (const_cast<void *> (parent))->adjust_workers ();
	  }
      }
    else if (dynamic_cast<worker_pool_elastic<stats_t::off> *> (base))
      {
	for (concurrency_slot_subscriber *it : subs)
	  {
	    auto parent = static_cast<concurrency_slot_pool *> (it)->get_parent ();
	    assert (parent);

	    static_cast<worker_pool_elastic<stats_t::off>::core_elastic *> (const_cast<void *> (parent))->adjust_workers ();
	  }
      }
  }

  void
  tune_request_parameters (std::size_t core_count, std::size_t max_client_count, std::size_t &max_request_concurrency,
			   std::size_t &max_request_worker)
  {
    max_request_concurrency = std::min (std::max (max_request_concurrency, core_count), max_client_count);
    max_request_worker = std::min (std::max (max_request_worker, core_count), max_client_count);
    if (max_request_worker < max_request_concurrency)
      {
	max_request_worker = max_request_concurrency;
      }
  }

  void
  concurrency_slot_daemon_task::check_and_propagate_parameters ()
  {
    std::size_t max_request_concurrency = prm_get_integer_value (PRM_ID_MAX_REQUEST_CONCURRENCY);
    std::size_t max_request_worker = prm_get_integer_value (PRM_ID_MAX_REQUEST_WORKER);

    if (max_request_concurrency != m_max_request_concurrency ||
	max_request_worker != m_max_request_worker)
      {
	tune_request_parameters (system_core_count (), CSS_MAX_CLIENT_COUNT, max_request_concurrency,
				 max_request_worker);

	// set: also when the tuned values are the applied ones, so that the parameters show them again
	prm_set_integer_value (PRM_ID_MAX_REQUEST_CONCURRENCY, max_request_concurrency);
	prm_set_integer_value (PRM_ID_MAX_REQUEST_WORKER, max_request_worker);

	// propagate only a change: adjusting the pool resets its stall and queue expansion state
	if (max_request_concurrency != m_max_request_concurrency ||
	    max_request_worker != m_max_request_worker)
	  {
	    css_set_max_concurrency_and_workers (max_request_concurrency, max_request_worker);

	    m_max_request_concurrency = max_request_concurrency;
	    m_max_request_worker = max_request_worker;
	  }
      }
  }

  //////////////////////////////////////////////////////////////////////////
  // concurrency_slot_daemon
  //////////////////////////////////////////////////////////////////////////

  REGISTER_DAEMON (concurrency_slot_daemon);

  concurrency_slot_daemon::concurrency_slot_daemon ()
    : m_daemon (nullptr)
  {
  }

  concurrency_slot_daemon::~concurrency_slot_daemon ()
  {
  }

  void
  concurrency_slot_daemon::initialize ()
  {
    get_instance ().create_daemon ();
  }

  void
  concurrency_slot_daemon::finalize ()
  {
    get_instance ().destroy_daemon ();
  }

  concurrency_slot_publisher *
  concurrency_slot_daemon::get_publisher ()
  {
    return &get_instance ();
  }

  concurrency_slot_daemon &
  concurrency_slot_daemon::get_instance ()
  {
    static concurrency_slot_daemon daemon;

    return daemon;
  }

  void
  concurrency_slot_daemon::create_daemon ()
  {
    if (m_daemon)
      {
	return;
      }

    // worker_pool_elastic samples progress on this cadence too. Because both timers are sampled by this loop, a check
    // that lands just before its deadline is deferred to the next iteration (an effective 50-100 ms cadence).
    looper loop = looper (std::chrono::milliseconds (50));
    concurrency_slot_daemon_task *daemon_task = new concurrency_slot_daemon_task (this);

    m_daemon = cubthread::get_manager ()->create_daemon (loop, daemon_task, "concurrency");
  }

  void
  concurrency_slot_daemon::destroy_daemon ()
  {
    if (!m_daemon)
      {
	return;
      }

    cubthread::get_manager ()->destroy_daemon (m_daemon);
  }

} // namespace cubthread
