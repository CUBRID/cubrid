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
 * resource_shared_pool - template implementation for preallocated shared resources pool & dispatch
 */

#ifndef _RESOURCE_SHARED_POOL_HPP_
#define _RESOURCE_SHARED_POOL_HPP_

#include <mutex>
#include <new>
#include "memory_private_allocator.hpp"
#include "memory_segment.h"

template <class T>
class resource_shared_pool
{
  public:
    resource_shared_pool (HL_HEAPID heap_id, size_t size, bool allow_claimed_on_destruction = false)
      : m_heap_id (heap_id)
      , m_size (size)
      , m_free_stack_size (size)
      , m_mutex ()
      , m_allow_claimed_on_destruction (allow_claimed_on_destruction)
    {
#if defined (SERVER_MODE)
      m_resources = cubmem::alloc_new_array<T> (m_heap_id, size);
#else
      m_resources = new T[size];
#endif
      if (m_resources == nullptr && size > 0)
	{
	  throw std::bad_alloc ();
	}
      m_own_resources = m_resources;
      populate_free_stack ();
    }

    resource_shared_pool (HL_HEAPID heap_id, T *resources, size_t size, bool allow_claimed_on_destruction = false)
      : m_heap_id (heap_id)
      , m_size (size)
      , m_free_stack_size (size)
      , m_mutex ()
      , m_resources (resources)
      , m_own_resources (NULL)
      , m_free_stack (NULL)
      , m_allow_claimed_on_destruction (allow_claimed_on_destruction)
    {
      populate_free_stack ();
    }

    ~resource_shared_pool ()
    {
      assert (m_allow_claimed_on_destruction || m_free_stack_size == m_size);
#if defined (SERVER_MODE)
      cubmem::alloc_delete_array (m_heap_id, m_free_stack);
      cubmem::alloc_delete_array (m_heap_id, m_own_resources);
#else
      delete[] m_free_stack;
      delete[] m_own_resources;
#endif
    }

    inline T *claim (void)
    {
      assert (m_free_stack_size <= m_size);

      std::unique_lock<std::mutex> ulock (m_mutex);
      if (m_free_stack_size == 0)
	{
	  return NULL;
	}
      return m_free_stack[--m_free_stack_size];
    }

    inline void retire (T &claimed)
    {
      assert (&claimed >= m_resources && &claimed < m_resources + m_size);
      assert (m_free_stack_size < m_size);

      std::unique_lock<std::mutex> ulock (m_mutex);

      m_free_stack[m_free_stack_size++] = &claimed;
    }

  private:
    resource_shared_pool ();    // no implicit constructor
    resource_shared_pool (const resource_shared_pool &); // no copy constructor

    void populate_free_stack ()
    {
#if defined (SERVER_MODE)
      m_free_stack = cubmem::alloc_new_array<T *> (m_heap_id, m_size);
#else
      m_free_stack = new T *[m_size];
#endif
      if (m_free_stack == nullptr && m_size > 0)
	{
#if defined (SERVER_MODE)
	  cubmem::alloc_delete_array (m_heap_id, m_own_resources);
#else
	  delete[] m_own_resources;
#endif
	  m_own_resources = nullptr;
	  m_resources = nullptr;
	  throw std::bad_alloc ();
	}
      for (size_t i = 0; i < m_free_stack_size; i++)
	{
	  m_free_stack[i] = &m_resources[i];
	}
    }

    HL_HEAPID m_heap_id;
    size_t m_size;
    size_t m_free_stack_size;
    std::mutex m_mutex;

    T *m_resources;
    T *m_own_resources;
    T **m_free_stack;

    bool m_allow_claimed_on_destruction;
};

#endif // _RESOURCE_SHARED_POOL_HPP_
