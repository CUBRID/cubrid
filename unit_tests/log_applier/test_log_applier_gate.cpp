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
 * test_log_applier_gate.cpp - commit-order ring and frontier that decide when a dependent task may run
 */

#include "catch2/catch.hpp"

#include "test_log_applier_common.hpp"
#include "log_applier_gate.hpp"

#include "error_code.h"

TEST_CASE ("gate passes a task without dependency and holds others until the frontier is set",
	   "[log_applier_gate]")
{
  LOG_LSA nul = test_null_lsa ();
  LOG_LSA l10 = test_lsa (10);
  LOG_LSA frontier;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  REQUIRE_FALSE (la_gate_get_frontier (&frontier));
  REQUIRE (la_gate_is_satisfied (&nul));
  REQUIRE_FALSE (la_gate_is_satisfied (&l10));
}

TEST_CASE ("gate starts the frontier at the restart point and keeps it", "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l9 = test_lsa (9), l11 = test_lsa (11), l50 = test_lsa (50);
  LOG_LSA frontier;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &l10));
  REQUIRE (la_gate_is_satisfied (&l9));
  REQUIRE (la_gate_is_satisfied (&l10));
  REQUIRE_FALSE (la_gate_is_satisfied (&l11));

  /* called before every commit; only the first call sets it */
  la_gate_set_initial_frontier (&l50);
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &l10));
}

TEST_CASE ("gate advances the frontier only over a gap-free prefix of completed commits", "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l40 = test_lsa (40);
  LOG_LSA frontier, tail;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l40) == NO_ERROR);
  REQUIRE (la_gate_order_get_count () == 3);
  REQUIRE (la_gate_get_order_tail (&tail));
  REQUIRE (LSA_EQ (&tail, &l40));

  /* the later two finish first: the frontier must not skip the running one */
  la_gate_mark_completed (&l30);
  la_gate_mark_completed (&l40);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &l10));
  REQUIRE (la_gate_order_get_count () == 3);

  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &l40));
  REQUIRE (la_gate_order_get_count () == 0);
  REQUIRE_FALSE (la_gate_get_order_tail (&tail));
}

TEST_CASE ("gate without routing keeps the ring, the frontier and the completion count for one worker",
	   "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l40 = test_lsa (40);
  LOG_LSA frontier;
  UINT64 completions;

  REQUIRE (la_gate_init (8, false) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l40) == NO_ERROR);
  REQUIRE (la_gate_order_get_count () == 3);
  REQUIRE (la_gate_set_owner (&l20, 0, false) == NO_ERROR);

  /* a later result first: the frontier still waits for the earlier one */
  completions = la_gate_get_completion_version ();
  la_gate_mark_completed (&l30);
  REQUIRE (la_gate_get_completion_version () != completions);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &l10));

  la_gate_mark_completed (&l20);
  la_gate_mark_completed (&l40);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &l40));
  REQUIRE (la_gate_order_get_count () == 0);

  /* the next init with routing keeps the owners again */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_set_owner (&l20, 0, false) == NO_ERROR);
}

TEST_CASE ("gate does not pass a dependency that finished above the frontier", "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30);

  /* the master reduces all conflicting predecessors to their maximum LSA, so l30 also stands for l20 */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);

  la_gate_mark_completed (&l30);
  la_gate_advance_frontier ();
  REQUIRE_FALSE (la_gate_is_satisfied (&l30));

  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_is_satisfied (&l30));
}

TEST_CASE ("gate ignores completion of a commit not on the ring", "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l5 = test_lsa (5), l20 = test_lsa (20), l25 = test_lsa (25);
  LOG_LSA frontier;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);

  la_gate_mark_completed (&l5);	/* behind the frontier, already applied by an earlier run */
  la_gate_mark_completed (&l25);	/* never pushed */
  la_gate_advance_frontier ();
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &l10));
  REQUIRE (la_gate_order_get_count () == 1);
}

