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
 * test_main.cpp - entry point for log_prior_inflight testing
 *
 * A module of its own for historical reasons: unit_tests/lockfree/ did not compile when it was added. The ring
 * test keeps the test_lockfree namespace so that folding it into lockfree/ is a move and nothing else.
 */

#include "test_inflight_ring.hpp"

int
main (void)
{
  /* a count of failures could wrap to 0 as an exit status */
  return test_lockfree::test_inflight_ring_functional () == 0 ? 0 : 1;
}
