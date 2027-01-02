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
 * query_hash_lookup.cpp - the hash over a list subquery's values for the equality lookups of a predicate
 *
 * A list subquery's R_EQ lookups read the whole list for every row that finds no match in it. Here a hash table
 * answers them:
 *   - The end of one execution of the subquery builds the table over the list in memory (hash_lookup_prepare ()).
 *     A list too large for memory is read instead.
 *   - A value is hashed in the type its comparison compares it in. Only the list values of the same hash are given
 *     back, and the caller compares them by that same comparison.
 *   - A value the hash cannot take as its comparison compares it (a conversion that fails, a type left out) sends that
 *     lookup, or the whole execution, back to reading the list.
 *
 * Only an uncorrelated subquery's list is hashed (eval_is_hash_lookup_candidate ()), and its table stays through the
 * subquery's later executions until the clear of the subquery's XASL.
 */

#include "config.h"

#include <string.h>

#include "query_hash_lookup.hpp"

#include "dbtype.h"
#include "domain_rules.h"
#include "error_manager.h"
#include "list_file.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "object_primitive.h"
#include "qfile_tuple_layout.h"
#include "query_hash_join.h"
#include "query_hash_scan.h"
#include "query_manager.h"
#include "runtime_memory.h"
#include "system_parameter.h"
#include "thread_manager.hpp"
#include "work_memory.h"
#include "xasl.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* the table over a subquery's list, owned by the node (hash_lookup_info::table): built once, then only read, by the
 * lookups of the subquery's node and of the PX scan workers' clones of it that share the list
 * (hash_lookup_bind_clone ()) */
typedef struct hash_lookup_table HASH_LOOKUP_TABLE;
struct hash_lookup_table
{
  struct hjoin_ht *hash_table;	/* copies of the list's tuples (hjoin_lookup_create ()); NULL: the lookups read the list
				 * (a comparison or a value the table cannot take, or a list too large for memory) */
  bool has_null_key;		/* the list holds a NULL, a key the hash table leaves out */
  workmem_area_t wm_area;	/* the hash table's part of the work memory */
  rtmem_query_ctx_t *qctx;	/* holds the hash table's memory, attached while the table lives; NULL: no hash table was
				 * tried */
};

/* the hash of a value: the comparisons and the values it takes */
static bool hash_lookup_type (DB_TYPE type);
static bool hash_lookup_key (const DOMAIN_COMPARE *compare, int side, const DB_VALUE *value, unsigned int *hash_key);
static bool hash_lookup_comparable (const DOMAIN_COMPARE *compare);

/* a node's table */
static int hash_lookup_create_table (THREAD_ENTRY *thread_p, HASH_LOOKUP_INFO *info, QFILE_LIST_ID *list_id,
				     const DOMAIN_COMPARE *compare);
static int hash_lookup_build (THREAD_ENTRY *thread_p, HASH_LOOKUP_TABLE *table, QFILE_LIST_ID *list_id,
			      const DOMAIN_COMPARE *compare);
static void hash_lookup_destroy_table (HASH_LOOKUP_TABLE *table);

/*
 * hash_lookup_type () - whether hash_lookup_key () hashes the values of a type as their comparison compares them
 *   return: true for such a type
 *   type(in): the type a comparison compares in
 *
 * Behavior:
 *   The types of one hash type (domain_hash_type ()) that domain_hashable () takes whatever their domains: numbers,
 *   bit strings, dates and times, strings (hash_lookup_key () checks the collation).
 *
 * Reason:
 *   The domains of the comparison's two sides are not known here, so domain_hashable_resolve () is not asked; a
 *   comparison here gives the type it compares in. The types left out (JSON, OBJECT, ENUM, collections) are those whose
 *   hash follows their comparison only between some domains or that a list does not hold.
 */
static bool
hash_lookup_type (DB_TYPE type)
{
  switch (domain_hash_type (type))
    {
    case DB_TYPE_NUMERIC:
    case DB_TYPE_DOUBLE:
    case DB_TYPE_VARCHAR:
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPTZ:
    case DB_TYPE_TIMESTAMPLTZ:
    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMETZ:
    case DB_TYPE_DATETIMELTZ:
      return true;
    default:
      return false;
    }
}

/*
 * hash_lookup_comparable () - whether the hash can answer for a comparison
 *   return: true for a comparison the hash follows
 *   compare(in): the comparison of a lookup's item with the list's column
 *
 * Behavior:
 *   The comparison compares the two values as they are or converts each once, in a type hash_lookup_type () takes.
 *
 * Reason:
 *   A string brought to an ENUM's codeset is left out: hash_lookup_key () converts by conv and target alone.
 */
