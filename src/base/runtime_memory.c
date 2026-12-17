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
 * runtime_memory.c - Thread-local runtime memory allocator, 2-level address
 *                    side table, segregated freelist with boundary-tag
 *                    coalescing, hierarchical subheaps, LIFO scratch stack,
 *                    and lock-free sharded query-lifetime contexts (query_ctx).
 */

#include "config.h"

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if !defined (WINDOWS)
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "runtime_memory.h"
#include "work_memory.h"
#include "error_manager.h"
#include "system_parameter.h"
#if defined (SERVER_MODE)
#include "thread_entry.hpp"
#include "thread_manager.hpp"	/* for thread_get_thread_entry_info */
#endif

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* ==========================================================================
 * Constants & Tunables
 * ========================================================================== */

#define RTMEM_GRANULE_SHIFT       16U
#define RTMEM_GRANULE_SIZE        ((size_t) 1U << RTMEM_GRANULE_SHIFT)	/* 64 KiB */
#define RTMEM_GRANULE_MASK        (RTMEM_GRANULE_SIZE - 1U)

#define RTMEM_MIN_SEG_BYTES       ((size_t) 512U * 1024U)	/* 512 KiB */
#define RTMEM_MAX_SEG_BYTES       ((size_t) 256U * 1024U * 1024U)	/* 256 MiB */

#define RTMEM_MIN_EXTENT_BYTES    ((size_t) 64U * 1024U)	/* 64 KiB */
#define RTMEM_MAX_EXTENT_BYTES    ((size_t) 1024U * 1024U)	/* 1 MiB */
#define RTMEM_DIRECT_THRESHOLD    ((size_t) 1024U * 1024U)	/* > 1 MiB -> direct mmap */

#define RTMEM_DECOMMIT_MIN_GRAN   4U	/* 256 KiB minimum OS decommit batch */
#define RTMEM_DEFAULT_RETAIN_CAP  ((size_t) 5U * 1024U * 1024U)	/* 5 MiB */
#define RTMEM_MIN_RETAIN_CAP      ((size_t) 1U * 1024U * 1024U)	/* 1 MiB */
#define RTMEM_IDLE_RETAIN_CAP     ((size_t) 64U * 1024U)	/* 64 KiB on worker-pool idle return */

#define RTMEM_SCRATCH_SLAB_BYTES  ((size_t) 64U * 1024U)	/* 64 KiB scratch slab */
#define RTMEM_REQ_LEAK_WARN_BYTES ((size_t) 1U * 1024U * 1024U)	/* optdebug warn threshold */

#define RTMEM_NUM_BINS            32U
#define RTMEM_ALIGN               16U
#define RTMEM_MIN_CHUNK_BYTES     32U	/* 16B header + 16B min payload */

#define RTMEM_FLAG_IN_USE         ((uint64_t) 0x1U)
#define RTMEM_FLAG_SENTINEL       ((uint64_t) 0x2U)
#define RTMEM_FLAG_REMOTE         ((uint64_t) 0x4U)
#define RTMEM_FLAGS_MASK          ((uint64_t) 0xFU)
#define RTMEM_SIZE_MASK           (~RTMEM_FLAGS_MASK)

#define RTMEM_GRAN_FREE_RESIDENT  0U
#define RTMEM_GRAN_USED           1U
#define RTMEM_GRAN_DECOMMITTED    2U

#define RTMEM_KIND_THREAD_LOCAL   1U
#define RTMEM_KIND_QUERY_CTX      2U
#define RTMEM_KIND_DIRECT_MMAP    3U

#define RTMEM_L1_SIZE             65536U
#define RTMEM_L2_SIZE             65536U

#if !defined (NDEBUG)
#define RTMEM_POISON_BYTE         0xDD
#endif

/* ==========================================================================
 * Core Data Structures
 * ========================================================================== */

typedef struct rtmem_chunk_hdr
{
  uint64_t prev_size;
  uint64_t size_and_flags;
} rtmem_chunk_hdr_t;

typedef struct rtmem_free_node
{
  rtmem_chunk_hdr_t *prev;
  rtmem_chunk_hdr_t *next;
} rtmem_free_node_t;

typedef struct rtmem_remote_node
{
  rtmem_chunk_hdr_t *next;
} rtmem_remote_node_t;

typedef struct rtmem_freelist
{
  uint32_t nonempty_mask;
  rtmem_chunk_hdr_t *bins[RTMEM_NUM_BINS];
} rtmem_freelist_t;

typedef struct rtmem_segment rtmem_segment_t;
typedef struct rtmem_extent_meta rtmem_extent_meta_t;

struct rtmem_segment
{
  void *base;
  size_t size;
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
  uint8_t is_qctx_direct;
  uint16_t pad;
  uint32_t seg_granule_offset;
  uint32_t seg_granule_count;
  uint32_t live_chunks;
  void *base;
  size_t size;			/* total mapped/carved size (multiple of 64 KiB) */
  size_t live_bytes;		/* live chunk bytes (or user cap for direct mmap) */
  uint64_t owner_tid;		/* direct mmap / thread-local owner check */
  rtmem_heap_t *owner_heap;
  rtmem_subheap_t *subheap;
  rtmem_qctx_shard_t *qctx_shard;
  rtmem_segment_t *segment;
  rtmem_extent_meta_t *prev;
  rtmem_extent_meta_t *next;
};

struct rtmem_subheap
{
  rtmem_heap_t *owner_heap;
  rtmem_subheap_t *parent;
  rtmem_subheap_t *first_child;
  rtmem_subheap_t *next_sibling;
  rtmem_subheap_t *prev_sibling;
  const char *tag;
  rtmem_freelist_t fl;
  rtmem_extent_meta_t *extents_head;
  rtmem_extent_meta_t *direct_head;
  size_t live_bytes;
  size_t live_chunks;
  size_t next_extent_bytes;
};

typedef struct rtmem_scratch_slab
{
  struct rtmem_scratch_slab *prev;
  size_t cap;
  size_t used;
  char data[1];
} rtmem_scratch_slab_t;

struct alignas (64) rtmem_heap
{
  uint64_t owner_tid;		/* 0 when unclaimed/idle, self_tid when active */
  uint64_t seen_reclaim_epoch;
  workmem_query_account_t *account;
  bool owns_account;
  rtmem_freelist_t fl;
  rtmem_segment_t *segments_head;
  rtmem_extent_meta_t *extents_head;
  rtmem_extent_meta_t *direct_head;
  rtmem_subheap_t *subheaps_head;
  rtmem_scratch_slab_t *scratch_top;
  size_t next_seg_bytes;
  size_t next_extent_bytes;
  size_t untunable_bytes;	/* extent + direct bytes currently attributed to untunable */
  size_t freeable_bytes;	/* resident free granules currently in freeable pool */
  size_t live_chunks;
  size_t live_bytes;
  /* 1-slot warm caches owned by THREAD_ENTRY->private_heap_id (no TLS) */
  rtmem_segment_t *spare_seg;	/* empty RTMEM_MIN_SEG_BYTES segment for query_ctx reuse */
  uint64_t spare_seg_epoch;
  void *wm_buf_ptr;		/* <= 256 KiB workmem_buf_alloc warm buffer */
  size_t wm_buf_sz;
  uint64_t wm_buf_epoch;
};

struct alignas (64) rtmem_qctx_shard
{
  /* Atomic ownership & cross-thread MPSC remote-free stack (cache line 0) */
  uint64_t owner_tid;		/* 0 = DETACHED, self_tid = owned exclusively by that thread */
  rtmem_chunk_hdr_t *remote_free;	/* atomic MPSC singly-linked stack */
  rtmem_extent_meta_t *remote_direct_free;	/* atomic MPSC stack for cross-thread direct mmap frees */
  rtmem_query_ctx_t *qctx;
  rtmem_qctx_shard_t *next_shard;
  uint64_t pad0[3];

