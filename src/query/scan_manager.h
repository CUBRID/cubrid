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
 * Scan (Server Side)
 */

#ifndef _SCAN_MANAGER_H_
#define _SCAN_MANAGER_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include <cstddef>		/* offsetof for paired pisid/isid layout asserts */
#include <time.h>
#if defined(SERVER_MODE)
#include "json_builder.h"
#endif

#include "btree.h"		/* TODO: for BTREE_SCAN */
#include "heap_file.h"		/* for HEAP_SCANCACHE */
#include "method_scan.hpp"	/* METHOD_SCAN_ID */
#include "dblink_scan.h"
#include "oid.h"		/* for OID */
#include "query_evaluator.h"
#include "query_list.h"
#include "access_json_table.hpp"
#include "scan_json_table.hpp"
#include "storage_common.h"	/* for PAGEID */
#include "thread_entry.hpp"	/* for OOS_READ_STATS */
#include "query_hash_scan.h"
#include "file_manager.h"	/* FILE_PARTIAL_SECTOR */

#include <atomic>
#include <cstdint>
#include <mutex>
#include <new>
#include <type_traits>
#include <vector>

#include "memory_private_allocator.hpp"	/* cubmem::no_refusal */
#include "runtime_memory.h"

// forward definitions
struct indx_info;
typedef struct indx_info INDX_INFO;
struct key_range;
struct key_val_range;

struct regu_variable_list_node;
struct val_descr;
typedef struct val_descr VAL_DESCR;
struct valptr_list_node;

struct DOMAIN_KEY_RANGES;
// *INDENT-OFF*
namespace cubxasl
{
  struct pred_expr;
}
using PRED_EXPR = cubxasl::pred_expr;
// *INDENT-ON*

/*
 *       	TYPEDEFS RELATED TO THE SCAN DATA STRUCTURES
 */

#define IDX_COV_DEFAULT_TUPLES 200

typedef enum
{
  S_HEAP_SCAN = 1,
  S_PARALLEL_HEAP_SCAN,
  S_PARALLEL_LIST_SCAN,
  S_PARALLEL_INDEX_SCAN,
  S_CLASS_ATTR_SCAN,
  S_INDX_SCAN,
  S_LIST_SCAN,
  S_SET_SCAN,
  S_JSON_TABLE_SCAN,
  S_METHOD_SCAN,
  S_VALUES_SCAN,		/* regu_values_list scan */
  S_SHOWSTMT_SCAN,
  S_HEAP_SCAN_RECORD_INFO,	/* similar to heap scan but saving record info (and maybe tuple data too). iterates
				 * through all slots even if they do not contain data. */
  S_HEAP_PAGE_SCAN,		/* scans heap pages and queries for page information */
  S_INDX_KEY_INFO_SCAN,		/* scans b-tree and queries for key info */
  S_INDX_NODE_INFO_SCAN,	/* scans b-tree nodes for info */
  S_DBLINK_SCAN,		/* scans dblink */
  S_HASH_PROBE_SCAN		/* streaming hash join probe stage */
} SCAN_TYPE;

typedef struct dblink_scan_id DBLINK_SCAN_ID;
struct dblink_scan_id
{
  DBLINK_SCAN_INFO scan_info;	/* information for dblink */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
};

/* The page batch's objects between two opens of one scan (expr_batch.h).  A correlated subquery opens its scan once
 * per outer row, and the plan -- built from the clone's compiled filter, its operand program and its attribute
 * caches, which a non-final clear leaves settled -- would be built as many times.  scan_end_scan () parks the plan,
 * the chunk and the scan's buffers here, on the scan's access spec, with their per-scan state cleared;
 * scan_batch_open_internal () takes them back when the next open is built from the same inputs (the identity
 * below: another class -- the next partition --, another filter form or consumer frees them and builds anew) and
 * rebinds what is the execution's (the runtime filter); qexec_clear_xasl () frees them at the end of the execution
 * with the spec's other values (scan_batch_keep_free ()).  Allocated, filled and freed on the thread that executes
 * the clone, whose private heap holds the plan's arrays: a clone is run by one thread per execution, that thread's
 * final clear releases it, and a parallel worker clears its own clone in its finalize. */
struct access_spec_node;
/* The page batch's shape as the trace's plan section shows it beside the compiled expressions
 * (qdump_print_plan_detail_text ()): which of the data filter's terms run on the batch, which output columns it
 * computes as vectors, whether it accumulates the aggregates.  The plan itself is parked or freed when the scan ends,
 * before the trace is written, so the scan keeps these numbers (expr_batch_plan_shape ()). */
typedef struct scan_batch_shape SCAN_BATCH_SHAPE;
struct scan_batch_shape
{
  bool built;			/* a plan was built for the scan */
  int filter_raw;		/* the data filter's terms the batch evaluates on its vectors ... */
  int filter_row;		/* ... and the ones it evaluates per row */
  int proj_vec;			/* output columns the batch computes as vectors ... */
  int proj_rows;		/* ... and the ones left to the row path */
  int aggs;			/* aggregates the batch accumulates */
  const char *proj_why;		/* why the output list's program stays on the row path, or NULL (a static string) */
};

typedef struct scan_batch_keep SCAN_BATCH_KEEP;
struct scan_batch_keep
{
  struct expr_batch_plan *plan;
  struct expr_batch *batch;
  char *copy;			/* the kept rows' copies (hsid.batch_copy) */
  size_t copy_cap;
  /* what the plan was built from */
  OID class_oid;		/* the class scanned: another partition of the spec rebuilds */
  const void *scan_prog;	/* the filter's compiled form (PRED_EXPR.scan_prog), or NULL */
  const PRED_EXPR *pred_expr;
  const void *agg_list;
  const void *proj;
  const void *proj_prog;
  const void *gby_prog;		/* a hash GROUP BY's mapping: its program and counts (the map itself is made per open) */
  int gby_n_aggs;
  int gby_n_keys;
  bool has_gby;
  bool has_hbuild;
  int hbuild_key_cnt;
  bool for_consumer;		/* opened by a consumer (scan_batch_open ()), not by a filter iterator */
  bool page_is_copy;		/* built for a scan that reads a copy of its pages (EXPR_BATCH_INPUTS.page_is_copy) */
  HEAP_CACHE_ATTRINFO *pred_attr_cache;
  HEAP_CACHE_ATTRINFO *rest_attr_cache;
  const val_descr *vd;		/* the execution's: the constants the leaves resolved through it live as long as it */
  bool has_rtf;			/* the plan was built with runtime filter term(s) */
  const char *declined_why;	/* no plan: the build declined these inputs, and why -- the next open from the same
				 * inputs goes to the row path without building again */
};

typedef struct scan_oos_read_ahead SCAN_OOS_READ_AHEAD;
struct scan_oos_read_ahead
{
  bool enabled;			/* hinting OOS head pages: the scan resolved an OOS value of a target column */
  bool armed;			/* eligible, waiting for the scan to resolve one (HEAP_ATTRVALUE.oos_value_read) */
  bool target_pred;
  bool eager_only;
  bool skip_first_page;
  bool ahead_eof;
  int max_pages;
  int window_pages;
  int pages_consumed;		/* listed pages the scan fixed in this pass */
  int pages_hinted;
  int idle_windows;		/* windows in a row that handed no page to the OS */
  int rest_pages;		/* listed pages to pass before the read-ahead may start again */
  int rest_length;		/* the last rest's length; doubled by the next one, 0 after a useful window */
  int ahead_sect;
  size_t ahead_pgoffset;
};

typedef struct heap_scan_id HEAP_SCAN_ID;
struct heap_scan_id
{
  OID curr_oid;			/* current object identifier */
  OID cls_oid;			/* class object identifier */
  HFID hfid;			/* heap file identifier */
  HEAP_SCANCACHE scan_cache;	/* heap file scan_cache */
  HEAP_SCANRANGE scan_range;	/* heap file scan range */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
  SCAN_ATTRS pred_attrs;	/* attr info from predicates */
  regu_variable_list_node *rest_regu_list;	/* regulator variable list */
  SCAN_ATTRS rest_attrs;	/* attr info from other than preds */
  bool caches_inited;		/* are the caches initialized?? */
  bool scancache_inited;
  bool scanrange_inited;
  DB_VALUE **cache_recordinfo;	/* cache for record information */
  regu_variable_list_node *recordinfo_regu_list;	/* regulator variable list for record info */

