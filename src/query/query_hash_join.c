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
 * query_hash_join.c - Streaming hash join (HASHBUILD_PROC + TARGET_HASH_PROBE,
 *                     Dynamic Hybrid Hash spill, Phase 2 drain, extreme-skew multi-pass).
 */

#include "query_hash_join.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include "domain_rules.h"
#include "error_manager.h"
#include "fetch.h"
#include "file_manager.h"
#include "list_file.h"
#include "log_impl.h"
#include "memoize.hpp"
#include "memory_alloc.h"
#include "object_domain.h"
#include "object_domain_convert.h"
#include "object_primitive.h"
#include "perf_monitor.h"
#include "qfile_tuple_layout.h"
#include "query_evaluator.h"
#include "query_executor.h"
#include "query_hash_scan.h"
#include "query_manager.h"
#include "query_opfunc.h"
#include "scan_manager.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "xasl.h"
#include "xasl_predicate.hpp"

#if defined (SERVER_MODE)
#include "partition_sr.h"
#include "px_interrupt.hpp"
#include "px_parallel.hpp"
#include "px_scan_pre_execution_info.hpp"
#include "px_scan_result_handler.hpp"
#include "px_thread_safe_queue.hpp"
#include "px_worker_manager.hpp"
#include "scope_exit.hpp"
#include "stream_to_xasl.h"
#include "xasl_cache.h"
#include "xasl_iteration.hpp"
#include "xasl_unpack_info.hpp"
#endif /* SERVER_MODE */

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define HJOIN_MIN_BUCKETS		64
#define HJOIN_SMALL_CHUNK_BYTES		4096
#define HJOIN_MAX_CHUNK_BYTES		(256 * 1024)
#define HJOIN_STACK_COLS		32

#define HJOIN_RTF_MIN_WORDS		64
#define HJOIN_RTF_MAX_WORDS		524288	/* 4 MiB max Blocked Bloom filter */
#define HJOIN_RTF_MAX_BUILD_KEYS	4194304	/* 4M build keys cap for Bloom effectiveness */

#define HJOIN_PX_BUDGET_BATCH_BYTES	(64 * 1024)
#define HJOIN_PX_WAVE_B2_THRESHOLD	4096
#define HJOIN_EXCH_BUF_BYTES		(32 * 1024)
#define HJOIN_EXCH_MAX_POOL		64

static inline size_t
hjoin_radix_slice (UINT64 h64)
{
  return (size_t) ((h64 >> 32) & (UINT64) (HJOIN_RADIX_SLICES - 1));
}

static inline size_t
hjoin_bucket_idx (UINT64 h64, unsigned int bucket_bits)
{
  size_t r = hjoin_radix_slice (h64);
  unsigned int low_bits = bucket_bits - HJOIN_RADIX_BITS;
  size_t low = (low_bits > 0) ? ((size_t) h64 & (((size_t) 1 << low_bits) - 1)) : 0;
  return (r << low_bits) | low;
}

static inline size_t
hjoin_next_pow2 (size_t v)
{
  size_t p = 1;
  while (p < v)
    {
      p <<= 1;
    }
  return p;
}

static inline unsigned int
hjoin_log2_pow2 (size_t p)
{
  unsigned int b = 0;
  while ((p >> b) > 1)
    {
      b++;
    }
  return b;
}

/*
 * Arena & Inline MinimalTuple Hash Table (malloc-owned)
 */
typedef struct hjoin_arena_chunk HJOIN_ARENA_CHUNK;
struct hjoin_arena_chunk
{
  HJOIN_ARENA_CHUNK *next;
  size_t cap;
  size_t used;
};

static inline char *
hjoin_chunk_data (HJOIN_ARENA_CHUNK * c)
{
  return (char *) (c + 1);
}

typedef struct hjoin_entry HJOIN_ENTRY;
struct hjoin_entry
{
  HJOIN_ENTRY *next;
  UINT32 hash32;
  UINT32 tuple_size;
  /* Packed QFILE MinimalTuple (forward header) follows inline immediately after this header. */
};

static inline char *
hjoin_entry_tuple (HJOIN_ENTRY * e)
{
  return (char *) (e + 1);
}

typedef struct hjoin_ht HJOIN_HT;
struct hjoin_ht
{
  HJOIN_ENTRY **buckets;
  size_t n_buckets;
  size_t max_buckets;		/* 0 = unlimited; when mem_limit > 0, caps bucket array at <= 1/8 of mem_limit */
  unsigned int bucket_bits;
  size_t n_entries;
  size_t resident_bytes;

  HJOIN_ARENA_CHUNK *tuple_chunks;	/* inline [HJOIN_ENTRY + MinimalTuple] arena chunks */
  size_t next_tuple_chunk_cap;
  HJOIN_ARENA_CHUNK *adopted_chunks;	/* worker radix slabs adopted by Wave B2 */
};

typedef struct hjoin_build_state HJOIN_BUILD_STATE;
struct hjoin_build_state
{
  QUERY_ID query_id;
  UINT64 mem_limit;
  int key_cnt;
  int col_cnt;
  JOIN_TYPE join_type;
  bool has_during_join_pred;
  bool dedup_keys;
  const HJOIN_KEY_DOMAIN *key_domains;

  QFILE_TUPLE_VALUE_TYPE_LIST type_list;
  HJOIN_HT *ht0;

  int num_parts;
  int resident_parts;		/* partitions [0 .. resident_parts - 1] stay in ht0; [resident_parts .. num_parts - 1] spill */
  bool spilled;
  bool part0_evicted;
  QFILE_LIST_ID *build_spill[HJOIN_MAX_NUM_PARTS];
  bool spill_closed[HJOIN_MAX_NUM_PARTS];
/* *INDENT-OFF* */
  std::vector<QFILE_LIST_ID *> extra_build_spill[HJOIN_MAX_NUM_PARTS];
/* *INDENT-ON* */

  bool want_rtf;
  bool rtf_live_during_spill;
  bool px_rtf_aborted;
  HJOIN_RUNTIME_FILTER *rtf;
  UINT64 px_rtf_word_mask;

  /* Parallel Wave B1/B2 coordination (px_resident_parts is monotonically non-increasing: num_parts -> ... -> 0) */
/* *INDENT-OFF* */
  std::atomic<int> px_resident_parts{ HJOIN_DEFAULT_NUM_PARTS };
  std::atomic<UINT64> px_resident_bytes{ 0 };
  std::atomic<UINT64> px_part_bytes[HJOIN_MAX_NUM_PARTS];
/* *INDENT-ON* */
  bool px_finalized;
  UINT32 px_num_threads;

  UINT64 total_rows;
  UINT64 null_key_rows;
  UINT64 spilled_rows;

  char *tpl_buf;
  size_t tpl_cap;
  DB_VALUE *key_conv_buf;
  DB_VALUE *cmp_key_buf;

  TSC_TICKS start_tick;
  UINT64 start_fetches;
  UINT64 start_ioreads;
  bool on_trace;
  bool finalized;
};

/*
 * Snapshot of upstream val_list / fptr_list slots [root_xasl .. stop_xasl) packed as MinimalTuple.
 * Shared between Phase 2 probe spill and adaptive serial-to-parallel probe exchange queue.
 */
typedef struct hjoin_upstream_tuple HJOIN_UPSTREAM_TUPLE;
struct hjoin_upstream_tuple
{
  DB_VALUE **vals;
  TP_DOMAIN **doms;
  int val_cnt;
  QFILE_TUPLE_VALUE_TYPE_LIST type_list;
  bool type_ready;
  char *pack_buf;
  size_t pack_cap;
};

typedef enum hjoin_probe_phase
{
  HJOIN_PROBE_INIT = 0,
  HJOIN_PROBE_SCAN,
  HJOIN_PROBE_DONE
} HJOIN_PROBE_PHASE;

typedef struct hjoin_probe_state HJOIN_PROBE_STATE;
/*
 * Trace of a stage's own work: its time, page fetches and page reads. What the rows set off in the scans after the
 * stage is measured too and taken out, so the sums are signed.
 */
typedef struct hjoin_trace_work HJOIN_TRACE_WORK;
struct hjoin_trace_work
{
  INT64 usec;
  INT64 fetches;
  INT64 ioreads;
};

typedef struct hjoin_trace_mark HJOIN_TRACE_MARK;
struct hjoin_trace_mark
{
  TSC_TICKS tick;
  UINT64 fetches;
  UINT64 ioreads;
};

struct hjoin_probe_state
{
  QUERY_ID query_id;
  XASL_NODE *root_xasl;
  XASL_NODE *probe_xasl;
  HJOIN_BUILD_STATE *build_state;
  const HJOIN_KEY_DOMAIN *key_domains;
  int key_cnt;
  int build_val_cnt;
  const int *build_val_pos;
  JOIN_TYPE join_type;

  HJOIN_PROBE_PHASE state;
  HJOIN_ENTRY *curr_entry;
  UINT32 curr_hash32;
  bool matched;

  DB_VALUE *probe_key_vals;
  DB_VALUE *build_key_vals;

  HJOIN_UPSTREAM_TUPLE upstream;
  QFILE_LIST_ID *probe_spill[HJOIN_MAX_NUM_PARTS];
  bool probe_spill_closed[HJOIN_MAX_NUM_PARTS];
/* *INDENT-OFF* */
  std::vector<QFILE_LIST_ID *> extra_probe_spill[HJOIN_MAX_NUM_PARTS];
  std::mutex spill_merge_mutex;
  int spill_merge_err = NO_ERROR;
/* *INDENT-ON* */
  bool is_worker;
  bool on_trace;
  bool exch_worker;		/* a worker of the exchange queue: its counts make the workers' ranges */
  bool had_workers;		/* workers probed for this state (a parallel first scan, the exchange queue, Phase 2) */

  UINT64 probe_rows;
  UINT64 key_rows;
  UINT64 matched_rows;		/* of both phases */
  UINT64 spilled_probe_rows;
  UINT64 phase2_probe_rows;
  UINT64 phase2_matched_rows;
  UINT32 p2_workers;

  HJOIN_TRACE_WORK own;		/* the lookups of the rows as they arrived */
  HJOIN_TRACE_WORK p2_own;	/* the spilled partitions: the leader's part, the workers' pages added */
  INT64 worker_usec_max;	/* the longest "own" of a worker */
  UINT32 exch_merged;		/* exchange workers merged into the three ranges below */
  HJOIN_STAT_RANGE exch_usec;
  HJOIN_STAT_RANGE exch_probe_rows;
  HJOIN_STAT_RANGE exch_matched_rows;
  HJOIN_STAT_RANGE p2_worker_usec;
};

/* a mark is taken before a piece of work and added (sign 1) or taken out (sign -1) after it */
static inline void
hjoin_trace_mark (THREAD_ENTRY * thread_p, HJOIN_TRACE_MARK * mark)
{
  tsc_getticks (&mark->tick);
  mark->fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
  mark->ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
}

static inline void
hjoin_trace_add (THREAD_ENTRY * thread_p, const HJOIN_TRACE_MARK * mark, HJOIN_TRACE_WORK * work, int sign)
{
  TSC_TICKS now;
  TSCTIMEVAL tv;

  tsc_getticks (&now);
  tsc_elapsed_time_usec (&tv, now, mark->tick);
  work->usec += sign * ((INT64) tv.tv_sec * 1000000 + (INT64) tv.tv_usec);
  work->fetches += sign * (INT64) (perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - mark->fetches);
  work->ioreads += sign * (INT64) (perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - mark->ioreads);
}

static inline void
hjoin_stat_range_add (HJOIN_STAT_RANGE * range, UINT64 value, bool first)
{
  if (first || value < range->min)
    {
      range->min = value;
    }
  if (first || value > range->max)
    {
      range->max = value;
    }
}

/*
 * ============================================================================
 * Key Conversion & Canonical Hashing
 * ============================================================================
 */

static TP_DOMAIN_STATUS
hjoin_coerce_key (const DB_VALUE * value, DB_VALUE * result, const TP_DOMAIN * domain, date_conversion_error *)
{
  return tp_value_coerce (value, result, domain);
}

TP_VALUE_CONVERTER
hjoin_key_converter (int conv_kind, DB_TYPE source, const TP_DOMAIN * common)
{
  return conv_kind == DOMAIN_HASH_KEY_COERCED ? hjoin_coerce_key
    : conv_kind == DOMAIN_HASH_KEY_CONVERTED ? tp_value_find_converter (source, common, DOMAIN_CONVERT_IMPLICIT) : NULL;
}

static inline DB_VALUE_COMPARE_RESULT
hjoin_compare_key (const DOMAIN_COMPARE * compare, const DB_VALUE * v1, const DB_VALUE * v2)
{
  if (compare->method != DOMAIN_COMPARE_OBJECT && compare->method != DOMAIN_COMPARE_VALUES
      && compare->method != DOMAIN_COMPARE_KEYS)
    {
      return domain_compare_values (compare, v1, v2, 0, NULL);
    }
  return tp_value_compare_with_error (v1, v2, 1, 0, NULL);
}

/* Returns: 1 ok, 0 NULL, -1 error. */
static inline int
hjoin_convert_key_value (const HJOIN_KEY_DOMAIN * kd, bool is_probe, const DB_VALUE * src, DB_VALUE * dst,
			 const DB_VALUE ** out_val)
{
  if (src == NULL || DB_IS_NULL (src))
    {
      *out_val = NULL;
      return 0;
    }

  int conv_kind = is_probe ? kd->probe_conv_kind : kd->build_conv_kind;
  if (conv_kind == DOMAIN_HASH_KEY_AS_IS || kd->common_dom == NULL)
    {
      *out_val = src;
      return 1;
    }

  TP_VALUE_CONVERTER fn = is_probe ? kd->probe_conv : kd->build_conv;
  if (fn == NULL)
    {
      fn = hjoin_key_converter (conv_kind, DB_VALUE_DOMAIN_TYPE (src), kd->common_dom);
      if (fn == NULL)
	{
	  fn = hjoin_coerce_key;
	}
    }

  const DB_VALUE *src_use = src;
  DB_VALUE num_tmp;
  if (TP_DOMAIN_TYPE (kd->common_dom) == DB_TYPE_NUMERIC && DB_VALUE_DOMAIN_TYPE (src) == DB_TYPE_NUMERIC
      && kd->common_dom->precision == DB_DEFAULT_NUMERIC_PRECISION
      && src->domain.numeric_info.precision != DB_DEFAULT_NUMERIC_PRECISION && src->domain.numeric_info.scale < 0)
    {
      num_tmp = *src;
      num_tmp.domain.numeric_info.precision = DB_HJOIN_NUMERIC_PRECISION_DEFERRED;
      src_use = &num_tmp;
    }

  pr_clear_value (dst);
  TP_DOMAIN_STATUS status = tp_value_convert (fn, kd->common_dom, src_use, dst);
  if (status != DOMAIN_COMPATIBLE)
    {
      tp_domain_status_er_set (status, ARG_FILE_LINE, src_use, kd->common_dom);
      pr_clear_value (dst);
      return -1;
    }

  if (DB_IS_NULL (dst))
    {
      *out_val = NULL;
      return 0;
    }
  *out_val = dst;
  return 1;
}

static inline UINT32
hjoin_hash_key_values (const DB_VALUE * const *vals, int key_cnt)
{
  unsigned int h32 = 0;
  for (int i = 0; i < key_cnt; i++)
    {
      h32 = qdata_hash_scan_key_step (h32, vals[i], UINT_MAX);
    }
  return qdata_hash_scan_key_finish (h32, HASH_METH_IN_MEM);
}

/*
 * ============================================================================
 * Arena & Hash Table Helpers
 * ============================================================================
 */

static void
hjoin_free_chunks (HJOIN_ARENA_CHUNK * head)
{
  while (head != NULL)
    {
      HJOIN_ARENA_CHUNK *next = head->next;
      free (head);
      head = next;
    }
}

static char *
hjoin_arena_alloc (HJOIN_ARENA_CHUNK ** head, size_t * next_cap, size_t * resident_bytes, size_t bytes)
{
  size_t aligned = DB_ALIGN (bytes, 8);
  HJOIN_ARENA_CHUNK *c = *head;

  if (c == NULL || c->cap - c->used < aligned)
    {
      size_t cap = *next_cap;
      if (cap < aligned)
	{
	  cap = DB_ALIGN (aligned, 4096);
	}
      c = (HJOIN_ARENA_CHUNK *) malloc (sizeof (HJOIN_ARENA_CHUNK) + cap);
      if (c == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_ARENA_CHUNK) + cap);
	  return NULL;
	}
      c->next = *head;
      c->cap = cap;
      c->used = 0;
      *head = c;
      if (resident_bytes != NULL)
	{
	  *resident_bytes += sizeof (HJOIN_ARENA_CHUNK);
	}
      if (*next_cap < HJOIN_MAX_CHUNK_BYTES)
	{
	  *next_cap = MIN (*next_cap * 2, (size_t) HJOIN_MAX_CHUNK_BYTES);
	}
    }

  char *ptr = hjoin_chunk_data (c) + c->used;
  c->used += aligned;
  if (resident_bytes != NULL)
    {
      *resident_bytes += aligned;
    }
  return ptr;
}

static inline size_t
hjoin_max_buckets_for_limit (UINT64 mem_limit)
{
  if (mem_limit == 0)
    {
      return 0;
    }
  size_t max_nb = (size_t) (mem_limit / (8ULL * sizeof (HJOIN_ENTRY *)));
  size_t pow2 = (size_t) HJOIN_MIN_BUCKETS;
  while (pow2 * 2 <= max_nb && pow2 < (1ULL << 26))
    {
      pow2 *= 2;
    }
  return pow2;
}

static HJOIN_HT *
hjoin_ht_create (size_t initial_buckets)
{
  size_t nb = hjoin_next_pow2 (MAX (initial_buckets, (size_t) HJOIN_MIN_BUCKETS));
  HJOIN_HT *ht = (HJOIN_HT *) calloc (1, sizeof (HJOIN_HT));
  if (ht == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_HT));
      return NULL;
    }

  ht->buckets = (HJOIN_ENTRY **) calloc (nb, sizeof (HJOIN_ENTRY *));
  if (ht->buckets == NULL)
    {
      free (ht);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, nb * sizeof (HJOIN_ENTRY *));
      return NULL;
    }
  ht->n_buckets = nb;
  ht->max_buckets = 0;
  ht->bucket_bits = hjoin_log2_pow2 (nb);
  ht->next_tuple_chunk_cap = HJOIN_SMALL_CHUNK_BYTES;
  ht->resident_bytes = sizeof (HJOIN_HT) + nb * sizeof (HJOIN_ENTRY *);
  return ht;
}

static void
hjoin_ht_destroy (HJOIN_HT * ht)
{
  if (ht == NULL)
    {
      return;
    }
  hjoin_free_chunks (ht->tuple_chunks);
  hjoin_free_chunks (ht->adopted_chunks);
  free (ht->buckets);
  free (ht);
}

static int
hjoin_ht_rehash (HJOIN_HT * ht)
{
  size_t new_nb = ht->n_buckets * 2;
  unsigned int new_bits = ht->bucket_bits + 1;
  HJOIN_ENTRY **new_buckets = (HJOIN_ENTRY **) calloc (new_nb, sizeof (HJOIN_ENTRY *));
  if (new_buckets == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_nb * sizeof (HJOIN_ENTRY *));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (size_t i = 0; i < ht->n_buckets; i++)
    {
      HJOIN_ENTRY *e = ht->buckets[i];
      while (e != NULL)
	{
	  HJOIN_ENTRY *nxt = e->next;
	  size_t b = hjoin_bucket_idx (hjoin_mix64 (e->hash32), new_bits);
	  e->next = new_buckets[b];
	  new_buckets[b] = e;
	  e = nxt;
	}
    }

  ht->resident_bytes += (new_nb - ht->n_buckets) * sizeof (HJOIN_ENTRY *);
  free (ht->buckets);
  ht->buckets = new_buckets;
  ht->n_buckets = new_nb;
  ht->bucket_bits = new_bits;
  return NO_ERROR;
}

static int
hjoin_ht_insert_tuple (HJOIN_HT * ht, UINT32 hash32, UINT64 h64, const char *tpl_bytes, UINT32 tpl_size)
{
  if (ht->n_entries >= ht->n_buckets && (ht->max_buckets == 0 || ht->n_buckets < ht->max_buckets))
    {
      int err = hjoin_ht_rehash (ht);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  HJOIN_ENTRY *entry =
    (HJOIN_ENTRY *) hjoin_arena_alloc (&ht->tuple_chunks, &ht->next_tuple_chunk_cap, &ht->resident_bytes,
				       sizeof (HJOIN_ENTRY) + (size_t) tpl_size);
  if (entry == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  entry->hash32 = hash32;
  entry->tuple_size = tpl_size;
  if (tpl_size > 0)
    {
      memcpy (hjoin_entry_tuple (entry), tpl_bytes, tpl_size);
    }

  size_t b = hjoin_bucket_idx (h64, ht->bucket_bits);
  entry->next = ht->buckets[b];
  ht->buckets[b] = entry;
  ht->n_entries++;
  return NO_ERROR;
}

/*
 * ============================================================================
 * MinimalTuple Packing, Key Comparison & Payload Decode
 * ============================================================================
 */

static int
hjoin_pack_values_to_buf (QFILE_TUPLE_VALUE_TYPE_LIST * type_list, DB_VALUE ** vals, int n, char **buf_p,
			  size_t * cap_p, UINT32 * out_size)
{
  int lens_stack[HJOIN_STACK_COLS];
  int *lens = lens_stack;
  bool has_null = false;
  int size;
  int err = NO_ERROR;

  if (n > HJOIN_STACK_COLS)
    {
      lens = (int *) malloc (sizeof (int) * n);
      if (lens == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int) * n);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  size = qfile_tuple_size_from_values (type_list, vals, lens, n, &has_null);
  if (size < 0)
    {
      err = ER_FAILED;
      goto done;
    }

  if ((size_t) size > *cap_p)
    {
      size_t new_cap = DB_ALIGN ((size_t) size, 4096);
      char *nb = (char *) realloc (*buf_p, new_cap);
      if (nb == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_cap);
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto done;
	}
      *buf_p = nb;
      *cap_p = new_cap;
    }

  err = qfile_tuple_fill_from_values (type_list, vals, lens, n, *buf_p, size, has_null);
  if (err == NO_ERROR)
    {
      *out_size = (UINT32) size;
    }

done:
  if (lens != lens_stack)
    {
      free (lens);
    }
  return err;
}

static inline void
hjoin_clear_val_fast (DB_VALUE * v)
{
  if (v->need_clear)
    {
      pr_clear_value (v);
      return;
    }
  DB_TYPE dt = DB_VALUE_DOMAIN_TYPE (v);
  if (dt == DB_TYPE_INTEGER || dt == DB_TYPE_BIGINT || dt == DB_TYPE_SMALLINT || dt == DB_TYPE_NUMERIC
      || dt == DB_TYPE_DATE || dt == DB_TYPE_DOUBLE || dt == DB_TYPE_FLOAT || dt == DB_TYPE_DATETIME
      || dt == DB_TYPE_TIMESTAMP || dt == DB_TYPE_TIME)
    {
      v->domain.general_info.is_null = 1;
      return;
    }
  pr_clear_value (v);
}

/* Returns: 1 match, 0 mismatch, -1 error. */
static int
hjoin_tuple_keys_equal (const QFILE_TUPLE_VALUE_TYPE_LIST * build_type_list, char *build_tpl,
			const HJOIN_KEY_DOMAIN * key_domains, int key_cnt, const DB_VALUE * probe_keys,
			DB_VALUE * tmp_build_keys)
{
  QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
  qfile_slot_set_tuple_ptr_and_layout (&rec, build_tpl, 0, build_type_list);

  for (int i = 0; i < key_cnt; i++)
    {
      DB_VALUE raw_val;
      const DB_VALUE *cmp_val = NULL;
      bool is_null = false;
      const HJOIN_KEY_DOMAIN *kd = &key_domains[i];
      bool need_copy = qfile_col_body_needs_copy (&build_type_list->column_layout_array[i], build_type_list->domp[i]);
      int rc;

      db_make_null (&raw_val);
      rc = qfile_slot_read_column_value (&rec, i, build_type_list->domp[i], &raw_val, need_copy, &is_null);
      if (rc != NO_ERROR)
	{
	  hjoin_clear_val_fast (&raw_val);
	  return -1;
	}
      if (is_null)
	{
	  hjoin_clear_val_fast (&raw_val);
	  return 0;
	}

      int conv_rc = hjoin_convert_key_value (kd, false, &raw_val, &tmp_build_keys[i], &cmp_val);
      if (conv_rc < 0)
	{
	  hjoin_clear_val_fast (&raw_val);
	  return -1;
	}
      if (conv_rc == 0)
	{
	  hjoin_clear_val_fast (&raw_val);
	  return 0;
	}

      DB_VALUE_COMPARE_RESULT cmp = hjoin_compare_key (&kd->compare, &probe_keys[i], cmp_val);
      hjoin_clear_val_fast (&raw_val);
      if (cmp != DB_EQ)
	{
	  return 0;
	}
    }

  return 1;
}

static int
hjoin_decode_build_payload (const QFILE_TUPLE_VALUE_TYPE_LIST * build_type_list, char *build_tpl, VAL_LIST * val_list,
			    const int *build_val_pos, int build_val_cnt, bool force_copy)
{
  if (build_val_cnt <= 0 || val_list == NULL)
    {
      return NO_ERROR;
    }

  QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
  qfile_slot_set_tuple_ptr_and_layout (&rec, build_tpl, 0, build_type_list);

  QPROC_DB_VALUE_LIST vp = val_list->valp;
  for (int j = 0; j < build_val_cnt && vp != NULL; j++, vp = vp->next)
    {
      int col = build_val_pos[j];
      bool is_null = false;
      bool need_copy = force_copy
	|| qfile_col_body_needs_copy (&build_type_list->column_layout_array[col], build_type_list->domp[col]);

      hjoin_clear_val_fast (vp->val);
      int rc = qfile_slot_read_column_value (&rec, col, build_type_list->domp[col], vp->val, need_copy, &is_null);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
      if (is_null)
	{
	  db_make_null (vp->val);
	}
    }

  return NO_ERROR;
}

static inline void
hjoin_null_pad_val_list (VAL_LIST * val_list)
{
  if (val_list == NULL)
    {
      return;
    }
  for (QPROC_DB_VALUE_LIST vp = val_list->valp; vp != NULL; vp = vp->next)
    {
      hjoin_clear_val_fast (vp->val);
      db_make_null (vp->val);
    }
}

/*
 * ============================================================================
 * Chain Checks & Empty-Build Short-Circuit
 * ============================================================================
 */

/*
 * hjoin_chain_defers_rows () - can a row of this scan that no row came back for still be joined later
 *   return: true when a hash probe stage after the scan has a spilled build: a row of a spilled partition is
 *	     written out and joined after the first scan ends
 *
 * Note: a scan that locks its rows for an update or a delete unlocks the rows that did not join. A row written
 *	 out has not failed the join yet, so its lock must stay.
 *	 shortcut: a row that did fail the join in memory keeps its lock too while a later build is spilled;
 *	 remember the rows written out if those extra locks matter.
 */
bool
hjoin_chain_defers_rows (const XASL_NODE * xasl)
{
  for (const XASL_NODE * x = xasl->scan_ptr; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  const HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list).probe_state;

	  if (ps != NULL && ps->build_state != NULL && ps->build_state->spilled)
	    {
	      return true;
	    }
	}
    }
  return false;
}

bool
hjoin_chain_has_hash_probe (const XASL_NODE * root_xasl)
{
  for (const XASL_NODE * x = root_xasl; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  return true;
	}
    }
  return false;
}

bool
hjoin_chain_has_dptr_and_hash_probe (const XASL_NODE * root_xasl)
{
  bool has_hp = false;
  bool has_dptr = false;
  for (const XASL_NODE * x = root_xasl; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  has_hp = true;
	}
      if (x->dptr_list != NULL)
	{
	  has_dptr = true;
	}
    }
  return has_hp && has_dptr;
}

static HJOIN_RUNTIME_FILTER *
hjoin_rtf_alloc (size_t num_words)
{
  size_t pw = hjoin_next_pow2 (MAX (num_words, (size_t) HJOIN_RTF_MIN_WORDS));
  HJOIN_RUNTIME_FILTER *rtf = (HJOIN_RUNTIME_FILTER *) malloc (sizeof (HJOIN_RUNTIME_FILTER));
  if (rtf == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_RUNTIME_FILTER));
      return NULL;
    }
  rtf->words = (UINT64 *) calloc (pw, sizeof (UINT64));
  if (rtf->words == NULL)
    {
      free (rtf);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, pw * sizeof (UINT64));
      return NULL;
    }
  rtf->word_mask = (UINT64) (pw - 1);
  rtf->n_keys = 0;
  return rtf;
}

static void
hjoin_rtf_destroy (HJOIN_RUNTIME_FILTER * rtf)
{
  if (rtf == NULL)
    {
      return;
    }
  free (rtf->words);
  free (rtf);
}

static size_t
hjoin_rtf_words_for_keys (UINT64 n_keys, size_t max_words)
{
  /* 16 bits/key -> ~1.4% FP with 2 bits per 64-bit word (1 cache-line load). */
  size_t need = (size_t) ((n_keys * 16ULL + 63ULL) / 64ULL);
  size_t pw = hjoin_next_pow2 (MAX (need, (size_t) HJOIN_RTF_MIN_WORDS));
  return MIN (pw, max_words);
}

static bool
hjoin_val_in_val_list (const VAL_LIST * val_list, const DB_VALUE * target)
{
  if (val_list == NULL || target == NULL)
    {
      return false;
    }
  for (QPROC_DB_VALUE_LIST vp = val_list->valp; vp != NULL; vp = vp->next)
    {
      if (vp->val == target)
	{
	  return true;
	}
    }
  return false;
}

static XASL_NODE *
hjoin_find_rtf_target_stage (XASL_NODE * root_xasl, XASL_NODE * probe_xasl, const HASH_PROBE_SPEC_TYPE * spec,
			     DB_VALUE ** out_key_vals, bool * out_key_is_outer)
{
  if (root_xasl == NULL || probe_xasl == NULL || root_xasl->spec_list == NULL || root_xasl->val_list == NULL)
    {
      return NULL;
    }
  /* Never push RTF onto a preserved side (LEFT / RIGHT / ANTI). */
  if (spec->join_type != JOIN_INNER && spec->join_type != JOIN_SEMI)
    {
      return NULL;
    }
  if (spec->key_cnt <= 0 || spec->key_cnt > HJOIN_RTF_MAX_KEYS || spec->key_domains == NULL)
    {
      return NULL;
    }

  XASL_NODE *target = root_xasl;
  int target_depth = 0;
  int key_depths[HJOIN_RTF_MAX_KEYS];
  REGU_VARIABLE_LIST pnode = spec->probe_key_list;
  for (int i = 0; i < spec->key_cnt; i++, pnode = pnode->next)
    {
      if (pnode == NULL || pnode->value.type != TYPE_CONSTANT || pnode->value.xasl != NULL
	  || pnode->value.conv != NULL || REGU_VARIABLE_IS_FLAGED (&pnode->value, REGU_VARIABLE_APPLY_COLLATION)
	  || pnode->value.value.dbvalptr == NULL)
	{
	  return NULL;
	}
      int found_depth = -1;
      XASL_NODE *found_stage = NULL;
      int depth = 0;
      for (XASL_NODE * s = root_xasl; s != NULL && s != probe_xasl; s = s->scan_ptr, depth++)
	{
	  if (hjoin_val_in_val_list (s->val_list, pnode->value.value.dbvalptr))
	    {
	      found_depth = depth;
	      found_stage = s;
	      break;
	    }
	}
      if (found_stage == NULL)
	{
	  return NULL;
	}
      key_depths[i] = found_depth;
      if (found_depth > target_depth)
	{
	  target_depth = found_depth;
	  target = found_stage;
	}
      if (out_key_vals != NULL)
	{
	  out_key_vals[i] = pnode->value.value.dbvalptr;
	}
    }

  bool has_outer_key = false;
  for (int i = 0; i < spec->key_cnt; i++)
    {
      bool is_outer = (key_depths[i] < target_depth);
      if (out_key_is_outer != NULL)
	{
	  out_key_is_outer[i] = is_outer;
	}
      if (is_outer)
	{
	  has_outer_key = true;
	}
    }

  /* For non-driving upstream stages (level >= 1), only push onto plain inner TARGET_CLASS scans with
   * no outer/semi/anti/fetch side effects. Never push an RTF referencing an outer-stage key onto a memoized
   * inner scan, because filtering before memoize_put would pollute cached rows for other outer key values.
   * Whether such an inner is memoized is decided once at plan generation (XASL_NO_MEMOIZE), which every copy
   * of the plan reads: the leader and each worker clone open the same scan with the same answer. */
  if (target != root_xasl)
    {
      if (target->spec_list == NULL || target->spec_list->type != TARGET_CLASS || target->spec_list->next != NULL
	  || target->spec_list->single_fetch != QPROC_NO_SINGLE_INNER || XASL_IS_NL_SEMI_OR_ANTI (target)
	  || target->dptr_list != NULL || target->bptr_list != NULL)
	{
	  return NULL;
	}
      if (has_outer_key)
	{
	  if (target->memoize_storage != NULL)
	    {
	      return NULL;
	    }
	  if (target->memoize_key != NULL && !XASL_IS_FLAGED (target, XASL_NO_MEMOIZE))
	    {
	      return NULL;
	    }
	}
    }

  /* Ensure no stage strictly between target and probe_xasl preserves unmatched rows from target.
   * JOIN_ANTI is a pure row filter (never NULL-pads target columns), so downstream INNER/SEMI RTFs remain exact. */
  for (XASL_NODE * s = target->scan_ptr; s != NULL && s != probe_xasl; s = s->scan_ptr)
    {
      if (s->spec_list == NULL)
	{
	  return NULL;
	}
      if (s->spec_list->type == TARGET_HASH_PROBE)
	{
	  const HASH_PROBE_SPEC_TYPE *mid = &ACCESS_SPEC_HASH_PROBE_SPEC (s->spec_list);
	  if (mid->join_type != JOIN_INNER && mid->join_type != JOIN_SEMI && mid->join_type != JOIN_ANTI)
	    {
	      return NULL;
	    }
	}
      else if (s->spec_list->single_fetch != QPROC_NO_SINGLE_INNER || XASL_IS_NL_SEMI_OR_ANTI (s))
	{
	  return NULL;
	}
    }

  return target;
}

