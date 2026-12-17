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
 * work_memory.c - Decoupled global work memory manager
 */

#include "config.h"

#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined (WINDOWS)
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "work_memory.h"
#include "runtime_memory.h"
#include "system_parameter.h"
#include "storage_common.h"
#include "error_manager.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define WORKMEM_MIN_AVAIL_RAM       ((size_t) 64U * 1024U * 1024U)	/* 64 MiB safe container floor */
#define WORKMEM_MIN_TARGET_BYTES    ((size_t) 32U * 1024U * 1024U)	/* 32 MiB minimum target */
#define WORKMEM_DEFAULT_LIMIT_FLOOR ((size_t) 2ULL * 1024ULL * 1024ULL * 1024ULL)	/* 2 GiB */
#define WORKMEM_MIN_AREA_FLOOR      ((size_t) 256U * 1024U)	/* 256 KiB floor */
#define WORKMEM_MAX_OP_BOUND        ((size_t) 1ULL << 40)

/* ==========================================================================
 * Global Work Memory State (64B cache-line isolated to prevent false sharing)
 * Note: non-zero-initialized statics go in .data and zero-initialized in .bss,
 * so each domain's first symbol in its section carries alignas (64).
 * ========================================================================== */

/* Read-mostly config (.data) */
alignas (64)
     static size_t g_wm_target_bytes = 256ULL * 1024ULL * 1024ULL;
alignas (64)
     static size_t g_wm_limit_bytes = 512ULL * 1024ULL * 1024ULL;

/* Hot atomic bound updated on workarea acquire/release (.data) */
alignas (64)
     static size_t g_wm_global_bound = 256ULL * 1024ULL * 1024ULL;

/* Read-mostly config (.bss) */
alignas (64)
     static bool g_wm_initialized = false;
alignas (64)
     static size_t g_wm_avail_ram = 0;
alignas (64)
     static int g_wm_policy = WORKMEM_POLICY_AUTO;

/* Workarea lock domain (.bss) */
alignas (64)
     static pthread_mutex_t g_wm_lock = PTHREAD_MUTEX_INITIALIZER;
alignas (64)
     static int64_t g_wm_granted_bytes = 0;
alignas (64)
     static int64_t g_wm_active_workareas = 0;

/* Account list lock domain (.bss) */
alignas (64)
     static pthread_mutex_t g_wm_accounts_lock = PTHREAD_MUTEX_INITIALIZER;
alignas (64)
     static workmem_query_account_t *g_wm_accounts_head = NULL;

/* Cold pressure/abort diagnostic counters (.bss) */
alignas (64)
     static uint64_t g_wm_reclaim_triggers = 0;
alignas (64)
     static uint64_t g_wm_abort_triggers = 0;
alignas (64)
     static uint64_t g_wm_abort_cancellations = 0;

/* ==========================================================================
 * cgroup-aware Available RAM Detection (Linux cgroup v2 & v1 hierarchy walk)
 * ========================================================================== */

#if !defined (WINDOWS)
     static bool workmem_read_u64_file (const char *path, uint64_t * out_val)
{
  FILE *fp = fopen (path, "r");
  if (fp == NULL)
    {
      return false;
    }
  char buf[64];
  bool ok = false;
  if (fgets (buf, sizeof (buf), fp) != NULL)
    {
      if (strncmp (buf, "max", 3) != 0)
	{
	  char *endp = NULL;
	  unsigned long long v = strtoull (buf, &endp, 10);
	  if (endp != buf && v > 0)
	    {
	      *out_val = (uint64_t) v;
	      ok = true;
	    }
	}
    }
  fclose (fp);
  return ok;
}