  /* Page batch (expr_batch.h): the scan's rows are taken a page at a time and the consumer
   * evaluates them as arrays; the scan holds the page while a batch is out.  Opened by the
   * consumer that can take a batch (scan_batch_open ()), released with the scan. */
  struct expr_batch_plan *batch_plan;
  struct expr_batch *batch;
  int batch_state;		/* 0 untried, 1 active, 2 declined (the row path) */
  VPID batch_vpid;		/* the page the batch holds.  Who lets it go: with cache_last_fix_page the scan cache
				 * (heap_scancache_end ()); without it the batch (scan_batch_release_page (), from
				 * scan_end_scan () and the rewind) -- never both */
  bool batch_started;		/* serial walk: the first page was fixed */
  bool batch_rowmode;		/* scan_next_scan () walks the held page row by row (a page the batch handed back) */
  const char *batch_why_not;	/* trace: why the batch declined */
  SCAN_BATCH_SHAPE batch_shape;	/* trace: the plan's shape, kept when the plan goes (scan_batch_park ()) */
  /* the filter iterator (scan_batch_open_filter ()): scan_next_scan () itself runs the filter a chunk at a time and
   * hands out the rows it kept one by one */
  bool batch_iter;
  bool batch_page_more;		/* the held page has rows past the chunk */
  bool batch_off_page;		/* the walk stopped, nothing collected, at a record whose visible version is not on
				 * the page (scan_batch_collect_chunk ()) */
  int batch_pos;		/* the next kept row of the chunk to hand out */
  int batch_slot;		/* the page walk's position (scan_batch_collect_chunk ()) */
  int batch_last_slot;		/* the slot of the row handed out last */
  char *batch_copy;		/* the kept rows' records, copied before the page is let go */
  size_t batch_copy_cap;
  struct access_spec_node *batch_spec;	/* the spec the batch was opened on: scan_end_scan () parks the plan in its
					 * keep (SCAN_BATCH_KEEP); NULL frees it */
  struct xasl_node *batch_rtf_xasl;	/* XASL node owning rtf_list for batch filter iterator accounting, or NULL */

  /* sector-based heap scan (CBRD-28043): the scan reads the page bitmap its open took (after the statement's
   * snapshot) in file order instead of following the page links; a rewind walks the same bitmap again, unless the
   * snapshot was rebuilt since (page_list_build): the rest of the open then follows the links */
  bool sector_order;
  const FILE_FTAB_COLLECTOR *page_list;	/* the page bitmap, the access spec's (page_list_keep); NULL when the scan
					 * follows the links */
  int page_list_sect;		/* the walk's sector in page_list */
  size_t page_list_pgoffset;	/* the walk's next page offset in that sector */
  VPID page_list_vpid;		/* the row path's page; NULL to take the next listed page */
  unsigned int page_list_build;	/* the snapshot build the bitmap followed (MVCC_SNAPSHOT.build_serial) */
  bool ahead_single;		/* the scan's XASL may stop at its first row (EXISTS, LIMIT, inst_num) */
  SCAN_OOS_READ_AHEAD oos_ra;	/* sliding-window OOS head-page read-ahead state (CBRD-27791) */
};				/* Regular Heap File Scan Identifier */

namespace parallel_scan
{
  enum class RESULT_TYPE;
  class accumulative_trace_storage;	// forward declaration
}

typedef struct parallel_heap_scan_id PARALLEL_HEAP_SCAN_ID;
struct parallel_heap_scan_id
{
  OID curr_oid;			/* current object identifier */
  OID cls_oid;			/* class object identifier */
  HFID hfid;			/* heap file identifier */
  HEAP_SCANCACHE scan_cache;	/* heap file scan_cache */
  HEAP_SCANRANGE scan_range;	/* heap file scan range */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
  SCAN_ATTRS pred_attrs;	/* attr info from predicates */
  regu_variable_list_node *rest_regu_list;	/* regulator variable list */
  SCAN_ATTRS rest_attrs;	/* attr info from other than preds */
  bool caches_inited;		/* are the caches initialized?? */
  bool scancache_inited;
  bool scanrange_inited;
  DB_VALUE **cache_recordinfo;	/* cache for record information */
  regu_variable_list_node *recordinfo_regu_list;	/* regulator variable list for record info */
  /* the page batch fields of heap_scan_id, in the same place: the two layouts alias each other
   * (a scan goes between S_HEAP_SCAN and S_PARALLEL_HEAP_SCAN) */
  struct expr_batch_plan *batch_plan;
  struct expr_batch *batch;
  int batch_state;
  VPID batch_vpid;
  bool batch_started;
  bool batch_rowmode;
  const char *batch_why_not;
  SCAN_BATCH_SHAPE batch_shape;
  bool batch_iter;
  bool batch_page_more;
  bool batch_off_page;
  int batch_pos;
  int batch_slot;
  int batch_last_slot;
  char *batch_copy;
  size_t batch_copy_cap;
  struct access_spec_node *batch_spec;
  struct xasl_node *batch_rtf_xasl;
  /* the sector-based heap scan fields of heap_scan_id, in the same place (a scan goes between the two layouts:
   * the parallel fields below must survive a serial open, e.g. the trace storage across partitions) */
  bool sector_order;
  const FILE_FTAB_COLLECTOR *page_list;
  int page_list_sect;
  size_t page_list_pgoffset;
  VPID page_list_vpid;
  unsigned int page_list_build;
  bool ahead_single;
  SCAN_OOS_READ_AHEAD oos_ra;
  // *INDENT-OFF*
  #if !WINDOWS
  parallel_scan::RESULT_TYPE result_type;
  void * manager;
  parallel_scan::accumulative_trace_storage * trace_storage;
  #endif
  // *INDENT-ON*
};				/* Heap PARALLEL Scan Identifier */

typedef struct parallel_list_scan_id PARALLEL_LIST_SCAN_ID;
struct parallel_list_scan_id
{
  // *INDENT-OFF*
  #if !WINDOWS
  parallel_scan::RESULT_TYPE result_type;
  void * manager;
  parallel_scan::accumulative_trace_storage * trace_storage;
  #endif
  // *INDENT-ON*
};				/* List PARALLEL Scan Identifier */

typedef struct parallel_index_scan_id PARALLEL_INDEX_SCAN_ID;

/* OIDs ahead of an index scan's lookup whose heap pages the OS is told about: the first window holds
 * SCAN_INDEX_READ_AHEAD_INITIAL OIDs and every next one twice the one before, up to the scan's ahead_limit, so a
 * scan that stops after a few rows told the OS about few pages; the next window is told when half of the current
 * one was looked up. The pages a query was told about and has not read yet queue on the device every session's
 * reads and log writes use, so a query keeps at most SCAN_INDEX_READ_AHEAD_DISTANCE OIDs ahead: a serial scan's
 * ahead_limit, which the workers of a parallel index scan share (each its first window at least) */
#define SCAN_INDEX_READ_AHEAD_DISTANCE 64
#define SCAN_INDEX_READ_AHEAD_INITIAL 8
#define SCAN_INDEX_READ_AHEAD_NEXT(isidp) \
  (((isidp)->ahead_distance == 0) ? SCAN_INDEX_READ_AHEAD_INITIAL \
   : MIN ((isidp)->ahead_distance * 2, (isidp)->ahead_limit))
/* INDX_SCAN_ID superset (mirrors PARALLEL_HEAP_SCAN_ID pattern); paired static_asserts pin layout */

typedef struct heap_page_scan_id HEAP_PAGE_SCAN_ID;
struct heap_page_scan_id
{
  OID cls_oid;			/* class object identifier */
  HFID hfid;			/* heap file identifier */
  VPID curr_vpid;		/* current heap page identifier */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
  DB_VALUE **cache_page_info;	/* values for page headers */
  regu_variable_list_node *page_info_regu_list;	/* regulator variable for page info */
};				/* Heap File Scan Identifier used to scan pages only (e.g. headers) */

typedef struct indx_cov INDX_COV;
struct indx_cov
{
  QFILE_LIST_ID *list_id;	/* list file identifier */
  QFILE_TUPLE_VALUE_TYPE_LIST *type_list;	/* type list */
  QFILE_TUPLE_RECORD *tplrec;	/* tuple record */
  QFILE_LIST_SCAN_ID *lsid;	/* list file scan identifier */
  VAL_DESCR *val_descr;		/* val descriptor */
  valptr_list_node *output_val_list;	/* output val list */
  regu_variable_list_node *regu_val_list;	/* regulator variable list */
  QUERY_ID query_id;		/* query id */
  int max_tuples;		/* maximum tuples stored in list_id */
  int func_index_col_id;	/* position of the function expression in the index, if it is a function index */
};

/* multiple range optimization used on range search index scan:
 * - uses memory instead of lists to store range search results
 * - drops range search faster when key condition is not fulfilled */
typedef struct range_opt_item RANGE_OPT_ITEM;
struct range_opt_item
{
  DB_VALUE index_value;		/* index value (MIDXKEY) as it is read from B+ tree. */
  OID inst_oid;			/* instance OID corresponding to index key */
};

typedef struct multi_range_opt MULTI_RANGE_OPT;
struct multi_range_opt
{
  bool use;			/* true/false */
  int cnt;			/* current number of entries */
  int size;			/* expected number of entries */
  int num_attrs;		/* number of order by attributes */
  bool *is_desc_order;		/* sorting in descending order */
  int *sort_att_idx;		/* index of MIDXKEY attribute on which the sort is performed */
  QFILE_TUPLE_RECORD tplrec;	/* tuple record to dump MIDXKEYs into */
  TP_DOMAIN **sort_col_dom;	/* sorting column domain */
  RANGE_OPT_ITEM **top_n_items;	/* array with top n items */
  RANGE_OPT_ITEM **buffer;	/* temporary buffer used to copy elements from top_n_items */
};

/* Index Skip Scan Operation types: Get the first valid key for the first
 * column, do a regular range search or search for the next value in the first
 * column, to use in the next regular range search.
 */
typedef enum
{
  ISS_OP_NONE,
  ISS_OP_GET_FIRST_KEY,
  ISS_OP_DO_RANGE_SEARCH,
  ISS_OP_SEARCH_NEXT_DISTINCT_KEY
}
ISS_OP_TYPE;

