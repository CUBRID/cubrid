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
#if defined (SERVER_MODE) || defined (SA_MODE)
#include "log_prior_inflight.hpp"
#endif
#if defined (SERVER_MODE)
#include <chrono>
#include <errno.h>
#include <time.h>
#include "connection_defs.h"
#include "server_support.h"
#include "critical_section_tracker.hpp"
#include "filter_pred_cache.h"
#include "list_file.h"
#include "log_impl.h"
#include "log_manager.h"
#include "page_buffer.h"
#include "perf_monitor.h"
#include "resource_tracker.hpp"
#include "thread_daemon.hpp"
#include "thread_entry_task.hpp"
#include "thread_manager.hpp"	// for thread_sleep
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define WORKMEM_MIN_AVAIL_RAM       ((size_t) 64U * 1024U * 1024U)	/* 64 MiB safe container floor */
#define WORKMEM_MIN_TARGET_BYTES    ((size_t) 32U * 1024U * 1024U)	/* 32 MiB minimum target */
#define WORKMEM_SHARED_MIN_FREE_ROOM ((uint64_t) 64ULL * 1024ULL * 1024ULL)	/* 64 MiB shared free-room floor */
#define WORKMEM_XCACHE_MIN_BYTES    ((size_t) (4U * 1024U * 1024U))	/* matches XCACHE_MIN_POOL_LIMIT */
#define WORKMEM_POST_INIT_HANDSHAKE_HEADROOM ((size_t) (256U * 1024U))	/* connector::run() allocs after shmem_initialize() */
/* What shared_memory_limit must have above the memory of the started server. The lock table keeps what a large UPDATE
 * took, but leaves half of this: a new piece of the plan pool, an extent of its own and small growth must fit there. */
#define WORKMEM_NEW_WORK_ROOM_BYTES ((size_t) (8U * 1024U * 1024U))
#define WORKMEM_LOG_SPARE_BYTES ((size_t) (512U * 1024U))	/* LOG_PRIOR_SPARE_CHUNKS of the smallest size */
#define WORKMEM_START_DRIFT_BYTES ((size_t) (4U * 1024U * 1024U))	/* the measured memory differs from start to start */
#define WORKMEM_SET_USED_BATCH      ((int64_t) 4096)	/* flush delta to global/account atomics per 4 KiB */
#define WORKMEM_MIN_RESERVE_STEP	((size_t) 256U * 1024U)
/* A buffer that fills is counted up to so far ahead at each end. shortcut: when the system gives a huge page for a first write,
 * it takes up to 2 MB there before they are counted; make this 2 MB, on 2 MB addresses, if that ever matters. */
#define WORKMEM_BUF_STEP	((size_t) 512U * 1024U)
#define WORKMEM_BESTSPACE_STEPS	64	/* a change of the bestspaces below 1/64 of the memory there is moves no limit */
#define WORKMEM_BOUND_ROUNDS	8	/* of one maker of the bound */
#define WORKMEM_BOUND_UNTUN_DRIFT   ((int64_t) 1U * 1024U * 1024U)	/* recompute bound on 1 MiB untunable drift */

/* Read-mostly configuration (packed into one 64B cache line) */
struct alignas (64) wm_config_line
{
  size_t target_bytes;
  size_t reservable_bytes;	/* of the target, what the work areas may take in all */
  int policy;
  bool initialized;
  bool shmem_initialized;
  bool did_crash_recovery;
  int64_t bestspace_bytes;	/* what the limits have set aside for the bestspaces */
  int64_t bestspace_step;	/* the limits are computed again when these bytes have moved so far */
};

static wm_config_line g_wm_cfg = {
  256ULL * 1024ULL * 1024ULL, 256ULL * 1024ULL * 1024ULL, WORKMEM_POLICY_AUTO, false, false, false, 0, 0
};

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

static uint64_t
workmem_detect_eff_ram (void)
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
  return eff_bytes;
}

static uint64_t
workmem_detect_non_buffer_ram (uint64_t * total_out)
{
  uint64_t eff_bytes = workmem_detect_eff_ram ();
  int data_buf_pages = prm_get_integer_value (PRM_ID_PAGE_BUFFER_SIZE);
  int log_buf_pages = prm_get_integer_value (PRM_ID_LOG_BUFFER_SIZE);
  int dwb_size = prm_get_integer_value (PRM_ID_DWB_SIZE);
  uint64_t io_pg_sz = (IO_PAGESIZE > 0) ? (uint64_t) IO_PAGESIZE : 16384ULL;
  uint64_t log_pg_sz = (LOG_PAGESIZE > 0) ? (uint64_t) LOG_PAGESIZE : 16384ULL;
  uint64_t buf_bytes = ((data_buf_pages > 0) ? (uint64_t) data_buf_pages * io_pg_sz : 0ULL)
    + ((log_buf_pages > 0) ? (uint64_t) log_buf_pages * log_pg_sz : 0ULL)
    + ((dwb_size > 0) ? (uint64_t) dwb_size : 0ULL);

  if (total_out != NULL)
    {
      *total_out = eff_bytes;
    }
  return (eff_bytes > buf_bytes) ? (eff_bytes - buf_bytes) : 0ULL;
}

