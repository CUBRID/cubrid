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

//
// query_aggregate - interface for executing aggregate function during queries
//

#ifndef _QUERY_AGGREGATE_HPP_
#define _QUERY_AGGREGATE_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Wrong module
#endif // not server and not SA mode

#include "external_sort.h"    // SORTKEY_INFO
#include "query_list.h"
#include "storage_common.h"
#include "work_memory.h"   // AGGREGATE_HASH_STATE, SCAN_CODE
#include "db_function.hpp"  // FUNC_CODE
#include "heap_file.h"

#include <vector>

// forward definitions
struct db_value;
struct tp_domain;
struct val_descr;
struct agg_group_slab;
struct qexec_gby_spill;

namespace cubxasl
{
  struct aggregate_accumulator;
  struct aggregate_accumulator_domain;
  struct aggregate_list_node;
} // namespace cubxasl

namespace cubquery
{
  /* aggregate evaluation hash value */
  struct aggregate_hash_value
  {
    INT64 tuple_count;		/* # of tuples aggregated in structure (a partial result spilled to a list carries it as a BIGINT) */
    int func_count;		/* # of functions (i.e. accumulators) */
    cubxasl::aggregate_accumulator *accumulators;	/* function accumulators */
    qfile_tuple_record first_tuple;	/* first aggregated tuple */
  };

  /* aggregate evaluation hash key */
  struct aggregate_hash_key
  {
    int val_count;		/* key size */
    bool free_values;		/* true if values need to be freed */
    db_value **values;		/* value array */
    const tp_domain **compares;	/* the context's key_compares (NULL: the values compare): the keys mht compares
				 * carry them */
    unsigned int hash;		/* qdata_hash_agg_hkey (key), set for a key looked up in the table and carried by
				 * the copies the table holds; the table and a group's spill (qexec_gby_spill_group ())
				 * read it.  Other keys (rebuilt or loaded) leave it stale */
  };

  /* A key value of a fixed-width type (qdata_key_type_in_cell ()), as a group keeps it: an integer or a date and time
   * type as a 64-bit integer, a FLOAT or a DOUBLE as its own bits.  A NULL's bits are 0. */
  struct agg_key_cell
  {
    UINT64 bits;
    bool is_null;
  };

  /* a key column of a row the page batch looks up (expr_batch_key_load ()) */
  struct agg_key_column
  {
    DB_TYPE type;
    int size;
    int unpacked_size;		/* the string's own size when str is its compressed form, else 0 */
    const char *str;		/* the size bytes of a string or a NUMERIC in the record, or NULL */
    bool stored;		/* str is the stored form of the value: a compressed string, a NUMERIC with its header */
    const char *disk;		/* the column of str in the record, its disk_size bytes */
    int disk_size;
    const tp_domain *domain;	/* of str */
    agg_key_cell cell;		/* of a type in a cell */
    db_value value;		/* of any other column without str */
    UINT64 hash;		/* mht_valhash64 () of the value, or with stored a hash of str */
  };

  /* A group in the table's slab: this header, its key's cells and values, then the accumulators, the values and the
   * first tuple the slab's layout gives it (agg_group_slab) */
  struct agg_group
  {
    unsigned int hash;		/* its key's */
    unsigned int gid;		/* its number in the table */
    INT64 tuple_count;		/* the rows aggregated into it */
    int own_bytes;		/* what it holds outside the block, as the table counted it last */
    int batch_mark;		/* the page batch GROUP BY node's flush numbers its groups through this; valid only when
				 * the flush's own array points back at the group (qexec_batch_gby_flush ()) */
    int tuple_size;		/* the first tuple's bytes, 0: none */
    bool ref;			/* the group took a row since the eviction last passed it */
    bool tuple_outside;		/* the first tuple did not fit the block */
  };

  struct agg_slot
  {
    unsigned int hash;
    unsigned int gid1;		/* the group's number + 1, 0: empty */
  };

