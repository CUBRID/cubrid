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
 * test_alloc_error.cpp - what alloc_error.hpp promises to the code that uses it
 *
 * catch_alloc_error ():
 * - returns NO_ERROR, or the code f () returns, when f () does not throw, and sets no error
 * - turns bad_block_alloc, std::bad_alloc and std::length_error into ER_OUT_OF_VIRTUAL_MEMORY with er_set ()
 * - reports the size bad_block_alloc carries, and the caller's hint otherwise
 * - reports the caller's location, not the header's
 * - lets other exceptions through: they mean a broken invariant, not a lack of memory
 * - leaves a container valid when its insert throws
 *
 * new_nothrow ():
 * - forwards the constructor arguments
 * - returns NULL with ER_OUT_OF_VIRTUAL_MEMORY when operator new fails or the constructor throws an allocation failure
 * - reports the caller's location, not the header's
 * - lets other constructor exceptions through
 */

#include "catch2/catch.hpp"

#include "alloc_error.hpp"

#include <cstdarg>
#include <cstring>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

/* the test's own er_set () and er_errid (): they record the last call instead of reporting it */
namespace
{
  struct er_set_call
  {
    int count = 0;
    int severity = 0;
    std::string file;
    int line = 0;
    int err_id = 0;
    size_t size = 0;
  };

  er_set_call last_er_set;

  void
  reset_er_set ()
  {
    last_er_set = er_set_call ();
  }
}

extern "C" void
er_set (int severity, const char *file_name, const int line_no, int err_id, int num_args, ...)
{
  va_list ap;

  last_er_set.count++;
  last_er_set.severity = severity;
  last_er_set.file = file_name;
  last_er_set.line = line_no;
  last_er_set.err_id = err_id;
  last_er_set.size = 0;
  if (num_args == 1)
    {
      va_start (ap, num_args);
      last_er_set.size = va_arg (ap, size_t);
      va_end (ap);
    }
}

extern "C" int
er_errid (void)
{
  return last_er_set.err_id;
}

namespace
{
  bool
  reported_from_this_file ()
  {
    const char *base = std::strrchr (last_er_set.file.c_str (), '/');
    return std::strcmp (base != NULL ? base + 1 : last_er_set.file.c_str (), "test_alloc_error.cpp") == 0;
  }

  /* operator new (std::nothrow) of this type always fails */
  struct unallocatable
  {
    static void *operator new (size_t, const std::nothrow_t &) noexcept
    {
      return NULL;
    }
    static void operator delete (void *ptr) noexcept
    {
      ::operator delete (ptr);
    }
  };

  /* the constructor throws what it is given */
  struct throwing_ctor
  {
    explicit throwing_ctor (int kind)
    {
      if (kind == 0)
	{
	  throw std::bad_alloc ();
	}
      if (kind == 1)
	{
	  throw std::length_error ("too long");
	}
      throw std::runtime_error ("not an allocation failure");
    }
  };

  struct constructed
  {
    int a;
    std::string b;

    constructed (int a_arg, std::string &&b_arg)
      : a (a_arg), b (std::move (b_arg))
    {
    }
  };
}

TEST_CASE ("catch_alloc_error returns NO_ERROR and sets no error when f () succeeds", "[catch_alloc_error]")
{
  reset_er_set ();
  int calls = 0;

  int error = cubmem::catch_alloc_error ([&] { calls++; });

  REQUIRE (error == NO_ERROR);
  REQUIRE (calls == 1);
  REQUIRE (last_er_set.count == 0);
}

TEST_CASE ("catch_alloc_error returns the error code of f ()", "[catch_alloc_error]")
{
  reset_er_set ();

  REQUIRE (cubmem::catch_alloc_error ([] { return ER_FAILED; }) == ER_FAILED);
  REQUIRE (cubmem::catch_alloc_error ([] { return NO_ERROR; }) == NO_ERROR);
  REQUIRE (last_er_set.count == 0);
}

