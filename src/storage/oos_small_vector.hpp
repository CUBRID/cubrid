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
 * oos_small_vector.hpp - Small-buffer-optimized vector for trivially copyable OOS types
 */

#ifndef _OOS_SMALL_VECTOR_HPP_
#define _OOS_SMALL_VECTOR_HPP_

#include "memory_private_allocator.hpp"
#include "span.hpp"

#include <cassert>
#include <cstddef>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

template <typename T, std::size_t InlineCapacity>
class oos_small_vector
{
    static_assert (InlineCapacity > 0, "InlineCapacity must be positive");
    static_assert (std::is_trivially_copyable<T>::value &&std::is_trivially_destructible<T>::value,
		   "oos_small_vector requires trivially copyable and destructible element types");

  public:
    using value_type = T;
    using size_type = std::size_t;
    using iterator = T *;
    using const_iterator = const T *;

    oos_small_vector () noexcept
      : m_heap (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE))
    {}
    explicit oos_small_vector (cubmem::heap_id heap_id) noexcept
      : m_heap (heap_id)
    {}
    ~oos_small_vector () = default;

    oos_small_vector (const oos_small_vector &) = delete;
    oos_small_vector &operator= (const oos_small_vector &) = delete;

    oos_small_vector (oos_small_vector &&other) noexcept
      : m_size (0)
      , m_on_heap (other.m_on_heap)
      , m_heap (other.m_heap.get_heap_id ())
    {
      if (other.m_on_heap)
	{
	  m_heap = std::move (other.m_heap);
	  other.m_on_heap = false;
	  other.m_size = 0;
	}
      else
	{
	  m_size = other.m_size;
	  const T *src = other.inline_cptr ();
	  T *dst = raw_inline_ptr ();
	  for (std::size_t i = 0; i < m_size; ++i)
	    {
	      ::new (static_cast<void *> (dst + i)) T (src[i]);
	    }
	  other.m_size = 0;
	}
    }

    oos_small_vector &operator= (oos_small_vector &&) = delete;

    T *data () noexcept
    {
      return m_on_heap ? m_heap.data () : inline_ptr ();
    }

    const T *data () const noexcept
    {
      return m_on_heap ? m_heap.data () : inline_cptr ();
    }

    std::size_t size () const noexcept
    {
      return m_on_heap ? m_heap.size () : m_size;
    }

    bool empty () const noexcept
    {
      return size () == 0;
    }

    T &operator[] (std::size_t i) noexcept
    {
      assert (i < size ());
      return data ()[i];
    }

    const T &operator[] (std::size_t i) const noexcept
    {
      assert (i < size ());
      return data ()[i];
    }

    iterator begin () noexcept
    {
      return data ();
    }

    iterator end () noexcept
    {
      return data () + size ();
    }

    const_iterator begin () const noexcept
    {
      return data ();
    }

    const_iterator end () const noexcept
    {
      return data () + size ();
    }

    void clear () noexcept
    {
      if (m_on_heap)
	{
	  m_heap.clear ();
	}
      else
	{
	  m_size = 0;
	}
    }

    void reserve (std::size_t cap)
    {
      if (m_on_heap)
	{
	  m_heap.reserve (cap);
	  return;
	}
      if (cap <= InlineCapacity)
	{
	  return;
	}
      cubmem::vector<T> tmp (m_heap.get_heap_id ());
      tmp.reserve (cap);
      const T *src = inline_cptr ();
      for (std::size_t i = 0; i < m_size; ++i)
	{
	  tmp.push_back (src[i]);
	}
      m_heap.swap (tmp);
      m_on_heap = true;
      m_size = 0;
    }

    void resize (std::size_t n)
    {
      if (m_on_heap)
	{
	  m_heap.resize (n);
	  return;
	}
      if (n <= InlineCapacity)
	{
	  T *dst = raw_inline_ptr ();
	  for (std::size_t i = m_size; i < n; ++i)
	    {
	      ::new (static_cast<void *> (dst + i)) T ();
	    }
	  m_size = n;
	  return;
	}
      cubmem::vector<T> tmp (m_heap.get_heap_id ());
      tmp.resize (n);
      if (m_size > 0)
	{
	  std::memcpy (tmp.data (), inline_cptr (), m_size * sizeof (T));
	}
      m_heap.swap (tmp);
      m_on_heap = true;
      m_size = 0;
    }

    void push_back (const T &v)
    {
      if (m_on_heap)
	{
	  m_heap.push_back (v);
	  return;
	}
      if (m_size < InlineCapacity)
	{
	  ::new (static_cast<void *> (raw_inline_ptr () + m_size)) T (v);
	  ++m_size;
	  return;
	}
      cubmem::vector<T> tmp (m_heap.get_heap_id ());
      tmp.reserve (InlineCapacity * 2);
      const T *src = inline_cptr ();
      for (std::size_t i = 0; i < m_size; ++i)
	{
	  tmp.push_back (src[i]);
	}
      tmp.push_back (v);
      m_heap.swap (tmp);
      m_on_heap = true;
      m_size = 0;
    }

    std::size_t heap_capacity_bytes () const noexcept
    {
      return m_on_heap ? m_heap.capacity () * sizeof (T) : 0;
    }

    cubbase::span<T> span () noexcept
    {
      return cubbase::span<T> (data (), size ());
    }

    cubbase::span<const T> span () const noexcept
    {
      return cubbase::span<const T> (data (), size ());
    }

    cubbase::span<const T> cspan () const noexcept
    {
      return cubbase::span<const T> (data (), size ());
    }

  private:
    T *raw_inline_ptr () noexcept
    {
      return reinterpret_cast<T *> (m_inline);
    }

    T *inline_ptr () noexcept
    {
      return std::launder (reinterpret_cast<T *> (m_inline));
    }

    const T *inline_cptr () const noexcept
    {
      return std::launder (reinterpret_cast<const T *> (m_inline));
    }

    alignas (T) unsigned char m_inline[sizeof (T) * InlineCapacity];
    std::size_t m_size = 0;
    bool m_on_heap = false;
    cubmem::vector<T> m_heap;
};

#endif /* _OOS_SMALL_VECTOR_HPP_ */
