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

#include "resource_tracker.hpp"
#include "critical_section.h"
#include "critical_section_tracker.hpp"
#include "error_manager.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <ostream>

using test_restrack = cubbase::resource_tracker<unsigned>;
const std::size_t DEFAULT_MAX_ITEMS = 8;
const char *DEFAULT_TRACK_NAME = "test_restrack";
const char *DEFAULT_RES_NAME = "res";

#define DEFAULT_CT_ARGS DEFAULT_TRACK_NAME, true, DEFAULT_MAX_ITEMS, DEFAULT_RES_NAME, 1
#define DEFAULT_DISABLED_CT_ARGS DEFAULT_TRACK_NAME, false, DEFAULT_MAX_ITEMS, DEFAULT_RES_NAME, 1
#define ARG_FILE_LINE __FILE__, __LINE__

// failed checks; main () fails the run when it is not zero (assert alone is compiled out of release builds)
static int Failed_checks = 0;

static void
check_error (bool expect_error, int line)
{
  if (cubbase::restrack_pop_error () != expect_error)
    {
      ++Failed_checks;
      std::printf ("FAILED: line %d expected %s\n", line, expect_error ? "a tracker error" : "no tracker error");
    }
}

#define check_has_error() check_error (true, __LINE__)
#define check_no_error() check_error (false, __LINE__)

static void test_push_pop (void);
static void test_leaks (void);
static void test_amount (void);
static void test_abort (void);
static void test_out_of_memory (void);
static void test_csect (void);
static void test_csect_names (void);
static void test_origin (void);

int
main (int, char **)
{
#if defined (NDEBUG)
  // restrack_assert () does nothing in release builds, so the tracker reports no misuse to check
  std::printf ("SKIPPED: resource tracker checks need a debug build\n");
  return 77;  // SKIP_RETURN_CODE in CMakeLists.txt
#endif // NDEBUG

  // the tracker reports leaks and misuse through the error log
  if (er_init ("./test_resource_tracker_log", ER_NEVER_EXIT) != NO_ERROR)
    {
      std::printf ("FAILED: er_init ()\n");
      return 1;
    }
  cubbase::restrack_set_suppress_assert (true);

  test_push_pop ();
  test_leaks ();
  test_amount ();
  test_abort ();
  test_out_of_memory ();
  test_csect ();
  test_csect_names ();
  test_origin ();

  er_final (ER_ALL_FINAL);

  if (Failed_checks != 0)
    {
      std::printf ("FAILED: %d check(s)\n", Failed_checks);
      return 1;
    }
  return 0;
}

//////////////////////////////////////////////////////////////////////////

void
test_push_pop (void)
{
  // normal push/pop
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.pop_track ();
  }
  check_no_error ();
  // forget pop
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
  }
  check_has_error ();
  // forget push
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.pop_track ();
  }
  check_has_error ();
  // double push
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.push_track ();
    rt.pop_track ();
    rt.pop_track ();
  }
  check_no_error ();
  // push/pop error not detected when disabled
  {
    test_restrack rt (DEFAULT_DISABLED_CT_ARGS);
    rt.push_track ();
  }
  check_no_error ();
}

void
test_leaks (void)
{
  // no leak
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0);
    rt.decrement (0);
    rt.pop_track ();
  }
  check_no_error ();
  // leak
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0);
    rt.pop_track ();
  }
  check_has_error ();
  // leak, but not detected when disabled
  {
    test_restrack rt (DEFAULT_DISABLED_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0);
    rt.pop_track ();
  }
  check_no_error ();
  // leak
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 1);
    rt.decrement (1);
    rt.pop_track ();
    rt.pop_track ();
  }
  check_has_error ();
  // free on different level
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 1);
    rt.decrement (1);
    rt.decrement (0);
    rt.pop_track ();
    rt.pop_track ();
  }
  check_has_error ();
  // add on each level, and remove correctly
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 1);
    rt.decrement (1);
    rt.pop_track ();
    rt.decrement (0);
    rt.pop_track ();
  }
  check_no_error ();
}

