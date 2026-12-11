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
 * memory_context.h - memory contexts: allocations grouped by the lifetime they share (a query execution, a scan,
 *                    a row), released together when their context is reset or deleted
 *
 * Why: the private heap frees one block at a time and is cleared only at the end of a request, so every execution
 * path has to free what it allocated, and what it frees goes back to glibc, not to the system.  A context takes
 * whole blocks out of one address range reserved at the first use, hands them out by bumping a pointer (or from
 * size class free lists), and returns them all at once; the blocks it returns stay in a small per-thread cache for
 * the next query, and what does not fit there goes back to the system at once (MADV_DONTNEED).
 *
 * Contract (phase 1 of CBRD-28848):
 *   - a context belongs to the thread that created it: only that thread allocates from it, frees into it, resets and
 *     deletes it.  The per-thread block cache needs no lock for that reason.
 *   - every block a context hands out lies inside the reserved range, aligned to MEMCTX_SLOT_SIZE, and starts with a
 *     MEMCTX_BLOCK header.  memctx_owns_ptr () is two comparisons, which lets db_private_free () route a pointer to its
 *     context without asking which heap is current.
 *   - a block keeps the kind (GENERAL or ROW) it first served for as long as the server runs, cached or not, so that a
 *     late free of a row value (a value cleared after its row context was reset, deleted, or its block went to another
 *     row context) always finds a ROW header and does nothing.
 *   - SERVER_MODE and SA_MODE share this implementation (SA executes the server side on one thread).  CS_MODE has no
 *     contexts: the functions below fall back to malloc/free there, and memctx_create () returns NULL.
 */

#ifndef _MEMORY_CONTEXT_H_
#define _MEMORY_CONTEXT_H_

#ident "$Id$"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* not thread_compat.hpp: thread_entry.hpp includes this header, and THREAD_ENTRY must come from thread_entry.hpp then */
#include "porting.h"

typedef enum memctx_kind
{
  MEMCTX_KIND_NONE = 0,		/* a block nobody used yet, or one whose pages went back to the system */
  MEMCTX_GENERAL = 1,		/* size class chunks (8 byte header): freed one by one, or all at once */
  MEMCTX_ROW = 2		/* pointer bump only: a free does nothing, a reset releases everything */
} MEMCTX_KIND;

typedef struct memctx MEMCTX;
typedef struct memctx_block MEMCTX_BLOCK;
typedef struct memctx_chunk MEMCTX_CHUNK;
typedef struct memctx_thread MEMCTX_THREAD;
typedef struct memctx_callback MEMCTX_CALLBACK;

/* A slot is the unit of the reserved range: every block starts on a slot boundary, so the header of the block that
 * holds a pointer is the pointer with its low bits cleared.  64 KiB: a block's untouched pages cost no memory, so a
 * small context pays only for the pages it writes, and a context that grows takes few blocks. */
#define MEMCTX_SLOT_SHIFT 16
#define MEMCTX_SLOT_SIZE ((size_t) 1 << MEMCTX_SLOT_SHIFT)
#define MEMCTX_BLOCK_HEADER_SIZE 64

/* every pointer a context returns is aligned like malloc's (alignof (max_align_t)): plan arrays hold __int128 */
#define MEMCTX_ALIGN 16

/* GENERAL chunks: an 8 byte header (the size class) before 16 byte aligned user memory.  The classes are the chunk
 * sizes, header included: 16 B .. 8 KiB in powers of two.  A request above the last class takes a block of its own
 * (a large chunk), which goes back as soon as it is freed. */
