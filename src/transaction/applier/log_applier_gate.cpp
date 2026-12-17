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
 * log_applier_gate.cpp - implementation of dependency and completion-frontier tracking
 *
 * The gate compares an apply unit's dependency_lsa with the gap-free frontier for parallel dispatch.
 * Dependencies cover key conflicts and conservative ordering boundaries such as commit-order fallback.
 * The ring records COMMIT and independent SYSOP_END positions in log order; later completions cannot
 * move the frontier past an unfinished earlier unit. Tasks waiting for their dependency stay pending.
 * Only the coordinator touches the gate, so it has no lock.
 */

#include "config.h"

#include "log_applier_gate.hpp"
#include "log_applier_debug.hpp"	/* LA_DEBUG_LOG */
#include "error_manager.h"
#include "heartbeat.h"		/* HB_MAX_APPLY_WORKER_COUNT */
#include "memory_alloc.h"	/* free_and_init */
#include "system_parameter.h"	/* PRM_ID_ER_LOG_DEBUG, read by LA_DEBUG_LOG */
#include "porting.h"

#include <assert.h>
#include <stdlib.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <new>
#include <vector>

#include "log_applier_run.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* Commit-order ring entry: one COMMIT or independent SYSOP_END, possibly completed out of order. */
typedef struct la_gate_order LA_GATE_ORDER;
struct la_gate_order
{
  LOG_LSA commit_lsa;
  bool completed;
  int owner;			/* the worker the unit was dispatched to; LA_GATE_UNDISPATCHED until dispatched */
  UINT64 dispatch_no;		/* order in which the units were given to their workers (la_gate_set_owner); a worker
				 * applies its queue in this order */
  bool without_task;		/* completed by the coordinator when read (la_gate_mark_without_task), not after its
				 * predecessors: its completion says nothing about them (CBRD-28762) */
};

/* Master times of log records read ahead of the apply (la_gate_defer_record_time), oldest first. */
typedef struct la_gate_deferred_time LA_GATE_DEFERRED_TIME;
struct la_gate_deferred_time
{
  LOG_LSA lsa;			/* the record: its time shows once everything up to here is applied */
  time_t record_time;
};

#if !defined (SERVER_MODE)
static LA_GATE_DEFERRED_TIME la_Gate_deferred_times[LA_GATE_DEFERRED_TIMES];
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Gate_deferred_head = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Gate_deferred_count = 0;
#endif /* !SERVER_MODE */

/* Gap-free completion frontier: the last COMMIT or independent SYSOP_END through which every apply unit
 * is applied. A later unit finishing first does not advance this boundary. */
#if !defined (SERVER_MODE)
static LOG_LSA la_Gate_frontier = LSA_INITIALIZER;	/* NULL until the completion baseline is set */
#endif /* !SERVER_MODE */

/* Commit-order ring: apply units the frontier has not passed, oldest first. COMMIT and independent
 * SYSOP_END positions are pushed in log order. The coordinator stops reading while the ring is full. */
#if !defined (SERVER_MODE)
static LA_GATE_ORDER *la_Gate_order_ring = NULL;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Gate_order_capacity = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Gate_order_head = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Gate_order_count = 0;
#endif /* !SERVER_MODE */

/* owner of a unit on the commit-order ring that is not dispatched to any worker yet */
#define LA_GATE_UNDISPATCHED (-1)

/* Positions of the apply units on the ring that are not applied yet: la_Gate_undispatched for the units not
 * dispatched yet, and la_Gate_unfinished[w] for those dispatched to worker w. Each is a min-heap of positions, so
 * its top is the earliest unit its owner has not committed, which tells la_gate_route whether that owner holds an
 * unfinished unit at or below a dependency without walking the ring. A position is not removed when its unit
 * completes or changes owner: la_gate_earliest_unfinished drops it when it reaches the top and the ring says it
 * no longer belongs there. A heap in a vector allocates nothing per unit, where a set allocated and freed a node
 * for every unit. */
typedef std::vector<std::int64_t> LA_GATE_POSITIONS;
#if !defined (SERVER_MODE)
static LA_GATE_POSITIONS la_Gate_undispatched;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static std::vector<LA_GATE_POSITIONS> la_Gate_unfinished;
#endif /* !SERVER_MODE */
/* false with one worker: every unit goes to it in commit order, so nothing asks la_gate_route where a unit may run
 * and the position sets above are not kept (la_gate_init) */
#if !defined (SERVER_MODE)
static bool la_Gate_routing = true;
#endif /* !SERVER_MODE */

/* Counters the coordinator compares to tell whether a parked task may have become releasable. The completion
 * counter moves when a unit completes or the frontier advances, which is when a task waiting for earlier units
 * may pass; the dispatch counter moves when a unit gets a worker, which is when a task waiting for an earlier
 * unit that had no worker yet may follow it. Only equality matters, not the values. */
#if !defined (SERVER_MODE)
static UINT64 la_Gate_completion_version = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static UINT64 la_Gate_dispatch_version = 0;
#endif /* !SERVER_MODE */

/* The earliest unfinished position of every owner, as la_gate_route last read it from the heaps above, so that
 * routing the parked tasks one after another reads the heaps once rather than once per task. The values hold
 * while la_Gate_state_version stays the same: it moves whenever a unit enters the ring, gets a worker, completes,
 * or the frontier passes units, and a change that can move an owner's earliest position must move it too, or a
 * route would decide on a stale value. LA_GATE_NO_POSITION stands for an owner with no unfinished unit. */
