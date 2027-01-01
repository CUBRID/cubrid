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
 * memory_segment.h - Work memory allocator (thread-local heaps,
 *                    query-lifetime contexts, query accounts,
 *                    and two-stage hard-limit enforcement).
 *                    The client library has the heaps only.
 */

#ifndef _MEMORY_SEGMENT_H_
#define _MEMORY_SEGMENT_H_

#include "config.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#if defined (__cplusplus)
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#endif

#include "porting.h"
#if defined (SERVER_MODE) && !defined (NDEBUG)
#include "resource_origin.hpp"
#endif

/*
 * Heap ID tagging convention (stored in THREAD_ENTRY::private_heap_id / HL_HEAPID):
 *   0                       -> global system malloc/free (SA/CS only; asserted in SERVER_MODE optdebug)
 *   1 (MEMSEG_SYS_MALLOC_ID) -> optdebug use_system_malloc=yes pass-through
 *   2 (MEMSEG_EMERGENCY_SYS_HEAP_ID) -> explicit emergency sys malloc/free (log_rv_restartable only)
 *   low bits 00, not 0      -> workmem_heap_t * (thread-local request-lifetime runtime heap)
 *   low bits 01, over 1     -> (workmem_query_ctx_t *)(heap_id & ~1) (query-lifetime context)
 *   low bits 10, over 2     -> (memseg_ext_hdr_t *)(heap_id & ~2) (session heap or named shared heap)
 *   low bits 11             -> (shmem_arena_t *)(heap_id & ~3) (a cached object that is built once)
 */
#define MEMSEG_SYS_MALLOC_ID          ((UINTPTR) 1)
#define MEMSEG_EMERGENCY_SYS_HEAP_ID  ((UINTPTR) 2)
#define MEMSEG_QCTX_TAG_BIT           ((UINTPTR) 1)
#define MEMSEG_EXT_TAG_BIT     ((UINTPTR) 2)
#define MEMSEG_TAG_MASK        ((UINTPTR) 3)
#define MEMSEG_ARENA_TAG_BITS  ((UINTPTR) 3)	/* the tag bit too, so the fast paths leave it to the slow ones */

#define MEMSEG_EXT_SESSION     1U
#define MEMSEG_EXT_SHARED      2U

typedef struct memseg_ext_hdr
{
  uint32_t ext_kind;		/* MEMSEG_EXT_SESSION or MEMSEG_EXT_SHARED */
  uint32_t aux;
} memseg_ext_hdr_t;

/* Forward declarations */
typedef struct workmem_heap workmem_heap_t;
typedef struct workmem_query_ctx workmem_query_ctx_t;
typedef struct workmem_qctx_shard workmem_qctx_shard_t;
typedef struct workmem_session_heap workmem_session_heap_t;
typedef struct shmem_heap shmem_heap_t;
typedef struct shmem_tcache shmem_tcache_t;

/* Named shared heap owners (Owner 5). Names identify subsystem owners, never containers. */
typedef enum shmem_id
{
  SHMEM_ID_PAGE_BUFFER = 0,	/* PREACCOUNTED */
  SHMEM_ID_PGBUF_CTRL,
  SHMEM_ID_LOG_BUFFER,		/* PREACCOUNTED */
  SHMEM_ID_LOG_MGR,
  SHMEM_ID_DWB_BUFFER,		/* PREACCOUNTED */
  SHMEM_ID_DWB_CTRL,
  SHMEM_ID_DISK_MGR,
  SHMEM_ID_FILE_MGR,
  SHMEM_ID_FILE_IO,
  SHMEM_ID_BESTSPACE,
  SHMEM_ID_OOS_BESTSPACE,
  SHMEM_ID_HEAP_CACHE,
  SHMEM_ID_INDEX_LOAD,
  SHMEM_ID_CATALOG_REPR,
  SHMEM_ID_DOMAIN_CACHE,
  SHMEM_ID_VALUE_AREA,
  SHMEM_ID_TRAN_TABLE,
  SHMEM_ID_TRAN_2PC,
  SHMEM_ID_LOCK_TABLE,
  SHMEM_ID_MVCC,
  SHMEM_ID_VACUUM,
  SHMEM_ID_LOG_RECOVERY,
  SHMEM_ID_CDC,
  SHMEM_ID_WRITESET,
  SHMEM_ID_CONN_TABLE,
  SHMEM_ID_COMM_BUF,
  SHMEM_ID_SESSION_TABLE,
  SHMEM_ID_XCACHE_META,
  SHMEM_ID_FPCACHE_META,
  SHMEM_ID_PARTITION_CACHE,
  SHMEM_ID_LIST_CACHE,
  SHMEM_ID_QUERY_MGR,
  SHMEM_ID_SCAN_OID_POOL,
  SHMEM_ID_DBLINK_2PC,
  SHMEM_ID_THREAD_MGR,
  SHMEM_ID_PERFMON,
  SHMEM_ID_PL_SERVER,
  SHMEM_ID_BOOT_CONFIG,
  SHMEM_ID_ERROR_MGR,
  SHMEM_ID_CPP_RUNTIME,
  SHMEM_ID_NO_OWNER,
  SHMEM_ID_LOADDB,
  SHMEM_ID_COUNT
} shmem_id_t;