void
hjoin_prepare_chain_before_aptrs (XASL_NODE * root_xasl)
{
  bool rtf_enabled = prm_get_bool_value (PRM_ID_HASH_JOIN_RUNTIME_FILTER);

  for (XASL_NODE * x = root_xasl ? root_xasl->scan_ptr : NULL; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list == NULL || x->spec_list->type != TARGET_HASH_PROBE)
	{
	  continue;
	}
      HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list);
      if (spec->build_xasl != NULL && spec->build_xasl->type == HASHBUILD_PROC)
	{
	  spec->build_xasl->proc.hashbuild.key_domains = spec->key_domains;
	  spec->build_xasl->proc.hashbuild.want_rtf =
	    rtf_enabled && (hjoin_find_rtf_target_stage (root_xasl, x, spec, NULL, NULL) != NULL);
	  memset (&spec->build_xasl->proc.hashbuild.stats, 0, sizeof (HASHBUILD_STATS));
	  spec->build_xasl->proc.hashbuild.stats.rtf_keys = -1;
	}
      memset (&spec->stats, 0, sizeof (HASHPROBE_STATS));
    }
}

int
hjoin_prepare_chain_after_aptrs (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, bool * empty_short_circuit)
{
  if (empty_short_circuit != NULL)
    {
      *empty_short_circuit = false;
    }
  for (XASL_NODE * s = root_xasl; s != NULL; s = s->scan_ptr)
    {
      hjoin_rtf_free_list (thread_p, s);
    }

  for (XASL_NODE * x = root_xasl->scan_ptr; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list == NULL || x->spec_list->type != TARGET_HASH_PROBE)
	{
	  continue;
	}
      HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list);
      XASL_NODE *bx = spec->build_xasl;
      if (bx == NULL || bx->type != HASHBUILD_PROC)
	{
	  continue;
	}
      HJOIN_BUILD_STATE *bs = bx->proc.hashbuild.build_state;
      bool build_empty = (bs == NULL || bs->total_rows == 0);
      if (build_empty && (spec->join_type == JOIN_INNER || spec->join_type == JOIN_SEMI))
	{
	  if (empty_short_circuit != NULL)
	    {
	      *empty_short_circuit = true;
	    }
	  return NO_ERROR;
	}

      if (bs != NULL && bs->rtf != NULL && bx->proc.hashbuild.want_rtf)
	{
	  DB_VALUE *key_vals[HJOIN_RTF_MAX_KEYS];
	  bool key_is_outer[HJOIN_RTF_MAX_KEYS] = { false };
	  XASL_NODE *target = hjoin_find_rtf_target_stage (root_xasl, x, spec, key_vals, key_is_outer);
	  if (target != NULL)
	    {
	      if (target->rtf_list == NULL)
		{
		  target->rtf_list = (HJOIN_RTF_LIST *) calloc (1, sizeof (HJOIN_RTF_LIST));
		  if (target->rtf_list == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_RTF_LIST));
		      return ER_OUT_OF_VIRTUAL_MEMORY;
		    }
		}
	      if (target->rtf_list->count < HJOIN_RTF_MAX_PER_SCAN)
		{
		  HJOIN_RTF_ENTRY *e = &target->rtf_list->entries[target->rtf_list->count++];
		  memset (e, 0, sizeof (*e));
		  e->rtf = bs->rtf;
		  e->build_xasl = bx;
		  e->key_cnt = spec->key_cnt;
		  for (int k = 0; k < spec->key_cnt; k++)
		    {
		      e->key_vals[k] = key_vals[k];
		      e->key_is_outer[k] = key_is_outer[k];
		    }
		  e->key_domains = spec->key_domains;
		  e->active = true;
		}
	    }
	}
    }

  return NO_ERROR;
}

void
hjoin_chain_release_rtfs (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl)
{
  for (XASL_NODE * s = root_xasl; s != NULL; s = s->scan_ptr)
    {
      if (s->rtf_list == NULL)
	{
	  continue;
	}
      for (int i = 0; i < s->rtf_list->count; i++)
	{
	  HJOIN_RTF_ENTRY *e = &s->rtf_list->entries[i];
	  if (e->build_xasl != NULL && e->build_xasl->type == HASHBUILD_PROC)
	    {
	      HASHBUILD_STATS *st = &e->build_xasl->proc.hashbuild.stats;
	      st->rtf_rows = e->rows;
	      st->rtf_dropped = e->dropped;
	      st->rtf_off = e->off_at;
	      st->rtf_applied = e->applied;
	    }
	}
      hjoin_rtf_free_list (thread_p, s);
    }
}

bool
hjoin_rtf_entry_sample (HJOIN_RTF_ENTRY * entry)
{
  if (entry != NULL && entry->active && entry->dropped * 8 < entry->rows)
    {
      entry->active = false;
      entry->off_at = entry->rows;
      return true;
    }
  return false;
}

void
hjoin_rtf_list_mark_applied (XASL_NODE * xasl)
{
  if (xasl == NULL || xasl->rtf_list == NULL)
    {
      return;
    }
  for (int i = 0; i < xasl->rtf_list->count; i++)
    {
      if (xasl->rtf_list->entries[i].rtf != NULL)
	{
	  xasl->rtf_list->entries[i].applied = true;
	}
    }
}

unsigned int
hjoin_rtf_list_account_batch (XASL_NODE * xasl, const INT64 * rows, const INT64 * dropped)
{
  unsigned int disabled_mask = 0;

  if (xasl == NULL || xasl->rtf_list == NULL || rows == NULL || dropped == NULL)
    {
      return 0;
    }

  HJOIN_RTF_LIST *list = xasl->rtf_list;
  for (int i = 0; i < list->count; i++)
    {
      HJOIN_RTF_ENTRY *e = &list->entries[i];
      if (!e->in_batch || !e->active || rows[i] == 0)
	{
	  continue;
	}
      INT64 prev = e->rows;
      e->applied = true;
      e->rows += rows[i];
      e->dropped += dropped[i];
      if (prev < HJOIN_RTF_PROBE_SAMPLE && e->rows >= HJOIN_RTF_PROBE_SAMPLE && hjoin_rtf_entry_sample (e))
	{
	  disabled_mask |= (1u << i);
	}
    }
  return disabled_mask;
}

int
hjoin_rtf_hash_outer_key (const HJOIN_KEY_DOMAIN * kd, const DB_VALUE * val, UINT32 * out_hash32)
{
  if (kd == NULL || val == NULL)
    {
      return -1;
    }
  if (kd->probe_conv_kind == DOMAIN_HASH_KEY_AS_IS)
    {
      if (DB_IS_NULL (val))
	{
	  return 0;
	}
      *out_hash32 = qdata_hash_scan_value (val, UINT_MAX);
      return 1;
    }

  DB_VALUE conv;
  const DB_VALUE *ptr = NULL;
  db_make_null (&conv);
  int rc = hjoin_convert_key_value (kd, true, val, &conv, &ptr);
  if (rc == 1)
    {
      *out_hash32 = qdata_hash_scan_value (ptr, UINT_MAX);
    }
  else if (rc < 0)
    {
      er_clear ();
    }
  /* a collection value is freed whatever its need_clear says: clear by type */
  hjoin_clear_val_fast (&conv);
  return rc;
}

bool
hjoin_rtf_list_pass_row (XASL_NODE * xasl, bool skip_batch_entries, unsigned int *disabled_mask_out)
{
  if (disabled_mask_out != NULL)
    {
      *disabled_mask_out = 0;
    }
  if (xasl == NULL || xasl->rtf_list == NULL)
    {
      return true;
    }

  HJOIN_RTF_LIST *list = xasl->rtf_list;
  for (int i = 0; i < list->count; i++)
    {
      HJOIN_RTF_ENTRY *e = &list->entries[i];
      if (!e->active || e->rtf == NULL)
	{
	  continue;
	}
      if (skip_batch_entries && e->in_batch)
	{
	  continue;
	}

      e->applied = true;
      DB_VALUE conv_vals[HJOIN_RTF_MAX_KEYS];
      const DB_VALUE *key_ptrs[HJOIN_RTF_MAX_KEYS];
      /* the key loop may stop early (a NULL key, a failed conversion): the keys after it were never converted */
      bool used_conv[HJOIN_RTF_MAX_KEYS] = { false };
      bool pass = true;

      for (int k = 0; k < e->key_cnt; k++)
	{
	  if (e->key_domains[k].probe_conv_kind == DOMAIN_HASH_KEY_AS_IS)
	    {
	      if (DB_IS_NULL (e->key_vals[k]))
		{
		  pass = false;
		  break;
		}
	      key_ptrs[k] = e->key_vals[k];
	    }
	  else
	    {
	      db_make_null (&conv_vals[k]);
	      used_conv[k] = true;
	      int rc = hjoin_convert_key_value (&e->key_domains[k], true, e->key_vals[k], &conv_vals[k], &key_ptrs[k]);
	      if (rc == 0)
		{
		  /* NULL probe key never matches INNER/SEMI join -> drop row. */
		  pass = false;
		  break;
		}
	      if (rc < 0)
		{
		  /* Conversion failure: defer to probe path so the error semantics remain exact. */
		  er_clear ();
		  pass = true;
		  goto next_entry_cleanup;
		}
	    }
	}

      if (pass)
	{
	  UINT32 h32 = hjoin_hash_key_values (key_ptrs, e->key_cnt);
	  UINT64 h64 = hjoin_mix64 (h32);
	  pass = hjoin_rtf_test_hash64 (e->rtf, h64);
	}

    next_entry_cleanup:
      for (int k = 0; k < e->key_cnt; k++)
	{
	  if (used_conv[k])
	    {
	      hjoin_clear_val_fast (&conv_vals[k]);
	    }
	}

      e->rows++;
      if (!pass)
	{
	  e->dropped++;
	}
      if (e->rows == HJOIN_RTF_PROBE_SAMPLE && hjoin_rtf_entry_sample (e))
	{
	  if (disabled_mask_out != NULL)
	    {
	      *disabled_mask_out |= (1u << i);
	    }
	}
      if (!pass)
	{
	  return false;
	}
    }

  return true;
}

/* *INDENT-OFF* */
static std::mutex hjoin_rtf_merge_mutex;
/* *INDENT-ON* */

static DB_VALUE *
hjoin_map_val_across_chain (const XASL_NODE * orig_root, const XASL_NODE * orig_stop, XASL_NODE * clone_root,
			    const DB_VALUE * target)
{
  const XASL_NODE *os = orig_root;
  XASL_NODE *cs = clone_root;
  while (os != NULL && cs != NULL)
    {
      if (os->val_list != NULL && cs->val_list != NULL)
	{
	  QPROC_DB_VALUE_LIST ovp = os->val_list->valp;
	  QPROC_DB_VALUE_LIST cvp = cs->val_list->valp;
	  while (ovp != NULL && cvp != NULL)
	    {
	      if (ovp->val == target)
		{
		  return cvp->val;
		}
	      ovp = ovp->next;
	      cvp = cvp->next;
	    }
	}
      if (os == orig_stop)
	{
	  break;
	}
      os = os->scan_ptr;
      cs = cs->scan_ptr;
    }
  return NULL;
}

int
hjoin_rtf_bind_clone (THREAD_ENTRY * thread_p, XASL_NODE * clone, const XASL_NODE * orig)
{
  for (XASL_NODE * cs = clone; cs != NULL; cs = cs->scan_ptr)
    {
      hjoin_rtf_free_list (thread_p, cs);
    }

  if (clone == NULL || orig == NULL)
    {
      return NO_ERROR;
    }

  const XASL_NODE *os = orig;
  XASL_NODE *cs = clone;
  for (; os != NULL && cs != NULL; os = os->scan_ptr, cs = cs->scan_ptr)
    {
      if (os->rtf_list == NULL || os->rtf_list->count <= 0)
	{
	  continue;
	}
      HJOIN_RTF_LIST *dst = (HJOIN_RTF_LIST *) calloc (1, sizeof (HJOIN_RTF_LIST));
      if (dst == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_RTF_LIST));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      for (int i = 0; i < os->rtf_list->count; i++)
	{
	  const HJOIN_RTF_ENTRY *src = &os->rtf_list->entries[i];
	  if (!src->active || src->rtf == NULL || src->key_cnt <= 0 || src->key_cnt > HJOIN_RTF_MAX_KEYS)
	    {
	      continue;
	    }

	  HJOIN_RTF_ENTRY e;
	  memset (&e, 0, sizeof (e));
	  e.rtf = src->rtf;
	  e.build_xasl = src->build_xasl;
	  e.key_cnt = src->key_cnt;
	  e.key_domains = src->key_domains;
	  e.active = true;
	  e.in_batch = false;

	  bool ok = true;
	  for (int k = 0; k < src->key_cnt; k++)
	    {
	      DB_VALUE *mapped = hjoin_map_val_across_chain (orig, os, clone, src->key_vals[k]);
	      if (mapped == NULL)
		{
		  ok = false;
		  break;
		}
	      e.key_vals[k] = mapped;
	    }
	  if (ok && dst->count < HJOIN_RTF_MAX_PER_SCAN)
	    {
	      dst->entries[dst->count++] = e;
	    }
	}

      if (dst->count == 0)
	{
	  free (dst);
	}
      else
	{
	  cs->rtf_list = dst;
	}
    }

  return NO_ERROR;
}

void
hjoin_rtf_unbind_clone (THREAD_ENTRY * thread_p, XASL_NODE * clone, XASL_NODE * orig)
{
  XASL_NODE *cs = clone;
  XASL_NODE *os = orig;
  while (cs != NULL)
    {
      if (cs->rtf_list != NULL)
	{
	  if (os != NULL && os->rtf_list != NULL)
	    {
/* *INDENT-OFF* */
	      std::lock_guard<std::mutex> lk (hjoin_rtf_merge_mutex);
/* *INDENT-ON* */
	      for (int i = 0; i < cs->rtf_list->count; i++)
		{
		  const HJOIN_RTF_ENTRY *ce = &cs->rtf_list->entries[i];
		  for (int j = 0; j < os->rtf_list->count; j++)
		    {
		      HJOIN_RTF_ENTRY *oe = &os->rtf_list->entries[j];
		      if (oe->rtf == ce->rtf && oe->build_xasl == ce->build_xasl)
			{
			  oe->rows += ce->rows;
			  oe->dropped += ce->dropped;
			  oe->applied |= ce->applied;
			  if (!ce->active && oe->off_at == 0)
			    {
			      oe->off_at = ce->off_at;
			    }
			  break;
			}
		    }
		}
	    }
	  hjoin_rtf_free_list (thread_p, cs);
	}
      cs = cs->scan_ptr;
      if (os != NULL)
	{
	  os = os->scan_ptr;
	}
    }
}

void
hjoin_rtf_free_list (THREAD_ENTRY * thread_p, XASL_NODE * xasl)
{
  (void) thread_p;
  if (xasl != NULL && xasl->rtf_list != NULL)
    {
      free (xasl->rtf_list);
      xasl->rtf_list = NULL;
    }
}

/*
 * ============================================================================
 * HASHBUILD_PROC Lifecycle (Serial + Dynamic Hybrid Hash Spill)
 * ============================================================================
 */

static int
hjoin_build_open_spill_part (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs, int p)
{
  if (bs->build_spill[p] != NULL)
    {
      return NO_ERROR;
    }
  bs->build_spill[p] = qfile_open_list (thread_p, &bs->type_list, NULL, bs->query_id, QFILE_FLAG_ALL, NULL);
  if (bs->build_spill[p] == NULL)
    {
      return ER_FAILED;
    }
  bs->spill_closed[p] = false;
  return NO_ERROR;
}

static int
hjoin_build_shrink_resident (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs)
{
  int err = NO_ERROR;
  bool newly_alloc_rtf = false;

  if (!bs->spilled)
    {
      bs->spilled = true;
      /* If RTF is wanted and not already live (or aborted in parallel Wave B1), allocate live RTF now. */
      if (!bs->px_rtf_aborted && bs->want_rtf && bs->rtf == NULL && bs->ht0 != NULL
	  && bs->ht0->n_entries <= HJOIN_RTF_MAX_BUILD_KEYS)
	{
	  size_t rtf_words = hjoin_rtf_words_for_keys (MAX (bs->ht0->n_entries * 4ULL, 4096ULL), HJOIN_RTF_MAX_WORDS);
	  bs->rtf = hjoin_rtf_alloc (rtf_words);
	  if (bs->rtf != NULL)
	    {
	      bs->rtf_live_during_spill = true;
	      newly_alloc_rtf = true;
	    }
	  else
	    {
	      /* RTF OOM is non-fatal: clear error and continue without RTF. */
	      er_clear ();
	    }
	}
    }

  while (bs->resident_parts > 0 && bs->ht0 != NULL && bs->mem_limit > 0 && bs->ht0->resident_bytes > bs->mem_limit)
    {
      int new_res = (bs->resident_parts <= 1) ? 0 : (bs->resident_parts / 2);
      HJOIN_HT *old_ht = bs->ht0;

      if (new_res == 0)
	{
	  for (size_t b = 0; b < old_ht->n_buckets; b++)
	    {
	      for (HJOIN_ENTRY * e = old_ht->buckets[b]; e != NULL; e = e->next)
		{
		  UINT64 h64 = hjoin_mix64 (e->hash32);
		  int p = hjoin_part_of_hash (h64, bs->num_parts);
		  if (newly_alloc_rtf && bs->rtf != NULL)
		    {
		      hjoin_rtf_insert_hash64 (bs->rtf, h64);
		      bs->rtf->n_keys++;
		    }
		  err = hjoin_build_open_spill_part (thread_p, bs, p);
		  if (err != NO_ERROR)
		    {
		      return err;
		    }
		  err = qfile_add_tuple_to_list (thread_p, bs->build_spill[p], hjoin_entry_tuple (e));
		  if (err != NO_ERROR)
		    {
		      return err;
		    }
		  bs->spilled_rows++;
		}
	    }
	  hjoin_ht_destroy (old_ht);
	  bs->ht0 = NULL;
	  bs->resident_parts = 0;
	  bs->part0_evicted = true;
	  newly_alloc_rtf = false;
	  break;
	}

      HJOIN_HT *new_ht = hjoin_ht_create (HJOIN_MIN_BUCKETS);
      if (new_ht == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      new_ht->max_buckets = hjoin_max_buckets_for_limit (bs->mem_limit);

      for (size_t b = 0; b < old_ht->n_buckets; b++)
	{
	  for (HJOIN_ENTRY * e = old_ht->buckets[b]; e != NULL; e = e->next)
	    {
	      UINT64 h64 = hjoin_mix64 (e->hash32);
	      int p = hjoin_part_of_hash (h64, bs->num_parts);

	      if (newly_alloc_rtf && bs->rtf != NULL)
		{
		  hjoin_rtf_insert_hash64 (bs->rtf, h64);
		  bs->rtf->n_keys++;
		}

	      if (p < new_res)
		{
		  err = hjoin_ht_insert_tuple (new_ht, e->hash32, h64, hjoin_entry_tuple (e), e->tuple_size);
		  if (err != NO_ERROR)
		    {
		      hjoin_ht_destroy (new_ht);
		      return err;
		    }
		}
	      else
		{
		  err = hjoin_build_open_spill_part (thread_p, bs, p);
		  if (err != NO_ERROR)
		    {
		      hjoin_ht_destroy (new_ht);
		      return err;
		    }
		  err = qfile_add_tuple_to_list (thread_p, bs->build_spill[p], hjoin_entry_tuple (e));
		  if (err != NO_ERROR)
		    {
		      hjoin_ht_destroy (new_ht);
		      return err;
		    }
		  bs->spilled_rows++;
		}
	    }
	}

      hjoin_ht_destroy (old_ht);
      bs->ht0 = new_ht;
      bs->resident_parts = new_res;
      newly_alloc_rtf = false;
    }

  return NO_ERROR;
}

static int
hjoin_build_init_type_list (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, QFILE_TUPLE_VALUE_TYPE_LIST * dst)
{
  QFILE_TUPLE_VALUE_TYPE_LIST tmp;
  memset (&tmp, 0, sizeof (tmp));
  memset (dst, 0, sizeof (*dst));

  if (qdata_get_valptr_type_list (thread_p, build_xasl->outptr_list, &tmp) != NO_ERROR)
    {
      return ER_FAILED;
    }
  if (qfile_type_list_alloc (dst, tmp.type_cnt, QFILE_TUPLE_HDR_SIZE_FORWARD) != NO_ERROR)
    {
      db_private_free_and_init (thread_p, tmp.domp);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < tmp.type_cnt; i++)
    {
      dst->domp[i] = (TP_DOMAIN *) domain_key_value_domain (tmp.domp[i]);
    }
  db_private_free_and_init (thread_p, tmp.domp);
  qfile_set_layout (dst);
  return NO_ERROR;
}

/*
 * hjoin_num_parts () - partitions of a build: enough for a spilled one to fit the budget, so that Phase 2 joins it in
 *			one pass over its probe rows
 *   input_pages(in): pages of the build's input; 0 when it is not known (a join result, a subquery's rows)
 */
static int
hjoin_num_parts (UINT64 mem_limit, int input_pages)
{
  int parts = HJOIN_DEFAULT_NUM_PARTS;

  if (mem_limit == 0)
    {
      return parts;
    }
  if (input_pages <= 0)
    {
      return HJOIN_MAX_NUM_PARTS;
    }
  while (parts < HJOIN_MAX_NUM_PARTS && (UINT64) input_pages * (UINT64) IO_PAGESIZE > mem_limit * (UINT64) parts)
    {
      parts <<= 1;
    }
  return parts;
}

int
hjoin_build_start (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, QUERY_ID query_id, VAL_DESCR * vd)
{
  HASHBUILD_PROC_NODE *node = &build_xasl->proc.hashbuild;
  HJOIN_BUILD_STATE *bs = NULL;
  int err;

  (void) vd;
  assert (build_xasl->type == HASHBUILD_PROC);
  assert (node->key_cnt > 0 && node->key_domains != NULL);

  hjoin_build_clear (thread_p, build_xasl);

/* *INDENT-OFF* */
  try
    {
      bs = new HJOIN_BUILD_STATE ();
    }
  catch (const std::bad_alloc &)
    {
      bs = NULL;
    }
/* *INDENT-ON* */
  if (bs == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_BUILD_STATE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  bs->query_id = query_id;
  bs->mem_limit = (UINT64) prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);
  int est_pages = 0;
  UINT64 est_build_keys = 0;
  if (build_xasl->spec_list != NULL && build_xasl->spec_list->next == NULL && build_xasl->scan_ptr == NULL)
    {
      ACCESS_SPEC_TYPE *sp = build_xasl->spec_list;
      if (sp->type == TARGET_CLASS && !HFID_IS_NULL (&sp->s.cls_node.hfid))
	{
	  if (file_get_num_user_pages (thread_p, &sp->s.cls_node.hfid.vfid, &est_pages) != NO_ERROR)
	    {
	      er_clear ();
	      est_pages = 0;
	    }
	  if (est_pages > 0)
	    {
	      est_build_keys = (UINT64) est_pages *128ULL;
	    }
	}
      else if (sp->type == TARGET_LIST && sp->s.list_node.xasl_node != NULL
	       && sp->s.list_node.xasl_node->list_id != NULL)
	{
	  QFILE_LIST_ID *lid = sp->s.list_node.xasl_node->list_id;
	  est_pages = lid->page_cnt;
	  est_build_keys = (lid->tuple_cnt > 0) ? (UINT64) lid->tuple_cnt : ((UINT64) MAX (est_pages, 0) * 128ULL);
	}
    }
  bs->num_parts = hjoin_num_parts (bs->mem_limit, est_pages);
  bs->resident_parts = bs->num_parts;
  bs->spilled = false;
  bs->part0_evicted = false;
  bs->key_cnt = node->key_cnt;
  bs->join_type = node->join_type;
  bs->has_during_join_pred = node->has_during_join_pred;
  bs->dedup_keys = ((node->join_type == JOIN_SEMI || node->join_type == JOIN_ANTI) && !node->has_during_join_pred);
  bs->want_rtf = node->want_rtf;
  bs->rtf_live_during_spill = false;
  bs->px_rtf_aborted = false;
  bs->rtf = NULL;
  if (est_build_keys == 0)
    {
      est_build_keys = 65536ULL;
    }
  else
    {
      est_build_keys = MIN (MAX (est_build_keys, 4096ULL), (UINT64) HJOIN_RTF_MAX_BUILD_KEYS);
    }
  bs->px_rtf_word_mask = (UINT64) (hjoin_rtf_words_for_keys (est_build_keys, HJOIN_RTF_MAX_WORDS) - 1);
  bs->px_resident_parts.store (bs->num_parts, std::memory_order_relaxed);
  bs->px_resident_bytes.store (0, std::memory_order_relaxed);
  for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
    {
      bs->px_part_bytes[p].store (0, std::memory_order_relaxed);
    }
  bs->px_finalized = false;
  bs->px_num_threads = 0;
  bs->key_domains = node->key_domains;
  for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
    {
      bs->build_spill[p] = NULL;
      bs->spill_closed[p] = false;
    }
  bs->total_rows = 0;
  bs->null_key_rows = 0;
  bs->spilled_rows = 0;
  bs->tpl_buf = NULL;
  bs->tpl_cap = 0;
  bs->key_conv_buf = NULL;
  bs->cmp_key_buf = NULL;
  bs->finalized = false;

  err = hjoin_build_init_type_list (thread_p, build_xasl, &bs->type_list);
  if (err != NO_ERROR)
    {
      delete bs;
      return err;
    }
  bs->col_cnt = bs->type_list.type_cnt;

  bs->ht0 = hjoin_ht_create (HJOIN_MIN_BUCKETS);
  if (bs->ht0 == NULL)
    {
      free_and_init (bs->type_list.domp);
      delete bs;
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  bs->ht0->max_buckets = hjoin_max_buckets_for_limit (bs->mem_limit);

  bs->key_conv_buf = (DB_VALUE *) calloc (bs->key_cnt, sizeof (DB_VALUE));
  bs->cmp_key_buf = (DB_VALUE *) calloc (bs->key_cnt, sizeof (DB_VALUE));
  if (bs->key_conv_buf == NULL || bs->cmp_key_buf == NULL)
    {
      free_and_init (bs->key_conv_buf);
      free_and_init (bs->cmp_key_buf);
      hjoin_ht_destroy (bs->ht0);
      free_and_init (bs->type_list.domp);
      delete bs;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE) * bs->key_cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < bs->key_cnt; i++)
    {
      db_make_null (&bs->key_conv_buf[i]);
      db_make_null (&bs->cmp_key_buf[i]);
    }

  memset (&node->stats, 0, sizeof (node->stats));
  node->stats.rtf_keys = -1;
  bs->on_trace = thread_is_on_trace (thread_p);
  if (bs->on_trace)
    {
      tsc_getticks (&bs->start_tick);
      bs->start_fetches = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES);
      bs->start_ioreads = perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS);
    }

  node->build_state = bs;
  return NO_ERROR;
}

/*
 * hjoin_build_store_tuple () - a packed build row goes into the table in memory or into the file of its partition
 *   in_filter(in): the row's key is in the runtime filter already
 */
static int
hjoin_build_store_tuple (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs, UINT32 h32, UINT64 h64, char *tpl,
			 UINT32 tpl_size, bool in_filter)
{
  int err = NO_ERROR;

  bs->total_rows++;

  if (bs->rtf_live_during_spill && bs->rtf != NULL)
    {
      if (bs->total_rows > HJOIN_RTF_MAX_BUILD_KEYS)
	{
	  hjoin_rtf_destroy (bs->rtf);
	  bs->rtf = NULL;
	  bs->rtf_live_during_spill = false;
	}
      else if (!in_filter)
	{
	  hjoin_rtf_insert_hash64 (bs->rtf, h64);
	  bs->rtf->n_keys++;
	}
    }

  if (!bs->spilled)
    {
      err = hjoin_ht_insert_tuple (bs->ht0, h32, h64, tpl, tpl_size);
      if (err == NO_ERROR && bs->mem_limit > 0 && bs->ht0->resident_bytes > bs->mem_limit)
	{
	  err = hjoin_build_shrink_resident (thread_p, bs);
	}
    }
  else
    {
      int p = hjoin_part_of_hash (h64, bs->num_parts);
      if (p < bs->resident_parts && bs->ht0 != NULL)
	{
	  err = hjoin_ht_insert_tuple (bs->ht0, h32, h64, tpl, tpl_size);
	  if (err == NO_ERROR && bs->mem_limit > 0 && bs->ht0->resident_bytes > bs->mem_limit)
	    {
	      err = hjoin_build_shrink_resident (thread_p, bs);
	    }
	}
      else
	{
	  err = hjoin_build_open_spill_part (thread_p, bs, p);
	  if (err == NO_ERROR)
	    {
	      err = qfile_add_tuple_to_list (thread_p, bs->build_spill[p], tpl);
	      if (err == NO_ERROR)
		{
		  bs->spilled_rows++;
		}
	    }
	}
    }

  return err;
}

