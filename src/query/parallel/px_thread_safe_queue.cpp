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
 * px_thread_safe_queue.cpp - bounded Vyukov MPMC ring queue with Dekker waiter wakeups
 */

#include "px_thread_safe_queue.hpp"
#include "px_query_job.hpp"
#include <thread>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_query
{
  namespace
  {
    constexpr std::size_t QUEUE_MIN_CAPACITY = 2;
    constexpr std::size_t QUEUE_MAX_CAPACITY = 65536;
    constexpr int QUEUE_ADAPTIVE_SPIN_ITERS = 32;

    inline std::size_t
    round_up_pow2_capacity (std::size_t requested)
    {
      if (requested <= QUEUE_MIN_CAPACITY)
	{
	  return QUEUE_MIN_CAPACITY;
	}
      if (requested >= QUEUE_MAX_CAPACITY)
	{
	  return QUEUE_MAX_CAPACITY;
	}
      std::size_t cap = QUEUE_MIN_CAPACITY;
      while (cap < requested)
	{
	  cap <<= 1;
	}
      return cap;
    }

    inline void
    queue_cpu_relax () noexcept
    {
#if defined (__x86_64__) || defined (__i386__)
      __builtin_ia32_pause ();
#elif defined (__aarch64__)
      __asm__ __volatile__ ("yield" ::: "memory");
#else
      std::this_thread::yield ();
#endif
    }
  }

  template<typename T>
  thread_safe_queue<T>::thread_safe_queue (std::size_t capacity, cubmem::heap_id heap_id)
    : m_slots (heap_id, round_up_pow2_capacity (capacity)),
      m_capacity (m_slots.size ()),
      m_mask (m_capacity - 1),
      m_enqueue_pos (0),
      m_dequeue_pos (0),
      m_empty_waiters (0),
      m_full_waiters (0),
      m_push_completed (false),
      m_aborted (false)
  {
    for (std::size_t i = 0; i < m_capacity; ++i)
      {
	m_slots[i].sequence.store (static_cast<std::uint64_t> (i), std::memory_order_relaxed);
      }
  }

  template<typename T>
  thread_safe_queue<T>::~thread_safe_queue ()
  {
    abort ();
  }

  template<typename T>
  bool thread_safe_queue<T>::try_push_core (const T &value, bool &closed_or_aborted, bool lock_held)
  {
    closed_or_aborted = false;

    if (m_aborted.load (std::memory_order_acquire) || m_push_completed.load (std::memory_order_acquire))
      {
	closed_or_aborted = true;
	return false;
      }

    for (;;)
      {
	std::uint64_t pos = m_enqueue_pos.load (std::memory_order_relaxed);
	slot<T> &current_slot = m_slots[pos & m_mask];
	std::uint64_t seq = current_slot.sequence.load (std::memory_order_acquire);
	std::int64_t diff = static_cast<std::int64_t> (seq - pos);

	if (diff == 0)
	  {
	    if (m_enqueue_pos.compare_exchange_weak (pos, pos + 1, std::memory_order_relaxed,
		std::memory_order_relaxed))
	      {
		current_slot.data = value;
		current_slot.sequence.store (pos + 1, std::memory_order_release);

		/* Dekker barrier: pair with m_empty_waiters.fetch_add(1, seq_cst) in pop_slow so a sleeping
		 * consumer never misses this item even on weakly ordered architectures. */
		std::atomic_thread_fence (std::memory_order_seq_cst);
		if (m_empty_waiters.load (std::memory_order_relaxed) > 0)
		  {
		    if (lock_held)
		      {
			m_not_empty.notify_one ();
		      }
		    else
		      {
			std::lock_guard<std::mutex> lock (m_mutex);
			m_not_empty.notify_one ();
		      }
		  }
		return true;
	      }
	  }
	else if (diff < 0)
	  {
	    if (m_aborted.load (std::memory_order_acquire) || m_push_completed.load (std::memory_order_acquire))
	      {
		closed_or_aborted = true;
	      }
	    return false;
	  }
	else
	  {
	    queue_cpu_relax ();
	  }
      }
  }

  template<typename T>
  bool thread_safe_queue<T>::try_pop_core (T &value, bool &eof_or_aborted, bool lock_held)
  {
    eof_or_aborted = false;

    if (m_aborted.load (std::memory_order_acquire))
      {
	eof_or_aborted = true;
	return false;
      }

    for (;;)
      {
	std::uint64_t pos = m_dequeue_pos.load (std::memory_order_relaxed);
	slot<T> &current_slot = m_slots[pos & m_mask];
	std::uint64_t seq = current_slot.sequence.load (std::memory_order_acquire);
	std::int64_t diff = static_cast<std::int64_t> (seq - (pos + 1));

	if (diff == 0)
	  {
	    if (m_dequeue_pos.compare_exchange_weak (pos, pos + 1, std::memory_order_relaxed,
		std::memory_order_relaxed))
	      {
		value = current_slot.data;
		current_slot.sequence.store (pos + m_capacity, std::memory_order_release);

		/* Dekker barrier: pair with m_full_waiters.fetch_add(1, seq_cst) in push_slow so a full-queue
		 * blocked producer never misses this freed slot. */
		std::atomic_thread_fence (std::memory_order_seq_cst);
		if (m_full_waiters.load (std::memory_order_relaxed) > 0)
		  {
		    if (lock_held)
		      {
			m_not_full.notify_one ();
		      }
		    else
		      {
			std::lock_guard<std::mutex> lock (m_mutex);
			m_not_full.notify_one ();
		      }
		  }
		return true;
	      }
	  }
	else if (diff < 0)
	  {
	    if (m_aborted.load (std::memory_order_acquire))
	      {
		eof_or_aborted = true;
		return false;
	      }
	    /* Drain guarantee: only signal EOF after every slot claimed up to m_enqueue_pos has been published
	     * and consumed. If m_enqueue_pos > pos, a producer claimed slot pos and is still writing data. */
	    if (m_push_completed.load (std::memory_order_acquire)
		&& m_enqueue_pos.load (std::memory_order_acquire) == pos)
	      {
		eof_or_aborted = true;
	      }
	    return false;
	  }
	else
	  {
	    queue_cpu_relax ();
	  }
      }
  }

  template<typename T>
  bool thread_safe_queue<T>::push (const T &value, const interrupt &interrupt_check)
  {
    bool closed_or_aborted = false;
    if (try_push_core (value, closed_or_aborted, false))
      {
	return true;
      }
    if (closed_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
      {
	return false;
      }

    for (int spin = 0; spin < QUEUE_ADAPTIVE_SPIN_ITERS; ++spin)
      {
	queue_cpu_relax ();
	if (try_push_core (value, closed_or_aborted, false))
	  {
	    return true;
	  }
	if (closed_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    return false;
	  }
      }

    return push_slow (value, interrupt_check);
  }

  template<typename T>
  bool thread_safe_queue<T>::pop (T &value, const interrupt &interrupt_check)
  {
    bool eof_or_aborted = false;
    if (try_pop_core (value, eof_or_aborted, false))
      {
	return true;
      }
    if (eof_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
      {
	return false;
      }

    for (int spin = 0; spin < QUEUE_ADAPTIVE_SPIN_ITERS; ++spin)
      {
	queue_cpu_relax ();
	if (try_pop_core (value, eof_or_aborted, false))
	  {
	    return true;
	  }
	if (eof_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    return false;
	  }
      }

    return pop_slow (value, interrupt_check);
  }

  template<typename T>
  bool thread_safe_queue<T>::try_push (const T &value)
  {
    bool closed_or_aborted = false;
    return try_push_core (value, closed_or_aborted, false);
  }

  template<typename T>
  bool thread_safe_queue<T>::try_pop (T &value)
  {
    bool eof_or_aborted = false;
    return try_pop_core (value, eof_or_aborted, false);
  }

  template<typename T>
  bool thread_safe_queue<T>::push_slow (const T &value, const interrupt &interrupt_check)
  {
    bool closed_or_aborted = false;

    for (;;)
      {
	/* Dekker step 1: publish waiter count before re-checking queue state. */
	m_full_waiters.fetch_add (1, std::memory_order_seq_cst);

	if (try_push_core (value, closed_or_aborted, false))
	  {
	    m_full_waiters.fetch_sub (1, std::memory_order_relaxed);
	    return true;
	  }
	if (closed_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    m_full_waiters.fetch_sub (1, std::memory_order_relaxed);
	    return false;
	  }

	{
	  std::unique_lock<std::mutex> lock (m_mutex);
	  if (try_push_core (value, closed_or_aborted, true))
	    {
	      lock.unlock ();
	      m_full_waiters.fetch_sub (1, std::memory_order_relaxed);
	      return true;
	    }
	  if (closed_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
	    {
	      lock.unlock ();
	      m_full_waiters.fetch_sub (1, std::memory_order_relaxed);
	      return false;
	    }

	  /* Event-driven wait: woken by try_pop_core() via Dekker waiter check or by abort(). */
	  m_not_full.wait (lock);
	}

	m_full_waiters.fetch_sub (1, std::memory_order_relaxed);

	if (try_push_core (value, closed_or_aborted, false))
	  {
	    return true;
	  }
	if (closed_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    return false;
	  }
      }
  }

  template<typename T>
  bool thread_safe_queue<T>::pop_slow (T &value, const interrupt &interrupt_check)
  {
    bool eof_or_aborted = false;

    for (;;)
      {
	/* Dekker step 1: publish waiter count before re-checking queue state. */
	m_empty_waiters.fetch_add (1, std::memory_order_seq_cst);

	if (try_pop_core (value, eof_or_aborted, false))
	  {
	    m_empty_waiters.fetch_sub (1, std::memory_order_relaxed);
	    return true;
	  }
	if (eof_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    m_empty_waiters.fetch_sub (1, std::memory_order_relaxed);
	    return false;
	  }

	{
	  std::unique_lock<std::mutex> lock (m_mutex);
	  if (try_pop_core (value, eof_or_aborted, true))
	    {
	      lock.unlock ();
	      m_empty_waiters.fetch_sub (1, std::memory_order_relaxed);
	      return true;
	    }
	  if (eof_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
	    {
	      lock.unlock ();
	      m_empty_waiters.fetch_sub (1, std::memory_order_relaxed);
	      return false;
	    }

	  /* Event-driven wait: woken by try_push_core() via Dekker waiter check, push_last(), or abort(). */
	  m_not_empty.wait (lock);
	}

	m_empty_waiters.fetch_sub (1, std::memory_order_relaxed);

	if (try_pop_core (value, eof_or_aborted, false))
	  {
	    return true;
	  }
	if (eof_or_aborted || interrupt_check.get_code () != interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    return false;
	  }
      }
  }

  template<typename T>
  void thread_safe_queue<T>::push_last ()
  {
    {
      std::lock_guard<std::mutex> lock (m_mutex);
      m_push_completed.store (true, std::memory_order_release);
    }
    m_not_empty.notify_all ();
  }

  template<typename T>
  void thread_safe_queue<T>::abort ()
  {
    {
      std::lock_guard<std::mutex> lock (m_mutex);
      m_aborted.store (true, std::memory_order_release);
    }
    m_not_empty.notify_all ();
    m_not_full.notify_all ();
  }

  template<typename T>
  bool thread_safe_queue<T>::is_push_completed () const
  {
    return m_push_completed.load (std::memory_order_acquire);
  }

  template<typename T>
  bool thread_safe_queue<T>::is_aborted () const
  {
    return m_aborted.load (std::memory_order_acquire);
  }

  template<typename T>
  bool thread_safe_queue<T>::is_empty () const
  {
    std::uint64_t deq = m_dequeue_pos.load (std::memory_order_acquire);
    std::uint64_t enq = m_enqueue_pos.load (std::memory_order_acquire);
    return deq >= enq;
  }

  template<typename T>
  bool thread_safe_queue<T>::is_full () const
  {
    std::uint64_t deq = m_dequeue_pos.load (std::memory_order_acquire);
    std::uint64_t enq = m_enqueue_pos.load (std::memory_order_acquire);
    return (enq > deq) && ((enq - deq) >= m_capacity);
  }

  template<typename T>
  std::size_t thread_safe_queue<T>::size () const
  {
    std::uint64_t deq = m_dequeue_pos.load (std::memory_order_acquire);
    std::uint64_t enq = m_enqueue_pos.load (std::memory_order_acquire);
    return (enq > deq) ? static_cast<std::size_t> (enq - deq) : 0;
  }

  template<typename T>
  std::size_t thread_safe_queue<T>::capacity () const
  {
    return m_capacity;
  }

  template<typename T>
  void thread_safe_queue<T>::reset_queue ()
  {
    std::lock_guard<std::mutex> lock (m_mutex);
    for (std::size_t i = 0; i < m_capacity; ++i)
      {
	m_slots[i].sequence.store (static_cast<std::uint64_t> (i), std::memory_order_relaxed);
      }
    m_enqueue_pos.store (0, std::memory_order_release);
    m_dequeue_pos.store (0, std::memory_order_release);
    m_push_completed.store (false, std::memory_order_release);
    m_aborted.store (false, std::memory_order_release);
    m_not_empty.notify_all ();
    m_not_full.notify_all ();
  }
}

template class parallel_query::thread_safe_queue<parallel_query_execute::job>;
template class parallel_query::thread_safe_queue<void *>;
