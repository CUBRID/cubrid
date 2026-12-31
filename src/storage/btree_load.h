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
 * btree_load.h: Contains private information of B+tree Module
 */

#ifndef _BTREE_LOAD_H_
#define _BTREE_LOAD_H_

#ident "$Id$"

#include <assert.h>
#include <stddef.h>
#include <atomic>

#include "btree.h"
#include "dbtype.h"
#include "object_representation_constants.h"
#include "error_manager.h"
#include "storage_common.h"
#include "oid.h"
#include "system_parameter.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "slotted_page.h"
#include "btree_sort.h"
#include "memory_segment.h"

/* Forward declarations for filter predicate and XASL unpack types */
typedef struct pred_expr_with_context PRED_EXPR_WITH_CONTEXT;
typedef struct xasl_unpack_info XASL_UNPACK_INFO;

/* *INDENT-OFF* */
class ftab_set;
/* *INDENT-ON* */

/* Types and constants shared by the b+tree bulk load path (btree_load.c and btree_sort.c) */

typedef struct load_args LOAD_ARGS;
typedef struct bt_load_provider BT_LOAD_PROVIDER;

/* How a finished index page gets its content redo (RVBT_COPYPAGE) */
typedef enum bt_load_page_log_mode
{
  BT_LOAD_LOG_INLINE = 0,	/* the writer appends the record itself: the transaction thread */
  BT_LOAD_LOG_BY_LEADER		/* a shard worker makes the record and mails it; the leader appends it */
} BT_LOAD_PAGE_LOG_MODE;

typedef enum bt_load_px_outcome
{
  BT_PX_NOT_ATTEMPTED = 0,
  BT_PX_TREE_DONE,
  BT_PX_ERROR
} BT_LOAD_PX_OUTCOME;

/*
 * Constants related to b+tree structure
 */

#define PEEK_KEY_VALUE PEEK
#define COPY_KEY_VALUE COPY

/* The revision level of the the Btree should be incremented whenever there
 * is a disk representation change for the Btree structure.
 */
#define BTREE_CURRENT_REV_LEVEL 0

/* each index page is supposed to be left empty as indicated by the
 * UNFILL FACTOR during index loading phase.
 */
#define LOAD_FIXED_EMPTY_FOR_LEAF \
  (DB_PAGESIZE * prm_get_float_value (PRM_ID_BT_UNFILL_FACTOR) \
   + DISK_VPID_SIZE)
#define LOAD_FIXED_EMPTY_FOR_NONLEAF \
  (DB_PAGESIZE * MAX (prm_get_float_value (PRM_ID_BT_UNFILL_FACTOR), 0.1) \
   + DISK_VPID_SIZE)

/* each page is supposed to have around 30% blank area during merge
   considerations of a delete operation */

/* Maximum Alignment */
#define BTREE_MAX_ALIGN INT_ALIGNMENT

/* Maximum Leaf Node Entry Size */
#define LEAF_ENTRY_MAX_SIZE(n) \
  (LEAF_RECORD_SIZE \
   + (2 * OR_OID_SIZE) /* OID + class OID */ \
   + (2 * OR_MVCCID_SIZE) /* Insert/delete MVCCID */ \
   + BTREE_MAX_ALIGN /* Alignment */ \
   + n /* Key disk length. */)

/* Maximum size of new fence key. */
#define LEAF_FENCE_MAX_SIZE(n) \
  (LEAF_RECORD_SIZE \
   + OR_OID_SIZE /* OID marker for fence key */ \
   + BTREE_MAX_ALIGN /* Alignment */ \
   + n /* Key disk length. */)

/* Maximum Non_Leaf Entry Size */
#define NON_LEAF_ENTRY_MAX_SIZE(n) \
  (NON_LEAF_RECORD_SIZE + BTREE_MAX_ALIGN + n)

/* New b-tree entry maximum size. */
#define BTREE_NEW_ENTRY_MAX_SIZE(key_disk_size, node_type) \
  ((node_type) == BTREE_LEAF_NODE ? \
   LEAF_ENTRY_MAX_SIZE (key_disk_size) : \
   NON_LEAF_ENTRY_MAX_SIZE (key_disk_size))

/* compare two object identifiers */
#define OIDCMP(n1, n2) \
  ((n1).pageid == (n2).pageid \
   && (n1).slotid == (n2).slotid \
   && (n1).volid == (n2).volid)