#define LA_GATE_NO_POSITION INT64_MAX
#if !defined (SERVER_MODE)
static UINT64 la_Gate_state_version = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static UINT64 la_Gate_earliest_version = UINT64_MAX;	/* state version the values below were read at */
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static std::int64_t la_Gate_earliest_undispatched = LA_GATE_NO_POSITION;
#endif /* !SERVER_MODE */

/* bit w set when worker w held an unfinished predecessor of the unit the last la_gate_route call told to wait */
#if !defined (SERVER_MODE)
static UINT64 la_Gate_wait_owners = 0;
#endif /* !SERVER_MODE */

/* Per worker, the position of the heavy unit (LA_TASK.is_heavy) it was given last, or -1, and the dispatch count
 * so far. A worker applies its queue in the order it was given, so a unit routed to it after a heavy unit waits for
 * that unit even when it does not depend on it (la_gate_route). The heavy unit given last is the one to look at:
 * while it is unfinished it is still queued or being applied, and once it is finished so is every heavy unit given
 * to that worker before it. A fixed array, as a worker index is below the most workers the applier starts. */
#define LA_GATE_MAX_WORKERS HB_MAX_APPLY_WORKER_COUNT
static_assert (LA_GATE_MAX_WORKERS <= 64, "la_Gate_wait_owners keeps one bit per worker");
#if !defined (SERVER_MODE)
static std::int64_t la_Gate_heavy_of_worker[LA_GATE_MAX_WORKERS];
#endif /* !SERVER_MODE */

/* the earliest unfinished position of the first la_Gate_earliest_count workers (see la_Gate_state_version above);
 * a fixed array, so that reading them allocates nothing and cannot fail */
#if !defined (SERVER_MODE)
static std::int64_t la_Gate_earliest_of_worker[LA_GATE_MAX_WORKERS];
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Gate_earliest_count = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static UINT64 la_Gate_dispatch_no = 0;
#endif /* !SERVER_MODE */

#if defined (SERVER_MODE)
/* the module's part of the run of the applier the calling thread works for (log_applier_run.hpp) */
// *INDENT-OFF*
struct la_gate_run_part
{
  LA_GATE_DEFERRED_TIME la_Gate_deferred_times[LA_GATE_DEFERRED_TIMES] {};
  int la_Gate_deferred_head = 0;
  int la_Gate_deferred_count = 0;
  LOG_LSA la_Gate_frontier = LSA_INITIALIZER;	/* NULL until the completion baseline is set */
  LA_GATE_ORDER *la_Gate_order_ring = NULL;
  int la_Gate_order_capacity = 0;
  int la_Gate_order_head = 0;
  int la_Gate_order_count = 0;
  LA_GATE_POSITIONS la_Gate_undispatched {};
  std::vector<LA_GATE_POSITIONS> la_Gate_unfinished {};
  bool la_Gate_routing = true;
  UINT64 la_Gate_completion_version = 0;
  UINT64 la_Gate_dispatch_version = 0;
  UINT64 la_Gate_state_version = 0;
  UINT64 la_Gate_earliest_version = UINT64_MAX;	/* state version the values below were read at */
  std::int64_t la_Gate_earliest_undispatched = LA_GATE_NO_POSITION;
  UINT64 la_Gate_wait_owners = 0;
  std::int64_t la_Gate_heavy_of_worker[LA_GATE_MAX_WORKERS] {};
  std::int64_t la_Gate_earliest_of_worker[LA_GATE_MAX_WORKERS] {};
  int la_Gate_earliest_count = 0;
  UINT64 la_Gate_dispatch_no = 0;
};
// *INDENT-ON*
static la_run_module_part<la_gate_run_part> la_gate_run_part_registrar (LA_RUN_GATE);
#define LA_THIS_PART LA_RUN_PART (la_gate_run_part, LA_RUN_GATE)
#define la_Gate_deferred_times (LA_THIS_PART.la_Gate_deferred_times)
#define la_Gate_deferred_head (LA_THIS_PART.la_Gate_deferred_head)
#define la_Gate_deferred_count (LA_THIS_PART.la_Gate_deferred_count)
#define la_Gate_frontier (LA_THIS_PART.la_Gate_frontier)
#define la_Gate_order_ring (LA_THIS_PART.la_Gate_order_ring)
#define la_Gate_order_capacity (LA_THIS_PART.la_Gate_order_capacity)
#define la_Gate_order_head (LA_THIS_PART.la_Gate_order_head)
#define la_Gate_order_count (LA_THIS_PART.la_Gate_order_count)
#define la_Gate_undispatched (LA_THIS_PART.la_Gate_undispatched)
#define la_Gate_unfinished (LA_THIS_PART.la_Gate_unfinished)
#define la_Gate_routing (LA_THIS_PART.la_Gate_routing)
#define la_Gate_completion_version (LA_THIS_PART.la_Gate_completion_version)
#define la_Gate_dispatch_version (LA_THIS_PART.la_Gate_dispatch_version)
#define la_Gate_state_version (LA_THIS_PART.la_Gate_state_version)
#define la_Gate_earliest_version (LA_THIS_PART.la_Gate_earliest_version)
#define la_Gate_earliest_undispatched (LA_THIS_PART.la_Gate_earliest_undispatched)
#define la_Gate_wait_owners (LA_THIS_PART.la_Gate_wait_owners)
#define la_Gate_heavy_of_worker (LA_THIS_PART.la_Gate_heavy_of_worker)
#define la_Gate_earliest_of_worker (LA_THIS_PART.la_Gate_earliest_of_worker)
#define la_Gate_earliest_count (LA_THIS_PART.la_Gate_earliest_count)
#define la_Gate_dispatch_no (LA_THIS_PART.la_Gate_dispatch_no)
#endif /* SERVER_MODE */

