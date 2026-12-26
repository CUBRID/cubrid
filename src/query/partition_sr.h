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
 * Partition pruning on server
 */

#ifndef _PARTITION_SR_H_
#define _PARTITION_SR_H_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "heap_file.h"
#include "thread_compat.hpp"

#include <atomic>

// forward definition
struct access_spec_node;
struct xasl_node;
struct func_pred;
struct func_pred_unpack_info;
struct val_descr;
struct xasl_unpack_info;

// *INDENT-OFF*
namespace cubquery
{
  struct hierarchy_aggregate_helper;
}
using HIERARCHY_AGGREGATE_HELPER = cubquery::hierarchy_aggregate_helper;
// *INDENT-ON*

/* object for caching objects used in multi row modify statements for each partition */
typedef struct pruning_scan_cache PRUNING_SCAN_CACHE;
struct pruning_scan_cache
{
  HEAP_SCANCACHE scan_cache;	/* cached partition heap info */
  bool is_scan_cache_started;	/* true if cache has been started */
  func_pred_unpack_info *func_index_pred;	/* an array of function indexes cached for repeated evaluation */
  int n_indexes;		/* number of indexes */
};

/* linked list for caching PRUNING_SCAN_CACHE objects in the pruning context */
typedef struct scancache_list SCANCACHE_LIST;
struct scancache_list
{
  SCANCACHE_LIST *next;
  PRUNING_SCAN_CACHE scan_cache;
};

/* range or list partitions ordered by their values (partition.c) */
typedef struct partition_lookup PARTITION_LOOKUP;

typedef struct partition_pred PARTITION_PRED;

typedef struct pruning_context PRUNING_CONTEXT;
struct pruning_context
{
  THREAD_ENTRY *thread_p;	/* current thread */
  OID root_oid;			/* OID of the root class */
  REPR_ID root_repr_id;		/* root class representation id */
  access_spec_node *spec;	/* class to prune */
  val_descr *vd;		/* value descriptor */
  DB_PARTITION_TYPE partition_type;	/* hash, range, list */

  OR_PARTITION *partitions;	/* partitions array */
  OR_PARTITION *selected_partition;	/* if a request was made on a partition rather than on the root class, this
					 * holds the partition info */
  SCANCACHE_LIST *scan_cache_list;	/* caches for partitions affected by the query using this context */
  int count;			/* number of partitions */

  xasl_unpack_info *fp_cache_context;	/* unpacking info */
  func_pred *partition_pred;	/* partition predicate */
  struct partition_cache_entry *cache_entry;	/* the partition cache entry this context was read from, or NULL */
  PARTITION_PRED *pooled_pred;	/* partition_pred was taken from pred_slots and goes back to them, or NULL */
  TRANID pred_trid;		/* the transaction that took pooled_pred: its lock keeps cache_entry */
  /* *INDENT-OFF* */
  std::atomic<PARTITION_PRED *> *pred_slots;	/* the slots of cache_entry for this thread */
  /* *INDENT-ON* */
  int attr_position;		/* attribute position in index key */
  ATTR_ID attr_id;		/* id of the attribute which defines the partitions */
  HEAP_CACHE_ATTRINFO attr_info;	/* attribute info cache for the partition expression */
  int error_code;		/* error encountered during pruning */

  int pruning_type;		/* The type of the class for which this context was loaded. DB_PARTITIONED_CLASS,
				 * DB_PARTITION_CLASS */
  bool is_attr_info_inited;
  bool is_from_cache;		/* true if this context is cached */
  bool use_join_values;		/* a join term's outer value (TYPE_CONSTANT) prunes: partition_prune_spec_for_row () */
  bool key_value_cached;	/* the partition expression's attribute holds the value it is evaluated on
				 * (partition_prune_for_function ()) */
  xasl_node *row_xasl;		/* the scan pruned per outer row: its values and those of the scans after it are
				 * not read yet for the row (partition_prune_spec_for_row ()) */
  const PARTITION_LOOKUP *lookup;	/* CBRD-28861: range or list partitions ordered by their values, or NULL: the
					 * cache entry's or one built for this context's own partitions */
  bool owns_lookup;		/* lookup was built for this context, which frees it */
  int lookup_searches;		/* searches before a context that owns its partitions builds lookup;
				 * -1: it failed to build one */
};

