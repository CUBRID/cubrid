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
 * partition_sr.c - partition pruning on server
 */

#include <assert.h>
#include "partition_sr.h"

#include "dbtype.h"
#include "domain_rules.h"
#include "fetch.h"
#include "heap_file.h"
#include "lock_manager.h"
#include "object_domain_convert.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "query_aggregate.hpp"
#include "query_evaluator.h"
#include "query_executor.h"
#include "query_opfunc.h"
#include "set_object.h"
#include "stream_to_xasl.h"
#include "xasl.h"
#include "xasl_predicate.hpp"
#include "xasl_unpack_info.hpp"

#include <algorithm>
#include <atomic>

#include "memory_private_allocator.hpp"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

typedef enum match_status
{
  MATCH_OK,			/* no partitions contain usable data */
  MATCH_NOT_FOUND		/* search condition does not refer partition expression */
} MATCH_STATUS;

typedef enum pruning_op
{
  PO_INVALID = 0,
  PO_LT,
  PO_LE,
  PO_GT,
  PO_GE,
  PO_EQ,
  PO_NE,
  PO_IN,
  PO_NOT_IN,
  PO_IS_NULL
} PRUNING_OP;

/* CBRD-27583: the predicate term a value to prune by comes from, with what XASL generation decided for it.
 * Pruning without one (a row's or an index key's partition expression, an IN list's elements once converted, a
 * partition expression's result) prunes by values of the partition key's domain, compared by that domain. */
typedef struct pruning_term PRUNING_TERM;
struct pruning_term
{
  const COMP_EVAL_TERM *comp;	/* the comparison term, whose comparison a range or list partition's values meet the
				 * value by; NULL: an IN (SOME, ALL) list */
  int key_side;			/* the comparison's side of the partition expression: 0 lhs, 1 rhs */
  const TP_DOMAIN *prune_domain;	/* the domain the value (the list's elements) is converted into to be hashed, to
					 * have a partition expression evaluated on it or (a list) to be compared;
					 * NULL: none decided */
  const DOMAIN_PRUNE_CONVERSION *prune;	/* its converter */
};

#define NELEMENTS 1024		/* maximum number of partitions */
#define _WORDSIZE 8 * sizeof(int)

#define MAX_ELEMENTS 1024
#define BITSET_WORD_SIZE sizeof (unsigned int)
#define BITS_IN_WORD (8 * BITSET_WORD_SIZE)
#define BITSET_WORD_COUNT (MAX_ELEMENTS / BITS_IN_WORD)
#define BITSET_LENGTH(s) ((((s)->count - 1) / BITS_IN_WORD)+1)

typedef struct pruning_bitset PRUNING_BITSET;
struct pruning_bitset
{
  unsigned int set[BITSET_WORD_COUNT];
  int count;
};

typedef struct pruning_bitset_iterator PRUNING_BITSET_ITERATOR;
struct pruning_bitset_iterator
{
  const PRUNING_BITSET *set;
  int next;
};

#define PARTITIONS_COUNT(pinfo) (((pinfo) == NULL) ? 0 : (pinfo)->count - 1)

#define PARTITION_CACHE_NAME "Partitions_Cache"
#define PARTITION_CACHE_SIZE 200

/* partition cache hash table */
static MHT_TABLE *db_Partition_Ht = NULL;

/* A partition expression unpacked from the stream in the catalog. Evaluating it writes to it, so one context at a time
 * uses it; it goes back to the partition cache entry for the next statement instead of being unpacked again. It is
 * allocated in heap 0 with its constants kept (use_xasl_clone), as the filter predicate cache does: any thread may use
 * and free it. */
struct partition_pred
{
  func_pred *pred;
  xasl_unpack_info *unpack_info;
};
#define PARTITION_PRED_SLOTS 32
#define PARTITION_PRED_SLOTS_PER_THREAD 2	/* an UPDATE or DELETE has a context to read and one to write */

/* The partitioned classes together keep about this many, 5 to 10 KB each, since an entry leaves the cache only by DDL.
 * Beyond it a context unpacks its own, as for a class that is not in the cache. */
#define PARTITION_PRED_MAX_KEPT 2000
/* *INDENT-OFF* */
static std::atomic<int> partition_Num_kept_preds { 0 };	/* in the slots or in use; changed only when one is made or freed */
/* *INDENT-ON* */

/* CBRD-28861: a range or list partitioned class's partitions ordered by their values, so that the partition of a value
 * of the partition key's domain is found by a binary search instead of comparing the value with the partitions one by
 * one (partition_prune_range, partition_prune_list). The values are peeked from the partitions' values, so a lookup
 * belongs to the partitions array it was built for: the partition cache entry's, or the one a pruning context owns. */
#define PARTITION_RANGE_LOOKUP_MIN_PARTITIONS 8	/* fewer range partitions are compared one by one */
#define PARTITION_LIST_LOOKUP_MIN_PARTITIONS 2	/* a single list partition is compared value by value */
#define PARTITION_LIST_LOOKUP_MIN_VALUES 8	/* fewer list values (not NULL) are compared one by one */
#define PARTITION_LOOKUP_BUILD_AFTER 16	/* searches before a context that owns its partitions builds a lookup,
					 * which a statement that places a few rows does not pay for */

typedef struct partition_range_bound PARTITION_RANGE_BOUND;
struct partition_range_bound
{
  DB_VALUE min;			/* lower bound, inclusive; NULL: MINVALUE */
  DB_VALUE max;			/* upper bound, exclusive; NULL: MAXVALUE */
  int pos;			/* position of the partition: partitions[pos + 1] */
};

typedef struct partition_list_value PARTITION_LIST_VALUE;
struct partition_list_value
{
  DB_VALUE value;		/* a list partition's value, not NULL */
  int pos;			/* position of the partition: partitions[pos + 1] */
};

struct partition_lookup
{
  const OR_PARTITION *partitions;	/* the partitions array it was built for */
  int count;			/* its count */
  DB_TYPE key_type;		/* the partition key's domain the values were ordered by */
  int collation_id;

  /* range partitions */
  PARTITION_RANGE_BOUND *bounds;	/* ascending by upper bound, which no two share; a partition's lower bound is not
					 * below the previous one's upper bound. A MAXVALUE partition is the last. */
  int bound_count;		/* number of partitions */

  /* list partitions */
  PARTITION_LIST_VALUE *values;	/* ascending, no two equal: of values equal by the domain, the one of the first
				 * partition in the partitions array, which partition_prune_list () finds */
  int value_count;
  int null_pos;			/* the first partition holding a NULL, or -1 */
};

#define PARTITION_IS_CACHE_INITIALIZED() (db_Partition_Ht != NULL)

typedef struct partition_cache_entry PARTITION_CACHE_ENTRY;
struct partition_cache_entry
{
  OID class_oid;		/* root class OID */

  OR_PARTITION *partitions;	/* partitions information */
  int count;			/* number of partitions */

  ATTR_ID attr_id;		/* attribute id of the partitioning key */

  PARTITION_LOOKUP *lookup;	/* range or list partitions ordered by their values, or NULL */

  /* unpacked partition expressions that no context uses now; a context takes one of its thread's slots */
  /* *INDENT-OFF* */
  std::atomic<PARTITION_PRED *> preds[PARTITION_PRED_SLOTS];
  /* *INDENT-ON* */
};

/* PRUNING_BITSET operations */
static void pruningset_init (PRUNING_BITSET *, int);
static void pruningset_set_all (PRUNING_BITSET *);
static void pruningset_copy (PRUNING_BITSET *, const PRUNING_BITSET *);
static void pruningset_add (PRUNING_BITSET *, int);
static void pruningset_remove (PRUNING_BITSET *, int);
static void pruningset_intersect (PRUNING_BITSET *, const PRUNING_BITSET *);
static void pruningset_union (PRUNING_BITSET *, const PRUNING_BITSET *);
static bool pruningset_is_set (const PRUNING_BITSET *, int);
static int pruningset_popcount (const PRUNING_BITSET *);
static void pruningset_iterator_init (const PRUNING_BITSET *, PRUNING_BITSET_ITERATOR *);
static int pruningset_iterator_next (PRUNING_BITSET_ITERATOR *);
static int pruningset_to_spec_list (PRUNING_CONTEXT * pinfo, const PRUNING_BITSET * pruned);

/* pruning operations */
static int partition_free_cache_entry_kv (const void *key, void *data, void *args);
static int partition_free_cache_entry (PARTITION_CACHE_ENTRY * entry);
static PARTITION_LOOKUP *partition_lookup_build (PRUNING_CONTEXT * pinfo, const OR_PARTITION * partitions, int count);
static void partition_lookup_free (PARTITION_LOOKUP * lookup);
static const PARTITION_LOOKUP *partition_lookup_get (PRUNING_CONTEXT * pinfo);
static bool partition_range_lookup_find (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
					 const PRUNING_TERM * term, int *pos, MATCH_STATUS * status);
static bool partition_list_lookup_find (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
					const PRUNING_TERM * term, int *pos, MATCH_STATUS * status);
static int partition_cache_pruning_context (PRUNING_CONTEXT * pinfo, bool * in_cache);
static bool partition_load_context_from_cache (PRUNING_CONTEXT * pinfo, bool * is_modified);
static int partition_cache_entry_to_pruning_context (PRUNING_CONTEXT * pinfo, PARTITION_CACHE_ENTRY * entry_p);
static PARTITION_CACHE_ENTRY *partition_pruning_context_to_cache_entry (PRUNING_CONTEXT * pinfo);
static PRUNING_OP partition_rel_op_to_pruning_op (REL_OP op);
static PRUNING_OP partition_commute_pruning_op (PRUNING_OP op);
static int partition_load_partition_predicate (PRUNING_CONTEXT * pinfo, OR_PARTITION * master);
static int partition_unpack_partition_predicate (PRUNING_CONTEXT * pinfo, OR_PARTITION * master, bool use_xasl_clone);
static int partition_take_partition_predicate (PRUNING_CONTEXT * pinfo, OR_PARTITION * master);
static int partition_load_pruning_context_internal (THREAD_ENTRY * thread_p, const OID * class_oid, int pruning_type,
						    bool is_class_locked, PRUNING_CONTEXT * pinfo);
static void partition_free_pred (THREAD_ENTRY * thread_p, PARTITION_PRED * pred);
static void partition_free_partition_predicate (PRUNING_CONTEXT * pinfo);
static void partition_set_specified_partition (PRUNING_CONTEXT * pinfo, const OID * partition_oid);
static int partition_get_position_in_key (PRUNING_CONTEXT * pinfo, BTID * btid);
static ATTR_ID partition_get_attribute_id (REGU_VARIABLE * regu_var);
static void partition_set_cache_info_for_expr (REGU_VARIABLE * regu_var, ATTR_ID attr_id, HEAP_CACHE_ATTRINFO * info);
static MATCH_STATUS partition_match_pred_expr (PRUNING_CONTEXT * pinfo, const PRED_EXPR * pr, PRUNING_BITSET * pruned);
static MATCH_STATUS partition_match_index_key (PRUNING_CONTEXT * pinfo, const KEY_INFO * key, RANGE_TYPE range_type,
					       PRUNING_BITSET * pruned);
static MATCH_STATUS partition_match_key_range (PRUNING_CONTEXT * pinfo, const KEY_RANGE * range,
					       PRUNING_BITSET * pruned);
static bool partition_do_regu_variables_match (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * left,
					       const REGU_VARIABLE * right);
static bool partition_do_regu_variables_contain (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * left,
						 const REGU_VARIABLE * right);
static MATCH_STATUS partition_prune (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * arg, const PRUNING_OP op,
				     const PRUNING_TERM * term, PRUNING_BITSET * pruned);
static MATCH_STATUS partition_prune_db_val (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
					    const PRUNING_TERM * term, PRUNING_BITSET * pruned);
static bool partition_values_match (const DB_VALUE * left, const DB_VALUE * right);
static bool partition_types_agree (DB_TYPE type, DB_TYPE domain_type);
static DB_VALUE_COMPARE_RESULT partition_list_has (PRUNING_CONTEXT * pinfo, const PRUNING_TERM * term, DB_SEQ * values,
						   const DB_VALUE * value);
static TP_DOMAIN_STATUS partition_convert_value (const PRUNING_TERM * term, const TP_DOMAIN * target,
						 const DB_VALUE * value, DB_VALUE * holder, const DB_VALUE ** result);
static DB_VALUE_COMPARE_RESULT partition_compare_key (PRUNING_CONTEXT * pinfo, const PRUNING_TERM * term,
						      const DB_VALUE * key, const DB_VALUE * value);
static bool partition_term_value (PRUNING_CONTEXT * pinfo, const PRUNING_TERM * term, const REGU_VARIABLE * arg,
				  const DB_VALUE * raw, DB_VALUE * holder, const DB_VALUE ** value);
static MATCH_STATUS partition_prune_elements (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
					      const PRUNING_TERM * term, PRUNING_BITSET * pruned);
static const PRUNING_TERM *partition_comparison_term (const COMP_EVAL_TERM * comp, int key_side, PRUNING_TERM * term);
static int partition_get_value_from_key (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * key, DB_VALUE * attr_key,
					 bool * is_present);
static bool partition_is_unread_join_value (const PRUNING_CONTEXT * pinfo, const DB_VALUE * val);
static int partition_get_value_from_inarith (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * src, DB_VALUE * value_p,
					     bool * is_present);
static int partition_get_value_from_regu_var (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * key, DB_VALUE * value_p,
					      bool * is_value);
static MATCH_STATUS partition_prune_range (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
					   const PRUNING_TERM * term, PRUNING_BITSET * pruned);
static MATCH_STATUS partition_prune_list (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
					  const PRUNING_TERM * term, PRUNING_BITSET * pruned);
static MATCH_STATUS partition_prune_hash (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
					  const PRUNING_TERM * term, PRUNING_BITSET * pruned);
static int partition_find_partition_for_record (PRUNING_CONTEXT * pinfo, const OID * class_oid, RECDES * recdes,
						OID * partition_oid, HFID * partition_hfid,
						const heap_pending_record * pending, int *partition_pos,
						bool set_not_found_error = true);
#if defined (ENABLE_UNUSED_FUNCTION)
static int partition_prune_heap_scan (PRUNING_CONTEXT * pinfo);
static int partition_prune_index_scan (PRUNING_CONTEXT * pinfo);
#endif /* ENABLE_UNUSED_FUNCTION */

static int partition_find_inherited_btid (THREAD_ENTRY * thread_p, OID * src_class, OID * dest_class, BTID * src_btid,
					  BTID * dest_btid);
static int partition_attrinfo_get_key (THREAD_ENTRY * thread_p, PRUNING_CONTEXT * pcontext, DB_VALUE * curr_key,
				       OID * class_oid, BTID * btid, DB_VALUE * partition_key);

/* misc pruning functions */
static bool partition_decrement_value (DB_VALUE * val);

static void partition_set_cache_dbvalp_for_attribute (REGU_VARIABLE * var, DB_VALUE * val);
static bool partition_is_pred_const (const PRUNING_CONTEXT * pinfo, const PRED_EXPR * pr);
static bool partition_is_volatile_opcode (OPERATOR_TYPE opcode);
static bool partition_supports_pruning_op_for_function (const PRUNING_OP op, const REGU_VARIABLE * part_expr);
static MATCH_STATUS partition_prune_for_function (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * left,
						  const REGU_VARIABLE * right, REGU_VARIABLE * part_expr,
						  PRUNING_OP op, const PRUNING_TERM * term, PRUNING_BITSET * pruned);

/* PRUNING_BITSET manipulation functions */

/*
 * pruningset_init () - initialize a PRUNING_BITSET object
 * return : void
 * s (in/out) : PRUNING_BITSET object
 * count (in) : number of elements
 */
static void
pruningset_init (PRUNING_BITSET * s, int count)
{
  s->count = count;
  memset (s->set, 0, BITSET_WORD_COUNT * BITSET_WORD_SIZE);
}

/*
 * pruningset_set_all () - set all bits in in a PRUNING_BITSET
 * return : void
 * set (in/out) : PRUNING_BITSET object
 */
static void
pruningset_set_all (PRUNING_BITSET * set)
{
  memset (set->set, (~0), BITSET_WORD_COUNT * BITSET_WORD_SIZE);
}

/*
 * pruningset_copy () - copy a PRUNING_BITSET
 * return : void
 * dest (in/out) : destination
 * src (in)	 : source
 */
static void
pruningset_copy (PRUNING_BITSET * dest, const PRUNING_BITSET * src)
{
  unsigned int i;

  pruningset_init (dest, src->count);

  for (i = 0; i < BITSET_LENGTH (dest); i++)
    {
      dest->set[i] = src->set[i];
    }
}

/*
 * pruningset_add () - add an element
 * return : void
 * s (in/out) : PRUNING_BITSET object
 * i (in)     : element to add
 */
static void
pruningset_add (PRUNING_BITSET * s, int i)
{
  s->set[i / BITS_IN_WORD] |= (1 << (i % BITS_IN_WORD));
}

/*
 * pruningset_remove () - remove an element
 * return : void
 * s (in/out) : PRUNING_BITSET object
 * i (in)     : element to remove
 */
static void
pruningset_remove (PRUNING_BITSET * s, int i)
{
  s->set[i / BITS_IN_WORD] &= ~(1 << (i % BITS_IN_WORD));
}

/*
 * pruningset_intersect () - perform intersection on two PRUNING_BITSET
 *			     objects
 * return : void
 * left (in/out) :
 * right (in)	 :
 */
static void
pruningset_intersect (PRUNING_BITSET * left, const PRUNING_BITSET * right)
{
  unsigned int i;

  for (i = 0; i < BITSET_LENGTH (left); i++)
    {
      left->set[i] &= right->set[i];
    }
}

/*
 * pruningset_union () - perform intersection on two PRUNING_BITSET objects
 * return : void
 * left (in/out) :
 * right (in)	 :
 */
static void
pruningset_union (PRUNING_BITSET * left, const PRUNING_BITSET * right)
{
  unsigned int max, i;

  max = BITSET_LENGTH (left);
  if (BITSET_LENGTH (left) > BITSET_LENGTH (right))
    {
      max = BITSET_LENGTH (right);
    }

  for (i = 0; i < max; i++)
    {
      left->set[i] |= right->set[i];
    }
}

/*
 * pruningset_is_set () - test if an element is set
 * return : true if the element is set
 * s (in) : PRUNING_BITSET object
 * idx (in) : index to test
 */
static bool
pruningset_is_set (const PRUNING_BITSET * s, int idx)
{
  return ((s->set[idx / BITS_IN_WORD] & (1 << (idx % BITS_IN_WORD))) != 0);
}

/*
 * pruningset_popcount () - return the number of elements which are set in a
 *			    PRUNING_BITSET object
 * return : number of elements set
 * s (in) : PRUNING_BITSET object
 */
static int
pruningset_popcount (const PRUNING_BITSET * s)
{
  /* we expect to have only a few bits set, so the Brian Kernighan algorithm should be the fastest. */
  int count = 0;
  unsigned i, v;

  for (i = 0; i < BITSET_LENGTH (s); i++)
    {
      v = s->set[i];
      for (; v != 0; count++)
	{
	  v &= v - 1;
	}
    }

  if (count > s->count)
    {
      return s->count;
    }

  return count;
}

/*
 * pruningset_iterator_init () - initialize an iterator
 * return : void
 * set (in) :
 * i (in/out) :
 */
static void
pruningset_iterator_init (const PRUNING_BITSET * set, PRUNING_BITSET_ITERATOR * i)
{
  i->set = set;
  i->next = 0;
}

/*
 * pruningset_iterator_next () - advance the iterator
 * return      : next element
 * it (in/out) : iterator
 */
static int
pruningset_iterator_next (PRUNING_BITSET_ITERATOR * it)
{
  unsigned int i, j;
  unsigned int word;
  int pos = 0;

  if (it->next >= it->set->count)
    {
      it->next = -1;
      return -1;
    }

  for (i = it->next / BITS_IN_WORD; i < BITSET_LENGTH (it->set); i++)
    {
      if (it->set->set[i] == 0)
	{
	  continue;
	}

      word = it->set->set[i];
      pos = it->next % BITS_IN_WORD;

      for (j = pos; j < BITS_IN_WORD; j++)
	{
	  if ((word & (1 << j)) != 0)
	    {
	      it->next = i * BITS_IN_WORD + j + 1;
	      return (i * BITS_IN_WORD + j);
	    }
	}

      it->next = (i + 1) * BITS_IN_WORD;
    }

  it->next = -1;

  return -1;
}

/*
 * partition_free_cache_entry_kv () - A callback function to free memory
 *                                    allocated for a cache entry key and value.
 * return : error code or NO_ERROR
 * key (in)   :
 * data (in)  :
 * args (in)  :
 *
 */
static int
partition_free_cache_entry_kv (const void *key, void *data, void *args)
{
  return partition_free_cache_entry ((PARTITION_CACHE_ENTRY *) data);
}

/*
 * partition_free_cache_entry () - free memory allocated for a cache entry
 * return : error code or NO_ERROR
 * entry (in)  :
 *
 * Note: Since cache entries are not allocated in the private heaps used
 *  by threads, this function changes the private heap of the calling thread
 *  to the '0' heap (to use malloc/free) before actually freeing the memory
 *  and sets it back after it finishes
 */
static int
partition_free_cache_entry (PARTITION_CACHE_ENTRY * entry)
{
  HL_HEAPID old_heap;

  /* change private heap */
  old_heap = db_change_private_heap (NULL, shmem_heap_id (SHMEM_ID_PARTITION_CACHE));

  if (entry != NULL)
    {
      partition_lookup_free (entry->lookup);
      entry->lookup = NULL;

      for (int slot = 0; slot < PARTITION_PRED_SLOTS; slot++)
	{
	  partition_free_pred (NULL, entry->preds[slot].exchange (NULL));
	}

      if (entry->partitions != NULL)
	{
	  int i;

	  for (i = 0; i < entry->count; i++)
	    {
	      db_seq_free (entry->partitions[i].values);
	    }
	  shmem_free_and_init (entry->partitions);
	}

      shmem_free_and_init (entry);
    }

  db_change_private_heap (NULL, old_heap);

  return NO_ERROR;
}

/*
 * partition_cache_entry_to_pruning_context () - create a pruning context from
 *						 a cache entry
 * return : error code or NO_ERROR
 * pinfo (in/out) : pruning context
 * entry_p (in)	  : cache entry
 *
 * Note: The cached information is not copied into the curent context, it is
 * just referenced. This is because the cached information for partitions
 * represents only schema information and this information cannot be changed
 * unless the changer has exclusive access to this class. In this case,
 * other callers do not have access to this area.
 */
static int
partition_cache_entry_to_pruning_context (PRUNING_CONTEXT * pinfo, PARTITION_CACHE_ENTRY * entry_p)
{
  assert (pinfo != NULL);
  assert (entry_p != NULL);

  pinfo->count = entry_p->count;
  if (pinfo->count == 0)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      pinfo->error_code = ER_FAILED;
      return ER_FAILED;
    }

  pinfo->partitions = entry_p->partitions;
  pinfo->cache_entry = entry_p;
  pinfo->lookup = entry_p->lookup;
  pinfo->owns_lookup = false;

  pinfo->attr_id = entry_p->attr_id;

  pinfo->partition_type = (DB_PARTITION_TYPE) pinfo->partitions[0].partition_type;

  return NO_ERROR;
}

/*
 * partition_pruning_context_to_cache_entry () - create a cache entry from
 *						 a pruning context
 * return : cache entry object
 * pinfo (in) : pruning context
 */
static PARTITION_CACHE_ENTRY *
partition_pruning_context_to_cache_entry (PRUNING_CONTEXT * pinfo)
{
  PARTITION_CACHE_ENTRY *entry_p = NULL;
  int i = 0;
  HL_HEAPID old_heap_id = 0;

  assert (pinfo != NULL);

  entry_p = (PARTITION_CACHE_ENTRY *) shmem_alloc (SHMEM_ID_PARTITION_CACHE, sizeof (PARTITION_CACHE_ENTRY));
  if (entry_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PARTITION_CACHE_ENTRY));
      pinfo->error_code = ER_FAILED;
      goto error_return;
    }
  entry_p->partitions = NULL;
  entry_p->count = 0;
  entry_p->lookup = NULL;
  for (i = 0; i < PARTITION_PRED_SLOTS; i++)
    {
      std::atomic_init (&entry_p->preds[i], (PARTITION_PRED *) NULL);
    }
  i = 0;

  COPY_OID (&entry_p->class_oid, &pinfo->root_oid);
  entry_p->attr_id = pinfo->attr_id;

  entry_p->count = pinfo->count;

  entry_p->partitions =
    (OR_PARTITION *) shmem_alloc (SHMEM_ID_PARTITION_CACHE, entry_p->count * sizeof (OR_PARTITION));
  if (entry_p->partitions == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      entry_p->count * sizeof (PARTITION_CACHE_ENTRY));
      pinfo->error_code = ER_FAILED;
      goto error_return;
    }

  /* Change private heap to partition-cache shared heap for entry_p allocated values. These values outlast the current
   * thread heap */
  old_heap_id = db_change_private_heap (pinfo->thread_p, shmem_heap_id (SHMEM_ID_PARTITION_CACHE));
  for (i = 0; i < entry_p->count; i++)
    {
      COPY_OID (&entry_p->partitions[i].class_oid, &pinfo->partitions[i].class_oid);

      HFID_COPY (&entry_p->partitions[i].class_hfid, &pinfo->partitions[i].class_hfid);

      entry_p->partitions[i].partition_type = pinfo->partitions[i].partition_type;

      entry_p->partitions[i].rep_id = pinfo->partitions[i].rep_id;

      if (pinfo->partitions[i].values != NULL)
	{
	  entry_p->partitions[i].values = db_seq_copy (pinfo->partitions[i].values);
	  if (entry_p->partitions[i].values == NULL)
	    {
	      pinfo->error_code = ER_FAILED;
	      goto error_return;
	    }
	}
    }

  /* every context read from the cache shares it; NULL: they compare a value with the partitions one by one */
  entry_p->lookup = partition_lookup_build (pinfo, entry_p->partitions, entry_p->count);

  /* restore heap id */
  db_change_private_heap (pinfo->thread_p, old_heap_id);

  return entry_p;

error_return:
  if (entry_p != NULL)
    {
      if (entry_p->partitions != NULL)
	{
	  int j;

	  for (j = 0; j < i; j++)
	    {
	      if (entry_p->partitions[j].values != NULL)
		{
		  db_seq_free (entry_p->partitions[j].values);
		}
	    }

	  shmem_free_and_init (entry_p->partitions);
	}

      shmem_free_and_init (entry_p);
    }

  if (old_heap_id != 0)
    {
      db_change_private_heap (pinfo->thread_p, old_heap_id);
    }

  return NULL;
}

