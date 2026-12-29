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
 * runtime_memory.c - Runtime memory allocator (extent/segment allocator,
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
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "runtime_memory.h"
#include "error_manager.h"
#include "system_parameter.h"
#if defined (SERVER_MODE)
#include "thread_entry.hpp"
#include "thread_manager.hpp"	/* for thread_get_thread_entry_info */
#include "log_impl.h"		/* for logtb_is_current_active */
#include "session.h"
#include "resource_tracker.hpp"
#elif defined (SA_MODE)
extern unsigned int db_on_server;
extern UINTPTR private_heap_id;
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined (SERVER_MODE) && !defined (NDEBUG)
#define RTMEM_TRACK_QCTX
/* the functions themselves; other files call them through the macros that name their caller */
#undef rtmem_alloc
#undef rtmem_realloc
#endif

/* ==========================================================================
 * Constants
 * ========================================================================== */

#if defined (__GNUC__) || defined (__clang__)
#define RTMEM_NOINLINE __attribute__ ((noinline))
#define RTMEM_NOINLINE_COLD __attribute__ ((noinline, cold))
#else
#define RTMEM_NOINLINE
#define RTMEM_NOINLINE_COLD
#endif

#define RTMEM_GRANULE_SHIFT       16U
#define RTMEM_GRANULE_SIZE        ((size_t) 1U << RTMEM_GRANULE_SHIFT)	/* 64 KiB */
#define RTMEM_GRANULE_MASK        (RTMEM_GRANULE_SIZE - 1U)

#define RTMEM_MIN_SEG_BYTES       ((size_t) 512U * 1024U)	/* 512 KiB */
#define RTMEM_MAX_SEG_BYTES       ((size_t) 256U * 1024U * 1024U)	/* 256 MiB */

#define RTMEM_MIN_EXTENT_BYTES    ((size_t) 64U * 1024U)	/* 64 KiB */
#define RTMEM_MAX_EXTENT_BYTES    ((size_t) 1024U * 1024U)	/* 1 MiB */
#define RTMEM_LARGE_THRESHOLD     ((size_t) 1024U * 1024U)	/* > 1 MiB -> an extent of its own */
#define RTMEM_MAX_ALLOC_SIZE      ((size_t) 1U << 47)	/* the address space; its granules fit in 32 bits */

#define RTMEM_DECOMMIT_MIN_GRAN   4U	/* 256 KiB minimum OS decommit batch */
#define RTMEM_RETAIN_CAP          ((size_t) 1U * 1024U * 1024U)	/* 1 MiB of free memory stays in a heap */
#define RTMEM_QCTX_FIRST_STEP     (RTMEM_MIN_SEG_BYTES / 2)	/* the second segment of a query context is as small as the first */
#define RTMEM_SPARE_SEGS          2U	/* and as much in empty segments for the next query context */
#define RTMEM_GIVE_BACK_BYTES     ((size_t) 1024U * 1024U)	/* near the limit; see RTMEM_GIVE_BACK_FROM () */
#define RTMEM_COLLECT_FROM_BYTES  ((size_t) 4U * 1024U * 1024U)	/* a heap over this gives its empty extents too */
#define RTMEM_IDLE_RETAIN_CAP     ((size_t) 64U * 1024U)	/* 64 KiB on worker-pool idle return */
#define RTMEM_LONG_RETAIN_MAX     ((size_t) 32U * 1024U * 1024U)	/* what a long-lived heap keeps free at most */
#define RTMEM_REQ_LEAK_WARN_BYTES ((size_t) 1U * 1024U * 1024U)	/* optdebug warn threshold */

#define RTMEM_ALIGN               16U
#define RTMEM_MIN_CHUNK_BYTES     32U	/* 16B header + 16B min payload */
#define RTMEM_NUM_BINS            28U	/* max chunk < 1 MiB fits in bins 0..27 */

#define RTMEM_FLAG_IN_USE         ((uint64_t) 1U)
#define RTMEM_FLAG_SENTINEL       ((uint64_t) 2U)
#define RTMEM_FLAG_REMOTE         ((uint64_t) 4U)
#define RTMEM_SIZE_MASK           (~((uint64_t) 15U))

#define RTMEM_GRAN_USED           0U
#define RTMEM_GRAN_FREE_RESIDENT  1U
#define RTMEM_GRAN_DECOMMITTED    2U

#define RTMEM_KIND_THREAD_LOCAL   1U
#define RTMEM_KIND_QUERY_CTX      2U
#define RTMEM_KIND_LARGE          3U	/* one block without a chunk header: the whole extent */
#define RTMEM_KIND_WORKBUF        4U
#define RTMEM_KIND_ARENA          5U

#define RTMEM_L1_SIZE             (1U << 16)
#define RTMEM_L2_SIZE             (1U << 16)
#define RTMEM_POISON_BYTE         0xA5

#if !defined (NDEBUG)
#define RTMEM_SYS_BUCKETS         64U
#endif

/* ==========================================================================
 * Internal Structures
 * ========================================================================== */

typedef struct rtmem_chunk_hdr
{
  uint64_t prev_size;		/* 0 for first chunk in extent */
  uint64_t size_and_flags;	/* 16B-aligned total chunk size | flags in low 4 bits */
} rtmem_chunk_hdr_t;

typedef struct rtmem_free_node
{
  struct rtmem_free_node *prev;
  struct rtmem_free_node *next;
} rtmem_free_node_t;

typedef struct rtmem_remote_node
{
  rtmem_chunk_hdr_t *next;
} rtmem_remote_node_t;

typedef struct rtmem_freelist
{
  uint32_t nonempty_mask;
  rtmem_chunk_hdr_t *dv;	/* last split remainder kept outside the bins */
  rtmem_free_node_t bins[RTMEM_NUM_BINS];	/* sentinel circular doubly-linked lists */
} rtmem_freelist_t;

typedef struct rtmem_segment rtmem_segment_t;
typedef struct rtmem_extent_meta rtmem_extent_meta_t;

struct rtmem_segment
{
  void *base;			/* 64 KiB-aligned usable base */
  void *raw_base;		/* original mmap base (avoids prefix/suffix munmap) */
  size_t size;
  size_t raw_size;
  uint32_t total_granules;
  uint32_t used_granules;
  uint32_t free_resident_granules;
  rtmem_segment_t *prev;
  rtmem_segment_t *next;
  uint8_t granule_state[1];	/* flexible array of size total_granules */
};

struct rtmem_extent_meta
{
  uint8_t heap_kind;
  uint32_t seg_granule_offset;
  uint32_t gap_granule_offset;	/* of a work buffer: its granules nobody wrote yet, which are not counted */
  uint32_t gap_granules;
  void *base;
  size_t size;			/* multiple of 64 KiB */
#if !defined (NDEBUG)
  uint64_t owner_tid;		/* thread-local owner assertion only */
#endif
  rtmem_heap_t *owner_heap;	/* also intrusive MPSC link for remote frees of large blocks */
  rtmem_qctx_shard_t *qctx_shard;	/* non-NULL iff owned by a query_ctx shard */
  rtmem_segment_t *segment;
  rtmem_extent_meta_t *prev;
  rtmem_extent_meta_t *next;
};

struct alignas (64) rtmem_heap
{
  /* Hot cache line (offsets 0..63): touched on every rtmem_alloc/rtmem_free fast path. */
  void *first_ext_lo;		/* extents_head->base + sizeof(rtmem_chunk_hdr_t), or NULL */
  size_t first_ext_span;	/* extents_head->size - 2 * sizeof(rtmem_chunk_hdr_t), or 0 */
  size_t live_chunks;
  size_t live_bytes;
  rtmem_query_account_t *account;
  uint64_t seen_reclaim_epoch;
  uint32_t stripe;		/* fixed counter stripe assigned at heap creation for this thread */
  uint8_t warm_extent;		/* 1 when the sole 64 KiB extent is kept idle and counted in freeable */
  uint8_t long_lived;		/* 1 for a heap of rtmem_heap_create_long_lived () */
  /* Segregated freelist immediately follows cache line 0 (dv is at offset 8 inside fl). */
  rtmem_freelist_t fl;
#if !defined (NDEBUG)
  uint64_t owner_tid;		/* 0 when unclaimed/idle, self_tid when active (debug assertion only) */
#endif
  rtmem_segment_t *segments_head;
  rtmem_extent_meta_t *extents_head;
  rtmem_extent_meta_t *large_head;
  rtmem_extent_meta_t *workbufs_head;
  size_t next_seg_bytes;
  size_t next_extent_bytes;
  size_t untunable_bytes;
  size_t freeable_bytes;
  /* empty segments of RTMEM_MIN_SEG_BYTES for the next query_ctx, RTMEM_SPARE_SEGS with the one a warm spare_qctx has
   * (owned by THREAD_ENTRY, no TLS) */
  rtmem_segment_t *spare_seg;
  uint64_t spare_seg_epoch;
  /* Last attached query_ctx shard cache (owned by THREAD_ENTRY; guarded by unique qctx generation against ABA) */
  rtmem_query_ctx_t *last_qctx;
  uint64_t last_qctx_gen;
  rtmem_qctx_shard_t *last_shard;
  /* Per-thread warm control-struct caches (avoid per-query posix_memalign/calloc/free) */
  rtmem_query_ctx_t *spare_qctx;
  rtmem_query_account_t *spare_acc;
  rtmem_extent_meta_t *spare_meta;
  uint64_t heap_tid;		/* unique non-zero ID for this heap (avoids __tls_get_addr in qctx paths) */
  uint64_t gen_prefix;		/* unique high 24 bits assigned at heap creation for lock-free qctx generations */
  uint64_t local_qctx_seq;	/* per-heap low 40-bit sequence for qctx->gen */
  uint32_t spare_meta_cnt;
  uint32_t spare_seg_cnt;
  /* rtmem_heap_create_long_lived () */
  size_t retain_bytes;		/* free memory it keeps; 0 for a heap that is cleared at the end of each request */
  rtmem_extent_meta_t *empty_extent;	/* the last extent that became empty and was kept; it may be in use again */
};

struct alignas (64) rtmem_qctx_shard
{
  uint64_t owner_tid;		/* 0 = DETACHED, rtmem_tid_from_heap () = owned exclusively by that thread */
  rtmem_chunk_hdr_t *remote_free;	/* atomic MPSC singly-linked stack */
  rtmem_extent_meta_t *remote_large_free;	/* atomic MPSC stack for cross-thread frees of large blocks */
  char pad0[40];

  rtmem_query_ctx_t *qctx;
  rtmem_qctx_shard_t *next_shard;
  rtmem_freelist_t fl;
  rtmem_segment_t *segments_head;
  rtmem_extent_meta_t *extents_head;
  rtmem_extent_meta_t *large_head;
  rtmem_extent_meta_t *empty_extent;	/* the last extent that became empty near the limit and was kept; it may be in use again */
  size_t next_seg_bytes;
  size_t next_extent_bytes;
  size_t mapped_bytes;
  size_t freeable_bytes;
  size_t local_live_chunks;
  size_t local_live_bytes;
  bool is_inline;
};

#if !defined (NDEBUG)
typedef struct rtmem_sys_node
{
  struct rtmem_sys_node *prev;
  struct rtmem_sys_node *next;
  void *ptr;
  size_t size;
  rtmem_query_ctx_t *qctx;
} rtmem_sys_node_t;

static pthread_mutex_t g_sys_qctx_lock = PTHREAD_MUTEX_INITIALIZER;
static rtmem_sys_node_t *g_sys_qctx_buckets[RTMEM_SYS_BUCKETS];

static inline size_t
rtmem_sys_hash (const void *ptr)
{
  uintptr_t v = (uintptr_t) ptr;
  return (size_t) (((v >> 4) ^ (v >> 16)) & (RTMEM_SYS_BUCKETS - 1U));
}

static void
rtmem_sys_qctx_insert (rtmem_sys_node_t * n)
{
  size_t b = rtmem_sys_hash (n->ptr);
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

static rtmem_sys_node_t *
rtmem_sys_qctx_remove_ptr (void *ptr)
{
  size_t b = rtmem_sys_hash (ptr);
  pthread_mutex_lock (&g_sys_qctx_lock);
  for (rtmem_sys_node_t * n = g_sys_qctx_buckets[b]; n != NULL; n = n->next)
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
rtmem_sys_qctx_contains_ptr (const void *ptr)
{
  size_t b = rtmem_sys_hash (ptr);
  pthread_mutex_lock (&g_sys_qctx_lock);
  for (rtmem_sys_node_t * n = g_sys_qctx_buckets[b]; n != NULL; n = n->next)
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

struct alignas (64) rtmem_query_ctx
{
  uint32_t active_users;	/* atomic refcount (starts at 1 for owner) */
  uint32_t destroy_pending;	/* atomic 0/1 */
  uint32_t destroyed;		/* atomic 0/1 (single-winner guard) */
  uint32_t abnormal_exit;	/* atomic 0/1 (error/abort/kill) */
  uint32_t inline_shard_used;	/* atomic 0/1: first shard embeds inline_shard without extra alloc */
  uint8_t inline_shard_inited;	/* 1 once inline_shard freelist sentinels are initialized (skip memset on reuse) */
  uint8_t inline_shard_warm;	/* 1 when a sole 512 KiB segment + extent stays attached (counted in freeable) */
  uint64_t gen;			/* globally unique generation (0 reserved) to prevent last_qctx cache ABA */
  rtmem_qctx_shard_t *shards_head;	/* atomic lock-free push-only list */
  rtmem_query_account_t *account;
#if !defined (NDEBUG)
  int64_t sys_live_bytes;
  int64_t sys_live_chunks;
  bool use_sys_malloc;
#endif
#if defined (RTMEM_TRACK_QCTX)
  pthread_mutex_t track_lock;	/* any thread of the query takes and frees */
  cubbase::alloc_tracker * tracker;	/* NULL: no memory for it, the query is not tracked */
#endif
  rtmem_qctx_shard_t inline_shard;
};

#if defined (RTMEM_TRACK_QCTX)
#define RTMEM_QCTX_TRACK_MAX_ITEMS	32767

static void
rtmem_qctx_track_start (rtmem_query_ctx_t * qctx)
{
  pthread_mutex_init (&qctx->track_lock, NULL);
  qctx->tracker = new cubbase::alloc_tracker ("Query Context Memory", true, RTMEM_QCTX_TRACK_MAX_ITEMS, "res_ptr");
  if (qctx->tracker != NULL)
    {
      qctx->tracker->push_track ();
    }
}

/* writes what the query did not free, and stops there, also for a query that ended with an error */
static void
rtmem_qctx_track_end (rtmem_query_ctx_t * qctx)
{
  if (qctx->tracker != NULL)
    {
      qctx->tracker->pop_track ();
    }
  delete qctx->tracker;
  qctx->tracker = NULL;
  pthread_mutex_destroy (&qctx->track_lock);
}

static void
rtmem_qctx_track (rtmem_query_ctx_t * qctx, const void *ptr, size_t size)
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
rtmem_qctx_untrack (rtmem_query_ctx_t * qctx, const void *ptr)
{
  if (qctx->tracker == NULL)
    {
      return;
    }
  pthread_mutex_lock (&qctx->track_lock);
  qctx->tracker->decrement (ptr);
  pthread_mutex_unlock (&qctx->track_lock);
}
#endif /* RTMEM_TRACK_QCTX */

/* ==========================================================================
 * Global State (64B padded to avoid false sharing across threads); that of the limit is with the accounts
 * ========================================================================== */

typedef struct alignas (64) rtmem_padded_i64
{
  int64_t v;
} rtmem_padded_i64_t;

typedef struct alignas (64) rtmem_padded_u64
{
  uint64_t v;
} rtmem_padded_u64_t;

#define RTMEM_STAT_STRIPES 32U

/* 2-level address side table (64 KiB granularity) */
static rtmem_extent_meta_t **g_side_l1[RTMEM_L1_SIZE];
/* *INDENT-OFF* */
alignas (64) static pthread_mutex_t g_side_l1_mutex = PTHREAD_MUTEX_INITIALIZER;
/* *INDENT-ON* */

/* Monotonic thread ID, heap ID, and fallback generation counters (0 is reserved) */
static uint64_t g_next_tid = 1;
static uint64_t g_next_heap_id = 1;
static uint64_t g_next_qctx_gen = 1;
static thread_local uint64_t tls_rtmem_tid = 0;

/* ==========================================================================
 * Small Inline Helpers
 * ========================================================================== */

static inline uint64_t
rtmem_self_tid (void)
{
  uint64_t tid = tls_rtmem_tid;
  if (__builtin_expect (tid == 0, 0))
    {
      /* High bit separates fallback OS-thread TIDs from heap->heap_tid (1..2^63-1). */
      tid = __atomic_fetch_add (&g_next_tid, 1ULL, __ATOMIC_RELAXED) | (1ULL << 63);
      tls_rtmem_tid = tid;
    }
  return tid;
}

/*
 * rtmem_tid_from_heap () - the number that names this thread as the owner of shards
 *   heap(in): rtmem_current_thread_heap (), NULL while private_heap_id names no thread heap
 *
 * A thread has one number whatever private_heap_id names now (a query context, an arena, 0): rtmem_qctx_detach () finds the
 * shards of the thread by it, and one it missed would stay owned, with what other threads free in it, until the query ends.
 */
static inline uint64_t
rtmem_tid_from_heap (const rtmem_heap_t * heap)
{
#if defined (SERVER_MODE)
  if (__builtin_expect (heap == NULL, 0))
    {
      const THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
      if (thread_p != NULL && thread_p->own_heap_id > RTMEM_SYS_MALLOC_ID)
	{
	  heap = (const rtmem_heap_t *) thread_p->own_heap_id;
	}
    }
  return (heap != NULL) ? heap->heap_tid : rtmem_self_tid ();
#else
  /* one thread */
  (void) heap;
  return 1ULL;
#endif
}

/*
 * rtmem_heap_is_long_lived () - whether the heap is one that no end of a request clears (rtmem_heap_create_long_lived ())
 *
 * Note: In the server it is the workspace of a client session. One thread at a time uses it, the one that has the session
 *       active, but not always the same one: rtmem_heap_take_over (), rtmem_heap_let_go ().
 */
static inline bool
rtmem_heap_is_long_lived (const rtmem_heap_t * heap)
{
  return heap->long_lived != 0;
}

#if !defined (NDEBUG)
/* whether this thread may use the extent. Those of a long-lived heap follow the owner of the heap */
static inline bool
rtmem_extent_is_mine (const rtmem_extent_meta_t * meta)
{
  const rtmem_heap_t *heap = meta->owner_heap;
  return ((heap != NULL && rtmem_heap_is_long_lived (heap)) ? heap->owner_tid : meta->owner_tid) == rtmem_self_tid ();
}
#endif

static inline size_t
rtmem_align_up (size_t n, size_t align)
{
  return (n + align - 1U) & ~(align - 1U);
}

static inline size_t
rtmem_next_extent_step (size_t cur)
{
  size_t next = cur + RTMEM_GRANULE_SIZE;
  return (next > RTMEM_MAX_EXTENT_BYTES) ? RTMEM_MAX_EXTENT_BYTES : next;
}

/*
 * rtmem_extent_bytes_for () - the size of the extent to take when a chunk of req bytes finds no room
 *   next_bytes(in): the size the next extent of the heap would have
 *
 * A large chunk takes an extent that holds a whole number of its size, or what is left of every extent would be lost to a
 * heap that asks for one size only.
 */
static inline size_t
rtmem_extent_bytes_for (size_t req, size_t next_bytes)
{
  size_t n = (next_bytes - sizeof (rtmem_chunk_hdr_t)) / req;
  return rtmem_align_up (((n > 0U) ? n : 1U) * req + sizeof (rtmem_chunk_hdr_t), RTMEM_GRANULE_SIZE);
}

static inline size_t
rtmem_next_seg_step (size_t cur)
{
  size_t next = cur << 1;
  return (next > RTMEM_MAX_SEG_BYTES) ? RTMEM_MAX_SEG_BYTES : next;
}

/* ==========================================================================
 * OS mmap / munmap / decommit (64 KiB guaranteed alignment, zero trim munmaps)
 * ========================================================================== */

static void *
rtmem_os_mmap_aligned (size_t size, void **raw_base_out, size_t * raw_size_out)
{
  assert ((size & RTMEM_GRANULE_MASK) == 0 && size >= RTMEM_GRANULE_SIZE);

#if !defined (WINDOWS)
  size_t req = size + RTMEM_GRANULE_SIZE;
  void *raw = mmap (NULL, req, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw == MAP_FAILED)
    {
      return NULL;
    }
  uintptr_t raw_addr = (uintptr_t) raw;
  uintptr_t aligned_addr = (raw_addr + RTMEM_GRANULE_MASK) & ~(uintptr_t) RTMEM_GRANULE_MASK;
  *raw_base_out = raw;
  *raw_size_out = req;
  return (void *) aligned_addr;
#else
  void *p = _aligned_malloc (size, RTMEM_GRANULE_SIZE);
  *raw_base_out = p;
  *raw_size_out = size;
  return p;
#endif
}

static void
rtmem_os_munmap (void *raw_base, size_t raw_size)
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
rtmem_os_decommit (void *base, size_t size)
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
 * 2-Level Address Side Table (64 KiB granularity)
 * ========================================================================== */

static inline rtmem_extent_meta_t *
rtmem_side_table_lookup (const void *ptr)
{
  uintptr_t a = (uintptr_t) ptr;
  size_t l1_idx = (size_t) ((a >> 32) & 0xFFFFU);
  rtmem_extent_meta_t **l2 = __atomic_load_n (&g_side_l1[l1_idx], __ATOMIC_ACQUIRE);
  if (__builtin_expect (l2 == NULL, 0))
    {
      return NULL;
    }
  size_t l2_idx = (size_t) ((a >> RTMEM_GRANULE_SHIFT) & 0xFFFFU);
  return __atomic_load_n (&l2[l2_idx], __ATOMIC_ACQUIRE);
}

static void
rtmem_side_table_clear_range (void *base, size_t size)
{
  uintptr_t start = (uintptr_t) base;
  uintptr_t end = start + size;
  for (uintptr_t a = start; a < end; a += RTMEM_GRANULE_SIZE)
    {
      size_t l1_idx = (size_t) ((a >> 32) & 0xFFFFU);
      rtmem_extent_meta_t **l2 = __atomic_load_n (&g_side_l1[l1_idx], __ATOMIC_ACQUIRE);
      if (l2 != NULL)
	{
	  size_t l2_idx = (size_t) ((a >> RTMEM_GRANULE_SHIFT) & 0xFFFFU);
	  __atomic_store_n (&l2[l2_idx], (rtmem_extent_meta_t *) NULL, __ATOMIC_RELEASE);
	}
    }
}

static bool
rtmem_side_table_set_range (void *base, size_t size, rtmem_extent_meta_t * meta)
{
  uintptr_t start = (uintptr_t) base;
  uintptr_t end = start + size;
  assert ((start & RTMEM_GRANULE_MASK) == 0 && (size & RTMEM_GRANULE_MASK) == 0);

  for (uintptr_t a = start; a < end; a += RTMEM_GRANULE_SIZE)
    {
      size_t l1_idx = (size_t) ((a >> 32) & 0xFFFFU);
      rtmem_extent_meta_t **l2 = __atomic_load_n (&g_side_l1[l1_idx], __ATOMIC_ACQUIRE);
      if (__builtin_expect (l2 == NULL, 0))
	{
	  pthread_mutex_lock (&g_side_l1_mutex);
	  l2 = g_side_l1[l1_idx];
	  if (l2 == NULL)
	    {
	      size_t l2_bytes = RTMEM_L2_SIZE * sizeof (rtmem_extent_meta_t *);
#if !defined (WINDOWS)
	      void *mem = mmap (NULL, l2_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	      if (mem == MAP_FAILED)
		{
		  pthread_mutex_unlock (&g_side_l1_mutex);
		  rtmem_side_table_clear_range (base, (size_t) (a - start));
		  return false;
		}
	      l2 = (rtmem_extent_meta_t **) mem;
#else
	      l2 = (rtmem_extent_meta_t **) calloc (RTMEM_L2_SIZE, sizeof (rtmem_extent_meta_t *));
	      if (l2 == NULL)
		{
		  pthread_mutex_unlock (&g_side_l1_mutex);
		  rtmem_side_table_clear_range (base, (size_t) (a - start));
		  return false;
		}
#endif
	      __atomic_store_n (&g_side_l1[l1_idx], l2, __ATOMIC_RELEASE);
	    }
	  pthread_mutex_unlock (&g_side_l1_mutex);
	}
      size_t l2_idx = (size_t) ((a >> RTMEM_GRANULE_SHIFT) & 0xFFFFU);
      __atomic_store_n (&l2[l2_idx], meta, __ATOMIC_RELEASE);
    }
  return true;
}

#if !defined (CS_MODE)
/* ==========================================================================
 * Global State of the Limit and the Accounts
 * ========================================================================== */

typedef struct alignas (64) rtmem_stat_stripe
{
  int64_t untunable;
  int64_t freeable;
  int64_t qctx;			/* part of untunable: extents of query contexts */
  int64_t workbuf;		/* extents and mappings of work buffers */
  int64_t external;		/* part of untunable: memory counted here that others allocated with malloc */
} rtmem_stat_stripe_t;

static rtmem_stat_stripe_t g_rtmem_stats[RTMEM_STAT_STRIPES];
static rtmem_padded_i64_t g_rtmem_tunable = { 0 };
static rtmem_padded_u64_t g_rtmem_reclaim_epoch = { 0 };
static rtmem_padded_u64_t g_rtmem_pressure = { 0 };
static rtmem_padded_u64_t g_rtmem_marked_accounts = { 0 };

/* Written by the scan: how many accounts it watches for fast growth, and how far the server was below its limit then. */
static uint64_t g_rtmem_watched = 0;
static int64_t g_rtmem_watch_room = 0;
static rtmem_padded_u64_t g_rtmem_limit_bytes = { 0 };

/* Exported on its own 64B cache line for rtmem_heap_is_aborted_fast. */
/* *INDENT-OFF* */
alignas (64) uint64_t g_rtmem_pending_aborts = 0;
/* *INDENT-ON* */

struct alignas (64) rtmem_accounts_line
{
  pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  rtmem_query_account_t *head = NULL;
};

static rtmem_accounts_line g_rtmem_accounts[RTMEM_STAT_STRIPES];

static rtmem_pressure_cb_t g_rtmem_pressure_cb = NULL;
static rtmem_untunable_cb_t g_rtmem_untunable_cb = NULL;
static rtmem_tran_eligible_cb_t g_rtmem_eligible_cb = NULL;
static bool g_rtmem_session_kill_enabled = false;
/* Serializes Stage 2 scans so foreground allocators do not queue behind all 32 bucket mutexes. */
static rtmem_padded_u64_t g_rtmem_scan_busy = { 0 };

#define RTMEM_KILL_SLOT_EMPTY     0U
#define RTMEM_KILL_SLOT_WRITING   1U
#define RTMEM_KILL_SLOT_READY     2U

/* Lock-free, allocation-free queue so Stage 2 never runs session teardown inside alloc/free hooks. */
struct alignas (64) rtmem_kill_queue_line
{
  uint64_t count = 0ULL;
  struct
  {
    uint32_t state = RTMEM_KILL_SLOT_EMPTY;
    rtmem_pending_kill_t item = { 0, 0U };
  } slots[RTMEM_KILL_QUEUE_CAP];
};

static rtmem_kill_queue_line g_rtmem_kill_queue;

static inline uint64_t
rtmem_get_reclaim_epoch (void)
{
  return __atomic_load_n (&g_rtmem_reclaim_epoch.v, __ATOMIC_RELAXED);
}

static inline bool
rtmem_under_pressure_fast (void)
{
  return __atomic_load_n (&g_rtmem_pressure.v, __ATOMIC_RELAXED) != 0;
}

/* the limit, 0 when there is none */
static inline size_t
rtmem_limit_fast (void)
{
  return (size_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_RELAXED);
}

static inline void
rtmem_check_pressure_fast_account (rtmem_query_account_t * caller_acc)
{
  size_t limit = (size_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_RELAXED);
  if (__builtin_expect (limit == 0, 1))
    {
      return;
    }
  rtmem_check_growth (caller_acc, 0, 0);
}

static inline void
rtmem_check_growth_fast (rtmem_query_account_t * caller_acc, size_t grown_bytes)
{
  if (__builtin_expect (__atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_RELAXED) != 0, 0))
    {
      rtmem_check_growth (caller_acc, grown_bytes, grown_bytes);
    }
}

static inline void
rtmem_check_pressure_fast (void)
{
  rtmem_check_pressure_fast_account (NULL);
}

static inline rtmem_heap_t *
rtmem_current_thread_heap (void)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  UINTPTR hid = (thread_p != NULL) ? (UINTPTR) thread_p->private_heap_id : 0;
#else
  UINTPTR hid = db_on_server ? private_heap_id : 0;
#endif
  if (hid <= RTMEM_SYS_MALLOC_ID || (hid & RTMEM_QCTX_TAG_BIT) != 0)
    {
      return NULL;
    }
  return (rtmem_heap_t *) hid;
}

/* ==========================================================================
 * Query Account Lifecycle & Two-Stage Hard-Limit Enforcement
 * ========================================================================== */

#define RTMEM_ACC_REF_ONE         ((uint64_t) 1ULL)
#define RTMEM_ACC_BOUND_ONE       ((uint64_t) 1ULL << 32)
#define RTMEM_ACC_REF_MASK        ((uint64_t) 0xFFFFFFFFULL)

static_assert (sizeof (rtmem_query_account_t) <= 64, "rtmem_query_account_t must fit in one cache line");

#define RTMEM_TRAN_MASK     0x000FFFFFU
#define RTMEM_TRAN_GEN_INC  0x00100000U

static inline uint32_t
rtmem_encode_tran (int tran_index, uint32_t gen_bits)
{
  uint32_t low = (tran_index >= 0 && tran_index < (int) RTMEM_TRAN_MASK) ? (uint32_t) (tran_index + 1) : 0U;
  return (gen_bits & ~RTMEM_TRAN_MASK) | low;
}

static inline int
rtmem_decode_tran (uint32_t tag)
{
  uint32_t low = tag & RTMEM_TRAN_MASK;
  return (low == 0U) ? -1 : (int) (low - 1U);
}

static void
rtmem_account_init_ex (rtmem_query_account_t * acc, int tran_index, uint32_t session_id, uint32_t flags, size_t stripe)
{
  memset (acc, 0, sizeof (rtmem_query_account_t));
  acc->tran_tag = rtmem_encode_tran (tran_index, 0U);
  acc->session_id = session_id;
  __atomic_store_n (&acc->flags, flags, __ATOMIC_RELAXED);
  /* Encode active registration as (stripe + 1) so 0 means unregistered and destroy unlocks the exact bucket. */
  acc->active = (uint16_t) (stripe + 1U);
  acc->ref_and_bound = RTMEM_ACC_REF_ONE;

  rtmem_accounts_line *bucket = &g_rtmem_accounts[stripe];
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

rtmem_query_account_t *
rtmem_session_account_create (int tran_index, uint32_t session_id)
{
  rtmem_query_account_t *acc = (rtmem_query_account_t *) malloc (sizeof (rtmem_query_account_t));
  if (acc == NULL)
    {
      return NULL;
    }
  rtmem_account_init_ex (acc, tran_index, session_id, RTMEM_ACC_FLAG_SESSION,
			 (size_t) (session_id % RTMEM_STAT_STRIPES));
  return acc;
}

uint32_t
rtmem_session_account_get_tran_tag (const rtmem_query_account_t * acc)
{
  return (acc != NULL) ? __atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE) : 0U;
}

void
rtmem_session_account_set_tran (rtmem_query_account_t * acc, int tran_index)
{
  if (acc == NULL)
    {
      return;
    }
  uint32_t cur = __atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE);
  for (;;)
    {
      /* Always bump generation so re-attaching with the same tran_index defeats ABA. */
      uint32_t next = rtmem_encode_tran (tran_index, cur + RTMEM_TRAN_GEN_INC);
      if (__atomic_compare_exchange_n (&acc->tran_tag, &cur, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
	{
	  break;
	}
    }
}

void
rtmem_session_account_clear_tran_if (rtmem_query_account_t * acc, uint32_t expected_tag)
{
  if (acc != NULL)
    {
      uint32_t next = rtmem_encode_tran (-1, expected_tag + RTMEM_TRAN_GEN_INC);
      (void) __atomic_compare_exchange_n (&acc->tran_tag, &expected_tag, next, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    }
}

/* Take back a queued kill: the session is ranked as a connected one from the next scan, with a new grace period. */
void
rtmem_session_account_cancel_kill (rtmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      rtmem_accounts_line *bucket = &g_rtmem_accounts[acc->active - 1U];
      pthread_mutex_lock (&bucket->lock);
      __atomic_fetch_and (&acc->flags, ~RTMEM_ACC_FLAG_KILLED, __ATOMIC_RELEASE);
      acc->abort_since_sec = 0U;
      pthread_mutex_unlock (&bucket->lock);
    }
}

static inline void
rtmem_account_bind_ref (rtmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint64_t prev =
	__atomic_fetch_add (&acc->ref_and_bound, RTMEM_ACC_BOUND_ONE | RTMEM_ACC_REF_ONE, __ATOMIC_RELEASE);
      assert ((prev & RTMEM_ACC_REF_MASK) > 0ULL);
      assert ((prev >> 32) < 0xFFFFFFFFULL);
      (void) prev;
    }
}

static inline void
rtmem_account_unbind_unref (rtmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint64_t prev =
	__atomic_fetch_sub (&acc->ref_and_bound, RTMEM_ACC_BOUND_ONE | RTMEM_ACC_REF_ONE, __ATOMIC_ACQ_REL);
      assert ((prev & RTMEM_ACC_REF_MASK) > 0ULL);
      assert ((prev >> 32) > 0ULL);
      if ((prev & RTMEM_ACC_REF_MASK) == 1ULL)
	{
	  assert ((prev >> 32) == 1ULL);
	  assert (__atomic_load_n (&acc->active, __ATOMIC_ACQUIRE) == 0U);
	  assert (acc->prev == NULL && acc->next == NULL);
	  /* Parked spare_acc stays registered in g_rtmem_accounts; already-unlinked accounts are freed here. */
	  free (acc);
	}
    }
}

void
rtmem_account_ref (rtmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint64_t prev = __atomic_fetch_add (&acc->ref_and_bound, RTMEM_ACC_REF_ONE, __ATOMIC_RELAXED);
      assert ((prev & RTMEM_ACC_REF_MASK) > 0ULL);
      (void) prev;
    }
}

void
rtmem_account_unref (rtmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint64_t prev = __atomic_fetch_sub (&acc->ref_and_bound, RTMEM_ACC_REF_ONE, __ATOMIC_ACQ_REL);
      assert ((prev & RTMEM_ACC_REF_MASK) > 0ULL);
      if ((prev & RTMEM_ACC_REF_MASK) == 1ULL)
	{
	  assert ((prev >> 32) == 0ULL);
	  assert (__atomic_load_n (&acc->active, __ATOMIC_ACQUIRE) == 0U);
	  assert (acc->prev == NULL && acc->next == NULL);
	  /* Parked spare_acc stays registered in g_rtmem_accounts; already-unlinked accounts are freed here. */
	  free (acc);
	}
    }
}

