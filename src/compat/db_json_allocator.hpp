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

class JSON_PRIVATE_ALLOCATOR
{
  public:
    static const bool kNeedFree;
    void *Malloc (size_t size);
    void *Realloc (void *originalPtr, size_t originalSize, size_t newSize);
    static void Free (void *ptr);
};

typedef rapidjson::MemoryPoolAllocator <JSON_PRIVATE_ALLOCATOR> JSON_PRIVATE_MEMPOOL;

// for a JSON schema, which stays with its domain
typedef rapidjson::CrtAllocator JSON_MALLOC_ALLOCATOR;

// for the stacks of the parser and of the writer, which belong to one request
#if defined (SERVER_MODE)
typedef JSON_PRIVATE_ALLOCATOR JSON_STACK_ALLOCATOR;

template <>
struct json_is_private<JSON_PRIVATE_ALLOCATOR>
{
  static const bool value = true;
};

template <>
struct json_is_private<JSON_PRIVATE_MEMPOOL>
{
  static const bool value = true;
};
#else
typedef rapidjson::CrtAllocator JSON_STACK_ALLOCATOR;
#endif

#endif
