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

//
// memory_private_allocator.hpp - extension to memory_alloc.h private allocation
//

#ifndef _MEMORY_PRIVATE_ALLOCATOR_HPP_
#define _MEMORY_PRIVATE_ALLOCATOR_HPP_

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <forward_list>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <list>
#include <map>
#include <ostream>
#include <queue>
#include <set>
#include <stack>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mem_block.hpp"
#include "memory_alloc.h"
#include "memory_segment.h"

// forward definitions
namespace cubthread
{
  class entry;
};

namespace cubmem
{
  /* private_allocator -
   *
   *  Implementation of C++ allocator concept using CUBRID private allocator.
   *
   *
   *
   *  Templates:
   *
   *      T: base allocation type.
   *
   *
   *  How to use:
   *
   *      Specialize template classes/functions that require dynamic memory allocation.
   *
   *
   *  note:
   *
   *    1. Cannot be used with typenames T that overload operator &
   */
  template <typename T>
  class private_allocator
  {
    public:
      /* standard allocator type definitions */
      typedef T value_type;
      typedef value_type *pointer;
      typedef const value_type *const_pointer;
      typedef value_type &reference;
      typedef const value_type &const_reference;
      typedef size_t size_type;
      typedef ptrdiff_t difference_type;

      /* convert an allocator<T> to allocator<U> */
      template <typename U>
      struct rebind
      {
	typedef private_allocator<U> other;
      };

      inline explicit private_allocator (cubthread::entry *thread_p = NULL);
      inline ~private_allocator ();
      inline explicit private_allocator (const private_allocator &other);
      template <typename U>
      inline explicit private_allocator (const private_allocator<U> &other);

      /* address */
      inline pointer address (reference r)
      {
	return &r;
      }
      inline const_pointer address (const_reference r)
      {
	return &r;
      }

      /* memory allocation */
      inline pointer allocate (size_type count);
      inline void deallocate (pointer p, size_type ignored = 0);

      /* maximum number of allocations */
      size_type max_size () const;

      /* construction/destruction */
      inline void construct (pointer p, const_reference t);
      inline void destroy (pointer p);

      /* db_private_alloc accessors */
      cubthread::entry *get_thread_entry () const;
      HL_HEAPID get_heapid () const;

    private:

      cubthread::entry *m_thread_p;
      HL_HEAPID m_heapid;
  };

  /* interchangeable only when both allocators target the same owner heap */
  template <typename T, typename U>
  bool
  operator== (const private_allocator<T> &a, const private_allocator<U> &b)
  {
    return a.get_heapid () == b.get_heapid ();
  }

  template <typename T, typename U>
  bool
  operator!= (const private_allocator<T> &a, const private_allocator<U> &b)
  {
    return a.get_heapid () != b.get_heapid ();
  }

#if !defined (CS_MODE)
  /* heap_allocator - stateful C++17 allocator targeting any tagged HL_HEAPID (Owners 1..5). */
  template <typename T>
  class heap_allocator
  {
    public:
      using value_type = T;
      using pointer = T *;
      using const_pointer = const T *;
      using reference = T &;
      using const_reference = const T &;
      using size_type = size_t;
      using difference_type = ptrdiff_t;
      using propagate_on_container_move_assignment = std::true_type;
      using propagate_on_container_swap = std::true_type;

      template <typename U>
      struct rebind
      {
	using other = heap_allocator<U>;
      };

      explicit heap_allocator (HL_HEAPID heap_id) noexcept
	: m_heap_id (heap_id)
      {
      }

      template <typename U>
      heap_allocator (const heap_allocator<U> &other) noexcept
	: m_heap_id (other.get_heapid ())
      {
      }

      size_type max_size () const noexcept
      {
	return SIZE_MAX / sizeof (T);
      }

      template <typename U, typename... Args>
      void construct (U *p, Args &&... args)
      {
	::new (const_cast<void *> (static_cast<const volatile void *> (p))) U (std::forward<Args> (args)...);
      }

      template <typename U>
      void destroy (U *p) noexcept
      {
	p->~U ();
      }

      T *allocate (size_t count)
      {
	if (count > SIZE_MAX / sizeof (T))
	  {
	    throw std::bad_alloc ();
	  }
	size_t bytes = count * sizeof (T);
	void *p = (alignof (T) > 16U) ? memseg_alloc_aligned_throwing (m_heap_id, alignof (T), bytes)
		  : memseg_alloc_throwing (m_heap_id, bytes);
	if (p == nullptr && bytes > 0)
	  {
	    throw std::bad_alloc ();
	  }
	return static_cast<T *> (p);
      }

      void deallocate (T *p, size_t) noexcept
      {
	if (p != nullptr)
	  {
	    (void) memseg_free (m_heap_id, const_cast<void *> (static_cast<const void *> (p)));
	  }
      }

      HL_HEAPID get_heapid () const noexcept
      {
	return m_heap_id;
      }

    private:
      HL_HEAPID m_heap_id;
  };

  template <typename T, typename U>
  inline bool
  operator== (const heap_allocator<T> &a, const heap_allocator<U> &b) noexcept
  {
    return a.get_heapid () == b.get_heapid ();
  }

  template <typename T, typename U>
  inline bool
  operator!= (const heap_allocator<T> &a, const heap_allocator<U> &b) noexcept
  {
    return a.get_heapid () != b.get_heapid ();
  }

  /* Shared-heap allocator that stays accounted in held_bytes/memmon but bypasses shared_memory_limit refusal,
   * for containers that become permanently corrupted on push OOM (e.g., tbb::concurrent_queue). */
  template <typename T>
  class unbounded_heap_allocator
  {
    public:
      using value_type = T;
      using pointer = T *;
      using const_pointer = const T *;
      using reference = T &;
      using const_reference = const T &;
      using size_type = size_t;
      using difference_type = ptrdiff_t;
      using propagate_on_container_move_assignment = std::true_type;
      using propagate_on_container_swap = std::true_type;

      template <typename U>
      struct rebind
      {
	using other = unbounded_heap_allocator<U>;
      };

      explicit unbounded_heap_allocator (HL_HEAPID heap_id) noexcept
	: m_heap_id (heap_id)
      {
      }

      template <typename U>
      unbounded_heap_allocator (const unbounded_heap_allocator<U> &other) noexcept
	: m_heap_id (other.get_heapid ())
      {
      }

      size_type max_size () const noexcept
      {
	return SIZE_MAX / sizeof (T);
      }

      template <typename U, typename... Args>
      void construct (U *p, Args &&... args)
      {
	::new (const_cast<void *> (static_cast<const volatile void *> (p))) U (std::forward<Args> (args)...);
      }

      template <typename U>
      void destroy (U *p) noexcept
      {
	p->~U ();
      }

      T *allocate (size_t count)
      {
	if (count > SIZE_MAX / sizeof (T))
	  {
	    throw std::bad_alloc ();
	  }
	size_t bytes = count * sizeof (T);
	void *p = (alignof (T) > 16U) ? memseg_alloc_aligned_no_limit (m_heap_id, alignof (T), bytes)
		  : memseg_alloc_no_limit (m_heap_id, bytes);
	if (p == nullptr && bytes > 0)
	  {
	    throw std::bad_alloc ();
	  }
	return static_cast<T *> (p);
      }

      void deallocate (T *p, size_t) noexcept
      {
	if (p != nullptr)
	  {
	    (void) memseg_free (m_heap_id, const_cast<void *> (static_cast<const void *> (p)));
	  }
      }

      HL_HEAPID get_heapid () const noexcept
      {
	return m_heap_id;
      }