static LA_GATE_ORDER *la_gate_order_at (int pos);
static LA_GATE_ORDER *la_gate_order_find (const LOG_LSA *commit_lsa);

static LA_GATE_POSITIONS &
la_gate_unfinished_of (int owner)
{
  assert (owner == LA_GATE_UNDISPATCHED || owner >= 0);

  if (owner == LA_GATE_UNDISPATCHED)
    {
      return la_Gate_undispatched;
    }

  if (la_Gate_unfinished.size () <= (size_t) owner)
    {
      la_Gate_unfinished.resize ((size_t) owner + 1);
    }

  return la_Gate_unfinished[owner];
}

/* add a unit's position to its owner's heap; throws std::bad_alloc when the heap cannot grow */
static void
la_gate_add_unfinished (int owner, std::int64_t pos)
{
  LA_GATE_POSITIONS &heap = la_gate_unfinished_of (owner);

  heap.push_back (pos);
  std::push_heap (heap.begin (), heap.end (), std::greater<std::int64_t> ());
}

/* drop from the top of a heap the positions the frontier has passed; their units are applied */
static void
la_gate_drop_passed (LA_GATE_POSITIONS &heap, std::int64_t frontier_pos)
{
  while (!heap.empty () && heap.front () <= frontier_pos)
    {
      std::pop_heap (heap.begin (), heap.end (), std::greater<std::int64_t> ());
      heap.pop_back ();
    }
}

/*
 * la_gate_earliest_unfinished() - the earliest position the owner has not committed
 *   return: false when the owner holds no unfinished unit
 *   owner(in): a worker, or LA_GATE_UNDISPATCHED
 *   pos(out): the position
 *
 * Note: drops from the top the positions whose unit completed, went to another owner, or left the ring behind the
 *       frontier. A position can be in a heap twice (a unit given back to an owner it had before); both copies
 *       stand for the same unit, so the earliest stays right.
 */
static bool
la_gate_earliest_unfinished (int owner, std::int64_t *pos)
{
  LA_GATE_POSITIONS &heap = la_gate_unfinished_of (owner);

  while (!heap.empty ())
    {
      LOG_LSA lsa;
      LA_GATE_ORDER *entry;

      la_gate_int_to_lsa (heap.front (), &lsa);
      entry = la_gate_order_find (&lsa);
      if (entry != NULL && !entry->completed && entry->owner == owner)
	{
	  *pos = heap.front ();
	  return true;
	}

      std::pop_heap (heap.begin (), heap.end (), std::greater<std::int64_t> ());
      heap.pop_back ();
    }

  return false;
}

/*
 * la_gate_read_earliest() - read the earliest unfinished position of every owner unless nothing changed since
 *   the last read (la_Gate_state_version)
 *
 * Note: the values go to a fixed array, so the read allocates nothing and cannot fail. A route left waiting on
 *       values it could not read would have nothing to wake its parked task once no unit is in flight.
 */
static void
la_gate_read_earliest (void)
{
  std::int64_t earliest;

  if (la_Gate_earliest_version == la_Gate_state_version)
    {
      return;
    }

  la_Gate_earliest_undispatched =
	  la_gate_earliest_unfinished (LA_GATE_UNDISPATCHED, &earliest) ? earliest : LA_GATE_NO_POSITION;

  /* a worker index stays below the most workers the applier starts (la_gate_unfinished_of) */
  assert (la_Gate_unfinished.size () <= LA_GATE_MAX_WORKERS);
  la_Gate_earliest_count = std::min ((int) la_Gate_unfinished.size (), LA_GATE_MAX_WORKERS);

  for (int w = 0; w < la_Gate_earliest_count; w++)
    {
      la_Gate_earliest_of_worker[w] = la_gate_earliest_unfinished (w, &earliest) ? earliest : LA_GATE_NO_POSITION;
    }

  la_Gate_earliest_version = la_Gate_state_version;
}

/*
 * la_gate_init() - reset the gate before the workers start
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY when the commit-order ring cannot be allocated
 *   commit_order_capacity(in): size of the commit-order ring (see LA_COMMIT_ORDER_CAPACITY)
 *   routing(in): false when one worker takes every unit in commit order
 *
 * Note:
 *   Without routing nothing asks la_gate_route where a unit may run, so the per-worker position sets it reads
 *   are not kept. The ring, the frontier and the completion count are kept either way, since the progress of
 *   the applier and its DONE report rely on them.
 *
 *   The frontier is cleared as well. applylogdb restarts the applier inside the same process after the
 *   server goes down; a frontier kept from the previous run usually lies past the committed_lsa the new
 *   run restarts from, and la_gate_set_initial_frontier would keep it. Apply units read again after
 *   committed_lsa would then pass the gate on predecessors this run has not applied yet. The ring of that
 *   run may also still hold apply units, so it is emptied here rather than asserted empty.
 */