typedef struct shmem_stat
{
  const char *name;
  uint64_t live_bytes;
  uint64_t held_bytes;
  uint64_t free_bytes;
  bool preaccounted;
} shmem_stat_t;

#define WORKMEM_ACC_FLAG_SESSION       0x1U
#define WORKMEM_ACC_FLAG_KILLED        0x2U
#define WORKMEM_ACC_FLAG_ABORTED_SEEN  0x4U
#define WORKMEM_ACC_FLAG_MUST_FAIL     0x8U	/* never cleared before the account ends */
#define WORKMEM_ACC_FLAG_NO_ABORT      0x10U	/* the same: the statement has committed work of its own */
#define WORKMEM_ACC_FLAG_MASK          0x1FU
#define WORKMEM_ACC_ABORT_KIB_SHIFT    5U
#define WORKMEM_ACC_ABORT_KIB_MAX      0x07FFFFFFU

#define WORKMEM_ABORT_NONE             0U
#define WORKMEM_ABORT_MARKED           1U
#define WORKMEM_ABORT_INTERRUPT        2U

/* Combined per-query memory account (coordinator + parallel workers + query_ctx),
 * or persistent per-session account (WORKMEM_ACC_FLAG_SESSION) for session variables
 * and holdable temp files. Fits within a single 64B cache line. */
typedef struct workmem_query_account
{
  int64_t untunable_bytes;	/* atomic */
  int64_t tunable_bytes;	/* atomic: used bytes of the workareas whose memory is not in untunable_bytes */
  uint64_t ref_and_bound;	/* atomic: low 32b = refcount, high 32b = bound_threads */
  uint32_t abort_req;		/* atomic: set by Stage 2 hard-limit enforcement */
  uint16_t active;		/* atomic: (stripe + 1) while registered */
  uint16_t no_memory;		/* atomic: the system had no memory for a value (workmem_set_no_memory ()); nothing to do with the
				 * limit. Set for the rest of the statement */
  struct workmem_query_account *prev;
  struct workmem_query_account *next;
  uint32_t tran_tag;		/* atomic: high 12b gen, low 20b (tran_index + 1, 0 = detached) */
  uint32_t session_id;		/* owning SESSION_ID, or 0 if none/SA */
  uint32_t abort_since_sec;	/* atomic: monotonic sec when it was first marked; written under its bucket lock */
  uint32_t flags;		/* atomic: low 5b WORKMEM_ACC_FLAG_*, high 27b KiB: what its session held when it was
				 * chosen; while abort_since_sec is 0, what it held itself when the scan began to watch
				 * its growth (0: not watched) */
} workmem_query_account_t;


#define WORKMEM_KILL_QUEUE_CAP         64U

typedef struct workmem_pending_kill
{
  int tran_index;		/* < 0: no connection held the session when it was chosen */
  uint32_t session_id;
} workmem_pending_kill_t;

typedef void (*workmem_pressure_cb_t) (void);
typedef void (*workmem_untunable_cb_t) (void);
typedef bool (*workmem_tran_eligible_cb_t) (int tran_index, uint32_t session_id);

/* Inline helpers for heap ID classification */
static inline bool
workmem_is_qctx_heap_id (UINTPTR heap_id)
{
  return (heap_id > MEMSEG_EMERGENCY_SYS_HEAP_ID) && ((heap_id & MEMSEG_ARENA_TAG_BITS) == MEMSEG_QCTX_TAG_BIT);
}

static inline UINTPTR
workmem_qctx_to_heap_id (workmem_query_ctx_t * qctx)
{
  return (qctx != NULL) ? (((UINTPTR) qctx) | MEMSEG_QCTX_TAG_BIT) : (UINTPTR) 0;
}

static inline workmem_query_ctx_t *
workmem_heap_id_to_qctx (UINTPTR heap_id)
{
  return workmem_is_qctx_heap_id (heap_id) ? (workmem_query_ctx_t *) (heap_id & ~MEMSEG_QCTX_TAG_BIT) : NULL;
}

/*
 * Arena: the memory of a cached object that is built once, only read afterwards and dropped whole, by any thread. It
 * takes small extents from a pool that all arenas share. A free of its memory does nothing.
 */
typedef struct shmem_arena shmem_arena_t;
#define SHMEM_ARENA_MAX_POOL_BLOCK ((size_t) 500U * 1024U)	/* a larger one gets a mapping of its own */
#define SHMEM_ARENA_HEAD_BYTES 192	/* at most, of its first extent */
#if !defined (CS_MODE)
extern void shmem_set_pool_limit (size_t limit_bytes);
extern size_t shmem_get_pool_bytes (size_t * free_bytes);
extern shmem_arena_t *shmem_arena_create_limited (size_t expected_bytes);
extern void shmem_set_fpcache_pool_limit (size_t limit_bytes);
extern size_t shmem_get_fpcache_pool_bytes (size_t * free_bytes);
extern shmem_arena_t *shmem_fpcache_arena_create_limited (size_t expected_bytes);
extern void *shmem_arena_alloc (shmem_arena_t * arena, size_t size, size_t align);
extern void shmem_arena_close (shmem_arena_t * arena);
extern void shmem_arena_destroy (shmem_arena_t * arena);
extern size_t shmem_arena_get_held_bytes (const shmem_arena_t * arena);
extern void *shmem_arena_extend (shmem_arena_t * arena, size_t size);
#endif /* !CS_MODE */

