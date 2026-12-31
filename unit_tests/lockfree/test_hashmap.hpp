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

#ifndef _TEST_HASHMAP_HPP_
#define _TEST_HASHMAP_HPP_

#include "error_context.hpp"

#include <utility>

namespace test_lockfree
{
  // the free list of lf_hash_table saves the error of its thread, as each thread of the server has one
  template <typename F>
  auto
  with_error_context (F f)
  {
    return [f] (auto &&... args)
    {
      cuberr::context er_context (true);
      f (std::forward<decltype (args)> (args)...);
    };
  }

  int test_hashmap_functional (bool short_version);
  int test_hashmap_performance ();
} // namespace test_lockfree

#endif // !_TEST_HASHMAP_HPP_