static inline void
rtmem_account_clear_abort_req (rtmem_query_account_t * acc)
{
  uint32_t prev = __atomic_exchange_n (&acc->abort_req, RTMEM_ABORT_NONE, __ATOMIC_ACQ_REL);
  if (prev == RTMEM_ABORT_INTERRUPT)
    {
      __atomic_fetch_sub (&g_rtmem_pending_aborts, 1ULL, __ATOMIC_RELEASE);
    }
}

static void
rtmem_account_unlink_locked (rtmem_query_account_t * acc, rtmem_accounts_line * bucket)
{
  rtmem_account_clear_abort_req (acc);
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
rtmem_account_unlink_and_free_parked (rtmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return;
    }
  assert (__atomic_load_n (&acc->ref_and_bound, __ATOMIC_ACQUIRE) == 0ULL);
  uint32_t prev_active = __atomic_exchange_n (&acc->active, 0U, __ATOMIC_ACQ_REL);
  assert (prev_active >= 1U && prev_active <= RTMEM_STAT_STRIPES);
  rtmem_accounts_line *bucket = &g_rtmem_accounts[prev_active - 1U];
  pthread_mutex_lock (&bucket->lock);
  rtmem_account_unlink_locked (acc, bucket);
  pthread_mutex_unlock (&bucket->lock);
  free (acc);
}

static void
rtmem_account_destroy (rtmem_query_account_t * acc)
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
  assert (prev_active <= RTMEM_STAT_STRIPES);
  rtmem_accounts_line *bucket = &g_rtmem_accounts[prev_active - 1U];
  pthread_mutex_lock (&bucket->lock);
  rtmem_account_unlink_locked (acc, bucket);
  pthread_mutex_unlock (&bucket->lock);
  rtmem_account_unref (acc);
}

void
rtmem_session_account_destroy (rtmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return;
    }
  rtmem_account_clear_abort_req (acc);
  rtmem_account_destroy (acc);
}

/*
 * Fast-path return of an account to cur_heap->spare_acc without unlinking from g_rtmem_accounts.
 * The parked account has refcount == 0 and 0 bytes so Stage 2 never picks it as a victim.
 * Dekker/SEQ_CST ordering against Stage 2's g_rtmem_pressure=1 ensures Stage 2 cannot set
 * abort_req=1 after we park it (if pressure is seen after CAS 1->0, fall back to locked unlink).
 */
static void
rtmem_account_release_or_park (rtmem_query_account_t * acc, rtmem_heap_t * cur_heap)
{
  if (acc == NULL)
    {
      return;
    }
  if (__builtin_expect (cur_heap != NULL && cur_heap->spare_acc == NULL
#if !defined (NDEBUG)
			&& !prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC)
#endif
			&& !rtmem_under_pressure_fast ()
			&& __atomic_load_n (&acc->untunable_bytes, __ATOMIC_ACQUIRE) == 0
			&& __atomic_load_n (&acc->tunable_bytes, __ATOMIC_ACQUIRE) == 0, 1))
    {
      uint64_t expected_rb = RTMEM_ACC_REF_ONE;
      if (__builtin_expect (__atomic_compare_exchange_n (&acc->ref_and_bound, &expected_rb, 0ULL, 0,
							 __ATOMIC_SEQ_CST, __ATOMIC_RELAXED), 1))
	{
	  if (__builtin_expect (__atomic_load_n (&g_rtmem_pressure.v, __ATOMIC_SEQ_CST) != 0, 0))
	    {
	      /* Stage 2 may be racing to inspect this account; restore refcount=1 and unlink under lock. */
	      __atomic_store_n (&acc->ref_and_bound, RTMEM_ACC_REF_ONE, __ATOMIC_RELEASE);
	      rtmem_account_destroy (acc);
	      return;
	    }
	  if (__builtin_expect (__atomic_load_n (&acc->abort_req, __ATOMIC_ACQUIRE) != RTMEM_ABORT_NONE, 0))
	    {
	      rtmem_account_clear_abort_req (acc);
	    }
	  acc->session_id = 0U;
	  __atomic_store_n (&acc->abort_since_sec, 0U, __ATOMIC_RELAXED);
	  __atomic_store_n (&acc->flags, 0U, __ATOMIC_RELAXED);
	  __atomic_store_n (&acc->no_memory, 0U, __ATOMIC_RELAXED);
	  cur_heap->spare_acc = acc;
	  return;
	}
    }
  rtmem_account_destroy (acc);
}

static inline void
rtmem_account_add_untunable (rtmem_query_account_t * acc, int64_t delta)
{
  if (acc != NULL && delta != 0)
    {
      __atomic_fetch_add (&acc->untunable_bytes, delta, __ATOMIC_RELAXED);
    }
}

void
rtmem_account_add_tunable (rtmem_query_account_t * acc, int64_t delta)
{
  if (acc != NULL && delta != 0)
    {
      __atomic_fetch_add (&acc->tunable_bytes, delta, __ATOMIC_RELAXED);
    }
}

size_t
rtmem_account_get_used_bytes (const rtmem_query_account_t * acc)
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
rtmem_account_set_kib (rtmem_query_account_t * acc, int64_t kib)
{
  uint32_t encoded = ((uint32_t) MIN (kib, (int64_t) RTMEM_ACC_ABORT_KIB_MAX)) << RTMEM_ACC_ABORT_KIB_SHIFT;
  uint32_t cur = __atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE);
  while (!__atomic_compare_exchange_n (&acc->flags, &cur, (cur & RTMEM_ACC_FLAG_MASK) | encoded, 0, __ATOMIC_RELEASE,
				       __ATOMIC_RELAXED))
    {
      ;
    }
}

static inline int64_t
rtmem_account_get_kib (const rtmem_query_account_t * acc)
{
  return (int64_t) (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) >> RTMEM_ACC_ABORT_KIB_SHIFT);
}

static void
rtmem_account_set_abort_bytes (rtmem_query_account_t * acc, int64_t combined_bytes)
{
  rtmem_account_set_kib (acc, MAX ((combined_bytes + 1023) / 1024, 1));
}

bool
rtmem_account_is_aborted (const rtmem_query_account_t * acc)
{
  return (acc != NULL) && (__atomic_load_n (&acc->abort_req, __ATOMIC_ACQUIRE) == RTMEM_ABORT_INTERRUPT)
    && (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & RTMEM_ACC_FLAG_NO_ABORT) == 0U;
}

static bool
rtmem_account_was_aborted (const rtmem_query_account_t * acc)
{
  if (acc == NULL)
    {
      return false;
    }
  return (__atomic_load_n (&acc->abort_req, __ATOMIC_ACQUIRE) == RTMEM_ABORT_INTERRUPT)
    || ((__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & RTMEM_ACC_FLAG_ABORTED_SEEN) != 0U);
}

/*
 * rtmem_account_ends_statement () - whether the error of the calling thread comes from the end of its statement for the limit
 */
bool
rtmem_account_ends_statement (const rtmem_query_account_t * acc)
{
  return rtmem_account_must_fail (acc) || (er_errid () == ER_INTERRUPTED && rtmem_account_was_aborted (acc));
}

/*
 * rtmem_account_must_fail () - whether a thread of the statement was refused memory or told to stop for the limit
 *
 * Many callers go on after a copy that failed, and its value is NULL then. The abort itself is taken back as soon as the
 * use is below the limit again, which the refused block may do by going back; this mark stays, so such a statement ends
 * with an error and never with that NULL in its result.
 */
bool
rtmem_account_must_fail (const rtmem_query_account_t * acc)
{
  return acc != NULL && (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & RTMEM_ACC_FLAG_MUST_FAIL) != 0U;
}

bool
rtmem_heap_must_fail (UINTPTR heap_id)
{
  const rtmem_query_account_t *acc = rtmem_heap_get_account (heap_id);
  return rtmem_account_must_fail (acc) || (acc != NULL && __atomic_load_n (&acc->no_memory, __ATOMIC_ACQUIRE) != 0U);
}

/*
 * rtmem_set_no_memory () - the statement of this heap ends with an error: the system had no memory for a value whose user
 *   cannot return one, as a comparison. Outside a statement there is no account and only the error of the thread stays
 */
void
rtmem_set_no_memory (UINTPTR heap_id)
{
  rtmem_query_account_t *acc = rtmem_heap_get_account (heap_id);
  if (acc != NULL)
    {
      __atomic_store_n (&acc->no_memory, 1U, __ATOMIC_RELEASE);
    }
}

/* From here on the statement gets its memory: an error would leave what it has committed behind. Its session may still be
 * ended. */
void
rtmem_heap_set_no_abort (UINTPTR heap_id)
{
  rtmem_query_account_t *acc = rtmem_heap_get_account (heap_id);
  if (acc != NULL)
    {
      __atomic_fetch_or (&acc->flags, RTMEM_ACC_FLAG_NO_ABORT, __ATOMIC_RELEASE);
    }
}

/*
 * rtmem_set_limit_error () - the error of a statement that was ended, or of memory refused, for runtime_memory_limit
 *   bytes(in): what the statement held, or what was asked for
 */
void
rtmem_set_limit_error (const char *file, int line, size_t bytes)
{
  char reason[128];
  snprintf (reason, sizeof (reason), " The server exceeded runtime_memory_limit (%zu bytes).",
	    rtmem_get_limit_bytes ());
  er_set_with_reason (ER_ERROR_SEVERITY, file, line, ER_OUT_OF_VIRTUAL_MEMORY, reason, 1, bytes);
}

size_t
rtmem_account_get_abort_bytes (const rtmem_query_account_t * acc)
{
  if (acc != NULL)
    {
      uint32_t kib = __atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) >> RTMEM_ACC_ABORT_KIB_SHIFT;
      if (kib > 0U)
	{
	  return ((size_t) kib) * 1024U;
	}
      size_t used = rtmem_account_get_used_bytes (acc);
      if (used > 0U)
	{
	  return used;
	}
    }
  size_t limit = (size_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  return (limit > 0U) ? limit : (size_t) 1U;
}

static inline int64_t rtmem_sum_untunable (void);
static inline void rtmem_sum_stats (int64_t * out_untunable, int64_t * out_freeable);
static RTMEM_NOINLINE_COLD void rtmem_recheck_cancel_aborts_if_below_limit (bool is_scan);
static bool rtmem_account_must_end (rtmem_query_account_t * acc);

static RTMEM_NOINLINE_COLD void
rtmem_notify_untunable_drift (void)
{
  rtmem_untunable_cb_t cb = __atomic_load_n (&g_rtmem_untunable_cb, __ATOMIC_ACQUIRE);
  if (cb != NULL)
    {
      cb ();
    }
}

void
rtmem_set_untunable_cb (rtmem_untunable_cb_t on_untunable_cb)
{
  __atomic_store_n (&g_rtmem_untunable_cb, on_untunable_cb, __ATOMIC_RELEASE);
}

void
rtmem_set_session_callbacks (rtmem_tran_eligible_cb_t eligible_cb, bool enable_session_kill)
{
  __atomic_store_n (&g_rtmem_eligible_cb, eligible_cb, __ATOMIC_RELEASE);
  __atomic_store_n (&g_rtmem_session_kill_enabled, enable_session_kill, __ATOMIC_RELEASE);
}

static bool
rtmem_enqueue_pending_kill (const rtmem_pending_kill_t * item)
{
  for (size_t i = 0; i < RTMEM_KILL_QUEUE_CAP; i++)
    {
      uint32_t expected = RTMEM_KILL_SLOT_EMPTY;
      if (__atomic_compare_exchange_n (&g_rtmem_kill_queue.slots[i].state, &expected, RTMEM_KILL_SLOT_WRITING, 0,
				       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  g_rtmem_kill_queue.slots[i].item = *item;
	  /* Publish count before READY so consumers never decrement count below the queued slot count. */
	  __atomic_fetch_add (&g_rtmem_kill_queue.count, 1ULL, __ATOMIC_RELEASE);
	  __atomic_store_n (&g_rtmem_kill_queue.slots[i].state, RTMEM_KILL_SLOT_READY, __ATOMIC_RELEASE);
	  return true;
	}
    }
  return false;
}

bool
rtmem_is_limit_enabled (void)
{
  return __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE) > 0ULL;
}

static size_t
rtmem_drain_pending_kills_raw (rtmem_pending_kill_t * out_items, size_t max_items)
{
  if (out_items == NULL || max_items == 0U)
    {
      return 0U;
    }
  if (__builtin_expect (__atomic_load_n (&g_rtmem_kill_queue.count, __ATOMIC_ACQUIRE) == 0ULL, 1))
    {
      return 0U;
    }
  size_t drained = 0U;
  for (size_t i = 0; i < RTMEM_KILL_QUEUE_CAP && drained < max_items; i++)
    {
      uint32_t expected = RTMEM_KILL_SLOT_READY;
      if (__atomic_compare_exchange_n (&g_rtmem_kill_queue.slots[i].state, &expected, RTMEM_KILL_SLOT_WRITING, 0,
				       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  out_items[drained++] = g_rtmem_kill_queue.slots[i].item;
	  __atomic_store_n (&g_rtmem_kill_queue.slots[i].state, RTMEM_KILL_SLOT_EMPTY, __ATOMIC_RELEASE);
	}
    }
  if (drained > 0U)
    {
      __atomic_fetch_sub (&g_rtmem_kill_queue.count, (uint64_t) drained, __ATOMIC_RELEASE);
    }
  return drained;
}

static void
rtmem_discard_pending_kills (void)
{
  rtmem_pending_kill_t tmp[RTMEM_KILL_QUEUE_CAP];
  while (rtmem_drain_pending_kills_raw (tmp, RTMEM_KILL_QUEUE_CAP) > 0U)
    {
    }
}

size_t
rtmem_drain_pending_kills (rtmem_pending_kill_t * out_items, size_t max_items)
{
  if (out_items == NULL || max_items == 0U)
    {
      return 0U;
    }
  if (__atomic_load_n (&g_rtmem_kill_queue.count, __ATOMIC_ACQUIRE) == 0ULL)
    {
      return 0U;
    }
  int64_t limit = (int64_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  if (limit == 0 || MAX (rtmem_sum_untunable (), 0) + MAX (t, 0) <= limit)
    {
      /* the memory came back after the scan had chosen them */
      rtmem_recheck_cancel_aborts_if_below_limit (true);
      return 0U;
    }
  return rtmem_drain_pending_kills_raw (out_items, max_items);
}

static uint32_t
rtmem_monotonic_sec (void)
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
rtmem_heap_is_aborted_slow (UINTPTR heap_id, bool is_told)
{
  if (__atomic_load_n (&g_rtmem_pending_aborts, __ATOMIC_ACQUIRE) == 0)
    {
      return false;
    }
  const uint32_t seen = RTMEM_ACC_FLAG_ABORTED_SEEN | (is_told ? RTMEM_ACC_FLAG_MUST_FAIL : 0U);
  rtmem_query_account_t *acc = rtmem_heap_get_account (heap_id);
  if (!rtmem_account_is_aborted (acc))
    {
      return false;
    }
  if (!rtmem_account_must_end (acc))
    {
      return false;
    }
  __atomic_fetch_or (&acc->flags, seen, __ATOMIC_RELEASE);
#if defined (SERVER_MODE)
  if (is_told)
    {
      session_set_rtmem_limit_hit (thread_get_thread_entry_info ());
    }
#endif
  return true;
}

static inline size_t
rtmem_heap_stripe (const rtmem_heap_t * heap)
{
  if (heap != NULL)
    {
      return (size_t) heap->stripe;
    }
  /* Callers without a thread-local runtime heap (e.g. heap_id == 0 or detached teardown) use stripe 0. */
  return 0U;
}

static inline int64_t
rtmem_sum_untunable (void)
{
  int64_t sum = 0;
  for (size_t i = 0; i < RTMEM_STAT_STRIPES; i++)
    {
      sum += __atomic_load_n (&g_rtmem_stats[i].untunable, __ATOMIC_RELAXED);
    }
  return sum;
}

static inline void
rtmem_sum_stats (int64_t * out_untunable, int64_t * out_freeable)
{
  int64_t u = 0;
  int64_t f = 0;
  for (size_t i = 0; i < RTMEM_STAT_STRIPES; i++)
    {
      u += __atomic_load_n (&g_rtmem_stats[i].untunable, __ATOMIC_RELAXED);
      f += __atomic_load_n (&g_rtmem_stats[i].freeable, __ATOMIC_RELAXED);
    }
  *out_untunable = u;
  *out_freeable = f;
}

static inline void
rtmem_add_untunable_ex (rtmem_query_account_t * account, int64_t delta, size_t stripe, bool notify)
{
  if (delta != 0)
    {
      int64_t prev = __atomic_fetch_add (&g_rtmem_stats[stripe].untunable, delta, __ATOMIC_RELAXED);
      if (account != NULL)
	{
	  __atomic_fetch_add (&account->untunable_bytes, delta, __ATOMIC_RELAXED);
	}
      if (notify && (((uint64_t) prev >> 17) != ((uint64_t) (prev + delta) >> 17)))
	{
	  rtmem_notify_untunable_drift ();
	}
    }
}

static inline void
rtmem_add_untunable (rtmem_query_account_t * account, int64_t delta, size_t stripe)
{
  rtmem_add_untunable_ex (account, delta, stripe, true);
}

static inline void
rtmem_add_qctx (int64_t delta, size_t stripe)
{
  __atomic_fetch_add (&g_rtmem_stats[stripe].qctx, delta, __ATOMIC_RELAXED);
}

static inline void
rtmem_add_workbuf (int64_t delta, size_t stripe)
{
  __atomic_fetch_add (&g_rtmem_stats[stripe].workbuf, delta, __ATOMIC_RELAXED);
}

/*
 * rtmem_get_held_bytes () - the memory the allocator holds, by its use, for the memory monitor
 *
 * Note: Counted where extents are taken and given back, so an allocation costs nothing for it. Address space that is
 *       only reserved is not part of it.
 */
void
rtmem_get_held_bytes (RTMEM_HELD_BYTES * held)
{
  int64_t untunable = 0, freeable = 0, qctx = 0, workbuf = 0, external = 0;

  for (size_t i = 0; i < RTMEM_STAT_STRIPES; i++)
    {
      untunable += __atomic_load_n (&g_rtmem_stats[i].untunable, __ATOMIC_RELAXED);
      freeable += __atomic_load_n (&g_rtmem_stats[i].freeable, __ATOMIC_RELAXED);
      qctx += __atomic_load_n (&g_rtmem_stats[i].qctx, __ATOMIC_RELAXED);
      workbuf += __atomic_load_n (&g_rtmem_stats[i].workbuf, __ATOMIC_RELAXED);
      external += __atomic_load_n (&g_rtmem_stats[i].external, __ATOMIC_RELAXED);
    }
  /* the sums are read while others change them: a difference can pass below zero for a moment */
  int64_t thread_heap = untunable - qctx - external;
  held->thread_heap = (thread_heap > 0) ? (uint64_t) thread_heap : 0;
  held->query_context = (qctx > 0) ? (uint64_t) qctx : 0;
  held->work_buffer = (workbuf > 0) ? (uint64_t) workbuf : 0;
  held->kept_free = (freeable > 0) ? (uint64_t) freeable : 0;

  size_t pool_free;
  size_t pool = rtmem_get_pool_bytes (&pool_free);
  held->plan_cache = pool - MIN (pool, pool_free);
  held->plan_cache_free = pool_free;
}

static inline void
rtmem_add_freeable (int64_t delta, size_t stripe)
{
  if (delta != 0)
    {
      __atomic_fetch_add (&g_rtmem_stats[stripe].freeable, delta, __ATOMIC_RELAXED);
    }
}

void
rtmem_account_tunable_delta (int64_t delta_bytes)
{
  if (delta_bytes != 0)
    {
      __atomic_fetch_add (&g_rtmem_tunable.v, delta_bytes, __ATOMIC_RELAXED);
    }
}

void
rtmem_account_add_external_untunable (rtmem_query_account_t * acc, int64_t delta_bytes)
{
  if (delta_bytes != 0)
    {
      /* External allocations have no runtime heap and may run during teardown without a thread entry; use stripe 0. */
      __atomic_fetch_add (&g_rtmem_stats[0].external, delta_bytes, __ATOMIC_RELAXED);
      int64_t prev = __atomic_fetch_add (&g_rtmem_stats[0].untunable, delta_bytes, __ATOMIC_RELAXED);
      if (acc != NULL)
	{
	  __atomic_fetch_add (&acc->untunable_bytes, delta_bytes, __ATOMIC_RELAXED);
	}
      if (((uint64_t) prev >> 17) != ((uint64_t) (prev + delta_bytes) >> 17))
	{
	  rtmem_notify_untunable_drift ();
	}
      if (delta_bytes < 0
	  && (rtmem_under_pressure_fast () || __atomic_load_n (&g_rtmem_pending_aborts, __ATOMIC_RELAXED) != 0))
	{
	  rtmem_check_pressure_fast ();
	}
    }
}

int64_t
rtmem_get_untunable_bytes (void)
{
  int64_t v = rtmem_sum_untunable ();
  return (v > 0) ? v : 0;
}

void
rtmem_set_limit_bytes (size_t limit_bytes, rtmem_pressure_cb_t on_pressure_cb)
{
  __atomic_store_n (&g_rtmem_pressure_cb, on_pressure_cb, __ATOMIC_RELEASE);
  /* SEQ_CST pairs with Stage 1's SEQ_CST re-read after setting g_rtmem_pressure=1. */
  __atomic_store_n (&g_rtmem_limit_bytes.v, (uint64_t) limit_bytes, __ATOMIC_SEQ_CST);
  if (limit_bytes > 0)
    {
      rtmem_check_pressure_hook ();
    }
  else
    {
      rtmem_recheck_cancel_aborts_if_below_limit (true);
    }
}

size_t
rtmem_get_limit_bytes (void)
{
  return (size_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_RELAXED);
}

void
rtmem_set_pressure_mode (bool under_pressure)
{
  __atomic_store_n (&g_rtmem_pressure.v, under_pressure ? 1ULL : 0ULL, __ATOMIC_RELEASE);
}

bool
rtmem_is_under_pressure (void)
{
  return rtmem_under_pressure_fast ();
}

#define RTMEM_INTERRUPT_DELAY_SECONDS  2U
#define RTMEM_KILL_GRACE_SECONDS       30U
#define RTMEM_MIN_REQ_BYTES            ((int64_t) (4U * 1024U * 1024U))
#define RTMEM_SCAN_MAX_SESSIONS        128U
#define RTMEM_SCAN_MAX_ACTIONS         16U

typedef struct rtmem_scan_session
{
  uint64_t key;
  int64_t rank;			/* rtmem_scan_rank () */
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
} rtmem_scan_session_t;

typedef struct rtmem_scan_action
{
  int tran_index;
  uint32_t session_id;
  int64_t untunable;
  int64_t combined;
  const char *label;
} rtmem_scan_action_t;

/* No session is chosen any more. Those in the queue of kills are not killed either: they can be chosen again. */
static void
rtmem_cancel_all_aborts_locked (void)
{
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      for (rtmem_query_account_t * acc = g_rtmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  if (__atomic_load_n (&acc->abort_req, __ATOMIC_RELAXED) != RTMEM_ABORT_NONE)
	    {
	      rtmem_account_clear_abort_req (acc);
	    }
	  if ((__atomic_load_n (&acc->flags, __ATOMIC_RELAXED) & RTMEM_ACC_FLAG_KILLED) != 0U)
	    {
	      __atomic_fetch_and (&acc->flags, ~RTMEM_ACC_FLAG_KILLED, __ATOMIC_RELEASE);
	    }
	  __atomic_store_n (&acc->abort_since_sec, 0U, __ATOMIC_RELAXED);	/* a parked account changes without the lock */
	}
    }
  __atomic_store_n (&g_rtmem_marked_accounts.v, 0ULL, __ATOMIC_RELEASE);
  /* the locks of all buckets keep the scan from adding one */
  rtmem_discard_pending_kills ();
}

static inline void
rtmem_account_key (const rtmem_query_account_t * acc, int tran_index, uint8_t * out_kind, uint64_t * out_key)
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
rtmem_session_beats (const rtmem_scan_session_t * a, const rtmem_scan_session_t * b)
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

static RTMEM_NOINLINE_COLD void
rtmem_recheck_cancel_aborts_if_below_limit (bool is_scan)
{
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_rtmem_accounts[s].lock);
    }
  size_t limit = (size_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t u;
  int64_t f;
  rtmem_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  int64_t active = ((u > 0) ? u : 0) + ((t > 0) ? t : 0);
  int64_t total = active + ((f > 0) ? f : 0);
  if (limit == 0 || active <= (int64_t) limit)
    {
      if (is_scan || limit == 0)
	{
	  rtmem_cancel_all_aborts_locked ();
	}
      if (limit == 0 || total <= (int64_t) limit)
	{
	  __atomic_store_n (&g_rtmem_pressure.v, 0ULL, __ATOMIC_SEQ_CST);
	}
    }
  for (size_t s = RTMEM_STAT_STRIPES; s > 0; s--)
    {
      pthread_mutex_unlock (&g_rtmem_accounts[s - 1U].lock);
    }
}