static inline bool
memseg_is_ext_heap_id (UINTPTR heap_id)
{
  return (heap_id > MEMSEG_EXT_TAG_BIT) && ((heap_id & MEMSEG_TAG_MASK) == MEMSEG_EXT_TAG_BIT);
}

static inline memseg_ext_hdr_t *
memseg_heap_id_to_ext (UINTPTR heap_id)
{
  return memseg_is_ext_heap_id (heap_id) ? (memseg_ext_hdr_t *) (heap_id & ~MEMSEG_TAG_MASK) : NULL;
}

static inline bool
workmem_is_session_heap_id (UINTPTR heap_id)
{
  memseg_ext_hdr_t *h = memseg_heap_id_to_ext (heap_id);
  return h != NULL && h->ext_kind == MEMSEG_EXT_SESSION;
}

static inline UINTPTR
workmem_session_to_heap_id (workmem_session_heap_t * sheap)
{
  return (sheap != NULL) ? (((UINTPTR) sheap) | MEMSEG_EXT_TAG_BIT) : (UINTPTR) 0;
}

static inline workmem_session_heap_t *
workmem_heap_id_to_session (UINTPTR heap_id)
{
  return workmem_is_session_heap_id (heap_id) ? (workmem_session_heap_t *) (heap_id & ~MEMSEG_TAG_MASK) : NULL;
}

static inline bool
shmem_is_heap_id (UINTPTR heap_id)
{
  memseg_ext_hdr_t *h = memseg_heap_id_to_ext (heap_id);
  return h != NULL && h->ext_kind == MEMSEG_EXT_SHARED;
}

static inline shmem_heap_t *
shmem_heap_id_to_heap (UINTPTR heap_id)
{
  return shmem_is_heap_id (heap_id) ? (shmem_heap_t *) (heap_id & ~MEMSEG_TAG_MASK) : NULL;
}

/* Session heap (Owner 3) and Named Shared Heap (Owner 5) APIs */
#if !defined (CS_MODE)
extern workmem_session_heap_t *workmem_session_heap_create (workmem_query_account_t * account);
extern void workmem_session_heap_destroy (workmem_session_heap_t * sheap);
extern void *workmem_session_alloc (workmem_session_heap_t * sheap, size_t size);
extern void *workmem_session_realloc (workmem_session_heap_t * sheap, void *ptr, size_t new_size);
extern void workmem_session_free (workmem_session_heap_t * sheap, void *ptr);

extern UINTPTR shmem_get_heap_id_unlimited (shmem_id_t id);
#if defined (SERVER_MODE)
extern void *const g_shmem_heap_ptrs[SHMEM_ID_COUNT];

static inline UINTPTR
shmem_get_heap_id_inline_unlimited (shmem_id_t id)
{
  return ((UINTPTR) g_shmem_heap_ptrs[id]) | MEMSEG_EXT_TAG_BIT;
}
#endif
extern void *shmem_heap_alloc_unlimited (shmem_id_t id, size_t size);
extern void *shmem_heap_alloc_aligned_unlimited (shmem_id_t id, size_t alignment, size_t size);
/*
 * Under a positive shared_memory_limit, shared-heap allocation APIs split into two families:
 *   *_limited   : may refuse at the limit; the caller must handle NULL or error.
 *   *_unlimited : counted in held_bytes, wakes eviction, never refused below SHMEM_LARGE_REFUSE_THRESHOLD (1 MiB);
 *                 a single block >= 1 MiB is refused. Run `grep '_unlimited'` to find every open site.
 * One exception by name: shmem_heap_alloc_never_refused () takes a block of any size, and so does
 * shmem_heap_realloc_never_refused (). Their callers:
 *   - the request of a client that has a transaction: refused there, the client would lose the connection and the
 *     transaction. The request itself is refused after it, in net_server_request ().
 *   - the replication records of serials and of statements: what they describe is done and is not rolled back.
 *   - what is left of a reply when the socket is full: refused there, the connection would be lost, too.
 *   - the text of a trace or a plan (port_open_memstream (), json_builder.cpp), which would be cut without an error.
 *   - the queue and the participants of the global transactions: their decision is made and has to reach the other
 *     servers.
 *   - the reply of a CALL that ended with an error: refused there, the client would get another error.
 * Two callers are never refused, in either family and at any size (css_caller_is_never_refused ()): a thread that
 * serves no client, as nobody could take the error, and the log copier and the log applier, as a refused row would be
 * missing on the slave.
 * shmem_heap_alloc*_unlimited_throwing () also skips the >= 1 MiB refusal when the caller holds a page, csect or
 * topop so std::bad_alloc cannot stop the server.
 */