/* Header (Oth) record of the page */
#define HEADER 0

/* Check if page is a valid b-tree leaf node. Usually called after unfix and
 * re-fix without validation.
 */
/* TODO: Is this expensive? Can we find a faster way to check it?
 *	 (e.g. save last deallocation page LSA - it will be then enough to
 *	 compare with an LSA saved before unfixing).
 */
#define BTREE_IS_PAGE_VALID_LEAF(thread_p, page) \
  ((page) != NULL \
   && pgbuf_get_page_ptype (thread_p, page) == PAGE_BTREE \
   && spage_get_slot (page, HEADER) != NULL \
   && spage_get_slot (page, HEADER)->record_length == sizeof (BTREE_NODE_HEADER) \
   && (btree_get_node_header (thread_p, page))->node_level == 1)

#if !defined(NDEBUG)
#define BTREE_INVALID_INDEX_ID(btid) \
 ((btid)->vfid.fileid == NULL_FILEID || (btid)->vfid.volid == NULL_VOLID \
  || (btid)->root_pageid == NULL_PAGEID)
#endif

/* The size of an object in cases it has fixed size (includes all required
 * info).
 * In case of unique: OID, class OID, insert and delete MVCCID.
 * In case of non-unique: OID, insert and delete MVCCID.
 *
 * Fixed size is used when:
 * 1. object is saved in overflow page.
 * 2. object is non-first in leaf record.
 * 3. object is first in a leaf record that has overflow pages.
 */
#define BTREE_OBJECT_FIXED_SIZE(btree_info) \
  (BTREE_IS_UNIQUE ((btree_info)->unique_pk) ? \
   2 * OR_OID_SIZE + 2 * OR_MVCCID_SIZE : OR_OID_SIZE + 2 * OR_MVCCID_SIZE)
/* Maximum possible size for one b-tree object including all its information.
 */
#define BTREE_OBJECT_MAX_SIZE (2 * OR_OID_SIZE + 2 * OR_MVCCID_SIZE)

/*
 * Overflow key related defines
 */

/* We never want to store keys larger than an eighth of the page size
 * directly on the btree page since this will make the btree too deep.
 * Large keys are automatically stored on overflow pages.  With prefix
 * keys this shouldn't be much of a problem anyway (when we get them
 * turned back on).
 */
#define BTREE_MAX_KEYLEN_INPAGE ((int)(DB_PAGESIZE / 8))
/* in MVCC BTREE_MAX_OIDLEN_INPAGE include MVCC fields too */
#define BTREE_MAX_OIDLEN_INPAGE ((int)(DB_PAGESIZE / 8))

/* Maximum number of objects that surely fit given size including all info. */
#define BTREE_MAX_OIDCOUNT_IN_SIZE(btid, size) \
  ((int) (size) / BTREE_OBJECT_FIXED_SIZE (btid))
/* Maximum number of objects for a leaf record */
#define BTREE_MAX_OIDCOUNT_IN_LEAF_RECORD(btid) \
  (BTREE_MAX_OIDCOUNT_IN_SIZE (btid, BTREE_MAX_OIDLEN_INPAGE))

/* CBRD-24094: the overflow OID page header is 8 bytes on legacy (unique) chains and 16 bytes on directory
 * (non-unique) chains, so the capacity depends on the index type. */
#define BTREE_MAX_OVERFLOW_RECORD_SIZE(btid) \
  (DB_PAGESIZE - DB_ALIGN (SPAGE_HEADER_SIZE, BTREE_MAX_ALIGN) \
   - DB_ALIGN (BTREE_IS_UNIQUE ((btid)->unique_pk) \
	       ? sizeof (BTREE_OVERFLOW_HEADER) : sizeof (BTREE_OVF_DIR_HEADER), BTREE_MAX_ALIGN))
#define BTREE_MAX_OIDCOUNT_IN_OVERFLOW_RECORD(btid) \
  (BTREE_MAX_OIDCOUNT_IN_SIZE (btid, BTREE_MAX_OVERFLOW_RECORD_SIZE (btid)))

extern int btree_node_number_of_keys (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr);
extern int btree_get_next_overflow_vpid (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr, VPID * vpid);

#define BTREE_GET_KEY_LEN_IN_PAGE(key_len) \
  (((key_len) >= BTREE_MAX_KEYLEN_INPAGE) ? DISK_VPID_SIZE : (key_len))

