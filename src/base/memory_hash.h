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
 * memory_hash.h - memory hash table
 */

#ifndef _MEMORY_HASH_H_
#define _MEMORY_HASH_H_

#ident "$Id$"

#include "dbtype_def.h"
#include "numeric_opfunc.h"	/* numeric_hash_int64 (), numeric_hash_magnitude () */
#include "memory_alloc.h"
#include "porting_inline.hpp"
#include "thread_compat.hpp"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define ROTL64(x,r) \
  (((x) << (r)) | ((x) >> (64 - (r))))

/*
 * The standard 64-bit offset basis (0xCBF29CE484222325) and prime (0x100000001B3) of the FNV-1a hash (Fowler-Noll-Vo,
 * public domain): http://www.isthe.com/chongo/tech/comp/fnv/
 */
#define MHT_FNV_OFFSET_64 14695981039346656037ULL
#define MHT_FNV_PRIME_64 1099511628211ULL

/*
 * round (2^64 / pi), an odd number: the 64-bit multiplier of FxHasher (rustc-hash 1.x). lang_hash_u64_add () uses it
 * in a folded multiply, which XORs the high half of the 128-bit product into the low half.
 */
#define MHT_FX_MULTIPLIER 0x517cc1b727220a95ULL

#define MHT2STR_COLL(id, str, size) \
  (LANG_GET_COLLATION (id))->mht2str ((LANG_GET_COLLATION (id)), (str), (size))

/* Hash Table Entry - linked list */
typedef struct hentry HENTRY;
typedef struct hentry *HENTRY_PTR;
struct hentry
{
  HENTRY_PTR act_next;		/* Next active entry on hash table */
  HENTRY_PTR act_prev;		/* Previous active entry on hash table */
  HENTRY_PTR lru_next;		/* least recentry used list next item */
  HENTRY_PTR lru_prev;		/* least recentry used list prev item */
  HENTRY_PTR next;		/* Next hash table entry for colisions */
  const void *key;		/* Key associated with entry */
  void *data;			/* Data associated with key entry */
};

/* Memory Hash Table */
typedef struct mht_table MHT_TABLE;
struct mht_table
{
  unsigned int (*hash_func) (const void *key, unsigned int htsize);
  int (*cmp_func) (const void *key1, const void *key2);
  const char *name;
  HENTRY_PTR *table;		/* The hash table (entries) */
  HENTRY_PTR act_head;		/* Head of active double link list entries. Used to perform quick mappings of hash
				 * table. */
  HENTRY_PTR act_tail;		/* Tail of active double link list entries. Used to perform quick mappings of hash
				 * table. */
  HENTRY_PTR lru_head;		/* least recently used head */
  HENTRY_PTR lru_tail;		/* least recently used tail */
  HENTRY_PTR prealloc_entries;	/* Free entries allocated for locality reasons */
  unsigned int size;		/* Better if prime number */
  unsigned int rehash_at;	/* Rehash at this num of entries */
  unsigned int nentries;	/* Actual number of entries */
  unsigned int nprealloc_entries;	/* Number of preallocated entries for future insertions */
  unsigned int ncollisions;	/* Number of collisions in HT */
  HL_HEAPID heap_id;		/* Id of heap allocator */
  HL_HEAPID parent_heap_id;	/* where the table, its buckets and the chunks of heap_id come from; 0 for malloc */
  bool build_lru_list;		/* true if LRU list must be built */
};

extern unsigned int mht_2str_pseudo_key (const void *key, int key_size);
extern unsigned int mht_1strlowerhash (const void *key, const unsigned int ht_size);
extern unsigned int mht_1strhash (const void *key, const unsigned int ht_size);
extern unsigned int mht_2strhash (const void *key, const unsigned int ht_size);
extern unsigned int mht_3strhash (const void *key, const unsigned int ht_size);
extern unsigned int mht_4strhash (const void *key, const unsigned int ht_size);
extern unsigned int mht_5strhash (const void *key, const unsigned int ht_size);
extern unsigned int mht_numhash (const void *key, const unsigned int ht_size);