int
la_gate_init (int commit_order_capacity, bool routing)
{
  size_t ring_size = (size_t) commit_order_capacity * sizeof (LA_GATE_ORDER);

  assert (commit_order_capacity > 0);

  if (la_Gate_order_ring != NULL)
    {
      free_and_init (la_Gate_order_ring);
    }

  la_Gate_order_ring = (LA_GATE_ORDER *) malloc (ring_size);
  if (la_Gate_order_ring == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, ring_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  la_Gate_order_capacity = commit_order_capacity;
  la_Gate_order_head = 0;
  la_Gate_order_count = 0;
  LSA_SET_NULL (&la_Gate_frontier);
  la_Gate_undispatched.clear ();
  la_Gate_unfinished.clear ();
  for (int w = 0; w < LA_GATE_MAX_WORKERS; w++)
    {
      la_Gate_heavy_of_worker[w] = -1;
    }
  la_Gate_dispatch_no = 0;
  la_Gate_deferred_head = 0;
  la_Gate_deferred_count = 0;
  la_Gate_routing = routing;
  la_Gate_state_version++;

  return NO_ERROR;
}

/*
 * la_gate_order_get_count() - number of apply units the frontier has not passed yet, finished or not
 */
int
la_gate_order_get_count (void)
{
  return la_Gate_order_count;
}

/*
 * la_gate_set_initial_frontier() - set the frontier to the restart point unless it is already set
 *   restart_lsa(in): restart point; everything at or below it was applied by the previous run
 *
 * Note:
 *   Apply units at or below the restart point never enter the commit-order ring. Starting the frontier
 *   there lets a task that depends on one of them proceed instead of waiting forever.
 *   Called before each apply unit is pushed on the commit-order ring.
 */
void
la_gate_set_initial_frontier (const LOG_LSA *restart_lsa)
{
  assert (restart_lsa != NULL);

  if (!LSA_ISNULL (&la_Gate_frontier))
    {
      return;
    }

  LSA_COPY (&la_Gate_frontier, restart_lsa);
}

/*
 * la_gate_get_frontier() - read the frontier
 *   return: true if the completion baseline is known, false otherwise
 *   frontier(out): the frontier
 */
bool
la_gate_get_frontier (LOG_LSA *frontier)
{
  assert (frontier != NULL);

  if (LSA_ISNULL (&la_Gate_frontier))
    {
      return false;
    }

  LSA_COPY (frontier, &la_Gate_frontier);

  return true;
}

/*
 * la_gate_get_order_tail() - read the latest apply-unit position on the commit-order ring
 *   return: true if the ring holds an apply unit, false when it is empty
 *   commit_lsa(out): COMMIT or independent SYSOP_END position of the last unit on the ring
 */
bool
la_gate_get_order_tail (LOG_LSA *commit_lsa)
{
  assert (commit_lsa != NULL);

  if (la_Gate_order_count == 0)
    {
      return false;
    }

  LSA_COPY (commit_lsa, &la_gate_order_at (la_Gate_order_count - 1)->commit_lsa);

  return true;
}

/*
 * la_gate_bound_dependency() - bound dependency_lsa by the latest previously read apply unit
 *   return: true if dependency_lsa was lowered
 *   dependency_lsa(in/out): dependency position decoded from LOG_DUMMY_WSET_LABEL
 *
 * Note:
 *   Called before the current unit enters the ring. After a master restart, dependency_lsa can point
 *   to the recovered-log end rather than a COMMIT or independent SYSOP_END. The frontier could reach
 *   that position only after the current unit completed, making that unit wait for itself.
 *   Logs are read in order, so no earlier apply unit lies between the latest previously read unit and
 *   a dependency above it. Bound it by that unit's position (the ring tail, or frontier when empty).
 */
bool
la_gate_bound_dependency (LOG_LSA *dependency_lsa)
{
  LOG_LSA previous;

  assert (dependency_lsa != NULL);

  if (LSA_ISNULL (dependency_lsa))
    {
      return false;
    }

  if (!la_gate_get_order_tail (&previous) && !la_gate_get_frontier (&previous))
    {
      return false;
    }

  if (!LSA_GT (dependency_lsa, &previous))
    {
      return false;
    }

  LSA_COPY (dependency_lsa, &previous);

  return true;
}

/*
 * la_gate_order_push() - record an apply unit read from the log on the commit-order ring
 *   return: NO_ERROR, ER_FAILED when the ring is full, or ER_OUT_OF_VIRTUAL_MEMORY
 *   commit_lsa(in): COMMIT or independent SYSOP_END position; above every unit pushed before it
 *
 * Note:
 *   The ring cannot actually fill (see la_Gate_order_ring); the failure guards against a counting bug.
 *   The position set allocates a node; when that fails the unit is taken off the ring again.
 */
int
la_gate_order_push (const LOG_LSA *commit_lsa)
{
  LA_GATE_ORDER *entry;

  assert (la_Gate_order_ring != NULL);
  assert (commit_lsa != NULL && !LSA_ISNULL (commit_lsa));

  if (la_Gate_order_count >= la_Gate_order_capacity)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "writeset apply gate: commit-order ring full");
      return ER_FAILED;
    }

  assert (la_Gate_order_count == 0 || LSA_GT (commit_lsa, &la_gate_order_at (la_Gate_order_count - 1)->commit_lsa));

  entry = la_gate_order_at (la_Gate_order_count);
  LSA_COPY (&entry->commit_lsa, commit_lsa);
  entry->completed = false;
  entry->owner = LA_GATE_UNDISPATCHED;
  entry->dispatch_no = 0;
  entry->without_task = false;
  la_Gate_order_count++;
  if (!la_Gate_routing)
    {
      return NO_ERROR;
    }
  try
    {
      la_gate_add_unfinished (LA_GATE_UNDISPATCHED, la_gate_lsa_to_int (commit_lsa));
    }
  catch (const std::bad_alloc &)
    {
      la_Gate_order_count--;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (std::int64_t));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  la_Gate_state_version++;

  return NO_ERROR;
}

/*
 * la_gate_advance_frontier() - advance the frontier over the completed head of the commit-order ring
 *
 * Note:
 *   Stops at the first apply unit that is not applied yet, so the frontier never skips an unfinished unit
 *   even when later ones have finished.
 */