/* for notification log messages */
#define BTREE_SET_CREATED_OVERFLOW_KEY_NOTIFICATION(THREAD,KEY,OID,C_OID,BTID,BTNM) \
  btree_set_error(THREAD, KEY, OID, C_OID, BTID, BTNM, ER_NOTIFICATION_SEVERITY, \
		  ER_BTREE_CREATED_OVERFLOW_KEY, __FILE__, __LINE__)

#define BTREE_SET_CREATED_OVERFLOW_PAGE_NOTIFICATION(THREAD,KEY,OID,C_OID,BTID) \
  btree_set_error(THREAD, KEY, OID, C_OID, BTID, NULL, ER_NOTIFICATION_SEVERITY, \
		  ER_BTREE_CREATED_OVERFLOW_PAGE, __FILE__, __LINE__)

#define BTREE_SET_DELETED_OVERFLOW_PAGE_NOTIFICATION(THREAD,KEY,OID,C_OID,BTID) \
  btree_set_error(THREAD, KEY, OID, C_OID, BTID, NULL, ER_NOTIFICATION_SEVERITY, \
		  ER_BTREE_DELETED_OVERFLOW_PAGE, __FILE__, __LINE__)

/* set fixed size for MVCC record header */
inline void
BTREE_MVCC_SET_HEADER_FIXED_SIZE (MVCC_REC_HEADER * p_mvcc_rec_header)
{
  assert (p_mvcc_rec_header != NULL);
  if (!(p_mvcc_rec_header->mvcc_flag & OR_MVCC_FLAG_VALID_INSID))
    {
      p_mvcc_rec_header->mvcc_flag |= OR_MVCC_FLAG_VALID_INSID;
      p_mvcc_rec_header->mvcc_ins_id = MVCCID_ALL_VISIBLE;
    }
  if (!(p_mvcc_rec_header->mvcc_flag & OR_MVCC_FLAG_VALID_DELID))
    {
      p_mvcc_rec_header->mvcc_flag |= OR_MVCC_FLAG_VALID_DELID;
      p_mvcc_rec_header->mvcc_del_id = MVCCID_NULL;
    }
}

/*
 * Type definitions related to b+tree structure and operations
 */

/* Node header information */
typedef struct btree_node_header BTREE_NODE_HEADER;
struct btree_node_header
{
  BTREE_NODE_SPLIT_INFO split_info;	/* split point info. of the node */
  VPID prev_vpid;		/* Leaf Page Previous Node Pointer */
  VPID next_vpid;		/* Leaf Page Next Node Pointer */
  short node_level;		/* btree depth; Leaf(= 1), Non_leaf(> 1) */
  short max_key_len;		/* Maximum key length for the subtree */
  int common_prefix;
};

/* Root header information */
typedef struct btree_root_header BTREE_ROOT_HEADER;
struct btree_root_header
{
  BTREE_NODE_HEADER node;
  INT64 num_oids;		/* Number of OIDs stored in the Btree */
  INT64 num_nulls;		/* Number of NULLs (they aren't stored) */
  INT64 num_keys;		/* Number of unique keys in the Btree */
  OID topclass_oid;		/* topclass oid or NULL OID(non unique index) */
  int unique_pk;		/* unique or non-unique, is primary key */

  int rev_level;		/* Btree revision level */

  VFID ovfid;			/* Overflow file */
  MVCCID creator_mvccid;	/* MVCCID of creator transaction. */

  /* Always leave this field last. */
  char packed_key_domain[1];	/* The key type for the index */
};

/* overflow header information */
typedef struct btree_overflow_header BTREE_OVERFLOW_HEADER;
struct btree_overflow_header
{
  VPID next_vpid;
};

/* CBRD-24094: extended overflow header for OID-ordered overflow chains of non-unique
 * indexes. The on-disk format is detected by the length of the header record: legacy
 * pages store BTREE_OVERFLOW_HEADER only (8 bytes), directory-format pages store
 * BTREE_OVF_DIR_HEADER (16 bytes). next_vpid must stay first so that all
 * sequential chain traversal code works on both formats unchanged. */
typedef struct btree_ovf_dir_header BTREE_OVF_DIR_HEADER;
struct btree_ovf_dir_header
{
  VPID next_vpid;		/* Next page in chain. Must be first (same offset as legacy). */
  VPID dir_vpid;		/* Head of the OID-directory page list of the chain. NULL until the
				 * chain grows to a second data page; stays set if the chain later
				 * shrinks back to one (the directory is torn down only when the
				 * chain's last data page is removed). Immutable once created. */
};