extern void *shmem_heap_alloc_limited (shmem_id_t id, size_t size);
/* For memory that its owner keeps until the server ends, such as the entries of the row locks. It is refused earlier than
 * the others: half of what the limit has above the startup minimum, 16 MiB at most, stays free. Without it the server
 * would refuse all new work for good, although no transaction is left. With dba_may_take, the DBA connection of the
 * emergency slot gets it nevertheless, from the first half of that room: the locks of others must not keep the DBA out. */
extern void *shmem_heap_alloc_limited_keep_room (shmem_id_t id, size_t size, bool dba_may_take);
extern void *shmem_heap_calloc_limited (shmem_id_t id, size_t num, size_t size);
extern void *shmem_heap_realloc_limited (shmem_id_t id, void *ptr, size_t new_size);
extern char *shmem_heap_strdup_limited (shmem_id_t id, const char *str);
extern bool shmem_admit_request_limited (size_t est_bytes);
extern void *shmem_heap_alloc_never_refused (shmem_id_t id, size_t size);
extern void *shmem_heap_realloc_never_refused (shmem_id_t id, void *ptr, size_t new_size);
extern void *shmem_heap_alloc_unlimited_throwing (shmem_id_t id, size_t size);
extern void *shmem_heap_alloc_aligned_unlimited_throwing (shmem_id_t id, size_t alignment, size_t size);
extern void *shmem_heap_calloc_unlimited (shmem_id_t id, size_t num, size_t size);
extern void *shmem_heap_realloc_unlimited (shmem_id_t id, void *ptr, size_t new_size);
extern char *shmem_heap_strdup_unlimited (shmem_id_t id, const char *str);
extern void shmem_heap_free (void *ptr);
#if defined (SERVER_MODE)
extern void shmem_tcache_flush (shmem_tcache_t * tc);
extern void shmem_tcache_destroy (shmem_tcache_t ** tc_p);
#endif
extern bool memseg_try_free (void *ptr);
extern int64_t shmem_get_non_preaccounted_held_bytes (void);
extern void shmem_set_budget (size_t min_required_bytes, size_t limit_bytes, bool hard_limit);
extern size_t shmem_get_min_required_bytes (void);
extern size_t shmem_get_limit_bytes (void);
extern bool shmem_is_hard_limit (void);
typedef bool (*shmem_evict_cb_t) (bool urgent, uint64_t seen_gen, size_t wanted_bytes);
extern void shmem_set_evict_cb (shmem_evict_cb_t cb);
typedef size_t (*shmem_evictable_cb_t) (void);
extern void shmem_set_evictable_cb (shmem_evictable_cb_t cb);
extern size_t shmem_get_evictable_upper_bytes (void);
extern void shmem_set_evict_tid (uint64_t tid);
extern uint64_t shmem_self_tid (void);
extern bool shmem_try_charge_external_limited (size_t bytes, bool allow_reclaim);
/* Counts external bytes in held_bytes without refusing (log_prior_inflight after drain-wait where failure is fatal). */
extern void shmem_charge_external_unlimited (size_t bytes);
extern void shmem_uncharge_external (size_t bytes);
extern int64_t shmem_get_held_bytes (void);
extern size_t shmem_get_reserve_bytes (void);
extern void shmem_set_reserve_bytes (size_t reserve_bytes);
extern uint64_t shmem_get_eviction_count (void);
extern uint64_t shmem_get_evict_gen_a (void);
extern uint64_t shmem_finish_evict_round_a (void);
extern bool shmem_consume_proactive_evict (void);
extern void shmem_record_evict_wait (uint64_t wait_usecs);
extern void shmem_get_evict_wait_stats (uint64_t * wait_count, uint64_t * wait_usecs);
extern void shmem_reset_vain_wait (void);
#define SHMEM_DBA_RESERVE_BYTES ((size_t) (512U * 1024U))
#define SHMEM_RV_RESERVE_BYTES  ((size_t) (2U * 1024U * 1024U))
typedef bool (*shmem_dba_cb_t) (void);
typedef bool (*shmem_dba_claim_cb_t) (size_t bytes);
/* Whether the caller is the DBA that gets memory refused to the others (css_take_emergency_dba_bytes ()). */
typedef bool (*shmem_dba_take_cb_t) (size_t bytes);
extern void shmem_set_dba_emergency_cb (shmem_dba_cb_t cb);
extern void shmem_set_dba_emergency_claim_cb (shmem_dba_claim_cb_t cb);
extern void shmem_set_dba_emergency_take_cb (shmem_dba_take_cb_t cb);
typedef bool (*shmem_holds_resource_cb_t) (void);
extern void shmem_set_holds_resource_cb (shmem_holds_resource_cb_t cb);
typedef bool (*shmem_never_refused_cb_t) (void);
extern void shmem_set_never_refused_cb (shmem_never_refused_cb_t cb);
extern void shmem_set_dba_reserve_bytes (size_t dba_reserve_bytes);
extern size_t shmem_get_dba_reserve_bytes (void);
extern void shmem_set_rv_reserve_bytes (size_t rv_reserve_bytes);
extern size_t shmem_get_rv_reserve_bytes (void);
extern void shmem_trim_all_free (void);
extern void shmem_trim_tier1 (void);
extern void shmem_set_limit_error (const char *file, int line, size_t bytes);
/* For the caller of a shared allocation that has just returned NULL. shmem_was_refused (): shared_memory_limit refused it,
 * and the error that names the limit is set. shmem_set_alloc_error (): sets ER_OUT_OF_VIRTUAL_MEMORY unless it was. */
