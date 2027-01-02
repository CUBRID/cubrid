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
 * vacuum_block_data_queue.hpp - Hands log blocks over from the log appender to the vacuum master
 *
 *   The appender may not wait for the master: it holds log_Gl.prior_info.prior_lsa_mutex, and the master needs that
 *   mutex to log the blocks it consumes. A block may not be dropped either: once a later block is in vacuum data, no
 *   restart looks for the dropped one (CBRD-28863). So a block that does not fit in the ring goes to an overflow list,
 *   and the ring is not used again until the master has emptied that list, which keeps the blocks in order.
 *
 *   If the list cannot grow, the queue stops: it refuses that block and every later one. The caller must then keep the
 *   refused blocks reachable for the next restart. Refusing the later blocks is what makes that possible.
 *
 *   Calls that store must be serialized by the caller, and only one thread may consume at a time. The two sides may run
 *   at the same time.
 */

#ifndef _VACUUM_BLOCK_DATA_QUEUE_HPP_
#define _VACUUM_BLOCK_DATA_QUEUE_HPP_

#include "lockfree_circular_queue.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <new>

template <typename T, typename OverflowAllocator = std::allocator<T>>
class vacuum_block_data_queue
{
  public:
    explicit vacuum_block_data_queue (std::size_t ring_capacity, std::uintptr_t ring_heap_id = 0,
				      const OverflowAllocator &alloc = OverflowAllocator ())
      : m_ring (ring_capacity, ring_heap_id),
	m_overflow (alloc)
    {
    }

    vacuum_block_data_queue (const vacuum_block_data_queue &) = delete;
    vacuum_block_data_queue &operator= (const vacuum_block_data_queue &) = delete;

    /* Stores element in the ring, or in the overflow list. False if the queue is stopped, now or by an earlier call. */
    bool
    produce (const T &element)
    {
      if (m_is_stopped)
	{
	  return false;
	}
      if (produce_to_ring (element))
	{
	  return true;
	}

      std::lock_guard<std::mutex> lock (m_overflow_mutex);
      const bool is_first = m_overflow.empty ();
      try
	{
	  m_overflow.push_back (element);
	}
      catch (const std::bad_alloc &)
	{
	  m_is_stopped = true;
	  return false;
	}
      m_overflow_size = m_overflow.size ();
      if (is_first)
	{
	  ++m_overflow_start_count;
	}
      return true;
    }

    /* Stores element only if the ring can take it. For a caller that can consume and try again. */
    bool
    produce_to_ring (const T &element)
    {
      return m_overflow_size == 0 && m_ring.produce (element);
    }

    /* Takes the oldest element. As with the ring, element may change even if this returns false. */
    bool
    consume (T &element)
    {
      if (m_ring.consume (element))
	{
	  return true;
	}
      if (m_overflow_size == 0)
	{
	  return false;
	}

      std::lock_guard<std::mutex> lock (m_overflow_mutex);
      /* The ring may have filled up and overflowed after it was found empty. Its elements are older than the list's. */
      if (m_ring.consume (element))
	{
	  return true;
	}
      element = m_overflow.front ();
      m_overflow.pop_front ();
      m_overflow_size = m_overflow.size ();
      return true;
    }

    /* Exact only while no other thread stores. */
    bool
    is_empty () const
    {
      return m_ring.is_empty () && m_overflow_size == 0;
    }

    bool
    is_half_full ()
    {
      return m_overflow_size > 0 || m_ring.is_half_full ();
    }

    /* How many times the overflow list went from empty to not empty. */
    std::uint64_t
    get_overflow_start_count () const
    {
      return m_overflow_start_count;
    }

  private:
    lockfree::circular_queue<T> m_ring;
    std::deque<T, OverflowAllocator> m_overflow;	/* protected by m_overflow_mutex */
    std::mutex m_overflow_mutex;
    std::atomic<std::size_t> m_overflow_size { 0 };	/* read without the mutex, written while holding it */
    std::atomic<std::uint64_t> m_overflow_start_count { 0 };
    std::atomic<bool> m_is_stopped { false };
};

#endif /* _VACUUM_BLOCK_DATA_QUEUE_HPP_ */
