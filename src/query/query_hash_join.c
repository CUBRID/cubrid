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

#include "domain_rules.h"
#include "error_manager.h"
#include "fetch.h"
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
#include "query_opfunc.h"
#include "scan_manager.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "xasl.h"
#include "xasl_predicate.hpp"

#include <cstddef>
#include <cstring>
#include <new>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define HJOIN_MIN_BUCKETS		64
#define HJOIN_SMALL_CHUNK_BYTES		4096
#define HJOIN_MAX_CHUNK_BYTES		(256 * 1024)
#define HJOIN_STACK_COLS		32

#define HJOIN_RTF_MIN_WORDS		64
#define HJOIN_RTF_MAX_WORDS		524288		/* 4 MiB max Blocked Bloom filter */
#define HJOIN_RTF_MAX_BUILD_KEYS	4194304		/* 4M build keys cap for Bloom effectiveness */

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
  char *tuple;			/* packed QFILE MinimalTuple (forward header) */
  UINT32 hash32;
  UINT32 tuple_size;
};

typedef struct hjoin_ht HJOIN_HT;
struct hjoin_ht
{
  HJOIN_ENTRY **buckets;
  size_t n_buckets;
  unsigned int bucket_bits;
  size_t n_entries;
  size_t resident_bytes;

  HJOIN_ARENA_CHUNK *entry_chunks;
  size_t next_entry_chunk_cap;
  HJOIN_ARENA_CHUNK *tuple_chunks;
  size_t next_tuple_chunk_cap;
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
  bool spilled;
  bool part0_evicted;
  QFILE_LIST_ID *build_spill[HJOIN_MAX_NUM_PARTS];
  bool spill_closed[HJOIN_MAX_NUM_PARTS];

  bool want_rtf;
  bool rtf_live_during_spill;
  HJOIN_RUNTIME_FILTER *rtf;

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
  std::vector<QFILE_LIST_ID *> extra_probe_spill[HJOIN_MAX_NUM_PARTS];

  UINT64 probe_rows;
  UINT64 matched_rows;
  UINT64 spilled_probe_rows;
  UINT64 phase2_probe_rows;
  UINT64 phase2_chunks;
};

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
	  *resident_bytes += sizeof (HJOIN_ARENA_CHUNK) + cap;
	}
      if (*next_cap < HJOIN_MAX_CHUNK_BYTES)
	{
	  *next_cap = MIN (*next_cap * 2, (size_t) HJOIN_MAX_CHUNK_BYTES);
	}
    }

  char *ptr = hjoin_chunk_data (c) + c->used;
  c->used += aligned;
  return ptr;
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
  ht->bucket_bits = hjoin_log2_pow2 (nb);
  ht->next_entry_chunk_cap = HJOIN_SMALL_CHUNK_BYTES;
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
  hjoin_free_chunks (ht->entry_chunks);
  hjoin_free_chunks (ht->tuple_chunks);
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
  if (ht->n_entries >= ht->n_buckets)
    {
      int err = hjoin_ht_rehash (ht);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  char *dst_tpl = NULL;
  if (tpl_size > 0)
    {
      dst_tpl = hjoin_arena_alloc (&ht->tuple_chunks, &ht->next_tuple_chunk_cap, &ht->resident_bytes, tpl_size);
      if (dst_tpl == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      memcpy (dst_tpl, tpl_bytes, tpl_size);
    }

  HJOIN_ENTRY *entry =
    (HJOIN_ENTRY *) hjoin_arena_alloc (&ht->entry_chunks, &ht->next_entry_chunk_cap, &ht->resident_bytes,
				       sizeof (HJOIN_ENTRY));
  if (entry == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  entry->tuple = dst_tpl;
  entry->hash32 = hash32;
  entry->tuple_size = tpl_size;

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
	  pr_clear_value (&raw_val);
	  return -1;
	}
      if (is_null)
	{
	  pr_clear_value (&raw_val);
	  return 0;
	}

      int conv_rc = hjoin_convert_key_value (kd, false, &raw_val, &tmp_build_keys[i], &cmp_val);
      if (conv_rc < 0)
	{
	  pr_clear_value (&raw_val);
	  return -1;
	}
      if (conv_rc == 0)
	{
	  pr_clear_value (&raw_val);
	  return 0;
	}

      DB_VALUE_COMPARE_RESULT cmp = hjoin_compare_key (&kd->compare, &probe_keys[i], cmp_val);
      pr_clear_value (&raw_val);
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

      pr_clear_value (vp->val);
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
      pr_clear_value (vp->val);
      db_make_null (vp->val);
    }
}

