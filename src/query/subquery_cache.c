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
 * subquery_cache.c - Correlated Scalar Subquery Result Cache.
 */


#ident "$Id$"

#include <stdio.h>
#include <string.h>

#include "xasl.h"
#include "dbtype.h"
#include "query_executor.h"
#include "query_opfunc.h"
#include "xasl_predicate.hpp"
#include "regu_var.hpp"
#include "object_representation.h"
#include "system_parameter.h"
#include "memory_alloc.h"
#include "runtime_memory.h"
#include "work_memory.h"
#include "thread_manager.hpp"
#include "list_file.h"

#include "subquery_cache.h"
#include "domain_rules.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/**************************************************************************************/

#define SQ_CACHE_ENTRY_BLOCK_SIZE 4096

/* Static functions for sq_cache hash table. */

static int sq_unpack_val (SQ_VAL * val, REGU_VARIABLE * retp);

static unsigned int sq_hash_func (const void *key, unsigned int ht_size);
static int sq_cmp_func (const void *key1, const void *key2);
static int sq_clear_entry (const void *key, void *data, void *args);

/* An entry is one piece of the blocks of the cache: this head, the pointers of the key, the values of the key and the
 * value of a scalar subquery. */
typedef struct sq_entry SQ_ENTRY;
struct sq_entry
{
  SQ_KEY key;
  SQ_VAL val;
  DB_VALUE *key_values[1];
};

/**************************************************************************************/

/*
 * sq_unpack_val () - Unpacks the value from a SQ_VAL structure into a REGU_VARIABLE.
 *   return: NO_ERROR, or the error of a value that could not be copied
 *   v(in): The SQ_VAL structure containing the value to be unpacked.
 *   retp(out): The REGU_VARIABLE to store the unpacked value.
 *
 * Based on the type of the value in the SQ_VAL structure, this function unpacks the value and stores
 * it in the provided REGU_VARIABLE. The function handles different types appropriately, such as copying
 * DB_VALUE or cloning a LIST_ID.
 */