  /* The groups of a hash GROUP BY, which the row path and the page batch look up alike: open addressing over slots,
   * and a directory of the groups by number.  Numbers follow the groups' creation until a freed one is taken again.
   * One thread makes, uses and frees a table. */
  struct agg_group_table
  {
    agg_group_slab *slab;	/* its groups' blocks, or NULL before the first one */
    agg_slot *slots;
    unsigned int mask;		/* the slots less one */
    unsigned int n_groups;
    UINTPTR **dir;		/* by number, in pieces that stay where they are when it grows: the group, or for a free
				 * number (its next free one + 1) * 2 + 1 */
    unsigned int n_dir;
    unsigned int n_pieces;
    unsigned int cap_pieces;
    unsigned int free_gid1;	/* the first free number + 1, or 0 */
    unsigned int hand;		/* the number the eviction looks at next */
    UINT64 own_bytes;		/* what the groups hold outside their blocks */
    agg_slot *packed;		/* by the bytes of keys with a stored column, groups that may have them, or NULL;
				 * nothing is taken out when a group goes, so an entry is checked against its group */
    unsigned int packed_mask;	/* its slots less one */
  };

  const unsigned int AGG_GROUP_DIR_BITS = 8;	/* a directory piece's numbers */
  const unsigned int AGG_GROUP_DIR_PIECE = 1U << AGG_GROUP_DIR_BITS;

  /* the registers of a hash GROUP BY's distinct-key sketch (HyperLogLog, about 3% error) */
#define QDATA_KEY_SKETCH_REGS (1024)

  struct aggregate_hash_context
  {
    /* hash table stuff */
    agg_group_table *hash_table;	/* memory hash table for hash aggregate eval */
    aggregate_hash_key *temp_key;	/* temporary key used for fetch */
    AGGREGATE_HASH_STATE state;	/* state of hash aggregation */
    tp_domain **key_domains;	/* hash key domains */
    const tp_domain **key_compares;	/* per key column, the domain its values compare in (g_hk_compares), NULL
					 * when a key's domain leaves its values' type to the data */
    cubxasl::aggregate_accumulator_domain **accumulator_domains;	/* accumulator domains */

    /* runtime statistics stuff */
    INT64 group_count;		/* groups processed in hash table */
    INT64 tuple_count;		/* tuples processed in hash table (one table can take more than 2^31 rows) */
    INT64 evictions;		/* groups the table let go at its budget */
    bool early_checked;		/* the table once took the part of its budget at which nearly unique keys are given up */
    bool batch_pending;		/* the page batch holds rows of groups it looked up: no group may be freed */

    /* partial list file stuff */
    SCAN_CODE part_scan_code;	/* scan status of partial list file */
    qfile_list_id *part_list_id;	/* list with partial accumulators */
    qfile_list_id *sorted_part_list_id;	/* sorted list with partial acc's */
    qfile_list_scan_id part_scan_id;	/* scan on partial list */
    db_value *temp_dbval_array;	/* temporary array of dbvalues, used for saving entries to list files */

    /* partial list file sort stuff */
    QFILE_TUPLE_RECORD input_tuple;	/* tuple record used while sorting */
    SORTKEY_INFO sort_key;	/* sort key for partial list */
    RECDES tuple_recdes;		/* tuple recdes */
    aggregate_hash_key *curr_part_key;	/* current partial key */
    aggregate_hash_key *temp_part_key;	/* temporary partial key */
    aggregate_hash_value *curr_part_value;	/* current partial value */
    aggregate_hash_value *temp_part_value;	/* temporary partial value */
    int sorted_count;

    struct agg_group_slab *slab;	/* the groups' blocks (qdata_slab_new_group ()), or NULL */
    workmem_area_t wm_area;	/* tunable work memory reservation for hash GROUP BY */
    /* distinct keys the table saw (qdata_key_sketch_*): what hashing the leftovers would fold them to
     * (qexec_gby_hash_merge ()); a parallel scan's workers merge theirs into the leader's */
    unsigned char key_sketch[QDATA_KEY_SKETCH_REGS];
    bool key_sketch_partial;	/* rows went by the table (it stopped taking them): the sketch missed some keys */

    /* the lists the table lets its groups go to by their keys' partitions (qexec_gby_spill_check ()); NULL where
     * the leftovers cannot be folded by partition (qexec_gby_spill_init ()) */
    struct qexec_gby_spill *spill;
  };


  struct hierarchy_aggregate_helper
  {
    BTID *btids;			/* hierarchy indexes */
    HFID *hfids;			/* HFIDs for classes in the hierarchy */
    int count;			/* number of classes in the hierarchy */
  };
} // namespace cubquery