/*
 * partition_cache_pruning_context () - cache a pruning context
 * return : error code or NO_ERROR
 * pinfo (in) : pruning context
 * in_cache (out) : true if the cache holds an entry of the class: the one put here, or one another thread put first;
 *		    false if nothing was put (no cache, or the class is being modified by this transaction)
 */
static int
partition_cache_pruning_context (PRUNING_CONTEXT * pinfo, bool * in_cache)
{
  PARTITION_CACHE_ENTRY *entry_p = NULL;
  OID *oid_key = NULL;
  const void *val;

  *in_cache = false;

  if (!PARTITION_IS_CACHE_INITIALIZED ())
    {
      return NO_ERROR;
    }

  assert (pinfo != NULL);

  /* Check if this class is being modified by this transaction. If this is the case, we can't actually use this cache
   * entry because the next request might have already modified the partitioning schema and we won't know it */
  if (log_is_class_being_modified (pinfo->thread_p, &pinfo->root_oid))
    {
      return NO_ERROR;
    }

  entry_p = partition_pruning_context_to_cache_entry (pinfo);
  if (entry_p == NULL)
    {
      return ER_FAILED;
    }

  oid_key = &entry_p->class_oid;
  if (csect_enter (pinfo->thread_p, CSECT_PARTITION_CACHE, INF_WAIT) != NO_ERROR)
    {
      return ER_FAILED;
    }

  val = mht_put_if_not_exists (db_Partition_Ht, oid_key, entry_p);
  if (val == NULL)
    {
      csect_exit (pinfo->thread_p, CSECT_PARTITION_CACHE);
      return ER_FAILED;
    }

  if (val != entry_p)
    {
      /* another thread put it first */
      partition_free_cache_entry (entry_p);
    }
  *in_cache = true;

  csect_exit (pinfo->thread_p, CSECT_PARTITION_CACHE);

  return NO_ERROR;
}

/*
 * partition_load_context_from_cache () - load pruning info from cache
 * return : true if the pruning context was found in cache, false otherwise
 * pinfo (in/out)      : pruning context
 * is_modfied (in/out) : true if the class schema is being modified
 *
 * Note: If the class schema is being modified by the current transaction, the
 *  cache info is not used since it might not reflect the latest changes.
 *  There is no way that the class schema is being modified by another
 *  transaction than the one which is requesting the current pruning context.
 *  Any schema changes place a X_LOCK on the class and the transaction
 *  performing the operation has exclusive access to it (and implicitly to the
 *  entry in the cache). Because of this, we only have to look for the class
 *  in the modified list of the current transaction. If this changes (classes
 *  are no longer exclusively locked for alter), we have to review this
 *  function.
 */
static bool
partition_load_context_from_cache (PRUNING_CONTEXT * pinfo, bool * is_modfied)
{
  PARTITION_CACHE_ENTRY *entry_p = NULL;

  if (!PARTITION_IS_CACHE_INITIALIZED ())
    {
      return false;
    }

  assert (pinfo != NULL);

  /* Check if this class is being modified by this transaction. If this is the case, we can't actually use this cache
   * entry because the next request might have already modified the partitioning schema and we won't know it */
  if (log_is_class_being_modified (pinfo->thread_p, &pinfo->root_oid))
    {
      if (is_modfied != NULL)
	{
	  *is_modfied = true;
	}

      return false;
    }

  if (is_modfied != NULL)
    {
      *is_modfied = false;
    }

  if (csect_enter_as_reader (pinfo->thread_p, CSECT_PARTITION_CACHE, INF_WAIT) != NO_ERROR)
    {
      pinfo->error_code = ER_FAILED;
      return false;
    }

  entry_p = (PARTITION_CACHE_ENTRY *) mht_get (db_Partition_Ht, &pinfo->root_oid);
  if (entry_p == NULL)
    {
      csect_exit (pinfo->thread_p, CSECT_PARTITION_CACHE);
      return false;
    }

  if (partition_cache_entry_to_pruning_context (pinfo, entry_p) != NO_ERROR)
    {
      csect_exit (pinfo->thread_p, CSECT_PARTITION_CACHE);
      return false;
    }

  csect_exit (pinfo->thread_p, CSECT_PARTITION_CACHE);

  pinfo->is_from_cache = true;

  return true;
}

/*
 * partition_cache_init () - Initialize partition cache area
 *   return: NO_ERROR or error code
 *   thread_p (in) : thread entry
 *
 * Note: Creates and initializes a main memory hash table that will be
 * used by pruning operations. This routine should only be called once during
 * server boot.
 */
int
partition_cache_init (THREAD_ENTRY * thread_p)
{
  int error = NO_ERROR;

  er_log_debug (ARG_FILE_LINE, "creating partition cache\n");

  if (csect_enter (thread_p, CSECT_PARTITION_CACHE, INF_WAIT) != NO_ERROR)
    {
      return ER_FAILED;
    }
  if (PARTITION_IS_CACHE_INITIALIZED ())
    {
      /* nothing to do */
      goto cleanup;
    }

#if defined (SERVER_MODE)
  db_Partition_Ht =
    mht_create_on_heap (shmem_get_heap_id (SHMEM_ID_PARTITION_CACHE), PARTITION_CACHE_NAME,
			PARTITION_CACHE_SIZE, oid_hash, oid_compare_equals);
#else
  db_Partition_Ht = mht_create (PARTITION_CACHE_NAME, PARTITION_CACHE_SIZE, oid_hash, oid_compare_equals);
#endif
  if (db_Partition_Ht == NULL)
    {
      error = ER_FAILED;
      goto cleanup;
    }

cleanup:
  csect_exit (thread_p, CSECT_PARTITION_CACHE);

  return error;
}

/*
 * partition_cache_finalize () - cleanup the partition cache
 *   thread_p (in) : thread entry
 *
 * Note: This function deletes the partition cache.
 *	 This function should be called only during server shutdown
 */
void
partition_cache_finalize (THREAD_ENTRY * thread_p)
{
  er_log_debug (ARG_FILE_LINE, "deleting partition cache\n");

  if (csect_enter (thread_p, CSECT_PARTITION_CACHE, INF_WAIT) != NO_ERROR)
    {
      return;
    }

  if (PARTITION_IS_CACHE_INITIALIZED ())
    {
      (void) mht_map (db_Partition_Ht, partition_free_cache_entry_kv, NULL);
      mht_destroy (db_Partition_Ht);
      db_Partition_Ht = NULL;
    }

  csect_exit (thread_p, CSECT_PARTITION_CACHE);
}

/*
 * partition_decache_class () - remove a class from the partition hash
 * return : void
 * thread_p (in)  : thread entry
 * class_oid (in) : class OID
 *
 */
void
partition_decache_class (THREAD_ENTRY * thread_p, const OID * class_oid)
{
  if (!PARTITION_IS_CACHE_INITIALIZED ())
    {
      return;
    }

  if (csect_enter (thread_p, CSECT_PARTITION_CACHE, INF_WAIT) != NO_ERROR)
    {
      return;
    }

  (void) mht_rem (db_Partition_Ht, class_oid, partition_free_cache_entry_kv, NULL);

  csect_exit (thread_p, CSECT_PARTITION_CACHE);
}

/*
 * partition_rel_op_to_pruning_op () - convert REL_OP to PRUNING_OP
 * return : pruning operator
 * op (in) :
 */
static PRUNING_OP
partition_rel_op_to_pruning_op (REL_OP op)
{
  switch (op)
    {
    case R_EQ:
    case R_EQ_TORDER:
    case R_NULLSAFE_EQ:
      return PO_EQ;

    case R_NE:
      return PO_NE;

    case R_GT:
      return PO_GT;

    case R_GE:
      return PO_GE;

    case R_LT:
      return PO_LT;

    case R_LE:
      return PO_LE;

    case R_EQ_SOME:
      return PO_IN;

    case R_NE_ALL:
      return PO_NOT_IN;

    case R_NULL:
      return PO_IS_NULL;

    case R_EXISTS:
    case R_NE_SOME:
    case R_GT_SOME:
    case R_GE_SOME:
    case R_LT_SOME:
    case R_LE_SOME:
    case R_EQ_ALL:
    case R_GT_ALL:
    case R_GE_ALL:
    case R_LT_ALL:
    case R_LE_ALL:
    case R_SUPERSETEQ:
    case R_SUBSETEQ:
    case R_SUPERSET:
    case R_SUBSET:
      return PO_INVALID;

    case R_LIKE:
    default:
      return PO_INVALID;
    }

  return PO_INVALID;
}

/*
 * partition_commute_pruning_op () - the operator that compares the operands of op in the other order
 * return : pruning operator
 * op (in) : pruning operator of "a op b"
 *
 * Note: "a op b" is "b <result> a". Pruning reads a term as "key op value", so a term whose key is on the right is
 *	 read with this operator.
 */
static PRUNING_OP
partition_commute_pruning_op (PRUNING_OP op)
{
  switch (op)
    {
    case PO_LT:
      return PO_GT;

    case PO_LE:
      return PO_GE;

    case PO_GT:
      return PO_LT;

    case PO_GE:
      return PO_LE;

    default:
      return op;
    }
}

/*
 * pruningset_to_spec_list () - convert a pruningset to an array of
 *				PARTITION_SPEC_TYPE elements
 * return : error code or NO_ERROR
 * pinfo (in)  : pruning context
 * pruned (in) : pruned partitions
 */
static int
pruningset_to_spec_list (PRUNING_CONTEXT * pinfo, const PRUNING_BITSET * pruned)
{
  int cnt = 0, i = 0, pos = 0, error = NO_ERROR;
  PARTITION_SPEC_TYPE *spec = NULL;
  bool is_index = false;
  char *btree_name = NULL;
  OID *master_oid = NULL;
  BTID *master_btid = NULL;
  PRUNING_BITSET_ITERATOR it;

  cnt = pruningset_popcount (pruned);
  if (cnt == 0)
    {
      /* pruning did not find any partition, just return */
      error = NO_ERROR;
      goto cleanup;
    }

  if (pinfo->spec->access == ACCESS_METHOD_INDEX || pinfo->spec->access == ACCESS_METHOD_INDEX_KEY_INFO)
    {
      /* we have to load information about the index used so we can duplicate it for each partition */
      is_index = true;
      master_oid = &ACCESS_SPEC_CLS_OID (pinfo->spec);
      master_btid = &pinfo->spec->indexptr->btid;
      error =
	heap_get_indexinfo_of_btid (pinfo->thread_p, master_oid, master_btid, NULL, NULL, NULL, NULL, &btree_name,
				    NULL);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto cleanup;
	}
    }

  spec = (PARTITION_SPEC_TYPE *) shmem_alloc (SHMEM_ID_PARTITION_CACHE, cnt * sizeof (PARTITION_SPEC_TYPE));
  if (spec == NULL)
    {
      assert (false);
      error = ER_FAILED;
      goto cleanup;
    }

  pruningset_iterator_init (pruned, &it);

  pos = 0;
  for (i = 0, pos = pruningset_iterator_next (&it); i < cnt && pos >= 0; i++, pos = pruningset_iterator_next (&it))
    {
      COPY_OID (&spec[i].oid, &pinfo->partitions[pos + 1].class_oid);
      HFID_COPY (&spec[i].hfid, &pinfo->partitions[pos + 1].class_hfid);
      /* no page bitmap kept yet (scan_heap_scan_page_list ()) */
      spec[i].page_list_keep.partsect_ftab = NULL;
      spec[i].page_list_keep.npages = 0;
      spec[i].page_list_keep.nsects = 0;
      /* scan_heap_scan_set_page_list () copies the build even when the partition has no bitmap (an empty partition) */
      spec[i].page_list_keep_snapshot = 0;
      spec[i].page_list_keep_npages = 0;
      spec[i].pos = pos;
      spec[i].row_pruned = false;
      spec[i].btid_int_cached = false;
      spec[i].scan_locked = false;

      if (i == cnt - 1)
	{
	  spec[i].next = NULL;
	}
      else
	{
	  spec[i].next = &spec[i + 1];
	}

      if (is_index)
	{
	  error = heap_get_index_with_name (pinfo->thread_p, &spec[i].oid, btree_name, &spec[i].btid);

	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto cleanup;
	    }
	}
    }

cleanup:
  if (btree_name != NULL)
    {
      /* heap_get_indexinfo_of_btid calls strdup on the index name so we have to free it with free_and_init */
      shmem_free_and_init (btree_name);
    }

  pinfo->spec->curent = NULL;

  if (error != NO_ERROR)
    {
      if (spec != NULL)
	{
	  shmem_free (spec);
	}
      pinfo->spec->parts = NULL;
    }
  else
    {
      pinfo->spec->parts = spec;
    }

  return error;
}

/*
 * partition_values_match () - CBRD-27583: whether a constant of a predicate's expression is the partition
 *   expression's: of its type (and collation) and equal by that type's cmpval; a constant of another type makes another
 *   expression
 */
static bool
partition_values_match (const DB_VALUE * left, const DB_VALUE * right)
{
  if (DB_IS_NULL (left) || DB_IS_NULL (right))
    {
      return DB_IS_NULL (left) && DB_IS_NULL (right);
    }
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (left);
  if (type != DB_VALUE_DOMAIN_TYPE (right))
    {
      return false;
    }
  int collation = 0;
  if (TP_IS_CHAR_TYPE (type))
    {
      collation = db_get_string_collation (left);
      if (collation != db_get_string_collation (right))
	{
	  return false;
	}
    }
  return pr_type_from_id (type)->cmpval (left, right, 0, 1, NULL, collation) == DB_EQ;
}

/*
 * partition_types_agree () - CBRD-27583: whether a value's type is a domain's, the string types counting as one
 *			      (fetch_convert_regu_value)
 */
static bool
partition_types_agree (DB_TYPE type, DB_TYPE domain_type)
{
  return type == domain_type || (TP_IS_CHAR_TYPE (type) && TP_IS_CHAR_TYPE (domain_type));
}

/*
 * partition_do_regu_variables_match () - check if two regu variables match
 * return :
 * pinfo (in) :
 * left (in)  :
 * right (in) :
 */
static bool
partition_do_regu_variables_match (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * left, const REGU_VARIABLE * right)
{
  if (left == NULL || right == NULL)
    {
      return left == right;
    }

  if (left->type != right->type)
    {
      return false;
    }

  switch (left->type)
    {
    case TYPE_DBVAL:
      /* use dbval; a query's constant against the partition expression's */
      return partition_values_match (&left->value.dbval, &right->value.dbval);

    case TYPE_CONSTANT:
      /* use varptr */
      return partition_values_match (left->value.dbvalptr, right->value.dbvalptr);

    case TYPE_POS_VALUE:
      /* use val_pos for host variable references */
      return partition_values_match (pinfo->vd->dbval_ptr + left->value.val_pos,
				     pinfo->vd->dbval_ptr + right->value.val_pos);

    case TYPE_INARITH:
    case TYPE_OUTARITH:
      /* use arithptr */
      if (left->value.arithptr->opcode != right->value.arithptr->opcode)
	{
	  /* different operations */
	  return false;
	}

      /* check misc_operand for EXTRACT, etc */
      if (left->value.arithptr->misc_operand != right->value.arithptr->misc_operand)
	{
	  return false;
	}

      /* check left operand */
      if (!partition_do_regu_variables_match (pinfo, left->value.arithptr->leftptr, right->value.arithptr->leftptr))
	{
	  return false;
	}

      /* check right operand */
      if (!partition_do_regu_variables_match (pinfo, left->value.arithptr->rightptr, right->value.arithptr->rightptr))
	{
	  return false;
	}

      /* check third operand */
      if (!partition_do_regu_variables_match (pinfo, left->value.arithptr->thirdptr, right->value.arithptr->thirdptr))
	{
	  return false;
	}

      return true;

    case TYPE_ATTR_ID:
      /* use attr_descr */
      return left->value.attr_descr.id == right->value.attr_descr.id;

    default:
      return false;
    }

  return false;
}

/*
 * partition_list_has () - CBRD-27583: whether a list partition's values hold one equal to a value
 * return : DB_EQ if one is, DB_NE if none is, DB_UNK if a comparison has no answer (the term does not prune)
 * pinfo (in)	  : pruning context
 * term (in)	  : the term the value comes from (partition_compare_key)
 * values (in)	  : the partition's values
 * value (in)	  : the value
 */
static DB_VALUE_COMPARE_RESULT
partition_list_has (PRUNING_CONTEXT * pinfo, const PRUNING_TERM * term, DB_SEQ * values, const DB_VALUE * value)
{
  DB_VALUE_COMPARE_RESULT result = DB_NE;
  const int size = db_set_size (values);

  if (DB_IS_NULL (value))
    {
      /* equal to no value; IS NULL finds a partition's NULL */
      return DB_NE;
    }

  for (int j = 0; j < size && result == DB_NE; j++)
    {
      DB_VALUE col;

      /* peeked at the partition's values: never cleared */
      if (set_get_element_nocopy (values, j, &col) != NO_ERROR)
	{
	  return DB_UNK;
	}
      if (!DB_IS_NULL (&col))
	{
	  const DB_VALUE_COMPARE_RESULT compared = partition_compare_key (pinfo, term, &col, value);
	  result = compared == DB_EQ ? DB_EQ : compared == DB_UNK ? DB_UNK : DB_NE;
	}
    }

  return result;
}

/*
 * partition_prune_list () - Perform pruning for LIST type partitions
 * return : match status
 * pinfo (in)	  : pruning context
 * val (in)	  : the value to which the partition expression is compared
 * op (in)	  : operator to apply
 * term (in)	  : the term val comes from (partition_compare_key)
 * pruned (in/out): pruned partitions
 */
static MATCH_STATUS
partition_prune_list (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op, const PRUNING_TERM * term,
		      PRUNING_BITSET * pruned)
{
  OR_PARTITION *part;
  int size = 0, i = 0, j;
  DB_SEQ *part_collection = NULL;
  DB_COLLECTION *val_collection = NULL;
  DB_VALUE_COMPARE_RESULT has;
  MATCH_STATUS status = MATCH_NOT_FOUND;

  for (i = 0; i < PARTITIONS_COUNT (pinfo); i++)
    {
      part = &pinfo->partitions[i + 1];
      part_collection = part->values;

      size = db_set_size (part_collection);
      if (size < 0)
	{
	  return MATCH_NOT_FOUND;
	}

      switch (op)
	{
	case PO_IN:
	case PO_NOT_IN:
	  {
	    bool found = false;

	    /* Perform intersection on part_values and val. PO_IN adds this partition to the pruned list when the
	     * result is not empty, PO_NOT_IN when it is */
	    if (!db_value_type_is_collection (val))
	      {
		return MATCH_NOT_FOUND;
	      }

	    val_collection = db_get_set (val);
	    size = db_set_size (val_collection);
	    for (j = 0; j < size && !found; j++)
	      {
		DB_VALUE col;

		if (db_set_get (val_collection, j, &col) != NO_ERROR)
		  {
		    pinfo->error_code = ER_FAILED;
		    return MATCH_NOT_FOUND;
		  }
		has = partition_list_has (pinfo, term, part_collection, &col);
		pr_clear_value (&col);
		if (has == DB_UNK)
		  {
		    er_clear ();
		    return MATCH_NOT_FOUND;
		  }
		found = has == DB_EQ;
	      }

	    if (found == (op == PO_IN))
	      {
		/* add this partition */
		pruningset_add (pruned, i);
	      }

	    status = MATCH_OK;
	    break;
	  }

	case PO_IS_NULL:
	  /* Add this partition if part_values contains val. */
	  if (db_set_has_null (part_collection))
	    {
	      /* add this partition */
	      pruningset_add (pruned, i);
	      /* Since partition values are disjoint sets this is the only possible result */
	      return MATCH_OK;
	    }
	  break;

	case PO_EQ:
	  /* Add this partition if part_values contains val. */
	  has = partition_list_has (pinfo, term, part_collection, val);
	  if (has == DB_UNK)
	    {
	      er_clear ();
	      return MATCH_NOT_FOUND;
	    }
	  if (has == DB_EQ)
	    {
	      /* add this partition */
	      pruningset_add (pruned, i);
	      /* Since partition values are disjoint sets this is the only possible result */
	      return MATCH_OK;
	    }
	  break;

	case PO_NE:
	case PO_LT:
	case PO_LE:
	case PO_GT:
	case PO_GE:
	default:
	  return status = MATCH_NOT_FOUND;
	}
    }

  if (op == PO_EQ && status == MATCH_NOT_FOUND
      && (pinfo->use_join_values || (!DB_IS_NULL (val) && !db_value_type_is_collection (val))))
    {
      /* every partition was compared and none holds the value: no row can match it (CBRD-28000), and the value of an
       * outer row joins with no row of any partition (CBRD-27866). A NULL constant of <=> still reads all partitions,
       * since partition_list_has finds no NULL with it */
      status = MATCH_OK;
    }

  return status;
}

/*
 * partition_prune_hash () - Perform pruning for HASH type partitions
 * return : match status
 * pinfo (in)	  : pruning context
 * val (in)	  : the value to which the partition expression is compared
 * op (in)	  : operator to apply
 * term (in)	  : the term val comes from, whose conversion of it into the partition key's type it hashes
 * pruned (in/out): pruned partitions
 */
static MATCH_STATUS
partition_prune_hash (PRUNING_CONTEXT * pinfo, const DB_VALUE * val_p, const PRUNING_OP op, const PRUNING_TERM * term,
		      PRUNING_BITSET * pruned)
{
  int idx = 0;
  int hash_size = PARTITIONS_COUNT (pinfo);
  TP_DOMAIN *col_domain = NULL;
  DB_VALUE val;
  const DB_VALUE *key = NULL;
  MATCH_STATUS status = MATCH_NOT_FOUND;

  db_make_null (&val);

  col_domain = pinfo->partition_pred->func_regu->domain;
  switch (op)
    {
    case PO_EQ:
      /* type checking might not have coerced val to the type of the column: the term's conversion does it */
      if (partition_convert_value (term, col_domain, val_p, &val, &key) != DOMAIN_COMPATIBLE)
	{
	  /* We cannot set an error here because this is not considered to be an error when scanning regular
	   * tables. We can consider this predicate to be always false so status to MATCH_OK to simulate the case
	   * when no appropriate partition was found. */
	  if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      pinfo->error_code = ER_OUT_OF_VIRTUAL_MEMORY;
	      status = MATCH_NOT_FOUND;
	      break;
	    }
	  er_clear ();
	  pr_clear_value (&val);
	  key = &val;
	}
      else if (key == NULL)
	{
	  /* no conversion decided for the value's type */
	  status = MATCH_NOT_FOUND;
	  break;
	}

      idx = mht_valhash (key, hash_size);

      /* Start from 1 because we're using position 0 for the master class */
      pruningset_add (pruned, idx);

      status = MATCH_OK;
      break;

    case PO_IN:
      {
	DB_COLLECTION *values = NULL;
	int size = 0, i, idx;

	if (!db_value_type_is_collection (val_p))
	  {
	    /* This is an error and it should be handled outside of the pruning environment */
	    status = MATCH_NOT_FOUND;
	    goto cleanup;
	  }

	/* the elements have the partition key's type (partition_prune_elements, partition_prune_for_function) */
	values = db_get_set (val_p);
	size = db_set_size (values);
	if (size < 0)
	  {
	    pinfo->error_code = ER_FAILED;
	    status = MATCH_NOT_FOUND;
	    goto cleanup;
	  }

	for (i = 0; i < size; i++)
	  {
	    DB_VALUE col;

	    if (db_set_get (values, i, &col) != NO_ERROR)
	      {
		pinfo->error_code = ER_FAILED;
		status = MATCH_NOT_FOUND;
		goto cleanup;
	      }

	    if (DB_IS_NULL (&col))
	      {
		/* equal to no key */
		continue;
	      }
	    if (DB_VALUE_DOMAIN_TYPE (&col) != TP_DOMAIN_TYPE (col_domain))
	      {
		pr_clear_value (&col);
		status = MATCH_NOT_FOUND;
		goto cleanup;
	      }

	    idx = mht_valhash (&col, hash_size);
	    pruningset_add (pruned, idx);

	    pr_clear_value (&col);
	  }

	status = MATCH_OK;
	break;
      }

    case PO_IS_NULL:
      /* first partition */
      pruningset_add (pruned, 0);
      status = MATCH_OK;
      break;

    default:
      status = MATCH_NOT_FOUND;
      break;
    }

cleanup:
  pr_clear_value (&val);

  return status;
}

/*
 * partition_prune_range () - Perform pruning for RANGE type partitions
 * return : match status
 * pinfo (in)	   : pruning context
 * val(in)	   : the value to which the partition expression is compared
 * op (in)	   : operator to apply
 * term (in)	   : the term val comes from (partition_compare_key)
 * pruned (in/out) : pruned partitions
 */
