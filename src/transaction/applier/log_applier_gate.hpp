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
 * log_applier_gate.hpp - interface for dependency and completion-frontier tracking
 */

#ifndef _LOG_APPLIER_GATE_HPP_
#define _LOG_APPLIER_GATE_HPP_

#include "log_lsa.hpp"

#include <cstdint>
#include <ctime>

/* An LSA as one integer that keeps the LSA order (the offset fits in 16 bits), so positions compare as numbers.
 * It is not a hash. */
inline std::int64_t
la_gate_lsa_to_int (const LOG_LSA *lsa)
{
  return (std::int64_t) lsa->pageid * 65536 + (std::int64_t) (lsa->offset & 0xffff);
}

/* An integer position back into the LSA it was made from (la_gate_lsa_to_int). */
inline void
la_gate_int_to_lsa (std::int64_t pos, LOG_LSA *lsa)
{
  lsa->pageid = (decltype (lsa->pageid)) (pos / 65536);
  lsa->offset = (decltype (lsa->offset)) (pos % 65536);
}

extern int la_gate_init (int commit_order_capacity, bool routing);
extern int la_gate_order_get_count (void);
extern void la_gate_set_initial_frontier (const LOG_LSA *restart_lsa);
extern bool la_gate_get_frontier (LOG_LSA *frontier);
extern bool la_gate_get_order_tail (LOG_LSA *commit_lsa);
extern bool la_gate_bound_dependency (LOG_LSA *dependency_lsa);
extern int la_gate_order_push (const LOG_LSA *commit_lsa);
extern void la_gate_advance_frontier (void);
extern void la_gate_mark_completed (const LOG_LSA *commit_lsa);
extern void la_gate_mark_without_task (const LOG_LSA *commit_lsa);
/* gap_lsa (CBRD-28762): NULL, or equal to dependency_lsa, for a dependency on every unit up to dependency_lsa; else the
 * unit at dependency_lsa and every unit up to gap_lsa (NULL LSA: none) */
extern bool la_gate_is_satisfied (const LOG_LSA *dependency_lsa, const LOG_LSA *gap_lsa = NULL);

/* the master time of a log record read ahead of the apply, held until everything up to that record is applied;
 * at most this many are held, the latest taking the place of the last one when they are full */
#define LA_GATE_DEFERRED_TIMES 64

extern void la_gate_defer_record_time (const LOG_LSA *lsa, time_t record_time);
extern time_t la_gate_take_applied_record_time (bool all_applied);

/* where an apply unit may run now (la_gate_route) */
typedef enum
{
  LA_GATE_ROUTE_ANY,		/* any worker: every unit before it is committed */
  LA_GATE_ROUTE_WORKER,		/* only one worker: every unfinished unit before it is on that worker */
  LA_GATE_ROUTE_WAIT		/* not now: the unfinished units before it span workers or one is not dispatched */
} LA_GATE_ROUTE;

/* a unit with at least this many items, or a long transaction, is heavy: la_gate_route does not send a unit that
 * does not depend on it to the worker behind it */
#define LA_GATE_HEAVY_ITEMS 1024

extern int la_gate_set_owner (const LOG_LSA *commit_lsa, int worker, bool heavy);
/* changes whenever a unit completes or the frontier advances */
extern UINT64 la_gate_get_completion_version (void);
/* changes whenever a unit is dispatched to a worker */
extern UINT64 la_gate_get_dispatch_version (void);
extern LA_GATE_ROUTE la_gate_route (const LOG_LSA *dependency_lsa, int *worker, int *wait_reason,
				    const LOG_LSA *gap_lsa = NULL);
extern UINT64 la_gate_get_wait_owners (void);

#endif /* _LOG_APPLIER_GATE_HPP_ */