static uint64_t
workmem_walk_cgroup_min (const char *mount_root, const char *rel_path, const char *limit_file, uint64_t host_bytes)
{
  uint64_t min_limit = host_bytes;
  char path[512];
  char cur_rel[384];

  if (rel_path == NULL || rel_path[0] == '\0')
    {
      cur_rel[0] = '\0';
    }
  else
    {
      snprintf (cur_rel, sizeof (cur_rel), "%s", rel_path);
    }

  for (;;)
    {
      if (cur_rel[0] == '\0' || strcmp (cur_rel, "/") == 0)
	{
	  snprintf (path, sizeof (path), "%s/%s", mount_root, limit_file);
	}
      else
	{
	  snprintf (path, sizeof (path), "%s%s/%s", mount_root, cur_rel, limit_file);
	}

      uint64_t val = 0;
      if (workmem_read_u64_file (path, &val) && val < min_limit)
	{
	  min_limit = val;
	}

      if (cur_rel[0] == '\0' || strcmp (cur_rel, "/") == 0)
	{
	  break;
	}
      char *slash = strrchr (cur_rel, '/');
      if (slash == NULL || slash == cur_rel)
	{
	  cur_rel[0] = '\0';
	}
      else
	{
	  *slash = '\0';
	}
    }
  return min_limit;
}

static uint64_t
workmem_detect_cgroup_limit (uint64_t host_bytes)
{
  uint64_t limit = host_bytes;
  FILE *fp = fopen ("/proc/self/cgroup", "r");
  if (fp == NULL)
    {
      return limit;
    }

  char line[512];
  while (fgets (line, sizeof (line), fp) != NULL)
    {
      size_t len = strlen (line);
      while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
	{
	  line[--len] = '\0';
	}
      /* cgroup v2: "0::<rel_path>" */
      if (strncmp (line, "0::", 3) == 0)
	{
	  uint64_t v2 = workmem_walk_cgroup_min ("/sys/fs/cgroup", line + 3, "memory.max", limit);
	  if (v2 < limit)
	    {
	      limit = v2;
	    }
	}
      else
	{
	  /* cgroup v1: "<id>:<controllers>:<rel_path>" */
	  char *c1 = strchr (line, ':');
	  char *c2 = (c1 != NULL) ? strchr (c1 + 1, ':') : NULL;
	  if (c1 != NULL && c2 != NULL)
	    {
	      *c2 = '\0';
	      if (strstr (c1 + 1, "memory") != NULL)
		{
		  uint64_t v1 =
		    workmem_walk_cgroup_min ("/sys/fs/cgroup/memory", c2 + 1, "memory.limit_in_bytes", limit);
		  if (v1 < limit)
		    {
		      limit = v1;
		    }
		}
	    }
	}
    }
  fclose (fp);
  return limit;
}
#endif /* !WINDOWS */

size_t
workmem_detect_available_ram (void)
{
  uint64_t host_bytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
#if !defined (WINDOWS)
  long pages = sysconf (_SC_PHYS_PAGES);
  long page_sz = sysconf (_SC_PAGESIZE);
  if (pages > 0 && page_sz > 0)
    {
      host_bytes = (uint64_t) pages *(uint64_t) page_sz;
    }
  uint64_t eff_bytes = workmem_detect_cgroup_limit (host_bytes);
#else
  uint64_t eff_bytes = host_bytes;
#endif

  /* Subtract configured shared buffer pools so runtime memory budget reflects available RAM.
   * PRM_ID_PAGE_BUFFER_SIZE and PRM_ID_LOG_BUFFER_SIZE store page counts (PRM_INTEGER). */
  int data_buf_pages = prm_get_integer_value (PRM_ID_PAGE_BUFFER_SIZE);
  int log_buf_pages = prm_get_integer_value (PRM_ID_LOG_BUFFER_SIZE);
  uint64_t io_pg_sz = (IO_PAGESIZE > 0) ? (uint64_t) IO_PAGESIZE : 16384ULL;
  uint64_t log_pg_sz = (LOG_PAGESIZE > 0) ? (uint64_t) LOG_PAGESIZE : 16384ULL;
  uint64_t shared_bytes = ((data_buf_pages > 0) ? (uint64_t) data_buf_pages * io_pg_sz : 0ULL)
    + ((log_buf_pages > 0) ? (uint64_t) log_buf_pages * log_pg_sz : 0ULL);
  uint64_t avail = (eff_bytes > shared_bytes + WORKMEM_MIN_AVAIL_RAM)
    ? (eff_bytes - shared_bytes) : WORKMEM_MIN_AVAIL_RAM;
  return (size_t) avail;
}