int
hjoin_build_insert_row (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl, VAL_DESCR * vd)
{
  HASHBUILD_PROC_NODE *node = &build_xasl->proc.hashbuild;
  HJOIN_BUILD_STATE *bs = node->build_state;
  REGU_VARIABLE_LIST valptrp;
  DB_VALUE *vals_stack[HJOIN_STACK_COLS];
  DB_VALUE **vals = vals_stack;
  const DB_VALUE *key_ptrs_stack[HJOIN_RTF_MAX_KEYS];
  const DB_VALUE **key_ptrs = key_ptrs_stack;
  int col_cnt = bs->col_cnt;
  int err = NO_ERROR;
  UINT32 h32 = 0;
  UINT64 h64 = 0;
  UINT32 tpl_size = 0;

  if (col_cnt > HJOIN_STACK_COLS)
    {
      vals = (DB_VALUE **) malloc (sizeof (DB_VALUE *) * col_cnt);
      if (vals == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * col_cnt);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  if (bs->key_cnt > HJOIN_RTF_MAX_KEYS)
    {
      key_ptrs = (const DB_VALUE **) malloc (sizeof (DB_VALUE *) * bs->key_cnt);
      if (key_ptrs == NULL)
	{
	  if (vals != vals_stack)
	    {
	      free (vals);
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * bs->key_cnt);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  /* 1. Evaluate build keys [0..key_cnt-1] first; drop NULL-key build rows immediately. */
  valptrp = build_xasl->outptr_list->valptrp;
  for (int i = 0; i < bs->key_cnt; valptrp = valptrp->next)
    {
      assert (valptrp != NULL);
      if (REGU_VARIABLE_IS_FLAGED (&valptrp->value, REGU_VARIABLE_HIDDEN_COLUMN))
	{
	  continue;
	}
      if (fetch_peek_dbval (thread_p, &valptrp->value, vd, NULL, NULL, NULL, &vals[i]) != NO_ERROR)
	{
	  err = ER_FAILED;
	  goto cleanup;
	}
      int rc = hjoin_convert_key_value (&bs->key_domains[i], false, vals[i], &bs->key_conv_buf[i], &key_ptrs[i]);
      if (rc < 0)
	{
	  err = ER_FAILED;
	  goto cleanup;
	}
      if (rc == 0)
	{
	  bs->null_key_rows++;
	  goto cleanup;
	}
      i++;
    }

  h32 = hjoin_hash_key_values (key_ptrs, bs->key_cnt);
  h64 = hjoin_mix64 (h32);

  /* 2. SEMI/ANTI without during_join_pred: deduplicate keys while in-memory. */
  if (bs->dedup_keys && !bs->spilled && bs->ht0 != NULL && bs->ht0->n_entries > 0)
    {
      size_t b = hjoin_bucket_idx (h64, bs->ht0->bucket_bits);
      for (HJOIN_ENTRY * e = bs->ht0->buckets[b]; e != NULL; e = e->next)
	{
	  if (e->hash32 != h32)
	    {
	      continue;
	    }
	  /* Compare candidate build tuple keys against converted keys of this row. */
	  DB_VALUE cur_keys_stack[HJOIN_RTF_MAX_KEYS];
	  DB_VALUE *cur_keys = (bs->key_cnt <= HJOIN_RTF_MAX_KEYS) ? cur_keys_stack : NULL;
	  if (cur_keys == NULL)
	    {
	      cur_keys = (DB_VALUE *) malloc (sizeof (DB_VALUE) * bs->key_cnt);
	      if (cur_keys == NULL)
		{
		  err = ER_OUT_OF_VIRTUAL_MEMORY;
		  goto cleanup;
		}
	    }
	  for (int k = 0; k < bs->key_cnt; k++)
	    {
	      cur_keys[k] = *key_ptrs[k];
	    }
	  int eq = hjoin_tuple_keys_equal (&bs->type_list, hjoin_entry_tuple (e), bs->key_domains, bs->key_cnt,
					   cur_keys, bs->cmp_key_buf);
	  if (cur_keys != cur_keys_stack)
	    {
	      free (cur_keys);
	    }
	  if (eq < 0)
	    {
	      err = ER_FAILED;
	      goto cleanup;
	    }
	  if (eq > 0)
	    {
	      goto cleanup;
	    }
	}
    }

  /* 3. Evaluate remaining payload columns [key_cnt..col_cnt-1] and pack MinimalTuple. */
  for (int i = bs->key_cnt; i < col_cnt; valptrp = valptrp->next)
    {
      assert (valptrp != NULL);
      if (REGU_VARIABLE_IS_FLAGED (&valptrp->value, REGU_VARIABLE_HIDDEN_COLUMN))
	{
	  continue;
	}
      if (fetch_peek_dbval (thread_p, &valptrp->value, vd, NULL, NULL, NULL, &vals[i]) != NO_ERROR)
	{
	  err = ER_FAILED;
	  goto cleanup;
	}
      i++;
    }

  tpl_size = 0;
  err = hjoin_pack_values_to_buf (&bs->type_list, vals, col_cnt, &bs->tpl_buf, &bs->tpl_cap, &tpl_size);
  if (err != NO_ERROR)
    {
      goto cleanup;
    }

  err = hjoin_build_store_tuple (thread_p, bs, h32, h64, bs->tpl_buf, tpl_size, false);

cleanup:
  if (bs->key_conv_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  hjoin_clear_val_fast (&bs->key_conv_buf[i]);
	}
    }
  if (key_ptrs != key_ptrs_stack)
    {
      free (key_ptrs);
    }
  if (vals != vals_stack)
    {
      free (vals);
    }
  return err;
}

int
hjoin_build_end (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl)
{
  HASHBUILD_PROC_NODE *node = &build_xasl->proc.hashbuild;
  HJOIN_BUILD_STATE *bs = node->build_state;

  if (bs == NULL || bs->finalized)
    {
      return NO_ERROR;
    }
  bs->finalized = true;

  /* Close any build spill partition list files so Phase 2 can scan them. */
  UINT32 spilled_parts = 0;
  for (int p = 0; p < bs->num_parts; p++)
    {
      if (bs->build_spill[p] != NULL)
	{
	  if (!bs->spill_closed[p])
	    {
	      qfile_close_list (thread_p, bs->build_spill[p]);
	      bs->spill_closed[p] = true;
	    }
	  if (bs->build_spill[p]->tuple_cnt > 0)
	    {
	      spilled_parts++;
	    }
	}
      else if (!bs->extra_build_spill[p].empty ())
	{
	  spilled_parts++;
	}
    }

  free_and_init (bs->tpl_buf);
  bs->tpl_cap = 0;
  if (bs->key_conv_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  pr_clear_value (&bs->key_conv_buf[i]);
	}
      free_and_init (bs->key_conv_buf);
    }
  if (bs->cmp_key_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  pr_clear_value (&bs->cmp_key_buf[i]);
	}
      free_and_init (bs->cmp_key_buf);
    }

  /* Build Blocked Bloom RTF after in-memory build finishes (when not already populated live or aborted in parallel). */
  if (!bs->px_rtf_aborted && bs->want_rtf && bs->rtf == NULL && !bs->spilled && bs->ht0 != NULL
      && bs->ht0->n_entries > 0 && bs->ht0->n_entries <= HJOIN_RTF_MAX_BUILD_KEYS)
    {
      size_t rtf_words = hjoin_rtf_words_for_keys (bs->ht0->n_entries, HJOIN_RTF_MAX_WORDS);
      bs->rtf = hjoin_rtf_alloc (rtf_words);
      if (bs->rtf != NULL)
	{
	  for (size_t b = 0; b < bs->ht0->n_buckets; b++)
	    {
	      for (HJOIN_ENTRY * e = bs->ht0->buckets[b]; e != NULL; e = e->next)
		{
		  hjoin_rtf_insert_hash64 (bs->rtf, hjoin_mix64 (e->hash32));
		  bs->rtf->n_keys++;
		}
	    }
	}
      else
	{
	  /* RTF OOM is non-fatal: clear error and continue without RTF. */
	  er_clear ();
	}
    }

  HASHBUILD_STATS *st = &node->stats;
  st->build_rows = bs->total_rows;
  st->null_key_rows = bs->null_key_rows;
  st->resident_rows = (bs->ht0 != NULL) ? bs->ht0->n_entries : 0;
  st->resident_bytes = (bs->ht0 != NULL) ? bs->ht0->resident_bytes : 0;
  st->spilled_rows = bs->spilled_rows;
  st->spilled_parts = spilled_parts;
  st->num_parallel_threads = bs->px_num_threads;
  st->part0_evicted = bs->part0_evicted;
  st->rtf_keys = (bs->rtf != NULL) ? (INT64) bs->rtf->n_keys : -1;

  if (bs->on_trace)
    {
      TSC_TICKS end_tick;
      TSCTIMEVAL tv_diff;
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&tv_diff, end_tick, bs->start_tick);
      TSC_ADD_TIMEVAL (st->elapsed_time, tv_diff);
      st->fetches += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_FETCHES) - bs->start_fetches;
      st->ioreads += perfmon_get_from_statistic (thread_p, PSTAT_PB_NUM_IOREADS) - bs->start_ioreads;
    }

  return NO_ERROR;
}

void
hjoin_build_clear (THREAD_ENTRY * thread_p, XASL_NODE * build_xasl)
{
  if (build_xasl == NULL || build_xasl->type != HASHBUILD_PROC)
    {
      return;
    }
  HJOIN_BUILD_STATE *bs = build_xasl->proc.hashbuild.build_state;
  if (bs == NULL)
    {
      return;
    }

  for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
    {
      if (bs->build_spill[p] != NULL)
	{
	  if (!bs->spill_closed[p])
	    {
	      qfile_close_list (thread_p, bs->build_spill[p]);
	      bs->spill_closed[p] = true;
	    }
	  qfile_destroy_list (thread_p, bs->build_spill[p]);
	  QFILE_FREE_AND_INIT_LIST_ID (bs->build_spill[p]);
	}
/* *INDENT-OFF* */
      for (QFILE_LIST_ID * extra : bs->extra_build_spill[p])
	{
	  if (extra != NULL)
	    {
	      qfile_destroy_list (thread_p, extra);
	      QFILE_FREE_AND_INIT_LIST_ID (extra);
	    }
	}
/* *INDENT-ON* */
      bs->extra_build_spill[p].clear ();
    }

  hjoin_rtf_destroy (bs->rtf);
  bs->rtf = NULL;
  hjoin_ht_destroy (bs->ht0);
  bs->ht0 = NULL;
  free_and_init (bs->tpl_buf);

  if (bs->key_conv_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  pr_clear_value (&bs->key_conv_buf[i]);
	}
      free_and_init (bs->key_conv_buf);
    }
  if (bs->cmp_key_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  pr_clear_value (&bs->cmp_key_buf[i]);
	}
      free_and_init (bs->cmp_key_buf);
    }

  free_and_init (bs->type_list.domp);
  delete bs;
  build_xasl->proc.hashbuild.build_state = NULL;
}

/*
 * ============================================================================
 * Parallel 2-Wave Radix Build (Wave B1 worker slabs -> barrier -> Wave B2 lock-free slice insert)
 * ============================================================================
 */

typedef struct hjoin_px_build_worker HJOIN_PX_BUILD_WORKER;
struct hjoin_px_build_worker
{
  HJOIN_BUILD_STATE *shared;
  QUERY_ID query_id;
  int key_cnt;
  int col_cnt;

  HJOIN_ARENA_CHUNK *radix_chunks[HJOIN_RADIX_SLICES];
  size_t radix_counts[HJOIN_RADIX_SLICES];
  size_t radix_bytes;
  UINT64 uncharged_bytes;
  UINT64 uncharged_part_bytes[HJOIN_MAX_NUM_PARTS];

  QFILE_LIST_ID *w_build_spill[HJOIN_MAX_NUM_PARTS];
  HJOIN_RUNTIME_FILTER *w_rtf;

  DB_VALUE *key_conv_buf;
  char *spill_tpl_buf;
  size_t spill_tpl_cap;

  UINT64 local_rows;
  UINT64 local_null_rows;
  UINT64 local_spilled_rows;
  bool finished;
  bool append;			/* every row goes to the worker's own partition files: the leader adds them to a build
				 * that already holds rows */
};

static char *
hjoin_px_radix_alloc (HJOIN_ARENA_CHUNK ** head, size_t * total_bytes, size_t bytes)
{
  size_t aligned = DB_ALIGN (bytes, 8);
  HJOIN_ARENA_CHUNK *c = *head;

  if (c == NULL || c->cap - c->used < aligned)
    {
      size_t cap = MAX ((size_t) HJOIN_SMALL_CHUNK_BYTES, aligned);
      if (c != NULL && c->cap < HJOIN_MAX_CHUNK_BYTES)
	{
	  cap = MAX (MIN (c->cap * 2, (size_t) HJOIN_MAX_CHUNK_BYTES), aligned);
	}
      c = (HJOIN_ARENA_CHUNK *) malloc (sizeof (HJOIN_ARENA_CHUNK) + cap);
      if (c == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_ARENA_CHUNK) + cap);
	  return NULL;
	}
      c->next = *head;
      c->cap = cap;
      c->used = 0;
      *head = c;
      *total_bytes += sizeof (HJOIN_ARENA_CHUNK);
    }

  char *ptr = hjoin_chunk_data (c) + c->used;
  c->used += aligned;
  *total_bytes += aligned;
  return ptr;
}

/* *INDENT-OFF* */
static inline void
hjoin_atomic_fetch_min (std::atomic<int> & target, int val)
{
  int cur = target.load (std::memory_order_acquire);
  while (cur > val && !target.compare_exchange_weak (cur, val, std::memory_order_acq_rel, std::memory_order_acquire))
    {
    }
}
/* *INDENT-ON* */

HJOIN_PX_BUILD_WORKER *
hjoin_px_build_worker_create (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl, XASL_NODE * clone_build_xasl,
			      QUERY_ID query_id, bool append)
{
  (void) thread_p;
  (void) clone_build_xasl;
  HJOIN_BUILD_STATE *bs = orig_build_xasl->proc.hashbuild.build_state;
  assert (bs != NULL);

  HJOIN_PX_BUILD_WORKER *w = (HJOIN_PX_BUILD_WORKER *) calloc (1, sizeof (HJOIN_PX_BUILD_WORKER));
  if (w == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_PX_BUILD_WORKER));
      return NULL;
    }

  w->shared = bs;
  w->query_id = query_id;
  w->key_cnt = bs->key_cnt;
  w->col_cnt = bs->col_cnt;
  w->append = append;

  w->key_conv_buf = (DB_VALUE *) calloc (w->key_cnt, sizeof (DB_VALUE));
  if (w->key_conv_buf == NULL)
    {
      free (w);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE) * w->key_cnt);
      return NULL;
    }
  for (int i = 0; i < w->key_cnt; i++)
    {
      db_make_null (&w->key_conv_buf[i]);
    }

  if (append ? (bs->rtf != NULL) : bs->want_rtf)
    {
      size_t n_words = (bs->px_rtf_word_mask > 0) ? (size_t) (bs->px_rtf_word_mask + 1) : 16384;
      if (append)
	{
	  /* merged into the filter the build already has */
	  n_words = (size_t) (bs->rtf->word_mask + 1);
	}
      w->w_rtf = hjoin_rtf_alloc (n_words);
      if (w->w_rtf == NULL)
	{
	  /* RTF OOM is non-fatal: clear error and continue without worker RTF. */
	  er_clear ();
	}
    }

  return w;
}

int
hjoin_px_build_worker_insert (THREAD_ENTRY * thread_p, HJOIN_PX_BUILD_WORKER * w, XASL_NODE * clone_build_xasl,
			      VAL_DESCR * vd)
{
  HJOIN_BUILD_STATE *bs = w->shared;
  OUTPTR_LIST *outptr_list = clone_build_xasl->outptr_list;
  DB_VALUE *vals_stack[HJOIN_STACK_COLS];
  DB_VALUE **vals = vals_stack;
  const DB_VALUE *key_ptrs_stack[HJOIN_STACK_COLS];
  const DB_VALUE **key_ptrs = key_ptrs_stack;
  int key_cnt = w->key_cnt;
  int col_cnt = w->col_cnt;
  int err = NO_ERROR;
  UINT32 h32;
  UINT64 h64;
  UINT32 tpl_size = 0;

  if (col_cnt > HJOIN_STACK_COLS)
    {
      vals = (DB_VALUE **) malloc (sizeof (DB_VALUE *) * col_cnt);
      key_ptrs = (const DB_VALUE **) malloc (sizeof (DB_VALUE *) * key_cnt);
      if (vals == NULL || key_ptrs == NULL)
	{
	  free (vals);
	  free (key_ptrs);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * col_cnt);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  REGU_VARIABLE_LIST r = outptr_list->valptrp;
  int idx = 0;
  while (r != NULL && idx < key_cnt)
    {
      if (unlikely (r->value.flags & REGU_VARIABLE_HIDDEN_COLUMN))
	{
	  r = r->next;
	  continue;
	}
      if (fetch_peek_dbval (thread_p, &r->value, vd, NULL, NULL, NULL, &vals[idx]) != NO_ERROR)
	{
	  err = ER_FAILED;
	  goto cleanup;
	}
      int conv_rc = hjoin_convert_key_value (&bs->key_domains[idx], false, vals[idx], &w->key_conv_buf[idx],
					     &key_ptrs[idx]);
      if (conv_rc < 0)
	{
	  err = ER_FAILED;
	  goto cleanup;
	}
      if (conv_rc == 0)
	{
	  w->local_null_rows++;
	  goto cleanup;
	}
      idx++;
      r = r->next;
    }

  h32 = hjoin_hash_key_values (key_ptrs, key_cnt);
  h64 = hjoin_mix64 (h32);

  while (r != NULL && idx < col_cnt)
    {
      if (unlikely (r->value.flags & REGU_VARIABLE_HIDDEN_COLUMN))
	{
	  r = r->next;
	  continue;
	}
      if (fetch_peek_dbval (thread_p, &r->value, vd, NULL, NULL, NULL, &vals[idx]) != NO_ERROR)
	{
	  err = ER_FAILED;
	  goto cleanup;
	}
      idx++;
      r = r->next;
    }

  err = hjoin_pack_values_to_buf (&bs->type_list, vals, col_cnt, &w->spill_tpl_buf, &w->spill_tpl_cap, &tpl_size);
  if (err != NO_ERROR)
    {
      goto cleanup;
    }

  w->local_rows++;

  if (w->w_rtf != NULL)
    {
      hjoin_rtf_insert_hash64 (w->w_rtf, h64);
      w->w_rtf->n_keys++;
    }

  {
    int res_parts = bs->px_resident_parts.load (std::memory_order_acquire);
    int p = hjoin_part_of_hash (h64, bs->num_parts);

    if (!w->append && p < res_parts)
      {
	size_t slice = hjoin_radix_slice (h64);
	size_t rec_bytes = sizeof (HJOIN_ENTRY) + tpl_size;
	size_t prev_bytes = w->radix_bytes;
	char *dst = hjoin_px_radix_alloc (&w->radix_chunks[slice], &w->radix_bytes, rec_bytes);
	if (dst == NULL)
	  {
	    err = ER_OUT_OF_VIRTUAL_MEMORY;
	    goto cleanup;
	  }
	HJOIN_ENTRY *hdr = (HJOIN_ENTRY *) dst;
	hdr->next = NULL;
	hdr->hash32 = h32;
	hdr->tuple_size = tpl_size;
	memcpy (hjoin_entry_tuple (hdr), w->spill_tpl_buf, tpl_size);
	w->radix_counts[slice]++;

	UINT64 delta = (UINT64) (w->radix_bytes - prev_bytes) + (UINT64) sizeof (HJOIN_ENTRY *);
	w->uncharged_bytes += delta;
	w->uncharged_part_bytes[p] += delta;
	if (w->uncharged_bytes >= HJOIN_PX_BUDGET_BATCH_BYTES)
	  {
	    bs->px_resident_bytes.fetch_add (w->uncharged_bytes, std::memory_order_relaxed);
	    w->uncharged_bytes = 0;
	    for (int q = 0; q < bs->num_parts; q++)
	      {
		if (w->uncharged_part_bytes[q] > 0)
		  {
		    bs->px_part_bytes[q].fetch_add (w->uncharged_part_bytes[q], std::memory_order_relaxed);
		    w->uncharged_part_bytes[q] = 0;
		  }
	      }
	    if (bs->mem_limit > 0)
	      {
		int cur_res = bs->px_resident_parts.load (std::memory_order_acquire);
		while (cur_res > 0)
		  {
		    UINT64 live_res = 0;
		    for (int q = 0; q < cur_res; q++)
		      {
			live_res += bs->px_part_bytes[q].load (std::memory_order_relaxed);
		      }
		    if (live_res <= bs->mem_limit)
		      {
			break;
		      }
		    int next_res = (cur_res > 1) ? (cur_res / 2) : 0;
		    hjoin_atomic_fetch_min (bs->px_resident_parts, next_res);
		    cur_res = bs->px_resident_parts.load (std::memory_order_acquire);
		  }
	      }
	  }
      }
    else
      {
	if (w->w_build_spill[p] == NULL)
	  {
	    w->w_build_spill[p] = qfile_open_list (thread_p, &bs->type_list, NULL, w->query_id,
						   QFILE_FLAG_ALL | QFILE_FLAG_NO_MEMBUF, NULL);
	    if (w->w_build_spill[p] == NULL)
	      {
		err = ER_FAILED;
		goto cleanup;
	      }
	  }
	err = qfile_add_tuple_to_list (thread_p, w->w_build_spill[p], w->spill_tpl_buf);
	if (err != NO_ERROR)
	  {
	    goto cleanup;
	  }
	w->local_spilled_rows++;
      }
  }

cleanup:
  for (int i = 0; i < key_cnt; i++)
    {
      hjoin_clear_val_fast (&w->key_conv_buf[i]);
    }
  if (vals != vals_stack)
    {
      free (vals);
      free (key_ptrs);
    }
  return err;
}

void
hjoin_px_build_worker_finish (THREAD_ENTRY * thread_p, HJOIN_PX_BUILD_WORKER * w, bool has_error)
{
  if (w == NULL || w->finished)
    {
      return;
    }
  w->finished = true;

  for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
    {
      if (w->w_build_spill[p] != NULL)
	{
	  qfile_close_list (thread_p, w->w_build_spill[p]);
	  if (has_error)
	    {
	      qfile_destroy_list (thread_p, w->w_build_spill[p]);
	      QFILE_FREE_AND_INIT_LIST_ID (w->w_build_spill[p]);
	    }
	}
    }

  free_and_init (w->spill_tpl_buf);
  w->spill_tpl_cap = 0;
  if (w->key_conv_buf != NULL)
    {
      for (int i = 0; i < w->key_cnt; i++)
	{
	  pr_clear_value (&w->key_conv_buf[i]);
	}
      free_and_init (w->key_conv_buf);
    }
}

void
hjoin_px_build_workers_destroy (THREAD_ENTRY * thread_p, HJOIN_PX_BUILD_WORKER ** workers, int n_workers)
{
  if (workers == NULL)
    {
      return;
    }
  for (int i = 0; i < n_workers; i++)
    {
      HJOIN_PX_BUILD_WORKER *w = workers[i];
      if (w == NULL)
	{
	  continue;
	}
      for (int r = 0; r < HJOIN_RADIX_SLICES; r++)
	{
	  hjoin_free_chunks (w->radix_chunks[r]);
	  w->radix_chunks[r] = NULL;
	}
      hjoin_rtf_destroy (w->w_rtf);
      w->w_rtf = NULL;
      for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
	{
	  if (w->w_build_spill[p] != NULL)
	    {
	      qfile_close_list (thread_p, w->w_build_spill[p]);
	      qfile_destroy_list (thread_p, w->w_build_spill[p]);
	      QFILE_FREE_AND_INIT_LIST_ID (w->w_build_spill[p]);
	    }
	}
      free_and_init (w->spill_tpl_buf);
      if (w->key_conv_buf != NULL)
	{
	  for (int k = 0; k < w->key_cnt; k++)
	    {
	      pr_clear_value (&w->key_conv_buf[k]);
	    }
	  free_and_init (w->key_conv_buf);
	}
      free (w);
      workers[i] = NULL;
    }
}

struct hjoin_wave_b2_ctx
{
  HJOIN_HT *ht;
  HJOIN_PX_BUILD_WORKER **workers;
  int n_workers;
  bool spilled;
  int num_parts;
  int resident_parts;
/* *INDENT-OFF* */
  std::atomic<int> next_slice;
/* *INDENT-ON* */
};

static void
hjoin_wave_b2_run_slice (hjoin_wave_b2_ctx * ctx, int slice)
{
  HJOIN_HT *ht = ctx->ht;

  for (int wi = 0; wi < ctx->n_workers; wi++)
    {
      HJOIN_PX_BUILD_WORKER *w = ctx->workers[wi];
      if (w == NULL)
	{
	  continue;
	}
      for (HJOIN_ARENA_CHUNK * c = w->radix_chunks[slice]; c != NULL; c = c->next)
	{
	  size_t off = 0;
	  char *base = hjoin_chunk_data (c);
	  while (off < c->used)
	    {
	      HJOIN_ENTRY *e = (HJOIN_ENTRY *) (base + off);
	      off += DB_ALIGN (sizeof (HJOIN_ENTRY) + e->tuple_size, 8);

	      UINT64 h64 = hjoin_mix64 (e->hash32);
	      if (ctx->spilled && hjoin_part_of_hash (h64, ctx->num_parts) >= ctx->resident_parts)
		{
		  continue;
		}

	      size_t b = hjoin_bucket_idx (h64, ht->bucket_bits);
	      e->next = ht->buckets[b];
	      ht->buckets[b] = e;
	    }
	}
    }
}

#if defined (SERVER_MODE)
/* *INDENT-OFF* */
class hjoin_wave_b2_task : public cubthread::entry_task
{
public:
  hjoin_wave_b2_task (hjoin_wave_b2_ctx * ctx, parallel_query::worker_manager * wm)
    : m_ctx (ctx), m_wm (wm)
  {
  }
  void execute (cubthread::entry & thread_ref) override
  {
    (void) thread_ref;
    for (;;)
      {
	int s = m_ctx->next_slice.fetch_add (1, std::memory_order_relaxed);
	if (s >= HJOIN_RADIX_SLICES)
	  {
	    break;
	  }
	hjoin_wave_b2_run_slice (m_ctx, s);
      }
  }
  void retire () override
  {
    m_wm->pop_task ();
    this->~hjoin_wave_b2_task ();
    free (this);
  }
private:
  hjoin_wave_b2_ctx *m_ctx;
  parallel_query::worker_manager *m_wm;
};
#endif /* SERVER_MODE */

int
hjoin_px_build_leader_finalize (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl, HJOIN_PX_BUILD_WORKER ** workers,
				int n_workers, void *px_worker_manager_p)
{
  HASHBUILD_PROC_NODE *node = &orig_build_xasl->proc.hashbuild;
  HJOIN_BUILD_STATE *bs = node->build_state;
  int err = NO_ERROR;

  assert (bs != NULL);

  hjoin_ht_destroy (bs->ht0);
  bs->ht0 = NULL;

  int res_parts = bs->px_resident_parts.load (std::memory_order_acquire);
  bs->px_num_threads = (UINT32) MAX (n_workers, 1);

  size_t total_res_rows = 0;
  size_t total_res_bytes = 0;
  bool all_workers_have_rtf = bs->want_rtf;

  /* 1. Merge counts, OR-merge Blocked Bloom RTFs, and O(1) push worker spill lists. */
  for (int wi = 0; wi < n_workers; wi++)
    {
      HJOIN_PX_BUILD_WORKER *w = workers[wi];
      if (w == NULL)
	{
	  continue;
	}
      bs->total_rows += w->local_rows;
      bs->null_key_rows += w->local_null_rows;
      bs->spilled_rows += w->local_spilled_rows;
      total_res_bytes += w->radix_bytes;

      if (w->w_rtf == NULL && w->local_rows > 0)
	{
	  /* A worker hit RTF OOM so its keys are absent from RTF: discard RTF to prevent false negatives. */
	  all_workers_have_rtf = false;
	}

      for (int p = 0; p < bs->num_parts; p++)
	{
	  if (w->w_build_spill[p] == NULL)
	    {
	      continue;
	    }
	  assert (p >= res_parts);
	  if (w->w_build_spill[p]->tuple_cnt == 0)
	    {
	      qfile_destroy_list (thread_p, w->w_build_spill[p]);
	      QFILE_FREE_AND_INIT_LIST_ID (w->w_build_spill[p]);
	      continue;
	    }
	  try
	    {
	      bs->extra_build_spill[p].push_back (w->w_build_spill[p]);
	    }
	  catch (const std::bad_alloc &)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QFILE_LIST_ID *));
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  w->w_build_spill[p] = NULL;
	}
    }

  if (all_workers_have_rtf && bs->total_rows > 0 && bs->total_rows <= HJOIN_RTF_MAX_BUILD_KEYS)
    {
      for (int wi = 0; wi < n_workers; wi++)
	{
	  HJOIN_PX_BUILD_WORKER *w = workers[wi];
	  if (w == NULL || w->w_rtf == NULL)
	    {
	      continue;
	    }
	  if (bs->rtf == NULL)
	    {
	      bs->rtf = w->w_rtf;
	      w->w_rtf = NULL;
	    }
	  else
	    {
	      assert (bs->rtf->word_mask == w->w_rtf->word_mask);
	      size_t nw = (size_t) (bs->rtf->word_mask + 1);
	      for (size_t i = 0; i < nw; i++)
		{
		  bs->rtf->words[i] |= w->w_rtf->words[i];
		}
	      bs->rtf->n_keys += w->w_rtf->n_keys;
	      hjoin_rtf_destroy (w->w_rtf);
	      w->w_rtf = NULL;
	    }
	}
      if (bs->rtf != NULL)
	{
	  /* Keep RTF live so any Phase 2 rows inserted from a nested spilled probe update bs->rtf too. */
	  bs->rtf_live_during_spill = true;
	}
    }
  else
    {
      if (!all_workers_have_rtf || bs->total_rows > HJOIN_RTF_MAX_BUILD_KEYS)
	{
	  bs->px_rtf_aborted = true;
	}
      hjoin_rtf_destroy (bs->rtf);
      bs->rtf = NULL;
    }

  /* 2. Check exact resident budget across radix slabs; shrink res_parts by halves if slabs exceed mem_limit. */
  if (bs->mem_limit > 0 && res_parts > 0)
    {
      size_t raw_rows = 0;
      for (int wi = 0; wi < n_workers; wi++)
	{
	  HJOIN_PX_BUILD_WORKER *w = workers[wi];
	  if (w == NULL)
	    {
	      continue;
	    }
	  for (int s = 0; s < HJOIN_RADIX_SLICES; s++)
	    {
	      raw_rows += w->radix_counts[s];
	    }
	}
      size_t est_buckets = hjoin_next_pow2 (MAX (raw_rows, (size_t) HJOIN_MIN_BUCKETS));
      if (res_parts < bs->num_parts || total_res_bytes + est_buckets * sizeof (HJOIN_ENTRY *) > bs->mem_limit)
	{
	  size_t part_rows[HJOIN_MAX_NUM_PARTS] = { 0 };
	  size_t part_bytes[HJOIN_MAX_NUM_PARTS] = { 0 };
	  for (int wi = 0; wi < n_workers; wi++)
	    {
	      HJOIN_PX_BUILD_WORKER *w = workers[wi];
	      if (w == NULL)
		{
		  continue;
		}
	      for (int s = 0; s < HJOIN_RADIX_SLICES; s++)
		{
		  for (HJOIN_ARENA_CHUNK * c = w->radix_chunks[s]; c != NULL; c = c->next)
		    {
		      size_t off = 0;
		      char *base = hjoin_chunk_data (c);
		      while (off < c->used)
			{
			  HJOIN_ENTRY *e = (HJOIN_ENTRY *) (base + off);
			  size_t rec = DB_ALIGN (sizeof (HJOIN_ENTRY) + e->tuple_size, 8);
			  off += rec;
			  int p = hjoin_part_of_hash (hjoin_mix64 (e->hash32), bs->num_parts);
			  part_rows[p]++;
			  part_bytes[p] += rec;
			}
		    }
		}
	    }
	  while (res_parts > 0)
	    {
	      size_t r_rows = 0;
	      size_t r_bytes = 0;
	      for (int p = 0; p < res_parts; p++)
		{
		  r_rows += part_rows[p];
		  r_bytes += part_bytes[p];
		}
	      size_t nb = hjoin_next_pow2 (MAX (r_rows, (size_t) HJOIN_MIN_BUCKETS));
	      if (r_bytes + nb * sizeof (HJOIN_ENTRY *) <= bs->mem_limit)
		{
		  break;
		}
	      res_parts = (res_parts <= 1) ? 0 : (res_parts / 2);
	    }
	}
    }

  bool spilled = (res_parts < bs->num_parts);
  bs->resident_parts = res_parts;
  bs->spilled = spilled;
  bs->part0_evicted = (res_parts == 0);

  /* 3. If spilled, flush pre-spill non-resident radix records to bs->build_spill[p] (keep lists open for Phase 2). */
  if (spilled)
    {
      total_res_bytes = 0;
      for (int wi = 0; wi < n_workers && err == NO_ERROR; wi++)
	{
	  HJOIN_PX_BUILD_WORKER *w = workers[wi];
	  if (w == NULL)
	    {
	      continue;
	    }
	  for (int s = 0; s < HJOIN_RADIX_SLICES && err == NO_ERROR; s++)
	    {
	      for (HJOIN_ARENA_CHUNK * c = w->radix_chunks[s]; c != NULL && err == NO_ERROR; c = c->next)
		{
		  size_t off = 0;
		  char *base = hjoin_chunk_data (c);
		  while (off < c->used)
		    {
		      HJOIN_ENTRY *e = (HJOIN_ENTRY *) (base + off);
		      size_t rec = DB_ALIGN (sizeof (HJOIN_ENTRY) + e->tuple_size, 8);
		      off += rec;

		      int p = hjoin_part_of_hash (hjoin_mix64 (e->hash32), bs->num_parts);
		      if (p < res_parts)
			{
			  total_res_rows++;
			  total_res_bytes += rec;
			}
		      else
			{
			  err = hjoin_build_open_spill_part (thread_p, bs, p);
			  if (err != NO_ERROR)
			    {
			      break;
			    }
			  err = qfile_add_tuple_to_list (thread_p, bs->build_spill[p], hjoin_entry_tuple (e));
			  if (err != NO_ERROR)
			    {
			      break;
			    }
			  bs->spilled_rows++;
			}
		    }
		}
	    }
	}
      if (err != NO_ERROR)
	{
	  return err;
	}
    }
  else
    {
      for (int wi = 0; wi < n_workers; wi++)
	{
	  HJOIN_PX_BUILD_WORKER *w = workers[wi];
	  if (w == NULL)
	    {
	      continue;
	    }
	  for (int s = 0; s < HJOIN_RADIX_SLICES; s++)
	    {
	      total_res_rows += w->radix_counts[s];
	    }
	}
    }

  /* 4. Build shared HT[0] in place via Wave B2 disjoint slice linking (or empty HT if res_parts > 0 for Phase 2). */
  if (res_parts > 0 && total_res_rows > 0)
    {
      size_t n_buckets = hjoin_next_pow2 (MAX (total_res_rows, (size_t) HJOIN_MIN_BUCKETS));
      size_t max_b = hjoin_max_buckets_for_limit (bs->mem_limit);
      if (max_b > 0 && n_buckets > max_b)
	{
	  n_buckets = max_b;
	}
      HJOIN_HT *ht = hjoin_ht_create (n_buckets);
      if (ht == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      ht->max_buckets = max_b;
      ht->n_entries = total_res_rows;
      ht->resident_bytes += total_res_bytes;

      hjoin_wave_b2_ctx ctx;
      ctx.ht = ht;
      ctx.workers = workers;
      ctx.n_workers = n_workers;
      ctx.spilled = spilled;
      ctx.num_parts = bs->num_parts;
      ctx.resident_parts = res_parts;
      ctx.next_slice.store (0, std::memory_order_relaxed);

#if defined (SERVER_MODE)
      auto *wm = static_cast<parallel_query::worker_manager *> (px_worker_manager_p);
      if (wm != nullptr && wm->get_reserved_workers () > 1 && total_res_rows >= HJOIN_PX_WAVE_B2_THRESHOLD)
	{
	  int b2_workers = MIN (wm->get_reserved_workers (), HJOIN_RADIX_SLICES);
	  for (int t = 0; t < b2_workers; t++)
	    {
	      void *mem = malloc (sizeof (hjoin_wave_b2_task));
	      if (mem == NULL)
		{
		  break;
		}
	      hjoin_wave_b2_task *task = placement_new (static_cast<hjoin_wave_b2_task *> (mem), &ctx, wm);
	      wm->push_task (task);
	    }
	  /* Leader participates too while waiting for all Wave B2 slices. */
	  for (;;)
	    {
	      int s = ctx.next_slice.fetch_add (1, std::memory_order_relaxed);
	      if (s >= HJOIN_RADIX_SLICES)
		{
		  break;
		}
	      hjoin_wave_b2_run_slice (&ctx, s);
	    }
	  wm->wait_workers ();
	}
      else
#else
      (void) px_worker_manager_p;
#endif /* SERVER_MODE */
	{
	  for (int s = 0; s < HJOIN_RADIX_SLICES; s++)
	    {
	      hjoin_wave_b2_run_slice (&ctx, s);
	    }
	}

      /* Adopt worker radix chunks into ht->adopted_chunks so inline entries remain valid until ht destroy.
       * shortcut: a slab also keeps the rows of partitions that spilled after they were stored (each halving of the
       * resident partitions leaves at most the budget behind), uncounted in resident_bytes until the table is
       * freed; copy the resident rows out if a build is seen holding several budgets this way. */
      for (int wi = 0; wi < n_workers; wi++)
	{
	  HJOIN_PX_BUILD_WORKER *w = workers[wi];
	  if (w == NULL)
	    {
	      continue;
	    }
	  for (int s = 0; s < HJOIN_RADIX_SLICES; s++)
	    {
	      if (w->radix_chunks[s] != NULL)
		{
		  HJOIN_ARENA_CHUNK *tail = w->radix_chunks[s];
		  while (tail->next != NULL)
		    {
		      tail = tail->next;
		    }
		  tail->next = ht->adopted_chunks;
		  ht->adopted_chunks = w->radix_chunks[s];
		  w->radix_chunks[s] = NULL;
		}
	    }
	}

      bs->ht0 = ht;
    }
  else if (res_parts > 0)
    {
      /* Ensure ht0 is ready in case a nested spilled probe feeds Phase 2 rows into this HASHBUILD_PROC. */
      bs->ht0 = hjoin_ht_create (HJOIN_MIN_BUCKETS);
      if (bs->ht0 == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      bs->ht0->max_buckets = hjoin_max_buckets_for_limit (bs->mem_limit);
    }

  bs->px_finalized = true;
  return NO_ERROR;
}
/* *INDENT-ON* */

/*
 * hjoin_build_append_list () - the rows of a worker's file are stored in the build one by one
 */
static int
hjoin_build_append_list (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs, QFILE_LIST_ID * list, bool in_filter,
			 DB_VALUE * key_raw, const DB_VALUE ** key_ptrs)
{
  QFILE_LIST_SCAN_ID scan;
  QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE sc;
  int err = NO_ERROR;

  if (qfile_open_list_scan (list, &scan) != NO_ERROR)
    {
      return ER_FAILED;
    }
  while (err == NO_ERROR && (sc = qfile_scan_list_next (thread_p, &scan, &rec, PEEK)) == S_SUCCESS)
    {
      bool any_null = false;

      for (int i = 0; i < bs->key_cnt && err == NO_ERROR && !any_null; i++)
	{
	  bool is_null = false;
	  bool nc = qfile_col_body_needs_copy (&bs->type_list.column_layout_array[i], bs->type_list.domp[i]);

	  pr_clear_value (&key_raw[i]);
	  err = qfile_slot_read_column_value (&rec, i, bs->type_list.domp[i], &key_raw[i], nc, &is_null);
	  if (err == NO_ERROR && !is_null)
	    {
	      int crc = hjoin_convert_key_value (&bs->key_domains[i], false, &key_raw[i], &bs->key_conv_buf[i],
						 &key_ptrs[i]);
	      if (crc < 0)
		{
		  err = ER_FAILED;
		}
	      is_null = (crc == 0);
	    }
	  any_null = is_null;
	}
      if (err == NO_ERROR && !any_null)
	{
	  UINT32 h32 = hjoin_hash_key_values (key_ptrs, bs->key_cnt);

	  err = hjoin_build_store_tuple (thread_p, bs, h32, hjoin_mix64 (h32), rec.tpl,
					 (UINT32) QFILE_GET_TUPLE_LENGTH (rec.tpl), in_filter);
	}
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  hjoin_clear_val_fast (&bs->key_conv_buf[i]);
	}
    }
  qfile_close_scan (thread_p, &scan);
  if (err == NO_ERROR && sc == S_ERROR)
    {
      err = ER_FAILED;
    }
  return err;
}