extern unsigned int mht_ptrhash (const void *ptr, const unsigned int ht_size);
extern unsigned int mht_valhash (const void *key, const unsigned int ht_size);
extern UINT64 mht_valhash64 (const DB_VALUE * val);
STATIC_INLINE UINT64 mht_mixhash64 (UINT64 hash) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE UINT64 mht_hash_int64 (int64_t value) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE UINT64 mht_hash_numeric (uint64_t top, uint64_t high, uint64_t low, int scale, bool is_negative)
  __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE UINT64 mht_hash_double (double d) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE double mht_normalize_double (double d) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE UINT64 mht_combinehash64 (UINT64 hash, UINT64 value_hash) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE unsigned int mht_foldhash64_to_32 (UINT64 hash) __attribute__ ((ALWAYS_INLINE));
extern int mht_compare_identifiers_equal (const void *key1, const void *key2);
extern int mht_compare_strings_are_equal (const void *key1, const void *key2);
extern int mht_compare_ints_are_equal (const void *key1, const void *key2);
extern int mht_compare_logpageids_are_equal (const void *key1, const void *key2);
extern int mht_compare_ptrs_are_equal (const void *key1, const void *key2);
extern int mht_compare_dbvalues_are_equal (const void *key1, const void *key2);
extern int mht_compare_strings_are_identical (const void *key1, const void *key2);
extern int mht_compare_jsons_are_identical (const void *key1, const void *key2);

extern MHT_TABLE *mht_create_private (const char *name, int est_size,
				      unsigned int (*hash_func) (const void *key, unsigned int ht_size),
				      int (*cmp_func) (const void *key1, const void *key2));
extern MHT_TABLE *mht_create_on_heap (HL_HEAPID parent_heap_id, const char *name, int est_size,
				      unsigned int (*hash_func) (const void *key, unsigned int ht_size),
				      int (*cmp_func) (const void *key1, const void *key2));
extern MHT_TABLE *mht_create (const char *name, int est_size,
			      unsigned int (*hash_func) (const void *key, unsigned int ht_size),
			      int (*cmp_func) (const void *key1, const void *key2));
extern void mht_destroy (MHT_TABLE * ht);
extern int mht_clear (MHT_TABLE * ht, int (*rem_func) (const void *key, void *data, void *args), void *func_args);
extern void *mht_get (MHT_TABLE * ht, const void *key);
extern void *mht_get2 (const MHT_TABLE * ht, const void *key, void **last);
extern const void *mht_put (MHT_TABLE * ht, const void *key, void *data);
extern const void *mht_put_data (MHT_TABLE * ht, const void *key, void *data);
extern const void *mht_put_new (MHT_TABLE * ht, const void *key, void *data);
extern const void *mht_put_if_not_exists (MHT_TABLE * ht, const void *key, void *data);
#if defined (ENABLE_UNUSED_FUNCTION)
extern const void *mht_put2 (MHT_TABLE * ht, const void *key, void *data);
extern const void *mht_put2_data (MHT_TABLE * ht, const void *key, void *data);
#endif
extern const void *mht_put2_new (MHT_TABLE * ht, const void *key, void *data);
extern int mht_rem (MHT_TABLE * ht, const void *key, int (*rem_func) (const void *key, void *data, void *args),
		    void *func_args);
extern int mht_rem2 (MHT_TABLE * ht, const void *key, const void *data,
		     int (*rem_func) (const void *key, void *data, void *args), void *func_args);
extern int mht_map (const MHT_TABLE * ht, int (*map_func) (const void *key, void *data, void *args), void *func_args);
extern int mht_map_no_key (THREAD_ENTRY * thread_p, const MHT_TABLE * ht,
			   int (*map_func) (THREAD_ENTRY * thread_p, void *data, void *args), void *func_args);
extern int mht_adjust_lru_list (MHT_TABLE * ht, HENTRY_PTR hentry);
extern unsigned int mht_count (const MHT_TABLE * ht);
extern int mht_dump (THREAD_ENTRY * thread_p, FILE * out_fp, const MHT_TABLE * ht, const int print_id_opt,
		     int (*print_func) (THREAD_ENTRY * thread_p, FILE * fp, const void *key, void *data, void *args),
		     void *func_args);

/*
 * Hash table for HASH LIST SCAN
 * In order to minimize the size of the hash entry, a hash table for HASH LIST SCAN is created separately.
 * It has the following features.
 * 1. lru, act is not used. (remove variable related to lru, act)
 * 2. key comparison is performed in executor. (remove key of hash entry)
 * 3. Since hash size is fixed, rehashing the hash table is not necessary.
 * 4. Open addressing (linear probing) gives each distinct hash one slot;
 *    same-hash rows chain through their entries (MHT_HLS_ENTRY), so duplicates take no extra slots.
 */