extern void partition_init_pruning_context (PRUNING_CONTEXT * pinfo);

extern int partition_load_pruning_context (THREAD_ENTRY * thread_p, const OID * class_oid, int pruning_type,
					   PRUNING_CONTEXT * pinfo);
extern int partition_load_pruning_context_of_locked_class (THREAD_ENTRY * thread_p, const OID * class_oid,
							   int pruning_type, PRUNING_CONTEXT * pinfo);

extern void partition_clear_pruning_context (PRUNING_CONTEXT * pinfo);

extern int partition_cache_init (THREAD_ENTRY * thread_p);

extern void partition_cache_finalize (THREAD_ENTRY * thread_p);

extern void partition_decache_class (THREAD_ENTRY * thread_p, const OID * class_oid);

extern PRUNING_SCAN_CACHE *partition_get_scancache (PRUNING_CONTEXT * pcontext, const OID * partition_oid);

extern PRUNING_SCAN_CACHE *partition_new_scancache (PRUNING_CONTEXT * pcontext);

extern int partition_prune_spec (THREAD_ENTRY * thread_p, val_descr * vd, access_spec_node * access_spec);

extern int partition_prune_spec_for_row (THREAD_ENTRY * thread_p, val_descr * vd, xasl_node * xasl,
					 access_spec_node * spec);

extern void partition_clear_spec_row_pruning (access_spec_node * spec);

/* *INDENT-OFF* */
extern int partition_prune_insert (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * recdes,
				   HEAP_SCANCACHE * scan_cache, PRUNING_CONTEXT * pcontext, int op_type,
				   OID * pruned_class_oid, HFID * pruned_hfid, OID * superclass_oid,
                                const heap_pending_record *pending = nullptr);
extern int partition_prune_insert_attr_info (THREAD_ENTRY * thread_p, const OID * class_oid,
					     HEAP_CACHE_ATTRINFO * attr_info, PRUNING_CONTEXT * pcontext,
					     int pruning_type, OID * pruned_class_oid, HFID * pruned_hfid);

extern int partition_load_uncached_pruning_context (THREAD_ENTRY * thread_p, const OID * class_oid,
						    int *pruning_type, PRUNING_CONTEXT * pinfo);
extern int partition_check_record_for_partition (PRUNING_CONTEXT * pcontext, const OID * class_oid, RECDES * recdes,
                                                 const heap_pending_record *pending = nullptr);
extern int partition_find_partition_for_load (PRUNING_CONTEXT * pcontext, RECDES * recdes,
                                              const heap_pending_record *pending, int first_pos, int *partition_pos);
extern int partition_find_partition_for_load_attr_info (PRUNING_CONTEXT * pcontext, HEAP_CACHE_ATTRINFO * attr_info,
							int *partition_pos);

extern int partition_prune_update (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * recdes,
				   PRUNING_CONTEXT * pcontext, int pruning_type, OID * pruned_class_oid,
				   HFID * pruned_hfid, OID * superclass_oid,
                                const heap_pending_record *pending = nullptr);

/* *INDENT-ON* */
extern int partition_prune_unique_btid (PRUNING_CONTEXT * pcontext, DB_VALUE * key, OID * class_oid, HFID * class_hfid,
					BTID * btid);

extern int partition_get_partition_oids (THREAD_ENTRY * thread_p, const OID * class_oid, OID ** partition_oids,
					 int *count);

extern int partition_load_aggregate_helper (PRUNING_CONTEXT * pcontext, access_spec_node * spec, int pruned_count,
					    BTID * root_btid, HIERARCHY_AGGREGATE_HELPER * helper);
#if 0
extern int partition_is_global_index (THREAD_ENTRY * thread_p, PRUNING_CONTEXT * contextp, OID * class_oid, BTID * btid,
				      BTREE_TYPE * btree_typep, int *is_global_index);
#endif

extern int partition_find_root_class_oid (THREAD_ENTRY * thread_p, const OID * class_oid, OID * super_oid);

extern int partition_prune_partition_index (PRUNING_CONTEXT * pcontext, DB_VALUE * key, OID * class_oid,
					    BTID * btid, int *position);

#endif /* _PARTITION_SR_H_ */