    private:
      HL_HEAPID m_heap_id;
  };

  template <typename T, typename U>
  inline bool
  operator== (const unbounded_heap_allocator<T> &a, const unbounded_heap_allocator<U> &b) noexcept
  {
    return a.get_heapid () == b.get_heapid ();
  }

  template <typename T, typename U>
  inline bool
  operator!= (const unbounded_heap_allocator<T> &a, const unbounded_heap_allocator<U> &b) noexcept
  {
    return a.get_heapid () != b.get_heapid ();
  }

  /* Over-aligned, exception-safe object allocation/deallocation on any tagged HL_HEAPID (Owners 1..5). */
  template <typename T, typename... Args>
  inline T *
  alloc_new (HL_HEAPID heap_id, Args &&... args)
  {
    void *p = (alignof (T) > 16U) ? memseg_alloc_aligned (heap_id, alignof (T), sizeof (T))
	      : memseg_alloc (heap_id, sizeof (T));
    if (p == nullptr)
      {
	return nullptr;
      }
    try
      {
	return ::new (static_cast<T *> (p)) T (std::forward<Args> (args)...);
      }
    catch (...)
      {
	(void) memseg_free (heap_id, p);
	throw;
      }
  }

  template <typename T>
  inline void
  alloc_delete (HL_HEAPID heap_id, T *ptr) noexcept
  {
    if (ptr != nullptr)
      {
	ptr->~T ();
	(void) memseg_free (heap_id, const_cast<void *> (static_cast<const void *> (ptr)));
      }
  }

  template <typename T>
  inline T *
  alloc_new_array (HL_HEAPID heap_id, size_t count, bool throwing = false)
  {
    if (count == 0)
      {
	return nullptr;
      }
    const size_t hdr = (alignof (T) > sizeof (size_t)) ? alignof (T) : sizeof (size_t);
    if (count > (SIZE_MAX - hdr) / sizeof (T))
      {
	if (throwing)
	  {
	    throw std::bad_alloc ();
	  }
	return nullptr;
      }
    size_t bytes = hdr + count * sizeof (T);
    void *mem;
    if (throwing)
      {
	mem = (alignof (T) > 16U) ? memseg_alloc_aligned_throwing (heap_id, alignof (T), bytes)
	      : memseg_alloc_throwing (heap_id, bytes);
      }
    else
      {
	mem = (alignof (T) > 16U) ? memseg_alloc_aligned (heap_id, alignof (T), bytes)
	      : memseg_alloc (heap_id, bytes);
      }
    char *raw = static_cast<char *> (mem);
    if (raw == nullptr)
      {
	if (throwing)
	  {
	    throw std::bad_alloc ();
	  }
	return nullptr;
      }
    *reinterpret_cast<size_t *> (raw) = count;
    T *arr = reinterpret_cast<T *> (raw + hdr);
    size_t i = 0;
    try
      {
	for (; i < count; i++)
	  {
	    ::new (arr + i) T ();
	  }
      }
    catch (...)
      {
	for (size_t j = i; j > 0; j--)
	  {
	    arr[j - 1].~T ();
	  }
	(void) memseg_free (heap_id, raw);
	throw;
      }
    return arr;
  }

  template <typename T>
  inline void
  alloc_delete_array (HL_HEAPID heap_id, T *arr) noexcept
  {
    if (arr != nullptr)
      {
	const size_t hdr = (alignof (T) > sizeof (size_t)) ? alignof (T) : sizeof (size_t);
	char *raw = const_cast<char *> (reinterpret_cast<const char *> (arr) - hdr);
	size_t count = *reinterpret_cast<const size_t *> (raw);
	for (size_t j = count; j > 0; j--)
	  {
	    arr[j - 1].~T ();
	  }
	(void) memseg_free (heap_id, raw);
      }
  }
#endif /* !CS_MODE */

#if defined (SERVER_MODE)
  inline cubmem::heap_id
  req_heap_id (shmem_id_t fallback_id) noexcept
  {
    HL_HEAPID hid = db_get_request_heap ();
    return cubmem::heap_id ((hid != 0) ? hid : shmem_get_heap_id_inline (fallback_id));
  }

  inline cubmem::heap_id
  req_heap_id (HL_HEAPID private_heap_id, shmem_id_t fallback_id) noexcept
  {
#if !defined (NDEBUG)
    if (private_heap_id == MEMSEG_SYS_MALLOC_ID)
      {
	return cubmem::heap_id (private_heap_id);
      }
#endif
    return cubmem::heap_id ((private_heap_id != 0 && (private_heap_id & MEMSEG_TAG_MASK) == 0)
			    ? private_heap_id : shmem_get_heap_id_inline (fallback_id));
  }
#else /* !SERVER_MODE */
  inline cubmem::heap_id
  req_heap_id (shmem_id_t) noexcept
  {
    return cubmem::heap_id ((UINTPTR) 0);
  }

  inline cubmem::heap_id
  req_heap_id (HL_HEAPID, shmem_id_t) noexcept
  {
    return cubmem::heap_id ((UINTPTR) 0);
  }
#endif /* !SERVER_MODE */

#if defined (SERVER_MODE)
  template <typename T>
  using alloc_type = heap_allocator<T>;

  template <typename T>
  inline alloc_type<T>
  alloc_of (cubmem::heap_id heap_id) noexcept
  {
    return heap_allocator<T> (heap_id);
  }

  template <typename Alloc>
  inline cubmem::heap_id
  heap_id_of (const Alloc &a) noexcept
  {
    return cubmem::heap_id (a.get_heapid ());
  }
#else /* !SERVER_MODE */
  template <typename T>
  using alloc_type = std::allocator<T>;

  template <typename T>
  inline alloc_type<T>
  alloc_of (cubmem::heap_id) noexcept
  {
    return std::allocator<typename std::remove_const<T>::type> ();
  }

  template <typename Alloc>
  inline cubmem::heap_id
  heap_id_of (const Alloc &) noexcept
  {
    return cubmem::heap_id ((UINTPTR) 0);
  }
#endif /* !SERVER_MODE */

  inline cubmem::heap_id
  qctx_heap_id (workmem_query_ctx_t *qctx, shmem_id_t fallback_id) noexcept
  {
#if defined (SERVER_MODE)
    return (qctx != nullptr) ? cubmem::heap_id (workmem_qctx_to_heap_id (qctx)) : shmem_heap_id (fallback_id);
#else
    (void) qctx;
    (void) fallback_id;
    return cubmem::heap_id ((UINTPTR) 0);
#endif
  }

  // Unified HL_HEAPID-parameterized STL containers. Default constructors are deleted so every container names its heap.
  // Ownership rule: a private heap (cubmem::req_heap_id (...), own_heap_id) goes only to a container on the stack of
  // one function, or to a member of an object that itself never leaves one thread. A member of a struct that a task,
  // a queue, a session, or a VAL_DESCR can hold gets workmem_qctx_to_heap_id (qctx), workmem_session_to_heap_id (sheap),
  // or shmem_heap_id (<OWNER>).
  template <typename T>
  struct vector : public std::vector<T, alloc_type<T>>
  {
    using base = std::vector<T, alloc_type<T>>;
    using size_type = typename base::size_type;