/* What the sessions of one hash value hold in all, so that the scan ranks a session by its total and not by the account it
 * meets first. Two sessions that share an entry only rank higher than they should. */
#define RTMEM_SCAN_TOTALS              1024U

typedef struct rtmem_scan_total
{
  int64_t bytes;
  bool is_connected;
  bool is_ending;		/* a statement was asked to end, or knows that it ends, or the session is being killed */
} rtmem_scan_total_t;

static inline size_t
rtmem_scan_total_index (uint8_t kind, uint64_t key)
{
  return (size_t) (((key ^ ((uint64_t) kind << 62)) * 0x9E3779B97F4A7C15ULL) >> 54);
}

static inline bool
rtmem_account_is_call (const rtmem_query_account_t * acc, uint64_t ref_and_bound)
{
  return (ref_and_bound >> 32) > 0ULL
    && (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & RTMEM_ACC_FLAG_SESSION) == 0U;
}

/* Whether a statement knows that it ends, or was asked to and can. */
static inline bool
rtmem_account_is_ending (const rtmem_query_account_t * acc)
{
  return (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & (RTMEM_ACC_FLAG_MUST_FAIL | RTMEM_ACC_FLAG_ABORTED_SEEN)) !=
    0U || rtmem_account_is_aborted (acc);
}

static void
rtmem_scan_sum_sessions (rtmem_scan_total_t * totals)
{
  memset (totals, 0, RTMEM_SCAN_TOTALS * sizeof (rtmem_scan_total_t));
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      for (const rtmem_query_account_t * acc = g_rtmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  uint64_t rb = __atomic_load_n (&acc->ref_and_bound, __ATOMIC_SEQ_CST);
	  if ((rb & RTMEM_ACC_REF_MASK) == 0ULL)
	    {
	      continue;
	    }
	  int ti = rtmem_decode_tran (__atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE));
	  uint8_t kind;
	  uint64_t key;
	  rtmem_account_key (acc, ti, &kind, &key);
	  rtmem_scan_total_t *total = &totals[rtmem_scan_total_index (kind, key)];
	  total->bytes += (int64_t) rtmem_account_get_used_bytes (acc);
	  total->is_connected |= kind != 0U || ti >= 0;
	  total->is_ending |= (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & RTMEM_ACC_FLAG_KILLED) != 0U
	    || (rtmem_account_is_call (acc, rb) && rtmem_account_is_ending (acc));
	}
    }
}

/* The place of a session among those that want one of the scan's slots, 0 if it can not be chosen: first who is about to give
 * back, then, as in rtmem_session_beats (), who no connection holds, then the size. */
static inline int64_t
rtmem_scan_rank (const rtmem_scan_total_t * total)
{
  if (total->is_ending)
    {
      return INT64_MAX;
    }
  if (total->bytes <= RTMEM_MIN_REQ_BYTES)
    {
      return 0;
    }
  return total->bytes + (total->is_connected ? 0 : INT64_MAX / 2);
}

static RTMEM_NOINLINE_COLD void
rtmem_stage2_enforce (void)
{
  if (__atomic_exchange_n (&g_rtmem_scan_busy.v, 1ULL, __ATOMIC_ACQ_REL) != 0ULL)
    {
      return;
    }

  rtmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_rtmem_eligible_cb, __ATOMIC_ACQUIRE);
  bool kill_enabled = __atomic_load_n (&g_rtmem_session_kill_enabled, __ATOMIC_ACQUIRE);
  rtmem_scan_session_t sess[RTMEM_SCAN_MAX_SESSIONS];
  rtmem_scan_total_t totals[RTMEM_SCAN_TOTALS];
  size_t num_sess = 0U;
  rtmem_scan_action_t actions[RTMEM_SCAN_MAX_ACTIONS];
  size_t num_actions = 0U;

  /* Lock all buckets in ascending stripe order before publishing g_rtmem_pressure=1 so
   * abort cancellation cannot clear pressure inside Stage 2's Dekker window.
   * The bytes change without these locks. The total is read first and the accounts after it: megabytes that go back in
   * the microseconds between are looked for in other statements, and more may be chosen than needed. One that is chosen
   * looks at the total and at its size again before it ends. */
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_rtmem_accounts[s].lock);
    }
  size_t limit = (size_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t u;
  int64_t f;
  rtmem_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  int64_t active = ((u > 0) ? u : 0) + ((t > 0) ? t : 0);
  int64_t total = active + ((f > 0) ? f : 0);
  if (limit == 0 || active <= (int64_t) limit)
    {
      rtmem_cancel_all_aborts_locked ();
      if (limit == 0 || total <= (int64_t) limit)
	{
	  __atomic_store_n (&g_rtmem_pressure.v, 0ULL, __ATOMIC_SEQ_CST);
	}
      for (size_t s = RTMEM_STAT_STRIPES; s > 0; s--)
	{
	  pthread_mutex_unlock (&g_rtmem_accounts[s - 1U].lock);
	}
      __atomic_store_n (&g_rtmem_scan_busy.v, 0ULL, __ATOMIC_RELEASE);
      return;
    }

  /* SEQ_CST publish pairs with rtmem_account_release_or_park's SEQ_CST CAS(refcount 1->0). */
  __atomic_store_n (&g_rtmem_pressure.v, 1ULL, __ATOMIC_SEQ_CST);

  rtmem_scan_sum_sessions (totals);
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      for (rtmem_query_account_t * acc = g_rtmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  uint64_t rb = __atomic_load_n (&acc->ref_and_bound, __ATOMIC_SEQ_CST);
	  if ((rb & RTMEM_ACC_REF_MASK) == 0ULL)
	    {
	      /* Parked in a thread's spare_acc: empty and unowned. */
	      continue;
	    }
	  int ti = rtmem_decode_tran (__atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE));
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
	  rtmem_account_key (acc, ti, &kkind, &key);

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
	      int64_t rank = rtmem_scan_rank (&totals[rtmem_scan_total_index (kkind, key)]);
	      if (rank == 0)
		{
		  continue;
		}
	      if (num_sess < RTMEM_SCAN_MAX_SESSIONS)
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
	  if (rtmem_account_is_call (acc, rb))
	    {
	      sess[idx].call_bytes += au + at;
	      if (rtmem_account_is_ending (acc))
		{
		  if ((acc_flags & (RTMEM_ACC_FLAG_MUST_FAIL | RTMEM_ACC_FLAG_ABORTED_SEEN)) != 0U)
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
		MAX (sess[idx].marked_bytes, ((int64_t) (acc_flags >> RTMEM_ACC_ABORT_KIB_SHIFT)) * 1024);
	    }
	  if ((acc_flags & RTMEM_ACC_FLAG_KILLED) != 0U)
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
  size_t order[RTMEM_SCAN_MAX_SESSIONS];
  size_t num_candidates = 0U;

  for (size_t i = 0; i < num_sess; i++)
    {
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
      if (sess[i].untunable > 0 && (sess[i].untunable + sess[i].tunable) > RTMEM_MIN_REQ_BYTES)
	{
	  size_t pos = num_candidates++;
	  while (pos > 0U && rtmem_session_beats (&sess[i], &sess[order[pos - 1U]]))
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
	  rtmem_scan_session_t *sv = &sess[order[c]];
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

  uint32_t now_sec = rtmem_monotonic_sec ();
  uint32_t session_start[RTMEM_SCAN_MAX_SESSIONS];
  uint8_t kill_now[RTMEM_SCAN_MAX_SESSIONS];
  uint8_t want_interrupt[RTMEM_SCAN_MAX_SESSIONS];
  uint8_t want_mark[RTMEM_SCAN_MAX_SESSIONS];
  uint8_t logged_abort[RTMEM_SCAN_MAX_SESSIONS];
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
      if (!newly_marked && kill_enabled && elapsed >= RTMEM_KILL_GRACE_SECONDS)
	{
	  rtmem_pending_kill_t pk = { sess[i].tran_index, sess[i].session_id };
	  if (rtmem_enqueue_pending_kill (&pk))
	    {
	      kill_now[i] = 1U;
	      if (num_actions < RTMEM_SCAN_MAX_ACTIONS)
		{
		  actions[num_actions++] =
		  {
		  sess[i].tran_index, sess[i].session_id, sess[i].untunable, sess[i].untunable + sess[i].tunable,
		      "killing session"};
		}
	    }
	}
      else if (self_over || sess[i].told || sess[i].asked || elapsed >= RTMEM_INTERRUPT_DELAY_SECONDS)
	{
	  want_interrupt[i] = 1U;
	}
      else
	{
	  want_mark[i] = 1U;
	}
    }

  uint64_t marked_cnt = 0ULL;
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      for (rtmem_query_account_t * acc = g_rtmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  uint64_t rb = __atomic_load_n (&acc->ref_and_bound, __ATOMIC_SEQ_CST);
	  if ((rb & RTMEM_ACC_REF_MASK) == 0ULL)
	    {
	      continue;
	    }
	  int ti = rtmem_decode_tran (__atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE));
	  uint8_t kkind = 0U;
	  uint64_t key = 0ULL;
	  rtmem_account_key (acc, ti, &kkind, &key);

	  size_t idx = num_sess;
	  for (size_t i = 0; i < num_sess; i++)
	    {
	      if (sess[i].key_kind == kkind && sess[i].key == key)
		{
		  idx = i;
		  break;
		}
	    }
	  if (idx == num_sess && rtmem_account_is_call (acc, rb) && rtmem_account_is_ending (acc))
	    {
	      /* more statements end than the table has slots */
	      marked_cnt++;
	      continue;
	    }
	  if (idx == num_sess || (!sess[idx].selected && !sess[idx].already_killed))
	    {
	      if (__atomic_load_n (&acc->abort_req, __ATOMIC_RELAXED) != RTMEM_ABORT_NONE)
		{
		  rtmem_account_clear_abort_req (acc);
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
		  __atomic_fetch_or (&acc->flags, RTMEM_ACC_FLAG_KILLED, __ATOMIC_RELEASE);
		}
	      if (want_interrupt[idx] || sess[idx].marked_bytes == 0)
		{
		  rtmem_account_set_abort_bytes (acc, sess[idx].untunable + sess[idx].tunable);
		}
	      else if (rtmem_account_get_kib (acc) == 0)
		{
		  /* a statement that began after its session was marked */
		  rtmem_account_set_abort_bytes (acc, sess[idx].marked_bytes);
		}
	      if ((rb >> 32) > 0ULL && (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE) & RTMEM_ACC_FLAG_SESSION) == 0U)
		{
		  if (want_interrupt[idx])
		    {
		      uint32_t prev = __atomic_exchange_n (&acc->abort_req, RTMEM_ABORT_INTERRUPT, __ATOMIC_ACQ_REL);
		      if (prev != RTMEM_ABORT_INTERRUPT)
			{
			  __atomic_fetch_add (&g_rtmem_pending_aborts, 1ULL, __ATOMIC_RELEASE);
			  if (!logged_abort[idx] && !kill_now[idx] && num_actions < RTMEM_SCAN_MAX_ACTIONS)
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
		      uint32_t expected = RTMEM_ABORT_NONE;
		      (void) __atomic_compare_exchange_n (&acc->abort_req, &expected, RTMEM_ABORT_MARKED, 0,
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
	  && num_actions < RTMEM_SCAN_MAX_ACTIONS)
	{
	  logged_mark = true;
	  actions[num_actions++] =
	  {
	  sess[i].tran_index, sess[i].session_id, sess[i].untunable, sess[i].untunable + sess[i].tunable,
	      "marking session"};
	}
    }
  __atomic_store_n (&g_rtmem_marked_accounts.v, marked_cnt, __ATOMIC_RELEASE);

  for (size_t s = RTMEM_STAT_STRIPES; s > 0; s--)
    {
      pthread_mutex_unlock (&g_rtmem_accounts[s - 1U].lock);
    }
  __atomic_store_n (&g_rtmem_scan_busy.v, 0ULL, __ATOMIC_RELEASE);

  for (size_t i = 0; i < num_actions; i++)
    {
      if (er_is_initialized ())
	{
	  _er_log_debug (ARG_FILE_LINE,
			 "runtime memory hard limit exceeded (total=%lld, limit=%zu): %s "
			 "(tran_index=%d, session_id=%u, untunable=%lld, combined=%lld)\n",
			 (long long) total, limit, actions[i].label, actions[i].tran_index, actions[i].session_id,
			 (long long) actions[i].untunable, (long long) actions[i].combined);
	}
    }
}

/* From 3/4 of the limit a thread gives back free memory: before it takes more all but RTMEM_GIVE_BACK_BYTES, and when it
 * frees all. From 9/10 it is slowed when it grows. */
#define RTMEM_GIVE_BACK_FROM(limit)	((limit) / 4 * 3)
#define RTMEM_SLOW_FROM(limit)		((limit) / 10 * 9)
#define RTMEM_SLOW_MIN_LIMIT		((int64_t) 2 * 1024 * 1024 * 1024)
#define RTMEM_WATCH_MIN_BYTES		((int64_t) (100U * 1024U * 1024U))	/* a smaller statement is not held back */

/* Whether the server is over 3/4 of its limit, or would be with more_bytes of new memory. */
static bool
rtmem_is_near_limit (size_t more_bytes)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_RELAXED);
  int64_t u, f;
  if (limit == 0)
    {
      return false;
    }
  rtmem_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  return MAX (u, 0) + MAX (t, 0) + MAX (f, 0) + (int64_t) more_bytes > RTMEM_GIVE_BACK_FROM (limit);
}

/*
 * rtmem_is_growing_too_fast () - whether a watched statement grew by more than its share of the room below the limit since the
 *				  last scan, and all of them together by more than the room
 */
static bool
rtmem_is_growing_too_fast (const rtmem_query_account_t * acc)
{
  int64_t watched = (int64_t) __atomic_load_n (&g_rtmem_watched, __ATOMIC_ACQUIRE);
  int64_t before = rtmem_account_get_kib (acc) * 1024;
  if (watched == 0 || before == 0 || __atomic_load_n (&acc->abort_since_sec, __ATOMIC_RELAXED) != 0U)
    {
      return false;
    }
  int64_t room = __atomic_load_n (&g_rtmem_watch_room, __ATOMIC_RELAXED);
  int64_t used = (int64_t) rtmem_account_get_used_bytes (acc);
  if (used <= RTMEM_WATCH_MIN_BYTES || used - before <= room / watched)
    {
      return false;
    }
  int64_t grown = 0;
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_rtmem_accounts[s].lock);
      for (const rtmem_query_account_t * a = g_rtmem_accounts[s].head; a != NULL; a = a->next)
	{
	  before = rtmem_account_get_kib (a) * 1024;
	  if (before > 0 && a->abort_since_sec == 0U)
	    {
	      grown += (int64_t) rtmem_account_get_used_bytes (a) - before;
	    }
	}
      pthread_mutex_unlock (&g_rtmem_accounts[s].lock);
    }
  return grown > room;
}

/*
 * rtmem_note_growth () - write down how long the thread has to sleep for grown_bytes of new memory near the limit
 *
 * Between the mark on the largest statements and their end the others go on growing, and nothing would hold them back. The
 * thread holds a page nearly always when it takes memory, so it does not sleep here but where it has let the page go:
 * workmem_pay_growth_debt ().
 */
static void
rtmem_note_growth (rtmem_query_account_t * acc, size_t grown_bytes, int64_t total, int64_t limit)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  if (thread_p == NULL)
    {
      return;
    }
  int64_t max_bytes;
  int64_t now = session_note_rtmem_use (thread_p, (int64_t) rtmem_account_get_used_bytes (acc), &max_bytes);
  if (rtmem_is_growing_too_fast (acc))
    {
      /* until the next scan has seen it */
      thread_p->growth_waits_scan = true;
    }
  if (total <= RTMEM_SLOW_FROM (limit))
    {
      return;
    }

  /* the bytes a thread may take in a second: 1%, 0.5%, 0.1%, 0.05%, 0.025% of the limit, of a small limit as of 2 GiB: a
   * hundredth of 64 MB is less than one sort takes */
  int64_t percent = total / MAX (limit / 100, 1);
  int64_t part = (percent < 95) ? 100 : (percent < 100) ? 200 : (percent < 110) ? 1000 : (percent < 120) ? 2000 : 4000;
  double usecs = (double) grown_bytes * 1000000 / (MAX (limit, RTMEM_SLOW_MIN_LIMIT) / part);

  /* a session that may not be stopped for the limit is slowed ten times less */
  rtmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_rtmem_eligible_cb, __ATOMIC_ACQUIRE);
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
  else if (session_is_rtmem_limit_hit (thread_p))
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
rtmem_forget_growth (void)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  if (thread_p != NULL && thread_p->growth_debt_usecs != 0)
    {
      thread_p->growth_debt_usecs = 0;
    }
#endif
}

/* Whether the server is so near its limit that a thread is slowed when it grows. */
bool
rtmem_is_growth_slowed (void)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  if (limit == 0)
    {
      return false;
    }
  int64_t u, f;
  rtmem_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  return MAX (u, 0) + MAX (t, 0) + MAX (f, 0) > RTMEM_SLOW_FROM (limit);
}

/* What the session of an account holds: its statements, one inside another too, and what it keeps itself. */
static int64_t
rtmem_account_session_bytes (const rtmem_query_account_t * acc)
{
  uint8_t kind, k;
  uint64_t key, x;
  rtmem_account_key (acc, rtmem_decode_tran (__atomic_load_n (&acc->tran_tag, __ATOMIC_ACQUIRE)), &kind, &key);
  int64_t sum = 0;
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_rtmem_accounts[s].lock);
      for (const rtmem_query_account_t * a = g_rtmem_accounts[s].head; a != NULL; a = a->next)
	{
	  if ((__atomic_load_n (&a->ref_and_bound, __ATOMIC_ACQUIRE) & RTMEM_ACC_REF_MASK) == 0ULL)
	    {
	      continue;
	    }
	  rtmem_account_key (a, rtmem_decode_tran (__atomic_load_n (&a->tran_tag, __ATOMIC_ACQUIRE)), &k, &x);
	  if (k == kind && x == key)
	    {
	      sum += (int64_t) rtmem_account_get_used_bytes (a);
	    }
	}
      pthread_mutex_unlock (&g_rtmem_accounts[s].lock);
    }
  return sum;
}

/* Whether a chosen statement must end now: the server is still over its limit, and the session holds no less than when it was
 * chosen. A session that has given back is no longer asked to end, or each of its interrupt checks would look at all accounts:
 * the next scan measures it anew, and so does its own growth before that. */
static bool
rtmem_account_must_end (rtmem_query_account_t * acc)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  if (limit == 0 || MAX (rtmem_sum_untunable (), 0) + MAX (t, 0) <= limit)
    {
      return false;
    }
  if ((rtmem_account_session_bytes (acc) + 1023) / 1024 >= rtmem_account_get_kib (acc))
    {
      return true;
    }
  /* Without the lock of the bucket. A request is published by the exchange of abort_req (ACQ_REL), after its size (RELEASE in
   * flags); who saw it (ACQUIRE) compared with that size or a newer one. A newer request that comes after the comparison is
   * taken back too: abort_since_sec stays, so the next scan asks again. */
  rtmem_account_clear_abort_req (acc);
  return false;
}

/* The statement of this account ends at its next check, or at once if it asks for a large block. */
static void
rtmem_account_request_end (rtmem_query_account_t * acc, int64_t session_bytes, int64_t total, int64_t limit)
{
  uint32_t active = __atomic_load_n (&acc->active, __ATOMIC_ACQUIRE);
  if (active == 0U)
    {
      return;			/* its query has ended: a worker is the last to use it */
    }
  rtmem_accounts_line *bucket = &g_rtmem_accounts[active - 1U];
  pthread_mutex_lock (&bucket->lock);
  if (__atomic_load_n (&acc->active, __ATOMIC_ACQUIRE) == 0U)
    {
      /* taken off the list meanwhile: no scan would take back what is set here */
      pthread_mutex_unlock (&bucket->lock);
      return;
    }
  if (acc->abort_since_sec == 0U)
    {
      __atomic_store_n (&acc->abort_since_sec, rtmem_monotonic_sec (), __ATOMIC_RELAXED);
      __atomic_fetch_add (&g_rtmem_marked_accounts.v, 1ULL, __ATOMIC_RELEASE);
    }
  rtmem_account_set_abort_bytes (acc, session_bytes);
  bool is_new = __atomic_exchange_n (&acc->abort_req, RTMEM_ABORT_INTERRUPT, __ATOMIC_ACQ_REL) != RTMEM_ABORT_INTERRUPT;
  if (is_new)
    {
      __atomic_fetch_add (&g_rtmem_pending_aborts, 1ULL, __ATOMIC_RELEASE);
    }
  pthread_mutex_unlock (&bucket->lock);
  if (is_new && er_is_initialized ())
    {
      _er_log_debug (ARG_FILE_LINE,
		     "runtime memory hard limit exceeded (total=%lld, limit=%lld): aborting query, which "
		     "asked for more (tran_index=%d, session_id=%u, session=%lld)\n", (long long) total,
		     (long long) limit, rtmem_decode_tran (acc->tran_tag), acc->session_id, (long long) session_bytes);
    }
}

/* Whether the memory just taken for this account must go back and the statement end with an error here. A rollback and work
 * that may not be interrupted get their memory. Every heap asks only for a block with an extent of its own, over about 1 MB:
 * a small one is used by many that cannot go without it (cubmem::no_refusal), and the next interrupt check is near. */
bool
rtmem_must_refuse (rtmem_query_account_t * acc)
{
  if (__builtin_expect (!rtmem_account_is_aborted (acc), 1))
    {
      return false;
    }
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  if (thread_p == NULL || !thread_p->check_interrupt || !logtb_is_current_active (thread_p)
      || !rtmem_account_must_end (acc))
    {
      return false;
    }
  __atomic_fetch_or (&acc->flags, RTMEM_ACC_FLAG_MUST_FAIL, __ATOMIC_RELEASE);
  session_set_rtmem_limit_hit (thread_p);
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
 * rtmem_check_growth () - look at the limit after caller_acc took grown_bytes more (0: only look)
 *   new_bytes(in): how much of it the thread did not have free itself; near the limit it sleeps for these
 */
void
rtmem_check_growth (rtmem_query_account_t * caller_acc, size_t grown_bytes, size_t new_bytes)
{
  size_t limit = (size_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  if (__builtin_expect (limit == 0, 1))
    {
      return;
    }

  int64_t u;
  int64_t f;
  rtmem_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  int64_t active = ((u > 0) ? u : 0) + ((t > 0) ? t : 0);
  int64_t freeable = (f > 0) ? f : 0;
  int64_t total = active + freeable;

  if (new_bytes > 0 && caller_acc != NULL)
    {
      rtmem_note_growth (caller_acc, new_bytes, total, (int64_t) limit);
    }

  if (__builtin_expect (total <= (int64_t) limit, 1))
    {
      if (__builtin_expect (rtmem_under_pressure_fast (), 0))
	{
	  rtmem_recheck_cancel_aborts_if_below_limit (false);
	}
      return;
    }

  /* Stage 1: trigger global freeable drain before considering any abort. */
  if (freeable > 0 && !rtmem_under_pressure_fast ())
    {
      rtmem_set_pressure_mode (true);
      if (__atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_SEQ_CST) == 0ULL)
	{
	  rtmem_recheck_cancel_aborts_if_below_limit (false);
	  return;
	}
      __atomic_fetch_add (&g_rtmem_reclaim_epoch.v, 1ULL, __ATOMIC_ACQ_REL);
      rtmem_pressure_cb_t cb = __atomic_load_n (&g_rtmem_pressure_cb, __ATOMIC_ACQUIRE);
      if (cb != NULL)
	{
	  cb ();
	}
    }

  /* The free memory that idle threads keep comes back when they wake: only what is in use counts here. Which statements are
   * to end is chosen by the scan alone, once a second: a server that goes over its limit for a moment ends none. Here only a
   * session that is over the limit by itself ends, and one already chosen that asks for more without having given back. */
  if (active <= (int64_t) limit || grown_bytes == 0 || caller_acc == NULL || rtmem_account_is_aborted (caller_acc))
    {
      return;
    }
  bool is_chosen = __atomic_load_n (&caller_acc->abort_since_sec, __ATOMIC_RELAXED) != 0U;
  int64_t session_bytes = rtmem_account_session_bytes (caller_acc);
  if (session_bytes > (int64_t) limit)
    {
      rtmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_rtmem_eligible_cb, __ATOMIC_ACQUIRE);
      is_chosen = eligible_cb == NULL || eligible_cb (rtmem_decode_tran (caller_acc->tran_tag), caller_acc->session_id);
    }
  else if (is_chosen)
    {
      is_chosen = rtmem_account_must_end (caller_acc);
    }
  if (is_chosen)
    {
      rtmem_account_request_end (caller_acc, session_bytes, total, (int64_t) limit);
    }
}