void
test_amount (void)
{
  // test exceeding max_amount (default = 1)
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0, 2);
    rt.decrement (0, 2);
    rt.pop_track ();
  }
  check_has_error ();
  // test accumulation exceeding max_amount (default = 1)
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0, 1);
    rt.increment (ARG_FILE_LINE, 0, 1);
    rt.decrement (0, 2);
    rt.pop_track ();
  }
  check_has_error ();
  // test disabled ignores errors
  {
    test_restrack rt (DEFAULT_DISABLED_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0, 2);
    rt.decrement (0, 2);
    rt.pop_track ();
  }
  check_no_error ();
  // test accumulation works
  {
    test_restrack rt (DEFAULT_TRACK_NAME, true, DEFAULT_MAX_ITEMS, DEFAULT_RES_NAME, 4);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0, 2);
    rt.increment (ARG_FILE_LINE, 0, 2);
    rt.decrement (0, 2);
    rt.decrement (0, 2);
    rt.pop_track ();
  }
  check_no_error ();
}

void
test_abort (void)
{
  // test not aborted; leak one resource
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    for (unsigned idx = 0; idx < DEFAULT_MAX_ITEMS; idx++)
      {
	rt.increment (ARG_FILE_LINE, idx);
      }
    for (unsigned idx = 0; idx < DEFAULT_MAX_ITEMS - 1; idx++)
      {
	rt.decrement (idx);
      }
    rt.pop_track ();
  }
  check_has_error ();
  // test aborted; leak ignored
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    for (std::size_t idx = 0; idx <= DEFAULT_MAX_ITEMS; idx++)
      {
	rt.increment (ARG_FILE_LINE, (int) idx);
      }
    rt.pop_track ();
  }
  check_no_error ();
}

// a resource whose copy into the tracker runs out of memory
struct test_failing_res
{
  static bool fail_copy;

  unsigned id;

  test_failing_res (unsigned id_arg)
    : id (id_arg)
  {
  }
  test_failing_res (const test_failing_res &other)
    : id (other.id)
  {
    if (fail_copy)
      {
	throw std::bad_alloc ();
      }
  }

  bool operator< (const test_failing_res &other) const
  {
    return id < other.id;
  }
};
bool test_failing_res::fail_copy = false;

static std::ostream &
operator<< (std::ostream &os, const test_failing_res &res)
{
  return os << res.id;
}

void
test_out_of_memory (void)
{
  // the tracker is aborted: no exception, and neither the untracked resource nor a leak is reported
  bool is_thrown = false;
  {
    cubbase::resource_tracker<test_failing_res> rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 0);
    test_failing_res::fail_copy = true;
    try
      {
	rt.increment (ARG_FILE_LINE, 1);
      }
    catch (const std::bad_alloc &)
      {
	is_thrown = true;
      }
    test_failing_res::fail_copy = false;
    rt.decrement (1);
    rt.pop_track ();

    // the next tracking works again
    rt.push_track ();
    rt.increment (ARG_FILE_LINE, 2);
    rt.decrement (2);
    rt.pop_track ();
  }
  check_no_error ();
  if (is_thrown)
    {
      ++Failed_checks;
      std::printf ("FAILED: line %d the tracker let std::bad_alloc out\n", __LINE__);
    }
}