/* ==========================================================================
 * Config Computation & Bound Maintenance
 * ========================================================================== */

static void
workmem_recompute_bound_locked (void)
{
  size_t target = __atomic_load_n (&g_wm_target_bytes, __ATOMIC_RELAXED);
  int64_t untunable = rtmem_get_untunable_bytes ();
  size_t auto_target = (target > (size_t) untunable) ? (target - (size_t) untunable) : 0;
  int64_t nactive = (g_wm_active_workareas > 0) ? g_wm_active_workareas : 1;
  size_t bound = (auto_target > 0) ? (auto_target / (size_t) nactive) : 0;
  __atomic_store_n (&g_wm_global_bound, bound, __ATOMIC_RELEASE);
}

void
workmem_refresh_config (void)
{
  size_t avail = workmem_detect_available_ram ();
  INT64 cfg_target = prm_get_bigint_value (PRM_ID_RUNTIME_MEMORY_TARGET);
  INT64 cfg_limit = prm_get_bigint_value (PRM_ID_RUNTIME_MEMORY_LIMIT);
  int cfg_policy = prm_get_integer_value (PRM_ID_WORK_MEMORY_POLICY);

  size_t target = 0;
  if (cfg_target > 0)
    {
      target = (size_t) cfg_target;
    }
  else
    {
      /* Default 0 = auto: 50% of cgroup-aware available RAM, floored at 32 MiB */
      target = avail / 2U;
      if (target < WORKMEM_MIN_TARGET_BYTES)
	{
	  target = WORKMEM_MIN_TARGET_BYTES;
	}
    }

  size_t limit = 0;
  if (cfg_limit > 0)
    {
      limit = (size_t) cfg_limit;
    }
  else
    {
      /* Default 0 = auto: max(2 GiB, 80% available RAM), >= target (decoupled from 2 * target
       * so lowering runtime_memory_target does not prematurely abort large untunable values). */
      size_t cap80 = (avail / 5U) * 4U;
      limit = (cap80 > WORKMEM_DEFAULT_LIMIT_FLOOR) ? cap80 : WORKMEM_DEFAULT_LIMIT_FLOOR;
      if (limit < target)
	{
	  limit = target;
	}
    }
  if (limit < target)
    {
      limit = target;
    }

  /* Q6=C adaptive thread freeable pool cap: min(5 MiB, target / (4 * max_threads)), min 1 MiB */
  int max_threads = prm_get_integer_value (PRM_ID_CSS_MAX_CLIENTS);
  if (max_threads < 16)
    {
      max_threads = 16;
    }
  size_t adaptive_cap = target / (4U * (size_t) max_threads);
  rtmem_set_retain_cap (adaptive_cap);

  pthread_mutex_lock (&g_wm_lock);
  g_wm_avail_ram = avail;
  __atomic_store_n (&g_wm_target_bytes, target, __ATOMIC_RELEASE);
  __atomic_store_n (&g_wm_limit_bytes, limit, __ATOMIC_RELEASE);
  __atomic_store_n (&g_wm_policy,
		    (cfg_policy == WORKMEM_POLICY_MANUAL) ? WORKMEM_POLICY_MANUAL : WORKMEM_POLICY_AUTO,
		    __ATOMIC_RELEASE);
  workmem_recompute_bound_locked ();
  pthread_mutex_unlock (&g_wm_lock);
}

void
workmem_initialize (void)
{
  rtmem_global_init ();
  workmem_refresh_config ();
  __atomic_store_n (&g_wm_initialized, true, __ATOMIC_RELEASE);
}

void
workmem_finalize (void)
{
  __atomic_store_n (&g_wm_initialized, false, __ATOMIC_RELEASE);
  rtmem_set_pressure_mode (false);
  rtmem_global_finalize ();
}

size_t
workmem_get_target_bytes (void)
{
  return __atomic_load_n (&g_wm_target_bytes, __ATOMIC_ACQUIRE);
}

size_t
workmem_get_limit_bytes (void)
{
  return __atomic_load_n (&g_wm_limit_bytes, __ATOMIC_ACQUIRE);
}

workmem_policy_t
workmem_get_policy (void)
{
  return (workmem_policy_t) __atomic_load_n (&g_wm_policy, __ATOMIC_ACQUIRE);
}

