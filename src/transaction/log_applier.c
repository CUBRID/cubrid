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
#endif
#include <errno.h>
#include <fcntl.h>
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
#include "log_compress.h"
#include "log_lsa.hpp"
#include "object_primitive.h"
#include "object_representation.h"
#include "replication_key.h"
#include "oid.h"
#include "oos_file.hpp"
#include "db_value_printer.hpp"
#include "db.h"
#include "object_accessor.h"
#include "locator_cl.h"
#include "network_interface_cl.h"
#include "schema_system_catalog_constants.h"
#include "file_io.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "schema_manager.h"
#include "log_applier_sql_log.h"
#include "replication.h"
#include "util_func.h"
#include "dbtype.h"
#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
#include "tde.h"
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */
#if !defined(WINDOWS)
#include "heartbeat.h"
#endif
#include "mem_block.hpp"
#include "string_buffer.hpp"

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
        result = ER_IO_READ; \
      } \
      (offset) = 0; \
    } \
  } while(0)

#define LA_LOG_READ_ALIGN(result, offset, pageid, log_pgptr) \
  do { \
    (offset) = DB_ALIGN((offset), MAX_ALIGNMENT); \
    while ((offset) >= LA_LOGAREA_SIZE) { \
      if (((log_pgptr) = la_get_page(++(pageid))) == NULL) { \
        result = ER_IO_READ; \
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

#define LA_IS_FLUSH_ERROR(err) \
  ((err) == ER_LC_PARTIALLY_FAILED_TO_FLUSH || (err) == ER_LC_FAILED_TO_FLUSH_REPL_ITEMS)

/* applylogdb restarts and applies the item again from the last commit instead of skipping it:
 * a flush failed, or memory ran out, which is no fault of the item */
#define LA_IS_RESTART_ERROR(err) \
  (LA_IS_FLUSH_ERROR (err) || (err) == ER_OUT_OF_VIRTUAL_MEMORY)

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
  LOG_LSA lsa;			/* the LSA of the replication log record */
  LOG_LSA target_lsa;		/* the LSA of the target log record */
};

typedef struct la_oos_cache_entry LA_OOS_CACHE_ENTRY;
struct la_oos_cache_entry
{
  bool consumed;		/* decoded by the heap item; retain until its retry decision */
  LA_OOS_CACHE_ENTRY *next;
  TRANID tranid;		/* tx scope guard against cross-tx OID reuse across SYSOP_END */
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
  bool skip_oos_row;		/* an OOS item of the row was skipped: skip the rest of the row up to its heap record */
  LOG_LSA start_lsa;
  LOG_LSA last_lsa;
  LA_ITEM *head;
  LA_ITEM *tail;
};

typedef struct la_commit LA_COMMIT;
struct la_commit
{
  LA_COMMIT *next;
  LA_COMMIT *prev;

  int type;			/* transaction state - LOG_COMMIT */
  int tranid;			/* transaction id */
  LOG_LSA log_lsa;		/* LSA of LOG_COMMIT */
  time_t log_record_time;	/* commit time at the server site */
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
  char loginf_path[PATH_MAX];
  LA_ACT_LOG act_log;
  LA_ARV_LOG arv_log;
  int last_file_state;
  unsigned long start_vsize;
  time_t start_time;

  /* map info */
  LOG_LSA final_lsa;		/* last processed log lsa */
  LOG_LSA committed_lsa;	/* last committed commit log lsa */
  LOG_LSA committed_rep_lsa;	/* last committed replication log lsa */
  LOG_LSA last_committed_lsa;	/* last committed commit log lsa at the beginning of the applylogdb */
  LOG_LSA last_committed_rep_lsa;	/* last committed replication log lsa at the beginning of the applylogdb */

  LA_APPLY **repl_lists;
  int repl_cnt;			/* the # of elements of repl_lists */
  int cur_repl;			/* the index of the current repl_lists */
  int total_rows;		/* the # of rows that were replicated */
  int prev_total_rows;		/* the previous # of total_rows */
  time_t log_record_time;	/* time of the last commit log record */
  LA_COMMIT *commit_head;	/* queue list head */
  LA_COMMIT *commit_tail;	/* queue list tail */
  int last_deleted_archive_num;
  /* last time that one or more archives were deleted */
  time_t last_time_archive_deleted;

  /* slave info */
  char *log_data;
  char *rec_type;
  LOG_ZIP *undo_unzip_ptr;
  LOG_ZIP *redo_unzip_ptr;
  int apply_state;
  int max_mem_size;

  /* master info */
  LA_CACHE_PB *cache_pb;
  int cache_buffer_size;
  bool last_is_end_of_record;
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
  int peer_wait_reason;		/* HB_WAIT_REASON of the source in verdict, or LA_WAIT_NO_VERDICT */
  int local_server_state;	/* the state of the local server, asked once a second when needed */
  INT64 local_state_asked_time;	/* monotonic seconds, as the ones below: a clock set back must not stop them */
  int last_wait_reason;		/* peer_wait_reason last told while waiting for a dead source, or HB_WAIT_NONE */
  INT64 last_wait_warning_time;
  INT64 lost_connected_since;	/* since when the source is declared lost while its log is still received */
  LOG_LSA cut_lsa;		/* where the applier reported done on the received log of a lost source */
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

  /* _db_ha_apply_info */
  LOG_LSA append_lsa;		/* append lsa of active log header */
  LOG_LSA eof_lsa;		/* eof lsa of active log header */
  LOG_LSA required_lsa;		/* start lsa of the first transaction to be applied */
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
  bool pending_oos_flush;	/* delay OOS insert flush until following heap record is buffered */

  /* file lock */
  int log_path_lockf_vdes;
  int db_lockf_vdes;

  LA_REPL_FILTER repl_filter;

  bool reinit_copylog;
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

typedef struct la_recdes_extra LA_RECDES_EXTRA;
struct la_recdes_extra
{
  RECDES recdes;		/* its db page size area follows this struct */
  LA_RECDES_EXTRA *next;
};

typedef struct la_recdes_pool LA_RECDES_POOL;
struct la_recdes_pool
{
  RECDES *recdes_arr;
  char *area;			/* continuous area for recdes data */
  int next_idx;
  int db_page_size;
  int num_recdes;
  int num_assigned;		/* recdes assigned since the last flush; repl objects may still point to them */
  LA_RECDES_EXTRA *extras;	/* recdes assigned after all num_recdes are taken, freed after the flush */
  bool is_initialized;
};

typedef struct la_ha_apply_info LA_HA_APPLY_INFO;
struct la_ha_apply_info
{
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

LA_RECDES_POOL la_recdes_pool;

/* OOS sql.log value cache: one entry per OOS column value, keyed by master's
 * head OID (chunk_index=0).  Linked list owns memory; hash gives O(1) lookup.
 * Decoded payloads are released when their heap item retires; unresolved
 * values survive until consumed or batch cleanup. The hash table is kept
 * across transactions. Single-threaded — see CBRD-26618 TODO below for parallel
 * applylogdb migration plan.  Cache miss is treated as an invariant
 * violation: la_resolve_oos_value_for_sql_log returns ER_FAILED so the
 * operator sees a loud error rather than a silently synthesized placeholder. */
#define LA_OOS_CACHE_HASH_SIZE  1024

/* TODO(CBRD-26618): when parallel applylogdb is introduced, migrate these
 * globals to per-LA_APPLY (or per-worker) state.  The tranid filter alone is
 * NOT sufficient under concurrency — two workers processing different
 * transactions can interleave la_cache_oos_value / la_lookup_oos_value /
 * la_clear_oos_cache and race on the linked list and MHT_TABLE. */
static LA_OOS_CACHE_ENTRY *la_oos_cache_head = NULL;
static LA_OOS_CACHE_ENTRY *la_oos_cache_tail = NULL;
static MHT_TABLE *la_oos_cache_hash = NULL;
static TRANID la_oos_current_tranid = NULL_TRANID;

/* The OOS columns of the heap row being assembled that the master's UPDATE reused (CBRD-27230), so its sql.log line
 * omits them: by attribute id, or for items without attribute metadata (an older master) one entry per OOS item in
 * attribute order. When an item could not be recorded no column counts as reused, and its cache lookup fails. */
/* *INDENT-OFF* */
static std::vector<int> la_oos_row_reused_attrids;
static std::vector<bool> la_oos_row_reused;
/* *INDENT-ON* */
static bool la_oos_row_reused_lost = false;

/* The internal LOB columns of the row la_disk_to_obj () decodes for its sql.log line. They are not in the row's
 * template: sl_write_insert_sql () / sl_write_update_sql () write them from the cached chunks. */
/* *INDENT-OFF* */
static std::vector<SL_LOB> la_sql_log_lobs;
/* *INDENT-ON* */

static bool la_applier_need_shutdown = false;
static bool la_applier_shutdown_by_signal = false;
static char la_slave_db_name[DB_MAX_IDENTIFIER_LENGTH + 1];
static char la_peer_host[CUB_MAXHOSTNAMELEN + 1];

static bool la_enable_sql_logging = false;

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
static LA_CACHE_BUFFER *la_cache_buffer_replace (LA_CACHE_PB * cache_pb, LOG_PAGEID pageid, int io_pagesize,
						 int buffer_size);
static LA_CACHE_BUFFER *la_get_page_buffer (LOG_PAGEID pageid);
static LOG_PAGE *la_get_page (LOG_PAGEID pageid);
static void la_release_page_buffer (LOG_PAGEID pageid);
static void la_release_all_page_buffers (LOG_PAGEID except_pageid);
static void la_invalidate_page_buffer (LA_CACHE_BUFFER * cache_buffer);
static void la_decache_page_buffers (LOG_PAGEID from, LOG_PAGEID to);

static int la_find_required_lsa (LOG_LSA * required_lsa);

static int la_get_ha_apply_info (const char *log_path, const char *prefix_name, LA_HA_APPLY_INFO * ha_apply_info);
static int la_insert_ha_apply_info (DB_DATETIME * creation_time);
static int la_update_ha_apply_info_start_time (void);
static int la_get_last_ha_applied_info (void);
static int la_update_ha_last_applied_info (void);
static int la_delete_ha_apply_info (void);

static bool la_ignore_on_error (int errid);
static bool la_retry_on_error (int errid);

static int la_init_recdes_pool (int page_size, int num_recdes);
static RECDES *la_assign_recdes_from_pool (void);
static RECDES *la_assign_extra_recdes (void);
static void la_free_extra_recdes (LA_RECDES_EXTRA * extra);
static void la_return_recdes_to_pool (RECDES * recdes);
static int la_realloc_recdes_data (RECDES * recdes, int data_size);
static void la_release_recdes_pool (void);
static void la_clear_recdes_pool (void);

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
static bool la_is_repl_lists_empty ();
static LA_APPLY *la_find_apply_list (int tranid);
static void la_log_copy_fromlog (char *rec_type, char *area, int *length, LOG_PAGEID log_pageid, PGLENGTH log_offset,
				 LOG_PAGE * log_pgptr);
static LA_ITEM *la_new_repl_item (LOG_LSA * lsa, LOG_LSA * target_lsa);
static void la_add_repl_item (LA_APPLY * apply, LA_ITEM * item);

static DB_VALUE *la_get_item_pk_value (LA_ITEM * item);
static LA_ITEM *la_make_repl_item (LOG_PAGE * log_pgptr, int log_type, int tranid, LOG_LSA * lsa);
static int la_copy_serial_prior_value (LA_ITEM * item, char *ptr, const char *end);
static void la_unlink_repl_item (LA_APPLY * apply, LA_ITEM * item);
static void la_free_repl_item (LA_APPLY * apply, LA_ITEM * item);
static void la_free_all_repl_items_except_head (LA_APPLY * apply);
static void la_free_all_repl_items (LA_APPLY * apply);
static void la_free_and_add_next_repl_item (LA_APPLY * apply, LA_ITEM * next_item, LOG_LSA * lsa);
static void la_clear_applied_info (LA_APPLY * apply);
static void la_clear_all_repl_and_commit_list (void);

static int la_set_repl_log (LOG_PAGE * log_pgptr, int log_type, int tranid, LOG_LSA * lsa);
static int la_add_node_into_la_commit_list (int tranid, LOG_LSA * lsa, int type, time_t eot_time);
static time_t la_retrieve_eot_time (LOG_PAGE * pgptr, LOG_LSA * lsa);
static int la_get_raw_offset_internal (OR_BUF * buf, int *error, int offset_size);
static int la_cache_oos_value (const OID * head_oid, const OID * next_chunk_oid, const char *payload,
			       int payload_length);
static LA_OOS_CACHE_ENTRY *la_lookup_oos_value (const OID * head_oid);
static void la_clear_oos_cache (void);
static void la_note_oos_item (bool reused, int attrid);
static bool la_oos_item_is_reused (int ordinal, int attrid);
static void la_forget_oos_row (void);
static int la_resolve_oos_value_for_sql_log (const OID * head_oid, DB_BIGINT oos_length, SM_ATTRIBUTE * att,
					     DB_VALUE * value);
static const char *la_read_sql_log_lob_chunk (const void **chunk, int *length);
static int la_add_sql_log_lob (const OID * head_oid, DB_BIGINT oos_length, SM_ATTRIBUTE * att);
static int la_get_current (OR_BUF * buf, SM_CLASS * sm_class, int bound_bit_flag, DB_OTMPL * def, DB_VALUE * key,
			   int offset_size);
static void la_make_room_for_mvcc_insid (RECDES * recdes);
static void la_make_room_for_mvcc_delid_and_prev_ver (RECDES * recdes);
static int la_disk_to_obj (MOBJ classobj, RECDES * record, DB_OTMPL * def, DB_VALUE * key);
static char *la_get_zipped_data (LOG_RCVINDEX rcvindex, char *undo_data, int undo_length, bool is_diff,
				 bool is_undo_zip, bool is_overflow, char **rec_type, char **data, int *length);
static int la_get_undoredo_diff (LOG_PAGE ** pgptr, LOG_PAGEID * pageid, PGLENGTH * offset, bool * is_undo_zip,
				 char **undo_data, int *undo_length);
static int la_get_log_data (LOG_RECORD_HEADER * lrec, LOG_LSA * lsa, LOG_PAGE * pgptr, unsigned int match_rcvindex,
			    unsigned int *rcvindex, void **logs, char **rec_type, char **data, int *d_length);
static int la_get_overflow_recdes (LOG_RECORD_HEADER * lrec, void *logs, RECDES * recdes, unsigned int rcvindex);
static int la_get_next_update_log (LOG_RECORD_HEADER * prev_lrec, LOG_PAGE * pgptr, void **logs, char **rec_type,
				   char **data, int *d_length);
static int la_get_relocation_recdes (LOG_RECORD_HEADER * lrec, LOG_PAGE * pgptr, unsigned int match_rcvindex,
				     void **logs, char **rec_type, RECDES * recdes);
static int la_rebuild_oos_recdes (LOG_LSA * lsa, RECDES * recdes, OID * head_oid_out);
static int la_get_recdes (LOG_LSA * lsa, LOG_PAGE * pgptr, RECDES * recdes, unsigned int *rcvindex, char *rec_type,
			  bool is_mvcc_class);
static void la_log_apply_error (const char *op_name, int err_id, LA_ITEM * item, int error);
static void la_set_error_sql_log (const char *class_name, DB_VALUE * key_val);
static int la_write_delete_sql_log (LA_ITEM * item, DB_OBJECT * class_obj);
static int la_write_update_sql_log (LA_ITEM * item, DB_OBJECT * class_obj, RECDES * recdes);
static int la_write_insert_sql_log (LA_ITEM * item, DB_OBJECT * class_obj, RECDES * recdes);
static int la_apply_dummy_oos_log (LA_APPLY * apply, LA_ITEM * item);
static int la_apply_delete_log (LA_ITEM * item);
static int la_apply_update_log (LA_ITEM * item);
static int la_apply_insert_log (LA_ITEM * item);
static int la_apply_oos_insert_log (LA_APPLY * apply, LA_ITEM * item);
static int la_apply_oos_reuse_log (LA_APPLY * apply, LA_ITEM * item);
static int la_update_query_execute (const char *sql, bool au_disable);
static int la_update_query_execute_with_values (const char *sql, int arg_count, DB_VALUE * vals, bool au_disable);
static int la_apply_statement_log (LA_ITEM * item);
static bool la_can_log_repl_sql (LA_ITEM * item, DB_OBJECT * class_obj);
static void la_skip_oos_row_item (LA_APPLY * apply, LA_ITEM * item);
static bool la_skip_rest_of_oos_row (LA_APPLY * apply, LA_ITEM * item);
static int la_apply_repl_log (int tranid, int rectype, LOG_LSA * commit_lsa, int *total_rows, LOG_PAGEID final_pageid);
static int la_apply_commit_list (LOG_LSA * lsa, LOG_PAGEID final_pageid);
static void la_free_repl_items_by_tranid (int tranid);
static int la_log_record_process (LOG_RECORD_HEADER * lrec, LOG_LSA * final, LOG_PAGE * pg_ptr);
static bool la_is_done_state (int ha_server_state);
static bool la_record_end_is_stale (const LOG_HEADER * iter_log_hdr);
static bool la_is_received_log_end (const LOG_HEADER * iter_log_hdr);
static int la_change_state (void);
static void la_refresh_ha_verdict (void);
static void la_check_lost_source (const LOG_HEADER * log_hdr);
static int la_write_cut_lsa (const LOG_LSA * cut_lsa);
static int la_save_cut_file (void);
static void la_read_cut_lsa (void);
static bool la_is_epoch_split_brain (const HB_EPOCH * epoch);
static int la_unlink_cut_file (void);
static void la_end_tail_skip (const char *reason);
static LA_TAIL_ACTION la_halt_tail (const char *message);
static LA_TAIL_ACTION la_skip_tail_record (const LOG_RECORD_HEADER * lrec, LOG_PAGE * pg_ptr);
static int la_log_commit (bool update_commit_time);
static unsigned long la_get_mem_size (void);
static int la_check_mem_size (void);
static int la_check_time_commit (struct timeval *time, unsigned int threshold);

static void la_init (const char *log_path, const int max_mem_size);

static int la_check_duplicated (const char *logpath, const char *dbname, int *lockf_vdes, int *last_deleted_arv_num);
static int la_lock_dbname (int *lockf_vdes, char *db_name, char *log_path);
static int la_unlock_dbname (int *lockf_vdes, char *db_name, bool clear_owner);

static void la_shutdown (void);

static int la_remove_archive_logs (const char *db_name, int last_deleted_arv_num, int nxarv_num,
				   int max_arv_count_to_delete);

static LA_ITEM *la_get_next_repl_item (LA_ITEM * item, bool is_long_trans, LOG_LSA * last_lsa);
static LA_ITEM *la_get_next_repl_item_from_list (LA_ITEM * item);
static LA_ITEM *la_get_next_repl_item_from_log (LA_ITEM * item, LOG_LSA * last_lsa);

static int la_commit_transaction (void);
static int la_find_last_deleted_arv_num (void);

static bool la_restart_on_bulk_flush_error (int errid);
static char *la_get_hostname_from_log_path (char *log_path);

static int la_delay_replica (time_t eot_time);

static float la_get_avg (int *array, int size);
static void la_get_adaptive_time_commit_interval (int *time_commit_interval, int *delay_hist);

static int la_flush_repl_items (bool immediate);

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

bool
la_force_shutdown (void)
{
  return (la_applier_need_shutdown || la_applier_shutdown_by_signal) ? true : false;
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

  if (lseek64 (vdes, offset, SEEK_SET) == -1)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, pageid, vname);
      return ER_FAILED;
    }

  while (remain_bytes > 0 && retries != 0)
    {
      retries = (retries > 0) ? retries - 1 : retries;

      /* Read the desired page */
      nbytes = read (vdes, current_ptr, remain_bytes);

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

static LA_CACHE_BUFFER *
la_cache_buffer_replace (LA_CACHE_PB * cache_pb, LOG_PAGEID pageid, int io_pagesize, int buffer_size)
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
	  return NULL;
	}
    }

  return NULL;
}

static LA_CACHE_BUFFER *
la_get_page_buffer (LOG_PAGEID pageid)
{
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  LA_CACHE_BUFFER *cache_buffer = NULL;

  /* find the target page in the cache buffer */
  cache_buffer = (LA_CACHE_BUFFER *) mht_get (cache_pb->hash_table, (void *) &pageid);

  if (cache_buffer == NULL)
    {
      cache_buffer =
	la_cache_buffer_replace (cache_pb, pageid, la_Info.act_log.db_logpagesize, la_Info.cache_buffer_size);

      if (cache_buffer == NULL || cache_buffer->logpage.hdr.logical_pageid != pageid)
	{
	  return NULL;
	}

      (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);

      if (mht_put (cache_pb->hash_table, &cache_buffer->pageid, cache_buffer) == NULL)
	{
	  return NULL;
	}
    }
  else
    {
      if (cache_buffer->logpage.hdr.logical_pageid != pageid)
	{
	  (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);
	  return NULL;
	}
    }

  cache_buffer->fix_count++;
  return cache_buffer;
}

static LOG_PAGE *
la_get_page (LOG_PAGEID pageid)
{
  LA_CACHE_BUFFER *cache_buffer = NULL;

  assert (pageid != NULL_PAGEID);
  if (pageid == NULL_PAGEID)
    {
      return NULL;
    }

  do
    {
      cache_buffer = la_get_page_buffer (pageid);
    }
  while (cache_buffer == NULL);	/* we must get this page */

  return &cache_buffer->logpage;
}

/*
 * la_release_page_buffer() - decrease the fix_count of the target buffer
 *   return: none
 *   pageid(in): the target page id
 *
 * Note:
 *   if cache buffer's fix_count < 0 then programing error.
 */
static void
la_release_page_buffer (LOG_PAGEID pageid)
{
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  LA_CACHE_BUFFER *cache_buffer = NULL;

  cache_buffer = (LA_CACHE_BUFFER *) mht_get (cache_pb->hash_table, (void *) &pageid);
  if (cache_buffer != NULL)
    {
      if ((--cache_buffer->fix_count) <= 0)
	{
	  cache_buffer->fix_count = 0;
	}
      cache_buffer->recently_free = true;
    }
}

/*
 * la_release_all_page_buffers() - release all page buffers
 *   except_pageid :
 *   return: none
 *
 */
static void
la_release_all_page_buffers (LOG_PAGEID except_pageid)
{
  int i;
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  LA_CACHE_BUFFER *cache_buffer = NULL;

  /* find unfix or unused buffer */
  for (i = 0; i < cache_pb->num_buffers; i++)
    {
      cache_buffer = cache_pb->log_buffer[i];
      if (cache_buffer->pageid == except_pageid)
	{
	  continue;
	}

      if (cache_buffer->fix_count > 0)
	{
	  cache_buffer->fix_count = 0;
	  cache_buffer->recently_free = true;
	}
    }
}

/*
 * la_invalidate_page_buffer() - decrease the fix_count and drop the target buffer from cache
 *   return: none
 *   cache_buf(in): cached page buffer
 *
 * Note:
 */
static void
la_invalidate_page_buffer (LA_CACHE_BUFFER * cache_buffer)
{
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;

  if (cache_buffer == NULL)
    {
      return;
    }

  if (cache_buffer->pageid != 0)
    {
      (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);
    }
  cache_buffer->fix_count = 0;
  cache_buffer->recently_free = false;
  cache_buffer->pageid = 0;
}

static void
la_decache_page_buffers (LOG_PAGEID from, LOG_PAGEID to)
{
  int i;
  LA_CACHE_PB *cache_pb = la_Info.cache_pb;
  LA_CACHE_BUFFER *cache_buffer = NULL;

  for (i = 0; i < cache_pb->num_buffers; i++)
    {
      cache_buffer = cache_pb->log_buffer[i];

      if ((cache_buffer->pageid == NULL_PAGEID) || (cache_buffer->pageid == 0) || (cache_buffer->pageid < from)
	  || (cache_buffer->pageid > to))
	{
	  continue;
	}

      (void) mht_rem (cache_pb->hash_table, &cache_buffer->pageid, NULL, NULL);

      cache_buffer->fix_count = 0;
      cache_buffer->recently_free = false;
      cache_buffer->pageid = 0;
    }

  return;
}

/*
 * la_find_required_lsa() - Find out the lowest required page ID
 *   return: NO_ERROR or error code
 *   required_lsa(in/out) : lowest required LSA
 *
 * Note:
 */
static int
la_find_required_lsa (LOG_LSA * required_lsa)
{
  int error = NO_ERROR;
  int i;
  LOG_LSA lowest_lsa;

  LSA_SET_NULL (&lowest_lsa);

  for (i = 0; i < la_Info.cur_repl; i++)
    {
      if (la_Info.repl_lists[i]->tranid <= 0)
	{
	  continue;
	}
      if (LSA_ISNULL (&lowest_lsa) || LSA_GT (&lowest_lsa, &la_Info.repl_lists[i]->start_lsa))
	{
	  LSA_COPY (&lowest_lsa, &la_Info.repl_lists[i]->start_lsa);
	}
    }

  if (LSA_ISNULL (&lowest_lsa))
    {
      LSA_COPY (required_lsa, &la_Info.final_lsa);
    }
  else
    {
      LSA_COPY (required_lsa, &lowest_lsa);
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
#define LA_OUT_VALUE_COUNT      23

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
	    "   start_time "	/* 25 */
	    " FROM %s WHERE db_name = ? and copied_log_path = ? ;", CT_HA_APPLY_INFO_NAME);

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

static int
la_insert_ha_apply_info (DB_DATETIME * creation_time)
{
#define LA_IN_VALUE_COUNT       15

  int res;
  LA_ACT_LOG *act_log;
  int i;
  int in_value_idx;
  DB_VALUE in_value[LA_IN_VALUE_COUNT];
  char query_buf[LA_QUERY_BUF_SIZE];
  const char *msg;
  FILE *fp;

  act_log = &la_Info.act_log;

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
	    "  start_time ) "	/* 26 */
	    " VALUES ( ?, "	/* 1. db_name */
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
	    "   SYS_DATETIME "	/* 26. start_time */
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
  db_make_bigint (&in_value[in_value_idx++], la_Info.committed_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.committed_lsa.offset);

  /* 6 ~ 7. committed_rep_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.committed_rep_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.committed_rep_lsa.offset);

  /* 8 ~ 9. append_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.append_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.append_lsa.offset);

  /* 10 ~ 11. eof_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.eof_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.eof_lsa.offset);

  /* 12 ~ 13. final_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.final_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.final_lsa.offset);

  /* 14 ~ 15. required_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.required_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.required_lsa.offset);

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

static int
la_update_ha_apply_info_log_record_time (time_t new_time)
{
#define LA_IN_VALUE_COUNT       3
  int res;
  char query_buf[LA_QUERY_BUF_SIZE];
  DB_VALUE in_value[LA_IN_VALUE_COUNT];
  DB_DATETIME datetime;
  int i, in_value_idx = 0;

  er_clear ();

  snprintf (query_buf, sizeof (query_buf), "UPDATE %s "	/* UPDATE */
	    " SET "		/* SET */
	    "   log_record_time = ?, "	/* 1 */
	    "   last_access_time = SYS_DATETIME "	/* last_access_time */
	    " WHERE db_name = ? AND copied_log_path = ? ;",	/* 2 ~ 3 */
	    CT_HA_APPLY_INFO_NAME);

  /* 1. log_record_time */
  db_localdatetime (&new_time, &datetime);
  db_make_datetime (&in_value[in_value_idx++], &datetime);

  /* 2. db_name */
  db_make_varchar (&in_value[in_value_idx++], 255, la_Info.act_log.log_hdr->prefix_name,
		   strlen (la_Info.act_log.log_hdr->prefix_name), LANG_SYS_CODESET, LANG_SYS_COLLATION);

  /* 3. copied_log_path */
  db_make_varchar (&in_value[in_value_idx++], 4096, la_Info.log_path, strlen (la_Info.log_path), LANG_SYS_CODESET,
		   LANG_SYS_COLLATION);
  assert_release (in_value_idx == LA_IN_VALUE_COUNT);

  res = la_update_query_execute_with_values (query_buf, in_value_idx, &in_value[0], true);
  if (res == 0)
    {
      /* it means _db_ha_apply_info was deleted */
      DB_DATETIME log_db_creation_time;

      db_localdatetime (&la_Info.act_log.log_hdr->db_creation, &log_db_creation_time);

      res = la_insert_ha_apply_info (&log_db_creation_time);
      if (res > 0)
	{
	  res = la_update_query_execute_with_values (query_buf, in_value_idx, &in_value[0], true);
	}
    }

  if (res > 0)
    {
      la_Info.log_record_time = new_time;
      la_Info.is_apply_info_updated = true;
    }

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

  if (insert_apply_info == true)
    {
      res = la_insert_ha_apply_info (&log_db_creation_time);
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

  (void) db_commit_transaction ();

  LSA_COPY (&la_Info.last_committed_lsa, &la_Info.committed_lsa);
  LSA_COPY (&la_Info.last_committed_rep_lsa, &la_Info.committed_rep_lsa);

  return NO_ERROR;
}

/*
 * la_update_ha_last_applied_info() - update _db_ha_apply_info table
 *   returns  : error code, if execution failed
 *              number of affected objects, if a success
 *
 * Note:
 *     called by APPLY thread
 */
static int
la_update_ha_last_applied_info (void)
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
  if (LSA_GE (&la_Info.committed_lsa, &la_Info.last_committed_lsa))
    {
      db_make_bigint (&in_value[in_value_idx++], la_Info.committed_lsa.pageid);
      db_make_int (&in_value[in_value_idx++], la_Info.committed_lsa.offset);
    }
  else
    {
      db_make_bigint (&in_value[in_value_idx++], la_Info.last_committed_lsa.pageid);
      db_make_int (&in_value[in_value_idx++], la_Info.last_committed_lsa.offset);
    }

  /* 3 ~ 4. committed_rep_lsa */
  if (LSA_GE (&la_Info.committed_rep_lsa, &la_Info.last_committed_rep_lsa))
    {
      db_make_bigint (&in_value[in_value_idx++], la_Info.committed_rep_lsa.pageid);
      db_make_int (&in_value[in_value_idx++], la_Info.committed_rep_lsa.offset);
    }
  else
    {
      db_make_bigint (&in_value[in_value_idx++], la_Info.last_committed_rep_lsa.pageid);
      db_make_int (&in_value[in_value_idx++], la_Info.last_committed_rep_lsa.offset);
    }

  /* 5 ~ 6. append_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.append_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.append_lsa.offset);

  /* 7 ~ 8. eof_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.eof_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.eof_lsa.offset);


  /* 9 ~ 10. final_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.final_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.final_lsa.offset);

  /* 11 ~ 12. required_lsa */
  db_make_bigint (&in_value[in_value_idx++], la_Info.required_lsa.pageid);
  db_make_int (&in_value[in_value_idx++], la_Info.required_lsa.offset);

  /* 13. log_record_time */
  if (la_Info.log_record_time)
    {
      db_localdatetime (&la_Info.log_record_time, &datetime);
      db_make_datetime (&in_value[in_value_idx++], &datetime);
    }
  else
    {
      db_make_null (&in_value[in_value_idx++]);
    }

  /* 14. log_commit_time */
  if (la_Info.log_commit_time)
    {
      db_localdatetime (&la_Info.log_commit_time, &datetime);
      db_make_datetime (&in_value[in_value_idx++], &datetime);
    }
  else
    {
      db_make_null (&in_value[in_value_idx++]);
    }

  /* 15 ~ 20. counter */
  db_make_bigint (&in_value[in_value_idx++], la_Info.insert_counter);
  db_make_bigint (&in_value[in_value_idx++], la_Info.update_counter);
  db_make_bigint (&in_value[in_value_idx++], la_Info.delete_counter);
  db_make_bigint (&in_value[in_value_idx++], la_Info.schema_counter);
  db_make_bigint (&in_value[in_value_idx++], la_Info.commit_counter);
  db_make_bigint (&in_value[in_value_idx++], la_Info.fail_counter);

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

      res = la_insert_ha_apply_info (&log_db_creation_time);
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

  (void) db_commit_transaction ();

  return res;

#undef LA_IN_VALUE_COUNT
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
 * la_clear_recdes_pool() - free allocated memory in recdes pool
 * 			    and clear recdes pool info
 *   return: error code
 */
static void
la_clear_recdes_pool (void)
{
  int i;
  RECDES *recdes;

  if (la_recdes_pool.is_initialized == false)
    {
      return;
    }

  la_release_recdes_pool ();

  if (la_recdes_pool.recdes_arr != NULL)
    {
      for (i = 0; i < la_recdes_pool.num_recdes; i++)
	{
	  recdes = &la_recdes_pool.recdes_arr[i];
	  if (recdes->area_size > la_recdes_pool.db_page_size)
	    {
	      free_and_init (recdes->data);
	    }
	}
      free_and_init (la_recdes_pool.recdes_arr);
    }

  if (la_recdes_pool.area != NULL)
    {
      free_and_init (la_recdes_pool.area);
    }

  la_recdes_pool.db_page_size = 0;
  la_recdes_pool.next_idx = 0;
  la_recdes_pool.num_recdes = 0;
  la_recdes_pool.is_initialized = false;

  return;
}

/*
 * la_realloc_recdes_data() - realloc area of given recdes
 *   return: error code
 *
 */
static int
la_realloc_recdes_data (RECDES * recdes, int data_size)
{
  if (la_recdes_pool.is_initialized == false)
    {
      return ER_FAILED;
    }

  if (recdes->area_size < data_size)
    {
      if (recdes->area_size > la_recdes_pool.db_page_size)
	{
	  /* recdes->data was realloced by previous operation */
	  free_and_init (recdes->data);
	}

      recdes->data = (char *) malloc (data_size);
      if (recdes->data == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, data_size);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      recdes->area_size = data_size;
    }
  recdes->length = 0;

  return NO_ERROR;
}

/*
 * la_assign_recdes_from_pool() - get a recdes from pool
 *   return: a recdes having area with size of db page size, or NULL
 *
 * Note: if a recdes that is about to be assigned has an area
 * greater than db page size, then it first frees the area.
 * When every recdes of the pool was assigned since the last flush, the recdes comes from outside the pool.
 */
static RECDES *
la_assign_recdes_from_pool (void)
{
  RECDES *recdes;

  if (la_recdes_pool.is_initialized == false)
    {
      return NULL;
    }

  if (la_recdes_pool.num_assigned >= la_recdes_pool.num_recdes)
    {
      /* The repl objects added since the last flush may point to every recdes of the pool:
       * la_flush_repl_items () does not flush between OOS items and the heap record that follows them,
       * even past LA_MAX_UNFLUSHED_REPL_ITEMS. Reusing a recdes here would overwrite an unflushed item. */
      return la_assign_extra_recdes ();
    }

  recdes = &la_recdes_pool.recdes_arr[la_recdes_pool.next_idx];
  assert (recdes != NULL && recdes->data != NULL);

  if (recdes->area_size > la_recdes_pool.db_page_size)
    {
      /* recdes->data was realloced by previous operation */
      free_and_init (recdes->data);

      recdes->data = la_recdes_pool.area + la_recdes_pool.db_page_size * la_recdes_pool.next_idx;
      recdes->area_size = la_recdes_pool.db_page_size;
    }

  recdes->length = 0;
  la_recdes_pool.next_idx++;
  la_recdes_pool.next_idx %= la_recdes_pool.num_recdes;
  la_recdes_pool.num_assigned++;

  return recdes;
}

/*
 * la_assign_extra_recdes() - get a recdes from outside the pool
 *   return: a recdes having area with size of db page size, or NULL
 *
 * Note: the recdes is freed by la_release_recdes_pool () after the flush, or by la_return_recdes_to_pool () when no
 *       repl object takes it (a failed item, an OOS item of a skipped row).
 */
static RECDES *
la_assign_extra_recdes (void)
{
  LA_RECDES_EXTRA *extra;
  size_t size = sizeof (LA_RECDES_EXTRA) + la_recdes_pool.db_page_size;

  extra = (LA_RECDES_EXTRA *) malloc (size);
  if (extra == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }

  /* same as a recdes of the pool, so that la_realloc_recdes_data () frees only the area it allocated */
  extra->recdes.data = (char *) (extra + 1);
  extra->recdes.area_size = la_recdes_pool.db_page_size;
  extra->recdes.length = 0;

  extra->next = la_recdes_pool.extras;
  la_recdes_pool.extras = extra;

  return &extra->recdes;
}

/*
 * la_free_extra_recdes() - free a recdes that la_assign_extra_recdes () allocated
 *   extra(in): the recdes, already unlinked from la_recdes_pool.extras
 */
static void
la_free_extra_recdes (LA_RECDES_EXTRA * extra)
{
  if (extra->recdes.area_size > la_recdes_pool.db_page_size)
    {
      /* recdes.data was realloced by previous operation */
      free_and_init (extra->recdes.data);
    }
  free_and_init (extra);
}

/*
 * la_return_recdes_to_pool() - give back the recdes that la_assign_recdes_from_pool () assigned last
 *   recdes(in): the recdes of an item that failed, or of an OOS item of a skipped row (la_skip_oos_row_item ());
 *		 no repl object points to it
 *
 * Note: an item applied again after a failure (la_retry_on_error ()) then takes the same recdes of the pool,
 * or a new one from outside the pool in place of the freed one.
 */
static void
la_return_recdes_to_pool (RECDES * recdes)
{
  LA_RECDES_EXTRA *extra = la_recdes_pool.extras;
  int prev_idx = (la_recdes_pool.next_idx + la_recdes_pool.num_recdes - 1) % la_recdes_pool.num_recdes;

  if (extra != NULL && &extra->recdes == recdes)
    {
      la_recdes_pool.extras = extra->next;
      la_free_extra_recdes (extra);
    }
  else if (extra == NULL && &la_recdes_pool.recdes_arr[prev_idx] == recdes)
    {
      assert (la_recdes_pool.num_assigned > 0);
      la_recdes_pool.next_idx = prev_idx;
      la_recdes_pool.num_assigned--;
    }
  else
    {
      /* not the one assigned last: it stays assigned until the flush, which is safe */
      assert (false);
    }
}

/*
 * la_release_recdes_pool() - make every recdes of the pool assignable again
 *
 * Note: call it only when no repl object points to a recdes of the pool, as after a flush.
 */
static void
la_release_recdes_pool (void)
{
  LA_RECDES_EXTRA *extra;

  while (la_recdes_pool.extras != NULL)
    {
      extra = la_recdes_pool.extras;
      la_recdes_pool.extras = extra->next;
      la_free_extra_recdes (extra);
    }

  la_recdes_pool.num_assigned = 0;
}

/*
 * la_init_recdes_pool() - initialize recdes pool
 *   return:
 *
 * Note:
 */
static int
la_init_recdes_pool (int page_size, int num_recdes)
{
  int i;
  char *p;
  RECDES *recdes;

  assert (page_size >= IO_MIN_PAGE_SIZE && page_size <= IO_MAX_PAGE_SIZE);

  /* before db_page_size changes: it tells which extra recdes area was realloced */
  la_release_recdes_pool ();

  if (la_recdes_pool.is_initialized == false)
    {
      la_recdes_pool.area = (char *) malloc (page_size * num_recdes);
      if (la_recdes_pool.area == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, page_size * num_recdes);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      la_recdes_pool.recdes_arr = (RECDES *) malloc (sizeof (RECDES) * num_recdes);
      if (la_recdes_pool.recdes_arr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (RECDES) * num_recdes);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      p = la_recdes_pool.area;
      for (i = 0; i < num_recdes; i++)
	{
	  recdes = &la_recdes_pool.recdes_arr[i];

	  recdes->data = p;
	  recdes->area_size = page_size;
	  recdes->length = 0;

	  p += page_size;
	}

      la_recdes_pool.db_page_size = page_size;
      la_recdes_pool.num_recdes = num_recdes;
      la_recdes_pool.num_assigned = 0;
      la_recdes_pool.extras = NULL;
      la_recdes_pool.is_initialized = true;
    }
  else if (la_recdes_pool.db_page_size != page_size || la_recdes_pool.num_recdes != num_recdes)
    {
      la_clear_recdes_pool ();
      return la_init_recdes_pool (page_size, num_recdes);
    }

  la_recdes_pool.next_idx = 0;

  return NO_ERROR;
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

  return (cache_pb);
}

/*
 * log_pageid_hash - hash a LOG_PAGEID key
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

  if (la_Info.rec_type == NULL)
    {
      la_Info.rec_type = (char *) malloc (DB_SIZEOF (INT16));
      if (la_Info.rec_type == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, DB_SIZEOF (INT16));
	  return false;
	}
    }

  if (la_Info.undo_unzip_ptr == NULL)
    {
      la_Info.undo_unzip_ptr = log_zip_alloc (la_Info.act_log.db_iopagesize);
      if (la_Info.undo_unzip_ptr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, la_Info.act_log.db_iopagesize);
	  return false;
	}
    }

  if (la_Info.redo_unzip_ptr == NULL)
    {
      la_Info.redo_unzip_ptr = log_zip_alloc (la_Info.act_log.db_iopagesize);
      if (la_Info.redo_unzip_ptr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, la_Info.act_log.db_iopagesize);
	  return false;
	}
    }

  return true;
}

/*
 * la_does_page_exist() - check whether page is exist
 *   return:
 *     pageid(in): the target page id
 *
 * Note
 */
static int
la_does_page_exist (LOG_PAGEID pageid)
{
  LA_CACHE_BUFFER *log_buffer;
  int log_exist = LA_PAGE_DOESNOT_EXIST;

  log_buffer = la_get_page_buffer (pageid);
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
      la_Info.repl_lists[i]->num_items = 0;
      la_Info.repl_lists[i]->is_long_trans = false;
      la_Info.repl_lists[i]->need_oos_rebuild = false;
      la_Info.repl_lists[i]->oos_rebuild_attrid = NULL_ATTRID;
      la_Info.repl_lists[i]->skip_oos_row = false;
      LSA_SET_NULL (&la_Info.repl_lists[i]->start_lsa);
      LSA_SET_NULL (&la_Info.repl_lists[i]->last_lsa);
      la_Info.repl_lists[i]->head = NULL;
      la_Info.repl_lists[i]->tail = NULL;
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

  return error;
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
  int i;
  for (i = 0; i < la_Info.cur_repl; i++)
    {
      if (la_Info.repl_lists[i]->tranid == tranid)
	{
	  return la_Info.repl_lists[i];
	}
    }
  return NULL;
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
  int i;
  int free_index = -1;
  LA_APPLY *find_apply = NULL;

  find_apply = la_find_apply_list (tranid);
  if (find_apply != NULL)
    {
      return find_apply;
    }

  /* find out the matched index */
  for (i = 0; i < la_Info.cur_repl; i++)
    {
      /* retreive the free index for the laster use */
      if (la_Info.repl_lists[i]->tranid == 0)
	{
	  free_index = i;
	  break;
	}
    }

  /* not matched, but we have free space */
  if (free_index >= 0)
    {
      la_Info.repl_lists[free_index]->tranid = tranid;
      return la_Info.repl_lists[free_index];
    }

  /* not matched, no free space */
  if (la_Info.cur_repl == la_Info.repl_cnt)
    {
      /* array is full --> realloc */
      if (la_init_repl_lists (true) == NO_ERROR)
	{
	  la_Info.repl_lists[la_Info.cur_repl]->tranid = tranid;
	  la_Info.cur_repl++;
	  return la_Info.repl_lists[la_Info.cur_repl - 1];
	}
      return NULL;
    }

  /* mot matched, no free space, array is not full */
  la_Info.repl_lists[la_Info.cur_repl]->tranid = tranid;
  la_Info.cur_repl++;
  return la_Info.repl_lists[la_Info.cur_repl - 1];
}

/*
 * la_log_copy_fromlog() - copy a portion of the log
 *   return: none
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
static void
la_log_copy_fromlog (char *rec_type, char *area, int *length, LOG_PAGEID log_pageid, PGLENGTH log_offset,
		     LOG_PAGE * log_pgptr)
{
  int rec_length = (int) sizeof (INT16);
  int copy_length;		/* Length to copy into area */
  int t_length;			/* target length */
  int area_offset = 0;		/* The area offset */
  int error = NO_ERROR;
  LOG_PAGE *pg;

  pg = log_pgptr;

  /* filter the record type */
  /* NOTES : in case of overflow page, we don't need to fetch the rectype */
  while (rec_type != NULL && rec_length > 0)
    {
      LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, 0, log_offset, log_pageid, pg);
      if (pg == NULL)
	{
	  /* TODO: huh? what happend */
	  break;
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
      LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, 0, log_offset, log_pageid, pg);
      if (pg == NULL)
	{
	  /* TODO: huh? what happend */
	  break;
	}
      copy_length = ((log_offset + t_length <= LA_LOGAREA_SIZE) ? t_length : LA_LOGAREA_SIZE - log_offset);
      memcpy (area + area_offset, (char *) (pg)->area + log_offset, copy_length);
      t_length -= copy_length;
      area_offset += copy_length;
      log_offset += copy_length;
    }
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
      return NULL;
    }

  (void) la_log_copy_fromlog (NULL, area, &length, pageid, offset, repl_log_pgptr);
  area_end = area + length;

  item = la_new_repl_item (lsa, &repl_log->lsa);
  if (item == NULL)
    {
      goto error_return;
    }

  switch (log_type)
    {
    case LOG_REPLICATION_DATA:
      {
	const char *class_name, *key_bytes, *metadata;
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

	item->class_name = db_private_strdup (NULL, class_name);
	item->packed_key_value = (char *) malloc (item->packed_key_value_length + item->rk_metadata_length);
	if (item->class_name == NULL || item->packed_key_value == NULL)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, length);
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
      ptr = or_unpack_string (ptr, &item->class_name);
      ptr = or_unpack_string (ptr, &str_value);
      db_make_string (&item->key, str_value);
      item->key.need_clear = true;
      ptr = or_unpack_string (ptr, &item->db_user);
      ptr = or_unpack_string (ptr, &item->ha_sys_prm);

      break;

    default:
      /* unknown log type */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      goto error_return;
    }

  item->log_type = log_type;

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
	  db_private_free_and_init (NULL, item->class_name);
	  pr_clear_value (&item->key);
	}

      if (item->db_user != NULL)
	{
	  db_private_free_and_init (NULL, item->db_user);
	}

      if (item->ha_sys_prm != NULL)
	{
	  db_private_free_and_init (NULL, item->ha_sys_prm);
	}

      if (item->packed_key_value != NULL)
	{
	  free_and_init (item->packed_key_value);
	}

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

