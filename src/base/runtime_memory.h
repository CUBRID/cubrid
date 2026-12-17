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
 * runtime_memory.h - Server runtime memory allocator (thread-local heaps,
 *                    subheaps, scratch stack, and query-lifetime contexts)
 */

#ifndef _RUNTIME_MEMORY_H_
#define _RUNTIME_MEMORY_H_

#include "config.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "porting.h"

/*
 * Heap ID tagging convention (stored in THREAD_ENTRY::private_heap_id / HL_HEAPID):
 *   0                       -> global system malloc/free (shared caches, long-lived state)
 *   1 (RTMEM_SYS_MALLOC_ID) -> optdebug use_system_malloc=yes pass-through
 *   even non-zero pointer   -> rtmem_heap_t * (thread-local request-lifetime runtime heap)
 *   odd pointer (> 1)       -> (rtmem_query_ctx_t *)(heap_id & ~1) (query-lifetime context)
 */
#define RTMEM_SYS_MALLOC_ID   ((UINTPTR) 1)
#define RTMEM_QCTX_TAG_BIT    ((UINTPTR) 1)

/* Forward declarations */
typedef struct rtmem_heap rtmem_heap_t;
typedef struct rtmem_subheap rtmem_subheap_t;
typedef struct rtmem_query_ctx rtmem_query_ctx_t;
typedef struct rtmem_qctx_shard rtmem_qctx_shard_t;
typedef struct workmem_query_account workmem_query_account_t;

typedef struct rtmem_scratch_mark
{
  void *slab;
  size_t offset;
} rtmem_scratch_mark_t;

typedef struct rtmem_global_stats
{
  int64_t untunable_bytes;
  int64_t tunable_bytes;
  int64_t freeable_bytes;
  int64_t total_bytes;
  uint64_t qctx_safety_reclaimed_bytes;
  uint64_t qctx_safety_reclaimed_chunks;
  uint64_t req_safety_reclaimed_bytes;
  uint64_t req_safety_reclaimed_chunks;
  uint64_t misrouted_free_cnt;
  uint64_t os_mmap_cnt;
  uint64_t os_munmap_cnt;
  uint64_t os_decommit_bytes;
} rtmem_global_stats_t;

/* Inline helpers for heap ID classification */
static inline bool
rtmem_is_qctx_heap_id (UINTPTR heap_id)
{
  return (heap_id > RTMEM_SYS_MALLOC_ID) && ((heap_id & RTMEM_QCTX_TAG_BIT) != 0);
}

static inline UINTPTR
rtmem_qctx_to_heap_id (rtmem_query_ctx_t * qctx)
{
  return (qctx != NULL) ? (((UINTPTR) qctx) | RTMEM_QCTX_TAG_BIT) : (UINTPTR) 0;
}

static inline rtmem_query_ctx_t *
rtmem_heap_id_to_qctx (UINTPTR heap_id)
{
  return rtmem_is_qctx_heap_id (heap_id) ? (rtmem_query_ctx_t *) (heap_id & ~RTMEM_QCTX_TAG_BIT) : NULL;
}

/* Global initialization / shutdown / configuration */
extern void rtmem_global_init (void);
extern void rtmem_global_finalize (void);
extern void rtmem_set_retain_cap (size_t cap_bytes);
extern size_t rtmem_get_retain_cap (void);

/* Hard-limit Stage 1 reclaim epoch (atomic; threads self-drain on epoch change) */
extern uint64_t rtmem_request_global_reclaim (void);
extern uint64_t rtmem_get_reclaim_epoch (void);
extern void rtmem_set_pressure_mode (bool under_pressure);
extern bool rtmem_is_under_pressure (void);

/* Global accounting queries and updates (used by work_memory and session states) */
extern int64_t rtmem_get_untunable_bytes (void);
extern int64_t rtmem_get_tunable_bytes (void);
extern int64_t rtmem_get_freeable_bytes (void);
extern int64_t rtmem_get_total_bytes (void);
extern void rtmem_account_tunable_delta (int64_t delta_bytes);
extern void rtmem_account_external_untunable_delta (int64_t delta_bytes);
extern void *rtmem_thread_pop_workbuf (size_t map_sz);
extern bool rtmem_thread_park_workbuf (void *ptr, size_t map_sz);
extern void rtmem_get_global_stats (rtmem_global_stats_t * out_stats);

/* Thread-local runtime heap API (replaces hl_lea in memory_alloc.c) */
extern UINTPTR rtmem_heap_create (void);
extern void rtmem_heap_clear (UINTPTR heap_id);
extern void rtmem_heap_trim_idle (UINTPTR heap_id);
extern void rtmem_heap_drain_freeable (UINTPTR heap_id);
extern void rtmem_heap_destroy (UINTPTR heap_id);
extern void rtmem_heap_bind_account (UINTPTR heap_id, workmem_query_account_t * account);
extern workmem_query_account_t *rtmem_heap_get_account (UINTPTR heap_id);

/* Core allocation / reallocation / free entry points (work for both thread-local and query_ctx heap IDs) */
extern void *rtmem_alloc (UINTPTR heap_id, size_t size);
extern void *rtmem_realloc (UINTPTR heap_id, void *ptr, size_t new_size);
/* Returns true if ptr was freed from a thread-local heap (for optdebug rc_track), false otherwise. */
extern bool rtmem_free (UINTPTR heap_id, void *ptr);

/* Hierarchical subheap API (on a thread-local runtime heap) */
extern rtmem_subheap_t *rtmem_subheap_create (UINTPTR heap_id, rtmem_subheap_t * parent, const char *tag);
extern void *rtmem_subheap_alloc (rtmem_subheap_t * sh, size_t size);
extern void rtmem_subheap_reset (rtmem_subheap_t * sh);
extern void rtmem_subheap_destroy (rtmem_subheap_t * sh);

/* Separate LIFO scratch stack API (on a thread-local runtime heap) */
extern void rtmem_scratch_mark (UINTPTR heap_id, rtmem_scratch_mark_t * mark);
extern void *rtmem_scratch_alloc (UINTPTR heap_id, size_t size);
extern void rtmem_scratch_reset (UINTPTR heap_id, const rtmem_scratch_mark_t * mark);

/* Query-lifetime context (query_ctx) API: per-thread shards, O(1) shard adopt, MPSC remote_free */
extern rtmem_query_ctx_t *rtmem_qctx_create (workmem_query_account_t * account);
extern rtmem_query_ctx_t *rtmem_qctx_create_with_account (int tran_index);
extern workmem_query_account_t *rtmem_qctx_get_account (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_attach (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_detach (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_adopt_detached_shards (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_mark_abnormal (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_destroy (rtmem_query_ctx_t * qctx, bool abnormal);
extern void *rtmem_qctx_alloc (rtmem_query_ctx_t * qctx, size_t size);
extern void *rtmem_qctx_realloc (rtmem_query_ctx_t * qctx, void *ptr, size_t new_size);
extern int64_t rtmem_qctx_get_live_bytes (const rtmem_query_ctx_t * qctx);
extern int64_t rtmem_qctx_get_live_chunks (const rtmem_query_ctx_t * qctx);

#endif /* _RUNTIME_MEMORY_H_ */