static MATCH_STATUS
partition_prune_range (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op, const PRUNING_TERM * term,
		       PRUNING_BITSET * pruned)
{
  int i = 0, error = NO_ERROR;
  int added = 0;
  OR_PARTITION *part;
  DB_VALUE min, max;
  int rmin = DB_UNK, rmax = DB_UNK;
  MATCH_STATUS status = MATCH_NOT_FOUND;

  db_make_null (&min);
  db_make_null (&max);

  if (db_value_type_is_collection (val))
    {
      PRUNING_BITSET new_pruned;
      DB_COLLECTION *values = NULL;
      DB_VALUE col;
      int size, j;

      /* the elements have the partition key's type (partition_prune_elements, partition_prune_for_function) */
      values = db_get_set (val);
      size = db_set_size (values);
      if (size < 0)
	{
	  pinfo->error_code = ER_FAILED;
	  status = MATCH_NOT_FOUND;
	  goto cleanup;
	}

      if (size == 0)
	{
	  /* no element: "= ALL" of it holds for every row, so the term does not prune */
	  status = MATCH_NOT_FOUND;
	  goto cleanup;
	}

      /* every element must prune: one that does not (MATCH_NOT_FOUND) leaves all partitions to read */
      status = MATCH_OK;
      for (j = 0; j < size; j++)
	{
	  if (db_set_get (values, j, &col) != NO_ERROR)
	    {
	      pinfo->error_code = ER_FAILED;
	      status = MATCH_NOT_FOUND;
	      goto cleanup;
	    }

	  if (!DB_IS_NULL (&col)
	      && !partition_types_agree (DB_VALUE_DOMAIN_TYPE (&col),
					 TP_DOMAIN_TYPE (pinfo->partition_pred->func_regu->domain)))
	    {
	      pr_clear_value (&col);
	      status = MATCH_NOT_FOUND;
	      goto cleanup;
	    }

	  pruningset_init (&new_pruned, PARTITIONS_COUNT (pinfo));
	  if (partition_prune_range (pinfo, &col, op, NULL, &new_pruned) != MATCH_OK)
	    {
	      status = MATCH_NOT_FOUND;
	    }
	  if (j > 0)
	    {
	      if (op == PO_EQ)
		{
		  pruningset_intersect (pruned, &new_pruned);
		}
	      else
		{
		  pruningset_union (pruned, &new_pruned);
		}
	    }
	  else
	    {
	      pruningset_copy (pruned, &new_pruned);
	    }

	  pr_clear_value (&col);
	}

      return status;
    }

  for (i = 0; i < PARTITIONS_COUNT (pinfo); i++)
    {
      part = &pinfo->partitions[i + 1];

      /* peeked at the partition's values: never cleared */
      error = set_get_element_nocopy (part->values, 0, &min);
      min.need_clear = false;
      if (error != NO_ERROR)
	{
	  pinfo->error_code = error;
	  status = MATCH_NOT_FOUND;
	  goto cleanup;
	}

      error = set_get_element_nocopy (part->values, 1, &max);
      max.need_clear = false;
      if (error != NO_ERROR)
	{
	  pinfo->error_code = error;
	  status = MATCH_NOT_FOUND;
	  goto cleanup;
	}

      if (DB_IS_NULL (&min))
	{
	  /* MINVALUE */
	  rmin = DB_LT;
	}
      else
	{
	  rmin = partition_compare_key (pinfo, term, &min, val);
	}

      if (DB_IS_NULL (&max))
	{
	  /* MAXVALUE */
	  rmax = DB_LT;
	}
      else
	{
	  if (op == PO_GT)
	    {
	      /* Partitioning interval is stored as [min, max). Try to convert it to [min, max--] in order to handle
	       * some limit cases like val > max-- which should not match any partition */
	      (void) partition_decrement_value (&max);
	    }
	  /* val against max */
	  rmax = partition_compare_key (pinfo, term, &max, val);
	  rmax = rmax == DB_LT ? DB_GT : rmax == DB_GT ? DB_LT : rmax;
	}

      if (rmin == DB_UNK || rmax == DB_UNK)
	{
	  /* the term does not prune */
	  er_clear ();
	  status = MATCH_NOT_FOUND;
	  added = 0;
	  goto cleanup;
	}

      status = MATCH_OK;
      switch (op)
	{
	case PO_IN:
	case PO_EQ:
	  /* Filter is part_expr = value. Find the *only* partition for which min <= value < max */
	  if ((rmin == DB_EQ || rmin == DB_LT) && rmax == DB_LT)
	    {
	      pruningset_add (pruned, i);
	      ++added;
	      /* no need to look any further */
	      goto cleanup;
	    }
	  break;

	case PO_LT:
	  /* Filter is part_expr < value. All partitions for which min < value qualify */
	  if (rmin == DB_LT)
	    {
	      pruningset_add (pruned, i);
	      ++added;
	    }
	  break;

	case PO_LE:
	  /* Filter is part_expr <= value. All partitions for which min <= value qualify */
	  if (rmin == DB_EQ)
	    {
	      /* this is the only partition than can qualify */
	      pruningset_add (pruned, i);
	      ++added;
	      goto cleanup;
	    }
	  else if (rmin == DB_LT)
	    {
	      pruningset_add (pruned, i);
	      ++added;
	    }
	  break;

	case PO_GT:
	  /* Filter is part_expr > value. All partitions for which value < max qualify */
	  if (rmax == DB_LT)
	    {
	      pruningset_add (pruned, i);
	      ++added;
	    }
	  break;

	case PO_GE:
	  /* Filter is part_expr > value. All partitions for which value < max qualify */
	  if (rmax == DB_LT)
	    {
	      pruningset_add (pruned, i);
	      ++added;
	    }
	  break;

	case PO_IS_NULL:
	  if (DB_IS_NULL (&min))
	    {
	      pruningset_add (pruned, i);
	      ++added;
	      /* no need to look any further */
	      goto cleanup;
	    }
	  break;

	default:
	  status = MATCH_NOT_FOUND;
	  goto cleanup;
	}
    }

cleanup:
  pr_clear_value (&min);
  pr_clear_value (&max);

  if (status == MATCH_OK && added == 0 && op != PO_EQ && op != PO_IN)
    {
      /* no partition qualifies for the range: the term does not prune. For an equality every partition was compared
       * and none holds the value, so no row can match it (CBRD-28000), and the value of an outer row joins with no
       * row of any partition (CBRD-27866) */
      status = MATCH_NOT_FOUND;
    }

  return status;
}

/*
 * partition_range_lookup_order () - CBRD-28861: read range partitions' bounds and order them by their upper bounds
 * return : true if the partitions order so that partition_range_lookup_find () finds the partition
 *	    partition_prune_range () does
 * pinfo (in)	   : pruning context
 * domain (in)	   : the partition key's domain
 * partitions (in) : the partitions array, partitions[0] the partitioned class
 * bounds (out)	   : the partitions' bounds, one for each partition
 * n (in)	   : number of partitions
 *
 * Note: The partitions must not overlap: a partition's lower bound is not below the upper bound of the partition before
 *	 it, and only the first one starts at MINVALUE. The partition holding a value is then the first one whose upper
 *	 bound is above it, if that one's lower bound is not above it.
 */
static bool
partition_range_lookup_order (PRUNING_CONTEXT * pinfo, const TP_DOMAIN * domain, const OR_PARTITION * partitions,
			      PARTITION_RANGE_BOUND * bounds, int n)
{
  bool ordered = true;
  int k;

  for (k = 0; k < n; k++)
    {
      DB_SEQ *values = partitions[k + 1].values;
      PARTITION_RANGE_BOUND *bound = &bounds[k];

      if (values == NULL || db_set_size (values) != 2 || set_get_element_nocopy (values, 0, &bound->min) != NO_ERROR
	  || set_get_element_nocopy (values, 1, &bound->max) != NO_ERROR)
	{
	  return false;
	}
      /* peeked at the partition's values: never cleared */
      bound->min.need_clear = false;
      bound->max.need_clear = false;
      bound->pos = k;

      if ((!DB_IS_NULL (&bound->min)
	   && !partition_types_agree (DB_VALUE_DOMAIN_TYPE (&bound->min), TP_DOMAIN_TYPE (domain)))
	  || (!DB_IS_NULL (&bound->max)
	      && !partition_types_agree (DB_VALUE_DOMAIN_TYPE (&bound->max), TP_DOMAIN_TYPE (domain))))
	{
	  return false;
	}
    }

  /* MAXVALUE last; a comparison that fails leaves an order the checks below do not use */
  /* *INDENT-OFF* */
  cubmem::stable_sort (bounds, bounds + n, [pinfo, &ordered] (const PARTITION_RANGE_BOUND &a,
                                                           const PARTITION_RANGE_BOUND &b)
    {
      if (DB_IS_NULL (&a.max) || DB_IS_NULL (&b.max))
        {
          return !DB_IS_NULL (&a.max) && DB_IS_NULL (&b.max);
        }
      const DB_VALUE_COMPARE_RESULT result = partition_compare_key (pinfo, NULL, &a.max, &b.max);
      if (result == DB_UNK)
        {
          ordered = false;
        }
      return result == DB_LT;
    });
  /* *INDENT-ON* */
  if (!ordered)
    {
      return false;
    }

  for (k = 0; k < n; k++)
    {
      const PARTITION_RANGE_BOUND *bound = &bounds[k];
      const PARTITION_RANGE_BOUND *prev = k > 0 ? &bounds[k - 1] : NULL;

      if (DB_IS_NULL (&bound->max) && k != n - 1)
	{
	  /* two MAXVALUE partitions */
	  return false;
	}
      /* prev->max is not MAXVALUE, which is only the last */
      if (prev != NULL && !DB_IS_NULL (&bound->max)
	  && partition_compare_key (pinfo, NULL, &prev->max, &bound->max) != DB_LT)
	{
	  return false;
	}

      if (DB_IS_NULL (&bound->min))
	{
	  if (prev != NULL)
	    {
	      /* only the first partition starts at MINVALUE */
	      return false;
	    }
	}
      else if (prev != NULL)
	{
	  const DB_VALUE_COMPARE_RESULT result = partition_compare_key (pinfo, NULL, &prev->max, &bound->min);
	  if (result != DB_LT && result != DB_EQ)
	    {
	      return false;
	    }
	}
    }

  return true;
}

/*
 * partition_list_lookup_order () - CBRD-28861: read list partitions' values and order them
 * return : true if the values order so that partition_list_lookup_find () finds the partition partition_prune_list ()
 *	    does
 * pinfo (in)	     : pruning context
 * domain (in)	     : the partition key's domain
 * partitions (in)   : the partitions array, partitions[0] the partitioned class
 * n (in)	     : number of partitions
 * values (out)	     : the partitions' values that are not NULL, room for all of them
 * value_count (out) : number of values, no two of them equal
 * null_pos (out)    : the first partition holding a NULL, or -1
 *
 * Note: partition_prune_list () finds the first partition in the partitions array holding a value equal to the one
 *	 searched. DDL checks the values of the partitions by its own comparison, not by the domain's on the server, so
 *	 of values equal by the domain in two partitions the lookup keeps the first partition's.
 */
static bool
partition_list_lookup_order (PRUNING_CONTEXT * pinfo, const TP_DOMAIN * domain, const OR_PARTITION * partitions, int n,
			     PARTITION_LIST_VALUE * values, int *value_count, int *null_pos)
{
  bool ordered = true;
  int count = 0, k, j;

  *value_count = 0;
  *null_pos = -1;

  for (k = 0; k < n; k++)
    {
      DB_SEQ *seq = partitions[k + 1].values;
      const int size = seq != NULL ? db_set_size (seq) : -1;

      if (size < 0)
	{
	  return false;
	}
      for (j = 0; j < size; j++)
	{
	  DB_VALUE value;

	  if (set_get_element_nocopy (seq, j, &value) != NO_ERROR)
	    {
	      return false;
	    }
	  /* peeked at the partition's values: never cleared */
	  value.need_clear = false;

	  if (DB_IS_NULL (&value))
	    {
	      if (*null_pos < 0)
		{
		  *null_pos = k;
		}
	      continue;
	    }
	  if (!partition_types_agree (DB_VALUE_DOMAIN_TYPE (&value), TP_DOMAIN_TYPE (domain)))
	    {
	      return false;
	    }
	  values[count].value = value;
	  values[count].pos = k;
	  count++;
	}
    }

  /* stable: of equal values, the first partition's stays first */
  /* *INDENT-OFF* */
  cubmem::stable_sort (values, values + count, [pinfo, &ordered] (const PARTITION_LIST_VALUE &a,
                                                               const PARTITION_LIST_VALUE &b)
    {
      const DB_VALUE_COMPARE_RESULT result = partition_compare_key (pinfo, NULL, &a.value, &b.value);
      if (result == DB_UNK)
        {
          ordered = false;
        }
      return result == DB_LT;
    });
  /* *INDENT-ON* */
  if (!ordered)
    {
      return false;
    }

  /* keep the first of equal values; the order is checked as they are kept */
  if (count > 0)
    {
      int kept = 1;

      for (k = 1; k < count; k++)
	{
	  const DB_VALUE_COMPARE_RESULT result =
	    partition_compare_key (pinfo, NULL, &values[kept - 1].value, &values[k].value);

	  if (result == DB_EQ)
	    {
	      continue;
	    }
	  if (result != DB_LT)
	    {
	      return false;
	    }
	  values[kept++] = values[k];
	}
      count = kept;
    }

  *value_count = count;
  return true;
}

/*
 * partition_lookup_build () - CBRD-28861: order range or list partitions by their values for
 *			       partition_range_lookup_find () or partition_list_lookup_find ()
 * return : the lookup, or NULL: the partitions are compared one by one (too few of them, values that do not order by
 *	    the partition key's domain, no memory)
 * pinfo (in)	   : pruning context, its partition predicate loaded
 * partitions (in) : the partitions array, partitions[0] the partitioned class; the lookup peeks at its values, so it
 *		     must be freed (partition_lookup_free) before them
 * count (in)	   : its count
 *
 * Note: It is allocated with malloc, since a partition cache entry keeps it.
 */
static PARTITION_LOOKUP *
partition_lookup_build (PRUNING_CONTEXT * pinfo, const OR_PARTITION * partitions, int count)
{
  PARTITION_LOOKUP *lookup = NULL;
  const TP_DOMAIN *domain = NULL;
  const int n = count - 1;
  bool built = false;

  if (pinfo->partition_pred == NULL || pinfo->partition_pred->func_regu == NULL
      || pinfo->partition_pred->func_regu->domain == NULL)
    {
      return NULL;
    }
  if (!(pinfo->partition_type == DB_PARTITION_RANGE && n >= PARTITION_RANGE_LOOKUP_MIN_PARTITIONS)
      && !(pinfo->partition_type == DB_PARTITION_LIST && n >= PARTITION_LIST_LOOKUP_MIN_PARTITIONS))
    {
      return NULL;
    }
  domain = pinfo->partition_pred->func_regu->domain;

  lookup = (PARTITION_LOOKUP *) shmem_alloc (SHMEM_ID_PARTITION_CACHE, sizeof (PARTITION_LOOKUP));
  if (lookup == NULL)
    {
      /* no error: pruning compares the value with the partitions one by one */
      return NULL;
    }
  lookup->partitions = partitions;
  lookup->count = count;
  lookup->key_type = TP_DOMAIN_TYPE (domain);
  lookup->collation_id = TP_DOMAIN_COLLATION (domain);
  lookup->bounds = NULL;
  lookup->bound_count = 0;
  lookup->values = NULL;
  lookup->value_count = 0;
  lookup->null_pos = -1;

  if (pinfo->partition_type == DB_PARTITION_RANGE)
    {
      lookup->bounds =
	(PARTITION_RANGE_BOUND *) shmem_alloc (SHMEM_ID_PARTITION_CACHE, n * sizeof (PARTITION_RANGE_BOUND));
      lookup->bound_count = n;
      built = lookup->bounds != NULL && partition_range_lookup_order (pinfo, domain, partitions, lookup->bounds, n);
    }
  else
    {
      int size = 0, k;

      /* room for every value, NULLs among them */
      for (k = 0; k < n; k++)
	{
	  const int part_size = partitions[k + 1].values != NULL ? db_set_size (partitions[k + 1].values) : -1;
	  if (part_size < 0)
	    {
	      size = -1;
	      break;
	    }
	  size += part_size;
	}
      if (size >= PARTITION_LIST_LOOKUP_MIN_VALUES)
	{
	  lookup->values =
	    (PARTITION_LIST_VALUE *) shmem_alloc (SHMEM_ID_PARTITION_CACHE,
						     size * sizeof (PARTITION_LIST_VALUE));
	  built = lookup->values != NULL
	    && partition_list_lookup_order (pinfo, domain, partitions, n, lookup->values, &lookup->value_count,
					    &lookup->null_pos)
	    && lookup->value_count >= PARTITION_LIST_LOOKUP_MIN_VALUES;
	}
    }

  if (!built)
    {
      /* no error: pruning compares the value with the partitions one by one; clear what a comparison that failed
       * (DB_UNK) may have left, as partition_prune_range () and partition_prune_list () do */
      er_clear ();
      partition_lookup_free (lookup);
      return NULL;
    }

  return lookup;
}

/*
 * partition_lookup_free () - free a lookup partition_lookup_build () built
 * return : void
 * lookup (in) : the lookup, or NULL
 */
static void
partition_lookup_free (PARTITION_LOOKUP * lookup)
{
  if (lookup == NULL)
    {
      return;
    }

  if (lookup->bounds != NULL)
    {
      shmem_free_and_init (lookup->bounds);
    }
  if (lookup->values != NULL)
    {
      shmem_free_and_init (lookup->values);
    }
  shmem_free_and_init (lookup);
}

/*
 * partition_lookup_get () - CBRD-28861: the lookup of the partitions a pruning context holds
 * return : the lookup, or NULL: compare a value with the partitions one by one
 * pinfo (in/out) : pruning context of range or list partitions
 *
 * Note: A context read from the partition cache uses the cache entry's. A context that owns its partitions builds one
 *	 after PARTITION_LOOKUP_BUILD_AFTER searches.
 */
static const PARTITION_LOOKUP *
partition_lookup_get (PRUNING_CONTEXT * pinfo)
{
  const PARTITION_LOOKUP *lookup = pinfo->lookup;
  const TP_DOMAIN *domain = NULL;

  if (lookup == NULL)
    {
      const int min_partitions = pinfo->partition_type == DB_PARTITION_RANGE
	? PARTITION_RANGE_LOOKUP_MIN_PARTITIONS : PARTITION_LIST_LOOKUP_MIN_PARTITIONS;

      /* a few partitions, or a part of them a caller prunes with for a while (partition_check_record_for_partition),
       * builds none */
      if (pinfo->is_from_cache || pinfo->lookup_searches < 0 || PARTITIONS_COUNT (pinfo) < min_partitions)
	{
	  return NULL;
	}
      if (++pinfo->lookup_searches < PARTITION_LOOKUP_BUILD_AFTER)
	{
	  return NULL;
	}

      lookup = partition_lookup_build (pinfo, pinfo->partitions, pinfo->count);
      if (lookup == NULL)
	{
	  /* not again */
	  pinfo->lookup_searches = -1;
	  return NULL;
	}
      pinfo->lookup = lookup;
      pinfo->owns_lookup = true;
    }

  /* a caller may prune with a part of the partitions for a while (partition_find_partition_for_load) */
  if (lookup->partitions != pinfo->partitions || lookup->count != pinfo->count)
    {
      return NULL;
    }

  domain = pinfo->partition_pred->func_regu->domain;
  if (TP_DOMAIN_TYPE (domain) != lookup->key_type || TP_DOMAIN_COLLATION (domain) != lookup->collation_id)
    {
      return NULL;
    }

  return lookup;
}

/*
 * partition_range_lookup_find () - CBRD-28861: find the range partition of a value of the partition key's domain by a
 *				    binary search over the partitions' upper bounds
 * return : true if found as partition_prune_range () finds it; false: call partition_prune_range ()
 * pinfo (in)	: pruning context of range partitions
 * val (in)	: the value
 * op (in)	: PO_EQ, or PO_IS_NULL for a NULL
 * term (in)	: the term val comes from; only NULL (val has the partition key's domain) is searched
 * pos (out)	: the partition's position (pinfo->partitions[*pos + 1]), or -1: no partition
 * status (out) : match status, as partition_prune_range () returns it
 */
static bool
partition_range_lookup_find (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
			     const PRUNING_TERM * term, int *pos, MATCH_STATUS * status)
{
  const PARTITION_LOOKUP *lookup = NULL;
  DB_VALUE_COMPARE_RESULT result;
  int lo, hi;

  *pos = -1;
  *status = MATCH_NOT_FOUND;

  /* a term compares by its own comparison (partition_compare_key), a list by its elements; a NULL is compared by an
   * equality as the lowest value */
  if (term != NULL || db_value_type_is_collection (val))
    {
      return false;
    }
  if (!(op == PO_EQ && !DB_IS_NULL (val)) && !(op == PO_IS_NULL && DB_IS_NULL (val)))
    {
      return false;
    }

  lookup = partition_lookup_get (pinfo);
  if (lookup == NULL)
    {
      return false;
    }

  if (op == PO_IS_NULL)
    {
      /* the partition that starts at MINVALUE, which is the first */
      if (DB_IS_NULL (&lookup->bounds[0].min))
	{
	  *pos = lookup->bounds[0].pos;
	  *status = MATCH_OK;
	}
      return true;
    }

  if (!partition_types_agree (DB_VALUE_DOMAIN_TYPE (val), lookup->key_type))
    {
      return false;
    }

  /* the first partition whose upper bound is above the value */
  lo = 0;
  hi = lookup->bound_count;
  while (lo < hi)
    {
      const int mid = lo + (hi - lo) / 2;
      const DB_VALUE *max = &lookup->bounds[mid].max;

      /* MAXVALUE is above every value */
      result = DB_IS_NULL (max) ? DB_GT : partition_compare_key (pinfo, NULL, max, val);
      if (result == DB_UNK)
	{
	  return false;
	}
      if (result == DB_GT)
	{
	  hi = mid;
	}
      else
	{
	  lo = mid + 1;
	}
    }

  /* an equality no partition holds prunes them all, as partition_prune_range () */
  *status = MATCH_OK;
  if (lo < lookup->bound_count)
    {
      const DB_VALUE *min = &lookup->bounds[lo].min;

      /* MINVALUE is below every value */
      result = DB_IS_NULL (min) ? DB_LT : partition_compare_key (pinfo, NULL, min, val);
      if (result == DB_UNK)
	{
	  *status = MATCH_NOT_FOUND;
	  return false;
	}
      if (result != DB_GT)
	{
	  *pos = lookup->bounds[lo].pos;
	}
    }

  return true;
}

/*
 * partition_list_lookup_find () - CBRD-28861: find the list partition of a value of the partition key's domain by a
 *				   binary search over the partitions' values
 * return : true if found as partition_prune_list () finds it; false: call partition_prune_list ()
 * pinfo (in)	: pruning context of list partitions
 * val (in)	: the value
 * op (in)	: PO_EQ, or PO_IS_NULL for a NULL
 * term (in)	: the term val comes from; only NULL (val has the partition key's domain) is searched
 * pos (out)	: the partition's position (pinfo->partitions[*pos + 1]), or -1: no partition
 * status (out) : match status, as partition_prune_list () returns it
 */
static bool
partition_list_lookup_find (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
			    const PRUNING_TERM * term, int *pos, MATCH_STATUS * status)
{
  const PARTITION_LOOKUP *lookup = NULL;
  DB_VALUE_COMPARE_RESULT result;
  int lo, hi;

  *pos = -1;
  *status = MATCH_NOT_FOUND;

  /* a term compares by its own comparison (partition_compare_key), an IN list by its elements */
  if (term != NULL || db_value_type_is_collection (val))
    {
      return false;
    }
  if (!(op == PO_EQ && !DB_IS_NULL (val)) && !(op == PO_IS_NULL && DB_IS_NULL (val)))
    {
      return false;
    }

  lookup = partition_lookup_get (pinfo);
  if (lookup == NULL)
    {
      return false;
    }

  if (op == PO_IS_NULL)
    {
      /* the first partition holding a NULL; none: not found, as partition_prune_list () */
      if (lookup->null_pos >= 0)
	{
	  *pos = lookup->null_pos;
	  *status = MATCH_OK;
	}
      return true;
    }

  if (!partition_types_agree (DB_VALUE_DOMAIN_TYPE (val), lookup->key_type))
    {
      return false;
    }

  /* the first value not below the searched one */
  lo = 0;
  hi = lookup->value_count;
  while (lo < hi)
    {
      const int mid = lo + (hi - lo) / 2;

      result = partition_compare_key (pinfo, NULL, &lookup->values[mid].value, val);
      if (result == DB_UNK)
	{
	  return false;
	}
      if (result == DB_LT)
	{
	  lo = mid + 1;
	}
      else
	{
	  hi = mid;
	}
    }

  /* an equality no partition holds prunes them all, as partition_prune_list () */
  if (lo < lookup->value_count)
    {
      result = partition_compare_key (pinfo, NULL, &lookup->values[lo].value, val);
      if (result == DB_UNK)
	{
	  return false;
	}
      if (result == DB_EQ)
	{
	  *pos = lookup->values[lo].pos;
	}
    }
  *status = MATCH_OK;

  return true;
}

#if !defined (NDEBUG)
/*
 * partition_lookup_check () - assert that partition_prune_range () or partition_prune_list () finds what the lookup
 *			       found
 * return : void
 * pinfo (in)  : pruning context
 * val (in)    : the value
 * op (in)     : operator
 * pos (in)    : the partition found, or -1
 * status (in) : match status found
 */
static void
partition_lookup_check (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op, int pos,
			MATCH_STATUS status)
{
  PRUNING_BITSET pruned;
  const int error_code = pinfo->error_code;
  MATCH_STATUS scanned;

  pruningset_init (&pruned, PARTITIONS_COUNT (pinfo));
  if (pinfo->partition_type == DB_PARTITION_RANGE)
    {
      scanned = partition_prune_range (pinfo, val, op, NULL, &pruned);
    }
  else
    {
      scanned = partition_prune_list (pinfo, val, op, NULL, &pruned);
    }
  pinfo->error_code = error_code;

  assert (scanned == status);
  if (status == MATCH_OK)
    {
      assert (pruningset_popcount (&pruned) == (pos >= 0 ? 1 : 0));
      assert (pos < 0 || pruningset_is_set (&pruned, pos));
    }
}
#endif /* !NDEBUG */

/*
 * partition_prune_db_val () - prune partitions using the given DB_VALUE
 * return : match status
 * pinfo (in)	   : pruning context
 * val (in)	   : value to use for pruning
 * op (in)	   : operation to be applied for value
 * term (in)	   : the term val comes from; NULL: val has the partition key's domain
 * pruned (in/out) : pruned partitions
 */
static MATCH_STATUS
partition_prune_db_val (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op, const PRUNING_TERM * term,
			PRUNING_BITSET * pruned)
{
  switch (pinfo->partition_type)
    {
    case DB_PARTITION_HASH:
      return partition_prune_hash (pinfo, val, op, term, pruned);

    case DB_PARTITION_RANGE:
      {
	MATCH_STATUS status = MATCH_NOT_FOUND;
	int pos = -1;

	/* CBRD-28861: the partition of a row's key by a binary search */
	if (partition_range_lookup_find (pinfo, val, op, term, &pos, &status))
	  {
#if !defined (NDEBUG)
	    partition_lookup_check (pinfo, val, op, pos, status);
#endif /* !NDEBUG */
	    if (pos >= 0)
	      {
		pruningset_add (pruned, pos);
	      }
	    return status;
	  }
	return partition_prune_range (pinfo, val, op, term, pruned);
      }

    case DB_PARTITION_LIST:
      {
	MATCH_STATUS status = MATCH_NOT_FOUND;
	int pos = -1;

	/* CBRD-28861: the partition of a row's key by a binary search */
	if (partition_list_lookup_find (pinfo, val, op, term, &pos, &status))
	  {
#if !defined (NDEBUG)
	    partition_lookup_check (pinfo, val, op, pos, status);
#endif /* !NDEBUG */
	    if (pos >= 0)
	      {
		pruningset_add (pruned, pos);
	      }
	    return status;
	  }
	return partition_prune_list (pinfo, val, op, term, pruned);
      }

    default:
      return MATCH_NOT_FOUND;
    }

  return MATCH_NOT_FOUND;
}