extern bool shmem_was_refused (void);
extern void shmem_set_alloc_error (const char *file, int line, size_t bytes);
extern void shmem_heap_get_stats (shmem_stat_t * out_stats, size_t count);
extern bool memseg_is_request_thread (void);
#if defined (SERVER_MODE)
extern void memseg_rv_critical_enter (void);
extern void memseg_rv_critical_leave (void);
extern bool memseg_in_rv_critical_path (void);
extern void memseg_rv_optional_enter (void);
extern void memseg_rv_optional_leave (void);
extern void memseg_rv_reserve_enter (void);
extern void memseg_rv_reserve_leave (void);
#else
static inline void
memseg_rv_critical_enter (void)
{
}

static inline void
memseg_rv_critical_leave (void)
{
}

static inline bool
memseg_in_rv_critical_path (void)
{
  return false;
}

static inline void
memseg_rv_optional_enter (void)
{
}

static inline void
memseg_rv_optional_leave (void)
{
}

static inline void
memseg_rv_reserve_enter (void)
{
}

static inline void
memseg_rv_reserve_leave (void)
{
}
#endif
#if !defined (NDEBUG)
extern void *memseg_debug_alloc_uncounted (size_t size);
extern void memseg_debug_free_uncounted (void *ptr, size_t size);
extern size_t memseg_get_debug_uncounted_bytes (void);
#if defined (SERVER_MODE)
extern void memseg_debug_rv_guard_suspend (void);
extern void memseg_debug_rv_guard_resume (void);
#endif
#endif
#endif /* !CS_MODE */

static inline bool
shmem_is_arena_heap_id (UINTPTR heap_id)
{
  return (heap_id & MEMSEG_ARENA_TAG_BITS) == MEMSEG_ARENA_TAG_BITS;
}

static inline UINTPTR
shmem_arena_to_heap_id (shmem_arena_t * arena)
{
  return ((UINTPTR) arena) | MEMSEG_ARENA_TAG_BITS;
}

static inline shmem_arena_t *
shmem_heap_id_to_arena (UINTPTR heap_id)
{
  return shmem_is_arena_heap_id (heap_id) ? (shmem_arena_t *) (heap_id & ~MEMSEG_ARENA_TAG_BITS) : NULL;
}

#if !defined (CS_MODE)
/* Global configuration & hard-limit pressure control (configured by work_memory) */
extern void workmem_set_limit_bytes (size_t limit_bytes, workmem_pressure_cb_t on_pressure_cb);
extern size_t workmem_get_limit_bytes (void);
extern void workmem_set_untunable_cb (workmem_untunable_cb_t on_untunable_cb);
extern void workmem_set_session_callbacks (workmem_tran_eligible_cb_t eligible_cb, bool enable_session_kill);
extern size_t workmem_drain_pending_kills (workmem_pending_kill_t * out_items, size_t max_items);
extern bool workmem_is_limit_enabled (void);
extern void workmem_set_pressure_mode (bool under_pressure);
extern bool workmem_is_under_pressure (void);
extern void workmem_check_pressure_hook (void);
extern void workmem_check_growth (workmem_query_account_t * caller_acc, size_t grown_bytes, size_t new_bytes);
extern bool workmem_is_growth_slowed (void);
extern bool workmem_must_refuse (workmem_query_account_t * acc);
extern void workmem_set_limit_error (const char *file, int line, size_t bytes);
extern void workmem_periodic_check (void);

/* Bytes the allocator holds by use (memory monitor) */
typedef struct memseg_held_bytes MEMSEG_HELD_BYTES;
struct memseg_held_bytes
{
  uint64_t thread_heap;		/* extents of the thread heaps */
  uint64_t query_context;	/* extents of the query contexts */
  uint64_t session_heap;	/* live bytes of session heaps */
  uint64_t work_buffer;		/* sort, hash and other work buffers */
  uint64_t kept_free;		/* empty extents kept for the next request */
  uint64_t plan_cache;		/* units of the plan pool in use */
  uint64_t plan_cache_free;	/* its free units */
  uint64_t fpcache_pool;	/* units of the filter predicate cache pool in use */
  uint64_t fpcache_pool_free;	/* its free units */
};
extern void memseg_get_held_bytes (MEMSEG_HELD_BYTES * held);

typedef struct workmem_account_snap
{
  int32_t tran_index;
  uint32_t session_id;
  uint64_t untunable_bytes;
  uint64_t tunable_bytes;
  uint8_t is_session;
} workmem_account_snap_t;
extern size_t workmem_snapshot_accounts (workmem_account_snap_t * out, size_t max_out, size_t * total_active_out,
					 uint64_t * overflow_bytes_out, uint64_t * max_stripe_ns_out);
