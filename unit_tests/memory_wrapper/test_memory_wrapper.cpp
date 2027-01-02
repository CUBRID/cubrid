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

#define CATCH_CONFIG_MAIN
#define CATCH_CONFIG_NO_POSIX_SIGNALS
#include "catch2/catch.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "memory_private_allocator.hpp"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace
{
  struct alignas (64) aligned_object
  {
    int value;
  };

  /* the constructor stores its object here, so that the compiler cannot remove the allocation */
  void *volatile last_object;

  template <std::size_t Alignment>
  struct alignas (Alignment) throwing_object
  {
    explicit throwing_object (bool is_thrown)
    {
      last_object = this;
      if (is_thrown)
	{
	  throw std::runtime_error ("constructor");
	}
    }

    char data[4096];
  };

  struct alignas (64) throwing_array_element
  {
    static int s_construct_calls;
    static int s_throw_on;
    static int s_live_count;

    throwing_array_element ()
    {
      last_object = this;
      if (++s_construct_calls == s_throw_on)
	{
	  throw std::runtime_error ("array element constructor");
	}
      s_live_count++;
    }

    ~throwing_array_element ()
    {
      s_live_count--;
    }

    char data[4096];
  };

  int throwing_array_element::s_construct_calls = 0;
  int throwing_array_element::s_throw_on = 0;
  int throwing_array_element::s_live_count = 0;

  bool
  is_aligned (const void *ptr)
  {
    return reinterpret_cast<std::uintptr_t> (ptr) % 64 == 0;
  }

  std::int64_t
  get_held_delta (std::int64_t before)
  {
    std::int64_t after = shmem_get_held_bytes ();
    return after > before ? after - before : 0;
  }

  template <typename AllocFn>
  std::int64_t
  construct_and_throw (int count, AllocFn &&fn)
  {
    /* warmup once so initial extent allocation is excluded from the measured delta */
    try
      {
	fn ();
      }
    catch (const std::runtime_error &)
      {
      }

    std::int64_t before = shmem_get_held_bytes ();
    for (int i = 0; i < count; i++)
      {
	try
	  {
	    fn ();
	  }
	catch (const std::runtime_error &)
	  {
	  }
      }
    return get_held_delta (before);
  }
}

TEST_CASE ("new keeps the alignment of the type", "[memory_wrapper]")
{
  /* malloc () aligns some of the blocks to 64 bytes by chance, not all of them */
  std::vector<aligned_object *> objects;
  std::vector<aligned_object *> arrays;

  for (int i = 0; i < 64; i++)
    {
      objects.push_back (new aligned_object ());
      arrays.push_back (new aligned_object[3] ());
    }

  for (int i = 0; i < 64; i++)
    {
      CHECK (is_aligned (objects[i]));
      CHECK (is_aligned (arrays[i]));
      delete objects[i];
      delete [] arrays[i];
    }
}

TEST_CASE ("the block is freed when the constructor throws", "[memory_wrapper]")
{
  const int count = 1000;

  /* the blocks take sizeof (T) * count bytes if they are not freed */
  CHECK (construct_and_throw (count, [] ()
  {
    delete new throwing_object<16> (true);
  }) < static_cast<std::int64_t> (sizeof (throwing_object<16>) * count / 10));

  CHECK (construct_and_throw (count, [] ()
  {
    delete new throwing_object<64> (true);
  }) < static_cast<std::int64_t> (sizeof (throwing_object<64>) * count / 10));
}