typedef struct index_skip_scan INDEX_SKIP_SCAN;
struct index_skip_scan
{
  bool use;
  ISS_OP_TYPE current_op;	/* one of the ISS_OP_ flags */
  key_range *skipped_range;	/* range used for iterating the distinct values on the first index column */
};

/* GROUP BY skip aggregated during the scan (CBRD-27664): the executor's state as the index scan sees it */
typedef struct indx_gby_skip INDX_GBY_SKIP;
struct indx_gby_skip
{
  /* S1 (covered): the B-tree hands each selected object to visit () instead of the covering list. key_start is true
   * for the first object of a key record; stop (out) ends the scan. */
  int (*visit) (THREAD_ENTRY * thread_p, void *arg, bool key_start, bool * stop);
  void *visit_arg;
  /* K: batch positions where a key record starts, ascending; the B-tree fills them, scan_next consumes them */
  int *key_starts;
  int key_start_cnt;
  int key_start_cap;
  int key_start_next;		/* the first mark the delivered rows have not reached */
  bool key_start;		/* set when a delivered row passed a mark; the executor clears it */
};

/* typedef struct indx_scan_id INDX_SCAN_ID; - already defined in btree.h */
struct indx_scan_id
{
  INDX_INFO *indx_info;		/* index information */
  int bt_num_attrs;		/* num of attributes of the index key */
  ATTR_ID *bt_attr_ids;		/* attr id array of the index key, indx_info's */
  ATTR_ID *vstr_ids;		/* attr id array of variable string */
  int num_vstr;			/* num of variable string attrs */
  BTREE_SCAN bt_scan;		/* index scan info. structure */
  bool one_range;		/* a single range? */
  int curr_keyno;		/* current key number */
  int curr_oidno;		/* current oid number */
  OID *curr_oidp;		/* current oid pointer */
  char *copy_buf;		/* index key copy_buf pointer info */
  BTREE_ISCAN_OID_LIST *oid_list;	/* list of object OID's */
  int oids_count;		/* Generic value of OID count that should be common for all index scan types. */
  OID cls_oid;			/* class object identifier */
  int copy_buf_len;		/* index key copy_buf length info */
  HFID hfid;			/* heap file identifier */
  HEAP_SCANCACHE scan_cache;	/* heap file scan_cache */
  SCAN_PRED key_pred;		/* key predicates(filters) */
  SCAN_ATTRS key_attrs;		/* attr info from key filter */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
  SCAN_ATTRS pred_attrs;	/* attr info from predicates */
  SCAN_PRED range_pred;		/* range predicates */
  SCAN_ATTRS range_attrs;	/* attr info from range predicates */
  regu_variable_list_node *rest_regu_list;	/* regulator variable list */
  SCAN_ATTRS rest_attrs;	/* attr info from other than preds */
  key_val_range *key_vals;	/* for eliminating duplicate ranges */
  int key_cnt;			/* number of valid ranges */
  bool iscan_oid_order;		/* index_scan_oid_order flag */
  bool need_count_only;		/* get count only, no OIDs are copied */
  bool caches_inited;		/* are the caches initialized?? */
  bool scancache_inited;
  /* TODO: Can we use these instead of BTS pointers to limits? */
  DB_BIGINT key_limit_lower;	/* lower key limit */
  DB_BIGINT key_limit_upper;	/* upper key limit */
  INDX_COV indx_cov;		/* index covering information */
  MULTI_RANGE_OPT multi_range_opt;	/* optimization for multiple range search */
  INDEX_SKIP_SCAN iss;		/* index skip scan structure */
  DB_VALUE **key_info_values;	/* Used for index key info scan */
  regu_variable_list_node *key_info_regu_list;	/* regulator variable list */
  bool check_not_vacuumed;	/* if true then during index scan, the entries will be checked if they should've been
				 * vacuumed. Used in checkdb. */
  DISK_ISVALID not_vacuumed_res;	/* The result of not vacuumed checking operation */
  int ahead_next;		/* first OID of the buffer whose heap page the OS was not told about; INT_MAX: none */
  int ahead_distance;		/* OIDs of the last whole read-ahead window; 0: none yet */
  int ahead_limit;		/* OIDs a read-ahead window holds at most */
  bool ahead_single;		/* the scan's XASL may stop at its first row (EXISTS, an inst_num () condition): the
				 * windows start after the first lookup */
  bool min_max_only_desc_pass;	/* a pass of a min/max only scan that reads the MIN/MAX aggregates' column descending:
				 * it takes MAX from its first row, so it reads the key ranges from the last */
  bool min_max_one_key;		/* a pass of a min/max only scan over a covering index reads one key: set by the
				 * executor only when no condition outside the index can reject the scan's rows */
  int nl_slice_cnt;		/* OIDs of the next outer row, read from the index when a batched nested-loop join
				 * collected the row; -1: none, the scan reads the index */
  OID *nl_slice;		/* ... and where they are */
  int nl_slice_ahead;		/* ... and how many of the first of them the join told the OS about */
  bool nl_keep_index;		/* the index stays where the collect of a held outer row stopped, in a key with more
				 * OIDs than one buffer, while the rows held ahead of it are joined from their OIDs */
  bool nl_defer_on_miss;	/* on S_BEFORE, check whether any heap page of the read OIDs is unbuffered; if so,
				 * leave the OIDs in oid_list, set nl_deferred, and return S_END for the NL batch */
  bool nl_defer_first_only;	/* with nl_defer_on_miss, check only the first OID's heap page */
  bool nl_deferred;		/* set when scan_next_index_scan () deferred the current outer row to the NL batch */
  void (*nl_miss_notify) (void *);	/* called on a heap page buffer miss, to wake a batched nested-loop join */
  void *nl_miss_arg;		/* ... argument for nl_miss_notify */
  /* Parallel index scan pending state. Set in scan_open_parallel_index_scan when the spec is
   * parallel-eligible; consumed by scan_start_scan to attempt the promotion after
   * qexec_evaluate_aggregates_optimize has had a chance to set need_count_only. NULL means
   * the spec is not eligible for parallel index scan. Owned by the scan_id. */
  void *parallel_pending;
  INDX_GBY_SKIP *gby_skip;	/* GROUP BY skip aggregated during the scan; NULL otherwise. Owned by the executor */
  bool bitmap_planned;		/* the plan reads the heap through a bitmap of the rows the index finds (the access
				 * spec's flag, set by the executor after the open) */
  bool bitmap_keep_page;	/* the block lets this scan keep its heap page between two rows (the innermost scan) */
  void *bitmap;			/* a serial bitmap heap scan's state, from its first row to its end; NULL otherwise */
};

struct parallel_index_scan_id
{
  /* mirror of INDX_SCAN_ID — keep in sync */
  INDX_INFO *indx_info;		/* index information */
  int bt_num_attrs;		/* num of attributes of the index key */
  ATTR_ID *bt_attr_ids;		/* attr id array of the index key, indx_info's */
  ATTR_ID *vstr_ids;		/* attr id array of variable string */
  int num_vstr;			/* num of variable string attrs */
  BTREE_SCAN bt_scan;		/* index scan info. structure */
  bool one_range;		/* a single range? */
  int curr_keyno;		/* current key number */
  int curr_oidno;		/* current oid number */
  OID *curr_oidp;		/* current oid pointer */
  char *copy_buf;		/* index key copy_buf pointer info */
  BTREE_ISCAN_OID_LIST *oid_list;	/* list of object OID's */
  int oids_count;		/* Generic value of OID count that should be common for all index scan types. */
  OID cls_oid;			/* class object identifier */
  int copy_buf_len;		/* index key copy_buf length info */
  HFID hfid;			/* heap file identifier */
  HEAP_SCANCACHE scan_cache;	/* heap file scan_cache */
  SCAN_PRED key_pred;		/* key predicates(filters) */
  SCAN_ATTRS key_attrs;		/* attr info from key filter */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
  SCAN_ATTRS pred_attrs;	/* attr info from predicates */
  SCAN_PRED range_pred;		/* range predicates */
  SCAN_ATTRS range_attrs;	/* attr info from range predicates */
  regu_variable_list_node *rest_regu_list;	/* regulator variable list */
  SCAN_ATTRS rest_attrs;	/* attr info from other than preds */
  key_val_range *key_vals;	/* for eliminating duplicate ranges */
  int key_cnt;			/* number of valid ranges */
  bool iscan_oid_order;		/* index_scan_oid_order flag */
  bool need_count_only;		/* get count only, no OIDs are copied */
  bool caches_inited;		/* are the caches initialized?? */
  bool scancache_inited;
  DB_BIGINT key_limit_lower;	/* lower key limit */
  DB_BIGINT key_limit_upper;	/* upper key limit */
  INDX_COV indx_cov;		/* index covering information */
  MULTI_RANGE_OPT multi_range_opt;	/* optimization for multiple range search */
  INDEX_SKIP_SCAN iss;		/* index skip scan structure */
  DB_VALUE **key_info_values;	/* Used for index key info scan */
  regu_variable_list_node *key_info_regu_list;	/* regulator variable list */
  bool check_not_vacuumed;	/* if true then during index scan, the entries will be checked if they should've been
				 * vacuumed. Used in checkdb. */
  DISK_ISVALID not_vacuumed_res;	/* The result of not vacuumed checking operation */
  int ahead_next;		/* mirror of INDX_SCAN_ID::ahead_next */
  int ahead_distance;		/* mirror of INDX_SCAN_ID::ahead_distance */
  int ahead_limit;		/* mirror of INDX_SCAN_ID::ahead_limit */
  bool ahead_single;		/* mirror of INDX_SCAN_ID::ahead_single */
  bool min_max_only_desc_pass;	/* mirror of INDX_SCAN_ID::min_max_only_desc_pass */
  bool min_max_one_key;		/* mirror of INDX_SCAN_ID::min_max_one_key */
  int nl_slice_cnt;		/* mirror of INDX_SCAN_ID::nl_slice_cnt */
  OID *nl_slice;		/* mirror of INDX_SCAN_ID::nl_slice */
  int nl_slice_ahead;		/* mirror of INDX_SCAN_ID::nl_slice_ahead */
  bool nl_keep_index;		/* mirror of INDX_SCAN_ID::nl_keep_index */
  bool nl_defer_on_miss;	/* mirror of INDX_SCAN_ID::nl_defer_on_miss */
  bool nl_defer_first_only;	/* mirror of INDX_SCAN_ID::nl_defer_first_only */
  bool nl_deferred;		/* mirror of INDX_SCAN_ID::nl_deferred */
  void (*nl_miss_notify) (void *);	/* mirror of INDX_SCAN_ID::nl_miss_notify */
  void *nl_miss_arg;		/* mirror of INDX_SCAN_ID::nl_miss_arg */
  void *parallel_pending;	/* mirror of INDX_SCAN_ID::parallel_pending */
  INDX_GBY_SKIP *gby_skip;	/* mirror of INDX_SCAN_ID::gby_skip */
  bool bitmap_planned;		/* mirror of INDX_SCAN_ID::bitmap_planned */
  bool bitmap_keep_page;	/* mirror of INDX_SCAN_ID::bitmap_keep_page */
  void *bitmap;			/* mirror of INDX_SCAN_ID::bitmap */
  /* parallel-only fields (must follow all isid fields) */
  // *INDENT-OFF*
  #if !WINDOWS
  parallel_scan::RESULT_TYPE result_type;
  void * manager;
  parallel_scan::accumulative_trace_storage * trace_storage;
  #endif
  // *INDENT-ON*
};				/* Index PARALLEL Scan Identifier */

