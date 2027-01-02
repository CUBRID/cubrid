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
 * filesys_parser.cpp - parser module for fs (proc, sys...)
 */

#include "filesys_parser.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace os::parser
{
  cubmem::vector<cubmem::string> string_to_vector (const std::string_view view, const char separator)
  {
    const cubmem::heap_id hid = shmem_heap_id_unlimited (SHMEM_ID_BOOT_CONFIG);
    cubmem::vector<cubmem::string> vec (hid);
    std::size_t pos, end;

    pos = 0;
    while (pos < view.length ())
      {
	end = view.find (separator, pos);
	if (end == std::string_view::npos)
	  {
	    vec.emplace_back (hid, view.substr (pos));
	    break;
	  }
	vec.emplace_back (hid, view.substr (pos, end - pos));
	pos = end + 1;
      }

    return vec;
  }

  cubmem::vector<cubmem::string> string_to_vector (const std::string_view view, const std::string_view separator)
  {
    const cubmem::heap_id hid = shmem_heap_id_unlimited (SHMEM_ID_BOOT_CONFIG);
    cubmem::vector<cubmem::string> vec (hid);
    std::size_t pos, end;

    pos = 0;
    while (pos < view.length ())
      {
	end = view.find (separator, pos);
	if (end == std::string_view::npos)
	  {
	    vec.emplace_back (hid, view.substr (pos));
	    break;
	  }
	vec.emplace_back (hid, view.substr (pos, end - pos));
	pos = end + separator.length ();
      }

    return vec;
  }
}