/*
 * partition_convert_value () - CBRD-27583: a term's value (an IN list's element) in the type pruning casts it
 *				into - the partition key's to hash it, an attribute's to evaluate a partition
 *				expression on it - by the conversion XASL generation decided for the term
 * return : the conversion's status; DOMAIN_COMPATIBLE with *result NULL where the term decided none for the value's
 *	    type: the term does not prune
 * term (in)	 : the term the value comes from; NULL: none
 * target (in)	 : the domain pruning casts into
 * value (in)	 : the value
 * holder (in/out): a value holding nothing, *result where the value converts
 * result (out)	 : the value in the target's type: value itself where it has it (no cast), or holder
 */
static TP_DOMAIN_STATUS
partition_convert_value (const PRUNING_TERM * term, const TP_DOMAIN * target, const DB_VALUE * value,
			 DB_VALUE * holder, const DB_VALUE ** result)
{
  *result = NULL;
  if (DB_IS_NULL (value) || DB_VALUE_DOMAIN_TYPE (value) == TP_DOMAIN_TYPE (target))
    {
      *result = value;
      return DOMAIN_COMPATIBLE;
    }
  if (term == NULL || term->prune == NULL || term->prune->conv == NULL
      || TP_DOMAIN_TYPE (term->prune_domain) != TP_DOMAIN_TYPE (target)
      || DB_VALUE_DOMAIN_TYPE (value) != term->prune->source)
    {
      return DOMAIN_COMPATIBLE;
    }

  const TP_DOMAIN_STATUS status = tp_value_convert (term->prune->conv, term->prune_domain, value, holder);
  if (status == DOMAIN_COMPATIBLE)
    {
      *result = holder;
    }
  return status;
}

/*
 * partition_compare_key () - CBRD-27583: a range partition's bound or a list partition's value against the
 *			      value a term prunes by, as the term's row compares its two sides (the comparison the
 *			      unpack decided, with the bound in the partition expression's place); without a term,
 *			      two values of the partition key's domain, by that domain's cmpval
 * return : the key against the value: DB_LT, DB_EQ or DB_GT, NULL first (a NULL never meets the term's comparison);
 *	    DB_UNK where they do not compare (the term does not prune)
 * pinfo (in) : pruning context
 * term (in)  : the comparison term the value comes from (partition_term_value); NULL: none
 * key (in)   : a bound, or a list partition's value: the partition key's domain
 * value (in) : the value
 */
static DB_VALUE_COMPARE_RESULT
partition_compare_key (PRUNING_CONTEXT * pinfo, const PRUNING_TERM * term, const DB_VALUE * key, const DB_VALUE * value)
{
  if (DB_IS_NULL (key) || DB_IS_NULL (value))
    {
      /* NULL first, the total order the comparison gave a NULL before */
      return DB_IS_NULL (key) ? (DB_IS_NULL (value) ? DB_EQ : DB_LT) : DB_GT;
    }
  if (term != NULL)
    {
      bool can_compare = true;
      const DB_VALUE *lhs = term->key_side == 0 ? key : value;
      const DB_VALUE *rhs = term->key_side == 0 ? value : key;
      const DB_VALUE_COMPARE_RESULT result =
	eval_compare_values_resolved (pinfo->thread_p, term->comp->compare, pinfo->vd, lhs, rhs, 1, &can_compare);
      if (!can_compare || result == DB_UNK)
	{
	  return DB_UNK;
	}
      return term->key_side == 0 ? result : result == DB_LT ? DB_GT : result == DB_GT ? DB_LT : result;
    }

  const TP_DOMAIN *domain = pinfo->partition_pred->func_regu->domain;
  if (!partition_types_agree (DB_VALUE_DOMAIN_TYPE (key), TP_DOMAIN_TYPE (domain))
      || !partition_types_agree (DB_VALUE_DOMAIN_TYPE (value), TP_DOMAIN_TYPE (domain)))
    {
      return DB_UNK;
    }
  return domain->type->cmpval (key, value, 1, 1, NULL, domain->collation_id);
}

/*
 * partition_term_value () - CBRD-27583: a comparison term's value as its row reads it - through the value regu's
 *			     own conversion, which the read of a constant or a bind here skipped - where the term's
 *			     comparison can meet a range or list partition's values with it: the partition key in its
 *			     key side's place, a string key in its collation
 * return : false: the term does not prune
 * pinfo (in)	  : pruning context
 * term (in)	  : the comparison term
 * arg (in)	  : its value's regu
 * raw (in)	  : the value read (partition_get_value_from_regu_var)
 * holder (in/out): a value holding nothing, *value where the regu converts
 * value (out)	  : the value as the row reads it
 */
static bool
partition_term_value (PRUNING_CONTEXT * pinfo, const PRUNING_TERM * term, const REGU_VARIABLE * arg,
		      const DB_VALUE * raw, DB_VALUE * holder, const DB_VALUE ** value)
{
  const REGU_VARIABLE *key = term->key_side == 0 ? term->comp->lhs : term->comp->rhs;
  const DOMAIN_COMPARE *compare = term->comp->compare;
  const TP_DOMAIN *key_domain = pinfo->partition_pred->func_regu->domain;

  *value = raw;
  if (DB_IS_NULL (raw))
    {
      /* compared by a NULL's total order (partition_compare_key), not by the term's comparison */
      return true;
    }
  if (db_value_type_is_collection (raw) || key->conv != NULL)
    {
      return false;
    }
  if (arg->conv != NULL && (arg->type == TYPE_DBVAL || arg->type == TYPE_POS_VALUE))
    {
      if (tp_value_convert (arg->conv, arg->domain, raw, holder) != DOMAIN_COMPATIBLE)
	{
	  er_clear ();
	  return false;
	}
      *value = holder;
    }

  if (compare == NULL)
    {
      /* the term's row compares by the values */
      return true;
    }
  if (!partition_types_agree ((DB_TYPE) compare->source[term->key_side], TP_DOMAIN_TYPE (key_domain))
      || !partition_types_agree (DB_VALUE_DOMAIN_TYPE (*value), (DB_TYPE) compare->source[1 - term->key_side])
      || (TP_IS_CHAR_TYPE (TP_DOMAIN_TYPE (key_domain)) && compare->collation != TP_DOMAIN_COLLATION (key_domain)))
    {
      return false;
    }
  return true;
}

/*
 * partition_prune_elements () - CBRD-27583: prune by an IN (SOME, ALL) list of values of one domain: its
 *				 elements converted into the partition key's type by the conversion XASL generation
 *				 decided, then pruned as values of the key's domain. A conversion that is not exact
 *				 changes nothing for an equality (the element is equal to no row's key); a list that
 *				 converts prunes for no other operator.
 * return : match status
 * pinfo (in)	  : pruning context
 * val (in)	  : the list
 * op (in)	  : operator to apply
 * term (in)	  : the IN term
 * pruned (in/out): pruned partitions
 */
static MATCH_STATUS
partition_prune_elements (PRUNING_CONTEXT * pinfo, const DB_VALUE * val, const PRUNING_OP op,
			  const PRUNING_TERM * term, PRUNING_BITSET * pruned)
{
  const TP_DOMAIN *key_domain = pinfo->partition_pred->func_regu->domain;
  DB_COLLECTION *values, *converted_values;
  DB_VALUE converted_val;
  MATCH_STATUS status = MATCH_NOT_FOUND;
  int size;

  if (term->prune == NULL || TP_DOMAIN_TYPE (term->prune_domain) != TP_DOMAIN_TYPE (key_domain)
      || !db_value_type_is_collection (val) || (term->prune->conv != NULL && op != PO_IN && op != PO_EQ))
    {
      return MATCH_NOT_FOUND;
    }
  if (term->prune->conv == NULL)
    {
      /* elements of the key's type */
      return partition_prune_db_val (pinfo, val, op, NULL, pruned);
    }

  values = db_get_set (val);
  size = db_set_size (values);
  if (size < 0)
    {
      return MATCH_NOT_FOUND;
    }
  converted_values = db_col_create (DB_TYPE_SEQUENCE, size, NULL);
  if (converted_values == NULL)
    {
      pinfo->error_code = ER_FAILED;
      return MATCH_NOT_FOUND;
    }
  db_make_sequence (&converted_val, converted_values);

  for (int i = 0; i < size; i++)
    {
      DB_VALUE element, holder;
      const DB_VALUE *key = NULL;
      int error;

      db_make_null (&holder);
      if (db_set_get (values, i, &element) != NO_ERROR)
	{
	  goto end;
	}
      if (partition_convert_value (term, key_domain, &element, &holder, &key) != DOMAIN_COMPATIBLE || key == NULL)
	{
	  /* an element that does not convert, or not of the list's type: the term does not prune */
	  er_clear ();
	  pr_clear_value (&element);
	  pr_clear_value (&holder);
	  goto end;
	}
      error = db_col_put (converted_values, i, (DB_VALUE *) key);
      pr_clear_value (&element);
      pr_clear_value (&holder);
      if (error != NO_ERROR)
	{
	  pinfo->error_code = error;
	  goto end;
	}
    }

  status = partition_prune_db_val (pinfo, &converted_val, op, NULL, pruned);

end:
  pr_clear_value (&converted_val);
  return status;
}

/*
 * partition_prune () - perform pruning on the specified partitions list
 * return : match status
 * pinfo (in)	  : pruning context
 * val (in)	  : the value to which the partition expression is compared
 * op (in)	  : operator to apply
 * term (in)	  : the term arg is a side of; NULL: arg's value has the partition key's domain
 * pruned (in/out): pruned partitions
 */
static MATCH_STATUS
partition_prune (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * arg, const PRUNING_OP op, const PRUNING_TERM * term,
		 PRUNING_BITSET * pruned)
{
  MATCH_STATUS status = MATCH_NOT_FOUND;
  DB_VALUE val, holder;
  const DB_VALUE *value = NULL;
  bool is_value = false;

  if (arg == NULL && op != PO_IS_NULL)
    {
      return MATCH_NOT_FOUND;
    }

  if (op == PO_IS_NULL)
    {
      db_make_null (&val);
      is_value = true;
      /* no comparison: the partitions that hold NULL */
      term = NULL;
    }
  else if (partition_get_value_from_regu_var (pinfo, arg, &val, &is_value) != NO_ERROR)
    {
      /* pruning failed */
      pinfo->error_code = ER_FAILED;
      return MATCH_NOT_FOUND;
    }

  if (!is_value)
    {
      /* cannot perform pruning */
      return MATCH_NOT_FOUND;
    }

  db_make_null (&holder);
  if (term != NULL && term->comp == NULL)
    {
      status = partition_prune_elements (pinfo, &val, op, term, pruned);
    }
  else if (term != NULL && pinfo->partition_type != DB_PARTITION_HASH)
    {
      if (partition_term_value (pinfo, term, arg, &val, &holder, &value))
	{
	  status = partition_prune_db_val (pinfo, value, op, term, pruned);
	}
    }
  else
    {
      status = partition_prune_db_val (pinfo, &val, op, term, pruned);
    }

  pr_clear_value (&holder);
  pr_clear_value (&val);

  return status;
}

/*
 * partition_get_value_from_regu_var () - get a DB_VALUE from a REGU_VARIABLE
 * return : error code or NO_ERROR
 * pinfo (in)	    : pruning context
 * regu (in)	    : regu variable
 * value_p (in/out) : holder for the value of regu
 * is_value (in/out): true if the conversion was successful
 */
static int
partition_get_value_from_regu_var (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * regu, DB_VALUE * value_p,
				   bool * is_value)
{
  /* we cannot use fetch_peek_dbval here because we're not inside a scan yet. */
  if (regu == NULL)
    {
      assert (false);
      goto error;
    }

  switch (regu->type)
    {
    case TYPE_DBVAL:
      if (pr_clone_value (&regu->value.dbval, value_p) != NO_ERROR)
	{
	  goto error;
	}
      *is_value = true;
      break;

    case TYPE_POS_VALUE:
      {
	const DB_VALUE *arg_val = pinfo->vd->dbval_ptr + regu->value.val_pos;
	if (pr_clone_value (arg_val, value_p) != NO_ERROR)
	  {
	    goto error;
	  }
	*is_value = true;
	break;
      }

    case TYPE_FUNC:
      {
	if (regu->value.funcp->ftype == F_MIDXKEY)
	  {
	    if (partition_get_value_from_key (pinfo, regu, value_p, is_value) != NO_ERROR)
	      {
		goto error;
	      }
	  }
	else if (regu->value.funcp->ftype == F_ELT || regu->value.funcp->ftype == F_INSERT_SUBSTRING)
	  {
	    /* 
	     * Exceptionally use partition_get_value_from_inarith for these specific functions
	     * as they can be evaluated in the same way as arithmetic operations.
	     * Other TYPE_FUNC types are not handled here.
	     */
	    if (partition_get_value_from_inarith (pinfo, regu, value_p, is_value) != NO_ERROR)
	      {
		goto error;
	      }
	  }
	else
	  {
	    *is_value = false;
	    db_make_null (value_p);
	    return NO_ERROR;
	  }
	break;
      }

    case TYPE_CONSTANT:
      /* the outer row's value of a join term: set only while an inner prunes per outer row (CBRD-27866) */
      if (!pinfo->use_join_values || regu->value.dbvalptr == NULL
	  || partition_is_unread_join_value (pinfo, regu->value.dbvalptr))
	{
	  db_make_null (value_p);
	  *is_value = false;
	  return NO_ERROR;
	}
      if (pr_clone_value (regu->value.dbvalptr, value_p) != NO_ERROR)
	{
	  goto error;
	}
      *is_value = true;
      break;

    case TYPE_INARITH:
      /* We can't evaluate the general form of TYPE_INARITH but we can handle "pseudo constants" (SYS_DATE, SYS_TIME,
       * etc) and the CAST operator applied to constants. Eventually, it would be great if we could evaluate all pseudo
       * constant here (like cast ('1' as int) + 1) */
      if (partition_get_value_from_inarith (pinfo, regu, value_p, is_value) != NO_ERROR)
	{
	  goto error;
	}
      break;

    default:
      db_make_null (value_p);
      *is_value = false;
      return NO_ERROR;
    }

  return NO_ERROR;

error:
  db_make_null (value_p);
  *is_value = false;

  return ER_FAILED;
}

/*
 * partition_is_unread_join_value () - whether a join value is one the outer row has not set yet
 * return : true if the value belongs to the scan pruned per outer row or to a scan after it
 * pinfo (in) : pruning context
 * val (in)   : the value a TYPE_CONSTANT points to
 *
 * Note: the range terms of an index scan (where_range) carry the conjuncts after them, so a term may compare the
 *	 partition key with a column of a scan that runs after the pruned one; its value is still NULL or that of the
 *	 previous outer row, and it must not prune (CBRD-27866).
 */
static bool
partition_is_unread_join_value (const PRUNING_CONTEXT * pinfo, const DB_VALUE * val)
{
  const XASL_NODE *scan;
  QPROC_DB_VALUE_LIST valp;

  for (scan = pinfo->row_xasl; scan != NULL; scan = scan->scan_ptr)
    {
      for (valp = (scan->val_list != NULL) ? scan->val_list->valp : NULL; valp != NULL; valp = valp->next)
	{
	  if (valp->val == val)
	    {
	      return true;
	    }
	}
    }

  return false;
}

/*
 * partition_is_reguvar_const () - test if a regu_variable is a constant
 * return : true if constant, false otherwise
 * pinfo (in) : pruning context
 * regu_var (in) :
 */
static bool
partition_is_reguvar_const (const PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * regu_var)
{
  REGU_VARIABLE_LIST op;

  if (regu_var == NULL)
    {
      return false;
    }
  switch (regu_var->type)
    {
    case TYPE_DBVAL:
    case TYPE_POS_VALUE:
    case TYPE_REGUVAL_LIST:
      return true;
    case TYPE_INARITH:
    case TYPE_OUTARITH:
      {
	ARITH_TYPE *arithptr = regu_var->value.arithptr;
	if (partition_is_volatile_opcode (arithptr->opcode))
	  {
	    /* a new value at each evaluation: pruning would compute it once, but each row compares with its own */
	    return false;
	  }
	if (arithptr->leftptr != NULL && !partition_is_reguvar_const (pinfo, arithptr->leftptr))
	  {
	    return false;
	  }
	if (arithptr->rightptr != NULL && !partition_is_reguvar_const (pinfo, arithptr->rightptr))
	  {
	    return false;
	  }

	if (arithptr->thirdptr != NULL && !partition_is_reguvar_const (pinfo, arithptr->thirdptr))
	  {
	    return false;
	  }
	/* the condition of a CASE, an IF or a DECODE, and the predicate a T_PREDICATE takes for a value (c0 = (c1 > 1)),
	 * is an operand too: one that reads a column cannot be computed before the scan reads a row (CBRD-28561) */
	if (arithptr->pred != NULL && !partition_is_pred_const (pinfo, arithptr->pred))
	  {
	    return false;
	  }
	/* either all arguments are constants of this is an expression with no arguments */
	return true;
      }
    case TYPE_FUNC:
      {
	op = regu_var->value.funcp->operand;
	while (op != NULL)
	  {
	    if (!partition_is_reguvar_const (pinfo, &op->value))
	      {
		return false;
	      }
	    op = op->next;
	  }
	return true;
      }
    case TYPE_ATTR_ID:
      {
	/* TYPE_ATTR_ID normally represents a non-constant.
	 * As an exception, in partition.c, partition_set_cache_dbvalp_for_attribute
	 * can cache a db_value in cache_dbvalp for TYPE_ATTR_ID.
	 * This cached value is used specifically for partition pruning purposes. */
	if (regu_var->value.attr_descr.cache_dbvalp == NULL)
	  {
	    return false;
	  }
	/* pruned per outer row, a column of the inner on the value side of a term still caches the value the scan
	 * read for the previous outer row: only the partition expression's own cached value is a constant
	 * (CBRD-27866) */
	if (pinfo->use_join_values && !pinfo->key_value_cached)
	  {
	    return false;
	  }
	return true;
      }
    default:
      return false;
    }
}

/*
 * partition_is_volatile_opcode () - test if an operator takes a new value at each evaluation whatever its operands
 * return : true for a random number, a generated identifier, an assignment to a variable or a serial's next value
 * opcode (in) : operator
 *
 * Note: fetch_opcode_caches () also counts serials, variables and statistics. A variable read (@v), a serial's current
 *	 value and a statistic keep their value for the scan when the statement does not change them, so pruning keeps
 *	 taking them for constants as before. An assignment (@v := @v + 1) and a serial's next value are set by the
 *	 statement itself at each evaluation, like a random number (CBRD-28561).
 */
static bool
partition_is_volatile_opcode (OPERATOR_TYPE opcode)
{
  switch (opcode)
    {
    case T_RAND:
    case T_RANDOM:
    case T_DRAND:
    case T_DRANDOM:
    case T_SYS_GUID:
    case T_UUID:
    case T_DEFINE_VARIABLE:
    case T_NEXT_VALUE:
      return true;
    default:
      return false;
    }
}

/*
 * partition_is_pred_const () - test if a predicate reads only constants: the condition of a CASE, an IF or a
 *				DECODE, or the predicate of a T_PREDICATE, that partition_is_reguvar_const () takes for
 *				a value
 * return : true if every operand of the predicate is a constant, false otherwise
 * pinfo (in) : pruning context
 * pr (in) : predicate
 */
static bool
partition_is_pred_const (const PRUNING_CONTEXT * pinfo, const PRED_EXPR * pr)
{
  const EVAL_TERM *et;

  /* an AND or OR chain leans right: follow its right side in this loop, as eval_pred () does, and recurse only into
   * the left side, so that a long condition does not take a stack frame for each of its terms */
  while (pr != NULL && pr->type == T_PRED)
    {
      if (!partition_is_pred_const (pinfo, pr->pe.m_pred.lhs))
	{
	  return false;
	}
      pr = pr->pe.m_pred.rhs;
    }

  if (pr == NULL)
    {
      return false;
    }

  switch (pr->type)
    {
    case T_NOT_TERM:
      return partition_is_pred_const (pinfo, pr->pe.m_not_term);

    case T_EVAL_TERM:
      et = &pr->pe.m_eval_term;
      /* an operand a term does not have (the right side of IS NULL, a LIKE without ESCAPE) reads nothing */
      switch (et->et_type)
	{
	case T_COMP_EVAL_TERM:
	  return ((et->et.et_comp.lhs == NULL || partition_is_reguvar_const (pinfo, et->et.et_comp.lhs))
		  && (et->et.et_comp.rhs == NULL || partition_is_reguvar_const (pinfo, et->et.et_comp.rhs)));
	case T_ALSM_EVAL_TERM:
	  return ((et->et.et_alsm.elem == NULL || partition_is_reguvar_const (pinfo, et->et.et_alsm.elem))
		  && (et->et.et_alsm.elemset == NULL || partition_is_reguvar_const (pinfo, et->et.et_alsm.elemset)));
	case T_LIKE_EVAL_TERM:
	  return ((et->et.et_like.src == NULL || partition_is_reguvar_const (pinfo, et->et.et_like.src))
		  && (et->et.et_like.pattern == NULL || partition_is_reguvar_const (pinfo, et->et.et_like.pattern))
		  && (et->et.et_like.esc_char == NULL || partition_is_reguvar_const (pinfo, et->et.et_like.esc_char)));
	case T_RLIKE_EVAL_TERM:
	  return ((et->et.et_rlike.src == NULL || partition_is_reguvar_const (pinfo, et->et.et_rlike.src))
		  && (et->et.et_rlike.pattern == NULL || partition_is_reguvar_const (pinfo, et->et.et_rlike.pattern))
		  && (et->et.et_rlike.case_sensitive == NULL
		      || partition_is_reguvar_const (pinfo, et->et.et_rlike.case_sensitive)));
	default:
	  return false;
	}

    default:
      return false;
    }
}

/*
 * partition_get_value_from_key () - get a value from an index key
 * return : error code or NO_ERROR
 * pinfo (in)		: pruning context
 * key (in)		: index key
 * attr_key (in/out)	: the requested value
 * is_present (in/out)	: set to true if the value was successfully fetched
 */
static int
partition_get_value_from_key (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * key, DB_VALUE * attr_key,
			      bool * is_present)
{
  int error = NO_ERROR;
  assert (attr_key != NULL);

  switch (key->type)
    {
    case TYPE_DBVAL:
      error = pr_clone_value (&key->value.dbval, attr_key);

      *is_present = true;
      break;

    case TYPE_POS_VALUE:
      {
	/* use val_pos for host variable references */
	const DB_VALUE *val = pinfo->vd->dbval_ptr + key->value.val_pos;
	error = pr_clone_value (val, attr_key);

	*is_present = true;
	break;
      }

    case TYPE_FUNC:
      {
	/* this is a F_MIDXKEY function and the value we're interested in is in the operands */
	REGU_VARIABLE_LIST regu_list = NULL;
	int i;

	if (key->value.funcp->ftype != F_MIDXKEY)
	  {
	    assert (false);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	    return ER_FAILED;
	  }

	/* loop through arguments of the function and get the MIDX_KEY */
	regu_list = key->value.funcp->operand;
	for (i = 0; i < pinfo->attr_position; i++)
	  {
	    if (regu_list == NULL)
	      {
		/* partition key not referenced in range */
		break;
	      }
	    regu_list = regu_list->next;
	  }

	if (regu_list == NULL)
	  {
	    db_make_null (attr_key);
	    error = NO_ERROR;

	    *is_present = false;
	  }
	else
	  {
	    error = partition_get_value_from_key (pinfo, &regu_list->value, attr_key, is_present);
	  }
	break;
      }

    case TYPE_INARITH:
      error = partition_get_value_from_regu_var (pinfo, key, attr_key, is_present);
      break;

    case TYPE_CONSTANT:
      /* TYPE_CONSTANT comes from an index join. When the scan is opened nothing has been scanned yet and this value
       * is not set, so it is used only while the inner prunes per outer row (CBRD-27866) */
      if (pinfo->use_join_values && key->value.dbvalptr != NULL
	  && !partition_is_unread_join_value (pinfo, key->value.dbvalptr))
	{
	  error = pr_clone_value (key->value.dbvalptr, attr_key);
	  *is_present = (error == NO_ERROR);
	  break;
	}
      db_make_null (attr_key);
      error = NO_ERROR;
      *is_present = false;
      break;

    default:
      assert (false);

      db_make_null (attr_key);

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      error = ER_FAILED;

      *is_present = false;
      break;
    }

  return error;
}

/*
 * partition_get_value_from_inarith () - get a value from a reguvariable of type TYPE_INARITH, TYPE_FUNC (pseudo constants)
 * return : error code or NO_ERROR
 * pinfo (in)		: pruning context
 * src (in)		: source reguvariable
 * value_p (in/out)	: the requested value
 * is_value (in/out)	: set to true if the value was successfully fetched
 *
 * Note: This function is primarily used for TYPE_INARITH operations.
 *       Additionally, it handles F_ELT and F_INSERT_SUBSTRING functions since they
 *       can be evaluated in the same way as arithmetic operations.
 *       Other TYPE_FUNC types are not handled here.
 */
static int
partition_get_value_from_inarith (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * src, DB_VALUE * value_p,
				  bool * is_value)
{
  int error = NO_ERROR;
  DB_VALUE *peek_val = NULL;

  assert_release (src != NULL);
  assert_release (value_p != NULL);
  assert_release (src->type == TYPE_INARITH || src->type == TYPE_FUNC);

  *is_value = false;
  db_make_null (value_p);

  if (!partition_is_reguvar_const (pinfo, src))
    {
      return NO_ERROR;
    }

  error = fetch_peek_dbval (pinfo->thread_p, (REGU_VARIABLE *) src, pinfo->vd, NULL, NULL, NULL, &peek_val);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* peek_val will be cleared when scanning is performed on this REGU_VAR */
  error = pr_clone_value (peek_val, value_p);
  if (error != NO_ERROR)
    {
      return error;
    }

  *is_value = true;

  return NO_ERROR;
}

/*
 * partition_comparison_term () - CBRD-27583: a comparison term as the term a value to prune by comes from, with
 *				  the partition expression (the attribute a partition expression is evaluated on) on
 *				  side key_side: the conversion of the value XASL generation decided for its other side
 * return : term
 * comp (in)	: the comparison term
 * key_side (in): 0 lhs, 1 rhs
 * term (out)	: the term
 */
static const PRUNING_TERM *
partition_comparison_term (const COMP_EVAL_TERM * comp, int key_side, PRUNING_TERM * term)
{
  const bool decided = comp->prune_domain != NULL && comp->prune_side == 1 - key_side;

  term->comp = comp;
  term->key_side = key_side;
  term->prune_domain = decided ? comp->prune_domain : NULL;
  term->prune = decided ? comp->prune : NULL;
  return term;
}

