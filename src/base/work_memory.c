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
 * work_memory.c - Decoupled global work memory manager (AUTO/MANUAL policy,
 *                 lock-free pre-reservation, pull-based global_bound shrink)
 */

#include "config.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if !defined (WINDOWS)
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "work_memory.h"
#include "cgroup.hpp"
#include "system_parameter.h"
#include "storage_common.h"
#include "bestspace_map.hpp"
#include "error_manager.h"
#include "xasl_cache.h"
#if defined (SERVER_MODE)
#include "connection_defs.h"
#include "critical_section_tracker.hpp"
#include "log_impl.h"
#include "page_buffer.h"
#include "resource_tracker.hpp"
#include "thread_manager.hpp"	// for thread_sleep
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define WORKMEM_MIN_AVAIL_RAM       ((size_t) 64U * 1024U * 1024U)	/* 64 MiB safe container floor */
#define WORKMEM_MIN_TARGET_BYTES    ((size_t) 32U * 1024U * 1024U)	/* 32 MiB minimum target */
#define WORKMEM_SET_USED_BATCH      ((int64_t) 4096)	/* flush delta to global/account atomics per 4 KiB */
#define WORKMEM_MIN_RESERVE_STEP	((size_t) 256U * 1024U)
/* A buffer that fills is counted up to so far ahead at each end. shortcut: when the system gives a huge page for a first write,
 * it takes up to 2 MB there before they are counted; make this 2 MB, on 2 MB addresses, if that ever matters. */
#define WORKMEM_BUF_STEP	((size_t) 512U * 1024U)
#define WORKMEM_BESTSPACE_STEPS	64	/* a change of the bestspaces below 1/64 of the available memory moves no limit */
#define WORKMEM_BOUND_ROUNDS	8	/* of one maker of the bound */
#define WORKMEM_BOUND_UNTUN_DRIFT   ((int64_t) 1U * 1024U * 1024U)	/* recompute bound on 1 MiB untunable drift */

/* Read-mostly configuration (packed into one 64B cache line) */
struct alignas (64) wm_config_line
{
  size_t target_bytes;
  int policy;
  bool initialized;
  int64_t bestspace_bytes;	/* what the limits have set aside for the bestspaces */
  int64_t bestspace_step;	/* the limits are computed again when these bytes have moved so far */
};

static wm_config_line g_wm_cfg = { 256ULL * 1024ULL * 1024ULL, WORKMEM_POLICY_AUTO, false, 0, 0 };

/* Lock-free workarea reservation counters (co-located on one 64B line since updated together) */
struct alignas (64) wm_grant_line
{
  int64_t active_workareas;
  int64_t granted_bytes;
  int64_t heap_backed_used_bytes;
};

static wm_grant_line g_wm_grant = { 0, 0, 0 };

/* Pull-checked global per-operator bound and its last-computed snapshot (own 64B line) */
struct alignas (64) wm_bound_line
{
  size_t global_bound;
  int64_t last_active;
  int64_t last_untunable;
  alignas (64) int64_t marks;	/* who makes the bound, and who came meanwhile */
};

/* one change of the parameters is applied at a time, so that the last one stays */
static pthread_mutex_t g_wm_config_mutex = PTHREAD_MUTEX_INITIALIZER;

static wm_bound_line g_wm_bound = { 256ULL * 1024ULL * 1024ULL, 0, 0, 0 };

/* How often and how long threads slept for the memory they took near the limit. */
static uint64_t g_wm_sleeps = 0;
static uint64_t g_wm_slept_msecs = 0;

/*
 * workmem_detect_available_ram () - the memory for statements: what the shared memory leaves (the buffers, the bestspaces of
 *				     the tables, the plan cache)
 *   return: at least WORKMEM_MIN_AVAIL_RAM
 *   total(out): the RAM, or the limit of the container
 *   left(out): what is left indeed, 0 when the shared memory takes it all
 *   is_reduced(out): whether less is left than the floor, or the plan cache may take more than half of it
 */
