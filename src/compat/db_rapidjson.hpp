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
//
// In the server CrtAllocator takes shared memory, as a schema stays with its domain and a trace with its thread. What
// belongs to one request must not: it takes JSON_PRIVATE_ALLOCATOR, or json_request_scope where rapidjson names
// CrtAllocator by itself.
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

void *json_private_malloc (size_t size);
void json_private_free (void *ptr);

// While it lives, what this thread takes from CrtAllocator comes from the private heap of the request. All of it must be
// freed before the scope ends, and nothing that was there before may be freed or grown in it.
class json_request_scope
{
  public:
    json_request_scope ();
    ~json_request_scope ();

    json_request_scope (const json_request_scope &) = delete;
    json_request_scope &operator= (const json_request_scope &) = delete;

  private:
    bool m_save;
};

// While it lives, shared_memory_limit does not refuse what this thread takes from CrtAllocator. The blocks are shared ones as
// without it: they can be freed or grown at any time. For a trace, which would come out short without an error.
class json_never_refused_scope
{
  public:
    json_never_refused_scope ();
    ~json_never_refused_scope ();

    json_never_refused_scope (const json_never_refused_scope &) = delete;
    json_never_refused_scope &operator= (const json_never_refused_scope &) = delete;

  private:
    bool m_save;
};

// rapidjson creates the allocator objects of a document with new. Those of a type that takes private memory
// (db_json_allocator.hpp) are private too.
template <typename T>
struct json_is_private
{
  static const bool value = false;
};

template <typename T>
struct json_new_tag {};

template <typename T>
inline void *
operator new (size_t size, json_new_tag<T>)
{
  return json_is_private<T>::value ? json_private_malloc (size) : json_check_memory (json_crt_malloc (size), size);
}

template <typename T>
inline void
operator delete (void *ptr, json_new_tag<T>) noexcept
{
  json_is_private<T>::value ? json_private_free (ptr) : json_crt_free (ptr);
}

template <typename T>
inline void
json_delete (T *ptr)
{
  if (ptr != nullptr)
    {
      ptr->~T ();
      operator delete (ptr, json_new_tag<T> ());
    }
}

#define RAPIDJSON_MALLOC(size) json_check_memory (json_crt_malloc (size), size)
#define RAPIDJSON_REALLOC(ptr, new_size) json_check_memory (json_crt_realloc (ptr, new_size), new_size)
#define RAPIDJSON_FREE(ptr) json_crt_free (ptr)
#define RAPIDJSON_NEW(TypeName) new (json_new_tag<TypeName> ()) TypeName
#define RAPIDJSON_DELETE(x) json_delete (x)
#else
class json_request_scope
{
  public:
    json_request_scope () {}
};

class json_never_refused_scope
{
  public:
    json_never_refused_scope () {}
};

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