size_t
workmem_get_global_bound (void)
{
  return __atomic_load_n (&g_wm_global_bound, __ATOMIC_ACQUIRE);
}

void
workmem_get_global_stats (workmem_global_stats_t * out_stats)
{
  if (out_stats == NULL)
    {
      return;
    }
  pthread_mutex_lock (&g_wm_lock);
  out_stats->available_ram_bytes = g_wm_avail_ram;
  out_stats->target_bytes = g_wm_target_bytes;
  out_stats->limit_bytes = g_wm_limit_bytes;
  out_stats->policy = (workmem_policy_t) g_wm_policy;
  out_stats->global_bound_bytes = g_wm_global_bound;
  out_stats->granted_bytes = g_wm_granted_bytes;
  out_stats->active_workareas = g_wm_active_workareas;
  out_stats->reclaim_triggers = __atomic_load_n (&g_wm_reclaim_triggers, __ATOMIC_RELAXED);
  out_stats->abort_triggers = __atomic_load_n (&g_wm_abort_triggers, __ATOMIC_RELAXED);
  out_stats->abort_cancellations = __atomic_load_n (&g_wm_abort_cancellations, __ATOMIC_RELAXED);
  pthread_mutex_unlock (&g_wm_lock);
}

/* ==========================================================================
 * Query Account Lifecycle (Combined Coordinator + Parallel Workers)
 * ========================================================================== */

void
workmem_account_init (workmem_query_account_t * acc, int tran_index)
{
  if (acc == NULL)
    {
      return;
    }
  memset (acc, 0, sizeof (workmem_query_account_t));
  acc->tran_index = tran_index;
  acc->active = 1;
  acc->refcount = 1;

  pthread_mutex_lock (&g_wm_accounts_lock);
  acc->prev = NULL;
  acc->next = g_wm_accounts_head;
  if (g_wm_accounts_head != NULL)
    {
      g_wm_accounts_head->prev = acc;
    }
  g_wm_accounts_head = acc;
  pthread_mutex_unlock (&g_wm_accounts_lock);
}

void
workmem_account_ref (workmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint32_t prev = __atomic_fetch_add (&acc->refcount, 1U, __ATOMIC_RELAXED);
      assert (prev > 0U);
      (void) prev;
    }
}

void
workmem_account_unref (workmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint32_t prev = __atomic_fetch_sub (&acc->refcount, 1U, __ATOMIC_ACQ_REL);
      assert (prev > 0U);
      if (prev == 1U)
	{
	  assert (__atomic_load_n (&acc->active, __ATOMIC_ACQUIRE) == 0U);
	  assert (acc->prev == NULL && acc->next == NULL);
	  free (acc);
	}
    }
}

void
workmem_account_destroy (workmem_query_account_t * acc)
{
  if (acc == NULL || __atomic_exchange_n (&acc->active, 0U, __ATOMIC_ACQ_REL) == 0U)
    {
      return;
    }

  pthread_mutex_lock (&g_wm_accounts_lock);
  if (acc->prev != NULL)
    {
      acc->prev->next = acc->next;
    }
  else
    {
      g_wm_accounts_head = acc->next;
    }
  if (acc->next != NULL)
    {
      acc->next->prev = acc->prev;
    }
  acc->prev = NULL;
  acc->next = NULL;
  pthread_mutex_unlock (&g_wm_accounts_lock);

  workmem_account_unref (acc);
}

void
workmem_account_add_untunable (workmem_query_account_t * acc, int64_t delta_bytes)
{
  if (acc != NULL && delta_bytes != 0)
    {
      __atomic_fetch_add (&acc->untunable_bytes, delta_bytes, __ATOMIC_RELAXED);
    }
}

void
workmem_account_add_tunable (workmem_query_account_t * acc, int64_t delta_bytes)
{
  if (acc != NULL && delta_bytes != 0)
    {
      __atomic_fetch_add (&acc->tunable_bytes, delta_bytes, __ATOMIC_RELAXED);
    }
}