  /* Thread-exclusive fields (touched ONLY by owner_tid, 0 locks / 0 atomics) */
  rtmem_freelist_t fl;
  rtmem_segment_t *segments_head;
  rtmem_extent_meta_t *extents_head;
  rtmem_extent_meta_t *direct_head;
  size_t next_seg_bytes;
  size_t next_extent_bytes;
  size_t mapped_bytes;		/* live untunable extent/direct bytes owned by this shard */
  size_t freeable_bytes;
  size_t local_live_chunks;
  size_t local_live_bytes;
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
static rtmem_sys_node_t *g_sys_qctx_all = NULL;

static rtmem_sys_node_t *
rtmem_sys_qctx_remove_ptr (void *ptr)
{
  pthread_mutex_lock (&g_sys_qctx_lock);
  for (rtmem_sys_node_t * n = g_sys_qctx_all; n != NULL; n = n->next)
    {
      if (n->ptr == ptr)
	{
	  if (n->prev != NULL)
	    {
	      n->prev->next = n->next;
	    }
	  else
	    {
	      g_sys_qctx_all = n->next;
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
#endif

struct alignas (64) rtmem_query_ctx
{
  uint32_t active_users;	/* atomic refcount */
  uint32_t destroy_pending;	/* atomic 0/1 */
  uint32_t destroyed;		/* atomic 0/1 (single-winner guard) */
  uint32_t abnormal_exit;	/* atomic 0/1 (error/abort/kill) */
  int64_t live_bytes;		/* atomic sum across shards */
  int64_t live_chunks;		/* atomic sum across shards */
  rtmem_qctx_shard_t *shards_head;	/* atomic lock-free push-only list */
  workmem_query_account_t *account;
  bool owns_account;
#if !defined (NDEBUG)
  bool use_sys_malloc;
  pthread_mutex_t sys_lock;
  rtmem_sys_node_t *sys_head;
#endif
};

/* ==========================================================================
 * Global State (64B padded to avoid false sharing across threads)
 * ========================================================================== */

typedef struct alignas (64) rtmem_padded_i64
{
  int64_t v;
  char pad[56];
} rtmem_padded_i64_t;

typedef struct alignas (64) rtmem_padded_u64
{
  uint64_t v;
  char pad[56];
} rtmem_padded_u64_t;

static rtmem_padded_i64_t g_rtmem_untunable = { 0, {0} };
static rtmem_padded_i64_t g_rtmem_tunable = { 0, {0} };
static rtmem_padded_i64_t g_rtmem_freeable = { 0, {0} };
static rtmem_padded_u64_t g_rtmem_reclaim_epoch = { 0, {0} };
static rtmem_padded_u64_t g_rtmem_pressure = { 0, {0} };
static rtmem_padded_u64_t g_rtmem_retain_cap = { RTMEM_DEFAULT_RETAIN_CAP, {0} };

static rtmem_padded_u64_t g_stat_qctx_safety_bytes = { 0, {0} };
static rtmem_padded_u64_t g_stat_qctx_safety_chunks = { 0, {0} };
static rtmem_padded_u64_t g_stat_req_safety_bytes = { 0, {0} };
static rtmem_padded_u64_t g_stat_req_safety_chunks = { 0, {0} };
static rtmem_padded_u64_t g_stat_misrouted_free = { 0, {0} };
static rtmem_padded_u64_t g_stat_os_mmap = { 0, {0} };
static rtmem_padded_u64_t g_stat_os_munmap = { 0, {0} };
static rtmem_padded_u64_t g_stat_os_decommit_bytes = { 0, {0} };

/* 2-level address side table (64 KiB granularity) */
static rtmem_extent_meta_t **g_side_l1[RTMEM_L1_SIZE];
static pthread_mutex_t g_side_l1_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Monotonic thread ID generator (fast TLS cache, never reuses 0) */
static uint64_t g_next_tid = 1;
static thread_local uint64_t tls_rtmem_tid = 0;
static thread_local rtmem_query_ctx_t *tls_last_qctx = NULL;
static thread_local rtmem_qctx_shard_t *tls_last_shard = NULL;

static inline rtmem_heap_t *
rtmem_current_thread_heap (void)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  UINTPTR hid = (thread_p != NULL) ? (UINTPTR) thread_p->private_heap_id : 0;
  if (hid == 0 || hid == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (hid))
    {
      return NULL;
    }
  return (rtmem_heap_t *) hid;
#else
  return NULL;
#endif
}

static inline uint64_t
rtmem_self_tid (void)
{
  uint64_t tid = tls_rtmem_tid;
  if (__builtin_expect (tid == 0, 0))
    {
      tid = __atomic_fetch_add (&g_next_tid, 1ULL, __ATOMIC_RELAXED);
      tls_rtmem_tid = tid;
    }
  return tid;
}

static inline size_t
rtmem_align_up (size_t n, size_t align)
{
  return (n + align - 1U) & ~(align - 1U);
}

static inline size_t
rtmem_next_extent_step (size_t cur)
{
  /* 2% incremental growth rounded up to 64 KiB granules, capped at 1 MiB */
  size_t grown = cur + (cur / 50U);
  if (grown <= cur)
    {
      grown = cur + RTMEM_GRANULE_SIZE;
    }
  grown = rtmem_align_up (grown, RTMEM_GRANULE_SIZE);
  if (grown > RTMEM_MAX_EXTENT_BYTES)
    {
      grown = RTMEM_MAX_EXTENT_BYTES;
    }
  return grown;
}

static inline size_t
rtmem_next_seg_step (size_t cur)
{
  size_t next = cur << 1;
  if (next > RTMEM_MAX_SEG_BYTES)
    {
      next = RTMEM_MAX_SEG_BYTES;
    }
  return next;
}

/* ==========================================================================
 * OS mmap / munmap / decommit (64 KiB guaranteed alignment)
 * ========================================================================== */

static void *
rtmem_os_mmap_aligned (size_t size)
{
  assert ((size & RTMEM_GRANULE_MASK) == 0 && size >= RTMEM_GRANULE_SIZE);

#if !defined (WINDOWS)
  /* Request size + 64 KiB so we can align base strictly to 64 KiB and trim slack. */
  size_t req = size + RTMEM_GRANULE_SIZE;
  void *raw = mmap (NULL, req, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw == MAP_FAILED)
    {
      return NULL;
    }

  uintptr_t raw_addr = (uintptr_t) raw;
  uintptr_t aligned_addr = (raw_addr + RTMEM_GRANULE_MASK) & ~(uintptr_t) RTMEM_GRANULE_MASK;
  size_t lead = (size_t) (aligned_addr - raw_addr);
  size_t trail = RTMEM_GRANULE_SIZE - lead;

  if (lead > 0)
    {
      (void) munmap (raw, lead);
    }
  if (trail > 0)
    {
      (void) munmap ((void *) (aligned_addr + size), trail);
    }

  __atomic_fetch_add (&g_stat_os_mmap.v, 1ULL, __ATOMIC_RELAXED);
  return (void *) aligned_addr;
#else
  return _aligned_malloc (size, RTMEM_GRANULE_SIZE);
#endif
}

static void
rtmem_os_munmap (void *base, size_t size)
{
  if (base == NULL || size == 0)
    {
      return;
    }
#if !defined (WINDOWS)
  (void) munmap (base, size);
  __atomic_fetch_add (&g_stat_os_munmap.v, 1ULL, __ATOMIC_RELAXED);
#else
  _aligned_free (base);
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
  __atomic_fetch_add (&g_stat_os_decommit_bytes.v, (uint64_t) size, __ATOMIC_RELAXED);
#endif
}

/* ==========================================================================
 * 2-Level Address Side Table (lock-free O(1) lookup, 64 KiB granularity)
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

static bool
rtmem_side_table_set_range (void *base, size_t size, rtmem_extent_meta_t * meta)
{
  uintptr_t start = (uintptr_t) base;
  uintptr_t end = start + size;
  assert ((start & RTMEM_GRANULE_MASK) == 0);
  assert ((size & RTMEM_GRANULE_MASK) == 0);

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
		  return false;
		}
	      l2 = (rtmem_extent_meta_t **) mem;
#else
	      l2 = (rtmem_extent_meta_t **) calloc (RTMEM_L2_SIZE, sizeof (rtmem_extent_meta_t *));
	      if (l2 == NULL)
		{
		  pthread_mutex_unlock (&g_side_l1_mutex);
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

/* ==========================================================================
 * Accounting Helpers
 * ========================================================================== */

static inline void
rtmem_add_untunable (workmem_query_account_t * account, int64_t delta)
{
  if (delta == 0)
    {
      return;
    }
  __atomic_fetch_add (&g_rtmem_untunable.v, delta, __ATOMIC_RELAXED);
  if (account != NULL)
    {
      workmem_account_add_untunable (account, delta);
    }
}

static inline void
rtmem_add_freeable (int64_t delta)
{
  if (delta != 0)
    {
      __atomic_fetch_add (&g_rtmem_freeable.v, delta, __ATOMIC_RELAXED);
    }
}

/* ==========================================================================
 * Segregated Freelist + Boundary-Tag Coalescing (32 bins, O(1))
 * ========================================================================== */

static inline uint32_t
rtmem_size_to_bin (size_t chunk_size)
{
  assert (chunk_size >= RTMEM_MIN_CHUNK_BYTES);
  if (chunk_size <= 272U)
    {
      return (uint32_t) ((chunk_size - RTMEM_MIN_CHUNK_BYTES) >> 4);
    }
  /* 288..512 -> 16, 528..1024 -> 17, ..., up to 1 MiB -> 27..31 */
  unsigned int lz = (unsigned int) __builtin_clzll ((unsigned long long) (chunk_size - 1U));
  unsigned int msb = 63U - lz;	/* >= 8 for chunk_size >= 288 */
  uint32_t bin = (msb >= 8U) ? (16U + (msb - 8U)) : 16U;
  if (bin >= RTMEM_NUM_BINS)
    {
      bin = RTMEM_NUM_BINS - 1U;
    }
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
rtmem_fl_insert (rtmem_freelist_t * fl, rtmem_chunk_hdr_t * hdr)
{
  size_t sz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  uint32_t bin = rtmem_size_to_bin (sz);
  rtmem_chunk_hdr_t *head = fl->bins[bin];
  rtmem_free_node_t *fn = rtmem_chunk_fnode (hdr);
  fn->prev = NULL;
  fn->next = head;
  if (head != NULL)
    {
      rtmem_chunk_fnode (head)->prev = hdr;
    }
  fl->bins[bin] = hdr;
  fl->nonempty_mask |= (1U << bin);
}

static inline void
rtmem_fl_remove (rtmem_freelist_t * fl, rtmem_chunk_hdr_t * hdr)
{
  size_t sz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  uint32_t bin = rtmem_size_to_bin (sz);
  rtmem_free_node_t *fn = rtmem_chunk_fnode (hdr);
  if (fn->prev != NULL)
    {
      rtmem_chunk_fnode (fn->prev)->next = fn->next;
    }
  else
    {
      fl->bins[bin] = fn->next;
      if (fn->next == NULL)
	{
	  fl->nonempty_mask &= ~(1U << bin);
	}
    }
  if (fn->next != NULL)
    {
      rtmem_chunk_fnode (fn->next)->prev = fn->prev;
    }
  fn->prev = NULL;
  fn->next = NULL;
}

static inline rtmem_chunk_hdr_t *
rtmem_fl_pop_fit (rtmem_freelist_t * fl, size_t req_chunk_size)
{
  uint32_t start_bin = rtmem_size_to_bin (req_chunk_size);
  uint32_t avail = fl->nonempty_mask & (~0U << start_bin);
  if (avail == 0)
    {
      return NULL;
    }

  /* In the exact start_bin (for bins >= 16 where sizes span a range), scan up to a small bound. */
  uint32_t bin = (uint32_t) __builtin_ctz (avail);
  if (bin == start_bin && bin >= 16U)
    {
      rtmem_chunk_hdr_t *cur = fl->bins[bin];
      int scanned = 0;
      while (cur != NULL && scanned < 16)
	{
	  size_t csz = (size_t) (cur->size_and_flags & RTMEM_SIZE_MASK);
	  if (csz >= req_chunk_size)
	    {
	      rtmem_fl_remove (fl, cur);
	      return cur;
	    }
	  cur = rtmem_chunk_fnode (cur)->next;
	  scanned++;
	}
      /* Move to strictly larger bin where every chunk is guaranteed >= req_chunk_size. */
      if (bin + 1U >= RTMEM_NUM_BINS)
	{
	  return NULL;
	}
      avail = fl->nonempty_mask & (~0U << (bin + 1U));
      if (avail == 0)
	{
	  return NULL;
	}
      bin = (uint32_t) __builtin_ctz (avail);
    }

  rtmem_chunk_hdr_t *best = fl->bins[bin];
  assert (best != NULL);
  assert ((best->size_and_flags & RTMEM_SIZE_MASK) >= req_chunk_size);
  rtmem_fl_remove (fl, best);
  return best;
}

static inline void
rtmem_extent_init_chunks (rtmem_freelist_t * fl, void *base, size_t size)
{
  assert (size >= RTMEM_GRANULE_SIZE);
  size_t usable = size - sizeof (rtmem_chunk_hdr_t);	/* leave trailing 16B sentinel */
  rtmem_chunk_hdr_t *first = (rtmem_chunk_hdr_t *) base;
  first->prev_size = 0;
  first->size_and_flags = (uint64_t) usable;	/* free: IN_USE = 0 */

  rtmem_chunk_hdr_t *sentinel = (rtmem_chunk_hdr_t *) ((char *) base + usable);
  sentinel->prev_size = (uint64_t) usable;
  sentinel->size_and_flags = RTMEM_FLAG_IN_USE | RTMEM_FLAG_SENTINEL;

  rtmem_fl_insert (fl, first);
}

static inline void *
rtmem_chunk_take (rtmem_freelist_t * fl, rtmem_chunk_hdr_t * hdr, size_t req_chunk_size, rtmem_extent_meta_t * meta)
{
  size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  assert (csz >= req_chunk_size);
  assert ((hdr->size_and_flags & RTMEM_FLAG_IN_USE) == 0);

  size_t rem = csz - req_chunk_size;
  if (rem >= RTMEM_MIN_CHUNK_BYTES)
    {
      hdr->size_and_flags = (uint64_t) req_chunk_size | RTMEM_FLAG_IN_USE;

      rtmem_chunk_hdr_t *split = (rtmem_chunk_hdr_t *) ((char *) hdr + req_chunk_size);
      split->prev_size = (uint64_t) req_chunk_size;
      split->size_and_flags = (uint64_t) rem;	/* free */

      rtmem_chunk_hdr_t *after = (rtmem_chunk_hdr_t *) ((char *) split + rem);
      after->prev_size = (uint64_t) rem;

      rtmem_fl_insert (fl, split);
      csz = req_chunk_size;
    }
  else
    {
      hdr->size_and_flags = (uint64_t) csz | RTMEM_FLAG_IN_USE;
    }

  meta->live_chunks++;
  meta->live_bytes += csz;
  return (void *) (hdr + 1);
}

/*
 * Coalesce chunk into fl; returns true if the entire extent is now empty
 * (live_chunks == 0) and its full coalesced chunk has been removed from fl.
 */
static inline bool
rtmem_chunk_release (rtmem_freelist_t * fl, rtmem_chunk_hdr_t * hdr, rtmem_extent_meta_t * meta)
{
  assert ((hdr->size_and_flags & RTMEM_FLAG_IN_USE) != 0);
  size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
  assert (csz >= RTMEM_MIN_CHUNK_BYTES);
  assert (meta->live_chunks > 0 && meta->live_bytes >= csz);

  meta->live_chunks--;
  meta->live_bytes -= csz;

#if !defined (NDEBUG)
  if (csz > sizeof (rtmem_chunk_hdr_t) + sizeof (rtmem_free_node_t))
    {
      memset ((char *) (hdr + 1) + sizeof (rtmem_free_node_t), RTMEM_POISON_BYTE,
	      csz - sizeof (rtmem_chunk_hdr_t) - sizeof (rtmem_free_node_t));
    }
#endif

  /* Coalesce with physical next chunk if free */
  rtmem_chunk_hdr_t *next = (rtmem_chunk_hdr_t *) ((char *) hdr + csz);
  if ((next->size_and_flags & RTMEM_FLAG_IN_USE) == 0)
    {
      size_t nsz = (size_t) (next->size_and_flags & RTMEM_SIZE_MASK);
      rtmem_fl_remove (fl, next);
      csz += nsz;
      next = (rtmem_chunk_hdr_t *) ((char *) hdr + csz);
    }

  /* Coalesce with physical previous chunk if free */
  if (hdr->prev_size > 0)
    {
      rtmem_chunk_hdr_t *prev = (rtmem_chunk_hdr_t *) ((char *) hdr - hdr->prev_size);
      if ((prev->size_and_flags & RTMEM_FLAG_IN_USE) == 0)
	{
	  size_t psz = (size_t) (prev->size_and_flags & RTMEM_SIZE_MASK);
	  rtmem_fl_remove (fl, prev);
	  hdr = prev;
	  csz += psz;
	}
    }

  hdr->size_and_flags = (uint64_t) csz;	/* IN_USE = 0 */
  next->prev_size = (uint64_t) csz;

  if (meta->live_chunks == 0)
    {
      /* Entire extent is free (coalesced into one chunk); caller will recycle extent. */
      assert ((void *) hdr == meta->base);
      assert (csz == meta->size - sizeof (rtmem_chunk_hdr_t));
      return true;
    }

  rtmem_fl_insert (fl, hdr);
  return false;
}

/* ==========================================================================
 * Segment & Extent Lifecycle Helpers
 * ========================================================================== */

static void
rtmem_heap_drop_spare_seg (rtmem_heap_t * heap)
{
  if (heap == NULL || heap->spare_seg == NULL)
    {
      return;
    }
  rtmem_segment_t *seg = heap->spare_seg;
  heap->spare_seg = NULL;
  heap->spare_seg_epoch = 0;
  if (seg->free_resident_granules > 0)
    {
      size_t rbytes = (size_t) seg->free_resident_granules << RTMEM_GRANULE_SHIFT;
      rtmem_add_freeable (-((int64_t) rbytes));
      seg->free_resident_granules = 0;
    }
  rtmem_side_table_clear_range (seg->base, seg->size);
  rtmem_os_munmap (seg->base, seg->size);
  free (seg);
}

static void
rtmem_heap_drop_workbuf (rtmem_heap_t * heap)
{
  if (heap == NULL || heap->wm_buf_ptr == NULL)
    {
      return;
    }
  void *p = heap->wm_buf_ptr;
  size_t sz = heap->wm_buf_sz;
  heap->wm_buf_ptr = NULL;
  heap->wm_buf_sz = 0;
  heap->wm_buf_epoch = 0;
  rtmem_add_freeable (-((int64_t) sz));
  rtmem_os_munmap (p, sz);
}

static inline void
rtmem_heap_drop_spare_caches (rtmem_heap_t * heap)
{
  rtmem_heap_drop_spare_seg (heap);
  rtmem_heap_drop_workbuf (heap);
}

static bool
rtmem_heap_try_park_seg (rtmem_heap_t * heap, rtmem_segment_t * seg, rtmem_segment_t ** list_head,
			 size_t * freeable_bytes_p)
{
  if (heap == NULL || seg == NULL || seg->used_granules != 0 || seg->size != RTMEM_MIN_SEG_BYTES
      || heap->spare_seg != NULL || rtmem_is_under_pressure () || rtmem_get_retain_cap () < RTMEM_MIN_SEG_BYTES)
    {
      return false;
    }
  if (seg->free_resident_granules > 0)
    {
      size_t rbytes = (size_t) seg->free_resident_granules << RTMEM_GRANULE_SHIFT;
      assert (*freeable_bytes_p >= rbytes);
      *freeable_bytes_p -= rbytes;
      /* Keep rbytes in g_rtmem_freeable while parked so global accounting stays exact. */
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
  seg->next = NULL;
  heap->spare_seg = seg;
  heap->spare_seg_epoch = rtmem_get_reclaim_epoch ();
  return true;
}

static rtmem_segment_t *
rtmem_seg_create (size_t seg_bytes, rtmem_segment_t ** list_head, size_t * freeable_bytes_p, rtmem_heap_t * cache_heap)
{
  seg_bytes = rtmem_align_up (seg_bytes, RTMEM_GRANULE_SIZE);

  if (cache_heap != NULL && cache_heap->spare_seg != NULL && seg_bytes <= RTMEM_MIN_SEG_BYTES)
    {
      if (!rtmem_is_under_pressure () && cache_heap->spare_seg_epoch == rtmem_get_reclaim_epoch ())
	{
	  rtmem_segment_t *seg = cache_heap->spare_seg;
	  cache_heap->spare_seg = NULL;
	  cache_heap->spare_seg_epoch = 0;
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

  void *base = rtmem_os_mmap_aligned (seg_bytes);
  if (base == NULL)
    {
      return NULL;
    }

  rtmem_segment_t *seg = (rtmem_segment_t *) malloc (sizeof (rtmem_segment_t) + ngran);
  if (seg == NULL)
    {
      rtmem_os_munmap (base, seg_bytes);
      return NULL;
    }

  seg->base = base;
  seg->size = seg_bytes;
  seg->total_granules = ngran;
  seg->used_granules = 0;
  /* Fresh anonymous mmap has zero resident pages until touched; mark decommitted so freeable isn't inflated. */
  seg->free_resident_granules = 0;
  memset (seg->granule_state, RTMEM_GRAN_DECOMMITTED, ngran);

  seg->prev = NULL;
  seg->next = *list_head;
  if (*list_head != NULL)
    {
      (*list_head)->prev = seg;
    }
  *list_head = seg;
  (void) freeable_bytes_p;
  return seg;
}

static void
rtmem_seg_destroy (rtmem_segment_t * seg, rtmem_segment_t ** list_head, size_t * freeable_bytes_p)
{
  if (seg->free_resident_granules > 0)
    {
      size_t rbytes = (size_t) seg->free_resident_granules << RTMEM_GRANULE_SHIFT;
      assert (*freeable_bytes_p >= rbytes);
      *freeable_bytes_p -= rbytes;
      rtmem_add_freeable (-((int64_t) rbytes));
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
  rtmem_os_munmap (seg->base, seg->size);
  free (seg);
}

static void
rtmem_seg_decommit_runs (rtmem_segment_t * seg, size_t * freeable_bytes_p, size_t target_cap, bool force_all)
{
  if (seg->free_resident_granules == 0)
    {
      return;
    }
  uint32_t min_run = force_all ? 1U : RTMEM_DECOMMIT_MIN_GRAN;
  uint32_t i = 0;
  while (i < seg->total_granules && (force_all || *freeable_bytes_p > target_cap))
    {
      if (seg->granule_state[i] != RTMEM_GRAN_FREE_RESIDENT)
	{
	  i++;
	  continue;
	}
      uint32_t run_start = i;
      while (i < seg->total_granules && seg->granule_state[i] == RTMEM_GRAN_FREE_RESIDENT)
	{
	  i++;
	}
      uint32_t run_len = i - run_start;
      if (run_len >= min_run)
	{
	  void *addr = (char *) seg->base + ((size_t) run_start << RTMEM_GRANULE_SHIFT);
	  size_t bytes = (size_t) run_len << RTMEM_GRANULE_SHIFT;
	  rtmem_os_decommit (addr, bytes);
	  memset (&seg->granule_state[run_start], RTMEM_GRAN_DECOMMITTED, run_len);
	  seg->free_resident_granules -= run_len;
	  assert (*freeable_bytes_p >= bytes);
	  *freeable_bytes_p -= bytes;
	  rtmem_add_freeable (-((int64_t) bytes));
	}
    }
}

static void
rtmem_trim_segments (rtmem_segment_t ** seg_head, size_t * freeable_bytes_p, size_t cap, bool force_all)
{
  rtmem_segment_t *seg = *seg_head;
  while (seg != NULL)
    {
      rtmem_segment_t *next = seg->next;
      if (seg->used_granules == 0)
	{
	  if (force_all || *freeable_bytes_p > cap)
	    {
	      rtmem_seg_destroy (seg, seg_head, freeable_bytes_p);
	    }
	}
      else if (force_all || *freeable_bytes_p > cap)
	{
	  rtmem_seg_decommit_runs (seg, freeable_bytes_p, cap, force_all);
	}
      seg = next;
    }
}

/* Carve an extent of `ext_bytes` (multiple of 64 KiB) from existing segments or a new segment. */
static rtmem_extent_meta_t *
rtmem_carve_extent (size_t ext_bytes, rtmem_segment_t ** seg_head, size_t * next_seg_bytes_p,
		    size_t * freeable_bytes_p, size_t * untunable_bytes_p, workmem_query_account_t * account,
		    rtmem_heap_t * cache_heap)
{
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
      uint32_t run = 0;
      for (uint32_t i = 0; i < seg->total_granules; i++)
	{
	  if (seg->granule_state[i] != RTMEM_GRAN_USED)
	    {
	      run++;
	      if (run == need)
		{
		  chosen_seg = seg;
		  chosen_off = i + 1U - need;
		  break;
		}
	    }
	  else
	    {
	      run = 0;
	    }
	}
      if (chosen_seg != NULL)
	{
	  break;
	}
    }

  if (chosen_seg == NULL)
    {
      size_t seg_sz = *next_seg_bytes_p;
      if (seg_sz < ext_bytes)
	{
	  seg_sz = ext_bytes;
	}
      chosen_seg = rtmem_seg_create (seg_sz, seg_head, freeable_bytes_p, cache_heap);
      if (chosen_seg == NULL)
	{
	  return NULL;
	}
      *next_seg_bytes_p = rtmem_next_seg_step (seg_sz);
      chosen_off = 0;
    }

  rtmem_extent_meta_t *meta = (rtmem_extent_meta_t *) calloc (1, sizeof (rtmem_extent_meta_t));
  if (meta == NULL)
    {
      return NULL;
    }

  void *ext_base = (char *) chosen_seg->base + ((size_t) chosen_off << RTMEM_GRANULE_SHIFT);
  if (!rtmem_side_table_set_range (ext_base, ext_bytes, meta))
    {
      free (meta);
      return NULL;
    }

  /* Update granule states & exact freeable/untunable accounting */
  uint32_t reused_resident = 0;
  for (uint32_t i = 0; i < need; i++)
    {
      if (chosen_seg->granule_state[chosen_off + i] == RTMEM_GRAN_FREE_RESIDENT)
	{
	  reused_resident++;
	}
      chosen_seg->granule_state[chosen_off + i] = RTMEM_GRAN_USED;
    }
  chosen_seg->used_granules += need;
  chosen_seg->free_resident_granules -= reused_resident;

  if (reused_resident > 0)
    {
      size_t rbytes = (size_t) reused_resident << RTMEM_GRANULE_SHIFT;
      assert (*freeable_bytes_p >= rbytes);
      *freeable_bytes_p -= rbytes;
      rtmem_add_freeable (-((int64_t) rbytes));
    }

  *untunable_bytes_p += ext_bytes;
  rtmem_add_untunable (account, (int64_t) ext_bytes);

  meta->base = ext_base;
  meta->size = ext_bytes;
  meta->segment = chosen_seg;
  meta->seg_granule_offset = chosen_off;
  meta->seg_granule_count = need;
  return meta;
}

static void
rtmem_return_extent (rtmem_extent_meta_t * meta, rtmem_extent_meta_t ** ext_head,
		     rtmem_segment_t ** seg_head, size_t * freeable_bytes_p,
		     size_t * untunable_bytes_p, workmem_query_account_t * account,
		     size_t retain_cap, bool force_os_release)
{
  /* Unlink extent from owner list */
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
  uint32_t cnt = meta->seg_granule_count;
  size_t ext_bytes = meta->size;
  free (meta);

  assert (*untunable_bytes_p >= ext_bytes);
  *untunable_bytes_p -= ext_bytes;
  rtmem_add_untunable (account, -((int64_t) ext_bytes));

  /* Under pressure or force_os_release, return directly to OS without parking in freeable pool. */
  bool pressure = force_os_release || rtmem_is_under_pressure ();
  seg->used_granules -= cnt;

  if (pressure)
    {
      memset (&seg->granule_state[off], RTMEM_GRAN_DECOMMITTED, cnt);
      if (seg->used_granules == 0)
	{
	  rtmem_seg_destroy (seg, seg_head, freeable_bytes_p);
	}
      else
	{
	  rtmem_os_decommit ((char *) seg->base + ((size_t) off << RTMEM_GRANULE_SHIFT), ext_bytes);
	}
      return;
    }

  memset (&seg->granule_state[off], RTMEM_GRAN_FREE_RESIDENT, cnt);
  seg->free_resident_granules += cnt;
  *freeable_bytes_p += ext_bytes;
  rtmem_add_freeable ((int64_t) ext_bytes);

  if (*freeable_bytes_p > retain_cap)
    {
      rtmem_trim_segments (seg_head, freeable_bytes_p, retain_cap, false);
    }
}

static rtmem_extent_meta_t *
rtmem_alloc_direct_extent (size_t req_size, uint8_t is_qctx_direct, uint64_t owner_tid,
			   rtmem_heap_t * owner_heap, rtmem_subheap_t * subheap,
			   rtmem_qctx_shard_t * shard, rtmem_extent_meta_t ** direct_head,
			   size_t * untunable_bytes_p, workmem_query_account_t * account)
{
  size_t map_bytes = rtmem_align_up (req_size, RTMEM_GRANULE_SIZE);
  void *base = rtmem_os_mmap_aligned (map_bytes);
  if (base == NULL)
    {
      return NULL;
    }

  rtmem_extent_meta_t *meta = (rtmem_extent_meta_t *) calloc (1, sizeof (rtmem_extent_meta_t));
  if (meta == NULL)
    {
      rtmem_os_munmap (base, map_bytes);
      return NULL;
    }

  meta->heap_kind = RTMEM_KIND_DIRECT_MMAP;
  meta->is_qctx_direct = is_qctx_direct;
  meta->base = base;
  meta->size = map_bytes;
  meta->live_chunks = 1;
  meta->live_bytes = req_size;
  meta->owner_tid = owner_tid;
  meta->owner_heap = owner_heap;
  meta->subheap = subheap;
  meta->qctx_shard = shard;

  if (!rtmem_side_table_set_range (base, map_bytes, meta))
    {
      rtmem_os_munmap (base, map_bytes);
      free (meta);
      return NULL;
    }

  meta->prev = NULL;
  meta->next = *direct_head;
  if (*direct_head != NULL)
    {
      (*direct_head)->prev = meta;
    }
  *direct_head = meta;

  *untunable_bytes_p += map_bytes;
  rtmem_add_untunable (account, (int64_t) map_bytes);
  return meta;
}

static void
rtmem_free_direct_extent (rtmem_extent_meta_t * meta, rtmem_extent_meta_t ** direct_head,
			  size_t * untunable_bytes_p, workmem_query_account_t * account)
{
  if (meta->prev != NULL)
    {
      meta->prev->next = meta->next;
    }
  else
    {
      *direct_head = meta->next;
    }
  if (meta->next != NULL)
    {
      meta->next->prev = meta->prev;
    }

  size_t map_bytes = meta->size;
  void *base = meta->base;

  rtmem_side_table_clear_range (base, map_bytes);
  rtmem_os_munmap (base, map_bytes);
  free (meta);

  assert (*untunable_bytes_p >= map_bytes);
  *untunable_bytes_p -= map_bytes;
  rtmem_add_untunable (account, -((int64_t) map_bytes));
}

/* ==========================================================================
 * Global Initialization, Reclaim Epoch, and Stats
 * ========================================================================== */

void
rtmem_global_init (void)
{
  /* Nothing to allocate up-front; L2 side tables are mapped lazily per 4 GiB VA slice. */
}

void
rtmem_global_finalize (void)
{
  /* Leave L1/L2 mapped until process exit so late thread destructors never fault. */
}

void
rtmem_set_retain_cap (size_t cap_bytes)
{
  if (cap_bytes < RTMEM_MIN_RETAIN_CAP)
    {
      cap_bytes = RTMEM_MIN_RETAIN_CAP;
    }
  if (cap_bytes > RTMEM_DEFAULT_RETAIN_CAP)
    {
      cap_bytes = RTMEM_DEFAULT_RETAIN_CAP;
    }
  __atomic_store_n (&g_rtmem_retain_cap.v, (uint64_t) cap_bytes, __ATOMIC_RELAXED);
}

size_t
rtmem_get_retain_cap (void)
{
  if (rtmem_is_under_pressure ())
    {
      return 0;
    }
  return (size_t) __atomic_load_n (&g_rtmem_retain_cap.v, __ATOMIC_RELAXED);
}

uint64_t
rtmem_request_global_reclaim (void)
{
  __atomic_store_n (&g_rtmem_pressure.v, 1ULL, __ATOMIC_RELEASE);
  return __atomic_fetch_add (&g_rtmem_reclaim_epoch.v, 1ULL, __ATOMIC_ACQ_REL) + 1ULL;
}

uint64_t
rtmem_get_reclaim_epoch (void)
{
  return __atomic_load_n (&g_rtmem_reclaim_epoch.v, __ATOMIC_ACQUIRE);
}

void
rtmem_set_pressure_mode (bool under_pressure)
{
  __atomic_store_n (&g_rtmem_pressure.v, under_pressure ? 1ULL : 0ULL, __ATOMIC_RELEASE);
}

bool
rtmem_is_under_pressure (void)
{
  return __atomic_load_n (&g_rtmem_pressure.v, __ATOMIC_ACQUIRE) != 0;
}

int64_t
rtmem_get_untunable_bytes (void)
{
  int64_t v = __atomic_load_n (&g_rtmem_untunable.v, __ATOMIC_RELAXED);
  return (v > 0) ? v : 0;
}

int64_t
rtmem_get_tunable_bytes (void)
{
  int64_t v = __atomic_load_n (&g_rtmem_tunable.v, __ATOMIC_RELAXED);
  return (v > 0) ? v : 0;
}

int64_t
rtmem_get_freeable_bytes (void)
{
  int64_t v = __atomic_load_n (&g_rtmem_freeable.v, __ATOMIC_RELAXED);
  return (v > 0) ? v : 0;
}

int64_t
rtmem_get_total_bytes (void)
{
  return rtmem_get_untunable_bytes () + rtmem_get_tunable_bytes () + rtmem_get_freeable_bytes ();
}

void
rtmem_account_tunable_delta (int64_t delta_bytes)
{
  if (delta_bytes != 0)
    {
      __atomic_fetch_add (&g_rtmem_tunable.v, delta_bytes, __ATOMIC_RELAXED);
    }
}

void *
rtmem_thread_pop_workbuf (size_t map_sz)
{
  rtmem_heap_t *heap = rtmem_current_thread_heap ();
  if (heap == NULL || heap->wm_buf_ptr == NULL)
    {
      return NULL;
    }
  if (!rtmem_is_under_pressure () && heap->wm_buf_epoch == rtmem_get_reclaim_epoch () && heap->wm_buf_sz == map_sz)
    {
      void *p = heap->wm_buf_ptr;
      heap->wm_buf_ptr = NULL;
      heap->wm_buf_sz = 0;
      heap->wm_buf_epoch = 0;
      rtmem_add_freeable (-((int64_t) map_sz));
      return p;
    }
  rtmem_heap_drop_workbuf (heap);
  return NULL;
}

bool
rtmem_thread_park_workbuf (void *ptr, size_t map_sz)
{
  rtmem_heap_t *heap = rtmem_current_thread_heap ();
  if (heap == NULL || heap->wm_buf_ptr != NULL || rtmem_is_under_pressure () || rtmem_get_retain_cap () < map_sz)
    {
      return false;
    }
  heap->wm_buf_ptr = ptr;
  heap->wm_buf_sz = map_sz;
  heap->wm_buf_epoch = rtmem_get_reclaim_epoch ();
  rtmem_add_freeable ((int64_t) map_sz);
  return true;
}

void
rtmem_account_external_untunable_delta (int64_t delta_bytes)
{
  if (delta_bytes != 0)
    {
      __atomic_fetch_add (&g_rtmem_untunable.v, delta_bytes, __ATOMIC_RELAXED);
    }
}

void
rtmem_get_global_stats (rtmem_global_stats_t * out_stats)
{
  if (out_stats == NULL)
    {
      return;
    }
  out_stats->untunable_bytes = rtmem_get_untunable_bytes ();
  out_stats->tunable_bytes = rtmem_get_tunable_bytes ();
  out_stats->freeable_bytes = rtmem_get_freeable_bytes ();
  out_stats->total_bytes = out_stats->untunable_bytes + out_stats->tunable_bytes + out_stats->freeable_bytes;
  out_stats->qctx_safety_reclaimed_bytes = __atomic_load_n (&g_stat_qctx_safety_bytes.v, __ATOMIC_RELAXED);
  out_stats->qctx_safety_reclaimed_chunks = __atomic_load_n (&g_stat_qctx_safety_chunks.v, __ATOMIC_RELAXED);
  out_stats->req_safety_reclaimed_bytes = __atomic_load_n (&g_stat_req_safety_bytes.v, __ATOMIC_RELAXED);
  out_stats->req_safety_reclaimed_chunks = __atomic_load_n (&g_stat_req_safety_chunks.v, __ATOMIC_RELAXED);
  out_stats->misrouted_free_cnt = __atomic_load_n (&g_stat_misrouted_free.v, __ATOMIC_RELAXED);
  out_stats->os_mmap_cnt = __atomic_load_n (&g_stat_os_mmap.v, __ATOMIC_RELAXED);
  out_stats->os_munmap_cnt = __atomic_load_n (&g_stat_os_munmap.v, __ATOMIC_RELAXED);
  out_stats->os_decommit_bytes = __atomic_load_n (&g_stat_os_decommit_bytes.v, __ATOMIC_RELAXED);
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
      rtmem_heap_drop_spare_caches (heap);
      if (heap->freeable_bytes > 0)
	{
	  rtmem_trim_segments (&heap->segments_head, &heap->freeable_bytes, 0, true);
	}
    }
}

static inline void
rtmem_heap_bind_owner_if_needed (rtmem_heap_t * heap)
{
  uint64_t self = rtmem_self_tid ();
  if (__builtin_expect (heap->owner_tid == 0, 0))
    {
      heap->owner_tid = self;
    }
  else
    {
      assert (heap->owner_tid == self);
    }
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
  heap->owner_tid = 0;		/* bound lazily to the worker thread that executes on this entry */
  heap->seen_reclaim_epoch = rtmem_get_reclaim_epoch ();
  heap->next_seg_bytes = RTMEM_MIN_SEG_BYTES;
  heap->next_extent_bytes = RTMEM_MIN_EXTENT_BYTES;
  return (UINTPTR) heap;
}

static void
rtmem_scratch_free_all (rtmem_heap_t * heap)
{
  rtmem_scratch_slab_t *s = heap->scratch_top;
  heap->scratch_top = NULL;
  while (s != NULL)
    {
      rtmem_scratch_slab_t *prev = s->prev;
      size_t map_bytes = rtmem_align_up (sizeof (rtmem_scratch_slab_t) + s->cap, RTMEM_GRANULE_SIZE);
      rtmem_os_munmap (s, map_bytes);
      rtmem_add_untunable (heap->account, -((int64_t) map_bytes));
      s = prev;
    }
}

static void
rtmem_subheap_destroy_internal (rtmem_subheap_t * sh, bool force_os_release)
{
  while (sh->first_child != NULL)
    {
      rtmem_subheap_destroy_internal (sh->first_child, force_os_release);
    }

  rtmem_heap_t *heap = sh->owner_heap;
  size_t cap = force_os_release ? 0 : rtmem_get_retain_cap ();

  while (sh->direct_head != NULL)
    {
      rtmem_free_direct_extent (sh->direct_head, &sh->direct_head, &heap->untunable_bytes, heap->account);
    }
  while (sh->extents_head != NULL)
    {
      rtmem_return_extent (sh->extents_head, &sh->extents_head, &heap->segments_head, &heap->freeable_bytes,
			   &heap->untunable_bytes, heap->account, cap, force_os_release);
    }

  /* Unlink from parent or heap root subheap list */
  if (sh->prev_sibling != NULL)
    {
      sh->prev_sibling->next_sibling = sh->next_sibling;
    }
  else if (sh->parent != NULL)
    {
      sh->parent->first_child = sh->next_sibling;
    }
  else
    {
      heap->subheaps_head = sh->next_sibling;
    }
  if (sh->next_sibling != NULL)
    {
      sh->next_sibling->prev_sibling = sh->prev_sibling;
    }

  free (sh);
}

static void
rtmem_heap_clear_internal (rtmem_heap_t * heap, size_t retain_cap, bool force_os_release)
{
  /* Q13 safety-net reclaim: expose leftover chunks without hiding leaks. */
  if (heap->live_chunks > 0)
    {
      __atomic_fetch_add (&g_stat_req_safety_chunks.v, (uint64_t) heap->live_chunks, __ATOMIC_RELAXED);
      __atomic_fetch_add (&g_stat_req_safety_bytes.v, (uint64_t) heap->live_bytes, __ATOMIC_RELAXED);
#if !defined (NDEBUG)
      if (heap->live_bytes >= RTMEM_REQ_LEAK_WARN_BYTES)
	{
	  er_log_debug (ARG_FILE_LINE,
			"rtmem safety-net reclaim on request end: %zu chunks (%zu bytes)",
			heap->live_chunks, heap->live_bytes);
	}
#endif
    }

  while (heap->subheaps_head != NULL)
    {
      rtmem_subheap_destroy_internal (heap->subheaps_head, force_os_release);
    }
  rtmem_scratch_free_all (heap);

  while (heap->direct_head != NULL)
    {
      rtmem_free_direct_extent (heap->direct_head, &heap->direct_head, &heap->untunable_bytes, heap->account);
    }

  while (heap->extents_head != NULL)
    {
      rtmem_return_extent (heap->extents_head, &heap->extents_head, &heap->segments_head, &heap->freeable_bytes,
			   &heap->untunable_bytes, heap->account, retain_cap, force_os_release);
    }

  uint32_t fl_mask = heap->fl.nonempty_mask;
  while (fl_mask != 0)
    {
      uint32_t b = (uint32_t) __builtin_ctz (fl_mask);
      heap->fl.bins[b] = NULL;
      fl_mask &= fl_mask - 1U;
    }
  heap->fl.nonempty_mask = 0;
  heap->live_chunks = 0;
  heap->live_bytes = 0;
  heap->next_extent_bytes = RTMEM_MIN_EXTENT_BYTES;
  heap->next_seg_bytes = RTMEM_MIN_SEG_BYTES;
  heap->seen_reclaim_epoch = rtmem_get_reclaim_epoch ();

  if (heap->segments_head != NULL && (force_os_release || heap->freeable_bytes > retain_cap))
    {
      rtmem_trim_segments (&heap->segments_head, &heap->freeable_bytes, retain_cap, force_os_release);
    }
  /* Unbind owner so a different worker thread claiming this THREAD_ENTRY binds cleanly. */
  heap->owner_tid = 0;
}

void
rtmem_heap_clear (UINTPTR heap_id)
{
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  bool pressure = rtmem_is_under_pressure () || (heap->seen_reclaim_epoch != rtmem_get_reclaim_epoch ());
  if (pressure)
    {
      rtmem_heap_drop_spare_caches (heap);
    }
  size_t cap = pressure ? 0 : rtmem_get_retain_cap ();
  rtmem_heap_clear_internal (heap, cap, pressure);
}

void
rtmem_heap_trim_idle (UINTPTR heap_id)
{
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  rtmem_heap_drop_spare_caches (heap);
  bool pressure = rtmem_is_under_pressure ();
  /* Q10: minimize reusable pool on worker-pool idle return (0 under pressure, <= 64 KiB otherwise). */
  rtmem_heap_clear_internal (heap, pressure ? 0 : RTMEM_IDLE_RETAIN_CAP, pressure);
}

void
rtmem_heap_drain_freeable (UINTPTR heap_id)
{
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  rtmem_heap_drop_spare_caches (heap);
  heap->seen_reclaim_epoch = rtmem_get_reclaim_epoch ();
  rtmem_trim_segments (&heap->segments_head, &heap->freeable_bytes, 0, true);
}

void
rtmem_heap_destroy (UINTPTR heap_id)
{
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  rtmem_heap_drop_spare_caches (heap);
  rtmem_heap_clear_internal (heap, 0, true);
  rtmem_heap_bind_account (heap_id, NULL);
  assert (heap->segments_head == NULL);
  assert (heap->untunable_bytes == 0);
  assert (heap->freeable_bytes == 0);
  free (heap);
}

void
rtmem_heap_bind_account (UINTPTR heap_id, workmem_query_account_t * account)
{
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  workmem_query_account_t *old = __atomic_load_n (&heap->account, __ATOMIC_RELAXED);
  if (old == account)
    {
      return;
    }
  if (heap->untunable_bytes > 0)
    {
      if (old != NULL)
	{
	  workmem_account_add_untunable (old, -((int64_t) heap->untunable_bytes));
	}
      if (account != NULL)
	{
	  workmem_account_add_untunable (account, (int64_t) heap->untunable_bytes);
	}
    }
  workmem_account_ref (account);
  __atomic_store_n (&heap->account, account, __ATOMIC_RELEASE);
  workmem_account_unref (old);
}

workmem_query_account_t *
rtmem_heap_get_account (UINTPTR heap_id)
{
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return NULL;
    }
  return __atomic_load_n (&((rtmem_heap_t *) heap_id)->account, __ATOMIC_ACQUIRE);
}

/* ==========================================================================
 * Thread-Local Alloc / Realloc / Free
 * ========================================================================== */

static void *
rtmem_heap_alloc_internal (rtmem_heap_t * heap, size_t size)
{
  rtmem_heap_bind_owner_if_needed (heap);
  rtmem_heap_check_reclaim (heap);

  if (size > RTMEM_DIRECT_THRESHOLD)
    {
      rtmem_extent_meta_t *meta =
	rtmem_alloc_direct_extent (size, 0, heap->owner_tid, heap, NULL, NULL, &heap->direct_head,
				   &heap->untunable_bytes, heap->account);
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      heap->live_chunks++;
      heap->live_bytes += meta->size;
      workmem_check_pressure_hook ();
      return meta->base;
    }

  size_t req_chunk = rtmem_align_up (size + sizeof (rtmem_chunk_hdr_t), RTMEM_ALIGN);
  if (req_chunk < RTMEM_MIN_CHUNK_BYTES)
    {
      req_chunk = RTMEM_MIN_CHUNK_BYTES;
    }

  /* Maximum chunk that fits in a 1 MiB extent (leaving 16B sentinel). */
  if (req_chunk > RTMEM_MAX_EXTENT_BYTES - sizeof (rtmem_chunk_hdr_t))
    {
      rtmem_extent_meta_t *meta =
	rtmem_alloc_direct_extent (size, 0, heap->owner_tid, heap, NULL, NULL, &heap->direct_head,
				   &heap->untunable_bytes, heap->account);
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      heap->live_chunks++;
      heap->live_bytes += meta->size;
      workmem_check_pressure_hook ();
      return meta->base;
    }

  rtmem_chunk_hdr_t *hdr = rtmem_fl_pop_fit (&heap->fl, req_chunk);
  rtmem_extent_meta_t *meta = NULL;

  if (__builtin_expect (hdr == NULL, 0))
    {
      size_t ext_sz = heap->next_extent_bytes;
      size_t min_need = rtmem_align_up (req_chunk + sizeof (rtmem_chunk_hdr_t), RTMEM_GRANULE_SIZE);
      if (ext_sz < min_need)
	{
	  ext_sz = min_need;
	}
      meta = rtmem_carve_extent (ext_sz, &heap->segments_head, &heap->next_seg_bytes, &heap->freeable_bytes,
				 &heap->untunable_bytes, heap->account, heap);
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      heap->next_extent_bytes = rtmem_next_extent_step (ext_sz);
      meta->heap_kind = RTMEM_KIND_THREAD_LOCAL;
      meta->owner_tid = heap->owner_tid;
      meta->owner_heap = heap;

      meta->prev = NULL;
      meta->next = heap->extents_head;
      if (heap->extents_head != NULL)
	{
	  heap->extents_head->prev = meta;
	}
      heap->extents_head = meta;

      rtmem_extent_init_chunks (&heap->fl, meta->base, meta->size);
      hdr = rtmem_fl_pop_fit (&heap->fl, req_chunk);
      assert (hdr != NULL);
      workmem_check_pressure_hook ();
    }
  else
    {
      rtmem_extent_meta_t *first_ext = heap->extents_head;
      if (__builtin_expect (first_ext != NULL
			    && (uintptr_t) ((char *) hdr - (char *) first_ext->base) < first_ext->size, 1))
	{
	  meta = first_ext;
	}
      else
	{
	  meta = rtmem_side_table_lookup (hdr);
	}
      assert (meta != NULL && meta->owner_heap == heap);
    }

  size_t before = meta->live_bytes;
  void *ptr = rtmem_chunk_take (&heap->fl, hdr, req_chunk, meta);
  heap->live_chunks++;
  heap->live_bytes += (meta->live_bytes - before);
  return ptr;
}

/* ==========================================================================
 * Hierarchical Subheaps & LIFO Scratch Stack
 * ========================================================================== */

rtmem_subheap_t *
rtmem_subheap_create (UINTPTR heap_id, rtmem_subheap_t * parent, const char *tag)
{
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return NULL;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  rtmem_heap_bind_owner_if_needed (heap);

  rtmem_subheap_t *sh = (rtmem_subheap_t *) calloc (1, sizeof (rtmem_subheap_t));
  if (sh == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (rtmem_subheap_t));
      return NULL;
    }
  sh->owner_heap = heap;
  sh->parent = parent;
  sh->tag = tag;
  sh->next_extent_bytes = RTMEM_MIN_EXTENT_BYTES;

  if (parent != NULL)
    {
      sh->next_sibling = parent->first_child;
      if (parent->first_child != NULL)
	{
	  parent->first_child->prev_sibling = sh;
	}
      parent->first_child = sh;
    }
  else
    {
      sh->next_sibling = heap->subheaps_head;
      if (heap->subheaps_head != NULL)
	{
	  heap->subheaps_head->prev_sibling = sh;
	}
      heap->subheaps_head = sh;
    }
  return sh;
}

void *
rtmem_subheap_alloc (rtmem_subheap_t * sh, size_t size)
{
  if (sh == NULL || size == 0)
    {
      return NULL;
    }
  rtmem_heap_t *heap = sh->owner_heap;
  rtmem_heap_bind_owner_if_needed (heap);
  rtmem_heap_check_reclaim (heap);

  size_t req_chunk = rtmem_align_up (size + sizeof (rtmem_chunk_hdr_t), RTMEM_ALIGN);
  if (req_chunk < RTMEM_MIN_CHUNK_BYTES)
    {
      req_chunk = RTMEM_MIN_CHUNK_BYTES;
    }

  if (size > RTMEM_DIRECT_THRESHOLD || req_chunk > RTMEM_MAX_EXTENT_BYTES - sizeof (rtmem_chunk_hdr_t))
    {
      rtmem_extent_meta_t *meta = rtmem_alloc_direct_extent (size, 0, heap->owner_tid, heap, sh, NULL, &sh->direct_head,
							     &heap->untunable_bytes, heap->account);
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      sh->live_chunks++;
      sh->live_bytes += meta->size;
      return meta->base;
    }

  rtmem_chunk_hdr_t *hdr = rtmem_fl_pop_fit (&sh->fl, req_chunk);
  rtmem_extent_meta_t *meta = NULL;
  if (__builtin_expect (hdr == NULL, 0))
    {
      size_t ext_sz = sh->next_extent_bytes;
      size_t min_need = rtmem_align_up (req_chunk + sizeof (rtmem_chunk_hdr_t), RTMEM_GRANULE_SIZE);
      if (ext_sz < min_need)
	{
	  ext_sz = min_need;
	}
      meta = rtmem_carve_extent (ext_sz, &heap->segments_head, &heap->next_seg_bytes, &heap->freeable_bytes,
				 &heap->untunable_bytes, heap->account, heap);
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      sh->next_extent_bytes = rtmem_next_extent_step (ext_sz);
      meta->heap_kind = RTMEM_KIND_THREAD_LOCAL;
      meta->owner_tid = heap->owner_tid;
      meta->owner_heap = heap;
      meta->subheap = sh;

      meta->prev = NULL;
      meta->next = sh->extents_head;
      if (sh->extents_head != NULL)
	{
	  sh->extents_head->prev = meta;
	}
      sh->extents_head = meta;

      rtmem_extent_init_chunks (&sh->fl, meta->base, meta->size);
      hdr = rtmem_fl_pop_fit (&sh->fl, req_chunk);
      assert (hdr != NULL);
    }
  else
    {
      meta = rtmem_side_table_lookup (hdr);
      assert (meta != NULL && meta->subheap == sh);
    }

  size_t before = meta->live_bytes;
  void *ptr = rtmem_chunk_take (&sh->fl, hdr, req_chunk, meta);
  sh->live_chunks++;
  sh->live_bytes += (meta->live_bytes - before);
  return ptr;
}

void
rtmem_subheap_reset (rtmem_subheap_t * sh)
{
  if (sh == NULL)
    {
      return;
    }
  rtmem_heap_t *heap = sh->owner_heap;
  size_t cap = rtmem_get_retain_cap ();

  while (sh->first_child != NULL)
    {
      rtmem_subheap_destroy_internal (sh->first_child, false);
    }
  while (sh->direct_head != NULL)
    {
      rtmem_free_direct_extent (sh->direct_head, &sh->direct_head, &heap->untunable_bytes, heap->account);
    }
  while (sh->extents_head != NULL)
    {
      rtmem_return_extent (sh->extents_head, &sh->extents_head, &heap->segments_head, &heap->freeable_bytes,
			   &heap->untunable_bytes, heap->account, cap, false);
    }
  memset (&sh->fl, 0, sizeof (sh->fl));
  sh->live_chunks = 0;
  sh->live_bytes = 0;
  sh->next_extent_bytes = RTMEM_MIN_EXTENT_BYTES;
}

void
rtmem_subheap_destroy (rtmem_subheap_t * sh)
{
  if (sh != NULL)
    {
      rtmem_subheap_destroy_internal (sh, false);
    }
}

void
rtmem_scratch_mark (UINTPTR heap_id, rtmem_scratch_mark_t * mark)
{
  if (mark == NULL)
    {
      return;
    }
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      mark->slab = NULL;
      mark->offset = 0;
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  mark->slab = (void *) heap->scratch_top;
  mark->offset = (heap->scratch_top != NULL) ? heap->scratch_top->used : 0;
}

void *
rtmem_scratch_alloc (UINTPTR heap_id, size_t size)
{
  if (size == 0)
    {
      return NULL;
    }
  if (heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return rtmem_alloc (heap_id, size);
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  rtmem_heap_bind_owner_if_needed (heap);

  size_t aligned = rtmem_align_up (size, RTMEM_ALIGN);
  rtmem_scratch_slab_t *top = heap->scratch_top;
  if (top != NULL && top->used + aligned <= top->cap)
    {
      void *p = top->data + top->used;
      top->used += aligned;
      return p;
    }

  size_t hdr_sz = rtmem_align_up (offsetof (rtmem_scratch_slab_t, data), RTMEM_ALIGN);
  size_t slab_bytes = rtmem_align_up (hdr_sz + aligned, RTMEM_GRANULE_SIZE);
  if (slab_bytes < RTMEM_SCRATCH_SLAB_BYTES)
    {
      slab_bytes = RTMEM_SCRATCH_SLAB_BYTES;
    }
  rtmem_scratch_slab_t *ns = (rtmem_scratch_slab_t *) rtmem_os_mmap_aligned (slab_bytes);
  if (ns == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  ns->prev = top;
  ns->cap = slab_bytes - hdr_sz;
  ns->used = aligned;
  heap->scratch_top = ns;
  rtmem_add_untunable (heap->account, (int64_t) slab_bytes);
  return ns->data;
}

void
rtmem_scratch_reset (UINTPTR heap_id, const rtmem_scratch_mark_t * mark)
{
  if (mark == NULL || heap_id == 0 || heap_id == RTMEM_SYS_MALLOC_ID || rtmem_is_qctx_heap_id (heap_id))
    {
      return;
    }
  rtmem_heap_t *heap = (rtmem_heap_t *) heap_id;
  while (heap->scratch_top != NULL && (void *) heap->scratch_top != mark->slab)
    {
      rtmem_scratch_slab_t *s = heap->scratch_top;
      heap->scratch_top = s->prev;
      size_t hdr_sz = rtmem_align_up (offsetof (rtmem_scratch_slab_t, data), RTMEM_ALIGN);
      size_t map_bytes = rtmem_align_up (hdr_sz + s->cap, RTMEM_GRANULE_SIZE);
      rtmem_os_munmap (s, map_bytes);
      rtmem_add_untunable (heap->account, -((int64_t) map_bytes));
    }
  if (heap->scratch_top != NULL)
    {
      assert ((void *) heap->scratch_top == mark->slab);
      assert (mark->offset <= heap->scratch_top->cap);
      heap->scratch_top->used = mark->offset;
    }
}

/* ==========================================================================
 * Query-Lifetime Context (query_ctx): Per-Thread Shards, O(1) Adopt, MPSC remote_free
 * ========================================================================== */

static void
rtmem_shard_drain_remote (rtmem_qctx_shard_t * shard)
{
  rtmem_query_ctx_t *qctx = shard->qctx;

  /* 1. Drain cross-thread direct mmap frees */
  rtmem_extent_meta_t *dlist =
    __atomic_exchange_n (&shard->remote_direct_free, (rtmem_extent_meta_t *) NULL, __ATOMIC_ACQUIRE);
  while (dlist != NULL)
    {
      rtmem_extent_meta_t *next = (rtmem_extent_meta_t *) dlist->owner_heap;	/* intrusive MPSC link */
      size_t map_bytes = dlist->size;
      assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= map_bytes);
      shard->local_live_chunks--;
      shard->local_live_bytes -= map_bytes;
      rtmem_free_direct_extent (dlist, &shard->direct_head, &shard->mapped_bytes, qctx->account);
      dlist = next;
    }

  /* 2. Drain cross-thread regular chunk frees (MPSC stack -> local freelist) */
  rtmem_chunk_hdr_t *rlist = __atomic_exchange_n (&shard->remote_free, (rtmem_chunk_hdr_t *) NULL, __ATOMIC_ACQUIRE);
  while (rlist != NULL)
    {
      rtmem_chunk_hdr_t *next = rtmem_chunk_rnode (rlist)->next;
      rtmem_extent_meta_t *meta = rtmem_side_table_lookup (rlist);
      assert (meta != NULL && meta->qctx_shard == shard);

      size_t csz = (size_t) (rlist->size_and_flags & RTMEM_SIZE_MASK);
      rlist->size_and_flags &= ~RTMEM_FLAG_REMOTE;

      bool ext_empty = rtmem_chunk_release (&shard->fl, rlist, meta);
      assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= csz);
      shard->local_live_chunks--;
      shard->local_live_bytes -= csz;

      if (ext_empty)
	{
	  rtmem_return_extent (meta, &shard->extents_head, &shard->segments_head, &shard->freeable_bytes,
			       &shard->mapped_bytes, qctx->account, rtmem_get_retain_cap (), false);
	}
      rlist = next;
    }
}

static rtmem_qctx_shard_t *
rtmem_qctx_get_or_create_shard (rtmem_query_ctx_t * qctx)
{
  uint64_t self = rtmem_self_tid ();

  /* Ultra-fast TLS cache hit (1 pointer compare, 0 atomics, 0 locks) */
  if (__builtin_expect (tls_last_qctx == qctx && tls_last_shard != NULL
			&& __atomic_load_n (&tls_last_shard->owner_tid, __ATOMIC_RELAXED) == self, 1))
    {
      return tls_last_shard;
    }

  /* Scan existing shards for one already owned by self, or adopt a detached shard */
  rtmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  while (cur != NULL)
    {
      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_ACQUIRE) == self)
	{
	  tls_last_qctx = qctx;
	  tls_last_shard = cur;
	  return cur;
	}
      cur = cur->next_shard;
    }

  /* Try to adopt any detached shard via O(1) CAS (0 -> self) */
  cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  while (cur != NULL)
    {
      uint64_t expected = 0;
      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_RELAXED) == 0
	  && __atomic_compare_exchange_n (&cur->owner_tid, &expected, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  rtmem_shard_drain_remote (cur);
	  tls_last_qctx = qctx;
	  tls_last_shard = cur;
	  return cur;
	}
      cur = cur->next_shard;
    }

  /* Allocate a new 64B-aligned shard and lock-free push to qctx->shards_head */
  rtmem_qctx_shard_t *shard =
    (rtmem_qctx_shard_t *) cub_aligned_alloc (64, sizeof (rtmem_qctx_shard_t), __FILE__, __LINE__);
  if (shard == NULL)
    {
      return NULL;
    }
  memset (shard, 0, sizeof (rtmem_qctx_shard_t));
  shard->owner_tid = self;
  shard->qctx = qctx;
  shard->next_seg_bytes = RTMEM_MIN_SEG_BYTES;
  shard->next_extent_bytes = RTMEM_MIN_EXTENT_BYTES;

  rtmem_qctx_shard_t *old_head = __atomic_load_n (&qctx->shards_head, __ATOMIC_RELAXED);
  do
    {
      shard->next_shard = old_head;
    }
  while (!__atomic_compare_exchange_n (&qctx->shards_head, &old_head, shard, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));

  tls_last_qctx = qctx;
  tls_last_shard = shard;
  return shard;
}

static void
rtmem_qctx_destroy_internal (rtmem_query_ctx_t * qctx)
{
  /* Single-winner guard against concurrent Detach & RequestDestroy */
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n (&qctx->destroyed, &expected, 1U, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
    {
      return;
    }

  assert (__atomic_load_n (&qctx->active_users, __ATOMIC_ACQUIRE) == 0);

  if (tls_last_qctx == qctx)
    {
      tls_last_qctx = NULL;
      tls_last_shard = NULL;
    }

#if !defined (NDEBUG)
  if (qctx->use_sys_malloc)
    {
      uint64_t leaked_chunks = 0;
      uint64_t leaked_bytes = 0;
      pthread_mutex_lock (&g_sys_qctx_lock);
      rtmem_sys_node_t *n = g_sys_qctx_all;
      while (n != NULL)
	{
	  rtmem_sys_node_t *next = n->next;
	  if (n->qctx == qctx)
	    {
	      if (n->prev != NULL)
		{
		  n->prev->next = n->next;
		}
	      else
		{
		  g_sys_qctx_all = n->next;
		}
	      if (n->next != NULL)
		{
		  n->next->prev = n->prev;
		}
	      leaked_chunks++;
	      leaked_bytes += n->size;
	      free (n->ptr);
	      free (n);
	    }
	  n = next;
	}
      pthread_mutex_unlock (&g_sys_qctx_lock);
      if (leaked_chunks > 0)
	{
	  __atomic_fetch_add (&g_stat_qctx_safety_chunks.v, leaked_chunks, __ATOMIC_RELAXED);
	  __atomic_fetch_add (&g_stat_qctx_safety_bytes.v, leaked_bytes, __ATOMIC_RELAXED);
	  er_log_debug (ARG_FILE_LINE,
			"rtmem query_ctx safety-net reclaim (sys_malloc): %llu chunks (%llu bytes)",
			(unsigned long long) leaked_chunks, (unsigned long long) leaked_bytes);
	  if (__atomic_load_n (&qctx->abnormal_exit, __ATOMIC_ACQUIRE) == 0)
	    {
	      assert (leaked_chunks == 0);
	    }
	}
      pthread_mutex_destroy (&qctx->sys_lock);
      if (qctx->owns_account && qctx->account != NULL)
	{
	  workmem_account_destroy (qctx->account);
	  qctx->account = NULL;
	}
      free (qctx);
      return;
    }
#endif

  /* Drain any final remote frees across all shards before checking safety-net leftovers */
  uint64_t leaked_chunks = 0;
  uint64_t leaked_bytes = 0;
  rtmem_heap_t *cur_heap = rtmem_current_thread_heap ();
  rtmem_qctx_shard_t *shard = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  while (shard != NULL)
    {
      rtmem_qctx_shard_t *next = shard->next_shard;
      rtmem_shard_drain_remote (shard);
      leaked_chunks += (uint64_t) shard->local_live_chunks;
      leaked_bytes += (uint64_t) shard->local_live_bytes;

      /* Unconditional safety-net reclaim of all remaining direct extents & segments */
      while (shard->direct_head != NULL)
	{
	  rtmem_free_direct_extent (shard->direct_head, &shard->direct_head, &shard->mapped_bytes, qctx->account);
	}
      bool can_park = (cur_heap != NULL && cur_heap->spare_seg == NULL && !rtmem_is_under_pressure ()
		       && rtmem_get_retain_cap () >= RTMEM_MIN_SEG_BYTES);
      while (shard->extents_head != NULL)
	{
	  rtmem_return_extent (shard->extents_head, &shard->extents_head, &shard->segments_head,
			       &shard->freeable_bytes, &shard->mapped_bytes, qctx->account,
			       can_park ? RTMEM_MIN_SEG_BYTES : 0, !can_park);
	}
      if (can_park && shard->segments_head != NULL)
	{
	  rtmem_segment_t *seg = shard->segments_head;
	  while (seg != NULL)
	    {
	      rtmem_segment_t *snext = seg->next;
	      if (rtmem_heap_try_park_seg (cur_heap, seg, &shard->segments_head, &shard->freeable_bytes))
		{
		  break;
		}
	      seg = snext;
	    }
	}
      rtmem_trim_segments (&shard->segments_head, &shard->freeable_bytes, 0, true);
      assert (shard->segments_head == NULL);
      assert (shard->mapped_bytes == 0);
      assert (shard->freeable_bytes == 0);
      free (shard);
      shard = next;
    }

  if (leaked_chunks > 0)
    {
      __atomic_fetch_add (&g_stat_qctx_safety_chunks.v, leaked_chunks, __ATOMIC_RELAXED);
      __atomic_fetch_add (&g_stat_qctx_safety_bytes.v, leaked_bytes, __ATOMIC_RELAXED);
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

  if (qctx->owns_account && qctx->account != NULL)
    {
      workmem_account_destroy (qctx->account);
      qctx->account = NULL;
    }
  free (qctx);
}

rtmem_query_ctx_t *
rtmem_qctx_create_with_account (int tran_index)
{
  workmem_query_account_t *acc = (workmem_query_account_t *) calloc (1, sizeof (workmem_query_account_t));
  if (acc == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (workmem_query_account_t));
      return NULL;
    }
  workmem_account_init (acc, tran_index);
  rtmem_query_ctx_t *qctx = rtmem_qctx_create (acc);
  if (qctx == NULL)
    {
      workmem_account_destroy (acc);
      return NULL;
    }
  qctx->owns_account = true;
  return qctx;
}

workmem_query_account_t *
rtmem_qctx_get_account (rtmem_query_ctx_t * qctx)
{
  return (qctx != NULL) ? qctx->account : NULL;
}

rtmem_query_ctx_t *
rtmem_qctx_create (workmem_query_account_t * account)
{
  rtmem_query_ctx_t *qctx =
    (rtmem_query_ctx_t *) cub_aligned_alloc (64, sizeof (rtmem_query_ctx_t), __FILE__, __LINE__);
  if (qctx == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (rtmem_query_ctx_t));
      return NULL;
    }
  memset (qctx, 0, sizeof (rtmem_query_ctx_t));
  qctx->active_users = 1U;	/* owner reference; released once by rtmem_qctx_destroy */
  qctx->account = account;
#if !defined (NDEBUG)
  qctx->use_sys_malloc = prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC);
  if (qctx->use_sys_malloc)
    {
      pthread_mutex_init (&qctx->sys_lock, NULL);
    }
#endif
  return qctx;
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
  uint64_t self = rtmem_self_tid ();
  rtmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
  while (cur != NULL)
    {
      uint64_t expected = 0;
      if (__atomic_load_n (&cur->owner_tid, __ATOMIC_RELAXED) == 0
	  && __atomic_compare_exchange_n (&cur->owner_tid, &expected, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
	{
	  rtmem_shard_drain_remote (cur);
	  if (tls_last_qctx != qctx)
	    {
	      tls_last_qctx = qctx;
	      tls_last_shard = cur;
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
  uint64_t self = rtmem_self_tid ();
  if (tls_last_qctx == qctx)
    {
      tls_last_qctx = NULL;
      tls_last_shard = NULL;
    }

#if !defined (NDEBUG)
  if (!qctx->use_sys_malloc)
#endif
    {
      /* Drain remote_free and release ownership of all shards owned by this thread (self -> DETACHED(0)). */
      rtmem_qctx_shard_t *cur = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE);
      while (cur != NULL)
	{
	  if (__atomic_load_n (&cur->owner_tid, __ATOMIC_RELAXED) == self)
	    {
	      rtmem_shard_drain_remote (cur);
	      __atomic_store_n (&cur->owner_tid, 0ULL, __ATOMIC_RELEASE);
	    }
	  cur = cur->next_shard;
	}
    }

  uint32_t prev = __atomic_fetch_sub (&qctx->active_users, 1U, __ATOMIC_ACQ_REL);
  assert (prev >= 1U);
  if (prev == 1U)
    {
      rtmem_qctx_destroy_internal (qctx);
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
	  rtmem_qctx_destroy_internal (qctx);
	}
    }
}

void *
rtmem_qctx_alloc (rtmem_query_ctx_t * qctx, size_t size)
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
      pthread_mutex_lock (&g_sys_qctx_lock);
      n->prev = NULL;
      n->next = g_sys_qctx_all;
      if (g_sys_qctx_all != NULL)
	{
	  g_sys_qctx_all->prev = n;
	}
      g_sys_qctx_all = n;
      pthread_mutex_unlock (&g_sys_qctx_lock);
      __atomic_fetch_add (&qctx->live_chunks, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add (&qctx->live_bytes, (int64_t) size, __ATOMIC_RELAXED);
      return p;
    }
#endif

  rtmem_qctx_shard_t *shard = rtmem_qctx_get_or_create_shard (qctx);
  if (shard == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }

  /* Opportunistically drain remote_free only if non-empty (1 relaxed load). */
  if (__builtin_expect (__atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED) != NULL
			|| __atomic_load_n (&shard->remote_direct_free, __ATOMIC_RELAXED) != NULL, 0))
    {
      rtmem_shard_drain_remote (shard);
    }

  size_t req_chunk = rtmem_align_up (size + sizeof (rtmem_chunk_hdr_t), RTMEM_ALIGN);
  if (req_chunk < RTMEM_MIN_CHUNK_BYTES)
    {
      req_chunk = RTMEM_MIN_CHUNK_BYTES;
    }

  if (size > RTMEM_DIRECT_THRESHOLD || req_chunk > RTMEM_MAX_EXTENT_BYTES - sizeof (rtmem_chunk_hdr_t))
    {
      rtmem_extent_meta_t *meta =
	rtmem_alloc_direct_extent (size, 1, shard->owner_tid, NULL, NULL, shard, &shard->direct_head,
				   &shard->mapped_bytes, qctx->account);
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      shard->local_live_chunks++;
      shard->local_live_bytes += meta->size;
      workmem_check_pressure_hook ();
      return meta->base;
    }

  rtmem_chunk_hdr_t *hdr = rtmem_fl_pop_fit (&shard->fl, req_chunk);
  rtmem_extent_meta_t *meta = NULL;
  if (__builtin_expect (hdr == NULL, 0))
    {
      size_t ext_sz = shard->next_extent_bytes;
      size_t min_need = rtmem_align_up (req_chunk + sizeof (rtmem_chunk_hdr_t), RTMEM_GRANULE_SIZE);
      if (ext_sz < min_need)
	{
	  ext_sz = min_need;
	}
      meta = rtmem_carve_extent (ext_sz, &shard->segments_head, &shard->next_seg_bytes, &shard->freeable_bytes,
				 &shard->mapped_bytes, qctx->account, rtmem_current_thread_heap ());
      if (meta == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      shard->next_extent_bytes = rtmem_next_extent_step (ext_sz);
      meta->heap_kind = RTMEM_KIND_QUERY_CTX;
      meta->qctx_shard = shard;

      meta->prev = NULL;
      meta->next = shard->extents_head;
      if (shard->extents_head != NULL)
	{
	  shard->extents_head->prev = meta;
	}
      shard->extents_head = meta;

      rtmem_extent_init_chunks (&shard->fl, meta->base, meta->size);
      hdr = rtmem_fl_pop_fit (&shard->fl, req_chunk);
      assert (hdr != NULL);
      workmem_check_pressure_hook ();
    }
  else
    {
      meta = rtmem_side_table_lookup (hdr);
      assert (meta != NULL && meta->qctx_shard == shard);
    }

  size_t before = meta->live_bytes;
  void *ptr = rtmem_chunk_take (&shard->fl, hdr, req_chunk, meta);
  size_t taken = meta->live_bytes - before;
  shard->local_live_chunks++;
  shard->local_live_bytes += taken;
  return ptr;
}

int64_t
rtmem_qctx_get_live_bytes (const rtmem_query_ctx_t * qctx)
{
  if (qctx == NULL)
    {
      return 0;
    }
#if !defined (NDEBUG)
  if (qctx->use_sys_malloc)
    {
      return __atomic_load_n (&qctx->live_bytes, __ATOMIC_RELAXED);
    }
#endif
  int64_t sum = 0;
  for (rtmem_qctx_shard_t * s = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE); s != NULL; s = s->next_shard)
    {
      sum += (int64_t) __atomic_load_n (&s->local_live_bytes, __ATOMIC_RELAXED);
    }
  return sum;
}

int64_t
rtmem_qctx_get_live_chunks (const rtmem_query_ctx_t * qctx)
{
  if (qctx == NULL)
    {
      return 0;
    }
#if !defined (NDEBUG)
  if (qctx->use_sys_malloc)
    {
      return __atomic_load_n (&qctx->live_chunks, __ATOMIC_RELAXED);
    }
#endif
  int64_t sum = 0;
  for (rtmem_qctx_shard_t * s = __atomic_load_n (&qctx->shards_head, __ATOMIC_ACQUIRE); s != NULL; s = s->next_shard)
    {
      sum += (int64_t) __atomic_load_n (&s->local_live_chunks, __ATOMIC_RELAXED);
    }
  return sum;
}

/* ==========================================================================
 * Unified Entry Points: rtmem_alloc / rtmem_realloc / rtmem_free
 * ========================================================================== */

void *
rtmem_alloc (UINTPTR heap_id, size_t size)
{
  if (size == 0)
    {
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
  if (__builtin_expect (rtmem_is_qctx_heap_id (heap_id), 0))
    {
      return rtmem_qctx_alloc (rtmem_heap_id_to_qctx (heap_id), size);
    }
  return rtmem_heap_alloc_internal ((rtmem_heap_t *) heap_id, size);
}

bool
rtmem_free (UINTPTR heap_id, void *ptr)
{
  if (ptr == NULL)
    {
      return false;
    }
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
	  __atomic_fetch_sub (&n->qctx->live_chunks, 1, __ATOMIC_RELAXED);
	  __atomic_fetch_sub (&n->qctx->live_bytes, (int64_t) n->size, __ATOMIC_RELAXED);
	  free (ptr);
	  free (n);
	  return false;
	}
      free (ptr);
      return true;
    }
#endif

  /* Fast-check the caller heap's first live extent before consulting the 2-level side table. */
  rtmem_extent_meta_t *meta = NULL;
  if (__builtin_expect (!rtmem_is_qctx_heap_id (heap_id), 1))
    {
      rtmem_extent_meta_t *first_ext = ((rtmem_heap_t *) heap_id)->extents_head;
      if (__builtin_expect (first_ext != NULL
			    && (uintptr_t) ((char *) ptr - (char *) first_ext->base) - sizeof (rtmem_chunk_hdr_t)
			    < first_ext->size - 2 * sizeof (rtmem_chunk_hdr_t), 1))
	{
	  meta = first_ext;
	}
    }
  if (__builtin_expect (meta == NULL, 0))
    {
      meta = rtmem_side_table_lookup (ptr);
    }
  if (__builtin_expect (meta == NULL, 0))
    {
#if !defined (NDEBUG)
      /* Under use_system_malloc=yes, a qctx-allocated pointer could be freed while heap_id is thread-local. */
      if (prm_get_bool_value (PRM_ID_USE_SYSTEM_MALLOC))
	{
	  free (ptr);
	  return true;
	}
      /* Non-rtmem (malloc) pointer passed to db_private_free while heap_id != 0! */
      assert (!"non-rtmem (malloc) pointer passed to db_private_free with heap_id != 0");
#endif
      __atomic_fetch_add (&g_stat_misrouted_free.v, 1ULL, __ATOMIC_RELAXED);
      free (ptr);
      return false;
    }

  if (meta->heap_kind == RTMEM_KIND_THREAD_LOCAL)
    {
      rtmem_heap_t *heap = meta->owner_heap;
      assert (heap != NULL);
      assert (meta->owner_tid == rtmem_self_tid ());
      assert (heap->owner_tid == rtmem_self_tid ());

      rtmem_chunk_hdr_t *hdr = ((rtmem_chunk_hdr_t *) ptr) - 1;
      size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
      rtmem_freelist_t *fl = (meta->subheap != NULL) ? &meta->subheap->fl : &heap->fl;
      rtmem_extent_meta_t **ext_head = (meta->subheap != NULL) ? &meta->subheap->extents_head : &heap->extents_head;

      bool ext_empty = rtmem_chunk_release (fl, hdr, meta);
      if (meta->subheap != NULL)
	{
	  assert (meta->subheap->live_chunks > 0 && meta->subheap->live_bytes >= csz);
	  meta->subheap->live_chunks--;
	  meta->subheap->live_bytes -= csz;
	}
      else
	{
	  assert (heap->live_chunks > 0 && heap->live_bytes >= csz);
	  heap->live_chunks--;
	  heap->live_bytes -= csz;
	}

      if (__builtin_expect (ext_empty, 0))
	{
	  bool pressure = rtmem_is_under_pressure () || (heap->seen_reclaim_epoch != rtmem_get_reclaim_epoch ());
	  if (pressure || meta->size > RTMEM_MIN_EXTENT_BYTES || *ext_head != meta || meta->next != NULL)
	    {
	      rtmem_return_extent (meta, ext_head, &heap->segments_head, &heap->freeable_bytes,
				   &heap->untunable_bytes, heap->account, rtmem_get_retain_cap (), pressure);
	    }
	  else
	    {
	      /* Keep the sole minimum-size extent warm for the rest of this request; clear_internal returns it. */
	      rtmem_fl_insert (fl, (rtmem_chunk_hdr_t *) meta->base);
	    }
	}
      else
	{
	  rtmem_heap_check_reclaim (heap);
	}
      return true;
    }

  if (meta->heap_kind == RTMEM_KIND_QUERY_CTX)
    {
      rtmem_qctx_shard_t *shard = meta->qctx_shard;
      assert (shard != NULL);
      rtmem_query_ctx_t *qctx = shard->qctx;
      assert (__atomic_load_n (&qctx->destroyed, __ATOMIC_ACQUIRE) == 0);

      rtmem_chunk_hdr_t *hdr = ((rtmem_chunk_hdr_t *) ptr) - 1;
      assert ((hdr->size_and_flags & RTMEM_FLAG_IN_USE) != 0);

      uint64_t self = rtmem_self_tid ();
      if (__builtin_expect (__atomic_load_n (&shard->owner_tid, __ATOMIC_ACQUIRE) == self, 1))
	{
	  /* Primary fast path: local free on owned shard (0 locks, 0 atomics on freelist!) */
	  size_t csz = (size_t) (hdr->size_and_flags & RTMEM_SIZE_MASK);
	  bool ext_empty = rtmem_chunk_release (&shard->fl, hdr, meta);
	  assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= csz);
	  shard->local_live_chunks--;
	  shard->local_live_bytes -= csz;

	  if (ext_empty)
	    {
	      rtmem_return_extent (meta, &shard->extents_head, &shard->segments_head, &shard->freeable_bytes,
				   &shard->mapped_bytes, qctx->account, rtmem_get_retain_cap (), false);
	    }
	}
      else
	{
	  /* Streaming cross-thread free (e.g. HJOIN_EXCH_BATCH): 1 CAS onto MPSC remote_free stack */
	  assert ((hdr->size_and_flags & RTMEM_FLAG_REMOTE) == 0);
	  hdr->size_and_flags |= RTMEM_FLAG_REMOTE;
	  rtmem_chunk_hdr_t *old = __atomic_load_n (&shard->remote_free, __ATOMIC_RELAXED);
	  do
	    {
	      rtmem_chunk_rnode (hdr)->next = old;
	    }
	  while (!__atomic_compare_exchange_n (&shard->remote_free, &old, hdr, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
	}
      return false;
    }

  /* RTMEM_KIND_DIRECT_MMAP (> 1 MiB) */
  assert (meta->heap_kind == RTMEM_KIND_DIRECT_MMAP);
  assert (meta->base == ptr);

  if (meta->is_qctx_direct)
    {
      rtmem_qctx_shard_t *shard = meta->qctx_shard;
      rtmem_query_ctx_t *qctx = shard->qctx;
      uint64_t self = rtmem_self_tid ();
      if (__builtin_expect (__atomic_load_n (&shard->owner_tid, __ATOMIC_ACQUIRE) == self, 1))
	{
	  size_t map_bytes = meta->size;
	  assert (shard->local_live_chunks > 0 && shard->local_live_bytes >= map_bytes);
	  shard->local_live_chunks--;
	  shard->local_live_bytes -= map_bytes;
	  rtmem_free_direct_extent (meta, &shard->direct_head, &shard->mapped_bytes, qctx->account);
	}
      else
	{
	  rtmem_extent_meta_t *old = __atomic_load_n (&shard->remote_direct_free, __ATOMIC_RELAXED);
	  do
	    {
	      meta->owner_heap = (rtmem_heap_t *) old;	/* intrusive MPSC link */
	    }
	  while (!__atomic_compare_exchange_n (&shard->remote_direct_free, &old, meta, 1,
					       __ATOMIC_RELEASE, __ATOMIC_RELAXED));
	}
      return false;
    }
  else
    {
      rtmem_heap_t *heap = meta->owner_heap;
      assert (heap != NULL && meta->owner_tid == rtmem_self_tid ());
      size_t map_bytes = meta->size;
      if (meta->subheap != NULL)
	{
	  assert (meta->subheap->live_chunks > 0 && meta->subheap->live_bytes >= map_bytes);
	  meta->subheap->live_chunks--;
	  meta->subheap->live_bytes -= map_bytes;
	  rtmem_free_direct_extent (meta, &meta->subheap->direct_head, &heap->untunable_bytes, heap->account);
	}
      else
	{
	  assert (heap->live_chunks > 0 && heap->live_bytes >= map_bytes);
	  heap->live_chunks--;
	  heap->live_bytes -= map_bytes;
	  rtmem_free_direct_extent (meta, &heap->direct_head, &heap->untunable_bytes, heap->account);
	}
      return true;
    }
}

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
      void *np = realloc (ptr, new_size);
      if (np == NULL)
	{
	  if (old_n != NULL)
	    {
	      pthread_mutex_lock (&g_sys_qctx_lock);
	      old_n->prev = NULL;
	      old_n->next = g_sys_qctx_all;
	      if (g_sys_qctx_all != NULL)
		{
		  g_sys_qctx_all->prev = old_n;
		}
	      g_sys_qctx_all = old_n;
	      pthread_mutex_unlock (&g_sys_qctx_lock);
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return NULL;
	}
      if (old_n != NULL)
	{
	  int64_t delta = (int64_t) new_size - (int64_t) old_n->size;
	  old_n->ptr = np;
	  old_n->size = new_size;
	  __atomic_fetch_add (&old_n->qctx->live_bytes, delta, __ATOMIC_RELAXED);
	  pthread_mutex_lock (&g_sys_qctx_lock);
	  old_n->prev = NULL;
	  old_n->next = g_sys_qctx_all;
	  if (g_sys_qctx_all != NULL)
	    {
	      g_sys_qctx_all->prev = old_n;
	    }
	  g_sys_qctx_all = old_n;
	  pthread_mutex_unlock (&g_sys_qctx_lock);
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
      __atomic_fetch_add (&g_stat_misrouted_free.v, 1ULL, __ATOMIC_RELAXED);
      void *np = realloc (ptr, new_size);
      if (np == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	}
      return np;
    }

  size_t old_payload = 0;
  if (meta->heap_kind == RTMEM_KIND_DIRECT_MMAP)
    {
      old_payload = meta->size;
      if (new_size <= meta->size && new_size > RTMEM_DIRECT_THRESHOLD / 2U)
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

  void *new_ptr = rtmem_alloc (heap_id, new_size);
  if (new_ptr == NULL)
    {
      return NULL;
    }
  memcpy (new_ptr, ptr, (old_payload < new_size) ? old_payload : new_size);
  (void) rtmem_free (heap_id, ptr);
  return new_ptr;
}

void *
rtmem_qctx_realloc (rtmem_query_ctx_t * qctx, void *ptr, size_t new_size)
{
  return rtmem_realloc (rtmem_qctx_to_heap_id (qctx), ptr, new_size);
}