/*
 * partition_match_pred_expr () - get partitions matching a predicate
 *				  expression
 * return : match status
 * pinfo (in)	  : pruning context
 * pr (in)	  : predicate expression
 * pruned (in/out): pruned partitions
 */
static MATCH_STATUS
partition_match_pred_expr (PRUNING_CONTEXT * pinfo, const PRED_EXPR * pr, PRUNING_BITSET * pruned)
{
  MATCH_STATUS status = MATCH_NOT_FOUND;
  REGU_VARIABLE *part_expr = pinfo->partition_pred->func_regu;

  if (pr == NULL)
    {
      assert (false);
      return MATCH_NOT_FOUND;
    }

  switch (pr->type)
    {
    case T_PRED:
      {
	/* T_PRED contains conjunctions and disjunctions of PRED_EXPR. Get partitions matching the left PRED_EXPR and
	 * partitions matching the right PRED_EXPR and merge or intersect the lists */
	PRUNING_BITSET left_set, right_set;
	MATCH_STATUS lstatus, rstatus;
	BOOL_OP op = pr->pe.m_pred.bool_op;

	if (op != B_AND && op != B_OR)
	  {
	    /* only know how to handle AND/OR predicates */
	    status = MATCH_NOT_FOUND;
	    break;
	  }

	pruningset_init (&left_set, PARTITIONS_COUNT (pinfo));
	pruningset_init (&right_set, PARTITIONS_COUNT (pinfo));

	lstatus = partition_match_pred_expr (pinfo, pr->pe.m_pred.lhs, &left_set);
	rstatus = partition_match_pred_expr (pinfo, pr->pe.m_pred.rhs, &right_set);

	if (op == B_AND)
	  {
	    /* do intersection between left and right */
	    if (lstatus == MATCH_NOT_FOUND)
	      {
		/* pr->pe.m_pred.lhs does not refer part_expr so return right */
		pruningset_copy (pruned, &right_set);
		status = rstatus;
	      }
	    else if (rstatus == MATCH_NOT_FOUND)
	      {
		/* pr->pe.m_pred.rhs does not refer part_expr so return right */
		pruningset_copy (pruned, &left_set);
		status = lstatus;
	      }
	    else
	      {
		status = MATCH_OK;
		pruningset_intersect (&left_set, &right_set);
		pruningset_copy (pruned, &left_set);
	      }
	  }
	else
	  {
	    /* this is the OR operator so union the two sets */
	    if (lstatus == MATCH_NOT_FOUND || rstatus == MATCH_NOT_FOUND)
	      {
		status = MATCH_NOT_FOUND;
	      }
	    else
	      {
		pruningset_union (&left_set, &right_set);
		pruningset_copy (pruned, &left_set);

		status = MATCH_OK;
	      }
	  }
	break;
      }

    case T_EVAL_TERM:
      switch (pr->pe.m_eval_term.et_type)
	{
	case T_COMP_EVAL_TERM:
	  {
	    /* see if part_expr matches right or left */
	    REGU_VARIABLE *left, *right;
	    PRUNING_OP op;
	    const COMP_EVAL_TERM *comp = &pr->pe.m_eval_term.et.et_comp;
	    PRUNING_TERM term;

	    left = comp->lhs;
	    right = comp->rhs;
	    op = partition_rel_op_to_pruning_op (comp->rel_op);

	    status = MATCH_NOT_FOUND;
	    if (partition_do_regu_variables_match (pinfo, left, part_expr))
	      {
		status = partition_prune (pinfo, right, op, partition_comparison_term (comp, 0, &term), pruned);
	      }
	    else if (partition_do_regu_variables_match (pinfo, right, part_expr))
	      {
		/* the key is on the right: "value op key" is "key commuted op value" */
		status = partition_prune (pinfo, left, partition_commute_pruning_op (op),
					  partition_comparison_term (comp, 1, &term), pruned);
	      }
	    else if (partition_supports_pruning_op_for_function (op, part_expr))
	      {
		if (partition_do_regu_variables_contain (pinfo, left, part_expr))
		  {
		    status = partition_prune_for_function (pinfo, left, right, part_expr, op,
							   partition_comparison_term (comp, 0, &term), pruned);
		  }
		else if (partition_do_regu_variables_contain (pinfo, right, part_expr))
		  {
		    status =
		      partition_prune_for_function (pinfo, right, left, part_expr, partition_commute_pruning_op (op),
						    partition_comparison_term (comp, 1, &term), pruned);
		  }
	      }
	    break;
	  }

	case T_ALSM_EVAL_TERM:
	  {
	    REGU_VARIABLE *regu, *list;
	    PRUNING_OP op;
	    const ALSM_EVAL_TERM *alsm = &pr->pe.m_eval_term.et.et_alsm;
	    const PRUNING_TERM term = { NULL, 0, alsm->prune_domain, alsm->prune };

	    regu = pr->pe.m_eval_term.et.et_alsm.elem;
	    list = pr->pe.m_eval_term.et.et_alsm.elemset;
	    op = partition_rel_op_to_pruning_op (pr->pe.m_eval_term.et.et_alsm.rel_op);
	    /* adjust rel_op based on the QL_FLAG of the alsm eval node */
	    if (pr->pe.m_eval_term.et.et_alsm.eq_flag == F_SOME)
	      {
		if (op == PO_EQ)
		  {
		    op = PO_IN;
		  }
		else if (op == PO_NE)
		  {
		    /* key <> SOME {set} is false only for a key equal to every element of the set, so it cannot leave out
		     * a partition that holds another value. It is not NOT IN (key <> ALL {set}), which the pruning of
		     * PO_NOT_IN stands for: a LIST partition sharing a value with the set was left out with the rows of
		     * its other values (CBRD-27796) */
		    status = MATCH_NOT_FOUND;
		    break;
		  }
	      }
	    if (partition_do_regu_variables_match (pinfo, regu, part_expr))
	      {
		status = partition_prune (pinfo, list, op, &term, pruned);
	      }
	    else if (partition_supports_pruning_op_for_function (op, part_expr))
	      {
		if (partition_do_regu_variables_contain (pinfo, regu, part_expr))
		  {
		    status = partition_prune_for_function (pinfo, regu, list, part_expr, op, &term, pruned);
		  }
	      }
	  }
	  break;

	case T_LIKE_EVAL_TERM:
	case T_RLIKE_EVAL_TERM:
	  /* Don't know how to work with LIKE/RLIKE expressions yet. There are some cases in which we can deduce a
	   * range from the like pattern. */
	  status = MATCH_NOT_FOUND;
	  break;
	}
      break;

    case T_NOT_TERM:
      status = MATCH_NOT_FOUND;
      break;
    }

  return status;
}

/*
 * partition_prune_for_function () - perform pruning on the specified partitions list based on partition key expression
 * return : match status
 * pinfo (in)	  : pruning context
 * left (in)	  : left operand
 * right (in)	  : right operand
 * part_expr (in) : partition key expression
 * op (in)	  : pruning operator
 * term (in)	  : the term right is a side of, whose conversion of right's value into left's domain it evaluates the
 *		    partition key expression on
 * pruned (in/out): pruned partitions
 */
static MATCH_STATUS
partition_prune_for_function (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * left, const REGU_VARIABLE * right,
			      REGU_VARIABLE * part_expr, PRUNING_OP op, const PRUNING_TERM * term,
			      PRUNING_BITSET * pruned)
{
  MATCH_STATUS status = MATCH_NOT_FOUND;
  DB_VALUE val, casted_val;
  DB_COLLECTION *collection = NULL;
  DB_COLLECTION *new_collection = NULL;
  DB_VALUE old_collection_val, new_collection_val, part_key_val;
  TP_DOMAIN_STATUS dom_status;
  const DB_VALUE *attribute_value = NULL;
  bool is_value;

  if (right == NULL)
    {
      status = partition_prune (pinfo, right, op, NULL, pruned);
      return status;
    }

  db_make_null (&val);
  db_make_null (&casted_val);
  db_make_null (&part_key_val);
  db_make_null (&old_collection_val);
  db_make_null (&new_collection_val);

  /* no value: the term does not prune, as a join term whose outer value is not set yet (CBRD-27866) */
  if (partition_get_value_from_regu_var (pinfo, right, &val, &is_value) != NO_ERROR)
    {
      /* the value failed to evaluate (a CAST that overflows): the statement fails as when the key is a column */
      pinfo->error_code = ER_FAILED;
    }
  else if (is_value)
    {
      if (pinfo->partition_type == DB_PARTITION_RANGE)
	{
	  /* if the precision of the partition key is smaller than the precision of the constant value,
	   * or if the partition key expression does not guarantee monotonicity, some partitions may not be selected.
	   * therefore, when the partition key is an expression, add an equality condition to the comparison for pruning. */
	  op = (op == PO_GT) ? PO_GE : (op == PO_LT) ? PO_LE : op;
	}

      if (db_value_type_is_collection (&val))
	{
	  DB_TYPE domain_type = DB_VALUE_DOMAIN_TYPE (&val);
	  collection = db_get_collection (&val);
	  int size = db_col_size (collection);
	  if (size <= 0)
	    {
	      pinfo->error_code = ER_FAILED;
	      goto cleanup;
	    }

	  new_collection = db_col_create (domain_type, size, NULL);
	  if (new_collection == NULL)
	    {
	      pinfo->error_code = ER_FAILED;
	      goto cleanup;
	    }
	  /* new_collection_val owns it from here: every goto cleanup frees it */
	  db_make_collection (&new_collection_val, new_collection);

	  for (int i = 0; i < size; i++)
	    {
	      pr_clear_value (&part_key_val);
	      pr_clear_value (&old_collection_val);
	      pr_clear_value (&casted_val);

	      if (db_col_get (collection, i, &old_collection_val) != NO_ERROR)
		{
		  pinfo->error_code = ER_FAILED;
		  goto cleanup;
		}

	      if (db_value_is_null (&old_collection_val))
		{
		  if (db_col_put (new_collection, i, &old_collection_val) != NO_ERROR)
		    {
		      pinfo->error_code = ER_FAILED;
		      goto cleanup;
		    }
		  continue;
		}

	      dom_status =
		partition_convert_value (term, left->domain, &old_collection_val, &casted_val, &attribute_value);
	      if (dom_status != DOMAIN_COMPATIBLE)
		{
		  if (dom_status == DOMAIN_ERROR)
		    {
		      pinfo->error_code = ER_FAILED;
		    }
		  else
		    {
		      /* the expression has no value for one the attribute's type does not hold (70000 of a SMALLINT):
		       * the term does not prune */
		      er_clear ();
		    }
		  goto cleanup;
		}
	      if (attribute_value == NULL)
		{
		  /* no conversion decided for the element's type: the term does not prune */
		  goto cleanup;
		}
	      partition_set_cache_dbvalp_for_attribute (part_expr, (DB_VALUE *) attribute_value);
	      pinfo->key_value_cached = true;

	      if (partition_get_value_from_regu_var (pinfo, part_expr, &part_key_val, &is_value) == NO_ERROR)
		{
		  if (is_value)
		    {
		      if (db_col_put (new_collection, i, &part_key_val) != NO_ERROR)
			{
			  pinfo->error_code = ER_FAILED;
			  goto cleanup;
			}
		    }
		  else
		    {
		      pinfo->error_code = ER_FAILED;
		      goto cleanup;
		    }
		}
	      else if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
		{
		  pinfo->error_code = ER_FAILED;
		  goto cleanup;
		}
	    }

	  /* values of the partition expression: the partition key's domain */
	  status = partition_prune_db_val (pinfo, &new_collection_val, op, NULL, pruned);
	}
      else
	{
	  dom_status = partition_convert_value (term, left->domain, &val, &casted_val, &attribute_value);
	  if (dom_status != DOMAIN_COMPATIBLE)
	    {
	      if (dom_status == DOMAIN_ERROR)
		{
		  pinfo->error_code = ER_FAILED;
		}
	      else
		{
		  /* the expression has no value for one the attribute's type does not hold (70000 of a SMALLINT): the
		   * term does not prune */
		  er_clear ();
		}
	      goto cleanup;
	    }
	  if (attribute_value == NULL)
	    {
	      /* no conversion decided for the value's type: the term does not prune */
	      goto cleanup;
	    }
	  partition_set_cache_dbvalp_for_attribute (part_expr, (DB_VALUE *) attribute_value);
	  pinfo->key_value_cached = true;

	  /* the partition expression's value: the partition key's domain */
	  status = partition_prune (pinfo, part_expr, op, NULL, pruned);
	}
    }

cleanup:
  if (pinfo->error_code != NO_ERROR)
    {
      status = MATCH_NOT_FOUND;
    }

  partition_set_cache_dbvalp_for_attribute (part_expr, NULL);
  pinfo->key_value_cached = false;
  pr_clear_value (&old_collection_val);
  pr_clear_value (&new_collection_val);
  pr_clear_value (&part_key_val);
  pr_clear_value (&casted_val);
  pr_clear_value (&val);

  return status;
}

/*
 * partition_supports_pruning_op_for_function () - check if the specified pruning operator is supported for the
 *						     specified partition key expression
 * return : true if supported, false otherwise
 * op (in)	  : pruning operator
 * part_expr (in) : partition key expression
 */
static bool
partition_supports_pruning_op_for_function (const PRUNING_OP op, const REGU_VARIABLE * part_expr)
{
  if (part_expr->type != TYPE_INARITH)
    {
      return false;
    }

  switch (part_expr->value.arithptr->opcode)
    {
      /* although partition key expressions allow various functions and types,
       * partition pruning is restricted to functions returning integer types */
    case T_YEAR:
    case T_TODAYS:
    case T_UNIX_TIMESTAMP:
      return true;

    case T_ADD:
    case T_SUB:
    case T_MUL:
    case T_DIV:
    case T_ABS:
    case T_CEIL:
    case T_DATEDIFF:
    case T_DAY:
    case T_DAYOFWEEK:
    case T_DAYOFYEAR:
    case T_EXTRACT:
    case T_FLOOR:
    case T_HOUR:
    case T_SECOND:
    case T_MINUTE:
    case T_MOD:
    case T_MONTH:
    case T_QUARTER:
    case T_TIMETOSEC:
    case T_WEEKDAY:
      if (op != PO_LT && op != PO_LE && op != PO_GT && op != PO_GE)
	{
	  return true;
	}
      break;

    default:
      break;
    }

  return false;
}

/*
 * partition_do_regu_variables_contain () - check if the left regu variable contains the right regu variable
 * return : true if the left regu variable contains the right regu variable, false otherwise
 * pinfo (in) : pruning context
 * left (in)  : left regu variable, must be TYPE_ATTR_ID
 * right (in) : right regu variable
 */
static bool
partition_do_regu_variables_contain (PRUNING_CONTEXT * pinfo, const REGU_VARIABLE * left, const REGU_VARIABLE * right)
{
  if (left == NULL || right == NULL)
    {
      return false;
    }

  if (left->type != TYPE_ATTR_ID)
    {
      return false;
    }

  switch (right->type)
    {
    case TYPE_ATTR_ID:
      if (left->value.attr_descr.id == right->value.attr_descr.id)
	{
	  return true;
	}
      else
	{
	  return false;
	}
    case TYPE_INARITH:
      if (right->value.arithptr->leftptr != NULL)
	{
	  if (partition_do_regu_variables_contain (pinfo, left, right->value.arithptr->leftptr))
	    {
	      return true;
	    }
	}
      if (right->value.arithptr->rightptr != NULL)
	{
	  if (partition_do_regu_variables_contain (pinfo, left, right->value.arithptr->rightptr))
	    {
	      return true;
	    }
	}
      if (right->value.arithptr->thirdptr != NULL)
	{
	  if (partition_do_regu_variables_contain (pinfo, left, right->value.arithptr->thirdptr))
	    {
	      return true;
	    }
	}
      return false;

    case TYPE_FUNC:
      if (right->value.funcp->operand != NULL)
	{
	  REGU_VARIABLE_LIST op = right->value.funcp->operand;

	  while (op != NULL)
	    {
	      if (partition_do_regu_variables_contain (pinfo, left, &op->value))
		{
		  return true;
		}
	      op = op->next;
	    }
	}
      return false;

    default:
      return false;
    }
}

/*
 * partition_match_key_range () - perform pruning using a key_range
 * return : pruned list
 * pinfo (in)	   : pruning context
 * partitions (in) : partitions to prune
 * key_range (in)  : key range
 * status (in/out) : pruning status
 */
static MATCH_STATUS
partition_match_key_range (PRUNING_CONTEXT * pinfo, const KEY_RANGE * key_range, PRUNING_BITSET * pruned)
{
  PRUNING_OP lop = PO_INVALID, rop = PO_INVALID;
  MATCH_STATUS lstatus, rstatus;
  PRUNING_BITSET left, right;

  switch (key_range->range)
    {
    case NA_NA:
      /* v1 and v2 are N/A, so that no range is defined */
      return MATCH_NOT_FOUND;

    case GE_LE:
      /* v1 <= key <= v2 */
      lop = PO_GE;
      rop = PO_LE;
      break;

    case GE_LT:
      /* v1 <= key < v2 */
      lop = PO_GE;
      rop = PO_LT;
      break;

    case GT_LE:
      /* v1 < key <= v2 */
      lop = PO_GT;
      rop = PO_LE;
      break;

    case GT_LT:
      /* v1 < key < v2 */
      lop = PO_GT;
      rop = PO_LT;
      break;

    case GE_INF:
      /* v1 <= key (<= the end) */
      lop = PO_GE;
      rop = PO_INVALID;
      break;

    case GT_INF:
      /* v1 < key (<= the end) */
      lop = PO_GT;
      rop = PO_INVALID;
      break;

    case INF_LE:
      /* (the beginning <=) key <= v2 */
      lop = PO_INVALID;
      rop = PO_LE;
      break;

    case INF_LT:
      /* (the beginning <=) key < v2 */
      lop = PO_INVALID;
      rop = PO_LT;
      break;

    case INF_INF:
      /* the beginning <= key <= the end */
      lop = PO_INVALID;
      rop = PO_INVALID;
      break;

    case EQ_NA:
      /* key = v1, v2 is N/A */
      lop = PO_EQ;
      rop = PO_INVALID;
      break;

    case LE_GE:
    case LE_GT:
    case LT_GE:
    case LT_GT:
    case NEQ_NA:
      lop = PO_INVALID;
      rop = PO_INVALID;
      break;
    }

  pruningset_init (&left, PARTITIONS_COUNT (pinfo));
  pruningset_init (&right, PARTITIONS_COUNT (pinfo));

  /* prune left */
  if (lop == PO_INVALID)
    {
      lstatus = MATCH_NOT_FOUND;
    }
  else
    {
      lstatus = partition_prune (pinfo, key_range->key1, lop, NULL, &left);
      if (pinfo->error_code != NO_ERROR)
	{
	  return MATCH_NOT_FOUND;
	}
    }

  /* prune right */
  if (rop == PO_INVALID)
    {
      rstatus = MATCH_NOT_FOUND;
    }
  else
    {
      rstatus = partition_prune (pinfo, key_range->key2, rop, NULL, &right);
      if (pinfo->error_code != NO_ERROR)
	{
	  return MATCH_NOT_FOUND;
	}
    }

  if (lstatus == MATCH_NOT_FOUND)
    {
      pruningset_copy (pruned, &right);
      return rstatus;
    }

  if (rstatus == MATCH_NOT_FOUND)
    {
      pruningset_copy (pruned, &left);
      return lstatus;
    }

  pruningset_copy (pruned, &left);
  pruningset_intersect (pruned, &right);

  return MATCH_OK;
}

/*
 * partition_match_index_key () - get the list of partitions that fit into the
 *				  index key
 * return : match status
 * pinfo (in)	      : pruning context
 * key (in)	      : index key info
 * range_type (in)    : range type
 * partitions (in/out): pruned partitions
 */
static MATCH_STATUS
partition_match_index_key (PRUNING_CONTEXT * pinfo, const KEY_INFO * key, RANGE_TYPE range_type,
			   PRUNING_BITSET * pruned)
{
  int i;
  PRUNING_BITSET key_pruned;
  MATCH_STATUS status;

  if (pinfo->partition_pred->func_regu->type != TYPE_ATTR_ID)
    {
      return MATCH_NOT_FOUND;
    }

  status = MATCH_OK;

  /* We do not care which range_type this index scan is supposed to perform. Each key range produces a list of
   * partitions and we will merge those lists to get the full list of partitions that contains information for our
   * search */
  for (i = 0; i < key->key_cnt; i++)
    {
      pruningset_init (&key_pruned, PARTITIONS_COUNT (pinfo));

      status = partition_match_key_range (pinfo, &key->key_ranges[i], &key_pruned);
      if (status == MATCH_NOT_FOUND)
	{
	  /* For key ranges we have to find a match for all ranges. If we get a MATCH_NOT_FOUND then we have to assume
	   * that all partitions have to be scanned for the result */
	  pruningset_set_all (pruned);
	  break;
	}

      pruningset_union (pruned, &key_pruned);
    }

  return status;
}

/*
 * partition_init_pruning_context () - initialize pruning context
 * return : void
 * pinfo (in/out)  : pruning context
 */
void
partition_init_pruning_context (PRUNING_CONTEXT * pinfo)
{
  if (pinfo == NULL)
    {
      assert (false);
      return;
    }

  OID_SET_NULL (&pinfo->root_oid);
  pinfo->thread_p = NULL;
  pinfo->partitions = NULL;
  pinfo->selected_partition = NULL;
  pinfo->spec = NULL;
  pinfo->vd = NULL;
  pinfo->cache_entry = NULL;
  pinfo->pred_slots = NULL;
  pinfo->pooled_pred = NULL;
  pinfo->pred_trid = NULL_TRANID;
  pinfo->count = 0;
  pinfo->fp_cache_context = NULL;
  pinfo->partition_pred = NULL;
  pinfo->attr_position = -1;
  pinfo->error_code = NO_ERROR;
  pinfo->scan_cache_list = NULL;
  pinfo->pruning_type = DB_PARTITIONED_CLASS;
  pinfo->is_attr_info_inited = false;
  pinfo->is_from_cache = false;
  pinfo->use_join_values = false;
  pinfo->key_value_cached = false;
  pinfo->row_xasl = NULL;
  pinfo->lookup = NULL;
  pinfo->owns_lookup = false;
  pinfo->lookup_searches = 0;
}

/*
 * partition_find_root_class_oid () - Find the OID of the root partitioned
 *				      class
 * return : error code or NO_ERROR
 * thread_p (in)      : thread entry
 * class_oid (in)     : either the OID of the partitioned class or the OID of
 *			one of the partitions
 * super_oid (in/out) : OID of the partitioned class
 */
int
partition_find_root_class_oid (THREAD_ENTRY * thread_p, const OID * class_oid, OID * super_oid)
{
  int error = NO_ERROR, super_count = 0;
  OID *super_classes = NULL;

  error = heap_get_class_supers (thread_p, class_oid, &super_classes, &super_count);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      if (super_classes != NULL)
	{
	  shmem_free_and_init (super_classes);
	}

      return error;
    }

  if (super_count > 1)
    {
      OID_SET_NULL (super_oid);
    }
  else if (super_count != 1)
    {
      /* class_oid has no superclasses which means that it is not a partition of a partitioned class. However,
       * class_oid might still point to a partitioned class so we're trying this bellow */
      COPY_OID (super_oid, class_oid);
    }
  else if (super_count == 1)
    {
      COPY_OID (super_oid, super_classes);
    }

  if (super_classes != NULL)
    {
      shmem_free_and_init (super_classes);
    }

  return NO_ERROR;
}

/*
 * partition_load_pruning_context () - load pruning context
 * return : error code or NO_ERROR
 * thread_p (in)    :
 * class_oid (in)   : oid of the class for which the context should be loaded
 * pruning_type(in) : DB_CLASS_PARTITION_TYPE specifying if this class is a
 *		      partition or the actual partitioned class
 * pinfo (in/out)   : pruning context
 */
int
partition_load_pruning_context (THREAD_ENTRY * thread_p, const OID * class_oid, int pruning_type,
				PRUNING_CONTEXT * pinfo)
{
  return partition_load_pruning_context_internal (thread_p, class_oid, pruning_type, false, pinfo);
}

/*
 * partition_load_pruning_context_of_locked_class () - load pruning context of a class the caller has a lock on
 * return : error code or NO_ERROR
 * thread_p (in)     : thread entry
 * class_oid (in)    : oid of the class for which the context should be loaded
 * pruning_type (in) : pruning type
 * pinfo (in/out)    : pruning context
 *
 * Note: A lock that the transaction has here is held until the context is cleared. The context then reuses the partition
 *	 expression that an earlier one unpacked; a class that turns out to have no lock is read as in
 *	 partition_load_pruning_context (). The caller of that may not have locked the class yet, as a foreign key
 *	 check has not when it looks for the partition of the referenced row.
 */
int
partition_load_pruning_context_of_locked_class (THREAD_ENTRY * thread_p, const OID * class_oid, int pruning_type,
						PRUNING_CONTEXT * pinfo)
{
  return partition_load_pruning_context_internal (thread_p, class_oid, pruning_type, true, pinfo);
}

/*
 * partition_load_pruning_context_internal () - load pruning context
 * return : error code or NO_ERROR
 * thread_p (in)	: thread entry
 * class_oid (in)	: oid of the class for which the context should be loaded
 * pruning_type (in)	: pruning type
 * is_class_locked (in) : the caller has a lock on the class until it clears the context
 * pinfo (in/out)	: pruning context
 */
static int
partition_load_pruning_context_internal (THREAD_ENTRY * thread_p, const OID * class_oid, int pruning_type,
					 bool is_class_locked, PRUNING_CONTEXT * pinfo)
{
  int error = NO_ERROR;
  OR_PARTITION *master = NULL;
  bool is_modified = false;
  bool in_cache = false;
  bool reloaded = false;

  if (pinfo == NULL)
    {
      assert (false);
      return ER_FAILED;
    }
  assert_release (pruning_type == DB_PARTITIONED_CLASS || pruning_type == DB_PARTITION_CLASS);

  (void) partition_init_pruning_context (pinfo);

  pinfo->pruning_type = pruning_type;
  pinfo->thread_p = thread_p;
  if (pruning_type == DB_PARTITIONED_CLASS)
    {
      COPY_OID (&pinfo->root_oid, class_oid);
    }
  else
    {
      error = partition_find_root_class_oid (thread_p, class_oid, &pinfo->root_oid);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto error_return;
	}
    }

