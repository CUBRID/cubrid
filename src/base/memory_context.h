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
 * the next query, and what does not fit there goes back to the system in batches by the end of the query
 * (MADV_DONTNEED).  A request above memctx_bypass_size (1 MiB) is not a context's: the private heap serves it as
 * before, since a run that large would cost a fault per page each time it comes back from the system.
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
 *
 * Phase 3 makes a context the default allocator of db_private_alloc () (memory_context.c, "requests"):
 *   - a bracket is the span of one client request (net_server_request ()), or of the outermost enter_server () ..
 *     exit_server () of SA, counted by a depth so that a nested enter (a method call's) does not close it.  Inside it
 *     the thread's base is its request context, a GENERAL root made at its first bracket and reset at each bracket's
 *     end, where the private heap was cleared before; current defaults to base.  The private heap still serves what a
 *     context refuses (above memctx_bypass_size, or no block left), the global heap windows (private heap id 0) still
 *     take malloc, and daemons, which open no bracket, keep the private heap.  memctx_request_context=no opens no
 *     bracket: everything takes the private heap as before.
 *   - a GENERAL chunk carries the epoch its context had when the chunk was carved; a reset gives the context a new
 *     epoch.  A free on a thread that does not own the chunk's context, or of a chunk of an older epoch, does nothing
 *     (memctx_free_checked ()): the owner's next reset takes the chunk back.  An address carved again in the current
 *     epoch cannot be told from the chunk carved there now, so a late free of it still frees that chunk -- as a late
 *     free into a cleared private heap did.
 *   - a thread entry going back to its pool gives its request context and its cached runs back
 *     (memctx_thread_release ()).
 *
 * Phase 2 adds what an operator's work memory needs (memory_context.c, "work memory"):
 *   - a large chunk (memctx_alloc_large ()): malloc'd with a small header and linked to a context, which frees it at
 *     its reset or delete if its owner did not.  For arrays above memctx_bypass_size that should still be a context's
 *     (counted with it, gone with it on an error path): glibc serves them as before contexts existed.
 *   - a grant (memctx_grant_acquire ()): the ceiling an operator (hash join, hash GROUP BY, hash list scan, memoize,
 *     subquery cache) runs with, taken when it starts and kept until it ends.  It is its parameter as before, unless
 *     the server's work memory is past half of its limit or the query's budget is used up: then it is smaller, and the
 *     operator spills (or stops caching) earlier with the same plan and the same result.
 *   - a reservation (memctx_grant_reserve ()): what an operator that keeps its memory outside contexts adds to the
 *     server's work memory, so that the grants of the others see it.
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
typedef struct memctx_large MEMCTX_LARGE;
typedef struct memctx_budget MEMCTX_BUDGET;
typedef struct memctx_grant MEMCTX_GRANT;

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

/* MEMCTX flags the allocator outside memory_context.c reads (the others are memory_context.c's) */
#define MEMCTX_FLAG_TRACKED 0x8	/* a debug build's resource tracker counts its chunks, as the private heap's */
#define MEMCTX_FLAG_REQUEST 0x10	/* a thread's request context (memctx_request_begin ()) */

/* ROW requests above this take a block of their own instead of wasting the rest of the current one */
#define MEMCTX_ROW_MAX_BUMP (MEMCTX_SLOT_SIZE / 4)

/* A thread keeps the runs its contexts released, so the next allocation of the same size takes no lock and no system
 * call.  Runs of 1..17 slots (a 1 MiB request with its headers: requests above memctx_bypass_size, 1 MiB by default,
 * are not a context's) are kept by exact length up to memctx_thread_cache_size.  A run released beyond that waits on
 * the thread's pending list -- still reusable -- until the pending runs pass MEMCTX_PENDING_FLUSH_BYTES (then the
 * oldest go, down to half) or the outermost execution ends (memctx_thread_trim (): all go); they go back to the system
 * together (MADV_DONTNEED), never one by one on the free path.  A longer run, possible only with memctx_bypass_size
 * raised, goes back as soon as it is released. */
#define MEMCTX_CACHE_MAX_RUN 17
#define MEMCTX_CACHE_KINDS 2
#define MEMCTX_PENDING_FLUSH_BYTES ((size_t) 64 * 1024 * 1024)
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
  uint16_t cls;			/* size class, or MEMCTX_CLASS_LARGE */
  uint16_t state;		/* debug: live or freed (double free check); 0 from the release fast path */
  uint32_t epoch;		/* the context's epoch when the chunk was carved (memctx_free_checked ()) */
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
  uint32_t epoch;		/* GENERAL: changes at every reset; a chunk carved before it is not freed into it */
  int32_t debug_live;		/* debug: GENERAL chunks handed out and not freed since the last reset */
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
  size_t mem_allocated;		/* bytes of the blocks and the large chunks the context holds (block granular) */
  uint64_t serial;		/* unique among the contexts of the owning thread: with the context's address, tells a
				 * stale pointer to it from a live one */
  int mmon_stat;		/* SERVER_MODE memory monitor stat of the context's name, -1 for none */
  MEMCTX_LARGE *large_head;	/* the large chunks (memctx_alloc_large ()) a reset or the delete frees, the newest first */
};

