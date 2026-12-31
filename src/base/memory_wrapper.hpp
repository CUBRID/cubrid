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
#include <type_traits>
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
 * because its macros (new, malloc, calloc, realloc, strdup and free) also change these names in every
 * header that is included after them.
 * So memory_wrapper.hpp cannot be included in header file, but memory_cwrapper.h can be included:
 * it defines only the cub_* functions that the macros call.
 * The macros do not work in a header file, so define a function that allocates or frees in a source file.
 *                        HEADER FILE(.h/.hpp)    |   SOURCE FILE(.c/.cpp)    |   INCLUDE LOCATION
 * memory_cwrapper.h          CAN INCLUDE         |     CAN INCLUDE           |       ANYWHERE
 * memory_wrapper.hpp         CANNOT INCLUDE      |     CAN INCLUDE           |   END OF INCLUDE
 */

/* AddressSanitizer: GCC defines __SANITIZE_ADDRESS__, and clang provides __has_feature (address_sanitizer) */
#if defined(__SANITIZE_ADDRESS__)
#define CUB_ADDRESS_SANITIZER
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CUB_ADDRESS_SANITIZER
#endif
#endif

/*
 * With AddressSanitizer, the overloaded new/delete below are not used.
 * Consequently, the memory monitor does not track C++ new/delete in this case
 * (while the malloc/free family is still tracked)
 */
#if defined(SERVER_MODE) && !defined(CUB_ADDRESS_SANITIZER)
/*
 * The macro below turns each new expression into a placement form, so the compiler looks only for functions that also
 * take the file and the line. It gives no warning when it does not find the one it needs:
 *
 *   - new of a type with a larger alignment than malloc () gives (alignas (64), for example) takes the function with
 *     std::align_val_t. Without it the object silently gets the alignment of malloc ().
 *   - when a constructor throws, the block is freed with the operator delete that has the same additional parameters.
 *     Without it the block leaks.
 */
inline void *operator new (size_t size, const char *file, const int line) noexcept
{
  return cub_alloc (size, file, line);
}

inline void *operator new[] (size_t size, const char *file, const int line) noexcept
{
  return cub_alloc (size, file, line);
}

inline void *operator new (size_t size, std::align_val_t alignment, const char *file, const int line) noexcept
{
  return cub_aligned_alloc ((size_t) alignment, size, file, line);
}

inline void *operator new[] (size_t size, std::align_val_t alignment, const char *file, const int line) noexcept
{
  return cub_aligned_alloc ((size_t) alignment, size, file, line);
}

/* called when the constructor of a new object throws */
inline void operator delete (void *ptr, const char *, const int) noexcept
{
  ::operator delete (ptr);
}

inline void operator delete[] (void *ptr, const char *, const int) noexcept
{
  ::operator delete[] (ptr);
}

inline void operator delete (void *ptr, std::align_val_t alignment, const char *, const int) noexcept
{
  ::operator delete (ptr, alignment);
}

inline void operator delete[] (void *ptr, std::align_val_t alignment, const char *, const int) noexcept
{
  ::operator delete[] (ptr, alignment);
}

/* The blocks above are released by the global operator delete, which is replaced in memory_wrapper.cpp
 * together with the global operator new. */

#define new new(__FILE__, __LINE__)
#endif // SERVER_MODE && !CUB_ADDRESS_SANITIZER

#if defined(SERVER_MODE)
/*
 * realloc () moves the block as bytes. The compiler checks the type of the block for the library's realloc (), but not
 * for cub_realloc (void *), so the macro below reaches this overload with a typed pointer.
 */
template <typename T>
inline void *cub_realloc (T *ptr, size_t size, const char *file, const int line)
{
  static_assert (std::is_trivially_copyable<T>::value, "realloc moves only trivially copyable types");
  return cub_realloc (static_cast<void *> (ptr), size, file, line);
}

#define malloc(sz) cub_alloc(sz, __FILE__, __LINE__)
#define calloc(num, sz) cub_calloc(num, sz, __FILE__, __LINE__)
#define realloc(ptr, sz) cub_realloc(ptr, sz, __FILE__, __LINE__)
#define strdup(str) cub_strdup(str, __FILE__, __LINE__)
#define free(ptr) cub_free(ptr)
#endif // SERVER_MODE
#endif // !WINDOWS

#endif // _MEMORY_WRAPPER_HPP_
