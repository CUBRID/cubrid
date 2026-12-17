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
 *                 pre-reservation, pull-based global_bound shrink, 2-stage
 *                 hard-limit enforcement, and combined parallel query accounts)
 */

#ifndef _WORK_MEMORY_H_
#define _WORK_MEMORY_H_

#include "config.h"

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "runtime_memory.h"

typedef enum workmem_policy
{
  WORKMEM_POLICY_AUTO = 0,
  WORKMEM_POLICY_MANUAL = 1
} workmem_policy_t;

typedef enum workmem_op_kind
{
  WORKMEM_OP_SORT = 0,
  WORKMEM_OP_HASH_JOIN,
  WORKMEM_OP_HASH_GBY,
  WORKMEM_OP_HASH_LIST_SCAN,
  WORKMEM_OP_MEMOIZE,
  WORKMEM_OP_SUBQUERY_CACHE,
  WORKMEM_OP_ANALYTIC_STREAM,
  WORKMEM_OP_COUNT
} workmem_op_kind_t;

struct workmem_query_account
{
  int64_t untunable_bytes;	/* atomic: coordinator + workers + query_ctx */
  int64_t tunable_bytes;	/* atomic: sum of active workareas in this query */
  uint32_t abort_req;		/* atomic: set by Stage 2 hard-limit enforcement */
  uint32_t active;		/* atomic: 1 while registered */
  int tran_index;
  uint32_t refcount;		/* atomic: 1 owner + bound heaps + active workareas */
  struct workmem_query_account *prev;
  struct workmem_query_account *next;
};

typedef struct workmem_area
{
  workmem_op_kind_t op_kind;
  bool registered;
  bool counted_in_auto;		/* true if acquire incremented g_wm_active_workareas / g_wm_granted_bytes */
  size_t floor_bytes;
  size_t op_max_bytes;
  size_t grant_bytes;
  size_t used_bytes;
  workmem_query_account_t *account;
} workmem_area_t;

typedef struct workmem_global_stats
{
  size_t available_ram_bytes;
  size_t target_bytes;
  size_t limit_bytes;
  workmem_policy_t policy;
  size_t global_bound_bytes;
  int64_t granted_bytes;
  int64_t active_workareas;
  uint64_t reclaim_triggers;
  uint64_t abort_triggers;
  uint64_t abort_cancellations;
} workmem_global_stats_t;

/* Global lifecycle & parameter refresh */
extern void workmem_initialize (void);
extern void workmem_finalize (void);
extern void workmem_refresh_config (void);
extern size_t workmem_detect_available_ram (void);
extern size_t workmem_get_target_bytes (void);
extern size_t workmem_get_limit_bytes (void);
extern workmem_policy_t workmem_get_policy (void);
extern size_t workmem_get_global_bound (void);
extern void workmem_get_global_stats (workmem_global_stats_t * out_stats);

/* Query account lifecycle (coordinator creates; parallel workers attach via rtmem_heap_bind_account).
 * workmem_account_destroy unlinks the account and drops the owner ref; free runs when refcount reaches 0. */
extern void workmem_account_init (workmem_query_account_t * acc, int tran_index);
extern void workmem_account_ref (workmem_query_account_t * acc);
extern void workmem_account_unref (workmem_query_account_t * acc);
extern void workmem_account_destroy (workmem_query_account_t * acc);
extern void workmem_account_add_untunable (workmem_query_account_t * acc, int64_t delta_bytes);
extern void workmem_account_add_tunable (workmem_query_account_t * acc, int64_t delta_bytes);
extern bool workmem_account_is_aborted (const workmem_query_account_t * acc);
extern int64_t workmem_account_get_untunable (const workmem_query_account_t * acc);

/* Workarea budget API for tunable operators */
extern size_t workmem_area_acquire (workmem_area_t * area, workmem_op_kind_t op_kind,
				    size_t floor_bytes, size_t op_max_bytes, workmem_query_account_t * account);
/* Pull-check global_bound; shrinks area->grant_bytes if global_bound dropped and returns new grant. */
extern size_t workmem_area_check_grant (workmem_area_t * area);
/* Report actual tunable usage change; returns true if within grant, false if operator should spill/cap. */
extern bool workmem_area_set_used (workmem_area_t * area, size_t new_used_bytes);
extern bool workmem_area_add_used (workmem_area_t * area, int64_t delta_bytes);
extern void workmem_area_release (workmem_area_t * area);

/* Direct OS-backed tunable buffer alloc/free (no double-count into untunable; instant munmap on free) */
extern void *workmem_buf_alloc (workmem_area_t * area, size_t size);
extern void workmem_buf_free (workmem_area_t * area, void *ptr, size_t size);

/* Hard-limit 2-stage enforcement hook (fast path = 1 relaxed load when total <= limit) */
extern void workmem_check_pressure_hook (void);

#endif /* _WORK_MEMORY_H_ */
