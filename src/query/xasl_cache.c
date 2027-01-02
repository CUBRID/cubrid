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
 * XASL cache.
 */

#ident "$Id$"

#include "xasl_cache.h"

#include "bind_variant.h"

#include "binaryheap.h"
#include "compile_context.h"
#include "config.h"
#include "critical_section.h"
#include "system_parameter.h"
#include "evict_oldest_heap.hpp"
#include "list_file.h"
#include "perf_monitor.h"
#include "query_executor.h"
#include "memory_segment.h"
#include "query_manager.h"
#include "statistics_sr.h"
#include "stream_to_xasl.h"
#include "thread_entry.hpp"
#include "thread_lockfree_hash_map.hpp"
#include "thread_manager.hpp"
#include "xasl_unpack_info.hpp"
#include "list_file.h"
#include "lock_table.h"		// lock_conv

#include <algorithm>
#include <assert.h>
#include <time.h>
#if defined (SERVER_MODE) && !defined (NDEBUG)
#include "resource_tracker.hpp"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define XCACHE_ENTRY_MARK_DELETED	    ((INT32) 0x80000000)
#define XCACHE_ENTRY_TO_BE_RECOMPILED	    ((INT32) 0x40000000)
#define XCACHE_ENTRY_WAS_RECOMPILED	    ((INT32) 0x20000000)
#define XCACHE_ENTRY_SKIP_TO_BE_RECOMPILED  ((INT32) 0x10000000)
#define XCACHE_ENTRY_CLEANUP		    ((INT32) 0x08000000)
#define XCACHE_ENTRY_RECOMPILED_REQUESTED   ((INT32) 0x04000000)
/* Lookup-only flag for non-mutating LRU eviction peeking (never stored on entries). */
#define XCACHE_ENTRY_EVICT_PEEK		    ((INT32) 0x02000000)
#define XCACHE_ENTRY_FLAGS_MASK		    ((INT32) 0xFF000000)

#define XCACHE_ENTRY_FIX_COUNT_MASK	    ((INT32) 0x00FFFFFF)

#if defined (SERVER_MODE)
/* Reserve a flag slot away from real tran_index (grows down from 0x80FFFFFF) and fix_count (grows up from 0x80000000). */
#define XCACHE_DAEMON_TRAN_SLOT		    ((INT32) 0x00800000)

static inline INT32
xcache_deleted_by_me_flag (void)
{
  int tran_index = logtb_get_current_tran_index ();
  int slot = (tran_index >= 0) ? tran_index : XCACHE_DAEMON_TRAN_SLOT;
  return (XCACHE_ENTRY_MARK_DELETED | XCACHE_ENTRY_FIX_COUNT_MASK) - slot;
}

#define XCACHE_ENTRY_DELETED_BY_ME xcache_deleted_by_me_flag ()
#else	/* !SERVER_MODE */		   /* SA_MODE */
#define XCACHE_ENTRY_DELETED_BY_ME (XCACHE_ENTRY_MARK_DELETED | XCACHE_ENTRY_FIX_COUNT_MASK)
#endif /* SA_MODE */

#define XCACHE_PTR_TO_KEY(ptr) ((XASL_ID *) ptr)
#define XCACHE_PTR_TO_ENTRY(ptr) ((XASL_CACHE_ENTRY *) ptr)

/* times xcache_bind_variant looks again, a millisecond apart, for the base entry of a query being
 * recompiled to take its plan variants over; the hand-over is a few statements on the recompiler */
#define XCACHE_BIND_VARIANT_HANDOVER_TRIES 100

/* the plan variants of one query, kept on its base entry (see bind_variant.h) */
struct xcache_bind_dir
{
  int checks;			/* times a client found nothing suitable in its directory (statistics) */
  int limit;			/* distinct plans the query may have: the first request's, for every client */
  int plans;			/* registered variants: distinct plans */
  int next_variant;		/* variants reserved so far: the compiles the query has made */
  int n_records;
  BIND_VARIANT_RECORD records[BIND_VARIANT_MAX_COMPILES];
  bool registered[BIND_VARIANT_MAX_COMPILES];	/* the variant is a plan of the query */
  bool resolved[BIND_VARIANT_MAX_COMPILES];	/* its compile came back, as a new plan or a known one */
  UINT64 plan_sig[BIND_VARIANT_MAX_COMPILES];
  time_t reserved_at[BIND_VARIANT_MAX_COMPILES];	/* when the compile was handed out */
};

/* xcache statistics. */
typedef struct xcache_stats XCACHE_STATS;
struct xcache_stats
{
  INT64 lookups;
  INT64 hits;
  INT64 miss;
  INT64 recompiles;
  INT64 failed_recompiles;
  INT64 deletes;
  INT64 cleanups;
  INT64 deletes_at_cleanup;
  INT64 fix;
  INT64 unfix;
  INT64 inserts;
  INT64 found_at_insert;
  INT64 rt_checks;
  INT64 rt_true;
};
#define XCACHE_STATS_INITIALIZER { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }

/* The statistics one thread counts. Only the thread that owns the thread entry of the slot writes it, so counting is a
 * plain load and store instead of an atomic read-modify-write on a line that every thread writes; the dump sums the
 * slots. A slot takes a whole 128-byte pair of cache lines (the unit the adjacent-line prefetcher pulls) so that two
 * threads never write the same line or the same pair. */
typedef struct xcache_stats_slot XCACHE_STATS_SLOT;
struct alignas (128) xcache_stats_slot
{
  XCACHE_STATS stats;
};



typedef struct xcache_cleanup_candidate XCACHE_CLEANUP_CANDIDATE;
struct xcache_cleanup_candidate
{
  XASL_ID xid;
  struct timeval time_last_used;
};

// *INDENT-OFF*
using xcache_hashmap_type = cubthread::lockfree_hashmap<xasl_id, xasl_cache_ent>;
using xcache_hashmap_iterator = xcache_hashmap_type::iterator;
// *INDENT-ON*

/* Structure to include all xasl cache global variable. It is easier to visualize the entire system when debugging. */
typedef struct xcache XCACHE;
struct xcache
{
  bool enabled;
  int soft_capacity;
  struct timeval last_cleaned_time;
  int time_threshold;
  xcache_hashmap_type hashmap;
  INT32 entry_count;
  bool logging_enabled;
  int max_clones;
  INT32 cleanup_flag;
  BINARY_HEAP *cleanup_bh;
  XCACHE_CLEANUP_CANDIDATE *cleanup_array;
  int soft_limit;
  int hard_limit;
  int max_plan_size;
  INT32 memory_usage_cache;
  INT32 memory_usage_clone;
  INT64 charged_bytes;		/* what the running clones count in the accounts of their queries */
  XCACHE_STATS stats;		/* counted by threads that have no slot, and the counts of freed slots */
  XCACHE_STATS_SLOT *stats_slots;	/* one per thread entry index (SERVER_MODE only) */
  int n_stats_slots;		/* 0 counts everything in stats */

  // *INDENT-OFF*
  xcache ()
    : enabled (false)
    , soft_capacity (0)
    , last_cleaned_time { 0, 0 }
    , time_threshold (360)
    , hashmap {}
    , entry_count (0)
    , logging_enabled (false)
    , max_clones (0)
    , cleanup_flag (0)
    , cleanup_bh (NULL)
    , cleanup_array (NULL)
    , soft_limit (0)
    , hard_limit (0)
    , max_plan_size (0)
    , memory_usage_cache (0)
    , memory_usage_clone (0)
    , charged_bytes (0)
    , stats XCACHE_STATS_INITIALIZER
    , stats_slots (NULL)
    , n_stats_slots (0)
  {
  }
  // *INDENT-ON*
};

XCACHE xcache_Global;

/* Create macro's for xcache_Global fields to access them as if they were global variables. */
#define xcache_Enabled xcache_Global.enabled
#define xcache_Soft_capacity xcache_Global.soft_capacity
#define xcache_Soft_limit xcache_Global.soft_limit
#define xcache_Hard_limit xcache_Global.hard_limit
#define xcache_Max_plan_size xcache_Global.max_plan_size
#define xcache_Memory_usage_cache xcache_Global.memory_usage_cache
#define xcache_Memory_usage_clone xcache_Global.memory_usage_clone
#define xcache_Charged_bytes xcache_Global.charged_bytes
#define xcache_Time_threshold xcache_Global.time_threshold
#define xcache_Last_cleaned_time xcache_Global.last_cleaned_time
#define xcache_Hashmap xcache_Global.hashmap
#define xcache_Entry_count xcache_Global.entry_count
#define xcache_Log xcache_Global.logging_enabled
#define xcache_Max_clones xcache_Global.max_clones
#define xcache_Cleanup_flag xcache_Global.cleanup_flag
#define xcache_Cleanup_bh xcache_Global.cleanup_bh
#define xcache_Cleanup_array xcache_Global.cleanup_array

/* A fix that no one gives back keeps the entry for ever: the debug build looks for one at the end of each request. */
#if defined (SERVER_MODE) && !defined (NDEBUG)
#define XCACHE_TRACK_FIX(xid) \
  thread_get_thread_entry_info ()->get_element_tracker ().increment (cubbase::restrack_caller::get (), 0, "plan cache fix", \
								     (xid))
#define XCACHE_TRACK_UNFIX(xid) \
  thread_get_thread_entry_info ()->get_element_tracker ().decrement_if_tracked (xid)
#else
#define XCACHE_TRACK_FIX(xid)
#define XCACHE_TRACK_UNFIX(xid)
#endif

/* Statistics */
#define XCACHE_STAT_GET(name) xcache_stat_get (offsetof (XCACHE_STATS, name))
#define XCACHE_STAT_INC(thread_p, name) \
  do \
    { \
      XCACHE_STATS *own_stats_ = xcache_own_stats (thread_p); \
      if (own_stats_ != NULL) \
	{ \
	  __atomic_store_n (&own_stats_->name, __atomic_load_n (&own_stats_->name, __ATOMIC_RELAXED) + 1, \
			    __ATOMIC_RELAXED); \
	} \
      else \
	{ \
	  ATOMIC_INC_64 (&xcache_Global.stats.name, 1); \
	} \
    } \
  while (0)

#define TIME_DIFF_SEC(t1, t2) (t1.tv_sec - t2.tv_sec)

/* entries that xcache_evict_no_list_trylock () removed for memory */
static INT64 xcache_Evicted_count = 0;

static INT64
xcache_monotonic_msec (void)
{
  struct timespec ts;

  (void) clock_gettime (CLOCK_MONOTONIC, &ts);
  return (INT64) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* xcache_Entry_descriptor - used for latch-free hash table.
 * we have to declare member functions before instantiating xcache_Entry_descriptor.
 */
static void *xcache_entry_alloc (void);
static int xcache_entry_free (void *entry);
static int xcache_entry_init (void *entry);
static int xcache_entry_uninit (void *entry);
static int xcache_copy_key (void *src, void *dest);
static int xcache_compare_key (void *key1, void *key2);
static unsigned int xcache_hash_key (void *key, int hash_table_size);

static LF_ENTRY_DESCRIPTOR xcache_Entry_descriptor = {
  offsetof (XASL_CACHE_ENTRY, stack),
  offsetof (XASL_CACHE_ENTRY, next),
  offsetof (XASL_CACHE_ENTRY, del_id),
  offsetof (XASL_CACHE_ENTRY, xasl_id),
  0,				/* No mutex. */

  /* using mutex? */
  LF_EM_NOT_USING_MUTEX,

  LF_ENTRY_DESCRIPTOR_MAX_ALLOC,
  xcache_entry_alloc,
  xcache_entry_free,
  xcache_entry_init,
  xcache_entry_uninit,
  xcache_copy_key,
  xcache_compare_key,
  xcache_hash_key,
  NULL,				/* duplicates not accepted. */
};

#define XCACHE_ATOMIC_CAS_CACHE_FLAG(xid, oldcf, newcf) (ATOMIC_CAS_32 (&(xid)->cache_flag, oldcf, newcf))

/* Cleanup */
/* what the limits allow for a plan with one clone; max_plan_cache_entries, at most 10,000, times it is within INT32 */
#define XCACHE_ENTRY_MEMORY_SIZE (176 * 1024)
/* The pool of the plans grows by segments of 512 KB, and a few plans can hold several of them. A limit of a few plans is
 * less than that: the pool would always be over it, however many plans the cleanup removes. */
#define XCACHE_MIN_POOL_LIMIT (4 * 1024 * 1024)
#define XCACHE_CLEANUP_RATIO 0.2
#define XCACHE_CLEANUP_MIN_NUM_ENTRIES 20
#define XCACHE_CLEANUP_NUM_ENTRIES(capacity) \
  (MAX ((int) (2 * XCACHE_CLEANUP_RATIO * (capacity)), XCACHE_CLEANUP_MIN_NUM_ENTRIES))


/* Recompile threshold: a plan is made again when the statistics say that a class it reads has changed by more than a
 * fifth since the plan was compiled, plus the minimum, so that a small class does not count for a few rows or pages.
 * PostgreSQL's autovacuum analyzes a table again, which invalidates the plans that read it, at a tenth and 50 rows
 * (autovacuum_analyze_scale_factor, autovacuum_analyze_threshold), and Oracle takes the statistics of a table for stale
 * at a tenth (STALE_PERCENT). A fifth is less often than these: a query that has plan variants compiles all of them
 * again, and a smaller change seldom makes another plan better. */
#define XCACHE_RT_TIMEDIFF_IN_SEC	360	/* an entry is checked once in 6 minutes at most */
#define XCACHE_RT_CHANGE_RATIO		0.2
#define XCACHE_RT_MIN_ROWS		50
#define XCACHE_RT_MIN_PAGES		10

/* Logging macro's */
#define xcache_check_logging() (xcache_Log = prm_get_bool_value (PRM_ID_XASL_CACHE_LOGGING))
#define xcache_log(...) if (xcache_Log) _er_log_debug (ARG_FILE_LINE, "XASL CACHE: " __VA_ARGS__)
#define xcache_log_error(...) if (xcache_Log) _er_log_debug (ARG_FILE_LINE, "XASL CACHE ERROR: " __VA_ARGS__)

#define XCACHE_LOG_TRAN_TEXT		  "\t tran = %d \n"
#define XCACHE_LOG_TRAN_ARGS(thrd) LOG_FIND_THREAD_TRAN_INDEX (thrd)

#define XCACHE_LOG_ERROR_TEXT		  "\t error_code = %d \n"

#define XCACHE_LOG_ENTRY_PTR_TEXT	  "\t\t entry ptr = %p \n"

#define XCACHE_LOG_SHA1_TEXT		  "\t\t\t sha1 = %08x | %08x | %08x | %08x | %08x \n"
#define XCACHE_LOG_SHA1_ARGS(sha1) SHA1_AS_ARGS (sha1)

#define XCACHE_LOG_TIME_STORED_TEXT	  "\t\t\t time stored = %d sec, %d usec \n"
#define XCACHE_LOG_EXEINFO_TEXT		  "\t\t\t user text = %s \n"					  \
					  "\t\t\t plan text = %s \n"					  \
					  "\t\t\t hash text = %s \n"
#define XCACHE_LOG_CLONE		  "\t\t\t xasl = %p \n"						  \
					  "\t\t\t xasl_buf = %p \n"

#define XCACHE_LOG_XASL_ID_TEXT(msg)									  \
  "\t\t " msg ": \n"											  \
  XCACHE_LOG_SHA1_TEXT											  \
  XCACHE_LOG_TIME_STORED_TEXT
#define XCACHE_LOG_XASL_ID_ARGS(xid)									  \
  SHA1_AS_ARGS (&(xid)->sha1),										  \
  CACHE_TIME_AS_ARGS (&(xid)->time_stored)

#define XCACHE_LOG_ENTRY_TEXT(msg)	 								  \
  "\t " msg ": \n"											  \
  XCACHE_LOG_ENTRY_PTR_TEXT										  \
  XCACHE_LOG_XASL_ID_TEXT ("xasl_id")									  \
  "\t\t sql_info: \n"											  \
  XCACHE_LOG_EXEINFO_TEXT										  \
  "\t\t n_oids = %d \n"
#define XCACHE_LOG_ENTRY_ARGS(xent)									  \
  (xent),												  \
  XCACHE_LOG_XASL_ID_ARGS (&(xent)->xasl_id),								  \
  EXEINFO_AS_ARGS(&(xent)->sql_info),									  \
  (xent)->n_related_objects
#define XCACHE_LOG_CLONE_ARGS(xclone) XASL_CLONE_AS_ARGS (xclone)

#define XCACHE_LOG_OBJECT_TEXT		  "\t\t\t oid = %d|%d|%d \n"					  \
					  "\t\t\t lock = %*s \n"					  \
					  "\t\t\t tcard = %d \n"
#define XCACHE_LOG_ENTRY_OBJECT_TEXT(msg)								  \
  "\t\t " msg ": \n"											  \
  XCACHE_LOG_OBJECT_TEXT
#define XCACHE_LOG_ENTRY_OBJECT_ARGS(xent, oidx)							  \
  OID_AS_ARGS (&(xent)->related_objects[oidx].oid),							  \
  LOCK_MODE_STR_MAX_LENGTH,                                                                               \
  lock_to_lockmode_string ((xent)->related_objects[oidx].lock),				                  \
  (xent)->related_objects[oidx].tcard

static int xcache_get_clone (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry, XASL_CLONE * xclone);
static bool xcache_entry_mark_deleted (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry);
static bool xcache_entry_set_request_recompile_flag (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry,
						     bool set_flag);
static void xcache_clone_decache (THREAD_ENTRY * thread_p, XASL_CLONE * xclone, XASL_CACHE_ENTRY * xcache_entry);
static void xcache_cleanup (THREAD_ENTRY * thread_p);
static BH_CMP_RESULT xcache_compare_cleanup_candidates (const void *left, const void *right, BH_CMP_ARG ignore_arg);
static int xcache_get_class_size (THREAD_ENTRY * thread_p, OID * class_oid, int *npages, INT64 * nrows);
static int xcache_check_recompilation_threshold (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry,
						 bool * recompile_needed);
static bool xcache_remove_query (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry);
static void xcache_invalidate_entries (THREAD_ENTRY * thread_p,
				       bool (*invalidate_check) (XASL_CACHE_ENTRY *, const void *), const void *arg);
static INT32 xcache_entry_get_entrysize (XASL_CACHE_ENTRY * xcache_entry);
static INT64 xcache_entry_get_clonesize (XASL_CACHE_ENTRY * xcache_entry);
static void xcache_entry_add_mem_size (XASL_CACHE_ENTRY * xcache_entry, INT32 size);
static void xcache_free_deleted_stream (XASL_CACHE_ENTRY * xcache_entry);
static void xcache_entry_sub_mem_size (XASL_CACHE_ENTRY * xcache_entry);
static void xcache_stat_entry_deleted (THREAD_ENTRY * thread_p, bool at_cleanup);
static void xcache_stats_slots_alloc (void);
static void xcache_stats_slots_free (void);
STATIC_INLINE XCACHE_STATS *xcache_own_stats (THREAD_ENTRY * thread_p) __attribute__ ((ALWAYS_INLINE));
static INT64 xcache_stat_get (size_t offset);
static bool xcache_entry_is_related_to_oid (XASL_CACHE_ENTRY * xcache_entry, const void *arg);
static bool xcache_entry_is_related_to_sha1 (XASL_CACHE_ENTRY * xcache_entry, const void *arg);
static XCACHE_CLEANUP_REASON xcache_need_cleanup (void);

/*
 * xcache_get_max_memory_size () - the memory the plan cache may keep in bytes, 0 when it is disabled
 *
 * Note: Computed from the parameter, which does not change while the server runs, so it is the same before
 *	 xcache_initialize ().
 */
size_t
xcache_get_max_memory_size (void)
{
  size_t max_entries = (size_t) MAX (prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_ENTRIES), 0);

  return max_entries * XCACHE_ENTRY_MEMORY_SIZE;
}

