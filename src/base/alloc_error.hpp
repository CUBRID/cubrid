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
 * alloc_error.hpp - turn allocation failures into CUBRID error codes
 *
 * Engine interfaces report errors with er_set () and a negative error code, and a C++ exception must not cross them
 * (src/AGENTS.md). Two allocation failure models meet at those interfaces:
 *
 *   - Standard library code (containers, std::string, std::function) and any `new` that the memory_wrapper.hpp macro
 *     does not rewrite (headers, templates, SA_MODE, CS_MODE, ASan builds) throw std::bad_alloc.
 *   - In a SERVER_MODE source file that includes memory_wrapper.hpp, `new T` is the no-throw form and returns NULL.
 *
 * The helpers below give a caller one result in every build mode: an error code with er_set () done.
 *
 *   cubmem::catch_alloc_error (f)  calls f () and turns the allocation exceptions it throws into
 *                                  ER_OUT_OF_VIRTUAL_MEMORY. Use it around a throwing call in a function that returns
 *                                  an error code, and release what the function holds on the error path.
 *   cubmem::new_nothrow<T> (ARG_FILE_LINE, ...) creates T and returns NULL (with ER_OUT_OF_VIRTUAL_MEMORY set) instead
 *                                  of throwing or returning an unchecked NULL. Release the object with delete.
 *
 * Do not call a throwing operation while a page latch, a lock, a critical section or a mutex is held and rely on a
 * catch further up: C-style frames do not release those resources when an exception passes through them. Allocate
 * before acquiring them, or catch right at the call with catch_alloc_error () and take the normal release path.
 *
 * Exceptions other than allocation failures (std::out_of_range, std::bad_function_call, ...) are not caught. They
 * mean a broken invariant, not a lack of memory.
 *
 * This header must be included before memory_wrapper.hpp (as every header is), so `new` in it is the standard form.
 */

#ifndef _ALLOC_ERROR_HPP_
#define _ALLOC_ERROR_HPP_

#include "error_code.h"
#include "error_manager.h"
#include "mem_block.hpp"

#include <cstddef>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

/* the location of the caller, for er_set () */
#if defined (__GNUC__) || defined (__clang__)
#define CUBMEM_CALLER_FILE __builtin_FILE ()
#define CUBMEM_CALLER_LINE __builtin_LINE ()
#else
#define CUBMEM_CALLER_FILE __FILE__
#define CUBMEM_CALLER_LINE __LINE__
#endif

namespace cubmem
{
  inline void
  set_out_of_memory_error (size_t size, const char *file, int line)
  {
    er_set (ER_ERROR_SEVERITY, file, line, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
  }

  /* keeps an ER_OUT_OF_VIRTUAL_MEMORY that the allocator set, as it may name the limit that was the reason */
  inline int
  ensure_out_of_memory_error (size_t size = 0, const char *file = CUBMEM_CALLER_FILE, int line = CUBMEM_CALLER_LINE)
  {
    if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
      {
	set_out_of_memory_error (size, file, line);
      }
    return ER_OUT_OF_VIRTUAL_MEMORY;
  }

  /*
   * catch_alloc_error () - call f () and turn an allocation failure it throws into an error code
   *
   *   return    : NO_ERROR, ER_OUT_OF_VIRTUAL_MEMORY, or the error code f () returns when it returns int
   *   f (in)    : callable taking no argument, returning void or int
   *   size (in) : bytes reported in the error message when the exception does not carry the size
   *
   * Catches cubmem::bad_block_alloc (reports the size it requested), std::bad_alloc (including
   * std::bad_array_new_length) and std::length_error (a request larger than the container's max_size ()). The standard
   * containers leave themselves unchanged when a single insert, emplace or push_back throws, so the caller's
   * containers are still valid after an error.
   */
  template <typename F>
  int
  catch_alloc_error (F &&f, size_t size = 0, const char *file = CUBMEM_CALLER_FILE, int line = CUBMEM_CALLER_LINE)
  {
    try
      {
	if constexpr (std::is_same_v<std::invoke_result_t<F>, void>)
	  {
	    std::forward<F> (f) ();
	    return NO_ERROR;
	  }
	else
	  {
	    static_assert (std::is_convertible_v<std::invoke_result_t<F>, int>, "f () must return void or int");
	    return std::forward<F> (f) ();
	  }
      }
    catch (const bad_block_alloc &e)
      {
	(void) ensure_out_of_memory_error (e.requested (), file, line);
      }
    catch (const std::bad_alloc &)
      {
	(void) ensure_out_of_memory_error (size, file, line);
      }
    catch (const std::length_error &)
      {
	set_out_of_memory_error (size, file, line);
      }
    return ER_OUT_OF_VIRTUAL_MEMORY;
  }

  /*
   * new_nothrow () - create an object without throwing an allocation failure
   *
   *   return    : the new object, or NULL with ER_OUT_OF_VIRTUAL_MEMORY set
   *   file (in) : caller's source file name (pass ARG_FILE_LINE)
   *   line (in) : caller's source line number
   *   args (in) : constructor arguments
   *
   * Uses the no-throw operator new, and catches an allocation failure that T's constructor throws (for example from a
   * member container). It behaves the same in every build mode, so a caller checks only for NULL.
   */
  template <typename T, typename... Args>
  T *
  new_nothrow (const char *file, int line, Args &&... args)
  {
    T *ptr = NULL;

    try
      {
	ptr = new (std::nothrow) T (std::forward<Args> (args)...);
      }
    catch (const std::bad_alloc &)
      {
	/* T's constructor failed; its memory was already released */
	ptr = NULL;
      }
    catch (const std::length_error &)
      {
	ptr = NULL;
      }

    if (ptr == NULL)
      {
	set_out_of_memory_error (sizeof (T), file, line);
      }
    return ptr;
  }
}

#endif /* _ALLOC_ERROR_HPP_ */