static size_t
workmem_measure_boot_shared_bytes (void)
{
  int64_t total = MAX (shmem_get_non_preaccounted_held_bytes (), 0);
#if !defined (CS_MODE)
  size_t pool_free = 0;
  total += (int64_t) shmem_get_pool_bytes (&pool_free);
  size_t fp_free = 0;
  total += (int64_t) shmem_get_fpcache_pool_bytes (&fp_free);
#endif
#if defined (SERVER_MODE) || defined (SA_MODE)
  /* Of the chunks of log records only the spare ones that the pool always keeps. When vacuum has old work at the start,
   * its records take some MB, which stay as free chunks for a while after the log flush. */
  size_t log_prior_free = 0;
  int64_t log_prior_bytes = (int64_t) log_prior_pool_get_bytes (log_prior_free) + (int64_t) log_prior_free;
  int64_t log_prior_kept = MIN (log_prior_bytes, (int64_t) WORKMEM_LOG_SPARE_BYTES);
  total += log_prior_kept;
#endif
#if defined (SERVER_MODE)
  int64_t held_total = shmem_get_held_bytes () - log_prior_bytes + log_prior_kept;
  if (held_total > total)
    {
      total = held_total;
    }
  total += (int64_t) WORKMEM_POST_INIT_HANDSHAKE_HEADROOM;
  total += (int64_t) MIN (xcache_get_max_memory_size (), WORKMEM_XCACHE_MIN_BYTES);
  total += (int64_t) SHMEM_DBA_RESERVE_BYTES;
  total += (int64_t) SHMEM_RV_RESERVE_BYTES;
#endif
  return (total > 0) ? (size_t) total : 0U;
}

/* Only an explicit positive shared_memory_limit is a limit. */
static bool
workmem_has_shared_limit (void)
{
  UINT64 cfg_shared_limit = prm_get_bigint_value (PRM_ID_SHARED_MEMORY_LIMIT);

  return !prm_is_default_val_used (PRM_ID_SHARED_MEMORY_LIMIT)
    && cfg_shared_limit > 0ULL && cfg_shared_limit != PRM_SHARED_MEMORY_LIMIT_UNLIMITED;
}

/*
 * workmem_compute_shared_budget () - fixed two-space split between shared_memory_limit and work memory
 */
static size_t
workmem_compute_shared_budget (uint64_t non_buf_ram, size_t min_required, size_t * shared_limit_out, bool * hard_out)
{
  UINT64 cfg_shared_limit = prm_get_bigint_value (PRM_ID_SHARED_MEMORY_LIMIT);
  bool is_hard = workmem_has_shared_limit ();	/* -1, 0, and default all use the computed soft goal */
  uint64_t plan_cap = MIN ((uint64_t) xcache_get_max_memory_size (), non_buf_ram / 2U);
  uint64_t free_room = MAX (WORKMEM_SHARED_MIN_FREE_ROOM, non_buf_ram / 20U);

  if (!is_hard)
    {
      uint64_t xcache_floor = (uint64_t) MIN (xcache_get_max_memory_size (), WORKMEM_XCACHE_MIN_BYTES);
      uint64_t soft_goal = (uint64_t) min_required + (plan_cap - MIN (plan_cap, xcache_floor)) + free_room;
      *shared_limit_out = (size_t) soft_goal;
      if (hard_out != NULL)
	{
	  *hard_out = false;
	}
      return (size_t) soft_goal;
    }
  UINT64 least_limit = (UINT64) min_required + WORKMEM_NEW_WORK_ROOM_BYTES;
  uint64_t eff_limit = (g_wm_cfg.did_crash_recovery && cfg_shared_limit < least_limit)
    ? least_limit + WORKMEM_START_DRIFT_BYTES : cfg_shared_limit;
  *shared_limit_out = (size_t) eff_limit;
  if (hard_out != NULL)
    {
      *hard_out = true;
    }
  return (size_t) eff_limit;
}

/*
 * workmem_detect_available_ram () - the memory for statements: what the buffers and the shared memory leave
 *   return: at least WORKMEM_MIN_AVAIL_RAM
 *   total(out): the RAM, or the limit of the container
 *   left(out): what is left indeed, 0 when the others take it all
 *   is_reduced(out): whether less is left than the floor, or the plan cache may take more than half of it
 *
 * Note: With shared_memory_limit, the shared memory has that much. Without it nothing holds the shared memory to an
 *	 amount, and only what is known to grow is set aside: the bestspaces as they are now, and the plan cache up to
 *	 its limit.
 */
