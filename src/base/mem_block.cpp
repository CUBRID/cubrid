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
 * mem_block.cpp - Memory Block Functionality
 */

#include "mem_block.hpp"

#if defined (SERVER_MODE)
#include "memory_alloc.h"
#include "memory_private_allocator.hpp"
#include "memory_segment.h"
#include "thread_manager.hpp"
#endif

#include <functional>
#include <cstring>
#include <new>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubmem
{
  /* In the server the block is from the heap of the request or a shared one, NULL when there is no memory; elsewhere
   * operator new throws. Either way the caller gets the size, and a block never records a size it does not have. */
  static char *
  new_chars (size_t size)
  {
    char *ptr = NULL;
#if defined (SERVER_MODE)
    /* as private_allocator: the exception would meet C code, or a page or a topop that it cannot release */
    no_refusal scope (size);
    if (memseg_is_request_thread () && db_get_request_heap () != 0)
      {
	ptr = (char *) db_private_alloc (cubthread::tl_Entry_p, size);
      }
    else
      {
	ptr = (char *) shmem_heap_alloc_unlimited_throwing (SHMEM_ID_CPP_RUNTIME, size);
      }
#else
    try
      {
	ptr = new char[size];
      }
    catch (const std::bad_alloc &)
      {
	ptr = NULL;
      }
#endif
    if (ptr == NULL)
      {
	throw bad_block_alloc (size);
      }
    return ptr;
  }

  static void
  delete_chars (char *ptr)
  {
    if (ptr == NULL)
      {
	return;
      }
#if defined (SERVER_MODE)
    if (memseg_try_free (ptr))
      {
	return;
      }
    if (memseg_is_request_thread () && cubthread::tl_Entry_p != NULL
	&& !shmem_is_arena_heap_id (cubthread::tl_Entry_p->private_heap_id))
      {
	db_private_free (cubthread::tl_Entry_p, ptr);
      }
    else
      {
	shmem_heap_free (ptr);
      }
#else
    delete[] ptr;
#endif
  }

  void
  free_default_block (block &b)
  {
    delete_chars (b.ptr);
    b.ptr = NULL;
    b.dim = 0;
  }

  void
  standard_alloc (block &b, size_t size)
  {
    if (b.ptr == NULL || b.dim == 0)
      {
	b.ptr = new_chars (size);
	b.dim = size;
      }
    else if (size <= b.dim)
      {
	// do not reduce
      }
    else
      {
	char *new_ptr = new_chars (size);
	std::memcpy (new_ptr, b.ptr, b.dim);

	delete_chars (b.ptr);

	b.ptr = new_ptr;
	b.dim = size;
      }
  }

  void
  standard_dealloc (block &b)
  {
    delete_chars (b.ptr);
    b.ptr = NULL;
    b.dim = 0;
  }

  const block_allocator STANDARD_BLOCK_ALLOCATOR { standard_alloc, standard_dealloc };

  void
  exponential_standard_alloc (block &b, size_t size)
  {
    if (b.ptr == NULL || b.dim == 0)
      {
	b.ptr = new_chars (size);
	b.dim = size;
      }
    else if (size <= b.dim)
      {
	// do not reduce
      }
    else
      {
	size_t new_size;

	for (new_size = b.dim; new_size < size; new_size *= 2)
	  ;

	char *new_ptr = new_chars (new_size);
	std::memcpy (new_ptr, b.ptr, b.dim);

	delete_chars (b.ptr);

	b.ptr = new_ptr;
	b.dim = new_size;
      }
  }

  const block_allocator EXPONENTIAL_STANDARD_BLOCK_ALLOCATOR
  {
    exponential_standard_alloc,
    standard_dealloc
  };

  void
  cstyle_alloc (block &b, size_t size)
  {
#if defined (SERVER_MODE)
    if (b.ptr == NULL)
      {
	b.ptr = new_chars (size);
	b.dim = size;
      }
    else if (size > b.dim)
      {
	char *new_ptr = new_chars (size);
	std::memcpy (new_ptr, b.ptr, b.dim);
	delete_chars (b.ptr);
	b.ptr = new_ptr;
	b.dim = size;
      }
#else
    if (b.ptr == NULL)
      {
	b.ptr = (char *) malloc (size);
	b.dim = size;
	assert (b.ptr != NULL);
      }
    else
      {
	b.ptr = (char *) realloc (b.ptr, size);
	b.dim = size;
	assert (b.ptr != NULL);
      }
#endif
  }

  void
  cstyle_dealloc (block &b)
  {
    if (b.ptr != NULL)
      {
#if defined (SERVER_MODE)
	delete_chars (b.ptr);
#else
	free (b.ptr);
#endif
      }
    b.ptr = NULL;
    b.dim = 0;
  }

  const block_allocator CSTYLE_BLOCK_ALLOCATOR { cstyle_alloc, cstyle_dealloc };

#if defined (SERVER_MODE)
  static void
  pl_server_alloc (block &b, size_t size)
  {
    if (b.ptr == NULL || b.dim == 0)
      {
	char *ptr = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_PL_SERVER, size);
	if (ptr == NULL)
	  {
	    throw bad_block_alloc (size);
	  }
	b.ptr = ptr;
	b.dim = size;
      }
    else if (size <= b.dim)
      {
	// do not reduce
      }
    else
      {
	char *new_ptr = (char *) shmem_heap_alloc_unlimited (SHMEM_ID_PL_SERVER, size);
	if (new_ptr == NULL)
	  {
	    throw bad_block_alloc (size);
	  }
	std::memcpy (new_ptr, b.ptr, b.dim);
	shmem_heap_free (b.ptr);
	b.ptr = new_ptr;
	b.dim = size;
      }
  }

  static void
  pl_server_dealloc (block &b)
  {
    if (b.ptr != NULL)
      {
	shmem_heap_free (b.ptr);
      }
    b.ptr = NULL;
    b.dim = 0;
  }

  const block_allocator PL_SERVER_BLOCK_ALLOCATOR { pl_server_alloc, pl_server_dealloc };