    vector () = delete;
    explicit vector (cubmem::heap_id heap_id) noexcept
      : base (alloc_of<T> (heap_id)) {}
    vector (cubmem::heap_id heap_id, size_type count)
      : base (count, alloc_of<T> (heap_id)) {}
    vector (cubmem::heap_id heap_id, size_type count, const T &value)
      : base (count, value, alloc_of<T> (heap_id)) {}
    template <typename InputIt, typename = typename std::enable_if<!std::is_integral<InputIt>::value>::type>
    vector (cubmem::heap_id heap_id, InputIt first, InputIt last)
      : base (first, last, alloc_of<T> (heap_id)) {}
    vector (cubmem::heap_id heap_id, std::initializer_list<T> init)
      : base (init, alloc_of<T> (heap_id)) {}
    vector (cubmem::heap_id heap_id, const vector &other)
      : base (other, alloc_of<T> (heap_id)) {}
    vector (cubmem::heap_id heap_id, vector &&other)
      : base (std::move (other), alloc_of<T> (heap_id)) {}
    vector (const vector &) = default;
    vector (vector &&) = default;
    vector &operator= (const vector &) = default;
    vector &operator= (vector &&) = default;
    vector &operator= (std::initializer_list<T> init)
    {
      base::operator= (init);
      return *this;
    }
    cubmem::heap_id get_heap_id () const noexcept
    {
      return heap_id_of (this->get_allocator ());
    }
  };

  // Contiguous NUL-terminated buffer using memcpy/memmove/memset directly (GCC 8 std::vector with custom
  // allocators emits scalar byte loops in __uninitialized_copy_a/__uninitialized_default_n_a).
  // Empty string keeps m_data == nullptr with zero heap allocations and returns "" from data()/c_str().
  struct string
  {
      using value_type = char;
      using traits_type = std::char_traits<char>;
      using allocator_type = alloc_type<char>;
      using size_type = std::size_t;
      using difference_type = std::ptrdiff_t;
      using reference = char &;
      using const_reference = const char &;
      using pointer = char *;
      using const_pointer = const char *;
      using iterator = char *;
      using const_iterator = const char *;
      static constexpr size_type npos = std::string_view::npos;