/* The header of a large chunk: malloc'd with it, before the user memory (16 byte aligned, as malloc's) */
struct memctx_large
{
  MEMCTX *owner;		/* the context that frees it at its reset or delete, NULL for a chunk of no context */
  MEMCTX_LARGE *prev;
  MEMCTX_LARGE *next;
  size_t size;			/* the user bytes, what the context and the server count for it */
  uint64_t magic;
  uint64_t reserved;
};

/* The work memory budget of one execution (qexec_execute_query ()): the grants its operators hold.  It lives on the
 * executing thread's stack; only that thread touches it (parallel workers never do). */
struct memctx_budget
{
  MEMCTX_BUDGET *parent;	/* the budget of the enclosing execution on the same thread, NULL for the outermost */
  uint64_t serial;		/* with the budget's address, tells a live budget from a stale pointer to a dead one */
  uint64_t limit;		/* what the grants alive at once may sum to (memctx_query_work_mem_size), 0: no limit */
  uint64_t granted;		/* the grants taken and not released yet */
  uint64_t peak;		/* the most granted at once */
};

/* An operator's grant: zero (all fields) means it holds none, which is what XASL unpacking leaves in a node */
struct memctx_grant
{
  uint64_t bytes;		/* the ceiling the operator runs with (memctx_grant_acquire ()) */
  int64_t reserved;		/* what the operator added to the server's work memory (memctx_grant_reserve ()) */
  MEMCTX_BUDGET *budget;	/* the budget the grant counts in, compared and never followed (memctx_grant_release ()) */
  uint64_t budget_serial;
  MEMCTX_THREAD *owner;		/* the thread that acquired it, the only one that reserves on it and releases it (a
				 * debug build checks it); compared, never followed */
  bool held;			/* acquired and not released yet */
};

/* the per-thread state: SERVER_MODE keeps it in the thread entry, SA_MODE has one for the process */
struct memctx_thread
{
  MEMCTX *current;		/* the context db_private_alloc () takes from: base, or a switched window's; NULL outside a
				 * bracket */
  MEMCTX *query;		/* the execution context of the innermost qexec_execute_query (), NULL outside one */
  MEMCTX *base;			/* the request context while a bracket is open (memctx_request_begin ()), NULL outside */
  MEMCTX *request;		/* the thread's request context: made at its first bracket, reset at each bracket's end,
				 * deleted when the thread entry goes back to its pool (memctx_thread_release ()) */
  int depth;			/* brackets begun and not ended: only the outermost end resets the request context */
  bool lea_dirty;		/* the private heap served a request since db_clear_private_heap () last cleared it */
  /* released runs by kind and length (1..17 slots): kept ones survive the trim, pending ones are reused until the trim
   * or a flush returns them */
  MEMCTX_BLOCK *cache[MEMCTX_CACHE_KINDS][MEMCTX_CACHE_MAX_RUN];
  MEMCTX_BLOCK *pending[MEMCTX_CACHE_KINDS][MEMCTX_CACHE_MAX_RUN];
  size_t cached_bytes;		/* bytes of the kept runs */
  size_t pending_bytes;		/* bytes of the pending runs */
  size_t mem_allocated;		/* bytes of the blocks this thread's contexts hold */
  int64_t delta_in_use;		/* not yet added to the server's total of blocks in contexts */
  int64_t delta_cached;		/* not yet added to the server's total of cached runs */
  int live_contexts;		/* contexts created and not deleted yet (leak check) */
  uint64_t serial_counter;	/* the last serial given to a context or a budget of this thread */
  MEMCTX_BUDGET *account;	/* the budget of the innermost qexec_execute_query (), NULL outside one (and on workers) */
  int64_t reserved;		/* the reservations this thread made and released, summed: exact, for the leak check */
  int64_t delta_reserved;	/* not yet added to the server's total of reservations */
};

/* the least a grant gives: a hash join budget the fanout computation still splits into 8 partitions or more
 * (hjoin_compute_fanout_and_bps (): some 940 KiB usable, 14 slots of 4 pages or 58 of one), and a hash GROUP BY table
 * that holds a few thousand groups; the hash list scan, memoize and the subquery cache have 0 -- the file-based hash,
 * or no caching */
#define MEMCTX_GRANT_FLOOR_HASH_JOIN ((uint64_t) 1024 * 1024)
#define MEMCTX_GRANT_FLOOR_HASH_GBY ((uint64_t) 256 * 1024)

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