TEST_CASE ("cubmem::alloc_new and shmem_new_unlimited keep the alignment of the type", "[memory_wrapper]")
{
  const HL_HEAPID hid = shmem_get_heap_id_unlimited (SHMEM_ID_CPP_RUNTIME);
  std::vector<aligned_object *> alloc_objs;
  std::vector<aligned_object *> alloc_arrs;
  std::vector<aligned_object *> shmem_objs;
  std::vector<aligned_object *> shmem_arrs;

  for (int i = 0; i < 64; i++)
    {
      alloc_objs.push_back (cubmem::alloc_new<aligned_object> (hid));
      alloc_arrs.push_back (cubmem::alloc_new_array<aligned_object> (hid, 3));
      shmem_objs.push_back (shmem_new_unlimited (SHMEM_ID_CPP_RUNTIME, aligned_object));
      shmem_arrs.push_back (shmem_new_array_unlimited (SHMEM_ID_CPP_RUNTIME, aligned_object, 3));
    }

  for (int i = 0; i < 64; i++)
    {
      REQUIRE (alloc_objs[i] != nullptr);
      REQUIRE (alloc_arrs[i] != nullptr);
      REQUIRE (shmem_objs[i] != nullptr);
      REQUIRE (shmem_arrs[i] != nullptr);
      CHECK (is_aligned (alloc_objs[i]));
      CHECK (is_aligned (alloc_arrs[i]));
      CHECK (is_aligned (shmem_objs[i]));
      CHECK (is_aligned (shmem_arrs[i]));
      cubmem::alloc_delete (hid, alloc_objs[i]);
      cubmem::alloc_delete_array (hid, alloc_arrs[i]);
      shmem_delete (SHMEM_ID_CPP_RUNTIME, shmem_objs[i]);
      shmem_delete_array (SHMEM_ID_CPP_RUNTIME, shmem_arrs[i]);
    }
}

TEST_CASE ("cubmem::alloc_new and shmem_new_unlimited free the block when the constructor throws", "[memory_wrapper]")
{
  const HL_HEAPID hid = shmem_get_heap_id_unlimited (SHMEM_ID_CPP_RUNTIME);
  const int count = 1000;

  CHECK (construct_and_throw (count, [hid] ()
  {
    cubmem::alloc_delete (hid, cubmem::alloc_new<throwing_object<16>> (hid, true));
  }) < static_cast<std::int64_t> (sizeof (throwing_object<16>) * count / 10));

  CHECK (construct_and_throw (count, [hid] ()
  {
    cubmem::alloc_delete (hid, cubmem::alloc_new<throwing_object<64>> (hid, true));
  }) < static_cast<std::int64_t> (sizeof (throwing_object<64>) * count / 10));

  CHECK (construct_and_throw (count, [] ()
  {
    shmem_delete (SHMEM_ID_CPP_RUNTIME, shmem_new_unlimited (SHMEM_ID_CPP_RUNTIME, throwing_object<16>, true));
  }) < static_cast<std::int64_t> (sizeof (throwing_object<16>) * count / 10));

  CHECK (construct_and_throw (count, [] ()
  {
    shmem_delete (SHMEM_ID_CPP_RUNTIME, shmem_new_unlimited (SHMEM_ID_CPP_RUNTIME, throwing_object<64>, true));
  }) < static_cast<std::int64_t> (sizeof (throwing_object<64>) * count / 10));

  CHECK (construct_and_throw (count, [hid] ()
  {
    throwing_array_element::s_construct_calls = 0;
    throwing_array_element::s_throw_on = 3;
    cubmem::alloc_delete_array (hid, cubmem::alloc_new_array<throwing_array_element> (hid, 5));
  }) < static_cast<std::int64_t> (sizeof (throwing_array_element) * 5 * count / 10));
  CHECK (throwing_array_element::s_live_count == 0);

  CHECK (construct_and_throw (count, [] ()
  {
    throwing_array_element::s_construct_calls = 0;
    throwing_array_element::s_throw_on = 3;
    shmem_delete_array (SHMEM_ID_CPP_RUNTIME, shmem_new_array_unlimited (SHMEM_ID_CPP_RUNTIME, throwing_array_element, 5));
  }) < static_cast<std::int64_t> (sizeof (throwing_array_element) * 5 * count / 10));
  CHECK (throwing_array_element::s_live_count == 0);
}
