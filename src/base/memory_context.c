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
 *             takes its blocks without a system call or a lock; the runs beyond that wait, still reusable, until the
 *             end of the outermost execution and then go back together.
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
#include <unistd.h>
#endif /* !WINDOWS */

#include "memory_context.h"
#include "error_manager.h"
#include "storage_common.h"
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
#define MEMCTX_MAGIC_LAZY 0x4d434c5aU	/* "MCLZ": memctx_init_lazy (), not set up until its first use */
#define MEMCTX_BLOCK_MAGIC 0x4d43424bU	/* "MCBK" */
#define MEMCTX_CHUNK_LIVE 0x4c56U	/* "LV" */
#define MEMCTX_CHUNK_FREED 0x4652U	/* "FR" */
#define MEMCTX_LARGE_MAGIC 0x4d43544c41524745ULL	/* "MCTLARGE" */
#define MEMCTX_LARGE_DEAD 0x4d43544c44454144ULL	/* "MCTLDEAD" */
#define MEMCTX_POISON 0x7f

#define MEMCTX_FLAG_EMBEDDED 0x1	/* the caller owns the MEMCTX storage (memctx_init ()) */
#define MEMCTX_FLAG_FROM_PARENT 0x2	/* the MEMCTX storage is a chunk of the parent */
#define MEMCTX_FLAG_SELF_HOSTED 0x4	/* the MEMCTX storage sits in the context's own first block */
/* MEMCTX_FLAG_TRACKED 0x8, MEMCTX_FLAG_REQUEST 0x10: memory_context.h */

/* the range is made writable this many slots (4 MiB) at a time */
#define MEMCTX_COMMIT_SLOTS 64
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
  size_t hwm;			/* the slots from here up were never handed out */
  size_t committed;		/* the slots below this are writable */
  size_t cache_cap;		/* bytes of runs a thread keeps (memctx_thread_cache_size) */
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
size_t memctx_Bypass_size = (size_t) 1024 * 1024;
size_t memctx_Request_max_chunk = (size_t) 1024 * 1024;
#if defined (SA_MODE)
MEMCTX_THREAD memctx_Sa_thread;
#endif /* SA_MODE */

static pthread_mutex_t memctx_Backend_lock = PTHREAD_MUTEX_INITIALIZER;
static MEMCTX_BACKEND memctx_Backend;
static MEMCTX_COUNTER memctx_Server_in_use;	/* bytes of the blocks and large chunks contexts hold */
static MEMCTX_COUNTER memctx_Server_cached;	/* bytes of the runs thread caches hold */

/*
 * The server's work memory S = memctx_Server_in_use + memctx_Server_reserved: what contexts hold, and what the
 * operators that keep their memory outside contexts reserved (the hash join's tables, memoize, the subquery cache, the
 * hash GROUP BY's table -- memctx_grant_reserve ()).  It is what the safety net reads (memctx_grant_compute ()): past
 * half of the limit L, the grants an operator takes when it starts get smaller, so that the operators starting then
 * spill earlier instead of the server growing past L.
 *
 * Shared state contract (CBRD-28848 phase 2; tla/base/memctx_budget models it):
 *   invariant    (I1) memctx_Server_reserved plus every thread's delta_reserved equals the sum of the reservations of
 *                the grants alive, at every moment.  A grant's reservation goes back to 0 exactly once, in
 *                memctx_grant_release (), which its operator's clear calls on every exit (the end, an error, an
 *                interrupt, a clone reused by the next execution); a thread's outermost execution ends with its
 *                delta added (memctx_thread_trim ()), so with no query running the counter holds no reservation.
 *                (I2) a grant lies in [floor, ceiling] (memctx_grant_compute ()); with a query budget Q the grants an
 *                execution holds at once sum to at most Q + floor x their number.
 *                (I3) the memory of a context (its blocks, its large chunks) is allocated, freed, reset and deleted by
 *                the thread that owns the context only: phase 2 adds no cross-thread free.  What one thread allocates
 *                and another frees (the hash join's chunks and exchange batches) stays malloc'd and is reserved by
 *                the operator's thread.
 *   concurrency  each thread writes its own deltas only and adds one to the shared counter with one atomic add when
 *                it passes MEMCTX_ACCOUNT_BATCH, or when the thread trims; a grant reads both counters once, plain
 *                (relaxed) loads, no lock.  A budget is read and written by the thread of its execution only:
 *                parallel workers take no grant from a budget, and reserve nothing for an operator the main thread
 *                started (it reserves for them: the hash join's grant covers its workers' memory).
 *   relaxation   S lags the truth by up to MEMCTX_ACCOUNT_BATCH per thread and counter, and a reservation is an
 *                operator's estimate or its ceiling; what that changes is how early a new grant shrinks (how early
 *                an operator spills), never a result or an error.
 */
static MEMCTX_COUNTER memctx_Server_reserved;	/* bytes the grants' reservations hold */
static volatile UINT64 memctx_Server_limit_auto;	/* L when memctx_server_work_mem_limit is 0: computed once */
#if !defined (NDEBUG)
static MEMCTX_COUNTER memctx_Debug_bypassed;	/* requests above memctx_bypass_size, left to the private heap */
#endif /* !NDEBUG */
/* frees and reallocs of a context's chunk refused since the start: on a thread that does not own its context, or of
 * an older epoch of its context (memctx_free_checked ()) -- each a caller's bug the contract forbids */
static MEMCTX_COUNTER memctx_Foreign_frees;
/* memctx_request_context: brackets open the request context (memctx_request_begin ()); set with the backend */
static bool memctx_Request_enabled = false;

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
static void *memctx_large_new (MEMCTX * ctx, size_t size, bool zero);
static void memctx_free_large_all (MEMCTX * ctx);
static void memctx_delete_tree (MEMCTX * ctx);
static void memctx_chunk_release (MEMCTX * ctx, MEMCTX_BLOCK * blk, void *ptr);
static void memctx_thread_return_cache (MEMCTX_THREAD * ts);
static void memctx_reserve (MEMCTX_THREAD * ts, int64_t delta);
static UINT64 memctx_memory_base_now (void);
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
/* the debug count of the refused requests as a memory monitor stat (a count, not bytes) */
static int
memctx_mmon_bypass_stat (void)
{
#if defined (SERVER_MODE) && !defined (WINDOWS)
  static int stat = -2;

  if (stat == -2 && mmon_is_memory_monitor_enabled ())
    {
      stat = mmon_get_named_stat_id ("memctx:(debug) requests over memctx_bypass_size, count");
    }
  return (stat >= 0) ? stat : -1;
#else /* SERVER_MODE && !WINDOWS */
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
  /* 0: from the conf (memctx_reserve_compute ()), as the automatic work memory limit is */
  config->reserve_size =
    (size_t) memctx_reserve_compute (memctx_memory_base_now (),
				     (UINT64) prm_get_bigint_value (PRM_ID_MEMCTX_SERVER_WORK_MEM_LIMIT),
				     (UINT64) prm_get_bigint_value (PRM_ID_MEMCTX_RESERVE_SIZE));
  config->thread_cache_size = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_THREAD_CACHE_SIZE);
  config->bypass_size = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_BYPASS_SIZE);
  config->request_context = prm_get_bool_value (PRM_ID_MEMCTX_REQUEST_CONTEXT);
  config->request_max_chunk = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_REQUEST_MAX_CHUNK);
#if !defined (NDEBUG)
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      /* a debug build asked to allocate with the system's malloc (to debug with its tools): no contexts either */
      config->enable = false;
    }