#else
  const block_allocator PL_SERVER_BLOCK_ALLOCATOR { standard_alloc, standard_dealloc };
#endif

  //
  // block_allocator
  //
  block_allocator::block_allocator (const alloc_func &alloc_f, const dealloc_func &dealloc_f)
    : m_alloc_f (alloc_f)
    , m_dealloc_f (dealloc_f)
  {
  }

  block_allocator &
  block_allocator::operator= (const block_allocator &other)
  {
    m_alloc_f = other.m_alloc_f;
    m_dealloc_f = other.m_dealloc_f;
    return *this;
  }

  //
  // single_block_allocator
  //

  single_block_allocator::single_block_allocator (const block_allocator &base_alloc)
    : m_base_allocator (base_alloc)
    , m_block {}
      // one-pointer lambdas, which std::function keeps in place; it would allocate memory for std::bind, and a scan
      // cache makes an allocator for each query that reads an object
    , m_allocator { [this] (block &b, size_t size) { allocate (b, size); }, [this] (block &b)
  {
    deallocate (b);
  } }
  {
  }

  single_block_allocator::~single_block_allocator ()
  {
    m_base_allocator.m_dealloc_f (m_block);
  }

  void
  single_block_allocator::allocate (block &b, size_t size)
  {
    // argument should be uninitialized or should be same as m_block; giving a different block may be a logical error
    assert (b.ptr == NULL || (b.ptr == m_block.ptr && b.dim == m_block.dim));

    m_base_allocator.m_alloc_f (m_block, size);
    b.ptr = m_block.ptr;
    b.dim = m_block.dim;
  }

  void
  single_block_allocator::deallocate (block &b)
  {
    // local block remains
    b.ptr = NULL;
    b.dim = 0;
  }

  const block_allocator &
  single_block_allocator::get_block_allocator () const
  {
    return m_allocator;
  }

  const block &
  single_block_allocator::get_block() const
  {
    return m_block;
  }

  char *
  single_block_allocator::get_ptr () const
  {
    return m_block.ptr;
  }

  size_t
  single_block_allocator::get_size () const
  {
    return m_block.dim;
  }

  void
  single_block_allocator::reserve (size_t size)
  {
    m_base_allocator.m_alloc_f (m_block, size);
  }

} // namespace cubmem