// *INDENT-OFF*
/* pin phsid/hsid layout: a serial open (scan_open_heap_scan) writes the heap_scan_id fields and must not reach
 * the parallel fields that outlive it */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
static_assert (offsetof (HEAP_SCAN_ID, batch_shape) == offsetof (PARALLEL_HEAP_SCAN_ID, batch_shape), "phsid mirror: batch_shape");
static_assert (offsetof (HEAP_SCAN_ID, batch_spec) == offsetof (PARALLEL_HEAP_SCAN_ID, batch_spec), "phsid mirror: batch_spec");
static_assert (offsetof (HEAP_SCAN_ID, page_list) == offsetof (PARALLEL_HEAP_SCAN_ID, page_list), "phsid mirror: page_list");
static_assert (offsetof (HEAP_SCAN_ID, page_list_vpid) == offsetof (PARALLEL_HEAP_SCAN_ID, page_list_vpid), "phsid mirror: page_list_vpid");
static_assert (offsetof (HEAP_SCAN_ID, page_list_build) == offsetof (PARALLEL_HEAP_SCAN_ID, page_list_build), "phsid mirror: page_list_build");
static_assert (offsetof (HEAP_SCAN_ID, ahead_single) == offsetof (PARALLEL_HEAP_SCAN_ID, ahead_single), "phsid mirror: ahead_single");
static_assert (offsetof (HEAP_SCAN_ID, oos_ra) == offsetof (PARALLEL_HEAP_SCAN_ID, oos_ra), "phsid mirror: oos_ra");
static_assert (sizeof (HEAP_SCAN_ID) <= sizeof (PARALLEL_HEAP_SCAN_ID), "phsid mirror: heap_scan_id fits");
#if !WINDOWS
static_assert (offsetof (HEAP_SCAN_ID, oos_ra) + sizeof (SCAN_OOS_READ_AHEAD) <= offsetof (PARALLEL_HEAP_SCAN_ID, result_type), "phsid mirror: heap_scan_id ends before the parallel fields");
#endif
#pragma GCC diagnostic pop

/* pin pisid/isid layout — drift fails build; offsetof on non-standard-layout is well-defined on GCC */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
static_assert (offsetof (INDX_SCAN_ID, indx_info)        == offsetof (PARALLEL_INDEX_SCAN_ID, indx_info),        "pisid mirror: indx_info");
static_assert (offsetof (INDX_SCAN_ID, bt_scan)          == offsetof (PARALLEL_INDEX_SCAN_ID, bt_scan),          "pisid mirror: bt_scan");
static_assert (offsetof (INDX_SCAN_ID, scan_cache)       == offsetof (PARALLEL_INDEX_SCAN_ID, scan_cache),       "pisid mirror: scan_cache");
static_assert (offsetof (INDX_SCAN_ID, caches_inited)    == offsetof (PARALLEL_INDEX_SCAN_ID, caches_inited),    "pisid mirror: caches_inited");
static_assert (offsetof (INDX_SCAN_ID, scancache_inited) == offsetof (PARALLEL_INDEX_SCAN_ID, scancache_inited), "pisid mirror: scancache_inited");
static_assert (offsetof (INDX_SCAN_ID, indx_cov)         == offsetof (PARALLEL_INDEX_SCAN_ID, indx_cov),         "pisid mirror: indx_cov");
static_assert (offsetof (INDX_SCAN_ID, multi_range_opt)  == offsetof (PARALLEL_INDEX_SCAN_ID, multi_range_opt),  "pisid mirror: multi_range_opt");
static_assert (offsetof (INDX_SCAN_ID, iss)              == offsetof (PARALLEL_INDEX_SCAN_ID, iss),              "pisid mirror: iss");
static_assert (offsetof (INDX_SCAN_ID, iscan_oid_order)  == offsetof (PARALLEL_INDEX_SCAN_ID, iscan_oid_order),  "pisid mirror: iscan_oid_order");
static_assert (offsetof (INDX_SCAN_ID, parallel_pending) == offsetof (PARALLEL_INDEX_SCAN_ID, parallel_pending), "pisid mirror: parallel_pending");
static_assert (offsetof (INDX_SCAN_ID, gby_skip)         == offsetof (PARALLEL_INDEX_SCAN_ID, gby_skip),         "pisid mirror: gby_skip");
#if !WINDOWS
static_assert (offsetof (PARALLEL_INDEX_SCAN_ID, result_type) >= sizeof (INDX_SCAN_ID),
	       "pisid parallel-only fields must follow all isid fields");
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
// *INDENT-ON*

typedef struct index_node_scan_id INDEX_NODE_SCAN_ID;
struct index_node_scan_id
{
  INDX_INFO *indx_info;		/* index information */
  SCAN_PRED scan_pred;		/* scan predicates */
  BTREE_NODE_SCAN btns;
  bool caches_inited;		/* are the caches initialized?? */
  DB_VALUE **node_info_values;	/* Used to store information about b-tree node */
  regu_variable_list_node *node_info_regu_list;	/* regulator variable list */
};

typedef struct llist_scan_id LLIST_SCAN_ID;
struct llist_scan_id
{
  QFILE_LIST_ID *list_id;	/* Points to XASL tree */
  QFILE_LIST_SCAN_ID lsid;	/* List File Scan Identifier */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
  regu_variable_list_node *rest_regu_list;	/* regulator variable list */
  QFILE_TUPLE_RECORD *tplrecp;	/* tuple record pointer; output param */
  HASH_LIST_SCAN hlsid;		/* for hash scan */
};

typedef struct showstmt_scan_id SHOWSTMT_SCAN_ID;
struct showstmt_scan_id
{
  SHOWSTMT_TYPE show_type;	/* show statement type */
  DB_VALUE **arg_values;	/* input argument array */
  int arg_cnt;			/* size of input argment array */
  DB_VALUE **out_values;	/* out values array */
  int out_cnt;			/* size of out value array */
  int cursor;			/* current scan position, start with zero */
  void *ctx;			/* context for different show stmt */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
};

typedef struct regu_values_scan_id REGU_VALUES_SCAN_ID;
struct regu_values_scan_id
{
  regu_variable_list_node *regu_list;	/* the head of list */
  int value_cnt;
};

typedef struct set_scan_id SET_SCAN_ID;
struct set_scan_id
{
  regu_variable_node *set_ptr;	/* Points to XASL tree */
  regu_variable_list_node *operand;	/* operand points current element */
  DB_VALUE set;			/* set we will scan */
  int set_card;			/* cardinality of the set */
  int cur_index;		/* current element index */
  SCAN_PRED scan_pred;		/* scan predicates(filters) */
};

/* Note: Scan position is currently supported only for list file scans. */
typedef struct scan_pos SCAN_POS;
struct scan_pos
{
  SCAN_STATUS status;		/* Scan status */
  SCAN_POSITION position;	/* Scan position */
  QFILE_TUPLE_POSITION ls_tplpos;	/* List file index scan position */
};				/* Scan position structure */

typedef struct scan_agl SCAN_AGL;
struct scan_agl
{
  char *agg_index_name;
  SCAN_AGL *next;
};

typedef struct scan_stats SCAN_STATS;
struct scan_stats
{
  struct timeval elapsed_scan;
  UINT64 num_fetches;
  UINT64 num_ioreads;
  OOS_READ_STATS oos_reads;	/* the part of elapsed_scan, num_fetches and num_ioreads spent reading OOS values */