void
la_gate_advance_frontier (void)
{
  int advanced = 0;

  while (la_Gate_order_count > 0 && la_Gate_order_ring[la_Gate_order_head].completed)
    {
      LSA_COPY (&la_Gate_frontier, &la_Gate_order_ring[la_Gate_order_head].commit_lsa);

      la_Gate_order_head = (la_Gate_order_head + 1) % la_Gate_order_capacity;
      la_Gate_order_count--;
      advanced++;
    }

  if (advanced > 0)
    {
      /* la_gate_route returns early for a unit whose dependency the frontier already passed, the common case, and
       * would then never look at the heaps; trim them here so that they hold no more than the ring */
      if (la_Gate_routing)
	{
	  std::int64_t frontier_pos = la_gate_lsa_to_int (&la_Gate_frontier);

	  la_gate_drop_passed (la_Gate_undispatched, frontier_pos);
	  for (LA_GATE_POSITIONS &heap : la_Gate_unfinished)
	    {
	      la_gate_drop_passed (heap, frontier_pos);
	    }
	}
      la_Gate_completion_version++;
      la_Gate_state_version++;
      LA_DEBUG_LOG (ARG_FILE_LINE, "ws_gate frontier advanced by %d -> %lld|%d (ring=%d)\n", advanced,
		    LSA_AS_ARGS (&la_Gate_frontier), la_Gate_order_count);
    }
}

/*
 * la_gate_mark_completed() - record that an apply unit on the commit-order ring is applied
 *   commit_lsa(in): COMMIT or independent SYSOP_END position of the applied unit
 *
 * Note:
 *   An apply unit that is not on the ring (already behind the frontier) needs nothing and is ignored.
 */
void
la_gate_mark_completed (const LOG_LSA *commit_lsa)
{
  LA_GATE_ORDER *entry;

  assert (commit_lsa != NULL && !LSA_ISNULL (commit_lsa));

  entry = la_gate_order_find (commit_lsa);
  if (entry != NULL)
    {
      if (!entry->completed)
	{
	  /* its position leaves the owner's heap when it reaches the top (la_gate_earliest_unfinished) */
	  la_Gate_completion_version++;
	  la_Gate_state_version++;
	}
      entry->completed = true;
    }
}

/*
 * la_gate_mark_without_task() - record that an apply unit is complete without having been applied after its
 *                               predecessors (a commit or SYSOP_END with nothing to apply)
 *   commit_lsa(in): its position, on the ring
 *
 * Note: a unit that depends on this one alone (CBRD-28762) must then wait for every unit up to it.
 */
void
la_gate_mark_without_task (const LOG_LSA *commit_lsa)
{
  LA_GATE_ORDER *entry = la_gate_order_find (commit_lsa);

  if (entry != NULL)
    {
      entry->without_task = true;
    }
  la_gate_mark_completed (commit_lsa);
}

/*
 * la_gate_exact_entry() - the ring entry of the one unit a dependency names apart from its gap-free part
 *   return: the entry, or NULL when every unit up to dependency_lsa is needed
 *
 * Note: CBRD-28762. The master gives gap_lsa below dependency_lsa only when the unit at dependency_lsa is the latest
 *       writer of a key and every other predecessor is at or below gap_lsa. That unit was applied only after its own
 *       predecessors, so once it is applied nothing between gap_lsa and it is needed. Referencers of the key (REF
 *       slot) are not its predecessors, since a foreign-key check does not lock the parent row, so the master keeps
 *       them at or below gap_lsa. When it is not on the ring
 *       (the frontier passed it, or the label points between units) or was completed without a task, the whole
 *       range is used, as before.
 */
static LA_GATE_ORDER *
la_gate_exact_entry (const LOG_LSA *dependency_lsa, const LOG_LSA *gap_lsa)
{
  LA_GATE_ORDER *entry;

  if (gap_lsa == NULL || LSA_ISNULL (dependency_lsa) || LSA_EQ (gap_lsa, dependency_lsa)
      || (!LSA_ISNULL (gap_lsa) && LSA_GT (gap_lsa, dependency_lsa)))
    {
      return NULL;
    }

  entry = la_gate_order_find (dependency_lsa);
  if (entry == NULL || entry->without_task)
    {
      return NULL;
    }

  return entry;
}

/*
 * la_gate_is_satisfied() - check whether an apply unit's dependency is satisfied
 *   return: true if all preceding work through dependency_lsa is applied, false otherwise
 *   dependency_lsa(in): dependency position decoded from LOG_DUMMY_WSET_LABEL
 *
 * Note:
 *   Passes when dependency_lsa is NULL or dependency_lsa <= frontier. Completing only the unit at
 *   dependency_lsa does not prove that all earlier predecessors finished. This also applies to a
 *   REF-derived maximum over parallel referencers, so the gate uses the gap-free frontier regardless
 *   of which history slot supplied the dependency.
 *
 *   TODO: Verify parent/child ordering under this rule with dedicated tests: children of one parent run
 *         in parallel once the parent is applied, a parent change after its children waits for all of
 *         them (parent -> child -> parent), and each foreign-key action (RESTRICT, CASCADE, SET NULL)
 *         gives the same slave result as the master.
 */
