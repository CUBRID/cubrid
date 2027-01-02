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
 * log_applier.c : main routine of Transaction Log Applier
 *
 */

#ident "$Id$"

#if !defined (WINDOWS)
#include <unistd.h>
#include <sys/mman.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#if !defined (WINDOWS)
#include <sys/time.h>
#endif
#include <signal.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>


#include "log_applier.h"

#include "authenticate.h"
#include "porting.h"
#include "utility.h"
#include "environment_variable.h"
#include "message_catalog.h"
#include "msgcat_set_log.hpp"
#include "error_context.hpp"
#include "log_compress.h"
#include "log_lsa.hpp"
#include "object_primitive.h"
#include "object_representation.h"
#include "replication_key.h"
#include "oid.h"
#include "oos_file.hpp"
#include "internal_lob_unit.hpp"
#include "db_value_printer.hpp"
#include "db.h"
#include "boot_cl.h"
#include "object_accessor.h"
#include "load_object.h"
#include "locator_cl.h"
#include "network_cl.h"
#include "network_interface_cl.h"
#include "schema_system_catalog_constants.h"
#include "file_io.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "schema_manager.h"
#include "transaction_cl.h"
#include "log_applier_sql_log.h"
#include "replication.h"
#include "util_func.h"
#include "dbtype.h"
#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
#include "tde.h"
#include "tcp.h"
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */
#if !defined(WINDOWS)
#include "heartbeat.h"
#endif
#include "mem_block.hpp"
#include "string_buffer.hpp"
#include "log_applier_worker.hpp"
#include "log_applier_wset_label.hpp"
#include "log_applier_task.hpp"
#include "log_applier_result.hpp"
#include "log_applier_result_queue.hpp"
#include "log_applier_task_queue.hpp"
#include "log_applier_inflight.hpp"
#include "log_applier_gate.hpp"
#include "log_applier_pending.hpp"
#include "log_applier_stat.hpp"
#include "log_applier_stat_store.hpp"
#include "log_applier_stat_print.hpp"
#include "log_applier_debug.hpp"
#include "log_applier_coordinator.hpp"
#include "log_applier_clock.hpp"


#include <atomic>
#include <vector>

#if defined(AIX)
#include <procinfo.h>
#include <sys/types.h>
#endif

#define LA_DEFAULT_CACHE_BUFFER_SIZE            100
#define LA_MAX_REPL_ITEM_WITHOUT_RELEASE_PB     50
#define LA_MAX_UNFLUSHED_REPL_ITEMS             200
#define LA_DEFAULT_LOG_PAGE_SIZE                4096
#define LA_GET_PAGE_RETRY_COUNT                 10
#define LA_REPL_LIST_COUNT                      50

#define LA_PAGE_DOESNOT_EXIST                   0
#define LA_PAGE_EXST_IN_ACTIVE_LOG              1
#define LA_PAGE_EXST_IN_ARCHIVE_LOG             2

#define LA_STATUS_BUSY                          1
#define LA_STATUS_IDLE                          0

#define LA_LOCK_SUFFIX                          "_lgla__lock"
#define LA_CUT_SUFFIX                           "_lgla__cut"

#define LA_QUERY_BUF_SIZE                       2048
#define LA_MAX_MARKER_DELETE_ROWS               1000
#define LA_STAT_STORE_INTERVAL_MSECS            1000	/* store the apply statistics at most this often */
#define LA_MARKER_DELETE_INTERVAL_MSECS         1000	/* delete applied-tx markers at most this often */
#define LA_MIN_TIME_COMMIT_INTERVAL_MSECS       100	/* lower bound of the adaptive apply info save interval */
/* how long after the last task handed out the workers are told the coordinator caught up
 * (la_coordinator_wait_caught_up) */
#define LA_CAUGHT_UP_SETTLE_MSECS               10

#define LA_MAX_REPL_ITEMS                       1000
/* for adaptive commit interval */
#define LA_NUM_DELAY_HISTORY                    10
#define LA_MAX_TOLERABLE_DELAY                  2
#define LA_REINIT_COMMIT_INTERVAL               10

#define LA_WS_CULL_MOPS_PER_APPLY               (100000)
#define LA_WS_CULL_MOPS_INTERVAL                (180)
#define LA_WS_CULL_MOPS_PER_APPLY_MIN           (100)
#define LA_WS_CULL_MOPS_INTERVAL_MIN            (2)

#define LA_NUM_REPL_FILTER			50

#define LA_LOG_IS_IN_ARCHIVE(pageid) \
  ((pageid) < la_Info.act_log.log_hdr->nxarv_pageid)

#define SIZEOF_LA_CACHE_LOG_BUFFER(io_pagesize) \
  (offsetof(LA_CACHE_BUFFER, logpage) + (io_pagesize))

#define LA_LOGAREA_SIZE (la_Info.act_log.db_logpagesize - SSIZEOF(LOG_HDRPAGE))
#define LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT(result, length, offset, pageid, pgptr) \
  do { \
    if ((offset)+(length) >= LA_LOGAREA_SIZE) { \
      if (((pgptr) = la_get_page(++(pageid))) == NULL) { \
        result = er_errid () != NO_ERROR ? er_errid () : ER_IO_READ; \
      } \
      (offset) = 0; \
    } \
  } while(0)

#define LA_LOG_READ_ALIGN(result, offset, pageid, log_pgptr) \
  do { \
    (offset) = DB_ALIGN((offset), MAX_ALIGNMENT); \
    while ((offset) >= LA_LOGAREA_SIZE) { \
      if (((log_pgptr) = la_get_page(++(pageid))) == NULL) { \
        result = er_errid () != NO_ERROR ? er_errid () : ER_IO_READ; \
        break; \
      } \
      (offset) -= LA_LOGAREA_SIZE; \
      (offset) = DB_ALIGN((offset), MAX_ALIGNMENT); \
    } \
  } while(0)

#define LA_LOG_READ_ADD_ALIGN(result, add, offset, pageid, log_pgptr) \
  do { \
    (offset) += (add); \
    LA_LOG_READ_ALIGN(result, (offset), (pageid), (log_pgptr));   \
  } while(0)

#define LA_SLEEP(sec, usec) \
 do { \
   struct timeval sleep_time_val; \
   sleep_time_val.tv_sec = (sec); \
   sleep_time_val.tv_usec = (usec); \
   select (0, 0, 0, 0, &sleep_time_val); \
 } while(0)

/* move the data inside the record (identical to HEAP_MOVE_INSIDE_RECORD) */
#define LA_MOVE_INSIDE_RECORD(rec, dest_offset, src_offset) \
  do \
    { \
      assert ((rec) != NULL && (dest_offset) >= 0 && (src_offset) >= 0); \
      assert (((rec)->length - (src_offset)) >= 0); \
      assert (((rec)->area_size <= 0) || ((rec)->area_size >= (rec)->length)); \
      assert (((rec)->area_size <= 0) \
              || (((rec)->length + ((dest_offset) - (src_offset))) \
                  <= (rec)->area_size)); \
      if ((dest_offset) != (src_offset)) \
        { \
          memmove ((rec)->data + (dest_offset), (rec)->data + (src_offset), \
                   (rec)->length - (src_offset)); \
          (rec)->length = (rec)->length + ((dest_offset) - (src_offset)); \
        } \
    } \
  while (0)

typedef struct la_cache_buffer LA_CACHE_BUFFER;
struct la_cache_buffer
{
  int fix_count;
  bool recently_free;
  bool in_archive;

  LOG_PAGEID pageid;		/* Logical page of the log */
  LOG_PHY_PAGEID phy_pageid;

  LOG_PAGE logpage;		/* The actual buffered log page */
};

/* Page buffers a thread has fixed and not released yet. The cache is shared by the coordinator and the workers,
 * so each thread releases only its own fixes, by buffer; the next pages the read macros fix for a record that
 * crosses a page boundary are released with the rest when the thread finishes its unit of work. The list starts
 * with this many entries, doubles when it is full, and halves back toward it when a unit of work ends with no more
 * than a third of it in use (la_pin_page_buffer, la_release_pinned_page_buffers). */
#define LA_MIN_PINNED_PAGE_BUFFERS 256

typedef struct la_pinned_page_buffer LA_PINNED_PAGE_BUFFER;
struct la_pinned_page_buffer
{
  LA_CACHE_BUFFER *buffer;
  LOG_PAGEID pageid;		/* page the buffer held when it was fixed */
};

typedef struct la_cache_buffer_area LA_CACHE_BUFFER_AREA;
struct la_cache_buffer_area
{
  LA_CACHE_BUFFER *buffer_area;	/* log buffer area */
  LA_CACHE_BUFFER_AREA *next;	/* next area */
};

typedef struct la_cache_pb LA_CACHE_PB;
struct la_cache_pb
{
  MHT_TABLE *hash_table;	/* hash table for buffers */
  LA_CACHE_BUFFER **log_buffer;	/* buffer pool */
  int num_buffers;		/* # of buffers */
  LA_CACHE_BUFFER_AREA *buffer_area;	/* contignous area of buffers */
  pthread_mutex_t mutex;	/* shared page cache/hash protection */
};

typedef struct la_repl_filter LA_REPL_FILTER;
struct la_repl_filter
{
  char **list;
  int list_size;
  int num_filters;
  REPL_FILTER_TYPE type;
};

typedef struct la_act_log LA_ACT_LOG;
struct la_act_log
{
  char path[PATH_MAX];
  int log_vdes;
  LOG_PAGE *hdr_page;
  LOG_HEADER *log_hdr;
  int db_iopagesize;
  int db_logpagesize;
};

typedef struct la_arv_log LA_ARV_LOG;
struct la_arv_log
{
  char path[PATH_MAX];
  int log_vdes;
  LOG_PAGE *hdr_page;
  LOG_ARV_HEADER *log_hdr;
  int arv_num;
};

typedef struct la_item LA_ITEM;
struct la_item
{
  LA_ITEM *next;
  LA_ITEM *prev;

  int log_type;
  int item_type;
  char *class_name;
  char *db_user;
  char *ha_sys_prm;
  int packed_key_value_length;
  char *packed_key_value;	/* disk image of pkey value */
  char *rk_metadata;		/* points inside packed_key_value */
  int rk_metadata_length;
  int oos_attrid;		/* target attribute for OOS/Internal LOB replication items */
  DB_VALUE key;			/* it will be unpacked from packed_key_value on demand */
  int packed_prior_value_length;
  char *packed_prior_value;	/* _db_serial write-back: disk image of the value it replaced, or NULL */
  bool serial_issue;		/* a _db_serial write that issued values (LOG_REPL_SERIAL_ISSUE_MAGIC) */
  bool worker_made;		/* allocated by a worker (the items it reads from the log for a long transaction), which
				 * frees it itself instead of handing it back (see la_Item_free_deferred) */
  unsigned int charged_bytes;	/* bytes charged to la_Item_charged_bytes for it; 0 for an item a worker made */
  LOG_LSA lsa;			/* the LSA of the replication log record */
  LOG_LSA target_lsa;		/* the LSA of the target log record */
};

typedef struct la_oos_cache_entry LA_OOS_CACHE_ENTRY;
struct la_oos_cache_entry
{
  bool consumed;		/* decoded by the heap item; retain until its retry decision */
  LA_OOS_CACHE_ENTRY *next;
  OID head_oid;			/* hash key: master's chunk_index=0 OID */
  OID next_chunk_oid;		/* next chunk of a chain applied chunk by chunk (internal LOB), or NULL OID */
  int length;			/* payload bytes (no OOS header prefix) */
  char data[1];			/* flexible array — entry + payload share one alloc */
};

typedef struct la_apply LA_APPLY;
struct la_apply
{
  int tranid;
  int num_items;
  bool is_long_trans;
  bool need_oos_rebuild;	/* rebuild next OOS insert from chunk logs after dummy OOS repl log */
  int oos_rebuild_attrid;	/* attribute id carried by the pending dummy boundary */
  LOG_LSA start_lsa;
  LOG_LSA last_lsa;
  LA_ITEM *head;
  LA_ITEM *tail;
  bool has_statement;		/* a statement item (DDL) was read for this transaction, even one a long
				 * transaction did not keep in the list; copied to the commit task */
  /* SYSOP_END coordinate of this transaction's most recent independent SYSOP fragment, or null when
   * it produced none. The transaction's final commit task waits for this fragment to commit first. */
  LOG_LSA last_sysop_fragment_lsa;
  int slot_index;		/* position in la_Info.repl_lists, or -1 for a SYSOP fragment detached from it */
  bool commit_read;		/* the COMMIT was read and the transaction handed on; its items stay until a worker
				 * applies them, but no more of them are read (la_has_unfinished_read) */
};

/* what to do with a record past the cut of a dead source */
typedef enum
{
  LA_TAIL_APPLY,		/* apply it */
  LA_TAIL_SKIP,			/* skip it: the local server failed over without it */
  LA_TAIL_RETRY,		/* read it again later: there is no HA verdict to tell */
  LA_TAIL_HALT			/* do not apply it nor skip it: the node has to be rebuilt */
} LA_TAIL_ACTION;

/* no HA verdict on the source, for la_Info.peer_wait_reason */
#define LA_WAIT_NO_VERDICT                      (-1)
/* a verdict older than its stale_after: cub_master may be stuck */
#define LA_WAIT_STALE_VERDICT                   (-2)
/* how often the local server is asked when it is active and no cut waits for it */
#define LA_ACTIVE_STATE_ASK_INTERVAL_IN_SECS    (30)
/* how often the local server is asked when no source is declared lost and no cut waits for it */
#define LA_IDLE_STATE_ASK_INTERVAL_IN_SECS      (10)
/* a fresh verdict without the source in it */
#define LA_WAIT_NOT_IN_VERDICT                  (-3)
/* how often the applier tells it waits for a source that is not declared lost */
#define LA_WAIT_WARNING_INTERVAL_IN_SECS        (300)
/* how long the source may be declared lost while its copied log is still received, before the applier warns */
#define LA_LOST_CONNECTED_WARNING_IN_SECS       (30)

/* Log applier info */
typedef struct la_info LA_INFO;
struct la_info
{
  /* log info */
  char log_path[PATH_MAX];
  INT64 stream_id;		/* persistent ID of this copied log; fixed before workers start */
  char loginf_path[PATH_MAX];
  LA_ACT_LOG act_log;
  LA_ARV_LOG arv_log;
  int last_file_state;
  unsigned long start_vsize;
  time_t start_time;

  /* map info */
  LOG_LSA final_lsa;		/* last processed log lsa */
  LOG_LSA committed_lsa;	/* frontier copied at retire and periodically stored in _db_ha_apply_info */
  LOG_LSA committed_rep_lsa;	/* highest replication-record LSA from retired results; not a restart boundary */
  /* Every worker reads last_committed_lsa for each task (la_apply_repl_log), and the coordinator writes final_lsa for
   * each log record and committed_lsa at each retire. On one cache line, each read of a worker waited for the line to
   * come back from the coordinator's core, so these two start a line of their own and the fields after them another. */
  /* *INDENT-OFF* */
  alignas (64) LOG_LSA last_committed_lsa;	/* last committed commit log lsa at the beginning of the applylogdb */
  /* *INDENT-ON* */
  LOG_LSA last_committed_rep_lsa;	/* last committed replication log lsa at the beginning of the applylogdb */

  /* *INDENT-OFF* */
  alignas (64) LA_APPLY **repl_lists;
  /* *INDENT-ON* */
  int repl_cnt;			/* the # of elements of repl_lists */
  int cur_repl;			/* the index of the current repl_lists */
  int total_rows;		/* the # of rows that were replicated */
  int prev_total_rows;		/* the previous # of total_rows */
  time_t log_record_time;	/* time of the last commit log record */
  int last_deleted_archive_num;
  /* last time that one or more archives were deleted */
  time_t last_time_archive_deleted;

  /* slave info */
  char *log_data;
  int apply_state;
  int done_source_state;	/* source state when the slave server got the done it holds, or HA_SERVER_STATE_NA */
  bool is_done_at_cut;		/* that done was reported at a cut, short of the source's eof */
  LOG_PAGEID done_append_pageid;	/* the last received page and the source's eof in the copied log header then */
  LOG_LSA done_eof_lsa;
  int max_mem_size;

  /* master info */
  /* read by the workers for each task or log page and set before they start; on a cache line of their own, apart
   * from the end-of-record and state fields the coordinator writes as it reads the log (see last_committed_lsa) */
  /* *INDENT-OFF* */
  alignas (64) LA_CACHE_PB *cache_pb;
  /* *INDENT-ON* */
  int cache_buffer_size;
  int worker_count;		/* apply workers started, from ha_apply_worker_count (1..LA_MAX_WORKER_COUNT); the
				 * per-worker arrays are LA_MAX_WORKER_COUNT long and only the first worker_count
				 * slots are in use */
  int batch_max_tasks;		/* most tasks a worker keeps in an open transaction, from ha_apply_max_mem_size
				 * (la_worker_batch_max_tasks); set once when the workers start */
  int commit_order_capacity;	/* most commits read from the log that the frontier has not passed yet,
				 * finished or not: LA_COMMIT_ORDER_CAPACITY (worker_count, batch_max_tasks); set once when
				 * the workers start */
  /* *INDENT-OFF* */
  alignas (64) bool last_is_end_of_record;
  /* *INDENT-ON* */
  bool done_deferred;		/* DONE was due but workers were still applying; re-evaluate on the next pass */
  time_t done_deferred_since;	/* when the current hold on DONE began, for the notification that ends it */
  bool is_end_of_record;
  int last_server_state;
  bool is_role_changed;
  bool is_failing_over;		/* cub_master declared the source lost and the local server is to-be-active */
  bool last_is_failing_over;
  bool is_state_recheck_needed;	/* la_change_state () did not report the done it decided: decide again */
  INT64 cut_failed_time;	/* when a cut last failed, in monotonic seconds, or 0 */
  HB_HA_VERDICT verdict;	/* the HA verdict of cub_master, copied once a loop (la_refresh_ha_verdict ()) */
  bool is_verdict_fresh;	/* verdict has arrived and is not stale */
  bool is_source_lost;		/* verdict is fresh and declares the source lost */
  bool is_lost_source_heard;	/* the source declared lost is heard again: its log may still arrive */
  int peer_wait_reason;		/* HB_WAIT_REASON of the source in verdict, or LA_WAIT_NO_VERDICT */
  int local_server_state;	/* the state of the local server, asked once a second when needed */
  INT64 local_state_asked_time;	/* monotonic seconds, as the ones below: a clock set back must not stop them */
  int last_wait_reason;		/* peer_wait_reason last told while waiting for a dead source, or HB_WAIT_NONE */
  INT64 last_wait_warning_time;
  INT64 lost_connected_since;	/* since when the source is declared lost while its log is still received */
  LOG_LSA cut_lsa;		/* where the applier reported done on the received log of a lost source */
  LOG_LSA cut_source_eof_lsa;	/* the eof of the source in the copied log header at the cut */
  HB_EPOCH cut_epoch;		/* the promotion of the local node in which cub_master declared the source lost */
  bool cut_active_seen;		/* the local server has been seen active since the cut */
  bool cut_done_sent;		/* done may have reached the local server at the cut: kept before it is reported */
  HB_EPOCH local_state_epoch;	/* the epoch of the verdict when the local server was last asked */
  bool is_skipping_tail;	/* skipping the records the lost source wrote past cut_lsa */
  bool is_tail_halted;		/* the records past the cut are neither applied nor skipped */
  bool is_tail_waiting_active;	/* the records past the cut wait for the local server to be seen active */
  bool is_cut_file_dirty;	/* the cut file failed to keep the cut in la_Info: written again once a second */
  INT64 cut_file_retry_time;
  char cut_path[PATH_MAX];	/* the file that keeps the cut over applier restarts */
  LOG_LSA cut_end_lsa;		/* where the skip ended: the file goes when the catalog keeps a required LSA past it */
  LOG_LSA ended_cut_lsa;	/* the cut whose skip ended at cut_end_lsa: the file keeps it when cut_lsa is NULL */

  /* _db_ha_apply_info */
  LOG_LSA append_lsa;		/* append lsa of active log header */
  LOG_LSA eof_lsa;		/* eof lsa of active log header */
  LOG_LSA required_lsa;		/* start lsa of the first transaction to be applied */
  LOG_LSA stored_required_lsa;	/* required_lsa as last committed to the apply info, where a restart starts
				 * reading; copied-log archives are removed only below it */
  unsigned long insert_counter;
  unsigned long update_counter;
  unsigned long delete_counter;
  unsigned long schema_counter;
  unsigned long commit_counter;
  unsigned long fail_counter;
  time_t log_commit_time;
  bool required_lsa_changed;
  int status;
  bool is_apply_info_updated;	/* whether catalog is partially updated or not */

  int num_unflushed;

  /* file lock */
  int log_path_lockf_vdes;
  int db_lockf_vdes;

  /* read by the workers for each item; apart from num_unflushed and the counters the coordinator adds at each retire */
  /* *INDENT-OFF* */
  alignas (64) LA_REPL_FILTER repl_filter;
  /* *INDENT-ON* */

  /* *INDENT-OFF* */
  alignas (64) bool reinit_copylog;
  /* *INDENT-ON* */
#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
  int tde_sock_for_dks;		/* unix socket for sharing TDE Data keys with copylogd */
#endif				/* UNSTABLE_TDE_FOR_REPLICATION_LOG */

  int maxslotted_reclength;	/* get heap_Maxslotted_reclength from server */
};

typedef struct la_ovf_first_part LA_OVF_FIRST_PART;
struct la_ovf_first_part
{
  VPID next_vpid;
  int length;
  char data[1];			/* Really more than one */
};

typedef struct la_ovf_rest_parts LA_OVF_REST_PARTS;
struct la_ovf_rest_parts
{
  VPID next_vpid;
  char data[1];			/* Really more than one */
};

/* use overflow page list to reduce memory copy overhead. */
typedef struct la_ovf_page_list LA_OVF_PAGE_LIST;
struct la_ovf_page_list
{
  char *rec_type;		/* record type */
  char *data;			/* overflow page data: header + real data */
  int length;			/* total length of data */
  LA_OVF_PAGE_LIST *next;	/* next page */
};

typedef struct la_ha_apply_info LA_HA_APPLY_INFO;
struct la_ha_apply_info
{
  INT64 stream_id;
  char db_name[256];
  DB_DATETIME creation_time;
  char copied_log_path[4096];
  LOG_LSA committed_lsa;	/* last committed commit log lsa */
  LOG_LSA committed_rep_lsa;	/* last committed replication log lsa */
  LOG_LSA append_lsa;		/* append lsa of active log header */
  LOG_LSA eof_lsa;		/* eof lsa of active log header */
  LOG_LSA final_lsa;		/* last processed log lsa */
  LOG_LSA required_lsa;		/* start lsa of the first transaction to be applied */
  DB_DATETIME log_record_time;
  DB_DATETIME log_commit_time;
  DB_DATETIME last_access_time;
  int status;
  INT64 insert_counter;
  INT64 update_counter;
  INT64 delete_counter;
  INT64 schema_counter;
  INT64 commit_counter;
  INT64 fail_counter;
  DB_DATETIME start_time;
};

/* Global variable for LA */
LA_INFO la_Info;

/*
 * Lookup index over la_Info.repl_lists. The coordinator keeps a slot until its commit retires, so the array holds
 * as many slots as there are dispatched, unretired transactions, and scanning it for every log record dominated the
 * coordinator's CPU. la_Apply_slot_of is a hash table from a transaction id to its slot (the key is the slot's own
 * tranid field, so it stays valid while the slot is in the table), and la_Apply_free_slots is a stack of the
 * positions below cur_repl whose slot is free. The stack is sized with repl_lists, so pushing never fails.
 */
static MHT_TABLE *la_Apply_slot_of = NULL;
static int *la_Apply_free_slots = NULL;
static int la_Apply_free_count = 0;
static int la_Apply_free_capacity = 0;

/* OOS sql.log value cache: one entry per OOS column value, keyed by master's
 * head OID (chunk_index=0).  Linked list owns memory; hash gives O(1) lookup.
 * Decoded payloads are released when their heap item retires; unresolved
 * values survive until consumed or the task ends. Cache miss is treated as an
 * invariant violation: la_resolve_oos_value_for_sql_log returns ER_FAILED so the
 * operator sees a loud error rather than a silently synthesized placeholder.
 *
 * Every worker applies its own transactions on its own thread, and an OOS value is always applied in the same task
 * as the heap row that reads it: the master logs the OOS items right before the row's item, in the same system
 * operation when one wraps them. So the cache and the row state below are kept per thread and emptied when a task
 * ends; an entry never outlives the transaction that stored it. Each thread frees its hash table when it ends
 * (la_release_oos_thread_state). */
#define LA_OOS_CACHE_HASH_SIZE  1024

static thread_local LA_OOS_CACHE_ENTRY *la_oos_cache_head = NULL;
static thread_local LA_OOS_CACHE_ENTRY *la_oos_cache_tail = NULL;
static thread_local MHT_TABLE *la_oos_cache_hash = NULL;

/* The OOS columns of the heap row being assembled that the master's UPDATE reused (CBRD-27230), so its sql.log line
 * omits them: by attribute id, or for items without attribute metadata (an older master) one entry per OOS item in
 * attribute order. When an item could not be recorded no column counts as reused, and its cache lookup fails. */
/* *INDENT-OFF* */
static thread_local std::vector<int> la_oos_row_reused_attrids;
static thread_local std::vector<bool> la_oos_row_reused;
/* *INDENT-ON* */
static thread_local bool la_oos_row_reused_lost = false;

/* These two describe the worker's replication buffer, which is thread-local too (__gv_locator_repl).
 *
 * An OOS item is buffered and the heap row that follows it is not yet: a flush now would send the OOS record without
 * its row. Set by the OOS items, cleared by the row and by every flush. */
static thread_local bool la_oos_pending_flush = false;
/* OOS objects buffered since the last heap row. When that row does not reach the buffer (it fails, or it is an update
 * the master rolled back), la_discard_unpaired_oos_objects takes them back out. */
static thread_local int la_oos_unpaired_count = 0;
/* An OOS item of the row being applied failed for good. The row is applied as a whole or not at all: its OOS objects
 * already buffered are taken back, and its remaining OOS items and its heap row are not applied (the heap row is
 * counted as failed). Cleared when the row ends. */
static thread_local bool la_oos_row_failed = false;

/* Rows a flush of the worker's open slave transaction failed while the counter of their operation in the stats the
 * flush was given was already 0: an earlier task of the transaction applied them. la_worker_commit_batch takes them
 * off the tasks of the batch (la_worker_take_flush_failures); an abort drops them with the tasks. */
static thread_local unsigned long la_Flush_uncounted_inserts = 0;
static thread_local unsigned long la_Flush_uncounted_updates = 0;
static thread_local unsigned long la_Flush_uncounted_deletes = 0;

/* The internal LOB columns of the row la_disk_to_obj () decodes for its sql.log line. They are not in the row's
 * template: sl_write_insert_sql () / sl_write_update_sql () write them from the cached chunks. */
/* *INDENT-OFF* */
static thread_local std::vector<SL_LOB> la_sql_log_lobs;
/* the stored and the plain bytes of the internal LOB unit decoded last (la_decode_sql_log_lob_unit) */
static thread_local std::vector<char> la_sql_log_lob_stored;
static thread_local std::vector<char> la_sql_log_lob_plain;
/* *INDENT-ON* */

static bool la_applier_need_shutdown = false;
/* A worker stopped the applier after an error of its own. That stop does not count as a forced shutdown
 * (la_force_shutdown): the worker's error decides, as an error of the serial applier does, whether applylogdb
 * connects again. la_Worker_exit_error keeps the first such error so la_apply_log_file can return it. */
static bool la_applier_stop_by_worker = false;
static volatile int la_Worker_exit_error = NO_ERROR;
static thread_local LA_PINNED_PAGE_BUFFER *la_Pinned_page_buffers = NULL;
static thread_local int la_Pinned_page_buffer_count = 0;

/* The class of the rows the current task of this worker applied, for its trace. Kept here rather than in the task's
 * result, which is copied to the coordinator for every task. */
static thread_local char la_Task_class_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };

static thread_local bool la_Task_multi_class = false;	/* rows of more than one class were applied */

/* wall clock minus CLOCK_MONOTONIC, refreshed every LA_WALL_OFFSET_TASKS tasks (la_wall_time_from_monotonic) */
#define LA_WALL_OFFSET_TASKS 1024
static thread_local INT64 la_Wall_minus_monotonic_ns = 0;
static thread_local int la_Wall_offset_tasks_left = 0;

/* Replication items are allocated by the coordinator as it reads the log. glibc frees a chunk of another thread's
 * arena under that arena's lock, so a free in a worker would contend with the coordinator's next malloc. A worker
 * therefore hands its spent items back in groups (la_Item_return_*) and the coordinator frees them
 * (la_free_returned_items), so the chunks go back to the thread that allocates them. What the worker made itself is
 * released in the worker: the unpacked key, and the items it reads from the log for a long transaction
 * (LA_ITEM.worker_made), whose task the coordinator keeps only the first item of. The coordinator frees the items
 * handed back only when it retires a task, so handing those back too kept every item of a long transaction until its
 * task retired, and applylogdb grew with the rows of the transaction.
 *
 * Handing back does not end an item's cost: the coordinator charges the bytes of each item it makes
 * (la_Item_charged_bytes, la_charge_repl_item) until it frees the item, and stops submitting units while the charge is
 * over LA_READ_AHEAD_ITEM_MEM_PERCENT of ha_apply_max_mem_size (la_coordinator_read_ahead_over_budget). The charge
 * therefore also covers the items handed back and not freed yet, and the waiting coordinator frees those first. */
#define LA_ITEM_RETURN_GROUP 256
static thread_local bool la_Item_free_deferred = false;	/* this thread is a worker */
static thread_local LA_ITEM *la_Item_return_head = NULL;	/* this worker's spent items, not handed back yet */
static thread_local LA_ITEM *la_Item_return_tail = NULL;
static thread_local int la_Item_return_count = 0;
static pthread_mutex_t la_Item_returned_mutex = PTHREAD_MUTEX_INITIALIZER;
static LA_ITEM *la_Item_returned = NULL;	/* handed back by the workers, for the coordinator to free */
/* *INDENT-OFF* */
/* *INDENT-OFF* */
static std::atomic<bool> la_Item_returned_any (false);
/* *INDENT-ON* */
/* bytes of the items the coordinator has made and not freed yet, as charged by la_charge_repl_item */
/* *INDENT-OFF* */
static std::atomic<INT64> la_Item_charged_bytes (0);
/* *INDENT-ON* */
/* *INDENT-ON* */
/* the most la_Item_charged_bytes before the coordinator stops submitting units: la_read_ahead_item_budget_bytes */
static INT64 la_Item_budget_bytes = 0;
static thread_local int la_Pinned_page_buffer_capacity = 0;
static bool la_applier_shutdown_by_signal = false;
static char la_slave_db_name[DB_MAX_IDENTIFIER_LENGTH + 1];
static char la_peer_host[CUB_MAXHOSTNAMELEN + 1];

static bool la_enable_sql_logging = false;
static LA_WORKER la_apply_Workers[LA_MAX_WORKER_COUNT];

/* The SQL parser keeps static globals that are not thread-safe; the coordinator (apply info) and a
 * worker (statement items) compiling at the same time trip assertions such as parser_pop_hint_node.
 * TODO: remove the mutex once the parser is thread-safe (CUB_THREAD_LOCAL_PSR in db_multi_threads_connections.h).
 *
 * The mutex is held while a statement runs, so its holder may wait for a server lock. A thread must therefore never
 * ask for it while its transaction holds a lock that the holder may be waiting for: a worker running a replicated DDL
 * under the mutex waits for SCH_M on the root class, and a coordinator that took IX on it with the apply info update
 * and then waits for the mutex to store the statistics never releases it. The coordinator takes the mutex once for
 * its whole transaction, from the first statement to the commit or abort (la_coordinator_tran_begin), and its
 * statements take it again on the same thread (la_sql_compile_lock counts the depth). */
static pthread_mutex_t la_sql_compile_mutex = PTHREAD_MUTEX_INITIALIZER;
static thread_local int la_sql_compile_depth = 0;

/* Inside its transaction the coordinator holds the mutex, so a statement of it waiting for a worker's lock keeps the
 * workers' statements waiting too: wait a bounded time, then abort and store the apply info at the next interval. */
#define LA_COORDINATOR_WAIT_MSECS 1000

/* The apply info row (_db_ha_apply_info) is stored by the apply info thread (la_apply_info_thread_main) on a client
 * connection of its own, so the coordinator keeps reading the log and feeding the workers while the server commits
 * it. The coordinator only copies what the row is to hold into la_Apply_info_values (la_apply_info_publish), as it
 * retires tasks and at the interval of its main loop; the thread stores the latest copy once per
 * ha_applylogdb_max_commit_interval_in_msecs when it changed. The coordinator still stores by itself where it must
 * know the row is stored before it goes on (la_log_commit: a change of state; the final store). When the thread is not
 * running, a retire and the interval of the main loop only request a store, and the top of the main loop makes it
 * (la_coordinator_store_requested_apply_info). A store holds la_sql_compile_mutex for its whole transaction
 * (la_coordinator_tran_begin), so one transaction at a time writes the row and the statistics. */
typedef struct la_apply_info_values LA_APPLY_INFO_VALUES;
struct la_apply_info_values
{
  LOG_LSA committed_lsa;
  LOG_LSA committed_rep_lsa;
  LOG_LSA append_lsa;
  LOG_LSA eof_lsa;
  LOG_LSA final_lsa;
  LOG_LSA required_lsa;
  time_t log_record_time;
  time_t log_commit_time;
  unsigned long insert_counter;
  unsigned long update_counter;
  unsigned long delete_counter;
  unsigned long schema_counter;
  unsigned long commit_counter;
  unsigned long fail_counter;
  LA_STAT_APPLIER applier;
};

enum la_apply_info_thread_state
{
  LA_APPLY_INFO_THREAD_NONE,
  LA_APPLY_INFO_THREAD_STARTING,
  LA_APPLY_INFO_THREAD_RUNNING,
  LA_APPLY_INFO_THREAD_FAILED
};

/* la_Apply_info_mutex guards the variables after it up to la_Apply_info_thread_error, and la_Info.stored_required_lsa
 * while the thread runs */
static pthread_mutex_t la_Apply_info_mutex = PTHREAD_MUTEX_INITIALIZER;
/* the thread waits on it with a deadline on CLOCK_MONOTONIC, as the other applier waits do, so a change of the system
 * time does not stretch or cut its store interval (la_cond_init_monotonic in la_apply_info_thread_start) */
static pthread_cond_t la_Apply_info_cond = PTHREAD_COND_INITIALIZER;
static bool la_Apply_info_cond_monotonic = false;
static LA_APPLY_INFO_VALUES la_Apply_info_values;	/* the latest values the coordinator published */
static UINT64 la_Apply_info_publish_count = 0;	/* bumped by every publish */
static unsigned long la_Apply_info_store_failures = 0;	/* stores that failed; stored with fail_counter */
static bool la_Apply_info_thread_stop = false;
static la_apply_info_thread_state la_Apply_info_thread_state = LA_APPLY_INFO_THREAD_NONE;
static int la_Apply_info_thread_error = NO_ERROR;	/* the server went down while the thread stored */
/* the coordinator's own: whether the thread runs and stores what is published */
static bool la_Apply_info_thread_running = false;
static pthread_t la_Apply_info_thread;
/* the coordinator's own, used while the thread does not run: progress waits for the main loop to store it, and when
 * the coordinator last tried to store, whether it succeeded or not */
static bool la_Apply_info_store_requested = false;
static UINT64 la_Apply_info_store_attempt_ns = 0;

/* another bounded delete of markers is needed even when no new task retires; set by the store, read by the
 * coordinator's main loop */
/* *INDENT-OFF* */
static std::atomic<bool> la_Marker_cleanup_pending (false);
/* *INDENT-ON* */

/* ranges of commit LSAs the previous run marked as applied above last_committed_lsa, sorted by their first LSA and
 * not overlapping; set at startup, read-only while the workers run (see LA_APPLIED_TX_MARKER_NAME) */
static LA_LSA_RANGE *la_Applied_tx_markers = NULL;
static int la_Applied_tx_marker_count = 0;
/* every commit at or below it was applied by the previous run: the largest range marker loaded; NULL when none */
static LOG_LSA la_Applied_tx_upto_lsa = LSA_INITIALIZER;

static void la_stat_describe_applier (LA_STAT_APPLIER * applier);

#if defined (WINDOWS)
static void la_shutdown_by_signal (void);
#else /* !WINDOWS */
static void la_shutdown_by_signal (int);
#endif /* !WINDOWS */
static void la_init_ha_apply_info (LA_HA_APPLY_INFO * ha_apply_info);

static LOG_PHY_PAGEID la_log_phypageid (LOG_PAGEID logical_pageid);
static int la_log_io_open (const char *vlabel, int flags, int mode);
static int la_log_io_read (char *vname, int vdes, void *io_pgptr, LOG_PHY_PAGEID pageid, int pagesize);
static int la_log_io_read_with_max_retries (char *vname, int vdes, void *io_pgptr, LOG_PHY_PAGEID pageid, int pagesize,
					    int retries);
static int la_find_archive_num (int *arv_log_num, LOG_PAGEID pageid);
static int la_get_range_of_archive (int arv_log_num, LOG_PAGEID * fpageid, DKNPAGES * npages);
static int la_log_fetch_from_archive (LOG_PAGEID pageid, char *data);
static int la_log_fetch (LOG_PAGEID pageid, LA_CACHE_BUFFER * cache_buffer);
static int la_expand_cache_log_buffer (LA_CACHE_PB * cache_pb, int slb_cnt, int slb_size);
static LA_CACHE_BUFFER *la_cache_buffer_replace (LA_CACHE_PB * cache_pb, LOG_PAGEID pageid, int *error_out,
						 int io_pagesize, int buffer_size);
static int la_pin_page_buffer (LA_CACHE_BUFFER * cache_buffer, LOG_PAGEID pageid);
static void la_free_pinned_page_buffers (void);
static LA_CACHE_BUFFER *la_get_page_buffer (LOG_PAGEID pageid, int *error);
static LOG_PAGE *la_get_page (LOG_PAGEID pageid);
static void la_unfix_page_buffer (LA_CACHE_BUFFER * cache_buffer);
static void la_release_page_buffer (LOG_PAGEID pageid);
static void la_release_pinned_page_buffers (const LA_CACHE_BUFFER * keep);
static void la_invalidate_page_buffer (LA_CACHE_BUFFER * cache_buffer);
static void la_decache_page_buffers (LOG_PAGEID from, LOG_PAGEID to);

static int la_find_required_lsa (LOG_LSA * required_lsa);

static int la_get_ha_apply_info (const char *log_path, const char *prefix_name, LA_HA_APPLY_INFO * ha_apply_info);
static int la_insert_ha_apply_info (DB_DATETIME * creation_time, const LA_APPLY_INFO_VALUES * values);
static int la_allocate_apply_stream_id (INT64 * stream_id);
static int la_update_ha_apply_info_start_time (void);
static int la_get_last_ha_applied_info (void);
static int la_update_ha_last_applied_info (const LA_APPLY_INFO_VALUES * values);
static int la_delete_ha_apply_info (void);
static int la_load_applied_tx_markers (void);
static void la_free_applied_tx_markers (void);
static bool la_applied_tx_marker_exists (const LOG_LSA * commit_lsa);
static int la_add_applied_tx_marker (LA_APPLY_WORKER_CONTEXT * context, const LOG_LSA * key_lsa,
				     const LA_LSA_RANGE * ranges, int range_count, LA_STATS * stats);
static void la_worker_end_context (LA_APPLY_WORKER_CONTEXT * context);
static int la_delete_applied_tx_markers (const LOG_LSA * upto_lsa);
static int la_batch_marker_append (LA_APPLY_WORKER_CONTEXT * context, const LA_TASK * task);
static int la_add_batch_markers (LA_APPLY_WORKER_CONTEXT * context, LA_STATS * stats);

static bool la_ignore_on_error (int errid);
static bool la_retry_on_error (int errid);

static LA_CACHE_PB *la_init_cache_pb (void);
static unsigned int log_pageid_hash (const void *key, unsigned int htsize);
static int la_init_cache_log_buffer (LA_CACHE_PB * cache_pb, int slb_cnt, int slb_size);
static int la_fetch_log_hdr (LA_ACT_LOG * act_log);
static int la_open_active_log (LA_ACT_LOG * act_log);
static bool la_is_active_log_replaced (const LA_ACT_LOG * act_log);
static int la_find_log_pagesize (LA_ACT_LOG * act_log, const char *logpath, const char *dbname, bool check_charset);
static bool la_apply_pre (void);
static int la_does_page_exist (LOG_PAGEID pageid);
static int la_init_repl_lists (bool need_realloc);
static LA_APPLY *la_take_apply_slot (int index, int tranid);
static void la_release_apply_slot (LA_APPLY * apply);
static int la_reset_apply_slot_index (void);
static int la_reserve_free_apply_slots (int capacity);
static void la_final_apply_slot_index (void);
static bool la_is_repl_lists_empty ();
static bool la_has_unfinished_read (void);
static LA_APPLY *la_find_apply_list (int tranid);
static int la_log_copy_fromlog (char *rec_type, char *area, int *length, LOG_PAGEID log_pageid, PGLENGTH log_offset,
				LOG_PAGE * log_pgptr);
static LA_ITEM *la_new_repl_item (LOG_LSA * lsa, LOG_LSA * target_lsa);
static void la_add_repl_item (LA_APPLY * apply, LA_ITEM * item);

static DB_VALUE *la_get_item_pk_value (LA_ITEM * item);
static void la_clear_repl_item_key (LA_ITEM * item);
static LA_ITEM *la_make_repl_item (LOG_PAGE * log_pgptr, int log_type, int tranid, LOG_LSA * lsa);
static int la_unpack_repl_string (char **ptr, char **value);
static int la_copy_serial_prior_value (LA_ITEM * item, char *ptr, const char *end);
static void la_unlink_repl_item (LA_APPLY * apply, LA_ITEM * item);
static void la_free_repl_item (LA_APPLY * apply, LA_ITEM * item);
static void la_free_repl_item_memory (LA_ITEM * item);
static size_t la_malloc_chunk_bytes (size_t size);
static void la_charge_repl_item (LA_ITEM * item);
static void la_return_items_flush (void);
static void la_free_returned_items (void);
static void la_free_all_repl_items_except_head (LA_APPLY * apply);
static void la_free_all_repl_items (LA_APPLY * apply);
static void la_free_and_add_next_repl_item (LA_APPLY * apply, LA_ITEM * next_item, LOG_LSA * lsa);
static void la_clear_applied_info (LA_APPLY * apply);
static void la_clear_all_repl_lists (void);

static int la_set_repl_log (LOG_PAGE * log_pgptr, int log_type, int tranid, LOG_LSA * lsa);
static time_t la_retrieve_eot_time (LOG_PAGE * pgptr, LOG_LSA * lsa, int *error);
static int la_get_wset_label (LOG_PAGE * pgptr, LOG_LSA * lsa, LOG_LSA * dependency_lsa, LOG_LSA * gap_lsa);
static int la_get_raw_offset_internal (OR_BUF * buf, int *error, int offset_size);
static int la_cache_oos_value (const OID * head_oid, const OID * next_chunk_oid, const char *payload,
			       int payload_length);
static LA_OOS_CACHE_ENTRY *la_lookup_oos_value (const OID * head_oid);
static void la_clear_oos_cache (void);
static void la_note_oos_item (bool reused, int attrid);
static bool la_oos_item_is_reused (int ordinal, int attrid);
static void la_forget_oos_row (void);
static void la_release_oos_thread_state (void);
static void la_discard_unpaired_oos_objects (LA_APPLY_WORKER_CONTEXT * context, LA_STATS * stats);
static bool la_is_oos_item (const LA_ITEM * item);
static bool la_is_row_item (const LA_ITEM * item);
static bool la_skip_rest_of_oos_row (LA_ITEM * item, LA_STATS * stats);
static void la_skip_failed_item (LA_APPLY_WORKER_CONTEXT * context, LA_ITEM * item, LA_STATS * stats);
static void la_end_item_of_row (LA_APPLY_WORKER_CONTEXT * context, LA_APPLY * apply, LA_ITEM * item, LA_STATS * stats);
static int la_resolve_oos_value_for_sql_log (const OID * head_oid, DB_BIGINT oos_length, SM_ATTRIBUTE * att,
					     DB_VALUE * value);
static const char *la_read_sql_log_lob_unit (const void **chunk, int *length);
static int la_add_sql_log_lob (const OID * head_oid, DB_BIGINT oos_length, SM_ATTRIBUTE * att);
static int la_get_current (OR_BUF * buf, SM_CLASS * sm_class, int bound_bit_flag, DB_OTMPL * def, DB_VALUE * key,
			   int offset_size);
static void la_make_room_for_mvcc_insid (RECDES * recdes);
static void la_make_room_for_mvcc_delid_and_prev_ver (RECDES * recdes);
static int la_disk_to_obj (MOBJ classobj, RECDES * record, DB_OTMPL * def, DB_VALUE * key);
static char *la_get_zipped_data (LA_APPLY_WORKER_CONTEXT * context, LOG_RCVINDEX rcvindex, char *undo_data,
				 int undo_length, bool is_diff, bool is_undo_zip, bool is_overflow, char **rec_type,
				 char **data, int *length);
static int la_get_undoredo_diff (LA_APPLY_WORKER_CONTEXT * context, LOG_PAGE ** pgptr, LOG_PAGEID * pageid,
				 PGLENGTH * offset, bool * is_undo_zip, char **undo_data, int *undo_length);
static int la_get_log_data (LA_APPLY_WORKER_CONTEXT * context, LOG_RECORD_HEADER * lrec, LOG_LSA * lsa,
			    LOG_PAGE * pgptr, unsigned int match_rcvindex, unsigned int *rcvindex, void **logs,
			    char **rec_type, char **data, int *d_length);
static int la_get_overflow_recdes (LA_APPLY_WORKER_CONTEXT * context, LOG_RECORD_HEADER * lrec, void *logs,
				   RECDES * recdes, unsigned int rcvindex);
static int la_get_next_update_log (LA_APPLY_WORKER_CONTEXT * context, LOG_RECORD_HEADER * prev_lrec, LOG_PAGE * pgptr,
				   void **logs, char **rec_type, char **data, int *d_length);
static int la_get_relocation_recdes (LA_APPLY_WORKER_CONTEXT * context, LOG_RECORD_HEADER * lrec, LOG_PAGE * pgptr,
				     unsigned int match_rcvindex, void **logs, char **rec_type, RECDES * recdes);
static int la_rebuild_oos_recdes (LA_APPLY_WORKER_CONTEXT * context, LOG_LSA * lsa, RECDES * recdes,
				  OID * head_oid_out);
static int la_get_recdes (LA_APPLY_WORKER_CONTEXT * context, LOG_LSA * lsa, LOG_PAGE * pgptr, RECDES * recdes,
			  unsigned int *rcvindex, char *rec_type, bool is_mvcc_class);
static void la_log_apply_error (const char *op_name, int err_id, LA_ITEM * item, int error, LA_STATS * stats);
static void la_set_error_sql_log (const char *class_name, DB_VALUE * key_val);
static int la_write_delete_sql_log (LA_ITEM * item, DB_OBJECT * class_obj);
static int la_write_update_sql_log (LA_ITEM * item, DB_OBJECT * class_obj, RECDES * recdes);
static int la_write_insert_sql_log (LA_ITEM * item, DB_OBJECT * class_obj, RECDES * recdes);
static int la_apply_dummy_oos_log (LA_APPLY * apply, LA_ITEM * item, LA_STATS * stats);
static int la_apply_delete_log (LA_APPLY_WORKER_CONTEXT * context, LA_ITEM * item, LA_STATS * stats);
static int la_apply_update_log (LA_APPLY_WORKER_CONTEXT * context, LA_ITEM * item, LA_STATS * stats);
static int la_apply_insert_log (LA_APPLY_WORKER_CONTEXT * context, LA_ITEM * item, LA_STATS * stats);
static int la_apply_oos_insert_log (LA_APPLY_WORKER_CONTEXT * context, LA_APPLY * apply, LA_ITEM * item,
				    LA_STATS * stats);
static int la_apply_oos_reuse_log (LA_APPLY * apply, LA_ITEM * item, LA_STATS * stats);
static void la_sql_compile_lock (void);
static void la_sql_compile_unlock (void);
static int la_coordinator_tran_begin (void);
static void la_coordinator_tran_end (int save_wait_msecs);
static int la_update_query_execute (const char *sql, bool au_disable);
static int la_update_query_execute_with_values (const char *sql, int arg_count, DB_VALUE * vals, bool au_disable);
static int la_apply_statement_log (LA_ITEM * item, LA_STATS * stats);
static bool la_can_log_repl_sql (LA_ITEM * item, DB_OBJECT * class_obj);
static int la_apply_repl_log (LA_APPLY_WORKER_CONTEXT * context, LA_APPLY * apply, LOG_LSA * commit_lsa,
			      int *total_rows, LOG_LSA * committed_rep_lsa, LA_STATS * stats);
static void la_free_repl_items_by_tranid (int tranid);
static int la_log_record_process (LOG_RECORD_HEADER * lrec, LOG_LSA * final, LOG_PAGE * pg_ptr);
static LA_APPLY *la_detach_sysop_fragment (LA_APPLY * outer, const LOG_LSA * fragment_lsa);
static int la_coordinator_process_sysop_end (LOG_RECORD_HEADER * lrec, LOG_LSA * final, LOG_PAGE * pg_ptr);
static int la_get_sysop_end_postpone (LOG_PAGE * pgptr, LOG_LSA * lsa, bool * logical_run_postpone,
				      bool * sysop_postpone);
static bool la_coordinator_set_commit_dependency (LA_TASK * task);
static int la_coordinator_process_commit (LOG_RECORD_HEADER * lrec, LOG_LSA * final, LOG_PAGE * pg_ptr);
static bool la_is_done_state (int ha_server_state);
static bool la_record_end_is_stale (const LOG_HEADER * iter_log_hdr);
static bool la_is_received_log_end (const LOG_HEADER * iter_log_hdr);
static bool la_is_cut_active_pending (void);
static int la_report_cut_done_again (void);
static bool la_needs_recovering (const LOG_HEADER * log_hdr);
static int la_notify_recovering (const LOG_HEADER * log_hdr);
static int la_change_state (void);
static void la_refresh_ha_verdict (void);
static void la_check_lost_source (const LOG_HEADER * log_hdr);
static void la_ask_local_server_state (void);
static int la_write_cut_lsa (const LOG_LSA * cut_lsa);
static int la_save_cut_file (void);
static void la_read_cut_lsa (void);
static bool la_is_epoch_split_brain (const HB_EPOCH * epoch);
static int la_unlink_cut_file (void);
static void la_remove_ended_cut_file (void);
static void la_end_tail_skip (const char *reason);
static LA_TAIL_ACTION la_halt_tail (const char *message);
static bool la_start_tail_skip (void);
static LA_TAIL_ACTION la_skip_tail_record (const LOG_RECORD_HEADER * lrec, LOG_PAGE * pg_ptr);
static int la_log_commit (bool update_commit_time);
static int la_log_commit_in_background (bool update_commit_time);
static void la_coordinator_wait_caught_up (void);
static void la_log_commit_prepare (bool update_commit_time);
static unsigned long la_get_mem_size (void);
static int la_check_mem_size (void);
static int la_check_time_commit (struct timeval *time, unsigned int threshold);

static void la_init (const char *log_path, const int max_mem_size);

static int la_check_duplicated (const char *logpath, const char *dbname, int *lockf_vdes, int *last_deleted_arv_num);
static int la_lock_dbname (int *lockf_vdes, char *db_name, char *log_path);
static void la_unlock_dbname_at_cut (void);
static int la_unlock_dbname (int *lockf_vdes, char *db_name, bool clear_owner, LOG_HEADER * stale_hdr,
			     bool * ended_stale);

static void la_shutdown (void);

static int la_remove_archive_logs (const char *db_name, int last_deleted_arv_num, int nxarv_num,
				   int max_arv_count_to_delete);

static LA_ITEM *la_get_next_repl_item (LA_ITEM * item, bool is_long_trans, LOG_LSA * last_lsa, int *error);
static LA_ITEM *la_get_next_repl_item_from_list (LA_ITEM * item);
static LA_ITEM *la_get_next_repl_item_from_log (LA_ITEM * item, LOG_LSA * last_lsa, int *error);

static int la_commit_transaction (unsigned long long applied_item_count);
static int la_find_last_deleted_arv_num (void);

static bool la_restart_on_bulk_flush_error (int errid);
static char *la_get_hostname_from_log_path (char *log_path);

static int la_delay_replica (time_t eot_time);

static float la_get_avg (int *array, int size);
static void la_get_adaptive_time_commit_interval (int *time_commit_interval, int *delay_hist);

static int la_flush_repl_items (bool immediate, LA_STATS * stats, const OID * marker_class_oid);

/* run by the coordinator */
static int la_coordinator_initialize_resources (void);
static int la_start_apply_workers (void);
static void la_stop_apply_workers (void);
static void la_free_unretired_fragments (void);
static void la_free_pending_fragment (const LA_TASK * task, void *arg);
static int la_coordinator_commit_apply_info (bool final_store);
static int la_apply_info_store (bool final_store, bool * stored);
static void la_apply_info_delete_markers (const LOG_LSA * upto_lsa);
static void la_apply_info_collect (LA_APPLY_INFO_VALUES * values);
static void la_apply_info_publish (void);
static void la_apply_info_thread_start (void);
static void la_apply_info_thread_stop (void);
static int la_apply_info_thread_get_error (void);
static void *la_apply_info_thread_main (void *arg);
static void la_coordinator_release_apply_slot (LA_INFLIGHT_ENTRY * entry);
static void la_coordinator_add_result_stats (const LA_RESULT * result);
static int la_coordinator_store_requested_apply_info (void);
static int la_coordinator_before_dispatch (void *context, const LA_TASK * task);
static void la_coordinator_discard_task (void *context, LA_TASK * task);
static void la_coordinator_retire_entry (void *context, LA_INFLIGHT_ENTRY * entry, const LOG_LSA * frontier);
static int la_coordinator_store_progress (void *context);
static bool la_coordinator_shutdown_requested (void *context);
static bool la_coordinator_read_ahead_over_budget (void *context);
static bool la_worker_shutdown_requested (void);

/* Worker callbacks and helpers for applying one task. */
static void la_request_shutdown (int error);
static void la_stat_note_class (LA_STATS * stats, const char *class_name);
static const char *la_worker_task_class (void);
static void la_wall_time_from_monotonic (UINT64 monotonic_ns, struct timeval *tv);
static MOP la_worker_find_class (LA_APPLY_WORKER_CONTEXT * context, const char *class_name);
static void la_worker_forget_class (LA_APPLY_WORKER_CONTEXT * context);
static void la_worker_apply_task (LA_APPLY_WORKER_CONTEXT * context, LA_TASK * task, int trace_level,
				  unsigned long long *worker_applied_item_count, LA_RESULT * result);
static void la_worker_run_task (LA_APPLY_WORKER_CONTEXT * context, LA_TASK * task, int trace_level,
				unsigned long long *worker_applied_item_count, LA_RESULT * result);
static int la_worker_flush_batch (LA_APPLY_WORKER_CONTEXT * context, LA_STATS * stats);
static void la_worker_finish_task (LA_APPLY_WORKER_CONTEXT * context, const LA_TASK * task, int trace_level,
				   const LA_STATS * stats, unsigned long long *worker_applied_item_count);
static int la_worker_commit_batch (LA_APPLY_WORKER_CONTEXT * context, int task_count,
				   unsigned long long worker_applied_item_count, LA_RESULT * results);
static void la_worker_take_flush_failures (LA_RESULT * results, int task_count);
static void la_worker_abort_batch (LA_APPLY_WORKER_CONTEXT * context);

static bool la_need_filter_out (LA_ITEM * item);
static int la_create_repl_filter (void);
static void la_destroy_repl_filter (void);
static void la_print_repl_filter_info (void);

static int check_reinit_copylog (void);

#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
static THREAD_RET_T THREAD_CALLING_CONVENTION la_process_dk_request (void *arg);
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */

/*
 * la_shutdown_by_signal() - When the process catches the SIGTERM signal,
 *                                it does the shutdown process.
 *   return: none
 *
 * Note:
 *        set the "need_shutdown" flag as true, then each threads would
 *        process "shutdown"
 */
static void
#if defined (WINDOWS)
la_shutdown_by_signal (void)
#else				/* !WINDOWS */
la_shutdown_by_signal (int ignore)
#endif				/* !WINDOWS */
{
  la_applier_need_shutdown = true;
  la_applier_shutdown_by_signal = true;
}

/*
 * la_force_shutdown() - whether applylogdb was told to stop, so it must not connect again after an error
 *
 * Note: a stop a worker asked for after its own error is left out; see la_applier_stop_by_worker.
 */
bool
la_force_shutdown (void)
{
  if (la_applier_shutdown_by_signal)
    {
      return true;
    }

  return (la_applier_need_shutdown && !la_applier_stop_by_worker) ? true : false;
}

/*
 * la_worker_shutdown_requested() - whether the workers must stop, for any reason including another worker's error
 */
static bool
la_worker_shutdown_requested (void)
{
  return (la_applier_need_shutdown || la_applier_shutdown_by_signal) ? true : false;
}

static int
la_coordinator_before_dispatch (void *context, const LA_TASK * task)
{
  (void) context;
  assert (task != NULL);

  if (!task->has_items || LSA_LE (&task->commit_lsa, &la_Info.last_committed_lsa))
    {
      return NO_ERROR;
    }

  return la_lock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, la_Info.log_path);
}

/*
 * la_coordinator_release_apply_slot() - give back the repl_list slot of a retired task
 *   entry(in): the retired in-flight entry
 *
 * Note:
 *   A SYSOP fragment owns a slot detached from its transaction, so the slot is freed with its items.
 *   Any other slot belongs to the repl_lists pool and is only cleared for reuse.
 */
static void
la_coordinator_release_apply_slot (LA_INFLIGHT_ENTRY * entry)
{
  LA_APPLY *apply = la_inflight_entry_get_apply (entry);

  /* the items the workers applied so far go back to this thread, which allocated them */
  la_free_returned_items ();

  if (apply == NULL)
    {
      /* a commit without replicated items has no slot */
      return;
    }

  if (la_inflight_entry_get_rectype (entry) == LOG_SYSOP_END)
    {
      apply = la_inflight_entry_take_apply (entry);
      la_free_all_repl_items (apply);
      free_and_init (apply);
      return;
    }

  LSA_SET_NULL (&apply->start_lsa);
  LSA_SET_NULL (&apply->last_lsa);
  LSA_SET_NULL (&apply->last_sysop_fragment_lsa);
  la_release_apply_slot (apply);
}

/*
 * la_coordinator_show_applied_record_time() - show the master time of the held records that are applied now
 *
 * Note:
 *   A COMMIT the coordinator completes without a task, and an HA server state record, are read while the workers
 *   may still apply many units before them. Their master time is held (la_gate_defer_record_time) and shows here
 *   once everything up to them is applied, as the serial applier shows it right after applying: log_record_time
 *   gives the delay of _db_ha_apply_info and applyinfo, and the adaptive commit interval
 *   (la_get_adaptive_time_commit_interval). Called where the frontier may have moved and once per pass of the
 *   coordinator's read loop.
 */
static void
la_coordinator_show_applied_record_time (void)
{
  time_t record_time = la_gate_take_applied_record_time (la_coordinator_drain_complete ());

  if (record_time > la_Info.log_record_time)
    {
      la_Info.log_record_time = record_time;
    }
}

static void
la_coordinator_retire_entry (void *context, LA_INFLIGHT_ENTRY * entry, const LOG_LSA * frontier)
{
  const LA_RESULT *result;

  (void) context;
  assert (entry != NULL);

  result = la_inflight_entry_get_result (entry);
  assert (result != NULL);
  assert (frontier == NULL || LSA_GE (frontier, &la_Info.committed_lsa));

  la_coordinator_release_apply_slot (entry);
  /* frontier is NULL only when the gate has none yet; committed_lsa then stays where it is */
  if (frontier != NULL && LSA_GT (frontier, &la_Info.committed_lsa))
    {
      LSA_COPY (&la_Info.committed_lsa, frontier);
    }
  la_coordinator_add_result_stats (result);
  la_coordinator_show_applied_record_time ();
}

/*
 * la_coordinator_add_result_stats() - add a retired task's result to the applier totals
 *   result(in): result of the retired task
 *
 * Note:
 *   Results retire in the order the tasks were handed over, not commit order, so committed_rep_lsa only
 *   moves forward. It is shown in _db_ha_apply_info and applyinfo and is not used to decide what to
 *   re-apply.
 */
static void
la_coordinator_add_result_stats (const LA_RESULT * result)
{
  if (!LSA_ISNULL (&result->committed_rep_lsa) && LSA_GT (&result->committed_rep_lsa, &la_Info.committed_rep_lsa))
    {
      LSA_COPY (&la_Info.committed_rep_lsa, &result->committed_rep_lsa);
    }
  la_Info.insert_counter += result->stats.insert_counter;
  la_Info.update_counter += result->stats.update_counter;
  la_Info.delete_counter += result->stats.delete_counter;
  la_Info.schema_counter += result->stats.schema_counter;
  la_Info.fail_counter += result->stats.fail_counter;
  la_Info.num_unflushed += result->stats.num_unflushed;
  la_Info.total_rows += result->total_rows;

  /* a SYSOP fragment has no master COMMIT time (log_record_time 0); as in the serial applier, only a COMMIT shows
   * when the master wrote it. Results retire in hand-over order, not commit order, and a held record time
   * (la_coordinator_show_applied_record_time) may have shown a later time first, so an earlier time does not
   * replace it. */
  if (result->rectype == LOG_COMMIT)
    {
      if (result->log_record_time > la_Info.log_record_time)
	{
	  la_Info.log_record_time = result->log_record_time;
	}
      la_Info.commit_counter++;
    }

  la_stat_add_result (result);
}

/*
 * la_coordinator_store_requested_apply_info() - store the progress requested while the apply info thread does not run
 *   return: NO_ERROR, or ER_NET_CANT_CONNECT_SERVER when the server is down
 *
 * Note:
 *   Called where the coordinator waits for more to do: at the top of the main loop, which every wait for the log comes
 *   back to, and while a replica delay or time bound holds a transaction. The last progress is therefore stored also after the
 *   master has gone idle. Tries at most once per ha_applylogdb_max_commit_interval_in_msecs, counted from the last try:
 *   storing on every retire makes each retire a commit on this server, and in a mutual HA pair the two appliers would
 *   feed each other empty transactions without end. A store that fails keeps the request for the next interval.
 */
static int
la_coordinator_store_requested_apply_info (void)
{
  UINT64 interval_ns;
  int error;

  if (la_Apply_info_thread_running || !la_Apply_info_store_requested)
    {
      return NO_ERROR;
    }

  interval_ns = (UINT64) prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS) * 1000000ULL;
  if (la_monotonic_now_ns () - la_Apply_info_store_attempt_ns < interval_ns)
    {
      return NO_ERROR;
    }

  error = la_coordinator_commit_apply_info (false);

  return ER_IS_SERVER_DOWN_ERROR (error) ? error : NO_ERROR;
}

/*
 * la_coordinator_store_progress() - hand the retired progress over to be stored
 *   return: NO_ERROR, or the server error the apply info thread met
 *   context(in): unused
 *
 * Note: a retire also runs in the middle of a hand-over, so it does no database work itself.
 */
static int
la_coordinator_store_progress (void *context)
{
  (void) context;

  if (!la_Apply_info_thread_running)
    {
      la_Apply_info_store_requested = true;
      return NO_ERROR;
    }

  la_apply_info_publish ();

  return la_apply_info_thread_get_error ();
}

static bool
la_coordinator_shutdown_requested (void *context)
{
  (void) context;

  return la_applier_need_shutdown;
}

/*
 * la_coordinator_read_ahead_over_budget() - whether the items the coordinator made and has not freed are over their
 *                                           share of ha_apply_max_mem_size
 *   return: true to stop submitting units for now
 *
 * Note: called before every unit is submitted (la_coordinator_wait_for_read_ahead_budget), so under the budget it is
 *       one load. Over it, the items the workers have handed back are freed first: they are charged until then, and
 *       are otherwise freed only when a task retires.
 */
static bool
la_coordinator_read_ahead_over_budget (void *context)
{
  (void) context;

  if (la_Item_charged_bytes.load (std::memory_order_relaxed) <= la_Item_budget_bytes)
    {
      return false;
    }

  la_free_returned_items ();

  return la_Item_charged_bytes.load (std::memory_order_relaxed) > la_Item_budget_bytes;
}

/*
 * la_stat_note_class() - record the class of a row just applied
 *   stats(in/out): the transaction's apply statistics
 *   class_name(in): class of the applied row
 */
static void
la_stat_note_class (LA_STATS * stats, const char *class_name)
{
  size_t len;

  (void) stats;

  /* most rows of a task are of the class before them: compare first, and copy only on a change */
  if (la_Task_class_name[0] != '\0' && strcmp (la_Task_class_name, class_name) == 0)
    {
      return;
    }

  if (la_Task_class_name[0] != '\0')
    {
      la_Task_multi_class = true;
    }

  /* a plain bounded copy: this runs for the first row of every task */
  len = strnlen (class_name, sizeof (la_Task_class_name) - 1);
  memcpy (la_Task_class_name, class_name, len);
  la_Task_class_name[len] = '\0';
}

/*
 * la_worker_task_class() - the class the current task of this worker wrote rows of
 *   return: the class name, or NULL when the task wrote none or rows of more than one class
 */
static const char *
la_worker_task_class (void)
{
  return (!la_Task_multi_class && la_Task_class_name[0] != '\0') ? la_Task_class_name : NULL;
}

/*
 * la_wall_time_from_monotonic() - the wall-clock time of a CLOCK_MONOTONIC reading, for the statistics
 *   monotonic_ns(in): the reading
 *   tv(out): its wall-clock time
 *
 * Note: reads the wall clock once every LA_WALL_OFFSET_TASKS calls instead of on every task; a clock step in between
 *       shows in the statistics only until the next read.
 */
static void
la_wall_time_from_monotonic (UINT64 monotonic_ns, struct timeval *tv)
{
  INT64 wall_ns;

  if (la_Wall_offset_tasks_left <= 0)
    {
      struct timeval now;
      UINT64 now_monotonic_ns;

      gettimeofday (&now, NULL);
      now_monotonic_ns = la_monotonic_now_ns ();
      la_Wall_minus_monotonic_ns = ((INT64) now.tv_sec * 1000000000LL + (INT64) now.tv_usec * 1000LL)
	- (INT64) now_monotonic_ns;
      la_Wall_offset_tasks_left = LA_WALL_OFFSET_TASKS;
    }
  la_Wall_offset_tasks_left--;

  wall_ns = (INT64) monotonic_ns + la_Wall_minus_monotonic_ns;
  tv->tv_sec = (time_t) (wall_ns / 1000000000LL);
  tv->tv_usec = (suseconds_t) ((wall_ns % 1000000000LL) / 1000LL);
}

/*
 * la_worker_find_class() - find the class of a row, reusing the class of the previous row of the transaction
 *   return: the class, or NULL with the error of db_find_class
 *   context(in/out): the worker's apply context; NULL looks the class up every time
 *   class_name(in): class of the row
 */
static MOP
la_worker_find_class (LA_APPLY_WORKER_CONTEXT * context, const char *class_name)
{
  MOP class_mop;
  size_t len;

  if (context != NULL && context->cached_class_mop != NULL && strcmp (context->cached_class_name, class_name) == 0)
    {
      return context->cached_class_mop;
    }

  class_mop = db_find_class (class_name);
  if (context == NULL)
    {
      return class_mop;
    }

  la_worker_forget_class (context);
  if (class_mop != NULL)
    {
      len = strnlen (class_name, sizeof (context->cached_class_name) - 1);
      memcpy (context->cached_class_name, class_name, len);
      context->cached_class_name[len] = '\0';
      context->cached_class_mop = class_mop;
    }

  return class_mop;
}

/*
 * la_worker_forget_class() - drop the class kept by la_worker_find_class
 *   context(in/out): the worker's apply context, or NULL
 */
static void
la_worker_forget_class (LA_APPLY_WORKER_CONTEXT * context)
{
  if (context == NULL)
    {
      return;
    }

  context->cached_class_mop = NULL;
  context->cached_class_name[0] = '\0';
  context->cached_class_info_valid = false;
}

/*
 * la_worker_run_task() - apply one task on the calling worker and fill its result
 *   context(in/out): the worker's apply context
 *   task(in): transaction to apply
 *   trace_level(in): ha_writeset_trace_level, read once by the worker
 *   worker_applied_item_count(in/out): items this worker has applied so far
 *   result(in/out): result started by la_result_init; the outcome of each step is filled in
 *
 * Note:
 *   The worker module calls this for each task it takes from the task queue; only COMMIT and SYSOP_END tasks
 *   are queued. The task is applied by la_worker_apply_task. Around it, for the statistics, a task with
 *   items is shown as the worker's current task while it runs, and the time it took goes into result.
 */
static void
la_worker_run_task (LA_APPLY_WORKER_CONTEXT * context, LA_TASK * task, int trace_level,
		    unsigned long long *worker_applied_item_count, LA_RESULT * result)
{
  struct timeval begin;

  assert (context != NULL);
  assert (task != NULL);
  assert (result != NULL);
  assert (worker_applied_item_count != NULL);
  assert (task->rectype == LOG_COMMIT || task->rectype == LOG_SYSOP_END);

  /* the items of the task go back to the coordinator that allocated them (la_free_repl_item) */
  la_Item_free_deferred = true;
  la_Task_class_name[0] = '\0';
  la_Task_multi_class = false;

  la_wall_time_from_monotonic (result->apply_begin_ns, &begin);
  if (task->has_items)
    {
      la_stat_worker_begin (context->worker_idx, task, &begin, result->apply_begin_ns);
    }

  la_worker_apply_task (context, task, trace_level, worker_applied_item_count, result);

  result->apply_end_ns = la_monotonic_now_ns ();
  la_wall_time_from_monotonic (result->apply_end_ns, &result->apply_end_time);
  if (result->apply_end_ns >= result->apply_begin_ns)
    {
      result->busy_usec = (result->apply_end_ns - result->apply_begin_ns) / 1000ULL;
    }
  /* the task stays the worker's current one until the worker waits or commits (la_worker_stat_idle) */
}

/*
 * la_worker_stat_idle() - the worker stops applying for a while: it no longer has a current task
 *   context(in): the worker's apply context
 *
 * Note: called by the worker module before it waits for tasks or commits. Tasks applied back to back stay shown as
 *       one busy stretch, so the statistics lock is taken once per task instead of twice.
 */
static void
la_worker_stat_idle (LA_APPLY_WORKER_CONTEXT * context)
{
  la_stat_worker_end (context->worker_idx, la_monotonic_now_ns ());
}

/*
 * la_worker_apply_task() - apply one task without committing it; the body of la_worker_run_task
 *   the arguments are those of la_worker_run_task
 *
 * Note:
 *   The transaction's items are applied into the worker's open slave transaction. Their changes are sent to the
 *   server whenever LA_MAX_UNFLUSHED_REPL_ITEMS of them are buffered, across tasks, and the rest just before the
 *   worker module commits several tasks in that transaction together (la_worker_commit_batch), as the serial
 *   applier did; flushing each task on its own would cost a server request per transaction. A transaction that
 *   applied an item also marks its commit in the same slave transaction, so a restart does not apply it again
 *   (LA_APPLIED_TX_MARKER_NAME).
 *   A failed step skips the ones after it, rolls the slave transaction back and puts its error into result. The
 *   rollback also undoes the other tasks of the open transaction; the worker module reports none of them and
 *   stops, so a restart applies them again in order.
 */
static void
la_worker_apply_task (LA_APPLY_WORKER_CONTEXT * context, LA_TASK * task, int trace_level,
		      unsigned long long *worker_applied_item_count, LA_RESULT * result)
{
  int total_rows = 0;

  result->error =
    la_apply_repl_log (context, task->apply, &task->commit_lsa, &total_rows, &result->committed_rep_lsa,
		       &result->stats);
  result->total_rows = total_rows;

  LA_WSET_TRACE_IF (trace_level >= 2,
		    "worker apply end trid=%d commit_lsa=%lld|%d type=%d worker=%zu dispatch=%llu "
		    "rows=%d error=%d\n",
		    task->tranid, LSA_AS_ARGS (&task->commit_lsa),
		    task->rectype, (size_t) context->worker_idx, (unsigned long long) task->dispatch_seq, total_rows,
		    result->error);

  /* Queue the markers after the data. They use the same row batch and slave transaction, so no SQL compilation
   * or separate marker INSERT request is needed.
   * TODO: Add retries for transient marker failures. If the transaction has been aborted, retry the entire
   * replication task, not just the marker. */
  /* Remember the markers; la_worker_commit_batch writes them into the same slave transaction just before it
   * commits, so they exist exactly when the data does (see LA_APPLIED_TX_MARKER_NAME). A single worker takes the
   * tasks in commit order (they are dispatched without parking or merging) and commits them all or none, so one
   * range marker up to the last task that applied a row covers its transaction. With several workers the tasks of
   * one transaction need not be consecutive, so the commits are listed, as ranges of tasks that were submitted one
   * right after the other (la_batch_marker_append). */
  if (result->error == NO_ERROR && total_rows > 0)
    {
      if (la_Info.worker_count == 1)
	{
	  LSA_COPY (&context->batch_upto_lsa, &task->commit_lsa);
	  context->batch_has_rows = true;
	}
      else
	{
	  result->error = la_batch_marker_append (context, task);
	}
    }
  else
    {
      /* a task that applied nothing, or was skipped as already applied, is not listed; the next task starts a new
       * range so that a range never covers it */
      LSA_SET_NULL (&context->batch_run_last);
    }

  if (result->error != NO_ERROR)
    {
      /* the changes applied so far stay in the open slave transaction; roll them back with the other tasks of
       * the transaction, or a later commit would keep them without their marker */
      la_worker_abort_batch (context);
      result->stats.num_unflushed = 0;
      return;
    }

  la_worker_finish_task (context, task, trace_level, &result->stats, worker_applied_item_count);
}

/*
 * la_worker_flush_batch() - send the changes still buffered in the worker's open slave transaction to the server
 *   return: NO_ERROR or the flush error
 *   context(in): the worker's apply context
 *   stats(in/out): apply statistics of the last task in the transaction; flush failures are counted there
 */
static int
la_worker_flush_batch (LA_APPLY_WORKER_CONTEXT * context, LA_STATS * stats)
{
  int error;

  LA_WSET_TRACE (2, "worker flush begin worker=%zu unflushed=%d\n", (size_t) context->worker_idx,
		 __gv_loc_repl.ws_get_repl_obj_count ());

  error = la_flush_repl_items (true, stats, &context->marker_class_oid);
  if (error == NO_ERROR && __gv_loc_repl.ws_get_repl_obj_count () == 0)
    {
      /* nothing refers to the pool's records any more */
      la_release_oversized_recdes (context);
    }

  LA_WSET_TRACE (2, "worker flush end worker=%zu error=%d\n", (size_t) context->worker_idx, error);

  return error;
}

/*
 * la_worker_finish_task() - count an applied task; it stays uncommitted in the worker's open slave transaction
 *   context(in): the worker's apply context
 *   task(in): transaction that was applied
 *   trace_level(in): ha_writeset_trace_level
 *   stats(in): the transaction's apply statistics
 *   worker_applied_item_count(in/out): items this worker has applied so far
 */
static void
la_worker_finish_task (LA_APPLY_WORKER_CONTEXT * context, const LA_TASK * task, int trace_level,
		       const LA_STATS * stats, unsigned long long *worker_applied_item_count)
{
  *worker_applied_item_count +=
    stats->insert_counter + stats->update_counter + stats->delete_counter + stats->fail_counter;

  LA_WSET_TRACE_IF (trace_level >= 2,
		    "worker apply finish trid=%d commit_lsa=%lld|%d worker=%zu dispatch=%llu\n",
		    task->tranid, LSA_AS_ARGS (&task->commit_lsa),
		    (size_t) context->worker_idx, (unsigned long long) task->dispatch_seq);
}

/*
 * la_worker_commit_batch() - commit the tasks applied in the worker's open slave transaction
 *   return: NO_ERROR or the commit error
 *   context(in): the worker's apply context
 *   task_count(in): tasks in the transaction, for the trace
 *   worker_applied_item_count(in): items this worker has applied so far
 *   results(in/out): results of the tasks in the transaction, in the order they were applied; the flush counts its
 *                    failures in the statistics of the last one
 *
 * Note:
 *   Called by the worker module (LA_WORKER_CONFIG.commit_batch). The buffered changes are flushed first. A
 *   failed flush or commit leaves nothing of the transaction; it is rolled back here in case the server kept it
 *   open.
 */
static int
la_worker_commit_batch (LA_APPLY_WORKER_CONTEXT * context, int task_count, unsigned long long worker_applied_item_count,
			LA_RESULT * results)
{
  LA_STATS *stats = &results[task_count - 1].stats;
  int error = NO_ERROR;

  error = la_add_batch_markers (context, stats);
  if (error == NO_ERROR)
    {
      error = la_worker_flush_batch (context, stats);
    }
  if (error != NO_ERROR)
    {
      la_worker_abort_batch (context);
      stats->num_unflushed = 0;
      return error;
    }

  LA_WSET_TRACE (2, "worker commit begin worker=%zu tasks=%d\n", (size_t) context->worker_idx, task_count);

  error = la_commit_transaction (worker_applied_item_count);
  if (error != NO_ERROR)
    {
      la_worker_abort_batch (context);
      return error;
    }

  la_worker_forget_class (context);
  context->batch_has_rows = false;
  context->batch_range_count = 0;
  LSA_SET_NULL (&context->batch_run_last);
  context->tran_applied_tasks = 0;

  la_worker_take_flush_failures (results, task_count);

  return NO_ERROR;
}

/*
 * la_take_uncounted() - take uncounted failed rows off one counter, as many as it holds
 *   counter(in/out): the counter of a task
 *   uncounted(in/out): failed rows not yet taken off any counter
 */
static void
la_take_uncounted (unsigned long *counter, unsigned long *uncounted)
{
  unsigned long n = (*counter < *uncounted) ? *counter : *uncounted;

  *counter -= n;
  *uncounted -= n;
}

/*
 * la_worker_take_flush_failures() - take the failed rows no flush could count off the tasks of a committed batch
 *   results(in/out): results of the tasks in the batch, in the order they were applied
 *   task_count(in): number of them
 *
 * Note:
 *   A flush sends the rows of every task in the open slave transaction but takes a failed row off the counter of
 *   the task it flushes for, which may have applied no row of that operation. The serial applier took it off a
 *   global counter. The rows left over are taken here off the latest tasks that count them, so the totals the
 *   coordinator sums (applyinfo) match the rows applied.
 */
static void
la_worker_take_flush_failures (LA_RESULT * results, int task_count)
{
  for (int i = task_count - 1; i >= 0; i--)
    {
      la_take_uncounted (&results[i].stats.insert_counter, &la_Flush_uncounted_inserts);
      la_take_uncounted (&results[i].stats.update_counter, &la_Flush_uncounted_updates);
      la_take_uncounted (&results[i].stats.delete_counter, &la_Flush_uncounted_deletes);
    }

  la_Flush_uncounted_inserts = 0;
  la_Flush_uncounted_updates = 0;
  la_Flush_uncounted_deletes = 0;
}

/*
 * la_worker_abort_batch() - roll back the worker's open slave transaction
 *   context(in): the worker's apply context
 *
 * Note:
 *   Called after a failed task or commit, and by the worker module when it stops with tasks it has not
 *   committed (LA_WORKER_CONFIG.abort_batch). None of those tasks is reported, so a restart applies them again.
 */
static void
la_worker_abort_batch (LA_APPLY_WORKER_CONTEXT * context)
{
  la_worker_forget_class (context);
  context->batch_has_rows = false;
  context->batch_range_count = 0;
  LSA_SET_NULL (&context->batch_run_last);
  context->tran_applied_tasks = 0;

  (void) db_abort_transaction ();
  __gv_loc_repl.ws_clear_all_repl_objs ();
  la_release_oversized_recdes (context);
  la_oos_pending_flush = false;
  la_oos_unpaired_count = 0;
  la_Flush_uncounted_inserts = 0;
  la_Flush_uncounted_updates = 0;
  la_Flush_uncounted_deletes = 0;
}

/*
 * la_coordinator_initialize_resources() - configure the coordinator before any worker exists
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *
 * Note:
 *   The task queue, the result queue, the in-flight list and the gate belong to the coordinator, the
 *   applier's main thread; workers only push results and pop tasks through pointers they are handed.
 *   Everything is sized by the commit-order capacity, so none of them can fill while the coordinator
 *   respects that limit.
 */
static int
la_coordinator_initialize_resources (void)
{
  LA_COORDINATOR_CONFIG config;

  la_Info.batch_max_tasks = la_worker_batch_max_tasks (la_Info.max_mem_size, la_Info.worker_count);
  la_Info.commit_order_capacity = LA_COMMIT_ORDER_CAPACITY (la_Info.worker_count, la_Info.batch_max_tasks);
  er_log_debug (ARG_FILE_LINE, "applier: %d workers, up to %d uncommitted tasks per worker, commit-order ring %d "
		"(ha_apply_max_mem_size %d MB)", la_Info.worker_count, la_Info.batch_max_tasks,
		la_Info.commit_order_capacity, la_Info.max_mem_size);
  la_Item_budget_bytes = (INT64) la_read_ahead_item_budget_bytes (la_Info.max_mem_size);
  /* the previous run in this process (util_cs connects again after a server error) freed all its items through
   * la_free_repl_item_memory; start from zero in a release build even if one was missed, so the run does not start
   * over the budget */
  assert (la_Item_charged_bytes.load (std::memory_order_relaxed) == 0);
  la_Item_charged_bytes.store (0, std::memory_order_relaxed);

  config.commit_order_capacity = la_Info.commit_order_capacity;
  config.worker_count = la_Info.worker_count;
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
  config.run_each_task_alone = false;
#else
  config.run_each_task_alone = true;
#endif
  config.restart_lsa = &la_Info.committed_lsa;
  config.before_dispatch = la_coordinator_before_dispatch;
  config.retire_entry = la_coordinator_retire_entry;
  config.store_progress = la_coordinator_store_progress;
  config.shutdown_requested = la_coordinator_shutdown_requested;
  config.discard_task = la_coordinator_discard_task;
  config.read_ahead_over_budget = la_coordinator_read_ahead_over_budget;
  config.context = NULL;

  return la_coordinator_initialize (&config);
}

/*
 * la_start_apply_workers() - start the worker threads and wait until each has started or failed to start
 *   return: NO_ERROR, ER_FAILED when a thread cannot be created, ER_HA_GENERIC_ERROR when no worker started, or
 *           ER_INTERRUPTED when the applier is told to stop while a worker is still starting
 *
 * Note:
 *   The coordinator's resources must already exist (la_coordinator_initialize_resources). A worker that cannot
 *   open its session or apply context steps out on its own (see log_applier_worker.cpp). No task has been
 *   submitted yet, and the coordinator is then limited to the workers that started: a task given to a worker
 *   that failed would never be taken and the frontier would stop behind it. Fewer workers only cost
 *   parallelism.
 */
static int
la_start_apply_workers (void)
{
  LA_WORKER_CONFIG config;
  int live_workers[LA_MAX_WORKER_COUNT];
  int live_worker_count = 0;
  int error;

  config.db_page_size = la_Info.act_log.db_iopagesize;
  config.recdes_pool_size = LA_MAX_UNFLUSHED_REPL_ITEMS;
  config.trace_level = prm_get_integer_value (PRM_ID_HA_WRITESET_TRACE_LEVEL);
  config.run_task = la_worker_run_task;
  config.commit_batch = la_worker_commit_batch;
  config.abort_batch = la_worker_abort_batch;
  config.request_shutdown = la_request_shutdown;
  config.shutdown_requested = la_worker_shutdown_requested;
  config.end_context = la_worker_end_context;
  config.idle = la_worker_stat_idle;
  config.task_class = la_worker_task_class;
  config.batch_max_msec = MAX (1, prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS));
  config.batch_max_tasks = la_Info.batch_max_tasks;

  error = la_worker_start (la_apply_Workers, la_Info.worker_count, &config);
  if (error != NO_ERROR)
    {
      return error;
    }

  error = la_worker_wait_started (la_apply_Workers, la_Info.worker_count, live_workers, &live_worker_count);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (live_worker_count < la_Info.worker_count)
    {
      char buffer[256];

      snprintf (buffer, sizeof (buffer), "%d of %d apply workers started; tasks go only to the started workers",
		live_worker_count, la_Info.worker_count);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
    }

  la_coordinator_set_live_workers (live_workers, live_worker_count);

  /* started with the workers, for the same reasons (see la_apply_log_file) */
  la_apply_info_thread_start ();

  return NO_ERROR;
}

/*
 * la_worker_end_context() - release what a worker kept for its tasks, before its connection is closed
 *   context(in/out): the worker's apply context
 *
 * Note: runs on the worker thread, so it frees that thread's pinned list and OOS cache too.
 */
static void
la_worker_end_context (LA_APPLY_WORKER_CONTEXT * context)
{
  la_free_pinned_page_buffers ();
  la_release_oos_thread_state ();
  la_return_items_flush ();
}

/*
 * la_request_shutdown() - stop the applier; handed to the workers so they can ask without seeing the flag
 *
 *   error(in): the error that stopped the worker; only the first one is kept
 */
static void
la_request_shutdown (int error)
{
  (void) ATOMIC_CAS_32 (&la_Worker_exit_error, NO_ERROR, error);
  la_applier_stop_by_worker = true;
  la_applier_need_shutdown = true;
}

static void
la_stop_apply_workers (void)
{
  /* stopped first: its connection must be closed before the main client's, like the workers' */
  la_apply_info_thread_stop ();

  /* a woken worker sees the shutdown flag through la_task_queue_pop_many or la_result_queue_push and leaves its loop */
  la_coordinator_signal_shutdown ();

  la_worker_join (la_apply_Workers, la_Info.worker_count);
}

/*
 * la_coordinator_commit_apply_info() - publish the coordinator's progress and store it in _db_ha_apply_info now
 *   return: NO_ERROR, or the commit error, or ER_NET_CANT_CONNECT_SERVER when the server is down
 *   final_store(in): the applier is stopping; store the statistics regardless of their interval, so the last
 *                    second of them is not lost
 *
 * Note:
 *   Runs on the coordinator, for the stores it must see done before it goes on (see la_Apply_info_values) and for the
 *   ones requested while the thread does not run. A row that was not stored is stored again at the next interval: by
 *   the thread, as the publish here is newer than what it stored, or by la_coordinator_store_requested_apply_info.
 */
static int
la_coordinator_commit_apply_info (bool final_store)
{
  bool stored;
  int error;

  la_Apply_info_store_attempt_ns = la_monotonic_now_ns ();
  la_apply_info_publish ();

  error = la_apply_info_store (final_store, &stored);
  la_Apply_info_store_requested = !stored && !la_Apply_info_thread_running;

  return error;
}

/*
 * la_apply_info_delete_markers() - delete one bounded batch of applied-transaction markers at or below a stored
 *                                  position, in a transaction of its own
 *   upto_lsa(in): committed_lsa of the apply info just stored and committed
 *
 * Note: runs inside the coordinator section of la_apply_info_store, after its commit. Delete at most one batch, then
 *       commit to release its locks; the remaining markers are covered by the stored position and ignored on
 *       restart. A failed delete or commit is aborted and leaves la_Marker_cleanup_pending set, so the next store
 *       tries again; it never moves the stored position back.
 */
static void
la_apply_info_delete_markers (const LOG_LSA * upto_lsa)
{
  int deleted;

  deleted = la_delete_applied_tx_markers (upto_lsa);
  if (deleted < 0)
    {
      (void) db_abort_transaction ();
      la_Marker_cleanup_pending = true;
      er_log_debug (ARG_FILE_LINE, "cannot delete applied-tx markers up to %lld|%d (error %d)\n",
		    LSA_AS_ARGS (upto_lsa), deleted);
      return;
    }

  if (db_commit_transaction () != NO_ERROR)
    {
      (void) db_abort_transaction ();
      la_Marker_cleanup_pending = true;
      return;
    }

  la_Marker_cleanup_pending = (deleted == LA_MAX_MARKER_DELETE_ROWS);
}

/*
 * la_apply_info_store() - store the latest published values in _db_ha_apply_info and commit
 *   return: NO_ERROR, or the commit error, or ER_NET_CANT_CONNECT_SERVER when the server is down
 *   final_store(in): store the statistics regardless of their interval
 *   stored(out): whether the row was stored; a failed update is reported and counted but returns NO_ERROR, a failed
 *                commit is reported and counted and returns its error
 *
 * Note:
 *   Runs on the apply info thread, or on the coordinator (la_coordinator_commit_apply_info). The values are taken
 *   inside the transaction section, so a store never writes values older than the ones a store before it wrote.
 *   The apply position is stored every time. In the same transaction the statistics rows are stored at most once
 *   per LA_STAT_STORE_INTERVAL_MSECS. After that transaction commits, one bounded delete of markers at or below
 *   committed_lsa runs in a transaction of its own, at most once per LA_MARKER_DELETE_INTERVAL_MSECS, or every time
 *   while a previous delete left markers behind or failed. The workers commit the replicated transactions
 *   themselves.
 *   The delete runs apart from the position: the server can roll back the delete with its whole transaction (a
 *   lock escalation with rollback_on_lock_escalation, ER_LK_UNILATERALLY_ABORTED), and a commit after it would
 *   commit an empty transaction while stored_required_lsa moves on, so la_remove_archive_logs would remove copied
 *   archives a restart still needs. A delete that fails only leaves the markers for the next store; the markers it
 *   would delete are at or below a position already stored.
 *   A failed update is counted and reported but does not stop the applier unless the server is down, as
 *   in the serial applier. A failed commit is too, and its error is returned for a caller that must not go on without
 *   the row (la_change_state); a store made at an interval ignores it and is tried again. The positions stay at
 *   their last stored values until the next store succeeds; a restart reads that range again and skips the commits
 *   marked as applied.
 *   The transaction runs in a coordinator section and always ends with a commit or an abort in it, so it holds no
 *   lock when it leaves the section (see la_sql_compile_mutex).
 */
static int
la_apply_info_store (bool final_store, bool * stored)
{
  LA_APPLY_INFO_VALUES values;
  int save_wait_msecs;
  int res;
  static UINT64 last_stat_store_ns = 0, last_marker_delete_ns = 0;
  UINT64 now_ns, updated_ns, stat_ns, committed_ns;
  bool do_stat_store, do_marker_delete;
  int commit_error = NO_ERROR;

  *stored = false;

  save_wait_msecs = la_coordinator_tran_begin ();

  pthread_mutex_lock (&la_Apply_info_mutex);
  values = la_Apply_info_values;
  /* added here, not when the values are published: a store tried again without a new publish counts its failures */
  values.fail_counter += la_Apply_info_store_failures;
  pthread_mutex_unlock (&la_Apply_info_mutex);

  /* the statistics and the marker delete cost a statement each; the stored position alone bounds what a restart
   * reads again, so they run less often than the position is saved */
  now_ns = la_monotonic_now_ns ();
  do_stat_store = (final_store || now_ns - last_stat_store_ns >= LA_STAT_STORE_INTERVAL_MSECS * 1000000ULL);
  do_marker_delete = (now_ns - last_marker_delete_ns >= LA_MARKER_DELETE_INTERVAL_MSECS * 1000000ULL
		      || la_Marker_cleanup_pending);

  res = la_update_ha_last_applied_info (&values);
  updated_ns = la_monotonic_now_ns ();
  if (res > 0)
    {
      if (do_stat_store)
	{
	  res = la_stat_store (&values.applier, la_update_query_execute_with_values);
	  last_stat_store_ns = now_ns;
	}
      else
	{
	  res = NO_ERROR;
	}
      stat_ns = la_monotonic_now_ns ();
      if (res == NO_ERROR)
	{
	  res = commit_error = db_commit_transaction ();
	  committed_ns = la_monotonic_now_ns ();
	  if (res == NO_ERROR)
	    {
	      /* a restart now starts from here; la_remove_archive_logs keeps the archives from it on */
	      pthread_mutex_lock (&la_Apply_info_mutex);
	      LSA_COPY (&la_Info.stored_required_lsa, &values.required_lsa);
	      pthread_mutex_unlock (&la_Apply_info_mutex);
	      *stored = true;

	      if (do_marker_delete)
		{
		  la_apply_info_delete_markers (&values.committed_lsa);
		  last_marker_delete_ns = now_ns;
		}

	      la_coordinator_tran_end (save_wait_msecs);

	      LA_WSET_TRACE (1, "store_apply_info committed_lsa=%lld|%d usec update=%llu stat=%llu commit=%llu "
			     "marker_delete=%llu\n", LSA_AS_ARGS (&values.committed_lsa),
			     (unsigned long long) (updated_ns - now_ns) / 1000,
			     (unsigned long long) (stat_ns - updated_ns) / 1000,
			     (unsigned long long) (committed_ns - stat_ns) / 1000,
			     (unsigned long long) (la_monotonic_now_ns () - committed_ns) / 1000);

	      return NO_ERROR;
	    }

	  if (do_stat_store)
	    {
	      /* the statistics are lost with the commit: the next store writes them again, whatever their interval */
	      la_stat_store_rolled_back (&values.applier);
	      last_stat_store_ns = 0;
	    }
	}
    }

  /* The apply info update (a lock wait may have timed out), the statistics or the commit failed. Abort also when the
   * update failed alone, or the transaction would leave the section holding its locks. The markers stay: a restart
   * reads that range again from the stored position and needs them to skip the commits already applied. */
  (void) db_abort_transaction ();
  la_coordinator_tran_end (save_wait_msecs);

  pthread_mutex_lock (&la_Apply_info_mutex);
  la_Apply_info_store_failures++;
  pthread_mutex_unlock (&la_Apply_info_mutex);
  er_log_debug (ARG_FILE_LINE, "log applied but cannot update last committed LSA (%lld|%d) (error %d)",
		LSA_AS_ARGS (&values.committed_lsa), res);

  if (ER_IS_SERVER_DOWN_ERROR (res))
    {
      return ER_NET_CANT_CONNECT_SERVER;
    }

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "failed to update _db_ha_apply_info");

  return commit_error;
}

/*
 * la_apply_info_collect() - copy from la_Info what the apply info row is to hold
 *   values(out): the values
 *
 * Note: runs on the coordinator, which owns la_Info. The stores that failed are added to fail_counter by the store.
 */
static void
la_apply_info_collect (LA_APPLY_INFO_VALUES * values)
{
  /* the stored position does not go back below the one read at startup */
  if (LSA_GE (&la_Info.committed_lsa, &la_Info.last_committed_lsa))
    {
      LSA_COPY (&values->committed_lsa, &la_Info.committed_lsa);
    }
  else
    {
      LSA_COPY (&values->committed_lsa, &la_Info.last_committed_lsa);
    }
  if (LSA_GE (&la_Info.committed_rep_lsa, &la_Info.last_committed_rep_lsa))
    {
      LSA_COPY (&values->committed_rep_lsa, &la_Info.committed_rep_lsa);
    }
  else
    {
      LSA_COPY (&values->committed_rep_lsa, &la_Info.last_committed_rep_lsa);
    }
  LSA_COPY (&values->append_lsa, &la_Info.append_lsa);
  LSA_COPY (&values->eof_lsa, &la_Info.eof_lsa);
  LSA_COPY (&values->final_lsa, &la_Info.final_lsa);
  LSA_COPY (&values->required_lsa, &la_Info.required_lsa);
  values->log_record_time = la_Info.log_record_time;
  values->log_commit_time = la_Info.log_commit_time;
  values->insert_counter = la_Info.insert_counter;
  values->update_counter = la_Info.update_counter;
  values->delete_counter = la_Info.delete_counter;
  values->schema_counter = la_Info.schema_counter;
  values->commit_counter = la_Info.commit_counter;
  values->fail_counter = la_Info.fail_counter;
  la_stat_describe_applier (&values->applier);
}

/*
 * la_apply_info_publish() - hand the coordinator's progress to the next store of the apply info
 */
static void
la_apply_info_publish (void)
{
  pthread_mutex_lock (&la_Apply_info_mutex);
  la_apply_info_collect (&la_Apply_info_values);
  la_Apply_info_publish_count++;
  pthread_mutex_unlock (&la_Apply_info_mutex);
}

/*
 * la_apply_info_thread_get_error() - the server error the apply info thread stopped on, or NO_ERROR
 */
static int
la_apply_info_thread_get_error (void)
{
  int error;

  pthread_mutex_lock (&la_Apply_info_mutex);
  error = la_Apply_info_thread_error;
  pthread_mutex_unlock (&la_Apply_info_mutex);

  return error;
}

/*
 * la_apply_info_thread_start() - start the thread that stores the apply info on a connection of its own
 *
 * Note:
 *   Called once the workers have started. When the thread cannot run (no sub-client connections in this build,
 *   or its connection does not open), the coordinator stores the apply info by itself, in its main loop.
 */
static void
la_apply_info_thread_start (void)
{
#if defined(CS_MODE) && defined(MULTI_CONN_TO_A_SERVER)
  la_apply_info_thread_state state;

  assert (!la_Apply_info_thread_running);

  if (!la_Apply_info_cond_monotonic)
    {
      /* nothing waits on it yet: the thread is not running */
      (void) pthread_cond_destroy (&la_Apply_info_cond);
      la_cond_init_monotonic (&la_Apply_info_cond);
      la_Apply_info_cond_monotonic = true;
    }

  la_apply_info_publish ();

  pthread_mutex_lock (&la_Apply_info_mutex);
  la_Apply_info_thread_stop = false;
  la_Apply_info_thread_error = NO_ERROR;
  la_Apply_info_thread_state = LA_APPLY_INFO_THREAD_STARTING;
  pthread_mutex_unlock (&la_Apply_info_mutex);

  if (pthread_create (&la_Apply_info_thread, NULL, la_apply_info_thread_main, NULL) != 0)
    {
      la_Apply_info_thread_state = LA_APPLY_INFO_THREAD_NONE;
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "cannot create the apply info thread; the coordinator stores the apply info");
      return;
    }

  pthread_mutex_lock (&la_Apply_info_mutex);
  while (la_Apply_info_thread_state == LA_APPLY_INFO_THREAD_STARTING)
    {
      pthread_cond_wait (&la_Apply_info_cond, &la_Apply_info_mutex);
    }
  state = la_Apply_info_thread_state;
  pthread_mutex_unlock (&la_Apply_info_mutex);

  if (state != LA_APPLY_INFO_THREAD_RUNNING)
    {
      pthread_join (la_Apply_info_thread, NULL);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "the apply info thread cannot connect; the coordinator stores the apply info");
      return;
    }

  la_Apply_info_thread_running = true;
#endif /* CS_MODE && MULTI_CONN_TO_A_SERVER */
}

/*
 * la_apply_info_thread_stop() - stop the apply info thread and wait for it; the coordinator stores from now on
 *
 * Note: a store in progress ends first. Safe to call when the thread is not running.
 */
static void
la_apply_info_thread_stop (void)
{
  if (!la_Apply_info_thread_running)
    {
      return;
    }

  pthread_mutex_lock (&la_Apply_info_mutex);
  la_Apply_info_thread_stop = true;
  pthread_cond_broadcast (&la_Apply_info_cond);
  pthread_mutex_unlock (&la_Apply_info_mutex);

  pthread_join (la_Apply_info_thread, NULL);
  la_Apply_info_thread_running = false;
  la_Apply_info_thread_state = LA_APPLY_INFO_THREAD_NONE;
}

/*
 * la_apply_info_thread_main() - thread body: store the published apply info once per interval when it changed
 *   arg(in): unused
 *
 * Note:
 *   The thread opens its own client connection as a worker does (la_worker_start_session); the main client must
 *   not run statements from two threads. A failed store is retried at the next interval even when nothing new is
 *   published, so the last progress is stored also after the applier has gone idle. Only when the server goes down
 *   the thread leaves the error for the coordinator (la_apply_info_thread_get_error) and ends.
 */
static void *
la_apply_info_thread_main (void *arg)
{
  LA_WORKER_SESSION session;
  UINT64 stored_count = 0;
  UINT64 count;
  int interval_msecs = MAX (1, prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS));
  struct timespec wakeup;
  bool stored;
  int error;

  (void) arg;

  /* the sub-client index only names the connection; the workers use 0 .. worker_count - 1 */
  error = la_worker_start_session (&session, la_Info.worker_count);

  pthread_mutex_lock (&la_Apply_info_mutex);
  la_Apply_info_thread_state = (error == NO_ERROR) ? LA_APPLY_INFO_THREAD_RUNNING : LA_APPLY_INFO_THREAD_FAILED;
  pthread_cond_broadcast (&la_Apply_info_cond);

  while (error == NO_ERROR && !la_Apply_info_thread_stop)
    {
      la_monotonic_deadline ((UINT64) interval_msecs * 1000000ULL, &wakeup);
      while (!la_Apply_info_thread_stop
	     && pthread_cond_timedwait (&la_Apply_info_cond, &la_Apply_info_mutex, &wakeup) != ETIMEDOUT)
	{
	  ;
	}
      if (la_Apply_info_thread_stop)
	{
	  break;
	}

      if (la_Apply_info_publish_count == stored_count && !la_Marker_cleanup_pending)
	{
	  continue;
	}
      count = la_Apply_info_publish_count;
      pthread_mutex_unlock (&la_Apply_info_mutex);

      error = la_apply_info_store (false, &stored);
      if (!ER_IS_SERVER_DOWN_ERROR (error))
	{
	  /* a failed commit was aborted and counted; stored_count stays behind, so the next interval stores again */
	  error = NO_ERROR;
	}

      pthread_mutex_lock (&la_Apply_info_mutex);
      if (stored)
	{
	  /* a later publish may already be stored too; storing it once more costs nothing wrong */
	  stored_count = count;
	}
      if (error != NO_ERROR)
	{
	  la_Apply_info_thread_error = error;
	}
    }
  pthread_mutex_unlock (&la_Apply_info_mutex);

  la_worker_end_session (&session);

  return NULL;
}

/*
 * la_stat_describe_applier() - what the statistics rows show about this applier now
 *   applier(out): filled from la_Info
 */
static void
la_stat_describe_applier (LA_STAT_APPLIER * applier)
{
  applier->db_name = la_Info.act_log.log_hdr->prefix_name;
  applier->copied_log_path = la_Info.log_path;
  applier->start_time = la_Info.start_time;
  applier->worker_count = la_Info.worker_count;
  applier->apply_state = (la_Info.done_deferred ? "holding done"
			  : css_ha_applier_state_string ((HA_LOG_APPLIER_STATE) la_Info.apply_state));
  applier->done_hold_since = (la_Info.done_deferred ? la_Info.done_deferred_since : 0);
  applier->pending_count = la_pending_get_count ();
  applier->pending_max_count = la_pending_get_max_count ();
  applier->inflight_count = la_inflight_get_count ();
  applier->task_queue_max_count = la_task_queue_get_max_count ();
}

static void
la_init_ha_apply_info (LA_HA_APPLY_INFO * ha_apply_info)
{
  memset ((void *) ha_apply_info, 0, sizeof (LA_HA_APPLY_INFO));

  LSA_SET_NULL (&ha_apply_info->committed_lsa);
  LSA_SET_NULL (&ha_apply_info->committed_rep_lsa);
  LSA_SET_NULL (&ha_apply_info->append_lsa);
  LSA_SET_NULL (&ha_apply_info->eof_lsa);
  LSA_SET_NULL (&ha_apply_info->final_lsa);
  LSA_SET_NULL (&ha_apply_info->required_lsa);

  return;
}

/*
 * la_log_phypageid() - get the physical page id from the logical pageid
 *   return: physical page id
 *   logical_pageid : logical page id
 *
 * Note:
 *   active log      0, 1, 2, .... 4999   (total 5,000 pages)
 *   archive log0
 */
static LOG_PHY_PAGEID
la_log_phypageid (LOG_PAGEID logical_pageid)
{
  LOG_PHY_PAGEID phy_pageid;
  if (logical_pageid == LOGPB_HEADER_PAGE_ID)
    {
      phy_pageid = 0;
    }
  else
    {
      LOG_PAGEID tmp_pageid;

      tmp_pageid = logical_pageid - la_Info.act_log.log_hdr->fpageid;
      if (tmp_pageid >= la_Info.act_log.log_hdr->npages)
	{
	  tmp_pageid %= la_Info.act_log.log_hdr->npages;
	}
      else if (tmp_pageid < 0)
	{
	  tmp_pageid = la_Info.act_log.log_hdr->npages - ((-tmp_pageid) % la_Info.act_log.log_hdr->npages);
	}
      tmp_pageid++;
      if (tmp_pageid > la_Info.act_log.log_hdr->npages)
	{
	  tmp_pageid %= la_Info.act_log.log_hdr->npages;
	}

      assert (tmp_pageid <= PAGEID_MAX);
      phy_pageid = (LOG_PHY_PAGEID) tmp_pageid;
    }

  return phy_pageid;
}


/*
 * la_log_io_read() - read a page from the disk
 *   return: error code
 *     vname(in): the volume name of the target file
 *     vdes(in): the volume descriptor of the target file
 *     io_pgptr(out): start pointer to be read
 *     pageid(in): page id to read
 *     pagesize(in): page size to wrea
 *
 * Note:
 *     reads a predefined size of page from the disk
 */
static int
la_log_io_read (char *vname, int vdes, void *io_pgptr, LOG_PHY_PAGEID pageid, int pagesize)
{
  return la_log_io_read_with_max_retries (vname, vdes, io_pgptr, pageid, pagesize, -1);
}

/*
 * la_log_io_read_with_max_retries() - read a page from the disk with max retries
 *   return: error code
 *     vname(in): the volume name of the target file
 *     vdes(in): the volume descriptor of the target file
 *     io_pgptr(out): start pointer to be read
 *     pageid(in): page id to read
 *     pagesize(in): page size to wrea
 *     retries(in): read retry count
 *
 * Note:
 *     reads a predefined size of page from the disk
 */
static int
la_log_io_read_with_max_retries (char *vname, int vdes, void *io_pgptr, LOG_PHY_PAGEID pageid, int pagesize,
				 int retries)
{
  int nbytes;
  int remain_bytes = pagesize;
  off64_t offset = ((off64_t) pagesize) * ((off64_t) pageid);
  char *current_ptr = (char *) io_pgptr;

#if defined (WINDOWS)
  if (lseek64 (vdes, offset, SEEK_SET) == -1)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, pageid, vname);
      return ER_FAILED;
    }
#endif /* WINDOWS */

  while (remain_bytes > 0 && retries != 0)
    {
      retries = (retries > 0) ? retries - 1 : retries;

      /* Read the desired page. The coordinator and the apply workers share this descriptor, and an
       * lseek followed by read lets another thread's seek move the offset in between; pread keeps the
       * offset local to the call. */
#if defined (WINDOWS)
      nbytes = read (vdes, current_ptr, remain_bytes);
#else
      nbytes = (int) pread64 (vdes, current_ptr, remain_bytes, offset);
#endif

      if (nbytes == 0)
	{
	  /*
	   * This is an end of file.
	   * We are trying to read beyond the allocated disk space
	   */
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_PB_BAD_PAGEID, 2, pageid, vname);
	  /* TODO: wait until exist? */
	  usleep (100 * 1000);
	  continue;
	}
      else if (nbytes < 0)
	{
	  if (errno == EINTR)
	    {
	      continue;
	    }
	  else
	    {
	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, pageid, vname);
	      return ER_FAILED;
	    }
	}

      remain_bytes -= nbytes;
      current_ptr += nbytes;
      offset += nbytes;
    }

  if (remain_bytes > 0)
    {
      if (retries <= 0 && er_errid () == ER_PB_BAD_PAGEID)
	{
	  return ER_PB_BAD_PAGEID;
	}
      else
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, pageid, vname);
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}

/*
 * la_get_range_of_archive() -
 *   return: NO_ERROR or error code
 *   arv_log_num(in): archive log number
 *   fpageid(out): logical pageid at physical location 1 in archive log
 *   npages(out): number of pages in the archive log
 */
static int
la_get_range_of_archive (int arv_log_num, LOG_PAGEID * fpageid, DKNPAGES * npages)
{
  int error = NO_ERROR;
  LOG_ARV_HEADER *log_hdr = NULL;
  int arv_log_vdes = NULL_VOLDES;
  char arv_log_path[PATH_MAX];

  static LOG_PAGE *hdr_page = NULL;

  if (hdr_page == NULL)
    {
      hdr_page = (LOG_PAGE *) malloc (la_Info.act_log.db_logpagesize);
      if (hdr_page == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, la_Info.act_log.db_logpagesize);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  /* make archive_name */
  fileio_make_log_archive_name (arv_log_path, la_Info.log_path, la_Info.act_log.log_hdr->prefix_name, arv_log_num);

log_reopen:
  /* open the archive file */
  arv_log_vdes = fileio_open (arv_log_path, O_RDONLY, 0);
  if (arv_log_vdes == NULL_VOLDES)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_MOUNT_FAIL, 1, arv_log_path);
      return ER_LOG_MOUNT_FAIL;
    }

  error = la_log_io_read_with_max_retries (arv_log_path, arv_log_vdes, hdr_page, 0, la_Info.act_log.db_logpagesize, 10);
  if (error != NO_ERROR)
    {
      fileio_close (arv_log_vdes);

      if (error == ER_PB_BAD_PAGEID)
	{
	  goto log_reopen;
	}
      else
	{
	  er_log_debug (ARG_FILE_LINE, "cannot get header from archive %s.", arv_log_path);
	  return ER_LOG_READ;
	}
    }

  log_hdr = (LOG_ARV_HEADER *) hdr_page->area;
  *fpageid = log_hdr->fpageid;
  *npages = log_hdr->npages;

  fileio_close (arv_log_vdes);

  return NO_ERROR;
}

/*
 * la_find_archive_num() - get archive number with page ID
 *   return: error code
 *   arv_log_num(in/out): archive log number
 *   pageid(in): requested pageid
 */
static int
la_find_archive_num (int *arv_log_num, LOG_PAGEID pageid)
{
  int error = NO_ERROR;
  int guess_num = 0;
  LOG_ARV_HEADER *log_hdr = NULL;
  LOG_PAGEID fpageid;
  DKNPAGES npages;
  char arv_log_path[PATH_MAX];
  int left;
  int right;

  if (*arv_log_num == -1)
    {
      /* guess */
      guess_num = pageid / la_Info.act_log.log_hdr->npages;
      if (guess_num >= la_Info.act_log.log_hdr->nxarv_num)
	{
	  fileio_make_log_archive_name (arv_log_path, la_Info.log_path, la_Info.act_log.log_hdr->prefix_name,
					guess_num);
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LOG_MOUNT_FAIL, 1, arv_log_path);
	  guess_num = la_Info.act_log.log_hdr->nxarv_num - 1;
	}
    }
  else
    {
      /* do not guess, just check */
      guess_num = *arv_log_num;
    }

  left = MAX (0, la_Info.last_deleted_archive_num + 1);
  right = la_Info.act_log.log_hdr->nxarv_num - 1;

  guess_num = MAX (guess_num, left);
  do
    {
      if (la_Info.arv_log.log_vdes != NULL_VOLDES && la_Info.arv_log.log_hdr != NULL
	  && guess_num == la_Info.arv_log.log_hdr->arv_num)
	{
	  log_hdr = la_Info.arv_log.log_hdr;
	  fpageid = log_hdr->fpageid;
	  npages = log_hdr->npages;
	}
      else
	{
	  error = la_get_range_of_archive (guess_num, &fpageid, &npages);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}

      if (pageid >= fpageid && pageid < fpageid + npages)
	{
	  *arv_log_num = guess_num;
	  return NO_ERROR;
	}
      else if (pageid < fpageid)
	{
	  right = guess_num - 1;
	  guess_num = CEIL_PTVDIV ((left + right), 2);
	}
      else if (pageid >= fpageid + npages)
	{
	  left = guess_num + 1;
	  guess_num = CEIL_PTVDIV ((left + right), 2);
	}
    }
  while (guess_num >= 0 && guess_num < la_Info.act_log.log_hdr->nxarv_num && left <= right);

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_NOTIN_ARCHIVE, 1, pageid);
  return ER_LOG_NOTIN_ARCHIVE;
}

/*
 * la_log_fetch_from_archive() - read the log page from archive
 *   return: error code
 *   pageid: requested pageid
 *   data: fetched data
 */
static int
la_log_fetch_from_archive (LOG_PAGEID pageid, char *data)
{
  int error = NO_ERROR;
  int arv_log_num;
  bool need_guess = true;
  LOG_ARV_HEADER *log_hdr = NULL;
  LOG_PAGEID fpageid;
  int npages;

  if (la_Info.arv_log.log_vdes != NULL_VOLDES && la_Info.arv_log.log_hdr != NULL)
    {
      log_hdr = la_Info.arv_log.log_hdr;
      fpageid = log_hdr->fpageid;
      npages = log_hdr->npages;

      if (pageid >= fpageid && pageid < fpageid + npages)
	{
	  need_guess = false;
	}
    }

  if (need_guess)
    {
      arv_log_num = -1;
      error = la_find_archive_num (&arv_log_num, pageid);
      if (error < 0)
	{
	  er_log_debug (ARG_FILE_LINE, "cannot find archive log for %lld page.", (long long int) pageid);
	  return error;
	}
      if (la_Info.arv_log.arv_num != arv_log_num)
	{
	  if (la_Info.arv_log.log_vdes > 0)
	    {
	      fileio_close (la_Info.arv_log.log_vdes);
	      la_Info.arv_log.log_vdes = NULL_VOLDES;
	    }
	  la_Info.arv_log.arv_num = arv_log_num;
	}
    }

log_reopen:
  if (la_Info.arv_log.log_vdes == NULL_VOLDES)
    {
      /* make archive_name */
      fileio_make_log_archive_name (la_Info.arv_log.path, la_Info.log_path, la_Info.act_log.log_hdr->prefix_name,
				    la_Info.arv_log.arv_num);

      error = check_reinit_copylog ();
      if (error != NO_ERROR)
	{
	  la_applier_need_shutdown = true;
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_MOUNT_FAIL, 1, la_Info.arv_log.path);

	  return ER_LOG_MOUNT_FAIL;
	}

      /* open the archive file */
      la_Info.arv_log.log_vdes = fileio_open (la_Info.arv_log.path, O_RDONLY, 0);
      if (la_Info.arv_log.log_vdes == NULL_VOLDES)
	{
	  er_log_debug (ARG_FILE_LINE, "cannot open %s archive for %lld page.", la_Info.arv_log.path,
			(long long int) pageid);
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_MOUNT_FAIL, 1, la_Info.arv_log.path);
	  return ER_LOG_MOUNT_FAIL;
	}
#if defined (LA_VERBOSE_DEBUG)
      else
	{
	  er_log_debug (ARG_FILE_LINE, "archive (%s) has been opened for %lld page", la_Info.arv_log.path,
			(long long int) pageid);
	}
#endif
    }

  /* If this is the frist time to read archive log, read the header info of the target archive */
  if (la_Info.arv_log.hdr_page == NULL)
    {
      la_Info.arv_log.hdr_page = (LOG_PAGE *) malloc (la_Info.act_log.db_logpagesize);
      if (la_Info.arv_log.hdr_page == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, la_Info.act_log.db_logpagesize);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  if (la_Info.arv_log.log_hdr == NULL
      || strncmp (la_Info.arv_log.log_hdr->magic, CUBRID_MAGIC_LOG_ARCHIVE, CUBRID_MAGIC_MAX_LENGTH) != 0
      || la_Info.arv_log.log_hdr->arv_num != la_Info.arv_log.arv_num)
    {
      error =
	la_log_io_read_with_max_retries (la_Info.arv_log.path, la_Info.arv_log.log_vdes, la_Info.arv_log.hdr_page, 0,
					 la_Info.act_log.db_logpagesize, 10);
      if (error != NO_ERROR)
	{
	  if (error == ER_PB_BAD_PAGEID)
	    {
	      fileio_close (la_Info.arv_log.log_vdes);
	      la_Info.arv_log.log_vdes = NULL_VOLDES;
	      goto log_reopen;
	    }
	  else
	    {
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LOG_READ, 3, pageid, 0, la_Info.arv_log.path);
	      return ER_LOG_READ;

	    }
	}

      la_Info.arv_log.log_hdr = (LOG_ARV_HEADER *) la_Info.arv_log.hdr_page->area;
    }


  error =
    la_log_io_read_with_max_retries (la_Info.arv_log.path, la_Info.arv_log.log_vdes, data,
				     (pageid - la_Info.arv_log.log_hdr->fpageid + 1), la_Info.act_log.db_logpagesize,
				     10);

  if (error != NO_ERROR)
    {
      if (error == ER_PB_BAD_PAGEID)
	{
	  fileio_close (la_Info.arv_log.log_vdes);
	  la_Info.arv_log.log_vdes = NULL_VOLDES;
	  goto log_reopen;
	}
      else
	{
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LOG_READ, 3, pageid,
		  pageid - la_Info.arv_log.log_hdr->fpageid + 1, la_Info.arv_log.path);

	  return ER_LOG_READ;
	}
    }

#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
  if (LOG_IS_PAGE_TDE_ENCRYPTED ((LOG_PAGE *) data))
    {
      error = tde_decrypt_log_page ((LOG_PAGE *) data, logwr_get_tde_algorithm ((LOG_PAGE *) data), (LOG_PAGE *) data);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error;
	}
    }
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */

  return error;
}

static int
la_log_fetch (LOG_PAGEID pageid, LA_CACHE_BUFFER * cache_buffer)
{
  int error = NO_ERROR;
  LOG_PHY_PAGEID phy_pageid = NULL_PAGEID;
  int retry = 5;

  assert (cache_buffer);

  /* get the physical page id */
  phy_pageid = la_log_phypageid (pageid);

  if (la_Info.act_log.log_hdr->append_lsa.load ().pageid < pageid)
    {
      /* check it again */
      error = la_fetch_log_hdr (&la_Info.act_log);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* check it again */
      if (la_Info.act_log.log_hdr->append_lsa.load ().pageid < pageid)
	{
	  return ER_LOG_NOTIN_ARCHIVE;
	}
    }

  do
    {
      /* TODO: refactor read the target page */
      if (LA_LOG_IS_IN_ARCHIVE (pageid))
	{
	  /* read from the archive log file */
	  error = la_log_fetch_from_archive (pageid, (char *) &cache_buffer->logpage);
	  if (error != NO_ERROR)
	    {
	      la_applier_need_shutdown = true;
	      return error;
	    }
	  cache_buffer->in_archive = true;
	}
      else
	{
	  /* read from the active log file */
	  error =
	    la_log_io_read (la_Info.act_log.path, la_Info.act_log.log_vdes, &cache_buffer->logpage, phy_pageid,
			    la_Info.act_log.db_logpagesize);
	  if (error != NO_ERROR)
	    {
	      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LOG_READ, 3, pageid, phy_pageid, la_Info.act_log.path);
	      return ER_LOG_READ;
	    }
#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
	  if (LOG_IS_PAGE_TDE_ENCRYPTED (&cache_buffer->logpage))
	    {
	      error =
		tde_decrypt_log_page (&cache_buffer->logpage, logwr_get_tde_algorithm (&cache_buffer->logpage),
				      &cache_buffer->logpage);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	    }
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */
	  cache_buffer->in_archive = false;
	}

      /* check the fetched page is not the target page ? */
      if (cache_buffer->logpage.hdr.logical_pageid == pageid)
	{
	  break;
	}

      /* if the master generates the log archive, re-fetch the log header, try again */
      usleep (100 * 1000);
      error = la_fetch_log_hdr (&la_Info.act_log);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  while (error == NO_ERROR && --retry > 0);

  if (retry <= 0 || la_Info.act_log.log_hdr->append_lsa.load ().pageid < pageid)
    {
#if defined (LA_VERBOSE_DEBUG)
      /* it will nagging you */
      er_log_debug (ARG_FILE_LINE, "log pageid %d is not exist", pageid);
#endif
      return ER_LOG_NOTIN_ARCHIVE;
    }

  /* now here, we got log page : */
  cache_buffer->pageid = pageid;
  cache_buffer->phy_pageid = phy_pageid;

  return error;

}

/*
 * la_expand_cache_log_buffer() - expand cache log buffer
 *   return: NO_ERROR or ER_FAILED
 *   cache_pb : cache page buffer pointer
 *   slb_cnt : the # of cache log buffers per cache page buffer
 *   slb_size : size of CACHE_LOG_BUFFER
 *
 * Note:
 *         : Expand the cache log buffer pool with the given number of buffers.
 *         : If a zero or a negative value is given, the function expands
 *           the cache buffer pool with a default porcentage of the currently
 *           size.
 */
static int
la_expand_cache_log_buffer (LA_CACHE_PB * cache_pb, int slb_cnt, int slb_size)
{
  int error = NO_ERROR;
  int i, size, bufid, total_buffers;
  LA_CACHE_BUFFER_AREA *area = NULL;
  LA_CACHE_BUFFER **slb_log_buffer;

  assert (slb_cnt > 0);
  assert (slb_size > 0);

  size = ((slb_cnt * slb_size) + DB_SIZEOF (LA_CACHE_BUFFER_AREA));
  area = (LA_CACHE_BUFFER_AREA *) malloc (size);
  if (area == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto error_rtn;
    }
  memset (area, 0, size);

  total_buffers = cache_pb->num_buffers + slb_cnt;
  slb_log_buffer = (LA_CACHE_BUFFER **) realloc (cache_pb->log_buffer, total_buffers * DB_SIZEOF (LA_CACHE_BUFFER *));
  if (slb_log_buffer == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      total_buffers * DB_SIZEOF (LA_CACHE_BUFFER *));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto error_rtn;
    }

  area->buffer_area = ((LA_CACHE_BUFFER *) ((char *) area + DB_SIZEOF (LA_CACHE_BUFFER_AREA)));
  area->next = cache_pb->buffer_area;
  for (i = 0, bufid = cache_pb->num_buffers; i < slb_cnt; i++, bufid++)
    {
      slb_log_buffer[bufid] = (LA_CACHE_BUFFER *) ((char *) area->buffer_area + slb_size * i);
    }

  cache_pb->log_buffer = slb_log_buffer;
  cache_pb->buffer_area = area;
  cache_pb->num_buffers = total_buffers;

  er_log_debug (ARG_FILE_LINE, "page buffer cache is expanded. (size=%d).", cache_pb->num_buffers);

  return error;

error_rtn:
  if (area)
    {
      free_and_init (area);
    }

  return error;
}

/*
 * la_cache_buffer_replace() - take a free cache buffer and read the page into it
 *   return: the buffer, or NULL
 *   error_out(out): set only when the cache could not grow; a NULL return without it means the page is not
 *                   readable yet and the caller may wait for it
 */
static LA_CACHE_BUFFER *
la_cache_buffer_replace (LA_CACHE_PB * cache_pb, LOG_PAGEID pageid, int *error_out, int io_pagesize, int buffer_size)
{
  int error = NO_ERROR;
  LA_CACHE_BUFFER *cache_buffer = NULL;
  int i, num_recently_free, found = -1;
  static unsigned int last = 0;

  while (found < 0)
    {
      num_recently_free = 0;

      for (i = 0; i < cache_pb->num_buffers; i++)
	{
	  last = ((last + 1) % cache_pb->num_buffers);
	  cache_buffer = cache_pb->log_buffer[last];
	  if (cache_buffer->fix_count == 0)
	    {
	      if (cache_buffer->recently_free == true)
		{
		  cache_buffer->recently_free = false;
		  num_recently_free++;
		}
	      else
		{
		  found = last;
		  break;
		}
	    }
	}

      if (found >= 0)
	{
	  if (cache_buffer->pageid != 0)
	    {
	      (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);
	    }

	  cache_buffer->fix_count = 0;

	  error = la_log_fetch (pageid, cache_buffer);
	  if (error != NO_ERROR)
	    {
	      cache_buffer->pageid = 0;
	      return NULL;
	    }

	  return cache_buffer;
	}

      if (num_recently_free > 0)
	{
	  continue;
	}

      error = la_expand_cache_log_buffer (cache_pb, buffer_size, SIZEOF_LA_CACHE_LOG_BUFFER (io_pagesize));
      if (error != NO_ERROR)
	{
	  /* every buffer is fixed and no more memory: waiting would not free one */
	  *error_out = error;
	  return NULL;
	}
    }

  return NULL;
}

/*
 * la_pin_page_buffer() - add a fix the calling thread took to its pinned list
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY; failure leaves the list unchanged
 *   cache_buffer(in): the fixed buffer
 *   pageid(in): the page id it was fixed for
 *
 * Note:
 *   A full list doubles. Growing past LA_MIN_PINNED_PAGE_BUFFERS is written to the error log: a unit of work
 *   holds that many fixes, a record spanning that many log pages or fixes not released where they should be. If
 *   the list cannot grow, the caller must roll back the unrecorded fix before returning an error.
 */
static int
la_pin_page_buffer (LA_CACHE_BUFFER * cache_buffer, LOG_PAGEID pageid)
{
  if (la_Pinned_page_buffer_count == la_Pinned_page_buffer_capacity)
    {
      size_t new_capacity = (la_Pinned_page_buffer_capacity == 0) ? LA_MIN_PINNED_PAGE_BUFFERS
	: (size_t) la_Pinned_page_buffer_capacity * 2;
      LA_PINNED_PAGE_BUFFER *new_list;

      if (new_capacity > INT_MAX || new_capacity > SIZE_MAX / sizeof (LA_PINNED_PAGE_BUFFER))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, SIZE_MAX);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      new_list =
	(LA_PINNED_PAGE_BUFFER *) realloc (la_Pinned_page_buffers, sizeof (LA_PINNED_PAGE_BUFFER) * new_capacity);
      if (new_list == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  sizeof (LA_PINNED_PAGE_BUFFER) * new_capacity);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      la_Pinned_page_buffers = new_list;
      la_Pinned_page_buffer_capacity = (int) new_capacity;
      if (new_capacity > LA_MIN_PINNED_PAGE_BUFFERS)
	{
	  _er_log_debug (ARG_FILE_LINE, "la_pin_page_buffer: pinned list grown to %d entries, page %lld\n",
			 la_Pinned_page_buffer_capacity, (long long) pageid);
	}
    }

  la_Pinned_page_buffers[la_Pinned_page_buffer_count].buffer = cache_buffer;
  la_Pinned_page_buffers[la_Pinned_page_buffer_count].pageid = pageid;
  la_Pinned_page_buffer_count++;

  return NO_ERROR;
}

/*
 * la_free_pinned_page_buffers() - free the calling thread's pinned list when the thread is done with the cache
 */
static void
la_free_pinned_page_buffers (void)
{
  if (la_Pinned_page_buffers != NULL)
    {
      free_and_init (la_Pinned_page_buffers);
    }
  la_Pinned_page_buffer_count = 0;
  la_Pinned_page_buffer_capacity = 0;
}

/* error is NO_ERROR for a page not yet available; pin-list failures must not be retried as missing pages. */
static LA_CACHE_BUFFER *
la_get_page_buffer (LOG_PAGEID pageid, int *error)
{
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  LA_CACHE_BUFFER *cache_buffer = NULL;

  assert (error != NULL);
  *error = NO_ERROR;
  pthread_mutex_lock (&cache_pb->mutex);

  /* find the target page in the cache buffer */
  cache_buffer = (LA_CACHE_BUFFER *) mht_get (cache_pb->hash_table, (void *) &pageid);

  if (cache_buffer == NULL)
    {
      cache_buffer =
	la_cache_buffer_replace (cache_pb, pageid, error, la_Info.act_log.db_logpagesize, la_Info.cache_buffer_size);

      if (cache_buffer == NULL || cache_buffer->logpage.hdr.logical_pageid != pageid)
	{
	  pthread_mutex_unlock (&cache_pb->mutex);
	  return NULL;
	}

      (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);

      if (mht_put (cache_pb->hash_table, &cache_buffer->pageid, cache_buffer) == NULL)
	{
	  pthread_mutex_unlock (&cache_pb->mutex);
	  /* out of memory: retrying the same page would fail again */
	  *error = (er_errid () != NO_ERROR) ? er_errid () : ER_OUT_OF_VIRTUAL_MEMORY;
	  if (er_errid () == NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LA_CACHE_BUFFER *));
	    }
	  return NULL;
	}
    }
  else
    {
      if (cache_buffer->logpage.hdr.logical_pageid != pageid)
	{
	  (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);
	  pthread_mutex_unlock (&cache_pb->mutex);
	  return NULL;
	}
    }

  cache_buffer->fix_count++;
  pthread_mutex_unlock (&cache_pb->mutex);

  *error = la_pin_page_buffer (cache_buffer, pageid);
  if (*error != NO_ERROR)
    {
      pthread_mutex_lock (&cache_pb->mutex);
      la_unfix_page_buffer (cache_buffer);
      pthread_mutex_unlock (&cache_pb->mutex);
      return NULL;
    }

  return cache_buffer;
}

static LOG_PAGE *
la_get_page (LOG_PAGEID pageid)
{
  LA_CACHE_BUFFER *cache_buffer = NULL;
  int error = NO_ERROR;

  assert (pageid != NULL_PAGEID);
  if (pageid == NULL_PAGEID)
    {
      return NULL;
    }

  /* Retry only a page not yet available. An archive that cannot be read requests the applier shutdown
   * (la_log_fetch), and so does a signal: a worker waiting here would never end, and the coordinator joins it. */
  do
    {
      cache_buffer = la_get_page_buffer (pageid, &error);
    }
  while (cache_buffer == NULL && error == NO_ERROR && !la_applier_need_shutdown);

  if (cache_buffer == NULL)
    {
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		  "a log page was not read because the applier is shutting down");
	}
      return NULL;
    }

  return &cache_buffer->logpage;
}

/*
 * la_unfix_page_buffer() - drop one fix of a buffer; the caller holds the cache mutex
 *   return: none
 *   cache_buffer(in): buffer to unfix
 */
static void
la_unfix_page_buffer (LA_CACHE_BUFFER * cache_buffer)
{
  assert (cache_buffer != NULL);
  assert (cache_buffer->fix_count > 0);

  if (cache_buffer->fix_count > 0)
    {
      cache_buffer->fix_count--;
    }
  cache_buffer->recently_free = true;
}

/*
 * la_unpin_page_buffer() - take one entry off the calling thread's pinned list
 *   return: the buffer of the removed entry, or NULL if no entry matched
 *   cache_buffer(in): buffer to match, or NULL to match by pageid
 *   pageid(in): page id the buffer was fixed for; used when cache_buffer is NULL
 *
 * Note:
 *   Each fix the thread takes adds an entry for the buffer and its page id to that list. The list is searched
 *   from its end and the first matching entry is taken off; the last entry moves into its place.
 */
static LA_CACHE_BUFFER *
la_unpin_page_buffer (const LA_CACHE_BUFFER * cache_buffer, LOG_PAGEID pageid)
{
  LA_CACHE_BUFFER *found;
  int i;

  for (i = la_Pinned_page_buffer_count - 1; i >= 0; i--)
    {
      const LA_PINNED_PAGE_BUFFER *entry = &la_Pinned_page_buffers[i];
      bool match = (cache_buffer != NULL) ? (entry->buffer == cache_buffer) : (entry->pageid == pageid);

      if (match)
	{
	  found = la_Pinned_page_buffers[i].buffer;
	  la_Pinned_page_buffer_count--;
	  la_Pinned_page_buffers[i] = la_Pinned_page_buffers[la_Pinned_page_buffer_count];

	  return found;
	}
    }

  return NULL;
}

/*
 * la_release_page_buffer() - release one fix the calling thread took on a page
 *   return: none
 *   pageid(in): the page id passed to la_get_page_buffer
 *
 * Note:
 *   The buffer comes from the thread's own pinned list, not from the hash table: the hash entry may
 *   be gone, or point at a newer copy of the page, after another thread invalidated the buffer.
 */
static void
la_release_page_buffer (LOG_PAGEID pageid)
{
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  LA_CACHE_BUFFER *cache_buffer;

  cache_buffer = la_unpin_page_buffer (NULL, pageid);
  if (cache_buffer == NULL)
    {
      assert (false);
      return;
    }

  pthread_mutex_lock (&cache_pb->mutex);
  la_unfix_page_buffer (cache_buffer);
  pthread_mutex_unlock (&cache_pb->mutex);
}

/*
 * la_release_pinned_page_buffers() - release every fix the calling thread still holds
 *   return: none
 *   keep(in): buffer that keeps one fix, or NULL to release all
 *
 * Note:
 *   Called when a unit of work is done (one applied item on a worker, one processed record on the
 *   coordinator), so the fixes the read macros took on following pages do not pile up.
 */
static void
la_release_pinned_page_buffers (const LA_CACHE_BUFFER * keep)
{
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  int i, kept = 0;
  bool keep_found = false;

  if (la_Pinned_page_buffer_count == 0)
    {
      /* keep is the page the coordinator is reading, fixed before the record was processed */
      assert (keep == NULL);

      return;
    }

  pthread_mutex_lock (&cache_pb->mutex);
  for (i = 0; i < la_Pinned_page_buffer_count; i++)
    {
      /* one fix of keep stays; a second fix of the same buffer is released like the others */
      if (keep != NULL && !keep_found && la_Pinned_page_buffers[i].buffer == keep)
	{
	  la_Pinned_page_buffers[kept++] = la_Pinned_page_buffers[i];
	  keep_found = true;
	  continue;
	}

      la_unfix_page_buffer (la_Pinned_page_buffers[i].buffer);
    }
  pthread_mutex_unlock (&cache_pb->mutex);

  la_Pinned_page_buffer_count = kept;

  /* a large record grew the list; give the memory back step by step once a unit of work leaves it mostly empty */
  if (la_Pinned_page_buffer_capacity > LA_MIN_PINNED_PAGE_BUFFERS
      && la_Pinned_page_buffer_count <= la_Pinned_page_buffer_capacity / 3)
    {
      int new_capacity = MAX (la_Pinned_page_buffer_capacity / 2, LA_MIN_PINNED_PAGE_BUFFERS);
      LA_PINNED_PAGE_BUFFER *new_list;

      new_list =
	(LA_PINNED_PAGE_BUFFER *) realloc (la_Pinned_page_buffers, sizeof (LA_PINNED_PAGE_BUFFER) * new_capacity);
      if (new_list != NULL)
	{
	  la_Pinned_page_buffers = new_list;
	  la_Pinned_page_buffer_capacity = new_capacity;
	}
    }
}

/*
 * la_invalidate_page_buffer() - release the caller's fix and drop the buffer from the cache
 *   return: none
 *   cache_buffer(in): buffer the caller fixed
 *
 * Note:
 *   Only the caller's own fix is dropped. Another thread may still be reading the buffer, so it leaves
 *   the hash table, which makes the next lookup fetch a fresh copy, and returns to replacement only
 *   after its last holder releases it.
 */
static void
la_invalidate_page_buffer (LA_CACHE_BUFFER * cache_buffer)
{
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  bool pinned;

  if (cache_buffer == NULL)
    {
      return;
    }

  pinned = (la_unpin_page_buffer (cache_buffer, NULL_PAGEID) != NULL);
  assert (pinned);

  pthread_mutex_lock (&cache_pb->mutex);
  if (cache_buffer->pageid != 0
      && (LA_CACHE_BUFFER *) mht_get (cache_pb->hash_table, (void *) &cache_buffer->pageid) == cache_buffer)
    {
      (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);
    }
  if (pinned)
    {
      la_unfix_page_buffer (cache_buffer);
    }
  cache_buffer->recently_free = false;
  cache_buffer->pageid = 0;
  pthread_mutex_unlock (&cache_pb->mutex);
}

static void
la_decache_page_buffers (LOG_PAGEID from, LOG_PAGEID to)
{
  int i;
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  LA_CACHE_BUFFER *cache_buffer = NULL;

  pthread_mutex_lock (&cache_pb->mutex);
  for (i = 0; i < cache_pb->num_buffers; i++)
    {
      cache_buffer = cache_pb->log_buffer[i];

      if ((cache_buffer->pageid == NULL_PAGEID) || (cache_buffer->pageid == 0) || (cache_buffer->pageid < from)
	  || (cache_buffer->pageid > to))
	{
	  continue;
	}

      /* Coordinator and workers share this cache, so a page a thread still has fixed is left in place until
       * that thread releases it. */
      if (cache_buffer->fix_count > 0)
	{
	  continue;
	}

      (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);

      cache_buffer->recently_free = false;
      cache_buffer->pageid = 0;
    }

  pthread_mutex_unlock (&cache_pb->mutex);
  return;
}

/*
 * la_lower_lsa() - keep the lower of two LSAs, ignoring a null candidate
 *   lowest(in/out): the running minimum, null when nothing has been seen yet
 *   candidate(in): the LSA to compare
 */
static void
la_lower_lsa (LOG_LSA * lowest, const LOG_LSA * candidate)
{
  if (!LSA_ISNULL (candidate) && (LSA_ISNULL (lowest) || LSA_GT (lowest, candidate)))
    {
      LSA_COPY (lowest, candidate);
    }
}

/*
 * la_find_required_lsa() - find the lowest log position a worker may still have to read
 *   return: NO_ERROR
 *   required_lsa(out): that position, or final_lsa when nothing is being read or applied
 *
 * Note:
 *   The repl_lists slots retain the first transaction log position, including records needed to rebuild
 *   row images after a restart. A SYSOP_END fragment inherits that position in a slot of
 *   its own that lives on the pending list or the in-flight list until the fragment retires, so those two
 *   are scanned as well: an abort frees the outer slot at once while the fragment may still be running,
 *   and required_lsa must preserve that position until the fragment retires.
 */
static int
la_find_required_lsa (LOG_LSA * required_lsa)
{
  int error = NO_ERROR;
  int i;
  LOG_LSA slot_lowest;
  LOG_LSA task_lowest;
  LOG_LSA pending_lowest;
  LOG_LSA lowest_lsa;
  LA_INFLIGHT_ENTRY *entry;
  LA_APPLY *apply;

  assert (required_lsa != NULL);

  LSA_SET_NULL (&slot_lowest);
  LSA_SET_NULL (&task_lowest);

  for (i = 0; i < la_Info.cur_repl; i++)
    {
      if (la_Info.repl_lists[i]->tranid <= 0)
	{
	  continue;
	}
      la_lower_lsa (&slot_lowest, &la_Info.repl_lists[i]->start_lsa);
    }

  for (i = 0; (entry = la_inflight_entry_at (i)) != NULL; i++)
    {
      apply = la_inflight_entry_get_apply (entry);
      if (apply != NULL)
	{
	  la_lower_lsa (&task_lowest, &apply->start_lsa);
	}
    }

  /* the pending list keeps the lowest hold_lsa of its tasks, so the scan does not walk every parked task */
  la_pending_get_lowest_hold_lsa (&pending_lowest);
  la_lower_lsa (&task_lowest, &pending_lowest);

  LSA_COPY (&lowest_lsa, &slot_lowest);
  la_lower_lsa (&lowest_lsa, &task_lowest);

  /* Only a task whose slot is already gone can be the lowest here: a fragment that outlived its aborted outer
   * transaction. That is the case this scan exists for, so leave a trace of it. */
  if (!LSA_ISNULL (&task_lowest) && (LSA_ISNULL (&slot_lowest) || LSA_LT (&task_lowest, &slot_lowest)))
    {
      LA_WSET_TRACE (1, "coordinator required_lsa held by unretired task at %lld|%d (slots from %lld|%d)\n",
		     LSA_AS_ARGS (&task_lowest), LSA_AS_ARGS (&slot_lowest));
    }

  /* every item a worker may still read lies at or before the position the coordinator has read to */
  assert (LSA_ISNULL (&lowest_lsa) || LSA_LE (&lowest_lsa, &la_Info.final_lsa));

  if (LSA_ISNULL (&lowest_lsa))
    {
      LSA_COPY (required_lsa, &la_Info.final_lsa);
    }
  else
    {
      LSA_COPY (required_lsa, &lowest_lsa);
    }

  /* A slot or task holding 0|0 is uninitialized or freed memory. Stored in _db_ha_apply_info, it makes every
   * later start fail on log page 0, so name where it came from. */
  if (required_lsa->pageid == 0 && required_lsa->offset == 0)
    {
      char buffer[256];

      snprintf (buffer, sizeof (buffer),
		"applylogdb computed required_lsa 0|0 (slots from %lld|%d, tasks from %lld|%d, final %lld|%d)",
		LSA_AS_ARGS (&slot_lowest), LSA_AS_ARGS (&task_lowest), LSA_AS_ARGS (&la_Info.final_lsa));
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
      assert (false);
    }

  return error;
}

/*
 * la_get_ha_apply_info() -
 *   returns  : error code, if execution failed
 *              number of affected objects, if a success
 *
 * log_path(in) :
 * prefix_name(in) :
 * ha_apply_info(out) :
 * Note:
 */
static int
la_get_ha_apply_info (const char *log_path, const char *prefix_name, LA_HA_APPLY_INFO * ha_apply_info)
{
#define LA_IN_VALUE_COUNT       2
#define LA_OUT_VALUE_COUNT      24

  int res;
  int in_value_idx, out_value_idx;
  DB_VALUE in_value[LA_IN_VALUE_COUNT];
  DB_VALUE out_value[LA_OUT_VALUE_COUNT];
  int i, col_cnt;
  char query_buf[LA_QUERY_BUF_SIZE];
  DB_DATETIME *db_time;
  DB_QUERY_ERROR query_error;
  DB_QUERY_RESULT *result = NULL;

  if (db_find_class (CT_HA_APPLY_INFO_NAME) == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  snprintf (query_buf, sizeof (query_buf), "SELECT "	/* SELECT */
	    "   db_creation_time, "	/* 2 */
	    "   committed_lsa_pageid, "	/* 4 */
	    "   committed_lsa_offset, "	/* 5 */
	    "   committed_rep_pageid, "	/* 6 */
	    "   committed_rep_offset, "	/* 7 */
	    "   append_lsa_pageid, "	/* 8 */
	    "   append_lsa_offset, "	/* 9 */
	    "   eof_lsa_pageid, "	/* 10 */
	    "   eof_lsa_offset, "	/* 11 */
	    "   final_lsa_pageid, "	/* 12 */
	    "   final_lsa_offset, "	/* 13 */
	    "   required_lsa_pageid, "	/* 14 */
	    "   required_lsa_offset, "	/* 15 */
	    "   log_record_time, "	/* 16 */
	    "   log_commit_time, "	/* 17 */
	    "   last_access_time, "	/* 18 */
	    "   insert_counter, "	/* 19 */
	    "   update_counter, "	/* 20 */
	    "   delete_counter, "	/* 21 */
	    "   schema_counter, "	/* 22 */
	    "   commit_counter, "	/* 23 */
	    "   fail_counter, "	/* 24 */
	    "   start_time, "	/* 25 */
	    "   stream_id " " FROM %s WHERE db_name = ? and copied_log_path = ? ;", CT_HA_APPLY_INFO_NAME);

  in_value_idx = 0;
  db_make_varchar (&in_value[in_value_idx++], 255, (char *) prefix_name, strlen (prefix_name), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  db_make_varchar (&in_value[in_value_idx++], 4096, (char *) log_path, strlen (log_path), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  assert_release (in_value_idx == LA_IN_VALUE_COUNT);

  res = db_execute_with_values (query_buf, &result, &query_error, in_value_idx, &in_value[0]);
  if (res > 0)
    {
      int pos, error;

      pos = db_query_first_tuple (result);
      switch (pos)
	{
	case DB_CURSOR_SUCCESS:
	  col_cnt = db_query_column_count (result);
	  assert_release (col_cnt == LA_OUT_VALUE_COUNT);

	  error = db_query_get_tuple_valuelist (result, LA_OUT_VALUE_COUNT, out_value);
	  if (error != NO_ERROR)
	    {
	      res = error;
	      break;
	    }

	  out_value_idx = 0;

	  /* 1. db_name */
	  strncpy (ha_apply_info->db_name, prefix_name, sizeof (ha_apply_info->db_name) - 1);

	  /* 3. copied_log_path */
	  strncpy (ha_apply_info->copied_log_path, log_path, sizeof (ha_apply_info->copied_log_path) - 1);

	  /* 2. creation time */
	  db_time = db_get_datetime (&out_value[out_value_idx++]);
	  ha_apply_info->creation_time.date = db_time->date;
	  ha_apply_info->creation_time.time = db_time->time;

	  /* 4 ~ 5. committed_lsa */
	  if (DB_IS_NULL (&out_value[out_value_idx]) || DB_IS_NULL (&out_value[out_value_idx + 1]))
	    {
	      LSA_SET_NULL (&ha_apply_info->committed_lsa);
	      out_value_idx += 2;
	    }
	  else
	    {
	      ha_apply_info->committed_lsa.pageid = db_get_bigint (&out_value[out_value_idx++]);
	      ha_apply_info->committed_lsa.offset = db_get_int (&out_value[out_value_idx++]);
	    }

	  /* 6 ~ 7. committed_rep_lsa */
	  if (DB_IS_NULL (&out_value[out_value_idx]) || DB_IS_NULL (&out_value[out_value_idx + 1]))
	    {
	      LSA_SET_NULL (&ha_apply_info->committed_rep_lsa);
	      out_value_idx += 2;
	    }
	  else
	    {
	      ha_apply_info->committed_rep_lsa.pageid = db_get_bigint (&out_value[out_value_idx++]);
	      ha_apply_info->committed_rep_lsa.offset = db_get_int (&out_value[out_value_idx++]);
	    }

	  /* 8 ~ 9. append_lsa */
	  ha_apply_info->append_lsa.pageid = db_get_bigint (&out_value[out_value_idx++]);
	  ha_apply_info->append_lsa.offset = db_get_int (&out_value[out_value_idx++]);

	  /* 10 ~ 11. eof_lsa */
	  ha_apply_info->eof_lsa.pageid = db_get_bigint (&out_value[out_value_idx++]);
	  ha_apply_info->eof_lsa.offset = db_get_int (&out_value[out_value_idx++]);

	  /* 12 ~ 13. final_lsa */
	  if (DB_IS_NULL (&out_value[out_value_idx]) || DB_IS_NULL (&out_value[out_value_idx + 1]))
	    {
	      LSA_SET_NULL (&ha_apply_info->final_lsa);
	      out_value_idx += 2;
	    }
	  else
	    {
	      ha_apply_info->final_lsa.pageid = db_get_bigint (&out_value[out_value_idx++]);
	      ha_apply_info->final_lsa.offset = db_get_int (&out_value[out_value_idx++]);
	    }

	  /* 14 ~ 15. required_lsa */
	  if (DB_IS_NULL (&out_value[out_value_idx]) || DB_IS_NULL (&out_value[out_value_idx + 1]))
	    {
	      LSA_SET_NULL (&ha_apply_info->required_lsa);
	      out_value_idx += 2;
	    }
	  else
	    {
	      ha_apply_info->required_lsa.pageid = db_get_bigint (&out_value[out_value_idx++]);
	      ha_apply_info->required_lsa.offset = db_get_int (&out_value[out_value_idx++]);
	    }

	  /* 16. log_record_time */
	  db_time = db_get_datetime (&out_value[out_value_idx++]);
	  ha_apply_info->log_record_time.date = db_time->date;
	  ha_apply_info->log_record_time.time = db_time->time;

	  /* 17. log_commit_time */
	  db_time = db_get_datetime (&out_value[out_value_idx++]);
	  ha_apply_info->log_commit_time.date = db_time->date;
	  ha_apply_info->log_commit_time.time = db_time->time;

	  /* 18. last_access_time */
	  db_time = db_get_datetime (&out_value[out_value_idx++]);
	  ha_apply_info->last_access_time.date = db_time->date;
	  ha_apply_info->last_access_time.time = db_time->time;

	  /* status */
	  ha_apply_info->status = LA_STATUS_IDLE;

	  /* 19 ~ 24. statistics */
	  ha_apply_info->insert_counter = db_get_bigint (&out_value[out_value_idx++]);
	  ha_apply_info->update_counter = db_get_bigint (&out_value[out_value_idx++]);
	  ha_apply_info->delete_counter = db_get_bigint (&out_value[out_value_idx++]);
	  ha_apply_info->schema_counter = db_get_bigint (&out_value[out_value_idx++]);
	  ha_apply_info->commit_counter = db_get_bigint (&out_value[out_value_idx++]);
	  ha_apply_info->fail_counter = db_get_bigint (&out_value[out_value_idx++]);

	  /* 25. start_time */
	  db_time = db_get_datetime (&out_value[out_value_idx++]);
	  ha_apply_info->start_time.date = db_time->date;
	  ha_apply_info->start_time.time = db_time->time;

	  ha_apply_info->stream_id = db_get_bigint (&out_value[out_value_idx++]);

	  assert_release (out_value_idx == LA_OUT_VALUE_COUNT);

	  for (i = 0; i < LA_OUT_VALUE_COUNT; i++)
	    {
	      db_value_clear (&out_value[i]);
	    }
	  break;

	case DB_CURSOR_END:
	case DB_CURSOR_ERROR:
	default:
	  res = ER_FAILED;
	  break;
	}
    }

  db_query_end (result);
  for (i = 0; i < in_value_idx; i++)
    {
      db_value_clear (&in_value[i]);
    }

  return res;

#undef LA_IN_VALUE_COUNT
#undef LA_OUT_VALUE_COUNT
}

/*
 * la_allocate_apply_stream_id - reserve a copied-log ID in the caller's transaction
 *   return: NO_ERROR or error code
 *   stream_id(out): positive ID, never reused after the allocation is committed
 *
 * Note: The class attribute survives apply-info row deletion. Its update holds the DB lock until commit;
 *       BIGINT overflow fails the update instead of wrapping the ID.
 */
static int
la_allocate_apply_stream_id (INT64 * stream_id)
{
  DB_VALUE value;
  MOP class_mop;
  int error;
  int au_save;

  assert (stream_id != NULL);

  error = la_update_query_execute_with_values ("UPDATE CLASS [" CT_HA_APPLY_INFO_NAME "] "
					       "SET last_stream_id = last_stream_id + 1;", 0, NULL, true);
  if (error < 0)
    {
      return error;
    }

  db_make_null (&value);
  AU_SAVE_AND_DISABLE (au_save);
  class_mop = db_find_class (CT_HA_APPLY_INFO_NAME);
  error = class_mop == NULL ? er_errid () : db_get (class_mop, "last_stream_id", &value);
  AU_RESTORE (au_save);

  if (error == NO_ERROR && (DB_VALUE_TYPE (&value) != DB_TYPE_BIGINT || db_get_bigint (&value) <= 0))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "Invalid apply stream ID");
      error = ER_HA_GENERIC_ERROR;
    }
  if (error == NO_ERROR)
    {
      *stream_id = db_get_bigint (&value);
    }
  db_value_clear (&value);

  return error;
}

static int
la_insert_ha_apply_info (DB_DATETIME * creation_time, const LA_APPLY_INFO_VALUES * values)
{
#define LA_IN_VALUE_COUNT       16

  int res;
  LA_ACT_LOG *act_log;
  int i;
  int in_value_idx;
  DB_VALUE in_value[LA_IN_VALUE_COUNT];
  char query_buf[LA_QUERY_BUF_SIZE];
  const char *msg;
  FILE *fp;

  act_log = &la_Info.act_log;

  /* the apply info thread passes the values it stores; the coordinator reads its own */
  const LOG_LSA *committed_lsa = (values != NULL) ? &values->committed_lsa : &la_Info.committed_lsa;
  const LOG_LSA *committed_rep_lsa = (values != NULL) ? &values->committed_rep_lsa : &la_Info.committed_rep_lsa;
  const LOG_LSA *append_lsa = (values != NULL) ? &values->append_lsa : &la_Info.append_lsa;
  const LOG_LSA *eof_lsa = (values != NULL) ? &values->eof_lsa : &la_Info.eof_lsa;
  const LOG_LSA *final_lsa = (values != NULL) ? &values->final_lsa : &la_Info.final_lsa;
  const LOG_LSA *required_lsa = (values != NULL) ? &values->required_lsa : &la_Info.required_lsa;

  /* A running stream keeps its ID and markers: workers may already have committed beyond the coordinator's
   * frontier. Allocate an ID only when starting a new stream. */
  if (la_Info.stream_id == 0)
    {
      res = la_allocate_apply_stream_id (&la_Info.stream_id);
      if (res != NO_ERROR)
	{
	  return res;
	}
    }

  snprintf (query_buf, sizeof (query_buf), "INSERT INTO %s "	/* INSERT */
	    "( db_name, "	/* 1 */
	    "  db_creation_time, "	/* 2 */
	    "  copied_log_path, "	/* 3 */
	    "  committed_lsa_pageid, "	/* 4 */
	    "  committed_lsa_offset, "	/* 5 */
	    "  committed_rep_pageid, "	/* 6 */
	    "  committed_rep_offset, "	/* 7 */
	    "  append_lsa_pageid, "	/* 8 */
	    "  append_lsa_offset, "	/* 9 */
	    "  eof_lsa_pageid, "	/* 10 */
	    "  eof_lsa_offset, "	/* 11 */
	    "  final_lsa_pageid, "	/* 12 */
	    "  final_lsa_offset, "	/* 13 */
	    "  required_lsa_pageid, "	/* 14 */
	    "  required_lsa_offset, "	/* 15 */
	    "  log_record_time, "	/* 16 */
	    "  log_commit_time, "	/* 17 */
	    "  last_access_time, "	/* 18 */
	    "  status, "	/* 19 */
	    "  insert_counter, "	/* 20 */
	    "  update_counter, "	/* 21 */
	    "  delete_counter, "	/* 22 */
	    "  schema_counter, "	/* 23 */
	    "  commit_counter, "	/* 24 */
	    "  fail_counter, "	/* 25 */
	    "  start_time, "	/* 26 */
	    "  stream_id ) " " VALUES ( ?, "	/* 1. db_name */
	    "   ?, "		/* 2. db_creation_time */
	    "   ?, "		/* 3. copied_log_path */
	    "   ?, "		/* 4. committed_lsa_pageid */
	    "   ?, "		/* 5. committed_lsa_offset */
	    "   ?, "		/* 6. committed_rep_pageid */
	    "   ?, "		/* 7. committed_rep_offset */
	    "   ?, "		/* 8. append_lsa_pageid */
	    "   ?, "		/* 9. append_lsa_offset */
	    "   ?, "		/* 10. eof_lsa_pageid */
	    "   ?, "		/* 11. eof_lsa_offset */
	    "   ?, "		/* 12. final_lsa_pageid */
	    "   ?, "		/* 13. final_lsa_offset */
	    "   ?, "		/* 14. required_lsa_pageid */
	    "   ?, "		/* 15. required_lsa_offset */
	    "   SYS_DATETIME, "	/* 16. log_record_time */
	    "   SYS_DATETIME, "	/* 17. log_commit_time */
	    "   SYS_DATETIME, "	/* 18. last_access_time */
	    "   0, "		/* 19. status */
	    "   0, "		/* 20. insert_counter */
	    "   0, "		/* 21. update_counter */
	    "   0, "		/* 22. delete_counter */
	    "   0, "		/* 23. schema_counter */
	    "   0, "		/* 24. commit_counter */
	    "   0, "		/* 25. fail_counter */
	    "   SYS_DATETIME, "	/* 26. start_time */
	    "   ? "		/* stream_id */
	    "   ) ;", CT_HA_APPLY_INFO_NAME);

  in_value_idx = 0;

  /* 1. db_name */
  db_make_varchar (&in_value[in_value_idx++], 255, act_log->log_hdr->prefix_name,
		   strlen (act_log->log_hdr->prefix_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);

  /* 2. db_creation time */
  db_make_datetime (&in_value[in_value_idx++], creation_time);

  /* 3. copied_log_path */
  db_make_varchar (&in_value[in_value_idx++], 4096, la_Info.log_path, strlen (la_Info.log_path), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);

  /* 4 ~ 5. committed_lsa */
  db_make_bigint (&in_value[in_value_idx++], committed_lsa->pageid);
  db_make_int (&in_value[in_value_idx++], committed_lsa->offset);

  /* 6 ~ 7. committed_rep_lsa */
  db_make_bigint (&in_value[in_value_idx++], committed_rep_lsa->pageid);
  db_make_int (&in_value[in_value_idx++], committed_rep_lsa->offset);

  /* 8 ~ 9. append_lsa */
  db_make_bigint (&in_value[in_value_idx++], append_lsa->pageid);
  db_make_int (&in_value[in_value_idx++], append_lsa->offset);

  /* 10 ~ 11. eof_lsa */
  db_make_bigint (&in_value[in_value_idx++], eof_lsa->pageid);
  db_make_int (&in_value[in_value_idx++], eof_lsa->offset);

  /* 12 ~ 13. final_lsa */
  db_make_bigint (&in_value[in_value_idx++], final_lsa->pageid);
  db_make_int (&in_value[in_value_idx++], final_lsa->offset);

  /* 14 ~ 15. required_lsa */
  db_make_bigint (&in_value[in_value_idx++], required_lsa->pageid);
  db_make_int (&in_value[in_value_idx++], required_lsa->offset);

  db_make_bigint (&in_value[in_value_idx++], la_Info.stream_id);

  assert_release (in_value_idx == LA_IN_VALUE_COUNT);

  res = la_update_query_execute_with_values (query_buf, in_value_idx, &in_value[0], true);
  for (i = 0; i < in_value_idx; i++)
    {
      db_value_clear (&in_value[i]);
    }

  if (res <= 0)
    {
      return res;
    }

  /* create log info */
  msg = msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOG, MSGCAT_LOG_LOGINFO_COMMENT);
  if (msg == NULL)
    {
      msg = "COMMENT: %s for database %s\n";
    }
  fp = fopen (la_Info.loginf_path, "w");
  if (fp == NULL)
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_LOG_MOUNT_FAIL, 1, la_Info.loginf_path);
    }
  else
    {
      (void) fprintf (fp, msg, CUBRID_MAGIC_LOG_INFO, la_Info.loginf_path);
      fflush (fp);
      fclose (fp);
    }

  return res;

#undef LA_IN_VALUE_COUNT
}

static int
la_update_ha_apply_info_start_time (void)
{
#define LA_IN_VALUE_COUNT       2
  int res;
  LA_ACT_LOG *act_log;
  int i;
  int in_value_idx;
  DB_VALUE in_value[LA_IN_VALUE_COUNT];
  char query_buf[LA_QUERY_BUF_SIZE];

  act_log = &la_Info.act_log;

  snprintf (query_buf, sizeof (query_buf),
	    "UPDATE %s SET start_time = SYS_DATETIME, status = 0 WHERE db_name = ? AND copied_log_path = ? ;",
	    CT_HA_APPLY_INFO_NAME);

  in_value_idx = 0;
  db_make_varchar (&in_value[in_value_idx++], 255, act_log->log_hdr->prefix_name,
		   strlen (act_log->log_hdr->prefix_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);
  db_make_varchar (&in_value[in_value_idx++], 4096, la_Info.log_path, strlen (la_Info.log_path), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  assert (in_value_idx == LA_IN_VALUE_COUNT);

  res = la_update_query_execute_with_values (query_buf, in_value_idx, &in_value[0], true);
  la_Info.is_apply_info_updated = true;

  for (i = 0; i < in_value_idx; i++)
    {
      db_value_clear (&in_value[i]);
    }

  return res;

#undef LA_IN_VALUE_COUNT
}


/*
 * la_get_last_ha_applied_info() - get last applied info
 *   return: NO_ERROR or error code
 *
 * Note:
 */
static int
la_get_last_ha_applied_info (void)
{
  int res;
  LA_ACT_LOG *act_log;
  LA_HA_APPLY_INFO apply_info;
  time_t log_db_creation;
  DB_DATETIME log_db_creation_time;
  bool insert_apply_info = false;
  char err_msg[LINE_MAX];

  act_log = &la_Info.act_log;

  log_db_creation = act_log->log_hdr->db_creation;
  db_localdatetime (&log_db_creation, &log_db_creation_time);

  res = la_get_ha_apply_info (la_Info.log_path, act_log->log_hdr->prefix_name, &apply_info);
  if (res > 0)
    {
      if (apply_info.stream_id <= 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "Invalid stored apply stream ID");
	  return ER_HA_GENERIC_ERROR;
	}
      la_Info.stream_id = apply_info.stream_id;

      LSA_COPY (&la_Info.committed_lsa, &apply_info.committed_lsa);
      LSA_COPY (&la_Info.committed_rep_lsa, &apply_info.committed_rep_lsa);
      LSA_COPY (&la_Info.append_lsa, &apply_info.append_lsa);
      LSA_COPY (&la_Info.eof_lsa, &apply_info.eof_lsa);
      LSA_COPY (&la_Info.final_lsa, &apply_info.final_lsa);
      LSA_COPY (&la_Info.required_lsa, &apply_info.required_lsa);

      la_Info.insert_counter = apply_info.insert_counter;
      la_Info.update_counter = apply_info.update_counter;
      la_Info.delete_counter = apply_info.delete_counter;
      la_Info.schema_counter = apply_info.schema_counter;
      la_Info.commit_counter = apply_info.commit_counter;
      la_Info.fail_counter = apply_info.fail_counter;

      if ((log_db_creation_time.date != apply_info.creation_time.date)
	  || (log_db_creation_time.time != apply_info.creation_time.time))
	{
	  return ER_FAILED;
	}

      if (LSA_ISNULL (&la_Info.required_lsa))
	{
	  snprintf (err_msg, LINE_MAX, "required_lsa in %s cannot be NULL", CT_HA_APPLY_INFO_NAME);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, err_msg);
	  return ER_FAILED;
	}
    }
  else if (res == 0)
    {
      insert_apply_info = true;
    }
  else
    {
      return res;
    }

  if (LSA_ISNULL (&la_Info.required_lsa))
    {
      la_Info.required_lsa = act_log->log_hdr->eof_lsa;
    }

  if (LSA_ISNULL (&la_Info.committed_lsa))
    {
      LSA_COPY (&la_Info.committed_lsa, &la_Info.required_lsa);
    }

  if (LSA_ISNULL (&la_Info.committed_rep_lsa))
    {
      LSA_COPY (&la_Info.committed_rep_lsa, &la_Info.required_lsa);
    }

  if (LSA_ISNULL (&la_Info.final_lsa))
    {
      LSA_COPY (&la_Info.final_lsa, &la_Info.required_lsa);
    }

  /* the stored row has this value, or the row inserted below will have it */
  LSA_COPY (&la_Info.stored_required_lsa, &la_Info.required_lsa);

  if (insert_apply_info == true)
    {
      /* A new ID prevents markers of an older log stream from matching its commits. */
      res = la_insert_ha_apply_info (&log_db_creation_time, NULL);
    }
  else
    {
      res = la_update_ha_apply_info_start_time ();
    }

  if (res == 0)
    {
      return ER_FAILED;
    }
  else if (res < 0)
    {
      return res;
    }

  res = db_commit_transaction ();
  if (res != NO_ERROR)
    {
      return res;
    }

  LSA_COPY (&la_Info.last_committed_lsa, &la_Info.committed_lsa);
  LSA_COPY (&la_Info.last_committed_rep_lsa, &la_Info.committed_rep_lsa);

  return NO_ERROR;
}

/*
 * la_update_ha_last_applied_info() - update _db_ha_apply_info table
 *   returns  : error code, if execution failed
 *              number of affected objects, if a success
 *   values(in): what the row is to hold, published by the coordinator
 *
 * Note:
 *     called by the apply info thread, or by the coordinator when it stores by itself
 */
static int
la_update_ha_last_applied_info (const LA_APPLY_INFO_VALUES * values)
{
#define LA_IN_VALUE_COUNT       22
  int res;
  char query_buf[LA_QUERY_BUF_SIZE];
  DB_VALUE in_value[LA_IN_VALUE_COUNT];
  DB_DATETIME datetime;
  int i, in_value_idx;

  er_clear ();

  snprintf (query_buf, sizeof (query_buf), "UPDATE %s "	/* UPDATE */
	    " SET "		/* SET */
	    "   committed_lsa_pageid = ?, "	/* 1 */
	    "   committed_lsa_offset = ?, "	/* 2 */
	    "   committed_rep_pageid = ?, "	/* 3 */
	    "   committed_rep_offset = ?, "	/* 4 */
	    "   append_lsa_pageid = ?, "	/* 5 */
	    "   append_lsa_offset = ?, "	/* 6 */
	    "   eof_lsa_pageid = ?, "	/* 7 */
	    "   eof_lsa_offset = ?, "	/* 8 */
	    "   final_lsa_pageid = ?, "	/* 9 */
	    "   final_lsa_offset = ?, "	/* 10 */
	    "   required_lsa_pageid = ?, "	/* 11 */
	    "   required_lsa_offset = ?, "	/* 12 */
	    "   log_record_time = IFNULL(?, log_record_time), "	/* 13 */
	    "   log_commit_time = IFNULL(?, log_commit_time), "	/* 14 */
	    "   last_access_time = SYS_DATETIME, "	/* */
	    "   insert_counter = ?, "	/* 15 */
	    "   update_counter = ?, "	/* 16 */
	    "   delete_counter = ?, "	/* 17 */
	    "   schema_counter = ?, "	/* 18 */
	    "   commit_counter = ?, "	/* 19 */
	    "   fail_counter = ? "	/* 20 */
	    " WHERE db_name = ? AND copied_log_path = ? ;",	/* 21 ~ 22 */
	    CT_HA_APPLY_INFO_NAME);

  in_value_idx = 0;

  /* 1 ~ 2. committed_lsa */
  db_make_bigint (&in_value[in_value_idx++], values->committed_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], values->committed_lsa.offset);

  /* 3 ~ 4. committed_rep_lsa */
  db_make_bigint (&in_value[in_value_idx++], values->committed_rep_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], values->committed_rep_lsa.offset);

  /* 5 ~ 6. append_lsa */
  db_make_bigint (&in_value[in_value_idx++], values->append_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], values->append_lsa.offset);

  /* 7 ~ 8. eof_lsa */
  db_make_bigint (&in_value[in_value_idx++], values->eof_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], values->eof_lsa.offset);


  /* 9 ~ 10. final_lsa */
  db_make_bigint (&in_value[in_value_idx++], values->final_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], values->final_lsa.offset);

  /* 11 ~ 12. required_lsa */
  db_make_bigint (&in_value[in_value_idx++], values->required_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], values->required_lsa.offset);

  /* 13. log_record_time */
  if (values->log_record_time)
    {
      time_t log_record_time = values->log_record_time;

      db_localdatetime (&log_record_time, &datetime);
      db_make_datetime (&in_value[in_value_idx++], &datetime);
    }
  else
    {
      db_make_null (&in_value[in_value_idx++]);
    }

  /* 14. log_commit_time */
  if (values->log_commit_time)
    {
      time_t log_commit_time = values->log_commit_time;

      db_localdatetime (&log_commit_time, &datetime);
      db_make_datetime (&in_value[in_value_idx++], &datetime);
    }
  else
    {
      db_make_null (&in_value[in_value_idx++]);
    }

  /* 15 ~ 20. counter */
  db_make_bigint (&in_value[in_value_idx++], values->insert_counter);
  db_make_bigint (&in_value[in_value_idx++], values->update_counter);
  db_make_bigint (&in_value[in_value_idx++], values->delete_counter);
  db_make_bigint (&in_value[in_value_idx++], values->schema_counter);
  db_make_bigint (&in_value[in_value_idx++], values->commit_counter);
  db_make_bigint (&in_value[in_value_idx++], values->fail_counter);

  /* 21. db_name */
  db_make_varchar (&in_value[in_value_idx++], 255, la_Info.act_log.log_hdr->prefix_name,
		   strlen (la_Info.act_log.log_hdr->prefix_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);

  /* 22. copied_log_path */
  db_make_varchar (&in_value[in_value_idx++], 4096, la_Info.log_path, strlen (la_Info.log_path), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  assert_release (in_value_idx == LA_IN_VALUE_COUNT);

  res = la_update_query_execute_with_values (query_buf, in_value_idx, &in_value[0], true);
  if (res == 0)
    {
      /* it means _db_ha_apply_info was deleted */
      DB_DATETIME log_db_creation_time;

      db_localdatetime (&la_Info.act_log.log_hdr->db_creation, &log_db_creation_time);

      res = la_insert_ha_apply_info (&log_db_creation_time, values);
      if (res > 0)
	{
	  res = la_update_query_execute_with_values (query_buf, in_value_idx, &in_value[0], true);
	}
    }

  for (i = 0; i < in_value_idx; i++)
    {
      db_value_clear (&in_value[i]);
    }

  return res;
#undef LA_IN_VALUE_COUNT
}

static int
la_delete_ha_apply_info (void)
{
#define LA_IN_VALUE_COUNT       2
  int res;
  LA_ACT_LOG *act_log;
  int i;
  int in_value_idx;
  DB_VALUE in_value[LA_IN_VALUE_COUNT];
  char query_buf[LA_QUERY_BUF_SIZE];

  act_log = &la_Info.act_log;

  res = la_delete_applied_tx_markers (NULL);
  if (res < 0)
    {
      (void) db_abort_transaction ();
      return res;
    }

  snprintf (query_buf, sizeof (query_buf), "DELETE FROM %s WHERE db_name = ? AND copied_log_path = ?",
	    CT_HA_APPLY_INFO_NAME);

  in_value_idx = 0;
  db_make_varchar (&in_value[in_value_idx++], 255, act_log->log_hdr->prefix_name,
		   strlen (act_log->log_hdr->prefix_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);
  db_make_varchar (&in_value[in_value_idx++], 4096, la_Info.log_path, strlen (la_Info.log_path), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  assert (in_value_idx == LA_IN_VALUE_COUNT);

  res = la_update_query_execute_with_values (query_buf, in_value_idx, &in_value[0], true);
  la_Info.is_apply_info_updated = true;

  for (i = 0; i < in_value_idx; i++)
    {
      db_value_clear (&in_value[i]);
    }

  if (res < 0)
    {
      (void) db_abort_transaction ();
      return res;
    }

  res = db_commit_transaction ();
  if (res == NO_ERROR)
    {
      la_Info.stream_id = 0;
    }

  return res;

#undef LA_IN_VALUE_COUNT
}

/*
 * The applied-transaction marker, system catalog _db_ha_applied_tx_marker on the slave. A worker commits the
 * transactions it applied on its own connection before the coordinator stores the apply info, so a restart can meet
 * commits that are already on the slave. The worker inserts the markers in the same slave transaction as the data,
 * so a marker exists exactly when its data is committed, and a restart skips the commits the markers cover.
 *
 * A row is keyed by (stream_id, commit_pageid, commit_offset), the largest commit LSA it covers, and is one of:
 *   - a range marker (applied_lsas NULL): that commit and every commit before it. A single worker writes one per
 *     slave commit. It takes the commits in commit order and commits them all or none, so when its transaction
 *     commits, every commit up to the last one it applied is on the slave.
 *   - a list marker (applied_lsas set): exactly the commits in applied_lsas, in ascending order, at most
 *     LA_MARKER_MAX_LSAS_PER_ROW LSAs of them. An entry is "pageid:offset," for one commit, or
 *     "pageid:offset-pageid:offset," for every apply unit from the first LSA to the second: units the coordinator
 *     submitted one right after the other and one worker applied in this transaction, so no other worker applied
 *     anything between them (a unit without items is not submitted and has nothing to skip). Several workers write
 *     these: the commits in one worker's transaction need not be consecutive, as other workers may apply the ones
 *     in between. A chain that stays on one worker (one serial, one row) takes one range per slave commit.
 * Markers whose key is at or below the stored committed_lsa are deleted in bounded batches; any remaining ones are
 * ignored when loading markers.
 *
 * A persistent stream_id in the apply info keeps apart the markers of copied logs without repeating their path
 * in every marker. Restart reads the same ID; reinitialization deletes its markers and allocates a new ID.
 * Reinitialization deletes the stream's markers and apply info in one transaction. A replacement row for the
 * same running stream retains its ID; a new stream receives a new ID, so old markers cannot skip its commits.
 * The table is a system catalog so that a user statement replicated from the master cannot drop or change it.
 *
 * A row change must not be applied twice. An INSERT of key 1 followed by an UPDATE of key 1 to 2 brings key 1
 * back on the second pass, and the slave keeps a row the master does not have.
 *
 * A statement must not run twice either. A DDL fails the second time, and a DML replicated as a statement,
 * such as "UPDATE t SET n = n + 1", succeeds again and leaves n different from the master.
 */
#define LA_APPLIED_TX_MARKER_NAME CT_HA_APPLIED_TX_MARKER_NAME

/* LSAs in one list marker, a range counting two. One is at most 27 characters of text (19 digits, ':', 5 digits, and
 * ',' or '-'), so a row stays well inside the smallest database page (4 KB). */
#define LA_MARKER_MAX_LSAS_PER_ROW 100
#define LA_MARKER_LSA_TEXT_MAX 27

static int
la_lsa_compare (const void *a, const void *b)
{
  const LOG_LSA *x = (const LOG_LSA *) a;
  const LOG_LSA *y = (const LOG_LSA *) b;

  return LSA_LT (x, y) ? -1 : (LSA_EQ (x, y) ? 0 : 1);
}

/* orders LA_LSA_RANGE by the first LSA */
static int
la_lsa_range_compare (const void *a, const void *b)
{
  return la_lsa_compare (&((const LA_LSA_RANGE *) a)->first, &((const LA_LSA_RANGE *) b)->first);
}

/*
 * la_applied_tx_marker_set_add() - add one range of commits to the loaded marker set, growing it as needed
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *   first(in): first commit LSA of the range marked applied
 *   last(in): last commit LSA of the range; equal to first for one commit
 *   capacity(in/out): allocated slots of la_Applied_tx_markers
 */
static int
la_applied_tx_marker_set_add (const LOG_LSA * first, const LOG_LSA * last, int *capacity)
{
  if (la_Applied_tx_marker_count == *capacity)
    {
      int new_capacity = (*capacity == 0) ? 1024 : *capacity * 2;
      LA_LSA_RANGE *grown = (LA_LSA_RANGE *) realloc (la_Applied_tx_markers, sizeof (LA_LSA_RANGE) * new_capacity);

      if (grown == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LA_LSA_RANGE) * new_capacity);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      la_Applied_tx_markers = grown;
      *capacity = new_capacity;
    }

  LSA_COPY (&la_Applied_tx_markers[la_Applied_tx_marker_count].first, first);
  LSA_COPY (&la_Applied_tx_markers[la_Applied_tx_marker_count].last, last);
  la_Applied_tx_marker_count++;

  return NO_ERROR;
}

/*
 * la_applied_tx_marker_set_add_list() - add the commits of a list marker to the loaded marker set
 *   return: NO_ERROR, ER_OUT_OF_VIRTUAL_MEMORY, or ER_SM_CORRUPTED when the text is not a list of
 *           "pageid:offset," and "pageid:offset-pageid:offset," entries
 *   text(in): applied_lsas of the row
 *   capacity(in/out): allocated slots of la_Applied_tx_markers
 */
static int
la_applied_tx_marker_set_add_list (const char *text, int *capacity)
{
  const char *p = text;
  int error;

  while (*p != '\0')
    {
      long long pageid;
      int offset;
      int consumed = 0;
      LOG_LSA first, last;

      if (sscanf (p, "%lld:%d%n", &pageid, &offset, &consumed) != 2 || consumed == 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SM_CORRUPTED, 0);
	  return ER_SM_CORRUPTED;
	}
      p += consumed;
      first.pageid = pageid;
      first.offset = offset;
      LSA_COPY (&last, &first);

      if (*p == '-')
	{
	  consumed = 0;
	  if (sscanf (p + 1, "%lld:%d%n", &pageid, &offset, &consumed) != 2 || consumed == 0)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SM_CORRUPTED, 0);
	      return ER_SM_CORRUPTED;
	    }
	  p += 1 + consumed;
	  last.pageid = pageid;
	  last.offset = offset;
	}

      if (*p != ',' || LSA_LT (&last, &first))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SM_CORRUPTED, 0);
	  return ER_SM_CORRUPTED;
	}
      p++;

      error = la_applied_tx_marker_set_add (&first, &last, capacity);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  return NO_ERROR;
}

/*
 * la_load_applied_tx_markers() - load the commits of this copied log marked applied above last_committed_lsa
 *   return: NO_ERROR or error code
 *
 * Note: runs at startup, before the workers start. The set of listed ranges is sorted, and with the
 *       largest range marker it is not changed until shutdown, so the workers read it without a lock
 *       (la_applied_tx_marker_exists). A row of a list marker may list commits at or below last_committed_lsa;
 *       they are skipped either way.
 */
static int
la_load_applied_tx_markers (void)
{
  char query_buf[LA_QUERY_BUF_SIZE];
  DB_QUERY_RESULT *result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE in_value[4];
  DB_VALUE out_value[3];
  int au_save;
  int res;
  int capacity = 0;
  int rows = 0;
  int pos = DB_CURSOR_END;
  int error = NO_ERROR;

  la_free_applied_tx_markers ();

  snprintf (query_buf, sizeof (query_buf),
	    "SELECT commit_pageid, commit_offset, applied_lsas FROM [%s] WHERE stream_id = ? "
	    "AND (commit_pageid > ? OR (commit_pageid = ? AND commit_offset > ?));", LA_APPLIED_TX_MARKER_NAME);

  assert (la_Info.stream_id > 0);
  db_make_bigint (&in_value[0], la_Info.stream_id);
  db_make_bigint (&in_value[1], la_Info.last_committed_lsa.pageid);
  db_make_bigint (&in_value[2], la_Info.last_committed_lsa.pageid);
  db_make_int (&in_value[3], la_Info.last_committed_lsa.offset);

  AU_SAVE_AND_DISABLE (au_save);
  la_sql_compile_lock ();
  res = db_execute_with_values (query_buf, &result, &query_error, 4, in_value);
  la_sql_compile_unlock ();
  AU_RESTORE (au_save);

  db_value_clear (&in_value[0]);

  if (res < 0)
    {
      return res;
    }

  pos = db_query_first_tuple (result);
  while (pos == DB_CURSOR_SUCCESS)
    {
      LOG_LSA key;

      for (int i = 0; i < 3; i++)
	{
	  db_make_null (&out_value[i]);
	}
      error = db_query_get_tuple_valuelist (result, 3, out_value);
      if (error == NO_ERROR)
	{
	  key.pageid = db_get_bigint (&out_value[0]);
	  key.offset = db_get_int (&out_value[1]);
	  if (DB_IS_NULL (&out_value[2]))
	    {
	      if (LSA_ISNULL (&la_Applied_tx_upto_lsa) || LSA_LT (&la_Applied_tx_upto_lsa, &key))
		{
		  LSA_COPY (&la_Applied_tx_upto_lsa, &key);
		}
	    }
	  else
	    {
	      error = la_applied_tx_marker_set_add_list (db_get_string (&out_value[2]), &capacity);
	    }
	  rows++;
	}
      for (int i = 0; i < 3; i++)
	{
	  db_value_clear (&out_value[i]);
	}
      if (error != NO_ERROR)
	{
	  break;
	}

      pos = db_query_next_tuple (result);
    }

  /* db_query_next_tuple returns DB_CURSOR_END after the last marker and a negative value when it cannot fetch
   * the next row; then only the markers before that row are loaded. A worker skips an already applied commit
   * only when its marker is loaded, so the applier must not start with part of the markers: the load returns
   * the error. */
  if (error == NO_ERROR && pos != DB_CURSOR_END)
    {
      error = (pos < 0 && pos != DB_CURSOR_ERROR) ? pos : er_errid ();
      if (error == NO_ERROR)
	{
	  error = ER_FAILED;
	}
    }

  (void) db_query_end (result);

  if (error != NO_ERROR)
    {
      la_free_applied_tx_markers ();
      return error;
    }

  if (la_Applied_tx_marker_count > 1)
    {
      qsort (la_Applied_tx_markers, la_Applied_tx_marker_count, sizeof (LA_LSA_RANGE), la_lsa_range_compare);
    }

  if (rows > 0)
    {
      er_log_debug (ARG_FILE_LINE, "applied-tx markers loaded: %d rows, %d listed ranges, range up to %lld|%d\n",
		    rows, la_Applied_tx_marker_count, LSA_AS_ARGS (&la_Applied_tx_upto_lsa));
    }

  return NO_ERROR;
}

/*
 * la_free_applied_tx_markers() - release the loaded marker set
 */
static void
la_free_applied_tx_markers (void)
{
  if (la_Applied_tx_markers != NULL)
    {
      free_and_init (la_Applied_tx_markers);
    }
  la_Applied_tx_marker_count = 0;
  LSA_SET_NULL (&la_Applied_tx_upto_lsa);
}

/*
 * la_applied_tx_marker_exists() - whether the previous run committed this commit on the slave
 *   return: true if a range marker loaded at startup covers commit_lsa or a list marker names it or a range of it
 *           holds it
 *   commit_lsa(in): commit LSA of the transaction
 */
static bool
la_applied_tx_marker_exists (const LOG_LSA * commit_lsa)
{
  int low = 0;
  int high = la_Applied_tx_marker_count - 1;
  int found = -1;

  if (!LSA_ISNULL (&la_Applied_tx_upto_lsa) && LSA_LE (commit_lsa, &la_Applied_tx_upto_lsa))
    {
      return true;
    }

  /* the last range that starts at or before commit_lsa; the ranges do not overlap, so only it can hold it */
  while (low <= high)
    {
      int mid = low + (high - low) / 2;

      if (LSA_LE (&la_Applied_tx_markers[mid].first, commit_lsa))
	{
	  found = mid;
	  low = mid + 1;
	}
      else
	{
	  high = mid - 1;
	}
    }

  return found >= 0 && LSA_LE (commit_lsa, &la_Applied_tx_markers[found].last);
}

/*
 * la_batch_marker_append() - remember a task applied in the worker's open slave transaction for its list marker
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *   context(in/out): the worker's apply context
 *   task(in): the task that applied a row; its commit_lsa is the commit or SYSOP_END LSA
 *
 * Note: the task extends the last range when the task submitted just before it (prev_unit_lsa) is the last task
 *       this worker applied in the transaction: no task was submitted between them, so no other worker applied
 *       anything between them either. Otherwise it starts a range of its own.
 */
static int
la_batch_marker_append (LA_APPLY_WORKER_CONTEXT * context, const LA_TASK * task)
{
  if (context->batch_range_count > 0 && !LSA_ISNULL (&context->batch_run_last)
      && LSA_EQ (&task->prev_unit_lsa, &context->batch_run_last))
    {
      LSA_COPY (&context->batch_ranges[context->batch_range_count - 1].last, &task->commit_lsa);
      LSA_COPY (&context->batch_run_last, &task->commit_lsa);

      return NO_ERROR;
    }

  if (context->batch_range_count == context->batch_range_capacity)
    {
      int capacity = context->batch_range_capacity == 0 ? 128 : context->batch_range_capacity * 2;
      LA_LSA_RANGE *ranges = (LA_LSA_RANGE *) realloc (context->batch_ranges, sizeof (LA_LSA_RANGE) * capacity);

      if (ranges == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LA_LSA_RANGE) * capacity);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      context->batch_ranges = ranges;
      context->batch_range_capacity = capacity;
    }

  LSA_COPY (&context->batch_ranges[context->batch_range_count].first, &task->commit_lsa);
  LSA_COPY (&context->batch_ranges[context->batch_range_count].last, &task->commit_lsa);
  context->batch_range_count++;
  LSA_COPY (&context->batch_run_last, &task->commit_lsa);

  return NO_ERROR;
}

/*
 * la_add_applied_tx_marker() - queue one marker row with the worker's pending replication rows
 *   return: NO_ERROR or error code
 *   context(in/out): worker whose record pool owns the marker image until flush
 *   key_lsa(in): the largest commit LSA the row covers
 *   ranges(in): for a list marker, the ranges of commits in ascending order with key_lsa ending the last; NULL for
 *               a range marker, covering every commit up to key_lsa
 *   range_count(in): number of ranges; they hold at most LA_MARKER_MAX_LSAS_PER_ROW LSAs, a range counting two
 *   stats(in/out): data-row statistics, excluding the internal marker
 *
 * Note: INSERT does not look up a row by key, so its unused lookup value is NULL. A marker flush error is fatal
 *       to the transaction even when ordinary data-row errors may be skipped. Flush full batches before reusing a
 *       record-pool slot.
 */
static int
la_add_applied_tx_marker (LA_APPLY_WORKER_CONTEXT * context, const LOG_LSA * key_lsa, const LA_LSA_RANGE * ranges,
			  int range_count, LA_STATS * stats)
{
  MOP class_mop;
  SM_CLASS *class_;
  SM_ATTRIBUTE *attributes[4];
  DB_VALUE values[4];
  DB_VALUE key;
  DESC_OBJ object = { };
  RECDES *recdes;
  char *packed_key = NULL;
  char *text = NULL;
  char *rk_descriptor = NULL;
  char rk_digest[REPL_KEY_DIGEST_SIZE];
  int text_length = 0;
  int packed_key_length;
  int rk_descriptor_length = 0;
  int error = NO_ERROR;
  int au_save;
  bool has_index;

  assert (context != NULL && key_lsa != NULL && stats != NULL);
  assert (ranges == NULL || (range_count > 0 && range_count <= LA_MARKER_MAX_LSAS_PER_ROW));

  for (int i = 0; i < 4; i++)
    {
      db_make_null (&values[i]);
    }

  if (ranges != NULL)
    {
      text = (char *) malloc (2 * range_count * LA_MARKER_LSA_TEXT_MAX + 1);
      if (text == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  2 * range_count * LA_MARKER_LSA_TEXT_MAX + 1);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      for (int i = 0; i < range_count; i++)
	{
	  if (LSA_EQ (&ranges[i].first, &ranges[i].last))
	    {
	      text_length += snprintf (text + text_length, LA_MARKER_LSA_TEXT_MAX + 1, "%lld:%d,",
				       (long long) ranges[i].first.pageid, (int) ranges[i].first.offset);
	    }
	  else
	    {
	      text_length += snprintf (text + text_length, 2 * LA_MARKER_LSA_TEXT_MAX + 1, "%lld:%d-%lld:%d,",
				       (long long) ranges[i].first.pageid, (int) ranges[i].first.offset,
				       (long long) ranges[i].last.pageid, (int) ranges[i].last.offset);
	    }
	}
    }

  AU_SAVE_AND_DISABLE (au_save);
  class_mop = db_find_class (LA_APPLIED_TX_MARKER_NAME);
  if (class_mop == NULL)
    {
      error = er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
      goto end;
    }
  error = au_fetch_class (class_mop, &class_, AU_FETCH_READ, AU_SELECT);
  if (error != NO_ERROR)
    {
      goto end;
    }

  attributes[0] = classobj_find_attribute (class_, "stream_id", 0);
  attributes[1] = classobj_find_attribute (class_, "commit_pageid", 0);
  attributes[2] = classobj_find_attribute (class_, "commit_offset", 0);
  attributes[3] = classobj_find_attribute (class_, "applied_lsas", 0);
  if (attributes[0] == NULL || attributes[1] == NULL || attributes[2] == NULL || attributes[3] == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SM_CORRUPTED, 0);
      error = ER_SM_CORRUPTED;
      goto end;
    }

  /* the server applies a row only with the digest of the replication key it would look the row up by: the marker
   * table's key is its PRIMARY KEY (stream_id, commit_pageid, commit_offset) */
  error = repl_key_from_class (class_mop, &rk_descriptor, &rk_descriptor_length);
  if (error != NO_ERROR)
    {
      goto end;
    }
  if (rk_descriptor == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_SM_CORRUPTED, 0);
      error = ER_SM_CORRUPTED;
      goto end;
    }
  repl_key_digest (rk_descriptor, rk_descriptor_length, rk_digest);

  COPY_OID (&context->marker_class_oid, ws_oid (class_mop));
  assert (la_Info.stream_id > 0);
  db_make_bigint (&values[0], la_Info.stream_id);
  db_make_bigint (&values[1], key_lsa->pageid);
  db_make_int (&values[2], key_lsa->offset);
  if (text != NULL)
    {
      db_make_varchar (&values[3], DB_MAX_VARCHAR_PRECISION, text, text_length, LANG_SYS_CODESET, LANG_SYS_COLLATION);
    }
  object.classop = class_mop;
  object.class_ = class_;
  object.count = 4;
  object.atts = attributes;
  object.values = values;

  recdes = la_assign_recdes_from_pool (context);
  if (recdes == NULL)
    {
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }
  recdes->type = REC_HOME;
  error = desc_obj_to_disk (&object, recdes, &has_index);
  if (error != NO_ERROR && recdes->length < 0)
    {
      error = la_realloc_recdes_data (context, recdes, -recdes->length + OR_MVCC_MAX_HEADER_SIZE);
      if (error == NO_ERROR)
	{
	  error = desc_obj_to_disk (&object, recdes, &has_index);
	}
    }
  if (error != NO_ERROR)
    {
      error = er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
      goto end;
    }

  db_make_null (&key);
  packed_key_length = OR_VALUE_ALIGNED_SIZE (&key);
  packed_key = (char *) malloc (packed_key_length);
  if (packed_key == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, packed_key_length);
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto end;
    }
  packed_key_length = CAST_BUFLEN (or_pack_mem_value (packed_key, &key, NULL) - packed_key);
  error = __gv_loc_repl.ws_add_to_repl_obj_list (&context->marker_class_oid, packed_key, packed_key_length,
						 rk_digest, REPL_KEY_DIGEST_SIZE, recdes, LC_FLUSH_INSERT, has_index,
						 NULL, 0, false);
  if (error == NO_ERROR && __gv_loc_repl.ws_get_repl_obj_count () >= LA_MAX_UNFLUSHED_REPL_ITEMS)
    {
      error = la_flush_repl_items (true, stats, &context->marker_class_oid);
      if (error == NO_ERROR && __gv_loc_repl.ws_get_repl_obj_count () == 0)
	{
	  /* the flushed objects no longer refer to the pool's records */
	  la_release_oversized_recdes (context);
	}
    }

end:
  free_and_init (packed_key);
  if (rk_descriptor != NULL)
    {
      free_and_init (rk_descriptor);
    }
  db_value_clear (&values[0]);
  AU_RESTORE (au_save);
  /* the record holds its own copy of the text */
  free_and_init (text);

  return error;
}

/*
 * la_add_batch_markers() - queue the markers of the worker's open slave transaction just before it commits
 *   return: NO_ERROR or error code
 *   context(in/out): the worker's apply context; its marker state is left as is for the caller to clear
 *   stats(in/out): statistics of the last task in the transaction
 *
 * Note: a single worker writes one range marker keyed by the last task that applied a row. A task it skipped as
 *       already applied may come after that one, but its LSA may be the key of a list marker an earlier run with
 *       several workers left, and a range marker with the same key would violate the primary key. With several
 *       workers, the ranges the worker remembered are sorted and written up to LA_MARKER_MAX_LSAS_PER_ROW LSAs to
 *       a row as list markers, each row keyed by the last LSA of its last range. A commit is listed by the one
 *       worker that applied it, a range never holds a task that applied nothing or was skipped, and no run lists a
 *       commit it skipped, so the keys do not repeat.
 */
static int
la_add_batch_markers (LA_APPLY_WORKER_CONTEXT * context, LA_STATS * stats)
{
  int error = NO_ERROR;
  int i = 0;

  if (context->batch_has_rows)
    {
      error = la_add_applied_tx_marker (context, &context->batch_upto_lsa, NULL, 0, stats);
    }

  if (error == NO_ERROR && context->batch_range_count > 1)
    {
      qsort (context->batch_ranges, context->batch_range_count, sizeof (LA_LSA_RANGE), la_lsa_range_compare);
    }

  while (error == NO_ERROR && i < context->batch_range_count)
    {
      int n = 0;
      int lsas = 0;

      /* a range takes two LSAs of the row, one commit one */
      while (i + n < context->batch_range_count)
	{
	  const LA_LSA_RANGE *range = &context->batch_ranges[i + n];
	  int need = LSA_EQ (&range->first, &range->last) ? 1 : 2;

	  if (lsas + need > LA_MARKER_MAX_LSAS_PER_ROW)
	    {
	      break;
	    }
	  lsas += need;
	  n++;
	}

      error = la_add_applied_tx_marker (context, &context->batch_ranges[i + n - 1].last, &context->batch_ranges[i], n,
					stats);
      i += n;
    }

  return error;
}

/*
 * la_delete_applied_tx_markers() - delete markers of this copied log, in the caller's open transaction
 *   return: error code, or the number of rows deleted
 *   upto_lsa(in): delete at most LA_MAX_MARKER_DELETE_ROWS at or below it; NULL deletes the entire copied log
 *
 * Note: does not commit. The coordinator deletes one batch in the transaction that stores committed_lsa.
 *       Reinitialization passes NULL and must remove all old markers before the new stream can be applied.
 */
static int
la_delete_applied_tx_markers (const LOG_LSA * upto_lsa)
{
  char query_buf[LA_QUERY_BUF_SIZE];
  DB_VALUE in_value[5];
  int in_value_count = 1;
  int res;

  assert (la_Info.stream_id > 0);
  db_make_bigint (&in_value[0], la_Info.stream_id);

  if (upto_lsa == NULL)
    {
      snprintf (query_buf, sizeof (query_buf), "DELETE FROM [%s] WHERE stream_id = ?;", LA_APPLIED_TX_MARKER_NAME);
    }
  else
    {
      snprintf (query_buf, sizeof (query_buf),
		"DELETE FROM [%s] WHERE stream_id = ? "
		"AND (commit_pageid < ? OR (commit_pageid = ? AND commit_offset <= ?)) LIMIT ?;",
		LA_APPLIED_TX_MARKER_NAME);
      db_make_bigint (&in_value[1], upto_lsa->pageid);
      db_make_bigint (&in_value[2], upto_lsa->pageid);
      db_make_int (&in_value[3], upto_lsa->offset);
      db_make_int (&in_value[4], LA_MAX_MARKER_DELETE_ROWS);
      in_value_count = 5;
    }

  res = la_update_query_execute_with_values (query_buf, in_value_count, &in_value[0], true);

  db_value_clear (&in_value[0]);

  return res;
}

static bool
la_ignore_on_error (int errid)
{
  assert_release (errid != NO_ERROR);

  return sysprm_find_err_in_integer_list (PRM_ID_HA_APPLYLOGDB_IGNORE_ERROR_LIST, errid);
}

/*
 * la_restart_on_bulk_flush_error() -
 *   return: whether to restart or not for a given error
 *
 * Note:
 *     this function is essentially the same as
 *     la_retry_on_error but it is used when checking
 *     error while bulk flushing
 */
static bool
la_restart_on_bulk_flush_error (int errid)
{
  if (la_ignore_on_error (errid))
    {
      return false;
    }

  return la_retry_on_error (errid);
}

static bool
la_retry_on_error (int errid)
{
  assert_release (errid != NO_ERROR);

  if (LA_RETRY_ON_ERROR (errid))
    {
      return true;
    }

  return sysprm_find_err_in_integer_list (PRM_ID_HA_APPLYLOGDB_RETRY_ERROR_LIST, errid);
}

/*
 * la_init_cache_pb() - initialize the cache page buffer area
 *   return: the allocated pointer to a cache page buffer
 *
 * Note:
 */
static LA_CACHE_PB *
la_init_cache_pb (void)
{
  LA_CACHE_PB *cache_pb;

  cache_pb = (LA_CACHE_PB *) malloc (DB_SIZEOF (LA_CACHE_PB));
  if (cache_pb == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, DB_SIZEOF (LA_CACHE_PB));
      return NULL;
    }

  cache_pb->hash_table = NULL;
  cache_pb->log_buffer = NULL;
  cache_pb->num_buffers = 0;
  cache_pb->buffer_area = NULL;
  pthread_mutex_init (&cache_pb->mutex, NULL);

  return (cache_pb);
}

/*
 * log_pageid_hash() - hash a LOG_PAGEID key
 *   return: hash value
 *   key(in): void pointer to LOG_PAGEID key to hash
 *   ht_size(in): size of hash table
 */
static unsigned int
log_pageid_hash (const void *key, unsigned int htsize)
{
  assert (key != NULL);

  if ((*(const LOG_PAGEID *) key) == LOGPB_HEADER_PAGE_ID)
    {
      return 0;
    }

  assert ((*(const LOG_PAGEID *) key) >= 0);

  return (*(const LOG_PAGEID *) key) % htsize;
}

/*
 * la_init_cache_log_buffer() - Initialize the cache log buffer area of
 *                                a cache page buffer
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 *   cache_pb : cache page buffer pointer
 *   slb_cnt : the # of cache log buffers per cache page buffer
 *   slb_size : size of CACHE_LOG_BUFFER
 *
 * Note:
 *         : allocate the cache page buffer area
 *         : the size of page buffer area is determined after reading the
 *           log header, so we split the "initialize" and "allocate" phase.
 */
static int
la_init_cache_log_buffer (LA_CACHE_PB * cache_pb, int slb_cnt, int slb_size)
{
  int error = NO_ERROR;

  error = la_expand_cache_log_buffer (cache_pb, slb_cnt, slb_size);
  if (error != NO_ERROR)
    {
      return error;
    }

  cache_pb->hash_table =
    mht_create ("log applier cache log buffer hash table", cache_pb->num_buffers * 8, log_pageid_hash,
		mht_compare_logpageids_are_equal);
  if (cache_pb->hash_table == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, cache_pb->num_buffers * 8);
      error = ER_OUT_OF_VIRTUAL_MEMORY;
    }

  return error;
}

static int
la_fetch_log_hdr (LA_ACT_LOG * act_log)
{
  int error = NO_ERROR;

  error = la_log_io_read (act_log->path, act_log->log_vdes, (void *) act_log->hdr_page, 0, act_log->db_logpagesize);
  if (error != NO_ERROR)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_READ, 3, 0, 0, act_log->path);
      return ER_LOG_READ;
    }

  act_log->log_hdr = (LOG_HEADER *) (act_log->hdr_page->area);

  return error;
}

/*
 * la_open_active_log () - open the active log, waiting until copylogdb creates it
 *   return: NO_ERROR, or ER_LOG_MOUNT_FAIL if the applier is shut down while waiting
 *   act_log(in/out): act_log->path is the file to open, act_log->log_vdes gets the descriptor
 */
static int
la_open_active_log (LA_ACT_LOG * act_log)
{
  int error = NO_ERROR;

  do
    {
      act_log->log_vdes = fileio_open (act_log->path, O_RDONLY, 0);
      if (act_log->log_vdes == NULL_VOLDES)
	{
	  er_log_debug (ARG_FILE_LINE, "Active log file(%s) is not exist. waiting...", act_log->path);
	  /* TODO: is it error? */
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_MOUNT_FAIL, 1, act_log->path);
	  error = ER_LOG_MOUNT_FAIL;

	  LA_SLEEP (0, 200 * 1000);
	}
      else
	{
	  error = NO_ERROR;
	  break;
	}
    }
  while (la_applier_need_shutdown == false);

  return error;
}

/*
 * la_is_active_log_replaced () - whether the path no longer names the file opened as the active log
 *   return: true if the file was removed or another file took the path
 *   act_log(in): act_log->log_vdes is the opened file, act_log->path its path
 *
 * Note: copylogdb removes an active log whose header page is only formatted and creates a new one at the same path.
 *       A descriptor opened before the removal never sees the new header.
 */
static bool
la_is_active_log_replaced (const LA_ACT_LOG * act_log)
{
  struct stat opened_stat, path_stat;

  if (fstat (act_log->log_vdes, &opened_stat) != 0)
    {
      return false;
    }
  if (stat (act_log->path, &path_stat) != 0)
    {
      return true;
    }
  return opened_stat.st_dev != path_stat.st_dev || opened_stat.st_ino != path_stat.st_ino;
}

static int
la_find_log_pagesize (LA_ACT_LOG * act_log, const char *logpath, const char *dbname, bool check_charset)
{
  int error = NO_ERROR;

  /* set active log name */
  fileio_make_log_active_name (act_log->path, logpath, dbname);

  /* read active log file to get the io page size */
  /* wait until act_log is opened */
  error = la_open_active_log (act_log);
  if (error != NO_ERROR)
    {
      return error;
    }

  act_log->hdr_page = (LOG_PAGE *) malloc (LA_DEFAULT_LOG_PAGE_SIZE);
  if (act_log->hdr_page == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, LA_DEFAULT_LOG_PAGE_SIZE);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  do
    {
      error =
	la_log_io_read (act_log->path, act_log->log_vdes, (char *) act_log->hdr_page, 0, LA_DEFAULT_LOG_PAGE_SIZE);
      if (error != NO_ERROR)
	{
	  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_READ, 3, 0, 0, act_log->path);
	  return error;
	}

      act_log->log_hdr = (LOG_HEADER *) act_log->hdr_page->area;

      /* check mark will deleted */
      if (act_log->log_hdr->mark_will_del == true)
	{
	  LA_SLEEP (3, 0);

	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_MOUNT_FAIL, 1, act_log->path);
	  return ER_LOG_MOUNT_FAIL;
	}

      /* check if the log header is valid */
      if (strncmp (act_log->log_hdr->magic, CUBRID_MAGIC_LOG_ACTIVE, CUBRID_MAGIC_MAX_LENGTH) != 0)
	{
	  /* The active log is formatting by the copylogdb. */
	  er_log_debug (ARG_FILE_LINE, "Active log file(%s) isn't prepared. waiting...", act_log->path);

	  LA_SLEEP (0, 200 * 1000);

	  if (la_is_active_log_replaced (act_log))
	    {
	      /* copylogdb removed this file because its header page was only formatted. Open the new one. */
	      er_log_debug (ARG_FILE_LINE, "Active log file(%s) was replaced. opening it again...", act_log->path);
	      fileio_close (act_log->log_vdes);
	      act_log->log_vdes = NULL_VOLDES;

	      error = la_open_active_log (act_log);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	    }
	  continue;
	}

      /* The active log header is corrupted. */
      if (act_log->log_hdr->prefix_name[0] != '\0'
	  && strncmp (act_log->log_hdr->prefix_name, dbname, strlen (dbname)) != 0)
	{
	  la_applier_need_shutdown = true;

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, 0);
	  return ER_LOG_PAGE_CORRUPTED;
	}
      else if (check_charset && act_log->log_hdr->db_charset != lang_charset ())
	{
	  char err_msg[ERR_MSG_SIZE];

	  la_applier_need_shutdown = true;
	  snprintf_dots_truncate (err_msg, sizeof (err_msg) - 1,
				  "Active log file(%s) charset is not valid (%s), expecting %s.",
				  act_log->path, lang_charset_cubrid_name ((INTL_CODESET) act_log->log_hdr->db_charset),
				  lang_charset_cubrid_name (lang_charset ()));

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOC_INIT, 1, err_msg);
	  return ER_LOC_INIT;
	}
      else
	{
	  error = NO_ERROR;
	  break;
	}
    }
  while (la_applier_need_shutdown == false);

  if (error != NO_ERROR)
    {
      return error;
    }

  act_log->db_iopagesize = act_log->log_hdr->db_iopagesize;
  act_log->db_logpagesize = act_log->log_hdr->db_logpagesize;
  /* check iopage size is valid */
  if (act_log->db_logpagesize < IO_MIN_PAGE_SIZE || act_log->db_logpagesize > IO_MAX_PAGE_SIZE)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, 0);
      return ER_LOG_PAGE_CORRUPTED;
    }
  else if (act_log->db_logpagesize > LA_DEFAULT_LOG_PAGE_SIZE)
    {
      act_log->hdr_page = (LOG_PAGE *) realloc (act_log->hdr_page, act_log->db_logpagesize);
      act_log->log_hdr = (LOG_HEADER *) act_log->hdr_page->area;
    }

  return error;
}

static bool
la_apply_pre (void)
{
  LSA_COPY (&la_Info.final_lsa, &la_Info.committed_lsa);

  return true;
}

/*
 * la_does_page_exist() - check whether page is exist
 *   return: page location, LA_PAGE_DOESNOT_EXIST, or a negative pin-list error
 *     pageid(in): the target page id
 *
 * Note
 */
static int
la_does_page_exist (LOG_PAGEID pageid)
{
  LA_CACHE_BUFFER *log_buffer;
  int log_exist = LA_PAGE_DOESNOT_EXIST;
  int error = NO_ERROR;

  log_buffer = la_get_page_buffer (pageid, &error);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (log_buffer != NULL)
    {
      if (log_buffer->pageid == pageid && log_buffer->logpage.hdr.logical_pageid == pageid
	  && log_buffer->logpage.hdr.offset > NULL_OFFSET)
	{
	  log_exist = log_buffer->in_archive ? LA_PAGE_EXST_IN_ARCHIVE_LOG : LA_PAGE_EXST_IN_ACTIVE_LOG;

	  la_release_page_buffer (pageid);
	}
      else
	{
	  la_invalidate_page_buffer (log_buffer);
	}
    }

  return log_exist;
}

/*
 * la_init_repl_lists() - Initialize the replication lists
 *   return: NO_ERROR or error code
 *   need_realloc : yes when realloc
 *
 * Note:
 *         repl_lists is an array of replication items to be applied.
 *         We maintain repl_lists for a transaction.
 *         This function initialize the repl_list.
 */
static int
la_init_repl_lists (bool need_realloc)
{
  int i, j;
  int error = NO_ERROR;

  if (need_realloc == false)
    {
      la_Info.repl_lists = (LA_APPLY **) malloc ((DB_SIZEOF (LA_APPLY *) * LA_REPL_LIST_COUNT));
      la_Info.repl_cnt = LA_REPL_LIST_COUNT;
      la_Info.cur_repl = 0;
      j = 0;
    }
  else
    {
      la_Info.repl_lists = (LA_APPLY **)
	realloc (la_Info.repl_lists, (DB_SIZEOF (LA_APPLY *) * (LA_REPL_LIST_COUNT + la_Info.repl_cnt)));
      j = la_Info.repl_cnt;
      la_Info.repl_cnt += LA_REPL_LIST_COUNT;
    }

  if (la_Info.repl_lists == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      DB_SIZEOF (LA_APPLY *) * (LA_REPL_LIST_COUNT + la_Info.repl_cnt));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (i = j; i < la_Info.repl_cnt; i++)
    {
      la_Info.repl_lists[i] = (LA_APPLY *) malloc (DB_SIZEOF (LA_APPLY));
      if (la_Info.repl_lists[i] == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, DB_SIZEOF (LA_APPLY));
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  break;
	}
      la_Info.repl_lists[i]->tranid = 0;
      la_Info.repl_lists[i]->slot_index = i;
      la_Info.repl_lists[i]->num_items = 0;
      la_Info.repl_lists[i]->is_long_trans = false;
      la_Info.repl_lists[i]->has_statement = false;
      la_Info.repl_lists[i]->need_oos_rebuild = false;
      la_Info.repl_lists[i]->oos_rebuild_attrid = NULL_ATTRID;
      LSA_SET_NULL (&la_Info.repl_lists[i]->start_lsa);
      LSA_SET_NULL (&la_Info.repl_lists[i]->last_lsa);
      la_Info.repl_lists[i]->head = NULL;
      la_Info.repl_lists[i]->tail = NULL;
      LSA_SET_NULL (&la_Info.repl_lists[i]->last_sysop_fragment_lsa);
    }

  if (error != NO_ERROR)
    {
      for (j = 0; j < i; j++)
	{
	  free_and_init (la_Info.repl_lists[i]);
	}
      free_and_init (la_Info.repl_lists);
      return error;
    }

  /* the first allocation also comes through need_realloc (realloc of NULL), so create the index when it is missing */
  if (need_realloc == false || la_Apply_slot_of == NULL)
    {
      error = la_reset_apply_slot_index ();
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  return la_reserve_free_apply_slots (la_Info.repl_cnt);
}

/*
 * la_is_repl_lists_empty() -
 *
 *   return: whether repl_lists is empty or not
 */
static bool
la_is_repl_lists_empty ()
{
  int i;

  for (i = 0; i < la_Info.cur_repl; i++)
    {
      if (la_Info.repl_lists[i]->num_items > 0)
	{
	  return false;
	}
    }
  return true;
}

/*
 * la_has_unfinished_read() - whether a transaction has replication items read but not its COMMIT yet
 *   return: true when such a transaction is open
 *
 * Note: Unlike la_is_repl_lists_empty, the transactions whose COMMIT was read count as finished, though their
 *       items stay in the lists until a worker applies them.
 */
static bool
la_has_unfinished_read (void)
{
  int i;

  for (i = 0; i < la_Info.cur_repl; i++)
    {
      if (la_Info.repl_lists[i]->num_items > 0 && !la_Info.repl_lists[i]->commit_read)
	{
	  return true;
	}
    }

  return false;
}

/*
 * la_find_apply_list() - return the apply list for the target
 *                             transaction id
 *   return: pointer to the target apply list
 *   tranid(in): the target transaction id
 *
 * Note:
 */
static LA_APPLY *
la_find_apply_list (int tranid)
{
  LA_APPLY *apply;

  if (la_Apply_slot_of == NULL)
    {
      return NULL;
    }

  apply = (LA_APPLY *) mht_get (la_Apply_slot_of, &tranid);
  assert (apply == NULL || (apply->tranid == tranid && apply->slot_index >= 0 && apply->slot_index < la_Info.cur_repl
			    && la_Info.repl_lists[apply->slot_index] == apply));

  return apply;
}

/*
 * la_take_apply_slot() - give a slot position to a transaction and record it in the lookup index
 *   return: the slot, or NULL with ER_OUT_OF_VIRTUAL_MEMORY when the index cannot grow (the slot stays free)
 *   index(in): position in la_Info.repl_lists whose slot is free
 *   tranid(in): the transaction id
 */
static LA_APPLY *
la_take_apply_slot (int index, int tranid)
{
  LA_APPLY *apply = la_Info.repl_lists[index];

  assert (la_Apply_slot_of != NULL);
  assert (apply->tranid == 0 && apply->slot_index == index);

  apply->tranid = tranid;
  apply->commit_read = false;
  if (mht_put (la_Apply_slot_of, &apply->tranid, apply) == NULL)
    {
      apply->tranid = 0;
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int));
	}
      return NULL;
    }

  return apply;
}

/*
 * la_release_apply_slot() - free a repl_lists slot for reuse and drop it from the lookup index
 *   apply(in): the slot; a slot that is already free, or memory that is not a repl_lists slot, is left alone
 */
static void
la_release_apply_slot (LA_APPLY * apply)
{
  if (apply->tranid == 0)
    {
      return;
    }

  /* a detached SYSOP fragment shares its outer transaction's tranid, so it finds the outer slot, not itself */
  if (la_Apply_slot_of != NULL && mht_get (la_Apply_slot_of, &apply->tranid) == apply)
    {
      (void) mht_rem (la_Apply_slot_of, &apply->tranid, NULL, NULL);
      assert (la_Apply_free_count < la_Apply_free_capacity);
      la_Apply_free_slots[la_Apply_free_count++] = apply->slot_index;
    }

  apply->tranid = 0;
}

/*
 * la_reset_apply_slot_index() - forget every slot position, when the repl_lists array is allocated again
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY when the hash table cannot be created
 */
static int
la_reset_apply_slot_index (void)
{
  la_Apply_free_count = 0;

  if (la_Apply_slot_of != NULL)
    {
      return (mht_clear (la_Apply_slot_of, NULL, NULL) == NO_ERROR) ? NO_ERROR : ER_FAILED;
    }

  la_Apply_slot_of = mht_create ("log applier apply slots", LA_REPL_LIST_COUNT * 4, mht_numhash,
				 mht_compare_ints_are_equal);
  if (la_Apply_slot_of == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid () != NO_ERROR ? er_errid () : ER_OUT_OF_VIRTUAL_MEMORY;
    }

  return NO_ERROR;
}

/*
 * la_reserve_free_apply_slots() - size the free-slot stack for every position of repl_lists
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 *   capacity(in): la_Info.repl_cnt
 */
static int
la_reserve_free_apply_slots (int capacity)
{
  int *slots;

  if (capacity <= la_Apply_free_capacity)
    {
      return NO_ERROR;
    }

  slots = (int *) realloc (la_Apply_free_slots, sizeof (int) * capacity);
  if (slots == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (int) * capacity);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  la_Apply_free_slots = slots;
  la_Apply_free_capacity = capacity;

  return NO_ERROR;
}

/*
 * la_final_apply_slot_index() - release the lookup index, when repl_lists is released
 */
static void
la_final_apply_slot_index (void)
{
  if (la_Apply_slot_of != NULL)
    {
      mht_destroy (la_Apply_slot_of);
      la_Apply_slot_of = NULL;
    }
  if (la_Apply_free_slots != NULL)
    {
      free_and_init (la_Apply_free_slots);
    }
  la_Apply_free_count = 0;
  la_Apply_free_capacity = 0;
}

/*
 * la_add_apply_list() - return the apply list for the target
 *                             transaction id
 *   return: pointer to the target apply list
 *   tranid(in): the target transaction id
 *
 * Note:
 *     When we apply the transaction logs to the slave, we have to take them
 *     in turns of commit order.
 *     So, each slave maintains the apply list per transaction.
 *     And an apply list has one or more replication item.
 *     When the APPLY thread meets the "LOG COMMIT" record, it finds out
 *     the apply list of the target transaction, and apply the replication
 *     items to the slave orderly.
 */
static LA_APPLY *
la_add_apply_list (int tranid)
{
  int free_index = -1;
  LA_APPLY *find_apply = NULL;

  find_apply = la_find_apply_list (tranid);
  if (find_apply != NULL)
    {
      return find_apply;
    }

  /* not matched, but a slot below cur_repl is free */
  if (la_Apply_free_count > 0)
    {
      LA_APPLY *apply;

      free_index = la_Apply_free_slots[--la_Apply_free_count];
      apply = la_take_apply_slot (free_index, tranid);
      if (apply == NULL)
	{
	  la_Apply_free_slots[la_Apply_free_count++] = free_index;
	}
      return apply;
    }

  /* not matched, no free space */
  if (la_Info.cur_repl == la_Info.repl_cnt)
    {
      /* array is full --> realloc */
      if (la_init_repl_lists (true) == NO_ERROR)
	{
	  la_Info.cur_repl++;
	  return la_take_apply_slot (la_Info.cur_repl - 1, tranid);
	}
      return NULL;
    }

  /* mot matched, no free space, array is not full */
  la_Info.cur_repl++;
  return la_take_apply_slot (la_Info.cur_repl - 1, tranid);
}

/* LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT for la_log_copy_fromlog: the page read before is copied and no longer
 * used, so the fix this function took on it is released once the next page is fixed. The caller's page, fixed
 * before the call and still used by the caller, is never released here. */
#define LA_LOG_COPY_ADVANCE(result, offset, pageid, pgptr, fixed_pageid) \
  do { \
    LOG_PAGEID prev_pageid_ = (pageid); \
    LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (result, 0, offset, pageid, pgptr); \
    if ((pageid) != prev_pageid_) { \
      if ((fixed_pageid) != NULL_PAGEID) { \
        la_release_page_buffer (fixed_pageid); \
        (fixed_pageid) = NULL_PAGEID; \
      } \
      if ((pgptr) != NULL) { \
        (fixed_pageid) = (pageid); \
      } \
    } \
  } while (0)

/*
 * la_log_copy_fromlog() - copy a portion of the log
 *   return: NO_ERROR or page-read error; the output is incomplete on error
 *   rec_type(out)
 *   area: Area where the portion of the log is copied.
 *               (Set as a side effect)
 *   length(in/out): the length to copy (type change PGLENGTH -> int) (in) and the length - 2 bytes when reading rec_type like REC_HOME otherwise length (out)
 *   log_pageid: log page identifier of the log data to copy
 *               (May be set as a side effect)
 *   log_offset: log offset within the log page of the log data to copy
 *               (May be set as a side effect)
 *   log_pgptr: the buffer containing the log page
 *               (May be set as a side effect)
 *
 * Note:
 *   Copy "length" bytes of the log starting at log_pageid,
 *   log_offset onto the given area.
 *
 *   area is set as a side effect.
 *   log_pageid, log_offset, and log_pgptr are set as a side effect.
 */
static int
la_log_copy_fromlog (char *rec_type, char *area, int *length, LOG_PAGEID log_pageid, PGLENGTH log_offset,
		     LOG_PAGE * log_pgptr)
{
  int rec_length = (int) sizeof (INT16);
  int copy_length;		/* Length to copy into area */
  int t_length;			/* target length */
  int area_offset = 0;		/* The area offset */
  int error = NO_ERROR;
  LOG_PAGE *pg;
  LOG_PAGEID fixed_pageid = NULL_PAGEID;	/* the page this function fixed last and still holds */

  pg = log_pgptr;

  /* filter the record type */
  /* NOTES : in case of overflow page, we don't need to fetch the rectype */
  while (rec_type != NULL && rec_length > 0)
    {
      LA_LOG_COPY_ADVANCE (error, log_offset, log_pageid, pg, fixed_pageid);
      if (pg == NULL)
	{
	  goto end;
	}

      copy_length = ((log_offset + rec_length <= LA_LOGAREA_SIZE) ? rec_length : LA_LOGAREA_SIZE - log_offset);
      memcpy (rec_type + area_offset, (char *) (pg)->area + log_offset, copy_length);
      rec_length -= copy_length;
      area_offset += copy_length;
      log_offset += copy_length;
      *length = *length - DB_SIZEOF (INT16);
    }

  area_offset = 0;
  t_length = *length;

  /* The log data is not contiguous */
  while (t_length > 0)
    {
      LA_LOG_COPY_ADVANCE (error, log_offset, log_pageid, pg, fixed_pageid);
      if (pg == NULL)
	{
	  goto end;
	}
      copy_length = ((log_offset + t_length <= LA_LOGAREA_SIZE) ? t_length : LA_LOGAREA_SIZE - log_offset);
      memcpy (area + area_offset, (char *) (pg)->area + log_offset, copy_length);
      t_length -= copy_length;
      area_offset += copy_length;
      log_offset += copy_length;
    }

end:
  if (fixed_pageid != NULL_PAGEID)
    {
      la_release_page_buffer (fixed_pageid);
    }

  return error;
}

static LA_ITEM *
la_new_repl_item (LOG_LSA * lsa, LOG_LSA * target_lsa)
{
  LA_ITEM *item;

  item = (LA_ITEM *) malloc (DB_SIZEOF (LA_ITEM));
  if (item == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, DB_SIZEOF (LA_ITEM));
      return NULL;
    }

  item->log_type = -1;
  item->item_type = -1;
  item->class_name = NULL;
  item->db_user = NULL;
  item->ha_sys_prm = NULL;
  LSA_COPY (&item->lsa, lsa);
  LSA_COPY (&item->target_lsa, target_lsa);

  db_make_null (&item->key);
  item->packed_key_value_length = 0;
  item->packed_key_value = NULL;
  item->rk_metadata = NULL;
  item->rk_metadata_length = 0;
  item->packed_prior_value_length = 0;
  item->packed_prior_value = NULL;
  item->serial_issue = false;
  item->worker_made = la_Item_free_deferred;
  item->charged_bytes = 0;
  item->oos_attrid = NULL_ATTRID;

  item->next = NULL;
  item->prev = NULL;

  return item;
}

/*
 * la_add_repl_item() - add the replication item into the apply list
 *   return: NO_ERROR or error code
 *   apply(in/out): log apply list
 *   lsa(in): the target LSA of the log
 *
 * Note:
 */
static void
la_add_repl_item (LA_APPLY * apply, LA_ITEM * item)
{
  assert (apply);
  assert (item);

  item->next = NULL;
  item->prev = apply->tail;

  if (apply->tail)
    {
      apply->tail->next = item;
    }
  else
    {
      apply->head = item;
    }
  apply->tail = item;

  apply->num_items++;
  return;
}

static DB_VALUE *
la_get_item_pk_value (LA_ITEM * item)
{
  assert (item != NULL);

  if (item->log_type == LOG_REPLICATION_DATA && DB_IS_NULL (&item->key))
    {
      /* unpack pk image to construct DB_VALUE on demand */
      assert (item->packed_key_value != NULL && item->packed_key_value_length > 0);

      or_unpack_mem_value (item->packed_key_value, &item->key);

      assert (DB_VALUE_TYPE (&item->key) != DB_TYPE_NULL);
    }

  /* statement replication or key was already unpacked */
  return &item->key;
}

/*
 * la_clear_repl_item_key() - release the key of a replication item
 *   return: none
 *   item(in/out): the item being freed
 *
 * Note:
 *   key is the primary key of a data item or the statement text of a statement item. A statement item is
 *   built on the coordinator and freed on a worker, and db_private_alloc and db_private_free use a different
 *   allocator on each. So the text is taken with or_unpack_string_alloc, which uses malloc, and freed here with
 *   free_and_init, not through pr_clear_value. A data item's key is unpacked and freed on the same worker, so
 *   pr_clear_value is safe for it.
 */
static void
la_clear_repl_item_key (LA_ITEM * item)
{
  if (item->log_type == LOG_REPLICATION_STATEMENT && DB_VALUE_TYPE (&item->key) == DB_TYPE_VARCHAR)
    {
      char *stmt_text = (char *) db_get_string (&item->key);

      if (stmt_text != NULL)
	{
	  free_and_init (stmt_text);
	}

      db_make_null (&item->key);
      return;
    }

  pr_clear_value (&item->key);
}

/*
 * la_copy_serial_prior_value () - keep the packed value a _db_serial write-back replaced
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 *   item(in/out): its packed_prior_value stays NULL for a record that carries no value; serial_issue is set for a
 *                 record that carries the issue marker
 *   ptr(in): the end of the packed key
 *   end(in): the end of the record
 *
 * Note: see LOG_REPL_SERIAL_PRIOR_VALUE_MAGIC for the layout. PTR_ALIGN is not used: debug builds zero
 *       the padding it skips, which may lie past the end of the record.
 */
static int
la_copy_serial_prior_value (LA_ITEM * item, char *ptr, const char *end)
{
  int magic, prior_len;

  ptr = (char *) DB_ALIGN ((UINTPTR) ptr, INT_ALIGNMENT);
  if (ptr + 2 * OR_INT_SIZE > end)
    {
      return NO_ERROR;
    }
  ptr = or_unpack_int (ptr, &magic);
  if (magic == LOG_REPL_SERIAL_ISSUE_MAGIC)
    {
      item->serial_issue = true;
      return NO_ERROR;
    }
  if (magic != LOG_REPL_SERIAL_PRIOR_VALUE_MAGIC)
    {
      return NO_ERROR;
    }
  ptr = or_unpack_int (ptr, &prior_len);
  ptr = (char *) DB_ALIGN ((UINTPTR) ptr, MAX_ALIGNMENT);
  if (prior_len <= 0 || ptr + prior_len > end)
    {
      return NO_ERROR;
    }

  item->packed_prior_value = (char *) malloc (prior_len);
  if (item->packed_prior_value == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) prior_len);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memcpy (item->packed_prior_value, ptr, prior_len);
  item->packed_prior_value_length = prior_len;

  return NO_ERROR;
}

/*
 * la_unpack_repl_string() - unpack a replication string without hiding allocation failure as SQL NULL
 *   ptr(in/out): packed input, advanced past the string
 *   value(out): allocated string, or NULL for an encoded NULL
 *   return: NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 */
static int
la_unpack_repl_string (char **ptr, char **value)
{
  bool is_null = OR_GET_INT (*ptr) == -1;

  *ptr = or_unpack_string_alloc (*ptr, value);
  if (!is_null && *value == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  return NO_ERROR;
}

static LA_ITEM *
la_make_repl_item (LOG_PAGE * log_pgptr, int log_type, int tranid, LOG_LSA * lsa)
{
  int error = NO_ERROR;
  LA_ITEM *item = NULL;
  LOG_REC_REPLICATION *repl_log;
  LOG_PAGE *repl_log_pgptr;
  PGLENGTH offset;
  LOG_PAGEID pageid;
  int length;			/* type change PGLENGTH -> int */
  char *ptr;

  char *str_value;
  char *area;
  char *area_end;
  int metadata_magic;
  bool has_oos_metadata = false;

  repl_log_pgptr = log_pgptr;
  pageid = lsa->pageid;
  offset = DB_SIZEOF (LOG_RECORD_HEADER) + lsa->offset;
  length = DB_SIZEOF (LOG_REC_REPLICATION);

  LA_LOG_READ_ALIGN (error, offset, pageid, repl_log_pgptr);
  if (error != NO_ERROR)
    {
      return NULL;
    }

  LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, length, offset, pageid, repl_log_pgptr);
  if (error != NO_ERROR)
    {
      return NULL;
    }

  repl_log = (LOG_REC_REPLICATION *) ((char *) repl_log_pgptr->area + offset);
  offset += length;
  length = repl_log->length;

  LA_LOG_READ_ALIGN (error, offset, pageid, repl_log_pgptr);
  if (error != NO_ERROR)
    {
      return NULL;
    }

  area = (char *) malloc (length);
  if (area == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) length);
      return NULL;
    }

  error = la_log_copy_fromlog (NULL, area, &length, pageid, offset, repl_log_pgptr);
  if (error != NO_ERROR)
    {
      goto error_return;
    }
  area_end = area + length;

  item = la_new_repl_item (lsa, &repl_log->lsa);
  if (item == NULL)
    {
      goto error_return;
    }
  item->log_type = log_type;

  switch (log_type)
    {
    case LOG_REPLICATION_DATA:
      {
	const char *class_name, *key_bytes, *metadata;
	size_t class_name_size;

	if (!repl_key_unpack_log (area, length, &class_name, &key_bytes, &item->packed_key_value_length,
				  &metadata, &item->rk_metadata_length))
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		    "Invalid replication-key metadata in data log.");
	    goto error_return;
	  }
	if (metadata == NULL)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		    "Data log without a replication-key digest: it was written by a master that does not log "
		    "the replication key. Upgrade the master first, then replicate from a log it wrote after "
		    "the upgrade.");
	    goto error_return;
	  }

	/* malloc, as or_unpack_string_alloc () for the other log types: la_free_repl_item () frees it with free () */
	class_name_size = strlen (class_name) + 1;
	item->class_name = (char *) malloc (class_name_size);
	if (item->class_name == NULL)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, class_name_size);
	    goto error_return;
	  }
	memcpy (item->class_name, class_name, class_name_size);

	item->packed_key_value = (char *) malloc (item->packed_key_value_length + item->rk_metadata_length);
	if (item->packed_key_value == NULL)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		    (size_t) (item->packed_key_value_length + item->rk_metadata_length));
	    goto error_return;
	  }

	memcpy (item->packed_key_value, key_bytes, item->packed_key_value_length);
	item->rk_metadata = item->packed_key_value + item->packed_key_value_length;
	memcpy (item->rk_metadata, metadata, item->rk_metadata_length);

	if (strcasecmp (item->class_name, CT_SERIAL_NAME) == 0)
	  {
	    /* a _db_serial write-back appends its prior value after the RK digest */
	    if (la_copy_serial_prior_value (item, (char *) metadata + item->rk_metadata_length, area + length)
		!= NO_ERROR)
	      {
		goto error_return;
	      }
	  }

	if (REPL_IS_OOS_RCVINDEX (repl_log->rcvindex))
	  {
	    /* typed OOS records carry magic + attrid right after the RK digest; older ones end at the digest */
	    const char *trailer = metadata + item->rk_metadata_length;

	    if (area_end - trailer >= 2 * OR_INT_SIZE)
	      {
		(void) or_unpack_int ((char *) trailer, &metadata_magic);
		if (metadata_magic == REPL_OOS_METADATA_MAGIC)
		  {
		    (void) or_unpack_int ((char *) trailer + OR_INT_SIZE, &item->oos_attrid);
		    has_oos_metadata = true;
		  }
	      }

	    if ((has_oos_metadata && item->oos_attrid == NULL_ATTRID)
		|| (!has_oos_metadata && repl_log->rcvindex == RVREPL_INTERNAL_LOB_INSERT))
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, pageid);
		goto error_return;
	      }
	  }

	item->item_type = repl_log->rcvindex;
      }
      break;

    case LOG_REPLICATION_STATEMENT:
      ptr = or_unpack_int (area, &item->item_type);
      error = la_unpack_repl_string (&ptr, &item->class_name);
      if (error != NO_ERROR)
	{
	  goto error_return;
	}
      error = la_unpack_repl_string (&ptr, &str_value);
      if (error != NO_ERROR)
	{
	  goto error_return;
	}
      db_make_string (&item->key, str_value);
      item->key.need_clear = false;
      error = la_unpack_repl_string (&ptr, &item->db_user);
      if (error != NO_ERROR)
	{
	  goto error_return;
	}
      error = la_unpack_repl_string (&ptr, &item->ha_sys_prm);
      if (error != NO_ERROR)
	{
	  goto error_return;
	}

      break;

    default:
      /* unknown log type */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      goto error_return;
    }

  la_charge_repl_item (item);

  if (area)
    {
      free_and_init (area);
    }

  return item;

error_return:
  if (area)
    {
      free_and_init (area);
    }

  if (item)
    {
      if (item->class_name != NULL)
	{
	  free_and_init (item->class_name);
	}
      la_clear_repl_item_key (item);

      if (item->db_user != NULL)
	{
	  free_and_init (item->db_user);
	}

      if (item->ha_sys_prm != NULL)
	{
	  free_and_init (item->ha_sys_prm);
	}

      if (item->packed_key_value != NULL)
	{
	  free_and_init (item->packed_key_value);
	}
      item->rk_metadata = NULL;
      item->rk_metadata_length = 0;

      if (item->packed_prior_value != NULL)
	{
	  free_and_init (item->packed_prior_value);
	}

      free_and_init (item);
    }

  return NULL;
}

static void
la_unlink_repl_item (LA_APPLY * apply, LA_ITEM * item)
{
  assert (apply);
  assert (item);

  /* Long transaction case, replication item does not make link */
  if ((item->prev == NULL && apply->head != item) || (item->next == NULL && apply->tail != item))
    {
      return;
    }

  if (item->next)
    {
      item->next->prev = item->prev;
    }
  else
    {
      apply->tail = item->prev;
    }

  if (item->prev)
    {
      item->prev->next = item->next;
    }
  else
    {
      apply->head = item->next;
    }

  if ((--apply->num_items) < 0)
    {
      apply->num_items = 0;
    }

  return;
}

/*
 * la_free_repl_item () - take an item out of its list and free it
 *   apply(in/out): the transaction the item belongs to
 *   item(in): the item; an item a worker read from the log for a long transaction is in no list
 *
 * Note: on a worker, an item the coordinator allocated is handed back to it (la_Item_free_deferred); one the worker
 *       allocated itself (LA_ITEM.worker_made) is freed here.
 */
static void
la_free_repl_item (LA_APPLY * apply, LA_ITEM * item)
{
  assert (apply);
  assert (item);

  la_unlink_repl_item (apply, item);
  la_clear_repl_item_key (item);

  if (la_Item_free_deferred && !item->worker_made)
    {
      /* a worker: hand the item back to the coordinator that allocated it */
      item->next = NULL;
      item->prev = NULL;
      if (la_Item_return_tail == NULL)
	{
	  la_Item_return_head = item;
	}
      else
	{
	  la_Item_return_tail->next = item;
	}
      la_Item_return_tail = item;
      if (++la_Item_return_count >= LA_ITEM_RETURN_GROUP)
	{
	  la_return_items_flush ();
	}
      return;
    }

  la_free_repl_item_memory (item);
}

/*
 * la_malloc_chunk_bytes () - the bytes malloc takes for a request: the request and its size word rounded up to 16
 *                            bytes, at least 32 (glibc on a 64-bit system)
 *   return: 0 when nothing was allocated
 *   size(in): bytes requested
 */
static size_t
la_malloc_chunk_bytes (size_t size)
{
  if (size == 0)
    {
      return 0;
    }

  return MAX ((size_t) 32, (size + sizeof (size_t) + 15) & ~(size_t) 15);
}

/*
 * la_charge_repl_item () - charge a coordinator's new item to la_Item_charged_bytes
 *   item(in/out): the item, with everything it holds allocated
 *
 * Note: an item a worker made is freed by that worker as soon as it is applied and is not charged. The charge is
 *       taken back when the item is freed (la_free_repl_item_memory). One relaxed add per item.
 */
static void
la_charge_repl_item (LA_ITEM * item)
{
  size_t bytes;

  if (item->worker_made)
    {
      return;
    }

  bytes = la_malloc_chunk_bytes (sizeof (LA_ITEM));
  if (item->class_name != NULL)
    {
      bytes += la_malloc_chunk_bytes (strlen (item->class_name) + 1);
    }
  if (item->db_user != NULL)
    {
      bytes += la_malloc_chunk_bytes (strlen (item->db_user) + 1);
    }
  if (item->ha_sys_prm != NULL)
    {
      bytes += la_malloc_chunk_bytes (strlen (item->ha_sys_prm) + 1);
    }
  if (item->packed_key_value != NULL)
    {
      /* the replication key digest is in the same allocation, after the key */
      bytes += la_malloc_chunk_bytes ((size_t) item->packed_key_value_length + item->rk_metadata_length);
    }
  if (item->packed_prior_value != NULL)
    {
      bytes += la_malloc_chunk_bytes ((size_t) item->packed_prior_value_length);
    }
  if (item->log_type == LOG_REPLICATION_STATEMENT && DB_VALUE_TYPE (&item->key) == DB_TYPE_VARCHAR
      && db_get_string (&item->key) != NULL)
    {
      /* the statement text, freed with the key (la_clear_repl_item_key) */
      bytes += la_malloc_chunk_bytes ((size_t) db_get_string_size (&item->key) + 1);
    }

  item->charged_bytes = (unsigned int) bytes;
  la_Item_charged_bytes.fetch_add ((INT64) bytes, std::memory_order_relaxed);
}

/*
 * la_free_repl_item_memory () - free an item already out of its list, and what it holds
 *   item(in): the item; its key is already cleared (la_clear_repl_item_key)
 */
static void
la_free_repl_item_memory (LA_ITEM * item)
{
  if (item->charged_bytes > 0)
    {
      la_Item_charged_bytes.fetch_sub (item->charged_bytes, std::memory_order_relaxed);
    }

  if (item->class_name != NULL)
    {
      free_and_init (item->class_name);
    }

  if (item->db_user != NULL)
    {
      free_and_init (item->db_user);
    }

  if (item->ha_sys_prm != NULL)
    {
      free_and_init (item->ha_sys_prm);
    }

  if (item->packed_key_value != NULL)
    {
      free_and_init (item->packed_key_value);
    }
  item->rk_metadata = NULL;
  item->rk_metadata_length = 0;

  if (item->packed_prior_value != NULL)
    {
      free_and_init (item->packed_prior_value);
    }

  free_and_init (item);
}

/*
 * la_return_items_flush () - hand this worker's spent items to the coordinator
 *
 * Note: one lock for a group; called when a group is full and when the worker ends (la_worker_end_context).
 */
static void
la_return_items_flush (void)
{
  if (la_Item_return_head == NULL)
    {
      return;
    }

  pthread_mutex_lock (&la_Item_returned_mutex);
  la_Item_return_tail->next = la_Item_returned;
  la_Item_returned = la_Item_return_head;
  la_Item_returned_any.store (true, std::memory_order_release);
  pthread_mutex_unlock (&la_Item_returned_mutex);

  la_Item_return_head = NULL;
  la_Item_return_tail = NULL;
  la_Item_return_count = 0;
}

/*
 * la_free_returned_items () - free the items the workers handed back
 *
 * Note: called by the coordinator, which allocated them, when it retires a task and when the applier shuts down.
 */
static void
la_free_returned_items (void)
{
  LA_ITEM *list, *next;

  if (!la_Item_returned_any.load (std::memory_order_acquire))
    {
      return;
    }

  pthread_mutex_lock (&la_Item_returned_mutex);
  list = la_Item_returned;
  la_Item_returned = NULL;
  la_Item_returned_any.store (false, std::memory_order_relaxed);
  pthread_mutex_unlock (&la_Item_returned_mutex);

  for (; list != NULL; list = next)
    {
      next = list->next;
      la_free_repl_item_memory (list);
    }
}

static void
la_free_all_repl_items_except_head (LA_APPLY * apply)
{
  LA_ITEM *item, *next_item;

  assert (apply);

  if (apply->head)
    {
      item = apply->head->next;
    }
  else
    {
      return;
    }

  for (; item; item = next_item)
    {
      next_item = item->next;

      la_free_repl_item (apply, item);
      item = NULL;
    }

  return;
}

static void
la_free_and_add_next_repl_item (LA_APPLY * apply, LA_ITEM * last_item, LOG_LSA * commit_lsa)
{
  LA_ITEM *item, *next_item;

  assert (apply);
  assert (!LSA_ISNULL (commit_lsa));

  if (apply->is_long_trans)
    {
      if (apply->head == NULL && last_item != NULL)
	{
	  la_add_repl_item (apply, last_item);
	}
    }
  else
    {
      for (item = apply->head; (item != NULL) && (LSA_LT (&item->lsa, commit_lsa)); item = next_item)
	{
	  next_item = item->next;

	  la_free_repl_item (apply, item);
	  item = NULL;
	}

      apply->head = item;
    }

  return;
}

static void
la_free_all_repl_items (LA_APPLY * apply)
{
  assert (apply);

  la_free_all_repl_items_except_head (apply);

  if (apply->head)
    {
      la_free_repl_item (apply, apply->head);
    }

  apply->num_items = 0;
  apply->is_long_trans = false;
  apply->has_statement = false;
  apply->need_oos_rebuild = false;
  apply->oos_rebuild_attrid = NULL_ATTRID;
  apply->head = NULL;
  apply->tail = NULL;

  return;
}

static void
la_clear_applied_info (LA_APPLY * apply)
{
  assert (apply);

  la_free_all_repl_items (apply);

  LSA_SET_NULL (&apply->start_lsa);
  LSA_SET_NULL (&apply->last_lsa);
  la_release_apply_slot (apply);

  return;
}

static void
la_clear_all_repl_lists (void)
{
  int i;

  for (i = 0; i < la_Info.cur_repl; i++)
    {
      la_free_repl_items_by_tranid (la_Info.repl_lists[i]->tranid);
    }

  return;
}

/*
 * la_set_repl_log() - insert the replication item into the apply list
 *   return: NO_ERROR or error code
 *   log_pgptr : pointer to the log page
 *   tranid: the target transaction id
 *   lsa  : the target LSA of the log
 *
 * Note:
 *     APPLY thread traverses the transaction log pages, and finds out the
 *     REPLICATION LOG record. If it meets the REPLICATION LOG record,
 *     it adds that record to the apply list for later use.
 *     When the APPLY thread meets the LOG COMMIT record, it applies the
 *     inserted REPLICAION LOG records to the slave.
 */
static int
la_set_repl_log (LOG_PAGE * log_pgptr, int log_type, int tranid, LOG_LSA * lsa)
{
  LA_APPLY *apply;
  LA_ITEM *item = NULL;

  apply = la_find_apply_list (tranid);
  if (apply == NULL)
    {
      er_log_debug (ARG_FILE_LINE, "fail to find out %d transaction in apply list", tranid);
      return NO_ERROR;
    }

  if (log_type == LOG_REPLICATION_STATEMENT)
    {
      apply->has_statement = true;
    }

  if (apply->is_long_trans)
    {
      LSA_COPY (&apply->last_lsa, lsa);
      return NO_ERROR;
    }

  if (apply->num_items >= LA_MAX_REPL_ITEMS)
    {
      la_free_all_repl_items_except_head (apply);
      apply->is_long_trans = true;
      LSA_COPY (&apply->last_lsa, lsa);
      return NO_ERROR;
    }

  item = la_make_repl_item (log_pgptr, log_type, tranid, lsa);
  if (item == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  la_add_repl_item (apply, item);

  return NO_ERROR;
}

/*
 * la_retrieve_eot_time() - Retrieve the timestamp of End of Transaction
 *   return: timestamp, or 0 when the timestamp cannot be read
 *   log_pgptr : pointer to the log page
 *   error(out): page-read error, or NO_ERROR
 *
 * Note:
 */
static time_t
la_retrieve_eot_time (LOG_PAGE * pgptr, LOG_LSA * lsa, int *error)
{
  LOG_REC_DONETIME *donetime;
  LOG_PAGEID pageid;
  PGLENGTH offset;
  LOG_PAGE *pg;

  *error = NO_ERROR;
  pageid = lsa->pageid;
  offset = DB_SIZEOF (LOG_RECORD_HEADER) + lsa->offset;

  pg = pgptr;

  LA_LOG_READ_ALIGN (*error, offset, pageid, pg);
  if (*error != NO_ERROR)
    {
      /* cannot get eot time */
      return 0;
    }

  LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (*error, SSIZEOF (*donetime), offset, pageid, pg);
  if (*error != NO_ERROR)
    {
      /* cannot get eot time */
      return 0;
    }
  donetime = (LOG_REC_DONETIME *) ((char *) pg->area + offset);

  return donetime->at_time;
}

static int
la_get_raw_offset_internal (OR_BUF * buf, int *error, int offset_size)
{
  if (offset_size == OR_BYTE_SIZE)
    {
      return or_get_byte (buf, error);
    }
  else if (offset_size == OR_SHORT_SIZE)
    {
      return or_get_short (buf, error);
    }
  else
    {
      assert (offset_size == OR_INT_SIZE);
      return or_get_int (buf, error);
    }
}

/*
 * la_lookup_oos_value () - O(1) cache lookup by master's head OID.
 */
static LA_OOS_CACHE_ENTRY *
la_lookup_oos_value (const OID * head_oid)
{
  LA_OOS_CACHE_ENTRY *entry;

  if (head_oid == NULL || OID_ISNULL (head_oid) || la_oos_cache_hash == NULL)
    {
      return NULL;
    }

  entry = (LA_OOS_CACHE_ENTRY *) mht_get (la_oos_cache_hash, head_oid);
  if (entry == NULL)
    {
      return NULL;
    }
  return entry;
}

static void
la_release_consumed_oos_values (void)
{
  LA_OOS_CACHE_ENTRY *entry = la_oos_cache_head;
  LA_OOS_CACHE_ENTRY *prev_entry = NULL;
  LA_OOS_CACHE_ENTRY *next_entry;

  while (entry != NULL)
    {
      next_entry = entry->next;
      if (!entry->consumed)
	{
	  prev_entry = entry;
	  entry = next_entry;
	  continue;
	}

      /* A later admission may have replaced this OID's key and data. Remove
       * only this owner's mapping, before freeing the embedded OID key. */
      if (mht_get (la_oos_cache_hash, &entry->head_oid) == entry)
	{
	  (void) mht_rem (la_oos_cache_hash, &entry->head_oid, NULL, NULL);
	}
      if (prev_entry == NULL)
	{
	  la_oos_cache_head = next_entry;
	}
      else
	{
	  prev_entry->next = next_entry;
	}
      if (la_oos_cache_tail == entry)
	{
	  la_oos_cache_tail = prev_entry;
	}
      free_and_init (entry);
      entry = next_entry;
    }
}

static void
la_clear_oos_cache (void)
{
  LA_OOS_CACHE_ENTRY *entry = la_oos_cache_head;
  LA_OOS_CACHE_ENTRY *next_entry;

  /* mht_clear (no rem_func) drops bucket entries; linked list owns memory.
   * MHT_TABLE itself is kept alive across transactions to amortize bucket
   * array alloc; la_release_oos_thread_state frees it when the thread ends.
   * mht_clear walks every bucket, so an empty table is skipped: a worker that
   * once applied OOS would otherwise pay that walk for every later task. */
  if (la_oos_cache_hash != NULL && mht_count (la_oos_cache_hash) > 0)
    {
      (void) mht_clear (la_oos_cache_hash, NULL, NULL);
    }

  while (entry != NULL)
    {
      next_entry = entry->next;
      free_and_init (entry);
      entry = next_entry;
    }

  la_oos_cache_head = NULL;
  la_oos_cache_tail = NULL;
  la_forget_oos_row ();
}

static void
la_note_oos_item (bool reused, int attrid)
{
  /* *INDENT-OFF* */
  try
    {
      /* an internal LOB is one item per chunk and precedes the other items, so match by attribute id */
      if (attrid == NULL_ATTRID)
	{
	  la_oos_row_reused.push_back (reused);
	}
      else if (reused)
	{
	  la_oos_row_reused_attrids.push_back (attrid);
	}
    }
  catch (const std::bad_alloc &)
    {
      la_oos_row_reused_lost = true;
    }
  /* *INDENT-ON* */
}

static bool
la_oos_item_is_reused (int ordinal, int attrid)
{
  if (la_oos_row_reused_lost)
    {
      return false;
    }
  for (size_t i = 0; i < la_oos_row_reused_attrids.size (); i++)
    {
      if (la_oos_row_reused_attrids[i] == attrid)
	{
	  return true;
	}
    }
  return ordinal < (int) la_oos_row_reused.size () && la_oos_row_reused[ordinal];
}

static void
la_forget_oos_row (void)
{
  la_oos_row_reused_attrids.clear ();
  la_oos_row_reused.clear ();
  la_oos_row_reused_lost = false;
}

/*
 * la_release_oos_thread_state () - free this thread's OOS cache and its hash table
 *
 * Note: la_clear_oos_cache keeps the hash table for the next transaction; a thread that stops applying frees it here.
 */
static void
la_release_oos_thread_state (void)
{
  la_clear_oos_cache ();
  if (la_oos_cache_hash != NULL)
    {
      mht_destroy (la_oos_cache_hash);
      la_oos_cache_hash = NULL;
    }
  la_oos_pending_flush = false;
  la_oos_unpaired_count = 0;
}

/*
 * la_discard_unpaired_oos_objects() - take back the OOS objects buffered for a row that did not reach the buffer
 *   context(in/out): the worker's apply context, whose record pool takes their recdes back
 *   stats(in/out): the transaction's apply statistics, which no longer count them as inserted
 *
 * Note: The server pairs each run of OOS records in a flush with the row right after it. OOS records left without
 *       their row, because the row failed to apply or is an update the master rolled back, would be paired with the
 *       next row, which in a worker batch may belong to another transaction.
 *       They are the objects added last, and their recdes the ones the pool handed out last (an item that fails gives
 *       its recdes back at once), so the recdes go back the last one first.
 */
static void
la_discard_unpaired_oos_objects (LA_APPLY_WORKER_CONTEXT * context, LA_STATS * stats)
{
  WS_REPL_OBJ *obj, *next_obj;

  if (la_oos_unpaired_count > 0)
    {
      for (obj = __gv_loc_repl.ws_detach_last_repl_objs (la_oos_unpaired_count); obj != NULL; obj = next_obj)
	{
	  next_obj = obj->next;
	  if (obj->recdes != NULL)
	    {
	      la_return_recdes_to_pool (context, obj->recdes);
	    }
	  if (LC_IS_FLUSH_INSERT_OOS (obj->operation) && stats->insert_counter > 0)
	    {
	      stats->insert_counter--;
	    }
	  __gv_loc_repl.ws_free_repl_obj (obj);
	}
    }

  la_oos_unpaired_count = 0;
  la_oos_pending_flush = false;
}

/*
 * la_is_oos_item() - whether a replication item is an OOS item of a heap row
 *   return: true for RVREPL_OOS_INSERT, RVREPL_INTERNAL_LOB_INSERT, RVREPL_DUMMY_OOS_RECORD and RVREPL_OOS_REUSE
 *   item(in):
 */
static bool
la_is_oos_item (const LA_ITEM * item)
{
  return (item->log_type == LOG_REPLICATION_DATA
	  && (item->item_type == RVREPL_OOS_INSERT || item->item_type == RVREPL_INTERNAL_LOB_INSERT
	      || item->item_type == RVREPL_DUMMY_OOS_RECORD || item->item_type == RVREPL_OOS_REUSE));
}

/*
 * la_is_row_item() - whether a replication item is the heap record of a row, which ends the row's OOS items
 *   return: true for RVREPL_DATA_INSERT, RVREPL_DATA_UPDATE, RVREPL_DATA_UPDATE_START and RVREPL_DATA_UPDATE_END
 *   item(in):
 */
static bool
la_is_row_item (const LA_ITEM * item)
{
  return (item->log_type == LOG_REPLICATION_DATA
	  && (item->item_type == RVREPL_DATA_INSERT || item->item_type == RVREPL_DATA_UPDATE
	      || item->item_type == RVREPL_DATA_UPDATE_START || item->item_type == RVREPL_DATA_UPDATE_END));
}

/*
 * la_skip_rest_of_oos_row() - skip an item of a row that lost one of its OOS values (la_skip_failed_item)
 *   return: true if the item is skipped, false if it is to be applied
 *   item(in): the next item to apply
 *   stats(in/out): the transaction's apply statistics
 *
 * Note: the row's other OOS items are skipped, up to its heap record, which ends the row and counts as a failure:
 *       the server cannot build the row without the value. Any other item means that the row ended without its heap
 *       record; it is applied.
 */
static bool
la_skip_rest_of_oos_row (LA_ITEM * item, LA_STATS * stats)
{
  if (!la_oos_row_failed)
    {
      return false;
    }

  if (la_is_oos_item (item))
    {
      return true;
    }

  if (la_is_row_item (item))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "the row is not applied because one of its out-of-row values failed to apply");
      la_log_apply_error ("apply_row", (item->item_type == RVREPL_DATA_INSERT)
			  ? ER_HA_LA_FAILED_TO_APPLY_INSERT : ER_HA_LA_FAILED_TO_APPLY_UPDATE, item,
			  ER_HA_GENERIC_ERROR, stats);
      /* la_end_item_of_row clears la_oos_row_failed */
      return true;
    }

  la_oos_row_failed = false;
  return false;
}

/*
 * la_skip_failed_item() - leave out an item that failed and is not applied again
 *   context(in/out): the worker's apply context
 *   item(in): the item
 *   stats(in/out): the transaction's apply statistics
 *
 * Note: an item that fails keeps the row's OOS state, so that la_apply_repl_log can apply it again. Once an OOS item
 *       is skipped instead, the server cannot build the row without its value: the row's other OOS objects must not
 *       be flushed with a row that will not come, and the rest of the row is skipped (la_skip_rest_of_oos_row). The
 *       OOS objects of a skipped heap record are taken back at the row's end (la_end_item_of_row).
 */
static void
la_skip_failed_item (LA_APPLY_WORKER_CONTEXT * context, LA_ITEM * item, LA_STATS * stats)
{
  if (la_is_oos_item (item))
    {
      la_discard_unpaired_oos_objects (context, stats);
      la_oos_row_failed = true;
    }
}

/*
 * la_end_item_of_row() - finish the OOS state of a row once an item is done and will not be applied again
 *   context(in/out): the worker's apply context
 *   apply(in/out): apply list state
 *   item(in): the item, applied or skipped
 *   stats(in/out): the transaction's apply statistics
 */
static void
la_end_item_of_row (LA_APPLY_WORKER_CONTEXT * context, LA_APPLY * apply, LA_ITEM * item, LA_STATS * stats)
{
  /* The row's sql log line is written. Each heap row is preceded by fresh OOS values, so no later row reads these
   * entries; a column the master's UPDATE reused reads none. */
  if (la_is_row_item (item))
    {
      la_release_consumed_oos_values ();
      la_forget_oos_row ();
    }

  /* If the row did not reach the buffer (it failed, or it is an update the master rolled back), its OOS objects are
   * still there without it. */
  if (item->log_type == LOG_REPLICATION_DATA && !la_is_oos_item (item))
    {
      la_oos_row_failed = false;
      la_discard_unpaired_oos_objects (context, stats);
      /* a multi-chunk OOS item of this row that failed for good leaves the rebuild mark set */
      apply->need_oos_rebuild = false;
      apply->oos_rebuild_attrid = NULL_ATTRID;
    }
}

#if defined(CUBRID_UNIT_TEST_ENABLED)
/* the worker of the bridges below: its OOS row state carries over from one item to the next */
static LA_APPLY_WORKER_CONTEXT bridge_la_context;
static LA_APPLY bridge_la_apply;
static LA_STATS bridge_la_stats;

/*
 * bridge_la_init() - set up the worker of the bridges, with a record pool of num_recdes buffers of page_size bytes
 */
int
bridge_la_init (int page_size, int num_recdes)
{
  memset (&bridge_la_apply, 0, sizeof (bridge_la_apply));
  memset (&bridge_la_stats, 0, sizeof (bridge_la_stats));
  la_oos_row_failed = false;
  la_oos_pending_flush = false;
  la_oos_unpaired_count = 0;

  return la_worker_context_init (&bridge_la_context, page_size, num_recdes);
}

void
bridge_la_final (void)
{
  la_worker_context_final (&bridge_la_context);
}

/*
 * bridge_la_set_row_state() - set the OOS row state of the worker, as the items before have left it
 *   unpaired_count(in): the OOS objects of the row in the list, which the test adds last
 */
void
bridge_la_set_row_state (bool need_oos_rebuild, bool row_failed, int unpaired_count, bool pending_flush,
			 unsigned long insert_counter)
{
  bridge_la_apply.need_oos_rebuild = need_oos_rebuild;
  la_oos_row_failed = row_failed;
  la_oos_unpaired_count = unpaired_count;
  la_oos_pending_flush = pending_flush;
  bridge_la_stats.insert_counter = insert_counter;
}

void
bridge_la_get_row_state (bool * need_oos_rebuild, bool * row_failed, int *unpaired_count, bool * pending_flush,
			 unsigned long *insert_counter)
{
  *need_oos_rebuild = bridge_la_apply.need_oos_rebuild;
  *row_failed = la_oos_row_failed;
  *unpaired_count = la_oos_unpaired_count;
  *pending_flush = la_oos_pending_flush;
  *insert_counter = bridge_la_stats.insert_counter;
}

static void
bridge_la_make_item (LA_ITEM * item, int item_type)
{
  memset (item, 0, sizeof (*item));
  item->log_type = LOG_REPLICATION_DATA;
  item->item_type = item_type;
  item->class_name = (char *) "t";
  db_make_int (&item->key, 1);
}

/*
 * bridge_la_fail_repl_item() - apply one item of a row with OOS values, which fails, and skip it or not
 *   return: the error of the item
 *   item_type(in): RVREPL_OOS_INSERT, RVREPL_OOS_REUSE, RVREPL_DUMMY_OOS_RECORD, RVREPL_DATA_INSERT or
 *		    RVREPL_DATA_DELETE
 *   skip(in): leave the item out as la_apply_repl_log does when it does not apply it again
 *
 * Note: without a database connection db_find_class () fails, and so does the item.
 */
int
bridge_la_fail_repl_item (int item_type, bool skip)
{
  LA_APPLY_WORKER_CONTEXT *context = &bridge_la_context;
  LA_ITEM item;
  int error = ER_FAILED;

  bridge_la_make_item (&item, item_type);

  switch (item_type)
    {
    case RVREPL_OOS_INSERT:
      error = la_apply_oos_insert_log (context, &bridge_la_apply, &item, &bridge_la_stats);
      break;
    case RVREPL_OOS_REUSE:
      error = la_apply_oos_reuse_log (&bridge_la_apply, &item, &bridge_la_stats);
      break;
    case RVREPL_DUMMY_OOS_RECORD:
      error = la_apply_dummy_oos_log (&bridge_la_apply, &item, &bridge_la_stats);
      break;
    case RVREPL_DATA_INSERT:
      error = la_apply_insert_log (context, &item, &bridge_la_stats);
      break;
    case RVREPL_DATA_DELETE:
      error = la_apply_delete_log (context, &item, &bridge_la_stats);
      break;
    default:
      assert (false);
    }

  if (error != NO_ERROR && skip)
    {
      la_skip_failed_item (context, &item, &bridge_la_stats);
      la_end_item_of_row (context, &bridge_la_apply, &item, &bridge_la_stats);
    }

  return error;
}

/*
 * bridge_la_skip_rest_of_oos_row() - whether la_apply_repl_log skips the next item, which ends the row if it is
 *				      skipped
 */
bool
bridge_la_skip_rest_of_oos_row (int item_type)
{
  LA_ITEM item;
  bool skipped;

  bridge_la_make_item (&item, item_type);
  skipped = la_skip_rest_of_oos_row (&item, &bridge_la_stats);
  if (skipped)
    {
      la_end_item_of_row (&bridge_la_context, &bridge_la_apply, &item, &bridge_la_stats);
    }

  return skipped;
}

/* the recdes of an item applied: la_apply_*_log () takes it from the pool */
RECDES *
bridge_la_assign_recdes_from_pool (void)
{
  return la_assign_recdes_from_pool (&bridge_la_context);
}

void
bridge_la_get_recdes_pool (int *in_use, int *overflow_count)
{
  *in_use = bridge_la_context.recdes_pool.in_use;
  *overflow_count = bridge_la_context.recdes_pool.overflow_count;
}
#endif /* CUBRID_UNIT_TEST_ENABLED */

/*
 * la_get_oos_chunk_oid () - Peek the LOG_DATA at item->target_lsa and extract
 *   the OID where the OOS chunk was inserted on the master.  Reads only the
 *   fixed-size LOG_REC header — no redo body alloc/decompress.  Fills
 *   chunk_oid only for RVOOS_INSERT records; otherwise leaves OID_NULL and
 *   returns NO_ERROR so the caller can fall back gracefully.
 *
 *   For single-chunk OOS, target_lsa points at the only chunk = head chunk;
 *   thus the result is master's head OID.  Multi-chunk uses
 *   la_rebuild_oos_recdes() to capture head OID instead.
 */
static int
la_get_oos_chunk_oid (LA_ITEM * item, LOG_PAGE * pgptr, OID * chunk_oid)
{
  LOG_RECORD_HEADER *lrec;
  PGLENGTH offset;
  LOG_PAGEID pageid;
  LOG_DATA *logdata = NULL;
  int log_size = 0;
  int error = NO_ERROR;

  if (chunk_oid == NULL)
    {
      return ER_FAILED;
    }

  OID_SET_NULL (chunk_oid);

  if (item == NULL || pgptr == NULL || LSA_ISNULL (&item->target_lsa))
    {
      return NO_ERROR;
    }

  lrec = LOG_GET_LOG_RECORD_HEADER (pgptr, &item->target_lsa);
  offset = DB_SIZEOF (LOG_RECORD_HEADER) + item->target_lsa.offset;
  pageid = item->target_lsa.pageid;

  LA_LOG_READ_ALIGN (error, offset, pageid, pgptr);
  if (error != NO_ERROR)
    {
      return NO_ERROR;
    }

  /* First switch picks record size for the page-boundary fit check; second
   * switch (after the advance) casts to the type-specific struct.  Cannot
   * be merged because LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT may shift pgptr. */
  switch (lrec->type)
    {
    case LOG_UNDOREDO_DATA:
    case LOG_DIFF_UNDOREDO_DATA:
      log_size = DB_SIZEOF (LOG_REC_UNDOREDO);
      break;
    case LOG_MVCC_UNDOREDO_DATA:
    case LOG_MVCC_DIFF_UNDOREDO_DATA:
      log_size = DB_SIZEOF (LOG_REC_MVCC_UNDOREDO);
      break;
    case LOG_REDO_DATA:
      log_size = DB_SIZEOF (LOG_REC_REDO);
      break;
    case LOG_MVCC_REDO_DATA:
      log_size = DB_SIZEOF (LOG_REC_MVCC_REDO);
      break;
    default:
      return NO_ERROR;
    }

  LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, log_size, offset, pageid, pgptr);
  if (error != NO_ERROR)
    {
      return NO_ERROR;
    }

  switch (lrec->type)
    {
    case LOG_UNDOREDO_DATA:
    case LOG_DIFF_UNDOREDO_DATA:
      logdata = &((LOG_REC_UNDOREDO *) ((char *) pgptr->area + offset))->data;
      break;
    case LOG_MVCC_UNDOREDO_DATA:
    case LOG_MVCC_DIFF_UNDOREDO_DATA:
      logdata = &((LOG_REC_MVCC_UNDOREDO *) ((char *) pgptr->area + offset))->undoredo.data;
      break;
    case LOG_REDO_DATA:
      logdata = &((LOG_REC_REDO *) ((char *) pgptr->area + offset))->data;
      break;
    case LOG_MVCC_REDO_DATA:
      logdata = &((LOG_REC_MVCC_REDO *) ((char *) pgptr->area + offset))->redo.data;
      break;
    default:
      return NO_ERROR;		/* unreachable — handled above */
    }

  if (logdata->rcvindex != RVOOS_INSERT)
    {
      return NO_ERROR;
    }

  /* OOS abuses LOG_DATA.offset as slotid (see oos_log_insert_physical). */
  chunk_oid->volid = logdata->volid;
  chunk_oid->pageid = logdata->pageid;
  chunk_oid->slotid = logdata->offset;
  return NO_ERROR;
}

/*
 * la_cache_oos_value () - Stash one OOS column value (already assembled
 *   into a contiguous payload) keyed by master's head OID.  Single allocation
 *   for entry + payload via flexible array member.
 */
static int
la_cache_oos_value (const OID * head_oid, const OID * next_chunk_oid, const char *payload, int payload_length)
{
  LA_OOS_CACHE_ENTRY *entry;
  size_t alloc_size;

  if (head_oid == NULL || OID_ISNULL (head_oid) || payload == NULL || payload_length <= 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "invalid OOS value for SQL log cache");
      return ER_FAILED;
    }

  if (la_oos_cache_hash == NULL)
    {
      la_oos_cache_hash = mht_create ("OOS cache", LA_OOS_CACHE_HASH_SIZE, oid_hash, oid_compare_equals);
      if (la_oos_cache_hash == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) LA_OOS_CACHE_HASH_SIZE * sizeof (void *));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  alloc_size = offsetof (LA_OOS_CACHE_ENTRY, data) + (size_t) payload_length;
  entry = (LA_OOS_CACHE_ENTRY *) malloc (alloc_size);
  if (entry == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, alloc_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  entry->next = NULL;
  entry->head_oid = *head_oid;
  entry->next_chunk_oid = *next_chunk_oid;
  entry->length = payload_length;
  entry->consumed = false;
  memcpy (entry->data, payload, payload_length);

  /* mht_put overwrites an earlier mapping for the same OID.
   * The previous owner stays in the list until retirement or full cleanup,
   * but is no longer reachable via lookup. */
  if (mht_put (la_oos_cache_hash, &entry->head_oid, entry) == NULL)
    {
      free_and_init (entry);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, alloc_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  if (la_oos_cache_tail == NULL)
    {
      la_oos_cache_head = entry;
    }
  else
    {
      la_oos_cache_tail->next = entry;
    }
  la_oos_cache_tail = entry;

  return NO_ERROR;
}

/*
 * la_resolve_oos_value_for_sql_log () - Cache lookup → readval.  Used by
 *   la_get_current() for each OOS column when emitting INSERT/UPDATE sql.log
 *   lines.  A miss is treated as an invariant violation (eager assembly +
 *   tranid scope make a hit guaranteed in normal operation) and surfaces as
 *   ER_FAILED so an operator sees a loud signal in the error log instead of
 *   silently synthesized data.  The heap-row sql.log callers already isolate
 *   this error from row replication via er_stack_push / pop +
 *   la_set_error_sql_log.
 */
static int
la_resolve_oos_value_for_sql_log (const OID * head_oid, DB_BIGINT oos_length, SM_ATTRIBUTE * att, DB_VALUE * value)
{
  LA_OOS_CACHE_ENTRY *entry;
  OR_BUF buf;
  int error;

  entry = la_lookup_oos_value (head_oid);
  if (entry == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "OOS value missing from SQL log cache");
      return ER_FAILED;
    }

  if ((DB_BIGINT) entry->length != oos_length)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "OOS cached value length mismatches inline length");
      return ER_FAILED;
    }
  or_init (&buf, entry->data, entry->length);
  error = att->type->data_readval (&buf, value, att->domain, entry->length, true, NULL, 0);
  if (error == NO_ERROR)
    {
      /* copy=true makes the decoded value independent of the cache. The same
       * entry remains available to later attributes and retries of this item. */
      entry->consumed = true;
    }
  return error;
}

/* where a read is in the cached chunks of a chain */
typedef struct la_lob_cursor LA_LOB_CURSOR;
struct la_lob_cursor
{
  const LA_OOS_CACHE_ENTRY *chunk;	/* NULL past the last chunk */
  int used;			/* bytes of chunk already taken */
};

/*
 * la_lob_pull () - copy the next n payload bytes of a cached chain into dest, or pass over them when dest is NULL
 *   return: false when the chain ends first
 */
static bool
la_lob_pull (LA_LOB_CURSOR * cursor, char *dest, int n)
{
  while (n > 0)
    {
      int piece;

      if (cursor->chunk == NULL)
	{
	  return false;
	}
      if (cursor->used == cursor->chunk->length)
	{
	  cursor->chunk = OID_ISNULL (&cursor->chunk->next_chunk_oid) ? NULL
	    : la_lookup_oos_value (&cursor->chunk->next_chunk_oid);
	  cursor->used = 0;
	  continue;
	}
      piece = MIN (cursor->chunk->length - cursor->used, n);
      if (dest != NULL)
	{
	  memcpy (dest, cursor->chunk->data + cursor->used, piece);
	  dest += piece;
	}
      cursor->used += piece;
      n -= piece;
    }
  return true;
}

/*
 * la_decode_sql_log_lob_unit () - decode the unit (internal_lob_unit.hpp) that starts at *chunk into
 *   la_sql_log_lob_plain, and move *chunk to the chunk the next unit starts at (NULL after the last unit)
 *   return: NO_ERROR, or an error when the chunks do not hold a unit
 *   max_plain(in): the most plain bytes the unit may hold
 *   plain_length(out): the plain bytes it holds
 *
 * A unit takes whole chunks, its last one holding only what is left of it, so the next one always starts at a chunk
 * and the position in the chain is a chunk alone.
 */
static int
la_decode_sql_log_lob_unit (const LA_OOS_CACHE_ENTRY ** chunk, DB_BIGINT max_plain, int *plain_length)
{
  LA_LOB_CURSOR cursor = { *chunk, 0 };
  char header_bytes[INTERNAL_LOB_UNIT_HEADER_SIZE];
  internal_lob_unit_header header;

  /* no unit is larger than its chunks, so a damaged header cannot ask for more memory than that */
  max_plain = MIN (max_plain, (DB_BIGINT) INTERNAL_LOB_UNIT_CHUNKS * IO_MAX_PAGE_SIZE);
  if (!la_lob_pull (&cursor, header_bytes, INTERNAL_LOB_UNIT_HEADER_SIZE)
      || !internal_lob_unit_get_header (header_bytes, max_plain, header))
    {
      return ER_FAILED;
    }

  /* *INDENT-OFF* */
  try
    {
      if (la_sql_log_lob_plain.size () < (size_t) header.plain_length)
	{
	  la_sql_log_lob_plain.resize ((size_t) header.plain_length);
	}
      if (header.compressed && la_sql_log_lob_stored.size () < (size_t) header.stored_length)
	{
	  la_sql_log_lob_stored.resize ((size_t) header.stored_length);
	}
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) header.plain_length + (size_t) header.stored_length);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  /* *INDENT-ON* */

  if (header.compressed)
    {
      if (!la_lob_pull (&cursor, la_sql_log_lob_stored.data (), header.stored_length)
	  || internal_lob_unit_decode (header, la_sql_log_lob_stored.data (), la_sql_log_lob_plain.data ()) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  else if (!la_lob_pull (&cursor, la_sql_log_lob_plain.data (), header.stored_length))
    {
      return ER_FAILED;
    }
  if (cursor.used != cursor.chunk->length)
    {
      return ER_FAILED;
    }

  *chunk = OID_ISNULL (&cursor.chunk->next_chunk_oid) ? NULL : la_lookup_oos_value (&cursor.chunk->next_chunk_oid);
  *plain_length = header.plain_length;
  return NO_ERROR;
}

/*
 * la_read_sql_log_lob_unit () - SL_LOB_READ_FUNC over a chain la_add_sql_log_lob () checked: the plain bytes of the
 *   unit that starts at *chunk, moving *chunk to the next unit (NULL after the last one)
 */
static const char *
la_read_sql_log_lob_unit (const void **chunk, int *length)
{
  const LA_OOS_CACHE_ENTRY *entry = (const LA_OOS_CACHE_ENTRY *) *chunk;

  if (entry == NULL)
    {
      return NULL;
    }
  if (la_decode_sql_log_lob_unit (&entry, DB_BIGINT_MAX, length) != NO_ERROR)
    {
      /* la_add_sql_log_lob () decoded every unit of the chain, and the cache has not changed since */
      assert (false);
      *chunk = NULL;
      return NULL;
    }
  *chunk = entry;
  return la_sql_log_lob_plain.data ();
}

/*
 * la_add_sql_log_lob () - Check the cached chain of an internal LOB column and add the column to la_sql_log_lobs.
 *   Used by la_get_current() instead of la_resolve_oos_value_for_sql_log(): the SQL log writes the value from the
 *   cached chunks one at a time, so neither the value nor its SQL text is held whole (a decoded copy, its clone in
 *   the template and the text each took the size of the value). A miss is an error as there.
 */
static int
la_add_sql_log_lob (const OID * head_oid, DB_BIGINT oos_length, SM_ATTRIBUTE * att)
{
  LA_OOS_CACHE_ENTRY *entry, *chunk;
  const LA_OOS_CACHE_ENTRY *unit;
  /* an internal LOB stub keeps its kind in the top bits of the length, and a BLOB's length in bits */
  int kind = OR_OOS_KIND_OF (oos_length);
  DB_BIGINT length = oos_length & OR_OOS_LENGTH_MASK;
  DB_BIGINT size, offset;
  int plain_length;
  SL_LOB lob;

  assert (OR_OOS_IS_LOB_KIND (kind));

  /* an empty internal LOB has no bytes, so nothing was cached for it: its stub has length 0 and a NULL OID, or the
   * OID of a header-only chunk (internal_lob_reverse_insert_end), which la_apply_oos_insert_log () does not cache */
  entry = NULL;
  if (length != 0)
    {
      entry = la_lookup_oos_value (head_oid);
      if (entry == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "OOS value missing from SQL log cache");
	  return ER_FAILED;
	}
    }

  if (length >= INT_MAX)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "LOB value too large for the SQL log");
      return ER_FAILED;
    }

  /* an internal LOB chain holds the value's units (internal_lob_unit.hpp), not a disk image, and a streamed chain is
   * applied (and cached) chunk by chunk: check that the units from the head decode to the whole value. Every unit
   * holds at least a byte, so a chain that loops ends at the size. */
  size = (kind == OR_OOS_KIND_BLOB) ? (length + 7) / 8 : length;
  offset = 0;
  unit = entry;
  while (unit != NULL && offset < size && la_decode_sql_log_lob_unit (&unit, size - offset, &plain_length) == NO_ERROR)
    {
      offset += plain_length;
    }
  if (unit != NULL || offset != size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "OOS cached value length mismatches inline length");
      return ER_FAILED;
    }

  lob.att_name = att->header.name;
  lob.att_order = att->order;
  lob.type = (kind == OR_OOS_KIND_BLOB) ? DB_TYPE_BLOB : DB_TYPE_CLOB;
  lob.codeset = TP_DOMAIN_CODESET (att->domain);
  lob.length = length;
  lob.head = entry;
  lob.read = la_read_sql_log_lob_unit;

  /* *INDENT-OFF* */
  try
    {
      la_sql_log_lobs.push_back (lob);
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SL_LOB));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  /* *INDENT-ON* */

  /* the SQL log reads the chain until the heap item retires, and every chunk of it is consumed like a single entry */
  for (chunk = entry; chunk != NULL;
       chunk = OID_ISNULL (&chunk->next_chunk_oid) ? NULL : la_lookup_oos_value (&chunk->next_chunk_oid))
    {
      chunk->consumed = true;
    }

  return NO_ERROR;
}

#if defined(CUBRID_UNIT_TEST_ENABLED)
int
bridge_la_oos_cache_store (const OID * oid, const char *data, int length)
{
  return la_cache_oos_value (oid, &oid_Null_oid, data, length);
}

int
bridge_la_oos_cache_store_chunk (const OID * oid, const OID * next_chunk_oid, const char *data, int length)
{
  return la_cache_oos_value (oid, next_chunk_oid, data, length);
}

/* *INDENT-OFF* */
/* the bytes the SQL log reads for an internal LOB column whose stub holds packed_length */
int
bridge_la_sql_log_lob_bytes (const OID *oid, DB_BIGINT packed_length, TP_DOMAIN *domain, std::vector<char> &bytes)
{
  SM_ATTRIBUTE att;
  int error;

  memset (&att, 0, sizeof (att));
  att.header.name = "lob";
  att.domain = domain;
  att.type = domain->type;
  la_sql_log_lobs.clear ();
  error = la_add_sql_log_lob (oid, packed_length, &att);
  if (error == NO_ERROR)
    {
      const SL_LOB &lob = la_sql_log_lobs[0];
      const void *chunk = lob.head;
      const char *data;
      int length;

      while ((data = lob.read (&chunk, &length)) != NULL)
	{
	  bytes.insert (bytes.end (), data, data + length);
	}
    }
  la_sql_log_lobs.clear ();
  return error;
}
/* *INDENT-ON* */

int
bridge_la_oos_cache_resolve (const OID * oid, int length, TP_DOMAIN * domain, DB_VALUE * value)
{
  SM_ATTRIBUTE att;

  memset (&att, 0, sizeof (att));
  att.domain = domain;
  att.type = domain->type;
  return la_resolve_oos_value_for_sql_log (oid, length, &att, value);
}

bool
bridge_la_oos_cache_contains (const OID * oid)
{
  return la_lookup_oos_value (oid) != NULL;
}

void
bridge_la_oos_cache_retire (void)
{
  la_release_consumed_oos_values ();
}

void
bridge_la_oos_cache_clear (void)
{
  la_clear_oos_cache ();
}

size_t
bridge_la_oos_cache_bytes (void)
{
  LA_OOS_CACHE_ENTRY *entry;
  size_t bytes = 0;

  for (entry = la_oos_cache_head; entry != NULL; entry = entry->next)
    {
      bytes += entry->length;
    }
  return bytes;
}

int
bridge_la_oos_cache_count (void)
{
  LA_OOS_CACHE_ENTRY *entry;
  int count = 0;

  for (entry = la_oos_cache_head; entry != NULL; entry = entry->next)
    {
      ++count;
    }
  return count;
}
#endif

/*
 * la_get_wset_label() - read the dependency the master attached to a LOG_DUMMY_WSET_LABEL record
 *   return: NO_ERROR or an error code; page availability is waited for by la_get_page()
 *   pgptr(in): log page holding the label record
 *   lsa(in): LSA of the label record
 *   dependency_lsa(out): dependency read from the label; NULL LSA if it cannot be read, which the caller must
 *                        not use: a NULL dependency means the transaction waits for no earlier commit
 *
 * Note:
 *   Reads the data header that follows the record header, as la_retrieve_eot_time() does.
 */
static int
la_get_wset_label (LOG_PAGE * pgptr, LOG_LSA * lsa, LOG_LSA * dependency_lsa, LOG_LSA * gap_lsa)
{
  int error = NO_ERROR;
  LOG_REC_WSET_LABEL *wset_label;
  LOG_PAGEID pageid;
  PGLENGTH offset;
  LOG_PAGE *pg;

  LSA_SET_NULL (dependency_lsa);
  LSA_SET_NULL (gap_lsa);

  pageid = lsa->pageid;
  offset = DB_SIZEOF (LOG_RECORD_HEADER) + lsa->offset;
  pg = pgptr;

  LA_LOG_READ_ALIGN (error, offset, pageid, pg);
  if (error != NO_ERROR)
    {
      return error;
    }

  LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, SSIZEOF (*wset_label), offset, pageid, pg);
  if (error != NO_ERROR)
    {
      return error;
    }

  wset_label = (LOG_REC_WSET_LABEL *) ((char *) pg->area + offset);
  LSA_COPY (dependency_lsa, &wset_label->dependency_lsa);
  LSA_COPY (gap_lsa, &wset_label->gap_lsa);

  return NO_ERROR;
}

/*
 * la_get_current()
 *   return: NO_ERROR or error code
 *
 * Note:
 *     Analyze the record description, get the value for each attribute,
 *     call dbt_put_internal() for update...
 */
static int
la_get_current (OR_BUF * buf, SM_CLASS * sm_class, int bound_bit_flag, DB_OTMPL * def, DB_VALUE * key, int offset_size)
{
  SM_ATTRIBUTE *att;
  int *vars = NULL;
  bool *vars_oos = NULL;
  int i, j, offset, offset2, pad;
  int raw_offset, raw_offset2;
  char *bits, *start, *v_start;
  int rc = NO_ERROR;
  DB_VALUE value;
  int error = NO_ERROR;
  int oos_ordinal = 0;

  if (sm_class->variable_count)
    {
      vars = (int *) malloc (DB_SIZEOF (int) * sm_class->variable_count);
      if (vars == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  DB_SIZEOF (int) * sm_class->variable_count);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      vars_oos = (bool *) malloc (DB_SIZEOF (bool) * sm_class->variable_count);
      if (vars_oos == NULL)
	{
	  free_and_init (vars);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  DB_SIZEOF (bool) * sm_class->variable_count);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      raw_offset = la_get_raw_offset_internal (buf, &rc, offset_size);
      offset = OR_GET_VAR_OFFSET (raw_offset);
      for (i = 0; i < sm_class->variable_count; i++)
	{
	  raw_offset2 = la_get_raw_offset_internal (buf, &rc, offset_size);
	  offset2 = OR_GET_VAR_OFFSET (raw_offset2);
	  vars[i] = offset2 - offset;
	  vars_oos[i] = OR_IS_OOS (raw_offset);
	  offset = offset2;
	  raw_offset = raw_offset2;
	}
      buf->ptr = PTR_ALIGN (buf->ptr, INT_ALIGNMENT);
    }

  bits = NULL;
  if (bound_bit_flag)
    {
      /* assume that the buffer is in contiguous memory and that we can seek ahead to the bound bits.  */
      bits = (char *) buf->ptr + sm_class->fixed_size;
    }

  att = sm_class->attributes;
  start = buf->ptr;

  /* process the fixed length column */
  for (i = 0; i < sm_class->fixed_count; i++, att = (SM_ATTRIBUTE *) att->header.next)
    {
      if (bits != NULL && !OR_GET_BOUND_BIT (bits, i))
	{
	  /* its a NULL value, skip it */
	  db_make_null (&value);
	  or_advance (buf, tp_domain_disk_size (att->domain));
	}
      else
	{
	  /* read the disk value into the db_value */
	  att->type->data_readval (buf, &value, att->domain, -1, true, NULL, 0);
	}

      /* update the column */
      error = dbt_put_internal (def, att->header.name, &value);
      pr_clear_value (&value);
      if (error != NO_ERROR)
	{
	  if (vars != NULL)
	    {
	      free_and_init (vars);
	    }
	  if (vars_oos != NULL)
	    {
	      free_and_init (vars_oos);
	    }
	  return error;
	}
    }

  /* round up to a to the end of the fixed block */
  pad = (int) (buf->ptr - start);
  if (pad < sm_class->fixed_size)
    {
      or_advance (buf, sm_class->fixed_size - pad);
    }

  /* skip over the bound bits */
  if (bound_bit_flag)
    {
      or_advance (buf, OR_BOUND_BIT_BYTES (sm_class->fixed_count));
    }

  /* process variable length column */
  v_start = buf->ptr;
  for (i = sm_class->fixed_count, j = 0; i < sm_class->att_count && j < sm_class->variable_count;
       i++, j++, att = (SM_ATTRIBUTE *) att->header.next)
    {
      if (vars_oos[j] && la_oos_item_is_reused (oos_ordinal++, att->id))
	{
	  v_start += vars[j];
	  buf->ptr = v_start;
	  continue;
	}

      if (vars_oos[j])
	{
	  OR_BUF inline_buf;
	  OID oos_oid = OID_INITIALIZER;
	  DB_BIGINT oos_length = 0;

	  /* The stub is [head OOS OID (8B) | full length (8B) | identity stamp (8B)]; the SQL log
	   * needs only the first two fields to look up the cached value. */
	  if (vars[j] >= OR_OOS_INLINE_SIZE)
	    {
	      or_init (&inline_buf, buf->ptr, vars[j]);
	      or_get_oid (&inline_buf, &oos_oid);
	      oos_length = or_get_bigint (&inline_buf, &error);
	      if (error != NO_ERROR)
		{
		  free_and_init (vars);
		  free_and_init (vars_oos);
		  return error;
		}
	    }

	  if (OR_OOS_IS_LOB_KIND (OR_OOS_KIND_OF (oos_length)))
	    {
	      /* the template does not hold an internal LOB: the SQL log writes it from the cached chunks */
	      error = la_add_sql_log_lob (&oos_oid, oos_length, att);
	      if (error != NO_ERROR)
		{
		  free_and_init (vars);
		  free_and_init (vars_oos);
		  return error;
		}
	      v_start += vars[j];
	      buf->ptr = v_start;
	      continue;
	    }

	  error = la_resolve_oos_value_for_sql_log (&oos_oid, oos_length, att, &value);
	  if (error != NO_ERROR)
	    {
	      free_and_init (vars);
	      free_and_init (vars_oos);
	      return error;
	    }
	}
      else
	{
	  error = att->type->data_readval (buf, &value, att->domain, vars[j], true, NULL, 0);
	  if (error != NO_ERROR)
	    {
	      free_and_init (vars);
	      free_and_init (vars_oos);
	      return error;
	    }
	}
      v_start += vars[j];
      buf->ptr = v_start;

      /* update the column */
      error = dbt_put_internal (def, att->header.name, &value);
      pr_clear_value (&value);
      if (error != NO_ERROR)
	{
	  free_and_init (vars);
	  free_and_init (vars_oos);
	  return error;
	}
    }

  if (vars != NULL)
    {
      free_and_init (vars);
    }
  if (vars_oos != NULL)
    {
      free_and_init (vars_oos);
    }

  return error;
}

/*
 * la_make_room_for_mvcc_insid() - preserve space for mvcc insert id
 *                      see heap_mvcc_log_insert
 *   return:
 *
 */
static void
la_make_room_for_mvcc_insid (RECDES * recdes)
{
  int repid_and_flag_bits = 0;
  char mvcc_flag;

  assert (recdes->type != REC_BIGONE);

  repid_and_flag_bits = OR_GET_RECORD_REPID_AND_FLAGS (recdes->data);
  mvcc_flag = (char) ((repid_and_flag_bits >> OR_RECORD_FLAG_SHIFT_BITS) & OR_RECORD_MVCC_FLAG_MASK);

  assert (mvcc_flag != 0);
  assert (!(mvcc_flag & OR_MVCC_FLAG_VALID_DELID));

  assert (recdes->area_size >= recdes->length + OR_MVCCID_SIZE);

  LA_MOVE_INSIDE_RECORD (recdes, OR_MVCC_INSERT_ID_OFFSET + OR_MVCC_INSERT_ID_SIZE, OR_MVCC_INSERT_ID_OFFSET);

  return;
}

/*
 * la_make_room_for_mvcc_delid_and_prev_ver() - preserve space for mvcc delete id and previous version lsa
 *   return:
 *
 * Note:
 *     This function should only be called after la_make_room_for_mvcc_insid() has been called.
 *
 *     The record type is changed to REC_BIGONE due to la_make_room_for_mvcc_insid() processing.
 *     The record header of this type additionally contains mvcc delete id and previous version lsa information.
 */
static void
la_make_room_for_mvcc_delid_and_prev_ver (RECDES * recdes)
{
  int repid_and_flag_bits = 0;
  char mvcc_flag;

  assert (recdes->type != REC_BIGONE);

  repid_and_flag_bits = OR_GET_RECORD_REPID_AND_FLAGS (recdes->data);
  mvcc_flag = (char) ((repid_and_flag_bits >> OR_RECORD_FLAG_SHIFT_BITS) & OR_RECORD_MVCC_FLAG_MASK);

  assert ((mvcc_flag & OR_MVCC_FLAG_VALID_INSID) && (mvcc_flag & OR_MVCC_FLAG_VALID_DELID)
	  && (mvcc_flag & OR_MVCC_FLAG_VALID_PREV_VERSION));

  assert (recdes->area_size >= recdes->length + OR_MVCC_DELETE_ID_SIZE + OR_MVCC_PREV_VERSION_LSA_SIZE);

  LA_MOVE_INSIDE_RECORD (recdes,
			 OR_MVCC_DELETE_ID_OFFSET (mvcc_flag) + OR_MVCC_DELETE_ID_SIZE + OR_MVCC_PREV_VERSION_LSA_SIZE,
			 OR_MVCC_DELETE_ID_OFFSET (mvcc_flag));

  return;
}

/*
 * la_disk_to_obj() - same function with tf_disk_to_obj, but always use
 *                      the current representation.
 *   return: NO_ERROR or error code
 *
 * Note:
 *     Analyze the record description, get the value for each attribute,
 *     call dbt_put_internal() for update...
 */
static int
la_disk_to_obj (MOBJ classobj, RECDES * record, DB_OTMPL * def, DB_VALUE * key)
{
  OR_BUF orep, *buf;
  SM_CLASS *sm_class;
  unsigned int repid_bits;
  int bound_bit_flag;
  int rc = NO_ERROR;
  int error = NO_ERROR;
  int offset_size;
  char mvcc_flags;

  /* Kludge, make sure we don't upgrade objects to OID'd during the reading */
  buf = &orep;
  or_init (buf, record->data, record->length);

  sm_class = (SM_CLASS *) classobj;

  /* offset size */
  offset_size = OR_GET_OFFSET_SIZE (buf->ptr);

  /* in case of MVCC, repid_bits contains MVCC flags */
  repid_bits = or_get_record_repid_and_flags (buf, &rc);

  mvcc_flags = (char) ((repid_bits >> OR_RECORD_FLAG_SHIFT_BITS) & OR_RECORD_MVCC_FLAG_MASK);
  if (mvcc_flags == 0)
    {
      /* non mvcc header */
      /* skip chn */
      (void) or_advance (buf, OR_INT_SIZE);
    }
  else
    {
      if (mvcc_flags & OR_MVCC_FLAG_VALID_INSID)
	{
	  /* skip insert id */
	  (void) or_advance (buf, OR_MVCCID_SIZE);
	}

      if (mvcc_flags & OR_MVCC_FLAG_VALID_DELID)
	{
	  /* skip delete id */
	  (void) or_advance (buf, OR_MVCCID_SIZE);
	}

      /* skip chn */
      (void) or_advance (buf, OR_INT_SIZE);

      if (mvcc_flags & OR_MVCC_FLAG_VALID_PREV_VERSION)
	{
	  /* skip prev version lsa */
	  (void) or_advance (buf, sizeof (LOG_LSA));
	}
    }

  bound_bit_flag = repid_bits & OR_BOUND_BIT_FLAG;

  la_sql_log_lobs.clear ();
  error = la_get_current (buf, sm_class, bound_bit_flag, def, key, offset_size);

  if (error == NO_ERROR && buf->ptr > buf->endptr)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TF_BUFFER_OVERFLOW, 0);
      return ER_TF_BUFFER_OVERFLOW;
    }
  return error;
}

/*
 * la_get_zipped_data () - get zipped data
 *   return: error code
 */
char *
la_get_zipped_data (LA_APPLY_WORKER_CONTEXT * context, LOG_RCVINDEX rcvindex, char *undo_data, int undo_length,
		    bool is_diff, bool is_undo_zip, bool is_overflow, char **rec_type, char **data, int *length)
{
  int redo_length = 0;
  int rec_len = 0;

  LOG_ZIP *undo_unzip_data = NULL;
  LOG_ZIP *redo_unzip_data = NULL;

  undo_unzip_data = context->undo_unzip_ptr;
  redo_unzip_data = context->redo_unzip_ptr;

  if (is_diff)
    {
      bool is_diffed;

      if (is_undo_zip)
	{
	  undo_length = undo_unzip_data->data_length;
	  redo_length = redo_unzip_data->data_length;

	  is_diffed =
	    log_diff (rcvindex, undo_length, undo_unzip_data->log_data, redo_length, redo_unzip_data->log_data);
	}
      else
	{

	  redo_length = redo_unzip_data->data_length;
	  is_diffed = log_diff (rcvindex, undo_length, undo_data, redo_length, redo_unzip_data->log_data);
	}

      if (!is_diffed)
	{
	  /* the writer does not make such a diff: the log is corrupted */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_LZ4_DECOMPRESS_FAIL, 0);
	  if (is_overflow && *data != NULL)
	    {
	      /* the caller allocated it and loses it with the NULL returned */
	      free_and_init (*data);
	    }
	  *length = 0;
	  return NULL;
	}
    }
  else
    {
      redo_length = redo_unzip_data->data_length;
    }

  if (rec_type)
    {
      rec_len = DB_SIZEOF (INT16);
      *length = redo_length - rec_len;
    }
  else
    {
      *length = redo_length;
    }

  if (is_overflow)
    {
      if (*data)
	{
	  free_and_init (*data);
	}
      *data = (char *) malloc (*length);
      if (*data == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, *length);
	  *length = 0;
	  return NULL;
	}
    }

  if (rec_type)
    {
      memcpy (*rec_type, context->redo_unzip_ptr->log_data, rec_len);
      memcpy (*data, context->redo_unzip_ptr->log_data + rec_len, *length);
    }
  else
    {
      memcpy (*data, context->redo_unzip_ptr->log_data, redo_length);
    }

  return *data;
}


/*
 * la_get_undoredo_diff() - get undo/redo diff data
 *   return: next log page pointer
 */
int
la_get_undoredo_diff (LA_APPLY_WORKER_CONTEXT * context, LOG_PAGE ** pgptr, LOG_PAGEID * pageid, PGLENGTH * offset,
		      bool * is_undo_zip, char **undo_data, int *undo_length)
{
  int error = NO_ERROR;

  LOG_ZIP *undo_unzip_data = NULL;

  LOG_PAGE *temp_pg;
  LOG_PAGEID temp_pageid;
  PGLENGTH temp_offset;

  undo_unzip_data = context->undo_unzip_ptr;

  temp_pg = *pgptr;
  temp_pageid = *pageid;
  temp_offset = *offset;

  if (ZIP_CHECK (*undo_length))
    {				/* Undo data is Zip Check */
      *is_undo_zip = true;
      *undo_length = GET_ZIP_LEN (*undo_length);
    }

  *undo_data = (char *) malloc (*undo_length);
  if (*undo_data == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, *undo_length);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* get undo data for XOR process */
  error = la_log_copy_fromlog (NULL, *undo_data, undo_length, *pageid, *offset, *pgptr);
  if (error != NO_ERROR)
    {
      free_and_init (*undo_data);
      return error;
    }

  if (*is_undo_zip && *undo_length > 0)
    {
      if (!log_unzip (undo_unzip_data, *undo_length, *undo_data))
	{
	  free_and_init (*undo_data);

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_LZ4_DECOMPRESS_FAIL, 0);
	  return ER_IO_LZ4_DECOMPRESS_FAIL;
	}
    }

  LA_LOG_READ_ADD_ALIGN (error, *undo_length, temp_offset, temp_pageid, temp_pg);

  *pgptr = temp_pg;
  *pageid = temp_pageid;
  *offset = temp_offset;
  return error;
}

/*
 * la_get_log_data() - get the data area of log record
 *   return: error code
 *   lrec (in) : target log record
 *   lsa (in) : the LSA of the target log record
 *   pgptr (in) : the start log page pointer
 *   match_rcvindex (in) : index
 *   rcvindex : recovery index to be returned
 *   logs : the specialized log info
 *   rec_type : the type of RECDES
 *   data : the log data
 *   d_length : the length of data
 *
 * Note: get the data area, and rcvindex, length of data for the
 *              given log record
 */
static int
la_get_log_data (LA_APPLY_WORKER_CONTEXT * context, LOG_RECORD_HEADER * lrec, LOG_LSA * lsa, LOG_PAGE * pgptr,
		 unsigned int match_rcvindex, unsigned int *rcvindex, void **logs, char **rec_type, char **data,
		 int *d_length)
{
  LOG_PAGE *pg;
  PGLENGTH offset;
  int length;			/* type change PGLENGTH -> int */
  int log_size;
  LOG_PAGEID pageid;
  int error = NO_ERROR;

  LOG_REC_UNDOREDO *undoredo;
  LOG_REC_UNDO *undo;
  LOG_REC_REDO *redo;

  LOG_REC_MVCC_UNDOREDO *mvcc_undoredo = NULL;
  LOG_REC_MVCC_UNDO *mvcc_undo = NULL;
  LOG_REC_MVCC_REDO *mvcc_redo = NULL;

  bool is_undo_zip = false;
  int zip_len = 0;
  int undo_length = 0;
  int temp_length = 0;
  char *undo_data = NULL;

  bool is_overflow = false;
  bool is_diff = false;
  bool is_mvcc_log = false;
  LOG_RCVINDEX diff_rcvindex = RV_NOT_DEFINED;

  pg = pgptr;

  offset = DB_SIZEOF (LOG_RECORD_HEADER) + lsa->offset;
  pageid = lsa->pageid;

  LA_LOG_READ_ALIGN (error, offset, pageid, pg);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (LOG_IS_MVCC_OP_RECORD_TYPE (lrec->type) == true)
    {
      is_mvcc_log = true;
    }

  switch (lrec->type)
    {
    case LOG_UNDOREDO_DATA:
    case LOG_DIFF_UNDOREDO_DATA:
    case LOG_MVCC_UNDOREDO_DATA:
    case LOG_MVCC_DIFF_UNDOREDO_DATA:
      if (LOG_IS_DIFF_UNDOREDO_TYPE (lrec->type) == true)
	{
	  is_diff = true;
	}

      if (is_mvcc_log == true)
	{
	  log_size = DB_SIZEOF (LOG_REC_MVCC_UNDOREDO);
	}
      else
	{
	  log_size = DB_SIZEOF (LOG_REC_UNDOREDO);
	}

      LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, log_size, offset, pageid, pg);

      if (error == NO_ERROR)
	{
	  if (is_mvcc_log == true)
	    {
	      mvcc_undoredo = (LOG_REC_MVCC_UNDOREDO *) ((char *) pg->area + offset);
	      undoredo = &mvcc_undoredo->undoredo;
	    }
	  else
	    {
	      undoredo = (LOG_REC_UNDOREDO *) ((char *) pg->area + offset);
	    }

	  undo_length = undoredo->ulength;	/* undo log length */
	  temp_length = undoredo->rlength;	/* for the replication, we just need the redo data */
	  length = GET_ZIP_LEN (undoredo->rlength);
	  diff_rcvindex = undoredo->data.rcvindex;

	  if (match_rcvindex == 0 || undoredo->data.rcvindex == match_rcvindex)
	    {
	      if (rcvindex)
		{
		  *rcvindex = undoredo->data.rcvindex;
		}
	      if (logs)
		{
		  *logs = (void *) undoredo;
		}
	    }
	  else if (logs)
	    {
	      *logs = (void *) NULL;
	    }

	  LA_LOG_READ_ADD_ALIGN (error, log_size, offset, pageid, pg);
	  if (error == NO_ERROR)
	    {
	      if (is_diff)
		{		/* XOR Redo Data */
		  error = la_get_undoredo_diff (context, &pg, &pageid, &offset, &is_undo_zip, &undo_data, &undo_length);
		  if (error != NO_ERROR)
		    {
		      if (undo_data != NULL)
			{
			  free_and_init (undo_data);
			}
		      return error;
		    }
		}
	      else
		{
		  LA_LOG_READ_ADD_ALIGN (error, GET_ZIP_LEN (undo_length), offset, pageid, pg);
		}
	    }
	}

      break;

    case LOG_UNDO_DATA:
    case LOG_MVCC_UNDO_DATA:
      if (is_mvcc_log == true)
	{
	  log_size = DB_SIZEOF (LOG_REC_MVCC_UNDO);
	}
      else
	{
	  log_size = DB_SIZEOF (LOG_REC_UNDO);
	}

      LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, log_size, offset, pageid, pg);
      if (error == NO_ERROR)
	{
	  if (is_mvcc_log == true)
	    {
	      mvcc_undo = (LOG_REC_MVCC_UNDO *) ((char *) pg->area + offset);
	      undo = &mvcc_undo->undo;
	    }
	  else
	    {
	      undo = (LOG_REC_UNDO *) ((char *) pg->area + offset);
	    }

	  temp_length = undo->length;
	  length = (int) GET_ZIP_LEN (undo->length);

	  if (match_rcvindex == 0 || undo->data.rcvindex == match_rcvindex)
	    {
	      if (logs)
		{
		  *logs = (void *) undo;
		}
	      if (rcvindex)
		{
		  *rcvindex = undo->data.rcvindex;
		}
	    }
	  else if (logs)
	    {
	      *logs = (void *) NULL;
	    }
	  LA_LOG_READ_ADD_ALIGN (error, log_size, offset, pageid, pg);
	}
      break;

    case LOG_REDO_DATA:
    case LOG_MVCC_REDO_DATA:
      if (is_mvcc_log == true)
	{
	  log_size = DB_SIZEOF (LOG_REC_MVCC_REDO);
	}
      else
	{
	  log_size = DB_SIZEOF (LOG_REC_REDO);
	}

      LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, log_size, offset, pageid, pg);
      if (error == NO_ERROR)
	{
	  if (is_mvcc_log == true)
	    {
	      mvcc_redo = (LOG_REC_MVCC_REDO *) ((char *) pg->area + offset);
	      redo = &mvcc_redo->redo;
	    }
	  else
	    {
	      redo = (LOG_REC_REDO *) ((char *) pg->area + offset);
	    }

	  temp_length = redo->length;
	  length = GET_ZIP_LEN (redo->length);

	  if (match_rcvindex == 0 || redo->data.rcvindex == match_rcvindex)
	    {
	      if (logs)
		{
		  *logs = (void *) redo;
		}
	      if (rcvindex)
		{
		  *rcvindex = redo->data.rcvindex;
		}
	    }
	  else if (logs)
	    {
	      *logs = (void *) NULL;
	    }
	  LA_LOG_READ_ADD_ALIGN (error, log_size, offset, pageid, pg);
	}
      break;

    default:
      if (logs)
	{
	  *logs = NULL;
	}

      return error;
    }

  if (error != NO_ERROR)
    {
      if (undo_data != NULL)
	{
	  free_and_init (undo_data);
	}

      return error;
    }

  if (*data == NULL)
    {
      /* general cases, use the pre-allocated buffer */
      *data = (char *) malloc (length);
      is_overflow = true;

      if (*data == NULL)
	{
	  *d_length = 0;
	  if (undo_data != NULL)
	    {
	      free_and_init (undo_data);
	    }

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, length);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  if (ZIP_CHECK (temp_length))
    {
      zip_len = GET_ZIP_LEN (temp_length);
      /* Get Zip Data */
      error = la_log_copy_fromlog (NULL, *data, &zip_len, pageid, offset, pg);
      if (error != NO_ERROR)
	{
	  if (undo_data != NULL)
	    {
	      free_and_init (undo_data);
	    }
	  return error;
	}

      if (zip_len != 0)
	{
	  if (!log_unzip (context->redo_unzip_ptr, zip_len, *data))
	    {
	      if (undo_data != NULL)
		{
		  free_and_init (undo_data);
		}
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_LZ4_DECOMPRESS_FAIL, 0);
	      return ER_IO_LZ4_DECOMPRESS_FAIL;
	    }
	}

      *data =
	la_get_zipped_data (context, diff_rcvindex, undo_data, undo_length, is_diff, is_undo_zip, is_overflow,
			    rec_type, data, &length);
      if (*data == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	}
    }
  else
    {
      /* Get Redo Data */
      error = la_log_copy_fromlog (rec_type ? *rec_type : NULL, *data, &length, pageid, offset, pg);
    }

  *d_length = length;

  if (undo_data != NULL)
    {
      free_and_init (undo_data);
    }

  return error;
}

/*
 * la_get_overflow_update_recdes() - prepare the overflow page update
 *   return: NO_ERROR or error code
 *
 */
static int
la_get_overflow_recdes (LA_APPLY_WORKER_CONTEXT * context, LOG_RECORD_HEADER * log_record, void *logs, RECDES * recdes,
			unsigned int rcvindex)
{
  LOG_LSA current_lsa;
  LOG_LSA prev_lsa;
  LOG_PAGE *current_log_page;
  LOG_RECORD_HEADER *current_log_record;
  LA_OVF_PAGE_LIST *ovf_list_head = NULL;
  LA_OVF_PAGE_LIST *ovf_list_tail = NULL;
  LA_OVF_PAGE_LIST *ovf_list_data = NULL;
  void *log_info;
  bool first = true;
  int copyed_len;
  int area_len;
  int area_offset;
  int error = NO_ERROR;
  int length = 0;

  LSA_COPY (&current_lsa, &log_record->prev_tranlsa);

  while (!LSA_ISNULL (&current_lsa))
    {
      current_log_page = la_get_page (current_lsa.pageid);
      if (current_log_page == NULL)
	{
	  error = er_errid ();
	  while (ovf_list_head != NULL)
	    {
	      ovf_list_data = ovf_list_head;
	      ovf_list_head = ovf_list_head->next;
	      free_and_init (ovf_list_data->data);
	      free_and_init (ovf_list_data);
	    }
	  return error;
	}
      current_log_record = LOG_GET_LOG_RECORD_HEADER (current_log_page, &current_lsa);

      if (current_log_record->trid != log_record->trid || current_log_record->type == LOG_DUMMY_OVF_RECORD)
	{
	  la_release_page_buffer (current_lsa.pageid);
	  break;
	}

      if (current_log_record->type == LOG_DUMMY_OOS_RECORD)
	{
	  /* OOS dummy markers must be handled by the OOS rebuild path, not by overflow recovery. */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		  "unexpected LOG_DUMMY_OOS_RECORD encountered during overflow record reconstruction");
	  while (ovf_list_head)
	    {
	      ovf_list_data = ovf_list_head;
	      ovf_list_head = ovf_list_head->next;
	      free_and_init (ovf_list_data->data);
	      free_and_init (ovf_list_data);
	    }
	  la_release_page_buffer (current_lsa.pageid);
	  return ER_HA_GENERIC_ERROR;
	}
      else if (LOG_IS_REDO_RECORD_TYPE (current_log_record->type) == true)
	{
	  /* process only LOG_REDO_DATA */

	  ovf_list_data = (LA_OVF_PAGE_LIST *) malloc (DB_SIZEOF (LA_OVF_PAGE_LIST));
	  if (ovf_list_data == NULL)
	    {
	      /* malloc failed */
	      while (ovf_list_head)
		{
		  ovf_list_data = ovf_list_head;
		  ovf_list_head = ovf_list_head->next;
		  free_and_init (ovf_list_data->data);
		  free_and_init (ovf_list_data);
		}

	      la_release_page_buffer (current_lsa.pageid);

	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, DB_SIZEOF (LA_OVF_PAGE_LIST));
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }

	  memset (ovf_list_data, 0, DB_SIZEOF (LA_OVF_PAGE_LIST));
	  error =
	    la_get_log_data (context, current_log_record, &current_lsa, current_log_page, rcvindex, NULL, &log_info,
			     NULL, &ovf_list_data->data, &ovf_list_data->length);

	  if (error == NO_ERROR && log_info && ovf_list_data->data)
	    {
	      /* add to linked-list */
	      if (ovf_list_head == NULL)
		{
		  ovf_list_head = ovf_list_tail = ovf_list_data;
		}
	      else
		{
		  ovf_list_data->next = ovf_list_head;
		  ovf_list_head = ovf_list_data;
		}

	      length += ovf_list_data->length;
	    }
	  else
	    {
	      if (ovf_list_data->data != NULL)
		{
		  free_and_init (ovf_list_data->data);
		}
	      free_and_init (ovf_list_data);
	    }
	  if (error == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      la_release_page_buffer (current_lsa.pageid);
	      while (ovf_list_head != NULL)
		{
		  ovf_list_data = ovf_list_head;
		  ovf_list_head = ovf_list_head->next;
		  free_and_init (ovf_list_data->data);
		  free_and_init (ovf_list_data);
		}
	      return error;
	    }
	}

      /* the page is shared with the other workers and may be replaced as soon as it is released, so the
       * record's backward link is taken before releasing it */
      LSA_COPY (&prev_lsa, &current_log_record->prev_tranlsa);
      la_release_page_buffer (current_lsa.pageid);
      LSA_COPY (&current_lsa, &prev_lsa);
    }

  assert (recdes != NULL);

  error = la_realloc_recdes_data (context, recdes, length);
  if (error != NO_ERROR)
    {
      /* malloc failed: clear linked-list */
      while (ovf_list_head)
	{
	  ovf_list_data = ovf_list_head;
	  ovf_list_head = ovf_list_head->next;
	  free_and_init (ovf_list_data->data);
	  free_and_init (ovf_list_data);
	}

      return error;
    }

  /* make record description */
  copyed_len = 0;
  while (ovf_list_head)
    {
      ovf_list_data = ovf_list_head;
      ovf_list_head = ovf_list_head->next;

      if (first)
	{
	  area_offset = offsetof (LA_OVF_FIRST_PART, data);
	  first = false;
	}
      else
	{
	  area_offset = offsetof (LA_OVF_REST_PARTS, data);
	}
      area_len = ovf_list_data->length - area_offset;
      memcpy (recdes->data + copyed_len, ovf_list_data->data + area_offset, area_len);
      copyed_len += area_len;

      free_and_init (ovf_list_data->data);
      free_and_init (ovf_list_data);
    }

  recdes->length = length;

  return error;
}

/*
 * la_set_apply_item_error() - set the error of a replication item that cannot be applied
 *   return: ER_HA_GENERIC_ERROR
 *   function(in): the function that found the problem
 *   what(in): what was unexpected, e.g. "record type"
 *   value(in): the unexpected value
 *   lsa(in): position of the log record
 *   class_name(in): class of the item, or NULL
 *
 * Note:
 *   la_apply_repl_log decides from the error set whether to skip, retry or stop, so an item must not fail
 *   with no error set.
 */
static int
la_set_apply_item_error (const char *function, const char *what, int value, const LOG_LSA * lsa, const char *class_name)
{
  char message[LINE_MAX];

  snprintf (message, sizeof (message), "%s: unexpected %s %d at %lld|%d (class %s)", function, what, value,
	    LSA_AS_ARGS (lsa), (class_name != NULL) ? class_name : "-");
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, message);

  return ER_HA_GENERIC_ERROR;
}

typedef struct la_oos_chunk LA_OOS_CHUNK;
struct la_oos_chunk
{
  char *alloc_data;		/* chunk log data including OOS_RECORD_HEADER */
  int length;			/* OOS body length excluding OOS_RECORD_HEADER */
};

static void
la_free_oos_chunks (LA_OOS_CHUNK * chunks, int chunk_count)
{
  int i;

  if (chunks == NULL)
    {
      return;
    }

  for (i = 0; i < chunk_count; i++)
    {
      if (chunks[i].alloc_data != NULL)
	{
	  free_and_init (chunks[i].alloc_data);
	}
    }

  free_and_init (chunks);
}

static void
la_release_oos_log_data (LOG_PAGE ** log_page, LOG_LSA * lsa, char **chunk_data)
{
  if (*chunk_data != NULL)
    {
      free_and_init (*chunk_data);
    }

  if (*log_page != NULL)
    {
      la_release_page_buffer (lsa->pageid);
      *log_page = NULL;
    }
}

static int
la_set_oos_rebuild_error (const char *message)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, message);
  return ER_HA_GENERIC_ERROR;
}

static int
la_append_oos_chunk (LA_OOS_CHUNK ** chunks, int *chunk_count, int *chunk_capacity, char **chunk_data,
		     int chunk_body_length)
{
  LA_OOS_CHUNK *new_chunks = NULL;
  int new_capacity;
  int new_size;

  assert (chunks != NULL);
  assert (chunk_count != NULL);
  assert (chunk_capacity != NULL);
  assert (chunk_data != NULL);

  if (*chunk_count >= *chunk_capacity)
    {
      new_capacity = (*chunk_capacity == 0) ? 4 : (*chunk_capacity * 2);
      new_size = DB_SIZEOF (LA_OOS_CHUNK) * new_capacity;
      new_chunks = (LA_OOS_CHUNK *) realloc (*chunks, new_size);
      if (new_chunks == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, new_size);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      *chunks = new_chunks;
      *chunk_capacity = new_capacity;
    }

  (*chunks)[*chunk_count].alloc_data = *chunk_data;
  (*chunks)[*chunk_count].length = chunk_body_length;
  *chunk_data = NULL;
  (*chunk_count)++;

  return NO_ERROR;
}

/*
 * la_rebuild_oos_recdes() - rebuild a multi-chunk OOS record from log records
 *   return: NO_ERROR or error code
 *   context(in): the worker's apply context
 *   lsa(in): LSA of the first logged OOS chunk (master's tail chunk)
 *   recdes(out): merged OOS record description
 *   head_oid_out(out): master's chunk_index=0 OID — used as sql.log cache key.
 *                     May be NULL if the caller does not need it.
 *
 * Note:
 *   Multi-chunk OOS chunks are logged from tail to head. This function follows
 *   the log chain from the first logged chunk, validates every OOS chunk, and
 *   rebuilds a single OOS record for the applier.
 *   On error, recdes may be partially initialized and must not be consumed by
 *   the caller.
 */
static int
la_rebuild_oos_recdes (LA_APPLY_WORKER_CONTEXT * context, LOG_LSA * lsa, RECDES * recdes, OID * head_oid_out)
{
  LOG_LSA current_lsa;
  TRANID trid = NULL_TRANID;
  INT64 total_data_length = -1;
  int total_body_length = 0;
  int error = NO_ERROR;
  bool found_head_chunk = false;
  LA_OOS_CHUNK *chunks = NULL;
  int chunk_count = 0;
  int chunk_capacity = 0;

  assert (lsa != NULL);
  assert (recdes != NULL);

  if (head_oid_out != NULL)
    {
      OID_SET_NULL (head_oid_out);
    }

  LSA_COPY (&current_lsa, lsa);

  while (!LSA_ISNULL (&current_lsa))
    {
      LOG_LSA next_lsa = NULL_LSA;
      LOG_PAGE *current_log_page = la_get_page (current_lsa.pageid);
      LOG_RECORD_HEADER *current_log_record;
      unsigned int rcvindex = 0;
      void *log_info = NULL;
      char rec_type_area[DB_SIZEOF (INT16)] = { 0 };
      char *rec_type = rec_type_area;
      char *chunk_data = NULL;
      int chunk_length = 0;

      if (current_log_page == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	  if (error == NO_ERROR)
	    {
	      error = ER_FAILED;
	    }
	  la_free_oos_chunks (chunks, chunk_count);
	  return error;
	}

      current_log_record = LOG_GET_LOG_RECORD_HEADER (current_log_page, &current_lsa);
      LSA_COPY (&next_lsa, &current_log_record->forw_lsa);

      if (trid == NULL_TRANID)
	{
	  trid = current_log_record->trid;
	}

      if (current_log_record->trid == trid
	  && (LOG_IS_UNDOREDO_RECORD_TYPE (current_log_record->type)
	      || LOG_IS_REDO_RECORD_TYPE (current_log_record->type)))
	{
	  LOG_LSA temp_lsa;
	  OOS_RECORD_HEADER oos_header;
	  int chunk_body_length;

	  LSA_COPY (&temp_lsa, &current_lsa);
	  error =
	    la_get_log_data (context, current_log_record, &temp_lsa, current_log_page, RVOOS_INSERT, &rcvindex,
			     &log_info, &rec_type, &chunk_data, &chunk_length);
	  if (error != NO_ERROR)
	    {
	      la_release_oos_log_data (&current_log_page, &current_lsa, &chunk_data);
	      la_free_oos_chunks (chunks, chunk_count);
	      return error;
	    }

	  if (log_info != NULL)
	    {
	      if (rec_type == NULL || *(INT16 *) rec_type != REC_HOME || chunk_length < OOS_RECORD_HEADER_SIZE)
		{
		  error = la_set_oos_rebuild_error ("invalid multi-chunk OOS log data");
		  la_release_oos_log_data (&current_log_page, &current_lsa, &chunk_data);
		  la_free_oos_chunks (chunks, chunk_count);
		  return error;
		}

	      memcpy (&oos_header, chunk_data, sizeof (oos_header));

	      if (total_data_length < 0)
		{
		  total_data_length = oos_header.total_data_length;
		}
	      else if (total_data_length != oos_header.total_data_length)
		{
		  error = la_set_oos_rebuild_error ("mismatched multi-chunk OOS total size");
		  la_release_oos_log_data (&current_log_page, &current_lsa, &chunk_data);
		  la_free_oos_chunks (chunks, chunk_count);
		  return error;
		}

	      chunk_body_length = chunk_length - OOS_RECORD_HEADER_SIZE;
	      total_body_length += chunk_body_length;
	      if (total_body_length > total_data_length)
		{
		  error = la_set_oos_rebuild_error ("multi-chunk OOS body length exceeds total size");
		  la_release_oos_log_data (&current_log_page, &current_lsa, &chunk_data);
		  la_free_oos_chunks (chunks, chunk_count);
		  return error;
		}

	      error = la_append_oos_chunk (&chunks, &chunk_count, &chunk_capacity, &chunk_data, chunk_body_length);
	      if (error != NO_ERROR)
		{
		  la_release_oos_log_data (&current_log_page, &current_lsa, &chunk_data);
		  la_free_oos_chunks (chunks, chunk_count);
		  return error;
		}

	      if (oos_header.chunk_index == 0)
		{
		  found_head_chunk = true;

		  /* Capture master's head OID for the sql.log cache key.
		   * OOS log records stuff slotid into LOG_DATA.offset
		   * (oos_log_insert_physical), so unpack the same way. */
		  if (head_oid_out != NULL && log_info != NULL)
		    {
		      LOG_DATA *logdata = NULL;
		      switch (current_log_record->type)
			{
			case LOG_UNDOREDO_DATA:
			case LOG_DIFF_UNDOREDO_DATA:
			  logdata = &((LOG_REC_UNDOREDO *) log_info)->data;
			  break;
			case LOG_MVCC_UNDOREDO_DATA:
			case LOG_MVCC_DIFF_UNDOREDO_DATA:
			  logdata = &((LOG_REC_MVCC_UNDOREDO *) log_info)->undoredo.data;
			  break;
			case LOG_REDO_DATA:
			  logdata = &((LOG_REC_REDO *) log_info)->data;
			  break;
			case LOG_MVCC_REDO_DATA:
			  logdata = &((LOG_REC_MVCC_REDO *) log_info)->redo.data;
			  break;
			default:
			  break;
			}
		      if (logdata != NULL && logdata->rcvindex == RVOOS_INSERT)
			{
			  head_oid_out->volid = logdata->volid;
			  head_oid_out->pageid = logdata->pageid;
			  head_oid_out->slotid = logdata->offset;
			}
		    }
		}
	    }
	}

      la_release_oos_log_data (&current_log_page, &current_lsa, &chunk_data);

      if (found_head_chunk)
	{
	  int offset = OOS_RECORD_HEADER_SIZE;
	  /* Zero the trailing struct padding before setting the fields: this header is memcpy'd whole
	   * into recdes->data, and an aggregate initializer leaves the pad bytes indeterminate (see the
	   * matching note in oos_prepend_header). */
	  OOS_RECORD_HEADER merged_header;
	  int chunk_index;

	  memset (&merged_header, 0, sizeof (merged_header));
	  merged_header.total_data_length = total_data_length;
	  merged_header.chunk_index = 0;
	  OID_SET_NULL (&merged_header.next_chunk_oid);
	  /* The merged image is transient applier memory: locator_oos_insert_force strips this header
	   * and the slave's own oos_insert issues the identity stamp, so NULL is right here. */
	  LSA_SET_NULL (&merged_header.next_chunk_stamp);
	  LSA_SET_NULL (&merged_header.identity_stamp);

	  if (total_body_length != total_data_length)
	    {
	      error = la_set_oos_rebuild_error ("incomplete multi-chunk OOS record");
	      break;
	    }

	  /* The reassembled value lands in one RECDES, whose length is an int.  A chain longer than that
	   * is only produced by the streamed internal LOB writer, whose chunks are applied one by one and
	   * therefore never reach this reassembly path; reject it instead of truncating. */
	  if (total_data_length > (INT64) INT_MAX - OOS_RECORD_HEADER_SIZE)
	    {
	      error = la_set_oos_rebuild_error ("multi-chunk OOS record too long to reassemble");
	      break;
	    }

	  error = la_realloc_recdes_data (context, recdes, (int) total_data_length + OOS_RECORD_HEADER_SIZE);
	  if (error != NO_ERROR)
	    {
	      break;
	    }

	  recdes->type = REC_HOME;
	  recdes->length = (int) total_data_length + OOS_RECORD_HEADER_SIZE;
	  memcpy (recdes->data, &merged_header, OOS_RECORD_HEADER_SIZE);

	  for (chunk_index = chunk_count - 1; chunk_index >= 0; chunk_index--)
	    {
	      memcpy (recdes->data + offset, chunks[chunk_index].alloc_data + OOS_RECORD_HEADER_SIZE,
		      chunks[chunk_index].length);
	      offset += chunks[chunk_index].length;
	    }

	  la_free_oos_chunks (chunks, chunk_count);

	  return NO_ERROR;
	}

      LSA_COPY (&current_lsa, &next_lsa);
    }

  if (error == NO_ERROR)
    {
      error = la_set_oos_rebuild_error ("missing first chunk while reading multi-chunk OOS record");
    }

  la_free_oos_chunks (chunks, chunk_count);

  return error;
}

/*
 * la_get_next_update_log() - get the right update log
 *   return: NO_ERROR or error code
 *   prev_lrec(in):  prev log record
 *   pgptr(in):  the start log page pointer
 *   logs(out) : the specialized log info
 *   rec_type(out) : the type of RECDES
 *   data(out) : the log data
 *   d_length(out): the length of data
 *
 * Note:
 *      When the applier meets the REC_ASSIGN_ADDRESS or REC_RELOCATION
 *      record, it should fetch the real UPDATE log record to be processed.
 */
static int
la_get_next_update_log (LA_APPLY_WORKER_CONTEXT * context, LOG_RECORD_HEADER * prev_lrec, LOG_PAGE * pgptr, void **logs,
			char **rec_type, char **data, int *d_length)
{
  LOG_PAGE *pg;
  LOG_LSA lsa;
  PGLENGTH offset;
  int length;			/* type change PGLENGTH -> int */
  int log_size;
  LOG_PAGEID pageid;
  int error = NO_ERROR;
  LOG_RECORD_HEADER *lrec;
  LOG_REC_UNDOREDO *undoredo;
  LOG_REC_UNDOREDO *prev_log;
  LOG_REC_MVCC_UNDOREDO *mvcc_undoredo = NULL;
  int zip_len = 0;
  int temp_length = 0;
  int undo_length = 0;

  bool is_undo_zip = false;
  bool is_mvcc_log = false;

  char *undo_data = NULL;
  LOG_ZIP *redo_unzip_data = NULL;

  bool is_diff = false;
  LOG_RCVINDEX diff_rcvindex = RV_NOT_DEFINED;

  pg = pgptr;
  LSA_COPY (&lsa, &prev_lrec->forw_lsa);
  prev_log = *(LOG_REC_UNDOREDO **) logs;

  redo_unzip_data = context->redo_unzip_ptr;

  while (true)
    {
      while (pg && pg->hdr.logical_pageid == lsa.pageid)
	{
	  lrec = LOG_GET_LOG_RECORD_HEADER (pg, &lsa);
	  if (lrec->trid == prev_lrec->trid && LOG_IS_UNDOREDO_RECORD_TYPE (lrec->type))
	    {
	      if (LOG_IS_DIFF_UNDOREDO_TYPE (lrec->type) == true)
		{
		  is_diff = true;
		}
	      else
		{
		  is_diff = false;
		}

	      if (LOG_IS_MVCC_OP_RECORD_TYPE (lrec->type) == true)
		{
		  is_mvcc_log = true;
		  log_size = DB_SIZEOF (LOG_REC_MVCC_UNDOREDO);
		}
	      else
		{
		  is_mvcc_log = false;
		  log_size = DB_SIZEOF (LOG_REC_UNDOREDO);
		}

	      offset = DB_SIZEOF (LOG_RECORD_HEADER) + lsa.offset;
	      pageid = lsa.pageid;
	      LA_LOG_READ_ALIGN (error, offset, pageid, pg);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	      LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, log_size, offset, pageid, pg);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	      if (is_mvcc_log == true)
		{
		  mvcc_undoredo = (LOG_REC_MVCC_UNDOREDO *) ((char *) pg->area + offset);
		  undoredo = &mvcc_undoredo->undoredo;
		}
	      else
		{
		  undoredo = (LOG_REC_UNDOREDO *) ((char *) pg->area + offset);
		}

	      undo_length = undoredo->ulength;
	      temp_length = undoredo->rlength;
	      length = GET_ZIP_LEN (undoredo->rlength);
	      diff_rcvindex = undoredo->data.rcvindex;

	      if ((undoredo->data.rcvindex == RVHF_UPDATE || undoredo->data.rcvindex == RVHF_UPDATE_NOTIFY_VACUUM)
		  && undoredo->data.pageid == prev_log->data.pageid
		  && undoredo->data.offset == prev_log->data.offset && undoredo->data.volid == prev_log->data.volid)
		{
		  LA_LOG_READ_ADD_ALIGN (error, log_size, offset, pageid, pg);
		  if (error != NO_ERROR)
		    {
		      return error;
		    }
		  if (is_diff)
		    {
		      error = la_get_undoredo_diff (context, &pg, &pageid, &offset, &is_undo_zip, &undo_data,
						    &undo_length);
		      if (error != NO_ERROR)
			{

			  if (undo_data != NULL)
			    {
			      free_and_init (undo_data);
			    }
			  return error;
			}
		    }
		  else
		    {
		      LA_LOG_READ_ADD_ALIGN (error, GET_ZIP_LEN (undo_length), offset, pageid, pg);
		    }

		  if (error != NO_ERROR)
		    {
		      if (undo_data != NULL)
			{
			  free_and_init (undo_data);
			}
		      return error;
		    }

		  if (ZIP_CHECK (temp_length))
		    {
		      zip_len = GET_ZIP_LEN (temp_length);
		      error = la_log_copy_fromlog (NULL, *data, &zip_len, pageid, offset, pg);
		      if (error != NO_ERROR)
			{
			  if (undo_data != NULL)
			    {
			      free_and_init (undo_data);
			    }
			  return error;
			}

		      if (zip_len != 0)
			{
			  if (!log_unzip (redo_unzip_data, zip_len, *data))
			    {
			      if (undo_data != NULL)
				{
				  free_and_init (undo_data);
				}
			      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_LZ4_DECOMPRESS_FAIL, 0);
			      return ER_IO_LZ4_DECOMPRESS_FAIL;
			    }
			}

		      *data =
			la_get_zipped_data (context, diff_rcvindex, undo_data, undo_length, is_diff, is_undo_zip, false,
					    rec_type, data, &length);
		      if (*data == NULL)
			{
			  assert (er_errid () != NO_ERROR);
			  error = er_errid ();
			}
		    }
		  else
		    {
		      error = la_log_copy_fromlog (rec_type ? *rec_type : NULL, *data, &length, pageid, offset, pg);
		    }

		  *d_length = length;

		  if (undo_data != NULL)
		    {
		      free_and_init (undo_data);
		    }

		  return error;
		}
	    }
	  else if (lrec->trid == prev_lrec->trid && (lrec->type == LOG_COMMIT || lrec->type == LOG_ABORT))
	    {
	      return ER_GENERIC_ERROR;
	    }
	  LSA_COPY (&lsa, &lrec->forw_lsa);
	}

      pg = la_get_page (lsa.pageid);
      if (pg == NULL)
	{
	  return er_errid ();
	}
    }

  return error;
}

static int
la_get_relocation_recdes (LA_APPLY_WORKER_CONTEXT * context, LOG_RECORD_HEADER * lrec, LOG_PAGE * pgptr,
			  unsigned int match_rcvindex, void **logs, char **rec_type, RECDES * recdes)
{
  LOG_RECORD_HEADER *tmp_lrec;
  unsigned int rcvindex;
  LOG_PAGE *pg = pgptr;
  LOG_LSA lsa;
  int error = NO_ERROR;

  LSA_COPY (&lsa, &lrec->prev_tranlsa);
  if (!LSA_ISNULL (&lsa))
    {
      pg = la_get_page (lsa.pageid);
      if (pg == NULL)
	{
	  return er_errid ();
	}
      tmp_lrec = LOG_GET_LOG_RECORD_HEADER (pg, &lsa);
      if (tmp_lrec->trid != lrec->trid)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, lsa.pageid);
	  error = ER_LOG_PAGE_CORRUPTED;
	}
      else
	{
	  error =
	    la_get_log_data (context, tmp_lrec, &lsa, pg, RVHF_INSERT_NEWHOME, &rcvindex, logs, rec_type,
			     &recdes->data, &recdes->length);
	}
      la_release_page_buffer (lsa.pageid);
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, lsa.pageid);
      error = ER_LOG_PAGE_CORRUPTED;
    }

  return error;
}

/*
 * la_get_recdes() - get the record description from the log file
 *   return: NO_ERROR or error code
 *    lsa: lsa
 *    pgptr: point to the target log page
 *    recdes(out): record description (output)
 *    rcvindex(out): recovery index (output)
 *    rec_type(out): record type (output)
 *    is_mvcc_class: true if the recdes relates to the mvcc class or otherwise false
 *
 * Note:
 *     To replicate the data, we have to filter the record descripion
 *     from the log record. This function retrieves the record description
 *     for the given lsa.
 */
static int
la_get_recdes (LA_APPLY_WORKER_CONTEXT * context, LOG_LSA * lsa, LOG_PAGE * pgptr, RECDES * recdes,
	       unsigned int *rcvindex, char *rec_type, bool is_mvcc_class)
{
  LOG_RECORD_HEADER *lrec;
  LOG_PAGE *pg;
  int error = NO_ERROR;
  void *logs = NULL;

  pg = pgptr;
  lrec = LOG_GET_LOG_RECORD_HEADER (pg, lsa);

  error = la_get_log_data (context, lrec, lsa, pg, 0, rcvindex, &logs, &rec_type, &recdes->data, &recdes->length);

  if (error == NO_ERROR && logs != NULL)
    {
      recdes->type = *(INT16 *) (rec_type);
    }
  else
    {
      /* logged in release builds too, with the details the error message below leaves out */
      _er_log_debug (ARG_FILE_LINE,
		     "la_get_recdes: cannot get the log record at %lld|%d (log page %lld, record type %d, "
		     "error %d, data %s)\n", (long long) lsa->pageid, (int) lsa->offset,
		     (long long) pg->hdr.logical_pageid, (int) lrec->type, error,
		     (logs == NULL) ? "missing" : "present");
      if (error != NO_ERROR)
	{
	  return error;
	}

      return la_set_apply_item_error ("la_get_recdes", "missing data of log record type", (int) lrec->type, lsa, NULL);
    }

  /* Now.. we have to process overflow pages */
  if (*rcvindex == RVOVF_CHANGE_LINK)
    {
      /* if overflow page update */
      error = la_get_overflow_recdes (context, lrec, logs, recdes, RVOVF_PAGE_UPDATE);
      recdes->type = REC_BIGONE;
    }
  else if (recdes->type == REC_BIGONE)
    {
      /* if overflow page insert */
      error = la_get_overflow_recdes (context, lrec, logs, recdes, RVOVF_NEWPAGE_INSERT);
    }
  else if (*rcvindex == RVHF_INSERT && recdes->type == REC_ASSIGN_ADDRESS)
    {
      error = la_get_next_update_log (context, lrec, pg, &logs, &rec_type, &recdes->data, &recdes->length);
      if (error == NO_ERROR)
	{
	  recdes->type = *(INT16 *) (rec_type);
	  if (recdes->type == REC_BIGONE)
	    {
	      error = la_get_overflow_recdes (context, lrec, logs, recdes, RVOVF_NEWPAGE_INSERT);
	    }
	}
    }
  else if ((*rcvindex == RVHF_UPDATE || *rcvindex == RVHF_UPDATE_NOTIFY_VACUUM) && recdes->type == REC_RELOCATION)
    {
      error = la_get_relocation_recdes (context, lrec, pg, 0, &logs, &rec_type, recdes);
      if (error == NO_ERROR)
	{
	  recdes->type = *(INT16 *) (rec_type);
	}
    }

  if (error != NO_ERROR)
    {
      return error;
    }

  if (*rcvindex == RVHF_MVCC_INSERT && recdes->type != REC_BIGONE)
    {
      la_make_room_for_mvcc_insid (recdes);
    }

  /*
   * This log record is generated by the bulk operation of the loaddb utility on the CS-mode.
   * So, the recdes needs to convert to the mvcc style to process it on the slave node.
   *
   * Note:
   *   The execution of insert statement on the SA-mode also generates this kind of log record.
   *   But, it doesn't create any replication log record. So, we don't need to consider it.
   */
  if (is_mvcc_class && *rcvindex == RVHF_INSERT && recdes->type != REC_BIGONE)
    {
      int repid_and_flag_bits = 0;

      repid_and_flag_bits = OR_GET_RECORD_REPID_AND_FLAGS (recdes->data);

#if !defined (NDEBUG)
      {
	char mvcc_flag;

	mvcc_flag = (char) ((repid_and_flag_bits >> OR_RECORD_FLAG_SHIFT_BITS) & OR_RECORD_MVCC_FLAG_MASK);
	/* The record may already carry non-MVCC metadata; only MVCC lifecycle flags must be absent here. */
	assert ((mvcc_flag & (OR_MVCC_FLAG_VALID_INSID | OR_MVCC_FLAG_VALID_DELID
			      | OR_MVCC_FLAG_VALID_PREV_VERSION)) == 0);
      }
#endif

      repid_and_flag_bits |= (OR_MVCC_FLAG_VALID_INSID << OR_RECORD_FLAG_SHIFT_BITS);

      OR_PUT_INT (recdes->data, repid_and_flag_bits);

      la_make_room_for_mvcc_insid (recdes);

      // It will be coverted to REC_BIGONE which contains all mvcc flags on. 
      if (recdes->length > la_Info.maxslotted_reclength)
	{
	  repid_and_flag_bits |=
	    ((OR_MVCC_FLAG_VALID_DELID | OR_MVCC_FLAG_VALID_PREV_VERSION) << OR_RECORD_FLAG_SHIFT_BITS);

	  OR_PUT_INT (recdes->data, repid_and_flag_bits);

	  la_make_room_for_mvcc_delid_and_prev_ver (recdes);
	}
    }

  return error;
}

static LOG_REC_HA_SERVER_STATE *
la_get_ha_server_state (LOG_PAGE * pgptr, LOG_LSA * lsa)
{
  LOG_REC_HA_SERVER_STATE *state = NULL;
  int error = NO_ERROR;
  LOG_PAGEID pageid;
  PGLENGTH offset;
  int length;
  LOG_PAGE *pg;

  pageid = lsa->pageid;
  offset = DB_SIZEOF (LOG_RECORD_HEADER) + lsa->offset;
  pg = pgptr;

  length = DB_SIZEOF (LOG_REC_HA_SERVER_STATE);
  LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, length, offset, pageid, pg);
  if (error == NO_ERROR)
    {
      state = (LOG_REC_HA_SERVER_STATE *) ((char *) pg->area + offset);
    }

  return state;
}

/*
 * la_flush_repl_items() - flush stored repl items to server
 *   return: NO_ERROR or error code
 *   immediate(in): whether to immediately flush or not
 *
 * Note: marker_class_oid identifies internal rows whose failure must abort the worker transaction.
 */
static int
la_flush_repl_items (bool immediate, LA_STATS * stats, const OID * marker_class_oid)
{
  int error = NO_ERROR;
  int la_err_code = ER_FAILED;
  WS_REPL_FLUSH_ERR *flush_err;
  MOP class_mop = NULL;
  const char *class_name = "UNKNOWN CLASS";
  const char *server_err_msg = "UNKOWN";
  char pkey_str[256];
  char buf[LINE_MAX];
  int num_repl_objs;

  string_buffer sb;

  num_repl_objs = __gv_loc_repl.ws_get_repl_obj_count ();

  if (num_repl_objs == 0)
    {
      stats->num_unflushed = 0;
      return NO_ERROR;
    }

  stats->num_unflushed = num_repl_objs;

  /* An OOS group has to reach the server in one call with its heap record, so hold it even past the limit; the
   * pool lends the items beyond it areas of their own. A group is one row's OOS values: LOB chunks never hold one. */
  if (immediate == false && la_oos_pending_flush)
    {
      return NO_ERROR;
    }

  if (num_repl_objs >= LA_MAX_UNFLUSHED_REPL_ITEMS || immediate == true)
    {
      error = __gv_loc_repl.locator_repl_flush_all ();
      if (error == ER_LC_PARTIALLY_FAILED_TO_FLUSH)
	{
	  while (true)
	    {
	      flush_err = __gv_loc_repl.ws_get_repl_error_from_error_link ();
	      if (flush_err == NULL)
		{
		  break;
		}

	      class_mop = ws_mop (&flush_err->class_oid, sm_Root_class_mop);
	      if (class_mop != NULL && class_mop->object != NULL)
		{
		  class_name = sm_ch_name ((MOBJ) (class_mop->object));
		  assert (class_name != NULL);
		}

	      if (flush_err->error_msg != NULL)
		{
		  server_err_msg = flush_err->error_msg;
		}

	      sb.clear ();
	      db_sprint_value (&flush_err->pkey_value, sb);
	      /* The primary-key text is user data, not a format string. Feed it through
	       * a "%s" conversion so a '%' inside the key can never be interpreted as a
	       * printf directive (e.g. "%n" would corrupt memory). */
	      snprintf (pkey_str, sizeof (pkey_str) - 1, "%s", sb.get_buffer ());

	      if (marker_class_oid != NULL && OID_EQ (&flush_err->class_oid, marker_class_oid))
		{
		  /* A marker must never be skipped: committing without it would permit duplicate replay. */
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_FAILED_TO_APPLY_INSERT, 4,
			  LA_APPLIED_TX_MARKER_NAME, pkey_str, flush_err->error_code, server_err_msg);
		  __gv_loc_repl.ws_free_repl_flush_error (flush_err);
		  __gv_loc_repl.ws_clear_all_repl_errors_of_error_link ();
		  return ER_LC_PARTIALLY_FAILED_TO_FLUSH;
		}

	      if (LC_IS_FLUSH_INSERT (flush_err->operation) == true)
		{
		  la_err_code = ER_HA_LA_FAILED_TO_APPLY_INSERT;
		  if (stats->insert_counter > 0)
		    {
		      stats->insert_counter--;
		    }
		  else
		    {
		      la_Flush_uncounted_inserts++;
		    }
		}
	      else if (LC_IS_FLUSH_UPDATE (flush_err->operation) == true)
		{
		  la_err_code = ER_HA_LA_FAILED_TO_APPLY_UPDATE;
		  if (stats->update_counter > 0)
		    {
		      stats->update_counter--;
		    }
		  else
		    {
		      la_Flush_uncounted_updates++;
		    }
		}
	      else if (flush_err->operation == LC_FLUSH_DELETE)
		{
		  la_err_code = ER_HA_LA_FAILED_TO_APPLY_DELETE;
		  if (stats->delete_counter > 0)
		    {
		      stats->delete_counter--;
		    }
		  else
		    {
		      la_Flush_uncounted_deletes++;
		    }
		}
	      else
		{
		  assert (false);
		}

	      er_stack_push ();
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, la_err_code, 4, class_name, pkey_str, flush_err->error_code,
		      server_err_msg);
	      er_stack_pop ();

	      la_stat_note_error (stats, flush_err->error_code);

	      if (la_restart_on_bulk_flush_error (flush_err->error_code) == true)
		{
		  snprintf (buf, sizeof (buf),
			    "applylogdb will reconnect to server due to a failure in flushing changes. "
			    "class: %s, key: %s, server error: %d, %s", class_name, pkey_str, flush_err->error_code,
			    server_err_msg);
		  er_stack_push ();
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buf);
		  er_stack_pop ();

		  error = ER_LC_PARTIALLY_FAILED_TO_FLUSH;

		  __gv_loc_repl.ws_free_repl_flush_error (flush_err);
		  __gv_loc_repl.ws_clear_all_repl_errors_of_error_link ();

		  return error;
		}

	      __gv_loc_repl.ws_free_repl_flush_error (flush_err);
	    }

	  __gv_loc_repl.ws_clear_all_repl_errors_of_error_link ();
	  error = NO_ERROR;
	}
      else if (error != NO_ERROR)
	{
	  la_stat_note_error (stats, error);
	  __gv_loc_repl.ws_clear_all_repl_errors_of_error_link ();

	  er_stack_push ();
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_FAILED_TO_FLUSH_REPL_ITEMS, 1, error);
	  er_stack_pop ();

	  if (ER_IS_ABORTED_DUE_TO_DEADLOCK (error))
	    {
	      /* A deadlock victim: xlocator_repl_force failed the whole call and the slave transaction is rolled back.
	       * The serial applier got the victim as a row error and reconnected in the process; return the error
	       * util_cs connects again on, so that the applier is not restarted as a new process. The macro also takes
	       * ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED, a transaction aborted as the server went down, which is the
	       * same case: the whole slave transaction is rolled back, so neither can be skipped as a row error by
	       * ha_applylogdb_ignore_error_list, and both are applied again after the reconnection. */
	      snprintf (buf, sizeof (buf),
			"applylogdb will reconnect to server due to a failure in flushing changes. server error: %d",
			error);
	      er_stack_push ();
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buf);
	      er_stack_pop ();

	      return ER_LC_PARTIALLY_FAILED_TO_FLUSH;
	    }

	  return ER_LC_FAILED_TO_FLUSH_REPL_ITEMS;
	}

      stats->num_unflushed = 0;
      la_oos_pending_flush = false;
      la_oos_unpaired_count = 0;
      __gv_loc_repl.ws_clear_all_repl_objs ();
    }

  return error;
}

/*
 * la_repl_add_object : create a replication object and add it to link for bulk flushing
 *    return:
 *    classop(in):
 *    item (in): item
 *    recdes(in): record to be inserted
 */
static int
la_repl_add_object (LA_APPLY_WORKER_CONTEXT * context, MOP classop, LA_ITEM * item, RECDES * recdes)
{
  int error = NO_ERROR;
  int au_save;
  SM_CLASS *class_;
  int pruning_type = DB_NOT_PARTITIONED_CLASS;
  int operation = 0;
  OID *class_oid;
  bool has_index = false;

  assert (classop != NULL && item != NULL);

  class_oid = ws_oid (classop);

  AU_SAVE_AND_DISABLE (au_save);

  /* replication rows go to the WS_REPL_OBJ list, not to dirty MOPs, so no object needs flushing here */

  if (context != NULL && context->cached_class_info_valid && context->cached_class_mop == classop)
    {
      /* a previous row of this transaction read the same class (la_worker_find_class) */
      pruning_type = context->cached_pruning_type;
      has_index = context->cached_has_index;
    }
  else
    {
      error = au_fetch_class (classop, &class_, AU_FETCH_READ, AU_SELECT);
      if (error != NO_ERROR)
	{
	  goto end;
	}

      has_index = classobj_class_has_indexes (class_);

      if (item->item_type != RVREPL_DATA_DELETE)
	{
	  error = sm_partitioned_class_type (classop, &pruning_type, NULL, NULL);
	  if (error != NO_ERROR)
	    {
	      goto end;
	    }

	  /* kept only once the partitioning is known; a delete does not read it */
	  if (context != NULL && context->cached_class_mop == classop)
	    {
	      context->cached_pruning_type = pruning_type;
	      context->cached_has_index = has_index;
	      context->cached_class_info_valid = true;
	    }
	}
    }

  switch (item->item_type)
    {
    case RVREPL_DATA_UPDATE_START:
    case RVREPL_DATA_UPDATE_END:
    case RVREPL_DATA_UPDATE:
      operation = LC_UPDATE_OPERATION_TYPE (pruning_type);
      break;
    case RVREPL_DATA_INSERT:
      operation = LC_INSERT_OPERATION_TYPE (pruning_type);
      break;
    case RVREPL_DATA_DELETE:
      operation = LC_FLUSH_DELETE;
      break;
    case RVREPL_OOS_INSERT:
      operation = LC_FLUSH_INSERT_OOS;
      break;
    case RVREPL_INTERNAL_LOB_INSERT:
      operation = LC_FLUSH_INSERT_INTERNAL_LOB;
      break;
    case RVREPL_OOS_REUSE:
      operation = LC_FLUSH_REUSE_OOS;
      break;
    default:
      assert (false);
    }

  error =
    __gv_loc_repl.ws_add_to_repl_obj_list (class_oid, item->packed_key_value, item->packed_key_value_length,
					   item->rk_metadata, item->rk_metadata_length, recdes, operation, has_index,
					   item->packed_prior_value, item->packed_prior_value_length,
					   item->serial_issue, item->oos_attrid);
end:
  AU_RESTORE (au_save);

  return error;
}

static void
la_set_error_sql_log (const char *class_name, DB_VALUE * key_val)
{
  char sql_log_err[LINE_MAX];
  string_buffer sb;

  sb.clear ();
  db_sprint_value (key_val, sb);
  snprintf (sql_log_err, sizeof (sql_log_err),
	    "failed to write SQL log. class: %s, key: %s", class_name, sb.get_buffer ());

  er_stack_push ();
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, sql_log_err);
  er_stack_pop ();
}

static void
la_log_apply_error (const char *op_name, int err_id, LA_ITEM * item, int error, LA_STATS * stats)
{
  string_buffer sb;
  sb.clear ();
  db_sprint_value (la_get_item_pk_value (item), sb);

#if defined(LA_VERBOSE_DEBUG)
  er_log_debug (ARG_FILE_LINE,
		"%s : error %d %s\n\tclass %s key %s\n", op_name, error, er_msg (), item->class_name, sb.get_buffer ());
#endif

  er_stack_push ();
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE,
	  err_id, 4, item->class_name, sb.get_buffer (), error, "internal client error.");
  er_stack_pop ();

  la_stat_note_error (stats, error);
}

static int
la_write_delete_sql_log (LA_ITEM * item, DB_OBJECT * class_obj)
{
  MOBJ mclass = locator_fetch_class (class_obj, DB_FETCH_CLREAD_INSTREAD);
  if (mclass == NULL)
    {
      return ER_FAILED;
    }

  return sl_write_delete_sql (item->class_name, mclass, la_get_item_pk_value (item));
}

/*
 * la_apply_delete_log() - apply the delete log to the target slave
 *   return: NO_ERROR or error code
 *   context(in): the worker's apply context; unused here, kept so the three apply functions take the same arguments
 *   item(in): replication item
 *   stats(in/out): the transaction's apply statistics
 *
 * Note:
 *      . fetch the class info
 *      . create a replication object to be flushed and add it to a link
 *      . If la_enable_sql_logging(config param is ha_enable_sql_logging) is enabled, the query is written to a file.
 */
static int
la_apply_delete_log (LA_APPLY_WORKER_CONTEXT * context, LA_ITEM * item, LA_STATS * stats)
{
  (void) context;
  DB_OBJECT *class_obj;
  int error = NO_ERROR;

  /* find out class object by class name */
  class_obj = la_worker_find_class (context, item->class_name);
  if (class_obj == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
      goto end;
    }

  if (la_enable_sql_logging && la_can_log_repl_sql (item, class_obj))
    {
      if (la_write_delete_sql_log (item, class_obj) != NO_ERROR)
	{
	  la_set_error_sql_log (item->class_name, &item->key);
	}
    }

  error = la_repl_add_object (context, class_obj, item, NULL);

end:
  if (error != NO_ERROR)
    {
      la_log_apply_error ("apply_delete", ER_HA_LA_FAILED_TO_APPLY_DELETE, item, error, stats);
    }
  else
    {
      la_stat_note_class (stats, item->class_name);
      stats->delete_counter++;
      la_oos_pending_flush = false;
      la_oos_unpaired_count = 0;
      error = la_flush_repl_items (false, stats, NULL);
      if (error == NO_ERROR && __gv_loc_repl.ws_get_repl_obj_count () == 0)
	{
	  /* the flushed objects no longer refer to the pool's records */
	  la_release_oversized_recdes (context);
	}
    }

  return error;
}

static int
la_write_update_sql_log (LA_ITEM * item, DB_OBJECT * class_obj, RECDES * recdes)
{
  MOBJ mclass;
  int au_save;
  DB_VALUE *key;
  DB_OTMPL *inst_tp = NULL;
  int ret = NO_ERROR;

  mclass = locator_fetch_class (class_obj, DB_FETCH_CLREAD_INSTREAD);
  if (mclass == NULL)
    {
      return ER_FAILED;
    }

  AU_SAVE_AND_DISABLE (au_save);

  inst_tp = dbt_create_object_internal (class_obj, false);
  if (inst_tp == NULL)
    {
      ret = ER_FAILED;
      goto end;
    }

  key = la_get_item_pk_value (item);

  if (la_disk_to_obj (mclass, recdes, inst_tp, key) != NO_ERROR)
    {
      ret = ER_FAILED;
      goto end;
    }

  if (sl_write_update_sql (inst_tp, key, la_sql_log_lobs.data (), (int) la_sql_log_lobs.size ()) != NO_ERROR)
    {
      ret = ER_FAILED;
    }

end:
  AU_RESTORE (au_save);

  if (inst_tp)
    {
      if (inst_tp->object)
	{
	  ws_release_user_instance (inst_tp->object);
	  ws_decache (inst_tp->object);
	}
      dbt_abort_object (inst_tp);
    }

  return ret;
}

/*
 * la_can_log_repl_sql() - check whether a SQL log can use the row log's RK
 *   return: true if the local RK matches, false otherwise
 *   item(in): row log with the digest of the master's RK descriptor
 *   class_obj(in): local class used to select an RK
 * Note: A different RK could make the SQL log's WHERE clause target another row.
 */
static bool
la_can_log_repl_sql (LA_ITEM * item, DB_OBJECT * class_obj)
{
  char *local = NULL;
  int length = 0;

  er_stack_push ();
  int error = repl_key_from_class (class_obj, &local, &length);
  bool matches = false;

  if (error == NO_ERROR)
    {
      /* Only the RK digest that leads the metadata is compared here. The layout digest after it is checked by the
       * server when it applies the row image, after this SQL log is written. */
      int digest_length = item->rk_metadata_length < REPL_KEY_DIGEST_SIZE ? item->rk_metadata_length
	: REPL_KEY_DIGEST_SIZE;
      matches = repl_key_matches_digest (item->rk_metadata, digest_length, local, length);
    }

  if (local != NULL)
    {
      free_and_init (local);
    }

  er_stack_pop ();
  return matches;
}

/*
 * la_apply_update_log() - apply the update log to the target slave using server side update
 *   return: NO_ERROR or error code
 *   context(in): the worker's apply context
 *   item : replication item
 *   stats(in/out): the transaction's apply statistics
 *
 * Note:
 *      Apply the update log to the target slave.
 *      . get the target log page
 *      . get the record description
 *      . fetch the class info
 *      . create a replication object to be flushed and add it to a link
 *      . If la_enable_sql_logging(config param is ha_enable_sql_logging) is enabled, the query is written to a file.
 */
static int
la_apply_update_log (LA_APPLY_WORKER_CONTEXT * context, LA_ITEM * item, LA_STATS * stats)
{
  int error = NO_ERROR;
  unsigned int rcvindex;
  RECDES *recdes = NULL;
  LOG_PAGE *pgptr = NULL;
  LOG_PAGEID old_pageid = NULL_PAGEID;
  DB_OBJECT *class_obj;

  /* An update record without a log position was rolled back on the master before the row was changed (its
   * statement failed, for example in the foreign key check) and was still written at commit. There is no after
   * image to apply, so the item is complete as it is. Fetching the page would fail without setting an error and
   * return whatever error id the thread last had. */
  if (LSA_ISNULL (&item->target_lsa))
    {
      bool trace_enabled = la_wset_trace_is_enabled (2);

      if (trace_enabled)
	{
	  string_buffer sb;

	  db_sprint_value (la_get_item_pk_value (item), sb);
	  LA_WSET_TRACE_IF (trace_enabled,
			    "worker skip update without log position worker=%zu class=%s pk=%.255s\n",
			    (size_t) context->worker_idx, item->class_name, sb.get_buffer ());
	}

      return NO_ERROR;
    }

  /* get the target log page */
  old_pageid = item->target_lsa.pageid;
  pgptr = la_get_page (old_pageid);
  if (pgptr == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  recdes = la_assign_recdes_from_pool (context);
  if (recdes == NULL)
    {
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }

  /* retrieve the target record description */
  error = la_get_recdes (context, &item->target_lsa, pgptr, recdes, &rcvindex, (char *) &context->rec_type, false);
  if (error != NO_ERROR)
    {
      goto end;
    }

  if (recdes->type == REC_ASSIGN_ADDRESS || recdes->type == REC_RELOCATION)
    {
      error = la_set_apply_item_error ("la_apply_update_log", "record type", (int) recdes->type, &item->target_lsa,
				       item->class_name);

      goto end;
    }

  if (rcvindex != RVHF_UPDATE && rcvindex != RVOVF_CHANGE_LINK && rcvindex != RVHF_MVCC_INSERT
      && rcvindex != RVHF_UPDATE_NOTIFY_VACUUM && rcvindex != RVHF_INSERT_NEWHOME)
    {
      error = la_set_apply_item_error ("la_apply_update_log", "recovery index", (int) rcvindex, &item->target_lsa,
				       item->class_name);

      goto end;
    }

  class_obj = la_worker_find_class (context, item->class_name);
  if (class_obj == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }

  /*
   * regardless of the success or failure of obj_repl_update_object,
   * we should write sql log.
   */

  if (la_enable_sql_logging && la_can_log_repl_sql (item, class_obj))
    {
      int ret;

      er_stack_push ();
      ret = la_write_update_sql_log (item, class_obj, recdes);
      er_stack_pop ();

      if (ret != NO_ERROR)
	{
	  la_set_error_sql_log (item->class_name, la_get_item_pk_value (item));
	}
    }

  error = la_repl_add_object (context, class_obj, item, recdes);

end:
  if (error != NO_ERROR)
    {
      /* no repl object points to the recdes */
      if (recdes != NULL)
	{
	  la_return_recdes_to_pool (context, recdes);
	}
      la_log_apply_error ("apply_update", ER_HA_LA_FAILED_TO_APPLY_UPDATE, item, error, stats);
    }
  else
    {
      la_stat_note_class (stats, item->class_name);
      stats->update_counter++;
      la_oos_pending_flush = false;
      la_oos_unpaired_count = 0;
      error = la_flush_repl_items (false, stats, NULL);
      if (error == NO_ERROR && __gv_loc_repl.ws_get_repl_obj_count () == 0)
	{
	  /* the flushed objects no longer refer to the pool's records */
	  la_release_oversized_recdes (context);
	}
    }

  la_release_page_buffer (old_pageid);

  return error;
}

/*
 * la_is_mvcc_class() - check if a class supports mvcc
 *   return: true if a class supports mvcc or otherwise false
 *   class_oid: class oid
 *
 * Note:
 *   this function was created by referring to the mvcc_is_mvcc_disabled_class()
 */
static bool
la_is_mvcc_class (const OID * class_oid)
{
  if (OID_ISNULL (class_oid) || OID_IS_ROOTOID (class_oid))
    {
      return false;
    }

  if (oid_is_serial (class_oid))
    {
      return false;
    }

  if (oid_check_cached_class_oid (OID_CACHE_COLLATION_CLASS_ID, class_oid))
    {
      return false;
    }

  if (oid_check_cached_class_oid (OID_CACHE_HA_APPLY_INFO_CLASS_ID, class_oid))
    {
      return false;
    }

  return true;
}

static int
la_write_insert_sql_log (LA_ITEM * item, DB_OBJECT * class_obj, RECDES * recdes)
{
  MOBJ mclass;
  int au_save;
  DB_VALUE *key;
  DB_OTMPL *inst_tp = NULL;
  int ret = NO_ERROR;

  mclass = locator_fetch_class (class_obj, DB_FETCH_CLREAD_INSTREAD);
  if (mclass == NULL)
    {
      return ER_FAILED;
    }

  AU_SAVE_AND_DISABLE (au_save);

  inst_tp = dbt_create_object_internal (class_obj, false);
  if (inst_tp == NULL)
    {
      ret = ER_FAILED;
      goto end;
    }

  key = la_get_item_pk_value (item);

  /* make object using the record description */
  if (la_disk_to_obj (mclass, recdes, inst_tp, key) != NO_ERROR)
    {
      ret = ER_FAILED;
      goto end;
    }

  if (sl_write_insert_sql (inst_tp, key, la_sql_log_lobs.data (), (int) la_sql_log_lobs.size ()) != NO_ERROR)
    {
      ret = ER_FAILED;
    }

end:
  AU_RESTORE (au_save);

  if (inst_tp)
    {
      if (inst_tp->object)
	{
	  ws_release_user_instance (inst_tp->object);
	  ws_decache (inst_tp->object);
	}
      dbt_abort_object (inst_tp);
    }

  return ret;
}

/*
 * la_apply_dummy_oos_log() - mark that the next OOS insert is multi-chunk
 *   return: NO_ERROR or error code
 *   apply(in/out): apply list state
 *   item(in): dummy OOS replication item
 *   stats(in/out): the transaction's apply statistics
 *
 * Note:
 *      The dummy item does not carry data. It only marks a boundary so that the
 *      following RVREPL_OOS_INSERT can be rebuilt from multiple OOS chunks.
 */
static int
la_apply_dummy_oos_log (LA_APPLY * apply, LA_ITEM * item, LA_STATS * stats)
{
  if (apply->need_oos_rebuild)
    {
      /* the previous boundary was not followed by its OOS insert */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "a multi-chunk OOS boundary follows another one without its OOS insert");
      la_log_apply_error ("apply_dummy_oos", ER_HA_LA_FAILED_TO_APPLY_INSERT, item, ER_HA_GENERIC_ERROR, stats);

      return ER_HA_GENERIC_ERROR;
    }

  apply->need_oos_rebuild = true;
  apply->oos_rebuild_attrid = item->oos_attrid;
  return NO_ERROR;
}

/*
 * la_apply_oos_insert_log() - apply an OOS insert log to the target slave
 *   return: NO_ERROR or error code
 *   context(in): the worker's apply context
 *   apply(in/out): apply list state
 *   item(in): OOS replication item
 *   stats(in/out): the transaction's apply statistics
 *
 * Note:
 *      OOS INSERT and UPDATE both emit RVREPL_OOS_INSERT items before the
 *      heap row item.  This function applies the OOS chunk record and, when
 *      sql logging is enabled, caches the assembled OOS value so the later
 *      heap INSERT/UPDATE sql.log path can reconstruct the column value.
 */
static int
la_apply_oos_insert_log (LA_APPLY_WORKER_CONTEXT * context, LA_APPLY * apply, LA_ITEM * item, LA_STATS * stats)
{
  int error = NO_ERROR;
  DB_OBJECT *class_obj;
  LOG_PAGE *pgptr = NULL;
  unsigned int rcvindex = 0;
  RECDES *recdes = NULL;
  LOG_PAGEID old_pageid = NULL_PAGEID;
  bool rebuild_oos = apply->need_oos_rebuild;
  OID oos_head_oid = OID_INITIALIZER;	/* master's chunk_index=0 OID — sql.log cache key */

  if (rebuild_oos && item->oos_attrid != apply->oos_rebuild_attrid)
    {
      error = la_set_oos_rebuild_error ("mismatched OOS replication object boundary");
      goto end;
    }

  class_obj = la_worker_find_class (context, item->class_name);
  if (class_obj == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }

  recdes = la_assign_recdes_from_pool (context);
  if (recdes == NULL)
    {
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }

  if (rebuild_oos)
    {
      /* Multi-chunk: walk WAL and concatenate; capture chunk_index=0 OID. */
      error = la_rebuild_oos_recdes (context, &item->target_lsa, recdes, &oos_head_oid);
      if (error != NO_ERROR)
	{
	  goto end;
	}

      rcvindex = RVOOS_INSERT;
    }
  else
    {
      /* get the target log page */
      old_pageid = item->target_lsa.pageid;
      pgptr = la_get_page (old_pageid);
      if (pgptr == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	  if (error == NO_ERROR)
	    {
	      error = ER_FAILED;
	    }
	  old_pageid = NULL_PAGEID;
	  goto end;
	}

      /* retrieve the target OOS record description */
      error = la_get_recdes (context, &item->target_lsa, pgptr, recdes, &rcvindex, (char *) &context->rec_type, false);
      if (error != NO_ERROR)
	{
	  goto end;
	}

      /* Single-chunk: target_lsa already points at the only/head chunk. */
      if (la_enable_sql_logging)
	{
	  (void) la_get_oos_chunk_oid (item, pgptr, &oos_head_oid);
	}
    }

  if (recdes->type == REC_ASSIGN_ADDRESS || recdes->type == REC_RELOCATION)
    {
      error = la_set_apply_item_error ("la_apply_oos_insert_log", "record type", (int) recdes->type,
				       &item->target_lsa, item->class_name);

      goto end;
    }

  if (rcvindex != RVOOS_INSERT)
    {
      error = la_set_apply_item_error ("la_apply_oos_insert_log", "recovery index", (int) rcvindex,
				       &item->target_lsa, item->class_name);

      goto end;
    }

  if (la_enable_sql_logging)
    {
      int ret = NO_ERROR;

      /* sql.log is an audit artifact; cache OOM / mht_put failure here must
       * not abort row replication.  er_stack_push/pop isolates the error so
       * la_set_error_sql_log records it without propagation. */
      er_stack_push ();

      /* OOS chunk: stash the assembled value keyed by master's head OID;
       * la_get_current() will pick it up at heap-row sql.log time.
       * No sql.log line is emitted for the chunk record itself. */
      if (!OID_ISNULL (&oos_head_oid) && recdes->length > OOS_RECORD_HEADER_SIZE)
	{
	  OOS_RECORD_HEADER oos_header;

	  memcpy (&oos_header, recdes->data, OOS_RECORD_HEADER_SIZE);
	  ret = la_cache_oos_value (&oos_head_oid, &oos_header.next_chunk_oid, recdes->data + OOS_RECORD_HEADER_SIZE,
				    recdes->length - OOS_RECORD_HEADER_SIZE);
	}

      er_stack_pop ();
      if (ret != NO_ERROR)
	{
	  la_set_error_sql_log (item->class_name, la_get_item_pk_value (item));
	}
    }

  error = la_repl_add_object (context, class_obj, item, recdes);

end:
  /* Cleared only when the value was rebuilt and buffered: a retry of this item after a failure must rebuild it
   * again, or it would take the tail chunk at target_lsa for the whole value. The row's end clears it otherwise
   * (la_apply_repl_log). */
  if (rebuild_oos && error == NO_ERROR)
    {
      apply->need_oos_rebuild = false;
      apply->oos_rebuild_attrid = NULL_ATTRID;
    }

  if (error != NO_ERROR)
    {
      /* The row's OOS objects stay pending for the item applied again; la_skip_failed_item takes them back if it is
       * skipped. No repl object points to the recdes. */
      if (recdes != NULL)
	{
	  la_return_recdes_to_pool (context, recdes);
	}
      la_log_apply_error ("apply_insert", ER_HA_LA_FAILED_TO_APPLY_INSERT, item, error, stats);
    }
  else
    {
      if (la_enable_sql_logging)
	{
	  la_note_oos_item (false, item->oos_attrid);
	}
      stats->insert_counter++;
      la_oos_unpaired_count++;

      /* An ordinary OOS record must be forced with the heap record that refers to it (the server fills the
       * placeholder with the OID the same call produced). An internal LOB chunk must not hold the flush back:
       * the chain has any length, the slave rebuilds it across calls, and holding it would keep it in memory. */
      if (item->item_type != RVREPL_INTERNAL_LOB_INSERT)
	{
	  la_oos_pending_flush = true;
	}
      else
	{
	  error = la_flush_repl_items (false, stats, NULL);
	  /* a flush takes objects from the head of the list even when it fails: of this row's chunks, added last,
	   * only the ones still in the list wait for the row */
	  la_oos_unpaired_count = MIN (la_oos_unpaired_count, __gv_loc_repl.ws_get_repl_obj_count ());
	  if (error == NO_ERROR && __gv_loc_repl.ws_get_repl_obj_count () == 0)
	    {
	      /* the flushed chunks no longer refer to the pool's records */
	      la_release_oversized_recdes (context);
	    }
	}
    }

  if (old_pageid != NULL_PAGEID)
    {
      la_release_page_buffer (old_pageid);
    }

  return error;
}

/*
 * la_apply_oos_reuse_log() - apply the marker of an OOS column the master's UPDATE reused (CBRD-27230)
 *   return: NO_ERROR or error code
 *   apply(in/out): apply list state
 *   item(in): OOS reuse replication item
 *   stats(in/out): the transaction's apply statistics
 *
 * Note:
 *      The marker carries no record. It names a column (by attribute id) of the heap row that follows:
 *      the slave's fixup gives that row the stub of the slave's own previous version, and the row's sql.log line
 *      omits the column, which the UPDATE did not assign.
 */
static int
la_apply_oos_reuse_log (LA_APPLY * apply, LA_ITEM * item, LA_STATS * stats)
{
  int error = NO_ERROR;
  DB_OBJECT *class_obj;

  if (apply->need_oos_rebuild)
    {
      /* A multi-chunk boundary announces an OOS insert, not a reused chain. The boundary stays, so that the item
       * applied again fails the same way; the row's end clears it if the item is skipped. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "an OOS reuse marker follows a multi-chunk OOS boundary");
      error = ER_HA_GENERIC_ERROR;
      goto end;
    }

  class_obj = db_find_class (item->class_name);
  if (class_obj == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }

  error = la_repl_add_object (NULL, class_obj, item, NULL);

end:
  if (error != NO_ERROR)
    {
      /* the row's OOS objects stay pending for the item applied again; la_skip_failed_item takes them back if it is
       * skipped */
      la_log_apply_error ("apply_oos_reuse", ER_HA_LA_FAILED_TO_APPLY_UPDATE, item, error, stats);
    }
  else
    {
      if (la_enable_sql_logging)
	{
	  la_note_oos_item (true, item->oos_attrid);
	}
      la_oos_pending_flush = true;
      la_oos_unpaired_count++;
    }

  return error;
}

/*
 * la_apply_insert_log() - apply the insert log to the target slave
 *   return: NO_ERROR or error code
 *   context(in): the worker's apply context
 *   item(in): replication item
 *   stats(in/out): the transaction's apply statistics
 *
 * Note:
 *      Apply the insert log to the target slave.
 *      . get the target log page
 *      . get the record description
 *      . fetch the class info
 *      . create a replication object to be flushed and add it to a link
 *      . If la_enable_sql_logging(config param is ha_enable_sql_logging) is enabled, the query is written to a file.
 */
static int
la_apply_insert_log (LA_APPLY_WORKER_CONTEXT * context, LA_ITEM * item, LA_STATS * stats)
{
  int error = NO_ERROR;
  DB_OBJECT *class_obj;
  LOG_PAGE *pgptr = NULL;
  unsigned int rcvindex;
  RECDES *recdes = NULL;
  LOG_PAGEID old_pageid = NULL_PAGEID;
  bool is_mvcc_class;


  class_obj = la_worker_find_class (context, item->class_name);
  if (class_obj == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }

  recdes = la_assign_recdes_from_pool (context);
  if (recdes == NULL)
    {
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }
  is_mvcc_class = la_is_mvcc_class (ws_oid (class_obj));

  /* get the target log page */
  old_pageid = item->target_lsa.pageid;
  pgptr = la_get_page (old_pageid);
  if (pgptr == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid ();
      if (error == NO_ERROR)
	{
	  error = ER_FAILED;
	}
      old_pageid = NULL_PAGEID;
      goto end;
    }

  /* retrieve the target record description */
  error =
    la_get_recdes (context, &item->target_lsa, pgptr, recdes, &rcvindex, (char *) &context->rec_type, is_mvcc_class);
  if (error != NO_ERROR)
    {
      goto end;
    }

  if (recdes->type == REC_ASSIGN_ADDRESS || recdes->type == REC_RELOCATION)
    {
      error = la_set_apply_item_error ("la_apply_insert_log", "record type", (int) recdes->type, &item->target_lsa,
				       item->class_name);

      goto end;
    }

  if (rcvindex != RVHF_INSERT && rcvindex != RVHF_MVCC_INSERT)
    {
      error = la_set_apply_item_error ("la_apply_insert_log", "recovery index", (int) rcvindex, &item->target_lsa,
				       item->class_name);

      goto end;
    }

  if (la_enable_sql_logging && la_can_log_repl_sql (item, class_obj))
    {
      int ret;

      er_stack_push ();
      ret = la_write_insert_sql_log (item, class_obj, recdes);
      er_stack_pop ();
      if (ret != NO_ERROR)
	{
	  la_set_error_sql_log (item->class_name, la_get_item_pk_value (item));
	}
    }

  error = la_repl_add_object (context, class_obj, item, recdes);

end:
  if (error != NO_ERROR)
    {
      /* The row's OOS objects stay pending for the item applied again; the row's end takes them back if it is
       * skipped. No repl object points to the recdes. */
      if (recdes != NULL)
	{
	  la_return_recdes_to_pool (context, recdes);
	}
      la_log_apply_error ("apply_insert", ER_HA_LA_FAILED_TO_APPLY_INSERT, item, error, stats);
    }
  else
    {
      la_stat_note_class (stats, item->class_name);
      stats->insert_counter++;
      la_oos_pending_flush = false;
      la_oos_unpaired_count = 0;
      error = la_flush_repl_items (false, stats, NULL);
      if (error == NO_ERROR && __gv_loc_repl.ws_get_repl_obj_count () == 0)
	{
	  /* the flushed objects no longer refer to the pool's records */
	  la_release_oversized_recdes (context);
	}
    }

  if (old_pageid != NULL_PAGEID)
    {
      la_release_page_buffer (old_pageid);
    }

  return error;
}

/*
 * la_sql_compile_lock() - take la_sql_compile_mutex, or count one more level when this thread already holds it
 */
static void
la_sql_compile_lock (void)
{
  if (la_sql_compile_depth == 0)
    {
      pthread_mutex_lock (&la_sql_compile_mutex);
    }
  la_sql_compile_depth++;
}

/*
 * la_sql_compile_unlock() - release one level of la_sql_compile_lock; the outermost one releases the mutex
 */
static void
la_sql_compile_unlock (void)
{
  assert (la_sql_compile_depth > 0);
  la_sql_compile_depth--;
  if (la_sql_compile_depth == 0)
    {
      pthread_mutex_unlock (&la_sql_compile_mutex);
    }
}

/*
 * la_coordinator_tran_begin() - start a coordinator transaction section
 *   return: the lock wait of the transaction before the section, for la_coordinator_tran_end
 *
 * Note:
 *   The section must cover the coordinator transaction from its first statement to its commit or abort, and the
 *   transaction must not hold a lock before it (see la_sql_compile_mutex). Sections may nest on the same thread.
 */
static int
la_coordinator_tran_begin (void)
{
  int save_wait_msecs;

  la_sql_compile_lock ();

  save_wait_msecs = TM_TRAN_WAIT_MSECS ();
  (void) tran_reset_wait_times (LA_COORDINATOR_WAIT_MSECS);

  return save_wait_msecs;
}

/*
 * la_coordinator_tran_end() - end a coordinator transaction section
 *   save_wait_msecs(in): the value la_coordinator_tran_begin returned
 */
static void
la_coordinator_tran_end (int save_wait_msecs)
{
  (void) tran_reset_wait_times (save_wait_msecs);

  la_sql_compile_unlock ();
}

/*
 * la_update_query_execute()
 *   returns  : error code, if execution failed
 *              number of affected objects, if a success
 *   sql(in)
 */
static int
la_update_query_execute (const char *sql, bool au_disable)
{
  int res, au_save;
  DB_QUERY_RESULT *result;
  DB_QUERY_ERROR query_error;

  er_log_debug (ARG_FILE_LINE, "update_query_execute : %s\n", sql);

  if (au_disable)
    {
      /* in order to update 'db_ha_info', disable authorization temporarily */
      AU_SAVE_AND_DISABLE (au_save);
    }

  la_sql_compile_lock ();

  res = db_execute (sql, &result, &query_error);
  if (res >= 0)
    {
      int error;

      error = db_query_end (result);
      if (error != NO_ERROR)
	{
	  res = error;
	}
    }

  la_sql_compile_unlock ();

  if (au_disable)
    {
      AU_RESTORE (au_save);
    }

  return res;
}

/*
 * la_update_query_execute_with_values()
 *   returns  : error code, if execution failed
 *              number of affected objects, if a success
 *   sql(in)
 *   arg_count(in)
 *   vals(in)
 *   au_disable(in)
 */
static int
la_update_query_execute_with_values (const char *sql, int arg_count, DB_VALUE * vals, bool au_disable)
{
  int res, au_save;
  DB_QUERY_RESULT *result;
  DB_QUERY_ERROR query_error;

  if (au_disable)
    {
      /* in order to update 'db_ha_info', disable authorization temporarily */
      AU_SAVE_AND_DISABLE (au_save);
    }

  la_sql_compile_lock ();

  res = db_execute_with_values (sql, &result, &query_error, arg_count, vals);
  if (res >= 0)
    {
      int error;

      error = db_query_end (result);
      if (error != NO_ERROR)
	{
	  res = error;
	}
    }

  la_sql_compile_unlock ();

  if (au_disable)
    {
      AU_RESTORE (au_save);
    }

  return res;
}

/*
 * la_apply_schema_log() - apply the schema log to the target slave
 *   return: NO_ERROR or error code
 *   item(in): replication item
 *
 * Note:
 */
static int
la_apply_statement_log (LA_ITEM * item, LA_STATS * stats)
{
  const char *stmt_text = NULL;
  int error = NO_ERROR, error2 = NO_ERROR;
  const char *error_msg = "";
  DB_OBJECT *user = NULL, *save_user = NULL;
  char sql_log_err[LINE_MAX];
  bool is_ddl = false;
  bool need_set_user = true;
  int res;

  error = la_flush_repl_items (true, stats, NULL);
  if (error != NO_ERROR)
    {
      return error;
    }

  switch (item->item_type)
    {
    case CUBRID_STMT_CREATE_CLASS:
    case CUBRID_STMT_ALTER_CLASS:
    case CUBRID_STMT_RENAME_CLASS:
    case CUBRID_STMT_DROP_CLASS:

    case CUBRID_STMT_CREATE_INDEX:
    case CUBRID_STMT_ALTER_INDEX:
    case CUBRID_STMT_DROP_INDEX:

    case CUBRID_STMT_CREATE_SERIAL:
    case CUBRID_STMT_ALTER_SERIAL:
    case CUBRID_STMT_DROP_SERIAL:

    case CUBRID_STMT_UPDATE_HISTOGRAM:
    case CUBRID_STMT_DROP_HISTOGRAM:

    case CUBRID_STMT_DROP_DATABASE:

    case CUBRID_STMT_CREATE_STORED_PROCEDURE:
    case CUBRID_STMT_ALTER_STORED_PROCEDURE:
    case CUBRID_STMT_DROP_STORED_PROCEDURE:

    case CUBRID_STMT_CREATE_PACKAGE:
    case CUBRID_STMT_ALTER_PACKAGE:
    case CUBRID_STMT_DROP_PACKAGE:

      /* TODO: check it */
    case CUBRID_STMT_CREATE_SERVER:
    case CUBRID_STMT_DROP_SERVER:
    case CUBRID_STMT_RENAME_SERVER:
    case CUBRID_STMT_ALTER_SERVER:

    case CUBRID_STMT_ALTER_SYNONYM:
    case CUBRID_STMT_CREATE_SYNONYM:
    case CUBRID_STMT_DROP_SYNONYM:
    case CUBRID_STMT_RENAME_SYNONYM:

    case CUBRID_STMT_ALTER_SENSITIVITY_LABEL:
    case CUBRID_STMT_CREATE_SENSITIVITY_LABEL:
    case CUBRID_STMT_DROP_SENSITIVITY_LABEL:

    case CUBRID_STMT_TRUNCATE:

      /* TODO: check it */
    case CUBRID_STMT_CREATE_USER:
    case CUBRID_STMT_ALTER_USER:
    case CUBRID_STMT_DROP_USER:
    case CUBRID_STMT_GRANT:
    case CUBRID_STMT_REVOKE:

      /* TODO: check it */
    case CUBRID_STMT_CREATE_TRIGGER:
    case CUBRID_STMT_RENAME_TRIGGER:
    case CUBRID_STMT_DROP_TRIGGER:
    case CUBRID_STMT_REMOVE_TRIGGER:
    case CUBRID_STMT_SET_TRIGGER:

    case CUBRID_STMT_UPDATE_STATS:
      is_ddl = true;
      [[fallthrough]];

    case CUBRID_STMT_INSERT:
    case CUBRID_STMT_DELETE:
    case CUBRID_STMT_UPDATE:

      if (item->item_type == CUBRID_STMT_TRUNCATE && la_need_filter_out (item) == true)
	{
	  return NO_ERROR;
	}

      // *INDENT-OFF*
      if (item->item_type == CUBRID_STMT_CREATE_USER
	   || item->item_type == CUBRID_STMT_ALTER_USER
	   || item->item_type == CUBRID_STMT_DROP_USER)
	{
	  need_set_user = false;
	}
      // *INDENT-ON*

      /*
       * When we create the schema objects, the object's owner must be changed
       * to the appropriate owner.
       * Special alter statement, non partitioned -> partitioned is the same.
       * Also, the result of statement-based DML replication may be affected by user
       */
      if (need_set_user && (item->db_user != NULL && item->db_user[0] != '\0'))
	{
	  user = au_find_user (item->db_user);
	  if (user == NULL)
	    {
	      if (ER_IS_SERVER_DOWN_ERROR (er_errid ()))
		{
		  error = ER_NET_CANT_CONNECT_SERVER;
		}
	      else
		{
		  assert (er_errid () != NO_ERROR);
		  error = er_errid ();
		}

	      error_msg = er_msg ();
	      break;
	    }

	  /* change owner */
	  save_user = Au_user;
	  er_stack_push ();
	  error = AU_SET_USER (user);
	  er_stack_pop ();
	  if (error != NO_ERROR)
	    {
	      save_user = NULL;
	      /* go on with original user */
	    }
	}

      stmt_text = db_get_string (&item->key);
      assert (stmt_text != NULL);

      /* write sql log */
      if (la_enable_sql_logging)
	{
	  if (sl_write_statement_sql (item->class_name, item->db_user, item->item_type, stmt_text, item->ha_sys_prm) !=
	      NO_ERROR)
	    {
	      snprintf (sql_log_err, sizeof (sql_log_err), "failed to write SQL log. class: %s, stmt: %s",
			item->class_name, stmt_text);

	      er_stack_push ();
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, sql_log_err);
	      er_stack_pop ();
	    }
	}

      if (item->ha_sys_prm != NULL)
	{
	  er_log_debug (ARG_FILE_LINE, "la_apply_statement_log : %s\n", item->ha_sys_prm);
	  er_stack_push ();
	  error2 = db_set_system_parameters_for_ha_repl (item->ha_sys_prm);
	  if (error2 != NO_ERROR)
	    {
	      snprintf (sql_log_err, sizeof (sql_log_err), "failed to change sys prm: %s", item->ha_sys_prm);

	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, sql_log_err);
	    }
	  er_stack_pop ();
	}

      res = la_update_query_execute (stmt_text, false);
      if (res < 0)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	  error_msg = er_msg ();
	  if (ER_IS_SERVER_DOWN_ERROR (error))
	    {
	      error = ER_NET_CANT_CONNECT_SERVER;
	    }
	}
      else if (is_ddl == true)
	{
	  stats->schema_counter++;
	}
      else if (item->item_type == CUBRID_STMT_INSERT)
	{
	  stats->insert_counter += res;
	}
      else if (item->item_type == CUBRID_STMT_DELETE)
	{
	  stats->delete_counter += res;
	}
      else if (item->item_type == CUBRID_STMT_UPDATE)
	{
	  stats->update_counter += res;
	}

      if (item->ha_sys_prm != NULL)
	{
	  er_log_debug (ARG_FILE_LINE, "la_apply_statement_log : reset sysprm\n");
	  er_stack_push ();
	  error2 = db_reset_system_parameters_from_assignments (item->ha_sys_prm);
	  if (error2 != NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "failed to reset sys prm");
	    }
	  er_stack_pop ();
	}

      if (save_user != NULL)
	{
	  er_stack_push ();
	  if (AU_SET_USER (save_user))
	    {
	      er_stack_pop ();
	      /* it can be happened */
	      abort ();
	    }
	  er_stack_pop ();
	}
      break;

    case CUBRID_STMT_DROP_LABEL:
    default:
      return NO_ERROR;
    }

  if (error != NO_ERROR)
    {
#if defined (LA_VERBOSE_DEBUG)
      er_log_debug (ARG_FILE_LINE, "apply_statement : error %d class %s stmt %s\n", error, item->class_name, stmt_text);
#endif
      er_stack_push ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_FAILED_TO_APPLY_STATEMENT, 3, item->class_name, stmt_text,
	      error, error_msg);
      er_stack_pop ();

      la_stat_note_error (stats, error);
    }
  return error;
}

/*
 * la_apply_repl_log() - apply the replication items of one task to the slave
 *   return: NO_ERROR or error code
 *   context(in): the worker's apply context
 *   apply(in/out): the task's repl_list slot; NULL for a commit without replicated items
 *   commit_lsa(in): the task's commit coordinate (COMMIT or SYSOP_END LSA)
 *   total_rows(in/out): number of items applied
 *   committed_rep_lsa(out): LSA of the last item applied without error
 *   stats(in/out): the task's statistics
 *
 * Note:
 *   A SYSOP_END task applies an independent SYSOP fragment; an outer ABORT does not undo that operation.
 *   Re-apply is decided per task, not per item. A task whose commit_lsa is at or below last_committed_lsa,
 *   or one the previous run marked as applied, is skipped whole: applying the same changes twice is not
 *   safe for a key change or statement (LA_APPLIED_TX_MARKER_NAME). Items are freed here; the coordinator
 *   releases the slot when the task retires.
 *
 *   An item that fails with a retryable error is applied again by itself. That is wrong once the server has
 *   rolled the worker's slave transaction back (ER_LK_UNILATERALLY_ABORTED, ER_DB_NO_MODIFICATIONS): the
 *   items applied before it, in this task and in the earlier tasks of the open transaction, are gone, while
 *   their markers would still be written when the transaction commits, so a restart would skip changes that
 *   were never kept. When that transaction already held applied items, the task fails instead, the worker
 *   stops and the applier restarts from the last committed position, which reapplies them. When it held none,
 *   nothing was lost and the item is retried as before.
 */
static int
la_apply_repl_log (LA_APPLY_WORKER_CONTEXT * context, LA_APPLY * apply, LOG_LSA * commit_lsa, int *total_rows,
		   LOG_LSA * committed_rep_lsa, LA_STATS * stats)
{
  LA_ITEM *item = NULL;
  LA_ITEM *next_item = NULL;
  int error = NO_ERROR;
  int errid;
  int apply_repl_log_cnt = 0;
  char buf[256];
  bool already_committed;
  bool task_applied = false;	/* an item of this task was applied into the open slave transaction */

  if (apply == NULL)
    {
      return NO_ERROR;
    }

  already_committed = (LSA_LE (commit_lsa, &la_Info.last_committed_lsa) || la_applied_tx_marker_exists (commit_lsa));
  if (apply->head == NULL || already_committed)
    {
      /* nothing to apply: free the items only; the coordinator frees the slot at retire */
      if (apply->head != NULL && already_committed)
	{
	  /* already applied before this process started: log once per transaction, never per item */
	  er_log_debug (ARG_FILE_LINE, "ws_repl skip whole txn (already committed) trid %d commit_lsa %lld|%d",
			apply->tranid, LSA_AS_ARGS (commit_lsa));
	}
      la_free_all_repl_items (apply);
      la_clear_oos_cache ();
      return NO_ERROR;
    }

  string_buffer sb;

  item = apply->head;
  while (item)
    {
      error = NO_ERROR;
      /* the skip, retry and stop decisions below read the error set by this item, not one left by an earlier item */
      er_clear ();

      /* Pages the previous item fixed while reading records across a page boundary are still held;
       * the item's rows are already copied into the record pool, so release them before the next one. */
      la_release_pinned_page_buffers (NULL);

      if (la_skip_rest_of_oos_row (item, stats))
	{
	  /* the row lost one of its OOS values: apply neither its other OOS values nor the row itself */
	}
      else if (la_need_filter_out (item) == false)
	{
	  if (item->log_type == LOG_REPLICATION_DATA)
	    {
	      switch (item->item_type)
		{
		case RVREPL_DATA_UPDATE_START:
		case RVREPL_DATA_UPDATE_END:
		case RVREPL_DATA_UPDATE:
		  error = la_apply_update_log (context, item, stats);
		  break;

		case RVREPL_DATA_INSERT:
		  error = la_apply_insert_log (context, item, stats);
		  break;

		case RVREPL_OOS_INSERT:
		case RVREPL_INTERNAL_LOB_INSERT:
		  error = la_apply_oos_insert_log (context, apply, item, stats);
		  break;

		case RVREPL_DUMMY_OOS_RECORD:
		  error = la_apply_dummy_oos_log (apply, item, stats);
		  break;

		case RVREPL_OOS_REUSE:
		  error = la_apply_oos_reuse_log (apply, item, stats);
		  break;

		case RVREPL_DATA_DELETE:
		  error = la_apply_delete_log (context, item, stats);
		  break;

		default:
		  assert_release (false);
		  error = la_set_apply_item_error ("la_apply_repl_log", "item type", item->item_type, &item->lsa,
						   item->class_name);
		}
	    }
	  else if (item->log_type == LOG_REPLICATION_STATEMENT)
	    {
	      /* a statement may change or drop the class kept for the rows */
	      la_worker_forget_class (context);
	      error = la_apply_statement_log (item, stats);
	    }
	  else
	    {
	      assert_release (false);
	      error = la_set_apply_item_error ("la_apply_repl_log", "log type", item->log_type, &item->lsa,
					       item->class_name);
	    }

	  apply_repl_log_cnt++;

	  if (error == NO_ERROR)
	    {
	      LSA_COPY (committed_rep_lsa, &item->lsa);
	      if (!task_applied)
		{
		  task_applied = true;
		  context->tran_applied_tasks++;
		}
	    }
	  else
	    {
	      /* A failed log read allocation must abort the task; it cannot be skipped as a data-row error. */
	      if (LA_IS_RESTART_ERROR (error))
		{
		  if (error == ER_OUT_OF_VIRTUAL_MEMORY)
		    {
		      snprintf (buf, sizeof (buf), "applylogdb will restart and apply the replication log again "
				"due to out of memory. class: %s", item->class_name);
		      er_stack_push ();
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buf);
		      er_stack_pop ();
		    }
		  goto end;
		}

	      assert (er_errid () != NO_ERROR);
	      errid = er_errid ();

	      sb.clear ();
	      db_sprint_value (la_get_item_pk_value (item), sb);
	      const char *pk_string = sb.get_buffer ();
	      const char *pk_ellipsis = strlen (pk_string) > 255 ? "..." : "";

	      er_log_debug (ARG_FILE_LINE, "Internal system failure: [%s,%.255s%s] %s", item->class_name, pk_string,
			    pk_ellipsis, db_error_string (1));

	      /* the server may have ended the slave transaction that held the lock on the kept class */
	      la_worker_forget_class (context);

	      /* Surface a per-item apply failure (e.g. a unique-key violation) in the [WSET] stream with the
	       * error code and the class/key it hit, so slave-side conflicts are visible alongside the
	       * schedule/worker/retire traces. */
	      LA_WSET_TRACE (1, "worker error trid=%d commit_lsa=%lld|%d worker=%zu error=%d item_type=%d "
			     "class=%s pk=%.255s%s\n",
			     apply->tranid, LSA_AS_ARGS (commit_lsa), (size_t) context->worker_idx,
			     errid, item->item_type, item->class_name, pk_string, pk_ellipsis);

	      if (ER_IS_SERVER_DOWN_ERROR (errid))
		{
		  error = ER_NET_CANT_CONNECT_SERVER;
		  goto end;
		}
	      else if ((errid == ER_LK_UNILATERALLY_ABORTED || errid == ER_DB_NO_MODIFICATIONS)
		       && context->tran_applied_tasks > 0)
		{
		  /* The server rolled the slave transaction back with the items already applied in it. Neither
		   * retrying nor skipping this item would bring them back, and committing would still write their
		   * markers; fail the task so that the applier restarts and applies them again. */
		  snprintf (buf, sizeof (buf), "the server rolled back the slave transaction of apply worker %d with "
			    "%d applied tasks (error:%d); the applier restarts to apply them again",
			    context->worker_idx, context->tran_applied_tasks, errid);
		  er_stack_push ();
		  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buf);
		  er_stack_pop ();

		  LA_WSET_TRACE (1, "worker tran aborted by server trid=%d commit_lsa=%lld|%d worker=%zu error=%d "
				 "applied_tasks=%d\n", apply->tranid, LSA_AS_ARGS (commit_lsa),
				 (size_t) context->worker_idx, errid, context->tran_applied_tasks);

		  error = errid;
		  goto end;
		}
	      else if (la_ignore_on_error (errid) == false && la_retry_on_error (errid) == true)
		{
		  snprintf (buf, sizeof (buf), "attempts to try applying failed replication log again. (error:%d)",
			    errid);
		  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buf);

		  /* try it again */
		  LA_SLEEP (10, 0);
		  continue;
		}
	      else
		{
		  /* The item is already counted in fail_counter and reported. The transaction goes on with its
		   * remaining items and is committed with the ones that applied, so only the fatal errors above
		   * reach the worker's result; otherwise a failure on the last item alone would drop the whole
		   * transaction and stop the applier. */
		  error = NO_ERROR;
		  la_skip_failed_item (context, item, stats);
		}
	    }
	}

      /* the item is done and will not be applied again */
      la_end_item_of_row (context, apply, item, stats);
      next_item = la_get_next_repl_item (item, apply->is_long_trans, &apply->last_lsa, &error);
      if (error != NO_ERROR)
	{
	  goto end;
	}
      la_free_repl_item (apply, item);
      item = next_item;
    }

end:
  la_release_pinned_page_buffers (NULL);
  if (item != NULL)
    {
      /* A long-transaction item read from the log may no longer belong to apply's linked list. */
      la_free_repl_item (apply, item);
    }

  *total_rows += apply_repl_log_cnt;
  la_oos_row_failed = false;
  la_free_all_repl_items (apply);
  la_clear_oos_cache ();
  /* A row's OOS items are written with the row (repl_oos_items_follow_row on the master), so they land in the same
   * task and a task that ends normally leaves none without its row. */
  assert (error != NO_ERROR || la_oos_unpaired_count == 0);
  /* OOS objects of this task's last row must not reach the next task in the same buffer */
  la_discard_unpaired_oos_objects (context, stats);

  return error;
}

/*
 * la_free_repl_items_by_tranid() - clear replication item using tranid
 *   return: none
 *   tranid: transaction id
 *
 * Note:
 *       clear the applied list area after processing ..
 *       When we meet the LOG_ABORT_TOPOPE or LOG_ABORT record,
 *       we have to clear the replication items of the target transaction.
 *       In case of LOG_ABORT_TOPOPE, the apply list should be preserved
 *       for the later use (so call la_clear_applied_info() using
 *       false as the second argument).
 */
static void
la_free_repl_items_by_tranid (int tranid)
{
  LA_APPLY *apply;

  apply = la_find_apply_list (tranid);
  if (apply)
    {
      la_clear_applied_info (apply);
    }

  return;
}

static LA_ITEM *
la_get_next_repl_item (LA_ITEM * item, bool is_long_trans, LOG_LSA * last_lsa, int *error)
{
  *error = NO_ERROR;
  if (is_long_trans)
    {
      return la_get_next_repl_item_from_log (item, last_lsa, error);
    }
  else
    {
      return la_get_next_repl_item_from_list (item);
    }
}

static LA_ITEM *
la_get_next_repl_item_from_list (LA_ITEM * item)
{
  return (item->next);
}

static LA_ITEM *
la_get_next_repl_item_from_log (LA_ITEM * item, LOG_LSA * last_lsa, int *error)
{
  LOG_LSA prev_repl_lsa;
  LOG_LSA curr_lsa;
  LOG_LSA next_lsa;
  LOG_PAGE *curr_log_page;
  LOG_RECORD_HEADER *prev_repl_log_record = NULL;
  LOG_RECORD_HEADER *curr_log_record;
  LA_ITEM *next_item = NULL;

  LSA_COPY (&prev_repl_lsa, &item->lsa);
  LSA_COPY (&curr_lsa, &item->lsa);

  while (!LSA_ISNULL (&curr_lsa))
    {
      curr_log_page = la_get_page (curr_lsa.pageid);
      if (curr_log_page == NULL)
	{
	  *error = er_errid ();
	  break;
	}
      curr_log_record = LOG_GET_LOG_RECORD_HEADER (curr_log_page, &curr_lsa);

      if (prev_repl_log_record == NULL)
	{
	  prev_repl_log_record = (LOG_RECORD_HEADER *) malloc (sizeof (LOG_RECORD_HEADER));
	  if (prev_repl_log_record == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LOG_RECORD_HEADER));
	      *error = ER_OUT_OF_VIRTUAL_MEMORY;
	      return NULL;
	    }

	  memcpy (prev_repl_log_record, curr_log_record, sizeof (LOG_RECORD_HEADER));
	}
      if (!LSA_EQ (&curr_lsa, &prev_repl_lsa) && prev_repl_log_record->trid == curr_log_record->trid)
	{
	  if (LSA_GT (&curr_lsa, last_lsa) || curr_log_record->type == LOG_COMMIT || curr_log_record->type == LOG_ABORT
	      || curr_lsa >= la_Info.act_log.log_hdr->eof_lsa)
	    {
	      break;
	    }

	  if (curr_log_record->type == LOG_REPLICATION_DATA || curr_log_record->type == LOG_REPLICATION_STATEMENT)
	    {
	      next_item = la_make_repl_item (curr_log_page, curr_log_record->type, curr_log_record->trid, &curr_lsa);
	      if (next_item == NULL)
		{
		  *error = er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
		}
	      assert (next_item != NULL || *error != NO_ERROR);

	      break;
	    }

	}

      /* the page is shared with the other workers and may be replaced as soon as it is released, so the
       * record's forward link is taken before releasing it */
      LSA_COPY (&next_lsa, &curr_log_record->forw_lsa);
      la_release_page_buffer (curr_lsa.pageid);
      LSA_COPY (&curr_lsa, &next_lsa);
    }

  if (prev_repl_log_record)
    {
      free_and_init (prev_repl_log_record);
    }

  return next_item;
}

/*
 * la_detach_sysop_fragment() - move a SYSOP fragment's items into a standalone apply slot
 *   return: new apply slot owning the fragment items, or NULL on allocation failure or empty fragment
 *   outer(in/out): the outer transaction's apply slot
 *   fragment_lsa(in): the SYSOP_END coordinate; items at or before it belong to the fragment
 *
 * Note:
 *   Items recorded at or before a SYSOP_END form an independently applied fragment. Move them
 *   from the outer slot to a standalone slot owned by the fragment task, leaving any later items for
 *   the outer transaction. The fragment slot is freed when its task retires.
 *
 *   If the outer slot has become a long transaction, it holds only its first item and the LSA of the last
 *   replication record, and its items are read back from the log when applied. Since they all lie at or
 *   before the SYSOP_END coordinate, the whole slot becomes the fragment and the outer slot starts over
 *   empty. Left to the outer commit, the items would be lost if the outer transaction aborted, though the
 *   master committed the operation on its own.
 *
 *   The fragment has a statement when a moved item is one, or for a long transaction when the outer read one,
 *   so that the worker applies it in a slave transaction of its own.
 */
static LA_APPLY *
la_detach_sysop_fragment (LA_APPLY * outer, const LOG_LSA * fragment_lsa)
{
  LA_APPLY *fragment;
  LA_ITEM *item, *next_item;

  assert (outer != NULL);
  assert (fragment_lsa != NULL);

  if (outer->head == NULL)
    {
      return NULL;
    }

  fragment = (LA_APPLY *) malloc (DB_SIZEOF (LA_APPLY));
  if (fragment == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, DB_SIZEOF (LA_APPLY));
      return NULL;
    }

  fragment->tranid = outer->tranid;
  fragment->slot_index = -1;
  fragment->num_items = 0;
  fragment->is_long_trans = false;
  fragment->has_statement = false;
  fragment->need_oos_rebuild = false;
  fragment->oos_rebuild_attrid = NULL_ATTRID;
  fragment->head = NULL;
  fragment->tail = NULL;
  LSA_SET_NULL (&fragment->start_lsa);
  LSA_SET_NULL (&fragment->last_lsa);
  LSA_SET_NULL (&fragment->last_sysop_fragment_lsa);

  if (outer->is_long_trans)
    {
      assert (LSA_LE (&outer->head->lsa, fragment_lsa) && LSA_LE (&outer->last_lsa, fragment_lsa));

      fragment->head = outer->head;
      fragment->tail = outer->head;
      fragment->num_items = outer->num_items;
      fragment->is_long_trans = true;
      /* the items are read back from the log when applied; any statement the outer read may be among them */
      fragment->has_statement = outer->has_statement;
      LSA_COPY (&fragment->last_lsa, &outer->last_lsa);
      LSA_COPY (&fragment->start_lsa, &outer->start_lsa);

      outer->head = NULL;
      outer->tail = NULL;
      outer->num_items = 0;
      outer->is_long_trans = false;
      LSA_SET_NULL (&outer->last_lsa);

      return fragment;
    }

  for (item = outer->head; item != NULL && LSA_LE (&item->lsa, fragment_lsa); item = next_item)
    {
      next_item = item->next;
      la_unlink_repl_item (outer, item);
      if (item->log_type == LOG_REPLICATION_STATEMENT)
	{
	  /* checksumdb writes its statement inside a system operation */
	  fragment->has_statement = true;
	}
      la_add_repl_item (fragment, item);
    }

  if (fragment->head == NULL)
    {
      free_and_init (fragment);
      return NULL;
    }

  /* The outer transaction's first record, not the fragment's first item: until the fragment retires, the required
   * LSA must stay below where the outer slot is rebuilt from after a restart. Otherwise, if the outer transaction
   * rolls back and frees its slot, the required LSA passes the outer's first record, a restart finds no slot for
   * the fragment's items and drops them, and the operation the master committed on its own is lost. */
  LSA_COPY (&fragment->start_lsa, &outer->start_lsa);
  return fragment;
}

/*
 * la_get_sysop_end_postpone() - read whether a LOG_SYSOP_END ends a run postpone of an outer system operation
 *   return: NO_ERROR or error code
 *   pgptr(in): the log page holding the record header
 *   lsa(in): LSA of the record
 *   logical_run_postpone(out): the end type is LOG_SYSOP_END_LOGICAL_RUN_POSTPONE
 *   sysop_postpone(out): for that type, the run postpone belongs to the postpone of a system operation
 */
static int
la_get_sysop_end_postpone (LOG_PAGE * pgptr, LOG_LSA * lsa, bool * logical_run_postpone, bool * sysop_postpone)
{
  int error = NO_ERROR;
  LOG_REC_SYSOP_END *sysop_end;
  LOG_PAGEID pageid;
  PGLENGTH offset;
  LOG_PAGE *pg;

  *logical_run_postpone = false;
  *sysop_postpone = false;

  pageid = lsa->pageid;
  offset = DB_SIZEOF (LOG_RECORD_HEADER) + lsa->offset;
  pg = pgptr;

  LA_LOG_READ_ALIGN (error, offset, pageid, pg);
  if (error != NO_ERROR)
    {
      return error;
    }

  LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, SSIZEOF (*sysop_end), offset, pageid, pg);
  if (error != NO_ERROR)
    {
      return error;
    }

  sysop_end = (LOG_REC_SYSOP_END *) ((char *) pg->area + offset);
  if (sysop_end->type == LOG_SYSOP_END_LOGICAL_RUN_POSTPONE)
    {
      *logical_run_postpone = true;
      *sysop_postpone = sysop_end->run_postpone.is_sysop_postpone;
    }

  return NO_ERROR;
}

/*
 * la_coordinator_process_sysop_end() - handle a LOG_SYSOP_END record read from the log
 *   return: NO_ERROR or error code
 *   lrec(in): the LOG_SYSOP_END record header
 *   final(in): LSA of the record
 *   pg_ptr(in): the log page holding the record header
 *
 * Note:
 *   Buffered items become a fragment that the outer commit waits for. Without a label, as in logs written
 *   before writesets, or when a long fragment includes outer items, it runs in commit order.
 *   An unlabeled end of a run postpone inside an outer system operation's postpone leaves the items for that
 *   operation's own end, which comes after it (la_wset_label_sysop_end_keeps_items).
 *   A labeled end without items is only marked completed on the commit-order ring; an unlabeled one is ignored.
 */
static int
la_coordinator_process_sysop_end (LOG_RECORD_HEADER * lrec, LOG_LSA * final, LOG_PAGE * pg_ptr)
{
  int error = NO_ERROR;
  bool labeled;

  if (LSA_GT (final, &la_Info.committed_lsa))
    {
      LA_APPLY *sysop_apply = la_find_apply_list (lrec->trid);

      labeled = la_wset_label_matches (lrec->trid);
      if (sysop_apply != NULL && sysop_apply->head != NULL && !labeled)
	{
	  bool logical_run_postpone, sysop_postpone;

	  error = la_get_sysop_end_postpone (pg_ptr, final, &logical_run_postpone, &sysop_postpone);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }

	  if (la_wset_label_sysop_end_keeps_items (labeled, logical_run_postpone, sysop_postpone))
	    {
	      /* rare (an independent operation whose items reached the log before its postpone): traced at level 1 */
	      LA_WSET_TRACE (1, "coordinator sysop_end trid=%d sysop_lsa=%lld|%d items=%d "
			     "action=keep_for_outer_sysop\n", lrec->trid, LSA_AS_ARGS (final), sysop_apply->num_items);
	      return NO_ERROR;
	    }
	}

      if (sysop_apply != NULL && sysop_apply->head != NULL)
	{
	  LA_APPLY *fragment = la_detach_sysop_fragment (sysop_apply, final);
	  LA_TASK task;

	  if (fragment == NULL)
	    {
	      return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	    }

	  memset (&task, 0, sizeof (task));
	  task.tranid = lrec->trid;
	  task.rectype = LOG_SYSOP_END;
	  LSA_COPY (&task.commit_lsa, final);
	  task.log_record_time = 0;
	  task.apply = fragment;
	  LSA_COPY (&task.hold_lsa, &fragment->start_lsa);
	  task.has_items = true;
	  task.is_heavy = (fragment->is_long_trans || fragment->num_items >= LA_GATE_HEAVY_ITEMS);
	  /* a statement takes la_sql_compile_mutex, so the worker must not apply it holding other tasks' locks */
	  task.has_statement = fragment->has_statement;
	  if (labeled)
	    {
	      (void) la_wset_label_take (lrec->trid, &task.dependency_lsa, &task.gap_lsa, &task.dependency_exact);
	    }
	  else
	    {
	      LSA_SET_NULL (&task.dependency_lsa);
	    }

	  /* The outer transaction's final commit must wait for this fragment to commit first. */
	  LSA_COPY (&sysop_apply->last_sysop_fragment_lsa, final);

	  if (la_Info.status == LA_STATUS_IDLE)
	    {
	      la_Info.status = LA_STATUS_BUSY;
	    }

	  LA_WSET_TRACE (1, "SYSOP slave fragment assemble trid=%d sysop_lsa=%lld|%d "
			 "dependency=%lld|%d items=%d long=%d\n",
			 task.tranid, LSA_AS_ARGS (final),
			 LSA_AS_ARGS (&task.dependency_lsa), fragment->num_items, (int) fragment->is_long_trans);

	  error = la_coordinator_submit_task (&task, !labeled || fragment->is_long_trans);
	  if (error != NO_ERROR && task.apply != NULL)
	    {
	      /* A failure before dispatch leaves this fragment outside the shutdown-owned lists. */
	      la_free_all_repl_items (task.apply);
	      free_and_init (task.apply);
	    }

	  return error;
	}

      if (!labeled)
	{
	  /* Nothing to apply and no label: the master labels every operation another commit may depend on, so
	   * no dependency points here and the commit-order ring does not need this position. A large transaction
	   * ends many such internal operations (page allocations); putting each on the ring filled it and stopped
	   * the coordinator from reading the next transactions while earlier ones were still being applied. */
	  LA_WSET_TRACE (2, "coordinator sysop_end trid=%d sysop_lsa=%lld|%d items=0 action=skip_unlabeled\n",
			 lrec->trid, LSA_AS_ARGS (final));
	  return NO_ERROR;
	}

      (void) la_wset_label_take (lrec->trid, NULL);
      error = la_coordinator_complete_without_task (final);
      if (error != NO_ERROR)
	{
	  return error;
	}

      LA_DEBUG_LOG (ARG_FILE_LINE,
		    "coordinator complete_sysop_end trid=%d lsa=%lld|%d apply=%p head=%p committed=%lld|%d\n",
		    lrec->trid, LSA_AS_ARGS (final), (void *) sysop_apply,
		    (sysop_apply ? (void *) sysop_apply->head : NULL), LSA_AS_ARGS (&la_Info.committed_lsa));
      LA_WSET_TRACE (1, "coordinator sysop_end trid=%d sysop_lsa=%lld|%d committed_lsa=%lld|%d items=%d "
		     "action=complete_without_task long=%d\n",
		     lrec->trid, LSA_AS_ARGS (final),
		     LSA_AS_ARGS (&la_Info.committed_lsa),
		     sysop_apply == NULL ? 0 : sysop_apply->num_items,
		     (int) (sysop_apply != NULL && sysop_apply->is_long_trans));
    }
  else
    {
      /* Not reached in practice: at startup committed_lsa is set to the required LSA the log is read again
       * from, and while running it follows the frontier, which never passes a commit not yet read. If it were
       * reached for a labeled operation, its items would stay in the outer transaction's slot and be applied
       * again with the outer commit; the items count in the trace below would show it. */
      LA_DEBUG_LOG (ARG_FILE_LINE,
		    "coordinator skip_sysop_end_already_committed trid=%d lsa=%lld|%d committed=%lld|%d\n",
		    lrec->trid, LSA_AS_ARGS (final), LSA_AS_ARGS (&la_Info.committed_lsa));

      bool trace_enabled = la_wset_trace_is_enabled (2);

      if (trace_enabled)
	{
	  LA_APPLY *sysop_apply = la_find_apply_list (lrec->trid);

	  LA_WSET_TRACE_IF (trace_enabled,
			    "coordinator sysop_end trid=%d sysop_lsa=%lld|%d committed_lsa=%lld|%d items=%d "
			    "action=skip\n",
			    lrec->trid, LSA_AS_ARGS (final),
			    LSA_AS_ARGS (&la_Info.committed_lsa), sysop_apply == NULL ? 0 : sysop_apply->num_items);
	}
    }

  return NO_ERROR;
}

/*
 * la_coordinator_set_commit_dependency() - set the dependency of a commit task read from the log
 *   return: true if the master's label for this commit was found
 *   task(in/out): the commit task; its dependency is set here
 *
 * Note:
 *   The dependency comes from LOG_DUMMY_WSET_LABEL before COMMIT, raised to this transaction's own SYSOP
 *   fragments so the outer COMMIT runs after them. A writeset master labels every commit that has replicated
 *   items; without a label (a master that writes none, or a label it failed to write) the conflicts are
 *   unknown, so such a commit waits for every earlier commit, as the serial applier would.
 */
static bool
la_coordinator_set_commit_dependency (LA_TASK * task)
{
  bool has_label;
  LOG_LSA previous_lsa;

  has_label = la_wset_label_take (task->tranid, &task->dependency_lsa, &task->gap_lsa, &task->dependency_exact);

  if (task->apply != NULL && !LSA_ISNULL (&task->apply->last_sysop_fragment_lsa))
    {
      /* CBRD-28762: the own fragment is another predecessor; unless it is the one unit or under the gap-free part,
       * need every unit up to the dependency */
      if (task->dependency_exact && !LSA_EQ (&task->apply->last_sysop_fragment_lsa, &task->dependency_lsa)
	  && (LSA_ISNULL (&task->gap_lsa) || LSA_GT (&task->apply->last_sysop_fragment_lsa, &task->gap_lsa)))
	{
	  task->dependency_exact = false;
	}
      if (LSA_GT (&task->apply->last_sysop_fragment_lsa, &task->dependency_lsa))
	{
	  LSA_COPY (&task->dependency_lsa, &task->apply->last_sysop_fragment_lsa);
	}
    }

  if (task->has_items && !has_label && la_gate_get_order_tail (&previous_lsa)
      && (LSA_ISNULL (&task->dependency_lsa) || LSA_GT (&previous_lsa, &task->dependency_lsa)))
    {
      LSA_COPY (&task->dependency_lsa, &previous_lsa);
    }

  return has_label;
}

/*
 * la_coordinator_process_commit() - handle a LOG_COMMIT record above committed_lsa read from the log
 *   return: NO_ERROR or error code
 *   lrec(in): the LOG_COMMIT record header
 *   final(in): LSA of the record
 *   pg_ptr(in): log page holding the record
 *
 * Note:
 *   The commit becomes a task carrying the transaction's repl_list slot and its dependency, and is handed to
 *   la_coordinator_submit_task. A failure sets la_applier_need_shutdown, except a failure while waiting for
 *   delayed replication.
 */
static int
la_coordinator_process_commit (LOG_RECORD_HEADER * lrec, LOG_LSA * final, LOG_PAGE * pg_ptr)
{
  LA_TASK task;
  time_t eot_time;
  bool has_label;
  int error;

  eot_time = la_retrieve_eot_time (pg_ptr, final, &error);
  if (error == ER_OUT_OF_VIRTUAL_MEMORY)
    {
      return error;
    }

  /* Honor replica timing before submitting this COMMIT, while earlier tasks continue to make progress. */
  if (eot_time != 0)
    {
      error = la_delay_replica (eot_time);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  /* make _db_ha_apply_info.status busy */
  if (la_Info.status == LA_STATUS_IDLE)
    {
      la_Info.status = LA_STATUS_BUSY;
    }

  memset (&task, 0, sizeof (task));
  task.tranid = lrec->trid;
  task.rectype = lrec->type;
  task.log_record_time = eot_time;
  LSA_COPY (&task.commit_lsa, final);
  /* the worker uses the slot directly and never looks up la_Info.repl_lists */
  task.apply = la_find_apply_list (lrec->trid);
  if (task.apply != NULL)
    {
      LSA_COPY (&task.hold_lsa, &task.apply->start_lsa);
    }
  else
    {
      LSA_SET_NULL (&task.hold_lsa);
    }
  task.has_items = (task.apply != NULL && task.apply->head != NULL);
  /* a long transaction drops its items past LA_MAX_REPL_ITEMS and counts only the ones it keeps */
  task.is_heavy = (task.apply != NULL && (task.apply->is_long_trans || task.apply->num_items >= LA_GATE_HEAVY_ITEMS));
  task.has_statement = (task.apply != NULL && task.apply->has_statement);
  has_label = la_coordinator_set_commit_dependency (&task);
  if (task.has_items)
    {
      la_stat_count_commit_read ();
    }

  LA_WSET_TRACE (1, "coordinator commit trid=%d commit_lsa=%lld|%d items=%d has_label=%d dependency=%lld|%d "
		 "path=%s\n",
		 lrec->trid, LSA_AS_ARGS (final),
		 task.apply == NULL ? 0 : task.apply->num_items, (int) has_label,
		 LSA_AS_ARGS (&task.dependency_lsa), "parallel");

  if (!task.has_items)
    {
      /* Nothing to apply (a transaction that replicated nothing, or one whose rows went out in its independent
       * operations). Sent to a worker it sat uncommitted in that worker's open transaction until the commit
       * interval, and any later unit depending past its position saw units on several workers and waited for all
       * of them; under a chain of SELECT INCR every increment waited so. It is completed here instead: the
       * frontier moves only through completed units in order, so completing it early lets no unit before it be
       * skipped. */
      if (task.apply != NULL)
	{
	  LSA_SET_NULL (&task.apply->start_lsa);
	  LSA_SET_NULL (&task.apply->last_lsa);
	  LSA_SET_NULL (&task.apply->last_sysop_fragment_lsa);
	  la_release_apply_slot (task.apply);
	}

      error = la_coordinator_complete_without_task (final);
      if (error != NO_ERROR)
	{
	  la_applier_need_shutdown = true;
	  return error;
	}

      /* as a retire does: count the commit and show when the master wrote it, but only once everything up to it
       * is applied. The workers may still apply many units before it (a SELECT INCR read in a backlog of
       * INSERTs): shown now, its time made the delay look like none and halved the commit interval. */
      if (task.rectype == LOG_COMMIT)
	{
	  la_Info.commit_counter++;
	  la_gate_defer_record_time (final, eot_time);
	}

      /* as a retire does: with no task to retire after it, committed_lsa would wait for the next one */
      LOG_LSA frontier;
      if (la_gate_get_frontier (&frontier) && LSA_GT (&frontier, &la_Info.committed_lsa))
	{
	  LSA_COPY (&la_Info.committed_lsa, &frontier);
	}
      la_coordinator_show_applied_record_time ();

      return NO_ERROR;
    }

  if (task.apply != NULL)
    {
      task.apply->commit_read = true;
    }

  error = la_coordinator_submit_task (&task);
  if (error != NO_ERROR)
    {
      la_applier_need_shutdown = true;
    }

  return error;
}

static int
la_log_record_process (LOG_RECORD_HEADER * lrec, LOG_LSA * final, LOG_PAGE * pg_ptr)
{
  LA_APPLY *apply = NULL;
  int error = NO_ERROR;
  LOG_REC_HA_SERVER_STATE *ha_server_state;
  char buffer[256];
  time_t eot_time;

  if (lrec->trid == NULL_TRANID || LSA_GT (&lrec->prev_tranlsa, final) || LSA_GT (&lrec->back_lsa, final))
    {
      if (lrec->type != LOG_END_OF_LOG)
	{
	  la_applier_need_shutdown = true;

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_INVALID_REPL_LOG_RECORD, 10, final->pageid, final->offset,
		  lrec->forw_lsa.pageid, lrec->forw_lsa.offset, lrec->back_lsa.pageid, lrec->back_lsa.offset,
		  lrec->trid, lrec->prev_tranlsa.pageid, lrec->prev_tranlsa.offset, lrec->type);
	  return ER_LOG_PAGE_CORRUPTED;
	}
    }

  if ((lrec->type != LOG_END_OF_LOG && lrec->type != LOG_DUMMY_HA_SERVER_STATE && lrec->type != LOG_DUMMY_WSET_LABEL)
      && lrec->trid != LOG_SYSTEM_TRANID && LSA_ISNULL (&lrec->prev_tranlsa))
    {
      apply = la_add_apply_list (lrec->trid);
      if (apply == NULL)
	{
	  la_applier_need_shutdown = true;

	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  else
	    {
	      return ER_FAILED;
	    }
	}
      if (LSA_ISNULL (&apply->start_lsa))
	{
	  LSA_COPY (&apply->start_lsa, final);
	}
    }

  la_Info.is_end_of_record = false;
  switch (lrec->type)
    {
    case LOG_END_OF_LOG:
      {
	int next_page_exists = la_does_page_exist (final->pageid + 1);
	int current_page_exists = LA_PAGE_DOESNOT_EXIST;
	if (next_page_exists < 0)
	  {
	    return next_page_exists;
	  }
	if (next_page_exists != LA_PAGE_DOESNOT_EXIST)
	  {
	    current_page_exists = la_does_page_exist (final->pageid);
	    if (current_page_exists < 0)
	      {
		return current_page_exists;
	      }
	  }
	if (next_page_exists != LA_PAGE_DOESNOT_EXIST && current_page_exists == LA_PAGE_EXST_IN_ARCHIVE_LOG)
	  {
	    /* when we meet the END_OF_LOG of archive file, skip log page */
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_UNEXPECTED_EOF_IN_ARCHIVE_LOG, 2, final->pageid,
		    final->offset);
	    final->pageid++;
	    final->offset = 0;
	  }
	else
	  {
	    /* we meet the END_OF_LOG */
#if defined (LA_VERBOSE_DEBUG)
	    er_log_debug (ARG_FILE_LINE, "reached END_OF_LOG in active log. LSA(%d|%d)", final->pageid, final->offset);
#endif
	    la_Info.is_end_of_record = true;
	  }
	return ER_INTERRUPTED;
      }

    case LOG_REPLICATION_DATA:
    case LOG_REPLICATION_STATEMENT:
      /* add the replication log to the target transaction */
      error = la_set_repl_log (pg_ptr, lrec->type, lrec->trid, final);
      if (error != NO_ERROR)
	{
	  la_applier_need_shutdown = true;
	  return error;
	}
      break;

    case LOG_SYSOP_END:
      error = la_coordinator_process_sysop_end (lrec, final, pg_ptr);
      if (error != NO_ERROR)
	{
	  la_applier_need_shutdown = true;
	  return error;
	}
      break;

    case LOG_COMMIT:
      /* apply the replication log to the slave */
      if (LSA_GT (final, &la_Info.committed_lsa))
	{
	  error = la_coordinator_process_commit (lrec, final, pg_ptr);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
      else
	{
	  la_free_repl_items_by_tranid (lrec->trid);
	}
      break;

    case LOG_ABORT:
      {
	bool trace_enabled = la_wset_trace_is_enabled (1);

	if (trace_enabled)
	  {
	    LA_APPLY *abort_apply = la_find_apply_list (lrec->trid);

	    LA_WSET_TRACE_IF (trace_enabled, "coordinator abort trid=%d abort_lsa=%lld|%d items=%d path=%s\n",
			      lrec->trid, LSA_AS_ARGS (final),
			      abort_apply == NULL ? 0 : abort_apply->num_items, "parallel");
	  }
      }
      la_free_repl_items_by_tranid (lrec->trid);
      break;

    case LOG_DUMMY_CRASH_RECOVERY:
      snprintf (buffer, sizeof (buffer), "process log record (type:%d). skip this log record. LSA: %lld|%d",
		lrec->type, (long long int) final->pageid, (int) final->offset);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

      LSA_COPY (final, &lrec->forw_lsa);
      return ER_INTERRUPTED;

    case LOG_END_CHKPT:
      break;

    case LOG_DUMMY_HA_SERVER_STATE:
      ha_server_state = la_get_ha_server_state (pg_ptr, final);
      if (ha_server_state == NULL)
	{
	  if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "failed to read LOG_DUMMY_HA_SERVER_STATE");
	  break;
	}

      if (ha_server_state->state != HA_SERVER_STATE_ACTIVE && ha_server_state->state != HA_SERVER_STATE_TO_BE_STANDBY)
	{
	  if (la_Info.db_lockf_vdes != NULL_VOLDES)
	    {
	      snprintf_dots_truncate (buffer, sizeof (buffer) - 1, "the state of HA server (%s@%s) is changed to %s",
				      la_slave_db_name, la_peer_host,
				      css_ha_server_state_string ((HA_SERVER_STATE) ha_server_state->state));
	      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

	      la_Info.is_role_changed = true;

	      return ER_INTERRUPTED;
	    }
	}
      else
	{
	  if (la_is_repl_lists_empty ())
	    {
	      /* The apply info shows when the master last wrote a record, once everything before it is applied: with
	       * no transaction left half read, the serial applier had applied all of them here, but the workers may
	       * still hold units read before it. Its time shows when they are applied, at once when none is left
	       * (la_coordinator_show_applied_record_time). The apply info thread stores it: a commit here would stop
	       * the coordinator for the server's log flush each time the master writes this record, while the
	       * workers drain their queues. Without the thread, the main loop stores it. */
	      la_gate_defer_record_time (final, ha_server_state->at_time);
	      la_coordinator_show_applied_record_time ();
	      error = la_log_commit_in_background (true);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	    }

	  /* The serial applier committed here when no transaction was left half read: it applied each transaction
	   * as it read the COMMIT, so its lists were empty then. Ask the workers to commit what they were given so far
	   * at the same points. The lists here are not empty then, as they still hold the transactions waiting in the
	   * workers' queues. Left open until the commit interval, a worker's transaction holds thousands of changes:
	   * the same rows get long chains of versions that readers on the slave walk and vacuum cannot clean. */
	  if (!la_has_unfinished_read ())
	    {
	      la_task_queue_request_commit ();
	    }
	}
      break;

    case LOG_DUMMY_WSET_LABEL:
      /* keep the label in the holder; the next LOG_COMMIT or LOG_SYSOP_END of the same trid takes it. */
      {
	LOG_LSA dependency_lsa;
	LOG_LSA gap_lsa;

	error = la_get_wset_label (pg_ptr, final, &dependency_lsa, &gap_lsa);
	if (error != NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "failed to read LOG_DUMMY_WSET_LABEL");
	    return error;
	  }
	la_wset_label_store (lrec->trid, &dependency_lsa, &gap_lsa);
	LA_DEBUG_LOG (ARG_FILE_LINE, "coordinator ws_label trid=%d dependency_lsa=%lld|%d at=%lld|%d\n", lrec->trid,
		      LSA_AS_ARGS (&dependency_lsa), LSA_AS_ARGS (final));
	LA_WSET_TRACE (2, "coordinator label trid=%d label_lsa=%lld|%d dependency=%lld|%d\n",
		       lrec->trid, LSA_AS_ARGS (final), LSA_AS_ARGS (&dependency_lsa));
      }
      break;

    default:
      break;
    }				/* switch(lrec->type) */

  /* if this is the last record of the archive log.. we have to fetch the next page. So, increase the pageid, but we
   * don't know the exact offset of the next record. the offset would be adjusted after getting the next log page */
  if (lrec->forw_lsa.pageid == -1 || lrec->type <= LOG_SMALLER_LOGREC_TYPE || lrec->type >= LOG_LARGER_LOGREC_TYPE)
    {
      int page_exists = la_does_page_exist (final->pageid);
      if (page_exists < 0)
	{
	  return page_exists;
	}
      if (page_exists == LA_PAGE_EXST_IN_ARCHIVE_LOG)
	{
	  snprintf (buffer, sizeof (buffer), "process last log record in archive. LSA: %lld|%d",
		    (long long int) final->pageid, (int) final->offset);
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

	  final->pageid++;
	  final->offset = 0;
	}

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_INVALID_REPL_LOG_RECORD, 10, final->pageid, final->offset,
	      lrec->forw_lsa.pageid, lrec->forw_lsa.offset, lrec->back_lsa.pageid, lrec->back_lsa.offset, lrec->trid,
	      lrec->prev_tranlsa.pageid, lrec->prev_tranlsa.offset, lrec->type);

      return ER_LOG_PAGE_CORRUPTED;
    }

  return NO_ERROR;
}

static char *
la_get_hostname_from_log_path (char *log_path)
{
  char *hostname = NULL, *p;

  if (log_path == NULL)
    {
      return NULL;
    }

  p = log_path;
  p += (strlen (log_path) - 1);

  /* log_path: "path/dbname_hostname/" */
  if (*p == '/')
    {
      p--;
    }

  while (*p != '/')
    {
      p--;
      if (p == log_path)
	{
	  return NULL;
	}
    }

  hostname = strstr (p, la_slave_db_name);
  if (hostname == NULL)
    {
      return NULL;
    }

  hostname += strlen (la_slave_db_name);
  if (*hostname != '_')
    {
      return NULL;
    }

  return hostname + 1;
}

/*
 * la_is_done_state() - check whether the applier reports done at the record end of a source in this state
 *   return: true if done is reported
 *   ha_server_state(in): source state in the copied log header
 */
static bool
la_is_done_state (int ha_server_state)
{
  return (ha_server_state == HA_SERVER_STATE_DEAD || ha_server_state == HA_SERVER_STATE_STANDBY
	  || ha_server_state == HA_SERVER_STATE_MAINTENANCE);
}

/*
 * la_record_end_is_stale() - check whether the record end an iteration reached is short of the copied log
 *   return: true if the source has stopped and the copied log holds records past the end the iteration reached
 *   iter_log_hdr(in): the copied log header the iteration started with
 *
 * Note: an iteration reads its page once. If the copied log grows meanwhile, the END_OF_LOG it reaches
 *       in that page is not the end of the copied log, although the header may have been re-read since.
 *       Only a stopped source matters: it is the one that lets the applier report done.
 *       When neither header is synchronized, the eof is the source's and the iteration stops at the last
 *       received page (see la_is_received_log_end ()). The copied log has grown only if that page has moved.
 */
static bool
la_record_end_is_stale (const LOG_HEADER * iter_log_hdr)
{
  const LOG_HEADER *log_hdr = la_Info.act_log.log_hdr;

  if (!la_is_done_state (log_hdr->ha_server_state))
    {
      return false;
    }

  if (log_hdr->ha_file_status == LOG_HA_FILESTAT_SYNCHRONIZED
      || iter_log_hdr->ha_file_status == LOG_HA_FILESTAT_SYNCHRONIZED)
    {
      return la_Info.final_lsa < log_hdr->eof_lsa;
    }

  return log_hdr->append_lsa.load ().pageid > iter_log_hdr->append_lsa.load ().pageid;
}

/*
 * la_is_received_log_end() - check whether the records an iteration stops at the received pages are all it gets
 *   return: true if the source is dead, the copied log header is not synchronized and the source is lost
 *   iter_log_hdr(in): the copied log header the iteration started with
 *
 * Note: while copylogdb catches up, the copied log header keeps the source's eof and an append LSA of
 *       (the last received page, NULL_OFFSET). If the source dies then, copylogdb records it dead in that
 *       header and stops: the pages after the append page never arrive, so the record end the applier can
 *       reach in the received pages is the end of the copied log.
 *       copylogdb records the source dead also when only its server died, or only its connection broke, and the
 *       rest arrives later. Only cub_master hears the source node: the source is lost when its HA verdict says so,
 *       and the local server is to-be-active (la_Info.is_failing_over, la_check_lost_source ()).
 */
static bool
la_is_received_log_end (const LOG_HEADER * iter_log_hdr)
{
  return iter_log_hdr->ha_server_state == HA_SERVER_STATE_DEAD
    && iter_log_hdr->ha_file_status != LOG_HA_FILESTAT_SYNCHRONIZED && la_Info.is_failing_over;
}

/*
 * la_is_cut_active_pending() - check whether the local server may still become active by the kept cut
 *   return: true if a cut is kept, the local server has not been seen active since, and the promotion of the cut
 *           is in progress in the HA verdict
 *
 * Note: done reached the local server, which becomes active without telling this applier. It must be seen active
 *       before this applier restarts, or the restarted applier cannot tell whether to skip the log past the cut.
 */
static bool
la_is_cut_active_pending (void)
{
  return !LSA_ISNULL (&la_Info.cut_lsa) && !la_Info.cut_active_seen
    && (la_Info.verdict.flags & HB_VERDICT_VALID_PROMOTION)
    && la_Info.verdict.epoch.start == la_Info.cut_epoch.start && la_Info.verdict.epoch.seq == la_Info.cut_epoch.seq;
}

/*
 * la_read_verdict_node() - what the HA verdict of this loop tells of the source
 *   node(in): the source in the verdict
 *
 * Note: a source declared lost stays so until the promotion ends, for the done reported at a cut. If its node is
 *       heard again meanwhile, it is not gone any more.
 */
static void
la_read_verdict_node (const HB_HA_VERDICT_NODE * node)
{
  la_Info.is_source_lost = (node->flags & HB_VERDICT_NODE_SOURCE_LOST) != 0;
  la_Info.is_lost_source_heard = la_Info.is_source_lost && !(node->flags & HB_VERDICT_NODE_GONE);
  la_Info.peer_wait_reason = la_Info.is_lost_source_heard ? HB_WAIT_NOT_ELAPSED : node->wait_reason;
}

/*
 * la_refresh_ha_verdict() - copy the HA verdict cub_master pushed, and find the source in it
 *
 * Note: called once a loop of the applier. Every decision in the loop reads this copy, so that the cut and its
 *       notification follow the same verdict. A verdict older than its stale_after is not used: cub_master may be
 *       stuck. No verdict means waiting, as before (an older cub_master does not send one).
 */
static void
la_refresh_ha_verdict (void)
{
  const HB_HA_VERDICT_NODE *node;

  la_Info.is_verdict_fresh = false;
  la_Info.is_source_lost = false;
  la_Info.is_lost_source_heard = false;
  la_Info.peer_wait_reason = LA_WAIT_NO_VERDICT;

  if (!hb_get_ha_verdict (&la_Info.verdict))
    {
      return;
    }

  if (hb_monotonic_msecs () - la_Info.verdict.computed_at > la_Info.verdict.stale_after)
    {
      la_Info.peer_wait_reason = LA_WAIT_STALE_VERDICT;
      return;
    }
  la_Info.is_verdict_fresh = true;

  node = hb_find_ha_verdict_node (&la_Info.verdict, la_peer_host);
  if (node == NULL)
    {
      la_Info.peer_wait_reason = LA_WAIT_NOT_IN_VERDICT;
      return;
    }

  la_read_verdict_node (node);
}

/*
 * la_wait_reason_string() - the name of a reason to wait for the source
 *   return: the name
 *   reason(in): HB_WAIT_REASON, or LA_WAIT_NO_VERDICT, LA_WAIT_STALE_VERDICT, LA_WAIT_NOT_IN_VERDICT
 */
static const char *
la_wait_reason_string (int reason)
{
  switch (reason)
    {
    case LA_WAIT_NO_VERDICT:
      return "no_verdict";
    case LA_WAIT_STALE_VERDICT:
      return "stale_verdict";
    case LA_WAIT_NOT_IN_VERDICT:
      return "not_in_verdict";
    default:
      return hb_wait_reason_string (reason);
    }
}

/*
 * la_ask_local_server_state() - ask the local server its HA state
 */
static void
la_ask_local_server_state (void)
{
  /* HA_SERVER_STATE_NA asks the current state without changing it. it is also what a failed request returns */
  la_Info.local_server_state = boot_change_ha_mode (HA_SERVER_STATE_NA, false, 0);
  la_Info.local_state_asked_time = hb_monotonic_msecs () / 1000;
  la_Info.local_state_epoch = la_Info.verdict.epoch;
}

/*
 * la_forced_active_tail_notice() - what becomes of the log not received if the local server is forced active
 *   return: the sentence the notification of the wait ends with
 *
 * Note: a cut not ended yet decides it, whichever promotion it is of: la_check_lost_source () keeps in the cut file
 *       that the local server is active, and la_skip_tail_record () skips the records past the cut then.
 */
static const char *
la_forced_active_tail_notice (void)
{
  if (LSA_ISNULL (&la_Info.cut_lsa) || !LSA_ISNULL (&la_Info.cut_end_lsa))
    {
      return "the log not received is applied if the source comes back after that: stop its replication or rebuild it "
	"first";
    }
  if (la_Info.is_tail_halted)
    {
      return "the log past the cut kept before is neither applied nor skipped: rebuild one of the nodes";
    }
  return "the log past the cut kept before is not applied if the source comes back after that";
}

/*
 * la_check_lost_source() - check whether the log the source has not sent is to be given up
 *   log_hdr(in): the copied log header of this loop
 *
 * Note: la_Info.is_failing_over is set when the source is dead with a copied log that is not synchronized,
 *       cub_master declared it lost, and the local server is to-be-active (heartbeat fails over to it). The local
 *       server is asked once a second while it matters, less often otherwise. la_change_state () asks it again
 *       right before it reports done at a cut.
 *       A lost source that is heard again is not cut: its server may be recovering, and the rest of its log arrives
 *       after that. With a cut that has not ended it does not wait: what arrives past the cut is not applied, at least up
 *       to the next restart of the source.
 *       While it is not set and the local server waits to-be-active for this source, the applier tells why, when
 *       the reason changes and every LA_WAIT_WARNING_INTERVAL_IN_SECS: an operator who restarts heartbeat to end
 *       the wait makes cub_master forget it heard the source.
 *       Once the source is cut, the applier keeps in the cut file that the local server became active: the cut
 *       records past it are then skipped whatever cub_master says later (la_skip_tail_record ()).
 *       A local server an operator forced active is not cut: this applier is not told it was forced. What the source
 *       wrote past the received log is applied if the source comes back, unless a cut kept before has not ended. The
 *       notification of the wait tells which (la_forced_active_tail_notice ()).
 */
static void
la_check_lost_source (const LOG_HEADER * log_hdr)
{
  bool is_dead_short, is_given_up;
  INT64 now, ask_interval;
  char buffer[LINE_MAX];

  is_dead_short = log_hdr->ha_server_state == HA_SERVER_STATE_DEAD
    && log_hdr->ha_file_status != LOG_HA_FILESTAT_SYNCHRONIZED;

  /* an active local server is asked less often: it stays active until heartbeat demotes it, which ends the
   * promotion. a new promotion is asked at once */
  now = hb_monotonic_msecs () / 1000;
  if (la_Info.is_source_lost && la_Info.local_server_state != HA_SERVER_STATE_ACTIVE)
    {
      ask_interval = 1;
    }
  else if (la_is_cut_active_pending ())
    {
      /* the local server may become active by the cut any time */
      ask_interval = 1;
    }
  else if (la_Info.local_server_state == HA_SERVER_STATE_ACTIVE
	   && la_Info.local_state_epoch.start == la_Info.verdict.epoch.start
	   && la_Info.local_state_epoch.seq == la_Info.verdict.epoch.seq)
    {
      ask_interval = LA_ACTIVE_STATE_ASK_INTERVAL_IN_SECS;
    }
  else if (la_Info.is_source_lost)
    {
      /* active in another epoch: a new promotion */
      ask_interval = 1;
    }
  else if (is_dead_short)
    {
      /* heartbeat may make it to-be-active any time */
      ask_interval = 1;
    }
  else
    {
      ask_interval = LA_IDLE_STATE_ASK_INTERVAL_IN_SECS;
    }

  if ((is_dead_short || la_Info.is_source_lost || (!LSA_ISNULL (&la_Info.cut_lsa) && !la_Info.cut_active_seen))
      && now - la_Info.local_state_asked_time >= ask_interval)
    {
      la_ask_local_server_state ();

      if (!LSA_ISNULL (&la_Info.cut_lsa) && !la_Info.cut_active_seen
	  && la_Info.local_server_state == HA_SERVER_STATE_ACTIVE)
	{
	  la_Info.cut_active_seen = true;
	  la_save_cut_file ();
	}
    }

  la_remove_ended_cut_file ();

  /* a change of the cut the file failed to keep (a stop, the local server seen active, the end of a skip) */
  if (la_Info.is_cut_file_dirty && now != la_Info.cut_file_retry_time)
    {
      la_Info.cut_file_retry_time = now;
      (void) la_save_cut_file ();
    }

  /* a split-brain in the promotion of a cut is kept in the cut file once seen: cub_master forgets the promotion
   * when it restarts, or after more promotions end, possibly before the source comes back */
  if (!LSA_ISNULL (&la_Info.cut_lsa) && LSA_ISNULL (&la_Info.cut_end_lsa) && !la_Info.is_tail_halted
      && la_Info.is_verdict_fresh && la_is_epoch_split_brain (&la_Info.cut_epoch))
    {
      snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
			      "split-brain observed in epoch %lld.%d: a node was heard as master after the local node "
			      "took over from the source (%s@%s) at the cut %lld|%d. the log the source wrote past the cut "
			      "will be neither applied nor skipped: rebuild one of the nodes",
			      (long long int) la_Info.cut_epoch.start, la_Info.cut_epoch.seq, la_slave_db_name,
			      la_peer_host, LSA_AS_ARGS (&la_Info.cut_lsa));
      (void) la_halt_tail (buffer);
    }

  is_given_up = la_Info.is_source_lost
    && (!la_Info.is_lost_source_heard || (!LSA_ISNULL (&la_Info.cut_lsa) && LSA_ISNULL (&la_Info.cut_end_lsa)));
  la_Info.is_failing_over = is_dead_short && is_given_up && la_Info.local_server_state == HA_SERVER_STATE_TO_BE_ACTIVE;

  /* the local server waits for this source, which cub_master does not declare lost or hears again */
  if (is_dead_short && !is_given_up && la_Info.local_server_state == HA_SERVER_STATE_TO_BE_ACTIVE)
    {
      if (la_Info.peer_wait_reason != la_Info.last_wait_reason)
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "the source node (%s@%s) is %s by the heartbeat of this node "
				  "(wait reason %s): waiting for the rest of its log", la_slave_db_name, la_peer_host,
				  la_Info.is_lost_source_heard ? "heard again" : "not declared lost",
				  la_wait_reason_string (la_Info.peer_wait_reason));
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	  la_Info.last_wait_reason = la_Info.peer_wait_reason;
	  la_Info.last_wait_warning_time = now;
	}
      else if (now - la_Info.last_wait_warning_time >= LA_WAIT_WARNING_INTERVAL_IN_SECS)
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "the local server is still to-be-active, waiting for the rest of the log of the source "
				  "node (%s@%s), which is %s by the heartbeat of this node (wait reason %s). "
				  "start the source node and its server, or make this node active with 'cubrid changemode -m active "
				  "--force'. %s", la_slave_db_name, la_peer_host,
				  la_Info.is_lost_source_heard ? "heard again" : "not declared lost",
				  la_wait_reason_string (la_Info.peer_wait_reason), la_forced_active_tail_notice ());
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	  la_Info.last_wait_warning_time = now;
	}
    }
  else
    {
      la_Info.last_wait_reason = HB_WAIT_NONE;
    }

  /* cub_master does not hear the source, but its log still arrives: heartbeat may be cut from it alone */
  if (!is_dead_short && log_hdr->ha_server_state != HA_SERVER_STATE_DEAD && la_Info.is_source_lost
      && !la_Info.is_lost_source_heard && la_Info.local_server_state == HA_SERVER_STATE_TO_BE_ACTIVE)
    {
      if (la_Info.lost_connected_since == 0)
	{
	  la_Info.lost_connected_since = now;
	}
      else if (la_Info.lost_connected_since > 0
	       && now - la_Info.lost_connected_since >= LA_LOST_CONNECTED_WARNING_IN_SECS)
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "the heartbeat of this node declared the source node (%s@%s) lost, but its log still "
				  "arrives: the heartbeat between the nodes may be cut while the source is alive",
				  la_slave_db_name, la_peer_host);
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	  la_Info.lost_connected_since = -1;	/* told once */
	}
    }
  else
    {
      la_Info.lost_connected_since = 0;
    }
}

/*
 * la_write_cut_lsa() - keep where the applier reports done on the received log of a lost source
 *   return: NO_ERROR, or ER_HA_GENERIC_ERROR if the file is not kept: done is not reported then
 *   cut_lsa(in): the record end the applier reached in the received pages
 *
 * Note: the file outlives the applier: heartbeat restarts it, and it reads the copied log again from the required
 *       LSA, which is before the cut. It is written before the applier reports done, as the local server may fail
 *       over right after. It keeps the creation time of the source database: a file of another copied log is
 *       dropped when it is read. It keeps the epoch of the verdict that declared the source lost.
 *       A cut at the same record is a promotion that came again while the source is still lost: what the file
 *       knows of an earlier one stays. If the local server was seen active after it, the epoch of that promotion
 *       stays too, as its split-brain is the one that matters.
 */
static int
la_write_cut_lsa (const LOG_LSA * cut_lsa)
{
  bool is_same_cut, is_active_kept;
  LOG_LSA old_cut_lsa, old_cut_end_lsa, old_source_eof_lsa;
  HB_EPOCH old_epoch;
  bool old_active_seen, old_done_sent, old_skipping, old_halted, old_dirty;

  is_same_cut = !LSA_ISNULL (&la_Info.cut_lsa) && LSA_EQ (&la_Info.cut_lsa, cut_lsa);
  LSA_COPY (&old_cut_lsa, &la_Info.cut_lsa);
  LSA_COPY (&old_cut_end_lsa, &la_Info.cut_end_lsa);
  LSA_COPY (&old_source_eof_lsa, &la_Info.cut_source_eof_lsa);
  old_epoch = la_Info.cut_epoch;
  old_active_seen = la_Info.cut_active_seen;
  old_done_sent = la_Info.cut_done_sent;
  old_skipping = la_Info.is_skipping_tail;
  old_halted = la_Info.is_tail_halted;
  old_dirty = la_Info.is_cut_file_dirty;

  /* the skip of an earlier cut reached the end of the received log again: the source was lost again before it
   * restarted. the local server may have served writes after the earlier cut: what was known of it stays */
  is_active_kept = (is_same_cut && old_active_seen) || old_skipping;

  LSA_COPY (&la_Info.cut_lsa, cut_lsa);
  LSA_SET_NULL (&la_Info.cut_end_lsa);
  la_Info.cut_source_eof_lsa = la_Info.act_log.log_hdr->eof_lsa.load ();
  /* a report that fails may still have reached the server: the file says it may have, from before it is sent */
  la_Info.cut_done_sent = true;
  if (!is_active_kept)
    {
      la_Info.cut_epoch = la_Info.verdict.epoch;
    }
  la_Info.cut_active_seen = is_active_kept;
  la_Info.is_skipping_tail = false;
  la_Info.is_tail_waiting_active = false;
  if (!is_same_cut)
    {
      la_Info.is_tail_halted = false;
    }

  if (la_save_cut_file () != NO_ERROR)
    {
      /* done is not reported: the next loop tries again */
      LSA_COPY (&la_Info.cut_lsa, &old_cut_lsa);
      LSA_COPY (&la_Info.cut_end_lsa, &old_cut_end_lsa);
      LSA_COPY (&la_Info.cut_source_eof_lsa, &old_source_eof_lsa);
      la_Info.cut_epoch = old_epoch;
      la_Info.cut_active_seen = old_active_seen;
      la_Info.cut_done_sent = old_done_sent;
      la_Info.is_skipping_tail = old_skipping;
      la_Info.is_tail_halted = old_halted;
      /* the file keeps the old cut, which is the one in la_Info again: what it failed to keep of it is still due */
      la_Info.is_cut_file_dirty = old_dirty;
      return ER_HA_GENERIC_ERROR;
    }

  return NO_ERROR;
}

/*
 * la_save_cut_file() - write the cut in la_Info to its file
 *   return: NO_ERROR, or ER_HA_GENERIC_ERROR if the file may not be on the disk
 *
 * Note: the fields are the creation time of the source database, the cut, the epoch, whether the local server was
 *       seen active since the cut, whether done was reported at it, whether the records past it stopped the
 *       applier, where their skip ended (NULL while it has not), and the eof the source had told at the cut.
 */
static int
la_save_cut_file (void)
{
  FILE *fp;
  int dir_fd;
  char tmp_path[PATH_MAX + 8];
  char buffer[LINE_MAX];
  bool is_written;
  LOG_LSA file_cut_lsa;

  /* after the skip ended cut_lsa is NULL, and a file written late must still keep the cut: a restarted applier skips
   * from it up to cut_end_lsa */
  LSA_COPY (&file_cut_lsa, LSA_ISNULL (&la_Info.cut_lsa) ? &la_Info.ended_cut_lsa : &la_Info.cut_lsa);

  /* write a whole file, rename it and sync the directory, so that a crash leaves the old file or the new one */
  snprintf (tmp_path, sizeof (tmp_path), "%s.tmp", la_Info.cut_path);
  fp = fopen (tmp_path, "w");
  is_written = fp != NULL
    && fprintf (fp, "%lld %lld %d %lld %d %d %d %d %lld %d %lld %d\n",
		(long long int) la_Info.act_log.log_hdr->db_creation, LSA_AS_ARGS (&file_cut_lsa),
		(long long int) la_Info.cut_epoch.start, la_Info.cut_epoch.seq, la_Info.cut_active_seen ? 1 : 0,
		la_Info.cut_done_sent ? 1 : 0, la_Info.is_tail_halted ? 1 : 0, LSA_AS_ARGS (&la_Info.cut_end_lsa),
		LSA_AS_ARGS (&la_Info.cut_source_eof_lsa)) >= 0 && fflush (fp) == 0 && fsync (fileno (fp)) == 0;
  if (fp != NULL && fclose (fp) != 0)
    {
      is_written = false;
    }

  if (is_written && rename (tmp_path, la_Info.cut_path) == 0)
    {
      la_Info.is_cut_file_dirty = false;
      /* the file is in place: the state in la_Info is the one on it, even if the directory is not synced */
      dir_fd = open (la_Info.log_path, O_RDONLY);
      if (dir_fd < 0 || fsync (dir_fd) != 0)
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "failed to sync the directory of %s: a power failure may lose the cut %lld|%d",
				  la_Info.cut_path, LSA_AS_ARGS (&file_cut_lsa));
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	}
      if (dir_fd >= 0)
	{
	  close (dir_fd);
	}
      return NO_ERROR;
    }

  (void) unlink (tmp_path);
  la_Info.is_cut_file_dirty = true;

  snprintf_dots_truncate (buffer, sizeof (buffer) - 1, "failed to keep the cut %lld|%d of the copied log in %s",
			  LSA_AS_ARGS (&file_cut_lsa), la_Info.cut_path);
  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
  return ER_HA_GENERIC_ERROR;
}

/*
 * la_read_cut_lsa() - read where the applier reported done on the received log of a lost source
 */
static void
la_read_cut_lsa (void)
{
  FILE *fp;
  long long int db_creation;
  long long int pageid;
  int offset;
  long long int epoch_start = 0;
  int epoch_seq = 0;
  int active_seen = 0;
  int done_sent = 0;
  int halted = 0;
  long long int end_pageid = NULL_PAGEID;
  int end_offset = NULL_OFFSET;
  long long int source_eof_pageid = NULL_PAGEID;
  int source_eof_offset = NULL_OFFSET;
  int count;
  char buffer[LINE_MAX];

  LSA_SET_NULL (&la_Info.cut_lsa);
  LSA_SET_NULL (&la_Info.cut_end_lsa);
  LSA_SET_NULL (&la_Info.ended_cut_lsa);
  LSA_SET_NULL (&la_Info.cut_source_eof_lsa);
  la_Info.cut_epoch.start = 0;
  la_Info.cut_epoch.seq = 0;
  la_Info.cut_active_seen = false;
  la_Info.cut_done_sent = false;
  la_Info.is_skipping_tail = false;
  la_Info.is_tail_halted = false;
  la_Info.is_tail_waiting_active = false;

  fp = fopen (la_Info.cut_path, "r");
  if (fp == NULL)
    {
      if (errno != ENOENT)
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "failed to read the cut of the copied log in %s. what the source wrote past it "
				  "is applied when the source comes back", la_Info.cut_path);
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	}
      return;
    }

  count = fscanf (fp, "%lld %lld %d %lld %d %d %d %d %lld %d %lld %d", &db_creation, &pageid, &offset, &epoch_start,
		  &epoch_seq, &active_seen, &done_sent, &halted, &end_pageid, &end_offset, &source_eof_pageid,
		  &source_eof_offset);
  fclose (fp);

  if (count != 12 || db_creation != (long long int) la_Info.act_log.log_hdr->db_creation)
    {
      snprintf_dots_truncate (buffer, sizeof (buffer) - 1, "removed %s (%s@%s): it does not belong to the copied log",
			      la_Info.cut_path, la_slave_db_name, la_peer_host);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
      (void) la_unlink_cut_file ();
      return;
    }

  la_Info.cut_lsa.pageid = pageid;
  la_Info.cut_lsa.offset = offset;
  la_Info.cut_epoch.start = epoch_start;
  la_Info.cut_epoch.seq = epoch_seq;
  la_Info.cut_active_seen = active_seen != 0;
  la_Info.cut_done_sent = done_sent != 0;
  la_Info.is_tail_halted = halted != 0;
  la_Info.cut_end_lsa.pageid = end_pageid;
  la_Info.cut_end_lsa.offset = end_offset;
  la_Info.cut_source_eof_lsa.pageid = source_eof_pageid;
  la_Info.cut_source_eof_lsa.offset = source_eof_offset;
  if (la_Info.is_tail_halted)
    {
      snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
			      "the applier of %s@%s stopped at the log past the cut %lld|%d before it restarted, and "
			      "stops there again: see the error logged then. rebuild the node, or remove %s",
			      la_slave_db_name, la_peer_host, LSA_AS_ARGS (&la_Info.cut_lsa), la_Info.cut_path);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
    }
}

/*
 * la_unlink_cut_file() - remove the file that keeps the cut
 *   return: NO_ERROR if the file is gone, ER_HA_GENERIC_ERROR if it is still there
 */
static int
la_unlink_cut_file (void)
{
  char buffer[LINE_MAX];

  if (unlink (la_Info.cut_path) != 0 && errno != ENOENT)
    {
      snprintf_dots_truncate (buffer, sizeof (buffer) - 1, "failed to remove the cut of the copied log in %s",
			      la_Info.cut_path);
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
      return ER_HA_GENERIC_ERROR;
    }

  /* nothing is left to keep */
  la_Info.is_cut_file_dirty = false;
  return NO_ERROR;
}

/*
 * la_remove_ended_cut_file() - remove the cut file once a restarted applier reads from where its skip ended or later
 *
 * Note: the apply info is stored by its thread as well as by the coordinator, and a store may fail or hold the
 *       position of a task still running: only the position last committed tells where a restart begins. If the file
 *       cannot be removed, cut_end_lsa is kept to try again a second later; a cut left behind would make a restarted
 *       applier skip records again.
 */
static void
la_remove_ended_cut_file (void)
{
  LOG_LSA stored_required_lsa;
  INT64 now;

  if (LSA_ISNULL (&la_Info.cut_end_lsa))
    {
      return;
    }

  pthread_mutex_lock (&la_Apply_info_mutex);
  LSA_COPY (&stored_required_lsa, &la_Info.stored_required_lsa);
  pthread_mutex_unlock (&la_Apply_info_mutex);

  now = hb_monotonic_msecs () / 1000;
  if (LSA_ISNULL (&stored_required_lsa) || stored_required_lsa < la_Info.cut_end_lsa
      || now == la_Info.cut_file_retry_time)
    {
      return;
    }

  la_Info.cut_file_retry_time = now;
  if (la_unlink_cut_file () == NO_ERROR)
    {
      /* a restarted applier read the cut with where its skip ended: left alone, it would start another skip */
      LSA_SET_NULL (&la_Info.cut_end_lsa);
      LSA_SET_NULL (&la_Info.cut_lsa);
      la_Info.is_skipping_tail = false;
    }
}

/*
 * la_end_tail_skip() - end the skip at the record la_Info.final_lsa
 *   reason(in): why, to notify
 *
 * Note: the catalog keeps a required LSA before the cut until it is updated: if the applier restarts before that,
 *       it reads the skipped records again. So the file keeps where the skip ended before the catalog moves, and a
 *       restarted applier skips the same records, and no more (la_skip_tail_record ()). The file goes only when the
 *       catalog keeps a required LSA at or past where the skip ended (la_remove_ended_cut_file ()). It is updated
 *       here, as no transaction may commit for long after the skip (the source may be standby and write no replication log).
 *       A source that is active when the skip ends keeps what it committed in the skipped log, and the local server
 *       does not have it. It may have been active while the local server was, and heartbeat did not tell if the two
 *       nodes did not hear each other meanwhile. An error asks to rebuild this node. It is not told if the copied
 *       log header has another state when the skip ends: the source becomes active only later, or is dead again.
 */
static void
la_end_tail_skip (const char *reason)
{
  char buffer[LINE_MAX];
  int error;

  snprintf_dots_truncate (buffer, sizeof (buffer) - 1, "the skip of the log past the cut %lld|%d ended (%s@%s): %s",
			  LSA_AS_ARGS (&la_Info.cut_lsa), la_slave_db_name, la_peer_host, reason);
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

  /* told once: a restarted applier that skips the same records again has where the skip ended */
  if (LSA_ISNULL (&la_Info.cut_end_lsa)
      && (la_Info.act_log.log_hdr->ha_server_state == HA_SERVER_STATE_ACTIVE
	  || la_Info.act_log.log_hdr->ha_server_state == HA_SERVER_STATE_TO_BE_ACTIVE
	  || la_Info.act_log.log_hdr->ha_server_state == HA_SERVER_STATE_TO_BE_STANDBY))
    {
      snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
			      "the source (%s@%s) is %s, and its log between the cut %lld|%d and %lld|%d was skipped "
			      "(epoch %lld.%d): this node does not have what the source committed there, if anything. "
			      "rebuild this node, or one of the two if this node is active too", la_slave_db_name,
			      la_peer_host,
			      css_ha_server_state_string ((HA_SERVER_STATE) la_Info.act_log.log_hdr->ha_server_state),
			      LSA_AS_ARGS (&la_Info.cut_lsa),
			      LSA_AS_ARGS (&la_Info.final_lsa), (long long int) la_Info.cut_epoch.start,
			      la_Info.cut_epoch.seq);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
    }

  LSA_COPY (&la_Info.cut_end_lsa, &la_Info.final_lsa);
  LSA_COPY (&la_Info.ended_cut_lsa, &la_Info.cut_lsa);
  /* on a failure, the skip of a restarted applier ends where it finds the source restarted or standby again */
  (void) la_save_cut_file ();

  LSA_SET_NULL (&la_Info.cut_lsa);
  la_Info.is_skipping_tail = false;

  /* on a failure, a later commit removes the file. the server or the disk failing stops the applier, as at the
   * other commits of the loop */
  error = la_log_commit (false);
  if (ER_IS_SERVER_DOWN_ERROR (error) || LA_IS_FLUSH_ERROR (error))
    {
      la_applier_need_shutdown = true;
    }
}

/*
 * la_halt_tail() - stop at the record past the cut, and keep that the applier stopped there
 *   return: LA_TAIL_HALT
 *   message(in): why, as an error
 *
 * Note: the file keeps it, so that a restarted applier stops again whatever cub_master says then (it forgets the
 *       promotions when it restarts). The operator removes the file, or rebuilds the node.
 */
static LA_TAIL_ACTION
la_halt_tail (const char *message)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, message);
  la_Info.is_tail_halted = true;
  la_Info.is_skipping_tail = false;
  (void) la_save_cut_file ();

  return LA_TAIL_HALT;
}

/*
 * la_is_epoch_split_brain() - check whether another node was heard as master in a promotion of the local node
 *   return: true if the verdict of this loop says another node was heard as master in the promotion (in progress
 *           or ended): the source itself, or another node that served writes the source may have applied
 *   epoch(in): the promotion
 */
static bool
la_is_epoch_split_brain (const HB_EPOCH * epoch)
{
  const HB_HA_VERDICT *verdict = &la_Info.verdict;
  int i;

  if (epoch->start == 0 && epoch->seq == 0)
    {
      return false;
    }

  if ((verdict->flags & HB_VERDICT_VALID_PROMOTION) && verdict->epoch.start == epoch->start
      && verdict->epoch.seq == epoch->seq)
    {
      return (verdict->flags & HB_VERDICT_OTHER_MASTER_HEARD) != 0;
    }

  for (i = 0; i < verdict->num_ended && i < HB_VERDICT_MAX_ENDED; i++)
    {
      if (verdict->ended[i].epoch.start == epoch->start && verdict->ended[i].epoch.seq == epoch->seq)
	{
	  return (verdict->ended[i].flags & HB_VERDICT_OTHER_MASTER_HEARD) != 0;
	}
    }

  return false;
}

/*
 * la_start_tail_skip() - start skipping at the record la_Info.final_lsa, and drop the transactions unfinished there
 *   return: true if started, false if the workers still apply what was committed before the cut: try again later
 *
 * Note: a worker uses the slot of the transaction it applies, so the slots are cleared once all of them are retired.
 *       The labels of the dropped transactions go too: the source may use their ids again after it restarts.
 */
static bool
la_start_tail_skip (void)
{
  if (!la_coordinator_drain_complete ())
    {
      return false;
    }

  la_clear_all_repl_lists ();
  la_wset_label_reset ();
  la_Info.is_skipping_tail = true;

  return true;
}

/*
 * la_skip_tail_record() - check whether a record is one the lost source wrote past the cut
 *   return: whether to apply the record, skip it, read it again later, or stop at it
 *   lrec(in): the record at la_Info.final_lsa
 *   pg_ptr(in): the page it starts in
 *
 * Note: the applier reported done at the cut and the local server may have failed over from there. When the
 *       source comes back, its copied log receives what it wrote past the cut before it was lost: those
 *       transactions are not on the local server if it went on without them. At the first record past the cut,
 *       in this order:
 *       - another node was heard as master in the promotion of the cut (the verdict of this loop): two nodes have
 *         been active. Neither applying nor skipping makes them alike: stop, a node has to be rebuilt.
 *       - the local server has been seen active since the cut (the cut file keeps it): skip.
 *       - no fresh verdict: read it again later.
 *       - the promotion of the cut is in progress (the local node is master by it): read it again later, until the
 *         local server is seen active (it becomes active without telling cub_master, and la_check_lost_source ()
 *         asks it once a second): a skip is not undone if the promotion ends before. done is taken as reported
 *         even if reporting it failed, as it may still have reached the server.
 *       - otherwise (the promotion ended): stop. The local server may have been active for a moment
 *         between two checks of it, and then its writes and the source's tail both exist.
 *       A stop is kept in the cut file: a restarted applier stops again.
 *       The records are skipped up to where the source stops being the active it was: the record of its crash
 *       recovery when it restarts, or the record of its state when it becomes standby or maintenance. An active
 *       server writes the record of its state every second (log_check_ha_delay_info_execute), so a state of active
 *       does not end the skip. Nor does a state of to-be-active: the source may have written it before it was
 *       lost, in the promotion whose log was not received.
 *       Nor does a restart or a standby record before the eof the source had told at the cut: the source wrote it
 *       before it was lost (heartbeat restarts a server that died in the same node), and it was active again and
 *       committed after it. A restart the source had not told yet when it was lost is not told from the one after.
 *       The end of the log of a source that is standby and has sent all it wrote ends the skip too: what it writes
 *       next is new. A source that was standby at the cut ends it so, and one that crashed before the eof it had
 *       told was on its disk, whose restart record is before that eof.
 *       Past the end of the skip, it is a source again. The transactions unfinished at the cut never
 *       commit on the local server either. While skipping, a split-brain seen later stops the skip, and so does
 *       the end of the log of a source that is active and has sent all it wrote (synchronized): it may never have
 *       stopped being active past the cut, which heartbeat did not tell if the local node was not master any more
 *       when the two nodes heard each other again.
 *       A restarted applier that finds where the skip ended in the file skips the same records again.
 */
static LA_TAIL_ACTION
la_skip_tail_record (const LOG_RECORD_HEADER * lrec, LOG_PAGE * pg_ptr)
{
  LOG_REC_HA_SERVER_STATE *ha_server_state;
  char buffer[LINE_MAX];
  bool is_epoch_in_progress;

  /* the skip reached the end of the log of a source that is active and has sent all it wrote: it wrote past the
   * cut without restarting or becoming standby, so it may have been active while the local server was. nothing more
   * ends the skip: stop instead of skipping its writes for good */
  if (lrec->type == LOG_END_OF_LOG && la_Info.is_skipping_tail && !LSA_ISNULL (&la_Info.cut_lsa)
      && LSA_ISNULL (&la_Info.cut_end_lsa) && !la_Info.is_tail_halted)
    {
      const LOG_HEADER *log_hdr = la_Info.act_log.log_hdr;
      const LOG_LSA eof_lsa = log_hdr->eof_lsa;

      if (log_hdr->ha_server_state == HA_SERVER_STATE_ACTIVE
	  && log_hdr->ha_file_status == LOG_HA_FILESTAT_SYNCHRONIZED && LSA_EQ (&la_Info.final_lsa, &eof_lsa))
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "the source (%s@%s) is active and sent all its log, but it did not restart nor become "
				  "standby past the cut %lld|%d (epoch %lld.%d): it may have been active while the "
				  "local server was. the log from %lld|%d is neither applied nor skipped: rebuild one of the "
				  "nodes", la_slave_db_name, la_peer_host, LSA_AS_ARGS (&la_Info.cut_lsa),
				  (long long int) la_Info.cut_epoch.start, la_Info.cut_epoch.seq,
				  LSA_AS_ARGS (&la_Info.final_lsa));
	  return la_halt_tail (buffer);
	}

      /* the source is standby now, not only in a record: all it wrote while it was active is skipped. a split-brain
       * stops at the next record instead, so the verdict must be there to tell */
      if (log_hdr->ha_server_state == HA_SERVER_STATE_STANDBY
	  && log_hdr->ha_file_status == LOG_HA_FILESTAT_SYNCHRONIZED && LSA_EQ (&la_Info.final_lsa, &eof_lsa)
	  && la_Info.is_verdict_fresh && !la_is_epoch_split_brain (&la_Info.cut_epoch))
	{
	  snprintf (buffer, sizeof (buffer),
		    "skipped up to %lld|%d, the end of the log of the source, which is standby",
		    LSA_AS_ARGS (&la_Info.final_lsa));
	  la_end_tail_skip (buffer);
	  return LA_TAIL_APPLY;
	}
    }

  /* the end of the log, and a record that ends an archive (no forw_lsa) or is broken, go on to
   * la_log_record_process (): it moves to the next page or reports the record */
  if (LSA_ISNULL (&la_Info.cut_lsa) || lrec->type == LOG_END_OF_LOG || lrec->forw_lsa.pageid == -1
      || lrec->type <= LOG_SMALLER_LOGREC_TYPE || lrec->type >= LOG_LARGER_LOGREC_TYPE)
    {
      return LA_TAIL_APPLY;
    }

  if (la_Info.final_lsa < la_Info.cut_lsa)
    {
      return LA_TAIL_APPLY;
    }

  if (la_Info.is_tail_halted)
    {
      return LA_TAIL_HALT;
    }

  /* a restarted applier: the skip ended before it restarted */
  if (!LSA_ISNULL (&la_Info.cut_end_lsa))
    {
      if (!la_Info.is_skipping_tail && !la_start_tail_skip ())
	{
	  return LA_TAIL_RETRY;
	}

      if (la_Info.final_lsa < la_Info.cut_end_lsa)
	{
	  return LA_TAIL_SKIP;
	}

      snprintf (buffer, sizeof (buffer), "skipped up to %lld|%d again, where the skip ended before the restart",
		LSA_AS_ARGS (&la_Info.final_lsa));
      la_end_tail_skip (buffer);
      return LA_TAIL_APPLY;
    }

  if (la_is_epoch_split_brain (&la_Info.cut_epoch))
    {
      snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
			      "split-brain observed in epoch %lld.%d: a node was heard as master after the local node "
			      "took over from the source (%s@%s) at the cut %lld|%d. two nodes have been active. the log "
			      "past the cut is neither applied nor skipped from %lld|%d: rebuild one of the nodes",
			      (long long int) la_Info.cut_epoch.start, la_Info.cut_epoch.seq, la_slave_db_name,
			      la_peer_host, LSA_AS_ARGS (&la_Info.cut_lsa), LSA_AS_ARGS (&la_Info.final_lsa));
      return la_halt_tail (buffer);
    }

  if (!la_Info.is_skipping_tail)
    {
      if (!la_Info.cut_active_seen)
	{
	  if (!la_Info.is_verdict_fresh)
	    {
	      er_log_debug (ARG_FILE_LINE, "no HA verdict at the first record past the cut %lld|%d. read it again",
			    LSA_AS_ARGS (&la_Info.cut_lsa));
	      return LA_TAIL_RETRY;
	    }

	  is_epoch_in_progress = (la_Info.verdict.flags & HB_VERDICT_VALID_PROMOTION)
	    && la_Info.verdict.epoch.start == la_Info.cut_epoch.start
	    && la_Info.verdict.epoch.seq == la_Info.cut_epoch.seq;

	  if (!la_Info.cut_active_seen && is_epoch_in_progress)
	    {
	      /* done reached the local server, which may become active any time: wait to see it active before
	       * skipping. if the promotion ends first, the records are neither applied nor skipped (below) */
	      if (!la_Info.is_tail_waiting_active)
		{
		  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
					  "the source (%s@%s) came back with the log it wrote past %lld|%d while the local "
					  "server is still to-be-active (epoch %lld.%d). wait until it is active, then "
					  "skip the log", la_slave_db_name, la_peer_host,
					  LSA_AS_ARGS (&la_Info.cut_lsa), (long long int) la_Info.cut_epoch.start,
					  la_Info.cut_epoch.seq);
		  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
		  la_Info.is_tail_waiting_active = true;
		}
	      return LA_TAIL_RETRY;
	    }

	  if (!la_Info.cut_active_seen && !is_epoch_in_progress)
	    {
	      snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				      "cannot tell whether the local server served writes after the cut %lld|%d of the "
				      "source (%s@%s): the promotion of epoch %lld.%d ended before the local server was "
				      "seen active. the log past the cut is neither applied nor skipped: verify the data, "
				      "then rebuild this node or remove %s", LSA_AS_ARGS (&la_Info.cut_lsa),
				      la_slave_db_name, la_peer_host, (long long int) la_Info.cut_epoch.start,
				      la_Info.cut_epoch.seq, la_Info.cut_path);
	      return la_halt_tail (buffer);
	    }
	}

      if (!la_start_tail_skip ())
	{
	  return LA_TAIL_RETRY;
	}

      snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
			      "the source (%s@%s) came back with the log it wrote past %lld|%d after the local server "
			      "failed over from there (epoch %lld.%d). skip it up to where the source restarts or becomes "
			      "standby", la_slave_db_name, la_peer_host, LSA_AS_ARGS (&la_Info.cut_lsa),
			      (long long int) la_Info.cut_epoch.start, la_Info.cut_epoch.seq);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
    }

  /* the source wrote it before it was lost: a restart or a standby state here is not the one after the cut */
  if (la_Info.final_lsa < la_Info.cut_source_eof_lsa)
    {
      return LA_TAIL_SKIP;
    }

  if (lrec->type == LOG_DUMMY_CRASH_RECOVERY)
    {
      snprintf (buffer, sizeof (buffer), "skipped up to %lld|%d where the source restarted",
		LSA_AS_ARGS (&la_Info.final_lsa));
      la_end_tail_skip (buffer);
      return LA_TAIL_APPLY;
    }

  if (lrec->type == LOG_DUMMY_HA_SERVER_STATE)
    {
      ha_server_state = la_get_ha_server_state (pg_ptr, &la_Info.final_lsa);
      if (ha_server_state != NULL
	  && (ha_server_state->state == HA_SERVER_STATE_STANDBY
	      || ha_server_state->state == HA_SERVER_STATE_MAINTENANCE))
	{
	  snprintf (buffer, sizeof (buffer), "skipped up to %lld|%d where the source became %s",
		    LSA_AS_ARGS (&la_Info.final_lsa),
		    css_ha_server_state_string ((HA_SERVER_STATE) ha_server_state->state));
	  la_end_tail_skip (buffer);
	  return LA_TAIL_APPLY;
	}
    }

  return LA_TAIL_SKIP;
}

/*
 * la_report_cut_done_again() - report done at the kept cut to a local server that does not hold it
 *   return: NO_ERROR or error code
 *
 * Note: the applier or the local server may have stopped after the cut was kept and before the local server became
 *       active. If the source came back meanwhile, the records past the cut wait for the local server to be active
 *       (la_skip_tail_record ()), and the applier does not reach a record end to report done at. The local server
 *       would wait for that done.
 *       As at the first done of the cut, the verdict must be fresh and the local server still to-be-active, asked
 *       right before. If the copied log tells the source is active, done is not reported: the local server waits.
 */
static int
la_report_cut_done_again (void)
{
  int error;
  char buffer[LINE_MAX];

  if (la_Info.apply_state == HA_LOG_APPLIER_STATE_DONE || !la_is_cut_active_pending ()
      || !la_Info.is_verdict_fresh || !la_Info.is_source_lost
      || !la_is_done_state (la_Info.act_log.log_hdr->ha_server_state)
      || la_Info.local_server_state != HA_SERVER_STATE_TO_BE_ACTIVE)
    {
      return NO_ERROR;
    }

  /* what was committed before the cut is applied first */
  la_task_queue_request_commit ();
  error = la_coordinator_collect_and_retire ();
  if (error != NO_ERROR || !la_coordinator_drain_complete ())
    {
      return error;
    }
  error = la_log_commit (true);
  if (error != NO_ERROR)
    {
      return error;
    }

  la_ask_local_server_state ();
  if (la_Info.local_server_state != HA_SERVER_STATE_TO_BE_ACTIVE)
    {
      return NO_ERROR;
    }

  error = boot_notify_ha_log_applier_state (HA_LOG_APPLIER_STATE_DONE);
  if (error != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_FAILED_TO_CHANGE_STATE, 2,
	      css_ha_applier_state_string ((HA_LOG_APPLIER_STATE) la_Info.apply_state),
	      css_ha_applier_state_string (HA_LOG_APPLIER_STATE_DONE));
      return error;
    }

  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
			  "reported done again at the cut %lld|%d of the source (%s@%s): the local server is "
			  "to-be-active without it", LSA_AS_ARGS (&la_Info.cut_lsa), la_slave_db_name, la_peer_host);
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

  la_Info.apply_state = HA_LOG_APPLIER_STATE_DONE;
  la_Info.done_source_state = HA_SERVER_STATE_DEAD;
  la_Info.is_done_at_cut = true;
  /* the log copied past the cut makes this done stale, as it does the one reported before that log came */
  la_Info.done_append_pageid = la_Info.cut_lsa.pageid;
  LSA_COPY (&la_Info.done_eof_lsa, &la_Info.cut_lsa);

  return NO_ERROR;
}

/*
 * la_needs_recovering() - check whether the done the slave server holds for this applier is stale
 *   return: true if the source is active or to-be-standby, or log was copied after a done on a dead source
 *   log_hdr(in): a copy of the copied log header, taken under the cache mutex
 *
 * Note: a done on a standby or maintenance source is left alone when its log grows, or the state would go back
 *       and forth. A done at a cut is short of the source's eof from the start, so it is stale only when the copied
 *       log has grown since. While the promotion of the cut may still end in active by that done, it is kept, here
 *       and in la_change_state ().
 */
static bool
la_needs_recovering (const LOG_HEADER * log_hdr)
{
  if (la_Info.done_source_state == HA_SERVER_STATE_NA)
    {
      return false;
    }

  if (la_Info.is_done_at_cut && la_is_cut_active_pending ())
    {
      return false;
    }

  if (log_hdr->ha_server_state == HA_SERVER_STATE_ACTIVE || log_hdr->ha_server_state == HA_SERVER_STATE_TO_BE_STANDBY)
    {
      return true;
    }

  if (la_Info.is_done_at_cut)
    {
      return log_hdr->append_lsa.load ().pageid > la_Info.done_append_pageid
	|| la_Info.done_eof_lsa < log_hdr->eof_lsa.load ();
    }

  return la_Info.done_source_state == HA_SERVER_STATE_DEAD && la_Info.final_lsa < log_hdr->eof_lsa;
}

/*
 * la_notify_recovering() - take back the done the slave server holds, before the applier applies again
 *   return: NO_ERROR or the error of the notification
 *   log_hdr(in): the header copy la_needs_recovering judged
 *
 * Note: when the local server is already active, a promotion may have passed on the done, so this is logged if the
 *       done came from a dead source and the source is now active, to-be-standby or still dead. It is a hint, not
 *       proof: it also shows after a normal promotion when the old source restarts, some of its log is copied, and
 *       it dies again before this applier sees it as a standby. A source back as a standby or in maintenance is
 *       taken as a failback or a restart and not logged, so a switchover that ends before the take-back is missed.
 *       The server state is read after the notification, so a promotion that starts later waits instead.
 */
static int
la_notify_recovering (const LOG_HEADER * log_hdr)
{
  int error;
  char buffer[1024];
  int done_source_state = la_Info.done_source_state;
  int source_state = log_hdr->ha_server_state;

  error = boot_notify_ha_log_applier_state (HA_LOG_APPLIER_STATE_RECOVERING);
  if (error != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_FAILED_TO_CHANGE_STATE, 2,
	      css_ha_applier_state_string (HA_LOG_APPLIER_STATE_DONE),
	      css_ha_applier_state_string (HA_LOG_APPLIER_STATE_RECOVERING));
      return error;
    }

  snprintf (buffer, sizeof (buffer), "change log apply state from '%s' to '%s'. last committed LSA: %lld|%d",
	    css_ha_applier_state_string (HA_LOG_APPLIER_STATE_DONE),
	    css_ha_applier_state_string (HA_LOG_APPLIER_STATE_RECOVERING),
	    (long long int) la_Info.committed_lsa.pageid, (int) la_Info.committed_lsa.offset);
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

  la_Info.apply_state = HA_LOG_APPLIER_STATE_RECOVERING;
  la_Info.done_source_state = HA_SERVER_STATE_NA;
  /* la_change_state must judge again at the record end, or a source that is dead again there gets no done */
  la_Info.last_is_end_of_record = false;

  /* the log past a kept cut is not applied: the promotion did not have to wait for it */
  if (done_source_state == HA_SERVER_STATE_DEAD && LSA_ISNULL (&la_Info.cut_lsa)
      && (source_state == HA_SERVER_STATE_ACTIVE || source_state == HA_SERVER_STATE_TO_BE_STANDBY
	  || source_state == HA_SERVER_STATE_DEAD) && css_ha_server_state () == HA_SERVER_STATE_ACTIVE)
    {
      snprintf (buffer, sizeof (buffer), "%s is active and this applier takes back the done it reported when %s was "
		"dead: a promotion may not have waited for the log copied since (applied up to %lld|%d, copied up to "
		"%lld|%d)", la_slave_db_name, la_peer_host, (long long int) la_Info.final_lsa.pageid,
		(int) la_Info.final_lsa.offset, (long long int) log_hdr->eof_lsa.load ().pageid,
		(int) log_hdr->eof_lsa.load ().offset);
      /* not ER_WARNING_SEVERITY: a warning is not logged unless error_log_warning is set */
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
    }

  return NO_ERROR;
}

static int
la_change_state (void)
{
  int error = NO_ERROR;
  int new_state = HA_LOG_APPLIER_STATE_NA;
  bool is_cut = false;
  char buffer[1024];

  if (!la_Info.done_deferred
      && la_Info.last_server_state == la_Info.act_log.log_hdr->ha_server_state
      && la_Info.last_file_state == la_Info.act_log.log_hdr->ha_file_status
      && la_Info.last_is_end_of_record == la_Info.is_end_of_record
      && la_Info.last_is_failing_over == la_Info.is_failing_over && !la_Info.is_state_recheck_needed)
    {
      /* there are no need to change */
      return NO_ERROR;
    }

  if (la_Info.last_server_state != la_Info.act_log.log_hdr->ha_server_state)
    {
      sprintf (buffer, "change the state of HA server (%s@%s) from '%s' to '%s'", la_slave_db_name, la_peer_host,
	       css_ha_server_state_string ((HA_SERVER_STATE) la_Info.last_server_state),
	       css_ha_server_state_string ((HA_SERVER_STATE) la_Info.act_log.log_hdr->ha_server_state));
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
    }

  la_Info.last_server_state = la_Info.act_log.log_hdr->ha_server_state;
  la_Info.last_file_state = la_Info.act_log.log_hdr->ha_file_status;
  la_Info.last_is_end_of_record = la_Info.is_end_of_record;
  la_Info.last_is_failing_over = la_Info.is_failing_over;
  la_Info.is_state_recheck_needed = false;

  /* a deferred DONE is decided again below; any other outcome drops it */
  la_Info.done_deferred = false;

  /* check log file status. while heartbeat fails over from a dead source, no more log arrives, so the record end in
   * the received pages is the end also when the header is not synchronized (la_is_received_log_end ()) */
  if (la_Info.is_end_of_record == true
      && (la_Info.act_log.log_hdr->ha_file_status == LOG_HA_FILESTAT_SYNCHRONIZED
	  || la_is_received_log_end (la_Info.act_log.log_hdr)))
    {
      /* check server's state with log header */
      if (la_Info.act_log.log_hdr->ha_server_state == HA_SERVER_STATE_ACTIVE
	  || la_Info.act_log.log_hdr->ha_server_state == HA_SERVER_STATE_TO_BE_STANDBY
	  || la_Info.act_log.log_hdr->ha_server_state == HA_SERVER_STATE_TO_BE_ACTIVE)
	{
	  /* the master left the done state: a hold on DONE, if any, is over */
	  la_Info.done_deferred_since = 0;

	  /* a done at a cut stays, as below */
	  if (la_Info.apply_state != HA_LOG_APPLIER_STATE_WORKING
	      && !(la_Info.apply_state == HA_LOG_APPLIER_STATE_DONE && la_Info.is_done_at_cut
		   && la_is_cut_active_pending ()))
	    {
	      /* notify to slave db */
	      new_state = HA_LOG_APPLIER_STATE_WORKING;
	    }
	}
      else if (la_is_done_state (la_Info.act_log.log_hdr->ha_server_state))
	{
	  if (la_Info.apply_state != HA_LOG_APPLIER_STATE_DONE)
	    {
	      /* Workers may still be applying: hold DONE and raise done_deferred so the early return above lets
	       * the next pass come back here and decide again. */
	      if (!la_coordinator_drain_complete ())
		{
		  /* A promotion that stalls starts here, so leave the reason in the error log once per hold. A hold
		   * lasts until DONE is reported or the master leaves the done state, even if a pass in between
		   * ends it for a moment (more log arrived), so the line is not repeated. */
		  if (la_Info.done_deferred_since == 0)
		    {
		      la_Info.done_deferred_since = time (NULL);
		      snprintf (buffer, sizeof (buffer),
				"applylogdb holds DONE: workers are still applying (pending=%d dispatch=%d order=%d "
				"final=%lld|%d committed=%lld|%d)", (int) !la_pending_is_empty (),
				la_inflight_get_count (), la_gate_order_get_count (),
				(long long) la_Info.final_lsa.pageid, (int) la_Info.final_lsa.offset,
				(long long) la_Info.committed_lsa.pageid, (int) la_Info.committed_lsa.offset);
		      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
		    }
		  la_Info.done_deferred = true;
		}
	      else
		{
		  /* drain_complete is the contract DONE relies on: nothing parked, dispatched, or still on the ring */
		  assert (la_pending_is_empty () && la_inflight_get_count () == 0 && la_gate_order_get_count () == 0);

		  if (la_Info.done_deferred_since != 0)
		    {
		      snprintf (buffer, sizeof (buffer), "applylogdb reports DONE after holding it for %ld seconds",
				(long) (time (NULL) - la_Info.done_deferred_since));
		      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
		      la_Info.done_deferred_since = 0;
		    }

		  /* notify to slave db */
		  new_state = HA_LOG_APPLIER_STATE_DONE;

		  /* clear all repl_lists */
		  if (la_Info.act_log.log_hdr->ha_server_state != HA_SERVER_STATE_DEAD)
		    {
		      la_clear_all_repl_lists ();
		    }
		}
	    }
	}
      else
	{
	  er_log_debug (ARG_FILE_LINE, "BUG. Unknown LOG_HA_SRVSTAT (%x)", la_Info.act_log.log_hdr->ha_server_state);
	  return ER_FAILED;
	}

    }
  else
    {
      switch (la_Info.act_log.log_hdr->ha_server_state)
	{
	case HA_SERVER_STATE_ACTIVE:
	case HA_SERVER_STATE_TO_BE_STANDBY:
	  /* a done at a cut stays while the local server may become active by it: the first record past the cut waits
	   * for that (la_skip_tail_record ()), and the server would wait for another done */
	  if (la_Info.apply_state != HA_LOG_APPLIER_STATE_WORKING
	      && la_Info.apply_state != HA_LOG_APPLIER_STATE_RECOVERING
	      && !(la_Info.apply_state == HA_LOG_APPLIER_STATE_DONE && la_Info.is_done_at_cut
		   && la_is_cut_active_pending ()))
	    {
	      new_state = HA_LOG_APPLIER_STATE_RECOVERING;
	    }
	  break;
	case HA_SERVER_STATE_TO_BE_ACTIVE:
	case HA_SERVER_STATE_STANDBY:
	case HA_SERVER_STATE_DEAD:
	case HA_SERVER_STATE_MAINTENANCE:
	  if (la_Info.apply_state != HA_LOG_APPLIER_STATE_DONE
	      && la_Info.apply_state != HA_LOG_APPLIER_STATE_RECOVERING)
	    {
	      new_state = HA_LOG_APPLIER_STATE_RECOVERING;
	    }
	  break;
	default:
	  er_log_debug (ARG_FILE_LINE, "BUG. Unknown LOG_HA_SRVSTAT (%x)", la_Info.act_log.log_hdr->ha_server_state);
	  return ER_FAILED;
	  break;
	}
    }

  if (new_state != HA_LOG_APPLIER_STATE_NA)
    {
      if (la_Info.apply_state == new_state)
	{
	  return NO_ERROR;
	}

      /* a cut that failed is tried again once a second, not at every loop */
      is_cut = new_state == HA_LOG_APPLIER_STATE_DONE && la_is_received_log_end (la_Info.act_log.log_hdr);
      if (is_cut && la_Info.cut_failed_time != 0 && hb_monotonic_msecs () / 1000 - la_Info.cut_failed_time < 1)
	{
	  la_Info.is_state_recheck_needed = true;
	  return NO_ERROR;
	}

      /* force commit when state is changing; the serial applier committed the rows it applied here, and the
       * workers hold them in their open transactions, so they are asked to commit as well */
      la_task_queue_request_commit ();
      error = la_log_commit (true);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* the source wrote records past final_lsa that were not received. if it comes back, they arrive in the
       * copied log, but the local server may fail over from there as soon as it is told: they must not be applied */
      if (is_cut)
	{
	  /* the server keeps done until this applier tells otherwise: report it only to a server that is still
	   * to-be-active, not to one heartbeat has made standby since it was last asked */
	  la_ask_local_server_state ();

	  /* the cut is not kept: done is not reported, as a restarted applier would apply the source's tail */
	  if (la_Info.local_server_state != HA_SERVER_STATE_TO_BE_ACTIVE
	      || la_write_cut_lsa (&la_Info.final_lsa) != NO_ERROR)
	    {
	      /* the next loop decides again */
	      la_Info.is_state_recheck_needed = true;
	      la_Info.cut_failed_time = hb_monotonic_msecs () / 1000;
	      return NO_ERROR;
	    }
	  la_Info.cut_failed_time = 0;
	}

      error = boot_notify_ha_log_applier_state ((HA_LOG_APPLIER_STATE) new_state);

      if (error == NO_ERROR)
	{
	  snprintf (buffer, sizeof (buffer), "change log apply state from '%s' to '%s'. last committed LSA: %lld|%d",
		    css_ha_applier_state_string ((HA_LOG_APPLIER_STATE) la_Info.apply_state),
		    css_ha_applier_state_string ((HA_LOG_APPLIER_STATE) new_state),
		    (long long int) la_Info.committed_lsa.pageid, (int) la_Info.committed_lsa.offset);
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

	  if (is_cut)
	    {
	      const LOG_LSA append_lsa = la_Info.act_log.log_hdr->append_lsa;
	      const LOG_LSA eof_lsa = la_Info.act_log.log_hdr->eof_lsa;

	      snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				      "the heartbeat of this node declared the source node (%s@%s) lost in epoch %lld.%d "
				      "(the old master %s, %s) before the copied log was synchronized. "
				      "applied the records before %lld|%d, received up to page %lld, "
				      "the log from there to the source's eof %lld|%d was not received",
				      la_slave_db_name, la_peer_host, (long long int) la_Info.cut_epoch.start,
				      la_Info.cut_epoch.seq,
				      la_Info.verdict.old_master[0] != '\0' ? la_Info.verdict.old_master : "none",
				      hb_departure_string (la_Info.verdict.departure), LSA_AS_ARGS (&la_Info.final_lsa),
				      (long long int) append_lsa.pageid, LSA_AS_ARGS (&eof_lsa));
	      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	    }

	  la_Info.apply_state = new_state;
	  la_Info.done_source_state =
	    (new_state == HA_LOG_APPLIER_STATE_DONE) ? la_Info.act_log.log_hdr->ha_server_state : HA_SERVER_STATE_NA;
	  la_Info.is_done_at_cut = is_cut;
	  la_Info.done_append_pageid = la_Info.act_log.log_hdr->append_lsa.load ().pageid;
	  la_Info.done_eof_lsa = la_Info.act_log.log_hdr->eof_lsa.load ();
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_FAILED_TO_CHANGE_STATE, 2,
		  css_ha_applier_state_string ((HA_LOG_APPLIER_STATE) la_Info.apply_state),
		  css_ha_applier_state_string ((HA_LOG_APPLIER_STATE) new_state));
	}
    }

  return error;
}

/*
 * la_log_commit_prepare() - bring the positions the apply info shows besides the applied one up to date
 *   update_commit_time(in): also set log_commit_time to now
 */
static void
la_log_commit_prepare (bool update_commit_time)
{
  (void) la_find_required_lsa (&la_Info.required_lsa);

  la_Info.append_lsa = la_Info.act_log.log_hdr->append_lsa;
  la_Info.eof_lsa = la_Info.act_log.log_hdr->eof_lsa;

  if (update_commit_time)
    {
      la_Info.log_commit_time = time (0);
    }
}

/*
 * la_log_commit() - store the apply info now, on the coordinator
 *   return: NO_ERROR or error code
 *   update_commit_time(in): also set log_commit_time to now
 */
static int
la_log_commit (bool update_commit_time)
{
  la_log_commit_prepare (update_commit_time);

  return la_coordinator_commit_apply_info (false);
}

/*
 * la_coordinator_wait_caught_up() - wait a moment for the copied log to grow, the coordinator having read all of it
 *   return: none
 *
 * Note:
 *   The workers commit what they hold as soon as their queues are empty (la_task_queue_set_caught_up). Otherwise a
 *   worker keeps its last tasks in an open transaction to the end of its commit interval, and the slave shows them
 *   only then. Asking here once the queues were seen empty came up to one wait late: a worker reports its tasks only
 *   after it commits, so nothing woke the wait while it held them. While tasks are still queued nothing is asked: a
 *   worker honours a request after the task it is applying, so a worker that applies a chain would commit every few
 *   tasks.
 *
 *   The workers are told only once no task has been handed out for LA_CAUGHT_UP_SETTLE_MSECS
 *   (la_coordinator_last_queued_ns). While the master keeps writing, the coordinator, which only hands transactions
 *   out, reaches the end of the copied log after nearly every one of them, and each worker emptied its queue and
 *   committed that often: with more than one worker the slave committed a few times as often as the serial applier,
 *   which applies what came meanwhile in one transaction, and a master in sync mode waited for the log flushes. The
 *   workers then commit at their interval while transactions keep coming. The growth of the log is not watched: the
 *   master keeps writing records that give no task (vacuum and the like) after its last transaction, and waiting for
 *   them to stop kept the last transactions on the slave to the end of the commit interval.
 */
static void
la_coordinator_wait_caught_up (void)
{
  UINT64 now_ns = la_monotonic_now_ns ();
  UINT64 last_queued_ns = la_coordinator_last_queued_ns ();
  UINT64 settle_ns = (UINT64) LA_CAUGHT_UP_SETTLE_MSECS * 1000000ULL;
  UINT64 idle_ns = (now_ns > last_queued_ns) ? now_ns - last_queued_ns : 0;
  int wait_msec = 100;

  if (last_queued_ns == 0 || idle_ns >= settle_ns)
    {
      la_task_queue_set_caught_up (true);
    }
  else
    {
      /* come back when no task would have been handed out for long enough */
      wait_msec = (int) ((settle_ns - idle_ns + 999999ULL) / 1000000ULL);
    }

  /* a finished task wakes the wait at once, and parked tasks behind it are released */
  (void) la_result_queue_wait_for_result (wait_msec);
}

/*
 * la_log_commit_in_background() - have the apply info thread store the apply info at its next interval
 *   return: NO_ERROR, or the server error the thread met
 *   update_commit_time(in): also set log_commit_time to now
 *
 * Note: without the thread, the main loop stores it at that interval (la_coordinator_store_requested_apply_info).
 */
static int
la_log_commit_in_background (bool update_commit_time)
{
  la_log_commit_prepare (update_commit_time);

  return la_coordinator_store_progress (NULL);
}

/*
 * la_get_mem_size () - get mem size with own pid
 */
static unsigned long
la_get_mem_size (void)
{
  unsigned long vsize = 0;
#if defined(LINUX)
  FILE *fp;

  fp = fopen ("/proc/self/statm", "r");
  if (fp != NULL)
    {
      fscanf (fp, "%lu", &vsize);
      /* page to Kbyte */
      vsize *= (sysconf (_SC_PAGESIZE) / ONE_K);
      fclose (fp);
    }
#elif defined(AIX)
  struct procentry64 entry;
  pid_t pid = getpid ();

  if (getprocs64 (&entry, sizeof (entry), NULL, 0, &pid, 1))
    {
      vsize = (unsigned long) entry.pi_dvm * (sysconf (_SC_PAGESIZE) / ONE_K);
    }
#else
#error
#endif
  return vsize;
}

static int
la_check_mem_size (void)
{
  int error = NO_ERROR;
  unsigned long vsize;
  unsigned long max_vsize;
  int diff_sec;
  time_t now;

  now = time (NULL);
  diff_sec = now - la_Info.start_time;
  if (diff_sec >= 0 && diff_sec <= HB_START_WAITING_TIME_IN_SECS)
    {
      return NO_ERROR;
    }

  vsize = la_get_mem_size ();

  /* The baseline of the growth check is taken here, at the first check after the startup wait, not in
   * la_init: the workers start later, and each reserves its own malloc arena, so an idle applier with its
   * workers is far larger in virtual size than the process la_init measured. */
  if (la_Info.start_vsize == 0)
    {
      la_Info.start_vsize = vsize;
    }

#if defined(AIX)
  max_vsize = MAX ((unsigned long) (la_Info.max_mem_size * ONE_K), (la_Info.start_vsize * 60));
#else
  max_vsize = MAX ((unsigned long) (la_Info.max_mem_size * ONE_K), (la_Info.start_vsize * 2));
#endif
  if (vsize > max_vsize)
    {
      /*
       * vmem size is more than max_mem_size
       * or grow more than 2 times
       */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_EXCEED_MAX_MEM_SIZE, 7, (vsize / ONE_K), la_Info.max_mem_size,
	      (la_Info.start_vsize / ONE_K), la_Info.required_lsa.pageid, la_Info.required_lsa.offset,
	      la_Info.committed_lsa.pageid, la_Info.committed_lsa.offset);
      error = ER_HA_LA_EXCEED_MAX_MEM_SIZE;
    }

  return error;
}

int
la_commit_transaction (unsigned long long applied_item_count)
{
  int error = NO_ERROR;
  static CUB_THREAD_LOCAL int last_time = 0;
  static CUB_THREAD_LOCAL unsigned long long last_applied_item = 0;
  int curr_time;
  int diff_time;
  unsigned long long curr_applied_item;
  unsigned long long diff_applied_item;
  unsigned long ws_cull_mops_interval;
  unsigned long ws_cull_mops_per_apply;
  int start_time;

  if (last_time == 0)
    {
      last_time = time (NULL);
    }

  if (last_applied_item == 0)
    {
      last_applied_item = applied_item_count;
    }

  error = db_commit_transaction ();

  if (error != NO_ERROR)
    {
      return error;
    }

  curr_time = time (NULL);
  diff_time = curr_time - last_time;

  curr_applied_item = applied_item_count;
  diff_applied_item = curr_applied_item - last_applied_item;

  start_time = curr_time - la_Info.start_time;
  if (start_time >= 0 && start_time <= HB_START_WAITING_TIME_IN_SECS)
    {
      ws_cull_mops_interval = LA_WS_CULL_MOPS_INTERVAL_MIN;
      ws_cull_mops_per_apply = LA_WS_CULL_MOPS_PER_APPLY_MIN;
    }
  else
    {
      ws_cull_mops_interval = LA_WS_CULL_MOPS_INTERVAL;
      ws_cull_mops_per_apply = LA_WS_CULL_MOPS_PER_APPLY;
    }

  if ((long unsigned) diff_time >= ws_cull_mops_interval || diff_applied_item >= ws_cull_mops_per_apply)
    {
      /* The workspace is the worker's own. Replicated rows reach the server as packed keys and records, not as
       * instance MOPs, so releasing the unused MOPs is enough. Nothing here fetches a class, so the worker takes no
       * class lock it would hold while it waits for its next task. */
      ws_filter_dirty ();
      ws_cull_mops ();

      last_time = curr_time;
      last_applied_item = curr_applied_item;
    }

  return error;
}

static int
la_check_time_commit (struct timeval *time_commit, unsigned int threshold)
{
  int error = NO_ERROR;
  struct timeval curtime;
  int diff_msec;
  bool need_commit = false;

  static int ha_mode = -1;

  assert (time_commit);

  /* check interval time for commit */
  gettimeofday (&curtime, NULL);
  diff_msec = (curtime.tv_sec - time_commit->tv_sec) * 1000 + (curtime.tv_usec / 1000 - time_commit->tv_usec / 1000);
  if (diff_msec < 0)
    {
      diff_msec = 0;
    }

  if (threshold < (unsigned int) diff_msec)
    {
      gettimeofday (time_commit, NULL);

      /* check server is connected now */
      error = db_ping_server (0, NULL);
      if (error != NO_ERROR)
	{
	  return ER_NET_CANT_CONNECT_SERVER;
	}

      /* check for # of rows to commit */
      if (la_Info.prev_total_rows != la_Info.total_rows)
	{
	  need_commit = true;
	}

      if (ha_mode < HA_MODE_OFF)
	{
	  ha_mode = prm_get_integer_value (PRM_ID_HA_MODE);
	}

      if (ha_mode == HA_MODE_REPLICA && la_Info.act_log.log_hdr->ha_server_state == HA_SERVER_STATE_STANDBY)
	{
	  /*
	   * '_db_ha_apply_info' catalog is updated by la_log_commit, and the HA service uses the updated
	   * information (_db_ha_apply_info) to obtain delay information.
	   * However, during the process of applying logs replicated from the standby,
	   * the _db_ha_apply_info is not updated. Therefore, it needs to be updated periodically here.
	   *
	   * NOTE:
	   * 1. The logs replicated from the 'standby' server do not contain replication logs.
	   *   - The value of la_Info.total_rows does not change.
	   *   - Therefore, la_log_commit is not called within this function.
	   * 2. The logs replicated from the 'standby' server do not contain LOG_DUMMY_HA_SERVER_STATE log records either.
	   *   - la_log_commit is not called in la_log_record_process
	   * 3. la_log_commit is called only when the logs received from the standby server are read to the end (LOG_END_OF_LOG).
	   *   - la_log_commit is called if the logs are fully applied and checked in la_change_state
	   *   - Due to the above condition, unnecessary duplicate la_log_commit calls may occur (legacy issue).
	   *   - The probability of applying the end of log decreases if ha_replica_delay is set.
	   */

	  need_commit = true;
	}

      if (need_commit == true || la_Info.is_apply_info_updated == true || la_Marker_cleanup_pending)
	{
	  error = la_log_commit_in_background (need_commit);
	  if (error == NO_ERROR)
	    {
	      /* handed over: the thread or the main loop tries until it is stored */
	      la_Info.prev_total_rows = la_Info.total_rows;
	      la_Info.is_apply_info_updated = false;
	    }
	}
      else
	{
	  if (la_Info.status == LA_STATUS_BUSY)
	    {
	      /* make _db_ha_apply_info.status idle */
	      la_Info.status = LA_STATUS_IDLE;
	    }
	}
    }

  return error;
}

static int
la_check_duplicated (const char *logpath, const char *dbname, int *lockf_vdes, int *last_deleted_arv_num)
{
  char lock_path[PATH_MAX];
  FILEIO_LOCKF_TYPE lockf_type = FILEIO_NOT_LOCKF;

  if (snprintf (lock_path, sizeof (lock_path), "%s%s%s%s", logpath, FILEIO_PATH_SEPARATOR (logpath), dbname,
		LA_LOCK_SUFFIX) >= (int) sizeof (lock_path))
    {
      lock_path[sizeof (lock_path) - 1] = '\0';
    }

  *lockf_vdes = fileio_open (lock_path, O_RDWR | O_CREAT, 0644);
  if (*lockf_vdes == NULL_VOLDES)
    {
      er_log_debug (ARG_FILE_LINE, "unable to open lock_file (%s)", lock_path);
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, lock_path);
      return ER_IO_MOUNT_FAIL;
    }

  lockf_type = fileio_lock_la_log_path (dbname, lock_path, *lockf_vdes, last_deleted_arv_num);
  if (lockf_type == FILEIO_NOT_LOCKF)
    {
      er_log_debug (ARG_FILE_LINE, "unable to wlock lock_file (%s)", lock_path);
      fileio_close (*lockf_vdes);
      *lockf_vdes = NULL_VOLDES;
      return ER_FAILED;
    }

#if defined (LA_VERBOSE_DEBUG)
  er_log_debug (ARG_FILE_LINE, "last_deleted_arv_num is %d.", *last_deleted_arv_num);
#endif

  return NO_ERROR;
}

static int
la_update_last_deleted_arv_num (int lockf_vdes, int last_deleted_arv_num)
{
  char arv_num_str[11];
  int len;

  assert (last_deleted_arv_num >= -1);
  if (lockf_vdes == NULL_VOLDES || last_deleted_arv_num < -1)
    {
      return ER_FAILED;
    }

  snprintf (arv_num_str, sizeof (arv_num_str), "%-10d", last_deleted_arv_num);

  if ((lseek (lockf_vdes, 0, SEEK_SET) != 0))
    {
      return ER_FAILED;
    }

  len = write (lockf_vdes, arv_num_str, sizeof (arv_num_str) - 1);
  if (len != (sizeof (arv_num_str) - 1))
    {
      return ER_FAILED;
    }

  return NO_ERROR;
}

static int
la_lock_dbname (int *lockf_vdes, char *db_name, char *log_path)
{
  int error = NO_ERROR;
  FILEIO_LOCKF_TYPE result;

  if (*lockf_vdes != NULL_VOLDES)
    {
      return NO_ERROR;
    }

  while (1)
    {
      result = fileio_lock_la_dbname (lockf_vdes, db_name, log_path);
      if (result == FILEIO_LOCKF)
	{
	  break;
	}

      /* another applier of this database owns the lock; it can hold it until its peer stops being active */
      if (la_applier_need_shutdown)
	{
	  return ER_FAILED;
	}

      LA_SLEEP (3, 0);
    }

  assert_release ((*lockf_vdes) != NULL_VOLDES);

  la_Info.is_role_changed = false;

  return error;
}


/*
 * la_unlock_dbname_at_cut() - release the dbname lock after a done that kept a cut, without the minute of
 *                             la_unlock_dbname ()
 *
 * Note: the applier of another lost source may need the lock to apply what it received, and the local server waits
 *       for the done of both. This applier applies nothing until the local server is seen active, so it does not
 *       take the lock back meanwhile. It stays in the main loop and in the done state: it goes on asking the local
 *       server, and notices when that restarts. If the lock cannot be released, the next loop tries again.
 */
static void
la_unlock_dbname_at_cut (void)
{
  if (la_Info.db_lockf_vdes == NULL_VOLDES || la_Info.apply_state != HA_LOG_APPLIER_STATE_DONE
      || !la_Info.is_done_at_cut || !la_is_cut_active_pending ())
    {
      return;
    }

  if (fileio_unlock_la_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, true) != FILEIO_LOCKF)
    {
      la_Info.is_role_changed = false;
    }
}

/*
 * la_unlock_dbname() - release the dbname lock; with clear_owner, give an applier of another source 60 s to take it
 *   return: NO_ERROR or ER_FAILED
 *   stale_hdr(out): if not NULL, the 60 s ends once the done the slave server holds is stale (la_needs_recovering),
 *                   and stale_hdr gets the copied log header that showed it
 *   ended_stale(out): with stale_hdr, whether the wait ended that way
 */
static int
la_unlock_dbname (int *lockf_vdes, char *db_name, bool clear_owner, LOG_HEADER * stale_hdr, bool * ended_stale)
{
  int error = NO_ERROR;
  int result;
  UINT64 deadline_ns;
  static LOG_PAGE *hdr_page = NULL;

  if (ended_stale != NULL)
    {
      *ended_stale = false;
    }

  if ((*lockf_vdes) == NULL_VOLDES)
    {
      return NO_ERROR;
    }

  result = fileio_unlock_la_dbname (lockf_vdes, db_name, clear_owner);
  if (result == FILEIO_LOCKF)
    {
      return ER_FAILED;
    }

  la_Info.is_role_changed = false;

  if (!clear_owner)
    {
      return error;
    }

  if (stale_hdr != NULL && hdr_page == NULL)
    {
      hdr_page = (LOG_PAGE *) malloc (la_Info.act_log.db_logpagesize);
    }

  if (stale_hdr == NULL || hdr_page == NULL)
    {
      LA_SLEEP (60, 0);
      return error;
    }

  /* the header is read into a page of its own: the apply workers re-read the shared one in place */
  deadline_ns = la_monotonic_now_ns () + 60 * 1000000000ULL;
  while (la_monotonic_now_ns () < deadline_ns && la_applier_need_shutdown == false)
    {
      LA_SLEEP (1, 0);

      if (la_log_io_read_with_max_retries (la_Info.act_log.path, la_Info.act_log.log_vdes, hdr_page, 0,
					   la_Info.act_log.db_logpagesize, 10) != NO_ERROR)
	{
	  /* the main loop reads the header next and ends the applier if it cannot */
	  break;
	}

      if (la_needs_recovering ((LOG_HEADER *) hdr_page->area))
	{
	  memcpy ((void *) stale_hdr, hdr_page->area, sizeof (LOG_HEADER));
	  *ended_stale = true;
	  break;
	}
    }

  return error;
}

static void
la_init (const char *log_path, const int max_mem_size)
{
  int i;

  memset (&la_Info, 0, sizeof (la_Info));

  strncpy (la_Info.log_path, log_path, PATH_MAX - 1);

  la_Info.cache_buffer_size = LA_DEFAULT_CACHE_BUFFER_SIZE;
  la_Info.act_log.db_iopagesize = LA_DEFAULT_LOG_PAGE_SIZE;
  la_Info.act_log.db_logpagesize = LA_DEFAULT_LOG_PAGE_SIZE;

  la_Info.act_log.log_vdes = NULL_VOLDES;
  la_Info.arv_log.log_vdes = NULL_VOLDES;

  LSA_SET_NULL (&la_Info.committed_lsa);
  LSA_SET_NULL (&la_Info.committed_rep_lsa);
  LSA_SET_NULL (&la_Info.append_lsa);
  LSA_SET_NULL (&la_Info.eof_lsa);
  LSA_SET_NULL (&la_Info.required_lsa);
  LSA_SET_NULL (&la_Info.stored_required_lsa);
  LSA_SET_NULL (&la_Info.final_lsa);
  LSA_SET_NULL (&la_Info.last_committed_lsa);
  LSA_SET_NULL (&la_Info.last_committed_rep_lsa);
  LSA_SET_NULL (&la_Info.cut_lsa);
  LSA_SET_NULL (&la_Info.cut_end_lsa);
  LSA_SET_NULL (&la_Info.ended_cut_lsa);
  LSA_SET_NULL (&la_Info.cut_source_eof_lsa);
  la_Info.cut_epoch.start = 0;
  la_Info.cut_epoch.seq = 0;
  la_Info.cut_active_seen = false;
  la_Info.cut_done_sent = false;
  la_Info.is_tail_waiting_active = false;
  la_Info.is_cut_file_dirty = false;
  la_Info.cut_file_retry_time = 0;
  la_Info.is_state_recheck_needed = false;
  la_Info.cut_failed_time = 0;
  la_Info.local_state_epoch.start = 0;
  la_Info.local_state_epoch.seq = 0;
  la_Info.is_tail_halted = false;
  la_Info.is_verdict_fresh = false;
  la_Info.is_source_lost = false;
  la_Info.is_lost_source_heard = false;
  la_Info.peer_wait_reason = LA_WAIT_NO_VERDICT;
  la_Info.local_server_state = HA_SERVER_STATE_NA;
  la_Info.local_state_asked_time = 0;
  la_Info.last_wait_reason = HB_WAIT_NONE;
  la_Info.last_wait_warning_time = 0;
  la_Info.lost_connected_since = 0;

  la_Info.last_deleted_archive_num = -1;
  la_Info.done_source_state = HA_SERVER_STATE_NA;
  la_Info.is_done_at_cut = false;
  la_Info.done_append_pageid = NULL_PAGEID;
  LSA_SET_NULL (&la_Info.done_eof_lsa);
  la_Info.is_role_changed = false;
  la_Info.is_apply_info_updated = false;
  la_Marker_cleanup_pending = false;

  /* The memory check (la_check_mem_size) compares the process virtual size, not resident memory, with
   * max(ha_apply_max_mem_size, twice its size once the workers have started). Each worker reserves its own
   * malloc arena of up to 64MB of address space, so with several workers an idle applier is several hundred
   * MB in virtual size while little of it is resident; ha_apply_max_mem_size below that size makes the
   * applier stop with ER_HA_LA_EXCEED_MAX_MEM_SIZE without a leak or a backlog. */
  la_Info.max_mem_size = max_mem_size;

  /* the parameter is range-checked at load (1..HB_MAX_APPLY_WORKER_COUNT); clamp again so a stray value
   * can never index past the per-worker arrays */
  la_Info.worker_count = prm_get_integer_value (PRM_ID_HA_APPLY_WORKER_COUNT);
  la_Info.worker_count = MAX (1, MIN (la_Info.worker_count, LA_MAX_WORKER_COUNT));
  /* Keep replica apply single-worker until parallel delay/time-bound behavior is validated. */
  if (prm_get_integer_value (PRM_ID_HA_MODE) == HA_MODE_REPLICA && la_Info.worker_count > 1)
    {
      char msg[LINE_MAX];

      snprintf (msg, sizeof (msg), "applylogdb in replica mode: ha_apply_worker_count=%d "
		"is reduced to one apply worker", la_Info.worker_count);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, msg);
      la_Info.worker_count = 1;
    }
#if !defined (CS_MODE) || !defined (MULTI_CONN_TO_A_SERVER)
  /* without MULTI_CONN_TO_A_SERVER a worker has no connection of its own and uses this process's client,
   * so only one worker can run, and it runs each task alone (la_coordinator_submit_task) */
  if (la_Info.worker_count > 1)
    {
      char msg[LINE_MAX];

      snprintf (msg, sizeof (msg), "applylogdb is built without MULTI_CONN_TO_A_SERVER: ha_apply_worker_count=%d "
		"is reduced to one apply worker", la_Info.worker_count);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, msg);
      la_Info.worker_count = 1;
    }
#endif
  if (la_Info.worker_count == 1)
    {
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "applylogdb runs one apply worker: transactions are applied in commit order");
    }
  /* start_vsize stays 0 here; la_check_mem_size takes it once the workers have started */
  la_Info.start_time = time (NULL);
  la_stat_reset ();
  la_wset_label_reset ();
  /* fail_counter is read back from _db_ha_apply_info when applying starts; a store that failed before the start is
   * not counted on top of it, as in the serial applier, which keeps such a failure only in memory. The apply info
   * thread is not running here. */
  la_Apply_info_store_failures = 0;
  la_Apply_info_store_requested = false;
  la_Apply_info_store_attempt_ns = 0;

  la_Info.last_time_archive_deleted = la_Info.start_time;

  la_Info.db_lockf_vdes = NULL_VOLDES;

  la_Info.num_unflushed = 0;

  if (db_get_client_type () == DB_CLIENT_TYPE_LOG_APPLIER)
    {
      __gv_loc_repl.ws_init_repl_objs ();
    }

  la_Info.repl_filter.type = REPL_FILTER_NONE;
  la_Info.repl_filter.list_size = 0;
  la_Info.repl_filter.num_filters = 0;

  la_Info.reinit_copylog = false;

#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
  la_Info.tde_sock_for_dks = -1;
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */

  la_Info.maxslotted_reclength = 0;

  return;
}

/*
 * la_free_unretired_fragments() - free the slots of the SYSOP fragments that have not retired
 *
 * Note:
 *   Called when the applier shuts down, after the workers have stopped. A SYSOP fragment owns a slot of its own
 *   that is freed only when its task retires (la_coordinator_release_apply_slot). applylogdb restarts the applier
 *   inside the same process after the server goes down, so a fragment left on the in-flight list or the pending
 *   list would leave its slot behind on every restart. Any other task points at a repl_lists slot, which
 *   la_shutdown frees.
 */
static void
la_free_unretired_fragments (void)
{
  LA_INFLIGHT_ENTRY *entry;
  LA_APPLY *apply;
  int i;

  for (i = 0; (entry = la_inflight_entry_at (i)) != NULL; i++)
    {
      if (la_inflight_entry_get_rectype (entry) != LOG_SYSOP_END)
	{
	  continue;
	}

      apply = la_inflight_entry_take_apply (entry);
      if (apply != NULL)
	{
	  la_free_all_repl_items (apply);
	  free_and_init (apply);
	}
    }

  la_pending_foreach (la_free_pending_fragment, NULL);
}

/*
 * la_free_pending_fragment() - la_pending_foreach callback that frees a parked SYSOP fragment's slot
 *   task(in): parked task
 *   arg(in): unused
 *
 * Note:
 *   The task keeps pointing at the freed slot; la_pending_clear drops it right after.
 */
static void
la_free_pending_fragment (const LA_TASK * task, void *arg)
{
  LA_APPLY *apply = task->apply;

  if (task->rectype == LOG_SYSOP_END && apply != NULL)
    {
      la_free_all_repl_items (apply);
      free_and_init (apply);
    }
}

/*
 * la_coordinator_discard_task() - release a task removed from pending before dispatch fails
 *   context(in): unused
 *   task(in/out): task that has not transferred its slot to in-flight
 *
 * Note: Ordinary transaction slots still belong to repl_lists and are freed during shutdown.
 */
static void
la_coordinator_discard_task (void *context, LA_TASK * task)
{
  la_free_pending_fragment (task, NULL);
  task->apply = NULL;
}

static void
la_shutdown (void)
{
  int i;

  la_stop_apply_workers ();

  /* the workers read the marker set while they run */
  la_free_applied_tx_markers ();

  /* only a retired fragment frees its slot, and the next run in this process would not see these */
  la_free_unretired_fragments ();

  /* the remaining entries point at the repl_lists slots freed below */
  la_inflight_clear ();

  /* parked tasks point at the apply slots freed below; see la_pending_clear */
  la_pending_clear ();

  /* the workers are joined, so nothing waits on the queues any more */
  la_coordinator_finalize ();
  la_free_returned_items ();

  /* clean up */
  if (la_Info.arv_log.log_vdes != NULL_VOLDES)
    {
      fileio_close (la_Info.arv_log.log_vdes);
      la_Info.arv_log.log_vdes = NULL_VOLDES;
    }
  if (la_Info.act_log.log_vdes != NULL_VOLDES)
    {
      fileio_close (la_Info.act_log.log_vdes);
      la_Info.act_log.log_vdes = NULL_VOLDES;
    }
  if (la_Info.log_path_lockf_vdes != NULL_VOLDES)
    {
      fileio_close (la_Info.log_path_lockf_vdes);
      la_Info.log_path_lockf_vdes = NULL_VOLDES;
    }

  if (la_Info.db_lockf_vdes != NULL_VOLDES)
    {
      int error;
      bool clear_owner = false;

      error = la_unlock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, clear_owner, NULL, NULL);
      if (error == NO_ERROR)
	{
	  la_Info.db_lockf_vdes = NULL_VOLDES;
	}
      else
	{
	  assert_release (false);
	}
    }

  if (la_Info.cache_pb != NULL)
    {

      if (la_Info.cache_pb->buffer_area != NULL)
	{
	  free_and_init (la_Info.cache_pb->buffer_area);
	}

      if (la_Info.cache_pb->log_buffer != NULL)
	{
	  free_and_init (la_Info.cache_pb->log_buffer);
	}

      if (la_Info.cache_pb->hash_table != NULL)
	{
	  mht_destroy (la_Info.cache_pb->hash_table);
	  la_Info.cache_pb->hash_table = NULL;
	}

      pthread_mutex_destroy (&la_Info.cache_pb->mutex);

      free_and_init (la_Info.cache_pb);

      /* the buffers are gone; the calling thread's pinned entries point at freed memory */
      la_free_pinned_page_buffers ();
    }

  la_release_oos_thread_state ();

  if (la_Info.repl_lists)
    {
      for (i = 0; i < la_Info.repl_cnt; i++)
	{
	  if (la_Info.repl_lists[i] != NULL)
	    {
	      /* a slot still holds the items of a transaction not yet applied: one whose commit is not read yet,
	       * or whose commit task waits on the pending list or the in-flight list */
	      la_free_all_repl_items (la_Info.repl_lists[i]);
	      free_and_init (la_Info.repl_lists[i]);
	    }
	}

      free_and_init (la_Info.repl_lists);
    }
  la_final_apply_slot_index ();

  if (la_Info.act_log.hdr_page)
    {
      free_and_init (la_Info.act_log.hdr_page);
    }

  if (db_get_client_type () == DB_CLIENT_TYPE_LOG_APPLIER)
    {
      __gv_loc_repl.ws_clear_all_repl_objs ();
    }

  la_Info.num_unflushed = 0;

  la_destroy_repl_filter ();

  la_Info.reinit_copylog = false;

  la_Info.maxslotted_reclength = 0;

  return;
}

/*
 * la_print_log_header () -
 */
void
la_print_log_header (const char *database_name, LOG_HEADER * hdr, bool verbose)
{
  time_t tloc;
  time_t db_creation_time, vol_creation_time;
  DB_DATETIME datetime;
  char timebuf[1024];
  char db_creation_time_buf[1024], vol_creation_time_buf[1024];

  db_creation_time = hdr->db_creation;
  db_localdatetime (&db_creation_time, &datetime);
  db_datetime_to_string ((char *) db_creation_time_buf, 1024, &datetime);

  vol_creation_time = hdr->vol_creation;
  db_localdatetime (&vol_creation_time, &datetime);
  db_datetime_to_string ((char *) vol_creation_time_buf, 1024, &datetime);

  if (verbose)
    {
      printf ("%-30s : %s\n", "Magic", hdr->magic);
    }
  printf ("%-30s : %s\n", "DB name", database_name);
  printf ("%-30s : %s (%ld)\n", "DB creation time", db_creation_time_buf, db_creation_time);
  printf ("%-30s : %s (%ld)\n", "Vol creation time", vol_creation_time_buf, vol_creation_time);
  const LOG_LSA eof_lsa = hdr->eof_lsa;

  printf ("%-30s : %lld | %d\n", "EOF LSA", LSA_AS_ARGS (&eof_lsa));

  const LOG_LSA append_lsa = hdr->append_lsa;

  printf ("%-30s : %lld | %d\n", "Append LSA", (long long int) append_lsa.pageid, (int) append_lsa.offset);
  printf ("%-30s : %s\n", "HA server state", css_ha_server_state_string ((HA_SERVER_STATE) hdr->ha_server_state));
  if (verbose)
    {
      printf ("%-30s : %s\n", "CUBRID release", hdr->db_release);
      printf ("%-30s : %d\n", "DB iopagesize", hdr->db_iopagesize);
      printf ("%-30s : %d\n", "DB logpagesize", hdr->db_logpagesize);
      printf ("%-30s : %d\n", "Is log shutdown", hdr->is_shutdown);
      printf ("%-30s : %d\n", "Next transaction identifier", hdr->next_trid);
      printf ("%-30s : %d\n", "Number of pages", hdr->npages);
      printf ("%-30s : %d (%s)\n", "Charset", hdr->db_charset,
	      lang_charset_cubrid_name ((INTL_CODESET) hdr->db_charset));
      printf ("%-30s : %lld\n", "Logical pageid", (long long int) hdr->fpageid);
      printf ("%-30s : %lld | %d\n", "CHKPT LSA", (long long int) hdr->chkpt_lsa.pageid, (int) hdr->chkpt_lsa.offset);
      printf ("%-30s : %lld\n", "Next archive pageid", (long long int) hdr->nxarv_pageid);
      printf ("%-30s : %lld\n", "Next archive physical pageid", (long long int) hdr->nxarv_phy_pageid);
      printf ("%-30s : %d\n", "Next archive number", hdr->nxarv_num);
      printf ("%-30s : %s\n", "HA file status",
	      logwr_log_ha_filestat_to_string ((LOG_HA_FILESTAT) hdr->ha_file_status));
    }


  tloc = hdr->ha_promotion_time;
  db_localdatetime (&tloc, &datetime);
  db_datetime_to_string ((char *) timebuf, 1024, &datetime);
  printf ("%-30s : %s (%ld)\n", "HA promotion time", timebuf, tloc);

  tloc = hdr->db_restore_time;
  db_localdatetime (&tloc, &datetime);
  db_datetime_to_string ((char *) timebuf, 1024, &datetime);
  printf ("%-30s : %s (%ld)\n", "DB restore time", timebuf, tloc);

  printf ("%-30s : %s \n", "Mark will be deleted", (hdr->mark_will_del == true) ? "true" : "false");

  return;
}

/*
 * la_print_log_arv_header () -
 */
void
la_print_log_arv_header (const char *database_name, LOG_ARV_HEADER * hdr, bool verbose)
{
  time_t db_creation_time, vol_creation_time;
  DB_DATETIME datetime;
  char db_creation_time_buf[1024], vol_creation_time_buf[1024];

  db_creation_time = hdr->db_creation;
  db_localdatetime (&db_creation_time, &datetime);
  db_datetime_to_string ((char *) db_creation_time_buf, 1024, &datetime);

  vol_creation_time = hdr->vol_creation;
  db_localdatetime (&vol_creation_time, &datetime);
  db_datetime_to_string ((char *) vol_creation_time_buf, 1024, &datetime);

  printf ("%-30s : %s\n", "DB name ", database_name);
  printf ("%-30s : %s (%ld)\n", "DB creation time", db_creation_time_buf, db_creation_time);
  printf ("%-30s : %s (%ld)\n", "Vol creation time", vol_creation_time_buf, vol_creation_time);

  if (verbose)
    {
      printf ("%-30s : %d\n", "Next transaction identifier", hdr->next_trid);
      printf ("%-30s : %d\n", "Number of pages", hdr->npages);
      printf ("%-30s : %lld\n", "Logical pageid", (long long int) hdr->fpageid);
    }
  printf ("%-30s : %d\n", "Archive number", hdr->arv_num);
}

/*
 * la_get_applied_log_info() - when applyinfo utility is executed with -a option, this fuction will try to get applied log information.
 *   return: NO_ERROR or error code
 *   database_name(in): db name
 *   log_path(in): real path of log file
 *   check_replica_info(in): whether replica node execute applyinfo utility
 *   verbose(in): applyinfo -v option
 *   print_parallel_info(in): applyinfo --parallel option; prints the Parallel Apply Info section
 *   applied_final_lsa(in/out): information for delayed applying copied log
 *
 */
int
la_get_applied_log_info (const char *database_name, const char *log_path, bool check_replica_info,
			 bool verbose, bool print_parallel_info, LOG_LSA * applied_final_lsa)
{
  int error = NO_ERROR;
  int res;
  char *replica_time_bound_str;
  char log_path_buf[PATH_MAX];

  assert (database_name != NULL);
  assert (log_path != NULL);

  LA_HA_APPLY_INFO ha_apply_info;
  char timebuf[1024];

  if (realpath (log_path, log_path_buf) != NULL)
    {
      log_path = log_path_buf;
    }

  la_init_ha_apply_info (&ha_apply_info);

  res = la_get_ha_apply_info (log_path, database_name, &ha_apply_info);
  if ((res <= 0) || (ha_apply_info.creation_time.date == 0 && ha_apply_info.creation_time.time == 0))
    {
      if (res < 0)
	{
	  error = res;
	  printf ("%s\n\n", db_error_string (3));
	}
      else
	{
	  error = ER_FAILED;
	  PRINT_AND_LOG_ERR_MSG (msgcat_message
				 (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_APPLYINFO, APPLYINFO_MSG_NO_QUERY_RESULTS));
	}
      goto check_applied_info_end;
    }

  *applied_final_lsa = ha_apply_info.final_lsa;

  if (verbose)
    {
      db_datetime_to_string ((char *) timebuf, 1024, &ha_apply_info.creation_time);
      printf ("%-30s : %s\n", "DB creation time", timebuf);

      printf ("%-30s : %lld | %d\n", "Last committed LSA", LSA_AS_ARGS (&ha_apply_info.committed_lsa));
      printf ("%-30s : %lld | %d\n", "Last committed replog LSA", LSA_AS_ARGS (&ha_apply_info.committed_rep_lsa));
      printf ("%-30s : %lld | %d\n", "Last append LSA", LSA_AS_ARGS (&ha_apply_info.append_lsa));
      printf ("%-30s : %lld | %d\n", "Last EOF LSA", LSA_AS_ARGS (&ha_apply_info.eof_lsa));
      printf ("%-30s : %lld | %d\n", "Final LSA", LSA_AS_ARGS (&ha_apply_info.final_lsa));
      printf ("%-30s : %lld | %d\n", "Required LSA", LSA_AS_ARGS (&ha_apply_info.required_lsa));

      db_datetime_to_string ((char *) timebuf, 1024, &ha_apply_info.log_record_time);
      printf ("%-30s : %s\n", "Log record time", timebuf);

      db_datetime_to_string ((char *) timebuf, 1024, &ha_apply_info.log_commit_time);
      printf ("%-30s : %s\n", "Log committed time", timebuf);

      db_datetime_to_string ((char *) timebuf, 1024, &ha_apply_info.last_access_time);
      printf ("%-30s : %s\n", "Last access time", timebuf);
    }

  printf ("%-30s : %ld\n", "Insert count", ha_apply_info.insert_counter);
  printf ("%-30s : %ld\n", "Update count", ha_apply_info.update_counter);
  printf ("%-30s : %ld\n", "Delete count", ha_apply_info.delete_counter);
  printf ("%-30s : %ld\n", "Schema count", ha_apply_info.schema_counter);
  printf ("%-30s : %ld\n", "Commit count", ha_apply_info.commit_counter);
  printf ("%-30s : %ld\n", "Fail count", ha_apply_info.fail_counter);

  if (verbose)
    {
      db_datetime_to_string ((char *) timebuf, 1024, &ha_apply_info.start_time);
      printf ("%-30s : %s\n", "Start time", timebuf);
    }

  /* only with --parallel: the output of -a and of -a -v stays as develop prints it, which scripts and tests compare
   * line by line */
  if (print_parallel_info)
    {
      la_stat_print_applyinfo (log_path, database_name, verbose);
    }

  if (check_replica_info)
    {
      replica_time_bound_str = prm_get_string_value (PRM_ID_HA_REPLICA_TIME_BOUND);
      db_datetime_to_string2 ((char *) timebuf, 1024, &ha_apply_info.log_record_time);

      printf ("\n *** Replica-specific Info. *** \n");
      if (replica_time_bound_str == NULL)
	{
	  printf ("%-30s : %d second(s)\n", "Deliberate lag", prm_get_integer_value (PRM_ID_HA_REPLICA_DELAY_IN_SECS));
	}

      printf ("%-30s : %s\n", "Last applied log record time", timebuf);
      if (replica_time_bound_str != NULL)
	{
	  printf ("%-30s : %s\n", "Will apply log records up to", replica_time_bound_str);
	}
    }

check_applied_info_end:

  return error;
}

/*
 * la_get_copied_log_info() - when applyinfo utility is executed with -L or -p option, this fuction will try to get copied log or copied log page information.
 *   return: NO_ERROR or error code
 *   database_name(in): db name
 *   log_path(in): real path of log file
 *   page_num(in): the number of log page 
 *   verbose(in): applyinfo -v option
 *   copied_eof_lsa(in/out): inforamtion for delayed log count
 *   copied_append_lsa(in/out): current append location
 */
int
la_get_copied_log_info (const char *database_name, const char *log_path, INT64 page_num, bool verbose,
			LOG_LSA * copied_eof_lsa, LOG_LSA * copied_append_lsa)
{
  int error = NO_ERROR;
  char active_log_path[PATH_MAX];
  char log_path_buf[PATH_MAX];

  assert (database_name != NULL);
  assert (log_path != NULL);

  if (realpath (log_path, log_path_buf) != NULL)
    {
      log_path = log_path_buf;
    }

  memset (active_log_path, 0, PATH_MAX);
  /* init la_Info */
  la_init (log_path, 0);

  printf ("\n *** Copied Active Info. *** \n");

  fileio_make_log_active_name ((char *) active_log_path, la_Info.log_path, database_name);
  if (!fileio_is_volume_exist ((const char *) active_log_path))
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_MOUNT_FAIL, 1, active_log_path);
      error = ER_LOG_MOUNT_FAIL;
      goto check_copied_log_volume_info_end;
    }

  /* read copied active page */
  error = la_find_log_pagesize (&la_Info.act_log, la_Info.log_path, database_name, false);
  if (error != NO_ERROR)
    {
      goto check_copied_log_volume_info_end;
    }

  *copied_eof_lsa = la_Info.act_log.log_hdr->eof_lsa;
  *copied_append_lsa = la_Info.act_log.log_hdr->append_lsa;

  la_print_log_header (database_name, la_Info.act_log.log_hdr, verbose);

check_copied_log_volume_info_end:
  if (error != NO_ERROR)
    {
      printf ("%s\n", db_error_string (3));
      /* If error occured about the -L option, it is not necessary to check log page information. So, fuction is end here */
      return error;
    }

  if (page_num >= 0)
    {
      LOG_PAGE *logpage;

      /* get last deleted archive number */
      if (la_Info.last_deleted_archive_num == (-1))
	{
	  la_Info.last_deleted_archive_num = la_find_last_deleted_arv_num ();
	}

      la_Info.log_data = (char *) malloc (la_Info.act_log.db_iopagesize);
      if (la_Info.log_data == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, la_Info.act_log.db_iopagesize);
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto check_copied_log_page_info_end;
	}

      logpage = (LOG_PAGE *) la_Info.log_data;

      if (LA_LOG_IS_IN_ARCHIVE (page_num))
	{
	  /* read from the archive log file */
	  printf ("\n *** Copied Archive Info. *** \n");
	  error = la_log_fetch_from_archive (page_num, (char *) logpage);
	}
      else
	{
	  /* read from the active log file */
	  error =
	    la_log_io_read (la_Info.act_log.path, la_Info.act_log.log_vdes, logpage, la_log_phypageid (page_num),
			    la_Info.act_log.db_logpagesize);

#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
	  if (error != NO_ERROR && LOG_IS_PAGE_TDE_ENCRYPTED (logpage))
	    {
	      error = tde_decrypt_log_page (logpage, logwr_get_tde_algorithm (logpage), logpage);
	      if (error != NO_ERROR)
		{
		  goto check_copied_log_page_info_end;
		}
	    }
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */
	}

      if (error != NO_ERROR)
	{
	  goto check_copied_log_page_info_end;
	}
      else
	{
	  LOG_RECORD_HEADER *lrec;
	  LOG_LSA lsa;

	  if (LA_LOG_IS_IN_ARCHIVE (page_num))
	    {
	      la_print_log_arv_header (database_name, la_Info.arv_log.log_hdr, verbose);
	    }
	  printf ("Log page %lld (phy: %lld pageid: %lld, offset %d)\n", (long long int) page_num,
		  (long long int) la_log_phypageid (page_num), (long long int) logpage->hdr.logical_pageid,
		  logpage->hdr.offset);

	  if (logpage->hdr.offset < 0)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "Invalid pageid");
	      error = ER_HA_GENERIC_ERROR;
	      goto check_copied_log_page_info_end;
	    }

	  lsa.pageid = logpage->hdr.logical_pageid;
	  lsa.offset = logpage->hdr.offset;

	  while (lsa.pageid == page_num)
	    {
	      lrec = LOG_GET_LOG_RECORD_HEADER (logpage, &lsa);

	      /* LOG_LSA::offset is a 16 bit bitfield of int64_t. Clang promotes it to int when
	       * it is passed through "...", GCC passes it as a long, so neither %d nor %ld is
	       * right for both. Cast explicitly to settle the argument type. */
	      printf ("offset:%04d (tid:%d bck p:%lld,o:%d frw p:%lld,o:%d type:%d)\n", (int) lsa.offset,
		      lrec->trid, (long long int) lrec->back_lsa.pageid, (int) lrec->back_lsa.offset,
		      (long long int) lrec->forw_lsa.pageid, (int) lrec->forw_lsa.offset, lrec->type);
	      LSA_COPY (&lsa, &lrec->forw_lsa);
	    }
	}
      free_and_init (la_Info.log_data);
    }				/* check_copied_info */

check_copied_log_page_info_end:
  if (error != NO_ERROR)
    {
      printf ("%s\n", db_error_string (3));
    }
  /* The -p option does not affect any results in the applyinfo utility. So, here returns the NO_ERROR */
  return NO_ERROR;
}

void
la_print_delay_info (LOG_LSA working_lsa, LOG_LSA target_lsa, float process_rate)
{
  INT64 delayed_page_count = 0;
  INT64 estimated_delay = 0;

  delayed_page_count = target_lsa.pageid - working_lsa.pageid;

  if (process_rate != 0.0f)
    {
      estimated_delay = (INT64) (delayed_page_count / process_rate);
    }

  printf ("%-30s : %lld\n", "Delayed log page count", (long long int) delayed_page_count);

  if (process_rate == 0.0f)
    {
      printf ("%-30s : - second(s)\n", "Estimated Delay");
    }
  else
    {
      printf ("%-30s : %ld second(s)\n", "Estimated Delay", estimated_delay);
    }
}

/*
 * la_remove_archive_logs() -
 *   return: int
 *
 *   db_name(in):
 *   last_deleted_arv_num(in):
 *   nxarv_num(in):
 *   max_count_arv_to_delete(in): max number of archive files to remove
 */
int
la_remove_archive_logs (const char *db_name, int last_deleted_arv_num, int nxarv_num, int max_arv_count_to_delete)
{
  int error = NO_ERROR;
  int log_max_archives = prm_get_integer_value (PRM_ID_HA_COPY_LOG_MAX_ARCHIVES);
  const char *info_reason, *catmsg;
  char archive_name[PATH_MAX] = { '\0', }, archive_name_first[PATH_MAX];
  int first_arv_num_to_delete = -1;
  int last_arv_num_to_delete = -1;
  int required_arv_num = -1;
  int max_arv_count;
  int current_arv_count;
  int i;
  LOG_LSA stored_required_lsa;

  /* the apply info thread sets it when its store commits */
  pthread_mutex_lock (&la_Apply_info_mutex);
  LSA_COPY (&stored_required_lsa, &la_Info.stored_required_lsa);
  pthread_mutex_unlock (&la_Apply_info_mutex);

  /* A restart reads from the stored required_lsa. The in-memory one moves ahead of it while storing the apply info
   * fails (a lock wait times out), and an archive removed by it would leave the restart without its pages. */
  if (LSA_ISNULL (&stored_required_lsa))
    {
      return last_deleted_arv_num;
    }

  if (LA_LOG_IS_IN_ARCHIVE (stored_required_lsa.pageid))
    {
      error = la_find_archive_num (&required_arv_num, stored_required_lsa.pageid);
      if (error != NO_ERROR)
	{
	  return last_deleted_arv_num;
	}
      max_arv_count = MAX (log_max_archives, nxarv_num - required_arv_num);
    }
  else
    {
      max_arv_count = log_max_archives;
    }

  current_arv_count = nxarv_num - last_deleted_arv_num - 1;
  if (current_arv_count > max_arv_count)
    {
      first_arv_num_to_delete = last_deleted_arv_num + 1;
      last_arv_num_to_delete = nxarv_num - max_arv_count - 1;
      if ((last_arv_num_to_delete < 0) || (last_arv_num_to_delete < first_arv_num_to_delete))
	{
	  return last_deleted_arv_num;
	}

      if (max_arv_count_to_delete < last_arv_num_to_delete - first_arv_num_to_delete + 1)
	{
	  last_arv_num_to_delete = first_arv_num_to_delete + max_arv_count_to_delete - 1;
	}

      for (i = first_arv_num_to_delete; i <= last_arv_num_to_delete; i++)
	{
	  fileio_make_log_archive_name (archive_name, la_Info.log_path, db_name, i);
	  fileio_unformat (NULL, archive_name);
	}

      info_reason = msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOG, MSGCAT_LOG_MAX_ARCHIVES_HAS_BEEN_EXCEEDED);
      if (info_reason == NULL)
	{
	  info_reason = "Number of active log archives has been exceeded the max desired number.";
	}
      catmsg = msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_LOG, MSGCAT_LOG_LOGINFO_REMOVE_REASON);
      if (catmsg == NULL)
	{
	  catmsg = "REMOVE: %d %s to \n%d %s.\nREASON: %s\n";
	}
      if (first_arv_num_to_delete == last_arv_num_to_delete)
	{
	  log_dump_log_info (la_Info.loginf_path, false, catmsg, first_arv_num_to_delete, archive_name,
			     last_arv_num_to_delete, archive_name, info_reason);
	}
      else
	{
	  fileio_make_log_archive_name (archive_name_first, la_Info.log_path, db_name, first_arv_num_to_delete);
	  log_dump_log_info (la_Info.loginf_path, false, catmsg, first_arv_num_to_delete, archive_name_first,
			     last_arv_num_to_delete, archive_name, info_reason);
	}
      return last_arv_num_to_delete;
    }

  return last_deleted_arv_num;
}

static int
la_find_last_deleted_arv_num (void)
{
  int arv_log_num;
  char arv_log_path[PATH_MAX];
  int arv_log_vdes = NULL_VOLDES;

  arv_log_num = la_Info.act_log.log_hdr->nxarv_num - 1;
  while (arv_log_num >= 0)
    {
      /* make archive_name */
      fileio_make_log_archive_name (arv_log_path, la_Info.log_path, la_Info.act_log.log_hdr->prefix_name, arv_log_num);

      /* open the archive file */
      arv_log_vdes = fileio_open (arv_log_path, O_RDONLY, 0);
      if (arv_log_vdes == NULL_VOLDES)
	{
	  break;
	}

      fileio_close (arv_log_vdes);
      arv_log_num--;
    }

  return arv_log_num;
}

static float
la_get_avg (int *array, int size)
{
  int i, total = 0;

  assert (size > 0);

  for (i = 0; i < size; i++)
    {
      total += array[i];
    }

  return (float) total / size;
}

/*
 * la_floor_time_commit_interval () - keep the adaptive commit interval at LA_MIN_TIME_COMMIT_INTERVAL_MSECS or more
 *   return: none
 *   time_commit_interval(in/out): commit interval in milliseconds
 *
 * Note: the interval halves while the applier keeps up and would reach 0, which would save the apply info on every
 *       pass of the coordinator loop. The floor never exceeds ha_applylogdb_max_commit_interval_in_msecs.
 */
static void
la_floor_time_commit_interval (int *time_commit_interval)
{
  int floor_msecs = MIN (LA_MIN_TIME_COMMIT_INTERVAL_MSECS,
			 prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS));

  if (*time_commit_interval < floor_msecs)
    {
      *time_commit_interval = floor_msecs;
    }
}

/*
 * la_get_adaptive_time_commit_interval () - adjust commit interval
 *                                      based on the replication delay
 *   time_commit_interval(in/out): commit interval
 *   delay_hist(in): delay history
 *   return: none
 */
static void
la_get_adaptive_time_commit_interval (int *time_commit_interval, int *delay_hist)
{
  int delay;
  int max_commit_interval;
  float avg_delay;
  static int delay_hist_idx = 0;

  if (la_Info.log_record_time != 0)
    {
      delay = time (NULL) - la_Info.log_record_time;
    }
  else
    {
      return;
    }

  max_commit_interval = prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS);

  if (delay > LA_MAX_TOLERABLE_DELAY)
    {
      *time_commit_interval = max_commit_interval;
    }
  else if (delay == 0)
    {
      *time_commit_interval /= 2;
      la_floor_time_commit_interval (time_commit_interval);
    }
  /* check if delay history is filled up */
  else if (delay_hist[delay_hist_idx] >= 0)
    {
      avg_delay = la_get_avg (delay_hist, LA_NUM_DELAY_HISTORY);

      if (delay < avg_delay)
	{
	  *time_commit_interval /= 2;
	  la_floor_time_commit_interval (time_commit_interval);
	}
      else if (delay > avg_delay)
	{
	  *time_commit_interval *= 2;

	  if (*time_commit_interval == 0)
	    {
	      *time_commit_interval = LA_REINIT_COMMIT_INTERVAL;
	    }
	  else if (*time_commit_interval > max_commit_interval)
	    {
	      *time_commit_interval = max_commit_interval;
	    }
	}
    }

  delay_hist[delay_hist_idx++] = delay;
  delay_hist_idx %= LA_NUM_DELAY_HISTORY;

  return;
}

/*
 * la_print_repl_filter_info() - print replication filter info
 *   return: none
 *
 */
static void
la_print_repl_filter_info (void)
{
  char buffer[LINE_MAX];
  char *p, *last;
  int i;
  LA_REPL_FILTER *filter;

  p = buffer;
  last = buffer + sizeof (buffer);

  filter = &la_Info.repl_filter;

  if (filter->type == REPL_FILTER_NONE || filter->num_filters <= 0)
    {
      return;
    }

  if (filter->type == REPL_FILTER_INCLUDE_TBL)
    {
      p += snprintf (p, MAX ((last - p), 0), "updates only on the following tables will be applied: ");
    }
  else if (filter->type == REPL_FILTER_EXCLUDE_TBL)
    {
      p += snprintf (p, MAX ((last - p), 0), "updates on the following tables will be ignored: ");
    }

  p += snprintf (p, MAX ((last - p), 0), "[%s]", filter->list[0]);
  for (i = 1; i < filter->num_filters; i++)
    {
      p += snprintf (p, MAX (last - p, 0), ", [%s]", filter->list[i]);
    }

  er_stack_push ();
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_LA_REPL_FILTER_GENERIC, 1, buffer);
  er_stack_pop ();

  return;
}

/*
 * la_need_filter_out() - check if an item needs to be applied or not.
 *   item (in): replication item
 *   return: true when to exclude the given item for replication
 *
 */
static bool
la_need_filter_out (LA_ITEM * item)
{
  LA_REPL_FILTER *filter;
  char class_name[DB_MAX_IDENTIFIER_LENGTH];
  int len;
  bool filter_found = false;
  int i;

  filter = &la_Info.repl_filter;

  /* without a filter no item is excluded; decide it before touching the class name, which is read for every row */
  if (filter->type == REPL_FILTER_NONE)
    {
      return false;
    }

  len = strlen (item->class_name);
  /* In pt_append_name(), only "[", "]" is used. */
  if (item->class_name[0] == '[' && item->class_name[len - 1] == ']')
    {
      /*
       * e.g.  filter->list[i]:  dba.t1
       *      item->class_name: [dba.t1]
       *            class_name:  dba.t1
       */
      memcpy (class_name, item->class_name + 1, len - 2);
      class_name[len - 2] = '\0';
    }
  else
    {
      memcpy (class_name, item->class_name, len);
      class_name[len] = '\0';
    }

  if (filter->type == REPL_FILTER_NONE
      || (item->log_type == LOG_REPLICATION_STATEMENT && item->item_type != CUBRID_STMT_TRUNCATE)
      || strcasecmp (class_name, CT_SERIAL_NAME) == 0)
    {
      return false;
    }

  assert (item != NULL && class_name != NULL);

  for (i = 0; i < filter->num_filters; i++)
    {
      if (strcasecmp (filter->list[i], class_name) == 0)
	{
	  filter_found = true;
	  break;
	}
    }

  if ((filter->type == REPL_FILTER_INCLUDE_TBL && filter_found == false)
      || (filter->type == REPL_FILTER_EXCLUDE_TBL && filter_found == true))
    {
      return true;
    }

  return false;
}

/*
 * la_add_repl_filter() - add a table to filter list
 *   return: error
 *
 */
static int
la_add_repl_filter (const char *classname)
{
  LA_REPL_FILTER *filter;

  filter = &la_Info.repl_filter;

  assert (filter != NULL);
  assert (filter->list != NULL && filter->list_size > 0);

  if (classname == NULL || classname[0] == '\0')
    {
      return NO_ERROR;
    }

  if (filter->num_filters >= filter->list_size)
    {
      filter->list = (char **) realloc (filter->list, (filter->list_size + LA_NUM_REPL_FILTER) * sizeof (char *));
      if (filter->list == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, LA_NUM_REPL_FILTER);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      filter->list_size += LA_NUM_REPL_FILTER;
    }

  filter->list[filter->num_filters] = strdup (classname);

  if (filter->list[filter->num_filters] == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, strlen (classname));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  else
    {
      filter->num_filters++;
    }

  return NO_ERROR;
}

/*
 * la_create_repl_filter() - read replication filter file and setup filters
 *   return: error
 *
 */
static int
la_create_repl_filter (void)
{
  int error = NO_ERROR;
  char *filter_file;
  char filter_file_real_path[PATH_MAX];
  char buffer[LINE_MAX];
  char error_msg[LINE_MAX];
  char classname[SM_MAX_IDENTIFIER_LENGTH];
  int classname_len = 0;
  const char *dot = NULL;
  int len = 0;
  LA_REPL_FILTER *filter;
  FILE *fp;
  DB_OBJECT *class_ = NULL;

  filter = &la_Info.repl_filter;

  filter->type = (REPL_FILTER_TYPE) prm_get_integer_value (PRM_ID_HA_REPL_FILTER_TYPE);
  if (filter->type == REPL_FILTER_NONE)
    {
      return NO_ERROR;
    }

  filter_file = prm_get_string_value (PRM_ID_HA_REPL_FILTER_FILE);
  if (filter_file == NULL || filter_file[0] == '\0')
    {
      snprintf (error_msg, LINE_MAX, "no replication filter file is specified");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_REPL_FILTER_GENERIC, 1, error_msg);

      return ER_HA_LA_REPL_FILTER_GENERIC;
    }

  if (filter_file[0] != PATH_SEPARATOR)
    {
      filter_file = envvar_confdir_file (filter_file_real_path, PATH_MAX, filter_file);
    }

  fp = fopen (filter_file, "r");
  if (fp == NULL)
    {
      snprintf (error_msg, LINE_MAX, "failed to open %s", filter_file);
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_REPL_FILTER_GENERIC, 1, error_msg);

      return ER_HA_LA_REPL_FILTER_GENERIC;
    }

  filter->list = (char **) malloc (LA_NUM_REPL_FILTER * sizeof (char *));
  if (filter->list == NULL)
    {
      fclose (fp);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, LA_NUM_REPL_FILTER);

      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  filter->list_size = LA_NUM_REPL_FILTER;

  /* get filter table list */
  while (fgets ((char *) buffer, LINE_MAX, fp) != NULL)
    {
      trim (buffer);
      classname_len = strlen (buffer);
      if (classname_len > 0 && buffer[classname_len - 1] == '\n')
	{
	  buffer[classname_len - 1] = '\0';
	  classname_len--;
	}

      if (classname_len <= 0)
	{
	  continue;
	}

      len = classname_len;
      dot = strchr (buffer, '.');
      if (dot)
	{
	  /* user specified name */

	  /* user name of user specified name */
	  len = STATIC_CAST (int, dot - buffer);
	  if (len >= DB_MAX_USER_LENGTH)
	    {
	      snprintf_dots_truncate (error_msg, LINE_MAX - 1, "invalid table name %s", buffer);
	      ERROR_SET_ERROR_1ARG (error, ER_HA_LA_REPL_FILTER_GENERIC, error_msg);
	      goto error_return;
	    }

	  /* class name of user specified name */
	  len = STATIC_CAST (int, strlen (dot + 1));
	}

      if (len >= DB_MAX_IDENTIFIER_LENGTH - DB_MAX_USER_LENGTH)
	{
	  snprintf_dots_truncate (error_msg, LINE_MAX - 1, "invalid table name %s", buffer);
	  ERROR_SET_ERROR_1ARG (error, ER_HA_LA_REPL_FILTER_GENERIC, error_msg);
	  goto error_return;
	}

      sm_user_specified_name (buffer, classname, SM_MAX_IDENTIFIER_LENGTH);

      class_ = locator_find_class (classname);
      if (class_ == NULL)
	{
	  snprintf_dots_truncate (error_msg, LINE_MAX - 1, "cannot find table [%s] listed in %s", buffer, filter_file);
	  er_stack_push ();
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_REPL_FILTER_GENERIC, 1, error_msg);
	  er_stack_pop ();
	}
      else
	{
	  ws_release_user_instance (class_);
	  ws_decache (class_);
	}

      error = la_add_repl_filter (classname);
      if (error != NO_ERROR)
	{
	  goto error_return;
	}
    }

  ws_cull_mops ();

  fclose (fp);
  return NO_ERROR;

error_return:
  fclose (fp);
  la_destroy_repl_filter ();

  return error;
}

/*
 * la_destroy_repl_filter() - free memory used for replication filter
 *   return: none
 *
 */
static void
la_destroy_repl_filter (void)
{
  int i;
  LA_REPL_FILTER *filter;

  filter = &la_Info.repl_filter;

  if (filter->list_size > 0 && filter->list != NULL)
    {
      for (i = 0; i < filter->num_filters; i++)
	{
	  if (filter->list[i] != NULL)
	    {
	      free_and_init (filter->list[i]);
	    }
	}
      free_and_init (filter->list);
    }

  filter->list_size = 0;
  filter->num_filters = 0;

  return;
}

/* 
 * check_reinit_copylog() - check if the copy log is reinitialized.
 *   return: NO_ERROR or error code
 *
 * Note:
 *   In copylogdb, the 'mark_will_del' flag in the act log header is set
 *   when an error occurs during log retrieval.
 * 
 */
static int
check_reinit_copylog (void)
{
  if (la_fetch_log_hdr (&la_Info.act_log) != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (la_Info.act_log.log_hdr->mark_will_del)
    {
      la_Info.reinit_copylog = true;
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * la_coordinator_exit() - record why the apply loop is leaving
 *   reason(in): the exit path
 *   error(in): the error that ends the loop
 *
 * Note:
 *   Written as a notification, not a debug line, so it is in the error log of a release build.
 *   applylogdb used to die leaving only the er_set of the failing call, which the heartbeat
 *   restart and log rotation made hard to find afterwards; one line here names the exit and the
 *   positions the restart will resume from.
 */
static void
la_coordinator_exit (const char *reason, int error)
{
  char buffer[256];

  snprintf (buffer, sizeof (buffer),
	    "applylogdb coordinator exit: reason=%s error=%d final_lsa=%lld|%d committed_lsa=%lld|%d", reason, error,
	    (long long) la_Info.final_lsa.pageid, (int) la_Info.final_lsa.offset,
	    (long long) la_Info.committed_lsa.pageid, (int) la_Info.committed_lsa.offset);
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
}

static inline void
la_set_slave_db_name (char *dest, const char *src)
{
  const char *at = strchr (src, '@');
  size_t len;

  if (at != NULL)
    {
      len = at - src;
    }
  else
    {
      len = DB_MAX_IDENTIFIER_LENGTH;
    }

  snprintf (dest, DB_MAX_IDENTIFIER_LENGTH, "%.*s", (int) len, src);
}

static inline void
la_set_peer_host (char *dest, const char *src)
{
  const char *host = la_get_hostname_from_log_path ((char *) src);

  snprintf (dest, CUB_MAXHOSTNAMELEN, "%s", host ? host : "unknown");
}

static inline void
la_init_delay_history (int *delay_history)
{
  for (int i = 0; i < LA_NUM_DELAY_HISTORY; i++)
    {
      delay_history[i] = -1;
    }
}

/*
 * la_apply_log_file() - apply the transaction log to the slave
 *   return: int
 *   database_name: apply database
 *   log_path: log volume path for apply
 *   max_mem_size: maximum memory size
 *
 * Note:
 *      The main routine.
 *         1. Initialize
 *            . signal process
 *            . get the log file name & IO page size
 *         2. body (loop) - process the request
 *            . catch the request
 *            . if shutdown request --> process
 */
int
la_apply_log_file (const char *database_name, const char *log_path, const int max_mem_size)
{
  int error = NO_ERROR;
  int exit_error = NO_ERROR;
  LOG_HEADER final_log_hdr;
  LA_CACHE_BUFFER *log_buf = NULL;
  LOG_PAGE *pg_ptr;
  LOG_RECORD_HEADER *lrec = NULL;
  LOG_LSA old_lsa = {
    -1, -1
  };
  LOG_LSA prev_final;
  LA_TAIL_ACTION tail_action;
  struct timeval time_commit;
  int last_nxarv_num = 0;
  bool clear_owner;
  bool ended_stale;
  LOG_HEADER stale_hdr;
  int now = 0, last_eof_time = 0;
  LOG_LSA last_eof_lsa;
  int time_commit_interval;
  int delay_hist[LA_NUM_DELAY_HISTORY];
  int remove_arv_interval_in_secs;
  int max_arv_count_to_delete = 0;

  assert (database_name != NULL);
  assert (log_path != NULL);

  la_applier_need_shutdown = false;
  la_applier_stop_by_worker = false;
  la_Worker_exit_error = NO_ERROR;

  /* signal processing */
#if defined(WINDOWS)
  (void) os_set_signal_handler (SIGABRT, la_shutdown_by_signal);
  (void) os_set_signal_handler (SIGINT, la_shutdown_by_signal);
  (void) os_set_signal_handler (SIGTERM, la_shutdown_by_signal);
#else /* ! WINDOWS */
  (void) os_set_signal_handler (SIGSTOP, la_shutdown_by_signal);
  (void) os_set_signal_handler (SIGTERM, la_shutdown_by_signal);
  (void) os_set_signal_handler (SIGPIPE, SIG_IGN);
#endif /* ! WINDOWS */

  la_set_slave_db_name (la_slave_db_name, database_name);
  la_set_peer_host (la_peer_host, log_path);

  /* init la_Info */
  la_init (log_path, max_mem_size);

  error = la_coordinator_initialize_resources ();
  if (error != NO_ERROR)
    {
      la_shutdown ();
      return error;
    }

  if (prm_get_bool_value (PRM_ID_HA_SQL_LOGGING))
    {
      if (sl_init (la_slave_db_name, log_path) != NO_ERROR)
	{
	  er_stack_push ();
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "Failed to initialize SQL logger");
	  er_stack_pop ();
	}
      else
	{
	  la_enable_sql_logging = true;
	}
    }

  error =
    la_check_duplicated (la_Info.log_path, la_slave_db_name, &la_Info.log_path_lockf_vdes,
			 &la_Info.last_deleted_archive_num);
  if (error != NO_ERROR)
    {
      la_shutdown ();
      return error;
    }

  /* init cache buffer */
  la_Info.cache_pb = la_init_cache_pb ();
  if (la_Info.cache_pb == NULL)
    {
      er_log_debug (ARG_FILE_LINE, "Cannot initialize cache page buffer");
      la_shutdown ();
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* get log header info. page size. start_page id, etc */
  error = la_find_log_pagesize (&la_Info.act_log, la_Info.log_path, la_slave_db_name, true);
  if (error != NO_ERROR)
    {
      er_log_debug (ARG_FILE_LINE, "Cannot find log page size");
      la_shutdown ();
      return error;
    }

  error =
    la_init_cache_log_buffer (la_Info.cache_pb, la_Info.cache_buffer_size,
			      SIZEOF_LA_CACHE_LOG_BUFFER (la_Info.act_log.db_logpagesize));
  if (error != NO_ERROR)
    {
      er_log_debug (ARG_FILE_LINE, "Cannot initialize cache log buffer");
      la_shutdown ();
      return error;
    }

  /* get log info path */
  fileio_make_log_info_name (la_Info.loginf_path, la_Info.log_path, la_slave_db_name);

  /* get the record end the applier reported done at on the received log of a dead source */
  if (snprintf (la_Info.cut_path, sizeof (la_Info.cut_path), "%s%s%s%s", la_Info.log_path,
		FILEIO_PATH_SEPARATOR (la_Info.log_path), la_slave_db_name, LA_CUT_SUFFIX)
      >= (int) sizeof (la_Info.cut_path))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "the path of the copied log is too long");
      la_shutdown ();
      return ER_HA_GENERIC_ERROR;
    }
  la_read_cut_lsa ();

  /* get last deleted archive number */
  if (la_Info.last_deleted_archive_num == (-1))
    {
      la_Info.last_deleted_archive_num = la_find_last_deleted_arv_num ();
    }

  remove_arv_interval_in_secs = prm_get_integer_value (PRM_ID_REMOVE_LOG_ARCHIVES_INTERVAL);

  /* find out the last log applied LSA */
  error = la_get_last_ha_applied_info ();
  if (error != NO_ERROR)
    {
      er_stack_push ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "Failed to initialize _db_ha_apply_info");
      er_stack_pop ();
      la_shutdown ();
      return error;
    }

  /* the commits the previous run applied above the stored position are skipped whole by the workers (see
   * LA_APPLIED_TX_MARKER_NAME) */
  error = la_load_applied_tx_markers ();
  if (error != NO_ERROR)
    {
      er_stack_push ();
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "Failed to initialize " LA_APPLIED_TX_MARKER_NAME);
      er_stack_pop ();
      la_shutdown ();
      return error;
    }

  la_init_delay_history (delay_hist);

  time_commit_interval = prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS);

  if (prm_get_integer_value (PRM_ID_HA_REPL_FILTER_TYPE) != REPL_FILTER_NONE)
    {
      error = la_create_repl_filter ();
      if (error != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_REPL_FILTER_GENERIC, 1,
		  "failed to initialize replication filters");
	  la_shutdown ();
	  return error;
	}

      la_print_repl_filter_info ();
    }

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_STARTED, 6, la_Info.required_lsa.pageid,
	  la_Info.required_lsa.offset, la_Info.committed_lsa.pageid, la_Info.committed_lsa.offset,
	  la_Info.committed_rep_lsa.pageid, la_Info.committed_rep_lsa.offset);

  /* initialize final_lsa */
  LSA_COPY (&la_Info.committed_lsa, &la_Info.required_lsa);

  gettimeofday (&time_commit, NULL);
  last_eof_time = time (NULL);
  LSA_SET_NULL (&last_eof_lsa);
#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
  error = tde_get_data_keys ();
  if (error == NO_ERROR)
    {
      tde_Cipher.is_loaded = true;
      error = la_start_dk_sharing ();
      if (error != NO_ERROR)
	{
	  la_shutdown ();
	  return error;
	}
    }
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */

  (void) heap_get_maxslotted_reclength (la_Info.maxslotted_reclength);

  /* without the statistics rows the applier still runs; it only stores no statistics */
  {
    LA_STAT_APPLIER applier;

    la_stat_describe_applier (&applier);
    (void) la_stat_init_rows (&applier, la_update_query_execute_with_values);
  }

  er_log_debug (ARG_FILE_LINE, "la_Info.maxslotted_reclength=%d\n", la_Info.maxslotted_reclength);

  /* Start the workers only now. They size their record buffers from the page size, known only from the log
   * header read above (started earlier they would get the default 4K, and a larger record would overrun its
   * buffer). And each opens its own client connection, which must not run while this thread is still
   * querying the database during startup (_db_ha_apply_info, filters, keys): the client heap was seen
   * corrupted when the two overlapped at an applier restart. */
  error = la_start_apply_workers ();
  if (error != NO_ERROR)
    {
      la_shutdown ();
      return error;
    }

  /* start the main loop */
  do
    {
      int retry_count = 0;

      exit_error = NO_ERROR;

      /* get next LSA to be processed */
      if (la_apply_pre () == false)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	  la_coordinator_exit ("apply_pre_failed", error);
	  la_applier_need_shutdown = true;
	  break;
	}

      /* start loop for apply */
      while (!LSA_ISNULL (&la_Info.final_lsa) && la_applier_need_shutdown == false)
	{
	  /* release the page fixed on the previous iteration; every continue path comes back through here */
	  if (log_buf != NULL)
	    {
	      la_release_page_buffer (log_buf->pageid);
	      log_buf = NULL;
	    }

	  /* a slice at a time: a worker's whole commit retired here at once kept the workers waiting for tasks */
	  error = la_coordinator_collect_and_retire_some ();
	  if (error == NO_ERROR)
	    {
	      error = la_coordinator_store_requested_apply_info ();
	    }
	  if (error != NO_ERROR)
	    {
	      la_coordinator_exit ("collect_and_retire", error);
	    }
	  /* a retire shows the held record times the frontier passed; the last one leaves nothing to apply only
	   * once it is popped, after the time was looked at */
	  la_coordinator_show_applied_record_time ();
	  if (error == ER_NET_CANT_CONNECT_SERVER)
	    {
	      la_shutdown ();
	      return error;
	    }
	  else if (error == ER_HA_LA_EXCEED_MAX_MEM_SIZE)
	    {
	      la_applier_need_shutdown = true;
	      break;
	    }
	  else if (LA_IS_FLUSH_ERROR (error))
	    {
	      la_shutdown ();
	      return error;
	    }
	  else if (error == ER_TDE_CIPHER_IS_NOT_LOADED)
	    {
	      la_applier_need_shutdown = true;
	      break;
	    }
	  else if (error != NO_ERROR)
	    {
	      la_applier_need_shutdown = true;
	      break;
	    }

	  /* The page to read next and those after it may still be written by copylogdb: drop their cached copies so
	   * they are read again from disk. A page a worker still has fixed stays until the worker releases it. */
	  la_decache_page_buffers (la_Info.final_lsa.pageid, LOGPAGEID_MAX);

	  /* Workers fetch log pages under the cache mutex, and a fetch re-reads the copied log header in place and
	   * looks up archives through a shared archive header buffer. Refresh the header and look up the archives to
	   * remove under the same mutex, or a worker can see another archive's range and miss its page. */
	  pthread_mutex_lock (&la_Info.cache_pb->mutex);
	  error = check_reinit_copylog ();
	  if (error != NO_ERROR)
	    {
	      pthread_mutex_unlock (&la_Info.cache_pb->mutex);
	      la_coordinator_exit ("check_reinit_copylog", error);
	      la_applier_need_shutdown = true;
	      break;
	    }

	  if (last_nxarv_num == 0)
	    {
	      last_nxarv_num = la_Info.act_log.log_hdr->nxarv_num;
	    }

	  /* remove all that can go when a new archive is copied and, with the interval not 0, every interval: the
	   * applied position may release archives after the last one is copied */
	  if (last_nxarv_num != la_Info.act_log.log_hdr->nxarv_num
	      || (remove_arv_interval_in_secs > 0
		  && time (NULL) - la_Info.last_time_archive_deleted > remove_arv_interval_in_secs))
	    {
	      max_arv_count_to_delete = INT_MAX;
	    }

	  if (max_arv_count_to_delete > 0)
	    {
	      la_Info.last_deleted_archive_num =
		la_remove_archive_logs (la_slave_db_name, la_Info.last_deleted_archive_num,
					la_Info.act_log.log_hdr->nxarv_num, max_arv_count_to_delete);
	      if (la_Info.last_deleted_archive_num >= 0)
		{
		  (void) la_update_last_deleted_arv_num (la_Info.log_path_lockf_vdes, la_Info.last_deleted_archive_num);
		}
	      last_nxarv_num = la_Info.act_log.log_hdr->nxarv_num;

	      la_Info.last_time_archive_deleted = time (NULL);
	      max_arv_count_to_delete = 0;
	    }

	  memcpy ((void *) &final_log_hdr, la_Info.act_log.log_hdr, sizeof (LOG_HEADER));
	  pthread_mutex_unlock (&la_Info.cache_pb->mutex);

	  /* the received pages are all the applier gets only when cub_master declared the source lost and heartbeat
	   * fails over to the local server (la_is_received_log_end ()). one verdict for the whole loop */
	  la_refresh_ha_verdict ();
	  la_check_lost_source (&final_log_hdr);

	  if (prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_LOG_WAIT_TIME_IN_SECS) >= 0)
	    {
	      if (final_log_hdr.ha_server_state == HA_SERVER_STATE_DEAD && last_eof_lsa == final_log_hdr.eof_lsa)
		{
		  now = time (NULL);
		  assert_release (now >= last_eof_time);

		  /* the lock is released only when nothing dispatched is still running; otherwise another applier
		   * could write while this one still applies */
		  if ((now - last_eof_time) >= prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_LOG_WAIT_TIME_IN_SECS)
		      && la_coordinator_drain_complete ())
		    {
		      clear_owner = true;
		      error = la_unlock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, clear_owner, NULL, NULL);
		      assert_release (error == NO_ERROR);
		    }
		}
	      else
		{
		  last_eof_time = time (NULL);
		}

	      last_eof_lsa = final_log_hdr.eof_lsa;
	    }

	  /* a stale done is taken back before anything is applied */
	  if (la_needs_recovering (&final_log_hdr))
	    {
	      error = la_notify_recovering (&final_log_hdr);
	      if (error != NO_ERROR)
		{
		  la_coordinator_exit ("notify_recovering", error);
		  la_applier_need_shutdown = true;
		  break;
		}
	    }

	  la_unlock_dbname_at_cut ();

	  /* check log hdr's master state. releasing the dbname lock here sleeps a minute: after a done that kept a cut,
	   * it waits until the local server is seen active (la_check_lost_source () asks it once a second) */
	  if (la_Info.apply_state == HA_LOG_APPLIER_STATE_DONE
	      && (final_log_hdr.ha_server_state != HA_SERVER_STATE_ACTIVE)
	      && (final_log_hdr.ha_server_state != HA_SERVER_STATE_TO_BE_STANDBY) && !la_is_cut_active_pending ())
	    {
	      /* if there's no replication log to be applied, we should release dbname lock */
	      clear_owner = true;
	      error =
		la_unlock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, clear_owner, &stale_hdr, &ended_stale);
	      assert_release (error == NO_ERROR);

	      /* take the done back on the header that showed it stale, before the apply info is saved */
	      if (ended_stale)
		{
		  error = la_notify_recovering (&stale_hdr);
		  if (error != NO_ERROR)
		    {
		      la_coordinator_exit ("notify_recovering", error);
		      la_applier_need_shutdown = true;
		      break;
		    }
		}

	      if (final_log_hdr.ha_server_state != HA_SERVER_STATE_DEAD)
		{
		  LOG_LSA frontier;

		  LSA_COPY (&la_Info.committed_lsa, &la_Info.final_lsa);
		  /* committed_lsa never passes the frontier: parked or running tasks may remain behind it */
		  if (la_gate_get_frontier (&frontier) && LSA_GT (&la_Info.committed_lsa, &frontier))
		    {
		      LSA_COPY (&la_Info.committed_lsa, &frontier);
		    }
		}

	      if (LSA_GE (&la_Info.final_lsa, &la_Info.committed_lsa))
		{
		  er_log_debug (ARG_FILE_LINE, "lowest required page id is %lld",
				(long long int) la_Info.committed_lsa.pageid);

		  error = la_log_commit (false);
		  if (ER_IS_SERVER_DOWN_ERROR (error) || LA_IS_FLUSH_ERROR (error))
		    {
		      la_coordinator_exit ("log_commit", error);
		      la_shutdown ();
		      return error;
		    }
		}

	      la_Info.apply_state = HA_LOG_APPLIER_STATE_RECOVERING;

	      if (!ended_stale)
		{
		  LA_SLEEP (1, 0);
		}
	      continue;
	    }

	  if (final_log_hdr.eof_lsa.load ().pageid < la_Info.final_lsa.pageid)
	    {
	      /* no new page yet; wait as the caught-up branch at the end of this loop does */
	      la_coordinator_wait_caught_up ();
	      continue;
	    }

	  /* get the target page from log */
	  log_buf = la_get_page_buffer (la_Info.final_lsa.pageid, &error);
	  LSA_COPY (&old_lsa, &la_Info.final_lsa);

	  if (log_buf == NULL)
	    {
	      if (error != NO_ERROR)
		{
		  la_shutdown ();
		  return error;
		}
	      if (la_applier_need_shutdown == true)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, la_Info.final_lsa.pageid);
		  error = ER_LOG_PAGE_CORRUPTED;
		  la_coordinator_exit ("get_page_buffer", error);
		  break;
		}

	      /* it can be happend when log file is not synced yet */
	      if (final_log_hdr.ha_file_status != LOG_HA_FILESTAT_SYNCHRONIZED)
		{
		  /* the applier may wait here past the end of the received log of a lost source, for the page after
		   * it: decide again the done la_change_state () did not report, or held for the workers. they are
		   * asked to commit and all they report is retired, as at a role change below */
		  if (la_Info.done_deferred)
		    {
		      la_task_queue_request_commit ();
		      error = la_coordinator_collect_and_retire ();
		      if (error != NO_ERROR)
			{
			  la_coordinator_exit ("done_deferred_collect_and_retire", error);
			  la_applier_need_shutdown = true;
			  break;
			}
		    }
		  /* the last received record ends its page: the next one is on a page that never arrives, so no record
		   * end is read here, and this is it. la_change_state () returns at once if nothing changed */
		  const bool is_received_end = la_is_received_log_end (&final_log_hdr)
		    && final_log_hdr.append_lsa.load ().pageid < la_Info.final_lsa.pageid
		    && !la_record_end_is_stale (&final_log_hdr);

		  if (is_received_end)
		    {
		      la_Info.is_end_of_record = true;
		    }
		  if (is_received_end || la_Info.done_deferred || la_Info.is_state_recheck_needed)
		    {
		      error = la_change_state ();
		      if (ER_IS_SERVER_DOWN_ERROR (error) || LA_IS_FLUSH_ERROR (error))
			{
			  la_shutdown ();
			  return error;
			}
		      else if (error != NO_ERROR)
			{
			  la_coordinator_exit ("change_state", error);
			  la_applier_need_shutdown = true;
			  break;
			}
		    }
		  /* the check of the local server at the end of this loop is not reached from here: without it, the
		   * applier would not see the local server restart, and the new one would wait for its done */
		  const int check_error = la_check_time_commit (&time_commit, time_commit_interval);
		  if (ER_IS_SERVER_DOWN_ERROR (check_error) || LA_IS_FLUSH_ERROR (check_error))
		    {
		      la_shutdown ();
		      return check_error;
		    }
		  er_log_debug (ARG_FILE_LINE, "requested pageid (%lld) is not yet exist",
				(long long int) la_Info.final_lsa.pageid);
		  if (la_Info.done_deferred)
		    {
		      /* a finished task wakes the wait at once */
		      (void) la_result_queue_wait_for_result (100);
		    }
		  else
		    {
		      usleep (300 * 1000);
		    }
		  continue;
		}
	      /* request page is greater then append_lsa.(in log_header) */
	      else if (final_log_hdr.append_lsa.load ().pageid < la_Info.final_lsa.pageid)
		{
		  er_log_debug (ARG_FILE_LINE,
				"requested pageid (%lld) is greater than append_las.pageid (%lld) in log header",
				(long long int) la_Info.final_lsa.pageid,
				(long long int) final_log_hdr.append_lsa.load ().pageid);
		  la_coordinator_wait_caught_up ();
		  continue;
		}

	      er_log_debug (ARG_FILE_LINE, "requested pageid (%lld) may be corrupted ",
			    (long long int) la_Info.final_lsa.pageid);

	      if (retry_count++ < LA_GET_PAGE_RETRY_COUNT)
		{
		  er_log_debug (ARG_FILE_LINE, "but retry again... (pageid %lld)",
				(long long int) la_Info.final_lsa.pageid);
		  usleep (300 * 1000 + (retry_count * 100));
		  continue;
		}

	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, la_Info.final_lsa.pageid);
	      error = ER_LOG_PAGE_CORRUPTED;
	      la_coordinator_exit ("get_page_buffer_retry", error);
	      la_applier_need_shutdown = true;
	      break;
	    }
	  else
	    {
	      retry_count = 0;
	    }

	  /* check it and verify it */
	  if (log_buf->logpage.hdr.logical_pageid == la_Info.final_lsa.pageid)
	    {
	      if (log_buf->logpage.hdr.offset < 0)
		{
		  /* read the header before the buffer is released; it may be reused right after */
		  const LOG_PAGEID invalid_pageid = log_buf->logpage.hdr.logical_pageid;
		  const PGLENGTH invalid_offset = log_buf->logpage.hdr.offset;

		  la_invalidate_page_buffer (log_buf);
		  log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
		  int next_page_exists = LA_PAGE_DOESNOT_EXIST;
		  if ((final_log_hdr.ha_file_status == LOG_HA_FILESTAT_SYNCHRONIZED)
		      && ((la_Info.final_lsa.pageid + 1) <= final_log_hdr.eof_lsa.load ().pageid))
		    {
		      next_page_exists = la_does_page_exist (la_Info.final_lsa.pageid + 1);
		      if (next_page_exists < 0)
			{
			  error = next_page_exists;
			  la_shutdown ();
			  return error;
			}
		    }
		  if (next_page_exists != LA_PAGE_DOESNOT_EXIST)
		    {
		      const LOG_LSA hdr_append_lsa = final_log_hdr.append_lsa;

		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_INVALID_REPL_LOG_PAGEID_OFFSET, 10,
			      invalid_pageid, invalid_offset, la_Info.final_lsa.pageid, la_Info.final_lsa.offset,
			      hdr_append_lsa.pageid, hdr_append_lsa.offset,
			      final_log_hdr.eof_lsa.load ().pageid, final_log_hdr.eof_lsa.load ().offset,
			      final_log_hdr.ha_file_status, la_Info.is_end_of_record);

		      /* make sure to target page does not exist */
		      int page_exists = la_does_page_exist (la_Info.final_lsa.pageid);
		      if (page_exists < 0)
			{
			  error = page_exists;
			  la_shutdown ();
			  return error;
			}
		      if (page_exists == LA_PAGE_DOESNOT_EXIST
			  && la_Info.final_lsa.pageid < final_log_hdr.eof_lsa.load ().pageid)
			{
			  er_log_debug (ARG_FILE_LINE, "skip this page (pageid=%lld/%lld/%lld)",
					(long long int) la_Info.final_lsa.pageid,
					(long long int) final_log_hdr.eof_lsa.load ().pageid,
					(long long int) final_log_hdr.append_lsa.load ().pageid);
			  /* skip it */
			  la_Info.final_lsa.pageid++;
			  la_Info.final_lsa.offset = 0;
			  continue;
			}
		    }

#if defined (LA_VERBOSE_DEBUG)
		  er_log_debug (ARG_FILE_LINE, "refetch this page... (pageid=%lld/%lld/%lld)",
				(long long int) la_Info.final_lsa.pageid,
				(long long int) final_log_hdr.eof_lsa.load ().pageid,
				(long long int) final_log_hdr.append_lsa.load ().pageid);
#endif
		  /* wait a moment and retry it; a finished task may release parked work meanwhile */
		  la_coordinator_wait_caught_up ();
		  continue;
		}
	      else
		{
		  /* we get valid page */
		}
	    }
	  else
	    {
	      const LOG_LSA hdr_append_lsa = final_log_hdr.append_lsa;

	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_INVALID_REPL_LOG_PAGEID_OFFSET, 10,
		      log_buf->logpage.hdr.logical_pageid, log_buf->logpage.hdr.offset, la_Info.final_lsa.pageid,
		      la_Info.final_lsa.offset, hdr_append_lsa.pageid, hdr_append_lsa.offset,
		      final_log_hdr.eof_lsa.load ().pageid, final_log_hdr.eof_lsa.load ().offset,
		      final_log_hdr.ha_file_status, la_Info.is_end_of_record);

	      la_invalidate_page_buffer (log_buf);
	      log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
	      /* TODO: continue? error ? just sleep and continue? */
	      usleep (100 * 1000);

	      continue;
	    }

	  /* apply it */
	  LSA_SET_NULL (&prev_final);
	  pg_ptr = &(log_buf->logpage);

	  while (la_Info.final_lsa.pageid == log_buf->pageid && la_applier_need_shutdown == false)
	    {
	      /* adjust the offset when the offset is 0. If we read final log record from the archive, we don't know
	       * the exact offset of the next record, In this case, we set the offset as 0, increase the pageid. So,
	       * before getting the log record, check the offset and adjust it */
	      if ((la_Info.final_lsa.offset == 0) || (la_Info.final_lsa.offset == NULL_OFFSET))
		{
		  la_Info.final_lsa.offset = log_buf->logpage.hdr.offset;
		}

	      /* check for end of log */
	      if (la_Info.final_lsa > final_log_hdr.eof_lsa)
		{
#if defined (LA_VERBOSE_DEBUG)
		  const LOG_LSA hdr_append_lsa = final_log_hdr.append_lsa;

		  er_log_debug (ARG_FILE_LINE,
				"this page is grater than eof_lsa. (%lld|%d) > eof (%lld|%d). appended (%lld|%d)",
				(long long int) la_Info.final_lsa.pageid, la_Info.final_lsa.offset,
				(long long int) final_log_hdr.eof_lsa.load ().pageid,
				final_log_hdr.eof_lsa.load ().offset, (long long int) hdr_append_lsa.pageid,
				hdr_append_lsa.offset);
#endif
		  la_Info.is_end_of_record = true;
		  /* it should be refetched and release later */
		  la_invalidate_page_buffer (log_buf);
		  log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
		  break;
		}
	      else if (la_Info.final_lsa > final_log_hdr.append_lsa.load ()
		       && !(la_is_received_log_end (&final_log_hdr)
			    && la_Info.final_lsa.pageid == final_log_hdr.append_lsa.load ().pageid))
		{
		  /* the append page itself was received whole (it is short of the source's eof). when the source is
		   * dead, its records whose next record starts in it are applied: the forw_lsa check below stops at
		   * the first one whose next record starts past it */
		  if (la_is_received_log_end (&final_log_hdr))
		    {
		      la_Info.is_end_of_record = true;
		    }
		  la_invalidate_page_buffer (log_buf);
		  log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
		  break;
		}

	      lrec = LOG_GET_LOG_RECORD_HEADER (pg_ptr, &la_Info.final_lsa);

	      if (!LSA_ISNULL (&prev_final) && !LSA_EQ (&prev_final, &lrec->back_lsa))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, la_Info.final_lsa.pageid);
		  error = ER_LOG_PAGE_CORRUPTED;
		  la_shutdown ();
		  return error;
		}

	      if (la_Info.final_lsa == final_log_hdr.eof_lsa && lrec->type != LOG_END_OF_LOG)
		{
		  la_Info.is_end_of_record = true;
		  la_invalidate_page_buffer (log_buf);
		  log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
		  break;
		}

	      /* a record that runs past the received pages: la_get_page () would wait in a loop for the next page,
	       * which never arrives from a dead source. a record whose next record starts at the beginning of the
	       * page after the append page ends in the append page: it is received whole when the source is dead */
	      if (final_log_hdr.ha_file_status != LOG_HA_FILESTAT_SYNCHRONIZED
		  && lrec->forw_lsa.pageid > final_log_hdr.append_lsa.load ().pageid
		  && !(la_is_received_log_end (&final_log_hdr)
		       && lrec->forw_lsa.pageid == final_log_hdr.append_lsa.load ().pageid + 1
		       && lrec->forw_lsa.offset == 0))
		{
		  if (la_is_received_log_end (&final_log_hdr))
		    {
		      la_Info.is_end_of_record = true;
		    }
		  la_invalidate_page_buffer (log_buf);
		  log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
		  break;
		}

	      /* the records a dead source wrote past where the local server failed over from */
	      tail_action = la_skip_tail_record (lrec, pg_ptr);
	      if (tail_action == LA_TAIL_RETRY || tail_action == LA_TAIL_HALT)
		{
		  /* records follow: the end the cut was made at is not the end any more */
		  la_Info.is_end_of_record = false;
		  if (tail_action == LA_TAIL_RETRY)
		    {
		      error = la_report_cut_done_again ();
		    }
		  la_invalidate_page_buffer (log_buf);
		  log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
		  if (ER_IS_SERVER_DOWN_ERROR (error) || LA_IS_FLUSH_ERROR (error))
		    {
		      la_shutdown ();
		      return error;
		    }
		  else if (error != NO_ERROR)
		    {
		      la_coordinator_exit ("report_cut_done_again", error);
		      la_applier_need_shutdown = true;
		    }
		  break;
		}
	      else if (tail_action == LA_TAIL_SKIP)
		{
		  /* a state record that crosses pages fixed the next one */
		  la_release_pinned_page_buffers (log_buf);

		  /* a record is skipped by its forw_lsa: it is checked as after a record is processed */
		  if (!LSA_ISNULL (&lrec->forw_lsa) && LSA_GT (&la_Info.final_lsa, &lrec->forw_lsa))
		    {
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, la_Info.final_lsa.pageid);
		      error = ER_LOG_PAGE_CORRUPTED;
		      la_shutdown ();
		      return error;
		    }
		  la_Info.is_end_of_record = false;
		  LSA_COPY (&prev_final, &la_Info.final_lsa);
		  LSA_COPY (&la_Info.final_lsa, &lrec->forw_lsa);
		  continue;
		}

	      /* process the log record */
	      error = la_log_record_process (lrec, &la_Info.final_lsa, pg_ptr);

	      /* the record is processed; drop the fixes it took on following pages but keep the current one */
	      la_release_pinned_page_buffers (log_buf);

	      if (error != NO_ERROR)
		{
		  if (ER_IS_SERVER_DOWN_ERROR (error))
		    {
		      la_coordinator_exit ("log_record_process_server_down", error);
		      la_shutdown ();
		      return ER_NET_CANT_CONNECT_SERVER;
		    }
		  else if (error == ER_HA_LA_EXCEED_MAX_MEM_SIZE)
		    {
		      la_coordinator_exit ("log_record_process_exceed_max_mem", error);
		      la_applier_need_shutdown = true;
		      break;
		    }
		  else if (error == ER_OUT_OF_VIRTUAL_MEMORY)
		    {
		      la_coordinator_exit ("log_record_process_out_of_memory", error);
		      la_shutdown ();
		      return error;
		    }
		  else if (LA_IS_RESTART_ERROR (error))
		    {
		      la_coordinator_exit ("log_record_process_flush_error", error);
		      la_shutdown ();
		      return error;
		    }

		  if (error == ER_LOG_PAGE_CORRUPTED)
		    {
		      if (la_applier_need_shutdown == true)
			{
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, la_Info.final_lsa.pageid);
			  error = ER_LOG_PAGE_CORRUPTED;
			}
		      else
			{
			  /* it should be refetched and release later */
			  la_invalidate_page_buffer (log_buf);
			  log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
			}
		    }

		  if (la_applier_need_shutdown == true)
		    {
		      la_coordinator_exit ("log_record_process", error);
		    }
		  break;
		}

	      if (!LSA_ISNULL (&lrec->forw_lsa) && LSA_GT (&la_Info.final_lsa, &lrec->forw_lsa))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, la_Info.final_lsa.pageid);
		  error = ER_LOG_PAGE_CORRUPTED;
		  la_shutdown ();
		  return error;
		}

	      /* set the prev/next record */
	      LSA_COPY (&prev_final, &la_Info.final_lsa);
	      LSA_COPY (&la_Info.final_lsa, &lrec->forw_lsa);
	    }

	  /* the last record applied ended the append page: the pages after it never arrive from a dead source */
	  if (la_is_received_log_end (&final_log_hdr)
	      && la_Info.final_lsa.pageid > final_log_hdr.append_lsa.load ().pageid)
	    {
	      la_Info.is_end_of_record = true;
	    }

	  /* a record that stops the applier keeps its error, as the checks below assign over it. A stop a worker asked
	   * for returns the worker's error below instead. */
	  if (error != NO_ERROR && la_applier_need_shutdown == true && la_applier_stop_by_worker == false)
	    {
	      exit_error = error;
	    }

	  /* commit */
	  la_get_adaptive_time_commit_interval (&time_commit_interval, delay_hist);
	  /* the workers commit the replicated changes at the interval the serial applier would commit at */
	  la_worker_set_commit_interval (time_commit_interval);

	  error = la_check_time_commit (&time_commit, time_commit_interval);
	  if (error != NO_ERROR)
	    {
	      if (ER_IS_SERVER_DOWN_ERROR (error) || LA_IS_FLUSH_ERROR (error))
		{
		  la_shutdown ();
		  return error;

		}
	    }

	  error = la_check_mem_size ();
	  if (error == ER_HA_LA_EXCEED_MAX_MEM_SIZE)
	    {
	      la_coordinator_exit ("check_mem_size", error);
	      la_applier_need_shutdown = true;
	      break;
	    }

	  if (la_Info.is_end_of_record == true && la_record_end_is_stale (&final_log_hdr))
	    {
	      const LOG_LSA eof_lsa = la_Info.act_log.log_hdr->eof_lsa;

	      er_log_debug (ARG_FILE_LINE, "record end %lld|%d is short of the copied log eof %lld|%d",
			    LSA_AS_ARGS (&la_Info.final_lsa), LSA_AS_ARGS (&eof_lsa));
	      la_Info.is_end_of_record = false;
	    }

	  /* check and change state */
	  error = la_change_state ();
	  if (ER_IS_SERVER_DOWN_ERROR (error) || LA_IS_FLUSH_ERROR (error))
	    {
	      la_shutdown ();
	      return error;
	    }
	  else if (error != NO_ERROR)
	    {
	      la_coordinator_exit ("change_state", error);
	      la_applier_need_shutdown = true;
	      break;
	    }

	  if (la_Info.final_lsa.pageid >= final_log_hdr.eof_lsa.load ().pageid
	      || la_Info.final_lsa.pageid >= final_log_hdr.append_lsa.load ().pageid
	      || la_Info.is_end_of_record == true)
	    {
	      /* it should be refetched and release */
	      la_invalidate_page_buffer (log_buf);
	      log_buf = NULL;	/* invalidate reclaimed this buffer; skip the paired release */
	    }

	  /* as above, the lock waits for the dispatched tasks; the role change is acted on once they finish */
	  if (la_Info.is_role_changed == true && !la_coordinator_drain_complete ())
	    {
	      /* The serial applier commits at the state record and moves on. Here the workers hold what they applied
	       * in their open transactions to the end of the commit interval, and nothing else collects their results
	       * while the record is read again, so the role change would wait that long. Ask them to commit and retire
	       * what they report. */
	      la_task_queue_request_commit ();
	      error = la_coordinator_collect_and_retire ();
	      if (error != NO_ERROR)
		{
		  la_coordinator_exit ("role_change_collect_and_retire", error);
		  la_applier_need_shutdown = true;
		  break;
		}
	    }
	  if (la_Info.is_role_changed == true && la_coordinator_drain_complete ())
	    {
	      /* everything read is applied: no record time is left held */
	      la_coordinator_show_applied_record_time ();
	      clear_owner = true;
	      error = la_unlock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, clear_owner, NULL, NULL);
	      assert_release (error == NO_ERROR);
	    }

	  /* there is no something new */
	  if (LSA_EQ (&old_lsa, &la_Info.final_lsa))
	    {
	      /* caught up with the log: wait for a worker result instead of sleeping, so a finished task wakes the
	       * loop at once and parked tasks behind it are released */
	      la_coordinator_wait_caught_up ();
	      continue;
	    }
	}			/* while (!LSA_ISNULL (&la_Info.final_lsa) && la_applier_need_shutdown == false) */

      /* the middle loop left through a break, so its last fixed page is still held */
      if (log_buf != NULL)
	{
	  la_release_page_buffer (log_buf->pageid);
	  log_buf = NULL;
	}
      la_release_pinned_page_buffers (NULL);

      /* the error the middle loop left with is the cause of the stop: the collection below must not replace it */
      if (exit_error == NO_ERROR)
	{
	  exit_error = error;
	}
      error = la_coordinator_collect_and_retire ();
      if (error != NO_ERROR)
	{
	  la_coordinator_exit ("final_collect_and_retire", error);
	  if (exit_error == NO_ERROR && (ER_IS_SERVER_DOWN_ERROR (error) || LA_IS_FLUSH_ERROR (error)))
	    {
	      la_shutdown ();
	      return error;
	    }
	  if (exit_error == NO_ERROR)
	    {
	      exit_error = error;
	    }
	  la_applier_need_shutdown = true;
	}
      /* a pass that ends without stopping starts the next one clean */
      error = la_applier_need_shutdown ? exit_error : NO_ERROR;
    }
  while (la_applier_need_shutdown == false);

  /* stopped by a signal, not by a worker's error: end as develop does, with success. A wait of the coordinator
   * (the budget, a commit-order slot, room in the pending list) returns ER_FAILED when the signal comes in it, and
   * that is not a failure of applylogdb. */
  if (la_applier_shutdown_by_signal && !la_applier_stop_by_worker)
    {
      error = NO_ERROR;
    }

  /* stopped by a worker's error and by nothing before it: return that error, so applylogdb does not exit with
   * success and util_cs connects again when it is a server error or ER_LC_PARTIALLY_FAILED_TO_FLUSH (a deadlock
   * victim included, see la_flush_repl_items); other errors end the process for the heartbeat to restart it */
  if (error == NO_ERROR)
    {
      error = la_Worker_exit_error;
    }

  if (la_Info.reinit_copylog == false)
    {
      /* the statistics are stored at most once a second; store the last of them with the final position */
      (void) la_coordinator_commit_apply_info (true);
    }

  if (la_Info.reinit_copylog == true)
    {
      char error_str[LINE_MAX];

      /* a worker still running could commit a marker of the old stream after the markers are deleted */
      la_stop_apply_workers ();
      error = la_delete_ha_apply_info ();
      if (error != NO_ERROR)
	{
	  la_shutdown ();
	  return error;
	}
      (void) la_update_last_deleted_arv_num (la_Info.log_path_lockf_vdes, -1);
      (void) la_unlink_cut_file ();

      la_Info.reinit_copylog = false;

      sprintf (error_str,
	       "Replication logs and catalog have been reinitialized due to rebuilt database on the peer node");

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, error_str);
      error = ER_HA_GENERIC_ERROR;

      LA_SLEEP (10, 0);
    }

  la_shutdown ();

#if !defined(WINDOWS)
  if (hb_Proc_shutdown == true)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HB_PROCESS_EVENT, 2,
	      "Disconnected with the cub_master and will shut itself down", "");
    }
#endif /* ! WINDOWS */

  if (la_applier_shutdown_by_signal == true)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_STOPPED_BY_SIGNAL, 0);
      error = ER_HA_LA_STOPPED_BY_SIGNAL;
    }

  return error;
}

/*
 * la_delay_replica () - honor replica delay and time bound without stalling earlier tasks
 *   eot_time(in): master COMMIT time of the next task
 *   return: NO_ERROR or an error code
 */
static int
la_delay_replica (time_t eot_time)
{
  int error = NO_ERROR;
  static int ha_mode = -1;
  static int replica_delay = -1;
  static time_t replica_time_bound = -1;
  static char *replica_time_bound_str = (char *) -1;
  char buffer[LINE_MAX];

  if (ha_mode < HA_MODE_OFF)
    {
      ha_mode = prm_get_integer_value (PRM_ID_HA_MODE);
    }

  if (replica_delay < 0)
    {
      replica_delay = prm_get_integer_value (PRM_ID_HA_REPLICA_DELAY_IN_SECS);
    }

  if (replica_time_bound_str == (void *) -1)
    {
      replica_time_bound_str = prm_get_string_value (PRM_ID_HA_REPLICA_TIME_BOUND);
    }

  if (ha_mode == HA_MODE_REPLICA)
    {
      if (replica_time_bound_str != NULL)
	{
	  if (replica_time_bound == -1)
	    {
	      replica_time_bound = util_str_to_time_since_epoch (replica_time_bound_str);
	      assert (replica_time_bound != 0);
	    }

	  if (eot_time >= replica_time_bound)
	    {
	      error = la_coordinator_drain ();
	      if (error != NO_ERROR)
		{
		  return error;
		}

	      error = la_log_commit (true);
	      if (error != NO_ERROR)
		{
		  return error;
		}

	      snprintf (buffer, sizeof (buffer),
			"applylogdb paused since it reached a log record committed on master at %s or later.\n"
			"Adjust or remove %s and restart applylogdb to resume", replica_time_bound_str,
			prm_get_name (PRM_ID_HA_REPLICA_TIME_BOUND));
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

	      /* This COMMIT is outside the bound; a signal must not let it fall through to submission. */
	      while (!la_applier_need_shutdown)
		{
		  /* the store above may have failed, and the main loop does not run while this waits */
		  error = la_coordinator_store_requested_apply_info ();
		  if (error != NO_ERROR)
		    {
		      return error;
		    }
		  LA_SLEEP (0, 100 * 1000);
		}
	      return ER_INTERRUPTED;
	    }
	}
      else if (replica_delay > 0)
	{
	  while ((time (NULL) - eot_time) < replica_delay)
	    {
	      if (la_applier_need_shutdown)
		{
		  return ER_INTERRUPTED;
		}
	      error = la_coordinator_collect_and_retire ();
	      if (error == NO_ERROR)
		{
		  error = la_coordinator_store_requested_apply_info ();
		}
	      if (error != NO_ERROR)
		{
		  return error;
		}
	      (void) la_result_queue_wait_for_result (100);
	    }
	}
    }

  return NO_ERROR;
}

#if defined(CS_MODE)
static const char *
la_repl_filter_type_string (REPL_FILTER_TYPE type)
{
  switch (type)
    {
    case REPL_FILTER_NONE:
      return "REPL_FILTER_NONE";
    case REPL_FILTER_INCLUDE_TBL:
      return "REPL_FILTER_INCLUDE_TBL";
    case REPL_FILTER_EXCLUDE_TBL:
      return "REPL_FILTER_EXCLUDE_TBL";
    default:
      return "UNKNOWN";
    }
}

static void
la_count_repl_lists (const LA_INFO * info, int *active_repl_count, int *long_repl_count, int *active_repl_item_count)
{
  *active_repl_count = 0;
  *long_repl_count = 0;
  *active_repl_item_count = 0;

  if (info->repl_lists == NULL || info->repl_cnt <= 0)
    {
      return;
    }

  for (int i = 0; i < info->repl_cnt; i++)
    {
      LA_APPLY *apply = info->repl_lists[i];

      if (apply == NULL)
	{
	  continue;
	}

      if (apply->tranid != 0 || apply->num_items > 0)
	{
	  (*active_repl_count)++;
	  *active_repl_item_count += apply->num_items;
	}

      if (apply->is_long_trans)
	{
	  (*long_repl_count)++;
	}
    }
}

static void
la_dump_repl_filter (FILE * out, const LA_REPL_FILTER * filter, int indent)
{
  int filter_count;

  if (filter == NULL)
    {
      fprintf (out, "%*s\"repl_filter\": null", indent, "");
      return;
    }

  filter_count = filter->num_filters;
  if (filter_count < 0)
    {
      filter_count = 0;
    }
  if (filter->list_size >= 0 && filter_count > filter->list_size)
    {
      filter_count = filter->list_size;
    }
  if (filter->list == NULL)
    {
      filter_count = 0;
    }

  fprintf (out, "%*s\"repl_filter\": {\n", indent, "");
  fprintf (out, "%*s\"type\": ", indent + 2, "");
  logwr_dump_json_string_value (out, la_repl_filter_type_string (filter->type));
  fprintf (out, ",\n");
  fprintf (out, "%*s\"list_size\": %d,\n", indent + 2, "", filter->list_size);
  fprintf (out, "%*s\"num_filters\": %d,\n", indent + 2, "", filter->num_filters);
  fprintf (out, "%*s\"filters\": [\n", indent + 2, "");
  for (int i = 0; i < filter_count; i++)
    {
      fprintf (out, "%*s", indent + 4, "");
      logwr_dump_json_string_value (out, filter->list[i]);
      fprintf (out, "%s\n", (i + 1 < filter_count) ? "," : "");
    }
  fprintf (out, "%*s]\n", indent + 2, "");
  fprintf (out, "%*s}", indent, "");
}

void
la_dump_la_info (FILE * out)
{
  int indent = 2;
  LA_INFO *info = &la_Info;
  time_t now = time (NULL);
  long delay_seconds;
  long long apply_gap_pages;
  long long commit_gap_pages;
  long long required_gap_pages;
  int active_repl_count;
  int long_repl_count;
  int active_repl_item_count;

  if (out == NULL)
    {
      out = stdout;
    }

  delay_seconds =
    (info->log_record_time > 0 && now >= info->log_record_time) ? (long) (now - info->log_record_time) : -1;
  apply_gap_pages =
    (info->append_lsa.pageid != NULL_PAGEID && info->final_lsa.pageid != NULL_PAGEID)
    ? (long long) (info->append_lsa.pageid - info->final_lsa.pageid) : -1;
  commit_gap_pages =
    (info->final_lsa.pageid != NULL_PAGEID && info->committed_lsa.pageid != NULL_PAGEID)
    ? (long long) (info->final_lsa.pageid - info->committed_lsa.pageid) : -1;
  required_gap_pages =
    (info->append_lsa.pageid != NULL_PAGEID && info->required_lsa.pageid != NULL_PAGEID)
    ? (long long) (info->append_lsa.pageid - info->required_lsa.pageid) : -1;
  la_count_repl_lists (info, &active_repl_count, &long_repl_count, &active_repl_item_count);

  const char *apply_state = NULL;
  switch (info->apply_state)
    {
    case HA_LOG_APPLIER_STATE_NA:
      apply_state = "HA_LOG_APPLIER_STATE_NA";
      break;
    case HA_LOG_APPLIER_STATE_UNREGISTERED:
      apply_state = "HA_LOG_APPLIER_STATE_UNREGISTERED";
      break;
    case HA_LOG_APPLIER_STATE_RECOVERING:
      apply_state = "HA_LOG_APPLIER_STATE_RECOVERING";
      break;
    case HA_LOG_APPLIER_STATE_WORKING:
      apply_state = "HA_LOG_APPLIER_STATE_WORKING";
      break;
    case HA_LOG_APPLIER_STATE_DONE:
      apply_state = "HA_LOG_APPLIER_STATE_DONE";
      break;
    case HA_LOG_APPLIER_STATE_ERROR:
      apply_state = "HA_LOG_APPLIER_STATE_ERROR";
      break;
    default:
      apply_state = "UNKNOWN";
    }

  const char *last_file_state = NULL;
  switch (info->last_file_state)
    {
    case LOG_HA_FILESTAT_CLEAR:
      last_file_state = "LOG_HA_FILESTAT_CLEAR";
      break;
    case LOG_HA_FILESTAT_ARCHIVED:
      last_file_state = "LOG_HA_FILESTAT_ARCHIVED";
      break;
    case LOG_HA_FILESTAT_SYNCHRONIZED:
      last_file_state = "LOG_HA_FILESTAT_SYNCHRONIZED";
      break;
    default:
      last_file_state = "UNKNOWN";
    }

  const char *last_server_state = NULL;
  switch (info->last_server_state)
    {
    case HA_SERVER_STATE_NA:
      last_server_state = "HA_SERVER_STATE_NA";
      break;
    case HA_SERVER_STATE_IDLE:
      last_server_state = "HA_SERVER_STATE_IDLE";
      break;
    case HA_SERVER_STATE_ACTIVE:
      last_server_state = "HA_SERVER_STATE_ACTIVE";
      break;
    case HA_SERVER_STATE_TO_BE_ACTIVE:
      last_server_state = "HA_SERVER_STATE_TO_BE_ACTIVE";
      break;
    case HA_SERVER_STATE_STANDBY:
      last_server_state = "HA_SERVER_STATE_STANDBY";
      break;
    case HA_SERVER_STATE_TO_BE_STANDBY:
      last_server_state = "HA_SERVER_STATE_TO_BE_STANDBY";
      break;
    case HA_SERVER_STATE_MAINTENANCE:
      last_server_state = "HA_SERVER_STATE_MAINTENANCE";
      break;
    case HA_SERVER_STATE_DEAD:
      last_server_state = "HA_SERVER_STATE_DEAD";
      break;
    default:
      last_server_state = "UNKNOWN";
    }

  const char *la_status = NULL;
  switch (info->status)
    {
    case LA_STATUS_BUSY:
      la_status = "LA_STATUS_BUSY";
      break;
    case LA_STATUS_IDLE:
      la_status = "LA_STATUS_IDLE";
      break;
    default:
      la_status = "UNKNOWN";
    }

  fprintf (out, "{\n");
  fprintf (out, "%*s\"la_info\": {\n", indent, "");

  fprintf (out, "%*s\"log_path\": ", indent + 2, "");
  logwr_dump_json_string_value (out, info->log_path);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"loginf_path\": ", indent + 2, "");
  logwr_dump_json_string_value (out, info->loginf_path);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"support_summary\": {\n", indent + 2, "");
  fprintf (out, "%*s\"dump_time\": %ld,\n", indent + 4, "", (long) now);
  fprintf (out, "%*s\"delay_seconds\": %ld,\n", indent + 4, "", delay_seconds);
  fprintf (out, "%*s\"apply_gap_pages\": %lld,\n", indent + 4, "", apply_gap_pages);
  fprintf (out, "%*s\"commit_gap_pages\": %lld,\n", indent + 4, "", commit_gap_pages);
  fprintf (out, "%*s\"required_gap_pages\": %lld,\n", indent + 4, "", required_gap_pages);
  fprintf (out, "%*s\"cur_repl\": %d,\n", indent + 4, "", info->cur_repl);
  fprintf (out, "%*s\"active_repl_count\": %d,\n", indent + 4, "", active_repl_count);
  fprintf (out, "%*s\"long_repl_count\": %d,\n", indent + 4, "", long_repl_count);
  fprintf (out, "%*s\"active_repl_item_count\": %d,\n", indent + 4, "", active_repl_item_count);
  fprintf (out, "%*s\"total_rows\": %d,\n", indent + 4, "", info->total_rows);
  fprintf (out, "%*s\"prev_total_rows\": %d,\n", indent + 4, "", info->prev_total_rows);
  fprintf (out, "%*s\"log_record_time\": %ld,\n", indent + 4, "", (long) info->log_record_time);
  fprintf (out, "%*s\"log_commit_time\": %ld,\n", indent + 4, "", (long) info->log_commit_time);
  fprintf (out, "%*s\"num_unflushed\": %d,\n", indent + 4, "", info->num_unflushed);
  fprintf (out, "%*s\"apply_state\": ", indent + 4, "");
  logwr_dump_json_string_value (out, apply_state);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"status\": ", indent + 4, "");
  logwr_dump_json_string_value (out, la_status);
  fprintf (out, "\n");
  fprintf (out, "%*s},\n\n", indent + 2, "");

  la_dump_la_act_log (out, indent + 2);
  fprintf (out, ",\n\n");

  la_dump_la_arv_log (out, indent + 2);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"last_file_state\": ", indent + 2, "");
  logwr_dump_json_string_value (out, last_file_state);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"start_vsize\": %lu,\n", indent + 2, "", info->start_vsize);
  fprintf (out, "%*s\"start_time\": %ld,\n", indent + 2, "", (long) info->start_time);
  fprintf (out, "%*s\"log_record_time\": %ld,\n", indent + 2, "", (long) info->log_record_time);

  fprintf (out, "%*s\"final_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &info->final_lsa, indent + 4);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"committed_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &info->committed_lsa, indent + 4);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"committed_rep_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &info->committed_rep_lsa, indent + 4);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"last_committed_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &info->last_committed_lsa, indent + 4);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"last_committed_rep_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &info->last_committed_rep_lsa, indent + 4);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"repl_cnt\": %d,\n", indent + 2, "", info->repl_cnt);
  fprintf (out, "%*s\"cur_repl\": %d,\n", indent + 2, "", info->cur_repl);
  fprintf (out, "%*s\"active_repl_count\": %d,\n", indent + 2, "", active_repl_count);
  fprintf (out, "%*s\"long_repl_count\": %d,\n", indent + 2, "", long_repl_count);
  fprintf (out, "%*s\"active_repl_item_count\": %d,\n", indent + 2, "", active_repl_item_count);
  fprintf (out, "%*s\"total_rows\": %d,\n", indent + 2, "", info->total_rows);
  fprintf (out, "%*s\"prev_total_rows\": %d,\n", indent + 2, "", info->prev_total_rows);
  la_dump_la_apply_list (out, indent + 2);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"last_deleted_archive_num\": %d,\n", indent + 2, "", info->last_deleted_archive_num);
  fprintf (out, "%*s\"last_time_archive_deleted\": %ld,\n", indent + 2, "", (long) info->last_time_archive_deleted);

  fprintf (out, "%*s\"log_data\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, info->log_data);
  fprintf (out, ",\n");

  fprintf (out, "%*s\"apply_state\": ", indent + 2, "");
  logwr_dump_json_string_value (out, apply_state);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"max_mem_size\": %d,\n", indent + 2, "", info->max_mem_size);

  fprintf (out, "%*s\"cache_pb\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, info->cache_pb);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"cache_buffer_size\": %d,\n", indent + 2, "", info->cache_buffer_size);
  fprintf (out, "%*s\"last_is_end_of_record\": %s,\n", indent + 2, "", info->last_is_end_of_record ? "true" : "false");
  fprintf (out, "%*s\"is_end_of_record\": %s,\n", indent + 2, "", info->is_end_of_record ? "true" : "false");
  fprintf (out, "%*s\"last_server_state\": ", indent + 2, "");
  logwr_dump_json_string_value (out, last_server_state);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"is_role_changed\": %s,\n", indent + 2, "", info->is_role_changed ? "true" : "false");

  fprintf (out, "%*s\"append_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &info->append_lsa, indent + 4);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"eof_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &info->eof_lsa, indent + 4);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"required_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &info->required_lsa, indent + 4);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"insert_counter\": %lu,\n", indent + 2, "", info->insert_counter);
  fprintf (out, "%*s\"update_counter\": %lu,\n", indent + 2, "", info->update_counter);
  fprintf (out, "%*s\"delete_counter\": %lu,\n", indent + 2, "", info->delete_counter);
  fprintf (out, "%*s\"schema_counter\": %lu,\n", indent + 2, "", info->schema_counter);
  fprintf (out, "%*s\"commit_counter\": %lu,\n", indent + 2, "", info->commit_counter);
  fprintf (out, "%*s\"fail_counter\": %lu,\n", indent + 2, "", info->fail_counter);
  fprintf (out, "%*s\"log_commit_time\": %ld,\n", indent + 2, "", (long) info->log_commit_time);
  fprintf (out, "%*s\"required_lsa_changed\": %s,\n", indent + 2, "", info->required_lsa_changed ? "true" : "false");
  fprintf (out, "%*s\"status\": ", indent + 2, "");
  logwr_dump_json_string_value (out, la_status);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"is_apply_info_updated\": %s,\n", indent + 2, "", info->is_apply_info_updated ? "true" : "false");
  fprintf (out, "%*s\"num_unflushed\": %d,\n", indent + 2, "", info->num_unflushed);

  fprintf (out, "%*s\"log_path_lockf_vdes\": %d,\n", indent + 2, "", info->log_path_lockf_vdes);
  fprintf (out, "%*s\"db_lockf_vdes\": %d,\n", indent + 2, "", info->db_lockf_vdes);

  la_dump_repl_filter (out, &info->repl_filter, indent + 2);
  fprintf (out, ",\n");

  fprintf (out, "%*s\"reinit_copylog\": %s,\n", indent + 2, "", info->reinit_copylog ? "true" : "false");
  fprintf (out, "%*s\"maxslotted_reclength\": %d\n", indent + 2, "", info->maxslotted_reclength);

  fprintf (out, "%*s}\n", indent, "");
  fprintf (out, "}\n");

  fflush (out);
}

void
la_dump_la_act_log (FILE * out, int indent)
{
  LA_ACT_LOG *a = &la_Info.act_log;
  LOG_PAGE *hdr_page = a->hdr_page;
  LOG_HEADER *log_hdr = a->log_hdr;

  fprintf (out, "%*s\"la_act_log\": {\n", indent, "");
  fprintf (out, "%*s\"path\": ", indent + 2, "");
  logwr_dump_json_string_value (out, a->path);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"log_vdes\": %d,\n", indent + 2, "", a->log_vdes);

  logwr_dump_log_page_hdr (out, hdr_page != NULL ? &hdr_page->hdr : NULL, indent + 2);
  fprintf (out, ",\n\n");

  logwr_dump_log_header (out, log_hdr, indent + 2);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"db_iopagesize\": %d,\n", indent + 2, "", a->db_iopagesize);
  fprintf (out, "%*s\"db_logpagesize\": %d\n", indent + 2, "", a->db_logpagesize);

  fprintf (out, "%*s}", indent, "");
}

void
la_dump_la_arv_log (FILE * out, int indent)
{
  LA_ARV_LOG *r = &la_Info.arv_log;
  LOG_PAGE *hdr_page = r->hdr_page;
  LOG_ARV_HEADER *log_hdr = r->log_hdr;

  if (r->log_vdes == NULL_VOLDES)
    {
      fprintf (out, "%*s\"la_arv_log\": null", indent, "");
      return;
    }

  fprintf (out, "%*s\"la_arv_log\": {\n", indent, "");
  fprintf (out, "%*s\"path\": ", indent + 2, "");
  logwr_dump_json_string_value (out, r->path);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"log_vdes\": %d,\n", indent + 2, "", r->log_vdes);

  logwr_dump_log_page_hdr (out, hdr_page != NULL ? &hdr_page->hdr : NULL, indent + 2);
  fprintf (out, ",\n\n");

  logwr_dump_log_arv_header (out, log_hdr, indent + 2);
  fprintf (out, ",\n\n");

  fprintf (out, "%*s\"arv_num\": %d\n", indent + 2, "", r->arv_num);
  fprintf (out, "%*s}", indent, "");
}

void
la_dump_la_apply_list (FILE * out, int indent)
{
  if (la_Info.repl_lists == NULL)
    {
      fprintf (out, "%*s\"repl_lists\": null", indent, "");
      return;
    }

  fprintf (out, "%*s\"repl_lists\": [\n", indent, "");
  for (int i = 0; i < la_Info.repl_cnt; i++)
    {
      la_dump_la_apply (out, i, indent + 2);
      fprintf (out, "%s\n", (i + 1 < la_Info.repl_cnt) ? "," : "");
    }
  fprintf (out, "%*s]", indent, "");
}

void
la_dump_la_apply (FILE * out, int idx, int indent)
{
  if (idx < 0 || la_Info.repl_lists == NULL || idx >= la_Info.repl_cnt)
    {
      fprintf (out, "%*snull", indent, "");
      return;
    }

  LA_APPLY *apply = la_Info.repl_lists[idx];
  if (apply == NULL)
    {
      fprintf (out, "%*snull", indent, "");
      return;
    }

  fprintf (out, "%*s{\n", indent, "");
  fprintf (out, "%*s\"index\": %d,\n", indent + 2, "", idx);
  fprintf (out, "%*s\"tranid\": %d,\n", indent + 2, "", apply->tranid);
  fprintf (out, "%*s\"num_items\": %d,\n", indent + 2, "", apply->num_items);
  fprintf (out, "%*s\"is_long_trans\": %s,\n", indent + 2, "", apply->is_long_trans ? "true" : "false");

  fprintf (out, "%*s\"start_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &apply->start_lsa, indent + 4);
  fprintf (out, ",\n");

  fprintf (out, "%*s\"last_lsa\": ", indent + 2, "");
  logwr_dump_log_lsa (out, &apply->last_lsa, indent + 4);
  fprintf (out, ",\n");

  fprintf (out, "%*s\"head\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, apply->head);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"tail\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, apply->tail);
  fprintf (out, "\n");

  fprintf (out, "%*s}", indent, "");
}

#endif /* CS_MODE */

#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
int
la_start_dk_sharing (void)
{
  int server_sockfd;
  char sock_path[PATH_MAX] = { 0, };
  pid_t pid;
  size_t ts_size;
  pthread_t processing_th;

  struct sockaddr_un serveraddr;
  int error;

  fileio_make_ha_sock_name (sock_path, la_Info.log_path, TDE_HA_SOCK_NAME);

  error = css_check_unix_socket_path (sock_path);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (access (sock_path, F_OK) == 0)
    {
      if (unlink (sock_path) < 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TDE_DK_SHARING_SOCK_UNLINK, 1, sock_path);
	  return ER_TDE_DK_SHARING_SOCK_UNLINK;
	}
    }

  if ((server_sockfd = socket (AF_UNIX, SOCK_STREAM, 0)) < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TDE_DK_SHARING_SOCK_OPEN, 1, sock_path);
      return ER_TDE_DK_SHARING_SOCK_OPEN;
    }

  bzero (&serveraddr, sizeof (serveraddr));
  serveraddr.sun_family = AF_UNIX;
  strncpy_bufsize (serveraddr.sun_path, sock_path);

  if (bind (server_sockfd, (struct sockaddr *) &serveraddr, sizeof (serveraddr)) < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TDE_DK_SHARING_SOCK_BIND, 1, sock_path);
      return ER_TDE_DK_SHARING_SOCK_BIND;
    }

  if (listen (server_sockfd, 1) < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TDE_DK_SHARING_SOCK_LISTEN, 1, sock_path);
      return ER_TDE_DK_SHARING_SOCK_LISTEN;
    }

  la_Info.tde_sock_for_dks = server_sockfd;
  if (pthread_create (&processing_th, NULL, la_process_dk_request, NULL) < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_TDE_DK_SHARING_PTHREAD_CREATE, 0);
      return ER_TDE_DK_SHARING_PTHREAD_CREATE;
    }
  return NO_ERROR;
}

static THREAD_RET_T THREAD_CALLING_CONVENTION
la_process_dk_request (void *arg)
{
  int client_sockfd, server_sockfd;
  unsigned int client_len;
  struct sockaddr_un clientaddr;
  char buf[PATH_MAX];
  char *bufptr;
  int nbytes, len;
  int error = NO_ERROR;

  server_sockfd = la_Info.tde_sock_for_dks;

  client_len = sizeof (clientaddr);

  while (1)
    {
      client_sockfd = accept (server_sockfd, (struct sockaddr *) &clientaddr, &client_len);
      if (client_sockfd < 0)
	{
	  continue;
	}
      bufptr = buf;
      len = PATH_MAX;
      while (len > 0)
	{
	  nbytes = read (client_sockfd, bufptr, len);
	  if (nbytes < 0)
	    {
	      switch (errno)	// errno is thread-local on linux
		{
		case EINTR:
		case EAGAIN:
		  continue;
		default:
		  {
		    error = ER_TDE_DK_SHARING_SOCK_READ;
		    break;
		  }
		}
	    }
	  bufptr += nbytes;
	  len -= nbytes;
	}

      if (error == NO_ERROR)
	{
	  if (!tde_is_loaded ())
	    {
	      error = ER_TDE_CIPHER_IS_NOT_LOADED;
	    }
	  else
	    {
	      /* validate the msg from copylogdb */
	      if (memcmp (buf, la_Info.log_path, PATH_MAX) != 0)
		{
		  /* wrong request */
		  error = ER_TDE_WRONG_DK_REQUEST;
		}
	    }
	}

      /* send error message */
      bufptr = (char *) &error;
      len = sizeof (error);
      while (len > 0)
	{
	  nbytes = write (client_sockfd, bufptr, len);
	  if (nbytes < 0)
	    {
	      switch (errno)
		{
		case EINTR:
		case EAGAIN:
		  continue;
		default:
		  {
		    error = ER_TDE_DK_SHARING_SOCK_WRITE;
		    break;
		  }
		}
	    }
	  bufptr += nbytes;
	  len -= nbytes;
	}

      /* send data keys */
      if (error == NO_ERROR)
	{
	  bufptr = (char *) &tde_Cipher.data_keys;
	  len = sizeof (TDE_DATA_KEY_SET);
	  while (len > 0)
	    {
	      nbytes = write (client_sockfd, bufptr, len);
	      if (nbytes < 0)
		{
		  switch (errno)
		    {
		    case EINTR:
		    case EAGAIN:
		      continue;
		    default:
		      {
			error = ER_TDE_DK_SHARING_SOCK_WRITE;
			break;
		      }
		    }
		}
	      bufptr += nbytes;
	      len -= nbytes;
	    }
	}
      close (client_sockfd);
    }

  assert (false);
  return (THREAD_RET_T) - 1;
}
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */
