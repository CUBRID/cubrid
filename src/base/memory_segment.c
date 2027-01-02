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
 * memory_segment.c - Work memory allocator (extent/segment allocator,
 *                    query-lifetime contexts with per-thread shards, O(1) shard adopt, MPSC remote_free, query accounts,
 *                    and two-stage hard-limit enforcement)
 *
 * The client library compiles the heap alone, for the workspace (quick_fit.c): it runs inside an application, which has
 * no limit, no accounts, no query contexts and no arenas. What it leaves out is in two "#if !defined (CS_MODE)" parts,
 * each with the stubs the heap needs in its #else.
 */

#include "config.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if !defined (WINDOWS)
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "memory_segment.h"
#include "error_manager.h"
#include "system_parameter.h"
#if defined (SERVER_MODE)
#include "thread_entry.hpp"
#include "thread_manager.hpp"	/* for thread_get_thread_entry_info */
#include "log_impl.h"		/* for logtb_is_current_active */
#include "session.h"
#include "connection_defs.h"
#include "resource_tracker.hpp"
#elif defined (SA_MODE)
extern unsigned int db_on_server;
extern UINTPTR private_heap_id;
#endif
#if !defined (CS_MODE)
#include "work_memory.h"
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined (SERVER_MODE) && !defined (NDEBUG)
#define WORKMEM_TRACK_QCTX
/* the functions themselves; other files call them through the macros that name their caller */
#undef memseg_alloc
#undef memseg_realloc
#endif

/* ==========================================================================
 * Constants
 * ========================================================================== */

#if defined (__GNUC__) || defined (__clang__)
#define MEMSEG_NOINLINE __attribute__ ((noinline))
#define MEMSEG_NOINLINE_COLD __attribute__ ((noinline, cold))
#else
#define MEMSEG_NOINLINE
#define MEMSEG_NOINLINE_COLD
#endif

#define MEMSEG_GRANULE_SHIFT       16U
#define MEMSEG_GRANULE_SIZE        ((size_t) 1U << MEMSEG_GRANULE_SHIFT)	/* 64 KiB */
#define MEMSEG_GRANULE_MASK        (MEMSEG_GRANULE_SIZE - 1U)

#define MEMSEG_MIN_SEG_BYTES       ((size_t) 512U * 1024U)	/* 512 KiB */
#define MEMSEG_MAX_SEG_BYTES       ((size_t) 256U * 1024U * 1024U)	/* 256 MiB */

#define MEMSEG_MIN_EXTENT_BYTES    ((size_t) 64U * 1024U)	/* 64 KiB */
#define WORKMEM_QCTX_MIN_EXTENT_BYTES ((size_t) 128U * 1024U)	/* 128 KiB: holds a 4-page temp file plus small query data */
#define MEMSEG_MAX_EXTENT_BYTES    ((size_t) 1024U * 1024U)	/* 1 MiB */
#define MEMSEG_LARGE_THRESHOLD     ((size_t) 1024U * 1024U)	/* > 1 MiB -> an extent of its own */
#define MEMSEG_MAX_ALLOC_SIZE      ((size_t) 1U << 47)	/* the address space; its granules fit in 32 bits */

#define MEMSEG_DECOMMIT_MIN_GRAN   4U	/* 256 KiB minimum OS decommit batch */
#define MEMSEG_DECOMMIT_BINS       12U	/* [512K, 1M), [1M, 2M), ..., [512M, 1G), [1G, +inf) */
#define MEMSEG_POOL_SCAN_MAX       32U	/* cap resident empty-segment scan to keep pop O(1) */
#define WORKMEM_RETAIN_CAP          ((size_t) 1U * 1024U * 1024U)	/* 1 MiB of free memory stays in a heap */
#define WORKMEM_QCTX_SLOT_BYTES     1024U	/* what the bootstrap allocator takes for a query context */
#define WORKMEM_QCTX_INLINE_BYTES   256U	/* the rest of the slot: a query that asks for less takes no extent */
#define WORKMEM_QCTX_FIRST_STEP     (MEMSEG_MIN_SEG_BYTES / 2)	/* the second segment of a query context is as small as the first */
#define WORKMEM_RELEASE_SKIP_BYTES  ((size_t) 128U * 1024U)	/* skip OS release of <= 128 KiB */
#define WORKMEM_GIVE_BACK_BYTES     ((size_t) 1024U * 1024U)	/* near the limit; see WORKMEM_GIVE_BACK_FROM () */
#define WORKMEM_COLLECT_FROM_BYTES  ((size_t) 4U * 1024U * 1024U)	/* a heap over this gives its empty extents too */
#define WORKMEM_LONG_RETAIN_MAX     ((size_t) 32U * 1024U * 1024U)	/* what a long-lived heap keeps free at most */
#define WORKMEM_REQ_LEAK_WARN_BYTES ((size_t) 1U * 1024U * 1024U)	/* optdebug warn threshold */

#define MEMSEG_ALIGN               16U
#define MEMSEG_MIN_CHUNK_BYTES     32U	/* 16B header + 16B min payload */
#define MEMSEG_NUM_BINS            28U	/* max chunk < 1 MiB fits in bins 0..27 */

#define MEMSEG_FLAG_IN_USE         ((uint64_t) 1U)
#define MEMSEG_FLAG_SENTINEL       ((uint64_t) 2U)
#define MEMSEG_FLAG_REMOTE         ((uint64_t) 4U)
#define MEMSEG_FLAG_ALIGNED        ((uint64_t) 8U)
#define MEMSEG_SIZE_MASK           (~((uint64_t) 15U))

#define MEMSEG_GRAN_USED           0U
#define MEMSEG_GRAN_FREE_RESIDENT  1U
#define MEMSEG_GRAN_DECOMMITTED    2U

#define MEMSEG_KIND_THREAD_LOCAL   1U
#define MEMSEG_KIND_QUERY_CTX      2U
#define MEMSEG_KIND_LARGE          3U	/* one block without a chunk header: the whole extent */
#define MEMSEG_KIND_WORKBUF        4U
#define MEMSEG_KIND_ARENA          5U
#define MEMSEG_KIND_SESSION_SMALL  6U	/* 4 KiB home unit in g_session_small_pool */
#define MEMSEG_KIND_SESSION        7U	/* 64 KiB+ overflow extent or large block of a session heap */
#define MEMSEG_KIND_SHARED         8U	/* 64 KiB..1 MiB extent of a named shared heap shard */
#define MEMSEG_KIND_SHARED_LARGE   9U	/* > 1 MiB direct mmap of a named shared heap */

#define MEMSEG_KIND_QCTX_PAGE      10U	/* bootstrap page of query contexts, which hold chunks in themselves (inline_mem) */

#define WORKMEM_SESSION_SMALL_UNIT_BYTES ((size_t) 4096U)
#define WORKMEM_SESSION_SMALL_UNIT_MASK  (WORKMEM_SESSION_SMALL_UNIT_BYTES - 1U)
#define WORKMEM_SESSION_SMALL_SEG_UNITS  64U
#define WORKMEM_SESSION_SMALL_SEG_BYTES  (WORKMEM_SESSION_SMALL_UNIT_BYTES * WORKMEM_SESSION_SMALL_SEG_UNITS)	/* 256 KiB */
#define WORKMEM_SESSION_SMALL_MAX_SEGS   4096U	/* 1 GiB = 262,144 concurrent sessions */
#define WORKMEM_SESSION_SMALL_KEEP_BYTES ((size_t) 1024U * 1024U)	/* 1 MiB idle segments kept */
#define SHMEM_COLD_SHARDS       1U
#define SHMEM_HOT_SHARDS        8U
/* room for the case that every heap has SHMEM_HOT_SHARDS, so a row of g_shared_heaps cannot pass the end */
#define SHMEM_MAX_TOTAL_SHARDS  ((uint32_t) SHMEM_ID_COUNT * SHMEM_HOT_SHARDS)

#define MEMSEG_L1_SIZE             (1U << 16)
#define MEMSEG_L2_SIZE             (1U << 16)
#define MEMSEG_POISON_BYTE         0xA5

#if !defined (NDEBUG)
#define MEMSEG_SYS_BUCKETS         64U
#endif

/* ==========================================================================
 * Internal Structures
 * ========================================================================== */

typedef struct memseg_chunk_hdr
{
  uint64_t prev_size;		/* 0 for first chunk in extent */
  uint64_t size_and_flags;	/* 16B-aligned total chunk size | flags in low 4 bits */
} memseg_chunk_hdr_t;

typedef struct memseg_free_node
{
  struct memseg_free_node *prev;
  struct memseg_free_node *next;
} memseg_free_node_t;

typedef struct memseg_remote_node
{
  memseg_chunk_hdr_t *next;
} memseg_remote_node_t;

typedef struct memseg_freelist
{
  uint32_t nonempty_mask;
  memseg_chunk_hdr_t *dv;	/* last split remainder kept outside the bins */
  memseg_free_node_t bins[MEMSEG_NUM_BINS];	/* sentinel circular doubly-linked lists */
} memseg_freelist_t;

typedef struct memseg_segment memseg_segment_t;
typedef struct memseg_extent_meta memseg_extent_meta_t;

struct memseg_segment
{
  void *base;			/* 64 KiB-aligned usable base */
  void *raw_base;		/* original mmap base (avoids prefix/suffix munmap) */
  size_t size;
  size_t raw_size;
  uint32_t total_granules;
  uint32_t used_granules;
  uint32_t free_resident_granules;
  memseg_segment_t *prev;
  memseg_segment_t *next;
  uint8_t granule_state[1];	/* flexible array of size total_granules */
};

#define MEMSEG_EXT_FLAG_ERR_OVERFLOW 0x01U

struct memseg_extent_meta
{
  uint8_t heap_kind;
  int8_t sh_tcache_slot;	/* cached shared-heap tcache_slot for MEMSEG_KIND_SHARED (-1 otherwise) */
  uint8_t ext_flags;		/* MEMSEG_EXT_FLAG_* */
  uint32_t seg_granule_offset;
  uint32_t gap_granule_offset;	/* of a work buffer: its granules nobody wrote yet, which are not counted */
  uint32_t gap_granules;
  void *base;
  size_t size;			/* multiple of 64 KiB */
#if !defined (NDEBUG)
  uint64_t owner_tid;		/* thread-local owner assertion only */
#endif
  workmem_heap_t *owner_heap;	/* also intrusive MPSC link for remote frees of large blocks */
  workmem_qctx_shard_t *qctx_shard;	/* non-NULL iff owned by a query_ctx shard */
  void *ext_owner;		/* session_heap_t* / shared_shard_t* / shared_heap_t* for kinds 7..9 */
  memseg_segment_t *segment;
  memseg_extent_meta_t *prev;
  memseg_extent_meta_t *next;
};

struct alignas (64) workmem_heap
{
  /* Hot cache line (offsets 0..63): touched on every memseg_alloc/memseg_free fast path. */
  void *first_ext_lo;		/* extents_head->base + sizeof(memseg_chunk_hdr_t), or NULL */
  size_t first_ext_span;	/* extents_head->size - 2 * sizeof(memseg_chunk_hdr_t), or 0 */
  size_t live_chunks;
  size_t live_bytes;
  workmem_query_account_t *account;
  uint64_t seen_reclaim_epoch;
  uint32_t stripe;		/* fixed counter stripe assigned at heap creation for this thread */
  uint8_t warm_extent;		/* 1 when the sole 64 KiB extent is kept idle and counted in freeable */
  /* Segregated freelist immediately follows cache line 0 (dv is at offset 8 inside fl). */
  memseg_freelist_t fl;
#if !defined (NDEBUG)
  uint64_t owner_tid;		/* 0 when unclaimed/idle, self_tid when active (debug assertion only) */
  uint64_t debug_clear_count;	/* alternates unmap and warm-extent paths in workmem_heap_clear () */
  bool debug_unmaps_at_claim;	/* the heap of a connection: workmem_heap_debug_claim () does the unmap */
  bool debug_unmap_due;
#endif
  memseg_segment_t *segments_head;
  uint32_t decommitted_nonempty_mask;
  uint32_t decommitted_seg_cnt;
  size_t decommitted_va_bytes;
  memseg_segment_t *decommitted_bins[MEMSEG_DECOMMIT_BINS];
  memseg_extent_meta_t *extents_head;
  memseg_extent_meta_t *large_head;
  memseg_extent_meta_t *workbufs_head;
  size_t next_seg_bytes;
  size_t next_extent_bytes;
  size_t untunable_bytes;
  size_t freeable_bytes;
  size_t release_base_bytes;	/* freeable bytes over WORKMEM_RETAIN_CAP kept after the last call-end sweep */
  /* Last attached query_ctx shard cache (owned by THREAD_ENTRY; guarded by unique qctx generation against ABA) */
  workmem_query_ctx_t *last_qctx;
  uint64_t last_qctx_gen;
  workmem_qctx_shard_t *last_shard;
  /* Per-thread warm control-struct caches (avoid per-query posix_memalign/calloc/free) */
  workmem_query_ctx_t *spare_qctx;
  workmem_query_account_t *spare_acc;
  memseg_extent_meta_t *spare_meta;
  uint64_t heap_tid;		/* unique non-zero ID for this heap (avoids __tls_get_addr in qctx paths) */
  uint64_t gen_prefix;		/* unique high 24 bits assigned at heap creation for lock-free qctx generations */
  uint64_t local_qctx_seq;	/* per-heap low 40-bit sequence for qctx->gen */
  uint32_t spare_meta_cnt;
  /* workmem_heap_create_long_lived () */
  size_t retain_bytes;		/* free memory it keeps; 0 for a heap that is cleared at the end of each request */
  memseg_extent_meta_t *empty_extent;	/* the last extent that became empty and was kept; it may be in use again */
  /* Lock-free MPSC inbox for empty resident segments returned by another slot of the same connection. */
  alignas (64) memseg_segment_t *returned_segs_head;
  size_t returned_freeable_bytes;
};

struct alignas (64) workmem_qctx_shard
{
  uint64_t owner_tid;		/* 0 = DETACHED, workmem_tid_from_heap () = owned exclusively by that thread */
  memseg_chunk_hdr_t *remote_free;	/* atomic MPSC singly-linked stack */
  memseg_extent_meta_t *remote_large_free;	/* atomic MPSC stack for cross-thread frees of large blocks */
  char pad0[40];

  workmem_query_ctx_t *qctx;
  workmem_qctx_shard_t *next_shard;
  memseg_freelist_t fl;
  memseg_segment_t *segments_head;
  memseg_extent_meta_t *extents_head;
  memseg_extent_meta_t *large_head;
  memseg_extent_meta_t *empty_extent;	/* the last extent that became empty near the limit and was kept; it may be in use again */
  size_t next_seg_bytes;
  size_t next_extent_bytes;
  size_t mapped_bytes;
  size_t freeable_bytes;
  size_t local_live_chunks;
  size_t local_live_bytes;
  bool is_inline;
  uint64_t origin_heap_tid;	/* heap_tid that created this shard; routes empty segments back on destroy */
};

static_assert (sizeof (workmem_qctx_shard_t) == 640U, "workmem_qctx_shard_t size must stay 10 cache lines");

#if !defined (NDEBUG)
typedef struct memseg_sys_node
{
  struct memseg_sys_node *prev;
  struct memseg_sys_node *next;
  void *ptr;
  size_t size;
  workmem_query_ctx_t *qctx;
} memseg_sys_node_t;

static pthread_mutex_t g_sys_qctx_lock = PTHREAD_MUTEX_INITIALIZER;
static memseg_sys_node_t *g_sys_qctx_buckets[MEMSEG_SYS_BUCKETS];

static inline size_t
memseg_sys_hash (const void *ptr)
{
  uintptr_t v = (uintptr_t) ptr;
  return (size_t) (((v >> 4) ^ (v >> 16)) & (MEMSEG_SYS_BUCKETS - 1U));
}

static void
workmem_sys_qctx_insert (memseg_sys_node_t * n)
{
  size_t b = memseg_sys_hash (n->ptr);
  pthread_mutex_lock (&g_sys_qctx_lock);
  n->prev = NULL;
  n->next = g_sys_qctx_buckets[b];
  if (g_sys_qctx_buckets[b] != NULL)
    {
      g_sys_qctx_buckets[b]->prev = n;
    }
  g_sys_qctx_buckets[b] = n;
  pthread_mutex_unlock (&g_sys_qctx_lock);
}

static memseg_sys_node_t *
workmem_sys_qctx_remove_ptr (void *ptr)
{
  size_t b = memseg_sys_hash (ptr);
  pthread_mutex_lock (&g_sys_qctx_lock);
  for (memseg_sys_node_t * n = g_sys_qctx_buckets[b]; n != NULL; n = n->next)
    {
      if (n->ptr == ptr)
	{
	  if (n->prev != NULL)
	    {
	      n->prev->next = n->next;
	    }
	  else
	    {
	      g_sys_qctx_buckets[b] = n->next;
	    }
	  if (n->next != NULL)
	    {
	      n->next->prev = n->prev;
	    }
	  pthread_mutex_unlock (&g_sys_qctx_lock);
	  return n;
	}
    }
  pthread_mutex_unlock (&g_sys_qctx_lock);
  return NULL;
}

static bool
workmem_sys_qctx_contains_ptr (const void *ptr)
{
  size_t b = memseg_sys_hash (ptr);
  pthread_mutex_lock (&g_sys_qctx_lock);
  for (memseg_sys_node_t * n = g_sys_qctx_buckets[b]; n != NULL; n = n->next)
    {
      if (n->ptr == ptr)
	{
	  pthread_mutex_unlock (&g_sys_qctx_lock);
	  return true;
	}
    }
  pthread_mutex_unlock (&g_sys_qctx_lock);
  return false;
}
#endif /* !NDEBUG */

struct alignas (64) workmem_query_ctx
{
  uint32_t active_users;	/* atomic refcount (starts at 1 for owner) */
  uint32_t destroy_pending;	/* atomic 0/1 */
  uint32_t destroyed;		/* atomic 0/1 (single-winner guard) */
  uint32_t abnormal_exit;	/* atomic 0/1 (error/abort/kill) */
  uint32_t inline_shard_used;	/* atomic 0/1: first shard embeds inline_shard without extra alloc */
  uint8_t inline_shard_inited;	/* 1 once inline_shard freelist sentinels are initialized (skip memset on reuse) */
#if !defined (NDEBUG)
  bool use_sys_malloc;
#endif
  uint64_t gen;			/* globally unique generation (0 reserved) to prevent last_qctx cache ABA */
  workmem_qctx_shard_t *shards_head;	/* atomic lock-free push-only list */
  workmem_query_account_t *account;
#if !defined (NDEBUG)
  int64_t sys_live_bytes;
  int64_t sys_live_chunks;
#endif
#if defined (WORKMEM_TRACK_QCTX)
  pthread_mutex_t track_lock;	/* any thread of the query takes and frees */
  cubbase::alloc_tracker * tracker;	/* NULL: no memory for it, the query is not tracked */
#endif
  workmem_qctx_shard_t inline_shard;
  alignas (MEMSEG_ALIGN) char inline_mem[WORKMEM_QCTX_INLINE_BYTES];	/* the first chunks of inline_shard, no extent */
};

static_assert (sizeof (workmem_query_ctx) <= WORKMEM_QCTX_SLOT_BYTES
	       && sizeof (workmem_query_ctx) > WORKMEM_QCTX_SLOT_BYTES / 2, "the slot of a query context");

static inline bool
workmem_qctx_holds_inline (const workmem_query_ctx_t * qctx, const void *ptr)
{
  return (uintptr_t) ptr - (uintptr_t) qctx->inline_mem < WORKMEM_QCTX_INLINE_BYTES;
}


#if defined (WORKMEM_TRACK_QCTX)
#define WORKMEM_QCTX_TRACK_MAX_ITEMS	32767

static void
workmem_qctx_track_start (workmem_query_ctx_t * qctx)
{
  pthread_mutex_init (&qctx->track_lock, NULL);
  void *raw = cub_sys_malloc (sizeof (cubbase::alloc_tracker), "qctx alloc tracker");
  qctx->tracker =
    (raw != NULL) ? placement_new ((cubbase::alloc_tracker *) raw, "Query Context Memory", true,
				   WORKMEM_QCTX_TRACK_MAX_ITEMS, "res_ptr") : NULL;
  if (qctx->tracker != NULL)
    {
      qctx->tracker->push_track ();
    }
}

/* writes what the query did not free, and stops there, also for a query that ended with an error */
static void
workmem_qctx_track_end (workmem_query_ctx_t * qctx)
{
  if (qctx->tracker != NULL)
    {
      qctx->tracker->pop_track ();
      using tracker_t = cubbase::alloc_tracker;
      qctx->tracker->~tracker_t ();
      cub_sys_free (qctx->tracker, "qctx alloc tracker");
      qctx->tracker = NULL;
    }
  pthread_mutex_destroy (&qctx->track_lock);
}

static void
workmem_qctx_track (workmem_query_ctx_t * qctx, const void *ptr, size_t size)
{
  if (qctx->tracker == NULL)
    {
      return;
    }
  pthread_mutex_lock (&qctx->track_lock);
  qctx->tracker->increment (cubbase::restrack_caller::get (), size, "query context", ptr);
  pthread_mutex_unlock (&qctx->track_lock);
}

/* before the free: another thread may get the same address at once */
static void
workmem_qctx_untrack (workmem_query_ctx_t * qctx, const void *ptr)
{
  if (qctx->tracker == NULL)
    {
      return;
    }
  pthread_mutex_lock (&qctx->track_lock);
  qctx->tracker->decrement (ptr);
  pthread_mutex_unlock (&qctx->track_lock);
}
#endif /* WORKMEM_TRACK_QCTX */

/* ==========================================================================
 * Global State (64B padded to avoid false sharing across threads); that of the limit is with the accounts
 * ========================================================================== */

typedef struct alignas (64) memseg_padded_i64
{
  int64_t v;
} memseg_padded_i64_t;

typedef struct alignas (64) memseg_padded_u64
{
  uint64_t v;
} memseg_padded_u64_t;

#define MEMSEG_STAT_STRIPES 32U

/* 2-level address side table (64 KiB granularity) */
static memseg_extent_meta_t **g_side_l1[MEMSEG_L1_SIZE];
/* *INDENT-OFF* */
alignas (64) static pthread_mutex_t g_side_l1_mutex = PTHREAD_MUTEX_INITIALIZER;
/* *INDENT-ON* */

/* Process-wide totals of decommitted segments parked in per-thread pools (relaxed, padded). */
static memseg_padded_u64_t g_workmem_decommit_va_bytes;
static memseg_padded_u64_t g_workmem_decommit_seg_cnt;
static uint64_t g_workmem_decommit_max_segs = 0ULL;	/* vm.max_map_count / 4, read once */
static uint64_t g_workmem_decommit_phys_bytes = 0ULL;	/* physical RAM bytes, read once */

/* Monotonic thread ID, heap ID, and fallback generation counters (0 is reserved) */
static uint64_t g_next_tid = 1;
static uint64_t g_next_heap_id = 1;
static uint64_t g_next_qctx_gen = 1;
static thread_local uint64_t tls_memseg_tid = 0;

/* ==========================================================================
 * Small Inline Helpers
 * ========================================================================== */

static inline uint64_t
memseg_self_tid (void)
{
  uint64_t tid = tls_memseg_tid;
  if (__builtin_expect (tid == 0, 0))
    {
      /* High bit separates fallback OS-thread TIDs from heap->heap_tid (1..2^63-1). */
      tid = __atomic_fetch_add (&g_next_tid, 1ULL, __ATOMIC_RELAXED) | (1ULL << 63);
      tls_memseg_tid = tid;
    }
  return tid;
}

/*
 * workmem_tid_from_heap () - the number that names this thread as the owner of shards
 *   heap(in): workmem_current_thread_heap (), NULL while private_heap_id names no thread heap
 *
 * A thread has one number whatever private_heap_id names now (a query context, an arena, 0): workmem_qctx_detach () finds the
 * shards of the thread by it, and one it missed would stay owned, with what other threads free in it, until the query ends.
 */
static inline uint64_t
workmem_tid_from_heap (const workmem_heap_t * heap)
{
#if defined (SERVER_MODE)
  if (__builtin_expect (heap == NULL, 0))
    {
      const THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
      if (thread_p != NULL && thread_p->request_heap_id > MEMSEG_EMERGENCY_SYS_HEAP_ID)
	{
	  heap = (const workmem_heap_t *) thread_p->request_heap_id;
	}
    }
  return (heap != NULL) ? heap->heap_tid : memseg_self_tid ();
#else
  /* one thread */
  (void) heap;
  return 1ULL;
#endif
}

/*
 * workmem_heap_is_long_lived () - whether the heap is one that no end of a request clears (workmem_heap_create_long_lived ())
 *
 * Note: The server has none, and what they need is compiled out of it.
 */
static inline bool
workmem_heap_is_long_lived (const workmem_heap_t * heap)
{
#if defined (SERVER_MODE)
  (void) heap;
  return false;
#else
  return heap->retain_bytes != 0;
#endif
}

static inline size_t
memseg_align_up (size_t n, size_t align)
{
  return (n + align - 1U) & ~(align - 1U);
}

static inline size_t
memseg_next_extent_step (size_t cur)
{
  size_t next = cur + MEMSEG_GRANULE_SIZE;
  return (next > MEMSEG_MAX_EXTENT_BYTES) ? MEMSEG_MAX_EXTENT_BYTES : next;
}

/*
 * memseg_extent_bytes_for () - the size of the extent to take when a chunk of req bytes finds no room
 *   next_bytes(in): the size the next extent of the heap would have
 *
 * A large chunk takes an extent that holds a whole number of its size, or what is left of every extent would be lost to a
 * heap that asks for one size only.
 */
static inline size_t
memseg_extent_bytes_for (size_t req, size_t next_bytes)
{
  size_t n = (next_bytes - sizeof (memseg_chunk_hdr_t)) / req;
  return memseg_align_up (((n > 0U) ? n : 1U) * req + sizeof (memseg_chunk_hdr_t), MEMSEG_GRANULE_SIZE);
}

static inline size_t
memseg_next_seg_step (size_t cur)
{
  size_t next = cur << 1;
  return (next > MEMSEG_MAX_SEG_BYTES) ? MEMSEG_MAX_SEG_BYTES : next;
}

/* ==========================================================================
 * OS mmap / munmap / decommit (64 KiB guaranteed alignment, zero trim munmaps)
 * ========================================================================== */

static void *
memseg_os_mmap_aligned (size_t size, void **raw_base_out, size_t * raw_size_out)
{
  assert ((size & MEMSEG_GRANULE_MASK) == 0 && size >= MEMSEG_GRANULE_SIZE);

#if !defined (WINDOWS)
  size_t req = size + MEMSEG_GRANULE_SIZE;
  void *raw = mmap (NULL, req, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw == MAP_FAILED)
    {
      return NULL;
    }
  uintptr_t raw_addr = (uintptr_t) raw;
  uintptr_t aligned_addr = (raw_addr + MEMSEG_GRANULE_MASK) & ~(uintptr_t) MEMSEG_GRANULE_MASK;
  *raw_base_out = raw;
  *raw_size_out = req;
  return (void *) aligned_addr;
#else
  void *p = _aligned_malloc (size, MEMSEG_GRANULE_SIZE);
  *raw_base_out = p;
  *raw_size_out = size;
  return p;
#endif
}

static void
memseg_os_munmap (void *raw_base, size_t raw_size)
{
  if (raw_base == NULL || raw_size == 0)
    {
      return;
    }
#if !defined (WINDOWS)
  (void) munmap (raw_base, raw_size);
#else
  _aligned_free (raw_base);
#endif
}

static void
memseg_os_decommit (void *base, size_t size)
{
  if (base == NULL || size == 0)
    {
      return;
    }
#if !defined (WINDOWS)
  (void) madvise (base, size, MADV_DONTNEED);
#endif
}

/* ==========================================================================
 * Internal Metadata Bootstrap Allocator (off glibc malloc)
 * ========================================================================== */

#define MEMSEG_BOOT_MAGIC       0x524D4254U
#define MEMSEG_BOOT_NUM_BINS    8U	/* 64, 128, 256, 512, 1024, 2048, 4096, 8192 */
#define MEMSEG_BOOT_LARGE_BIN   0xFFFFFFFFU
#define MEMSEG_BOOT_HDR_BYTES   64U

typedef struct memseg_boot_slot
{
  struct memseg_boot_slot *next;
} memseg_boot_slot_t;

typedef struct alignas (64) memseg_boot_page
{
  uint32_t magic;
  uint32_t bin;
  uint32_t slot_bytes;
  uint32_t used_count;
  void *raw_base;
  size_t raw_size;
  struct memseg_boot_page *prev;
  struct memseg_boot_page *next;
  memseg_boot_slot_t *freelist;
} memseg_boot_page_t;

static_assert (sizeof (memseg_boot_page_t) <= MEMSEG_BOOT_HDR_BYTES, "memseg_boot_page_t fits in 64B");

static pthread_mutex_t g_memseg_boot_lock = PTHREAD_MUTEX_INITIALIZER;
static memseg_boot_page_t *g_memseg_boot_pages[MEMSEG_BOOT_NUM_BINS];

static inline uint32_t
memseg_boot_bin_for (size_t size)
{
  size_t s = 64U;
  for (uint32_t b = 0; b < MEMSEG_BOOT_NUM_BINS; b++, s <<= 1)
    {
      if (size <= s)
	{
	  return b;
	}
    }
  return MEMSEG_BOOT_LARGE_BIN;
}

#if !defined (CS_MODE)
#define MEMSEG_BOOT_QCTX_BIN    4U
static_assert ((64U << MEMSEG_BOOT_QCTX_BIN) == WORKMEM_QCTX_SLOT_BYTES, "the pages of the query contexts");

static inline void memseg_side_table_clear_range (void *base, size_t size);
static bool memseg_side_table_set_range (void *base, size_t size, memseg_extent_meta_t * meta);

/* All pages of query contexts have this one entry in the side table: the address of a chunk tells its context. */
static memseg_extent_meta_t g_qctx_page_meta = {
  MEMSEG_KIND_QCTX_PAGE, -1, 0U, 0U, 0U, 0U, NULL, 0U,
#if !defined (NDEBUG)
  0ULL,
#endif
  NULL, NULL, NULL, NULL, NULL, NULL
};

static inline workmem_query_ctx_t *
workmem_qctx_of_page (const void *ptr)
{
  char *page = (char *) ((uintptr_t) ptr & ~MEMSEG_GRANULE_MASK);
  size_t slot = (size_t) ((const char *) ptr - page - MEMSEG_BOOT_HDR_BYTES) / WORKMEM_QCTX_SLOT_BYTES;
  workmem_query_ctx_t *qctx = (workmem_query_ctx_t *) (page + MEMSEG_BOOT_HDR_BYTES + slot * WORKMEM_QCTX_SLOT_BYTES);
  assert (workmem_qctx_holds_inline (qctx, ptr));
  return qctx;
}
#endif

static void *
memseg_boot_alloc (size_t size)
{
#if defined (WINDOWS)
  return cub_sys_malloc (size, "memseg windows boot");
#else
  if (size == 0)
    {
      size = 64U;
    }
  uint32_t bin = memseg_boot_bin_for (size);
  if (bin == MEMSEG_BOOT_LARGE_BIN)
    {
      size_t map_sz = memseg_align_up (size + MEMSEG_BOOT_HDR_BYTES, MEMSEG_GRANULE_SIZE);
      void *raw_base = NULL;
      size_t raw_size = 0;
      memseg_boot_page_t *pg = (memseg_boot_page_t *) memseg_os_mmap_aligned (map_sz, &raw_base, &raw_size);
      if (pg == NULL)
	{
	  return NULL;
	}
      pg->magic = MEMSEG_BOOT_MAGIC;
      pg->bin = MEMSEG_BOOT_LARGE_BIN;
      pg->slot_bytes = 0;
      pg->used_count = 1;
      pg->raw_base = raw_base;
      pg->raw_size = raw_size;
      pg->prev = NULL;
      pg->next = NULL;
      pg->freelist = NULL;
      return (char *) pg + MEMSEG_BOOT_HDR_BYTES;
    }

  size_t slot_sz = (size_t) 64U << bin;
  pthread_mutex_lock (&g_memseg_boot_lock);
  memseg_boot_page_t *pg = g_memseg_boot_pages[bin];
  while (pg != NULL && pg->freelist == NULL)
    {
      pg = pg->next;
    }
  if (pg == NULL)
    {
      pthread_mutex_unlock (&g_memseg_boot_lock);
      void *raw_base = NULL;
      size_t raw_size = 0;
      pg = (memseg_boot_page_t *) memseg_os_mmap_aligned (MEMSEG_GRANULE_SIZE, &raw_base, &raw_size);
      if (pg == NULL)
	{
	  return NULL;
	}
#if !defined (CS_MODE)
      if (bin == MEMSEG_BOOT_QCTX_BIN)
	{
	  if (!memseg_side_table_set_range (pg, MEMSEG_GRANULE_SIZE, &g_qctx_page_meta))
	    {
	      memseg_os_munmap (raw_base, raw_size);
	      return NULL;
	    }
	}
#endif
      pg->magic = MEMSEG_BOOT_MAGIC;
      pg->bin = bin;
      pg->slot_bytes = (uint32_t) slot_sz;
      pg->used_count = 0;
      pg->raw_base = raw_base;
      pg->raw_size = raw_size;
      pg->freelist = NULL;
      for (size_t off = MEMSEG_BOOT_HDR_BYTES; off + slot_sz <= MEMSEG_GRANULE_SIZE; off += slot_sz)
	{
	  memseg_boot_slot_t *sl = (memseg_boot_slot_t *) ((char *) pg + off);
	  sl->next = pg->freelist;
	  pg->freelist = sl;
	}
      pthread_mutex_lock (&g_memseg_boot_lock);
      pg->prev = NULL;
      pg->next = g_memseg_boot_pages[bin];
      if (g_memseg_boot_pages[bin] != NULL)
	{
	  g_memseg_boot_pages[bin]->prev = pg;
	}
      g_memseg_boot_pages[bin] = pg;
    }
  memseg_boot_slot_t *sl = pg->freelist;
  pg->freelist = sl->next;
  pg->used_count++;
  pthread_mutex_unlock (&g_memseg_boot_lock);
  return sl;
#endif
}

static void *
memseg_boot_calloc (size_t size)
{
  void *p = memseg_boot_alloc (size);
  if (p != NULL)
    {
      memset (p, 0, size);
    }
  return p;
}

static void
memseg_boot_free (void *ptr)
{
  if (ptr == NULL)
    {
      return;
    }
#if defined (WINDOWS)
  cub_sys_free (ptr, "memseg windows boot");
#else
  memseg_boot_page_t *pg = (memseg_boot_page_t *) ((uintptr_t) ptr & ~MEMSEG_GRANULE_MASK);
  assert (pg->magic == MEMSEG_BOOT_MAGIC);
  if (pg->bin == MEMSEG_BOOT_LARGE_BIN)
    {
      memseg_os_munmap (pg->raw_base, pg->raw_size);
      return;
    }
  uint32_t bin = pg->bin;
  bool unmap_pg = false;
  void *raw_base = NULL;
  size_t raw_size = 0;

  pthread_mutex_lock (&g_memseg_boot_lock);
  memseg_boot_slot_t *sl = (memseg_boot_slot_t *) ptr;
  sl->next = pg->freelist;
  pg->freelist = sl;
  assert (pg->used_count > 0);
  pg->used_count--;
  if (pg->used_count == 0 && (pg != g_memseg_boot_pages[bin] || pg->next != NULL))
    {
      if (pg->prev != NULL)
	{
	  pg->prev->next = pg->next;
	}
      else
	{
	  g_memseg_boot_pages[bin] = pg->next;
	}
      if (pg->next != NULL)
	{
	  pg->next->prev = pg->prev;
	}
      unmap_pg = true;
      raw_base = pg->raw_base;
      raw_size = pg->raw_size;
    }
  pthread_mutex_unlock (&g_memseg_boot_lock);

  if (unmap_pg)
    {
#if !defined (CS_MODE)
      if (bin == MEMSEG_BOOT_QCTX_BIN)
	{
	  memseg_side_table_clear_range (pg, MEMSEG_GRANULE_SIZE);
	}
#endif
      memseg_os_munmap (raw_base, raw_size);
    }
#endif
}

static bool g_memseg_use_sys_malloc = false;	/* cached in workmem_set_limit_bytes () for pre-boot safety */
#if !defined (CS_MODE)
static workmem_query_account_t *workmem_session_get_account_internal (const workmem_session_heap_t * sheap);
#endif

/* ==========================================================================
 * 2-Level Address Side Table (64 KiB granularity)
 * ========================================================================== */

static inline memseg_extent_meta_t *
memseg_side_table_lookup (const void *ptr)
{
  uintptr_t a = (uintptr_t) ptr;
  size_t l1_idx = (size_t) ((a >> 32) & 0xFFFFU);
  memseg_extent_meta_t **l2 = __atomic_load_n (&g_side_l1[l1_idx], __ATOMIC_ACQUIRE);
  if (__builtin_expect (l2 == NULL, 0))
    {
      return NULL;
    }
  size_t l2_idx = (size_t) ((a >> MEMSEG_GRANULE_SHIFT) & 0xFFFFU);
  return __atomic_load_n (&l2[l2_idx], __ATOMIC_ACQUIRE);
}

static void
memseg_side_table_clear_range (void *base, size_t size)
{
  uintptr_t start = (uintptr_t) base;
  uintptr_t end = start + size;
  for (uintptr_t a = start; a < end; a += MEMSEG_GRANULE_SIZE)
    {
      size_t l1_idx = (size_t) ((a >> 32) & 0xFFFFU);
      memseg_extent_meta_t **l2 = __atomic_load_n (&g_side_l1[l1_idx], __ATOMIC_ACQUIRE);
      if (l2 != NULL)
	{
	  size_t l2_idx = (size_t) ((a >> MEMSEG_GRANULE_SHIFT) & 0xFFFFU);
	  __atomic_store_n (&l2[l2_idx], (memseg_extent_meta_t *) NULL, __ATOMIC_RELEASE);
	}
    }
}

static bool
memseg_side_table_set_range (void *base, size_t size, memseg_extent_meta_t * meta)
{
  uintptr_t start = (uintptr_t) base;
  uintptr_t end = start + size;
  assert ((start & MEMSEG_GRANULE_MASK) == 0 && (size & MEMSEG_GRANULE_MASK) == 0);

  for (uintptr_t a = start; a < end; a += MEMSEG_GRANULE_SIZE)
    {
      size_t l1_idx = (size_t) ((a >> 32) & 0xFFFFU);
      memseg_extent_meta_t **l2 = __atomic_load_n (&g_side_l1[l1_idx], __ATOMIC_ACQUIRE);
      if (__builtin_expect (l2 == NULL, 0))
	{
	  pthread_mutex_lock (&g_side_l1_mutex);
	  l2 = g_side_l1[l1_idx];
	  if (l2 == NULL)
	    {
	      size_t l2_bytes = MEMSEG_L2_SIZE * sizeof (memseg_extent_meta_t *);
#if !defined (WINDOWS)
	      void *mem = mmap (NULL, l2_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	      if (mem == MAP_FAILED)
		{
		  pthread_mutex_unlock (&g_side_l1_mutex);
		  memseg_side_table_clear_range (base, (size_t) (a - start));
		  return false;
		}
	      l2 = (memseg_extent_meta_t **) mem;
#else
	      l2 = (memseg_extent_meta_t **) cub_sys_calloc (MEMSEG_L2_SIZE, sizeof (memseg_extent_meta_t *),
							     "memseg windows side table");
	      if (l2 == NULL)
		{
		  pthread_mutex_unlock (&g_side_l1_mutex);
		  memseg_side_table_clear_range (base, (size_t) (a - start));
		  return false;
		}
#endif
	      __atomic_store_n (&g_side_l1[l1_idx], l2, __ATOMIC_RELEASE);
	    }
	  pthread_mutex_unlock (&g_side_l1_mutex);
	}
      size_t l2_idx = (size_t) ((a >> MEMSEG_GRANULE_SHIFT) & 0xFFFFU);
      __atomic_store_n (&l2[l2_idx], meta, __ATOMIC_RELEASE);
    }
  return true;
}

enum
{
  SHMEM_LIMIT_UNLIMITED = 0,
  SHMEM_LIMIT_THROWING = 1,
  SHMEM_LIMIT_LIMITED = 2,
  SHMEM_LIMIT_NEVER_REFUSED = 3,
  SHMEM_LIMIT_KEEP_ROOM = 4	/* as LIMITED, but leaves the room for new work */
};

#define SHMEM_LARGE_REFUSE_THRESHOLD ((size_t) (1U * 1024U * 1024U))
#define SHMEM_NEW_WORK_ROOM_MAX_BYTES ((size_t) (16U * 1024U * 1024U))
/* a realloc to less than half of a block moves it when at least this much comes back */
#define SHMEM_SHRINK_MIN_BYTES ((size_t) 256U)

#if !defined (CS_MODE)
/* ==========================================================================
 * Global State of the Limit and the Accounts
 * ========================================================================== */

typedef struct alignas (64) memseg_stat_stripe
{
  int64_t untunable;
  int64_t freeable;
  int64_t qctx;			/* part of untunable: extents of query contexts */
  int64_t session_live;		/* part of untunable: live bytes of session heaps */
  int64_t workbuf;		/* extents and mappings of work buffers */
  int64_t external;		/* part of untunable: counted by others; below 0: taken out */
} memseg_stat_stripe_t;

static_assert (sizeof (memseg_stat_stripe_t) == 64, "memseg_stat_stripe_t must fit in one cache line");

static memseg_stat_stripe_t g_memseg_stats[MEMSEG_STAT_STRIPES];
static memseg_padded_i64_t g_workmem_tunable = { 0 };
static memseg_padded_u64_t g_memseg_reclaim_epoch = { 0 };
static memseg_padded_u64_t g_workmem_pressure = { 0 };
static memseg_padded_u64_t g_workmem_marked_accounts = { 0 };
static memseg_padded_u64_t g_workmem_idle_free_pct = { 0 };

/* Written by the scan: how many accounts it watches for fast growth, and how far the server was below its limit then. */
static uint64_t g_workmem_watched = 0;
static int64_t g_workmem_watch_room = 0;
static memseg_padded_u64_t g_workmem_limit_bytes = { 0 };

/* Exported on its own 64B cache line for workmem_heap_is_aborted_fast. */
/* *INDENT-OFF* */
alignas (64) uint64_t g_workmem_pending_aborts = 0;
/* *INDENT-ON* */

struct alignas (64) workmem_accounts_line
{
  pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  workmem_query_account_t *head = NULL;
};

static workmem_accounts_line g_workmem_accounts[MEMSEG_STAT_STRIPES];

static workmem_pressure_cb_t g_workmem_pressure_cb = NULL;
static workmem_untunable_cb_t g_workmem_untunable_cb = NULL;
static workmem_tran_eligible_cb_t g_workmem_eligible_cb = NULL;
static bool g_workmem_session_kill_enabled = false;
/* Serializes Stage 2 scans so foreground allocators do not queue behind all 32 bucket mutexes. */
static memseg_padded_u64_t g_workmem_scan_busy = { 0 };

#define WORKMEM_KILL_SLOT_EMPTY     0U
#define WORKMEM_KILL_SLOT_WRITING   1U
#define WORKMEM_KILL_SLOT_READY     2U

/* Lock-free, allocation-free queue so Stage 2 never runs session teardown inside alloc/free hooks. */
struct alignas (64) workmem_kill_queue_line
{
  uint64_t count = 0ULL;
  struct
  {
    uint32_t state = WORKMEM_KILL_SLOT_EMPTY;
    workmem_pending_kill_t item = { 0, 0U };
  } slots[WORKMEM_KILL_QUEUE_CAP];
};

static workmem_kill_queue_line g_workmem_kill_queue;

static inline uint64_t
memseg_get_reclaim_epoch (void)
{
  return __atomic_load_n (&g_memseg_reclaim_epoch.v, __ATOMIC_RELAXED);
}

static inline bool
workmem_under_pressure_fast (void)
{
  return __atomic_load_n (&g_workmem_pressure.v, __ATOMIC_RELAXED) != 0;
}

static inline uint32_t
workmem_idle_free_pct_fast (void)
{
  return (uint32_t) __atomic_load_n (&g_workmem_idle_free_pct.v, __ATOMIC_RELAXED);
}

/* the limit, 0 when there is none */
static inline size_t
workmem_limit_fast (void)
{
  return (size_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_RELAXED);
}

static inline void
workmem_check_pressure_fast_account (workmem_query_account_t * caller_acc)
{
  size_t limit = (size_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_RELAXED);
  if (__builtin_expect (limit == 0, 1))
    {
      return;
    }
  workmem_check_growth (caller_acc, 0, 0);
}

static inline void
workmem_check_growth_fast (workmem_query_account_t * caller_acc, size_t grown_bytes)
{
  if (__builtin_expect (__atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_RELAXED) != 0, 0))
    {
      workmem_check_growth (caller_acc, grown_bytes, grown_bytes);
    }
}

static inline void
workmem_check_pressure_fast (void)
{
  workmem_check_pressure_fast_account (NULL);
}

static inline workmem_heap_t *
workmem_current_thread_heap (void)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  UINTPTR hid = (thread_p != NULL) ? (UINTPTR) thread_p->private_heap_id : 0;
#else
  UINTPTR hid = db_on_server ? private_heap_id : 0;
#endif
  if (hid <= MEMSEG_SYS_MALLOC_ID || (hid & MEMSEG_TAG_MASK) != 0)
    {
      return NULL;
    }
  return (workmem_heap_t *) hid;
}

#if defined (SERVER_MODE)
uint64_t
workmem_self_tid (void)
{
  return memseg_self_tid ();
}
#endif

/* ==========================================================================
 * Query Account Lifecycle & Two-Stage Hard-Limit Enforcement
 * ========================================================================== */

#define WORKMEM_ACC_REF_ONE         ((uint64_t) 1ULL)
#define WORKMEM_ACC_BOUND_ONE       ((uint64_t) 1ULL << 32)
#define WORKMEM_ACC_REF_MASK        ((uint64_t) 0xFFFFFFFFULL)

static_assert (sizeof (workmem_query_account_t) <= 64, "workmem_query_account_t must fit in one cache line");

#define WORKMEM_TRAN_MASK     0x000FFFFFU
#define WORKMEM_TRAN_GEN_INC  0x00100000U

static inline uint32_t
workmem_encode_tran (int tran_index, uint32_t gen_bits)
{
  uint32_t low = (tran_index >= 0 && tran_index < (int) WORKMEM_TRAN_MASK) ? (uint32_t) (tran_index + 1) : 0U;
  return (gen_bits & ~WORKMEM_TRAN_MASK) | low;
}

static inline int
workmem_decode_tran (uint32_t tag)
{
  uint32_t low = tag & WORKMEM_TRAN_MASK;
  return (low == 0U) ? -1 : (int) (low - 1U);
}

static void
workmem_account_init_ex (workmem_query_account_t * acc, int tran_index, uint32_t session_id, uint32_t flags,
			 size_t stripe)
{
  memset (acc, 0, sizeof (workmem_query_account_t));
  acc->tran_tag = workmem_encode_tran (tran_index, 0U);
  acc->session_id = session_id;
  __atomic_store_n (&acc->flags, flags, __ATOMIC_RELAXED);
  /* Encode active registration as (stripe + 1) so 0 means unregistered and destroy unlocks the exact bucket. */
  acc->active = (uint16_t) (stripe + 1U);
  acc->ref_and_bound = WORKMEM_ACC_REF_ONE;

  workmem_accounts_line *bucket = &g_workmem_accounts[stripe];
  pthread_mutex_lock (&bucket->lock);
  acc->prev = NULL;
  acc->next = bucket->head;
  if (bucket->head != NULL)
    {
      bucket->head->prev = acc;
    }
  bucket->head = acc;
  pthread_mutex_unlock (&bucket->lock);
}

workmem_query_account_t *
workmem_session_account_create (int tran_index, uint32_t session_id)
{
  workmem_query_account_t *acc = (workmem_query_account_t *) memseg_boot_alloc (sizeof (workmem_query_account_t));
  if (acc == NULL)
    {
      return NULL;
    }
  workmem_account_init_ex (acc, tran_index, session_id, WORKMEM_ACC_FLAG_SESSION,
			   (size_t) (session_id % MEMSEG_STAT_STRIPES));
  return acc;
}

uint32_t
workmem_session_account_get_tran_tag (const workmem_query_account_t * acc)
{
  return (acc != NULL) ? __atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE) : 0U;
}

void
workmem_session_account_set_tran (workmem_query_account_t * acc, int tran_index)
{
  if (acc == NULL)
    {
      return;
    }
  uint32_t cur = __atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE);
  for (;;)
    {
      /* Always bump generation so re-attaching with the same tran_index defeats ABA. */
      uint32_t next = workmem_encode_tran (tran_index, cur + WORKMEM_TRAN_GEN_INC);
      if (__atomic_compare_exchange_n (&acc->tran_tag, &cur, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
	{
	  break;
	}
    }
}

void
workmem_session_account_clear_tran_if (workmem_query_account_t * acc, uint32_t expected_tag)
{
  if (acc != NULL)
    {
      uint32_t next = workmem_encode_tran (-1, expected_tag + WORKMEM_TRAN_GEN_INC);
      (void) __atomic_compare_exchange_n (&acc->tran_tag, &expected_tag, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
}

/* Take back a queued kill: the session is ranked as a connected one from the next scan, with a new grace period. */
void
workmem_session_account_cancel_kill (workmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      workmem_accounts_line *bucket = &g_workmem_accounts[acc->active - 1U];
      pthread_mutex_lock (&bucket->lock);
      __atomic_fetch_and (&acc->flags, ~WORKMEM_ACC_FLAG_KILLED, __ATOMIC_RELEASE);
      acc->abort_since_sec = 0U;
      pthread_mutex_unlock (&bucket->lock);
    }
}

static inline void
workmem_account_bind_ref (workmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint64_t prev =
	__atomic_fetch_add (&acc->ref_and_bound, WORKMEM_ACC_BOUND_ONE | WORKMEM_ACC_REF_ONE, __ATOMIC_RELEASE);
      assert ((prev & WORKMEM_ACC_REF_MASK) > 0ULL);
      assert ((prev >> 32) < 0xFFFFFFFFULL);
      (void) prev;
    }
}

static inline void
workmem_account_unbind_unref (workmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint64_t prev =
	__atomic_fetch_sub (&acc->ref_and_bound, WORKMEM_ACC_BOUND_ONE | WORKMEM_ACC_REF_ONE, __ATOMIC_ACQ_REL);
      assert ((prev & WORKMEM_ACC_REF_MASK) > 0ULL);
      assert ((prev >> 32) > 0ULL);
      if ((prev & WORKMEM_ACC_REF_MASK) == 1ULL)
	{
	  assert ((prev >> 32) == 1ULL);
	  assert (__atomic_load_n (&acc->active, __ATOMIC_ACQUIRE) == 0U);
	  assert (acc->prev == NULL && acc->next == NULL);
	  /* Parked spare_acc stays registered in g_workmem_accounts; already-unlinked accounts are freed here. */
	  memseg_boot_free (acc);
	}
    }
}

void
workmem_account_ref (workmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint64_t prev = __atomic_fetch_add (&acc->ref_and_bound, WORKMEM_ACC_REF_ONE, __ATOMIC_RELAXED);
      assert ((prev & WORKMEM_ACC_REF_MASK) > 0ULL);
      (void) prev;
    }
}

void
workmem_account_unref (workmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint64_t prev = __atomic_fetch_sub (&acc->ref_and_bound, WORKMEM_ACC_REF_ONE, __ATOMIC_ACQ_REL);
      assert ((prev & WORKMEM_ACC_REF_MASK) > 0ULL);
      if ((prev & WORKMEM_ACC_REF_MASK) == 1ULL)
	{
	  assert ((prev >> 32) == 0ULL);
	  assert (__atomic_load_n (&acc->active, __ATOMIC_ACQUIRE) == 0U);
	  assert (acc->prev == NULL && acc->next == NULL);
	  /* Parked spare_acc stays registered in g_workmem_accounts; already-unlinked accounts are freed here. */
	  memseg_boot_free (acc);
	}
    }
}

static inline void
workmem_account_clear_abort_req (workmem_query_account_t * acc)
{
  uint32_t prev = __atomic_exchange_n (&acc->abort_req, WORKMEM_ABORT_NONE, __ATOMIC_ACQ_REL);
  if (prev == WORKMEM_ABORT_INTERRUPT)
    {
      __atomic_fetch_sub (&g_workmem_pending_aborts, 1ULL, __ATOMIC_RELEASE);
    }
}

static void
workmem_account_unlink_locked (workmem_query_account_t * acc, workmem_accounts_line * bucket)
{
  workmem_account_clear_abort_req (acc);
  if (acc->prev != NULL)
    {
      acc->prev->next = acc->next;
    }
  else
    {
      bucket->head = acc->next;
    }
  if (acc->next != NULL)
    {
      acc->next->prev = acc->prev;
    }
  acc->prev = NULL;
  acc->next = NULL;
}

static void
workmem_account_unlink_and_free_parked (workmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return;
    }
  assert (__atomic_load_n (&acc->ref_and_bound, __ATOMIC_ACQUIRE) == 0ULL);
  uint32_t prev_active = __atomic_exchange_n (&acc->active, 0U, __ATOMIC_ACQ_REL);
  assert (prev_active >= 1U && prev_active <= MEMSEG_STAT_STRIPES);
  workmem_accounts_line *bucket = &g_workmem_accounts[prev_active - 1U];
  pthread_mutex_lock (&bucket->lock);
  workmem_account_unlink_locked (acc, bucket);
  pthread_mutex_unlock (&bucket->lock);
  memseg_boot_free (acc);
}

static void
workmem_account_destroy (workmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return;
    }
  uint32_t prev_active = __atomic_exchange_n (&acc->active, 0U, __ATOMIC_ACQ_REL);
  if (prev_active == 0U)
    {
      return;
    }
  assert (prev_active <= MEMSEG_STAT_STRIPES);
  workmem_accounts_line *bucket = &g_workmem_accounts[prev_active - 1U];
  pthread_mutex_lock (&bucket->lock);
  workmem_account_unlink_locked (acc, bucket);
  pthread_mutex_unlock (&bucket->lock);
  workmem_account_unref (acc);
}

void
workmem_session_account_destroy (workmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return;
    }
  workmem_account_clear_abort_req (acc);
  workmem_account_destroy (acc);
}

/*
 * Fast-path return of an account to cur_heap->spare_acc without unlinking from g_workmem_accounts.
 * The parked account has refcount == 0 and 0 bytes so Stage 2 never picks it as a victim.
 * Dekker/SEQ_CST ordering against Stage 2's g_workmem_pressure=1 ensures Stage 2 cannot set
 * abort_req=1 after we park it (if pressure is seen after CAS 1->0, fall back to locked unlink).
 */
static void
workmem_account_release_or_park (workmem_query_account_t * acc, workmem_heap_t * cur_heap)
{
  if (acc == NULL)
    {
      return;
    }
  if (__builtin_expect (cur_heap != NULL && cur_heap->spare_acc == NULL
#if !defined (NDEBUG)
			&& !prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC)
#endif
			&& !workmem_under_pressure_fast ()
			&& __atomic_load_n (&acc->untunable_bytes, __ATOMIC_ACQUIRE) == 0
			&& __atomic_load_n (&acc->tunable_bytes, __ATOMIC_ACQUIRE) == 0, 1))
    {
      uint64_t expected_rb = WORKMEM_ACC_REF_ONE;
      if (__builtin_expect (__atomic_compare_exchange_n (&acc->ref_and_bound, &expected_rb, 0ULL, 0,
							 __ATOMIC_SEQ_CST, __ATOMIC_RELAXED), 1))
	{
	  if (__builtin_expect (__atomic_load_n (&g_workmem_pressure.v, __ATOMIC_SEQ_CST) != 0, 0))
	    {
	      /* Stage 2 may be racing to inspect this account; restore refcount=1 and unlink under lock. */
	      __atomic_store_n (&acc->ref_and_bound, WORKMEM_ACC_REF_ONE, __ATOMIC_RELEASE);
	      workmem_account_destroy (acc);
	      return;
	    }
	  if (__builtin_expect (__atomic_load_n (&acc->abort_req, __ATOMIC_ACQUIRE) != WORKMEM_ABORT_NONE, 0))
	    {
	      workmem_account_clear_abort_req (acc);
	    }
	  acc->session_id = 0U;
	  __atomic_store_n (&acc->abort_since_sec, 0U, __ATOMIC_RELAXED);
	  __atomic_store_n (&acc->flags, 0U, __ATOMIC_RELAXED);
	  __atomic_store_n (&acc->no_memory, 0U, __ATOMIC_RELAXED);
	  cur_heap->spare_acc = acc;
	  return;
	}
    }
  workmem_account_destroy (acc);
}

static inline void
workmem_account_add_untunable (workmem_query_account_t * acc, int64_t delta)
{
  if (acc != NULL && delta != 0)
    {
      __atomic_fetch_add (&acc->untunable_bytes, delta, __ATOMIC_RELAXED);
    }
}

void
workmem_account_add_tunable (workmem_query_account_t * acc, int64_t delta)
{
  if (acc != NULL && delta != 0)
    {
      __atomic_fetch_add (&acc->tunable_bytes, delta, __ATOMIC_RELAXED);
    }
}

size_t
workmem_account_get_used_bytes (const workmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return 0U;
    }
  int64_t u = __atomic_load_n (&acc->untunable_bytes, __ATOMIC_RELAXED);
  int64_t t = __atomic_load_n (&acc->tunable_bytes, __ATOMIC_RELAXED);
  size_t total = (u > 0) ? (size_t) u : 0U;
  if (t > 0)
    {
      total += (size_t) t;
    }
  return total;
}

static void
workmem_account_set_kib (workmem_query_account_t * acc, int64_t kib)
{
  uint32_t encoded = ((uint32_t) MIN (kib, (int64_t) WORKMEM_ACC_ABORT_KIB_MAX)) << WORKMEM_ACC_ABORT_KIB_SHIFT;
  uint32_t cur = __atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE);
  while (!__atomic_compare_exchange_n (&acc->flags, &cur, (cur & WORKMEM_ACC_FLAG_MASK) | encoded, 0, __ATOMIC_RELEASE,
				       __ATOMIC_RELAXED))
    {
      ;
    }
}

static inline int64_t
workmem_account_get_kib (const workmem_query_account_t * acc)
{
  return (int64_t) (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) >> WORKMEM_ACC_ABORT_KIB_SHIFT);
}

static void
workmem_account_set_abort_bytes (workmem_query_account_t * acc, int64_t combined_bytes)
{
  workmem_account_set_kib (acc, MAX ((combined_bytes + 1023) / 1024, 1));
}

bool
workmem_account_is_aborted (const workmem_query_account_t * acc)
{
  return (acc != NULL) && (__atomic_load_n (&acc->abort_req, __ATOMIC_ACQUIRE) == WORKMEM_ABORT_INTERRUPT)
    && (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & WORKMEM_ACC_FLAG_NO_ABORT) == 0U;
}

static bool
workmem_account_was_aborted (const workmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return false;
    }
  return (__atomic_load_n (&acc->abort_req, __ATOMIC_ACQUIRE) == WORKMEM_ABORT_INTERRUPT)
    || ((__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & WORKMEM_ACC_FLAG_ABORTED_SEEN) != 0U);
}

/*
 * workmem_account_ends_statement () - whether the error of the calling thread comes from the end of its statement for the limit
 */
bool
workmem_account_ends_statement (const workmem_query_account_t * acc)
{
  return workmem_account_must_fail (acc) || (er_errid () == ER_INTERRUPTED && workmem_account_was_aborted (acc));
}

/*
 * workmem_account_must_fail () - whether a thread of the statement was refused memory or told to stop for the limit
 *
 * Many callers go on after a copy that failed, and its value is NULL then. The abort itself is taken back as soon as the
 * use is below the limit again, which the refused block may do by going back; this mark stays, so such a statement ends
 * with an error and never with that NULL in its result.
 */
bool
workmem_account_must_fail (const workmem_query_account_t * acc)
{
  return acc != NULL && (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & WORKMEM_ACC_FLAG_MUST_FAIL) != 0U;
}

bool
workmem_heap_must_fail (UINTPTR heap_id)
{
  const workmem_query_account_t *acc = workmem_heap_get_account (heap_id);
  return workmem_account_must_fail (acc) || (acc != NULL && __atomic_load_n (&acc->no_memory, __ATOMIC_ACQUIRE) != 0U);
}

/*
 * workmem_set_no_memory () - the statement of this heap ends with an error: the system had no memory for a value whose user
 *   cannot return one, as a comparison. Outside a statement there is no account and only the error of the thread stays
 */
void
workmem_set_no_memory (UINTPTR heap_id)
{
  workmem_query_account_t *acc = workmem_heap_get_account (heap_id);
  if (acc != NULL)
    {
      __atomic_store_n (&acc->no_memory, 1U, __ATOMIC_RELEASE);
    }
}

/* From here on the statement gets its memory: an error would leave what it has committed behind. Its session may still be
 * ended. */
void
workmem_heap_set_no_abort (UINTPTR heap_id)
{
  workmem_query_account_t *acc = workmem_heap_get_account (heap_id);
  if (acc != NULL)
    {
      __atomic_fetch_or (&acc->flags, WORKMEM_ACC_FLAG_NO_ABORT, __ATOMIC_RELEASE);
    }
}

/*
 * workmem_set_limit_error () - the error of a statement that was ended, or of memory refused, for work_memory_limit
 *   bytes(in): what the statement held, or what was asked for
 */
void
workmem_set_limit_error (const char *file, int line, size_t bytes)
{
  static thread_local bool tl_in_workmem_limit_error = false;
  if (tl_in_workmem_limit_error)
    {
      return;
    }
  tl_in_workmem_limit_error = true;
  char reason[128];
  snprintf (reason, sizeof (reason), " The server exceeded work_memory_limit (%zu bytes).", workmem_get_limit_bytes ());
  er_set_with_reason (ER_ERROR_SEVERITY, file, line, ER_OUT_OF_VIRTUAL_MEMORY, reason, 1, bytes);
  tl_in_workmem_limit_error = false;
}

size_t
workmem_account_get_abort_bytes (const workmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint32_t kib = __atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) >> WORKMEM_ACC_ABORT_KIB_SHIFT;
      if (kib > 0U)
	{
	  return ((size_t) kib) * 1024U;
	}
      size_t used = workmem_account_get_used_bytes (acc);
      if (used > 0U)
	{
	  return used;
	}
    }
  size_t limit = (size_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  return (limit > 0U) ? limit : (size_t) 1U;
}

static inline int64_t workmem_sum_untunable (void);
static inline void memseg_sum_stats (int64_t * out_untunable, int64_t * out_freeable);
static MEMSEG_NOINLINE_COLD void workmem_recheck_cancel_aborts_if_below_limit (bool is_scan);
static bool workmem_account_must_end (workmem_query_account_t * acc);

static MEMSEG_NOINLINE_COLD void
workmem_notify_untunable_drift (void)
{
  workmem_untunable_cb_t cb = __atomic_load_n (&g_workmem_untunable_cb, __ATOMIC_ACQUIRE);
  if (cb != NULL)
    {
      cb ();
    }
}

void
workmem_set_untunable_cb (workmem_untunable_cb_t on_untunable_cb)
{
  __atomic_store_n (&g_workmem_untunable_cb, on_untunable_cb, __ATOMIC_RELEASE);
}

void
workmem_set_session_callbacks (workmem_tran_eligible_cb_t eligible_cb, bool enable_session_kill)
{
  __atomic_store_n (&g_workmem_eligible_cb, eligible_cb, __ATOMIC_RELEASE);
  __atomic_store_n (&g_workmem_session_kill_enabled, enable_session_kill, __ATOMIC_RELEASE);
}

static bool
workmem_enqueue_pending_kill (const workmem_pending_kill_t * item)
{
  for (size_t i = 0; i < WORKMEM_KILL_QUEUE_CAP; i++)
    {
      uint32_t expected = WORKMEM_KILL_SLOT_EMPTY;
      if (__atomic_compare_exchange_n (&g_workmem_kill_queue.slots[i].state, &expected, WORKMEM_KILL_SLOT_WRITING, 0,
				       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  g_workmem_kill_queue.slots[i].item = *item;
	  /* Publish count before READY so consumers never decrement count below the queued slot count. */
	  __atomic_fetch_add (&g_workmem_kill_queue.count, 1ULL, __ATOMIC_RELEASE);
	  __atomic_store_n (&g_workmem_kill_queue.slots[i].state, WORKMEM_KILL_SLOT_READY, __ATOMIC_RELEASE);
	  return true;
	}
    }
  return false;
}

bool
workmem_is_limit_enabled (void)
{
  return __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE) > 0ULL;
}

static size_t
workmem_drain_pending_kills_raw (workmem_pending_kill_t * out_items, size_t max_items)
{
  if (out_items == NULL || max_items == 0U)
    {
      return 0U;
    }
  if (__builtin_expect (__atomic_load_n (&g_workmem_kill_queue.count, __ATOMIC_ACQUIRE) == 0ULL, 1))
    {
      return 0U;
    }
  size_t drained = 0U;
  for (size_t i = 0; i < WORKMEM_KILL_QUEUE_CAP && drained < max_items; i++)
    {
      uint32_t expected = WORKMEM_KILL_SLOT_READY;
      if (__atomic_compare_exchange_n (&g_workmem_kill_queue.slots[i].state, &expected, WORKMEM_KILL_SLOT_WRITING, 0,
				       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  out_items[drained++] = g_workmem_kill_queue.slots[i].item;
	  __atomic_store_n (&g_workmem_kill_queue.slots[i].state, WORKMEM_KILL_SLOT_EMPTY, __ATOMIC_RELEASE);
	}
    }
  if (drained > 0U)
    {
      __atomic_fetch_sub (&g_workmem_kill_queue.count, (uint64_t) drained, __ATOMIC_RELEASE);
    }
  return drained;
}

static void
workmem_discard_pending_kills (void)
{
  workmem_pending_kill_t tmp[WORKMEM_KILL_QUEUE_CAP];
  while (workmem_drain_pending_kills_raw (tmp, WORKMEM_KILL_QUEUE_CAP) > 0U)
    {
    }
}

size_t
workmem_drain_pending_kills (workmem_pending_kill_t * out_items, size_t max_items)
{
  if (out_items == NULL || max_items == 0U)
    {
      return 0U;
    }
  if (__atomic_load_n (&g_workmem_kill_queue.count, __ATOMIC_ACQUIRE) == 0ULL)
    {
      return 0U;
    }
  int64_t limit = (int64_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  if (limit == 0 || MAX (workmem_sum_untunable (), 0) + MAX (t, 0) <= limit)
    {
      /* the memory came back after the scan had chosen them */
      workmem_recheck_cancel_aborts_if_below_limit (true);
      return 0U;
    }
  return workmem_drain_pending_kills_raw (out_items, max_items);
}

static uint32_t
memseg_monotonic_sec (void)
{
  struct timespec ts;
  if (clock_gettime (CLOCK_MONOTONIC, &ts) != 0)
    {
      return 1U;
    }
  uint32_t sec = (uint32_t) ts.tv_sec;
  return (sec != 0U) ? sec : 1U;
}

bool
workmem_heap_is_aborted_slow (UINTPTR heap_id, bool is_told)
{
  if (__atomic_load_n (&g_workmem_pending_aborts, __ATOMIC_ACQUIRE) == 0)
    {
      return false;
    }
  const uint32_t seen = WORKMEM_ACC_FLAG_ABORTED_SEEN | (is_told ? WORKMEM_ACC_FLAG_MUST_FAIL : 0U);
  workmem_query_account_t *acc = workmem_heap_get_account (heap_id);
  if (!workmem_account_is_aborted (acc))
    {
      return false;
    }
  if (!workmem_account_must_end (acc))
    {
      return false;
    }
  __atomic_fetch_or (&acc->flags, seen, __ATOMIC_RELEASE);
#if defined (SERVER_MODE)
  if (is_told)
    {
      THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
      if (thread_p != NULL)
	{
	  session_set_workmem_limit_hit (thread_p);
	}
    }
#endif
  return true;
}

static inline size_t
workmem_heap_stripe (const workmem_heap_t * heap)
{
  if (heap != NULL)
    {
      return (size_t) heap->stripe;
    }
  /* Callers without a thread-local runtime heap (e.g. heap_id == 0 or detached teardown) use stripe 0. */
  return 0U;
}

static inline int64_t
workmem_sum_untunable (void)
{
  int64_t sum = 0;
  for (size_t i = 0; i < MEMSEG_STAT_STRIPES; i++)
    {
      sum += __atomic_load_n (&g_memseg_stats[i].untunable, __ATOMIC_RELAXED);
    }
  return sum;
}

static inline void
memseg_sum_stats (int64_t * out_untunable, int64_t * out_freeable)
{
  int64_t u = 0;
  int64_t f = 0;
  for (size_t i = 0; i < MEMSEG_STAT_STRIPES; i++)
    {
      u += __atomic_load_n (&g_memseg_stats[i].untunable, __ATOMIC_RELAXED);
      f += __atomic_load_n (&g_memseg_stats[i].freeable, __ATOMIC_RELAXED);
    }
  *out_untunable = u;
  *out_freeable = f;
}

static inline void
workmem_add_untunable_ex (workmem_query_account_t * account, int64_t delta, size_t stripe, bool notify)
{
  if (delta != 0)
    {
      int64_t prev = __atomic_fetch_add (&g_memseg_stats[stripe].untunable, delta, __ATOMIC_RELAXED);
      if (account != NULL)
	{
	  __atomic_fetch_add (&account->untunable_bytes, delta, __ATOMIC_RELAXED);
	}
      if (notify && (((uint64_t) prev >> 17) != ((uint64_t) (prev + delta) >> 17)))
	{
	  workmem_notify_untunable_drift ();
	}
    }
}

static inline void
workmem_add_untunable (workmem_query_account_t * account, int64_t delta, size_t stripe)
{
  workmem_add_untunable_ex (account, delta, stripe, true);
}

static inline void
workmem_add_qctx (int64_t delta, size_t stripe)
{
  __atomic_fetch_add (&g_memseg_stats[stripe].qctx, delta, __ATOMIC_RELAXED);
}

static inline void
workmem_add_workbuf (int64_t delta, size_t stripe)
{
  __atomic_fetch_add (&g_memseg_stats[stripe].workbuf, delta, __ATOMIC_RELAXED);
}

static void
workmem_add_session_live (int64_t delta, size_t stripe)
{
  if (delta != 0)
    {
      __atomic_fetch_add (&g_memseg_stats[stripe].session_live, delta, __ATOMIC_RELAXED);
    }
}

/*
 * memseg_get_held_bytes () - the memory the allocator holds, by its use, for the memory monitor
 *
 * Note: Counted where extents are taken and given back, so an allocation costs nothing for it. Address space that is
 *       only reserved is not part of it.
 */
void
memseg_get_held_bytes (MEMSEG_HELD_BYTES * held)
{
  int64_t untunable = 0, freeable = 0, qctx = 0, session_live = 0, workbuf = 0, external = 0;

  for (size_t i = 0; i < MEMSEG_STAT_STRIPES; i++)
    {
      untunable += __atomic_load_n (&g_memseg_stats[i].untunable, __ATOMIC_RELAXED);
      freeable += __atomic_load_n (&g_memseg_stats[i].freeable, __ATOMIC_RELAXED);
      qctx += __atomic_load_n (&g_memseg_stats[i].qctx, __ATOMIC_RELAXED);
      session_live += __atomic_load_n (&g_memseg_stats[i].session_live, __ATOMIC_RELAXED);
      workbuf += __atomic_load_n (&g_memseg_stats[i].workbuf, __ATOMIC_RELAXED);
      external += __atomic_load_n (&g_memseg_stats[i].external, __ATOMIC_RELAXED);
    }
  /* the sums are read while others change them: a difference can pass below zero for a moment */
  int64_t thread_heap = untunable - qctx - session_live - external;
  held->thread_heap = (thread_heap > 0) ? (uint64_t) thread_heap : 0;
  held->query_context = (qctx > 0) ? (uint64_t) qctx : 0;
  held->session_heap = (session_live > 0) ? (uint64_t) session_live : 0;
  held->work_buffer = (workbuf > 0) ? (uint64_t) workbuf : 0;
  held->kept_free = (freeable > 0) ? (uint64_t) freeable : 0;

  size_t pool_free = 0;
  size_t pool = shmem_get_pool_bytes (&pool_free);
  held->plan_cache = pool - MIN (pool, pool_free);
  held->plan_cache_free = pool_free;

  size_t fp_free = 0;
  size_t fp_pool = shmem_get_fpcache_pool_bytes (&fp_free);
  held->fpcache_pool = fp_pool - MIN (fp_pool, fp_free);
  held->fpcache_pool_free = fp_free;
}

size_t
workmem_snapshot_accounts (workmem_account_snap_t * out, size_t max_out, size_t * total_active_out,
			   uint64_t * overflow_bytes_out, uint64_t * max_stripe_ns_out)
{
  size_t n = 0, total_active = 0;
  uint64_t overflow_bytes = 0, max_ns = 0;

  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      struct timespec t0, t1;
      if (max_stripe_ns_out != NULL)
	clock_gettime (CLOCK_MONOTONIC, &t0);
      pthread_mutex_lock (&g_workmem_accounts[s].lock);
      for (const workmem_query_account_t * a = g_workmem_accounts[s].head; a != NULL; a = a->next)
	{
	  int64_t u = __atomic_load_n (&a->untunable_bytes, __ATOMIC_RELAXED);
	  int64_t t = __atomic_load_n (&a->tunable_bytes, __ATOMIC_RELAXED);
	  if (__atomic_load_n (&a->ref_and_bound, __ATOMIC_RELAXED) == 0ULL && u <= 0 && t <= 0)
	    continue;		/* parked spare_acc */
	  uint64_t ub = (u > 0) ? (uint64_t) u : 0U, tb = (t > 0) ? (uint64_t) t : 0U;
	  total_active++;
	  if (n < max_out)
	    {
	      out[n].tran_index = workmem_decode_tran (__atomic_load_n (&a->tran_tag, __ATOMIC_RELAXED));
	      out[n].session_id = __atomic_load_n (&a->session_id, __ATOMIC_RELAXED);
	      out[n].untunable_bytes = ub;
	      out[n].tunable_bytes = tb;
	      out[n].is_session = (__atomic_load_n (&a->flags, __ATOMIC_RELAXED) & WORKMEM_ACC_FLAG_SESSION) != 0U;
	      n++;
	    }
	  else
	    overflow_bytes += ub + tb;
	}
      pthread_mutex_unlock (&g_workmem_accounts[s].lock);
      if (max_stripe_ns_out != NULL)
	{
	  clock_gettime (CLOCK_MONOTONIC, &t1);
	  uint64_t ns = (uint64_t) (t1.tv_sec - t0.tv_sec) * 1000000000ULL + (uint64_t) (t1.tv_nsec - t0.tv_nsec);
	  if (ns > max_ns)
	    max_ns = ns;
	}
    }
  if (total_active_out != NULL)
    *total_active_out = total_active;
  if (overflow_bytes_out != NULL)
    *overflow_bytes_out = overflow_bytes;
  if (max_stripe_ns_out != NULL)
    *max_stripe_ns_out = max_ns;
  return n;
}

void
workmem_heap_get_stats (UINTPTR heap_id, uint64_t * untunable_out, uint64_t * freeable_out)
{
  bool ok = heap_id > MEMSEG_EMERGENCY_SYS_HEAP_ID && !workmem_is_qctx_heap_id (heap_id)
    && !memseg_is_ext_heap_id (heap_id);
  const workmem_heap_t *h = ok ? (const workmem_heap_t *) heap_id : NULL;
  *untunable_out = h ? (uint64_t) __atomic_load_n (&h->untunable_bytes, __ATOMIC_RELAXED) : 0U;
  *freeable_out =
    h ? (uint64_t) (__atomic_load_n (&h->freeable_bytes, __ATOMIC_RELAXED)
		    + __atomic_load_n (&h->returned_freeable_bytes, __ATOMIC_RELAXED)) : 0U;
}

static inline void
workmem_add_freeable (int64_t delta, size_t stripe)
{
  if (delta != 0)
    {
      __atomic_fetch_add (&g_memseg_stats[stripe].freeable, delta, __ATOMIC_RELAXED);
    }
}

void
workmem_account_tunable_delta (int64_t delta_bytes)
{
  if (delta_bytes != 0)
    {
      __atomic_fetch_add (&g_workmem_tunable.v, delta_bytes, __ATOMIC_RELAXED);
    }
}

void
workmem_account_add_external_untunable (workmem_query_account_t * acc, int64_t delta_bytes)
{
  if (delta_bytes != 0)
    {
      /* External allocations have no runtime heap and may run during teardown without a thread entry; use stripe 0. */
      __atomic_fetch_add (&g_memseg_stats[0].external, delta_bytes, __ATOMIC_RELAXED);
      int64_t prev = __atomic_fetch_add (&g_memseg_stats[0].untunable, delta_bytes, __ATOMIC_RELAXED);
      if (acc != NULL)
	{
	  __atomic_fetch_add (&acc->untunable_bytes, delta_bytes, __ATOMIC_RELAXED);
	}
      if (((uint64_t) prev >> 17) != ((uint64_t) (prev + delta_bytes) >> 17))
	{
	  workmem_notify_untunable_drift ();
	}
      if (delta_bytes < 0
	  && (workmem_under_pressure_fast () || __atomic_load_n (&g_workmem_pending_aborts, __ATOMIC_RELAXED) != 0))
	{
	  workmem_check_pressure_fast ();
	}
    }
}

int64_t
workmem_get_untunable_bytes (void)
{
  int64_t v = workmem_sum_untunable ();
  return (v > 0) ? v : 0;
}

int64_t
workmem_get_tunable_bytes (void)
{
  int64_t v = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  return (v > 0) ? v : 0;
}

void
workmem_set_limit_bytes (size_t limit_bytes, workmem_pressure_cb_t on_pressure_cb)
{
#if !defined (NDEBUG)
  __atomic_store_n (&g_memseg_use_sys_malloc, prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC), __ATOMIC_RELEASE);
#endif
  __atomic_store_n (&g_workmem_pressure_cb, on_pressure_cb, __ATOMIC_RELEASE);
  /* SEQ_CST pairs with Stage 1's SEQ_CST re-read after setting g_workmem_pressure=1. */
  __atomic_store_n (&g_workmem_limit_bytes.v, (uint64_t) limit_bytes, __ATOMIC_SEQ_CST);
  if (limit_bytes > 0)
    {
      workmem_check_pressure_hook ();
    }
  else
    {
      workmem_recheck_cancel_aborts_if_below_limit (true);
    }
}

size_t
workmem_get_limit_bytes (void)
{
  return (size_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_RELAXED);
}

void
workmem_set_pressure_mode (bool under_pressure)
{
  __atomic_store_n (&g_workmem_pressure.v, under_pressure ? 1ULL : 0ULL, __ATOMIC_RELEASE);
}

bool
workmem_is_under_pressure (void)
{
  return workmem_under_pressure_fast ();
}

#define WORKMEM_INTERRUPT_DELAY_SECONDS  2U
#define WORKMEM_KILL_GRACE_SECONDS       30U
#define MEMSEG_MIN_REQ_BYTES            ((int64_t) (4U * 1024U * 1024U))
#define WORKMEM_SCAN_MAX_SESSIONS        128U
#define WORKMEM_SCAN_MAX_ACTIONS         16U

typedef struct workmem_scan_session
{
  uint64_t key;
  int64_t rank;			/* workmem_scan_rank () */
  int64_t untunable;
  int64_t tunable;
  int64_t call_bytes;
  int64_t idle_bytes;
  int tran_index;
  uint32_t session_id;
  uint32_t earliest_abort_since;
  uint8_t key_kind;		/* 0 = session_id, 1 = tran_index, 2 = acc ptr */
  int64_t marked_bytes;		/* what the session held when it was marked */
  uint8_t already_killed;
  uint8_t told;			/* a statement of it knows that it ends */
  uint8_t asked;		/* a statement of it was asked to end */
  uint8_t eligible;
  uint8_t detached;
  uint8_t selected;
  uint8_t ineligible_top;
} workmem_scan_session_t;

typedef struct workmem_scan_action
{
  int tran_index;
  uint32_t session_id;
  int64_t untunable;
  int64_t combined;
  const char *label;
} workmem_scan_action_t;

/* No session is chosen any more. Those in the queue of kills are not killed either: they can be chosen again. */
static void
workmem_cancel_all_aborts_locked (void)
{
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      for (workmem_query_account_t * acc = g_workmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  if (__atomic_load_n (&acc->abort_req, __ATOMIC_RELAXED) != WORKMEM_ABORT_NONE)
	    {
	      workmem_account_clear_abort_req (acc);
	    }
	  if ((__atomic_load_n (&acc->flags, __ATOMIC_RELAXED) & WORKMEM_ACC_FLAG_KILLED) != 0U)
	    {
	      __atomic_fetch_and (&acc->flags, ~WORKMEM_ACC_FLAG_KILLED, __ATOMIC_RELEASE);
	    }
	  __atomic_store_n (&acc->abort_since_sec, 0U, __ATOMIC_RELAXED);	/* a parked account changes without the lock */
	}
    }
  __atomic_store_n (&g_workmem_marked_accounts.v, 0ULL, __ATOMIC_RELEASE);
  /* the locks of all buckets keep the scan from adding one */
  workmem_discard_pending_kills ();
}

static inline void
workmem_account_key (const workmem_query_account_t * acc, int tran_index, uint8_t * out_kind, uint64_t * out_key)
{
  if (acc->session_id != 0U)
    {
      *out_kind = 0U;
      *out_key = (uint64_t) acc->session_id;
    }
  else if (tran_index > 0)
    {
      *out_kind = 1U;
      *out_key = (uint64_t) (uint32_t) tran_index;
    }
  else
    {
      *out_kind = 2U;
      *out_key = (uint64_t) (uintptr_t) acc;
    }
}

static bool
workmem_session_beats (const workmem_scan_session_t * a, const workmem_scan_session_t * b)
{
  if (a->detached != b->detached)
    {
      return a->detached != 0U;
    }
  /* of two of about one size the one that is marked already: the scans do not mark one after the other */
  int64_t size_a = a->untunable + ((a->earliest_abort_since != 0U) ? a->untunable / 8 : 0);
  int64_t size_b = b->untunable + ((b->earliest_abort_since != 0U) ? b->untunable / 8 : 0);
  if (size_a != size_b)
    {
      return size_a > size_b;
    }
  return (a->untunable + a->tunable) > (b->untunable + b->tunable);
}

static MEMSEG_NOINLINE_COLD void
workmem_recheck_cancel_aborts_if_below_limit (bool is_scan)
{
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_workmem_accounts[s].lock);
    }
  size_t limit = (size_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t u;
  int64_t f;
  memseg_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  int64_t active = ((u > 0) ? u : 0) + ((t > 0) ? t : 0);
  int64_t total = active + ((f > 0) ? f : 0);
  if (limit == 0 || active <= (int64_t) limit)
    {
      if (is_scan || limit == 0)
	{
	  workmem_cancel_all_aborts_locked ();
	}
      if (limit == 0 || total <= (int64_t) limit)
	{
	  __atomic_store_n (&g_workmem_pressure.v, 0ULL, __ATOMIC_SEQ_CST);
	}
    }
  for (size_t s = MEMSEG_STAT_STRIPES; s > 0; s--)
    {
      pthread_mutex_unlock (&g_workmem_accounts[s - 1U].lock);
    }
}

/* What the sessions of one hash value hold in all, so that the scan ranks a session by its total and not by the account it
 * meets first. Two sessions that share an entry only rank higher than they should. */
#define WORKMEM_SCAN_TOTALS              1024U

typedef struct workmem_scan_total
{
  int64_t bytes;
  bool is_connected;
  bool is_ending;		/* a statement was asked to end, or knows that it ends, or the session is being killed */
} workmem_scan_total_t;

static inline size_t
workmem_scan_total_index (uint8_t kind, uint64_t key)
{
  return (size_t) (((key ^ ((uint64_t) kind << 62)) * 0x9E3779B97F4A7C15ULL) >> 54);
}

static inline bool
workmem_account_is_call (const workmem_query_account_t * acc, uint64_t ref_and_bound)
{
  return (ref_and_bound >> 32) > 0ULL
    && (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & WORKMEM_ACC_FLAG_SESSION) == 0U;
}

/* Whether a statement knows that it ends, or was asked to and can. */
static inline bool
workmem_account_is_ending (const workmem_query_account_t * acc)
{
  return (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) &
	  (WORKMEM_ACC_FLAG_MUST_FAIL | WORKMEM_ACC_FLAG_ABORTED_SEEN)) != 0U || workmem_account_is_aborted (acc);
}

static void
workmem_scan_sum_sessions (workmem_scan_total_t * totals)
{
  memset (totals, 0, WORKMEM_SCAN_TOTALS * sizeof (workmem_scan_total_t));
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      for (const workmem_query_account_t * acc = g_workmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  uint64_t rb = __atomic_load_n (&acc->ref_and_bound, __ATOMIC_SEQ_CST);
	  if ((rb & WORKMEM_ACC_REF_MASK) == 0ULL)
	    {
	      continue;
	    }
	  int ti = workmem_decode_tran (__atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE));
	  uint8_t kind;
	  uint64_t key;
	  workmem_account_key (acc, ti, &kind, &key);
	  workmem_scan_total_t *total = &totals[workmem_scan_total_index (kind, key)];
	  total->bytes += (int64_t) workmem_account_get_used_bytes (acc);
	  total->is_connected |= kind != 0U || ti >= 0;
	  total->is_ending |= (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & WORKMEM_ACC_FLAG_KILLED) != 0U
	    || (workmem_account_is_call (acc, rb) && workmem_account_is_ending (acc));
	}
    }
}

/* The place of a session among those that want one of the scan's slots, 0 if it can not be chosen: first who is about to give
 * back, then, as in workmem_session_beats (), who no connection holds, then the size. */
static inline int64_t
workmem_scan_rank (const workmem_scan_total_t * total)
{
  if (total->is_ending)
    {
      return INT64_MAX;
    }
  if (total->bytes <= MEMSEG_MIN_REQ_BYTES)
    {
      return 0;
    }
  return total->bytes + (total->is_connected ? 0 : INT64_MAX / 2);
}

static MEMSEG_NOINLINE_COLD void
workmem_stage2_enforce (void)
{
  if (__atomic_exchange_n (&g_workmem_scan_busy.v, 1ULL, __ATOMIC_ACQ_REL) != 0ULL)
    {
      return;
    }

  workmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_workmem_eligible_cb, __ATOMIC_ACQUIRE);
  bool kill_enabled = __atomic_load_n (&g_workmem_session_kill_enabled, __ATOMIC_ACQUIRE);
  workmem_scan_session_t sess[WORKMEM_SCAN_MAX_SESSIONS];
  workmem_scan_total_t totals[WORKMEM_SCAN_TOTALS];
  size_t num_sess = 0U;
  workmem_scan_action_t actions[WORKMEM_SCAN_MAX_ACTIONS];
  size_t num_actions = 0U;

  /* Lock all buckets in ascending stripe order before publishing g_workmem_pressure=1 so
   * abort cancellation cannot clear pressure inside Stage 2's Dekker window.
   * The bytes change without these locks. The total is read first and the accounts after it: megabytes that go back in
   * the microseconds between are looked for in other statements, and more may be chosen than needed. One that is chosen
   * looks at the total and at its size again before it ends. */
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_workmem_accounts[s].lock);
    }
  size_t limit = (size_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t u;
  int64_t f;
  memseg_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  int64_t active = ((u > 0) ? u : 0) + ((t > 0) ? t : 0);
  int64_t total = active + ((f > 0) ? f : 0);
  if (limit == 0 || active <= (int64_t) limit)
    {
      workmem_cancel_all_aborts_locked ();
      if (limit == 0 || total <= (int64_t) limit)
	{
	  __atomic_store_n (&g_workmem_pressure.v, 0ULL, __ATOMIC_SEQ_CST);
	}
      for (size_t s = MEMSEG_STAT_STRIPES; s > 0; s--)
	{
	  pthread_mutex_unlock (&g_workmem_accounts[s - 1U].lock);
	}
      __atomic_store_n (&g_workmem_scan_busy.v, 0ULL, __ATOMIC_RELEASE);
      return;
    }

  /* SEQ_CST publish pairs with workmem_account_release_or_park's SEQ_CST CAS(refcount 1->0). */
  __atomic_store_n (&g_workmem_pressure.v, 1ULL, __ATOMIC_SEQ_CST);

  workmem_scan_sum_sessions (totals);
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      for (workmem_query_account_t * acc = g_workmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  uint64_t rb = __atomic_load_n (&acc->ref_and_bound, __ATOMIC_SEQ_CST);
	  if ((rb & WORKMEM_ACC_REF_MASK) == 0ULL)
	    {
	      /* Parked in a thread's spare_acc: empty and unowned. */
	      continue;
	    }
	  int ti = workmem_decode_tran (__atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE));
	  int64_t au = __atomic_load_n (&acc->untunable_bytes, __ATOMIC_RELAXED);
	  int64_t at = __atomic_load_n (&acc->tunable_bytes, __ATOMIC_RELAXED);
	  if (au < 0)
	    {
	      au = 0;
	    }
	  if (at < 0)
	    {
	      at = 0;
	    }
	  uint8_t kkind = 0U;
	  uint64_t key = 0ULL;
	  workmem_account_key (acc, ti, &kkind, &key);

	  size_t idx = num_sess;
	  for (size_t i = 0; i < num_sess; i++)
	    {
	      if (sess[i].key_kind == kkind && sess[i].key == key)
		{
		  idx = i;
		  break;
		}
	    }
	  if (idx == num_sess)
	    {
	      int64_t rank = workmem_scan_rank (&totals[workmem_scan_total_index (kkind, key)]);
	      if (rank == 0)
		{
		  continue;
		}
	      if (num_sess < WORKMEM_SCAN_MAX_SESSIONS)
		{
		  idx = num_sess++;
		}
	      else
		{
		  /* All accounts of a session have its rank: one that has lost its slot, or got none, does not come back with
		   * the rest of its accounts. */
		  idx = 0U;
		  for (size_t i = 1; i < num_sess; i++)
		    {
		      if (sess[i].rank < sess[idx].rank)
			{
			  idx = i;
			}
		    }
		  if (rank <= sess[idx].rank)
		    {
		      continue;
		    }
		}
	      memset (&sess[idx], 0, sizeof (sess[idx]));
	      sess[idx].key = key;
	      sess[idx].rank = rank;
	      sess[idx].key_kind = kkind;
	      sess[idx].tran_index = ti;
	      sess[idx].session_id = acc->session_id;
	    }
	  else if (ti > 0 && sess[idx].tran_index <= 0)
	    {
	      sess[idx].tran_index = ti;
	    }
	  uint32_t acc_flags = __atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE);
	  sess[idx].untunable += au;
	  sess[idx].tunable += at;
	  if (workmem_account_is_call (acc, rb))
	    {
	      sess[idx].call_bytes += au + at;
	      if (workmem_account_is_ending (acc))
		{
		  if ((acc_flags & (WORKMEM_ACC_FLAG_MUST_FAIL | WORKMEM_ACC_FLAG_ABORTED_SEEN)) != 0U)
		    {
		      sess[idx].told = 1U;
		    }
		  else
		    {
		      sess[idx].asked = 1U;
		    }
		}
	    }
	  else
	    {
	      sess[idx].idle_bytes += au + at;
	    }
	  if (acc->abort_since_sec != 0U)
	    {
	      sess[idx].marked_bytes =
		MAX (sess[idx].marked_bytes, ((int64_t) (acc_flags >> WORKMEM_ACC_ABORT_KIB_SHIFT)) * 1024);
	    }
	  if ((acc_flags & WORKMEM_ACC_FLAG_KILLED) != 0U)
	    {
	      sess[idx].already_killed = 1U;
	    }
	  if (acc->abort_since_sec != 0U
	      && (sess[idx].earliest_abort_since == 0U || acc->abort_since_sec < sess[idx].earliest_abort_since))
	    {
	      sess[idx].earliest_abort_since = acc->abort_since_sec;
	    }
	}
    }

  int64_t excess = active - (int64_t) limit;
  int64_t in_flight_reclaim = 0;
  size_t order[WORKMEM_SCAN_MAX_SESSIONS];
  size_t num_candidates = 0U;

  for (size_t i = 0; i < num_sess; i++)
    {
      if (sess[i].key_kind == 2U && sess[i].tran_index == 0)
	{
	  /* an index build, on an account of the system: it is never ended, and no statement of another session ends for
	   * what it holds beside its work area */
	  excess -= sess[i].untunable;
	  continue;
	}
      if (sess[i].already_killed)
	{
	  in_flight_reclaim += sess[i].untunable + sess[i].tunable;
	  continue;
	}
      if (sess[i].told || (sess[i].asked && sess[i].untunable + sess[i].tunable + 1023 >= sess[i].marked_bytes))
	{
	  /* It was asked to end and has not given back yet: its workers stop at their next checks, which takes about a scan.
	   * It stays chosen, and no other statement ends for what it is about to give back. */
	  in_flight_reclaim += sess[i].call_bytes;
	  sess[i].eligible = 1U;
	  sess[i].selected = 1U;
	  continue;
	}
      bool elig = (eligible_cb != NULL) ? eligible_cb (sess[i].tran_index, sess[i].session_id)
	: (sess[i].tran_index != 0);
      sess[i].eligible = elig ? 1U : 0U;
      /* The last detach clears tran_tag; ref_count is not read, the caller may hold the session mutex. */
      sess[i].detached = (sess[i].key_kind == 0U && sess[i].tran_index < 0 && sess[i].call_bytes == 0) ? 1U : 0U;
      /* Include ineligible top holders in ranking so they shield smaller normal sessions. */
      if (sess[i].untunable > 0 && (sess[i].untunable + sess[i].tunable) > MEMSEG_MIN_REQ_BYTES)
	{
	  size_t pos = num_candidates++;
	  while (pos > 0U && workmem_session_beats (&sess[i], &sess[order[pos - 1U]]))
	    {
	      order[pos] = order[pos - 1U];
	      pos--;
	    }
	  order[pos] = i;
	}
    }

  int64_t remaining_excess = excess - in_flight_reclaim;
  if (remaining_excess > 0)
    {
      int64_t covered = 0;
      for (size_t c = 0; c < num_candidates && covered <= remaining_excess; c++)
	{
	  workmem_scan_session_t *sv = &sess[order[c]];
	  /* Active query bytes reclaim directly, and so does a session no connection holds; the idle memory of a connected
	   * session is discounted to 1/8. */
	  covered += sv->call_bytes + (sv->detached ? sv->idle_bytes : (sv->idle_bytes >> 3));
	  if (sv->eligible)
	    {
	      sv->selected = 1U;
	    }
	  else
	    {
	      sv->ineligible_top = 1U;
	    }
	}
    }

  uint32_t now_sec = memseg_monotonic_sec ();
  uint32_t session_start[WORKMEM_SCAN_MAX_SESSIONS];
  uint8_t kill_now[WORKMEM_SCAN_MAX_SESSIONS];
  uint8_t want_interrupt[WORKMEM_SCAN_MAX_SESSIONS];
  uint8_t want_mark[WORKMEM_SCAN_MAX_SESSIONS];
  uint8_t logged_abort[WORKMEM_SCAN_MAX_SESSIONS];
  memset (session_start, 0, sizeof (session_start));
  memset (kill_now, 0, sizeof (kill_now));
  memset (want_interrupt, 0, sizeof (want_interrupt));
  memset (want_mark, 0, sizeof (want_mark));
  memset (logged_abort, 0, sizeof (logged_abort));

  for (size_t i = 0; i < num_sess; i++)
    {
      if (!sess[i].selected)
	{
	  continue;
	}
      bool newly_marked = (sess[i].earliest_abort_since == 0U);
      session_start[i] = newly_marked ? now_sec : sess[i].earliest_abort_since;
      uint32_t elapsed = newly_marked ? 0U : (now_sec - session_start[i]);
      bool self_over = (sess[i].untunable + sess[i].tunable) > (int64_t) limit;
      if (!newly_marked && kill_enabled && elapsed >= WORKMEM_KILL_GRACE_SECONDS)
	{
	  workmem_pending_kill_t pk = { sess[i].tran_index, sess[i].session_id };
	  if (workmem_enqueue_pending_kill (&pk))
	    {
	      kill_now[i] = 1U;
	      if (num_actions < WORKMEM_SCAN_MAX_ACTIONS)
		{
		  actions[num_actions++] =
		  {
		  sess[i].tran_index, sess[i].session_id, sess[i].untunable, sess[i].untunable + sess[i].tunable,
		      "killing session"};
		}
	    }
	}
      else if (self_over || sess[i].told || sess[i].asked || elapsed >= WORKMEM_INTERRUPT_DELAY_SECONDS)
	{
	  want_interrupt[i] = 1U;
	}
      else
	{
	  want_mark[i] = 1U;
	}
    }

  uint64_t marked_cnt = 0ULL;
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      for (workmem_query_account_t * acc = g_workmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  uint64_t rb = __atomic_load_n (&acc->ref_and_bound, __ATOMIC_SEQ_CST);
	  if ((rb & WORKMEM_ACC_REF_MASK) == 0ULL)
	    {
	      continue;
	    }
	  int ti = workmem_decode_tran (__atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE));
	  uint8_t kkind = 0U;
	  uint64_t key = 0ULL;
	  workmem_account_key (acc, ti, &kkind, &key);

	  size_t idx = num_sess;
	  for (size_t i = 0; i < num_sess; i++)
	    {
	      if (sess[i].key_kind == kkind && sess[i].key == key)
		{
		  idx = i;
		  break;
		}
	    }
	  if (idx == num_sess && workmem_account_is_call (acc, rb) && workmem_account_is_ending (acc))
	    {
	      /* more statements end than the table has slots */
	      marked_cnt++;
	      continue;
	    }
	  if (idx == num_sess || (!sess[idx].selected && !sess[idx].already_killed))
	    {
	      if (__atomic_load_n (&acc->abort_req, __ATOMIC_RELAXED) != WORKMEM_ABORT_NONE)
		{
		  workmem_account_clear_abort_req (acc);
		}
	      acc->abort_since_sec = 0U;
	      continue;
	    }
	  marked_cnt++;
	  if (sess[idx].selected)
	    {
	      if (acc->abort_since_sec == 0U || acc->abort_since_sec > session_start[idx])
		{
		  acc->abort_since_sec = session_start[idx];
		}
	      if (kill_now[idx])
		{
		  __atomic_fetch_or (&acc->flags, WORKMEM_ACC_FLAG_KILLED, __ATOMIC_RELEASE);
		}
	      if (want_interrupt[idx] || sess[idx].marked_bytes == 0)
		{
		  workmem_account_set_abort_bytes (acc, sess[idx].untunable + sess[idx].tunable);
		}
	      else if (workmem_account_get_kib (acc) == 0)
		{
		  /* a statement that began after its session was marked */
		  workmem_account_set_abort_bytes (acc, sess[idx].marked_bytes);
		}
	      if ((rb >> 32) > 0ULL
		  && (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & WORKMEM_ACC_FLAG_SESSION) == 0U)
		{
		  if (want_interrupt[idx])
		    {
		      uint32_t prev = __atomic_exchange_n (&acc->abort_req, WORKMEM_ABORT_INTERRUPT, __ATOMIC_ACQ_REL);
		      if (prev != WORKMEM_ABORT_INTERRUPT)
			{
			  __atomic_fetch_add (&g_workmem_pending_aborts, 1ULL, __ATOMIC_RELEASE);
			  if (!logged_abort[idx] && !kill_now[idx] && num_actions < WORKMEM_SCAN_MAX_ACTIONS)
			    {
			      actions[num_actions++] =
			      {
			      sess[idx].tran_index, sess[idx].session_id, sess[idx].untunable,
				  sess[idx].untunable + sess[idx].tunable, "aborting query"};
			      logged_abort[idx] = 1U;
			    }
			}
		    }
		  else if (want_mark[idx])
		    {
		      uint32_t expected = WORKMEM_ABORT_NONE;
		      (void) __atomic_compare_exchange_n (&acc->abort_req, &expected, WORKMEM_ABORT_MARKED, 0,
							  __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
		    }
		}
	    }
	}
    }

  /* near the limit sessions are marked and let go again at many scans: one line is enough */
  bool logged_mark = false;
  for (size_t i = 0; i < num_sess && !logged_mark; i++)
    {
      if (sess[i].selected && sess[i].earliest_abort_since == 0U && !logged_abort[i] && !kill_now[i]
	  && num_actions < WORKMEM_SCAN_MAX_ACTIONS)
	{
	  logged_mark = true;
	  actions[num_actions++] =
	  {
	  sess[i].tran_index, sess[i].session_id, sess[i].untunable, sess[i].untunable + sess[i].tunable,
	      "marking session"};
	}
    }
  __atomic_store_n (&g_workmem_marked_accounts.v, marked_cnt, __ATOMIC_RELEASE);

  for (size_t s = MEMSEG_STAT_STRIPES; s > 0; s--)
    {
      pthread_mutex_unlock (&g_workmem_accounts[s - 1U].lock);
    }
  __atomic_store_n (&g_workmem_scan_busy.v, 0ULL, __ATOMIC_RELEASE);

  for (size_t i = 0; i < num_actions; i++)
    {
      if (er_is_initialized ())
	{
	  _er_log_debug (ARG_FILE_LINE,
			 "work memory hard limit exceeded (total=%lld, limit=%zu): %s "
			 "(tran_index=%d, session_id=%u, untunable=%lld, combined=%lld)\n",
			 (long long) total, limit, actions[i].label, actions[i].tran_index, actions[i].session_id,
			 (long long) actions[i].untunable, (long long) actions[i].combined);
	}
    }
}

/* From 3/4 of the limit a thread gives back free memory: before it takes more all but WORKMEM_GIVE_BACK_BYTES, and when it
 * frees all. From 9/10 it is slowed when it grows. */
#define WORKMEM_GIVE_BACK_FROM(limit)	((limit) / 4 * 3)
#define WORKMEM_SLOW_FROM(limit)		((limit) / 10 * 9)
#define WORKMEM_SLOW_MIN_LIMIT		((int64_t) 2 * 1024 * 1024 * 1024)
#define WORKMEM_WATCH_MIN_BYTES		((int64_t) (100U * 1024U * 1024U))	/* a smaller statement is not held back */

/* Whether the server is over 3/4 of its limit, or would be with more_bytes of new memory. */
static bool
workmem_is_near_limit (size_t more_bytes)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_RELAXED);
  int64_t u, f;
  if (limit == 0)
    {
      return false;
    }
  memseg_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  return MAX (u, 0) + MAX (t, 0) + MAX (f, 0) + (int64_t) more_bytes > WORKMEM_GIVE_BACK_FROM (limit);
}

/*
 * workmem_is_growing_too_fast () - whether a watched statement grew by more than its share of the room below the limit since the
 *				  last scan, and all of them together by more than the room
 */
static bool
workmem_is_growing_too_fast (const workmem_query_account_t * acc)
{
  int64_t watched = (int64_t) __atomic_load_n (&g_workmem_watched, __ATOMIC_ACQUIRE);
  int64_t before = workmem_account_get_kib (acc) * 1024;
  if (watched == 0 || before == 0 || __atomic_load_n (&acc->abort_since_sec, __ATOMIC_RELAXED) != 0U)
    {
      return false;
    }
  int64_t room = __atomic_load_n (&g_workmem_watch_room, __ATOMIC_RELAXED);
  int64_t used = (int64_t) workmem_account_get_used_bytes (acc);
  if (used <= WORKMEM_WATCH_MIN_BYTES || used - before <= room / watched)
    {
      return false;
    }
  int64_t grown = 0;
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_workmem_accounts[s].lock);
      for (const workmem_query_account_t * a = g_workmem_accounts[s].head; a != NULL; a = a->next)
	{
	  before = workmem_account_get_kib (a) * 1024;
	  if (before > 0 && a->abort_since_sec == 0U)
	    {
	      grown += (int64_t) workmem_account_get_used_bytes (a) - before;
	    }
	}
      pthread_mutex_unlock (&g_workmem_accounts[s].lock);
    }
  return grown > room;
}

/*
 * workmem_note_growth () - write down how long the thread has to sleep for grown_bytes of new memory near the limit
 *
 * Between the mark on the largest statements and their end the others go on growing, and nothing would hold them back. The
 * thread holds a page nearly always when it takes memory, so it does not sleep here but where it has let the page go:
 * workmem_pay_growth_debt ().
 */
static void
workmem_note_growth (workmem_query_account_t * acc, size_t grown_bytes, int64_t total, int64_t limit)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  if (thread_p == NULL)
    {
      return;
    }
  int64_t max_bytes;
  int64_t now = session_note_workmem_use (thread_p, (int64_t) workmem_account_get_used_bytes (acc), &max_bytes);
  if (workmem_is_growing_too_fast (acc))
    {
      /* until the next scan has seen it */
      thread_p->growth_waits_scan = true;
    }
  if (total <= WORKMEM_SLOW_FROM (limit))
    {
      return;
    }

  /* the bytes a thread may take in a second: 1%, 0.5%, 0.1%, 0.05%, 0.025% of the limit, of a small limit as of 2 GiB: a
   * hundredth of 64 MB is less than one sort takes */
  int64_t percent = total / MAX (limit / 100, 1);
  int64_t part = (percent < 95) ? 100 : (percent < 100) ? 200 : (percent < 110) ? 1000 : (percent < 120) ? 2000 : 4000;
  double usecs = (double) grown_bytes * 1000000 / (MAX (limit, WORKMEM_SLOW_MIN_LIMIT) / part);

  /* a session that may not be stopped for the limit is slowed ten times less */
  workmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_workmem_eligible_cb, __ATOMIC_ACQUIRE);
  uint32_t session_id = (thread_p->conn_entry != NULL) ? thread_p->conn_entry->session_id : DB_EMPTY_SESSION;
  if (eligible_cb != NULL && !eligible_cb (thread_p->tran_index, session_id))
    {
      usecs /= 10;
    }

  if (now > max_bytes)
    {
      /* more than the session ever held: how far it goes is not known */
      usecs *= 2;
    }
  else if (session_is_workmem_limit_hit (thread_p))
    {
      /* it grew too far before: the longer the way it could go again, the slower */
      int times = 1;
      for (int64_t b = now * 2; b < max_bytes && times < 32; b *= 2)
	{
	  times *= 2;
	}
      usecs *= times;
    }
  else if (max_bytes > 0)
    {
      usecs *= (double) (max_bytes - now) / max_bytes;
    }
  thread_p->growth_debt_usecs = (int) MIN (usecs + thread_p->growth_debt_usecs, (double) (INT_MAX / 2));
#endif
}

/* The thread took memory that it had free itself: the server did not grow, and what the thread took before is not slept for. */
static void
workmem_forget_growth (void)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  if (thread_p != NULL && thread_p->growth_debt_usecs != 0)
    {
      thread_p->growth_debt_usecs = 0;
    }
#endif
}

/* Whether the server is so near its limit that a thread is slowed when it grows. */
bool
workmem_is_growth_slowed (void)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  if (limit == 0)
    {
      return false;
    }
  int64_t u, f;
  memseg_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  return MAX (u, 0) + MAX (t, 0) + MAX (f, 0) > WORKMEM_SLOW_FROM (limit);
}

/* What the session of an account holds: its statements, one inside another too, and what it keeps itself. */
static int64_t
workmem_account_session_bytes (const workmem_query_account_t * acc)
{
  uint8_t kind, k;
  uint64_t key, x;
  workmem_account_key (acc, workmem_decode_tran (__atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE)), &kind, &key);
  int64_t sum = 0;
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_workmem_accounts[s].lock);
      for (const workmem_query_account_t * a = g_workmem_accounts[s].head; a != NULL; a = a->next)
	{
	  if ((__atomic_load_n (&a->ref_and_bound, __ATOMIC_ACQUIRE) & WORKMEM_ACC_REF_MASK) == 0ULL)
	    {
	      continue;
	    }
	  workmem_account_key (a, workmem_decode_tran (__atomic_load_n (&a->tran_tag, __ATOMIC_ACQUIRE)), &k, &x);
	  if (k == kind && x == key)
	    {
	      sum += (int64_t) workmem_account_get_used_bytes (a);
	    }
	}
      pthread_mutex_unlock (&g_workmem_accounts[s].lock);
    }
  return sum;
}

/* Whether a chosen statement must end now: the server is still over its limit, and the session holds no less than when it was
 * chosen. A session that has given back is no longer asked to end, or each of its interrupt checks would look at all accounts:
 * the next scan measures it anew, and so does its own growth before that. */
static bool
workmem_account_must_end (workmem_query_account_t * acc)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  if (limit == 0 || MAX (workmem_sum_untunable (), 0) + MAX (t, 0) <= limit)
    {
      return false;
    }
  if ((workmem_account_session_bytes (acc) + 1023) / 1024 >= workmem_account_get_kib (acc))
    {
      return true;
    }
  /* Without the lock of the bucket. A request is published by the exchange of abort_req (ACQ_REL), after its size (RELEASE in
   * flags); who saw it (ACQUIRE) compared with that size or a newer one. A newer request that comes after the comparison is
   * taken back too: abort_since_sec stays, so the next scan asks again. */
  workmem_account_clear_abort_req (acc);
  return false;
}

/* The statement of this account ends at its next check, or at once if it asks for a large block. */
static void
workmem_account_request_end (workmem_query_account_t * acc, int64_t session_bytes, int64_t total, int64_t limit)
{
  uint32_t active = __atomic_load_n (&acc->active, __ATOMIC_ACQUIRE);
  if (active == 0U)
    {
      return;			/* its query has ended: a worker is the last to use it */
    }
  workmem_accounts_line *bucket = &g_workmem_accounts[active - 1U];
  pthread_mutex_lock (&bucket->lock);
  if (__atomic_load_n (&acc->active, __ATOMIC_ACQUIRE) == 0U)
    {
      /* taken off the list meanwhile: no scan would take back what is set here */
      pthread_mutex_unlock (&bucket->lock);
      return;
    }
  if (acc->abort_since_sec == 0U)
    {
      __atomic_store_n (&acc->abort_since_sec, memseg_monotonic_sec (), __ATOMIC_RELAXED);
      __atomic_fetch_add (&g_workmem_marked_accounts.v, 1ULL, __ATOMIC_RELEASE);
    }
  workmem_account_set_abort_bytes (acc, session_bytes);
  bool is_new =
    __atomic_exchange_n (&acc->abort_req, WORKMEM_ABORT_INTERRUPT, __ATOMIC_ACQ_REL) != WORKMEM_ABORT_INTERRUPT;
  if (is_new)
    {
      __atomic_fetch_add (&g_workmem_pending_aborts, 1ULL, __ATOMIC_RELEASE);
    }
  pthread_mutex_unlock (&bucket->lock);
  if (is_new && er_is_initialized ())
    {
      _er_log_debug (ARG_FILE_LINE,
		     "work memory hard limit exceeded (total=%lld, limit=%lld): aborting query, which "
		     "asked for more (tran_index=%d, session_id=%u, session=%lld)\n", (long long) total,
		     (long long) limit, workmem_decode_tran (acc->tran_tag), acc->session_id,
		     (long long) session_bytes);
    }
}

/* Whether the memory just taken for this account must go back and the statement end with an error here. A rollback and work
 * that may not be interrupted get their memory. Every heap asks only for a block with an extent of its own, over about 1 MB:
 * a small one is used by many that cannot go without it (cubmem::no_refusal), and the next interrupt check is near. */
bool
workmem_must_refuse (workmem_query_account_t * acc)
{
  if (__builtin_expect (!workmem_account_is_aborted (acc), 1))
    {
      return false;
    }
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  if (thread_p == NULL || !thread_p->check_interrupt || !logtb_is_current_active (thread_p)
      || !workmem_account_must_end (acc))
    {
      return false;
    }
  if ((__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & WORKMEM_ACC_FLAG_SESSION) == 0U)
    {
      /* a session goes on after the refusal, and nothing would take the mark back */
      __atomic_fetch_or (&acc->flags, WORKMEM_ACC_FLAG_MUST_FAIL, __ATOMIC_RELEASE);
    }
  session_set_workmem_limit_hit (thread_p);
#if !defined (NDEBUG)
  thread_p->work.memory_limit = "refused memory";
  if (thread_p->m_px_orig_thread_entry != NULL)
    {
      thread_p->m_px_orig_thread_entry->work.memory_limit = "refused memory to a worker";
    }
#endif
  return true;
#else
  return false;
#endif
}

/*
 * workmem_check_growth () - look at the limit after caller_acc took grown_bytes more (0: only look)
 *   new_bytes(in): how much of it the thread did not have free itself; near the limit it sleeps for these
 */
void
workmem_check_growth (workmem_query_account_t * caller_acc, size_t grown_bytes, size_t new_bytes)
{
  size_t limit = (size_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  if (__builtin_expect (limit == 0, 1))
    {
      return;
    }

  int64_t u;
  int64_t f;
  memseg_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  int64_t active = ((u > 0) ? u : 0) + ((t > 0) ? t : 0);
  int64_t freeable = (f > 0) ? f : 0;
  int64_t total = active + freeable;

  if (new_bytes > 0 && caller_acc != NULL)
    {
      workmem_note_growth (caller_acc, new_bytes, total, (int64_t) limit);
    }

  if (__builtin_expect (total <= (int64_t) limit, 1))
    {
      if (__builtin_expect (workmem_under_pressure_fast (), 0))
	{
	  workmem_recheck_cancel_aborts_if_below_limit (false);
	}
      return;
    }

  /* Stage 1: trigger global freeable drain before considering any abort. */
  if (freeable > 0 && !workmem_under_pressure_fast ())
    {
      workmem_set_pressure_mode (true);
      if (__atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_SEQ_CST) == 0ULL)
	{
	  workmem_recheck_cancel_aborts_if_below_limit (false);
	  return;
	}
      __atomic_fetch_add (&g_memseg_reclaim_epoch.v, 1ULL, __ATOMIC_ACQ_REL);
      workmem_pressure_cb_t cb = __atomic_load_n (&g_workmem_pressure_cb, __ATOMIC_ACQUIRE);
      if (cb != NULL)
	{
	  cb ();
	}
    }

  /* The free memory that idle threads keep comes back when they wake: only what is in use counts here. Which statements are
   * to end is chosen by the scan alone, once a second: a server that goes over its limit for a moment ends none. Here only a
   * session that is over the limit by itself ends, and one already chosen that asks for more without having given back. */
  if (active <= (int64_t) limit || grown_bytes == 0 || caller_acc == NULL || workmem_account_is_aborted (caller_acc))
    {
      return;
    }
  bool is_chosen = __atomic_load_n (&caller_acc->abort_since_sec, __ATOMIC_RELAXED) != 0U;
  int64_t session_bytes = workmem_account_session_bytes (caller_acc);
  if (session_bytes > (int64_t) limit)
    {
      workmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_workmem_eligible_cb, __ATOMIC_ACQUIRE);
      is_chosen = eligible_cb == NULL
	|| eligible_cb (workmem_decode_tran (caller_acc->tran_tag), caller_acc->session_id);
    }
  else if (is_chosen)
    {
      is_chosen = workmem_account_must_end (caller_acc);
    }
  if (is_chosen)
    {
      workmem_account_request_end (caller_acc, session_bytes, total, (int64_t) limit);
    }
}

/* Whether growth_bytes that a session asks for itself must be refused: with them it is over the limit alone, and the limit
 * may end the statements of its client (as in workmem_check_growth ()), or it was chosen
 * and holds as much as it did then. They count as the block that workmem_must_refuse () looks at does, which is taken already. */
bool
workmem_session_account_is_chosen (workmem_query_account_t * acc, int64_t growth_bytes)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  if (acc == NULL || limit == 0 || MAX (workmem_sum_untunable (), 0) + MAX (t, 0) + growth_bytes <= limit)
    {
      return false;
    }
  int64_t session_bytes = workmem_account_session_bytes (acc) + growth_bytes;
  if (session_bytes > limit)
    {
      workmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_workmem_eligible_cb, __ATOMIC_ACQUIRE);
      return eligible_cb == NULL || eligible_cb (workmem_decode_tran (acc->tran_tag), acc->session_id);
    }
  return __atomic_load_n (&acc->abort_since_sec, __ATOMIC_RELAXED) != 0U
    && (session_bytes + 1023) / 1024 >= workmem_account_get_kib (acc);
}

void
workmem_check_pressure_hook (void)
{
  workmem_check_growth (NULL, 0, 0);
}

/*
 * workmem_scan_watch () - between half the limit and the limit, note what the large statements hold, so that one that would
 *			 bring the server over the limit before the next scan is held back: workmem_is_growing_too_fast ()
 */
static void
workmem_scan_watch (int64_t total, int64_t limit)
{
  uint64_t watched = 0;
  workmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_workmem_eligible_cb, __ATOMIC_ACQUIRE);
  bool is_on = limit > 0 && total > limit / 2 && total <= limit;
  if (!is_on && __atomic_load_n (&g_workmem_watched, __ATOMIC_RELAXED) == 0ULL)
    {
      return;
    }
  for (size_t s = 0; s < MEMSEG_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_workmem_accounts[s].lock);
      for (workmem_query_account_t * acc = g_workmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  if (__atomic_load_n (&acc->abort_since_sec, __ATOMIC_RELAXED) != 0U
	      || (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE)
		  & (WORKMEM_ACC_FLAG_MUST_FAIL | WORKMEM_ACC_FLAG_ABORTED_SEEN)) != 0U)
	    {
	      /* it was chosen: the size is what it held then, for workmem_account_must_end () and for its error */
	      continue;
	    }
	  int64_t used = 0;
	  if (is_on && (__atomic_load_n (&acc->ref_and_bound, __ATOMIC_ACQUIRE) & WORKMEM_ACC_REF_MASK) != 0ULL)
	    {
	      used = (int64_t) workmem_account_get_used_bytes (acc);
	      if (used <= MEMSEG_MIN_REQ_BYTES
		  || (eligible_cb != NULL && !eligible_cb (workmem_decode_tran (acc->tran_tag), acc->session_id)))
		{
		  used = 0;
		}
	    }
	  workmem_account_set_kib (acc, used / 1024);
	  watched += (used > 0) ? 1 : 0;
	}
      pthread_mutex_unlock (&g_workmem_accounts[s].lock);
    }
  __atomic_store_n (&g_workmem_watch_room, limit - total, __ATOMIC_RELAXED);
  __atomic_store_n (&g_workmem_watched, watched, __ATOMIC_RELEASE);
}

/*
 * workmem_periodic_check () - the scan, once a second: the only place that chooses the statements to end and that takes the
 *			     choice back
 */
void
workmem_periodic_check (void)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_workmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  if (limit > 0)
    {
      workmem_check_pressure_hook ();
    }
  int64_t u, f;
  memseg_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_workmem_tunable.v, __ATOMIC_RELAXED);
  int64_t active = MAX (u, 0) + MAX (t, 0);
  if (limit > 0 && active > limit)
    {
      workmem_stage2_enforce ();
    }
  else if (workmem_under_pressure_fast () || __atomic_load_n (&g_workmem_pending_aborts, __ATOMIC_ACQUIRE) > 0
	   || __atomic_load_n (&g_workmem_marked_accounts.v, __ATOMIC_ACQUIRE) > 0
	   || (limit == 0 && __atomic_load_n (&g_workmem_kill_queue.count, __ATOMIC_ACQUIRE) > 0ULL))
    {
      workmem_recheck_cancel_aborts_if_below_limit (true);
    }
  workmem_scan_watch (active + MAX (f, 0), limit);

  uint32_t pct = 0U;
  int64_t target = (int64_t) workmem_get_target_bytes ();
  if (target <= 0)
    {
      target = limit;
    }
  int64_t freeable = MAX (f, 0);
  int64_t total = active + freeable;
  if (target > 0 && freeable > total / 8 && freeable > (int64_t) WORKMEM_RETAIN_CAP)
    {
      int64_t thresh = target - target / 4;
      if (total > thresh)
	{
	  int64_t excess = total - thresh;
	  int64_t raw_pct = (excess >= freeable) ? 100 : (excess * 100) / freeable;
	  pct = (uint32_t) MIN (MAX (raw_pct, 0), 100);
	}
      else if (total < freeable + freeable / 8)
	{
	  pct = 1U;
	}
    }
  __atomic_store_n (&g_workmem_idle_free_pct.v, (uint64_t) pct, __ATOMIC_RELAXED);
}

void
workmem_heap_bind_account (UINTPTR heap_id, workmem_query_account_t * account)
{
  if (heap_id <= MEMSEG_SYS_MALLOC_ID || (heap_id & MEMSEG_TAG_MASK) != 0)
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  workmem_query_account_t *old = heap->account;
  if (old == account)
    {
      return;
    }
  if (heap->untunable_bytes > 0)
    {
      workmem_account_add_untunable (old, -((int64_t) heap->untunable_bytes));
      workmem_account_add_untunable (account, (int64_t) heap->untunable_bytes);
    }
  workmem_account_bind_ref (account);
  heap->account = account;
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  if (thread_p != NULL)
    {
      thread_p->growth_debt_usecs = 0;	/* the next statement does not sleep for this one */
      thread_p->growth_waits_scan = false;
    }
#endif
  workmem_account_unbind_unref (old);
}

workmem_query_account_t *
workmem_heap_get_account (UINTPTR heap_id)
{
  if (heap_id <= MEMSEG_EMERGENCY_SYS_HEAP_ID || shmem_is_arena_heap_id (heap_id) || shmem_is_heap_id (heap_id))
    {
      return NULL;
    }
  if (workmem_is_session_heap_id (heap_id))
    {
      return workmem_session_get_account_internal (workmem_heap_id_to_session (heap_id));
    }
  if (workmem_is_qctx_heap_id (heap_id))
    {
      return workmem_heap_id_to_qctx (heap_id)->account;
    }
  return ((workmem_heap_t *) heap_id)->account;
}

#else /* CS_MODE */
static inline uint64_t
memseg_get_reclaim_epoch (void)
{
  return 0;
}

static inline bool
workmem_under_pressure_fast (void)
{
  return false;
}

static inline uint32_t
workmem_idle_free_pct_fast (void)
{
  return 0U;
}

static inline size_t
workmem_limit_fast (void)
{
  return 0;
}

static inline bool
workmem_is_near_limit (size_t)
{
  return false;
}

static inline bool
workmem_must_refuse (workmem_query_account_t *)
{
  return false;
}

static inline void
workmem_set_limit_error (const char *, int, size_t)
{
}

static inline void
workmem_check_growth_fast (workmem_query_account_t *, size_t)
{
}

static inline void
workmem_check_pressure_fast (void)
{
}

static inline void
workmem_forget_growth (void)
{
}

static inline size_t
workmem_heap_stripe (const workmem_heap_t *)
{
  return 0;
}

static inline void
workmem_add_untunable_ex (workmem_query_account_t *, int64_t, size_t, bool)
{
}

static inline void
workmem_add_untunable (workmem_query_account_t *, int64_t, size_t)
{
}

static inline void
workmem_add_qctx (int64_t, size_t)
{
}

static inline void
workmem_add_workbuf (int64_t, size_t)
{
}

static inline void
workmem_add_freeable (int64_t, size_t)
{
}

static inline void
workmem_account_unlink_and_free_parked (workmem_query_account_t *)
{
}

static inline void
workmem_heap_bind_account (UINTPTR, workmem_query_account_t *)
{
}
#endif /* CS_MODE */

/* ==========================================================================
 * Segregated Freelist (Sentinel Circular Bins + Designated Remainder Slot)
 * ========================================================================== */

/* The first bin of more than one size: its chunks are larger than 272 bytes. */
#define MEMSEG_DV_BIN			16U

static inline uint32_t
memseg_size_to_bin (size_t chunk_size)
{
  if (chunk_size <= 272U)
    {
      return (uint32_t) ((chunk_size - MEMSEG_MIN_CHUNK_BYTES) >> 4);
    }
  unsigned int lz = (unsigned int) __builtin_clzll ((unsigned long long) chunk_size);
  unsigned int msb = 63U - lz;
  uint32_t bin = 16U + (msb - 8U);
  assert (bin < MEMSEG_NUM_BINS);
  return bin;
}

static inline memseg_free_node_t *
memseg_chunk_fnode (memseg_chunk_hdr_t * hdr)
{
  return (memseg_free_node_t *) (hdr + 1);
}

static inline memseg_remote_node_t *
memseg_chunk_rnode (memseg_chunk_hdr_t * hdr)
{
  return (memseg_remote_node_t *) (hdr + 1);
}

static inline void
memseg_fl_init (memseg_freelist_t * fl)
{
  fl->nonempty_mask = 0;
  fl->dv = NULL;
  for (uint32_t b = 0; b < MEMSEG_NUM_BINS; b++)
    {
      fl->bins[b].prev = fl->bins[b].next = &fl->bins[b];
    }
}

static inline void
memseg_fl_reset (memseg_freelist_t * fl)
{
  uint32_t mask = fl->nonempty_mask;
  while (mask != 0)
    {
      uint32_t b = (uint32_t) __builtin_ctz (mask);
      fl->bins[b].prev = fl->bins[b].next = &fl->bins[b];
      mask &= mask - 1U;
    }
  fl->nonempty_mask = 0;
  fl->dv = NULL;
}

static inline void
memseg_fl_insert (memseg_freelist_t * fl, memseg_chunk_hdr_t * hdr)
{
  size_t sz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
  uint32_t bin = memseg_size_to_bin (sz);
  memseg_free_node_t *head = &fl->bins[bin];
  memseg_free_node_t *fn = memseg_chunk_fnode (hdr);
  fn->prev = head;
  fn->next = head->next;
  head->next->prev = fn;
  head->next = fn;
  fl->nonempty_mask |= (1U << bin);
}

static inline void
memseg_fl_remove (memseg_chunk_hdr_t * hdr)
{
  memseg_free_node_t *fn = memseg_chunk_fnode (hdr);
  fn->prev->next = fn->next;
  fn->next->prev = fn->prev;
}

#if !defined (NDEBUG)
/*
 * memseg_fl_verify () - every bin with a chunk is marked in nonempty_mask, and every chunk lies in the bin of its size
 *
 * Note: The mark of an empty bin may stay; one that is missing would hide the chunks of the bin.
 */
static void
memseg_fl_verify (const memseg_freelist_t * fl)
{
  for (uint32_t b = 0; b < MEMSEG_NUM_BINS; b++)
    {
      const memseg_free_node_t *head = &fl->bins[b];
      assert (head->next == head || (fl->nonempty_mask & (1U << b)) != 0);
      for (const memseg_free_node_t * fn = head->next; fn != head; fn = fn->next)
	{
	  const memseg_chunk_hdr_t *hdr = ((const memseg_chunk_hdr_t *) fn) - 1;
	  size_t sz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
	  assert (hdr != fl->dv && (hdr->size_and_flags & MEMSEG_FLAG_IN_USE) == 0 && memseg_size_to_bin (sz) == b);
	  assert (((const memseg_chunk_hdr_t *) ((const char *) hdr + sz))->prev_size == sz && fn->next->prev == fn);
	}
    }
}

#define MEMSEG_FL_VERIFY(fl)		memseg_fl_verify (fl)
#else
#define MEMSEG_FL_VERIFY(fl)
#endif

/*
 * memseg_fl_pop_fit () - take a free chunk of at least req_chunk_size bytes out of the bins, NULL when there is none
 *   first_bin(in): a chunk of this bin or a higher one goes before a smaller one that fits too
 *
 * Note: A caller that keeps what is left of the chunk as dv, which the next requests are cut from and their frees merge
 *       with, passes MEMSEG_DV_BIN: what is left of a smaller one is used up by the next request, and the requests after
 *       it would search the bins again and again. A higher bin would break the chunks that larger requests need.
 */
static inline memseg_chunk_hdr_t *
memseg_fl_pop_fit (memseg_freelist_t * fl, size_t req_chunk_size, uint32_t first_bin)
{
  uint32_t bin = memseg_size_to_bin (req_chunk_size);
  bool first = true;
  for (;;)
    {
      uint32_t avail = fl->nonempty_mask & (~0U << MAX (bin, first_bin));
      if (avail == 0)
	{
	  avail = fl->nonempty_mask & (~0U << bin);
	  if (avail == 0)
	    {
	      return NULL;
	    }
	}
      uint32_t b = (uint32_t) __builtin_ctz (avail);
      memseg_free_node_t *head = &fl->bins[b];
      memseg_free_node_t *cur = head->next;
      if (cur == head)
	{
	  fl->nonempty_mask &= ~(1U << b);
	  continue;
	}
      if (first && b == bin && b >= 16U)
	{
	  int scanned = 0;
	  while (cur != head && scanned < 16)
	    {
	      memseg_chunk_hdr_t *c = ((memseg_chunk_hdr_t *) cur) - 1;
	      if ((size_t) (c->size_and_flags & MEMSEG_SIZE_MASK) >= req_chunk_size)
		{
		  memseg_fl_remove (c);
		  return c;
		}
	      cur = cur->next;
	      scanned++;
	    }
	  first = false;
	  bin = b + 1U;
	  if (bin >= MEMSEG_NUM_BINS)
	    {
	      return NULL;
	    }
	  continue;
	}
      memseg_chunk_hdr_t *best = ((memseg_chunk_hdr_t *) cur) - 1;
      memseg_fl_remove (best);
      return best;
    }
}

static inline void
memseg_extent_init_chunks (memseg_freelist_t * fl, void *base, size_t size)
{
  assert (size >= MEMSEG_MIN_CHUNK_BYTES + sizeof (memseg_chunk_hdr_t));
  size_t usable = size - sizeof (memseg_chunk_hdr_t);	/* leave trailing 16B sentinel */
  memseg_chunk_hdr_t *first = (memseg_chunk_hdr_t *) base;
  first->prev_size = 0;
  first->size_and_flags = (uint64_t) usable;	/* free */

  memseg_chunk_hdr_t *sentinel = (memseg_chunk_hdr_t *) ((char *) base + usable);
  sentinel->prev_size = (uint64_t) usable;
  sentinel->size_and_flags = MEMSEG_FLAG_IN_USE | MEMSEG_FLAG_SENTINEL;

  if (fl->dv == NULL)
    {
      fl->dv = first;
    }
  else
    {
      memseg_fl_insert (fl, first);
    }
}

static inline void
memseg_fl_reinsert_extent (memseg_freelist_t * fl, void *base)
{
  memseg_chunk_hdr_t *first = (memseg_chunk_hdr_t *) base;
  if (fl->dv == NULL)
    {
      fl->dv = first;
    }
  else
    {
      memseg_fl_insert (fl, first);
    }
}

static inline memseg_chunk_hdr_t *
memseg_fl_alloc (memseg_freelist_t * fl, size_t req, size_t * taken)
{
  memseg_chunk_hdr_t *dv = fl->dv;
  if (dv != NULL)
    {
      size_t dsz = (size_t) (dv->size_and_flags & MEMSEG_SIZE_MASK);
      if (dsz >= req)
	{
	  size_t rem = dsz - req;
	  if (rem >= MEMSEG_MIN_CHUNK_BYTES)
	    {
	      memseg_chunk_hdr_t *nd = (memseg_chunk_hdr_t *) ((char *) dv + req);
	      nd->prev_size = (uint64_t) req;
	      nd->size_and_flags = (uint64_t) rem;
	      ((memseg_chunk_hdr_t *) ((char *) nd + rem))->prev_size = (uint64_t) rem;
	      dv->size_and_flags = (uint64_t) req | MEMSEG_FLAG_IN_USE;
	      fl->dv = nd;
	      *taken = req;
	    }
	  else
	    {
	      dv->size_and_flags = (uint64_t) dsz | MEMSEG_FLAG_IN_USE;
	      fl->dv = NULL;
	      *taken = dsz;
	    }
	  return dv;
	}
    }

  memseg_chunk_hdr_t *hdr = memseg_fl_pop_fit (fl, req, MEMSEG_DV_BIN);
  if (hdr == NULL)
    {
      return NULL;
    }
  size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
  size_t rem = csz - req;
  if (rem >= MEMSEG_MIN_CHUNK_BYTES)
    {
      memseg_chunk_hdr_t *split = (memseg_chunk_hdr_t *) ((char *) hdr + req);
      hdr->size_and_flags = (uint64_t) req | MEMSEG_FLAG_IN_USE;
      split->prev_size = (uint64_t) req;
      split->size_and_flags = (uint64_t) rem;
      ((memseg_chunk_hdr_t *) ((char *) split + rem))->prev_size = (uint64_t) rem;
      if (fl->dv != NULL)
	{
	  memseg_fl_insert (fl, fl->dv);
	}
      fl->dv = split;
      *taken = req;
    }
  else
    {
      hdr->size_and_flags = (uint64_t) csz | MEMSEG_FLAG_IN_USE;
      *taken = csz;
    }
  return hdr;
}

/*
 * memseg_fl_alloc_reuse () - memseg_fl_alloc () for a long-lived heap: a freed chunk goes before dv
 *
 * Note: Such a heap replaces its objects over and over. Cut from dv first, the new ones would use up memory that was never
 *       touched while the chunks of the old ones pile up in the bins. The end of the request does away with that elsewhere.
 */
static inline memseg_chunk_hdr_t *
memseg_fl_alloc_reuse (memseg_freelist_t * fl, size_t req, size_t * taken)
{
  memseg_chunk_hdr_t *hdr = (fl->nonempty_mask != 0) ? memseg_fl_pop_fit (fl, req, 0) : NULL;
  if (hdr == NULL)
    {
      return memseg_fl_alloc (fl, req, taken);
    }
  size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
  size_t rem = csz - req;
  if (rem >= MEMSEG_MIN_CHUNK_BYTES)
    {
      memseg_chunk_hdr_t *split = (memseg_chunk_hdr_t *) ((char *) hdr + req);
      split->prev_size = (uint64_t) req;
      split->size_and_flags = (uint64_t) rem;
      ((memseg_chunk_hdr_t *) ((char *) split + rem))->prev_size = (uint64_t) rem;
      memseg_fl_insert (fl, split);
      csz = req;
    }
  hdr->size_and_flags = (uint64_t) csz | MEMSEG_FLAG_IN_USE;
  *taken = csz;
  return hdr;
}

/*
 * Coalesce chunk into fl; returns true if the entire extent is now empty
 * (detected purely from boundary tags: prev_size == 0 and next is sentinel).
 * When returning true, the coalesced chunk is NOT inserted into fl or dv.
 */
static inline bool
memseg_chunk_release (memseg_freelist_t * fl, memseg_chunk_hdr_t * hdr)
{
  assert ((hdr->size_and_flags & MEMSEG_FLAG_IN_USE) != 0);
  size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
  assert (csz >= MEMSEG_MIN_CHUNK_BYTES);

#if !defined (NDEBUG)
  if (csz > sizeof (memseg_chunk_hdr_t) + sizeof (memseg_free_node_t))
    {
      memset ((char *) (hdr + 1) + sizeof (memseg_free_node_t), MEMSEG_POISON_BYTE,
	      csz - sizeof (memseg_chunk_hdr_t) - sizeof (memseg_free_node_t));
    }
#endif

  memseg_chunk_hdr_t *next = (memseg_chunk_hdr_t *) ((char *) hdr + csz);
  bool is_dv = false;
  /* a neighbor in use may be marked MEMSEG_FLAG_REMOTE by the thread that frees it now */
  if ((__atomic_load_n (&next->size_and_flags, __ATOMIC_RELAXED) & MEMSEG_FLAG_IN_USE) == 0)
    {
      size_t nsz = (size_t) (next->size_and_flags & MEMSEG_SIZE_MASK);
      if (next == fl->dv)
	{
	  is_dv = true;
	}
      else
	{
	  memseg_fl_remove (next);
	}
      csz += nsz;
      next = (memseg_chunk_hdr_t *) ((char *) hdr + csz);
    }

  if (hdr->prev_size > 0)
    {
      memseg_chunk_hdr_t *prev = (memseg_chunk_hdr_t *) ((char *) hdr - hdr->prev_size);
      if ((__atomic_load_n (&prev->size_and_flags, __ATOMIC_RELAXED) & MEMSEG_FLAG_IN_USE) == 0)
	{
	  size_t psz = (size_t) (prev->size_and_flags & MEMSEG_SIZE_MASK);
	  if (prev == fl->dv)
	    {
	      is_dv = true;
	    }
	  else
	    {
	      memseg_fl_remove (prev);
	    }
	  hdr = prev;
	  csz += psz;
	}
    }

  hdr->size_and_flags = (uint64_t) csz;	/* IN_USE = 0 */
  next->prev_size = (uint64_t) csz;

  if (hdr->prev_size == 0 && (next->size_and_flags & MEMSEG_FLAG_SENTINEL) != 0)
    {
      if (is_dv)
	{
	  fl->dv = NULL;
	}
      return true;
    }

  if (is_dv)
    {
      fl->dv = hdr;
    }
  else
    {
      memseg_fl_insert (fl, hdr);
    }
  return false;
}

/* ==========================================================================
 * Segment & Extent Lifecycle Helpers
 * ========================================================================== */

static void
workmem_heap_drop_spare_caches (workmem_heap_t * heap)
{
  if (heap == NULL)
    {
      return;
    }
  if (heap->spare_qctx != NULL)
    {
      memseg_boot_free (heap->spare_qctx);
      heap->spare_qctx = NULL;
    }
  if (heap->spare_acc != NULL)
    {
      workmem_account_unlink_and_free_parked (heap->spare_acc);
      heap->spare_acc = NULL;
    }
  while (heap->spare_meta != NULL)
    {
      memseg_extent_meta_t *m = heap->spare_meta;
      heap->spare_meta = m->next;
      memseg_boot_free (m);
    }
  heap->spare_meta_cnt = 0;
}

static inline memseg_extent_meta_t *
memseg_meta_alloc (workmem_heap_t * cache_heap)
{
  if (cache_heap != NULL && cache_heap->spare_meta != NULL)
    {
      memseg_extent_meta_t *m = cache_heap->spare_meta;
      cache_heap->spare_meta = m->next;
      cache_heap->spare_meta_cnt--;
      memset (m, 0, sizeof (memseg_extent_meta_t));
      return m;
    }
  return (memseg_extent_meta_t *) memseg_boot_calloc (sizeof (memseg_extent_meta_t));
}

static inline void
memseg_meta_free (workmem_heap_t * cache_heap, memseg_extent_meta_t * meta)
{
  if (cache_heap != NULL && cache_heap->spare_meta_cnt < 4U)
    {
      meta->next = cache_heap->spare_meta;
      cache_heap->spare_meta = meta;
      cache_heap->spare_meta_cnt++;
      return;
    }
  memseg_boot_free (meta);
}

static inline void
memseg_seg_unlink (memseg_segment_t * seg, memseg_segment_t ** list_head)
{
  if (seg->prev != NULL)
    {
      seg->prev->next = seg->next;
    }
  else
    {
      *list_head = seg->next;
    }
  if (seg->next != NULL)
    {
      seg->next->prev = seg->prev;
    }
  seg->prev = NULL;
  seg->next = NULL;
}

static inline uint32_t
memseg_decommit_bin_for (size_t seg_bytes)
{
  if (seg_bytes <= MEMSEG_MIN_SEG_BYTES)
    {
      return 0U;
    }
  unsigned int msb = 63U - (unsigned int) __builtin_clzll ((unsigned long long) seg_bytes);
  uint32_t bin = (msb >= 19U) ? (msb - 19U) : 0U;	/* 512 KiB = 1 << 19 */
  return (bin < MEMSEG_DECOMMIT_BINS) ? bin : (MEMSEG_DECOMMIT_BINS - 1U);
}

static uint64_t
workmem_decommit_max_segs (void)
{
  uint64_t max_segs = __atomic_load_n (&g_workmem_decommit_max_segs, __ATOMIC_RELAXED);
  if (__builtin_expect (max_segs != 0ULL, 1))
    {
      return max_segs;
    }
  uint64_t map_count = 65530ULL;
#if !defined (WINDOWS)
  int fd = open ("/proc/sys/vm/max_map_count", O_RDONLY);
  if (fd >= 0)
    {
      char buf[32];
      ssize_t n = read (fd, buf, sizeof (buf) - 1U);
      close (fd);
      if (n > 0)
	{
	  uint64_t v = 0ULL;
	  bool saw_digit = false;
	  for (ssize_t i = 0; i < n; i++)
	    {
	      if (buf[i] >= '0' && buf[i] <= '9')
		{
		  saw_digit = true;
		  if (v <= (UINT64_MAX - 9ULL) / 10ULL)
		    {
		      v = v * 10ULL + (uint64_t) (buf[i] - '0');
		    }
		}
	      else if (saw_digit)
		{
		  break;
		}
	    }
	  if (saw_digit && v >= 4ULL)
	    {
	      map_count = v;
	    }
	}
    }
#endif
  max_segs = map_count / 4ULL;
  if (max_segs == 0ULL)
    {
      max_segs = 1ULL;
    }
  __atomic_store_n (&g_workmem_decommit_max_segs, max_segs, __ATOMIC_RELAXED);
  return max_segs;
}

static uint64_t
workmem_decommit_max_va_bytes (void)
{
  size_t limit = workmem_limit_fast ();
  if (limit > 0U)
    {
      return (uint64_t) limit;
    }
  uint64_t phys = __atomic_load_n (&g_workmem_decommit_phys_bytes, __ATOMIC_RELAXED);
  if (__builtin_expect (phys != 0ULL, 1))
    {
      return phys;
    }
#if !defined (WINDOWS)
  long pages = sysconf (_SC_PHYS_PAGES);
  long psize = sysconf (_SC_PAGE_SIZE);
  if (pages > 0 && psize > 0)
    {
      phys = (uint64_t) pages *(uint64_t) psize;
    }
#endif
  if (phys == 0ULL)
    {
      phys = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    }
  __atomic_store_n (&g_workmem_decommit_phys_bytes, phys, __ATOMIC_RELAXED);
  return phys;
}

static MEMSEG_NOINLINE void
workmem_heap_park_decommitted (workmem_heap_t * heap, memseg_segment_t * seg, memseg_segment_t ** src_head)
{
  assert (seg->used_granules == 0 && seg->free_resident_granules == 0);
  memseg_seg_unlink (seg, src_head);
  /* Park in the explicit heap so trimming slot 1 from another slot keeps parked segments in slot 1; long-lived heaps park in the calling thread heap. */
  workmem_heap_t *pool = heap;
#if !defined (CS_MODE)
  if (pool == NULL || workmem_heap_is_long_lived (pool))
    {
      workmem_heap_t *cur = workmem_current_thread_heap ();
      if (cur != NULL)
	{
	  pool = cur;
	}
    }
#endif
  uint64_t max_segs = workmem_decommit_max_segs ();
  uint64_t max_va = workmem_decommit_max_va_bytes ();
  uint64_t cur_segs = __atomic_load_n (&g_workmem_decommit_seg_cnt.v, __ATOMIC_RELAXED);
  uint64_t cur_va = __atomic_load_n (&g_workmem_decommit_va_bytes.v, __ATOMIC_RELAXED);
  if (pool == NULL || cur_segs >= max_segs || (uint64_t) seg->size > max_va || cur_va > max_va - (uint64_t) seg->size)
    {
      memseg_side_table_clear_range (seg->base, seg->size);
      memseg_os_munmap (seg->raw_base, seg->raw_size);
      memseg_boot_free (seg);
      return;
    }
  uint32_t b = memseg_decommit_bin_for (seg->size);
  seg->next = pool->decommitted_bins[b];
  if (pool->decommitted_bins[b] != NULL)
    {
      pool->decommitted_bins[b]->prev = seg;
    }
  pool->decommitted_bins[b] = seg;
  pool->decommitted_nonempty_mask |= (1U << b);
  pool->decommitted_seg_cnt++;
  pool->decommitted_va_bytes += seg->size;
  __atomic_fetch_add (&g_workmem_decommit_seg_cnt.v, 1ULL, __ATOMIC_RELAXED);
  __atomic_fetch_add (&g_workmem_decommit_va_bytes.v, (uint64_t) seg->size, __ATOMIC_RELAXED);
}

static memseg_segment_t *
memseg_seg_pop_decommitted_from_heap (workmem_heap_t * cache_heap, size_t min_bytes, memseg_segment_t ** list_head)
{
  if (cache_heap == NULL || cache_heap->decommitted_nonempty_mask == 0U)
    {
      return NULL;
    }
  size_t need = MAX (min_bytes, MEMSEG_MIN_SEG_BYTES);
  uint32_t b = memseg_decommit_bin_for (need);
  uint32_t pick_b = b;
  memseg_segment_t *chosen = NULL;
  bool exact_floor = (b < MEMSEG_DECOMMIT_BINS - 1U) && (need == (MEMSEG_MIN_SEG_BYTES << b));
  if (!exact_floor && (cache_heap->decommitted_nonempty_mask & (1U << b)) != 0U)
    {
      int scanned = 0;
      for (memseg_segment_t * seg = cache_heap->decommitted_bins[b]; seg != NULL && scanned < 4;
	   seg = seg->next, scanned++)
	{
	  if (seg->size >= need)
	    {
	      chosen = seg;
	      break;
	    }
	}
      if (chosen == NULL)
	{
	  b++;
	  if (b >= MEMSEG_DECOMMIT_BINS)
	    {
	      return NULL;
	    }
	}
    }
  if (chosen == NULL)
    {
      uint32_t avail = cache_heap->decommitted_nonempty_mask & (~0U << b);
      if (avail == 0U)
	{
	  return NULL;
	}
      pick_b = (uint32_t) __builtin_ctz (avail);
      if (pick_b == MEMSEG_DECOMMIT_BINS - 1U)
	{
	  int scanned = 0;
	  for (memseg_segment_t * seg = cache_heap->decommitted_bins[pick_b]; seg != NULL && scanned < 4;
	       seg = seg->next, scanned++)
	    {
	      if (seg->size >= need)
		{
		  chosen = seg;
		  break;
		}
	    }
	}
      else
	{
	  chosen = cache_heap->decommitted_bins[pick_b];
	}
      if (chosen == NULL)
	{
	  return NULL;
	}
    }
  assert (chosen->used_granules == 0 && chosen->free_resident_granules == 0);
  memseg_seg_unlink (chosen, &cache_heap->decommitted_bins[pick_b]);
  if (cache_heap->decommitted_bins[pick_b] == NULL)
    {
      cache_heap->decommitted_nonempty_mask &= ~(1U << pick_b);
    }
  assert (cache_heap->decommitted_seg_cnt > 0U && cache_heap->decommitted_va_bytes >= chosen->size);
  cache_heap->decommitted_seg_cnt--;
  cache_heap->decommitted_va_bytes -= chosen->size;
  __atomic_fetch_sub (&g_workmem_decommit_seg_cnt.v, 1ULL, __ATOMIC_RELAXED);
  __atomic_fetch_sub (&g_workmem_decommit_va_bytes.v, (uint64_t) chosen->size, __ATOMIC_RELAXED);
  chosen->next = *list_head;
  if (*list_head != NULL)
    {
      (*list_head)->prev = chosen;
    }
  *list_head = chosen;
  return chosen;
}

static void
workmem_heap_destroy_all_decommitted (workmem_heap_t * heap)
{
  uint64_t freed_segs = (uint64_t) heap->decommitted_seg_cnt;
  uint64_t freed_va = (uint64_t) heap->decommitted_va_bytes;
  uint32_t mask = heap->decommitted_nonempty_mask;
  while (mask != 0U)
    {
      uint32_t b = (uint32_t) __builtin_ctz (mask);
      mask &= mask - 1U;
      memseg_segment_t *seg = heap->decommitted_bins[b];
      while (seg != NULL)
	{
	  memseg_segment_t *next = seg->next;
	  memseg_side_table_clear_range (seg->base, seg->size);
	  memseg_os_munmap (seg->raw_base, seg->raw_size);
	  memseg_boot_free (seg);
	  seg = next;
	}
      heap->decommitted_bins[b] = NULL;
    }
  heap->decommitted_nonempty_mask = 0U;
  heap->decommitted_seg_cnt = 0U;
  heap->decommitted_va_bytes = 0U;
  if (freed_segs > 0ULL)
    {
      __atomic_fetch_sub (&g_workmem_decommit_seg_cnt.v, freed_segs, __ATOMIC_RELAXED);
    }
  if (freed_va > 0ULL)
    {
      __atomic_fetch_sub (&g_workmem_decommit_va_bytes.v, freed_va, __ATOMIC_RELAXED);
    }
}

static void
workmem_heap_push_returned_segments (workmem_heap_t * dst_heap, memseg_segment_t ** src_head, size_t * src_freeable_p)
{
  memseg_segment_t *seg = *src_head;
  while (seg != NULL)
    {
      memseg_segment_t *next = seg->next;
      if (seg->used_granules == 0 && seg->free_resident_granules > 0)
	{
	  size_t rbytes = (size_t) seg->free_resident_granules << MEMSEG_GRANULE_SHIFT;
	  assert (*src_freeable_p >= rbytes);
	  *src_freeable_p -= rbytes;
	  memseg_seg_unlink (seg, src_head);
	  /* Charge returned_freeable_bytes before publishing seg so drain never underflows the counter. */
	  __atomic_fetch_add (&dst_heap->returned_freeable_bytes, rbytes, __ATOMIC_RELAXED);
	  memseg_segment_t *old_head = __atomic_load_n (&dst_heap->returned_segs_head, __ATOMIC_RELAXED);
	  do
	    {
	      seg->next = old_head;
	    }
	  while (!__atomic_compare_exchange_n (&dst_heap->returned_segs_head, &old_head, seg, 1, __ATOMIC_RELEASE,
					       __ATOMIC_RELAXED));
	}
      seg = next;
    }
}

static void
workmem_heap_drain_returned_segments (workmem_heap_t * heap)
{
  if (__builtin_expect (heap == NULL || __atomic_load_n (&heap->returned_segs_head, __ATOMIC_RELAXED) == NULL, 1))
    {
      return;
    }
  memseg_segment_t *seg = __atomic_exchange_n (&heap->returned_segs_head, NULL, __ATOMIC_ACQ_REL);
  size_t drained_bytes = 0;
  while (seg != NULL)
    {
      memseg_segment_t *next = seg->next;
      assert (seg->used_granules == 0 && seg->free_resident_granules > 0);
      size_t rbytes = (size_t) seg->free_resident_granules << MEMSEG_GRANULE_SHIFT;
      seg->prev = NULL;
      seg->next = heap->segments_head;
      if (heap->segments_head != NULL)
	{
	  heap->segments_head->prev = seg;
	}
      heap->segments_head = seg;
      heap->freeable_bytes += rbytes;
      drained_bytes += rbytes;
      seg = next;
    }
  if (drained_bytes > 0)
    {
      __atomic_fetch_sub (&heap->returned_freeable_bytes, drained_bytes, __ATOMIC_RELAXED);
    }
}

static memseg_segment_t *
memseg_seg_pop_from_heap (workmem_heap_t * cache_heap, size_t min_bytes, memseg_segment_t ** list_head,
			  size_t * freeable_bytes_p)
{
  workmem_heap_drain_returned_segments (cache_heap);
  if (cache_heap->segments_head != NULL && !workmem_under_pressure_fast ()
      && cache_heap->seen_reclaim_epoch == memseg_get_reclaim_epoch ())
    {
      size_t ideal_sz = MAX (min_bytes, MEMSEG_MIN_SEG_BYTES);
      memseg_segment_t *best = NULL;
      uint32_t scanned = 0U;
      for (memseg_segment_t * seg = cache_heap->segments_head; seg != NULL && scanned < MEMSEG_POOL_SCAN_MAX;
	   seg = seg->next, scanned++)
	{
	  if (seg->used_granules != 0 || seg->free_resident_granules == 0 || seg->size < min_bytes)
	    {
	      continue;
	    }
	  if (best == NULL || seg->size < best->size
	      || (seg->size == best->size && seg->free_resident_granules > best->free_resident_granules))
	    {
	      best = seg;
	      if (seg->size == ideal_sz && seg->free_resident_granules == seg->total_granules)
		{
		  break;
		}
	    }
	}
      if (best != NULL)
	{
	  memseg_seg_unlink (best, &cache_heap->segments_head);
	  size_t rbytes = (size_t) best->free_resident_granules << MEMSEG_GRANULE_SHIFT;
	  assert (cache_heap->freeable_bytes >= rbytes);
	  cache_heap->freeable_bytes -= rbytes;
	  *freeable_bytes_p += rbytes;
	  best->next = *list_head;
	  if (*list_head != NULL)
	    {
	      (*list_head)->prev = best;
	    }
	  *list_head = best;
	  return best;
	}
    }
  return memseg_seg_pop_decommitted_from_heap (cache_heap, min_bytes, list_head);
}

static memseg_segment_t *
memseg_seg_create (size_t seg_bytes, memseg_segment_t ** list_head)
{
  seg_bytes = memseg_align_up (seg_bytes, MEMSEG_GRANULE_SIZE);

  uint32_t ngran = (uint32_t) (seg_bytes >> MEMSEG_GRANULE_SHIFT);
  void *raw_base = NULL;
  size_t raw_size = 0;
  void *base = memseg_os_mmap_aligned (seg_bytes, &raw_base, &raw_size);
  if (base == NULL)
    {
      return NULL;
    }

  memseg_segment_t *seg = (memseg_segment_t *) memseg_boot_alloc (sizeof (memseg_segment_t) + ngran);
  if (seg == NULL)
    {
      memseg_os_munmap (raw_base, raw_size);
      return NULL;
    }

  seg->base = base;
  seg->raw_base = raw_base;
  seg->size = seg_bytes;
  seg->raw_size = raw_size;
  seg->total_granules = ngran;
  seg->used_granules = 0;
  seg->free_resident_granules = 0;
  memset (seg->granule_state, MEMSEG_GRAN_DECOMMITTED, ngran);

  seg->prev = NULL;
  seg->next = *list_head;
  if (*list_head != NULL)
    {
      (*list_head)->prev = seg;
    }
  *list_head = seg;
  return seg;
}

static void
memseg_seg_destroy (memseg_segment_t * seg, memseg_segment_t ** list_head, size_t * freeable_bytes_p, size_t stripe)
{
  if (seg->free_resident_granules > 0)
    {
      size_t rbytes = (size_t) seg->free_resident_granules << MEMSEG_GRANULE_SHIFT;
      assert (*freeable_bytes_p >= rbytes);
      *freeable_bytes_p -= rbytes;
      workmem_add_freeable (-((int64_t) rbytes), stripe);
      seg->free_resident_granules = 0;
    }
  if (seg->prev != NULL)
    {
      seg->prev->next = seg->next;
    }
  else
    {
      *list_head = seg->next;
    }
  if (seg->next != NULL)
    {
      seg->next->prev = seg->prev;
    }
  memseg_side_table_clear_range (seg->base, seg->size);
  memseg_os_munmap (seg->raw_base, seg->raw_size);
  memseg_boot_free (seg);
}

/*
 * memseg_seg_decommit_runs () - give free granules of a segment back to the OS until the owner keeps about target_cap
 *
 * Of a run that is longer than what is to go back only the end goes: the next extent is taken from the front. No piece
 * is smaller than MEMSEG_DECOMMIT_MIN_GRAN, so up to that much more than asked for may go. force_all: all of them.
 */
static void
memseg_seg_decommit_runs (memseg_segment_t * seg, size_t * freeable_bytes_p, size_t target_cap, bool force_all,
			  size_t stripe)
{
  uint32_t min_run = force_all ? 1U : MEMSEG_DECOMMIT_MIN_GRAN;
  uint32_t end = seg->total_granules;
  while (seg->free_resident_granules > 0 && end > 0 && (force_all || *freeable_bytes_p > target_cap))
    {
      if (seg->granule_state[end - 1U] != MEMSEG_GRAN_FREE_RESIDENT)
	{
	  end--;
	  continue;
	}
      uint32_t start = end;
      while (start > 0 && seg->granule_state[start - 1U] == MEMSEG_GRAN_FREE_RESIDENT)
	{
	  start--;
	}
      uint32_t run_len = end - start;
      if (!force_all)
	{
	  size_t excess = memseg_align_up (*freeable_bytes_p - target_cap, MEMSEG_GRANULE_SIZE) >> MEMSEG_GRANULE_SHIFT;
	  run_len = (uint32_t) MIN ((size_t) run_len, MAX (excess, (size_t) min_run));
	}
      if (run_len >= min_run)
	{
	  uint32_t off = end - run_len;
	  size_t bytes = (size_t) run_len << MEMSEG_GRANULE_SHIFT;
	  memseg_os_decommit ((char *) seg->base + ((size_t) off << MEMSEG_GRANULE_SHIFT), bytes);
	  memset (&seg->granule_state[off], MEMSEG_GRAN_DECOMMITTED, run_len);
	  seg->free_resident_granules -= run_len;
	  assert (*freeable_bytes_p >= bytes);
	  *freeable_bytes_p -= bytes;
	  workmem_add_freeable (-((int64_t) bytes), stripe);
	}
      end = start;
    }
}

/*
 * memseg_trim_segments () - give free memory back to the OS until the owner keeps about cap (force_all: keep nothing)
 *
 * During requests allow_munmap is false: wholly free segments are decommitted with MADV_DONTNEED and parked in
 * decommit_pool (avoiding mmap_lock write contention). Thread exit and idle cleanup pass allow_munmap = true.
 */
static void
memseg_trim_segments (memseg_segment_t ** seg_head, size_t * freeable_bytes_p, size_t cap, bool force_all,
		      size_t stripe, workmem_heap_t * decommit_pool, bool allow_munmap)
{
  memseg_segment_t *seg = *seg_head;
  while (seg != NULL && (force_all || *freeable_bytes_p > cap))
    {
      memseg_segment_t *next = seg->next;
      bool whole_empty = (seg->used_granules == 0)
	&& (force_all || cap == 0 || seg != *seg_head || seg->next != NULL)
	&& (force_all || ((size_t) seg->free_resident_granules << MEMSEG_GRANULE_SHIFT)
	    <= *freeable_bytes_p - cap + ((size_t) MEMSEG_DECOMMIT_MIN_GRAN << MEMSEG_GRANULE_SHIFT));
      if (whole_empty && allow_munmap)
	{
	  memseg_seg_destroy (seg, seg_head, freeable_bytes_p, stripe);
	}
      else
	{
	  memseg_seg_decommit_runs (seg, freeable_bytes_p, cap, force_all || whole_empty, stripe);
	  if (seg->used_granules == 0 && seg->free_resident_granules == 0)
	    {
	      if (allow_munmap)
		{
		  memseg_seg_destroy (seg, seg_head, freeable_bytes_p, stripe);
		}
	      else if (decommit_pool != NULL)
		{
		  workmem_heap_park_decommitted (decommit_pool, seg, seg_head);
		}
	    }
	}
      seg = next;
    }
}

static void
workmem_heap_splice_empty_segments (workmem_heap_t * cur_heap, memseg_segment_t ** src_head, size_t * src_freeable_p,
				    bool force_os)
{
  bool release = force_os || cur_heap == NULL || workmem_under_pressure_fast ()
    || cur_heap->seen_reclaim_epoch != memseg_get_reclaim_epoch ();
  size_t stripe = workmem_heap_stripe (cur_heap);
  memseg_segment_t *seg = *src_head;
  while (seg != NULL)
    {
      memseg_segment_t *next = seg->next;
      if (seg->used_granules == 0)
	{
	  if (cur_heap == NULL)
	    {
	      memseg_seg_destroy (seg, src_head, src_freeable_p, stripe);
	    }
	  else if (release)
	    {
	      if (seg->free_resident_granules > 0)
		{
		  memseg_seg_decommit_runs (seg, src_freeable_p, 0, true, stripe);
		}
	      workmem_heap_park_decommitted (cur_heap, seg, src_head);
	    }
	  else if (seg->free_resident_granules == 0)
	    {
	      workmem_heap_park_decommitted (cur_heap, seg, src_head);
	    }
	  else
	    {
	      size_t rbytes = (size_t) seg->free_resident_granules << MEMSEG_GRANULE_SHIFT;
	      assert (*src_freeable_p >= rbytes);
	      *src_freeable_p -= rbytes;
	      memseg_seg_unlink (seg, src_head);
	      seg->next = cur_heap->segments_head;
	      if (cur_heap->segments_head != NULL)
		{
		  cur_heap->segments_head->prev = seg;
		}
	      cur_heap->segments_head = seg;
	      cur_heap->freeable_bytes += rbytes;
	    }
	}
      seg = next;
    }
}

/*
 * memseg_trim_after_free () - give back what an owner has free over cap; near the limit all, when it is over 1 MiB
 */
static inline void
memseg_trim_after_free (memseg_segment_t ** seg_head, size_t * freeable_bytes_p, size_t cap, size_t stripe,
			workmem_heap_t * decommit_pool)
{
  if (*freeable_bytes_p > WORKMEM_GIVE_BACK_BYTES && workmem_is_near_limit (0))
    {
      memseg_trim_segments (seg_head, freeable_bytes_p, 0, true, stripe, decommit_pool, false);
    }
  else if (*freeable_bytes_p > cap)
    {
      memseg_trim_segments (seg_head, freeable_bytes_p, cap, false, stripe, decommit_pool, false);
    }
}

static memseg_extent_meta_t *
memseg_carve_extent (size_t ext_bytes, memseg_segment_t ** seg_head, size_t * next_seg_bytes_p,
		     size_t * freeable_bytes_p, size_t * untunable_bytes_p, workmem_query_account_t * account,
		     workmem_heap_t * cache_heap, uint32_t heap_kind, uint32_t gap_off = 0, uint32_t gap_cnt = 0)
{
  assert (gap_cnt == 0 || heap_kind == MEMSEG_KIND_WORKBUF);
  ext_bytes = memseg_align_up (ext_bytes, MEMSEG_GRANULE_SIZE);
  uint32_t need = (uint32_t) (ext_bytes >> MEMSEG_GRANULE_SHIFT);

  memseg_segment_t *chosen_seg = NULL;
  uint32_t chosen_off = 0;

  for (memseg_segment_t * seg = *seg_head; seg != NULL; seg = seg->next)
    {
      if (seg->total_granules - seg->used_granules < need)
	{
	  continue;
	}
      /* look at a place from its far end: a used granule rules out every place up to it at once */
      for (uint32_t off = 0; off + need <= seg->total_granules;)
	{
	  uint32_t i = off + need;
	  while (i > off && seg->granule_state[i - 1U] != MEMSEG_GRAN_USED)
	    {
	      i--;
	    }
	  if (i == off)
	    {
	      chosen_seg = seg;
	      chosen_off = off;
	      break;
	    }
	  off = i;
	}
      if (chosen_seg != NULL)
	{
	  break;
	}
    }

  if (chosen_seg == NULL)
    {
      if (cache_heap != NULL)
	{
	  if (seg_head != &cache_heap->segments_head)
	    {
	      chosen_seg = memseg_seg_pop_from_heap (cache_heap, ext_bytes, seg_head, freeable_bytes_p);
	    }
	  else
	    {
	      chosen_seg = memseg_seg_pop_decommitted_from_heap (cache_heap, ext_bytes, seg_head);
	    }
	}
      if (chosen_seg == NULL)
	{
	  size_t step = MAX (*next_seg_bytes_p, ext_bytes);
	  size_t seg_sz = MAX (step, MEMSEG_MIN_SEG_BYTES);
	  chosen_seg = memseg_seg_create (seg_sz, seg_head);
	  if (chosen_seg == NULL)
	    {
	      return NULL;
	    }
	  *next_seg_bytes_p = memseg_next_seg_step (step);
	}
      chosen_off = 0;
    }

  memseg_extent_meta_t *meta = memseg_meta_alloc (cache_heap);
  if (meta == NULL)
    {
      return NULL;
    }

  void *ext_base = (char *) chosen_seg->base + ((size_t) chosen_off << MEMSEG_GRANULE_SHIFT);
  if (!memseg_side_table_set_range (ext_base, ext_bytes, meta))
    {
      memseg_meta_free (cache_heap, meta);
      return NULL;
    }

  uint32_t reused_resident = 0;
  uint32_t resident_in_gap = 0;
  for (uint32_t i = 0; i < need; i++)
    {
      if (chosen_seg->granule_state[chosen_off + i] == MEMSEG_GRAN_FREE_RESIDENT)
	{
	  reused_resident++;
	  resident_in_gap += (i - gap_off < gap_cnt) ? 1 : 0;
	}
      chosen_seg->granule_state[chosen_off + i] = MEMSEG_GRAN_USED;
    }
  if (resident_in_gap > 0)
    {
      /* the gap is not counted, so it holds no memory */
      memseg_os_decommit ((char *) ext_base + ((size_t) gap_off << MEMSEG_GRANULE_SHIFT),
			  (size_t) gap_cnt << MEMSEG_GRANULE_SHIFT);
    }
  chosen_seg->used_granules += need;
  chosen_seg->free_resident_granules -= reused_resident;

  size_t stripe = workmem_heap_stripe (cache_heap);
  if (reused_resident > 0)
    {
      size_t rbytes = (size_t) reused_resident << MEMSEG_GRANULE_SHIFT;
      assert (*freeable_bytes_p >= rbytes);
      *freeable_bytes_p -= rbytes;
      workmem_add_freeable (-((int64_t) rbytes), stripe);
    }

  if (heap_kind == MEMSEG_KIND_QUERY_CTX)
    {
      workmem_add_qctx ((int64_t) ext_bytes, stripe);
    }
  else if (heap_kind == MEMSEG_KIND_WORKBUF)
    {
      workmem_add_workbuf ((int64_t) (need - gap_cnt) << MEMSEG_GRANULE_SHIFT, stripe);
    }
  uint32_t new_granules = (need - gap_cnt) - (reused_resident - resident_in_gap);
  if (new_granules == 0)
    {
      workmem_forget_growth ();
    }
  else if (heap_kind == MEMSEG_KIND_WORKBUF)
    {
      /* counted by its work area, which does not know what is new */
      workmem_check_growth_fast (cache_heap->account, (size_t) new_granules << MEMSEG_GRANULE_SHIFT);
    }
  if (untunable_bytes_p != NULL)
    {
      *untunable_bytes_p += ext_bytes;
      workmem_add_untunable (account, (int64_t) ext_bytes, stripe);
      /* Reusing already-resident granules leaves total (untunable + tunable + freeable) unchanged. */
      if (reused_resident < need || workmem_under_pressure_fast ())
	{
	  workmem_check_growth_fast (account, (size_t) (need - reused_resident) << MEMSEG_GRANULE_SHIFT);
	}
    }

  meta->heap_kind = heap_kind;
  meta->base = ext_base;
  meta->size = ext_bytes;
  meta->segment = chosen_seg;
  meta->seg_granule_offset = chosen_off;
  meta->gap_granule_offset = gap_off;
  meta->gap_granules = gap_cnt;
  return meta;
}

static void
memseg_return_extent (memseg_extent_meta_t * meta, memseg_extent_meta_t ** ext_head,
		      memseg_segment_t ** seg_head, size_t * freeable_bytes_p,
		      size_t * untunable_bytes_p, workmem_query_account_t * account,
		      size_t retain_cap, bool force_os_release, workmem_heap_t * cache_heap, bool allow_munmap)
{
  if (meta->prev != NULL)
    {
      meta->prev->next = meta->next;
    }
  else
    {
      *ext_head = meta->next;
    }
  if (meta->next != NULL)
    {
      meta->next->prev = meta->prev;
    }

  memseg_side_table_clear_range (meta->base, meta->size);

  memseg_segment_t *seg = meta->segment;
  uint32_t off = meta->seg_granule_offset;
  size_t ext_bytes = meta->size;
  uint32_t cnt = (uint32_t) (ext_bytes >> MEMSEG_GRANULE_SHIFT);
  uint32_t heap_kind = (meta->qctx_shard != NULL) ? MEMSEG_KIND_QUERY_CTX : meta->heap_kind;
  uint32_t gap_off = off + meta->gap_granule_offset;
  uint32_t gap_cnt = meta->gap_granules;
  size_t held_bytes = ext_bytes - ((size_t) gap_cnt << MEMSEG_GRANULE_SHIFT);
  memseg_meta_free (cache_heap, meta);

  size_t stripe = workmem_heap_stripe (cache_heap);
  if (heap_kind == MEMSEG_KIND_QUERY_CTX)
    {
      workmem_add_qctx (-((int64_t) ext_bytes), stripe);
    }
  else if (heap_kind == MEMSEG_KIND_WORKBUF)
    {
      workmem_add_workbuf (-((int64_t) held_bytes), stripe);
    }
  if (untunable_bytes_p != NULL)
    {
      assert (*untunable_bytes_p >= ext_bytes);
      *untunable_bytes_p -= ext_bytes;
      workmem_add_untunable (account, -((int64_t) ext_bytes), stripe);
    }

  bool pressure = force_os_release || workmem_under_pressure_fast ();
  seg->used_granules -= cnt;

  if (pressure)
    {
      memset (&seg->granule_state[off], MEMSEG_GRAN_DECOMMITTED, cnt);
      if (seg->used_granules == 0 && (allow_munmap || cache_heap == NULL))
	{
	  memseg_seg_destroy (seg, seg_head, freeable_bytes_p, stripe);
	}
      else
	{
	  memseg_os_decommit ((char *) seg->base + ((size_t) off << MEMSEG_GRANULE_SHIFT), ext_bytes);
	  if (seg->used_granules == 0)
	    {
	      if (seg->free_resident_granules > 0)
		{
		  memseg_seg_decommit_runs (seg, freeable_bytes_p, 0, true, stripe);
		}
	      workmem_heap_park_decommitted (cache_heap, seg, seg_head);
	    }
	}
      if (untunable_bytes_p != NULL)
	{
	  workmem_check_pressure_fast ();
	}
      return;
    }

  memset (&seg->granule_state[off], MEMSEG_GRAN_FREE_RESIDENT, cnt);
  if (gap_cnt > 0)
    {
      memset (&seg->granule_state[gap_off], MEMSEG_GRAN_DECOMMITTED, gap_cnt);
    }
  seg->free_resident_granules += cnt - gap_cnt;
  *freeable_bytes_p += held_bytes;
  workmem_add_freeable ((int64_t) held_bytes, stripe);

  if (*freeable_bytes_p > retain_cap || (*freeable_bytes_p > WORKMEM_GIVE_BACK_BYTES && workmem_is_near_limit (0)))
    {
      memseg_trim_after_free (seg_head, freeable_bytes_p, retain_cap, stripe, cache_heap);
    }
}

static inline void
workmem_heap_sync_first_ext (workmem_heap_t * heap)
{
  memseg_extent_meta_t *first = heap->extents_head;
  if (first != NULL)
    {
      heap->first_ext_lo = (char *) first->base + sizeof (memseg_chunk_hdr_t);
      heap->first_ext_span = first->size - 2 * sizeof (memseg_chunk_hdr_t);
    }
  else
    {
      heap->first_ext_lo = NULL;
      heap->first_ext_span = 0;
    }
}

/* whether the whole extent is one free chunk, read from its boundary tag */
static inline bool
memseg_extent_is_empty (const memseg_extent_meta_t * meta)
{
  return ((const memseg_chunk_hdr_t *) meta->base)->size_and_flags == meta->size - sizeof (memseg_chunk_hdr_t);
}

/*
 * memseg_collect_empty_extents () - take the extents without a block in use out of a heap or a shard; their memory is free
 *				    then for a block of any size, or to be given back
 */
static void
memseg_collect_empty_extents (memseg_extent_meta_t ** ext_head, memseg_freelist_t * fl, memseg_segment_t ** seg_head,
			      size_t * freeable_bytes_p, size_t * untunable_bytes_p, workmem_query_account_t * account,
			      workmem_heap_t * cache_heap)
{
  memseg_extent_meta_t *next;
  for (memseg_extent_meta_t * meta = *ext_head; meta != NULL; meta = next)
    {
      next = meta->next;
      memseg_chunk_hdr_t *first = (memseg_chunk_hdr_t *) meta->base;
      if (meta->size == MEMSEG_MIN_EXTENT_BYTES || !memseg_extent_is_empty (meta))
	{
	  continue;
	}
      if (fl->dv == first)
	{
	  fl->dv = NULL;
	}
      else
	{
	  memseg_fl_remove (first);
	}
      memseg_return_extent (meta, ext_head, seg_head, freeable_bytes_p, untunable_bytes_p, account, SIZE_MAX, false,
			    cache_heap, false);
    }
}

static void
workmem_heap_collect_empty_extents (workmem_heap_t * heap)
{
  memseg_collect_empty_extents (&heap->extents_head, &heap->fl, &heap->segments_head, &heap->freeable_bytes,
				&heap->untunable_bytes, heap->account, heap);
  workmem_heap_sync_first_ext (heap);
  if (workmem_heap_is_long_lived (heap))
    {
      heap->empty_extent = NULL;
    }
}

/*
 * workmem_give_back_before_growth () - near the limit, give back what the thread has free before it takes new memory
 *   heap(in): the heap of the thread, or NULL
 *   shard(in): the query context shard that is to grow, or NULL when the heap is
 */
static void
workmem_give_back_before_growth (workmem_heap_t * heap, workmem_qctx_shard_t * shard, size_t size)
{
  if (heap != NULL && shard == NULL && workmem_heap_is_long_lived (heap))
    {
      /* the size of the segments starts again at the end of a request; here it follows what the heap holds */
      heap->next_seg_bytes = MIN (heap->next_seg_bytes, MAX (heap->untunable_bytes, MEMSEG_MIN_SEG_BYTES));
    }
  if (__builtin_expect (workmem_limit_fast () == 0, 1))
    {
      return;
    }
  bool collect_shard = shard != NULL && shard->mapped_bytes > WORKMEM_COLLECT_FROM_BYTES;
  bool collect_heap = heap != NULL && shard == NULL && heap->untunable_bytes > WORKMEM_COLLECT_FROM_BYTES;
  size_t heap_freeable = (heap != NULL)
    ? (heap->freeable_bytes + __atomic_load_n (&heap->returned_freeable_bytes, __ATOMIC_RELAXED)) : 0;
  if (!(collect_shard || collect_heap || (shard != NULL && shard->freeable_bytes > WORKMEM_GIVE_BACK_BYTES)
	|| heap_freeable > WORKMEM_GIVE_BACK_BYTES) || !workmem_is_near_limit (size))
    {
      return;
    }

  if (heap != NULL)
    {
      workmem_heap_drain_returned_segments (heap);
    }
  size_t stripe = workmem_heap_stripe (heap);
  if (collect_shard)
    {
      memseg_collect_empty_extents (&shard->extents_head, &shard->fl, &shard->segments_head, &shard->freeable_bytes,
				    &shard->mapped_bytes, shard->qctx->account, heap);
      shard->empty_extent = NULL;
    }
  if (collect_heap)
    {
      workmem_heap_collect_empty_extents (heap);
    }
  if (shard != NULL)
    {
      memseg_trim_segments (&shard->segments_head, &shard->freeable_bytes, WORKMEM_GIVE_BACK_BYTES, false, stripe,
			    heap, false);
    }
  if (heap != NULL)
    {
      memseg_trim_segments (&heap->segments_head, &heap->freeable_bytes, WORKMEM_GIVE_BACK_BYTES, false, stripe,
			    heap, false);
    }
}

/*
 * memseg_alloc_large () - a block of more than about 1 MiB: an extent of its own, taken from the segments like any other
 *   return: the block, or NULL with an error set (no memory, or refused for work_memory_limit)
 *   heap(in): the thread heap that is to own it, or the heap of the thread when shard is given
 *   shard(in): the query context shard that is to own it, or NULL
 */
static void *
memseg_alloc_large (workmem_heap_t * heap, workmem_qctx_shard_t * shard, size_t size)
{
  if (size > MEMSEG_MAX_ALLOC_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  workmem_query_account_t *account = (shard != NULL) ? shard->qctx->account : heap->account;
  memseg_extent_meta_t **large_head = (shard != NULL) ? &shard->large_head : &heap->large_head;
  memseg_segment_t **seg_head = (shard != NULL) ? &shard->segments_head : &heap->segments_head;
  size_t *freeable_bytes_p = (shard != NULL) ? &shard->freeable_bytes : &heap->freeable_bytes;
  size_t *untunable_bytes_p = (shard != NULL) ? &shard->mapped_bytes : &heap->untunable_bytes;
  workmem_give_back_before_growth (heap, shard, size);
  memseg_extent_meta_t *meta =
    memseg_carve_extent (size, seg_head, (shard != NULL) ? &shard->next_seg_bytes : &heap->next_seg_bytes,
			 freeable_bytes_p, untunable_bytes_p, account, heap,
			 (shard != NULL) ? MEMSEG_KIND_QUERY_CTX : MEMSEG_KIND_THREAD_LOCAL);
  if (meta == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  meta->heap_kind = MEMSEG_KIND_LARGE;
#if !defined (NDEBUG)
  meta->owner_tid = (shard != NULL) ? shard->owner_tid : heap->owner_tid;
#endif
  meta->owner_heap = (shard != NULL) ? NULL : heap;
  meta->qctx_shard = shard;
  meta->prev = NULL;
  meta->next = *large_head;
  if (*large_head != NULL)
    {
      (*large_head)->prev = meta;
    }
  *large_head = meta;

  if (__builtin_expect (workmem_must_refuse (account), 0))
    {
      /* to the OS at once: the granules were not touched, and the server is over its limit */
      memseg_return_extent (meta, large_head, seg_head, freeable_bytes_p, untunable_bytes_p, account, 0, true, heap,
			    false);
      workmem_set_limit_error (ARG_FILE_LINE, size);
      return NULL;
    }
  if (shard != NULL)
    {
      shard->local_live_chunks++;
      shard->local_live_bytes += meta->size;
    }
  else
    {
      heap->live_chunks++;
      heap->live_bytes += meta->size;
    }
  return meta->base;
}

/*
 * memseg_free_large () - give the extent of a large block back to its segment, on the thread that owns it
 *   heap(in): the thread heap that owns it, or the heap of the thread (or NULL) for one of a query context
 *   release(in): give the memory to the OS too: the thread will not allocate from there again
 *
 * Note: The granules stay resident for the next block, large or not; the end of the request gives back what is over
 *       WORKMEM_RETAIN_CAP. Near the limit that is done here, and over it nothing is kept.
 *       A long-lived heap has no such end and gives back here what it does not retain. It retains more once it has freed a
 *       block of that size: one large value goes back, and values that come one after another do not fault in each time.
 */
static void
memseg_free_large (memseg_extent_meta_t * meta, workmem_heap_t * heap, bool release)
{
  workmem_qctx_shard_t *shard = meta->qctx_shard;
  workmem_query_account_t *account = (shard != NULL) ? shard->qctx->account : heap->account;
  memseg_segment_t **seg_head = (shard != NULL) ? &shard->segments_head : &heap->segments_head;
  size_t *freeable_bytes_p = (shard != NULL) ? &shard->freeable_bytes : &heap->freeable_bytes;

  if (shard != NULL)
    {
      assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= meta->size);
      shard->local_live_chunks--;
      shard->local_live_bytes -= meta->size;
    }
  else
    {
      assert (heap->live_chunks > 0 && heap->live_bytes >= meta->size);
      heap->live_chunks--;
      heap->live_bytes -= meta->size;
    }

  size_t cap = SIZE_MAX;
  if (shard == NULL && workmem_heap_is_long_lived (heap))
    {
      cap = heap->retain_bytes;
      heap->retain_bytes = MAX (cap, MIN (meta->size * 2U, WORKMEM_LONG_RETAIN_MAX));
    }

  release = release || workmem_under_pressure_fast ();
#if !defined (NDEBUG)
  if (!release)
    {
      memset (meta->base, MEMSEG_POISON_BYTE, meta->size);
    }
#endif
  workmem_heap_t *pool_heap = heap;
#if !defined (CS_MODE)
  if (pool_heap == NULL)
    {
      pool_heap = workmem_current_thread_heap ();
    }
#endif
  memseg_return_extent (meta, (shard != NULL) ? &shard->large_head : &heap->large_head, seg_head, freeable_bytes_p,
			(shard != NULL) ? &shard->mapped_bytes : &heap->untunable_bytes, account, SIZE_MAX, release,
			pool_heap, false);
  if (release)
    {
      memseg_trim_segments (seg_head, freeable_bytes_p, 0, true, workmem_heap_stripe (pool_heap), pool_heap, false);
    }
  else
    {
      memseg_trim_after_free (seg_head, freeable_bytes_p, cap, workmem_heap_stripe (pool_heap), pool_heap);
    }
}

/* ==========================================================================
 * Thread-Local Runtime Heap Lifecycle
 * ========================================================================== */

static inline void
workmem_heap_check_reclaim (workmem_heap_t * heap)
{
  uint64_t cur_epoch = memseg_get_reclaim_epoch ();
  if (__builtin_expect (heap->seen_reclaim_epoch != cur_epoch, 0))
    {
      __atomic_store_n (&heap->seen_reclaim_epoch, cur_epoch, __ATOMIC_RELAXED);
      heap->release_base_bytes = 0;
      workmem_qctx_shard_t *shard = heap->last_shard;
      if (shard != NULL && shard->freeable_bytes > 0 && shard->owner_tid == heap->heap_tid)
	{
	  memseg_trim_segments (&shard->segments_head, &shard->freeable_bytes, 0, true, (size_t) heap->stripe, heap,
				false);
	}
      if (heap->freeable_bytes > 0)
	{
	  memseg_trim_segments (&heap->segments_head, &heap->freeable_bytes, 0, true, (size_t) heap->stripe, heap,
				false);
	}
    }
}

static inline void
workmem_heap_bind_owner_if_needed (workmem_heap_t * heap)
{
#if !defined (NDEBUG)
  if (__builtin_expect (heap->owner_tid == 0, 0))
    {
      heap->owner_tid = memseg_self_tid ();
      if (heap->extents_head != NULL && heap->extents_head->owner_tid == 0)
	{
	  heap->extents_head->owner_tid = heap->owner_tid;
	}
    }
  else
    {
      assert (heap->owner_tid == memseg_self_tid ());
    }
#else
  (void) heap;
#endif
}

UINTPTR
workmem_heap_create (void)
{
#if !defined (NDEBUG)
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      return MEMSEG_SYS_MALLOC_ID;
    }
#endif
  workmem_heap_t *heap = (workmem_heap_t *) memseg_boot_calloc (sizeof (workmem_heap_t));
  if (heap == NULL)
    {
      return 0;
    }
  uint64_t heap_seq = __atomic_fetch_add (&g_next_heap_id, 1ULL, __ATOMIC_RELAXED);
  heap->heap_tid = heap_seq & ~(1ULL << 63);
  heap->stripe = (uint32_t) ((heap_seq - 1ULL) & (MEMSEG_STAT_STRIPES - 1U));
  heap->gen_prefix = (heap_seq & 0xFFFFFFULL) << 40;
  if (heap->gen_prefix == 0ULL)
    {
      heap->gen_prefix = 1ULL << 40;
    }
  __atomic_store_n (&heap->seen_reclaim_epoch, memseg_get_reclaim_epoch (), __ATOMIC_RELAXED);
  heap->next_seg_bytes = MEMSEG_MIN_SEG_BYTES;
  heap->next_extent_bytes = MEMSEG_MIN_EXTENT_BYTES;
  memseg_fl_init (&heap->fl);
  return (UINTPTR) heap;
}

#if !defined (SERVER_MODE)
/*
 * workmem_heap_create_long_lived () - a heap that no end of a request clears: the workspace of a client
 *
 * Note: It reuses freed chunks first (memseg_fl_alloc_reuse ()), keeps one empty extent and gives the others back to the
 *       segments (workmem_heap_empty_extent ()), and gives to the OS what is free over retain_bytes when a large block is
 *       freed (memseg_free_large ()) and at the end of a statement (workmem_heap_trim_long_lived ()).
 */
UINTPTR
workmem_heap_create_long_lived (void)
{
  UINTPTR heap_id = workmem_heap_create ();
  if (heap_id > MEMSEG_EMERGENCY_SYS_HEAP_ID)
    {
      ((workmem_heap_t *) heap_id)->retain_bytes = WORKMEM_RETAIN_CAP;
    }
  return heap_id;
}

/*
 * workmem_heap_trim_long_lived () - at the end of a statement, give to the OS what the heap has free over retain_bytes
 */
void
workmem_heap_trim_long_lived (UINTPTR heap_id)
{
  if (heap_id <= MEMSEG_SYS_MALLOC_ID)
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  assert (workmem_heap_is_long_lived (heap));
  if (heap->freeable_bytes > heap->retain_bytes)
    {
      /* a heap has an owner from its first allocation on */
      assert (heap->owner_tid == memseg_self_tid ());
      memseg_trim_segments (&heap->segments_head, &heap->freeable_bytes, heap->retain_bytes, false,
			    workmem_heap_stripe (heap), heap, false);
    }
}
#endif /* !SERVER_MODE */

static inline void
workmem_heap_activate_warm_extent (workmem_heap_t * heap)
{
  if (__builtin_expect (heap->warm_extent != 0, 0))
    {
      heap->warm_extent = 0;
      size_t stripe = (size_t) heap->stripe;
      workmem_add_freeable (-((int64_t) MEMSEG_MIN_EXTENT_BYTES), stripe);
      heap->untunable_bytes += MEMSEG_MIN_EXTENT_BYTES;
      workmem_add_untunable_ex (heap->account, (int64_t) MEMSEG_MIN_EXTENT_BYTES, stripe, false);
    }
}

static size_t
workmem_heap_live_workbuf_bytes (const workmem_heap_t * heap)
{
  size_t total = 0;
  for (const memseg_extent_meta_t * meta = heap->workbufs_head; meta != NULL; meta = meta->next)
    {
      total += meta->size - ((size_t) meta->gap_granules << MEMSEG_GRANULE_SHIFT);
    }
  return total;
}

static void
workmem_heap_release_excess (workmem_heap_t * heap, bool is_timer)
{
  size_t freeable = heap->freeable_bytes;
  if (freeable == 0)
    {
      if (!is_timer)
	{
	  heap->release_base_bytes = 0;
	}
      return;
    }
  bool near = workmem_is_near_limit (0);
  if (!near && freeable <= WORKMEM_RELEASE_SKIP_BYTES && (is_timer || freeable <= WORKMEM_RETAIN_CAP))
    {
      return;
    }

  size_t stripe = workmem_heap_stripe (heap);
  if (near)
    {
      if (is_timer)
	{
	  memseg_trim_segments (&heap->segments_head, &heap->freeable_bytes, 0, true, stripe, heap, false);
	}
      else if (freeable > WORKMEM_GIVE_BACK_BYTES)
	{
	  memseg_trim_segments (&heap->segments_head, &heap->freeable_bytes, WORKMEM_GIVE_BACK_BYTES, false, stripe,
				heap, false);
	}
      heap->release_base_bytes = (heap->freeable_bytes > WORKMEM_RETAIN_CAP)
	? (heap->freeable_bytes - WORKMEM_RETAIN_CAP) : 0;
      return;
    }

  uint32_t pct = workmem_idle_free_pct_fast ();
  size_t to_release = (pct >= 100U) ? freeable : ((freeable / 100U) * (size_t) pct);
  if (!is_timer && freeable > WORKMEM_RETAIN_CAP)
    {
      size_t over_cap = freeable - WORKMEM_RETAIN_CAP;
      if (to_release < over_cap)
	{
	  to_release = over_cap;
	}
    }
  if (to_release <= WORKMEM_RELEASE_SKIP_BYTES)
    {
      if (!is_timer)
	{
	  heap->release_base_bytes = (freeable > WORKMEM_RETAIN_CAP) ? (freeable - WORKMEM_RETAIN_CAP) : 0;
	}
      return;
    }

  size_t cap = (to_release >= freeable) ? 0 : (freeable - to_release);
  memseg_trim_segments (&heap->segments_head, &heap->freeable_bytes, cap, cap == 0, stripe, heap, false);
  if (!is_timer)
    {
      heap->release_base_bytes = (heap->freeable_bytes > WORKMEM_RETAIN_CAP)
	? (heap->freeable_bytes - WORKMEM_RETAIN_CAP) : 0;
    }
}

static MEMSEG_NOINLINE_COLD void
workmem_heap_clear_internal (workmem_heap_t * heap, bool force_decommit, bool allow_munmap, bool keep_warm_extent)
{
  workmem_heap_drain_returned_segments (heap);
  if (heap->live_chunks > 0)
    {
#if !defined (NDEBUG)
      if (heap->live_bytes >= WORKMEM_REQ_LEAK_WARN_BYTES)
	{
	  er_log_debug (ARG_FILE_LINE,
			"workmem safety-net reclaim on request end: %zu chunks (%zu bytes)",
			heap->live_chunks, heap->live_bytes);
	}
#endif
    }

  while (heap->large_head != NULL)
    {
      memseg_return_extent (heap->large_head, &heap->large_head, &heap->segments_head, &heap->freeable_bytes,
			    &heap->untunable_bytes, heap->account, SIZE_MAX, force_decommit,
			    allow_munmap ? NULL : heap, allow_munmap);
    }

  MEMSEG_FL_VERIFY (&heap->fl);
  bool kept_warm = false;
  if (heap->extents_head != NULL)
    {
      memseg_extent_meta_t *kept = NULL;
      if (keep_warm_extent && heap->warm_extent && heap->extents_head->next == NULL
	  && heap->extents_head->size == MEMSEG_MIN_EXTENT_BYTES)
	{
	  kept = heap->extents_head;
	  kept_warm = true;
	}
      else
	{
	  workmem_heap_activate_warm_extent (heap);
	  bool returned_any = false;
	  while (heap->extents_head != NULL)
	    {
	      memseg_extent_meta_t *m = heap->extents_head;
	      if (keep_warm_extent && kept == NULL && m->size == MEMSEG_MIN_EXTENT_BYTES)
		{
		  heap->extents_head = m->next;
		  if (heap->extents_head != NULL)
		    {
		      heap->extents_head->prev = NULL;
		    }
		  m->prev = NULL;
		  m->next = NULL;
		  kept = m;
		  continue;
		}
	      returned_any = true;
	      memseg_return_extent (m, &heap->extents_head, &heap->segments_head, &heap->freeable_bytes,
				    &heap->untunable_bytes, heap->account, SIZE_MAX, force_decommit,
				    allow_munmap ? NULL : heap, allow_munmap);
	    }
	  if (kept != NULL && !returned_any && heap->live_chunks == 0 && heap->fl.nonempty_mask == 0
	      && heap->fl.dv == (memseg_chunk_hdr_t *) kept->base)
	    {
	      /* Sole 64 KiB extent is already coalesced into dv; skip freelist reset and chunk re-init. */
	      heap->extents_head = kept;
#if !defined (NDEBUG)
	      kept->owner_tid = 0;
#endif
	      assert (heap->untunable_bytes >= MEMSEG_MIN_EXTENT_BYTES);
	      heap->untunable_bytes -= MEMSEG_MIN_EXTENT_BYTES;
	      size_t stripe = (size_t) heap->stripe;
	      workmem_add_untunable_ex (heap->account, -((int64_t) MEMSEG_MIN_EXTENT_BYTES), stripe, false);
	      workmem_add_freeable ((int64_t) MEMSEG_MIN_EXTENT_BYTES, stripe);
	      heap->warm_extent = 1;
	      kept_warm = true;
	    }
	  else
	    {
	      memseg_fl_reset (&heap->fl);
	      if (kept != NULL)
		{
		  heap->extents_head = kept;
#if !defined (NDEBUG)
		  kept->owner_tid = 0;
#endif
		  memseg_extent_init_chunks (&heap->fl, kept->base, kept->size);
		  assert (heap->untunable_bytes >= MEMSEG_MIN_EXTENT_BYTES);
		  heap->untunable_bytes -= MEMSEG_MIN_EXTENT_BYTES;
		  size_t stripe = (size_t) heap->stripe;
		  workmem_add_untunable_ex (heap->account, -((int64_t) MEMSEG_MIN_EXTENT_BYTES), stripe, false);
		  workmem_add_freeable ((int64_t) MEMSEG_MIN_EXTENT_BYTES, stripe);
		  heap->warm_extent = 1;
		  kept_warm = true;
		}
	    }
	}
      workmem_heap_sync_first_ext (heap);
    }
  else if (heap->fl.dv != NULL || heap->fl.nonempty_mask != 0)
    {
      memseg_fl_reset (&heap->fl);
    }

  heap->live_chunks = 0;
  heap->live_bytes = 0;
  heap->next_extent_bytes = kept_warm ? memseg_next_extent_step (MEMSEG_MIN_EXTENT_BYTES) : MEMSEG_MIN_EXTENT_BYTES;
  heap->next_seg_bytes = MEMSEG_MIN_SEG_BYTES;
  __atomic_store_n (&heap->seen_reclaim_epoch, memseg_get_reclaim_epoch (), __ATOMIC_RELAXED);

  if (force_decommit)
    {
      memseg_trim_segments (&heap->segments_head, &heap->freeable_bytes, 0, true, (size_t) heap->stripe,
			    allow_munmap ? NULL : heap, allow_munmap);
      heap->release_base_bytes = 0;
    }
  else
    {
      size_t used = heap->untunable_bytes + workmem_heap_live_workbuf_bytes (heap);
      bool near = (heap->freeable_bytes > WORKMEM_GIVE_BACK_BYTES) && workmem_is_near_limit (0);
      if (near
	  || (heap->freeable_bytes > used / 4U && heap->freeable_bytes > heap->release_base_bytes + WORKMEM_RETAIN_CAP))
	{
	  workmem_heap_release_excess (heap, false);
	}
    }
  if (allow_munmap)
    {
      workmem_heap_destroy_all_decommitted (heap);
    }
  heap->last_qctx = NULL;
  heap->last_qctx_gen = 0;
  heap->last_shard = NULL;
#if !defined (NDEBUG)
  heap->owner_tid = 0;
#endif
}

void
workmem_heap_clear (UINTPTR heap_id)
{
  if (__builtin_expect (heap_id <= MEMSEG_SYS_MALLOC_ID || (heap_id & MEMSEG_TAG_MASK) != 0, 0))
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  assert (!workmem_heap_is_long_lived (heap));
#if !defined (NDEBUG)
  /* Alternate unmap and warm-extent paths so optdebug covers both dangling-pointer traps and warm-extent asserts. After
   * the first requests of a heap unmap at one of 16 only: the unmaps slow down each request of a busy connection. */
  uint64_t clear_count = heap->debug_clear_count++;
  if ((clear_count & (clear_count < 16ULL ? 1ULL : 15ULL)) == 0ULL)
    {
      if (heap->debug_unmaps_at_claim)
	{
	  heap->debug_unmap_due = true;
	}
      else
	{
	  workmem_heap_drop_spare_caches (heap);
	  workmem_heap_clear_internal (heap, true, true, false);
	  workmem_check_pressure_fast ();
	  return;
	}
    }
#endif
  bool pressure = workmem_under_pressure_fast () || (heap->seen_reclaim_epoch != memseg_get_reclaim_epoch ());
  if (__builtin_expect (!pressure, 1))
    {
      bool near_limit = __builtin_expect (workmem_limit_fast () != 0
					  && heap->freeable_bytes > WORKMEM_GIVE_BACK_BYTES
					  && workmem_is_near_limit (0), 0);
      size_t keep_limit = heap->release_base_bytes + WORKMEM_RETAIN_CAP;
      bool has_returned = (__atomic_load_n (&heap->returned_segs_head, __ATOMIC_RELAXED) != NULL);
      if (__builtin_expect (!near_limit && !has_returned && heap->warm_extent != 0
			    && heap->freeable_bytes <= keep_limit, 1))
	{
	  assert (heap->live_chunks == 0 && heap->large_head == NULL && heap->extents_head != NULL
		  && heap->extents_head->next == NULL && heap->extents_head->size == MEMSEG_MIN_EXTENT_BYTES);
	  if (__builtin_expect (heap->last_qctx != NULL, 0))
	    {
	      heap->last_qctx = NULL;
	      heap->last_qctx_gen = 0;
	      heap->last_shard = NULL;
	    }
#if !defined (NDEBUG)
	  heap->owner_tid = 0;
#endif
	  return;
	}
      if (__builtin_expect (!near_limit && !has_returned && heap->live_chunks == 0 && heap->large_head == NULL
			    && heap->first_ext_span == MEMSEG_MIN_EXTENT_BYTES - 2 * sizeof (memseg_chunk_hdr_t)
			    && heap->extents_head != NULL && heap->extents_head->next == NULL
			    && heap->fl.nonempty_mask == 0
			    && heap->fl.dv == (memseg_chunk_hdr_t *) ((char *) heap->first_ext_lo
								      - sizeof (memseg_chunk_hdr_t))
			    && heap->freeable_bytes <= keep_limit, 1))
	{
	  /* Sole 64 KiB extent is already coalesced into dv; transition to warm without calling cold clear path. */
#if !defined (NDEBUG)
	  heap->extents_head->owner_tid = 0;
	  heap->owner_tid = 0;
#endif
	  assert (heap->untunable_bytes >= MEMSEG_MIN_EXTENT_BYTES);
	  heap->untunable_bytes -= MEMSEG_MIN_EXTENT_BYTES;
	  size_t stripe = (size_t) heap->stripe;
	  workmem_add_untunable_ex (heap->account, -((int64_t) MEMSEG_MIN_EXTENT_BYTES), stripe, false);
	  workmem_add_freeable ((int64_t) MEMSEG_MIN_EXTENT_BYTES, stripe);
	  heap->warm_extent = 1;
	  heap->next_extent_bytes = memseg_next_extent_step (MEMSEG_MIN_EXTENT_BYTES);
	  heap->next_seg_bytes = MEMSEG_MIN_SEG_BYTES;
	  if (__builtin_expect (heap->last_qctx != NULL, 0))
	    {
	      heap->last_qctx = NULL;
	      heap->last_qctx_gen = 0;
	      heap->last_shard = NULL;
	    }
	  return;
	}
      workmem_heap_clear_internal (heap, false, false, true);
      return;
    }
  workmem_heap_drop_spare_caches (heap);
  workmem_heap_clear_internal (heap, true, false, false);
  workmem_check_pressure_fast ();
}

#if !defined (NDEBUG)
/*
 * workmem_heap_debug_claim () - a request takes the heap of its connection: do the unmap that the last clear left
 *   heap_id(in):
 *
 * Note: a pointer that an earlier request kept is still found before this request uses the heap. At the end of the
 *	 request the client already has its reply, and a close that finds the worker busy counts an interrupt.
 */
void
workmem_heap_debug_claim (UINTPTR heap_id)
{
  if (heap_id <= MEMSEG_SYS_MALLOC_ID || (heap_id & MEMSEG_TAG_MASK) != 0)
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  heap->debug_unmaps_at_claim = true;
  if (heap->debug_unmap_due)
    {
      heap->debug_unmap_due = false;
      workmem_heap_drop_spare_caches (heap);
      workmem_heap_clear_internal (heap, true, true, false);
    }
}
#endif

void
workmem_heap_trim_idle (UINTPTR heap_id)
{
  if (heap_id <= MEMSEG_SYS_MALLOC_ID || (heap_id & MEMSEG_TAG_MASK) != 0)
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  assert (!workmem_heap_is_long_lived (heap));
  heap->last_qctx = NULL;
  heap->last_qctx_gen = 0;
  heap->last_shard = NULL;
  /* Unmap segments parked during earlier activity (idle for the full 30 s) before parking newly emptied ones. */
  workmem_heap_destroy_all_decommitted (heap);
  bool pressure = workmem_under_pressure_fast () || (heap->seen_reclaim_epoch != memseg_get_reclaim_epoch ());
  if (pressure)
    {
      workmem_heap_drop_spare_caches (heap);
      workmem_heap_clear_internal (heap, true, false, false);
      return;
    }
  workmem_heap_drain_returned_segments (heap);
  workmem_heap_release_excess (heap, true);
}

/*
 * workmem_heap_release_all () - release all segments of a thread heap while keeping the heap descriptor alive
 *
 * Note: Concurrent memmon snapshots may read stats from the descriptor after the owner thread releases its scratch.
 */
void
workmem_heap_release_all (UINTPTR heap_id)
{
  if (heap_id <= MEMSEG_SYS_MALLOC_ID || (heap_id & MEMSEG_TAG_MASK) != 0)
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  workmem_heap_drop_spare_caches (heap);
  heap->last_qctx = NULL;
  heap->last_qctx_gen = 0;
  heap->last_shard = NULL;
  assert (heap->workbufs_head == NULL);
  workmem_heap_clear_internal (heap, true, true, false);
  assert (heap->segments_head == NULL);
  assert (heap->decommitted_seg_cnt == 0U && heap->decommitted_va_bytes == 0U && heap->decommitted_nonempty_mask == 0U);
  assert (heap->untunable_bytes == 0);
  assert (heap->freeable_bytes == 0);
  assert (__atomic_load_n (&heap->returned_segs_head, __ATOMIC_RELAXED) == NULL
	  && __atomic_load_n (&heap->returned_freeable_bytes, __ATOMIC_RELAXED) == 0);
}

/*
 * workmem_heap_take_over () - this thread goes on with a heap, and with what is allocated on it, after its last thread ended
 *
 * Note: The heap has no other tie to a thread than the owner that the debug builds check.
 */
void
workmem_heap_take_over (UINTPTR heap_id)
{
#if !defined (NDEBUG)
  if (heap_id <= MEMSEG_SYS_MALLOC_ID || (heap_id & MEMSEG_TAG_MASK) != 0)
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  heap->owner_tid = memseg_self_tid ();
  for (memseg_extent_meta_t * meta = heap->extents_head; meta != NULL; meta = meta->next)
    {
      meta->owner_tid = heap->owner_tid;
    }
  for (memseg_extent_meta_t * meta = heap->large_head; meta != NULL; meta = meta->next)
    {
      meta->owner_tid = heap->owner_tid;
    }
#else
  (void) heap_id;
#endif
}

/*
 * workmem_heap_give_back_free () - give back now what the heap has free over what the end of the request keeps
 *
 * Note: For a request that has just freed megabytes and goes on: many workers would each hold the most they ever used.
 */
void
workmem_heap_give_back_free (UINTPTR heap_id)
{
  if (heap_id <= MEMSEG_SYS_MALLOC_ID || (heap_id & MEMSEG_TAG_MASK) != 0)
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  workmem_heap_collect_empty_extents (heap);
  memseg_trim_segments (&heap->segments_head, &heap->freeable_bytes, WORKMEM_RETAIN_CAP, false,
			workmem_heap_stripe (heap), heap, false);
}

void
workmem_heap_destroy (UINTPTR heap_id)
{
  if (heap_id <= MEMSEG_SYS_MALLOC_ID || (heap_id & MEMSEG_TAG_MASK) != 0)
    {
      return;
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  while (heap->workbufs_head != NULL)
    {
      memseg_return_extent (heap->workbufs_head, &heap->workbufs_head, &heap->segments_head, &heap->freeable_bytes,
			    NULL, NULL, 0, true, NULL, true);
    }
  workmem_heap_clear_internal (heap, true, true, false);
  workmem_heap_bind_account (heap_id, NULL);
  workmem_heap_drop_spare_caches (heap);
  assert (heap->segments_head == NULL);
  assert (heap->decommitted_seg_cnt == 0U && heap->decommitted_va_bytes == 0U && heap->decommitted_nonempty_mask == 0U);
  assert (heap->untunable_bytes == 0);
  assert (heap->freeable_bytes == 0);
  assert (__atomic_load_n (&heap->returned_segs_head, __ATOMIC_RELAXED) == NULL
	  && __atomic_load_n (&heap->returned_freeable_bytes, __ATOMIC_RELAXED) == 0);
  memseg_boot_free (heap);
}

/* ==========================================================================
 * Thread-Local Allocation Fast Path
 * ========================================================================== */

static MEMSEG_NOINLINE_COLD void
workmem_heap_alloc_prepare_slow (workmem_heap_t * heap)
{
  workmem_heap_activate_warm_extent (heap);
  workmem_heap_check_reclaim (heap);
}

static MEMSEG_NOINLINE_COLD void *
workmem_heap_alloc_slow (workmem_heap_t * heap, size_t size, size_t req_chunk)
{
  if (size > MEMSEG_LARGE_THRESHOLD || req_chunk > MEMSEG_MAX_EXTENT_BYTES - sizeof (memseg_chunk_hdr_t))
    {
      return memseg_alloc_large (heap, NULL, size);
    }

  MEMSEG_FL_VERIFY (&heap->fl);
  size_t ext_sz = memseg_extent_bytes_for (req_chunk, heap->next_extent_bytes);
  workmem_give_back_before_growth (heap, NULL, ext_sz);
  memseg_extent_meta_t *meta =
    memseg_carve_extent (ext_sz, &heap->segments_head, &heap->next_seg_bytes, &heap->freeable_bytes,
			 &heap->untunable_bytes, heap->account, heap, MEMSEG_KIND_THREAD_LOCAL);
  if (meta == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  heap->next_extent_bytes = memseg_next_extent_step (MAX (ext_sz, heap->next_extent_bytes));
#if !defined (NDEBUG)
  meta->owner_tid = heap->owner_tid;
#endif
  meta->owner_heap = heap;

  meta->prev = NULL;
  meta->next = heap->extents_head;
  if (heap->extents_head != NULL)
    {
      heap->extents_head->prev = meta;
    }
  heap->extents_head = meta;
  workmem_heap_sync_first_ext (heap);

  memseg_extent_init_chunks (&heap->fl, meta->base, meta->size);
  size_t taken = 0;
  memseg_chunk_hdr_t *hdr = memseg_fl_alloc (&heap->fl, req_chunk, &taken);
  assert (hdr != NULL);
  heap->live_chunks++;
  heap->live_bytes += taken;
  return (void *) (hdr + 1);
}

static inline void *
workmem_heap_alloc_internal (workmem_heap_t * heap, size_t size)
{
  workmem_heap_bind_owner_if_needed (heap);
  if (__builtin_expect (heap->warm_extent != 0 || heap->seen_reclaim_epoch != memseg_get_reclaim_epoch (), 0))
    {
      workmem_heap_alloc_prepare_slow (heap);
    }

  if (__builtin_expect (size > MEMSEG_LARGE_THRESHOLD, 0))
    {
      return workmem_heap_alloc_slow (heap, size, 0);
    }

  size_t req_chunk = memseg_align_up (size + sizeof (memseg_chunk_hdr_t), MEMSEG_ALIGN);
  if (req_chunk < MEMSEG_MIN_CHUNK_BYTES)
    {
      req_chunk = MEMSEG_MIN_CHUNK_BYTES;
    }

  if (__builtin_expect (req_chunk > MEMSEG_MAX_EXTENT_BYTES - sizeof (memseg_chunk_hdr_t), 0))
    {
      return workmem_heap_alloc_slow (heap, size, req_chunk);
    }

  size_t taken = 0;
  memseg_chunk_hdr_t *hdr = workmem_heap_is_long_lived (heap) ? memseg_fl_alloc_reuse (&heap->fl, req_chunk, &taken)
    : memseg_fl_alloc (&heap->fl, req_chunk, &taken);

  if (__builtin_expect (hdr == NULL, 0))
    {
      return workmem_heap_alloc_slow (heap, size, req_chunk);
    }

  heap->live_chunks++;
  heap->live_bytes += taken;
  return (void *) (hdr + 1);
}

#if !defined (CS_MODE)
/* ==========================================================================
 * Query-Lifetime Context (query_ctx): Per-Thread Shards, O(1) Adopt, MPSC
 * ========================================================================== */

static inline workmem_query_account_t *
workmem_account_alloc_and_init (workmem_heap_t * cur_heap, int tran_index, uint32_t session_id)
{
  if (__builtin_expect (cur_heap != NULL && cur_heap->spare_acc != NULL, 1))
    {
      /* Reuse parked account in place: stays registered in g_workmem_accounts, 0 bytes, no mutex/memset. */
      workmem_query_account_t *acc = cur_heap->spare_acc;
      cur_heap->spare_acc = NULL;
      assert (acc->active >= 1U && acc->active <= MEMSEG_STAT_STRIPES);
      assert (__atomic_load_n (&acc->ref_and_bound, __ATOMIC_RELAXED) == 0ULL);
      assert (__atomic_load_n (&acc->untunable_bytes, __ATOMIC_RELAXED) == 0
	      && __atomic_load_n (&acc->tunable_bytes, __ATOMIC_RELAXED) == 0);
      assert (__atomic_load_n (&acc->abort_req, __ATOMIC_RELAXED) == 0U);
      acc->tran_tag = workmem_encode_tran (tran_index, 0U);
      acc->session_id = session_id;
      acc->abort_since_sec = 0U;
      __atomic_store_n (&acc->flags, 0U, __ATOMIC_RELAXED);
      __atomic_store_n (&acc->ref_and_bound, WORKMEM_ACC_REF_ONE, __ATOMIC_RELEASE);
      return acc;
    }
  workmem_query_account_t *acc = (workmem_query_account_t *) memseg_boot_alloc (sizeof (workmem_query_account_t));
  if (acc == NULL)
    {
      return NULL;
    }
  workmem_account_init_ex (acc, tran_index, session_id, 0U, workmem_heap_stripe (cur_heap));
  return acc;
}

/*
 * shmem_shard_gives_empty_extent () - whether an extent of a query context that just became empty goes back at once
 *
 * Near the limit its thread may not grow again, and would keep it to the end of the query.  One stays, for a thread that
 * frees and allocates in turn.
 */
static inline bool
shmem_shard_gives_empty_extent (workmem_qctx_shard_t * shard, memseg_extent_meta_t * meta)
{
  if (workmem_under_pressure_fast ())
    {
      return true;
    }
  if (shard->mapped_bytes <= WORKMEM_COLLECT_FROM_BYTES || !workmem_is_near_limit (0))
    {
      return false;
    }
  if (shard->empty_extent != NULL && shard->empty_extent != meta && memseg_extent_is_empty (shard->empty_extent))
    {
      return true;
    }
  shard->empty_extent = meta;
  return false;
}

/* The thread that owns the shard returns an extent that just became empty. */
static void
shmem_shard_return_empty_extent (workmem_qctx_shard_t * shard, memseg_extent_meta_t * meta)
{
  if (shard->empty_extent == meta)
    {
      shard->empty_extent = NULL;
    }
  memseg_return_extent (meta, &shard->extents_head, &shard->segments_head, &shard->freeable_bytes, &shard->mapped_bytes,
			shard->qctx->account, WORKMEM_RETAIN_CAP, true, workmem_current_thread_heap (), false);
}

/*
 * shmem_shard_drain_remote () - take in what other threads freed of a shard, on the thread that owns it
 *   release(in): the thread will not allocate from the shard: its large blocks go to the OS
 */
static void
shmem_shard_drain_remote (workmem_qctx_shard_t * shard, bool release)
{
  workmem_query_ctx_t *qctx = shard->qctx;

  memseg_extent_meta_t *dlist =
    __atomic_exchange_n (&shard->remote_large_free, (memseg_extent_meta_t *) NULL, __ATOMIC_ACQUIRE);
  while (dlist != NULL)
    {
      memseg_extent_meta_t *next = (memseg_extent_meta_t *) dlist->owner_heap;
      memseg_free_large (dlist, NULL, release);
      dlist = next;
    }

  memseg_chunk_hdr_t *rlist = __atomic_exchange_n (&shard->remote_free, (memseg_chunk_hdr_t *) NULL, __ATOMIC_ACQUIRE);
  while (rlist != NULL)
    {
      memseg_chunk_hdr_t *next = memseg_chunk_rnode (rlist)->next;
      size_t csz = (size_t) (rlist->size_and_flags & MEMSEG_SIZE_MASK);
      rlist->size_and_flags &= ~MEMSEG_FLAG_REMOTE;

      bool ext_empty = memseg_chunk_release (&shard->fl, rlist);
      assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= csz);
      shard->local_live_chunks--;
      shard->local_live_bytes -= csz;

      if (ext_empty && workmem_qctx_holds_inline (qctx, rlist))
	{
	  memseg_fl_reinsert_extent (&shard->fl, qctx->inline_mem);
	}
      else if (__builtin_expect (ext_empty, 0))
	{
	  memseg_extent_meta_t *meta = memseg_side_table_lookup (rlist);
	  assert (meta != NULL && meta->qctx_shard == shard);
	  if (release || shmem_shard_gives_empty_extent (shard, meta))
	    {
	      shmem_shard_return_empty_extent (shard, meta);
	    }
	  else
	    {
	      memseg_fl_reinsert_extent (&shard->fl, meta->base);
	    }
	}
      rlist = next;
    }
}

static inline void
shmem_shard_drain_remote_if_needed (workmem_qctx_shard_t * shard, bool release)
{
  if (__builtin_expect (__atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED) != NULL
			|| __atomic_load_n (&shard->remote_large_free, __ATOMIC_RELAXED) != NULL, 0))
    {
      shmem_shard_drain_remote (shard, release);
    }
}

static workmem_qctx_shard_t *
workmem_qctx_get_or_create_shard (workmem_query_ctx_t * qctx, workmem_heap_t * cur_heap)
{
  uint64_t self = workmem_tid_from_heap (cur_heap);

  if (__builtin_expect (cur_heap != NULL && cur_heap->last_qctx == qctx && cur_heap->last_qctx_gen == qctx->gen
			&& cur_heap->last_shard != NULL
			&& __atomic_load_n (&cur_heap->last_shard->owner_tid, __ATOMIC_RELAXED) == self, 1))
    {
      return cur_heap->last_shard;
    }

  workmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  while (cur != NULL)
    {
      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_ACQUIRE) == self)
	{
	  if (cur_heap != NULL)
	    {
	      cur_heap->last_qctx = qctx;
	      cur_heap->last_qctx_gen = qctx->gen;
	      cur_heap->last_shard = cur;
	    }
	  return cur;
	}
      cur = cur->next_shard;
    }

  cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  while (cur != NULL)
    {
      uint64_t expected = 0;
      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_RELAXED) == 0
	  && __atomic_compare_exchange_n (&cur->owner_tid, &expected, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  shmem_shard_drain_remote_if_needed (cur, false);
	  if (cur_heap != NULL)
	    {
	      cur_heap->last_qctx = qctx;
	      cur_heap->last_qctx_gen = qctx->gen;
	      cur_heap->last_shard = cur;
	    }
	  return cur;
	}
      cur = cur->next_shard;
    }

  workmem_qctx_shard_t *shard = NULL;
  bool is_inline = false;
  uint32_t expected_inline = 0U;
  if (__atomic_load_n (&qctx->inline_shard_used, __ATOMIC_RELAXED) == 0U
      && __atomic_compare_exchange_n (&qctx->inline_shard_used, &expected_inline, 1U, 0, __ATOMIC_ACQ_REL,
				      __ATOMIC_RELAXED))
    {
      shard = &qctx->inline_shard;
      is_inline = true;
    }
  else
    {
      shard = (workmem_qctx_shard_t *) memseg_boot_alloc (sizeof (workmem_qctx_shard_t));
      if (shard == NULL)
	{
	  return NULL;
	}
    }
  if (is_inline && qctx->inline_shard_inited != 0)
    {
      /* Reused inline_shard from spare_qctx: already drained and empty, skip 560B memset and 28-bin init. */
      assert (shard->extents_head == NULL && shard->segments_head == NULL && shard->mapped_bytes == 0
	      && shard->freeable_bytes == 0 && shard->fl.nonempty_mask == 0 && shard->fl.dv == NULL);
      assert (shard->is_inline && shard->large_head == NULL && shard->remote_free == NULL
	      && shard->remote_large_free == NULL && shard->local_live_chunks == 0 && shard->local_live_bytes == 0);
      shard->owner_tid = self;
      shard->qctx = qctx;
      shard->origin_heap_tid = (cur_heap != NULL) ? cur_heap->heap_tid : 0ULL;
    }
  else
    {
      memset (shard, 0, sizeof (workmem_qctx_shard_t));
      shard->is_inline = is_inline;
      shard->owner_tid = self;
      shard->qctx = qctx;
      shard->origin_heap_tid = (cur_heap != NULL) ? cur_heap->heap_tid : 0ULL;
      shard->next_seg_bytes = WORKMEM_QCTX_FIRST_STEP;
      shard->next_extent_bytes = WORKMEM_QCTX_MIN_EXTENT_BYTES;
      memseg_fl_init (&shard->fl);
      if (is_inline)
	{
	  qctx->inline_shard_inited = 1;
	}
    }

  if (is_inline)
    {
      memseg_extent_init_chunks (&shard->fl, qctx->inline_mem, WORKMEM_QCTX_INLINE_BYTES);
    }

  workmem_qctx_shard_t *old_head = __atomic_load_n (&qctx->shards_head, __ATOMIC_RELAXED);
  do
    {
      shard->next_shard = old_head;
    }
  while (!__atomic_compare_exchange_n (&qctx->shards_head, &old_head, shard, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));

  if (cur_heap != NULL)
    {
      cur_heap->last_qctx = qctx;
      cur_heap->last_qctx_gen = qctx->gen;
      cur_heap->last_shard = shard;
    }
  return shard;
}

#if defined (SERVER_MODE)
static workmem_heap_t *
workmem_find_nested_pool (workmem_heap_t * cur_heap, bool * caller_holds_nested_out)
{
  *caller_holds_nested_out = false;
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  if (thread_p == NULL || thread_p->request_heap_id == thread_p->own_heap_id || thread_p->conn_entry == NULL)
    {
      return NULL;
    }
  CSS_CONN_ENTRY *conn = thread_p->conn_entry;
  UINTPTR nested_hid = __atomic_load_n (&conn->workmem_heaps[WORKMEM_CONN_HEAP_NESTED].heap_id, __ATOMIC_ACQUIRE);
  if (nested_hid <= MEMSEG_EMERGENCY_SYS_HEAP_ID)
    {
      return NULL;
    }
  if (thread_p->request_heap_id == nested_hid)
    {
      *caller_holds_nested_out = true;
      return NULL;
    }
  workmem_heap_t *nested_heap = (workmem_heap_t *) nested_hid;
  return (nested_heap != cur_heap) ? nested_heap : NULL;
}
#endif

static void
workmem_qctx_return_shard (workmem_query_ctx_t * qctx, workmem_qctx_shard_t * shard, workmem_heap_t * cur_heap,
			   workmem_heap_t * return_inbox_heap, bool force_os, bool trim_foreign)
{
  while (shard->large_head != NULL)
    {
      memseg_return_extent (shard->large_head, &shard->large_head, &shard->segments_head, &shard->freeable_bytes,
			    &shard->mapped_bytes, qctx->account, SIZE_MAX, force_os, cur_heap, cur_heap == NULL);
    }
  shard->empty_extent = NULL;
  while (shard->extents_head != NULL)
    {
      memseg_return_extent (shard->extents_head, &shard->extents_head, &shard->segments_head,
			    &shard->freeable_bytes, &shard->mapped_bytes, qctx->account, SIZE_MAX, force_os, cur_heap,
			    cur_heap == NULL);
    }
  if (return_inbox_heap != NULL && !force_os && !workmem_under_pressure_fast ()
      && __atomic_load_n (&return_inbox_heap->seen_reclaim_epoch, __ATOMIC_RELAXED) == memseg_get_reclaim_epoch ())
    {
      workmem_heap_push_returned_segments (return_inbox_heap, &shard->segments_head, &shard->freeable_bytes);
    }
  workmem_heap_splice_empty_segments (cur_heap, &shard->segments_head, &shard->freeable_bytes, force_os);
  assert (shard->segments_head == NULL);
  assert (shard->mapped_bytes == 0);
  assert (shard->freeable_bytes == 0);
  if (trim_foreign && cur_heap != NULL && shard->origin_heap_tid != 0ULL
      && shard->origin_heap_tid != cur_heap->heap_tid && cur_heap->freeable_bytes > WORKMEM_RETAIN_CAP)
    {
      memseg_trim_segments (&cur_heap->segments_head, &cur_heap->freeable_bytes, WORKMEM_RETAIN_CAP, false,
			    workmem_heap_stripe (cur_heap), cur_heap, false);
    }
}

static void
workmem_qctx_destroy_internal (workmem_query_ctx_t * qctx, workmem_heap_t * cur_heap)
{
  if (__atomic_exchange_n (&qctx->destroyed, 1U, __ATOMIC_ACQ_REL) != 0)
    {
      return;
    }
#if defined (WORKMEM_TRACK_QCTX)
  workmem_qctx_track_end (qctx);
#endif
  if (cur_heap == NULL)
    {
      cur_heap = workmem_current_thread_heap ();
    }
  if (cur_heap != NULL && cur_heap->last_qctx == qctx)
    {
      cur_heap->last_qctx = NULL;
      cur_heap->last_qctx_gen = 0;
      cur_heap->last_shard = NULL;
    }

#if !defined (NDEBUG)
  if (qctx->use_sys_malloc)
    {
      pthread_mutex_lock (&g_sys_qctx_lock);
      for (size_t b = 0; b < MEMSEG_SYS_BUCKETS; b++)
	{
	  memseg_sys_node_t *n = g_sys_qctx_buckets[b];
	  while (n != NULL)
	    {
	      memseg_sys_node_t *next = n->next;
	      if (n->qctx == qctx)
		{
		  if (n->prev != NULL)
		    {
		      n->prev->next = next;
		    }
		  else
		    {
		      g_sys_qctx_buckets[b] = next;
		    }
		  if (next != NULL)
		    {
		      next->prev = n->prev;
		    }
		  cub_sys_free (n->ptr, "memseg sys passthrough");
		  cub_sys_free (n, "memseg sys passthrough");
		}
	      n = next;
	    }
	}
      pthread_mutex_unlock (&g_sys_qctx_lock);
      int64_t lc = __atomic_load_n (&qctx->sys_live_chunks, __ATOMIC_ACQUIRE);
      if (lc > 0 && __atomic_load_n (&qctx->abnormal_exit, __ATOMIC_ACQUIRE) == 0)
	{
	  assert (lc == 0);
	}
      if (__builtin_expect (workmem_under_pressure_fast ()
			    || __atomic_load_n (&g_workmem_pending_aborts, __ATOMIC_RELAXED) != 0, 0))
	{
	  workmem_check_pressure_fast ();
	}
      if (qctx->account != NULL)
	{
	  workmem_account_destroy (qctx->account);
	  qctx->account = NULL;
	}
      memseg_boot_free (qctx);
      return;
    }
#endif

  uint64_t leaked_chunks = 0;
  uint64_t leaked_bytes = 0;
  workmem_qctx_shard_t *shard = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  bool force_os = (cur_heap == NULL) || workmem_under_pressure_fast ()
    || (cur_heap->seen_reclaim_epoch != memseg_get_reclaim_epoch ());
  bool caller_holds_nested = false;
  workmem_heap_t *nested_heap = NULL;
#if defined (SERVER_MODE)
  nested_heap = workmem_find_nested_pool (cur_heap, &caller_holds_nested);
#endif
  while (shard != NULL)
    {
      workmem_qctx_shard_t *next = shard->next_shard;
      if (__builtin_expect (__atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED) != NULL
			    || __atomic_load_n (&shard->remote_large_free, __ATOMIC_RELAXED) != NULL, 0))
	{
	  shmem_shard_drain_remote (shard, false);
	}
      leaked_chunks += (uint64_t) shard->local_live_chunks;
      leaked_bytes += (uint64_t) shard->local_live_bytes;

      workmem_heap_t *return_inbox_heap =
	(nested_heap != NULL && shard->origin_heap_tid == nested_heap->heap_tid) ? nested_heap : NULL;
      workmem_qctx_return_shard (qctx, shard, cur_heap, return_inbox_heap, force_os, caller_holds_nested);
      if (!shard->is_inline)
	{
	  memseg_boot_free (shard);
	}
      else
	{
	  /* Reset only non-zero mutable fields so inline_shard can be reused without memset/memseg_fl_init. */
	  shard->owner_tid = 0;
	  shard->qctx = NULL;
	  shard->next_shard = NULL;
	  shard->origin_heap_tid = 0ULL;
	  if (shard->local_live_chunks != 0 || shard->local_live_bytes != 0)
	    {
	      shard->local_live_chunks = 0;
	      shard->local_live_bytes = 0;
	    }
	  shard->next_seg_bytes = WORKMEM_QCTX_FIRST_STEP;
	  shard->next_extent_bytes = WORKMEM_QCTX_MIN_EXTENT_BYTES;
	  if (shard->fl.nonempty_mask != 0 || shard->fl.dv != NULL)
	    {
	      memseg_fl_reset (&shard->fl);
	    }
	}
      shard = next;
    }

  if (cur_heap != NULL && cur_heap->freeable_bytes > WORKMEM_GIVE_BACK_BYTES && workmem_is_near_limit (0))
    {
      memseg_trim_segments (&cur_heap->segments_head, &cur_heap->freeable_bytes, WORKMEM_GIVE_BACK_BYTES, false,
			    workmem_heap_stripe (cur_heap), cur_heap, false);
    }

  if (leaked_chunks > 0)
    {
      er_log_debug (ARG_FILE_LINE,
		    "workmem query_ctx safety-net reclaim: %llu chunks (%llu bytes), abnormal=%u",
		    (unsigned long long) leaked_chunks, (unsigned long long) leaked_bytes,
		    __atomic_load_n (&qctx->abnormal_exit, __ATOMIC_ACQUIRE));
#if !defined (NDEBUG)
      if (__atomic_load_n (&qctx->abnormal_exit, __ATOMIC_ACQUIRE) == 0)
	{
	  assert (leaked_chunks == 0);
	}
#endif
    }

  if (__builtin_expect (workmem_under_pressure_fast ()
			|| __atomic_load_n (&g_workmem_pending_aborts, __ATOMIC_RELAXED) != 0, 0))
    {
      workmem_check_pressure_fast ();
    }

  if (qctx->account != NULL)
    {
      workmem_account_release_or_park (qctx->account, cur_heap);
      qctx->account = NULL;
    }
  if (cur_heap != NULL && cur_heap->spare_qctx == NULL)
    {
      qctx->shards_head = NULL;
      qctx->inline_shard.owner_tid = 0;
      qctx->inline_shard.qctx = NULL;
      cur_heap->spare_qctx = qctx;
      return;
    }
  memseg_boot_free (qctx);
}

workmem_query_ctx_t *
workmem_qctx_create_with_account (int tran_index)
{
  return workmem_qctx_create_with_session_account (tran_index, 0U);
}

workmem_query_ctx_t *
workmem_qctx_create_with_session_account (int tran_index, uint32_t session_id)
{
  workmem_heap_t *cur_heap = workmem_current_thread_heap ();
  workmem_query_account_t *acc = workmem_account_alloc_and_init (cur_heap, tran_index, session_id);
  if (acc == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (workmem_query_account_t));
      return NULL;
    }

  workmem_query_ctx_t *qctx = NULL;
  if (__builtin_expect (cur_heap != NULL && cur_heap->spare_qctx != NULL, 1))
    {
      /* Reused from spare_qctx: shards_head (NULL) and inline_shard_inited are already valid. */
      qctx = cur_heap->spare_qctx;
      cur_heap->spare_qctx = NULL;
      assert (qctx->shards_head == NULL);
    }
  else
    {
      qctx = (workmem_query_ctx_t *) memseg_boot_alloc (sizeof (workmem_query_ctx_t));
      if (qctx == NULL)
	{
	  workmem_account_release_or_park (acc, cur_heap);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (workmem_query_ctx_t));
	  return NULL;
	}
      qctx->shards_head = NULL;
      qctx->inline_shard_inited = 0;
#if !defined (NDEBUG)
      qctx->sys_live_bytes = 0;
      qctx->sys_live_chunks = 0;
#endif
    }
  qctx->active_users = 1U;
  qctx->destroy_pending = 0U;
  qctx->destroyed = 0U;
  qctx->abnormal_exit = 0U;
  qctx->inline_shard_used = 0U;
  if (__builtin_expect (cur_heap != NULL, 1))
    {
      cur_heap->local_qctx_seq = (cur_heap->local_qctx_seq + 1ULL) & ((1ULL << 40) - 1ULL);
      qctx->gen = cur_heap->gen_prefix | cur_heap->local_qctx_seq;
    }
  else
    {
      uint64_t seq = __atomic_fetch_add (&g_next_qctx_gen, 1ULL, __ATOMIC_RELAXED) & ((1ULL << 40) - 1ULL);
      qctx->gen = (seq != 0ULL) ? seq : 1ULL;
    }
  qctx->account = acc;
#if !defined (NDEBUG)
  qctx->use_sys_malloc = prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC);
  assert (qctx->sys_live_bytes == 0 && qctx->sys_live_chunks == 0);
#endif
#if defined (WORKMEM_TRACK_QCTX)
  workmem_qctx_track_start (qctx);
#endif
  return qctx;
}

workmem_query_account_t *
workmem_qctx_get_account (workmem_query_ctx_t * qctx)
{
  return (qctx != NULL) ? qctx->account : NULL;
}

void
workmem_qctx_attach (workmem_query_ctx_t * qctx)
{
  if (qctx == NULL)
    {
      return;
    }
  assert (__atomic_load_n (&qctx->destroyed, __ATOMIC_ACQUIRE) == 0);
  uint32_t prev = __atomic_fetch_add (&qctx->active_users, 1U, __ATOMIC_RELAXED);
  assert (prev >= 1U);
  (void) prev;
}

void
workmem_qctx_adopt_detached_shards (workmem_query_ctx_t * qctx)
{
  if (qctx == NULL)
    {
      return;
    }
#if !defined (NDEBUG)
  if (qctx->use_sys_malloc)
    {
      return;
    }
#endif
  assert (__atomic_load_n (&qctx->active_users, __ATOMIC_ACQUIRE) > 0);
  workmem_heap_t *cur_heap = workmem_current_thread_heap ();
  workmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  if (cur == NULL)
    {
      return;
    }
  uint64_t self = workmem_tid_from_heap (cur_heap);
  while (cur != NULL)
    {
      uint64_t expected = 0;
      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_RELAXED) == 0
	  && __atomic_compare_exchange_n (&cur->owner_tid, &expected, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  shmem_shard_drain_remote_if_needed (cur, false);
	  if (cur->segments_head != NULL)
	    {
	      workmem_heap_splice_empty_segments (cur_heap, &cur->segments_head, &cur->freeable_bytes, false);
	    }
	  if (cur->freeable_bytes > WORKMEM_RETAIN_CAP)
	    {
	      /* what others freed here after the last owner left, as in workmem_qctx_detach () */
	      memseg_trim_after_free (&cur->segments_head, &cur->freeable_bytes, WORKMEM_RETAIN_CAP,
				      workmem_heap_stripe (cur_heap), cur_heap);
	    }
	  if (cur_heap != NULL && cur_heap->last_qctx != qctx)
	    {
	      cur_heap->last_qctx = qctx;
	      cur_heap->last_qctx_gen = qctx->gen;
	      cur_heap->last_shard = cur;
	    }
	}
      cur = cur->next_shard;
    }
}

void
workmem_qctx_detach (workmem_query_ctx_t * qctx)
{
  if (qctx == NULL)
    {
      return;
    }
  workmem_heap_t *cur_heap = workmem_current_thread_heap ();
  if (cur_heap != NULL && cur_heap->last_qctx == qctx)
    {
      cur_heap->last_qctx = NULL;
      cur_heap->last_qctx_gen = 0;
      cur_heap->last_shard = NULL;
    }

#if !defined (NDEBUG)
  if (!qctx->use_sys_malloc)
#endif
    {
      workmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
      if (cur != NULL)
	{
	  uint64_t self = workmem_tid_from_heap (cur_heap);
	  while (cur != NULL)
	    {
	      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_RELAXED) == self)
		{
		  shmem_shard_drain_remote_if_needed (cur, false);
		  if (cur->segments_head != NULL)
		    {
		      workmem_heap_splice_empty_segments (cur_heap, &cur->segments_head, &cur->freeable_bytes, false);
		    }
		  if (cur->freeable_bytes > WORKMEM_RETAIN_CAP)
		    {
		      /* it may wait for the end of the query now */
		      memseg_trim_after_free (&cur->segments_head, &cur->freeable_bytes, WORKMEM_RETAIN_CAP,
					      workmem_heap_stripe (cur_heap), cur_heap);
		    }
		  if (cur_heap != NULL && cur_heap->freeable_bytes > WORKMEM_GIVE_BACK_BYTES
		      && workmem_is_near_limit (0))
		    {
		      memseg_trim_segments (&cur_heap->segments_head, &cur_heap->freeable_bytes,
					    WORKMEM_GIVE_BACK_BYTES, false, workmem_heap_stripe (cur_heap), cur_heap,
					    false);
		    }
		  __atomic_store_n (&cur->owner_tid, 0ULL, __ATOMIC_RELEASE);
		}
	      cur = cur->next_shard;
	    }
	}
    }

  uint32_t prev = __atomic_fetch_sub (&qctx->active_users, 1U, __ATOMIC_ACQ_REL);
  assert (prev >= 1U);
  if (prev == 1U)
    {
      workmem_qctx_destroy_internal (qctx, cur_heap);
    }
}

void
workmem_qctx_mark_abnormal (workmem_query_ctx_t * qctx)
{
  if (qctx != NULL)
    {
      __atomic_store_n (&qctx->abnormal_exit, 1U, __ATOMIC_RELEASE);
    }
}

void
workmem_qctx_destroy (workmem_query_ctx_t * qctx, bool abnormal)
{
  if (qctx == NULL)
    {
      return;
    }
  if (abnormal)
    {
      __atomic_store_n (&qctx->abnormal_exit, 1U, __ATOMIC_RELEASE);
    }
  if (__atomic_exchange_n (&qctx->destroy_pending, 1U, __ATOMIC_ACQ_REL) == 0U)
    {
      uint32_t prev = __atomic_fetch_sub (&qctx->active_users, 1U, __ATOMIC_ACQ_REL);
      assert (prev >= 1U);
      if (prev == 1U)
	{
	  workmem_qctx_destroy_internal (qctx, NULL);
	}
      else
	{
	  /* the last user frees it: this thread must not look at its shard again (workmem_heap_check_reclaim ()) */
	  workmem_heap_t *cur_heap = workmem_current_thread_heap ();
	  if (cur_heap != NULL && cur_heap->last_qctx == qctx)
	    {
	      cur_heap->last_qctx = NULL;
	      cur_heap->last_qctx_gen = 0;
	      cur_heap->last_shard = NULL;
	    }
	}
    }
}

#if !defined (NDEBUG)
static void *
workmem_qctx_alloc_sys (workmem_query_ctx_t * qctx, size_t alignment, size_t size)
{
  void *p = (alignment > 0) ? cub_sys_aligned_alloc (alignment, size, "memseg sys passthrough")
    : cub_sys_malloc (size, "memseg sys passthrough");
  if (p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  memseg_sys_node_t *n = (memseg_sys_node_t *) cub_sys_malloc (sizeof (memseg_sys_node_t), "memseg sys passthrough");
  if (n == NULL)
    {
      cub_sys_free (p, "memseg sys passthrough");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  n->ptr = p;
  n->size = size;
  n->qctx = qctx;
  workmem_sys_qctx_insert (n);
  __atomic_fetch_add (&qctx->sys_live_chunks, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (&qctx->sys_live_bytes, (int64_t) size, __ATOMIC_RELAXED);
  return p;
}
#endif

#if defined (SERVER_MODE) && defined (NDEBUG)
static void shmem_no_owner_warn_once (const char *op, size_t size);
#endif

#if defined (WORKMEM_TRACK_QCTX)
static void *
workmem_qctx_alloc_untracked (workmem_query_ctx_t * qctx, size_t size)
#else
void *
workmem_qctx_alloc (workmem_query_ctx_t * qctx, size_t size)
#endif
{
  if (qctx == NULL)
    {
#if defined (SERVER_MODE)
#if !defined (NDEBUG)
      cub_forbidden_alloc_abort ("qctx == NULL in workmem_qctx_alloc", __FILE__, __LINE__, size);
#else
      shmem_no_owner_warn_once ("workmem_qctx_alloc(NULL)", size);
      void *p = shmem_heap_alloc_unlimited (SHMEM_ID_NO_OWNER, size);
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size > 0 ? size : 1);
	}
      return p;
#endif
#else
      return NULL;
#endif
    }
  if (size == 0)
    {
      size = 1;
    }
  assert (__atomic_load_n (&qctx->active_users, __ATOMIC_ACQUIRE) > 0);

#if !defined (NDEBUG)
  if (qctx->use_sys_malloc)
    {
      return workmem_qctx_alloc_sys (qctx, 0, size);
    }
#endif

  workmem_heap_t *cur_heap = workmem_current_thread_heap ();
  workmem_qctx_shard_t *shard = workmem_qctx_get_or_create_shard (qctx, cur_heap);
  if (shard == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }

  if (__builtin_expect (__atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED) != NULL
			|| __atomic_load_n (&shard->remote_large_free, __ATOMIC_RELAXED) != NULL, 0))
    {
      shmem_shard_drain_remote (shard, false);
    }

  if (__builtin_expect (size > MEMSEG_LARGE_THRESHOLD, 0))
    {
      return memseg_alloc_large (cur_heap, shard, size);
    }

  size_t req_chunk = memseg_align_up (size + sizeof (memseg_chunk_hdr_t), MEMSEG_ALIGN);
  if (req_chunk < MEMSEG_MIN_CHUNK_BYTES)
    {
      req_chunk = MEMSEG_MIN_CHUNK_BYTES;
    }

  if (__builtin_expect (req_chunk > MEMSEG_MAX_EXTENT_BYTES - sizeof (memseg_chunk_hdr_t), 0))
    {
      return memseg_alloc_large (cur_heap, shard, size);
    }

  size_t taken = 0;
  memseg_chunk_hdr_t *hdr = memseg_fl_alloc (&shard->fl, req_chunk, &taken);
  if (__builtin_expect (hdr == NULL, 0))
    {
      MEMSEG_FL_VERIFY (&shard->fl);
      size_t ext_sz = memseg_extent_bytes_for (req_chunk, shard->next_extent_bytes);
      workmem_give_back_before_growth (cur_heap, shard, ext_sz);
      memseg_extent_meta_t *meta =
	memseg_carve_extent (ext_sz, &shard->segments_head, &shard->next_seg_bytes, &shard->freeable_bytes,
			     &shard->mapped_bytes, qctx->account, cur_heap, MEMSEG_KIND_QUERY_CTX);
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      shard->next_extent_bytes = memseg_next_extent_step (MAX (ext_sz, shard->next_extent_bytes));
      meta->qctx_shard = shard;

      meta->prev = NULL;
      meta->next = shard->extents_head;
      if (shard->extents_head != NULL)
	{
	  shard->extents_head->prev = meta;
	}
      shard->extents_head = meta;

      memseg_extent_init_chunks (&shard->fl, meta->base, meta->size);
      hdr = memseg_fl_alloc (&shard->fl, req_chunk, &taken);
      assert (hdr != NULL);
    }

  shard->local_live_chunks++;
  shard->local_live_bytes += taken;
  return (void *) (hdr + 1);
}

#if defined (WORKMEM_TRACK_QCTX)
void *
workmem_qctx_alloc (workmem_query_ctx_t * qctx, size_t size)
{
  void *ptr = workmem_qctx_alloc_untracked (qctx, size);
  if (ptr != NULL)
    {
      workmem_qctx_track (qctx, ptr, size);
    }
  return ptr;
}
#endif

/* ==========================================================================
 * Arenas: Cached Objects Built Once and Dropped Whole
 * ========================================================================== */

#define SHMEM_POOL_UNIT_BYTES	((size_t) 8U * 1024U)
#define SHMEM_POOL_SEG_UNITS	64U	/* one bit each */
#define SHMEM_POOL_SEG_BYTES	(SHMEM_POOL_UNIT_BYTES * SHMEM_POOL_SEG_UNITS)
#define SHMEM_POOL_MAX_SEGS	8192U	/* 4 GiB: over twice the largest plan cache */
#define SHMEM_FPCACHE_MAX_SEGS	1024U	/* 512 MiB for filter predicate cache */
#define SHMEM_POOL_RUNS_AT_ONCE	32

/* Units of the pool that follow each other, or (n_units == 0) a block over a segment with a mapping of its own. */
typedef struct shmem_pool_run shmem_pool_run_t;
struct alignas (16) shmem_pool_run
{
  shmem_pool_run_t *next;
  uint32_t seg;
  uint16_t first;
  uint16_t n_units;
};

typedef struct memseg_own_map
{
  void *raw_base;
  size_t raw_size;
} memseg_own_map_t;

typedef struct shmem_pool_seg
{
  uint64_t free_mask;
  char *base;			/* NULL: the slot has no segment */
  void *raw_base;
  size_t raw_size;
} shmem_pool_seg_t;

typedef struct shmem_pool shmem_pool_t;

struct alignas (16) shmem_arena
{
  shmem_pool_t *pool;
  shmem_pool_run_t *runs;	/* in use; the first one is being filled */
  shmem_pool_run_t *spare;	/* taken ahead of their use */
  char *pos;			/* room left in the first run */
  char *end;
  char *left_pos;		/* the largest room left in the runs before it */
  char *left_end;
  uint32_t n_units;
  size_t own_bytes;		/* mappings of their own */
  size_t held;
  bool closed;
  pthread_mutex_t mutex;	/* shmem_arena_extend () */
#if !defined (NDEBUG)
  void **sys_blocks;		/* use_system_malloc: every block is a malloc of its own */
  uint32_t n_sys_blocks;
  uint32_t cap_sys_blocks;
#endif
};

static_assert (sizeof (shmem_pool_run_t) + sizeof (shmem_arena_t) <= SHMEM_ARENA_HEAD_BYTES, "SHMEM_ARENA_HEAD_BYTES");

/*
 * Reusable arena pool (plan cache and filter predicate cache). What its mutex covers is bounded whatever the number of
 * segments: summary bitmaps, one for each length of a run of free units (1, 2, 4, ... 64 at least), two levels deep.
 */
#define SHMEM_POOL_CLASSES	7
#define SHMEM_POOL_TRIES	8	/* segments looked into for a length between two classes */

typedef struct shmem_pool_index
{
  uint64_t top[SHMEM_POOL_MAX_SEGS / 64 / 64];
  uint64_t word[SHMEM_POOL_MAX_SEGS / 64];
} shmem_pool_index_t;

struct alignas (64) shmem_pool
{
  pthread_mutex_t mutex;
  uint32_t n_slots;		/* slots used so far, holes included */
  uint32_t n_segs;
  uint32_t n_free;		/* free units */
  uint32_t max_segs;
  size_t keep_bytes;		/* an empty segment goes back to the system only when the pool is larger */
  size_t own_bytes;		/* blocks with a mapping of their own; atomic, not under the mutex */
  shmem_pool_seg_t *segs;
  shmem_pool_index_t index[SHMEM_POOL_CLASSES];
  shmem_pool_index_t holes;	/* slots below n_slots without a segment */
};

static shmem_pool_seg_t g_plan_pool_segs[SHMEM_POOL_MAX_SEGS];
static shmem_pool_seg_t g_fpcache_pool_segs[SHMEM_FPCACHE_MAX_SEGS];

/* *INDENT-OFF* */
static shmem_pool_t g_pool = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, SHMEM_POOL_MAX_SEGS, 0, 0, g_plan_pool_segs, {}, {} };
static shmem_pool_t g_fpcache_pool = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, SHMEM_FPCACHE_MAX_SEGS, 0, 0, g_fpcache_pool_segs, {}, {} };
/* *INDENT-ON* */
static memseg_extent_meta_t g_arena_meta;	/* what the side table shows for the memory of every arena */

static inline void
shmem_pool_index_set (shmem_pool_index_t * index, uint32_t slot, bool on)
{
  uint64_t *word = &index->word[slot / 64];
  if (on)
    {
      *word |= (uint64_t) 1 << (slot % 64);
      index->top[slot / 64 / 64] |= (uint64_t) 1 << (slot / 64 % 64);
    }
  else
    {
      *word &= ~((uint64_t) 1 << (slot % 64));
      if (*word == 0)
	{
	  index->top[slot / 64 / 64] &= ~((uint64_t) 1 << (slot / 64 % 64));
	}
    }
}

/* The lowest slot of the index from slot on, -1 when there is none. */
static inline int
shmem_pool_index_next (const shmem_pool_index_t * index, uint32_t max_segs, uint32_t slot)
{
  uint32_t w = slot / 64;
  if (slot >= max_segs)
    {
      return -1;
    }
  uint64_t bits = index->word[w] & (~(uint64_t) 0 << (slot % 64));
  if (bits != 0)
    {
      return (int) (w * 64 + __builtin_ctzll (bits));
    }
  w++;
  uint32_t top_limit = (max_segs + 4095U) / 4096U;
  for (uint32_t t = w / 64; t < top_limit; t++)
    {
      bits = index->top[t] & ((t == w / 64) ? (~(uint64_t) 0 << (w % 64)) : ~(uint64_t) 0);
      if (bits != 0)
	{
	  w = t * 64 + __builtin_ctzll (bits);
	  uint32_t res = w * 64 + (uint32_t) __builtin_ctzll (index->word[w]);
	  return (res < max_segs) ? (int) res : -1;
	}
    }
  return -1;
}

/* Bit c is set when mask has 2^c free units that follow each other. */
static inline uint32_t
shmem_pool_run_classes (uint64_t mask)
{
  uint32_t classes = (mask != 0);
  for (uint32_t c = 1; c < SHMEM_POOL_CLASSES; c++)
    {
      mask &= mask >> (1U << (c - 1));
      classes |= (uint32_t) (mask != 0) << c;
    }
  return classes;
}

static void
shmem_pool_set_mask (shmem_pool_t * pool, uint32_t slot, uint64_t mask)
{
  uint32_t classes = shmem_pool_run_classes (mask);
  uint32_t changed = classes ^ shmem_pool_run_classes (pool->segs[slot].free_mask);

  pool->segs[slot].free_mask = mask;
  while (changed != 0)
    {
      uint32_t c = (uint32_t) __builtin_ctz (changed);
      shmem_pool_index_set (&pool->index[c], slot, (classes >> c) & 1);
      changed &= changed - 1;
    }
}

static bool shmem_try_charge (size_t bytes);
static bool shmem_try_charge_ex (size_t bytes, bool allow_rv_reserve, size_t room);
static void shmem_uncharge (size_t bytes);
static MEMSEG_NOINLINE_COLD bool shmem_reclaim_and_charge (size_t bytes, size_t room);
static bool shmem_count_if_never_refused (size_t bytes);
static bool shmem_count_if_dba_emergency (size_t bytes);

/* Of the last shared allocation of this thread that needed new memory. */
static thread_local bool tl_Shmem_refused = false;
/* Of the last shmem_arena_map () of this thread: shared_memory_limit refused it. Its error waits for
 * shmem_arena_set_error (), as an arena can go on with fewer units than it asked for. */
static thread_local bool tl_Arena_refused = false;

static char *
shmem_arena_map (size_t size, void **raw_base, size_t * raw_size)
{
  tl_Shmem_refused = false;
  tl_Arena_refused = false;
  if (!shmem_try_charge (size) && !shmem_count_if_never_refused (size) && !shmem_reclaim_and_charge (size, 0U)
      && !shmem_count_if_dba_emergency (size))
    {
      tl_Arena_refused = true;
      return NULL;
    }
  char *base = (char *) memseg_os_mmap_aligned (size, raw_base, raw_size);
  if (base == NULL)
    {
      shmem_uncharge (size);
      return NULL;
    }
  __atomic_store_n (&g_arena_meta.heap_kind, (uint8_t) MEMSEG_KIND_ARENA, __ATOMIC_RELAXED);
  if (!memseg_side_table_set_range (base, size, &g_arena_meta))
    {
      memseg_os_munmap (*raw_base, *raw_size);
      shmem_uncharge (size);
      return NULL;
    }
  return base;
}

static void
shmem_arena_unmap (void *base, size_t size, void *raw_base, size_t raw_size)
{
  memseg_side_table_clear_range (base, size);
  memseg_os_munmap (raw_base, raw_size);
  shmem_uncharge (size);
}

static void
shmem_pool_trim_empty (shmem_pool_t * pool)
{
  shmem_pool_seg_t gone[SHMEM_POOL_RUNS_AT_ONCE];
  int n_gone;

  do
    {
      n_gone = 0;
      pthread_mutex_lock (&pool->mutex);
      uint32_t n_slots = pool->n_slots;
      for (uint32_t slot = 0; slot < n_slots && n_gone < SHMEM_POOL_RUNS_AT_ONCE; slot++)
	{
	  shmem_pool_seg_t *seg = &pool->segs[slot];
	  if (seg->base != NULL && seg->free_mask == ~(uint64_t) 0)
	    {
	      gone[n_gone++] = *seg;
	      seg->base = NULL;
	      seg->raw_base = NULL;
	      seg->raw_size = 0;
	      pool->n_segs--;
	      pool->n_free -= SHMEM_POOL_SEG_UNITS;
	      shmem_pool_index_set (&pool->holes, slot, true);
	      shmem_pool_set_mask (pool, slot, 0);
	    }
	}
      pthread_mutex_unlock (&pool->mutex);

      for (int k = 0; k < n_gone; k++)
	{
	  shmem_arena_unmap (gone[k].base, SHMEM_POOL_SEG_BYTES, gone[k].raw_base, gone[k].raw_size);
	}
    }
  while (n_gone == SHMEM_POOL_RUNS_AT_ONCE);
}

static inline uint64_t
shmem_pool_unit_mask (uint32_t first, uint32_t n)
{
  return ((n == SHMEM_POOL_SEG_UNITS) ? ~(uint64_t) 0 : (((uint64_t) 1 << n) - 1)) << first;
}

/* The first run of at least n free units, extended up to want; its length, 0 when there is none. */
static inline uint32_t
shmem_pool_find_run (uint64_t mask, uint32_t n, uint32_t want, uint32_t * first)
{
  uint64_t starts = mask;
  uint32_t have = 1;

  while (have < n && starts != 0)
    {
      uint32_t step = MIN (have, n - have);
      starts &= starts >> step;
      have += step;
    }
  if (starts == 0)
    {
      return 0;
    }
  *first = (uint32_t) __builtin_ctzll (starts);
  uint64_t taken = ~(mask >> *first);
  uint32_t len = (taken == 0) ? SHMEM_POOL_SEG_UNITS : (uint32_t) __builtin_ctzll (taken);
  return MIN (len, want);
}

/* The lowest segment with n free units that follow each other; one between two classes may be missed; -1: none. */
static int
shmem_pool_find_seg (shmem_pool_t * pool, uint32_t n)
{
  uint32_t c = (n <= 1) ? 0 : 32 - (uint32_t) __builtin_clz (n - 1);
  int slot = shmem_pool_index_next (&pool->index[c], pool->max_segs, 0);

  if (slot < 0 && n > 1 && (n & (n - 1)) != 0)
    {
      uint32_t first;
      slot = -1;
      for (int i = 0; i < SHMEM_POOL_TRIES; i++)
	{
	  slot = shmem_pool_index_next (&pool->index[c - 1], pool->max_segs, (uint32_t) (slot + 1));
	  if (slot < 0 || shmem_pool_find_run (pool->segs[slot].free_mask, n, n, &first) != 0)
	    {
	      return slot;
	    }
	}
      return -1;
    }
  return slot;
}

/*
 * shmem_pool_take () - units for an arena, into its spare runs
 *   n_min(in): the first run must have this many units that follow each other
 *   want(in): units in all; less is given when the pool has no more and n_min is served
 */
static void
shmem_pool_take (shmem_arena_t * arena, uint32_t n_min, uint32_t want)
{
  shmem_pool_t *pool = arena->pool;
  struct
  {
    char *at;
    uint32_t seg;
    uint16_t first;
    uint16_t n;
  } got[SHMEM_POOL_RUNS_AT_ONCE];
  shmem_pool_seg_t mapped = { 0, NULL, NULL, 0 };
  uint32_t need = n_min;

  while (true)
    {
      int n_got = 0;

      pthread_mutex_lock (&pool->mutex);
      if (mapped.base != NULL)
	{
	  int slot = shmem_pool_index_next (&pool->holes, pool->max_segs, 0);
	  if (slot >= 0)
	    {
	      shmem_pool_index_set (&pool->holes, (uint32_t) slot, false);
	    }
	  else if (pool->n_slots < pool->max_segs)
	    {
	      slot = (int) pool->n_slots++;
	    }
	  if (slot >= 0)
	    {
	      pool->segs[slot] = mapped;
	      shmem_pool_set_mask (pool, (uint32_t) slot, ~(uint64_t) 0);
	      mapped.base = NULL;
	      pool->n_segs++;
	      pool->n_free += SHMEM_POOL_SEG_UNITS;
	    }
	}
      while (want > 0 && n_got < SHMEM_POOL_RUNS_AT_ONCE)
	{
	  /* all in one run, or else the longest runs there are */
	  uint32_t least = MAX (need, MIN (want, SHMEM_POOL_SEG_UNITS));
	  int slot = shmem_pool_find_seg (pool, least);
	  if (slot < 0 && need > 1)
	    {
	      least = need;
	      slot = shmem_pool_find_seg (pool, least);
	    }
	  for (int c = SHMEM_POOL_CLASSES - 1; slot < 0 && need == 1 && c >= 0; c--)
	    {
	      least = 1U << c;
	      slot = shmem_pool_index_next (&pool->index[c], pool->max_segs, 0);
	    }
	  if (slot < 0)
	    {
	      break;
	    }
	  uint32_t first = 0;
	  uint32_t n = shmem_pool_find_run (pool->segs[slot].free_mask, least, MAX (want, need), &first);
	  assert (n >= need);
	  shmem_pool_set_mask (pool, (uint32_t) slot, pool->segs[slot].free_mask & ~shmem_pool_unit_mask (first, n));
	  pool->n_free -= n;
	  got[n_got].at = pool->segs[slot].base + first * SHMEM_POOL_UNIT_BYTES;
	  got[n_got].seg = (uint32_t) slot;
	  got[n_got].first = (uint16_t) first;
	  got[n_got].n = (uint16_t) n;
	  n_got++;
	  want -= MIN (want, n);
	  need = 1;
	}
      pthread_mutex_unlock (&pool->mutex);

      /* the pages are touched after the mutex is released; the run found first is used first */
      for (int k = n_got - 1; k >= 0; k--)
	{
	  shmem_pool_run_t *run = (shmem_pool_run_t *) got[k].at;
	  run->seg = got[k].seg;
	  run->first = got[k].first;
	  run->n_units = got[k].n;
	  run->next = arena->spare;
	  arena->spare = run;
	}
      if (mapped.base != NULL)
	{
	  shmem_arena_unmap (mapped.base, SHMEM_POOL_SEG_BYTES, mapped.raw_base, mapped.raw_size);
	  return;		/* no slot for a segment */
	}
      if (want == 0 || (n_got > 0 && n_got < SHMEM_POOL_RUNS_AT_ONCE && arena->n_units > 0))
	{
	  return;
	}
      if (n_got == SHMEM_POOL_RUNS_AT_ONCE)
	{
	  continue;
	}
      mapped.base = shmem_arena_map (SHMEM_POOL_SEG_BYTES, &mapped.raw_base, &mapped.raw_size);
      if (mapped.base == NULL)
	{
	  return;
	}
    }
}

/*
 * shmem_pool_put () - runs go back; a segment that becomes empty is returned to the system only above the limit
 */
static void
shmem_pool_put (shmem_pool_t * pool, const shmem_pool_run_t * runs, int n_runs)
{
  shmem_pool_seg_t gone[SHMEM_POOL_RUNS_AT_ONCE];
  int n_gone = 0;

  assert (n_runs <= SHMEM_POOL_RUNS_AT_ONCE);
  pthread_mutex_lock (&pool->mutex);
  for (int k = 0; k < n_runs; k++)
    {
      shmem_pool_seg_t *seg = &pool->segs[runs[k].seg];
      uint64_t mask = shmem_pool_unit_mask (runs[k].first, runs[k].n_units);

      assert ((seg->free_mask & mask) == 0);
      mask |= seg->free_mask;
      pool->n_free += runs[k].n_units;
      if (mask == ~(uint64_t) 0
	  && (pool->n_segs * SHMEM_POOL_SEG_BYTES + __atomic_load_n (&pool->own_bytes, __ATOMIC_RELAXED)
	      > pool->keep_bytes))
	{
	  gone[n_gone++] = *seg;
	  mask = 0;
	  pool->n_segs--;
	  pool->n_free -= SHMEM_POOL_SEG_UNITS;
	  shmem_pool_index_set (&pool->holes, runs[k].seg, true);
	}
      shmem_pool_set_mask (pool, runs[k].seg, mask);
    }
  pthread_mutex_unlock (&pool->mutex);

  for (int k = 0; k < n_gone; k++)
    {
      shmem_arena_unmap (gone[k].base, SHMEM_POOL_SEG_BYTES, gone[k].raw_base, gone[k].raw_size);
    }
}

void
shmem_set_pool_limit (size_t limit_bytes)
{
  pthread_mutex_lock (&g_pool.mutex);
  g_pool.keep_bytes = limit_bytes;
  pthread_mutex_unlock (&g_pool.mutex);
}

size_t
shmem_get_pool_bytes (size_t * free_bytes)
{
  *free_bytes = __atomic_load_n (&g_pool.n_free, __ATOMIC_RELAXED) * SHMEM_POOL_UNIT_BYTES;
  return __atomic_load_n (&g_pool.n_segs, __ATOMIC_RELAXED) * SHMEM_POOL_SEG_BYTES
    + __atomic_load_n (&g_pool.own_bytes, __ATOMIC_RELAXED);
}

void
shmem_set_fpcache_pool_limit (size_t limit_bytes)
{
  pthread_mutex_lock (&g_fpcache_pool.mutex);
  g_fpcache_pool.keep_bytes = limit_bytes;
  pthread_mutex_unlock (&g_fpcache_pool.mutex);
}

size_t
shmem_get_fpcache_pool_bytes (size_t * free_bytes)
{
  *free_bytes = __atomic_load_n (&g_fpcache_pool.n_free, __ATOMIC_RELAXED) * SHMEM_POOL_UNIT_BYTES;
  return __atomic_load_n (&g_fpcache_pool.n_segs, __ATOMIC_RELAXED) * SHMEM_POOL_SEG_BYTES
    + __atomic_load_n (&g_fpcache_pool.own_bytes, __ATOMIC_RELAXED);
}

static inline uint32_t
shmem_arena_units (size_t bytes)
{
  return (uint32_t) ((bytes + sizeof (shmem_pool_run_t) + SHMEM_POOL_UNIT_BYTES - 1) / SHMEM_POOL_UNIT_BYTES);
}

/* A block over a segment. */
static void *
shmem_arena_alloc_own (shmem_arena_t * arena, size_t size)
{
  void *raw_base;
  size_t raw_size;
  size_t map = memseg_align_up (size + sizeof (shmem_pool_run_t) + sizeof (memseg_own_map_t), MEMSEG_GRANULE_SIZE);
  char *base = shmem_arena_map (map, &raw_base, &raw_size);

  if (base == NULL)
    {
      return NULL;
    }
  shmem_pool_run_t *run = (shmem_pool_run_t *) base;
  memseg_own_map_t *own = (memseg_own_map_t *) (base + map - sizeof (memseg_own_map_t));
  own->raw_base = raw_base;
  own->raw_size = raw_size;
  run->n_units = 0;
  run->seg = (uint32_t) (map >> MEMSEG_GRANULE_SHIFT);
  if (arena->runs == NULL)
    {
      run->next = NULL;
      arena->runs = run;
    }
  else
    {
      run->next = arena->runs->next;	/* the first run stays the one being filled */
      arena->runs->next = run;
    }
  arena->own_bytes += map;
  __atomic_fetch_add (&arena->pool->own_bytes, map, __ATOMIC_RELAXED);
  return run + 1;
}

static void shmem_arena_return_unused (shmem_arena_t * arena);

static void
shmem_arena_set_error (const char *file, int line, size_t size)
{
  if (tl_Arena_refused)
    {
      shmem_set_limit_error (file, line, size);
    }
  shmem_set_alloc_error (file, line, size);
}

static void *
shmem_arena_get (shmem_arena_t * arena, size_t size, size_t align)
{
  if (arena == NULL)
    {
      return NULL;
    }
  if (size == 0)
    {
      size = 1;
    }
#if !defined (NDEBUG)
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      if (arena->n_sys_blocks >= arena->cap_sys_blocks)
	{
	  uint32_t new_cap = (arena->cap_sys_blocks == 0U) ? 16U : (arena->cap_sys_blocks * 2U);
	  if (new_cap <= arena->cap_sys_blocks)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	      return NULL;
	    }
	  void **blocks = (void **) cub_sys_realloc (arena->sys_blocks, (size_t) new_cap * sizeof (void *),
						     "memseg sys passthrough");
	  if (blocks == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	      return NULL;
	    }
	  arena->sys_blocks = blocks;
	  arena->cap_sys_blocks = new_cap;
	}
      void *p = cub_sys_malloc (size, "memseg sys passthrough");
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      arena->sys_blocks[arena->n_sys_blocks++] = p;
      arena->held += size;
      return p;
    }
#endif
  size = memseg_align_up (size, 8);

  char *p = (char *) memseg_align_up ((size_t) arena->pos, align);
  if (__builtin_expect (arena->end - p >= (ptrdiff_t) size && arena->pos != NULL, 1))
    {
      arena->pos = p + size;
      return p;
    }
  p = (char *) memseg_align_up ((size_t) arena->left_pos, align);
  if (arena->left_pos != NULL && arena->left_end - p >= (ptrdiff_t) size)
    {
      arena->left_pos = p + size;
      return p;
    }
  if (shmem_arena_units (size) > SHMEM_POOL_SEG_UNITS)
    {
      p = (char *) shmem_arena_alloc_own (arena, size);
      if (p == NULL)
	{
	  shmem_arena_set_error (ARG_FILE_LINE, size);
	}
      return p;
    }

  /* the next run: one taken ahead that the block fits, or a new one */
  shmem_pool_run_t **link = &arena->spare;
  while (*link != NULL && (*link)->n_units * SHMEM_POOL_UNIT_BYTES < size + sizeof (shmem_pool_run_t))
    {
      link = &(*link)->next;
    }
  if (*link == NULL)
    {
      uint32_t n = shmem_arena_units (size);
      shmem_pool_run_t *before = arena->spare;
      arena->spare = NULL;
      shmem_pool_take (arena, n, MAX (n, arena->n_units / 4 + 1));
      link = &arena->spare;
      while (*link != NULL && (*link)->n_units < n)
	{
	  link = &(*link)->next;
	}
      shmem_pool_run_t **last = &arena->spare;
      while (*last != NULL)
	{
	  last = &(*last)->next;
	}
      *last = before;
      if (*link == NULL || (*link)->n_units < n)
	{
	  shmem_arena_set_error (ARG_FILE_LINE, size);
	  return NULL;
	}
    }
  shmem_pool_run_t *run = *link;
  *link = run->next;
  if (arena->end - arena->pos > arena->left_end - arena->left_pos)
    {
      arena->left_pos = arena->pos;
      arena->left_end = arena->end;
    }
  run->next = arena->runs;
  arena->runs = run;
  arena->n_units += run->n_units;
  p = (char *) (run + 1);
  arena->pos = p + size;
  arena->end = (char *) run + run->n_units * SHMEM_POOL_UNIT_BYTES;
  return p;
}

/*
 * shmem_arena_alloc () -
 *   align(in): 8 or 16
 */
void *
shmem_arena_alloc (shmem_arena_t * arena, size_t size, size_t align)
{
  assert (!arena->closed);	/* what is added after the build would pile up with every execution */
  return shmem_arena_get (arena, size, align);
}

/*
 * shmem_arena_extend () - memory for a part of the object that is built later, once in the object's life
 *
 * Note: the threads of one execution may build different parts at the same time.
 */
void *
shmem_arena_extend (shmem_arena_t * arena, size_t size)
{
  assert (arena->closed);
  pthread_mutex_lock (&arena->mutex);
  size_t before = arena->n_units * SHMEM_POOL_UNIT_BYTES + arena->own_bytes;
  void *p = shmem_arena_get (arena, size, MEMSEG_ALIGN);
  shmem_arena_return_unused (arena);
  arena->held += arena->n_units * SHMEM_POOL_UNIT_BYTES + arena->own_bytes - before;
  pthread_mutex_unlock (&arena->mutex);
  return p;
}

/* Gives back the pool's runs of a chain and unmaps the others. */
static void
shmem_arena_put_chain (shmem_pool_t * pool, shmem_pool_run_t * chain)
{
  shmem_pool_run_t batch[SHMEM_POOL_RUNS_AT_ONCE];
  int n = 0;

  while (chain != NULL)
    {
      shmem_pool_run_t *next = chain->next;
      if (chain->n_units == 0)
	{
	  size_t map = (size_t) chain->seg << MEMSEG_GRANULE_SHIFT;
	  memseg_own_map_t own = *(memseg_own_map_t *) ((char *) chain + map - sizeof (memseg_own_map_t));
	  shmem_arena_unmap (chain, map, own.raw_base, own.raw_size);
	  __atomic_fetch_sub (&pool->own_bytes, map, __ATOMIC_RELAXED);
	}
      else
	{
	  batch[n++] = *chain;
	}
      if (n == SHMEM_POOL_RUNS_AT_ONCE || (next == NULL && n > 0))
	{
	  shmem_pool_put (pool, batch, n);
	  n = 0;
	}
      chain = next;
    }
}

/* The units after the last block and those taken ahead go back. */
static void
shmem_arena_return_unused (shmem_arena_t * arena)
{
  if (arena->pos != NULL)
    {
      shmem_pool_run_t *run = arena->runs;
      uint32_t used = (uint32_t) (((size_t) (arena->pos - (char *) run) + SHMEM_POOL_UNIT_BYTES - 1)
				  / SHMEM_POOL_UNIT_BYTES);
      if (used < run->n_units)
	{
	  shmem_pool_run_t *rest = (shmem_pool_run_t *) ((char *) run + used * SHMEM_POOL_UNIT_BYTES);
	  rest->seg = run->seg;
	  rest->first = (uint16_t) (run->first + used);
	  rest->n_units = (uint16_t) (run->n_units - used);
	  rest->next = arena->spare;
	  arena->spare = rest;
	  arena->n_units -= rest->n_units;
	  run->n_units = (uint16_t) used;
	  arena->end = (char *) run + used * SHMEM_POOL_UNIT_BYTES;
	}
    }
  shmem_arena_put_chain (arena->pool, arena->spare);
  arena->spare = NULL;
}

static shmem_arena_t *
shmem_arena_create_in_pool (shmem_pool_t * pool, size_t expected_bytes)
{
  shmem_arena_t building = { };	/* the arena is its own first block */
  building.pool = pool;

#if !defined (NDEBUG)
  if (!prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
#endif
    {
      shmem_pool_take (&building, 1, (uint32_t) ((MAX (expected_bytes, 1) + SHMEM_POOL_UNIT_BYTES - 1)
						 / SHMEM_POOL_UNIT_BYTES));
    }
  shmem_arena_t *arena = (shmem_arena_t *) shmem_arena_get (&building, sizeof (shmem_arena_t), MEMSEG_ALIGN);
  if (arena == NULL)
    {
      shmem_arena_put_chain (pool, building.spare);
#if !defined (NDEBUG)
      cub_sys_free (building.sys_blocks, "memseg sys passthrough");
#endif
      return NULL;
    }
  *arena = building;
  pthread_mutex_init (&arena->mutex, NULL);
  return arena;
}

shmem_arena_t *
shmem_arena_create_limited (size_t expected_bytes)
{
  return shmem_arena_create_in_pool (&g_pool, expected_bytes);
}

shmem_arena_t *
shmem_fpcache_arena_create_limited (size_t expected_bytes)
{
  return shmem_arena_create_in_pool (&g_fpcache_pool, expected_bytes);
}

/*
 * shmem_arena_close () - the object is built and is only read from here on; units that were not used go back
 */
void
shmem_arena_close (shmem_arena_t * arena)
{
  assert (!arena->closed);
  arena->closed = true;
  shmem_arena_return_unused (arena);
  arena->held += arena->n_units * SHMEM_POOL_UNIT_BYTES + arena->own_bytes;
}

/* What the arena took: whole units and mappings, their unused ends included. */
size_t
shmem_arena_get_held_bytes (const shmem_arena_t * arena)
{
  return arena->held;
}

void
shmem_arena_destroy (shmem_arena_t * arena)
{
  if (!arena->closed)
    {
      shmem_arena_close (arena);	/* the build failed */
    }
  pthread_mutex_destroy (&arena->mutex);

  shmem_pool_run_t *runs = arena->runs;	/* the arena goes with its first run */
  shmem_pool_t *pool = arena->pool;
#if !defined (NDEBUG)
  void **sys_blocks = arena->sys_blocks;
  uint32_t n_sys_blocks = arena->n_sys_blocks;
  for (uint32_t i = 0; i < n_sys_blocks; i++)
    {
      cub_sys_free (sys_blocks[i], "memseg sys passthrough");
    }
  cub_sys_free (sys_blocks, "memseg sys passthrough");
  for (shmem_pool_run_t * run = runs; run != NULL; run = run->next)
    {
      memset ((void *) (run + 1), MEMSEG_POISON_BYTE,
	      (run->n_units == 0 ? ((size_t) run->seg << MEMSEG_GRANULE_SHIFT) - sizeof (memseg_own_map_t)
	       : run->n_units * SHMEM_POOL_UNIT_BYTES) - sizeof (shmem_pool_run_t));
    }
#endif
  shmem_arena_put_chain (pool, runs);
}

/* ==========================================================================
 * Session Heap (Owner 3): 4 KiB Home Unit + Overflow Extents, Used-Bytes Accounting
 * ========================================================================== */

typedef struct workmem_session_sys_node
{
  struct workmem_session_sys_node *next;
  void *ptr;
  size_t size;
} workmem_session_sys_node_t;

struct alignas (64) workmem_session_heap
{
  uint32_t ext_kind;		/* MEMSEG_EXT_SESSION (must stay at offset 0 for memseg_ext_hdr_t) */
  uint32_t stripe;
  pthread_mutex_t mutex;	/* leaf lock */
  workmem_query_account_t *account;
  memseg_extent_meta_t *extents_head;	/* 64 KiB..1 MiB overflow extents */
  memseg_extent_meta_t *large_head;	/* > 1 MiB blocks */
  memseg_extent_meta_t *empty_extent;	/* at most 1 empty overflow extent kept (0 under pressure) */
  size_t next_extent_bytes;
  size_t mapped_bytes;		/* 4096 + overflow extents + large blocks */
  size_t live_bytes;		/* exact in-use chunk bytes (counted in account->untunable_bytes) */
  memseg_freelist_t fl;
  uint32_t home_seg;
  uint16_t home_unit;
  uint16_t use_sys_malloc;
#if !defined (NDEBUG)
  workmem_session_sys_node_t *sys_head;
#endif
};

static_assert (sizeof (workmem_session_heap_t) <= 1024U, "workmem_session_heap_t fits in 4 KiB home unit");

typedef struct workmem_small_seg
{
  uint64_t free_mask;
  char *base;
  void *raw_base;
  size_t raw_size;
} workmem_small_seg_t;

/* *INDENT-OFF* */
static struct alignas (64) workmem_session_small_pool
{
  pthread_mutex_t mutex;
  uint32_t n_slots;
  uint32_t n_segs;
  uint32_t n_free;
} g_session_small_pool = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0 };
/* *INDENT-ON* */

static workmem_small_seg_t g_session_small_segs[WORKMEM_SESSION_SMALL_MAX_SEGS];
static memseg_extent_meta_t g_session_small_meta;

static workmem_query_account_t *
workmem_session_get_account_internal (const workmem_session_heap_t * sheap)
{
  return (sheap != NULL) ? sheap->account : NULL;
}

static void *
workmem_session_small_take (uint32_t * seg_out, uint16_t * unit_out)
{
  workmem_small_seg_t mapped = { 0, NULL, NULL, 0 };

  while (true)
    {
      pthread_mutex_lock (&g_session_small_pool.mutex);
      if (mapped.base != NULL)
	{
	  uint32_t slot = WORKMEM_SESSION_SMALL_MAX_SEGS;
	  for (uint32_t i = 0; i < g_session_small_pool.n_slots; i++)
	    {
	      if (g_session_small_segs[i].base == NULL)
		{
		  slot = i;
		  break;
		}
	    }
	  if (slot == WORKMEM_SESSION_SMALL_MAX_SEGS && g_session_small_pool.n_slots < WORKMEM_SESSION_SMALL_MAX_SEGS)
	    {
	      slot = g_session_small_pool.n_slots++;
	    }
	  if (slot < WORKMEM_SESSION_SMALL_MAX_SEGS)
	    {
	      g_session_small_segs[slot] = mapped;
	      g_session_small_segs[slot].free_mask = ~(uint64_t) 0;
	      g_session_small_pool.n_segs++;
	      g_session_small_pool.n_free += WORKMEM_SESSION_SMALL_SEG_UNITS;
	      mapped.base = NULL;
	    }
	}
      for (uint32_t i = 0; i < g_session_small_pool.n_slots; i++)
	{
	  if (g_session_small_segs[i].base != NULL && g_session_small_segs[i].free_mask != 0)
	    {
	      uint32_t bit = (uint32_t) __builtin_ctzll (g_session_small_segs[i].free_mask);
	      g_session_small_segs[i].free_mask &= ~((uint64_t) 1 << bit);
	      g_session_small_pool.n_free--;
	      void *unit = g_session_small_segs[i].base + (size_t) bit * WORKMEM_SESSION_SMALL_UNIT_BYTES;
	      pthread_mutex_unlock (&g_session_small_pool.mutex);
	      *seg_out = i;
	      *unit_out = (uint16_t) bit;
	      return unit;
	    }
	}
      pthread_mutex_unlock (&g_session_small_pool.mutex);

      if (mapped.base != NULL)
	{
	  memseg_side_table_clear_range (mapped.base, WORKMEM_SESSION_SMALL_SEG_BYTES);
	  memseg_os_munmap (mapped.raw_base, mapped.raw_size);
	  return NULL;
	}
      mapped.base =
	(char *) memseg_os_mmap_aligned (WORKMEM_SESSION_SMALL_SEG_BYTES, &mapped.raw_base, &mapped.raw_size);
      if (mapped.base == NULL)
	{
	  return NULL;
	}
      __atomic_store_n (&g_session_small_meta.heap_kind, (uint8_t) MEMSEG_KIND_SESSION_SMALL, __ATOMIC_RELAXED);
      if (!memseg_side_table_set_range (mapped.base, WORKMEM_SESSION_SMALL_SEG_BYTES, &g_session_small_meta))
	{
	  memseg_os_munmap (mapped.raw_base, mapped.raw_size);
	  return NULL;
	}
    }
}

static void
workmem_session_small_put (uint32_t seg_idx, uint16_t unit_idx)
{
  workmem_small_seg_t gone = { 0, NULL, NULL, 0 };
  bool pressure = workmem_under_pressure_fast ();

  pthread_mutex_lock (&g_session_small_pool.mutex);
  workmem_small_seg_t *seg = &g_session_small_segs[seg_idx];
  uint64_t bit = (uint64_t) 1 << unit_idx;
  assert (seg->base != NULL && (seg->free_mask & bit) == 0);
  seg->free_mask |= bit;
  g_session_small_pool.n_free++;
  size_t keep = pressure ? 0U : WORKMEM_SESSION_SMALL_KEEP_BYTES;
  if (seg->free_mask == ~(uint64_t) 0 && g_session_small_pool.n_segs * WORKMEM_SESSION_SMALL_SEG_BYTES > keep)
    {
      gone = *seg;
      seg->base = NULL;
      seg->free_mask = 0;
      g_session_small_pool.n_segs--;
      g_session_small_pool.n_free -= WORKMEM_SESSION_SMALL_SEG_UNITS;
    }
  pthread_mutex_unlock (&g_session_small_pool.mutex);

  if (gone.base != NULL)
    {
      memseg_side_table_clear_range (gone.base, WORKMEM_SESSION_SMALL_SEG_BYTES);
      memseg_os_munmap (gone.raw_base, gone.raw_size);
    }
}

static inline void
workmem_session_account_delta_locked (workmem_session_heap_t * sheap, int64_t live_delta, int64_t freeable_delta)
{
  size_t stripe = (size_t) sheap->stripe;
  if (live_delta != 0)
    {
      workmem_add_untunable (sheap->account, live_delta, stripe);
      workmem_add_session_live (live_delta, stripe);
    }
  if (freeable_delta != 0)
    {
      workmem_add_freeable (freeable_delta, stripe);
    }
}

workmem_session_heap_t *
workmem_session_heap_create (workmem_query_account_t * account)
{
  uint32_t seg_idx = 0;
  uint16_t unit_idx = 0;
  void *unit = workmem_session_small_take (&seg_idx, &unit_idx);
  if (unit == NULL)
    {
      return NULL;
    }
  workmem_session_heap_t *sheap = (workmem_session_heap_t *) unit;
  memset (sheap, 0, sizeof (workmem_session_heap_t));
  sheap->ext_kind = MEMSEG_EXT_SESSION;
  sheap->stripe = (account != NULL) ? (uint32_t) (account->session_id % MEMSEG_STAT_STRIPES) : 0U;
  pthread_mutex_init (&sheap->mutex, NULL);
  sheap->account = account;
  if (account != NULL)
    {
      workmem_account_bind_ref (account);
    }
  sheap->next_extent_bytes = MEMSEG_MIN_EXTENT_BYTES;
  sheap->mapped_bytes = WORKMEM_SESSION_SMALL_UNIT_BYTES;
  sheap->live_bytes = 0;
  sheap->home_seg = seg_idx;
  sheap->home_unit = unit_idx;
#if !defined (NDEBUG)
  sheap->use_sys_malloc = __atomic_load_n (&g_memseg_use_sys_malloc, __ATOMIC_RELAXED) ? 1U : 0U;
#endif
  memseg_fl_init (&sheap->fl);
  size_t hdr_off = memseg_align_up (sizeof (workmem_session_heap_t), MEMSEG_ALIGN);
  memseg_extent_init_chunks (&sheap->fl, (char *) sheap + hdr_off, WORKMEM_SESSION_SMALL_UNIT_BYTES - hdr_off);
  workmem_add_freeable ((int64_t) WORKMEM_SESSION_SMALL_UNIT_BYTES, (size_t) sheap->stripe);
  return sheap;
}

static void
workmem_session_unlink_ext (memseg_extent_meta_t ** head, memseg_extent_meta_t * meta)
{
  if (meta->prev != NULL)
    {
      meta->prev->next = meta->next;
    }
  else
    {
      *head = meta->next;
    }
  if (meta->next != NULL)
    {
      meta->next->prev = meta->prev;
    }
  meta->prev = NULL;
  meta->next = NULL;
}

static void workmem_session_free_meta (workmem_session_heap_t * sheap, memseg_extent_meta_t * meta, void *ptr);

static void *
workmem_session_alloc_large (workmem_session_heap_t * sheap, size_t size)
{
  size_t map_sz = memseg_align_up (size, MEMSEG_GRANULE_SIZE);
  void *raw_base = NULL;
  size_t raw_size = 0;
  void *base = memseg_os_mmap_aligned (map_sz, &raw_base, &raw_size);
  if (base == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  memseg_extent_meta_t *meta = (memseg_extent_meta_t *) memseg_boot_calloc (sizeof (memseg_extent_meta_t));
  if (meta == NULL)
    {
      memseg_os_munmap (raw_base, raw_size);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  meta->heap_kind = MEMSEG_KIND_SESSION;
  meta->base = base;
  meta->size = map_sz;
  meta->ext_owner = sheap;
  meta->owner_heap = (workmem_heap_t *) raw_base;
  meta->seg_granule_offset = (uint32_t) (raw_size >> 12);
  if (!memseg_side_table_set_range (base, map_sz, meta))
    {
      memseg_boot_free (meta);
      memseg_os_munmap (raw_base, raw_size);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  pthread_mutex_lock (&sheap->mutex);
  meta->prev = NULL;
  meta->next = sheap->large_head;
  if (sheap->large_head != NULL)
    {
      sheap->large_head->prev = meta;
    }
  sheap->large_head = meta;
  sheap->mapped_bytes += map_sz;
  sheap->live_bytes += map_sz;
  workmem_session_account_delta_locked (sheap, (int64_t) map_sz, 0);
  pthread_mutex_unlock (&sheap->mutex);
  workmem_check_growth_fast (sheap->account, map_sz);
  if (__builtin_expect (workmem_must_refuse (sheap->account), 0))
    {
      workmem_session_free_meta (sheap, meta, base);
      workmem_set_limit_error (ARG_FILE_LINE, size);
      return NULL;
    }
  return base;
}

#if !defined (NDEBUG)
static void *
workmem_session_alloc_sys (workmem_session_heap_t * sheap, size_t alignment, size_t size)
{
  void *p = (alignment > 0) ? cub_sys_aligned_alloc (alignment, size, "memseg sys passthrough")
    : cub_sys_malloc (size, "memseg sys passthrough");
  workmem_session_sys_node_t *n =
    (p != NULL) ? (workmem_session_sys_node_t *) memseg_boot_alloc (sizeof (workmem_session_sys_node_t)) : NULL;
  if (p == NULL || n == NULL)
    {
      cub_sys_free (p, "memseg sys passthrough");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  n->ptr = p;
  n->size = size;
  pthread_mutex_lock (&sheap->mutex);
  n->next = sheap->sys_head;
  sheap->sys_head = n;
  sheap->live_bytes += size;
  workmem_session_account_delta_locked (sheap, (int64_t) size, 0);
  pthread_mutex_unlock (&sheap->mutex);
  return p;
}
#endif

void *
workmem_session_alloc (workmem_session_heap_t * sheap, size_t size)
{
  if (sheap == NULL)
    {
      return NULL;
    }
  if (size == 0)
    {
      size = 1;
    }
#if !defined (NDEBUG)
  if (sheap->use_sys_malloc)
    {
      return workmem_session_alloc_sys (sheap, 0, size);
    }
#endif
  if (size > MEMSEG_LARGE_THRESHOLD)
    {
      return workmem_session_alloc_large (sheap, size);
    }
  size_t req_chunk = memseg_align_up (size + sizeof (memseg_chunk_hdr_t), MEMSEG_ALIGN);
  if (req_chunk < MEMSEG_MIN_CHUNK_BYTES)
    {
      req_chunk = MEMSEG_MIN_CHUNK_BYTES;
    }
  if (req_chunk > MEMSEG_MAX_EXTENT_BYTES - sizeof (memseg_chunk_hdr_t))
    {
      return workmem_session_alloc_large (sheap, size);
    }

  pthread_mutex_lock (&sheap->mutex);
  size_t taken = 0;
  memseg_chunk_hdr_t *hdr = memseg_fl_alloc_reuse (&sheap->fl, req_chunk, &taken);
  if (hdr != NULL)
    {
      sheap->live_bytes += taken;
      workmem_session_account_delta_locked (sheap, (int64_t) taken, -((int64_t) taken));
      pthread_mutex_unlock (&sheap->mutex);
      return (void *) (hdr + 1);
    }
  size_t ext_sz = memseg_extent_bytes_for (req_chunk, sheap->next_extent_bytes);
  pthread_mutex_unlock (&sheap->mutex);

  void *raw_base = NULL;
  size_t raw_size = 0;
  void *base = memseg_os_mmap_aligned (ext_sz, &raw_base, &raw_size);
  if (base == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  memseg_extent_meta_t *meta = (memseg_extent_meta_t *) memseg_boot_calloc (sizeof (memseg_extent_meta_t));
  if (meta == NULL)
    {
      memseg_os_munmap (raw_base, raw_size);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  meta->heap_kind = MEMSEG_KIND_SESSION;
  meta->base = base;
  meta->size = ext_sz;
  meta->ext_owner = sheap;
  meta->owner_heap = (workmem_heap_t *) raw_base;
  meta->seg_granule_offset = (uint32_t) (raw_size >> 12);
  if (!memseg_side_table_set_range (base, ext_sz, meta))
    {
      memseg_boot_free (meta);
      memseg_os_munmap (raw_base, raw_size);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }

  pthread_mutex_lock (&sheap->mutex);
  sheap->next_extent_bytes = memseg_next_extent_step (MAX (ext_sz, sheap->next_extent_bytes));
  meta->prev = NULL;
  meta->next = sheap->extents_head;
  if (sheap->extents_head != NULL)
    {
      sheap->extents_head->prev = meta;
    }
  sheap->extents_head = meta;
  memseg_extent_init_chunks (&sheap->fl, meta->base, meta->size);
  hdr = memseg_fl_alloc_reuse (&sheap->fl, req_chunk, &taken);
  assert (hdr != NULL);
  sheap->mapped_bytes += ext_sz;
  sheap->live_bytes += taken;
  workmem_session_account_delta_locked (sheap, (int64_t) taken, (int64_t) (ext_sz - taken));
  pthread_mutex_unlock (&sheap->mutex);
  workmem_check_growth_fast (sheap->account, ext_sz);
  return (void *) (hdr + 1);
}

static void
workmem_session_free_meta (workmem_session_heap_t * sheap, memseg_extent_meta_t * meta, void *ptr)
{
  void *unmap_raw = NULL;
  size_t unmap_sz = 0;
  memseg_extent_meta_t *free_meta = NULL;

  if (meta == NULL)
    {
      pthread_mutex_lock (&sheap->mutex);
      memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
      size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
      if (memseg_chunk_release (&sheap->fl, hdr))
	{
	  size_t hdr_off = memseg_align_up (sizeof (workmem_session_heap_t), MEMSEG_ALIGN);
	  memseg_fl_reinsert_extent (&sheap->fl, (char *) sheap + hdr_off);
	}
      assert (sheap->live_bytes >= csz);
      sheap->live_bytes -= csz;
      workmem_session_account_delta_locked (sheap, -((int64_t) csz), (int64_t) csz);
      pthread_mutex_unlock (&sheap->mutex);
      return;
    }

  pthread_mutex_lock (&sheap->mutex);
  if (ptr == meta->base)
    {
      workmem_session_unlink_ext (&sheap->large_head, meta);
      memseg_side_table_clear_range (meta->base, meta->size);
      sheap->mapped_bytes -= meta->size;
      sheap->live_bytes -= meta->size;
      workmem_session_account_delta_locked (sheap, -((int64_t) meta->size), 0);
      unmap_raw = meta->owner_heap;
      unmap_sz = (size_t) meta->seg_granule_offset << 12;
      free_meta = meta;
    }
  else
    {
      memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
      size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
      bool ext_empty = memseg_chunk_release (&sheap->fl, hdr);
      assert (sheap->live_bytes >= csz);
      sheap->live_bytes -= csz;
      workmem_session_account_delta_locked (sheap, -((int64_t) csz), (int64_t) csz);
      if (ext_empty)
	{
	  bool pressure = workmem_under_pressure_fast ();
	  if (!pressure && (sheap->empty_extent == NULL || sheap->empty_extent == meta
			    || !memseg_extent_is_empty (sheap->empty_extent)))
	    {
	      sheap->empty_extent = meta;
	      memseg_fl_reinsert_extent (&sheap->fl, meta->base);
	    }
	  else
	    {
	      if (sheap->empty_extent == meta)
		{
		  sheap->empty_extent = NULL;
		}
	      workmem_session_unlink_ext (&sheap->extents_head, meta);
	      memseg_side_table_clear_range (meta->base, meta->size);
	      sheap->mapped_bytes -= meta->size;
	      workmem_session_account_delta_locked (sheap, 0, -((int64_t) meta->size));
	      unmap_raw = meta->owner_heap;
	      unmap_sz = (size_t) meta->seg_granule_offset << 12;
	      free_meta = meta;
	    }
	}
    }
  pthread_mutex_unlock (&sheap->mutex);

  if (free_meta != NULL)
    {
      memseg_os_munmap (unmap_raw, unmap_sz);
      memseg_boot_free (free_meta);
    }
}

void
workmem_session_free (workmem_session_heap_t * sheap, void *ptr)
{
  if (ptr == NULL)
    {
      return;
    }
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  if (meta != NULL && meta->heap_kind == MEMSEG_KIND_SESSION_SMALL)
    {
      workmem_session_heap_t *owner = (workmem_session_heap_t *) ((uintptr_t) ptr & ~WORKMEM_SESSION_SMALL_UNIT_MASK);
      memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
      if (__builtin_expect ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0, 0))
	{
	  ptr = (char *) ptr - hdr->prev_size;
	}
      workmem_session_free_meta (owner, NULL, ptr);
      return;
    }
  if (meta != NULL && meta->heap_kind == MEMSEG_KIND_SESSION)
    {
      workmem_session_heap_t *owner = (workmem_session_heap_t *) meta->ext_owner;
      if (ptr != meta->base)
	{
	  memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
	  if (__builtin_expect ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0, 0))
	    {
	      ptr = (char *) ptr - hdr->prev_size;
	    }
	}
      workmem_session_free_meta (owner, meta, ptr);
      return;
    }
#if !defined (NDEBUG)
  if (sheap != NULL && sheap->use_sys_malloc)
    {
      pthread_mutex_lock (&sheap->mutex);
      workmem_session_sys_node_t **pp = &sheap->sys_head;
      while (*pp != NULL && (*pp)->ptr != ptr)
	{
	  pp = &(*pp)->next;
	}
      workmem_session_sys_node_t *n = *pp;
      if (n != NULL)
	{
	  *pp = n->next;
	  sheap->live_bytes -= n->size;
	  workmem_session_account_delta_locked (sheap, -((int64_t) n->size), 0);
	}
      pthread_mutex_unlock (&sheap->mutex);
      if (n != NULL)
	{
	  memseg_boot_free (n);
	}
      cub_sys_free (ptr, "memseg sys passthrough");
      return;
    }
#endif
  (void) sheap;
}

void *
workmem_session_realloc (workmem_session_heap_t * sheap, void *ptr, size_t new_size)
{
  if (ptr == NULL)
    {
      return workmem_session_alloc (sheap, new_size);
    }
  if (new_size == 0)
    {
      new_size = 1;
    }
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  size_t old_payload = 0;
  if (meta != NULL && meta->heap_kind == MEMSEG_KIND_SESSION && ptr == meta->base)
    {
      old_payload = meta->size;
      if (new_size <= meta->size && new_size > MEMSEG_LARGE_THRESHOLD / 2U)
	{
	  return ptr;
	}
      sheap = (workmem_session_heap_t *) meta->ext_owner;
    }
  else if (meta != NULL && (meta->heap_kind == MEMSEG_KIND_SESSION_SMALL || meta->heap_kind == MEMSEG_KIND_SESSION))
    {
      memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
      if ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0)
	{
	  size_t pad = (size_t) hdr->prev_size;
	  memseg_chunk_hdr_t *base_hdr = ((memseg_chunk_hdr_t *) ((char *) ptr - pad)) - 1;
	  old_payload = (size_t) (base_hdr->size_and_flags & MEMSEG_SIZE_MASK) - sizeof (memseg_chunk_hdr_t) - pad;
	}
      else
	{
	  old_payload = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK) - sizeof (memseg_chunk_hdr_t);
	}
      if (new_size <= old_payload)
	{
	  return ptr;
	}
      sheap = (meta->heap_kind == MEMSEG_KIND_SESSION_SMALL)
	? (workmem_session_heap_t *) ((uintptr_t) ptr & ~WORKMEM_SESSION_SMALL_UNIT_MASK)
	: (workmem_session_heap_t *) meta->ext_owner;
    }
  else
    {
#if !defined (NDEBUG)
      if (sheap != NULL && sheap->use_sys_malloc)
	{
	  void *np = cub_sys_realloc (ptr, new_size, "memseg sys passthrough");
	  if (np != NULL)
	    {
	      pthread_mutex_lock (&sheap->mutex);
	      for (workmem_session_sys_node_t * n = sheap->sys_head; n != NULL; n = n->next)
		{
		  if (n->ptr == ptr)
		    {
		      int64_t delta = (int64_t) new_size - (int64_t) n->size;
		      n->ptr = np;
		      n->size = new_size;
		      sheap->live_bytes += delta;
		      workmem_session_account_delta_locked (sheap, delta, 0);
		      break;
		    }
		}
	      pthread_mutex_unlock (&sheap->mutex);
	    }
	  return np;
	}
#endif
      return NULL;
    }
  void *np = workmem_session_alloc (sheap, new_size);
  if (np == NULL)
    {
      return NULL;
    }
  memcpy (np, ptr, (old_payload < new_size) ? old_payload : new_size);
  workmem_session_free (sheap, ptr);
  return np;
}

void
workmem_session_heap_destroy (workmem_session_heap_t * sheap)
{
  if (sheap == NULL)
    {
      return;
    }
  pthread_mutex_lock (&sheap->mutex);
  memseg_extent_meta_t *exts = sheap->extents_head;
  memseg_extent_meta_t *larges = sheap->large_head;
  sheap->extents_head = NULL;
  sheap->large_head = NULL;
  sheap->empty_extent = NULL;
  for (memseg_extent_meta_t * m = exts; m != NULL; m = m->next)
    {
      memseg_side_table_clear_range (m->base, m->size);
    }
  for (memseg_extent_meta_t * m = larges; m != NULL; m = m->next)
    {
      memseg_side_table_clear_range (m->base, m->size);
    }
  size_t live = sheap->live_bytes;
  size_t mapped = sheap->mapped_bytes;
  workmem_query_account_t *acc = sheap->account;
  uint32_t seg_idx = sheap->home_seg;
  uint16_t unit_idx = sheap->home_unit;
#if !defined (NDEBUG)
  workmem_session_sys_node_t *sys_list = sheap->sys_head;
  sheap->sys_head = NULL;
  int64_t freeable_delta =
    sheap->use_sys_malloc ? -((int64_t) WORKMEM_SESSION_SMALL_UNIT_BYTES) : -((int64_t) mapped - (int64_t) live);
#else
  int64_t freeable_delta = -((int64_t) mapped - (int64_t) live);
#endif
  workmem_session_account_delta_locked (sheap, -((int64_t) live), freeable_delta);
  sheap->account = NULL;
  pthread_mutex_unlock (&sheap->mutex);
  pthread_mutex_destroy (&sheap->mutex);

  if (acc != NULL)
    {
      workmem_account_unbind_unref (acc);
    }
#if !defined (NDEBUG)
  while (sys_list != NULL)
    {
      workmem_session_sys_node_t *nx = sys_list->next;
      cub_sys_free (sys_list->ptr, "memseg sys passthrough");
      memseg_boot_free (sys_list);
      sys_list = nx;
    }
#endif
  while (exts != NULL)
    {
      memseg_extent_meta_t *nx = exts->next;
      memseg_os_munmap (exts->owner_heap, (size_t) exts->seg_granule_offset << 12);
      memseg_boot_free (exts);
      exts = nx;
    }
  while (larges != NULL)
    {
      memseg_extent_meta_t *nx = larges->next;
      memseg_os_munmap (larges->owner_heap, (size_t) larges->seg_granule_offset << 12);
      memseg_boot_free (larges);
      larges = nx;
    }
  workmem_session_small_put (seg_idx, unit_idx);
}

/* ==========================================================================
 * Named Shared Heaps (Owner 5, Option 5B: per-shard leaf mutex, unmap outside lock)
 * ========================================================================== */

typedef struct alignas (64) shmem_shard
{
  pthread_mutex_t lock;		/* leaf lock */
  shmem_heap_t *heap;
  memseg_extent_meta_t *extents_head;
  memseg_extent_meta_t *empty_extent;	/* at most 1 empty extent kept per shard (0 under pressure) */
  size_t next_extent_bytes;
  size_t held_bytes;
  size_t live_bytes;
  memseg_freelist_t fl;
} shmem_shard_t;

struct alignas (64) shmem_heap
{
  uint32_t ext_kind;		/* MEMSEG_EXT_SHARED (must stay at offset 0 for memseg_ext_hdr_t) */
  uint32_t n_shards;		/* 1 (COLD) or SHMEM_HOT_SHARDS (SHARDED) */
  const char *name;
  bool preaccounted;
  int8_t tcache_slot;		/* 0..SHMEM_TCACHE_SLOTS-1 for hot heaps, -1 for cold */
  uint32_t shard_base_idx;
  pthread_mutex_t large_lock;	/* leaf lock for > 1 MiB direct mappings */
  memseg_extent_meta_t *large_head;
  int64_t held_bytes;		/* atomic sum across shards + large */
  int64_t large_live_bytes;	/* live bytes of > 1 MiB direct mappings (shard live bytes live on each shard) */
};

#define SHMEM_TCACHE_SLOTS       6
#define SHMEM_TCACHE_BINS        32	/* req_chunk 32..528 in 16B steps */
#define SHMEM_TCACHE_SMALL_MAX   8U
#define SHMEM_TCACHE_SMALL_FLUSH 4U
#define MEMSEG_FLAG_CACHED           MEMSEG_FLAG_REMOTE	/* shared-heap optdebug cached/poisoned marker */

typedef struct shmem_tcache_bin
{
  void *head;
  uint32_t count;
  uint32_t pad;
} shmem_tcache_bin_t;

struct shmem_tcache
{
  uint64_t seen_reclaim_epoch;
  struct shmem_tcache *prev;
  struct shmem_tcache *next;
  size_t cached_bytes[SHMEM_TCACHE_SLOTS];
  shmem_tcache_bin_t bins[SHMEM_TCACHE_SLOTS][SHMEM_TCACHE_BINS];
};

/* A request that waits for the eviction: this many rounds at once, then one after each pause, until the time is over. */
#define SHMEM_EVICT_ROUNDS 6
#define SHMEM_EVICT_PAUSE_USEC 1000
#define SHMEM_EVICT_MAX_WAIT_NS 600000000ULL
/* What the current request or task has waited for evictions that did not help. The time above is for all of them: a loop
 * that goes on after a refusal would wait again at each block, and hold its locks and the stop of the server for minutes. */
static thread_local uint64_t tl_Evict_vain_wait_ns = 0ULL;
#define SHMEM_ERROR_MGR_OVERFLOW_CAP ((size_t) (512U * 1024U))

struct alignas (64) shmem_limit_line
{
  int64_t held_bytes;
  size_t limit_bytes;
  size_t min_required_bytes;
  size_t reserve_bytes;
  size_t dba_reserve_bytes;
  size_t rv_reserve_bytes;
  uint32_t rv_reserve_waiters;
  uint32_t hard_limit;
  uint64_t reclaim_epoch;
  uint64_t eviction_count;
  uint64_t evict_gen_a;
  uint64_t evict_wait_count;
  uint64_t evict_wait_usecs;
  uint64_t proactive_last_ns;
  int64_t proactive_last_held;
  uint32_t proactive_pending;
  int64_t error_mgr_overflow_bytes;
};

static shmem_shard_t g_shared_shards[SHMEM_MAX_TOTAL_SHARDS];
static shmem_limit_line g_shmem_limit = { 0, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0, 0U, 0 };

static shmem_evict_cb_t g_shmem_evict_cb = NULL;
static shmem_evictable_cb_t g_shmem_evictable_cb = NULL;
static shmem_dba_cb_t g_shmem_dba_cb = NULL;
static shmem_dba_claim_cb_t g_shmem_dba_claim_cb = NULL;
static shmem_dba_take_cb_t g_shmem_dba_take_cb = NULL;
static shmem_holds_resource_cb_t g_shmem_holds_resource_cb = NULL;
static shmem_never_refused_cb_t g_shmem_never_refused_cb = NULL;
static uint64_t g_shmem_evict_tid = 0ULL;

/* Rank-2 leaf wait primitives for an exhausted RV reserve; never held across reclaim or shard locks. */
static pthread_mutex_t g_shmem_rv_wait_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_shmem_rv_wait_cond = PTHREAD_COND_INITIALIZER;
#define SHMEM_RV_WAIT_ROUNDS          10000
#define SHMEM_RV_RECOVERY_WAIT_ROUNDS 50
#define SHMEM_RV_WAIT_STEP_NS         1000000L

static pthread_once_t g_shared_init_once = PTHREAD_ONCE_INIT;
static int g_shared_inited = 0;
#if defined (SERVER_MODE)
static pthread_mutex_t g_shared_tcache_list_lock = PTHREAD_MUTEX_INITIALIZER;
static shmem_tcache_t *g_shared_tcache_list = NULL;
#endif

/* *INDENT-OFF* */
static shmem_heap_t g_shared_heaps[SHMEM_ID_COUNT] =
{
  { MEMSEG_EXT_SHARED, 1U,  "page_buffer",     true,  -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "pgbuf_ctrl",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "log_buffer",      true,  -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "log_mgr",         false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "dwb_buffer",      true,  -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "dwb_ctrl",        false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "disk_mgr",        false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "file_mgr",        false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "file_io",         false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "bestspace",       false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "oos_bestspace",   false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "heap_cache",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "index_load",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "catalog_repr",    false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "domain_cache",    false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "value_area",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "tran_table",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "tran_2pc",        false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "lock_table",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "mvcc",            false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "vacuum",          false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "log_recovery",    false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "cdc",             false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "writeset",        false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "conn_table",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "comm_buf",        false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "session_table",   false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "xcache_meta",     false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "fpcache_meta",    false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "partition_cache", false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "list_cache",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "query_mgr",       false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "scan_oid_pool",   false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "dblink_2pc",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "thread_mgr",      false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "perfmon",         false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "pl_server",       false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "boot_config",     false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "error_mgr",       false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, SHMEM_HOT_SHARDS, "cpp_runtime",     false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "no_owner",        false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 },
  { MEMSEG_EXT_SHARED, 1U,  "loaddb",          false, -1, 0U,   PTHREAD_MUTEX_INITIALIZER, NULL, 0, 0 }
};
/* *INDENT-ON* */

#if defined (SERVER_MODE)
static_assert (SHMEM_ID_COUNT == 42, "update g_shmem_heap_ptrs when shmem_id_t changes");
/* *INDENT-OFF* */
void *const g_shmem_heap_ptrs[SHMEM_ID_COUNT] =
{
  &g_shared_heaps[0], &g_shared_heaps[1], &g_shared_heaps[2], &g_shared_heaps[3],
  &g_shared_heaps[4], &g_shared_heaps[5], &g_shared_heaps[6], &g_shared_heaps[7],
  &g_shared_heaps[8], &g_shared_heaps[9], &g_shared_heaps[10], &g_shared_heaps[11],
  &g_shared_heaps[12], &g_shared_heaps[13], &g_shared_heaps[14], &g_shared_heaps[15],
  &g_shared_heaps[16], &g_shared_heaps[17], &g_shared_heaps[18], &g_shared_heaps[19],
  &g_shared_heaps[20], &g_shared_heaps[21], &g_shared_heaps[22], &g_shared_heaps[23],
  &g_shared_heaps[24], &g_shared_heaps[25], &g_shared_heaps[26], &g_shared_heaps[27],
  &g_shared_heaps[28], &g_shared_heaps[29], &g_shared_heaps[30], &g_shared_heaps[31],
  &g_shared_heaps[32], &g_shared_heaps[33], &g_shared_heaps[34], &g_shared_heaps[35],
  &g_shared_heaps[36], &g_shared_heaps[37], &g_shared_heaps[38], &g_shared_heaps[39],
  &g_shared_heaps[40], &g_shared_heaps[41]
};
/* *INDENT-ON* */

static int g_shmem_no_owner_logged = 0;

static MEMSEG_NOINLINE_COLD void
shmem_no_owner_warn_once (const char *op, size_t size)
{
  if (__atomic_exchange_n (&g_shmem_no_owner_logged, 1, __ATOMIC_ACQ_REL) == 0)
    {
      cub_log_backtrace_once_fd ("memseg no_owner fallback", op, size);
    }
}
#endif /* SERVER_MODE */

static void shmem_free_meta (memseg_extent_meta_t * meta, void *ptr);

static inline int
shmem_tcache_bin_idx (size_t csz)
{
  if (csz >= MEMSEG_MIN_CHUNK_BYTES && csz <= 528U && (csz & 15U) == 0U)
    {
      return (int) ((csz - MEMSEG_MIN_CHUNK_BYTES) >> 4);
    }
  return -1;
}

static inline size_t
shmem_tcache_bin_size (int bin)
{
  return MEMSEG_MIN_CHUNK_BYTES + ((size_t) bin << 4);
}

#if !defined (NDEBUG)
static inline void
shmem_tcache_poison (memseg_chunk_hdr_t * hdr, void *ptr, size_t csz)
{
  uint64_t f = __atomic_load_n (&hdr->size_and_flags, __ATOMIC_RELAXED);
  assert ((f & MEMSEG_FLAG_IN_USE) != 0);
  assert ((f & MEMSEG_FLAG_CACHED) == 0);
  __atomic_store_n (&hdr->size_and_flags, f | MEMSEG_FLAG_CACHED, __ATOMIC_RELAXED);
  if (csz > sizeof (memseg_chunk_hdr_t) + sizeof (void *))
    {
      memset ((char *) ptr + sizeof (void *), MEMSEG_POISON_BYTE, csz - sizeof (memseg_chunk_hdr_t) - sizeof (void *));
    }
}

static inline void
shmem_tcache_unpoison (memseg_chunk_hdr_t * hdr, void *ptr, size_t csz)
{
  uint64_t f = __atomic_load_n (&hdr->size_and_flags, __ATOMIC_RELAXED);
  assert ((f & (MEMSEG_FLAG_IN_USE | MEMSEG_FLAG_CACHED)) == (MEMSEG_FLAG_IN_USE | MEMSEG_FLAG_CACHED));
  assert ((size_t) (f & MEMSEG_SIZE_MASK) == csz);
  if (csz > sizeof (memseg_chunk_hdr_t) + sizeof (void *))
    {
      const unsigned char *pb = (const unsigned char *) ptr + sizeof (void *);
      size_t n = csz - sizeof (memseg_chunk_hdr_t) - sizeof (void *);
      for (size_t i = 0; i < n; i++)
	{
	  assert (pb[i] == MEMSEG_POISON_BYTE);
	}
    }
  __atomic_store_n (&hdr->size_and_flags, f & ~MEMSEG_FLAG_CACHED, __ATOMIC_RELAXED);
}
#endif

static void
shmem_tcache_flush_bin (shmem_tcache_t * tc, int slot, int bin, uint32_t n)
{
  shmem_tcache_bin_t *b = &tc->bins[slot][bin];
  size_t csz = shmem_tcache_bin_size (bin);
  while (n > 0U && b->head != NULL)
    {
      void *p = b->head;
      /* read intrusive next before poison check/unmark and returning chunk to shared shard */
      b->head = *(void **) p;
      b->count--;
      n--;
      assert (tc->cached_bytes[slot] >= csz);
      __atomic_store_n (&tc->cached_bytes[slot], tc->cached_bytes[slot] - csz, __ATOMIC_RELAXED);
#if !defined (NDEBUG)
      shmem_tcache_unpoison (((memseg_chunk_hdr_t *) p) - 1, p, csz);
#endif
      memseg_extent_meta_t *m = memseg_side_table_lookup (p);
      assert (m != NULL && m->heap_kind == MEMSEG_KIND_SHARED);
      if (m != NULL)
	{
	  shmem_free_meta (m, p);
	}
    }
}

static void
shmem_tcache_flush_all (shmem_tcache_t * tc)
{
  for (int s = 0; s < SHMEM_TCACHE_SLOTS; s++)
    {
      for (int b = 0; b < SHMEM_TCACHE_BINS; b++)
	{
	  if (tc->bins[s][b].count > 0U)
	    {
	      shmem_tcache_flush_bin (tc, s, b, tc->bins[s][b].count);
	    }
	}
    }
}

static inline uint64_t
shmem_get_reclaim_epoch (void)
{
  return __atomic_load_n (&g_shmem_limit.reclaim_epoch, __ATOMIC_RELAXED);
}

#if defined (SERVER_MODE)
void
shmem_tcache_flush (shmem_tcache_t * tc)
{
  if (tc == NULL)
    {
      return;
    }
  shmem_tcache_flush_all (tc);
  tc->seen_reclaim_epoch = shmem_get_reclaim_epoch ();
}

void
shmem_tcache_destroy (shmem_tcache_t ** tc_p)
{
  if (tc_p == NULL || *tc_p == NULL)
    {
      return;
    }
  shmem_tcache_t *tc = *tc_p;
  *tc_p = NULL;
  shmem_tcache_flush_all (tc);
  pthread_mutex_lock (&g_shared_tcache_list_lock);
  if (tc->prev != NULL)
    {
      tc->prev->next = tc->next;
    }
  else if (g_shared_tcache_list == tc)
    {
      g_shared_tcache_list = tc->next;
    }
  if (tc->next != NULL)
    {
      tc->next->prev = tc->prev;
    }
  pthread_mutex_unlock (&g_shared_tcache_list_lock);
  memseg_boot_free (tc);
}

static inline shmem_tcache_t *
shmem_tcache_get (void)
{
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  if (__builtin_expect (thread_p == NULL || thread_p->is_cleared (), 0))
    {
      return NULL;
    }
  shmem_tcache_t *tc = thread_p->shared_tcache;
  if (__builtin_expect (tc != NULL, 1))
    {
      return tc;
    }
  tc = (shmem_tcache_t *) memseg_boot_calloc (sizeof (shmem_tcache_t));
  if (tc == NULL)
    {
      return NULL;
    }
  tc->seen_reclaim_epoch = shmem_get_reclaim_epoch ();
  pthread_mutex_lock (&g_shared_tcache_list_lock);
  tc->prev = NULL;
  tc->next = g_shared_tcache_list;
  if (g_shared_tcache_list != NULL)
    {
      g_shared_tcache_list->prev = tc;
    }
  g_shared_tcache_list = tc;
  pthread_mutex_unlock (&g_shared_tcache_list_lock);
  thread_p->shared_tcache = tc;
  return tc;
}
#else
static inline shmem_tcache_t *
shmem_tcache_get (void)
{
  return NULL;
}
#endif

static void
shmem_init_shards (void)
{
  uint32_t next_idx = 0U;
  for (size_t i = 0; i < (size_t) SHMEM_ID_COUNT; i++)
    {
      shmem_heap_t *h = &g_shared_heaps[i];
      assert (h->n_shards <= SHMEM_HOT_SHARDS);
      h->shard_base_idx = next_idx;
      h->tcache_slot = -1;
      for (uint32_t s = 0; s < h->n_shards; s++)
	{
	  shmem_shard_t *sh = &g_shared_shards[h->shard_base_idx + s];
	  pthread_mutex_init (&sh->lock, NULL);
	  sh->heap = h;
	  sh->next_extent_bytes = MEMSEG_MIN_EXTENT_BYTES;
	  memseg_fl_init (&sh->fl);
	}
      next_idx += h->n_shards;
    }
  g_shared_heaps[SHMEM_ID_LIST_CACHE].tcache_slot = 0;
  g_shared_heaps[SHMEM_ID_COMM_BUF].tcache_slot = 1;
  g_shared_heaps[SHMEM_ID_TRAN_TABLE].tcache_slot = 2;
  g_shared_heaps[SHMEM_ID_CPP_RUNTIME].tcache_slot = 3;
  g_shared_heaps[SHMEM_ID_PL_SERVER].tcache_slot = 4;
  g_shared_heaps[SHMEM_ID_FPCACHE_META].tcache_slot = 5;
  __atomic_store_n (&g_shared_inited, 1, __ATOMIC_RELEASE);
}

static inline void
shmem_ensure_init (void)
{
  if (__builtin_expect (__atomic_load_n (&g_shared_inited, __ATOMIC_ACQUIRE) != 0, 1))
    {
      return;
    }
  pthread_once (&g_shared_init_once, shmem_init_shards);
}

static inline void
shmem_add_held (shmem_heap_t * heap, int64_t delta)
{
  if (delta != 0)
    {
      __atomic_fetch_add (&heap->held_bytes, delta, __ATOMIC_RELAXED);
    }
}

UINTPTR
shmem_get_heap_id_unlimited (shmem_id_t id)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return ((UINTPTR) & g_shared_heaps[id]) | MEMSEG_EXT_TAG_BIT;
}

int64_t
shmem_get_non_preaccounted_held_bytes (void)
{
  int64_t total = 0;
  for (size_t i = 0; i < (size_t) SHMEM_ID_COUNT; i++)
    {
      if (!g_shared_heaps[i].preaccounted)
	{
	  total += __atomic_load_n (&g_shared_heaps[i].held_bytes, __ATOMIC_RELAXED);
	}
    }
  return (total > 0) ? total : 0;
}

void
shmem_set_budget (size_t min_required_bytes, size_t limit_bytes, bool hard_limit)
{
  __atomic_store_n (&g_shmem_limit.min_required_bytes, min_required_bytes, __ATOMIC_RELEASE);
  __atomic_store_n (&g_shmem_limit.limit_bytes, limit_bytes, __ATOMIC_RELEASE);
  __atomic_store_n (&g_shmem_limit.hard_limit, hard_limit ? 1U : 0U, __ATOMIC_RELEASE);
  __atomic_store_n (&g_shmem_limit.proactive_last_held, 0, __ATOMIC_RELAXED);
  __atomic_store_n (&g_shmem_limit.proactive_last_ns, 0ULL, __ATOMIC_RELAXED);
}

size_t
shmem_get_min_required_bytes (void)
{
  return __atomic_load_n (&g_shmem_limit.min_required_bytes, __ATOMIC_ACQUIRE);
}

size_t
shmem_get_limit_bytes (void)
{
  return __atomic_load_n (&g_shmem_limit.limit_bytes, __ATOMIC_ACQUIRE);
}

bool
shmem_is_hard_limit (void)
{
  return __atomic_load_n (&g_shmem_limit.hard_limit, __ATOMIC_ACQUIRE) != 0U;
}

void
shmem_set_evict_cb (shmem_evict_cb_t cb)
{
  __atomic_store_n (&g_shmem_evict_cb, cb, __ATOMIC_RELEASE);
}

void
shmem_set_evictable_cb (shmem_evictable_cb_t cb)
{
  __atomic_store_n (&g_shmem_evictable_cb, cb, __ATOMIC_RELEASE);
}

size_t
shmem_get_evictable_upper_bytes (void)
{
  size_t pool_free = 0U;
  size_t fp_free = 0U;
  uint64_t total = (uint64_t) shmem_get_pool_bytes (&pool_free) + (uint64_t) shmem_get_fpcache_pool_bytes (&fp_free);
  shmem_evictable_cb_t cb = __atomic_load_n (&g_shmem_evictable_cb, __ATOMIC_ACQUIRE);
  if (cb != NULL)
    {
      total += (uint64_t) cb ();
    }
  bool inited = (__atomic_load_n (&g_shared_inited, __ATOMIC_ACQUIRE) != 0);
  for (size_t i = 0; i < (size_t) SHMEM_ID_COUNT; i++)
    {
      const shmem_heap_t *h = &g_shared_heaps[i];
      if (h->preaccounted)
	{
	  continue;
	}
      int64_t held = __atomic_load_n (&h->held_bytes, __ATOMIC_RELAXED);
      if (held <= 0)
	{
	  continue;
	}
      if (i == (size_t) SHMEM_ID_XCACHE_META || i == (size_t) SHMEM_ID_FPCACHE_META
	  || i == (size_t) SHMEM_ID_LIST_CACHE)
	{
	  total += (uint64_t) held;
	  continue;
	}
      int64_t live = __atomic_load_n (&h->large_live_bytes, __ATOMIC_RELAXED);
      if (live < 0)
	{
	  live = 0;
	}
      if (inited)
	{
	  for (uint32_t s = 0; s < h->n_shards; s++)
	    {
	      live += (int64_t) __atomic_load_n (&g_shared_shards[h->shard_base_idx + s].live_bytes, __ATOMIC_RELAXED);
	    }
	}
      if (held > live)
	{
	  total += (uint64_t) (held - live);
	}
    }
#if defined (SERVER_MODE)
  if (pthread_mutex_trylock (&g_shared_tcache_list_lock) == 0)
    {
      for (const shmem_tcache_t * tc = g_shared_tcache_list; tc != NULL; tc = tc->next)
	{
	  for (int s = 0; s < SHMEM_TCACHE_SLOTS; s++)
	    {
	      total += (uint64_t) __atomic_load_n (&tc->cached_bytes[s], __ATOMIC_RELAXED);
	    }
	}
      pthread_mutex_unlock (&g_shared_tcache_list_lock);
    }
#endif
  return (total > (uint64_t) SIZE_MAX) ? SIZE_MAX : (size_t) total;
}

void
shmem_set_evict_tid (uint64_t tid)
{
  __atomic_store_n (&g_shmem_evict_tid, tid, __ATOMIC_RELEASE);
}

uint64_t
shmem_self_tid (void)
{
  return memseg_self_tid ();
}

int64_t
shmem_get_held_bytes (void)
{
  int64_t h = __atomic_load_n (&g_shmem_limit.held_bytes, __ATOMIC_ACQUIRE);
  return (h > 0) ? h : 0;
}

size_t
shmem_get_reserve_bytes (void)
{
  return __atomic_load_n (&g_shmem_limit.reserve_bytes, __ATOMIC_ACQUIRE);
}

void
shmem_set_reserve_bytes (size_t reserve_bytes)
{
  __atomic_store_n (&g_shmem_limit.reserve_bytes, reserve_bytes, __ATOMIC_RELEASE);
}

void
shmem_set_dba_emergency_cb (shmem_dba_cb_t cb)
{
  __atomic_store_n (&g_shmem_dba_cb, cb, __ATOMIC_RELEASE);
}

void
shmem_set_dba_emergency_claim_cb (shmem_dba_claim_cb_t cb)
{
  __atomic_store_n (&g_shmem_dba_claim_cb, cb, __ATOMIC_RELEASE);
}

void
shmem_set_dba_emergency_take_cb (shmem_dba_take_cb_t cb)
{
  __atomic_store_n (&g_shmem_dba_take_cb, cb, __ATOMIC_RELEASE);
}

void
shmem_set_holds_resource_cb (shmem_holds_resource_cb_t cb)
{
  __atomic_store_n (&g_shmem_holds_resource_cb, cb, __ATOMIC_RELEASE);
}

void
shmem_set_never_refused_cb (shmem_never_refused_cb_t cb)
{
  __atomic_store_n (&g_shmem_never_refused_cb, cb, __ATOMIC_RELEASE);
}

/* Asked only when the limit is about to refuse. */
static bool
shmem_caller_is_never_refused (void)
{
  shmem_never_refused_cb_t cb = __atomic_load_n (&g_shmem_never_refused_cb, __ATOMIC_ACQUIRE);
  return (cb != NULL && cb ());
}

static inline bool
shmem_may_refuse (int limit_mode, size_t size)
{
  return (limit_mode == SHMEM_LIMIT_LIMITED || limit_mode == SHMEM_LIMIT_KEEP_ROOM
	  || (size >= SHMEM_LARGE_REFUSE_THRESHOLD && limit_mode != SHMEM_LIMIT_NEVER_REFUSED));
}

static inline bool
shmem_caller_holds_resource (void)
{
  shmem_holds_resource_cb_t cb = __atomic_load_n (&g_shmem_holds_resource_cb, __ATOMIC_ACQUIRE);
  return (cb != NULL && cb ());
}

void
shmem_set_dba_reserve_bytes (size_t dba_reserve_bytes)
{
  __atomic_store_n (&g_shmem_limit.dba_reserve_bytes, dba_reserve_bytes, __ATOMIC_RELEASE);
}

size_t
shmem_get_dba_reserve_bytes (void)
{
  return __atomic_load_n (&g_shmem_limit.dba_reserve_bytes, __ATOMIC_ACQUIRE);
}

void
shmem_set_rv_reserve_bytes (size_t rv_reserve_bytes)
{
  __atomic_store_n (&g_shmem_limit.rv_reserve_bytes, rv_reserve_bytes, __ATOMIC_RELEASE);
}

size_t
shmem_get_rv_reserve_bytes (void)
{
  return __atomic_load_n (&g_shmem_limit.rv_reserve_bytes, __ATOMIC_ACQUIRE);
}

static inline bool
shmem_caller_is_dba_emergency (void)
{
  shmem_dba_cb_t cb = __atomic_load_n (&g_shmem_dba_cb, __ATOMIC_ACQUIRE);
  return (cb != NULL && cb ());
}

void
shmem_trim_all_free (void)
{
  shmem_trim_tier1 ();
}

uint64_t
shmem_get_eviction_count (void)
{
  return __atomic_load_n (&g_shmem_limit.eviction_count, __ATOMIC_RELAXED);
}

uint64_t
shmem_get_evict_gen_a (void)
{
  return __atomic_load_n (&g_shmem_limit.evict_gen_a, __ATOMIC_ACQUIRE);
}

uint64_t
shmem_finish_evict_round_a (void)
{
  __atomic_fetch_add (&g_shmem_limit.eviction_count, 1ULL, __ATOMIC_RELAXED);
  return __atomic_add_fetch (&g_shmem_limit.evict_gen_a, 1ULL, __ATOMIC_RELEASE);
}

bool
shmem_consume_proactive_evict (void)
{
  return __atomic_exchange_n (&g_shmem_limit.proactive_pending, 0U, __ATOMIC_ACQ_REL) != 0U;
}

void
shmem_record_evict_wait (uint64_t wait_usecs)
{
  __atomic_fetch_add (&g_shmem_limit.evict_wait_count, 1ULL, __ATOMIC_RELAXED);
  __atomic_fetch_add (&g_shmem_limit.evict_wait_usecs, wait_usecs, __ATOMIC_RELAXED);
}

void
shmem_get_evict_wait_stats (uint64_t * wait_count, uint64_t * wait_usecs)
{
  if (wait_count != NULL)
    {
      *wait_count = __atomic_load_n (&g_shmem_limit.evict_wait_count, __ATOMIC_RELAXED);
    }
  if (wait_usecs != NULL)
    {
      *wait_usecs = __atomic_load_n (&g_shmem_limit.evict_wait_usecs, __ATOMIC_RELAXED);
    }
}

static void
shmem_maybe_wake_proactive (int64_t next, size_t limit)
{
  size_t step = limit / 64U;
  if (step < (size_t) 4U * 1024U * 1024U)
    {
      step = (size_t) 4U *1024U * 1024U;
    }
  int64_t last_held = __atomic_load_n (&g_shmem_limit.proactive_last_held, __ATOMIC_RELAXED);
  bool fire = (last_held == 0 || (uint64_t) next >= (uint64_t) last_held + step);
  uint64_t now_ns = 0ULL;
  if (!fire)
    {
      struct timespec ts;
      if (clock_gettime (CLOCK_MONOTONIC, &ts) == 0)
	{
	  now_ns = (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
	  uint64_t last_ns = __atomic_load_n (&g_shmem_limit.proactive_last_ns, __ATOMIC_RELAXED);
	  if (now_ns >= last_ns + 1000000000ULL)
	    {
	      fire = true;
	    }
	}
    }
  if (fire)
    {
      shmem_evict_cb_t cb = __atomic_load_n (&g_shmem_evict_cb, __ATOMIC_ACQUIRE);
      if (cb != NULL && __atomic_load_n (&g_shmem_evict_tid, __ATOMIC_RELAXED) != memseg_self_tid ()
	  && __atomic_exchange_n (&g_shmem_limit.proactive_pending, 1U, __ATOMIC_ACQ_REL) == 0U)
	{
	  if (now_ns == 0ULL)
	    {
	      struct timespec ts;
	      if (clock_gettime (CLOCK_MONOTONIC, &ts) == 0)
		{
		  now_ns = (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
		}
	    }
	  __atomic_store_n (&g_shmem_limit.proactive_last_held, next, __ATOMIC_RELAXED);
	  __atomic_store_n (&g_shmem_limit.proactive_last_ns, now_ns, __ATOMIC_RELAXED);
	  (void) cb (false, 0ULL, 0U);
	}
    }
}

static bool
shmem_try_charge_ex (size_t bytes, bool allow_rv_reserve, size_t room)
{
  if (bytes == 0U)
    {
      return true;
    }
  size_t limit = __atomic_load_n (&g_shmem_limit.limit_bytes, __ATOMIC_ACQUIRE);
  bool hard = (__atomic_load_n (&g_shmem_limit.hard_limit, __ATOMIC_ACQUIRE) != 0U);
  if (!hard)
    {
      int64_t next =
	__atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) bytes, __ATOMIC_ACQ_REL) + (int64_t) bytes;
      if (__builtin_expect (limit > 0U, 1))
	{
	  size_t high_water = (limit / 10U) * 9U;
	  size_t low_water = (limit / 20U) * 17U;
	  if (__builtin_expect (high_water > 0U && (uint64_t) next >= (uint64_t) high_water, 0))
	    {
	      shmem_maybe_wake_proactive (next, limit);
	    }
	  else if (__builtin_expect ((uint64_t) next < (uint64_t) low_water, 1))
	    {
	      if (__atomic_load_n (&g_shmem_limit.proactive_last_held, __ATOMIC_RELAXED) != 0)
		{
		  __atomic_store_n (&g_shmem_limit.proactive_last_held, 0, __ATOMIC_RELAXED);
		}
	    }
	}
      return true;
    }
  if (__builtin_expect (limit == 0U, 0))
    {
      __atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) bytes, __ATOMIC_RELEASE);
      return true;
    }
  size_t dba_res = __atomic_load_n (&g_shmem_limit.dba_reserve_bytes, __ATOMIC_ACQUIRE);
  size_t rv_res = __atomic_load_n (&g_shmem_limit.rv_reserve_bytes, __ATOMIC_ACQUIRE);
  size_t withhold = room;
  if (dba_res > 0U && !shmem_caller_is_dba_emergency ())
    {
      withhold += dba_res;
    }
  if (rv_res > 0U && !allow_rv_reserve)
    {
      withhold += rv_res;
    }
  size_t eff_limit = (withhold > 0U && limit > withhold) ? (limit - withhold) : limit;
  int64_t cur = __atomic_load_n (&g_shmem_limit.held_bytes, __ATOMIC_ACQUIRE);
  while (true)
    {
      if (bytes > eff_limit || cur < 0 || (uint64_t) cur > (uint64_t) (eff_limit - bytes))
	{
	  return false;
	}
      int64_t next = cur + (int64_t) bytes;
      if (__atomic_compare_exchange_n (&g_shmem_limit.held_bytes, &cur, next, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
	{
	  size_t high_water = (eff_limit / 10U) * 9U;
	  size_t low_water = (eff_limit / 20U) * 17U;
	  if (__builtin_expect (high_water > 0U && (uint64_t) next >= (uint64_t) high_water, 0))
	    {
	      shmem_maybe_wake_proactive (next, limit);
	    }
	  else if (__builtin_expect ((uint64_t) next < (uint64_t) low_water, 1))
	    {
	      if (__atomic_load_n (&g_shmem_limit.proactive_last_held, __ATOMIC_RELAXED) != 0)
		{
		  __atomic_store_n (&g_shmem_limit.proactive_last_held, 0, __ATOMIC_RELAXED);
		}
	    }
	  return true;
	}
    }
}

static bool
shmem_try_charge (size_t bytes)
{
  return shmem_try_charge_ex (bytes, false, 0U);
}

static inline bool
shmem_under_pressure_fast (void)
{
  if (__builtin_expect (__atomic_load_n (&g_shmem_limit.hard_limit, __ATOMIC_RELAXED) == 0U, 1))
    {
      return false;
    }
  size_t limit = __atomic_load_n (&g_shmem_limit.limit_bytes, __ATOMIC_RELAXED);
  if (__builtin_expect (limit == 0U, 0))
    {
      return false;
    }
  if (__builtin_expect (__atomic_load_n (&g_shmem_limit.rv_reserve_waiters, __ATOMIC_RELAXED) > 0U, 0))
    {
      return true;
    }
  size_t dba_res = __atomic_load_n (&g_shmem_limit.dba_reserve_bytes, __ATOMIC_RELAXED);
  size_t rv_res = __atomic_load_n (&g_shmem_limit.rv_reserve_bytes, __ATOMIC_RELAXED);
  size_t withhold = dba_res + rv_res;
  size_t normal_ceil = (withhold > 0U && limit > withhold) ? (limit - withhold) : limit;
  int64_t held = __atomic_load_n (&g_shmem_limit.held_bytes, __ATOMIC_RELAXED);
  return held >= (int64_t) normal_ceil;
}

static MEMSEG_NOINLINE_COLD void
shmem_rv_wake_waiters (void)
{
  pthread_mutex_lock (&g_shmem_rv_wait_mutex);
  pthread_cond_broadcast (&g_shmem_rv_wait_cond);
  pthread_mutex_unlock (&g_shmem_rv_wait_mutex);
}

static MEMSEG_NOINLINE_COLD void
shmem_wake_evict_async (size_t wanted_bytes)
{
  shmem_evict_cb_t cb = __atomic_load_n (&g_shmem_evict_cb, __ATOMIC_ACQUIRE);
  if (cb != NULL && __atomic_load_n (&g_shmem_evict_tid, __ATOMIC_RELAXED) != memseg_self_tid ())
    {
      (void) cb (false, 0ULL, wanted_bytes);
    }
}

static bool
shmem_try_charge_error_overflow (size_t bytes)
{
  if (bytes == 0U || bytes > SHMEM_ERROR_MGR_OVERFLOW_CAP)
    {
      return false;
    }
  int64_t cur = __atomic_load_n (&g_shmem_limit.error_mgr_overflow_bytes, __ATOMIC_ACQUIRE);
  while (true)
    {
      if (cur < 0 || (uint64_t) cur > (uint64_t) (SHMEM_ERROR_MGR_OVERFLOW_CAP - bytes))
	{
	  return false;
	}
      int64_t next = cur + (int64_t) bytes;
      if (__atomic_compare_exchange_n (&g_shmem_limit.error_mgr_overflow_bytes, &cur, next, true, __ATOMIC_ACQ_REL,
				       __ATOMIC_ACQUIRE))
	{
	  __atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) bytes, __ATOMIC_RELEASE);
	  return true;
	}
    }
}

static void
shmem_uncharge_error_overflow (size_t bytes)
{
  if (bytes == 0U)
    {
      return;
    }
  int64_t prev = __atomic_fetch_sub (&g_shmem_limit.error_mgr_overflow_bytes, (int64_t) bytes, __ATOMIC_SEQ_CST);
  assert (prev >= (int64_t) bytes);
  (void) prev;
}

static void
shmem_uncharge (size_t bytes)
{
  if (bytes == 0U)
    {
      return;
    }
  int64_t prev = __atomic_fetch_sub (&g_shmem_limit.held_bytes, (int64_t) bytes, __ATOMIC_SEQ_CST);
  assert (prev >= (int64_t) bytes);
  (void) prev;
  if (__builtin_expect (__atomic_load_n (&g_shmem_limit.rv_reserve_waiters, __ATOMIC_SEQ_CST) > 0U, 0))
    {
      shmem_rv_wake_waiters ();
    }
}

static void
shmem_trim_empty_extents (void)
{
  if (__atomic_load_n (&g_shared_inited, __ATOMIC_ACQUIRE) == 0)
    {
      return;
    }
  struct
  {
    void *raw_base;
    size_t raw_size;
    size_t logical_size;
    uint8_t ext_flags;
    memseg_extent_meta_t *meta;
  } gone[16];

  for (size_t i = 0; i < (size_t) SHMEM_ID_COUNT; i++)
    {
      shmem_heap_t *heap = &g_shared_heaps[i];
      if (heap->preaccounted)
	{
	  continue;
	}
      for (uint32_t s = 0; s < heap->n_shards; s++)
	{
	  shmem_shard_t *sh = &g_shared_shards[heap->shard_base_idx + s];
	  int n_gone;
	  do
	    {
	      n_gone = 0;
	      pthread_mutex_lock (&sh->lock);
	      memseg_extent_meta_t *next;
	      for (memseg_extent_meta_t * meta = sh->extents_head; meta != NULL && n_gone < 16; meta = next)
		{
		  next = meta->next;
		  if (!memseg_extent_is_empty (meta))
		    {
		      continue;
		    }
		  memseg_chunk_hdr_t *first = (memseg_chunk_hdr_t *) meta->base;
		  if (sh->fl.dv == first)
		    {
		      sh->fl.dv = NULL;
		    }
		  else
		    {
		      memseg_fl_remove (first);
		    }
		  if (sh->empty_extent == meta)
		    {
		      sh->empty_extent = NULL;
		    }
		  workmem_session_unlink_ext (&sh->extents_head, meta);
		  memseg_side_table_clear_range (meta->base, meta->size);
		  assert (sh->held_bytes >= meta->size);
		  sh->held_bytes -= meta->size;
		  shmem_add_held (heap, -((int64_t) meta->size));
		  gone[n_gone].raw_base = meta->owner_heap;
		  gone[n_gone].raw_size = (size_t) meta->seg_granule_offset << 12;
		  gone[n_gone].logical_size = meta->size;
		  gone[n_gone].ext_flags = meta->ext_flags;
		  gone[n_gone].meta = meta;
		  n_gone++;
		}
	      pthread_mutex_unlock (&sh->lock);

	      for (int k = 0; k < n_gone; k++)
		{
		  memseg_os_munmap (gone[k].raw_base, gone[k].raw_size);
		  if ((gone[k].ext_flags & MEMSEG_EXT_FLAG_ERR_OVERFLOW) != 0U)
		    {
		      shmem_uncharge_error_overflow (gone[k].logical_size);
		    }
		  shmem_uncharge (gone[k].logical_size);
		  memseg_boot_free (gone[k].meta);
		}
	    }
	  while (n_gone == 16);
	}
    }
}

void
shmem_trim_tier1 (void)
{
  /* Shared reclaim epoch is separate from g_memseg_reclaim_epoch so workmem heaps stay warm. */
  __atomic_fetch_add (&g_shmem_limit.reclaim_epoch, 1ULL, __ATOMIC_ACQ_REL);
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  if (thread_p != NULL && !thread_p->is_cleared () && thread_p->shared_tcache != NULL)
    {
      shmem_tcache_flush (thread_p->shared_tcache);
    }
#endif
  shmem_trim_empty_extents ();
  shmem_pool_trim_empty (&g_pool);
  shmem_pool_trim_empty (&g_fpcache_pool);
}

void
shmem_set_limit_error (const char *file, int line, size_t bytes)
{
  static thread_local bool tl_in_shmem_limit_error = false;
  if (__atomic_load_n (&g_shmem_evict_tid, __ATOMIC_RELAXED) == memseg_self_tid ())
    {
      return;
    }
  if (tl_in_shmem_limit_error)
    {
      return;
    }
  if (er_is_initialized ())
    {
      tl_in_shmem_limit_error = true;
      char reason[128];
      snprintf (reason, sizeof (reason), " The server exceeded shared_memory_limit (%zu bytes).",
		shmem_get_limit_bytes ());
      er_set_with_reason (ER_ERROR_SEVERITY, file, line, ER_OUT_OF_VIRTUAL_MEMORY, reason, 1, bytes);
      tl_in_shmem_limit_error = false;
      /* after er_set, which can allocate */
      tl_Shmem_refused = true;
    }
}

bool
shmem_was_refused (void)
{
  return tl_Shmem_refused;
}

void
shmem_set_alloc_error (const char *file, int line, size_t bytes)
{
  if (!tl_Shmem_refused)
    {
      er_set (ER_ERROR_SEVERITY, file, line, ER_OUT_OF_VIRTUAL_MEMORY, 1, bytes);
    }
}

/* what shmem_try_charge () keeps free of the limit for others than the caller */
static size_t
shmem_get_withheld_bytes (void)
{
  size_t dba_res = __atomic_load_n (&g_shmem_limit.dba_reserve_bytes, __ATOMIC_ACQUIRE);
  size_t rv_res = __atomic_load_n (&g_shmem_limit.rv_reserve_bytes, __ATOMIC_ACQUIRE);
  return rv_res + ((dba_res > 0U && !shmem_caller_is_dba_emergency ())? dba_res : 0U);
}

static bool
shmem_request_can_fit (size_t bytes, size_t limit)
{
  int64_t held = __atomic_load_n (&g_shmem_limit.held_bytes, __ATOMIC_ACQUIRE);
  size_t free_now = (held >= 0 && (uint64_t) held < (uint64_t) limit) ? (size_t) (limit - (size_t) held) : 0U;
  if (bytes <= free_now)
    {
      return true;
    }
  size_t evictable = shmem_get_evictable_upper_bytes ();
  return (bytes - free_now) <= evictable;
}

/*
 * shmem_may_wait_for_eviction () - Whether a request that still has no memory waits for one more round
 *
 *   return: false when its time is over
 *   round(in): rounds that it has waited for
 *   start_ns(in/out): set at round 0
 *
 * Note: With many sessions at the limit, others take what a round gives back. A count of rounds alone is over in some
 *	 milliseconds then, and the request is refused although the caches still have memory to give.
 */
static bool
shmem_may_wait_for_eviction (int round, uint64_t * start_ns)
{
  if (tl_Evict_vain_wait_ns >= SHMEM_EVICT_MAX_WAIT_NS)
    {
      return false;
    }
  struct timespec ts;
  (void) clock_gettime (CLOCK_MONOTONIC, &ts);
  uint64_t now_ns = (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;

  if (round == 0)
    {
      *start_ns = now_ns;
    }
  if (round < SHMEM_EVICT_ROUNDS)
    {
      return true;
    }
  if (now_ns - *start_ns + tl_Evict_vain_wait_ns >= SHMEM_EVICT_MAX_WAIT_NS)
    {
      return false;
    }
  (void) usleep (SHMEM_EVICT_PAUSE_USEC);
  return true;
}

/* The wait that began at start_ns (0: there was none) gave no memory. One that helped is not counted: a long request at the
 * limit can have many. */
static void
shmem_count_vain_wait (uint64_t start_ns)
{
  if (start_ns != 0ULL)
    {
      struct timespec ts;
      (void) clock_gettime (CLOCK_MONOTONIC, &ts);
      tl_Evict_vain_wait_ns += (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec - start_ns;
    }
}

/* The next request or task of this thread has its whole time to wait. */
void
shmem_reset_vain_wait (void)
{
  tl_Evict_vain_wait_ns = 0ULL;
}

static bool
shmem_has_room_for (size_t est_bytes)
{
  size_t limit = __atomic_load_n (&g_shmem_limit.limit_bytes, __ATOMIC_ACQUIRE);
  if (limit == 0U || __atomic_load_n (&g_shmem_limit.hard_limit, __ATOMIC_ACQUIRE) == 0U)
    {
      return true;
    }
  size_t withhold = shmem_get_withheld_bytes ();
  size_t eff_limit = (withhold > 0U && limit > withhold) ? (limit - withhold) : limit;
  size_t check_bytes = (est_bytes > 0U) ? est_bytes : 1U;
  int64_t held = __atomic_load_n (&g_shmem_limit.held_bytes, __ATOMIC_ACQUIRE);
  return (check_bytes <= eff_limit && held >= 0 && (uint64_t) held <= (uint64_t) (eff_limit - check_bytes));
}

bool
shmem_admit_request_limited (size_t est_bytes)
{
  if (__atomic_load_n (&g_shmem_limit.hard_limit, __ATOMIC_ACQUIRE) == 0U
      || __atomic_load_n (&g_shmem_limit.limit_bytes, __ATOMIC_ACQUIRE) == 0U)
    {
      return true;
    }
  if (shmem_has_room_for (est_bytes))
    {
      return true;
    }
  if (__atomic_load_n (&g_shmem_evict_tid, __ATOMIC_RELAXED) == memseg_self_tid ())
    {
      return true;
    }
  shmem_trim_tier1 ();
  if (shmem_has_room_for (est_bytes))
    {
      return true;
    }
  if (shmem_caller_is_never_refused ())
    {
      shmem_wake_evict_async (est_bytes);
      return true;
    }
  size_t limit = __atomic_load_n (&g_shmem_limit.limit_bytes, __ATOMIC_ACQUIRE);
  size_t want = (est_bytes > 0U) ? est_bytes : MEMSEG_MIN_EXTENT_BYTES;
  if (want <= shmem_get_dba_reserve_bytes () && shmem_caller_is_dba_emergency ())
    {
      /* it gets in below at any amount: waiting first would only make each of its requests late */
      shmem_wake_evict_async (want);
      return true;
    }
  shmem_evict_cb_t cb = __atomic_load_n (&g_shmem_evict_cb, __ATOMIC_ACQUIRE);
  if (cb != NULL)
    {
      uint64_t start_ns = 0ULL;
      for (int round = 0; shmem_may_wait_for_eviction (round, &start_ns); round++)
	{
	  if (limit > 0U && !shmem_request_can_fit (want, limit))
	    {
	      break;
	    }
	  uint64_t seen_gen = shmem_get_evict_gen_a ();
	  if (!cb (true, seen_gen, want))
	    {
	      break;
	    }
	  shmem_trim_tier1 ();
	  if (shmem_has_room_for (est_bytes))
	    {
	      return true;
	    }
	}
      shmem_count_vain_wait (start_ns);
    }
  /* One DBA connection gets in at any amount: it must see what holds the memory. What it takes is counted. */
  shmem_dba_claim_cb_t claim_cb = __atomic_load_n (&g_shmem_dba_claim_cb, __ATOMIC_ACQUIRE);
  if (claim_cb != NULL && want <= shmem_get_dba_reserve_bytes ()
      && (shmem_caller_is_dba_emergency () || claim_cb (want)))
    {
      return true;
    }
  shmem_set_limit_error (ARG_FILE_LINE, want);
  return false;
}

/* What shmem_heap_alloc_limited_keep_room () leaves below the mark at which the gate refuses new work. */
static size_t
shmem_get_new_work_room (void)
{
  size_t limit = __atomic_load_n (&g_shmem_limit.limit_bytes, __ATOMIC_ACQUIRE);
  size_t min_req = __atomic_load_n (&g_shmem_limit.min_required_bytes, __ATOMIC_ACQUIRE);

  return (limit > min_req) ? MIN (SHMEM_NEW_WORK_ROOM_MAX_BYTES, (limit - min_req) / 2U) : 0U;
}

/* When a wait for room gave nothing, and for how much room. A lock entry waits with the mutex of its resource held:
 * others that want the same class stand in a line, and would wait one after the other for what the first did not
 * get. */
static uint64_t g_shmem_vain_room_ns = 0ULL;
static size_t g_shmem_vain_room_bytes = 0U;

static uint64_t
shmem_now_ns (void)
{
  struct timespec ts;
  (void) clock_gettime (CLOCK_MONOTONIC, &ts);
  return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

/* room(in): what must still be free after the charge */
static MEMSEG_NOINLINE_COLD bool
shmem_reclaim_and_charge (size_t bytes, size_t room)
{
  if (__atomic_load_n (&g_shmem_evict_tid, __ATOMIC_RELAXED) == memseg_self_tid ())
    {
      return false;
    }
  size_t limit = __atomic_load_n (&g_shmem_limit.limit_bytes, __ATOMIC_ACQUIRE);
  size_t min_req = __atomic_load_n (&g_shmem_limit.min_required_bytes, __ATOMIC_ACQUIRE);
  if (limit > 0U && (bytes > limit || bytes > ((limit > min_req) ? (limit - min_req) : 0U)))
    {
      return false;
    }
  if (limit > 0U && !shmem_request_can_fit (bytes + room, limit))
    {
      return false;
    }
  shmem_trim_tier1 ();
  if (shmem_try_charge_ex (bytes, false, room))
    {
      return true;
    }
  shmem_evict_cb_t cb = __atomic_load_n (&g_shmem_evict_cb, __ATOMIC_ACQUIRE);
  if (cb == NULL)
    {
      return false;
    }
  if (room > 0U && room >= __atomic_load_n (&g_shmem_vain_room_bytes, __ATOMIC_RELAXED)
      && shmem_now_ns () - __atomic_load_n (&g_shmem_vain_room_ns, __ATOMIC_RELAXED) < SHMEM_EVICT_MAX_WAIT_NS)
    {
      return false;
    }
  const size_t withhold = shmem_get_withheld_bytes ();
  uint64_t start_ns = 0ULL;
  for (int round = 0; shmem_may_wait_for_eviction (round, &start_ns); round++)
    {
      /* the reserves stay free: without them no round would help, and each costs the caches of others. The claim of the
       * DBA below still gets its turn. */
      if (limit > 0U && !shmem_request_can_fit (bytes + room, (limit > withhold) ? (limit - withhold) : limit))
	{
	  break;
	}
      uint64_t seen_gen = shmem_get_evict_gen_a ();
      if (!cb (true, seen_gen, bytes + room))
	{
	  break;
	}
      shmem_trim_tier1 ();
      if (shmem_try_charge_ex (bytes, false, room))
	{
	  return true;
	}
    }
  shmem_count_vain_wait (start_ns);
  if (room > 0U && start_ns != 0ULL)
    {
      __atomic_store_n (&g_shmem_vain_room_bytes, room, __ATOMIC_RELAXED);
      __atomic_store_n (&g_shmem_vain_room_ns, shmem_now_ns (), __ATOMIC_RELAXED);
    }
  shmem_dba_claim_cb_t claim_cb = __atomic_load_n (&g_shmem_dba_claim_cb, __ATOMIC_ACQUIRE);
  /* the slot of the DBA does not help a caller that must leave more than it */
  if (room == 0U && claim_cb != NULL && claim_cb (bytes))
    {
      if (shmem_try_charge (bytes))
	{
	  return true;
	}
    }
  return false;
}

static void *shmem_borrow_sibling (shmem_heap_t * heap, shmem_shard_t * sh, size_t req_chunk);

static MEMSEG_NOINLINE_COLD bool
shmem_rv_wait_and_charge (shmem_heap_t * heap, shmem_shard_t * sh, size_t req_chunk, size_t min_ext_sz,
			  void **reused_out)
{
  if (reused_out != NULL)
    {
      *reused_out = NULL;
    }
  __atomic_add_fetch (&g_shmem_limit.rv_reserve_waiters, 1U, __ATOMIC_SEQ_CST);
  /* Bump shared reclaim epoch so threads flush shared_tcache once on their next free without touching workmem heaps. */
  __atomic_fetch_add (&g_shmem_limit.reclaim_epoch, 1ULL, __ATOMIC_ACQ_REL);
  int max_rounds = (__atomic_load_n (&g_shmem_evict_cb, __ATOMIC_ACQUIRE) != NULL)
    ? SHMEM_RV_WAIT_ROUNDS : SHMEM_RV_RECOVERY_WAIT_ROUNDS;
  bool ok = false;
  for (int round = 0; round < max_rounds; round++)
    {
      shmem_trim_tier1 ();
      if (sh != NULL)
	{
	  size_t taken = 0;
	  pthread_mutex_lock (&sh->lock);
	  memseg_chunk_hdr_t *hdr = memseg_fl_alloc_reuse (&sh->fl, req_chunk, &taken);
	  if (hdr != NULL)
	    {
	      __atomic_store_n (&sh->live_bytes, sh->live_bytes + taken, __ATOMIC_RELAXED);
	      pthread_mutex_unlock (&sh->lock);
	      if (reused_out != NULL)
		{
		  *reused_out = (void *) (hdr + 1);
		}
	      ok = true;
	      break;
	    }
	  pthread_mutex_unlock (&sh->lock);
	  void *borrowed = shmem_borrow_sibling (heap, sh, req_chunk);
	  if (borrowed != NULL)
	    {
	      if (reused_out != NULL)
		{
		  *reused_out = borrowed;
		}
	      ok = true;
	      break;
	    }
	}
      if (shmem_try_charge (min_ext_sz) || shmem_try_charge_ex (min_ext_sz, true, 0U))
	{
	  ok = true;
	  break;
	}
      shmem_wake_evict_async (min_ext_sz);
      pthread_mutex_lock (&g_shmem_rv_wait_mutex);
      if (shmem_try_charge_ex (min_ext_sz, true, 0U))
	{
	  pthread_mutex_unlock (&g_shmem_rv_wait_mutex);
	  ok = true;
	  break;
	}
      struct timespec ts;
      (void) clock_gettime (CLOCK_REALTIME, &ts);
      ts.tv_nsec += SHMEM_RV_WAIT_STEP_NS;
      if (ts.tv_nsec >= 1000000000L)
	{
	  ts.tv_sec += 1;
	  ts.tv_nsec -= 1000000000L;
	}
      (void) pthread_cond_timedwait (&g_shmem_rv_wait_cond, &g_shmem_rv_wait_mutex, &ts);
      pthread_mutex_unlock (&g_shmem_rv_wait_mutex);
    }
  __atomic_sub_fetch (&g_shmem_limit.rv_reserve_waiters, 1U, __ATOMIC_SEQ_CST);
  return ok;
}

/* There was no room for bytes: counts them over the limit for a caller that it never refuses. */
static bool
shmem_count_if_never_refused (size_t bytes)
{
  if (!shmem_caller_is_never_refused ())
    {
      return false;
    }
  shmem_wake_evict_async (bytes);
  __atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) bytes, __ATOMIC_RELEASE);
  return true;
}

/* The DBA connection that the gate lets in at any amount gets the plan of its statement too. */
static bool
shmem_count_if_dba_emergency (size_t bytes)
{
  if (bytes > shmem_get_dba_reserve_bytes () || !shmem_caller_is_dba_emergency ())
    {
      return false;
    }
  __atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) bytes, __ATOMIC_RELEASE);
  return true;
}

/* Asked when everything else has refused the bytes, or before it by a caller that has the slot. */
static bool
shmem_dba_may_take (size_t bytes)
{
  shmem_dba_take_cb_t cb = __atomic_load_n (&g_shmem_dba_take_cb, __ATOMIC_ACQUIRE);
  return (cb != NULL && cb (bytes));
}

/* The same DBA connection gets its session and its locks past the limit, in small pieces that are bounded in all. */
static bool
shmem_count_if_dba_may_take (size_t bytes)
{
  if (!shmem_dba_may_take (bytes))
    {
      return false;
    }
  __atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) bytes, __ATOMIC_RELEASE);
  return true;
}

bool
shmem_try_charge_external_limited (size_t bytes, bool allow_reclaim)
{
  if (shmem_try_charge (bytes) || shmem_count_if_never_refused (bytes))
    {
      return true;
    }
  if (!allow_reclaim)
    {
      shmem_wake_evict_async (bytes);
      return false;
    }
  return shmem_reclaim_and_charge (bytes, 0U) || shmem_count_if_dba_may_take (bytes);
}

void
shmem_charge_external_unlimited (size_t bytes)
{
  if (bytes == 0U)
    {
      return;
    }
  __atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) bytes, __ATOMIC_RELEASE);
}

void
shmem_uncharge_external (size_t bytes)
{
  shmem_uncharge (bytes);
}

void
shmem_heap_get_stats (shmem_stat_t * out_stats, size_t count)
{
  size_t n = MIN (count, (size_t) SHMEM_ID_COUNT);
  int64_t cached_per_slot[SHMEM_TCACHE_SLOTS] = { 0 };
#if defined (SERVER_MODE)
  pthread_mutex_lock (&g_shared_tcache_list_lock);
  for (const shmem_tcache_t * tc = g_shared_tcache_list; tc != NULL; tc = tc->next)
    {
      for (int s = 0; s < SHMEM_TCACHE_SLOTS; s++)
	{
	  cached_per_slot[s] += (int64_t) __atomic_load_n (&tc->cached_bytes[s], __ATOMIC_RELAXED);
	}
    }
  pthread_mutex_unlock (&g_shared_tcache_list_lock);
#endif
  for (size_t i = 0; i < n; i++)
    {
      const shmem_heap_t *h = &g_shared_heaps[i];
      int64_t held = __atomic_load_n (&h->held_bytes, __ATOMIC_RELAXED);
      int64_t live = __atomic_load_n (&h->large_live_bytes, __ATOMIC_RELAXED);
      if (__atomic_load_n (&g_shared_inited, __ATOMIC_ACQUIRE) != 0)
	{
	  for (uint32_t s = 0; s < h->n_shards; s++)
	    {
	      live += (int64_t) __atomic_load_n (&g_shared_shards[h->shard_base_idx + s].live_bytes, __ATOMIC_RELAXED);
	    }
	}
      if (h->tcache_slot >= 0)
	{
	  live -= cached_per_slot[h->tcache_slot];
	}
      if (held < 0)
	{
	  held = 0;
	}
      if (live < 0)
	{
	  live = 0;
	}
      out_stats[i].name = h->name;
      out_stats[i].held_bytes = (uint64_t) held;
      out_stats[i].live_bytes = (uint64_t) live;
      out_stats[i].free_bytes = (held > live) ? (uint64_t) (held - live) : 0ULL;
      out_stats[i].preaccounted = h->preaccounted;
    }
}

bool
memseg_is_request_thread (void)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = cubthread::tl_Entry_p;
  return (thread_p != NULL && thread_p->type == TT_WORKER);
#else
  return false;
#endif
}

#if !defined (NDEBUG)
static size_t g_memseg_debug_uncounted_bytes = 0;

void *
memseg_debug_alloc_uncounted (size_t size)
{
  if (size == 0)
    {
      return NULL;
    }
#if !defined (WINDOWS)
  void *p = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED)
    {
      return NULL;
    }
#else
  void *p = VirtualAlloc (NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (p == NULL)
    {
      return NULL;
    }
#endif
  __atomic_fetch_add (&g_memseg_debug_uncounted_bytes, size, __ATOMIC_RELAXED);
  return p;
}

void
memseg_debug_free_uncounted (void *ptr, size_t size)
{
  if (ptr == NULL || size == 0)
    {
      return;
    }
#if !defined (WINDOWS)
  (void) munmap (ptr, size);
#else
  (void) VirtualFree (ptr, 0, MEM_RELEASE);
#endif
  __atomic_fetch_sub (&g_memseg_debug_uncounted_bytes, size, __ATOMIC_RELAXED);
}

size_t
memseg_get_debug_uncounted_bytes (void)
{
  return __atomic_load_n (&g_memseg_debug_uncounted_bytes, __ATOMIC_RELAXED);
}

#if defined (SERVER_MODE)
void
memseg_debug_rv_guard_suspend (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      cur_thr->inc_in_rv_debug_diag ();
    }
}

void
memseg_debug_rv_guard_resume (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      cur_thr->dec_in_rv_debug_diag ();
    }
}
#endif
#endif /* !NDEBUG */

#if defined (SERVER_MODE)
void
memseg_rv_critical_enter (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      cur_thr->inc_in_rv_critical_path ();
    }
}

void
memseg_rv_critical_leave (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      cur_thr->dec_in_rv_critical_path ();
    }
}

bool
memseg_in_rv_critical_path (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  return (cur_thr != NULL && cur_thr->get_in_rv_critical_path () > 0);
}

void
memseg_rv_optional_enter (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      cur_thr->inc_in_rv_optional_insert ();
    }
}

void
memseg_rv_optional_leave (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      cur_thr->dec_in_rv_optional_insert ();
    }
}

void
memseg_rv_reserve_enter (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      cur_thr->inc_in_rv_reserve ();
    }
}

void
memseg_rv_reserve_leave (void)
{
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      cur_thr->dec_in_rv_reserve ();
    }
}
#endif

static bool
shmem_rv_policy (const shmem_heap_t * heap, bool * allow_rv_reserve_out, bool * skip_reclaim_out)
{
  bool allow_rv_reserve = false;
  bool skip_reclaim = false;
#if defined (SERVER_MODE)
  THREAD_ENTRY *cur_thr = cubthread::tl_Entry_p;
  if (cur_thr != NULL)
    {
      bool in_rv_critical = (cur_thr->get_in_rv_critical_path () > 0);
      bool in_rv_optional = (cur_thr->get_in_rv_optional_insert () > 0);
      bool in_rv_reserve = (cur_thr->get_in_rv_reserve () > 0);
      bool in_rv_debug_diag = false;
#if !defined (NDEBUG)
      in_rv_debug_diag = (cur_thr->get_in_rv_debug_diag () > 0);
#endif
      ptrdiff_t id = heap - g_shared_heaps;
      bool is_rv_reserved_heap = (id == SHMEM_ID_PGBUF_CTRL || id == SHMEM_ID_LOG_MGR || id == SHMEM_ID_VACUUM
				  || id == SHMEM_ID_TRAN_TABLE || id == SHMEM_ID_DWB_CTRL || id == SHMEM_ID_ERROR_MGR);
#if !defined (NDEBUG)
      bool is_rv_advisory_heap = (id == SHMEM_ID_BESTSPACE || id == SHMEM_ID_OOS_BESTSPACE);
      if (in_rv_critical && !in_rv_debug_diag)
	{
	  assert (in_rv_optional || in_rv_reserve || is_rv_reserved_heap || is_rv_advisory_heap);
	}
#endif
      skip_reclaim = in_rv_debug_diag || (in_rv_critical && in_rv_optional);
      allow_rv_reserve = in_rv_critical && !in_rv_optional && !in_rv_debug_diag
	&& (in_rv_reserve || is_rv_reserved_heap);
    }
#else
  (void) heap;
#endif
  *allow_rv_reserve_out = allow_rv_reserve;
  *skip_reclaim_out = skip_reclaim;
  return allow_rv_reserve;
}

static void *
shmem_alloc_large (shmem_heap_t * heap, size_t size, bool * already_zero_out, int limit_mode)
{
  if (already_zero_out != NULL)
    {
      *already_zero_out = false;
    }
  tl_Shmem_refused = false;
  if (size > MEMSEG_MAX_ALLOC_SIZE)
    {
      /* as the work heaps */
      return NULL;
    }
  bool allow_rv_reserve = false;
  bool skip_reclaim = false;
  (void) shmem_rv_policy (heap, &allow_rv_reserve, &skip_reclaim);
  bool is_error_mgr = ((heap - g_shared_heaps) == SHMEM_ID_ERROR_MGR);
  bool from_err_overflow = false;
  bool may_refuse = shmem_may_refuse (limit_mode, size);
  size_t map_sz = memseg_align_up (size, MEMSEG_GRANULE_SIZE);
  bool preacc = heap->preaccounted;
  if (!preacc)
    {
      if (!shmem_try_charge (map_sz))
	{
	  bool bypassed = false;
	  may_refuse = may_refuse && !shmem_caller_is_never_refused ();
	  if (skip_reclaim)
	    {
	      bypassed = !may_refuse || (limit_mode == SHMEM_LIMIT_THROWING && shmem_caller_holds_resource ());
	      if (!bypassed)
		{
		  return NULL;
		}
	    }
	  else if (is_error_mgr && shmem_try_charge_error_overflow (map_sz))
	    {
	      from_err_overflow = true;
	    }
	  else if (allow_rv_reserve)
	    {
	      /* Never wait synchronously on shmem-evict: RV callers may hold a page latch that Tier 2b needs. */
	      shmem_trim_tier1 ();
	      if (!shmem_try_charge (map_sz))
		{
		  shmem_wake_evict_async (map_sz);
		  if (shmem_try_charge_ex (map_sz, true, 0U))
		    {
		      __atomic_fetch_add (&g_shmem_limit.reclaim_epoch, 1ULL, __ATOMIC_ACQ_REL);
		    }
		  else
		    {
		      /* Only a request that can be refused waits: the others pass anyway, and may hold a page latch. */
		      bypassed = !may_refuse || (limit_mode == SHMEM_LIMIT_THROWING && shmem_caller_holds_resource ());
		      if (!bypassed && !shmem_rv_wait_and_charge (heap, NULL, 0U, map_sz, NULL))
			{
			  shmem_set_limit_error (ARG_FILE_LINE, map_sz);
			  return NULL;
			}
		    }
		}
	    }
	  else if (limit_mode == SHMEM_LIMIT_THROWING && shmem_caller_holds_resource ())
	    {
	      /* Never wait synchronously on shmem-evict: caller may hold a page latch that Tier 2b needs. */
	      shmem_trim_tier1 ();
	      if (!shmem_try_charge (map_sz))
		{
		  shmem_wake_evict_async (map_sz);
		  bypassed = true;
		}
	    }
	  else if (!may_refuse)
	    {
	      /* Counted and never refused: below 1 MiB, or for a caller or a block that the limit does not refuse. */
	      shmem_trim_tier1 ();
	      if (!shmem_try_charge (map_sz))
		{
		  shmem_wake_evict_async (map_sz);
		  bypassed = true;
		}
	    }
	  else if (!shmem_reclaim_and_charge (map_sz, 0U) && !shmem_count_if_dba_may_take (map_sz))
	    {
	      shmem_set_limit_error (ARG_FILE_LINE, map_sz);
	      return NULL;
	    }
	  if (bypassed)
	    {
	      /* Throwing allocators cannot safely unwind held pgbuf/csect/topop; stay counted in held_bytes. */
	      __atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) map_sz, __ATOMIC_RELEASE);
	    }
	}
    }
  void *raw_base = NULL;
  size_t raw_size = 0;
  void *base = memseg_os_mmap_aligned (map_sz, &raw_base, &raw_size);
  if (base == NULL)
    {
      if (!preacc)
	{
	  if (from_err_overflow)
	    {
	      shmem_uncharge_error_overflow (map_sz);
	    }
	  shmem_uncharge (map_sz);
	}
      return NULL;
    }
  memseg_extent_meta_t *meta = (memseg_extent_meta_t *) memseg_boot_calloc (sizeof (memseg_extent_meta_t));
  if (meta == NULL)
    {
      memseg_os_munmap (raw_base, raw_size);
      if (!preacc)
	{
	  if (from_err_overflow)
	    {
	      shmem_uncharge_error_overflow (map_sz);
	    }
	  shmem_uncharge (map_sz);
	}
      return NULL;
    }
  meta->heap_kind = MEMSEG_KIND_SHARED_LARGE;
  meta->sh_tcache_slot = -1;
  meta->ext_flags = from_err_overflow ? MEMSEG_EXT_FLAG_ERR_OVERFLOW : 0U;
  meta->base = base;
  meta->size = map_sz;
  meta->ext_owner = heap;
  meta->owner_heap = (workmem_heap_t *) raw_base;
  meta->seg_granule_offset = (uint32_t) (raw_size >> 12);
  if (!memseg_side_table_set_range (base, map_sz, meta))
    {
      memseg_boot_free (meta);
      memseg_os_munmap (raw_base, raw_size);
      if (!preacc)
	{
	  if (from_err_overflow)
	    {
	      shmem_uncharge_error_overflow (map_sz);
	    }
	  shmem_uncharge (map_sz);
	}
      return NULL;
    }
  pthread_mutex_lock (&heap->large_lock);
  meta->prev = NULL;
  meta->next = heap->large_head;
  if (heap->large_head != NULL)
    {
      heap->large_head->prev = meta;
    }
  heap->large_head = meta;
  shmem_add_held (heap, (int64_t) map_sz);
  __atomic_store_n (&heap->large_live_bytes, heap->large_live_bytes + (int64_t) map_sz, __ATOMIC_RELAXED);
  pthread_mutex_unlock (&heap->large_lock);
#if !defined (WINDOWS)
  if (already_zero_out != NULL)
    {
      *already_zero_out = true;
    }
#endif
  return base;
}

static inline size_t
shmem_pick_shard (const shmem_heap_t * heap)
{
  if (heap->n_shards == 1U)
    {
      return (size_t) heap->shard_base_idx;
    }
  uint64_t tid = memseg_self_tid ();
  return (size_t) heap->shard_base_idx + (size_t) (tid & (heap->n_shards - 1U));
}

static void *
shmem_borrow_sibling (shmem_heap_t * heap, shmem_shard_t * sh, size_t req_chunk)
{
  if (heap->n_shards <= 1U)
    {
      return NULL;
    }
  size_t base_idx = (size_t) heap->shard_base_idx;
  size_t start_off = (size_t) (sh - &g_shared_shards[base_idx]);
  size_t taken = 0;
  for (size_t off = 1U; off < heap->n_shards; off++)
    {
      shmem_shard_t *sib = &g_shared_shards[base_idx + ((start_off + off) & (heap->n_shards - 1U))];
      pthread_mutex_lock (&sib->lock);
      memseg_chunk_hdr_t *hdr = memseg_fl_alloc_reuse (&sib->fl, req_chunk, &taken);
      if (hdr != NULL)
	{
	  __atomic_store_n (&sib->live_bytes, sib->live_bytes + taken, __ATOMIC_RELAXED);
	  pthread_mutex_unlock (&sib->lock);
	  return (void *) (hdr + 1);
	}
      pthread_mutex_unlock (&sib->lock);
    }
  return NULL;
}

static MEMSEG_NOINLINE_COLD void *
shmem_alloc_slow (shmem_heap_t * heap, size_t req_chunk, int limit_mode)
{
  bool allow_rv_reserve = false;
  bool skip_reclaim = false;
  (void) shmem_rv_policy (heap, &allow_rv_reserve, &skip_reclaim);
  shmem_shard_t *sh = &g_shared_shards[shmem_pick_shard (heap)];
  size_t taken = 0;

  pthread_mutex_lock (&sh->lock);
  memseg_chunk_hdr_t *hdr = memseg_fl_alloc_reuse (&sh->fl, req_chunk, &taken);
  if (hdr != NULL)
    {
      __atomic_store_n (&sh->live_bytes, sh->live_bytes + taken, __ATOMIC_RELAXED);
      pthread_mutex_unlock (&sh->lock);
      return (void *) (hdr + 1);
    }
  size_t ext_sz = memseg_extent_bytes_for (req_chunk, sh->next_extent_bytes);
  pthread_mutex_unlock (&sh->lock);

  /* Refill strictly outside shard lock (PAR-05). */
  bool preacc = heap->preaccounted;
  bool from_rv_reserve = false;
  bool is_error_mgr = ((heap - g_shared_heaps) == SHMEM_ID_ERROR_MGR);
  bool from_err_overflow = false;
  bool may_refuse = shmem_may_refuse (limit_mode, req_chunk);
  tl_Shmem_refused = false;
  size_t min_ext_sz = memseg_extent_bytes_for (req_chunk, MEMSEG_MIN_EXTENT_BYTES);
  /* The lock table does not give its extents back: one larger than needed never comes out of the room for new work, and
   * for an entry of a row lock (SHMEM_LIMIT_KEEP_ROOM) the smallest one does not either. */
  const size_t keep = ((heap - g_shared_heaps) == SHMEM_ID_LOCK_TABLE) ? shmem_get_new_work_room () : 0U;
  const size_t room = (limit_mode == SHMEM_LIMIT_KEEP_ROOM && !shmem_caller_is_never_refused ()
		       && !memseg_in_rv_critical_path ())? keep : 0U;
  if (!preacc)
    {
      bool charged = shmem_try_charge_ex (ext_sz, false, (min_ext_sz < ext_sz) ? keep : room);
      if (!charged && min_ext_sz < ext_sz)
	{
	  ext_sz = min_ext_sz;
	  charged = shmem_try_charge_ex (ext_sz, false, room);
	}
      if (!charged)
	{
	  /* Borrowing from sibling shards uses 0 new OS bytes. */
	  void *borrowed = shmem_borrow_sibling (heap, sh, req_chunk);
	  if (borrowed != NULL)
	    {
	      return borrowed;
	    }
	  bool bypassed = false;
	  may_refuse = may_refuse && !shmem_caller_is_never_refused ();
	  if (skip_reclaim)
	    {
	      bypassed = !may_refuse || (limit_mode == SHMEM_LIMIT_THROWING && shmem_caller_holds_resource ());
	      if (!bypassed)
		{
		  return NULL;
		}
	    }
	  else if (is_error_mgr && shmem_try_charge_error_overflow (min_ext_sz))
	    {
	      /* Bound error-manager overflow outside the normal limit so limit errors format without recursing. */
	      ext_sz = min_ext_sz;
	      from_err_overflow = true;
	    }
	  else if (allow_rv_reserve)
	    {
	      /* Draw only the smallest extent from the RV reserve, strictly last, without blocking on shmem-evict. */
	      ext_sz = min_ext_sz;
	      shmem_trim_tier1 ();
	      if (!shmem_try_charge (ext_sz))
		{
		  shmem_wake_evict_async (ext_sz);
		  if (shmem_try_charge_ex (ext_sz, true, 0U))
		    {
		      __atomic_fetch_add (&g_shmem_limit.reclaim_epoch, 1ULL, __ATOMIC_ACQ_REL);
		      from_rv_reserve = true;
		    }
		  else
		    {
		      /* Only a request that can be refused waits: the others pass anyway, and may hold a page latch. */
		      bypassed = !may_refuse || (limit_mode == SHMEM_LIMIT_THROWING && shmem_caller_holds_resource ());
		      if (!bypassed)
			{
			  void *reused = NULL;
			  if (!shmem_rv_wait_and_charge (heap, sh, req_chunk, ext_sz, &reused))
			    {
			      shmem_set_limit_error (ARG_FILE_LINE, ext_sz);
			      return NULL;
			    }
			  if (reused != NULL)
			    {
			      return reused;
			    }
			  from_rv_reserve = true;
			}
		    }
		}
	    }
	  else if (limit_mode == SHMEM_LIMIT_THROWING && shmem_caller_holds_resource ())
	    {
	      /* Never wait synchronously on shmem-evict: caller may hold a page latch that Tier 2b needs. */
	      ext_sz = min_ext_sz;
	      shmem_trim_tier1 ();
	      if (!shmem_try_charge (ext_sz))
		{
		  shmem_wake_evict_async (ext_sz);
		  bypassed = true;
		}
	    }
	  else if (!may_refuse)
	    {
	      /* Counted and never refused: below 1 MiB, or for a caller or a block that the limit does not refuse. */
	      ext_sz = min_ext_sz;
	      shmem_trim_tier1 ();
	      if (!shmem_try_charge (ext_sz))
		{
		  shmem_wake_evict_async (ext_sz);
		  bypassed = true;
		}
	    }
	  else if (!shmem_reclaim_and_charge (ext_sz, room) && !shmem_count_if_dba_may_take (ext_sz))
	    {
	      shmem_set_limit_error (ARG_FILE_LINE, ext_sz);
	      return NULL;
	    }
	  if (bypassed)
	    {
	      /* Carve only the smallest extent when bypassing refusal for held resources; stay counted. */
	      ext_sz = min_ext_sz;
	      __atomic_fetch_add (&g_shmem_limit.held_bytes, (int64_t) ext_sz, __ATOMIC_RELEASE);
	    }
	}
    }

  void *raw_base = NULL;
  size_t raw_size = 0;
  void *base = memseg_os_mmap_aligned (ext_sz, &raw_base, &raw_size);
  if (base == NULL)
    {
      if (!preacc)
	{
	  if (from_err_overflow)
	    {
	      shmem_uncharge_error_overflow (ext_sz);
	    }
	  shmem_uncharge (ext_sz);
	}
      if (ext_sz > min_ext_sz)
	{
	  bool retry_from_rv = false;
	  bool retry_charged = preacc || shmem_try_charge (min_ext_sz);
	  if (!retry_charged && allow_rv_reserve)
	    {
	      retry_charged = shmem_try_charge_ex (min_ext_sz, true, 0U);
	      if (retry_charged)
		{
		  __atomic_fetch_add (&g_shmem_limit.reclaim_epoch, 1ULL, __ATOMIC_ACQ_REL);
		  retry_from_rv = true;
		}
	    }
	  if (retry_charged)
	    {
	      base = memseg_os_mmap_aligned (min_ext_sz, &raw_base, &raw_size);
	      if (base != NULL)
		{
		  ext_sz = min_ext_sz;
		  from_rv_reserve = retry_from_rv;
		}
	      else if (!preacc)
		{
		  shmem_uncharge (min_ext_sz);
		}
	    }
	}
    }
  if (base == NULL)
    {
      /* Cold OOM fallback: borrow free room from sibling shards of the same heap. */
      return shmem_borrow_sibling (heap, sh, req_chunk);
    }
  memseg_extent_meta_t *meta = (memseg_extent_meta_t *) memseg_boot_calloc (sizeof (memseg_extent_meta_t));
  if (meta == NULL)
    {
      memseg_os_munmap (raw_base, raw_size);
      if (!preacc)
	{
	  if (from_err_overflow)
	    {
	      shmem_uncharge_error_overflow (ext_sz);
	    }
	  shmem_uncharge (ext_sz);
	}
      return NULL;
    }
  meta->heap_kind = MEMSEG_KIND_SHARED;
  meta->sh_tcache_slot = heap->tcache_slot;
  meta->ext_flags = from_err_overflow ? MEMSEG_EXT_FLAG_ERR_OVERFLOW : 0U;
  meta->base = base;
  meta->size = ext_sz;
  meta->ext_owner = sh;
  meta->owner_heap = (workmem_heap_t *) raw_base;
  meta->seg_granule_offset = (uint32_t) (raw_size >> 12);
  if (!memseg_side_table_set_range (base, ext_sz, meta))
    {
      memseg_boot_free (meta);
      memseg_os_munmap (raw_base, raw_size);
      if (!preacc)
	{
	  if (from_err_overflow)
	    {
	      shmem_uncharge_error_overflow (ext_sz);
	    }
	  shmem_uncharge (ext_sz);
	}
      return NULL;
    }

  pthread_mutex_lock (&sh->lock);
  if (!from_rv_reserve && !from_err_overflow)
    {
      sh->next_extent_bytes = memseg_next_extent_step (MAX (ext_sz, sh->next_extent_bytes));
    }
  meta->prev = NULL;
  meta->next = sh->extents_head;
  if (sh->extents_head != NULL)
    {
      sh->extents_head->prev = meta;
    }
  sh->extents_head = meta;
  memseg_extent_init_chunks (&sh->fl, meta->base, meta->size);
  hdr = memseg_fl_alloc_reuse (&sh->fl, req_chunk, &taken);
  assert (hdr != NULL);
  sh->held_bytes += ext_sz;
  __atomic_store_n (&sh->live_bytes, sh->live_bytes + taken, __ATOMIC_RELAXED);
  shmem_add_held (heap, (int64_t) ext_sz);
  pthread_mutex_unlock (&sh->lock);
  return (void *) (hdr + 1);
}

static void *
shmem_alloc_by_ptr_ex (shmem_heap_t * heap, size_t size, bool * already_zero_out, int limit_mode)
{
  if (already_zero_out != NULL)
    {
      *already_zero_out = false;
    }
  if (heap == NULL)
    {
      return NULL;
    }
  if (size == 0)
    {
      size = 1;
    }
#if !defined (NDEBUG)
  if (__atomic_load_n (&g_memseg_use_sys_malloc, __ATOMIC_RELAXED))
    {
      tl_Shmem_refused = false;
      return cub_sys_malloc (size, "memseg sys passthrough");
    }
#endif
  shmem_ensure_init ();
  if (size > MEMSEG_LARGE_THRESHOLD)
    {
      return shmem_alloc_large (heap, size, already_zero_out, limit_mode);
    }
  size_t req_chunk = memseg_align_up (size + sizeof (memseg_chunk_hdr_t), MEMSEG_ALIGN);
  if (req_chunk < MEMSEG_MIN_CHUNK_BYTES)
    {
      req_chunk = MEMSEG_MIN_CHUNK_BYTES;
    }
  if (req_chunk > MEMSEG_MAX_EXTENT_BYTES - sizeof (memseg_chunk_hdr_t))
    {
      return shmem_alloc_large (heap, size, already_zero_out, limit_mode);
    }

  int8_t slot = heap->tcache_slot;
  if (__builtin_expect (slot >= 0, 1))
    {
      int bin = shmem_tcache_bin_idx (req_chunk);
      if (__builtin_expect (bin >= 0, 1))
	{
	  shmem_tcache_t *tc = shmem_tcache_get ();
	  if (__builtin_expect (tc != NULL, 1))
	    {
	      shmem_tcache_bin_t *tb = &tc->bins[slot][bin];
	      void *p = tb->head;
	      if (__builtin_expect (p != NULL, 1))
		{
		  tb->head = *(void **) p;
		  tb->count--;
		  assert (tc->cached_bytes[slot] >= req_chunk);
		  __atomic_store_n (&tc->cached_bytes[slot], tc->cached_bytes[slot] - req_chunk, __ATOMIC_RELAXED);
#if !defined (NDEBUG)
		  shmem_tcache_unpoison (((memseg_chunk_hdr_t *) p) - 1, p, req_chunk);
#endif
		  return p;
		}
	    }
	}
    }

  return shmem_alloc_slow (heap, req_chunk, limit_mode);
}

static inline void *
shmem_alloc_by_ptr (shmem_heap_t * heap, size_t size)
{
  return shmem_alloc_by_ptr_ex (heap, size, NULL, SHMEM_LIMIT_UNLIMITED);
}

static void
shmem_free_meta (memseg_extent_meta_t * meta, void *ptr)
{
  if (meta->heap_kind == MEMSEG_KIND_SHARED_LARGE)
    {
      shmem_heap_t *heap = (shmem_heap_t *) meta->ext_owner;
      bool preacc = heap->preaccounted;
      bool err_overflow = (meta->ext_flags & MEMSEG_EXT_FLAG_ERR_OVERFLOW) != 0U;
      size_t logical_sz = meta->size;
      pthread_mutex_lock (&heap->large_lock);
      workmem_session_unlink_ext (&heap->large_head, meta);
      memseg_side_table_clear_range (meta->base, logical_sz);
      shmem_add_held (heap, -((int64_t) logical_sz));
      __atomic_store_n (&heap->large_live_bytes, heap->large_live_bytes - (int64_t) logical_sz, __ATOMIC_RELAXED);
      void *raw_base = meta->owner_heap;
      size_t raw_size = (size_t) meta->seg_granule_offset << 12;
      pthread_mutex_unlock (&heap->large_lock);
      memseg_os_munmap (raw_base, raw_size);
      if (!preacc)
	{
	  if (err_overflow)
	    {
	      shmem_uncharge_error_overflow (logical_sz);
	    }
	  shmem_uncharge (logical_sz);
	}
      memseg_boot_free (meta);
      return;
    }

  shmem_shard_t *sh = (shmem_shard_t *) meta->ext_owner;
  shmem_heap_t *heap = sh->heap;
  bool preacc = heap->preaccounted;
  memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
  if (__builtin_expect ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0, 0))
    {
      ptr = (char *) ptr - hdr->prev_size;
      hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
    }
  void *unmap_raw = NULL;
  size_t unmap_sz = 0;
  size_t unmap_logical_sz = 0;
  bool unmap_err_overflow = false;
  memseg_extent_meta_t *free_meta = NULL;

  pthread_mutex_lock (&sh->lock);
  assert ((__atomic_load_n (&hdr->size_and_flags, __ATOMIC_RELAXED) & MEMSEG_FLAG_CACHED) == 0);
  size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
  bool ext_empty = memseg_chunk_release (&sh->fl, hdr);
  assert (sh->live_bytes >= csz);
  __atomic_store_n (&sh->live_bytes, sh->live_bytes - csz, __ATOMIC_RELAXED);
  if (ext_empty)
    {
      bool err_overflow = (meta->ext_flags & MEMSEG_EXT_FLAG_ERR_OVERFLOW) != 0U;
      bool pressure = err_overflow || workmem_under_pressure_fast () || shmem_under_pressure_fast ();
      if (!pressure && (sh->empty_extent == NULL || sh->empty_extent == meta
			|| !memseg_extent_is_empty (sh->empty_extent)))
	{
	  sh->empty_extent = meta;
	  memseg_fl_reinsert_extent (&sh->fl, meta->base);
	}
      else
	{
	  if (sh->empty_extent == meta)
	    {
	      sh->empty_extent = NULL;
	    }
	  workmem_session_unlink_ext (&sh->extents_head, meta);
	  memseg_side_table_clear_range (meta->base, meta->size);
	  assert (sh->held_bytes >= meta->size);
	  sh->held_bytes -= meta->size;
	  shmem_add_held (heap, -((int64_t) meta->size));
	  unmap_raw = meta->owner_heap;
	  unmap_sz = (size_t) meta->seg_granule_offset << 12;
	  unmap_logical_sz = meta->size;
	  unmap_err_overflow = err_overflow;
	  free_meta = meta;
	}
    }
  pthread_mutex_unlock (&sh->lock);

  if (free_meta != NULL)
    {
      memseg_os_munmap (unmap_raw, unmap_sz);
      if (!preacc)
	{
	  if (unmap_err_overflow)
	    {
	      shmem_uncharge_error_overflow (unmap_logical_sz);
	    }
	  shmem_uncharge (unmap_logical_sz);
	}
      memseg_boot_free (free_meta);
    }
  else if (__builtin_expect (__atomic_load_n (&g_shmem_limit.rv_reserve_waiters, __ATOMIC_SEQ_CST) > 0U, 0))
    {
      /* Wake RV waiters so 1-shard heaps can reuse the chunk just released to sh->fl. */
      shmem_rv_wake_waiters ();
    }
}

void *
shmem_heap_alloc_unlimited (shmem_id_t id, size_t size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_alloc_by_ptr (&g_shared_heaps[id], size);
}

void *
shmem_heap_alloc_aligned_unlimited (shmem_id_t id, size_t alignment, size_t size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  if (alignment <= MEMSEG_ALIGN)
    {
      return shmem_alloc_by_ptr (&g_shared_heaps[id], size);
    }
  return memseg_alloc_aligned (shmem_get_heap_id_unlimited (id), alignment, size);
}

void *
shmem_heap_alloc_never_refused (shmem_id_t id, size_t size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_alloc_by_ptr_ex (&g_shared_heaps[id], size, NULL, SHMEM_LIMIT_NEVER_REFUSED);
}

void *
shmem_heap_alloc_unlimited_throwing (shmem_id_t id, size_t size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_alloc_by_ptr_ex (&g_shared_heaps[id], size, NULL, SHMEM_LIMIT_THROWING);
}

void *
shmem_heap_alloc_aligned_unlimited_throwing (shmem_id_t id, size_t alignment, size_t size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  if (alignment <= MEMSEG_ALIGN)
    {
      return shmem_alloc_by_ptr_ex (&g_shared_heaps[id], size, NULL, SHMEM_LIMIT_THROWING);
    }
  return memseg_alloc_aligned_throwing (shmem_get_heap_id_unlimited (id), alignment, size);
}

#if !defined (NDEBUG)
static void
shmem_assert_zero_block (const void *ptr, size_t len)
{
  const unsigned char *p = (const unsigned char *) ptr;
  size_t i = 0;
  for (; i + sizeof (uint64_t) <= len; i += sizeof (uint64_t))
    {
      uint64_t v = 0;
      memcpy (&v, p + i, sizeof (v));
      assert (v == 0);
    }
  for (; i < len; i++)
    {
      assert (p[i] == 0);
    }
}
#endif

void *
shmem_heap_calloc_unlimited (shmem_id_t id, size_t num, size_t size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  if (size != 0 && num > SIZE_MAX / size)
    {
      return NULL;
    }
  size_t total = num * size;
  bool already_zero = false;
  void *p = shmem_alloc_by_ptr_ex (&g_shared_heaps[id], total, &already_zero, SHMEM_LIMIT_UNLIMITED);
  if (p != NULL)
    {
      size_t zlen = total > 0 ? total : 1;
      if (!already_zero)
	{
	  memset (p, 0, zlen);
	}
#if !defined (NDEBUG)
      else
	{
	  shmem_assert_zero_block (p, zlen);
	}
#endif
    }
  return p;
}

char *
shmem_heap_strdup_unlimited (shmem_id_t id, const char *str)
{
  if (str == NULL)
    {
      return NULL;
    }
  size_t len = strlen (str) + 1U;
  char *p = (char *) shmem_heap_alloc_unlimited (id, len);
  if (p != NULL)
    {
      memcpy (p, str, len);
    }
  return p;
}

#if defined (SERVER_MODE) && !defined (WINDOWS)
static inline size_t
shmem_usable_size (const memseg_extent_meta_t * meta, void *ptr)
{
  if (meta->heap_kind == MEMSEG_KIND_SHARED_LARGE)
    {
      return meta->size;
    }
  memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
  if ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0)
    {
      size_t pad = (size_t) hdr->prev_size;
      memseg_chunk_hdr_t *base_hdr = ((memseg_chunk_hdr_t *) ((char *) ptr - pad)) - 1;
      return (size_t) (base_hdr->size_and_flags & MEMSEG_SIZE_MASK) - sizeof (memseg_chunk_hdr_t) - pad;
    }
  return (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK) - sizeof (memseg_chunk_hdr_t);
}

static inline void
shmem_mmon_untrack (const memseg_extent_meta_t * meta, void *ptr)
{
  mmon_memseg_sub_stat ((char *) ptr, shmem_usable_size (meta, ptr));
}
#endif /* SERVER_MODE && !WINDOWS */

static void *
shmem_realloc_by_ptr_ex (shmem_heap_t * heap, void *ptr, size_t new_size, int limit_mode)
{
  if (ptr == NULL)
    {
      return shmem_alloc_by_ptr_ex (heap, new_size, NULL, limit_mode);
    }
  if (new_size == 0)
    {
      new_size = 1;
    }
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  if (meta == NULL)
    {
#if !defined (NDEBUG)
      if (__atomic_load_n (&g_memseg_use_sys_malloc, __ATOMIC_RELAXED))
	{
	  return cub_sys_realloc (ptr, new_size, "memseg sys passthrough");
	}
#endif
      return NULL;
    }
  size_t old_payload = 0;
  if (meta->heap_kind == MEMSEG_KIND_SHARED_LARGE)
    {
      old_payload = meta->size;
      if (new_size <= meta->size && new_size > MEMSEG_LARGE_THRESHOLD / 2U)
	{
	  return ptr;
	}
      heap = (shmem_heap_t *) meta->ext_owner;
    }
  else
    {
      memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
      assert ((__atomic_load_n (&hdr->size_and_flags, __ATOMIC_RELAXED) & MEMSEG_FLAG_CACHED) == 0);
      if ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0)
	{
	  size_t pad = (size_t) hdr->prev_size;
	  memseg_chunk_hdr_t *base_hdr = ((memseg_chunk_hdr_t *) ((char *) ptr - pad)) - 1;
	  old_payload = (size_t) (base_hdr->size_and_flags & MEMSEG_SIZE_MASK) - sizeof (memseg_chunk_hdr_t) - pad;
	}
      else
	{
	  old_payload = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK) - sizeof (memseg_chunk_hdr_t);
	}
      if (new_size <= old_payload && (new_size >= old_payload / 2U || old_payload - new_size < SHMEM_SHRINK_MIN_BYTES))
	{
	  return ptr;
	}
      heap = ((shmem_shard_t *) meta->ext_owner)->heap;
    }
  void *np = shmem_alloc_by_ptr_ex (heap, new_size, NULL, limit_mode);
  if (np == NULL)
    {
      /* a block that gets smaller can stay where it is */
      return (new_size <= old_payload) ? ptr : NULL;
    }
  memcpy (np, ptr, (old_payload < new_size) ? old_payload : new_size);
#if defined (SERVER_MODE) && !defined (WINDOWS)
  if (__builtin_expect (!mmon_disabled, 0))
    {
      shmem_mmon_untrack (meta, ptr);
    }
#endif
  shmem_free_meta (meta, ptr);
  return np;
}

static void *
shmem_realloc_by_ptr (shmem_heap_t * heap, void *ptr, size_t new_size)
{
  return shmem_realloc_by_ptr_ex (heap, ptr, new_size, SHMEM_LIMIT_UNLIMITED);
}

void *
shmem_heap_realloc_unlimited (shmem_id_t id, void *ptr, size_t new_size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_realloc_by_ptr (&g_shared_heaps[id], ptr, new_size);
}

void *
shmem_heap_alloc_limited (shmem_id_t id, size_t size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_alloc_by_ptr_ex (&g_shared_heaps[id], size, NULL, SHMEM_LIMIT_LIMITED);
}

/* What DBAs took for row locks while others had used half of the room, since it was free the last time. Of all DBA
 * sessions together: their entries stay with the lock table, and others take them up when a DBA has ended. */
static size_t g_shmem_dba_past_half_bytes = 0U;
#define SHMEM_DBA_PAST_HALF_MAX_BYTES ((size_t) (256U * 1024U))

void *
shmem_heap_alloc_limited_keep_room (shmem_id_t id, size_t size, bool dba_may_take)
{
  size_t room = shmem_get_new_work_room ();
  int limit_mode = SHMEM_LIMIT_KEEP_ROOM;
  /* the locks of others stop where no extent fits any more, and a DBA has to take the way below there */
  const size_t need = dba_may_take ? MEMSEG_MIN_EXTENT_BYTES : size;

  /* Asked for each block, and for its extent in shmem_alloc_slow (): the lock resources, which are not refused, bring
   * extents too, and entries that live off these would fill the room. */
  if (room > 0U && !shmem_has_room_for (need + room) && !shmem_caller_is_never_refused ()
      && !memseg_in_rv_critical_path ())
    {
      /* Half of the room at most: what the DBA brings stays with the owner, and others take it up when the DBA has ended.
       * After many times the room would be gone, and with it all new work until a restart. */
      if (dba_may_take && !shmem_has_room_for (need + room / 2U))
	{
	  /* the plans of others can fill the room too, but they give it back */
	  dba_may_take = shmem_reclaim_and_charge (need, room / 2U);
	  if (dba_may_take)
	    {
	      shmem_uncharge (need);
	    }
	  else if (__atomic_load_n (&g_shmem_dba_past_half_bytes, __ATOMIC_RELAXED) < SHMEM_DBA_PAST_HALF_MAX_BYTES
		   && shmem_dba_may_take (size))
	    {
	      /* the DBA in the emergency slot: what does not fit comes out of the DBA reserve */
	      __atomic_add_fetch (&g_shmem_dba_past_half_bytes, size, __ATOMIC_RELAXED);
	      return shmem_heap_alloc_limited (id, size);
	    }
	}
      if (dba_may_take && __atomic_load_n (&g_shmem_dba_past_half_bytes, __ATOMIC_RELAXED) != 0U)
	{
	  __atomic_store_n (&g_shmem_dba_past_half_bytes, 0U, __ATOMIC_RELAXED);
	}
      /* the DBA in the slot does not wait for an eviction at each lock */
      bool taken = dba_may_take && shmem_caller_is_dba_emergency () && shmem_dba_may_take (size);
      if (!taken && shmem_reclaim_and_charge (need, room))
	{
	  shmem_uncharge (need);
	}
      else if (!taken && !(dba_may_take && shmem_dba_may_take (size)))
	{
	  shmem_set_limit_error (ARG_FILE_LINE, size);
	  return NULL;
	}
      else
	{
	  limit_mode = SHMEM_LIMIT_LIMITED;	/* the DBA takes of the room */
	}
    }
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_alloc_by_ptr_ex (&g_shared_heaps[id], size, NULL, limit_mode);
}

void *
shmem_heap_calloc_limited (shmem_id_t id, size_t num, size_t size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  if (size != 0 && num > SIZE_MAX / size)
    {
      return NULL;
    }
  size_t total = num * size;
  bool already_zero = false;
  void *p = shmem_alloc_by_ptr_ex (&g_shared_heaps[id], total, &already_zero, SHMEM_LIMIT_LIMITED);
  if (p != NULL)
    {
      size_t zlen = total > 0 ? total : 1;
      if (!already_zero)
	{
	  memset (p, 0, zlen);
	}
#if !defined (NDEBUG)
      else
	{
	  shmem_assert_zero_block (p, zlen);
	}
#endif
    }
  return p;
}

void *
shmem_heap_realloc_limited (shmem_id_t id, void *ptr, size_t new_size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_realloc_by_ptr_ex (&g_shared_heaps[id], ptr, new_size, SHMEM_LIMIT_LIMITED);
}

void *
shmem_heap_realloc_never_refused (shmem_id_t id, void *ptr, size_t new_size)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_realloc_by_ptr_ex (&g_shared_heaps[id], ptr, new_size, SHMEM_LIMIT_NEVER_REFUSED);
}

char *
shmem_heap_strdup_limited (shmem_id_t id, const char *str)
{
  if (str == NULL)
    {
      return NULL;
    }
  size_t len = strlen (str) + 1U;
  char *p = (char *) shmem_heap_alloc_limited (id, len);
  if (p != NULL)
    {
      memcpy (p, str, len);
    }
  return p;
}

#if defined (SERVER_MODE) && !defined (WINDOWS)
static void *
shmem_alloc_by_ptr_mmon_ex (shmem_heap_t * heap, size_t size, const char *file, int line, bool * already_zero_out)
{
  static const size_t mmon_meta = 16U;
  if (already_zero_out != NULL)
    {
      *already_zero_out = false;
    }
  if (size > SIZE_MAX - mmon_meta)
    {
      return NULL;
    }
  void *p = shmem_alloc_by_ptr_ex (heap, size + mmon_meta, already_zero_out, SHMEM_LIMIT_UNLIMITED);
  if (p != NULL)
    {
      memseg_extent_meta_t *meta = memseg_side_table_lookup (p);
      if (meta != NULL && (meta->heap_kind == MEMSEG_KIND_SHARED || meta->heap_kind == MEMSEG_KIND_SHARED_LARGE))
	{
	  /* mmon trailer lives at usable_size - 16 (>= size), so [p, p + size) stays untouched zero. */
	  mmon_memseg_add_stat ((char *) p, shmem_usable_size (meta, p), file, line);
	}
    }
  return p;
}

static inline void *
shmem_alloc_by_ptr_mmon (shmem_heap_t * heap, size_t size, const char *file, int line)
{
  return shmem_alloc_by_ptr_mmon_ex (heap, size, file, line, NULL);
}

void *
shmem_heap_alloc_unlimited_mmon (shmem_id_t id, size_t size, const char *file, int line)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  return shmem_alloc_by_ptr_mmon (&g_shared_heaps[id], size, file, line);
}

void *
shmem_heap_calloc_unlimited_mmon (shmem_id_t id, size_t num, size_t size, const char *file, int line)
{
  assert ((unsigned) id < (unsigned) SHMEM_ID_COUNT);
  if (size != 0 && num > SIZE_MAX / size)
    {
      return NULL;
    }
  size_t total = num * size;
  bool already_zero = false;
  void *p = shmem_alloc_by_ptr_mmon_ex (&g_shared_heaps[id], total, file, line, &already_zero);
  if (p != NULL)
    {
      size_t zlen = total > 0 ? total : 1;
      if (!already_zero)
	{
	  memset (p, 0, zlen);
	}
#if !defined (NDEBUG)
      else
	{
	  shmem_assert_zero_block (p, zlen);
	}
#endif
    }
  return p;
}

char *
shmem_heap_strdup_unlimited_mmon (shmem_id_t id, const char *str, const char *file, int line)
{
  if (str == NULL)
    {
      return NULL;
    }
  size_t len = strlen (str) + 1U;
  char *p = (char *) shmem_heap_alloc_unlimited_mmon (id, len, file, line);
  if (p != NULL)
    {
      memcpy (p, str, len);
    }
  return p;
}

void *
shmem_heap_realloc_unlimited_mmon (shmem_id_t id, void *ptr, size_t new_size, const char *file, int line)
{
  if (ptr == NULL)
    {
      return shmem_heap_alloc_unlimited_mmon (id, new_size, file, line);
    }
  if (new_size == 0)
    {
      new_size = 1;
    }
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  size_t old_user = 0;
  if (meta != NULL && (meta->heap_kind == MEMSEG_KIND_SHARED || meta->heap_kind == MEMSEG_KIND_SHARED_LARGE))
    {
      size_t usable = shmem_usable_size (meta, ptr);
      old_user = mmon_memseg_get_user_size ((char *) ptr, usable);
    }
#if !defined (NDEBUG)
  else if (__atomic_load_n (&g_memseg_use_sys_malloc, __ATOMIC_RELAXED))
    {
      return cub_sys_realloc (ptr, new_size, "memseg sys passthrough");
    }
#endif
  else
    {
      return NULL;
    }
  void *np = shmem_heap_alloc_unlimited_mmon (id, new_size, file, line);
  if (np == NULL)
    {
      return NULL;
    }
  memcpy (np, ptr, (old_user < new_size) ? old_user : new_size);
  shmem_heap_free (ptr);
  return np;
}

void *
memseg_alloc_mmon (UINTPTR heap_id, size_t size, const char *file, int line)
{
  if (shmem_is_heap_id (heap_id))
    {
      return shmem_alloc_by_ptr_mmon (shmem_heap_id_to_heap (heap_id), size, file, line);
    }
  return (memseg_alloc) (heap_id, size);
}
#endif /* SERVER_MODE && !WINDOWS */

static inline void
shmem_free_fast (memseg_extent_meta_t * meta, void *ptr)
{
#if defined (SERVER_MODE) && !defined (WINDOWS)
  if (__builtin_expect (!mmon_disabled, 0))
    {
      shmem_mmon_untrack (meta, ptr);
    }
#endif
  if (__builtin_expect (meta->heap_kind == MEMSEG_KIND_SHARED, 1))
    {
      int8_t slot = meta->sh_tcache_slot;
      if (__builtin_expect (slot >= 0, 1))
	{
	  memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
	  if (__builtin_expect ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) == 0, 1))
	    {
	      size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
	      int bin = shmem_tcache_bin_idx (csz);
	      if (__builtin_expect (bin >= 0, 1))
		{
		  shmem_tcache_t *tc = shmem_tcache_get ();
		  if (__builtin_expect (tc != NULL, 1))
		    {
		      uint64_t epoch = shmem_get_reclaim_epoch ();
		      if (__builtin_expect (workmem_under_pressure_fast () || tc->seen_reclaim_epoch != epoch, 0))
			{
			  shmem_tcache_flush_all (tc);
			  tc->seen_reclaim_epoch = epoch;
			  goto slow_free;
			}
		      shmem_tcache_bin_t *tb = &tc->bins[slot][bin];
#if !defined (NDEBUG)
		      shmem_tcache_poison (hdr, ptr, csz);
#endif
		      *(void **) ptr = tb->head;
		      tb->head = ptr;
		      tb->count++;
		      __atomic_store_n (&tc->cached_bytes[slot], tc->cached_bytes[slot] + csz, __ATOMIC_RELAXED);
		      if (__builtin_expect (tb->count >= SHMEM_TCACHE_SMALL_MAX, 0))
			{
			  shmem_tcache_flush_bin (tc, slot, bin, SHMEM_TCACHE_SMALL_FLUSH);
			}
		      return;
		    }
		}
	    }
	}
    }
slow_free:
  shmem_free_meta (meta, ptr);
}

void
shmem_heap_free (void *ptr)
{
  if (ptr == NULL)
    {
      return;
    }
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  if (meta != NULL && (meta->heap_kind == MEMSEG_KIND_SHARED || meta->heap_kind == MEMSEG_KIND_SHARED_LARGE))
    {
      shmem_free_fast (meta, ptr);
      return;
    }
#if !defined (NDEBUG)
  if (__atomic_load_n (&g_memseg_use_sys_malloc, __ATOMIC_RELAXED))
    {
      cub_sys_free (ptr, "memseg sys passthrough");
      return;
    }
#endif
  assert (meta != NULL && (meta->heap_kind == MEMSEG_KIND_SHARED || meta->heap_kind == MEMSEG_KIND_SHARED_LARGE));
}

bool
memseg_try_free (void *ptr)
{
  if (ptr == NULL)
    {
      return true;
    }
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  if (meta == NULL)
    {
      return false;
    }
  if (meta->heap_kind == MEMSEG_KIND_SHARED || meta->heap_kind == MEMSEG_KIND_SHARED_LARGE)
    {
      shmem_free_fast (meta, ptr);
      return true;
    }
  if (meta->heap_kind == MEMSEG_KIND_SESSION_SMALL || meta->heap_kind == MEMSEG_KIND_SESSION)
    {
      workmem_session_free (NULL, ptr);
      return true;
    }
  return false;
}

/* ==========================================================================
 * Segment-Backed Tunable Work Buffers (not counted into untunable)
 * ========================================================================== */

void *
workmem_workbuf_alloc (size_t size, size_t gap_from, size_t gap_to)
{
  if (size == 0)
    {
      return NULL;
    }
  if (__builtin_expect (size > MEMSEG_MAX_ALLOC_SIZE, 0))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  size_t map_sz = memseg_align_up (size, MEMSEG_GRANULE_SIZE);
  size_t gap_bytes = gap_to - gap_from;
  assert (gap_from <= gap_to && gap_to <= map_sz && ((gap_from | gap_to) & MEMSEG_GRANULE_MASK) == 0);
  workmem_heap_t *heap = workmem_current_thread_heap ();
  workmem_give_back_before_growth (heap, NULL, map_sz - gap_bytes);
  if (heap != NULL && map_sz <= MEMSEG_MAX_SEG_BYTES)
    {
      memseg_extent_meta_t *meta =
	memseg_carve_extent (map_sz, &heap->segments_head, &heap->next_seg_bytes, &heap->freeable_bytes,
			     NULL, NULL, heap, MEMSEG_KIND_WORKBUF, (uint32_t) (gap_from >> MEMSEG_GRANULE_SHIFT),
			     (uint32_t) (gap_bytes >> MEMSEG_GRANULE_SHIFT));
      if (meta == NULL)
	{
	  return NULL;
	}
      meta->owner_heap = heap;
#if !defined (NDEBUG)
      meta->owner_tid = (heap->owner_tid != 0) ? heap->owner_tid : memseg_self_tid ();
#endif
      meta->prev = NULL;
      meta->next = heap->workbufs_head;
      if (heap->workbufs_head != NULL)
	{
	  heap->workbufs_head->prev = meta;
	}
      heap->workbufs_head = meta;
      return meta->base;
    }

#if !defined (WINDOWS)
  void *p = mmap (NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED)
    {
      return NULL;
    }
  workmem_add_workbuf ((int64_t) (map_sz - gap_bytes), workmem_heap_stripe (heap));
  if (heap != NULL)
    {
      workmem_check_growth_fast (heap->account, map_sz - gap_bytes);
    }
  return p;
#else
  return cub_sys_malloc (size, "memseg windows workbuf");
#endif
}

/*
 * workmem_workbuf_shrink_gap () - the owner of a work buffer is about to write taken_bytes more of it
 *
 * Note: A worker of a parallel sort does this for a buffer that the leader took. It is the only one that uses the buffer
 *       then, and the leader gives the buffer back after the worker has ended.
 */
void
workmem_workbuf_shrink_gap (void *ptr, size_t gap_from, size_t gap_to, size_t taken_bytes)
{
  workmem_heap_t *heap = workmem_current_thread_heap ();
  workmem_give_back_before_growth (heap, NULL, taken_bytes);
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  if (meta != NULL && meta->heap_kind == MEMSEG_KIND_WORKBUF)
    {
      assert (meta->base == ptr);
      meta->gap_granule_offset = (uint32_t) (gap_from >> MEMSEG_GRANULE_SHIFT);
      meta->gap_granules = (uint32_t) ((gap_to - gap_from) >> MEMSEG_GRANULE_SHIFT);
    }
  workmem_add_workbuf ((int64_t) taken_bytes, workmem_heap_stripe (heap));
  if (heap != NULL)
    {
      workmem_check_growth_fast (heap->account, taken_bytes);
    }
}

void
workmem_workbuf_free (void *ptr, size_t size, size_t gap_bytes)
{
  if (ptr == NULL)
    {
      return;
    }
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  if (meta != NULL && meta->heap_kind == MEMSEG_KIND_WORKBUF)
    {
      workmem_heap_t *heap = meta->owner_heap;
      assert (heap != NULL && meta->owner_tid == memseg_self_tid ());
      bool pressure = workmem_under_pressure_fast () || (heap->seen_reclaim_epoch != memseg_get_reclaim_epoch ());
      memseg_return_extent (meta, &heap->workbufs_head, &heap->segments_head, &heap->freeable_bytes,
			    NULL, NULL, SIZE_MAX, pressure, heap, false);
      return;
    }

#if !defined (WINDOWS)
  if (size == 0 || size > MEMSEG_MAX_ALLOC_SIZE)
    {
      assert (size <= MEMSEG_MAX_ALLOC_SIZE);
      return;
    }
  size_t map_sz = memseg_align_up (size, MEMSEG_GRANULE_SIZE);
  (void) munmap (ptr, map_sz);
  workmem_add_workbuf (-((int64_t) (map_sz - gap_bytes)), workmem_heap_stripe (NULL));
#else
  (void) size;
  cub_sys_free (ptr, "memseg windows workbuf");
#endif
}

#else /* CS_MODE */
static inline void *
workmem_qctx_alloc (workmem_query_ctx_t *, size_t)
{
  assert (false);
  return NULL;
}

static inline void *
shmem_arena_alloc (shmem_arena_t *, size_t, size_t)
{
  assert (false);
  return NULL;
}
#endif /* CS_MODE */

/* ==========================================================================
 * Unified Entry Points: memseg_alloc / memseg_realloc / memseg_free
 * ========================================================================== */

static MEMSEG_NOINLINE_COLD void *
memseg_alloc_slow (UINTPTR heap_id, size_t size)
{
  if (size == 0)
    {
      size = 1;
    }
  if (__builtin_expect (size > MEMSEG_MAX_ALLOC_SIZE, 0))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  if (heap_id == MEMSEG_EMERGENCY_SYS_HEAP_ID)
    {
      void *p = cub_sys_malloc (size, "emergency sys heap");
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return p;
    }
  if (heap_id == 0)
    {
#if defined (SERVER_MODE)
#if !defined (NDEBUG)
      cub_forbidden_alloc_abort ("heap_id == 0 in memseg_alloc", __FILE__, __LINE__, size);
#else
      shmem_no_owner_warn_once ("memseg_alloc(heap_id=0)", size);
      void *p = shmem_heap_alloc_unlimited (SHMEM_ID_NO_OWNER, size);
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return p;
#endif
#else
      void *p = cub_sys_malloc (size, "memseg heap_id 0");
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return p;
#endif
    }
#if !defined (NDEBUG)
  if (heap_id == MEMSEG_SYS_MALLOC_ID)
    {
      void *p = cub_sys_malloc (size, "memseg sys passthrough");
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return p;
    }
#endif
  if ((heap_id & MEMSEG_TAG_MASK) == 0)
    {
      return workmem_heap_alloc_internal ((workmem_heap_t *) heap_id, size);
    }
  if (shmem_is_arena_heap_id (heap_id))
    {
      return shmem_arena_alloc (shmem_heap_id_to_arena (heap_id), size, MEMSEG_ALIGN);
    }
#if !defined (CS_MODE)
  if (workmem_is_session_heap_id (heap_id))
    {
      return workmem_session_alloc (workmem_heap_id_to_session (heap_id), size);
    }
  if (shmem_is_heap_id (heap_id))
    {
      return shmem_alloc_by_ptr (shmem_heap_id_to_heap (heap_id), size);
    }
#endif
  return workmem_qctx_alloc (workmem_heap_id_to_qctx (heap_id), size);
}

static MEMSEG_NOINLINE void *
memseg_alloc_tagged (UINTPTR heap_id, size_t size)
{
  if (__builtin_expect (size > MEMSEG_MAX_ALLOC_SIZE, 0))
    {
      return memseg_alloc_slow (heap_id, size);
    }
  if (__builtin_expect (heap_id == MEMSEG_EMERGENCY_SYS_HEAP_ID, 0))
    {
      return memseg_alloc_slow (heap_id, size);
    }
#if !defined (NDEBUG)
  if (__builtin_expect (heap_id == MEMSEG_SYS_MALLOC_ID, 0))
    {
      return memseg_alloc_slow (heap_id, size);
    }
#endif
#if !defined (CS_MODE)
  if (__builtin_expect (shmem_is_heap_id (heap_id), 1))
    {
      return shmem_alloc_by_ptr (shmem_heap_id_to_heap (heap_id), size);
    }
  if (workmem_is_session_heap_id (heap_id))
    {
      return workmem_session_alloc (workmem_heap_id_to_session (heap_id), size);
    }
#endif
  if (shmem_is_arena_heap_id (heap_id))
    {
      return shmem_arena_alloc (shmem_heap_id_to_arena (heap_id), size, MEMSEG_ALIGN);
    }
  return workmem_qctx_alloc (workmem_heap_id_to_qctx (heap_id), size);
}

void *
memseg_alloc (UINTPTR heap_id, size_t size)
{
  if (__builtin_expect (size == 0 || heap_id == 0, 0))
    {
      return memseg_alloc_slow (heap_id, size);
    }
  if (__builtin_expect ((heap_id & MEMSEG_TAG_MASK) != 0, 0))
    {
      return memseg_alloc_tagged (heap_id, size);
    }
  return workmem_heap_alloc_internal ((workmem_heap_t *) heap_id, size);
}

static inline void *
memseg_alloc_mode (UINTPTR heap_id, size_t size, int shmem_mode)
{
#if !defined (CS_MODE)
  if (shmem_mode != SHMEM_LIMIT_UNLIMITED && size > 0 && size <= MEMSEG_MAX_ALLOC_SIZE && shmem_is_heap_id (heap_id))
    {
      return shmem_alloc_by_ptr_ex (shmem_heap_id_to_heap (heap_id), size, NULL, shmem_mode);
    }
#else
  (void) shmem_mode;
#endif
  return (memseg_alloc) (heap_id, size);
}

void *
memseg_alloc_throwing (UINTPTR heap_id, size_t size)
{
  return memseg_alloc_mode (heap_id, size, SHMEM_LIMIT_THROWING);
}

static void *
memseg_alloc_aligned_ex (UINTPTR heap_id, size_t alignment, size_t size, int shmem_mode)
{
  if (alignment <= MEMSEG_ALIGN)
    {
      return memseg_alloc_mode (heap_id, size, shmem_mode);
    }
  if (size == 0)
    {
      size = 1;
    }
  assert ((alignment & (alignment - 1U)) == 0U);
  assert (alignment <= MEMSEG_GRANULE_SIZE);
#if !defined (CS_MODE)
  if (shmem_is_arena_heap_id (heap_id))
    {
      return shmem_arena_alloc (shmem_heap_id_to_arena (heap_id), size, alignment);
    }
#endif
  if (heap_id == 0)
    {
#if defined (SERVER_MODE)
#if !defined (NDEBUG)
      cub_forbidden_alloc_abort ("heap_id == 0 in memseg_alloc_aligned", __FILE__, __LINE__, size);
#else
      shmem_no_owner_warn_once ("memseg_alloc_aligned(heap_id=0)", size);
      return shmem_heap_alloc_aligned_unlimited (SHMEM_ID_NO_OWNER, alignment, size);
#endif
#else
      return cub_sys_aligned_alloc (MAX (alignment, sizeof (void *)), size, "memseg heap_id 0");
#endif
    }
  if (heap_id == MEMSEG_SYS_MALLOC_ID || heap_id == MEMSEG_EMERGENCY_SYS_HEAP_ID)
    {
      return cub_sys_aligned_alloc (MAX (alignment, sizeof (void *)), size,
				    (heap_id == MEMSEG_EMERGENCY_SYS_HEAP_ID) ? "emergency sys heap"
				    : "memseg sys passthrough");
    }
#if !defined (NDEBUG) && !defined (CS_MODE)
  if (shmem_is_heap_id (heap_id) && __atomic_load_n (&g_memseg_use_sys_malloc, __ATOMIC_RELAXED))
    {
      return cub_sys_aligned_alloc (MAX (alignment, sizeof (void *)), size, "memseg sys passthrough");
    }
  if (workmem_is_session_heap_id (heap_id) && workmem_heap_id_to_session (heap_id)->use_sys_malloc)
    {
      return workmem_session_alloc_sys (workmem_heap_id_to_session (heap_id), MAX (alignment, sizeof (void *)), size);
    }
  if (workmem_is_qctx_heap_id (heap_id) && workmem_heap_id_to_qctx (heap_id)->use_sys_malloc)
    {
      workmem_query_ctx_t *qctx = workmem_heap_id_to_qctx (heap_id);
      void *p = workmem_qctx_alloc_sys (qctx, MAX (alignment, sizeof (void *)), size);
#if defined (WORKMEM_TRACK_QCTX)
      if (p != NULL)
	{
	  workmem_qctx_track (qctx, p, size);
	}
#endif
      return p;
    }
#endif
  if (size > MEMSEG_LARGE_THRESHOLD && alignment <= MEMSEG_GRANULE_SIZE)
    {
      return memseg_alloc_mode (heap_id, size, shmem_mode);
    }
  if (size > MEMSEG_MAX_ALLOC_SIZE - alignment)
    {
      return NULL;
    }
  void *raw = memseg_alloc_mode (heap_id, size + alignment, shmem_mode);
  if (raw == NULL)
    {
      return NULL;
    }
  if (((uintptr_t) raw & (alignment - 1U)) == 0U)
    {
      return raw;
    }
  uintptr_t ap = memseg_align_up ((uintptr_t) raw + sizeof (memseg_chunk_hdr_t), alignment);
  memseg_chunk_hdr_t *pad_hdr = ((memseg_chunk_hdr_t *) ap) - 1;
  pad_hdr->prev_size = (uint64_t) (ap - (uintptr_t) raw);
  pad_hdr->size_and_flags = MEMSEG_FLAG_ALIGNED;
  return (void *) ap;
}

void *
memseg_alloc_aligned (UINTPTR heap_id, size_t alignment, size_t size)
{
  return memseg_alloc_aligned_ex (heap_id, alignment, size, SHMEM_LIMIT_UNLIMITED);
}

void *
memseg_alloc_aligned_throwing (UINTPTR heap_id, size_t alignment, size_t size)
{
  return memseg_alloc_aligned_ex (heap_id, alignment, size, SHMEM_LIMIT_THROWING);
}

static MEMSEG_NOINLINE_COLD void
workmem_free_tl_empty_pressure_slow (workmem_heap_t * heap, memseg_extent_meta_t * meta)
{
  memseg_return_extent (meta, &heap->extents_head, &heap->segments_head, &heap->freeable_bytes,
			&heap->untunable_bytes, heap->account, WORKMEM_RETAIN_CAP, true, heap, false);
  workmem_heap_sync_first_ext (heap);
  if (workmem_heap_is_long_lived (heap))
    {
      heap->empty_extent = NULL;
    }
}

/*
 * workmem_heap_free_chunk () - give a chunk back to the thread heap that owns it, on the thread of that heap
 *   return: true when its extent is empty now and in no free list: workmem_heap_empty_extent () must follow
 */
static inline bool
workmem_heap_free_chunk (workmem_heap_t * heap, void *ptr)
{
  memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
  size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
  bool ext_empty = memseg_chunk_release (&heap->fl, hdr);
  assert (heap->live_chunks > 0 && heap->live_bytes >= csz);
  heap->live_chunks--;
  heap->live_bytes -= csz;
  return ext_empty;
}

/*
 * workmem_heap_empty_extent () - keep an extent that just became empty for the next request, or return it under pressure
 *
 * Note: A long-lived heap keeps one, so that a buffer that comes and goes does not take its extent each time. A second one
 *       goes back to its segment, which stays resident until the end of the statement: a loader that frees the objects
 *       of each flush takes as much again for the next ones.
 */
static inline void
workmem_heap_empty_extent (workmem_heap_t * heap, memseg_extent_meta_t * meta)
{
  if (__builtin_expect (!workmem_under_pressure_fast () && heap->seen_reclaim_epoch == memseg_get_reclaim_epoch (), 1))
    {
      if (workmem_heap_is_long_lived (heap))
	{
	  memseg_extent_meta_t *kept = heap->empty_extent;
	  if (kept != NULL && kept != meta && memseg_extent_is_empty (kept))
	    {
	      memseg_return_extent (meta, &heap->extents_head, &heap->segments_head, &heap->freeable_bytes,
				    &heap->untunable_bytes, heap->account, SIZE_MAX, false, heap, false);
	      workmem_heap_sync_first_ext (heap);
	      return;
	    }
	  heap->empty_extent = meta;
	}
      memseg_fl_reinsert_extent (&heap->fl, meta->base);
    }
  else
    {
      workmem_free_tl_empty_pressure_slow (heap, meta);
    }
}

/*
 * workmem_free_thread_local () - free a chunk of a MEMSEG_KIND_THREAD_LOCAL extent
 */
static inline void
workmem_free_thread_local (memseg_extent_meta_t * meta, void *ptr)
{
  memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
  if (__builtin_expect ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0, 0))
    {
      ptr = (char *) ptr - hdr->prev_size;
    }
  workmem_heap_t *heap = meta->owner_heap;
  assert (heap != NULL && meta->owner_tid == memseg_self_tid () && heap->owner_tid == memseg_self_tid ());

  if (__builtin_expect (workmem_heap_free_chunk (heap, ptr), 0))
    {
      workmem_heap_empty_extent (heap, meta);
    }
}

#if !defined (CS_MODE)
/*
 * workmem_qctx_free_chunk () - free a chunk of a shard of a query context, on any thread
 *   meta(in): the extent of the chunk, or NULL when the query context holds it in itself (inline_mem)
 */
static void
workmem_qctx_free_chunk (UINTPTR heap_id, workmem_qctx_shard_t * shard, memseg_extent_meta_t * meta, void *ptr)
{
  assert (shard != NULL);
  workmem_query_ctx_t *qctx = shard->qctx;
  assert (__atomic_load_n (&qctx->destroyed, __ATOMIC_ACQUIRE) == 0);

  memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
  if (__builtin_expect ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0, 0))
    {
      ptr = (char *) ptr - hdr->prev_size;
      hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
    }
#if defined (WORKMEM_TRACK_QCTX)
  workmem_qctx_untrack (qctx, ptr);
#endif
  assert ((hdr->size_and_flags & MEMSEG_FLAG_IN_USE) != 0);

  workmem_heap_t *cur_heap =
    (heap_id > MEMSEG_SYS_MALLOC_ID && (heap_id & MEMSEG_TAG_MASK) == 0) ? (workmem_heap_t *) heap_id
    : workmem_current_thread_heap ();
  uint64_t self = workmem_tid_from_heap (cur_heap);
  if (__builtin_expect (__atomic_load_n (&shard->owner_tid, __ATOMIC_ACQUIRE) == self, 1))
    {
      size_t csz = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK);
      bool ext_empty = memseg_chunk_release (&shard->fl, hdr);
      assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= csz);
      shard->local_live_chunks--;
      shard->local_live_bytes -= csz;

      if (ext_empty && meta == NULL)
	{
	  memseg_fl_reinsert_extent (&shard->fl, qctx->inline_mem);
	}
      else if (__builtin_expect (ext_empty, 0))
	{
	  /* The thread allocates from its last shard only: an empty extent of one it adopted would wait for the end. */
	  if (shmem_shard_gives_empty_extent (shard, meta)
	      || (cur_heap != NULL && cur_heap->last_qctx == qctx && cur_heap->last_shard != shard))
	    {
	      shmem_shard_return_empty_extent (shard, meta);
	    }
	  else
	    {
	      memseg_fl_reinsert_extent (&shard->fl, meta->base);
	    }
	}
    }
  else
    {
      assert ((hdr->size_and_flags & MEMSEG_FLAG_REMOTE) == 0);
      /* only this thread writes the word while the chunk is in use */
      __atomic_store_n (&hdr->size_and_flags, hdr->size_and_flags | MEMSEG_FLAG_REMOTE, __ATOMIC_RELAXED);
      memseg_remote_node_t *rn = memseg_chunk_rnode (hdr);
      memseg_chunk_hdr_t *old = __atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED);
      do
	{
	  rn->next = old;
	}
      while (!__atomic_compare_exchange_n (&shard->remote_free, &old, hdr, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    }
}
#endif /* !CS_MODE */

static MEMSEG_NOINLINE_COLD bool
memseg_free_slow (UINTPTR heap_id, void *ptr)
{
  if (heap_id == MEMSEG_EMERGENCY_SYS_HEAP_ID)
    {
      cub_sys_free (ptr, "emergency sys heap");
      return false;
    }
  if (heap_id == 0)
    {
#if defined (SERVER_MODE)
#if !defined (NDEBUG)
      cub_forbidden_alloc_abort ("heap_id == 0 in memseg_free", __FILE__, __LINE__, 0);
#else
      /* Fall through to side-table lookup so blocks from no_owner (or any memseg heap) are freed properly. */
      shmem_no_owner_warn_once ("memseg_free(heap_id=0)", 0);
#endif
#else
      cub_sys_free (ptr, "memseg heap_id 0");
      return false;
#endif
    }
#if !defined (NDEBUG)
  if (heap_id == MEMSEG_SYS_MALLOC_ID
      || (workmem_is_qctx_heap_id (heap_id) && workmem_heap_id_to_qctx (heap_id)->use_sys_malloc))
    {
      memseg_sys_node_t *n = workmem_sys_qctx_remove_ptr (ptr);
      if (n != NULL)
	{
#if defined (WORKMEM_TRACK_QCTX)
	  workmem_qctx_untrack (n->qctx, ptr);
#endif
	  __atomic_fetch_sub (&n->qctx->sys_live_chunks, 1, __ATOMIC_RELAXED);
	  __atomic_fetch_sub (&n->qctx->sys_live_bytes, (int64_t) n->size, __ATOMIC_RELAXED);
	  cub_sys_free (ptr, "memseg sys passthrough");
	  cub_sys_free (n, "memseg sys passthrough");
	  return false;
	}
      cub_sys_free (ptr, "memseg sys passthrough");
      return true;
    }
#if !defined (CS_MODE)
  if (workmem_is_session_heap_id (heap_id) && workmem_heap_id_to_session (heap_id)->use_sys_malloc)
    {
      workmem_session_free (workmem_heap_id_to_session (heap_id), ptr);
      return false;
    }
  if (shmem_is_heap_id (heap_id) && __atomic_load_n (&g_memseg_use_sys_malloc, __ATOMIC_RELAXED))
    {
      shmem_heap_free (ptr);
      return false;
    }
#endif
#endif

  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);

  if (shmem_is_arena_heap_id (heap_id))
    {
      /* the memory goes with the arena */
      assert (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC)
	      || (meta != NULL && meta->heap_kind != MEMSEG_KIND_THREAD_LOCAL));
      return false;
    }

  if (__builtin_expect (meta == NULL, 0))
    {
#if !defined (NDEBUG)
      if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
	{
	  cub_sys_free (ptr, "memseg sys passthrough");
	  return true;
	}
      assert (!"non-memseg (malloc) pointer passed to db_private_free with heap_id != 0");
#endif
      cub_sys_free (ptr, "memseg non-memseg free");
      return false;
    }

#if !defined (CS_MODE)
  if (meta->heap_kind == MEMSEG_KIND_SESSION_SMALL || meta->heap_kind == MEMSEG_KIND_SESSION)
    {
      workmem_session_free (workmem_is_session_heap_id (heap_id) ? workmem_heap_id_to_session (heap_id) : NULL, ptr);
      return false;
    }
  if (meta->heap_kind == MEMSEG_KIND_SHARED || meta->heap_kind == MEMSEG_KIND_SHARED_LARGE)
    {
      shmem_free_fast (meta, ptr);
      return false;
    }
#endif

  if (meta->heap_kind == MEMSEG_KIND_THREAD_LOCAL)
    {
      workmem_free_thread_local (meta, ptr);
      return true;
    }

#if !defined (CS_MODE)
  if (meta->heap_kind == MEMSEG_KIND_QUERY_CTX)
    {
      workmem_qctx_free_chunk (heap_id, meta->qctx_shard, meta, ptr);
      return false;
    }
  if (meta->heap_kind == MEMSEG_KIND_QCTX_PAGE)
    {
      workmem_qctx_free_chunk (heap_id, &workmem_qctx_of_page (ptr)->inline_shard, NULL, ptr);
      return false;
    }

  if (meta->heap_kind == MEMSEG_KIND_ARENA)
    {
      return false;
    }

  assert (meta->heap_kind == MEMSEG_KIND_LARGE);
  if (meta->qctx_shard != NULL)
    {
      workmem_qctx_shard_t *shard = meta->qctx_shard;
#if defined (WORKMEM_TRACK_QCTX)
      workmem_qctx_untrack (shard->qctx, ptr);
#endif
      workmem_heap_t *cur_heap =
	(heap_id > MEMSEG_SYS_MALLOC_ID && (heap_id & MEMSEG_TAG_MASK) == 0) ? (workmem_heap_t *) heap_id
	: workmem_current_thread_heap ();
      uint64_t self = workmem_tid_from_heap (cur_heap);
      if (__builtin_expect (__atomic_load_n (&shard->owner_tid, __ATOMIC_ACQUIRE) == self, 1))
	{
	  /* the thread allocates from its last shard only */
	  memseg_free_large (meta, cur_heap, cur_heap != NULL && cur_heap->last_qctx == shard->qctx
			     && cur_heap->last_shard != shard);
	}
      else
	{
	  memseg_extent_meta_t *old = __atomic_load_n (&shard->remote_large_free, __ATOMIC_RELAXED);
	  do
	    {
	      meta->owner_heap = (workmem_heap_t *) old;
	    }
	  while (!__atomic_compare_exchange_n (&shard->remote_large_free, &old, meta, 1,
					       __ATOMIC_RELEASE, __ATOMIC_RELAXED));
	}
      return false;
    }
#endif /* !CS_MODE */

  assert (meta->heap_kind == MEMSEG_KIND_LARGE && meta->owner_heap != NULL && meta->owner_tid == memseg_self_tid ());
  memseg_free_large (meta, meta->owner_heap, false);
  return true;
}

/*
 * memseg_free_older_extent () - free under a thread heap what is not in its newest extent
 *
 * Note: A heap that grew frees most of its chunks here, so it is not cold; it is not inlined either, for the registers
 *       it needs would be saved by every free.
 */
static MEMSEG_NOINLINE bool
memseg_free_older_extent (UINTPTR heap_id, void *ptr)
{
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  if (__builtin_expect (meta != NULL && meta->heap_kind == MEMSEG_KIND_THREAD_LOCAL, 1))
    {
      workmem_free_thread_local (meta, ptr);
      return true;
    }
  return memseg_free_slow (heap_id, ptr);
}

static MEMSEG_NOINLINE bool
memseg_free_tagged (UINTPTR heap_id, void *ptr)
{
#if !defined (CS_MODE)
  if (__builtin_expect (shmem_is_heap_id (heap_id), 1))
    {
#if defined (SERVER_MODE) && !defined (WINDOWS)
      if (__builtin_expect (!mmon_disabled, 0))
	{
	  return memseg_free_slow (heap_id, ptr);
	}
#endif
      shmem_heap_free (ptr);
      return false;
    }
#endif
  return memseg_free_slow (heap_id, ptr);
}

bool
memseg_free (UINTPTR heap_id, void *ptr)
{
  if (__builtin_expect (ptr == NULL, 0))
    {
      return false;
    }
  if (__builtin_expect (heap_id == 0, 0))
    {
      return memseg_free_slow (heap_id, ptr);
    }
  if (__builtin_expect ((heap_id & MEMSEG_TAG_MASK) != 0, 0))
    {
      return memseg_free_tagged (heap_id, ptr);
    }
  workmem_heap_t *heap = (workmem_heap_t *) heap_id;
  if (__builtin_expect ((uintptr_t) ((char *) ptr - (char *) heap->first_ext_lo) < heap->first_ext_span, 1))
    {
      memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
      if (__builtin_expect ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0, 0))
	{
	  ptr = (char *) ptr - hdr->prev_size;
	}
      assert (heap->extents_head != NULL && heap->extents_head->heap_kind == MEMSEG_KIND_THREAD_LOCAL
	      && heap->extents_head->owner_heap == heap
	      && (char *) heap->extents_head->base + sizeof (memseg_chunk_hdr_t) == (char *) heap->first_ext_lo
	      && heap->extents_head->owner_tid == memseg_self_tid () && heap->owner_tid == memseg_self_tid ());
      if (__builtin_expect (workmem_heap_free_chunk (heap, ptr), 0))
	{
	  workmem_heap_empty_extent (heap, heap->extents_head);
	}
      return true;
    }
  return memseg_free_older_extent (heap_id, ptr);
}

#if !defined (NDEBUG) && !defined (CS_MODE)
bool
workmem_ptr_is_thread_local (UINTPTR heap_id, const void *ptr)
{
  if (ptr == NULL || heap_id == 0 || heap_id == MEMSEG_EMERGENCY_SYS_HEAP_ID || workmem_is_session_heap_id (heap_id)
      || shmem_is_heap_id (heap_id) || shmem_is_arena_heap_id (heap_id))
    {
      return false;
    }
  if (heap_id == MEMSEG_SYS_MALLOC_ID
      || (workmem_is_qctx_heap_id (heap_id) && workmem_heap_id_to_qctx (heap_id)->use_sys_malloc))
    {
      return !workmem_sys_qctx_contains_ptr (ptr);
    }
  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  return (meta != NULL
	  && (meta->heap_kind == MEMSEG_KIND_THREAD_LOCAL
	      || (meta->heap_kind == MEMSEG_KIND_LARGE && meta->qctx_shard == NULL)));
}

bool
workmem_thread_heap_owned_by_self (UINTPTR heap_id)
{
  if (heap_id <= MEMSEG_EMERGENCY_SYS_HEAP_ID || heap_id == MEMSEG_SYS_MALLOC_ID || workmem_is_session_heap_id (heap_id)
      || shmem_is_heap_id (heap_id) || shmem_is_arena_heap_id (heap_id) || workmem_is_qctx_heap_id (heap_id))
    {
      return true;
    }
  const workmem_heap_t *heap = (const workmem_heap_t *) heap_id;
  return (heap->owner_tid == 0 || heap->owner_tid == memseg_self_tid ());
}
#endif /* !NDEBUG && !CS_MODE */

void *
memseg_realloc (UINTPTR heap_id, void *ptr, size_t new_size)
{
  if (ptr == NULL)
    {
      return memseg_alloc (heap_id, new_size);
    }
  if (new_size == 0)
    {
      new_size = 1;
    }
  if (__builtin_expect (new_size > MEMSEG_MAX_ALLOC_SIZE, 0))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
      return NULL;
    }
  if (heap_id == MEMSEG_EMERGENCY_SYS_HEAP_ID)
    {
      void *np = cub_sys_realloc (ptr, new_size, "emergency sys heap");
      if (np == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	}
      return np;
    }
  if (heap_id == 0)
    {
#if defined (SERVER_MODE)
#if !defined (NDEBUG)
      cub_forbidden_alloc_abort ("heap_id == 0 in memseg_realloc", __FILE__, __LINE__, new_size);
#else
      shmem_no_owner_warn_once ("memseg_realloc(heap_id=0)", new_size);
      memseg_extent_meta_t *zmeta = memseg_side_table_lookup (ptr);
      if (zmeta == NULL)
	{
	  void *np = cub_sys_realloc (ptr, new_size, "memseg non-memseg realloc");
	  if (np == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	    }
	  return np;
	}
      if (zmeta->heap_kind == MEMSEG_KIND_SHARED || zmeta->heap_kind == MEMSEG_KIND_SHARED_LARGE)
	{
	  return shmem_realloc_by_ptr (&g_shared_heaps[SHMEM_ID_NO_OWNER], ptr, new_size);
	}
#endif
#else
      void *np = cub_sys_realloc (ptr, new_size, "memseg heap_id 0");
      if (np == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	}
      return np;
#endif
    }
#if !defined (NDEBUG)
  if (heap_id == MEMSEG_SYS_MALLOC_ID
      || (workmem_is_qctx_heap_id (heap_id) && workmem_heap_id_to_qctx (heap_id)->use_sys_malloc))
    {
      memseg_sys_node_t *old_n = workmem_sys_qctx_remove_ptr (ptr);
#if defined (WORKMEM_TRACK_QCTX)
      /* locked over the realloc: another thread may get the old address at once, and would track it before the move */
      workmem_query_ctx_t *tracked_qctx = (old_n != NULL && old_n->qctx->tracker != NULL) ? old_n->qctx : NULL;
      if (tracked_qctx != NULL)
	{
	  pthread_mutex_lock (&tracked_qctx->track_lock);
	}
#endif
      void *np = cub_sys_realloc (ptr, new_size, "memseg sys passthrough");
#if defined (WORKMEM_TRACK_QCTX)
      if (tracked_qctx != NULL)
	{
	  if (np != NULL)
	    {
	      tracked_qctx->tracker->move (ptr, np, cubbase::restrack_caller::get (), new_size);
	    }
	  pthread_mutex_unlock (&tracked_qctx->track_lock);
	}
#endif
      if (np == NULL)
	{
	  if (old_n != NULL)
	    {
	      workmem_sys_qctx_insert (old_n);
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return NULL;
	}
      if (old_n != NULL)
	{
	  int64_t delta = (int64_t) new_size - (int64_t) old_n->size;
	  old_n->ptr = np;
	  old_n->size = new_size;
	  __atomic_fetch_add (&old_n->qctx->sys_live_bytes, delta, __ATOMIC_RELAXED);
	  workmem_sys_qctx_insert (old_n);
	}
      return np;
    }
#endif

#if !defined (CS_MODE)
  if (workmem_is_session_heap_id (heap_id))
    {
      return workmem_session_realloc (workmem_heap_id_to_session (heap_id), ptr, new_size);
    }
  if (shmem_is_heap_id (heap_id))
    {
      return shmem_realloc_by_ptr (shmem_heap_id_to_heap (heap_id), ptr, new_size);
    }
#endif

  memseg_extent_meta_t *meta = memseg_side_table_lookup (ptr);
  if (__builtin_expect (meta == NULL, 0))
    {
#if !defined (NDEBUG)
      assert (!"non-memseg pointer passed to memseg_realloc with heap_id != 0");
#endif
      void *np = cub_sys_realloc (ptr, new_size, "memseg non-memseg realloc");
      if (np == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	}
      return np;
    }

  assert (meta->heap_kind != MEMSEG_KIND_ARENA);	/* an arena does not know the size of a block */
#if !defined (CS_MODE)
  if (meta->heap_kind == MEMSEG_KIND_SESSION_SMALL || meta->heap_kind == MEMSEG_KIND_SESSION)
    {
      return workmem_session_realloc (workmem_is_session_heap_id (heap_id) ? workmem_heap_id_to_session (heap_id) :
				      NULL, ptr, new_size);
    }
  if (meta->heap_kind == MEMSEG_KIND_SHARED || meta->heap_kind == MEMSEG_KIND_SHARED_LARGE)
    {
      return shmem_realloc_by_ptr (shmem_is_heap_id (heap_id) ? shmem_heap_id_to_heap (heap_id)
				   : &g_shared_heaps[SHMEM_ID_NO_OWNER], ptr, new_size);
    }
#endif
  size_t old_payload = 0;
  if (meta->heap_kind == MEMSEG_KIND_LARGE)
    {
      old_payload = meta->size;
      if (new_size <= meta->size && new_size > MEMSEG_LARGE_THRESHOLD / 2U)
	{
	  return ptr;
	}
    }
  else
    {
      memseg_chunk_hdr_t *hdr = ((memseg_chunk_hdr_t *) ptr) - 1;
      if ((hdr->size_and_flags & MEMSEG_FLAG_ALIGNED) != 0)
	{
	  size_t pad = (size_t) hdr->prev_size;
	  memseg_chunk_hdr_t *base_hdr = ((memseg_chunk_hdr_t *) ((char *) ptr - pad)) - 1;
	  old_payload = (size_t) (base_hdr->size_and_flags & MEMSEG_SIZE_MASK) - sizeof (memseg_chunk_hdr_t) - pad;
	}
      else
	{
	  old_payload = (size_t) (hdr->size_and_flags & MEMSEG_SIZE_MASK) - sizeof (memseg_chunk_hdr_t);
	}
      if (new_size <= old_payload)
	{
	  return ptr;
	}
    }

  void *new_ptr;
#if !defined (CS_MODE)
  workmem_query_ctx_t *qctx = (meta->heap_kind == MEMSEG_KIND_QCTX_PAGE) ? workmem_qctx_of_page (ptr)
    : (meta->qctx_shard != NULL) ? meta->qctx_shard->qctx : NULL;
#else
  workmem_query_ctx_t *qctx = NULL;
#endif
  if (qctx != NULL)
    {
      new_ptr = workmem_qctx_alloc (qctx, new_size);
    }
  else
    {
#if defined (SERVER_MODE)
      UINTPTR origin_heap_id =
	(meta->owner_heap != NULL) ? (UINTPTR) meta->owner_heap
	: (heap_id != 0 ? heap_id : shmem_get_heap_id_unlimited (SHMEM_ID_NO_OWNER));
#else
      UINTPTR origin_heap_id = (meta->owner_heap != NULL) ? (UINTPTR) meta->owner_heap : heap_id;
#endif
      new_ptr = memseg_alloc (origin_heap_id, new_size);
    }
  if (new_ptr == NULL)
    {
      return NULL;
    }
  memcpy (new_ptr, ptr, (old_payload < new_size) ? old_payload : new_size);
#if defined (WORKMEM_TRACK_QCTX)
  if (qctx != NULL && qctx->tracker != NULL)
    {
      /* the new block keeps the origin of the old one */
      pthread_mutex_lock (&qctx->track_lock);
      qctx->tracker->inherit_origin (ptr, new_ptr);
      pthread_mutex_unlock (&qctx->track_lock);
    }
#endif
  (void) memseg_free (heap_id, ptr);
  return new_ptr;
}
