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

#include "log_prior_inflight.hpp"
#include "runtime_memory.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubmem
{
  /* memory_monitor_api.cpp has it in the server. The monitor stays off here. */
  memory_monitor *mmon_Gl = nullptr;
}

/* a report of the monitor asks these two functions of the server for more numbers; no report is made here */
void
rtmem_get_held_bytes (RTMEM_HELD_BYTES *held)
{
  *held = RTMEM_HELD_BYTES ();
}

size_t
log_prior_pool_get_bytes (size_t &free_bytes)
{
  free_bytes = 0;
  return 0;
}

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

  bool
  is_aligned (const void *ptr)
  {
    return reinterpret_cast<std::uintptr_t> (ptr) % 64 == 0;
  }

  /* bytes in use of the heap, large blocks included */
  std::size_t
  get_heap_usage (void)
  {
#if defined (__GLIBC__) && __GLIBC_PREREQ (2, 33)
    /* mallinfo () is deprecated there */
    struct mallinfo2 info = mallinfo2 ();
    return info.uordblks + info.hblkhd;
#else
    struct mallinfo info = mallinfo ();
    return (std::size_t) (unsigned int) info.uordblks + (std::size_t) (unsigned int) info.hblkhd;
#endif
  }

  template <typename T>
  std::size_t
  construct_and_throw (int count)
  {
    std::size_t before = get_heap_usage ();
    for (int i = 0; i < count; i++)
      {
	try
	  {
	    delete new T (true);
	  }
	catch (const std::runtime_error &)
	  {
	  }
      }
    std::size_t after = get_heap_usage ();
    return after > before ? after - before : 0;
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
  CHECK (construct_and_throw<throwing_object<16>> (count) < sizeof (throwing_object<16>) * count / 10);
  CHECK (construct_and_throw<throwing_object<64>> (count) < sizeof (throwing_object<64>) * count / 10);
}
