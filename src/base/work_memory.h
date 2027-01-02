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
 * work_memory.h - Decoupled global work memory manager (AUTO/MANUAL policy,
 *                 lock-free pre-reservation, pull-based global_bound shrink)
 */

#ifndef _WORK_MEMORY_H_
#define _WORK_MEMORY_H_

#include "config.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "memory_segment.h"
#if defined (SERVER_MODE)
#include "thread_entry.hpp"
#endif

typedef enum workmem_policy
{
  WORKMEM_POLICY_AUTO = 0,
  WORKMEM_POLICY_MANUAL = 1
} workmem_policy_t;

typedef struct workmem_area
{
  bool registered;
  bool counted;			/* true if acquire incremented active_workareas / granted_bytes */
  bool backed_by_heap;		/* true if operator allocates from db_private_alloc / query_ctx (already in untunable) */
  bool fixed_grant;		/* true if grant backs a non-shrinkable buffer (e.g. sort internal_memory) */
  bool growing;			/* false after workmem_area_finish_growth () */
  size_t floor_bytes;
  size_t op_max_bytes;
  size_t grant_bytes;		/* atomic: the most the operator may hold; updated via CAS so shared workareas can check
				 * concurrently */
  size_t reserved_bytes;	/* atomic: its part of granted_bytes, at most grant_bytes */
  size_t used_bytes;		/* exact operator-reported used bytes */
  size_t reported_used_bytes;	/* atomic: last byte count flushed to global/account atomics */
  size_t gap_from;		/* the part of its buffer nobody has written yet, which is not in used_bytes: */
  size_t gap_to;		/* offsets, both 0 when all of the buffer is counted */
  workmem_query_account_t *account;
} workmem_area_t;

/* Global lifecycle & parameter refresh */
extern void workmem_note_crash_recovery (void);
extern bool workmem_has_shared_limit (void);
extern int shmem_initialize (void);
extern void workmem_initialize (void);
extern void workmem_finalize (void);
#if defined (SERVER_MODE)
extern void shmem_evict_start (void);
extern void shmem_evict_stop (void);
#endif
extern void workmem_refresh_config (void);
extern void workmem_check_bestspaces (void);
extern workmem_policy_t workmem_get_policy (void);
extern size_t workmem_get_target_bytes (void);

/* Workarea budget API for tunable operators.
 * Set backed_by_heap=true for operators allocating through db_private_alloc/query_ctx so
 * their bytes are not double-counted into both untunable and tunable global totals.
 * Set reserve_all=true for an operator that takes all it is granted at once; the others reserve as they grow. */
extern size_t workmem_area_acquire (workmem_area_t * area, bool backed_by_heap, bool reserve_all,
				    size_t floor_bytes, size_t op_max_bytes, workmem_query_account_t * account);
/* What the operator may hold now, asked before it holds want_bytes in all: less than before when global_bound dropped or
 * when no more can be reserved. */
extern size_t workmem_area_check_grant (workmem_area_t * area, size_t want_bytes);
/* The operator will not grow again (a hash table that is built): it keeps what it holds and gives back the rest. */
extern void workmem_area_finish_growth (workmem_area_t * area);
/* Report actual tunable usage change (batched at 4 KiB to global/account atomics); returns true if within grant. */
extern bool workmem_area_set_used (workmem_area_t * area, size_t new_used_bytes);
extern bool workmem_area_add_used (workmem_area_t * area, int64_t delta_bytes);
/* Atomically apply a signed usage delta for a shared workarea updated concurrently by multiple lanes. */
extern void workmem_area_add_used_concurrent (workmem_area_t * area, int64_t delta_bytes);
extern void workmem_area_release (workmem_area_t * area);

/* Tunable buffer alloc/free backed by thread runtime segment pool (no double-count into untunable). */
extern void *workmem_buf_alloc (workmem_area_t * area, size_t size);
#if defined (SERVER_MODE) && !defined (NDEBUG)
/* purpose: a string literal, what a leak of the buffer is written to the error log with */
#define workmem_buf_alloc_for(area, size, purpose) (RESTRACK_HERE (purpose), workmem_buf_alloc (area, size))
#define workmem_buf_alloc_ends_for(area, size, purpose) (RESTRACK_HERE (purpose), workmem_buf_alloc_ends (area, size))
#else
#define workmem_buf_alloc_for(area, size, purpose) workmem_buf_alloc (area, size)
#define workmem_buf_alloc_ends_for(area, size, purpose) workmem_buf_alloc_ends (area, size)
#endif
extern void workmem_buf_free (workmem_area_t * area, void *ptr, size_t size);

/* A buffer that is filled from its two ends. Its middle is counted step by step, before it is written: the owner calls
 * workmem_buf_extend () with the end of what it writes at the low side and the start of what it writes at the high side.
 * After an error the statement has to end; what was counted goes back with the buffer. */
extern void *workmem_buf_alloc_ends (workmem_area_t * area, size_t size);
extern int workmem_buf_extend (workmem_area_t * area, void *ptr, size_t low_end, size_t high_start);

#if defined (SERVER_MODE)
extern void workmem_pay_growth_debt (THREAD_ENTRY * thread_p);
/* For the places where a query has let its page go: the next page of a scan, a run or a partition written. */
#define WORKMEM_HAS_GROWTH_DEBT(thread_p) ((thread_p) != NULL && ((thread_p)->growth_debt_usecs > 0 || (thread_p)->growth_waits_scan))
#define WORKMEM_PAY_GROWTH_DEBT(thread_p) \
  do { if (WORKMEM_HAS_GROWTH_DEBT (thread_p)) workmem_pay_growth_debt (thread_p); } while (0)
#else
#define WORKMEM_HAS_GROWTH_DEBT(thread_p) false
#define WORKMEM_PAY_GROWTH_DEBT(thread_p)
#endif

#endif /* _WORK_MEMORY_H_ */