/* One OID-directory entry: separator OID and the data page it routes to. Entries are
 * kept sorted by sep_oid in a single record (slot 1) of directory pages; entry order
 * matches the chain (next_vpid) order of the data pages. A data page owns the OID
 * range [sep, next_sep); the first page also catches anything below its separator.
 * Separators are fixed at page creation; deletions never invalidate them (ALTER INDEX ... COMPACT may raise one
 * when it moves a page's lowest objects to the left neighbor, CBRD-27401). */
typedef struct btree_ovf_dir_entry BTREE_OVF_DIR_ENTRY;
struct btree_ovf_dir_entry
{
  OID sep_oid;			/* Lower bound (separator) for OIDs stored in vpid. */
  VPID vpid;			/* Data page. */
};

/* Maximum directory entries stored in one directory page record (conservative slack
 * for the spage header, slot directory and the header record). */
#define BTREE_OVF_DIR_MAX_ENTRIES \
  ((int) ((DB_PAGESIZE - 256) / (int) sizeof (BTREE_OVF_DIR_ENTRY)))

typedef struct btree_node_info BTREE_NODE_INFO;
struct btree_node_info
{
  short max_key_len;		/* Maximum key length for the subtree */
  int height;			/* The height of the subtree */
  INT32 tot_key_cnt;		/* Total key count in the subtree */
  int page_cnt;			/* Total page count in the subtree */
  int leafpg_cnt;		/* Total leaf page count in the subtree */
  int nleafpg_cnt;		/* Total non_leaf page count */
  int key_area_len;		/* Current max_key area length malloced */
  DB_VALUE max_key;		/* Largest key in the subtreee */
};				/* contains statistical data for testing purposes */

/*
 * B+tree load structures
 */

typedef struct btree_node BTREE_NODE;
struct btree_node
{
  BTREE_NODE *next;		/* Pointer to next node */
  VPID pageid;			/* Identifier of the page */
};

typedef struct filter_index_info FILTER_INDEX_INFO;
struct filter_index_info
{
  char *pred_stream;
  int pred_stream_size;
};

/* Layout of the sort record that bt_load_put_buf_to_record () hands to the index build sort
 * (btree_sort.c):
 *
 *   [BTSORT_REC_HEADER 4B][OID 8B][class OID 8B, if HAS_CLASS_OID][insert MVCCID 8B, if HAS_INSID]
 *   [delete MVCCID 8B, if HAS_DELID][key]
 *
 * The class OID is stored only in a unique index and only when the row is not of the top class of the index.
 * The header (btree_sort.h) tells whether the class OID follows, which MVCCIDs follow, where the key starts and
 * whether it has a NULL column. The record starts INT_ALIGNMENT-aligned and every field above is a multiple of
 * it, so the key is aligned too.
 * Readers: bt_load_get_buf_from_record () and the sort (btree_sort.c and its sorters). */

typedef struct sort_args SORT_ARGS;
struct sort_args
{				/* Collection of information required for "sr_index_sort" */
  int unique_pk;
  int not_null_flag;
  HFID *hfids;			/* Array of HFIDs for the class(es) */
  OID *class_ids;		/* Array of class OIDs */
  OID cur_oid;			/* Identifier of the current object */
  RECDES in_recdes;		/* Input record descriptor */
  int n_attrs;			/* Number of attribute ID's */
  ATTR_ID *attr_ids;		/* Specification of the attribute(s) to sort on */
  int *attrs_prefix_length;	/* prefix length */
  TP_DOMAIN *key_type;
  HEAP_SCANCACHE hfscan_cache;	/* A heap scan cache */
  HEAP_CACHE_ATTRINFO attr_info;	/* Attribute information */
  int n_nulls;			/* Number of NULLs */
  int n_oids;			/* Number of OIDs */
  int n_classes;		/* cardinality of the hfids, the class_ids, and (with n_attrs) the attr_ids arrays */
  int cur_class;		/* index into the hfids, class_ids, and attr_ids arrays */
  bool scancache_inited;
  bool attrinfo_inited;

  BTID_INT *btid;

  OID *fk_refcls_oid;
  BTID *fk_refcls_pk_btid;
  const char *fk_name;
  struct pred_expr_with_context *filter;
  PR_EVAL_FNC filter_eval_func;
  FILTER_INDEX_INFO *filter_index_info;
  FUNCTION_INDEX_INFO *func_index_info;