static size_t
workmem_detect_available_ram (size_t * total, size_t * left, bool * is_reduced)
{
  uint64_t eff_bytes = 0ULL;
  uint64_t non_buf_ram = workmem_detect_non_buffer_ram (&eff_bytes);

  if (!workmem_has_shared_limit ())
    {
      int data_buf_pages = prm_get_integer_value (PRM_ID_PAGE_BUFFER_SIZE);
      int log_buf_pages = prm_get_integer_value (PRM_ID_LOG_BUFFER_SIZE);
      int64_t bestspace_bytes = MAX (cubstorage::bestspace_get_total_bytes (), 0);
      uint64_t set_aside = (uint64_t) MAX (data_buf_pages, 0) * IO_PAGESIZE
	+ (uint64_t) MAX (log_buf_pages, 0) * LOG_PAGESIZE + (uint64_t) bestspace_bytes;
      uint64_t avail = (eff_bytes > set_aside + WORKMEM_MIN_AVAIL_RAM)
	? (eff_bytes - set_aside) : WORKMEM_MIN_AVAIL_RAM;
      /* At most half for the plan cache: its limit assumes entries far larger than most plans, and a large
       * max_plan_cache_entries must not leave the statements without memory. */
      uint64_t plan_cache_bytes = (uint64_t) xcache_get_max_memory_size ();

      __atomic_store_n (&g_wm_cfg.bestspace_bytes, bestspace_bytes, __ATOMIC_RELAXED);
      *total = (size_t) eff_bytes;
      *left = (eff_bytes > set_aside + plan_cache_bytes) ? (size_t) (eff_bytes - set_aside - plan_cache_bytes) : 0U;
      *is_reduced = *left < WORKMEM_MIN_AVAIL_RAM || plan_cache_bytes > avail / 2U;
      return (size_t) MAX (avail - MIN (plan_cache_bytes, avail / 2U), WORKMEM_MIN_AVAIL_RAM);
    }

  size_t min_required = shmem_get_min_required_bytes ();
  size_t shared_limit = 0U;
  size_t shared_budget = workmem_compute_shared_budget (non_buf_ram, min_required, &shared_limit, NULL);

  *total = (size_t) eff_bytes;
  *left = (non_buf_ram > (uint64_t) shared_budget) ? (size_t) (non_buf_ram - (uint64_t) shared_budget) : 0U;
  *is_reduced = (*left < WORKMEM_MIN_AVAIL_RAM);
  return MAX (*left, WORKMEM_MIN_AVAIL_RAM);
}

static inline int64_t
workmem_get_non_workarea_untunable_bytes (void)
{
  int64_t u = workmem_get_untunable_bytes ();
  int64_t hb = __atomic_load_n (&g_wm_grant.heap_backed_used_bytes, __ATOMIC_RELAXED);
  int64_t pure_u = u - ((hb > 0) ? hb : 0);
  return (pure_u > 0) ? pure_u : 0;
}

static void
workmem_maybe_recompute_bound (int64_t active, int64_t untunable, bool force)
{
  size_t target = __atomic_load_n (&g_wm_cfg.reservable_bytes, __ATOMIC_RELAXED);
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
      if (!boundary && da * 4 < prev_a && du < drift && !workmem_is_under_pressure ())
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
      target = __atomic_load_n (&g_wm_cfg.reservable_bytes, __ATOMIC_SEQ_CST);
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
  UINT64 cfg_target = prm_get_bigint_value (PRM_ID_WORK_MEMORY_TARGET);
  UINT64 cfg_limit = prm_get_bigint_value (PRM_ID_WORK_MEMORY_LIMIT);
  int cfg_policy = prm_get_integer_value (PRM_ID_WORK_MEMORY_POLICY);
  bool limit_is_auto = prm_is_default_val_used (PRM_ID_WORK_MEMORY_LIMIT) || (cfg_limit == PRM_WORK_MEMORY_LIMIT_AUTO);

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
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_WORK_MEMORY_LIMIT_NOT_FIT, 3, limit, left, total);
      er_stack_pop ();
    }

  workmem_set_limit_bytes (limit, workmem_on_pressure);
  workmem_set_untunable_cb (workmem_on_untunable_drift);

  __atomic_store_n (&g_wm_cfg.target_bytes, target, __ATOMIC_RELEASE);
  /* A target near the limit: an area that took all of it would leave nothing for what its statement takes later, and the
   * statement would end instead of spilling a little more. The automatic target is far enough below the automatic limit. */
  size_t room = MIN (limit / 16U, (size_t) 16U * 1024U * 1024U);
  __atomic_store_n (&g_wm_cfg.reservable_bytes, (limit > 0U) ? MIN (target, limit - room) : target, __ATOMIC_RELEASE);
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
 *	 With shared_memory_limit the bestspaces are in the share of the shared memory and move nothing.
 */
void
workmem_check_bestspaces (void)
{
  int64_t moved =
    cubstorage::bestspace_get_total_bytes () - __atomic_load_n (&g_wm_cfg.bestspace_bytes, __ATOMIC_RELAXED);
  if (llabs (moved) > __atomic_load_n (&g_wm_cfg.bestspace_step, __ATOMIC_RELAXED) && !workmem_has_shared_limit ())
    {
      workmem_refresh_config ();
    }
}

/* Record that this boot ran crash recovery so shmem_initialize() never refuses startup over the limit. */
void
workmem_note_crash_recovery (void)
{
  pthread_mutex_lock (&g_wm_config_mutex);
  g_wm_cfg.did_crash_recovery = true;
  pthread_mutex_unlock (&g_wm_config_mutex);
}