bool
la_gate_is_satisfied (const LOG_LSA *dependency_lsa, const LOG_LSA *gap_lsa)
{
  LA_GATE_ORDER *exact;

  assert (dependency_lsa != NULL);

  if (LSA_ISNULL (dependency_lsa))
    {
      return true;
    }

  if (!LSA_ISNULL (&la_Gate_frontier) && LSA_LE (dependency_lsa, &la_Gate_frontier))
    {
      return true;
    }

  exact = la_gate_exact_entry (dependency_lsa, gap_lsa);

  return exact != NULL && exact->completed && la_gate_is_satisfied (gap_lsa);
}

/*
 * la_gate_defer_record_time() - hold the master time of a log record until everything up to it is applied
 *   lsa(in): position of the record (a COMMIT completed without a task, or an HA server state record)
 *   record_time(in): when the master wrote it
 *
 * Note:
 *   The applier shows the master time of the last record applied (log_record_time), and the delay it reports
 *   and its adaptive commit interval come from it. The coordinator reads records ahead of the workers, so a
 *   record it handles itself is not applied when it is read: its time is taken once the frontier reaches it
 *   (la_gate_take_applied_record_time). Records are read in log order, so the positions held only grow. When
 *   LA_GATE_DEFERRED_TIMES are held, the latest takes the place of the last one: that time then shows only
 *   when the later record is applied, later than it could, never before.
 */
void
la_gate_defer_record_time (const LOG_LSA *lsa, time_t record_time)
{
  LA_GATE_DEFERRED_TIME *entry;

  assert (lsa != NULL && !LSA_ISNULL (lsa));

  if (la_Gate_deferred_count == LA_GATE_DEFERRED_TIMES)
    {
      entry = &la_Gate_deferred_times[ (la_Gate_deferred_head + la_Gate_deferred_count - 1) % LA_GATE_DEFERRED_TIMES];
      assert (LSA_LE (&entry->lsa, lsa));
      LSA_COPY (&entry->lsa, lsa);
      if (record_time > entry->record_time)
	{
	  entry->record_time = record_time;
	}
      return;
    }

  entry = &la_Gate_deferred_times[ (la_Gate_deferred_head + la_Gate_deferred_count) % LA_GATE_DEFERRED_TIMES];
  assert (la_Gate_deferred_count == 0
	  || LSA_LE (&la_Gate_deferred_times[ (la_Gate_deferred_head + la_Gate_deferred_count - 1)
		     % LA_GATE_DEFERRED_TIMES].lsa, lsa));
  LSA_COPY (&entry->lsa, lsa);
  entry->record_time = record_time;
  la_Gate_deferred_count++;
}

/*
 * la_gate_take_applied_record_time() - take the times held for the records that are applied now
 *   return: the latest of their times, or 0 when none is applied yet
 *   all_applied(in): nothing read is left to apply (no task pending, in flight or on the ring), so every held
 *                    record is applied
 *
 * Note:
 *   A record is applied when the frontier is at or past it: every apply unit up to the frontier is applied. An
 *   HA server state record is not an apply unit, so the frontier passes it only with the next unit after it;
 *   until then it is applied once nothing is left (all_applied), so an idle slave still follows the master's
 *   time.
 */
time_t
la_gate_take_applied_record_time (bool all_applied)
{
  time_t latest = 0;
  bool has_frontier = !LSA_ISNULL (&la_Gate_frontier);

  while (la_Gate_deferred_count > 0)
    {
      LA_GATE_DEFERRED_TIME *entry = &la_Gate_deferred_times[la_Gate_deferred_head];

      if (!all_applied && ! (has_frontier && LSA_LE (&entry->lsa, &la_Gate_frontier)))
	{
	  break;
	}
      if (entry->record_time > latest)
	{
	  latest = entry->record_time;
	}
      la_Gate_deferred_head = (la_Gate_deferred_head + 1) % LA_GATE_DEFERRED_TIMES;
      la_Gate_deferred_count--;
    }

  return latest;
}

/*
 * la_gate_order_at() - entry of the commit-order ring by position from the oldest
 *   pos(in): 0 for the oldest apply unit on the ring, la_Gate_order_count - 1 for the latest
 */
static LA_GATE_ORDER *
la_gate_order_at (int pos)
{
  int slot = (la_Gate_order_head + pos) % la_Gate_order_capacity;

  assert (pos >= 0 && pos < la_Gate_order_capacity);

  return &la_Gate_order_ring[slot];
}

/*
 * la_gate_order_find() - look up an apply unit on the commit-order ring
 *   return: the ring entry, or NULL when the unit is not on the ring
 *   commit_lsa(in): COMMIT or independent SYSOP_END position to look for
 *
 * Note:
 *   The ring is sorted by apply-unit position, so a binary search finds it. Most lookups ask for the oldest unit
 *   (the earliest unfinished unit of an owner, a unit completing in commit order) or the latest one (a unit just
 *   read and routed), so those two are checked before the search; the result is the same either way.
 */
static LA_GATE_ORDER *
la_gate_order_find (const LOG_LSA *commit_lsa)
{
  int low = 0;
  int high = la_Gate_order_count - 1;
  LA_GATE_ORDER *edge;

  if (high < 0)
    {
      return NULL;
    }

  edge = la_gate_order_at (0);
  if (LSA_EQ (&edge->commit_lsa, commit_lsa))
    {
      return edge;
    }
  if (LSA_LT (commit_lsa, &edge->commit_lsa))
    {
      return NULL;
    }

  edge = la_gate_order_at (high);
  if (LSA_EQ (&edge->commit_lsa, commit_lsa))
    {
      return edge;
    }
  if (LSA_LT (&edge->commit_lsa, commit_lsa))
    {
      return NULL;
    }

  while (low <= high)
    {
      int mid = low + (high - low) / 2;
      LA_GATE_ORDER *entry = la_gate_order_at (mid);

      if (LSA_EQ (&entry->commit_lsa, commit_lsa))
	{
	  return entry;
	}
      if (LSA_LT (&entry->commit_lsa, commit_lsa))
	{
	  low = mid + 1;
	}
      else
	{
	  high = mid - 1;
	}
    }

  return NULL;
}