  MVCCID oldest_visible_mvccid;
  int n_ovf_keys;
  INT64 sum_ovf_pages;

  int parallelism;		/* PARALLEL n of the statement, 0 when it gave none */

  /* for parallel processing */
  /* *INDENT-OFF* */
  cubmem::vector<ftab_set> *ftab_sets;
  FILE_PARTIAL_SECTOR curr_sec;
  int curr_pgoffset;
  /* *INDENT-ON* */
#if defined (SERVER_MODE)
  workmem_query_ctx_t *qctx;
#endif
  HL_HEAPID qctx_hid;
};

static inline HL_HEAPID
bt_load_effective_hid (HL_HEAPID qctx_hid)
{
#if defined (SERVER_MODE)
  return (qctx_hid != 0) ? qctx_hid : shmem_get_heap_id_inline_unlimited (SHMEM_ID_FILE_MGR);
#else
  return qctx_hid;
#endif
}

static inline void *
bt_load_alloc (HL_HEAPID qctx_hid, size_t size)
{
#if defined (SERVER_MODE)
  return memseg_alloc (bt_load_effective_hid (qctx_hid), size);
#else
  (void) qctx_hid;
  return malloc (size);
#endif
}

static inline void *
bt_load_calloc (HL_HEAPID qctx_hid, size_t num, size_t size)
{
#if defined (SERVER_MODE)
  if (num != 0 && size > SIZE_MAX / num)
    {
      return NULL;
    }
  size_t total = num * size;
  void *p = memseg_alloc (bt_load_effective_hid (qctx_hid), total);
  if (p != NULL && total > 0)
    {
      memset (p, 0, total);
    }
  return p;
#else
  (void) qctx_hid;
  return calloc (num, size);
#endif
}

static inline void *
bt_load_realloc (HL_HEAPID qctx_hid, void *ptr, size_t new_size)
{
#if defined (SERVER_MODE)
  return memseg_realloc (bt_load_effective_hid (qctx_hid), ptr, new_size);
#else
  (void) qctx_hid;
  return realloc (ptr, new_size);
#endif
}

static inline void
bt_load_free (HL_HEAPID qctx_hid, void *ptr)
{
#if defined (SERVER_MODE)
  if (ptr != NULL)
    {
      (void) memseg_free (bt_load_effective_hid (qctx_hid), ptr);
    }
#else
  (void) qctx_hid;
  free (ptr);
#endif
}

extern int bt_load_provider_open (THREAD_ENTRY * thread_p, BT_LOAD_PROVIDER ** out, const BTID * btid, int n_workers,
				  int est_main_pages, int est_ovf_pages, bool need_ovf_file, HL_HEAPID qctx_hid);
extern int bt_load_provider_service_loop (THREAD_ENTRY * thread_p, BT_LOAD_PROVIDER * provider);
extern int bt_load_provider_reconcile (THREAD_ENTRY * thread_p, BT_LOAD_PROVIDER * provider, bool skip_ovf_file);
extern void bt_load_provider_close (BT_LOAD_PROVIDER * provider);
extern int bt_load_alloc_shard_load_args (THREAD_ENTRY * thread_p, const LOAD_ARGS * src,
					  BT_LOAD_PROVIDER * provider, int worker_idx, LOAD_ARGS ** out);
extern void bt_load_free_shard_load_args (THREAD_ENTRY * thread_p, LOAD_ARGS * load_args);
extern int bt_load_worker_put_range (THREAD_ENTRY * thread_p, LOAD_ARGS * load_args, RECDES * recdes);
extern int bt_load_worker_close_shard (THREAD_ENTRY * thread_p, LOAD_ARGS * load_args);
extern int bt_load_worker_epilogue (THREAD_ENTRY * thread_p, LOAD_ARGS * load_args, int error);
extern void bt_load_set_px_outcome (LOAD_ARGS * load_args, BT_LOAD_PX_OUTCOME outcome);
extern int bt_load_px_join_finalize (THREAD_ENTRY * thread_p, LOAD_ARGS * main_load_args,
				     LOAD_ARGS * shard_load_args[], int n_shards);
extern int bt_load_decode_sort_record_key (THREAD_ENTRY * thread_p, const RECDES * recdes,
					   LOAD_ARGS * load_args, DB_VALUE * key_out);
