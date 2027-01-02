/*
 *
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
 * memory_cwrapper.h - managing memory with allocating wrapper functions
 *                     and memory monitor
 */

#ifndef _MEMORY_CWRAPPER_H_
#define _MEMORY_CWRAPPER_H_

/* ***IMPORTANT!!***
 * memory_wrapper.hpp has a restriction that it must locate at the end of including section
 * because its macros (new, malloc, calloc, realloc, strdup, strndup and free) also change these names in every
 * header that is included after them.
 * So memory_wrapper.hpp cannot be included in header file, but memory_cwrapper.h can be included:
 * it defines no macros (only audited cub_sys_* helpers and non-server cub_aligned_alloc).
 * The macros do not work in a header file, so define a function that allocates or frees in a source file.
 *                        HEADER FILE(.h/.hpp)    |   SOURCE FILE(.c/.cpp)    |   INCLUDE LOCATION
 * memory_cwrapper.h          CAN INCLUDE         |     CAN INCLUDE           |       ANYWHERE
 * memory_wrapper.hpp         CANNOT INCLUDE      |     CAN INCLUDE           |   END OF INCLUDE
 */

#if !defined(WINDOWS)
#include <stdlib.h>		/* posix_memalign (), size_t */
#include <stdint.h>		/* SIZE_MAX */
#include <string.h>		/* strdup (), strndup () */
#include <assert.h>

/* Explicit permitted system-allocator API (short audited allowlist only).
 * Every call names why it must use glibc malloc/free instead of an owner heap. */
static inline void *
cub_sys_malloc (size_t size, const char *reason)
{
  (void) reason;
  return (malloc) (size);
}

static inline void *
cub_sys_calloc (size_t num, size_t size, const char *reason)
{
  (void) reason;
  return (calloc) (num, size);
}

static inline void *
cub_sys_realloc (void *ptr, size_t size, const char *reason)
{
  (void) reason;
  return (realloc) (ptr, size);
}

static inline char *
cub_sys_strdup (const char *str, const char *reason)
{
  (void) reason;
  return (strdup) (str);
}

static inline char *
cub_sys_strndup (const char *str, size_t size, const char *reason)
{
  (void) reason;
  return (strndup) (str, size);
}

static inline void
cub_sys_free (void *ptr, const char *reason)
{
  (void) reason;
  (free) (ptr);
}

static inline void *
cub_sys_aligned_alloc (size_t alignment, size_t size, const char *reason)
{
  void *p = NULL;
  (void) reason;
  if (posix_memalign (&p, alignment, size) != 0)
    {
      return NULL;
    }
  return p;
}

#ifdef SERVER_MODE
#ifdef __cplusplus
extern "C"
{
#endif
  extern void cub_malloc_guard_init (void);
  extern void cub_log_backtrace_once_fd (const char *tag, const char *op, size_t size);
#if !defined (NDEBUG)
  [[noreturn]] extern void cub_forbidden_alloc_abort (const char *op, const char *file, int line, size_t size);
#endif
#ifdef __cplusplus
}
#endif

#include "memory_monitor_sr.hpp"
#endif				// SERVER_MODE

/* cub_aligned_alloc () - over-aligned allocation for non-server builds
 * (SA_MODE, CS_MODE). SERVER_MODE must use an owner allocator (db_private_*,
 * workmem_qctx_*, workmem_session_*, shmem_*). */
#if !defined (SERVER_MODE)
static inline void *
cub_aligned_alloc (size_t alignment, size_t size, const char *file, const int line)
{
  void *p = NULL;

  /* alignment must be a non-zero power of two (posix_memalign () contract). */
  assert (alignment != 0 && (alignment & (alignment - 1)) == 0);

  (void) file;
  (void) line;
  if (posix_memalign (&p, alignment, size) != 0)
    {
      return NULL;
    }
  return p;
}
#endif // !SERVER_MODE
#endif // !WINDOWS

#endif // _MEMORY_CWRAPPER_H_