/* Snapshot boot fixed shared memory once before work memory limits are computed. */
int
shmem_initialize (void)
{
  int error_code = NO_ERROR;
  pthread_mutex_lock (&g_wm_config_mutex);
  if (!g_wm_cfg.shmem_initialized)
    {
      uint64_t eff_bytes = 0ULL;
      uint64_t non_buf_ram = workmem_detect_non_buffer_ram (&eff_bytes);
      size_t min_required = workmem_measure_boot_shared_bytes ();
      size_t least_limit = min_required + WORKMEM_NEW_WORK_ROOM_BYTES;
      /* who sets the limit to the number of a message must not be refused at a later start */
      size_t named_limit = least_limit + WORKMEM_START_DRIFT_BYTES;
      size_t base_reserve = shmem_get_reserve_bytes ();
      size_t dba_reserve = 0U;
      size_t rv_reserve = 0U;
#if defined (SERVER_MODE)
      dba_reserve = SHMEM_DBA_RESERVE_BYTES;
      rv_reserve = SHMEM_RV_RESERVE_BYTES;
#endif
      size_t reserve = base_reserve + dba_reserve + rv_reserve;
      size_t fixed = (min_required > reserve) ? (min_required - reserve) : 0U;
      UINT64 cfg_shared_limit = prm_get_bigint_value (PRM_ID_SHARED_MEMORY_LIMIT);
      bool is_hard = workmem_has_shared_limit ();
      UINT64 effective_limit = cfg_shared_limit;
      size_t shared_limit = 0U;

      if (is_hard && cfg_shared_limit < (UINT64) least_limit)
	{
	  if (!g_wm_cfg.did_crash_recovery)
	    {
	      if (er_is_initialized ())
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SHARED_MEMORY_LIMIT_TOO_SMALL, 4,
			  (size_t) cfg_shared_limit, named_limit, fixed,
			  reserve + WORKMEM_NEW_WORK_ROOM_BYTES + WORKMEM_START_DRIFT_BYTES);
		}
	      error_code = ER_SHARED_MEMORY_LIMIT_TOO_SMALL;
	      pthread_mutex_unlock (&g_wm_config_mutex);
	      return error_code;
	    }
	  effective_limit = (UINT64) named_limit;
	  if (er_is_initialized ())
	    {
	      er_stack_push ();
	      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_SHARED_MEMORY_LIMIT_RAISED_FOR_RECOVERY, 2,
		      (size_t) cfg_shared_limit, named_limit);
	      er_stack_pop ();
	    }
	}

      (void) workmem_compute_shared_budget (non_buf_ram, min_required, &shared_limit, &is_hard);
      if (is_hard)
	{
	  size_t xcache_max = xcache_get_max_memory_size ();
	  size_t xcache_floor = MIN (xcache_max, WORKMEM_XCACHE_MIN_BYTES);
	  if (xcache_max > xcache_floor
	      && effective_limit < (UINT64) min_required + (UINT64) (xcache_max - xcache_floor))
	    {
	      size_t cap = xcache_floor + (size_t) (effective_limit - (UINT64) min_required);
	      if (er_is_initialized ())
		{
		  er_stack_push ();
		  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_SHARED_MEMORY_LIMIT_XCACHE_CAPPED, 3,
			  (size_t) effective_limit, cap, xcache_max);
		  er_stack_pop ();
		}
	      xcache_cap_memory_limit (cap);
	    }
	  shmem_set_reserve_bytes (reserve);
	  shmem_set_dba_reserve_bytes ((shared_limit > dba_reserve + rv_reserve) ? dba_reserve
				       : ((shared_limit > dba_reserve) ? dba_reserve : 0U));
	  shmem_set_rv_reserve_bytes ((shared_limit > dba_reserve + rv_reserve) ? rv_reserve : 0U);
	  shmem_set_budget (min_required, shared_limit, true);
	}
      else
	{
	  shmem_set_reserve_bytes (base_reserve);
	  shmem_set_dba_reserve_bytes (0U);
	  shmem_set_rv_reserve_bytes (0U);
	  shmem_set_budget (min_required, shared_limit, false);
	}
      g_wm_cfg.shmem_initialized = true;
    }
  pthread_mutex_unlock (&g_wm_config_mutex);
  return error_code;
}

void
workmem_initialize (void)
{
  (void) shmem_initialize ();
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
      _er_log_debug (ARG_FILE_LINE, "work memory was near its limit: growth slowed %llu times, %llu ms in all\n",
		     (unsigned long long) g_wm_sleeps, (unsigned long long) g_wm_slept_msecs);
    }
#if defined (SERVER_MODE)
  {
    uint64_t wait_count = 0ULL;
    uint64_t wait_usecs = 0ULL;
    shmem_get_evict_wait_stats (&wait_count, &wait_usecs);
    if (wait_count > 0ULL && er_is_initialized ())
      {
	_er_log_debug (ARG_FILE_LINE, "shared memory eviction waited %llu times, %llu ms in all\n",
		       (unsigned long long) wait_count, (unsigned long long) (wait_usecs / 1000ULL));
      }
  }
#endif
  pthread_mutex_lock (&g_wm_config_mutex);
  __atomic_store_n (&g_wm_cfg.initialized, false, __ATOMIC_RELEASE);
  workmem_set_pressure_mode (false);
  workmem_set_untunable_cb (NULL);
  workmem_set_limit_bytes (0, NULL);
  pthread_mutex_unlock (&g_wm_config_mutex);
}

