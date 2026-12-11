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
 * memory_context.c - memory contexts (see memory_context.h for the contract)
 *
 * Three layers:
 *   range     one address range reserved without access at the first context creation (memctx_reserve_size).  Slots
 *             are made writable from its low end as they are first needed, so the writable part stays one mapping;
 *             a run of slots that goes back to the system keeps its access and loses its pages (MADV_DONTNEED).
 *             Free runs are kept by kind under one mutex: a run never changes kind (memory_context.h).
 *   thread    each thread keeps the runs its contexts released, up to memctx_thread_cache_size bytes, so a query
 *             takes its blocks without a system call or a lock.
 *   context   a tree of contexts; a block belongs to one context, and the context hands out its memory by pointer
 *             bump (ROW) or by size class (GENERAL).
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined (WINDOWS)
#include <pthread.h>
#include <sys/mman.h>
#endif /* !WINDOWS */

#include "memory_context.h"
#include "error_manager.h"
#include "system_parameter.h"
#include "thread_compat.hpp"
#if defined (SERVER_MODE)
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#if !defined (WINDOWS)
#include "memory_monitor_sr.hpp"
#endif /* !WINDOWS */
#endif /* SERVER_MODE */
#if defined (SERVER_MODE)
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"
#endif /* SERVER_MODE */

#define MEMCTX_MAGIC 0x4d435458U	/* "MCTX" */
#define MEMCTX_MAGIC_DEAD 0x4d434458U	/* "MCDX" */
#define MEMCTX_BLOCK_MAGIC 0x4d43424bU	/* "MCBK" */
#define MEMCTX_CHUNK_LIVE 0x4c495645U	/* "LIVE" */
#define MEMCTX_CHUNK_FREED 0x46524545U	/* "FREE" */
#define MEMCTX_POISON 0x7f

#define MEMCTX_FLAG_EMBEDDED 0x1	/* the caller owns the MEMCTX storage (memctx_init ()) */
#define MEMCTX_FLAG_FROM_PARENT 0x2	/* the MEMCTX storage is a chunk of the parent */
#define MEMCTX_FLAG_SELF_HOSTED 0x4	/* the MEMCTX storage sits in the context's own first block */

/* the range is made writable this many slots (4 MiB) at a time */
#define MEMCTX_COMMIT_SLOTS 64
/* a transparent huge page (2 MiB): the range starts on one, and a large run (a multiple of it) starts on one too */
#define MEMCTX_HUGE_SLOTS 32
/* the smallest range worth reserving (4 MiB) */
#define MEMCTX_MIN_RESERVE_SLOTS 64
/* free runs up to this length are kept by exact length, longer ones in one list searched first fit */
#define MEMCTX_GLOBAL_EXACT_RUNS 64
/* runs a batched return sorts, madvises and pushes at a time */
#define MEMCTX_RETURN_BATCH 256

#define MEMCTX_ALIGN_UP(n) (((n) + (MEMCTX_ALIGN - 1)) & ~(size_t) (MEMCTX_ALIGN - 1))
#define MEMCTX_SLOT_BYTES(nslots) ((size_t) (nslots) << MEMCTX_SLOT_SHIFT)
#define MEMCTX_CLASS_SIZE(cls) ((size_t) 1 << ((cls) + MEMCTX_MIN_CLASS_SHIFT))

typedef struct memctx_free_run MEMCTX_FREE_RUN;
struct memctx_free_run
{
  uint32_t slot;		/* first slot of the run */
  uint32_t nslots;
};

typedef struct memctx_run_list MEMCTX_RUN_LIST;
struct memctx_run_list
{
  MEMCTX_FREE_RUN *runs;	/* malloc'd, outside the range: a free run's pages stay with the system */
  int n;
  int cap;
};

typedef struct memctx_backend MEMCTX_BACKEND;
struct memctx_backend
{
  volatile int state;		/* 0 not tried yet, 1 on, -1 off (disabled, or the reservation failed) */
  char *base;			/* first slot */
  size_t nslots;		/* slots in the range */
  /* Normal runs come fresh from the bottom, large runs from the top: a large run starts on a huge page and may take
   * transparent huge pages where memctx_large_hugepage asks for them (fewer TLB misses when a run is walked), while the
   * normal runs' area never does (MADV_NOHUGEPAGE), so a 64 KiB block costs the pages it writes, not 2 MiB. */
  size_t hwm;			/* bottom: the slots from here up were never handed out */
  size_t committed;		/* bottom: the slots below this are writable */
  size_t lwm;			/* top: the slots below this were never handed out */
  size_t committed_top;		/* top: the slots from here up are writable */
  size_t cache_cap;		/* bytes of normal runs a thread keeps (memctx_thread_cache_size) */
  size_t large_cache_cap;	/* bytes of large runs a thread keeps (memctx_thread_large_cache_size) */
  bool large_hugepage;		/* the top area may take transparent huge pages (memctx_large_hugepage) */
  MEMCTX_RUN_LIST free_runs[MEMCTX_CACHE_KINDS][MEMCTX_GLOBAL_EXACT_RUNS + 1];	/* [kind - 1][length], [.][0] longer */
};

/* a counter on a cache line of its own: every thread adds to it when a block comes or goes (GLOB-02) */
typedef struct memctx_counter MEMCTX_COUNTER;
struct memctx_counter
{
  volatile INT64 value;
  char pad[64 - sizeof (INT64)];
};

char *memctx_Range_start = (char *) UINTPTR_MAX;
char *memctx_Range_end = NULL;
size_t memctx_Bypass_size = (size_t) 16 * 1024 * 1024;
#if defined (SA_MODE)
MEMCTX_THREAD memctx_Sa_thread;
#endif /* SA_MODE */

static pthread_mutex_t memctx_Backend_lock = PTHREAD_MUTEX_INITIALIZER;
static MEMCTX_BACKEND memctx_Backend;
static MEMCTX_COUNTER memctx_Server_in_use;	/* bytes of the blocks contexts hold */
static MEMCTX_COUNTER memctx_Server_cached;	/* bytes of the runs thread caches hold */
#if !defined (NDEBUG)
static MEMCTX_COUNTER memctx_Debug_large_allocs;	/* context allocations above 1 MiB */
static MEMCTX_COUNTER memctx_Debug_bypassed;	/* requests above memctx_bypass_size, left to the private heap */
#endif /* !NDEBUG */

static int memctx_ensure_backend (void);
static void memctx_read_config (MEMCTX_CONFIG * config);
static void memctx_check_failed (const char *what, const void *where);
static int memctx_mmon_stat_of (const char *name);
static void memctx_mmon_add (int stat, INT64 delta);
static int memctx_mmon_cache_stat (void);
static bool memctx_range_commit (size_t upto_slot);
static bool memctx_range_commit_top (size_t from_slot);
static bool memctx_run_push (MEMCTX_RUN_LIST * list, uint32_t slot, uint32_t nslots);
static void memctx_run_push_any (int k, uint32_t slot, uint32_t nslots);
static bool memctx_coalesce (int k);
static MEMCTX_BLOCK *memctx_global_get (int kind, uint32_t nslots);
static void memctx_global_put (MEMCTX_BLOCK * blk);
static void memctx_return_runs (MEMCTX_BLOCK ** runs, int n);
static void memctx_flush_pending (MEMCTX_THREAD * ts, size_t target);
static MEMCTX_BLOCK *memctx_block_get (MEMCTX_THREAD * ts, int kind, uint32_t nslots, int mmon_stat);
static void memctx_block_put (MEMCTX_THREAD * ts, MEMCTX_BLOCK * blk);
static void memctx_attach_block (MEMCTX * ctx, MEMCTX_BLOCK * blk);
static void memctx_detach_block (MEMCTX * ctx, MEMCTX_BLOCK * blk);
static void memctx_setup (MEMCTX * ctx, MEMCTX * parent, const char *name, int kind, MEMCTX_THREAD * ts,
			  uint16_t flags);
static void memctx_run_callbacks (MEMCTX * ctx);
static void *memctx_row_alloc (MEMCTX * ctx, size_t size);
static void *memctx_general_alloc (MEMCTX * ctx, size_t size);
#if !defined (NDEBUG)
static bool memctx_check_ctx (const MEMCTX * ctx, const char *op);
#endif /* !NDEBUG */

static inline char *
memctx_block_end (const MEMCTX_BLOCK * blk)
{
  return (char *) blk + MEMCTX_SLOT_BYTES (blk->nslots);
}

static inline char *
memctx_block_data (MEMCTX_BLOCK * blk, int kind)
{
  return (char *) blk + ((kind == MEMCTX_GENERAL) ? MEMCTX_GENERAL_DATA_OFFSET : MEMCTX_BLOCK_HEADER_SIZE);
}