static void
la_free_repl_item (LA_APPLY * apply, LA_ITEM * item)
{
  assert (apply);
  assert (item);

  la_unlink_repl_item (apply, item);

  if (item->class_name != NULL)
    {
      db_private_free_and_init (NULL, item->class_name);
      pr_clear_value (&item->key);
    }

  if (item->db_user != NULL)
    {
      db_private_free_and_init (NULL, item->db_user);
    }

  if (item->ha_sys_prm != NULL)
    {
      db_private_free_and_init (NULL, item->ha_sys_prm);
    }

  if (item->packed_key_value != NULL)
    {
      free_and_init (item->packed_key_value);
    }

  if (item->packed_prior_value != NULL)
    {
      free_and_init (item->packed_prior_value);
    }

  free_and_init (item);

  return;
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
  apply->need_oos_rebuild = false;
  apply->oos_rebuild_attrid = NULL_ATTRID;
  apply->skip_oos_row = false;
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
  apply->tranid = 0;

  return;
}

static void
la_clear_all_repl_and_commit_list (void)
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
 * la_add_node_into_la_commit_list() - add a LA_COMMIT node into the commit list
 *   return: NO_ERROR or error code
 *   tranid: the target transaction id
 *   lsa   : the target LSA of the log
 *   type  : the type of the log
 *   eot_time : timestamp of EOT
 *
 * Note:
 *     APPLY thread traverses the transaction log pages, and finds out the
 *     REPLICATION LOG record. If it meets the REPLICATION LOG record,
 *     it adds that record to the apply list for later use.
 *     When the APPLY thread meets the LOG_COMMIT record, it applies the
 *     inserted REPLICAION LOG records into the slave.
 *     The APPLY thread applies transaction with the order of LOG_COMMIT record.
 */