static bool
hash_lookup_comparable (const DOMAIN_COMPARE *compare)
{
  if (compare == NULL)
    {
      /* the caller reads the list */
      assert (false);
      return false;
    }

  return (compare->method == DOMAIN_COMPARE_DIRECT || compare->method == DOMAIN_COMPARE_CONVERT)
	 && compare->codeset_side < 0 && compare->cmp != NULL && hash_lookup_type (compare->cmp->id);
}

/*
 * hash_lookup_key () - get the hash key of a comparison side's value
 *   return: false if the conversion fails or the value is not of the type the comparison compares in
 *   compare(in): the comparison
 *   side(in): 0 the row's item, 1 a list value
 *   value(in): the value
 *   hash_key(out): the hash key
 *
 * Behavior:
 *   - The value is converted as the comparison converts that side, and hashed in the type the comparison compares it
 *     in: values the comparison finds equal get one hash key.
 *   - mht_valhash64 () hashes it, so values the comparison finds equal get one hash key: a number by its value, -0.0 and
 *     0.0 alike, a NUMERIC whatever its precision and scale, a string by its collation without the trailing pad.
 *   - A string must be of the comparison's collation. CHAR and VARCHAR hash alike.
 *
 * Steps:
 *   Step 1: convert the value as the comparison converts that side.
 *   Step 2: check that it is of the type the comparison compares in, a string of the comparison's collation.
 *   Step 3: hash it.
 */
static bool
hash_lookup_key (const DOMAIN_COMPARE *compare, int side, const DB_VALUE *value, unsigned int *hash_key)
{
  DB_VALUE converted;
  const DB_VALUE *compared = value;
  DB_TYPE type;
  bool in_compare_type, hashed = false;

  assert (compare != NULL && compare->cmp != NULL);
  assert (side == 0 || side == 1);
  assert (value != NULL);
  assert (hash_key != NULL);

  /* Step 1: the value as the comparison converts it */
  db_make_null (&converted);
  if (compare->conv[side] != NULL)
    {
      if (tp_value_convert (compare->conv[side], compare->target[side], value, &converted) != DOMAIN_COMPATIBLE)
	{
	  /* the caller reads the list, whose comparison reports the conversion error as the list scan does */
	  pr_clear_value (&converted);
	  if (er_errid () != ER_INTERRUPTED)
	    {
	      er_clear ();
	    }
	  return false;
	}
      compared = &converted;
    }

  /* Step 2: the type the comparison compares in */
  type = DB_VALUE_DOMAIN_TYPE (compared);
  if (TP_IS_CHAR_TYPE (compare->cmp->id))
    {
      in_compare_type = TP_IS_CHAR_TYPE (type) && db_get_string_collation (compared) == compare->collation;
    }
  else
    {
      /* a number is hashed by its value in any of its types (domain_hash_type ()): an INTEGER value of a NUMERIC
       * comparison, which compares both sides as they are, hashes as the NUMERIC it equals */
      in_compare_type = (domain_hash_type (type) == domain_hash_type (compare->cmp->id));
    }

  /* Step 3: the hash key */
  if (in_compare_type)
    {
      *hash_key = mht_foldhash64_to_32 (mht_valhash64 (compared));
      hashed = true;
    }

  pr_clear_value (&converted);
  return hashed;
}

/*
 * hash_lookup_create_table () - make the node's table over its list for a comparison
 *   return: error code
 *   thread_p(in): thread entry
 *   info(in/out): the node's hash lookup info: it gets the table, and a traced query adds the build's time and the
 *		    table's method to its stats
 *   list_id(in): the subquery's list
 *   compare(in): the comparison of the lookup that makes the table
 *
 * Behavior:
 *   - The table gets a hash table only for a list whose pages fit in memory and a comparison hash_lookup_comparable ()
 *     takes. Without one the lookups read the list.
 *   - A build that fails reads the list too, as a hash join falls back to a simpler method. Only an interrupt, or memory
 *     refused to the statement, is an error.
 *
 * Steps:
 *   Step 1: allocate the table, with no hash table.
 *   Step 2: leave a list that does not fit in memory or a comparison hash_lookup_comparable () refuses with no hash
 *           table.
 *   Step 3: build the hash table, and record its time and method for a traced query.
 *   Step 4: give the table to the node; a build that failed reads the list too.
 *
 * Reason:
 *   - The table is not in the thread's private heap: a parallel aptr worker may build it for a subquery whose XASL
 *     another thread clears, and a block of a thread's private heap is freed only by that thread. The table's hash
 *     table is in the query's context, whose memory any thread of the query frees (hjoin_lookup_create ()).
 *   - A table spilled to a file, as a hash join spills its build, answers a lookup only after reading the file back:
 *     that costs more than reading the list for a few lookups.
 *   - A term's comparison stays for the execution, so the later lookups of a table without a hash table keep reading
 *     the list without building again.
 */
