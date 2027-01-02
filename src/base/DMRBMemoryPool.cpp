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
 * DMRBMemoryPool.cpp
 */

#include "DMRBMemoryPool.hpp"

#include <cstring>
#include <cstddef>
#include <iterator>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubbase
{
  DMRBMemoryPool::DMRBMemoryPool (std::size_t capacity)
    : DMRB<false> (capacity)
    , m_free (shmem_heap_id_unlimited (SHMEM_ID_COMM_BUF))
  {
  }

  DMRBMemoryPool::DMRBMemoryPool ()
    : DMRB<false> ()
    , m_free (shmem_heap_id_unlimited (SHMEM_ID_COMM_BUF))
  {
  }

  DMRBMemoryPool::~DMRBMemoryPool ()
  {
  }

  void DMRBMemoryPool::reset ()
  {
    m_head = 0;
    m_tail = 0;
    m_in_use = 0;
    m_free.clear ();
  }

  cubbase::span<std::byte> DMRBMemoryPool::buffer ()
  {
    std::size_t length;
    std::byte *ptr;

    length = m_size - (m_head - m_tail);
    ptr = static_cast<std::byte *> (m_base) + (m_head & m_mask);
    return { ptr, length };
  }

  void DMRBMemoryPool::restore (cubbase::span<std::byte> &mem)
  {
    std::uint64_t order, size;
    free_list_type::iterator it;

    order = m_tail + ((m_size - (m_tail & m_mask) + ((reinterpret_cast<std::uintptr_t> (mem.data ()) -
		       reinterpret_cast<std::uintptr_t> (m_base)) & m_mask)) & m_mask);
    size = mem.size ();
    assert (m_in_use > 0);
    m_in_use--;

    if (order != m_tail)
      {
	/* packets are mostly freed in the order in which they came: look from the end */
	for (it = m_free.end (); it != m_free.begin () && std::prev (it)->first > order; --it)
	  {
	  }
	assert (it == m_free.begin () || std::prev (it)->first + std::prev (it)->second <= order);
	assert (it == m_free.end () || order + size <= it->first);

	/* join it with both neighbours: each entry then has a packet in use in front of it, which bounds the list */
	bool joins_prev = it != m_free.begin () && std::prev (it)->first + std::prev (it)->second == order;
	bool joins_next = it != m_free.end () && order + size == it->first;
	if (joins_prev && joins_next)
	  {
	    std::prev (it)->second += size + it->second;
	    m_free.erase (it);
	  }
	else if (joins_prev)
	  {
	    std::prev (it)->second += size;
	  }
	else if (joins_next)
	  {
	    it->first = order;
	    it->second += size;
	  }
	else
	  {
	    /* commit () reserves one slot per packet in use, so restore () never allocates. */
	    assert (m_free.size () < m_free.capacity ());
	    m_free.emplace (it, order, size);
	  }
	return ;
      }

    it = m_free.begin ();
    assert (it == m_free.end () || order + size <= it->first);
    if (it != m_free.end () && order + size == it->first)
      {
	size += it->second;
	m_free.erase (it);
      }

    this->consume (size);
  }

  bool DMRBMemoryPool::is_in (cubbase::span<std::byte> &mem)
  {
    std::uintptr_t base, addr;

    base = reinterpret_cast<std::uintptr_t> (m_base);
    addr = reinterpret_cast<std::uintptr_t> (mem.data ());

    return (addr >= base && addr < base + m_size * 2);
  }

  bool DMRBMemoryPool::is_in (std::byte *ptr)
  {
    std::uintptr_t base, addr;

    base = reinterpret_cast<std::uintptr_t> (m_base);
    addr = reinterpret_cast<std::uintptr_t> (ptr);

    return (addr >= base && addr < base + m_size * 2);
  }

  cubbase::span<std::byte> DMRBMemoryPool::reserve (std::size_t length)
  {
    assert_release (false);
    return { nullptr, 0 };
  }

  void DMRBMemoryPool::commit (std::size_t length)
  {
    assert (m_tail <= m_head);
    assert ((m_head - m_tail) + length <= m_size);
    /* Reserve room for out-of-order restores here so release_packet () never allocates under cmutex. */
    if (m_free.capacity () <= m_in_use)
      {
	std::size_t next_cap = m_free.capacity () * 2;
	m_free.reserve (next_cap > m_in_use + 1 ? next_cap : m_in_use + 1);
      }
    this->m_head += length;
    m_in_use++;
  }

  void DMRBMemoryPool::consume (std::size_t length)
  {
    assert (m_tail <= m_head);
    assert (length <= (m_head - m_tail));
    this->m_tail += length;
  }

  cubbase::span<const std::byte> DMRBMemoryPool::peek () const
  {
    assert_release (false);
    return { nullptr, 0 };
  }
}