/*
 * hjoin_px_build_leader_append () - the rows workers wrote after the build's first scan ended (the spilled partitions
 *				     of a hash join in the build's input) are added to the build
 *
 * A file of a partition the build keeps on disk is handed over as it is; the rows of a partition the build keeps in
 * memory, and the rows the runtime filter does not know yet, are stored one by one.
 */
/* *INDENT-OFF* */
int
hjoin_px_build_leader_append (THREAD_ENTRY * thread_p, XASL_NODE * orig_build_xasl, HJOIN_PX_BUILD_WORKER ** workers,
			      int n_workers)
{
  HJOIN_BUILD_STATE *bs = orig_build_xasl->proc.hashbuild.build_state;
  DB_VALUE *key_raw = NULL;
  const DB_VALUE **key_ptrs = NULL;
  bool in_filter = false;
  int err = NO_ERROR;

  assert (bs != NULL && !bs->finalized);

  for (int wi = 0; wi < n_workers; wi++)
    {
      if (workers[wi] != NULL)
	{
	  bs->null_key_rows += workers[wi]->local_null_rows;
	}
    }

  if (bs->rtf != NULL)
    {
      bool mergeable = true;

      for (int wi = 0; wi < n_workers; wi++)
	{
	  HJOIN_PX_BUILD_WORKER *w = workers[wi];
	  if (w != NULL && w->local_rows > 0 && (w->w_rtf == NULL || w->w_rtf->word_mask != bs->rtf->word_mask))
	    {
	      mergeable = false;
	    }
	}
      if (mergeable)
	{
	  size_t nw = (size_t) (bs->rtf->word_mask + 1);

	  for (int wi = 0; wi < n_workers; wi++)
	    {
	      HJOIN_PX_BUILD_WORKER *w = workers[wi];
	      if (w == NULL || w->w_rtf == NULL || w->local_rows == 0)
		{
		  continue;
		}
	      for (size_t i = 0; i < nw; i++)
		{
		  bs->rtf->words[i] |= w->w_rtf->words[i];
		}
	      bs->rtf->n_keys += w->w_rtf->n_keys;
	    }
	  in_filter = true;
	}
      else
	{
	  /* the filter would not know these rows: the build goes on without one */
	  hjoin_rtf_destroy (bs->rtf);
	  bs->rtf = NULL;
	  bs->rtf_live_during_spill = false;
	  bs->px_rtf_aborted = true;
	}
    }

  for (int p = 0; p < bs->num_parts && err == NO_ERROR; p++)
    {
      for (int wi = 0; wi < n_workers && err == NO_ERROR; wi++)
	{
	  HJOIN_PX_BUILD_WORKER *w = workers[wi];
	  QFILE_LIST_ID *list = (w != NULL) ? w->w_build_spill[p] : NULL;

	  if (list == NULL)
	    {
	      continue;
	    }
	  w->w_build_spill[p] = NULL;
	  if (list->tuple_cnt > 0 && p >= bs->resident_parts && (bs->rtf == NULL || in_filter))
	    {
	      assert (bs->spilled);
	      try
		{
		  bs->extra_build_spill[p].push_back (list);
		}
	      catch (const std::bad_alloc &)
		{
		  qfile_destroy_list (thread_p, list);
		  QFILE_FREE_AND_INIT_LIST_ID (list);
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (QFILE_LIST_ID *));
		  err = ER_OUT_OF_VIRTUAL_MEMORY;
		  break;
		}
	      bs->total_rows += (UINT64) list->tuple_cnt;
	      bs->spilled_rows += (UINT64) list->tuple_cnt;
	      continue;
	    }
	  if (list->tuple_cnt > 0)
	    {
	      if (key_raw == NULL)
		{
		  key_raw = (DB_VALUE *) calloc (bs->key_cnt, sizeof (DB_VALUE));
		  key_ptrs = (const DB_VALUE **) malloc (sizeof (DB_VALUE *) * bs->key_cnt);
		  if (key_raw == NULL || key_ptrs == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			      sizeof (DB_VALUE) * bs->key_cnt);
		      err = ER_OUT_OF_VIRTUAL_MEMORY;
		    }
		  else
		    {
		      for (int i = 0; i < bs->key_cnt; i++)
			{
			  db_make_null (&key_raw[i]);
			}
		    }
		}
	      if (err == NO_ERROR)
		{
		  err = hjoin_build_append_list (thread_p, bs, list, in_filter, key_raw, key_ptrs);
		}
	    }
	  qfile_destroy_list (thread_p, list);
	  QFILE_FREE_AND_INIT_LIST_ID (list);
	}
    }

  if (bs->rtf != NULL && bs->total_rows > HJOIN_RTF_MAX_BUILD_KEYS)
    {
      hjoin_rtf_destroy (bs->rtf);
      bs->rtf = NULL;
      bs->rtf_live_during_spill = false;
    }

  if (key_raw != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  pr_clear_value (&key_raw[i]);
	}
    }
  free (key_raw);
  free (key_ptrs);
  return err;
}
/* *INDENT-ON* */

/*
 * ============================================================================
 * Upstream Tuple Snapshot Helpers (shared by Phase 2 spill & probe exchange)
 * ============================================================================
 */

static void
hjoin_upstream_clear (HJOIN_UPSTREAM_TUPLE * up)
{
  if (up == NULL)
    {
      return;
    }
  free_and_init (up->vals);
  free_and_init (up->doms);
  free_and_init (up->pack_buf);
  up->pack_cap = 0;
  up->val_cnt = 0;
  free_and_init (up->type_list.domp);
  memset (&up->type_list, 0, sizeof (up->type_list));
  up->type_ready = false;
}

static int
hjoin_upstream_init (XASL_NODE * root_xasl, XASL_NODE * stop_xasl, HJOIN_UPSTREAM_TUPLE * up)
{
  memset (up, 0, sizeof (*up));

  int cnt = 0;
  for (XASL_NODE * x = root_xasl; x != NULL && x != stop_xasl; x = x->scan_ptr)
    {
      if (x->val_list != NULL)
	{
	  cnt += x->val_list->val_cnt;
	}
      for (XASL_NODE * fp = x->fptr_list; fp != NULL; fp = fp->next)
	{
	  if (fp->val_list != NULL)
	    {
	      cnt += fp->val_list->val_cnt;
	    }
	}
    }

  up->val_cnt = cnt;
  if (cnt == 0)
    {
      return NO_ERROR;
    }

  up->vals = (DB_VALUE **) malloc (sizeof (DB_VALUE *) * cnt);
  up->doms = (TP_DOMAIN **) malloc (sizeof (TP_DOMAIN *) * cnt);
  if (up->vals == NULL || up->doms == NULL)
    {
      hjoin_upstream_clear (up);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  int i = 0;
  for (XASL_NODE * x = root_xasl; x != NULL && x != stop_xasl; x = x->scan_ptr)
    {
      if (x->val_list != NULL)
	{
	  for (QPROC_DB_VALUE_LIST vp = x->val_list->valp; vp != NULL && i < cnt; vp = vp->next, i++)
	    {
	      up->vals[i] = vp->val;
	      up->doms[i] = (vp->dom != NULL) ? (TP_DOMAIN *) domain_key_value_domain (vp->dom)
		: tp_domain_resolve_default (DB_TYPE_VARIABLE);
	    }
	}
      for (XASL_NODE * fp = x->fptr_list; fp != NULL; fp = fp->next)
	{
	  if (fp->val_list != NULL)
	    {
	      for (QPROC_DB_VALUE_LIST vp = fp->val_list->valp; vp != NULL && i < cnt; vp = vp->next, i++)
		{
		  up->vals[i] = vp->val;
		  up->doms[i] = (vp->dom != NULL) ? (TP_DOMAIN *) domain_key_value_domain (vp->dom)
		    : tp_domain_resolve_default (DB_TYPE_VARIABLE);
		}
	    }
	}
    }

  return NO_ERROR;
}

static int
hjoin_upstream_ensure_layout (HJOIN_UPSTREAM_TUPLE * up)
{
  if (up->type_ready)
    {
      return NO_ERROR;
    }

  int err = qfile_type_list_alloc (&up->type_list, up->val_cnt, QFILE_TUPLE_HDR_SIZE_FORWARD);
  if (err != NO_ERROR)
    {
      return err;
    }
  for (int i = 0; i < up->val_cnt; i++)
    {
      /* Use only compile-time slot domains (falling back to DB_TYPE_VARIABLE) so leader and parallel workers
       * always construct identical tuple column_layout_array descriptors regardless of first-row NULL values. */
      TP_DOMAIN *d = up->doms[i];
      up->type_list.domp[i] = (d != NULL) ? d : tp_domain_resolve_default (DB_TYPE_VARIABLE);
    }
  qfile_set_layout (&up->type_list);
  up->type_ready = true;
  return NO_ERROR;
}

static int
hjoin_upstream_pack (HJOIN_UPSTREAM_TUPLE * up, UINT32 * out_size)
{
  int err = hjoin_upstream_ensure_layout (up);
  if (err != NO_ERROR)
    {
      return err;
    }
  return hjoin_pack_values_to_buf (&up->type_list, up->vals, up->val_cnt, &up->pack_buf, &up->pack_cap, out_size);
}

static int
hjoin_upstream_restore (THREAD_ENTRY * thread_p, const HJOIN_UPSTREAM_TUPLE * up, XASL_NODE * root_xasl,
			XASL_NODE * stop_xasl, QFILE_TUPLE_RECORD * p_rec, XASL_STATE * xasl_state)
{
  const QFILE_TUPLE_VALUE_TYPE_LIST *tl = p_rec->type_list;

  for (int i = 0; i < up->val_cnt; i++)
    {
      bool is_null = false;
      bool need_copy = (tl->column_layout_array[i].kind != QFILE_COL_FIXED);
      pr_clear_value (up->vals[i]);
      int rc = qfile_slot_read_column_value (p_rec, i, tl->domp[i], up->vals[i], need_copy, &is_null);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
      if (is_null)
	{
	  db_make_null (up->vals[i]);
	}
    }

  /* Re-execute any correlated subqueries attached to upstream stages [root_xasl .. stop_xasl). */
  for (XASL_NODE * x = root_xasl; x != NULL && x != stop_xasl; x = x->scan_ptr)
    {
      if (x->dptr_list != NULL && qexec_execute_dptr_list (thread_p, x->dptr_list, xasl_state, true) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  return NO_ERROR;
}

/*
 * ============================================================================
 * TARGET_HASH_PROBE Lifecycle & Streaming Probe State Machine
 * ============================================================================
 */

static int
hjoin_probe_spill_current_row (THREAD_ENTRY * thread_p, HJOIN_PROBE_STATE * ps, int part)
{
  UINT32 tpl_size = 0;
  int err = hjoin_upstream_pack (&ps->upstream, &tpl_size);
  if (err != NO_ERROR)
    {
      return err;
    }

  if (ps->probe_spill[part] == NULL)
    {
      int ls_flag = ps->is_worker ? (QFILE_FLAG_ALL | QFILE_FLAG_NO_MEMBUF) : QFILE_FLAG_ALL;
      ps->probe_spill[part] = qfile_open_list (thread_p, &ps->upstream.type_list, NULL, ps->query_id, ls_flag, NULL);
      if (ps->probe_spill[part] == NULL)
	{
	  return ER_FAILED;
	}
      ps->probe_spill_closed[part] = false;
    }

  err = qfile_add_tuple_to_list (thread_p, ps->probe_spill[part], ps->upstream.pack_buf);
  if (err != NO_ERROR)
    {
      return err;
    }
  ps->spilled_probe_rows++;
  return NO_ERROR;
}

static int
hjoin_probe_open_common (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl, XASL_NODE * root_xasl,
			 HJOIN_BUILD_STATE * leader_bs, QUERY_ID query_id, bool is_worker)
{
  assert (probe_xasl->spec_list != NULL && probe_xasl->spec_list->type == TARGET_HASH_PROBE);
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list);

  hjoin_probe_clear (thread_p, probe_xasl);

  HJOIN_PROBE_STATE *ps = NULL;
/* *INDENT-OFF* */
  try
    {
      ps = new HJOIN_PROBE_STATE ();
    }
  catch (const std::bad_alloc &)
    {
      ps = NULL;
    }
/* *INDENT-ON* */
  if (ps == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_PROBE_STATE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  ps->query_id = query_id;
  ps->root_xasl = root_xasl;
  ps->probe_xasl = probe_xasl;
  ps->build_state = leader_bs;
  ps->key_domains = spec->key_domains;
  ps->key_cnt = spec->key_cnt;
  ps->build_val_cnt = spec->build_val_cnt;
  ps->build_val_pos = spec->build_val_pos;
  ps->join_type = spec->join_type;
  ps->state = HJOIN_PROBE_INIT;
  ps->curr_entry = NULL;
  ps->curr_hash32 = 0;
  ps->matched = false;
  memset (&ps->upstream, 0, sizeof (ps->upstream));
  for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
    {
      ps->probe_spill[p] = NULL;
      ps->probe_spill_closed[p] = false;
    }
  ps->is_worker = is_worker;
  ps->on_trace = thread_is_on_trace (thread_p);
  ps->exch_worker = false;
  ps->had_workers = false;
  ps->probe_rows = 0;
  ps->key_rows = 0;
  ps->matched_rows = 0;
  ps->spilled_probe_rows = 0;
  ps->phase2_probe_rows = 0;
  ps->phase2_matched_rows = 0;
  ps->p2_workers = 0;
  memset (&ps->own, 0, sizeof (ps->own));
  memset (&ps->p2_own, 0, sizeof (ps->p2_own));
  ps->worker_usec_max = 0;
  ps->exch_merged = 0;
  memset (&ps->exch_usec, 0, sizeof (ps->exch_usec));
  memset (&ps->exch_probe_rows, 0, sizeof (ps->exch_probe_rows));
  memset (&ps->exch_matched_rows, 0, sizeof (ps->exch_matched_rows));
  memset (&ps->p2_worker_usec, 0, sizeof (ps->p2_worker_usec));

  ps->probe_key_vals = (DB_VALUE *) calloc (ps->key_cnt, sizeof (DB_VALUE));
  ps->build_key_vals = (DB_VALUE *) calloc (ps->key_cnt, sizeof (DB_VALUE));
  if (ps->probe_key_vals == NULL || ps->build_key_vals == NULL)
    {
      free_and_init (ps->probe_key_vals);
      free_and_init (ps->build_key_vals);
      delete ps;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE) * spec->key_cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < ps->key_cnt; i++)
    {
      db_make_null (&ps->probe_key_vals[i]);
      db_make_null (&ps->build_key_vals[i]);
    }

  if (ps->build_state != NULL && ps->build_state->spilled)
    {
      int err = hjoin_upstream_init (root_xasl, probe_xasl, &ps->upstream);
      if (err != NO_ERROR)
	{
	  free_and_init (ps->probe_key_vals);
	  free_and_init (ps->build_key_vals);
	  delete ps;
	  return err;
	}
    }

  if (!is_worker)
    {
      memset (&spec->stats, 0, sizeof (spec->stats));
    }
  spec->probe_state = ps;
  return NO_ERROR;
}

int
hjoin_probe_open (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl, XASL_NODE * root_xasl, QUERY_ID query_id,
		  VAL_DESCR * vd)
{
  (void) vd;
  assert (probe_xasl->spec_list != NULL && probe_xasl->spec_list->type == TARGET_HASH_PROBE);
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list);
  XASL_NODE *bx = spec->build_xasl;

  assert (bx != NULL && bx->type == HASHBUILD_PROC);
  return hjoin_probe_open_common (thread_p, probe_xasl, root_xasl, bx->proc.hashbuild.build_state, query_id, false);
}

int
hjoin_probe_bind_worker_chain (THREAD_ENTRY * thread_p, XASL_NODE * clone_root, XASL_NODE * orig_root,
			       QUERY_ID query_id, VAL_DESCR * vd)
{
  (void) vd;
  if (clone_root == NULL || orig_root == NULL)
    {
      return NO_ERROR;
    }

  for (XASL_NODE * cx = clone_root->scan_ptr, *ox = orig_root->scan_ptr; cx != NULL && ox != NULL;
       cx = cx->scan_ptr, ox = ox->scan_ptr)
    {
      if (cx->spec_list == NULL || cx->spec_list->type != TARGET_HASH_PROBE)
	{
	  continue;
	}
      if (ox->spec_list == NULL || ox->spec_list->type != TARGET_HASH_PROBE)
	{
	  hjoin_probe_unbind_worker_chain (thread_p, clone_root, orig_root, true);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	  return ER_QPROC_INVALID_XASLNODE;
	}

      HASH_PROBE_SPEC_TYPE *orig_spec = &ACCESS_SPEC_HASH_PROBE_SPEC (ox->spec_list);
      HJOIN_BUILD_STATE *leader_bs = NULL;
      if (orig_spec->probe_state != NULL)
	{
	  leader_bs = orig_spec->probe_state->build_state;
	}
      else if (orig_spec->build_xasl != NULL && orig_spec->build_xasl->type == HASHBUILD_PROC)
	{
	  leader_bs = orig_spec->build_xasl->proc.hashbuild.build_state;
	}

      int err = hjoin_probe_open_common (thread_p, cx, clone_root, leader_bs, query_id, true);
      if (err != NO_ERROR)
	{
	  hjoin_probe_unbind_worker_chain (thread_p, clone_root, orig_root, true);
	  return err;
	}
      cx->curr_spec = cx->spec_list;
    }

  return NO_ERROR;
}

void
hjoin_probe_unbind_worker_chain (THREAD_ENTRY * thread_p, XASL_NODE * clone_root, XASL_NODE * orig_root, bool has_error)
{
  if (clone_root == NULL)
    {
      return;
    }

  for (XASL_NODE * cx = clone_root->scan_ptr, *ox = (orig_root != NULL) ? orig_root->scan_ptr : NULL; cx != NULL;
       cx = cx->scan_ptr, ox = (ox != NULL) ? ox->scan_ptr : NULL)
    {
      if (cx->spec_list == NULL || cx->spec_list->type != TARGET_HASH_PROBE)
	{
	  continue;
	}

      HJOIN_PROBE_STATE *wps = ACCESS_SPEC_HASH_PROBE_SPEC (cx->spec_list).probe_state;
      if (wps == NULL)
	{
	  continue;
	}

      /* Close every worker spill list before transferring ownership to the leader (no membuf -> O(1) connect). */
      for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
	{
	  if (wps->probe_spill[p] != NULL && !wps->probe_spill_closed[p])
	    {
	      qfile_close_list (thread_p, wps->probe_spill[p]);
	      wps->probe_spill_closed[p] = true;
	    }
	}

      HJOIN_PROBE_STATE *lps =
	(ox != NULL && ox->spec_list != NULL && ox->spec_list->type == TARGET_HASH_PROBE)
	? ACCESS_SPEC_HASH_PROBE_SPEC (ox->spec_list).probe_state : NULL;

      if (lps != NULL)
	{
/* *INDENT-OFF* */
	  std::lock_guard<std::mutex> lk (lps->spill_merge_mutex);
/* *INDENT-ON* */
	  lps->had_workers = true;
	  lps->probe_rows += wps->probe_rows;
	  lps->key_rows += wps->key_rows;
	  lps->matched_rows += wps->matched_rows;
	  lps->spilled_probe_rows += wps->spilled_probe_rows;
	  if (wps->own.usec > lps->worker_usec_max)
	    {
	      lps->worker_usec_max = wps->own.usec;
	    }
	  if (wps->exch_worker)
	    {
	      bool first = (lps->exch_merged++ == 0);
	      hjoin_stat_range_add (&lps->exch_usec, (UINT64) MAX (wps->own.usec, 0), first);
	      hjoin_stat_range_add (&lps->exch_probe_rows, wps->probe_rows, first);
	      hjoin_stat_range_add (&lps->exch_matched_rows, wps->matched_rows, first);
	    }
	  if (!has_error && lps->spill_merge_err == NO_ERROR)
	    {
/* *INDENT-OFF* */
	      for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
		{
		  if (wps->probe_spill[p] != NULL && wps->probe_spill[p]->tuple_cnt > 0)
		    {
		      try
			{
			  lps->extra_probe_spill[p].push_back (wps->probe_spill[p]);
			  wps->probe_spill[p] = NULL;
			}
		      catch (const std::bad_alloc &)
			{
			  lps->spill_merge_err = ER_OUT_OF_VIRTUAL_MEMORY;
			  break;
			}
		    }
		}
/* *INDENT-ON* */
	    }
	}

      hjoin_probe_clear (thread_p, cx);
      cx->curr_spec = NULL;
    }
}

void
hjoin_probe_reset_row (XASL_NODE * probe_xasl)
{
  if (probe_xasl == NULL || probe_xasl->spec_list == NULL || probe_xasl->spec_list->type != TARGET_HASH_PROBE)
    {
      return;
    }
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list).probe_state;
  if (ps != NULL)
    {
      ps->state = HJOIN_PROBE_INIT;
      ps->curr_entry = NULL;
      ps->matched = false;
    }
  probe_xasl->next_scan_on = false;
}

void
hjoin_probe_clear (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl)
{
  if (probe_xasl == NULL || probe_xasl->spec_list == NULL || probe_xasl->spec_list->type != TARGET_HASH_PROBE)
    {
      return;
    }
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  if (ps == NULL)
    {
      return;
    }

  if (!ps->is_worker)
    {
      HASHPROBE_STATS *st = &spec->stats;
      const HASHBUILD_STATS *bst = (spec->build_xasl != NULL) ? &spec->build_xasl->proc.hashbuild.stats : NULL;

      /* each hash join is counted once, as before: one whose build stayed in memory, one whose build spilled, or
       * one whose build spilled and that workers took part in */
      if (bst == NULL || (bst->spilled_rows == 0 && bst->spilled_parts == 0))
	{
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS);
	}
      else if (ps->had_workers || bst->num_parallel_threads > 1)
	{
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS_PARALLEL);
	}
      else
	{
	  perfmon_inc_stat (thread_p, PSTAT_QM_NUM_HASHJOINS_PARTITIONED);
	}

      /* workers ran side by side: the longest one stands for them, after what this thread did itself */
      st->time_usec = (UINT64) MAX (ps->own.usec, 0) + (UINT64) ps->worker_usec_max;
      st->probe_rows = ps->probe_rows;
      st->key_rows = ps->key_rows;
      st->matched_rows = ps->matched_rows - ps->phase2_matched_rows;
      st->exch_time_usec = ps->exch_usec;
      st->exch_probe_rows = ps->exch_probe_rows;
      st->exch_matched_rows = ps->exch_matched_rows;
      st->spilled_probe_rows = ps->spilled_probe_rows;
      st->p2_workers = ps->p2_workers;
      /* the spilled build rows are loaded by this thread before its workers join them */
      st->p2_time_usec.min = (UINT64) MAX (ps->p2_own.usec, 0) + ps->p2_worker_usec.min;
      st->p2_time_usec.max = (UINT64) MAX (ps->p2_own.usec, 0) + ps->p2_worker_usec.max;
      st->p2_fetches = (UINT64) MAX (ps->p2_own.fetches, 0);
      st->p2_ioreads = (UINT64) MAX (ps->p2_own.ioreads, 0);
      st->p2_probe_rows = ps->phase2_probe_rows;
      st->p2_matched_rows = ps->phase2_matched_rows;
    }

  for (int p = 0; p < HJOIN_MAX_NUM_PARTS; p++)
    {
      if (ps->probe_spill[p] != NULL)
	{
	  if (!ps->probe_spill_closed[p])
	    {
	      qfile_close_list (thread_p, ps->probe_spill[p]);
	      ps->probe_spill_closed[p] = true;
	    }
	  qfile_destroy_list (thread_p, ps->probe_spill[p]);
	  QFILE_FREE_AND_INIT_LIST_ID (ps->probe_spill[p]);
	}
/* *INDENT-OFF* */
      for (QFILE_LIST_ID * extra : ps->extra_probe_spill[p])
	{
	  if (extra != NULL)
	    {
	      qfile_destroy_list (thread_p, extra);
	      QFILE_FREE_AND_INIT_LIST_ID (extra);
	    }
	}
/* *INDENT-ON* */
      ps->extra_probe_spill[p].clear ();
    }

  hjoin_upstream_clear (&ps->upstream);

  if (ps->probe_key_vals != NULL)
    {
      for (int i = 0; i < ps->key_cnt; i++)
	{
	  pr_clear_value (&ps->probe_key_vals[i]);
	}
      free_and_init (ps->probe_key_vals);
    }
  if (ps->build_key_vals != NULL)
    {
      for (int i = 0; i < ps->key_cnt; i++)
	{
	  pr_clear_value (&ps->build_key_vals[i]);
	}
      free_and_init (ps->build_key_vals);
    }

  delete ps;
  spec->probe_state = NULL;
}

/* Evaluate bptr / dptr / after_join_pred / if_pred / fptr on probe_xasl. Returns 1 pass, 0 drop, -1 error. */
static int
hjoin_probe_eval_post_filters (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state)
{
  for (XASL_NODE * xptr = xasl->bptr_list; xptr != NULL; xptr = xptr->next)
    {
      if (qexec_execute_obj_fetch (thread_p, xptr, xasl_state, S_SELECT) != NO_ERROR)
	{
	  return -1;
	}
      if (xptr->proc.fetch.fetch_res == false)
	{
	  return 0;
	}
    }

  if (xasl->dptr_list != NULL && qexec_execute_dptr_list (thread_p, xasl->dptr_list, xasl_state, true) != NO_ERROR)
    {
      return -1;
    }

  if (xasl->after_join_pred != NULL)
    {
      DB_LOGICAL ev = eval_pred (thread_p, xasl->after_join_pred, &xasl_state->vd, NULL);
      if (ev == V_ERROR)
	{
	  return -1;
	}
      if (ev != V_TRUE)
	{
	  return 0;
	}
    }

  if (xasl->if_pred != NULL)
    {
      DB_LOGICAL ev = eval_pred (thread_p, xasl->if_pred, &xasl_state->vd, NULL);
      if (ev == V_ERROR)
	{
	  return -1;
	}
      if (ev != V_TRUE)
	{
	  return 0;
	}
    }

  for (XASL_NODE * xptr = xasl->fptr_list; xptr != NULL; xptr = xptr->next)
    {
      if (qexec_execute_obj_fetch (thread_p, xptr, xasl_state, S_SELECT) != NO_ERROR)
	{
	  return -1;
	}
      if (!xptr->proc.fetch.fetch_res)
	{
	  return 0;
	}
    }

  return 1;
}

