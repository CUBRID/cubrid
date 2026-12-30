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
 * test_page_buffer.cpp - unit tests for page buffer recovery TDE logging and CUBRID_DEBUG guard checks
 */

#include "catch2/catch.hpp"

#include "config.h"
#include "error_code.h"
#include "error_manager.h"
#include "file_io.h"
#include "log_lsa.hpp"
#include "memory_alloc.h"
#include "page_buffer.h"
#include "recovery.h"
#include "storage_common.h"
#include "system_parameter.h"
#include "tde.h"

#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace
{
  struct test_dealloc_undo_data
  {
    INT32 pageid;
    INT16 volid;
    unsigned char ptype;
    unsigned char pflag;
  };
  static_assert (sizeof (test_dealloc_undo_data) == 8, "must match PGBUF_DEALLOC_UNDO_DATA layout");

  struct er_log_session_guard
  {
    bool set_cubrid_env;
    er_log_session_guard () : set_cubrid_env (false)
    {
      const char *cubrid_env = std::getenv ("CUBRID");
      if (cubrid_env == NULL || cubrid_env[0] == '\0')
	{
	  char cwd[PATH_MAX];
	  if (getcwd (cwd, sizeof (cwd)) != NULL)
	    {
	      setenv ("CUBRID", cwd, 1);
	      set_cubrid_env = true;
	    }
	}
      (void) er_init ("./test_page_buffer_log", ER_NEVER_EXIT);
    }
    ~er_log_session_guard ()
    {
      er_final (ER_ALL_FINAL);
      if (set_cubrid_env)
	{
	  unsetenv ("CUBRID");
	}
    }
  };

  void
  ensure_er_log ()
  {
    static er_log_session_guard er_guard;
    (void) er_guard;
  }

  struct er_log_tde_guard
  {
    bool prev_value;
    explicit er_log_tde_guard (bool enable) : prev_value (prm_get_bool_value (PRM_ID_ER_LOG_TDE))
    {
      prm_set_bool_value (PRM_ID_ER_LOG_TDE, enable);
    }
    ~er_log_tde_guard ()
    {
      prm_set_bool_value (PRM_ID_ER_LOG_TDE, prev_value);
    }
  };

  struct copy_buffer_guard
  {
    PGBUF_COPY_BUFFER_HANDLE handle;
    copy_buffer_guard () : handle (pgbuf_copy_buffer_alloc ()) {}
    ~copy_buffer_guard ()
    {
      pgbuf_copy_buffer_free (handle);
    }
  };

  std::string
  error_log_path ()
  {
    const char *name = er_get_msglog_filename ();
    if (name == NULL)
      {
	return {};
      }
    struct stat st;
    const std::string with_pid = std::string (name) + "." + std::to_string ((long) getpid ());
    if (stat (with_pid.c_str (), &st) == 0)
      {
	return with_pid;
      }
    return std::string (name);
  }

  long
  error_log_size ()
  {
    const std::string path = error_log_path ();
    struct stat st;
    if (path.empty () || stat (path.c_str (), &st) != 0)
      {
	return -1;
      }
    return (long) st.st_size;
  }

  std::string
  error_log_tail (long offset)
  {
    const std::string path = error_log_path ();
    if (path.empty () || offset < 0)
      {
	return {};
      }
    FILE *fp = std::fopen (path.c_str (), "rb");
    if (fp == NULL)
      {
	return {};
      }
    std::fseek (fp, offset, SEEK_SET);
    std::string tail;
    char buf[4096];
    size_t n;
    while ((n = std::fread (buf, 1, sizeof (buf), fp)) > 0)
      {
	tail.append (buf, n);
      }
    std::fclose (fp);
    return tail;
  }

  /* Dirty stack memory in a frame that returns before calling pgbuf_rv_dealloc_undo_compensate */
  __attribute__ ((noinline)) void
  dirty_stack_frame ()
  {
    volatile unsigned char poison[256];
    for (size_t i = 0; i < sizeof (poison); i++)
      {
	poison[i] = 0x5a;
      }
    (void) poison[0];
  }

  __attribute__ ((noinline)) int
  invoke_compensate (LOG_RCV *rcv)
  {
    return pgbuf_rv_dealloc_undo_compensate (NULL, rcv);
  }
}

TEST_CASE ("pgbuf_rv_dealloc_undo_compensate logs actual target VPID for encrypted pages", "[page_buffer]")
{
  ensure_er_log ();

  er_log_tde_guard tde_log_guard (true);
  copy_buffer_guard buf;
  REQUIRE (buf.handle != NULL);

  struct algo_case
  {
    VOLID volid;
    PAGEID pageid;
    unsigned char pflag;
    TDE_ALGORITHM expected_algo;
    const char *expected_name;
  };

  const algo_case cases[] =
  {
    { 7, 12345, FILEIO_PAGE_FLAG_ENCRYPTED_AES, TDE_ALGORITHM_AES, "AES" },
    { 3, 67890, FILEIO_PAGE_FLAG_ENCRYPTED_ARIA, TDE_ALGORITHM_ARIA, "ARIA" }
  };

  for (const algo_case &tc : cases)
    {
      const VPID target_vpid = { tc.pageid, tc.volid };
      pgbuf_test_set_copy_buffer_vpid (buf.handle, &target_vpid);
      PAGE_PTR pgptr = pgbuf_copy_buffer_get_page_ptr (buf.handle);

      test_dealloc_undo_data udata;
      udata.pageid = tc.pageid;
      udata.volid = tc.volid;
      udata.ptype = (unsigned char) PAGE_HEAP;
      udata.pflag = tc.pflag;

      LOG_RCV rcv;
      rcv.pgptr = pgptr;
      rcv.length = (int) sizeof (udata);
      rcv.data = reinterpret_cast<const char *> (&udata);

      const long offset_before = error_log_size ();
      REQUIRE (offset_before >= 0);

      dirty_stack_frame ();
      REQUIRE (invoke_compensate (&rcv) == NO_ERROR);
      REQUIRE (pgbuf_get_page_ptype (NULL, pgptr) == PAGE_HEAP);
      REQUIRE (pgbuf_get_tde_algorithm (pgptr) == tc.expected_algo);

#if !defined (NDEBUG)
      const std::string tail = error_log_tail (offset_before);
      const std::string expected_msg =
	      std::string ("pgbuf_rv_dealloc_undo_compensate(): reset tde bit in pflag, VPID = ")
	      + std::to_string (tc.volid) + "|" + std::to_string (tc.pageid)
	      + ", tde_algorithm = " + tc.expected_name;
      INFO ("Captured log tail:\n" << tail);
      REQUIRE (tail.find (expected_msg) != std::string::npos);
#endif /* !NDEBUG */
    }
}

