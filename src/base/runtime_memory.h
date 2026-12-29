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
 * runtime_memory.h - Runtime memory allocator (thread-local heaps,
 *                    query-lifetime contexts, query accounts,
 *                    and two-stage hard-limit enforcement).
 *                    The client library has the heaps only.
 */

#ifndef _RUNTIME_MEMORY_H_
#define _RUNTIME_MEMORY_H_

#include "config.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "porting.h"
#if defined (SERVER_MODE) && !defined (NDEBUG)
#include "resource_origin.hpp"
#endif

/*
 * Heap ID tagging convention (stored in THREAD_ENTRY::private_heap_id / HL_HEAPID):
 *   0                       -> global system malloc/free (shared caches, long-lived state)
 *   1 (RTMEM_SYS_MALLOC_ID) -> optdebug use_system_malloc=yes pass-through
 *   low bits 00, not 0      -> rtmem_heap_t * (thread-local request-lifetime runtime heap)
 *   low bits 01, over 1     -> (rtmem_query_ctx_t *)(heap_id & ~1) (query-lifetime context)
 *   low bits 11             -> (rtmem_arena_t *)(heap_id & ~3) (a cached object that is built once)
 * rtmem_is_qctx_heap_id () and rtmem_is_arena_heap_id () tell the last two apart; a set RTMEM_QCTX_TAG_BIT alone means either.
 */
#define RTMEM_SYS_MALLOC_ID   ((UINTPTR) 1)
#define RTMEM_QCTX_TAG_BIT    ((UINTPTR) 1)
#define RTMEM_ARENA_TAG_BITS  ((UINTPTR) 3)	/* the tag bit too, so the fast paths leave it to the slow ones */

/* Forward declarations */
typedef struct rtmem_heap rtmem_heap_t;
typedef struct rtmem_query_ctx rtmem_query_ctx_t;
typedef struct rtmem_qctx_shard rtmem_qctx_shard_t;

#define RTMEM_ACC_FLAG_SESSION       0x1U
#define RTMEM_ACC_FLAG_KILLED        0x2U
#define RTMEM_ACC_FLAG_ABORTED_SEEN  0x4U
#define RTMEM_ACC_FLAG_MUST_FAIL     0x8U	/* never cleared before the account ends */
#define RTMEM_ACC_FLAG_NO_ABORT      0x10U	/* the same: the statement has committed work of its own */
#define RTMEM_ACC_FLAG_MASK          0x1FU
#define RTMEM_ACC_ABORT_KIB_SHIFT    5U
#define RTMEM_ACC_ABORT_KIB_MAX      0x07FFFFFFU

#define RTMEM_ABORT_NONE             0U
#define RTMEM_ABORT_MARKED           1U
#define RTMEM_ABORT_INTERRUPT        2U

/* Combined per-query memory account (coordinator + parallel workers + query_ctx),
 * or persistent per-session account (RTMEM_ACC_FLAG_SESSION) for session variables
 * and holdable temp files. Fits within a single 64B cache line. */
typedef struct rtmem_query_account
{
  int64_t untunable_bytes;	/* atomic */
  int64_t tunable_bytes;	/* atomic: used bytes of the workareas whose memory is not in untunable_bytes */
  uint64_t ref_and_bound;	/* atomic: low 32b = refcount, high 32b = bound_threads */
  uint32_t abort_req;		/* atomic: set by Stage 2 hard-limit enforcement */
  uint16_t active;		/* atomic: (stripe + 1) while registered */
  uint16_t no_memory;		/* atomic: the system had no memory for a value (rtmem_set_no_memory ()); nothing to do with the
				 * limit. Set for the rest of the statement */
  struct rtmem_query_account *prev;
  struct rtmem_query_account *next;
  uint32_t tran_tag;		/* atomic: high 12b gen, low 20b (tran_index + 1, 0 = detached) */
  uint32_t session_id;		/* owning SESSION_ID, or 0 if none/SA */
  uint32_t abort_since_sec;	/* atomic: monotonic sec when it was first marked; written under its bucket lock */
  uint32_t flags;		/* atomic: low 5b RTMEM_ACC_FLAG_*, high 27b KiB: what its session held when it was
				 * chosen; while abort_since_sec is 0, what it held itself when the scan began to watch
				 * its growth (0: not watched) */
} rtmem_query_account_t;

/* Compatibility alias so operator headers need not rename the account pointer type. */
typedef rtmem_query_account_t workmem_query_account_t;

