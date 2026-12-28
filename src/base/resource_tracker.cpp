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

/*
 * resource_tracker.cpp - implementation to track resource usage (allocations, page fixes) and detect leaks
 */

#include "resource_tracker.hpp"

#include "error_manager.h"

#include <iostream>
#include <cstring>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubbase
{
  resource_origin::resource_origin (const char *file /* = "" */, int line /* = 0 */, const char *func /* = "" */,
				    const char *purpose /* = "" */)
    : m_file (file)
    , m_line (line)
    , m_func (func)
    , m_purpose (purpose)
  {
    //
  }

  bool
  resource_origin::operator< (const resource_origin &other) const
  {
    // the same literal may have an address in each file it is written in, which only makes a line more in a dump
    return std::tie (m_file, m_line, m_func, m_purpose)
	   < std::tie (other.m_file, other.m_line, other.m_func, other.m_purpose);
  }

  std::ostream &
  operator<< (std::ostream &os, const resource_origin &origin)
  {
    const char *file = std::strrchr (origin.m_file, '/');
    if (origin.m_purpose[0] != '\0')
      {
	os << "\"" << origin.m_purpose << "\" in " << origin.m_func << " () ";
      }
    os << (file != nullptr ? file + 1 : origin.m_file) << ":" << origin.m_line;
    return os;
  }

  resource_tracker_item::resource_tracker_item (const resource_origin &origin, std::size_t size, const char *kind,
      std::uint64_t sequence, unsigned reuse)
    : m_origin (origin)
    , m_grown ()
    , m_size (size)
    , m_kind (kind)
    , m_sequence (sequence)
    , m_reuse_count (reuse)
  {
    //
  }

  std::ostream &
  operator<< (std::ostream &os, const resource_tracker_item &item)
  {
    os << item.m_origin;
    if (item.m_grown.m_line != 0)
      {
	os << ", grown last by " << item.m_grown;
      }
    if (item.m_kind[0] != '\0')
      {
	os << " | " << item.m_kind;
      }
    os << " | amount=" << item.m_reuse_count << " | taken as no. " << item.m_sequence;
    return os;
  }

#if !defined (NDEBUG)
  static thread_local const resource_origin *Restrack_first_caller = nullptr;

  restrack_caller::restrack_caller (const char *file, int line, const char *func, const char *purpose)
    : m_origin (file, line, func, purpose)
    , m_is_first (Restrack_first_caller == nullptr)
  {
    if (m_is_first)
      {
	Restrack_first_caller = &m_origin;
      }
  }

  restrack_caller::~restrack_caller ()
  {
    if (m_is_first)
      {
	Restrack_first_caller = nullptr;
      }
  }

  const resource_origin &
  restrack_caller::get (void)
  {
    static const resource_origin unknown ("unknown place", 0);
    return Restrack_first_caller != nullptr ? *Restrack_first_caller : unknown;
  }

  static restrack_context_writer Restrack_context_writer = nullptr;

  void
  restrack_set_context_writer (restrack_context_writer writer)
  {
    Restrack_context_writer = writer;
  }

  void
  restrack_write_context (std::ostream &os)
  {
    if (Restrack_context_writer != nullptr)
      {
	Restrack_context_writer (os);
      }
  }
#endif // !NDEBUG

  //////////////////////////////////////////////////////////////////////////
  // debugging
  bool Restrack_has_error = false;
  bool Restrack_suppress_assert = false;

  bool
  restrack_pop_error (void)
  {
    bool ret = Restrack_has_error;
    Restrack_has_error = false;
    return ret;
  }

  void
  restrack_set_error (bool error)
  {
    Restrack_has_error = Restrack_has_error || error;
  }

  void
  restrack_set_suppress_assert (bool suppress)
  {
    Restrack_suppress_assert = suppress;
  }

  bool
  restrack_is_assert_suppressed (void)
  {
    return Restrack_suppress_assert;
  }

  void
  restrack_log (const std::string &str)
  {
    if (!er_is_initialized ())
      {
	/* a unit test */
	std::cerr << str;
	return;
      }
    _er_log_debug (ARG_FILE_LINE, "%s", str.c_str ());
  }

} // namespace cubbase
