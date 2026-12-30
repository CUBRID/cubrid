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

//
// cubrid rapidjson header
// include this header instead of specific rapid json header
//

#ifndef _DB_RAPIDJSON_HPP_
#define _DB_RAPIDJSON_HPP_

// disable rapidjson compile warnings
#if defined (__GNUC__)
#pragma GCC system_header
#endif

#include <cstdlib>

// rapidjson uses what its allocators return without a check. They throw std::bad_alloc, with the error set, when there is no
// memory: JSON_PRIVATE_ALLOCATOR, and by these macros rapidjson::CrtAllocator, which rapidjson also takes by itself (the
// paths of a schema). The functions of db_json.hpp catch it: it never leaves the JSON module.
[[noreturn]] void json_throw_no_memory (size_t size);

inline void *
json_check_memory (void *ptr, size_t size)
{
  if (ptr == NULL)
    {
      json_throw_no_memory (size);
    }
  return ptr;
}

#if defined (SERVER_MODE)
void *json_crt_malloc (size_t size);
void *json_crt_realloc (void *ptr, size_t new_size);
void json_crt_free (void *ptr);

struct json_crt_new_tag_t {};

inline void *
operator new (size_t size, json_crt_new_tag_t)
{
  return json_check_memory (json_crt_malloc (size), size);
}

inline void
operator delete (void *ptr, json_crt_new_tag_t) noexcept
{
  json_crt_free (ptr);
}

template <typename T>
inline void
json_crt_delete (T *ptr)
{
  if (ptr != nullptr)
    {
      ptr->~T ();
      json_crt_free (ptr);
    }
}

#define RAPIDJSON_MALLOC(size) json_check_memory (json_crt_malloc (size), size)
#define RAPIDJSON_REALLOC(ptr, new_size) json_check_memory (json_crt_realloc (ptr, new_size), new_size)
#define RAPIDJSON_FREE(ptr) json_crt_free (ptr)
#define RAPIDJSON_NEW(TypeName) new (json_crt_new_tag_t {}) TypeName
#define RAPIDJSON_DELETE(x) json_crt_delete (x)
#else
#define RAPIDJSON_MALLOC(size) json_check_memory (malloc (size), size)
#define RAPIDJSON_REALLOC(ptr, new_size) json_check_memory (realloc (ptr, new_size), new_size)
#endif

#include "rapidjson/allocators.h"
#include "rapidjson/document.h"
#include "rapidjson/encodings.h"
#include "rapidjson/error/en.h"
#include "rapidjson/pointer.h"
#include "rapidjson/rapidjson.h"
#include "rapidjson/schema.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#endif /*_DB_RAPIDJSON_HPP_*/