int
sq_unpack_val (SQ_VAL * v, REGU_VARIABLE * retp)
{
  switch (v->type)
    {
    case TYPE_CONSTANT:
      if (retp->value.dbvalptr)
	{
	  pr_clear_value (retp->value.dbvalptr);
	  return db_value_clone (v->val.dbvalptr, retp->value.dbvalptr);
	}
      else
	{
	  retp->value.dbvalptr = db_value_copy (v->val.dbvalptr);
	  if (retp->value.dbvalptr == NULL)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      break;

    case TYPE_LIST_ID:
      retp->value.srlist_id->list_id->tuple_cnt = v->val.exists ? 1 : 0;
      break;

    default:
      /* Never happens */
      break;
    }
  return NO_ERROR;
}

/*
 * sq_key_hash () - Hash of a scalar subquery cache key.
 *   return: The hash value.
 *   key(in): The key to be hashed.
 *
 * Method:
 *   The 64-bit hashes of the key's values are combined in order (mht_combinehash64 ()), and the result is folded
 *   into 32 bits (mht_foldhash64_to_32 ()).
 */
unsigned int
sq_key_hash (const SQ_KEY * key)
{
  int i;
  UINT64 h = 0;

  /* each value's 64-bit hash, combined by rotation: a shift would push the earlier values' bits out */
  for (i = 0; i < key->n_elements; i++)
    {
      h = mht_combinehash64 (h, mht_valhash64 (key->dbv_array[i]));
    }
  return mht_foldhash64_to_32 (h);
}

/*
 * sq_hash_func () - Hash function for the scalar subquery cache keys.
 *   return: The hash value.
 *   key(in): The key to be hashed.
 *   ht_size(in): The size of the hash table.
 */
unsigned int
sq_hash_func (const void *key, unsigned int ht_size)
{
  return sq_key_hash ((const SQ_KEY *) key) % ht_size;
}

/*
 * sq_cmp_func () - Comparison function for scalar subquery cache keys.
 *   return: 1 if the keys are equal, 0 otherwise.
 *   key1(in): The first key to compare.
 *   key2(in): The second key to compare.
 *
 * Behavior:
 *   Two keys are equal when their values are identical position by position.
 */
int
sq_cmp_func (const void *key1, const void *key2)
{
  SQ_KEY *k1, *k2;
  int i, sz1, sz2;
  k1 = (SQ_KEY *) key1;
  k2 = (SQ_KEY *) key2;
  sz1 = k1->n_elements;
  sz2 = k2->n_elements;
  assert (sz1 == sz2);
  (void) sz2;

  /* CBRD-28060: values a comparison finds equal can give different results ('A' and 'a', 1.0 and 1.00), so a cached
   * result serves only identical values (domain_key_values_identical ()) */
  for (i = 0; i < sz1; i++)
    {
      if (!domain_key_values_identical (k1->dbv_array[i], k2->dbv_array[i]))
	{
	  return 0;
	}
    }
  return 1;

}

/*
 * sq_clear_entry () - Frees what the values of an entry hold beside the entry itself.
 *   return: NO_ERROR.
 *   key(in): The key of the entry.
 *   data(in): The value of the entry.
 *   args(in): Unused.
 *
 * The room of the entry goes with the blocks of the cache.
 */
static int
sq_clear_entry (const void *key, void *data, void *args)
{
  const SQ_KEY *k = (const SQ_KEY *) key;
  const SQ_VAL *v = (const SQ_VAL *) data;
  int i;

  for (i = 0; i < k->n_elements; i++)
    {
      pr_clear_value (k->dbv_array[i]);
    }
  if (v->type == TYPE_CONSTANT)
    {
      pr_clear_value (v->val.dbvalptr);
    }
  return NO_ERROR;
}

/*
 * sq_cache_initialize () - Initializes the cache for a given XASL node.
 *   return: NO_ERROR if successful, ER_FAILED otherwise.
 *   xasl(in/out): The XASL node for which the cache is being initialized.
 *
 * This function creates a hash table for caching the results of the XASL node. It sets up initial values for cache hit and miss
 * counters and marks the cache as initialized. The function returns NO_ERROR upon successful initialization, ER_FAILED if the
 * work memory has no room for a cache, or ER_OUT_OF_VIRTUAL_MEMORY, with the error set, if an allocation failed.
 */
int
sq_cache_initialize (XASL_NODE * xasl)
{
  UINT64 max_subquery_cache_size = (UINT64) prm_get_bigint_value (PRM_ID_MAX_SUBQUERY_CACHE_SIZE);
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  workmem_query_account_t *acc = (thread_p != NULL) ? rtmem_heap_get_account (thread_p->private_heap_id) : NULL;
  size_t grant_bytes;
  int sq_hm_entries;
  int actual_entries;

  memset (&xasl->sq_cache->wm_area, 0, sizeof (xasl->sq_cache->wm_area));
  if (max_subquery_cache_size < SQ_CACHE_EXPECTED_ENTRY_SIZE)
    {
      return ER_FAILED;
    }

  /* The keys, the values and the hash table are on the private heap, counted there. */
  grant_bytes = workmem_area_acquire (&xasl->sq_cache->wm_area, true, false, 0, (size_t) max_subquery_cache_size, acc);
  sq_hm_entries = (int) (grant_bytes / SQ_CACHE_EXPECTED_ENTRY_SIZE);
  if (sq_hm_entries < 1)
    {
      workmem_area_release (&xasl->sq_cache->wm_area);
      return ER_FAILED;
    }

  xasl->sq_cache->entry_heap = db_create_ostk_heap (SQ_CACHE_ENTRY_BLOCK_SIZE);
  if (xasl->sq_cache->entry_heap == 0)
    {
      workmem_area_release (&xasl->sq_cache->wm_area);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  xasl->sq_cache->must_clear = false;

  SQ_CACHE_HT (xasl) = mht_create_private ("sq_cache", sq_hm_entries, sq_hash_func, sq_cmp_func);
  if (!SQ_CACHE_HT (xasl))
    {
      db_destroy_ostk_heap (xasl->sq_cache->entry_heap);
      xasl->sq_cache->entry_heap = 0;
      workmem_area_release (&xasl->sq_cache->wm_area);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  SQ_CACHE_ENABLED (xasl) = true;
  SQ_CACHE_SIZE_MAX (xasl) = (UINT64) grant_bytes;
  SQ_CACHE_SIZE (xasl) += DB_SIZEOF (SQ_CACHE);
  SQ_CACHE_SIZE (xasl) += DB_SIZEOF (MHT_TABLE);
  actual_entries = mht_calculate_htsize ((unsigned int) sq_hm_entries);
  SQ_CACHE_SIZE (xasl) += (DB_SIZEOF (HENTRY) * MAX (2, actual_entries / 2 + 1));
  SQ_CACHE_SIZE (xasl) += (DB_SIZEOF (HENTRY_PTR) * actual_entries);
  SQ_CACHE_SIZE (xasl) += sizeof (SQ_KEY);
  SQ_CACHE_SIZE (xasl) += DB_SIZEOF (DB_VALUE *) * SQ_CACHE_KEY_STRUCT (xasl)->n_elements;
  xasl->sq_cache->table_size = DB_SIZEOF (MHT_TABLE) + DB_SIZEOF (HENTRY_PTR) * (size_t) actual_entries;
  (void) workmem_area_set_used (&xasl->sq_cache->wm_area, xasl->sq_cache->table_size);

  return NO_ERROR;
}

/*
 * sq_put () - Puts the result of a subquery into its cache.
 *   return: NO_ERROR, also when the cache does not take the entry; an error code when there is no memory for it.
 *   xasl(in): The XASL node of the subquery; the key is what its cache key points to now.
 *   regu_var(in): The regu variable containing the result.
 */
int
sq_put (THREAD_ENTRY * thread_p, XASL_NODE * xasl, REGU_VARIABLE * regu_var)
{
  const SQ_KEY *key = SQ_CACHE_KEY_STRUCT (xasl);
  const int n = key->n_elements;
  const bool has_value = (regu_var->type == TYPE_CONSTANT);
  SQ_CACHE *sq_cache = xasl->sq_cache;
  SQ_ENTRY *entry;
  DB_VALUE *values;
  UINT64 new_entry_size;
  void *kept;
  int error;
  int i;

  if (!SQ_CACHE_HT (xasl) && (error = sq_cache_initialize (xasl)) != NO_ERROR)
    {
      XASL_CLEAR_FLAG (xasl, XASL_USES_SQ_CACHE);
      return (error == ER_OUT_OF_VIRTUAL_MEMORY) ? error : NO_ERROR;
    }

  entry = (SQ_ENTRY *) db_ostk_alloc (sq_cache->entry_heap, offsetof (SQ_ENTRY, key_values) + sizeof (DB_VALUE *) * n
				      + sizeof (DB_VALUE) * (n + (has_value ? 1 : 0)));
  if (entry == NULL)
    {
      XASL_CLEAR_FLAG (xasl, XASL_USES_SQ_CACHE);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  values = (DB_VALUE *) (entry->key_values + n);

  entry->key.dbv_array = entry->key_values;
  entry->val.type = regu_var->type;
  for (i = 0; i < n && qdata_clone_db_value (key->dbv_array[i], &values[i], &sq_cache->must_clear); i++)
    {
      entry->key_values[i] = &values[i];
    }
  entry->key.n_elements = i;
  if (has_value)
    {
      entry->val.val.dbvalptr = &values[n];
      db_make_null (&values[n]);
    }
  else
    {
      assert (regu_var->type == TYPE_LIST_ID);
      entry->val.val.exists = (regu_var->value.srlist_id->list_id->tuple_cnt > 0);
    }

  if (i < n || (has_value && !qdata_clone_db_value (regu_var->value.dbvalptr, &values[n], &sq_cache->must_clear)))
    {
      (void) sq_clear_entry (&entry->key, &entry->val, NULL);
      XASL_CLEAR_FLAG (xasl, XASL_USES_SQ_CACHE);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* The size decides when the cache stops, so it is the estimate of the values on disk it has always been, not the
   * memory of the entry. */
  new_entry_size = DB_SIZEOF (HENTRY) + sizeof (SQ_KEY) + DB_SIZEOF (DB_VALUE *) * n + sizeof (SQ_VAL);
  for (i = 0; i < n + (has_value ? 1 : 0); i++)
    {
      new_entry_size += (UINT64) or_db_value_size (&values[i]);
    }

  if (sq_cache->wm_area.registered)
    {
      SQ_CACHE_SIZE_MAX (xasl) = (UINT64) workmem_area_check_grant (&sq_cache->wm_area, sq_cache->table_size);
    }

  if (SQ_CACHE_SIZE_MAX (xasl) < SQ_CACHE_SIZE (xasl) + new_entry_size)
    {
      (void) sq_clear_entry (&entry->key, &entry->val, NULL);
      SQ_CACHE_ENABLED (xasl) = false;
      workmem_area_finish_growth (&sq_cache->wm_area);
      return NO_ERROR;
    }

  kept = (void *) mht_put_if_not_exists (SQ_CACHE_HT (xasl), &entry->key, &entry->val);
  if (kept != &entry->val)
    {
      (void) sq_clear_entry (&entry->key, &entry->val, NULL);
      return (kept == NULL) ? ER_OUT_OF_VIRTUAL_MEMORY : NO_ERROR;
    }

  SQ_CACHE_SIZE (xasl) += new_entry_size;
  if (sq_cache->wm_area.registered)
    {
      sq_cache->table_size += DB_SIZEOF (HENTRY);
      (void) workmem_area_set_used (&sq_cache->wm_area, sq_cache->table_size);
    }
  return NO_ERROR;
}

/*
 * sq_get () - Retrieves a value from the cache for a given XASL node.
 *   return: NO_ERROR, or the error of a value that could not be copied
 *   xasl(in): The XASL node for which a cached value is being retrieved.
 *   regu_var(in/out): The regu variable where the retrieved value will be stored.
 *   is_found(out): True if a cached value is found and retrieved, False otherwise.
 *
 * This function attempts to retrieve a value from the cache for a given XASL node. It generates a key based on the XASL node's
 * structure and looks up the cache for a matching value. If a cached value is found, it is unpacked into the specified regu
 * variable, and is_found is True. Otherwise, the function updates cache miss counters and is_found is False.
 */
int
sq_get (THREAD_ENTRY * thread_p, SQ_KEY * key, XASL_NODE * xasl, REGU_VARIABLE * regu_var, bool * is_found)
{
  SQ_VAL *ret;

  *is_found = false;

  if (SQ_CACHE_HT (xasl))
    {
      /* This conditional check acts as a mechanism to prevent the cache from being 
         overwhelmed by unsuccessful lookups. If the cache miss count exceeds a predefined 
         maximum, it evaluates the hit-to-miss ratio to decide whether continuing caching 
         is beneficial. This approach optimizes cache usage and performance by dynamically 
         adapting to the effectiveness of the cache. */
      if ((double) SQ_CACHE_SIZE (xasl) > (double) SQ_CACHE_SIZE_MAX (xasl) * 0.6)
	{
	  if (SQ_CACHE_HIT (xasl) / SQ_CACHE_MISS (xasl) < SQ_CACHE_MIN_HIT_RATIO)
	    {
	      SQ_CACHE_ENABLED (xasl) = false;
	      workmem_area_finish_growth (&xasl->sq_cache->wm_area);
	      return NO_ERROR;
	    }
	}
    }

  if (!SQ_CACHE_HT (xasl))
    {
      int init_error = sq_cache_initialize (xasl);
      if (init_error != NO_ERROR)
	{
	  XASL_CLEAR_FLAG (xasl, XASL_USES_SQ_CACHE);
	  return (init_error == ER_OUT_OF_VIRTUAL_MEMORY) ? init_error : NO_ERROR;
	}
      SQ_CACHE_MISS (xasl)++;
      return NO_ERROR;
    }

  ret = (SQ_VAL *) mht_get (SQ_CACHE_HT (xasl), key);
  if (ret == NULL)
    {
      SQ_CACHE_MISS (xasl)++;
      return NO_ERROR;
    }

  int error = sq_unpack_val (ret, regu_var);
  if (error != NO_ERROR)
    {
      return error;
    }

  SQ_CACHE_HIT (xasl)++;
  *is_found = true;
  return NO_ERROR;
}

/*
 * sq_cache_destroy () - Destroys the cache for a given XASL node.
 *   xasl(in): The XASL node for which the cache is being destroyed.
 *
 * This function destroys the cache associated with a given XASL node. It clears all cache entries and then destroys the hash
 * table itself. It also resets cache-related flags and counters for the XASL node. This function is called when a XASL node is
 * no longer needed or before it is deallocated.
 */
void
sq_cache_destroy (THREAD_ENTRY * thread_p, SQ_CACHE * sq_cache)
{
  if (sq_cache)
    {
      if (sq_cache->ht)
	{
	  er_log_debug (ARG_FILE_LINE,
			"destroy sq_cache  %p\ncache info : \n\thit : %10d\n\tmiss: %10d\n\tsize: %10lu Bytes\n",
			sq_cache, sq_cache->stats.hit, sq_cache->stats.miss, sq_cache->size);
	  if (sq_cache->must_clear)
	    {
	      mht_clear (sq_cache->ht, sq_clear_entry, NULL);
	    }
	  mht_destroy (sq_cache->ht);
	  db_destroy_ostk_heap (sq_cache->entry_heap);
	  sq_cache->entry_heap = 0;
	  sq_cache->ht = NULL;
	}
      workmem_area_release (&sq_cache->wm_area);
      sq_cache->size_max = 0;
      sq_cache->size = 0;
      sq_cache->enabled = false;
      sq_cache->stats.hit = 0;
      sq_cache->stats.miss = 0;
    }
}