bool
workmem_account_is_aborted (const workmem_query_account_t * acc)
{
  return (acc != NULL) && (__atomic_load_n (&acc->abort_req, __ATOMIC_ACQUIRE) != 0);
}

int64_t
workmem_account_get_untunable (const workmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return 0;
    }
  int64_t v = __atomic_load_n (&acc->untunable_bytes, __ATOMIC_RELAXED);
  return (v > 0) ? v : 0;
}

/* ==========================================================================
 * Workarea Pre-Reservation, Pull Shrink, and Accounting
 * ========================================================================== */

size_t
workmem_area_acquire (workmem_area_t * area, workmem_op_kind_t op_kind,
		      size_t floor_bytes, size_t op_max_bytes, workmem_query_account_t * account)
{
  if (area == NULL)
    {
      return op_max_bytes;
    }
  memset (area, 0, sizeof (workmem_area_t));
  if (op_max_bytes < floor_bytes)
    {
      floor_bytes = op_max_bytes;
    }

  area->op_kind = op_kind;
  area->floor_bytes = floor_bytes;
  area->op_max_bytes = op_max_bytes;
  workmem_account_ref (account);
  area->account = account;
  area->registered = true;

  if (!__atomic_load_n (&g_wm_initialized, __ATOMIC_ACQUIRE) || workmem_get_policy () == WORKMEM_POLICY_MANUAL)
    {
      area->grant_bytes = op_max_bytes;
      return op_max_bytes;
    }

  pthread_mutex_lock (&g_wm_lock);
  int64_t n_new = g_wm_active_workareas + 1;
  size_t target = g_wm_target_bytes;
  int64_t untunable = rtmem_get_untunable_bytes ();
  size_t auto_target = (target > (size_t) untunable) ? (target - (size_t) untunable) : 0;
  size_t b = (auto_target > 0) ? (auto_target / (size_t) n_new) : floor_bytes;
  if (b < floor_bytes)
    {
      b = floor_bytes;
    }
  if (b > op_max_bytes)
    {
      b = op_max_bytes;
    }

  /* Pre-reservation against g_wm_granted_bytes (matches RuntimeMemManager.tla C2_GrantBounded) */
  int64_t committed = untunable + g_wm_granted_bytes;
  size_t avail = (committed >= 0 && target > (size_t) committed) ? (target - (size_t) committed) : 0;
  size_t grant = 0;
  if (avail >= b)
    {
      grant = b;
    }
  else
    {
      size_t min_ba = (b < avail) ? b : avail;
      grant = (min_ba > floor_bytes) ? min_ba : floor_bytes;
    }

  g_wm_active_workareas = n_new;
  g_wm_granted_bytes += (int64_t) grant;
  workmem_recompute_bound_locked ();
  pthread_mutex_unlock (&g_wm_lock);

  area->grant_bytes = grant;
  area->counted_in_auto = true;
  return grant;
}

size_t
workmem_area_check_grant (workmem_area_t * area)
{
  if (area == NULL || !area->registered)
    {
      return 0;
    }
  if (!area->counted_in_auto || !__atomic_load_n (&g_wm_initialized, __ATOMIC_ACQUIRE)
      || workmem_get_policy () == WORKMEM_POLICY_MANUAL)
    {
      return area->grant_bytes;
    }

  /* Lock-free fast path: 1 relaxed atomic load of g_wm_global_bound */
  size_t b = __atomic_load_n (&g_wm_global_bound, __ATOMIC_RELAXED);
  if (__builtin_expect (area->grant_bytes <= b, 1))
    {
      return area->grant_bytes;
    }

  size_t new_grant = (b < area->floor_bytes) ? area->floor_bytes : b;
  if (new_grant > area->op_max_bytes)
    {
      new_grant = area->op_max_bytes;
    }
  if (new_grant < area->grant_bytes)
    {
      size_t release_delta = area->grant_bytes - new_grant;
      area->grant_bytes = new_grant;
      pthread_mutex_lock (&g_wm_lock);
      g_wm_granted_bytes -= (int64_t) release_delta;
      if (g_wm_granted_bytes < 0)
	{
	  g_wm_granted_bytes = 0;
	}
      pthread_mutex_unlock (&g_wm_lock);
    }
  return area->grant_bytes;
}