void
xcache_cap_memory_limit (size_t max_bytes)
{
  if (!xcache_Enabled)
    {
      return;
    }
  size_t capped = MIN (max_bytes, (size_t) INT32_MAX);
  if (capped < (size_t) xcache_Hard_limit)
    {
      xcache_Hard_limit = (INT32) capped;
      xcache_Soft_limit = xcache_Hard_limit * 0.8;
      xcache_Max_plan_size = xcache_Hard_limit / 4;
#if defined (SERVER_MODE)
      shmem_set_pool_limit ((size_t) xcache_Hard_limit);
#endif /* SERVER_MODE */
    }
}

/*
 * xcache_initialize () - Initialize XASL cache.
 *
 * return	 : Error Code.
 * thread_p (in) : Thread entry.
 */
int
xcache_initialize (THREAD_ENTRY * thread_p)
{
  int error_code = NO_ERROR;
  HL_HEAPID save_heapid;

  xcache_Enabled = false;

  xcache_check_logging ();

  xcache_Soft_capacity = prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_ENTRIES);
  xcache_Time_threshold = prm_get_integer_value (PRM_ID_XASL_CACHE_TIME_THRESHOLD_IN_MINUTES) * 60;

  xcache_Hard_limit = (INT32) xcache_get_max_memory_size ();
  xcache_Soft_limit = xcache_Hard_limit * 0.8;

  xcache_Memory_usage_cache = 0;
  xcache_Memory_usage_clone = 0;
  xcache_Max_plan_size = xcache_Hard_limit / 4;

  if (xcache_Soft_capacity <= 0)
    {
      xcache_log ("disabled.\n");
      return NO_ERROR;
    }

#if defined (SERVER_MODE)
  shmem_set_pool_limit (xcache_Hard_limit);
#endif /* SERVER_MODE */

  xcache_Max_clones = prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_CLONES);
  const int freelist_block_count = 2;
  const int freelist_block_size = std::max (1, xcache_Soft_capacity / freelist_block_count);
  if (xcache_Hashmap.init (xcache_Ts, THREAD_TS_XCACHE, xcache_Soft_capacity, freelist_block_size,
			   freelist_block_count, xcache_Entry_descriptor) != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error_code);
      xcache_log_error ("could not init hash table.\n");
      return error_code;
    }

  save_heapid = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_XCACHE_META));
  xcache_Cleanup_flag = 0;
  xcache_Cleanup_bh = bh_create (thread_p, XCACHE_CLEANUP_NUM_ENTRIES (xcache_Soft_capacity),
				 sizeof (XCACHE_CLEANUP_CANDIDATE), xcache_compare_cleanup_candidates, NULL);
  (void) db_change_private_heap (thread_p, save_heapid);
  if (xcache_Cleanup_bh == NULL)
    {
      xcache_Hashmap.destroy ();
      xcache_log_error ("could not init hash table.\n");
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  xcache_Cleanup_array =
    (XCACHE_CLEANUP_CANDIDATE *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META,
							xcache_Soft_capacity * sizeof (XCACHE_CLEANUP_CANDIDATE));
  if (xcache_Cleanup_array == NULL)
    {
      xcache_Hashmap.destroy ();

      save_heapid = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_XCACHE_META));
      bh_destroy (thread_p, xcache_Cleanup_bh);
      xcache_Cleanup_bh = NULL;
      (void) db_change_private_heap (thread_p, save_heapid);

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      xcache_Soft_capacity * sizeof (XCACHE_CLEANUP_CANDIDATE));
      error_code = ER_OUT_OF_VIRTUAL_MEMORY;
      return error_code;
    }

  /* set last_cleaned_time as current */
  gettimeofday (&xcache_Last_cleaned_time, NULL);

  xcache_stats_slots_alloc ();

  xcache_log ("init successful.\n");

  xcache_Enabled = true;
  return NO_ERROR;
}

/*
 * xcache_finalize () - Finalize XASL cache.
 *
 * return	     : Void.
 * thread_entry (in) : Thread entry.
 */
void
xcache_finalize (THREAD_ENTRY * thread_p)
{
  HL_HEAPID save_heapid;

  if (!xcache_Enabled)
    {
      return;
    }

  xcache_check_logging ();
  xcache_log ("finalize.\n");

  xcache_Hashmap.destroy ();

  save_heapid = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_XCACHE_META));
  if (xcache_Cleanup_bh != NULL)
    {
      bh_destroy (thread_p, xcache_Cleanup_bh);
      xcache_Cleanup_bh = NULL;
    }
  (void) db_change_private_heap (thread_p, save_heapid);

  if (xcache_Cleanup_array != NULL)
    {
      shmem_free_and_init (xcache_Cleanup_array);
    }

  xcache_stats_slots_free ();

  xcache_Enabled = false;
}

/*
 * xcache_stats_slots_alloc () - Give every thread entry its own statistics slot.
 *
 * return : Void.
 *
 * NOTE: Without slots (SA_MODE, or no memory) the statistics are counted atomically in xcache_Global.stats as before.
 */
static void
xcache_stats_slots_alloc (void)
{
#if defined (SERVER_MODE)
  /* thread entry indexes run from 0 (the main thread) to the managed thread count; thread_num_total_threads () counts
   * both */
  int n_slots = (int) thread_num_total_threads ();

  assert (xcache_Global.stats_slots == NULL);

  xcache_Global.stats_slots =
    (XCACHE_STATS_SLOT *) shmem_heap_alloc_aligned_unlimited (SHMEM_ID_XCACHE_META, alignof (XCACHE_STATS_SLOT),
							      n_slots * sizeof (XCACHE_STATS_SLOT));
  if (xcache_Global.stats_slots == NULL)
    {
      xcache_log ("could not allocate statistics slots; counting in the shared statistics.\n");
      return;
    }
  memset (xcache_Global.stats_slots, 0, n_slots * sizeof (XCACHE_STATS_SLOT));
  /* boot runs this before any worker takes a request, so no thread counts before the slots are ready */
  xcache_Global.n_stats_slots = n_slots;
#endif /* SERVER_MODE */
}

/*
 * xcache_stats_slots_free () - Move the counts of the slots to the shared statistics and free the slots.
 *
 * return : Void.
 *
 * NOTE: Called after the hash map is destroyed, so no thread counts anymore.
 */
static void
xcache_stats_slots_free (void)
{
  XCACHE_STATS_SLOT *slots = xcache_Global.stats_slots;
  int n_slots = xcache_Global.n_stats_slots;
  INT64 *shared = (INT64 *) & xcache_Global.stats;
  int n_values = (int) (sizeof (XCACHE_STATS) / sizeof (INT64));
  int i, j;

  if (slots == NULL)
    {
      return;
    }

  xcache_Global.n_stats_slots = 0;
  xcache_Global.stats_slots = NULL;
  for (i = 0; i < n_slots; i++)
    {
      for (j = 0; j < n_values; j++)
	{
	  shared[j] += ((INT64 *) & slots[i].stats)[j];
	}
    }
  shmem_free_and_init (slots);
}

/*
 * xcache_own_stats () - The statistics slot of the thread, or NULL to count in the shared statistics.
 *
 * return	 : The slot statistics or NULL.
 * thread_p (in) : Thread entry (NULL for the current thread).
 */
STATIC_INLINE XCACHE_STATS *
xcache_own_stats (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  if (xcache_Global.n_stats_slots == 0)
    {
      return NULL;
    }
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  if (thread_p->index < 0 || thread_p->index >= xcache_Global.n_stats_slots)
    {
      /* not an entry of the thread manager; count in the shared statistics */
      return NULL;
    }
  return &xcache_Global.stats_slots[thread_p->index].stats;
#else /* !SERVER_MODE */
  (void) thread_p;
  return NULL;
#endif /* !SERVER_MODE */
}

/*
 * xcache_stat_get () - Sum of a statistic over the shared statistics and every slot.
 *
 * return      : The statistic value.
 * offset (in) : Offset of the statistic in XCACHE_STATS.
 *
 * NOTE: The slots are read while their threads count, so the sum is not one instant across the slots, but no count
 *       is lost: every count is in exactly one place.
 */
static INT64
xcache_stat_get (size_t offset)
{
  INT64 value = __atomic_load_n ((INT64 *) ((char *) &xcache_Global.stats + offset), __ATOMIC_RELAXED);
  int i;

  for (i = 0; i < xcache_Global.n_stats_slots; i++)
    {
      value += __atomic_load_n ((INT64 *) ((char *) &xcache_Global.stats_slots[i].stats + offset), __ATOMIC_RELAXED);
    }
  return value;
}

// *INDENT-OFF*
xasl_cache_ent::xasl_cache_ent ()
{
  pthread_mutex_init (&cache_clones_mutex, NULL);
  bind_dir = NULL;
  bind_dir_pending = false;
  list_ht_no = -1;
  init_clone_cache ();
}

xasl_cache_ent::~xasl_cache_ent ()
{
  assert (cache_clones == NULL || cache_clones == &one_clone);
  if (bind_dir != NULL)
    {
      shmem_free_and_init (bind_dir);
    }
  pthread_mutex_destroy (&cache_clones_mutex);
}

void
xasl_cache_ent::init_clone_cache ()
{
  cache_clones = &one_clone;
  one_clone.xasl = NULL;
  one_clone.xasl_buf = NULL;
  cache_clones_capacity = 1;
  n_cache_clones = 0;
  last_clone_size = 0;
}
// *INDENT-ON*

/*
 * xcache_entry_alloc () - Allocate an XASL cache entry.
 *
 * return : Pointer to allocated memory.
 */
static void *
xcache_entry_alloc (void)
{
  XASL_CACHE_ENTRY *xcache_entry =
    (XASL_CACHE_ENTRY *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (XASL_CACHE_ENTRY));
  if (xcache_entry == NULL)
    {
      return NULL;
    }
  return placement_new (xcache_entry);
}

/*
 * xcache_entry_free () - Free an XASL cache entry.
 *
 * return     : NO_ERROR.
 * entry (in) : XASL cache entry pointer.
 */
static int
xcache_entry_free (void *entry)
{
  XASL_CACHE_ENTRY *xcache_entry = (XASL_CACHE_ENTRY *) entry;

  if (xcache_entry->cache_clones != &xcache_entry->one_clone)
    {
      /* Should be already freed? */
      assert (false);
      shmem_free_and_init (xcache_entry->cache_clones);
    }
  // *INDENT-OFF*
  xcache_entry->~xasl_cache_ent ();
  // *INDENT-ON*
  shmem_free (entry);
  return NO_ERROR;
}

/*
 * xcache_entry_init () - Initialize new XASL cache entry.
 *
 * return     : NO_ERROR.
 * entry (in) : XASL cache entry pointer.
 */
static int
xcache_entry_init (void *entry)
{
  XASL_CACHE_ENTRY *xcache_entry = XCACHE_PTR_TO_ENTRY (entry);
  /* Add here if anything should be initialized. */
  xcache_entry->related_objects = NULL;
  xcache_entry->ref_count = 0;
  xcache_entry->clr_count = 0;

  xcache_entry->sql_info.sql_hash_text = NULL;
  xcache_entry->sql_info.sql_user_text = NULL;
  xcache_entry->sql_info.sql_plan_text = NULL;
  xcache_entry->sql_text_size = 0;

  XASL_ID_SET_NULL (&xcache_entry->xasl_id);
  xcache_entry->stream.xasl_id = NULL;
  xcache_entry->stream.buffer = NULL;

  xcache_entry->free_data_on_uninit = false;
  xcache_entry->mem_size = 0;
  xcache_entry->bind_dir = NULL;
  xcache_entry->bind_dir_pending = false;
  xcache_entry->initialized = true;

  assert (xcache_entry->n_cache_clones == 0);
  return NO_ERROR;
}

#if defined (SERVER_MODE)
/* In front of a block in the plan pool. */
struct alignas (16) xcache_block_head
{
  shmem_arena_t *arena;
};
#endif /* SERVER_MODE */

/*
 * xcache_alloc_block () - memory for what a cached plan keeps beside its clones: on the server it is of the plan pool
 */
char *
xcache_alloc_block (size_t size)
{
#if defined (SERVER_MODE)
  size_t block_size = size + sizeof (xcache_block_head);
  if (!xcache_Enabled)
    {
      /* it goes with the request */
      xcache_block_head *head = (xcache_block_head *) shmem_heap_alloc_unlimited (SHMEM_ID_XCACHE_META, block_size);
      if (head == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, block_size);
	  return NULL;
	}
      head->arena = NULL;
      return (char *) (head + 1);
    }
  /* a block over an extent of the pool gets a mapping of its own */
  shmem_arena_t *arena =
    shmem_arena_create_limited ((block_size <= SHMEM_ARENA_MAX_POOL_BLOCK) ? SHMEM_ARENA_HEAD_BYTES + block_size : 0);
  if (arena == NULL)
    {
      return NULL;
    }
  xcache_block_head *head = (xcache_block_head *) shmem_arena_alloc (arena, block_size, 16);
  if (head == NULL)
    {
      shmem_arena_destroy (arena);
      return NULL;
    }
  shmem_arena_close (arena);
  head->arena = arena;
  return (char *) (head + 1);
#else /* !SERVER_MODE */
  char *block = (char *) malloc (size);
  if (block == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
    }
  return block;
#endif /* !SERVER_MODE */
}

void
xcache_free_block (char *block)
{
#if defined (SERVER_MODE)
  if (block == NULL)
    {
      return;
    }
  xcache_block_head *head = (xcache_block_head *) block - 1;
  if (head->arena != NULL)
    {
      shmem_arena_destroy (head->arena);
    }
  else
    {
      shmem_heap_free (head);
    }
#else /* !SERVER_MODE */
  free (block);
#endif /* !SERVER_MODE */
}

/* What a block took from the pool. */
static INT32
xcache_get_block_memory (const char *block, size_t size)
{
#if defined (SERVER_MODE)
  return (INT32) shmem_arena_get_held_bytes (((const xcache_block_head *) block - 1)->arena);
#else /* !SERVER_MODE */
  return (INT32) size;
#endif /* !SERVER_MODE */
}

/*
 * xcache_free_deleted_stream () - give back the stream of an entry only this thread can delete, before the entry leaves
 *				   the hash: the hash frees what a thread deleted last at the thread's next delete
 *
 * Note: who has not fixed the entry may read its key, its texts and its related objects until the hash frees it, but
 *	 never the stream.
 */
static void
xcache_free_deleted_stream (XASL_CACHE_ENTRY * xcache_entry)
{
  char *buffer = xcache_entry->stream.buffer;

  xcache_entry->stream.buffer = NULL;
  xcache_free_block (buffer);
}

/*
 * xcache_entry_add_mem_size () - Add bytes to this entry's memory size and to the global cache memory counter.
 *
 * return	     : Void.
 * xcache_entry (in) : XASL cache entry.
 * size (in)	     : Bytes to add.
 */
static void
xcache_entry_add_mem_size (XASL_CACHE_ENTRY * xcache_entry, INT32 size)
{
  ATOMIC_INC_32 (&xcache_entry->mem_size, size);
  ATOMIC_INC_32 (&xcache_Memory_usage_cache, size);
}

/*
 * xcache_entry_sub_mem_size () - Subtract this entry's memory size from the global cache memory counter.
 *
 * return	     : Void.
 * xcache_entry (in) : XASL cache entry.
 */
static void
xcache_entry_sub_mem_size (XASL_CACHE_ENTRY * xcache_entry)
{
  /* Take and clear in one step; a concurrent fixer may still be adding to mem_size. */
  ATOMIC_INC_32 (&xcache_Memory_usage_cache, -ATOMIC_TAS_32 (&xcache_entry->mem_size, 0));
}

/*
 * xcache_stat_entry_deleted () - Update statistics when an entry is removed from the cache.
 *
 * return	     : Void.
 * thread_p (in)     : Thread entry.
 * at_cleanup (in)   : True if the entry was evicted by cleanup.
 */
static void
xcache_stat_entry_deleted (THREAD_ENTRY * thread_p, bool at_cleanup)
{
  if (at_cleanup)
    {
      XCACHE_STAT_INC (thread_p, deletes_at_cleanup);
    }
  else
    {
      XCACHE_STAT_INC (thread_p, deletes);
    }
  perfmon_inc_stat (thread_p, PSTAT_PC_NUM_DELETE);
  ATOMIC_INC_32 (&xcache_Entry_count, -1);
}

/*
 * xcache_entry_uninit () - Uninitialize XASL cache entry.
 *
 * return     : NO_ERROR.
 * entry (in) : XASL cache entry pointer.
 */
static int
xcache_entry_uninit (void *entry)
{
  XASL_CACHE_ENTRY *xcache_entry = XCACHE_PTR_TO_ENTRY (entry);
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();

  /* 1. not fixed
   * 2. or was deleted
   * 3. or was claimed & retired immediately. */
  assert ((xcache_entry->xasl_id.cache_flag & XCACHE_ENTRY_FIX_COUNT_MASK) == 0
	  || (xcache_entry->xasl_id.cache_flag & XCACHE_ENTRY_MARK_DELETED)
	  || ((xcache_entry->xasl_id.cache_flag & XCACHE_ENTRY_FIX_COUNT_MASK) == 1
	      && !xcache_entry->free_data_on_uninit));

  if (!xcache_entry->initialized)
    {
      /* Already uninitialized? */
      assert (false);
      return NO_ERROR;
    }

  if (xcache_entry->free_data_on_uninit)
    {
      xcache_log ("uninit an entry from cache and free its data: \n"
		  XCACHE_LOG_ENTRY_TEXT ("xasl cache entry") XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));

      /* the texts and the related objects are one block */
      xcache_free_block (xcache_entry->sql_info.sql_hash_text);
      xcache_entry->sql_info.sql_hash_text = NULL;
      xcache_entry->related_objects = NULL;

      XASL_ID_SET_NULL (&xcache_entry->xasl_id);

      /* Free XASL clones. */
      assert (xcache_entry->n_cache_clones == 0
	      || (xcache_Max_clones > 0 && xcache_entry->n_cache_clones <= xcache_Max_clones));
      while (xcache_entry->n_cache_clones > 0)
	{
	  xcache_clone_decache (thread_p, &xcache_entry->cache_clones[--xcache_entry->n_cache_clones], xcache_entry);
	}

      if (xcache_entry->cache_clones != &xcache_entry->one_clone)
	{
	  /* Free cache clones. */
	  assert (xcache_entry->cache_clones_capacity > 0);
	  shmem_free (xcache_entry->cache_clones);
	  xcache_entry->cache_clones = &xcache_entry->one_clone;
	  xcache_entry->one_clone.xasl = NULL;
	  xcache_entry->one_clone.xasl_buf = NULL;
	  xcache_entry->cache_clones_capacity = 1;
	}
      if (xcache_entry->stream.buffer != NULL)
	{
	  xcache_free_block (xcache_entry->stream.buffer);
	  xcache_entry->stream.buffer = NULL;
	}
    }
  else
    {
      xcache_log ("uninit an entry without freeing its data: \n"
		  XCACHE_LOG_ENTRY_TEXT ("xasl cache entry") XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
      xcache_entry->related_objects = NULL;
      xcache_entry->sql_info.sql_hash_text = NULL;
      xcache_entry->sql_info.sql_plan_text = NULL;
      xcache_entry->sql_info.sql_user_text = NULL;
      XASL_ID_SET_NULL (&xcache_entry->xasl_id);

      assert (xcache_entry->n_cache_clones == 0);
    }
  if (xcache_entry->bind_dir != NULL)
    {
      /* the query's plan variants go with its base entry: the next execution starts over */
      shmem_free_and_init (xcache_entry->bind_dir);
    }
  xcache_entry->initialized = false;
  return NO_ERROR;
}

/*
 * xcache_copy_key () - Dummy copy key function; XASL cache entry and its key are initialized before being inserted.
 *
 * return    : NO_ERROR.
 * src (in)  : Dummy key source.
 * dest (in) : Dummy key destination.
 */