      string () = delete;
      explicit string (cubmem::heap_id heap_id) noexcept
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0) {}
      string (cubmem::heap_id heap_id, const char *s)
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0)
      {
	if (s != nullptr)
	  {
	    assign (s, std::strlen (s));
	  }
      }
      string (cubmem::heap_id heap_id, const char *s, size_type count)
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0)
      {
	assign (s, count);
      }
      string (cubmem::heap_id heap_id, size_type count, char ch)
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0)
      {
	assign (count, ch);
      }
      string (cubmem::heap_id heap_id, std::string_view sv)
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0)
      {
	assign (sv.data (), sv.size ());
      }
      string (cubmem::heap_id heap_id, const string &other)
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0)
      {
	if (other.m_size > 0)
	  {
	    assign (other.m_data, other.m_size);
	  }
      }
      string (cubmem::heap_id heap_id, string &&other)
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0)
      {
	if (m_alloc == other.m_alloc)
	  {
	    m_data = other.m_data;
	    m_size = other.m_size;
	    m_cap = other.m_cap;
	    other.m_data = nullptr;
	    other.m_size = 0;
	    other.m_cap = 0;
	  }
	else if (other.m_size > 0)
	  {
	    assign (other.m_data, other.m_size);
	  }
      }
      string (cubmem::heap_id heap_id, const string &other, size_type pos, size_type count = npos)
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0)
      {
	if (pos > other.m_size)
	  {
	    throw std::out_of_range ("cubmem::string");
	  }
	assign (other.data () + pos, std::min (count, other.m_size - pos));
      }
      template <typename InputIt, typename = typename std::enable_if<!std::is_integral<InputIt>::value>::type>
      string (cubmem::heap_id heap_id, InputIt first, InputIt last)
	: m_alloc (alloc_of<char> (heap_id)), m_data (nullptr), m_size (0), m_cap (0)
      {
	for (; first != last; ++first)
	  {
	    push_back (*first);
	  }
      }
      string (const string &other)
	: m_alloc (other.m_alloc), m_data (nullptr), m_size (0), m_cap (0)
      {
	if (other.m_size > 0)
	  {
	    assign (other.m_data, other.m_size);
	  }
      }
      string (string &&other) noexcept
	: m_alloc (other.m_alloc), m_data (other.m_data), m_size (other.m_size), m_cap (other.m_cap)
      {
	other.m_data = nullptr;
	other.m_size = 0;
	other.m_cap = 0;
      }
      ~string ()
      {
	if (m_data != nullptr)
	  {
	    m_alloc.deallocate (m_data, m_cap);
	  }
      }
      string &operator= (const string &other)
      {
	if (this != &other)
	  {
	    if (other.m_size == 0)
	      {
		clear ();
	      }
	    else
	      {
		assign (other.m_data, other.m_size);
	      }
	  }
	return *this;
      }
      string &operator= (string &&other) noexcept
      {
	if (this != &other)
	  {
	    if (m_data != nullptr)
	      {
		m_alloc.deallocate (m_data, m_cap);
	      }
	    m_alloc = other.m_alloc;
	    m_data = other.m_data;
	    m_size = other.m_size;
	    m_cap = other.m_cap;
	    other.m_data = nullptr;
	    other.m_size = 0;
	    other.m_cap = 0;
	  }
	return *this;
      }
      string &operator= (const char *s)
      {
	return assign (s);
      }
      string &operator= (std::string_view sv)
      {
	return assign (sv.data (), sv.size ());
      }
      string &operator= (char ch)
      {
	return assign (1, ch);
      }

      allocator_type get_allocator () const noexcept
      {
	return m_alloc;
      }
      const char *c_str () const noexcept
      {
	return (m_data != nullptr) ? m_data : "";
      }
      const char *data () const noexcept
      {
	return c_str ();
      }
      char *data () noexcept
      {
	return (m_data != nullptr) ? m_data : const_cast<char *> ("");
      }
      size_type size () const noexcept
      {
	return m_size;
      }
      size_type length () const noexcept
      {
	return m_size;
      }
      bool empty () const noexcept
      {
	return m_size == 0;
      }
      size_type capacity () const noexcept
      {
	return (m_cap > 0) ? (m_cap - 1) : 0;
      }
      void reserve (size_type new_cap)
      {
	if (new_cap == 0)
	  {
	    return;
	  }
	if (new_cap >= max_bytes ())
	  {
	    throw std::length_error ("cubmem::string::reserve");
	  }
	size_type need = new_cap + 1;
	if (need > m_cap)
	  {
	    ensure_cap (need);
	  }
      }
      void clear () noexcept
      {
	if (m_data != nullptr)
	  {
	    m_size = 0;
	    m_data[0] = '\0';
	  }
      }
      void resize (size_type count)
      {
	resize (count, '\0');
      }
      void resize (size_type count, char ch)
      {
	if (count == 0)
	  {
	    clear ();
	    return;
	  }
	if (count <= m_size)
	  {
	    m_size = count;
	    m_data[m_size] = '\0';
	    return;
	  }
	if (count >= max_bytes ())
	  {
	    throw std::length_error ("cubmem::string::resize");
	  }
	size_type need = count + 1;
	if (need > m_cap)
	  {
	    ensure_cap (need);
	  }
	std::memset (m_data + m_size, ch, count - m_size);
	m_size = count;
	m_data[m_size] = '\0';
      }
      reference operator[] (size_type pos) noexcept
      {
	return m_data[pos];
      }
      const_reference operator[] (size_type pos) const noexcept
      {
	return c_str ()[pos];
      }
      reference front () noexcept
      {
	return m_data[0];
      }
      const_reference front () const noexcept
      {
	return m_data[0];
      }
      reference back () noexcept
      {
	return m_data[m_size - 1];
      }
      const_reference back () const noexcept
      {
	return m_data[m_size - 1];
      }
      iterator begin () noexcept
      {
	return m_data;
      }
      const_iterator begin () const noexcept
      {
	return m_data;
      }
      const_iterator cbegin () const noexcept
      {
	return m_data;
      }
      iterator end () noexcept
      {
	return m_data + m_size;
      }
      const_iterator end () const noexcept
      {
	return m_data + m_size;
      }
      const_iterator cend () const noexcept
      {
	return m_data + m_size;
      }
      void push_back (char ch)
      {
	if (m_size + 1 >= m_cap)
	  {
	    if (m_size + 1 >= max_bytes ())
	      {
		throw std::length_error ("cubmem::string::push_back");
	      }
	    ensure_cap (grow_cap (m_size + 2));
	  }
	m_data[m_size++] = ch;
	m_data[m_size] = '\0';
      }
      void pop_back () noexcept
      {
	if (m_size > 0)
	  {
	    --m_size;
	    m_data[m_size] = '\0';
	  }
      }
      iterator erase (const_iterator first, const_iterator last)
      {
	if (first == last)
	  {
	    return const_cast<iterator> (first);
	  }
	size_type pos = static_cast<size_type> (first - m_data);
	size_type n = static_cast<size_type> (last - first);
	if (pos + n < m_size)
	  {
	    std::memmove (m_data + pos, m_data + pos + n, m_size - pos - n);
	  }
	m_size -= n;
	m_data[m_size] = '\0';
	return m_data + pos;
      }
      string &erase (size_type pos = 0, size_type count = npos)
      {
	if (pos > m_size)
	  {
	    throw std::out_of_range ("cubmem::string::erase");
	  }
	size_type n = std::min (count, m_size - pos);
	if (n > 0)
	  {
	    erase (m_data + pos, m_data + pos + n);
	  }
	return *this;
      }
      iterator insert (const_iterator pos, char ch)
      {
	size_type off = (m_data != nullptr) ? static_cast<size_type> (pos - m_data) : 0;
	if (m_size + 1 >= m_cap)
	  {
	    if (m_size + 1 >= max_bytes ())
	      {
		throw std::length_error ("cubmem::string::insert");
	      }
	    ensure_cap (grow_cap (m_size + 2));
	  }
	if (off < m_size)
	  {
	    std::memmove (m_data + off + 1, m_data + off, m_size - off);
	  }
	m_data[off] = ch;
	++m_size;
	m_data[m_size] = '\0';
	return m_data + off;
      }
      string &insert (size_type pos, const char *s, size_type count)
      {
	if (pos > m_size)
	  {
	    throw std::out_of_range ("cubmem::string::insert");
	  }
	if (count == 0)
	  {
	    return *this;
	  }
	if (m_size == 0)
	  {
	    return assign (s, count);
	  }
	if (count >= max_bytes () - m_size)
	  {
	    throw std::length_error ("cubmem::string::insert");
	  }
	bool aliased = (s >= m_data && s < m_data + m_size);
	if (aliased)
	  {
	    string tmp (heap_id_of (m_alloc), s, count);
	    size_type need = m_size + count + 1;
	    if (need > m_cap)
	      {
		ensure_cap (grow_cap (need));
	      }
	    if (pos < m_size)
	      {
		std::memmove (m_data + pos + count, m_data + pos, m_size - pos);
	      }
	    std::memcpy (m_data + pos, tmp.m_data, count);
	  }
	else
	  {
	    size_type need = m_size + count + 1;
	    if (need > m_cap)
	      {
		ensure_cap (grow_cap (need));
	      }
	    if (pos < m_size)
	      {
		std::memmove (m_data + pos + count, m_data + pos, m_size - pos);
	      }
	    std::memcpy (m_data + pos, s, count);
	  }
	m_size += count;
	m_data[m_size] = '\0';
	return *this;
      }
      string &insert (size_type pos, const char *s)
      {
	return (s != nullptr) ? insert (pos, s, std::strlen (s)) : *this;
      }
      string &insert (size_type pos, std::string_view sv)
      {
	return insert (pos, sv.data (), sv.size ());
      }
      string &assign (const char *s, size_type count)
      {
	if (count == 0)
	  {
	    clear ();
	    return *this;
	  }
	if (m_data != nullptr && m_size > 0 && s >= m_data && s < m_data + m_size)
	  {
	    std::memmove (m_data, s, count);
	    m_size = count;
	    m_data[count] = '\0';
	    return *this;
	  }
	if (count >= max_bytes ())
	  {
	    throw std::length_error ("cubmem::string::assign");
	  }
	size_type need = count + 1;
	if (need > m_cap)
	  {
	    char *np = m_alloc.allocate (need);
	    std::memcpy (np, s, count);
	    np[count] = '\0';
	    if (m_data != nullptr)
	      {
		m_alloc.deallocate (m_data, m_cap);
	      }
	    m_data = np;
	    m_cap = need;
	    m_size = count;
	    return *this;
	  }
	std::memcpy (m_data, s, count);
	m_size = count;
	m_data[count] = '\0';
	return *this;
      }
      string &assign (const char *s)
      {
	if (s == nullptr)
	  {
	    clear ();
	    return *this;
	  }
	return assign (s, std::strlen (s));
      }
      string &assign (size_type count, char ch)
      {
	if (count == 0)
	  {
	    clear ();
	    return *this;
	  }
	if (count >= max_bytes ())
	  {
	    throw std::length_error ("cubmem::string::assign");
	  }
	size_type need = count + 1;
	if (need > m_cap)
	  {
	    char *np = m_alloc.allocate (need);
	    std::memset (np, ch, count);
	    np[count] = '\0';
	    if (m_data != nullptr)
	      {
		m_alloc.deallocate (m_data, m_cap);
	      }
	    m_data = np;
	    m_cap = need;
	    m_size = count;
	    return *this;
	  }
	std::memset (m_data, ch, count);
	m_size = count;
	m_data[count] = '\0';
	return *this;
      }
      string &assign (std::string_view sv)
      {
	return assign (sv.data (), sv.size ());
      }
      string &append (const char *s, size_type count)
      {
	if (count == 0)
	  {
	    return *this;
	  }
	if (m_size == 0)
	  {
	    return assign (s, count);
	  }
	if (count >= max_bytes () - m_size)
	  {
	    throw std::length_error ("cubmem::string::append");
	  }
	bool aliased = (s >= m_data && s < m_data + m_size);
	size_type off = aliased ? static_cast<size_type> (s - m_data) : 0;
	size_type need = m_size + count + 1;
	if (need > m_cap)
	  {
	    ensure_cap (grow_cap (need));
	  }
	const char *src = aliased ? (m_data + off) : s;
	std::memcpy (m_data + m_size, src, count);
	m_size += count;
	m_data[m_size] = '\0';
	return *this;
      }
      string &append (const char *s)
      {
	return (s != nullptr) ? append (s, std::strlen (s)) : *this;
      }
      string &append (size_type count, char ch)
      {
	if (count == 0)
	  {
	    return *this;
	  }
	if (count >= max_bytes () - m_size)
	  {
	    throw std::length_error ("cubmem::string::append");
	  }
	size_type need = m_size + count + 1;
	if (need > m_cap)
	  {
	    ensure_cap (grow_cap (need));
	  }
	std::memset (m_data + m_size, ch, count);
	m_size += count;
	m_data[m_size] = '\0';
	return *this;
      }
      string &append (std::string_view sv)
      {
	return append (sv.data (), sv.size ());
      }
      string &operator+= (std::string_view rhs)
      {
	return append (rhs.data (), rhs.size ());
      }
      string &operator+= (const char *rhs)
      {
	return append (rhs);
      }
      string &operator+= (char ch)
      {
	push_back (ch);
	return *this;
      }
      void swap (string &other) noexcept
      {
	std::swap (m_alloc, other.m_alloc);
	std::swap (m_data, other.m_data);
	std::swap (m_size, other.m_size);
	std::swap (m_cap, other.m_cap);
      }
      string substr (size_type pos = 0, size_type count = npos) const
      {
	if (pos > m_size)
	  {
	    throw std::out_of_range ("cubmem::string::substr");
	  }
	return string (heap_id_of (m_alloc), data () + pos, std::min (count, m_size - pos));
      }
      std::string_view view () const noexcept
      {
	return std::string_view (data (), m_size);
      }
      operator std::string_view () const noexcept
      {
	return view ();
      }
      size_type find (std::string_view sv, size_type pos = 0) const noexcept
      {
	return view ().find (sv, pos);
      }
      size_type find (char ch, size_type pos = 0) const noexcept
      {
	return view ().find (ch, pos);
      }
      size_type rfind (std::string_view sv, size_type pos = npos) const noexcept
      {
	return view ().rfind (sv, pos);
      }
      size_type rfind (char ch, size_type pos = npos) const noexcept
      {
	return view ().rfind (ch, pos);
      }
      size_type find_first_of (std::string_view sv, size_type pos = 0) const noexcept
      {
	return view ().find_first_of (sv, pos);
      }
      size_type find_first_of (char ch, size_type pos = 0) const noexcept
      {
	return view ().find_first_of (ch, pos);
      }
      size_type find_last_of (std::string_view sv, size_type pos = npos) const noexcept
      {
	return view ().find_last_of (sv, pos);
      }
      size_type find_last_of (char ch, size_type pos = npos) const noexcept
      {
	return view ().find_last_of (ch, pos);
      }
      size_type find_first_not_of (std::string_view sv, size_type pos = 0) const noexcept
      {
	return view ().find_first_not_of (sv, pos);
      }
      size_type find_first_not_of (char ch, size_type pos = 0) const noexcept
      {
	return view ().find_first_not_of (ch, pos);
      }
      size_type find_last_not_of (std::string_view sv, size_type pos = npos) const noexcept
      {
	return view ().find_last_not_of (sv, pos);
      }
      size_type find_last_not_of (char ch, size_type pos = npos) const noexcept
      {
	return view ().find_last_not_of (ch, pos);
      }
      int compare (std::string_view sv) const noexcept
      {
	return view ().compare (sv);
      }

    private:
      size_type max_bytes () const noexcept
      {
	return std::allocator_traits<allocator_type>::max_size (m_alloc);
      }
      size_type grow_cap (size_type need) const noexcept
      {
	size_type max_sz = max_bytes ();
	size_type dbl = (m_cap < 16) ? size_type (16) : ((m_cap <= max_sz / 2) ? (m_cap * 2) : max_sz);
	return (dbl > need) ? dbl : need;
      }
      void ensure_cap (size_type need_bytes)
      {
	if (need_bytes > max_bytes ())
	  {
	    throw std::length_error ("cubmem::string");
	  }
	char *np = m_alloc.allocate (need_bytes);
	if (m_data != nullptr)
	  {
	    if (m_size > 0)
	      {
		std::memcpy (np, m_data, m_size);
	      }
	    np[m_size] = '\0';
	    m_alloc.deallocate (m_data, m_cap);
	  }
	else
	  {
	    np[0] = '\0';
	  }
	m_data = np;
	m_cap = need_bytes;
      }

      allocator_type m_alloc;
      char *m_data;
      size_type m_size;
      size_type m_cap;
  };

  inline std::ostream &
  operator<< (std::ostream &os, const string &s)
  {
    return os.write (s.data (), static_cast<std::streamsize> (s.size ()));
  }

  inline string
  operator+ (const string &lhs, const string &rhs)
  {
    string out (lhs);
    out.append (rhs.view ());
    return out;
  }

  inline string
  operator+ (const string &lhs, std::string_view rhs)
  {
    string out (lhs);
    out.append (rhs);
    return out;
  }

  inline string
  operator+ (std::string_view lhs, const string &rhs)
  {
    string out (heap_id_of (rhs.get_allocator ()), lhs);
    out.append (rhs.view ());
    return out;
  }

  inline string
  operator+ (const string &lhs, char rhs)
  {
    string out (lhs);
    out.push_back (rhs);
    return out;
  }

  inline string
  operator+ (char lhs, const string &rhs)
  {
    string out (heap_id_of (rhs.get_allocator ()), 1, lhs);
    out.append (rhs.view ());
    return out;
  }

  inline bool operator== (const string &a, const string &b) noexcept
  {
    return a.view () == b.view ();
  }
  inline bool operator!= (const string &a, const string &b) noexcept
  {
    return a.view () != b.view ();
  }
  inline bool operator< (const string &a, const string &b) noexcept
  {
    return a.view () < b.view ();
  }
  inline bool operator<= (const string &a, const string &b) noexcept
  {
    return a.view () <= b.view ();
  }
  inline bool operator> (const string &a, const string &b) noexcept
  {
    return a.view () > b.view ();
  }
  inline bool operator>= (const string &a, const string &b) noexcept
  {
    return a.view () >= b.view ();
  }
  inline bool operator== (const string &a, std::string_view b) noexcept
  {
    return a.view () == b;
  }
  inline bool operator== (std::string_view a, const string &b) noexcept
  {
    return a == b.view ();
  }
  inline bool operator!= (const string &a, std::string_view b) noexcept
  {
    return a.view () != b;
  }
  inline bool operator!= (std::string_view a, const string &b) noexcept
  {
    return a != b.view ();
  }
  inline bool operator< (const string &a, std::string_view b) noexcept
  {
    return a.view () < b;
  }
  inline bool operator< (std::string_view a, const string &b) noexcept
  {
    return a < b.view ();
  }

  template <typename T>
  struct deque : public std::deque<T, alloc_type<T>>
  {
    using base = std::deque<T, alloc_type<T>>;
    using size_type = typename base::size_type;

    deque () = delete;
    explicit deque (cubmem::heap_id heap_id)
      : base (alloc_of<T> (heap_id)) {}
    deque (cubmem::heap_id heap_id, size_type count)
      : base (count, alloc_of<T> (heap_id)) {}
    deque (cubmem::heap_id heap_id, size_type count, const T &value)
      : base (count, value, alloc_of<T> (heap_id)) {}
    template <typename InputIt, typename = typename std::enable_if<!std::is_integral<InputIt>::value>::type>
    deque (cubmem::heap_id heap_id, InputIt first, InputIt last)
      : base (first, last, alloc_of<T> (heap_id)) {}
    deque (cubmem::heap_id heap_id, std::initializer_list<T> init)
      : base (init, alloc_of<T> (heap_id)) {}
    deque (cubmem::heap_id heap_id, const deque &other)
      : base (other, alloc_of<T> (heap_id)) {}
    deque (const deque &) = default;
    deque (deque &&) = default;
    deque &operator= (const deque &) = default;
    deque &operator= (deque &&) = default;
  };

  template <typename T>
  struct list : public std::list<T, alloc_type<T>>
  {
    using base = std::list<T, alloc_type<T>>;
    using size_type = typename base::size_type;

    list () = delete;
    explicit list (cubmem::heap_id heap_id) noexcept
      : base (alloc_of<T> (heap_id)) {}
    list (cubmem::heap_id heap_id, size_type count)
      : base (count, alloc_of<T> (heap_id)) {}
    list (cubmem::heap_id heap_id, size_type count, const T &value)
      : base (count, value, alloc_of<T> (heap_id)) {}
    template <typename InputIt, typename = typename std::enable_if<!std::is_integral<InputIt>::value>::type>
    list (cubmem::heap_id heap_id, InputIt first, InputIt last)
      : base (first, last, alloc_of<T> (heap_id)) {}
    list (cubmem::heap_id heap_id, std::initializer_list<T> init)
      : base (init, alloc_of<T> (heap_id)) {}
    list (cubmem::heap_id heap_id, const list &other)
      : base (other, alloc_of<T> (heap_id)) {}
    list (const list &) = default;
    list (list &&) = default;
    list &operator= (const list &) = default;
    list &operator= (list &&) = default;
  };

  template <typename T>
  struct forward_list : public std::forward_list<T, alloc_type<T>>
  {
    using base = std::forward_list<T, alloc_type<T>>;
    using size_type = typename base::size_type;

    forward_list () = delete;
    explicit forward_list (cubmem::heap_id heap_id) noexcept
      : base (alloc_of<T> (heap_id)) {}
    forward_list (cubmem::heap_id heap_id, size_type count)
      : base (count, alloc_of<T> (heap_id)) {}
    forward_list (cubmem::heap_id heap_id, size_type count, const T &value)
      : base (count, value, alloc_of<T> (heap_id)) {}
    template <typename InputIt, typename = typename std::enable_if<!std::is_integral<InputIt>::value>::type>
    forward_list (cubmem::heap_id heap_id, InputIt first, InputIt last)
      : base (first, last, alloc_of<T> (heap_id)) {}
    forward_list (cubmem::heap_id heap_id, std::initializer_list<T> init)
      : base (init, alloc_of<T> (heap_id)) {}
    forward_list (cubmem::heap_id heap_id, const forward_list &other)
      : base (other, alloc_of<T> (heap_id)) {}
    forward_list (const forward_list &) = default;
    forward_list (forward_list &&) = default;
    forward_list &operator= (const forward_list &) = default;
    forward_list &operator= (forward_list &&) = default;
  };

  template <typename K, typename Cmp = std::less<K>>
  struct set : public std::set<K, Cmp, alloc_type<K>>
  {
    using base = std::set<K, Cmp, alloc_type<K>>;

    set () = delete;
    explicit set (cubmem::heap_id heap_id, const Cmp &cmp = Cmp ())
      : base (cmp, alloc_of<K> (heap_id)) {}
    template <typename InputIt>
    set (cubmem::heap_id heap_id, InputIt first, InputIt last, const Cmp &cmp = Cmp ())
      : base (first, last, cmp, alloc_of<K> (heap_id)) {}
    set (cubmem::heap_id heap_id, std::initializer_list<K> init, const Cmp &cmp = Cmp ())
      : base (init, cmp, alloc_of<K> (heap_id)) {}
    set (cubmem::heap_id heap_id, const set &other)
      : base (other, alloc_of<K> (heap_id)) {}
    set (const set &) = default;
    set (set &&) = default;
    set &operator= (const set &) = default;
    set &operator= (set &&) = default;
  };

  template <typename K, typename V, typename Cmp = std::less<K>>
  struct map : public std::map<K, V, Cmp, alloc_type<std::pair<const K, V>>>
  {
    using value_type = std::pair<const K, V>;
    using base = std::map<K, V, Cmp, alloc_type<value_type>>;

    map () = delete;
    explicit map (cubmem::heap_id heap_id, const Cmp &cmp = Cmp ())
      : base (cmp, alloc_of<value_type> (heap_id)) {}
    template <typename InputIt>
    map (cubmem::heap_id heap_id, InputIt first, InputIt last, const Cmp &cmp = Cmp ())
      : base (first, last, cmp, alloc_of<value_type> (heap_id)) {}
    map (cubmem::heap_id heap_id, std::initializer_list<value_type> init, const Cmp &cmp = Cmp ())
      : base (init, cmp, alloc_of<value_type> (heap_id)) {}
    map (cubmem::heap_id heap_id, const map &other)
      : base (other, alloc_of<value_type> (heap_id)) {}
    map (const map &) = default;
    map (map &&) = default;
    map &operator= (const map &) = default;
    map &operator= (map &&) = default;
  };

  template <typename K, typename V, typename Cmp = std::less<K>>
  struct multimap : public std::multimap<K, V, Cmp, alloc_type<std::pair<const K, V>>>
  {
    using value_type = std::pair<const K, V>;
    using base = std::multimap<K, V, Cmp, alloc_type<value_type>>;

    multimap () = delete;
    explicit multimap (cubmem::heap_id heap_id, const Cmp &cmp = Cmp ())
      : base (cmp, alloc_of<value_type> (heap_id)) {}
    template <typename InputIt>
    multimap (cubmem::heap_id heap_id, InputIt first, InputIt last, const Cmp &cmp = Cmp ())
      : base (first, last, cmp, alloc_of<value_type> (heap_id)) {}
    multimap (cubmem::heap_id heap_id, std::initializer_list<value_type> init, const Cmp &cmp = Cmp ())
      : base (init, cmp, alloc_of<value_type> (heap_id)) {}
    multimap (cubmem::heap_id heap_id, const multimap &other)
      : base (other, alloc_of<value_type> (heap_id)) {}
    multimap (const multimap &) = default;
    multimap (multimap &&) = default;
    multimap &operator= (const multimap &) = default;
    multimap &operator= (multimap &&) = default;
  };

  template <typename K, typename Hash = std::hash<K>, typename Eq = std::equal_to<K>>
  struct unordered_set : public std::unordered_set<K, Hash, Eq, alloc_type<K>>
  {
    using base = std::unordered_set<K, Hash, Eq, alloc_type<K>>;
    using size_type = typename base::size_type;

    unordered_set () = delete;
    explicit unordered_set (cubmem::heap_id heap_id)
      : base (alloc_of<K> (heap_id)) {}
    unordered_set (cubmem::heap_id heap_id, size_type buckets, const Hash &h = Hash (), const Eq &e = Eq ())
      : base (buckets, h, e, alloc_of<K> (heap_id)) {}
    template <typename InputIt>
    unordered_set (cubmem::heap_id heap_id, InputIt first, InputIt last, size_type buckets = 0, const Hash &h = Hash (),
		   const Eq &e = Eq ())
      : base (first, last, buckets, h, e, alloc_of<K> (heap_id)) {}
    unordered_set (cubmem::heap_id heap_id, std::initializer_list<K> init, size_type buckets = 0, const Hash &h = Hash (),
		   const Eq &e = Eq ())
      : base (init, buckets, h, e, alloc_of<K> (heap_id)) {}
    unordered_set (cubmem::heap_id heap_id, const unordered_set &other)
      : base (other, alloc_of<K> (heap_id)) {}
    unordered_set (const unordered_set &) = default;
    unordered_set (unordered_set &&) = default;
    unordered_set &operator= (const unordered_set &) = default;
    unordered_set &operator= (unordered_set &&) = default;
  };

  template <typename K, typename V, typename Hash = std::hash<K>, typename Eq = std::equal_to<K>>
  struct unordered_map : public std::unordered_map<K, V, Hash, Eq, alloc_type<std::pair<const K, V>>>
  {
    using value_type = std::pair<const K, V>;
    using base = std::unordered_map<K, V, Hash, Eq, alloc_type<value_type>>;
    using size_type = typename base::size_type;

    unordered_map () = delete;
    explicit unordered_map (cubmem::heap_id heap_id)
      : base (alloc_of<value_type> (heap_id)) {}
    unordered_map (cubmem::heap_id heap_id, size_type buckets, const Hash &h = Hash (), const Eq &e = Eq ())
      : base (buckets, h, e, alloc_of<value_type> (heap_id)) {}
    template <typename InputIt>
    unordered_map (cubmem::heap_id heap_id, InputIt first, InputIt last, size_type buckets = 0, const Hash &h = Hash (),
		   const Eq &e = Eq ())
      : base (first, last, buckets, h, e, alloc_of<value_type> (heap_id)) {}
    unordered_map (cubmem::heap_id heap_id, std::initializer_list<value_type> init, size_type buckets = 0,
		   const Hash &h = Hash (), const Eq &e = Eq ())
      : base (init, buckets, h, e, alloc_of<value_type> (heap_id)) {}
    unordered_map (cubmem::heap_id heap_id, const unordered_map &other)
      : base (other, alloc_of<value_type> (heap_id)) {}
    unordered_map (const unordered_map &) = default;
    unordered_map (unordered_map &&) = default;
    unordered_map &operator= (const unordered_map &) = default;
    unordered_map &operator= (unordered_map &&) = default;
  };

  template <typename T>
  struct stack : public std::stack<T, cubmem::deque<T>>
  {
    using base = std::stack<T, cubmem::deque<T>>;

    stack () = delete;
    explicit stack (cubmem::heap_id heap_id)
      : base (cubmem::deque<T> (heap_id)) {}
    stack (const stack &) = default;
    stack (stack &&) = default;
    stack &operator= (const stack &) = default;
    stack &operator= (stack &&) = default;
  };

  template <typename T>
  struct queue : public std::queue<T, cubmem::deque<T>>
  {
    using base = std::queue<T, cubmem::deque<T>>;

    queue () = delete;
    explicit queue (cubmem::heap_id heap_id)
      : base (cubmem::deque<T> (heap_id)) {}
    queue (const queue &) = default;
    queue (queue &&) = default;
    queue &operator= (const queue &) = default;
    queue &operator= (queue &&) = default;
  };

  // private allocator helper functions
  HL_HEAPID get_private_heapid (cubthread::entry *&thread_p);
  void *private_heap_allocate (cubthread::entry *thread_p, HL_HEAPID heapid, size_t size);
  void private_heap_deallocate (cubthread::entry *thread_p, HL_HEAPID heapid, void *ptr);
  void register_private_allocator (cubthread::entry *thread_p);
  void deregister_private_allocator (cubthread::entry *thread_p);

  // private_pointer_deleter - deleter for pointer allocated with private allocator
  //
  template <class T>
  class private_pointer_deleter
  {
    public:
      private_pointer_deleter ();
      private_pointer_deleter (cubthread::entry *thread_p);

      inline void operator () (T *ptr) const;

    private:
      cubthread::entry *thread_p;
  };

  // private_unique_ptr - unique pointer allocated with private allocator
  //
  template <class T>
  class private_unique_ptr
  {
    public:
      private_unique_ptr (T *ptr, cubthread::entry *thread_p);

      inline T *get () const;   // get and keep ownership
      inline T *release ();     // get and release ownership

      inline void swap (private_unique_ptr <T> &other);

      inline void reset (T *ptr);

      inline T *operator-> () const;
      inline T &operator* () const;

    private:
      std::unique_ptr<T, private_pointer_deleter<T>> m_smart_ptr;
  };

  extern const block_allocator PRIVATE_BLOCK_ALLOCATOR;

  // no_refusal - while it lives, an allocation of size bytes by this thread is not refused for work_memory_limit
  //
  //  For callers that cannot report a failure and would use a NULL: C++ containers, rapidjson, the heap scan area. The
  //  statement stops at its next interrupt check instead.
  //
  class no_refusal
  {
    public:
      explicit no_refusal (size_t size)
	: m_is_set (size > NEVER_REFUSED)
	, m_save_check_interrupt (m_is_set ? set_check_interrupt (false) : true)
      {
      }
      ~no_refusal ()
      {
	if (m_is_set)
	  {
	    (void) set_check_interrupt (m_save_check_interrupt);
	  }
      }

      no_refusal (const no_refusal &) = delete;
      no_refusal &operator= (const no_refusal &) = delete;

    private:
      // on every heap a block is refused from about 1 MB up (workmem_must_refuse ()); a smaller one needs no look at the thread
      static const size_t NEVER_REFUSED = 512 * 1024;

      static bool set_check_interrupt (bool flag);

      const bool m_is_set;
      const bool m_save_check_interrupt;
  };

  // Calls func with the global heap set for allocating memory
  template <typename Func, typename ...Args>
  inline void switch_to_global_allocator_and_call (Func &&func, Args &&... args);

} // namespace cubmem