bool
workmem_area_set_used (workmem_area_t * area, size_t new_used_bytes)
{
  if (area == NULL || !area->registered)
    {
      return true;
    }
  int64_t delta = (int64_t) new_used_bytes - (int64_t) area->used_bytes;
  if (delta != 0)
    {
      area->used_bytes = new_used_bytes;
      rtmem_account_tunable_delta (delta);
      workmem_account_add_tunable (area->account, delta);
      if (delta > 0)
	{
	  workmem_check_pressure_hook ();
	}
    }
  size_t cur_grant = workmem_area_check_grant (area);
  return (new_used_bytes <= cur_grant);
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
  if (area->used_bytes > 0)
    {
      int64_t sub = -((int64_t) area->used_bytes);
      rtmem_account_tunable_delta (sub);
      workmem_account_add_tunable (area->account, sub);
      area->used_bytes = 0;
    }

  if (area->counted_in_auto)
    {
      pthread_mutex_lock (&g_wm_lock);
      if (g_wm_active_workareas > 0)
	{
	  g_wm_active_workareas--;
	}
      g_wm_granted_bytes -= (int64_t) area->grant_bytes;
      if (g_wm_granted_bytes < 0)
	{
	  g_wm_granted_bytes = 0;
	}
      workmem_recompute_bound_locked ();
      pthread_mutex_unlock (&g_wm_lock);
    }

  workmem_query_account_t *old_account = area->account;
  area->grant_bytes = 0;
  area->account = NULL;
  area->counted_in_auto = false;
  area->registered = false;
  workmem_account_unref (old_account);
}

#define WORKMEM_CACHE_BUF_MAX_BYTES ((size_t) 256U * 1024U)

#if !defined (WINDOWS)
alignas (64)
     static size_t g_wm_page_sz = 0;

     static inline size_t workmem_get_page_size (void)
{
  size_t ps = __atomic_load_n (&g_wm_page_sz, __ATOMIC_RELAXED);
  if (__builtin_expect (ps == 0, 0))
    {
      long v = sysconf (_SC_PAGESIZE);
      ps = (v > 0) ? (size_t) v : 4096U;
      __atomic_store_n (&g_wm_page_sz, ps, __ATOMIC_RELAXED);
    }
  return ps;
}
#endif

void *
workmem_buf_alloc (workmem_area_t * area, size_t size)
{
  if (size == 0)
    {
      return NULL;
    }
  void *ptr = NULL;
#if !defined (WINDOWS)
#if !defined (NDEBUG)
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      ptr = malloc (size);
    }
  else
#endif
    {
      size_t page_sz = workmem_get_page_size ();
      size_t map_sz = (size + page_sz - 1U) & ~(page_sz - 1U);
      if (map_sz <= WORKMEM_CACHE_BUF_MAX_BYTES)
	{
	  ptr = rtmem_thread_pop_workbuf (map_sz);
	}
      if (ptr == NULL)
	{
	  ptr = mmap (NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	  if (ptr == MAP_FAILED)
	    {
	      ptr = NULL;
	    }
	}
    }
#else
  ptr = malloc (size);
#endif
  if (ptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  (void) workmem_area_add_used (area, (int64_t) size);
  return ptr;
}

void
workmem_buf_free (workmem_area_t * area, void *ptr, size_t size)
{
  if (ptr == NULL)
    {
      return;
    }
  (void) workmem_area_add_used (area, -((int64_t) size));
#if !defined (WINDOWS)
#if !defined (NDEBUG)
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      free (ptr);
    }
  else
#endif
    {
      size_t page_sz = workmem_get_page_size ();
      size_t map_sz = (size + page_sz - 1U) & ~(page_sz - 1U);
      if (map_sz <= WORKMEM_CACHE_BUF_MAX_BYTES && rtmem_thread_park_workbuf (ptr, map_sz))
	{
	  return;
	}
      (void) munmap (ptr, map_sz);
    }
#else
  free (ptr);
#endif
}

/* ==========================================================================
 * 2-Stage Hard-Limit Enforcement (Q7=A: Reclaim First -> Abort Largest + Cancel)
 * ========================================================================== */