/* the block the context bumps from, NULL before its first */
static inline MEMCTX_BLOCK *
memctx_bump_block (const MEMCTX * ctx)
{
  return (ctx->bump_ptr != NULL) ? memctx_block_of (ctx->bump_ptr - 1) : NULL;
}

/*
 * memctx_check_failed () - a debug check of the contract failed: a context used by a thread that does not own it, a
 *			    double free, a pointer that is no chunk
 */
static void
memctx_check_failed (const char *what, const void *where)
{
  er_log_debug (ARG_FILE_LINE, "memory context: %s (%p)", what, where);
  assert (false);
}

/* ---------------------------------------------------------------------------------------- */
/* memory monitor: blocks are charged to "memctx:<context name>", cached runs to the thread cache's stat.  Nothing is
 * looked up or counted while the monitor is off (enable_memory_monitoring). */

static int
memctx_mmon_stat_of (const char *name)
{
#if defined (SERVER_MODE) && !defined (WINDOWS)
  if (mmon_is_memory_monitor_enabled () && name != NULL)
    {
      char stat_name[MMON_MAX_NAME_LENGTH];

      snprintf (stat_name, sizeof (stat_name), "memctx:%s", name);
      return mmon_get_named_stat_id (stat_name);
    }
#endif /* SERVER_MODE && !WINDOWS */
  (void) name;
  return -1;
}

static void
memctx_mmon_add (int stat, INT64 delta)
{
#if defined (SERVER_MODE) && !defined (WINDOWS)
  if (stat >= 0)
    {
      mmon_add_named_usage (stat, delta);
    }
#endif /* SERVER_MODE && !WINDOWS */
  (void) stat;
  (void) delta;
}

#if !defined (NDEBUG)
/* the debug counts as memory monitor stats (a count, not bytes): 0 allocations above 1 MiB, 1 bypassed requests */
static int
memctx_mmon_debug_stat (int which)
{
#if defined (SERVER_MODE) && !defined (WINDOWS)
  static int stat[2] = { -2, -2 };

  if (stat[which] == -2 && mmon_is_memory_monitor_enabled ())
    {
      stat[which] = mmon_get_named_stat_id ((which == 0) ? "memctx:(debug) allocations over 1 MiB, count"
					    : "memctx:(debug) requests over memctx_bypass_size, count");
    }
  return (stat[which] >= 0) ? stat[which] : -1;
#else /* SERVER_MODE && !WINDOWS */
  (void) which;
  return -1;
#endif /* SERVER_MODE && !WINDOWS */
}
#endif /* !NDEBUG */

static int
memctx_mmon_cache_stat (void)
{
#if defined (SERVER_MODE) && !defined (WINDOWS)
  static int stat = -2;

  if (stat == -2 && mmon_is_memory_monitor_enabled ())
    {
      stat = mmon_get_named_stat_id ("memctx:(thread block cache)");
    }
  return (stat >= 0) ? stat : -1;
#else /* SERVER_MODE && !WINDOWS */
  return -1;
#endif /* SERVER_MODE && !WINDOWS */
}

/* ---------------------------------------------------------------------------------------- */
/* the range */

static void
memctx_read_config (MEMCTX_CONFIG * config)
{
  config->enable = prm_get_bool_value (PRM_ID_MEMCTX_ENABLE);
  config->reserve_size = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_RESERVE_SIZE);
  config->thread_cache_size = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_THREAD_CACHE_SIZE);
  config->thread_large_cache_size = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_THREAD_LARGE_CACHE_SIZE);
  config->bypass_size = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_BYPASS_SIZE);
  config->large_hugepage = prm_get_bool_value (PRM_ID_MEMCTX_LARGE_HUGEPAGE);
}

/*
 * memctx_initialize_backend () - reserve the range; once per process, the first call decides
 *   return: NO_ERROR when contexts are on, ER_FAILED when off (disabled, or no range: everything then takes the
 *	     private heap as before)
 *   config(in): the hidden parameters (MEMCTX_CONFIG)
 */
