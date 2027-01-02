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
 * memory_wrapper.cpp - Replacing global operator new, delete with wrapping allocation functions
 */

#include "config.h"

#if !defined(WINDOWS) && defined(SERVER_MODE)

#include <new>
#include <unistd.h>
#if defined(__linux__)
#include <execinfo.h>
#endif

#include "error_manager.h"
#include "memory_cwrapper.h"
#include "memory_private_allocator.hpp"
#include "memory_segment.h"

/*
 * cub_malloc_guard_init () - pre-warm backtrace () before multi-threading so that a later
 *                            forbidden-allocation abort does not dlopen libgcc_s with malloc ().
 */
void
cub_malloc_guard_init (void)
{
#if defined(__linux__)
  void *frame[1];
  (void) backtrace (frame, 1);
#endif
}

static size_t
guard_append_str (char *buf, size_t pos, size_t cap, const char *s)
{
  if (s == NULL)
    {
      s = "(null)";
    }
  while (*s != '\0' && pos < cap)
    {
      buf[pos++] = *s++;
    }
  return pos;
}

static size_t
guard_append_u64 (char *buf, size_t pos, size_t cap, size_t v)
{
  char tmp[32];
  size_t n = 0;

  if (v == 0)
    {
      return guard_append_str (buf, pos, cap, "0");
    }
  while (v > 0 && n < sizeof (tmp))
    {
      tmp[n++] = (char) ('0' + (v % 10));
      v /= 10;
    }
  while (n > 0 && pos < cap)
    {
      buf[pos++] = tmp[--n];
    }
  return pos;
}

static void
guard_write_all (int fd, const char *buf, size_t len)
{
  size_t written = 0;
  while (written < len)
    {
      ssize_t rc = write (fd, buf + written, len - written);
      if (rc <= 0)
	{
	  break;
	}
      written += (size_t) rc;
    }
}

/*
 * cub_log_backtrace_once_fd () - write a single non-allocating diagnostic line and backtrace
 *                                to stderr and the server error log.
 */
void
cub_log_backtrace_once_fd (const char *tag, const char *op, size_t size)
{
  char buf[512];
  size_t pos = 0;
  pos = guard_append_str (buf, pos, sizeof (buf), tag);
  pos = guard_append_str (buf, pos, sizeof (buf), ": ");
  pos = guard_append_str (buf, pos, sizeof (buf), op);
  pos = guard_append_str (buf, pos, sizeof (buf), "(size=");
  pos = guard_append_u64 (buf, pos, sizeof (buf), size);
  pos = guard_append_str (buf, pos, sizeof (buf), ")\n");

  int log_fd = er_get_msglog_fd ();
  guard_write_all (STDERR_FILENO, buf, pos);
  if (log_fd >= 0 && log_fd != STDERR_FILENO)
    {
      guard_write_all (log_fd, buf, pos);
    }

#if defined(__linux__)
  void *frames[64];
  int n = backtrace (frames, 64);
  if (n > 0)
    {
      backtrace_symbols_fd (frames, n, STDERR_FILENO);
      if (log_fd >= 0 && log_fd != STDERR_FILENO)
	{
	  backtrace_symbols_fd (frames, n, log_fd);
	}
    }
#endif
}

#if !defined (NDEBUG)
/*
 * cub_forbidden_alloc_abort () - print the offending site and a non-allocating backtrace to stderr
 *                                and the server error log, then abort.
 *
 * Does not call er_dump_call_stack (), which allocates via MHT_TABLE / addr2line / strdup ().
 */
[[noreturn]] void
cub_forbidden_alloc_abort (const char *op, const char *file, int line, size_t size)
{
  static thread_local bool tls_in_abort = false;

  if (tls_in_abort)
    {
      _exit (134);
    }
  tls_in_abort = true;

  char buf[512];
  size_t pos = 0;
  pos = guard_append_str (buf, pos, sizeof (buf), "forbidden server ");
  pos = guard_append_str (buf, pos, sizeof (buf), op);
  pos = guard_append_str (buf, pos, sizeof (buf), "(size=");
  pos = guard_append_u64 (buf, pos, sizeof (buf), size);
  pos = guard_append_str (buf, pos, sizeof (buf), ") at ");
  pos = guard_append_str (buf, pos, sizeof (buf), file);
  pos = guard_append_str (buf, pos, sizeof (buf), ":");
  pos = guard_append_u64 (buf, pos, sizeof (buf), (line > 0) ? (size_t) line : 0);
  pos = guard_append_str (buf, pos, sizeof (buf), "\n");

  int log_fd = er_get_msglog_fd ();
  guard_write_all (STDERR_FILENO, buf, pos);
  if (log_fd >= 0 && log_fd != STDERR_FILENO)
    {
      guard_write_all (log_fd, buf, pos);
    }

#if defined(__linux__)
  void *frames[64];
  int n = backtrace (frames, 64);
  if (n > 0)
    {
      backtrace_symbols_fd (frames, n, STDERR_FILENO);
      if (log_fd >= 0 && log_fd != STDERR_FILENO)
	{
	  backtrace_symbols_fd (frames, n, log_fd);
	}
    }
#endif

  abort ();
}
#endif // !NDEBUG