extern void workmem_heap_get_stats (UINTPTR heap_id, uint64_t * untunable_out, uint64_t * freeable_out);

/* Global accounting queries and updates (used by work_memory and session states) */
extern int64_t workmem_get_untunable_bytes (void);
extern int64_t workmem_get_tunable_bytes (void);
extern void workmem_account_tunable_delta (int64_t delta_bytes);
/* Counts memory that no work heap has, or, below 0, takes bytes of a heap out of what work_memory_limit counts: the first
 * buffers of a vacuum worker. The caller adds them again before it frees them. */
extern void workmem_account_add_external_untunable (workmem_query_account_t * acc, int64_t delta_bytes);

/* Query and session account lifecycle (owned here to keep dependency work_memory -> memory_segment one-way) */
extern workmem_query_account_t *workmem_session_account_create (int tran_index, uint32_t session_id);
extern void workmem_session_account_set_tran (workmem_query_account_t * acc, int tran_index);
extern uint32_t workmem_session_account_get_tran_tag (const workmem_query_account_t * acc);
extern void workmem_session_account_clear_tran_if (workmem_query_account_t * acc, uint32_t expected_tag);
extern void workmem_session_account_cancel_kill (workmem_query_account_t * acc);
extern bool workmem_session_account_is_chosen (workmem_query_account_t * acc, int64_t growth_bytes);
extern void workmem_session_account_destroy (workmem_query_account_t * acc);
extern size_t workmem_account_get_used_bytes (const workmem_query_account_t * acc);
extern void workmem_account_ref (workmem_query_account_t * acc);
extern void workmem_account_unref (workmem_query_account_t * acc);
extern void workmem_account_add_tunable (workmem_query_account_t * acc, int64_t delta_bytes);
extern bool workmem_account_is_aborted (const workmem_query_account_t * acc);
extern bool workmem_account_ends_statement (const workmem_query_account_t * acc);
extern bool workmem_account_must_fail (const workmem_query_account_t * acc);
extern bool workmem_heap_must_fail (UINTPTR heap_id);
extern void workmem_heap_set_no_abort (UINTPTR heap_id);
extern void workmem_set_no_memory (UINTPTR heap_id);
extern size_t workmem_account_get_abort_bytes (const workmem_query_account_t * acc);
/* Exact count of registered accounts with abort_req != 0; 0 avoids out-of-line checks on every interrupt poll. */
extern uint64_t g_workmem_pending_aborts;
extern bool workmem_heap_is_aborted_slow (UINTPTR heap_id, bool is_told);

/* is_told: the caller ends the statement for a true answer, it does not only look */
static inline bool
workmem_heap_is_aborted_fast (UINTPTR heap_id, bool is_told)
{
#if defined (__GNUC__) || defined (__clang__)
  if (__builtin_expect (__atomic_load_n (&g_workmem_pending_aborts, __ATOMIC_RELAXED) == 0, 1))
    {
      return false;
    }
#endif
  return workmem_heap_is_aborted_slow (heap_id, is_told);
}

/* Tunable buffer allocation backed by the caller thread's runtime segment pool (not counted as untunable). */
/* gap_from .. gap_to: the part of the buffer that its owner does not write yet, whole granules, not counted. It only shrinks. */
extern void *workmem_workbuf_alloc (size_t size, size_t gap_from, size_t gap_to);
extern void workmem_workbuf_shrink_gap (void *ptr, size_t gap_from, size_t gap_to, size_t taken_bytes);
extern void workmem_workbuf_free (void *ptr, size_t size, size_t gap_bytes);

extern void workmem_heap_bind_account (UINTPTR heap_id, workmem_query_account_t * account);
extern workmem_query_account_t *workmem_heap_get_account (UINTPTR heap_id);
#endif /* !CS_MODE */

/* Thread-local runtime heap API: one thread uses a heap */
extern UINTPTR workmem_heap_create (void);
#if defined (SERVER_MODE)
extern uint64_t workmem_self_tid (void);
#endif
#if !defined (SERVER_MODE)
extern UINTPTR workmem_heap_create_long_lived (void);
extern void workmem_heap_trim_long_lived (UINTPTR heap_id);
#endif
extern void workmem_heap_clear (UINTPTR heap_id);
#if !defined (NDEBUG)
extern void workmem_heap_debug_claim (UINTPTR heap_id);
#endif
extern void workmem_heap_trim_idle (UINTPTR heap_id);
extern void workmem_heap_release_all (UINTPTR heap_id);
extern void workmem_heap_take_over (UINTPTR heap_id);
extern void workmem_heap_give_back_free (UINTPTR heap_id);
extern void workmem_heap_destroy (UINTPTR heap_id);