/* Whether growth_bytes that a session asks for itself must be refused: with them it is over the limit alone, and the limit
 * may end the statements of its client (as in rtmem_check_growth ()), or it was chosen
 * and holds as much as it did then. They count as the block that rtmem_must_refuse () looks at does, which is taken already. */
bool
rtmem_session_account_is_chosen (rtmem_query_account_t * acc, int64_t growth_bytes)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  if (acc == NULL || limit == 0 || MAX (rtmem_sum_untunable (), 0) + MAX (t, 0) + growth_bytes <= limit)
    {
      return false;
    }
  int64_t session_bytes = rtmem_account_session_bytes (acc) + growth_bytes;
  if (session_bytes > limit)
    {
      rtmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_rtmem_eligible_cb, __ATOMIC_ACQUIRE);
      return eligible_cb == NULL || eligible_cb (rtmem_decode_tran (acc->tran_tag), acc->session_id);
    }
  return __atomic_load_n (&acc->abort_since_sec, __ATOMIC_RELAXED) != 0U
    && (session_bytes + 1023) / 1024 >= rtmem_account_get_kib (acc);
}

void
rtmem_check_pressure_hook (void)
{
  rtmem_check_growth (NULL, 0, 0);
}

/*
 * rtmem_scan_watch () - between half the limit and the limit, note what the large statements hold, so that one that would
 *			 bring the server over the limit before the next scan is held back: rtmem_is_growing_too_fast ()
 */
static void
rtmem_scan_watch (int64_t total, int64_t limit)
{
  uint64_t watched = 0;
  rtmem_tran_eligible_cb_t eligible_cb = __atomic_load_n (&g_rtmem_eligible_cb, __ATOMIC_ACQUIRE);
  bool is_on = limit > 0 && total > limit / 2 && total <= limit;
  if (!is_on && __atomic_load_n (&g_rtmem_watched, __ATOMIC_RELAXED) == 0ULL)
    {
      return;
    }
  for (size_t s = 0; s < RTMEM_STAT_STRIPES; s++)
    {
      pthread_mutex_lock (&g_rtmem_accounts[s].lock);
      for (rtmem_query_account_t * acc = g_rtmem_accounts[s].head; acc != NULL; acc = acc->next)
	{
	  if (__atomic_load_n (&acc->abort_since_sec, __ATOMIC_RELAXED) != 0U
	      || (__atomic_load_n (&acc->flags, __ATOMIC_ACQUIRE)
		  & (RTMEM_ACC_FLAG_MUST_FAIL | RTMEM_ACC_FLAG_ABORTED_SEEN)) != 0U)
	    {
	      /* it was chosen: the size is what it held then, for rtmem_account_must_end () and for its error */
	      continue;
	    }
	  int64_t used = 0;
	  if (is_on && (__atomic_load_n (&acc->ref_and_bound, __ATOMIC_ACQUIRE) & RTMEM_ACC_REF_MASK) != 0ULL)
	    {
	      used = (int64_t) rtmem_account_get_used_bytes (acc);
	      if (used <= RTMEM_MIN_REQ_BYTES
		  || (eligible_cb != NULL && !eligible_cb (rtmem_decode_tran (acc->tran_tag), acc->session_id)))
		{
		  used = 0;
		}
	    }
	  rtmem_account_set_kib (acc, used / 1024);
	  watched += (used > 0) ? 1 : 0;
	}
      pthread_mutex_unlock (&g_rtmem_accounts[s].lock);
    }
  __atomic_store_n (&g_rtmem_watch_room, limit - total, __ATOMIC_RELAXED);
  __atomic_store_n (&g_rtmem_watched, watched, __ATOMIC_RELEASE);
}

/*
 * rtmem_periodic_check () - the scan, once a second: the only place that chooses the statements to end and that takes the
 *			     choice back
 */
void
rtmem_periodic_check (void)
{
  int64_t limit = (int64_t) __atomic_load_n (&g_rtmem_limit_bytes.v, __ATOMIC_ACQUIRE);
  if (limit > 0)
    {
      rtmem_check_pressure_hook ();
    }
  int64_t u, f;
  rtmem_sum_stats (&u, &f);
  int64_t t = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  int64_t active = MAX (u, 0) + MAX (t, 0);
  if (limit > 0 && active > limit)
    {
      rtmem_stage2_enforce ();
    }
  else if (rtmem_under_pressure_fast () || __atomic_load_n (&g_rtmem_pending_aborts, __ATOMIC_ACQUIRE) > 0
	   || __atomic_load_n (&g_rtmem_marked_accounts.v, __ATOMIC_ACQUIRE) > 0
	   || (limit == 0 && __atomic_load_n (&g_rtmem_kill_queue.count, __ATOMIC_ACQUIRE) > 0ULL))
    {
      rtmem_recheck_cancel_aborts_if_below_limit (true);
    }
  rtmem_scan_watch (active + MAX (f, 0), limit);
}

void
rtmem_heap_bind_account (UINTPTR heap_id, rtmem_query_account_t * account)
{
  if (heap_id <= RTMEM_SYS_MALLOC_ID || (heap_id & RTMEM_QCTX_TAG_BIT) != 0)
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  rtmem_query_account_t *old = heap->account;
  if (old == account)
    {
      return;
    }
  if (heap->untunable_bytes > 0)
    {
      rtmem_account_add_untunable (old, -((int64_t) heap->untunable_bytes));
      rtmem_account_add_untunable (account, (int64_t) heap->untunable_bytes);
    }
  rtmem_account_bind_ref (account);
  heap->account = account;
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  if (thread_p != NULL)
    {
      thread_p->growth_debt_usecs = 0;	/* the next statement does not sleep for this one */
      thread_p->growth_waits_scan = false;
    }
#endif
  rtmem_account_unbind_unref (old);
}

rtmem_query_account_t *
rtmem_heap_get_account (UINTPTR heap_id)
{
  if (heap_id <= RTMEM_SYS_MALLOC_ID || rtmem_is_arena_heap_id (heap_id))
    {
      return NULL;
    }
  if (rtmem_is_qctx_heap_id (heap_id))
    {
      return rtmem_heap_id_to_qctx (heap_id)->account;
    }
  return ((rtmem_heap_t *) heap_id)->account;
}

#else /* CS_MODE */
static inline uint64_t
rtmem_get_reclaim_epoch (void)
{
  return 0;
}

static inline bool
rtmem_under_pressure_fast (void)
{
  return false;
}

static inline size_t
rtmem_limit_fast (void)
{
  return 0;
}

static inline bool
rtmem_is_near_limit (size_t)
{
  return false;
}

static inline bool
rtmem_must_refuse (rtmem_query_account_t *)
{
  return false;
}

static inline void
rtmem_set_limit_error (const char *, int, size_t)
{
}

static inline void
rtmem_check_growth_fast (rtmem_query_account_t *, size_t)
{
}

static inline void
rtmem_check_pressure_fast (void)
{
}

static inline void
rtmem_forget_growth (void)
{
}

static inline size_t
rtmem_heap_stripe (const rtmem_heap_t *)
{
  return 0;
}

static inline void
rtmem_add_untunable_ex (rtmem_query_account_t *, int64_t, size_t, bool)
{
}

static inline void
rtmem_add_untunable (rtmem_query_account_t *, int64_t, size_t)
{
}

static inline void
rtmem_add_qctx (int64_t, size_t)
{
}

static inline void
rtmem_add_workbuf (int64_t, size_t)
{
}

static inline void
rtmem_add_freeable (int64_t, size_t)
{
}

static inline void
rtmem_account_unlink_and_free_parked (rtmem_query_account_t *)
{
}

static inline void
rtmem_heap_bind_account (UINTPTR, rtmem_query_account_t *)
{
}
#endif /* CS_MODE */

/* ==========================================================================
 * Segregated Freelist (Sentinel Circular Bins + Designated Remainder Slot)
 * ========================================================================== */

/* The first bin of more than one size: its chunks are larger than 272 bytes. */
#define RTMEM_DV_BIN			16U

static inline uint32_t
rtmem_size_to_bin (size_t chunk_size)
{
  if (chunk_size <= 272U)
    {
      return (uint32_t) ((chunk_size - RTMEM_MIN_CHUNK_BYTES) >> 4);
    }
  unsigned int lz = (unsigned int) __builtin_clzll ((unsigned long long) chunk_size);
  unsigned int msb = 63U - lz;
  uint32_t bin = 16U + (msb - 8U);
  assert (bin < RTMEM_NUM_BINS);
  return bin;
}

static inline rtmem_free_node_t *
rtmem_chunk_fnode (rtmem_chunk_hdr_t * hdr)
{
  return (rtmem_free_node_t *) (hdr + 1);
}

static inline rtmem_remote_node_t *
rtmem_chunk_rnode (rtmem_chunk_hdr_t * hdr)
{
  return (rtmem_remote_node_t *) (hdr + 1);
}

static inline void
rtmem_fl_init (rtmem_freelist_t * fl)
{
  fl->nonempty_mask = 0;
  fl->dv = NULL;
  for (uint32_t b = 0; b < RTMEM_NUM_BINS; b++)
    {
      fl->bins[b].prev = fl->bins[b].next = &fl->bins[b];
    }
}

static inline void
rtmem_fl_reset (rtmem_freelist_t * fl)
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
rtmem_fl_insert (rtmem_freelist_t * fl, rtmem_chunk_hdr_t * hdr)
{
  size_t sz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  uint32_t bin = rtmem_size_to_bin (sz);
  rtmem_free_node_t *head = &fl->bins[bin];
  rtmem_free_node_t *fn = rtmem_chunk_fnode (hdr);
  fn->prev = head;
  fn->next = head->next;
  head->next->prev = fn;
  head->next = fn;
  fl->nonempty_mask |= (1U << bin);
}

static inline void
rtmem_fl_remove (rtmem_chunk_hdr_t * hdr)
{
  rtmem_free_node_t *fn = rtmem_chunk_fnode (hdr);
  fn->prev->next = fn->next;
  fn->next->prev = fn->prev;
}

#if !defined (NDEBUG)
/*
 * rtmem_fl_verify () - every bin with a chunk is marked in nonempty_mask, and every chunk lies in the bin of its size
 *
 * Note: The mark of an empty bin may stay; one that is missing would hide the chunks of the bin.
 */
static void
rtmem_fl_verify (const rtmem_freelist_t * fl)
{
  for (uint32_t b = 0; b < RTMEM_NUM_BINS; b++)
    {
      const rtmem_free_node_t *head = &fl->bins[b];
      assert (head->next == head || (fl->nonempty_mask & (1U << b)) != 0);
      for (const rtmem_free_node_t * fn = head->next; fn != head; fn = fn->next)
	{
	  const rtmem_chunk_hdr_t *hdr = ((const rtmem_chunk_hdr_t *) fn) - 1;
	  size_t sz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
	  assert (hdr != fl->dv && (hdr->size_and_flags & RTMEM_FLAG_IN_USE) == 0 && rtmem_size_to_bin (sz) == b);
	  assert (((const rtmem_chunk_hdr_t *) ((const char *) hdr + sz))->prev_size == sz && fn->next->prev == fn);
	}
    }
}

#define RTMEM_FL_VERIFY(fl)		rtmem_fl_verify (fl)
#else
#define RTMEM_FL_VERIFY(fl)
#endif

/*
 * rtmem_fl_pop_fit () - take a free chunk of at least req_chunk_size bytes out of the bins, NULL when there is none
 *   first_bin(in): a chunk of this bin or a higher one goes before a smaller one that fits too
 *
 * Note: A caller that keeps what is left of the chunk as dv, which the next requests are cut from and their frees merge
 *       with, passes RTMEM_DV_BIN: what is left of a smaller one is used up by the next request, and the requests after
 *       it would search the bins again and again. A higher bin would break the chunks that larger requests need.
 */
static inline rtmem_chunk_hdr_t *
rtmem_fl_pop_fit (rtmem_freelist_t * fl, size_t req_chunk_size, uint32_t first_bin)
{
  uint32_t bin = rtmem_size_to_bin (req_chunk_size);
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
      rtmem_free_node_t *head = &fl->bins[b];
      rtmem_free_node_t *cur = head->next;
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
	      rtmem_chunk_hdr_t *c = ((rtmem_chunk_hdr_t *) cur) - 1;
	      if ((size_t) (c->size_and_flags & RTMEM_SIZE_MASK) >= req_chunk_size)
		{
		  rtmem_fl_remove (c);
		  return c;
		}
	      cur = cur->next;
	      scanned++;
	    }
	  first = false;
	  bin = b + 1U;
	  if (bin >= RTMEM_NUM_BINS)
	    {
	      return NULL;
	    }
	  continue;
	}
      rtmem_chunk_hdr_t *best = ((rtmem_chunk_hdr_t *) cur) - 1;
      rtmem_fl_remove (best);
      return best;
    }
}

static inline void
rtmem_extent_init_chunks (rtmem_freelist_t * fl, void *base, size_t size)
{
  assert (size >= RTMEM_GRANULE_SIZE);
  size_t usable = size - sizeof (rtmem_chunk_hdr_t);	/* leave trailing 16B sentinel */
  rtmem_chunk_hdr_t *first = (rtmem_chunk_hdr_t *) base;
  first->prev_size = 0;
  first->size_and_flags = (uint64_t) usable;	/* free */

  rtmem_chunk_hdr_t *sentinel = (rtmem_chunk_hdr_t *) ((char *) base + usable);
  sentinel->prev_size = (uint64_t) usable;
  sentinel->size_and_flags = RTMEM_FLAG_IN_USE | RTMEM_FLAG_SENTINEL;

  if (fl->dv == NULL)
    {
      fl->dv = first;
    }
  else
    {
      rtmem_fl_insert (fl, first);
    }
}

static inline void
rtmem_fl_reinsert_extent (rtmem_freelist_t * fl, void *base)
{
  rtmem_chunk_hdr_t *first = (rtmem_chunk_hdr_t *) base;
  if (fl->dv == NULL)
    {
      fl->dv = first;
    }
  else
    {
      rtmem_fl_insert (fl, first);
    }
}

static inline rtmem_chunk_hdr_t *
rtmem_fl_alloc (rtmem_freelist_t * fl, size_t req, size_t * taken)
{
  rtmem_chunk_hdr_t *dv = fl->dv;
  if (dv != NULL)
    {
      size_t dsz = (size_t) (dv->size_and_flags & RTMEM_SIZE_MASK);
      if (dsz >= req)
	{
	  size_t rem = dsz - req;
	  if (rem >= RTMEM_MIN_CHUNK_BYTES)
	    {
	      rtmem_chunk_hdr_t *nd = (rtmem_chunk_hdr_t *) ((char *) dv + req);
	      nd->prev_size = (uint64_t) req;
	      nd->size_and_flags = (uint64_t) rem;
	      ((rtmem_chunk_hdr_t *) ((char *) nd + rem))->prev_size = (uint64_t) rem;
	      dv->size_and_flags = (uint64_t) req | RTMEM_FLAG_IN_USE;
	      fl->dv = nd;
	      *taken = req;
	    }
	  else
	    {
	      dv->size_and_flags = (uint64_t) dsz | RTMEM_FLAG_IN_USE;
	      fl->dv = NULL;
	      *taken = dsz;
	    }
	  return dv;
	}
    }

  rtmem_chunk_hdr_t *hdr = rtmem_fl_pop_fit (fl, req, RTMEM_DV_BIN);
  if (hdr == NULL)
    {
      return NULL;
    }
  size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  size_t rem = csz - req;
  if (rem >= RTMEM_MIN_CHUNK_BYTES)
    {
      rtmem_chunk_hdr_t *split = (rtmem_chunk_hdr_t *) ((char *) hdr + req);
      hdr->size_and_flags = (uint64_t) req | RTMEM_FLAG_IN_USE;
      split->prev_size = (uint64_t) req;
      split->size_and_flags = (uint64_t) rem;
      ((rtmem_chunk_hdr_t *) ((char *) split + rem))->prev_size = (uint64_t) rem;
      if (fl->dv != NULL)
	{
	  rtmem_fl_insert (fl, fl->dv);
	}
      fl->dv = split;
      *taken = req;
    }
  else
    {
      hdr->size_and_flags = (uint64_t) csz | RTMEM_FLAG_IN_USE;
      *taken = csz;
    }
  return hdr;
}

/*
 * rtmem_fl_alloc_reuse () - rtmem_fl_alloc () for a long-lived heap: a freed chunk goes before dv
 *
 * Note: Such a heap replaces its objects over and over. Cut from dv first, the new ones would use up memory that was never
 *       touched while the chunks of the old ones pile up in the bins. The end of the request does away with that elsewhere.
 */
static inline rtmem_chunk_hdr_t *
rtmem_fl_alloc_reuse (rtmem_freelist_t * fl, size_t req, size_t * taken)
{
  rtmem_chunk_hdr_t *hdr = (fl->nonempty_mask != 0) ? rtmem_fl_pop_fit (fl, req, 0) : NULL;
  if (hdr == NULL)
    {
      return rtmem_fl_alloc (fl, req, taken);
    }
  size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  size_t rem = csz - req;
  if (rem >= RTMEM_MIN_CHUNK_BYTES)
    {
      rtmem_chunk_hdr_t *split = (rtmem_chunk_hdr_t *) ((char *) hdr + req);
      split->prev_size = (uint64_t) req;
      split->size_and_flags = (uint64_t) rem;
      ((rtmem_chunk_hdr_t *) ((char *) split + rem))->prev_size = (uint64_t) rem;
      rtmem_fl_insert (fl, split);
      csz = req;
    }
  hdr->size_and_flags = (uint64_t) csz | RTMEM_FLAG_IN_USE;
  *taken = csz;
  return hdr;
}

/*
 * Coalesce chunk into fl; returns true if the entire extent is now empty
 * (detected purely from boundary tags: prev_size == 0 and next is sentinel).
 * When returning true, the coalesced chunk is NOT inserted into fl or dv.
 */
static inline bool
rtmem_chunk_release (rtmem_freelist_t * fl, rtmem_chunk_hdr_t * hdr)
{
  assert ((hdr->size_and_flags & RTMEM_FLAG_IN_USE) != 0);
  size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  assert (csz >= RTMEM_MIN_CHUNK_BYTES);

#if !defined (NDEBUG)
  if (csz > sizeof (rtmem_chunk_hdr_t) + sizeof (rtmem_free_node_t))
    {
      memset ((char *) (hdr + 1) + sizeof (rtmem_free_node_t), RTMEM_POISON_BYTE,
	      csz - sizeof (rtmem_chunk_hdr_t) - sizeof (rtmem_free_node_t));
    }
#endif

  rtmem_chunk_hdr_t *next = (rtmem_chunk_hdr_t *) ((char *) hdr + csz);
  bool is_dv = false;
  /* a neighbor in use may be marked RTMEM_FLAG_REMOTE by the thread that frees it now */
  if ((__atomic_load_n (&next->size_and_flags, __ATOMIC_RELAXED) & RTMEM_FLAG_IN_USE) == 0)
    {
      size_t nsz = (size_t) (next->size_and_flags & RTMEM_SIZE_MASK);
      if (next == fl->dv)
	{
	  is_dv = true;
	}
      else
	{
	  rtmem_fl_remove (next);
	}
      csz += nsz;
      next = (rtmem_chunk_hdr_t *) ((char *) hdr + csz);
    }

  if (hdr->prev_size > 0)
    {
      rtmem_chunk_hdr_t *prev = (rtmem_chunk_hdr_t *) ((char *) hdr - hdr->prev_size);
      if ((__atomic_load_n (&prev->size_and_flags, __ATOMIC_RELAXED) & RTMEM_FLAG_IN_USE) == 0)
	{
	  size_t psz = (size_t) (prev->size_and_flags & RTMEM_SIZE_MASK);
	  if (prev == fl->dv)
	    {
	      is_dv = true;
	    }
	  else
	    {
	      rtmem_fl_remove (prev);
	    }
	  hdr = prev;
	  csz += psz;
	}
    }

  hdr->size_and_flags = (uint64_t) csz;	/* IN_USE = 0 */
  next->prev_size = (uint64_t) csz;

  if (hdr->prev_size == 0 && (next->size_and_flags & RTMEM_FLAG_SENTINEL) != 0)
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
      rtmem_fl_insert (fl, hdr);
    }
  return false;
}

/* ==========================================================================
 * Segment & Extent Lifecycle Helpers
 * ========================================================================== */

static void rtmem_qctx_drop_warm_inline_shard (rtmem_query_ctx_t * qctx, rtmem_heap_t * cur_heap);

static void
rtmem_heap_drop_spare_caches (rtmem_heap_t * heap)
{
  if (heap == NULL)
    {
      return;
    }
  if (heap->spare_qctx != NULL)
    {
      rtmem_qctx_drop_warm_inline_shard (heap->spare_qctx, heap);
      free (heap->spare_qctx);
      heap->spare_qctx = NULL;
    }
  if (heap->spare_acc != NULL)
    {
      rtmem_account_unlink_and_free_parked (heap->spare_acc);
      heap->spare_acc = NULL;
    }
  while (heap->spare_meta != NULL)
    {
      rtmem_extent_meta_t *m = heap->spare_meta;
      heap->spare_meta = m->next;
      free (m);
    }
  heap->spare_meta_cnt = 0;
}

static inline rtmem_extent_meta_t *
rtmem_meta_alloc (rtmem_heap_t * cache_heap)
{
  if (cache_heap != NULL && cache_heap->spare_meta != NULL)
    {
      rtmem_extent_meta_t *m = cache_heap->spare_meta;
      cache_heap->spare_meta = m->next;
      cache_heap->spare_meta_cnt--;
      memset (m, 0, sizeof (rtmem_extent_meta_t));
      return m;
    }
  return (rtmem_extent_meta_t *) calloc (1, sizeof (rtmem_extent_meta_t));
}

static inline void
rtmem_meta_free (rtmem_heap_t * cache_heap, rtmem_extent_meta_t * meta)
{
  if (cache_heap != NULL && cache_heap->spare_meta_cnt < 4U)
    {
      meta->next = cache_heap->spare_meta;
      cache_heap->spare_meta = meta;
      cache_heap->spare_meta_cnt++;
      return;
    }
  free (meta);
}

static void
rtmem_heap_drop_spare_seg (rtmem_heap_t * heap)
{
  if (heap == NULL || heap->spare_seg == NULL)
    {
      return;
    }
  while (heap->spare_seg != NULL)
    {
      rtmem_segment_t *seg = heap->spare_seg;
      heap->spare_seg = seg->next;
      if (seg->free_resident_granules > 0)
	{
	  size_t rbytes = (size_t) seg->free_resident_granules << RTMEM_GRANULE_SHIFT;
	  rtmem_add_freeable (-((int64_t) rbytes), (size_t) heap->stripe);
	}
      rtmem_side_table_clear_range (seg->base, seg->size);
      rtmem_os_munmap (seg->raw_base, seg->raw_size);
      free (seg);
    }
  heap->spare_seg_epoch = 0;
  heap->spare_seg_cnt = 0;
}