//////////////////////////////////////////////////////////////////////////
//
// inline/template implementation
//
//////////////////////////////////////////////////////////////////////////

namespace cubmem
{
  //
  // private_allocator
  //
  template <typename T>
  private_allocator<T>::private_allocator (cubthread::entry *thread_p /* = NULL */)
    : m_thread_p (thread_p)
  {
    m_heapid = get_private_heapid (m_thread_p);
    register_private_allocator (m_thread_p);
  }

  template <typename T>
  private_allocator<T>::private_allocator (const private_allocator &other)
  {
    m_thread_p = other.m_thread_p;
    m_heapid = other.m_heapid;
    register_private_allocator (m_thread_p);
  }

  template <typename T>
  template <typename U>
  private_allocator<T>::private_allocator (const private_allocator<U> &other)
  {
    m_thread_p = other.get_thread_entry ();
    m_heapid = other.get_heapid ();
    register_private_allocator (m_thread_p);
  }

  template <typename T>
  private_allocator<T>::~private_allocator ()
  {
    deregister_private_allocator (m_thread_p);
  }

  template <typename T>
  typename private_allocator<T>::pointer
  private_allocator<T>::allocate (size_type count)
  {
    return reinterpret_cast<T *> (private_heap_allocate (m_thread_p, m_heapid, count * sizeof (T)));
  }

