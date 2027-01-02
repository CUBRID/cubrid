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
 * memory_wrapper.hpp - Overloading operator new, delete with all wrapping allocation functions
 */

#ifndef _MEMORY_WRAPPER_HPP_
#define _MEMORY_WRAPPER_HPP_

#include <new>
#include <utility>

template <typename T, typename... Args>
inline T *placement_new (T *ptr, Args &&... args)
{
  return new (ptr) T (std::forward<Args> (args)...);
}

#if !defined(WINDOWS)

#include "memory_cwrapper.h"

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

#if defined(SERVER_MODE) && !defined(CUBRID_UNIT_TEST_BINARY)
#include <cstddef>

/* Server code must allocate from an owner heap in BOTH optdebug and release builds.
 * Audited libc calls use cub_sys_* (..., reason) and are listed in cubrid/server_alloc_allowlist.txt. */
/* *INDENT-OFF* */
void *cub_server_malloc_forbidden (size_t) = delete; /* Use db_private_alloc, workmem_qctx_alloc, workmem_session_alloc, shmem_alloc_unlimited, or cub_sys_malloc with a reason. */
void *cub_server_calloc_forbidden (size_t, size_t) = delete; /* Use db_private_alloc + memset, shmem_calloc_unlimited, or cub_sys_calloc with a reason. */
void *cub_server_realloc_forbidden (void *, size_t) = delete; /* Use db_private_realloc, memseg_realloc, shmem_realloc_unlimited, or cub_sys_realloc with a reason. */
char *cub_server_strdup_forbidden (const char *) = delete; /* Use db_private_strdup, shmem_strdup_unlimited, or cub_sys_strdup with a reason. */
char *cub_server_strndup_forbidden (const char *, size_t) = delete; /* Use db_private_strndup, shmem_alloc_unlimited + memcpy, or cub_sys_strndup with a reason. */
void cub_server_free_forbidden (void *) = delete; /* Use db_private_free, memseg_free, shmem_free, or cub_sys_free with a reason. */

namespace cubmem
{
  struct forbidden_plain_new_t {};
}

void *operator new (size_t, cubmem::forbidden_plain_new_t, const char *, int) = delete; /* Use cubmem::alloc_new<T> (heap_id, ...), shmem_new_unlimited (OWNER, T, ...), or cubmem::vector/string with heap_id. */
void *operator new[] (size_t, cubmem::forbidden_plain_new_t, const char *, int) = delete; /* Use cubmem::alloc_new_array<T> (heap_id, n), shmem_new_array_unlimited (OWNER, T, n), or cubmem::vector with heap_id. */
void *operator new (size_t, std::align_val_t, cubmem::forbidden_plain_new_t, const char *, int) = delete; /* Use memseg_alloc_aligned or shmem_heap_alloc_aligned_unlimited (or _limited). */
void *operator new[] (size_t, std::align_val_t, cubmem::forbidden_plain_new_t, const char *, int) = delete; /* Use memseg_alloc_aligned or shmem_heap_alloc_aligned_unlimited (or _limited). */
/* *INDENT-ON* */

#undef malloc
#undef calloc
#undef realloc
#undef strdup
#undef strndup
#undef free
#undef new

#define malloc(sz) cub_server_malloc_forbidden (sz)
#define calloc(num, sz) cub_server_calloc_forbidden (num, sz)
#define realloc(ptr, sz) cub_server_realloc_forbidden (ptr, sz)
#define strdup(str) cub_server_strdup_forbidden (str)
#define strndup(str, sz) cub_server_strndup_forbidden (str, sz)
#define free(ptr) cub_server_free_forbidden (ptr)
#define new new (cubmem::forbidden_plain_new_t {}, __FILE__, __LINE__)
#endif // SERVER_MODE && !CUBRID_UNIT_TEST_BINARY
#endif // !WINDOWS

#endif // _MEMORY_WRAPPER_HPP_