// legacy aliases
using AGGREGATE_HASH_VALUE = cubquery::aggregate_hash_value;
using AGGREGATE_HASH_KEY = cubquery::aggregate_hash_key;
using AGG_GROUP = cubquery::agg_group;
using AGG_KEY_COLUMN = cubquery::agg_key_column;
using AGGREGATE_HASH_CONTEXT = cubquery::aggregate_hash_context;
using HIERARCHY_AGGREGATE_HELPER = cubquery::hierarchy_aggregate_helper;

int qdata_initialize_aggregate_list (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list,
				     QUERY_ID query_id, const struct val_descr *vd);
int qdata_aggregate_accumulator_to_accumulator (cubthread::entry *thread_p, cubxasl::aggregate_accumulator *acc,
    cubxasl::aggregate_accumulator_domain *acc_dom, FUNC_CODE func_type,
    tp_domain *func_domain, cubxasl::aggregate_accumulator *new_acc);
int qdata_copy_to_accumulator (const cubxasl::aggregate_accumulator_domain *acc_dom, const DB_VALUE *value,
			       DB_VALUE *acc_value, bool is_acc_to_acc);
void qdata_link_shared_accumulators (cubxasl::aggregate_list_node *agg_list, const val_descr *vd);
void qdata_link_shared_accumulators_by_cell (cubxasl::aggregate_list_node *agg_list, const val_descr *vd);
struct expr_prog;
struct expr_batch_plan;
struct expr_batch;
expr_prog *qdata_agg_operand_prog_ensure (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
    val_descr *val_desc_p);
int qdata_evaluate_aggregate_batch (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
				    val_descr *val_desc_p, expr_batch_plan *plan, const expr_batch *batch,
				    bool skip_optimized, cubxasl::aggregate_accumulator *alt_acc_list,
				    const short *acc_cells = NULL);
int qdata_evaluate_aggregate_scatter (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p,
				      expr_batch_plan *plan, const expr_batch *batch, const int *rows,
				      cubxasl::aggregate_accumulator *const *accs, const short *acc_cells, int n,
				      unsigned char *grown);
/* the aggregate as the blocking node at the end of a chunk chain (expr_batch.h): its state is
 * a QDATA_AGG_CHUNK_STATE */
typedef struct qdata_agg_chunk_state QDATA_AGG_CHUNK_STATE;
struct qdata_agg_chunk_state
{
  cubxasl::aggregate_list_node *agg_list;
  val_descr *vd;
  bool skip_optimized;
};
struct expr_chunk_node;
int qdata_agg_chunk_consume (cubthread::entry *thread_p, struct expr_chunk_node *node, struct expr_batch_plan *plan,
			     struct expr_batch *batch);
int qdata_evaluate_aggregate_list (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list, val_descr *vd,
				   cubxasl::aggregate_accumulator *alt_acc_list, bool use_desc_index,
				   const short *acc_cells = NULL);
int qdata_evaluate_aggregate_optimize (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_ptr, HFID *hfid,
				       OID *partition_cls_oid);
bool qdata_evaluate_aggregate_min_max_finished (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list_p);
int qdata_evaluate_aggregate_hierarchy (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_ptr,
					HFID *root_hfid, BTID *root_btid,
					cubquery::hierarchy_aggregate_helper *helper, const struct val_descr *vd);
int qdata_finalize_aggregate_list (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_list,
				   const struct val_descr *vd);

cubquery::aggregate_hash_key *qdata_alloc_agg_hkey (cubthread::entry *thread_p, int val_cnt, bool alloc_vals,
    const tp_domain **compares);
void qdata_free_agg_hkey (cubthread::entry *thread_p, cubquery::aggregate_hash_key *key);
cubquery::aggregate_hash_value *qdata_alloc_agg_hvalue (cubthread::entry *thread_p, int func_cnt,
    cubxasl::aggregate_list_node *g_agg_list);
void qdata_free_agg_hvalue (cubthread::entry *thread_p, cubquery::aggregate_hash_value *value);
unsigned int qdata_hash_agg_hkey (const void *key);
DB_VALUE_COMPARE_RESULT qdata_agg_hkey_compare (cubquery::aggregate_hash_key *ckey1,
    cubquery::aggregate_hash_key *ckey2, int *diff_pos);
int qdata_agg_hkey_eq (const void *key1, const void *key2);
int qdata_load_agg_hvalue_in_agg_list (cubquery::aggregate_hash_value *value, cubxasl::aggregate_list_node *agg_list,
				       bool copy_vals);