  template <typename T>
  void
  private_allocator<T>::deallocate (pointer p, size_type ignored)
  {
    (void) ignored; // unused
    private_heap_deallocate (m_thread_p, m_heapid, p);
  }

  template <typename T>
  typename private_allocator<T>::size_type
  private_allocator<T>::max_size () const
  {
    const size_type DB_PRIVATE_ALLOCATOR_MAX_SIZE = 0x7FFFFFFF;
    return DB_PRIVATE_ALLOCATOR_MAX_SIZE / sizeof (T);
  }

  template <typename T>
  void
  private_allocator<T>::construct (pointer p, const_reference t)
  {
    new (p) value_type (t);
  }

  template <typename T>
  void
  private_allocator<T>::destroy (pointer p)
  {
    p->~value_type ();
  }

  template <typename T>
  cubthread::entry *
  private_allocator<T>::get_thread_entry () const
  {
    return m_thread_p;
  }

  template <typename T>
  HL_HEAPID
  private_allocator<T>::get_heapid () const
  {
    return m_heapid;
  }

  //
  // private_pointer_deleter
  //
  template <class T>
  private_pointer_deleter<T>::private_pointer_deleter ()
    : thread_p (NULL)
  {
  }

  template <class T>
  private_pointer_deleter<T>::private_pointer_deleter (cubthread::entry *thread_p)
    : thread_p (thread_p)
  {
  }