/* requests above this many bytes are not a context's (memctx_bypass_size, 1 MiB by default): the existing heap serves
 * them, as before contexts existed */
extern size_t memctx_Bypass_size;

/* the hidden parameters the backend reads once (memctx_initialize_backend ()) */
typedef struct memctx_config MEMCTX_CONFIG;
struct memctx_config
{
  bool enable;			/* memctx_enable */
  size_t reserve_size;		/* memctx_reserve_size */
  size_t thread_cache_size;	/* memctx_thread_cache_size */
  size_t bypass_size;		/* memctx_bypass_size */
  bool request_context;		/* memctx_request_context */
  size_t request_max_chunk;	/* memctx_request_max_chunk; 0: bypass_size */
};

/* the request context serves requests up to this many bytes (memctx_request_max_chunk): the private heap serves the
 * larger ones, as a context's refusal makes it.  Never below the largest size class: those always stay */
extern size_t memctx_Request_max_chunk;

extern int memctx_initialize_backend (const MEMCTX_CONFIG * config);
extern bool memctx_is_enabled (void);
extern MEMCTX_THREAD *memctx_get_thread_state (cubthread::entry * thread_p);
extern void memctx_thread_trim_slow (MEMCTX_THREAD * ts);
extern void memctx_thread_final (MEMCTX_THREAD * ts);
extern void memctx_thread_release (MEMCTX_THREAD * ts);

/* the brackets of the request context (phase 3) */
extern void memctx_request_begin (cubthread::entry * thread_p);
extern bool memctx_request_end (cubthread::entry * thread_p);
extern uint64_t memctx_foreign_free_count (void);

extern MEMCTX *memctx_create (MEMCTX * parent, const char *name, MEMCTX_KIND kind, cubthread::entry * thread_p);
extern int memctx_init (MEMCTX * ctx, MEMCTX * parent, const char *name, MEMCTX_KIND kind, cubthread::entry * thread_p);
extern int memctx_init_lazy (MEMCTX * ctx, const char *name, MEMCTX_KIND kind, cubthread::entry * thread_p);
extern void memctx_delete (MEMCTX * ctx);
extern void memctx_reset_slow (MEMCTX * ctx);
extern void memctx_register_reset_callback (MEMCTX * ctx, MEMCTX_CALLBACK * cb, void (*func) (void *), void *arg);

extern void *memctx_alloc_slow (MEMCTX * ctx, size_t size);
extern void memctx_free_general (void *ptr);
extern bool memctx_free_checked_slow (MEMCTX_THREAD * ts, void *ptr);
extern bool memctx_ptr_is_live (MEMCTX_THREAD * ts, const void *ptr);
extern void memctx_refused (const char *what, const void *ptr);
extern void memctx_free_moved (void *ptr);
extern void *memctx_realloc (MEMCTX * ctx, void *ptr, size_t size);
extern void *memctx_realloc_ptr (void *ptr, size_t size);
extern void *memctx_realloc_live (void *ptr, size_t size);
extern size_t memctx_usable_size (const void *ptr);
extern MEMCTX *memctx_switch (cubthread::entry * thread_p, MEMCTX * ctx);

extern size_t memctx_mem_allocated (const MEMCTX * ctx, bool recurse);
extern size_t memctx_server_mem_allocated (void);
extern size_t memctx_server_mem_cached (void);
extern uint64_t memctx_debug_bypass_count (void);

/* large chunks: any size, malloc'd, owned by ctx (NULL: by nobody, a plain malloc with a header) */
extern void *memctx_alloc_large (MEMCTX * ctx, size_t size);
extern void *memctx_calloc_large (MEMCTX * ctx, size_t size);
extern void memctx_free_large (void *ptr);

/* work memory: grants, reservations, budgets (memory_context.c) */
extern uint64_t memctx_grant_compute (uint64_t ceiling, uint64_t floor, uint64_t server_work_mem,
				      uint64_t server_limit, uint64_t query_limit, uint64_t query_granted);
extern uint64_t memctx_grant_acquire (cubthread::entry * thread_p, MEMCTX_GRANT * grant, uint64_t ceiling,
				      uint64_t floor);
extern void memctx_grant_shrink (cubthread::entry * thread_p, MEMCTX_GRANT * grant, uint64_t bytes);
extern void memctx_grant_reserve (cubthread::entry * thread_p, MEMCTX_GRANT * grant, int64_t bytes);
extern void memctx_grant_release (cubthread::entry * thread_p, MEMCTX_GRANT * grant);
extern void memctx_budget_begin (MEMCTX_THREAD * ts, MEMCTX_BUDGET * budget, uint64_t limit);
extern void memctx_budget_end (MEMCTX_THREAD * ts, MEMCTX_BUDGET * budget);
extern uint64_t memctx_server_work_mem (void);
extern uint64_t memctx_server_work_mem_limit (void);
/* the conf's numbers for the automatic L and reservation (pure; memory_context.c) */
extern uint64_t memctx_memory_base (uint64_t phys, uint64_t cgroup, uint64_t data_buffer, uint64_t log_buffer);
extern uint64_t memctx_work_mem_limit_compute (uint64_t base);
extern uint64_t memctx_reserve_compute (uint64_t base, uint64_t explicit_limit, uint64_t explicit_reserve);