reload_from_cache:

  /* try to get info from the cache first */
  if (partition_load_context_from_cache (pinfo, &is_modified))
    {
      master = &pinfo->partitions[0];
      pinfo->root_repr_id = master->rep_id;
      /* a partition's statement holds no lock on the partitioned class, whose entry may leave the cache meanwhile */
      if (is_class_locked && pruning_type == DB_PARTITIONED_CLASS)
	{
	  error = partition_take_partition_predicate (pinfo, master);
	}
      else
	{
	  error = partition_load_partition_predicate (pinfo, master);
	}
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto error_return;
	}
      if (pruning_type == DB_PARTITION_CLASS)
	{
	  partition_set_specified_partition (pinfo, class_oid);
	}
      return NO_ERROR;
    }

  if (pinfo->error_code != NO_ERROR)
    {
      error = pinfo->error_code;
      ASSERT_ERROR ();
      goto error_return;
    }

  error = heap_get_class_partitions (pinfo->thread_p, &pinfo->root_oid, &pinfo->partitions, &pinfo->count);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto error_return;
    }

  if (pinfo->partitions == NULL)
    {
      /* Class is not partitioned, just return */
      return NO_ERROR;
    }

  master = &pinfo->partitions[0];
  error = partition_load_partition_predicate (pinfo, master);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto error_return;
    }

  pinfo->partition_type = (DB_PARTITION_TYPE) master->partition_type;
  pinfo->root_repr_id = master->rep_id;

  pinfo->attr_id = partition_get_attribute_id (pinfo->partition_pred->func_regu);
  pinfo->is_from_cache = false;

  if (!is_modified)
    {
      /* Cache the loaded info, then read it back from the cache as later contexts do, so that pinfo holds the cache
       * entry - its lookup (CBRD-28861) included - rather than a copy of its own. The first statement that loads the
       * class thus shares the entry's partitions and lookup too (is_from_cache), under the same lifetime as the
       * contexts that read the cache later. Several threads may cache it at once: the cache keeps the first entry.
       * Read it back once: if it has already left the cache, keep the loaded info. */
      partition_cache_pruning_context (pinfo, &in_cache);

      if (in_cache && !reloaded)
	{
	  heap_clear_partition_info (pinfo->thread_p, pinfo->partitions, pinfo->count);
	  pinfo->partitions = NULL;
	  pinfo->count = 0;

	  partition_free_partition_predicate (pinfo);

	  reloaded = true;
	  goto reload_from_cache;
	}
    }

  if (pruning_type == DB_PARTITION_CLASS)
    {
      partition_set_specified_partition (pinfo, class_oid);
    }

  return NO_ERROR;

error_return:
  if (pinfo != NULL)
    {
      partition_clear_pruning_context (pinfo);

      pinfo->error_code = error;
    }

  return error;
}

/*
 * partition_clear_pruning_context () - free memory allocated for pruning
 *					context
 * return : void
 * pinfo (in) : pruning context
 */
void
partition_clear_pruning_context (PRUNING_CONTEXT * pinfo)
{
  SCANCACHE_LIST *list, *next;

  if (pinfo == NULL)
    {
      assert (false);
      return;
    }

  if (pinfo->owns_lookup)
    {
      partition_lookup_free ((PARTITION_LOOKUP *) pinfo->lookup);
    }
  pinfo->lookup = NULL;
  pinfo->owns_lookup = false;
  pinfo->lookup_searches = 0;

  if (!pinfo->is_from_cache)
    {
      if (pinfo->partitions != NULL)
	{
	  heap_clear_partition_info (pinfo->thread_p, pinfo->partitions, pinfo->count);
	}
    }

  pinfo->partitions = NULL;
  pinfo->selected_partition = NULL;
  pinfo->count = 0;

  partition_free_partition_predicate (pinfo);

  if (pinfo->is_attr_info_inited)
    {
      heap_attrinfo_end (pinfo->thread_p, &(pinfo->attr_info));
      pinfo->is_attr_info_inited = false;
    }

  list = pinfo->scan_cache_list;
  while (list != NULL)
    {
      next = list->next;
      if (list->scan_cache.is_scan_cache_started)
	{
	  heap_scancache_end (pinfo->thread_p, &list->scan_cache.scan_cache);
	}
      if (list->scan_cache.func_index_pred != NULL)
	{
	  heap_free_func_pred_unpack_info (pinfo->thread_p, list->scan_cache.n_indexes,
					   list->scan_cache.func_index_pred, NULL);
	}
      db_private_free (pinfo->thread_p, list);
      list = next;
    }

  pinfo->scan_cache_list = NULL;
}

/*
 * partition_load_partition_predicate () - load partition predicate
 * return :
 * pinfo (in)	: pruning context
 * master (in)	: master partition information
 */
static int
partition_load_partition_predicate (PRUNING_CONTEXT * pinfo, OR_PARTITION * master)
{
  return partition_unpack_partition_predicate (pinfo, master, false);
}

/*
 * partition_unpack_partition_predicate () - unpack the partition expression into pinfo
 * return : error code or NO_ERROR
 * pinfo (in/out)     : pruning context
 * master (in)	      : partition information of the root class
 * use_xasl_clone (in): the expression is used again after qexec_clear_partition_expression (): it keeps its constants
 */
static int
partition_unpack_partition_predicate (PRUNING_CONTEXT * pinfo, OR_PARTITION * master, bool use_xasl_clone)
{
  int error = NO_ERROR, stream_len = 0;
  DB_VALUE val;
  char *expr_stream = NULL;

  if (db_set_size (master->values) < 3)
    {
      /* internal storage error */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }

  /* get expr stream */
  error = db_set_get (master->values, 2, &val);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error;
    }

  assert (DB_IS_STRING (&val));
  // use const_cast since of a limitation of or_unpack_* functions which do not accept const
  expr_stream = CONST_CAST (char *, db_get_string (&val));
  stream_len = db_get_string_size (&val);

  /* unpack partition expression */
  error = stx_map_stream_to_func_pred (pinfo->thread_p, &pinfo->partition_pred, use_xasl_clone, expr_stream,
				       stream_len, &pinfo->fp_cache_context);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
    }
  pr_clear_value (&val);

  return error;
}

/*
 * partition_take_partition_predicate () - take an unpacked partition expression from the partition cache entry, or unpack
 *					   one that goes to it later
 * return : error code or NO_ERROR
 * pinfo (in/out) : pruning context read from the cache
 * master (in)	  : partition information of the root class
 *
 * Note: The expression goes back to the entry in partition_free_partition_predicate (), so the lock on the class has to
 *	 keep the entry until then: without a lock the context unpacks its own.
 */
static int
partition_take_partition_predicate (PRUNING_CONTEXT * pinfo, OR_PARTITION * master)
{
  PARTITION_PRED *pred = NULL;
  HL_HEAPID old_heap;
  int error;
  int i;

  /* a plan does not lock what a subquery of ON DUPLICATE KEY UPDATE or of the INSERT of a MERGE reads (it is not in
   * class_oid_list), and such a class gets its lock only when its scan is opened */
  if (lock_get_object_lock (&pinfo->root_oid, oid_Root_class_oid) == NULL_LOCK)
    {
      return partition_load_partition_predicate (pinfo, master);
    }

  pinfo->pred_slots =
    &pinfo->cache_entry->preds[(pinfo->thread_p->index * PARTITION_PRED_SLOTS_PER_THREAD) % PARTITION_PRED_SLOTS];
  for (i = 0; i < PARTITION_PRED_SLOTS_PER_THREAD && pred == NULL; i++)
    {
      pred = pinfo->pred_slots[i].exchange (NULL);
    }
  if (pred == NULL)
    {
      if (partition_Num_kept_preds.load () >= PARTITION_PRED_MAX_KEPT)
	{
	  return partition_load_partition_predicate (pinfo, master);
	}
      pred = (PARTITION_PRED *) shmem_alloc (SHMEM_ID_PARTITION_CACHE, sizeof (PARTITION_PRED));
      if (pred == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PARTITION_PRED));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      old_heap = db_change_private_heap (pinfo->thread_p, shmem_heap_id (SHMEM_ID_PARTITION_CACHE));
      error = partition_unpack_partition_predicate (pinfo, master, true);
      (void) db_change_private_heap (pinfo->thread_p, old_heap);
      if (error != NO_ERROR)
	{
	  shmem_free (pred);
	  return error;
	}
      pred->pred = pinfo->partition_pred;
      pred->unpack_info = pinfo->fp_cache_context;
      ++partition_Num_kept_preds;
    }

  pinfo->partition_pred = pred->pred;
  pinfo->fp_cache_context = NULL;	/* pooled_pred has it */
  pinfo->pooled_pred = pred;
  pinfo->pred_trid = logtb_find_current_tranid (pinfo->thread_p);

  return NO_ERROR;
}

/*
 * partition_free_pred () - free an unpacked partition expression of the partition cache
 * return : void
 * thread_p (in) : thread entry
 * pred (in)	 : NULL: nothing to do
 */
static void
partition_free_pred (THREAD_ENTRY * thread_p, PARTITION_PRED * pred)
{
  HL_HEAPID old_heap;

  if (pred == NULL)
    {
      return;
    }
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  old_heap = db_change_private_heap (thread_p, shmem_heap_id (SHMEM_ID_PARTITION_CACHE));
  (void) qexec_clear_partition_expression (thread_p, pred->pred->func_regu, true);
  free_xasl_unpack_info (thread_p, pred->unpack_info);
  (void) db_change_private_heap (thread_p, old_heap);
  shmem_free (pred);
  --partition_Num_kept_preds;
}

/*
 * partition_free_partition_predicate () - free partition predicate
 * return :
 * pinfo (in)	: pruning context
 */
static void
partition_free_partition_predicate (PRUNING_CONTEXT * pinfo)
{
  if (pinfo->pooled_pred != NULL)
    {
      PARTITION_PRED *pred = pinfo->pooled_pred;
      int i;
      /* The lock keeps cache_entry until the transaction ends. A stored function that the statement calls can abort it, and
       * the lock may even be there again, taken by what the function ran after that: the entry may be another one. */
      const bool is_entry_kept = (logtb_find_current_tranid (pinfo->thread_p) == pinfo->pred_trid
				  && lock_get_object_lock (&pinfo->root_oid, oid_Root_class_oid) != NULL_LOCK);

      /* what this context computed was allocated in the heap of its thread, and attr_info is part of the context */
      (void) qexec_clear_partition_expression (pinfo->thread_p, pred->pred->func_regu, false);
      if (pred->pred->cache_attrinfo != NULL)
	{
	  partition_set_cache_info_for_expr (pred->pred->func_regu, pinfo->attr_id, pred->pred->cache_attrinfo);
	}
      for (i = is_entry_kept ? 0 : PARTITION_PRED_SLOTS_PER_THREAD; i < PARTITION_PRED_SLOTS_PER_THREAD; i++)
	{
	  PARTITION_PRED *none = NULL;

	  if (pinfo->pred_slots[i].compare_exchange_strong (none, pred))
	    {
	      break;
	    }
	}
      if (i == PARTITION_PRED_SLOTS_PER_THREAD)
	{
	  /* other contexts of the slots returned theirs first, or the slots may be gone */
	  partition_free_pred (pinfo->thread_p, pred);
	}
      pinfo->pooled_pred = NULL;
      pinfo->partition_pred = NULL;
      return;
    }

  if (pinfo->partition_pred != NULL && pinfo->partition_pred->func_regu != NULL)
    {
      (void) qexec_clear_partition_expression (pinfo->thread_p, pinfo->partition_pred->func_regu, false);
      pinfo->partition_pred = NULL;
    }

  if (pinfo->fp_cache_context != NULL)
    {
      free_xasl_unpack_info (pinfo->thread_p, pinfo->fp_cache_context);
    }
}

/*
 * partition_set_specified_partition () - find OR_PARTITION object for
 *					  specified partition and set it
 *					  in the pruning context
 * return : void
 * pinfo (in)	      : pruning context
 * partition_oid (in) : partition oid
 */
static void
partition_set_specified_partition (PRUNING_CONTEXT * pinfo, const OID * partition_oid)
{
  int i = 0;
  for (i = 0; i < PARTITIONS_COUNT (pinfo); i++)
    {
      if (OID_EQ (partition_oid, &(pinfo->partitions[i + 1].class_oid)))
	{
	  pinfo->selected_partition = &pinfo->partitions[i + 1];
	  break;
	}
    }
  assert_release (pinfo->selected_partition != NULL);
}

/*
 * partition_set_cache_info_for_expr () - set attribute info cache for the
 *					  partition expression
 * return : true if attribute cache info was set, false otherwise
 * var (in/out) : partition expression
 * attr_id (in) : partition attribute id
 * attr_info (in) : attribute cache info
 */
static void
partition_set_cache_info_for_expr (REGU_VARIABLE * var, ATTR_ID attr_id, HEAP_CACHE_ATTRINFO * attr_info)
{
  assert (attr_info != NULL);

  if (var == NULL)
    {
      /* nothing to do */
      return;
    }

  if (attr_id == NULL_ATTRID)
    {
      /* nothing to do */
      return;
    }

  switch (var->type)
    {
    case TYPE_ATTR_ID:
      if (var->value.attr_descr.id == attr_id)
	{
	  var->value.attr_descr.cache_attrinfo = attr_info;
	}
      break;

    case TYPE_INARITH:
    case TYPE_OUTARITH:
      (void) partition_set_cache_info_for_expr (var->value.arithptr->leftptr, attr_id, attr_info);
      (void) partition_set_cache_info_for_expr (var->value.arithptr->rightptr, attr_id, attr_info);
      (void) partition_set_cache_info_for_expr (var->value.arithptr->thirdptr, attr_id, attr_info);
      break;

    case TYPE_FUNC:
      {
	REGU_VARIABLE_LIST op = var->value.funcp->operand;

	while (op != NULL)
	  {
	    (void) partition_set_cache_info_for_expr (&op->value, attr_id, attr_info);
	    op = op->next;
	  }
	break;
      }

    default:
      break;
    }
}

/*
 * partition_set_cache_dbvalp_for_attribute () - set cache_dbvalp for the
 *					  partition key expression
 * return : void
 * var (in/out) : expression to cache
 * val (in) : value to be cached
 */
static void
partition_set_cache_dbvalp_for_attribute (REGU_VARIABLE * var, DB_VALUE * val)
{
  REGU_VARIABLE_LIST op = NULL;
  if (var == NULL)
    {
      return;
    }

  switch (var->type)
    {
    case TYPE_ATTR_ID:
      /* Since partition key expression can only contain a single column,
       * we can skip checking attribute id and simply check if the value is cached. */
      var->value.attr_descr.cache_dbvalp = val;
      var->value.attr_descr.cache_slot = NULL;
      break;

    case TYPE_INARITH:
      (void) partition_set_cache_dbvalp_for_attribute (var->value.arithptr->leftptr, val);
      (void) partition_set_cache_dbvalp_for_attribute (var->value.arithptr->rightptr, val);
      (void) partition_set_cache_dbvalp_for_attribute (var->value.arithptr->thirdptr, val);
      break;
    case TYPE_FUNC:
      op = var->value.funcp->operand;

      while (op != NULL)
	{
	  (void) partition_set_cache_dbvalp_for_attribute (&op->value, val);
	  op = op->next;
	}
      break;

    default:
      return;
    }
}

/*
 * partition_get_attribute_id () - get the id of the attribute of the
 *				   partition expression
 * return : attribute id
 * var (in) : partition expression
 */
static ATTR_ID
partition_get_attribute_id (REGU_VARIABLE * var)
{
  ATTR_ID attr_id = NULL_ATTRID;

  assert (var != NULL);
  switch (var->type)
    {
    case TYPE_ATTR_ID:
      return var->value.attr_descr.id;

    case TYPE_INARITH:
    case TYPE_OUTARITH:
      if (var->value.arithptr->leftptr != NULL)
	{
	  attr_id = partition_get_attribute_id (var->value.arithptr->leftptr);
	  if (attr_id != NULL_ATTRID)
	    {
	      return attr_id;
	    }
	}

      if (var->value.arithptr->rightptr != NULL)
	{
	  attr_id = partition_get_attribute_id (var->value.arithptr->rightptr);
	  if (attr_id != NULL_ATTRID)
	    {
	      return attr_id;
	    }
	}

      if (var->value.arithptr->thirdptr != NULL)
	{
	  attr_id = partition_get_attribute_id (var->value.arithptr->thirdptr);
	  if (attr_id != NULL_ATTRID)
	    {
	      return attr_id;
	    }
	}

      return attr_id;

    case TYPE_FUNC:
      {
	REGU_VARIABLE_LIST op = var->value.funcp->operand;

	while (op != NULL)
	  {
	    attr_id = partition_get_attribute_id (&op->value);
	    if (attr_id != NULL_ATTRID)
	      {
		return attr_id;
	      }
	    op = op->next;
	  }

	return attr_id;
      }

    default:
      return NULL_ATTRID;
    }

  return attr_id;
}

/*
 * partition_get_position_in_key () - get the position of the partition column
 *				      in a multicolumn key
 * return : error code or NO_ERROR
 * pinfo (in) : pruning context
 * btid (in) : btid for which to get the position
 */
static int
partition_get_position_in_key (PRUNING_CONTEXT * pinfo, BTID * btid)
{
  int i = 0;
  int error = NO_ERROR;
  ATTR_ID part_attr_id = -1;
  ATTR_ID *keys = NULL;
  int key_count = 0;

  pinfo->attr_position = -1;

  if (pinfo->partition_pred->func_regu->type != TYPE_ATTR_ID)
    {
      /* In the case of index keys, we will only apply pruning if the partition expression is actually an attribute.
       * This is because we will not have expressions in the index key, only attributes (except for function and filter
       * indexes which are not handled yet) */
      pinfo->attr_position = -1;
      return NO_ERROR;
    }

  part_attr_id = pinfo->partition_pred->func_regu->value.attr_descr.id;

  error =
    heap_get_indexinfo_of_btid (pinfo->thread_p, &pinfo->root_oid, btid, NULL, &key_count, &keys, NULL, NULL, NULL);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error;
    }

  for (i = 0; i < key_count; i++)
    {
      if (part_attr_id == keys[i])
	{
	  /* found the attribute */
	  pinfo->attr_position = i;
	  break;
	}
    }

  if (keys != NULL)
    {
      db_private_free (pinfo->thread_p, keys);
    }

  return NO_ERROR;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * partition_prune_heap_scan () - prune a access spec for heap scan
 * return : error code or NO_ERROR
 * pinfo (in) : pruning context
 */
static int
partition_prune_heap_scan (PRUNING_CONTEXT * pinfo)
{
  int error = NO_ERROR;
  PRUNING_BITSET pruned;
  MATCH_STATUS status = MATCH_NOT_FOUND;

  assert (pinfo != NULL);
  assert (pinfo->partitions != NULL);

  pruningset_init (&pruned, PARTITIONS_COUNT (pinfo));

  if (pinfo->spec->where_pred == NULL)
    {
      status = MATCH_NOT_FOUND;
    }
  else
    {
      status = partition_match_pred_expr (pinfo, pinfo->spec->where_pred, &pruned);
      if (pinfo->error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return pinfo->error_code;
	}
    }

  if (status != MATCH_NOT_FOUND)
    {
      error = pruningset_to_spec_list (pinfo, &pruned);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	}
    }
  else
    {
      /* consider all partitions */
      pruningset_set_all (&pruned);
      error = pruningset_to_spec_list (pinfo, &pruned);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	}
    }

  return error;
}

/*
 * partition_prune_index_scan () - perform partition pruning on an index scan
 * return : error code or NO_ERROR
 * pinfo (in) : pruning context
 */
static int
partition_prune_index_scan (PRUNING_CONTEXT * pinfo)
{
  int error = NO_ERROR;
  PRUNING_BITSET pruned;
  MATCH_STATUS status = MATCH_NOT_FOUND;

  assert (pinfo != NULL);
  assert (pinfo->partitions != NULL);
  assert (pinfo->spec != NULL);
  assert (pinfo->spec->indexptr != NULL);

  pruningset_init (&pruned, PARTITIONS_COUNT (pinfo));
  if (pinfo->spec->where_pred != NULL)
    {
      status = partition_match_pred_expr (pinfo, pinfo->spec->where_pred, &pruned);
    }

  if (pinfo->spec->where_key != NULL)
    {
      status = partition_match_pred_expr (pinfo, pinfo->spec->where_key, &pruned);
    }

  if (pinfo->attr_position != -1)
    {
      if (pinfo->spec->indexptr->use_iss && pinfo->attr_position == 0)
	{
	  /* The first position is missing in ISS and we're dealing with a virtual predicate key = NULL. In this case,
	   * all partitions qualify for the search */
	  pruningset_set_all (&pruned);
	  status = MATCH_OK;
	}
      else if (pinfo->spec->indexptr->func_idx_col_id != -1)
	{
	  /* We are dealing with a function index, so all partitions qualify for the search. */
	  pruningset_set_all (&pruned);
	  status = MATCH_OK;
	}
      else
	{
	  status =
	    partition_match_index_key (pinfo, &pinfo->spec->indexptr->key_info, pinfo->spec->indexptr->range_type,
				       &pruned);
	}
    }

  if (status == MATCH_NOT_FOUND)
    {
      if (pinfo->error_code != NO_ERROR)
	{
	  return pinfo->error_code;
	}
      else
	{
	  pruningset_set_all (&pruned);
	  error = pruningset_to_spec_list (pinfo, &pruned);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	    }
	}
    }
  else
    {
      error = pruningset_to_spec_list (pinfo, &pruned);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	}
    }

  return error;
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * partition_prune_spec () - perform pruning on an access spec.
 * return : error code or NO_ERROR
 * thread_p (in)    :
 * access_spec (in) : access spec to prune
 */
int
partition_prune_spec (THREAD_ENTRY * thread_p, val_descr * vd, access_spec_node * spec)
{
  int error = NO_ERROR;
  PRUNING_CONTEXT pinfo;
  PRUNING_BITSET pruned, pruned_pred, pruned_key, pruned_range;
  MATCH_STATUS status = MATCH_NOT_FOUND;

  if (spec == NULL)
    {
      assert (false);

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }
  if (spec->pruning_type != DB_PARTITIONED_CLASS)
    {
      /* nothing to prune */
      spec->pruned = true;
      return NO_ERROR;
    }
  if (spec->type != TARGET_CLASS && spec->type != TARGET_CLASS_ATTR)
    {
      /* nothing to prune */
      spec->pruned = true;
      return NO_ERROR;
    }

  (void) partition_init_pruning_context (&pinfo);

  spec->curent = NULL;
  spec->parts = NULL;

  error =
    partition_load_pruning_context_of_locked_class (thread_p, &ACCESS_SPEC_CLS_OID (spec), spec->pruning_type, &pinfo);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error;
    }

  if (pinfo.partitions == NULL)
    {
      /* no partitions */
      spec->pruned = true;
      return NO_ERROR;
    }

  pinfo.spec = spec;
  pinfo.vd = vd;

  /* set all bits of pruned to 1 */
  pruningset_init (&pruned, PARTITIONS_COUNT (&pinfo));
  pruningset_set_all (&pruned);

  /* set bits matching pred_expr condition to 1 and intersect with pruned
   * if no partitions match pred_expr condition, skip intersection */
  if (pinfo.spec->where_pred != NULL)
    {
      pruningset_init (&pruned_pred, PARTITIONS_COUNT (&pinfo));

      status = partition_match_pred_expr (&pinfo, pinfo.spec->where_pred, &pruned_pred);
      /* an error set while pruning ends the statement whatever the match: one side of an AND can fail (a bound
       * that does not convert) while the other side matches */
      if (pinfo.error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  error = pinfo.error_code;
	  goto error_exit;
	}
      if (status != MATCH_NOT_FOUND)
	{
	  pruningset_intersect (&pruned, &pruned_pred);
	}
    }

  if (pinfo.spec->where_key != NULL)
    {
      pruningset_init (&pruned_key, PARTITIONS_COUNT (&pinfo));

      status = partition_match_pred_expr (&pinfo, pinfo.spec->where_key, &pruned_key);
      /* an error set while pruning ends the statement whatever the match: one side of an AND can fail (a bound
       * that does not convert) while the other side matches */
      if (pinfo.error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  error = pinfo.error_code;
	  goto error_exit;
	}
      if (status != MATCH_NOT_FOUND)
	{
	  pruningset_intersect (&pruned, &pruned_key);
	}
    }

  if (pinfo.spec->where_range != NULL)
    {
      pruningset_init (&pruned_range, PARTITIONS_COUNT (&pinfo));
      status = partition_match_pred_expr (&pinfo, pinfo.spec->where_range, &pruned_range);
      /* an error set while pruning ends the statement whatever the match: one side of an AND can fail (a bound
       * that does not convert) while the other side matches */
      if (pinfo.error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  error = pinfo.error_code;
	  goto error_exit;
	}
      if (status != MATCH_NOT_FOUND)
	{
	  pruningset_intersect (&pruned, &pruned_range);
	}
    }

  error = pruningset_to_spec_list (&pinfo, &pruned);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto error_exit;
    }
  else
    {
      spec->pruned = true;
    }

  if (thread_is_on_trace (thread_p))
    {
      PARTITION_SPEC_TYPE *curr_part;

      for (curr_part = spec->parts; curr_part != NULL; curr_part = curr_part->next)
	{
	  memset (&curr_part->scan_stats, 0, sizeof (SCAN_STATS));
	  curr_part->batch_why_not = NULL;
	}
    }

error_exit:
  partition_clear_pruning_context (&pinfo);

  return error;
}

/*
 * partition_prune_spec_for_row () - prune the partitions of a spec by the current outer row
 * return : error code or NO_ERROR
 * thread_p (in) :
 * vd (in)	 : value descriptor
 * xasl (in)	 : the scan of spec
 * spec (in)	 : a partitioned nested-loop inner walked per outer row, pruned by partition_prune_spec ()
 *
 * Note: partition_prune_spec () prunes when the scan is opened, before any outer row is read, so a join term
 *	 does not narrow the partitions. For each outer row this marks the partitions of spec->parts that the row's
 *	 join values leave out (row_pruned), and the partition walk skips them (CBRD-27866). The pruning context is
 *	 loaded on the first row and kept on the spec until partition_clear_spec_row_pruning (). Every partition is
 *	 walked when no term prunes.
 */