#define RTMEM_KILL_QUEUE_CAP         64U

typedef struct rtmem_pending_kill
{
  int tran_index;		/* < 0: no connection held the session when it was chosen */
  uint32_t session_id;
} rtmem_pending_kill_t;

typedef void (*rtmem_pressure_cb_t) (void);
typedef void (*rtmem_untunable_cb_t) (void);
typedef bool (*rtmem_tran_eligible_cb_t) (int tran_index, uint32_t session_id);

/* Inline helpers for heap ID classification */
static inline bool
rtmem_is_qctx_heap_id (UINTPTR heap_id)
{
  return (heap_id > RTMEM_SYS_MALLOC_ID) && ((heap_id & RTMEM_ARENA_TAG_BITS) == RTMEM_QCTX_TAG_BIT);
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

/*
 * Arena: the memory of a cached object that is built once, only read afterwards and dropped whole, by any thread. It
 * takes small extents from a pool that all arenas share. A free of its memory does nothing.
 */
typedef struct rtmem_arena rtmem_arena_t;
#define RTMEM_ARENA_MAX_POOL_BLOCK ((size_t) 500U * 1024U)	/* a larger one gets a mapping of its own */
#define RTMEM_ARENA_HEAD_BYTES 192	/* at most, of its first extent */
#if !defined (CS_MODE)
extern void rtmem_set_pool_limit (size_t limit_bytes);
extern size_t rtmem_get_pool_bytes (size_t * free_bytes);
extern rtmem_arena_t *rtmem_arena_create (size_t expected_bytes);
extern void *rtmem_arena_alloc (rtmem_arena_t * arena, size_t size, size_t align);
extern void rtmem_arena_close (rtmem_arena_t * arena);
extern void rtmem_arena_destroy (rtmem_arena_t * arena);
extern size_t rtmem_arena_get_held_bytes (const rtmem_arena_t * arena);
extern void *rtmem_arena_extend (rtmem_arena_t * arena, size_t size);
#endif /* !CS_MODE */

static inline bool
rtmem_is_arena_heap_id (UINTPTR heap_id)
{
  return (heap_id & RTMEM_ARENA_TAG_BITS) == RTMEM_ARENA_TAG_BITS;
}

static inline UINTPTR
rtmem_arena_to_heap_id (rtmem_arena_t * arena)
{
  return ((UINTPTR) arena) | RTMEM_ARENA_TAG_BITS;
}

static inline rtmem_arena_t *
rtmem_heap_id_to_arena (UINTPTR heap_id)
{
  return rtmem_is_arena_heap_id (heap_id) ? (rtmem_arena_t *) (heap_id & ~RTMEM_ARENA_TAG_BITS) : NULL;
}

#if !defined (CS_MODE)
/* Global configuration & hard-limit pressure control (configured by work_memory) */
extern void rtmem_set_limit_bytes (size_t limit_bytes, rtmem_pressure_cb_t on_pressure_cb);
extern size_t rtmem_get_limit_bytes (void);
extern void rtmem_set_untunable_cb (rtmem_untunable_cb_t on_untunable_cb);
extern void rtmem_set_session_callbacks (rtmem_tran_eligible_cb_t eligible_cb, bool enable_session_kill);
extern size_t rtmem_drain_pending_kills (rtmem_pending_kill_t * out_items, size_t max_items);
extern bool rtmem_is_limit_enabled (void);
extern void rtmem_set_pressure_mode (bool under_pressure);
extern bool rtmem_is_under_pressure (void);
extern void rtmem_check_pressure_hook (void);
extern void rtmem_check_growth (rtmem_query_account_t * caller_acc, size_t grown_bytes, size_t new_bytes);
extern bool rtmem_is_growth_slowed (void);
extern bool rtmem_must_refuse (rtmem_query_account_t * acc);
extern void rtmem_set_limit_error (const char *file, int line, size_t bytes);
extern void rtmem_periodic_check (void);

/* Bytes the allocator holds by use (memory monitor) */
typedef struct rtmem_held_bytes RTMEM_HELD_BYTES;
struct rtmem_held_bytes
{
  uint64_t thread_heap;		/* extents of the thread heaps */
  uint64_t query_context;	/* extents of the query contexts */
  uint64_t work_buffer;		/* sort, hash and other work buffers */
  uint64_t kept_free;		/* empty extents kept for the next request */
  uint64_t plan_cache;		/* units of the plan pool in use */
  uint64_t plan_cache_free;	/* its free units */
};
extern void rtmem_get_held_bytes (RTMEM_HELD_BYTES * held);

/* Global accounting queries and updates (used by work_memory and session states) */
extern int64_t rtmem_get_untunable_bytes (void);
extern void rtmem_account_tunable_delta (int64_t delta_bytes);
extern void rtmem_account_add_external_untunable (rtmem_query_account_t * acc, int64_t delta_bytes);

/* Query and session account lifecycle (owned here to keep dependency work_memory -> runtime_memory one-way) */
extern rtmem_query_account_t *rtmem_session_account_create (int tran_index, uint32_t session_id);
extern void rtmem_session_account_set_tran (rtmem_query_account_t * acc, int tran_index);
extern uint32_t rtmem_session_account_get_tran_tag (const rtmem_query_account_t * acc);
extern void rtmem_session_account_clear_tran_if (rtmem_query_account_t * acc, uint32_t expected_tag);
extern void rtmem_session_account_cancel_kill (rtmem_query_account_t * acc);
extern bool rtmem_session_account_is_chosen (rtmem_query_account_t * acc, int64_t growth_bytes);
extern void rtmem_session_account_destroy (rtmem_query_account_t * acc);
extern size_t rtmem_account_get_used_bytes (const rtmem_query_account_t * acc);
extern void rtmem_account_ref (rtmem_query_account_t * acc);
extern void rtmem_account_unref (rtmem_query_account_t * acc);
extern void rtmem_account_add_tunable (rtmem_query_account_t * acc, int64_t delta_bytes);
extern bool rtmem_account_is_aborted (const rtmem_query_account_t * acc);
extern bool rtmem_account_ends_statement (const rtmem_query_account_t * acc);
extern bool rtmem_account_must_fail (const rtmem_query_account_t * acc);
extern bool rtmem_heap_must_fail (UINTPTR heap_id);
extern void rtmem_heap_set_no_abort (UINTPTR heap_id);
extern void rtmem_set_no_memory (UINTPTR heap_id);
extern size_t rtmem_account_get_abort_bytes (const rtmem_query_account_t * acc);
/* Exact count of registered accounts with abort_req != 0; 0 avoids out-of-line checks on every interrupt poll. */
extern uint64_t g_rtmem_pending_aborts;
extern bool rtmem_heap_is_aborted_slow (UINTPTR heap_id, bool is_told);

/* is_told: the caller ends the statement for a true answer, it does not only look */
static inline bool
rtmem_heap_is_aborted_fast (UINTPTR heap_id, bool is_told)
{
#if defined (__GNUC__) || defined (__clang__)
  if (__builtin_expect (__atomic_load_n (&g_rtmem_pending_aborts, __ATOMIC_RELAXED) == 0, 1))
    {
      return false;
    }
#endif
  return rtmem_heap_is_aborted_slow (heap_id, is_told);
}

/* Tunable buffer allocation backed by the caller thread's runtime segment pool (not counted as untunable). */
/* gap_from .. gap_to: the part of the buffer that its owner does not write yet, whole granules, not counted. It only shrinks. */
extern void *rtmem_workbuf_alloc (size_t size, size_t gap_from, size_t gap_to);
extern void rtmem_workbuf_shrink_gap (void *ptr, size_t gap_from, size_t gap_to, size_t taken_bytes);
extern void rtmem_workbuf_free (void *ptr, size_t size, size_t gap_bytes);

extern void rtmem_heap_bind_account (UINTPTR heap_id, rtmem_query_account_t * account);
extern rtmem_query_account_t *rtmem_heap_get_account (UINTPTR heap_id);
#endif /* !CS_MODE */

/* Thread-local runtime heap API: one thread uses a heap */
extern UINTPTR rtmem_heap_create (void);
extern UINTPTR rtmem_heap_create_long_lived (void);
extern void rtmem_heap_trim_long_lived (UINTPTR heap_id);
extern void rtmem_heap_take_over (UINTPTR heap_id);
extern void rtmem_heap_let_go (UINTPTR heap_id);
extern size_t rtmem_heap_get_held_bytes (UINTPTR heap_id);
extern void rtmem_heap_clear (UINTPTR heap_id);
extern void rtmem_heap_trim_idle (UINTPTR heap_id);
extern void rtmem_heap_give_back_free (UINTPTR heap_id);
extern void rtmem_heap_destroy (UINTPTR heap_id);

/* Core allocation / reallocation / free entry points (work for both thread-local and query_ctx heap IDs) */
extern void *rtmem_alloc (UINTPTR heap_id, size_t size);
extern void *rtmem_realloc (UINTPTR heap_id, void *ptr, size_t new_size);
/* Returns true if ptr was freed from a thread-local heap (for optdebug rc_track), false otherwise. */
extern bool rtmem_free (UINTPTR heap_id, void *ptr);

#if !defined (CS_MODE)
#if !defined (NDEBUG)
extern bool rtmem_ptr_is_thread_local (UINTPTR heap_id, const void *ptr);
#endif

/* Query-lifetime context (query_ctx) API: per-thread shards, O(1) shard adopt, MPSC remote_free */
extern rtmem_query_ctx_t *rtmem_qctx_create_with_account (int tran_index);
extern rtmem_query_ctx_t *rtmem_qctx_create_with_session_account (int tran_index, uint32_t session_id);
extern rtmem_query_account_t *rtmem_qctx_get_account (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_attach (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_detach (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_adopt_detached_shards (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_mark_abnormal (rtmem_query_ctx_t * qctx);
extern void rtmem_qctx_destroy (rtmem_query_ctx_t * qctx, bool abnormal);
extern void *rtmem_qctx_alloc (rtmem_query_ctx_t * qctx, size_t size);

/* The debug build tracks what a query context gives, by where it was taken and what for (resource_tracker.hpp). */
#if defined (SERVER_MODE) && !defined (NDEBUG)
#define rtmem_alloc(heap_id, size) (RESTRACK_HERE (#size), rtmem_alloc (heap_id, size))
#define rtmem_alloc_for(heap_id, size, purpose) (RESTRACK_HERE (purpose), (rtmem_alloc) (heap_id, size))
#define rtmem_realloc(heap_id, ptr, new_size) (RESTRACK_HERE (#new_size), rtmem_realloc (heap_id, ptr, new_size))
#define rtmem_qctx_alloc_for(qctx, size, purpose) (RESTRACK_HERE (purpose), rtmem_qctx_alloc (qctx, size))
#else /* SERVER_MODE && !NDEBUG */
#define rtmem_alloc_for(heap_id, size, purpose) rtmem_alloc (heap_id, size)
#define rtmem_qctx_alloc_for(qctx, size, purpose) rtmem_qctx_alloc (qctx, size)
#endif /* !SERVER_MODE || NDEBUG */

#if defined (__cplusplus)
/* RAII guard binding a worker thread's runtime heap to a parent/query account and optional query_ctx. */
class rtmem_worker_guard
{
public:
rtmem_worker_guard (UINTPTR worker_heap_id, rtmem_query_account_t * parent_account, rtmem_query_ctx_t * qctx = nullptr, bool clear_on_exit = false):m_heap_id (worker_heap_id), m_prev_account (nullptr), m_qctx (qctx), m_bound (false),
    m_clear_on_exit
    (clear_on_exit)
  {
    if (m_heap_id != 0 && parent_account != nullptr)
      {
	m_prev_account = rtmem_heap_get_account (m_heap_id);
	rtmem_heap_bind_account (m_heap_id, parent_account);
	m_bound = true;
      }
    if (m_qctx != nullptr)
      {
	rtmem_qctx_attach (m_qctx);
      }
  }

  ~rtmem_worker_guard ()
  {
    release ();
  }

  void release ()
  {
    if (m_qctx != nullptr)
      {
	rtmem_qctx_detach (m_qctx);
	m_qctx = nullptr;
      }
    if (m_heap_id != 0 && m_clear_on_exit)
      {
	rtmem_heap_clear (m_heap_id);
	m_clear_on_exit = false;
      }
    if (m_bound)
      {
	rtmem_heap_bind_account (m_heap_id, m_prev_account);
	m_bound = false;
      }
  }

  rtmem_worker_guard (const rtmem_worker_guard &) = delete;
  rtmem_worker_guard & operator= (const rtmem_worker_guard &) = delete;

private:
  UINTPTR m_heap_id;
  rtmem_query_account_t *m_prev_account;
  rtmem_query_ctx_t *m_qctx;
  bool m_bound;
  bool m_clear_on_exit;
};
#endif /* __cplusplus */
#endif /* !CS_MODE */

#endif /* _RUNTIME_MEMORY_H_ */