#define MEMCTX_CHUNK_HEADER_SIZE 8
#define MEMCTX_MIN_CLASS_SHIFT 4
#define MEMCTX_NUM_CLASSES 10
#define MEMCTX_MAX_CHUNK ((size_t) 1 << (MEMCTX_MIN_CLASS_SHIFT + MEMCTX_NUM_CLASSES - 1))
#define MEMCTX_MAX_SMALL (MEMCTX_MAX_CHUNK - MEMCTX_CHUNK_HEADER_SIZE)
#define MEMCTX_CLASS_LARGE 0xffU
/* where a GENERAL block's chunks start: 8 past the header so that the user memory after each chunk header is aligned */
#define MEMCTX_GENERAL_DATA_OFFSET (MEMCTX_BLOCK_HEADER_SIZE + MEMCTX_CHUNK_HEADER_SIZE)
/* where a large chunk's header sits in its block: the user memory after it is aligned */
#define MEMCTX_LARGE_CHUNK_OFFSET (MEMCTX_BLOCK_HEADER_SIZE + MEMCTX_ALIGN - MEMCTX_CHUNK_HEADER_SIZE)

/* ROW requests above this take a block of their own instead of wasting the rest of the current one */
#define MEMCTX_ROW_MAX_BUMP (MEMCTX_SLOT_SIZE / 4)

/* A thread keeps the runs its contexts released, so the next allocation of the same size takes no lock and no system
 * call.  Normal runs (1..16 slots) are kept by exact length up to memctx_thread_cache_size; a larger run is rounded up
 * to a power of two slots (2 MiB, 4 MiB, ...) when it is taken, so runs of one class serve each other, and a few of
 * each class are kept up to memctx_thread_large_cache_size.  A run released beyond those caps waits on the thread's
 * pending list -- still reusable -- until the pending runs pass MEMCTX_PENDING_FLUSH_BYTES or the outermost execution
 * ends (memctx_thread_trim ()); then they go back to the system together (MADV_DONTNEED), never one by one on the
 * free path. */
#define MEMCTX_CACHE_MAX_RUN 16
#define MEMCTX_CACHE_KINDS 2
#define MEMCTX_LARGE_CLASS_MIN_SHIFT 5	/* the smallest large class: 32 slots, 2 MiB */
#define MEMCTX_LARGE_CLASSES 9	/* 32 .. 8192 slots: the largest run memctx_bypass_size (at most 256 MB) needs */
#define MEMCTX_LARGE_CLASS_ENTRIES 2	/* kept runs per large class */
#define MEMCTX_CACHE_BUCKETS (MEMCTX_CACHE_MAX_RUN + MEMCTX_LARGE_CLASSES)
#define MEMCTX_PENDING_FLUSH_BYTES ((size_t) 64 * 1024 * 1024)
/* a large request takes the large run released last when it fits and is at most this many times its class: varying
 * sizes then keep writing one hot run, as glibc's heap does, instead of a run per class */
#define MEMCTX_LARGE_REUSE_RATIO 16
/* a thread adds its block counts to the server totals once they move this far (no atomic per block) */
#define MEMCTX_ACCOUNT_BATCH ((int64_t) 1024 * 1024)

struct memctx_block
{
  MEMCTX *owner;		/* the context holding the block, NULL while cached or free */
  MEMCTX_BLOCK *next;		/* the owner's blocks, or the cache's list of runs of this length */
  MEMCTX_BLOCK *prev;
  uint32_t nslots;		/* run length in slots */
  uint8_t kind;			/* MEMCTX_KIND it first served; kept for the run's life (memctx_free ()) */
  uint8_t large;		/* holds a single large chunk */
  uint16_t reserved;
  int32_t mmon_stat;		/* SERVER_MODE memory monitor stat the block is charged to, -1 for none */
  uint32_t magic;
};

struct memctx_chunk
{
  uint32_t cls;			/* size class, or MEMCTX_CLASS_LARGE */
  uint32_t check;		/* debug: live or freed (double free check); not written by the release fast path */
};

struct memctx_callback
{
  void (*func) (void *arg);
  void *arg;
  MEMCTX_CALLBACK *next;
};

struct memctx
{
  /* the allocation fast path reads these, keep them on the first cache line (MEM-05) */
  uint8_t kind;
  bool reset_slow;		/* a reset has more to do than rewinding the first block */
  uint16_t flags;		/* MEMCTX_FLAG_* */
  uint32_t magic;
  char *bump_ptr;		/* next free byte of the current block */
  char *bump_end;		/* end of the current block */
  char *last_alloc;		/* ROW: the latest allocation, which a realloc can grow in place */
  char *reset_ptr;		/* where the first block's data starts: a fast reset rewinds bump_ptr there */
  void *freelist[MEMCTX_NUM_CLASSES];	/* GENERAL: freed chunks by size class */

