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
 * query_hash_join.c - Streaming hash join (Slice 1: serial in-memory HASHBUILD_PROC + TARGET_HASH_PROBE).
 */

#include "query_hash_join.h"

#include "domain_rules.h"
#include "error_manager.h"
#include "fetch.h"
#include "list_file.h"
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
#include "thread_entry.hpp"
#include "xasl.h"
#include "xasl_predicate.hpp"

#include <cstddef>
#include <cstring>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define HJOIN_MIN_BUCKETS	64
#define HJOIN_SMALL_CHUNK_BYTES	4096
#define HJOIN_MAX_CHUNK_BYTES	(256 * 1024)
#define HJOIN_STACK_COLS	32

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
  int key_cnt;
  int col_cnt;
  JOIN_TYPE join_type;
  bool has_during_join_pred;
  bool dedup_keys;
  const HJOIN_KEY_DOMAIN *key_domains;

  QFILE_TUPLE_VALUE_TYPE_LIST type_list;
  HJOIN_HT *ht0;

  UINT64 total_rows;
  UINT64 null_key_rows;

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

  UINT64 probe_rows;
  UINT64 matched_rows;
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

int
hjoin_prepare_chain_after_aptrs (THREAD_ENTRY * thread_p, XASL_NODE * root_xasl, bool * empty_short_circuit)
{
  (void) thread_p;
  if (empty_short_circuit != NULL)
    {
      *empty_short_circuit = false;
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
    }

  return NO_ERROR;
}

/*
 * ============================================================================
 * HASHBUILD_PROC Lifecycle (Serial In-Memory)
 * ============================================================================
 */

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
  bs->key_cnt = node->key_cnt;
  bs->join_type = node->join_type;
  bs->has_during_join_pred = node->has_during_join_pred;
  bs->dedup_keys = ((node->join_type == JOIN_SEMI || node->join_type == JOIN_ANTI) && !node->has_during_join_pred);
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

  /* 2. SEMI/ANTI without during_join_pred: deduplicate keys in ht0. */
  if (bs->dedup_keys && bs->ht0 != NULL && bs->ht0->n_entries > 0)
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
  err = hjoin_ht_insert_tuple (bs->ht0, h32, h64, bs->tpl_buf, tpl_size);

cleanup:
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

  HASHBUILD_STATS *st = &node->stats;
  st->build_rows = bs->total_rows;
  st->null_key_rows = bs->null_key_rows;
  st->resident_rows = (bs->ht0 != NULL) ? bs->ht0->n_entries : 0;
  st->resident_bytes = (bs->ht0 != NULL) ? bs->ht0->resident_bytes : 0;
  st->rtf_keys = -1;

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
  (void) thread_p;
  if (build_xasl == NULL || build_xasl->type != HASHBUILD_PROC)
    {
      return;
    }
  HJOIN_BUILD_STATE *bs = build_xasl->proc.hashbuild.build_state;
  if (bs == NULL)
    {
      return;
    }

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
 * TARGET_HASH_PROBE Lifecycle & Streaming Probe State Machine (Serial In-Memory)
 * ============================================================================
 */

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

  HJOIN_PROBE_STATE *ps = (HJOIN_PROBE_STATE *) calloc (1, sizeof (HJOIN_PROBE_STATE));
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

  ps->probe_key_vals = (DB_VALUE *) calloc (ps->key_cnt, sizeof (DB_VALUE));
  ps->build_key_vals = (DB_VALUE *) calloc (ps->key_cnt, sizeof (DB_VALUE));
  if (ps->probe_key_vals == NULL || ps->build_key_vals == NULL)
    {
      free_and_init (ps->probe_key_vals);
      free_and_init (ps->build_key_vals);
      free (ps);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (DB_VALUE) * spec->key_cnt);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  for (int i = 0; i < ps->key_cnt; i++)
    {
      db_make_null (&ps->probe_key_vals[i]);
      db_make_null (&ps->build_key_vals[i]);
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
  (void) thread_p;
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

  free (ps);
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
	  ps->probe_key_vals[i] = *conv_ptr;
	  ps->probe_key_vals[i].need_clear = false;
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
      if (krc == 0 || bs == NULL || bs->ht0 == NULL || bs->ht0->n_entries == 0)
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

      UINT64 h64 = hjoin_mix64 (h32);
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