typedef SCAN_CODE (*HJOIN_SCAN_FUNC) (THREAD_ENTRY * thread_p, XASL_NODE *, XASL_STATE *, QFILE_TUPLE_RECORD *, void *);
typedef HJOIN_SCAN_FUNC *HJOIN_SCAN_FNC_PTR;

/* the scans after the stage take the row: their work is not the stage's own */
static SCAN_CODE
hjoin_probe_call_downstream (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
			     QFILE_TUPLE_RECORD * ignore, HJOIN_SCAN_FNC_PTR next_scan_fnc)
{
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list).probe_state;
  HJOIN_TRACE_MARK mark;
  SCAN_CODE xs;

  if (ps->on_trace)
    {
      hjoin_trace_mark (thread_p, &mark);
    }
  xs = (*next_scan_fnc) (thread_p, xasl->scan_ptr, xasl_state, ignore, next_scan_fnc + 1);
  if (ps->on_trace)
    {
      hjoin_trace_add (thread_p, &mark, &ps->own, -1);
    }
  return xs;
}

static SCAN_CODE
hjoin_probe_emit_downstream (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
			     QFILE_TUPLE_RECORD * ignore, HJOIN_SCAN_FNC_PTR next_scan_fnc)
{
  if (xasl->scan_ptr == NULL)
    {
      return S_SUCCESS;
    }
  xasl->scan_ptr->next_scan_on = false;
  if (qexec_reset_sa_inner_scan_block (thread_p, xasl->scan_ptr) == S_ERROR)
    {
      return S_ERROR;
    }
  xasl->next_scan_on = true;
  if (xasl->scan_ptr->memoize_storage != NULL)
    {
      xasl->scan_ptr->memoize_storage->set_key_changed ();
    }
  SCAN_CODE xs = hjoin_probe_call_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
  if (xs != S_SUCCESS)
    {
      xasl->next_scan_on = false;
    }
  return xs;
}

/* Returns: 1 ok, 0 NULL key, -1 error. */
static int
hjoin_probe_eval_keys (THREAD_ENTRY * thread_p, const HASH_PROBE_SPEC_TYPE * spec, HJOIN_PROBE_STATE * ps,
		       VAL_DESCR * vd, UINT32 * hash32_out)
{
  const DB_VALUE *key_ptrs_stack[HJOIN_RTF_MAX_KEYS];
  const DB_VALUE **key_ptrs = key_ptrs_stack;
  REGU_VARIABLE_LIST rp = spec->probe_key_list;
  int ret = 1;

  if (ps->key_cnt > HJOIN_RTF_MAX_KEYS)
    {
      key_ptrs = (const DB_VALUE **) malloc (sizeof (DB_VALUE *) * ps->key_cnt);
      if (key_ptrs == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE *) * ps->key_cnt);
	  return -1;
	}
    }

  for (int i = 0; i < ps->key_cnt; i++, rp = rp->next)
    {
      DB_VALUE *raw = NULL;
      const DB_VALUE *conv_ptr = NULL;
      assert (rp != NULL);

      if (fetch_peek_dbval (thread_p, &rp->value, vd, NULL, NULL, NULL, &raw) != NO_ERROR)
	{
	  ret = -1;
	  goto done;
	}

      int rc = hjoin_convert_key_value (&ps->key_domains[i], true, raw, &ps->probe_key_vals[i], &conv_ptr);
      if (rc <= 0)
	{
	  ret = rc;
	  goto done;
	}
      if (conv_ptr != &ps->probe_key_vals[i])
	{
	  pr_clear_value (&ps->probe_key_vals[i]);
	  pr_share_value (CONST_CAST (DB_VALUE *, conv_ptr), &ps->probe_key_vals[i]);
	}
      key_ptrs[i] = &ps->probe_key_vals[i];
    }

  *hash32_out = hjoin_hash_key_values (key_ptrs, ps->key_cnt);

done:
  if (key_ptrs != key_ptrs_stack)
    {
      free (key_ptrs);
    }
  return ret;
}

/*
 * hjoin_probe_follows_plain_scans () - is every scan before a probe stage one that the scan block iterator drives?
 *   return: false when a semi or anti inner, a partitioned scan or a class hierarchy comes between the first scan
 *	     and the stage: the scans after it are then driven per outer row for more than the stage
 */
bool
hjoin_probe_follows_plain_scans (const XASL_NODE * probe_xasl)
{
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list).probe_state;
  const XASL_NODE *x;

  if (ps == NULL || ps->root_xasl == NULL)
    {
      return false;
    }
  for (x = ps->root_xasl->scan_ptr; x != NULL && x != probe_xasl; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  continue;
	}
      if (XASL_IS_NL_SEMI_OR_ANTI (x) || x->spec_list == NULL || x->spec_list->next != NULL
	  || x->spec_list->parts != NULL)
	{
	  return false;
	}
    }
  return (x == probe_xasl);
}

/*
 * hjoin_probe_passes_batch () - may the scans after a probe stage hold rows while the scans before it move on?
 *   return: false when the rows of the scans before the stage may go to the workers of a probe exchange
 */
bool
hjoin_probe_passes_batch (const XASL_NODE * probe_xasl)
{
#if defined (SERVER_MODE)
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list).probe_state;

  if (ps == NULL || ps->root_xasl == NULL || ps->root_xasl->px_exchange != NULL)
    {
      return false;
    }
#endif
  return hjoin_probe_follows_plain_scans (probe_xasl);
}

/*
 * hjoin_probe_rebind_keys () - the scans after the stage returned and the walk of the bucket goes on
 *   return: NO_ERROR, or ER_FAILED
 *
 * Note: rows held below while the scans before the stage moved on were joined through it: the value lists of
 *	 those scans were written, and the probe keys share their values.
 */
static inline int
hjoin_probe_rebind_keys (THREAD_ENTRY * thread_p, const XASL_NODE * xasl, const HASH_PROBE_SPEC_TYPE * spec,
			 HJOIN_PROBE_STATE * ps, VAL_DESCR * vd, bool more)
{
  UINT32 h32 = 0;

  if (!more || !qexec_nl_batch_holds_across (xasl))
    {
      return NO_ERROR;
    }
  return (hjoin_probe_eval_keys (thread_p, spec, ps, vd, &h32) > 0) ? NO_ERROR : ER_FAILED;
}

static SCAN_CODE
hjoin_probe_step (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * ignore,
		  HJOIN_SCAN_FNC_PTR next_scan_fnc)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = ps->build_state;

  if (xasl->next_scan_on)
    {
      SCAN_CODE xs = hjoin_probe_call_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
      if (xs != S_END)
	{
	  if (xs == S_ERROR)
	    {
	      xasl->next_scan_on = false;
	    }
	  return xs;
	}
      xasl->next_scan_on = false;
      if (ps->state == HJOIN_PROBE_DONE)
	{
	  return S_END;
	}
      if (hjoin_probe_rebind_keys (thread_p, xasl, spec, ps, &xasl_state->vd, ps->curr_entry != NULL) != NO_ERROR)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
    }

  if (ps->state == HJOIN_PROBE_INIT)
    {
      UINT32 h32 = 0;
      ps->probe_rows++;
      ps->matched = false;

      int krc = hjoin_probe_eval_keys (thread_p, spec, ps, &xasl_state->vd, &h32);
      if (krc < 0)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
      if (krc > 0)
	{
	  ps->key_rows++;
	}
      if (krc == 0 || bs == NULL)
	{
	  /* NULL probe key never spills; empty build never spills. */
	  ps->state = HJOIN_PROBE_DONE;
	  if (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI)
	    {
	      hjoin_null_pad_val_list (xasl->val_list);
	      int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
	      if (pf < 0)
		{
		  return S_ERROR;
		}
	      if (pf == 0)
		{
		  return S_END;
		}
	      ps->matched_rows++;
	      return hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
	    }
	  return S_END;
	}

      UINT64 h64 = hjoin_mix64 (h32);
      if (bs->spilled)
	{
	  int p = hjoin_part_of_hash (h64, bs->num_parts);
	  if (p >= bs->resident_parts)
	    {
	      if (hjoin_probe_spill_current_row (thread_p, ps, p) != NO_ERROR)
		{
		  ps->state = HJOIN_PROBE_DONE;
		  return S_ERROR;
		}
	      ps->state = HJOIN_PROBE_DONE;
	      return S_END;
	    }
	}

      if (bs->ht0 == NULL || bs->ht0->n_entries == 0)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  if (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI)
	    {
	      hjoin_null_pad_val_list (xasl->val_list);
	      int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
	      if (pf < 0)
		{
		  return S_ERROR;
		}
	      if (pf == 0)
		{
		  return S_END;
		}
	      ps->matched_rows++;
	      return hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
	    }
	  return S_END;
	}

      size_t b = hjoin_bucket_idx (h64, bs->ht0->bucket_bits);
      ps->curr_entry = bs->ht0->buckets[b];
      ps->curr_hash32 = h32;
      ps->state = HJOIN_PROBE_SCAN;
    }

  if (ps->state == HJOIN_PROBE_DONE)
    {
      return S_END;
    }

  while (ps->curr_entry != NULL)
    {
      HJOIN_ENTRY *e = ps->curr_entry;
      ps->curr_entry = e->next;

      if (e->hash32 != ps->curr_hash32)
	{
	  continue;
	}

      int eq = hjoin_tuple_keys_equal (&bs->type_list, hjoin_entry_tuple (e), ps->key_domains, ps->key_cnt,
				       ps->probe_key_vals, ps->build_key_vals);
      if (eq < 0)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
      if (eq == 0)
	{
	  continue;
	}

      if (ps->build_val_cnt > 0
	  && hjoin_decode_build_payload (&bs->type_list, hjoin_entry_tuple (e), xasl->val_list, ps->build_val_pos,
					 ps->build_val_cnt, false) != NO_ERROR)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}

      if (xasl->during_join_pred != NULL)
	{
	  DB_LOGICAL dj = eval_pred (thread_p, xasl->during_join_pred, &xasl_state->vd, NULL);
	  if (dj == V_ERROR)
	    {
	      ps->state = HJOIN_PROBE_DONE;
	      return S_ERROR;
	    }
	  if (dj != V_TRUE)
	    {
	      continue;
	    }
	}

      if (ps->join_type == JOIN_ANTI)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_END;
	}

      ps->matched = true;
      if (ps->join_type == JOIN_SEMI)
	{
	  ps->curr_entry = NULL;
	  ps->state = HJOIN_PROBE_DONE;
	}

      int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
      if (pf < 0)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
      if (pf == 0)
	{
	  continue;
	}

      ps->matched_rows++;
      SCAN_CODE xs = hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
      if (xs != S_END)
	{
	  return xs;
	}
      if (hjoin_probe_rebind_keys (thread_p, xasl, spec, ps, &xasl_state->vd, ps->curr_entry != NULL) != NO_ERROR)
	{
	  ps->state = HJOIN_PROBE_DONE;
	  return S_ERROR;
	}
    }

  ps->state = HJOIN_PROBE_DONE;
  if (!ps->matched && (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI))
    {
      hjoin_null_pad_val_list (xasl->val_list);
      int pf = hjoin_probe_eval_post_filters (thread_p, xasl, xasl_state);
      if (pf < 0)
	{
	  return S_ERROR;
	}
      if (pf == 0)
	{
	  return S_END;
	}
      ps->matched_rows++;
      return hjoin_probe_emit_downstream (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
    }

  return S_END;
}

SCAN_CODE
hjoin_probe_next_row (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
		      QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void)
{
  HJOIN_SCAN_FNC_PTR next_scan_fnc = (HJOIN_SCAN_FNC_PTR) next_scan_fnc_void;
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list).probe_state;
  HJOIN_TRACE_MARK mark;
  SCAN_CODE xs;

  /* one call site, so that the step stays inlined here */
  if (ps->on_trace)
    {
      hjoin_trace_mark (thread_p, &mark);
    }
  xs = hjoin_probe_step (thread_p, xasl, xasl_state, ignore, next_scan_fnc);
  if (ps->on_trace)
    {
      hjoin_trace_add (thread_p, &mark, &ps->own, 1);
    }
  return xs;
}

/*
 * ============================================================================
 * Phase 2 Synchronized EOF Drain (Multi-Stage + Extreme-Skew Chunked Multi-Pass)
 * ============================================================================
 */

static inline bool
hjoin_root_stopped_early (const XASL_NODE * root_xasl)
{
  if ((root_xasl->instnum_flag & (XASL_INSTNUM_FLAG_SCAN_STOP | XASL_INSTNUM_FLAG_SCAN_LAST_STOP)) != 0)
    {
      return true;
    }
  if (XASL_IS_FLAGED (root_xasl, XASL_NEED_SINGLE_TUPLE_SCAN) && root_xasl->list_id != NULL
      && root_xasl->list_id->tuple_cnt > 0)
    {
      return true;
    }
  if (qexec_gby_skip_is_stopped (root_xasl))
    {
      return true;
    }
  return false;
}

static inline bool
hjoin_check_interrupted (THREAD_ENTRY * thread_p)
{
  bool continue_checking = false;
  if (logtb_is_interrupted_tran (thread_p, false, &continue_checking, thread_p->tran_index))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return true;
    }
  return false;
}

static int hjoin_p2_join_rows (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
			       XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec,
			       HJOIN_SCAN_FNC_PTR downstream_fncs, bool * stop_early);