TEST_CASE ("gate passes the first commit after a master restart whose dependency_lsa is the restart floor",
	   "[log_applier_gate]")
{
  /* The master raises the dependency floor to the end of its recovered log when it restarts. That position
   * is no commit, so it never reaches the ring. p is the last commit applied before the restart, r the floor,
   * c1 the first commit after the restart, depending on r because nothing it wrote conflicts. Every commit at or
   * below r is applied, so c1 must be dispatched; if it is parked, the frontier can only pass r once c1 itself
   * is applied, and replication stops without an error. The coordinator lowers dependency_lsa before pushing c1,
   * as la_coordinator_submit_task does. */
  LOG_LSA p = test_lsa (100), r = test_lsa (105), c1 = test_lsa (106, 200);
  LOG_LSA dependency_lsa = r;
  LOG_LSA frontier;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&p);
  REQUIRE (la_gate_bound_dependency (&dependency_lsa));
  REQUIRE (LSA_EQ (&dependency_lsa, &p));
  REQUIRE (la_gate_order_push (&c1) == NO_ERROR);

  REQUIRE (la_gate_is_satisfied (&dependency_lsa));

  /* the frontier itself is left where it was */
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &p));
}

TEST_CASE ("gate lowers a restart-floor dependency_lsa to the latest commit on the ring and waits for it",
	   "[log_applier_gate]")
{
  /* the commits before the restart are still being applied when c1 is read: c1 must wait for them, and only
   * for them */
  LOG_LSA start = test_lsa (80), x = test_lsa (90), p = test_lsa (100), r = test_lsa (105);
  LOG_LSA c1 = test_lsa (106, 200);
  LOG_LSA dependency_lsa = r;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&start);
  REQUIRE (la_gate_order_push (&x) == NO_ERROR);
  REQUIRE (la_gate_order_push (&p) == NO_ERROR);

  REQUIRE (la_gate_bound_dependency (&dependency_lsa));
  REQUIRE (LSA_EQ (&dependency_lsa, &p));
  REQUIRE (la_gate_order_push (&c1) == NO_ERROR);
  REQUIRE_FALSE (la_gate_is_satisfied (&dependency_lsa));

  la_gate_mark_completed (&p);
  la_gate_advance_frontier ();
  REQUIRE_FALSE (la_gate_is_satisfied (&dependency_lsa));

  la_gate_mark_completed (&x);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_is_satisfied (&dependency_lsa));
}

TEST_CASE ("gate keeps a dependency_lsa that is a commit already read", "[log_applier_gate]")
{
  LOG_LSA start = test_lsa (80), x = test_lsa (90), p = test_lsa (100);
  LOG_LSA tail_dependency_lsa = p;
  LOG_LSA older_dependency_lsa = x;
  LOG_LSA frontier_dependency_lsa = start;
  LOG_LSA null_dependency_lsa = test_null_lsa ();

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&start);
  REQUIRE (la_gate_order_push (&x) == NO_ERROR);
  REQUIRE (la_gate_order_push (&p) == NO_ERROR);

  REQUIRE_FALSE (la_gate_bound_dependency (&tail_dependency_lsa));
  REQUIRE (LSA_EQ (&tail_dependency_lsa, &p));
  REQUIRE_FALSE (la_gate_bound_dependency (&older_dependency_lsa));
  REQUIRE (LSA_EQ (&older_dependency_lsa, &x));
  REQUIRE_FALSE (la_gate_bound_dependency (&frontier_dependency_lsa));
  REQUIRE (LSA_EQ (&frontier_dependency_lsa, &start));
  REQUIRE_FALSE (la_gate_bound_dependency (&null_dependency_lsa));
  REQUIRE (LSA_ISNULL (&null_dependency_lsa));
}

TEST_CASE ("gate leaves dependency_lsa as is before anything is read", "[log_applier_gate]")
{
  /* no frontier and an empty ring: there is no commit to lower dependency_lsa to */
  LOG_LSA r = test_lsa (105);
  LOG_LSA dependency_lsa = r;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  REQUIRE_FALSE (la_gate_bound_dependency (&dependency_lsa));
  REQUIRE (LSA_EQ (&dependency_lsa, &r));
}

TEST_CASE ("gate refuses a commit beyond the ring capacity", "[log_applier_gate]")
{
  LOG_LSA l1 = test_lsa (1), l2 = test_lsa (2), l3 = test_lsa (3);

  REQUIRE (la_gate_init (2, true) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l1) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l2) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l3) == ER_FAILED);
}

