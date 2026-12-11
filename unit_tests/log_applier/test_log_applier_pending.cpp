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
 * test_log_applier_pending.cpp - pending list of tasks parked until the gate passes their dependency
 */

#include "catch2/catch.hpp"

#include "test_log_applier_common.hpp"
#include "log_applier_gate.hpp"
#include "log_applier_pending.hpp"

#include "error_code.h"

#include <vector>

/* set by every la_pending_release_routable pass of these tests */
static bool test_behind;

static void
test_collect_tranid (const LA_TASK *task, void *arg)
{
  ((std::vector<int> *) arg)->push_back (task->tranid);
}

/* routes a parked task once the gate passes its dependency, to the worker named by its transaction id */
static bool
test_route_satisfied (const LA_TASK *task, int *worker)
{
  if (!la_gate_is_satisfied (&task->dependency_lsa))
    {
      return false;
    }

  *worker = task->tranid % 4;
  return true;
}

/* test_pop releases one task: the pass stops once test_release_one has taken it */
static bool test_Popped;
static LA_TASK test_Popped_task;
static int test_Popped_worker;

static bool
test_can_route_until_popped (void)
{
  return !test_Popped;
}

static int
test_release_one (LA_TASK *task, int worker)
{
  test_Popped = true;
  test_Popped_task = *task;
  test_Popped_worker = worker;
  return NO_ERROR;
}

/* takes the oldest parked task that may run now */
static bool
test_pop (LA_TASK *task)
{
  bool behind_parked;

  test_Popped = false;
  REQUIRE (la_pending_release_routable (test_route_satisfied, test_can_route_until_popped, test_release_one,
					&behind_parked) == NO_ERROR);
  if (!test_Popped)
    {
      return false;
    }

  *task = test_Popped_task;
  REQUIRE (test_Popped_worker == task->tranid % 4);
  return true;
}

static void
test_reset (const LOG_LSA *restart_lsa)
{
  la_pending_clear ();
  la_pending_reset ();
  REQUIRE (la_gate_init (8, true) == NO_ERROR);
  la_gate_set_initial_frontier (restart_lsa);
}

static bool
test_route_never (const LA_TASK *task, int *worker)
{
  (void) task;
  (void) worker;
  return false;
}

static void
test_collect_ready_ns (const LA_TASK *task, void *arg)
{
  ((std::vector<UINT64> *) arg)->push_back (task->ready_ns);
}

static bool
test_can_route_always (void)
{
  return true;
}

static int
test_release_none (LA_TASK *task, int worker)
{
  (void) task;
  (void) worker;
  FAIL ("no task is routed");
  return NO_ERROR;
}