#if defined (SERVER_MODE)
/* Rank-2 mutex/condvar: never held across reclaim or eviction work. */
static pthread_mutex_t g_shmem_evict_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_shmem_evict_done_cond = PTHREAD_COND_INITIALIZER;
// *INDENT-OFF*
static cubthread::daemon *g_shmem_evict_daemon = NULL;
// *INDENT-ON*
static bool g_shmem_evict_running = false;
static bool g_shmem_evict_req_a = false;
static bool g_shmem_evict_req_b = false;
static size_t g_shmem_evict_wanted_bytes = 0U;

static size_t
shmem_evictable_extra_bytes (void)
{
  return log_prior_pool_get_mapped_bytes_relaxed ();
}

static size_t
shmem_still_needed (size_t wanted, size_t margin)
{
  size_t limit = shmem_get_limit_bytes ();
  if (limit == 0U)
    {
      return 0U;
    }
  size_t withhold = shmem_get_dba_reserve_bytes () + shmem_get_rv_reserve_bytes ();
  size_t normal_ceil = (withhold > 0U && limit > withhold) ? (limit - withhold) : limit;
  int64_t held_s = shmem_get_held_bytes ();
  uint64_t held = (held_s > 0) ? (uint64_t) held_s : 0ULL;
  uint64_t target_free = (uint64_t) wanted + (uint64_t) margin;
  if (target_free < (uint64_t) wanted || held + target_free < held)
    {
      return SIZE_MAX;
    }
  uint64_t need_total = held + target_free;
  return (need_total > (uint64_t) normal_ceil) ? (size_t) (need_total - (uint64_t) normal_ceil) : 0U;
}

/* What the caches hold that an eviction round can give back: plans, filter predicates and results. */
static int64_t
shmem_get_cache_bytes (void)
{
  shmem_stat_t stats[SHMEM_ID_COUNT];
  MEMSEG_HELD_BYTES held;

  shmem_heap_get_stats (stats, SHMEM_ID_COUNT);
  memseg_get_held_bytes (&held);
  return (int64_t) (held.plan_cache + held.fpcache_pool + stats[SHMEM_ID_XCACHE_META].live_bytes
		    + stats[SHMEM_ID_FPCACHE_META].live_bytes + stats[SHMEM_ID_LIST_CACHE].live_bytes);
}

/* What the rounds without shared_memory_limit know of the last one that took from the caches. */
typedef struct shmem_soft_round
{
  int64_t freed_bytes;		/* what it took from the caches, -1: judged already */
  int64_t cache_after;		/* what they held after it */
  int64_t useless_at;		/* the memory outside the caches at the last useless round, 0: none */
  int64_t useless_cache;	/* what the caches held then, with all that the round took back in them */
} shmem_soft_round_t;

/*
 * shmem_soft_may_evict () - Whether a round without shared_memory_limit may take from the caches
 *
 *   return: false while that is known to be useless
 *   round(in/out):
 *   held_bytes(in): the shared memory in use
 *   cache_bytes(in): what the caches hold of it
 *
 * NOTE: Memory that no eviction gives back, that of released row locks for example, can keep the server over its goal for
 *	 good. A round is useless when it found little, or when half of what it took is back: those plans are in use. The
 *	 next one then waits until the memory outside the caches has changed by 1/16, or the caches hold 1/4 more than they
 *	 do when all that the useless round took is back. Plans in steady use end at that size, so only new ones pass it. If
 *	 those are in use too, one more round is useless and the size to pass goes up with them.
 */
static bool
shmem_soft_may_evict (shmem_soft_round_t * round, int64_t held_bytes, int64_t cache_bytes)
{
  int64_t other_bytes = MAX (held_bytes - cache_bytes, (int64_t) 1);

  if (round->freed_bytes >= 0)
    {
      if (round->freed_bytes < (int64_t) (1024 * 1024) || cache_bytes - round->cache_after >= round->freed_bytes / 2)
	{
	  round->useless_at = other_bytes;
	  round->useless_cache = MAX (cache_bytes, round->cache_after + round->freed_bytes);
	}
      round->freed_bytes = -1;
    }
  if (round->useless_at > 0
      && (llabs (other_bytes - round->useless_at) > round->useless_at / 16
	  || cache_bytes - round->useless_cache > MAX (round->useless_cache / 4, (int64_t) (4 * 1024 * 1024))))
    {
      round->useless_at = 0;
    }
  return round->useless_at == 0;
}

