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

#include "catch2/catch.hpp"

#include "log_impl.h"
#include "vacuum.h"

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

TEST_CASE ("logpb_backup_resolve_vacuum_first_arv handles archive boundaries",
	   "[log_recovery][backup][vacuum_keep]")
{
  SECTION ("vacuum requires an older archive than syscrashes")
  {
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (3, 0) == 0);
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (5, 2) == 2);
  }

  SECTION ("vacuum archive equals syscrashes")
  {
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (3, 3) == 3);
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (0, 0) == 0);
  }

  SECTION ("vacuum requires a newer archive than syscrashes")
  {
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (1, 4) == 1);
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (0, 2) == 0);
  }

  SECTION ("no syscrashes archive bound yet")
  {
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (-1, 0) == 0);
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (-1, 4) == 4);
  }

  SECTION ("negative vacuum archive preserves existing bound")
  {
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (3, -1) == 3);
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (0, -1) == 0);
    REQUIRE (logpb_backup_resolve_vacuum_first_arv (-1, -1) == -1);
  }
}

TEST_CASE ("vacuum keep_from_log_pageid release/acquire orders after prior WAL queue",
	   "[log_recovery][backup][vacuum_keep]")
{
  constexpr LOG_PAGEID kIterations = 50000;

  bridge_vacuum_set_keep_from_log_pageid (0);

  std::mutex queue_mutex;
  std::vector<LOG_PAGEID> prior_queue;
  LOG_PAGEID drained_max = 0;
  std::atomic<bool> writer_done{ false };
  std::atomic<int> order_violations{ 0 };

  std::thread writer ([&]()
  {
    for (LOG_PAGEID id = 1; id <= kIterations; ++id)
      {
	{
	  std::lock_guard<std::mutex> lock (queue_mutex);
	  prior_queue.push_back (id);
	}
	bridge_vacuum_set_keep_from_log_pageid (id);
      }
    writer_done.store (true, std::memory_order_release);
  });

  std::thread reader ([&]()
  {
    while (true)
      {
	bool done = writer_done.load (std::memory_order_acquire);
	LOG_PAGEID observed = bridge_vacuum_get_keep_from_log_pageid ();

	{
	  std::lock_guard<std::mutex> lock (queue_mutex);
	  for (LOG_PAGEID id : prior_queue)
	    {
	      if (id > drained_max)
		{
		  drained_max = id;
		}
	    }
	  prior_queue.clear ();
	}

	if (drained_max < observed)
	  {
	    order_violations.fetch_add (1, std::memory_order_relaxed);
	  }

	if (done && observed == kIterations)
	  {
	    break;
	  }
      }
  });

  writer.join ();
  reader.join ();

  bridge_vacuum_set_keep_from_log_pageid (NULL_PAGEID);

  REQUIRE (order_violations.load () == 0);
  REQUIRE (drained_max == kIterations);
}