TEST_CASE ("pending list records dependency readiness on the tasks a pass visits, before queue room",
	   "[log_applier_pending]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20);
  LA_TASK task = test_task (1, test_lsa (30), l20);
  std::vector<UINT64> ready;
  LA_TASK out;

  test_reset (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  task.pending_begin_ns = 100;
  REQUIRE (la_pending_push (&task) == NO_ERROR);

  /* dependency not satisfied: a pass visits the task but records nothing */
  REQUIRE (la_pending_release_routable (test_route_never, test_can_route_always, test_release_none, &test_behind)
	   == NO_ERROR);
  la_pending_foreach (test_collect_ready_ns, &ready);
  REQUIRE (ready == std::vector<UINT64> ({0}));

  /* satisfied, but no worker can take it: the pass records readiness and leaves it parked */
  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (la_pending_release_routable (test_route_never, test_can_route_always, test_release_none, &test_behind)
	   == NO_ERROR);
  ready.clear ();
  la_pending_foreach (test_collect_ready_ns, &ready);
  REQUIRE (ready.size () == 1);
  REQUIRE (ready[0] != 0);

  REQUIRE (test_pop (&out));
  REQUIRE (out.ready_ns == ready[0]);
}

TEST_CASE ("pending list keeps the lowest hold_lsa of its parked tasks", "[log_applier_pending]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), nul = test_null_lsa (), lowest;
  LA_TASK a = test_task (4, test_lsa (60), nul);
  LA_TASK b = test_task (1, test_lsa (61), l20);
  LA_TASK c = test_task (2, test_lsa (62), nul);
  LA_TASK d = test_task (3, test_lsa (63), nul);
  LA_TASK out;

  test_reset (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);
  a.hold_lsa = test_lsa (50);
  b.hold_lsa = test_lsa (30);
  c.hold_lsa = test_lsa (40);
  d.hold_lsa = nul;

  la_pending_get_lowest_hold_lsa (&lowest);
  REQUIRE (LSA_ISNULL (&lowest));

  REQUIRE (la_pending_push (&a) == NO_ERROR);
  REQUIRE (la_pending_push (&b) == NO_ERROR);
  REQUIRE (la_pending_push (&c) == NO_ERROR);
  REQUIRE (la_pending_push (&d) == NO_ERROR);
  la_pending_get_lowest_hold_lsa (&lowest);
  REQUIRE (LSA_EQ (&lowest, &b.hold_lsa));

  /* a, c and d run (b waits for 20); b still holds 30 */
  REQUIRE (test_pop (&out));
  REQUIRE (out.tranid == 4);
  la_pending_get_lowest_hold_lsa (&lowest);
  REQUIRE (LSA_EQ (&lowest, &b.hold_lsa));

  /* b runs: the lowest becomes c's 40 */
  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (test_pop (&out));
  REQUIRE (out.tranid == 1);
  la_pending_get_lowest_hold_lsa (&lowest);
  REQUIRE (LSA_EQ (&lowest, &c.hold_lsa));

  REQUIRE (test_pop (&out));
  REQUIRE (test_pop (&out));
  REQUIRE (la_pending_is_empty ());
  la_pending_get_lowest_hold_lsa (&lowest);
  REQUIRE (LSA_ISNULL (&lowest));

  /* clear drops the hold of tasks still parked */
  REQUIRE (la_pending_push (&c) == NO_ERROR);
  la_pending_clear ();
  la_pending_reset ();
  la_pending_get_lowest_hold_lsa (&lowest);
  REQUIRE (LSA_ISNULL (&lowest));
}

TEST_CASE ("pending list releases ready tasks in parking order without waiting for an earlier blocked one",
	   "[log_applier_pending]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l5 = test_lsa (5), nul = test_null_lsa ();
  LA_TASK out;

  test_reset (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);	/* the predecessor of task 1, still running */

  LA_TASK a = test_task (1, test_lsa (30), l20);
  LA_TASK b = test_task (2, test_lsa (31), l5);
  LA_TASK c = test_task (3, test_lsa (32), nul);
  REQUIRE (la_pending_push (&a) == NO_ERROR);
  REQUIRE (la_pending_push (&b) == NO_ERROR);
  REQUIRE (la_pending_push (&c) == NO_ERROR);

  REQUIRE (test_pop (&out));
  REQUIRE (out.tranid == 2);
  REQUIRE (test_pop (&out));
  REQUIRE (out.tranid == 3);
  REQUIRE_FALSE (test_pop (&out));
  REQUIRE_FALSE (la_pending_is_empty ());

  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  REQUIRE (test_pop (&out));
  REQUIRE (out.tranid == 1);
  REQUIRE (LSA_EQ (&out.dependency_lsa, &l20));
  REQUIRE (la_pending_is_empty ());
}

TEST_CASE ("pending list visits parked tasks oldest first", "[log_applier_pending]")
{
  LOG_LSA l10 = test_lsa (10);
  std::vector<int> seen;

  test_reset (&l10);
  for (int t = 1; t <= 4; t++)
    {
      LA_TASK task = test_task (t, test_lsa (100 + t), test_lsa (90));
      REQUIRE (la_pending_push (&task) == NO_ERROR);
    }

  la_pending_foreach (test_collect_tranid, &seen);
  REQUIRE (seen == std::vector<int> ({1, 2, 3, 4}));
  la_pending_clear ();
}

TEST_CASE ("pending list clear drops every parked task and the list is usable again", "[log_applier_pending]")
{
  LOG_LSA l10 = test_lsa (10), nul = test_null_lsa ();
  LA_TASK out;
  std::vector<int> seen;

  /* an in-process restart drops the tasks a previous run parked: their apply slots are gone */
  test_reset (&l10);
  for (int t = 1; t <= 3; t++)
    {
      LA_TASK task = test_task (t, test_lsa (100 + t), test_lsa (90));
      REQUIRE (la_pending_push (&task) == NO_ERROR);
    }
  la_pending_clear ();
  REQUIRE (la_pending_is_empty ());
  REQUIRE_FALSE (test_pop (&out));
  la_pending_foreach (test_collect_tranid, &seen);
  REQUIRE (seen.empty ());

  LA_TASK again = test_task (9, test_lsa (200), nul);
  REQUIRE (la_pending_push (&again) == NO_ERROR);
  REQUIRE (test_pop (&out));
  REQUIRE (out.tranid == 9);
  REQUIRE (la_pending_is_empty ());
}

static std::vector<int> test_released;
static int test_release_room = 100;

static bool
test_can_route (void)
{
  return test_release_room > 0;
}

static int
test_release (LA_TASK *task, int worker)
{
  REQUIRE (worker == task->tranid % 4);
  test_released.push_back (task->tranid);
  test_release_room--;
  return NO_ERROR;
}

TEST_CASE ("pending list releases every routable task in one pass, in parking order", "[log_applier_pending]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20), l5 = test_lsa (5), nul = test_null_lsa ();

  test_reset (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);	/* the predecessor of tasks 1 and 3, still running */

  LA_TASK a = test_task (1, test_lsa (30), l20);
  LA_TASK b = test_task (2, test_lsa (31), l5);
  LA_TASK c = test_task (3, test_lsa (32), l20);
  LA_TASK d = test_task (4, test_lsa (33), nul);
  REQUIRE (la_pending_push (&a) == NO_ERROR);
  REQUIRE (la_pending_push (&b) == NO_ERROR);
  REQUIRE (la_pending_push (&c) == NO_ERROR);
  REQUIRE (la_pending_push (&d) == NO_ERROR);

  test_released.clear ();
  test_release_room = 100;
  REQUIRE (la_pending_release_routable (test_route_satisfied, test_can_route, test_release, &test_behind) == NO_ERROR);
  REQUIRE (test_released == std::vector<int> ({2, 4}));
  REQUIRE (la_pending_get_count () == 2);

  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  test_released.clear ();
  REQUIRE (la_pending_release_routable (test_route_satisfied, test_can_route, test_release, &test_behind) == NO_ERROR);
  REQUIRE (test_released == std::vector<int> ({1, 3}));
  REQUIRE (la_pending_is_empty ());
}

TEST_CASE ("pending list pass stops when no worker queue has room", "[log_applier_pending]")
{
  LOG_LSA l10 = test_lsa (10), nul = test_null_lsa ();

  test_reset (&l10);
  for (int i = 1; i <= 4; i++)
    {
      LA_TASK t = test_task (i, test_lsa (20 + i), nul);
      REQUIRE (la_pending_push (&t) == NO_ERROR);
    }

  test_released.clear ();
  test_release_room = 2;
  REQUIRE (la_pending_release_routable (test_route_satisfied, test_can_route, test_release, &test_behind) == NO_ERROR);
  REQUIRE (test_released == std::vector<int> ({1, 2}));
  REQUIRE (la_pending_get_count () == 2);

  test_release_room = 100;
  test_released.clear ();
  REQUIRE (la_pending_release_routable (test_route_satisfied, test_can_route, test_release, &test_behind) == NO_ERROR);
  REQUIRE (test_released == std::vector<int> ({3, 4}));
  REQUIRE (la_pending_is_empty ());
}

static std::vector<int> test_routed;

/* records every task route was asked about; routes nothing */
static bool
test_route_record_never (const LA_TASK *task, int *worker)
{
  test_routed.push_back (task->tranid);
  return false;
}

TEST_CASE ("pending list passes over a task that depends on an earlier task the pass leaves parked",
	   "[log_applier_pending]")
{
  LOG_LSA l10 = test_lsa (10), l20 = test_lsa (20);

  test_reset (&l10);
  REQUIRE (la_gate_order_push (&l20) == NO_ERROR);	/* the predecessor of tasks 1 and 3, still running */

  /* 1 stays parked; 2 depends on 1's position, 3 on a unit before it, 4 past it */
  LA_TASK a = test_task (1, test_lsa (30), l20);
  LA_TASK b = test_task (2, test_lsa (31), test_lsa (30));
  LA_TASK c = test_task (3, test_lsa (32), l20);
  LA_TASK d = test_task (4, test_lsa (33), test_lsa (31));
  REQUIRE (la_pending_push (&a) == NO_ERROR);
  REQUIRE (la_pending_push (&b) == NO_ERROR);
  REQUIRE (la_pending_push (&c) == NO_ERROR);
  REQUIRE (la_pending_push (&d) == NO_ERROR);

  test_routed.clear ();
  test_release_room = 100;
  REQUIRE (la_pending_release_routable (test_route_record_never, test_can_route, test_release, &test_behind)
	   == NO_ERROR);
  REQUIRE (test_routed == std::vector<int> ({1, 3}));
  REQUIRE (test_behind);
  REQUIRE (la_pending_get_count () == 4);

  /* once 1 is released, the tasks behind it are routed again in the same pass */
  la_gate_mark_completed (&l20);
  la_gate_advance_frontier ();
  test_released.clear ();
  REQUIRE (la_pending_release_routable (test_route_satisfied, test_can_route, test_release, &test_behind)
	   == NO_ERROR);
  REQUIRE (test_released == std::vector<int> ({1, 3}));
  REQUIRE (la_pending_get_count () == 2);
}