static void
shmem_evict_execute (cubthread::entry & entry_p)
{
  static shmem_soft_round_t s_goal_round = { -1, 0, 0, 0 };	/* over the goal: all caches */
  static shmem_soft_round_t s_early_round = { -1, 0, 0, 0 };	/* from 90% of it: the results only */
  static bool s_goal_crossed_logged = false;
  static uint64_t s_below_goal_since_ns = 0ULL;
  static uint64_t s_soft_next_evict_ns = 0ULL;

  shmem_set_evict_tid (shmem_self_tid ());
  bool do_a = __atomic_exchange_n (&g_shmem_evict_req_a, false, __ATOMIC_ACQ_REL);
  bool is_proactive = shmem_consume_proactive_evict ();
  bool do_b = __atomic_exchange_n (&g_shmem_evict_req_b, false, __ATOMIC_ACQ_REL) || is_proactive;
  size_t wanted = __atomic_exchange_n (&g_shmem_evict_wanted_bytes, 0U, __ATOMIC_ACQ_REL);
  bool hard = shmem_is_hard_limit ();
  size_t limit = shmem_get_limit_bytes ();
  int64_t held_now = shmem_get_held_bytes ();
  uint64_t now_ns = 0ULL;
  bool soft_over_goal = false;

  if (!hard && limit > 0U)
    {
      struct timespec ts;
      if (clock_gettime (CLOCK_MONOTONIC, &ts) == 0)
	{
	  now_ns = (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
	}
      if (held_now > (int64_t) limit)
	{
	  s_below_goal_since_ns = 0ULL;
	  if (!s_goal_crossed_logged && er_is_initialized ())
	    {
	      er_stack_push ();
	      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_SHARED_MEMORY_GOAL_EXCEEDED, 2,
		      (size_t) held_now, limit);
	      er_stack_pop ();
	      s_goal_crossed_logged = true;
	    }
	  if (now_ns < s_soft_next_evict_ns)
	    {
	      /* Stay paused while still over the soft goal so the daemon does not spin. */
	      return;
	    }
	  soft_over_goal = true;
	  do_a = true;
	}
      else
	{
	  s_soft_next_evict_ns = 0ULL;
	  if (s_goal_crossed_logged)
	    {
	      if (s_below_goal_since_ns == 0ULL)
		{
		  s_below_goal_since_ns = now_ns;
		}
	      else if (now_ns >= s_below_goal_since_ns + 60ULL * 1000000000ULL)
		{
		  s_goal_crossed_logged = false;
		  s_below_goal_since_ns = 0ULL;
		}
	    }
	}
    }

  size_t withhold = shmem_get_dba_reserve_bytes () + shmem_get_rv_reserve_bytes ();
  size_t normal_ceil = (withhold > 0U && limit > withhold) ? (limit - withhold) : limit;
  if (!do_a && limit > 0U && held_now > (int64_t) normal_ceil)
    {
      /* Refill the RV reserve promptly when async wake runs above the normal ceiling. */
      do_a = true;
    }
  size_t min_req = shmem_get_min_required_bytes ();
  size_t margin = MIN (MAX (limit / 64U, (size_t) 2U * 1024U * 1024U), (size_t) 4U * 1024U * 1024U);
  if (limit > min_req)
    {
      margin = MIN (margin, (limit - min_req) / 4U);
    }
  size_t need = 0U;
  shmem_soft_round_t *soft_round = NULL;
  int64_t cache_before = 0;
  bool may_evict = true;
  bool evicts = false;

  if (!hard && (do_a || do_b))
    {
      soft_round = soft_over_goal ? &s_goal_round : &s_early_round;
      cache_before = shmem_get_cache_bytes ();
      may_evict = shmem_soft_may_evict (soft_round, held_now, cache_before);
    }

  if (hard && (do_a || do_b))
    {
      /* The records that no commit has flushed yet, those of the vacuum for example, keep up to log_buffer_size. The
       * next round takes their chunks. */
      log_wakeup_log_flush_daemon ();
    }

  if (do_a)
    {
      /* Tier 2a: finite single pass, strictly non-blocking on rank-1 locks. */
      log_prior_pool_trim_trylock ();
      shmem_trim_tier1 ();
      need = may_evict ? shmem_still_needed (wanted, margin) : 0U;
      evicts = need > 0U;
      if (need > 0U)
	{
	  (void) xcache_evict_clones_trylock (&entry_p, need);
	  shmem_trim_tier1 ();
	  need = shmem_still_needed (wanted, margin);
	}
      if (need > 0U)
	{
	  (void) fpcache_evict_trylock (&entry_p, need);
	  shmem_trim_tier1 ();
	  need = shmem_still_needed (wanted, margin);
	}
      if (need > 0U)
	{
	  (void) xcache_evict_no_list_trylock (&entry_p, need);
	  shmem_trim_tier1 ();
	  need = shmem_still_needed (wanted, margin);
	}

      if (hard)
	{
	  pthread_mutex_lock (&g_shmem_evict_mutex);
	  (void) shmem_finish_evict_round_a ();
	  pthread_cond_broadcast (&g_shmem_evict_done_cond);
	  pthread_mutex_unlock (&g_shmem_evict_mutex);
	}
      else
	{
	  (void) shmem_finish_evict_round_a ();
	}
    }

  size_t target_b = 0U;
  if (need > 0U)
    {
      do_b = true;
      target_b = need;
    }
  else if (do_b && may_evict && limit > 0U)
    {
      size_t proactive_margin = limit - (limit / 20U) * 17U;
      target_b = MIN (shmem_still_needed (0U, proactive_margin), (size_t) 4U * 1024U * 1024U);
    }

  if (do_b && target_b > 0U)
    {
      /* Tier 2b: runs after evict_gen_a broadcast (or proactively at 90%). */
      evicts = true;
      (void) qfile_evict_list_cache_trylock (&entry_p, target_b);
      shmem_trim_tier1 ();
    }

  if (soft_round != NULL && evicts)
    {
      soft_round->cache_after = shmem_get_cache_bytes ();
      soft_round->freed_bytes = MAX (cache_before - soft_round->cache_after, (int64_t) 0);
    }

  if (soft_over_goal && now_ns > 0ULL)
    {
      int64_t held_after = shmem_get_held_bytes ();
      uint64_t pause_ns = (held_after > (int64_t) limit && (held_now - held_after) < (int64_t) (1024U * 1024U))
	? (5ULL * 1000000000ULL) : (1ULL * 1000000000ULL);
      s_soft_next_evict_ns = now_ns + pause_ns;
    }
}