  /* the rest is read only when a block comes or goes, and by the tree operations */
  const char *name;
  MEMCTX *parent;
  MEMCTX *first_child;
  MEMCTX *next_sibling;
  MEMCTX *prev_sibling;
  MEMCTX_BLOCK *blocks;		/* every block the context holds, the newest first */
  MEMCTX_BLOCK *keeper;		/* the first block: a reset keeps it */
  MEMCTX_CALLBACK *callbacks;	/* called before a reset or a delete releases the memory, the latest first */
  MEMCTX_THREAD *ts;		/* the owning thread's state: its block cache */
  size_t mem_allocated;		/* bytes of the blocks the context holds (block granular) */
  uint64_t serial;		/* unique among the contexts of the owning thread: with the context's address, tells a
				 * stale pointer to it from a live one */
  int mmon_stat;		/* SERVER_MODE memory monitor stat of the context's name, -1 for none */
};

/* the per-thread state: SERVER_MODE keeps it in the thread entry, SA_MODE has one for the process */
struct memctx_thread
{
  MEMCTX *current;		/* the context db_private_alloc () takes from; NULL outside a switched window */
  MEMCTX *query;		/* the execution context of the innermost qexec_execute_query (), NULL outside one */
  /* released runs by kind and bucket (1..16 slots by length, then the large classes): kept ones survive the trim,
   * pending ones are reused until the trim or a flush returns them */
  MEMCTX_BLOCK *cache[MEMCTX_CACHE_KINDS][MEMCTX_CACHE_BUCKETS];
  MEMCTX_BLOCK *pending[MEMCTX_CACHE_KINDS][MEMCTX_CACHE_BUCKETS];
  int large_kept[MEMCTX_CACHE_KINDS][MEMCTX_LARGE_CLASSES];	/* kept runs per large class */
  MEMCTX_BLOCK *large_mru[MEMCTX_CACHE_KINDS];	/* the large run released last, kept or pending (NULL when none) */
  size_t cached_bytes;		/* bytes of the kept normal runs */
  size_t large_cached_bytes;	/* bytes of the kept large runs */
  size_t pending_bytes;		/* bytes of the pending runs */
  size_t mem_allocated;		/* bytes of the blocks this thread's contexts hold */
  int64_t delta_in_use;		/* not yet added to the server's total of blocks in contexts */
  int64_t delta_cached;		/* not yet added to the server's total of cached runs */
  int live_contexts;		/* contexts created and not deleted yet (leak check) */
  uint64_t serial_counter;	/* the last serial given to a context of this thread */
};

#if defined (SERVER_MODE) || defined (SA_MODE)

/* the thread entry's type by its own name: thread_entry.hpp includes this header before THREAD_ENTRY exists */
namespace cubthread
{
  class entry;
}

/* the reserved range [memctx_Range_start, memctx_Range_end); empty (start > end) while contexts are off.  Written once
 * by the first context creation; a thread that reads either half before the other still sees an empty range, which
 * is right for it: it cannot hold a context pointer yet. */
extern char *memctx_Range_start;
extern char *memctx_Range_end;

#if defined (SA_MODE)
extern MEMCTX_THREAD memctx_Sa_thread;
#endif

/* requests above this many bytes bypass contexts (memctx_bypass_size): the private heap serves them */
extern size_t memctx_Bypass_size;

/* the hidden parameters the backend reads once (memctx_initialize_backend ()) */
typedef struct memctx_config MEMCTX_CONFIG;
struct memctx_config
{
  bool enable;			/* memctx_enable */
  size_t reserve_size;		/* memctx_reserve_size */
  size_t thread_cache_size;	/* memctx_thread_cache_size */
  size_t thread_large_cache_size;	/* memctx_thread_large_cache_size */
  size_t bypass_size;		/* memctx_bypass_size */
  bool large_hugepage;		/* memctx_large_hugepage */
};