  /* for heap & list scan */
  UINT64 read_rows;		/* # of rows read */
  UINT64 qualified_rows;	/* # of rows qualified by data filter */
  UINT64 batch_pages;		/* heap scan: pages the page batch evaluated ... */
  UINT64 batch_pages_rowpath;	/* ... and pages it handed back to the row path ... */
  UINT64 batch_pages_offpage;	/* ... of which at a record whose visible version is not on the page */

  /* for btree scan */
  UINT64 read_keys;		/* # of keys read */
  UINT64 qualified_keys;	/* # of keys qualified by key filter */
  UINT64 key_qualified_rows;	/* # of rows qualified by key filter */
  UINT64 data_qualified_rows;	/* # of rows qualified by data filter */
  struct timeval elapsed_lookup;
  bool covered_index;
  int bitmap_heap;		/* 1: the heap was read through a bitmap of the rows the index found */
  struct timeval bitmap_heap_time;	/* ... the heap step of that scan: the time of the worker that took longest */
  UINT64 bitmap_heap_fetches;
  UINT64 bitmap_heap_ioreads;
  UINT64 bitmap_heap_pages;	/* recorded pages it read */
  UINT64 read_ahead_pages;	/* heap pages named to the OS ahead of their lookups, by the scan or the batched join */
  UINT64 iss_skips;		/* index skip scan: the first column values it went to, one descent each */
  bool multi_range_opt;
  bool index_skip_scan;
  bool loose_index_scan;
  bool noscan;			/* aggregate optimize is not scan */
  bool min_max_only_scan;
  SCAN_AGL *agl;		/* for multiple aggregate optimize */

  /* hash list scan */
  struct timeval elapsed_hash_build;
};

typedef struct scan_id_struct SCAN_ID;
struct scan_id_struct
{
  SCAN_TYPE type;		/* Scan Type */
  SCAN_STATUS status;		/* Scan Status */
  SCAN_POSITION position;	/* Scan Position */
  SCAN_DIRECTION direction;	/* Forward/Backward Direction */
  bool mvcc_select_lock_needed;	/* true if lock at scanning needed in mvcc */
  bool upddel_target_scan;	/* the row locks are the statement's: a DELETE/UPDATE target, or a click counter's scan of
				 * a table FOR UPDATE does not name.  Kept across a partition switch. */
  bool lock_ends_with_statement;	/* they end with the statement, for the class this scan is on now */
  bool click_counter_scan;	/* a click counter's scan, which changes no row.  Kept across a partition switch. */
  SCAN_OPERATION_TYPE scan_op_type;	/* SELECT, DELETE, UPDATE */

  bool fixed;			/* if true, pages containing scan items in a group keep fixed */
  bool cached_scan;		/* cached (copy-to-local-cache) scan activation; persists across partition reopens */
  bool grouped;			/* if true, the scan items are accessed group by group, instead of a whole single scan
				 * from beginning to end. */
  bool qualified_block;		/* scan block has qualified items, initially set to true */
  bool single_fetched;		/* if true, first qualified scan item already fetched. */
  bool null_fetched;		/* if true, null-padding scan item already fetched. used in outer join */
  bool scan_immediately_stop;
  QPROC_SINGLE_FETCH single_fetch;	/* scan fetch mode */
  QPROC_QUALIFICATION qualification;	/* see QPROC_QUALIFICATION; used for both input and output parameter */
  DB_VALUE *join_dbval;		/* A dbval from another table for simple JOIN terms. if set, and unbound, no rows can
				 * match. row or end of scan will be returned with no actual SCAN. */
  val_list_node *val_list;	/* value list */
  val_descr *vd;		/* value descriptor */
  union
  {
    LLIST_SCAN_ID llsid;	/* List File Scan Identifier */
    HEAP_SCAN_ID hsid;		/* Regular Heap File Scan Identifier */
    PARALLEL_HEAP_SCAN_ID phsid;	/* Parallel Heap File Scan Identifier */
    PARALLEL_LIST_SCAN_ID pllsid_parallel;	/* Parallel List File Scan Identifier */
    PARALLEL_INDEX_SCAN_ID pisid;	/* Parallel Index Scan Identifier */
    HEAP_PAGE_SCAN_ID hpsid;	/* Scan heap pages without going through records */
    INDX_SCAN_ID isid;		/* Indexed Heap File Scan Identifier */
    INDEX_NODE_SCAN_ID insid;	/* Scan b-tree nodes */
    SET_SCAN_ID ssid;		/* Set Scan Identifier */
    DBLINK_SCAN_ID dblid;	/* DBLink Array Identifier */
    REGU_VALUES_SCAN_ID rvsid;	/* regu_variable list identifier */
    SHOWSTMT_SCAN_ID stsid;	/* show stmt identifier */
    JSON_TABLE_SCAN_ID jtid;
    METHOD_SCAN_ID msid;
  } s;

  SCAN_STATS scan_stats;
  SCAN_STATS *partition_stats;
};				/* Scan Identifier */

#define SCAN_IS_INDEX_COVERED(iscan_id_p) \
  ((iscan_id_p)->indx_cov.list_id != NULL)
#define SCAN_IS_INDEX_MRO(iscan_id_p) ((iscan_id_p)->multi_range_opt.use)
#define SCAN_IS_INDEX_ISS(iscan_id_p) ((iscan_id_p)->iss.use)
#define SCAN_IS_INDEX_ILS(iscan_id_p) \
  ((iscan_id_p)->indx_info != NULL \
   && (iscan_id_p)->indx_info->ils_prefix_len > 0)

extern int scan_open_heap_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				/* fields of SCAN_ID */
				bool mvcc_select_lock_needed, bool upddel_target_scan,
				bool click_counter_scan, SCAN_OPERATION_TYPE scan_op_type, int fixed, int grouped,
				QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
				val_descr * vd,
				/* fields of HEAP_SCAN_ID */
				OID * cls_oid, HFID * hfid, regu_variable_list_node * regu_list_pred, PRED_EXPR * pr,
				regu_variable_list_node * regu_list_rest,
				int num_attrs_pred, ATTR_ID * attrids_pred, HEAP_CACHE_ATTRINFO * cache_pred,
				int num_attrs_rest, ATTR_ID * attrids_rest, HEAP_CACHE_ATTRINFO * cache_rest,
				SCAN_TYPE scan_type, DB_VALUE ** cache_recordinfo,
				regu_variable_list_node * regu_list_recordinfo,
				/* cached_scan: eligibility computed by caller (query_executor.c) */
				bool cached_scan = false);
extern int scan_open_heap_page_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, val_list_node * val_list,
				     val_descr * vd, OID * cls_oid, HFID * hfid, PRED_EXPR * pr, SCAN_TYPE scan_type,
				     DB_VALUE ** cache_page_info, regu_variable_list_node * regu_list_page_info);
extern int scan_open_class_attr_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				      /* fields of SCAN_ID */
				      int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
				      val_list_node * val_list, val_descr * vd,
				      /* fields of HEAP_SCAN_ID */
				      OID * cls_oid, HFID * hfid, regu_variable_list_node * regu_list_pred,
				      PRED_EXPR * pr, regu_variable_list_node * regu_list_rest, int num_attrs_pred,
				      ATTR_ID * attrids_pred, HEAP_CACHE_ATTRINFO * cache_pred, int num_attrs_rest,
				      ATTR_ID * attrids_rest, HEAP_CACHE_ATTRINFO * cache_rest);
extern void scan_init_closed_index_scan (SCAN_ID * scan_id, bool mvcc_select_lock_needed, bool upddel_target_scan,
					 bool click_counter_scan, SCAN_OPERATION_TYPE scan_op_type, int fixed,
					 int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
					 val_list_node * val_list, VAL_DESCR * vd, bool iscan_oid_order);
extern int scan_open_index_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				 /* fields of SCAN_ID */
				 bool mvcc_select_lock_needed, bool upddel_target_scan,
				 bool click_counter_scan, SCAN_OPERATION_TYPE scan_op_type, int fixed, int grouped,
				 QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
				 val_descr * vd,
				 /* fields of INDX_SCAN_ID */
				 indx_info * indx_info, OID * cls_oid, HFID * hfid,
				 regu_variable_list_node * regu_list_key, PRED_EXPR * pr_key,
				 regu_variable_list_node * regu_list_pred, PRED_EXPR * pr,
				 regu_variable_list_node * regu_list_rest, PRED_EXPR * pr_range,
				 regu_variable_list_node * regu_list_range, valptr_list_node * output_val_list,
				 regu_variable_list_node * regu_val_list, int num_attrs_key, ATTR_ID * attrids_key,
				 HEAP_CACHE_ATTRINFO * cache_key, int num_attrs_pred, ATTR_ID * attrids_pred,
				 HEAP_CACHE_ATTRINFO * cache_pred, int num_attrs_rest, ATTR_ID * attrids_rest,
				 HEAP_CACHE_ATTRINFO * cache_rest, int num_attrs_range, ATTR_ID * attrids_range,
				 HEAP_CACHE_ATTRINFO * cache_range, bool iscan_oid_order, QUERY_ID query_id,
				 bool min_max_optimzied_scan);
extern int scan_switch_index_partition (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, OID * cls_oid, HFID * hfid,
					BTID_INT * btid_int, bool * btid_int_cached, bool lock_held, bool * started);
