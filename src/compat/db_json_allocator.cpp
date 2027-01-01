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

#include "db_json_allocator.hpp"

#include "error_manager.h"
#include "memory_alloc.h"
#include "memory_private_allocator.hpp"
#if defined (SERVER_MODE)
#include "memory_segment.h"
#endif
#include "system_parameter.h"

#include <new>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

void
json_throw_no_memory (size_t size)
{
  if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
    }
  throw std::bad_alloc ();
}

#if defined (SERVER_MODE)
static thread_local bool tl_Json_request_scope = false;

json_request_scope::json_request_scope ()
  : m_save (tl_Json_request_scope)
{
  tl_Json_request_scope = true;
}

json_request_scope::~json_request_scope ()
{
  tl_Json_request_scope = m_save;
}

static thread_local bool tl_Json_never_refused = false;

json_never_refused_scope::json_never_refused_scope ()
  : m_save (tl_Json_never_refused)
{
  tl_Json_never_refused = true;
}

json_never_refused_scope::~json_never_refused_scope ()
{
  tl_Json_never_refused = m_save;
}

void *
json_crt_malloc (size_t size)
{
  if (tl_Json_request_scope)
    {
      return json_private_malloc (size);
    }
  if (tl_Json_never_refused)
    {
      return shmem_heap_alloc_never_refused (SHMEM_ID_DOMAIN_CACHE, size);
    }
  return shmem_heap_alloc_limited (SHMEM_ID_DOMAIN_CACHE, size);
}

void *
json_crt_realloc (void *ptr, size_t new_size)
{
  if (tl_Json_request_scope)
    {
      return JSON_PRIVATE_ALLOCATOR ().Realloc (ptr, 0, new_size);
    }
  if (tl_Json_never_refused)
    {
      return shmem_heap_realloc_never_refused (SHMEM_ID_DOMAIN_CACHE, ptr, new_size);
    }
  return shmem_heap_realloc_limited (SHMEM_ID_DOMAIN_CACHE, ptr, new_size);
}

void
json_crt_free (void *ptr)
{
  if (tl_Json_request_scope)
    {
      json_private_free (ptr);
      return;
    }
  shmem_heap_free (ptr);
}

void *
json_private_malloc (size_t size)
{
  return JSON_PRIVATE_ALLOCATOR ().Malloc (size);
}

void
json_private_free (void *ptr)
{
  JSON_PRIVATE_ALLOCATOR::Free (ptr);
}
#endif

void *
JSON_PRIVATE_ALLOCATOR::Malloc (size_t size)
{
  if (size)			//  behavior of malloc(0) is implementation defined.
    {
      cubmem::no_refusal scope (size);
      char *p = (char *) db_private_alloc (NULL, size);
      if (prm_get_bool_value (PRM_ID_JSON_LOG_ALLOCATIONS))
	{
	  er_print_callstack (ARG_FILE_LINE, "JSON_ALLOC: Traced pointer=%p\n", p);
	}
      return json_check_memory (p, size);
    }
  else
    {
      return NULL;		// standardize to returning NULL.
    }
}

void *
JSON_PRIVATE_ALLOCATOR::Realloc (void *originalPtr, size_t originalSize, size_t newSize)
{
  (void) originalSize;
  char *p;
  if (newSize == 0)
    {
      db_private_free (NULL, originalPtr);
      return NULL;
    }
  cubmem::no_refusal scope (newSize);
  p = (char *) db_private_realloc (NULL, originalPtr, newSize);
  if (prm_get_bool_value (PRM_ID_JSON_LOG_ALLOCATIONS))
    {
      er_print_callstack (ARG_FILE_LINE, "Traced pointer=%p\n", p);
    }
  return json_check_memory (p, newSize);
}

void
JSON_PRIVATE_ALLOCATOR::Free (void *ptr)
{
  db_private_free (NULL, ptr);
}

const bool JSON_PRIVATE_ALLOCATOR::kNeedFree = true;