int
partition_prune_spec_for_row (THREAD_ENTRY * thread_p, val_descr * vd, xasl_node * xasl, access_spec_node * spec)
{
  PRUNING_CONTEXT *pinfo = spec->row_pruning;
  PRUNING_BITSET pruned, pruned_term;
  PARTITION_SPEC_TYPE *part;
  PRED_EXPR *preds[3];
  MATCH_STATUS status;
  int error = NO_ERROR, i;

  if (spec->parts == NULL)
    {
      return NO_ERROR;
    }

  if (pinfo == NULL)
    {
      /* malloc as spec->parts: a parallel clone is cleared on another thread */
      pinfo = (PRUNING_CONTEXT *) shmem_alloc (SHMEM_ID_PARTITION_CACHE, sizeof (PRUNING_CONTEXT));
      if (pinfo == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PRUNING_CONTEXT));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      partition_init_pruning_context (pinfo);
      error =
	partition_load_pruning_context_of_locked_class (thread_p, &ACCESS_SPEC_CLS_OID (spec), spec->pruning_type,
							pinfo);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  partition_clear_pruning_context (pinfo);
	  shmem_free_and_init (pinfo);
	  return error;
	}

      pinfo->spec = spec;
      pinfo->use_join_values = true;
      spec->row_pruning = pinfo;
    }

  if (pinfo->partitions == NULL)
    {
      return NO_ERROR;
    }

  pinfo->vd = vd;
  pinfo->row_xasl = xasl;
  pinfo->error_code = NO_ERROR;

  pruningset_init (&pruned, PARTITIONS_COUNT (pinfo));
  pruningset_set_all (&pruned);

  preds[0] = spec->where_pred;
  preds[1] = spec->where_key;
  preds[2] = spec->where_range;
  for (i = 0; i < 3; i++)
    {
      if (preds[i] == NULL)
	{
	  continue;
	}

      pruningset_init (&pruned_term, PARTITIONS_COUNT (pinfo));
      status = partition_match_pred_expr (pinfo, preds[i], &pruned_term);
      if (pinfo->error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return pinfo->error_code;
	}
      if (status != MATCH_NOT_FOUND)
	{
	  pruningset_intersect (&pruned, &pruned_term);
	}
    }

  for (part = spec->parts; part != NULL; part = part->next)
    {
      part->row_pruned = !pruningset_is_set (&pruned, part->pos);
    }

  return NO_ERROR;
}

/*
 * partition_clear_spec_row_pruning () - free the pruning context partition_prune_spec_for_row () kept on a spec
 * return : void
 * spec (in) :
 */
void
partition_clear_spec_row_pruning (access_spec_node * spec)
{
  if (spec->row_pruning != NULL)
    {
      partition_clear_pruning_context (spec->row_pruning);
      shmem_free_and_init (spec->row_pruning);
    }
}

/*
 * partition_attr_info_init_once () - start the pruning context's attribute cache for the partition key
 * return : error code or NO_ERROR
 * pinfo (in) : pruning context
 */
static int
partition_attr_info_init_once (PRUNING_CONTEXT * pinfo)
{
  int error;

  if (pinfo->is_attr_info_inited)
    {
      return NO_ERROR;
    }

  error = heap_attrinfo_start (pinfo->thread_p, &pinfo->root_oid, 1, &pinfo->attr_id, &pinfo->attr_info);
  if (error != NO_ERROR)
    {
      return error;
    }

  partition_set_cache_info_for_expr (pinfo->partition_pred->func_regu, pinfo->attr_id, &pinfo->attr_info);
  pinfo->is_attr_info_inited = true;

  return NO_ERROR;
}

/*
 * partition_select_partition_for_attr_info () - evaluate the partition expression over the key value held in
 *						 pinfo->attr_info and pick the one partition it falls into
 * return : error code or NO_ERROR
 * pinfo (in)	  : pruning context, attr_info loaded with the key value
 * class_oid (in) : OID of the root class
 * selected (out) : the partition
 * partition_pos (out) : if not NULL, the position of that partition among the
 *			 partitions (pinfo->partitions[*partition_pos + 1])
 * set_not_found_error (in) : whether a key that fits no partition sets
 *			      ER_PARTITION_NOT_EXIST, which it returns either way
 */
static int
partition_select_partition_for_attr_info (PRUNING_CONTEXT * pinfo, const OID * class_oid, OR_PARTITION ** selected,
					  int *partition_pos, bool set_not_found_error)
{
  PRUNING_BITSET pruned;
  PRUNING_BITSET_ITERATOR it;
  DB_VALUE *result = NULL;
  MATCH_STATUS status = MATCH_NOT_FOUND;
  PRUNING_OP op = PO_EQ;
  int error = NO_ERROR, count = 0, pos;

  *selected = NULL;
  pruningset_init (&pruned, PARTITIONS_COUNT (pinfo));

  error =
    fetch_peek_dbval (pinfo->thread_p, pinfo->partition_pred->func_regu, NULL, (OID *) class_oid,
		      &pinfo->attr_info.inst_oid, NULL, &result);
  if (error != NO_ERROR)
    {
      return error;
    }

  assert (result != NULL);

  if (db_value_is_null (result))
    {
      /* use IS_NULL comparison when pruning NULL DB_VALUEs */
      op = PO_IS_NULL;
    }

  status = partition_prune_db_val (pinfo, result, op, NULL, &pruned);
  count = pruningset_popcount (&pruned);
  if (status != MATCH_OK)
    {
      if (set_not_found_error)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_NOT_EXIST, 0);
	}
      return ER_PARTITION_NOT_EXIST;
    }

  if (count != 1)
    {
      /* At this stage we should absolutely have a result. If we don't then something went wrong (either some internal
       * error (e.g. allocation failed) or the inserted value cannot be placed in any partition */
      if (pinfo->error_code == NO_ERROR)
	{
	  /* no appropriate partition found */
	  if (set_not_found_error)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_NOT_EXIST, 0);
	    }
	  return ER_PARTITION_NOT_EXIST;
	}

      /* This is an internal *error (allocation, etc). Error was set by the calls above, just set *error code */
      return pinfo->error_code;
    }

  pruningset_iterator_init (&pruned, &it);

  pos = pruningset_iterator_next (&it);
  assert_release (pos >= 0);

  if (partition_pos != NULL)
    {
      *partition_pos = pos;
    }
  *selected = &pinfo->partitions[pos + 1];

  return NO_ERROR;
}

/*
 * partition_find_partition_for_record () - find the partition in which a
 *					    record should be placed
 * return : error code or NO_ERROR
 * pinfo (in)	  : pruning context
 * class_oid (in) : OID of the root class
 * recdes (in)	  : record descriptor
 * partition_oid (in/out) : OID of the partition in which the record fits
 * partition_hfid (in/out): HFID of the partition in which the record fits
 * pending (in)   : owner of the out-of-row values a pending record refers to, or NULL
 * partition_pos (out) : if not NULL, the position of that partition among the
 *			 partitions (pinfo->partitions[*partition_pos + 1])
 * set_not_found_error (in) : whether a record that fits no partition sets
 *			      ER_PARTITION_NOT_EXIST, which it returns either way;
 *			      false when that is no error to the caller
 */
static int
partition_find_partition_for_record (PRUNING_CONTEXT * pinfo, const OID * class_oid, RECDES * recdes,
				     OID * partition_oid, HFID * partition_hfid, const heap_pending_record * pending,
				     int *partition_pos, bool set_not_found_error)
{
  OR_PARTITION *selected = NULL;
  bool clear_dbvalues = false;
  int error = NO_ERROR;
  REPR_ID repr_id = NULL_REPRID;

  assert (partition_oid != NULL);
  assert (partition_hfid != NULL);

  error = partition_attr_info_init_once (pinfo);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  /* set root representation id to the recdes so that we can read the value as belonging to the partitioned table */
  repr_id = or_rep_id (recdes);
  or_set_rep_id (recdes, pinfo->root_repr_id);

  error = heap_attrinfo_read_dbvalues (pinfo->thread_p, &pinfo->attr_info.inst_oid, recdes, &pinfo->attr_info, pending);

  or_set_rep_id (recdes, repr_id);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }
  clear_dbvalues = true;

  error = partition_select_partition_for_attr_info (pinfo, class_oid, &selected, partition_pos, set_not_found_error);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  COPY_OID (partition_oid, &selected->class_oid);
  HFID_COPY (partition_hfid, &selected->class_hfid);

  if (!OID_EQ (class_oid, partition_oid))
    {
      /* Update representation id of the record to that of the pruned partition. For any other operation than pruning,
       * the new representation id should be obtained by constructing a new HEAP_ATTRIBUTE_INFO structure for the new
       * class, copying values from this record to that structure and then transforming it to disk. Since we're working
       * with partitioned tables, we can guarantee that, except for the actual representation id bits, the new record
       * will be exactly the same. Because of this, we can take a shortcut here and only update the bits from the
       * representation id */

      repr_id = selected->rep_id;
      error = or_set_rep_id (recdes, repr_id);
    }

cleanup:
  if (clear_dbvalues)
    {
      heap_attrinfo_clear_dbvalues (&pinfo->attr_info);
    }

  return error;
}

/*
 * partition_find_partition_for_attr_info () - find the partition a row falls into from its attribute values,
 *					       before the record is built
 * return : error code or NO_ERROR
 * pinfo (in)	       : pruning context
 * class_oid (in)      : OID of the root class
 * attr_info (in)      : attribute values of the row
 * partition_oid (out) : OID of the partition in which the row fits
 * partition_hfid (out): HFID of the partition in which the row fits
 * partition_pos (out) : if not NULL, the position of that partition (pinfo->partitions[*partition_pos + 1])
 */
static int
partition_find_partition_for_attr_info (PRUNING_CONTEXT * pinfo, const OID * class_oid, HEAP_CACHE_ATTRINFO * attr_info,
					OID * partition_oid, HFID * partition_hfid, int *partition_pos)
{
  OR_PARTITION *selected = NULL;
  DB_VALUE *key_value = NULL;
  bool clear_dbvalues = false;
  int error = NO_ERROR;

  assert (partition_oid != NULL);
  assert (partition_hfid != NULL);

  error = partition_attr_info_init_once (pinfo);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  key_value = heap_attrinfo_access (pinfo->attr_id, attr_info);
  if (key_value == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto cleanup;
    }

  error = heap_attrinfo_set (&pinfo->attr_info.inst_oid, pinfo->attr_id, key_value, &pinfo->attr_info);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }
  clear_dbvalues = true;

  error = partition_select_partition_for_attr_info (pinfo, class_oid, &selected, partition_pos, true);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  COPY_OID (partition_oid, &selected->class_oid);
  HFID_COPY (partition_hfid, &selected->class_hfid);

cleanup:
  if (clear_dbvalues)
    {
      heap_attrinfo_clear_dbvalues (&pinfo->attr_info);
    }

  return error;
}

/*
 * partition_prune_insert () - perform pruning for insert
 * return : error code or NO_ERROR
 * thread_p (in)  : thread entry
 * class_oid (in) : OID of the root class
 * recdes (in)	  : Record describing the new object
 * scan_cache (in): Heap scan cache
 * pcontext (in)  : pruning context
 * pruning_type (in) : pruning type
 * pruned_class_oid (in/out) : partition to insert into
 * pruned_hfid (in/out)	     : HFID of the partition
 * superclass_oid (in/out)   : OID of the partitioned class
 *
 * Note: The pruning context argument may be null, in which case, this
 * function loads the pruning context internally. If the pcontext argument
 * is not null, this function uses that context to perform internal
 * operations.
 * If the INSERT operation is repetitive (e.g: for INSERT...SELECT), the
 * caller should initialize a PRUNING_CONTEXT object (by calling
 * partition_init_pruning_context) and pass it to this function for each
 * insert operation in the query.
 */
int
partition_prune_insert (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * recdes, HEAP_SCANCACHE * scan_cache,
			PRUNING_CONTEXT * pcontext, int pruning_type, OID * pruned_class_oid, HFID * pruned_hfid,
			OID * superclass_oid, const heap_pending_record * pending)
{
  PRUNING_CONTEXT pinfo;
  bool keep_pruning_context = false;
  int error = NO_ERROR;

  assert (pruned_class_oid != NULL);
  assert (pruned_hfid != NULL);

  if (superclass_oid != NULL)
    {
      OID_SET_NULL (superclass_oid);
    }

  if (pruning_type == DB_NOT_PARTITIONED_CLASS)
    {
      assert (false);
      return NO_ERROR;
    }

  if (pcontext == NULL)
    {
      /* set it to point to pinfo so that we use the same variable */
      pcontext = &pinfo;
      keep_pruning_context = false;

      (void) partition_init_pruning_context (pcontext);
      error = partition_load_pruning_context (thread_p, class_oid, pruning_type, pcontext);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  else
    {
      keep_pruning_context = true;

      if (pcontext->partitions == NULL)
	{
	  error = partition_load_pruning_context (thread_p, class_oid, pruning_type, pcontext);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  if (pcontext->partitions == NULL)
    {
      /* no partitions, cleanup and exit */
      goto cleanup;
    }

  error =
    partition_find_partition_for_record (pcontext, class_oid, recdes, pruned_class_oid, pruned_hfid, pending, NULL);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  if (pruning_type == DB_PARTITION_CLASS)
    {
      if (!OID_EQ (pruned_class_oid, &pcontext->selected_partition->class_oid))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INVALID_DATA_FOR_PARTITION, 0);
	  error = ER_INVALID_DATA_FOR_PARTITION;
	  goto cleanup;
	}
    }
  if (superclass_oid != NULL)
    {
      COPY_OID (superclass_oid, &pcontext->root_oid);
    }

cleanup:
  if (keep_pruning_context && error == NO_ERROR)
    {
      return NO_ERROR;
    }

  (void) partition_clear_pruning_context (pcontext);

  return error;
}

/*
 * partition_prune_insert_attr_info () - perform pruning for insert from the attribute values, before the record exists
 * return : error code or NO_ERROR
 * thread_p (in)  : thread entry
 * class_oid (in) : OID of the class the insert was issued on
 * attr_info (in) : attribute values of the row
 * pcontext (in)  : pruning context, or NULL to load one here
 * pruning_type (in) : pruning type
 * pruned_class_oid (in/out) : preset to class_oid; replaced with the partition to insert into
 * pruned_hfid (in/out)	     : preset to the HFID of class_oid; replaced with the HFID of the partition
 *
 * Note: record preparation stores Internal LOB values in the files of the class attr_info names, so a caller
 *	 picks the partition with this before building the record; partition_prune_insert () later confirms it.
 */
int
partition_prune_insert_attr_info (THREAD_ENTRY * thread_p, const OID * class_oid, HEAP_CACHE_ATTRINFO * attr_info,
				  PRUNING_CONTEXT * pcontext, int pruning_type, OID * pruned_class_oid,
				  HFID * pruned_hfid)
{
  PRUNING_CONTEXT pinfo;
  bool keep_pruning_context = false;
  int error = NO_ERROR;

  assert (pruned_class_oid != NULL);
  assert (pruned_hfid != NULL);
  assert (pruning_type != DB_NOT_PARTITIONED_CLASS);

  if (pcontext == NULL)
    {
      /* set it to point to pinfo so that we use the same variable */
      pcontext = &pinfo;

      (void) partition_init_pruning_context (pcontext);
      error = partition_load_pruning_context (thread_p, class_oid, pruning_type, pcontext);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  else
    {
      keep_pruning_context = true;

      if (pcontext->partitions == NULL)
	{
	  error = partition_load_pruning_context (thread_p, class_oid, pruning_type, pcontext);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  if (pcontext->partitions == NULL)
    {
      /* no partitions, cleanup and exit */
      goto cleanup;
    }

  error = partition_find_partition_for_attr_info (pcontext, class_oid, attr_info, pruned_class_oid, pruned_hfid, NULL);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  if (pruning_type == DB_PARTITION_CLASS && !OID_EQ (pruned_class_oid, &pcontext->selected_partition->class_oid))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INVALID_DATA_FOR_PARTITION, 0);
      error = ER_INVALID_DATA_FOR_PARTITION;
      goto cleanup;
    }

cleanup:
  if (keep_pruning_context && error == NO_ERROR)
    {
      return NO_ERROR;
    }

  (void) partition_clear_pruning_context (pcontext);

  return error;
}

/*
 * partition_load_uncached_pruning_context () - load the pruning context that
 *						 server-side loaddb uses to
 *						 check or route the rows loaded
 *						 into a class, without the
 *						 partition cache
 * return : error code or NO_ERROR
 * thread_p (in)      : thread entry
 * class_oid (in)     : OID of the class the rows are loaded into
 * pruning_type (out) : DB_PARTITION_CLASS if class_oid is a partition; pinfo
 *			then holds the context of its partitioned class, with
 *			class_oid as the selected partition.
 *			DB_PARTITIONED_CLASS if class_oid is a partitioned
 *			class; pinfo then holds its context, with no selected
 *			partition (partition_find_partition_for_load).
 *			DB_NOT_PARTITIONED_CLASS otherwise; pinfo holds
 *			nothing then.
 * pinfo (in/out)     : pruning context
 *
 * Note: When class_oid is a partition, the caller holds no lock on the
 * partitioned class, so the definition read here may include the uncommitted
 * changes of a concurrent DDL. It is therefore never read from or written to
 * the partition cache, which is shared by all transactions; pinfo owns a
 * private copy, which the caller frees with partition_clear_pruning_context.
 * A partitioned class is read the same way, although the caller's lock on it
 * keeps its definition from changing.
 * A definition that does not include class_oid, or a hash definition whose
 * partition count does not match its size (an ADD or COALESCE PARTITION in
 * progress), fails with ER_PARTITION_WORK_FAILED.
 */
int
partition_load_uncached_pruning_context (THREAD_ENTRY * thread_p, const OID * class_oid, int *pruning_type,
					 PRUNING_CONTEXT * pinfo)
{
  OR_PARTITION *master = NULL;
  DB_VALUE hash_size;
  int error = NO_ERROR;
  int i;

  assert (class_oid != NULL && pruning_type != NULL && pinfo != NULL);

  *pruning_type = DB_NOT_PARTITIONED_CLASS;

  partition_init_pruning_context (pinfo);
  pinfo->thread_p = thread_p;
  pinfo->pruning_type = DB_PARTITION_CLASS;

  /* A partitioned class may have superclasses of its own, so class_oid itself is checked before its superclass.
   * heap_get_class_partitions returns no partitions for a partition, which has no subclasses. */
  error = heap_get_class_partitions (thread_p, class_oid, &pinfo->partitions, &pinfo->count);
  if (error != NO_ERROR)
    {
      goto error_return;
    }

  if (pinfo->partitions != NULL)
    {
      /* class_oid is the partitioned class: its rows are routed to all of its partitions */
      COPY_OID (&pinfo->root_oid, class_oid);
      pinfo->pruning_type = DB_PARTITIONED_CLASS;
      goto load_definition;
    }

  error = partition_find_root_class_oid (thread_p, class_oid, &pinfo->root_oid);
  if (error != NO_ERROR)
    {
      goto error_return;
    }

  if (OID_ISNULL (&pinfo->root_oid) || OID_EQ (&pinfo->root_oid, class_oid))
    {
      /* several superclasses, or none: class_oid is not a partition */
      partition_init_pruning_context (pinfo);
      return NO_ERROR;
    }

  error = heap_get_class_partitions (thread_p, &pinfo->root_oid, &pinfo->partitions, &pinfo->count);
  if (error != NO_ERROR)
    {
      goto error_return;
    }

  if (pinfo->partitions == NULL)
    {
      /* the superclass is not partitioned */
      partition_init_pruning_context (pinfo);
      return NO_ERROR;
    }

  /* partitions[0] describes the partitioned class itself; the actual partitions follow */
  for (i = 1; i < pinfo->count; i++)
    {
      if (OID_EQ (&pinfo->partitions[i].class_oid, class_oid))
	{
	  pinfo->selected_partition = &pinfo->partitions[i];
	  break;
	}
    }

  if (pinfo->selected_partition == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
      error = ER_PARTITION_WORK_FAILED;
      goto error_return;
    }

load_definition:
  master = &pinfo->partitions[0];
  error = partition_load_partition_predicate (pinfo, master);
  if (error != NO_ERROR)
    {
      goto error_return;
    }

  if (master->partition_type == DB_PARTITION_HASH)
    {
      /* A DDL that adds or coalesces hash partitions changes the subclass list of the partitioned class before its
       * size, and can only finish (with the size changed in the class record) after locking every partition, including
       * class_oid. So, while the caller holds its lock on class_oid, a count that does not match the size means that
       * such a DDL is in progress. This does happen: the DDL locks the partitions it has already fetched only with
       * SCH_S before it changes the list, which does not conflict with the caller's lock. Hashing with this
       * definition could accept a row of another partition, and the caller cannot wait for the DDL, which waits for
       * the caller's lock; so the load fails. When class_oid is the partitioned class itself, the caller's lock on it
       * keeps such a DDL from starting, and the check always passes. */
      db_make_null (&hash_size);
      error = db_set_get (master->values, 1, &hash_size);
      if (error != NO_ERROR)
	{
	  goto error_return;
	}

      if (DB_VALUE_TYPE (&hash_size) != DB_TYPE_INTEGER || db_get_int (&hash_size) != PARTITIONS_COUNT (pinfo))
	{
	  pr_clear_value (&hash_size);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
	  error = ER_PARTITION_WORK_FAILED;
	  goto error_return;
	}
      pr_clear_value (&hash_size);
    }

  pinfo->partition_type = (DB_PARTITION_TYPE) master->partition_type;
  pinfo->root_repr_id = master->rep_id;
  pinfo->attr_id = partition_get_attribute_id (pinfo->partition_pred->func_regu);
  pinfo->is_from_cache = false;

  *pruning_type = pinfo->pruning_type;

  return NO_ERROR;

error_return:
  /* reading a class record returns ER_FAILED without setting an error, and may leave a warning */
  if (!er_has_error ())
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
      error = ER_PARTITION_WORK_FAILED;
    }

  partition_clear_pruning_context (pinfo);
  partition_init_pruning_context (pinfo);

  return error;
}

/*
 * partition_check_record_for_partition () - check that a record belongs to
 *					      the partition a pruning context
 *					      was loaded for
 * return : error code or NO_ERROR
 * pcontext (in)  : pruning context loaded with DB_PARTITION_CLASS
 * class_oid (in) : OID of that partition
 * recdes (in)	  : record to check
 * pending (in)  : owner of the out-of-row values a pending record refers to, or NULL
 *
 * Note: Unlike partition_prune_insert, this function never clears the
 * pruning context, so the caller can check many records with one context
 * and must clear it itself.
 * A range or list record is checked against the definition of the selected
 * partition alone, because that is the only definition that cannot change
 * while the caller holds a lock on the partition; the other partitions are
 * only used to choose the error code of a record that does not belong to it.
 */
int
partition_check_record_for_partition (PRUNING_CONTEXT * pcontext, const OID * class_oid, RECDES * recdes,
				      const heap_pending_record * pending)
{
  OR_PARTITION *partitions = NULL;
  OID pruned_class_oid;
  HFID pruned_hfid;
  int count = 0;
  int error = NO_ERROR;

  assert (pcontext != NULL && class_oid != NULL && recdes != NULL);
  assert (pcontext->pruning_type == DB_PARTITION_CLASS);

  if (pcontext->partitions == NULL || pcontext->selected_partition == NULL)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
      return ER_PARTITION_WORK_FAILED;
    }

  /* a previous record may have left an internal pruning error in the reused context */
  pcontext->error_code = NO_ERROR;

  if (pcontext->partition_type != DB_PARTITION_HASH)
    {
      /* Prune with the selected partition as the only partition: partitions[0] is not read by pruning, so it may be
       * any element. The context must be restored before returning, since it is freed through partitions. */
      partitions = pcontext->partitions;
      count = pcontext->count;
      pcontext->partitions = pcontext->selected_partition - 1;
      pcontext->count = 2;

      OID_SET_NULL (&pruned_class_oid);
      HFID_SET_NULL (&pruned_hfid);
      error = partition_find_partition_for_record (pcontext, class_oid, recdes, &pruned_class_oid, &pruned_hfid,
						   pending, NULL);

      pcontext->partitions = partitions;
      pcontext->count = count;

      if (error == NO_ERROR)
	{
	  assert (OID_EQ (&pruned_class_oid, &pcontext->selected_partition->class_oid));
	  return NO_ERROR;
	}

      if (pcontext->error_code != NO_ERROR)
	{
	  goto internal_error;
	}

      if (error != ER_PARTITION_NOT_EXIST)
	{
	  goto error_return;
	}

      /* the record does not belong to the partition; find out whether it belongs to another one */
      er_clear ();
      pcontext->error_code = NO_ERROR;
    }

  OID_SET_NULL (&pruned_class_oid);
  HFID_SET_NULL (&pruned_hfid);

  error =
    partition_find_partition_for_record (pcontext, class_oid, recdes, &pruned_class_oid, &pruned_hfid, pending, NULL);
  if (pcontext->error_code != NO_ERROR)
    {
      goto internal_error;
    }

  if (error != NO_ERROR)
    {
      goto error_return;
    }

  if (!OID_EQ (&pruned_class_oid, &pcontext->selected_partition->class_oid))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INVALID_DATA_FOR_PARTITION, 0);
      return ER_INVALID_DATA_FOR_PARTITION;
    }

  if (pcontext->partition_type != DB_PARTITION_HASH)
    {
      /* the definitions of the selected partition and of all partitions disagree */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
      return ER_PARTITION_WORK_FAILED;
    }

  return NO_ERROR;

internal_error:
  /* pruning failed internally, but may have reported it as ER_PARTITION_NOT_EXIST; the record was not checked */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
  return ER_PARTITION_WORK_FAILED;

error_return:
  if (!er_has_error ())
    {
      /* some pruning failures return an error code without setting an error */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
      error = ER_PARTITION_WORK_FAILED;
    }

  return error;
}

/*
 * partition_find_partition_for_load_attr_info () - choose the partition of a row loaded into a partitioned class from
 *						     its attribute values, before its record is built
 * return : error code or NO_ERROR
 * pcontext (in)  : pruning context loaded with DB_PARTITIONED_CLASS
 * attr_info (in) : attribute values of the row, the partition key included
 * partition_pos (out) : position of the chosen partition, so that it is pcontext->partitions[*partition_pos + 1]
 *
 * Note: building the record stores its Internal LOB values in the LOB file of a class, so server-side loaddb picks
 *	 the partition first; partition_find_partition_for_load () then routes the record to the same partition.
 */
int
partition_find_partition_for_load_attr_info (PRUNING_CONTEXT * pcontext, HEAP_CACHE_ATTRINFO * attr_info,
					     int *partition_pos)
{
  OID partition_oid;
  HFID partition_hfid;
  int error;

  assert (pcontext != NULL && attr_info != NULL && partition_pos != NULL);
  assert (pcontext->pruning_type == DB_PARTITIONED_CLASS && pcontext->partitions != NULL);

  /* a previous record may have left an internal pruning error in the reused context */
  pcontext->error_code = NO_ERROR;

  OID_SET_NULL (&partition_oid);
  HFID_SET_NULL (&partition_hfid);
  error = partition_find_partition_for_attr_info (pcontext, &pcontext->root_oid, attr_info, &partition_oid,
						  &partition_hfid, partition_pos);
  if (error != NO_ERROR && !er_has_error ())
    {
      /* some pruning failures return an error code without setting an error */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
      error = ER_PARTITION_WORK_FAILED;
    }

  return error;
}