int
memctx_initialize_backend (const MEMCTX_CONFIG * config)
{
  int state;

  pthread_mutex_lock (&memctx_Backend_lock);
  if (memctx_Backend.state != 0)
    {
      state = memctx_Backend.state;
      pthread_mutex_unlock (&memctx_Backend_lock);
      return (state > 0) ? NO_ERROR : ER_FAILED;
    }

  state = -1;
  memctx_Backend.cache_cap = config->thread_cache_size;
  memctx_Backend.large_cache_cap = config->thread_large_cache_size;
  memctx_Backend.large_hugepage = config->large_hugepage;
  {
    /* a run of the largest class must hold the largest request a context takes (MEMCTX_LARGE_CLASSES) */
    const size_t largest = MEMCTX_SLOT_BYTES ((size_t) 1 << (MEMCTX_LARGE_CLASS_MIN_SHIFT + MEMCTX_LARGE_CLASSES - 1));

    memctx_Bypass_size = MIN (config->bypass_size, largest - MEMCTX_SLOT_SIZE);
  }
#if !defined (WINDOWS)
  if (config->enable)
    {
      size_t nslots = config->reserve_size >> MEMCTX_SLOT_SHIFT;
      void *addr;

      if (nslots < MEMCTX_MIN_RESERVE_SLOTS)
	{
	  nslots = MEMCTX_MIN_RESERVE_SLOTS;
	}
      if (nslots > (size_t) UINT32_MAX)
	{
	  /* free runs name their slot in 32 bits */
	  nslots = (size_t) UINT32_MAX;
	}
      /* whole commit steps: the top area grows down from an end aligned like its runs */
      nslots -= nslots % MEMCTX_COMMIT_SLOTS;

      /* no access and no swap reservation: the range costs address space only until a slot is made writable.  A huge
       * page more than asked for, to align the first slot to one */
      addr = mmap (NULL, MEMCTX_SLOT_BYTES (nslots + MEMCTX_HUGE_SLOTS), PROT_NONE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (addr != MAP_FAILED)
	{
	  const uintptr_t huge = MEMCTX_SLOT_BYTES (MEMCTX_HUGE_SLOTS);
	  char *base = (char *) (((uintptr_t) addr + huge - 1) & ~(huge - 1));

#if defined (MADV_DONTDUMP)
	  /* a core holds the slots made writable (memctx_range_commit ()), not the whole reservation */
	  (void) madvise (addr, MEMCTX_SLOT_BYTES (nslots + MEMCTX_HUGE_SLOTS), MADV_DONTDUMP);
#endif /* MADV_DONTDUMP */
	  memctx_Backend.base = base;
	  memctx_Backend.nslots = nslots;
	  memctx_Backend.hwm = 0;
	  memctx_Backend.committed = 0;
	  memctx_Backend.lwm = nslots;
	  memctx_Backend.committed_top = nslots;

	  /* either half alone still makes an empty range (memory_context.h) */
	  memctx_Range_end = base + MEMCTX_SLOT_BYTES (nslots);
	  memctx_Range_start = base;
	  state = 1;
	}
      else
	{
	  er_log_debug (ARG_FILE_LINE, "memory context: cannot reserve %zu bytes (errno %d); contexts are off",
			MEMCTX_SLOT_BYTES (nslots), errno);
	}
    }
#endif /* WINDOWS */

  memctx_Backend.state = state;
  pthread_mutex_unlock (&memctx_Backend_lock);
  return (state > 0) ? NO_ERROR : ER_FAILED;
}

/* contexts on (1) or off (-1); the first caller reserves the range */
static int
memctx_ensure_backend (void)
{
  MEMCTX_CONFIG config;
  int state;

  /* a thread that sees the state set reads the backend's fields only under memctx_Backend_lock (the range's free runs)
   * or as its own copies (cache_cap, set before the state): no barrier needed on every context creation */
  state = memctx_Backend.state;
  if (likely (state != 0))
    {
      return state;
    }
  memctx_read_config (&config);
  (void) memctx_initialize_backend (&config);
  return memctx_Backend.state;
}

/*
 * memctx_is_enabled () - whether contexts are on (memctx_enable, and the range could be reserved)
 */
bool
memctx_is_enabled (void)
{
  return memctx_ensure_backend () > 0;
}

/* make the bottom slots below upto_slot writable, MEMCTX_COMMIT_SLOTS at a time; under memctx_Backend_lock */
static bool
memctx_range_commit (size_t upto_slot)
{
#if !defined (WINDOWS)
  size_t target;
  char *from;

  if (upto_slot <= memctx_Backend.committed)
    {
      return true;
    }
  target = ((upto_slot + MEMCTX_COMMIT_SLOTS - 1) / MEMCTX_COMMIT_SLOTS) * MEMCTX_COMMIT_SLOTS;
  if (target > memctx_Backend.committed_top)
    {
      target = memctx_Backend.committed_top;
    }
  from = memctx_Backend.base + MEMCTX_SLOT_BYTES (memctx_Backend.committed);
  if (mprotect (from, MEMCTX_SLOT_BYTES (target - memctx_Backend.committed), PROT_READ | PROT_WRITE) != 0)
    {
      /* strict overcommit refused the charge: the request fails, the caller falls back */
      return false;
    }
#if defined (MADV_NOHUGEPAGE)
  /* normal runs: a block costs the 4 KiB pages it writes, not a whole huge page */
  (void) madvise (from, MEMCTX_SLOT_BYTES (target - memctx_Backend.committed), MADV_NOHUGEPAGE);
#endif /* MADV_NOHUGEPAGE */
#if defined (MADV_DODUMP)
  (void) madvise (from, MEMCTX_SLOT_BYTES (target - memctx_Backend.committed), MADV_DODUMP);
#endif /* MADV_DODUMP */
  memctx_Backend.committed = target;
  return true;
#else /* WINDOWS */
  (void) upto_slot;
  return false;
#endif /* WINDOWS */
}

/* make the top slots from from_slot up writable, MEMCTX_COMMIT_SLOTS at a time; under memctx_Backend_lock */
static bool
memctx_range_commit_top (size_t from_slot)
{
#if !defined (WINDOWS)
  size_t target;
  char *from;

  if (from_slot >= memctx_Backend.committed_top)
    {
      return true;
    }
  target = (from_slot / MEMCTX_COMMIT_SLOTS) * MEMCTX_COMMIT_SLOTS;
  if (target < memctx_Backend.committed)
    {
      target = memctx_Backend.committed;
    }
  from = memctx_Backend.base + MEMCTX_SLOT_BYTES (target);
  if (mprotect (from, MEMCTX_SLOT_BYTES (memctx_Backend.committed_top - target), PROT_READ | PROT_WRITE) != 0)
    {
      return false;
    }
#if defined (MADV_NOHUGEPAGE)
  if (!memctx_Backend.large_hugepage)
    {
      /* By default no huge pages for large runs either.  Every large run starts on a huge page, so with them the run
       * headers the free paths write share a few cache sets, and a run given back and taken again faults a whole
       * 2 MiB in for its first write; the 4 KiB pages of a filled run cost some TLB misses instead
       * (memory_context.bench). */
      (void) madvise (from, MEMCTX_SLOT_BYTES (memctx_Backend.committed_top - target), MADV_NOHUGEPAGE);
    }
#endif /* MADV_NOHUGEPAGE */
#if defined (MADV_DODUMP)
  (void) madvise (from, MEMCTX_SLOT_BYTES (memctx_Backend.committed_top - target), MADV_DODUMP);
#endif /* MADV_DODUMP */
  memctx_Backend.committed_top = target;
  return true;
#else /* WINDOWS */
  (void) from_slot;
  return false;
#endif /* WINDOWS */
}

/* under memctx_Backend_lock */
static bool
memctx_run_push (MEMCTX_RUN_LIST * list, uint32_t slot, uint32_t nslots)
{
  if (list->n == list->cap)
    {
      int cap = (list->cap == 0) ? 64 : list->cap * 2;
      MEMCTX_FREE_RUN *runs = (MEMCTX_FREE_RUN *) realloc (list->runs, sizeof (MEMCTX_FREE_RUN) * cap);

      if (runs == NULL)
	{
	  /* the run is lost to the range (its pages are with the system already): a slow leak of address space only */
	  return false;
	}
      list->runs = runs;
      list->cap = cap;
    }
  list->runs[list->n].slot = slot;
  list->runs[list->n].nslots = nslots;
  list->n++;
  return true;
}

/* under memctx_Backend_lock */
static void
memctx_run_push_any (int k, uint32_t slot, uint32_t nslots)
{
  (void) memctx_run_push (&memctx_Backend.free_runs[k][(nslots <= MEMCTX_GLOBAL_EXACT_RUNS) ? nslots : 0], slot,
			  nslots);
}

static int
memctx_run_compare (const void *a, const void *b)
{
  const MEMCTX_FREE_RUN *ra = (const MEMCTX_FREE_RUN *) a, *rb = (const MEMCTX_FREE_RUN *) b;

  return (ra->slot < rb->slot) ? -1 : (ra->slot > rb->slot) ? 1 : 0;
}

/*
 * memctx_coalesce () - merge adjacent free runs of one kind; under memctx_Backend_lock
 *   return: whether a longer run came out of it
 *
 * Only when the range has no fresh slot left: runs of the same kind merge, never runs of different kinds (a run keeps
 * its kind, memory_context.h).
 */
static bool
memctx_coalesce (int k)
{
  MEMCTX_FREE_RUN *all;
  int i, n = 0, m;
  bool merged = false;

  for (i = 0; i <= MEMCTX_GLOBAL_EXACT_RUNS; i++)
    {
      n += memctx_Backend.free_runs[k][i].n;
    }
  if (n < 2)
    {
      return false;
    }
  all = (MEMCTX_FREE_RUN *) malloc (sizeof (MEMCTX_FREE_RUN) * n);
  if (all == NULL)
    {
      return false;
    }
  n = 0;
  for (i = 0; i <= MEMCTX_GLOBAL_EXACT_RUNS; i++)
    {
      MEMCTX_RUN_LIST *list = &memctx_Backend.free_runs[k][i];

      memcpy (all + n, list->runs, sizeof (MEMCTX_FREE_RUN) * list->n);
      n += list->n;
      list->n = 0;
    }
  qsort (all, n, sizeof (MEMCTX_FREE_RUN), memctx_run_compare);
  for (i = 0, m = 0; i < n; i++)
    {
      if (m > 0 && all[m - 1].slot + all[m - 1].nslots == all[i].slot)
	{
	  all[m - 1].nslots += all[i].nslots;
	  merged = true;
	}
      else
	{
	  all[m++] = all[i];
	}
    }
  for (i = 0; i < m; i++)
    {
      memctx_run_push_any (k, all[i].slot, all[i].nslots);
    }
  free (all);
  return merged;
}

/*
 * memctx_global_get () - a run of nslots slots of a kind from the range's free runs, or fresh from its unused part
 *   return: the run (its header not written yet), NULL when the range has none
 */
static MEMCTX_BLOCK *
memctx_global_get (int kind, uint32_t nslots)
{
  const int k = kind - 1;
  const bool large = (nslots > MEMCTX_CACHE_MAX_RUN);
  MEMCTX_RUN_LIST *list;
  MEMCTX_FREE_RUN run;
  bool coalesced = false;
  uint32_t n, longest;
  int i;

  pthread_mutex_lock (&memctx_Backend_lock);
retry:
  /* a run of the exact length, else the shortest longer one split -- a normal request splits no large run (they stay
   * on huge pages) until the range is out of fresh slots */
  longest = (large || coalesced) ? MEMCTX_GLOBAL_EXACT_RUNS : MEMCTX_CACHE_MAX_RUN;
  if (nslots <= longest)
    {
      for (n = nslots; n <= longest; n++)
	{
	  list = &memctx_Backend.free_runs[k][n];
	  if (list->n > 0)
	    {
	      run = list->runs[--list->n];
	      goto found;
	    }
	}
    }
  if (large || coalesced)
    {
      list = &memctx_Backend.free_runs[k][0];
      for (i = 0; i < list->n; i++)
	{
	  if (list->runs[i].nslots >= nslots)
	    {
	      run = list->runs[i];
	      list->runs[i] = list->runs[--list->n];
	      goto found;
	    }
	}
    }
  /* fresh slots, which take this kind from now on: a large run from the top (on a huge page: its length is a power of
   * two of at least MEMCTX_HUGE_SLOTS and the top starts aligned), a normal one from the bottom */
  if (large)
    {
      if (memctx_Backend.lwm >= memctx_Backend.hwm + nslots && memctx_range_commit_top (memctx_Backend.lwm - nslots))
	{
	  memctx_Backend.lwm -= nslots;
	  run.slot = (uint32_t) memctx_Backend.lwm;
	  run.nslots = nslots;
	  goto found;
	}
    }
  else if (memctx_Backend.hwm + nslots <= memctx_Backend.lwm && memctx_range_commit (memctx_Backend.hwm + nslots))
    {
      run.slot = (uint32_t) memctx_Backend.hwm;
      run.nslots = nslots;
      memctx_Backend.hwm += nslots;
      goto found;
    }
  if (!coalesced && memctx_coalesce (k))
    {
      coalesced = true;
      goto retry;
    }
  pthread_mutex_unlock (&memctx_Backend_lock);
  return NULL;

found:
  if (run.nslots > nslots)
    {
      memctx_run_push_any (k, run.slot + nslots, run.nslots - nslots);
    }
  pthread_mutex_unlock (&memctx_Backend_lock);
  return (MEMCTX_BLOCK *) (memctx_Backend.base + MEMCTX_SLOT_BYTES (run.slot));
}

/*
 * memctx_global_put () - one run back to the range: its pages go back to the system now, its header with them, so a late
 *			  free of a value in it finds MEMCTX_KIND_NONE and does nothing
 */
static void
memctx_global_put (MEMCTX_BLOCK * blk)
{
  memctx_return_runs (&blk, 1);
}

/* ---------------------------------------------------------------------------------------- */
/* the thread's block cache (memory_context.h): kept runs, pending runs, batched return */

/* the run length a request of nslots takes: a normal run as it is, a larger one rounded up to its class */
static inline uint32_t
memctx_run_slots (size_t nslots)
{
  if (nslots <= MEMCTX_CACHE_MAX_RUN)
    {
      return (uint32_t) nslots;
    }
  if (nslots <= ((size_t) 1 << MEMCTX_LARGE_CLASS_MIN_SHIFT))
    {
      return 1U << MEMCTX_LARGE_CLASS_MIN_SHIFT;
    }
#if defined (__GNUC__)
  return 1U << (64 - __builtin_clzll ((unsigned long long) nslots - 1));
#else
  {
    uint32_t run = 1U << MEMCTX_LARGE_CLASS_MIN_SHIFT;

    while (run < nslots)
      {
	run <<= 1;
      }
    return run;
  }
#endif
}

/* the cache bucket of a run: 0..15 for 1..16 slots, then one per large class */
static inline int
memctx_cache_bucket (uint32_t nslots)
{
  int lc = 0;

  if (nslots <= MEMCTX_CACHE_MAX_RUN)
    {
      return (int) nslots - 1;
    }
  /* a large run's length is a power of two (memctx_run_slots ()) */
#if defined (__GNUC__)
  lc = __builtin_ctz (nslots) - MEMCTX_LARGE_CLASS_MIN_SHIFT;
#else
  while (((uint32_t) 1 << (lc + MEMCTX_LARGE_CLASS_MIN_SHIFT)) < nslots)
    {
      lc++;
    }
#endif
  assert (((uint32_t) 1 << (lc + MEMCTX_LARGE_CLASS_MIN_SHIFT)) == nslots && lc < MEMCTX_LARGE_CLASSES);
  return MEMCTX_CACHE_MAX_RUN + lc;
}

/* the thread's block counts go to the server totals once they moved MEMCTX_ACCOUNT_BATCH: a lock-prefixed add on a
 * line every thread writes costs more than the cache hit it would account (COH-01) */
static inline void
memctx_account (MEMCTX_THREAD * ts, int64_t in_use, int64_t cached)
{
  ts->delta_in_use += in_use;
  ts->delta_cached += cached;
  if (unlikely (ts->delta_in_use >= MEMCTX_ACCOUNT_BATCH || ts->delta_in_use <= -MEMCTX_ACCOUNT_BATCH))
    {
      ATOMIC_INC_64 (&memctx_Server_in_use.value, (INT64) ts->delta_in_use);
      ts->delta_in_use = 0;
    }
  if (unlikely (ts->delta_cached >= MEMCTX_ACCOUNT_BATCH || ts->delta_cached <= -MEMCTX_ACCOUNT_BATCH))
    {
      ATOMIC_INC_64 (&memctx_Server_cached.value, (INT64) ts->delta_cached);
      ts->delta_cached = 0;
    }
}

/* what the thread has not added to the server totals yet, added now */
static void
memctx_account_flush (MEMCTX_THREAD * ts)
{
  if (ts->delta_in_use != 0)
    {
      ATOMIC_INC_64 (&memctx_Server_in_use.value, (INT64) ts->delta_in_use);
      ts->delta_in_use = 0;
    }
  if (ts->delta_cached != 0)
    {
      ATOMIC_INC_64 (&memctx_Server_cached.value, (INT64) ts->delta_cached);
      ts->delta_cached = 0;
    }
}

static int
memctx_run_address_compare (const void *a, const void *b)
{
  const MEMCTX_BLOCK *ba = *(MEMCTX_BLOCK * const *) a, *bb = *(MEMCTX_BLOCK * const *) b;

  return (ba < bb) ? -1 : (ba > bb) ? 1 : 0;
}

/*
 * memctx_return_runs () - runs back to the range in one batch: their pages to the system, a range of neighbours with
 *			   one madvise, all of them into the free runs under one lock acquisition
 *   runs(in): the runs, headers intact (their kind and length are read before the pages go)
 *   n(in): how many
 */
static void
memctx_return_runs (MEMCTX_BLOCK ** runs, int n)
{
  uint32_t slot[MEMCTX_RETURN_BATCH], nslots[MEMCTX_RETURN_BATCH];
  int kind[MEMCTX_RETURN_BATCH];
  int i, j;

  assert (n <= MEMCTX_RETURN_BATCH);
  qsort (runs, n, sizeof (MEMCTX_BLOCK *), memctx_run_address_compare);
  for (i = 0; i < n; i++)
    {
      assert (runs[i]->kind == MEMCTX_GENERAL || runs[i]->kind == MEMCTX_ROW);
      kind[i] = runs[i]->kind;
      nslots[i] = runs[i]->nslots;
    }
#if !defined (WINDOWS)
  for (i = 0; i < n; i = j)
    {
      char *end = (char *) runs[i] + MEMCTX_SLOT_BYTES (nslots[i]);

      for (j = i + 1; j < n && (char *) runs[j] == end; j++)
	{
	  end += MEMCTX_SLOT_BYTES (nslots[j]);
	}
      (void) madvise ((void *) runs[i], (size_t) (end - (char *) runs[i]), MADV_DONTNEED);
    }
#endif /* !WINDOWS */
  pthread_mutex_lock (&memctx_Backend_lock);
  for (i = 0; i < n; i++)
    {
      slot[i] = (uint32_t) (((char *) runs[i] - memctx_Backend.base) >> MEMCTX_SLOT_SHIFT);
      memctx_run_push_any (kind[i] - 1, slot[i], nslots[i]);
    }
  pthread_mutex_unlock (&memctx_Backend_lock);
}

/* where a cached run sits, in its header's reserved field */
#define MEMCTX_IN_KEPT 1
#define MEMCTX_IN_PENDING 2

/* take a given cached run out of its list (kept or pending) of bucket b, with the counts */
static void
memctx_cache_unlink (MEMCTX_THREAD * ts, int k, int b, MEMCTX_BLOCK * blk)
{
  const size_t bytes = MEMCTX_SLOT_BYTES (blk->nslots);
  MEMCTX_BLOCK **link = (blk->reserved == MEMCTX_IN_KEPT) ? &ts->cache[k][b] : &ts->pending[k][b];

  while (*link != blk)
    {
      assert (*link != NULL);
      link = &(*link)->next;
    }
  *link = blk->next;
  if (blk->reserved == MEMCTX_IN_PENDING)
    {
      ts->pending_bytes -= bytes;
    }
  else if (b < MEMCTX_CACHE_MAX_RUN)
    {
      ts->cached_bytes -= bytes;
    }
  else
    {
      ts->large_cached_bytes -= bytes;
      ts->large_kept[k][b - MEMCTX_CACHE_MAX_RUN]--;
    }
}

/*
 * memctx_flush_pending () - the thread's pending runs back to the system, in batches (memctx_return_runs ()), until no
 *			     more than target bytes are pending
 *   target(in): 0 at the trim (all go); MEMCTX_PENDING_FLUSH_BYTES / 2 when the pending runs grew past
 *		 MEMCTX_PENDING_FLUSH_BYTES during a query: the oldest of the largest classes go first and the run released
 *		 last stays, so the runs the query keeps reusing are not given back only to be faulted in again
 */
static void
memctx_flush_pending (MEMCTX_THREAD * ts, size_t target)
{
  MEMCTX_BLOCK *batch[MEMCTX_RETURN_BATCH];
  int k, b, n = 0;

  for (k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      if (target == 0 && ts->large_mru[k] != NULL && ts->large_mru[k]->reserved == MEMCTX_IN_PENDING)
	{
	  ts->large_mru[k] = NULL;
	}
    }

  for (b = MEMCTX_CACHE_BUCKETS - 1; b >= 0 && ts->pending_bytes > target; b--)
    {
      for (k = 0; k < MEMCTX_CACHE_KINDS && ts->pending_bytes > target; k++)
	{
	  MEMCTX_BLOCK **link = &ts->pending[k][b];

	  while (*link != NULL && ts->pending_bytes > target)
	    {
	      MEMCTX_BLOCK *blk;
	      size_t bytes;

	      /* the oldest run of the list (runs are pushed at its head), not the one released last */
	      while ((*link)->next != NULL)
		{
		  link = &(*link)->next;
		}
	      blk = *link;
	      if (blk == ts->large_mru[k])
		{
		  break;
		}
	      bytes = MEMCTX_SLOT_BYTES (blk->nslots);
	      *link = NULL;
	      link = &ts->pending[k][b];
	      ts->pending_bytes -= bytes;
	      memctx_account (ts, 0, -(int64_t) bytes);
	      memctx_mmon_add (memctx_mmon_cache_stat (), -(INT64) bytes);
	      batch[n++] = blk;
	      if (n == MEMCTX_RETURN_BATCH)
		{
		  memctx_return_runs (batch, n);
		  n = 0;
		}
	    }
	}
    }
  if (n > 0)
    {
      memctx_return_runs (batch, n);
    }
  assert (target > 0 || ts->pending_bytes == 0);
}

/*
 * memctx_block_get () - a run for a context of the thread of ts: a kept run, else a pending one, else the range's
 *   return: the run with its header written (owner NULL), NULL when the range has none left
 *   nslots(in): the run length, as memctx_run_slots () gives it
 */
static MEMCTX_BLOCK *
memctx_block_get (MEMCTX_THREAD * ts, int kind, uint32_t nslots, int mmon_stat)
{
  const int k = kind - 1;
  int b = memctx_cache_bucket (nslots);
  MEMCTX_BLOCK *blk = NULL, *mru = ts->large_mru[k];
  size_t bytes;

  if (b >= MEMCTX_CACHE_MAX_RUN && mru != NULL && mru->nslots >= nslots
      && mru->nslots <= nslots * MEMCTX_LARGE_REUSE_RATIO)
    {
      /* the hottest large run that fits (MEMCTX_LARGE_REUSE_RATIO): it may be of a larger class than asked for */
      blk = mru;
      b = memctx_cache_bucket (blk->nslots);
      memctx_cache_unlink (ts, k, b, blk);
    }
  else if ((blk = ts->cache[k][b]) != NULL || (blk = ts->pending[k][b]) != NULL)
    {
      memctx_cache_unlink (ts, k, b, blk);
    }
  if (blk != NULL)
    {
      if (blk == mru)
	{
	  ts->large_mru[k] = NULL;
	}
      bytes = MEMCTX_SLOT_BYTES (blk->nslots);
      nslots = blk->nslots;
      memctx_account (ts, (int64_t) bytes, -(int64_t) bytes);
      memctx_mmon_add (memctx_mmon_cache_stat (), -(INT64) bytes);
    }
  else
    {
      bytes = MEMCTX_SLOT_BYTES (nslots);
      blk = memctx_global_get (kind, nslots);
      if (blk == NULL)
	{
	  return NULL;
	}
      memctx_account (ts, (int64_t) bytes, 0);
    }

  blk->owner = NULL;
  blk->next = NULL;
  blk->prev = NULL;
  blk->nslots = nslots;
  blk->kind = (uint8_t) kind;
  blk->large = 0;
  blk->reserved = 0;
  blk->magic = MEMCTX_BLOCK_MAGIC;
  blk->mmon_stat = mmon_stat;

  ts->mem_allocated += bytes;
  memctx_mmon_add (mmon_stat, (INT64) bytes);
  return blk;
}

/*
 * memctx_block_put () - a run a context of the thread of ts released: kept while its cap has room, else pending --
 *			 never a system call here, unless the pending runs pass MEMCTX_PENDING_FLUSH_BYTES
 */
static void
memctx_block_put (MEMCTX_THREAD * ts, MEMCTX_BLOCK * blk)
{
  const size_t bytes = MEMCTX_SLOT_BYTES (blk->nslots);
  const int k = blk->kind - 1, b = memctx_cache_bucket (blk->nslots);

  assert (blk->magic == MEMCTX_BLOCK_MAGIC);
  memctx_mmon_add (blk->mmon_stat, -(INT64) bytes);
  ts->mem_allocated -= bytes;
  memctx_account (ts, -(int64_t) bytes, (int64_t) bytes);
  memctx_mmon_add (memctx_mmon_cache_stat (), (INT64) bytes);

  blk->owner = NULL;
  blk->prev = NULL;
  blk->large = 0;
  blk->mmon_stat = -1;
#if !defined (NDEBUG)
  /* a value read after its context let it go shows the pattern instead of the old bytes */
  memset ((char *) blk + MEMCTX_BLOCK_HEADER_SIZE, MEMCTX_POISON, bytes - MEMCTX_BLOCK_HEADER_SIZE);
#endif /* !NDEBUG */

  if (b >= MEMCTX_CACHE_MAX_RUN)
    {
      ts->large_mru[k] = blk;
    }
  if (b < MEMCTX_CACHE_MAX_RUN)
    {
      if (ts->cached_bytes + bytes <= memctx_Backend.cache_cap)
	{
	  blk->next = ts->cache[k][b];
	  ts->cache[k][b] = blk;
	  blk->reserved = MEMCTX_IN_KEPT;
	  ts->cached_bytes += bytes;
	  return;
	}
    }
  else if (ts->large_kept[k][b - MEMCTX_CACHE_MAX_RUN] < MEMCTX_LARGE_CLASS_ENTRIES
	   && ts->large_cached_bytes + bytes <= memctx_Backend.large_cache_cap)
    {
      blk->next = ts->cache[k][b];
      ts->cache[k][b] = blk;
      blk->reserved = MEMCTX_IN_KEPT;
      ts->large_cached_bytes += bytes;
      ts->large_kept[k][b - MEMCTX_CACHE_MAX_RUN]++;
      return;
    }

  blk->next = ts->pending[k][b];
  ts->pending[k][b] = blk;
  blk->reserved = MEMCTX_IN_PENDING;
  ts->pending_bytes += bytes;
  if (unlikely (ts->pending_bytes > MEMCTX_PENDING_FLUSH_BYTES))
    {
      memctx_flush_pending (ts, MEMCTX_PENDING_FLUSH_BYTES / 2);
    }
}

/*
 * memctx_get_thread_state () - the context state of a thread (NULL: the calling thread)
 */
MEMCTX_THREAD *
memctx_get_thread_state (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  return &thread_p->memctx;
#else /* SA_MODE */
  (void) thread_p;
  return &memctx_Sa_thread;
#endif /* SA_MODE */
}

/*
 * memctx_thread_trim () - the end of the thread's outermost execution (qexec_execute_query ()): the pending runs go back
 *			   to the system in one batch; the kept ones stay for the next query
 */
void
memctx_thread_trim (MEMCTX_THREAD * ts)
{
  if (ts->pending_bytes > 0)
    {
      memctx_flush_pending (ts, 0);
    }
  memctx_account_flush (ts);
}

/*
 * memctx_thread_final () - the thread is going away: every run it keeps goes back to the system
 */
void
memctx_thread_final (MEMCTX_THREAD * ts)
{
  int k, b;

  assert (ts->current == NULL);
  assert (ts->query == NULL);
  assert (ts->live_contexts == 0);

  /* the kept runs join the pending ones, which go back together */
  for (k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      ts->large_mru[k] = NULL;
      for (b = 0; b < MEMCTX_CACHE_BUCKETS; b++)
	{
	  while (ts->cache[k][b] != NULL)
	    {
	      MEMCTX_BLOCK *blk = ts->cache[k][b];

	      ts->cache[k][b] = blk->next;
	      blk->next = ts->pending[k][b];
	      ts->pending[k][b] = blk;
	      blk->reserved = MEMCTX_IN_PENDING;
	      ts->pending_bytes += MEMCTX_SLOT_BYTES (blk->nslots);
	    }
	}
      for (b = 0; b < MEMCTX_LARGE_CLASSES; b++)
	{
	  ts->large_kept[k][b] = 0;
	}
    }
  ts->cached_bytes = 0;
  ts->large_cached_bytes = 0;
  memctx_flush_pending (ts, 0);
  memctx_account_flush (ts);
}

/* ---------------------------------------------------------------------------------------- */
/* contexts */

#if !defined (NDEBUG)
/* the context is alive and belongs to the calling thread */
static bool
memctx_check_ctx (const MEMCTX * ctx, const char *op)
{
  if (ctx == NULL || ctx->magic != MEMCTX_MAGIC)
    {
      memctx_check_failed (op, ctx);
      return false;
    }
  if (ctx->ts != memctx_get_thread_state (NULL))
    {
      memctx_check_failed ("a context used by a thread that does not own it", ctx);
      return false;
    }
  return true;
}
#endif /* !NDEBUG */

static void
memctx_attach_block (MEMCTX * ctx, MEMCTX_BLOCK * blk)
{
  blk->owner = ctx;
  blk->prev = NULL;
  blk->next = ctx->blocks;
  if (ctx->blocks != NULL)
    {
      ctx->blocks->prev = blk;
    }
  ctx->blocks = blk;
  ctx->mem_allocated += MEMCTX_SLOT_BYTES (blk->nslots);
}

static void
memctx_detach_block (MEMCTX * ctx, MEMCTX_BLOCK * blk)
{
  if (blk->prev != NULL)
    {
      blk->prev->next = blk->next;
    }
  else
    {
      ctx->blocks = blk->next;
    }
  if (blk->next != NULL)
    {
      blk->next->prev = blk->prev;
    }
  blk->next = NULL;
  blk->prev = NULL;
  ctx->mem_allocated -= MEMCTX_SLOT_BYTES (blk->nslots);
}

static void
memctx_setup (MEMCTX * ctx, MEMCTX * parent, const char *name, int kind, MEMCTX_THREAD * ts, uint16_t flags)
{
  memset (ctx, 0, sizeof (*ctx));
  ctx->kind = (uint8_t) kind;
  ctx->flags = flags;
  ctx->magic = MEMCTX_MAGIC;
  /* a GENERAL reset must also empty the free lists, so it never takes the rewind-only path */
  ctx->reset_slow = (kind == MEMCTX_GENERAL);
  ctx->name = name;
  ctx->ts = ts;
  /* per thread, not a server-wide atomic every query and scan would contend on (COH-01) */
  ctx->serial = ++ts->serial_counter;
  ctx->mmon_stat = memctx_mmon_stat_of (name);
  if (parent != NULL)
    {
      ctx->parent = parent;
      ctx->next_sibling = parent->first_child;
      if (parent->first_child != NULL)
	{
	  parent->first_child->prev_sibling = ctx;
	}
      parent->first_child = ctx;
      /* the parent's reset now has a child to delete */
      parent->reset_slow = true;
    }
  ts->live_contexts++;
}

/*
 * memctx_init () - start a context in storage the caller owns (a local variable for a context as long as a call)
 *   return: NO_ERROR, or ER_FAILED when contexts are off: the caller goes on without one
 *   ctx(out): the context
 *   parent(in): its parent, NULL for a root; deleting the parent deletes it
 *   name(in): a string that lives as long as the process (the memory monitor shows it)
 *   kind(in): MEMCTX_GENERAL or MEMCTX_ROW
 *   thread_p(in): the owning thread, when there is no parent
 */
int
memctx_init (MEMCTX * ctx, MEMCTX * parent, const char *name, MEMCTX_KIND kind, THREAD_ENTRY * thread_p)
{
  if (ctx == NULL || (kind != MEMCTX_GENERAL && kind != MEMCTX_ROW) || memctx_ensure_backend () <= 0)
    {
      return ER_FAILED;
    }
#if !defined (NDEBUG)
  if (parent != NULL && !memctx_check_ctx (parent, "init"))
    {
      return ER_FAILED;
    }
#endif /* !NDEBUG */
  memctx_setup (ctx, parent, name, kind, (parent != NULL) ? parent->ts : memctx_get_thread_state (thread_p),
		MEMCTX_FLAG_EMBEDDED);
  return NO_ERROR;
}

/*
 * memctx_create () - create a context
 *   return: the context, or NULL when contexts are off or no memory is left (no error set: the caller goes on without)
 *   parent(in): its parent, which also holds the MEMCTX; NULL for a root, which holds it in its own first block
 *   name(in): a string that lives as long as the process (the memory monitor shows it)
 *   kind(in): MEMCTX_GENERAL or MEMCTX_ROW
 *   thread_p(in): the owning thread, when there is no parent
 */
MEMCTX *
memctx_create (MEMCTX * parent, const char *name, MEMCTX_KIND kind, THREAD_ENTRY * thread_p)
{
  MEMCTX_THREAD *ts;
  MEMCTX_BLOCK *blk;
  MEMCTX *ctx;
  char *start;

  if ((kind != MEMCTX_GENERAL && kind != MEMCTX_ROW) || memctx_ensure_backend () <= 0)
    {
      return NULL;
    }

  if (parent != NULL)
    {
      ctx = (MEMCTX *) memctx_alloc (parent, sizeof (MEMCTX));
      if (ctx == NULL)
	{
	  return NULL;
	}
      memctx_setup (ctx, parent, name, kind, parent->ts, MEMCTX_FLAG_FROM_PARENT);
      return ctx;
    }

  ts = memctx_get_thread_state (thread_p);
  blk = memctx_block_get (ts, kind, 1, memctx_mmon_stat_of (name));
  if (blk == NULL)
    {
      return NULL;
    }
  ctx = (MEMCTX *) ((char *) blk + MEMCTX_BLOCK_HEADER_SIZE);
  memctx_setup (ctx, NULL, name, kind, ts, MEMCTX_FLAG_SELF_HOSTED);
  memctx_attach_block (ctx, blk);
  ctx->keeper = blk;
  /* the chunks start past the MEMCTX, at the offset their kind needs to keep the user memory aligned */
  start = (char *) blk + MEMCTX_ALIGN_UP (MEMCTX_BLOCK_HEADER_SIZE + sizeof (MEMCTX));
  if (kind == MEMCTX_GENERAL)
    {
      start += MEMCTX_CHUNK_HEADER_SIZE;
    }
  ctx->bump_ptr = start;
  ctx->reset_ptr = start;
  ctx->bump_end = memctx_block_end (blk);
  return ctx;
}

static void
memctx_run_callbacks (MEMCTX * ctx)
{
  while (ctx->callbacks != NULL)
    {
      MEMCTX_CALLBACK *cb = ctx->callbacks;

      /* the callback may live in the context it is called for: unlink it first */
      ctx->callbacks = cb->next;
      cb->func (cb->arg);
    }
}

/*
 * memctx_register_reset_callback () - call func (arg) before the next reset or the delete of ctx releases its memory
 *   cb(in): storage for the registration, which may be allocated from ctx itself
 *
 * Callbacks run the latest first, once: a reset forgets them.
 */
void
memctx_register_reset_callback (MEMCTX * ctx, MEMCTX_CALLBACK * cb, void (*func) (void *), void *arg)
{
  cb->func = func;
  cb->arg = arg;
  cb->next = ctx->callbacks;
  ctx->callbacks = cb;
  ctx->reset_slow = true;
}

/*
 * memctx_reset_slow () - memctx_reset () beyond a rewind: delete the children, call the callbacks, release every block
 *			  but the first, empty the free lists
 */
void
memctx_reset_slow (MEMCTX * ctx)
{
  MEMCTX_BLOCK *blk, *next;

#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "reset"))
    {
      return;
    }
#endif /* !NDEBUG */

  while (ctx->first_child != NULL)
    {
      memctx_delete (ctx->first_child);
    }
  memctx_run_callbacks (ctx);

#if !defined (NDEBUG)
  if (ctx->keeper != NULL)
    {
      /* what the rows of the first block held reads as the pattern from now on */
      char *high = (memctx_bump_block (ctx) == ctx->keeper) ? ctx->bump_ptr : memctx_block_end (ctx->keeper);

      memset (ctx->reset_ptr, MEMCTX_POISON, high - ctx->reset_ptr);
    }
#endif /* !NDEBUG */

  for (blk = ctx->blocks; blk != NULL; blk = next)
    {
      next = blk->next;
      if (blk != ctx->keeper)
	{
	  memctx_detach_block (ctx, blk);
	  memctx_block_put (ctx->ts, blk);
	}
    }
  memset (ctx->freelist, 0, sizeof (ctx->freelist));
  if (ctx->keeper != NULL)
    {
      ctx->bump_ptr = ctx->reset_ptr;
      ctx->bump_end = memctx_block_end (ctx->keeper);
    }
  else
    {
      ctx->bump_ptr = NULL;
      ctx->bump_end = NULL;
    }
  ctx->last_alloc = NULL;
  ctx->reset_slow = (ctx->kind == MEMCTX_GENERAL);
}

/*
 * memctx_delete () - delete a context and its children, after calling their callbacks; everything they allocated goes
 */
void
memctx_delete (MEMCTX * ctx)
{
  MEMCTX_BLOCK *blk, *next, *host = NULL;
  MEMCTX_THREAD *ts;
  uint16_t flags;

  if (ctx == NULL)
    {
      return;
    }
#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "delete"))
    {
      return;
    }
#endif /* !NDEBUG */

  while (ctx->first_child != NULL)
    {
      memctx_delete (ctx->first_child);
    }
  memctx_run_callbacks (ctx);

  ts = ctx->ts;
  if (ts->current == ctx)
    {
      /* the switched window was not closed: db_private_alloc () must not take from a deleted context */
#if !defined (NDEBUG)
      memctx_check_failed ("deleting the current context", ctx);
#endif /* !NDEBUG */
      ts->current = NULL;
    }
  if (ts->query == ctx)
    {
      ts->query = NULL;
    }

  for (blk = ctx->blocks; blk != NULL; blk = next)
    {
      next = blk->next;
      if ((ctx->flags & MEMCTX_FLAG_SELF_HOSTED) && blk == ctx->keeper)
	{
	  /* holds the MEMCTX itself: last */
	  host = blk;
	  continue;
	}
      memctx_detach_block (ctx, blk);
      memctx_block_put (ts, blk);
    }

  if (ctx->parent != NULL)
    {
      if (ctx->prev_sibling != NULL)
	{
	  ctx->prev_sibling->next_sibling = ctx->next_sibling;
	}
      else
	{
	  ctx->parent->first_child = ctx->next_sibling;
	}
      if (ctx->next_sibling != NULL)
	{
	  ctx->next_sibling->prev_sibling = ctx->prev_sibling;
	}
    }
  ts->live_contexts--;

  flags = ctx->flags;
  ctx->magic = MEMCTX_MAGIC_DEAD;
  ctx->bump_ptr = NULL;
  ctx->bump_end = NULL;
  ctx->blocks = NULL;
  ctx->keeper = NULL;
  ctx->reset_slow = true;

  if (flags & MEMCTX_FLAG_FROM_PARENT)
    {
      memctx_free (ctx);
    }
  else if (host != NULL)
    {
      memctx_block_put (ts, host);
    }
}

/* ---------------------------------------------------------------------------------------- */
/* allocation */

#if !defined (NDEBUG)
/* the error log line of a debug build at each power of two of the allocations above 1 MiB */
static void
memctx_debug_log_large (INT64 n, size_t size)
{
  er_log_debug (ARG_FILE_LINE, "memory context: %lld allocations above 1 MiB so far (this one %zu bytes)",
		(long long) n, size);
}
#endif /* !NDEBUG */

/*
 * memctx_large_request_refused () - whether a request that takes a block of its own is left to the private heap
 *				     (above memctx_bypass_size); a debug build counts the requests above 1 MiB and the
 *				     refused ones (memctx_debug_large_alloc_count (), memctx_debug_bypass_count (), and the
 *				     memory monitor's "memctx:(debug) ..." stats)
 */
static bool
memctx_large_request_refused (size_t size)
{
#if !defined (NDEBUG)
  if (size > ((size_t) 1 << 20))
    {
      INT64 n = ATOMIC_INC_64 (&memctx_Debug_large_allocs.value, 1);

      memctx_mmon_add (memctx_mmon_debug_stat (0), 1);
      if ((n & (n - 1)) == 0)
	{
	  memctx_debug_log_large (n, size);
	}
    }
  if (memctx_bypasses (size))
    {
      ATOMIC_INC_64 (&memctx_Debug_bypassed.value, 1);
      memctx_mmon_add (memctx_mmon_debug_stat (1), 1);
    }
#endif /* !NDEBUG */
  return memctx_bypasses (size);
}

static void *
memctx_row_alloc (MEMCTX * ctx, size_t size)
{
  const size_t need = MEMCTX_ALIGN_UP (size | 1);
  MEMCTX_BLOCK *blk;
  char *p;

  if (need < size)
    {
      return NULL;		/* overflow */
    }
  if (need <= (size_t) (ctx->bump_end - ctx->bump_ptr))
    {
      p = ctx->bump_ptr;
      ctx->bump_ptr += need;
      ctx->last_alloc = p;
      return p;
    }

  if (need > MEMCTX_SLOT_SIZE - MEMCTX_BLOCK_HEADER_SIZE || (need > MEMCTX_ROW_MAX_BUMP && ctx->keeper != NULL))
    {
      /* a block of its own, released with the others at the next reset, rather than leave most of the current block
       * unused; the first allocation of a context that fits a block takes a normal one, which the resets keep */
      if (memctx_large_request_refused (size))
	{
	  return NULL;
	}
      blk = memctx_block_get (ctx->ts, MEMCTX_ROW,
			      memctx_run_slots ((MEMCTX_BLOCK_HEADER_SIZE + need + MEMCTX_SLOT_SIZE - 1)
						>> MEMCTX_SLOT_SHIFT), ctx->mmon_stat);
      if (blk == NULL)
	{
	  return NULL;
	}
      blk->large = 1;
      memctx_attach_block (ctx, blk);
      ctx->reset_slow = true;
      return (char *) blk + MEMCTX_BLOCK_HEADER_SIZE;
    }

  blk = memctx_block_get (ctx->ts, MEMCTX_ROW, 1, ctx->mmon_stat);
  if (blk == NULL)
    {
      return NULL;
    }
  memctx_attach_block (ctx, blk);
  ctx->bump_ptr = memctx_block_data (blk, MEMCTX_ROW);
  ctx->bump_end = memctx_block_end (blk);
  if (ctx->keeper == NULL)
    {
      ctx->keeper = blk;
      ctx->reset_ptr = ctx->bump_ptr;
    }
  else
    {
      ctx->reset_slow = true;
    }
  p = ctx->bump_ptr;
  ctx->bump_ptr += need;
  ctx->last_alloc = p;
  return p;
}

static void *
memctx_general_alloc (MEMCTX * ctx, size_t size)
{
  MEMCTX_BLOCK *blk;
  MEMCTX_CHUNK *chunk;
  size_t total;
  int cls;
  void *p;

  if (size > MEMCTX_MAX_SMALL)
    {
      /* a large chunk: a block of its own, which goes back to the thread's cache as soon as the chunk is freed */
      if (memctx_large_request_refused (size))
	{
	  return NULL;
	}
      blk = memctx_block_get (ctx->ts, MEMCTX_GENERAL,
			      memctx_run_slots ((MEMCTX_LARGE_CHUNK_OFFSET + MEMCTX_CHUNK_HEADER_SIZE + size
						 + MEMCTX_SLOT_SIZE - 1) >> MEMCTX_SLOT_SHIFT), ctx->mmon_stat);
      if (blk == NULL)
	{
	  return NULL;
	}
      blk->large = 1;
      memctx_attach_block (ctx, blk);
      chunk = (MEMCTX_CHUNK *) ((char *) blk + MEMCTX_LARGE_CHUNK_OFFSET);
      chunk->cls = MEMCTX_CLASS_LARGE;
      chunk->check = MEMCTX_CHUNK_LIVE;
      return (char *) chunk + MEMCTX_CHUNK_HEADER_SIZE;
    }

  cls = memctx_size_class (size);
  p = ctx->freelist[cls];
  if (p != NULL)
    {
      chunk = (MEMCTX_CHUNK *) ((char *) p - MEMCTX_CHUNK_HEADER_SIZE);
#if !defined (NDEBUG)
      if (chunk->check != MEMCTX_CHUNK_FREED || chunk->cls != (uint32_t) cls)
	{
	  memctx_check_failed ("a free list holds a chunk that is not free", p);
	  return NULL;
	}
#endif /* !NDEBUG */
      ctx->freelist[cls] = *(void **) p;
      chunk->check = MEMCTX_CHUNK_LIVE;
      return p;
    }

  total = MEMCTX_CLASS_SIZE (cls);
  if (total > (size_t) (ctx->bump_end - ctx->bump_ptr))
    {
      /* the rest of the current block is left unused: a chunk never spans two blocks */
      blk = memctx_block_get (ctx->ts, MEMCTX_GENERAL, 1, ctx->mmon_stat);
      if (blk == NULL)
	{
	  return NULL;
	}
      memctx_attach_block (ctx, blk);
      ctx->bump_ptr = memctx_block_data (blk, MEMCTX_GENERAL);
      ctx->bump_end = memctx_block_end (blk);
      if (ctx->keeper == NULL)
	{
	  ctx->keeper = blk;
	  ctx->reset_ptr = ctx->bump_ptr;
	}
    }
  chunk = (MEMCTX_CHUNK *) ctx->bump_ptr;
  ctx->bump_ptr += total;
  chunk->cls = (uint32_t) cls;
  chunk->check = MEMCTX_CHUNK_LIVE;
  return (char *) chunk + MEMCTX_CHUNK_HEADER_SIZE;
}

/*
 * memctx_alloc_slow () - memctx_alloc () when the current block has no room or the free list is empty (and every
 *			  allocation of a debug build)
 */
void *
memctx_alloc_slow (MEMCTX * ctx, size_t size)
{
#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "alloc"))
    {
      return NULL;
    }
#endif /* !NDEBUG */
  /* a request above memctx_bypass_size is refused (memctx_large_request_refused ()) in the large paths below */
  return (ctx->kind == MEMCTX_ROW) ? memctx_row_alloc (ctx, size) : memctx_general_alloc (ctx, size);
}

/*
 * memctx_free_general () - memctx_free () of a pointer that is not a row context's
 *
 * A pointer whose run went back to the system (MEMCTX_KIND_NONE) is a late free of a released value: nothing to do.
 */
void
memctx_free_general (void *ptr)
{
  MEMCTX_BLOCK *blk = memctx_block_of (ptr);
  MEMCTX_CHUNK *chunk = (MEMCTX_CHUNK *) ((char *) ptr - MEMCTX_CHUNK_HEADER_SIZE);
  MEMCTX *ctx;
  int cls;

  if (blk->kind != MEMCTX_GENERAL)
    {
      return;
    }
  ctx = blk->owner;
  if (ctx == NULL)
    {
      /* the chunk's context let its block go: a free after the context's reset or delete */
#if !defined (NDEBUG)
      memctx_check_failed ("a free of a chunk whose context released its block", ptr);
#endif /* !NDEBUG */
      return;
    }
#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "free"))
    {
      return;
    }
  if (chunk->check == MEMCTX_CHUNK_FREED)
    {
      memctx_check_failed ("a double free", ptr);
      return;
    }
  if (chunk->check != MEMCTX_CHUNK_LIVE)
    {
      memctx_check_failed ("a free of a pointer that is no chunk", ptr);
      return;
    }
  chunk->check = MEMCTX_CHUNK_FREED;
#endif /* !NDEBUG */

  if (chunk->cls == MEMCTX_CLASS_LARGE)
    {
      memctx_detach_block (ctx, blk);
      memctx_block_put (ctx->ts, blk);
      return;
    }
  cls = (int) chunk->cls;
  if (cls >= MEMCTX_NUM_CLASSES)
    {
#if !defined (NDEBUG)
      memctx_check_failed ("a free of a pointer that is no chunk", ptr);
#endif /* !NDEBUG */
      return;
    }
#if !defined (NDEBUG)
  memset ((char *) ptr + sizeof (void *), MEMCTX_POISON,
	  MEMCTX_CLASS_SIZE (cls) - MEMCTX_CHUNK_HEADER_SIZE - sizeof (void *));
#endif /* !NDEBUG */
  *(void **) ptr = ctx->freelist[cls];
  ctx->freelist[cls] = ptr;
}

/*
 * memctx_realloc_ptr () - resize a pointer a context returned, in its own context
 *   return: the new pointer (the old one if it still fits), NULL when no memory is left (the old one stays valid)
 *
 * A row pointer grows in place when it is the context's latest allocation; otherwise the new memory takes as many
 * bytes from the old as the old block holds after it (a row allocation does not record its size).
 */
void *
memctx_realloc_ptr (void *ptr, size_t size)
{
  MEMCTX_BLOCK *blk = memctx_block_of (ptr);
  MEMCTX *ctx = blk->owner;
  void *new_ptr;
  size_t cap;

  if (blk->kind == MEMCTX_KIND_NONE || ctx == NULL)
    {
#if !defined (NDEBUG)
      memctx_check_failed ("a realloc of a pointer whose context released it", ptr);
#endif /* !NDEBUG */
      return NULL;
    }
#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "realloc"))
    {
      return NULL;
    }
#endif /* !NDEBUG */

  if (blk->kind == MEMCTX_ROW)
    {
      char *end = memctx_block_end (blk);

      if (!blk->large && blk == memctx_bump_block (ctx))
	{
	  if ((char *) ptr == ctx->last_alloc)
	    {
	      const size_t need = MEMCTX_ALIGN_UP (size | 1);

	      if (need >= size && need <= (size_t) (ctx->bump_end - (char *) ptr))
		{
		  ctx->bump_ptr = (char *) ptr + need;
		  return ptr;
		}
	    }
	  end = ctx->bump_ptr;
	}
      new_ptr = memctx_alloc (ctx, size);
      if (new_ptr != NULL)
	{
	  cap = (size_t) (end - (char *) ptr);
	  memcpy (new_ptr, ptr, (size < cap) ? size : cap);
	}
      return new_ptr;
    }

  {
    const MEMCTX_CHUNK *chunk = (const MEMCTX_CHUNK *) ((char *) ptr - MEMCTX_CHUNK_HEADER_SIZE);

    cap = (chunk->cls == MEMCTX_CLASS_LARGE) ? (size_t) (memctx_block_end (blk) - (char *) ptr)
      : MEMCTX_CLASS_SIZE (chunk->cls) - MEMCTX_CHUNK_HEADER_SIZE;
  }
  if (size <= cap)
    {
      return ptr;
    }
  new_ptr = memctx_alloc (ctx, size);
  if (new_ptr != NULL)
    {
      memcpy (new_ptr, ptr, cap);
      memctx_free_general (ptr);
    }
  return new_ptr;
}

/*
 * memctx_usable_size () - the bytes a context's pointer may hold: its class, or its block, for a GENERAL chunk; for a row
 *			   allocation, which records no size, what its block holds after it (up to the bump pointer in
 *			   the block the context bumps from) -- the bytes a move of the pointer must copy
 */
size_t
memctx_usable_size (const void *ptr)
{
  MEMCTX_BLOCK *blk = memctx_block_of (ptr);

  if (blk->kind == MEMCTX_GENERAL)
    {
      const MEMCTX_CHUNK *chunk = (const MEMCTX_CHUNK *) ((const char *) ptr - MEMCTX_CHUNK_HEADER_SIZE);

      return (chunk->cls == MEMCTX_CLASS_LARGE) ? (size_t) (memctx_block_end (blk) - (const char *) ptr)
	: MEMCTX_CLASS_SIZE (chunk->cls) - MEMCTX_CHUNK_HEADER_SIZE;
    }
  if (blk->kind == MEMCTX_ROW && blk->owner != NULL)
    {
      if (!blk->large && blk == memctx_bump_block (blk->owner))
	{
	  return (size_t) (blk->owner->bump_ptr - (const char *) ptr);
	}
      return (size_t) (memctx_block_end (blk) - (const char *) ptr);
    }
  return 0;
}

/*
 * memctx_realloc () - realloc in a context: a NULL pointer allocates from ctx, any other is resized where it lives
 */
void *
memctx_realloc (MEMCTX * ctx, void *ptr, size_t size)
{
  if (ptr == NULL)
    {
      return memctx_alloc (ctx, size);
    }
  assert (memctx_owns_ptr (ptr) && memctx_block_of (ptr)->owner == ctx);
  return memctx_realloc_ptr (ptr, size);
}

/*
 * memctx_switch () - make ctx the context db_private_alloc () takes from on the thread; returns the one it replaces
 */
MEMCTX *
memctx_switch (THREAD_ENTRY * thread_p, MEMCTX * ctx)
{
  return memctx_thread_switch (memctx_get_thread_state (thread_p), ctx);
}

/* ---------------------------------------------------------------------------------------- */
/* accounting: block granular, so that a block coming or going is the only thing that counts */

/*
 * memctx_mem_allocated () - bytes of the blocks a context holds, with its descendants' when recurse
 */
size_t
memctx_mem_allocated (const MEMCTX * ctx, bool recurse)
{
  size_t total;
  const MEMCTX *child;

  if (ctx == NULL)
    {
      return 0;
    }
  total = ctx->mem_allocated;
  if (recurse)
    {
      for (child = ctx->first_child; child != NULL; child = child->next_sibling)
	{
	  total += memctx_mem_allocated (child, true);
	}
    }
  return total;
}

/* bytes of the blocks every context of the server holds: exact for the calling thread, within MEMCTX_ACCOUNT_BATCH
 * for each other thread (memctx_account ()) */
size_t
memctx_server_mem_allocated (void)
{
  memctx_account_flush (memctx_get_thread_state (NULL));
  return (size_t) ATOMIC_INC_64 (&memctx_Server_in_use.value, 0);
}

/* bytes of the runs every thread cache of the server holds (kept and pending), as precise as the above */
size_t
memctx_server_mem_cached (void)
{
  memctx_account_flush (memctx_get_thread_state (NULL));
  return (size_t) ATOMIC_INC_64 (&memctx_Server_cached.value, 0);
}

/* debug builds: context allocations above 1 MiB since the start (memctx_large_request_refused ()); 0 in release */
uint64_t
memctx_debug_large_alloc_count (void)
{
#if !defined (NDEBUG)
  return (uint64_t) ATOMIC_INC_64 (&memctx_Debug_large_allocs.value, 0);
#else /* NDEBUG */
  return 0;
#endif /* NDEBUG */
}

/* debug builds: requests above memctx_bypass_size left to the private heap since the start; 0 in release */
uint64_t
memctx_debug_bypass_count (void)
{
#if !defined (NDEBUG)
  return (uint64_t) ATOMIC_INC_64 (&memctx_Debug_bypassed.value, 0);
#else /* NDEBUG */
  return 0;
#endif /* NDEBUG */
}