/*
 * la_gate_order_find_at_or_before() - the latest apply unit on the commit-order ring at or before a position
 *   return: the ring entry, or NULL when every unit on the ring is past it
 *   lsa(in): the position
 *
 * Note: a dependency may lie between two ring positions (a REF slot or a history floor); the unit just before it is
 *       then the latest predecessor on the ring.
 */
static LA_GATE_ORDER *
la_gate_order_find_at_or_before (const LOG_LSA *lsa)
{
  int low = 0;
  int high = la_Gate_order_count - 1;
  LA_GATE_ORDER *found = NULL;

  while (low <= high)
    {
      int mid = low + (high - low) / 2;
      LA_GATE_ORDER *entry = la_gate_order_at (mid);

      if (LSA_LE (&entry->commit_lsa, lsa))
	{
	  found = entry;
	  low = mid + 1;
	}
      else
	{
	  high = mid - 1;
	}
    }

  return found;
}

/*
 * la_gate_set_owner() - record the worker an apply unit on the commit-order ring was dispatched to
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY when the worker's position set cannot grow
 *   commit_lsa(in): COMMIT or independent SYSOP_END position of the unit
 *   worker(in): index of the worker
 *   heavy(in): the unit is a long transaction or has LA_GATE_HEAVY_ITEMS items or more (la_gate_route)
 *
 * Note: called by the coordinator only, like every other ring update. The position is added to the new owner
 *       before it is removed from the old one, so a failed allocation leaves the gate as it was.
 *       Without routing (la_gate_init) it records nothing: one worker takes every unit in commit order, so
 *       no later unit follows this one to its worker.
 */
int
la_gate_set_owner (const LOG_LSA *commit_lsa, int worker, bool heavy)
{
  LA_GATE_ORDER *entry;

  assert (commit_lsa != NULL && !LSA_ISNULL (commit_lsa));
  assert (worker >= 0);

  if (!la_Gate_routing)
    {
      return NO_ERROR;
    }

  entry = la_gate_order_find (commit_lsa);
  if (entry == NULL)
    {
      return NO_ERROR;
    }

  if (!entry->completed && entry->owner != worker)
    {
      std::int64_t pos = la_gate_lsa_to_int (&entry->commit_lsa);

      try
	{
	  la_gate_add_unfinished (worker, pos);
	}
      catch (const std::bad_alloc &)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (std::int64_t));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (heavy && worker < LA_GATE_MAX_WORKERS)
	{
	  la_Gate_heavy_of_worker[worker] = pos;
	}
      entry->dispatch_no = ++la_Gate_dispatch_no;
      /* the copy in the old owner's heap is dropped when it reaches the top (la_gate_earliest_unfinished) */
      la_Gate_dispatch_version++;
      la_Gate_state_version++;
    }
  entry->owner = worker;

  return NO_ERROR;
}

UINT64
la_gate_get_completion_version (void)
{
  return la_Gate_completion_version;
}

UINT64
la_gate_get_dispatch_version (void)
{
  return la_Gate_dispatch_version;
}

/*
 * la_gate_owner_holds_heavy() - whether a unit depending on dependency_lsa, routed to owner, would queue behind a heavy
 *                               unit it does not depend on
 *   return: true when owner still holds an unfinished heavy unit past the dependency that it was given after the
 *           latest predecessor (the unit at or before dependency_lsa)
 *   owner(in): the only worker that holds unfinished units through the dependency
 *   dependency_lsa(in), dependency_pos(in): the dependency
 *
 * Note: a predecessor given to the owner after the heavy unit is applied after it anyway, so following costs
 *       nothing. When the latest predecessor is on another worker or already applied, the order on the owner is not
 *       known, and the unit waits.
 */
static bool
la_gate_owner_holds_heavy (int owner, const LOG_LSA *dependency_lsa, std::int64_t dependency_pos,
			   std::int64_t range_pos)
{
  LOG_LSA heavy_lsa;
  LA_GATE_ORDER *heavy;
  LA_GATE_ORDER *predecessor;

  /* a heavy unit up to range_pos, or the one at the dependency, is a predecessor (CBRD-28762: range_pos is the
   * gap-free part, below dependency_pos for a dependency on one unit) */
  if (owner >= LA_GATE_MAX_WORKERS || la_Gate_heavy_of_worker[owner] <= range_pos
      || la_Gate_heavy_of_worker[owner] == dependency_pos)
    {
      return false;
    }

  la_gate_int_to_lsa (la_Gate_heavy_of_worker[owner], &heavy_lsa);
  heavy = la_gate_order_find (&heavy_lsa);
  if (heavy == NULL || heavy->completed || heavy->owner != owner)
    {
      /* applied, or given back to another worker: nothing heavy stands in the way any more */
      la_Gate_heavy_of_worker[owner] = -1;
      return false;
    }

  /* the latest unit at or before the dependency; when it is on the owner and was given after the heavy unit, the
   * routed unit would come after the heavy unit anyway */
  predecessor = la_gate_order_find_at_or_before (dependency_lsa);
  if (predecessor != NULL && !predecessor->completed && predecessor->owner == owner
      && predecessor->dispatch_no > heavy->dispatch_no)
    {
      return false;
    }

  return true;
}

