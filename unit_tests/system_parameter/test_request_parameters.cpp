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
 * test_request_parameters.cpp - the rule that max_request_concurrency and max_request_worker follow at run time
 *
 * - the lower limit of both parameters is 1, so SET SYSTEM PARAMETERS accepts a value below the core count. The
 *   concurrency slot daemon applies the change with cubthread::tune_request_parameters, and the request worker pool
 *   gives each core a share of the concurrency: every core must get at least one slot
 * - the core count and the client count are arguments, so the rule is checked for any host without waiting for the
 *   daemon
 */

#include "catch2/catch.hpp"

#include "concurrency_slot.hpp"

#include <cstddef>

namespace
{
  struct tuned
  {
    std::size_t concurrency;
    std::size_t worker;
  };

  /* the server passes CSS_MAX_CLIENT_COUNT; the rule takes the client count as an argument */
  const std::size_t max_client_count = 4000;

  tuned
  tune (std::size_t core_count, std::size_t concurrency, std::size_t worker,
	std::size_t client_count = max_client_count)
  {
    cubthread::tune_request_parameters (core_count, client_count, concurrency, worker);
    return { concurrency, worker };
  }
}

TEST_CASE ("a request concurrency below the core count is raised to the core count", "[request_parameters]")
{
  /* 4, 7: valid on a 4-core host, below the core count on an 8-core host */
  const std::size_t values[] = { 1, 4, 7 };

  for (std::size_t value : values)
    {
      tuned t = tune (8, value, 4000);
      REQUIRE (t.concurrency == 8);
      REQUIRE (t.worker == 4000);
    }

  REQUIRE (tune (80, 4, 4000).concurrency == 80);
}

TEST_CASE ("a request worker limit below the core count is raised to the core count", "[request_parameters]")
{
  /* the concurrency is at least the core count, so the rule that the worker limit is at least the concurrency */
  /* also gives this result */
  tuned t = tune (8, 8, 4);

  REQUIRE (t.concurrency == 8);
  REQUIRE (t.worker == 8);
}

TEST_CASE ("both values below the core count are raised to the core count", "[request_parameters]")
{
  tuned t = tune (8, 1, 1);

  REQUIRE (t.concurrency == 8);
  REQUIRE (t.worker == 8);
}

TEST_CASE ("every core gets at least one slot after the values are tuned", "[request_parameters]")
{
  const std::size_t core_counts[] = { 1, 2, 8, 80 };
  const std::size_t values[] = { 1, 2, 7, 79 };

  for (std::size_t cores : core_counts)
    {
      for (std::size_t value : values)
	{
	  tuned t = tune (cores, value, value);

	  /* the pool gives each core concurrency / cores slots, and one more to the first concurrency % cores cores */
	  for (std::size_t core = 0; core < cores; core++)
	    {
	      std::size_t share = t.concurrency / cores + (core < t.concurrency % cores ? 1 : 0);
	      REQUIRE (share >= 1);
	    }
	  REQUIRE (t.worker >= t.concurrency);
	}
    }
}

TEST_CASE ("values at or above the core count are kept", "[request_parameters]")
{
  tuned t = tune (8, 9, 20);

  REQUIRE (t.concurrency == 9);
  REQUIRE (t.worker == 20);

  t = tune (4, 4, 4);
  REQUIRE (t.concurrency == 4);
  REQUIRE (t.worker == 4);
}

TEST_CASE ("a request worker limit below the concurrency is raised to the concurrency", "[request_parameters]")
{
  tuned t = tune (8, 20, 10);

  REQUIRE (t.concurrency == 20);
  REQUIRE (t.worker == 20);
}

TEST_CASE ("values above the client count are capped at the client count", "[request_parameters]")
{
  tuned t = tune (8, 10000, 10000);

  REQUIRE (t.concurrency == max_client_count);
  REQUIRE (t.worker == max_client_count);

  t = tune (8, 200, 300, 100);
  REQUIRE (t.concurrency == 100);
  REQUIRE (t.worker == 100);
}