/* whether a request is too large for a context (memctx_bypass_size): memctx_alloc () refuses it (a debug build counts
 * it, memctx_debug_bypass_count ()), and the caller takes the existing heap -- db_private_alloc () falls through to it
 * on NULL, its realloc moves a context's value there when the value grows past this */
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
	  /* the header in one store: the class and the epoch (a chunk from the free list has the current epoch) */
	  const MEMCTX_CHUNK header = { (uint16_t) cls, 0, ctx->epoch };

	  ctx->bump_ptr += total;
	  *chunk = header;
	  return (char *) chunk + MEMCTX_CHUNK_HEADER_SIZE;
	}
    }
  if (unlikely (memctx_bypasses (size)))
    {
      /* refused without a call, so a request the private heap serves costs it no more than a comparison; a debug
       * build refuses in memctx_alloc_slow (), which counts it */
      return NULL;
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
 * memctx_free_checked () - db_private_free () of a context's pointer on the thread of ts
 *   return: whether the chunk went back to its context
 *
 * A row context's pointer is left for its reset.  A GENERAL chunk goes to its context's free list only if ts owns
 * the context and the chunk is of the context's current epoch: a free on another thread (the contract forbids it) or
 * after the context's reset (a late free) does nothing but count (memctx_foreign_free_count ()), and the owner's next
 * reset takes the chunk back.  The release fast path is inline: three comparisons and a push.
 */
static inline bool
memctx_free_checked (MEMCTX_THREAD * ts, void *ptr)
{
  MEMCTX_BLOCK *blk = memctx_block_of (ptr);

  if (blk->kind != MEMCTX_GENERAL)
    {
      return false;
    }
#if defined (NDEBUG)
  {
    const MEMCTX_CHUNK *chunk = (const MEMCTX_CHUNK *) ((char *) ptr - MEMCTX_CHUNK_HEADER_SIZE);
    MEMCTX *ctx = blk->owner;

    if (likely (ctx != NULL && ctx->ts == ts && chunk->epoch == ctx->epoch && chunk->cls < MEMCTX_NUM_CLASSES))
      {
	*(void **) ptr = ctx->freelist[chunk->cls];
	ctx->freelist[chunk->cls] = ptr;
	return true;
      }
  }
#endif /* NDEBUG */
  return memctx_free_checked_slow (ts, ptr);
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

/*
 * memctx_thread_trim () - the end of the thread's outermost execution or request: the pending runs go back to the
 *			   system in one batch and the thread's counts go to the server's totals -- a call only when
 *			   there is something to give back or to count (an execution that took no block has nothing)
 */
static inline void
memctx_thread_trim (MEMCTX_THREAD * ts)
{
  if (ts->pending_bytes != 0 || ts->delta_in_use != 0 || ts->delta_cached != 0 || ts->delta_reserved != 0)
    {
      memctx_thread_trim_slow (ts);
    }
}

/* the context db_private_alloc () takes from when no window is switched: the request context inside a bracket, NULL
 * (the private heap) outside one.  A window that must not take a shorter lived context's memory (a row's) switches
 * to it: its values live as long as the request, as they did on the private heap. */
static inline MEMCTX *
memctx_thread_base (const MEMCTX_THREAD * ts)
{
  return ts->base;
}

/* memctx_thread_switch () to the base of the thread (NULL: the calling thread); returns the context it replaces */
static inline MEMCTX *
memctx_switch_to_base (cubthread::entry * thread_p)
{
  MEMCTX_THREAD *ts = memctx_get_thread_state (thread_p);

  return memctx_thread_switch (ts, ts->base);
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

static inline void *
memctx_alloc_large (MEMCTX * ctx, size_t size)
{
  (void) ctx;
  return malloc (size);
}

static inline void *
memctx_calloc_large (MEMCTX * ctx, size_t size)
{
  (void) ctx;
  return calloc (1, size);
}

static inline void
memctx_free_large (void *ptr)
{
  free (ptr);
}

/* the client opens no bracket: its db_private_alloc () is the workspace's */
static inline void
memctx_request_begin (void *thread_p)
{
  (void) thread_p;
}

static inline bool
memctx_request_end (void *thread_p)
{
  (void) thread_p;
  return true;
}

#endif /* CS_MODE */

#endif /* _MEMORY_CONTEXT_H_ */
