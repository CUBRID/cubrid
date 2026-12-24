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

#ifndef _DB_JSON_PRIVATE_ALLOCATOR_
#define _DB_JSON_PRIVATE_ALLOCATOR_

#include "db_rapidjson.hpp"

// rapidjson uses what its allocators return without a check. Both allocators here throw std::bad_alloc, with the error set,
// when there is no memory. The functions of db_json.hpp catch it: it never leaves the JSON module.
[[noreturn]] void json_throw_no_memory (size_t size);

class JSON_PRIVATE_ALLOCATOR
{
  public:
    static const bool kNeedFree;
    void *Malloc (size_t size);
    void *Realloc (void *originalPtr, size_t originalSize, size_t newSize);
    static void Free (void *ptr);
};

typedef rapidjson::MemoryPoolAllocator <JSON_PRIVATE_ALLOCATOR> JSON_PRIVATE_MEMPOOL;

// JSON_MALLOC_ALLOCATOR - malloc for the stacks of the parser and of the writer, and for a JSON schema
class JSON_MALLOC_ALLOCATOR
{
  public:
    static const bool kNeedFree = true;
    void *Malloc (size_t size)
    {
      return size != 0 ? check (malloc (size), size) : NULL;
    }
    void *Realloc (void *originalPtr, size_t, size_t newSize)
    {
      if (newSize == 0)
	{
	  free (originalPtr);
	  return NULL;
	}
      return check (realloc (originalPtr, newSize), newSize);
    }
    static void Free (void *ptr)
    {
      free (ptr);
    }

  private:
    static void *check (void *ptr, size_t size)
    {
      if (ptr == NULL)
	{
	  json_throw_no_memory (size);
	}
      return ptr;
    }
};

#endif