TEST_CASE ("gate init clears the frontier and the ring left by a previous run", "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l15 = test_lsa (15);
  LOG_LSA frontier;

  /* a previous run in the same process left a frontier past its restart point and an unfinished commit */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);

  /* the next run restarts from an older committed_lsa: it must start there, not at the old frontier */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  REQUIRE_FALSE (la_gate_get_frontier (&frontier));
  REQUIRE (la_gate_order_get_count () == 0);
  la_gate_set_initial_frontier (&l15);
  REQUIRE (la_gate_get_frontier (&frontier));
  REQUIRE (LSA_EQ (&frontier, &l15));
  REQUIRE_FALSE (la_gate_is_satisfied (&l20));
}

TEST_CASE ("gate routes a unit to any worker once every unit through its dependency is applied",
	   "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), nul = test_null_lsa ();
  int worker, wait_reason;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_route (&nul, &worker, &wait_reason) == LA_GATE_ROUTE_ANY);
  REQUIRE (la_gate_route (&l10, &worker, &wait_reason) == LA_GATE_ROUTE_ANY);

  /* a unit past the dependency is still running; it does not hold back a dependency below it */
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  la_gate_set_owner (&l20, 0, false);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  la_gate_set_owner (&l30, 1, false);
  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_route (&l20, &worker, &wait_reason) == LA_GATE_ROUTE_ANY);
  REQUIRE (worker == -1);
}

TEST_CASE ("gate routes a unit to the one worker that holds every unfinished unit through its dependency",
	   "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l40 = test_lsa (40);
  int worker, wait_reason;
  UINT64 dispatch_version;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l40) == NO_ERROR);

  dispatch_version = la_gate_get_dispatch_version ();
  la_gate_set_owner (&l20, 2, false);
  la_gate_set_owner (&l30, 2, false);
  REQUIRE (la_gate_get_dispatch_version () != dispatch_version);

  /* the unit at 40 is the one being routed; only the units through 30 count */
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason)
	   == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 2);

  /* finishing one of them out of order leaves the other still on the same worker */
  la_gate_mark_completed (&l30);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason)
	   == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 2);
}