extern bool bt_load_parallel_enabled (const LOAD_ARGS * load_args);
extern void bt_load_demote_to_serial (LOAD_ARGS * load_args);
extern BTSORT_STATUS btree_sort_get_next_parallel (THREAD_ENTRY * thread_p, RECDES * temp_recdes, void *arg);
/* Recovery routines */
extern void btree_rv_nodehdr_dump (FILE * fp, int length, void *data);
extern void btree_rv_mvcc_save_increments (const BTID * btid, long long key_delta, long long oid_delta,
					   long long null_delta, RECDES * recdes);

STATIC_INLINE bool btree_clear_key_value (bool * clear_flag, DB_VALUE * key_value) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE void btree_init_temp_key_value (bool * clear_flag, DB_VALUE * key_value) __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE int bt_load_cmp_key_bytes (TP_DOMAIN * key_type, const char *mem1, const char *mem2, bool has_null)
  __attribute__ ((ALWAYS_INLINE));
extern int btree_create_overflow_key_file (THREAD_ENTRY * thread_p, BTID_INT * btid);
extern int btree_init_overflow_header (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr, BTREE_OVERFLOW_HEADER * ovf_header);
extern int btree_ovf_dir_init_header (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr, BTREE_OVF_DIR_HEADER * ovf_header);
extern BTREE_OVF_DIR_HEADER *btree_ovf_dir_get_header (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr);
extern int btree_init_node_header (THREAD_ENTRY * thread_p, const VFID * vfid, PAGE_PTR page_ptr,
				   BTREE_NODE_HEADER * header, bool redo);
extern int btree_init_root_header (THREAD_ENTRY * thread_p, VFID * vfid, PAGE_PTR page_ptr,
				   BTREE_ROOT_HEADER * root_header, TP_DOMAIN * key_type);
extern BTREE_NODE_HEADER *btree_get_node_header (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr);
extern BTREE_ROOT_HEADER *btree_get_root_header (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr);
extern BTREE_OVERFLOW_HEADER *btree_get_overflow_header (THREAD_ENTRY * thread_p, PAGE_PTR page_ptr);
extern int btree_node_header_undo_log (THREAD_ENTRY * thread_p, VFID * vfid, PAGE_PTR page_ptr);
extern int btree_node_header_redo_log (THREAD_ENTRY * thread_p, VFID * vfid, PAGE_PTR page_ptr);
extern int btree_change_root_header_delta (THREAD_ENTRY * thread_p, VFID * vfid, PAGE_PTR page_ptr,
					   long long null_delta, long long oid_delta, long long key_delta);

extern int btree_get_disk_size_of_key (DB_VALUE *);
extern TP_DOMAIN *btree_generate_prefix_domain (BTID_INT * btid);
extern int btree_glean_root_header_info (THREAD_ENTRY * thread_p, PAGE_PTR root_page,
					 BTREE_ROOT_HEADER * root_header, BTID_INT * btid, bool is_key_type);
extern DISK_ISVALID btree_verify_tree (THREAD_ENTRY * thread_p, const OID * class_oid_p, BTID_INT * btid,
				       const char *btname);
extern int btree_get_prefix_separator (const DB_VALUE * key1, const DB_VALUE * key2, DB_VALUE * prefix_key,
				       TP_DOMAIN * key_domain);

extern int btree_get_asc_desc (THREAD_ENTRY * thread_p, BTID * btid, int col_idx, int *asc_desc);
extern int bt_load_heap_scancache_start_for_attrinfo (THREAD_ENTRY * thread_p, SORT_ARGS * args,
						      HEAP_SCANCACHE * scan_cache, HEAP_CACHE_ATTRINFO * attr_info,
						      int save_cache_last_fix_page);
extern void bt_load_heap_scancache_end_for_attrinfo (THREAD_ENTRY * thread_p, SORT_ARGS * args,
						     HEAP_SCANCACHE * scan_cache, HEAP_CACHE_ATTRINFO * attr_info);
extern int
btree_load_filter_pred_function_info (THREAD_ENTRY * thread_p, SORT_ARGS * sort_args,
				      PRED_EXPR_WITH_CONTEXT ** filter_pred_p, FILTER_INDEX_INFO * filter_index_info_p,
				      FUNCTION_INDEX_INFO * func_index_info_p, XASL_UNPACK_INFO ** func_unpack_info_p,
				      DB_TYPE * single_node_type);