static int
hjoin_p2_emit_row_work (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl,
			XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs,
			bool * stop_early)
{
  if (stage_xasl->scan_ptr == NULL)
    {
      DB_LOGICAL ev_res = V_TRUE;
      if (root_xasl->instnum_val != NULL)
	{
	  ev_res = qexec_eval_instnum_pred (thread_p, root_xasl, xasl_state);
	  if (ev_res == V_ERROR)
	    {
	      return ER_FAILED;
	    }
	  if (root_xasl->instnum_flag & XASL_INSTNUM_FLAG_SCAN_LAST_STOP)
	    {
	      if (qexec_end_one_iteration (thread_p, root_xasl, xasl_state, tplrec) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	      *stop_early = true;
	      return NO_ERROR;
	    }
	  if (root_xasl->instnum_flag & XASL_INSTNUM_FLAG_SCAN_STOP)
	    {
	      *stop_early = true;
	      return NO_ERROR;
	    }
	}
      if (root_xasl->instnum_pred == NULL || ev_res == V_TRUE)
	{
	  if (qexec_end_one_iteration (thread_p, root_xasl, xasl_state, tplrec) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	  if (XASL_IS_FLAGED (root_xasl, XASL_NEED_SINGLE_TUPLE_SCAN) || hjoin_root_stopped_early (root_xasl))
	    {
	      *stop_early = true;
	    }
	}
      return NO_ERROR;
    }

  stage_xasl->scan_ptr->next_scan_on = false;
  if (qexec_reset_sa_inner_scan_block (thread_p, stage_xasl->scan_ptr) == S_ERROR)
    {
      return ER_FAILED;
    }
  if (stage_xasl->scan_ptr->memoize_storage != NULL)
    {
      stage_xasl->scan_ptr->memoize_storage->set_key_changed ();
    }

  return hjoin_p2_join_rows (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
}

/* a joined row goes on to the scans after the stage or to the result: not the stage's own work */
static int
hjoin_p2_emit_row (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, XASL_STATE * xasl_state,
		   QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs, bool * stop_early)
{
  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list).probe_state;
  HJOIN_TRACE_MARK mark;
  int err;

  if (ps->on_trace)
    {
      hjoin_trace_mark (thread_p, &mark);
    }
  err = hjoin_p2_emit_row_work (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
  if (ps->on_trace)
    {
      hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
    }
  return err;
}

/*
 * hjoin_p2_join_rows () - take the rows the scans after a stage have, for the row handed to them or for the
 *			   rows they held
 */
static int
hjoin_p2_join_rows (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, XASL_STATE * xasl_state,
		    QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs, bool * stop_early)
{
  SCAN_CODE xs;
  while ((xs = (*downstream_fncs) (thread_p, stage_xasl->scan_ptr, xasl_state, tplrec, downstream_fncs + 1))
	 == S_SUCCESS)
    {
      DB_LOGICAL ev_res = V_TRUE;
      if (root_xasl->instnum_val != NULL)
	{
	  ev_res = qexec_eval_instnum_pred (thread_p, root_xasl, xasl_state);
	  if (ev_res == V_ERROR)
	    {
	      return ER_FAILED;
	    }
	  if (root_xasl->instnum_flag & XASL_INSTNUM_FLAG_SCAN_LAST_STOP)
	    {
	      if (qexec_end_one_iteration (thread_p, root_xasl, xasl_state, tplrec) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	      *stop_early = true;
	      return NO_ERROR;
	    }
	  if (root_xasl->instnum_flag & XASL_INSTNUM_FLAG_SCAN_STOP)
	    {
	      *stop_early = true;
	      return NO_ERROR;
	    }
	}
      if (root_xasl->instnum_pred == NULL || ev_res == V_TRUE)
	{
	  if (qexec_end_one_iteration (thread_p, root_xasl, xasl_state, tplrec) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	  if (XASL_IS_FLAGED (root_xasl, XASL_NEED_SINGLE_TUPLE_SCAN) || hjoin_root_stopped_early (root_xasl))
	    {
	      *stop_early = true;
	      return NO_ERROR;
	    }
	}
    }

  return (xs == S_ERROR) ? ER_FAILED : NO_ERROR;
}

/* *INDENT-OFF* */
static int
hjoin_merge_spill_extras (THREAD_ENTRY * thread_p, QFILE_LIST_ID ** base_p, bool * base_closed_p,
			  std::vector<QFILE_LIST_ID *> &extras)
{
  if (*base_p != NULL && !(*base_closed_p))
    {
      qfile_close_list (thread_p, *base_p);
      *base_closed_p = true;
    }

  for (size_t ei = 0; ei < extras.size (); ei++)
    {
      QFILE_LIST_ID *extra = extras[ei];
      extras[ei] = NULL;
      if (extra == NULL)
	{
	  continue;
	}
      if (extra->tuple_cnt == 0)
	{
	  qfile_destroy_list (thread_p, extra);
	  QFILE_FREE_AND_INIT_LIST_ID (extra);
	  continue;
	}
      if (*base_p == NULL || (*base_p)->tuple_cnt == 0)
	{
	  if (*base_p != NULL)
	    {
	      qfile_destroy_list (thread_p, *base_p);
	      QFILE_FREE_AND_INIT_LIST_ID (*base_p);
	    }
	  *base_p = extra;
	  *base_closed_p = true;
	}
      else if (extra->tfile_vfid != NULL && extra->tfile_vfid->membuf == NULL)
	{
	  if (qfile_connect_list (thread_p, *base_p, extra) != NO_ERROR)
	    {
	      qfile_destroy_list (thread_p, extra);
	      QFILE_FREE_AND_INIT_LIST_ID (extra);
	      return ER_FAILED;
	    }
	}
      else
	{
	  QFILE_LIST_ID *merged = qfile_combine_two_list (thread_p, *base_p, extra, QFILE_FLAG_ALL);
	  qfile_destroy_list (thread_p, *base_p);
	  QFILE_FREE_AND_INIT_LIST_ID (*base_p);
	  qfile_destroy_list (thread_p, extra);
	  QFILE_FREE_AND_INIT_LIST_ID (extra);
	  if (merged == NULL)
	    {
	      return ER_FAILED;
	    }
	  *base_p = merged;
	  *base_closed_p = true;
	}
    }
  extras.clear ();
  return NO_ERROR;
}
/* *INDENT-ON* */

static int
hjoin_ensure_root_list_appendable (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl)
{
  if (root_xasl->type == BUILDLIST_PROC && root_xasl->list_id != NULL && root_xasl->list_id->type_list.type_cnt > 0)
    {
      if (root_xasl->list_id->tpl_descr.f_valp == NULL)
	{
	  root_xasl->list_id->tpl_descr.f_cnt = root_xasl->list_id->type_list.type_cnt;
	  if (qfile_tpl_descr_alloc_values (&root_xasl->list_id->tpl_descr,
					    root_xasl->list_id->type_list.type_cnt) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
      if (root_xasl->list_id->tuple_cnt > 0 && root_xasl->list_id->last_pgptr == NULL)
	{
	  if (qfile_reopen_list_as_append_mode (thread_p, root_xasl->list_id) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
    }
  return NO_ERROR;
}

#if defined (SERVER_MODE)

/*
 * ============================================================================
 * Parallel Phase 2 Spilled-Partition Probe (shared read-only ht_p per partition)
 * ============================================================================
 */

struct hjoin_p2_page_ref
{
  VPID vpid;
  QMGR_TEMP_FILE *tfile;
};

/*
 * hjoin_worker_open_chain () - a worker clone's scans from first down that are not hash probes (a hash join
 *   followed by a nested-loop inner) open as a parallel scan worker's inner scans do, then the chain's probe
 *   states bind to the leader's hash tables
 *   return: NO_ERROR or an error code
 *   depth_out(out): number of stages from first down
 */
static int
hjoin_worker_open_chain (THREAD_ENTRY * thread_p, XASL_NODE * clone_root, XASL_NODE * first, XASL_NODE * orig_root,
			 parallel_scan::pre_execution_info * pre_exec_info, QUERY_ID query_id, VAL_DESCR * vd,
			 int *depth_out)
{
  int depth = 0;

  for (XASL_NODE * xptr = first; xptr != nullptr; xptr = xptr->scan_ptr, depth++)
    {
      int err = pre_exec_info->open_inner_scan (thread_p, clone_root, xptr, vd, query_id);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }
  *depth_out = depth;
  return hjoin_probe_bind_worker_chain (thread_p, clone_root, orig_root, query_id, vd);
}

/* *INDENT-OFF* */
struct hjoin_p2_px_ctx
{
  XASL_NODE *root_xasl;
  XASL_NODE *stage_xasl;
  int stage_level;
  QUERY_ID query_id;
  bool is_buildvalue;
  bool uses_xasl_clone;
  bool bv_borrowed;
  int num_workers;

  QMGR_QUERY_ENTRY *query_entry;
  XASL_STATE *snapshot_xasl_state;
  parallel_query::worker_manager *worker_manager;
  parallel_query::interrupt interrupt;
  parallel_query::err_messages_with_lock err_messages;
  parallel_scan::pre_execution_info pre_exec_info;
  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::MERGEABLE_LIST> *list_rh;
  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::BUILDVALUE_OPT> *bv_rh;
  UINT64 *px_stats;

  /* Current wave state (leader writes before incrementing wave_gen; workers read-only during wave). */
  HJOIN_HT *wave_ht;
  QFILE_LIST_ID *wave_p_list;
  std::vector<hjoin_p2_page_ref> pages;
  std::vector<std::vector<uint8_t>> page_matched;
  bool wave_is_multi_chunk;
  bool wave_is_final_chunk;
  std::atomic<size_t> next_page;

  /* 2-phase generation barrier protecting init handshake and per-partition waves. */
  std::mutex wave_mu;
  std::condition_variable wave_cv;
  std::condition_variable done_cv;
  int init_done_cnt;
  bool init_failed;
  UINT64 wave_gen;
  int wave_pending;
  bool stage_done;

  /* Per-worker aggregated trace counters. */
  std::mutex stat_mu;
  UINT64 p2_probe_rows;
  UINT64 p2_matched_rows;
  HJOIN_TRACE_WORK p2_work;	/* the workers' own work: the pages are summed, the time is in p2_usec */
  HJOIN_STAT_RANGE p2_usec;
  int p2_merged;

  hjoin_p2_px_ctx ()
    : root_xasl (nullptr),
      stage_xasl (nullptr),
      stage_level (0),
      query_id (NULL_QUERY_ID),
      is_buildvalue (false),
      uses_xasl_clone (false),
      bv_borrowed (false),
      num_workers (0),
      query_entry (nullptr),
      snapshot_xasl_state (nullptr),
      worker_manager (nullptr),
      list_rh (nullptr),
      bv_rh (nullptr),
      px_stats (nullptr),
      wave_ht (nullptr),
      wave_p_list (nullptr),
      wave_is_multi_chunk (false),
      wave_is_final_chunk (false),
      next_page (0),
      init_done_cnt (0),
      init_failed (false),
      wave_gen (0),
      wave_pending (0),
      stage_done (false),
      p2_probe_rows (0),
      p2_matched_rows (0),
      p2_work { 0, 0, 0 },
      p2_usec { 0, 0 },
      p2_merged (0)
  {
  }
};

class hjoin_p2_worker_task : public cubthread::entry_task
{
public:
  hjoin_p2_worker_task (THREAD_ENTRY * parent_thread_p, hjoin_p2_px_ctx * ctx)
    : m_parent_thread_p (parent_thread_p),
      m_ctx (ctx),
      m_xasl_tree (nullptr),
      m_xasl (nullptr),
      m_stage_xasl (nullptr),
      m_xasl_unpack_info (nullptr),
      m_xasl_cache_entry (nullptr),
      m_xasl_clone { nullptr, nullptr },
      m_xasl_state (nullptr),
      m_vd (nullptr),
      m_scan_func_ptr (nullptr),
      m_handlers_initialized (false),
      m_local_probe_rows (0),
      m_local_matched_rows (0),
      m_own { 0, 0, 0 }
  {
    memset (&m_w_upstream, 0, sizeof (m_w_upstream));
    m_ovf_rec = QFILE_TUPLE_RECORD_INITIALIZER;
  }

  ~hjoin_p2_worker_task ()
  {
    if (m_ctx != nullptr && m_ctx->worker_manager != nullptr)
      {
	m_ctx->worker_manager->pop_task ();
      }
  }

  void retire () override
  {
    this->~hjoin_p2_worker_task ();
    free (this);
  }

  void execute (cubthread::entry & thread_ref) override
  {
    auto done_guard = make_scope_exit ([this] ()
				       {
					 if (m_ctx->is_buildvalue && m_ctx->bv_rh != nullptr)
					   {
					     m_ctx->bv_rh->signal_worker_done ();
					   }
				       });

    int init_err = initialize (thread_ref);
    {
      std::lock_guard<std::mutex> lk (m_ctx->wave_mu);
      if (init_err != NO_ERROR)
	{
	  m_ctx->err_messages.move_top_error_message_to_this ();
	  if (m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	    {
	      m_ctx->interrupt.set_code (
		parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    }
	  m_ctx->init_failed = true;
	}
      m_ctx->init_done_cnt++;
      if (m_ctx->init_done_cnt == m_ctx->num_workers)
	{
	  m_ctx->done_cv.notify_one ();
	}
    }

    if (init_err == NO_ERROR)
      {
	wave_loop (thread_ref);
      }

    finalize (thread_ref);
  }

private:
  int clone_xasl (cubthread::entry & thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);
    int err_code = NO_ERROR;

    if (m_ctx->uses_xasl_clone)
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	err_code = xcache_find_xasl_id_for_execute (&thread_ref, &m_ctx->query_entry->xasl_id, &m_xasl_cache_entry,
						    &m_xasl_clone);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl = xasl_find_by_id (m_xasl_clone.xasl, m_ctx->root_xasl->header.id);
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }
    else
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	err_code = stx_map_stream_to_xasl (&thread_ref, &m_xasl_tree, false,
					   main_thread_p->xasl_unpack_info_ptr->packed_xasl,
					   main_thread_p->xasl_unpack_info_ptr->packed_size, &m_xasl_unpack_info);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl = xasl_find_by_id (m_xasl_tree, m_ctx->root_xasl->header.id);
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }

    if (m_xasl == nullptr)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	return ER_FAILED;
      }

    m_xasl_state = qexec_deep_copy_xasl_state (&thread_ref, m_ctx->snapshot_xasl_state);
    if (m_xasl_state == nullptr)
      {
	if (er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	  }
	return ER_FAILED;
      }
    m_vd = &m_xasl_state->vd;
    return NO_ERROR;
  }

  int inject_precomp_scalars ()
  {
    for (XASL_NODE * xptr = m_xasl; xptr != nullptr; xptr = xptr->scan_ptr)
      {
	for (XASL_NODE * clone_subq = xptr->aptr_list; clone_subq != nullptr; clone_subq = clone_subq->next)
	  {
	    const DB_VALUE *map_val = m_ctx->pre_exec_info.find_precomp_val (clone_subq->header.id);
	    if (map_val == nullptr)
	      {
		continue;
	      }
	    REGU_VARIABLE *regu = clone_subq->precomp_owner_regu;
	    if (regu == nullptr || clone_subq->single_tuple == nullptr || clone_subq->single_tuple->valp == nullptr
		|| clone_subq->single_tuple->valp->val == nullptr || regu->xasl != clone_subq)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
		return ER_QPROC_INVALID_XASLNODE;
	      }
	    DB_VALUE *slot = clone_subq->single_tuple->valp->val;
	    if (regu->value.dbvalptr != nullptr && regu->value.dbvalptr != slot)
	      {
		pr_clear_value (regu->value.dbvalptr);
	      }
	    pr_clone_value (map_val, slot);
	    regu->value.dbvalptr = slot;
	    REGU_VARIABLE_CLEAR_FLAG (regu, REGU_VARIABLE_CLEAR_AT_CLONE_DECACHE);
	    clone_subq->status = XASL_SUCCESS;
	    XASL_CLEAR_FLAG (clone_subq, XASL_USES_SQ_CACHE);
	  }
      }
    return NO_ERROR;
  }

  int initialize (cubthread::entry & thread_ref)
  {
    thread_ref.m_px_orig_thread_entry = m_parent_thread_p;
    thread_ref.conn_entry = m_parent_thread_p->conn_entry;
    thread_ref.tran_index = m_parent_thread_p->tran_index;
    thread_ref.on_trace = m_parent_thread_p->on_trace;

    if (perfmon_parallel_stats_needed (&thread_ref))
      {
	perfmon_initialize_parallel_stats (&thread_ref);
      }

    int err_code = clone_xasl (thread_ref);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    err_code = inject_precomp_scalars ();
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    XASL_NODE *cx = m_xasl;
    for (int i = 0; i < m_ctx->stage_level && cx != nullptr; i++)
      {
	cx = cx->scan_ptr;
      }
    if (cx == nullptr || cx->spec_list == nullptr || cx->spec_list->type != TARGET_HASH_PROBE)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	return ER_QPROC_INVALID_XASLNODE;
      }
    m_stage_xasl = cx;

    err_code = hjoin_upstream_init (m_xasl, m_stage_xasl, &m_w_upstream);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    /* Open any downstream non-TARGET_HASH_PROBE scans strictly below m_stage_xasl and bind the probe states. */
    int downstream_depth = 0;
    err_code = hjoin_worker_open_chain (&thread_ref, m_xasl, m_stage_xasl->scan_ptr, m_ctx->root_xasl,
					&m_ctx->pre_exec_info, m_ctx->query_id, m_vd, &downstream_depth);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    if (downstream_depth > 0)
      {
	m_scan_func_ptr = (UINTPTR *) db_private_alloc (&thread_ref, (size_t) (downstream_depth + 1) * sizeof (UINTPTR));
	if (m_scan_func_ptr == nullptr)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		    (size_t) (downstream_depth + 1) * sizeof (UINTPTR));
	    return ER_OUT_OF_VIRTUAL_MEMORY;
	  }
	memset (m_scan_func_ptr, 0, (size_t) (downstream_depth + 1) * sizeof (UINTPTR));
      }

    /* this worker is the outer of the scan after the stage: that scan may hold its rows across the spilled rows */
    qexec_nl_batch_arm_phase2 (&thread_ref, m_xasl, m_stage_xasl);

    if (m_ctx->is_buildvalue)
      {
	m_ctx->bv_rh->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl->proc.buildvalue.agg_list, m_vd,
					m_xasl);
      }
    else
      {
	m_ctx->list_rh->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl, m_vd);
      }
    m_handlers_initialized = true;

    if (er_errid () != NO_ERROR)
      {
	return er_errid ();
      }
    return NO_ERROR;
  }

  /* a joined row goes on to the scans after the stage or to the result: not the stage's own work */
  bool emit_row (cubthread::entry & thread_ref)
  {
    HJOIN_TRACE_MARK mark;

    if (thread_ref.on_trace)
      {
	hjoin_trace_mark (&thread_ref, &mark);
      }
    bool ok = emit_row_work (thread_ref);
    if (thread_ref.on_trace)
      {
	hjoin_trace_add (&thread_ref, &mark, &m_own, -1);
      }
    return ok;
  }

  bool emit_row_work (cubthread::entry & thread_ref)
  {
    if (m_stage_xasl->scan_ptr == nullptr)
      {
	bool ok = m_ctx->is_buildvalue ? m_ctx->bv_rh->write (&thread_ref)
	  : m_ctx->list_rh->write (&thread_ref, m_xasl->outptr_list);
	if (!ok && m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    m_ctx->err_messages.move_top_error_message_to_this ();
	    m_ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	  }
	return ok && (m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT);
      }

    m_stage_xasl->scan_ptr->next_scan_on = false;
    if (qexec_reset_sa_inner_scan_block (&thread_ref, m_stage_xasl->scan_ptr) == S_ERROR)
      {
	m_ctx->err_messages.move_top_error_message_to_this ();
	m_ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	return false;
      }
    if (m_stage_xasl->scan_ptr->memoize_storage != nullptr)
      {
	m_stage_xasl->scan_ptr->memoize_storage->set_key_changed ();
      }

    return join_rows (thread_ref);
  }

  /* the rows the scans after the stage have, for the row handed to them or for the rows they held */
  bool join_rows (cubthread::entry & thread_ref)
  {
    SCAN_CODE xs = S_END;
    while ((xs = qexec_execute_scan_ptr (&thread_ref, m_stage_xasl->scan_ptr, m_xasl_state, m_scan_func_ptr))
	   == S_SUCCESS)
      {
	bool ok = m_ctx->is_buildvalue ? m_ctx->bv_rh->write (&thread_ref)
	  : m_ctx->list_rh->write (&thread_ref, m_xasl->outptr_list);
	if (!ok || m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    if (!ok && m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		m_ctx->err_messages.move_top_error_message_to_this ();
		m_ctx->interrupt.set_code (
		  parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	      }
	    return false;
	  }
      }
    if (xs == S_ERROR)
      {
	m_ctx->err_messages.move_top_error_message_to_this ();
	m_ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	return false;
      }
    return true;
  }

  void run_one_wave (cubthread::entry & thread_ref)
  {
    HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (m_stage_xasl->spec_list);
    HJOIN_PROBE_STATE *wps = spec->probe_state;
    HJOIN_BUILD_STATE *bs = wps->build_state;
    HJOIN_HT *ht_p = m_ctx->wave_ht;
    QFILE_LIST_ID *p_list = m_ctx->wave_p_list;
    size_t n_pages = m_ctx->pages.size ();
    bool use_bm = (m_ctx->wave_is_multi_chunk && !m_ctx->page_matched.empty ());
    bool stop = false;

    while (!stop)
      {
	if (m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    break;
	  }

	bool continue_checking = false;
	if (logtb_is_interrupted_tran (&thread_ref, false, &continue_checking, thread_ref.tran_index))
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	    m_ctx->err_messages.move_top_error_message_to_this ();
	    m_ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
	    break;
	  }

	size_t page_idx = m_ctx->next_page.fetch_add (1, std::memory_order_relaxed);
	if (page_idx >= n_pages)
	  {
	    break;
	  }

	const hjoin_p2_page_ref & ref = m_ctx->pages[page_idx];
	PAGE_PTR pg = qmgr_get_old_page_read_only (&thread_ref, CONST_CAST (VPID *, &ref.vpid), ref.tfile);
	if (pg == nullptr)
	  {
	    m_ctx->err_messages.move_top_error_message_to_this ();
	    m_ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    break;
	  }

	int tpl_cnt = QFILE_GET_TUPLE_COUNT (pg);
	if (tpl_cnt == QFILE_OVERFLOW_TUPLE_COUNT_FLAG || tpl_cnt <= 0)
	  {
	    qmgr_free_old_page (&thread_ref, pg, ref.tfile);
	    continue;
	  }

	bool has_ovf = (QFILE_GET_OVERFLOW_PAGE_ID (pg) != NULL_PAGEID);
	char *cur_tpl = (char *) pg + QFILE_PAGE_HEADER_SIZE;
	uint8_t *bm = nullptr;
	if (use_bm)
	  {
	    std::vector<uint8_t> & pbm = m_ctx->page_matched[page_idx];
	    if (pbm.size () < (size_t) tpl_cnt)
	      {
		try
		  {
		    pbm.assign ((size_t) tpl_cnt, 0);
		  }
		catch (const std::bad_alloc &)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) tpl_cnt);
		    m_ctx->err_messages.move_top_error_message_to_this ();
		    m_ctx->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    qmgr_free_old_page (&thread_ref, pg, ref.tfile);
		    stop = true;
		    break;
		  }
	      }
	    bm = pbm.data ();
	  }

	for (int t = 0; t < tpl_cnt && !stop; t++)
	  {
	    QFILE_TUPLE tpl_ptr = nullptr;
	    if (has_ovf)
	      {
		if (qfile_assemble_overflow_tuple (&thread_ref, pg, &m_ovf_rec, ref.tfile) != NO_ERROR)
		  {
		    m_ctx->err_messages.move_top_error_message_to_this ();
		    m_ctx->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    stop = true;
		    break;
		  }
		tpl_ptr = m_ovf_rec.tpl;
	      }
	    else
	      {
		tpl_ptr = cur_tpl;
	      }
	    cur_tpl += QFILE_GET_TUPLE_LENGTH (cur_tpl);

	    bool already_matched = (bm != nullptr && bm[t] != 0);
	    if (already_matched && (wps->join_type == JOIN_SEMI || wps->join_type == JOIN_ANTI))
	      {
		continue;
	      }

	    if ((t & 63) == 0 && m_ctx->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		stop = true;
		break;
	      }

	    m_local_probe_rows++;

	    QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	    qfile_slot_set_tuple_ptr_and_layout (&p_rec, tpl_ptr, 0, &p_list->type_list);

	    if (hjoin_upstream_restore (&thread_ref, &m_w_upstream, m_xasl, m_stage_xasl, &p_rec, m_xasl_state)
		!= NO_ERROR)
	      {
		m_ctx->err_messages.move_top_error_message_to_this ();
		m_ctx->interrupt.set_code (
		  parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		stop = true;
		break;
	      }

	    if (ht_p == nullptr)
	      {
		/* Empty build partition: LEFT/ANTI emit unmatched probe rows once. */
		hjoin_null_pad_val_list (m_stage_xasl->val_list);
		int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
		if (pf < 0)
		  {
		    m_ctx->err_messages.move_top_error_message_to_this ();
		    m_ctx->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    stop = true;
		    break;
		  }
		if (pf > 0)
		  {
		    m_local_matched_rows++;
		    if (!emit_row (thread_ref))
		      {
			stop = true;
			break;
		      }
		  }
		continue;
	      }

	    UINT32 h32 = 0;
	    int krc = hjoin_probe_eval_keys (&thread_ref, spec, wps, m_vd, &h32);
	    if (krc < 0)
	      {
		m_ctx->err_messages.move_top_error_message_to_this ();
		m_ctx->interrupt.set_code (
		  parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		stop = true;
		break;
	      }

	    bool row_matched_now = false;
	    if (krc > 0 && ht_p->n_entries > 0)
	      {
		size_t b = hjoin_bucket_idx (hjoin_mix64 (h32), ht_p->bucket_bits);
		for (HJOIN_ENTRY * e = ht_p->buckets[b]; e != nullptr && !stop; e = e->next)
		  {
		    if (e->hash32 != h32)
		      {
			continue;
		      }
		    int eq = hjoin_tuple_keys_equal (&bs->type_list, hjoin_entry_tuple (e), wps->key_domains,
						     wps->key_cnt, wps->probe_key_vals, wps->build_key_vals);
		    if (eq < 0)
		      {
			m_ctx->err_messages.move_top_error_message_to_this ();
			m_ctx->interrupt.set_code (
			  parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			stop = true;
			break;
		      }
		    if (eq == 0)
		      {
			continue;
		      }

		    if (wps->build_val_cnt > 0
			&& hjoin_decode_build_payload (&bs->type_list, hjoin_entry_tuple (e), m_stage_xasl->val_list,
						       wps->build_val_pos, wps->build_val_cnt, true) != NO_ERROR)
		      {
			m_ctx->err_messages.move_top_error_message_to_this ();
			m_ctx->interrupt.set_code (
			  parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			stop = true;
			break;
		      }

		    if (m_stage_xasl->during_join_pred != nullptr)
		      {
			DB_LOGICAL dj = eval_pred (&thread_ref, m_stage_xasl->during_join_pred, m_vd, nullptr);
			if (dj == V_ERROR)
			  {
			    m_ctx->err_messages.move_top_error_message_to_this ();
			    m_ctx->interrupt.set_code (
			      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			    stop = true;
			    break;
			  }
			if (dj != V_TRUE)
			  {
			    continue;
			  }
		      }

		    row_matched_now = true;
		    if (bm != nullptr)
		      {
			bm[t] = 1;
		      }

		    if (wps->join_type == JOIN_ANTI)
		      {
			break;
		      }

		    int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
		    if (pf < 0)
		      {
			m_ctx->err_messages.move_top_error_message_to_this ();
			m_ctx->interrupt.set_code (
			  parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			stop = true;
			break;
		      }
		    if (pf > 0)
		      {
			m_local_matched_rows++;
			if (!emit_row (thread_ref))
			  {
			    stop = true;
			    break;
			  }
			if (hjoin_probe_rebind_keys (&thread_ref, m_stage_xasl, spec, wps, m_vd,
						     e->next != nullptr && wps->join_type != JOIN_SEMI) != NO_ERROR)
			  {
			    m_ctx->err_messages.move_top_error_message_to_this ();
			    m_ctx->interrupt.set_code (
			      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			    stop = true;
			    break;
			  }
		      }

		    if (wps->join_type == JOIN_SEMI)
		      {
			break;
		      }
		  }
	      }

	    if (!stop && m_ctx->wave_is_final_chunk
		&& (wps->join_type == JOIN_LEFT || wps->join_type == JOIN_ANTI))
	      {
		if (!(row_matched_now || already_matched))
		  {
		    hjoin_null_pad_val_list (m_stage_xasl->val_list);
		    int pf = hjoin_probe_eval_post_filters (&thread_ref, m_stage_xasl, m_xasl_state);
		    if (pf < 0)
		      {
			m_ctx->err_messages.move_top_error_message_to_this ();
			m_ctx->interrupt.set_code (
			  parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			stop = true;
			break;
		      }
		    if (pf > 0)
		      {
			m_local_matched_rows++;
			if (!emit_row (thread_ref))
			  {
			    stop = true;
			    break;
			  }
		      }
		  }
	      }
	  }

	qmgr_free_old_page (&thread_ref, pg, ref.tfile);
      }

    /* the rows the scans after the stage still hold in a batch are joined before the wave ends */
    if (!stop && m_ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
	&& m_stage_xasl->scan_ptr != nullptr && qexec_nl_batch_flush_worker (m_stage_xasl))
      {
	HJOIN_TRACE_MARK mark;

	hjoin_trace_mark (&thread_ref, &mark);
	(void) join_rows (thread_ref);
	hjoin_trace_add (&thread_ref, &mark, &m_own, -1);
      }

    /* Clear borrowed build payload slots before the leader destroys wave_ht after the wave barrier. */
    hjoin_null_pad_val_list (m_stage_xasl->val_list);
  }

  void wave_loop (cubthread::entry & thread_ref)
  {
    UINT64 my_gen = 0;

    for (;;)
      {
	{
	  std::unique_lock<std::mutex> lk (m_ctx->wave_mu);
	  m_ctx->wave_cv.wait (lk, [&] () { return m_ctx->wave_gen != my_gen || m_ctx->stage_done; });
	  if (m_ctx->stage_done)
	    {
	      break;
	    }
	  my_gen = m_ctx->wave_gen;
	}

	HJOIN_TRACE_MARK mark;

	hjoin_trace_mark (&thread_ref, &mark);
	run_one_wave (thread_ref);
	hjoin_trace_add (&thread_ref, &mark, &m_own, 1);

	{
	  std::lock_guard<std::mutex> lk (m_ctx->wave_mu);
	  m_ctx->wave_pending--;
	  if (m_ctx->wave_pending == 0)
	    {
	      m_ctx->done_cv.notify_one ();
	    }
	}
      }
  }

  void finalize (cubthread::entry & thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);

    if (m_ovf_rec.tpl != nullptr)
      {
	db_private_free_and_init (&thread_ref, m_ovf_rec.tpl);
	m_ovf_rec.size = 0;
      }

    if (m_scan_func_ptr != nullptr)
      {
	db_private_free_and_init (&thread_ref, m_scan_func_ptr);
      }

    if (m_handlers_initialized)
      {
	if (m_ctx->is_buildvalue)
	  {
	    m_ctx->bv_rh->write_finalize (&thread_ref);
	  }
	else
	  {
	    m_ctx->list_rh->write_finalize (&thread_ref);
	  }
      }

    {
      std::lock_guard<std::mutex> lk (m_ctx->stat_mu);
      m_ctx->p2_probe_rows += m_local_probe_rows;
      m_ctx->p2_matched_rows += m_local_matched_rows;
      m_ctx->p2_work.fetches += m_own.fetches;
      m_ctx->p2_work.ioreads += m_own.ioreads;
      hjoin_stat_range_add (&m_ctx->p2_usec, (UINT64) MAX (m_own.usec, 0), m_ctx->p2_merged++ == 0);
    }

    hjoin_upstream_clear (&m_w_upstream);

    if (m_xasl != nullptr)
      {
	parallel_query::interrupt::interrupt_code code = m_ctx->interrupt.get_code ();
	bool has_err = (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
			&& code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED);

	hjoin_probe_unbind_worker_chain (&thread_ref, m_xasl, m_ctx->root_xasl, has_err);

	for (XASL_NODE * xptr = (m_stage_xasl != nullptr) ? m_stage_xasl->scan_ptr : nullptr; xptr != nullptr;
	     xptr = xptr->scan_ptr)
	  {
	    ACCESS_SPEC_TYPE *specp = xptr->spec_list;
	    if (specp == nullptr || specp->type == TARGET_HASH_PROBE)
	      {
		continue;
	      }
	    if (xptr->curr_spec != nullptr)
	      {
		scan_end_scan (&thread_ref, &specp->s_id);
		scan_close_scan (&thread_ref, &specp->s_id);
		xptr->curr_spec = nullptr;
	      }
	    if (specp->type == TARGET_CLASS && specp->parts != nullptr)
	      {
		specp->curent = nullptr;
	      }
	    if (specp->type == TARGET_CLASS && specp->indexptr != nullptr)
	      {
		BTID_COPY (&specp->indexptr->btid, &specp->btid);
	      }
	  }
      }

    if (m_xasl_state != nullptr)
      {
	qexec_free_xasl_state (&thread_ref, m_xasl_state);
	m_xasl_state = nullptr;
      }

    if (m_xasl != nullptr)
      {
	if (!m_ctx->uses_xasl_clone)
	  {
	    qexec_clear_xasl (&thread_ref, m_xasl, true, false);
	    XASL_SET_FLAG (m_xasl, XASL_DECACHE_CLONE);
	  }
	qexec_clear_xasl (&thread_ref, m_xasl, true, false);
      }

    pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
    if (m_ctx->uses_xasl_clone)
      {
	if (m_xasl_clone.xasl != nullptr)
	  {
	    xcache_retire_clone (&thread_ref, m_xasl_cache_entry, &m_xasl_clone);
	  }
	if (m_xasl_cache_entry != nullptr)
	  {
	    xcache_unfix (&thread_ref, m_xasl_cache_entry);
	  }
      }
    else if (m_xasl_unpack_info != nullptr)
      {
	free_xasl_unpack_info (&thread_ref, m_xasl_unpack_info);
      }
    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);

    if (thread_ref.m_px_stats != nullptr)
      {
	pthread_mutex_lock (&main_thread_p->m_px_stats_mutex);
	if (m_ctx->px_stats == nullptr)
	  {
	    m_ctx->px_stats = (UINT64 *) calloc (perfmon_get_number_of_statistic_values (), sizeof (UINT64));
	  }
	if (m_ctx->px_stats != nullptr)
	  {
	    perfmon_merge_values (m_ctx->px_stats, thread_ref.m_px_stats);
	  }
	perfmon_destroy_parallel_stats (&thread_ref);
	pthread_mutex_unlock (&main_thread_p->m_px_stats_mutex);
      }
  }

  THREAD_ENTRY *m_parent_thread_p;
  hjoin_p2_px_ctx *m_ctx;
  XASL_NODE *m_xasl_tree;
  XASL_NODE *m_xasl;
  XASL_NODE *m_stage_xasl;
  XASL_UNPACK_INFO *m_xasl_unpack_info;
  XASL_CACHE_ENTRY *m_xasl_cache_entry;
  XASL_CLONE m_xasl_clone;
  XASL_STATE *m_xasl_state;
  VAL_DESCR *m_vd;
  UINTPTR *m_scan_func_ptr;
  HJOIN_UPSTREAM_TUPLE m_w_upstream;
  QFILE_TUPLE_RECORD m_ovf_rec;
  bool m_handlers_initialized;
  UINT64 m_local_probe_rows;
  UINT64 m_local_matched_rows;
  HJOIN_TRACE_WORK m_own;	/* reading and joining the spilled rows, without the scans after the stage */
};

static int
hjoin_p2_px_collect_pages (THREAD_ENTRY * thread_p, QFILE_LIST_ID * p_list, std::vector<hjoin_p2_page_ref> & out_pages)
{
  out_pages.clear ();
  if (p_list == nullptr || p_list->tuple_cnt <= 0)
    {
      return NO_ERROR;
    }

  QFILE_LIST_SECTOR_SCAN_INFO sscan;
  int err = qfile_open_list_sector_scan (thread_p, p_list, &sscan);
  if (err != NO_ERROR)
    {
      return err;
    }

  try
    {
      if (sscan.sector_info.membuf_tfile != nullptr)
	{
	  for (int pid = 0; pid <= sscan.sector_info.membuf_tfile->membuf_last; pid++)
	    {
	      hjoin_p2_page_ref ref;
	      ref.vpid.volid = NULL_VOLID;
	      ref.vpid.pageid = pid;
	      ref.tfile = sscan.sector_info.membuf_tfile;
	      out_pages.push_back (ref);
	    }
	}

      for (int s = 0; s < sscan.sector_info.sector_cnt; s++)
	{
	  VSID vsid = sscan.sector_info.sectors[s].vsid;
	  UINT64 bm = sscan.sector_info.sectors[s].page_bitmap;
	  QMGR_TEMP_FILE *tf = (QMGR_TEMP_FILE *) sscan.sector_info.tfiles[s];
	  VPID vpid;
	  while (qfile_sector_bitmap_next_vpid (&vsid, &bm, &vpid))
	    {
	      hjoin_p2_page_ref ref;
	      ref.vpid = vpid;
	      ref.tfile = tf;
	      out_pages.push_back (ref);
	    }
	}
    }
  catch (const std::bad_alloc &)
    {
      qfile_close_list_sector_scan (thread_p, &sscan);
      out_pages.clear ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_page_ref));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  qfile_close_list_sector_scan (thread_p, &sscan);
  return NO_ERROR;
}
/* *INDENT-ON* */

static void
hjoin_p2_px_destroy (THREAD_ENTRY * thread_p, hjoin_p2_px_ctx * ctx)
{
  if (ctx == nullptr)
    {
      return;
    }
  if (ctx->worker_manager != nullptr)
    {
      ctx->worker_manager->release_workers ();
      ctx->worker_manager = nullptr;
    }
  if (ctx->list_rh != nullptr)
    {
      /* the workers' lists that read () did not take (an error, a cancel) are freed here, not by the destructor */
      ctx->list_rh->read_finalize (thread_p);
      delete ctx->list_rh;
      ctx->list_rh = nullptr;
    }
  if (ctx->bv_rh != nullptr)
    {
      ctx->bv_rh->read_finalize (thread_p);
      delete ctx->bv_rh;
      ctx->bv_rh = nullptr;
    }
  if (ctx->snapshot_xasl_state != nullptr)
    {
      qexec_free_xasl_state (thread_p, ctx->snapshot_xasl_state);
      ctx->snapshot_xasl_state = nullptr;
    }
  if (ctx->px_stats != nullptr)
    {
      free (ctx->px_stats);
      ctx->px_stats = nullptr;
    }
  delete ctx;
}

/* *INDENT-OFF* */
static int
hjoin_p2_px_try_start (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, int stage_level,
		       XASL_STATE * xasl_state, UINT64 total_pages, hjoin_p2_px_ctx ** out_ctx)
{
  *out_ctx = nullptr;

  if (root_xasl == nullptr || stage_xasl == nullptr || stage_xasl->spec_list == nullptr
      || !XASL_IS_FLAGED (root_xasl, XASL_HASH_PROBE_EXCHANGE_ELIGIBLE))
    {
      return NO_ERROR;
    }
  if (ACCESS_SPEC_IS_FLAGED (stage_xasl->spec_list, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN))
    {
      return NO_ERROR;
    }
  if (root_xasl->parallelism == 0 || root_xasl->parallelism == 1)
    {
      return NO_ERROR;
    }
  if (root_xasl->parallelism < 0 && prm_get_integer_value (PRM_ID_PARALLELISM) < 2)
    {
      return NO_ERROR;
    }
  if (parallel_query::is_under_system_operation ())
    {
      return NO_ERROR;
    }
  if (root_xasl->type == BUILDVALUE_PROC && root_xasl->proc.buildvalue.agg_list == nullptr)
    {
      return NO_ERROR;
    }
  if (root_xasl->type != BUILDLIST_PROC && root_xasl->type != BUILDVALUE_PROC && root_xasl->type != HASHBUILD_PROC)
    {
      return NO_ERROR;
    }

  int deg = (int) parallel_query::compute_parallel_degree (parallel_query::parallel_type::HASH_JOIN, total_pages,
							   root_xasl->parallelism);
  if (deg < 2)
    {
      return NO_ERROR;
    }

  QMGR_QUERY_ENTRY *qentry = qmgr_get_query_entry (thread_p, xasl_state->query_id, thread_p->tran_index);
  if (qentry == nullptr)
    {
      return NO_ERROR;
    }

  int sha_nz = qentry->xasl_id.sha1.h[0] | qentry->xasl_id.sha1.h[1] | qentry->xasl_id.sha1.h[2]
    | qentry->xasl_id.sha1.h[3] | qentry->xasl_id.sha1.h[4];
  THREAD_ENTRY *main_thread_p = thread_get_main_thread (thread_p);
  if (sha_nz == 0 && main_thread_p->xasl_unpack_info_ptr == nullptr)
    {
      return NO_ERROR;
    }

  parallel_query::worker_manager *wm = parallel_query::worker_manager::try_reserve_workers (deg);
  if (wm == nullptr)
    {
      return NO_ERROR;
    }
  int w_cnt = wm->get_reserved_workers ();
  if (w_cnt < 2)
    {
      wm->release_workers ();
      return NO_ERROR;
    }

  hjoin_p2_px_ctx *ctx = nullptr;
  try
    {
      ctx = new hjoin_p2_px_ctx ();
    }
  catch (const std::bad_alloc &)
    {
      ctx = nullptr;
    }
  if (ctx == nullptr)
    {
      wm->release_workers ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_px_ctx));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  ctx->root_xasl = root_xasl;
  ctx->stage_xasl = stage_xasl;
  ctx->stage_level = stage_level;
  ctx->query_id = xasl_state->query_id;
  ctx->is_buildvalue = (root_xasl->type == BUILDVALUE_PROC);
  ctx->uses_xasl_clone = (sha_nz != 0);
  ctx->num_workers = w_cnt;
  ctx->query_entry = qentry;
  ctx->worker_manager = wm;

  ctx->snapshot_xasl_state = qexec_deep_copy_xasl_state (thread_p, xasl_state);
  if (ctx->snapshot_xasl_state == nullptr)
    {
      hjoin_p2_px_destroy (thread_p, ctx);
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	}
      return ER_FAILED;
    }

  if (thread_p->m_px_orig_thread_entry == nullptr)
    {
      thread_p->m_px_orig_thread_entry = thread_p;
    }

  ctx->pre_exec_info.capture_precomp_vals (root_xasl);
  if (stage_xasl->scan_ptr != nullptr)
    {
      ctx->pre_exec_info.capture_pre_execution_info (stage_xasl->scan_ptr);
    }

  ctx->interrupt.clear ();

  if (ctx->is_buildvalue)
    {
      try
	{
	  ctx->bv_rh = new
	    parallel_scan::result_handler<parallel_scan::RESULT_TYPE::BUILDVALUE_OPT> (ctx->query_id, &ctx->interrupt,
										       &ctx->err_messages, w_cnt,
										       root_xasl->proc.buildvalue.
										       agg_list);
	}
      catch (const std::bad_alloc &)
	{
	  ctx->bv_rh = nullptr;
	}
      if (ctx->bv_rh == nullptr)
	{
	  hjoin_p2_px_destroy (thread_p, ctx);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*ctx->bv_rh));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (ctx->bv_rh->rehome_agg_list (thread_p, parallel_scan::agg_rehome_dir::BORROW) == S_ERROR)
	{
	  hjoin_p2_px_destroy (thread_p, ctx);
	  return ER_FAILED;
	}
      ctx->bv_borrowed = true;
      ctx->bv_rh->read_initialize (thread_p);
    }
  else
    {
      try
	{
	  ctx->list_rh = new
	    parallel_scan::result_handler<parallel_scan::RESULT_TYPE::MERGEABLE_LIST> (ctx->query_id, &ctx->interrupt,
										       &ctx->err_messages, w_cnt,
										       root_xasl);
	}
      catch (const std::bad_alloc &)
	{
	  ctx->list_rh = nullptr;
	}
      if (ctx->list_rh == nullptr)
	{
	  hjoin_p2_px_destroy (thread_p, ctx);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*ctx->list_rh));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      ctx->list_rh->set_orig_vd (&xasl_state->vd);
      ctx->list_rh->set_instnum_seed ((root_xasl->list_id != nullptr) ? root_xasl->list_id->tuple_cnt : 0);
      if (root_xasl->type == HASHBUILD_PROC)
	{
	  /* the build holds the rows of its first scan already */
	  ctx->list_rh->set_hashbuild_append ();
	}
      ctx->list_rh->read_initialize (thread_p);
    }

  int pushed = 0;
  for (int i = 0; i < w_cnt; i++)
    {
      hjoin_p2_worker_task *t = (hjoin_p2_worker_task *) malloc (sizeof (hjoin_p2_worker_task));
      if (t == nullptr)
	{
	  {
	    std::lock_guard<std::mutex> lk (ctx->wave_mu);
	    ctx->stage_done = true;
	    ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	  }
	  ctx->wave_cv.notify_all ();
	  wm->wait_workers ();
	  if (ctx->is_buildvalue && ctx->bv_borrowed)
	    {
	      (void) ctx->bv_rh->rehome_agg_list (thread_p,
						  (pushed > 0) ? parallel_scan::agg_rehome_dir::DISCARD
						  : parallel_scan::agg_rehome_dir::RESTORE);
	      ctx->bv_borrowed = false;
	    }
	  hjoin_p2_px_destroy (thread_p, ctx);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_p2_worker_task));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      t = placement_new (t, thread_p, ctx);
      wm->push_task (t);
      pushed++;
    }

  /* Wait for every worker to complete initialize() before releasing wave 1. */
  {
    std::unique_lock<std::mutex> lk (ctx->wave_mu);
    ctx->done_cv.wait (lk, [&] () { return ctx->init_done_cnt == w_cnt; });
    if (ctx->init_failed)
      {
	ctx->stage_done = true;
	lk.unlock ();
	ctx->wave_cv.notify_all ();
	wm->wait_workers ();
	if (ctx->is_buildvalue && ctx->bv_borrowed)
	  {
	    (void) ctx->bv_rh->read (thread_p, root_xasl->proc.buildvalue.agg_list);
	    ctx->bv_borrowed = false;
	  }
	{
	  std::lock_guard<std::mutex> elock (ctx->err_messages.m_mutex);
	  if (!ctx->err_messages.m_error_messages.empty () && er_errid () == NO_ERROR)
	    {
	      cuberr::context::get_thread_local_error ().swap (*ctx->err_messages.m_error_messages[0]);
	    }
	}
	hjoin_p2_px_destroy (thread_p, ctx);
	return ER_FAILED;
      }
  }

  *out_ctx = ctx;
  return NO_ERROR;
}
/* *INDENT-ON* */