extern int scan_open_index_key_info_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
					  /* fields of SCAN_ID */
					  val_list_node * val_list, val_descr * vd,
					  /* fields of INDX_SCAN_ID */
					  indx_info * indx_info, OID * cls_oid, HFID * hfid, PRED_EXPR * pr,
					  valptr_list_node * output_val_list, bool iscan_oid_order, QUERY_ID query_id,
					  DB_VALUE ** key_info_values, regu_variable_list_node * key_info_regu_list);
extern int scan_open_index_node_info_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
					   /* fields of SCAN_ID */
					   val_list_node * val_list, val_descr * vd,
					   /* fields of INDX_SCAN_ID */
					   indx_info * indx_info, PRED_EXPR * pr, DB_VALUE ** node_info_values,
					   regu_variable_list_node * node_info_regu_list);
extern int scan_regu_key_to_index_key (THREAD_ENTRY * thread_p, KEY_RANGE * key_ranges, KEY_VAL_RANGE * key_val_range,
				       INDX_SCAN_ID * iscan_id, TP_DOMAIN * btree_domainp, VAL_DESCR * vd,
				       int key_range_idx);
extern int scan_dedup_or_merge_key_ranges (RANGE_TYPE range_type, KEY_VAL_RANGE * key_vals, int key_cnt,
					   const DOMAIN_KEY_RANGES * ranges);

extern int scan_open_list_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				/* fields of SCAN_ID */
				int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
				val_list_node * val_list, val_descr * vd,
				/* fields of LLIST_SCAN_ID */
				QFILE_LIST_ID * list_id, regu_variable_list_node * regu_list_pred, PRED_EXPR * pr,
				regu_variable_list_node * regu_list_rest, regu_variable_list_node * regu_list_build,
				regu_variable_list_node * regu_list_probe, int hash_list_scan_yn);
extern int scan_open_showstmt_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				    /* fields of SCAN_ID */
				    int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
				    val_list_node * val_list, val_descr * vd,
				    /* fields of SHOWSTMT_SCAN_ID */
				    PRED_EXPR * pr, SHOWSTMT_TYPE show_type, regu_variable_list_node * arg_list);
extern int scan_open_values_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				  /* fields of SCAN_ID */
				  int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
				  val_list_node * val_list, val_descr * vd,
				  /* fields of REGU_VALUES_SCAN_ID */
				  valptr_list_node * valptr_list);
extern int scan_open_set_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
			       /* fields of SCAN_ID */
			       int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
			       val_list_node * val_list, val_descr * vd,
			       /* fields of SET_SCAN_ID */
			       regu_variable_node * set_ptr, regu_variable_list_node * regu_list_pred, PRED_EXPR * pr);
extern int scan_open_json_table_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, int grouped,
				      QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval, val_list_node * val_list,
				      val_descr * vd, PRED_EXPR * pr);
extern int scan_open_method_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				  /* fields of SCAN_ID */
				  int grouped, QPROC_SINGLE_FETCH single_fetch, DB_VALUE * join_dbval,
				  val_list_node * val_list, val_descr * vd,
				  /* */
				  QFILE_LIST_ID * list_id, PL_SIGNATURE_ARRAY_TYPE * meth_sig_list);

extern int scan_open_dblink_scan (THREAD_ENTRY * thread_p, SCAN_ID * scan_id,
				  struct access_spec_node *spec,
				  VAL_DESCR * vd, val_list_node * val_list, DBLINK_HOST_VARS * host_vars);