extern int memctx_initialize_backend (const MEMCTX_CONFIG * config);
extern bool memctx_is_enabled (void);
extern MEMCTX_THREAD *memctx_get_thread_state (cubthread::entry * thread_p);
extern void memctx_thread_trim (MEMCTX_THREAD * ts);
extern void memctx_thread_final (MEMCTX_THREAD * ts);

extern MEMCTX *memctx_create (MEMCTX * parent, const char *name, MEMCTX_KIND kind, cubthread::entry * thread_p);
extern int memctx_init (MEMCTX * ctx, MEMCTX * parent, const char *name, MEMCTX_KIND kind, cubthread::entry * thread_p);
extern void memctx_delete (MEMCTX * ctx);
extern void memctx_reset_slow (MEMCTX * ctx);
extern void memctx_register_reset_callback (MEMCTX * ctx, MEMCTX_CALLBACK * cb, void (*func) (void *), void *arg);

extern void *memctx_alloc_slow (MEMCTX * ctx, size_t size);
extern void memctx_free_general (void *ptr);
extern void *memctx_realloc (MEMCTX * ctx, void *ptr, size_t size);
extern void *memctx_realloc_ptr (void *ptr, size_t size);
extern size_t memctx_usable_size (const void *ptr);
extern MEMCTX *memctx_switch (cubthread::entry * thread_p, MEMCTX * ctx);

extern size_t memctx_mem_allocated (const MEMCTX * ctx, bool recurse);
extern size_t memctx_server_mem_allocated (void);
extern size_t memctx_server_mem_cached (void);
extern uint64_t memctx_debug_large_alloc_count (void);
extern uint64_t memctx_debug_bypass_count (void);

/* whether a request is too large for a context (memctx_bypass_size): memctx_alloc () refuses it, and the caller takes
 * the private heap -- db_private_alloc () does so on its own */
static inline bool
memctx_bypasses (size_t size)
{
  return size > memctx_Bypass_size;
}

/*
 * memctx_owns_ptr () - whether a pointer came from a context: two comparisons, no lock, no thread lookup
 */
static inline bool
memctx_owns_ptr (const void *ptr)
{
  return (const char *) ptr >= memctx_Range_start && (const char *) ptr < memctx_Range_end;
}

/* the header of the block holding a pointer a context returned */
static inline MEMCTX_BLOCK *
memctx_block_of (const void *ptr)
{
  return (MEMCTX_BLOCK *) ((uintptr_t) ptr & ~(uintptr_t) (MEMCTX_SLOT_SIZE - 1));
}

/* whether a pointer is a row context's: it needs no free, and a reset of its context may have released it already */
static inline bool
memctx_is_row_ptr (const void *ptr)
{
  return memctx_owns_ptr (ptr) && memctx_block_of (ptr)->kind == MEMCTX_ROW;
}

/* the size class of a GENERAL request of size bytes (at most MEMCTX_MAX_SMALL) */
static inline int
memctx_size_class (size_t size)
{
  size_t total = size + MEMCTX_CHUNK_HEADER_SIZE;

  if (total <= ((size_t) 1 << MEMCTX_MIN_CLASS_SHIFT))
    {
      return 0;
    }
#if defined (__GNUC__)
  return (int) (64 - __builtin_clzll ((unsigned long long) (total - 1))) - MEMCTX_MIN_CLASS_SHIFT;
#else
  {
    int cls = 0;

    while (((size_t) 1 << (cls + MEMCTX_MIN_CLASS_SHIFT)) < total)
      {
	cls++;
      }
    return cls;
  }
#endif
}

/*
 * memctx_alloc () - size bytes from a context, aligned to MEMCTX_ALIGN; NULL (no error set) when no block is left
 *
 * The release fast path is a pointer bump (ROW), or a free list pop or a bump (GENERAL), inline: the row loop calls
 * it through db_private_alloc () for every value it computes in a row context.  A debug build takes the checked path
 * for every allocation.
 */