/* A hash GROUP BY's groups as blocks of one size, carved from large chunks: a group's header, its key (a cell or a
 * DB_VALUE a column), the accumulators and values its aggregates need, and a first tuple up to inline_cap bytes -- one
 * allocation, given back to a free list when the table lets the group go (an eviction).  What an aggregate needs is settled once, when the
 * slab is made: one that shares another's accumulator has none (cells[]), COUNT and a SUM/AVG in a typed accumulator
 * have no value, and only the variance family has a second one.  The chunks live as long as the context that made them,
 * so the slab holds the table's peak group count until qexec_free_agg_hash_context (). */
agg_group_slab *qdata_slab_create (cubthread::entry *thread_p, const cubquery::aggregate_hash_key *key,
				   const cubxasl::aggregate_list_node *g_agg_list, int n_funcs, int inline_cap);
void qdata_slab_destroy (cubthread::entry *thread_p, agg_group_slab *slab);
int qdata_slab_new_group (cubthread::entry *thread_p, agg_group_slab *slab, const cubquery::aggregate_hash_key *key,
			  int tuple_size, UINT64 budget, cubquery::agg_group **out_group);
void qdata_slab_free_group (cubthread::entry *thread_p, agg_group_slab *slab, cubquery::agg_group *group);
/* by aggregate, its accumulator's place in a group's block, or -1 */
const short *qdata_slab_cells (const agg_group_slab *slab);
cubxasl::aggregate_accumulator *qdata_group_accumulators (const agg_group_slab *slab, cubquery::agg_group *group);
char *qdata_group_first_tuple (const agg_group_slab *slab, cubquery::agg_group *group);
cubquery::aggregate_hash_value *qdata_group_view (agg_group_slab *slab, cubquery::agg_group *group,
    const qfile_tuple_value_type_list *tuple_layout, cubquery::aggregate_hash_key **key);
cubquery::agg_group_table *qdata_group_table_create (cubthread::entry *thread_p);
void qdata_group_table_clear (cubthread::entry *thread_p, cubquery::agg_group_table *table);
void qdata_group_table_destroy (cubthread::entry *thread_p, cubquery::agg_group_table *table);
cubquery::agg_group *qdata_group_table_find (const cubquery::agg_group_table *table,
    const cubquery::aggregate_hash_key *key);
cubquery::agg_group *qdata_group_table_find_columns (const cubquery::agg_group_table *table,
    const cubquery::agg_key_column *cols, unsigned int hash);
/* the look-up of a key with a stored column (agg_key_column) before it is read as a value */
cubquery::agg_group *qdata_group_table_packed_find (const cubquery::agg_group_table *table,
    const cubquery::agg_key_column *cols, unsigned int hash);
int qdata_group_table_packed_put (cubthread::entry *thread_p, cubquery::agg_group_table *table, UINT64 budget,
				  unsigned int hash, const cubquery::agg_group *group);
int qdata_group_table_put (cubthread::entry *thread_p, cubquery::agg_group_table *table, cubquery::agg_group *group);
void qdata_group_table_remove (cubthread::entry *thread_p, cubquery::agg_group_table *table,
			       cubquery::agg_group *group);
void qdata_group_table_packed_trim (cubthread::entry *thread_p, cubquery::agg_group_table *table, UINT64 budget);
bool qdata_group_table_outgrown (const cubquery::agg_group_table *table, UINT64 budget);
int qdata_group_table_shrink (cubthread::entry *thread_p, cubquery::agg_group_table *table);
void qdata_group_table_measure (cubquery::agg_group_table *table, cubquery::agg_group *group);
UINT64 qdata_group_table_held (const cubquery::agg_group_table *table);
UINT64 qdata_group_table_bytes (const cubquery::agg_group_table *table);
UINT64 qdata_group_table_group_bytes (const cubquery::agg_group_table *table);
UINT64 qdata_group_table_growth (const cubquery::agg_group_table *table, UINT64 budget);

/*
 * qdata_key_type_in_cell () - whether a group keeps the key values of a type in a cell (agg_key_cell)
 *   return: true when it does
 *   type(in): the type
 */