  template <class T>
  void
  private_pointer_deleter<T>::operator () (T *ptr) const
  {
    if (ptr != NULL)
      {
	db_private_free (thread_p, ptr);
      }
  }

  //
  // private_unique_ptr
  //
  template <class T>
  private_unique_ptr<T>::private_unique_ptr (T *ptr, cubthread::entry *thread_p)
  {
    m_smart_ptr = std::unique_ptr<T, private_pointer_deleter<T>> (ptr, private_pointer_deleter<T> (thread_p));
  }

  template <class T>
  T *
  private_unique_ptr<T>::get () const
  {
    return m_smart_ptr.get ();
  }
  template <class T>
  T *
  private_unique_ptr<T>::release ()
  {
    return m_smart_ptr.release ();
  }

  template <class T>
  void
  private_unique_ptr<T>::swap (private_unique_ptr<T> &other)
  {
    m_smart_ptr.swap (other.m_smart_ptr);
  }

  template <class T>
  void
  private_unique_ptr<T>::reset (T *ptr)
  {
    m_smart_ptr.reset (ptr);
  }

  template <class T>
  T *
  private_unique_ptr<T>::operator-> () const
  {
    return m_smart_ptr.get ();
  }

  template <class T>
  T &
  private_unique_ptr<T>::operator* () const
  {
    return *m_smart_ptr.get ();
  }

#if defined (SERVER_MODE)
  template <typename RandomIt, typename Compare>
  inline void
  stable_sort_insertion (RandomIt first, RandomIt last, Compare &comp)
  {
    for (RandomIt it = first; it != last; ++it)
      {
	auto key = *it;
	RandomIt pos = it;
	while (pos != first && comp (key, * (pos - 1)))
	  {
	    *pos = * (pos - 1);
	    --pos;
	  }
	*pos = key;
      }
  }

