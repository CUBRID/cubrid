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
// resource_origin.hpp - where a resource was taken and what for, for the trackers of the debug build
//                       (resource_tracker.hpp). Apart from the trackers, since the headers of the allocation functions
//                       need it.
//

#ifndef _RESOURCE_ORIGIN_HPP_
#define _RESOURCE_ORIGIN_HPP_

#include <iosfwd>

namespace cubbase
{
  //
  // resource_origin - where a resource was taken and what for. It keeps the pointers it is given: string literals only.
  //
  struct resource_origin
  {
    resource_origin (const char *file = "", int line = 0, const char *func = "", const char *purpose = "");

    bool operator< (const resource_origin &other) const;

    const char *m_file;
    int m_line;
    const char *m_func;
    const char *m_purpose;
  };
  std::ostream &operator<< (std::ostream &os, const resource_origin &origin);

#if !defined (NDEBUG)
  //
  // restrack_caller - while it lives, what this thread takes is tracked under the origin of the first restrack_caller:
  //    for a function that takes a resource and gives it to its caller, so that a leak names the caller
  //
  class restrack_caller
  {
    public:
      restrack_caller (const char *file, int line, const char *func, const char *purpose);
      ~restrack_caller ();
      restrack_caller (const restrack_caller &) = delete;
      restrack_caller &operator= (const restrack_caller &) = delete;

      // the first origin of this thread; an unknown one when there is none
      static const resource_origin &get (void);

    private:
      resource_origin m_origin;
      bool m_is_first;
  };
#endif // !NDEBUG
} // namespace cubbase

// for the macros of functions that take memory: the place they are written at, while the call runs
#define RESTRACK_HERE(purpose) cubbase::restrack_caller (__FILE__, __LINE__, __func__, purpose)

#endif // _RESOURCE_ORIGIN_HPP_