/*
 * partition_find_partition_for_load () - choose the partition of a record
 *					   loaded into a partitioned class
 * return : error code or NO_ERROR
 * pcontext (in)  : pruning context loaded with DB_PARTITIONED_CLASS
 * recdes (in/out): record built with the representation of the partitioned
 *		    class; its representation id is changed to that of the
 *		    chosen partition
 * pending (in)   : owner of the out-of-row values a pending record refers to, or NULL
 * first_pos (in) : position of a partition to check first, so that it is
 *		    pcontext->partitions[first_pos + 1], or -1
 * partition_pos (out)  : position of the chosen partition, so that it is
 *			  pcontext->partitions[*partition_pos + 1]
 *
 * Note: A record that belongs to no partition fails with ER_PARTITION_NOT_EXIST,
 * as an INSERT does. Like partition_check_record_for_partition, this function
 * never clears the pruning context, so the caller can route many records with
 * one context and must clear it itself.
 * A range or list record is checked against the definition of the partition
 * of first_pos alone before all partitions are searched, as
 * partition_check_record_for_partition does, so that a record that is likely
 * to belong to that partition is not compared with the partitions before it.
 * A hash record is not, since its partition is computed at once.
 */
int
partition_find_partition_for_load (PRUNING_CONTEXT * pcontext, RECDES * recdes, const heap_pending_record * pending,
				   int first_pos, int *partition_pos)
{
  OR_PARTITION *partitions = NULL;
  OID partition_oid;
  HFID partition_hfid;
  int count = 0;
  int pos = -1;
  int error = NO_ERROR;

  assert (pcontext != NULL && recdes != NULL && partition_pos != NULL);
  assert (pcontext->pruning_type == DB_PARTITIONED_CLASS && pcontext->partitions != NULL);
  assert (first_pos >= -1 && first_pos < PARTITIONS_COUNT (pcontext));

  /* a previous record may have left an internal pruning error in the reused context */
  pcontext->error_code = NO_ERROR;

  if (first_pos >= 0 && pcontext->partition_type != DB_PARTITION_HASH)
    {
      /* Prune with that partition as the only partition: partitions[0] is not read by pruning, so it may be any
       * element. The context must be restored before returning, since it is freed through partitions. */
      partitions = pcontext->partitions;
      count = pcontext->count;
      pcontext->partitions = partitions + first_pos;
      pcontext->count = 2;

      OID_SET_NULL (&partition_oid);
      HFID_SET_NULL (&partition_hfid);
      error = partition_find_partition_for_record (pcontext, &pcontext->root_oid, recdes, &partition_oid,
						   &partition_hfid, pending, &pos, false);

      pcontext->partitions = partitions;
      pcontext->count = count;

      if (error == NO_ERROR)
	{
	  assert (pos == 0 && OID_EQ (&partition_oid, &partitions[first_pos + 1].class_oid));
	  *partition_pos = first_pos;
	  return NO_ERROR;
	}

      if (pcontext->error_code != NO_ERROR || error != ER_PARTITION_NOT_EXIST)
	{
	  /* not a record of another partition, but an error of pruning itself */
	  if (!er_has_error () || pcontext->error_code != NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
	      error = ER_PARTITION_WORK_FAILED;
	    }
	  return error;
	}

      /* the record does not belong to that partition, which set no error: search all partitions */
      pcontext->error_code = NO_ERROR;
      pos = -1;
    }

  OID_SET_NULL (&partition_oid);
  HFID_SET_NULL (&partition_hfid);
  error = partition_find_partition_for_record (pcontext, &pcontext->root_oid, recdes, &partition_oid,
					       &partition_hfid, pending, &pos);
  if (error != NO_ERROR)
    {
      if (!er_has_error ())
	{
	  /* some pruning failures return an error code without setting an error */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PARTITION_WORK_FAILED, 0);
	  error = ER_PARTITION_WORK_FAILED;
	}
      return error;
    }

  assert (pos >= 0 && pos < PARTITIONS_COUNT (pcontext));
  *partition_pos = pos;

  return NO_ERROR;
}

/*
 * partition_prune_update () - perform pruning on update statements
 * return : error code or NO_ERROR
 * thread_p (in)  : thread entry
 * class_oid (in) : OID of the root class
 * recdes (in)	  : Record describing the new object
 * pcontext (in)  : pruning context
 * pruning_type (in) : pruning type
 * pruned_class_oid (in/out) : partition to insert into
 * pruned_hfid (in/out)	     : HFID of the partition
 * superclass_oid (in/out)   : OID of the partitioned class
 *
 * Note: The pruning context argument may be null, in which case, this
 * function loads the pruning context internally. If the pcontext argument
 * is not null, this function uses that context to perform internal
 * operations.
 * If the UPDATE operation is repetitive (e.g: for server side UPDATE), the
 * caller should initialize a PRUNING_CONTEXT object (by calling
 * partition_init_pruning_context) and pass it to this function.
 */
int
partition_prune_update (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * recdes, PRUNING_CONTEXT * pcontext,
			int pruning_type, OID * pruned_class_oid, HFID * pruned_hfid, OID * superclass_oid,
			const heap_pending_record * pending)
{
  PRUNING_CONTEXT pinfo;
  int error = NO_ERROR;
  OID super_class;
  bool keep_pruning_context = false;

  if (OID_IS_ROOTOID (class_oid))
    {
      /* nothing to do here */
      COPY_OID (pruned_class_oid, class_oid);
      return NO_ERROR;
    }

  if (pruning_type == DB_NOT_PARTITIONED_CLASS)
    {
      assert (false);
      return NO_ERROR;
    }

  OID_SET_NULL (&super_class);
  if (superclass_oid != NULL)
    {
      OID_SET_NULL (superclass_oid);
    }

  if (pcontext == NULL)
    {
      /* set it to point to pinfo so that we use the same variable */
      pcontext = &pinfo;

      keep_pruning_context = false;
      if (pruning_type == DB_PARTITION_CLASS)
	{
	  error = partition_load_pruning_context (thread_p, class_oid, pruning_type, pcontext);
	}
      else
	{
	  /* UPDATE operation is always performed on an instance of a partition (since the top class holds no data).
	   * Even if pruning_type is DB_PARTITIONED_CLASS, class_oid will still hold the OID of the partition. Find the
	   * OID of the root class before loading pruning context. The function which loads the pruning context will
	   * get confused if we tell it that class_oid holds the partitioned class. */
	  (void) partition_init_pruning_context (pcontext);

	  error = partition_find_root_class_oid (thread_p, class_oid, &super_class);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }

	  if (OID_ISNULL (&super_class))
	    {
	      /* not a partitioned class */
	      return NO_ERROR;
	    }

	  error = partition_load_pruning_context (thread_p, &super_class, pruning_type, pcontext);
	}
    }
  else
    {
      keep_pruning_context = true;

      if (pcontext->partitions == NULL)
	{
	  /* this context should have been loaded before */
	  assert (false);

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  error = ER_FAILED;
	}
    }


  if (error != NO_ERROR || pcontext->partitions == NULL)
    {
      /* Error while initializing pruning context or there are no partitions, cleanup and exit */
      goto cleanup;
    }

  error =
    partition_find_partition_for_record (pcontext, class_oid, recdes, pruned_class_oid, pruned_hfid, pending, NULL);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  if (pcontext->pruning_type == DB_PARTITION_CLASS)
    {
      if (!OID_EQ (pruned_class_oid, &pcontext->selected_partition->class_oid))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INVALID_DATA_FOR_PARTITION, 0);
	  error = ER_INVALID_DATA_FOR_PARTITION;
	  goto cleanup;
	}
    }

  if (superclass_oid != NULL)
    {
      COPY_OID (superclass_oid, &pcontext->root_oid);
    }

cleanup:
  if (keep_pruning_context && error == NO_ERROR)
    {
      return NO_ERROR;
    }

  (void) partition_clear_pruning_context (pcontext);
  pcontext = NULL;

  return error;
}

/*
 * partition_get_scancache () - get scan_cache for a partition
 * return : cached object or NULL
 * pcontext (in)      : pruning context
 * partition_oid (in) : partition
 */
PRUNING_SCAN_CACHE *
partition_get_scancache (PRUNING_CONTEXT * pcontext, const OID * partition_oid)
{
  SCANCACHE_LIST *node = NULL;

  if (partition_oid == NULL || pcontext == NULL)
    {
      assert_release (partition_oid != NULL);
      assert_release (pcontext == NULL);
      return NULL;
    }

  node = pcontext->scan_cache_list;
  while (node != NULL)
    {
      if (OID_EQ (&node->scan_cache.scan_cache.node.class_oid, partition_oid))
	{
	  return &node->scan_cache;
	}
      node = node->next;
    }

  return NULL;
}

/*
 * partition_new_scancache () - create a new scan_cache object
 * return : scan_cache entry or NULL
 * pcontext (in) : pruning context
 */
PRUNING_SCAN_CACHE *
partition_new_scancache (PRUNING_CONTEXT * pcontext)
{
  SCANCACHE_LIST *node = NULL;

  node = (SCANCACHE_LIST *) db_private_alloc (pcontext->thread_p, sizeof (SCANCACHE_LIST));
  if (node == NULL)
    {
      return NULL;
    }

  node->scan_cache.is_scan_cache_started = false;
  node->scan_cache.n_indexes = 0;
  node->scan_cache.func_index_pred = NULL;

  /* add it at the beginning */
  node->next = pcontext->scan_cache_list;
  pcontext->scan_cache_list = node;

  return &node->scan_cache;
}

/*
 * partition_get_partition_oids () - get OIDs of partition classes
 * return : error code or NO_ERROR
 * thread_p (in) :
 * class_oid (in)	   : partitioned class OID
 * partition_oids (in/out) : partition OIDs
 * count (in/out)	   : number of partitions
 */
int
partition_get_partition_oids (THREAD_ENTRY * thread_p, const OID * class_oid, OID ** partition_oids, int *count)
{
  int error = NO_ERROR;
  PRUNING_CONTEXT context;
  int i;
  OID *oids = NULL;
  OR_CLASSREP *classrepr = NULL;
  int classrepr_cacheindex = -1;
  bool clear_pcontext = false;

  assert_release (class_oid != NULL);
  assert_release (partition_oids != NULL);
  assert_release (count != NULL);

  /* get class representation to find partition information */
  classrepr = heap_classrepr_get (thread_p, class_oid, NULL, NULL_REPRID, &classrepr_cacheindex);
  if (classrepr == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      goto cleanup;
    }

  if (classrepr->has_partition_info > 0)
    {
      partition_init_pruning_context (&context);
      clear_pcontext = true;

      error = partition_load_pruning_context (thread_p, class_oid, DB_PARTITIONED_CLASS, &context);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}

      if (context.count == 0)
	{
	  *count = 0;
	  *partition_oids = NULL;
	  goto cleanup;
	}
    }
  else
    {
      *count = 0;
      *partition_oids = NULL;
      goto cleanup;
    }
  oids = (OID *) db_private_alloc (thread_p, PARTITIONS_COUNT (&context) * sizeof (OID));
  if (oids == NULL)
    {
      error = ER_FAILED;
      goto cleanup;
    }
  for (i = 0; i < PARTITIONS_COUNT (&context); i++)
    {
      COPY_OID (&oids[i], &context.partitions[i + 1].class_oid);
    }
  *count = PARTITIONS_COUNT (&context);
  *partition_oids = oids;

cleanup:
  if (clear_pcontext == true)
    {
      partition_clear_pruning_context (&context);
    }
  if (classrepr != NULL)
    {
      heap_classrepr_free_and_init (classrepr, &classrepr_cacheindex);
    }
  if (error != NO_ERROR)
    {
      if (oids != NULL)
	{
	  db_private_free (thread_p, oids);
	}
      *partition_oids = NULL;
      *count = 0;
    }
  return error;
}

/*
 * partition_decrement_value () - decrement a DB_VALUE
 * return : true if value was decremented, false otherwise
 * val (in) : value to decrement
 */
static bool
partition_decrement_value (DB_VALUE * val)
{
  if (DB_IS_NULL (val))
    {
      return false;
    }

  switch (DB_VALUE_TYPE (val))
    {
    case DB_TYPE_INTEGER:
      val->data.i--;
      return true;

    case DB_TYPE_BIGINT:
      val->data.bigint--;
      return true;

    case DB_TYPE_SHORT:
      val->data.i--;
      return true;

    case DB_TYPE_TIME:
      val->data.time--;
      return true;

    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
      val->data.utime--;
      return true;

    case DB_TYPE_TIMESTAMPTZ:
      val->data.timestamptz.timestamp--;
      return true;

    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMELTZ:
      if (val->data.datetime.time == 0)
	{
	  val->data.datetime.date--;
	  val->data.datetime.time = MILLISECONDS_OF_ONE_DAY - 1;
	}
      else
	{
	  val->data.datetime.time--;
	}
      return true;

    case DB_TYPE_DATETIMETZ:
      if (val->data.datetimetz.datetime.time == 0)
	{
	  val->data.datetimetz.datetime.date--;
	  val->data.datetimetz.datetime.time = MILLISECONDS_OF_ONE_DAY - 1;
	}
      else
	{
	  val->data.datetimetz.datetime.time--;
	}
      return true;

    case DB_TYPE_DATE:
      if (val->data.date == 0)
	{
	  return false;
	}
      val->data.date--;
      return true;

    default:
      return false;
    }

  return false;
}

/*
 * partition_prune_unique_btid () - prune an UNIQUE BTID key search
 * return : error code or NO_ERROR
 * pcontext (in) : pruning context
 * key (in)	 : search key
 * class_oid (in/out) : class OID
 * class_hfid (in/out): class HFID
 * btid (in/out) :  class BTID
 *
 * Note: this function search for the partition which could contain the key
 * value and places the corresponding partition oid and btid in class_oid and
 * btid arguments; where no partition can hold the key, all three are NULL
 */
int
partition_prune_unique_btid (PRUNING_CONTEXT * pcontext, DB_VALUE * key, OID * class_oid, HFID * class_hfid,
			     BTID * btid)
{
  int error = NO_ERROR, pos = 0;
  OID partition_oid;
  HFID partition_hfid;
  BTID partition_btid;

  error = partition_prune_partition_index (pcontext, key, class_oid, btid, &pos);

  if (error != NO_ERROR)
    {
      return error;
    }
  if (pos < 0)
    {
      /* no partition can hold the key: no index has it, which the callers read as a key not found */
      OID_SET_NULL (class_oid);
      HFID_SET_NULL (class_hfid);
      BTID_SET_NULL (btid);
      return NO_ERROR;
    }

  COPY_OID (&partition_oid, &pcontext->partitions[pos + 1].class_oid);
  HFID_COPY (&partition_hfid, &pcontext->partitions[pos + 1].class_hfid);

  error =
    partition_find_inherited_btid (pcontext->thread_p, &pcontext->root_oid, &partition_oid, btid, &partition_btid);
  if (error != NO_ERROR)
    {
      return error;
    }

  COPY_OID (class_oid, &partition_oid);
  HFID_COPY (class_hfid, &partition_hfid);
  BTID_COPY (btid, &partition_btid);

  return error;
}

/*
 * partition_find_inherited_btid () - find the inherited BTID for a class
 * return : error code or NO_ERROR
 * thread_p(in)	    : thread entry
 * src_class (in)   : class which owns src_btid
 * dest_class (in)  : class in which to search matching BTID
 * src_btid (in)    : BTID to search for
 * dest_btid (in/out) : matching BTID
 */
static int
partition_find_inherited_btid (THREAD_ENTRY * thread_p, OID * src_class, OID * dest_class, BTID * src_btid,
			       BTID * dest_btid)
{
  char *btree_name = NULL;
  int error = NO_ERROR;
  error = heap_get_indexinfo_of_btid (thread_p, src_class, src_btid, NULL, NULL, NULL, NULL, &btree_name, NULL);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }
  error = heap_get_index_with_name (thread_p, dest_class, btree_name, dest_btid);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  if (BTID_IS_NULL (dest_btid))
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BTREE_INVALID_INDEX_ID, 3, src_btid->vfid.fileid,
	      src_btid->vfid.volid, src_btid->root_pageid);
      error = ER_BTREE_INVALID_INDEX_ID;
    }

cleanup:
  if (btree_name != NULL)
    {
      /* heap_get_indexinfo_of_btid calls strdup on the index name so we have to free it with free_and_init */
      shmem_free_and_init (btree_name);
    }
  return error;
}

/*
 * partition_load_aggregate_helper () - setup the members of an aggregate
 *					helper
 * return : error code or NO_ERROR
 * pcontext (in)     : pruning context
 * spec (in)	     : spec on which aggregates will be evaluated
 * pruned_count (in) : number of pruned partitions
 * root_btid (in)    : BTID of the index in the partitioned class
 * helper (in/out)   : aggregate helper
 */
int
partition_load_aggregate_helper (PRUNING_CONTEXT * pcontext, access_spec_node * spec, int pruned_count,
				 BTID * root_btid, HIERARCHY_AGGREGATE_HELPER * helper)
{
  int error = NO_ERROR, i = 0;
  char *btree_name = NULL;
  BTREE_TYPE btree_type;
  PARTITION_SPEC_TYPE *part = NULL;

  assert_release (helper != NULL);

  helper->btids = NULL;
  helper->hfids = NULL;
  helper->count = 0;

  if (spec->pruning_type != DB_PARTITIONED_CLASS || !spec->pruned)
    {
      return NO_ERROR;
    }

  /* setup pruned HFIDs */
  helper->hfids = (HFID *) db_private_alloc (pcontext->thread_p, pruned_count * sizeof (HFID));
  if (helper->hfids == NULL)
    {
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto cleanup;
    }

  for (i = 0, part = spec->parts; part != NULL; i++, part = part->next)
    {
      HFID_COPY (&helper->hfids[i], &part->hfid);
    }

  assert (i == pruned_count);
  helper->count = pruned_count;

  if (BTID_IS_NULL (root_btid))
    {
      /* no BTID specified */
      return NO_ERROR;
    }

  error =
    heap_get_indexinfo_of_btid (pcontext->thread_p, &pcontext->root_oid, root_btid, &btree_type, NULL, NULL, NULL,
				&btree_name, NULL);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  /* get local BTIDs for pruned partitions */
  helper->btids = (BTID *) db_private_alloc (pcontext->thread_p, pruned_count * sizeof (BTID));
  if (helper->btids == NULL)
    {
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto cleanup;
    }

  for (i = 0, part = spec->parts; part != NULL; i++, part = part->next)
    {
      error = heap_get_index_with_name (pcontext->thread_p, &part->oid, btree_name, &helper->btids[i]);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
    }

cleanup:
  if (error != NO_ERROR)
    {
      if (helper->btids != NULL)
	{
	  db_private_free_and_init (pcontext->thread_p, helper->btids);
	}
      if (helper->hfids != NULL)
	{
	  db_private_free_and_init (pcontext->thread_p, helper->hfids);
	}
      helper->count = 0;
    }

  if (btree_name != NULL)
    {
      shmem_free_and_init (btree_name);
    }
  return error;
}

#if 0
/*
 * partition_is_global_index () - check if an index is global for a partitioned
 *				class
 * return : error code or NO_ERROR
 * thread_p (in) :
 * class_oid (in)	   : partitioned class OID
 * contextp (in)	   : pruning context, NULL if it is unknown
 * btid (in)		   : btree ID of the index
 * btree_typep (in)	   : btree type of the index, NULL if it is unknown
 * is_global_index(out)	   :
 */
int
partition_is_global_index (THREAD_ENTRY * thread_p, PRUNING_CONTEXT * contextp, OID * class_oid, BTID * btid,
			   BTREE_TYPE * btree_typep, int *is_global_index)
{
  PRUNING_CONTEXT context;
  BTREE_TYPE btree_type;
  int error = NO_ERROR;

  assert (class_oid != NULL);
  assert (btid != NULL);

  *is_global_index = 0;

  if (contextp == NULL)
    {
      /* PRUNING_CONTEXT is unknown */
      contextp = &context;

      partition_init_pruning_context (contextp);

      error = partition_load_pruning_context (thread_p, class_oid, DB_PARTITIONED_CLASS, contextp);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
    }

  if (contextp->count == 0)
    {
      goto cleanup;
    }

  if (btree_typep == NULL)
    {
      /* btree_type is unknown */
      btree_typep = &btree_type;

      error = heap_get_indexinfo_of_btid (thread_p, class_oid, btid, btree_typep, NULL, NULL, NULL, NULL, NULL);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
    }

  if (*btree_typep == BTREE_PRIMARY_KEY)
    {
      *is_global_index = 1;
      goto cleanup;
    }

  if (btree_is_unique_type (*btree_typep))
    {
      error = partition_get_position_in_key (contextp, btid);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}

      if (contextp->attr_position == -1)
	{
	  *is_global_index = 1;
	  goto cleanup;
	}
    }

cleanup:
  if (contextp == &context)
    {
      partition_clear_pruning_context (contextp);
    }

  return error;
}
#endif

/*
 * partition_attrinfo_get_key () - retrieves the appropiate partitioning key
 *			    from a given index key, by which pruning will be
 *			    performed.
 * return : error code or NO_ERROR
 * thread_p (in) :
 * pcontext (in)	   : pruning context, NULL if it is unknown
 * curr_key (in)	   : index key to be searched
 * class_oid (in)	   : partitioned class OID
 * btid (in)		   : btree ID of the index
 * partition_key(out)	   : value holding the extracted partition key
 */
static int
partition_attrinfo_get_key (THREAD_ENTRY * thread_p, PRUNING_CONTEXT * pcontext, DB_VALUE * curr_key, OID * class_oid,
			    BTID * btid, DB_VALUE * partition_key)
{
  PRUNING_CONTEXT context;
  int error = NO_ERROR;
  ATTR_ID *btree_attr_ids = NULL;
  int btree_num_attr = 0;
  DB_VALUE *expression_value = NULL;

  if (pcontext == NULL)
    {
      /* PRUNING_CONTEXT is unknown */
      pcontext = &context;

      partition_init_pruning_context (pcontext);

      error = partition_load_pruning_context (thread_p, class_oid, DB_PARTITIONED_CLASS, pcontext);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
    }

  /* read partition attribute information */
  if (pcontext->is_attr_info_inited == false)
    {
      error = heap_attrinfo_start (thread_p, &pcontext->root_oid, 1, &pcontext->attr_id, &pcontext->attr_info);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}

      partition_set_cache_info_for_expr (pcontext->partition_pred->func_regu, pcontext->attr_id, &pcontext->attr_info);
      pcontext->is_attr_info_inited = true;
    }

  /* read btree information */
  error =
    heap_get_indexinfo_of_btid (thread_p, class_oid, btid, NULL, &btree_num_attr, &btree_attr_ids, NULL, NULL, NULL);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  if (DB_VALUE_TYPE (curr_key) == DB_TYPE_MIDXKEY)
    {
      curr_key->data.midxkey.domain = btree_read_key_type (thread_p, btid);
      if (curr_key->data.midxkey.domain == NULL)
	{
	  error = ER_FAILED;
	  goto cleanup;
	}
    }

  error =
    btree_attrinfo_read_dbvalues (thread_p, curr_key, NULL, btree_attr_ids, btree_num_attr, &pcontext->attr_info, -1,
				  NULL);

  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  if (pcontext->attr_info.values[0].state == HEAP_UNINIT_ATTRVALUE)
    {
      error = ER_FAILED;
      goto cleanup;
    }
  /* the partition expression over the key's attribute, as a row's routing computes it
   * (partition_find_partition_for_record): the partitions' bounds and hash are the expression's */
  error =
    fetch_peek_dbval (thread_p, pcontext->partition_pred->func_regu, NULL, class_oid, NULL, NULL, &expression_value);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }
  error = pr_clone_value (expression_value, partition_key);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

cleanup:
  if (pcontext == &context)
    {
      partition_clear_pruning_context (pcontext);
    }
  if (btree_attr_ids)
    {
      db_private_free_and_init (thread_p, btree_attr_ids);
    }

  return error;
}

/*
 *  partition_prune_partition_index ():     - Gets the index of the partition where the key resides.
 *
 *  return :                              - NO_ERROR or error code.
 *
 *  pcontext (in)                         - Context of the partitions.
 *  key(in)                               - The key to be located.
 *  class_oid(in/out)                     - The correct OID of the object that contains the key.
 *  btid(in/out)                          - The correct BTID of the tree that contains the key.
 *  position(out)                         - The number of the partition that holds the key; -1: no partition can.
 *
 *  NOTE:
 *            - At the entry of the function, btid and class_oid should refer to the btid and oid, respectively,
 *              of the root table on which the partitions are created. This ensures the correctness of the btid,
 *              and class_oid on function exit.
 */
int
partition_prune_partition_index (PRUNING_CONTEXT * pcontext, DB_VALUE * key, OID * class_oid, BTID * btid,
				 int *position)
{
  int error = NO_ERROR;
  int pos = 0;
  DB_VALUE partition_key;
  PRUNING_BITSET pruned;
  PRUNING_BITSET_ITERATOR it;
  MATCH_STATUS status = MATCH_NOT_FOUND;

  if (pcontext == NULL)
    {
      assert_release (pcontext != NULL);
      return ER_FAILED;
    }
  /* until a partition is found: none holds the key */
  *position = -1;

  if (pcontext->pruning_type == DB_PARTITION_CLASS)
    {
      /* btid is the BTID of the index corresponding to the partition. Find the BTID of the root class and use that one */
      error = partition_find_inherited_btid (pcontext->thread_p, class_oid, &pcontext->root_oid, btid, btid);

      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  error = partition_attrinfo_get_key (pcontext->thread_p, pcontext, key, &pcontext->root_oid, btid, &partition_key);
  if (error != NO_ERROR)
    {
      return error;
    }

  pruningset_init (&pruned, PARTITIONS_COUNT (pcontext));
  status = partition_prune_db_val (pcontext, &partition_key, PO_EQ, NULL, &pruned);
  pr_clear_value (&partition_key);

  if (status == MATCH_NOT_FOUND || pruningset_popcount (&pruned) == 0)
    {
      /* No partition can hold the key value (a foreign key outside every range or list, or ON DUPLICATE KEY UPDATE of
       * a value that the insert refuses anyway): *position -1 */
      return NO_ERROR;
    }
  else if (pruningset_popcount (&pruned) != 1)
    {
      /* a key value should always return at most one partition */
      assert (false);
      OID_SET_NULL (class_oid);
      return NO_ERROR;
    }

  pruningset_iterator_init (&pruned, &it);
  pos = pruningset_iterator_next (&it);

  *position = pos;
  return error;
}