void
workmem_check_pressure_hook (void)
{
  if (!__atomic_load_n (&g_wm_initialized, __ATOMIC_RELAXED))
    {
      return;
    }

  size_t limit = __atomic_load_n (&g_wm_limit_bytes, __ATOMIC_RELAXED);
  if (limit == 0)
    {
      return;
    }

  int64_t total = rtmem_get_total_bytes ();

  /* Fast path: total <= limit */
  if (__builtin_expect (total <= (int64_t) limit, 1))
    {
      if (__builtin_expect (rtmem_is_under_pressure (), 0))
	{
	  rtmem_set_pressure_mode (false);
	  /* Q7=A: cancel any pending aborts once total drops back <= limit */
	  pthread_mutex_lock (&g_wm_accounts_lock);
	  for (workmem_query_account_t * acc = g_wm_accounts_head; acc != NULL; acc = acc->next)
	    {
	      uint32_t expected = 1U;
	      if (__atomic_compare_exchange_n (&acc->abort_req, &expected, 0U, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
		{
		  __atomic_fetch_add (&g_wm_abort_cancellations, 1ULL, __ATOMIC_RELAXED);
		}
	    }
	  pthread_mutex_unlock (&g_wm_accounts_lock);
	}
      return;
    }

  /* Slow path: total > runtime_memory_limit */
  /* Stage 1 (C4_ReclaimBeforeAbort): request global freeable drain BEFORE any abort.
   * Only defer Stage 2 if reclaiming freeable can actually bring total <= limit and we haven't
   * already entered pressure mode (prevents livelock when idle threads hold freeable segments). */
  int64_t freeable = rtmem_get_freeable_bytes ();
  if (freeable > 0 && !rtmem_is_under_pressure ())
    {
      rtmem_set_pressure_mode (true);
      (void) rtmem_request_global_reclaim ();
      __atomic_fetch_add (&g_wm_reclaim_triggers, 1ULL, __ATOMIC_RELAXED);
      /* Re-evaluate global_bound to push tunable operators toward immediate spill */
      pthread_mutex_lock (&g_wm_lock);
      workmem_recompute_bound_locked ();
      pthread_mutex_unlock (&g_wm_lock);
      if (total - freeable <= (int64_t) limit)
	{
	  return;
	}
    }

  /* Stage 2: still > limit -> abort largest combined untunable query */
  rtmem_set_pressure_mode (true);
  pthread_mutex_lock (&g_wm_accounts_lock);
  workmem_query_account_t *victim = NULL;
  int64_t max_untunable = 0;
  workmem_query_account_t *fallback_victim = NULL;
  int64_t max_combined = 0;
  for (workmem_query_account_t * acc = g_wm_accounts_head; acc != NULL; acc = acc->next)
    {
      if (__atomic_load_n (&acc->abort_req, __ATOMIC_RELAXED) != 0)
	{
	  /* An abort is already in flight; avoid aborting extra innocent queries simultaneously. */
	  victim = NULL;
	  fallback_victim = NULL;
	  break;
	}
      int64_t u = __atomic_load_n (&acc->untunable_bytes, __ATOMIC_RELAXED);
      int64_t t = __atomic_load_n (&acc->tunable_bytes, __ATOMIC_RELAXED);
      if (u > max_untunable)
	{
	  max_untunable = u;
	  victim = acc;
	}
      if (u + t > max_combined)
	{
	  max_combined = u + t;
	  fallback_victim = acc;
	}
    }
  if (victim == NULL)
    {
      victim = fallback_victim;
    }
  if (victim != NULL)
    {
      __atomic_store_n (&victim->abort_req, 1U, __ATOMIC_RELEASE);
      __atomic_fetch_add (&g_wm_abort_triggers, 1ULL, __ATOMIC_RELAXED);
      er_log_debug (ARG_FILE_LINE,
		    "workmem hard limit exceeded (total=%lld, limit=%zu): aborting largest query "
		    "(tran_index=%d, untunable=%lld, combined=%lld)",
		    (long long) total, limit, victim->tran_index, (long long) max_untunable, (long long) max_combined);
    }
  pthread_mutex_unlock (&g_wm_accounts_lock);
}