static int
la_add_node_into_la_commit_list (int tranid, LOG_LSA * lsa, int type, time_t eot_time)
{
  LA_COMMIT *commit;
  int error = NO_ERROR;

  commit = (LA_COMMIT *) malloc (DB_SIZEOF (LA_COMMIT));
  if (commit == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, DB_SIZEOF (LA_COMMIT));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  commit->prev = NULL;
  commit->next = NULL;
  commit->type = type;
  commit->log_record_time = eot_time;
  LSA_COPY (&commit->log_lsa, lsa);
  commit->tranid = tranid;

  if (la_Info.commit_head == NULL && la_Info.commit_tail == NULL)
    {
      la_Info.commit_head = commit;
      la_Info.commit_tail = commit;
    }
  else
    {
      commit->prev = la_Info.commit_tail;
      la_Info.commit_tail->next = commit;
      la_Info.commit_tail = commit;
    }

  return error;
}

/*
 * la_retrieve_eot_time() - Retrieve the timestamp of End of Transaction
 *   return: NO_ERROR or error code
 *   log_pgptr : pointer to the log page
 *
 * Note:
 */
static time_t
la_retrieve_eot_time (LOG_PAGE * pgptr, LOG_LSA * lsa)
{
  int error = NO_ERROR;
  LOG_REC_DONETIME *donetime;
  LOG_PAGEID pageid;
  PGLENGTH offset;
  LOG_PAGE *pg;

  pageid = lsa->pageid;
  offset = DB_SIZEOF (LOG_RECORD_HEADER) + lsa->offset;

  pg = pgptr;

  LA_LOG_READ_ALIGN (error, offset, pageid, pg);
  if (error != NO_ERROR)
    {
      /* cannot get eot time */
      return 0;
    }

  LA_LOG_READ_ADVANCE_WHEN_DOESNT_FIT (error, SSIZEOF (*donetime), offset, pageid, pg);
  if (error != NO_ERROR)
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
 *   Tranid filter rejects stale entries surviving across LOG_SYSOP_END
 *   mini-batches that happen to land on a recycled OOS slot OID.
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
  if (entry == NULL || entry->tranid != la_oos_current_tranid)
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
   * array alloc — see TODO at globals for parallel-applier migration. */
  if (la_oos_cache_hash != NULL)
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
  entry->tranid = la_oos_current_tranid;
  entry->head_oid = *head_oid;
  entry->next_chunk_oid = *next_chunk_oid;
  entry->length = payload_length;
  entry->consumed = false;
  memcpy (entry->data, payload, payload_length);

  /* mht_put overwrites a stale mapping for the same OID (cross-tx OID reuse).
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

/*
 * la_read_sql_log_lob_chunk () - SL_LOB_READ_FUNC over a chain la_add_sql_log_lob () checked: the payload of
 *   *chunk, moving *chunk to the next chunk of the chain (NULL after the last one)
 */
static const char *
la_read_sql_log_lob_chunk (const void **chunk, int *length)
{
  const LA_OOS_CACHE_ENTRY *entry = (const LA_OOS_CACHE_ENTRY *) *chunk;

  if (entry == NULL)
    {
      return NULL;
    }

  *length = entry->length;
  *chunk = OID_ISNULL (&entry->next_chunk_oid) ? NULL : la_lookup_oos_value (&entry->next_chunk_oid);
  return entry->data;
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
  /* an internal LOB stub keeps its kind in the top bits of the length, and a BLOB's length in bits */
  int kind = OR_OOS_KIND_OF (oos_length);
  DB_BIGINT length = oos_length & OR_OOS_LENGTH_MASK;
  DB_BIGINT size, offset;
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

  /* an internal LOB chain holds the plain value, not a disk image, and a streamed chain is applied (and cached)
   * chunk by chunk: check that the chain from the head holds the whole value */
  size = (kind == OR_OOS_KIND_BLOB) ? (length + 7) / 8 : length;
  offset = 0;
  chunk = entry;
  while (chunk != NULL && (DB_BIGINT) chunk->length <= size - offset)
    {
      offset += chunk->length;
      chunk = OID_ISNULL (&chunk->next_chunk_oid) ? NULL : la_lookup_oos_value (&chunk->next_chunk_oid);
    }
  if (chunk != NULL || offset != size)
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
  lob.read = la_read_sql_log_lob_chunk;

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
bridge_la_oos_cache_store (TRANID tranid, const OID * oid, const char *data, int length)
{
  la_oos_current_tranid = tranid;
  return la_cache_oos_value (oid, &oid_Null_oid, data, length);
}

int
bridge_la_oos_cache_resolve (TRANID tranid, const OID * oid, int length, TP_DOMAIN * domain, DB_VALUE * value)
{
  SM_ATTRIBUTE att;

  la_oos_current_tranid = tranid;
  memset (&att, 0, sizeof (att));
  att.domain = domain;
  att.type = domain->type;
  return la_resolve_oos_value_for_sql_log (oid, length, &att, value);
}

bool
bridge_la_oos_cache_contains (TRANID tranid, const OID * oid)
{
  la_oos_current_tranid = tranid;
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
la_get_zipped_data (LOG_RCVINDEX rcvindex, char *undo_data, int undo_length, bool is_diff, bool is_undo_zip,
		    bool is_overflow, char **rec_type, char **data, int *length)
{
  int redo_length = 0;
  int rec_len = 0;

  LOG_ZIP *undo_unzip_data = NULL;
  LOG_ZIP *redo_unzip_data = NULL;

  undo_unzip_data = la_Info.undo_unzip_ptr;
  redo_unzip_data = la_Info.redo_unzip_ptr;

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
      memcpy (*rec_type, (la_Info.redo_unzip_ptr)->log_data, rec_len);
      memcpy (*data, (la_Info.redo_unzip_ptr)->log_data + rec_len, *length);
    }
  else
    {
      memcpy (*data, (la_Info.redo_unzip_ptr)->log_data, redo_length);
    }

  return *data;
}


/*
 * la_get_undoredo_diff() - get undo/redo diff data
 *   return: next log page pointer
 */
int
la_get_undoredo_diff (LOG_PAGE ** pgptr, LOG_PAGEID * pageid, PGLENGTH * offset, bool * is_undo_zip, char **undo_data,
		      int *undo_length)
{
  int error = NO_ERROR;

  LOG_ZIP *undo_unzip_data = NULL;

  LOG_PAGE *temp_pg;
  LOG_PAGEID temp_pageid;
  PGLENGTH temp_offset;

  undo_unzip_data = la_Info.undo_unzip_ptr;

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
  la_log_copy_fromlog (NULL, *undo_data, undo_length, *pageid, *offset, *pgptr);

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
la_get_log_data (LOG_RECORD_HEADER * lrec, LOG_LSA * lsa, LOG_PAGE * pgptr, unsigned int match_rcvindex,
		 unsigned int *rcvindex, void **logs, char **rec_type, char **data, int *d_length)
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
		  error = la_get_undoredo_diff (&pg, &pageid, &offset, &is_undo_zip, &undo_data, &undo_length);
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
      la_log_copy_fromlog (NULL, *data, &zip_len, pageid, offset, pg);

      if (zip_len != 0)
	{
	  if (!log_unzip (la_Info.redo_unzip_ptr, zip_len, *data))
	    {
	      if (undo_data != NULL)
		{
		  free_and_init (undo_data);
		}
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_LZ4_DECOMPRESS_FAIL, 0);
	      return ER_IO_LZ4_DECOMPRESS_FAIL;
	    }
	}

      *data = la_get_zipped_data (diff_rcvindex, undo_data, undo_length, is_diff, is_undo_zip, is_overflow, rec_type,
				  data, &length);
      if (*data == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	}
    }
  else
    {
      /* Get Redo Data */
      la_log_copy_fromlog (rec_type ? *rec_type : NULL, *data, &length, pageid, offset, pg);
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
la_get_overflow_recdes (LOG_RECORD_HEADER * log_record, void *logs, RECDES * recdes, unsigned int rcvindex)
{
  LOG_LSA current_lsa;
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
	    la_get_log_data (current_log_record, &current_lsa, current_log_page, rcvindex, NULL, &log_info, NULL,
			     &ovf_list_data->data, &ovf_list_data->length);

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
	}
      la_release_page_buffer (current_lsa.pageid);
      LSA_COPY (&current_lsa, &current_log_record->prev_tranlsa);
    }

  assert (recdes != NULL);

  error = la_realloc_recdes_data (recdes, length);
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
la_rebuild_oos_recdes (LOG_LSA * lsa, RECDES * recdes, OID * head_oid_out)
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
	    la_get_log_data (current_log_record, &temp_lsa, current_log_page, RVOOS_INSERT, &rcvindex, &log_info,
			     &rec_type, &chunk_data, &chunk_length);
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

	  error = la_realloc_recdes_data (recdes, (int) total_data_length + OOS_RECORD_HEADER_SIZE);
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
la_get_next_update_log (LOG_RECORD_HEADER * prev_lrec, LOG_PAGE * pgptr, void **logs, char **rec_type, char **data,
			int *d_length)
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

  redo_unzip_data = la_Info.redo_unzip_ptr;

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

		  undo_length = undoredo->ulength;
		  temp_length = undoredo->rlength;
		  length = GET_ZIP_LEN (undoredo->rlength);
		  diff_rcvindex = undoredo->data.rcvindex;

		  if ((undoredo->data.rcvindex == RVHF_UPDATE || undoredo->data.rcvindex == RVHF_UPDATE_NOTIFY_VACUUM)
		      && undoredo->data.pageid == prev_log->data.pageid
		      && undoredo->data.offset == prev_log->data.offset && undoredo->data.volid == prev_log->data.volid)
		    {
		      LA_LOG_READ_ADD_ALIGN (error, log_size, offset, pageid, pg);
		      if (is_diff)
			{
			  error = la_get_undoredo_diff (&pg, &pageid, &offset, &is_undo_zip, &undo_data, &undo_length);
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

		      if (ZIP_CHECK (temp_length))
			{
			  zip_len = GET_ZIP_LEN (temp_length);
			  la_log_copy_fromlog (NULL, *data, &zip_len, pageid, offset, pg);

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
			    la_get_zipped_data (diff_rcvindex, undo_data, undo_length, is_diff, is_undo_zip, false,
						rec_type, data, &length);
			  if (*data == NULL)
			    {
			      assert (er_errid () != NO_ERROR);
			      error = er_errid ();
			    }
			}
		      else
			{
			  la_log_copy_fromlog (rec_type ? *rec_type : NULL, *data, &length, pageid, offset, pg);
			}

		      *d_length = length;

		      if (undo_data != NULL)
			{
			  free_and_init (undo_data);
			}

		      return error;
		    }
		}
	    }
	  else if (lrec->trid == prev_lrec->trid && (lrec->type == LOG_COMMIT || lrec->type == LOG_ABORT))
	    {
	      return ER_GENERIC_ERROR;
	    }
	  LSA_COPY (&lsa, &lrec->forw_lsa);
	}

      pg = la_get_page (lsa.pageid);
    }

  return error;
}

