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
 * test_operator_delete.cpp - operator delete of a test program that links the server library
 *
 * A test program has its own copies of the inline functions and vtables that it shares with the server library, and the
 * library may call them in place of its own: std::thread, or the destructor of a worker pool. They free what the library
 * allocated from a shared heap, so the operator delete of the program must know those blocks, as that of the library does.
 *
 * The definitions are weak: test_memory_wrapper builds memory_wrapper.cpp, which has its own.
 */

#include <cstdlib>
#include <new>

extern bool memseg_try_free (void *ptr);

static inline void
test_operator_delete (void *ptr) noexcept
{
  if (ptr != nullptr && !memseg_try_free (ptr))
    {
      std::free (ptr);
    }
}

#define TEST_WEAK __attribute__ ((weak))

TEST_WEAK void operator delete (void *ptr) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete[] (void *ptr) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete (void *ptr, std::size_t) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete[] (void *ptr, std::size_t) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete (void *ptr, const std::nothrow_t &) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete[] (void *ptr, const std::nothrow_t &) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete (void *ptr, std::align_val_t) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete[] (void *ptr, std::align_val_t) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete (void *ptr, std::size_t, std::align_val_t) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete[] (void *ptr, std::size_t, std::align_val_t) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete (void *ptr, std::align_val_t, const std::nothrow_t &) noexcept
{
  test_operator_delete (ptr);
}

TEST_WEAK void operator delete[] (void *ptr, std::align_val_t, const std::nothrow_t &) noexcept
{
  test_operator_delete (ptr);
}