#endif /* !NDEBUG */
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
  memctx_Bypass_size = config->bypass_size;
  memctx_Request_enabled = config->request_context;
  /* 0: the request context takes what any context takes; never below the size classes, which it always serves (a
   * request above the largest class is the first the check sees: memctx_general_alloc ()) */
  memctx_Request_max_chunk = config->request_max_chunk;
  if (memctx_Request_max_chunk == 0 || memctx_Request_max_chunk > memctx_Bypass_size)
    {
      memctx_Request_max_chunk = memctx_Bypass_size;
    }
  else if (memctx_Request_max_chunk < MEMCTX_MAX_SMALL)
    {
      memctx_Request_max_chunk = MEMCTX_MAX_SMALL;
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
      /* whole commit steps (memctx_range_commit ()) */
      nslots -= nslots % MEMCTX_COMMIT_SLOTS;

      /* no access and no swap reservation: the range costs address space only until a slot is made writable.  A slot
       * more than asked for, to align the first slot: memctx_block_of () masks a pointer down to its slot */
      addr = mmap (NULL, MEMCTX_SLOT_BYTES (nslots + 1), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (addr != MAP_FAILED)
	{
	  char *base = (char *) (((uintptr_t) addr + MEMCTX_SLOT_SIZE - 1) & ~(uintptr_t) (MEMCTX_SLOT_SIZE - 1));

#if defined (MADV_DONTDUMP)
	  /* a core holds the slots made writable (memctx_range_commit ()), not the whole reservation */
	  (void) madvise (addr, MEMCTX_SLOT_BYTES (nslots + 1), MADV_DONTDUMP);
#endif /* MADV_DONTDUMP */
	  memctx_Backend.base = base;
	  memctx_Backend.nslots = nslots;
	  memctx_Backend.hwm = 0;
	  memctx_Backend.committed = 0;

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
  if (memctx_initialize_backend (&config) == NO_ERROR)
    {
      /* once at the start, as a rule (two threads starting together may both say it) */
      er_log_debug (ARG_FILE_LINE, "memory context: %zu bytes of address space reserved (memctx_reserve_size: %zu)",
		    MEMCTX_SLOT_BYTES (memctx_Backend.nslots), config.reserve_size);
    }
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

/* make the slots below upto_slot writable, MEMCTX_COMMIT_SLOTS at a time; under memctx_Backend_lock */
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
  if (target > memctx_Backend.nslots)
    {
      target = memctx_Backend.nslots;
    }
  from = memctx_Backend.base + MEMCTX_SLOT_BYTES (memctx_Backend.committed);
  if (mprotect (from, MEMCTX_SLOT_BYTES (target - memctx_Backend.committed), PROT_READ | PROT_WRITE) != 0)
    {
      /* strict overcommit refused the charge: the request fails, the caller falls back */
      return false;
    }
#if defined (MADV_NOHUGEPAGE)
  /* a block costs the 4 KiB pages it writes, not a whole huge page: a context often writes a few KiB of its first
   * block, and 64 such contexts held 4 MiB of transparent huge pages against 256 KiB of 4 KiB pages, with no
   * allocation pattern measurably faster on huge pages (memory_context.bench) */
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
 * memctx_coalesce () - merge adjacent free GENERAL runs; under memctx_Backend_lock
 *   return: whether a longer run came out of it
 *   k(in): the kind's index (kind - 1); ROW runs never merge
 *
 * Only when the range has no fresh slot left, and only GENERAL runs.  A slot that once started a ROW run must read as a
 * ROW header (or zero, once its pages went back) for as long as the server runs: a late free of a row value reads the
 * header of the slot the value lies in (memory_context.h).  Merged with its neighbour, such a slot would become the
 * inside of a longer run, whose bytes are some later value's -- read as a header, they could name a GENERAL block and
 * send the free into a free list nobody owns.  Splitting a free run is harmless: a run's first slot stays a first
 * slot.  A ROW request the free runs cannot serve without merging takes the private heap (memctx_alloc () returns
 * NULL).  A late free of a GENERAL chunk is a caller's bug either way.
 */
static bool
memctx_coalesce (int k)
{
  MEMCTX_FREE_RUN *all;
  int i, n = 0, m;
  bool merged = false;

  if (k != MEMCTX_GENERAL - 1)
    {
      return false;
    }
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
  MEMCTX_RUN_LIST *list;
  MEMCTX_FREE_RUN run;
  bool coalesced = false;
  uint32_t n;
  int i;

  pthread_mutex_lock (&memctx_Backend_lock);
retry:
  /* a run of the exact length, else the shortest longer one split */
  for (n = nslots; n <= MEMCTX_GLOBAL_EXACT_RUNS; n++)
    {
      list = &memctx_Backend.free_runs[k][n];
      if (list->n > 0)
	{
	  run = list->runs[--list->n];
	  goto found;
	}
    }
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
  /* fresh slots, which take this kind from now on */
  if (memctx_Backend.hwm + nslots <= memctx_Backend.nslots && memctx_range_commit (memctx_Backend.hwm + nslots))
    {
      run.slot = (uint32_t) memctx_Backend.hwm;
      run.nslots = nslots;
      memctx_Backend.hwm += nslots;
      goto found;
    }
  /* merging free runs is for GENERAL runs only (memctx_coalesce ()) */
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
  if (ts->delta_reserved != 0)
    {
      ATOMIC_INC_64 (&memctx_Server_reserved.value, (INT64) ts->delta_reserved);
      ts->delta_reserved = 0;
    }
}

/*
 * memctx_reserve () - a reservation of the thread of ts grows or shrinks by delta: exact in the thread's own sum (the
 *		       leak check), batched into the server's total as the block counts are (memctx_account ())
 */
static void
memctx_reserve (MEMCTX_THREAD * ts, int64_t delta)
{
  ts->reserved += delta;
  ts->delta_reserved += delta;
  if (ts->delta_reserved >= MEMCTX_ACCOUNT_BATCH || ts->delta_reserved <= -MEMCTX_ACCOUNT_BATCH)
    {
      ATOMIC_INC_64 (&memctx_Server_reserved.value, (INT64) ts->delta_reserved);
      ts->delta_reserved = 0;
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

/*
 * memctx_flush_pending () - the thread's pending runs back to the system, in batches (memctx_return_runs ()), until no
 *			     more than target bytes are pending
 *   target(in): 0 at the trim (all go); MEMCTX_PENDING_FLUSH_BYTES / 2 when the pending runs grew past
 *		 MEMCTX_PENDING_FLUSH_BYTES during a query: the oldest of the longest runs go first, so the runs the query
 *		 keeps reusing are not given back only to be faulted in again
 */
static void
memctx_flush_pending (MEMCTX_THREAD * ts, size_t target)
{
  MEMCTX_BLOCK *batch[MEMCTX_RETURN_BATCH];
  int k, b, n = 0;

  for (b = MEMCTX_CACHE_MAX_RUN - 1; b >= 0 && ts->pending_bytes > target; b--)
    {
      for (k = 0; k < MEMCTX_CACHE_KINDS && ts->pending_bytes > target; k++)
	{
	  while (ts->pending[k][b] != NULL && ts->pending_bytes > target)
	    {
	      MEMCTX_BLOCK **link = &ts->pending[k][b];
	      MEMCTX_BLOCK *blk;
	      size_t bytes;

	      /* the oldest run of the list (runs are pushed at its head), not the one released last */
	      while ((*link)->next != NULL)
		{
		  link = &(*link)->next;
		}
	      blk = *link;
	      *link = NULL;
	      bytes = MEMCTX_SLOT_BYTES (blk->nslots);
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
 *   nslots(in): the run length: its header and the request, rounded up to whole slots
 */
static MEMCTX_BLOCK *
memctx_block_get (MEMCTX_THREAD * ts, int kind, uint32_t nslots, int mmon_stat)
{
  const int k = kind - 1;
  const size_t bytes = MEMCTX_SLOT_BYTES (nslots);
  MEMCTX_BLOCK *blk = NULL;

  if (nslots <= MEMCTX_CACHE_MAX_RUN)
    {
      const int b = (int) nslots - 1;

      if ((blk = ts->cache[k][b]) != NULL)
	{
	  ts->cache[k][b] = blk->next;
	  ts->cached_bytes -= bytes;
	}
      else if ((blk = ts->pending[k][b]) != NULL)
	{
	  ts->pending[k][b] = blk->next;
	  ts->pending_bytes -= bytes;
	}
    }
  if (blk != NULL)
    {
      memctx_account (ts, (int64_t) bytes, -(int64_t) bytes);
      memctx_mmon_add (memctx_mmon_cache_stat (), -(INT64) bytes);
    }
  else
    {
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
 * memctx_block_put () - a run a context of the thread of ts released: kept while the cap has room, else pending --
 *			 never a system call here, unless the pending runs pass MEMCTX_PENDING_FLUSH_BYTES or the run is
 *			 longer than any a cache holds (memory_context.h)
 */
static void
memctx_block_put (MEMCTX_THREAD * ts, MEMCTX_BLOCK * blk)
{
  const size_t bytes = MEMCTX_SLOT_BYTES (blk->nslots);
  const int k = blk->kind - 1, b = (int) blk->nslots - 1;

  assert (blk->magic == MEMCTX_BLOCK_MAGIC);
  memctx_mmon_add (blk->mmon_stat, -(INT64) bytes);
  ts->mem_allocated -= bytes;

  if (blk->nslots > MEMCTX_CACHE_MAX_RUN)
    {
      memctx_account (ts, -(int64_t) bytes, 0);
      memctx_global_put (blk);
      return;
    }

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

  if (ts->cached_bytes + bytes <= memctx_Backend.cache_cap)
    {
      blk->next = ts->cache[k][b];
      ts->cache[k][b] = blk;
      ts->cached_bytes += bytes;
      return;
    }

  blk->next = ts->pending[k][b];
  ts->pending[k][b] = blk;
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
 * memctx_thread_trim_slow () - memctx_thread_trim () with something to do: the pending runs go back to the system in
 *				one batch, the kept ones stay for the next query; the thread's counts go to the server's
 */
void
memctx_thread_trim_slow (MEMCTX_THREAD * ts)
{
  if (ts->pending_bytes > 0)
    {
      memctx_flush_pending (ts, 0);
    }
  memctx_account_flush (ts);
}

/* every run the thread keeps, kept or pending, back to the system */
static void
memctx_thread_return_cache (MEMCTX_THREAD * ts)
{
  int k, b;

  /* the kept runs join the pending ones, which go back together */
  for (k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      for (b = 0; b < MEMCTX_CACHE_MAX_RUN; b++)
	{
	  while (ts->cache[k][b] != NULL)
	    {
	      MEMCTX_BLOCK *blk = ts->cache[k][b];

	      ts->cache[k][b] = blk->next;
	      blk->next = ts->pending[k][b];
	      ts->pending[k][b] = blk;
	      ts->pending_bytes += MEMCTX_SLOT_BYTES (blk->nslots);
	    }
	}
    }
  ts->cached_bytes = 0;
  memctx_flush_pending (ts, 0);
  memctx_account_flush (ts);
}

/*
 * memctx_thread_release () - the thread entry goes back to its pool (entry_manager::retire_context ()): its request
 *			      context is deleted and every run it keeps goes back to the system, so that an idle entry
 *			      holds no memory and the thread that takes the entry next starts empty
 *
 * On the thread holding the entry (or after it ended: memctx_thread_final ()); a bracket still open is closed first.
 */
void
memctx_thread_release (MEMCTX_THREAD * ts)
{
  if (ts->depth != 0)
    {
#if !defined (NDEBUG)
      memctx_check_failed ("a thread entry retired with a request bracket open", ts);
#endif /* !NDEBUG */
      ts->depth = 0;
    }
  if (ts->current == ts->base)
    {
      ts->current = NULL;
    }
  ts->base = NULL;
  if (ts->request != NULL)
    {
      /* no owner check: the entry may be destroyed after its thread ended (memctx_thread_final ()) */
      memctx_delete_tree (ts->request);
      ts->request = NULL;
    }
  /* lea_dirty stays: the private heap is not cleared here, the next request's end clears it */
  memctx_thread_return_cache (ts);
}

/*
 * memctx_thread_final () - the thread is going away: its request context goes, every run it keeps goes back to the
 *			    system
 */
void
memctx_thread_final (MEMCTX_THREAD * ts)
{
  memctx_thread_release (ts);
  assert (ts->current == NULL);
  assert (ts->query == NULL);
  assert (ts->live_contexts == 0);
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
  /* the first epoch: unique among the thread's contexts and epochs, as the serial is */
  ctx->epoch = (uint32_t) ctx->serial;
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

/* a context memctx_init_lazy () started, set up now that something is made under it or taken from it */
static inline void
memctx_materialize (MEMCTX * ctx)
{
  if (unlikely (ctx->magic == MEMCTX_MAGIC_LAZY))
    {
      memctx_setup (ctx, NULL, ctx->name, ctx->kind, ctx->ts, MEMCTX_FLAG_EMBEDDED);
    }
}

/*
 * memctx_init_lazy () - memctx_init () of a root in storage the caller owns, set up at its first use: the creation of
 *			 a child under it, an allocation from it, a callback on it.  An execution context
 *			 (qexec_execute_query ()) that nothing uses -- a point lookup -- costs a few stores, and its
 *			 delete nothing.  Unused, it reads as an empty context (no child, no block) with serial 0, which
 *			 no saved (address, serial) of a live context matches.
 *   return: NO_ERROR, or ER_FAILED when contexts are off: the caller goes on without one
 */
int
memctx_init_lazy (MEMCTX * ctx, const char *name, MEMCTX_KIND kind, THREAD_ENTRY * thread_p)
{
  if (ctx == NULL || (kind != MEMCTX_GENERAL && kind != MEMCTX_ROW) || memctx_ensure_backend () <= 0)
    {
      return ER_FAILED;
    }
  memset (ctx, 0, sizeof (*ctx));
  ctx->kind = (uint8_t) kind;
  ctx->flags = MEMCTX_FLAG_EMBEDDED;
  ctx->magic = MEMCTX_MAGIC_LAZY;
  ctx->name = name;
  ctx->ts = memctx_get_thread_state (thread_p);
  return NO_ERROR;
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
  if (parent != NULL)
    {
      memctx_materialize (parent);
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
      memctx_materialize (parent);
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
  memctx_materialize (ctx);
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

  if (ctx->magic == MEMCTX_MAGIC_LAZY)
    {
      /* never used: nothing to release */
      return;
    }

#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "reset"))
    {
      return;
    }
#endif /* !NDEBUG */

  while (ctx->first_child != NULL)
    {
      memctx_delete_tree (ctx->first_child);
    }
  memctx_run_callbacks (ctx);
  /* after the callbacks, which may still read them */
  memctx_free_large_all (ctx);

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
  /* a chunk handed out before now is of an older epoch: its free does nothing (memctx_free_checked ()) */
  ctx->ts->serial_counter++;
  ctx->epoch = (uint32_t) ctx->ts->serial_counter;
  ctx->debug_live = 0;
}

/*
 * memctx_delete () - delete a context and its children, after calling their callbacks; everything they allocated goes
 */
void
memctx_delete (MEMCTX * ctx)
{
  if (ctx == NULL)
    {
      return;
    }
  if (ctx->magic == MEMCTX_MAGIC_LAZY)
    {
      /* never used: it holds nothing and was never counted */
      if (ctx->ts->query == ctx)
	{
	  ctx->ts->query = NULL;
	}
      ctx->magic = MEMCTX_MAGIC_DEAD;
      return;
    }
#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "delete"))
    {
      return;
    }
#endif /* !NDEBUG */
  memctx_delete_tree (ctx);
}

/* memctx_delete () of a context whose owner the caller checked: its subtree is the same thread's */
static void
memctx_delete_tree (MEMCTX * ctx)
{
  MEMCTX_BLOCK *blk, *next, *host = NULL;
  MEMCTX_THREAD *ts;
  MEMCTX *parent;
  uint16_t flags;

  while (ctx->first_child != NULL)
    {
      memctx_delete_tree (ctx->first_child);
    }
  memctx_run_callbacks (ctx);
  /* what an operator did not free itself (an error path): the context's delete is the safety net */
  memctx_free_large_all (ctx);

  ts = ctx->ts;
  if (ts->current == ctx)
    {
      /* the switched window was not closed: db_private_alloc () must not take from a deleted context */
#if !defined (NDEBUG)
      memctx_check_failed ("deleting the current context", ctx);
#endif /* !NDEBUG */
      ts->current = (ts->base != ctx) ? ts->base : NULL;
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

  parent = ctx->parent;
  if (parent != NULL)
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
      /* a chunk of the parent, carved in its current epoch: the parent deletes its children before a reset */
      memctx_chunk_release (parent, memctx_block_of (ctx), ctx);
    }
  else if (host != NULL)
    {
      memctx_block_put (ts, host);
    }
}

/* ---------------------------------------------------------------------------------------- */
/* allocation */

#if !defined (NDEBUG)
/* the error log line of a debug build at each power of two of the refused requests */
static void
memctx_debug_log_bypass (INT64 n, size_t size)
{
  er_log_debug (ARG_FILE_LINE, "memory context: %lld requests above memctx_bypass_size left to the private heap so far"
		" (this one %zu bytes)", (long long) n, size);
}
#endif /* !NDEBUG */

/*
 * memctx_refuses_request () - whether a request that takes a block of its own is left to the existing heap (above
 *			       memctx_bypass_size); a debug build counts the refused ones (memctx_debug_bypass_count (),
 *			       the memory monitor's "memctx:(debug) ..." stat, and an error log line now and then)
 */
static bool
memctx_refuses_request (size_t size)
{
  if (!memctx_bypasses (size))
    {
      return false;
    }
#if !defined (NDEBUG)
  {
    INT64 n = ATOMIC_INC_64 (&memctx_Debug_bypassed.value, 1);

    memctx_mmon_add (memctx_mmon_bypass_stat (), 1);
    if ((n & (n - 1)) == 0)
      {
	memctx_debug_log_bypass (n, size);
      }
  }
#endif /* !NDEBUG */
  return true;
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
      uint32_t nslots;

      if (memctx_refuses_request (size))
	{
	  return NULL;
	}
      nslots = (uint32_t) ((MEMCTX_BLOCK_HEADER_SIZE + need + MEMCTX_SLOT_SIZE - 1) >> MEMCTX_SLOT_SHIFT);
      blk = memctx_block_get (ctx->ts, MEMCTX_ROW, nslots, ctx->mmon_stat);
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
      uint32_t nslots;

      if (memctx_refuses_request (size))
	{
	  return NULL;
	}
      if ((ctx->flags & MEMCTX_FLAG_REQUEST) && size > memctx_Request_max_chunk)
	{
	  /* memctx_request_max_chunk: the private heap serves this size better (measured), as it did before */
	  return NULL;
	}
      nslots = (uint32_t) ((MEMCTX_LARGE_CHUNK_OFFSET + MEMCTX_CHUNK_HEADER_SIZE + size + MEMCTX_SLOT_SIZE - 1)
			   >> MEMCTX_SLOT_SHIFT);
      blk = memctx_block_get (ctx->ts, MEMCTX_GENERAL, nslots, ctx->mmon_stat);
      if (blk == NULL)
	{
	  return NULL;
	}
      blk->large = 1;
      memctx_attach_block (ctx, blk);
      chunk = (MEMCTX_CHUNK *) ((char *) blk + MEMCTX_LARGE_CHUNK_OFFSET);
      chunk->cls = MEMCTX_CLASS_LARGE;
      chunk->state = MEMCTX_CHUNK_LIVE;
      chunk->epoch = ctx->epoch;
#if !defined (NDEBUG)
      ctx->debug_live++;
#endif /* !NDEBUG */
      return (char *) chunk + MEMCTX_CHUNK_HEADER_SIZE;
    }

  cls = memctx_size_class (size);
  p = ctx->freelist[cls];
  if (p != NULL)
    {
      chunk = (MEMCTX_CHUNK *) ((char *) p - MEMCTX_CHUNK_HEADER_SIZE);
#if !defined (NDEBUG)
      if (chunk->state != MEMCTX_CHUNK_FREED || chunk->cls != (uint16_t) cls || chunk->epoch != ctx->epoch)
	{
	  memctx_check_failed ("a free list holds a chunk that is not free", p);
	  return NULL;
	}
      ctx->debug_live++;
#endif /* !NDEBUG */
      ctx->freelist[cls] = *(void **) p;
      chunk->state = MEMCTX_CHUNK_LIVE;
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
  chunk->cls = (uint16_t) cls;
  chunk->state = MEMCTX_CHUNK_LIVE;
  chunk->epoch = ctx->epoch;
#if !defined (NDEBUG)
  ctx->debug_live++;
#endif /* !NDEBUG */
  return (char *) chunk + MEMCTX_CHUNK_HEADER_SIZE;
}

/*
 * memctx_alloc_slow () - memctx_alloc () when the current block has no room or the free list is empty (and every
 *			  allocation of a debug build)
 */
void *
memctx_alloc_slow (MEMCTX * ctx, size_t size)
{
  /* a lazy context has no block and empty free lists: its first allocation comes here */
  memctx_materialize (ctx);
#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "alloc"))
    {
      return NULL;
    }
#endif /* !NDEBUG */
  /* a request above memctx_bypass_size is refused (memctx_refuses_request ()) in the large paths below */
  return (ctx->kind == MEMCTX_ROW) ? memctx_row_alloc (ctx, size) : memctx_general_alloc (ctx, size);
}

/*
 * memctx_chunk_release () - a GENERAL chunk back to its context: the caller checked that ctx owns it on this thread
 *			     and that it is of ctx's current epoch.  A large chunk gives its block back at once.
 */
static void
memctx_chunk_release (MEMCTX * ctx, MEMCTX_BLOCK * blk, void *ptr)
{
  MEMCTX_CHUNK *chunk = (MEMCTX_CHUNK *) ((char *) ptr - MEMCTX_CHUNK_HEADER_SIZE);
  int cls;

  if (blk->kind != MEMCTX_GENERAL)
    {
      /* a row context's memory waits for its reset */
      return;
    }
#if !defined (NDEBUG)
  if (chunk->state == MEMCTX_CHUNK_FREED)
    {
      memctx_check_failed ("a double free", ptr);
      return;
    }
  if (chunk->state != MEMCTX_CHUNK_LIVE)
    {
      memctx_check_failed ("a free of a pointer that is no chunk", ptr);
      return;
    }
  chunk->state = MEMCTX_CHUNK_FREED;
  ctx->debug_live--;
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
 * memctx_refused () - a free or a realloc the contract forbids did nothing: count it (memctx_foreign_free_count (),
 *		       the memory monitor's "memctx:(refused frees, count)" stat, an error log line at each power of
 *		       two); a debug build stops there
 */
void
memctx_refused (const char *what, const void *ptr)
{
  INT64 n = ATOMIC_INC_64 (&memctx_Foreign_frees.value, 1);

#if defined (SERVER_MODE) && !defined (WINDOWS)
  {
    static int stat = -2;

    if (stat == -2 && mmon_is_memory_monitor_enabled ())
      {
	stat = mmon_get_named_stat_id ("memctx:(refused frees, count)");
      }
    memctx_mmon_add ((stat >= 0) ? stat : -1, 1);
  }
#endif /* SERVER_MODE && !WINDOWS */
#if !defined (NDEBUG)
  /* it logs and stops */
  (void) n;
  memctx_check_failed (what, ptr);
#else /* NDEBUG */
  if ((n & (n - 1)) == 0)
    {
      er_log_debug (ARG_FILE_LINE, "memory context: %lld frees refused so far, this one %s (%p)", (long long) n, what,
		    ptr);
    }
#endif /* NDEBUG */
}

/* frees and reallocs refused since the start (memctx_free_checked ()) */
uint64_t
memctx_foreign_free_count (void)
{
  return (uint64_t) ATOMIC_INC_64 (&memctx_Foreign_frees.value, 0);
}

/*
 * memctx_ptr_is_live () - whether a context's pointer may be freed or resized on the thread of ts: its block is held
 *			   by a context of that thread, and a GENERAL chunk is of the context's current epoch
 */
bool
memctx_ptr_is_live (MEMCTX_THREAD * ts, const void *ptr)
{
  const MEMCTX_BLOCK *blk = memctx_block_of (ptr);
  const MEMCTX *ctx = blk->owner;

  if ((blk->kind != MEMCTX_GENERAL && blk->kind != MEMCTX_ROW) || ctx == NULL || ctx->ts != ts)
    {
      return false;
    }
  if (blk->kind == MEMCTX_GENERAL)
    {
      const MEMCTX_CHUNK *chunk = (const MEMCTX_CHUNK *) ((const char *) ptr - MEMCTX_CHUNK_HEADER_SIZE);

      return chunk->epoch == ctx->epoch;
    }
  return true;
}

/*
 * memctx_free_checked_slow () - memctx_free_checked () beyond the inline path: a large chunk, a debug build's every
 *				 free, and the refused ones
 *   return: whether the chunk went back to its context
 *
 * Refused: a chunk whose context let its block go (a free after the context's delete), a chunk of a context of
 * another thread, a chunk of an older epoch (a free after the context's reset) -- nothing is done, the owner's next
 * reset or delete takes the chunk.  A block that went back to the system reads MEMCTX_KIND_NONE: nothing to do.
 */
bool
memctx_free_checked_slow (MEMCTX_THREAD * ts, void *ptr)
{
  MEMCTX_BLOCK *blk = memctx_block_of (ptr);
  const MEMCTX_CHUNK *chunk = (const MEMCTX_CHUNK *) ((char *) ptr - MEMCTX_CHUNK_HEADER_SIZE);
  MEMCTX *ctx;

  if (blk->kind != MEMCTX_GENERAL)
    {
      return false;
    }
  ctx = blk->owner;
  if (ctx == NULL)
    {
      memctx_refused ("a free of a chunk whose context released its block", ptr);
      return false;
    }
  if (ctx->ts != ts)
    {
      memctx_refused ("a free on a thread that does not own the chunk's context", ptr);
      return false;
    }
  if (chunk->epoch != ctx->epoch)
    {
      memctx_refused ("a free of a chunk of an older epoch of its context (after its reset)", ptr);
      return false;
    }
#if !defined (NDEBUG)
  /* the thread the caller named must be the calling one (a THREAD_ENTRY of another thread passed down) */
  if (!memctx_check_ctx (ctx, "free"))
    {
      return false;
    }
#endif /* !NDEBUG */
  memctx_chunk_release (ctx, blk, ptr);
  return true;
}

/*
 * memctx_free_general () - memctx_free () of a pointer that is not a row context's, on the calling thread
 */
void
memctx_free_general (void *ptr)
{
  (void) memctx_free_checked_slow (memctx_get_thread_state (NULL), ptr);
}

/*
 * memctx_free_moved () - a context's pointer whose value a realloc copied elsewhere (another chunk or run of the
 *			  context, or the private heap): a GENERAL chunk is freed; a row value alone in its run (one
 *			  above MEMCTX_ROW_MAX_BUMP, memctx_row_alloc ()) gives the run back now, since the realloc ended
 *			  the only pointer into it; other row memory waits for the context's reset, as every row value does
 *
 * The run keeps its ROW header while the thread caches it (and reads zero once its pages went back), so a stray late
 * free of the old pointer still does nothing (memory_context.h).  The caller checked the pointer is live on its
 * thread (memctx_ptr_is_live ()): it just read the value.
 */
void
memctx_free_moved (void *ptr)
{
  MEMCTX_BLOCK *blk = memctx_block_of (ptr);
  MEMCTX *ctx = blk->owner;

  if (blk->kind == MEMCTX_GENERAL)
    {
      if (ctx != NULL)
	{
	  (void) memctx_free_checked_slow (ctx->ts, ptr);
	}
      return;
    }
  if (blk->kind != MEMCTX_ROW || !blk->large || ctx == NULL)
    {
      return;
    }
#if !defined (NDEBUG)
  if (!memctx_check_ctx (ctx, "free"))
    {
      return;
    }
  if ((char *) ptr != (char *) blk + MEMCTX_BLOCK_HEADER_SIZE)
    {
      memctx_check_failed ("a row pointer that does not start its own run", ptr);
      return;
    }
#endif /* !NDEBUG */
  memctx_detach_block (ctx, blk);
  memctx_block_put (ctx->ts, blk);
}

/*
 * memctx_realloc_ptr () - resize a pointer a context returned, in its own context, on the calling thread
 *   return: the new pointer (the old one if it still fits), NULL when no memory is left or the pointer is not the
 *	     calling thread's to resize (memctx_ptr_is_live (): refused and counted) -- the old one stays as it was
 *
 * A row pointer grows in place when it is the context's latest allocation; otherwise the new memory takes as many
 * bytes from the old as the old block holds after it (a row allocation does not record its size).
 */
void *
memctx_realloc_ptr (void *ptr, size_t size)
{
  if (!memctx_ptr_is_live (memctx_get_thread_state (NULL), ptr))
    {
      memctx_refused ("a realloc of a pointer its context released, or of another thread's", ptr);
      return NULL;
    }
  return memctx_realloc_live (ptr, size);
}

/*
 * memctx_realloc_live () - memctx_realloc_ptr () of a pointer the caller found live on its thread
 *			    (memctx_ptr_is_live ())
 */
void *
memctx_realloc_live (void *ptr, size_t size)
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

      if (blk->large)
	{
	  /* a run of its own: the value grows in it while it fits (the run is whole slots), else it moves and the run
	   * goes back at once (memctx_free_moved ()) -- a value grown by small steps would otherwise leave a copy per
	   * step until the next row's reset */
	  if (size <= (size_t) (end - (char *) ptr))
	    {
	      return ptr;
	    }
	}
      else if (blk == memctx_bump_block (ctx))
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
	  memctx_free_moved (ptr);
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
      memctx_free_moved (ptr);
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
  if (!memctx_ptr_is_live (ctx->ts, ptr))
    {
      memctx_refused ("a realloc of a pointer of an older epoch of its context", ptr);
      return NULL;
    }
  return memctx_realloc_live (ptr, size);
}

/* ---------------------------------------------------------------------------------------- */
/* requests (phase 3): the request context is the thread's base while a bracket is open */

/*
 * memctx_request_begin () - a bracket opens on the thread (net_server_request (), a parallel task, SA's outermost
 *			     enter_server ()): db_private_alloc () takes from the thread's request context from now on
 *
 * Only the outermost begin does anything: a nested one (SA's method call entering the server again) only counts.  With
 * memctx_request_context=no, contexts off, or no block for the request context, the bracket leaves base NULL and
 * everything takes the private heap as before.  A bracket does not reserve the range: the first context of an
 * execution does (memctx_ensure_backend ()), after the server read its parameters -- SA enters the server to boot it
 * before it reads them -- so the brackets before it take the private heap.  Once per request: cold.
 */
void
memctx_request_begin (THREAD_ENTRY * thread_p)
{
  MEMCTX_THREAD *ts = memctx_get_thread_state (thread_p);

  if (ts->depth++ > 0)
    {
      return;
    }
  assert (ts->base == NULL);
  if (memctx_Backend.state <= 0 || !memctx_Request_enabled)
    {
      return;
    }
  if (ts->request == NULL)
    {
      ts->request = memctx_create (NULL, "request", MEMCTX_GENERAL, thread_p);
      if (ts->request == NULL)
	{
	  /* no block left in the range: this request takes the private heap, the next one tries again */
	  return;
	}
      /* the resource tracker of a debug build counts its chunks as it counted the private heap's (the request's leak
       * check), and memctx_request_max_chunk applies to it */
      ts->request->flags |= (MEMCTX_FLAG_TRACKED | MEMCTX_FLAG_REQUEST);
    }
#if !defined (NDEBUG)
  if (ts->current != NULL)
    {
      memctx_check_failed ("a request bracket opened inside a switched window", ts->current);
    }
#endif /* !NDEBUG */
  ts->base = ts->request;
  ts->current = ts->request;
}

/*
 * memctx_request_end () - a bracket closes; the outermost end resets the request context, where the private heap was
 *			   cleared before: everything the request allocated from it goes at once, the free lists are
 *			   emptied and the epoch changes, so that a free of the request's chunks after now does nothing
 *			   (memctx_free_checked ()).  Its blocks but the first go to the thread's cache, the runs beyond
 *			   the cache's cap back to the system (memctx_thread_trim ()).
 *   return: true when the bracket closed (the outermost end), false for a nested one
 *
 * The caller clears the private heap after it (db_clear_private_heap ()).
 */
bool
memctx_request_end (THREAD_ENTRY * thread_p)
{
  MEMCTX_THREAD *ts = memctx_get_thread_state (thread_p);
  MEMCTX *request = ts->base;

  if (ts->depth <= 0)
    {
#if !defined (NDEBUG)
      memctx_check_failed ("a request bracket ended that was not begun", ts);
#endif /* !NDEBUG */
      ts->depth = 0;
    }
  else if (--ts->depth > 0)
    {
      return false;
    }

  if (request != NULL)
    {
#if !defined (NDEBUG)
      if (ts->current != request)
	{
	  memctx_check_failed ("a window left switched at the end of a request", ts->current);
	}
      if (ts->query != NULL)
	{
	  memctx_check_failed ("an execution context left at the end of a request", ts->query);
	}
#endif /* !NDEBUG */
      /* what a callback of the reset allocates takes the private heap, which the caller clears next */
      ts->current = NULL;
      ts->base = NULL;
      memctx_reset (request);
    }
  memctx_thread_trim (ts);
  return true;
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

/* debug builds: requests a context refused (memctx_refuses_request ()) since the start; 0 in release */
uint64_t
memctx_debug_bypass_count (void)
{
#if !defined (NDEBUG)
  return (uint64_t) ATOMIC_INC_64 (&memctx_Debug_bypassed.value, 0);
#else /* NDEBUG */
  return 0;
#endif /* NDEBUG */
}

/* ---------------------------------------------------------------------------------------- */
/* large chunks: an array a context owns that is too large for its blocks (above memctx_bypass_size), or that must be
 * counted with the context whatever its size.  glibc serves it as it served the array before contexts existed (an
 * mmap above its threshold, with the huge pages the system gives such a mapping), so it costs what it cost then plus
 * a header and two pointer writes; the context counts it and frees it at its reset or delete if its owner did not. */

static_assert (sizeof (MEMCTX_LARGE) % MEMCTX_ALIGN == 0,
	       "a large chunk's user memory must stay aligned like malloc's");

static void
memctx_large_unlink (MEMCTX * ctx, MEMCTX_LARGE * h)
{
  if (h->prev != NULL)
    {
      h->prev->next = h->next;
    }
  else
    {
      ctx->large_head = h->next;
    }
  if (h->next != NULL)
    {
      h->next->prev = h->prev;
    }
  h->prev = NULL;
  h->next = NULL;
  ctx->mem_allocated -= h->size;
  ctx->ts->mem_allocated -= h->size;
  memctx_account (ctx->ts, -(int64_t) h->size, 0);
}

/*
 * memctx_large_new () - a large chunk of size bytes for ctx (NULL: a chunk of no context, a plain malloc with a header)
 *   return: the user memory, aligned as malloc's; NULL with ER_OUT_OF_VIRTUAL_MEMORY set when malloc fails (the
 *	     context is not touched then)
 *   zero(in): calloc, which takes fresh mappings as they come (zero pages, no memset) as before contexts existed
 */
static void *
memctx_large_new (MEMCTX * ctx, size_t size, bool zero)
{
  MEMCTX_LARGE *h;

  if (size > SIZE_MAX - sizeof (MEMCTX_LARGE))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  if (ctx != NULL)
    {
      memctx_materialize (ctx);
    }
#if !defined (NDEBUG)
  if (ctx != NULL && !memctx_check_ctx (ctx, "alloc_large"))
    {
      return NULL;
    }
#endif /* !NDEBUG */
  h = (MEMCTX_LARGE *) (zero ? calloc (1, sizeof (MEMCTX_LARGE) + size) : malloc (sizeof (MEMCTX_LARGE) + size));
  if (h == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  h->owner = ctx;
  h->prev = NULL;
  h->next = NULL;
  h->size = size;
  h->magic = MEMCTX_LARGE_MAGIC;
  h->reserved = 0;
  if (ctx != NULL)
    {
      h->next = ctx->large_head;
      if (h->next != NULL)
	{
	  h->next->prev = h;
	}
      ctx->large_head = h;
      ctx->mem_allocated += size;
      ctx->ts->mem_allocated += size;
      memctx_account (ctx->ts, (int64_t) size, 0);
      /* the reset has a chunk to free: never the rewind-only path */
      ctx->reset_slow = true;
    }
  return h + 1;
}

/*
 * memctx_alloc_large () - size bytes owned by ctx, outside its blocks (see above)
 */
void *
memctx_alloc_large (MEMCTX * ctx, size_t size)
{
  return memctx_large_new (ctx, size, false);
}

/*
 * memctx_calloc_large () - memctx_alloc_large () zeroed
 */
void *
memctx_calloc_large (MEMCTX * ctx, size_t size)
{
  return memctx_large_new (ctx, size, true);
}

/*
 * memctx_free_large () - free a large chunk before its context's reset or delete; on the thread that owns the context.
 *			  A chunk is never freed after its context let it go: the reset or delete took it already.
 */
void
memctx_free_large (void *ptr)
{
  MEMCTX_LARGE *h;

  if (ptr == NULL)
    {
      return;
    }
  h = (MEMCTX_LARGE *) ptr - 1;
#if !defined (NDEBUG)
  if (h->magic != MEMCTX_LARGE_MAGIC)
    {
      memctx_check_failed ((h->magic == MEMCTX_LARGE_DEAD) ? "a double free of a large chunk"
			   : "a free of a pointer that is no large chunk", ptr);
      return;
    }
  if (h->owner != NULL && !memctx_check_ctx (h->owner, "free_large"))
    {
      return;
    }
#endif /* !NDEBUG */
  if (h->owner != NULL)
    {
      memctx_large_unlink (h->owner, h);
    }
  h->magic = MEMCTX_LARGE_DEAD;
  free (h);
}

/* every large chunk of ctx, for its reset or delete */
static void
memctx_free_large_all (MEMCTX * ctx)
{
  while (ctx->large_head != NULL)
    {
      MEMCTX_LARGE *h = ctx->large_head;

      memctx_large_unlink (ctx, h);
      h->magic = MEMCTX_LARGE_DEAD;
      free (h);
    }
}

/* ---------------------------------------------------------------------------------------- */
/* work memory (the contract is at memctx_Server_reserved): an operator takes a grant when it starts -- its ceiling
 * (the parameter it had before) unless the server is short of work memory or its query used its budget up -- reserves
 * what it keeps outside contexts while it runs, and gives both back when it is cleared. */

/*
 * memctx_grant_compute () - the grant of an operator: clamp (min (ceiling x f, the query's remainder), floor, ceiling)
 *   return: the grant
 *   ceiling(in): the operator's parameter (the hash join's: the XASL's mem_limit)
 *   floor(in): the least the operator is given (it is ceiling when ceiling is smaller)
 *   server_work_mem(in): S, the server's work memory now
 *   server_limit(in): L; 0: no safety net
 *   query_limit(in): Q, the query's budget; 0: none
 *   query_granted(in): what the query's grants alive sum to
 *
 * f = 1 while S <= L / 2, then (L - S) / (L / 2) down to 1/16 as S nears L; S >= L gives the floor.  Pure: the unit
 * tests and the TLA+ model check it as it is.  With S <= L / 2 and no budget the grant is the ceiling exactly, so that
 * an unloaded server runs its operators as before grants existed.
 */
uint64_t
memctx_grant_compute (uint64_t ceiling, uint64_t floor, uint64_t server_work_mem, uint64_t server_limit,
		      uint64_t query_limit, uint64_t query_granted)
{
  uint64_t grant = ceiling;

  if (floor > ceiling)
    {
      floor = ceiling;
    }
  if (server_limit > 0 && server_work_mem > server_limit / 2)
    {
      double f;

      if (server_work_mem >= server_limit)
	{
	  return floor;
	}
      f = (double) (server_limit - server_work_mem) / ((double) server_limit / 2.0);
      if (f < 1.0 / 16.0)
	{
	  f = 1.0 / 16.0;
	}
      grant = (f >= 1.0) ? ceiling : (uint64_t) ((double) ceiling * f);
    }
  if (query_limit > 0)
    {
      uint64_t remaining = (query_granted < query_limit) ? query_limit - query_granted : 0;

      if (grant > remaining)
	{
	  grant = remaining;
	}
    }
  if (grant < floor)
    {
      grant = floor;
    }
  if (grant > ceiling)
    {
      grant = ceiling;
    }
  return grant;
}

/* the budget of grant, if it is alive on the thread of ts: the budget of the running execution or of one it is nested
 * in -- compared by address and serial, never followed (a stale pointer may name a stack slot reused since) */
static MEMCTX_BUDGET *
memctx_grant_live_budget (MEMCTX_THREAD * ts, const MEMCTX_GRANT * grant)
{
  MEMCTX_BUDGET *b;

  if (grant->budget == NULL)
    {
      return NULL;
    }
  for (b = ts->account; b != NULL; b = b->parent)
    {
      if (b == grant->budget && b->serial == grant->budget_serial)
	{
	  return b;
	}
    }
  return NULL;
}

/*
 * memctx_grant_acquire () - an operator starts: its grant (memctx_grant_compute ()) from the server's work memory and
 *			     the budget of the execution running on the thread (none on a parallel worker: the safety
 *			     net alone)
 *   return: the grant, also in grant->bytes
 *   grant(in/out): the operator's; one it still holds (a restart without a clear) is released first
 *   ceiling(in), floor(in): see memctx_grant_compute ()
 *
 * Once per operator start: two plain loads of the shared counters (relaxed, the contract at memctx_Server_reserved)
 * and a parameter read, no lock.
 */
uint64_t
memctx_grant_acquire (THREAD_ENTRY * thread_p, MEMCTX_GRANT * grant, uint64_t ceiling, uint64_t floor)
{
  MEMCTX_THREAD *ts = memctx_get_thread_state (thread_p);
  MEMCTX_BUDGET *budget = ts->account;
  INT64 s;
  uint64_t bytes;

  if (grant->held)
    {
      memctx_grant_release (thread_p, grant);
    }
  s = memctx_Server_in_use.value + memctx_Server_reserved.value;
  bytes = memctx_grant_compute (ceiling, floor, (s > 0) ? (uint64_t) s : 0, memctx_server_work_mem_limit (),
				(budget != NULL) ? budget->limit : 0, (budget != NULL) ? budget->granted : 0);
  grant->bytes = bytes;
  grant->reserved = 0;
  grant->budget = budget;
  grant->budget_serial = (budget != NULL) ? budget->serial : 0;
  grant->owner = ts;
  grant->held = true;
  if (budget != NULL)
    {
      budget->granted += bytes;
      if (budget->granted > budget->peak)
	{
	  budget->peak = budget->granted;
	}
    }
  return bytes;
}

/*
 * memctx_grant_shrink () - an operator found it needs less than its grant (a hash list scan's table): the rest goes
 *			    back to the budget now
 */
void
memctx_grant_shrink (THREAD_ENTRY * thread_p, MEMCTX_GRANT * grant, uint64_t bytes)
{
  MEMCTX_BUDGET *budget;

  if (!grant->held || bytes >= grant->bytes)
    {
      return;
    }
  budget = memctx_grant_live_budget (memctx_get_thread_state (thread_p), grant);
  if (budget != NULL)
    {
      budget->granted -= MIN (budget->granted, grant->bytes - bytes);
    }
  grant->bytes = bytes;
}

/*
 * memctx_grant_reserve () - the operator now keeps bytes outside contexts: its reservation in the server's work
 *			     memory is set to that (a grant it does not hold reserves nothing, as it releases nothing)
 */
void
memctx_grant_reserve (THREAD_ENTRY * thread_p, MEMCTX_GRANT * grant, int64_t bytes)
{
  MEMCTX_THREAD *ts;

  if (!grant->held || bytes == grant->reserved)
    {
      return;
    }
  ts = memctx_get_thread_state (thread_p);
#if !defined (NDEBUG)
  if (grant->owner != ts)
    {
      /* the reservation would move this thread's sum while the grant's release is its owner's (I1 holds per thread
       * only when both are on one thread): the caller's site is the one to fix */
      memctx_check_failed ("a reservation made on another thread than its grant's", grant);
    }
#endif /* !NDEBUG */
  memctx_reserve (ts, bytes - grant->reserved);
  grant->reserved = bytes;
}

/*
 * memctx_grant_release () - the operator is cleared: its reservation back to 0 and its grant out of its budget, once
 *			     (a grant it does not hold is left alone, so every clear path may call it)
 *
 * On the thread that acquired it: a release on another thread still keeps the server's sum (I1 adds every thread's
 * delta), but takes the reservation off the releasing thread's own sum and leaves the grant in a budget it cannot
 * reach -- the outermost execution's check would fail far from the cause.  A debug build stops at the release site
 * instead: the grant's owner must be the calling thread, and no thread may release more than it reserved.
 */
void
memctx_grant_release (THREAD_ENTRY * thread_p, MEMCTX_GRANT * grant)
{
  MEMCTX_THREAD *ts;
  MEMCTX_BUDGET *budget;

  if (!grant->held)
    {
      return;
    }
  ts = memctx_get_thread_state (thread_p);
#if !defined (NDEBUG)
  if (grant->owner != ts)
    {
      memctx_check_failed ("a grant released on another thread than the one that took it", grant);
    }
#endif /* !NDEBUG */
  if (grant->reserved != 0)
    {
      memctx_reserve (ts, -grant->reserved);
#if !defined (NDEBUG)
      if (ts->reserved < 0)
	{
	  memctx_check_failed ("a thread released more than it reserved", grant);
	}
#endif /* !NDEBUG */
    }
  budget = memctx_grant_live_budget (ts, grant);
  if (budget != NULL)
    {
      budget->granted -= MIN (budget->granted, grant->bytes);
    }
  memset (grant, 0, sizeof (*grant));
}

/*
 * memctx_budget_begin () - an execution starts on the thread of ts: its budget becomes the one grants count in
 *   limit(in): memctx_query_work_mem_size, 0 for none.  A nested execution (a statement of a stored procedure called
 *		from a row) gets no more than what its caller's budget has left.
 */
void
memctx_budget_begin (MEMCTX_THREAD * ts, MEMCTX_BUDGET * budget, uint64_t limit)
{
  MEMCTX_BUDGET *parent = ts->account;

  if (parent != NULL && parent->limit > 0)
    {
      uint64_t left = (parent->granted < parent->limit) ? parent->limit - parent->granted : 0;

      /* 1, not 0, when nothing is left: 0 would mean no limit */
      limit = (limit > 0) ? MIN (limit, MAX (left, (uint64_t) 1)) : MAX (left, (uint64_t) 1);
    }
  budget->parent = parent;
  budget->serial = ++ts->serial_counter;
  budget->limit = limit;
  budget->granted = 0;
  budget->peak = 0;
  ts->account = budget;
}

/*
 * memctx_budget_end () - the execution of budget ends: every grant its operators took was released by its clears
 *			  (qexec_clear_xasl () runs before), which a debug build checks
 */
void
memctx_budget_end (MEMCTX_THREAD * ts, MEMCTX_BUDGET * budget)
{
#if !defined (NDEBUG)
  if (ts->account != budget)
    {
      memctx_check_failed ("a budget ended out of order", budget);
    }
  if (budget->granted != 0)
    {
      memctx_check_failed ("an operator's grant outlived its execution", budget);
    }
#endif /* !NDEBUG */
  ts->account = budget->parent;
  budget->serial = 0;
}

/*
 * memctx_server_work_mem () - S, for observation: exact for the calling thread, within MEMCTX_ACCOUNT_BATCH for each
 *			       other thread
 */
uint64_t
memctx_server_work_mem (void)
{
  INT64 s;

  memctx_account_flush (memctx_get_thread_state (NULL));
  s = ATOMIC_INC_64 (&memctx_Server_in_use.value, 0) + ATOMIC_INC_64 (&memctx_Server_reserved.value, 0);
  return (s > 0) ? (uint64_t) s : 0;
}

/* ---------------------------------------------------------------------------------------- */
/* the memory the configuration leaves to the server besides its buffers: the base of the automatic work memory limit
 * L and of the automatic reservation, both from the same conf numbers */

#define MEMCTX_GB ((UINT64) 1024 * 1024 * 1024)
#define MEMCTX_RESERVE_AUTO_MIN MEMCTX_GB
#define MEMCTX_RESERVE_AUTO_MAX ((UINT64) 1024 * MEMCTX_GB)

/*
 * memctx_memory_base () - the memory the server may use besides its buffers
 *   return: min (phys, cgroup) - data_buffer - log_buffer, 0 when the buffers take it all or nothing is known
 *   phys(in): the physical memory, 0 if unknown
 *   cgroup(in): the cgroup's memory limit, 0 if none (or unknown)
 *   data_buffer(in), log_buffer(in): data_buffer_size, log_buffer_size in bytes
 *
 * Pure: the unit tests check it as it is.
 */
uint64_t
memctx_memory_base (uint64_t phys, uint64_t cgroup, uint64_t data_buffer, uint64_t log_buffer)
{
  UINT64 mem = phys;

  if (cgroup > 0 && (mem == 0 || cgroup < mem))
    {
      mem = cgroup;
    }
  if (mem <= data_buffer)
    {
      return 0;
    }
  mem -= data_buffer;
  return (mem > log_buffer) ? mem - log_buffer : 0;
}

/*
 * memctx_work_mem_limit_compute () - the automatic L (memctx_server_work_mem_limit 0): half of the base, 1 GB at least
 */
uint64_t
memctx_work_mem_limit_compute (uint64_t base)
{
  return MAX (base / 2, MEMCTX_GB);
}

/*
 * memctx_reserve_compute () - the address range to reserve (memctx_reserve_size)
 *   return: explicit_reserve when set; else the base, or twice an explicit L when larger (the contexts may hold up to
 *	     L before the grants shrink, and up to twice that before they stop), 1 GB at least and 1 TB at most, rounded
 *	     up to whole commit steps (4 MiB)
 *   base(in): memctx_memory_base ()
 *   explicit_limit(in): memctx_server_work_mem_limit when set, else 0
 *   explicit_reserve(in): memctx_reserve_size when set, else 0
 *
 * Pure: the unit tests check it as it is.  The range costs address space only: what it holds is what contexts write.
 */
uint64_t
memctx_reserve_compute (uint64_t base, uint64_t explicit_limit, uint64_t explicit_reserve)
{
  const UINT64 step = (UINT64) MEMCTX_SLOT_SIZE * MEMCTX_COMMIT_SLOTS;
  UINT64 reserve;

  if (explicit_reserve > 0)
    {
      return explicit_reserve;
    }
  reserve = base;
  if (explicit_limit > 0 && explicit_limit <= MEMCTX_RESERVE_AUTO_MAX && 2 * explicit_limit > reserve)
    {
      reserve = 2 * explicit_limit;
    }
  else if (explicit_limit > MEMCTX_RESERVE_AUTO_MAX)
    {
      reserve = MEMCTX_RESERVE_AUTO_MAX;
    }
  reserve = MAX (reserve, MEMCTX_RESERVE_AUTO_MIN);
  reserve = MIN (reserve, MEMCTX_RESERVE_AUTO_MAX);
  return ((reserve + step - 1) / step) * step;
}

/* memctx_memory_base () of this process: the physical memory and the cgroup's limit as the system tells them, the
 * buffers as the server's parameters size them */
static UINT64
memctx_memory_base_now (void)
{
  UINT64 phys = 0, cgroup = 0;
  UINT64 data_buffer, log_buffer;

#if !defined (WINDOWS)
  {
    long pages = sysconf (_SC_PHYS_PAGES), page_size = sysconf (_SC_PAGESIZE);
    const char *cgroup_files[] = { "/sys/fs/cgroup/memory.max", "/sys/fs/cgroup/memory/memory.limit_in_bytes" };
    size_t i;

    if (pages > 0 && page_size > 0)
      {
	phys = (UINT64) pages *(UINT64) page_size;
      }
    for (i = 0; i < sizeof (cgroup_files) / sizeof (cgroup_files[0]); i++)
      {
	FILE *fp = fopen (cgroup_files[i], "r");
	unsigned long long v;

	if (fp == NULL)
	  {
	    continue;
	  }
	/* "max" (v2) reads no number; an unlimited v1 group reads a huge one, which the physical memory caps */
	if (fscanf (fp, "%llu", &v) == 1 && v > 0)
	  {
	    cgroup = (UINT64) v;
	  }
	fclose (fp);
	break;
      }
  }
#endif /* !WINDOWS */
  data_buffer = (UINT64) prm_get_integer_value (PRM_ID_PB_NBUFFERS) * (UINT64) IO_PAGESIZE;
  log_buffer = (UINT64) prm_get_integer_value (PRM_ID_LOG_NBUFFERS) * (UINT64) LOG_PAGESIZE;
  return memctx_memory_base (phys, cgroup, data_buffer, log_buffer);
}

/*
 * memctx_server_work_mem_limit () - L: memctx_server_work_mem_limit, or the automatic one (computed at the first call
 *				     -- two threads computing it at once compute the same value)
 */
uint64_t
memctx_server_work_mem_limit (void)
{
  INT64 limit = prm_get_bigint_value (PRM_ID_MEMCTX_SERVER_WORK_MEM_LIMIT);

  if (limit > 0)
    {
      return (uint64_t) limit;
    }
  if (memctx_Server_limit_auto == 0)
    {
      memctx_Server_limit_auto = memctx_work_mem_limit_compute (memctx_memory_base_now ());
    }
  return memctx_Server_limit_auto;
}