/* *INDENT-OFF* */
static int
hjoin_p2_px_run_wave (hjoin_p2_px_ctx * ctx, HJOIN_HT * ht_p, QFILE_LIST_ID * p_list, bool is_multi_chunk,
		      bool is_final_chunk, bool * stop_early)
{
  if (ctx->pages.empty ())
    {
      return NO_ERROR;
    }

  ctx->wave_ht = ht_p;
  ctx->wave_p_list = p_list;
  ctx->wave_is_multi_chunk = is_multi_chunk;
  ctx->wave_is_final_chunk = is_final_chunk;
  ctx->next_page.store (0, std::memory_order_relaxed);

  {
    std::lock_guard<std::mutex> lk (ctx->wave_mu);
    ctx->wave_pending = ctx->num_workers;
    ctx->wave_gen++;
  }
  ctx->wave_cv.notify_all ();

  {
    std::unique_lock<std::mutex> lk (ctx->wave_mu);
    ctx->done_cv.wait (lk, [&] () { return ctx->wave_pending == 0; });
  }

  parallel_query::interrupt::interrupt_code code = ctx->interrupt.get_code ();
  if (code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
    {
      *stop_early = true;
      return NO_ERROR;
    }
  if (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
    {
      return ER_FAILED;
    }
  return NO_ERROR;
}
/* *INDENT-ON* */

/* *INDENT-OFF* */
static int
hjoin_p2_px_finish (THREAD_ENTRY * thread_p, hjoin_p2_px_ctx * ctx, HJOIN_PROBE_STATE * ps, bool had_leader_error,
		    bool * stop_early)
{
  if (ctx == nullptr)
    {
      return NO_ERROR;
    }

  {
    std::lock_guard<std::mutex> lk (ctx->wave_mu);
    if (had_leader_error
	&& ctx->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
      {
	ctx->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
      }
    ctx->stage_done = true;
  }
  ctx->wave_cv.notify_all ();

  if (ctx->worker_manager != nullptr)
    {
      ctx->worker_manager->wait_workers ();
    }

  if (ctx->px_stats != nullptr)
    {
      perfmon_add_values_to_local (thread_p, ctx->px_stats);
    }

  ps->phase2_probe_rows += ctx->p2_probe_rows;
  ps->matched_rows += ctx->p2_matched_rows;
  ps->phase2_matched_rows += ctx->p2_matched_rows;
  ps->p2_workers = (UINT32) ctx->num_workers;
  ps->p2_own.fetches += ctx->p2_work.fetches;
  ps->p2_own.ioreads += ctx->p2_work.ioreads;
  ps->p2_worker_usec = ctx->p2_usec;

  parallel_query::interrupt::interrupt_code code = ctx->interrupt.get_code ();
  bool ok_or_limit = (!had_leader_error
		      && (code == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
			  || code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED));

  int ret = NO_ERROR;
  if (ok_or_limit)
    {
      SCAN_CODE rc = S_END;
      if (ctx->is_buildvalue)
	{
	  rc = ctx->bv_rh->read (thread_p, ctx->root_xasl->proc.buildvalue.agg_list);
	  ctx->bv_borrowed = false;
	}
      else
	{
	  rc = ctx->list_rh->read (thread_p, ctx->root_xasl->list_id);
	}

      if (rc == S_ERROR)
	{
	  std::lock_guard<std::mutex> elock (ctx->err_messages.m_mutex);
	  if (!ctx->err_messages.m_error_messages.empty () && er_errid () == NO_ERROR)
	    {
	      cuberr::context::get_thread_local_error ().swap (*ctx->err_messages.m_error_messages[0]);
	    }
	  ret = ER_FAILED;
	}
      else if (code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
	{
	  *stop_early = true;
	  ctx->root_xasl->instnum_flag |= XASL_INSTNUM_FLAG_SCAN_STOP;
	}
    }
  else
    {
      if (ctx->is_buildvalue && ctx->bv_borrowed && ctx->bv_rh != nullptr)
	{
	  (void) ctx->bv_rh->read (thread_p, ctx->root_xasl->proc.buildvalue.agg_list);
	  ctx->bv_borrowed = false;
	}
      {
	std::lock_guard<std::mutex> elock (ctx->err_messages.m_mutex);
	if (!ctx->err_messages.m_error_messages.empty ()
	    && (code == parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD
		|| code == parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD
		|| er_errid () == NO_ERROR))
	  {
	    cuberr::context::get_thread_local_error ().swap (*ctx->err_messages.m_error_messages[0]);
	  }
      }
      ret = ER_FAILED;
    }

  hjoin_p2_px_destroy (thread_p, ctx);
  return ret;
}
/* *INDENT-ON* */

#endif /* SERVER_MODE */

static int
hjoin_p2_drain_stage (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, int stage_level,
		      XASL_STATE * xasl_state, QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs,
		      bool * stop_early)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = (ps != NULL) ? ps->build_state : NULL;
  int err = NO_ERROR;
  (void) stage_level;

  if (ps != NULL && ps->spill_merge_err != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ps->spill_merge_err, 1, sizeof (QFILE_LIST_ID *));
      return ps->spill_merge_err;
    }

  if (ps == NULL || bs == NULL || !bs->spilled)
    {
      return NO_ERROR;
    }

  /* Free resident HT_k[0] immediately before loading spilled partitions to stay within per-node budget. */
  hjoin_ht_destroy (bs->ht0);
  bs->ht0 = NULL;

  int first_part = bs->resident_parts;

  /* Pre-merge leader + worker spill lists across all spilled partitions so we know exact total probe pages. The
   * workers are counted from the pages of the larger side: a few probe rows may match many build rows. A build
   * that workers wrote is in many files, each with a partly filled last page: one page a file is left out. */
  UINT64 total_p2_probe_pages = 0;
  UINT64 total_p2_build_pages = 0;
  for (int p = first_part; p < bs->num_parts; p++)
    {
      UINT64 build_files = (UINT64) bs->extra_build_spill[p].size () + (bs->build_spill[p] != NULL ? 1 : 0);

      err = hjoin_merge_spill_extras (thread_p, &ps->probe_spill[p], &ps->probe_spill_closed[p],
				      ps->extra_probe_spill[p]);
      if (err != NO_ERROR)
	{
	  return err;
	}
      err = hjoin_merge_spill_extras (thread_p, &bs->build_spill[p], &bs->spill_closed[p], bs->extra_build_spill[p]);
      if (err != NO_ERROR)
	{
	  return err;
	}
      if (ps->probe_spill[p] != NULL && ps->probe_spill[p]->tuple_cnt > 0)
	{
	  total_p2_probe_pages += (UINT64) MAX (ps->probe_spill[p]->page_cnt, 1);
	  if (bs->build_spill[p] != NULL && (UINT64) MAX (bs->build_spill[p]->page_cnt, 0) > build_files)
	    {
	      total_p2_build_pages += (UINT64) bs->build_spill[p]->page_cnt - build_files;
	    }
	}
    }

#if defined (SERVER_MODE)
  hjoin_p2_px_ctx *p2_ctx = nullptr;
  if (total_p2_probe_pages > 0)
    {
      err = hjoin_p2_px_try_start (thread_p, root_xasl, stage_xasl, stage_level, xasl_state,
				   MAX (total_p2_probe_pages, total_p2_build_pages), &p2_ctx);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }
  if (p2_ctx == nullptr)
#endif /* SERVER_MODE */
    {
      err = hjoin_ensure_root_list_appendable (thread_p, root_xasl);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  for (int p = first_part; p < bs->num_parts && !(*stop_early) && err == NO_ERROR; p++)
    {
      if (hjoin_check_interrupted (thread_p))
	{
	  err = ER_INTERRUPTED;
	  break;
	}

      QFILE_LIST_ID *p_list = ps->probe_spill[p];
      QFILE_LIST_ID *b_list = bs->build_spill[p];

      if (p_list == NULL || p_list->tuple_cnt == 0)
	{
	  if (b_list != NULL)
	    {
	      qfile_destroy_list (thread_p, b_list);
	      QFILE_FREE_AND_INIT_LIST_ID (bs->build_spill[p]);
	    }
	  if (p_list != NULL)
	    {
	      qfile_destroy_list (thread_p, p_list);
	      QFILE_FREE_AND_INIT_LIST_ID (ps->probe_spill[p]);
	    }
	  continue;
	}

      /* Empty build partition: INNER/SEMI skip completely; LEFT/ANTI emit unmatched probe rows once. */
      if (b_list == NULL || b_list->tuple_cnt == 0)
	{
	  if (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI)
	    {
#if defined (SERVER_MODE)
	      if (p2_ctx != nullptr)
		{
		  err = hjoin_p2_px_collect_pages (thread_p, p_list, p2_ctx->pages);
		  p2_ctx->page_matched.clear ();
		  if (err == NO_ERROR)
		    {
		      HJOIN_TRACE_MARK mark;

		      /* waiting for the workers is not this thread's work */
		      hjoin_trace_mark (thread_p, &mark);
		      err = hjoin_p2_px_run_wave (p2_ctx, nullptr, p_list, false, true, stop_early);
		      hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
		    }
		}
	      else
#endif /* SERVER_MODE */
		{
		  QFILE_LIST_SCAN_ID p_scan;
		  QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
		  if (qfile_open_list_scan (p_list, &p_scan) != NO_ERROR)
		    {
		      err = ER_FAILED;
		    }
		  else
		    {
		      SCAN_CODE sc = S_END;
		      while (!(*stop_early) && err == NO_ERROR
			     && (sc = qfile_scan_list_next (thread_p, &p_scan, &p_rec, PEEK)) == S_SUCCESS)
			{
			  if (hjoin_check_interrupted (thread_p))
			    {
			      err = ER_INTERRUPTED;
			      break;
			    }
			  ps->phase2_probe_rows++;
			  if (hjoin_upstream_restore (thread_p, &ps->upstream, root_xasl, stage_xasl, &p_rec,
						      xasl_state) != NO_ERROR)
			    {
			      err = ER_FAILED;
			      break;
			    }
			  hjoin_null_pad_val_list (stage_xasl->val_list);
			  int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
			  if (pf < 0)
			    {
			      err = ER_FAILED;
			      break;
			    }
			  if (pf > 0)
			    {
			      ps->matched_rows++;
			      ps->phase2_matched_rows++;
			      if (hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec,
						     downstream_fncs, stop_early) != NO_ERROR)
				{
				  err = ER_FAILED;
				  break;
				}
			    }
			}
		      qfile_close_scan (thread_p, &p_scan);
		      if (err == NO_ERROR && sc == S_ERROR)
			{
			  err = ER_FAILED;
			}
		    }
		}
	    }
	  if (b_list != NULL)
	    {
	      qfile_destroy_list (thread_p, b_list);
	      QFILE_FREE_AND_INIT_LIST_ID (bs->build_spill[p]);
	    }
	  qfile_destroy_list (thread_p, p_list);
	  QFILE_FREE_AND_INIT_LIST_ID (ps->probe_spill[p]);
	  continue;
	}

      /* Non-empty build_spill[p] and probe_spill[p]: budget-bounded chunked multi-pass. */
      QFILE_LIST_SCAN_ID b_scan;
      QFILE_TUPLE_RECORD b_rec = QFILE_TUPLE_RECORD_INITIALIZER;
      bool build_eof = false;
      bool is_multi_chunk = false;
      unsigned char *p2_matched = NULL;
      INT64 n_probe_rows = p_list->tuple_cnt;
      DB_VALUE *b_key_raw = (DB_VALUE *) calloc (ps->key_cnt, sizeof (DB_VALUE));
      const DB_VALUE **b_key_ptrs = (const DB_VALUE **) malloc (sizeof (DB_VALUE *) * ps->key_cnt);

      if (b_key_raw == NULL || b_key_ptrs == NULL)
	{
	  free (b_key_raw);
	  free (b_key_ptrs);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE) * ps->key_cnt);
	  err = ER_OUT_OF_VIRTUAL_MEMORY;
	  break;
	}
      for (int i = 0; i < ps->key_cnt; i++)
	{
	  db_make_null (&b_key_raw[i]);
	}

#if defined (SERVER_MODE)
      if (p2_ctx != nullptr)
	{
	  err = hjoin_p2_px_collect_pages (thread_p, p_list, p2_ctx->pages);
	  p2_ctx->page_matched.clear ();
	  if (err != NO_ERROR)
	    {
	      for (int i = 0; i < ps->key_cnt; i++)
		{
		  pr_clear_value (&b_key_raw[i]);
		}
	      free (b_key_raw);
	      free (b_key_ptrs);
	      break;
	    }
	}
#endif /* SERVER_MODE */

      if (qfile_open_list_scan (b_list, &b_scan) != NO_ERROR)
	{
	  for (int i = 0; i < ps->key_cnt; i++)
	    {
	      pr_clear_value (&b_key_raw[i]);
	    }
	  free (b_key_raw);
	  free (b_key_ptrs);
	  err = ER_FAILED;
	  break;
	}

      /* Pull one lookahead build tuple so we know exact build_eof at chunk boundary. */
      SCAN_CODE bsc = qfile_scan_list_next (thread_p, &b_scan, &b_rec, PEEK);
      if (bsc == S_ERROR)
	{
	  qfile_close_scan (thread_p, &b_scan);
	  for (int i = 0; i < ps->key_cnt; i++)
	    {
	      pr_clear_value (&b_key_raw[i]);
	    }
	  free (b_key_raw);
	  free (b_key_ptrs);
	  err = ER_FAILED;
	  break;
	}
      if (bsc == S_END)
	{
	  build_eof = true;
	}

      while (!build_eof && !(*stop_early))
	{
	  if (hjoin_check_interrupted (thread_p))
	    {
	      err = ER_INTERRUPTED;
	      break;
	    }

	  HJOIN_HT *ht_p = hjoin_ht_create (HJOIN_MIN_BUCKETS);
	  if (ht_p == NULL)
	    {
	      err = ER_OUT_OF_VIRTUAL_MEMORY;
	      break;
	    }
	  ht_p->max_buckets = hjoin_max_buckets_for_limit (bs->mem_limit);

	  /* Fill ht_p up to mem_limit (guaranteeing at least 1 tuple per chunk for forward progress). */
	  while (!build_eof)
	    {
	      if (ht_p->n_entries > 0 && bs->mem_limit > 0 && ht_p->resident_bytes >= bs->mem_limit)
		{
		  break;
		}

	      bool any_null = false;
	      for (int i = 0; i < ps->key_cnt; i++)
		{
		  bool is_null = false;
		  bool nc = qfile_col_body_needs_copy (&bs->type_list.column_layout_array[i], bs->type_list.domp[i]);
		  pr_clear_value (&b_key_raw[i]);
		  err = qfile_slot_read_column_value (&b_rec, i, bs->type_list.domp[i], &b_key_raw[i], nc, &is_null);
		  if (err != NO_ERROR)
		    {
		      break;
		    }
		  if (is_null)
		    {
		      any_null = true;
		      break;
		    }
		  int crc = hjoin_convert_key_value (&ps->key_domains[i], false, &b_key_raw[i], &ps->build_key_vals[i],
						     &b_key_ptrs[i]);
		  if (crc < 0)
		    {
		      err = ER_FAILED;
		      break;
		    }
		  if (crc == 0)
		    {
		      any_null = true;
		      break;
		    }
		}
	      if (err != NO_ERROR)
		{
		  break;
		}

	      if (!any_null)
		{
		  UINT32 h32 = hjoin_hash_key_values (b_key_ptrs, ps->key_cnt);
		  UINT64 h64 = hjoin_mix64 (h32);
		  UINT32 tsz = (UINT32) QFILE_GET_TUPLE_LENGTH (b_rec.tpl);
		  err = hjoin_ht_insert_tuple (ht_p, h32, h64, b_rec.tpl, tsz);
		  if (err != NO_ERROR)
		    {
		      break;
		    }
		}

	      bsc = qfile_scan_list_next (thread_p, &b_scan, &b_rec, PEEK);
	      if (bsc == S_ERROR)
		{
		  err = ER_FAILED;
		  break;
		}
	      if (bsc == S_END)
		{
		  build_eof = true;
		}
	    }

	  if (err != NO_ERROR)
	    {
	      hjoin_ht_destroy (ht_p);
	      break;
	    }

	  if (!build_eof && !is_multi_chunk)
	    {
	      is_multi_chunk = true;
	      if (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_SEMI || ps->join_type == JOIN_ANTI)
		{
#if defined (SERVER_MODE)
		  if (p2_ctx != nullptr)
		    {
/* *INDENT-OFF* */
		      try
			{
			  p2_ctx->page_matched.resize (p2_ctx->pages.size ());
			}
		      catch (const std::bad_alloc &)
			{
			  hjoin_ht_destroy (ht_p);
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
				  p2_ctx->pages.size () * sizeof (std::vector<uint8_t>));
			  err = ER_OUT_OF_VIRTUAL_MEMORY;
			  break;
			}
/* *INDENT-ON* */
		    }
		  else
#endif /* SERVER_MODE */
		    {
		      size_t bm_bytes = (size_t) ((n_probe_rows + 7) / 8);
		      p2_matched = (unsigned char *) calloc (MAX (bm_bytes, (size_t) 1), 1);
		      if (p2_matched == NULL)
			{
			  hjoin_ht_destroy (ht_p);
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, bm_bytes);
			  err = ER_OUT_OF_VIRTUAL_MEMORY;
			  break;
			}
		    }
		}
	    }

	  /* Probe shared read-only ht_p with every row in probe_spill[p] (parallel when p2_ctx != nullptr). */
#if defined (SERVER_MODE)
	  if (p2_ctx != nullptr)
	    {
	      HJOIN_TRACE_MARK mark;

	      hjoin_trace_mark (thread_p, &mark);
	      err = hjoin_p2_px_run_wave (p2_ctx, ht_p, p_list, is_multi_chunk, build_eof, stop_early);
	      hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
	      hjoin_ht_destroy (ht_p);
	      if (err != NO_ERROR)
		{
		  break;
		}
	    }
	  else
#endif /* SERVER_MODE */
	    {
	      QFILE_LIST_SCAN_ID p_scan;
	      QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	      if (qfile_open_list_scan (p_list, &p_scan) != NO_ERROR)
		{
		  hjoin_ht_destroy (ht_p);
		  err = ER_FAILED;
		  break;
		}

	      INT64 row_idx = 0;
	      SCAN_CODE psc = S_END;
	      while (!(*stop_early) && (psc = qfile_scan_list_next (thread_p, &p_scan, &p_rec, PEEK)) == S_SUCCESS)
		{
		  if ((row_idx & 255) == 0 && hjoin_check_interrupted (thread_p))
		    {
		      err = ER_INTERRUPTED;
		      break;
		    }

		  bool already_matched = (is_multi_chunk && p2_matched != NULL)
		    ? ((p2_matched[row_idx >> 3] & (1U << (row_idx & 7))) != 0) : false;

		  if (already_matched && (ps->join_type == JOIN_SEMI || ps->join_type == JOIN_ANTI))
		    {
		      row_idx++;
		      continue;
		    }

		  ps->phase2_probe_rows++;
		  if (hjoin_upstream_restore (thread_p, &ps->upstream, root_xasl, stage_xasl, &p_rec, xasl_state)
		      != NO_ERROR)
		    {
		      err = ER_FAILED;
		      break;
		    }

		  UINT32 h32 = 0;
		  int krc = hjoin_probe_eval_keys (thread_p, spec, ps, &xasl_state->vd, &h32);
		  if (krc < 0)
		    {
		      err = ER_FAILED;
		      break;
		    }

		  bool row_matched_now = false;
		  if (krc > 0 && ht_p->n_entries > 0)
		    {
		      size_t b = hjoin_bucket_idx (hjoin_mix64 (h32), ht_p->bucket_bits);
		      for (HJOIN_ENTRY * e = ht_p->buckets[b]; e != NULL && !(*stop_early); e = e->next)
			{
			  if (e->hash32 != h32)
			    {
			      continue;
			    }
			  int eq = hjoin_tuple_keys_equal (&bs->type_list, hjoin_entry_tuple (e), ps->key_domains,
							   ps->key_cnt, ps->probe_key_vals, ps->build_key_vals);
			  if (eq < 0)
			    {
			      err = ER_FAILED;
			      break;
			    }
			  if (eq == 0)
			    {
			      continue;
			    }

			  if (ps->build_val_cnt > 0
			      && hjoin_decode_build_payload (&bs->type_list, hjoin_entry_tuple (e),
							     stage_xasl->val_list, ps->build_val_pos, ps->build_val_cnt,
							     true) != NO_ERROR)
			    {
			      err = ER_FAILED;
			      break;
			    }

			  if (stage_xasl->during_join_pred != NULL)
			    {
			      DB_LOGICAL dj = eval_pred (thread_p, stage_xasl->during_join_pred, &xasl_state->vd, NULL);
			      if (dj == V_ERROR)
				{
				  err = ER_FAILED;
				  break;
				}
			      if (dj != V_TRUE)
				{
				  continue;
				}
			    }

			  row_matched_now = true;
			  if (p2_matched != NULL)
			    {
			      p2_matched[row_idx >> 3] |= (unsigned char) (1U << (row_idx & 7));
			    }

			  if (ps->join_type == JOIN_ANTI)
			    {
			      break;
			    }

			  int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
			  if (pf < 0)
			    {
			      err = ER_FAILED;
			      break;
			    }
			  if (pf > 0)
			    {
			      ps->matched_rows++;
			      ps->phase2_matched_rows++;
			      err = hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec,
						       downstream_fncs, stop_early);
			      if (err == NO_ERROR)
				{
				  err = hjoin_probe_rebind_keys (thread_p, stage_xasl, spec, ps, &xasl_state->vd,
								 e->next != NULL && ps->join_type != JOIN_SEMI);
				}
			      if (err != NO_ERROR)
				{
				  break;
				}
			    }

			  if (ps->join_type == JOIN_SEMI)
			    {
			      break;
			    }
			}
		    }

		  if (err != NO_ERROR)
		    {
		      break;
		    }

		  /* Final chunk: emit unmatched LEFT (NULL-padded) or surviving ANTI row once. */
		  if (build_eof && !(*stop_early) && (ps->join_type == JOIN_LEFT || ps->join_type == JOIN_ANTI))
		    {
		      bool ever_matched = row_matched_now || already_matched;
		      if (!ever_matched)
			{
			  hjoin_null_pad_val_list (stage_xasl->val_list);
			  int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
			  if (pf < 0)
			    {
			      err = ER_FAILED;
			      break;
			    }
			  if (pf > 0)
			    {
			      ps->matched_rows++;
			      ps->phase2_matched_rows++;
			      err = hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec,
						       downstream_fncs, stop_early);
			      if (err != NO_ERROR)
				{
				  break;
				}
			    }
			}
		    }

		  row_idx++;
		}

	      qfile_close_scan (thread_p, &p_scan);
	      hjoin_null_pad_val_list (stage_xasl->val_list);
	      hjoin_ht_destroy (ht_p);

	      if (err == NO_ERROR && psc == S_ERROR)
		{
		  err = ER_FAILED;
		}
	      if (err != NO_ERROR)
		{
		  break;
		}
	    }
	}

      qfile_close_scan (thread_p, &b_scan);
      free_and_init (p2_matched);
      for (int i = 0; i < ps->key_cnt; i++)
	{
	  pr_clear_value (&b_key_raw[i]);
	}
      free (b_key_raw);
      free (b_key_ptrs);

      /* Reclaim spill files for partition p immediately. */
      qfile_destroy_list (thread_p, b_list);
      QFILE_FREE_AND_INIT_LIST_ID (bs->build_spill[p]);
      qfile_destroy_list (thread_p, p_list);
      QFILE_FREE_AND_INIT_LIST_ID (ps->probe_spill[p]);
    }

  /* the rows the scans after the stage still hold in a batch are joined now */
  if (err == NO_ERROR && !(*stop_early) && stage_xasl->scan_ptr != NULL && qexec_nl_batch_flush_worker (stage_xasl))
    {
      HJOIN_TRACE_MARK mark;

      hjoin_trace_mark (thread_p, &mark);
      err = hjoin_p2_join_rows (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs, stop_early);
      hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
    }

#if defined (SERVER_MODE)
  if (p2_ctx != nullptr)
    {
      HJOIN_TRACE_MARK mark;

      /* the workers' page counts arrive in this thread's counters here: their own part is added by itself */
      hjoin_trace_mark (thread_p, &mark);
      int ferr = hjoin_p2_px_finish (thread_p, p2_ctx, ps, err != NO_ERROR, stop_early);
      hjoin_trace_add (thread_p, &mark, &ps->p2_own, -1);
      if (err == NO_ERROR && ferr != NO_ERROR)
	{
	  err = ferr;
	}
      if (err == NO_ERROR)
	{
	  err = hjoin_ensure_root_list_appendable (thread_p, root_xasl);
	}
    }
#endif /* SERVER_MODE */

  return err;
}

int
qexec_hash_join_phase2_drain (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state,
			      QFILE_TUPLE_RECORD * tplrec)
{
  bool any_spilled = false;
  int depth = 0;

  for (XASL_NODE * x = root_xasl; x != NULL; x = x->scan_ptr)
    {
      depth++;
      if (x != root_xasl && x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list).probe_state;
	  if (ps != NULL && ps->build_state != NULL && ps->build_state->spilled)
	    {
	      any_spilled = true;
	    }
	}
    }

  if (!any_spilled || hjoin_root_stopped_early (root_xasl))
    {
      return NO_ERROR;
    }

  if (hjoin_check_interrupted (thread_p))
    {
      return ER_INTERRUPTED;
    }

  /* After parallel px_scan or probe exchange merge_list_ids (), root_xasl->list_id is left closed and
   * descriptor-less; restore it for append before Phase 2 emits rows into it. */
  if (hjoin_ensure_root_list_appendable (thread_p, root_xasl) != NO_ERROR)
    {
      return ER_FAILED;
    }

  HJOIN_SCAN_FNC_PTR fvec = (HJOIN_SCAN_FNC_PTR) malloc (sizeof (HJOIN_SCAN_FUNC) * (depth + 1));
  if (fvec == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_SCAN_FUNC) * (depth + 1));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  int level = 0;
  for (XASL_NODE * x = root_xasl; x != NULL; x = x->scan_ptr, level++)
    {
      if (level > 0 && x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	{
	  fvec[level] = qexec_execute_hash_probe;
	}
      else
	{
	  fvec[level] = qexec_execute_scan_public;
	}
    }
  fvec[depth] = NULL;

  /* Reopen any downstream non-TARGET_HASH_PROBE scans (e.g. mixed HJ -> NL chain) for Phase 2. */
  int err = NO_ERROR;
  bool reopened_nl = false;
  for (XASL_NODE * x = root_xasl->scan_ptr; x != NULL; x = x->scan_ptr)
    {
      if (x->spec_list != NULL && x->spec_list->type != TARGET_HASH_PROBE)
	{
	  for (ACCESS_SPEC_TYPE * sp = x->spec_list; sp != NULL; sp = sp->next)
	    {
	      err = qexec_reopen_scan_for_hash_phase2 (thread_p, x, sp, xasl_state);
	      if (err != NO_ERROR)
		{
		  goto cleanup;
		}
	    }
	  x->curr_spec = x->spec_list;
	  reopened_nl = true;
	}
    }

  /* Walk stages strictly top-down (k = 1 .. depth - 1) so Phase 2 rows hitting a later spilled stage
   * append to that later stage's open probe_spill[p] and get drained when the loop reaches it. */
  {
    bool stop_early = false;
    level = 1;
    for (XASL_NODE * x = root_xasl->scan_ptr; x != NULL && !stop_early; x = x->scan_ptr, level++)
      {
	if (x->spec_list != NULL && x->spec_list->type == TARGET_HASH_PROBE)
	  {
	    /* the stage's driver is the outer of the scan after it: every batch of the chain is decided again */
	    qexec_nl_batch_free_chain (thread_p, root_xasl);
	    qexec_nl_batch_arm_phase2 (thread_p, root_xasl, x);
	    HJOIN_PROBE_STATE *ps = ACCESS_SPEC_HASH_PROBE_SPEC (x->spec_list).probe_state;
	    HJOIN_TRACE_MARK mark;

	    hjoin_trace_mark (thread_p, &mark);
	    err = hjoin_p2_drain_stage (thread_p, root_xasl, x, level, xasl_state, tplrec, &fvec[level + 1],
					&stop_early);
	    if (ps != NULL)
	      {
		hjoin_trace_add (thread_p, &mark, &ps->p2_own, 1);
	      }
	    if (err != NO_ERROR)
	      {
		break;
	      }
	  }
      }
  }

cleanup:
  if (reopened_nl)
    {
      for (XASL_NODE * x = root_xasl->scan_ptr; x != NULL; x = x->scan_ptr)
	{
	  if (x->spec_list != NULL && x->spec_list->type != TARGET_HASH_PROBE)
	    {
	      for (ACCESS_SPEC_TYPE * sp = x->spec_list; sp != NULL; sp = sp->next)
		{
		  qexec_close_scan_for_hash_phase2 (thread_p, sp);
		}
	      x->curr_spec = NULL;
	    }
	}
    }
  free (fvec);
  return err;
}

/*
 * ============================================================================
 * Adaptive Serial-to-Parallel Probe Exchange Queue (CBRD-28345; Graefe, SIGMOD 1990)
 * ============================================================================
 */

#if defined (SERVER_MODE)

struct alignas (64) HJOIN_EXCH_BUF
{
  unsigned char *data;		/* fixed HJOIN_EXCH_BUF_BYTES payload buffer */
  unsigned char *oversize_data;	/* single-row > HJOIN_EXCH_BUF_BYTES buffer (owned here until consumed/destroyed) */
  UINT32 used;
  UINT32 oversize_size;
  UINT32 row_cnt;
  bool is_oversize;
};

/* *INDENT-OFF* */
struct hjoin_px_exchange
{
  XASL_NODE *root_xasl;
  XASL_NODE *dist_xasl;
  int dist_stage_idx;
  QUERY_ID query_id;
  bool is_buildvalue;
  bool promoted;
  bool promo_failed;
  bool finished;
  bool bv_borrowed;
  bool uses_xasl_clone;
  int num_workers;
  int pool_cnt;

  UINT64 threshold_bytes;
  UINT64 serial_bytes;
  UINT64 queued_rows;

  HJOIN_UPSTREAM_TUPLE upstream;
  QMGR_QUERY_ENTRY *query_entry;
  XASL_STATE *snapshot_xasl_state;

  parallel_query::interrupt interrupt;
  parallel_query::err_messages_with_lock err_messages;
  parallel_scan::pre_execution_info pre_exec_info;
  parallel_query::worker_manager *worker_manager;
  parallel_query::thread_safe_queue<void *> *work_q;
  parallel_query::thread_safe_queue<void *> *free_q;
  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::MERGEABLE_LIST> *list_rh;
  parallel_scan::result_handler<parallel_scan::RESULT_TYPE::BUILDVALUE_OPT> *bv_rh;

  HJOIN_EXCH_BUF *pool;
  HJOIN_EXCH_BUF *cur_buf;

  std::mutex px_stats_mutex;
  UINT64 *px_stats;

  hjoin_px_exchange ()
    : root_xasl (nullptr), dist_xasl (nullptr), dist_stage_idx (0), query_id (NULL_QUERY_ID), is_buildvalue (false),
      promoted (false), promo_failed (false), finished (false), bv_borrowed (false), uses_xasl_clone (false),
      num_workers (0), pool_cnt (0), threshold_bytes (0), serial_bytes (0), queued_rows (0),
      query_entry (nullptr), snapshot_xasl_state (nullptr),
      worker_manager (nullptr), work_q (nullptr), free_q (nullptr), list_rh (nullptr), bv_rh (nullptr),
      pool (nullptr), cur_buf (nullptr), px_stats (nullptr)
  {
    memset (&upstream, 0, sizeof (upstream));
  }

  void add_px_stats (const UINT64 * worker_stats)
  {
    if (worker_stats == nullptr)
      {
	return;
      }
    std::lock_guard<std::mutex> lk (px_stats_mutex);
    if (px_stats == nullptr)
      {
	px_stats = (UINT64 *) calloc (perfmon_get_number_of_statistic_values (), sizeof (UINT64));
      }
    if (px_stats != nullptr)
      {
	perfmon_merge_values (px_stats, CONST_CAST (UINT64 *, worker_stats));
      }
  }
};

static UINT32
hjoin_upstream_row_bytes (const HJOIN_UPSTREAM_TUPLE * up)
{
  UINT32 sz = (UINT32) QFILE_TUPLE_HDR_SIZE_FORWARD + (UINT32) ((up->val_cnt + 7) / 8);
  for (int i = 0; i < up->val_cnt; i++)
    {
      const DB_VALUE *v = up->vals[i];
      if (v == NULL || DB_IS_NULL (v))
	{
	  continue;
	}
      sz += (UINT32) pr_data_writeval_disk_size (CONST_CAST (DB_VALUE *, v));
    }
  return sz;
}
/* *INDENT-ON* */

/* *INDENT-OFF* */
class hjoin_exch_worker_task : public cubthread::entry_task
{
public:
  hjoin_exch_worker_task (THREAD_ENTRY * parent_thread_p, hjoin_px_exchange * exch)
    : m_parent_thread_p (parent_thread_p), m_exch (exch), m_xasl_tree (nullptr), m_xasl (nullptr),
      m_dist_xasl (nullptr), m_xasl_unpack_info (nullptr), m_xasl_cache_entry (nullptr), m_xasl_clone ({}),
      m_xasl_state (nullptr), m_vd (nullptr), m_scan_func_ptr (nullptr), m_handlers_initialized (false)
  {
    memset (&m_w_upstream, 0, sizeof (m_w_upstream));
  }

  void execute (cubthread::entry & thread_ref) override
  {
    auto done_guard = make_scope_exit ([this] ()
				       {
				       if (m_exch->is_buildvalue && m_exch->bv_rh != nullptr)
				       {
				       m_exch->bv_rh->signal_worker_done ();
				       }
				       });

    int err = initialize (thread_ref);
    if (err != NO_ERROR)
      {
	if (m_exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    m_exch->err_messages.move_top_error_message_to_this ();
	    m_exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	  }
	m_exch->work_q->abort ();
	m_exch->free_q->abort ();
	finalize (thread_ref);
	return;
      }

    loop (thread_ref);
    finalize (thread_ref);
  }

  void retire () override
  {
    parallel_query::worker_manager *wm = m_exch->worker_manager;
    wm->pop_task ();
    this->~hjoin_exch_worker_task ();
    free (this);
  }

private:
  int clone_xasl (cubthread::entry & thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);
    int err_code = NO_ERROR;

