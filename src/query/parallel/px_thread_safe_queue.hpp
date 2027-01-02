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
 * px_thread_safe_queue.hpp - bounded lock-free MPMC ring queue with Dekker condvar fallback
 */

#ifndef _PX_THREAD_SAFE_QUEUE_HPP_
#define _PX_THREAD_SAFE_QUEUE_HPP_

#include <cstddef>
#include <cstdint>
#include <vector>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include "px_interrupt.hpp"
#include "memory_segment.h"

namespace parallel_query
{
  template<typename T>
  struct alignas (64) slot
  {
    std::atomic<std::uint64_t> sequence;
    T data;

    slot () : sequence (0), data () {}
  };

  template<typename T>
  class thread_safe_queue
  {
    public:
      explicit thread_safe_queue (std::size_t capacity = 1024,
				  cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR));
      ~thread_safe_queue ();

      thread_safe_queue (const thread_safe_queue &) = delete;
      thread_safe_queue &operator= (const thread_safe_queue &) = delete;

      bool push (const T &value, const interrupt &interrupt_check = interrupt ());
      bool pop (T &value, const interrupt &interrupt_check = interrupt ());
      bool try_push (const T &value);
      bool try_pop (T &value);
      void push_last ();
      void abort ();
      bool is_push_completed () const;
      bool is_aborted () const;
      bool is_empty () const;
      bool is_full () const;
      std::size_t size () const;
      std::size_t capacity () const;
      void reset_queue ();

    private:
      cubmem::vector<slot<T>> m_slots;
      std::size_t m_capacity;
      std::size_t m_mask;

      alignas (64) std::atomic<std::uint64_t> m_enqueue_pos;
      alignas (64) std::atomic<std::uint64_t> m_dequeue_pos;
      alignas (64) std::atomic<std::uint32_t> m_empty_waiters;
      alignas (64) std::atomic<std::uint32_t> m_full_waiters;
      alignas (64) std::atomic<bool> m_push_completed;
      std::atomic<bool> m_aborted;

      mutable std::mutex m_mutex;
      std::condition_variable m_not_empty;
      std::condition_variable m_not_full;

      bool try_push_core (const T &value, bool &closed_or_aborted, bool lock_held);
      bool try_pop_core (T &value, bool &eof_or_aborted, bool lock_held);
      bool push_slow (const T &value, const interrupt &interrupt_check);
      bool pop_slow (T &value, const interrupt &interrupt_check);
  };
}

#endif
