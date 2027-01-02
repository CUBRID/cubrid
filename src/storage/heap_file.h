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
 * heap_file.h: Heap file object manager (at Server)
 */

#ifndef _HEAP_FILE_H_
#define _HEAP_FILE_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "config.h"

#include <assert.h>
#include <string.h>

#include "file_manager.h"
#include "heap_attrinfo.h"
#include "internal_lob_file.hpp"
#include "mem_block.hpp"
#include "mvcc.h"
#include "oos_small_vector.hpp"
#include "page_buffer.h"
#include "perf_monitor.h"
#include "storage_common.h"
#include "thread_compat.hpp"
#include "tde.h"
#if defined (SERVER_MODE) && !defined (NDEBUG)
#include "resource_origin.hpp"
#endif

// forward declarations
class multi_index_unique_stats;
class record_descriptor;
/* *INDENT-OFF* */
class heap_pending_record;
namespace cubstorage
{
  class bestspace;
}
/* *INDENT-ON* */

#define HFID_EQ(hfid_ptr1, hfid_ptr2) \
  ((hfid_ptr1) == (hfid_ptr2) \
   || ((hfid_ptr1)->hpgid == (hfid_ptr2)->hpgid && VFID_EQ (&((hfid_ptr1)->vfid), &((hfid_ptr2)->vfid))))

#define HEAP_SET_RECORD(recdes, record_area_size, record_length, record_type, record_data) \
  do \
    { \
      (recdes)->area_size = (record_area_size); \
      (recdes)->length    = (record_length); \
      (recdes)->type      = (record_type); \
      (recdes)->data      = (char *) (record_data); \
    } \
  while (0)

#define HEAP_HEADER_AND_CHAIN_SLOTID  0	/* Slot for chain and header */

#define HEAP_MAX_ALIGN INT_ALIGNMENT	/* maximum alignment for heap record */

#define HEAP_ISJUNK_OID(oid) \
  ((oid)->slotid == HEAP_HEADER_AND_CHAIN_SLOTID \
   || (oid)->slotid < 0 || (oid)->volid < 0 || (oid)->pageid < 0)

#if defined (NDEBUG)
#define HEAP_ISVALID_OID(thread_p, oid) \
  (HEAP_ISJUNK_OID (oid) \
   ? DISK_INVALID \
   : DISK_VALID)
#else
/* todo: fix me */
#define HEAP_ISVALID_OID(thread_p, oid) \
  (HEAP_ISJUNK_OID (oid) \
   ? DISK_INVALID \
   : disk_is_page_sector_reserved ((thread_p), (oid)->volid, (oid)->pageid))
#endif

#define HEAP_SCANCACHE_SET_NODE(scan_cache, class_oid_p, hfid_p) \
  do \
    { \
      COPY_OID (&(scan_cache)->node.class_oid, class_oid_p); \
      HFID_COPY (&(scan_cache)->node.hfid, hfid_p); \
    } \
  while (0)

#define heap_classrepr_free_and_init(class_repr, idxp) \
  do \
    { \
      if ((class_repr) != NULL) \
        { \
          heap_classrepr_free ((class_repr), (idxp)); \
          (class_repr) = NULL; \
        } \
    } \
  while (0)

/*
 * Heap scan structures
 */

/* Heap MVCC delete informations. This structure keep informations about
 * the current row.
 */
typedef struct heap_mvcc_delete_info HEAP_MVCC_DELETE_INFO;
struct heap_mvcc_delete_info
{
  MVCCID row_delid;		/* row delete id */
  MVCC_SATISFIES_DELETE_RESULT satisfies_delete_result;	/* can delete row? */
};

typedef struct heap_scancache_node HEAP_SCANCACHE_NODE;
struct heap_scancache_node
{
  HFID hfid;			/* Heap file of scan */
  OID class_oid;		/* Class oid of scanned instances */
  const char *classname;
};

typedef struct heap_scancache_node_list HEAP_SCANCACHE_NODE_LIST;
struct heap_scancache_node_list
{
  HEAP_SCANCACHE_NODE node;
  HEAP_SCANCACHE_NODE_LIST *next;
};

/* Read mode for a heap scan cache: normal per-record COPY, or copy-to-local-cache (CBRD-27041)
 * where the whole page is memcpy'd once into a scan-private local cache and records are read
 * directly from that cache. */
typedef enum
{
  HEAP_SCAN_READ_COPY = 0,
  HEAP_SCAN_READ_LOCAL_CACHE = 1
} HEAP_SCAN_READ_MODE;

/* Cached (copy-to-local-cache) heap scan is active on this scan cache (CBRD-27041).  A scan opened as a cached one
 * whose local page buffer could not be allocated reads in COPY mode instead (heap_scancache_start_internal ()). */
#define HEAP_SCAN_IS_LOCAL_CACHE_READ(scan_cache) \
  ((scan_cache)->read_mode == HEAP_SCAN_READ_LOCAL_CACHE && (scan_cache)->local_cache_handle != NULL)

// *INDENT-OFF*
typedef struct heap_scancache HEAP_SCANCACHE;
struct heap_scancache
{				/* Define a scan over the whole heap file */
  public:
    int debug_initpattern;	/* A pattern which indicates that the structure has been initialized */
    HEAP_SCANCACHE_NODE node;	/* current scanned heap file information */
    PGBUF_LATCH_MODE page_latch;	/* Page latch to acquire on heap pages for the whole scan:
					 * PGBUF_LATCH_READ or PGBUF_LATCH_WRITE. PGBUF_LATCH_INVALID marks an
					 * uninitialized / ended scan cache and is never used to fetch a page. */
    bool cache_last_fix_page;	/* Indicates if page buffers and memory are cached (left fixed) */
    bool mvcc_disabled_class;	/* Indicates if the class is MVCC disabled */
    PGBUF_WATCHER page_watcher;
    int num_btids;		/* Total number of indexes defined on the scanning class */
    multi_index_unique_stats *m_index_stats;	// does this really belong to scan cache??
    FILE_TYPE file_type;		/* The file type of the heap file being scanned. Can be FILE_HEAP or
				         * FILE_HEAP_REUSE_SLOTS */
    MVCC_SNAPSHOT *mvcc_snapshot;	/* mvcc snapshot */
    bool last_version_unseen;	/* set by a get that checks the snapshot: the version it returned is not the last
				 * one, another transaction updated or deleted it after the snapshot */
    HEAP_SCANCACHE_NODE_LIST *partition_list;	/* list holding the heap file information for partition nodes involved
						 * in the scan */
    PGBUF_COPY_BUFFER_HANDLE local_cache_handle;	/* local page cache for a cached scan; NULL unless cached scan */
    VPID local_cache_vpid;		/* VPID currently held in local_cache_handle */
    VPID insert_hint_vpid;	/* page of this scan's previous insert, tried first on the next insert */
    int insert_hint_l1_pos;	/* position of insert_hint_vpid in the bestspace L1 arrays, -1 if unknown;
				 * lets bestspace::update_freespace skip the sweep over all shards */
    HEAP_SCAN_READ_MODE read_mode;	/* HEAP_SCAN_READ_COPY or HEAP_SCAN_READ_LOCAL_CACHE */
    /* Changing oos_storage keeps the existing repr_id, so callers must invalidate via reset_oos_prep ()
     * on class update/delete/switch and keep scan_cache scoped to one request under schema locks. */
    OID oos_prep_class_oid;	/* class OID whose OOS preparation gate is cached below */
    REPR_ID oos_prep_repr_id;	/* cached current representation id of oos_prep_class_oid */
    bool oos_prep_has_force_outline;	/* true if any variable attribute of oos_prep_class_oid uses FORCE_OUTLINE */

    void reset_oos_prep ()
    {
      OID_SET_NULL (&oos_prep_class_oid);
      oos_prep_repr_id = NULL_REPRID;
      oos_prep_has_force_outline = false;
    }

    void start_area ();
    void end_area ();
    /* NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY with the error set: then the area and recdes stay as they were */
    int reserve_area (size_t size = 0);
    int assign_recdes_to_area (RECDES & recdes, size_t size = 0);
    bool is_recdes_assigned_to_area (const RECDES & recdes) const;

    // todo - add constructor/destructor; should automatically call heap_scancache_end on destructor if started

  private:

    void alloc_area ();

    cubmem::single_block_allocator * m_area;
};
// *INDENT-ON*