TEST_CASE ("catch_alloc_error turns std::bad_alloc into ER_OUT_OF_VIRTUAL_MEMORY", "[catch_alloc_error]")
{
  reset_er_set ();

  int error = cubmem::catch_alloc_error ([] { throw std::bad_alloc (); }, 48);

  REQUIRE (error == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (last_er_set.count == 1);
  REQUIRE (last_er_set.severity == ER_ERROR_SEVERITY);
  REQUIRE (last_er_set.err_id == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (last_er_set.size == 48);
}

TEST_CASE ("catch_alloc_error reports the size that bad_block_alloc carries", "[catch_alloc_error]")
{
  reset_er_set ();

  int error = cubmem::catch_alloc_error ([] { throw cubmem::bad_block_alloc (12345); }, 1);

  REQUIRE (error == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (last_er_set.count == 1);
  REQUIRE (last_er_set.size == 12345);
}

TEST_CASE ("catch_alloc_error turns std::length_error into ER_OUT_OF_VIRTUAL_MEMORY", "[catch_alloc_error]")
{
  reset_er_set ();
  std::vector<int> v;

  int error = cubmem::catch_alloc_error ([&] { v.reserve (v.max_size () + 1); });

  REQUIRE (error == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (last_er_set.count == 1);
  REQUIRE (last_er_set.err_id == ER_OUT_OF_VIRTUAL_MEMORY);
}

TEST_CASE ("catch_alloc_error reports the caller's location", "[catch_alloc_error]")
{
  reset_er_set ();

  int line = __LINE__ + 1;
  (void) cubmem::catch_alloc_error ([] { throw std::bad_alloc (); });

#if defined (__GNUC__) || defined (__clang__)
  REQUIRE (reported_from_this_file ());
  REQUIRE (last_er_set.line == line);
#else
  (void) line;
#endif
}

TEST_CASE ("catch_alloc_error lets other exceptions through", "[catch_alloc_error]")
{
  reset_er_set ();
  std::vector<int> v;

  REQUIRE_THROWS_AS (cubmem::catch_alloc_error ([&] { (void) v.at (3); }), std::out_of_range);
  REQUIRE_THROWS_AS (cubmem::catch_alloc_error ([] { throw std::runtime_error ("bug"); }), std::runtime_error);
  REQUIRE (last_er_set.count == 0);
}

TEST_CASE ("catch_alloc_error leaves a container valid when its insert throws", "[catch_alloc_error]")
{
  reset_er_set ();
  std::map<int, std::string> m = { { 1, "one" } };

  /* the mapped value's constructor runs inside emplace () and fails after the node was allocated */
  struct failing_value
  {
    operator std::string () const
    {
      throw std::bad_alloc ();
    }
  };

  int error = cubmem::catch_alloc_error ([&] { m.emplace (2, failing_value ()); });

  REQUIRE (error == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (m.size () == 1);
  REQUIRE (m.at (1) == "one");
}

TEST_CASE ("new_nothrow forwards the constructor arguments", "[new_nothrow]")
{
  reset_er_set ();
  std::string s = "text";

  constructed *obj = cubmem::new_nothrow<constructed> (ARG_FILE_LINE, 7, std::move (s));

  REQUIRE (obj != NULL);
  REQUIRE (obj->a == 7);
  REQUIRE (obj->b == "text");
  REQUIRE (last_er_set.count == 0);
  delete obj;
}

TEST_CASE ("new_nothrow returns NULL with ER_OUT_OF_VIRTUAL_MEMORY when operator new fails", "[new_nothrow]")
{
  reset_er_set ();

  unallocatable *obj = cubmem::new_nothrow<unallocatable> (ARG_FILE_LINE);

  REQUIRE (obj == NULL);
  REQUIRE (last_er_set.count == 1);
  REQUIRE (last_er_set.err_id == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (last_er_set.size == sizeof (unallocatable));
}

TEST_CASE ("new_nothrow returns NULL when the constructor throws an allocation failure", "[new_nothrow]")
{
  reset_er_set ();

  REQUIRE (cubmem::new_nothrow<throwing_ctor> (ARG_FILE_LINE, 0) == NULL);
  REQUIRE (last_er_set.count == 1);
  REQUIRE (last_er_set.err_id == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (last_er_set.size == sizeof (throwing_ctor));

  reset_er_set ();
  REQUIRE (cubmem::new_nothrow<throwing_ctor> (ARG_FILE_LINE, 1) == NULL);
  REQUIRE (last_er_set.count == 1);
}

TEST_CASE ("new_nothrow reports the caller's location", "[new_nothrow]")
{
  reset_er_set ();

  int line = __LINE__ + 1;
  (void) cubmem::new_nothrow<unallocatable> (ARG_FILE_LINE);

  REQUIRE (reported_from_this_file ());
  REQUIRE (last_er_set.line == line);

  reset_er_set ();
  line = __LINE__ + 1;
  (void) cubmem::new_nothrow<throwing_ctor> (ARG_FILE_LINE, 0);

  REQUIRE (reported_from_this_file ());
  REQUIRE (last_er_set.line == line);
}

TEST_CASE ("new_nothrow lets other constructor exceptions through", "[new_nothrow]")
{
  reset_er_set ();

  REQUIRE_THROWS_AS (cubmem::new_nothrow<throwing_ctor> (ARG_FILE_LINE, 2), std::runtime_error);
  REQUIRE (last_er_set.count == 0);
}
