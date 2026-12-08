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
 * query_hash_lookup.hpp - the hash over a list subquery's values that answers the equality lookups of a predicate
 *			 (IN, NOT IN, = SOME, <> ALL) in place of reading the whole list
 */

#ifndef _QUERY_HASH_LOOKUP_HPP_
#define _QUERY_HASH_LOOKUP_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "dbtype_def.h"
#include "query_hash_join.h"
#include "query_list.h"
#include "storage_common.h"
#include "thread_compat.hpp"
#include "tsc_timer.h"
#include "xasl.h"

struct DOMAIN_COMPARE;
struct qfile_list_id;
struct hash_lookup_table;

typedef struct hash_lookup_cursor HASH_LOOKUP_CURSOR;
typedef struct hash_lookup_stat HASH_LOOKUP_STATS;

/* one lookup's walk of the table (hash_lookup_get () to hash_lookup_end ()), on the stack of the thread that looks up:
 * the table it reads is shared by the subquery's node and the PX scan workers' clones of it */
struct hash_lookup_cursor
{
  const struct hash_lookup_table *table;	/* NULL: no hash table, the caller reads the list */
  const QFILE_TUPLE_VALUE_TYPE_LIST *type_list;	/* the list's, which the table's tuples have */
  unsigned int hash_key;	/* the item's hash key (hash_lookup_start ()) */
  HJOIN_HT_ITER iter;		/* the table's tuples of that hash key */
  QFILE_TUPLE_RECORD tuple_record;	/* the tuple the last hash_lookup_next () found */
  DB_VALUE value;		/* that tuple's list value */
};

/* the trace of a list subquery's hash (query_hash_lookup.cpp), cleared for each execution as ORDERBY_STATS is */
struct hash_lookup_stat
{
  TSCTIMEVAL build_time;	/* building the tables */
  TSCTIMEVAL elapsed_time;	/* the lookups, from hash_lookup_start () to hash_lookup_end () */
  TSCTIMEVAL elapsed_time_min;	/* PX scan: the shortest elapsed_time of the workers */
  TSCTIMEVAL elapsed_time_max;	/* PX scan: the longest elapsed_time of the workers */
  UINT64 read_rows;		/* the lookups those tables answered, as a hash join counts its probe rows */
  UINT64 read_keys;		/* the list values of those lookups' hash keys, given to the comparison */
  UINT64 qualified_rows;	/* the lookups whose hash key found list values in the tables */
  HASH_METHOD hash_method;	/* HASH_METH_IN_MEM for a table built, HASH_METH_NOT_USE for none: the trace prints no
				 * line */
  UINT32 num_parallel_threads;	/* PX scan: the workers whose lookups hash_lookup_merge_stats () merged */
};

/* a node's part in the hash lookups of IN and NOT IN list subqueries, made by the unpack only for the nodes they
 * concern: a term's subquery and the node that evaluates the term (stx_alloc_hash_lookup_info ()) */
struct hash_lookup_info
{
  struct hash_lookup_table *table;	/* the subquery's hash, made by the first lookup of an execution
					 * (query_hash_lookup.cpp); NULL: none yet */
  ALSM_EVAL_TERM *term;		/* the ALL/SOME term that reads the subquery's list, set as the term is unpacked: a PX
				 * scan builds the hash of a subquery whose list can get one before its workers start
				 * (eval_hash_lookup_prepare ()) */

  /* where the trace prints the hashes, told apart as the terms are unpacked (stx_register_hash_lookup ()) */
  struct
  {
    struct xasl_node *scanned;	/* the subqueries whose terms this node's scan filters hold, linked by next: the trace
				 * prints their hashes under the scans */
    struct xasl_node *unscanned;	/* the subqueries whose terms this node evaluates outside its scan filters (an
					 * after-join term, the select list) */
    struct xasl_node *next;	/* the next subquery in the list of the node that evaluates its term */
  } placement;

  HASH_LOOKUP_STATS stats;	/* the subquery's hash's trace */
};