/* Core allocation / reallocation / free entry points (work for all tagged heap IDs) */
extern void *memseg_alloc (UINTPTR heap_id, size_t size);
extern void *memseg_alloc_aligned (UINTPTR heap_id, size_t alignment, size_t size);
extern void *memseg_alloc_throwing (UINTPTR heap_id, size_t size);
extern void *memseg_alloc_aligned_throwing (UINTPTR heap_id, size_t alignment, size_t size);
extern void *memseg_realloc (UINTPTR heap_id, void *ptr, size_t new_size);
/* Returns true if ptr was freed from a thread-local heap (for optdebug rc_track), false otherwise. */
extern bool memseg_free (UINTPTR heap_id, void *ptr);

#if !defined (CS_MODE)
#if !defined (NDEBUG)
extern bool workmem_ptr_is_thread_local (UINTPTR heap_id, const void *ptr);
extern bool workmem_thread_heap_owned_by_self (UINTPTR heap_id);
#endif

/* Query-lifetime context (query_ctx) API: per-thread shards, O(1) shard adopt, MPSC remote_free */
extern workmem_query_ctx_t *workmem_qctx_create_with_account (int tran_index);
extern workmem_query_ctx_t *workmem_qctx_create_with_session_account (int tran_index, uint32_t session_id);
extern workmem_query_account_t *workmem_qctx_get_account (workmem_query_ctx_t * qctx);
extern void workmem_qctx_attach (workmem_query_ctx_t * qctx);
extern void workmem_qctx_detach (workmem_query_ctx_t * qctx);
extern void workmem_qctx_adopt_detached_shards (workmem_query_ctx_t * qctx);
extern void workmem_qctx_mark_abnormal (workmem_query_ctx_t * qctx);
extern void workmem_qctx_destroy (workmem_query_ctx_t * qctx, bool abnormal);
extern void *workmem_qctx_alloc (workmem_query_ctx_t * qctx, size_t size);

/* The debug build tracks what a query context gives, by where it was taken and what for (resource_tracker.hpp). */
#if defined (SERVER_MODE) && !defined (NDEBUG)
#define memseg_alloc(heap_id, size) (RESTRACK_HERE (#size), memseg_alloc (heap_id, size))
#define memseg_alloc_for(heap_id, size, purpose) (RESTRACK_HERE (purpose), (memseg_alloc) (heap_id, size))
#define memseg_realloc(heap_id, ptr, new_size) (RESTRACK_HERE (#new_size), memseg_realloc (heap_id, ptr, new_size))
#define workmem_qctx_alloc_for(qctx, size, purpose) (RESTRACK_HERE (purpose), workmem_qctx_alloc (qctx, size))
#else /* SERVER_MODE && !NDEBUG */
#define memseg_alloc_for(heap_id, size, purpose) memseg_alloc (heap_id, size)
#define workmem_qctx_alloc_for(qctx, size, purpose) workmem_qctx_alloc (qctx, size)
#endif /* !SERVER_MODE || NDEBUG */

#if defined (__cplusplus)
/* RAII guard binding a worker thread's runtime heap to a parent/query account and optional query_ctx. */
class workmem_worker_guard
{
public:
workmem_worker_guard (UINTPTR worker_heap_id, workmem_query_account_t * parent_account, workmem_query_ctx_t * qctx = nullptr, bool clear_on_exit = false):m_heap_id (worker_heap_id), m_prev_account (nullptr), m_qctx (qctx), m_bound (false),
    m_clear_on_exit
    (clear_on_exit)
  {
    if (m_heap_id != 0 && parent_account != nullptr)
      {
	m_prev_account = workmem_heap_get_account (m_heap_id);
	workmem_heap_bind_account (m_heap_id, parent_account);
	m_bound = true;
      }
    if (m_qctx != nullptr)
      {
	workmem_qctx_attach (m_qctx);
      }
  }

  ~workmem_worker_guard ()
  {
    release ();
  }

  void release ()
  {
    if (m_qctx != nullptr)
      {
	workmem_qctx_detach (m_qctx);
	m_qctx = nullptr;
      }
    if (m_heap_id != 0 && m_clear_on_exit)
      {
	workmem_heap_clear (m_heap_id);
	m_clear_on_exit = false;
      }
    if (m_bound)
      {
	workmem_heap_bind_account (m_heap_id, m_prev_account);
	m_bound = false;
      }
  }

  workmem_worker_guard (const workmem_worker_guard &) = delete;
  workmem_worker_guard & operator= (const workmem_worker_guard &) = delete;

private:
  UINTPTR m_heap_id;
  workmem_query_account_t *m_prev_account;
  workmem_query_ctx_t *m_qctx;
  bool m_bound;
  bool m_clear_on_exit;
};
#endif /* __cplusplus */
#endif /* !CS_MODE */

/* Build-mode dispatch for owner-named shared heap allocations (Owner 5).
 * SERVER_MODE uses the named shared heap; SA_MODE and CS_MODE keep libc malloc/free. */
#if defined (__cplusplus)
/* *INDENT-OFF* */
namespace cubmem
{
  /* Strong wrapper around HL_HEAPID (UINTPTR) so size_t/int counts never match container heap_id constructors. */
  struct heap_id
  {
    UINTPTR value;
    explicit constexpr heap_id (UINTPTR v) noexcept : value (v)
    {
    }
    constexpr operator UINTPTR () const noexcept
    {
      return value;
    }
  };
}
/* *INDENT-ON* */
#endif /* __cplusplus */