    if (m_exch->uses_xasl_clone)
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	err_code = xcache_find_xasl_id_for_execute (&thread_ref, &m_exch->query_entry->xasl_id, &m_xasl_cache_entry,
						    &m_xasl_clone);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl = xasl_find_by_id (m_xasl_clone.xasl, m_exch->root_xasl->header.id);
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }
    else
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	err_code = stx_map_stream_to_xasl (&thread_ref, &m_xasl_tree, false,
					   main_thread_p->xasl_unpack_info_ptr->packed_xasl,
					   main_thread_p->xasl_unpack_info_ptr->packed_size, &m_xasl_unpack_info);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl = xasl_find_by_id (m_xasl_tree, m_exch->root_xasl->header.id);
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }

    if (m_xasl == nullptr)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	return ER_FAILED;
      }

    m_xasl_state = qexec_deep_copy_xasl_state (&thread_ref, m_exch->snapshot_xasl_state);
    if (m_xasl_state == nullptr)
      {
	if (er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	  }
	return ER_FAILED;
      }
    m_vd = &m_xasl_state->vd;
    return NO_ERROR;
  }

  int inject_precomp_scalars ()
  {
    for (XASL_NODE * xptr = m_xasl; xptr != nullptr; xptr = xptr->scan_ptr)
      {
	for (XASL_NODE * clone_subq = xptr->aptr_list; clone_subq != nullptr; clone_subq = clone_subq->next)
	  {
	    const DB_VALUE *map_val = m_exch->pre_exec_info.find_precomp_val (clone_subq->header.id);
	    if (map_val == nullptr)
	      {
		continue;
	      }
	    REGU_VARIABLE *regu = clone_subq->precomp_owner_regu;
	    if (regu == nullptr || clone_subq->single_tuple == nullptr || clone_subq->single_tuple->valp == nullptr
		|| clone_subq->single_tuple->valp->val == nullptr || regu->xasl != clone_subq)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
		return ER_QPROC_INVALID_XASLNODE;
	      }
	    DB_VALUE *slot = clone_subq->single_tuple->valp->val;
	    if (regu->value.dbvalptr != nullptr && regu->value.dbvalptr != slot)
	      {
		pr_clear_value (regu->value.dbvalptr);
	      }
	    pr_clone_value (map_val, slot);
	    regu->value.dbvalptr = slot;
	    REGU_VARIABLE_CLEAR_FLAG (regu, REGU_VARIABLE_CLEAR_AT_CLONE_DECACHE);
	    clone_subq->status = XASL_SUCCESS;
	    XASL_CLEAR_FLAG (clone_subq, XASL_USES_SQ_CACHE);
	  }
      }
    return NO_ERROR;
  }

  int initialize (cubthread::entry & thread_ref)
  {
    thread_ref.m_px_orig_thread_entry = m_parent_thread_p;
    thread_ref.conn_entry = m_parent_thread_p->conn_entry;
    thread_ref.tran_index = m_parent_thread_p->tran_index;
    thread_ref.on_trace = m_parent_thread_p->on_trace;

    if (perfmon_parallel_stats_needed (&thread_ref))
      {
	perfmon_initialize_parallel_stats (&thread_ref);
      }

    int err_code = clone_xasl (thread_ref);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    err_code = inject_precomp_scalars ();
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    XASL_NODE *cx = m_xasl;
    for (int i = 0; i < m_exch->dist_stage_idx && cx != nullptr; i++)
      {
	cx = cx->scan_ptr;
      }
    if (cx == nullptr || cx->spec_list == nullptr || cx->spec_list->type != TARGET_HASH_PROBE)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	return ER_QPROC_INVALID_XASLNODE;
      }
    m_dist_xasl = cx;

    err_code = hjoin_upstream_init (m_xasl, m_dist_xasl, &m_w_upstream);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }
    assert (m_w_upstream.val_cnt == m_exch->upstream.val_cnt);

    /* Open any downstream non-TARGET_HASH_PROBE scans (e.g. mixed HJ -> NL chain) and bind the probe states. */
    int downstream_depth = 0;
    err_code = hjoin_worker_open_chain (&thread_ref, m_xasl, m_dist_xasl, m_exch->root_xasl, &m_exch->pre_exec_info,
					m_exch->query_id, m_vd, &downstream_depth);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }
    ACCESS_SPEC_HASH_PROBE_SPEC (m_dist_xasl->spec_list).probe_state->exch_worker = true;

    m_scan_func_ptr = (UINTPTR *) db_private_alloc (&thread_ref, (size_t) (downstream_depth + 1) * sizeof (UINTPTR));
    if (m_scan_func_ptr == nullptr)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		(size_t) (downstream_depth + 1) * sizeof (UINTPTR));
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
    memset (m_scan_func_ptr, 0, (size_t) (downstream_depth + 1) * sizeof (UINTPTR));

    if (m_exch->is_buildvalue)
      {
	m_exch->bv_rh->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl->proc.buildvalue.agg_list, m_vd,
					 m_xasl);
      }
    else
      {
	m_exch->list_rh->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl, m_vd);
      }
    m_handlers_initialized = true;

    if (er_errid () != NO_ERROR)
      {
	return er_errid ();
      }
    if (m_exch->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
      {
	return ER_FAILED;
      }
    return NO_ERROR;
  }

  void loop (cubthread::entry & thread_ref)
  {
    void *tok = nullptr;
    bool stop = false;
    QFILE_TUPLE_RECORD rec = QFILE_TUPLE_RECORD_INITIALIZER;
    rec.type_list = &m_exch->upstream.type_list;

    while (!stop && m_exch->work_q->pop (tok))
      {
	HJOIN_EXCH_BUF *buf = static_cast<HJOIN_EXCH_BUF *> (tok);
	bool continue_checking = false;

	if (m_exch->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    stop = true;
	  }
	else if (logtb_is_interrupted_tran (&thread_ref, false, &continue_checking, thread_ref.tran_index))
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	    m_exch->err_messages.move_top_error_message_to_this ();
	    m_exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
	    m_exch->work_q->abort ();
	    m_exch->free_q->abort ();
	    stop = true;
	  }

	if (!stop)
	  {
	    UINT32 off = 0;
	    UINT32 end = buf->is_oversize ? 1U : buf->used;

	    while (!stop && (buf->is_oversize ? (off == 0U) : (off + (UINT32) sizeof (UINT32) <= end)))
	      {
		UINT32 tsz = 0;
		QFILE_TUPLE tpl_ptr = nullptr;
		if (buf->is_oversize)
		  {
		    tsz = buf->oversize_size;
		    tpl_ptr = (QFILE_TUPLE) buf->oversize_data;
		    off = 1U;
		  }
		else
		  {
		    memcpy (&tsz, buf->data + off, sizeof (UINT32));
		    off += (UINT32) sizeof (UINT32);
		    tpl_ptr = (QFILE_TUPLE) (buf->data + off);
		    off += tsz;
		  }

		/* Reset per-row cursor/offset cache in QFILE_TUPLE_RECORD before decoding this tuple. */
		qfile_slot_set_tuple_ptr_and_layout (&rec, tpl_ptr, (int) tsz, &m_exch->upstream.type_list);

		if (hjoin_upstream_restore (&thread_ref, &m_w_upstream, m_xasl, m_dist_xasl, &rec, m_xasl_state)
		    != NO_ERROR)
		  {
		    m_exch->err_messages.move_top_error_message_to_this ();
		    m_exch->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    m_exch->work_q->abort ();
		    m_exch->free_q->abort ();
		    stop = true;
		    break;
		  }

		m_dist_xasl->next_scan_on = false;
		if (qexec_reset_sa_inner_scan_block (&thread_ref, m_dist_xasl) == S_ERROR)
		  {
		    m_exch->err_messages.move_top_error_message_to_this ();
		    m_exch->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    m_exch->work_q->abort ();
		    m_exch->free_q->abort ();
		    stop = true;
		    break;
		  }
		if (m_dist_xasl->memoize_storage != nullptr)
		  {
		    m_dist_xasl->memoize_storage->set_key_changed ();
		  }

		SCAN_CODE xs = S_END;
		while ((xs = qexec_execute_scan_ptr (&thread_ref, m_dist_xasl, m_xasl_state, m_scan_func_ptr))
		       == S_SUCCESS)
		  {
		    bool ok = m_exch->is_buildvalue ? m_exch->bv_rh->write (&thread_ref)
		      : m_exch->list_rh->write (&thread_ref, m_xasl->outptr_list);
		    if (!ok || m_exch->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
		      {
			if (!ok
			    && m_exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
			  {
			    m_exch->err_messages.move_top_error_message_to_this ();
			    m_exch->interrupt.set_code (
			      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			  }
			m_exch->work_q->abort ();
			m_exch->free_q->abort ();
			stop = true;
			break;
		      }
		  }

		if (!stop && xs == S_ERROR)
		  {
		    m_exch->err_messages.move_top_error_message_to_this ();
		    m_exch->interrupt.set_code (
		      parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    m_exch->work_q->abort ();
		    m_exch->free_q->abort ();
		    stop = true;
		    break;
		  }
	      }
	  }

	/* Return buffer credit to free_q immediately after freeing any oversize payload. */
	if (buf->oversize_data != nullptr)
	  {
	    free_and_init (buf->oversize_data);
	    buf->oversize_size = 0;
	    buf->is_oversize = false;
	  }
	buf->used = 0;
	buf->row_cnt = 0;
	(void) m_exch->free_q->push (buf);
      }
  }

  void finalize (cubthread::entry & thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);

    if (m_scan_func_ptr != nullptr)
      {
	db_private_free_and_init (&thread_ref, m_scan_func_ptr);
      }

    if (m_handlers_initialized)
      {
	if (m_exch->is_buildvalue)
	  {
	    m_exch->bv_rh->write_finalize (&thread_ref);
	  }
	else
	  {
	    m_exch->list_rh->write_finalize (&thread_ref);
	  }
      }

    hjoin_upstream_clear (&m_w_upstream);

    if (m_xasl != nullptr)
      {
	parallel_query::interrupt::interrupt_code code = m_exch->interrupt.get_code ();
	bool has_err = (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
			&& code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED);

	hjoin_probe_unbind_worker_chain (&thread_ref, m_xasl, m_exch->root_xasl, has_err);

	for (XASL_NODE * xptr = m_dist_xasl; xptr != nullptr; xptr = xptr->scan_ptr)
	  {
	    ACCESS_SPEC_TYPE *specp = xptr->spec_list;
	    if (specp == nullptr || specp->type == TARGET_HASH_PROBE)
	      {
		continue;
	      }
	    if (xptr->curr_spec != nullptr)
	      {
		scan_end_scan (&thread_ref, &specp->s_id);
		scan_close_scan (&thread_ref, &specp->s_id);
		xptr->curr_spec = nullptr;
	      }
	    if (specp->type == TARGET_CLASS && specp->parts != nullptr)
	      {
		specp->curent = nullptr;
	      }
	    if (specp->type == TARGET_CLASS && specp->indexptr != nullptr)
	      {
		BTID_COPY (&specp->indexptr->btid, &specp->btid);
	      }
	  }
      }

    if (m_xasl_state != nullptr)
      {
	qexec_free_xasl_state (&thread_ref, m_xasl_state);
	m_xasl_state = nullptr;
      }

    if (m_xasl != nullptr)
      {
	if (!m_exch->uses_xasl_clone)
	  {
	    qexec_clear_xasl (&thread_ref, m_xasl, true, false);
	    XASL_SET_FLAG (m_xasl, XASL_DECACHE_CLONE);
	  }
	qexec_clear_xasl (&thread_ref, m_xasl, true, false);
      }

    pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
    if (m_exch->uses_xasl_clone)
      {
	if (m_xasl_clone.xasl != nullptr)
	  {
	    xcache_retire_clone (&thread_ref, m_xasl_cache_entry, &m_xasl_clone);
	  }
	if (m_xasl_cache_entry != nullptr)
	  {
	    xcache_unfix (&thread_ref, m_xasl_cache_entry);
	  }
      }
    else if (m_xasl_unpack_info != nullptr)
      {
	free_xasl_unpack_info (&thread_ref, m_xasl_unpack_info);
      }
    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);

    if (thread_ref.m_px_stats != nullptr)
      {
	m_exch->add_px_stats (thread_ref.m_px_stats);
      }
    perfmon_destroy_parallel_stats (&thread_ref);
  }

  THREAD_ENTRY *m_parent_thread_p;
  hjoin_px_exchange *m_exch;
  XASL_NODE *m_xasl_tree;
  XASL_NODE *m_xasl;
  XASL_NODE *m_dist_xasl;
  XASL_UNPACK_INFO *m_xasl_unpack_info;
  XASL_CACHE_ENTRY *m_xasl_cache_entry;
  XASL_CLONE m_xasl_clone;
  XASL_STATE *m_xasl_state;
  VAL_DESCR *m_vd;
  UINTPTR *m_scan_func_ptr;
  HJOIN_UPSTREAM_TUPLE m_w_upstream;
  bool m_handlers_initialized;
};

static int
hjoin_px_exchange_promote (THREAD_ENTRY * thread_p, hjoin_px_exchange * exch, XASL_STATE * xasl_state)
{
  UINT64 actual_pages = (exch->serial_bytes + (UINT64) IO_PAGESIZE - 1) / (UINT64) IO_PAGESIZE;
  int hint_deg = exch->root_xasl->parallelism;

  int deg = (int) parallel_query::compute_parallel_degree (parallel_query::parallel_type::HASH_JOIN, actual_pages,
							   hint_deg);
  if (deg < 2)
    {
      exch->promo_failed = true;
      return NO_ERROR;
    }

  /* In auto mode, inherit the highest build-stage worker degree used anywhere in the hash-join chain
   * (capped by parallelism and core count) so a large stream behind a small driving scan uses the same
   * parallelism as its heaviest parallel hash build instead of stalling at the threshold floor. */
  if (hint_deg < 0)
    {
      int max_build_deg = 0;
      for (XASL_NODE * sx = exch->dist_xasl; sx != nullptr; sx = sx->scan_ptr)
	{
	  if (sx->spec_list != nullptr && sx->spec_list->type == TARGET_HASH_PROBE)
	    {
	      HASH_PROBE_SPEC_TYPE *hsp = &ACCESS_SPEC_HASH_PROBE_SPEC (sx->spec_list);
	      if (hsp->build_xasl != nullptr && hsp->build_xasl->type == HASHBUILD_PROC
		  && hsp->build_xasl->proc.hashbuild.build_state != nullptr)
		{
		  int bw = (int) hsp->build_xasl->proc.hashbuild.build_state->px_num_threads;
		  if (bw > max_build_deg)
		    {
		      max_build_deg = bw;
		    }
		}
	    }
	}
      if (max_build_deg > deg)
	{
	  int cap = MIN (prm_get_integer_value (PRM_ID_PARALLELISM), (int) cubthread::system_core_count ());
	  deg = MIN (max_build_deg, cap);
	}
    }

  parallel_query::worker_manager *wm = parallel_query::worker_manager::try_reserve_workers (deg);
  if (wm == nullptr)
    {
      exch->promo_failed = true;
      return NO_ERROR;
    }

  int w_cnt = wm->get_reserved_workers ();
  if (w_cnt < 2)
    {
      wm->release_workers ();
      exch->promo_failed = true;
      return NO_ERROR;
    }

  QMGR_QUERY_ENTRY *qentry = qmgr_get_query_entry (thread_p, exch->query_id, thread_p->tran_index);
  if (qentry == nullptr)
    {
      wm->release_workers ();
      exch->promo_failed = true;
      return NO_ERROR;
    }

  int sha_nz = qentry->xasl_id.sha1.h[0] | qentry->xasl_id.sha1.h[1] | qentry->xasl_id.sha1.h[2]
    | qentry->xasl_id.sha1.h[3] | qentry->xasl_id.sha1.h[4];
  THREAD_ENTRY *main_thread_p = thread_get_main_thread (thread_p);
  if (sha_nz == 0 && main_thread_p->xasl_unpack_info_ptr == nullptr)
    {
      wm->release_workers ();
      exch->promo_failed = true;
      return NO_ERROR;
    }

  int err = hjoin_upstream_ensure_layout (&exch->upstream);
  if (err != NO_ERROR)
    {
      wm->release_workers ();
      return err;
    }

  exch->snapshot_xasl_state = qexec_deep_copy_xasl_state (thread_p, xasl_state);
  if (exch->snapshot_xasl_state == nullptr)
    {
      wm->release_workers ();
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (XASL_STATE));
	}
      return ER_FAILED;
    }

  int pool_cnt = MIN (4 * w_cnt, HJOIN_EXCH_MAX_POOL);
  size_t q_cap = hjoin_next_pow2 (MAX ((size_t) pool_cnt * 2, (size_t) 16));

  exch->worker_manager = wm;
  exch->query_entry = qentry;
  exch->uses_xasl_clone = (sha_nz != 0);
  exch->num_workers = w_cnt;
  exch->pool_cnt = pool_cnt;

  try
    {
      exch->work_q = new parallel_query::thread_safe_queue<void *> (q_cap);
      exch->free_q = new parallel_query::thread_safe_queue<void *> (q_cap);
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (void *) * q_cap);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  exch->pool = (HJOIN_EXCH_BUF *) calloc ((size_t) pool_cnt, sizeof (HJOIN_EXCH_BUF));
  if (exch->work_q == nullptr || exch->free_q == nullptr || exch->pool == nullptr)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_EXCH_BUF) * pool_cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (int i = 0; i < pool_cnt; i++)
    {
      exch->pool[i].data = (unsigned char *) malloc (HJOIN_EXCH_BUF_BYTES);
      if (exch->pool[i].data == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, HJOIN_EXCH_BUF_BYTES);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (!exch->free_q->push (&exch->pool[i]))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
    }

  if (thread_p->m_px_orig_thread_entry == nullptr)
    {
      thread_p->m_px_orig_thread_entry = thread_p;
    }

  exch->pre_exec_info.capture_precomp_vals (exch->root_xasl);
  exch->pre_exec_info.capture_pre_execution_info (exch->dist_xasl);
  for (XASL_NODE * xptr = exch->dist_xasl->scan_ptr; xptr != nullptr; xptr = xptr->scan_ptr)
    {
      if (xptr->spec_list != nullptr && xptr->spec_list->type == TARGET_LIST)
	{
	  scan_end_scan (thread_p, &xptr->spec_list->s_id);
	}
    }

  exch->interrupt.clear ();

  if (exch->is_buildvalue)
    {
      try
	{
	  exch->bv_rh = new
	    parallel_scan::result_handler<parallel_scan::RESULT_TYPE::BUILDVALUE_OPT> (exch->query_id, &exch->interrupt,
										       &exch->err_messages, w_cnt,
										       exch->root_xasl->proc.buildvalue.
										       agg_list);
	}
      catch (const std::bad_alloc &)
	{
	  exch->bv_rh = nullptr;
	}
      if (exch->bv_rh == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*exch->bv_rh));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (exch->bv_rh->rehome_agg_list (thread_p, parallel_scan::agg_rehome_dir::BORROW) == S_ERROR)
	{
	  return ER_FAILED;
	}
      exch->bv_borrowed = true;
      exch->bv_rh->read_initialize (thread_p);
    }
  else
    {
      try
	{
	  exch->list_rh = new
	    parallel_scan::result_handler<parallel_scan::RESULT_TYPE::MERGEABLE_LIST> (exch->query_id, &exch->interrupt,
										       &exch->err_messages, w_cnt,
										       exch->root_xasl);
	}
      catch (const std::bad_alloc &)
	{
	  exch->list_rh = nullptr;
	}
      if (exch->list_rh == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (*exch->list_rh));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      exch->list_rh->set_orig_vd (&xasl_state->vd);
      exch->list_rh->set_instnum_seed ((exch->root_xasl->list_id != nullptr) ? exch->root_xasl->list_id->tuple_cnt : 0);
      exch->list_rh->read_initialize (thread_p);
    }

  int pushed = 0;
  for (int i = 0; i < w_cnt; i++)
    {
      hjoin_exch_worker_task *t = (hjoin_exch_worker_task *) malloc (sizeof (hjoin_exch_worker_task));
      if (t == nullptr)
	{
	  exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	  exch->work_q->abort ();
	  exch->free_q->abort ();
	  wm->wait_workers ();
	  if (exch->is_buildvalue && exch->bv_borrowed)
	    {
	      (void) exch->bv_rh->rehome_agg_list (thread_p,
						   (pushed > 0) ? parallel_scan::agg_rehome_dir::DISCARD
						   : parallel_scan::agg_rehome_dir::RESTORE);
	      exch->bv_borrowed = false;
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_exch_worker_task));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      t = placement_new (t, thread_p, exch);
      wm->push_task (t);
      pushed++;
    }

  exch->promoted = true;
  return NO_ERROR;
}
/* *INDENT-ON* */

/* *INDENT-OFF* */
static int
hjoin_px_exchange_enqueue_row (THREAD_ENTRY * thread_p, hjoin_px_exchange * exch)
{
  UINT32 tpl_size = 0;
  int err = hjoin_upstream_pack (&exch->upstream, &tpl_size);
  if (err != NO_ERROR)
    {
      exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
      exch->work_q->abort ();
      exch->free_q->abort ();
      return err;
    }

  UINT32 rec_bytes = (UINT32) sizeof (UINT32) + tpl_size;
  if (rec_bytes > HJOIN_EXCH_BUF_BYTES)
    {
      /* Flush any pending normal buffer first to preserve bounded credit ownership. */
      if (exch->cur_buf != nullptr && exch->cur_buf->used > 0)
	{
	  HJOIN_EXCH_BUF *full = exch->cur_buf;
	  exch->cur_buf = nullptr;
	  if (!exch->work_q->push (full))
	    {
	      return ER_FAILED;
	    }
	}

      if (exch->cur_buf == nullptr)
	{
	  void *tok = nullptr;
	  if (!exch->free_q->pop (tok))
	    {
	      return ER_FAILED;
	    }
	  exch->cur_buf = static_cast<HJOIN_EXCH_BUF *> (tok);
	}

      unsigned char *big = (unsigned char *) malloc (tpl_size);
      if (big == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, tpl_size);
	  exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	  exch->work_q->abort ();
	  exch->free_q->abort ();
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      memcpy (big, exch->upstream.pack_buf, tpl_size);

      HJOIN_EXCH_BUF *obuf = exch->cur_buf;
      exch->cur_buf = nullptr;
      obuf->oversize_data = big;
      obuf->oversize_size = tpl_size;
      obuf->used = 0;
      obuf->row_cnt = 1;
      obuf->is_oversize = true;

      exch->queued_rows++;
      if (!exch->work_q->push (obuf))
	{
	  return ER_FAILED;
	}
      return NO_ERROR;
    }

  if (exch->cur_buf != nullptr && exch->cur_buf->used + rec_bytes > HJOIN_EXCH_BUF_BYTES)
    {
      HJOIN_EXCH_BUF *full = exch->cur_buf;
      exch->cur_buf = nullptr;
      if (!exch->work_q->push (full))
	{
	  return ER_FAILED;
	}
    }

  if (exch->cur_buf == nullptr)
    {
      void *tok = nullptr;
      if (!exch->free_q->pop (tok))
	{
	  return ER_FAILED;
	}
      exch->cur_buf = static_cast<HJOIN_EXCH_BUF *> (tok);
      exch->cur_buf->used = 0;
      exch->cur_buf->row_cnt = 0;
      exch->cur_buf->is_oversize = false;
      exch->cur_buf->oversize_data = nullptr;
      exch->cur_buf->oversize_size = 0;
    }

  memcpy (exch->cur_buf->data + exch->cur_buf->used, &tpl_size, sizeof (UINT32));
  exch->cur_buf->used += (UINT32) sizeof (UINT32);
  memcpy (exch->cur_buf->data + exch->cur_buf->used, exch->upstream.pack_buf, tpl_size);
  exch->cur_buf->used += tpl_size;
  exch->cur_buf->row_cnt++;
  exch->queued_rows++;
  (void) thread_p;
  return NO_ERROR;
}
/* *INDENT-ON* */

int
hjoin_px_exchange_maybe_setup (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state,
			       int *dist_stage_idx_out)
{
  *dist_stage_idx_out = 0;
  if (root_xasl == nullptr || root_xasl->spec_list == nullptr
      || !XASL_IS_FLAGED (root_xasl, XASL_HASH_PROBE_EXCHANGE_ELIGIBLE))
    {
      return NO_ERROR;
    }

  /* Driving scan already parallel, or partitioned driving table (which may promote later partitions to px_scan). */
  SCAN_TYPE drv_type = root_xasl->spec_list->s_id.type;
  if (drv_type == S_PARALLEL_HEAP_SCAN || drv_type == S_PARALLEL_LIST_SCAN || drv_type == S_PARALLEL_INDEX_SCAN
      || root_xasl->spec_list->parts != nullptr || root_xasl->spec_list->pruning_type != DB_NOT_PARTITIONED_CLASS)
    {
      return NO_ERROR;
    }

  if (root_xasl->parallelism == 0 || root_xasl->parallelism == 1)
    {
      return NO_ERROR;
    }
  if (root_xasl->parallelism < 0 && prm_get_integer_value (PRM_ID_PARALLELISM) < 2)
    {
      return NO_ERROR;
    }
  if (parallel_query::is_under_system_operation ())
    {
      return NO_ERROR;
    }
  if (root_xasl->type == BUILDVALUE_PROC && root_xasl->proc.buildvalue.agg_list == nullptr)
    {
      return NO_ERROR;
    }
  if (root_xasl->type != BUILDLIST_PROC && root_xasl->type != BUILDVALUE_PROC)
    {
      return NO_ERROR;
    }

  /* Locate first TARGET_HASH_PROBE stage (dist_stage_idx >= 1) and verify NO_PARALLEL_HASH_JOIN is not set. */
  XASL_NODE *dist_xasl = nullptr;
  int dist_idx = 0;
  int idx = 1;
  for (XASL_NODE * sx = root_xasl->scan_ptr; sx != nullptr; sx = sx->scan_ptr, idx++)
    {
      if (sx->spec_list != nullptr && sx->spec_list->type == TARGET_HASH_PROBE)
	{
	  if (ACCESS_SPEC_IS_FLAGED (sx->spec_list, ACCESS_SPEC_FLAG_NO_PARALLEL_SCAN))
	    {
	      return NO_ERROR;
	    }
	  if (dist_xasl == nullptr)
	    {
	      dist_xasl = sx;
	      dist_idx = idx;
	    }
	}
    }
  if (dist_xasl == nullptr)
    {
      return NO_ERROR;
    }

  hjoin_px_exchange_destroy (thread_p, root_xasl);

  hjoin_px_exchange *exch = nullptr;
/* *INDENT-OFF* */
  try
    {
      exch = new hjoin_px_exchange ();
    }
  catch (const std::bad_alloc &)
    {
      exch = nullptr;
    }
/* *INDENT-ON* */
  if (exch == nullptr)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (hjoin_px_exchange));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  exch->root_xasl = root_xasl;
  exch->dist_xasl = dist_xasl;
  exch->dist_stage_idx = dist_idx;
  exch->query_id = xasl_state->query_id;
  exch->is_buildvalue = (root_xasl->type == BUILDVALUE_PROC);

  UINT64 thresh_pages = (UINT64) MAX (prm_get_integer_value (PRM_ID_PARALLEL_HASH_JOIN_PAGE_THRESHOLD), 2);
  exch->threshold_bytes = thresh_pages * (UINT64) IO_PAGESIZE;

  int err = hjoin_upstream_init (root_xasl, dist_xasl, &exch->upstream);
  if (err != NO_ERROR)
    {
      delete exch;
      return err;
    }

  root_xasl->px_exchange = exch;
  *dist_stage_idx_out = dist_idx;
  return NO_ERROR;
}

SCAN_CODE
qexec_execute_hash_probe_exchange (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
				   QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  XASL_NODE *root_xasl = (ps != NULL) ? ps->root_xasl : NULL;
  hjoin_px_exchange *exch = (root_xasl != NULL) ? root_xasl->px_exchange : NULL;

  if (exch == nullptr || exch->promo_failed)
    {
      return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
    }

  if (!exch->promoted)
    {
      /* Mid-emission of a pre-promotion serial probe row: finish draining matches serially. */
      if (xasl->next_scan_on || ps->state != HJOIN_PROBE_INIT)
	{
	  return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
	}

      exch->serial_bytes += hjoin_upstream_row_bytes (&exch->upstream);
      if (exch->serial_bytes < exch->threshold_bytes)
	{
	  return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
	}

      int perr = hjoin_px_exchange_promote (thread_p, exch, xasl_state);
      if (perr != NO_ERROR)
	{
	  return S_ERROR;
	}
      if (!exch->promoted)
	{
	  return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
	}
      /* Promoted on a brand-new upstream row (HJOIN_PROBE_INIT): enqueue this exact row below. */
    }

  if (exch->interrupt.get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
    {
      return S_ERROR;
    }

  if ((exch->queued_rows & 255ULL) == 0ULL && hjoin_check_interrupted (thread_p))
    {
      exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_MAIN_THREAD);
      exch->work_q->abort ();
      exch->free_q->abort ();
      return S_ERROR;
    }

  if (hjoin_px_exchange_enqueue_row (thread_p, exch) != NO_ERROR)
    {
      return S_ERROR;
    }

  /* Upstream stage advances to next row; workers own downstream emission. */
  return S_END;
}

/* *INDENT-OFF* */
int
hjoin_px_exchange_finish (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state, bool normal_eof,
			  bool * early_stopped_out)
{
  (void) xasl_state;
  *early_stopped_out = false;

  if (root_xasl == nullptr || root_xasl->px_exchange == nullptr)
    {
      return NO_ERROR;
    }

  hjoin_px_exchange *exch = root_xasl->px_exchange;
  if (!exch->promoted || exch->finished)
    {
      exch->finished = true;
      return NO_ERROR;
    }

  exch->finished = true;

  if (normal_eof && exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
    {
      if (exch->cur_buf != nullptr && exch->cur_buf->used > 0)
	{
	  HJOIN_EXCH_BUF *partial = exch->cur_buf;
	  exch->cur_buf = nullptr;
	  if (!exch->work_q->push (partial))
	    {
	      normal_eof = false;
	    }
	}
      if (normal_eof)
	{
	  exch->work_q->push_last ();
	}
    }
  else
    {
      if (exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	{
	  exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	}
      exch->work_q->abort ();
      exch->free_q->abort ();
    }

  /* Wait for every worker to exit execute() & retire() so result handlers, errors, and spills are finalized. */
  if (exch->worker_manager != nullptr)
    {
      exch->worker_manager->wait_workers ();
    }

  if (exch->px_stats != nullptr)
    {
      perfmon_add_values_to_local (thread_p, exch->px_stats);
    }

  parallel_query::interrupt::interrupt_code code = exch->interrupt.get_code ();
  bool ok_or_limit = (code == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
		      || code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED);

  if (ok_or_limit)
    {
      SCAN_CODE rc = S_END;
      if (exch->is_buildvalue)
	{
	  rc = exch->bv_rh->read (thread_p, root_xasl->proc.buildvalue.agg_list);
	  exch->bv_borrowed = false;
	}
      else
	{
	  rc = exch->list_rh->read (thread_p, root_xasl->list_id);
	}

      if (rc == S_ERROR)
	{
	  std::lock_guard<std::mutex> lock (exch->err_messages.m_mutex);
	  if (!exch->err_messages.m_error_messages.empty () && er_errid () == NO_ERROR)
	    {
	      cuberr::context::get_thread_local_error ().swap (*exch->err_messages.m_error_messages[0]);
	    }
	  return ER_FAILED;
	}

      if (code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
	{
	  *early_stopped_out = true;
	  root_xasl->instnum_flag |= XASL_INSTNUM_FLAG_SCAN_STOP;
	}

      if (exch->dist_xasl != nullptr && exch->dist_xasl->spec_list != nullptr)
	{
	  HASHPROBE_STATS *st = &ACCESS_SPEC_HASH_PROBE_SPEC (exch->dist_xasl->spec_list).stats;
	  st->exch_workers = (UINT32) exch->num_workers;
	}
      return NO_ERROR;
    }

  /* Error or user-cancel path: discard borrowed BUILDVALUE accumulators and surface worker error. */
  if (exch->is_buildvalue && exch->bv_borrowed && exch->bv_rh != nullptr)
    {
      (void) exch->bv_rh->read (thread_p, root_xasl->proc.buildvalue.agg_list);
      exch->bv_borrowed = false;
    }

  {
    std::lock_guard<std::mutex> lock (exch->err_messages.m_mutex);
    if (!exch->err_messages.m_error_messages.empty ()
	&& (code == parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD
	    || code == parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD
	    || er_errid () == NO_ERROR))
      {
	cuberr::context::get_thread_local_error ().swap (*exch->err_messages.m_error_messages[0]);
      }
  }
  return ER_FAILED;
}
/* *INDENT-ON* */

void
hjoin_px_exchange_destroy (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl)
{
  if (root_xasl == nullptr || root_xasl->px_exchange == nullptr)
    {
      return;
    }

  hjoin_px_exchange *exch = root_xasl->px_exchange;
  root_xasl->px_exchange = nullptr;

  if (exch->promoted && !exch->finished)
    {
      if (exch->interrupt.get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	{
	  exch->interrupt.set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_MAIN_THREAD);
	}
      if (exch->work_q != nullptr)
	{
	  exch->work_q->abort ();
	}
      if (exch->free_q != nullptr)
	{
	  exch->free_q->abort ();
	}
    }

  if (exch->worker_manager != nullptr)
    {
      exch->worker_manager->release_workers ();
      exch->worker_manager = nullptr;
    }

  if (exch->is_buildvalue && exch->bv_borrowed && exch->bv_rh != nullptr)
    {
      (void) exch->bv_rh->rehome_agg_list (thread_p, parallel_scan::agg_rehome_dir::DISCARD);
      exch->bv_borrowed = false;
    }

  if (exch->list_rh != nullptr)
    {
      exch->list_rh->read_finalize (thread_p);
      delete exch->list_rh;
      exch->list_rh = nullptr;
    }
  if (exch->bv_rh != nullptr)
    {
      exch->bv_rh->read_finalize (thread_p);
      delete exch->bv_rh;
      exch->bv_rh = nullptr;
    }

  delete exch->work_q;
  exch->work_q = nullptr;
  delete exch->free_q;
  exch->free_q = nullptr;

  if (exch->pool != nullptr)
    {
      for (int i = 0; i < exch->pool_cnt; i++)
	{
	  free_and_init (exch->pool[i].oversize_data);
	  free_and_init (exch->pool[i].data);
	}
      free_and_init (exch->pool);
    }

  if (exch->snapshot_xasl_state != nullptr)
    {
      qexec_free_xasl_state (thread_p, exch->snapshot_xasl_state);
      exch->snapshot_xasl_state = nullptr;
    }

  free_and_init (exch->px_stats);
  hjoin_upstream_clear (&exch->upstream);
  delete exch;
}

#else /* !SERVER_MODE (SA_MODE) */

int
hjoin_px_exchange_maybe_setup (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state,
			       int *dist_stage_idx_out)
{
  (void) thread_p;
  (void) root_xasl;
  (void) xasl_state;
  *dist_stage_idx_out = 0;
  return NO_ERROR;
}

SCAN_CODE
qexec_execute_hash_probe_exchange (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
				   QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void)
{
  return qexec_execute_hash_probe (thread_p, xasl, xasl_state, ignore, next_scan_fnc_void);
}

int
hjoin_px_exchange_finish (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_STATE * xasl_state, bool normal_eof,
			  bool * early_stopped_out)
{
  (void) thread_p;
  (void) root_xasl;
  (void) xasl_state;
  (void) normal_eof;
  *early_stopped_out = false;
  return NO_ERROR;
}

void
hjoin_px_exchange_destroy (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl)
{
  (void) thread_p;
  (void) root_xasl;
}

#endif /* SERVER_MODE */