inline bool
qdata_key_type_in_cell (DB_TYPE type)
{
  switch (type)
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
    case DB_TYPE_DATE:
    case DB_TYPE_TIME:
    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_DATETIME:
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
      return true;
    default:
      return false;
    }
}

/*
 * qdata_group_table_at () - the group of a number
 *   return: the group, or NULL for a free number
 *   table(in): the table
 *   gid(in): the number, below n_dir
 */
inline cubquery::agg_group *
qdata_group_table_at (const cubquery::agg_group_table *table, unsigned int gid)
{
  const UINTPTR entry = table->dir[gid >> cubquery::AGG_GROUP_DIR_BITS][gid & (cubquery::AGG_GROUP_DIR_PIECE - 1)];

  return (entry & 1) ? NULL : (cubquery::agg_group *) entry;
}

/* a hash GROUP BY's distinct-key sketch: add a key, merge another sketch in, estimate the distinct keys */
void qdata_key_sketch_add_hashed (unsigned char *regs, unsigned int h);
void qdata_key_sketch_merge (unsigned char *regs, const unsigned char *other);
double qdata_key_sketch_estimate (const unsigned char *regs);
/* CBRD-28181: a sort GROUP BY's COUNT (DISTINCT) values in memory (query_aggregate.cpp) */
bool qdata_distinct_mem_eligible (const val_descr *vd, const cubxasl::aggregate_list_node *agg_p);
void qdata_distinct_mem_clear (cubxasl::aggregate_list_node *agg_p);
void qdata_distinct_mem_free (cubthread::entry *thread_p, cubxasl::aggregate_list_node *agg_p);
/* key_hash: a first column of the key's hash (a hash GROUP BY's spilled partition, CBRD-28181), or NULL */
int qdata_save_agg_hentry_to_list (cubthread::entry *thread_p, cubquery::aggregate_hash_key *key,
				   cubquery::aggregate_hash_value *value, DB_VALUE *temp_dbval_array,
				   qfile_list_id *list_id, const unsigned int *key_hash = NULL);
/* the key's hash an entry saved with one carries in its first column */
unsigned int qdata_agg_hentry_tuple_hash (QFILE_TUPLE tuple, int hdr_size, int type_cnt);
/* the key columns of a partial-list entry (qdata_load_agg_hentry_from_tuple ()) without its accumulators */
int qdata_load_agg_hkey_from_tuple (cubthread::entry *thread_p, QFILE_TUPLE tuple, int hdr_size, int type_cnt,
				    cubquery::aggregate_hash_key *key, tp_domain **key_dom, bool copy);
int qdata_load_agg_hentry_from_tuple (cubthread::entry *thread_p, QFILE_TUPLE tuple, int hdr_size,
				      cubquery::aggregate_hash_key *key,
				      cubquery::aggregate_hash_value *value, tp_domain **key_dom,
				      cubxasl::aggregate_accumulator_domain **acc_dom, unsigned int *key_hash = NULL);
SCAN_CODE qdata_load_agg_hentry_from_list (cubthread::entry *thread_p, qfile_list_scan_id *list_scan_id,
    cubquery::aggregate_hash_key *key, cubquery::aggregate_hash_value *value,
    tp_domain **key_dom, cubxasl::aggregate_accumulator_domain **acc_dom);
int qdata_save_agg_htable_to_list (cubthread::entry *thread_p, cubquery::agg_group_table *hash_table,
				   qfile_list_id *tuple_list_id, qfile_list_id *partial_list_id,
				   db_value *temp_dbval_array);
int qdata_group_concat_first_value (cubthread::entry *thread_p, const struct val_descr *vd,
				    cubxasl::aggregate_list_node *agg_p,
				    db_value *dbvalue);
int qdata_group_concat_value (cubthread::entry *thread_p, const struct val_descr *vd,
			      cubxasl::aggregate_list_node *agg_p,
			      db_value *dbvalue);
tp_domain *qdata_aggregate_list_domain (const struct val_descr *vd, const cubxasl::aggregate_list_node *agg_p);
int qdata_update_agg_interpolation_func_value_and_domain (const struct val_descr *vd,
    cubxasl::aggregate_list_node *agg_p, db_value *val);
int qdata_calculate_aggregate_cume_dist_percent_rank (cubthread::entry *thread_p,
    cubxasl::aggregate_list_node *agg_p,
    struct val_descr *val_desc_p);

#endif // _QUERY_AGGREGATE_HPP_