/*
 * la_gate_route() - decide where an apply unit may run now
 *   return: LA_GATE_ROUTE_ANY when every unit through dependency_lsa is applied (any worker may run it),
 *           LA_GATE_ROUTE_WORKER when the unfinished units through dependency_lsa were all dispatched to one
 *           worker (*worker; it runs the unit after them in the same slave transaction or a later one),
 *           LA_GATE_ROUTE_WAIT otherwise
 *   dependency_lsa(in): dependency of the unit
 *   worker(out): the worker for LA_GATE_ROUTE_WORKER
 *   wait_reason(out): for LA_GATE_ROUTE_WAIT, 1 when an unfinished unit through dependency_lsa is not dispatched
 *                     yet, 2 when such units are on several workers, 3 for both, 4 when they are all on one worker
 *                     that holds a heavy unit the unit does not depend on
 *
 * Note: the gate passes a unit only when the gap-free frontier reaches its dependency, as
 *       la_gate_is_satisfied does; a unit routed to the worker that holds every unfinished predecessor needs no
 *       wait, because that worker applies its queue in order in one connection.
 */
LA_GATE_ROUTE
la_gate_route (const LOG_LSA *dependency_lsa, int *worker, int *wait_reason, const LOG_LSA *gap_lsa)
{
  int owner = -1;
  bool mixed = false;
  bool undispatched = false;
  LA_GATE_ORDER *exact;

  assert (dependency_lsa != NULL && worker != NULL && wait_reason != NULL);
  assert (la_Gate_routing);

  *worker = -1;
  *wait_reason = 0;

  if (la_gate_is_satisfied (dependency_lsa))
    {
      return LA_GATE_ROUTE_ANY;
    }

  /* The units before this one up to dependency_lsa must be applied first. Decide which owners still hold such a
   * unit. Each set keeps only the units its owner has not committed yet, in position order, so its first element
   * is the earliest of them. When that element is past the dependency, every other one is too, and the owner holds
   * none of the units before this one: those it was given are committed and gone from the set. */
  std::int64_t dependency_pos = la_gate_lsa_to_int (dependency_lsa);
  /* the units needed are those up to range_pos and, for a dependency on one unit (CBRD-28762), that unit */
  std::int64_t range_pos = dependency_pos;

  exact = la_gate_exact_entry (dependency_lsa, gap_lsa);
  if (exact != NULL)
    {
      range_pos = LSA_ISNULL (gap_lsa) ? INT64_MIN : la_gate_lsa_to_int (gap_lsa);
    }

  la_gate_read_earliest ();

  /* an earlier unit has no worker yet, so there is no worker to follow */
  undispatched = (la_Gate_earliest_undispatched <= range_pos);

  for (int w = 0; w < la_Gate_earliest_count; w++)
    {
      if (la_Gate_earliest_of_worker[w] > range_pos)
	{
	  continue;
	}

      if (owner < 0)
	{
	  owner = w;
	}
      else if (owner != w)
	{
	  mixed = true;
	}
    }

  if (exact != NULL && !exact->completed)
    {
      if (exact->owner == LA_GATE_UNDISPATCHED)
	{
	  undispatched = true;
	}
      else if (owner < 0)
	{
	  owner = exact->owner;
	}
      else if (owner != exact->owner)
	{
	  mixed = true;
	}
    }

  if (owner < 0 && !undispatched)
    {
      /* Every unit through the dependency is committed, but the frontier has not reached it: the frontier stops
       * only at positions on the ring, and the dependency may lie between two of them. Any worker sees the
       * committed changes. */
      return LA_GATE_ROUTE_ANY;
    }

  if (owner >= 0 && !mixed && !undispatched)
    {
      /* Following the owner would apply this unit after a heavy unit it does not depend on. When many units depend
       * on one commit (as after the writeset history on the master is cleared), they would all follow its worker
       * and queue behind that heavy unit while the other workers stay idle. Wait for the predecessors instead; the
       * owner is asked to commit, and then any worker may take the unit. A small unit does not count, so a chain of
       * small transactions keeps following its owner without a commit per link. */
      if (la_gate_owner_holds_heavy (owner, dependency_lsa, dependency_pos, range_pos))
	{
	  *wait_reason = 4;
	  la_Gate_wait_owners = (owner < LA_GATE_MAX_WORKERS) ? (1ULL << owner) : 0;
	  return LA_GATE_ROUTE_WAIT;
	}

      *worker = owner;
      return LA_GATE_ROUTE_WORKER;
    }

  /* 1: an unfinished predecessor is not dispatched yet, 2: predecessors on several workers, 3: both */
  *wait_reason = (undispatched ? 1 : 0) | (mixed ? 2 : 0);

  /* the workers holding an unfinished predecessor, for a commit request to them alone (la_gate_get_wait_owners) */
  la_Gate_wait_owners = 0;
  for (int w = 0; w < la_Gate_earliest_count; w++)
    {
      if (la_Gate_earliest_of_worker[w] <= range_pos)
	{
	  la_Gate_wait_owners |= (1ULL << w);
	}
    }
  if (exact != NULL && !exact->completed && exact->owner >= 0 && exact->owner < LA_GATE_MAX_WORKERS)
    {
      la_Gate_wait_owners |= (1ULL << exact->owner);
    }

  return LA_GATE_ROUTE_WAIT;
}

/*
 * la_gate_get_wait_owners() - the workers holding an unfinished predecessor of the unit the last la_gate_route call
 *                             told to wait
 *   return: bit w for worker w
 */
UINT64
la_gate_get_wait_owners (void)
{
  return la_Gate_wait_owners;
}