/* An entry precedes its payload; same-hash entries form a chain. */
typedef struct mht_hls_entry MHT_HLS_ENTRY;
struct mht_hls_entry
{
  MHT_HLS_ENTRY *next;		/* next entry in the same-hash chain */
  /* the payload (tuple copy / tuple position) is stored right after this entry */
};

/* The payload of an entry; the result is not an entry anymore, hence void. */
#define MHT_HLS_ENTRY_PAYLOAD(e) ((void *) ((e) + 1))

/* Open-addressing slot for HASH LIST SCAN. entry == NULL means an empty slot. */
typedef struct mht_hls_slot MHT_HLS_SLOT;
struct mht_hls_slot
{
  MHT_HLS_ENTRY *entry;		/* head of the same-hash entry chain; NULL means empty slot */
  unsigned int hash;		/* full 32-bit hash key */
};

/* Memory Hash Table for HASH LIST SCAN*/
typedef struct mht_hls_table MHT_HLS_TABLE;
struct mht_hls_table
{
  unsigned int (*hash_func) (const void *key, unsigned int htsize);
  int (*cmp_func) (const void *key1, const void *key2);
  const char *name;
  MHT_HLS_SLOT *table;		/* The hash table (open-addressing slots) */
  unsigned int size;		/* power of two */
  unsigned int nentries;	/* Actual number of entries */
  unsigned int ncollisions;	/* Number of collisions in HT */
  HL_HEAPID parent_heap_id;	/* owner heap for the header and slot array */
  HL_HEAPID heap_id;		/* obstack (arena) for the entry payloads (tuple copy / position) */
  bool build_lru_list;		/* true if LRU list must be built */
};

extern const void *mht_put_hls (MHT_HLS_TABLE * ht, const void *key, MHT_HLS_ENTRY * entry);
extern MHT_HLS_ENTRY *mht_get_hls (const MHT_HLS_TABLE * ht, const void *key, MHT_HLS_ENTRY ** last);
extern MHT_HLS_ENTRY *mht_get_next_hls (const MHT_HLS_TABLE * ht, const void *key, MHT_HLS_ENTRY ** last);
extern MHT_HLS_TABLE *mht_create_hls_on_heap (HL_HEAPID parent_heap_id, const char *name, int est_size,
					      unsigned int (*hash_func) (const void *key, unsigned int ht_size),
					      int (*cmp_func) (const void *key1, const void *key2));
extern MHT_HLS_TABLE *mht_create_hls (const char *name, int est_size,
				      unsigned int (*hash_func) (const void *key, unsigned int ht_size),
				      int (*cmp_func) (const void *key1, const void *key2));
extern void mht_destroy_hls (MHT_HLS_TABLE * ht);
extern int mht_dump_hls (THREAD_ENTRY * thread_p, FILE * out_fp, const MHT_HLS_TABLE * ht, const int print_id_opt,
			 int (*print_func) (THREAD_ENTRY * thread_p, FILE * fp, const void *data, const void *type_list,
					    void *args), const void *type_list, void *func_args);
extern unsigned int mht_calculate_htsize (unsigned int ht_size);
extern unsigned int mht_calculate_htsize_for_pow2 (unsigned int ht_size);
extern unsigned int mht_hls_slot_count (int est_size);
/* for HASH LIST SCAN (end) */

/*
 * mht_mixhash64 - mix the bits of a 64-bit hash by MurmurHash3's fmix64
 *   return: hash value
 *   hash(in): the hash
 *
 * Behavior:
 *   mht_valhash64 () mixes with it once every value's hash that is not made of mht_valhash64 () results already.
 *
 * Reason:
 *   - A table that indexes by the low bits (hash & mask, as mht_get_hls () does) sees only them, and a value's hash can
 *     keep patterns there:
 *       + a DATE is its own hash
 *       + the low bits of FNV-1a depend only on the low bits of its inputs: a multiply carries only into the high bits
 *   - The mix makes every bit depend on all the bits, so mht_valhash () can fold the halves: high ^ low of an unmixed
 *     value would hash alike every value whose halves XOR to the same word, such as (a << 32) | a.
 */