static int
la_get_relocation_recdes (LOG_RECORD_HEADER * lrec, LOG_PAGE * pgptr, unsigned int match_rcvindex, void **logs,
			  char **rec_type, RECDES * recdes)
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
      tmp_lrec = LOG_GET_LOG_RECORD_HEADER (pg, &lsa);
      if (tmp_lrec->trid != lrec->trid)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, lsa.pageid);
	  error = ER_LOG_PAGE_CORRUPTED;
	}
      else
	{
	  error =
	    la_get_log_data (tmp_lrec, &lsa, pg, RVHF_INSERT_NEWHOME, &rcvindex, logs, rec_type, &recdes->data,
			     &recdes->length);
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
la_get_recdes (LOG_LSA * lsa, LOG_PAGE * pgptr, RECDES * recdes, unsigned int *rcvindex, char *rec_type,
	       bool is_mvcc_class)
{
  LOG_RECORD_HEADER *lrec;
  LOG_PAGE *pg;
  int error = NO_ERROR;
  void *logs = NULL;

  pg = pgptr;
  lrec = LOG_GET_LOG_RECORD_HEADER (pg, lsa);

  error = la_get_log_data (lrec, lsa, pg, 0, rcvindex, &logs, &rec_type, &recdes->data, &recdes->length);

  if (error == NO_ERROR && logs != NULL)
    {
      recdes->type = *(INT16 *) (rec_type);
    }
  else
    {
      er_log_debug (ARG_FILE_LINE, "cannot get log record from LSA(%lld|%d)", LSA_AS_ARGS (lsa));
      if (error != NO_ERROR)
	{
	  return error;
	}
      else
	{
	  return ER_FAILED;
	}
    }

  /* Now.. we have to process overflow pages */
  if (*rcvindex == RVOVF_CHANGE_LINK)
    {
      /* if overflow page update */
      error = la_get_overflow_recdes (lrec, logs, recdes, RVOVF_PAGE_UPDATE);
      recdes->type = REC_BIGONE;
    }
  else if (recdes->type == REC_BIGONE)
    {
      /* if overflow page insert */
      error = la_get_overflow_recdes (lrec, logs, recdes, RVOVF_NEWPAGE_INSERT);
    }
  else if (*rcvindex == RVHF_INSERT && recdes->type == REC_ASSIGN_ADDRESS)
    {
      error = la_get_next_update_log (lrec, pg, &logs, &rec_type, &recdes->data, &recdes->length);
      if (error == NO_ERROR)
	{
	  recdes->type = *(INT16 *) (rec_type);
	  if (recdes->type == REC_BIGONE)
	    {
	      error = la_get_overflow_recdes (lrec, logs, recdes, RVOVF_NEWPAGE_INSERT);
	    }
	}
    }
  else if ((*rcvindex == RVHF_UPDATE || *rcvindex == RVHF_UPDATE_NOTIFY_VACUUM) && recdes->type == REC_RELOCATION)
    {
      error = la_get_relocation_recdes (lrec, pg, 0, &logs, &rec_type, recdes);
      if (error == NO_ERROR)
	{
	  recdes->type = *(INT16 *) (rec_type);
	}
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
 * Note:
 */
static int
la_flush_repl_items (bool immediate)
{
  int error = NO_ERROR;
  int la_err_code = ER_FAILED;
  WS_REPL_FLUSH_ERR *flush_err;
  MOP class_mop = NULL;
  const char *class_name = "UNKNOWN CLASS";
  const char *server_err_msg = "UNKOWN";
  char pkey_str[256];
  char buf[LINE_MAX];

  string_buffer sb;

  if (la_Info.num_unflushed == 0)
    {
      /* no repl object is left to point to a recdes */
      la_release_recdes_pool ();
      return NO_ERROR;
    }

  /* An OOS group has to reach the server in one call with its heap record, so hold it even past the limit; the
   * pool lends the items beyond it areas of their own. A group is one row's OOS values: LOB chunks never hold one. */
  if (immediate == false && la_Info.pending_oos_flush)
    {
      return NO_ERROR;
    }

  if (la_Info.num_unflushed >= LA_MAX_UNFLUSHED_REPL_ITEMS || immediate == true)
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
	      snprintf (pkey_str, sizeof (pkey_str) - 1, "%s", sb.get_buffer ());

	      if (LC_IS_FLUSH_INSERT (flush_err->operation) == true)
		{
		  la_err_code = ER_HA_LA_FAILED_TO_APPLY_INSERT;
		  if (la_Info.insert_counter > 0)
		    {
		      la_Info.insert_counter--;
		    }
		}
	      else if (LC_IS_FLUSH_UPDATE (flush_err->operation) == true)
		{
		  la_err_code = ER_HA_LA_FAILED_TO_APPLY_UPDATE;
		  if (la_Info.update_counter > 0)
		    {
		      la_Info.update_counter--;
		    }
		}
	      else if (flush_err->operation == LC_FLUSH_DELETE)
		{
		  la_err_code = ER_HA_LA_FAILED_TO_APPLY_DELETE;
		  if (la_Info.delete_counter > 0)
		    {
		      la_Info.delete_counter--;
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

	      la_Info.fail_counter++;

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
	  la_Info.fail_counter++;
	  __gv_loc_repl.ws_clear_all_repl_errors_of_error_link ();

	  er_stack_push ();
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LC_FAILED_TO_FLUSH_REPL_ITEMS, 1, error);
	  er_stack_pop ();

	  return ER_LC_FAILED_TO_FLUSH_REPL_ITEMS;
	}

      la_Info.num_unflushed = 0;
      la_Info.pending_oos_flush = false;
      __gv_loc_repl.ws_clear_all_repl_objs ();
      la_release_recdes_pool ();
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
la_repl_add_object (MOP classop, LA_ITEM * item, RECDES * recdes)
{
  int error = NO_ERROR;
  SM_CLASS *class_;
  int pruning_type = DB_NOT_PARTITIONED_CLASS;
  int operation = 0;
  OID *class_oid;
  bool has_index = false;

  assert (classop != NULL && item != NULL);

  class_oid = ws_oid (classop);

  error = au_fetch_class (classop, &class_, AU_FETCH_READ, AU_SELECT);
  if (error != NO_ERROR)
    {
      return error;
    }

  error = sm_flush_objects (classop);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (item->item_type != RVREPL_DATA_DELETE)
    {
      error = sm_partitioned_class_type (classop, &pruning_type, NULL, NULL);
      if (error != NO_ERROR)
	{
	  return error;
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

  has_index = classobj_class_has_indexes (class_);

  error =
    __gv_loc_repl.ws_add_to_repl_obj_list (class_oid, item->packed_key_value, item->packed_key_value_length,
					   item->rk_metadata, item->rk_metadata_length, recdes, operation, has_index,
					   item->packed_prior_value, item->packed_prior_value_length,
					   item->serial_issue, item->oos_attrid);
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
la_log_apply_error (const char *op_name, int err_id, LA_ITEM * item, int error)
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

  la_Info.fail_counter++;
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
 *   item(in): replication item
 *
 * Note:
 *      . fetch the class info
 *      . create a replication object to be flushed and add it to a link
 *      . If la_enable_sql_logging(config param is ha_enable_sql_logging) is enabled, the query is written to a file.
 */
static int
la_apply_delete_log (LA_ITEM * item)
{
  DB_OBJECT *class_obj;

  int error = la_flush_repl_items (false);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* find out class object by class name */
  class_obj = db_find_class (item->class_name);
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

  error = la_repl_add_object (class_obj, item, NULL);

end:
  if (error != NO_ERROR)
    {
      la_log_apply_error ("apply_delete", ER_HA_LA_FAILED_TO_APPLY_DELETE, item, error);
    }
  else
    {
      la_Info.delete_counter++;
      la_Info.num_unflushed++;
      la_Info.pending_oos_flush = false;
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
      matches = repl_key_matches_digest (item->rk_metadata, item->rk_metadata_length, local, length);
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
 *   item : replication item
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
la_apply_update_log (LA_ITEM * item)
{
  int error = NO_ERROR;
  unsigned int rcvindex;
  RECDES *recdes = NULL;
  LOG_PAGE *pgptr = NULL;
  LOG_PAGEID old_pageid = NULL_PAGEID;
  DB_OBJECT *class_obj;

  error = la_flush_repl_items (false);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* get the target log page */
  old_pageid = item->target_lsa.pageid;
  pgptr = la_get_page (old_pageid);
  if (pgptr == NULL)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  recdes = la_assign_recdes_from_pool ();
  if (recdes == NULL)
    {
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }

  /* retrieve the target record description */
  error = la_get_recdes (&item->target_lsa, pgptr, recdes, &rcvindex, la_Info.rec_type, false);
  if (error != NO_ERROR)
    {
      goto end;
    }

  if (recdes->type == REC_ASSIGN_ADDRESS || recdes->type == REC_RELOCATION)
    {
      er_log_debug (ARG_FILE_LINE, "apply_update : rectype.type = %d\n", recdes->type);
      error = ER_FAILED;

      goto end;
    }

  if (rcvindex != RVHF_UPDATE && rcvindex != RVOVF_CHANGE_LINK && rcvindex != RVHF_MVCC_INSERT
      && rcvindex != RVHF_UPDATE_NOTIFY_VACUUM && rcvindex != RVHF_INSERT_NEWHOME)
    {
      er_log_debug (ARG_FILE_LINE, "apply_update : rcvindex = %d\n", rcvindex);
      error = ER_FAILED;

      goto end;
    }

  class_obj = db_find_class (item->class_name);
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

  error = la_repl_add_object (class_obj, item, recdes);

end:
  if (error != NO_ERROR)
    {
      if (recdes != NULL)
	{
	  la_return_recdes_to_pool (recdes);
	}
      la_log_apply_error ("apply_update", ER_HA_LA_FAILED_TO_APPLY_UPDATE, item, error);
    }
  else
    {
      la_Info.update_counter++;
      la_Info.num_unflushed++;
      la_Info.pending_oos_flush = false;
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
 *
 * Note:
 *      The dummy item does not carry data. It only marks a boundary so that the
 *      following RVREPL_OOS_INSERT can be rebuilt from multiple OOS chunks.
 */
static int
la_apply_dummy_oos_log (LA_APPLY * apply, LA_ITEM * item)
{
  if (apply->need_oos_rebuild)
    {
      /* Set the error, as la_apply_repl_log () decides by it whether to apply the item again. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "a multi-chunk mark of an OOS insert follows another one");
      la_log_apply_error ("apply_dummy_oos", ER_HA_LA_FAILED_TO_APPLY_INSERT, item, ER_HA_GENERIC_ERROR);
      return ER_HA_GENERIC_ERROR;
    }

  apply->need_oos_rebuild = true;
  apply->oos_rebuild_attrid = item->oos_attrid;
  return NO_ERROR;
}

/*
 * la_apply_oos_insert_log() - apply an OOS insert log to the target slave
 *   return: NO_ERROR or error code
 *   apply(in/out): apply list state
 *   item(in): OOS replication item
 *
 * Note:
 *      OOS INSERT and UPDATE both emit RVREPL_OOS_INSERT items before the
 *      heap row item.  This function applies the OOS chunk record and, when
 *      sql logging is enabled, caches the assembled OOS value so the later
 *      heap INSERT/UPDATE sql.log path can reconstruct the column value.
 */
static int
la_apply_oos_insert_log (LA_APPLY * apply, LA_ITEM * item)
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

  error = la_flush_repl_items (false);
  if (error != NO_ERROR)
    {
      return error;
    }

  class_obj = db_find_class (item->class_name);
  if (class_obj == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();

      goto end;
    }

  recdes = la_assign_recdes_from_pool ();
  if (recdes == NULL)
    {
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();
      goto end;
    }

  if (rebuild_oos)
    {
      /* Multi-chunk: walk WAL and concatenate; capture chunk_index=0 OID. */
      error = la_rebuild_oos_recdes (&item->target_lsa, recdes, &oos_head_oid);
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
      error = la_get_recdes (&item->target_lsa, pgptr, recdes, &rcvindex, la_Info.rec_type, false);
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
      er_log_debug (ARG_FILE_LINE, "apply_insert : rectype.type = %d\n", recdes->type);
      error = ER_FAILED;

      goto end;
    }

  if (rcvindex != RVOOS_INSERT)
    {
      er_log_debug (ARG_FILE_LINE, "apply_insert : rcvindex = %d\n", rcvindex);
      error = ER_FAILED;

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

  error = la_repl_add_object (class_obj, item, recdes);

end:
  if (error != NO_ERROR)
    {
      /* the OOS row state stays for the item applied again; la_skip_oos_row_item () drops it if it is skipped */
      if (recdes != NULL)
	{
	  la_return_recdes_to_pool (recdes);
	}
      la_log_apply_error ("apply_insert", ER_HA_LA_FAILED_TO_APPLY_INSERT, item, error);
    }
  else
    {
      if (la_enable_sql_logging)
	{
	  la_note_oos_item (false, item->oos_attrid);
	}
      apply->need_oos_rebuild = false;
      apply->oos_rebuild_attrid = NULL_ATTRID;
      la_Info.insert_counter++;
      la_Info.num_unflushed++;

      /* An ordinary OOS record must be forced with the heap record that refers to it (the server fills the
       * placeholder with the OID the same call produced). An internal LOB chunk must not hold the flush back:
       * the chain has any length, the slave rebuilds it across calls, and holding it would keep it in memory. */
      la_Info.pending_oos_flush = (item->item_type != RVREPL_INTERNAL_LOB_INSERT);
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
 *
 * Note:
 *      The marker carries no record. It names a column (by attribute id) of the heap row that follows:
 *      the slave's fixup gives that row the stub of the slave's own previous version, and the row's sql.log line
 *      omits the column, which the UPDATE did not assign.
 */
static int
la_apply_oos_reuse_log (LA_APPLY * apply, LA_ITEM * item)
{
  int error = NO_ERROR;
  DB_OBJECT *class_obj;

  error = la_flush_repl_items (false);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (apply->need_oos_rebuild)
    {
      /* a multi-chunk boundary announces an OOS insert, not a reused chain. Set the error, as
       * la_apply_repl_log () decides by it whether to apply the item again. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
	      "an OOS reuse item follows the multi-chunk mark of an OOS insert");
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

  error = la_repl_add_object (class_obj, item, NULL);

end:
  if (error != NO_ERROR)
    {
      /* the OOS row state stays for the item applied again; la_skip_oos_row_item () drops it if it is skipped */
      la_log_apply_error ("apply_oos_reuse", ER_HA_LA_FAILED_TO_APPLY_UPDATE, item, error);
    }
  else
    {
      if (la_enable_sql_logging)
	{
	  la_note_oos_item (true, item->oos_attrid);
	}
      la_Info.num_unflushed++;
      la_Info.pending_oos_flush = true;
    }

  return error;
}

/*
 * la_apply_insert_log() - apply the insert log to the target slave
 *   return: NO_ERROR or error code
 *   item(in): replication item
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
la_apply_insert_log (LA_ITEM * item)
{
  int error = NO_ERROR;
  DB_OBJECT *class_obj;
  LOG_PAGE *pgptr = NULL;
  unsigned int rcvindex;
  RECDES *recdes = NULL;
  LOG_PAGEID old_pageid = NULL_PAGEID;
  bool is_mvcc_class;

  error = la_flush_repl_items (false);
  if (error != NO_ERROR)
    {
      return error;
    }

  class_obj = db_find_class (item->class_name);
  if (class_obj == NULL)
    {
      assert (er_errid () != NO_ERROR);
      error = er_errid () == NO_ERROR ? ER_FAILED : er_errid ();

      goto end;
    }

  recdes = la_assign_recdes_from_pool ();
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
  error = la_get_recdes (&item->target_lsa, pgptr, recdes, &rcvindex, la_Info.rec_type, is_mvcc_class);
  if (error != NO_ERROR)
    {
      goto end;
    }

  if (recdes->type == REC_ASSIGN_ADDRESS || recdes->type == REC_RELOCATION)
    {
      er_log_debug (ARG_FILE_LINE, "apply_insert : rectype.type = %d\n", recdes->type);
      error = ER_FAILED;

      goto end;
    }

  if (rcvindex != RVHF_INSERT && rcvindex != RVHF_MVCC_INSERT)
    {
      er_log_debug (ARG_FILE_LINE, "apply_insert : rcvindex = %d\n", rcvindex);
      error = ER_FAILED;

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

  error = la_repl_add_object (class_obj, item, recdes);

end:
  if (error != NO_ERROR)
    {
      /* the OOS items of the row stay waiting for the item applied again; la_skip_oos_row_item () frees them if it
       * is skipped */
      if (recdes != NULL)
	{
	  la_return_recdes_to_pool (recdes);
	}
      la_log_apply_error ("apply_insert", ER_HA_LA_FAILED_TO_APPLY_INSERT, item, error);
    }
  else
    {
      la_Info.insert_counter++;
      la_Info.num_unflushed++;
      la_Info.pending_oos_flush = false;
    }

  if (old_pageid != NULL_PAGEID)
    {
      la_release_page_buffer (old_pageid);
    }

  return error;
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
la_apply_statement_log (LA_ITEM * item)
{
  const char *stmt_text = NULL;
  int error = NO_ERROR, error2 = NO_ERROR;
  const char *error_msg = "";
  DB_OBJECT *user = NULL, *save_user = NULL;
  char sql_log_err[LINE_MAX];
  bool is_ddl = false;
  bool need_set_user = true;
  int res;

  error = la_flush_repl_items (true);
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
	  la_Info.schema_counter++;
	}
      else if (item->item_type == CUBRID_STMT_INSERT)
	{
	  la_Info.insert_counter += res;
	}
      else if (item->item_type == CUBRID_STMT_DELETE)
	{
	  la_Info.delete_counter += res;
	}
      else if (item->item_type == CUBRID_STMT_UPDATE)
	{
	  la_Info.update_counter += res;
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

      la_Info.fail_counter++;
    }
  return error;
}

/*
 * la_skip_oos_row_item() - drop the OOS row state that an item leaves when it is skipped after a failure
 *   return: none
 *   apply(in/out): apply list state
 *   item(in): the item that failed and is not applied again
 *
 * Note: an item that fails leaves the OOS row state as it was, so that la_apply_repl_log () can apply it again
 *       (la_retry_on_error ()). Once the item is skipped instead, the OOS items of its row that wait for the heap
 *       record are freed, or the next flush would send them without a heap record, or with the heap record of
 *       another row. A skipped OOS item would leave the heap record without its OOS value, so the rest of the row
 *       is skipped as well (la_skip_rest_of_oos_row ()).
 *       The recdes of the freed OOS items go back to the pool, or a long transaction that keeps a row unflushed
 *       and skips many rows would hold them up to its end: no flush comes before LA_MAX_UNFLUSHED_REPL_ITEMS items
 *       wait. They are the recdes assigned last, so they go back the last one first.
 */
static void
la_skip_oos_row_item (LA_APPLY * apply, LA_ITEM * item)
{
  WS_REPL_OBJ *obj, *next_obj;

  if (item->log_type != LOG_REPLICATION_DATA)
    {
      return;
    }

  switch (item->item_type)
    {
    case RVREPL_DUMMY_OOS_RECORD:
    case RVREPL_OOS_INSERT:
    case RVREPL_INTERNAL_LOB_INSERT:
    case RVREPL_OOS_REUSE:
      apply->skip_oos_row = true;
      break;

    case RVREPL_DATA_INSERT:
    case RVREPL_DATA_UPDATE_START:
    case RVREPL_DATA_UPDATE_END:
    case RVREPL_DATA_UPDATE:
    case RVREPL_DATA_DELETE:
      /* the item ends its row */
      break;

    default:
      return;
    }

  apply->need_oos_rebuild = false;
  apply->oos_rebuild_attrid = NULL_ATTRID;
  for (obj = __gv_loc_repl.ws_detach_trailing_oos_repl_objs (); obj != NULL; obj = next_obj)
    {
      next_obj = obj->next;
      if (obj->recdes != NULL)
	{
	  la_return_recdes_to_pool (obj->recdes);
	}
      if (LC_IS_FLUSH_INSERT_OOS (obj->operation))
	{
	  la_Info.insert_counter--;
	}
      la_Info.num_unflushed--;
      __gv_loc_repl.ws_free_repl_obj (obj);
    }
  la_Info.pending_oos_flush = false;
}

/*
 * la_skip_rest_of_oos_row() - skip an item of a row whose OOS item was skipped (la_skip_oos_row_item ())
 *   return: true if the item is skipped, false if it is to be applied
 *   apply(in/out): apply list state
 *   item(in): the next item to apply
 *
 * Note: the other OOS items of the row are skipped, up to the heap record, which ends the row; the heap record
 *       counts as a failure.
 */
static bool
la_skip_rest_of_oos_row (LA_APPLY * apply, LA_ITEM * item)
{
  if (!apply->skip_oos_row)
    {
      return false;
    }

  if (item->log_type == LOG_REPLICATION_DATA)
    {
      switch (item->item_type)
	{
	case RVREPL_DUMMY_OOS_RECORD:
	case RVREPL_OOS_INSERT:
	case RVREPL_INTERNAL_LOB_INSERT:
	case RVREPL_OOS_REUSE:
	  return true;

	case RVREPL_DATA_INSERT:
	case RVREPL_DATA_UPDATE_START:
	case RVREPL_DATA_UPDATE_END:
	case RVREPL_DATA_UPDATE:
	  er_stack_push ();
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1,
		  "the row is not applied, as one of its OOS values was not applied");
	  er_stack_pop ();
	  if (item->item_type == RVREPL_DATA_INSERT)
	    {
	      la_log_apply_error ("apply_insert", ER_HA_LA_FAILED_TO_APPLY_INSERT, item, ER_HA_GENERIC_ERROR);
	    }
	  else
	    {
	      la_log_apply_error ("apply_update", ER_HA_LA_FAILED_TO_APPLY_UPDATE, item, ER_HA_GENERIC_ERROR);
	    }
	  apply->skip_oos_row = false;
	  return true;

	default:
	  break;
	}
    }

  /* the row ended without a heap record */
  apply->skip_oos_row = false;
  return false;
}

#if defined(CUBRID_UNIT_TEST_ENABLED)
/* the apply list of the bridges below: its OOS row state carries over from one item to the next */
static LA_APPLY bridge_la_apply;

/*
 * bridge_la_set_apply() - set the OOS row state of the apply list of the bridges
 */
void
bridge_la_set_apply (bool need_oos_rebuild, bool skip_oos_row)
{
  memset (&bridge_la_apply, 0, sizeof (bridge_la_apply));
  bridge_la_apply.need_oos_rebuild = need_oos_rebuild;
  bridge_la_apply.skip_oos_row = skip_oos_row;
}

void
bridge_la_get_apply (bool * need_oos_rebuild, bool * skip_oos_row)
{
  *need_oos_rebuild = bridge_la_apply.need_oos_rebuild;
  *skip_oos_row = bridge_la_apply.skip_oos_row;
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
 *   skip(in): skip the item as la_apply_repl_log () does, instead of leaving it to be applied again
 *
 * Note: without a database connection db_find_class () fails, and so does the item.
 */
int
bridge_la_fail_repl_item (int item_type, bool skip)
{
  LA_APPLY *apply = &bridge_la_apply;
  LA_ITEM item;
  int error = ER_FAILED;

  bridge_la_make_item (&item, item_type);

  switch (item_type)
    {
    case RVREPL_OOS_INSERT:
      error = la_apply_oos_insert_log (apply, &item);
      break;
    case RVREPL_OOS_REUSE:
      error = la_apply_oos_reuse_log (apply, &item);
      break;
    case RVREPL_DUMMY_OOS_RECORD:
      error = la_apply_dummy_oos_log (apply, &item);
      break;
    case RVREPL_DATA_INSERT:
      error = la_apply_insert_log (&item);
      break;
    case RVREPL_DATA_DELETE:
      error = la_apply_delete_log (&item);
      break;
    default:
      assert (false);
    }

  if (error != NO_ERROR && skip)
    {
      la_skip_oos_row_item (apply, &item);
    }

  return error;
}

/*
 * bridge_la_skip_rest_of_oos_row() - whether la_apply_repl_log () skips the next item of the row
 */
bool
bridge_la_skip_rest_of_oos_row (int item_type)
{
  LA_ITEM item;

  bridge_la_make_item (&item, item_type);
  return la_skip_rest_of_oos_row (&bridge_la_apply, &item);
}

void
bridge_la_set_unflushed (int num_unflushed, bool pending_oos_flush, unsigned long insert_counter)
{
  la_Info.num_unflushed = num_unflushed;
  la_Info.pending_oos_flush = pending_oos_flush;
  la_Info.insert_counter = insert_counter;
}

void
bridge_la_get_unflushed (int *num_unflushed, bool * pending_oos_flush, unsigned long *insert_counter)
{
  *num_unflushed = la_Info.num_unflushed;
  *pending_oos_flush = la_Info.pending_oos_flush;
  *insert_counter = la_Info.insert_counter;
}

int
bridge_la_init_recdes_pool (int page_size, int num_recdes)
{
  return la_init_recdes_pool (page_size, num_recdes);
}

void
bridge_la_clear_recdes_pool (void)
{
  la_clear_recdes_pool ();
}

/* the recdes of an item applied: la_apply_*_log () takes it from the pool */
RECDES *
bridge_la_assign_recdes_from_pool (void)
{
  return la_assign_recdes_from_pool ();
}

void
bridge_la_get_recdes_pool (int *num_assigned, int *num_extras)
{
  LA_RECDES_EXTRA *extra;

  *num_assigned = la_recdes_pool.num_assigned;
  *num_extras = 0;
  for (extra = la_recdes_pool.extras; extra != NULL; extra = extra->next)
    {
      (*num_extras)++;
    }
}
#endif

/*
 * la_apply_repl_log() - apply the log to the target slave
 *   return: NO_ERROR or error code
 *   tranid: the target transaction id
 *   rectype: the target log record type
 *   final_pageid : the final pageid
 *
 * Note:
 *    This function is called when the APPLY thread meets the LOG_COMMIT
 *    record.
 */
static int
la_apply_repl_log (int tranid, int rectype, LOG_LSA * commit_lsa, int *total_rows, LOG_PAGEID final_pageid)
{
  LA_ITEM *item = NULL;
  LA_ITEM *next_item = NULL;
  int error = NO_ERROR;
  int errid;
  LA_APPLY *apply;
  int apply_repl_log_cnt = 0;
  char buf[256];
  static unsigned int total_repl_items = 0;
  bool release_pb = false;
  bool has_more_commit_items = false;

  apply = la_find_apply_list (tranid);
  if (apply == NULL)
    {
      return NO_ERROR;
    }

  /* Scope subsequent OOS sql.log cache lookups (la_cache_*, la_find_*, la_resolve_*)
   * to this transaction.  The cache itself may legitimately survive across
   * LOG_SYSOP_END mini-batches, but a stale entry from a previous transaction
   * with the same chunk OID must not be matched by the current one. */
  la_oos_current_tranid = tranid;

  if (rectype == LOG_ABORT)
    {
      la_clear_oos_cache ();
      la_clear_applied_info (apply);
      return NO_ERROR;
    }

  if (apply->head == NULL || LSA_LE (commit_lsa, &la_Info.last_committed_lsa))
    {
      if (rectype == LOG_SYSOP_END)
	{
	  la_free_all_repl_items (apply);
	}
      else
	{
	  la_clear_applied_info (apply);
	}

      la_clear_oos_cache ();
      return NO_ERROR;
    }

  error = la_lock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, la_Info.log_path);
  assert_release (error == NO_ERROR);

  string_buffer sb;

  item = apply->head;
  while (item)
    {
      error = NO_ERROR;

      total_repl_items++;
      release_pb = ((total_repl_items % LA_MAX_REPL_ITEM_WITHOUT_RELEASE_PB) == 0) ? true : false;

      if (final_pageid != NULL_PAGEID && release_pb == true)
	{
	  la_release_all_page_buffers (final_pageid);
	}

      if (LSA_GT (&item->lsa, &la_Info.last_committed_rep_lsa) && la_need_filter_out (item) == false
	  && la_skip_rest_of_oos_row (apply, item) == false)
	{
	  if (item->log_type == LOG_REPLICATION_DATA)
	    {
	      switch (item->item_type)
		{
		case RVREPL_DATA_UPDATE_START:
		case RVREPL_DATA_UPDATE_END:
		case RVREPL_DATA_UPDATE:
		  error = la_apply_update_log (item);
		  break;

		case RVREPL_DATA_INSERT:
		  error = la_apply_insert_log (item);
		  break;

		case RVREPL_OOS_INSERT:
		case RVREPL_INTERNAL_LOB_INSERT:
		  error = la_apply_oos_insert_log (apply, item);
		  break;

		case RVREPL_DUMMY_OOS_RECORD:
		  error = la_apply_dummy_oos_log (apply, item);
		  break;

		case RVREPL_OOS_REUSE:
		  error = la_apply_oos_reuse_log (apply, item);
		  break;

		case RVREPL_DATA_DELETE:
		  error = la_apply_delete_log (item);
		  break;

		default:
		  er_log_debug (ARG_FILE_LINE, "apply_repl_log : log_type %d item_type %d\n", item->log_type,
				item->item_type);

		  assert_release (false);
		}
	    }
	  else if (item->log_type == LOG_REPLICATION_STATEMENT)
	    {
	      error = la_apply_statement_log (item);
	    }
	  else
	    {
	      er_log_debug (ARG_FILE_LINE, "apply_repl_log : log_type %d item_type %d\n", item->log_type,
			    item->item_type);

	      assert_release (false);
	    }

	  apply_repl_log_cnt++;

	  if (error == NO_ERROR)
	    {
	      LSA_COPY (&la_Info.committed_rep_lsa, &item->lsa);
	    }
	  else
	    {
	      /* reconnect to server due to error while flushing repl items, or memory ran out */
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

	      if (ER_IS_SERVER_DOWN_ERROR (errid))
		{
		  error = ER_NET_CANT_CONNECT_SERVER;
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

	      la_skip_oos_row_item (apply, item);
	    }
	}

      /* INSERT/UPDATE SQL decoding has finished and the item will not retry.
       * The current protocol publishes fresh OOS values before each heap row;
       * no later row consumes these decoded entries. A column the master's
       * UPDATE reused consumes no entry: its marker makes the row's sql.log line
       * omit it (CBRD-27230).
       * Unresolved entries remain available to pending rows across SYSOP_END. */
      if (item->log_type == LOG_REPLICATION_DATA
	  && (item->item_type == RVREPL_DATA_INSERT || item->item_type == RVREPL_DATA_UPDATE
	      || item->item_type == RVREPL_DATA_UPDATE_START || item->item_type == RVREPL_DATA_UPDATE_END))
	{
	  la_release_consumed_oos_values ();
	  la_forget_oos_row ();
	}
      next_item = la_get_next_repl_item (item, apply->is_long_trans, &apply->last_lsa);
      la_free_repl_item (apply, item);
      item = next_item;

      if ((item != NULL) && LSA_GT (&item->lsa, commit_lsa))
	{
	  assert (rectype == LOG_SYSOP_END);
	  has_more_commit_items = true;
	  break;
	}
    }

end:
  *total_rows += apply_repl_log_cnt;

  if (rectype == LOG_SYSOP_END)
    {
      if (has_more_commit_items)
	{
	  la_free_and_add_next_repl_item (apply, item, commit_lsa);
	}
      else
	{
	  la_free_all_repl_items (apply);
	}
    }
  else
    {
      la_clear_applied_info (apply);
    }

  if (!(rectype == LOG_SYSOP_END && has_more_commit_items))
    {
      la_clear_oos_cache ();
    }

  return error;
}

/*
 * la_apply_commit_list() - apply the log to the target slave
 *   return: NO_ERROR or error code
 *   lsa   : the target LSA of the log
 *   final_pageid : the final pageid
 *
 * Note:
 *    This function is called when the APPLY thread meets the LOG_COMMIT
 *    record.
 */
static int
la_apply_commit_list (LOG_LSA * lsa, LOG_PAGEID final_pageid)
{
  LA_COMMIT *commit;
  int error = NO_ERROR;

  LSA_SET_NULL (lsa);

  commit = la_Info.commit_head;
  if (commit && (commit->type == LOG_COMMIT || commit->type == LOG_SYSOP_END || commit->type == LOG_ABORT))
    {
      error = la_apply_repl_log (commit->tranid, commit->type, &commit->log_lsa, &la_Info.total_rows, final_pageid);
      if (error != NO_ERROR)
	{
	  er_log_debug (ARG_FILE_LINE, "apply_commit_list : error %d while apply_repl_log\n", error);
	}

      LSA_COPY (lsa, &commit->log_lsa);

      if (commit->type == LOG_COMMIT)
	{
	  la_Info.log_record_time = commit->log_record_time;
	}

      if (commit->next != NULL)
	{
	  commit->next->prev = NULL;
	}
      la_Info.commit_head = commit->next;
      if (la_Info.commit_head == NULL)
	{
	  la_Info.commit_tail = NULL;
	}

      free_and_init (commit);
    }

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
  LA_COMMIT *commit, *commit_next;

  apply = la_find_apply_list (tranid);
  if (apply)
    {
      la_clear_applied_info (apply);
    }

  for (commit = la_Info.commit_head; commit; commit = commit_next)
    {
      commit_next = commit->next;

      if (commit->tranid == tranid)
	{
	  if (commit->next)
	    {
	      commit->next->prev = commit->prev;
	    }
	  else
	    {
	      la_Info.commit_tail = commit->prev;
	    }

	  if (commit->prev)
	    {
	      commit->prev->next = commit->next;
	    }
	  else
	    {
	      la_Info.commit_head = commit->next;
	    }

	  commit->next = NULL;
	  commit->prev = NULL;

	  free_and_init (commit);
	}
    }

  if (la_Info.commit_head == NULL)
    {
      la_Info.commit_tail = NULL;
    }

  return;
}

static LA_ITEM *
la_get_next_repl_item (LA_ITEM * item, bool is_long_trans, LOG_LSA * last_lsa)
{
  if (is_long_trans)
    {
      return la_get_next_repl_item_from_log (item, last_lsa);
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
la_get_next_repl_item_from_log (LA_ITEM * item, LOG_LSA * last_lsa)
{
  LOG_LSA prev_repl_lsa;
  LOG_LSA curr_lsa;
  LOG_PAGE *curr_log_page;
  LOG_RECORD_HEADER *prev_repl_log_record = NULL;
  LOG_RECORD_HEADER *curr_log_record;
  LA_ITEM *next_item = NULL;

  LSA_COPY (&prev_repl_lsa, &item->lsa);
  LSA_COPY (&curr_lsa, &item->lsa);

  while (!LSA_ISNULL (&curr_lsa))
    {
      curr_log_page = la_get_page (curr_lsa.pageid);
      curr_log_record = LOG_GET_LOG_RECORD_HEADER (curr_log_page, &curr_lsa);

      if (prev_repl_log_record == NULL)
	{
	  prev_repl_log_record = (LOG_RECORD_HEADER *) malloc (sizeof (LOG_RECORD_HEADER));
	  if (prev_repl_log_record == NULL)
	    {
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
	      assert (next_item);

	      break;
	    }

	}
      la_release_page_buffer (curr_lsa.pageid);
      LSA_COPY (&curr_lsa, &curr_log_record->forw_lsa);
    }

  if (prev_repl_log_record)
    {
      free_and_init (prev_repl_log_record);
    }

  return next_item;
}


static int
la_log_record_process (LOG_RECORD_HEADER * lrec, LOG_LSA * final, LOG_PAGE * pg_ptr)
{
  LA_APPLY *apply = NULL;
  int error = NO_ERROR;
  LOG_LSA lsa_apply;
  LOG_PAGEID final_pageid;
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

  if ((lrec->type != LOG_END_OF_LOG && lrec->type != LOG_DUMMY_HA_SERVER_STATE) && lrec->trid != LOG_SYSTEM_TRANID
      && LSA_ISNULL (&lrec->prev_tranlsa))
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
      if (la_does_page_exist (final->pageid + 1) && la_does_page_exist (final->pageid) == LA_PAGE_EXST_IN_ARCHIVE_LOG)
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
    case LOG_COMMIT:
      /* apply the replication log to the slave */
      if (LSA_GT (final, &la_Info.committed_lsa))
	{
	  /* add the repl_list to the commit_list */
	  if (lrec->type == LOG_SYSOP_END)
	    {
	      eot_time = 0;
	    }
	  else
	    {
	      eot_time = la_retrieve_eot_time (pg_ptr, final);
	    }

	  error = la_add_node_into_la_commit_list (lrec->trid, final, lrec->type, eot_time);
	  if (error != NO_ERROR)
	    {
	      la_applier_need_shutdown = true;
	      return error;
	    }

	  /* in case of delayed/time-bound replication */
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

	  final_pageid = (pg_ptr) ? pg_ptr->hdr.logical_pageid : NULL_PAGEID;
	  do
	    {
	      error = la_apply_commit_list (&lsa_apply, final_pageid);
	      if (error == ER_NET_CANT_CONNECT_SERVER)
		{
		  switch (er_errid ())
		    {
		    case ER_TM_SERVER_DOWN_UNILATERALLY_ABORTED:
		      break;
		    case ER_LK_UNILATERALLY_ABORTED:
		      break;
		    default:
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_SERVER_COMM_ERROR, 1,
			      "cannot connect with server");
		      return error;
		    }
		}
	      else if (error == ER_HA_LA_EXCEED_MAX_MEM_SIZE)
		{
		  la_applier_need_shutdown = true;
		  return error;
		}
	      else if (LA_IS_RESTART_ERROR (error))
		{
		  return error;
		}
	      else if (error == ER_TDE_CIPHER_IS_NOT_LOADED)
		{
		  la_applier_need_shutdown = true;
		  return error;
		}

	      if (!LSA_ISNULL (&lsa_apply))
		{
		  LSA_COPY (&(la_Info.committed_lsa), &lsa_apply);

		  if (lrec->type == LOG_COMMIT)
		    {
		      la_Info.commit_counter++;
		    }
		}
	    }
	  while (!LSA_ISNULL (&lsa_apply));	/* if lsa_apply is not null then there is the replication log applying
						 * to the slave */
	}
      else
	{
	  la_free_repl_items_by_tranid (lrec->trid);
	}
      break;

    case LOG_ABORT:
      error = la_add_node_into_la_commit_list (lrec->trid, final, LOG_ABORT, 0);
      if (error != NO_ERROR)
	{
	  la_applier_need_shutdown = true;
	  return error;
	}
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
      else if (la_is_repl_lists_empty ())
	{
	  (void) la_update_ha_apply_info_log_record_time (ha_server_state->at_time);
	  error = la_log_commit (true);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
      break;

    default:
      break;
    }				/* switch(lrec->type) */

  /* if this is the last record of the archive log.. we have to fetch the next page. So, increase the pageid, but we
   * don't know the exact offset of the next record. the offset would be adjusted after getting the next log page */
  if (lrec->forw_lsa.pageid == -1 || lrec->type <= LOG_SMALLER_LOGREC_TYPE || lrec->type >= LOG_LARGER_LOGREC_TYPE)
    {
      if (la_does_page_exist (final->pageid) == LA_PAGE_EXST_IN_ARCHIVE_LOG)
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

  la_Info.is_source_lost = (node->flags & HB_VERDICT_NODE_SOURCE_LOST) != 0;
  la_Info.peer_wait_reason = node->wait_reason;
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
 * la_check_lost_source() - check whether the log the source has not sent is to be given up
 *   log_hdr(in): the copied log header of this loop
 *
 * Note: la_Info.is_failing_over is set when the source is dead with a copied log that is not synchronized,
 *       cub_master declared it lost, and the local server is to-be-active (heartbeat fails over to it). The local
 *       server is asked once a second while it matters, less often otherwise. la_change_state () asks it again
 *       right before it reports done at a cut.
 *       While it is not set and the local server waits to-be-active for this source, the applier tells why, when
 *       the reason changes and every LA_WAIT_WARNING_INTERVAL_IN_SECS: an operator who restarts heartbeat to end
 *       the wait makes cub_master forget it heard the source.
 *       Once the source is cut, the applier keeps in the cut file that the local server became active: the cut
 *       records past it are then skipped whatever cub_master says later (la_skip_tail_record ()).
 */
static void
la_check_lost_source (const LOG_HEADER * log_hdr)
{
  bool is_dead_short;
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
  else if (!LSA_ISNULL (&la_Info.cut_lsa) && !la_Info.cut_active_seen
	   && (la_Info.verdict.flags & HB_VERDICT_VALID_PROMOTION)
	   && la_Info.verdict.epoch.start == la_Info.cut_epoch.start
	   && la_Info.verdict.epoch.seq == la_Info.cut_epoch.seq)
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
  else
    {
      ask_interval = LA_IDLE_STATE_ASK_INTERVAL_IN_SECS;
    }

  if ((is_dead_short || la_Info.is_source_lost || (!LSA_ISNULL (&la_Info.cut_lsa) && !la_Info.cut_active_seen))
      && now - la_Info.local_state_asked_time >= ask_interval)
    {
      /* HA_SERVER_STATE_NA asks the current state without changing it. it is also what a failed request returns */
      la_Info.local_server_state = boot_change_ha_mode (HA_SERVER_STATE_NA, false, 0);
      la_Info.local_state_asked_time = now;
      la_Info.local_state_epoch = la_Info.verdict.epoch;

      if (!LSA_ISNULL (&la_Info.cut_lsa) && !la_Info.cut_active_seen
	  && la_Info.local_server_state == HA_SERVER_STATE_ACTIVE)
	{
	  la_Info.cut_active_seen = true;
	  la_save_cut_file ();
	}
    }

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

  la_Info.is_failing_over = is_dead_short && la_Info.is_source_lost
    && la_Info.local_server_state == HA_SERVER_STATE_TO_BE_ACTIVE;

  /* the local server waits for this source, which cub_master does not declare lost */
  if (is_dead_short && !la_Info.is_source_lost && la_Info.local_server_state == HA_SERVER_STATE_TO_BE_ACTIVE)
    {
      if (la_Info.peer_wait_reason != la_Info.last_wait_reason)
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "the source node (%s@%s) is not declared lost by the heartbeat of this node "
				  "(wait reason %s): waiting for the rest of its log", la_slave_db_name, la_peer_host,
				  la_wait_reason_string (la_Info.peer_wait_reason));
	  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	  la_Info.last_wait_reason = la_Info.peer_wait_reason;
	  la_Info.last_wait_warning_time = now;
	}
      else if (now - la_Info.last_wait_warning_time >= LA_WAIT_WARNING_INTERVAL_IN_SECS)
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "the local server is still to-be-active, waiting for the rest of the log of the source "
				  "node (%s@%s), which is not declared lost by the heartbeat of this node (wait reason %s). "
				  "start the source node, or accept losing its log that was not received with "
				  "'cubrid changemode -m active --force'", la_slave_db_name, la_peer_host,
				  la_wait_reason_string (la_Info.peer_wait_reason));
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	  la_Info.last_wait_warning_time = now;
	}
    }
  else
    {
      la_Info.last_wait_reason = HB_WAIT_NONE;
    }

  /* cub_master does not hear the source, but its log still arrives: heartbeat may be cut from it alone */
  if (!is_dead_short && log_hdr->ha_server_state != HA_SERVER_STATE_DEAD && la_Info.is_source_lost
      && la_Info.local_server_state == HA_SERVER_STATE_TO_BE_ACTIVE)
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
	  er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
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
  LOG_LSA old_cut_lsa, old_cut_end_lsa;
  HB_EPOCH old_epoch;
  bool old_active_seen, old_done_sent, old_skipping, old_halted;

  is_same_cut = !LSA_ISNULL (&la_Info.cut_lsa) && LSA_EQ (&la_Info.cut_lsa, cut_lsa);
  LSA_COPY (&old_cut_lsa, &la_Info.cut_lsa);
  LSA_COPY (&old_cut_end_lsa, &la_Info.cut_end_lsa);
  old_epoch = la_Info.cut_epoch;
  old_active_seen = la_Info.cut_active_seen;
  old_done_sent = la_Info.cut_done_sent;
  old_skipping = la_Info.is_skipping_tail;
  old_halted = la_Info.is_tail_halted;

  /* the skip of an earlier cut reached the end of the received log again: the source was lost again before it
   * restarted. the local server may have served writes after the earlier cut: what was known of it stays */
  is_active_kept = (is_same_cut && old_active_seen) || old_skipping;

  LSA_COPY (&la_Info.cut_lsa, cut_lsa);
  LSA_SET_NULL (&la_Info.cut_end_lsa);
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
      la_Info.cut_epoch = old_epoch;
      la_Info.cut_active_seen = old_active_seen;
      la_Info.cut_done_sent = old_done_sent;
      la_Info.is_skipping_tail = old_skipping;
      la_Info.is_tail_halted = old_halted;
      /* the file keeps the old cut, which is the one in la_Info again */
      la_Info.is_cut_file_dirty = false;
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
 *       applier, and where their skip ended (NULL while it has not).
 */
static int
la_save_cut_file (void)
{
  FILE *fp;
  int dir_fd;
  char tmp_path[PATH_MAX + 8];
  char buffer[LINE_MAX];
  bool is_written;

  /* write a whole file, rename it and sync the directory, so that a crash leaves the old file or the new one */
  snprintf (tmp_path, sizeof (tmp_path), "%s.tmp", la_Info.cut_path);
  fp = fopen (tmp_path, "w");
  is_written = fp != NULL
    && fprintf (fp, "%lld %lld %d %lld %d %d %d %d %lld %d\n", (long long int) la_Info.act_log.log_hdr->db_creation,
		LSA_AS_ARGS (&la_Info.cut_lsa), (long long int) la_Info.cut_epoch.start, la_Info.cut_epoch.seq,
		la_Info.cut_active_seen ? 1 : 0, la_Info.cut_done_sent ? 1 : 0, la_Info.is_tail_halted ? 1 : 0,
		LSA_AS_ARGS (&la_Info.cut_end_lsa)) >= 0 && fflush (fp) == 0 && fsync (fileno (fp)) == 0;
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
				  la_Info.cut_path, LSA_AS_ARGS (&la_Info.cut_lsa));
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
			  LSA_AS_ARGS (&la_Info.cut_lsa), la_Info.cut_path);
  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
  return ER_HA_GENERIC_ERROR;
}

/*
 * la_read_cut_lsa() - read where the applier reported done on the received log of a lost source
 *
 * Note: a file of three fields has no epoch: its records past the cut stop the applier (la_skip_tail_record ()).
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
  int count;
  char buffer[LINE_MAX];

  LSA_SET_NULL (&la_Info.cut_lsa);
  LSA_SET_NULL (&la_Info.cut_end_lsa);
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

  count = fscanf (fp, "%lld %lld %d %lld %d %d %d %d %lld %d", &db_creation, &pageid, &offset, &epoch_start,
		  &epoch_seq, &active_seen, &done_sent, &halted, &end_pageid, &end_offset);
  fclose (fp);

  if ((count != 3 && count != 10) || db_creation != (long long int) la_Info.act_log.log_hdr->db_creation)
    {
      snprintf_dots_truncate (buffer, sizeof (buffer) - 1, "removed %s (%s@%s): it does not belong to the copied log",
			      la_Info.cut_path, la_slave_db_name, la_peer_host);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
      (void) la_unlink_cut_file ();
      return;
    }

  la_Info.cut_lsa.pageid = pageid;
  la_Info.cut_lsa.offset = offset;
  if (count == 10)
    {
      la_Info.cut_epoch.start = epoch_start;
      la_Info.cut_epoch.seq = epoch_seq;
      la_Info.cut_active_seen = active_seen != 0;
      la_Info.cut_done_sent = done_sent != 0;
      la_Info.is_tail_halted = halted != 0;
      la_Info.cut_end_lsa.pageid = end_pageid;
      la_Info.cut_end_lsa.offset = end_offset;
      if (la_Info.is_tail_halted)
	{
	  snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
				  "the applier of %s@%s stopped at the log past the cut %lld|%d before it restarted, and "
				  "stops there again: see the error logged then. rebuild the node, or remove %s",
				  la_slave_db_name, la_peer_host, LSA_AS_ARGS (&la_Info.cut_lsa), la_Info.cut_path);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
	}
    }
  else
    {
      /* reported done, as only then the old format was written */
      la_Info.cut_done_sent = true;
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
 * la_end_tail_skip() - end the skip at the record la_Info.final_lsa
 *   reason(in): why, to notify
 *
 * Note: the catalog keeps a required LSA before the cut until it is updated: if the applier restarts before that,
 *       it reads the skipped records again. So the file keeps where the skip ended before the catalog moves, and a
 *       restarted applier skips the same records, and no more (la_skip_tail_record ()). The file goes only when the
 *       catalog keeps a required LSA at or past where the skip ended (la_log_commit). It is updated here, as no
 *       transaction may commit for long after the skip (the source may be standby and write no replication log).
 */
static void
la_end_tail_skip (const char *reason)
{
  char buffer[LINE_MAX];
  int error;

  snprintf_dots_truncate (buffer, sizeof (buffer) - 1, "the skip of the log past the cut %lld|%d ended (%s@%s): %s",
			  LSA_AS_ARGS (&la_Info.cut_lsa), la_slave_db_name, la_peer_host, reason);
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);

  LSA_COPY (&la_Info.cut_end_lsa, &la_Info.final_lsa);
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
 *       - otherwise (the promotion ended, or the cut has no epoch): stop. The local server may have been active
 *         for a moment between two checks of it, and then its writes and the source's tail both exist.
 *       A stop is kept in the cut file: a restarted applier stops again.
 *       The records are skipped up to where the source stops being the active it was: the record of its crash
 *       recovery when it restarts, or the record of its state when it becomes standby or maintenance. An active
 *       server writes the record of its state every second (log_check_ha_delay_info_execute), so a state of active
 *       does not end the skip. Past that, it is a source again. The transactions unfinished at the cut never
 *       commit on the local server either. While skipping, a split-brain seen later stops the skip.
 *       A restarted applier that finds where the skip ended in the file skips the same records again.
 */
static LA_TAIL_ACTION
la_skip_tail_record (const LOG_RECORD_HEADER * lrec, LOG_PAGE * pg_ptr)
{
  LOG_REC_HA_SERVER_STATE *ha_server_state;
  char buffer[LINE_MAX];
  bool is_epoch_in_progress;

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
      if (!la_Info.is_skipping_tail)
	{
	  la_clear_all_repl_and_commit_list ();
	  la_Info.is_skipping_tail = true;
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

      la_clear_all_repl_and_commit_list ();
      la_Info.is_skipping_tail = true;

      snprintf_dots_truncate (buffer, sizeof (buffer) - 1,
			      "the source (%s@%s) came back with the log it wrote past %lld|%d after the local server "
			      "failed over from there (epoch %lld.%d). skip it up to where the source restarts or becomes "
			      "standby", la_slave_db_name, la_peer_host, LSA_AS_ARGS (&la_Info.cut_lsa),
			      (long long int) la_Info.cut_epoch.start, la_Info.cut_epoch.seq);
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, buffer);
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

static int
la_change_state (void)
{
  int error = NO_ERROR;
  int new_state = HA_LOG_APPLIER_STATE_NA;
  bool is_cut = false;
  char buffer[1024];

  if (la_Info.last_server_state == la_Info.act_log.log_hdr->ha_server_state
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
	  if (la_Info.apply_state != HA_LOG_APPLIER_STATE_WORKING)
	    {
	      /* notify to slave db */
	      new_state = HA_LOG_APPLIER_STATE_WORKING;
	    }
	}
      else if (la_is_done_state (la_Info.act_log.log_hdr->ha_server_state))
	{
	  if (la_Info.apply_state != HA_LOG_APPLIER_STATE_DONE)
	    {
	      /* notify to slave db */
	      new_state = HA_LOG_APPLIER_STATE_DONE;

	      /* clear all repl_lists */
	      if (la_Info.act_log.log_hdr->ha_server_state != HA_SERVER_STATE_DEAD)
		{
		  la_clear_all_repl_and_commit_list ();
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
	  if (la_Info.apply_state != HA_LOG_APPLIER_STATE_WORKING
	      && la_Info.apply_state != HA_LOG_APPLIER_STATE_RECOVERING)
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

      /* force commit when state is changing */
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
	  la_Info.local_server_state = boot_change_ha_mode (HA_SERVER_STATE_NA, false, 0);
	  la_Info.local_state_asked_time = hb_monotonic_msecs () / 1000;
	  la_Info.local_state_epoch = la_Info.verdict.epoch;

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
 * la_log_commit() -
 *   return: NO_ERROR or error code
 */
static int
la_log_commit (bool update_commit_time)
{
  int res;
  int error = NO_ERROR;

  (void) la_find_required_lsa (&la_Info.required_lsa);

  la_Info.append_lsa = la_Info.act_log.log_hdr->append_lsa;
  la_Info.eof_lsa = la_Info.act_log.log_hdr->eof_lsa;

  if (update_commit_time)
    {
      la_Info.log_commit_time = time (0);
    }

  error = la_flush_repl_items (true);
  if (error != NO_ERROR)
    {
      return error;
    }

  res = la_update_ha_last_applied_info ();
  if (res > 0)
    {
      error = la_commit_transaction ();

      /* the catalog keeps a required LSA past the skip of a dead source's tail: its cut is not needed anymore.
       * if the file cannot be removed, keep cut_end_lsa to try again at the next commit; a cut left behind would
       * make a restarted applier skip records again. */
      if (error == NO_ERROR && !LSA_ISNULL (&la_Info.cut_end_lsa) && la_Info.required_lsa >= la_Info.cut_end_lsa
	  && la_unlink_cut_file () == NO_ERROR)
	{
	  LSA_SET_NULL (&la_Info.cut_end_lsa);
	}
    }
  else
    {
      la_Info.fail_counter++;

      er_log_debug (ARG_FILE_LINE, "log applied but cannot update last committed LSA (%lld|%d)",
		    LSA_AS_ARGS (&la_Info.committed_lsa));
      if (ER_IS_SERVER_DOWN_ERROR (res))
	{
	  error = ER_NET_CANT_CONNECT_SERVER;
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_GENERIC_ERROR, 1, "failed to update _db_ha_apply_info");
	  error = NO_ERROR;
	}
    }

  return error;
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
la_commit_transaction (void)
{
  int error = NO_ERROR;
  static int last_time = 0;
  static unsigned long long last_applied_item = 0;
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
      last_applied_item =
	la_Info.insert_counter + la_Info.update_counter + la_Info.delete_counter + la_Info.fail_counter;
    }

  error = db_commit_transaction ();
  if (error != NO_ERROR)
    {
      return error;
    }

  curr_time = time (NULL);
  diff_time = curr_time - last_time;

  curr_applied_item = la_Info.insert_counter + la_Info.update_counter + la_Info.delete_counter + la_Info.fail_counter;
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

      if (need_commit == true || la_Info.is_apply_info_updated == true)
	{
	  error = la_log_commit (need_commit);
	  if (error == NO_ERROR)
	    {
	      /* sync with new one */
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

      LA_SLEEP (3, 0);
    }

  assert_release ((*lockf_vdes) != NULL_VOLDES);

  la_Info.is_role_changed = false;

  return error;
}


static int
la_unlock_dbname (int *lockf_vdes, char *db_name, bool clear_owner)
{
  int error = NO_ERROR;
  int result;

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

  if (clear_owner)
    {
      LA_SLEEP (60, 0);
    }

  return error;
}

static void
la_init (const char *log_path, const int max_mem_size)
{
  static unsigned long start_vsize = 0;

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
  LSA_SET_NULL (&la_Info.final_lsa);
  LSA_SET_NULL (&la_Info.last_committed_lsa);
  LSA_SET_NULL (&la_Info.last_committed_rep_lsa);
  LSA_SET_NULL (&la_Info.cut_lsa);
  LSA_SET_NULL (&la_Info.cut_end_lsa);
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
  la_Info.peer_wait_reason = LA_WAIT_NO_VERDICT;
  la_Info.local_server_state = HA_SERVER_STATE_NA;
  la_Info.local_state_asked_time = 0;
  la_Info.last_wait_reason = HB_WAIT_NONE;
  la_Info.last_wait_warning_time = 0;
  la_Info.lost_connected_since = 0;

  la_Info.last_deleted_archive_num = -1;
  la_Info.is_role_changed = false;
  la_Info.is_apply_info_updated = false;

  la_Info.max_mem_size = max_mem_size;
  /* check vsize when it started */
  if (!start_vsize)
    {
      start_vsize = la_get_mem_size ();
    }
  la_Info.start_vsize = start_vsize;
  la_Info.start_time = time (NULL);

  la_Info.last_time_archive_deleted = la_Info.start_time;

  la_Info.db_lockf_vdes = NULL_VOLDES;

  la_Info.num_unflushed = 0;
  la_Info.pending_oos_flush = false;

  la_recdes_pool.is_initialized = false;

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

static void
la_shutdown (void)
{
  int i;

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

      error = la_unlock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, clear_owner);
      if (error == NO_ERROR)
	{
	  la_Info.db_lockf_vdes = NULL_VOLDES;
	}
      else
	{
	  assert_release (false);
	}
    }

  if (la_Info.rec_type != NULL)
    {
      free_and_init (la_Info.rec_type);
    }

  if (la_Info.undo_unzip_ptr != NULL)
    {
      log_zip_free (la_Info.undo_unzip_ptr);
      la_Info.undo_unzip_ptr = NULL;
    }
  if (la_Info.redo_unzip_ptr != NULL)
    {
      log_zip_free (la_Info.redo_unzip_ptr);
      la_Info.redo_unzip_ptr = NULL;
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

      free_and_init (la_Info.cache_pb);
    }

  /* OOS sql.log cache: drop entries via la_clear_oos_cache (mht_clear keeps
   * the bucket array alive across transactions) and then release the table
   * itself.  Without this destroy path, the bucket array would leak ~8KB on
   * applier shutdown / HA failover. */
  la_clear_oos_cache ();
  if (la_oos_cache_hash != NULL)
    {
      mht_destroy (la_oos_cache_hash);
      la_oos_cache_hash = NULL;
    }

  if (la_Info.repl_lists)
    {
      for (i = 0; i < la_Info.repl_cnt; i++)
	{
	  if (la_Info.repl_lists[i] != NULL)
	    {
	      free_and_init (la_Info.repl_lists[i]);
	    }
	}

      free_and_init (la_Info.repl_lists);
    }

  if (la_Info.act_log.hdr_page)
    {
      free_and_init (la_Info.act_log.hdr_page);
    }

  if (db_get_client_type () == DB_CLIENT_TYPE_LOG_APPLIER)
    {
      __gv_loc_repl.ws_clear_all_repl_objs ();
    }

  if (la_recdes_pool.is_initialized == true)
    {
      la_clear_recdes_pool ();
    }

  la_Info.num_unflushed = 0;
  la_Info.pending_oos_flush = false;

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
 *   applied_final_lsa(in/out): information for delayed applying copied log
 *
 */
int
la_get_applied_log_info (const char *database_name, const char *log_path, bool check_replica_info,
			 bool verbose, LOG_LSA * applied_final_lsa)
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

  if (LA_LOG_IS_IN_ARCHIVE (la_Info.required_lsa.pageid))
    {
      error = la_find_archive_num (&required_arv_num, la_Info.required_lsa.pageid);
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
    }
  /* check if delay history is filled up */
  else if (delay_hist[delay_hist_idx] >= 0)
    {
      avg_delay = la_get_avg (delay_hist, LA_NUM_DELAY_HISTORY);

      if (delay < avg_delay)
	{
	  *time_commit_interval /= 2;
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
  int now = 0, last_eof_time = 0;
  LOG_LSA last_eof_lsa;
  int time_commit_interval;
  int delay_hist[LA_NUM_DELAY_HISTORY];
  int remove_arv_interval_in_secs;
  int max_arv_count_to_delete = 0;

  assert (database_name != NULL);
  assert (log_path != NULL);

  la_applier_need_shutdown = false;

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
      return error;
    }

  /* init cache buffer */
  la_Info.cache_pb = la_init_cache_pb ();
  if (la_Info.cache_pb == NULL)
    {
      er_log_debug (ARG_FILE_LINE, "Cannot initialize cache page buffer");
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* get log header info. page size. start_page id, etc */
  error = la_find_log_pagesize (&la_Info.act_log, la_Info.log_path, la_slave_db_name, true);
  if (error != NO_ERROR)
    {
      er_log_debug (ARG_FILE_LINE, "Cannot find log page size");
      return error;
    }

  error =
    la_init_cache_log_buffer (la_Info.cache_pb, la_Info.cache_buffer_size,
			      SIZEOF_LA_CACHE_LOG_BUFFER (la_Info.act_log.db_logpagesize));
  if (error != NO_ERROR)
    {
      er_log_debug (ARG_FILE_LINE, "Cannot initialize cache log buffer");
      return error;
    }

  error = la_init_recdes_pool (la_Info.act_log.db_iopagesize, LA_MAX_UNFLUSHED_REPL_ITEMS);
  if (error != NO_ERROR)
    {
      er_log_debug (ARG_FILE_LINE, "Cannot initialize recdes pool");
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
	  return error;
	}
    }
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */

  (void) heap_get_maxslotted_reclength (la_Info.maxslotted_reclength);

  er_log_debug (ARG_FILE_LINE, "la_Info.maxslotted_reclength=%d\n", la_Info.maxslotted_reclength);

  /* start the main loop */
  do
    {
      int retry_count = 0;

      /* get next LSA to be processed */
      if (la_apply_pre () == false)
	{
	  assert (er_errid () != NO_ERROR);
	  error = er_errid ();
	  la_applier_need_shutdown = true;
	  break;
	}

      /* start loop for apply */
      while (!LSA_ISNULL (&la_Info.final_lsa) && la_applier_need_shutdown == false)
	{
	  /* release all page buffers */
	  la_release_all_page_buffers (NULL_PAGEID);

	  /* we should fetch final log page from disk not cache buffer */
	  la_decache_page_buffers (la_Info.final_lsa.pageid, LOGPAGEID_MAX);

	  error = check_reinit_copylog ();
	  if (error != NO_ERROR)
	    {
	      la_applier_need_shutdown = true;
	      break;
	    }

	  if (last_nxarv_num == 0)
	    {
	      last_nxarv_num = la_Info.act_log.log_hdr->nxarv_num;
	    }

	  if (remove_arv_interval_in_secs == 0)
	    {
	      if (last_nxarv_num != la_Info.act_log.log_hdr->nxarv_num)
		{
		  max_arv_count_to_delete = INT_MAX;
		}
	    }
	  else if (time (NULL) - la_Info.last_time_archive_deleted > remove_arv_interval_in_secs)
	    {
	      max_arv_count_to_delete = 1;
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

		  if ((now - last_eof_time) >= prm_get_integer_value (PRM_ID_HA_APPLYLOGDB_LOG_WAIT_TIME_IN_SECS))
		    {
		      clear_owner = true;
		      error = la_unlock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, clear_owner);
		      assert_release (error == NO_ERROR);
		    }
		}
	      else
		{
		  last_eof_time = time (NULL);
		}

	      last_eof_lsa = final_log_hdr.eof_lsa;
	    }

	  /* check log hdr's master state */
	  if (la_Info.apply_state == HA_LOG_APPLIER_STATE_DONE
	      && (final_log_hdr.ha_server_state != HA_SERVER_STATE_ACTIVE)
	      && (final_log_hdr.ha_server_state != HA_SERVER_STATE_TO_BE_STANDBY))
	    {
	      /* if there's no replication log to be applied, we should release dbname lock */
	      clear_owner = true;
	      error = la_unlock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, clear_owner);
	      assert_release (error == NO_ERROR);

	      if (final_log_hdr.ha_server_state != HA_SERVER_STATE_DEAD)
		{
		  LSA_COPY (&la_Info.committed_lsa, &la_Info.final_lsa);
		}

	      if (LSA_GE (&la_Info.final_lsa, &la_Info.committed_lsa))
		{
		  er_log_debug (ARG_FILE_LINE, "lowest required page id is %lld",
				(long long int) la_Info.committed_lsa.pageid);

		  error = la_log_commit (false);
		  if (ER_IS_SERVER_DOWN_ERROR (error) || LA_IS_FLUSH_ERROR (error))
		    {
		      la_shutdown ();
		      return error;
		    }
		}

	      la_Info.apply_state = HA_LOG_APPLIER_STATE_RECOVERING;

	      LA_SLEEP (1, 0);
	      continue;
	    }

	  if (final_log_hdr.eof_lsa.load ().pageid < la_Info.final_lsa.pageid)
	    {
	      usleep (100 * 1000);
	      continue;
	    }

	  /* get the target page from log */
	  log_buf = la_get_page_buffer (la_Info.final_lsa.pageid);
	  LSA_COPY (&old_lsa, &la_Info.final_lsa);

	  if (log_buf == NULL)
	    {
	      if (la_applier_need_shutdown == true)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, la_Info.final_lsa.pageid);
		  error = ER_LOG_PAGE_CORRUPTED;
		  break;
		}

	      /* it can be happend when log file is not synced yet */
	      if (final_log_hdr.ha_file_status != LOG_HA_FILESTAT_SYNCHRONIZED)
		{
		  /* the applier may wait here past the end of the received log of a lost source, for the page after
		   * it: decide again the done la_change_state () did not report */
		  if (la_Info.is_state_recheck_needed)
		    {
		      (void) la_change_state ();
		    }
		  er_log_debug (ARG_FILE_LINE, "requested pageid (%lld) is not yet exist",
				(long long int) la_Info.final_lsa.pageid);
		  usleep (300 * 1000);
		  continue;
		}
	      /* request page is greater then append_lsa.(in log_header) */
	      else if (final_log_hdr.append_lsa.load ().pageid < la_Info.final_lsa.pageid)
		{
		  er_log_debug (ARG_FILE_LINE,
				"requested pageid (%lld) is greater than append_las.pageid (%lld) in log header",
				(long long int) la_Info.final_lsa.pageid,
				(long long int) final_log_hdr.append_lsa.load ().pageid);
		  usleep (100 * 1000);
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
		  la_invalidate_page_buffer (log_buf);
		  if ((final_log_hdr.ha_file_status == LOG_HA_FILESTAT_SYNCHRONIZED)
		      && ((la_Info.final_lsa.pageid + 1) <= final_log_hdr.eof_lsa.load ().pageid)
		      && (la_does_page_exist (la_Info.final_lsa.pageid + 1) != LA_PAGE_DOESNOT_EXIST))
		    {
		      const LOG_LSA hdr_append_lsa = final_log_hdr.append_lsa;

		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HA_LA_INVALID_REPL_LOG_PAGEID_OFFSET, 10,
			      log_buf->logpage.hdr.logical_pageid, log_buf->logpage.hdr.offset,
			      la_Info.final_lsa.pageid, la_Info.final_lsa.offset,
			      hdr_append_lsa.pageid, hdr_append_lsa.offset,
			      final_log_hdr.eof_lsa.load ().pageid, final_log_hdr.eof_lsa.load ().offset,
			      final_log_hdr.ha_file_status, la_Info.is_end_of_record);

		      /* make sure to target page does not exist */
		      if (la_does_page_exist (la_Info.final_lsa.pageid) == LA_PAGE_DOESNOT_EXIST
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
		  /* wait a moment and retry it */
		  usleep (100 * 1000);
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
		  break;
		}

	      /* the records a dead source wrote past where the local server failed over from */
	      tail_action = la_skip_tail_record (lrec, pg_ptr);
	      if (tail_action == LA_TAIL_RETRY || tail_action == LA_TAIL_HALT)
		{
		  la_invalidate_page_buffer (log_buf);
		  break;
		}
	      else if (tail_action == LA_TAIL_SKIP)
		{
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
	      if (error != NO_ERROR)
		{
		  if (ER_IS_SERVER_DOWN_ERROR (error))
		    {
		      la_shutdown ();
		      return ER_NET_CANT_CONNECT_SERVER;
		    }
		  else if (error == ER_HA_LA_EXCEED_MAX_MEM_SIZE)
		    {
		      la_applier_need_shutdown = true;
		      break;
		    }
		  else if (LA_IS_RESTART_ERROR (error))
		    {
		      la_shutdown ();
		      return error;
		    }

		  if (error == ER_LOG_PAGE_CORRUPTED)
		    {
		      if (la_applier_need_shutdown == true)
			{
			  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_PAGE_CORRUPTED, 1, la_Info.final_lsa.pageid);
			  error = ER_LOG_PAGE_CORRUPTED;
			  break;
			}
		      else
			{
			  /* it should be refetched and release later */
			  la_invalidate_page_buffer (log_buf);
			}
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

	  /* commit */
	  la_get_adaptive_time_commit_interval (&time_commit_interval, delay_hist);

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
	      la_applier_need_shutdown = true;
	      break;
	    }

	  if (la_Info.final_lsa.pageid >= final_log_hdr.eof_lsa.load ().pageid
	      || la_Info.final_lsa.pageid >= final_log_hdr.append_lsa.load ().pageid
	      || la_Info.is_end_of_record == true)
	    {
	      /* it should be refetched and release */
	      la_invalidate_page_buffer (log_buf);
	    }

	  if (la_Info.is_role_changed == true)
	    {
	      clear_owner = true;
	      error = la_unlock_dbname (&la_Info.db_lockf_vdes, la_slave_db_name, clear_owner);
	      assert_release (error == NO_ERROR);
	    }

	  /* there is no something new */
	  if (LSA_EQ (&old_lsa, &la_Info.final_lsa))
	    {
	      usleep (100 * 1000);
	      continue;
	    }
	}			/* while (!LSA_ISNULL (&la_Info.final_lsa) && la_applier_need_shutdown == false) */
    }
  while (la_applier_need_shutdown == false);

  if (la_Info.reinit_copylog == true)
    {
      char error_str[LINE_MAX];

      la_delete_ha_apply_info ();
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
 * la_delay_replica () -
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

	      /* applylogdb waits indefinitely */
	      select (0, NULL, NULL, NULL, NULL);
	    }
	}
      else if (replica_delay > 0)
	{
	  while ((time (NULL) - eot_time) < replica_delay)
	    {
	      LA_SLEEP (0, 100 * 1000);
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

  fprintf (out, "%*s\"commit_head\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, info->commit_head);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"commit_tail\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, info->commit_tail);
  fprintf (out, ",\n");

  fprintf (out, "%*s\"last_deleted_archive_num\": %d,\n", indent + 2, "", info->last_deleted_archive_num);
  fprintf (out, "%*s\"last_time_archive_deleted\": %ld,\n", indent + 2, "", (long) info->last_time_archive_deleted);

  fprintf (out, "%*s\"log_data\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, info->log_data);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"rec_type\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, info->rec_type);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"undo_unzip_ptr\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, info->undo_unzip_ptr);
  fprintf (out, ",\n");
  fprintf (out, "%*s\"redo_unzip_ptr\": ", indent + 2, "");
  logwr_dump_json_pointer_value (out, info->redo_unzip_ptr);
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

  fileio_make_ha_sock_name (sock_path, la_Info.log_path, TDE_HA_SOCK_NAME);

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
  strcpy (serveraddr.sun_path, sock_path);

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