static int
hash_lookup_create_table (THREAD_ENTRY *thread_p, HASH_LOOKUP_INFO *info, QFILE_LIST_ID *list_id,
			  const DOMAIN_COMPARE *compare)
{
  UINT64 mem_limit = (UINT64) prm_get_bigint_value (PRM_ID_MAX_HASH_LIST_SCAN_SIZE);
  HASH_LOOKUP_TABLE *table;
  int error = NO_ERROR;

  assert (info != NULL && info->table == NULL);
  assert (list_id != NULL);
  assert (compare != NULL);

  const bool on_trace = thread_is_on_trace (thread_p);
  TSC_TICKS start_tick = { 0 };

  /* Step 1: the table */
  table = (HASH_LOOKUP_TABLE *) malloc (sizeof (HASH_LOOKUP_TABLE));
  if (table == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (HASH_LOOKUP_TABLE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* no hash table */
  memset (table, 0, sizeof (HASH_LOOKUP_TABLE));

  /* Step 2: the lookups read the list */
  if (list_id->tuple_cnt <= 0 || (UINT64) list_id->page_cnt * DB_PAGESIZE > mem_limit
      || !hash_lookup_comparable (compare))
    {
      info->table = table;
      return NO_ERROR;
    }

  /* Step 3: the hash table */
  table->qctx = qmgr_get_query_ctx (thread_p, list_id->query_id);
  assert (table->qctx != NULL);
  rtmem_qctx_attach (table->qctx);
  /* at least 256 KB, as a hash join gets, so that a small list has a hash table when other queries hold the memory */
  const size_t floor_bytes = MIN ((size_t) mem_limit, (size_t) (256 * 1024));
  mem_limit = workmem_area_acquire (&table->wm_area, true, false, floor_bytes, (size_t) mem_limit,
				    rtmem_heap_get_account (thread_p->private_heap_id));

  if (on_trace)
    {
      tsc_getticks (&start_tick);
    }

  if ((UINT64) list_id->page_cnt * DB_PAGESIZE <= mem_limit)
    {
      error = hash_lookup_build (thread_p, table, list_id, compare);
    }
  if (table->hash_table != NULL)
    {
      workmem_area_finish_growth (&table->wm_area);
    }
  else
    {
      workmem_area_release (&table->wm_area);
    }

  if (on_trace)
    {
      TSC_TICKS end_tick;
      TSCTIMEVAL tv_diff;

      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
      TSC_ADD_TIMEVAL (info->stats.build_time, tv_diff);

      if (table->hash_table != NULL)
	{
	  info->stats.hash_method = HASH_METH_IN_MEM;
	}
    }

  /* Step 4: the node's table */
  info->table = table;

  if (error != NO_ERROR)
    {
      if (error == ER_INTERRUPTED || er_errid () == ER_INTERRUPTED)
	{
	  return ER_INTERRUPTED;
	}
      if (rtmem_heap_must_fail (thread_p->private_heap_id))
	{
	  /* the statement was refused memory */
	  return error;
	}

      /* the lookups read the list */
      er_clear ();
    }

  return NO_ERROR;
}

/*
 * hash_lookup_build () - build the hash table over the list's values for a comparison
 *   return: error code
 *   thread_p(in): thread entry
 *   table(in/out): the table, with no hash table yet
 *   list_id(in): the subquery's list
 *   compare(in): the comparison of the lookup that makes the table
 *
 * Behavior:
 *   - The hash table keeps a copy of each tuple (hjoin_lookup_insert ()).
 *   - The list's NULLs are not in the hash table; has_null_key records them.
 *   - The table keeps no hash table when a value has no hash, the hash table outgrows its work memory or the build fails.
 *
 * Steps:
 *   Step 1: open a scan of the list and create the hash table.
 *   Step 2: put each list value's tuple under the value's hash key.
 *   Step 3: close the scan, and drop the hash table if the build stopped.
 */
static int
hash_lookup_build (THREAD_ENTRY *thread_p, HASH_LOOKUP_TABLE *table, QFILE_LIST_ID *list_id,
		   const DOMAIN_COMPARE *compare)
{
  QFILE_LIST_SCAN_ID list_scan;
  QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE qp_scan;
  DB_VALUE value;
  unsigned int hash_key;
  bool is_null, hashed = true, fits = true;
  int error;

  assert (table != NULL && table->hash_table == NULL);
  assert (list_id != NULL);
  assert (compare != NULL);

  /* Step 1: the scan and the hash table */
  error = qfile_open_list_scan (list_id, &list_scan);
  if (error != NO_ERROR)
    {
      return error;
    }

  table->hash_table = hjoin_lookup_create (table->qctx, list_id->tuple_cnt);
  if (table->hash_table == NULL)
    {
      qfile_close_scan (thread_p, &list_scan);
      ASSERT_ERROR ();
      return er_errid ();
    }

  /* Step 2: each value: a NULL is recorded, a value with no hash key or a table out of memory stops the build */
  while ((qp_scan = qfile_scan_list_next (thread_p, &list_scan, &tuple_record, PEEK)) == S_SUCCESS)
    {
      error = qfile_slot_read_column_value (&tuple_record, 0, list_id->type_list.domp[0], &value, false, &is_null);
      if (error != NO_ERROR)
	{
	  break;
	}
      if (is_null)
	{
	  table->has_null_key = true;
	  continue;
	}

      hashed = hash_lookup_key (compare, 1, &value, &hash_key);
      /* read in place, but a compressed string is decompressed into its own buffer */
      pr_clear_value (&value);
      if (!hashed)
	{
	  break;
	}

      error = hjoin_lookup_insert (table->hash_table, hash_key, tuple_record.tpl);
      if (error != NO_ERROR)
	{
	  break;
	}

      fits = workmem_area_set_used (&table->wm_area, hjoin_lookup_resident_bytes (table->hash_table));
      if (!fits)
	{
	  break;
	}
    }

  if (error == NO_ERROR && hashed && fits && qp_scan != S_END)
    {
      ASSERT_ERROR ();
      error = er_errid ();
    }

  /* Step 3: close the scan; the table holds copies of the tuples */
  qfile_close_scan (thread_p, &list_scan);

  if (error != NO_ERROR || !hashed || !fits)
    {
      hjoin_lookup_destroy (table->hash_table);
      table->hash_table = NULL;
    }

  return error;
}

/*
 * hash_lookup_destroy_table () - free a table hash_lookup_create_table () made
 *   table(in): the table
 */
static void
hash_lookup_destroy_table (HASH_LOOKUP_TABLE *table)
{
  assert (table != NULL);

  if (table->hash_table != NULL)
    {
      hjoin_lookup_destroy (table->hash_table);
    }
  workmem_area_release (&table->wm_area);
  rtmem_qctx_detach (table->qctx);
  free_and_init (table);
}

/*
 * hash_lookup_prepare () - build the hash of the subquery's list as its execution ends
 *   return: error code
 *   thread_p(in): thread entry
 *   subquery(in/out): the subquery whose list list_id is; it owns the hash
 *   list_id(in): the subquery's list
 *   compare(in): the comparison of the subquery's term
 *
 * Behavior:
 *   - A table made by an earlier execution stays until the clear of the subquery's XASL frees it
 *     (hash_lookup_destroy ()): an uncorrelated subquery's list holds the same values.
 *   - A comparison the hash does not answer gets a table with no hash table (hash_lookup_create_table ()).
 */
int
hash_lookup_prepare (THREAD_ENTRY *thread_p, xasl_node *subquery, QFILE_LIST_ID *list_id, const DOMAIN_COMPARE *compare)
{
  HASH_LOOKUP_INFO *info;

  assert (subquery != NULL && list_id != NULL && compare != NULL);

  /* the unpack makes it with the subquery's term (stx_register_hash_lookup ()) */
  info = subquery->hash_lookup_info;
  assert (info != NULL);

  if (info->table == NULL && info->lent == NULL)
    {
      return hash_lookup_create_table (thread_p, info, list_id, compare);
    }

  return NO_ERROR;
}

/*
 * hash_lookup_get () - get the hash that answers a lookup of the subquery's list
 *   subquery(in): the subquery whose list list_id is
 *   list_id(in): the subquery's list
 *   cursor(out): the lookup's walk of the table; its table is NULL without a hash table: the caller reads the list
 */
void
hash_lookup_get (xasl_node *subquery, QFILE_LIST_ID *list_id, HASH_LOOKUP_CURSOR *cursor)
{
  const HASH_LOOKUP_INFO *info;
  const struct hash_lookup_table *table;

  assert (subquery != NULL && subquery->hash_lookup_info != NULL);
  assert (list_id != NULL && cursor != NULL);

  /* no table, and a NULL value */
  memset (cursor, 0, sizeof (HASH_LOOKUP_CURSOR));

  info = subquery->hash_lookup_info;
  table = (info->lent != NULL) ? info->lent : info->table;
  if (table == NULL || table->hash_table == NULL)
    {
      return;
    }

  /* the type list; a PX scan worker's list is a copy of the leader's (inject_precomp_into_clone ()), whose type list
   * is the leader's too */
  cursor->table = table;
  cursor->type_list = &list_id->type_list;
}

/*
 * hash_lookup_start () - start the list values of an item's hash (hash_lookup_next ())
 *   return: false if the item has no hash in the type its comparison compares it in: the caller reads the list
 *   cursor(in/out): the lookup's walk of the table
 *   compare(in): the lookup's comparison, which compares the item with the list values hash_lookup_next () gives
 *   item(in): the row's item
 *   has_null_key(out): whether the list holds a NULL: a lookup that finds no equal value is UNKNOWN, not FALSE
 */
bool
hash_lookup_start (HASH_LOOKUP_CURSOR *cursor, const DOMAIN_COMPARE *compare, const DB_VALUE *item, bool *has_null_key)
{
  assert (cursor != NULL && cursor->table != NULL && cursor->table->hash_table != NULL);
  assert (compare != NULL && item != NULL && has_null_key != NULL);

  if (!hash_lookup_key (compare, 0, item, &cursor->hash_key))
    {
      /* the caller reads the list: no hash_lookup_end () follows */
      return false;
    }

  *has_null_key = cursor->table->has_null_key;
  hjoin_lookup_start (cursor->table->hash_table, cursor->hash_key, &cursor->iter);
  return true;
}

/*
 * hash_lookup_next () - get the next list value of the item's hash
 *   return: S_SUCCESS, S_END or S_ERROR
 *   cursor(in/out): the lookup's walk of the table
 *   value(out): the list value, read in place; it holds until the next call
 */
SCAN_CODE
hash_lookup_next (HASH_LOOKUP_CURSOR *cursor, DB_VALUE **value)
{
  QFILE_TUPLE tpl;
  bool is_null;

  if (cursor == NULL || cursor->table == NULL || cursor->table->hash_table == NULL || value == NULL)
    {
      assert_release_error (false);
      return S_ERROR;
    }

  /* the next tuple of the item's hash key, owned by the table */
  tpl = hjoin_lookup_next (&cursor->iter, cursor->hash_key);
  if (tpl == NULL)
    {
      return S_END;
    }
  qfile_slot_set_tuple_ptr_and_layout (&cursor->tuple_record, tpl, 0, cursor->type_list);

  /* the tuple's list value */
  pr_clear_value (&cursor->value);
  if (qfile_slot_read_column_value (&cursor->tuple_record, 0, cursor->type_list->domp[0], &cursor->value, false,
				    &is_null) != NO_ERROR)
    {
      /* a failed read may have freed what it left in the value */
      db_make_null (&cursor->value);
      return S_ERROR;
    }

  /* the list's NULLs are not in the table */
  assert (!is_null);

  *value = &cursor->value;
  return S_SUCCESS;
}

/*
 * hash_lookup_end () - end the list values of an item
 *   cursor(in/out): the lookup's walk of the table
 *
 * Reason:
 *   A compressed string is decompressed into the value's own buffer, which the item's last value holds.
 */
void
hash_lookup_end (HASH_LOOKUP_CURSOR *cursor)
{
  assert (cursor != NULL);

  pr_clear_value (&cursor->value);
}

/*
 * hash_lookup_bind_clone () - lend the leader's table to a PX scan worker's clone of the subquery
 *   return: error code
 *   clone(in/out): the clone, whose term reads the leader's list
 *   leader(in): the leader's node, which built the hash as it executed the subquery (eval_hash_lookup_prepare ())
 *
 * Behavior:
 *   - The clone gives the table back with hash_lookup_unbind_clone ().
 *   - A leader with no hash lends none: it has none only when its term looks nothing up (eval_hash_lookup_prepare ()),
 *     and the clone's term is the same term.
 */
int
hash_lookup_bind_clone (xasl_node *clone, const xasl_node *leader)
{
  HASH_LOOKUP_INFO *clone_info;
  HASH_LOOKUP_TABLE *leader_table;

  if (clone == NULL || leader == NULL)
    {
      assert_release_error (false);
      return er_errid ();
    }

  leader_table = (leader->hash_lookup_info != NULL) ? leader->hash_lookup_info->table : NULL;
  if (leader_table == NULL)
    {
      return NO_ERROR;
    }

  /* the clone's unpack made it with the clone's term, the same term as the leader's (stx_register_hash_lookup ()) */
  clone_info = clone->hash_lookup_info;
  if (clone_info == NULL)
    {
      assert_release_error (false);
      return er_errid ();
    }

  assert (clone_info->table == NULL && clone_info->lent == NULL);
  clone_info->lent = leader_table;

  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;
}

/*
 * hash_lookup_unbind_clone () - give back the leader's table a clone borrowed, free the clone's own and clear its stats
 *   clone(in/out): the clone, which has no table and no stats after
 *
 * Reason:
 *   - A clone the leader lent no table may have built its own.
 *   - The clone's clear does not reach a subquery of an enclosing block (precomp_parent), whose table would stay
 *     on the cached clone for its next execution.
 *   - Its stats, merged into the leader's node by now, would stay as well, and a later job that walks the whole clone
 *     (xasl_merge_stats ()) would merge them again.
 */
void
hash_lookup_unbind_clone (xasl_node *clone)
{
  if (clone != NULL && clone->hash_lookup_info != NULL)
    {
      clone->hash_lookup_info->lent = NULL;
      hash_lookup_clear_stats (clone);
    }

  hash_lookup_destroy (clone);
}

/*
 * hash_lookup_destroy () - free the subquery node's table
 *   subquery(in/out): the subquery node, which has no table after; NULL, or one with none, is left as it is
 *
 * Reason:
 *   It is called before the subquery's list is cleared (qexec_clear_xasl (), qexec_clear_xasl_for_parallel_aptr ()):
 *   the table must not outlive the list, which a later execution fills again.
 */
void
hash_lookup_destroy (xasl_node *subquery)
{
  if (subquery == NULL || subquery->hash_lookup_info == NULL || subquery->hash_lookup_info->table == NULL)
    {
      return;
    }

  hash_lookup_destroy_table (subquery->hash_lookup_info->table);
  subquery->hash_lookup_info->table = NULL;
}

/*
 * hash_lookup_merge_stats () - merge the stats of a PX scan worker's clone of a subquery into the leader's node
 *   leader(in/out): the leader's node (xasl_merge_stats ())
 *   clone(in): the clone
 */
void
hash_lookup_merge_stats (xasl_node *leader, const xasl_node *clone)
{
  const HASH_LOOKUP_STATS *clone_stats;
  HASH_LOOKUP_STATS *leader_stats;

  assert (leader != NULL && clone != NULL);

  if (clone->hash_lookup_info == NULL)
    {
      return;
    }

  clone_stats = &clone->hash_lookup_info->stats;
  if (clone_stats->hash_method == HASH_METH_NOT_USE && clone_stats->read_rows == 0)
    {
      return;
    }

  /* the leader's unpack made it with the same term as the clone's (stx_register_hash_lookup ()) */
  assert (leader->hash_lookup_info != NULL);

  leader_stats = &leader->hash_lookup_info->stats;

  /* the workers' lookup times as a parallel hash join's probe times: their range, while the counts add up */
  if (leader_stats->num_parallel_threads == 0
      || timercmp (&clone_stats->elapsed_time, &leader_stats->elapsed_time_min, <))
    {
      leader_stats->elapsed_time_min = clone_stats->elapsed_time;
    }
  if (leader_stats->num_parallel_threads == 0
      || timercmp (&clone_stats->elapsed_time, &leader_stats->elapsed_time_max, >))
    {
      leader_stats->elapsed_time_max = clone_stats->elapsed_time;
    }
  leader_stats->num_parallel_threads++;

  TSC_ADD_TIMEVAL (leader_stats->build_time, clone_stats->build_time);
  leader_stats->read_rows += clone_stats->read_rows;
  leader_stats->read_keys += clone_stats->read_keys;
  leader_stats->qualified_rows += clone_stats->qualified_rows;
  if (clone_stats->hash_method != HASH_METH_NOT_USE)
    {
      leader_stats->hash_method = clone_stats->hash_method;
    }
}