STATIC_INLINE UINT64
mht_mixhash64 (UINT64 hash)
{
  hash ^= hash >> 33;
  hash *= 0xff51afd7ed558ccdULL;
  hash ^= hash >> 33;
  hash *= 0xc4ceb9fe1a85ec53ULL;
  hash ^= hash >> 33;

  return hash;
}

/*
 * mht_hash_int64 - hash an integer as mht_valhash64 () hashes a SMALLINT, an INTEGER or a BIGINT of its value
 *   return: hash value
 *   value(in): the integer
 */
STATIC_INLINE UINT64
mht_hash_int64 (int64_t value)
{
  return mht_mixhash64 (numeric_hash_int64 (value));
}

/*
 * mht_hash_numeric - hash a NUMERIC by its magnitude, scale and sign as mht_valhash64 () hashes it
 *   return: hash value
 *   top(in): top 8 bits of the magnitude
 *   high(in): middle 64 bits of the magnitude
 *   low(in): low 64 bits of the magnitude
 *   scale(in): decimal scale
 *   is_negative(in): true if negative
 */
STATIC_INLINE UINT64
mht_hash_numeric (uint64_t top, uint64_t high, uint64_t low, int scale, bool is_negative)
{
  return mht_mixhash64 (numeric_hash_magnitude (top, high, low, scale, is_negative));
}

/*
 * mht_hash_double - hash a FLOAT, DOUBLE or MONETARY value as mht_valhash64 () hashes the DOUBLE it equals
 *   return: hash value
 *   d(in): the value; a FLOAT is widened to DOUBLE, a MONETARY gives its amount
 *
 * Behavior:
 *   - -0.0 and 0.0 hash alike: they compare equal but differ in the sign bit.
 *   - Every NaN hashes alike: a NaN equals every other NaN, whatever its sign and fraction bits (MR_CMP_FLOATING ()).
 *
 * Method:
 *   The bits are read after mht_normalize_double () and mixed with mht_mixhash64 ().
 */
STATIC_INLINE UINT64
mht_hash_double (double d)
{
  double normalized = mht_normalize_double (d);
  UINT64 bits;

#if !defined (NDEBUG)
  double canonical_nan = NAN;
  UINT64 nan_bits;

  memcpy (&nan_bits, &canonical_nan, sizeof (nan_bits));
#endif

  memcpy (&bits, &normalized, sizeof (bits));
  assert (d != 0.0 || bits == 0);
  assert (!isnan (d) || bits == nan_bits);
  return mht_mixhash64 (bits);
}

/*
 * mht_normalize_double - give the one value of the floating-point values that compare equal to d
 *   return: d, with -0.0 turned into 0.0 and every NaN into NAN
 *   d(in): a FLOAT, DOUBLE or MONETARY value
 *
 * Reason:
 *   A hash reads the bits, and -0.0 and 0.0, or two NaNs of different bits, compare equal (MR_CMP_FLOATING ()).
 */
STATIC_INLINE double
mht_normalize_double (double d)
{
  return (isnan (d)) ? NAN : d + 0.0;
}

/*
 * mht_combinehash64 - combine the 64-bit hash of one value into the hash of the values before it
 *   return: hash value
 *   hash(in): the hash of the values before it, 0 for the first
 *   value_hash(in): the hash of the value (mht_valhash64 ())
 *
 * Method:
 *   Callers combine the hashes of several values in order with it (a key of columns, a SEQUENCE, a midxkey) and fold
 *   the result into 32 bits where they need it (mht_foldhash64_to_32 ()). The rotation makes the order of the values
 *   count, so (a, b) and (b, a) hash apart.
 */
STATIC_INLINE UINT64
mht_combinehash64 (UINT64 hash, UINT64 value_hash)
{
  return ROTL64 (hash, 13) ^ value_hash;
}

/*
 * mht_foldhash64_to_32 - fold a 64-bit hash into 32 bits by XOR of the halves
 *   return: hash value
 *   hash(in): a hash whose bits are mixed (mht_valhash64 ()): the halves of an unmixed one can cancel out
 */
STATIC_INLINE unsigned int
mht_foldhash64_to_32 (UINT64 hash)
{
  return (unsigned int) (hash ^ (hash >> 32));
}

#endif /* _MEMORY_HASH_H_ */