typedef struct heap_scanrange HEAP_SCANRANGE;
struct heap_scanrange
{				/* Define a scanrange over a set of objects resident on the same page. It can be used
				 * for evaluation of nested joins */
  OID first_oid;		/* First OID in scan range object */
  OID last_oid;			/* Last OID in scan range object */
  HEAP_SCANCACHE scan_cache;	/* Current cached information from previous scan */
};

typedef struct heap_hfid_table HEAP_HFID_TABLE;
struct heap_hfid_table
{
  LF_HASH_TABLE hfid_hash;	/* class OID->HFID cache hash table */
  LF_ENTRY_DESCRIPTOR hfid_hash_descriptor;	/* used by hfid_hash */
  LF_FREELIST hfid_hash_freelist;	/* used by hfid_hash */
  bool logging;
// *INDENT-OFF*
  std::atomic<uint64_t> generation;	/* invalidation clock: bumped by every heap_delete_hfid_from_cache () call.
					 * A filler snapshots it before reading the class record and re-checks it
					 * after publishing; a mismatch means an invalidation overlapped the fill,
					 * so the filler withdraws its own entry instead of leaving a stale one. */
// *INDENT-ON*
};

#define HEAP_HFID_HASH_SIZE 1000

/* entry for class OID->HFID lock free hashtable.
 * The hash only ever holds complete entries: hfid and ftype are fully resolved and valid before the entry is
 * linked (fill-then-publish), so a found entry never carries partial or NULL information. */
typedef struct heap_hfid_table_entry HEAP_HFID_TABLE_ENTRY;
struct heap_hfid_table_entry
{
  OID class_oid;		/* key - OID */
  HEAP_HFID_TABLE_ENTRY *stack;	/* used in freelist */
  HEAP_HFID_TABLE_ENTRY *next;	/* used in hash table */
  UINT64 del_id;		/* delete transaction ID (for lock free) */

  HFID hfid;			/* value - HFID; never NULL in a linked entry */
  FILE_TYPE ftype;		/* value - FILE_HEAP or FILE_HEAP_REUSE_SLOTS; resolved before publish */
};

// forward declaration
struct func_pred;
struct xasl_unpack_info;

typedef struct function_index_info FUNCTION_INDEX_INFO;
struct function_index_info
{
  char *expr_stream;
  int expr_stream_size;
  int col_id;
  int attr_index_start;
  struct func_pred *expr;
};

typedef struct func_pred_unpack_info FUNC_PRED_UNPACK_INFO;
struct func_pred_unpack_info
{
  struct func_pred *func_pred;
  xasl_unpack_info *unpack_info;
};

typedef struct heap_idx_elements_info HEAP_IDX_ELEMENTS_INFO;
struct heap_idx_elements_info
{
  int num_btids;		/* class has # of btids */
  bool has_single_col;		/* class has single column index */
  bool has_multi_col;		/* class has multi-column index */
};

/* heap operation types */
typedef enum
{
  HEAP_OPERATION_NONE = 0,
  HEAP_OPERATION_INSERT,
  HEAP_OPERATION_DELETE,
  HEAP_OPERATION_UPDATE
} HEAP_OPERATION_TYPE;

enum update_inplace_style
{
  UPDATE_INPLACE_NONE = 0,	/* None */
  UPDATE_INPLACE_CURRENT_MVCCID = 1,	/* non-MVCC in-place update style with current MVCC ID. */
  UPDATE_INPLACE_OLD_MVCCID = 2	/* non-MVCC in-place update style with old MVCC ID. Preserves old MVCC ID */
};
typedef enum update_inplace_style UPDATE_INPLACE_STYLE;

/* Currently mvcc update is also executed inplace, but coresponds to UPDATE_INPLACE_NONE. TODO: Refactor */
#define HEAP_IS_UPDATE_INPLACE(update_inplace_style) \
  ((update_inplace_style) != UPDATE_INPLACE_NONE)

#if defined (SERVER_MODE)
#define HEAP_UPDATE_IS_MVCC_OP(is_mvcc_class, update_style) \
    ((is_mvcc_class) && (!HEAP_IS_UPDATE_INPLACE (update_style)) ? (true) : (false))
#else
#define HEAP_UPDATE_IS_MVCC_OP(is_mvcc_class, update_style) (false)
#endif

/* heap operation information structure */
typedef struct heap_operation_context HEAP_OPERATION_CONTEXT;
struct heap_operation_context
{
  /* heap operation type */
  HEAP_OPERATION_TYPE type;
  UPDATE_INPLACE_STYLE update_in_place;

  /* logical operation input */
  HFID hfid;			/* heap file identifier */
  OID oid;			/* object identifier */
  OID class_oid;		/* class object identifier */
  RECDES *recdes_p;		/* record descriptor */
  HEAP_SCANCACHE *scan_cache_p;	/* scan cache */

  /* overflow transient data */
  RECDES map_recdes;		/* built record descriptor during multipage insert */
  OID ovf_oid;			/* overflow object location */

  /* transient data */
  RECDES home_recdes;
  char home_recdes_buffer[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
  INT16 record_type;		/* record type of original record */
  FILE_TYPE file_type;		/* the file type of hfid */

  /* physical page watchers - these should not be referenced directly */
  PGBUF_WATCHER home_page_watcher;	/* home page */
  PGBUF_WATCHER overflow_page_watcher;	/* overflow page */
  PGBUF_WATCHER header_page_watcher;	/* header page */
  PGBUF_WATCHER forward_page_watcher;	/* forward page */

  /* page watchers */
  PGBUF_WATCHER *home_page_watcher_p;
  PGBUF_WATCHER *overflow_page_watcher_p;
  PGBUF_WATCHER *header_page_watcher_p;
  PGBUF_WATCHER *forward_page_watcher_p;

  /* logical operation output */
  OID res_oid;			/* object identifier (if operation generates one) */
  bool is_logical_old;		/* true if initial record was not REC_ASSIGN_ADDRESS */
  bool is_redistribute_insert_with_delid;	/* true if the insert is due to a partition redistribute data operation
						 * and has a valid delid */
  bool is_bulk_op;		// note - currently for insert only
  // side-effect - disables MVCC operations

  bool use_bulk_logging;	// note - currently for bulk insert only

  bool do_supplemental_log;	/* flag for whether do supplemental logging or do not */
  LOG_LSA supp_undo_lsa;	/* lsa of the log that contains undo or redo image and it is used 
				 * in supplemental log for INSERT/UPDATE/DELETE */
  LOG_LSA supp_redo_lsa;

  /* Performance stat dump. */
  PERF_UTIME_TRACKER *time_track;	/* time_track_buf while a logical operation runs, NULL before the first one */
  PERF_UTIME_TRACKER time_track_buf;
};

enum
{ END_SCAN, CONTINUE_SCAN };

typedef enum
{
  SNAPSHOT_TYPE_NONE,		/* do not use snapshot */
  SNAPSHOT_TYPE_MVCC,		/* use MVCC snapshot */
  SNAPSHOT_TYPE_DIRTY		/* use dirty snapshot */
} SNAPSHOT_TYPE;

/* HEAP_PAGE_VACUUM_STATUS -
 * Heap page attribute used to predict when page is no longer going to need
 * another vacuum actions. This allows page deallocations without risking
 * future access from vacuum workers.
 *
 * There are three possible states.
 *
 * Initial state is HEAP_PAGE_VACUUM_NONE (empty page). This state can be
 * reached again after vacuuming in state VACUUM_PAGE_VACUUM_ONCE.
 *
 * After one MVCC op, state becomes HEAP_PAGE_VACUUM_ONCE.
 *
 * After a second MVCC op without vacuum, state becomes
 * HEAP_PAGE_VACUUM_UNKNOWN, since future access from vacuum workers becomes
 * unpredictable. Trying to keep track of required number vacuum accesses is
 * not trivial and requires too much effort to handle cases that are not
 * necessarily common.
 *
 * HEAP_PAGE_VACUUM_UNKNOWN can be changed only one way: When heap page max
 * MVCCID is older than vacuum data oldest MVCCID, it means all vacuum
 * required for that page was executed. Next MVCC op will convert the state
 * to HEAP_PAGE_VACUUM_ONCE.
 */
typedef enum
{
  HEAP_PAGE_VACUUM_NONE,	/* Heap page is completely vacuumed. */
  HEAP_PAGE_VACUUM_ONCE,	/* Heap page requires one vacuum action. */
  HEAP_PAGE_VACUUM_UNKNOWN	/* Heap page requires an unknown number of vacuum actions. */
} HEAP_PAGE_VACUUM_STATUS;

/*
 * Forwarding record: the home slot record of a REC_RELOCATION or REC_BIGONE row. It holds, at offset 0, the OID of the
 * REC_NEWHOME record or of the first overflow page. Every reader in the heap, vacuum and recovery code goes through
 * heap_fwd_record_get_oid () and every buffer that copies one is a HEAP_FWD_RECORD_AREA, so the layout and the size are
 * defined here only. The page dumper spage_dump_record () prints the slot bytes on its own; it depends only on the
 * forward OID staying at offset 0.
 */
#define HEAP_FWD_RECORD_SIZE OR_OID_SIZE

typedef union heap_fwd_record_area HEAP_FWD_RECORD_AREA;
union heap_fwd_record_area
{
  OID forward_oid;		/* keeps the area aligned for an OID */
  char data[HEAP_FWD_RECORD_SIZE];
};

/*
 * heap_fwd_record_get_oid () - read the forward OID out of a forwarding record
 *   fwd_recdes (in): the home slot record of a REC_RELOCATION or REC_BIGONE row (PEEK or COPY)
 *   forward_oid (out): OID of the REC_NEWHOME record or of the first overflow page
 */
static inline void
heap_fwd_record_get_oid (const RECDES * fwd_recdes, OID * forward_oid)
{
  assert (fwd_recdes != NULL && fwd_recdes->data != NULL && forward_oid != NULL);
  assert (fwd_recdes->type == REC_RELOCATION || fwd_recdes->type == REC_BIGONE);
  assert (fwd_recdes->length == HEAP_FWD_RECORD_SIZE);

  memcpy (forward_oid, fwd_recdes->data, sizeof (OID));
}

/* Use CONSUME_RAW_BYTES only when the caller needs materialized logical RECDES bytes outside the OOS-aware
 * attribute layer; otherwise preserve the stored RECDES (CBRD-26847). */
typedef enum
{
  HEAP_RECDES_CONSUMPTION_POLICY_INVALID = 0,
  HEAP_RECDES_CONSUME_RAW_BYTES,	/* materialize OOS values before the caller consumes raw RECDES bytes */
  HEAP_RECDES_DONT_CONSUME_RAW_BYTES	/* preserve stored RECDES; resolve values through the attr layer */
} HEAP_RECDES_CONSUMPTION_POLICY;

#define HEAP_IS_VALID_RECDES_CONSUMPTION_POLICY(policy) \
  ((policy) == HEAP_RECDES_CONSUME_RAW_BYTES || (policy) == HEAP_RECDES_DONT_CONSUME_RAW_BYTES)

typedef struct heap_get_context HEAP_GET_CONTEXT;
struct heap_get_context
{
  INT16 record_type;		/* record type */

