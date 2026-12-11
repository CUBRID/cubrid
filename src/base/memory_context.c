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
/* the smallest range worth reserving (4 MiB) */
#define MEMCTX_MIN_RESERVE_SLOTS 64
/* free runs up to this length are kept by exact length, longer ones in one list searched first fit */
#define MEMCTX_GLOBAL_EXACT_RUNS 64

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
  size_t hwm;			/* the slots from here on were never handed out */
  size_t committed;		/* the slots below this are writable */
  size_t cache_cap;		/* bytes a thread caches */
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
#if defined (SA_MODE)
MEMCTX_THREAD memctx_Sa_thread;
#endif /* SA_MODE */

static pthread_mutex_t memctx_Backend_lock = PTHREAD_MUTEX_INITIALIZER;
static MEMCTX_BACKEND memctx_Backend;
static MEMCTX_COUNTER memctx_Server_in_use;	/* bytes of the blocks contexts hold */
static MEMCTX_COUNTER memctx_Server_cached;	/* bytes of the runs thread caches hold */

static int memctx_ensure_backend (void);
static void memctx_read_config (bool * enable, size_t * reserve_size, size_t * thread_cache_size);
static void memctx_check_failed (const char *what, const void *where);
static int memctx_mmon_stat_of (const char *name);
static void memctx_mmon_add (int stat, INT64 delta);
static int memctx_mmon_cache_stat (void);
static bool memctx_range_commit (size_t upto_slot);
static bool memctx_run_push (MEMCTX_RUN_LIST * list, uint32_t slot, uint32_t nslots);
static void memctx_run_push_any (int k, uint32_t slot, uint32_t nslots);
static bool memctx_coalesce (int k);
static MEMCTX_BLOCK *memctx_global_get (int kind, uint32_t nslots);
static void memctx_global_put (MEMCTX_BLOCK * blk);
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
memctx_read_config (bool * enable, size_t * reserve_size, size_t * thread_cache_size)
{
  *enable = prm_get_bool_value (PRM_ID_MEMCTX_ENABLE);
  *reserve_size = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_RESERVE_SIZE);
  *thread_cache_size = (size_t) prm_get_bigint_value (PRM_ID_MEMCTX_THREAD_CACHE_SIZE);
}

/*
 * memctx_initialize_backend () - reserve the range; once per process, the first call decides
 *   return: NO_ERROR when contexts are on, ER_FAILED when off (disabled, or no range: everything then takes the
 *	     private heap as before)
 *   enable(in): memctx_enable
 *   reserve_size(in): bytes of address space to reserve (memctx_reserve_size)
 *   thread_cache_size(in): bytes of released runs a thread keeps (memctx_thread_cache_size)
 */
int
memctx_initialize_backend (bool enable, size_t reserve_size, size_t thread_cache_size)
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
  memctx_Backend.cache_cap = thread_cache_size;
#if !defined (WINDOWS)
  if (enable)
    {
      size_t nslots = reserve_size >> MEMCTX_SLOT_SHIFT;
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

      /* no access and no swap reservation: the range costs address space only until a slot is made writable.  One
       * slot more than asked for, to align the first slot */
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
#else /* WINDOWS */
  (void) enable;
  (void) reserve_size;
#endif /* WINDOWS */

  memctx_Backend.state = state;
  pthread_mutex_unlock (&memctx_Backend_lock);
  return (state > 0) ? NO_ERROR : ER_FAILED;
}

