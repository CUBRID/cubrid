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
 * test_worker_limits.cpp - how max_request_worker is divided
 *
 * - lock owners get their part first; regular tasks and blocking continuations divide the rest
 * - every part exists as soon as max_request_worker exceeds max_request_concurrency by two
 */

#include "catch2/catch.hpp"

#include "thread_worker_pool_elastic.hpp"

#include <cstddef>

namespace
{
  using pool_t = cubthread::worker_pool_elastic<cubthread::stats_t::off>;

  struct division
  {
    std::size_t regular;
    std::size_t continuation;
    std::size_t lock_owner;
  };

  division
  divide (std::size_t max_concurrency, std::size_t max_worker)
  {
    std::size_t lock_owner = pool_t::calculate_lock_owner_worker_limit (max_concurrency, max_worker);
    std::size_t regular = pool_t::calculate_regular_worker_limit (max_concurrency, max_worker - lock_owner);

    return { regular, max_worker - lock_owner - regular, lock_owner };
  }
}

TEST_CASE ("the parts of the default max_request_worker", "[worker_pool_elastic]")
{
  division d = divide (96, 4000);

  CHECK (d.regular == 3952);
  CHECK (d.continuation == 32);
  CHECK (d.lock_owner == 16);
}

TEST_CASE ("the parts of a small elastic range", "[worker_pool_elastic]")
{
  constexpr std::size_t CONCURRENCY = 8;

  division d = divide (CONCURRENCY, 16);
  CHECK (d.regular == 10);
  CHECK (d.continuation == 3);
  CHECK (d.lock_owner == 3);

  for (std::size_t headroom = 0; headroom <= 200; ++headroom)
    {
      CAPTURE (headroom);
      d = divide (CONCURRENCY, CONCURRENCY + headroom);

      CHECK (d.regular >= CONCURRENCY);
      CHECK ((d.continuation > 0) == (headroom >= 1));
      CHECK ((d.lock_owner > 0) == (headroom >= 2));
      CHECK (d.lock_owner <= d.continuation + 1);
    }
}