  /* input */
  const OID *oid_p;		/* required object identifier */
  OID forward_oid;		/* forward oid of REC_RELOCATION or REC_BIGONE */
  OID *class_oid_p;		/* class object identifier */
  RECDES *recdes_p;		/* record descriptor */
  HEAP_SCANCACHE *scan_cache;	/* scan cache */

  /* physical page watchers  */
  PGBUF_WATCHER home_page_watcher;	/* home page */
  PGBUF_WATCHER fwd_page_watcher;	/* forward page */

  /* retrieving parameters */
  bool ispeeking;		/* PEEK or COPY */
  int old_chn;			/* Cache number coherency */

  PGBUF_LATCH_MODE latch_mode;	/* normally, we need READ latch for get_context, but some operations
				 * (like serial increment) require WRITE mode */

  HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy;
  bool keep_recdes_buffer;	/* true if caller-positioned recdes_p->data must not be rebound to scan cache */
};

/* Forward definition. */
struct mvcc_reev_data;
extern int mvcc_header_size_lookup[8];

extern int heap_classrepr_decache (THREAD_ENTRY * thread_p, const OID * class_oid);
#ifdef DEBUG_CLASSREPR_CACHE
extern int heap_classrepr_dump_anyfixed (void);
#endif /* DEBUG_CLASSREPR_CACHE */
extern int heap_manager_initialize (void);
extern int heap_classrepr_restart_cache (void);
extern int heap_manager_finalize (void);
extern int heap_assign_address (THREAD_ENTRY * thread_p, const HFID * hfid, OID * class_oid, OID * oid,
				int expected_length);
extern const OID *heap_ovf_delete (THREAD_ENTRY * thread_p, const HFID * hfid, const OID * ovf_oid, VFID * ovf_vfid_p);
extern VFID *heap_ovf_find_vfid (THREAD_ENTRY * thread_p, const HFID * hfid, VFID * ovf_vfid, bool create,
				 PGBUF_LATCH_CONDITION latch_cond);
extern void heap_flush (THREAD_ENTRY * thread_p, const OID * oid);
extern int xheap_reclaim_addresses (THREAD_ENTRY * thread_p, const HFID * hfid);
extern int heap_scancache_start (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache, const HFID * hfid,
				 const OID * class_oid, int cache_last_fix_page, MVCC_SNAPSHOT * mvcc_snapshot,
				 bool copy_to_local_cache = false);
extern int heap_scancache_start_modify (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache, const HFID * hfid,
					const OID * class_oid, int op_type, MVCC_SNAPSHOT * mvcc_snapshot);
extern int heap_scancache_quick_start (HEAP_SCANCACHE * scan_cache);
#if defined (ENABLE_UNUSED_FUNCTION)
extern int heap_scancache_quick_start_modify (HEAP_SCANCACHE * scan_cache);
#endif /* ENABLE_UNUSED_FUNCTION */
extern int heap_scancache_end (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache);
extern int heap_scancache_switch_class (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache, const HFID * hfid,
					const OID * class_oid, bool lock_held);
extern int heap_scancache_end_when_scan_will_resume (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache);
extern void heap_scancache_end_modify (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache);
extern SCAN_CODE heap_get_class_oid (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid);
extern SCAN_CODE heap_next (THREAD_ENTRY * thread_p, const HFID * hfid, OID * class_oid, OID * next_oid,
			    RECDES * recdes, HEAP_SCANCACHE * scan_cache, int ispeeking,
			    HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy);
extern SCAN_CODE heap_next_record_info (THREAD_ENTRY * thread_p, const HFID * hfid, OID * class_oid, OID * next_oid,
					RECDES * recdes, HEAP_SCANCACHE * scan_cache, int ispeeking,
					DB_VALUE ** cache_recordinfo);
extern SCAN_CODE heap_prev (THREAD_ENTRY * thread_p, const HFID * hfid, OID * class_oid, OID * prev_oid,
			    RECDES * recdes, HEAP_SCANCACHE * scan_cache, int ispeeking,
			    HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy);
extern SCAN_CODE heap_next_1page (THREAD_ENTRY * thread_p, const HFID * hfid, const VPID * vpid, OID * class_oid,
				  OID * next_oid, RECDES * recdes, HEAP_SCANCACHE * scan_cache, int ispeeking);

/* one record of a page, peeked: valid while the page stays fixed */
typedef struct heap_page_row HEAP_PAGE_ROW;
struct heap_page_row
{
  OID oid;
  RECDES recdes;
  int hdr_size;			/* the record header's bytes, OR_HEADER_SIZE (recdes.data), from the header the collector read */
};
extern SCAN_CODE heap_page_collect_visible (THREAD_ENTRY * thread_p, const VPID * vpid, const OID * class_oid,
					    HEAP_SCANCACHE * scan_cache, PGSLOTID * slot, HEAP_PAGE_ROW * rows, int cap,
					    int *n_rows, const REPR_ID * repids, int n_repids, REPR_ID * unknown_repid);


extern bool heap_page_is_bestspace (THREAD_ENTRY * thread_p, PAGE_PTR page_heap);
extern SCAN_CODE heap_page_list_fix_next (THREAD_ENTRY * thread_p, const HFID * hfid,
					  const FILE_PARTIAL_SECTOR * sector, size_t * pgoffset,
					  PGBUF_WATCHER * watcher, VPID * vpid_out);
extern SCAN_CODE heap_page_list_try_fix_next (THREAD_ENTRY * thread_p, const HFID * hfid,
					      const FILE_PARTIAL_SECTOR * sector, size_t * pgoffset,
					      PGBUF_WATCHER * watcher, VPID * vpid_out);
#if defined(CUBRID_UNIT_TEST_ENABLED)
/* sets the count of pages heap_page_list_try_fix_next () visited and returns the count before */
extern int heap_test_exchange_ahead_fixes (int count);
#endif
extern bool heap_page_is_not_in_heap (THREAD_ENTRY * thread_p, PAGE_PTR page_heap);
extern bool heap_page_belongs_to_class (THREAD_ENTRY * thread_p, PAGE_PTR page_heap, const OID * class_oid);

/* a heap's data sectors in file order, taken after a snapshot and kept for the calls that walk the heap with it
 * (heap_file_order_cache_get ()); unloaddb keeps one in its transaction descriptor between fetch calls */
/* the read-ahead of a file-order walk: the pages of the next sectors of the walk are hinted to the OS while it reads
 * the current one; the distance in sectors is tuned while the walk goes (heap_file_order_scan_tune ()) */
typedef struct heap_file_order_read_ahead HEAP_FILE_ORDER_READ_AHEAD;
struct heap_file_order_read_ahead
{
  int max;			/* the upper bound of the distance; 0 turns the hints off */
  int distance;			/* the sectors of the walk hinted ahead of the one being read */
  int next_idx;			/* the first sector not hinted yet */
  int cur_idx;			/* the sector the counters below are for; -1 before the first */
  int cur_pages;		/* the pages fixed in that sector */
  int cur_stalled;		/* ... of them, the ones that waited for the device */
  INT64 cur_stall_us;		/* ... and how long they waited */
  double avg_stall_us;		/* the wait per sector, smoothed; negative before the first sector */
  int probing;			/* after a raise: the sectors hinted at the old distance still to be read */
  int window_left;		/* after those: the sectors left in the window that judges the raise */
  INT64 window_stall_us;	/* the wait in that window */
  double stall_before;		/* avg_stall_us at the raise */
  int prev_distance;		/* the distance before the raise */
  int ceiling;			/* while ceiling_hold is positive, the distance is not raised over ceiling */
  int ceiling_hold;
  int quiet;			/* the sectors in a row whose hints found every page in the buffer */
};

typedef struct heap_file_order_cache HEAP_FILE_ORDER_CACHE;
struct heap_file_order_cache
{
  TRANID trid;			/* the transaction the sectors were taken for */
  unsigned int build_serial;	/* the build of that transaction's snapshot they were taken after */
  OID class_oid;
  HFID hfid;
  int nsects;
  FILE_PARTIAL_SECTOR *sectors;	/* sorted by VSID; malloc'ed, so any thread may let them go */
  HEAP_FILE_ORDER_READ_AHEAD ra;	/* kept over the fetch requests of the walk */
};

extern int heap_file_order_cache_get (THREAD_ENTRY * thread_p, HEAP_FILE_ORDER_CACHE ** cache_p, TRANID trid,
				      unsigned int build_serial, const OID * class_oid, const HFID * hfid);
extern void heap_file_order_cache_free (HEAP_FILE_ORDER_CACHE ** cache_p);

/* a heap walked in file order: page by page from the sector bitmaps of a HEAP_FILE_ORDER_CACHE instead of following
 * the page links (heap_file_order_scan_start ()) */
typedef struct heap_file_order_scan HEAP_FILE_ORDER_SCAN;
struct heap_file_order_scan
{
  HFID hfid;
  const FILE_PARTIAL_SECTOR *sectors;	/* the heap's data sectors, sorted by VSID; borrowed */
  int nsects;
  int nparts;			/* the sectors are split by sector id modulo nparts; 1 reads every sector */
  int part;			/* the part read: the sectors whose id modulo nparts is part */
  int sect_idx;			/* the sector being read */
  size_t pgoffset;		/* the page offset in that sector to look from */
  VPID vpid;			/* the page being read; null between pages */
  VPID resume_vpid;		/* the page of the row to resume after, until the scan fixes it again */
  OID last_oid;			/* the last row returned from vpid; null at the page's start */
  HEAP_FILE_ORDER_READ_AHEAD *ra;	/* the cache's read-ahead */
};

extern void heap_file_order_scan_start (const HFID * hfid, HEAP_FILE_ORDER_CACHE * cache, int nparts, int part,
					const OID * resume_oid, int read_ahead_max, HEAP_FILE_ORDER_SCAN * scan);
extern SCAN_CODE heap_file_order_scan_next (THREAD_ENTRY * thread_p, HEAP_FILE_ORDER_SCAN * scan, OID * class_oid,
					    OID * oid, RECDES * recdes, HEAP_SCANCACHE * scan_cache, int ispeeking,
					    HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy);

extern SCAN_CODE heap_prev_record_info (THREAD_ENTRY * thread_p, const HFID * hfid, OID * class_oid, OID * next_oid,
					RECDES * recdes, HEAP_SCANCACHE * scan_cache, int ispeeking,
					DB_VALUE ** cache_recordinfo);
extern SCAN_CODE heap_first (THREAD_ENTRY * thread_p, const HFID * hfid, OID * class_oid, OID * oid, RECDES * recdes,
			     HEAP_SCANCACHE * scan_cache, int ispeeking);
extern SCAN_CODE heap_last (THREAD_ENTRY * thread_p, const HFID * hfid, OID * class_oid, OID * oid, RECDES * recdes,
			    HEAP_SCANCACHE * scan_cache, int ispeeking);
#if defined (ENABLE_UNUSED_FUNCTION)
extern int heap_cmp (THREAD_ENTRY * thread_p, const OID * oid, RECDES * recdes);
#endif
extern int heap_scanrange_start (THREAD_ENTRY * thread_p, HEAP_SCANRANGE * scan_range, const HFID * hfid,
				 const OID * class_oid, MVCC_SNAPSHOT * mvcc_snapshot);
extern void heap_scanrange_end (THREAD_ENTRY * thread_p, HEAP_SCANRANGE * scan_range);
extern SCAN_CODE heap_scanrange_to_following (THREAD_ENTRY * thread_p, HEAP_SCANRANGE * scan_range, OID * start_oid);
extern SCAN_CODE heap_scanrange_to_prior (THREAD_ENTRY * thread_p, HEAP_SCANRANGE * scan_range, OID * last_oid);
extern SCAN_CODE heap_scanrange_next (THREAD_ENTRY * thread_p, OID * next_oid, RECDES * recdes,
				      HEAP_SCANRANGE * scan_range, int ispeeking);
#if defined (ENABLE_UNUSED_FUNCTION)
extern SCAN_CODE heap_scanrange_prev (THREAD_ENTRY * thread_p, OID * prev_oid, RECDES * recdes,
				      HEAP_SCANRANGE * scan_range, int ispeeking);
extern SCAN_CODE heap_scanrange_first (THREAD_ENTRY * thread_p, OID * first_oid, RECDES * recdes,
				       HEAP_SCANRANGE * scan_range, int ispeeking);
extern SCAN_CODE heap_scanrange_last (THREAD_ENTRY * thread_p, OID * last_oid, RECDES * recdes,
				      HEAP_SCANRANGE * scan_range, int ispeeking);
#endif

extern bool heap_does_exist (THREAD_ENTRY * thread_p, OID * class_oid, const OID * oid);
extern bool heap_is_object_not_null (THREAD_ENTRY * thread_p, OID * class_oid, const OID * oid);
extern int heap_get_num_data_pages (THREAD_ENTRY * thread_p, const HFID * hfid, int *num_pages);
/* heap_get_num_objects () returns NO_ERROR / ER_FAILED and hands the count back through nobjs (CBRD-27140);
 * heap_estimate () below still returns *npages (or -1 on error) -- do not test the two the same way. */
extern int heap_get_num_objects (THREAD_ENTRY * thread_p, const HFID * hfid, int *npages, INT64 * nobjs,
				 int *avg_length);
extern int heap_get_class_repl_on (THREAD_ENTRY * thread_p, const OID * class_oid, bool * repl_on);

extern int heap_estimate (THREAD_ENTRY * thread_p, const HFID * hfid, int *npages, INT64 * nobjs, int *avg_length);
extern int heap_estimate_num_objects (THREAD_ENTRY * thread_p, const HFID * hfid);

extern int heap_get_class_name (THREAD_ENTRY * thread_p, const OID * class_oid, char **class_name);
extern int heap_get_class_name_alloc_if_diff (THREAD_ENTRY * thread_p, const OID * class_oid, char *guess_classname,
					      char **class_name_out);
extern int heap_get_class_tde_algorithm (THREAD_ENTRY * thread_p, const OID * class_oid, TDE_ALGORITHM * tde_algo);
extern int heap_get_class_partitions (THREAD_ENTRY * thread_p, const OID * class_oid, OR_PARTITION ** parts,
				      int *parts_count);
extern void heap_clear_partition_info (THREAD_ENTRY * thread_p, OR_PARTITION * parts, int parts_count);
extern int heap_get_class_supers (THREAD_ENTRY * thread_p, const OID * class_oid, OID ** super_oids, int *count);
#if defined (ENABLE_UNUSED_FUNCTION)
extern char *heap_get_class_name_with_is_class (THREAD_ENTRY * thread_p, const OID * oid, int *isclass);
#endif
extern int heap_attrinfo_start (THREAD_ENTRY * thread_p, const OID * class_oid, int requested_num_attrs,
				const ATTR_ID * attrid, HEAP_CACHE_ATTRINFO * attr_info);
extern void heap_attrinfo_end (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info);
extern int heap_attrinfo_switch_class (THREAD_ENTRY * thread_p, const OID * class_oid, HEAP_CACHE_ATTRINFO * attr_info);
extern int heap_attrinfo_clear_dbvalues (HEAP_CACHE_ATTRINFO * attr_info);
extern void heap_attrinfo_bind_unset_to_null (HEAP_CACHE_ATTRINFO * attr_info);
extern int heap_attrvalue_ensure_oos_buf (THREAD_ENTRY * thread_p, HEAP_ATTRVALUE * value, int needed_size);
/* *INDENT-OFF* */
extern int heap_attrinfo_read_dbvalues (THREAD_ENTRY * thread_p, const OID * inst_oid, RECDES * recdes,
					HEAP_CACHE_ATTRINFO * attr_info, const heap_pending_record *pending = nullptr);
/* *INDENT-ON* */
extern int heap_attrinfo_read_dbvalues_lazy (THREAD_ENTRY * thread_p, const OID * inst_oid, RECDES * recdes,
					     HEAP_CACHE_ATTRINFO * attr_info);
extern int heap_attrinfo_read_dbvalues_without_oid (THREAD_ENTRY * thread_p, RECDES * recdes,
						    HEAP_CACHE_ATTRINFO * attr_info);
extern int heap_attrinfo_delete_lobfile (THREAD_ENTRY * thread_p, RECDES * recdes, HEAP_CACHE_ATTRINFO * attr_info);
extern DB_VALUE *heap_attrinfo_access (ATTR_ID attrid, HEAP_CACHE_ATTRINFO * attr_info);
extern int heap_attrinfo_set (const OID * inst_oid, ATTR_ID attrid, DB_VALUE * attr_val,
			      HEAP_CACHE_ATTRINFO * attr_info);
extern int heap_attrinfo_set_converted (const OID * inst_oid, ATTR_ID attrid, DB_VALUE * attr_val,
					HEAP_CACHE_ATTRINFO * attr_info, const TP_DOMAIN * domain, DB_TYPE value_type,
					TP_VALUE_CONVERTER conv);
extern SCAN_CODE heap_attrinfo_transform_to_disk (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info,
						  RECDES * old_recdes, record_descriptor * new_recdes);
extern SCAN_CODE heap_attrinfo_transform_to_disk_keep_form (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info,
							    RECDES * old_recdes, record_descriptor * new_recdes);
extern SCAN_CODE heap_attrinfo_transform_to_disk_except_lobfile (THREAD_ENTRY * thread_p,
								 HEAP_CACHE_ATTRINFO * attr_info, RECDES * old_recdes,
								 record_descriptor * new_recdes);

/* *INDENT-OFF* */
extern SCAN_CODE heap_attrinfo_prepare_record (THREAD_ENTRY *thread_p, HEAP_CACHE_ATTRINFO *attr_info,
    RECDES *old_recdes, heap_pending_record *pending, bool copy_lobs = true, bool reuse_oos_stubs = false);
extern SCAN_CODE heap_attrinfo_prepare_key_probe_record (THREAD_ENTRY *thread_p, HEAP_CACHE_ATTRINFO *attr_info,
    heap_pending_record *pending);
/* *INDENT-ON* */

extern DB_VALUE *heap_attrinfo_generate_key (THREAD_ENTRY * thread_p, int n_atts, int *att_ids, int *atts_prefix_length,
					     HEAP_CACHE_ATTRINFO * attr_info, RECDES * recdes, DB_VALUE * dbvalue,
					     char *buf, FUNCTION_INDEX_INFO * func_index_info,
					     TP_DOMAIN * midxkey_domain, OID * cur_oid);

extern int heap_attrinfo_start_with_index (THREAD_ENTRY * thread_p, OID * class_oid, RECDES * class_recdes,
					   HEAP_CACHE_ATTRINFO * attr_info, HEAP_IDX_ELEMENTS_INFO * idx_info);

extern int heap_attrinfo_start_with_btid (THREAD_ENTRY * thread_p, OID * class_oid, BTID * btid,
					  HEAP_CACHE_ATTRINFO * attr_info);

#if defined (ENABLE_UNUSED_FUNCTION)
extern DB_VALUE *heap_attrvalue_get_index (int value_index, ATTR_ID * attrid, int *n_btids, BTID ** btids,
					   HEAP_CACHE_ATTRINFO * idx_attrinfo);
#endif

extern HEAP_ATTRVALUE *heap_attrvalue_locate (ATTR_ID attrid, HEAP_CACHE_ATTRINFO * attr_info);
extern OR_ATTRIBUTE *heap_locate_last_attrepr (ATTR_ID attrid, HEAP_CACHE_ATTRINFO * attr_info);
/* *INDENT-OFF* */
extern DB_VALUE *heap_attrvalue_get_key (THREAD_ENTRY * thread_p, int btid_index, HEAP_CACHE_ATTRINFO * idx_attrinfo,
					 RECDES * recdes, BTID * btid, DB_VALUE * db_value, char *buf,
					 FUNC_PRED_UNPACK_INFO * func_indx_preds, TP_DOMAIN ** key_domain,
                                         const heap_pending_record *pending = nullptr);
/* *INDENT-ON* */
extern int heap_attrinfo_raw_locator (HEAP_CACHE_ATTRINFO * attr_info, ATTR_ID attrid, HEAP_RAW_LOCATOR * out);
extern int heap_attrinfo_raw_key_locator (HEAP_CACHE_ATTRINFO * attr_info, ATTR_ID attrid, HEAP_RAW_LOCATOR * out,
					  int *disk_size);

extern BTID *heap_indexinfo_get_btid (int btid_index, HEAP_CACHE_ATTRINFO * attrinfo);
extern int heap_indexinfo_get_num_attrs (int btid_index, HEAP_CACHE_ATTRINFO * attrinfo);
extern int heap_indexinfo_get_attrids (int btid_index, HEAP_CACHE_ATTRINFO * attrinfo, ATTR_ID * attrids);
extern int heap_indexinfo_get_attrs_prefix_length (int btid_index, HEAP_CACHE_ATTRINFO * attrinfo,
						   int *attrs_prefix_length, int len_attrs_prefix_length);
extern int heap_get_index_with_name (THREAD_ENTRY * thread_p, OID * class_oid, const char *index_name, BTID * btid);
extern int heap_get_indexinfo_of_btid (THREAD_ENTRY * thread_p, const OID * class_oid, const BTID * btid,
				       BTREE_TYPE * type, int *num_attrs, ATTR_ID ** attr_ids,
				       int **attrs_prefix_length, char **btnamepp, int *func_index_col_id);
extern int heap_get_referenced_by (THREAD_ENTRY * thread_p, OID * class_oid, const OID * obj_oid, RECDES * obj,
				   int *max_oid_cnt, OID ** oid_list);

extern int heap_prefetch (THREAD_ENTRY * thread_p, OID * class_oid, const OID * oid, LC_COPYAREA_DESC * prefetch);
extern DISK_ISVALID heap_check_all_pages (THREAD_ENTRY * thread_p, HFID * hfid);
extern DISK_ISVALID heap_check_heap_file (THREAD_ENTRY * thread_p, HFID * hfid, bool repair);
extern DISK_ISVALID heap_check_all_heaps (THREAD_ENTRY * thread_p, bool repair);

extern int heap_chnguess_get (THREAD_ENTRY * thread_p, const OID * oid, int tran_index);
extern int heap_chnguess_put (THREAD_ENTRY * thread_p, const OID * oid, int tran_index, int chn);
extern void heap_chnguess_clear (THREAD_ENTRY * thread_p, int tran_index);

/* Misc */
extern int xheap_get_class_num_objects_pages (THREAD_ENTRY * thread_p, const HFID * hfid, int approximation, int *nobjs,
					      int *npages);

extern int xheap_has_instance (THREAD_ENTRY * thread_p, const HFID * hfid, OID * class_oid, int has_visible_instance);

extern int heap_init_func_pred_unpack_info (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info,
					    const OID * class_oid, FUNC_PRED_UNPACK_INFO ** func_indx_preds);

extern void heap_free_func_pred_unpack_info (THREAD_ENTRY * thread_p, int n_indexes,
					     FUNC_PRED_UNPACK_INFO * func_indx_preds, int *attr_info_started);

/* auto-increment */
extern int heap_set_autoincrement_value (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info,
					 HEAP_SCANCACHE * scan_cache, int *is_set, int auto_incr_pos,
					 char *serial_name);

extern void heap_dump (THREAD_ENTRY * thread_p, FILE * fp, HFID * hfid, bool dump_records);
#if defined (SA_MODE)
extern int heap_dump_heap_file (THREAD_ENTRY * thread_p, FILE * fp, bool dump_records, const char *class_name);
#endif
extern void heap_attrinfo_dump (THREAD_ENTRY * thread_p, FILE * fp, HEAP_CACHE_ATTRINFO * attr_info, bool dump_schema);
#if defined (CUBRID_DEBUG)
extern void heap_chnguess_dump (FILE * fp);
#endif /* CUBRID_DEBUG */
extern int heap_dump_capacity (THREAD_ENTRY * thread_p, FILE * fp, const HFID * hfid);

/* partition-support */
extern OR_CLASSREP *heap_classrepr_get (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * class_recdes,
					REPR_ID reprid, int *idx_incache);
extern int heap_classrepr_free (OR_CLASSREP * classrep, int *idx_incache);
#if defined (SERVER_MODE) && !defined (NDEBUG)
/* a fix that is not given back names the caller of these */
#define heap_classrepr_get(thread_p, class_oid, class_recdes, reprid, idx_incache) \
  (RESTRACK_HERE ("class representation"), heap_classrepr_get (thread_p, class_oid, class_recdes, reprid, idx_incache))
#define heap_attrinfo_start(thread_p, class_oid, requested_num_attrs, attrid, attr_info) \
  (RESTRACK_HERE ("attribute information"), \
   heap_attrinfo_start (thread_p, class_oid, requested_num_attrs, attrid, attr_info))
#endif /* SERVER_MODE && !NDEBUG */
extern void heap_classrepr_pin_begin (void);
extern void heap_classrepr_pin_end (void);
extern REPR_ID heap_get_class_repr_id (THREAD_ENTRY * thread_p, OID * class_oid);
extern int heap_classrepr_find_index_id (OR_CLASSREP * classrepr, const BTID * btid);
extern int heap_attrinfo_set_uninitialized_global (THREAD_ENTRY * thread_p, OID * inst_oid, RECDES * recdes,
						   HEAP_CACHE_ATTRINFO * attr_info);

/* Recovery functions */
extern int heap_rv_redo_newpage (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_redo_newpage_reuse_oid (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_undoredo_pagehdr (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_undoredo_stats (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_bsmap_init (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_bsmap_entries (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_bsmap_link (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_undo_mark_page_in_heap (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_redo_mark_page_in_heap (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void heap_rv_dump_statistics (FILE * fp, int ignore_length, void *data);
extern void heap_rv_dump_chain (FILE * fp, int ignore_length, void *data);
extern int heap_rv_undo_insert (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_redo_insert (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_mvcc_redo_insert (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_undo_delete (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_redo_delete (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_mvcc_undo_delete (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_mvcc_undo_delete_overflow (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_mvcc_redo_delete_home (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_mvcc_redo_delete_overflow (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_mvcc_redo_delete_newhome (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_redo_mark_reusable_slot (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_undo_update (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_redo_update (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_undoredo_update (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_redo_reuse_page (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_redo_reuse_page_reuse_oid (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern void heap_rv_dump_reuse_page (FILE * fp, int ignore_length, void *data);
extern int heap_rv_mark_deleted_on_undo (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_mark_deleted_on_postpone (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_undo_create_aux_files (THREAD_ENTRY * thread_p, LOG_RCV * rcv);

extern int heap_get_class_info (THREAD_ENTRY * thread_p, const OID * class_oid, HFID * hfid_out,
				FILE_TYPE * ftype_out, bool * found);
extern int heap_get_class_hfid (THREAD_ENTRY * thread_p, const OID * class_oid, HFID * hfid_out, FILE_TYPE * ftype_out);
/* Reads exactly size bytes of the source at offset. The source's total size is known up front, so the internal LOB
 * chain is written tail-first through the reverse writer without staging the payload. */
typedef int (*HEAP_INTERNAL_LOB_RANGE_READER) (void *ctx, DB_BIGINT offset, char *buf, int size);
extern int heap_internal_lob_insert_stream (THREAD_ENTRY * thread_p, const OID * class_oid,
					    HEAP_INTERNAL_LOB_RANGE_READER reader, void *reader_ctx,
					    DB_BIGINT total_bytes, DB_BIGINT bit_length,
					    INTERNAL_LOB_LOCATOR * locator);
extern int heap_internal_lob_clone_locator (THREAD_ENTRY * thread_p, const OID * class_oid, DB_TYPE lob_type,
					    const INTERNAL_LOB_LOCATOR * source_locator,
					    INTERNAL_LOB_LOCATOR * locator);
extern int heap_internal_lob_move_to_partition (THREAD_ENTRY * thread_p, const OID * class_oid,
						const OID * source_class_oid, DB_TYPE lob_type,
						const INTERNAL_LOB_LOCATOR * source_locator,
						INTERNAL_LOB_LOCATOR * locator);
extern int heap_internal_lob_insert_value (THREAD_ENTRY * thread_p, const OID * class_oid, const DB_VALUE * value,
					   INTERNAL_LOB_LOCATOR * locator);
extern int heap_cache_class_info (THREAD_ENTRY * thread_p, const OID * class_oid, HFID * hfid, FILE_TYPE ftype);
extern int heap_get_hfid_if_cached (THREAD_ENTRY * thread_p, const OID * class_oid, HFID * hfid_out,
				    FILE_TYPE * ftype_out, bool * success);
extern int heap_compact_pages (THREAD_ENTRY * thread_p, OID * class_oid);

extern void heap_classrepr_dump_all (THREAD_ENTRY * thread_p, FILE * fp, OID * class_oid);

extern int heap_get_btid_from_index_name (THREAD_ENTRY * thread_p, const OID * p_class_oid, const char *index_name,
					  BTID * p_found_btid);

extern int heap_object_upgrade_domain (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * upd_scancache,
				       HEAP_CACHE_ATTRINFO * attr_info, OID * oid, const ATTR_ID att_id);
/* Put a LOB this transaction created that a client workspace record carries outside the column directory of
 * CLASS_OID (of its partitioned class when CLASS_OID is a partition) into that directory: a transient source,
 * or a top-level ces source the locator entry still names, is moved; any other source is copied (CBRD-27892).
 * heap_relocate_workspace_lob_values () changes only the values of ATTR_INFO, for a caller that rebuilds the record
 * itself; heap_relocate_workspace_lobs () also rebuilds the record into PENDING. */
extern int heap_relocate_workspace_lob_values (THREAD_ENTRY * thread_p, const OID * class_oid,
					       HEAP_CACHE_ATTRINFO * attr_info, bool * relocated);
extern int heap_relocate_workspace_lobs (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * source,
					 heap_pending_record * pending, bool * relocated);
extern int heap_object_relocate_lobs (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * upd_scancache,
				      HEAP_CACHE_ATTRINFO * attr_info, OID * oid, bool * relocated);

extern int heap_header_capacity_start_scan (THREAD_ENTRY * thread_p, int show_type, DB_VALUE ** arg_values, int arg_cnt,
					    void **ptr);
extern SCAN_CODE heap_header_next_scan (THREAD_ENTRY * thread_p, int cursor, DB_VALUE ** out_values, int out_cnt,
					void *ptr);
extern SCAN_CODE heap_capacity_next_scan (THREAD_ENTRY * thread_p, int cursor, DB_VALUE ** out_values, int out_cnt,
					  void *ptr);
extern SCAN_CODE heap_oos_next_scan (THREAD_ENTRY * thread_p, int cursor, DB_VALUE ** out_values, int out_cnt,
				     void *ptr);
extern int heap_header_capacity_end_scan (THREAD_ENTRY * thread_p, void **ptr);

extern SCAN_CODE heap_page_prev (THREAD_ENTRY * thread_p, const OID * class_oid, const HFID * hfid, VPID * prev_vpid,
				 DB_VALUE ** cache_pageinfo);
extern SCAN_CODE heap_page_next (THREAD_ENTRY * thread_p, const OID * class_oid, const HFID * hfid, VPID * next_vpid,
				 DB_VALUE ** cache_pageinfo);
extern int heap_vpid_next (THREAD_ENTRY * thread_p, const HFID * hfid, PAGE_PTR pgptr, VPID * next_vpid);
extern int heap_vpid_prev (THREAD_ENTRY * thread_p, const HFID * hfid, PAGE_PTR pgptr, VPID * prev_vpid);
extern SCAN_CODE heap_get_mvcc_header (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context,
				       MVCC_REC_HEADER * mvcc_header);
extern int heap_get_mvcc_rec_header_from_overflow (PAGE_PTR ovf_page, MVCC_REC_HEADER * mvcc_header,
						   RECDES * peek_recdes);
extern int heap_set_mvcc_rec_header_on_overflow (PAGE_PTR ovf_page, MVCC_REC_HEADER * mvcc_header);
extern int heap_rv_redo_update_and_update_chain (THREAD_ENTRY * thread_p, LOG_RCV * rcv);

/* the RVHF_DELETE visited last, which pairs with the home update logged just before it */
typedef struct heap_rv_prev_version_state HEAP_RV_PREV_VERSION_STATE;
struct heap_rv_prev_version_state
{
  OID deleted_oid;
  LOG_LSA deleted_lsa;
};
extern void heap_rv_restore_prev_version (THREAD_ENTRY * thread_p, LOG_RCVINDEX rcvindex, const VPID * vpid,
					  PGLENGTH offset, const LOG_LSA * lsa, const RECDES * old_home, MVCCID mvccid,
					  HEAP_RV_PREV_VERSION_STATE * state);

extern bool heap_is_big_length (int length);
extern int xheap_get_maxslotted_reclength (int &maxslotted_reclength);

extern int heap_get_class_oid_from_page (THREAD_ENTRY * thread_p, PAGE_PTR page_p, OID * class_oid);
extern bool heap_attrinfo_check_unique_index (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * attr_info,
					      ATTR_ID * att_id, int n_att_id);
extern int heap_scancache_quick_start_root_hfid (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache);
extern int heap_scancache_quick_start_with_class_oid (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache,
						      OID * class_oid);
extern int heap_scancache_quick_start_with_class_hfid (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache,
						       const HFID * hfid);
extern int heap_scancache_quick_start_modify_with_class_oid (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache,
							     OID * class_oid);
extern void heap_create_insert_context (HEAP_OPERATION_CONTEXT * context, HFID * hfid_p, OID * class_oid_p,
					RECDES * recdes_p, HEAP_SCANCACHE * scancache_p);
extern void heap_create_delete_context (HEAP_OPERATION_CONTEXT * context, HFID * hfid_p, OID * oid_p, OID * class_oid_p,
					HEAP_SCANCACHE * scancache_p);
extern void heap_create_update_context (HEAP_OPERATION_CONTEXT * context, HFID * hfid_p, OID * oid_p, OID * class_oid_p,
					RECDES * recdes_p, HEAP_SCANCACHE * scancache_p, UPDATE_INPLACE_STYLE in_place);
extern int heap_insert_logical (THREAD_ENTRY * thread_p, HEAP_OPERATION_CONTEXT * context, PGBUF_WATCHER * home_hint_p);
extern int heap_delete_logical (THREAD_ENTRY * thread_p, HEAP_OPERATION_CONTEXT * context);
extern int heap_update_logical (THREAD_ENTRY * thread_p, HEAP_OPERATION_CONTEXT * context);

extern int heap_initialize_hfid_table (void);
extern void heap_finalize_hfid_table (void);
extern int heap_delete_hfid_from_cache (THREAD_ENTRY * thread_p, OID * class_oid);

extern void heap_page_set_vacuum_status_none (THREAD_ENTRY * thread_p, PAGE_PTR heap_page);
extern MVCCID heap_page_get_max_mvccid (THREAD_ENTRY * thread_p, PAGE_PTR heap_page);
extern HEAP_PAGE_VACUUM_STATUS heap_page_get_vacuum_status (THREAD_ENTRY * thread_p, PAGE_PTR heap_page);
extern bool heap_remove_page_on_vacuum (THREAD_ENTRY * thread_p, PAGE_PTR * page_ptr, HFID * hfid);

extern int heap_rv_nop (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_rv_update_chain_after_mvcc_op (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern INT16 heap_rv_remove_flags_from_offset (INT16 offset);

extern void heap_bestspace_feedback (THREAD_ENTRY * thread_p, const HFID * hfid, PAGE_PTR pgptr);
extern bool heap_bestspace_classify_page (THREAD_ENTRY * thread_p, PAGE_PTR pgptr, OID * class_oid,
					  std::uint8_t * code);

/* what the rollback hook keeps from one undone heap record to the next, within one rollback: the heaps of the classes
 * it saw last, and their bestspaces once absorbed. See heap_bestspace_rollback_feedback () */
#define HEAP_BSMAP_ROLLBACK_CLASSES 4
typedef struct heap_bsmap_rollback_cache HEAP_BSMAP_ROLLBACK_CACHE;
struct heap_bsmap_rollback_cache
{
  std::uint64_t hfid_generation;	/* the HFID cache's invalidation clock the entries were looked up under */
  std::uint64_t registry_generation;	/* the bestspace registry's destroy count the entries were looked up under */
  int used;
  int next;			/* the entry to replace once all are used */
  OID class_oid[HEAP_BSMAP_ROLLBACK_CLASSES];
  HFID hfid[HEAP_BSMAP_ROLLBACK_CLASSES];
  /* *INDENT-OFF* */
  cubstorage::bestspace *bestspace[HEAP_BSMAP_ROLLBACK_CLASSES];	/* absorbed, or NULL: not looked up yet */
  /* *INDENT-ON* */
};
extern void heap_bestspace_rollback_init (HEAP_BSMAP_ROLLBACK_CACHE * cache);
extern void heap_bestspace_rollback_feedback (THREAD_ENTRY * thread_p, HEAP_BSMAP_ROLLBACK_CACHE * cache,
					      PAGE_PTR pgptr);

typedef struct heap_bsmap_audit HEAP_BSMAP_AUDIT;
struct heap_bsmap_audit
{
  int pages;			/* data pages walked (the header page included) */
  int under;			/* the map's tier is lower than the page's: hidden space */
  int missing;			/* the map does not know the page */
  int unverified;		/* the map holds UNVERIFIED for the page */
  int repaired;			/* fed back with repair */
  int orphans;			/* orphan map pages in the chain: flagged BESTSPACE, not in the header's list */
  int refused;			/* damaged orphans heap_bsmap_free_orphan () would not take; not in orphans */
  int freed;			/* orphan map pages freed with repair */
};
extern int heap_bestspace_audit (THREAD_ENTRY * thread_p, HFID * hfid, bool repair, HEAP_BSMAP_AUDIT * audit);
extern bool heap_bestspace_is_heap_rcvindex (LOG_RCVINDEX rcvindex);
extern void heap_bestspace_rv_record (THREAD_ENTRY * thread_p, PAGE_PTR pgptr);
extern void heap_bestspace_rv_record_chain (THREAD_ENTRY * thread_p, const VPID * vpid, const char *data, int length,
					    const LOG_LSA * lsa);
extern void heap_bestspace_rv_start (void);
extern void heap_bestspace_rv_finish (THREAD_ENTRY * thread_p);
extern void heap_bestspace_drop (const VFID * vfid);
extern void heap_bestspace_quiesce (const VFID * vfid, bool retire);
extern void heap_bestspace_end_quiesce (const VFID * vfid);
extern int heap_bestspace_checkpoint (THREAD_ENTRY * thread_p, bool * busy);
extern int heap_bsmap_free_orphan (THREAD_ENTRY * thread_p, const HFID * hfid, const VPID * vpid, bool * busy);
extern void heap_bestspace_daemon_init (void);
extern void heap_bestspace_daemon_destroy (void);

extern int heap_rv_mvcc_redo_redistribute (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
extern int heap_vacuum_all_objects (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * upd_scancache, MVCCID threshold_mvccid);
extern SCAN_CODE heap_get_visible_version (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid, RECDES * recdes,
					   HEAP_SCANCACHE * scan_cache, int ispeeking, int old_chn,
					   HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy);
extern SCAN_CODE heap_scan_get_visible_version (THREAD_ENTRY * thread_p, const OID * oid, OID * class_oid,
						RECDES * recdes, RECDES * forward_recdes, HEAP_SCANCACHE * scan_cache,
						int ispeeking, int old_chn,
						HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy,
						bool is_cached_scan = false);
extern SCAN_CODE heap_get_last_version (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context);
extern void heap_clean_get_context (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context);
extern void heap_init_get_context (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, const OID * oid,
				   OID * class_oid, RECDES * recdes, HEAP_SCANCACHE * scan_cache, int ispeeking,
				   int old_chn, HEAP_RECDES_CONSUMPTION_POLICY recdes_consumption_policy);
extern int heap_prepare_object_page (THREAD_ENTRY * thread_p, const OID * oid, PGBUF_WATCHER * page_watcher_p,
				     PGBUF_LATCH_MODE latch_mode);
extern SCAN_CODE heap_prepare_get_context (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, bool is_heap_scan,
					   NON_EXISTENT_HANDLING non_ex_handling_type);
extern SCAN_CODE heap_get_record_data_when_all_ready (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context);
extern SCAN_CODE heap_get_visible_version_internal (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context,
						    bool is_heap_scan);
extern SCAN_CODE heap_get_class_record (THREAD_ENTRY * thread_p, const OID * class_oid, RECDES * recdes_p,
					HEAP_SCANCACHE * scan_cache, int ispeeking);
extern int heap_rv_undo_ovf_update (THREAD_ENTRY * thread_p, LOG_RCV * rcv);

extern int heap_get_hfid_from_vfid (THREAD_ENTRY * thread_p, const VFID * vfid, HFID * hfid);
extern int heap_scan_cache_allocate_area (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache_p, int size);
extern bool heap_is_page_header (THREAD_ENTRY * thread_p, PAGE_PTR page);

extern int heap_alloc_new_page (THREAD_ENTRY * thread_p, HFID * hfid, OID class_oid, PGBUF_WATCHER * home_hint_p,
				VPID * new_page_vpid);

extern int heap_alloc_new_pages (THREAD_ENTRY * thread_p, HFID * hfid, int npages, VPID * new_page_vpids,
				 PGBUF_WATCHER * new_pg_watcher, cubstorage::bestspace * bestspace);

extern int heap_nonheader_page_capacity ();
extern int heap_oos_auto_inline_target_size (void);
extern int heap_oos_check_trigger_threshold (void);
extern int heap_oos_check_trigger_threshold_for_page_size (PGLENGTH io_page_size);
extern int heap_oos_inline_target_size (const OID * class_oid);

extern int heap_rv_postpone_append_pages_to_heap (THREAD_ENTRY * thread_p, LOG_RCV * recv);
extern int heap_rv_postpone_mark_pages_in_heap (THREAD_ENTRY * thread_p, LOG_RCV * recv);
extern void heap_rv_dump_append_pages_to_heap (FILE * fp, int length, void *data);

extern bool heap_oos_find_vfid (THREAD_ENTRY * thread_p, const HFID * hfid, VFID * oos_vfid, bool docreate);
extern bool heap_oos_find_vfid_nowait (THREAD_ENTRY * thread_p, const HFID * hfid, VFID * oos_vfid);
extern bool heap_oos_find_vfid_by_type (THREAD_ENTRY * thread_p, const HFID * hfid, FILE_TYPE file_type, VFID * vfid,
					bool docreate);
extern bool heap_oos_find_both_vfids (THREAD_ENTRY * thread_p, const HFID * hfid, VFID * oos_vfid,
				      VFID * internal_lob_vfid);
extern bool heap_oos_find_both_vfids_nowait (THREAD_ENTRY * thread_p, const HFID * hfid, VFID * oos_vfid,
					     VFID * internal_lob_vfid);
extern bool heap_internal_lob_find_vfid (THREAD_ENTRY * thread_p, const HFID * hfid, VFID * lob_vfid, bool docreate);
extern int heap_internal_lob_get_class_vfid (THREAD_ENTRY * thread_p, const OID * class_oid, VFID * lob_vfid);
extern bool heap_recdes_contains_oos (const RECDES * record);
extern bool heap_recdes_has_valid_header (const RECDES * record);

/* Read raw variable-offset-table entries, including their flag bits. The pair accessor checks both entries. */
extern int heap_recdes_get_var_offset_entry (const RECDES * recdes, int location, int *entry_out);
extern int heap_recdes_get_var_offset_pair (const RECDES * recdes, int location, int *entry_out, int *next_entry_out);

/* Locates the OOS inline stub of variable attribute `location` after checking that its field is exactly one
 * stub inside the record. Every stub reader and the replica fixup locate the stub through it; the heap
 * writer lays the field out itself and bounds it against its own buffer (CBRD-26950). */
extern int heap_recdes_get_oos_inline_stub (const RECDES * recdes, int location, char **stub_out);

// *INDENT-OFF*
extern void heap_log_postpone_heap_append_pages (THREAD_ENTRY * thread_p, const HFID * hfid, const OID * class_oid,
						 const std::vector<VPID> &heap_pages_array);
// *INDENT-ON*

// Currently heap_file.c uses GNU indent as formatting tool and it does not support C++,
// so we need to turn off indent for this part of code.
// TODO: Rename heap_file.c to heap_file.cpp and enable C++ formatting in indent tool, then we can remove the following lines.

// *INDENT-OFF*
struct oos_chain_ref;		// oos_file.hpp: head OOS OID + identity stamp
using OOS_REF_VECTOR = std::vector<oos_chain_ref>;
struct heap_oos_reference
{
  oos_chain_ref ref;		/* head OOS OID + identity stamp */
  DB_BIGINT disk_length;
  DB_TYPE type;
  int variable_index;
};
using HEAP_OOS_REFERENCE = struct heap_oos_reference;
using HEAP_OOS_REFERENCE_VECTOR = std::vector<HEAP_OOS_REFERENCE>;
using OOS_REF_SMALL_VECTOR = oos_small_vector<oos_chain_ref, 8>;
using HEAP_OOS_REFERENCE_SMALL_VECTOR = oos_small_vector<HEAP_OOS_REFERENCE, 8>;
// *INDENT-ON*

/* Parses every OOS inline stub of record, of any kind (ordinary OOS or Internal LOB), into a chain reference
 * (head OOS OID + identity stamp), the value the delete paths hand to oos_delete (CBRD-26950). A stub whose field
 * is malformed fails with ER_HEAP_OOS_BAD_INLINE_HEADER (error set) and leaves oos_refs empty; an offset table
 * without a terminator or without any OOS entry still fails with ER_FAILED. */
extern int heap_recdes_get_oos_refs (const RECDES * record, OOS_REF_VECTOR & oos_refs);
/* *INDENT-OFF* */
extern int heap_recdes_get_oos_refs (const RECDES * record, OOS_REF_SMALL_VECTOR & oos_refs);
/* The same references with the kind each stub holds (CLOB, BLOB or ordinary OOS) and its length; errors are reported
 * as by heap_recdes_get_oos_refs. */
/* skip_pending_stubs: the record is prepared, not finalized; its deferred values are left out. */
extern int heap_recdes_get_oos_references (THREAD_ENTRY * thread_p, const RECDES * record,
					   HEAP_OOS_REFERENCE_VECTOR & oos_references, bool skip_pending_stubs = false);
extern int heap_recdes_get_oos_references (THREAD_ENTRY * thread_p, const RECDES * record,
					   HEAP_OOS_REFERENCE_SMALL_VECTOR & oos_references, bool skip_pending_stubs = false);
/* *INDENT-ON* */

/* lob */
extern int heap_rv_lob_remove_dir (THREAD_ENTRY * thread_p, LOG_RCV * rcv);
#endif /* _HEAP_FILE_H_ */