TEST_CASE ("gate does not send a unit behind a heavy unit it does not depend on", "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l40 = test_lsa (40);
  int worker, wait_reason;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l40) == NO_ERROR);

  /* worker 1 holds the predecessor at 20 and, after it, a heavy unit at 30 the routed unit does not depend on */
  la_gate_set_owner (&l20, 1, false);
  la_gate_set_owner (&l30, 1, true);
  REQUIRE (la_gate_route (&l20, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 4);
  REQUIRE (la_gate_get_wait_owners () == (1ULL << 1));

  /* a small unit after the predecessor does not count: a chain keeps following its owner */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  la_gate_set_owner (&l20, 1, false);
  la_gate_set_owner (&l30, 1, false);
  REQUIRE (la_gate_route (&l20, &worker, &wait_reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 1);

  /* once the heavy unit is applied it no longer stands in the way */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  la_gate_set_owner (&l20, 1, false);
  la_gate_set_owner (&l30, 1, true);
  la_gate_mark_completed (&l30);
  REQUIRE (la_gate_route (&l20, &worker, &wait_reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 1);

  /* a predecessor given to the worker after the heavy unit is applied after it anyway: follow */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  la_gate_set_owner (&l30, 1, true);
  la_gate_set_owner (&l20, 1, false);
  REQUIRE (la_gate_route (&l20, &worker, &wait_reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 1);
}

TEST_CASE ("gate compares with the heavy unit given last and with the predecessor at or before the dependency",
	   "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l25 = test_lsa (25), l30 = test_lsa (30), l40 = test_lsa (40);
  int worker, wait_reason;

  /* worker 1 is given the heavy unit at 40, then the predecessor at 20, then the heavy unit at 30 (released late from
   * the pending list): the unit given last, at 30, is behind the predecessor, so following worker 1 waits for it */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l40) == NO_ERROR);
  la_gate_set_owner (&l40, 1, true);
  la_gate_set_owner (&l20, 1, false);
  la_gate_set_owner (&l30, 1, true);
  REQUIRE (la_gate_route (&l20, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 4);

  /* a dependency between two ring positions: the predecessor is the unit just before it, given after the heavy unit */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  la_gate_set_owner (&l30, 1, true);
  la_gate_set_owner (&l20, 1, false);
  REQUIRE (la_gate_route (&l25, &worker, &wait_reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 1);
}

TEST_CASE ("gate holds a unit whose unfinished predecessors are on several workers or not dispatched yet",
	   "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l40 = test_lsa (40);
  int worker, wait_reason;
  UINT64 completion_version;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l40) == NO_ERROR);
  la_gate_set_owner (&l20, 0, false);
  la_gate_set_owner (&l30, 1, false);

  REQUIRE (la_gate_route (&l30, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (worker == -1);
  REQUIRE (wait_reason == 2);

  /* the unit at 40 has no worker yet, so a unit depending on it has none to follow */
  REQUIRE (la_gate_route (&l40, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 3);

  /* once worker 0 finishes, only worker 1 is left for the dependency at 30 */
  completion_version = la_gate_get_completion_version ();
  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_get_completion_version () != completion_version);
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason)
	   == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 1);

  /* the unit at 40 is still undispatched even though the other predecessors are on one worker now */
  REQUIRE (la_gate_route (&l40, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 1);
}

TEST_CASE ("gate follows a unit to its new worker and forgets the old one", "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30);
  int worker = -1, reason = -1;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);

  /* not dispatched yet: a unit depending on it has no worker to follow */
  REQUIRE (la_gate_route (&l20, &worker, &reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (reason == 1);

  REQUIRE (la_gate_set_owner (&l20, 0, false) == NO_ERROR);
  REQUIRE (la_gate_route (&l20, &worker, &reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 0);

  /* given to worker 1 instead: worker 0's stale copy must not make the route look split */
  REQUIRE (la_gate_set_owner (&l20, 1, false) == NO_ERROR);
  REQUIRE (la_gate_route (&l20, &worker, &reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 1);

  /* l30 on worker 0: a dependency on l30 sees units on two workers */
  REQUIRE (la_gate_set_owner (&l30, 0, false) == NO_ERROR);
  REQUIRE (la_gate_route (&l30, &worker, &reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (reason == 2);

  /* l20 applied and passed: only worker 0 holds an unfinished unit through l30 */
  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_route (&l30, &worker, &reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 0);

  la_gate_mark_completed (&l30);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_route (&l30, &worker, &reason) == LA_GATE_ROUTE_ANY);
}

TEST_CASE ("gate routes again by the current owners after a unit completes out of order with no frontier move",
	   "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l40 = test_lsa (40);
  int worker, wait_reason;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l40) == NO_ERROR);
  la_gate_set_owner (&l20, 0, false);
  la_gate_set_owner (&l30, 1, false);

  /* asked twice with nothing changed in between: the same answer */
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 2);
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 2);

  /* 30 completes before 20: the frontier stays at 10, but only worker 0 still holds a unit through 30 */
  la_gate_mark_completed (&l30);
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 0);

  /* a new unit entering the ring is undispatched: a dependency on it waits */
  REQUIRE (la_gate_route (&l40, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 1);
  la_gate_set_owner (&l40, 0, false);
  REQUIRE (la_gate_route (&l40, &worker, &wait_reason) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 0);
}

TEST_CASE ("gate holds a record's master time until the frontier reaches the record", "[log_applier_gate]")
{
  /* a COMMIT completed without a task, or an HA server state record, is read while the workers still apply units
   * before it; its time shows only once they are applied (la_coordinator_show_applied_record_time) */
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l35 = test_lsa (35);

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_take_applied_record_time (false) == 0);

  /* a unit at 20 is still applied when the commit at 30, which has nothing to apply, is read and completed */
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  la_gate_mark_completed (&l30);
  la_gate_advance_frontier ();
  la_gate_defer_record_time (&l30, 300);
  REQUIRE (la_gate_take_applied_record_time (false) == 0);

  /* an HA server state record after it */
  la_gate_defer_record_time (&l35, 350);
  REQUIRE (la_gate_take_applied_record_time (false) == 0);

  /* the unit at 20 is applied: the frontier passes the commit at 30, not the record at 35 */
  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_take_applied_record_time (false) == 300);
  REQUIRE (la_gate_take_applied_record_time (false) == 0);

  /* nothing is left to apply: the record at 35 is applied too */
  REQUIRE (la_gate_take_applied_record_time (true) == 350);
  REQUIRE (la_gate_take_applied_record_time (true) == 0);
}