static int
xcache_copy_key (void *src, void *dest)
{
  /* Key is already set before insert. */
  XASL_ID *xid = (XASL_ID *) dest;
  THREAD_ENTRY *thread_p = NULL;

#if !defined (NDEBUG)
  assert (xid->cache_flag == 1);	/* One reader, no flags. */
#endif /* !NDEBUG */

  xcache_log ("dummy copy key call: \n"
	      XCACHE_LOG_XASL_ID_TEXT ("key") XCACHE_LOG_TRAN_TEXT,
	      XCACHE_LOG_XASL_ID_ARGS (xid), XCACHE_LOG_TRAN_ARGS (thread_p));

  return NO_ERROR;
}

/*
 * xcache_compare_key () - XASL hash compare key function.
 *
 * return    : 0 for match, != 0 for no match.
 * key1 (in) : Lookup key.
 * key2 (in) : Entry key.
 */
static int
xcache_compare_key (void *key1, void *key2)
{
  XASL_ID *lookup_key = XCACHE_PTR_TO_KEY (key1);
  XASL_ID *entry_key = XCACHE_PTR_TO_KEY (key2);
  INT32 cache_flag;
  THREAD_ENTRY *thread_p = NULL;

  /* Compare key algorithm depends on sha1 and cache flags.
   * SHA-1 is generated hash based on query hash text.
   * If SHA-1 does not match, the entry does not belong to the same query (so clearly no match).
   *
   * Even if SHA-1 hash matches, the cache flags can still invalidate the entry.
   * 1. If this is a cleanup lookup, the entry must be unfixed and unmarked (its cache_flag must be 0). Successful
   *    cleanup can occur if cache-flag is CASed to XCACHE_ENTRY_MARK_DELETED.
   * 2. Marked deleted entry can only be found with the scope of deleting entry (the lookup key must also be marked as
   *    deleted.
   * 3. Was recompiled entry can never be found. They are followed by another entry with similar SHA-1 which will can
   *    be found.
   * 4. To be recompiled entry cannot be found by its recompiler - lookup key is marked as skip to be recompiled.
   * 5. When all previous flags do not invalidate entry, the thread looking for entry must also increment fix count.
   *    Incrementing fix count can fail if concurrent thread mark entry as deleted.
   */

  if (SHA1Compare (&lookup_key->sha1, &entry_key->sha1) != 0)
    {
      /* Not the same query. */

      xcache_log ("compare keys: sha1 mismatch\n"
		  "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
		  "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
		  XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
		  XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
      return -1;
    }
  /* SHA-1 hash matched. */
  /* Now we matched XASL_ID. */

  if (lookup_key->cache_flag == XCACHE_ENTRY_EVICT_PEEK)
    {
      return ((entry_key->cache_flag & (XCACHE_ENTRY_MARK_DELETED | XCACHE_ENTRY_WAS_RECOMPILED)) == 0) ? 0 : -1;
    }

  if (lookup_key->cache_flag == XCACHE_ENTRY_CLEANUP)
    {
      /* Lookup for cleaning the entry from hash. The entry must not be fixed by another and must not have any
       * flags. */
      if (XCACHE_ATOMIC_CAS_CACHE_FLAG (entry_key, 0, XCACHE_ENTRY_DELETED_BY_ME))
	{
	  /* Successfully marked for delete. */
	  xcache_log ("compare keys: found for cleanup\n"
		      "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
		      "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
		      XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return 0;
	}
      else
	{
	  /* Entry was fixed or had another flag set. */
	  xcache_log ("compare keys: failed to cleanup\n"
		      "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
		      "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
		      XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return -1;
	}
    }

  if (lookup_key->cache_flag & XCACHE_ENTRY_MARK_DELETED)
    {
      /* we may have multiple threads trying to delete multiple entries at once. each entry is marked with a different
       * flag so each thread knows what entry to delete. */
      if (entry_key->cache_flag == XCACHE_ENTRY_DELETED_BY_ME)
	{
	  /* The deleter found its entry. */
	  xcache_log ("compare keys: found for delete\n"
		      "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
		      "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
		      XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return 0;
	}
      else
	{
	  /* This is not the deleter. Ignore this entry - it will be removed from hash. */
	  xcache_log ("compare keys: skip not deleted\n"
		      "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
		      "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
		      XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return -1;
	}
    }

  /* try to fix entry */
  do
    {
      cache_flag = entry_key->cache_flag;
      if (cache_flag & XCACHE_ENTRY_MARK_DELETED)
	{
	  /* deleted */
	  xcache_log ("compare keys: skip deleted\n"
		      "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
		      "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
		      XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return -1;
	}
      if (cache_flag & XCACHE_ENTRY_WAS_RECOMPILED)
	{
	  xcache_log ("compare keys: skip recompiled\n"
		      "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
		      "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
		      XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return -1;
	}
      if ((cache_flag & XCACHE_ENTRY_TO_BE_RECOMPILED) && (lookup_key->cache_flag & XCACHE_ENTRY_SKIP_TO_BE_RECOMPILED))
	{
	  /* We are trying to insert a new entry to replace the entry to be recompiled. Skip this. */
	  xcache_log ("compare keys: skip to be recompiled\n"
		      "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
		      "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
		      XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return -1;
	}
    }
  while (!XCACHE_ATOMIC_CAS_CACHE_FLAG (entry_key, cache_flag, cache_flag + 1));

  /* Successfully marked as reader. */
  XCACHE_STAT_INC (NULL, fix);
  XCACHE_TRACK_FIX (entry_key);

  xcache_log ("compare keys: key matched and fixed %s\n"
	      "\t\t lookup key: \n" XCACHE_LOG_SHA1_TEXT
	      "\t\t  entry key: \n" XCACHE_LOG_SHA1_TEXT
	      XCACHE_LOG_TRAN_TEXT,
	      (cache_flag & XCACHE_ENTRY_RECOMPILED_REQUESTED) ? "(recompile requested)" : "",
	      XCACHE_LOG_SHA1_ARGS (&lookup_key->sha1),
	      XCACHE_LOG_SHA1_ARGS (&entry_key->sha1), XCACHE_LOG_TRAN_ARGS (thread_p));
  return 0;
}

/*
 * xcache_hash_key () - Hash index based on key SHA-1.
 *
 * return		: Hash index.
 * key (in)	        : Key value.
 * hash_table_size (in) : Hash size.
 */
static unsigned int
xcache_hash_key (void *key, int hash_table_size)
{
  XASL_ID *xasl_id = XCACHE_PTR_TO_KEY (key);
  unsigned int hash_index = ((unsigned int) xasl_id->sha1.h[0]) % hash_table_size;

  xcache_log ("hash index: \n"
	      XCACHE_LOG_SHA1_TEXT
	      "\t\t hash index value = %d \n"
	      XCACHE_LOG_TRAN_TEXT,
	      XCACHE_LOG_SHA1_ARGS (&xasl_id->sha1),
	      hash_index, XCACHE_LOG_TRAN_ARGS (thread_get_thread_entry_info ()));

  return hash_index;
}

/*
 * xcache_find_sha1 () - Lookup XASL cache by SHA-1.
 *
 * return	      : Error code.
 * thread_p (in)      : Thread entry.
 * sha1 (in)	      : SHA-1 hash.
 * search_mode(in)    : search mode (for prepare or generic)
 * xcache_entry (out) : XASL cache entry if found.
 * rt_check (out)     : Set NULL if recompile threshold should not be checked.
 *                      Returns recompile result flag (due to recompile threshold).
 *
 *  Note:
 *
 * The scenario flow for XASL recompile is as follows :
 *  1. Client (CAS) executes a query (execute_query)
 *  2. Server searches for XASL (xcache_find_sha1 with XASL_CACHE_SEARCH_FOR_EXECUTE);
 *     it detects that XASL needs recompile, sets the XCACHE_ENTRY_RECOMPILED_REQUESTED flag
 *     and returns error ER_QPROC_INVALID_XASLNODE to client
 *     [ While this flag is set, the XASL is still valid and is still being used ]
 *  3. Client handles this error by performing a prepare_query (without XASL generation)
 *  4. Server receives the first prepare_query (but still recompile_xasl == false)
 *     It searches using xcache_find_sha1 with XASL_CACHE_SEARCH_FOR_PREPARE mode, and detects that
 *     a recompile is needed (XCACHE_ENTRY_RECOMPILED_REQUESTED) : returns the XASL entry and sets the output
 *     parameter *rt_check = true; The recompile_xasl is set and returned to client
 *  5. On client (do_prepare_select), the recompile_xasl flag is detected : the query is recompiled
 *     (XASL is regenerated) and send again to server (2nd prepare_query)
 *  6. Server receives the second prepare_query (this time with recompile_xasl == true);
 *     A new XASL cache entry is created and is attempted to be added.
 *     Since it finds the existing one (having XCACHE_ENTRY_RECOMPILED_REQUESTED flag), the first insert fails,
 *     which is marked as XCACHE_ENTRY_TO_BE_RECOMPILED (the flag XCACHE_ENTRY_RECOMPILED_REQUESTED is cleared).
 *     The xcache_insert loop then proceeds to inserts the new recompiled entry (xcache_find_sha1 ignores the
 *     existing entry), and afterwards marks the old entry as XCACHE_ENTRY_WAS_RECOMPILED.
 *     After last unfix, the state is translated to XCACHE_ENTRY_MARK_DELETED, and then deleted.
 *
 * A query that has bind-value plan variants (bind_variant.h) is not recompiled in place: step 2 removes its base entry
 * and all its variants (xcache_remove_query), the prepare_query of step 3 finds no entry, and the query starts over
 * with a new base entry, whose time_stored is its own.
 */
int
xcache_find_sha1 (THREAD_ENTRY * thread_p, const SHA1Hash * sha1, const XASL_CACHE_SEARCH_MODE search_mode,
		  XASL_CACHE_ENTRY ** xcache_entry, xasl_cache_rt_check_result * rt_check)
{
  XASL_ID lookup_key;
  int error_code = NO_ERROR;

  assert (xcache_entry != NULL && *xcache_entry == NULL);

  if (!xcache_Enabled)
    {
      return NO_ERROR;
    }

  xcache_check_logging ();

  XCACHE_STAT_INC (thread_p, lookups);
  perfmon_inc_stat (thread_p, PSTAT_PC_NUM_LOOKUP);

  XASL_ID_SET_NULL (&lookup_key);
  lookup_key.sha1 = *sha1;

  *xcache_entry = xcache_Hashmap.find (thread_p, lookup_key);
  if (*xcache_entry == NULL)
    {
      /* No match! */
      XCACHE_STAT_INC (thread_p, miss);
      perfmon_inc_stat (thread_p, PSTAT_PC_NUM_MISS);
      xcache_log ("could not find cache entry: \n"
		  XCACHE_LOG_SHA1_TEXT XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_SHA1_ARGS (&lookup_key.sha1), XCACHE_LOG_TRAN_ARGS (thread_p));

      return NO_ERROR;
    }
  /* Found a match. */
  /* We have incremented fix count, we don't need lf_tran anymore. */
  xcache_Hashmap.end_tran (thread_p);

  perfmon_inc_stat (thread_p, PSTAT_PC_NUM_HIT);
  XCACHE_STAT_INC (thread_p, hits);

  assert (*xcache_entry != NULL);

  if (rt_check)
    {
      /* Check if query should be recompile. */
      if (search_mode == XASL_CACHE_SEARCH_FOR_PREPARE
	  && ((*xcache_entry)->xasl_id.cache_flag & XCACHE_ENTRY_RECOMPILED_REQUESTED) != 0)
	{
	  /* this is first prepare_query request after an execute_query detected the recompile case
	   * (the same client which received the execute_query error ER_QPROC_INVALID_XASLNODE, sends this request)
	   * We need to re-ask client to also send the recompiled XASL (this coresponds to step 3 in Notes).
	   */
	  *rt_check = XASL_CACHE_RECOMPILE_PREPARE;
	}
      else
	{
	  bool recompile_needed;

	  error_code = xcache_check_recompilation_threshold (thread_p, *xcache_entry, &recompile_needed);
	  if (error_code != NO_ERROR)
	    {
	      xcache_unfix (thread_p, *xcache_entry);
	      *xcache_entry = NULL;
	      return error_code;
	    }
	  if (recompile_needed)
	    {
	      /* We need to recompile. */
	      /* and we need to clear the list cache entry first */
	      xcache_unfix (thread_p, *xcache_entry);
	      *xcache_entry = NULL;
	      if (search_mode == XASL_CACHE_SEARCH_FOR_EXECUTE)
		{
		  *rt_check = XASL_CACHE_RECOMPILE_EXECUTE;
		}
	      else
		{
		  assert (search_mode == XASL_CACHE_SEARCH_FOR_PREPARE);
		  *rt_check = XASL_CACHE_RECOMPILE_PREPARE;
		}

	      return NO_ERROR;
	    }
	}
    }

  assert (*xcache_entry != NULL);
  xcache_log ("found cache entry by sha1: \n"
	      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
	      XCACHE_LOG_ENTRY_ARGS (*xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));

  return NO_ERROR;
}

/*
 * xcache_find_xasl_id_for_execute () - Find XASL cache entry by XASL_ID. Besides matching SHA-1, we have to match
 *                                      time_stored.
 *
 * return	      : NO_ERROR.
 * thread_p (in)      : Thread entry.
 * xid (in)	      : XASL_ID.
 * xcache_entry (out) : XASL cache entry if found.
 * xclone (out)	      : XASL_CLONE (obtained from cache or loaded).
 */
int
xcache_find_xasl_id_for_execute (THREAD_ENTRY * thread_p, const XASL_ID * xid, XASL_CACHE_ENTRY ** xcache_entry,
				 XASL_CLONE * xclone)
{
  int error_code = NO_ERROR;
  int oid_index;
  int lock_result;
  xasl_cache_rt_check_result recompile_due_to_threshold = XASL_CACHE_RECOMPILE_NOT_NEEDED;
  XASL_ID prev_xid;

  assert (xid != NULL);
  assert (xcache_entry != NULL && *xcache_entry == NULL);
  assert (xclone != NULL);

  error_code = xcache_find_sha1 (thread_p, &xid->sha1, XASL_CACHE_SEARCH_FOR_EXECUTE, xcache_entry,
				 &recompile_due_to_threshold);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  if (*xcache_entry == NULL)
    {
      /* No entry was found. */
      if (recompile_due_to_threshold == XASL_CACHE_RECOMPILE_EXECUTE)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_XASLNODE_RECOMPILE_REQUESTED, 0);
	  perfmon_inc_stat (thread_p, PSTAT_PC_NUM_INVALID_XASL_ID);
	  return ER_QPROC_XASLNODE_RECOMPILE_REQUESTED;
	}
      return NO_ERROR;
    }
  if ((*xcache_entry)->xasl_id.time_stored.sec != xid->time_stored.sec
      || (*xcache_entry)->xasl_id.time_stored.usec != xid->time_stored.usec)
    {
      /* We don't know if this XASL cache entry is good for us. We need to restart by recompiling. */
      xcache_log ("could not get cache entry because time_stored mismatch \n"
		  XCACHE_LOG_ENTRY_TEXT ("entry")
		  XCACHE_LOG_XASL_ID_TEXT ("lookup xasl_id")
		  XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (*xcache_entry),
		  XCACHE_LOG_XASL_ID_ARGS (xid), XCACHE_LOG_TRAN_ARGS (thread_p));
      xcache_unfix (thread_p, *xcache_entry);
      *xcache_entry = NULL;

      /* TODO:
       * The one reason we cannot accept this cache entry is because one of the referenced classes might have suffered
       * a schema change. Or maybe a serial may have been altered, although I am not sure this can actually affect our
       * plan.
       * Instead of using time_stored, we could find another way to identify if an XASL cache entry is still usable.
       * Something that could detect if classes have been modified (and maybe serials).
       */

      return NO_ERROR;
    }
  else
    {
      xcache_log ("found cache entry by xasl_id: \n"
		  XCACHE_LOG_ENTRY_TEXT ("entry")
		  XCACHE_LOG_XASL_ID_TEXT ("lookup xasl_id")
		  XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (*xcache_entry),
		  XCACHE_LOG_XASL_ID_ARGS (xid), XCACHE_LOG_TRAN_ARGS (thread_p));
    }

  assert ((*xcache_entry) != NULL);

  /* set xasl_id to tdes before getting locks */
  int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  LOG_TDES *tdes_p = LOG_FIND_TDES (tran_index);
  assert (tdes_p != NULL);
  if (tdes_p != NULL)
    {
      XASL_ID_COPY (&prev_xid, &tdes_p->xasl_id);
      XASL_ID_COPY (&tdes_p->xasl_id, xid);
    }

  /* Get lock on all classes in xasl cache entry. */
  /* The reason we need to do the locking here is to confirm the entry validity. Without the locks, we cannot guarantee
   * the entry will remain valid (somebody holding SCH_M_LOCK may invalidate it). Moreover, in most cases, the
   * transaction did not have locks up to this point (because it executes a prepared query).
   * So, we have to get all locks and then check the entry validity.
   */
  for (oid_index = 0; oid_index < (*xcache_entry)->n_related_objects; oid_index++)
    {
      if ((*xcache_entry)->related_objects[oid_index].lock <= NULL_LOCK)
	{
	  /* No lock. */
	  continue;
	}

      lock_result = lock_object (thread_p, &(*xcache_entry)->related_objects[oid_index].oid, oid_Root_class_oid,
				 (*xcache_entry)->related_objects[oid_index].lock, LK_UNCOND_LOCK);
      if (lock_result != LK_GRANTED)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  xcache_log ("could not get cache entry because lock on oid failed: \n"
		      XCACHE_LOG_ENTRY_TEXT ("entry")
		      XCACHE_LOG_ENTRY_OBJECT_TEXT ("object that could not be locked")
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_ENTRY_ARGS (*xcache_entry),
		      XCACHE_LOG_ENTRY_OBJECT_ARGS (*xcache_entry, oid_index), XCACHE_LOG_TRAN_ARGS (thread_p));
	  xcache_unfix (thread_p, *xcache_entry);
	  *xcache_entry = NULL;

	  goto error;
	}
    }

  /* Check the entry is still valid.  Uses atomic to prevent any code reordering */
  if (ATOMIC_INC_32 (&((*xcache_entry)->xasl_id.cache_flag), 0) & XCACHE_ENTRY_MARK_DELETED)
    {
      /* Someone has marked entry as deleted. */
      xcache_log ("could not get cache entry because it was deleted until locked: \n"
		  XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (*xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));

      xcache_unfix (thread_p, *xcache_entry);
      *xcache_entry = NULL;
      return NO_ERROR;
    }

  assert ((*xcache_entry) != NULL);

  error_code = xcache_get_clone (thread_p, *xcache_entry, xclone);
  if (error_code != NO_ERROR)
    {
      xcache_unfix (thread_p, *xcache_entry);
      *xcache_entry = NULL;

      xcache_log_error ("could not load XASL tree and buffer: \n"
			XCACHE_LOG_XASL_ID_TEXT ("xasl_id") XCACHE_LOG_TRAN_TEXT,
			XCACHE_LOG_XASL_ID_ARGS (xid), XCACHE_LOG_TRAN_ARGS (thread_p));

      goto error;
    }

  /* read first: every execution of the plan comes here */
  if (__atomic_load_n (&(*xcache_entry)->prepared_msec, __ATOMIC_RELAXED) != 0)
    {
      __atomic_store_n (&(*xcache_entry)->prepared_msec, 0, __ATOMIC_RELAXED);
    }
  return NO_ERROR;

error:
  /* reset xasl_id of tdes */
  if (tdes_p != NULL)
    {
      XASL_ID_COPY (&tdes_p->xasl_id, &prev_xid);
    }

  return error_code;
}

/*
 * xcache_get_clone_size () - the memory a clone holds
 */
static INT32
xcache_get_clone_size (XASL_CACHE_ENTRY * xcache_entry, const XASL_CLONE * xclone)
{
#if defined (SERVER_MODE)
  return (INT32) shmem_arena_get_held_bytes (xclone->xasl_buf->clone_arena);
#else /* !SERVER_MODE */
  return (INT32) MIN (sizeof (xasl_unpack_info) + sizeof (XASL_NODE)
		      + (size_t) UNPACK_SCALE * xcache_entry->stream.buffer_size, INT_MAX);
#endif /* !SERVER_MODE */
}

/*
 * xcache_get_clone () - Get a clone of a fixed XASL cache entry: a cached one, or one unpacked from its stream.
 *
 * return	     : Error code; the entry stays fixed either way.
 * thread_p (in)     : Thread entry.
 * xcache_entry (in) : XASL cache entry the caller has fixed.
 * xclone (out)	     : XASL_CLONE.
 */
static int
xcache_get_clone (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry, XASL_CLONE * xclone)
{
  int error_code = NO_ERROR;
  HL_HEAPID save_heapid = 0;
  bool use_xasl_clone = false;
#if defined (SERVER_MODE)
  shmem_arena_t *arena = NULL;
#endif /* SERVER_MODE */

  if (xcache_uses_clones ())
    {
      use_xasl_clone = true;
      /* Try to fetch a cached clone. */
      if (xcache_entry->cache_clones == NULL)
	{
	  assert_release (false);
	  /* Fall through. */
	}
      else
	{
	  (void) pthread_mutex_lock (&xcache_entry->cache_clones_mutex);
	  assert (xcache_entry->n_cache_clones <= xcache_Max_clones);
	  if (xcache_entry->n_cache_clones > 0)
	    {
	      /* A clone is available. */
	      *xclone = xcache_entry->cache_clones[--xcache_entry->n_cache_clones];
	      ATOMIC_INC_32 (&xcache_Memory_usage_clone, -xcache_get_clone_size (xcache_entry, xclone));
	      (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);

	      assert (xclone->xasl != NULL && xclone->xasl_buf != NULL);

	      xcache_log ("found cached clone: \n"
			  XCACHE_LOG_ENTRY_TEXT ("entry")
			  XCACHE_LOG_CLONE
			  XCACHE_LOG_TRAN_TEXT,
			  XCACHE_LOG_ENTRY_ARGS (xcache_entry),
			  XCACHE_LOG_CLONE_ARGS (xclone), XCACHE_LOG_TRAN_ARGS (thread_p));
	      return NO_ERROR;
	    }
	  (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
	}
      /* Clone not found. */
      /* When clones are activated, the XASL is generated in memory of its own; this way, other threads can use the
       * clone and drop it. The clones of an entry are alike: the last one tells what this one needs. */
#if defined (SERVER_MODE)
      arena =
	shmem_arena_create_limited ((xcache_entry->last_clone_size >
				     0) ? (size_t) xcache_entry->last_clone_size -
				    1 : (size_t) xcache_entry->stream.buffer_size * 2);
      if (arena == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  return error_code;
	}
      save_heapid = db_change_private_heap (thread_p, shmem_arena_to_heap_id (arena));
#else /* !SERVER_MODE */
      save_heapid = db_change_private_heap (thread_p, 0);
#endif /* !SERVER_MODE */
    }
  error_code =
    stx_map_stream_to_xasl (thread_p, &xclone->xasl, use_xasl_clone, xcache_entry->stream.buffer,
			    xcache_entry->stream.buffer_size, &xclone->xasl_buf);

  if (save_heapid != 0)
    {
      /* Restore heap id. */
      (void) db_change_private_heap (thread_p, save_heapid);
    }
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
#if defined (SERVER_MODE)
      if (arena != NULL)
	{
	  shmem_arena_destroy (arena);
	}
#endif /* SERVER_MODE */
      assert (xclone->xasl == NULL && xclone->xasl_buf == NULL);
      return error_code;
    }
  assert (xclone->xasl != NULL && xclone->xasl_buf != NULL);
#if defined (SERVER_MODE)
  if (arena != NULL)
    {
      xclone->xasl_buf->clone_arena = arena;
      shmem_arena_close (arena);
      xcache_entry->last_clone_size = xcache_get_clone_size (xcache_entry, xclone);
    }
#endif /* SERVER_MODE */

  xcache_log ("loaded xasl clone: \n"
	      XCACHE_LOG_ENTRY_TEXT ("entry")
	      XCACHE_LOG_CLONE
	      XCACHE_LOG_TRAN_TEXT,
	      XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_CLONE_ARGS (xclone), XCACHE_LOG_TRAN_ARGS (thread_p));

  return NO_ERROR;
}

#if defined (SERVER_MODE)
/*
 * xcache_charge_clone () - Count a running clone as memory of its query, as far as the pool of the plans is over the
 *			    limit of the plan cache.
 *
 * thread_p (in) : Thread entry; the account of the query is bound to its private heap.
 * xclone (in)	 : The clone the thread is going to execute.
 *
 * Note: The room set aside for the plan cache covers the pool up to that limit. Running clones are not part of the plan
 *	 cache's own limit, and one of a long IN list takes tens of MB, so many of them can pass it. A query is never
 *	 charged more than its clone holds. xcache_retire_clone () takes the charge back.
 */
void
xcache_charge_clone (THREAD_ENTRY * thread_p, XASL_CLONE * xclone)
{
  XASL_UNPACK_INFO *info = xclone->xasl_buf;
  size_t free_bytes;
  INT64 over, bytes;

  if (info == NULL || info->clone_arena == NULL)
    {
      /* not a cached clone: it is in the private heap, which is counted */
      return;
    }
  assert (info->charged_bytes == 0 && info->charged_account == NULL);

  over = (INT64) shmem_get_pool_bytes (&free_bytes) - xcache_Hard_limit;
  if (over <= 0)
    {
      return;
    }
  bytes =
    MIN (over - __atomic_load_n (&xcache_Charged_bytes, __ATOMIC_RELAXED),
	 (INT64) shmem_arena_get_held_bytes (info->clone_arena));
  if (bytes <= 0)
    {
      return;
    }
  (void) ATOMIC_INC_64 (&xcache_Charged_bytes, bytes);
  info->charged_bytes = bytes;
  info->charged_account = workmem_heap_get_account (thread_p->private_heap_id);
  workmem_account_ref (info->charged_account);
  workmem_account_add_external_untunable (info->charged_account, bytes);
}

/*
 * xcache_uncharge_clone () - Take back what xcache_charge_clone () counted.
 *
 * xclone (in) : The clone, which no query executes any more.
 */
static void
xcache_uncharge_clone (XASL_CLONE * xclone)
{
  XASL_UNPACK_INFO *info = xclone->xasl_buf;

  if (info->charged_bytes == 0)
    {
      return;
    }
  (void) ATOMIC_INC_64 (&xcache_Charged_bytes, -info->charged_bytes);
  workmem_account_add_external_untunable (info->charged_account, -info->charged_bytes);
  workmem_account_unref (info->charged_account);
  info->charged_account = NULL;
  info->charged_bytes = 0;
}
#endif /* SERVER_MODE */

/*
 * xcache_clone_fixed_entry () - Fix again the XASL cache entry a query is executing and get a clone of it, for a
 *				 parallel worker of that query.
 *
 * return	     : Error code; on error the entry is not fixed again.
 * thread_p (in)     : Thread entry of the worker.
 * xcache_entry (in) : The query's XASL cache entry (QMGR_QUERY_ENTRY.xasl_ent), which its main thread keeps fixed
 *		       until the query ends, after its workers.
 * xclone (out)	     : XASL_CLONE.
 *
 * Note: a worker must take the plan its main thread executes. A lookup by XASL_ID can find another plan: when the
 *	 query is recompiled while it runs, the new entry inherits the XASL_ID's time_stored and the executing entry
 *	 is marked as recompiled and skipped by the lookup (CBRD-28655). The fix here skips the lookup's checks: the
 *	 main thread's fix keeps the entry alive whatever its flags, and the main thread already holds the locks.
 */
int
xcache_clone_fixed_entry (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry, XASL_CLONE * xclone)
{
  INT32 cache_flag;
  int error_code = NO_ERROR;

  assert (xclone != NULL && xclone->xasl == NULL && xclone->xasl_buf == NULL);

  if (xcache_entry == NULL)
    {
      /* a query run from a cached XASL has its entry */
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
      return ER_QPROC_INVALID_XASLNODE;
    }

  do
    {
      cache_flag = xcache_entry->xasl_id.cache_flag;
      /* the main thread's fix */
      assert ((cache_flag & XCACHE_ENTRY_FIX_COUNT_MASK) != 0);
    }
  while (!XCACHE_ATOMIC_CAS_CACHE_FLAG (&xcache_entry->xasl_id, cache_flag, cache_flag + 1));
  /* counted as the lookup's fix is: the worker's xcache_unfix () counts its unfix */
  XCACHE_STAT_INC (thread_p, fix);
  XCACHE_TRACK_FIX (&xcache_entry->xasl_id);

  error_code = xcache_get_clone (thread_p, xcache_entry, xclone);
  if (error_code != NO_ERROR)
    {
      xcache_unfix (thread_p, xcache_entry);
      return error_code;
    }
#if defined (SERVER_MODE)
  xcache_charge_clone (thread_p, xclone);
#endif /* SERVER_MODE */

  return NO_ERROR;
}

/*
 * xcache_unfix () - Unfix XASL cache entry by decrementing fix count in cache flag. If we are last to use entry
 *		     remove it from hash.
 *
 * return	         : Void.
 * thread_p (in)         : Thread entry.
 * xcache_entry (in/out) : XASL cache entry.
 */
void
xcache_unfix (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry)
{
  INT32 cache_flag = 0;
  INT32 new_cache_flag = 0;
  int error_code = NO_ERROR;
  struct timeval time_last_used;

  assert (xcache_entry != NULL);
  assert (xcache_Enabled);

  /* Mark last used. We need to do an atomic operation here. We cannot set both tv_sec and tv_usec and we don't have to.
   * Setting tv_sec is enough.
   */
  (void) gettimeofday (&time_last_used, NULL);
  ATOMIC_TAS (&xcache_entry->time_last_used.tv_sec, time_last_used.tv_sec);

  XCACHE_STAT_INC (thread_p, unfix);
  XCACHE_TRACK_UNFIX (&xcache_entry->xasl_id);
  ATOMIC_INC_64 (&xcache_entry->ref_count, 1);

  /* Decrement the number of users. */
  do
    {
      cache_flag = xcache_entry->xasl_id.cache_flag;
      new_cache_flag = cache_flag;

      /* There should be at least one fix. */
      assert ((new_cache_flag & XCACHE_ENTRY_FIX_COUNT_MASK) != 0);

      /* Unfix */
      new_cache_flag = cache_flag - 1;
      if (new_cache_flag == XCACHE_ENTRY_TO_BE_RECOMPILED)
	{
	  /* We are the last to have fixed to be recompiled entry. This is an invalid state.
	   * The recompiler should set the entry as "was recompiled" before unfixing it!
	   */
	  assert (false);
	  xcache_log_error ("unexpected cache_flag = XCACHE_ENTRY_TO_BE_RECOMPILED on unfix: \n"
			    XCACHE_LOG_ENTRY_TEXT ("invalid entry") XCACHE_LOG_TRAN_TEXT,
			    XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
	  /* Delete the entry. */
	  new_cache_flag = XCACHE_ENTRY_MARK_DELETED;
	}
      else if (new_cache_flag == XCACHE_ENTRY_MARK_DELETED)
	{
	  /* If entry is marked as deleted and we are the last thread to have fixed this entry, we must remove it. */
	}
      else if (new_cache_flag == XCACHE_ENTRY_WAS_RECOMPILED)
	{
	  /* This the last thread to have fixed the entry and we should mark it as deleted and remove it. */
	  new_cache_flag = XCACHE_ENTRY_MARK_DELETED;
	}

      if (new_cache_flag == XCACHE_ENTRY_MARK_DELETED)
	{
	  /* we need to mark entry so only me can delete it */
	  new_cache_flag = XCACHE_ENTRY_DELETED_BY_ME;
	}
    }
  while (!XCACHE_ATOMIC_CAS_CACHE_FLAG (&xcache_entry->xasl_id, cache_flag, new_cache_flag));

  xcache_log ("unfix entry: \n"
	      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
	      XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));

  if (new_cache_flag == XCACHE_ENTRY_DELETED_BY_ME)
    {
      if ((cache_flag & XCACHE_ENTRY_FLAGS_MASK) != XCACHE_ENTRY_MARK_DELETED)
	{
	  /* Not counted yet; xcache_entry_mark_deleted counts the entries it marks. */
	  xcache_stat_entry_deleted (thread_p, false);
	}
      xcache_entry_sub_mem_size (xcache_entry);

      /* I am last user after object was marked as deleted. */
      xcache_log ("delete entry from hash after unfix: \n"
		  XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
      /* Another thread may be freeing these clones in xcache_entry_mark_deleted at the same time. */
      (void) pthread_mutex_lock (&xcache_entry->cache_clones_mutex);
      while (xcache_entry->n_cache_clones > 0)
	{
	  xcache_clone_decache (thread_p, &xcache_entry->cache_clones[--xcache_entry->n_cache_clones], xcache_entry);
	}
      (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
      xcache_free_deleted_stream (xcache_entry);

      /* need to clear list-cache first */
      if (xcache_entry->list_ht_no >= 0)
	{
	  (void) qfile_clear_list_cache (thread_p, xcache_entry, true);
	}
      if (!xcache_Hashmap.erase (thread_p, xcache_entry->xasl_id))
	{
	  /* Failure is not expected. */
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return;
	}
      xcache_Hashmap.reclaim (thread_p);
    }
}

/*
 * xcache_untrack_fix () - remove a plan fix from this request's leak tracker when the fix outlives the request
 */
void
xcache_untrack_fix (XASL_CACHE_ENTRY * xcache_entry)
{
  if (xcache_entry != NULL)
    {
      XCACHE_TRACK_UNFIX (&xcache_entry->xasl_id);
    }
}

/*
 * xcache_entry_mark_deleted () - Mark XASL cache entry for delete.
 *
 * return	     : True if no one else is using the entry and can be removed from hash.
 * thread_p (in)     : Thread entry.
 * xcache_entry (in) : XASL cache entry.
 */
static bool
xcache_entry_mark_deleted (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry)
{
  INT32 cache_flag = 0;
  INT32 new_cache_flag;

  /* Mark for delete. We must successfully set XCACHE_ENTRY_MARK_DELETED flag. */
  do
    {
      cache_flag = xcache_entry->xasl_id.cache_flag;
      if (cache_flag & XCACHE_ENTRY_MARK_DELETED)
	{
	  /* Cleanup could have marked this entry for delete. */
	  xcache_log ("tried to mark entry as deleted, but somebody else already marked it: \n"
		      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return false;
	}
      if (cache_flag & XCACHE_ENTRY_TO_BE_RECOMPILED)
	{
	  /* Somebody is compiling the entry. A DDL does not get here, for its lock on the class, but one who removes
	   * the entries of a query (xcache_remove_by_sha1, xcache_remove_query) holds no lock. The recompiler retires the
	   * entry. */
	  xcache_log ("tried to mark entry as deleted, but it was marked as to be recompiled: \n"
		      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return false;
	}

      new_cache_flag = cache_flag;
      if (new_cache_flag & XCACHE_ENTRY_WAS_RECOMPILED)
	{
	  /* This can happen. Somebody recompiled the entry and it was not (yet) removed. We will replace the flag
	   * with XCACHE_ENTRY_MARK_DELETED. */
	  new_cache_flag &= ~XCACHE_ENTRY_WAS_RECOMPILED;
	}
      new_cache_flag = new_cache_flag | XCACHE_ENTRY_MARK_DELETED;

      if (new_cache_flag == XCACHE_ENTRY_MARK_DELETED)
	{
	  new_cache_flag = XCACHE_ENTRY_DELETED_BY_ME;
	}
    }
  while (!XCACHE_ATOMIC_CAS_CACHE_FLAG (&xcache_entry->xasl_id, cache_flag, new_cache_flag));

  xcache_log ("marked entry as deleted: \n"
	      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
	      XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));

  xcache_stat_entry_deleted (thread_p, false);
  xcache_entry_sub_mem_size (xcache_entry);

  (void) pthread_mutex_lock (&xcache_entry->cache_clones_mutex);
  while (xcache_entry->n_cache_clones > 0)
    {
      xcache_clone_decache (thread_p, &xcache_entry->cache_clones[--xcache_entry->n_cache_clones], xcache_entry);
    }
  (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);

  /* The entry can be deleted if the only fixer is this transaction. */
  if (new_cache_flag == XCACHE_ENTRY_DELETED_BY_ME)
    {
      xcache_free_deleted_stream (xcache_entry);
      return true;
    }
  return false;
}

/*
 * xcache_get_memory_usage () - what counts toward the limits: the entries and the kept clones; once the pool they live
 *				in is larger than the limit, its free units too, so that room no plan fits in cannot make
 *				the pool grow on
 */
static INT64
xcache_get_memory_usage (void)
{
  INT64 usage = (INT64) xcache_Memory_usage_cache + xcache_Memory_usage_clone;
#if defined (SERVER_MODE)
  size_t free_bytes;

  if (shmem_get_pool_bytes (&free_bytes) > (size_t) MAX (xcache_Hard_limit, XCACHE_MIN_POOL_LIMIT))
    {
      usage += free_bytes;
    }
#endif /* SERVER_MODE */
  return usage;
}

/*
 * xcache_entry_set_request_recompile_flag () - Mark XASL cache entry as "request recompile".
 *
 * return	     : True if the flag was successfully set (or cleared).
 * thread_p (in)     : Thread entry.
 * xcache_entry (in) : XASL cache entry.
 * set_flag (in)     : true if flag should be set, false if should be cleared
 */
static bool
xcache_entry_set_request_recompile_flag (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry, bool set_flag)
{
  INT32 cache_flag = 0;
  INT32 new_cache_flag;

  /* Mark for delete. We must successfully set XCACHE_ENTRY_MARK_DELETED flag. */
  do
    {
      cache_flag = xcache_entry->xasl_id.cache_flag;

      if (cache_flag & XCACHE_ENTRY_MARK_DELETED)
	{
	  xcache_log ("tried to set flag request recompile, but entry is marked for delete: \n"
		      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return false;
	}

      if (set_flag && (cache_flag & XCACHE_ENTRY_TO_BE_RECOMPILED))
	{
	  /* Somebody is compiling the entry already we are too late */
	  xcache_log_error ("tried to mark entry as request recompile, but it was marked as to be recompiled: \n"
			    XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
			    XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return false;
	}

      if (!set_flag && (cache_flag & XCACHE_ENTRY_TO_BE_RECOMPILED))
	{
	  /* this is allowed; during recompilation, first we set XCACHE_ENTRY_TO_BE_RECOMPILED, and then clear
	   * XCACHE_ENTRY_RECOMPILED_REQUESTED */
	}

      if (set_flag && (cache_flag & XCACHE_ENTRY_RECOMPILED_REQUESTED))
	{
	  xcache_log ("tried to mark entry as request recompile, but somebody else already marked it: \n"
		      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
	  return false;
	}

      new_cache_flag = cache_flag;

      if (set_flag)
	{
	  new_cache_flag = new_cache_flag | XCACHE_ENTRY_RECOMPILED_REQUESTED;
	}
      else
	{
	  new_cache_flag = new_cache_flag & (~XCACHE_ENTRY_RECOMPILED_REQUESTED);
	}

    }
  while (!XCACHE_ATOMIC_CAS_CACHE_FLAG (&xcache_entry->xasl_id, cache_flag, new_cache_flag));

  if (set_flag)
    {
      xcache_log ("set entry request recompile flag: \n"
		  XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
    }
  else
    {
      xcache_log ("clear entry request recompile flag: \n"
		  XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
    }

  return true;
}

static XCACHE_CLEANUP_REASON
xcache_need_cleanup (void)
{
  struct timeval current_time;
  if (xcache_Soft_limit < xcache_get_memory_usage ())
    {
      return XCACHE_CLEANUP_FULL_MEMORY;
    }
  else
    {
      gettimeofday (&current_time, NULL);
      if (TIME_DIFF_SEC (current_time, xcache_Last_cleaned_time) > xcache_Time_threshold)
	{
	  return XCACHE_CLEANUP_TIMEOUT;
	}
    }

  return XCACHE_CLEANUP_NONE;
}

/*
 * xcache_insert () - Insert or recompile XASL cache entry.
 *
 * return	      : Error code.
 * thread_p (in)      : Thread entry.
 * context (in)	      : Compile context (sql_info & recompile_xasl).
 * stream (in)	      : XASL stream.
 * n_oid (in)	      : Related objects count.
 * class_oids (in)    : Related objects OID's.
 * class_locks (in)   : Related objects locks.
 * tcards (in)	      : Related objects cardinality.
 * xcache_entry (out) : XASL cache entry.
 */
int
xcache_insert (THREAD_ENTRY * thread_p, const compile_context * context, XASL_STREAM * stream,
	       int n_oid, const OID * class_oids, const int *class_locks, const int *tcards,
	       XASL_CACHE_ENTRY ** xcache_entry)
{
  int error_code = NO_ERROR;
  bool inserted = false;
  XASL_ID xid;
  INT32 cache_flag;
  INT32 new_cache_flag;
  XASL_CACHE_ENTRY *to_be_recompiled = NULL;
  XCACHE_RELATED_OBJECT *related_objects = NULL;
  char *sql_hash_text = NULL;
  char *sql_user_text = NULL;
  char *sql_plan_text = NULL;
  struct timeval time_stored;
  size_t sql_hash_text_len = 0, sql_user_text_len = 0, sql_plan_text_len = 0, texts_len = 0;
  char *strbuf = NULL;
  assert (xcache_entry != NULL && *xcache_entry == NULL);
  assert (stream != NULL);
  assert (stream->buffer != NULL || !context->recompile_xasl);

  if (!xcache_Enabled)
    {
      return NO_ERROR;
    }

  xcache_check_logging ();

  XASL_ID_SET_NULL (&xid);
  xid.sha1 = context->sha1;

  XCACHE_STAT_INC (thread_p, inserts);

  /* Allocate XASL cache entry data: the texts, then the related objects. */
  sql_hash_text_len = strlen (context->sql_hash_text) + 1;
  if (context->sql_user_text != NULL)
    {
      sql_user_text_len = strlen (context->sql_user_text) + 1;
    }
  if (context->sql_plan_text != NULL)
    {
      sql_plan_text_len = strlen (context->sql_plan_text) + 1;
    }
  texts_len = DB_ALIGN (sql_hash_text_len + sql_user_text_len + sql_plan_text_len, MAX_ALIGNMENT);
  strbuf = xcache_alloc_block (texts_len + n_oid * sizeof (XCACHE_RELATED_OBJECT));
  if (strbuf == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      goto error;
    }

  memcpy (strbuf, context->sql_hash_text, sql_hash_text_len);
  sql_hash_text = strbuf;
  strbuf += sql_hash_text_len;

  if (sql_user_text_len > 0)
    {
      memcpy (strbuf, context->sql_user_text, sql_user_text_len);
      sql_user_text = strbuf;
      strbuf += sql_user_text_len;
    }

  if (sql_plan_text_len > 0)
    {
      memcpy (strbuf, context->sql_plan_text, sql_plan_text_len);
      sql_plan_text = strbuf;
    }

  if (n_oid > 0)
    {
      int index;
      related_objects = (XCACHE_RELATED_OBJECT *) (sql_hash_text + texts_len);
      for (index = 0; index < n_oid; index++)
	{
	  related_objects[index].oid = class_oids[index];
	  related_objects[index].lock = (LOCK) class_locks[index];
	  related_objects[index].tcard = tcards[index];
	  related_objects[index].nrows = 0;
	  if (tcards[index] >= 0)
	    {
	      /* The recompile threshold compares the statistics of the server with these. The client's number is of the
	       * statistics it holds, which it does not read again for a class the optimizer does not look at (a table a
	       * FK join elimination removed): the plan would be taken for outdated at every check. */
	      error_code = xcache_get_class_size (thread_p, &related_objects[index].oid, &related_objects[index].tcard,
						  &related_objects[index].nrows);
	      if (error_code != NO_ERROR)
		{
		  goto error;
		}
	    }
	}
    }

  /* save stored time */
  (void) gettimeofday (&time_stored, NULL);
  CACHE_TIME_MAKE (&stream->xasl_id->time_stored, &time_stored);


  /* We need to do a loop here for recompile_xasl case. It will break after the first iteration if recompile_xasl flag
   * is false.
   *
   * When we want to recompile the XASL cache entry, we try to avoid blocking others from using existing cache entry.
   * If an entry exists, the recompiler mark it "to be recompiled". Concurrent transactions can find and use this
   * entry. After adding new entry, the original is marked as "was recompiled". This entry can no longer be found
   * but is still valid if it was previously obtained.
   *
   * Things get messy if there are at least two concurrent recompilers. We assume that this does not (or should not)
   * happen in real-world scenarios. But if it happens, we need to make it work.
   * Multiple recompilers can loop here several times. One entry can be recompiled by one thread at a time. Others will
   * loop until current recompiler finishes.
   */
  while (true)
    {
      /* Claim a new entry from freelist to initialize. */
      *xcache_entry = xcache_Hashmap.freelist_claim (thread_p);
      if (*xcache_entry == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  goto error;
	}

      /* Initialize xcache_entry stuff. */
      XASL_ID_COPY (&(*xcache_entry)->xasl_id, stream->xasl_id);
      (*xcache_entry)->xasl_id.sha1 = context->sha1;
      (*xcache_entry)->xasl_id.cache_flag = 1;	/* Start with fix count = 1. */
      (*xcache_entry)->n_related_objects = n_oid;
      (*xcache_entry)->related_objects = related_objects;
      (*xcache_entry)->sql_info.sql_hash_text = sql_hash_text;
      (*xcache_entry)->sql_info.sql_user_text = sql_user_text;
      (*xcache_entry)->sql_info.sql_plan_text = sql_plan_text;
      (*xcache_entry)->sql_text_size = (int) (sql_hash_text_len + sql_user_text_len + sql_plan_text_len);
      (*xcache_entry)->stream = *stream;
      (*xcache_entry)->time_last_rt_check = (INT64) time_stored.tv_sec;
      (*xcache_entry)->time_last_used = time_stored;
      (*xcache_entry)->prepared_msec = 0;
      (*xcache_entry)->list_ht_no = -1;
      /* a replacement takes the plan variants of the entry it replaces once it is in (below) */
      (*xcache_entry)->bind_dir_pending = (to_be_recompiled != NULL);

      /* Now that new entry is initialized, we can try to insert it. */

      inserted = xcache_Hashmap.insert_given (thread_p, xid, *xcache_entry);
      assert (*xcache_entry != NULL);

      /* We have incremented fix count, we don't need lf_tran anymore. */
      xcache_Hashmap.end_tran (thread_p);

      if (inserted)
	{
	  INT32 entry_size = xcache_entry_get_entrysize (*xcache_entry);

	  XCACHE_TRACK_FIX (&(*xcache_entry)->xasl_id);
	  (*xcache_entry)->free_data_on_uninit = true;
	  xcache_entry_add_mem_size (*xcache_entry, entry_size);
	  perfmon_inc_stat (thread_p, PSTAT_PC_NUM_ADD);
	  ATOMIC_INC_32 (&xcache_Entry_count, 1);
	}
      else
	{
	  XCACHE_STAT_INC (thread_p, found_at_insert);
	}

      if (inserted || !context->recompile_xasl)
	{
	  /* The entry is accepted. */

	  if (to_be_recompiled != NULL)
	    {
	      struct xcache_bind_dir *bind_dir;

	      assert (context->recompile_xasl);
	      assert (inserted);
	      /* Hand the result cache over to the new entry. Cached results are keyed by parameter
	       * values and stay valid across a replan: the same statement text with the same
	       * parameters yields the same rows whichever plan runs. Move instead of copy -
	       * xcache_entry_free clears the list cache of every entry that still owns a hash
	       * table, so the old entry has to let go of it.
	       */
	      qfile_move_list_cache (thread_p, to_be_recompiled, *xcache_entry);

	      /* Hand the plan variants over too (bind_variant.h). The new entry inherits the old one's
	       * time_stored, so it is the same generation: the variant keys and numbers clients hold
	       * still name it, and an empty directory would hand those numbers out again for plans
	       * compiled under other values. Until now xcache_bind_variant waits on both entries
	       * instead of starting a directory of its own (bind_dir_pending, recompile flags). */
	      pthread_mutex_lock (&to_be_recompiled->cache_clones_mutex);
	      bind_dir = to_be_recompiled->bind_dir;
	      to_be_recompiled->bind_dir = NULL;
	      pthread_mutex_unlock (&to_be_recompiled->cache_clones_mutex);

	      pthread_mutex_lock (&(*xcache_entry)->cache_clones_mutex);
	      assert ((*xcache_entry)->bind_dir == NULL);
	      (*xcache_entry)->bind_dir = bind_dir;
	      (*xcache_entry)->bind_dir_pending = false;
	      pthread_mutex_unlock (&(*xcache_entry)->cache_clones_mutex);

	      /* Now that we inserted new cache entry, we can mark the old entry as recompiled. */
	      do
		{
		  cache_flag = to_be_recompiled->xasl_id.cache_flag;
		  if ((cache_flag & XCACHE_ENTRY_FLAGS_MASK) != XCACHE_ENTRY_TO_BE_RECOMPILED)
		    {
		      /* Unexpected flags. */
		      assert (false);
		      xcache_log_error ("unexpected flag for entry to be recompiled: \n"
					XCACHE_LOG_ENTRY_TEXT ("entry to be recompiled")
					"\t cache_flag = %d\n"
					XCACHE_LOG_TRAN_TEXT,
					XCACHE_LOG_ENTRY_ARGS (to_be_recompiled),
					cache_flag, XCACHE_LOG_TRAN_ARGS (thread_p));
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
		      error_code = ER_QPROC_INVALID_XASLNODE;
		      goto error;
		    }
		  new_cache_flag = (cache_flag & XCACHE_ENTRY_FIX_COUNT_MASK) | XCACHE_ENTRY_WAS_RECOMPILED;
		}
	      while (!XCACHE_ATOMIC_CAS_CACHE_FLAG (&to_be_recompiled->xasl_id, cache_flag, new_cache_flag));
	      /* We marked the entry as recompiled. */
	      xcache_log ("marked entry as recompiled: \n"
			  XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
			  XCACHE_LOG_ENTRY_ARGS (to_be_recompiled), XCACHE_LOG_TRAN_ARGS (thread_p));
	      xcache_unfix (thread_p, to_be_recompiled);
	      to_be_recompiled = NULL;
	    }

	  xcache_log ("successful find or insert: \n"
		      XCACHE_LOG_ENTRY_TEXT ("entry found or inserted")
		      "\t found or inserted = %s \n"
		      "\t recompile xasl = %s \n"
		      XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_ENTRY_ARGS (*xcache_entry),
		      inserted ? "inserted" : "found",
		      context->recompile_xasl ? "true" : "false", XCACHE_LOG_TRAN_ARGS (thread_p));
	  break;
	}
      assert (!inserted && context->recompile_xasl);
      assert (to_be_recompiled == NULL);
      /* We want to refresh the xasl cache entry, not to use existing. */
      /* Mark existing as to be recompiled. */
      do
	{
	  cache_flag = (*xcache_entry)->xasl_id.cache_flag;
	  if (cache_flag & XCACHE_ENTRY_MARK_DELETED)
	    {
	      /* Somebody who holds no lock on the classes (xcache_remove_by_sha1, xcache_remove_query) deleted the entry
	       * after we found it. There is nothing to recompile: loop again to insert ours. */
	      xcache_log ("(recompile) entry is marked as deleted: \n"
			  XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
			  XCACHE_LOG_ENTRY_ARGS (*xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
	      xcache_unfix (thread_p, *xcache_entry);
	      *xcache_entry = NULL;
	      break;
	    }
	  if (cache_flag & (XCACHE_ENTRY_TO_BE_RECOMPILED | XCACHE_ENTRY_WAS_RECOMPILED))
	    {
	      /* Somebody else recompiles this entry. Loop again. */
	      xcache_log ("(recompile) entry is recompiled by somebody else: \n"
			  XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
			  XCACHE_LOG_ENTRY_ARGS (*xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
	      XCACHE_STAT_INC (thread_p, failed_recompiles);
	      xcache_unfix (thread_p, *xcache_entry);
	      *xcache_entry = NULL;
	      break;
	    }
	  /* Set XCACHE_ENTRY_TO_BE_RECOMPILED to be recompiled flag. */
	  new_cache_flag = cache_flag | XCACHE_ENTRY_TO_BE_RECOMPILED;
	}
      while (!XCACHE_ATOMIC_CAS_CACHE_FLAG (&(*xcache_entry)->xasl_id, cache_flag, new_cache_flag));

      if (*xcache_entry != NULL)
	{
	  /* We have marked this entry to be recompiled. We have to insert new and then we will mark it as recompiled.
	   */
	  to_be_recompiled = *xcache_entry;
	  /* clear request recompile flag */
	  xcache_entry_set_request_recompile_flag (thread_p, to_be_recompiled, false);
	  *xcache_entry = NULL;
	  XCACHE_STAT_INC (thread_p, recompiles);

	  xcache_log ("(recompile) we marked entry to be recompiled: \n"
		      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_ENTRY_ARGS (to_be_recompiled), XCACHE_LOG_TRAN_ARGS (thread_p));

	  /* We have to "inherit" the time_stored from this entry. The new XASL cache entry should be usable by anyone
	   * that cached this entry on client. Currently, xcache_find_xasl_id uses time_stored to match the entries.
	   */
	  stream->xasl_id->time_stored = to_be_recompiled->xasl_id.time_stored;

	  /* On next find or insert, we want to skip the to be recompiled entry. */
	  xid.cache_flag = XCACHE_ENTRY_SKIP_TO_BE_RECOMPILED;
	  /* We don't unfix yet. */
	}
      else
	{
#if defined (SERVER_MODE)
	  /* Failed marking entry for recompile; we need to try again, but just to avoid burning CPU sleep a little
	   * first.
	   */
	  thread_sleep (1);
#endif /* SERVER_MODE */
	}
      /* Try to insert again. */
    }
  /* Found or inserted entry. */
  assert (*xcache_entry != NULL);

  if (!inserted)
    {
      /* Free allocated resources. */
      xcache_free_block (sql_hash_text);
      xcache_free_block (stream->buffer);
      stream->buffer = NULL;
    }
  else
    {
      if (xcache_need_cleanup () != XCACHE_CLEANUP_NONE && xcache_Cleanup_flag == 0)
	{
	  /* Try to clean up some of the oldest entries. */
	  xcache_cleanup (thread_p);
	}

      /* XASL stream was used. Remove from argument. */
      stream->buffer = NULL;
    }

  return NO_ERROR;

error:
  assert (error_code != NO_ERROR);
  ASSERT_ERROR ();
  if ((*xcache_entry) != NULL)
    {
      /* It is in hash and accounted for; remove it as any deleted entry. */
      assert (inserted);
      (void) xcache_entry_mark_deleted (thread_p, *xcache_entry);
      xcache_unfix (thread_p, *xcache_entry);
      *xcache_entry = NULL;
      /* its memory goes with it */
      sql_hash_text = NULL;
      stream->buffer = NULL;
    }
  if (to_be_recompiled)
    {
      /* Remove to be recompiled flag. */
      do
	{
	  cache_flag = to_be_recompiled->xasl_id.cache_flag;
	  new_cache_flag = cache_flag & (~XCACHE_ENTRY_TO_BE_RECOMPILED);
	}
      while (!XCACHE_ATOMIC_CAS_CACHE_FLAG (&to_be_recompiled->xasl_id, cache_flag, new_cache_flag));
      xcache_unfix (thread_p, to_be_recompiled);
    }
  xcache_free_block (sql_hash_text);
  return error_code;
}

/*
 * xcache_invalidate_qcaches () - Invalidate all query cache entries which pass the invalidation check.
 *				  all invalidated query cache entries are removed.
 *
 * return		 : Void.
 * thread_p (in)	 : Thread entry.
 * invalidate_check (in) : Invalidation check function.
 * arg (in)		 : Argument for invalidation check function.
 */
int
xcache_invalidate_qcaches (THREAD_ENTRY * thread_p, const OID * oid)
{
  bool finished = false;
  XASL_CACHE_ENTRY *xcache_entry = NULL;

  if (!xcache_Enabled)
    {
      return NO_ERROR;
    }

  xcache_hashmap_iterator iter = { thread_p, xcache_Hashmap };

  while (!finished)
    {
      /* make sure to start from beginning */
      iter.restart ();

      /* Iterate through hash, check entry OID's and if one matches the argument, mark the entry for delete and save
       * it in delete_xids buffer. We cannot delete them from hash while iterating, because the one lock-free
       * transaction can be used for one hash entry only.
       */
      while (true)
	{
	  int num_entries;

	  xcache_entry = iter.iterate ();
	  if (xcache_entry == NULL)
	    {
	      finished = true;
	      break;
	    }
	  if (xcache_entry->list_ht_no < 0)
	    {
	      continue;
	    }

	  if (xcache_entry_is_related_to_oid (xcache_entry, oid))
	    {
	      (void) qfile_clear_list_cache (thread_p, xcache_entry, false);
	    }
	}
    }

  return NO_ERROR;
}

/*
 * xcache_invalidate_entries () - Invalidate all cache entries which pass the invalidation check. If there is no
 *				  invalidation check, all cache entries are removed.
 * return		 : Void.
 * thread_p (in)	 : Thread entry.
 * invalidate_check (in) : Invalidation check function.
 * arg (in)		 : Argument for invalidation check function.
 */
static void
xcache_invalidate_entries (THREAD_ENTRY * thread_p, bool (*invalidate_check) (XASL_CACHE_ENTRY *, const void *),
			   const void *arg)
{
#define XCACHE_DELETE_XIDS_SIZE 1024
  XASL_CACHE_ENTRY *xcache_entry = NULL;
  XASL_ID delete_xids[XCACHE_DELETE_XIDS_SIZE];
  int n_delete_xids = 0;
  int xid_index = 0;
  bool finished = false;
  bool del_mark;

  if (!xcache_Enabled)
    {
      return;
    }

  xcache_hashmap_iterator iter = { thread_p, xcache_Hashmap };

  while (!finished)
    {
      /* make sure to start from beginning */
      iter.restart ();

      /* Iterate through hash, check entry OID's and if one matches the argument, mark the entry for delete and save
       * it in delete_xids buffer. We cannot delete them from hash while iterating, because the one lock-free
       * transaction can be used for one hash entry only.
       */
      while (true)
	{
	  xcache_entry = iter.iterate ();
	  if (xcache_entry == NULL)
	    {
	      finished = true;
	      break;
	    }

	  /* Check invalidation conditions. */
	  if (invalidate_check == NULL || invalidate_check (xcache_entry, arg))
	    {
	      del_mark = xcache_entry_mark_deleted (thread_p, xcache_entry);
	      if (xcache_entry->list_ht_no >= 0)
		{
		  /* delete query cache even though del_makr is false */
		  {
		    qfile_clear_list_cache (thread_p, xcache_entry, true);
		  }
		}

	      /* Mark entry as deleted. */
	      if (del_mark)
		{
		  /* Successfully marked for delete. Save it to delete after the iteration. */
		  delete_xids[n_delete_xids++] = xcache_entry->xasl_id;
		}
	    }

	  if (n_delete_xids == XCACHE_DELETE_XIDS_SIZE)
	    {
	      /* Full buffer. Interrupt iteration and we'll start over. */
	      xcache_Hashmap.end_tran (thread_p);

	      xcache_log ("xcache_remove_by_oid full buffer\n" XCACHE_LOG_TRAN_TEXT, XCACHE_LOG_TRAN_ARGS (thread_p));

	      break;
	    }
	}

      /* Remove collected entries. */
      for (xid_index = 0; xid_index < n_delete_xids; xid_index++)
	{
	  if (!xcache_Hashmap.erase (thread_p, delete_xids[xid_index]))
	    {
	      /* I don't think this is expected. */
	      assert (false);
	    }
	}
      n_delete_xids = 0;
    }
  xcache_Hashmap.reclaim (thread_p);

#undef XCACHE_DELETE_XIDS_SIZE
}

/*
 * xcache_entry_get_entrysize () - Get the size of an XASL cache entry that is being inserted, without its clones.
 *
 * return	     : Size of the XASL cache entry; from the insert on mem_size has it.
 * xcache_entry (in) : XASL cache entry.
 */
static INT32
xcache_entry_get_entrysize (XASL_CACHE_ENTRY * xcache_entry)
{
  const EXECUTION_INFO *info = &xcache_entry->sql_info;

  return (INT32) (sizeof (XASL_CACHE_ENTRY) + sizeof (XASL_CLONE) * xcache_entry->cache_clones_capacity)
    + xcache_get_block_memory (xcache_entry->stream.buffer, xcache_entry->stream.buffer_size)
    + xcache_get_block_memory (info->sql_hash_text,
			       xcache_entry->sql_text_size
			       + sizeof (XCACHE_RELATED_OBJECT) * xcache_entry->n_related_objects);
}

/*
 * xcache_entry_get_entrysize () - Get the size of the XASL cache entry. (estimated size)
 *
 * return	     : Size of the XASL cache entry.
 * xcache_entry (in) : XASL cache entry.
 */
static INT64
xcache_entry_get_clonesize (XASL_CACHE_ENTRY * xcache_entry)
{
  INT64 clone_size = sizeof (xasl_unpack_info) + sizeof (XASL_NODE)
    + (INT64) UNPACK_SCALE * xcache_entry->stream.buffer_size;
  if (xcache_entry->last_clone_size > 0)
    {
      clone_size = xcache_entry->last_clone_size;	/* the clones of an entry are alike */
    }
  clone_size *= xcache_entry->n_cache_clones;
  return clone_size;
}

/*
 * xcache_entry_is_related_to_oid () - Is XASL cache entry related to the OID given as argument.
 *
 * return	     : True if entry is related, false otherwise.
 * xcache_entry (in) : XASL cache entry.
 * arg (in)	     : Pointer to OID.
 */
static bool
xcache_entry_is_related_to_oid (XASL_CACHE_ENTRY * xcache_entry, const void *arg)
{
  int oid_idx = 0;
  const OID *related_to_oid = (OID *) arg;

  assert (xcache_entry != NULL);
  assert (related_to_oid != NULL);

  for (oid_idx = 0; oid_idx < xcache_entry->n_related_objects; oid_idx++)
    {
      if (OID_EQ (&xcache_entry->related_objects[oid_idx].oid, related_to_oid))
	{
	  /* Found relation. */
	  return true;
	}
    }
  /* Not related. */
  return false;
}

/*
 * xcache_remove_by_oid () - Remove all XASL cache entries related to given object.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 * oid (in)	 : Object ID.
 */
void
xcache_remove_by_oid (THREAD_ENTRY * thread_p, const OID * oid)
{
  if (!xcache_Enabled)
    {
      return;
    }

  xcache_check_logging ();

  xcache_log ("remove all entries: \n"
	      "\t OID = %d|%d|%d \n" XCACHE_LOG_TRAN_TEXT, OID_AS_ARGS (oid), XCACHE_LOG_TRAN_ARGS (thread_p));
  xcache_invalidate_entries (thread_p, xcache_entry_is_related_to_oid, (void *) oid);
}

/*
 * xcache_entry_is_related_to_sha1 () - Is XASL cache entry related to the sha1 given as argument.
 *
 * return	     : True if entry is related, false otherwise.
 * xcache_entry (in) : XASL cache entry.
 * arg (in)	     : sha1 string.
 */
static bool
xcache_entry_is_related_to_sha1 (XASL_CACHE_ENTRY * xcache_entry, const void *arg)
{
  char sha1_xasl[45];
  const char *sha1 = (const char *) arg;

  assert (xcache_entry != NULL);
  assert (sha1 != NULL);

  sprintf (sha1_xasl, "%08x %08x %08x %08x %08x", SHA1_AS_ARGS (&xcache_entry->xasl_id.sha1));
  sha1_xasl[44] = '\0';

  if (strncmp (sha1_xasl, sha1, strlen (sha1_xasl)) == 0)
    {
      /* Found relation. */
      return true;
    }
  /* Not related. */
  return false;
}

/*
 * xcache_entry_print_query_sha1 () - Print the sha1 that the base entry and the bind-value plan variants of one query
 *				      have in common.
 *
 * return	     : Void.
 * xcache_entry (in) : XASL cache entry.
 * sha1_query (out)  : sha1 string, 45 bytes.
 *
 * A variant is a cache entry of its own. Its hash text is that of the query with the variant key in it (see
 * do_append_bind_variant_key), so the hash text without the key has the sha1 of the base entry. Any other entry has its
 * own sha1 here.
 */
static void
xcache_entry_print_query_sha1 (XASL_CACHE_ENTRY * xcache_entry, char *sha1_query)
{
  const char *text, *key, *next, *key_tail;
  char *query_text;
  size_t head_len, tail_len;
  SHA1Hash query_hash;

  assert (xcache_entry != NULL);
  assert (sha1_query != NULL);

  sprintf (sha1_query, "%08x %08x %08x %08x %08x", SHA1_AS_ARGS (&xcache_entry->xasl_id.sha1));

  text = xcache_entry->sql_info.sql_hash_text;
  if (text == NULL)
    {
      return;
    }

  /* The key is the last one in the text, and only the share key of the query may follow it: a string of the query may
   * look like a key. */
  key = NULL;
  for (next = strstr (text, BIND_VARIANT_KEY_HEAD); next != NULL; next = strstr (next + 1, BIND_VARIANT_KEY_HEAD))
    {
      key = next;
    }
  if (key == NULL)
    {
      return;
    }
  key_tail = strstr (key + strlen (BIND_VARIANT_KEY_HEAD), BIND_VARIANT_KEY_TAIL);
  if (key_tail == NULL)
    {
      return;
    }
  key_tail += strlen (BIND_VARIANT_KEY_TAIL);
  if (key_tail[0] != '\0'
      && (strncmp (key_tail, SHARE_KEY_HEAD, strlen (SHARE_KEY_HEAD)) != 0 || strchr (key_tail, '\'') != NULL))
    {
      /* a closing quote after it: it is in a string of the query */
      return;
    }

  /* the text before the key and the text after it (the share key of the query, if any) are the text of the query */
  head_len = key - text;
  tail_len = strlen (key_tail);
  query_text = (char *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, head_len + tail_len + 1);
  if (query_text == NULL)
    {
      /* the entry is taken by its own sha1 only */
      return;
    }
  memcpy (query_text, text, head_len);
  memcpy (query_text + head_len, key_tail, tail_len + 1);

  if (SHA1Compute ((const unsigned char *) query_text, head_len + tail_len, &query_hash) == NO_ERROR)
    {
      sprintf (sha1_query, "%08x %08x %08x %08x %08x", SHA1_AS_ARGS (&query_hash));
    }
  else
    {
      er_clear ();
    }
  shmem_free_and_init (query_text);
}

/*
 * xcache_entry_is_of_query_sha1 () - Is XASL cache entry the base entry or a bind-value plan variant of the query.
 *
 * return	     : True if entry is of the query, false otherwise.
 * xcache_entry (in) : XASL cache entry.
 * arg (in)	     : sha1 string of the query (see xcache_entry_print_query_sha1).
 */
static bool
xcache_entry_is_of_query_sha1 (XASL_CACHE_ENTRY * xcache_entry, const void *arg)
{
  char sha1_query[45];

  assert (arg != NULL);

  xcache_entry_print_query_sha1 (xcache_entry, sha1_query);
  return strncmp (sha1_query, (const char *) arg, strlen (sha1_query)) == 0;
}

/*
 * xcache_remove_by_sha1 () - Remove all XASL cache entries of the query that has an entry with the sha1.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 * sha1 (in)	 : sha1 string, of the base entry of the query or of any of its bind-value plan variants.
 *
 * The entries are told by their own text and not by a base entry or by its variant directory: the variants of every
 * generation of the query are removed, whether or not their base entry is still in the cache.
 */
void
xcache_remove_by_sha1 (THREAD_ENTRY * thread_p, const char *sha1)
{
  XASL_CACHE_ENTRY *xcache_entry = NULL;
  char sha1_query[45];
  bool found = false;

  if (!xcache_Enabled)
    {
      return;
    }

  xcache_check_logging ();

  xcache_log ("remove entries: \n" "\t sha1 = %s \n" XCACHE_LOG_TRAN_TEXT, sha1, XCACHE_LOG_TRAN_ARGS (thread_p));

  /* The sha1 may be that of a variant: find the query it belongs to. Entries of the same sha1 have the same text, so it
   * does not matter which one is found, nor whether it is replaced before the removal. */
  {
    xcache_hashmap_iterator iter = { thread_p, xcache_Hashmap };

    while ((xcache_entry = iter.iterate ()) != NULL)
      {
	if (!found && xcache_entry_is_related_to_sha1 (xcache_entry, sha1))
	  {
	    xcache_entry_print_query_sha1 (xcache_entry, sha1_query);
	    found = true;
	  }
      }
  }

  /* without such an entry, the sha1 may still be that of a base entry that left the cache before its variants */
  xcache_invalidate_entries (thread_p, xcache_entry_is_of_query_sha1, found ? sha1_query : sha1);
}

/*
 * xcache_remove_query () - Remove the base entry of a query and its bind-value plan variants, given any one of them.
 *
 * return	     : False if the query has no plan variants: nothing is removed. True if its entries are gone.
 * thread_p (in)     : Thread entry.
 * xcache_entry (in) : XASL cache entry, fixed by the caller.
 *
 * The next one to prepare the query inserts a base entry of another generation (time_stored), and the variants are
 * learned again. A client that holds an XASL_ID of the removed generation fails to find its entry and starts over too
 * (db_bind_variant_restart).
 *
 * An entry somebody is recompiling at this moment stays, replaced by one compiled now. If it is the base entry, the
 * query keeps its generation and its variant numbers, and only the plans of the variants are compiled again.
 */
static bool
xcache_remove_query (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry)
{
  char sha1_query[45];

  if (ATOMIC_INC_32 (&xcache_entry->xasl_id.cache_flag, 0) & XCACHE_ENTRY_MARK_DELETED)
    {
      /* Somebody removed it since the caller found it. What the cache has now may be the next generation. */
      return true;
    }

  xcache_entry_print_query_sha1 (xcache_entry, sha1_query);
  if (xcache_entry->bind_dir == NULL && xcache_entry_is_related_to_sha1 (xcache_entry, sha1_query))
    {
      /* a base entry, and no variants */
      return false;
    }

  xcache_log ("remove a query and its plan variants: \n"
	      XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
	      XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));
  xcache_invalidate_entries (thread_p, xcache_entry_is_of_query_sha1, sha1_query);
  return true;
}

/*
 * xcache_drop_all () - Remove all entries from XASL cache.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 */
void
xcache_drop_all (THREAD_ENTRY * thread_p)
{
  if (!xcache_Enabled)
    {
      return;
    }

  xcache_check_logging ();

  xcache_log ("drop all queries \n" XCACHE_LOG_TRAN_TEXT, XCACHE_LOG_TRAN_ARGS (thread_p));
  xcache_invalidate_entries (thread_p, NULL, NULL);
}

/*
 * xcache_drop_clones () - Free the clones kept in XASL cache entries. The entries stay in cache.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * sha1 (in)	 : Free only the clones of the entries with this sha1. NULL for all entries.
 */
int
xcache_drop_clones (THREAD_ENTRY * thread_p, const char *sha1)
{
  XASL_CACHE_ENTRY *xcache_entry = NULL;
  XASL_CLONE *clones = NULL;
  int n_clones = 0;
  int i;

  if (!xcache_Enabled || !xcache_uses_clones ())
    {
      return NO_ERROR;
    }

  /* Free the clones after unlocking cache_clones_mutex; executions of the query lock it to fetch a clone. */
  clones = (XASL_CLONE *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, xcache_Max_clones * sizeof (XASL_CLONE));
  if (clones == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, xcache_Max_clones * sizeof (XASL_CLONE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  xcache_check_logging ();

  xcache_log ("drop clones: \n" "\t sha1 = %s \n" XCACHE_LOG_TRAN_TEXT, sha1 != NULL ? sha1 : "(all)",
	      XCACHE_LOG_TRAN_ARGS (thread_p));

  xcache_hashmap_iterator iter = { thread_p, xcache_Hashmap };

  while ((xcache_entry = iter.iterate ()) != NULL)
    {
      if (sha1 != NULL && !xcache_entry_is_related_to_sha1 (xcache_entry, sha1))
	{
	  continue;
	}

      (void) pthread_mutex_lock (&xcache_entry->cache_clones_mutex);
      assert (xcache_entry->n_cache_clones <= xcache_Max_clones);
      n_clones = xcache_entry->n_cache_clones;
      memcpy (clones, xcache_entry->cache_clones, n_clones * sizeof (XASL_CLONE));
      xcache_entry->n_cache_clones = 0;
      (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);

      for (i = 0; i < n_clones; i++)
	{
	  xcache_clone_decache (thread_p, &clones[i], xcache_entry);
	}
    }

  shmem_free_and_init (clones);
  return NO_ERROR;
}

#if defined (SERVER_MODE)
/* Zero-allocation non-blocking LRU clone eviction pass for shmem-evict Tier 2a. */
size_t
xcache_evict_clones_trylock (THREAD_ENTRY * thread_p, size_t target_bytes)
{
  constexpr int CAND_CAP = 64;
  constexpr int TMP_CAP = 32;
  cubmem::oldest_candidate_heap < XASL_ID, CAND_CAP > cands;
  XASL_CLONE tmp[TMP_CAP];
  size_t freed_bytes = 0;

  if (target_bytes == 0 || !xcache_Enabled || !xcache_uses_clones ())
    {
      return 0;
    }

  xcache_hashmap_iterator iter = { thread_p, xcache_Hashmap };
  int max_scan = MAX (xcache_Soft_capacity * 2, 4096);
  bool finished = false;
  bool started = false;
  for (int scanned = 0; scanned < max_scan; scanned++)
    {
      XASL_CACHE_ENTRY *xcache_entry = iter.iterate ();
      if (xcache_entry == NULL)
	{
	  finished = true;
	  break;
	}
      started = true;
      if (xcache_entry->n_cache_clones <= 0
	  || (xcache_entry->xasl_id.cache_flag & (XCACHE_ENTRY_MARK_DELETED | XCACHE_ENTRY_WAS_RECOMPILED)) != 0)
	{
	  continue;
	}
      cands.push (xcache_entry->xasl_id, (int64_t) xcache_entry->time_last_used.tv_sec,
		  (uint64_t) ATOMIC_LOAD_64 (&xcache_entry->ref_count));
    }
  if (!finished && started)
    {
      xcache_Hashmap.end_tran (thread_p);
    }
  if (cands.empty ())
    {
      return 0;
    }

  cands.sort_oldest_first ();

  for (size_t idx = 0; idx < cands.size () && freed_bytes < target_bytes; idx++)
    {
      XASL_ID lookup_id = cands[idx].value;
      lookup_id.cache_flag = XCACHE_ENTRY_EVICT_PEEK;
      XASL_CACHE_ENTRY *xcache_entry = xcache_Hashmap.find (thread_p, lookup_id);
      if (xcache_entry == NULL)
	{
	  continue;
	}
      while (freed_bytes < target_bytes)
	{
	  if (pthread_mutex_trylock (&xcache_entry->cache_clones_mutex) != 0)
	    {
	      break;
	    }
	  int n_take = 0;
	  size_t taken_bytes = 0;
	  size_t remain = target_bytes - freed_bytes;
	  while (xcache_entry->n_cache_clones > 0 && n_take < TMP_CAP && taken_bytes < remain)
	    {
	      XASL_CLONE clone = xcache_entry->cache_clones[--xcache_entry->n_cache_clones];
	      INT32 csz = xcache_get_clone_size (xcache_entry, &clone);
	      tmp[n_take++] = clone;
	      if (csz > 0)
		{
		  taken_bytes += (size_t) csz;
		}
	    }
	  (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
	  if (n_take == 0)
	    {
	      break;
	    }
	  for (int i = 0; i < n_take; i++)
	    {
	      INT32 csz = xcache_get_clone_size (xcache_entry, &tmp[i]);
	      xcache_clone_decache (thread_p, &tmp[i], xcache_entry);
	      if (csz > 0)
		{
		  freed_bytes += (size_t) csz;
		}
	    }
	  if (n_take < TMP_CAP)
	    {
	      break;
	    }
	}
      xcache_Hashmap.end_tran (thread_p);
    }
  return freed_bytes;
}

/* The execution follows the prepare by one round trip and what the client does in between. A client that is slower than
 * this prepares again (MAX_XASL_RETRIES). A plan that nobody executes stays this much longer: two rounds of the
 * eviction daemon. */
#define XCACHE_PREPARED_GRACE_MSEC 2000

/* Whether a client prepared the entry a moment ago and did not execute it yet. The eviction takes the entry used least
 * recently and least often, which is a new one when all others run: the client would find its plan gone, prepare it
 * again and lose it again. */
static bool
xcache_is_about_to_execute (const XASL_CACHE_ENTRY * xcache_entry, INT64 now_msec)
{
  INT64 prepared_msec = __atomic_load_n (&xcache_entry->prepared_msec, __ATOMIC_RELAXED);

  return prepared_msec != 0 && now_msec - prepared_msec < XCACHE_PREPARED_GRACE_MSEC;
}

/* Zero-allocation non-blocking LRU eviction of unpinned XASL entries without list cache (shmem-evict Tier 2a). */
size_t
xcache_evict_no_list_trylock (THREAD_ENTRY * thread_p, size_t target_bytes)
{
  constexpr int CAND_CAP = 64;
  cubmem::oldest_candidate_heap < XASL_ID, CAND_CAP > cands;
  size_t evicted = 0;
  size_t freed_bytes = 0;

  if (target_bytes == 0 || !xcache_Enabled)
    {
      return 0;
    }

  const INT32 deleted_flag = XCACHE_ENTRY_DELETED_BY_ME;
  const INT64 now_msec = xcache_monotonic_msec ();
  xcache_hashmap_iterator iter = { thread_p, xcache_Hashmap };
  int max_scan = MAX (xcache_Soft_capacity * 2, 4096);
  bool finished = false;
  bool started = false;
  for (int scanned = 0; scanned < max_scan; scanned++)
    {
      XASL_CACHE_ENTRY *xcache_entry = iter.iterate ();
      if (xcache_entry == NULL)
	{
	  finished = true;
	  break;
	}
      started = true;
      if (xcache_entry->list_ht_no >= 0 || xcache_entry->xasl_id.cache_flag != 0
	  || xcache_is_about_to_execute (xcache_entry, now_msec))
	{
	  continue;
	}
      cands.push (xcache_entry->xasl_id, (int64_t) xcache_entry->time_last_used.tv_sec,
		  (uint64_t) ATOMIC_LOAD_64 (&xcache_entry->ref_count));
    }
  if (!finished && started)
    {
      xcache_Hashmap.end_tran (thread_p);
    }
  if (cands.empty ())
    {
      return 0;
    }

  cands.sort_oldest_first ();

  for (size_t idx = 0; idx < cands.size () && freed_bytes < target_bytes; idx++)
    {
      XASL_ID lookup_id = cands[idx].value;
      lookup_id.cache_flag = XCACHE_ENTRY_EVICT_PEEK;
      XASL_CACHE_ENTRY *xcache_entry = xcache_Hashmap.find (thread_p, lookup_id);
      if (xcache_entry == NULL)
	{
	  continue;
	}
      if (xcache_entry->list_ht_no >= 0 || xcache_entry->xasl_id.cache_flag != 0)
	{
	  xcache_Hashmap.end_tran (thread_p);
	  continue;
	}
      if (pthread_mutex_trylock (&xcache_entry->cache_clones_mutex) != 0)
	{
	  xcache_Hashmap.end_tran (thread_p);
	  continue;
	}
      /* list_ht_no is set in this critical section, by a user that has the entry fixed: without it, one could fix the
       * entry, set list_ht_no and unfix the entry between the check and the CAS, and its results would lose their plan */
      const bool has_list_cache = !QFILE_IS_LIST_CACHE_DISABLED;
      if (has_list_cache && csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, NOT_WAIT) != NO_ERROR)
	{
	  (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
	  xcache_Hashmap.end_tran (thread_p);
	  continue;
	}
      const bool is_taken = xcache_entry->list_ht_no < 0 && !xcache_is_about_to_execute (xcache_entry, now_msec)
	&& XCACHE_ATOMIC_CAS_CACHE_FLAG (&xcache_entry->xasl_id, 0, deleted_flag);
      if (has_list_cache)
	{
	  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);
	}
      if (!is_taken)
	{
	  (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
	  xcache_Hashmap.end_tran (thread_p);
	  continue;
	}
      size_t entry_bytes = (size_t) MAX (xcache_entry->mem_size, 0)
	+ (size_t) MAX (xcache_entry_get_clonesize (xcache_entry), 0) + sizeof (XASL_CACHE_ENTRY);
      while (xcache_entry->n_cache_clones > 0)
	{
	  xcache_clone_decache (thread_p, &xcache_entry->cache_clones[--xcache_entry->n_cache_clones], xcache_entry);
	}
      (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
      xcache_stat_entry_deleted (thread_p, true);
      xcache_entry_sub_mem_size (xcache_entry);
      xcache_free_deleted_stream (xcache_entry);
      XASL_ID del_xid = xcache_entry->xasl_id;
      xcache_Hashmap.end_tran (thread_p);

      if (xcache_Hashmap.erase (thread_p, del_xid))
	{
	  evicted++;
	  freed_bytes += entry_bytes;
	}
    }
  if (evicted > 0)
    {
      ATOMIC_INC_64 (&xcache_Evicted_count, (INT64) evicted);
      xcache_Hashmap.reclaim (thread_p);
    }
  return freed_bytes;
}
#endif /* SERVER_MODE */

/*
 * xcache_note_prepared () - A client is about to execute the entry: the eviction leaves it for a moment.
 *
 * return	     : Void.
 * xcache_entry (in) : XASL cache entry, fixed by the caller.
 */
void
xcache_note_prepared (XASL_CACHE_ENTRY * xcache_entry)
{
  __atomic_store_n (&xcache_entry->prepared_msec, xcache_monotonic_msec (), __ATOMIC_RELAXED);
}

/*
 * xcache_get_evicted_count () - Number of entries that were evicted for memory since the server started.
 */
INT64
xcache_get_evicted_count (void)
{
  return __atomic_load_n (&xcache_Evicted_count, __ATOMIC_RELAXED);
}

/*
 * xcache_dump () - Dump XASL cache.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 * fp (out)	 : Output.
 */
void
xcache_dump (THREAD_ENTRY * thread_p, FILE * fp)
{
  XASL_CACHE_ENTRY *xcache_entry = NULL;
  int oid_index;
  char *sql_id = NULL;

  assert (fp);

  fprintf (fp, "\n");

  if (!xcache_Enabled)
    {
      fprintf (fp, "XASL cache is disabled.\n");
      return;
    }

  /* NOTE: While dumping information, other threads are still free to modify the existing entries. */

  fprintf (fp, "XASL cache\n");
  fprintf (fp, "Stats: \n");
  fprintf (fp, "Current entry count:        %d\n", ATOMIC_INC_32 (&xcache_Entry_count, 0));
  fprintf (fp, "Lookups:                    %lld\n", (long long) XCACHE_STAT_GET (lookups));
  fprintf (fp, "Hits:                       %lld\n", (long long) XCACHE_STAT_GET (hits));
  fprintf (fp, "Miss:                       %lld\n", (long long) XCACHE_STAT_GET (miss));
  fprintf (fp, "Inserts:                    %lld\n", (long long) XCACHE_STAT_GET (inserts));
  fprintf (fp, "Found at insert:            %lld\n", (long long) XCACHE_STAT_GET (found_at_insert));
  fprintf (fp, "Recompiles:                 %lld\n", (long long) XCACHE_STAT_GET (recompiles));
  fprintf (fp, "Failed recompiles:          %lld\n", (long long) XCACHE_STAT_GET (failed_recompiles));
  fprintf (fp, "Deletes:                    %lld\n", (long long) XCACHE_STAT_GET (deletes));
  fprintf (fp, "Fix:                        %lld\n", (long long) XCACHE_STAT_GET (fix));
  fprintf (fp, "Unfix:                      %lld\n", (long long) XCACHE_STAT_GET (unfix));
  fprintf (fp, "Cache cleanups:             %lld\n", (long long) XCACHE_STAT_GET (cleanups));
  fprintf (fp, "Deletes at cleanup:	    %lld\n", (long long) XCACHE_STAT_GET (deletes_at_cleanup));
  /* add overflow, RT checks. */

  /* Memory info */
  fprintf (fp, "\n");
  fprintf (fp, "XASL Cache Memory Info:\n");

  double max_mem_mb = xcache_Hard_limit / (1024.0 * 1024.0);
  double curr_mem_kb = xcache_Memory_usage_cache / (1024.0);
  double curr_mem_clone_kb = xcache_Memory_usage_clone / (1024.0);
  double max_plan_mb = xcache_Max_plan_size / (1024.0 * 1024.0);
  double usage_percent = (curr_mem_kb + curr_mem_clone_kb) / max_mem_mb * 100.0 / 1024;
  fprintf (fp, "  Memory Hard Limit:           %.2f MB\n", max_mem_mb);
  fprintf (fp, "  Current Memory (cache):      %.2f KB\n", curr_mem_kb);
  fprintf (fp, "  Current Memory (clone):      %.2f KB\n", curr_mem_clone_kb);
  fprintf (fp, "  Total Memory:                %.2f KB\n", curr_mem_kb + curr_mem_clone_kb);
  fprintf (fp, "  Max Plan Size:               %.2f MB\n", max_plan_mb);
  fprintf (fp, "  Usage Percent:               %.2f%%\n", usage_percent);
  fprintf (fp, "\n");

  xcache_hashmap_iterator iter = { thread_p, xcache_Hashmap };

  fprintf (fp, "\nEntries:\n");
  while ((xcache_entry = iter.iterate ()) != NULL)
    {
      double entry_byte;
      double entry_percent;
      double clone_byte;
      double clone_percent;
      fprintf (fp, "\n");
      fprintf (fp, "------------------------------------------------------------\n");
      fprintf (fp, "  XASL_ID = { \n");
      fprintf (fp, "              sha1 = { %08x %08x %08x %08x %08x }, \n", SHA1_AS_ARGS (&xcache_entry->xasl_id.sha1));
      fprintf (fp, "	          time_stored = %d sec, %d usec \n",
	       xcache_entry->xasl_id.time_stored.sec, xcache_entry->xasl_id.time_stored.usec);
      fprintf (fp, "            } \n");
      /* TODO :: Memory Usage */
      entry_byte = xcache_entry->mem_size;
      entry_percent = (double) entry_byte / (xcache_Hard_limit) * 100.0;
      clone_byte = xcache_entry_get_clonesize (xcache_entry);
      clone_percent = (double) clone_byte / (xcache_Hard_limit) * 100.0;
      fprintf (fp, "  Memory Usage: %.2f Bytes (%.1f%% of total cache)\n", entry_byte, entry_percent);
      fprintf (fp, "  Clone Memory Usage: %.2f Bytes (%.1f%% of total cache)\n", clone_byte, clone_percent);
      fprintf (fp, "  fix_count = %d \n", xcache_entry->xasl_id.cache_flag & XCACHE_ENTRY_FIX_COUNT_MASK);
      fprintf (fp, "  cache flags = %08x \n", xcache_entry->xasl_id.cache_flag & XCACHE_ENTRY_FLAGS_MASK);
      fprintf (fp, "  reference count = %lld \n", (long long) ATOMIC_INC_64 (&xcache_entry->ref_count, 0));
      fprintf (fp, "  time second last used = %lld \n", (long long) xcache_entry->time_last_used.tv_sec);
      if (xcache_uses_clones ())
	{
	  fprintf (fp, "  clone count = %d \n", xcache_entry->n_cache_clones);
	}
      if (xcache_entry->bind_dir != NULL)
	{
	  pthread_mutex_lock (&xcache_entry->cache_clones_mutex);
	  if (xcache_entry->bind_dir != NULL)
	    {
	      struct xcache_bind_dir *dir = xcache_entry->bind_dir;
	      int v, pending = 0;

	      for (v = 0; v < dir->next_variant; v++)
		{
		  pending += dir->resolved[v] ? 0 : 1;
		}
	      fprintf (fp, "  bind variants: plans = %d, compiles = %d, pending = %d, limit = %d, fingerprints = %d, "
		       "server checks = %d \n", dir->plans, dir->next_variant, pending, dir->limit, dir->n_records,
		       dir->checks);
	    }
	  pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
	}
      fprintf (fp, "  sql info: \n");

      qmgr_get_sql_id (thread_p, &sql_id, xcache_entry->sql_info.sql_hash_text,
		       strlen (xcache_entry->sql_info.sql_hash_text));
      fprintf (fp, "    SQL_ID = %s \n", sql_id ? sql_id : "(UNKNOWN)");
      if (sql_id != NULL)
	{
	  shmem_free_and_init (sql_id);
	}

      fprintf (fp, "    sql user text = %s \n", xcache_entry->sql_info.sql_user_text);
      fprintf (fp, "    sql hash text = %s \n", xcache_entry->sql_info.sql_hash_text);
      fprintf (fp, "    sql plan text = %s \n",
	       xcache_entry->sql_info.sql_plan_text ? xcache_entry->sql_info.sql_plan_text : "(NONE)");

      fprintf (fp, "  OID_LIST (count = %d): \n", xcache_entry->n_related_objects);
      for (oid_index = 0; oid_index < xcache_entry->n_related_objects; oid_index++)
	{
	  fprintf (fp, "    OID = %d|%d|%d, LOCK = %*s, TCARD = %8d \n",
		   OID_AS_ARGS (&xcache_entry->related_objects[oid_index].oid),
		   LOCK_MODE_STR_MAX_LENGTH,
		   lock_to_lockmode_string (xcache_entry->related_objects[oid_index].lock),
		   xcache_entry->related_objects[oid_index].tcard);
	}
      fprintf (fp, "------------------------------------------------------------\n");
    }

  /* TODO: add more */
}

/*
 * xcache_can_entry_cache_list () - Can entry cache list files?
 *
 * return	     : True/false.
 * xcache_entry (in) : XASL cache entry.
 */
bool
xcache_can_entry_cache_list (XASL_CACHE_ENTRY * xcache_entry)
{
  if (!xcache_Enabled)
    {
      return false;
    }
  return (xcache_entry != NULL && (xcache_entry->xasl_id.cache_flag & XCACHE_ENTRY_FLAGS_MASK) == 0);
}

/*
 * xcache_clone_decache () - Free cached XASL clone resources.
 *
 * return	   : Void.
 * thread_p (in)   : Thread entry.
 * xclone (in/out) : XASL cache clone.
 */
static void
xcache_clone_decache (THREAD_ENTRY * thread_p, XASL_CLONE * xclone, XASL_CACHE_ENTRY * xcache_entry)
{

  ATOMIC_INC_32 (&xcache_Memory_usage_clone, -xcache_get_clone_size (xcache_entry, xclone));

#if defined (SERVER_MODE)
  /* the tree goes with its arena */
  shmem_arena_t *arena = xclone->xasl_buf->clone_arena;
  HL_HEAPID save_heapid = db_change_private_heap (thread_p, shmem_arena_to_heap_id (arena));
  XASL_SET_FLAG (xclone->xasl, XASL_DECACHE_CLONE);
  qexec_clear_xasl (thread_p, xclone->xasl, true, false);
  shmem_arena_destroy (arena);
  xclone->xasl_buf = NULL;
#else /* !SERVER_MODE */
  HL_HEAPID save_heapid = db_change_private_heap (thread_p, 0);
  XASL_SET_FLAG (xclone->xasl, XASL_DECACHE_CLONE);
  qexec_clear_xasl (thread_p, xclone->xasl, true, false);
  free_xasl_unpack_info (thread_p, xclone->xasl_buf);
#endif /* !SERVER_MODE */
  xclone->xasl = NULL;
  (void) db_change_private_heap (thread_p, save_heapid);
}

/*
 * xcache_retire_clone () - Retire XASL clone. If clones caches are enabled, first try to cache it in xcache_entry.
 *
 * return	     : Void.
 * thread_p (in)     : Thread entry.
 * xcache_entry (in) : XASL cache entry.
 * xclone (in)	     : XASL clone.
 */
void
xcache_retire_clone (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry, XASL_CLONE * xclone)
{
  /* Free XASL. Be sure that was already cleared to avoid memory leaks. */
  assert (IS_XASL_INITIAL_STATUS (xclone->xasl->status));
  if (xcache_uses_clones ())
    {
#if defined (SERVER_MODE)
      xcache_uncharge_clone (xclone);
#endif /* SERVER_MODE */
      INT32 clone_size = xcache_get_clone_size (xcache_entry, xclone);

      pthread_mutex_lock (&xcache_entry->cache_clones_mutex);
      /* Add the clone before reading the cache usage, so concurrent retirements and inserts cannot miss each other. */
      (void) ATOMIC_INC_32 (&xcache_Memory_usage_clone, clone_size);
      /* The clones kept for one plan may take up to xcache_Max_plan_size. That of a statement that was refused memory is
       * not kept: what it built on the first row (expr_compile.h) can be missing. */
      if (!(xcache_entry->xasl_id.cache_flag & XCACHE_ENTRY_MARK_DELETED)
	  && !workmem_heap_must_fail (thread_p->private_heap_id)
	  && xcache_get_memory_usage () < xcache_Soft_limit
	  && xcache_entry->n_cache_clones < xcache_Max_clones
	  && ((INT64) (xcache_entry->n_cache_clones + 1) * clone_size) <= xcache_Max_plan_size)
	{
	  if (xcache_entry->n_cache_clones == xcache_entry->cache_clones_capacity
	      && xcache_entry->cache_clones_capacity < xcache_Max_clones)
	    {
	      /* Extend cache clone buffer. */
	      XASL_CLONE *new_clones = NULL;
	      int old_capacity = xcache_entry->cache_clones_capacity;
	      int new_capacity = MIN (xcache_Max_clones, xcache_entry->cache_clones_capacity * 2);
	      if (xcache_entry->cache_clones == &xcache_entry->one_clone)
		{
		  assert (xcache_entry->cache_clones_capacity == 1);
		  new_clones =
		    (XASL_CLONE *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, new_capacity * sizeof (XASL_CLONE));
		  if (new_clones != NULL)
		    {
		      new_clones[0].xasl = xcache_entry->cache_clones[0].xasl;
		      new_clones[0].xasl_buf = xcache_entry->cache_clones[0].xasl_buf;
		    }
		}
	      else
		{
		  new_clones =
		    (XASL_CLONE *) shmem_realloc_unlimited (SHMEM_ID_XCACHE_META, xcache_entry->cache_clones,
							    new_capacity * sizeof (XASL_CLONE));
		}
	      if (new_clones == NULL)
		{
		  /* Out of memory? */
		  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			  new_capacity * sizeof (XASL_CLONE));
		  assert (false);
		  pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);

		  /* Free the clone. */
		  xcache_clone_decache (thread_p, xclone, xcache_entry);
		  return;
		}
	      xcache_entry->cache_clones = new_clones;
	      xcache_entry->cache_clones_capacity = new_capacity;
	      xcache_entry_add_mem_size (xcache_entry, (INT32) (sizeof (XASL_CLONE) * (new_capacity - old_capacity)));
	    }
	  assert (xcache_entry->cache_clones_capacity > xcache_entry->n_cache_clones);
	  xcache_entry->cache_clones[xcache_entry->n_cache_clones++] = *xclone;
	  pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);

	  xclone->xasl = NULL;
	  xclone->xasl_buf = NULL;
	  return;
	}
      pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);

      /* No more room. */
      xcache_clone_decache (thread_p, xclone, xcache_entry);
      return;
    }

  /* Clones are off (max_plan_cache_clones = 0), so this tree was unpacked for this execution
   * alone and goes away now.  Its compiled expression programs (see expr_compile.h) are
   * allocations of their own -- they do not sit in the unpack buffer -- and the execution's
   * final clear only released their slot values, keeping the programs for a next execution
   * that will never come on this tree.  Release them the way xcache_clone_decache () does for
   * a clone, or every execution leaks one set. */
  XASL_SET_FLAG (xclone->xasl, XASL_DECACHE_CLONE);
  qexec_clear_xasl (thread_p, xclone->xasl, true, false);
  free_xasl_unpack_info (thread_p, xclone->xasl_buf);
  xclone->xasl = NULL;
}

/*
 * xcache_cleanup () - Cleanup xasl cache when soft capacity is exceeded. (and soft limit is exceeded)
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 */
static void
xcache_cleanup (THREAD_ENTRY * thread_p)
{
  assert (xcache_Enabled);

  xcache_hashmap_iterator iter = { thread_p, xcache_Hashmap };
  XASL_CACHE_ENTRY *xcache_entry = NULL;
  XCACHE_CLEANUP_CANDIDATE candidate;
  struct timeval current_time;
  int need_cleanup;
  int candidate_index;
  int count;
  int cleanup_count;
  int cleanup_memory;
  BINARY_HEAP *bh = NULL;
  int save_max_capacity = 0;


  /* We can allow only one cleanup process at a time. There is no point in duplicating this work. Therefore, anyone
   * trying to do the cleanup should first try to set xcache_Cleanup_flag. */
  if (!ATOMIC_CAS_32 (&xcache_Cleanup_flag, 0, 1))
    {
      /* Somebody else does the cleanup. */
      return;
    }

  need_cleanup = xcache_need_cleanup ();
  if (need_cleanup == XCACHE_CLEANUP_NONE)
    {
      /* Already cleaned up. */
      if (!ATOMIC_CAS_32 (&xcache_Cleanup_flag, 1, 0))
	{
	  assert_release (false);
	}
      return;
    }

  xcache_log ("cleanup start: entries = %d \n" XCACHE_LOG_TRAN_TEXT,
	      xcache_Entry_count, XCACHE_LOG_TRAN_ARGS (thread_p));


  if (need_cleanup == XCACHE_CLEANUP_FULL_MEMORY)
    {
      /* The cleanup is a two-step process:
       * 1. Iterate through hash and select candidates for cleanup. The least recently used entries are sorted into a binary
       *    heap.
       *    NOTE: the binary heap does not story references to hash entries; it stores copies from the candidate keys and
       *    last used timer of course to sort the candidates.
       * 2. Remove collected candidates from hash. Entries must be unfix and no flags must be set.
       */

      INT64 memory_deleted = 0;
      /* TODO :: erase soft capacity */
      int cleanup_count = 0;
      cleanup_memory =
	(int) MIN (XCACHE_CLEANUP_RATIO * xcache_Soft_limit + (xcache_get_memory_usage () - xcache_Soft_limit),
		   INT_MAX);

      /* Start cleanup. */
      perfmon_inc_stat (thread_p, PSTAT_PC_NUM_FULL);


      /* Collect candidates for cleanup. */
      while ((xcache_entry = iter.iterate ()) != NULL && memory_deleted < cleanup_memory)
	{
	  memory_deleted += xcache_entry->mem_size + xcache_entry_get_clonesize (xcache_entry);
	  cleanup_count++;
	}
      /* the first loop may stop early with the iterator transaction open */
      iter.restart ();

      /* Check if there are enough candidates to cleanup. */
      if (cleanup_count <= 0)
	{
	  /* Not enough to cleanup */
	  if (!ATOMIC_CAS_32 (&xcache_Cleanup_flag, 1, 0))
	    {
	      assert_release (false);
	    }
	  return;
	}
      /* Can we use preallocated binary heap? */
      if (cleanup_count <= xcache_Cleanup_bh->max_capacity)
	{
	  bh = xcache_Cleanup_bh;
	  /* Hack binary heap max capacity to the desired cleanup count. */
	  save_max_capacity = bh->max_capacity;
	  bh->max_capacity = cleanup_count;
	}
      else
	{
	  /* We need a larger binary heap. */
	  HL_HEAPID save_heapid = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_XCACHE_META));
	  bh =
	    bh_create (thread_p, cleanup_count, sizeof (XCACHE_CLEANUP_CANDIDATE), xcache_compare_cleanup_candidates,
		       NULL);
	  (void) db_change_private_heap (thread_p, save_heapid);
	  if (bh == NULL)
	    {
	      /* Not really expected */
	      assert (false);
	      if (!ATOMIC_CAS_32 (&xcache_Cleanup_flag, 1, 0))
		{
		  assert_release (false);
		}
	      return;
	    }
	}
      assert (bh->element_count == 0);
      bh->element_count = 0;

      /* Collect candidates for cleanup. */
      while ((xcache_entry = iter.iterate ()) != NULL)
	{
	  candidate.xid = xcache_entry->xasl_id;
	  candidate.time_last_used = xcache_entry->time_last_used;
	  if (candidate.xid.cache_flag > 0 || (candidate.xid.cache_flag & XCACHE_ENTRY_FLAGS_MASK))
	    {
	      /* Either marked for delete or recompile, or already recompiled. Not a valid candidate. */
	      continue;
	    }

	  (void) bh_try_insert (bh, &candidate, NULL);
	}
      count = bh->element_count;
    }
  else
    {
      /* Collect candidates for cleanup. */
      count = 0;
      gettimeofday (&current_time, NULL);

      while ((xcache_entry = iter.iterate ()) != NULL && count < xcache_Soft_capacity)
	{
	  candidate.xid = xcache_entry->xasl_id;
	  candidate.time_last_used = xcache_entry->time_last_used;
	  if (candidate.xid.cache_flag > 0
	      || (candidate.xid.cache_flag & XCACHE_ENTRY_FLAGS_MASK)
	      || TIME_DIFF_SEC (current_time, candidate.time_last_used) <= xcache_Time_threshold)
	    {
	      continue;
	    }
	  xcache_Cleanup_array[count] = candidate;
	  count++;
	}
      if (xcache_entry != NULL)
	{
	  /* stopped at capacity before the iterator finished, so its lock-free transaction is still open */
	  xcache_Hashmap.end_tran (thread_p);
	}
    }

  xcache_log ("cleanup collected entries = %d \n" XCACHE_LOG_TRAN_TEXT, count, XCACHE_LOG_TRAN_ARGS (thread_p));

  /* Remove candidates from cache. */
  for (candidate_index = 0; candidate_index < count; candidate_index++)
    {
      if (need_cleanup == XCACHE_CLEANUP_FULL_MEMORY)	/* binary heap for candidates */
	{
	  /* Get candidate at candidate_index. */
	  bh_element_at (bh, candidate_index, &candidate);
	}
      else
	{
	  candidate = xcache_Cleanup_array[candidate_index];
	}
      /* Set intention to cleanup the entry. */
      candidate.xid.cache_flag = XCACHE_ENTRY_CLEANUP;

      /* The candidate may have been deleted since it was collected, and another entry may have its key now. Take the
       * entry the key finds: the lookup marks it as deleted by us if nobody uses it. */
      xcache_entry = xcache_Hashmap.find (thread_p, candidate.xid);
      if (xcache_entry != NULL)
	{
	  xcache_Hashmap.end_tran (thread_p);

	  xcache_stat_entry_deleted (thread_p, true);
	  xcache_entry_sub_mem_size (xcache_entry);
	  (void) pthread_mutex_lock (&xcache_entry->cache_clones_mutex);
	  while (xcache_entry->n_cache_clones > 0)
	    {
	      xcache_clone_decache (thread_p, &xcache_entry->cache_clones[--xcache_entry->n_cache_clones],
				    xcache_entry);
	    }
	  (void) pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
	  xcache_free_deleted_stream (xcache_entry);

	  /* need to clear list-cache first */
	  if (xcache_entry->list_ht_no >= 0)
	    {
	      (void) qfile_clear_list_cache (thread_p, xcache_entry, true);
	    }
	  if (!xcache_Hashmap.erase (thread_p, xcache_entry->xasl_id))
	    {
	      /* Failure is not expected. */
	      assert (false);
	    }
	  xcache_log ("cleanup: candidate was removed from hash"
		      XCACHE_LOG_XASL_ID_TEXT ("xasl id") XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_XASL_ID_ARGS (&candidate.xid), XCACHE_LOG_TRAN_ARGS (thread_p));
	}
      else
	{
	  xcache_log ("cleanup: candidate was not removed from hash"
		      XCACHE_LOG_XASL_ID_TEXT ("xasl id") XCACHE_LOG_TRAN_TEXT,
		      XCACHE_LOG_XASL_ID_ARGS (&candidate.xid), XCACHE_LOG_TRAN_ARGS (thread_p));
	}
    }
  if (need_cleanup == XCACHE_CLEANUP_FULL_MEMORY)
    {
      /* Reset binary heap. */
      bh->element_count = 0;

      if (bh != xcache_Cleanup_bh)
	{
	  /* Destroy bh */
	  HL_HEAPID save_heapid = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_XCACHE_META));
	  bh_destroy (thread_p, bh);
	  (void) db_change_private_heap (thread_p, save_heapid);
	}
      else
	{
	  /* Reset binary heap max capacity. */
	  xcache_Cleanup_bh->max_capacity = save_max_capacity;
	}
    }

  xcache_Hashmap.reclaim (thread_p);

  xcache_log ("cleanup finished: entries = %d, memory = %d \n"
	      XCACHE_LOG_TRAN_TEXT, xcache_Entry_count, xcache_Memory_usage_cache, XCACHE_LOG_TRAN_ARGS (thread_p));

  XCACHE_STAT_INC (thread_p, cleanups);

  gettimeofday (&xcache_Last_cleaned_time, NULL);
  if (!ATOMIC_CAS_32 (&xcache_Cleanup_flag, 1, 0))
    {
      assert_release (false);
    }
}

/*
 * xcache_compare_cleanup_candidates () - Compare cleanup candidates by their time_last_used. Oldest candidates are
 *					  considered "greater".
 *
 * return	   : BH_CMP_RESULT:
 *		     BH_GT if left is older.
 *		     BH_LT if right is older.
 *		     BH_EQ if left and right are equal.
 * left (in)	   : Left XCACHE cleanup candidate.
 * right (in)	   : Right XCACHE cleanup candidate.
 * ignore_arg (in) : Ignored.
 */
static BH_CMP_RESULT
xcache_compare_cleanup_candidates (const void *left, const void *right, BH_CMP_ARG ignore_arg)
{
  struct timeval left_timeval = ((XCACHE_CLEANUP_CANDIDATE *) left)->time_last_used;
  struct timeval right_timeval = ((XCACHE_CLEANUP_CANDIDATE *) right)->time_last_used;

  /* Lesser means placed in binary heap. So return BH_LT for older timeval. */
  if (left_timeval.tv_sec < right_timeval.tv_sec)
    {
      return BH_LT;
    }
  else if (left_timeval.tv_sec == right_timeval.tv_sec)
    {
      return BH_EQ;
    }
  else
    {
      return BH_GT;
    }
}

/*
 * xcache_get_class_size () - Get the size of a class from its statistics.
 *
 * return	  : Error code.
 * thread_p (in)  : Thread entry.
 * class_oid (in) : Class OID.
 * npages (out)	  : Heap pages, 1 at least, as clients get it; XASL_CLASS_NO_TCARD if the class has no heap.
 * nrows (out)	  : Rows.
 */
static int
xcache_get_class_size (THREAD_ENTRY * thread_p, OID * class_oid, int *npages, INT64 * nrows)
{
  CLS_INFO *cls_info_p = catalog_get_class_info (thread_p, class_oid, NULL);

  if (cls_info_p == NULL)
    {
      int error_code;

      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  if (HFID_IS_NULL (&cls_info_p->ci_hfid))
    {
      *npages = XASL_CLASS_NO_TCARD;
      *nrows = 0;
    }
  else
    {
      *npages = MAX (cls_info_p->ci_tot_pages, 1);
      *nrows = cls_info_p->ci_tot_objects;
    }
  catalog_free_class_info_and_init (cls_info_p);
  return NO_ERROR;
}

/*
 * xcache_is_size_changed () - Has a size changed so much that the plans made for it are to be made again.
 */
static bool
xcache_is_size_changed (INT64 compiled, INT64 current, int min_change)
{
  INT64 change = (current > compiled) ? current - compiled : compiled - current;

  return (double) change > min_change + XCACHE_RT_CHANGE_RATIO * (double) compiled;
}

/*
 * xcache_check_recompilation_threshold () - Check if one of the related classes suffered big changes and if we should
 *					     try to recompile the query.
 *
 * return		  : Error code: only an interrupt or the abort of a deadlock victim, which end the statement.
 * thread_p (in)	  : Thread entry.
 * xcache_entry (in)	  : XASL cache entry.
 * recompile_needed (out) : True to recompile query, false otherwise.
 *
 * The sizes are those of the statistics, so a change counts once UPDATE STATISTICS has seen it: a plan compiled before
 * that would be made from the same statistics again.
 */
static int
xcache_check_recompilation_threshold (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry, bool * recompile_needed)
{
  INT64 save_secs = xcache_entry->time_last_rt_check;
  struct timeval crt_time;
  int relobj;

  *recompile_needed = false;

  (void) gettimeofday (&crt_time, NULL);
  if ((INT64) crt_time.tv_sec - xcache_entry->time_last_rt_check < XCACHE_RT_TIMEDIFF_IN_SEC)
    {
      /* Too soon. */
      return NO_ERROR;
    }
  if (!ATOMIC_CAS_64 (&xcache_entry->time_last_rt_check, save_secs, (INT64) crt_time.tv_sec))
    {
      /* Somebody else started the check. */
      return NO_ERROR;
    }

  if ((xcache_entry->xasl_id.cache_flag & XCACHE_ENTRY_RECOMPILED_REQUESTED) != 0)
    {
      xcache_log ("Unexpected flag found (recompile requested). Maybe the client preparing the XASL crashed !?: \n"
		  XCACHE_LOG_ENTRY_TEXT ("entry") XCACHE_LOG_TRAN_TEXT,
		  XCACHE_LOG_ENTRY_ARGS (xcache_entry), XCACHE_LOG_TRAN_ARGS (thread_p));

      xcache_entry_set_request_recompile_flag (thread_p, xcache_entry, false);
    }

  for (relobj = 0; relobj < xcache_entry->n_related_objects; relobj++)
    {
      XCACHE_RELATED_OBJECT *object = &xcache_entry->related_objects[relobj];
      int npages;
      INT64 nrows;

      if (object->tcard < 0)
	{
	  assert (object->tcard == XASL_CLASS_NO_TCARD || object->tcard == XASL_SERIAL_OID_TCARD);
	  continue;
	}

      int error_code = xcache_get_class_size (thread_p, &object->oid, &npages, &nrows);
      if (error_code != NO_ERROR)
	{
	  /* Is this acceptable for another error? */
	  return (error_code == ER_INTERRUPTED || error_code == ER_LK_UNILATERALLY_ABORTED) ? error_code : NO_ERROR;
	}
      if (npages < 0)
	{
	  /* Is this expected?? */
	  continue;
	}

      if (xcache_is_size_changed (object->tcard, npages, XCACHE_RT_MIN_PAGES)
	  || xcache_is_size_changed (object->nrows, nrows, XCACHE_RT_MIN_ROWS))
	{
	  /* A query that has plan variants starts over, or they would stay as the old statistics made them. Any other
	   * is recompiled in place: mark the entry as request recompile, the client will request a prepare. Whoever
	   * holds its XASL_ID goes on with the new plan. */
	  *recompile_needed = (xcache_remove_query (thread_p, xcache_entry)
			       || xcache_entry_set_request_recompile_flag (thread_p, xcache_entry, true));
	  return NO_ERROR;
	}
    }
  return NO_ERROR;
}

/*
 * xcache_get_entry_count () - Returns the number of xasl cache entries
 *
 * return : the number of xasl cache entries
 */
int
xcache_get_entry_count (void)
{
  return xcache_Global.entry_count;
}

/*
 * xcache_uses_clones () - Check whether XASL clones are used
 *
 * return : True, if XASL clones are used, false otherwise
 */
bool
xcache_uses_clones (void)
{
  return xcache_Max_clones > 0;
}

/*
 * xcache_bind_variant () - find or reserve the plan variant of a query that suits a fingerprint
 *   nothing in the client's directory suited, or register the plan a reserved variant compiled
 *   to (see bind_variant.h)
 * return	: error code
 * thread_p (in): thread entry
 * req (in)	: the request; req->sha1 and req->time_stored name the query's base entry
 * reply (out)	: the outcome, how far the query has learned, and the whole directory
 *
 * A base entry of another generation (dropped and inserted again) is not the one the client's
 * variants belong to: NOT_FOUND, and the client starts over. A recompiled base entry keeps the
 * generation and the directory (xcache_insert).
 */
int
xcache_bind_variant (THREAD_ENTRY * thread_p, const BIND_VARIANT_REQUEST * req, BIND_VARIANT_REPLY * reply)
{
  XASL_CACHE_ENTRY *xcache_entry = NULL;
  struct xcache_bind_dir *dir;
  int error_code = NO_ERROR;
  int limit, pending, i, attempt;
  time_t now;

  assert (req != NULL && reply != NULL);

  reply->result = BIND_VARIANT_NOT_FOUND;
  reply->variant = -1;
  reply->state = BIND_VARIANT_STATE_WATCH;
  reply->compiles = 0;
  reply->plans = 0;
  reply->n_records = 0;

  if (!xcache_Enabled)
    {
      return NO_ERROR;
    }

  limit = req->limit;
  if (limit > BIND_VARIANT_MAX_COMPILES)
    {
      limit = BIND_VARIANT_MAX_COMPILES;
    }
  if (limit < 1)
    {
      limit = 1;
    }

  for (attempt = 0;; attempt++)
    {
      error_code = xcache_find_sha1 (thread_p, &req->sha1, XASL_CACHE_SEARCH_GENERIC, &xcache_entry, NULL);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error_code;
	}
      if (xcache_entry == NULL)
	{
	  return NO_ERROR;
	}
      if (!CACHE_TIME_EQ (&xcache_entry->xasl_id.time_stored, &req->time_stored))
	{
	  xcache_unfix (thread_p, xcache_entry);
	  return NO_ERROR;
	}

      pthread_mutex_lock (&xcache_entry->cache_clones_mutex);
      if (!xcache_entry->bind_dir_pending
	  && !(xcache_entry->xasl_id.cache_flag & (XCACHE_ENTRY_TO_BE_RECOMPILED | XCACHE_ENTRY_WAS_RECOMPILED)))
	{
	  break;
	}
      /* the entry is being recompiled: the directory is on its way from the old entry to the new
       * one, which keeps the generation. Starting one here would hand out the numbers of variants
       * clients already run; ask again once the new entry has it. */
      pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
      xcache_unfix (thread_p, xcache_entry);
      xcache_entry = NULL;
      if (attempt >= XCACHE_BIND_VARIANT_HANDOVER_TRIES)
	{
	  return NO_ERROR;
	}
#if defined (SERVER_MODE)
      thread_sleep (1);
#endif /* SERVER_MODE */
    }

  dir = xcache_entry->bind_dir;
  if (dir == NULL)
    {
      dir = (struct xcache_bind_dir *) shmem_alloc_unlimited (SHMEM_ID_XCACHE_META, sizeof (struct xcache_bind_dir));
      if (dir == NULL)
	{
	  pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
	  xcache_unfix (thread_p, xcache_entry);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (struct xcache_bind_dir));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      memset (dir, 0, sizeof (struct xcache_bind_dir));
      /* the limit is the query's, not the session's: a session with another value of the
       * parameter would otherwise end the learning early for itself, or carry it past the
       * point where the others stopped */
      dir->limit = limit;
      xcache_entry->bind_dir = dir;
    }
  limit = dir->limit;

  now = time (NULL);
  pending = 0;
  for (i = 0; i < dir->next_variant; i++)
    {
      if (!dir->resolved[i] && now - dir->reserved_at[i] >= BIND_VARIANT_RESERVE_TIMEOUT)
	{
	  /* the client the compile was handed to never came back (it died, or lost the
	   * connection): the variant is given up, or the query would wait for it while its base
	   * entry lives. A REGISTER that still arrives is taken as usual. */
	  dir->resolved[i] = true;
	}
      if (!dir->resolved[i])
	{
	  pending++;
	}
    }

  if (req->op == BIND_VARIANT_OP_CHECK)
    {
      double dist = DBL_MAX;
      int nearest;

      dir->checks++;
      nearest = bind_variant_nearest (dir->records, dir->n_records, &req->fp, req->floor, &dist);
      if (nearest >= 0 && dist < req->band)
	{
	  /* another client added the variant these values call for */
	  reply->result = BIND_VARIANT_MATCH;
	  reply->variant = dir->records[nearest].variant;
	}
      else if (dir->plans + pending < limit && dir->next_variant < BIND_VARIANT_MAX_COMPILES)
	{
	  /* still learning: compile. Compiles still in flight count as plans, so concurrent
	   * clients cannot overshoot the limit together. */
	  reply->result = BIND_VARIANT_COMPILE;
	  reply->variant = dir->next_variant++;
	  dir->reserved_at[reply->variant] = now;
	  pending++;
	}
      else
	{
	  reply->result = BIND_VARIANT_FROZEN;
	}
    }
  else if (req->op == BIND_VARIANT_OP_ABANDON && req->variant >= 0 && req->variant < dir->next_variant)
    {
      /* the compile failed on the client: the variant never becomes a plan */
      dir->resolved[req->variant] = true;
      reply->result = BIND_VARIANT_NOT_FOUND;
    }
  else if (req->op == BIND_VARIANT_OP_REGISTER && req->variant >= 0 && req->variant < dir->next_variant)
    {
      int same = -1;

      dir->resolved[req->variant] = true;

      for (i = 0; i < dir->next_variant; i++)
	{
	  if (dir->registered[i] && dir->plan_sig[i] == req->plan_sig)
	    {
	      same = i;
	      break;
	    }
	}
      if (same >= 0)
	{
	  /* the compile found a plan the query already has: no new variant, only another
	   * fingerprint that reaches it */
	  reply->result = BIND_VARIANT_SAME_PLAN;
	  reply->variant = same;
	}
      else
	{
	  dir->registered[req->variant] = true;
	  dir->plan_sig[req->variant] = req->plan_sig;
	  dir->plans++;
	  reply->result = BIND_VARIANT_NEW;
	  reply->variant = req->variant;
	}
      if (dir->n_records < BIND_VARIANT_MAX_COMPILES)
	{
	  dir->records[dir->n_records].variant = reply->variant;
	  dir->records[dir->n_records].fp = req->fp;
	  dir->n_records++;
	}
    }

  reply->compiles = dir->next_variant;
  reply->plans = dir->plans;
  reply->pending = 0;
  for (i = 0; i < dir->next_variant; i++)
    {
      if (!dir->resolved[i])
	{
	  reply->pending++;
	}
    }
  if ((dir->plans >= limit || dir->next_variant >= BIND_VARIANT_MAX_COMPILES) && reply->pending == 0)
    {
      /* done learning -- final only once every reserved variant came back: a client that
       * settled while the last compile was in flight would never see that plan */
      reply->state = (dir->plans <= 1) ? BIND_VARIANT_STATE_DONE : BIND_VARIANT_STATE_SELECT;
    }
  reply->n_records = dir->n_records;
  for (i = 0; i < dir->n_records; i++)
    {
      reply->records[i] = dir->records[i];
    }

  pthread_mutex_unlock (&xcache_entry->cache_clones_mutex);
  xcache_unfix (thread_p, xcache_entry);

  return NO_ERROR;
}