static bool
shmem_wake_evict (bool urgent, uint64_t seen_gen, size_t wanted_bytes)
{
  if (!__atomic_load_n (&g_shmem_evict_running, __ATOMIC_ACQUIRE))
    {
      return false;
    }
  if (!urgent)
    {
      if (wanted_bytes > 0U)
	{
	  size_t cur_want = __atomic_load_n (&g_shmem_evict_wanted_bytes, __ATOMIC_RELAXED);
	  while (wanted_bytes > cur_want
		 && !__atomic_compare_exchange_n (&g_shmem_evict_wanted_bytes, &cur_want, wanted_bytes,
						  true, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
	    {
	    }
	}
      __atomic_store_n (&g_shmem_evict_req_b, true, __ATOMIC_RELEASE);
      if (pthread_mutex_trylock (&g_shmem_evict_mutex) == 0)
	{
	  if (g_shmem_evict_running && g_shmem_evict_daemon != NULL)
	    {
	      g_shmem_evict_daemon->wakeup ();
	    }
	  pthread_mutex_unlock (&g_shmem_evict_mutex);
	}
      return true;
    }

  size_t cur_want = __atomic_load_n (&g_shmem_evict_wanted_bytes, __ATOMIC_RELAXED);
  while (wanted_bytes > cur_want
	 && !__atomic_compare_exchange_n (&g_shmem_evict_wanted_bytes, &cur_want, wanted_bytes,
					  true, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
    {
    }
  __atomic_store_n (&g_shmem_evict_req_a, true, __ATOMIC_RELEASE);
  pthread_mutex_lock (&g_shmem_evict_mutex);
  if (!g_shmem_evict_running)
    {
      pthread_mutex_unlock (&g_shmem_evict_mutex);
      return false;
    }
  if (g_shmem_evict_daemon != NULL)
    {
      g_shmem_evict_daemon->wakeup ();
    }
  struct timespec ts;
  (void) clock_gettime (CLOCK_REALTIME, &ts);
  ts.tv_nsec += 100000000L;	/* 100 ms safety timeout */
  if (ts.tv_nsec >= 1000000000L)
    {
      ts.tv_sec += 1;
      ts.tv_nsec -= 1000000000L;
    }
  bool waited = false;
  struct timespec wait_start = { 0, 0 };
  struct timespec wait_end = { 0, 0 };
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  bool track_perf = (thread_p != NULL && !thread_p->is_cleared ());
  PERF_UTIME_TRACKER wait_track = PERF_UTIME_TRACKER_INITIALIZER;
  while (g_shmem_evict_running && shmem_get_evict_gen_a () == seen_gen)
    {
      if (!waited)
	{
	  waited = true;
	  (void) clock_gettime (CLOCK_MONOTONIC, &wait_start);
	  if (track_perf)
	    {
	      PERF_UTIME_TRACKER_START (thread_p, &wait_track);
	    }
	}
      int rc = pthread_cond_timedwait (&g_shmem_evict_done_cond, &g_shmem_evict_mutex, &ts);
      if (rc == ETIMEDOUT)
	{
	  break;
	}
    }
  if (waited)
    {
      (void) clock_gettime (CLOCK_MONOTONIC, &wait_end);
      if (track_perf)
	{
	  PERF_UTIME_TRACKER_TIME (thread_p, &wait_track, PSTAT_SHMEM_EVICT_WAIT);
	}
      int64_t sec_diff = (int64_t) (wait_end.tv_sec - wait_start.tv_sec);
      int64_t nsec_diff = (int64_t) (wait_end.tv_nsec - wait_start.tv_nsec);
      int64_t total_us = sec_diff * 1000000LL + nsec_diff / 1000LL;
      shmem_record_evict_wait ((total_us > 0) ? (uint64_t) total_us : 0ULL);
    }
  pthread_mutex_unlock (&g_shmem_evict_mutex);
  return true;
}

REGISTER_DAEMON (shmem_evict);

void
shmem_evict_start (void)
{
  if (g_shmem_evict_daemon != NULL)
    {
      return;
    }
// *INDENT-OFF*
  /* a wakeup is dropped while the daemon works, so it looks at the requests again before it sleeps */
  cubthread::looper looper ([] (bool &is_timed_wait, cubthread::delta_time &period)
  {
    is_timed_wait = true;
    period = std::chrono::seconds (1);
  },
  [] ()
  {
    return __atomic_load_n (&g_shmem_evict_req_a, __ATOMIC_ACQUIRE)
	   || __atomic_load_n (&g_shmem_evict_req_b, __ATOMIC_ACQUIRE);
  });
  cubthread::entry_callable_task *task =
    cubmem::alloc_new<cubthread::entry_callable_task> (shmem_heap_id_unlimited (SHMEM_ID_BOOT_CONFIG),
						       [] (cubthread::entry &entry_p)
  {
    shmem_evict_execute (entry_p);
  });
// *INDENT-ON*
  if (task == NULL)
    {
      return;
    }
  cubthread::daemon * d = cubthread::get_manager ()->create_daemon (looper, task, "shmem-evict");
  pthread_mutex_lock (&g_shmem_evict_mutex);
  g_shmem_evict_daemon = d;
  __atomic_store_n (&g_shmem_evict_running, (d != NULL), __ATOMIC_RELEASE);
  pthread_mutex_unlock (&g_shmem_evict_mutex);
  if (d != NULL)
    {
      shmem_set_evictable_cb (shmem_evictable_extra_bytes);
      shmem_set_evict_cb (shmem_wake_evict);
    }
}

void
shmem_evict_stop (void)
{
  shmem_set_evict_cb (NULL);
  shmem_set_evictable_cb (NULL);
  pthread_mutex_lock (&g_shmem_evict_mutex);
  __atomic_store_n (&g_shmem_evict_running, false, __ATOMIC_RELEASE);
  cubthread::daemon * d = g_shmem_evict_daemon;
  g_shmem_evict_daemon = NULL;
  pthread_cond_broadcast (&g_shmem_evict_done_cond);
  pthread_mutex_unlock (&g_shmem_evict_mutex);
  if (d != NULL)
    {
      cubthread::get_manager ()->destroy_daemon (d);
    }
  shmem_set_evict_tid (0ULL);
}
#endif /* SERVER_MODE */

workmem_policy_t
workmem_get_policy (void)
{
  return (workmem_policy_t) __atomic_load_n (&g_wm_cfg.policy, __ATOMIC_RELAXED);
}

size_t
workmem_get_target_bytes (void)
{
  return __atomic_load_n (&g_wm_cfg.target_bytes, __ATOMIC_ACQUIRE);
}

/* The bytes the work areas may reserve in all. 0 with MANUAL: each area gets the size of its parameter, whatever the others
 * hold. What it uses counts toward the hard limit all the same: near it growth is slowed, over it a statement ends. */
static inline size_t
workmem_get_reservable_bytes (void)
{
  return (workmem_get_policy () == WORKMEM_POLICY_MANUAL) ? 0U
    : __atomic_load_n (&g_wm_cfg.reservable_bytes, __ATOMIC_RELAXED);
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
		      size_t floor_bytes, size_t op_max_bytes, workmem_query_account_t * account)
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
  workmem_account_ref (account);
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
	  workmem_account_add_tunable (area->account, delta);
	  workmem_account_tunable_delta (delta);
	  if (delta > 0 || (delta < 0 && (workmem_is_under_pressure ())))
	    {
	      workmem_check_growth ((delta > 0) ? area->account : NULL, (delta > 0) ? (size_t) delta : 0, 0);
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
      workmem_account_add_tunable (area->account, actual_delta);
      workmem_account_tunable_delta (actual_delta);
      if (actual_delta > 0 || (actual_delta < 0 && (workmem_is_under_pressure ())))
	{
	  workmem_check_growth ((actual_delta > 0) ? area->account : NULL,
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
	  workmem_account_add_tunable (area->account, sub);
	  workmem_account_tunable_delta (sub);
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

  workmem_query_account_t *old_account = area->account;
  __atomic_store_n (&area->grant_bytes, 0, __ATOMIC_RELEASE);
  __atomic_store_n (&area->reserved_bytes, 0, __ATOMIC_RELEASE);
  area->account = NULL;
  area->counted = false;
  area->backed_by_heap = false;
  area->fixed_grant = false;
  area->registered = false;
  workmem_account_unref (old_account);
  if (workmem_is_under_pressure ())
    {
      workmem_check_pressure_hook ();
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
      ptr = cub_sys_malloc (size, "workbuf sys passthrough");
    }
  else
#endif
    {
      ptr = workmem_workbuf_alloc (size, gap_from, gap_to);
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
  if (area != NULL && area->registered && workmem_must_refuse (area->account))
    {
      workmem_buf_free (area, ptr, size);
      workmem_set_limit_error (ARG_FILE_LINE, size);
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
      workmem_workbuf_shrink_gap (ptr, from, to, taken);
    }
  (void) workmem_area_add_used (area, (int64_t) taken);
  if (workmem_must_refuse (area->account))
    {
      workmem_set_limit_error (ARG_FILE_LINE, taken);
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
      cub_sys_free (ptr, "workbuf sys passthrough");
    }
  else
#endif
    {
      workmem_workbuf_free (ptr, size, gap_bytes);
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
      if (!is_watched && !workmem_is_growth_slowed ())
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