TEST_CASE ("pgbuf_rv_dealloc_undo_compensate skips TDE log for unencrypted pages", "[page_buffer]")
{
  ensure_er_log ();

  er_log_tde_guard tde_log_guard (true);
  copy_buffer_guard buf;
  REQUIRE (buf.handle != NULL);

  const VPID target_vpid = { 42, 2 };
  pgbuf_test_set_copy_buffer_vpid (buf.handle, &target_vpid);
  PAGE_PTR pgptr = pgbuf_copy_buffer_get_page_ptr (buf.handle);

  test_dealloc_undo_data udata;
  udata.pageid = target_vpid.pageid;
  udata.volid = target_vpid.volid;
  udata.ptype = (unsigned char) PAGE_HEAP;
  udata.pflag = 0;

  LOG_RCV rcv;
  rcv.pgptr = pgptr;
  rcv.length = (int) sizeof (udata);
  rcv.data = reinterpret_cast<const char *> (&udata);

  const long offset_before = error_log_size ();
  REQUIRE (offset_before >= 0);

  dirty_stack_frame ();
  REQUIRE (invoke_compensate (&rcv) == NO_ERROR);
  REQUIRE (pgbuf_get_page_ptype (NULL, pgptr) == PAGE_HEAP);
  REQUIRE (pgbuf_get_tde_algorithm (pgptr) == TDE_ALGORITHM_NONE);

  const std::string tail = error_log_tail (offset_before);
  REQUIRE (tail.find ("reset tde bit in pflag") == std::string::npos);
}

TEST_CASE ("pgbuf_rv_dealloc_undo_compensate restores saved page contents", "[page_buffer]")
{
  ensure_er_log ();

  er_log_tde_guard tde_log_guard (false);
  copy_buffer_guard buf;
  REQUIRE (buf.handle != NULL);

  const VPID target_vpid = { 99, 5 };
  pgbuf_test_set_copy_buffer_vpid (buf.handle, &target_vpid);
  PAGE_PTR pgptr = pgbuf_copy_buffer_get_page_ptr (buf.handle);
  std::memset (pgptr, 0x11, DB_PAGESIZE);

  std::vector<char> payload (sizeof (test_dealloc_undo_data) + DB_PAGESIZE);
  test_dealloc_undo_data *udata = reinterpret_cast<test_dealloc_undo_data *> (payload.data ());
  udata->pageid = target_vpid.pageid;
  udata->volid = target_vpid.volid;
  udata->ptype = (unsigned char) PAGE_HEAP;
  udata->pflag = FILEIO_PAGE_FLAG_ENCRYPTED_AES;
  std::memset (payload.data () + sizeof (test_dealloc_undo_data), 0xa5, DB_PAGESIZE);

  LOG_RCV rcv;
  rcv.pgptr = pgptr;
  rcv.length = (int) payload.size ();
  rcv.data = payload.data ();

  REQUIRE (pgbuf_rv_dealloc_undo_compensate (NULL, &rcv) == NO_ERROR);
  REQUIRE (pgbuf_get_page_ptype (NULL, pgptr) == PAGE_HEAP);
  REQUIRE (pgbuf_get_tde_algorithm (pgptr) == TDE_ALGORITHM_AES);

  for (int i = 0; i < DB_PAGESIZE; i++)
    {
      if (static_cast<unsigned char> (pgptr[i]) != 0xa5)
	{
	  FAIL ("Restored page content mismatch at offset " << i);
	}
    }
}

#if defined (CUBRID_DEBUG)
TEST_CASE ("CUBRID_DEBUG buffer guard does not overlap page watermark", "[page_buffer]")
{
  copy_buffer_guard buf;
  REQUIRE (buf.handle != NULL);

  const VPID target_vpid = { 12, 3 };
  pgbuf_test_set_copy_buffer_vpid (buf.handle, &target_vpid);
  PAGE_PTR pgptr = pgbuf_copy_buffer_get_page_ptr (buf.handle);
  FILEIO_PAGE *iopage = reinterpret_cast<FILEIO_PAGE *> (pgptr - offsetof (FILEIO_PAGE, page));

  const LOG_LSA test_lsa = { 100, 200 };
  fileio_set_page_lsa (iopage, &test_lsa, IO_PAGESIZE);

  const unsigned char *guard_bytes = reinterpret_cast<const unsigned char *> (iopage) + IO_PAGESIZE;
  for (size_t i = 0; i < 8; i++)
    {
      REQUIRE (guard_bytes[i] == static_cast<unsigned char> (MEM_REGION_GUARD_MARK));
    }
}
#endif /* CUBRID_DEBUG */