extern int scan_start_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern SCAN_CODE scan_reset_scan_block (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern SCAN_CODE scan_next_scan_block (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern void scan_end_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern void scan_free_hash_list_scan (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hlsid_p);
extern void scan_close_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern int scan_heap_scan_page_list (THREAD_ENTRY * thread_p, struct access_spec_node *spec, const OID * cls_oid,
				     const HFID * hfid, bool grouped, const FILE_FTAB_COLLECTOR ** page_list,
				     int *num_data_pages);
extern void scan_heap_scan_set_page_list (SCAN_ID * scan_id, const struct access_spec_node *spec,
					  const FILE_FTAB_COLLECTOR * page_list);
extern void scan_heap_scan_page_list_free (THREAD_ENTRY * thread_p, struct access_spec_node *spec);
/* page batch over a sequential heap scan (expr_batch.h): the consumer opens it with what it
 * aggregates, steps to a page with scan_batch_next_page () (serial; a parallel worker's walker
 * fixes its own), takes the page's rows a chunk at a time with scan_batch_collect_chunk () --
 * a record the page alone does not answer for ends the chunk, and the row path takes the page
 * from it -- and hands a chunk and the rest of its page back to the row path with
 * scan_batch_page_rowmode () (serial) when the batch declines it */
struct access_spec_node;
struct xasl_node;
namespace cubxasl
{
  struct aggregate_list_node;
}
struct valptr_list_node;
/* a heap scan whose rows go on row by row (a join, a subquery, ...): its filter (and any pushed hash-join RTFs on
 * xasl->rtf_list) run a chunk at a time inside scan_next_scan (); true when it does */
extern bool scan_batch_open_filter (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, struct access_spec_node *spec,
				    struct xasl_node *xasl, val_descr * vd);
/* the same for a parallel worker's scan, whose rows go through the rows node (scan_batch_rows_consume ()) */
extern bool scan_batch_open_rows (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, struct access_spec_node *spec,
				  struct xasl_node *xasl, val_descr * vd);
extern bool scan_batch_retry_as_filter (SCAN_ID * scan_id);
/* the heap scan's data filter compiled now, as its first row would compile it: before the block's programs are
 * settled for a page batch, which share the filter's values */
extern void scan_batch_settle_filter (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
/* the consumer's block: any hash join runtime filters on it (xasl->rtf_list) become trailing filter terms; proj is
 * a projecting block's output list (its program settled), whose columns the plan computes as vectors.  The spec
 * keeps the plan between the scan's opens (SCAN_BATCH_KEEP) */
struct expr_batch_hbuild_map;
extern int scan_batch_open (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, struct access_spec_node *spec,
			    struct xasl_node *xasl, cubxasl::aggregate_list_node * agg_list, val_descr * vd,
			    const struct expr_batch_gby_map *gby, const struct valptr_list_node *proj,
			    const struct expr_batch_hbuild_map *hbuild);
/* the spec's kept plan and what the scan still holds of the batch, for good: the end of the execution
 * (qexec_clear_xasl ()), on the thread that executed the clone */
extern void scan_batch_keep_free (THREAD_ENTRY * thread_p, struct access_spec_node *spec);
extern SCAN_CODE scan_batch_next_page (THREAD_ENTRY * thread_p, SCAN_ID * scan_id);
extern SCAN_CODE scan_batch_collect_chunk (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, const VPID * vpid,
					   PGSLOTID * slot);
extern void scan_batch_page_rowmode (SCAN_ID * scan_id, bool on, PGSLOTID after_slot);
/* a page the walk is done with: taken by the batch, or handed to the row path (the trace's counts and the plan's) */
extern void scan_batch_note_page (SCAN_ID * scan_id, bool rowpath);
/* the projection node: each row the chunk kept gets the row path's tail -- its predicate and
 * rest columns fetched into the value list -- and is handed to emit (the serial block's
 * qexec_end_one_iteration (), a parallel worker's result handler) */
typedef struct scan_batch_project SCAN_BATCH_PROJECT;
struct scan_batch_project
{
  SCAN_ID *scan_id;
  int (*emit) (THREAD_ENTRY * thread_p, void *arg);
  void *emit_arg;
  struct valptr_list_node *outptr;	/* the list emit projects, when the plan computes its columns as vectors */
};
struct expr_chunk_node;
extern int scan_batch_project_consume (THREAD_ENTRY * thread_p, struct expr_chunk_node *node,
				       struct expr_batch_plan *plan, struct expr_batch *batch);
/* the rows node of a chunk chain: the kept rows' records copied out of the page, then each row's values read and
 * the row emitted -- for a consumer whose per-row work may let the page go (a join's inner scans) */
extern int scan_batch_rows_consume (THREAD_ENTRY * thread_p, struct expr_chunk_node *node,
				    struct expr_batch_plan *plan, struct expr_batch *batch);
/* one row of a chunk through the projection's tail: its columns into the value list, then emit */
extern int scan_batch_project_row (THREAD_ENTRY * thread_p, SCAN_BATCH_PROJECT * st, struct heap_page_row *row);
extern SCAN_CODE scan_next_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern bool scan_index_nl_batch_ok (const SCAN_ID * scan_id);
extern bool scan_index_nl_batch_keep_first (SCAN_ID * scan_id);
extern bool scan_index_nl_batch_keep (SCAN_ID * scan_id);
extern bool scan_index_nl_batch_rewind (SCAN_ID * scan_id, bool last);
extern void scan_index_nl_batch_unkeep (SCAN_ID * scan_id);
extern SCAN_CODE scan_index_nl_batch_collect (THREAD_ENTRY * thread_p, SCAN_ID * scan_id, HL_HEAPID heap_id,
					      OID ** oids, int *alloc, int used, int cap, int *n_oids, bool * complete,
					      bool only_on_miss, bool first_only);
extern int scan_index_nl_batch_read_ahead (THREAD_ENTRY * thread_p, const OID * oids, int count, int *looked_up);
extern SCAN_CODE scan_prev_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern void scan_save_scan_pos (SCAN_ID * s_id, SCAN_POS * scan_pos);
extern SCAN_CODE scan_jump_scan_pos (THREAD_ENTRY * thread_p, SCAN_ID * s_id, SCAN_POS * scan_pos);
extern int scan_init_iss (INDX_SCAN_ID * isidp);
extern void scan_init_index_scan (INDX_SCAN_ID * isidp, struct btree_iscan_oid_list *oid_list,
				  MVCC_SNAPSHOT * mvcc_snapshot);
extern int scan_initialize (void);
extern void scan_finalize (void);

extern void showstmt_scan_init (void);
extern SCAN_CODE showstmt_next_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern int showstmt_start_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern int showstmt_end_scan (THREAD_ENTRY * thread_p, SCAN_ID * s_id);
extern void scan_add_oos_read_stats (OOS_READ_STATS * total, const OOS_READ_STATS * since, const OOS_READ_STATS * now);
extern void scan_bound_oos_read_time (OOS_READ_STATS * oos_reads, const struct timeval *elapsed_scan);
extern int scan_index_read_ahead (THREAD_ENTRY * thread_p, INDX_SCAN_ID * isidp, bool more);
// *INDENT-OFF*
/* bitmap heap scan: see scan_bitmap_marks */
constexpr int SCAN_BITMAP_WORDS = 10;       /* slot bits of a page entry: 640 */
constexpr int SCAN_BITMAP_BATCH = 4096;     /* records gathered before they are written */
constexpr std::uint32_t SCAN_BITMAP_MAX_PARTITIONS = 256;
constexpr int SCAN_BITMAP_CHUNK = DISK_SECTOR_NPAGES;	/* pages of a loaded part a worker takes at a time */
constexpr int SCAN_BITMAP_COPY_MIN_ROWS = 4;	/* marked rows from which one copy of a page costs less than a fix for
						 * each row, measured with 16 KB pages */

/* The memory of a bitmap heap scan is on the query context (malloc without one): a worker grows what the leader frees.
 * Its containers cannot report a refusal for runtime_memory_limit, so they get none; the statement stops at its next
 * check instead. */
template <typename T>
class scan_bitmap_allocator
{
  public:
    typedef T value_type;
    typedef std::true_type propagate_on_container_move_assignment;

    explicit scan_bitmap_allocator (HL_HEAPID heap_id = 0) noexcept : m_heap_id (heap_id) {}
    template <typename U>
    scan_bitmap_allocator (const scan_bitmap_allocator<U> &other) noexcept : m_heap_id (other.get_heap_id ()) {}

    T *allocate (std::size_t n)
    {
      cubmem::no_refusal scope (n * sizeof (T));
      void *p = rtmem_alloc (m_heap_id, n * sizeof (T));
      if (p == nullptr)
	{
	  throw std::bad_alloc ();
	}
      return (T *) p;
    }
    void deallocate (T *p, std::size_t) noexcept
    {
      (void) rtmem_free (m_heap_id, p);
    }
    HL_HEAPID get_heap_id () const noexcept
    {
      return m_heap_id;
    }

  private:
    HL_HEAPID m_heap_id;
};
template <typename T, typename U>
inline bool operator== (const scan_bitmap_allocator<T> &a, const scan_bitmap_allocator<U> &b) noexcept
{
  return a.get_heap_id () == b.get_heap_id ();
}
template <typename T, typename U>
inline bool operator!= (const scan_bitmap_allocator<T> &a, const scan_bitmap_allocator<U> &b) noexcept
{
  return !(a == b);
}
template <typename T>
using scan_bitmap_vector = std::vector<T, scan_bitmap_allocator<T>>;

struct scan_bitmap_record
{
  std::uint32_t page;     /* place of the sector in the sector list * 64 + page of the sector */
  std::uint8_t word;      /* which of the entry's words */
  std::uint8_t unused[3];
  std::uint64_t bits;
};
struct scan_bitmap_entry
{
  std::uint32_t page;
  std::uint32_t unused;
  std::uint64_t w[SCAN_BITMAP_WORDS];
};
/* whether a heap step that keeps no page between its rows copies the page with these marks, or fixes it for each row */
inline bool
scan_bitmap_copies_page (const std::uint64_t *words)
{
  int rows = 0;

  for (int k = 0; k < SCAN_BITMAP_WORDS; k++)
    {
      for (std::uint64_t word = words[k]; word != 0; word &= word - 1)
	{
	  if (++rows >= SCAN_BITMAP_COPY_MIN_ROWS)
	    {
	      return true;
	    }
	}
    }
  return false;
}
struct rtmem_query_ctx;
struct scan_bitmap_table
{
  struct rtmem_query_ctx *qctx;
  scan_bitmap_entry *e;
  std::uint16_t *b;       /* 0: empty, else the entry's place + 1 */
  int n;
  int cap;
  int nb;                 /* buckets, a power of two */
  int shift;
  scan_bitmap_table () : qctx (nullptr), e (nullptr), b (nullptr), n (0), cap (0), nb (0), shift (0) {}
  ~scan_bitmap_table ();
  int init (int entries, int buckets, struct rtmem_query_ctx *qctx_p = nullptr);
  void clear ();
  /* the page's entry, created when absent; nullptr when the table is full */
  inline scan_bitmap_entry *get (std::uint32_t page)
  {
    std::uint32_t i = (std::uint32_t) ((page * 0x9E3779B97F4A7C15ull) >> shift);

    for (;; i = (i + 1) & (nb - 1))
      {
	const std::uint16_t x = b[i];

	if (x == 0)
	  {
	    if (n >= cap)
	      {
		return nullptr;
	      }
	    scan_bitmap_entry *p = &e[n];

	    p->page = page;
	    for (int k = 0; k < SCAN_BITMAP_WORDS; k++)
	      {
		p->w[k] = 0;
	      }
	    b[i] = (std::uint16_t) (++n);
	    return p;
	  }
	if (e[x - 1].page == page)
	  {
	    return &e[x - 1];
	  }
      }
  }
};
/* records of one chain in a temp file: pages linked from first to tail */
struct scan_bitmap_chain
{
  VPID first;
  VPID tail;
  int tail_n;             /* records on the tail page */
  std::uint32_t n;        /* records of the chain, saturating: no fewer than the pages it marks */
};
/* a temp file of record chains and the batch not yet written to it */
struct scan_bitmap_writer
{
  scan_bitmap_vector<scan_bitmap_chain> chain;
  scan_bitmap_vector<scan_bitmap_record> batch;
  scan_bitmap_vector<std::uint32_t> where;	/* the chain of each record of the batch */
  scan_bitmap_vector<std::uint32_t> start;       /* by chain: where its records of the batch go */
  scan_bitmap_vector<std::uint16_t> order;       /* the batch grouped by chain */
  struct qmgr_temp_file *tfile;
  explicit scan_bitmap_writer (HL_HEAPID heap_id)
    : chain (scan_bitmap_allocator<scan_bitmap_chain> (heap_id))
    , batch (scan_bitmap_allocator<scan_bitmap_record> (heap_id))
    , where (scan_bitmap_allocator<std::uint32_t> (heap_id))
    , start (scan_bitmap_allocator<std::uint32_t> (heap_id))
    , order (scan_bitmap_allocator<std::uint16_t> (heap_id))
    , tfile (nullptr) {}
  /* empty chains, and all the memory that add () and write () fill: neither allocates, a page may be fixed there */
  void reset (std::uint32_t n_chains)
  {
    chain.assign (n_chains, scan_bitmap_chain { VPID_INITIALIZER, VPID_INITIALIZER, 0, 0 });
    batch.reserve (SCAN_BITMAP_BATCH);
    where.reserve (SCAN_BITMAP_BATCH);
    start.reserve (n_chains + 1);
    order.reserve (SCAN_BITMAP_BATCH);
  }
};
struct scan_bitmap_worker
{
  scan_bitmap_table tbl;       /* index step */
  bool switched;          /* tbl was full once: it holds the first partition's first part only */
  scan_bitmap_writer rec;      /* index step: a chain a partition */
  scan_bitmap_vector<std::uint32_t> tbl_start;	/* by partition: where its entries of tbl begin in tbl_order */
  scan_bitmap_vector<std::uint16_t> tbl_order;	/* tbl\'s entries grouped by partition, once the index step is over */
  QFILE_LIST_ID *over;    /* OIDs whose slot is beyond the width */
  bool over_closed;		/* the index step ended and closed it: this worker does not touch it again */
  bool scans_over;		/* heap step: this worker reads the merged list */
  scan_bitmap_table heap_tbl;  /* heap step: the partition, or the part of it, being read */
  scan_bitmap_writer sub;      /* heap step: the parts of a partition wider than a table */
  scan_bitmap_vector<std::uint32_t> order;       /* heap step: heap_tbl's entries by page */
  std::mutex share_mutex;	/* heap step: heap_tbl and order while other workers take pages of them, and: */
  size_t share_next;		/* the place in order of the next page nobody took */
  size_t share_n;		/* the pages on offer; 0 while the table is loaded again */
  explicit scan_bitmap_worker (HL_HEAPID heap_id)
    : switched (false)
    , rec (heap_id)
    , tbl_start (scan_bitmap_allocator<std::uint32_t> (heap_id))
    , tbl_order (scan_bitmap_allocator<std::uint16_t> (heap_id))
    , over (nullptr)
    , over_closed (false)
    , scans_over (false)
    , sub (heap_id)
    , order (scan_bitmap_allocator<std::uint32_t> (heap_id))
    , share_next (0)
    , share_n (0) {}
};


/* The marks of a bitmap heap scan: the index step records the rows it finds by heap page, the heap step reads the
 * recorded pages in file order, each once. One object a scan; a parallel index scan's workers share it, a serial
 * index scan is its one worker.
 *
 * A worker of the index step keeps a hash table of page entries of its own: an entry holds the slot bits of one
 * page. The heap is divided into partitions, runs of whole sectors small enough for one table. Until its table is
 * full a worker keeps every page in it; from then on the table holds the first partition's first part only and
 * every other mark leaves as a 16-byte record, written batch by batch to that partition's chain of pages in the
 * worker's temp file. A slot beyond an entry's width goes to the worker's list file instead.
 *
 * A worker of the heap step takes a run of partitions whose marked pages fit one table (a key range that marks few
 * pages leaves a page or two a partition, too few for a window of pages to tell the OS ahead), ORs every worker's
 * entries and records of them into its own table and puts the table's pages on offer, a chunk at a time, in page
 * order: it takes them itself, and a worker that finds no partition left takes them too. So the rows of a key range that lie together in the heap, in
 * one partition, are still looked up by every worker. A heap too large for 256 partitions gets partitions wider
 * than a table: the worker divides such a partition once more into its own temp file.
 *
 * Written by the thread that calls init () before the workers start, except a worker's own scan_bitmap_worker (read by
 * every worker once all index steps are over), the counters, and the merged list (the worker that took it). */
class scan_bitmap_marks
{
  public:
    ~scan_bitmap_marks ();
    /* a scan that reads no heap row per OID, or that returns its rows in key order, has nothing to read in file
     * order, whatever the plan chose */
    static bool scan_qualifies (const INDX_SCAN_ID *isidp);
    /* the heap's sectors as they are now, the partitions, a table a worker. The statement's snapshot must be taken:
     * a page the heap gets afterwards holds no row the snapshot sees. */
    int init (THREAD_ENTRY *thread_p, const VFID *heap_vfid, int nworkers, QUERY_ID query_id);
    bool on () const
    {
      return m_bm_on;
    }
    /* a worker's own tables, temp files and list for both steps */
    scan_bitmap_worker *claim_worker ()
    {
      return &m_bm_workers[m_bm_claim.fetch_add (1, std::memory_order_relaxed) % m_bm_nworkers];
    }
    /* index step: record one OID. sector_hint: the caller's last sector, kept by the caller. */
    int mark (THREAD_ENTRY *thread_p, scan_bitmap_worker *w, const OID *oid, int *sector_hint);
    /* ... the worker's index step is over: its last batch is written */
    int end_marks (THREAD_ENTRY *thread_p, scan_bitmap_worker *w);
    /* heap step: the next partitions nobody took, [*part, *end): as many as one table holds the marked pages of,
     * one at least; false: none with a mark is left */
    bool take_partitions (std::uint32_t *part, std::uint32_t *end);
    /* heap step of several workers: one starts taking partitions, and has taken its last */
    void enter_partitions ()
    {
      m_bm_loaders.fetch_add (1, std::memory_order_relaxed);
    }
    void leave_partitions ()
    {
      m_bm_loaders.fetch_sub (1, std::memory_order_release);
    }
    /* ... a worker may still put pages on offer */
    bool loaders_left () const
    {
      return m_bm_loaders.load (std::memory_order_acquire) > 0;
    }
    int workers () const
    {
      return m_bm_nworkers;
    }
    scan_bitmap_worker *worker_at (int i)
    {
      return &m_bm_workers[i];
    }
    /* ... the next chunk of the pages `from` has on offer, copied: the table may be loaded again once this returns.
     * ahead: the pages to tell the OS, those of the chunk after it (and its own when it is the first).
     * return: entries copied, 0 when nothing is on offer */
    int take_chunk (scan_bitmap_worker *from, scan_bitmap_entry *chunk, VPID *ahead, int *n_ahead);
    std::uint32_t parts_of_partition () const
    {
      return m_bm_nsub;
    }
    /* ... part `sub` of the partitions [part, end) into w->heap_tbl, its entries by page in w->order. Part 0 comes
     * first and reads every worker's entries and records of the partitions; the other parts of a partition wider
     * than a table (taken alone) go to w->sub on the way and are read from there. */
    int load (THREAD_ENTRY *thread_p, scan_bitmap_worker *w, std::uint32_t part, std::uint32_t end,
	      std::uint32_t sub);
    void page_vpid (std::uint32_t page, VPID *vpid) const
    {
      const FILE_PARTIAL_SECTOR &sector = m_bm_sectors[page >> 6];

      vpid->volid = sector.vsid.volid;
      vpid->pageid = SECTOR_FIRST_PAGEID (sector.vsid.sectid) + (page & 63);
    }
    /* heap step: the workers' lists as one, sorted and without duplicates, for the one worker that gets true */
    bool take_over (THREAD_ENTRY *thread_p, scan_bitmap_worker *taker, int *error_code);
    /* ... its next OID: S_SUCCESS, S_END or S_ERROR */
    SCAN_CODE next_over (THREAD_ENTRY *thread_p, OID *oid);
    /* a worker ends, on any path: the pages its list or its scan of the merged list still holds are let go */
    void close_worker (THREAD_ENTRY *thread_p, scan_bitmap_worker *w);

  private:
    /* the part (of all partitions' parts, counted through) a page belongs to */
    inline std::uint32_t unit_of (std::uint32_t page) const
    {
      return (std::uint32_t) (((std::uint64_t) (page >> 6) * m_bm_nparts * m_bm_nsub) / m_bm_sectors.size ());
    }
    inline int add (THREAD_ENTRY *thread_p, scan_bitmap_writer &wr, std::uint32_t chain, std::uint32_t page, int word,
		    std::uint64_t bits)
    {
      if (!wr.batch.empty () && wr.batch.back ().page == page && wr.batch.back ().word == word)
	{
	  wr.batch.back ().bits |= bits;
	  return NO_ERROR;
	}
      wr.batch.push_back (scan_bitmap_record { page, (std::uint8_t) word, { 0, 0, 0 }, bits });
      wr.where.push_back (chain);
      return (int) wr.batch.size () >= SCAN_BITMAP_BATCH ? write (thread_p, wr) : NO_ERROR;
    }
    /* m_bm_part_pages, once every worker's index step is over */
    void count_marks ();
    /* the batch goes to the temp pages of its chains */
    int write (THREAD_ENTRY *thread_p, scan_bitmap_writer &wr);
    template <typename F>
    int read_chain (THREAD_ENTRY *thread_p, const scan_bitmap_writer &wr, std::uint32_t chain, F &&each);

    bool m_bm_on = false;
    QUERY_ID m_bm_query_id = NULL_QUERY_ID;
    struct rtmem_query_ctx *m_bm_qctx = nullptr;
    /* the heap's sectors when the scan started, by volume and sector */
    scan_bitmap_vector<FILE_PARTIAL_SECTOR> m_bm_sectors;
    std::uint32_t m_bm_nparts = 1;	/* partitions */
    std::uint32_t m_bm_nsub = 1;	/* parts of a partition; 1: a partition fits a table */
    std::uint32_t m_bm_first_unit_sectors = 0;	/* sectors of the first partition's first part */
    scan_bitmap_worker *m_bm_workers = nullptr;
    int m_bm_nworkers = 0;
    std::atomic<int> m_bm_claim { 0 };
    std::atomic<std::uint32_t> m_bm_next_part { 0 };
    std::atomic<int> m_bm_loaders { 0 };	/* workers that may still load a partition */
    std::once_flag m_bm_counted;
    scan_bitmap_vector<std::uint32_t> m_bm_part_pages;	/* by partition: no more marked pages than this; a table's entries
						 * when it has records or is wider than a table */
    std::atomic<bool> m_bm_over_taken { false };
    QFILE_LIST_ID *m_bm_over_list = nullptr;	/* one of the workers' lists, holding them all */
    QFILE_LIST_SCAN_ID m_bm_over_scan;
    QFILE_TUPLE_RECORD m_bm_over_tuple = QFILE_TUPLE_RECORD_INITIALIZER;
    int m_bm_cap = 0;		/* entries of a table */
    int m_bm_buckets = 0;
};
// *INDENT-ON*

#if defined(SERVER_MODE)
extern void scan_print_stats_json (SCAN_ID * scan_id, trace_json_t * stats);
extern void scan_print_stats_text (FILE * fp, SCAN_ID * scan_id);
extern int scan_index_alloc_oid_buffer (INDX_SCAN_ID * isidp);
extern void scan_print_bitmap_heap_stats_text (FILE * fp, SCAN_ID * scan_id);
#endif /* SERVER_MODE */
extern int scan_fix_bitmap_heap_page (THREAD_ENTRY * thread_p, HEAP_SCANCACHE * scan_cache, const VPID * vpid,
				      bool * is_fixed);
extern RECDES *scan_bitmap_copy_home (THREAD_ENTRY * thread_p, PGBUF_COPY_BUFFER_HANDLE copy, PGSLOTID slotid,
				      HEAP_SCANCACHE * scan_cache, RECDES * recdes);

#endif /* _SCAN_MANAGER_H_ */
