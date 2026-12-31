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
 * test_log_postpone_cache.cpp - the postpone cache without memory
 *
 * The log record of a postpone is the truth and the cache only saves its read. So a failed allocation:
 * - never leaves the cache as an exception
 * - makes do_postpone () return false, for the caller to run the postpones from log
 * - never happens between two postpones that run, because the caller would run the first one again
 */

#include "catch2/catch.hpp"

#include "fault_injection.h"
#include "log_append.hpp"
#include "log_manager.h"
#include "log_postpone_cache.hpp"
#include "system_parameter.h"
#include "thread_entry.hpp"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

static const int CACHE_SIZE = 8;
static const std::size_t LARGE = 5000;		/* the cache cannot copy it to its stack buffer */

static std::size_t alloc_limit = 0;		/* a larger allocation fails; 0: none fails */

void *
operator new (std::size_t size)
{
  void *ptr = (alloc_limit != 0 && size > alloc_limit) ? NULL : std::malloc (size);
  if (ptr == NULL)
    {
      throw std::bad_alloc ();
    }
  return ptr;
}

void
operator delete (void *ptr) noexcept
{
  std::free (ptr);
}

void
operator delete (void *ptr, std::size_t) noexcept
{
  std::free (ptr);
}

/* what the cache calls */
SYSPRM_PARAM prm_Def[PRM_LAST_ID + 1] = {};

#if !defined (NDEBUG)
bool
fi_test_on (FI_TEST_CODE)
{
  return false;
}
#endif

struct run_postpone
{
  int64_t pageid;
  std::string data;
};
static std::vector<run_postpone> runs;

int
log_execute_run_postpone (THREAD_ENTRY *, LOG_LSA *log_lsa, LOG_REC_REDO *redo, char *redo_rcv_data)
{
  std::size_t limit = alloc_limit;

  alloc_limit = 0;
  runs.push_back ({ log_lsa->pageid, std::string (redo_rcv_data, redo->length) });
  alloc_limit = limit;
  return NO_ERROR;
}

/* the cache only passes the entry on */
static cubthread::entry &
no_entry ()
{
  alignas (cubthread::entry) static char buf[sizeof (cubthread::entry)];
  return *reinterpret_cast<cubthread::entry *> (buf);
}

static log_postpone_cache *
create_cache ()
{
  prm_Def[PRM_ID_LOG_POSTPONE_CACHE_SIZE].datatype = PRM_INTEGER;
  prm_Def[PRM_ID_LOG_POSTPONE_CACHE_SIZE].value.v.i = CACHE_SIZE;
  alloc_limit = 0;
  runs.clear ();
  return new log_postpone_cache ();
}

static std::string
data_of (int64_t pageid, std::size_t length)
{
  return std::string (length, (char) ('a' + pageid));
}

/* an allocation larger than limit fails in func, and only there: the test macros allocate too */
template <typename F>
static void
call_with_limit (std::size_t limit, F &&func)
{
  bool is_thrown = false;

  alloc_limit = limit;
  try
    {
      func ();
    }
  catch (...)
    {
      is_thrown = true;
    }
  alloc_limit = 0;
  REQUIRE_FALSE (is_thrown);
}

/* as log_append_postpone () does, with the page of the log record as its number */
static void
add (log_postpone_cache &cache, int64_t pageid, std::size_t length, std::size_t limit = 0)
{
  std::string data = data_of (pageid, length);
  LOG_REC_REDO redo;
  LOG_PRIOR_NODE node;

  std::memset ((void *) &redo, 0, sizeof (redo));
  std::memset ((void *) &node, 0, sizeof (node));
  redo.length = (int) length;
  node.data_header = (char *) &redo;
  node.data_header_length = sizeof (redo);
  node.rlength = (int) length;
  node.rdata = &data[0];

  call_with_limit (limit, [&] ()
  {
    cache.add_redo_data (node);
  });
  cache.add_lsa (LOG_LSA (pageid, 0));
}

static bool
run (log_postpone_cache &cache, int64_t start_pageid, std::size_t limit = 0)
{
  bool is_run = false;

  runs.clear ();
  call_with_limit (limit, [&] ()
  {
    is_run = cache.do_postpone (no_entry (), LOG_LSA (start_pageid, 0));
  });
  return is_run;
}

static void
check_runs (const std::vector<std::pair<int64_t, std::size_t>> &expected)
{
  REQUIRE (runs.size () == expected.size ());
  for (std::size_t i = 0; i < expected.size (); i++)
    {
      CHECK (runs[i].pageid == expected[i].first);
      CHECK (runs[i].data == data_of (expected[i].first, expected[i].second));
    }
}

TEST_CASE ("The cache runs the postpones from the start in order", "[log_postpone_cache]")
{
  std::unique_ptr<log_postpone_cache> cache (create_cache ());

  add (*cache, 1, 10);
  add (*cache, 2, LARGE);
  add (*cache, 3, 0);
  add (*cache, 4, 2 * LARGE);

  /* a nested system operation first, then the outer one */
  CHECK (run (*cache, 3));
  check_runs ({{3, 0}, {4, 2 * LARGE}});
  CHECK (run (*cache, 1));
  check_runs ({{1, 10}, {2, LARGE}});
  CHECK_FALSE (run (*cache, 1));
}

TEST_CASE ("Without memory for the first postpone the caller reads all from log", "[log_postpone_cache]")
{
  std::unique_ptr<log_postpone_cache> cache (create_cache ());

  add (*cache, 1, 10, 1);
  add (*cache, 2, 10);
  CHECK_FALSE (run (*cache, 1));
  CHECK (runs.empty ());

  cache->reset ();
  add (*cache, 3, 10);
  CHECK (run (*cache, 3));
  check_runs ({{3, 10}});
}

TEST_CASE ("Without memory for a later postpone no cached one runs", "[log_postpone_cache]")
{
  std::unique_ptr<log_postpone_cache> cache (create_cache ());

  add (*cache, 1, 10);
  add (*cache, 2, 10);
  add (*cache, 3, LARGE, LARGE);
  add (*cache, 4, 10);	/* must not take the place of the lost one */

  /* the postpones from the start on, the lost one with them, are for the log; the ones before it stay cached */
  CHECK_FALSE (run (*cache, 2));
  CHECK (runs.empty ());
  CHECK (run (*cache, 1));
  check_runs ({{1, 10}});

  add (*cache, 5, LARGE);
  CHECK (run (*cache, 5));
  check_runs ({{5, LARGE}});
}

TEST_CASE ("Without memory for the copy of the redo data no postpone runs", "[log_postpone_cache]")
{
  std::unique_ptr<log_postpone_cache> cache (create_cache ());

  add (*cache, 1, 10);
  add (*cache, 2, 10);
  add (*cache, 3, LARGE);

  /* the first postpone from the start on needs no memory, and must not run either */
  CHECK_FALSE (run (*cache, 2, 1024));
  CHECK (runs.empty ());
  CHECK (run (*cache, 1, 1024));
  check_runs ({{1, 10}});
}