/* memory_wrapper.hpp gives CUBRID source a new(__FILE__, __LINE__) form, but STL containers, headers
 * included before memory_wrapper.hpp and the standard library code linked into libcubrid allocate
 * with the global operator new. All forms of the global operator new and delete, including the
 * aligned ones, are replaced here, so that every block in libcubrid is allocated through
 * memory_cwrapper.h or the C library and released by wrapped_operator_delete ().
 *
 * The replacement functions must not be inline and must be defined only once, so they are defined
 * in this file instead of memory_wrapper.hpp. memory_wrapper.map keeps them local to libcubrid, and
 * libcubrid links its own copy of libstdc++ (cubrid/CMakeLists.txt), so the out-of-line members of
 * std::string and the other standard library code call them too. */

/* alignment 0 is the default alignment of malloc () */
static void *
wrapped_operator_new (size_t size, size_t alignment)
{
  /* the monitor's own allocations stay off memseg to avoid recursion during dump/shutdown */
  if (mmon_untracked)
    {
      if (alignment == 0)
	{
	  return cub_sys_malloc (size, "memory monitor internal");
	}
      return cub_sys_aligned_alloc (alignment, size, "memory monitor internal");
    }

#if !defined (NDEBUG)
  if (size >= (size_t) (1024U * 1024U) && memseg_is_request_thread () && !cubmem::library_new_scope::is_open ())
    {
      cub_forbidden_alloc_abort ("operator new (>=1MiB in cpp_runtime)", __FILE__, __LINE__, size);
    }
#endif

  if (alignment == 0)
    {
      return shmem_heap_alloc_unlimited_throwing (SHMEM_ID_CPP_RUNTIME, size);
    }
  return shmem_heap_alloc_aligned_unlimited_throwing (SHMEM_ID_CPP_RUNTIME, alignment, size);
}

static void *
operator_new (size_t size, size_t alignment)
{
  void *p = NULL;

  /* operator new must return a unique pointer even for size 0 */
  if (size == 0)
    {
      size = 1;
    }

  while ((p = wrapped_operator_new (size, alignment)) == NULL)
    {
      std::new_handler handler = std::get_new_handler ();

      if (handler == NULL)
	{
	  throw std::bad_alloc ();
	}
      handler ();
    }

  return p;
}

void *
operator new (size_t size)
{
  return operator_new (size, 0);
}

void *
operator new[] (size_t size)
{
  return operator new (size);
}

void *
operator new (size_t size, const std::nothrow_t &) noexcept
{
  try
    {
      return operator new (size);
    }
  catch (...)
    {
      return NULL;
    }
}

void *
operator new[] (size_t size, const std::nothrow_t &) noexcept
{
  try
    {
      return operator new[] (size);
    }
  catch (...)
    {
      return NULL;
    }
}

void *
operator new (size_t size, std::align_val_t alignment)
{
  /* posix_memalign () takes no alignment smaller than a pointer */
  return operator_new (size, (size_t) alignment < sizeof (void *) ? sizeof (void *) : (size_t) alignment);
}

void *
operator new[] (size_t size, std::align_val_t alignment)
{
  return operator new (size, alignment);
}

void *
operator new (size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept
{
  try
    {
      return operator new (size, alignment);
    }
  catch (...)
    {
      return NULL;
    }
}

void *
operator new[] (size_t size, std::align_val_t alignment, const std::nothrow_t &) noexcept
{
  try
    {
      return operator new[] (size, alignment);
    }
  catch (...)
    {
      return NULL;
    }
}

/* Mainly delete (void *ptr, size_t sz) / delete [] (void *ptr, size_t sz) is called,
 * but when deleting arrays of destructible class types, including incomplete types,
 * either delete (void *ptr) / delete [] (void *ptr) or delete (void *ptr, size_t sz) /
 * delete [] (void *ptr, size_t sz) can be called. */
static inline void
wrapped_operator_delete (void *ptr) noexcept
{
  if (ptr != NULL && !memseg_try_free (ptr))
    {
      cub_sys_free (ptr, "non-memseg operator delete");
    }
}

void
operator delete (void *ptr) noexcept
{
  wrapped_operator_delete (ptr);
}

void
operator delete (void *ptr, size_t sz) noexcept
{
  (void) sz;
  wrapped_operator_delete (ptr);
}

void
operator delete [] (void *ptr) noexcept
{
  wrapped_operator_delete (ptr);
}

void
operator delete [] (void *ptr, size_t sz) noexcept
{
  (void) sz;
  wrapped_operator_delete (ptr);
}

void
operator delete (void *ptr, const std::nothrow_t &) noexcept
{
  wrapped_operator_delete (ptr);
}

void
operator delete [] (void *ptr, const std::nothrow_t &) noexcept
{
  wrapped_operator_delete (ptr);
}

void
operator delete (void *ptr, std::align_val_t) noexcept
{
  wrapped_operator_delete (ptr);
}

void
operator delete (void *ptr, size_t sz, std::align_val_t) noexcept
{
  (void) sz;
  wrapped_operator_delete (ptr);
}

void
operator delete [] (void *ptr, std::align_val_t) noexcept
{
  wrapped_operator_delete (ptr);
}

void
operator delete [] (void *ptr, size_t sz, std::align_val_t) noexcept
{
  (void) sz;
  wrapped_operator_delete (ptr);
}

void
operator delete (void *ptr, std::align_val_t, const std::nothrow_t &) noexcept
{
  wrapped_operator_delete (ptr);
}

void
operator delete [] (void *ptr, std::align_val_t, const std::nothrow_t &) noexcept
{
  wrapped_operator_delete (ptr);
}

#endif // !WINDOWS && SERVER_MODE