/* contexts on (1) or off (-1); the first caller reserves the range */
static int
memctx_ensure_backend (void)
{
  bool enable;
  size_t reserve_size, thread_cache_size;
  int state;

  /* a thread that sees the state set reads the backend's fields only under memctx_Backend_lock (the range's free runs)
   * or as its own copies (cache_cap, set before the state): no barrier needed on every context creation */
  state = memctx_Backend.state;
  if (likely (state != 0))
    {
      return state;
    }
  memctx_read_config (&enable, &reserve_size, &thread_cache_size);
  (void) memctx_initialize_backend (enable, reserve_size, thread_cache_size);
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
  MEMCTX_RUN_LIST *list;
  MEMCTX_FREE_RUN run;
  bool coalesced = false;
  uint32_t n;
  int i;

  pthread_mutex_lock (&memctx_Backend_lock);
retry:
  /* a run of the exact length, else the shortest longer one split */
  if (nslots <= MEMCTX_GLOBAL_EXACT_RUNS)
    {
      for (n = nslots; n <= MEMCTX_GLOBAL_EXACT_RUNS; n++)
	{
	  list = &memctx_Backend.free_runs[k][n];
	  if (list->n > 0)
	    {
	      run = list->runs[--list->n];
	      goto found;
	    }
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
  /* fresh slots: they take this kind from now on */
  if (memctx_Backend.hwm + nslots <= memctx_Backend.nslots && memctx_range_commit (memctx_Backend.hwm + nslots))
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
 * memctx_global_put () - a run back to the range: its pages go back to the system now, its header with them, so a late
 *			  free of a value in it finds MEMCTX_KIND_NONE and does nothing
 */
static void
memctx_global_put (MEMCTX_BLOCK * blk)
{
  const int k = blk->kind - 1;
  const uint32_t nslots = blk->nslots;

  assert (blk->kind == MEMCTX_GENERAL || blk->kind == MEMCTX_ROW);
#if !defined (WINDOWS)
  (void) madvise ((void *) blk, MEMCTX_SLOT_BYTES (nslots), MADV_DONTNEED);
#endif /* !WINDOWS */
  pthread_mutex_lock (&memctx_Backend_lock);
  memctx_run_push_any (k, (uint32_t) (((char *) blk - memctx_Backend.base) >> MEMCTX_SLOT_SHIFT), nslots);
  pthread_mutex_unlock (&memctx_Backend_lock);
}

/* ---------------------------------------------------------------------------------------- */
/* the thread's block cache */

/*
 * memctx_block_get () - a run for a context of the thread of ts: from the thread's cache, else from the range
 *   return: the run with its header written (owner NULL), NULL when the range has none left
 */
static MEMCTX_BLOCK *
memctx_block_get (MEMCTX_THREAD * ts, int kind, uint32_t nslots, int mmon_stat)
{
  const size_t bytes = MEMCTX_SLOT_BYTES (nslots);
  MEMCTX_BLOCK *blk = NULL;

  if (nslots <= MEMCTX_CACHE_MAX_RUN)
    {
      MEMCTX_BLOCK **head = &ts->cache[kind - 1][nslots - 1];

      if (*head != NULL)
	{
	  blk = *head;
	  *head = blk->next;
	  ts->cached_bytes -= bytes;
	  ATOMIC_INC_64 (&memctx_Server_cached.value, -(INT64) bytes);
	  memctx_mmon_add (memctx_mmon_cache_stat (), -(INT64) bytes);
	}
    }
  if (blk == NULL)
    {
      blk = memctx_global_get (kind, nslots);
      if (blk == NULL)
	{
	  return NULL;
	}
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
  ATOMIC_INC_64 (&memctx_Server_in_use.value, (INT64) bytes);
  memctx_mmon_add (mmon_stat, (INT64) bytes);
  return blk;
}

/*
 * memctx_block_put () - a run a context of the thread of ts released: into the thread's cache while it has room, else
 *			 back to the system
 */
static void
memctx_block_put (MEMCTX_THREAD * ts, MEMCTX_BLOCK * blk)
{
  const size_t bytes = MEMCTX_SLOT_BYTES (blk->nslots);

  assert (blk->magic == MEMCTX_BLOCK_MAGIC);
  memctx_mmon_add (blk->mmon_stat, -(INT64) bytes);
  ts->mem_allocated -= bytes;
  ATOMIC_INC_64 (&memctx_Server_in_use.value, -(INT64) bytes);

  blk->owner = NULL;
  blk->prev = NULL;
  blk->large = 0;
  blk->mmon_stat = -1;
#if !defined (NDEBUG)
  /* a value read after its context let it go shows the pattern instead of the old bytes */
  memset ((char *) blk + MEMCTX_BLOCK_HEADER_SIZE, MEMCTX_POISON, bytes - MEMCTX_BLOCK_HEADER_SIZE);
#endif /* !NDEBUG */

  if (blk->nslots <= MEMCTX_CACHE_MAX_RUN && ts->cached_bytes + bytes <= memctx_Backend.cache_cap)
    {
      MEMCTX_BLOCK **head = &ts->cache[blk->kind - 1][blk->nslots - 1];

      blk->next = *head;
      *head = blk;
      ts->cached_bytes += bytes;
      ATOMIC_INC_64 (&memctx_Server_cached.value, (INT64) bytes);
      memctx_mmon_add (memctx_mmon_cache_stat (), (INT64) bytes);
      return;
    }
  blk->next = NULL;
  memctx_global_put (blk);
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
 * memctx_thread_final () - the thread is going away: its cached runs go back to the system
 */
void
memctx_thread_final (MEMCTX_THREAD * ts)
{
  int k, n;

  assert (ts->current == NULL);
  assert (ts->query == NULL);
  assert (ts->live_contexts == 0);

  for (k = 0; k < MEMCTX_CACHE_KINDS; k++)
    {
      for (n = 0; n < MEMCTX_CACHE_MAX_RUN; n++)
	{
	  while (ts->cache[k][n] != NULL)
	    {
	      MEMCTX_BLOCK *blk = ts->cache[k][n];
	      const size_t bytes = MEMCTX_SLOT_BYTES (blk->nslots);

	      ts->cache[k][n] = blk->next;
	      ts->cached_bytes -= bytes;
	      ATOMIC_INC_64 (&memctx_Server_cached.value, -(INT64) bytes);
	      memctx_mmon_add (memctx_mmon_cache_stat (), -(INT64) bytes);
	      blk->next = NULL;
	      memctx_global_put (blk);
	    }
	}
    }
  assert (ts->cached_bytes == 0);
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
      size_t nslots = (MEMCTX_BLOCK_HEADER_SIZE + need + MEMCTX_SLOT_SIZE - 1) >> MEMCTX_SLOT_SHIFT;

      if (need > MEMCTX_SLOT_BYTES (UINT32_MAX >> 1))
	{
	  return NULL;
	}
      blk = memctx_block_get (ctx->ts, MEMCTX_ROW, (uint32_t) nslots, ctx->mmon_stat);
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
      /* a large chunk: a block of its own, which goes back as soon as the chunk is freed */
      size_t nslots;

      if (size > MEMCTX_SLOT_BYTES (UINT32_MAX >> 1))
	{
	  return NULL;
	}
      nslots = (MEMCTX_LARGE_CHUNK_OFFSET + MEMCTX_CHUNK_HEADER_SIZE + size + MEMCTX_SLOT_SIZE - 1)
	>> MEMCTX_SLOT_SHIFT;
      blk = memctx_block_get (ctx->ts, MEMCTX_GENERAL, (uint32_t) nslots, ctx->mmon_stat);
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

/* bytes of the blocks every context of the server holds */
size_t
memctx_server_mem_allocated (void)
{
  return (size_t) ATOMIC_INC_64 (&memctx_Server_in_use.value, 0);
}

/* bytes of the runs every thread cache of the server holds */
size_t
memctx_server_mem_cached (void)
{
  return (size_t) ATOMIC_INC_64 (&memctx_Server_cached.value, 0);
}