static size_t
workmem_detect_available_ram (size_t * total, size_t * left, bool * is_reduced)
{
  uint64_t host_bytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
#if !defined (WINDOWS)
  long pages = sysconf (_SC_PHYS_PAGES);
  long page_sz = sysconf (_SC_PAGESIZE);
  if (pages > 0 && page_sz > 0)
    {
      host_bytes = (uint64_t) pages *(uint64_t) page_sz;
    }
  uint64_t eff_bytes = host_bytes;
  if (auto cg_limit = os::cgroup::memory::limit ())
    {
      if (*cg_limit < eff_bytes)
	{
	  eff_bytes = *cg_limit;
	}
    }
#else
  uint64_t eff_bytes = host_bytes;
#endif

  int data_buf_pages = prm_get_integer_value (PRM_ID_PAGE_BUFFER_SIZE);
  int log_buf_pages = prm_get_integer_value (PRM_ID_LOG_BUFFER_SIZE);
  uint64_t io_pg_sz = (IO_PAGESIZE > 0) ? (uint64_t) IO_PAGESIZE : 16384ULL;
  uint64_t log_pg_sz = (LOG_PAGESIZE > 0) ? (uint64_t) LOG_PAGESIZE : 16384ULL;
  uint64_t shared_bytes = ((data_buf_pages > 0) ? (uint64_t) data_buf_pages * io_pg_sz : 0ULL)
    + ((log_buf_pages > 0) ? (uint64_t) log_buf_pages * log_pg_sz : 0ULL);

  /* The bestspaces have no limit: what they hold now is set aside. */
  int64_t bestspace_bytes = MAX (cubstorage::bestspace_get_total_bytes (), 0);
  shared_bytes += (uint64_t) bestspace_bytes;
  __atomic_store_n (&g_wm_cfg.bestspace_bytes, bestspace_bytes, __ATOMIC_RELAXED);
  uint64_t avail = (eff_bytes > shared_bytes + WORKMEM_MIN_AVAIL_RAM)
    ? (eff_bytes - shared_bytes) : WORKMEM_MIN_AVAIL_RAM;

  /* The plan cache has a limit of its own and is not counted in the runtime memory, so its room is set aside here. At
   * most half: the maximum assumes entries far larger than most plans, and a large max_plan_cache_entries must not leave
   * the queries without memory. */
  uint64_t plan_cache_bytes = (uint64_t) xcache_get_max_memory_size ();
  *total = (size_t) eff_bytes;
  *left = (eff_bytes > shared_bytes + plan_cache_bytes) ? (size_t) (eff_bytes - shared_bytes - plan_cache_bytes) : 0U;
  *is_reduced = *left < WORKMEM_MIN_AVAIL_RAM || plan_cache_bytes > avail / 2U;
  plan_cache_bytes = MIN (plan_cache_bytes, avail / 2U);
  return (size_t) MAX (avail - plan_cache_bytes, WORKMEM_MIN_AVAIL_RAM);
}

static inline int64_t
workmem_get_non_workarea_untunable_bytes (void)
{
  int64_t u = rtmem_get_untunable_bytes ();
  int64_t hb = __atomic_load_n (&g_wm_grant.heap_backed_used_bytes, __ATOMIC_RELAXED);
  int64_t pure_u = u - ((hb > 0) ? hb : 0);
  return (pure_u > 0) ? pure_u : 0;
}

