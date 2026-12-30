/*
 * Copyright 2008 Search Solution Corporation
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
 * evict_oldest_heap.hpp - Fixed-capacity stack max-heap keeping the Cap oldest eviction candidates.
 */

#ifndef _EVICT_OLDEST_HEAP_HPP_
#define _EVICT_OLDEST_HEAP_HPP_

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace cubmem
{
  template <typename T, std::size_t Cap = 64>
  class oldest_candidate_heap
  {
    public:
      struct item
      {
	T value;
	int64_t time_key;
	uint64_t count_key;
      };

      static inline bool older (const item &a, const item &b) noexcept
      {
	if (a.time_key != b.time_key)
	  {
	    return a.time_key < b.time_key;
	  }
	return a.count_key < b.count_key;
      }

      void push (const T &val, int64_t time_key, uint64_t count_key = 0) noexcept
      {
	item cand { val, time_key, count_key };
	if (m_size < Cap)
	  {
	    m_items[m_size++] = cand;
	    std::push_heap (m_items, m_items + m_size, older);
	  }
	else if (older (cand, m_items[0]))
	  {
	    std::pop_heap (m_items, m_items + m_size, older);
	    m_items[m_size - 1] = cand;
	    std::push_heap (m_items, m_items + m_size, older);
	  }
      }

      void sort_oldest_first () noexcept
      {
	std::sort_heap (m_items, m_items + m_size, older);
      }

      std::size_t size () const noexcept
      {
	return m_size;
      }

      bool empty () const noexcept
      {
	return m_size == 0;
      }

      const item &operator[] (std::size_t i) const noexcept
      {
	return m_items[i];
      }

    private:
      item m_items[Cap];
      std::size_t m_size = 0;
  };
} // namespace cubmem

#endif /* _EVICT_OLDEST_HEAP_HPP_ */