void
test_csect (void)
{
  // enabled
  cubsync::critical_section_tracker cst = { true };

  // test no conflict => no error
  {
    cst.start ();

    // enter as reader and exit
    cst.on_enter_as_reader (0);
    cst.on_exit (0);

    // enter as writer and exit
    cst.on_enter_as_writer (0);
    cst.on_exit (0);

    // enter as reader, promote, demote, exit
    cst.on_enter_as_reader (0);
    cst.on_promote (0);
    cst.on_demote (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_no_error ();

  // leak error
  {
    cst.start ();

    cst.on_enter_as_reader (0);

    cst.stop ();
  }
  check_has_error ();

  // re-enter as reader error
  {
    cst.start ();

    cst.on_enter_as_reader (0);
    cst.on_enter_as_reader (0);
    cst.on_exit (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_has_error ();

  // re-enter as writer over reader error
  {
    cst.start ();

    cst.on_enter_as_reader (0);
    cst.on_enter_as_writer (0);
    cst.on_exit (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_has_error ();

  // re-enter as writer over writer is ok
  {
    cst.start ();

    cst.on_enter_as_writer (0);
    cst.on_enter_as_writer (0);
    cst.on_exit (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_no_error ();

  // re-enter as reader over writer is ok
  {
    cst.start ();

    cst.on_enter_as_writer (0);
    cst.on_enter_as_reader (0);
    cst.on_exit (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_no_error ();

  // promoting write is not ok
  {
    cst.start ();

    cst.on_enter_as_writer (0);
    cst.on_promote (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_has_error ();

  // promoting no lock is not ok
  {
    cst.start ();

    cst.on_promote (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_has_error ();

  // demoting reader is not ok
  {
    cst.start ();

    cst.on_enter_as_reader (0);
    cst.on_demote (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_has_error ();

  // entering as reader after demotion is ok
  {
    cst.start ();

    cst.on_enter_as_writer (0);
    cst.on_demote (0);
    cst.on_enter_as_reader (0);
    cst.on_exit (0);
    cst.on_exit (0);

    cst.stop ();
  }
  check_no_error ();

  // interdependencies

  // CSECT_LOCATOR_SR_CLASSNAME_TABLE after CSECT_CT_OID_TABLE is not allowed
  {
    cst.start ();

    cst.on_enter_as_reader (CSECT_CT_OID_TABLE);
    cst.on_enter_as_reader (CSECT_LOCATOR_SR_CLASSNAME_TABLE);
    cst.on_exit (CSECT_LOCATOR_SR_CLASSNAME_TABLE);
    cst.on_exit (CSECT_CT_OID_TABLE);

    cst.stop ();
  }
  check_has_error ();
}

static void
check_csect_name (int cs_index, const char *expected, int line)
{
  const char *actual = csect_name_at (cs_index);
  if (actual == NULL || std::strcmp (actual, expected) != 0)
    {
      ++Failed_checks;
      std::printf ("FAILED: line %d csect_name_at(%d) expected '%s', got '%s'\n", line, cs_index, expected,
		   actual != NULL ? actual : "(null)");
    }
}

void
test_csect_names (void)
{
  if (CSECT_LOG != 0)
    {
      ++Failed_checks;
      std::printf ("FAILED: CSECT_LOG expected 0, got %d\n", static_cast<int> (CSECT_LOG));
    }

  check_csect_name (CSECT_LOG, "LOG", __LINE__);
  check_csect_name (CSECT_LOCATOR_SR_CLASSNAME_TABLE, "LOCATOR_CLASSNAME_TABLE", __LINE__);
  check_csect_name (CSECT_DISK_CHECK, "DISK_CHECK", __LINE__);
  check_csect_name (CSECT_ACCESS_STATUS, "ACCESS_STATUS", __LINE__);

  for (int i = 0; i < CRITICAL_SECTION_COUNT; ++i)
    {
      const char *name = csect_name_at (i);
      if (name == NULL || name[0] == '\0' || std::strcmp (name, "WFG") == 0 || std::strcmp (name, "UNKNOWN") == 0)
	{
	  ++Failed_checks;
	  std::printf ("FAILED: unexpected critical section name at index %d: '%s'\n", i,
		       name != NULL ? name : "(null)");
	}
    }
}

// where a resource was taken and what for
void
test_origin (void)
{
  const cubbase::resource_origin origin (ARG_FILE_LINE, __func__, "a purpose");

  // a moved resource is the same resource under another name
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (origin, 16, "kind", 0);
    rt.move (0, 1, origin, 32);
    rt.decrement (1);
    rt.pop_track ();
  }
  check_no_error ();
  // the old name is gone
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.increment (origin, 16, "kind", 0);
    rt.move (0, 1, origin, 32);
    rt.decrement (0);
    rt.decrement (1);
    rt.pop_track ();
  }
  check_has_error ();
  // moving what is not tracked
  {
    test_restrack rt (DEFAULT_CT_ARGS);
    rt.push_track ();
    rt.move (0, 1, origin, 32);
    rt.pop_track ();
  }
  check_has_error ();
#if !defined (NDEBUG)
  // the first caller counts while it lives
  {
    cubbase::restrack_caller outer (__FILE__, 1, __func__, "outer");
    cubbase::restrack_caller inner (__FILE__, 2, __func__, "inner");
    cubbase::restrack_set_error (cubbase::restrack_caller::get ().m_line != 1);
  }
  check_no_error ();
  cubbase::restrack_set_error (cubbase::restrack_caller::get ().m_line != 0);
  check_no_error ();
#endif // !NDEBUG
}