static void
workmem_maybe_recompute_bound (int64_t active, int64_t untunable, bool force)
{
  size_t target = __atomic_load_n (&g_wm_cfg.target_bytes, __ATOMIC_RELAXED);
  if (!force && __atomic_load_n (&g_wm_bound.marks, __ATOMIC_SEQ_CST) == 0)
    {
      int64_t prev_a = __atomic_load_n (&g_wm_bound.last_active, __ATOMIC_RELAXED);
      int64_t prev_u = __atomic_load_n (&g_wm_bound.last_untunable, __ATOMIC_RELAXED);
      int64_t da = (active >= prev_a) ? (active - prev_a) : (prev_a - active);
      int64_t du = (untunable >= prev_u) ? (untunable - prev_u) : (prev_u - untunable);
      bool boundary = (active <= 1 && active != prev_a) || (prev_a <= 1 && active != prev_a);
      int64_t drift = (int64_t) (target / 16U);
      if (drift > WORKMEM_BOUND_UNTUN_DRIFT)
	{
	  drift = WORKMEM_BOUND_UNTUN_DRIFT;
	}
      else if (drift < 65536)
	{
	  drift = 65536;
	}
      if (!boundary && da * 4 < prev_a && du < drift && !rtmem_is_under_pressure ())
	{
	  return;
	}
    }

  /* One thread at a time makes the bound, else one that comes late would put an older one over it. A later thread leaves a mark
   * and goes on; the owner cannot leave when a mark has come, and looks again. After some rounds it leaves last_active without a
   * meaning, so that the next call makes the bound. */
  int64_t marks = __atomic_add_fetch (&g_wm_bound.marks, 1, __ATOMIC_SEQ_CST);
  if (marks != 1)
    {
      return;
    }
  for (int round = 0; round < WORKMEM_BOUND_ROUNDS; round++)
    {
      target = __atomic_load_n (&g_wm_cfg.target_bytes, __ATOMIC_SEQ_CST);
      active = __atomic_load_n (&g_wm_grant.active_workareas, __ATOMIC_SEQ_CST);
      untunable = workmem_get_non_workarea_untunable_bytes ();
      size_t auto_target = (target > (size_t) untunable) ? (target - (size_t) untunable) : 0;
      __atomic_store_n (&g_wm_bound.last_active, active, __ATOMIC_RELAXED);
      __atomic_store_n (&g_wm_bound.last_untunable, untunable, __ATOMIC_RELAXED);
      __atomic_store_n (&g_wm_bound.global_bound, auto_target / (size_t) MAX (active, 1), __ATOMIC_RELEASE);
      if (__atomic_compare_exchange_n (&g_wm_bound.marks, &marks, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
	{
	  return;
	}
    }
  __atomic_store_n (&g_wm_bound.last_active, 0, __ATOMIC_SEQ_CST);
  __atomic_store_n (&g_wm_bound.marks, 0, __ATOMIC_SEQ_CST);
}

static void
workmem_on_untunable_drift (void)
{
  if (__builtin_expect (!__atomic_load_n (&g_wm_cfg.initialized, __ATOMIC_ACQUIRE)
			|| workmem_get_policy () == WORKMEM_POLICY_MANUAL, 0))
    {
      return;
    }
  int64_t active = __atomic_load_n (&g_wm_grant.active_workareas, __ATOMIC_RELAXED);
  if (__builtin_expect (active <= 0, 1))
    {
      return;
    }
  workmem_maybe_recompute_bound (active, workmem_get_non_workarea_untunable_bytes (), false);
}

static void
workmem_on_pressure (void)
{
  int64_t active = __atomic_load_n (&g_wm_grant.active_workareas, __ATOMIC_RELAXED);
  int64_t untunable = workmem_get_non_workarea_untunable_bytes ();
  workmem_maybe_recompute_bound (active, untunable, true);
}

static void
workmem_apply_config (void)
{
  size_t total, left;
  bool is_reduced;
  size_t avail = workmem_detect_available_ram (&total, &left, &is_reduced);
  __atomic_store_n (&g_wm_cfg.bestspace_step, (int64_t) (avail / WORKMEM_BESTSPACE_STEPS), __ATOMIC_RELAXED);
  UINT64 cfg_target = prm_get_bigint_value (PRM_ID_RUNTIME_MEMORY_TARGET);
  UINT64 cfg_limit = prm_get_bigint_value (PRM_ID_RUNTIME_MEMORY_LIMIT);
  int cfg_policy = prm_get_integer_value (PRM_ID_WORK_MEMORY_POLICY);
  bool limit_is_auto = prm_is_default_val_used (PRM_ID_RUNTIME_MEMORY_LIMIT)
    || (cfg_limit == PRM_RUNTIME_MEMORY_LIMIT_AUTO);

  size_t target = 0;
  if (cfg_target > 0ULL)
    {
      target = (size_t) cfg_target;
    }
  else
    {
      target = avail / 2U;
      if (!limit_is_auto && cfg_limit > 0ULL && target > (size_t) cfg_limit)
	{
	  target = (size_t) cfg_limit;
	}
      if (target < WORKMEM_MIN_TARGET_BYTES)
	{
	  target = WORKMEM_MIN_TARGET_BYTES;
	}
    }

  size_t limit = 0;
  if (limit_is_auto)
    {
      /* Unset/default = 80% of available RAM, floored at target; a fixed floor could exceed the memory there is. */
      limit = (avail / 5U) * 4U;
      if (limit < target)
	{
	  limit = target;
	}
    }
  else if (cfg_limit == 0ULL)
    {
      /* Explicit 0 disables Stage 2 hard-limit enforcement. */
      limit = 0;
    }
  else
    {
      limit = (size_t) cfg_limit;
    }

  if (((limit_is_auto && is_reduced) || (!limit_is_auto && limit > avail)) && er_is_initialized ())
    {
      er_stack_push ();
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_RUNTIME_MEMORY_LIMIT_NOT_FIT, 3, limit, left, total);
      er_stack_pop ();
    }

  rtmem_set_limit_bytes (limit, workmem_on_pressure);
  rtmem_set_untunable_cb (workmem_on_untunable_drift);

  __atomic_store_n (&g_wm_cfg.target_bytes, target, __ATOMIC_RELEASE);
  __atomic_store_n (&g_wm_cfg.policy,
		    (cfg_policy == WORKMEM_POLICY_MANUAL) ? WORKMEM_POLICY_MANUAL : WORKMEM_POLICY_AUTO,
		    __ATOMIC_RELEASE);
  workmem_on_pressure ();
}

/* A parameter has changed. Until workmem_initialize () nothing is limited: the parameters are loaded before the buffers and
 * the plan cache have their sizes, and before the recovery. */
void
workmem_refresh_config (void)
{
  pthread_mutex_lock (&g_wm_config_mutex);
  if (__atomic_load_n (&g_wm_cfg.initialized, __ATOMIC_ACQUIRE))
    {
      workmem_apply_config ();
    }
  pthread_mutex_unlock (&g_wm_config_mutex);
}

/*
 * workmem_check_bestspaces () - compute the limits again when the bestspaces have grown or shrunk by a step
 *
 * Note: Once a second by the daemon. Who loads a table or adds pages to it only counts: it may hold a latch or a mutex.
 */
void
workmem_check_bestspaces (void)
{
  int64_t moved =
    cubstorage::bestspace_get_total_bytes () - __atomic_load_n (&g_wm_cfg.bestspace_bytes, __ATOMIC_RELAXED);
  if (llabs (moved) > __atomic_load_n (&g_wm_cfg.bestspace_step, __ATOMIC_RELAXED))
    {
      workmem_refresh_config ();
    }
}

void
workmem_initialize (void)
{
  pthread_mutex_lock (&g_wm_config_mutex);
  workmem_apply_config ();
  __atomic_store_n (&g_wm_cfg.initialized, true, __ATOMIC_RELEASE);
  pthread_mutex_unlock (&g_wm_config_mutex);
}

void
workmem_finalize (void)
{
  if (g_wm_sleeps > 0 && er_is_initialized ())
    {
      _er_log_debug (ARG_FILE_LINE, "runtime memory was near its limit: growth slowed %llu times, %llu ms in all\n",
		     (unsigned long long) g_wm_sleeps, (unsigned long long) g_wm_slept_msecs);
    }
  pthread_mutex_lock (&g_wm_config_mutex);
  __atomic_store_n (&g_wm_cfg.initialized, false, __ATOMIC_RELEASE);
  rtmem_set_pressure_mode (false);
  rtmem_set_untunable_cb (NULL);
  rtmem_set_limit_bytes (0, NULL);
  pthread_mutex_unlock (&g_wm_config_mutex);
}

workmem_policy_t
workmem_get_policy (void)
{
  return (workmem_policy_t) __atomic_load_n (&g_wm_cfg.policy, __ATOMIC_RELAXED);
}

/* The bytes the work areas may reserve in all. 0 with MANUAL: each area gets the size of its parameter, whatever the others
 * hold. What it uses counts toward the hard limit all the same: near it growth is slowed, over it a statement ends. */
static inline size_t
workmem_get_reservable_bytes (void)
{
  return (workmem_get_policy () == WORKMEM_POLICY_MANUAL) ? 0U
    : __atomic_load_n (&g_wm_cfg.target_bytes, __ATOMIC_RELAXED);
}

/*
 * workmem_reserve () - lock-free pre-reservation against granted_bytes, so that concurrent areas cannot overshoot the target
 *   return: the bytes reserved: most_bytes, or what is left, but at least least_bytes
 *
 * Note: An area that ends its growth moves what it holds from the reservations to the untunable memory, in this order of
 *       workmem_area_finish_growth (): counted there first. Read the other way round, it is never missing in both.
 */
static size_t
workmem_reserve (size_t least_bytes, size_t most_bytes, size_t target)
{
  size_t taken;
  int64_t prev = __atomic_load_n (&g_wm_grant.granted_bytes, __ATOMIC_ACQUIRE);
  do
    {
      int64_t committed = workmem_get_non_workarea_untunable_bytes () + prev;
      size_t avail = (committed >= 0 && target > (size_t) committed) ? (target - (size_t) committed) : 0;
      taken = MIN (most_bytes, MAX (avail, least_bytes));
    }
  while (!__atomic_compare_exchange_n (&g_wm_grant.granted_bytes, &prev, prev + (int64_t) taken,
				       1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
  return taken;
}

static inline void
workmem_unreserve (size_t bytes)
{
  int64_t prev = __atomic_fetch_sub (&g_wm_grant.granted_bytes, (int64_t) bytes, __ATOMIC_ACQ_REL);
  assert (prev >= (int64_t) bytes);
  (void) prev;
}

size_t
workmem_area_acquire (workmem_area_t * area, bool backed_by_heap, bool reserve_all,
		      size_t floor_bytes, size_t op_max_bytes, rtmem_query_account_t * account)
{
  if (area == NULL)
    {
      return op_max_bytes;
    }
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  WORKMEM_PAY_GROWTH_DEBT (thread_p);
#endif
  memset (area, 0, sizeof (workmem_area_t));
  if (op_max_bytes < floor_bytes)
    {
      floor_bytes = op_max_bytes;
    }

  area->backed_by_heap = backed_by_heap;
  area->floor_bytes = floor_bytes;
  area->op_max_bytes = op_max_bytes;
  rtmem_account_ref (account);
  area->account = account;
  area->registered = true;
  area->growing = true;

  size_t target = workmem_get_reservable_bytes ();
  if (!__atomic_load_n (&g_wm_cfg.initialized, __ATOMIC_ACQUIRE))
    {
      __atomic_store_n (&area->grant_bytes, op_max_bytes, __ATOMIC_RELEASE);
      return op_max_bytes;
    }

  int64_t n_new = __atomic_fetch_add (&g_wm_grant.active_workareas, 1, __ATOMIC_SEQ_CST) + 1;
  if (target == 0)
    {
      /* counted, so that the area takes a share when the policy becomes AUTO while it grows */
      __atomic_store_n (&area->grant_bytes, op_max_bytes, __ATOMIC_RELEASE);
      area->counted = true;
      return op_max_bytes;
    }
  int64_t untunable = workmem_get_non_workarea_untunable_bytes ();
  size_t auto_target = (untunable >= 0 && target > (size_t) untunable) ? (target - (size_t) untunable) : 0;
  size_t b = (auto_target > 0) ? (auto_target / (size_t) n_new) : floor_bytes;
  if (b < floor_bytes)
    {
      b = floor_bytes;
    }
  if (b > op_max_bytes)
    {
      b = op_max_bytes;
    }

  size_t grant = b;
  if (reserve_all)
    {
      grant = workmem_reserve (floor_bytes, b, target);
      area->reserved_bytes = grant;
    }
  else
    {
      int64_t granted = __atomic_load_n (&g_wm_grant.granted_bytes, __ATOMIC_ACQUIRE);	/* first, as in workmem_reserve () */
      int64_t committed = workmem_get_non_workarea_untunable_bytes () + granted;
      size_t avail = (committed >= 0 && target > (size_t) committed) ? (target - (size_t) committed) : 0;
      grant = MIN (b, MAX (avail, floor_bytes));
      area->reserved_bytes = workmem_reserve (floor_bytes, MIN (grant, WORKMEM_MIN_RESERVE_STEP), target);
    }

  workmem_maybe_recompute_bound (n_new, untunable, false);

  __atomic_store_n (&area->grant_bytes, grant, __ATOMIC_RELEASE);
  area->counted = true;
  return grant;
}

/*
 * workmem_area_lower_grant () - give a shared work area less, if it has more; its reservation goes down with it
 *
 * Note: CAS, so that concurrent lanes sharing a workarea subtract a difference from granted_bytes once.
 */
static size_t
workmem_area_lower_grant (workmem_area_t * area, size_t new_grant)
{
  size_t cur = __atomic_load_n (&area->grant_bytes, __ATOMIC_RELAXED);
  while (cur > new_grant
	 && !__atomic_compare_exchange_n (&area->grant_bytes, &cur, new_grant, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    {
      ;
    }
  size_t reserved = __atomic_load_n (&area->reserved_bytes, __ATOMIC_RELAXED);
  while (reserved > new_grant)
    {
      if (__atomic_compare_exchange_n (&area->reserved_bytes, &reserved, new_grant, 1, __ATOMIC_ACQ_REL,
				       __ATOMIC_RELAXED))
	{
	  workmem_unreserve (reserved - new_grant);
	  break;
	}
    }
  return MIN (cur, new_grant);
}

size_t
workmem_area_check_grant (workmem_area_t * area, size_t want_bytes)
{
  if (area == NULL || !area->registered)
    {
      return 0;
    }
  size_t cur = __atomic_load_n (&area->grant_bytes, __ATOMIC_RELAXED);
  size_t reservable = workmem_get_reservable_bytes ();
  if (!area->counted || area->fixed_grant || !area->growing || reservable == 0	/* MANUAL */
      || !__atomic_load_n (&g_wm_cfg.initialized, __ATOMIC_ACQUIRE))
    {
      return cur;
    }

  size_t b = __atomic_load_n (&g_wm_bound.global_bound, __ATOMIC_RELAXED);
  if (__builtin_expect (cur > b, 0))
    {
      cur = workmem_area_lower_grant (area, MAX (b, area->floor_bytes));
    }

  size_t reserved = __atomic_load_n (&area->reserved_bytes, __ATOMIC_RELAXED);
  while (__builtin_expect (reserved < cur && want_bytes > reserved, 0))
    {
      /* a quarter ahead, so that a growing area comes here a few times only */
      size_t ahead = MAX (want_bytes / 4U, WORKMEM_MIN_RESERVE_STEP);
      size_t goal = (want_bytes < cur && ahead < cur - want_bytes) ? want_bytes + ahead : cur;
      size_t taken = workmem_reserve (0, goal - reserved, reservable);
      if (!__atomic_compare_exchange_n (&area->reserved_bytes, &reserved, reserved + taken, 0, __ATOMIC_SEQ_CST,
					__ATOMIC_RELAXED))
	{
	  /* another lane was faster */
	  workmem_unreserve (taken);
	  continue;
	}
      if (reserved + taken < want_bytes && reserved + taken < goal)
	{
	  /* nothing is left: the operator spills. Read again: another lane may have been given more since. */
	  size_t left = MAX (__atomic_load_n (&area->reserved_bytes, __ATOMIC_ACQUIRE), area->floor_bytes);
	  while (cur > left
		 && !__atomic_compare_exchange_n (&area->grant_bytes, &cur, left, 1, __ATOMIC_SEQ_CST,
						  __ATOMIC_RELAXED))
	    {
	      ;
	    }
	  cur = MIN (cur, left);
	}
      /* One lane may lower the grant while another reserves: each looks at the other's value after it has written its own,
       * so that no reservation stays above the grant. */
      (void) workmem_area_lower_grant (area, __atomic_load_n (&area->grant_bytes, __ATOMIC_SEQ_CST));
      break;
    }
  return cur;
}

/*
 * workmem_area_get_fresh_grant () - the grant a new work area would have in the place of this one, which is growing
 *   return: bytes
 *   area(in): the work area
 *
 * Note: Nothing is reserved: workmem_area_acquire () may give less when others take it first.
 */
size_t
workmem_area_get_fresh_grant (const workmem_area_t * area)
{
  size_t target = workmem_get_reservable_bytes ();
  if (!area->counted || target == 0	/* MANUAL */
      || !__atomic_load_n (&g_wm_cfg.initialized, __ATOMIC_ACQUIRE))
    {
      return area->op_max_bytes;
    }
  int64_t granted = __atomic_load_n (&g_wm_grant.granted_bytes, __ATOMIC_ACQUIRE);	/* first, as in workmem_reserve () */
  int64_t untunable = workmem_get_non_workarea_untunable_bytes ();
  int64_t committed = untunable + granted - (int64_t) __atomic_load_n (&area->reserved_bytes, __ATOMIC_RELAXED);
  int64_t active = __atomic_load_n (&g_wm_grant.active_workareas, __ATOMIC_RELAXED);
  size_t share = (target > (size_t) untunable) ? (target - (size_t) untunable) / (size_t) MAX (active, 1) : 0;
  size_t avail = (committed < 0) ? target : (target > (size_t) committed) ? target - (size_t) committed : 0;
  return MIN (area->op_max_bytes, MAX (MIN (share, avail), area->floor_bytes));
}

/*
 * workmem_area_finish_growth () - the operator will not grow again: what it holds is all it needs until it is released
 *
 * Note: Not with other lanes at work on the area. What it holds on a runtime heap is counted there from now on, as any
 *       memory that cannot spill; the rest stays reserved. It no longer has a share of the target.
 */
void
workmem_area_finish_growth (workmem_area_t * area)
{
  if (area == NULL || !area->registered || !area->growing)
    {
      return;
    }
  area->growing = false;
  size_t used = __atomic_load_n (&area->reported_used_bytes, __ATOMIC_ACQUIRE);
  if (area->backed_by_heap)
    {
      __atomic_fetch_sub (&g_wm_grant.heap_backed_used_bytes, (int64_t) used, __ATOMIC_RELEASE);
      used = 0;
    }
  if (!area->counted)
    {
      return;
    }
  size_t reserved = __atomic_load_n (&area->reserved_bytes, __ATOMIC_ACQUIRE);
  if (reserved > used)
    {
      __atomic_store_n (&area->reserved_bytes, used, __ATOMIC_RELEASE);
      workmem_unreserve (reserved - used);
    }
  int64_t n_after = __atomic_fetch_sub (&g_wm_grant.active_workareas, 1, __ATOMIC_SEQ_CST) - 1;
  assert (n_after >= 0);
  workmem_maybe_recompute_bound (n_after, workmem_get_non_workarea_untunable_bytes (), false);
}

bool
workmem_area_set_used (workmem_area_t * area, size_t new_used_bytes)
{
  if (area == NULL || !area->registered)
    {
      return true;
    }
  area->used_bytes = new_used_bytes;
  size_t cur_grant = __atomic_load_n (&area->grant_bytes, __ATOMIC_RELAXED);
  size_t old_reported = __atomic_load_n (&area->reported_used_bytes, __ATOMIC_RELAXED);
  int64_t delta = (int64_t) new_used_bytes - (int64_t) old_reported;
  if (__builtin_expect (delta >= WORKMEM_SET_USED_BATCH || delta <= -WORKMEM_SET_USED_BATCH
			|| (new_used_bytes == 0 && old_reported != 0) || new_used_bytes > cur_grant, 0))
    {
      __atomic_store_n (&area->reported_used_bytes, new_used_bytes, __ATOMIC_RELAXED);
      if (area->backed_by_heap)
	{
	  if (!area->growing)
	    {
	      return true;	/* counted by its heap only */
	    }
	  int64_t prev_hb = __atomic_fetch_add (&g_wm_grant.heap_backed_used_bytes, delta, __ATOMIC_RELAXED);
	  if (((uint64_t) prev_hb >> 17) != ((uint64_t) (prev_hb + delta) >> 17))
	    {
	      workmem_on_untunable_drift ();
	    }
	}
      else
	{
	  rtmem_account_add_tunable (area->account, delta);
	  rtmem_account_tunable_delta (delta);
	  if (delta > 0 || (delta < 0 && (rtmem_is_under_pressure ())))
	    {
	      rtmem_check_growth ((delta > 0) ? area->account : NULL, (delta > 0) ? (size_t) delta : 0, 0);
	    }
	}
      cur_grant = workmem_area_check_grant (area, new_used_bytes);
    }
  return (new_used_bytes <= cur_grant);
}

void
workmem_area_add_used_concurrent (workmem_area_t * area, int64_t delta_bytes)
{
  if (area == NULL || !area->registered || delta_bytes == 0)
    {
      return;
    }
  size_t old_rep = __atomic_load_n (&area->reported_used_bytes, __ATOMIC_RELAXED);
  int64_t actual_delta = 0;
  for (;;)
    {
      int64_t next = (int64_t) old_rep + delta_bytes;
      if (next < 0)
	{
	  next = 0;
	}
      size_t new_rep = (size_t) next;
      actual_delta = (int64_t) new_rep - (int64_t) old_rep;
      if (actual_delta == 0)
	{
	  return;
	}
      if (__atomic_compare_exchange_n (&area->reported_used_bytes, &old_rep, new_rep, 1,
				       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  break;
	}
    }
  if (area->backed_by_heap)
    {
      if (!area->growing)
	{
	  return;		/* counted by its heap only */
	}
      int64_t prev_hb = __atomic_fetch_add (&g_wm_grant.heap_backed_used_bytes, actual_delta, __ATOMIC_RELAXED);
      if (((uint64_t) prev_hb >> 17) != ((uint64_t) (prev_hb + actual_delta) >> 17))
	{
	  workmem_on_untunable_drift ();
	}
    }
  else
    {
      rtmem_account_add_tunable (area->account, actual_delta);
      rtmem_account_tunable_delta (actual_delta);
      if (actual_delta > 0 || (actual_delta < 0 && (rtmem_is_under_pressure ())))
	{
	  rtmem_check_growth ((actual_delta > 0) ? area->account : NULL,
			      (actual_delta > 0) ? (size_t) actual_delta : 0, 0);
	}
    }
}

bool
workmem_area_add_used (workmem_area_t * area, int64_t delta_bytes)
{
  if (area == NULL || !area->registered)
    {
      return true;
    }
  int64_t next = (int64_t) area->used_bytes + delta_bytes;
  if (next < 0)
    {
      next = 0;
    }
  return workmem_area_set_used (area, (size_t) next);
}

void
workmem_area_release (workmem_area_t * area)
{
  if (area == NULL || !area->registered)
    {
      return;
    }
  size_t rep = __atomic_load_n (&area->reported_used_bytes, __ATOMIC_ACQUIRE);
  if (rep > 0)
    {
      int64_t sub = -((int64_t) rep);
      if (area->backed_by_heap)
	{
	  if (area->growing)
	    {
	      __atomic_fetch_add (&g_wm_grant.heap_backed_used_bytes, sub, __ATOMIC_RELAXED);
	    }
	}
      else
	{
	  rtmem_account_add_tunable (area->account, sub);
	  rtmem_account_tunable_delta (sub);
	}
      __atomic_store_n (&area->reported_used_bytes, 0, __ATOMIC_RELEASE);
    }
  area->used_bytes = 0;

  if (area->counted)
    {
      int64_t n_after = __atomic_fetch_sub (&g_wm_grant.active_workareas, area->growing ? 1 : 0, __ATOMIC_SEQ_CST)
	- (area->growing ? 1 : 0);
      workmem_unreserve (__atomic_load_n (&area->reserved_bytes, __ATOMIC_ACQUIRE));
      workmem_maybe_recompute_bound ((n_after > 0) ? n_after : 0, workmem_get_non_workarea_untunable_bytes (), false);
    }

  rtmem_query_account_t *old_account = area->account;
  __atomic_store_n (&area->grant_bytes, 0, __ATOMIC_RELEASE);
  __atomic_store_n (&area->reserved_bytes, 0, __ATOMIC_RELEASE);
  area->account = NULL;
  area->counted = false;
  area->backed_by_heap = false;
  area->fixed_grant = false;
  area->registered = false;
  rtmem_account_unref (old_account);
  if (rtmem_is_under_pressure ())
    {
      rtmem_check_pressure_hook ();
    }
}

#if !defined (NDEBUG) && defined (LINUX)
#if !defined (MADV_NOHUGEPAGE)
#define MADV_NOHUGEPAGE 15	/* the headers of the build are older than the kernels it runs on */
#endif

/* whether nobody has written to the part of the buffer that is not counted yet, as the system sees it */
static bool
workmem_is_gap_untouched (const workmem_area_t * area, void *ptr)
{
  size_t page_size = (size_t) sysconf (_SC_PAGESIZE);
  unsigned char resident[1024];
  for (size_t off = area->gap_from; off < area->gap_to; off += sizeof (resident) * page_size)
    {
      size_t len = MIN (area->gap_to - off, sizeof (resident) * page_size);
      if (mincore ((char *) ptr + off, len, resident) != 0)
	{
	  return true;		/* no answer */
	}
      for (size_t i = 0; i < len / page_size; i++)
	{
	  if (resident[i] & 1)
	    {
	      return false;
	    }
	}
    }
  return true;
}

#define WORKMEM_ASSERT_GAP_UNTOUCHED(area, ptr) \
  assert (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC) || workmem_is_gap_untouched (area, ptr))
#else
#define WORKMEM_ASSERT_GAP_UNTOUCHED(area, ptr)
#endif

static void *
workmem_buf_alloc_with_gap (workmem_area_t * area, size_t size, size_t gap_from, size_t gap_to)
{
  if (size == 0)
    {
      return NULL;
    }
  void *ptr = NULL;
#if !defined (NDEBUG)
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      ptr = malloc (size);
    }
  else
#endif
    {
      ptr = rtmem_workbuf_alloc (size, gap_from, gap_to);
    }
  if (ptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  if (area != NULL && area->registered)
    {
      /* Fixed-size buffers cannot shrink after allocation, so lock grant_bytes against check_grant. */
      area->fixed_grant = true;
      if (gap_from < gap_to)
	{
	  area->gap_from = gap_from;
	  area->gap_to = gap_to;
#if !defined (NDEBUG) && defined (LINUX)
	  /* a huge page of a neighbor or of an end would reach into the gap, and the check of the gap could not tell it from
	   * a write: allow none from here on, and give back one that is there */
	  (void) madvise ((char *) ptr + gap_from, gap_to - gap_from, MADV_NOHUGEPAGE);
	  (void) madvise ((char *) ptr + gap_from, gap_to - gap_from, MADV_DONTNEED);
#endif
	}
    }
  (void) workmem_area_add_used (area, (int64_t) (size - (gap_to - gap_from)));
#if defined (SERVER_MODE) && !defined (NDEBUG)
  thread_get_thread_entry_info ()->get_alloc_tracker ().increment (cubbase::restrack_caller::get (), size,
								   "work buffer", ptr);
#endif
  if (area != NULL && area->registered && rtmem_must_refuse (area->account))
    {
      workmem_buf_free (area, ptr, size);
      rtmem_set_limit_error (ARG_FILE_LINE, size);
      return NULL;
    }
  return ptr;
}

void *
workmem_buf_alloc (workmem_area_t * area, size_t size)
{
  return workmem_buf_alloc_with_gap (area, size, 0, 0);
}

/*
 * workmem_buf_alloc_ends () - a buffer that is filled from its two ends and counted as it fills
 *
 * Note: The system gives a page when it is written first, so the size alone takes no memory. A step at each end is counted
 *       at once, and all of a buffer of two steps or less.
 */
void *
workmem_buf_alloc_ends (workmem_area_t * area, size_t size)
{
  const size_t step = WORKMEM_BUF_STEP;
  if (area == NULL || !area->registered || size <= 2U * step)
    {
      return workmem_buf_alloc_with_gap (area, size, 0, 0);
    }
  return workmem_buf_alloc_with_gap (area, size, step, (size - step) & ~(step - 1U));
}

/*
 * workmem_buf_extend () - count more of a buffer of workmem_buf_alloc_ends (), before it is written
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY when the statement has to end for the limit
 *   low_end(in): the owner writes the buffer up to this offset,
 *   high_start(in): and from this offset to its end
 */
int
workmem_buf_extend (workmem_area_t * area, void *ptr, size_t low_end, size_t high_start)
{
  const size_t step = WORKMEM_BUF_STEP;
  size_t from = MAX (area->gap_from, (low_end + step - 1U) & ~(step - 1U));
  size_t to = MIN (area->gap_to, high_start & ~(step - 1U));
  if (from >= to)
    {
      from = to = 0;
    }
  size_t taken = (area->gap_to - area->gap_from) - (to - from);
  if (taken == 0)
    {
      return NO_ERROR;
    }
  WORKMEM_ASSERT_GAP_UNTOUCHED (area, ptr);
  area->gap_from = from;
  area->gap_to = to;
#if !defined (NDEBUG)
  if (!prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
#endif
    {
      rtmem_workbuf_shrink_gap (ptr, from, to, taken);
    }
  (void) workmem_area_add_used (area, (int64_t) taken);
  if (rtmem_must_refuse (area->account))
    {
      rtmem_set_limit_error (ARG_FILE_LINE, taken);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  return NO_ERROR;
}

void
workmem_buf_free (workmem_area_t * area, void *ptr, size_t size)
{
  if (ptr == NULL)
    {
      return;
    }
  size_t gap_bytes = 0;
  if (area != NULL)
    {
      WORKMEM_ASSERT_GAP_UNTOUCHED (area, ptr);
      gap_bytes = area->gap_to - area->gap_from;
      area->gap_from = area->gap_to = 0;
    }
  (void) workmem_area_add_used (area, -((int64_t) (size - gap_bytes)));
#if !defined (NDEBUG)
#if defined (SERVER_MODE)
  thread_get_thread_entry_info ()->get_alloc_tracker ().decrement (ptr);
#endif
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      free (ptr);
    }
  else
#endif
    {
      rtmem_workbuf_free (ptr, size, gap_bytes);
    }
}

#if defined (SERVER_MODE)
#define WORKMEM_MIN_SLEEP_MSECS		10

/*
 * workmem_pay_growth_debt () - sleep for the memory the thread took while the server was near its limit
 *
 * Called where a query holds no critical section and no mutex. If it holds a page another thread may wait for, the debt
 * stays for the next place: memory is taken with a page held nearly always, and else no thread would be slowed. Up to 100 ms are slept at once; of more only 100 ms, and of over a second a second: the rest
 * waits for the next place, unless the server is no longer near its limit. The sleep is cut into short pieces, so that an
 * interrupt or a kill ends it at once.
 */
void
workmem_pay_growth_debt (THREAD_ENTRY * thread_p)
{
  int units = thread_p->growth_debt_usecs / (WORKMEM_MIN_SLEEP_MSECS * 1000);
  if ((units == 0 && !thread_p->growth_waits_scan) || !pgbuf_has_only_own_new_pages (thread_p))
    {
      return;
    }
  assert (!thread_p->get_csect_tracker ().is_any_entered ());

  if (!thread_p->check_interrupt || !logtb_is_current_active (thread_p))
    {
      thread_p->growth_debt_usecs = 0;
      thread_p->growth_waits_scan = false;
      return;
    }
  units = (units <= 10) ? units : (units <= 100) ? 10 : 100;
  thread_p->growth_debt_usecs -= units * WORKMEM_MIN_SLEEP_MSECS * 1000;
  bool is_watched = thread_p->growth_waits_scan;
  thread_p->growth_waits_scan = false;
  if (is_watched)
    {
      units = 100;		/* a second: the next scan has come by then */
    }
  int slept = 0;
  while (slept < units && !logtb_is_stop_requested (thread_p))
    {
      if (!is_watched && !rtmem_is_growth_slowed ())
	{
	  thread_p->growth_debt_usecs = 0;
	  break;
	}
      thread_sleep (WORKMEM_MIN_SLEEP_MSECS);
      slept++;
    }
  if (slept > 0)
    {
      __atomic_fetch_add (&g_wm_sleeps, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add (&g_wm_slept_msecs, (uint64_t) slept * WORKMEM_MIN_SLEEP_MSECS, __ATOMIC_RELAXED);
    }
}
#endif