extern void bt_load_clear_pred_and_unpack (THREAD_ENTRY * thread_p, SORT_ARGS * args,
					   XASL_UNPACK_INFO * func_unpack_info);


/*
 * btree_clear_key_value () -
 *   return: cleared flag
 *   clear_flag (in/out):
 *   key_value (in/out):
 */
STATIC_INLINE bool
btree_clear_key_value (bool * clear_flag, DB_VALUE * key_value)
{
  if (*clear_flag == true || key_value->need_clear == true)
    {
      pr_clear_value (key_value);
      *clear_flag = false;
    }
  // also set null
  db_make_null (key_value);
  return *clear_flag;
}

/*
 * btree_init_temp_key_value () -
 *   return: void
 *   clear_flag (in/out):
 *   key_value (in/out):
 */
STATIC_INLINE void
btree_init_temp_key_value (bool * clear_flag, DB_VALUE * key_value)
{
  db_make_null (key_value);
  *clear_flag = false;
}

/*
 * bt_load_cmp_key_bytes () - Compare two key images in the order of the index
 *   return: DB_LT, DB_EQ or DB_GT, or DB_UNK when the type cannot compare them
 *   key_type(in): the domain both images were written with
 *   mem1(in): a complete index_writeval () image
 *   mem2(in): another
 *   has_null(in): whether a column of either image may be NULL; true is always right, false skips the nullmap
 *
 * Note: The one definition of the order an index build produces.  Must stay ALWAYS_INLINE:
 * btsort_compare_records () is reached through a function pointer, and a call frame per comparison costs 4% on an
 * integer key.
 */
STATIC_INLINE int
bt_load_cmp_key_bytes (TP_DOMAIN * key_type, const char *mem1, const char *mem2, bool has_null)
{
  char *p1 = CONST_CAST (char *, mem1);
  char *p2 = CONST_CAST (char *, mem2);
  int c = DB_UNK;

  if (TP_DOMAIN_TYPE (key_type) == DB_TYPE_MIDXKEY)
    {
      int i;
      char *nullmap_ptr1, *nullmap_ptr2;
      int header_size;
      TP_DOMAIN *dom;

      /* fast implementation of pr_midxkey_compare (). do not use DB_VALUE container for speed-up */

      nullmap_ptr1 = p1;
      nullmap_ptr2 = p2;

      header_size = or_multi_header_size (key_type->precision);

      p1 += header_size;
      p2 += header_size;

      for (i = 0, dom = key_type->setdomain; i < key_type->precision && dom; i++, dom = dom->next)
	{
	  /* val1 or val2 is NULL */
	  if (has_null)
	    {
	      if (or_multi_is_null (nullmap_ptr1, i))
		{		/* element val is null? */
		  if (or_multi_is_null (nullmap_ptr2, i))
		    {
		      continue;
		    }

		  c = DB_LT;
		  break;	/* exit for-loop */
		}
	      else if (or_multi_is_null (nullmap_ptr2, i))
		{
		  c = DB_GT;
		  break;	/* exit for-loop */
		}
	    }

	  /* check for val1 and val2 same domain */
	  c = dom->type->index_cmpdisk (p1, p2, dom, 0, 1, NULL);
	  assert (c == DB_LT || c == DB_EQ || c == DB_GT);

	  if (c != DB_EQ)
	    {
	      break;		/* exit for-loop */
	    }

	  p1 += pr_midxkey_element_disk_size (p1, dom);
	  p2 += pr_midxkey_element_disk_size (p2, dom);
	}			/* for (i = 0; ... ) */
      assert (c == DB_LT || c == DB_EQ || c == DB_GT);

      if (dom && dom->is_desc)
	{
	  c = ((c == DB_GT) ? DB_LT : (c == DB_LT) ? DB_GT : c);
	}
    }
  else
    {
      /* the key was written with index_writeval (), so index_cmpdisk () is the matching reader */
      assert (tp_valid_indextype (TP_DOMAIN_TYPE (key_type)));

      c = key_type->type->index_cmpdisk (p1, p2, key_type, 0, 1, NULL);

      /* for single-column desc index */
      if (key_type->is_desc)
	{
	  c = ((c == DB_GT) ? DB_LT : (c == DB_LT) ? DB_GT : c);
	}
    }

  return c;
}

#endif /* _BTREE_LOAD_H_ */