/* the comparisons the hash answers for; a PX scan asks before it executes the subquery (eval_hash_lookup_prepare ()) */
extern bool hash_lookup_comparable (const DOMAIN_COMPARE *compare);

/* each lookup: the hash, built by the first lookup of an execution */
extern int hash_lookup_get (THREAD_ENTRY *thread_p, xasl_node *subquery, qfile_list_id *list_id,
			    const DOMAIN_COMPARE *compare, HASH_LOOKUP_CURSOR *cursor);

/* the list values of one item, through the hash */
extern bool hash_lookup_start (HASH_LOOKUP_CURSOR *cursor, const DOMAIN_COMPARE *compare, const DB_VALUE *item,
			       bool *has_null_key);
extern SCAN_CODE hash_lookup_next (THREAD_ENTRY *thread_p, HASH_LOOKUP_CURSOR *cursor, DB_VALUE **value);
extern void hash_lookup_end (THREAD_ENTRY *thread_p, HASH_LOOKUP_CURSOR *cursor);

/* a PX scan: the term whose hash the leader builds before its workers start, and a worker's clone of the subquery:
 * the leader's table, lent and given back */
STATIC_INLINE ALSM_EVAL_TERM *hash_lookup_get_term (const xasl_node *subquery) __attribute__ ((ALWAYS_INLINE));
extern int hash_lookup_bind_clone (THREAD_ENTRY *thread_p, xasl_node *clone, const xasl_node *leader);
extern void hash_lookup_unbind_clone (THREAD_ENTRY *thread_p, xasl_node *clone, const xasl_node *leader);

/* the hash's lifetime: a lookup creates it (hash_lookup_get ()), the clear of the subquery's XASL frees it */
extern void hash_lookup_destroy (THREAD_ENTRY *thread_p, xasl_node *subquery);

/* the trace: a build's or a lookup's time, a PX scan worker's stats, and their reset for the next execution */
extern void hash_lookup_trace_start (TSC_TICKS *start_tick);
extern void hash_lookup_trace_end (TSCTIMEVAL *time, TSC_TICKS start_tick);
extern void hash_lookup_merge_stats (xasl_node *leader, const xasl_node *clone);
STATIC_INLINE void hash_lookup_clear_stats (xasl_node *xasl) __attribute__ ((ALWAYS_INLINE));

/* the hash lookup term that reads the subquery's list, or NULL for none */
STATIC_INLINE ALSM_EVAL_TERM *
hash_lookup_get_term (const xasl_node *subquery)
{
  assert (subquery != NULL);

  return (subquery->hash_lookup_info != NULL) ? subquery->hash_lookup_info->term : NULL;
}

/* clear the node's hash lookup stats for the next execution, as the other trace stats are (qexec_clear_xasl ()) */
STATIC_INLINE void
hash_lookup_clear_stats (xasl_node *xasl)
{
  assert (xasl != NULL);

  if (xasl->hash_lookup_info != NULL)
    {
      memset (&xasl->hash_lookup_info->stats, 0, sizeof (HASH_LOOKUP_STATS));
    }
}

/* call fn (subquery) for each subquery whose hash lookup term the node evaluates, in its scans' filters and elsewhere
 * (placement); the first error fn returns ends the walk */
template <typename Func>
inline int
hash_lookup_for_each_subquery (xasl_node *node, Func &&fn)
{
  assert (node != NULL);

  if (node->hash_lookup_info == NULL)
    {
      return NO_ERROR;
    }

  for (xasl_node *subquery_list :
       {
	       node->hash_lookup_info->placement.scanned,
	       node->hash_lookup_info->placement.unscanned
       })
    {
      for (xasl_node *subquery = subquery_list; subquery != NULL; subquery = subquery->hash_lookup_info->placement.next)
	{
	  int error = fn (subquery);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  return NO_ERROR;
}

#endif /* _QUERY_HASH_LOOKUP_HPP_ */