  template <typename RandomIt, typename T, typename Compare>
  inline void
  stable_sort_merge_buf (RandomIt first, std::size_t n, T *buf, Compare &comp)
  {
    if (n <= 16)
      {
	stable_sort_insertion (first, first + n, comp);
	return;
      }
    std::size_t mid = n / 2;
    stable_sort_merge_buf (first, mid, buf, comp);
    stable_sort_merge_buf (first + mid, n - mid, buf + mid, comp);
    if (!comp (first[mid], first[mid - 1]))
      {
	return;
      }
    std::size_t i = 0;
    std::size_t j = mid;
    std::size_t k = 0;
    while (i < mid && j < n)
      {
	if (!comp (first[j], first[i]))
	  {
	    buf[k++] = first[i++];
	  }
	else
	  {
	    buf[k++] = first[j++];
	  }
      }
    while (i < mid)
      {
	buf[k++] = first[i++];
      }
    while (j < n)
      {
	buf[k++] = first[j++];
      }
    std::copy_n (buf, n, first);
  }

  template <typename RandomIt, typename Compare>
  inline void
  stable_sort_merge_inplace (RandomIt lo, RandomIt mid, RandomIt hi, Compare &comp)
  {
    if (lo == mid || mid == hi || !comp (*mid, * (mid - 1)))
      {
	return;
      }
    if (hi - lo <= 16)
      {
	stable_sort_insertion (lo, hi, comp);
	return;
      }
    RandomIt first_cut;
    RandomIt second_cut;
    if (mid - lo >= hi - mid)
      {
	first_cut = lo + (mid - lo) / 2;
	second_cut = std::lower_bound (mid, hi, *first_cut, comp);
      }
    else
      {
	second_cut = mid + (hi - mid) / 2;
	first_cut = std::upper_bound (lo, mid, *second_cut, comp);
      }
    RandomIt new_mid = std::rotate (first_cut, mid, second_cut);
    stable_sort_merge_inplace (lo, first_cut, new_mid, comp);
    stable_sort_merge_inplace (new_mid, second_cut, hi, comp);
  }

  template <typename RandomIt, typename Compare>
  inline void
  stable_sort_inplace (RandomIt first, RandomIt last, Compare &comp)
  {
    auto n = last - first;
    if (n <= 16)
      {
	stable_sort_insertion (first, last, comp);
	return;
      }
    RandomIt mid = first + n / 2;
    stable_sort_inplace (first, mid, comp);
    stable_sort_inplace (mid, last, comp);
    stable_sort_merge_inplace (first, mid, last, comp);
  }
#endif

  /*
   * stable_sort () - stable merge sort using the current thread heap in SERVER_MODE
   * (avoids std::stable_sort's std::get_temporary_buffer -> operator new in cpp_runtime).
   */
  template <typename RandomIt, typename Compare>
  void
  stable_sort (RandomIt first, RandomIt last, Compare comp)
  {
#if defined (SERVER_MODE)
    using T = typename std::iterator_traits<RandomIt>::value_type;
    static_assert (std::is_trivially_copyable<T>::value, "cubmem::stable_sort requires trivially copyable T");
    if (last <= first)
      {
	return;
      }
    std::size_t n = static_cast<std::size_t> (last - first);
    if (n <= 16)
      {
	stable_sort_insertion (first, last, comp);
	return;
      }
    T *buf = (n <= SIZE_MAX / sizeof (T)) ? static_cast<T *> (db_private_alloc (NULL, n * sizeof (T))) : NULL;
    if (buf != NULL)
      {
	stable_sort_merge_buf (first, n, buf, comp);
	db_private_free (NULL, buf);
      }
    else
      {
	stable_sort_inplace (first, last, comp);
      }
#else
    std::stable_sort (first, last, comp);
#endif
  }

  template < typename Func, typename...Args >
  void
  switch_to_global_allocator_and_call (Func &&func, Args &&... args)
  {
    HL_HEAPID save_id;

    // Switch to shared heap for heap cache / sorted bulk insert
    save_id = db_change_private_heap (NULL, shmem_heap_id (SHMEM_ID_HEAP_CACHE));

    func (std::forward < Args > (args)...);

    // Switch back
    (void) db_change_private_heap (NULL, save_id);
  }
} // namespace cubmem

/* Build-mode dispatch for owner-named shared heap C++ object allocations (Owner 5).
 * SERVER_MODE uses cubmem::alloc_new/alloc_delete on the named shared heap;
 * SA_MODE and CS_MODE keep plain new/delete. */
#if defined (SERVER_MODE)
#define shmem_new(id, T, ...)       cubmem::alloc_new<T> (shmem_get_heap_id (id), ##__VA_ARGS__)
#define shmem_delete(id, p)         cubmem::alloc_delete (shmem_get_heap_id (id), (p))
#define shmem_new_array(id, T, n)   cubmem::alloc_new_array<T> (shmem_get_heap_id (id), (n))
#define shmem_delete_array(id, p)   cubmem::alloc_delete_array (shmem_get_heap_id (id), (p))
#else /* !SERVER_MODE */
#define shmem_new(id, T, ...)       new T (__VA_ARGS__)
#define shmem_delete(id, p)         delete (p)
#define shmem_new_array(id, T, n)   new T[n] ()
#define shmem_delete_array(id, p)   delete[] (p)
#endif /* !SERVER_MODE */

namespace std
{
  template <>
  struct hash<cubmem::string>
  {
    std::size_t operator() (const cubmem::string &s) const noexcept
    {
      return std::hash<std::string_view> {} (s.view ());
    }
  };
} // namespace std

#endif // _MEMORY_PRIVATE_ALLOCATOR_HPP_