/*
 * ============================================================================
 * Chain Checks & Empty-Build Short-Circuit
 * ============================================================================
 */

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

static bool
hjoin_probe_can_push_rtf (const XASL_NODE * driving_xasl, const HASH_PROBE_SPEC_TYPE * spec, DB_VALUE ** out_key_vals)
{
  if (driving_xasl == NULL || driving_xasl->spec_list == NULL || driving_xasl->val_list == NULL)
    {
      return false;
    }
  /* Never push RTF onto a preserved side (LEFT / RIGHT / ANTI). */
  if (spec->join_type != JOIN_INNER && spec->join_type != JOIN_SEMI)
    {
      return false;
    }
  if (spec->key_cnt <= 0 || spec->key_cnt > HJOIN_RTF_MAX_KEYS || spec->key_domains == NULL)
    {
      return false;
    }

  REGU_VARIABLE_LIST pnode = spec->probe_key_list;
  for (int i = 0; i < spec->key_cnt; i++, pnode = pnode->next)
    {
      if (pnode == NULL || pnode->value.type != TYPE_CONSTANT || pnode->value.xasl != NULL
	  || pnode->value.conv != NULL || REGU_VARIABLE_IS_FLAGED (&pnode->value, REGU_VARIABLE_APPLY_COLLATION)
	  || pnode->value.value.dbvalptr == NULL)
	{
	  return false;
	}
      if (!hjoin_val_in_val_list (driving_xasl->val_list, pnode->value.value.dbvalptr))
	{
	  return false;
	}
      if (out_key_vals != NULL)
	{
	  out_key_vals[i] = pnode->value.value.dbvalptr;
	}
    }
  return true;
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
	  spec->build_xasl->proc.hashbuild.want_rtf = rtf_enabled && hjoin_probe_can_push_rtf (root_xasl, spec, NULL);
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
  hjoin_rtf_free_list (thread_p, root_xasl);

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
	  if (hjoin_probe_can_push_rtf (root_xasl, spec, key_vals))
	    {
	      if (root_xasl->rtf_list == NULL)
		{
		  root_xasl->rtf_list = (HJOIN_RTF_LIST *) calloc (1, sizeof (HJOIN_RTF_LIST));
		  if (root_xasl->rtf_list == NULL)
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_RTF_LIST));
		      return ER_OUT_OF_VIRTUAL_MEMORY;
		    }
		}
	      if (root_xasl->rtf_list->count < HJOIN_RTF_MAX_PER_SCAN)
		{
		  HJOIN_RTF_ENTRY *e = &root_xasl->rtf_list->entries[root_xasl->rtf_list->count++];
		  memset (e, 0, sizeof (*e));
		  e->rtf = bs->rtf;
		  e->build_xasl = bx;
		  e->key_cnt = spec->key_cnt;
		  for (int k = 0; k < spec->key_cnt; k++)
		    {
		      e->key_vals[k] = key_vals[k];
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
  if (root_xasl == NULL || root_xasl->rtf_list == NULL)
    {
      return;
    }

  for (int i = 0; i < root_xasl->rtf_list->count; i++)
    {
      HJOIN_RTF_ENTRY *e = &root_xasl->rtf_list->entries[i];
      if (e->build_xasl != NULL && e->build_xasl->type == HASHBUILD_PROC)
	{
	  HASHBUILD_STATS *st = &e->build_xasl->proc.hashbuild.stats;
	  st->rtf_rows = e->rows;
	  st->rtf_dropped = e->dropped;
	  st->rtf_off = e->off_at;
	  st->rtf_applied = e->applied;
	}
    }

  hjoin_rtf_free_list (thread_p, root_xasl);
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
      bool pass = true;

      for (int k = 0; k < e->key_cnt; k++)
	{
	  db_make_null (&conv_vals[k]);
	}

      for (int k = 0; k < e->key_cnt; k++)
	{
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

      if (pass)
	{
	  UINT32 h32 = hjoin_hash_key_values (key_ptrs, e->key_cnt);
	  UINT64 h64 = hjoin_mix64 (h32);
	  pass = hjoin_rtf_test_hash64 (e->rtf, h64);
	}

    next_entry_cleanup:
      for (int k = 0; k < e->key_cnt; k++)
	{
	  pr_clear_value (&conv_vals[k]);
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
hjoin_build_evict_part0 (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs)
{
  int err;

  if (bs->part0_evicted || bs->ht0 == NULL)
    {
      bs->part0_evicted = true;
      return NO_ERROR;
    }

  err = hjoin_build_open_spill_part (thread_p, bs, 0);
  if (err != NO_ERROR)
    {
      return err;
    }

  for (size_t b = 0; b < bs->ht0->n_buckets; b++)
    {
      for (HJOIN_ENTRY * e = bs->ht0->buckets[b]; e != NULL; e = e->next)
	{
	  err = qfile_add_tuple_to_list (thread_p, bs->build_spill[0], e->tuple);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  bs->spilled_rows++;
	}
    }

  hjoin_ht_destroy (bs->ht0);
  bs->ht0 = NULL;
  bs->part0_evicted = true;
  return NO_ERROR;
}

static int
hjoin_build_trigger_spill (THREAD_ENTRY * thread_p, HJOIN_BUILD_STATE * bs)
{
  HJOIN_HT *old_ht = bs->ht0;
  HJOIN_HT *new_ht = NULL;
  int err = NO_ERROR;

  bs->spilled = true;

  /* If RTF is wanted and we are spilling, allocate live RTF now and seed it from all existing entries. */
  if (bs->want_rtf && bs->rtf == NULL && old_ht != NULL && old_ht->n_entries <= HJOIN_RTF_MAX_BUILD_KEYS)
    {
      size_t rtf_words = hjoin_rtf_words_for_keys (MAX (old_ht->n_entries * 4ULL, 4096ULL), HJOIN_RTF_MAX_WORDS);
      bs->rtf = hjoin_rtf_alloc (rtf_words);
      if (bs->rtf == NULL)
	{
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      bs->rtf_live_during_spill = true;
    }

  new_ht = hjoin_ht_create (HJOIN_MIN_BUCKETS);
  if (new_ht == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  if (old_ht != NULL)
    {
      for (size_t b = 0; b < old_ht->n_buckets; b++)
	{
	  for (HJOIN_ENTRY * e = old_ht->buckets[b]; e != NULL; e = e->next)
	    {
	      UINT64 h64 = hjoin_mix64 (e->hash32);
	      int p = hjoin_part_of_hash (h64, bs->num_parts);

	      if (bs->rtf != NULL)
		{
		  hjoin_rtf_insert_hash64 (bs->rtf, h64);
		  bs->rtf->n_keys++;
		}

	      if (p == 0 && !bs->part0_evicted)
		{
		  err = hjoin_ht_insert_tuple (new_ht, e->hash32, h64, e->tuple, e->tuple_size);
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
		  err = qfile_add_tuple_to_list (thread_p, bs->build_spill[p], e->tuple);
		  if (err != NO_ERROR)
		    {
		      hjoin_ht_destroy (new_ht);
		      return err;
		    }
		  bs->spilled_rows++;
		}
	    }
	}
    }

  hjoin_ht_destroy (old_ht);
  bs->ht0 = new_ht;

  /* Extreme skew: if partition 0 alone still exceeds mem_limit, evict partition 0 too. */
  if (bs->mem_limit > 0 && bs->ht0->resident_bytes > bs->mem_limit)
    {
      return hjoin_build_evict_part0 (thread_p, bs);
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

  bs = (HJOIN_BUILD_STATE *) calloc (1, sizeof (HJOIN_BUILD_STATE));
  if (bs == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_BUILD_STATE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  bs->query_id = query_id;
  bs->mem_limit = (UINT64) prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);
  bs->num_parts = HJOIN_DEFAULT_NUM_PARTS;
  bs->spilled = false;
  bs->part0_evicted = false;
  bs->key_cnt = node->key_cnt;
  bs->join_type = node->join_type;
  bs->has_during_join_pred = node->has_during_join_pred;
  bs->dedup_keys = ((node->join_type == JOIN_SEMI || node->join_type == JOIN_ANTI) && !node->has_during_join_pred);
  bs->want_rtf = node->want_rtf;
  bs->rtf_live_during_spill = false;
  bs->rtf = NULL;
  bs->key_domains = node->key_domains;

  err = hjoin_build_init_type_list (thread_p, build_xasl, &bs->type_list);
  if (err != NO_ERROR)
    {
      free (bs);
      return err;
    }
  bs->col_cnt = bs->type_list.type_cnt;

  bs->ht0 = hjoin_ht_create (HJOIN_MIN_BUCKETS);
  if (bs->ht0 == NULL)
    {
      free_and_init (bs->type_list.domp);
      free (bs);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  bs->key_conv_buf = (DB_VALUE *) calloc (bs->key_cnt, sizeof (DB_VALUE));
  bs->cmp_key_buf = (DB_VALUE *) calloc (bs->key_cnt, sizeof (DB_VALUE));
  if (bs->key_conv_buf == NULL || bs->cmp_key_buf == NULL)
    {
      free_and_init (bs->key_conv_buf);
      free_and_init (bs->cmp_key_buf);
      hjoin_ht_destroy (bs->ht0);
      free_and_init (bs->type_list.domp);
      free (bs);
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
	  int eq = hjoin_tuple_keys_equal (&bs->type_list, e->tuple, bs->key_domains, bs->key_cnt, cur_keys,
					   bs->cmp_key_buf);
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

  bs->total_rows++;

  if (bs->rtf_live_during_spill && bs->rtf != NULL)
    {
      if (bs->total_rows > HJOIN_RTF_MAX_BUILD_KEYS)
	{
	  hjoin_rtf_destroy (bs->rtf);
	  bs->rtf = NULL;
	  bs->rtf_live_during_spill = false;
	}
      else
	{
	  hjoin_rtf_insert_hash64 (bs->rtf, h64);
	  bs->rtf->n_keys++;
	}
    }

  if (!bs->spilled)
    {
      err = hjoin_ht_insert_tuple (bs->ht0, h32, h64, bs->tpl_buf, tpl_size);
      if (err == NO_ERROR && bs->mem_limit > 0 && bs->ht0->resident_bytes > bs->mem_limit)
	{
	  err = hjoin_build_trigger_spill (thread_p, bs);
	}
    }
  else
    {
      int p = hjoin_part_of_hash (h64, bs->num_parts);
      if (p == 0 && !bs->part0_evicted)
	{
	  err = hjoin_ht_insert_tuple (bs->ht0, h32, h64, bs->tpl_buf, tpl_size);
	  if (err == NO_ERROR && bs->mem_limit > 0 && bs->ht0->resident_bytes > bs->mem_limit)
	    {
	      err = hjoin_build_evict_part0 (thread_p, bs);
	    }
	}
      else
	{
	  err = hjoin_build_open_spill_part (thread_p, bs, p);
	  if (err == NO_ERROR)
	    {
	      err = qfile_add_tuple_to_list (thread_p, bs->build_spill[p], bs->tpl_buf);
	      if (err == NO_ERROR)
		{
		  bs->spilled_rows++;
		}
	    }
	}
    }

cleanup:
  if (bs->key_conv_buf != NULL)
    {
      for (int i = 0; i < bs->key_cnt; i++)
	{
	  pr_clear_value (&bs->key_conv_buf[i]);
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

  /* Build Blocked Bloom RTF after in-memory build finishes (when not already populated live during spill). */
  if (bs->want_rtf && bs->rtf == NULL && !bs->spilled && bs->ht0 != NULL && bs->ht0->n_entries > 0
      && bs->ht0->n_entries <= HJOIN_RTF_MAX_BUILD_KEYS)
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
  free (bs);
  build_xasl->proc.hashbuild.build_state = NULL;
}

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
      TP_DOMAIN *d = up->doms[i];
      if ((d == NULL || TP_DOMAIN_TYPE (d) == DB_TYPE_VARIABLE) && up->vals[i] != NULL && !DB_IS_NULL (up->vals[i]))
	{
	  d = tp_domain_resolve_value (up->vals[i], NULL);
	}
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
      ps->probe_spill[part] = qfile_open_list (thread_p, &ps->upstream.type_list, NULL, ps->query_id, QFILE_FLAG_ALL,
					       NULL);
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

int
hjoin_probe_open (THREAD_ENTRY * thread_p, XASL_NODE * probe_xasl, XASL_NODE * root_xasl, QUERY_ID query_id,
		  VAL_DESCR * vd)
{
  (void) vd;
  assert (probe_xasl->spec_list != NULL && probe_xasl->spec_list->type == TARGET_HASH_PROBE);
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (probe_xasl->spec_list);
  XASL_NODE *bx = spec->build_xasl;

  assert (bx != NULL && bx->type == HASHBUILD_PROC);
  hjoin_probe_clear (thread_p, probe_xasl);

  HJOIN_PROBE_STATE *ps = new HJOIN_PROBE_STATE ();
  if (ps == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HJOIN_PROBE_STATE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  ps->query_id = query_id;
  ps->root_xasl = root_xasl;
  ps->probe_xasl = probe_xasl;
  ps->build_state = bx->proc.hashbuild.build_state;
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
  ps->probe_rows = 0;
  ps->matched_rows = 0;
  ps->spilled_probe_rows = 0;
  ps->phase2_probe_rows = 0;
  ps->phase2_chunks = 0;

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

  memset (&spec->stats, 0, sizeof (spec->stats));
  spec->probe_state = ps;
  return NO_ERROR;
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

  spec->stats.probe_rows = ps->probe_rows;
  spec->stats.matched_rows = ps->matched_rows;
  spec->stats.spilled_probe_rows = ps->spilled_probe_rows;
  spec->stats.phase2_probe_rows = ps->phase2_probe_rows;
  spec->stats.phase2_chunks = ps->phase2_chunks;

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
      for (QFILE_LIST_ID * extra : ps->extra_probe_spill[p])
	{
	  if (extra != NULL)
	    {
	      qfile_destroy_list (thread_p, extra);
	      QFILE_FREE_AND_INIT_LIST_ID (extra);
	    }
	}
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
  SCAN_CODE xs = (*next_scan_fnc) (thread_p, xasl->scan_ptr, xasl_state, ignore, next_scan_fnc + 1);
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

SCAN_CODE
qexec_execute_hash_probe (THREAD_ENTRY * thread_p, XASL_NODE * xasl, XASL_STATE * xasl_state,
			  QFILE_TUPLE_RECORD * ignore, void *next_scan_fnc_void)
{
  HJOIN_SCAN_FNC_PTR next_scan_fnc = (HJOIN_SCAN_FNC_PTR) next_scan_fnc_void;
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = ps->build_state;

  if (xasl->next_scan_on)
    {
      SCAN_CODE xs = (*next_scan_fnc) (thread_p, xasl->scan_ptr, xasl_state, ignore, next_scan_fnc + 1);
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
	  if (p > 0 || bs->part0_evicted)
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

      int eq = hjoin_tuple_keys_equal (&bs->type_list, e->tuple, ps->key_domains, ps->key_cnt, ps->probe_key_vals,
				       ps->build_key_vals);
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
	  && hjoin_decode_build_payload (&bs->type_list, e->tuple, xasl->val_list, ps->build_val_pos,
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

static int
hjoin_p2_emit_row (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, XASL_STATE * xasl_state,
		   QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs, bool * stop_early)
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

static int
hjoin_p2_drain_stage (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, XASL_NODE * stage_xasl, XASL_STATE * xasl_state,
		      QFILE_TUPLE_RECORD * tplrec, HJOIN_SCAN_FNC_PTR downstream_fncs, bool * stop_early)
{
  HASH_PROBE_SPEC_TYPE *spec = &ACCESS_SPEC_HASH_PROBE_SPEC (stage_xasl->spec_list);
  HJOIN_PROBE_STATE *ps = spec->probe_state;
  HJOIN_BUILD_STATE *bs = (ps != NULL) ? ps->build_state : NULL;
  int err = NO_ERROR;

  if (ps == NULL || bs == NULL || !bs->spilled)
    {
      return NO_ERROR;
    }

  /* Free resident HT_k[0] immediately before loading spilled partitions to stay within per-node budget. */
  hjoin_ht_destroy (bs->ht0);
  bs->ht0 = NULL;

  int first_part = bs->part0_evicted ? 0 : 1;
  for (int p = first_part; p < bs->num_parts && !(*stop_early); p++)
    {
      if (hjoin_check_interrupted (thread_p))
	{
	  return ER_INTERRUPTED;
	}

      /* Close leader probe_spill[p] if open, and combine any closed worker extra_probe_spill[p] lists. */
      if (ps->probe_spill[p] != NULL && !ps->probe_spill_closed[p])
	{
	  qfile_close_list (thread_p, ps->probe_spill[p]);
	  ps->probe_spill_closed[p] = true;
	}
      for (size_t ei = 0; ei < ps->extra_probe_spill[p].size (); ei++)
	{
	  QFILE_LIST_ID *extra = ps->extra_probe_spill[p][ei];
	  ps->extra_probe_spill[p][ei] = NULL;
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
	  if (ps->probe_spill[p] == NULL)
	    {
	      ps->probe_spill[p] = extra;
	      ps->probe_spill_closed[p] = true;
	    }
	  else
	    {
	      QFILE_LIST_ID *merged = qfile_combine_two_list (thread_p, ps->probe_spill[p], extra, QFILE_FLAG_ALL);
	      qfile_destroy_list (thread_p, ps->probe_spill[p]);
	      QFILE_FREE_AND_INIT_LIST_ID (ps->probe_spill[p]);
	      qfile_destroy_list (thread_p, extra);
	      QFILE_FREE_AND_INIT_LIST_ID (extra);
	      if (merged == NULL)
		{
		  return ER_FAILED;
		}
	      ps->probe_spill[p] = merged;
	      ps->probe_spill_closed[p] = true;
	    }
	}
      ps->extra_probe_spill[p].clear ();

      QFILE_LIST_ID *p_list = ps->probe_spill[p];
      QFILE_LIST_ID *b_list = bs->build_spill[p];

      if (b_list != NULL && !bs->spill_closed[p])
	{
	  qfile_close_list (thread_p, b_list);
	  bs->spill_closed[p] = true;
	}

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
	      QFILE_LIST_SCAN_ID p_scan;
	      QFILE_TUPLE_RECORD p_rec = QFILE_TUPLE_RECORD_INITIALIZER;
	      if (qfile_open_list_scan (p_list, &p_scan) != NO_ERROR)
		{
		  return ER_FAILED;
		}
	      SCAN_CODE sc = S_END;
	      while (!(*stop_early) && (sc = qfile_scan_list_next (thread_p, &p_scan, &p_rec, PEEK)) == S_SUCCESS)
		{
		  if (hjoin_check_interrupted (thread_p))
		    {
		      qfile_close_scan (thread_p, &p_scan);
		      return ER_INTERRUPTED;
		    }
		  ps->phase2_probe_rows++;
		  if (hjoin_upstream_restore (thread_p, &ps->upstream, root_xasl, stage_xasl, &p_rec, xasl_state)
		      != NO_ERROR)
		    {
		      qfile_close_scan (thread_p, &p_scan);
		      return ER_FAILED;
		    }
		  hjoin_null_pad_val_list (stage_xasl->val_list);
		  int pf = hjoin_probe_eval_post_filters (thread_p, stage_xasl, xasl_state);
		  if (pf < 0)
		    {
		      qfile_close_scan (thread_p, &p_scan);
		      return ER_FAILED;
		    }
		  if (pf > 0)
		    {
		      ps->matched_rows++;
		      if (hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
					     stop_early) != NO_ERROR)
			{
			  qfile_close_scan (thread_p, &p_scan);
			  return ER_FAILED;
			}
		    }
		}
	      qfile_close_scan (thread_p, &p_scan);
	      if (sc == S_ERROR)
		{
		  return ER_FAILED;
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
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      for (int i = 0; i < ps->key_cnt; i++)
	{
	  db_make_null (&b_key_raw[i]);
	}

      if (qfile_open_list_scan (b_list, &b_scan) != NO_ERROR)
	{
	  free (b_key_raw);
	  free (b_key_ptrs);
	  return ER_FAILED;
	}

      /* Pull one lookahead build tuple so we know exact build_eof at chunk boundary. */
      SCAN_CODE bsc = qfile_scan_list_next (thread_p, &b_scan, &b_rec, PEEK);
      if (bsc == S_ERROR)
	{
	  qfile_close_scan (thread_p, &b_scan);
	  free (b_key_raw);
	  free (b_key_ptrs);
	  return ER_FAILED;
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
	  ps->phase2_chunks++;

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

	  /* Probe ht_p with every row in probe_spill[p]. */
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
		      int eq = hjoin_tuple_keys_equal (&bs->type_list, e->tuple, ps->key_domains, ps->key_cnt,
						       ps->probe_key_vals, ps->build_key_vals);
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
			  && hjoin_decode_build_payload (&bs->type_list, e->tuple, stage_xasl->val_list,
							 ps->build_val_pos, ps->build_val_cnt, true) != NO_ERROR)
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
			  err = hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
						   stop_early);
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
			  err = hjoin_p2_emit_row (thread_p, root_xasl, stage_xasl, xasl_state, tplrec, downstream_fncs,
						   stop_early);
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

      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  return NO_ERROR;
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
	    err = hjoin_p2_drain_stage (thread_p, root_xasl, x, xasl_state, tplrec, &fvec[level + 1], &stop_early);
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