static inline void *
memctx_alloc (MEMCTX * ctx, size_t size)
{
#if defined (NDEBUG)
  if (ctx->kind == MEMCTX_ROW)
    {
      size_t need = ((size | 1) + (MEMCTX_ALIGN - 1)) & ~(size_t) (MEMCTX_ALIGN - 1);

      if (likely (need <= (size_t) (ctx->bump_end - ctx->bump_ptr)))
	{
	  char *p = ctx->bump_ptr;

	  ctx->bump_ptr += need;
	  ctx->last_alloc = p;
	  return p;
	}
    }
  else if (likely (size <= MEMCTX_MAX_SMALL))
    {
      int cls = memctx_size_class (size);
      void *p = ctx->freelist[cls];
      size_t total;

      if (p != NULL)
	{
	  ctx->freelist[cls] = *(void **) p;
	  return p;
	}
      total = (size_t) 1 << (cls + MEMCTX_MIN_CLASS_SHIFT);
      if (likely (total <= (size_t) (ctx->bump_end - ctx->bump_ptr)))
	{
	  MEMCTX_CHUNK *chunk = (MEMCTX_CHUNK *) ctx->bump_ptr;

	  ctx->bump_ptr += total;
	  chunk->cls = (uint32_t) cls;
	  return (char *) chunk + MEMCTX_CHUNK_HEADER_SIZE;
	}
    }
#endif
  return memctx_alloc_slow (ctx, size);
}

/*
 * memctx_free () - give back a pointer a context returned: a row context's is left for its reset, a GENERAL chunk
 *		    goes to its context's free list (a large one back to the block cache at once)
 */
static inline void
memctx_free (void *ptr)
{
  if (memctx_block_of (ptr)->kind == MEMCTX_ROW)
    {
      return;
    }
  memctx_free_general (ptr);
}

/*
 * memctx_reset () - release everything allocated from a context since its creation or its last reset; its children
 *		     are deleted.  A row context with a single block rewinds its pointer and is done.
 */
static inline void
memctx_reset (MEMCTX * ctx)
{
#if defined (NDEBUG)
  if (likely (!ctx->reset_slow))
    {
      ctx->bump_ptr = ctx->reset_ptr;
      ctx->last_alloc = NULL;
      return;
    }
#endif
  memctx_reset_slow (ctx);
}

/* make ctx the context db_private_alloc () takes from on the thread of ts; returns the one it replaces */
static inline MEMCTX *
memctx_thread_switch (MEMCTX_THREAD * ts, MEMCTX * ctx)
{
  MEMCTX *old = ts->current;

  ts->current = ctx;
  return old;
}

#else /* CS_MODE */

/* the client has no executor and no contexts: allocations fall back to malloc, and no pointer is a context's */
static inline bool
memctx_owns_ptr (const void *ptr)
{
  (void) ptr;
  return false;
}

static inline bool
memctx_is_row_ptr (const void *ptr)
{
  (void) ptr;
  return false;
}

static inline bool
memctx_is_enabled (void)
{
  return false;
}

static inline MEMCTX *
memctx_create (MEMCTX * parent, const char *name, MEMCTX_KIND kind, void *thread_p)
{
  (void) parent;
  (void) name;
  (void) kind;
  (void) thread_p;
  return NULL;
}

static inline void
memctx_delete (MEMCTX * ctx)
{
  (void) ctx;
}

static inline void
memctx_reset (MEMCTX * ctx)
{
  (void) ctx;
}

static inline void *
memctx_alloc (MEMCTX * ctx, size_t size)
{
  (void) ctx;
  return malloc (size);
}

static inline void
memctx_free (void *ptr)
{
  free (ptr);
}

static inline void *
memctx_realloc (MEMCTX * ctx, void *ptr, size_t size)
{
  (void) ctx;
  return realloc (ptr, size);
}

static inline MEMCTX *
memctx_switch (void *thread_p, MEMCTX * ctx)
{
  (void) thread_p;
  (void) ctx;
  return NULL;
}

#endif /* CS_MODE */

#endif /* _MEMORY_CONTEXT_H_ */