static rtmem_segment_t *
rtmem_seg_create (size_t seg_bytes, rtmem_segment_t ** list_head, size_t * freeable_bytes_p, rtmem_heap_t * cache_heap)
{
  seg_bytes = rtmem_align_up (seg_bytes, RTMEM_GRANULE_SIZE);

  if (cache_heap != NULL && cache_heap->spare_seg != NULL && seg_bytes <= RTMEM_MIN_SEG_BYTES)
    {
      if (!rtmem_under_pressure_fast () && cache_heap->spare_seg_epoch == rtmem_get_reclaim_epoch ())
	{
	  rtmem_segment_t *seg = cache_heap->spare_seg;
	  cache_heap->spare_seg = seg->next;
	  cache_heap->spare_seg_cnt--;
	  seg->prev = NULL;
	  seg->next = *list_head;
	  if (*list_head != NULL)
	    {
	      (*list_head)->prev = seg;
	    }
	  *list_head = seg;
	  if (seg->free_resident_granules > 0)
	    {
	      *freeable_bytes_p += (size_t) seg->free_resident_granules << RTMEM_GRANULE_SHIFT;
	    }
	  return seg;
	}
      rtmem_heap_drop_spare_seg (cache_heap);
    }

  uint32_t ngran = (uint32_t) (seg_bytes >> RTMEM_GRANULE_SHIFT);
  void *raw_base = NULL;
  size_t raw_size = 0;
  void *base = rtmem_os_mmap_aligned (seg_bytes, &raw_base, &raw_size);
  if (base == NULL)
    {
      return NULL;
    }

  rtmem_segment_t *seg = (rtmem_segment_t *) malloc (sizeof (rtmem_segment_t) + ngran);
  if (seg == NULL)
    {
      rtmem_os_munmap (raw_base, raw_size);
      return NULL;
    }

  seg->base = base;
  seg->raw_base = raw_base;
  seg->size = seg_bytes;
  seg->raw_size = raw_size;
  seg->total_granules = ngran;
  seg->used_granules = 0;
  seg->free_resident_granules = 0;
  memset (seg->granule_state, RTMEM_GRAN_DECOMMITTED, ngran);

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
rtmem_seg_destroy (rtmem_segment_t * seg, rtmem_segment_t ** list_head, size_t * freeable_bytes_p, size_t stripe)
{
  if (seg->free_resident_granules > 0)
    {
      size_t rbytes = (size_t) seg->free_resident_granules << RTMEM_GRANULE_SHIFT;
      assert (*freeable_bytes_p >= rbytes);
      *freeable_bytes_p -= rbytes;
      rtmem_add_freeable (-((int64_t) rbytes), stripe);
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
  rtmem_side_table_clear_range (seg->base, seg->size);
  rtmem_os_munmap (seg->raw_base, seg->raw_size);
  free (seg);
}

/*
 * rtmem_seg_decommit_runs () - give free granules of a segment back to the OS until the owner keeps about target_cap
 *
 * Of a run that is longer than what is to go back only the end goes: the next extent is taken from the front. No piece
 * is smaller than RTMEM_DECOMMIT_MIN_GRAN, so up to that much more than asked for may go. force_all: all of them.
 */
static void
rtmem_seg_decommit_runs (rtmem_segment_t * seg, size_t * freeable_bytes_p, size_t target_cap, bool force_all,
			 size_t stripe)
{
  uint32_t min_run = force_all ? 1U : RTMEM_DECOMMIT_MIN_GRAN;
  uint32_t end = seg->total_granules;
  while (seg->free_resident_granules > 0 && end > 0 && (force_all || *freeable_bytes_p > target_cap))
    {
      if (seg->granule_state[end - 1U] != RTMEM_GRAN_FREE_RESIDENT)
	{
	  end--;
	  continue;
	}
      uint32_t start = end;
      while (start > 0 && seg->granule_state[start - 1U] == RTMEM_GRAN_FREE_RESIDENT)
	{
	  start--;
	}
      uint32_t run_len = end - start;
      if (!force_all)
	{
	  size_t excess = rtmem_align_up (*freeable_bytes_p - target_cap, RTMEM_GRANULE_SIZE) >> RTMEM_GRANULE_SHIFT;
	  run_len = (uint32_t) MIN ((size_t) run_len, MAX (excess, (size_t) min_run));
	}
      if (run_len >= min_run)
	{
	  uint32_t off = end - run_len;
	  size_t bytes = (size_t) run_len << RTMEM_GRANULE_SHIFT;
	  rtmem_os_decommit ((char *) seg->base + ((size_t) off << RTMEM_GRANULE_SHIFT), bytes);
	  memset (&seg->granule_state[off], RTMEM_GRAN_DECOMMITTED, run_len);
	  seg->free_resident_granules -= run_len;
	  assert (*freeable_bytes_p >= bytes);
	  *freeable_bytes_p -= bytes;
	  rtmem_add_freeable (-((int64_t) bytes), stripe);
	}
      end = start;
    }
}

/*
 * rtmem_trim_segments () - give free memory back to the OS until the owner keeps about cap (force_all: keep nothing)
 *
 * An unused segment goes as a whole, unless that takes more than RTMEM_DECOMMIT_MIN_GRAN granules too much: then it
 * stays and its end is given back. One without memory costs only its address range, and goes too.
 */
static void
rtmem_trim_segments (rtmem_segment_t ** seg_head, size_t * freeable_bytes_p, size_t cap, bool force_all, size_t stripe)
{
  rtmem_segment_t *seg = *seg_head;
  while (seg != NULL && (force_all || *freeable_bytes_p > cap))
    {
      rtmem_segment_t *next = seg->next;
      if (seg->used_granules == 0
	  && (force_all || ((size_t) seg->free_resident_granules << RTMEM_GRANULE_SHIFT)
	      <= *freeable_bytes_p - cap + ((size_t) RTMEM_DECOMMIT_MIN_GRAN << RTMEM_GRANULE_SHIFT)))
	{
	  rtmem_seg_destroy (seg, seg_head, freeable_bytes_p, stripe);
	}
      else
	{
	  rtmem_seg_decommit_runs (seg, freeable_bytes_p, cap, force_all, stripe);
	}
      seg = next;
    }
}

/*
 * rtmem_trim_after_free () - give back what an owner has free over cap; near the limit all, when it is over 1 MiB
 */
static inline void
rtmem_trim_after_free (rtmem_segment_t ** seg_head, size_t * freeable_bytes_p, size_t cap, size_t stripe)
{
  if (*freeable_bytes_p > RTMEM_GIVE_BACK_BYTES && rtmem_is_near_limit (0))
    {
      rtmem_trim_segments (seg_head, freeable_bytes_p, 0, true, stripe);
    }
  else if (*freeable_bytes_p > cap)
    {
      rtmem_trim_segments (seg_head, freeable_bytes_p, cap, false, stripe);
    }
}

static rtmem_extent_meta_t *
rtmem_carve_extent (size_t ext_bytes, rtmem_segment_t ** seg_head, size_t * next_seg_bytes_p,
		    size_t * freeable_bytes_p, size_t * untunable_bytes_p, rtmem_query_account_t * account,
		    rtmem_heap_t * cache_heap, uint32_t heap_kind, uint32_t gap_off = 0, uint32_t gap_cnt = 0)
{
  assert (gap_cnt == 0 || heap_kind == RTMEM_KIND_WORKBUF);
  ext_bytes = rtmem_align_up (ext_bytes, RTMEM_GRANULE_SIZE);
  uint32_t need = (uint32_t) (ext_bytes >> RTMEM_GRANULE_SHIFT);

  rtmem_segment_t *chosen_seg = NULL;
  uint32_t chosen_off = 0;

  for (rtmem_segment_t * seg = *seg_head; seg != NULL; seg = seg->next)
    {
      if (seg->total_granules - seg->used_granules < need)
	{
	  continue;
	}
      /* look at a place from its far end: a used granule rules out every place up to it at once */
      for (uint32_t off = 0; off + need <= seg->total_granules;)
	{
	  uint32_t i = off + need;
	  while (i > off && seg->granule_state[i - 1U] != RTMEM_GRAN_USED)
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
      size_t step = MAX (*next_seg_bytes_p, ext_bytes);
      size_t seg_sz = MAX (step, RTMEM_MIN_SEG_BYTES);
      chosen_seg = rtmem_seg_create (seg_sz, seg_head, freeable_bytes_p, cache_heap);
      if (chosen_seg == NULL)
	{
	  return NULL;
	}
      *next_seg_bytes_p = rtmem_next_seg_step (step);
      chosen_off = 0;
    }

  rtmem_extent_meta_t *meta = rtmem_meta_alloc (cache_heap);
  if (meta == NULL)
    {
      return NULL;
    }

  void *ext_base = (char *) chosen_seg->base + ((size_t) chosen_off << RTMEM_GRANULE_SHIFT);
  if (!rtmem_side_table_set_range (ext_base, ext_bytes, meta))
    {
      rtmem_meta_free (cache_heap, meta);
      return NULL;
    }

  uint32_t reused_resident = 0;
  uint32_t resident_in_gap = 0;
  for (uint32_t i = 0; i < need; i++)
    {
      if (chosen_seg->granule_state[chosen_off + i] == RTMEM_GRAN_FREE_RESIDENT)
	{
	  reused_resident++;
	  resident_in_gap += (i - gap_off < gap_cnt) ? 1 : 0;
	}
      chosen_seg->granule_state[chosen_off + i] = RTMEM_GRAN_USED;
    }
  if (resident_in_gap > 0)
    {
      /* the gap is not counted, so it holds no memory */
      rtmem_os_decommit ((char *) ext_base + ((size_t) gap_off << RTMEM_GRANULE_SHIFT),
			 (size_t) gap_cnt << RTMEM_GRANULE_SHIFT);
    }
  chosen_seg->used_granules += need;
  chosen_seg->free_resident_granules -= reused_resident;

  size_t stripe = rtmem_heap_stripe (cache_heap);
  if (reused_resident > 0)
    {
      size_t rbytes = (size_t) reused_resident << RTMEM_GRANULE_SHIFT;
      assert (*freeable_bytes_p >= rbytes);
      *freeable_bytes_p -= rbytes;
      rtmem_add_freeable (-((int64_t) rbytes), stripe);
    }

  if (heap_kind == RTMEM_KIND_QUERY_CTX)
    {
      rtmem_add_qctx ((int64_t) ext_bytes, stripe);
    }
  else if (heap_kind == RTMEM_KIND_WORKBUF)
    {
      rtmem_add_workbuf ((int64_t) (need - gap_cnt) << RTMEM_GRANULE_SHIFT, stripe);
    }
  uint32_t new_granules = (need - gap_cnt) - (reused_resident - resident_in_gap);
  if (new_granules == 0)
    {
      rtmem_forget_growth ();
    }
  else if (heap_kind == RTMEM_KIND_WORKBUF)
    {
      /* counted by its work area, which does not know what is new */
      rtmem_check_growth_fast (cache_heap->account, (size_t) new_granules << RTMEM_GRANULE_SHIFT);
    }
  if (untunable_bytes_p != NULL)
    {
      *untunable_bytes_p += ext_bytes;
      rtmem_add_untunable (account, (int64_t) ext_bytes, stripe);
      /* Reusing already-resident granules leaves total (untunable + tunable + freeable) unchanged. */
      if (reused_resident < need || rtmem_under_pressure_fast ())
	{
	  rtmem_check_growth_fast (account, (size_t) (need - reused_resident) << RTMEM_GRANULE_SHIFT);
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
rtmem_return_extent (rtmem_extent_meta_t * meta, rtmem_extent_meta_t ** ext_head,
		     rtmem_segment_t ** seg_head, size_t * freeable_bytes_p,
		     size_t * untunable_bytes_p, rtmem_query_account_t * account,
		     size_t retain_cap, bool force_os_release, rtmem_heap_t * cache_heap)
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

  rtmem_side_table_clear_range (meta->base, meta->size);

  rtmem_segment_t *seg = meta->segment;
  uint32_t off = meta->seg_granule_offset;
  size_t ext_bytes = meta->size;
  uint32_t cnt = (uint32_t) (ext_bytes >> RTMEM_GRANULE_SHIFT);
  uint32_t heap_kind = (meta->qctx_shard != NULL) ? RTMEM_KIND_QUERY_CTX : meta->heap_kind;
  uint32_t gap_off = off + meta->gap_granule_offset;
  uint32_t gap_cnt = meta->gap_granules;
  size_t held_bytes = ext_bytes - ((size_t) gap_cnt << RTMEM_GRANULE_SHIFT);
  rtmem_meta_free (cache_heap, meta);

  size_t stripe = rtmem_heap_stripe (cache_heap);
  if (heap_kind == RTMEM_KIND_QUERY_CTX)
    {
      rtmem_add_qctx (-((int64_t) ext_bytes), stripe);
    }
  else if (heap_kind == RTMEM_KIND_WORKBUF)
    {
      rtmem_add_workbuf (-((int64_t) held_bytes), stripe);
    }
  if (untunable_bytes_p != NULL)
    {
      assert (*untunable_bytes_p >= ext_bytes);
      *untunable_bytes_p -= ext_bytes;
      rtmem_add_untunable (account, -((int64_t) ext_bytes), stripe);
    }

  bool pressure = force_os_release || rtmem_under_pressure_fast ();
  seg->used_granules -= cnt;

  if (pressure)
    {
      memset (&seg->granule_state[off], RTMEM_GRAN_DECOMMITTED, cnt);
      if (seg->used_granules == 0)
	{
	  rtmem_seg_destroy (seg, seg_head, freeable_bytes_p, stripe);
	}
      else
	{
	  rtmem_os_decommit ((char *) seg->base + ((size_t) off << RTMEM_GRANULE_SHIFT), ext_bytes);
	}
      if (untunable_bytes_p != NULL)
	{
	  rtmem_check_pressure_fast ();
	}
      return;
    }

  memset (&seg->granule_state[off], RTMEM_GRAN_FREE_RESIDENT, cnt);
  if (gap_cnt > 0)
    {
      memset (&seg->granule_state[gap_off], RTMEM_GRAN_DECOMMITTED, gap_cnt);
    }
  seg->free_resident_granules += cnt - gap_cnt;
  *freeable_bytes_p += held_bytes;
  rtmem_add_freeable ((int64_t) held_bytes, stripe);

  if (*freeable_bytes_p > retain_cap)
    {
      rtmem_trim_after_free (seg_head, freeable_bytes_p, retain_cap, stripe);
    }
}

static inline void
rtmem_heap_sync_first_ext (rtmem_heap_t * heap)
{
  rtmem_extent_meta_t *first = heap->extents_head;
  if (first != NULL)
    {
      heap->first_ext_lo = (char *) first->base + sizeof (rtmem_chunk_hdr_t);
      heap->first_ext_span = first->size - 2 * sizeof (rtmem_chunk_hdr_t);
    }
  else
    {
      heap->first_ext_lo = NULL;
      heap->first_ext_span = 0;
    }
}

/* whether the whole extent is one free chunk, read from its boundary tag */
static inline bool
rtmem_extent_is_empty (const rtmem_extent_meta_t * meta)
{
  return ((const rtmem_chunk_hdr_t *) meta->base)->size_and_flags == meta->size - sizeof (rtmem_chunk_hdr_t);
}

/*
 * rtmem_collect_empty_extents () - take the extents without a block in use out of a heap or a shard; their memory is free
 *				    then for a block of any size, or to be given back
 */
static void
rtmem_collect_empty_extents (rtmem_extent_meta_t ** ext_head, rtmem_freelist_t * fl, rtmem_segment_t ** seg_head,
			     size_t * freeable_bytes_p, size_t * untunable_bytes_p, rtmem_query_account_t * account,
			     rtmem_heap_t * cache_heap)
{
  rtmem_extent_meta_t *next;
  for (rtmem_extent_meta_t * meta = *ext_head; meta != NULL; meta = next)
    {
      next = meta->next;
      rtmem_chunk_hdr_t *first = (rtmem_chunk_hdr_t *) meta->base;
      if (meta->size == RTMEM_MIN_EXTENT_BYTES || !rtmem_extent_is_empty (meta))
	{
	  continue;
	}
      if (fl->dv == first)
	{
	  fl->dv = NULL;
	}
      else
	{
	  rtmem_fl_remove (first);
	}
      rtmem_return_extent (meta, ext_head, seg_head, freeable_bytes_p, untunable_bytes_p, account, SIZE_MAX, false,
			   cache_heap);
    }
}

static void
rtmem_heap_collect_empty_extents (rtmem_heap_t * heap)
{
  rtmem_collect_empty_extents (&heap->extents_head, &heap->fl, &heap->segments_head, &heap->freeable_bytes,
			       &heap->untunable_bytes, heap->account, heap);
  rtmem_heap_sync_first_ext (heap);
  if (rtmem_heap_is_long_lived (heap))
    {
      heap->empty_extent = NULL;
    }
}

/*
 * rtmem_give_back_before_growth () - near the limit, give back what the thread has free before it takes new memory
 *   heap(in): the heap of the thread, or NULL
 *   shard(in): the query context shard that is to grow, or NULL when the heap is
 */
static void
rtmem_give_back_before_growth (rtmem_heap_t * heap, rtmem_qctx_shard_t * shard, size_t size)
{
  if (heap != NULL && shard == NULL && rtmem_heap_is_long_lived (heap))
    {
      /* the size of the segments starts again at the end of a request; here it follows what the heap holds */
      heap->next_seg_bytes = MIN (heap->next_seg_bytes, MAX (heap->untunable_bytes, RTMEM_MIN_SEG_BYTES));
    }
  if (__builtin_expect (rtmem_limit_fast () == 0, 1))
    {
      return;
    }
  bool collect_shard = shard != NULL && shard->mapped_bytes > RTMEM_COLLECT_FROM_BYTES;
  bool collect_heap = heap != NULL && shard == NULL && heap->untunable_bytes > RTMEM_COLLECT_FROM_BYTES;
  if (!(collect_shard || collect_heap || (shard != NULL && shard->freeable_bytes > RTMEM_GIVE_BACK_BYTES)
	|| (heap != NULL && heap->freeable_bytes > RTMEM_GIVE_BACK_BYTES)) || !rtmem_is_near_limit (size))
    {
      return;
    }

  size_t stripe = rtmem_heap_stripe (heap);
  if (collect_shard)
    {
      rtmem_collect_empty_extents (&shard->extents_head, &shard->fl, &shard->segments_head, &shard->freeable_bytes,
				   &shard->mapped_bytes, shard->qctx->account, heap);
      shard->empty_extent = NULL;
    }
  if (collect_heap)
    {
      rtmem_heap_collect_empty_extents (heap);
    }
  if (shard != NULL)
    {
      rtmem_trim_segments (&shard->segments_head, &shard->freeable_bytes, RTMEM_GIVE_BACK_BYTES, false, stripe);
    }
  if (heap != NULL)
    {
      rtmem_trim_segments (&heap->segments_head, &heap->freeable_bytes, RTMEM_GIVE_BACK_BYTES, false, stripe);
    }
}

/*
 * rtmem_alloc_large () - a block of more than about 1 MiB: an extent of its own, taken from the segments like any other
 *   return: the block, or NULL with an error set (no memory, or refused for runtime_memory_limit)
 *   heap(in): the thread heap that is to own it, or the heap of the thread when shard is given
 *   shard(in): the query context shard that is to own it, or NULL
 */
static void *
rtmem_alloc_large (rtmem_heap_t * heap, rtmem_qctx_shard_t * shard, size_t size)
{
  if (size > RTMEM_MAX_ALLOC_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  rtmem_query_account_t *account = (shard != NULL) ? shard->qctx->account : heap->account;
  rtmem_extent_meta_t **large_head = (shard != NULL) ? &shard->large_head : &heap->large_head;
  rtmem_segment_t **seg_head = (shard != NULL) ? &shard->segments_head : &heap->segments_head;
  size_t *freeable_bytes_p = (shard != NULL) ? &shard->freeable_bytes : &heap->freeable_bytes;
  size_t *untunable_bytes_p = (shard != NULL) ? &shard->mapped_bytes : &heap->untunable_bytes;
  rtmem_give_back_before_growth (heap, shard, size);
  rtmem_extent_meta_t *meta =
    rtmem_carve_extent (size, seg_head, (shard != NULL) ? &shard->next_seg_bytes : &heap->next_seg_bytes,
			freeable_bytes_p, untunable_bytes_p, account, heap,
			(shard != NULL) ? RTMEM_KIND_QUERY_CTX : RTMEM_KIND_THREAD_LOCAL);
  if (meta == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  meta->heap_kind = RTMEM_KIND_LARGE;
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

  if (__builtin_expect (rtmem_must_refuse (account), 0))
    {
      /* to the OS at once: the granules were not touched, and the server is over its limit */
      rtmem_return_extent (meta, large_head, seg_head, freeable_bytes_p, untunable_bytes_p, account, 0, true, heap);
      rtmem_set_limit_error (ARG_FILE_LINE, size);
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
 * rtmem_free_large () - give the extent of a large block back to its segment, on the thread that owns it
 *   heap(in): the thread heap that owns it, or the heap of the thread (or NULL) for one of a query context
 *   release(in): give the memory to the OS too: the thread will not allocate from there again
 *
 * Note: The granules stay resident for the next block, large or not; the end of the request gives back what is over
 *       RTMEM_RETAIN_CAP. Near the limit that is done here, and over it nothing is kept.
 *       A long-lived heap has no such end and gives back here what it does not retain. It retains more once it has freed a
 *       block of that size: one large value goes back, and values that come one after another do not fault in each time.
 */
static void
rtmem_free_large (rtmem_extent_meta_t * meta, rtmem_heap_t * heap, bool release)
{
  rtmem_qctx_shard_t *shard = meta->qctx_shard;
  rtmem_query_account_t *account = (shard != NULL) ? shard->qctx->account : heap->account;
  rtmem_segment_t **seg_head = (shard != NULL) ? &shard->segments_head : &heap->segments_head;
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
  if (shard == NULL && rtmem_heap_is_long_lived (heap))
    {
      cap = heap->retain_bytes;
      heap->retain_bytes = MAX (cap, MIN (meta->size * 2U, RTMEM_LONG_RETAIN_MAX));
    }

  release = release || rtmem_under_pressure_fast ();
#if !defined (NDEBUG)
  if (!release)
    {
      memset (meta->base, RTMEM_POISON_BYTE, meta->size);
    }
#endif
  rtmem_return_extent (meta, (shard != NULL) ? &shard->large_head : &heap->large_head, seg_head, freeable_bytes_p,
		       (shard != NULL) ? &shard->mapped_bytes : &heap->untunable_bytes, account, SIZE_MAX, release,
		       heap);
  if (release)
    {
      rtmem_trim_segments (seg_head, freeable_bytes_p, 0, true, rtmem_heap_stripe (heap));
    }
  else
    {
      rtmem_trim_after_free (seg_head, freeable_bytes_p, cap, rtmem_heap_stripe (heap));
    }
}

/* ==========================================================================
 * Thread-Local Runtime Heap Lifecycle
 * ========================================================================== */

static inline void
rtmem_heap_check_reclaim (rtmem_heap_t * heap)
{
  uint64_t cur_epoch = rtmem_get_reclaim_epoch ();
  if (__builtin_expect (heap->seen_reclaim_epoch != cur_epoch, 0))
    {
      heap->seen_reclaim_epoch = cur_epoch;
      rtmem_heap_drop_spare_seg (heap);
      rtmem_qctx_drop_warm_inline_shard (heap->spare_qctx, heap);
      rtmem_qctx_shard_t *shard = heap->last_shard;
      if (shard != NULL && shard->freeable_bytes > 0 && shard->owner_tid == heap->heap_tid)
	{
	  rtmem_trim_segments (&shard->segments_head, &shard->freeable_bytes, 0, true, (size_t) heap->stripe);
	}
      if (heap->freeable_bytes > 0)
	{
	  rtmem_trim_segments (&heap->segments_head, &heap->freeable_bytes, 0, true, (size_t) heap->stripe);
	}
    }
}

static inline void
rtmem_heap_bind_owner_if_needed (rtmem_heap_t * heap)
{
#if !defined (NDEBUG)
  if (__builtin_expect (heap->owner_tid == 0, 0))
    {
      heap->owner_tid = rtmem_self_tid ();
      if (heap->extents_head != NULL && heap->extents_head->owner_tid == 0)
	{
	  heap->extents_head->owner_tid = heap->owner_tid;
	}
    }
  else
    {
      assert (heap->owner_tid == rtmem_self_tid ());
    }
#else
  (void) heap;
#endif
}

UINTPTR
rtmem_heap_create (void)
{
#if !defined (NDEBUG)
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      return RTMEM_SYS_MALLOC_ID;
    }
#endif
  rtmem_heap_t *heap = (rtmem_heap_t *) cub_aligned_alloc (64, sizeof (rtmem_heap_t), __FILE__, __LINE__);
  if (heap == NULL)
    {
      return 0;
    }
  memset (heap, 0, sizeof (rtmem_heap_t));
  uint64_t heap_seq = __atomic_fetch_add (&g_next_heap_id, 1ULL, __ATOMIC_RELAXED);
  heap->heap_tid = heap_seq & ~(1ULL << 63);
  heap->stripe = (uint32_t) ((heap_seq - 1ULL) & (RTMEM_STAT_STRIPES - 1U));
  heap->gen_prefix = (heap_seq & 0xFFFFFFULL) << 40;
  if (heap->gen_prefix == 0ULL)
    {
      heap->gen_prefix = 1ULL << 40;
    }
  heap->seen_reclaim_epoch = rtmem_get_reclaim_epoch ();
  heap->next_seg_bytes = RTMEM_MIN_SEG_BYTES;
  heap->next_extent_bytes = RTMEM_MIN_EXTENT_BYTES;
  rtmem_fl_init (&heap->fl);
  return (UINTPTR) heap;
}

/*
 * rtmem_heap_create_long_lived () - a heap that no end of a request clears: the workspace of a client
 *
 * Note: It reuses freed chunks first (rtmem_fl_alloc_reuse ()), keeps one empty extent and gives the others back to the
 *       segments (rtmem_heap_empty_extent ()), and gives to the OS what is free over retain_bytes when a large block is
 *       freed (rtmem_free_large ()) and at the end of a statement (rtmem_heap_trim_long_lived ()).
 *       No account is bound to it: what it holds counts for the server, not for a statement.
 */
UINTPTR
rtmem_heap_create_long_lived (void)
{
  UINTPTR heap_id = rtmem_heap_create ();
  if (heap_id > RTMEM_SYS_MALLOC_ID)
    {
      ((rtmem_heap_t *) heap_id)->retain_bytes = RTMEM_RETAIN_CAP;
      ((rtmem_heap_t *) heap_id)->long_lived = 1;
    }
  return heap_id;
}

/*
 * rtmem_heap_trim_long_lived () - at the end of a statement, give to the OS what the heap has free over retain_bytes
 */
void
rtmem_heap_trim_long_lived (UINTPTR heap_id)
{
  if (heap_id <= RTMEM_SYS_MALLOC_ID)
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  assert (rtmem_heap_is_long_lived (heap));
  if (heap->freeable_bytes > heap->retain_bytes)
    {
      /* a heap has an owner from its first allocation on */
      assert (heap->owner_tid == rtmem_self_tid ());
      rtmem_trim_segments (&heap->segments_head, &heap->freeable_bytes, heap->retain_bytes, false,
			   rtmem_heap_stripe (heap));
    }
}

/*
 * rtmem_heap_take_over () - this thread is the one that uses the long-lived heap from now on
 *
 * Note: The caller keeps the other threads off (the bracket of a client session). Only the debug build knows the owner:
 *       a use by a thread that did not take the heap over is an assertion.
 */
void
rtmem_heap_take_over (UINTPTR heap_id)
{
#if !defined (NDEBUG)
  if (heap_id > RTMEM_SYS_MALLOC_ID)
    {
      rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
      assert (rtmem_heap_is_long_lived (heap) && heap->owner_tid == 0);
      heap->owner_tid = rtmem_self_tid ();
    }
#else
  (void) heap_id;
#endif
}

/*
 * rtmem_heap_let_go () - this thread is done with the long-lived heap it took over or created
 */
void
rtmem_heap_let_go (UINTPTR heap_id)
{
#if !defined (NDEBUG)
  if (heap_id > RTMEM_SYS_MALLOC_ID)
    {
      rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
      /* 0: created, and nothing was allocated from it yet */
      assert (rtmem_heap_is_long_lived (heap) && (heap->owner_tid == 0 || heap->owner_tid == rtmem_self_tid ()));
      heap->owner_tid = 0;
    }
#else
  (void) heap_id;
#endif
}

/*
 * rtmem_heap_get_held_bytes () - the bytes a thread heap or a long-lived heap has from the OS and counts
 */
size_t
rtmem_heap_get_held_bytes (UINTPTR heap_id)
{
  if (heap_id <= RTMEM_SYS_MALLOC_ID || (heap_id & RTMEM_QCTX_TAG_BIT) != 0)
    {
      return 0;
    }
  const rtmem_heap_t *heap = (const rtmem_heap_t *) heap_id;
  return heap->untunable_bytes + heap->freeable_bytes;
}

static inline void
rtmem_heap_activate_warm_extent (rtmem_heap_t * heap)
{
  if (__builtin_expect (heap->warm_extent != 0, 0))
    {
      heap->warm_extent = 0;
      size_t stripe = (size_t) heap->stripe;
      rtmem_add_freeable (-((int64_t) RTMEM_MIN_EXTENT_BYTES), stripe);
      heap->untunable_bytes += RTMEM_MIN_EXTENT_BYTES;
      rtmem_add_untunable_ex (heap->account, (int64_t) RTMEM_MIN_EXTENT_BYTES, stripe, false);
    }
}

static RTMEM_NOINLINE_COLD void
rtmem_heap_clear_internal (rtmem_heap_t * heap, size_t retain_cap, bool force_os_release, bool keep_warm_extent)
{
  if (heap->live_chunks > 0)
    {
#if !defined (NDEBUG)
      if (heap->live_bytes >= RTMEM_REQ_LEAK_WARN_BYTES)
	{
	  er_log_debug (ARG_FILE_LINE,
			"rtmem safety-net reclaim on request end: %zu chunks (%zu bytes)",
			heap->live_chunks, heap->live_bytes);
	}
#endif
    }

  while (heap->large_head != NULL)
    {
      rtmem_return_extent (heap->large_head, &heap->large_head, &heap->segments_head, &heap->freeable_bytes,
			   &heap->untunable_bytes, heap->account, SIZE_MAX, force_os_release,
			   force_os_release ? NULL : heap);
    }

  RTMEM_FL_VERIFY (&heap->fl);
  bool kept_warm = false;
  if (heap->extents_head != NULL)
    {
      rtmem_extent_meta_t *kept = NULL;
      if (keep_warm_extent && heap->warm_extent && heap->extents_head->next == NULL
	  && heap->extents_head->size == RTMEM_MIN_EXTENT_BYTES)
	{
	  kept = heap->extents_head;
	  kept_warm = true;
	}
      else
	{
	  rtmem_heap_activate_warm_extent (heap);
	  bool returned_any = false;
	  while (heap->extents_head != NULL)
	    {
	      rtmem_extent_meta_t *m = heap->extents_head;
	      if (keep_warm_extent && kept == NULL && m->size == RTMEM_MIN_EXTENT_BYTES)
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
	      rtmem_return_extent (m, &heap->extents_head, &heap->segments_head, &heap->freeable_bytes,
				   &heap->untunable_bytes, heap->account, retain_cap, force_os_release,
				   force_os_release ? NULL : heap);
	    }
	  if (kept != NULL && !returned_any && heap->live_chunks == 0 && heap->fl.nonempty_mask == 0
	      && heap->fl.dv == (rtmem_chunk_hdr_t *) kept->base)
	    {
	      /* Sole 64 KiB extent is already coalesced into dv; skip freelist reset and chunk re-init. */
	      heap->extents_head = kept;
#if !defined (NDEBUG)
	      kept->owner_tid = 0;
#endif
	      assert (heap->untunable_bytes >= RTMEM_MIN_EXTENT_BYTES);
	      heap->untunable_bytes -= RTMEM_MIN_EXTENT_BYTES;
	      size_t stripe = (size_t) heap->stripe;
	      rtmem_add_untunable_ex (heap->account, -((int64_t) RTMEM_MIN_EXTENT_BYTES), stripe, false);
	      rtmem_add_freeable ((int64_t) RTMEM_MIN_EXTENT_BYTES, stripe);
	      heap->warm_extent = 1;
	      kept_warm = true;
	    }
	  else
	    {
	      rtmem_fl_reset (&heap->fl);
	      if (kept != NULL)
		{
		  heap->extents_head = kept;
#if !defined (NDEBUG)
		  kept->owner_tid = 0;
#endif
		  rtmem_extent_init_chunks (&heap->fl, kept->base, kept->size);
		  assert (heap->untunable_bytes >= RTMEM_MIN_EXTENT_BYTES);
		  heap->untunable_bytes -= RTMEM_MIN_EXTENT_BYTES;
		  size_t stripe = (size_t) heap->stripe;
		  rtmem_add_untunable_ex (heap->account, -((int64_t) RTMEM_MIN_EXTENT_BYTES), stripe, false);
		  rtmem_add_freeable ((int64_t) RTMEM_MIN_EXTENT_BYTES, stripe);
		  heap->warm_extent = 1;
		  kept_warm = true;
		}
	    }
	}
      rtmem_heap_sync_first_ext (heap);
    }
  else if (heap->fl.dv != NULL || heap->fl.nonempty_mask != 0)
    {
      rtmem_fl_reset (&heap->fl);
    }

  heap->live_chunks = 0;
  heap->live_bytes = 0;
  heap->next_extent_bytes = kept_warm ? rtmem_next_extent_step (RTMEM_MIN_EXTENT_BYTES) : RTMEM_MIN_EXTENT_BYTES;
  heap->next_seg_bytes = RTMEM_MIN_SEG_BYTES;
  heap->seen_reclaim_epoch = rtmem_get_reclaim_epoch ();

  if (force_os_release)
    {
      rtmem_trim_segments (&heap->segments_head, &heap->freeable_bytes, 0, true, (size_t) heap->stripe);
    }
  else if (heap->freeable_bytes > retain_cap)
    {
      rtmem_trim_after_free (&heap->segments_head, &heap->freeable_bytes, retain_cap, (size_t) heap->stripe);
    }
  heap->last_qctx = NULL;
  heap->last_qctx_gen = 0;
  heap->last_shard = NULL;
#if !defined (NDEBUG)
  heap->owner_tid = 0;
#endif
}

void
rtmem_heap_clear (UINTPTR heap_id)
{
  if (__builtin_expect (heap_id <= RTMEM_SYS_MALLOC_ID || (heap_id & RTMEM_QCTX_TAG_BIT) != 0, 0))
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  assert (!rtmem_heap_is_long_lived (heap));
  bool pressure = rtmem_under_pressure_fast () || (heap->seen_reclaim_epoch != rtmem_get_reclaim_epoch ());
  if (__builtin_expect (!pressure, 1))
    {
      if (__builtin_expect (heap->warm_extent != 0 && heap->freeable_bytes <= RTMEM_RETAIN_CAP, 1))
	{
	  assert (heap->live_chunks == 0 && heap->large_head == NULL && heap->extents_head != NULL
		  && heap->extents_head->next == NULL && heap->extents_head->size == RTMEM_MIN_EXTENT_BYTES);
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
      if (__builtin_expect (heap->live_chunks == 0 && heap->large_head == NULL
			    && heap->first_ext_span == RTMEM_MIN_EXTENT_BYTES - 2 * sizeof (rtmem_chunk_hdr_t)
			    && heap->extents_head != NULL && heap->extents_head->next == NULL
			    && heap->fl.nonempty_mask == 0
			    && heap->fl.dv == (rtmem_chunk_hdr_t *) ((char *) heap->first_ext_lo
								     - sizeof (rtmem_chunk_hdr_t))
			    && heap->freeable_bytes <= RTMEM_RETAIN_CAP, 1))
	{
	  /* Sole 64 KiB extent is already coalesced into dv; transition to warm without calling cold clear path. */
#if !defined (NDEBUG)
	  heap->extents_head->owner_tid = 0;
	  heap->owner_tid = 0;
#endif
	  assert (heap->untunable_bytes >= RTMEM_MIN_EXTENT_BYTES);
	  heap->untunable_bytes -= RTMEM_MIN_EXTENT_BYTES;
	  size_t stripe = (size_t) heap->stripe;
	  rtmem_add_untunable_ex (heap->account, -((int64_t) RTMEM_MIN_EXTENT_BYTES), stripe, false);
	  rtmem_add_freeable ((int64_t) RTMEM_MIN_EXTENT_BYTES, stripe);
	  heap->warm_extent = 1;
	  heap->next_extent_bytes = rtmem_next_extent_step (RTMEM_MIN_EXTENT_BYTES);
	  heap->next_seg_bytes = RTMEM_MIN_SEG_BYTES;
	  if (__builtin_expect (heap->last_qctx != NULL, 0))
	    {
	      heap->last_qctx = NULL;
	      heap->last_qctx_gen = 0;
	      heap->last_shard = NULL;
	    }
	  return;
	}
      rtmem_heap_clear_internal (heap, RTMEM_RETAIN_CAP, false, true);
      return;
    }
  rtmem_heap_drop_spare_seg (heap);
  rtmem_heap_drop_spare_caches (heap);
  rtmem_heap_clear_internal (heap, 0, true, false);
  rtmem_check_pressure_fast ();
}

void
rtmem_heap_trim_idle (UINTPTR heap_id)
{
  if (heap_id <= RTMEM_SYS_MALLOC_ID || (heap_id & RTMEM_QCTX_TAG_BIT) != 0)
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  assert (!rtmem_heap_is_long_lived (heap));
  rtmem_heap_drop_spare_seg (heap);
  rtmem_heap_drop_spare_caches (heap);
  heap->last_qctx = NULL;
  heap->last_qctx_gen = 0;
  heap->last_shard = NULL;
  bool pressure = rtmem_under_pressure_fast ();
  rtmem_heap_clear_internal (heap, pressure ? 0 : RTMEM_IDLE_RETAIN_CAP, pressure, false);
}

/*
 * rtmem_heap_give_back_free () - give back now what the heap has free over what the end of the request keeps
 *
 * Note: For a request that has just freed megabytes and goes on: many workers would each hold the most they ever used.
 */
void
rtmem_heap_give_back_free (UINTPTR heap_id)
{
  if (heap_id <= RTMEM_SYS_MALLOC_ID || (heap_id & RTMEM_QCTX_TAG_BIT) != 0)
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  rtmem_heap_collect_empty_extents (heap);
  rtmem_trim_segments (&heap->segments_head, &heap->freeable_bytes, RTMEM_RETAIN_CAP, false, rtmem_heap_stripe (heap));
}

void
rtmem_heap_destroy (UINTPTR heap_id)
{
  if (heap_id <= RTMEM_SYS_MALLOC_ID || (heap_id & RTMEM_QCTX_TAG_BIT) != 0)
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  rtmem_heap_drop_spare_seg (heap);
  while (heap->workbufs_head != NULL)
    {
      rtmem_return_extent (heap->workbufs_head, &heap->workbufs_head, &heap->segments_head, &heap->freeable_bytes,
			   NULL, NULL, 0, true, NULL);
    }
  rtmem_heap_clear_internal (heap, 0, true, false);
  rtmem_heap_bind_account (heap_id, NULL);
  rtmem_heap_drop_spare_caches (heap);
  assert (heap->segments_head == NULL);
  assert (heap->untunable_bytes == 0);
  assert (heap->freeable_bytes == 0);
  free (heap);
}

/* ==========================================================================
 * Thread-Local Allocation Fast Path
 * ========================================================================== */

static RTMEM_NOINLINE_COLD void
rtmem_heap_alloc_prepare_slow (rtmem_heap_t * heap)
{
  rtmem_heap_activate_warm_extent (heap);
  rtmem_heap_check_reclaim (heap);
}

static RTMEM_NOINLINE_COLD void *
rtmem_heap_alloc_slow (rtmem_heap_t * heap, size_t size, size_t req_chunk)
{
  if (size > RTMEM_LARGE_THRESHOLD || req_chunk > RTMEM_MAX_EXTENT_BYTES - sizeof (rtmem_chunk_hdr_t))
    {
      return rtmem_alloc_large (heap, NULL, size);
    }

  RTMEM_FL_VERIFY (&heap->fl);
  size_t ext_sz = rtmem_extent_bytes_for (req_chunk, heap->next_extent_bytes);
  rtmem_give_back_before_growth (heap, NULL, ext_sz);
  rtmem_extent_meta_t *meta =
    rtmem_carve_extent (ext_sz, &heap->segments_head, &heap->next_seg_bytes, &heap->freeable_bytes,
			&heap->untunable_bytes, heap->account, heap, RTMEM_KIND_THREAD_LOCAL);
  if (meta == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  heap->next_extent_bytes = rtmem_next_extent_step (MAX (ext_sz, heap->next_extent_bytes));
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
  rtmem_heap_sync_first_ext (heap);

  rtmem_extent_init_chunks (&heap->fl, meta->base, meta->size);
  size_t taken = 0;
  rtmem_chunk_hdr_t *hdr = rtmem_fl_alloc (&heap->fl, req_chunk, &taken);
  assert (hdr != NULL);
  heap->live_chunks++;
  heap->live_bytes += taken;
  return (void *) (hdr + 1);
}

static inline void *
rtmem_heap_alloc_internal (rtmem_heap_t * heap, size_t size)
{
  rtmem_heap_bind_owner_if_needed (heap);
  if (__builtin_expect (heap->warm_extent != 0 || heap->seen_reclaim_epoch != rtmem_get_reclaim_epoch (), 0))
    {
      rtmem_heap_alloc_prepare_slow (heap);
    }

  if (__builtin_expect (size > RTMEM_LARGE_THRESHOLD, 0))
    {
      return rtmem_heap_alloc_slow (heap, size, 0);
    }

  size_t req_chunk = rtmem_align_up (size + sizeof (rtmem_chunk_hdr_t), RTMEM_ALIGN);
  if (req_chunk < RTMEM_MIN_CHUNK_BYTES)
    {
      req_chunk = RTMEM_MIN_CHUNK_BYTES;
    }

  if (__builtin_expect (req_chunk > RTMEM_MAX_EXTENT_BYTES - sizeof (rtmem_chunk_hdr_t), 0))
    {
      return rtmem_heap_alloc_slow (heap, size, req_chunk);
    }

  size_t taken = 0;
  rtmem_chunk_hdr_t *hdr = rtmem_heap_is_long_lived (heap) ? rtmem_fl_alloc_reuse (&heap->fl, req_chunk, &taken)
    : rtmem_fl_alloc (&heap->fl, req_chunk, &taken);

  if (__builtin_expect (hdr == NULL, 0))
    {
      return rtmem_heap_alloc_slow (heap, size, req_chunk);
    }

  heap->live_chunks++;
  heap->live_bytes += taken;
  return (void *) (hdr + 1);
}

#if !defined (CS_MODE)
/* ==========================================================================
 * Query-Lifetime Context (query_ctx): Per-Thread Shards, O(1) Adopt, MPSC
 * ========================================================================== */

/* whether the thread keeps one more empty segment for the next query context */
static inline bool
rtmem_heap_can_park_seg (const rtmem_heap_t * heap)
{
  return heap != NULL && !rtmem_under_pressure_fast ()
    && heap->spare_seg_cnt + ((heap->spare_qctx != NULL) ? heap->spare_qctx->inline_shard_warm : 0U) < RTMEM_SPARE_SEGS;
}

static bool
rtmem_heap_try_park_seg (rtmem_heap_t * heap, rtmem_segment_t * seg, rtmem_segment_t ** list_head,
			 size_t * freeable_bytes_p)
{
  if (seg == NULL || seg->used_granules != 0 || seg->size != RTMEM_MIN_SEG_BYTES || !rtmem_heap_can_park_seg (heap))
    {
      return false;
    }
  if (heap->spare_seg != NULL && heap->spare_seg_epoch != rtmem_get_reclaim_epoch ())
    {
      rtmem_heap_drop_spare_seg (heap);
    }
  if (seg->free_resident_granules > 0)
    {
      size_t rbytes = (size_t) seg->free_resident_granules << RTMEM_GRANULE_SHIFT;
      assert (*freeable_bytes_p >= rbytes);
      *freeable_bytes_p -= rbytes;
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
  seg->prev = NULL;
  seg->next = heap->spare_seg;
  heap->spare_seg = seg;
  heap->spare_seg_cnt++;
  heap->spare_seg_epoch = rtmem_get_reclaim_epoch ();
  return true;
}

static inline rtmem_query_account_t *
rtmem_account_alloc_and_init (rtmem_heap_t * cur_heap, int tran_index, uint32_t session_id)
{
  if (__builtin_expect (cur_heap != NULL && cur_heap->spare_acc != NULL, 1))
    {
      /* Reuse parked account in place: stays registered in g_rtmem_accounts, 0 bytes, no mutex/memset. */
      rtmem_query_account_t *acc = cur_heap->spare_acc;
      cur_heap->spare_acc = NULL;
      assert (acc->active >= 1U && acc->active <= RTMEM_STAT_STRIPES);
      assert (__atomic_load_n (&acc->ref_and_bound, __ATOMIC_RELAXED) == 0ULL);
      assert (__atomic_load_n (&acc->untunable_bytes, __ATOMIC_RELAXED) == 0
	      && __atomic_load_n (&acc->tunable_bytes, __ATOMIC_RELAXED) == 0);
      assert (__atomic_load_n (&acc->abort_req, __ATOMIC_RELAXED) == 0U);
      acc->tran_tag = rtmem_encode_tran (tran_index, 0U);
      acc->session_id = session_id;
      acc->abort_since_sec = 0U;
      __atomic_store_n (&acc->flags, 0U, __ATOMIC_RELAXED);
      __atomic_store_n (&acc->ref_and_bound, RTMEM_ACC_REF_ONE, __ATOMIC_RELEASE);
      return acc;
    }
  rtmem_query_account_t *acc = (rtmem_query_account_t *) malloc (sizeof (rtmem_query_account_t));
  if (acc == NULL)
    {
      return NULL;
    }
  rtmem_account_init_ex (acc, tran_index, session_id, 0U, rtmem_heap_stripe (cur_heap));
  return acc;
}

/*
 * rtmem_shard_gives_empty_extent () - whether an extent of a query context that just became empty goes back at once
 *
 * Near the limit its thread may not grow again, and would keep it to the end of the query.  One stays, for a thread that
 * frees and allocates in turn.
 */
static inline bool
rtmem_shard_gives_empty_extent (rtmem_qctx_shard_t * shard, rtmem_extent_meta_t * meta)
{
  if (rtmem_under_pressure_fast ())
    {
      return true;
    }
  if (shard->mapped_bytes <= RTMEM_COLLECT_FROM_BYTES || !rtmem_is_near_limit (0))
    {
      return false;
    }
  if (shard->empty_extent != NULL && shard->empty_extent != meta && rtmem_extent_is_empty (shard->empty_extent))
    {
      return true;
    }
  shard->empty_extent = meta;
  return false;
}

/* The thread that owns the shard returns an extent that just became empty. */
static void
rtmem_shard_return_empty_extent (rtmem_qctx_shard_t * shard, rtmem_extent_meta_t * meta)
{
  if (shard->empty_extent == meta)
    {
      shard->empty_extent = NULL;
    }
  rtmem_return_extent (meta, &shard->extents_head, &shard->segments_head, &shard->freeable_bytes, &shard->mapped_bytes,
		       shard->qctx->account, RTMEM_RETAIN_CAP, true, NULL);
}

/*
 * rtmem_shard_drain_remote () - take in what other threads freed of a shard, on the thread that owns it
 *   release(in): the thread will not allocate from the shard: its large blocks go to the OS
 */
static void
rtmem_shard_drain_remote (rtmem_qctx_shard_t * shard, bool release)
{
  rtmem_query_ctx_t *qctx = shard->qctx;

  rtmem_extent_meta_t *dlist =
    __atomic_exchange_n (&shard->remote_large_free, (rtmem_extent_meta_t *) NULL, __ATOMIC_ACQUIRE);
  while (dlist != NULL)
    {
      rtmem_extent_meta_t *next = (rtmem_extent_meta_t *) dlist->owner_heap;
      rtmem_free_large (dlist, NULL, release);
      dlist = next;
    }

  rtmem_chunk_hdr_t *rlist = __atomic_exchange_n (&shard->remote_free, (rtmem_chunk_hdr_t *) NULL, __ATOMIC_ACQUIRE);
  while (rlist != NULL)
    {
      rtmem_chunk_hdr_t *next = rtmem_chunk_rnode (rlist)->next;
      size_t csz = (size_t) (rlist->size_and_flags & RTMEM_SIZE_MASK);
      rlist->size_and_flags &= ~RTMEM_FLAG_REMOTE;

      bool ext_empty = rtmem_chunk_release (&shard->fl, rlist);
      assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= csz);
      shard->local_live_chunks--;
      shard->local_live_bytes -= csz;

      if (__builtin_expect (ext_empty, 0))
	{
	  rtmem_extent_meta_t *meta = rtmem_side_table_lookup (rlist);
	  assert (meta != NULL && meta->qctx_shard == shard);
	  if (release || rtmem_shard_gives_empty_extent (shard, meta))
	    {
	      rtmem_shard_return_empty_extent (shard, meta);
	    }
	  else
	    {
	      rtmem_fl_reinsert_extent (&shard->fl, meta->base);
	    }
	}
      rlist = next;
    }
}

static inline void
rtmem_shard_drain_remote_if_needed (rtmem_qctx_shard_t * shard, bool release)
{
  if (__builtin_expect (__atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED) != NULL
			|| __atomic_load_n (&shard->remote_large_free, __ATOMIC_RELAXED) != NULL, 0))
    {
      rtmem_shard_drain_remote (shard, release);
    }
}

static rtmem_qctx_shard_t *
rtmem_qctx_get_or_create_shard (rtmem_query_ctx_t * qctx, rtmem_heap_t * cur_heap)
{
  uint64_t self = rtmem_tid_from_heap (cur_heap);

  if (__builtin_expect (cur_heap != NULL && cur_heap->last_qctx == qctx && cur_heap->last_qctx_gen == qctx->gen
			&& cur_heap->last_shard != NULL
			&& __atomic_load_n (&cur_heap->last_shard->owner_tid, __ATOMIC_RELAXED) == self, 1))
    {
      return cur_heap->last_shard;
    }

  rtmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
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
	  rtmem_shard_drain_remote_if_needed (cur, false);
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

  rtmem_qctx_shard_t *shard = NULL;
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
      shard = (rtmem_qctx_shard_t *) cub_aligned_alloc (64, sizeof (rtmem_qctx_shard_t), __FILE__, __LINE__);
      if (shard == NULL)
	{
	  return NULL;
	}
    }
  if (is_inline && qctx->inline_shard_inited != 0)
    {
      /* Reused inline_shard from spare_qctx: already drained and empty, skip 560B memset and 28-bin init. */
      if (qctx->inline_shard_warm != 0)
	{
	  qctx->inline_shard_warm = 0;
	  assert (shard->extents_head != NULL && shard->extents_head->next == NULL && shard->segments_head != NULL
		  && shard->mapped_bytes == 0 && shard->freeable_bytes >= shard->extents_head->size);
	  size_t ext_sz = shard->extents_head->size;
	  size_t stripe = rtmem_heap_stripe (cur_heap);
	  rtmem_add_freeable (-((int64_t) ext_sz), stripe);
	  rtmem_add_qctx ((int64_t) ext_sz, stripe);
	  rtmem_add_untunable_ex (qctx->account, (int64_t) ext_sz, stripe, false);
	  shard->freeable_bytes -= ext_sz;
	  shard->mapped_bytes = ext_sz;
	}
      else
	{
	  assert (shard->extents_head == NULL && shard->segments_head == NULL && shard->mapped_bytes == 0
		  && shard->freeable_bytes == 0 && shard->fl.nonempty_mask == 0 && shard->fl.dv == NULL);
	}
      assert (shard->is_inline && shard->large_head == NULL && shard->remote_free == NULL
	      && shard->remote_large_free == NULL && shard->local_live_chunks == 0 && shard->local_live_bytes == 0);
      shard->owner_tid = self;
      shard->qctx = qctx;
    }
  else
    {
      memset (shard, 0, sizeof (rtmem_qctx_shard_t));
      shard->is_inline = is_inline;
      shard->owner_tid = self;
      shard->qctx = qctx;
      shard->next_seg_bytes = RTMEM_QCTX_FIRST_STEP;
      shard->next_extent_bytes = RTMEM_MIN_EXTENT_BYTES;
      rtmem_fl_init (&shard->fl);
      if (is_inline)
	{
	  qctx->inline_shard_inited = 1;
	}
    }

  rtmem_qctx_shard_t *old_head = __atomic_load_n (&qctx->shards_head, __ATOMIC_RELAXED);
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

static void
rtmem_qctx_drop_warm_inline_shard (rtmem_query_ctx_t * qctx, rtmem_heap_t * cur_heap)
{
  if (qctx == NULL || qctx->inline_shard_warm == 0)
    {
      return;
    }
  qctx->inline_shard_warm = 0;
  rtmem_qctx_shard_t *shard = &qctx->inline_shard;
  size_t stripe = rtmem_heap_stripe (cur_heap);
  shard->empty_extent = NULL;
  if (shard->extents_head != NULL)
    {
      size_t ext_sz = shard->extents_head->size;
      rtmem_add_freeable (-((int64_t) ext_sz), stripe);
      rtmem_add_qctx ((int64_t) ext_sz, stripe);
      rtmem_add_untunable_ex (NULL, (int64_t) ext_sz, stripe, false);
      shard->freeable_bytes -= ext_sz;
      shard->mapped_bytes = ext_sz;
      while (shard->extents_head != NULL)
	{
	  rtmem_return_extent (shard->extents_head, &shard->extents_head, &shard->segments_head,
			       &shard->freeable_bytes, &shard->mapped_bytes, NULL, 0, true, NULL);
	}
    }
  rtmem_trim_segments (&shard->segments_head, &shard->freeable_bytes, 0, true, stripe);
  rtmem_fl_reset (&shard->fl);
  assert (shard->segments_head == NULL && shard->mapped_bytes == 0 && shard->freeable_bytes == 0);
}

static void
rtmem_qctx_destroy_internal (rtmem_query_ctx_t * qctx, rtmem_heap_t * cur_heap)
{
  if (__atomic_exchange_n (&qctx->destroyed, 1U, __ATOMIC_ACQ_REL) != 0)
    {
      return;
    }
#if defined (RTMEM_TRACK_QCTX)
  rtmem_qctx_track_end (qctx);
#endif
  if (cur_heap == NULL)
    {
      cur_heap = rtmem_current_thread_heap ();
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
      for (size_t b = 0; b < RTMEM_SYS_BUCKETS; b++)
	{
	  rtmem_sys_node_t *n = g_sys_qctx_buckets[b];
	  while (n != NULL)
	    {
	      rtmem_sys_node_t *next = n->next;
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
		  free (n->ptr);
		  free (n);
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
      if (__builtin_expect (rtmem_under_pressure_fast ()
			    || __atomic_load_n (&g_rtmem_pending_aborts, __ATOMIC_RELAXED) != 0, 0))
	{
	  rtmem_check_pressure_fast ();
	}
      if (qctx->account != NULL)
	{
	  rtmem_account_destroy (qctx->account);
	  qctx->account = NULL;
	}
      free (qctx);
      return;
    }
#endif

  uint64_t leaked_chunks = 0;
  uint64_t leaked_bytes = 0;
  rtmem_qctx_shard_t *shard = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  while (shard != NULL)
    {
      rtmem_qctx_shard_t *next = shard->next_shard;
      if (__builtin_expect (__atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED) != NULL
			    || __atomic_load_n (&shard->remote_large_free, __ATOMIC_RELAXED) != NULL, 0))
	{
	  rtmem_shard_drain_remote (shard, false);
	}
      leaked_chunks += (uint64_t) shard->local_live_chunks;
      leaked_bytes += (uint64_t) shard->local_live_bytes;

      while (shard->large_head != NULL)
	{
	  rtmem_return_extent (shard->large_head, &shard->large_head, &shard->segments_head, &shard->freeable_bytes,
			       &shard->mapped_bytes, qctx->account, SIZE_MAX, false, cur_heap);
	}
      shard->empty_extent = NULL;
      bool can_park = rtmem_heap_can_park_seg (cur_heap);
      if (can_park && shard->is_inline && cur_heap->spare_qctx == NULL && shard->large_head == NULL
	  && shard->segments_head != NULL && shard->segments_head->next == NULL
	  && shard->segments_head->size == RTMEM_MIN_SEG_BYTES && shard->extents_head != NULL
	  && shard->extents_head->next == NULL && shard->mapped_bytes == shard->extents_head->size)
	{
	  /* Keep the sole 512 KiB segment + extent attached to spare_qctx (counted in freeable)
	   * to avoid per-query rtmem_return_extent / side-table clear / rtmem_carve_extent churn. */
	  rtmem_extent_meta_t *ext = shard->extents_head;
	  size_t ext_sz = ext->size;
	  size_t stripe = (size_t) cur_heap->stripe;
	  rtmem_add_qctx (-((int64_t) ext_sz), stripe);
	  rtmem_add_untunable_ex (qctx->account, -((int64_t) ext_sz), stripe, false);
	  rtmem_add_freeable ((int64_t) ext_sz, stripe);
	  shard->mapped_bytes = 0;
	  shard->freeable_bytes += ext_sz;
	  if (shard->local_live_chunks != 0 || shard->local_live_bytes != 0 || shard->fl.nonempty_mask != 0
	      || shard->fl.dv != (rtmem_chunk_hdr_t *) ext->base)
	    {
	      shard->local_live_chunks = 0;
	      shard->local_live_bytes = 0;
	      rtmem_fl_reset (&shard->fl);
	      rtmem_extent_init_chunks (&shard->fl, ext->base, ext->size);
	    }
	  shard->owner_tid = 0;
	  shard->qctx = NULL;
	  shard->next_shard = NULL;
	  shard->next_seg_bytes = RTMEM_MIN_SEG_BYTES;
	  shard->next_extent_bytes = rtmem_next_extent_step (ext_sz);
	  qctx->inline_shard_warm = 1;
	  shard = next;
	  continue;
	}
      while (shard->extents_head != NULL)
	{
	  rtmem_return_extent (shard->extents_head, &shard->extents_head, &shard->segments_head,
			       &shard->freeable_bytes, &shard->mapped_bytes, qctx->account,
			       can_park ? RTMEM_SPARE_SEGS * RTMEM_MIN_SEG_BYTES : 0, !can_park, cur_heap);
	}
      if (can_park && shard->segments_head != NULL)
	{
	  for (rtmem_segment_t * seg = shard->segments_head, *next_seg; seg != NULL; seg = next_seg)
	    {
	      next_seg = seg->next;
	      (void) rtmem_heap_try_park_seg (cur_heap, seg, &shard->segments_head, &shard->freeable_bytes);
	    }
	}
      rtmem_trim_segments (&shard->segments_head, &shard->freeable_bytes, 0, true, rtmem_heap_stripe (cur_heap));
      assert (shard->segments_head == NULL);
      assert (shard->mapped_bytes == 0);
      assert (shard->freeable_bytes == 0);
      if (!shard->is_inline)
	{
	  free (shard);
	}
      else
	{
	  /* Reset only non-zero mutable fields so inline_shard can be reused without memset/rtmem_fl_init. */
	  shard->owner_tid = 0;
	  shard->qctx = NULL;
	  shard->next_shard = NULL;
	  if (shard->local_live_chunks != 0 || shard->local_live_bytes != 0)
	    {
	      shard->local_live_chunks = 0;
	      shard->local_live_bytes = 0;
	    }
	  shard->next_seg_bytes = RTMEM_QCTX_FIRST_STEP;
	  shard->next_extent_bytes = RTMEM_MIN_EXTENT_BYTES;
	  if (shard->fl.nonempty_mask != 0 || shard->fl.dv != NULL)
	    {
	      rtmem_fl_reset (&shard->fl);
	    }
	}
      shard = next;
    }

  if (leaked_chunks > 0)
    {
      er_log_debug (ARG_FILE_LINE,
		    "rtmem query_ctx safety-net reclaim: %llu chunks (%llu bytes), abnormal=%u",
		    (unsigned long long) leaked_chunks, (unsigned long long) leaked_bytes,
		    __atomic_load_n (&qctx->abnormal_exit, __ATOMIC_ACQUIRE));
#if !defined (NDEBUG)
      if (__atomic_load_n (&qctx->abnormal_exit, __ATOMIC_ACQUIRE) == 0)
	{
	  assert (leaked_chunks == 0);
	}
#endif
    }

  if (__builtin_expect (rtmem_under_pressure_fast ()
			|| __atomic_load_n (&g_rtmem_pending_aborts, __ATOMIC_RELAXED) != 0, 0))
    {
      rtmem_check_pressure_fast ();
    }

  if (qctx->account != NULL)
    {
      rtmem_account_release_or_park (qctx->account, cur_heap);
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
  rtmem_qctx_drop_warm_inline_shard (qctx, cur_heap);
  free (qctx);
}

rtmem_query_ctx_t *
rtmem_qctx_create_with_account (int tran_index)
{
  return rtmem_qctx_create_with_session_account (tran_index, 0U);
}

rtmem_query_ctx_t *
rtmem_qctx_create_with_session_account (int tran_index, uint32_t session_id)
{
  rtmem_heap_t *cur_heap = rtmem_current_thread_heap ();
  rtmem_query_account_t *acc = rtmem_account_alloc_and_init (cur_heap, tran_index, session_id);
  if (acc == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (rtmem_query_account_t));
      return NULL;
    }

  rtmem_query_ctx_t *qctx = NULL;
  if (__builtin_expect (cur_heap != NULL && cur_heap->spare_qctx != NULL, 1))
    {
      /* Reused from spare_qctx: shards_head (NULL) and inline_shard_inited are already valid. */
      qctx = cur_heap->spare_qctx;
      cur_heap->spare_qctx = NULL;
      assert (qctx->shards_head == NULL);
    }
  else
    {
      qctx = (rtmem_query_ctx_t *) cub_aligned_alloc (64, sizeof (rtmem_query_ctx_t), __FILE__, __LINE__);
      if (qctx == NULL)
	{
	  rtmem_account_release_or_park (acc, cur_heap);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (rtmem_query_ctx_t));
	  return NULL;
	}
      qctx->shards_head = NULL;
      qctx->inline_shard_inited = 0;
      qctx->inline_shard_warm = 0;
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
#if defined (RTMEM_TRACK_QCTX)
  rtmem_qctx_track_start (qctx);
#endif
  return qctx;
}

rtmem_query_account_t *
rtmem_qctx_get_account (rtmem_query_ctx_t * qctx)
{
  return (qctx != NULL) ? qctx->account : NULL;
}

void
rtmem_qctx_attach (rtmem_query_ctx_t * qctx)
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
rtmem_qctx_adopt_detached_shards (rtmem_query_ctx_t * qctx)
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
  rtmem_heap_t *cur_heap = rtmem_current_thread_heap ();
  rtmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  if (cur == NULL)
    {
      return;
    }
  uint64_t self = rtmem_tid_from_heap (cur_heap);
  while (cur != NULL)
    {
      uint64_t expected = 0;
      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_RELAXED) == 0
	  && __atomic_compare_exchange_n (&cur->owner_tid, &expected, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  rtmem_shard_drain_remote_if_needed (cur, true);
	  if (cur->freeable_bytes > 0)
	    {
	      rtmem_trim_segments (&cur->segments_head, &cur->freeable_bytes, 0, true, rtmem_heap_stripe (cur_heap));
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
rtmem_qctx_detach (rtmem_query_ctx_t * qctx)
{
  if (qctx == NULL)
    {
      return;
    }
  rtmem_heap_t *cur_heap = rtmem_current_thread_heap ();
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
      rtmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
      if (cur != NULL)
	{
	  uint64_t self = rtmem_tid_from_heap (cur_heap);
	  while (cur != NULL)
	    {
	      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_RELAXED) == self)
		{
		  rtmem_shard_drain_remote_if_needed (cur, false);
		  if (cur->freeable_bytes > RTMEM_RETAIN_CAP)
		    {
		      /* it may wait for the end of the query now */
		      rtmem_trim_after_free (&cur->segments_head, &cur->freeable_bytes, RTMEM_RETAIN_CAP,
					     rtmem_heap_stripe (cur_heap));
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
      rtmem_qctx_destroy_internal (qctx, cur_heap);
    }
}

void
rtmem_qctx_mark_abnormal (rtmem_query_ctx_t * qctx)
{
  if (qctx != NULL)
    {
      __atomic_store_n (&qctx->abnormal_exit, 1U, __ATOMIC_RELEASE);
    }
}

void
rtmem_qctx_destroy (rtmem_query_ctx_t * qctx, bool abnormal)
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
	  rtmem_qctx_destroy_internal (qctx, NULL);
	}
      else
	{
	  /* the last user frees it: this thread must not look at its shard again (rtmem_heap_check_reclaim ()) */
	  rtmem_heap_t *cur_heap = rtmem_current_thread_heap ();
	  if (cur_heap != NULL && cur_heap->last_qctx == qctx)
	    {
	      cur_heap->last_qctx = NULL;
	      cur_heap->last_qctx_gen = 0;
	      cur_heap->last_shard = NULL;
	    }
	}
    }
}

#if defined (RTMEM_TRACK_QCTX)
static void *
rtmem_qctx_alloc_untracked (rtmem_query_ctx_t * qctx, size_t size)
#else
void *
rtmem_qctx_alloc (rtmem_query_ctx_t * qctx, size_t size)
#endif
{
  if (qctx == NULL || size == 0)
    {
      return NULL;
    }
  assert (__atomic_load_n (&qctx->active_users, __ATOMIC_ACQUIRE) > 0);

#if !defined (NDEBUG)
  if (qctx->use_sys_malloc)
    {
      void *p = malloc (size);
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      rtmem_sys_node_t *n = (rtmem_sys_node_t *) malloc (sizeof (rtmem_sys_node_t));
      if (n == NULL)
	{
	  free (p);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      n->ptr = p;
      n->size = size;
      n->qctx = qctx;
      rtmem_sys_qctx_insert (n);
      __atomic_fetch_add (&qctx->sys_live_chunks, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add (&qctx->sys_live_bytes, (int64_t) size, __ATOMIC_RELAXED);
      return p;
    }
#endif

  rtmem_heap_t *cur_heap = rtmem_current_thread_heap ();
  rtmem_qctx_shard_t *shard = rtmem_qctx_get_or_create_shard (qctx, cur_heap);
  if (shard == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }

  if (__builtin_expect (__atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED) != NULL
			|| __atomic_load_n (&shard->remote_large_free, __ATOMIC_RELAXED) != NULL, 0))
    {
      rtmem_shard_drain_remote (shard, false);
    }

  if (__builtin_expect (size > RTMEM_LARGE_THRESHOLD, 0))
    {
      return rtmem_alloc_large (cur_heap, shard, size);
    }

  size_t req_chunk = rtmem_align_up (size + sizeof (rtmem_chunk_hdr_t), RTMEM_ALIGN);
  if (req_chunk < RTMEM_MIN_CHUNK_BYTES)
    {
      req_chunk = RTMEM_MIN_CHUNK_BYTES;
    }

  if (__builtin_expect (req_chunk > RTMEM_MAX_EXTENT_BYTES - sizeof (rtmem_chunk_hdr_t), 0))
    {
      return rtmem_alloc_large (cur_heap, shard, size);
    }

  size_t taken = 0;
  rtmem_chunk_hdr_t *hdr = rtmem_fl_alloc (&shard->fl, req_chunk, &taken);
  if (__builtin_expect (hdr == NULL, 0))
    {
      RTMEM_FL_VERIFY (&shard->fl);
      size_t ext_sz = rtmem_extent_bytes_for (req_chunk, shard->next_extent_bytes);
      rtmem_give_back_before_growth (cur_heap, shard, ext_sz);
      rtmem_extent_meta_t *meta =
	rtmem_carve_extent (ext_sz, &shard->segments_head, &shard->next_seg_bytes, &shard->freeable_bytes,
			    &shard->mapped_bytes, qctx->account, cur_heap, RTMEM_KIND_QUERY_CTX);
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      shard->next_extent_bytes = rtmem_next_extent_step (MAX (ext_sz, shard->next_extent_bytes));
      meta->qctx_shard = shard;

      meta->prev = NULL;
      meta->next = shard->extents_head;
      if (shard->extents_head != NULL)
	{
	  shard->extents_head->prev = meta;
	}
      shard->extents_head = meta;

      rtmem_extent_init_chunks (&shard->fl, meta->base, meta->size);
      hdr = rtmem_fl_alloc (&shard->fl, req_chunk, &taken);
      assert (hdr != NULL);
    }

  shard->local_live_chunks++;
  shard->local_live_bytes += taken;
  return (void *) (hdr + 1);
}

#if defined (RTMEM_TRACK_QCTX)
void *
rtmem_qctx_alloc (rtmem_query_ctx_t * qctx, size_t size)
{
  void *ptr = rtmem_qctx_alloc_untracked (qctx, size);
  if (ptr != NULL)
    {
      rtmem_qctx_track (qctx, ptr, size);
    }
  return ptr;
}
#endif

/* ==========================================================================
 * Arenas: Cached Objects Built Once and Dropped Whole
 * ========================================================================== */

#define RTMEM_POOL_UNIT_BYTES	((size_t) 8U * 1024U)
#define RTMEM_POOL_SEG_UNITS	64U	/* one bit each */
#define RTMEM_POOL_SEG_BYTES	(RTMEM_POOL_UNIT_BYTES * RTMEM_POOL_SEG_UNITS)
#define RTMEM_POOL_MAX_SEGS	8192U	/* 4 GiB: over twice the largest plan cache */
#define RTMEM_POOL_RUNS_AT_ONCE	32

/* Units of the pool that follow each other, or (n_units == 0) a block over a segment with a mapping of its own. */
typedef struct rtmem_run rtmem_run_t;
struct alignas (16) rtmem_run
{
  rtmem_run_t *next;
  uint32_t seg;
  uint16_t first;
  uint16_t n_units;
};

typedef struct rtmem_own_map
{
  void *raw_base;
  size_t raw_size;
} rtmem_own_map_t;

typedef struct rtmem_pool_seg
{
  uint64_t free_mask;
  char *base;			/* NULL: the slot has no segment */
  void *raw_base;
  size_t raw_size;
} rtmem_pool_seg_t;

struct alignas (16) rtmem_arena
{
  rtmem_run_t *runs;		/* in use; the first one is being filled */
  rtmem_run_t *spare;		/* taken ahead of their use */
  char *pos;			/* room left in the first run */
  char *end;
  char *left_pos;		/* the largest room left in the runs before it */
  char *left_end;
  uint32_t n_units;
  size_t own_bytes;		/* mappings of their own */
  size_t held;
  bool closed;
  pthread_mutex_t mutex;	/* rtmem_arena_extend () */
#if !defined (NDEBUG)
  void **sys_blocks;		/* use_system_malloc: every block is a malloc of its own */
  size_t n_sys_blocks;
#endif
};

static_assert (sizeof (rtmem_run_t) + sizeof (rtmem_arena_t) <= RTMEM_ARENA_HEAD_BYTES, "RTMEM_ARENA_HEAD_BYTES");

/*
 * The pool all arenas share. What its mutex covers is bounded whatever the number of segments: a segment is found by
 * summary bitmaps, one for each length of a run of free units (1, 2, 4, ... 64 at least), two levels deep. Units are given
 * from the lowest segment on, so that the last ones become empty.
 */
#define RTMEM_POOL_CLASSES	7
#define RTMEM_POOL_TRIES	8	/* segments looked into for a length between two classes */

typedef struct rtmem_pool_index
{
  uint64_t top[RTMEM_POOL_MAX_SEGS / 64 / 64];
  uint64_t word[RTMEM_POOL_MAX_SEGS / 64];
} rtmem_pool_index_t;

/* *INDENT-OFF* */
static struct alignas (64) rtmem_pool
{
  pthread_mutex_t mutex;
  uint32_t n_slots;		/* slots used so far, holes included */
  uint32_t n_segs;
  uint32_t n_free;		/* free units */
  size_t keep_bytes;		/* an empty segment goes back to the system only when the pool is larger */
  size_t own_bytes;		/* blocks with a mapping of their own; atomic, not under the mutex */
} g_pool = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0 };	/* *INDENT-ON* */

static rtmem_pool_seg_t g_pool_segs[RTMEM_POOL_MAX_SEGS];
static rtmem_pool_index_t g_pool_index[RTMEM_POOL_CLASSES];
static rtmem_pool_index_t g_pool_holes;	/* slots below n_slots without a segment */
static rtmem_extent_meta_t g_arena_meta;	/* what the side table shows for the memory of every arena */

static inline void
rtmem_pool_index_set (rtmem_pool_index_t * index, uint32_t slot, bool on)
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
rtmem_pool_index_next (const rtmem_pool_index_t * index, uint32_t slot)
{
  uint32_t w = slot / 64;
  if (slot >= RTMEM_POOL_MAX_SEGS)
    {
      return -1;
    }
  uint64_t bits = index->word[w] & (~(uint64_t) 0 << (slot % 64));
  if (bits != 0)
    {
      return (int) (w * 64 + __builtin_ctzll (bits));
    }
  w++;
  for (uint32_t t = w / 64; t < RTMEM_POOL_MAX_SEGS / 64 / 64; t++)
    {
      bits = index->top[t] & ((t == w / 64) ? (~(uint64_t) 0 << (w % 64)) : ~(uint64_t) 0);
      if (bits != 0)
	{
	  w = t * 64 + __builtin_ctzll (bits);
	  return (int) (w * 64 + __builtin_ctzll (index->word[w]));
	}
    }
  return -1;
}

/* Bit c is set when mask has 2^c free units that follow each other. */
static inline uint32_t
rtmem_pool_run_classes (uint64_t mask)
{
  uint32_t classes = (mask != 0);
  for (uint32_t c = 1; c < RTMEM_POOL_CLASSES; c++)
    {
      mask &= mask >> (1U << (c - 1));
      classes |= (uint32_t) (mask != 0) << c;
    }
  return classes;
}

static void
rtmem_pool_set_mask (uint32_t slot, uint64_t mask)
{
  uint32_t classes = rtmem_pool_run_classes (mask);
  uint32_t changed = classes ^ rtmem_pool_run_classes (g_pool_segs[slot].free_mask);

  g_pool_segs[slot].free_mask = mask;
  while (changed != 0)
    {
      uint32_t c = (uint32_t) __builtin_ctz (changed);
      rtmem_pool_index_set (&g_pool_index[c], slot, (classes >> c) & 1);
      changed &= changed - 1;
    }
}

static char *
rtmem_arena_map (size_t size, void **raw_base, size_t * raw_size)
{
  char *base = (char *) rtmem_os_mmap_aligned (size, raw_base, raw_size);
  if (base == NULL)
    {
      return NULL;
    }
  __atomic_store_n (&g_arena_meta.heap_kind, (uint8_t) RTMEM_KIND_ARENA, __ATOMIC_RELAXED);
  if (!rtmem_side_table_set_range (base, size, &g_arena_meta))
    {
      rtmem_os_munmap (*raw_base, *raw_size);
      return NULL;
    }
  return base;
}

static void
rtmem_arena_unmap (void *base, size_t size, void *raw_base, size_t raw_size)
{
  rtmem_side_table_clear_range (base, size);
  rtmem_os_munmap (raw_base, raw_size);
}

static inline uint64_t
rtmem_unit_mask (uint32_t first, uint32_t n)
{
  return ((n == RTMEM_POOL_SEG_UNITS) ? ~(uint64_t) 0 : (((uint64_t) 1 << n) - 1)) << first;
}

/* The first run of at least n free units, extended up to want; its length, 0 when there is none. */
static inline uint32_t
rtmem_pool_find_run (uint64_t mask, uint32_t n, uint32_t want, uint32_t * first)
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
  uint32_t len = (taken == 0) ? RTMEM_POOL_SEG_UNITS : (uint32_t) __builtin_ctzll (taken);
  return MIN (len, want);
}

/* The lowest segment with n free units that follow each other; one between two classes may be missed; -1: none. */
static int
rtmem_pool_find_seg (uint32_t n)
{
  uint32_t c = (n <= 1) ? 0 : 32 - (uint32_t) __builtin_clz (n - 1);
  int slot = rtmem_pool_index_next (&g_pool_index[c], 0);

  if (slot < 0 && n > 1 && (n & (n - 1)) != 0)
    {
      uint32_t first;
      slot = -1;
      for (int i = 0; i < RTMEM_POOL_TRIES; i++)
	{
	  slot = rtmem_pool_index_next (&g_pool_index[c - 1], (uint32_t) (slot + 1));
	  if (slot < 0 || rtmem_pool_find_run (g_pool_segs[slot].free_mask, n, n, &first) != 0)
	    {
	      return slot;
	    }
	}
      return -1;
    }
  return slot;
}

/*
 * rtmem_pool_take () - units for an arena, into its spare runs
 *   n_min(in): the first run must have this many units that follow each other
 *   want(in): units in all; less is given when the pool has no more and n_min is served
 */
static void
rtmem_pool_take (rtmem_arena_t * arena, uint32_t n_min, uint32_t want)
{
  struct
  {
    char *at;
    uint32_t seg;
    uint16_t first;
    uint16_t n;
  } got[RTMEM_POOL_RUNS_AT_ONCE];
  rtmem_pool_seg_t mapped = { 0, NULL, NULL, 0 };
  uint32_t need = n_min;

  while (true)
    {
      int n_got = 0;

      pthread_mutex_lock (&g_pool.mutex);
      if (mapped.base != NULL)
	{
	  int slot = rtmem_pool_index_next (&g_pool_holes, 0);
	  if (slot >= 0)
	    {
	      rtmem_pool_index_set (&g_pool_holes, (uint32_t) slot, false);
	    }
	  else if (g_pool.n_slots < RTMEM_POOL_MAX_SEGS)
	    {
	      slot = (int) g_pool.n_slots++;
	    }
	  if (slot >= 0)
	    {
	      g_pool_segs[slot] = mapped;
	      rtmem_pool_set_mask ((uint32_t) slot, ~(uint64_t) 0);
	      mapped.base = NULL;
	      g_pool.n_segs++;
	      g_pool.n_free += RTMEM_POOL_SEG_UNITS;
	    }
	}
      while (want > 0 && n_got < RTMEM_POOL_RUNS_AT_ONCE)
	{
	  /* all in one run, or else the longest runs there are */
	  uint32_t least = MAX (need, MIN (want, RTMEM_POOL_SEG_UNITS));
	  int slot = rtmem_pool_find_seg (least);
	  if (slot < 0 && need > 1)
	    {
	      least = need;
	      slot = rtmem_pool_find_seg (least);
	    }
	  for (int c = RTMEM_POOL_CLASSES - 1; slot < 0 && need == 1 && c >= 0; c--)
	    {
	      least = 1U << c;
	      slot = rtmem_pool_index_next (&g_pool_index[c], 0);
	    }
	  if (slot < 0)
	    {
	      break;
	    }
	  uint32_t first = 0;
	  uint32_t n = rtmem_pool_find_run (g_pool_segs[slot].free_mask, least, MAX (want, need), &first);
	  assert (n >= need);
	  rtmem_pool_set_mask ((uint32_t) slot, g_pool_segs[slot].free_mask & ~rtmem_unit_mask (first, n));
	  g_pool.n_free -= n;
	  got[n_got].at = g_pool_segs[slot].base + first * RTMEM_POOL_UNIT_BYTES;
	  got[n_got].seg = (uint32_t) slot;
	  got[n_got].first = (uint16_t) first;
	  got[n_got].n = (uint16_t) n;
	  n_got++;
	  want -= MIN (want, n);
	  need = 1;
	}
      pthread_mutex_unlock (&g_pool.mutex);

      /* the pages are touched after the mutex is released; the run found first is used first */
      for (int k = n_got - 1; k >= 0; k--)
	{
	  rtmem_run_t *run = (rtmem_run_t *) got[k].at;
	  run->seg = got[k].seg;
	  run->first = got[k].first;
	  run->n_units = got[k].n;
	  run->next = arena->spare;
	  arena->spare = run;
	}
      if (mapped.base != NULL)
	{
	  rtmem_arena_unmap (mapped.base, RTMEM_POOL_SEG_BYTES, mapped.raw_base, mapped.raw_size);
	  return;		/* no slot for a segment */
	}
      if (want == 0 || (n_got > 0 && n_got < RTMEM_POOL_RUNS_AT_ONCE && arena->n_units > 0))
	{
	  return;
	}
      if (n_got == RTMEM_POOL_RUNS_AT_ONCE)
	{
	  continue;
	}
      mapped.base = rtmem_arena_map (RTMEM_POOL_SEG_BYTES, &mapped.raw_base, &mapped.raw_size);
      if (mapped.base == NULL)
	{
	  return;
	}
    }
}

/*
 * rtmem_pool_put () - runs go back; a segment that becomes empty is returned to the system only above the limit
 */
static void
rtmem_pool_put (const rtmem_run_t * runs, int n_runs)
{
  rtmem_pool_seg_t gone[RTMEM_POOL_RUNS_AT_ONCE];
  int n_gone = 0;

  assert (n_runs <= RTMEM_POOL_RUNS_AT_ONCE);
  pthread_mutex_lock (&g_pool.mutex);
  for (int k = 0; k < n_runs; k++)
    {
      rtmem_pool_seg_t *seg = &g_pool_segs[runs[k].seg];
      uint64_t mask = rtmem_unit_mask (runs[k].first, runs[k].n_units);

      assert ((seg->free_mask & mask) == 0);
      mask |= seg->free_mask;
      g_pool.n_free += runs[k].n_units;
      if (mask == ~(uint64_t) 0
	  && (g_pool.n_segs * RTMEM_POOL_SEG_BYTES + __atomic_load_n (&g_pool.own_bytes, __ATOMIC_RELAXED)
	      > g_pool.keep_bytes))
	{
	  gone[n_gone++] = *seg;
	  mask = 0;
	  g_pool.n_segs--;
	  g_pool.n_free -= RTMEM_POOL_SEG_UNITS;
	  rtmem_pool_index_set (&g_pool_holes, runs[k].seg, true);
	}
      rtmem_pool_set_mask (runs[k].seg, mask);
    }
  pthread_mutex_unlock (&g_pool.mutex);

  for (int k = 0; k < n_gone; k++)
    {
      rtmem_arena_unmap (gone[k].base, RTMEM_POOL_SEG_BYTES, gone[k].raw_base, gone[k].raw_size);
    }
}

/*
 * rtmem_set_pool_limit () - how much the pool may hold in empty segments and segments in use before it returns memory
 */
void
rtmem_set_pool_limit (size_t limit_bytes)
{
  pthread_mutex_lock (&g_pool.mutex);
  g_pool.keep_bytes = limit_bytes;
  pthread_mutex_unlock (&g_pool.mutex);
}

/*
 * rtmem_get_pool_bytes () - what the pool holds, free units included
 *   free_bytes(out): the free units; read without the mutex, so the two may be of different moments
 *
 * Note: the pool is a shared cache with a limit of its own: it is not part of the runtime memory that is limited.
 */
size_t
rtmem_get_pool_bytes (size_t * free_bytes)
{
  *free_bytes = __atomic_load_n (&g_pool.n_free, __ATOMIC_RELAXED) * RTMEM_POOL_UNIT_BYTES;
  return __atomic_load_n (&g_pool.n_segs, __ATOMIC_RELAXED) * RTMEM_POOL_SEG_BYTES
    + __atomic_load_n (&g_pool.own_bytes, __ATOMIC_RELAXED);
}

static inline uint32_t
rtmem_arena_units (size_t bytes)
{
  return (uint32_t) ((bytes + sizeof (rtmem_run_t) + RTMEM_POOL_UNIT_BYTES - 1) / RTMEM_POOL_UNIT_BYTES);
}

/* A block over a segment. */
static void *
rtmem_arena_alloc_own (rtmem_arena_t * arena, size_t size)
{
  void *raw_base;
  size_t raw_size;
  size_t map = rtmem_align_up (size + sizeof (rtmem_run_t) + sizeof (rtmem_own_map_t), RTMEM_GRANULE_SIZE);
  char *base = rtmem_arena_map (map, &raw_base, &raw_size);

  if (base == NULL)
    {
      return NULL;
    }
  rtmem_run_t *run = (rtmem_run_t *) base;
  rtmem_own_map_t *own = (rtmem_own_map_t *) (base + map - sizeof (rtmem_own_map_t));
  own->raw_base = raw_base;
  own->raw_size = raw_size;
  run->n_units = 0;
  run->seg = (uint32_t) (map >> RTMEM_GRANULE_SHIFT);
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
  __atomic_fetch_add (&g_pool.own_bytes, map, __ATOMIC_RELAXED);
  return run + 1;
}

static void rtmem_arena_return_unused (rtmem_arena_t * arena);

static void *
rtmem_arena_get (rtmem_arena_t * arena, size_t size, size_t align)
{
#if !defined (NDEBUG)
  if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
    {
      void **blocks = (void **) realloc (arena->sys_blocks, (arena->n_sys_blocks + 1) * sizeof (void *));
      void *p = (blocks != NULL) ? malloc (size) : NULL;
      if (blocks != NULL)
	{
	  arena->sys_blocks = blocks;
	}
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
  size = rtmem_align_up (size, 8);

  char *p = (char *) rtmem_align_up ((size_t) arena->pos, align);
  if (__builtin_expect (arena->end - p >= (ptrdiff_t) size && arena->pos != NULL, 1))
    {
      arena->pos = p + size;
      return p;
    }
  p = (char *) rtmem_align_up ((size_t) arena->left_pos, align);
  if (arena->left_pos != NULL && arena->left_end - p >= (ptrdiff_t) size)
    {
      arena->left_pos = p + size;
      return p;
    }
  if (rtmem_arena_units (size) > RTMEM_POOL_SEG_UNITS)
    {
      p = (char *) rtmem_arena_alloc_own (arena, size);
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return p;
    }

  /* the next run: one taken ahead that the block fits, or a new one */
  rtmem_run_t **link = &arena->spare;
  while (*link != NULL && (*link)->n_units * RTMEM_POOL_UNIT_BYTES < size + sizeof (rtmem_run_t))
    {
      link = &(*link)->next;
    }
  if (*link == NULL)
    {
      uint32_t n = rtmem_arena_units (size);
      rtmem_run_t *before = arena->spare;
      arena->spare = NULL;
      rtmem_pool_take (arena, n, MAX (n, arena->n_units / 4 + 1));
      link = &arena->spare;
      while (*link != NULL && (*link)->n_units < n)
	{
	  link = &(*link)->next;
	}
      rtmem_run_t **last = &arena->spare;
      while (*last != NULL)
	{
	  last = &(*last)->next;
	}
      *last = before;
      if (*link == NULL || (*link)->n_units < n)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
    }
  rtmem_run_t *run = *link;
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
  arena->end = (char *) run + run->n_units * RTMEM_POOL_UNIT_BYTES;
  return p;
}

/*
 * rtmem_arena_alloc () -
 *   align(in): 8 or 16
 */
void *
rtmem_arena_alloc (rtmem_arena_t * arena, size_t size, size_t align)
{
  assert (!arena->closed);	/* what is added after the build would pile up with every execution */
  return rtmem_arena_get (arena, size, align);
}

/*
 * rtmem_arena_extend () - memory for a part of the object that is built later, once in the object's life
 *
 * Note: the threads of one execution may build different parts at the same time.
 */
void *
rtmem_arena_extend (rtmem_arena_t * arena, size_t size)
{
  assert (arena->closed);
  pthread_mutex_lock (&arena->mutex);
  size_t before = arena->n_units * RTMEM_POOL_UNIT_BYTES + arena->own_bytes;
  void *p = rtmem_arena_get (arena, size, RTMEM_ALIGN);
  rtmem_arena_return_unused (arena);
  arena->held += arena->n_units * RTMEM_POOL_UNIT_BYTES + arena->own_bytes - before;
  pthread_mutex_unlock (&arena->mutex);
  return p;
}

/* Gives back the pool's runs of a chain and unmaps the others. */
static void
rtmem_arena_put_chain (rtmem_run_t * chain)
{
  rtmem_run_t batch[RTMEM_POOL_RUNS_AT_ONCE];
  int n = 0;

  while (chain != NULL)
    {
      rtmem_run_t *next = chain->next;
      if (chain->n_units == 0)
	{
	  size_t map = (size_t) chain->seg << RTMEM_GRANULE_SHIFT;
	  rtmem_own_map_t own = *(rtmem_own_map_t *) ((char *) chain + map - sizeof (rtmem_own_map_t));
	  rtmem_arena_unmap (chain, map, own.raw_base, own.raw_size);
	  __atomic_fetch_sub (&g_pool.own_bytes, map, __ATOMIC_RELAXED);
	}
      else
	{
	  batch[n++] = *chain;
	}
      if (n == RTMEM_POOL_RUNS_AT_ONCE || (next == NULL && n > 0))
	{
	  rtmem_pool_put (batch, n);
	  n = 0;
	}
      chain = next;
    }
}

/* The units after the last block and those taken ahead go back. */
static void
rtmem_arena_return_unused (rtmem_arena_t * arena)
{
  if (arena->pos != NULL)
    {
      rtmem_run_t *run = arena->runs;
      uint32_t used = (uint32_t) (((size_t) (arena->pos - (char *) run) + RTMEM_POOL_UNIT_BYTES - 1)
				  / RTMEM_POOL_UNIT_BYTES);
      if (used < run->n_units)
	{
	  rtmem_run_t *rest = (rtmem_run_t *) ((char *) run + used * RTMEM_POOL_UNIT_BYTES);
	  rest->seg = run->seg;
	  rest->first = (uint16_t) (run->first + used);
	  rest->n_units = (uint16_t) (run->n_units - used);
	  rest->next = arena->spare;
	  arena->spare = rest;
	  arena->n_units -= rest->n_units;
	  run->n_units = (uint16_t) used;
	  arena->end = (char *) run + used * RTMEM_POOL_UNIT_BYTES;
	}
    }
  rtmem_arena_put_chain (arena->spare);
  arena->spare = NULL;
}

/*
 * rtmem_arena_create () -
 *   expected_bytes(in): what the object is expected to need, RTMEM_ARENA_HEAD_BYTES included; its units are taken
 *			 from the pool at once
 */
rtmem_arena_t *
rtmem_arena_create (size_t expected_bytes)
{
  rtmem_arena_t building = { };	/* the arena is its own first block */

#if !defined (NDEBUG)
  if (!prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
#endif
    {
      rtmem_pool_take (&building, 1, (uint32_t) ((MAX (expected_bytes, 1) + RTMEM_POOL_UNIT_BYTES - 1)
							/ RTMEM_POOL_UNIT_BYTES));
    }
  rtmem_arena_t *arena = (rtmem_arena_t *) rtmem_arena_get (&building, sizeof (rtmem_arena_t), RTMEM_ALIGN);
  if (arena == NULL)
    {
      rtmem_arena_put_chain (building.spare);
#if !defined (NDEBUG)
      free (building.sys_blocks);
#endif
      return NULL;
    }
  *arena = building;
  pthread_mutex_init (&arena->mutex, NULL);
  return arena;
}

/*
 * rtmem_arena_close () - the object is built and is only read from here on; units that were not used go back
 */
void
rtmem_arena_close (rtmem_arena_t * arena)
{
  assert (!arena->closed);
  arena->closed = true;
  rtmem_arena_return_unused (arena);
  arena->held += arena->n_units * RTMEM_POOL_UNIT_BYTES + arena->own_bytes;
}

/* What the arena took: whole units and mappings, their unused ends included. */
size_t
rtmem_arena_get_held_bytes (const rtmem_arena_t * arena)
{
  return arena->held;
}

void
rtmem_arena_destroy (rtmem_arena_t * arena)
{
  if (!arena->closed)
    {
      rtmem_arena_close (arena);	/* the build failed */
    }
  pthread_mutex_destroy (&arena->mutex);

  rtmem_run_t *runs = arena->runs;	/* the arena goes with its first run */
#if !defined (NDEBUG)
  void **sys_blocks = arena->sys_blocks;
  size_t n_sys_blocks = arena->n_sys_blocks;
  for (size_t i = 0; i < n_sys_blocks; i++)
    {
      free (sys_blocks[i]);
    }
  free (sys_blocks);
  for (rtmem_run_t * run = runs; run != NULL; run = run->next)
    {
      memset ((void *) (run + 1), RTMEM_POISON_BYTE,
	      (run->n_units == 0 ? ((size_t) run->seg << RTMEM_GRANULE_SHIFT) - sizeof (rtmem_own_map_t)
	       : run->n_units * RTMEM_POOL_UNIT_BYTES) - sizeof (rtmem_run_t));
    }
#endif
  rtmem_arena_put_chain (runs);
}

/* ==========================================================================
 * Segment-Backed Tunable Work Buffers (not counted into untunable)
 * ========================================================================== */

void *
rtmem_workbuf_alloc (size_t size, size_t gap_from, size_t gap_to)
{
  if (size == 0)
    {
      return NULL;
    }
  if (__builtin_expect (size > RTMEM_MAX_ALLOC_SIZE, 0))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  size_t map_sz = rtmem_align_up (size, RTMEM_GRANULE_SIZE);
  size_t gap_bytes = gap_to - gap_from;
  assert (gap_from <= gap_to && gap_to <= map_sz && ((gap_from | gap_to) & RTMEM_GRANULE_MASK) == 0);
  rtmem_heap_t *heap = rtmem_current_thread_heap ();
  rtmem_give_back_before_growth (heap, NULL, map_sz - gap_bytes);
  if (heap != NULL && map_sz <= RTMEM_MAX_SEG_BYTES)
    {
      rtmem_extent_meta_t *meta =
	rtmem_carve_extent (map_sz, &heap->segments_head, &heap->next_seg_bytes, &heap->freeable_bytes,
			    NULL, NULL, heap, RTMEM_KIND_WORKBUF, (uint32_t) (gap_from >> RTMEM_GRANULE_SHIFT),
			    (uint32_t) (gap_bytes >> RTMEM_GRANULE_SHIFT));
      if (meta == NULL)
	{
	  return NULL;
	}
      meta->owner_heap = heap;
#if !defined (NDEBUG)
      meta->owner_tid = (heap->owner_tid != 0) ? heap->owner_tid : rtmem_self_tid ();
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
  rtmem_add_workbuf ((int64_t) (map_sz - gap_bytes), rtmem_heap_stripe (heap));
  if (heap != NULL)
    {
      rtmem_check_growth_fast (heap->account, map_sz - gap_bytes);
    }
  return p;
#else
  return malloc (size);
#endif
}

/*
 * rtmem_workbuf_shrink_gap () - the owner of a work buffer is about to write taken_bytes more of it
 *
 * Note: A worker of a parallel sort does this for a buffer that the leader took. It is the only one that uses the buffer
 *       then, and the leader gives the buffer back after the worker has ended.
 */
void
rtmem_workbuf_shrink_gap (void *ptr, size_t gap_from, size_t gap_to, size_t taken_bytes)
{
  rtmem_heap_t *heap = rtmem_current_thread_heap ();
  rtmem_give_back_before_growth (heap, NULL, taken_bytes);
  rtmem_extent_meta_t *meta = rtmem_side_table_lookup (ptr);
  if (meta != NULL && meta->heap_kind == RTMEM_KIND_WORKBUF)
    {
      assert (meta->base == ptr);
      meta->gap_granule_offset = (uint32_t) (gap_from >> RTMEM_GRANULE_SHIFT);
      meta->gap_granules = (uint32_t) ((gap_to - gap_from) >> RTMEM_GRANULE_SHIFT);
    }
  rtmem_add_workbuf ((int64_t) taken_bytes, rtmem_heap_stripe (heap));
  if (heap != NULL)
    {
      rtmem_check_growth_fast (heap->account, taken_bytes);
    }
}

void
rtmem_workbuf_free (void *ptr, size_t size, size_t gap_bytes)
{
  if (ptr == NULL)
    {
      return;
    }
  rtmem_extent_meta_t *meta = rtmem_side_table_lookup (ptr);
  if (meta != NULL && meta->heap_kind == RTMEM_KIND_WORKBUF)
    {
      rtmem_heap_t *heap = meta->owner_heap;
      assert (heap != NULL && meta->owner_tid == rtmem_self_tid ());
      bool pressure = rtmem_under_pressure_fast () || (heap->seen_reclaim_epoch != rtmem_get_reclaim_epoch ());
      rtmem_return_extent (meta, &heap->workbufs_head, &heap->segments_head, &heap->freeable_bytes,
			   NULL, NULL, RTMEM_RETAIN_CAP, pressure, heap);
      return;
    }

#if !defined (WINDOWS)
  if (size == 0 || size > RTMEM_MAX_ALLOC_SIZE)
    {
      assert (size <= RTMEM_MAX_ALLOC_SIZE);
      return;
    }
  size_t map_sz = rtmem_align_up (size, RTMEM_GRANULE_SIZE);
  (void) munmap (ptr, map_sz);
  rtmem_add_workbuf (-((int64_t) (map_sz - gap_bytes)), rtmem_heap_stripe (NULL));
#else
  (void) size;
  free (ptr);
#endif
}

#else /* CS_MODE */
static void
rtmem_qctx_drop_warm_inline_shard (rtmem_query_ctx_t *, rtmem_heap_t *)
{
}

static inline void *
rtmem_qctx_alloc (rtmem_query_ctx_t *, size_t)
{
  assert (false);
  return NULL;
}

static inline void *
rtmem_arena_alloc (rtmem_arena_t *, size_t, size_t)
{
  assert (false);
  return NULL;
}
#endif /* CS_MODE */

/* ==========================================================================
 * Unified Entry Points: rtmem_alloc / rtmem_realloc / rtmem_free
 * ========================================================================== */

static RTMEM_NOINLINE_COLD void *
rtmem_alloc_slow (UINTPTR heap_id, size_t size)
{
  if (size == 0)
    {
      return NULL;
    }
  if (__builtin_expect (size > RTMEM_MAX_ALLOC_SIZE, 0))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  if (heap_id == 0)
    {
      void *p = malloc (size);
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return p;
    }
#if !defined (NDEBUG)
  if (heap_id == RTMEM_SYS_MALLOC_ID)
    {
      void *p = malloc (size);
      if (p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return p;
    }
#endif
  if (rtmem_is_arena_heap_id (heap_id))
    {
      return rtmem_arena_alloc (rtmem_heap_id_to_arena (heap_id), size, RTMEM_ALIGN);
    }
  return rtmem_qctx_alloc (rtmem_heap_id_to_qctx (heap_id), size);
}

void *
rtmem_alloc (UINTPTR heap_id, size_t size)
{
  if (__builtin_expect (size == 0 || heap_id == 0 || (heap_id & RTMEM_QCTX_TAG_BIT) != 0, 0))
    {
      return rtmem_alloc_slow (heap_id, size);
    }
  return rtmem_heap_alloc_internal ((rtmem_heap_t *) heap_id, size);
}

static RTMEM_NOINLINE_COLD void
rtmem_free_tl_empty_pressure_slow (rtmem_heap_t * heap, rtmem_extent_meta_t * meta)
{
  rtmem_return_extent (meta, &heap->extents_head, &heap->segments_head, &heap->freeable_bytes,
		       &heap->untunable_bytes, heap->account, RTMEM_RETAIN_CAP, true, NULL);
  rtmem_heap_sync_first_ext (heap);
  if (rtmem_heap_is_long_lived (heap))
    {
      heap->empty_extent = NULL;
    }
}

/*
 * rtmem_heap_free_chunk () - give a chunk back to the thread heap that owns it, on the thread of that heap
 *   return: true when its extent is empty now and in no free list: rtmem_heap_empty_extent () must follow
 */
static inline bool
rtmem_heap_free_chunk (rtmem_heap_t * heap, void *ptr)
{
  rtmem_chunk_hdr_t *hdr = ((rtmem_chunk_hdr_t *) ptr) - 1;
  size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  bool ext_empty = rtmem_chunk_release (&heap->fl, hdr);
  assert (heap->live_chunks > 0 && heap->live_bytes >= csz);
  heap->live_chunks--;
  heap->live_bytes -= csz;
  return ext_empty;
}

/*
 * rtmem_heap_empty_extent () - keep an extent that just became empty for the next request, or return it under pressure
 *
 * Note: A long-lived heap keeps one, so that a buffer that comes and goes does not take its extent each time. A second one
 *       goes back to its segment, which stays resident until the end of the statement: a loader that frees the objects
 *       of each flush takes as much again for the next ones.
 */
static inline void
rtmem_heap_empty_extent (rtmem_heap_t * heap, rtmem_extent_meta_t * meta)
{
  if (__builtin_expect (!rtmem_under_pressure_fast () && heap->seen_reclaim_epoch == rtmem_get_reclaim_epoch (), 1))
    {
      if (rtmem_heap_is_long_lived (heap))
	{
	  rtmem_extent_meta_t *kept = heap->empty_extent;
	  if (kept != NULL && kept != meta && rtmem_extent_is_empty (kept))
	    {
	      rtmem_return_extent (meta, &heap->extents_head, &heap->segments_head, &heap->freeable_bytes,
				   &heap->untunable_bytes, heap->account, SIZE_MAX, false, heap);
	      rtmem_heap_sync_first_ext (heap);
	      return;
	    }
	  heap->empty_extent = meta;
	}
      rtmem_fl_reinsert_extent (&heap->fl, meta->base);
    }
  else
    {
      rtmem_free_tl_empty_pressure_slow (heap, meta);
    }
}

/*
 * rtmem_free_thread_local () - free a chunk of a RTMEM_KIND_THREAD_LOCAL extent
 */
static inline void
rtmem_free_thread_local (rtmem_extent_meta_t * meta, void *ptr)
{
  rtmem_heap_t *heap = meta->owner_heap;
  assert (heap != NULL && rtmem_extent_is_mine (meta) && heap->owner_tid == rtmem_self_tid ());

  if (__builtin_expect (rtmem_heap_free_chunk (heap, ptr), 0))
    {
      rtmem_heap_empty_extent (heap, meta);
    }
}

static RTMEM_NOINLINE_COLD bool
rtmem_free_slow (UINTPTR heap_id, void *ptr)
{
  if (heap_id == 0)
    {
      free (ptr);
      return false;
    }
#if !defined (NDEBUG)
  if (heap_id == RTMEM_SYS_MALLOC_ID
      || (rtmem_is_qctx_heap_id (heap_id) && rtmem_heap_id_to_qctx (heap_id)->use_sys_malloc))
    {
      rtmem_sys_node_t *n = rtmem_sys_qctx_remove_ptr (ptr);
      if (n != NULL)
	{
#if defined (RTMEM_TRACK_QCTX)
	  rtmem_qctx_untrack (n->qctx, ptr);
#endif
	  __atomic_fetch_sub (&n->qctx->sys_live_chunks, 1, __ATOMIC_RELAXED);
	  __atomic_fetch_sub (&n->qctx->sys_live_bytes, (int64_t) n->size, __ATOMIC_RELAXED);
	  free (ptr);
	  free (n);
	  return false;
	}
      free (ptr);
      return true;
    }
#endif

  rtmem_extent_meta_t *meta = rtmem_side_table_lookup (ptr);

  if (rtmem_is_arena_heap_id (heap_id))
    {
      /* the memory goes with the arena */
      assert (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC)
	      || (meta != NULL && meta->heap_kind != RTMEM_KIND_THREAD_LOCAL));
      return false;
    }

  if (__builtin_expect (meta == NULL, 0))
    {
#if !defined (NDEBUG)
      if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
	{
	  free (ptr);
	  return true;
	}
      assert (!"non-rtmem (malloc) pointer passed to db_private_free with heap_id != 0");
#endif
      free (ptr);
      return false;
    }

  if (meta->heap_kind == RTMEM_KIND_THREAD_LOCAL)
    {
      rtmem_free_thread_local (meta, ptr);
      return true;
    }

#if !defined (CS_MODE)
  if (meta->heap_kind == RTMEM_KIND_QUERY_CTX)
    {
      rtmem_qctx_shard_t *shard = meta->qctx_shard;
      assert (shard != NULL);
      rtmem_query_ctx_t *qctx = shard->qctx;
      assert (__atomic_load_n (&qctx->destroyed, __ATOMIC_ACQUIRE) == 0);
#if defined (RTMEM_TRACK_QCTX)
      rtmem_qctx_untrack (qctx, ptr);
#endif

      rtmem_chunk_hdr_t *hdr = ((rtmem_chunk_hdr_t *) ptr) - 1;
      assert ((hdr->size_and_flags & RTMEM_FLAG_IN_USE) != 0);

      rtmem_heap_t *cur_heap =
	(heap_id > RTMEM_SYS_MALLOC_ID && (heap_id & RTMEM_QCTX_TAG_BIT) == 0) ? (rtmem_heap_t *) heap_id
	: rtmem_current_thread_heap ();
      uint64_t self = rtmem_tid_from_heap (cur_heap);
      if (__builtin_expect (__atomic_load_n (&shard->owner_tid, __ATOMIC_ACQUIRE) == self, 1))
	{
	  size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
	  bool ext_empty = rtmem_chunk_release (&shard->fl, hdr);
	  assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= csz);
	  shard->local_live_chunks--;
	  shard->local_live_bytes -= csz;

	  if (__builtin_expect (ext_empty, 0))
	    {
	      /* The thread allocates from its last shard only: an empty extent of one it adopted would wait for the end. */
	      if (rtmem_shard_gives_empty_extent (shard, meta)
		  || (cur_heap != NULL && cur_heap->last_qctx == qctx && cur_heap->last_shard != shard))
		{
		  rtmem_shard_return_empty_extent (shard, meta);
		}
	      else
		{
		  rtmem_fl_reinsert_extent (&shard->fl, meta->base);
		}
	    }
	}
      else
	{
	  assert ((hdr->size_and_flags & RTMEM_FLAG_REMOTE) == 0);
	  /* only this thread writes the word while the chunk is in use */
	  __atomic_store_n (&hdr->size_and_flags, hdr->size_and_flags | RTMEM_FLAG_REMOTE, __ATOMIC_RELAXED);
	  rtmem_remote_node_t *rn = rtmem_chunk_rnode (hdr);
	  rtmem_chunk_hdr_t *old = __atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED);
	  do
	    {
	      rn->next = old;
	    }
	  while (!__atomic_compare_exchange_n (&shard->remote_free, &old, hdr, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
	}
      return false;
    }

  if (meta->heap_kind == RTMEM_KIND_ARENA)
    {
      return false;
    }

  assert (meta->heap_kind == RTMEM_KIND_LARGE);
  if (meta->qctx_shard != NULL)
    {
      rtmem_qctx_shard_t *shard = meta->qctx_shard;
#if defined (RTMEM_TRACK_QCTX)
      rtmem_qctx_untrack (shard->qctx, ptr);
#endif
      rtmem_heap_t *cur_heap =
	(heap_id > RTMEM_SYS_MALLOC_ID && (heap_id & RTMEM_QCTX_TAG_BIT) == 0) ? (rtmem_heap_t *) heap_id
	: rtmem_current_thread_heap ();
      uint64_t self = rtmem_tid_from_heap (cur_heap);
      if (__builtin_expect (__atomic_load_n (&shard->owner_tid, __ATOMIC_ACQUIRE) == self, 1))
	{
	  /* the thread allocates from its last shard only */
	  rtmem_free_large (meta, cur_heap, cur_heap != NULL && cur_heap->last_qctx == shard->qctx
			    && cur_heap->last_shard != shard);
	}
      else
	{
	  rtmem_extent_meta_t *old = __atomic_load_n (&shard->remote_large_free, __ATOMIC_RELAXED);
	  do
	    {
	      meta->owner_heap = (rtmem_heap_t *) old;
	    }
	  while (!__atomic_compare_exchange_n (&shard->remote_large_free, &old, meta, 1,
					       __ATOMIC_RELEASE, __ATOMIC_RELAXED));
	}
      return false;
    }
#endif /* !CS_MODE */

  assert (meta->heap_kind == RTMEM_KIND_LARGE && meta->owner_heap != NULL && rtmem_extent_is_mine (meta));
  rtmem_free_large (meta, meta->owner_heap, false);
  return true;
}

/*
 * rtmem_free_older_extent () - free under a thread heap what is not in its newest extent
 *
 * Note: A heap that grew frees most of its chunks here, so it is not cold; it is not inlined either, for the registers
 *       it needs would be saved by every free.
 */
static RTMEM_NOINLINE bool
rtmem_free_older_extent (UINTPTR heap_id, void *ptr)
{
  rtmem_extent_meta_t *meta = rtmem_side_table_lookup (ptr);
  if (__builtin_expect (meta != NULL && meta->heap_kind == RTMEM_KIND_THREAD_LOCAL, 1))
    {
      rtmem_free_thread_local (meta, ptr);
      return true;
    }
  return rtmem_free_slow (heap_id, ptr);
}

bool
rtmem_free (UINTPTR heap_id, void *ptr)
{
  if (__builtin_expect (ptr == NULL, 0))
    {
      return false;
    }
  if (__builtin_expect (heap_id != 0 && (heap_id & RTMEM_QCTX_TAG_BIT) == 0, 1))
    {
      rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
      if (__builtin_expect ((uintptr_t) ((char *) ptr - (char *) heap->first_ext_lo) < heap->first_ext_span, 1))
	{
	  assert (heap->extents_head != NULL && heap->extents_head->heap_kind == RTMEM_KIND_THREAD_LOCAL
		  && heap->extents_head->owner_heap == heap
		  && (char *) heap->extents_head->base + sizeof (rtmem_chunk_hdr_t) == (char *) heap->first_ext_lo
		  && rtmem_extent_is_mine (heap->extents_head) && heap->owner_tid == rtmem_self_tid ());
	  if (__builtin_expect (rtmem_heap_free_chunk (heap, ptr), 0))
	    {
	      rtmem_heap_empty_extent (heap, heap->extents_head);
	    }
	  return true;
	}
      return rtmem_free_older_extent (heap_id, ptr);
    }
  return rtmem_free_slow (heap_id, ptr);
}

#if !defined (NDEBUG) && !defined (CS_MODE)
bool
rtmem_ptr_is_thread_local (UINTPTR heap_id, const void *ptr)
{
  if (ptr == NULL || heap_id == 0)
    {
      return false;
    }
  if (heap_id == RTMEM_SYS_MALLOC_ID
      || (rtmem_is_qctx_heap_id (heap_id) && rtmem_heap_id_to_qctx (heap_id)->use_sys_malloc))
    {
      return !rtmem_sys_qctx_contains_ptr (ptr);
    }
  rtmem_extent_meta_t *meta = rtmem_side_table_lookup (ptr);
  return (meta != NULL && meta->qctx_shard == NULL && meta->heap_kind != RTMEM_KIND_ARENA);
}
#endif /* !NDEBUG && !CS_MODE */

void *
rtmem_realloc (UINTPTR heap_id, void *ptr, size_t new_size)
{
  if (ptr == NULL)
    {
      return rtmem_alloc (heap_id, new_size);
    }
  if (new_size == 0)
    {
      (void) rtmem_free (heap_id, ptr);
      return NULL;
    }
  if (__builtin_expect (new_size > RTMEM_MAX_ALLOC_SIZE, 0))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
      return NULL;
    }
  if (heap_id == 0)
    {
      void *np = realloc (ptr, new_size);
      if (np == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	}
      return np;
    }
#if !defined (NDEBUG)
  if (heap_id == RTMEM_SYS_MALLOC_ID
      || (rtmem_is_qctx_heap_id (heap_id) && rtmem_heap_id_to_qctx (heap_id)->use_sys_malloc))
    {
      rtmem_sys_node_t *old_n = rtmem_sys_qctx_remove_ptr (ptr);
#if defined (RTMEM_TRACK_QCTX)
      /* locked over the realloc: another thread may get the old address at once, and would track it before the move */
      rtmem_query_ctx_t *tracked_qctx = (old_n != NULL && old_n->qctx->tracker != NULL) ? old_n->qctx : NULL;
      if (tracked_qctx != NULL)
	{
	  pthread_mutex_lock (&tracked_qctx->track_lock);
	}
#endif
      void *np = realloc (ptr, new_size);
#if defined (RTMEM_TRACK_QCTX)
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
	      rtmem_sys_qctx_insert (old_n);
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
	  rtmem_sys_qctx_insert (old_n);
	}
      return np;
    }
#endif

  rtmem_extent_meta_t *meta = rtmem_side_table_lookup (ptr);
  if (__builtin_expect (meta == NULL, 0))
    {
#if !defined (NDEBUG)
      assert (!"non-rtmem pointer passed to rtmem_realloc with heap_id != 0");
#endif
      void *np = realloc (ptr, new_size);
      if (np == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	}
      return np;
    }

  assert (meta->heap_kind != RTMEM_KIND_ARENA);	/* an arena does not know the size of a block */
  size_t old_payload = 0;
  if (meta->heap_kind == RTMEM_KIND_LARGE)
    {
      old_payload = meta->size;
      if (new_size <= meta->size && new_size > RTMEM_LARGE_THRESHOLD / 2U)
	{
	  return ptr;
	}
    }
  else
    {
      rtmem_chunk_hdr_t *hdr = ((rtmem_chunk_hdr_t *) ptr) - 1;
      old_payload = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK) - sizeof (rtmem_chunk_hdr_t);
      if (new_size <= old_payload)
	{
	  return ptr;
	}
    }

  void *new_ptr;
  if (meta->qctx_shard != NULL)
    {
      new_ptr = rtmem_qctx_alloc (meta->qctx_shard->qctx, new_size);
    }
  else
    {
      UINTPTR origin_heap_id = (meta->owner_heap != NULL) ? (UINTPTR) meta->owner_heap : heap_id;
      new_ptr = rtmem_alloc (origin_heap_id, new_size);
    }
  if (new_ptr == NULL)
    {
      return NULL;
    }
  memcpy (new_ptr, ptr, (old_payload < new_size) ? old_payload : new_size);
#if defined (RTMEM_TRACK_QCTX)
  if (meta->qctx_shard != NULL && meta->qctx_shard->qctx->tracker != NULL)
    {
      /* the new block keeps the origin of the old one */
      rtmem_query_ctx_t *qctx = meta->qctx_shard->qctx;
      pthread_mutex_lock (&qctx->track_lock);
      qctx->tracker->inherit_origin (ptr, new_ptr);
      pthread_mutex_unlock (&qctx->track_lock);
    }
#endif
  (void) rtmem_free (heap_id, ptr);
  return new_ptr;
}