TEST_CASE ("gate holds a bounded number of record times and never shows one early", "[log_applier_gate]")
{
  LOG_LSA l1 = test_lsa (1);
  LOG_LSA last = test_lsa (1000);
  LOG_LSA frontier_lsa;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l1);

  for (int i = 0; i < LA_GATE_DEFERRED_TIMES; i++)
    {
      LOG_LSA lsa = test_lsa (100 + i);
      la_gate_defer_record_time (&lsa, 1000 + i);
    }
  /* full: the latest takes the place of the last one, whose time now waits for the later position */
  la_gate_defer_record_time (&last, 5000);

  /* the frontier at the last position held before the overflow: everything before it shows, its own time not */
  frontier_lsa = test_lsa (100 + LA_GATE_DEFERRED_TIMES - 1);
  REQUIRE (la_gate_order_push (&frontier_lsa) == NO_ERROR);
  la_gate_mark_completed (&frontier_lsa);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_take_applied_record_time (false) == 1000 + LA_GATE_DEFERRED_TIMES - 2);

  REQUIRE (la_gate_order_push (&last) == NO_ERROR);
  la_gate_mark_completed (&last);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_take_applied_record_time (false) == 5000);

  /* a new run starts with none held */
  la_gate_defer_record_time (&last, 6000);
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  REQUIRE (la_gate_take_applied_record_time (true) == 0);
}

TEST_CASE ("gate lets a unit that depends on one unit pass over the units between its gap and that unit (CBRD-28762)",
	   "[log_applier_gate]")
{
  /* log order A1(20) B1(30) C1(40) A2(50) B2(60): B2 depends on B1 alone, A1 and C1 are unrelated */
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30), l40 = test_lsa (40);
  LOG_LSA nul = test_null_lsa ();
  int worker, wait_reason;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l40) == NO_ERROR);
  la_gate_set_owner (&l20, 0, false);
  la_gate_set_owner (&l30, 1, false);
  la_gate_set_owner (&l40, 2, false);

  /* the whole range: three workers hold predecessors */
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason) == LA_GATE_ROUTE_WAIT);
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason, &l30) == LA_GATE_ROUTE_WAIT);
  /* B1 alone: follow its worker */
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason, &nul) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 1);
  REQUIRE_FALSE (la_gate_is_satisfied (&l30, &nul));
  /* B1 and everything up to A1: A1 on another worker, wait for both */
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason, &l20) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 2);
  REQUIRE (la_gate_get_wait_owners () == ((1ULL << 0) | (1ULL << 1)));

  /* B1 applied, A1 not: B1 alone passes anywhere, B1 + A1 follows A1 */
  la_gate_mark_completed (&l30);
  la_gate_advance_frontier ();
  REQUIRE (la_gate_is_satisfied (&l30, &nul));
  REQUIRE_FALSE (la_gate_is_satisfied (&l30));
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason, &nul) == LA_GATE_ROUTE_ANY);
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason, &l20) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 0);
}

TEST_CASE ("gate needs the whole range when the one unit was completed without a task (CBRD-28762)",
	   "[log_applier_gate]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l30 = test_lsa (30);
  LOG_LSA nul = test_null_lsa ();
  int worker, wait_reason;

  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  la_gate_set_owner (&l20, 0, false);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  la_gate_mark_without_task (&l30);
  la_gate_advance_frontier ();

  REQUIRE_FALSE (la_gate_is_satisfied (&l30, &nul));
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason, &nul) == LA_GATE_ROUTE_WORKER);
  REQUIRE (worker == 0);

  /* an undispatched unit at the dependency: wait for its dispatch */
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  REQUIRE (la_gate_order_push (&l30) == NO_ERROR);
  la_gate_set_owner (&l20, 0, false);
  REQUIRE (la_gate_route (&l30, &worker, &wait_reason, &nul) == LA_GATE_ROUTE_WAIT);
  REQUIRE (wait_reason == 1);
}