#if defined (SERVER_MODE)
#if defined (__cplusplus)
#define shmem_heap_id_unlimited(id)        cubmem::heap_id (shmem_get_heap_id_inline_unlimited (id))
#else
#define shmem_heap_id_unlimited(id)        shmem_get_heap_id_inline_unlimited (id)
#endif
#if !defined (WINDOWS)
extern bool mmon_disabled;
#if defined (__cplusplus)
extern "C"
{
#endif
  extern void mmon_memseg_add_stat (char *ptr, size_t usable_size, const char *file, int line);
  extern void mmon_memseg_sub_stat (char *ptr, size_t usable_size);
  extern size_t mmon_memseg_get_user_size (char *ptr, size_t usable_size);
#if defined (__cplusplus)
}
#endif
extern void *shmem_heap_alloc_unlimited_mmon (shmem_id_t id, size_t size, const char *file, int line);
extern void *shmem_heap_calloc_unlimited_mmon (shmem_id_t id, size_t num, size_t size, const char *file, int line);
extern void *shmem_heap_realloc_unlimited_mmon (shmem_id_t id, void *ptr, size_t new_size, const char *file, int line);
extern char *shmem_heap_strdup_unlimited_mmon (shmem_id_t id, const char *str, const char *file, int line);
extern void *memseg_alloc_mmon (UINTPTR heap_id, size_t size, const char *file, int line);

#define shmem_alloc_unlimited(id, size) \
  (__builtin_expect (mmon_disabled, 1) ? shmem_heap_alloc_unlimited ((id), (size)) \
   : shmem_heap_alloc_unlimited_mmon ((id), (size), __FILE__, __LINE__))
#define shmem_calloc_unlimited(id, n, sz) \
  (__builtin_expect (mmon_disabled, 1) ? shmem_heap_calloc_unlimited ((id), (n), (sz)) \
   : shmem_heap_calloc_unlimited_mmon ((id), (n), (sz), __FILE__, __LINE__))
#define shmem_realloc_unlimited(id, p, sz) \
  (__builtin_expect (mmon_disabled, 1) ? shmem_heap_realloc_unlimited ((id), (p), (sz)) \
   : shmem_heap_realloc_unlimited_mmon ((id), (p), (sz), __FILE__, __LINE__))
#define shmem_strdup_unlimited(id, s) \
  (__builtin_expect (mmon_disabled, 1) ? shmem_heap_strdup_unlimited ((id), (s)) \
   : shmem_heap_strdup_unlimited_mmon ((id), (s), __FILE__, __LINE__))
#else /* WINDOWS */
#define shmem_alloc_unlimited(id, size)    shmem_heap_alloc_unlimited ((id), (size))
#define shmem_calloc_unlimited(id, n, sz)  shmem_heap_calloc_unlimited ((id), (n), (sz))
#define shmem_realloc_unlimited(id, p, sz) shmem_heap_realloc_unlimited ((id), (p), (sz))
#define shmem_strdup_unlimited(id, s)      shmem_heap_strdup_unlimited ((id), (s))
#endif /* WINDOWS */
#define shmem_alloc_never_refused(id, size) shmem_heap_alloc_never_refused ((id), (size))
#define shmem_alloc_limited(id, size)   shmem_heap_alloc_limited ((id), (size))
#define shmem_calloc_limited(id, n, sz) shmem_heap_calloc_limited ((id), (n), (sz))
#define shmem_realloc_limited(id, p, sz) shmem_heap_realloc_limited ((id), (p), (sz))
#define shmem_strdup_limited(id, s)     shmem_heap_strdup_limited ((id), (s))
#define shmem_free(p)            shmem_heap_free ((void *) (p))
#define shmem_free_and_init(p) \
  do { \
    shmem_heap_free ((void *) (p)); \
    (p) = NULL; \
  } while (0)
#else /* !SERVER_MODE */
#if defined (__cplusplus)
#define shmem_heap_id_unlimited(id)        cubmem::heap_id ((UINTPTR) 0)
#else
#define shmem_heap_id_unlimited(id)        ((UINTPTR) 0)
#endif
#define shmem_alloc_unlimited(id, size)    malloc (size)
#define shmem_calloc_unlimited(id, n, sz)  calloc ((n), (sz))
#define shmem_realloc_unlimited(id, p, sz) realloc ((p), (sz))
#define shmem_alloc_never_refused(id, size) malloc (size)
#define shmem_alloc_limited(id, size)   malloc (size)
#define shmem_calloc_limited(id, n, sz) calloc ((n), (sz))
#define shmem_realloc_limited(id, p, sz) realloc ((p), (sz))
#define shmem_strdup_limited(id, s)     strdup (s)
#define shmem_strdup_unlimited(id, s)      strdup (s)
#define shmem_free(p)            free ((void *) (p))
#define shmem_free_and_init(p)   free_and_init (p)
#endif /* !SERVER_MODE */

#endif /* _MEMORY_SEGMENT_H_ */
