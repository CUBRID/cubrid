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
 * list_file.c - Query List File Manager
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <search.h>
#include <stddef.h>
#include <assert.h>

#include "list_file.h"
#include "qfile_tuple_layout.h"

#include "binaryheap.h"
#include "evict_oldest_heap.hpp"
#include "db_value_printer.hpp"
#include "db_json.hpp"
#include "dbtype.h"
#include "error_manager.h"
#include "memory_private_allocator.hpp"
#include "file_manager.h"
#include "log_append.hpp"
#include "object_primitive.h"
#include "object_representation.h"
#include "perf_monitor.h"
#include "query_evaluator.h"
#include "query_manager.h"
#include "query_opfunc.h"
#include "stream_to_xasl.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"	// for thread_sleep
#include "xasl.h"
#include "xasl_cache.h"
#include "language_support.h"
#include "numeric_opfunc.h"
#include "system_parameter.h"
#if defined (SERVER_MODE)
#include "bit.h"
#endif /* SERVER_MODE */
#include "lz4.h"

#include <algorithm>

#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined(__GNUC__)
#define QFILE_NOINLINE __attribute__ ((noinline))
#else
#define QFILE_NOINLINE
#endif

#if defined(CS_MODE)
#error Belongs to not client module
#endif

/* TODO */
#if !defined (SERVER_MODE)
#define pthread_mutex_init(a, b)
#define pthread_mutex_destroy(a)
#define pthread_mutex_lock(a)	0
#define pthread_mutex_unlock(a)
static int rv;

#define thread_sleep(a)
#endif /* not SERVER_MODE */

#define QFILE_CHECK_LIST_FILE_IS_CLOSED(list_id) \
  assert (list_id != NULL &&(!VPID_ISNULL(&list_id->last_vpid) ? (list_id->last_pgptr != NULL) : true))

#define QFILE_DEFAULT_PAGES 4

#if defined (SERVER_MODE)
#define LS_PUT_NEXT_VPID(ptr) \
  do \
    { \
      OR_PUT_INT ((ptr) + QFILE_NEXT_PAGE_ID_OFFSET, NULL_PAGEID_IN_PROGRESS); \
      OR_PUT_SHORT ((ptr) + QFILE_NEXT_VOL_ID_OFFSET, NULL_VOLID); \
    } \
  while (0)
#else
#define LS_PUT_NEXT_VPID(ptr) \
  do \
    { \
       OR_PUT_INT ((ptr) + QFILE_NEXT_PAGE_ID_OFFSET, NULL_PAGEID); \
       OR_PUT_SHORT ((ptr) + QFILE_NEXT_VOL_ID_OFFSET, NULL_VOLID); \
    } \
  while (0)
#endif

typedef struct qfile_cleanup_candidate QFILE_CACHE_CLEANUP_CANDIDATE;
struct qfile_cleanup_candidate
{
  QFILE_LIST_CACHE_ENTRY *qcache;
  double weight;
};

typedef SCAN_CODE (*ADVANCE_FUCTION) (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID *, QFILE_TUPLE_RECORD *,
				      QFILE_LIST_SCAN_ID *, QFILE_TUPLE_RECORD *, QFILE_TUPLE_VALUE_TYPE_LIST *);

/* query result(list file) cache related things */
typedef struct qfile_list_cache QFILE_LIST_CACHE;
struct qfile_list_cache
{
  MHT_TABLE **list_hts;		/* array of memory hash tables for list cache; pool for list_ht of XASL_CACHE_ENTRY */
  int *free_ht_list;		/* array of freed hash tables */
  int next_ht_no;		/* the next freed hash table number */
  unsigned int n_hts;		/* number of elements of list_hts */
  int n_entries;		/* total number of cache entries */
  int n_pages;			/* total number of pages used by the cache */
  unsigned int lookup_counter;	/* counter of cache lookup */
  unsigned int hit_counter;	/* counter of cache hit */
  unsigned int miss_counter;	/* counter of cache miss */
  unsigned int full_counter;	/* counter of cache full & replacement */
};

typedef struct qfile_list_cache_candidate QFILE_LIST_CACHE_CANDIDATE;
struct qfile_list_cache_candidate
{
  int total_num;		/* total number of cache entries */
  int num_candidates;		/* number of candidates */
  int num_victims;		/* number of victims */
  int selcnt;
  QFILE_LIST_CACHE_ENTRY **time_candidates;	/* candidates who are old aged */
  QFILE_LIST_CACHE_ENTRY **ref_candidates;	/* candidates who are recently used */
  QFILE_LIST_CACHE_ENTRY **victims;	/* victims; cache entries to be deleted */
  int c_idx;
  int v_idx;
  bool include_in_use;
};

/* list cache entry pooling */
#define FIXED_SIZE_OF_POOLED_LIST_CACHE_ENTRY   4096
#define ADDITION_FOR_POOLED_LIST_CACHE_ENTRY    offsetof(QFILE_POOLED_LIST_CACHE_ENTRY, s.entry)

#define POOLED_LIST_CACHE_ENTRY_FROM_LIST_CACHE_ENTRY(p) \
  ((QFILE_POOLED_LIST_CACHE_ENTRY *) ((char*) p - ADDITION_FOR_POOLED_LIST_CACHE_ENTRY))

typedef union qfile_pooled_list_cache_entry QFILE_POOLED_LIST_CACHE_ENTRY;
union qfile_pooled_list_cache_entry
{
  struct
  {
    int next;			/* next entry in the free list */
    QFILE_LIST_CACHE_ENTRY entry;	/* list cache entry data */
  } s;
  char dummy[FIXED_SIZE_OF_POOLED_LIST_CACHE_ENTRY];
  /*
   * 4K size including list cache entry itself
   * and reserved spaces for list_cache_ent.param_values
   */
};

static const int RESERVED_SIZE_FOR_LIST_CACHE_ENTRY =
  (FIXED_SIZE_OF_POOLED_LIST_CACHE_ENTRY - ADDITION_FOR_POOLED_LIST_CACHE_ENTRY);

typedef struct qfile_list_cache_entry_pool QFILE_LIST_CACHE_ENTRY_POOL;
struct qfile_list_cache_entry_pool
{
  QFILE_POOLED_LIST_CACHE_ENTRY *pool;	/* pre-allocated array */
  int n_entries;		/* number of entries in the pool */
  int free_list;		/* the head(first entry) of the free list */
};

/*
 * query result(list file) cache related things
 */

/* list cache and related information */
static QFILE_LIST_CACHE qfile_List_cache = { NULL, NULL, 0, 0, 0, 0, 0, 0, 0, 0 };

#if defined (SERVER_MODE)
/* the highest MVCCID of the committing transactions that changed a class, by a hash of the class OID: a result that a
 * snapshot that may miss one of those commits made (or that such a snapshot would read) must not be shared through
 * the cache. Only the highest MVCCID is kept, and commits do not come in MVCCID order, so the check compares it with
 * the lowest active MVCCID of the snapshot (see qfile_is_list_cache_older_than_change ()). Classes that share a slot
 * share the highest MVCCID, which only makes the check stricter. It is kept under CSECT_QPROC_LIST_CACHE, also when
 * the cache has no entries, and never cleared: once every snapshot starts above an MVCCID the check passes. */
#define QFILE_LIST_CACHE_CHANGE_SLOTS 1024
#define QFILE_LIST_CACHE_CHANGE_SLOT(oidp) (OID_PSEUDO_KEY (oidp) % QFILE_LIST_CACHE_CHANGE_SLOTS)
static MVCCID qfile_List_cache_last_change[QFILE_LIST_CACHE_CHANGE_SLOTS];
#endif /* SERVER_MODE */

/* information of candidates to be removed from XASL cache */
static QFILE_LIST_CACHE_CANDIDATE qfile_List_cache_candidate = { 0, 0, 0, 0, NULL, NULL, NULL, 0, 0, false };

/* list cache entry pool */
static QFILE_LIST_CACHE_ENTRY_POOL qfile_List_cache_entry_pool = { NULL, 0, 0 };

/* sort list freelist */
static LF_FREELIST qfile_sort_list_Freelist;

static void *qfile_alloc_sort_list (void);
static int qfile_dealloc_sort_list (void *sort_list);

static LF_ENTRY_DESCRIPTOR qfile_sort_list_entry_desc = {
  offsetof (SORT_LIST, local_next),
  offsetof (SORT_LIST, next),
  offsetof (SORT_LIST, del_id),
  0,				/* does not have a key, not used in a hash table */
  0,				/* does not have a mutex */
  LF_EM_NOT_USING_MUTEX,
  LF_ENTRY_DESCRIPTOR_MAX_ALLOC,
  qfile_alloc_sort_list,
  qfile_dealloc_sort_list,
  NULL,
  NULL,
  NULL, NULL, NULL,		/* no key */
  NULL				/* no inserts */
};

/*
 * Query File Manager Constants/Global Variables
 */
int qfile_Is_list_cache_disabled;

static int qfile_Max_tuple_page_size;

static int qfile_get_sort_list_size (SORT_LIST * sort_list);
static int qfile_compare_tuple_values (const char *body1, int length1, const char *body2, int length2,
				       TP_DOMAIN * domain, int *cmp);
static void qfile_initialize_page_header (PAGE_PTR page_p);
static void qfile_set_dirty_page_and_skip_logging (THREAD_ENTRY * thread_p, PAGE_PTR page_p, VFID * vfid_p,
						   int free_page);
static bool qfile_is_first_tuple (QFILE_LIST_ID * list_id_p);
static bool qfile_is_last_page_full (QFILE_LIST_ID * list_id_p, int tuple_length, const bool is_ovf_page);
static void qfile_set_dirty_page (THREAD_ENTRY * thread_p, PAGE_PTR page_p, int free_page, QMGR_TEMP_FILE * vfid_p);
static PAGE_PTR qfile_allocate_new_page (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, PAGE_PTR page_p,
					 bool is_ovf_page);
static PAGE_PTR qfile_allocate_new_ovf_page (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, PAGE_PTR page_p,
					     PAGE_PTR prev_page_p, int tuple_length, int offset,
					     int *tuple_page_size_p);
static int qfile_allocate_new_page_if_need (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, PAGE_PTR * page_p,
					    int tuple_length, bool is_ovf_page);
static void qfile_add_tuple_to_list_id (QFILE_LIST_ID * list_id_p, PAGE_PTR page_p, int tuple_length,
					int written_tuple_length);

static int qfile_compare_tuple_helper (QFILE_TUPLE_RECORD * lhs, QFILE_TUPLE_RECORD * rhs,
				       QFILE_TUPLE_VALUE_TYPE_LIST * types, int *cmp);
static SCAN_CODE qfile_advance_single (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * next_scan,
				       QFILE_TUPLE_RECORD * next_tpl, QFILE_LIST_SCAN_ID * last_scan,
				       QFILE_TUPLE_RECORD * last_tpl, QFILE_TUPLE_VALUE_TYPE_LIST * types);
static SCAN_CODE qfile_advance_group (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * next_scan,
				      QFILE_TUPLE_RECORD * next_tpl, QFILE_LIST_SCAN_ID * last_scan,
				      QFILE_TUPLE_RECORD * last_tpl, QFILE_TUPLE_VALUE_TYPE_LIST * types);
static int qfile_add_one_tuple (THREAD_ENTRY * thread_p, QFILE_LIST_ID * dst, QFILE_TUPLE lhs, QFILE_TUPLE rhs);
static int qfile_add_two_tuple (THREAD_ENTRY * thread_p, QFILE_LIST_ID * dst, QFILE_TUPLE lhs, QFILE_TUPLE rhs);
static int qfile_advance (THREAD_ENTRY * thread_p, ADVANCE_FUCTION advance_func, QFILE_TUPLE_RECORD * side_p,
			  QFILE_TUPLE_RECORD * last_side_p, QFILE_LIST_SCAN_ID * scan_p,
			  QFILE_LIST_SCAN_ID * last_scan_p, QFILE_LIST_ID * side_file_p, int *have_side_p);
static int qfile_copy_tuple (THREAD_ENTRY * thread_p, QFILE_LIST_ID * to_list_id_p, QFILE_LIST_ID * from_list_id_p);
static void qfile_close_and_free_list_file (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id);

static QFILE_LIST_ID *qfile_union_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1, QFILE_LIST_ID * list_id2,
					int flag, bool takeover);

static SORT_STATUS qfile_get_next_sort_item (THREAD_ENTRY * thread_p, RECDES * recdes, void *arg);
static int qfile_put_next_sort_item (THREAD_ENTRY * thread_p, const RECDES * recdes, void *arg);

/*
 * A_sort_key body slot (SORT_REC private convention, independent of the list tuple format):
 * [len 4B][pad 4B][data ...], data 8-byte aligned because sort_f (data_cmpdisk) may dereference 8-byte values;
 * SORT_REC.s.offset[] points at data (0 = NULL). len is the stored body length qfile_slot_get_column_data () reported.
 */
#define QFILE_SORT_REC_A_HDR            MAX_ALIGNMENT
#define QFILE_SORT_REC_A_LEN(rec, off)  OR_GET_INT ((char *) (rec) + (off) - QFILE_SORT_REC_A_HDR)
#define QFILE_SORT_REC_A_SLOT(len)      (QFILE_SORT_REC_A_HDR + DB_ALIGN ((len), MAX_ALIGNMENT))

/*
 * A P_sort_key may carry its original tuple (SORT_REC_HAS_TUPLE) only when its columns that are no sort key take at
 * most this many bytes. The copy saves a page fix of the input list per sorted tuple; at about 400 bytes the larger
 * sort runs eat all of that even when the sorted tuples are scattered over the input pages (measured: 220 bytes
 * 15-30% faster, 420 bytes no gain).
 */
#define QFILE_SORT_REC_CARRY_MAX_SIZE   256	/* carried columns: their mini tuple length, in bytes */

/*
 * Carrying pays only when the sorted tuples are scattered over the input pages; an input already near the sort order
 * is read back page by page after the sort, and carrying would only grow the sort runs. The first input tuples are
 * sorted as usual (by position) while every QFILE_SORT_CARRY_STRIDE-th of their records is copied to a sample. The
 * sample sorted by the sort comparator gives, from the input distance of neighbours, the share of sorted tuples
 * that move to another input page. A move costs a page fix, as much as about QFILE_SORT_CARRY_BYTES_PER_MOVE more
 * bytes of sort records (measured on analytic sorts, whose runs cost the most per byte), so the remaining tuples are
 * carried when that share times QFILE_SORT_CARRY_BYTES_PER_MOVE reaches the average length of the sampled tuples'
 * carried columns (the bytes carrying adds to each record).
 */
#define QFILE_SORT_CARRY_STRIDE         8
#define QFILE_SORT_CARRY_SAMPLES        1024
#define QFILE_SORT_CARRY_MIN_SAMPLES    64
#define QFILE_SORT_CARRY_MAX_TUPLES     (4 * QFILE_SORT_CARRY_STRIDE * QFILE_SORT_CARRY_SAMPLES)
#define QFILE_SORT_CARRY_AREA_SIZE      (64 * 1024)
#define QFILE_SORT_CARRY_BYTES_PER_MOVE 768

struct qfile_sort_carry_sample
{
  int n_samples;
  int n_tuples;			/* input tuples seen */
  int n_pages;			/* input pages seen */
  INT64 carry_bytes;		/* total length of the sampled tuples' carried columns */
  VPID last_vpid;
  int area_used;
  SORT_REC *rec[QFILE_SORT_CARRY_SAMPLES];	/* copies of the sampled P_sort_key records, in area */
  int pos[QFILE_SORT_CARRY_SAMPLES];	/* input position of each */
  double area[QFILE_SORT_CARRY_AREA_SIZE / sizeof (double)];
};
typedef struct qfile_sort_carry_sample QFILE_SORT_CARRY_SAMPLE;

/* column source staging for the sort paths: stack for the usual key counts, heap only beyond (cold) */
#define QFILE_COL_SRC_STACK 64
#define QFILE_COL_SRC_ACQUIRE(stack_buf, n) \
  ((n) <= QFILE_COL_SRC_STACK ? (stack_buf) \
   : (QFILE_TUPLE_COL_SRC *) db_private_alloc (NULL, (n) * sizeof (QFILE_TUPLE_COL_SRC)))
#define QFILE_COL_SRC_RELEASE(src, stack_buf) \
  do { if ((src) != (stack_buf)) { db_private_free (NULL, (src)); } } while (0)
static SORT_INFO *qfile_initialize_sort_info (SORT_INFO * info, QFILE_LIST_ID * listid, SORT_LIST * sort_list);
static void qfile_clear_sort_info (SORT_INFO * info);
static int qfile_copy_list_pages (THREAD_ENTRY * thread_p, VPID * old_first_vpidp, QMGR_TEMP_FILE * old_tfile_vfidp,
				  VPID * new_first_vpidp, VPID * new_last_vpidp, QMGR_TEMP_FILE * new_tfile_vfidp);
static int qfile_get_tuple_from_current_list (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p,
					      QFILE_TUPLE_RECORD * tuple_record_p);

static SCAN_CODE qfile_scan_next (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * s_id);
static SCAN_CODE qfile_scan_prev (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * s_id);
static SCAN_CODE qfile_retrieve_tuple (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p,
				       QFILE_TUPLE_RECORD * tuple_record_p, int peek);
static SCAN_CODE qfile_scan_list (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p,
				  SCAN_CODE (*scan_func) (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID *),
				  QFILE_TUPLE_RECORD * tuple_record_p, int peek);

#if defined(SERVER_MODE)
static int qfile_compare_tran_id (const void *t1, const void *t2);
#if defined (SERVER_MODE)
static bool qfile_is_list_cache_older_than_change (THREAD_ENTRY * thread_p, const XASL_CACHE_ENTRY * xasl,
						   bool no_snapshot_is_older);
#endif /* SERVER_MODE */
#endif /* SERVER_MODE */
static unsigned int qfile_hash_db_value_array (const void *key, unsigned int htsize);
static int qfile_compare_equal_db_value_array (const void *key1, const void *key2);

/* for list cache */
static int qfile_assign_list_cache (void);
static QFILE_LIST_CACHE_ENTRY *qfile_allocate_list_cache_entry (int req_size);
static int qfile_free_list_cache_entry (THREAD_ENTRY * thread_p, void *data, void *args);
static int qfile_print_list_cache_entry (THREAD_ENTRY * thread_p, FILE * fp, const void *key, void *data, void *args);
static void qfile_add_uncommitted_list_cache_entry (int tran_index, QFILE_LIST_CACHE_ENTRY * lent);
static void qfile_delete_uncommitted_list_cache_entry (int tran_index, QFILE_LIST_CACHE_ENTRY * lent);
static int qfile_delete_list_cache_entry (THREAD_ENTRY * thread_p, void *data);
static int qfile_end_use_of_list_cache_entry_local (THREAD_ENTRY * thread_p, void *data, void *args);
static int qfile_reassign_list_cache_entry_owner (THREAD_ENTRY * thread_p, void *data, void *args);
static bool qfile_is_early_time (struct timeval *a, struct timeval *b);

static int qfile_get_list_cache_entry_size_for_allocate (int nparam);
#if defined(SERVER_MODE)
static int *qfile_get_list_cache_entry_tran_index_array (QFILE_LIST_CACHE_ENTRY * ent);
#endif /* SERVER_MODE */
static DB_VALUE *qfile_get_list_cache_entry_param_values (QFILE_LIST_CACHE_ENTRY * ent);
static int qfile_compare_with_null_value (int o0, int o1, SUBKEY_INFO key_info);
static int qfile_compare_with_interpolation_domain (const QFILE_COL_LAYOUT * c, const char *d0, int l0,
						    const char *d1, int l1,
						    SUBKEY_INFO * subkey, SORTKEY_INFO * key_info);
static int qfile_build_sort_rec (SORTKEY_INFO * key_info_p, QFILE_TUPLE_RECORD * tuple_slot, RECDES * key_record_p,
				 const VPID * vpid, int tuple_offset);
static QFILE_TUPLE_COL_SRC *qfile_sort_rec_a_sources (SORTKEY_INFO * key_info_p, SORT_REC * sort_record_p,
						      QFILE_TUPLE_COL_SRC * src);
static void qfile_sort_carry_add_sample (SORTKEY_INFO * key_info_p, const char *sort_rec, int length,
					 const VPID * vpid, int carry_length, bool can_carry);
static void qfile_sort_carry_decide (SORTKEY_INFO * key_info_p);
static int qfile_init_sort_rest_columns (SORTKEY_INFO * key_info_p, QFILE_TUPLE_VALUE_TYPE_LIST * types);

#if defined(SERVER_MODE)
static BH_CMP_RESULT
qfile_compare_cleanup_candidates (const void *left, const void *right, BH_CMP_ARG ignore_arg)
{
  double left_weight = ((QFILE_CACHE_CLEANUP_CANDIDATE *) left)->weight;
  double right_weight = ((QFILE_CACHE_CLEANUP_CANDIDATE *) right)->weight;

  if (left_weight < right_weight)
    {
      return BH_LT;
    }
  else if (left_weight == right_weight)
    {
      return BH_EQ;
    }
  else
    {
      return BH_GT;
    }
}

static int
qfile_list_cache_cleanup (THREAD_ENTRY * thread_p)
{
  BINARY_HEAP *bh = NULL;
  QFILE_CACHE_CLEANUP_CANDIDATE candidate;
  int candidate_index;
  unsigned int i, n;

  struct timeval current_time;
  int cleanup_count = prm_get_integer_value (PRM_ID_LIST_MAX_QUERY_CACHE_ENTRIES) * 8 / 10;
  int cleanup_pages = prm_get_integer_value (PRM_ID_LIST_MAX_QUERY_CACHE_PAGES) * 8 / 10;

  if (cleanup_count < 1)
    {
      cleanup_count = 1;
    }

  if (cleanup_pages < 1)
    {
      cleanup_pages = 1;
    }

  /* the cache's own work, not memory of the statement */
  HL_HEAPID save_heapid = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_LIST_CACHE));
  bh =
    bh_create (thread_p, cleanup_count, sizeof (QFILE_CACHE_CLEANUP_CANDIDATE), qfile_compare_cleanup_candidates, NULL);
  (void) db_change_private_heap (thread_p, save_heapid);

  if (bh == NULL)
    {
      return ER_FAILED;
    }

  gettimeofday (&current_time, NULL);

  /* Collect candidates for cleanup. */
  for (n = 0; n < qfile_List_cache.n_hts; n++)
    {
      MHT_TABLE *ht;
      HENTRY_PTR *hvector;
      HENTRY_PTR hentry;
      INT64 page_ref;
      INT64 lru_sec;

      ht = qfile_List_cache.list_hts[n];
      for (hvector = ht->table, i = 0; i < ht->size; hvector++, i++)
	{
	  if (*hvector != NULL)
	    {
	      /* Go over the linked list */
	      for (hentry = *hvector; hentry != NULL; hentry = hentry->next)
		{
		  candidate.qcache = (QFILE_LIST_CACHE_ENTRY *) hentry->data;
		  assert (candidate.qcache);
		  assert (candidate.qcache->xcache_entry);
		  if (candidate.qcache->last_ta_idx > 0)
		    {
		      // exclude in-transaction
		      continue;
		    }
		  page_ref = candidate.qcache->list_id.page_cnt + 1;
		  lru_sec = current_time.tv_sec - candidate.qcache->time_last_used.tv_sec + 1;
		  candidate.weight = (double) (candidate.qcache->ref_count + 1) / (double) (page_ref * lru_sec);
		  (void) bh_try_insert (bh, &candidate, NULL);
		}
	    }
	}
    }

  /* need to sort before traverse */
  bh_to_sorted_array (bh);

  /* traverse for weight ordering, from light weight to heavy weight */
  for (candidate_index = 0; candidate_index < bh->element_count; candidate_index++)
    {
      bh_element_at (bh, candidate_index, &candidate);
      qfile_delete_list_cache_entry (thread_p, candidate.qcache);
      if (qfile_List_cache.n_entries <= cleanup_count)
	{
	  if (qfile_List_cache.n_pages <= cleanup_pages)
	    {
	      break;
	    }
	}
    }

  save_heapid = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_LIST_CACHE));
  bh_destroy (thread_p, bh);
  (void) db_change_private_heap (thread_p, save_heapid);

  return NO_ERROR;
}

struct qfile_evict_item
{
  QFILE_LIST_CACHE_ENTRY *ent;
  size_t est_bytes;
};

static size_t
qfile_list_cache_entry_shared_bytes (const QFILE_LIST_CACHE_ENTRY * ent)
{
  size_t bytes = sizeof (HENTRY);
  const QFILE_POOLED_LIST_CACHE_ENTRY *pent = POOLED_LIST_CACHE_ENTRY_FROM_LIST_CACHE_ENTRY (ent);

  if (pent->s.next == -2)
    {
      bytes += ADDITION_FOR_POOLED_LIST_CACHE_ENTRY
	+ (size_t) qfile_get_list_cache_entry_size_for_allocate (ent->param_values.size);
    }
  if (ent->list_id.type_list.domp != NULL && ent->list_id.type_list.type_cnt > 0)
    {
      bytes += (size_t) ent->list_id.type_list.type_cnt * sizeof (TP_DOMAIN *);
    }
  if (ent->param_values.vals != NULL)
    {
      for (int p = 0; p < ent->param_values.size; p++)
	{
	  const DB_VALUE *val = &ent->param_values.vals[p];
	  switch (DB_VALUE_TYPE (val))
	    {
	    case DB_TYPE_CHAR:
	    case DB_TYPE_VARCHAR:
	      {
		int sz = db_get_string_size (val);
		if (sz > 0)
		  {
		    bytes += (size_t) sz;
		  }
	      }
	      break;
	    case DB_TYPE_BIT:
	    case DB_TYPE_VARBIT:
	      {
		int sz = db_get_string_size (val);
		if (sz > 0)
		  {
		    bytes += (size_t) sz;	/* in bytes already */
		  }
	      }
	      break;
	    case DB_TYPE_JSON:
	      if (db_get_json_document (val) != NULL)
		{
		  /* Zero-alloc lower bound: serializing JSON to measure length would allocate. */
		  bytes += 256U;
		}
	      break;
	    default:
	      break;
	    }
	}
    }
  return bytes;
}

/* Zero-allocation non-blocking LRU eviction pass for shmem-evict Tier 2b. */
size_t
qfile_evict_list_cache_trylock (THREAD_ENTRY * thread_p, size_t target_bytes)
{
  constexpr int CAND_CAP = 64;
  cubmem::oldest_candidate_heap < qfile_evict_item, CAND_CAP > cands;
  size_t freed_bytes = 0;

  if (target_bytes == 0 || QFILE_IS_LIST_CACHE_DISABLED || qfile_List_cache.list_hts == NULL)
    {
      return 0;
    }
  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, NOT_WAIT) != NO_ERROR)
    {
      return 0;
    }
  if (qfile_List_cache.list_hts != NULL)
    {
      for (unsigned int n = 0; n < qfile_List_cache.n_hts; n++)
	{
	  MHT_TABLE *ht = qfile_List_cache.list_hts[n];
	  if (ht == NULL || ht->table == NULL || ht->nentries == 0)
	    {
	      continue;
	    }
	  HENTRY_PTR *hvector = ht->table;
	  for (unsigned int i = 0; i < ht->size; hvector++, i++)
	    {
	      for (HENTRY_PTR hentry = *hvector; hentry != NULL; hentry = hentry->next)
		{
		  QFILE_LIST_CACHE_ENTRY *ent = (QFILE_LIST_CACHE_ENTRY *) hentry->data;
		  if (ent == NULL || ent->last_ta_idx > 0)
		    {
		      continue;
		    }
		  qfile_evict_item val = { ent, qfile_list_cache_entry_shared_bytes (ent) };
		  cands.push (val, (int64_t) ent->time_last_used.tv_sec, (uint64_t) ent->ref_count);
		}
	    }
	}
      cands.sort_oldest_first ();
      for (size_t k = 0; k < cands.size () && freed_bytes < target_bytes; k++)
	{
	  (void) qfile_delete_list_cache_entry (thread_p, cands[k].value.ent);
	  freed_bytes += cands[k].value.est_bytes;
	}
    }
  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);
  return freed_bytes;
}
#endif

int
qcache_get_new_ht_no (THREAD_ENTRY * thread_p)
{
  int ht_no = -1;

  if (qfile_List_cache.next_ht_no >= 0)
    {
      ht_no = qfile_List_cache.next_ht_no;
      qfile_List_cache.next_ht_no = qfile_List_cache.free_ht_list[qfile_List_cache.next_ht_no];
    }

  return ht_no;
}

void
qcache_free_ht_no (THREAD_ENTRY * thread_p, int ht_no)
{
  (void) mht_clear (qfile_List_cache.list_hts[ht_no], NULL, NULL);
  qfile_List_cache.free_ht_list[ht_no] = qfile_List_cache.next_ht_no;
  qfile_List_cache.next_ht_no = ht_no;
}

/* qfile_modify_type_list () -
 *   return:
 *   type_list(in):
 *   list_id(out):
 */
int
qfile_modify_type_list (QFILE_TUPLE_VALUE_TYPE_LIST * type_list_p, QFILE_LIST_ID * list_id_p)
{
  /* type_list_p may be an input or a layout-ready type list; the list gets its own layout-ready copy. */
  if (qfile_type_list_copy (&list_id_p->type_list, type_list_p) != NO_ERROR)
    {
      return ER_FAILED;
    }
  qfile_set_layout (&list_id_p->type_list);

  list_id_p->tpl_descr.f_valp = NULL;
  list_id_p->tpl_descr.f_len = NULL;
  list_id_p->tpl_descr.col_src = NULL;
  list_id_p->tpl_descr.col_src_cap = 0;
  list_id_p->tpl_descr.col_src_cnt = 0;
  list_id_p->tpl_descr.heap_id = 0;
  return NO_ERROR;
}

#if defined (SERVER_MODE)
static HL_HEAPID
qfile_tpl_descr_heap_id_for_query (THREAD_ENTRY * thread_p, QUERY_ID query_id)
{
  workmem_query_ctx_t *qctx = (thread_p != NULL && query_id != NULL_QUERY_ID)
    ? qmgr_get_query_ctx (thread_p, query_id) : NULL;
  return (qctx != NULL) ? workmem_qctx_to_heap_id (qctx) : shmem_get_heap_id_unlimited (SHMEM_ID_LIST_CACHE);
}
#endif

/*
 * qfile_init_tpl_descr_of_copy () - give a list id that was copied from another one a tuple descriptor of its own
 *   list_id_p(in/out): the copy; its tuple descriptor still names the memory of the source
 */
static void
qfile_init_tpl_descr_of_copy (QFILE_LIST_ID * list_id_p)
{
  memset (&list_id_p->tpl_descr, 0, sizeof (QFILE_TUPLE_DESCRIPTOR));
#if defined (SERVER_MODE)
  list_id_p->tpl_descr.heap_id =
    (list_id_p->tfile_vfid != NULL && list_id_p->tfile_vfid->qctx != NULL)
    ? workmem_qctx_to_heap_id (list_id_p->tfile_vfid->qctx)
    : qfile_tpl_descr_heap_id_for_query (thread_get_thread_entry_info (), list_id_p->query_id);
#endif
}

/*
 * qfile_copy_list_id - Copy contents of source list_id into destination list_id
 *  return: NO_ERROR or ER_FAILED
 *  dest_list_id(out): destination list_id
 *  src_list_id(in): source list_id
 *  include_sort_list(in):
 *  mode(in): dependent mode
 */
int
qfile_copy_list_id (QFILE_LIST_ID * dest_list_id_p, const QFILE_LIST_ID * src_list_id_p, bool is_include_sort_list,
		    QFILE_DEPENDENT_MODE dep_mode)
{
  memcpy (dest_list_id_p, src_list_id_p, DB_SIZEOF (QFILE_LIST_ID));
  dest_list_id_p->sort_list = NULL;
  qfile_init_tpl_descr_of_copy (dest_list_id_p);

  /* copy domain info of type list */
  if (qfile_type_list_copy (&dest_list_id_p->type_list, &src_list_id_p->type_list) != NO_ERROR)
    {
      goto exit_on_error;
    }

  /* copy sort list */
  if (is_include_sort_list && src_list_id_p->sort_list)
    {
      SORT_LIST *src, *dest = NULL;
      int len;

      len = qfile_get_sort_list_size (src_list_id_p->sort_list);
      if (len > 0)
	{
	  dest = qfile_allocate_sort_list (NULL, len);
	  if (dest == NULL)
	    {
	      goto exit_on_error;
	    }
	}

      /* copy sort list item */
      for (src = src_list_id_p->sort_list, dest_list_id_p->sort_list = dest; src != NULL && dest != NULL;
	   src = src->next, dest = dest->next)
	{
	  dest->s_order = src->s_order;
	  dest->s_nulls = src->s_nulls;
	  dest->pos_descr.dom = src->pos_descr.dom;
	  dest->pos_descr.pos_no = src->pos_descr.pos_no;
	}
    }

  if (src_list_id_p->dependent_list_id != NULL)
    {
      switch (dep_mode)
	{
	case QFILE_SKIP_DEPENDENT:
	  dest_list_id_p->dependent_list_id = NULL;
	  break;

	case QFILE_MOVE_DEPENDENT:
	  /* transfer ownership */
	  assert (dest_list_id_p->dependent_list_id == src_list_id_p->dependent_list_id);
	  const_cast < QFILE_LIST_ID * >(src_list_id_p)->dependent_list_id = NULL;
	  break;

	case QFILE_COPY_DEPENDENT:
	  {
	    /* Clone closed list descriptors, not ownership of the shared temporary files. */
	    QFILE_LIST_ID **next = &dest_list_id_p->dependent_list_id;
	    *next = NULL;
	    for (const QFILE_LIST_ID * src = src_list_id_p->dependent_list_id; src != NULL;
		 src = src->dependent_list_id)
	      {
		assert (src->last_pgptr == NULL);
		*next = qfile_clone_list_id (src, false, QFILE_SKIP_DEPENDENT);
		if (*next == NULL)
		  {
		    QFILE_FREE_AND_INIT_LIST_ID (dest_list_id_p->dependent_list_id);
		    goto exit_on_error;
		  }
		next = &(*next)->dependent_list_id;
	      }
	  }
	  break;

	case QFILE_PROHIBIT_DEPENDENT:
	default:
	  /* impossible case */
	  assert_release_error (false);
	  goto exit_on_error;
	}
    }
  else
    {
      assert (dest_list_id_p->dependent_list_id == NULL);
    }

  qfile_update_qlist_count (thread_get_thread_entry_info (), dest_list_id_p, 1);

  return NO_ERROR;

exit_on_error:
  /* the copy is not counted in m_qlist_count yet and owns nothing of the source: free what it allocated and leave
   * an empty list id, which a caller's clear neither uncounts nor frees */
  if (dest_list_id_p->sort_list != NULL)
    {
      qfile_free_sort_list (NULL, dest_list_id_p->sort_list);
    }
  shmem_free_and_init (dest_list_id_p->type_list.domp);
  QFILE_CLEAR_LIST_ID (dest_list_id_p);
  if (er_errid () == NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
    }
  return ER_FAILED;
}

/*
 * qfile_take_list_id () - make a list id the owner of all that another one holds
 *   dest_list_id_p(out): list id without memory of its own
 *   src_list_id_p(in/out): left as qfile_clear_list_id () leaves it
 *
 * Note: One list stays one list, so m_qlist_count does not change.
 */
void
qfile_take_list_id (QFILE_LIST_ID * dest_list_id_p, QFILE_LIST_ID * src_list_id_p)
{
  *dest_list_id_p = *src_list_id_p;
  qfile_init_tpl_descr_of_copy (dest_list_id_p);

  qfile_tpl_descr_free (&src_list_id_p->tpl_descr);
  QFILE_CLEAR_LIST_ID (src_list_id_p);
}

/*
 * qfile_clone_list_id () - Clone (allocate and copy) the list_id
 *   return: cloned list id
 *   list_id(in): source list id
 *   incluse_sort_list(in):
 */
QFILE_LIST_ID *
qfile_clone_list_id (const QFILE_LIST_ID * list_id_p, bool is_include_sort_list, QFILE_DEPENDENT_MODE dep_mode)
{
  QFILE_LIST_ID *cloned_id_p;

  /* allocate new LIST_ID to be returned */
  cloned_id_p = (QFILE_LIST_ID *) shmem_alloc_unlimited (SHMEM_ID_LIST_CACHE, DB_SIZEOF (QFILE_LIST_ID));
  if (cloned_id_p)
    {
      if (qfile_copy_list_id (cloned_id_p, list_id_p, is_include_sort_list, dep_mode) != NO_ERROR)
	{
	  shmem_free_and_init (cloned_id_p);
	}
    }

  return cloned_id_p;
}

/*
 * qfile_clear_list_id () -
 *   list_id(in/out): List identifier
 *
 * Note: The allocated areas inside the area pointed by the list_id is
 *       freed and the area pointed by list_id is set to null values.
 */
void
qfile_clear_list_id (QFILE_LIST_ID * list_id_p)
{
  qfile_update_qlist_count (thread_get_thread_entry_info (), list_id_p, -1);

  qfile_tpl_descr_free (&list_id_p->tpl_descr);

  if (list_id_p->sort_list)
    {
      qfile_free_sort_list (NULL, list_id_p->sort_list);
      list_id_p->sort_list = NULL;
    }

  if (list_id_p->type_list.domp != NULL)
    {
      shmem_free_and_init (list_id_p->type_list.domp);
    }

  if (list_id_p->dependent_list_id != NULL)
    {
      qfile_clear_list_id (list_id_p->dependent_list_id);
      shmem_free_and_init (list_id_p->dependent_list_id);
    }

  QFILE_CLEAR_LIST_ID (list_id_p);
}

/*
 * qfile_free_list_id () -
 *   return:
 *   list_id(in/out): List identifier
 *
 * Note: The allocated areas inside the area pointed by the list_id and
 *       the area itself pointed by the list_id are freed.
 */
void
qfile_free_list_id (QFILE_LIST_ID * list_id_p)
{
  /* This function is remained for debugging purpose. Do not call this function directly. Use
   * QFILE_FREE_AND_INIT_LIST_ID macro. */
  qfile_clear_list_id (list_id_p);
  shmem_free (list_id_p);
}


/*
 * qfile_free_sort_list () -
 *   return:
 *   sort_list(in): Sort item list pointer
 *
 * Note: The area allocated for sort_list is freed.
 */
void
qfile_free_sort_list (THREAD_ENTRY * thread_p, SORT_LIST * sort_list_p)
{
  LF_TRAN_ENTRY *t_entry;
  SORT_LIST *tmp;

  /* get tran entry */
  t_entry = thread_get_tran_entry (thread_p, THREAD_TS_FREE_SORT_LIST);

  while (sort_list_p != NULL)
    {
      tmp = sort_list_p;
      sort_list_p = sort_list_p->next;
      tmp->next = NULL;

      if (lf_freelist_retire (t_entry, &qfile_sort_list_Freelist, tmp) != NO_ERROR)
	{
	  assert (false);
	  return;
	}
    }
}

/*
 * qfile_allocate_sort_list () -
 *   return: sort item list, or NULL
 *   cnt(in): Number of nodes in the list
 *
 * Note: A linked list of cnt sort structure nodes is allocated and returned.
 *
 * Note: Only qfile_free_sort_list function should be used to free the area
 *       since the linked list is allocated in a contigous region.
 */
SORT_LIST *
qfile_allocate_sort_list (THREAD_ENTRY * thread_p, int count)
{
  LF_TRAN_ENTRY *t_entry;
  SORT_LIST *head = NULL, *tail = NULL, *tmp;

  if (count <= 0)
    {
      return NULL;
    }

  /* fetch tran entry */
  t_entry = thread_get_tran_entry (thread_p, THREAD_TS_FREE_SORT_LIST);

  /* allocate complete list */
  while (count > 0)
    {
      tmp = (SORT_LIST *) lf_freelist_claim (t_entry, &qfile_sort_list_Freelist);
      if (tmp == NULL)
	{
	  assert (false);
	  return NULL;
	}

      if (head == NULL)
	{
	  head = tmp;
	  tail = tmp;
	}
      else
	{
	  tail->next = tmp;
	  tail = tmp;
	}

      count--;
    }

  return head;
}

/*
 * qfile_alloc_sort_list () - allocate a sort list
 *   returns: new sort list
 */
static void *
qfile_alloc_sort_list (void)
{
  return shmem_alloc_unlimited (SHMEM_ID_LIST_CACHE, sizeof (SORT_LIST));
}

/*
 * qfile_dealloc_sort_list () - deallocate a sort list
 *   returns: error code or NO_ERROR
 *   sort_list(in): sort list to free
 */
static int
qfile_dealloc_sort_list (void *sort_list)
{
  shmem_free (sort_list);
  return NO_ERROR;
}

/*
 * qfile_get_sort_list_size () -
 *   return: the number of sort_list item
 *   sort_list(in): sort item list pointer
 *
 */
static int
qfile_get_sort_list_size (SORT_LIST * sort_list_p)
{
  SORT_LIST *s;
  int len = 0;

  for (s = sort_list_p; s; s = s->next)
    {
      ++len;
    }

  return len;
}

/*
 * qfile_compare_tuple_values () -
 *   return: NO_ERROR or error code
 *   tpl1(in): First tuple value
 *   tpl2(in): Second tuple value
 *   domain(in): both tuple values must be of the same domain
 *
 * Note: This routine checks if two tuple values are equal.
 *       Coercion is not done.
 *       If both values are UNBOUND, the values are treated as equal.
 */
static int
qfile_compare_tuple_values (QFILE_TUPLE_RECORD * lhs, QFILE_TUPLE_RECORD * rhs, int col, TP_DOMAIN * domain_p,
			    int *compare_result)
{
  DB_VALUE dbval1, dbval2;
  const PR_TYPE *pr_type_p;
  bool is_copy, null1, null2;
  DB_TYPE type = TP_DOMAIN_TYPE (domain_p);

  pr_type_p = domain_p->type;
  is_copy = pr_is_set_type (type) ? true : false;

  db_make_null (&dbval1);
  db_make_null (&dbval2);

  if (qfile_slot_read_column_value (lhs, col, domain_p, &dbval1, is_copy, &null1) != NO_ERROR)
    {
      return ER_FAILED;
    }
  if (qfile_slot_read_column_value (rhs, col, domain_p, &dbval2, is_copy, &null2) != NO_ERROR)
    {
      pr_clear_value (&dbval1);
      return ER_FAILED;
    }

  if (null1 && null2)
    {
      *compare_result = DB_EQ;	/* NULL values compare equal in this routine */
    }
  else if (null1)
    {
      *compare_result = DB_LT;
    }
  else if (null2)
    {
      *compare_result = DB_GT;
    }
  else
    {
      *compare_result = pr_type_p->cmpval (&dbval1, &dbval2, 0, 1, NULL, domain_p->collation_id);
    }

  pr_clear_value (&dbval1);
  pr_clear_value (&dbval2);

  return NO_ERROR;
}

/*
 * qfile_unify_types () - CBRD-27583: the two lists of a set operation or of a recursive CTE have one domain per
 *   column - XASL generation gives a branch column of NULLs the unified domain (pt_type_null_list_column) - so their
 *   tuples are copied as they are. Two JSON domains of different schemas, or two variable strings of different
 *   precisions, are one column type whose values are written alike: type checking casts neither, so
 *   their domains stay apart and the first list's stands
 *   return: NO_ERROR, or ER_QPROC_INCOMPATIBLE_TYPES / ER_QSTR_INCOMPATIBLE_COLLATIONS
 *   list_id1(in): Destination list identifier
 *   list_id2(in): Source list identifier
 */
int
qfile_unify_types (const QFILE_LIST_ID * list_id1_p, const QFILE_LIST_ID * list_id2_p)
{
  /* a column count mismatch is ignored, as it always was */
  const int max_count = MIN (list_id1_p->type_list.type_cnt, list_id2_p->type_list.type_cnt);

  for (int i = 0; i < max_count; i++)
    {
      const DB_TYPE type1 = TP_DOMAIN_TYPE (list_id1_p->type_list.domp[i]);
      if (list_id1_p->type_list.domp[i] != list_id2_p->type_list.domp[i]
	  && !(type1 == TP_DOMAIN_TYPE (list_id2_p->type_list.domp[i])
	       && (type1 == DB_TYPE_JSON || (pr_is_string_type (type1) && pr_is_variable_type (type1)))))
	{
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INCOMPATIBLE_TYPES, 0);
	  return ER_QPROC_INCOMPATIBLE_TYPES;
	}

      if (TP_DOMAIN_COLLATION_FLAG (list_id1_p->type_list.domp[i]) != TP_DOMAIN_COLL_NORMAL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QSTR_INCOMPATIBLE_COLLATIONS, 0);
	  return ER_QSTR_INCOMPATIBLE_COLLATIONS;
	}
    }

  return NO_ERROR;
}

#if !defined(NDEBUG)
/*
 * qfile_print_tuple () - Prints the tuple content associated with the type list
 *   return: none
 *   type_list(in): type list
 *   tpl(in): tuple
 * Note: Each tuple start is aligned with MAX_ALIGNMENT
 *       Each tuple value header is aligned with MAX_ALIGNMENT,
 *       Each tuple value is aligned with MAX_ALIGNMENT
 */
void
qfile_print_tuple (QFILE_TUPLE_VALUE_TYPE_LIST * type_list_p, QFILE_TUPLE tuple)
{
  DB_VALUE dbval;
  int i;
  bool is_null;
  QFILE_TUPLE_WALK walk;

  db_make_null (&dbval);

  if (type_list_p == NULL || type_list_p->type_cnt <= 0)
    {
      return;
    }

  fprintf (stdout, "\n{ ");
  qfile_tuple_walk_init (&walk, tuple, type_list_p->hdr_size, type_list_p->type_cnt);

  for (i = 0; i < type_list_p->type_cnt; i++)
    {
      qfile_tuple_walk_read_value (&walk, type_list_p->domp[i], &dbval, false /* Don't copy */ , &is_null);
      if (!is_null)
	{
	  db_fprint_value (stdout, &dbval);

	  if (db_value_need_clear (&dbval))
	    {
	      pr_clear_value (&dbval);
	    }
	}
      else
	{
	  fprintf (stdout, "VALUE_UNBOUND");
	}

      if (i != type_list_p->type_cnt - 1)
	{
	  fprintf (stdout, " , ");
	}
    }

  fprintf (stdout, " }\n");
}
#endif

static void
qfile_initialize_page_header (PAGE_PTR page_p)
{
  OR_PUT_INT (page_p + QFILE_TUPLE_COUNT_OFFSET, 0);
  OR_PUT_INT (page_p + QFILE_PREV_PAGE_ID_OFFSET, NULL_PAGEID);
  OR_PUT_INT (page_p + QFILE_NEXT_PAGE_ID_OFFSET, NULL_PAGEID);
  OR_PUT_INT (page_p + QFILE_LAST_TUPLE_OFFSET, 0);
  OR_PUT_INT (page_p + QFILE_OVERFLOW_PAGE_ID_OFFSET, NULL_PAGEID);
  OR_PUT_SHORT (page_p + QFILE_PREV_VOL_ID_OFFSET, NULL_VOLID);
  OR_PUT_SHORT (page_p + QFILE_NEXT_VOL_ID_OFFSET, NULL_VOLID);
  OR_PUT_SHORT (page_p + QFILE_OVERFLOW_VOL_ID_OFFSET, NULL_VOLID);
#if !defined(NDEBUG)
  /* suppress valgrind UMW error */
  memset (page_p + QFILE_RESERVED_OFFSET, 0, QFILE_PAGE_HEADER_SIZE - QFILE_RESERVED_OFFSET);
#endif
}

static void
qfile_set_dirty_page_and_skip_logging (THREAD_ENTRY * thread_p, PAGE_PTR page_p, VFID * vfid_p, int free_page)
{
  LOG_DATA_ADDR addr;

  addr.vfid = vfid_p;
  addr.pgptr = page_p;
  addr.offset = -1;
  log_skip_logging (thread_p, &addr);

  pgbuf_set_dirty (thread_p, page_p, free_page);
}

/*
 * qfile_load_xasl_node_header () - Load XASL node header from xasl stream
 *
 * return	       : void
 * thread_p (in)       : thread entry
 * xasl_stream (in)    : XASL stream
 * xasl_header_p (out) : pointer to XASL node header
 */
void
qfile_load_xasl_node_header (THREAD_ENTRY * thread_p, char *xasl_stream, xasl_node_header * xasl_header_p)
{
  if (xasl_header_p == NULL)
    {
      /* cannot save XASL node header */
      return;
    }
  /* initialize XASL node header */
  INIT_XASL_NODE_HEADER (xasl_header_p);

  if (xasl_stream == NULL)
    {
      /* cannot obtain XASL stream */
      return;
    }

  /* get XASL node header from stream */
  if (stx_map_stream_to_xasl_node_header (thread_p, xasl_header_p, xasl_stream) != NO_ERROR)
    {
      assert (false);
    }
}

/*
 * qfile_initialize () -
 *   return: int (true : successful initialization,
 *                false: unsuccessful initialization)
 *
 * Note: This routine initializes the query file manager structures
 * and global variables.
 */
int
qfile_initialize (void)
{
  qfile_Is_list_cache_disabled =
    ((prm_get_integer_value (PRM_ID_LIST_QUERY_CACHE_MODE) == QFILE_LIST_QUERY_CACHE_MODE_OFF)
     || (prm_get_integer_value (PRM_ID_LIST_MAX_QUERY_CACHE_ENTRIES) <= 0)
     || (prm_get_integer_value (PRM_ID_LIST_MAX_QUERY_CACHE_PAGES) <= 0));

  qfile_Max_tuple_page_size = QFILE_MAX_TUPLE_SIZE_IN_PAGE;

  if (lf_freelist_init (&qfile_sort_list_Freelist, 10, 100, &qfile_sort_list_entry_desc, &free_sort_list_Ts) !=
      NO_ERROR)
    {
      return ER_FAILED;
    }

  return true;
}

/* qfile_finalize () -
 *   return:
 */
void
qfile_finalize (void)
{
  lf_freelist_destroy (&qfile_sort_list_Freelist);
}

/*
 * qfile_open_list () -
 *   return: QFILE_LIST_ID *, or NULL
 *   type_list(in/out): type list for the list file to be created
 *   sort_list(in): sort info for the list file to be created
 *   query_id(in): query id associated with this list file
 *   flag(in): {QFILE_FLAG_RESULT_FILE, QFILE_FLAG_DISTINCT, QFILE_FLAG_ALL}
 *             whether to do 'all' or 'distinct' operation
 *
 * Note: A list file is created by using the specified type list and
 *       the list file identifier is set. The first page of the list
 *       file is allocated only when the first tuple is inserted to
 *       list file, if any.
 *	 A 'SORT_LIST' is associated to the output list file according to
 *	 'sort_list_p' input argument (if not null), or created if the
 *	 QFILE_FLAG_DISTINCT flag is specified; if neither QFILE_FLAG_DISTINCT
 *	 or 'sort_list_p' are supplied, no SORT_LIST is associated.
 *	 NULL is returned on failure; 'existing_list_id' is then left empty and stays the caller's.
 *
 */
QFILE_LIST_ID *
qfile_open_list (THREAD_ENTRY * thread_p, QFILE_TUPLE_VALUE_TYPE_LIST * type_list_p, SORT_LIST * sort_list_p,
		 QUERY_ID query_id, int flag, QFILE_LIST_ID * existing_list_id)
{
  QFILE_LIST_ID *list_id_p;
  int len, i;
  SORT_LIST *src_sort_list_p, *dest_sort_list_p;

  if (existing_list_id != NULL)
    {
      list_id_p = existing_list_id;
    }
  else
    {
      list_id_p = (QFILE_LIST_ID *) shmem_alloc_limited (SHMEM_ID_LIST_CACHE, sizeof (QFILE_LIST_ID));
    }

  if (list_id_p == NULL)
    {
      return NULL;
    }

  QFILE_CLEAR_LIST_ID (list_id_p);
  list_id_p->tuple_cnt = 0;
  list_id_p->page_cnt = 0;
  list_id_p->type_list.type_cnt = type_list_p->type_cnt;
  list_id_p->query_id = query_id;

  if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_DEFER_FILE))
    {
      assert (list_id_p->tfile_vfid == NULL && VFID_ISNULL (&list_id_p->temp_vfid));
    }
  else if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_RESULT_FILE) && !QFILE_IS_LIST_CACHE_DISABLED)
    {
      list_id_p->tfile_vfid = qmgr_create_result_file (thread_p, query_id);
    }
  else if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_NO_MEMBUF))
    {
      list_id_p->tfile_vfid = qmgr_create_new_temp_file (thread_p, query_id, TEMP_FILE_MEMBUF_NONE);
    }
  else if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_USE_KEY_BUFFER))
    {
      list_id_p->tfile_vfid = qmgr_create_new_temp_file (thread_p, query_id, TEMP_FILE_MEMBUF_KEY_BUFFER);
    }
  else
    {
      list_id_p->tfile_vfid = qmgr_create_new_temp_file (thread_p, query_id, TEMP_FILE_MEMBUF_NORMAL);
    }

  if (list_id_p->tfile_vfid != NULL)
    {
      VFID_COPY (&(list_id_p->temp_vfid), &(list_id_p->tfile_vfid->temp_vfid));
    }
  else if (!QFILE_IS_FLAG_SET (flag, QFILE_FLAG_DEFER_FILE))
    {
      goto exit_on_error;
    }

#if defined (SERVER_MODE)
  list_id_p->tpl_descr.heap_id = (list_id_p->tfile_vfid != NULL && list_id_p->tfile_vfid->qctx != NULL)
    ? workmem_qctx_to_heap_id (list_id_p->tfile_vfid->qctx) : qfile_tpl_descr_heap_id_for_query (thread_p, query_id);
#endif

  /* allocate the type list's own domain/column block; hdr_size records the backward-capability header size */
  if (qfile_type_list_alloc (&list_id_p->type_list, type_list_p->type_cnt,
			     QFILE_IS_FLAG_SET (flag, QFILE_FLAG_BACKWARD) ? QFILE_TUPLE_HDR_SIZE_BACKWARD
			     : QFILE_TUPLE_HDR_SIZE_FORWARD) != NO_ERROR)
    {
      goto exit_on_error;
    }

  if (list_id_p->type_list.type_cnt != 0)
    {
      memcpy (list_id_p->type_list.domp, type_list_p->domp, list_id_p->type_list.type_cnt * DB_SIZEOF (TP_DOMAIN *));
    }
  qfile_set_layout (&list_id_p->type_list);

  /* build sort_list */
  if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_DISTINCT))
    {
      len = list_id_p->type_list.type_cnt;
      if (len > 0)
	{
	  dest_sort_list_p = qfile_allocate_sort_list (thread_p, len);
	  if (dest_sort_list_p == NULL)
	    {
	      shmem_free_and_init (list_id_p->type_list.domp);
	      goto exit_on_error;
	    }

	  for (i = 0, list_id_p->sort_list = dest_sort_list_p; i < len; i++, dest_sort_list_p = dest_sort_list_p->next)
	    {
	      dest_sort_list_p->s_order = S_ASC;
	      dest_sort_list_p->s_nulls = S_NULLS_FIRST;
	      dest_sort_list_p->pos_descr.dom = list_id_p->type_list.domp[i];
	      dest_sort_list_p->pos_descr.pos_no = i;
	    }
	}
    }
  else if (sort_list_p != NULL)
    {
      len = qfile_get_sort_list_size (sort_list_p);
      if (len > 0)
	{
	  dest_sort_list_p = qfile_allocate_sort_list (thread_p, len);
	  if (dest_sort_list_p == NULL)
	    {
	      shmem_free_and_init (list_id_p->type_list.domp);
	      goto exit_on_error;
	    }

	  for (src_sort_list_p = sort_list_p, list_id_p->sort_list = dest_sort_list_p; src_sort_list_p;
	       src_sort_list_p = src_sort_list_p->next, dest_sort_list_p = dest_sort_list_p->next)
	    {
	      dest_sort_list_p->s_order = src_sort_list_p->s_order;
	      dest_sort_list_p->s_nulls = src_sort_list_p->s_nulls;
	      dest_sort_list_p->pos_descr.dom = src_sort_list_p->pos_descr.dom;
	      dest_sort_list_p->pos_descr.pos_no = src_sort_list_p->pos_descr.pos_no;
	    }
	}
    }
  else
    {
      /* no DISTINCT and no source SORT_LIST supplied */
      list_id_p->sort_list = NULL;
    }

  qfile_update_qlist_count (thread_p, list_id_p, 1);

  return list_id_p;

exit_on_error:
  if (existing_list_id == NULL)
    {
      shmem_free_and_init (list_id_p);
    }
  else
    {
      /* the caller keeps it, and the next execution of the same plan opens it again */
      QFILE_CLEAR_LIST_ID (existing_list_id);
    }
  return NULL;
}

/*
 * qfile_close_list () -
 *   return: none
 *   list_id(in/out): List file identifier
 *
 * Note: The specified list file is closed and memory buffer for the
 *       list file is freed.
 */
void
qfile_close_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p)
{
  if (list_id_p)
    {
      if (list_id_p->last_pgptr != NULL)
	{
	  QFILE_PUT_NEXT_VPID_NULL (list_id_p->last_pgptr);

	  qmgr_free_old_page_and_init (thread_p, list_id_p->last_pgptr, list_id_p->tfile_vfid);
	}
      qfile_tpl_descr_free (&list_id_p->tpl_descr);
    }
}

/*
 * qfile_reopen_list_as_append_mode () -
 *   thread_p(in) :
 *   list_id_p(in):
 *
 * Note:
 */
int
qfile_reopen_list_as_append_mode (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p)
{
  PAGE_PTR last_page_ptr;
  QMGR_TEMP_FILE *temp_file_p;

  if (list_id_p->tfile_vfid == NULL)
    {
      /* Invalid list_id_p. list_id_p might be cleared or not be opened. list_id_p must have valid QMGR_TEMP_FILE to
       * reopen. */
      assert_release (0);
      return ER_FAILED;
    }

#if defined (SERVER_MODE)
  if (list_id_p->tpl_descr.heap_id == 0)
    {
      list_id_p->tpl_descr.heap_id = qfile_tpl_descr_heap_id_for_query (thread_p, list_id_p->query_id);
    }
#endif

  if (VPID_ISNULL (&list_id_p->first_vpid))
    {
      assert_release (VPID_ISNULL (&list_id_p->last_vpid));
      assert_release (list_id_p->last_pgptr == NULL);

      return NO_ERROR;
    }

  if (list_id_p->last_pgptr != NULL)
    {
      return NO_ERROR;
    }

  temp_file_p = list_id_p->tfile_vfid;

  if (temp_file_p->membuf && list_id_p->last_vpid.volid == NULL_VOLID)
    {
      /* The last page is in the membuf */
      assert_release (temp_file_p->membuf_last >= list_id_p->last_vpid.pageid);
      /* The page of last record in the membuf */
      last_page_ptr = temp_file_p->membuf[list_id_p->last_vpid.pageid];
    }
  else
    {
      assert_release (!VPID_ISNULL (&list_id_p->last_vpid));
      last_page_ptr =
	pgbuf_fix (thread_p, &list_id_p->last_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
      if (last_page_ptr == NULL)
	{
	  return ER_FAILED;
	}

#if !defined (NDEBUG)
      (void) pgbuf_check_page_ptype (thread_p, last_page_ptr, PAGE_QRESULT);
#endif /* !NDEBUG */

    }

  list_id_p->last_pgptr = last_page_ptr;

  return NO_ERROR;
}

static bool
qfile_is_first_tuple (QFILE_LIST_ID * list_id_p)
{
  return VPID_ISNULL (&list_id_p->first_vpid);
}

static bool
qfile_is_last_page_full (QFILE_LIST_ID * list_id_p, int tuple_length, const bool is_ovf_page)
{
  assert (tuple_length >= 0 && list_id_p->last_offset >= 0);
  assert ((tuple_length + list_id_p->last_offset) >= 0);
  assert (list_id_p->last_offset <= DB_PAGESIZE);

  if (!is_ovf_page && list_id_p->last_offset <= QFILE_PAGE_HEADER_SIZE)
    {
      /* empty page - it must have at least one tuple record. */
      assert (list_id_p->last_offset == QFILE_PAGE_HEADER_SIZE);
      return false;
    }

  return (tuple_length + list_id_p->last_offset) > DB_PAGESIZE;
}

static void
qfile_set_dirty_page (THREAD_ENTRY * thread_p, PAGE_PTR page_p, int free_page, QMGR_TEMP_FILE * vfid_p)
{
  LOG_DATA_ADDR addr;

  addr.vfid = NULL;
  addr.pgptr = page_p;
  addr.offset = -1;

  qmgr_set_dirty_page (thread_p, page_p, free_page, &addr, vfid_p);
}

static PAGE_PTR
qfile_allocate_new_page (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, PAGE_PTR page_p, bool is_ovf_page)
{
  PAGE_PTR new_page_p;
  VPID new_vpid;

#if defined (SERVER_MODE)
  if (qmgr_is_query_interrupted (thread_p, list_id_p->query_id) == true)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return NULL;
    }
#endif /* SERVER_MODE */

  new_page_p = qmgr_get_new_page (thread_p, &new_vpid, list_id_p->tfile_vfid);
  if (new_page_p == NULL)
    {
      return NULL;
    }

  QFILE_PUT_TUPLE_COUNT (new_page_p, 0);
  QFILE_PUT_PREV_VPID (new_page_p, &list_id_p->last_vpid);

  /*
   * For streaming query support, set next_vpid differently
   */
  if (is_ovf_page)
    {
      QFILE_PUT_NEXT_VPID_NULL (new_page_p);
    }
  else
    {
      LS_PUT_NEXT_VPID (new_page_p);
    }

  QFILE_PUT_LAST_TUPLE_OFFSET (new_page_p, QFILE_PAGE_HEADER_SIZE);
  QFILE_PUT_OVERFLOW_VPID_NULL (new_page_p);

  if (page_p)
    {
      QFILE_PUT_NEXT_VPID (page_p, &new_vpid);
    }

  list_id_p->page_cnt++;

  if (page_p)
    {
      qfile_set_dirty_page (thread_p, page_p, FREE, list_id_p->tfile_vfid);
    }
  else
    {
      /* first list file tuple */
      QFILE_COPY_VPID (&list_id_p->first_vpid, &new_vpid);
    }
  QFILE_COPY_VPID (&list_id_p->last_vpid, &new_vpid);
  list_id_p->last_pgptr = new_page_p;
  list_id_p->last_offset = QFILE_PAGE_HEADER_SIZE;

  return new_page_p;
}

static PAGE_PTR
qfile_allocate_new_ovf_page (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, PAGE_PTR page_p, PAGE_PTR prev_page_p,
			     int tuple_length, int offset, int *tuple_page_size_p)
{
  PAGE_PTR new_page_p;
  VPID new_vpid;

  *tuple_page_size_p = MIN (tuple_length - offset, qfile_Max_tuple_page_size);

  new_page_p = qmgr_get_new_page (thread_p, &new_vpid, list_id_p->tfile_vfid);
  if (new_page_p == NULL)
    {
      return NULL;
    }

  list_id_p->page_cnt++;

  QFILE_PUT_NEXT_VPID_NULL (new_page_p);
  QFILE_PUT_TUPLE_COUNT (new_page_p, QFILE_OVERFLOW_TUPLE_COUNT_FLAG);
  QFILE_PUT_OVERFLOW_TUPLE_PAGE_SIZE (new_page_p, *tuple_page_size_p);
  QFILE_PUT_OVERFLOW_VPID_NULL (new_page_p);

  /*
   * connect the previous page to this page and free,
   * if it is not the first page
   */
  QFILE_PUT_OVERFLOW_VPID (prev_page_p, &new_vpid);
  if (prev_page_p != page_p)
    {
      qfile_set_dirty_page (thread_p, prev_page_p, FREE, list_id_p->tfile_vfid);
    }

  return new_page_p;
}

static int
qfile_allocate_new_page_if_need (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, PAGE_PTR * page_p,
				 int tuple_length, bool is_ovf_page)
{
  PAGE_PTR new_page_p;

  if (qfile_is_first_tuple (list_id_p) || qfile_is_last_page_full (list_id_p, tuple_length, is_ovf_page))
    {
      new_page_p = qfile_allocate_new_page (thread_p, list_id_p, *page_p, is_ovf_page);
      if (new_page_p == NULL)
	{
	  return ER_FAILED;
	}

      *page_p = new_page_p;
    }

  if (page_p)
    {
      if (*page_p)
	{
	  QFILE_PUT_TUPLE_COUNT (*page_p, QFILE_GET_TUPLE_COUNT (*page_p) + 1);
	  QFILE_PUT_LAST_TUPLE_OFFSET (*page_p, list_id_p->last_offset);

	  return NO_ERROR;
	}
    }

  return ER_FAILED;
}

static void
qfile_add_tuple_to_list_id (QFILE_LIST_ID * list_id_p, PAGE_PTR page_p, int tuple_length, int written_tuple_length)
{
  if (QFILE_LIST_IS_BACKWARD (list_id_p))
    {
      /* prev_len exists only in the header of a backward capable list */
      QFILE_PUT_PREV_TUPLE_LENGTH (page_p, list_id_p->lasttpl_len);
    }

  list_id_p->tuple_cnt++;
  list_id_p->lasttpl_len = tuple_length;
  list_id_p->last_offset += written_tuple_length;
  assert (list_id_p->last_offset <= DB_PAGESIZE);
}

/*
 * qfile_tuple_copy_bytes () - copy n bytes of the tuple as it would look with dst_hdr_size, starting at dst offset off.
 *   The two header sizes only shift the bitmap/values block by (dst_hdr - src_hdr) bytes: data_offset = ALIGN4 (hdr +
 *   bitmap) differs by exactly that amount, so everything after the header is copied verbatim.
 */
static void
qfile_tuple_copy_bytes (char *dst, const QFILE_TUPLE src, int src_hdr_size, int dst_hdr_size, int dst_len, int off,
			int n)
{
  int i = off;

  if (i < dst_hdr_size)
    {
      /* header: the rewritten length word, then the (unset) prev_len slot */
      char hdr[QFILE_TUPLE_HDR_SIZE_BACKWARD];
      int m = MIN (dst_hdr_size - i, n);

      QFILE_PUT_TUPLE_LENGTH (hdr, dst_len, QFILE_GET_TUPLE_HAS_NULL (src));
      memset (hdr + 4, 0, sizeof (hdr) - 4);
      memcpy (dst, hdr + i, m);
      dst += m;
      i += m;
      n -= m;
    }
  if (n > 0)
    {
      memcpy (dst, src + src_hdr_size + (i - dst_hdr_size), n);
    }
}

/*
 * qfile_add_tuple_to_list_from () - append a tuple copied from a list with a possibly different header size
 *   return: int (NO_ERROR or ER_FAILED)
 *   list_id(in): List File Identifier
 *   tpl(in): tuple to be added (page resident or private buffer)
 *   src_hdr_size(in): type_list.hdr_size of the list the tuple came from
 */
int
qfile_add_tuple_to_list_from (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, QFILE_TUPLE tuple, int src_hdr_size)
{
  PAGE_PTR cur_page_p, new_page_p, prev_page_p;
  int tuple_length, dst_hdr_size;
  char *page_p;
  int offset, tuple_page_size;

  if (list_id_p == NULL)
    {
      return ER_FAILED;
    }

  QFILE_CHECK_LIST_FILE_IS_CLOSED (list_id_p);

  dst_hdr_size = list_id_p->type_list.hdr_size;
  assert (src_hdr_size == QFILE_TUPLE_HDR_SIZE_FORWARD || src_hdr_size == QFILE_TUPLE_HDR_SIZE_BACKWARD);
  assert (dst_hdr_size == QFILE_TUPLE_HDR_SIZE_FORWARD || dst_hdr_size == QFILE_TUPLE_HDR_SIZE_BACKWARD);

  cur_page_p = list_id_p->last_pgptr;
  tuple_length = QFILE_GET_TUPLE_LENGTH (tuple) + (dst_hdr_size - src_hdr_size);

  if (qfile_allocate_new_page_if_need (thread_p, list_id_p, &cur_page_p, tuple_length, false) != NO_ERROR)
    {
      return ER_FAILED;
    }

  page_p = (char *) cur_page_p + list_id_p->last_offset;
  tuple_page_size = MIN (tuple_length, qfile_Max_tuple_page_size);
  assert ((list_id_p->last_offset + tuple_page_size) <= DB_PAGESIZE);
  if (src_hdr_size == dst_hdr_size)
    {
      memcpy (page_p, tuple, tuple_page_size);
    }
  else
    {
      qfile_tuple_copy_bytes (page_p, tuple, src_hdr_size, dst_hdr_size, tuple_length, 0, tuple_page_size);
    }

#if !defined(NDEBUG)
  qfile_type_list_note_tuple (&list_id_p->type_list, tuple, src_hdr_size);
#endif
  qfile_add_tuple_to_list_id (list_id_p, page_p, tuple_length, tuple_page_size);

  prev_page_p = cur_page_p;
  for (offset = tuple_page_size; offset < tuple_length; offset += tuple_page_size)
    {
      new_page_p =
	qfile_allocate_new_ovf_page (thread_p, list_id_p, cur_page_p, prev_page_p, tuple_length, offset,
				     &tuple_page_size);
      if (new_page_p == NULL)
	{
	  if (prev_page_p != cur_page_p)
	    {
	      qfile_set_dirty_page (thread_p, prev_page_p, FREE, list_id_p->tfile_vfid);
	    }
	  return ER_FAILED;
	}

      if (src_hdr_size == dst_hdr_size)
	{
	  memcpy ((char *) new_page_p + QFILE_PAGE_HEADER_SIZE, (char *) tuple + offset, tuple_page_size);
	}
      else
	{
	  qfile_tuple_copy_bytes ((char *) new_page_p + QFILE_PAGE_HEADER_SIZE, tuple, src_hdr_size, dst_hdr_size,
				  tuple_length, offset, tuple_page_size);
	}

      prev_page_p = new_page_p;
    }

  if (prev_page_p != cur_page_p)
    {
      QFILE_PUT_OVERFLOW_VPID_NULL (prev_page_p);
      qfile_set_dirty_page (thread_p, prev_page_p, FREE, list_id_p->tfile_vfid);
    }

  qfile_set_dirty_page (thread_p, cur_page_p, DONT_FREE, list_id_p->tfile_vfid);

  return NO_ERROR;
}

/*
 * qfile_add_tuple_to_list () - The given tuple is added to the end of the list file
 *   return: int (NO_ERROR or ER_FAILED)
 *   list_id(in): List File Identifier
 * 	 tpl(in): Tuple to be added, laid out for this list (assembled with its type_list, or copied from a list with
 * 	          the same header size; otherwise use qfile_add_tuple_to_list_from)
 *
 */
int
qfile_add_tuple_to_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, QFILE_TUPLE tuple)
{
  if (list_id_p == NULL)
    {
      return ER_FAILED;
    }
  return qfile_add_tuple_to_list_from (thread_p, list_id_p, tuple, list_id_p->type_list.hdr_size);
}

/*
 * qfile_tpl_descr_col_src () - the column source array staged in a list's tuple descriptor, grown to n entries.
 *   return: array of at least n QFILE_TUPLE_COL_SRC (owned by the list, freed by qfile_clear_list_id), or NULL
 */
QFILE_TUPLE_COL_SRC *
qfile_tpl_descr_col_src (QFILE_TUPLE_DESCRIPTOR * tuple_descr_p, int n)
{
  if (tuple_descr_p->col_src_cap < n)
    {
#if defined (SERVER_MODE)
      if (tuple_descr_p->heap_id == 0)
	{
	  tuple_descr_p->heap_id = shmem_get_heap_id_unlimited (SHMEM_ID_LIST_CACHE);
	}
      QFILE_TUPLE_COL_SRC *src = (QFILE_TUPLE_COL_SRC *) memseg_realloc (tuple_descr_p->heap_id, tuple_descr_p->col_src,
									 n * sizeof (QFILE_TUPLE_COL_SRC));
#else
      QFILE_TUPLE_COL_SRC *src =
	(QFILE_TUPLE_COL_SRC *) realloc (tuple_descr_p->col_src, n * sizeof (QFILE_TUPLE_COL_SRC));
#endif

      if (src == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, n * sizeof (QFILE_TUPLE_COL_SRC));
	  return NULL;
	}
      tuple_descr_p->col_src = src;
      tuple_descr_p->col_src_cap = n;
    }
  tuple_descr_p->col_src_cnt = n;

  return tuple_descr_p->col_src;
}

/*
 * qfile_tpl_descr_alloc_values () - allocate the T_NORMAL staging arrays of a tuple descriptor: f_valp[n] followed
 *   by f_len[n] in one block, so qfile_tpl_descr_free () releases both.
 *   return: NO_ERROR or ER_FAILED (ER_OUT_OF_VIRTUAL_MEMORY set)
 */
int
qfile_tpl_descr_alloc_values (QFILE_TUPLE_DESCRIPTOR * tuple_descr_p, int n)
{
  size_t size = (size_t) n * (sizeof (DB_VALUE *) + sizeof (int));

  assert (n > 0 && tuple_descr_p->f_valp == NULL);

#if defined (SERVER_MODE)
  if (tuple_descr_p->heap_id == 0)
    {
      tuple_descr_p->heap_id = shmem_get_heap_id_unlimited (SHMEM_ID_LIST_CACHE);
    }
  tuple_descr_p->f_valp = (DB_VALUE **) memseg_alloc (tuple_descr_p->heap_id, size);
#else
  tuple_descr_p->f_valp = (DB_VALUE **) malloc (size);
#endif
  if (tuple_descr_p->f_valp == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return ER_FAILED;
    }
  tuple_descr_p->f_len = (int *) (tuple_descr_p->f_valp + n);
  return NO_ERROR;
}

void
qfile_tpl_descr_free (QFILE_TUPLE_DESCRIPTOR * tuple_descr_p)
{
  if (tuple_descr_p == NULL)
    {
      return;
    }
#if defined (SERVER_MODE)
#if !defined (NDEBUG)
  assert (tuple_descr_p->heap_id == 0 || workmem_thread_heap_owned_by_self (tuple_descr_p->heap_id));
#endif
  if (tuple_descr_p->f_valp != NULL)
    {
      (void) memseg_free (tuple_descr_p->heap_id, tuple_descr_p->f_valp);
    }
  if (tuple_descr_p->col_src != NULL)
    {
      (void) memseg_free (tuple_descr_p->heap_id, tuple_descr_p->col_src);
    }
#else
  free_and_init (tuple_descr_p->f_valp);
  free_and_init (tuple_descr_p->col_src);
#endif
  tuple_descr_p->f_valp = NULL;
  tuple_descr_p->f_len = NULL;
  tuple_descr_p->col_src = NULL;
  tuple_descr_p->col_src_cap = 0;
  tuple_descr_p->col_src_cnt = 0;
  tuple_descr_p->heap_id = 0;
}

/*
 * qfile_save_tuple () - assembler fill pass over the tuple staged in the descriptor.
 *   return: NO_ERROR or ER_FAILED
 *   type_list(in): layout descriptor of the destination list
 *   out(in): list page slot or private buffer of at least size bytes
 *   size(in): tuple_descr_p->tpl_size as measured by the size pass
 */
int
qfile_save_tuple (const QFILE_TUPLE_VALUE_TYPE_LIST * type_list, QFILE_TUPLE_DESCRIPTOR * tuple_descr_p,
		  QFILE_TUPLE_TYPE tuple_type, char *out, int size)
{
  switch (tuple_type)
    {
    case T_NORMAL:
      return qfile_tuple_fill_from_values (type_list, tuple_descr_p->f_valp, tuple_descr_p->f_len, tuple_descr_p->f_cnt,
					   out, size, tuple_descr_p->has_null);

    case T_COL_SRC:
      return qfile_tuple_fill (type_list, tuple_descr_p->col_src, tuple_descr_p->col_src_cnt, out, size,
			       tuple_descr_p->has_null);

    default:
      assert (false);
      return ER_FAILED;
    }
}

/*
 * qfile_generate_tuple_into_list () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   list_id(in/out): List File Identifier
 *   tpl_type(in): tuple descriptor type
 * 		   - single bound field tuple or multi field tuple
 *
 */
int
qfile_generate_tuple_into_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, QFILE_TUPLE_TYPE tuple_type)
{
  QFILE_TUPLE_DESCRIPTOR *tuple_descr_p;
  PAGE_PTR cur_page_p;
  int tuple_length;
  char *page_p;

  if (list_id_p == NULL)
    {
      return ER_FAILED;
    }

  QFILE_CHECK_LIST_FILE_IS_CLOSED (list_id_p);

  cur_page_p = list_id_p->last_pgptr;
  tuple_descr_p = &(list_id_p->tpl_descr);
  tuple_length = tuple_descr_p->tpl_size;

  assert (tuple_length <= qfile_Max_tuple_page_size);

  if (qfile_allocate_new_page_if_need (thread_p, list_id_p, &cur_page_p, tuple_length, false) != NO_ERROR)
    {
      return ER_FAILED;
    }

  page_p = (char *) cur_page_p + list_id_p->last_offset;
  if (qfile_save_tuple (&list_id_p->type_list, tuple_descr_p, tuple_type, page_p, tuple_length) != NO_ERROR)
    {
      return ER_FAILED;
    }

  assert ((page_p + tuple_length - cur_page_p) <= DB_PAGESIZE);

#if !defined(NDEBUG)
  qfile_type_list_note_tuple (&list_id_p->type_list, page_p, list_id_p->type_list.hdr_size);
#endif
  qfile_add_tuple_to_list_id (list_id_p, page_p, tuple_length, tuple_length);

  qfile_set_dirty_page (thread_p, cur_page_p, DONT_FREE, list_id_p->tfile_vfid);
  return NO_ERROR;
}

/*
 * qfile_add_col_src_tuple_to_list () - assemble the n column sources staged in list_id_p->tpl_descr.col_src into one
 *   tuple and append it to the list: page resident when it fits, private buffer + qfile_add_tuple_to_list otherwise.
 *   return: int (NO_ERROR or ER_FAILED)
 */
int
qfile_add_col_src_tuple_to_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, int n)
{
  QFILE_TUPLE_DESCRIPTOR *tuple_descr_p = &list_id_p->tpl_descr;
  char *tuple_p;
  int size;

  assert (tuple_descr_p->col_src != NULL && tuple_descr_p->col_src_cap >= n);
  tuple_descr_p->col_src_cnt = n;

  size = qfile_tuple_size (&list_id_p->type_list, tuple_descr_p->col_src, n, &tuple_descr_p->has_null);
  if (size < 0)
    {
      return ER_FAILED;
    }
  tuple_descr_p->tpl_size = size;

  if (size < QFILE_MAX_TUPLE_SIZE_IN_PAGE)
    {
      return qfile_generate_tuple_into_list (thread_p, list_id_p, T_COL_SRC);
    }

  /* BIG tuple: assemble in a private buffer and let qfile_add_tuple_to_list split it over overflow pages */
  tuple_p = (char *) db_private_alloc (thread_p, size);
  if (tuple_p == NULL)
    {
      return ER_FAILED;
    }
  if (qfile_tuple_fill (&list_id_p->type_list, tuple_descr_p->col_src, n, tuple_p, size, tuple_descr_p->has_null)
      != NO_ERROR || qfile_add_tuple_to_list (thread_p, list_id_p, tuple_p) != NO_ERROR)
    {
      db_private_free_and_init (thread_p, tuple_p);
      return ER_FAILED;
    }
  db_private_free_and_init (thread_p, tuple_p);

  return NO_ERROR;
}

/*
 * qfile_add_values_tuple_to_list () - append a tuple made of n DB_VALUEs (analytic group/value headers,
 *   RETURN_GENERATED_KEYS).
 *   return: int (NO_ERROR or ER_FAILED)
 */
int
qfile_add_values_tuple_to_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, DB_VALUE ** vals, int n)
{
  QFILE_TUPLE_COL_SRC *src = qfile_tpl_descr_col_src (&list_id_p->tpl_descr, n);
  int i;

  if (src == NULL)
    {
      return ER_FAILED;
    }
  for (i = 0; i < n; i++)
    {
      qfile_col_src_set_value (&src[i], vals[i]);
    }

  return qfile_add_col_src_tuple_to_list (thread_p, list_id_p, n);
}

/*
 * qfile_merge_tuple_add_list () - merge the ls_pos_cnt columns merge_info_p picks from the outer/inner tuple slots
 *   into one tuple of list_id_p (merge join, hash join). A NULL slot contributes NULL columns (outer joins).
 *   return: int (NO_ERROR or ER_FAILED)
 *   big_rec(in/out): caller-owned buffer reused for tuples that do not fit in a page
 *
 * One deform of each input through the slot cache, one size pass, one fill.
 */
int
qfile_merge_tuple_add_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, QFILE_TUPLE_RECORD * outer_rec,
			    QFILE_TUPLE_RECORD * inner_rec, QFILE_LIST_MERGE_INFO * merge_info_p,
			    QFILE_TUPLE_RECORD * big_rec)
{
  QFILE_TUPLE_DESCRIPTOR *tuple_descr_p = &list_id_p->tpl_descr;
  QFILE_TUPLE_COL_SRC *src;
  QFILE_TUPLE_RECORD *rec;
  const char *body;
  DB_VALUE hash_key;		/* src[] points to it until the tuple is written below the loop */
  int n = merge_info_p->ls_pos_cnt;
  int i, len, size;
  bool is_null;

  src = qfile_tpl_descr_col_src (tuple_descr_p, n);
  if (src == NULL)
    {
      return ER_FAILED;
    }

  i = 0;
  if (n > 0 && merge_info_p->ls_pos_list[0] == QFILE_RESERVED_HASH_KEY_POS)
    {
      db_make_int (&hash_key, -1);
      qfile_col_src_set_value (&src[0], &hash_key);
      i = 1;
    }

  for (; i < n; i++)
    {
      assert (merge_info_p->ls_pos_list[i] != QFILE_RESERVED_HASH_KEY_POS);

      rec = (merge_info_p->ls_outer_inner_list[i] == QFILE_OUTER_LIST) ? outer_rec : inner_rec;
      if (rec != NULL)
	{
	  body = qfile_slot_get_column_data (rec, merge_info_p->ls_pos_list[i], &len, &is_null);
	  qfile_col_src_set_raw (&src[i], body, len, is_null);
	}
      else
	{
	  qfile_col_src_set_raw (&src[i], NULL, 0, true);
	}
    }

  size = qfile_tuple_size (&list_id_p->type_list, src, n, &tuple_descr_p->has_null);
  if (size < 0)
    {
      return ER_FAILED;
    }
  tuple_descr_p->tpl_size = size;

  if (size < QFILE_MAX_TUPLE_SIZE_IN_PAGE)
    {
      return qfile_generate_tuple_into_list (thread_p, list_id_p, T_COL_SRC);
    }

  /* BIG tuple: assemble in the caller's buffer, grown in page multiples */
  if (big_rec->size < size)
    {
      if (qfile_reallocate_tuple (big_rec, CEIL_PTVDIV (size, DB_PAGESIZE) * DB_PAGESIZE) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  if (qfile_tuple_fill (&list_id_p->type_list, src, n, big_rec->tpl, size, tuple_descr_p->has_null) != NO_ERROR)
    {
      return ER_FAILED;
    }

  return qfile_add_tuple_to_list (thread_p, list_id_p, big_rec->tpl);
}

/*
 * qfile_add_overflow_tuple_to_list () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   list_id(in/out): List File Identifier
 *   ovfl_tpl_pg(in): First page of the overflow tuple to be added
 *   input_list_id(in):
 *
 * Note: The indicated overflow tuple is added to the end of the list
 *              file. The given page contains the initial portion of the
 *              tuple and the rest of the tuple is formed from following
 *              overflow pages.
 *
 * Note: This routine is a specific routine of qfile_add_tuple_to_list used by list file
 *       sorting mechanism.
 */
int
qfile_add_overflow_tuple_to_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, PAGE_PTR ovf_tuple_page_p,
				  QFILE_LIST_ID * input_list_id_p)
{
  PAGE_PTR cur_page_p, new_page_p = NULL, prev_page_p, ovf_page_p;
  int tuple_length;
  char *page_p;
  int offset, tuple_page_size;
  QFILE_TUPLE tuple;
  VPID ovf_vpid;

  QFILE_CHECK_LIST_FILE_IS_CLOSED (list_id_p);

  tuple = (char *) ovf_tuple_page_p + QFILE_PAGE_HEADER_SIZE;
  cur_page_p = list_id_p->last_pgptr;
  tuple_length = QFILE_GET_TUPLE_LENGTH (tuple);

  if (qfile_allocate_new_page_if_need (thread_p, list_id_p, &cur_page_p, tuple_length, true) != NO_ERROR)
    {
      return ER_FAILED;
    }

  page_p = (char *) cur_page_p + list_id_p->last_offset;
  tuple_page_size = MIN (tuple_length, qfile_Max_tuple_page_size);
  memcpy (page_p, tuple, tuple_page_size);

#if !defined(NDEBUG)
  /* The source's bitmap may span overflow pages; inherit its used layouts instead of reading past this page. */
  qfile_type_list_merge_bound_values (&list_id_p->type_list, &input_list_id_p->type_list);
#endif
  qfile_add_tuple_to_list_id (list_id_p, page_p, tuple_length, tuple_page_size);

  prev_page_p = cur_page_p;
  QFILE_GET_OVERFLOW_VPID (&ovf_vpid, ovf_tuple_page_p);

  for (offset = tuple_page_size; offset < tuple_length; offset += tuple_page_size)
    {
      ovf_page_p = qmgr_get_old_page (thread_p, &ovf_vpid, input_list_id_p->tfile_vfid);
      if (ovf_page_p == NULL)
	{
	  if (new_page_p)
	    {
	      qfile_set_dirty_page (thread_p, new_page_p, FREE, list_id_p->tfile_vfid);
	    }
	  return ER_FAILED;
	}

      QFILE_GET_OVERFLOW_VPID (&ovf_vpid, ovf_page_p);

      new_page_p =
	qfile_allocate_new_ovf_page (thread_p, list_id_p, cur_page_p, prev_page_p, tuple_length, offset,
				     &tuple_page_size);
      if (new_page_p == NULL)
	{
	  if (prev_page_p != cur_page_p)
	    {
	      qfile_set_dirty_page (thread_p, prev_page_p, FREE, list_id_p->tfile_vfid);
	    }
	  qmgr_free_old_page_and_init (thread_p, ovf_page_p, input_list_id_p->tfile_vfid);
	  return ER_FAILED;
	}

      memcpy ((char *) new_page_p + QFILE_PAGE_HEADER_SIZE, (char *) ovf_page_p + QFILE_PAGE_HEADER_SIZE,
	      tuple_page_size);

      qmgr_free_old_page_and_init (thread_p, ovf_page_p, input_list_id_p->tfile_vfid);
      prev_page_p = new_page_p;
    }

  if (prev_page_p != cur_page_p)
    {
      QFILE_PUT_OVERFLOW_VPID_NULL (prev_page_p);
      qfile_set_dirty_page (thread_p, prev_page_p, FREE, list_id_p->tfile_vfid);
    }

  qfile_set_dirty_page (thread_p, cur_page_p, DONT_FREE, list_id_p->tfile_vfid);
  return NO_ERROR;
}

/*
 * qfile_get_first_page () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   list_id(in): List File Identifier
 */
int
qfile_get_first_page (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p)
{
  PAGE_PTR new_page_p;
  VPID new_vpid;

  if (list_id_p->tfile_vfid == NULL)
    {
      list_id_p->tfile_vfid = qmgr_create_new_temp_file (thread_p, list_id_p->query_id, TEMP_FILE_MEMBUF_NORMAL);
      if (list_id_p->tfile_vfid == NULL)
	{
	  return ER_FAILED;
	}
    }

  new_page_p = qmgr_get_new_page (thread_p, &new_vpid, list_id_p->tfile_vfid);
  if (new_page_p == NULL)
    {
      return ER_FAILED;
    }

  list_id_p->page_cnt++;

  QFILE_PUT_TUPLE_COUNT (new_page_p, 0);
  QFILE_PUT_PREV_VPID (new_page_p, &list_id_p->last_vpid);
  LS_PUT_NEXT_VPID (new_page_p);

  QFILE_COPY_VPID (&list_id_p->first_vpid, &new_vpid);
  QFILE_COPY_VPID (&list_id_p->last_vpid, &new_vpid);

  list_id_p->last_pgptr = new_page_p;
  list_id_p->last_offset = QFILE_PAGE_HEADER_SIZE;
  QFILE_PUT_OVERFLOW_VPID_NULL (new_page_p);

  list_id_p->lasttpl_len = 0;
  list_id_p->last_offset += ((0 + list_id_p->last_offset > DB_PAGESIZE) ? DB_PAGESIZE : 0);

  qfile_set_dirty_page (thread_p, new_page_p, DONT_FREE, list_id_p->tfile_vfid);
  return NO_ERROR;
}

/*
 * qfile_destroy_list () -
 *   return: int
 *   list_id(in): List File Identifier
 *
 * Note: All the pages of the list file are deallocated from the query
 *              file, the memory areas for the list file identifier are freed
 *              and the number of pages deallocated is returned. This routine
 *              is basically called for temporarily created list files.
 */
void
qfile_destroy_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p)
{
  if (list_id_p)
    {
      if (list_id_p->tfile_vfid)
	{
	  qmgr_free_list_temp_file (thread_p, list_id_p->query_id, list_id_p->tfile_vfid);
	}
      else
	{
	  /* because qmgr_free_list_temp_file() destroy only FILE_TEMP file */
	  if (!VFID_ISNULL (&list_id_p->temp_vfid))
	    {
	      file_temp_retire (thread_p, &list_id_p->temp_vfid);
	    }
	}

      if (list_id_p->dependent_list_id != NULL)
	{
	  qfile_destroy_list (thread_p, list_id_p->dependent_list_id);
	  QFILE_FREE_AND_INIT_LIST_ID (list_id_p->dependent_list_id);
	}

      qfile_clear_list_id (list_id_p);
    }
}

/*
 * xqfile_get_list_file_page () -
 *   return: NO_ERROR or ER_ code
 *   query_id(in):
 *   volid(in): List file page volume identifier
 *   pageid(in): List file page identifier
 *   page_bufp(out): Buffer to contain list file page content
 *   page_sizep(out):
 *
 * Note: This routine is basically called by the C/S communication
 *              routines to fetch and copy the indicated list file page to
 *              the buffer area. The area pointed by the buffer must have
 *              been allocated by the caller and should be big enough to
 *              store a list file page.
 */
int
xqfile_get_list_file_page (THREAD_ENTRY * thread_p, QUERY_ID query_id, VOLID vol_id, PAGEID page_id, char *page_buf_p,
			   int *page_size_p)
{
  QMGR_QUERY_ENTRY *query_entry_p = NULL;
  QFILE_LIST_ID *list_id_p;
  QMGR_TEMP_FILE *tfile_vfid_p;
  VPID vpid, next_vpid;
  PAGE_PTR page_p;
  int one_page_size = DB_PAGESIZE;
  int tran_index;

  assert (NULL_PAGEID < page_id);
  VPID_SET (&vpid, vol_id, page_id);

  *page_size_p = 0;

  if (query_id == NULL_QUERY_ID)
    {
      assert (false);
      return ER_QPROC_UNKNOWN_QUERYID;
    }
  else if (query_id >= SHRT_MAX)
    {
      tfile_vfid_p = (QMGR_TEMP_FILE *) query_id;
      goto get_page;
    }
  else
    {
      tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

      query_entry_p = qmgr_get_query_entry (thread_p, query_id, tran_index);
      if (query_entry_p == NULL)
	{
	  return ER_QPROC_UNKNOWN_QUERYID;
	}

      assert (query_entry_p->errid == NO_ERROR);
      assert (query_entry_p->query_status == QUERY_COMPLETED);

      if (query_entry_p->list_id == NULL)
	{
	  assert (query_entry_p->list_id != NULL);
	  *page_size_p = 0;
	  return NO_ERROR;
	}

      assert (NULL_PAGEID < query_entry_p->list_id->first_vpid.pageid);

      /* unexpected no result */
      if (vol_id == NULL_VOLID && page_id == NULL_PAGEID)
	{
	  assert (vol_id != NULL_VOLID || page_id != NULL_PAGEID);
	  *page_size_p = 0;
	  return NO_ERROR;
	}

      list_id_p = query_entry_p->list_id;
      tfile_vfid_p = list_id_p->tfile_vfid;
    }

get_page:
  /* append pages until a network page is full */
  while ((*page_size_p + DB_PAGESIZE) <= IO_MAX_PAGE_SIZE)
    {
      page_p = qmgr_get_old_page_read_only (thread_p, &vpid, tfile_vfid_p);
      if (page_p == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}

      /* find next page to append */
      QFILE_GET_OVERFLOW_VPID (&next_vpid, page_p);
      if (next_vpid.pageid == NULL_PAGEID)
	{
	  QFILE_GET_NEXT_VPID (&next_vpid, page_p);
	}

      assert (next_vpid.pageid != NULL_PAGEID_IN_PROGRESS);

      if (QFILE_GET_TUPLE_COUNT (page_p) == QFILE_OVERFLOW_TUPLE_COUNT_FLAG
	  || QFILE_GET_OVERFLOW_PAGE_ID (page_p) != NULL_PAGEID)
	{
	  one_page_size = DB_PAGESIZE;
	}
      else
	{
	  one_page_size = (QFILE_GET_LAST_TUPLE_OFFSET (page_p)
			   + QFILE_GET_TUPLE_LENGTH (page_p + QFILE_GET_LAST_TUPLE_OFFSET (page_p)));
	  if (one_page_size < QFILE_PAGE_HEADER_SIZE)
	    {
	      one_page_size = QFILE_PAGE_HEADER_SIZE;
	    }

	  if (one_page_size > DB_PAGESIZE)
	    {
	      one_page_size = DB_PAGESIZE;
	    }
	}

      memcpy ((page_buf_p + *page_size_p), page_p, one_page_size);
      qmgr_free_old_page_and_init (thread_p, page_p, tfile_vfid_p);

      *page_size_p += DB_PAGESIZE;

      /* next page to append does not exists, stop appending */
      if (next_vpid.pageid == NULL_PAGEID)
	{
	  break;
	}

      vpid = next_vpid;
    }

  *page_size_p += one_page_size - DB_PAGESIZE;

  return NO_ERROR;
}

/*
 * qfile_compare_tuple_helper () -
 *   return:
 *   lhs(in):
 *   rhs(in):
 *   types(in):
 */
static int
qfile_compare_tuple_helper (QFILE_TUPLE_RECORD * lhs, QFILE_TUPLE_RECORD * rhs, QFILE_TUPLE_VALUE_TYPE_LIST * types,
			    int *cmp)
{
  int i, result;

  for (i = 0; i < types->type_cnt; i++)
    {
      result = qfile_compare_tuple_values (lhs, rhs, i, types->domp[i], cmp);
      if (result != NO_ERROR)
	{
	  return result;
	}

      if (*cmp != 0)
	{
	  return NO_ERROR;
	}
    }

  *cmp = 0;
  return NO_ERROR;
}

/*
 * qfile_advance_single () -
 *   return:
 *   next_scan(in):
 *   next_tpl(in):
 *   last_scan(in):
 *   last_tpl(in):
 *   types(in):
 */
static SCAN_CODE
qfile_advance_single (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * next_scan_p, QFILE_TUPLE_RECORD * next_tuple_p,
		      QFILE_LIST_SCAN_ID * last_scan_p, QFILE_TUPLE_RECORD * last_tuple_p,
		      QFILE_TUPLE_VALUE_TYPE_LIST * types)
{
  if (next_scan_p == NULL)
    {
      return S_END;
    }

  return qfile_scan_list_next (thread_p, next_scan_p, next_tuple_p, PEEK);
}

/*
 * qfile_advance_group () -
 *   return:
 *   next_scan(in/out):
 *   next_tpl(out):
 *   last_scan(in/out):
 *   last_tpl(out):
 *   types(in):
 */
static SCAN_CODE
qfile_advance_group (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * next_scan_p, QFILE_TUPLE_RECORD * next_tuple_p,
		     QFILE_LIST_SCAN_ID * last_scan_p, QFILE_TUPLE_RECORD * last_tuple_p,
		     QFILE_TUPLE_VALUE_TYPE_LIST * types)
{
  SCAN_CODE status;
  int error_code = NO_ERROR, cmp;

  if (next_scan_p == NULL)
    {
      return S_END;
    }

  status = S_SUCCESS;

  switch (last_scan_p->position)
    {
    case S_BEFORE:
      status = qfile_scan_list_next (thread_p, next_scan_p, next_tuple_p, PEEK);
      break;

    case S_ON:
      do
	{
	  status = qfile_scan_list_next (thread_p, next_scan_p, next_tuple_p, PEEK);
	  if (status != S_SUCCESS)
	    {
	      break;
	    }

	  error_code = qfile_compare_tuple_helper (last_tuple_p, next_tuple_p, types, &cmp);
	}
      while (error_code == NO_ERROR && cmp == 0);
      if (error_code != NO_ERROR)
	{
	  status = S_ERROR;
	}
      break;

    case S_AFTER:
    default:
      status = S_END;
      break;
    }

  if (status == S_SUCCESS)
    {
      QFILE_TUPLE_POSITION next_pos;

      qfile_save_current_scan_tuple_position (next_scan_p, &next_pos);
      status = qfile_jump_scan_tuple_position (thread_p, last_scan_p, &next_pos, last_tuple_p, PEEK);
    }

  return status;
}

/*
 * qfile_add_one_tuple () -
 *   return:
 *   dst(in/out):
 *   lhs(in):
 *   rhs(in):
 */
static int
qfile_add_one_tuple (THREAD_ENTRY * thread_p, QFILE_LIST_ID * dest_list_p, QFILE_TUPLE lhs, int lhs_hdr,
		     QFILE_TUPLE rhs, int rhs_hdr)
{
  return qfile_add_tuple_to_list_from (thread_p, dest_list_p, lhs, lhs_hdr);
}

/*
 * qfile_add_two_tuple () -
 *   return:
 *   dst(in):
 *   lhs(in):
 *   rhs(in):
 */
static int
qfile_add_two_tuple (THREAD_ENTRY * thread_p, QFILE_LIST_ID * dest_list_p, QFILE_TUPLE lhs, int lhs_hdr,
		     QFILE_TUPLE rhs, int rhs_hdr)
{
  int error;

  error = qfile_add_tuple_to_list_from (thread_p, dest_list_p, lhs, lhs_hdr);
  if (error == NO_ERROR)
    {
      error = qfile_add_tuple_to_list_from (thread_p, dest_list_p, rhs, rhs_hdr);
    }

  return error;
}

static int
qfile_advance (THREAD_ENTRY * thread_p, ADVANCE_FUCTION advance_func, QFILE_TUPLE_RECORD * side_p,
	       QFILE_TUPLE_RECORD * last_side_p, QFILE_LIST_SCAN_ID * scan_p, QFILE_LIST_SCAN_ID * last_scan_p,
	       QFILE_LIST_ID * side_file_p, int *have_side_p)
{
  SCAN_CODE scan_result;

  scan_result = (*advance_func) (thread_p, scan_p, side_p, last_scan_p, last_side_p, &side_file_p->type_list);
  switch (scan_result)
    {
    case S_SUCCESS:
      *have_side_p = 1;
      break;
    case S_END:
      *have_side_p = 0;
      break;
    default:
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * qfile_make_deferred_file () - make the temporary file of a list opened with QFILE_FLAG_DEFER_FILE
 *   return: NO_ERROR, or ER_code
 *   list_id(in/out): the list, which has no tuple and no file yet
 *   flag(in): QFILE_FLAG_USE_KEY_BUFFER for a key buffer, 0 for the usual memory buffer
 */
int
qfile_make_deferred_file (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, int flag)
{
  assert (list_id->tfile_vfid == NULL && list_id->tuple_cnt == 0 && list_id->last_pgptr == NULL);

  list_id->tfile_vfid =
    qmgr_create_new_temp_file (thread_p, list_id->query_id,
			       QFILE_IS_FLAG_SET (flag, QFILE_FLAG_USE_KEY_BUFFER) ? TEMP_FILE_MEMBUF_KEY_BUFFER
			       : TEMP_FILE_MEMBUF_NORMAL);
  if (list_id->tfile_vfid == NULL)
    {
      int error;

      ASSERT_ERROR_AND_SET (error);
      return error;
    }
  VFID_COPY (&list_id->temp_vfid, &list_id->tfile_vfid->temp_vfid);
#if defined (SERVER_MODE)
  if (list_id->tfile_vfid->qctx != NULL && list_id->tpl_descr.f_valp == NULL && list_id->tpl_descr.col_src == NULL)
    {
      list_id->tpl_descr.heap_id = workmem_qctx_to_heap_id (list_id->tfile_vfid->qctx);
    }
#endif
  return NO_ERROR;
}

/*
 * qfile_combine_two_list () -
 *   return: QFILE_LIST_ID *, or NULL
 *   lhs_file(in): pointer to a QFILE_LIST_ID for one of the input files
 *   rhs_file(in): pointer to a QFILE_LIST_ID for the other input file, or NULL
 *   flag(in): {QFILE_FLAG_UNION, QFILE_FLAG_DIFFERENCE, QFILE_FLAG_INTERSECT,
 *             QFILE_FLAG_ALL, QFILE_FLAG_DISTINCT}
 *             the kind of combination desired (union, diff, or intersect) and
 *             whether to do 'all' or 'distinct'
 *
 */
QFILE_LIST_ID *
qfile_combine_two_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * lhs_file_p, QFILE_LIST_ID * rhs_file_p, int flag)
{
  QFILE_LIST_ID *dest_list_id_p = NULL;
  QFILE_LIST_SCAN_ID lhs_scan_id, rhs_scan_id, last_lhs_scan_id, last_rhs_scan_id;
  QFILE_LIST_SCAN_ID *lhs_scan_p = NULL, *rhs_scan_p = NULL;
  QFILE_LIST_SCAN_ID *last_lhs_scan_p = NULL, *last_rhs_scan_p = NULL;
  int have_lhs = 0, have_rhs = 0, cmp;
  QFILE_TUPLE_RECORD lhs = QFILE_TUPLE_RECORD_INITIALIZER;
  QFILE_TUPLE_RECORD rhs = QFILE_TUPLE_RECORD_INITIALIZER;
  QFILE_TUPLE_RECORD last_lhs = QFILE_TUPLE_RECORD_INITIALIZER;
  QFILE_TUPLE_RECORD last_rhs = QFILE_TUPLE_RECORD_INITIALIZER;
  QUERY_OPTIONS distinct_or_all;

  ADVANCE_FUCTION advance_func;
  /* the source lists may differ from the destination in tuple header size: every append carries its source's */
  int (*act_left_func) (THREAD_ENTRY * thread_p, QFILE_LIST_ID *, QFILE_TUPLE, int);
  int (*act_right_func) (THREAD_ENTRY * thread_p, QFILE_LIST_ID *, QFILE_TUPLE, int);
  int (*act_both_func) (THREAD_ENTRY * thread_p, QFILE_LIST_ID *, QFILE_TUPLE, int, QFILE_TUPLE, int);
  int lhs_hdr, rhs_hdr = 0;
  bool takeover = QFILE_IS_FLAG_SET (flag, QFILE_FLAG_TAKEOVER);

  /* the lists opened below are not taken over */
  flag &= ~QFILE_FLAG_TAKEOVER;

  advance_func = NULL;
  act_left_func = NULL;
  act_right_func = NULL;
  act_both_func = NULL;

  /* result cached list_id cannot be used to append the union of results */
  if (!lhs_file_p->is_result_cached && !rhs_file_p->is_result_cached)
    {
      /* the fast path clones one input as the result, so a backward capable result needs inputs written with
       * prev_len (parser_generate_xasl () marks a top-most UNION_PROC's children); otherwise copy into a new list */
      if (QFILE_IS_FLAG_SET_BOTH (flag, QFILE_FLAG_UNION, QFILE_FLAG_ALL)
	  && (!QFILE_IS_FLAG_SET (flag, QFILE_FLAG_BACKWARD)
	      || (QFILE_LIST_IS_BACKWARD (lhs_file_p) && QFILE_LIST_IS_BACKWARD (rhs_file_p))))
	{
	  return qfile_union_list (thread_p, lhs_file_p, rhs_file_p, flag, takeover);
	}
    }

  if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_DISTINCT))
    {
      distinct_or_all = Q_DISTINCT;
    }
  else
    {
      distinct_or_all = Q_ALL;
    }

  /* for using result-cache */
  if (!QFILE_IS_FLAG_SET_BOTH (flag, QFILE_FLAG_UNION, QFILE_FLAG_ALL) && lhs_file_p->tuple_cnt > 1)
    {
      lhs_file_p = qfile_sort_list (thread_p, lhs_file_p, NULL, distinct_or_all, true);
      if (lhs_file_p == NULL)
	{
	  goto error;
	}
    }

  if (qfile_open_list_scan (lhs_file_p, &lhs_scan_id) != NO_ERROR)
    {
      goto error;
    }
  lhs_scan_p = &lhs_scan_id;

  if (rhs_file_p)
    {
      /* for using result-cache */
      if (!QFILE_IS_FLAG_SET_BOTH (flag, QFILE_FLAG_UNION, QFILE_FLAG_ALL) && rhs_file_p->tuple_cnt > 1)
	{
	  rhs_file_p = qfile_sort_list (thread_p, rhs_file_p, NULL, distinct_or_all, true);
	  if (rhs_file_p == NULL)
	    {
	      goto error;
	    }
	}

      if (qfile_open_list_scan (rhs_file_p, &rhs_scan_id) != NO_ERROR)
	{
	  goto error;
	}

      rhs_scan_p = &rhs_scan_id;
    }

  dest_list_id_p = qfile_open_list (thread_p, &lhs_file_p->type_list, NULL, lhs_file_p->query_id, flag, NULL);
  if (dest_list_id_p == NULL)
    {
      goto error;
    }

  if (rhs_file_p && qfile_unify_types (dest_list_id_p, rhs_file_p) != NO_ERROR)
    {
      goto error;
    }

  if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_INTERSECT))
    {
      act_left_func = NULL;
      act_right_func = NULL;
      act_both_func = qfile_add_one_tuple;
    }
  else if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_DIFFERENCE))
    {
      act_left_func = qfile_add_tuple_to_list_from;
      act_right_func = NULL;
      act_both_func = NULL;
    }
  else
    {
      /* QFILE_FLAG_UNION */
      act_left_func = qfile_add_tuple_to_list_from;
      act_right_func = qfile_add_tuple_to_list_from;
      act_both_func = qfile_add_one_tuple;
    }

  lhs_hdr = lhs_file_p->type_list.hdr_size;
  if (rhs_file_p != NULL)
    {
      rhs_hdr = rhs_file_p->type_list.hdr_size;
    }

  if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_DISTINCT))
    {
      advance_func = qfile_advance_group;
      if (qfile_open_list_scan (lhs_file_p, &last_lhs_scan_id) != NO_ERROR)
	{
	  goto error;
	}

      last_lhs_scan_p = &last_lhs_scan_id;
      if (rhs_file_p)
	{
	  if (qfile_open_list_scan (rhs_file_p, &last_rhs_scan_id) != NO_ERROR)
	    {
	      goto error;
	    }
	  last_rhs_scan_p = &last_rhs_scan_id;
	}
    }
  else
    {
      /* QFILE_FLAG_ALL */
      advance_func = qfile_advance_single;
      if (QFILE_IS_FLAG_SET (flag, QFILE_FLAG_UNION))
	{
	  act_both_func = qfile_add_two_tuple;
	}
    }

  while (1)
    {
      if (!have_lhs)
	{
	  if (qfile_advance (thread_p, advance_func, &lhs, &last_lhs, lhs_scan_p, last_lhs_scan_p, lhs_file_p,
			     &have_lhs) != NO_ERROR)
	    {
	      goto error;
	    }
	}

      if (!have_rhs)
	{
	  if (qfile_advance (thread_p, advance_func, &rhs, &last_rhs, rhs_scan_p, last_rhs_scan_p, rhs_file_p,
			     &have_rhs) != NO_ERROR)
	    {
	      goto error;
	    }
	}

      if (!have_lhs || !have_rhs)
	{
	  break;
	}

      if (qfile_compare_tuple_helper (&lhs, &rhs, &lhs_file_p->type_list, &cmp) != NO_ERROR)
	{
	  goto error;
	}

      if (cmp < 0)
	{
	  if (act_left_func && act_left_func (thread_p, dest_list_id_p, lhs.tpl, lhs_hdr) != NO_ERROR)
	    {
	      goto error;
	    }

	  have_lhs = 0;
	}
      else if (cmp == 0)
	{
	  if (act_both_func && act_both_func (thread_p, dest_list_id_p, lhs.tpl, lhs_hdr, rhs.tpl, rhs_hdr) != NO_ERROR)
	    {
	      goto error;
	    }

	  have_lhs = 0;
	  have_rhs = 0;
	}
      else
	{
	  if (act_right_func && act_right_func (thread_p, dest_list_id_p, rhs.tpl, rhs_hdr) != NO_ERROR)
	    {
	      goto error;
	    }
	  have_rhs = 0;
	}
    }

  while (have_lhs)
    {
      if (act_left_func && act_left_func (thread_p, dest_list_id_p, lhs.tpl, lhs_hdr) != NO_ERROR)
	{
	  goto error;
	}

      if (qfile_advance (thread_p, advance_func, &lhs, &last_lhs, lhs_scan_p, last_lhs_scan_p, lhs_file_p, &have_lhs) !=
	  NO_ERROR)
	{
	  goto error;
	}
    }

  while (have_rhs)
    {
      if (act_right_func && act_right_func (thread_p, dest_list_id_p, rhs.tpl, rhs_hdr) != NO_ERROR)
	{
	  goto error;
	}

      if (qfile_advance (thread_p, advance_func, &rhs, &last_rhs, rhs_scan_p, last_rhs_scan_p, rhs_file_p, &have_rhs) !=
	  NO_ERROR)
	{
	  goto error;
	}
    }

success:
  if (lhs_scan_p)
    {
      qfile_close_scan (thread_p, lhs_scan_p);
    }
  if (rhs_scan_p)
    {
      qfile_close_scan (thread_p, rhs_scan_p);
    }
  if (last_lhs_scan_p)
    {
      qfile_close_scan (thread_p, last_lhs_scan_p);
    }
  if (last_rhs_scan_p)
    {
      qfile_close_scan (thread_p, last_rhs_scan_p);
    }
  if (lhs_file_p)
    {
      qfile_close_list (thread_p, lhs_file_p);
    }
  if (rhs_file_p)
    {
      qfile_close_list (thread_p, rhs_file_p);
    }
  if (dest_list_id_p)
    {
      qfile_close_list (thread_p, dest_list_id_p);
    }

  return dest_list_id_p;

error:
  if (dest_list_id_p)
    {
      qfile_close_list (thread_p, dest_list_id_p);
      QFILE_FREE_AND_INIT_LIST_ID (dest_list_id_p);
    }
  goto success;
}

int
qfile_append_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * base_list_id, QFILE_LIST_ID * append_list_id)
{
  VPID old_vpid = VPID_INITIALIZER, new_vpid = VPID_INITIALIZER, prev_vpid = VPID_INITIALIZER;
  VPID old_overflow_vpid = VPID_INITIALIZER, new_overflow_vpid = VPID_INITIALIZER;
  PAGE_PTR old_page = NULL, new_page = NULL, prev_page = NULL;
  PAGE_PTR old_overflow_page = NULL, new_overflow_page = NULL, prev_overflow_page = NULL;

  assert (thread_p != NULL);
  assert (base_list_id != NULL);
  assert (append_list_id != NULL);
  /* the joined pages share one tuple header size */
  assert (base_list_id->type_list.hdr_size == append_list_id->type_list.hdr_size);

  assert (base_list_id->last_pgptr == NULL);
  assert (append_list_id->last_pgptr == NULL);

  assert (append_list_id->tuple_cnt > 0);
  assert (!VPID_ISNULL (&append_list_id->first_vpid));

  if (!VPID_ISNULL (&base_list_id->last_vpid))
    {
      prev_vpid = base_list_id->last_vpid;
      prev_page = qmgr_get_old_page (thread_p, &prev_vpid, base_list_id->tfile_vfid);
      if (prev_page == NULL)
	{
	  goto error_exit;
	}
    }

  old_vpid = append_list_id->first_vpid;

  while (!VPID_ISNULL (&old_vpid))
    {
      /* last_vpid can be NULL if the tuple_cnt of base_list_id is 0 */
      assert (VPID_ISNULL (&base_list_id->last_vpid) || !VPID_ISNULL (&prev_vpid));
      assert (VPID_ISNULL (&base_list_id->last_vpid) || prev_page != NULL);

      old_page = qmgr_get_old_page (thread_p, &old_vpid, append_list_id->tfile_vfid);
      if (old_page == NULL)
	{
	  goto error_exit;
	}

      new_page = qmgr_get_new_page (thread_p, &new_vpid, base_list_id->tfile_vfid);
      if (new_page == NULL)
	{
	  goto error_exit;
	}

      if (prev_page != NULL)
	{
	  QFILE_PUT_NEXT_VPID (prev_page, &new_vpid);
	  qfile_set_dirty_page (thread_p, prev_page, FREE, base_list_id->tfile_vfid);
	}
      else
	{
	  QFILE_COPY_VPID (&base_list_id->first_vpid, &new_vpid);
	}

      QFILE_COPY_VPID (&base_list_id->last_vpid, &new_vpid);

      prev_page = new_page;
      assert (prev_overflow_page == NULL);

      memcpy (new_page, old_page, DB_PAGESIZE);

      if (!VPID_ISNULL (&prev_vpid))
	{
	  QFILE_PUT_PREV_VPID (new_page, &prev_vpid);
	}

      QFILE_COPY_VPID (&prev_vpid, &new_vpid);

      /* overflow page */
      QFILE_GET_OVERFLOW_VPID (&old_overflow_vpid, old_page);

      while (!VPID_ISNULL (&old_overflow_vpid))
	{
	  if (prev_overflow_page == NULL)
	    {
	      /* prev_page = new_page = prev_overflow_page */
	      prev_overflow_page = new_page;
	    }

	  old_overflow_page = qmgr_get_old_page (thread_p, &old_overflow_vpid, append_list_id->tfile_vfid);
	  if (old_overflow_page == NULL)
	    {
	      goto error_exit;
	    }

	  new_overflow_page = qmgr_get_new_page (thread_p, &new_overflow_vpid, base_list_id->tfile_vfid);
	  if (new_overflow_page == NULL)
	    {
	      goto error_exit;
	    }

	  QFILE_PUT_OVERFLOW_VPID (prev_overflow_page, &new_overflow_vpid);

	  if (prev_page != prev_overflow_page)
	    {
	      qfile_set_dirty_page (thread_p, prev_overflow_page, FREE, base_list_id->tfile_vfid);
	    }

	  prev_overflow_page = new_overflow_page;

	  memcpy (new_overflow_page, old_overflow_page, DB_PAGESIZE);

	  /* next overflow page */
	  QFILE_GET_OVERFLOW_VPID (&old_overflow_vpid, old_overflow_page);
	  qmgr_free_old_page_and_init (thread_p, old_overflow_page, append_list_id->tfile_vfid);
	}

      if (new_overflow_page != NULL)
	{
	  assert (prev_overflow_page == new_overflow_page);
	  prev_overflow_page = NULL;

	  QFILE_PUT_OVERFLOW_VPID_NULL (new_overflow_page);
	  qfile_set_dirty_page (thread_p, new_overflow_page, FREE, base_list_id->tfile_vfid);
	  new_overflow_page = NULL;
	}

      /* next page */
      QFILE_GET_NEXT_VPID (&old_vpid, old_page);
      qmgr_free_old_page_and_init (thread_p, old_page, append_list_id->tfile_vfid);
    }

  if (new_page != NULL)
    {
      qfile_set_dirty_page (thread_p, new_page, FREE, base_list_id->tfile_vfid);
    }

  base_list_id->tuple_cnt += append_list_id->tuple_cnt;
  base_list_id->page_cnt += append_list_id->page_cnt;
  base_list_id->last_offset = append_list_id->last_offset;
  base_list_id->lasttpl_len = append_list_id->lasttpl_len;

#if !defined(NDEBUG)
  qfile_type_list_merge_bound_values (&base_list_id->type_list, &append_list_id->type_list);
#endif
  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (prev_page != NULL)
    {
      new_page = (prev_page != new_page) ? new_page : NULL;
      prev_overflow_page = (prev_overflow_page != prev_page) ? prev_overflow_page : NULL;
      qmgr_free_old_page_and_init (thread_p, prev_page, base_list_id->tfile_vfid);
    }

  if (new_page != NULL)
    {
      qmgr_free_old_page_and_init (thread_p, new_page, base_list_id->tfile_vfid);
    }

  if (prev_overflow_page != NULL)
    {
      new_overflow_page = (prev_overflow_page != new_overflow_page) ? new_overflow_page : NULL;
      qmgr_free_old_page_and_init (thread_p, prev_overflow_page, base_list_id->tfile_vfid);
    }

  if (new_overflow_page != NULL)
    {
      qmgr_free_old_page_and_init (thread_p, new_overflow_page, base_list_id->tfile_vfid);
    }

  if (old_page != NULL)
    {
      qmgr_free_old_page_and_init (thread_p, old_page, append_list_id->tfile_vfid);
    }

  if (old_overflow_page != NULL)
    {
      qmgr_free_old_page_and_init (thread_p, old_overflow_page, append_list_id->tfile_vfid);
    }

  assert_release_error (er_errid () != NO_ERROR);
  return er_errid ();
}

int
qfile_connect_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * base_list_id, QFILE_LIST_ID * append_list_id)
{
  PAGE_PTR base_last_page = NULL, append_first_page = NULL;
  QFILE_LIST_ID *base_last;

  assert (thread_p != NULL);
  assert (base_list_id != NULL);
  assert (append_list_id != NULL);
  /* the joined pages share one tuple header size */
  assert (base_list_id->type_list.hdr_size == append_list_id->type_list.hdr_size);

  /* Check if qfile_close_list was called */
  assert (base_list_id->last_pgptr == NULL);
  assert (append_list_id->last_pgptr == NULL);

  assert (base_list_id->tuple_cnt > 0);
  assert (!VPID_ISNULL (&base_list_id->last_vpid));

  assert (append_list_id->tuple_cnt > 0);
  assert (!VPID_ISNULL (&append_list_id->first_vpid));
  assert (append_list_id->tfile_vfid->membuf == NULL);

#if !defined (NDEBUG)
  {
    for (QFILE_LIST_ID * list_id = base_list_id->dependent_list_id; list_id != NULL;
	 list_id = list_id->dependent_list_id)
      {
	assert (list_id != append_list_id);
      }
  }
#endif /* !NDEBUG */

  base_last_page = qmgr_get_old_page (thread_p, &base_list_id->last_vpid, base_list_id->tfile_vfid);
  if (base_last_page == NULL)
    {
      goto error_exit;
    }

  append_first_page = qmgr_get_old_page (thread_p, &append_list_id->first_vpid, append_list_id->tfile_vfid);
  if (append_first_page == NULL)
    {
      goto error_exit;
    }

  QFILE_PUT_NEXT_VPID (base_last_page, &append_list_id->first_vpid);
  qfile_set_dirty_page (thread_p, base_last_page, FREE, base_list_id->tfile_vfid);

  QFILE_PUT_PREV_VPID (append_first_page, &base_list_id->last_vpid);
  qfile_set_dirty_page (thread_p, append_first_page, FREE, append_list_id->tfile_vfid);

  base_list_id->last_vpid = append_list_id->last_vpid;

  base_list_id->tuple_cnt += append_list_id->tuple_cnt;
  base_list_id->page_cnt += append_list_id->page_cnt;
  base_list_id->last_offset = append_list_id->last_offset;
  base_list_id->lasttpl_len = append_list_id->lasttpl_len;

  for (base_last = base_list_id; base_last->dependent_list_id != NULL; base_last = base_last->dependent_list_id)
    {
      ;
    }
  base_last->dependent_list_id = append_list_id;

#if !defined(NDEBUG)
  qfile_type_list_merge_bound_values (&base_list_id->type_list, &append_list_id->type_list);
#endif
  ASSERT_NO_ERROR_OR_INTERRUPTED ();
  return NO_ERROR;

error_exit:
  if (base_last_page != NULL)
    {
      qmgr_free_old_page_and_init (thread_p, base_last_page, base_list_id->tfile_vfid);
    }

  if (append_first_page != NULL)
    {
      qmgr_free_old_page_and_init (thread_p, append_first_page, append_list_id->tfile_vfid);
    }

  assert_release_error (er_errid () != NO_ERROR);
  return er_errid ();
}

int
qfile_truncate_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id)
{
  int error_code = NO_ERROR;
  int i;
  PAGE_PTR page_p;
  QMGR_TEMP_FILE *tfile_vfid_p = list_id->tfile_vfid;
  if (list_id->last_pgptr != NULL)
    {
      qfile_close_list (thread_p, list_id);
    }

  if (list_id->dependent_list_id != NULL)
    {
      /* the truncated list no longer links to the pages of its dependent lists */
      qfile_destroy_list (thread_p, list_id->dependent_list_id);
      QFILE_FREE_AND_INIT_LIST_ID (list_id->dependent_list_id);
    }

  list_id->tuple_cnt = 0;
  list_id->page_cnt = 0;
#if !defined(NDEBUG)
  for (i = 0; i < list_id->type_list.type_cnt; i++)
    {
      list_id->type_list.column_layout_array[i].has_bound_value = 0;
    }
#endif
  list_id->first_vpid.pageid = NULL_PAGEID;
  list_id->first_vpid.volid = NULL_VOLID;
  list_id->last_vpid.pageid = NULL_PAGEID;
  list_id->last_vpid.volid = NULL_VOLID;
  list_id->last_pgptr = NULL;
  list_id->last_offset = QFILE_NULL_PAGE_OFFSET;
  list_id->lasttpl_len = 0;
  if (tfile_vfid_p != NULL)
    {
      switch (tfile_vfid_p->membuf_type)
	{
	case TEMP_FILE_MEMBUF_NONE:
	  break;
	case TEMP_FILE_MEMBUF_KEY_BUFFER:
	case TEMP_FILE_MEMBUF_NORMAL:
	  {
	    tfile_vfid_p->membuf_last = -1;
	  }
	  break;
	default:
	  assert (false);
	  break;
	}

      error_code = file_temp_truncate (thread_p, &tfile_vfid_p->temp_vfid);
    }
  return error_code;
}

/*
 * qfile_copy_tuple_descr_to_tuple () - generate a tuple into a tuple record
 *                                      structure from a tuple descriptor
 *   return: NO_ERROR or error code
 *   thread_p(in): thread
 *   type_list(in): layout descriptor of the list the tuple belongs to
 *   tpl_descr(in): tuple descriptor
 *   tpl_rec(in): tuple record
 *
 * NOTE: tpl_rec's fields will be private_alloc'd by this function and it's the
 * caller's resposability to properly dispose the memory
 */
int
qfile_copy_tuple_descr_to_tuple (THREAD_ENTRY * thread_p, const QFILE_TUPLE_VALUE_TYPE_LIST * type_list,
				 QFILE_TUPLE_DESCRIPTOR * tpl_descr, QFILE_TUPLE_RECORD * tplrec)
{
  assert (tpl_descr != NULL && tplrec != NULL);

  /* alloc tuple record with tuple descriptor footprint */
  tplrec->size = tpl_descr->tpl_size;
  tplrec->tpl = (char *) db_private_alloc (thread_p, tplrec->size);
  if (tplrec->tpl == NULL)
    {
      return ER_FAILED;
    }

  if (qfile_tuple_fill_from_values (type_list, tpl_descr->f_valp, tpl_descr->f_len, tpl_descr->f_cnt, tplrec->tpl,
				    tplrec->size, tpl_descr->has_null) != NO_ERROR)
    {
      /* error has already been set */
      db_private_free_and_init (thread_p, tplrec->tpl);
      return ER_FAILED;
    }

#if !defined(NDEBUG)
  qfile_type_list_note_tuple (type_list, tplrec->tpl, type_list->hdr_size);
#endif
  /* all ok */
  return NO_ERROR;
}

static int
qfile_copy_tuple (THREAD_ENTRY * thread_p, QFILE_LIST_ID * to_list_id_p, QFILE_LIST_ID * from_list_id_p)
{
  QFILE_LIST_SCAN_ID scan_id;
  QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
  SCAN_CODE qp_scan;

  /* scan through the first list file and add the tuples to the result list file. */
  if (qfile_open_list_scan (from_list_id_p, &scan_id) != NO_ERROR)
    {
      return ER_FAILED;
    }

  while (true)
    {
      qp_scan = qfile_scan_list_next (thread_p, &scan_id, &tuple_record, PEEK);
      if (qp_scan != S_SUCCESS)
	{
	  break;
	}

      if (qfile_add_tuple_to_list_from (thread_p, to_list_id_p, tuple_record.tpl, from_list_id_p->type_list.hdr_size)
	  != NO_ERROR)
	{
	  qfile_close_scan (thread_p, &scan_id);
	  return ER_FAILED;
	}
    }

  qfile_close_scan (thread_p, &scan_id);

  if (qp_scan != S_END)
    {
      return ER_FAILED;
    }

  return NO_ERROR;
}

static void
qfile_close_and_free_list_file (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id)
{
  qfile_close_list (thread_p, list_id);
  QFILE_FREE_AND_INIT_LIST_ID (list_id);
}

/*
 * qfile_union_list () -
 * 	 return: IST_ID *, or NULL
 *   list_id1(in): First list file identifier
 * 	 list_id2(in): Second list file identifier
 * 	 flag(in):
 *   takeover(in): the first non-empty list file may become the result (QFILE_FLAG_TAKEOVER)
 *
 * Note: This routine takes the union of two list files by getting the
 *              tuples of the both list files and generates a new list file.
 *              The first non-empty list file becomes the result when takeover is true, and is then left empty;
 *              otherwise its tuples are copied, because it may be read again after this union (CBRD-29114).
 */
static QFILE_LIST_ID *
qfile_union_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id1_p, QFILE_LIST_ID * list_id2_p, int flag,
		  bool takeover)
{
  QFILE_LIST_ID *result_list_id_p, *base, *tail;

  if (list_id1_p->tuple_cnt == 0)
    {
      base = list_id2_p;
      tail = NULL;
    }
  else if (list_id2_p->tuple_cnt == 0)
    {
      base = list_id1_p;
      tail = NULL;
    }
  else
    {
      base = list_id1_p;
      tail = list_id2_p;
    }

  if (takeover)
    {
      result_list_id_p = qfile_clone_list_id (base, false, QFILE_MOVE_DEPENDENT);
      if (result_list_id_p == NULL)
	{
	  return NULL;
	}

      if (tail != NULL && qfile_reopen_list_as_append_mode (thread_p, result_list_id_p) != NO_ERROR)
	{
	  goto error;
	}
    }
  else
    {
      result_list_id_p = qfile_open_list (thread_p, &base->type_list, NULL, base->query_id, flag, NULL);
      if (result_list_id_p == NULL)
	{
	  return NULL;
	}

      if (qfile_copy_tuple (thread_p, result_list_id_p, base) != NO_ERROR)
	{
	  goto error;
	}
    }

  if (tail != NULL)
    {
      if (qfile_unify_types (result_list_id_p, tail) != NO_ERROR)
	{
	  goto error;
	}

      if (qfile_copy_tuple (thread_p, result_list_id_p, tail) != NO_ERROR)
	{
	  goto error;
	}
    }

  qfile_close_list (thread_p, result_list_id_p);

  if (takeover)
    {
      /* clear base list_id to prevent double free of tfile_vfid */
      qfile_clear_list_id (base);
    }

  return result_list_id_p;

error:
  qfile_close_list (thread_p, result_list_id_p);
  qfile_free_list_id (result_list_id_p);
  return NULL;
}

/*
 * qfile_reallocate_tuple () - reallocates a tuple to the desired size.
 *              If it cant, it sets an error and returns 0
 *   return: nt 1 succes, 0 failure
 *   tplrec(in): tuple descriptor
 * 	 tpl_size(in): desired size
 * 	 file(in):
 *   line(in):
 *
 */
int
qfile_reallocate_tuple (QFILE_TUPLE_RECORD * tuple_record_p, int tuple_size)
{
  QFILE_TUPLE tuple;

  if (tuple_record_p->size == 0)
    {
      tuple = (QFILE_TUPLE) db_private_alloc (NULL, tuple_size);
    }
  else
    {
      /*
       * Don't leak the original tuple if we get a malloc failure!
       */
      tuple = (QFILE_TUPLE) db_private_realloc (NULL, tuple_record_p->tpl, tuple_size);
      if (tuple == NULL)
	{
	  db_private_free_and_init (NULL, tuple_record_p->tpl);
	  tuple_record_p->size = 0;
	}
    }

  if (tuple == NULL)
    {
      return ER_FAILED;
    }

  qfile_slot_set_tuple_ptr (tuple_record_p, tuple, tuple_size);	/* buffer (re)allocated: reset the cache */

  return NO_ERROR;
}

#if !defined(NDEBUG)
/*
 * qfile_print_list () - Dump the content of the list file to the standard output
 *   return: none
 *   list_id(in): List File Identifier
 */
void
qfile_print_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p)
{
  QFILE_LIST_SCAN_ID scan_id;
  QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;

  if (!list_id_p || list_id_p->type_list.type_cnt < 0)
    {
      fprintf (stdout, "\n <invalid tuple list> ");
      return;
    }
  if (list_id_p->type_list.type_cnt == 0)
    {
      fprintf (stdout, "\n <empty tuple list> ");
      return;
    }

  if (qfile_open_list_scan (list_id_p, &scan_id) != NO_ERROR)
    {
      return;
    }

  while (qfile_scan_list_next (thread_p, &scan_id, &tuple_record, PEEK) == S_SUCCESS)
    {
      qfile_print_tuple (&list_id_p->type_list, tuple_record.tpl);
    }

  qfile_close_scan (thread_p, &scan_id);
}
#endif

/*
 * Sorting Related Routines
 */
/*
 * The normalized key of a sort record (CBRD-28357)
 *
 * The normalized key of a sort record is its first nk_nkeys keys as one byte string such that memcmp of two of them
 * (the shorter first when one is a prefix of the other) orders the records as the keys do with their sort_f, NULLS
 * FIRST/LAST and DESC, and they are equal exactly when every one of those keys compares equal. The in-buffer sort of
 * the sort module (sort_run_sort) orders the records on its bytes instead of calling sort_f once per key. It is not
 * stored in the record: qfile_sort_rec_nk () builds its first bytes from the key columns of the record when the
 * in-buffer sort needs them, so the records, the runs and the merge are as without it.
 *
 * Each key is a marker byte (NULL before or after any value, as NULLS FIRST/LAST say) and, unless NULL, the bytes of
 * its value, inverted for DESC. A value's bytes are prefix-free (no value's bytes are a proper prefix of another
 * one's), so the next key starts at the same place in two records whose earlier keys are equal:
 *   - integers, DATE, TIME, TIMESTAMP, DATETIME, ENUM: big-endian, the sign bit flipped for a signed type
 *   - FLOAT, DOUBLE, MONETARY: the IEEE bits with the sign rules (MR_CMP_FLOATING: -0.0 equals 0.0, a NaN equals a
 *     NaN and is above everything)
 *   - NUMERIC: sign, decimal exponent and the coefficient scaled to 40 digits, so values of different scales compare
 *     by value
 *   - strings: lang_sort_key_put () of the collation, when it has one
 * A key whose sort_f has no such encoding (BIT, JSON, SET, a UCA collation, ...) ends the normalized key: nk_nkeys is
 * the number of keys before it, and two records whose normalized keys are equal compare with sort_f.
 *
 * A sort whose keys are all fixed-size scalars (integers, floating point, date and time, ENUM) gets none (nk_nkeys 0):
 * their sort_f is an inline comparison of a few bytes already, cheaper than building the bytes.
 */

#define QFILE_SORT_NK_NULL_FIRST        0x00
#define QFILE_SORT_NK_VALUE             0x01
#define QFILE_SORT_NK_NULL_LAST         0x02

/* NUMERIC: the decimal exponent is stored with this bias, so it is positive and compares as unsigned */
#define QFILE_SORT_NK_NUMERIC_EXP_BIAS  0x8000
/* NUMERIC: the most decimal digits one multiplication by a power of ten in 64 bits scales the coefficient by */
#define QFILE_SORT_NK_POW10_U64_MAX     19
/* NUMERIC: the precision bits of the second header byte (the high bit is the sign of the scale) */
#define QFILE_SORT_NK_NUMERIC_PREC_MASK 0x7F

enum
{
  QFILE_SORT_NK_NONE = 0,
  QFILE_SORT_NK_SHORT,
  QFILE_SORT_NK_INT,
  QFILE_SORT_NK_BIGINT,
  QFILE_SORT_NK_FLOAT,
  QFILE_SORT_NK_DOUBLE,
  QFILE_SORT_NK_MONETARY,
  QFILE_SORT_NK_UINT32,		/* DATE, TIME, TIMESTAMP (and with time zone) */
  QFILE_SORT_NK_DATETIME,	/* DATETIME (and with time zone) */
  QFILE_SORT_NK_ENUM,
  QFILE_SORT_NK_NUMERIC,
  QFILE_SORT_NK_STRING
};

#define QFILE_SORT_NK_PUT(dest, pos, cap, byte) \
  do \
    { \
      if ((pos) < (cap)) \
	{ \
	  (dest)[(pos)] = (unsigned char) (byte); \
	} \
      (pos)++; \
    } \
  while (0)

/* the encoding of a key whose comparator is sort_f, or QFILE_SORT_NK_NONE */
static int
qfile_sort_nk_kind_of (const SUBKEY_INFO * key)
{
  struct
  {
    const PR_TYPE *type;
    int kind;
  } fixed[] =
  {
    {
    &tp_Short, QFILE_SORT_NK_SHORT},
    {
    &tp_Integer, QFILE_SORT_NK_INT},
    {
    &tp_Bigint, QFILE_SORT_NK_BIGINT},
    {
    &tp_Float, QFILE_SORT_NK_FLOAT},
    {
    &tp_Double, QFILE_SORT_NK_DOUBLE},
    {
    &tp_Monetary, QFILE_SORT_NK_MONETARY},
    {
    &tp_Date, QFILE_SORT_NK_UINT32},
    {
    &tp_Time, QFILE_SORT_NK_UINT32},
    {
    &tp_Utime, QFILE_SORT_NK_UINT32},
    {
    &tp_Timestamptz, QFILE_SORT_NK_UINT32},
    {
    &tp_Timestampltz, QFILE_SORT_NK_UINT32},
    {
    &tp_Datetime, QFILE_SORT_NK_DATETIME},
    {
    &tp_Datetimetz, QFILE_SORT_NK_DATETIME},
    {
    &tp_Datetimeltz, QFILE_SORT_NK_DATETIME},
    {
    &tp_Enumeration, QFILE_SORT_NK_ENUM}
  };
  size_t i;

  if (key->use_cmp_dom || key->sort_f == NULL)
    {
      return QFILE_SORT_NK_NONE;
    }

  /* a fixed column is compared with the data_cmpdisk of its type, on its data_writeval bytes */
  for (i = 0; i < DIM (fixed); i++)
    {
      if (key->sort_f == fixed[i].type->get_data_cmpdisk_function ())
	{
	  return fixed[i].kind;
	}
    }

  /* NUMERIC: the index and data encodings are the same bytes, and so are their comparators */
  if (key->sort_f == tp_Numeric.get_data_cmpdisk_function () || key->sort_f == tp_Numeric.get_index_cmpdisk_function ())
    {
      return QFILE_SORT_NK_NUMERIC;
    }

  if (key->sort_f == tp_String.get_data_cmpdisk_function () || key->sort_f == tp_String.get_index_cmpdisk_function ()
      || key->sort_f == tp_Char.get_data_cmpdisk_function () || key->sort_f == tp_Char.get_index_cmpdisk_function ())
    {
      return QFILE_SORT_NK_STRING;
    }

  return QFILE_SORT_NK_NONE;
}

/*
 * qfile_sort_nk_init () - decide the normalized key of a sort: the leading keys that have an encoding
 */
static void
qfile_sort_nk_init (SORTKEY_INFO * key_info_p, QFILE_TUPLE_VALUE_TYPE_LIST * types)
{
  int i;

  key_info_p->nk_nkeys = 0;
  key_info_p->nk_key_cnt = key_info_p->nkeys;

  for (i = 0; i < key_info_p->nkeys; i++)
    {
      SUBKEY_INFO *key = &key_info_p->key[i];
      const TP_DOMAIN *cmp_dom;

      key->nk_kind = qfile_sort_nk_kind_of (key);
      key->nk_coll = NULL;
      key->nk_lang_kind = LANG_SORT_KEY_NONE;
      key->nk_ti = false;

      if (key->nk_kind == QFILE_SORT_NK_STRING)
	{
	  /* the domain sort_f was given (qfile_initialize_sort_key_info) */
	  cmp_dom = (key->col_dom->type->id == DB_TYPE_VARIABLE) ? types->domp[key->col] : key->col_dom;

	  /* mr_data_cmpdisk_string ignores trailing spaces when the system parameter says so; CHAR always does
	   * (mr_cmpdisk_char_internal) */
	  key->nk_ti = prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE);
	  if ((key->sort_f == tp_Char.get_data_cmpdisk_function ()
	       || key->sort_f == tp_Char.get_index_cmpdisk_function ()) && TP_DOMAIN_TYPE (cmp_dom) == DB_TYPE_CHAR)
	    {
	      key->nk_ti = true;
	    }
	  key->nk_coll = LANG_GET_COLLATION (TP_DOMAIN_COLLATION (cmp_dom));
	  key->nk_lang_kind = lang_sort_key_kind ((const LANG_COLLATION *) key->nk_coll, key->nk_ti);
	  if (key->nk_lang_kind == LANG_SORT_KEY_NONE)
	    {
	      key->nk_kind = QFILE_SORT_NK_NONE;
	    }
	}

      if (key->nk_kind == QFILE_SORT_NK_NONE)
	{
	  break;
	}
    }

  key_info_p->nk_nkeys = i;
}

/*
 * qfile_sort_nk_limit () - keep the normalized key to the keys before key index nkeys (a key from it on compares in
 *   another way, e.g. in the interpolation domain of MEDIAN), before the sort starts
 */
void
qfile_sort_nk_limit (SORTKEY_INFO * key_info_p, int nkeys)
{
  if (key_info_p->nk_nkeys > nkeys)
    {
      key_info_p->nk_nkeys = MAX (nkeys, 0);
    }
}

/* NUMERIC: the powers of ten one multiplication scales by, and 10^39 and 10^40 as 3 limbs (most significant first),
 * the bounds of a coefficient scaled to 40 digits */
struct qfile_sort_nk_pow10
{
  UINT64 u64[QFILE_SORT_NK_POW10_U64_MAX + 1];
  UINT64 lo[3];			/* 10^(DB_MAX_NUMERIC_PRECISION - 1) */
  UINT64 hi[3];			/* 10^DB_MAX_NUMERIC_PRECISION */

    qfile_sort_nk_pow10 ()
  {
    int d;

      u64[0] = 1;
    for (d = 1; d <= QFILE_SORT_NK_POW10_U64_MAX; d++)
      {
	u64[d] = u64[d - 1] * 10;
      }
    lo[0] = 0;
    lo[1] = 0;
    lo[2] = 1;
    for (d = DB_MAX_NUMERIC_PRECISION - 1; d > 0; d -= MIN (d, QFILE_SORT_NK_POW10_U64_MAX))
      {
	mul3 (lo, u64[MIN (d, QFILE_SORT_NK_POW10_U64_MAX)]);
      }
    hi[0] = lo[0];
    hi[1] = lo[1];
    hi[2] = lo[2];
    mul3 (hi, 10);
  }

  static void mul3 (UINT64 * a, UINT64 m)
  {
    unsigned __int128 t;
    UINT64 carry;

    t = (unsigned __int128) a[2] * m;
    a[2] = (UINT64) t;
    carry = (UINT64) (t >> 64);
    t = (unsigned __int128) a[1] * m + carry;
    a[1] = (UINT64) t;
    carry = (UINT64) (t >> 64);
    a[0] = a[0] * m + carry;
  }
};

static const qfile_sort_nk_pow10 &
qfile_sort_nk_pow10_table (void)
{
  static const qfile_sort_nk_pow10 table;

  return table;
}

static inline bool
qfile_sort_nk_lt3 (const UINT64 * a, const UINT64 * b)
{
  return (a[0] != b[0]) ? (a[0] < b[0]) : (a[1] != b[1]) ? (a[1] < b[1]) : (a[2] < b[2]);
}

static inline UINT64
qfile_sort_nk_get_be64 (const unsigned char *p)
{
  UINT64 v = 0;
  int i;

  for (i = 0; i < 8; i++)
    {
      v = (v << 8) | p[i];
    }
  return v;
}

/* scale a coefficient of nd digits to DB_MAX_NUMERIC_PRECISION digits */
static inline void
qfile_sort_nk_scale_numeric (const qfile_sort_nk_pow10 & p10, UINT64 * c, int nd)
{
  int k, step;

  for (k = DB_MAX_NUMERIC_PRECISION - nd; k > 0; k -= step)
    {
      step = MIN (k, QFILE_SORT_NK_POW10_U64_MAX);
      qfile_sort_nk_pow10::mul3 (c, p10.u64[step]);
    }
}

/* nbytes of v, big-endian; none is written past cap */
#define QFILE_SORT_NK_PUT_BE(dest, pos, cap, v, nbytes) \
  do \
    { \
      int _b; \
      if ((pos) >= (cap)) \
	{ \
	  (pos) += (nbytes); \
	  break; \
	} \
      for (_b = (nbytes) - 1; _b >= 0; _b--) \
	{ \
	  QFILE_SORT_NK_PUT ((dest), (pos), (cap), ((v) >> (_b * 8)) & 0xFF); \
	} \
    } \
  while (0)

/*
 * qfile_sort_nk_put_numeric () - a NUMERIC disk value: sign byte (negative first), then the decimal exponent e (the
 *   value is c * 10^(e - 40) with c of exactly 40 digits) as 2 bytes and c as 17 bytes, inverted when negative.
 *   numeric_db_value_compare () orders by the sign first (a negative zero too) and then by the value.
 */
static int
qfile_sort_nk_put_numeric (const char *data, unsigned char *dest, int pos, int cap)
{
  const unsigned char *h = (const unsigned char *) data;
  const qfile_sort_nk_pow10 & p10 = qfile_sort_nk_pow10_table ();
  unsigned char buf[DB_NUMERIC_BUF_SIZE];
  UINT64 c[3];
  bool neg = (h[0] & NUMERIC_VALUE_SIGN_BIT_MASK) != 0;
  int scale = (h[1] & NUMERIC_HEADER_SCALE_SIGN_BIT_MASK) ? -(int) h[2] : (int) h[2];
  int start, nd, e, i;

  QFILE_SORT_NK_PUT (dest, pos, cap, neg ? 0x00 : 0x01);
  start = pos;
  if (pos >= cap)
    {
      /* none of the rest is wanted: e, then c */
      return pos + 2 + 1 + 8 + 8;
    }

  if (!numeric_repr_read_disk (buf, h + NUMERIC_HEADER_SIZE, h[0] & 0x7F))
    {
      assert (false);
      memset (buf, 0, sizeof (buf));
    }
  c[0] = buf[0];
  c[1] = qfile_sort_nk_get_be64 (buf + 1);
  c[2] = qfile_sort_nk_get_be64 (buf + 9);

  if (c[0] == 0 && c[1] == 0 && c[2] == 0)
    {
      /* zero: below every value of its sign */
      e = 0;
    }
  else
    {
      /* the header carries the digits of the value (mr_data_writeval_numeric) */
      UINT64 c0[3] = { c[0], c[1], c[2] };

      nd = h[1] & QFILE_SORT_NK_NUMERIC_PREC_MASK;
      if (nd < 1 || nd > DB_MAX_NUMERIC_PRECISION)
	{
	  nd = DB_MAX_NUMERIC_PRECISION;
	}
      qfile_sort_nk_scale_numeric (p10, c, nd);
      if (qfile_sort_nk_lt3 (c, p10.lo) || !qfile_sort_nk_lt3 (c, p10.hi))
	{
	  /* the header digits do not match the coefficient: count them */
	  assert (false);
	  nd = numeric_get_precision_digits (buf);
	  c[0] = c0[0];
	  c[1] = c0[1];
	  c[2] = c0[2];
	  qfile_sort_nk_scale_numeric (p10, c, nd);
	}
      e = nd - scale + QFILE_SORT_NK_NUMERIC_EXP_BIAS;
      assert (e > 0 && e <= 0xFFFF);
    }

  QFILE_SORT_NK_PUT_BE (dest, pos, cap, (unsigned int) e, 2);
  QFILE_SORT_NK_PUT (dest, pos, cap, c[0] & 0xFF);
  QFILE_SORT_NK_PUT_BE (dest, pos, cap, c[1], 8);
  QFILE_SORT_NK_PUT_BE (dest, pos, cap, c[2], 8);

  if (neg)
    {
      for (i = start; i < MIN (pos, cap); i++)
	{
	  dest[i] = ~dest[i];
	}
    }
  return pos;
}

/* the functions that build a normalized key: copied into qfile_sort_rec_nk () and qfile_sort_rec_nk_from (), so the
 * first does not test for a place to go on from at every key and char */
#if defined(__GNUC__)
#define QFILE_SORT_NK_INLINE    inline __attribute__ ((always_inline))
#else
#define QFILE_SORT_NK_INLINE    inline
#endif

/* the most bytes of a compressed string decompressed for the first bytes of its key (qfile_sort_nk_put_string) */
#define QFILE_SORT_NK_PARTIAL_MAX 1024

/*
 * qfile_sort_nk_put_string () - a string in the index encoding mr_data_cmpdisk_string () reads: its size byte and
 *   chars, or the compressed form
 *   When the key is wanted only up to limit, a compressed string is decompressed only up to as many bytes as limit
 *   chars can take. The key of that part has the first bytes of the whole key when it reaches limit: a char's code
 *   does not depend on the chars after it, but the zero weights before the end that fastcmp ignores are left out, and
 *   those are only left out when the key stops short of limit (then the whole string is decompressed).
 *   src(in): the bytes of the string whose key is before pos (0: the whole string)
 *   resume(in/out): if not NULL, where the key can go on from within cap (lang_sort_key_put ()), when that is past it
 */
static QFILE_SORT_NK_INLINE int
qfile_sort_nk_put_string (const SUBKEY_INFO * key, const char *data, unsigned char *dest, int pos, int cap, int limit,
			  int src, QFILE_SORT_NK_RESUME * resume)
{
  const LANG_COLLATION *coll = (const LANG_COLLATION *) key->nk_coll;
  const LANG_SORT_KEY_KIND kind = (LANG_SORT_KEY_KIND) key->nk_lang_kind;
  int str_length = OR_GET_BYTE (data);
  int len, room, rsrc = 0, rlen = 0;
  int *p_rsrc = (resume != NULL && pos <= cap) ? &rsrc : NULL;

  room = MAX (cap - pos, 0);
  if (str_length < OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION)
    {
      assert (src <= str_length);
      len = lang_sort_key_put (coll, kind, key->nk_ti, (const unsigned char *) data + OR_BYTE_SIZE + src,
			       str_length - src, dest + MIN (pos, cap), room, limit - pos, p_rsrc, &rlen);
    }
  else
    {
      OR_BUF buf;
      int compressed_length = 0, decompressed_length = 0;
      char *string;
      char part[QFILE_SORT_NK_PARTIAL_MAX];
      int want, size;

      or_init (&buf, (char *) data, 0);
      if (or_get_varchar_compression_lengths (&buf, &compressed_length, &decompressed_length) != NO_ERROR)
	{
	  return -1;
	}
      if (compressed_length <= 0)
	{
	  /* stored as it is */
	  assert (src <= decompressed_length);
	  len = lang_sort_key_put (coll, kind, key->nk_ti, (const unsigned char *) buf.ptr + src,
				   decompressed_length - src, dest + MIN (pos, cap), room, limit - pos, p_rsrc, &rlen);
	  goto end;
	}

      /* a char is at most 4 bytes and has a code of 1 byte at least */
      want = src + 4 * MAX (limit - pos, 1) + 4;
      if (want < decompressed_length && want <= (int) sizeof (part))
	{
	  size = LZ4_decompress_safe_partial (buf.ptr, part, compressed_length, want, (int) sizeof (part));
	  if (size >= want)
	    {
	      if (kind == LANG_SORT_KEY_UTF8)
		{
		  /* without the last char, which may be cut */
		  for (size--; size > 0 && ((unsigned char) part[size] & 0xC0) == 0x80; size--)
		    {
		      ;
		    }
		}
	      if (size > src)
		{
		  len = lang_sort_key_put (coll, kind, key->nk_ti, (const unsigned char *) part + src, size - src,
					   dest + MIN (pos, cap), room, limit - pos, p_rsrc, &rlen);
		  if (len >= limit - pos)
		    {
		      goto end;
		    }
		  rsrc = rlen = 0;
		}
	    }
	}

      /* the sort makes the key a second time and counts on the same length */
      cubmem::no_refusal scope (decompressed_length + 1);
      string = (char *) db_private_alloc (NULL, decompressed_length + 1);
      if (string == NULL)
	{
	  return -1;
	}
      if (pr_get_compressed_data_from_buffer (&buf, string, compressed_length, decompressed_length) != NO_ERROR)
	{
	  db_private_free_and_init (NULL, string);
	  return -1;
	}
      assert (src <= decompressed_length);
      len = lang_sort_key_put (coll, kind, key->nk_ti, (const unsigned char *) string + src,
			       decompressed_length - src, dest + MIN (pos, cap), room, limit - pos, p_rsrc, &rlen);
      db_private_free_and_init (NULL, string);
    }

end:
  if (len < 0)
    {
      return -1;
    }
  if (p_rsrc != NULL)
    {
      resume->src = src + rsrc;
      resume->pos = pos + rlen;
    }
  return pos + len;
}

/*
 * qfile_sort_nk_put_key () - write the bytes of one key (its marker and value) from pos
 *   return: the position past them, or -1 on error; only the bytes before cap are written, and a string stops at limit
 *   src(in): -1, or for a string, the bytes of it whose key is before pos (its marker and those are not written again)
 *   resume(in/out): if not NULL, for a string, where the key can go on from within cap, when that is past it
 */
static QFILE_SORT_NK_INLINE int
qfile_sort_nk_put_key (const SUBKEY_INFO * key, const char *data, bool is_null, unsigned char *dest, int pos, int cap,
		       int limit, int src, QFILE_SORT_NK_RESUME * resume)
{
  int start;

  if (src >= 0)
    {
      /* on in a string */
      assert (!is_null && key->nk_kind == QFILE_SORT_NK_STRING);
      start = pos;
      pos = qfile_sort_nk_put_string (key, data, dest, pos, cap, limit, src, resume);
      goto end;
    }
  if (is_null)
    {
      QFILE_SORT_NK_PUT (dest, pos, cap, key->is_nulls_first ? QFILE_SORT_NK_NULL_FIRST : QFILE_SORT_NK_NULL_LAST);
      return pos;
    }
  QFILE_SORT_NK_PUT (dest, pos, cap, QFILE_SORT_NK_VALUE);

  start = pos;
  switch (key->nk_kind)
    {
    case QFILE_SORT_NK_SHORT:
      {
	unsigned int v = (unsigned short) OR_GET_SHORT (data) ^ 0x8000;
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, v, 2);
      }
      break;

    case QFILE_SORT_NK_INT:
      {
	unsigned int v = (unsigned int) OR_GET_INT (data) ^ 0x80000000U;
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, v, 4);
      }
      break;

    case QFILE_SORT_NK_BIGINT:
      {
	DB_BIGINT b;
	UINT64 v;
	OR_GET_BIGINT (data, &b);
	v = (UINT64) b ^ ((UINT64) 1 << 63);
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, v, 8);
      }
      break;

    case QFILE_SORT_NK_FLOAT:
      {
	float f;
	UINT32 v;
	OR_GET_FLOAT (data, &f);
	if (isnan (f))
	  {
	    v = 0xFFFFFFFFU;
	  }
	else
	  {
	    if (f == 0.0f)
	      {
		f = 0.0f;	/* -0.0 equals 0.0 */
	      }
	    memcpy (&v, &f, sizeof (v));
	    v = (v & 0x80000000U) ? ~v : (v | 0x80000000U);
	  }
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, v, 4);
      }
      break;

    case QFILE_SORT_NK_DOUBLE:
    case QFILE_SORT_NK_MONETARY:
      {
	double d;
	UINT64 v;
	if (key->nk_kind == QFILE_SORT_NK_DOUBLE)
	  {
	    OR_GET_DOUBLE (data, &d);
	  }
	else
	  {
	    DB_MONETARY m;
	    OR_GET_MONETARY (data, &m);
	    d = m.amount;
	  }
	if (isnan (d))
	  {
	    v = ~(UINT64) 0;
	  }
	else
	  {
	    if (d == 0.0)
	      {
		d = 0.0;
	      }
	    memcpy (&v, &d, sizeof (v));
	    v = (v & ((UINT64) 1 << 63)) ? ~v : (v | ((UINT64) 1 << 63));
	  }
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, v, 8);
      }
      break;

    case QFILE_SORT_NK_UINT32:
      {
	/* DB_DATE, DB_TIME and DB_TIMESTAMP are unsigned int, compared as such (OR_GET_DATE/TIME/UTIME) */
	unsigned int v = (unsigned int) OR_GET_INT (data);
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, v, 4);
      }
      break;

    case QFILE_SORT_NK_DATETIME:
      {
	DB_DATETIME dt;
	OR_GET_DATETIME (data, &dt);
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, (unsigned int) dt.date, 4);
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, (unsigned int) dt.time, 4);
      }
      break;

    case QFILE_SORT_NK_ENUM:
      {
	unsigned int v = (unsigned short) OR_GET_SHORT (data);
	QFILE_SORT_NK_PUT_BE (dest, pos, cap, v, 2);
      }
      break;

    case QFILE_SORT_NK_NUMERIC:
      pos = qfile_sort_nk_put_numeric (data, dest, pos, cap);
      break;

    case QFILE_SORT_NK_STRING:
      pos = qfile_sort_nk_put_string (key, data, dest, pos, cap, limit, 0, resume);
      break;

    default:
      assert (false);
      return -1;
    }

end:
  if (pos < 0)
    {
      return -1;
    }
  if (key->is_desc)
    {
      int j;
      for (j = start; j < MIN (pos, cap); j++)
	{
	  dest[j] = ~dest[j];
	}
    }
  return pos;
}

/*
 * qfile_sort_rec_nk_internal () - qfile_sort_rec_nk () and qfile_sort_rec_nk_from ()
 *   src(in): -1, or the bytes of the string of key whose key is before pos
 *   resume(out): if not NULL, the last place within cap the normalized key can go on from
 */
static QFILE_SORT_NK_INLINE int
qfile_sort_rec_nk_internal (const SORTKEY_INFO * key_info_p, const char *rec, int key, int pos, int src,
			    int *key_start, unsigned char *dest, int cap, QFILE_SORT_NK_RESUME * resume)
{
  const SORT_REC *sort_rec = (const SORT_REC *) rec;
  QFILE_TUPLE_RECORD slot = QFILE_TUPLE_RECORD_INITIALIZER;
  const char *data;
  int len, i;
  bool is_null;

  assert (key_info_p->nk_nkeys > 0);
  assert (key >= 0 && key < key_info_p->nk_nkeys && pos >= 0);

  if (key_info_p->use_original)
    {
      /* P_sort_key: the key mini tuple */
      qfile_slot_set_tuple_ptr_and_layout (&slot, PTR_ALIGN (&(sort_rec->s.original.body[0]), MAX_ALIGNMENT), 0,
					   &key_info_p->key_tl);
    }

  for (i = key; i < key_info_p->nk_nkeys && pos <= cap; i++)
    {
      if (key_start != NULL)
	{
	  key_start[i] = pos;
	}
      if (resume != NULL)
	{
	  resume->key = i;
	  resume->pos = pos;
	  resume->src = src;
	}
      if (key_info_p->use_original)
	{
	  data = qfile_slot_get_column_data (&slot, i, &len, &is_null);
	}
      else
	{
	  /* A_sort_key: offset[] (0 = NULL) */
	  is_null = (sort_rec->s.offset[i] == 0);
	  data = is_null ? NULL : rec + sort_rec->s.offset[i];
	}
      pos = qfile_sort_nk_put_key (&key_info_p->key[i], data, is_null, dest, pos, cap, cap + 1, src, resume);
      if (pos < 0)
	{
	  return -1;
	}
      src = -1;
    }

  return pos;
}

/*
 * qfile_sort_rec_nk () - build the first bytes of the normalized key of a sort record from its key columns
 *   return: the length of the normalized key, or a value above cap when it is longer (the encoding stops there); -1 on
 *           error
 *   key_info_p(in): with nk_nkeys > 0
 *   rec(in): the sort record
 *   key(in), pos(in): start with the key of this index, whose bytes start at pos (0 and 0 for the whole key; the
 *                     bytes of each key are told apart from those of a longer value, so records whose first pos bytes
 *                     are equal have their keys start at the same places there)
 *   key_start(out): if not NULL, where the bytes of each key from key on start, for the keys started before cap
 *   dest(out): bytes [pos, cap) of the normalized key (fewer when it is shorter)
 *   cap(in): how many bytes are wanted
 */
int
qfile_sort_rec_nk (const SORTKEY_INFO * key_info_p, const char *rec, int key, int pos, int *key_start,
		   unsigned char *dest, int cap)
{
  return qfile_sort_rec_nk_internal (key_info_p, rec, key, pos, -1, key_start, dest, cap, NULL);
}

/*
 * qfile_sort_rec_nk_from () - qfile_sort_rec_nk () from a place an earlier build of the same record gave, so the bytes
 *   before it are not built again
 *   return: as qfile_sort_rec_nk ()
 *   resume(in/out): in: where to go on from ({0, 0, -1}: the start); out: the last place within cap to go on from
 *   key_start(out): as qfile_sort_rec_nk () (for the key resume->key and after it)
 *   dest(out): bytes [resume->pos, cap) of the normalized key
 */
int
qfile_sort_rec_nk_from (const SORTKEY_INFO * key_info_p, const char *rec, QFILE_SORT_NK_RESUME * resume,
			int *key_start, unsigned char *dest, int cap)
{
  assert (resume->pos <= cap);
  return qfile_sort_rec_nk_internal (key_info_p, rec, resume->key, resume->pos, resume->src, key_start, dest, cap,
				     resume);
}

/*
 * qfile_sort_rec_cmp_from () - qfile_compare_partial_sort_record () of two sort records whose keys before start are
 *   known to be equal (their normalized keys are equal and hold those keys whole): the keys from start on
 *   key_info_p(in): with use_original (P_sort_key)
 *   start(in): the first key compared
 */
int
qfile_sort_rec_cmp_from (SORTKEY_INFO * key_info_p, const char *rec0, const char *rec1, int start)
{
  const QFILE_TUPLE_VALUE_TYPE_LIST *type_list = &key_info_p->key_tl;
  const SORT_REC *k0 = (const SORT_REC *) rec0;
  const SORT_REC *k1 = (const SORT_REC *) rec1;
  const char *t0, *t1, *b0, *b1, *d0, *d1;
  int i, n = key_info_p->nkeys, order = 0, off0 = 0, off1 = 0, l0, l1, h0, h1;

  assert (key_info_p->use_original && start >= 0 && start <= n);

  t0 = PTR_ALIGN (&(k0->s.original.body[0]), MAX_ALIGNMENT);
  t1 = PTR_ALIGN (&(k1->s.original.body[0]), MAX_ALIGNMENT);
  if (!QFILE_GET_TUPLE_HAS_NULL (t0) && !QFILE_GET_TUPLE_HAS_NULL (t1))
    {
      /* as the second tier of qfile_compare_partial_sort_record (): walk the key mini tuples, comparing from start */
      b0 = t0 + type_list->data_offset[0];
      b1 = t1 + type_list->data_offset[0];
      for (i = 0; i < n; i++)
	{
	  const QFILE_COL_LAYOUT *c = &type_list->column_layout_array[i];
	  SUBKEY_INFO *key = &key_info_p->key[i];

	  if (c->kind == QFILE_COL_FIXED)
	    {
	      off0 = DB_ALIGN (off0, c->alignby);
	      off1 = DB_ALIGN (off1, c->alignby);
	      d0 = b0 + off0;
	      d1 = b1 + off1;
	      l0 = l1 = c->size;
	      off0 += c->size;
	      off1 += c->size;
	    }
	  else if (c->value_format == QFILE_VALUE_DIRECT)
	    {
	      l0 = qfile_var_hdr_decode (b0 + off0, &h0);
	      l1 = qfile_var_hdr_decode (b1 + off1, &h1);
	      d0 = b0 + off0 + h0;
	      d1 = b1 + off1 + h1;
	      off0 += h0 + l0;
	      off1 += h1 + l1;
	    }
	  else
	    {
	      break;
	    }
	  if (i < start)
	    {
	      continue;
	    }

	  if (key->use_cmp_dom)
	    {
	      order = qfile_compare_with_interpolation_domain (c, d0, l0, d1, l1, key, key_info_p);
	    }
	  else
	    {
	      order = (*key->sort_f) ((void *) d0, (void *) d1, key->col_dom, 0, 1, NULL);
	    }
	  if (key->is_desc)
	    {
	      order = -order;
	    }
	  if (order != 0)
	    {
	      return order;
	    }
	}
      if (i == n)
	{
	  return 0;
	}
      /* a COMPOSITE key: the general way from the key it is at */
      start = MAX (start, i);
    }

  {
    QFILE_TUPLE_RECORD s0 = QFILE_TUPLE_RECORD_INITIALIZER;
    QFILE_TUPLE_RECORD s1 = QFILE_TUPLE_RECORD_INITIALIZER;
    bool null0, null1;

    qfile_slot_set_tuple_ptr_and_layout (&s0, (char *) t0, 0, &key_info_p->key_tl);
    qfile_slot_set_tuple_ptr_and_layout (&s1, (char *) t1, 0, &key_info_p->key_tl);
    for (i = start; i < n; i++)
      {
	const QFILE_COL_LAYOUT *c = &key_info_p->key_tl.column_layout_array[i];

	d0 = qfile_slot_get_column_data (&s0, i, &l0, &null0);
	d1 = qfile_slot_get_column_data (&s1, i, &l1, &null1);
	if (!null0 && !null1)
	  {
	    if (key_info_p->key[i].use_cmp_dom)
	      {
		order = qfile_compare_with_interpolation_domain (c, d0, l0, d1, l1, &key_info_p->key[i], key_info_p);
	      }
	    else
	      {
		order = (*key_info_p->key[i].sort_f) ((void *) d0, (void *) d1, key_info_p->key[i].col_dom, 0, 1, NULL);
	      }
	    order = key_info_p->key[i].is_desc ? -order : order;
	  }
	else
	  {
	    order = qfile_compare_with_null_value (null0 ? 0 : 1, null1 ? 0 : 1, key_info_p->key[i]);
	  }
	if (order != 0)
	  {
	    return order;
	  }
      }
  }
  return 0;
}

/*
 * qfile_sort_rec_same_keys () - whether two sort records hold the same key bytes, so their keys are equal; false when
 *   that is not known cheaply (the keys may still be equal)
 */
bool
qfile_sort_rec_same_keys (const SORTKEY_INFO * key_info_p, const char *rec1, const char *rec2)
{
  const QFILE_TUPLE_VALUE_TYPE_LIST *type_list = &key_info_p->key_tl;
  const char *t1, *t2, *bm, *b1, *b2;
  int len, data, off = 0, w, h, i;
  bool has_null;

  if (!key_info_p->use_original)
    {
      return false;
    }

  /* P_sort_key: the key mini tuples; the length word (with the null flag), the null bitmap and the bytes of each key
   * value, column by column: the padding between them is left as the sort buffer held it (qfile_tuple_fill ()) */
  t1 = PTR_ALIGN (&(((const SORT_REC *) rec1)->s.original.body[0]), MAX_ALIGNMENT);
  t2 = PTR_ALIGN (&(((const SORT_REC *) rec2)->s.original.body[0]), MAX_ALIGNMENT);
  if (OR_GET_INT (t1 + QFILE_TUPLE_LENGTH_OFFSET) != OR_GET_INT (t2 + QFILE_TUPLE_LENGTH_OFFSET))
    {
      return false;
    }
  len = QFILE_GET_TUPLE_LENGTH (t1);
  has_null = QFILE_GET_TUPLE_HAS_NULL (t1);
  bm = t1 + type_list->hdr_size;
  if (has_null && memcmp (bm, t2 + type_list->hdr_size, type_list->bitmap_size) != 0)
    {
      return false;
    }
  data = type_list->data_offset[has_null ? 1 : 0];
  b1 = t1 + data;
  b2 = t2 + data;
  for (i = 0; i < type_list->type_cnt; i++)
    {
      const QFILE_COL_LAYOUT *c = &type_list->column_layout_array[i];

      if (has_null && !QFILE_BITMAP_IS_BOUND (bm, i))
	{
	  /* NULL: no bytes */
	  continue;
	}
      if (c->kind == QFILE_COL_FIXED)
	{
	  off = DB_ALIGN (off, c->alignby);
	  w = c->size;
	}
      else if (c->value_format == QFILE_VALUE_DIRECT)
	{
	  /* the length header of the other value is compared with the bytes */
	  w = qfile_var_hdr_decode (b1 + off, &h);
	  w += h;
	}
      else
	{
	  /* a layout not walked here: the rest as bytes */
	  return memcmp (b1 + off, b2 + off, len - data - off) == 0;
	}
      if (memcmp (b1 + off, b2 + off, w) != 0)
	{
	  return false;
	}
      off += w;
    }
  return true;
}

/*
 * qfile_sort_nk_key_info () - the key info of a sort whose records the comparator cmp_fn orders as their normalized
 *   keys do (the sort module's in-buffer sort), or NULL
 */
SORTKEY_INFO *
qfile_sort_nk_key_info (SORT_CMP_FUNC * cmp_fn, void *cmp_arg)
{
  SORTKEY_INFO *key_info_p = (SORTKEY_INFO *) cmp_arg;

  if ((cmp_fn != &qfile_compare_partial_sort_record && cmp_fn != &qfile_compare_all_sort_record) || cmp_arg == NULL)
    {
      return NULL;
    }
  if (key_info_p->nk_nkeys <= 0 || key_info_p->nkeys != key_info_p->nk_key_cnt)
    {
      return NULL;
    }
  return key_info_p;
}


/* qfile_make_sort_key () -
 *   return:
 *   info(in):
 *   key(in):
 *   input_scan(in):
 *   tplrec(in):
 */
SORT_STATUS
qfile_make_sort_key (THREAD_ENTRY * thread_p, SORTKEY_INFO * key_info_p, RECDES * key_record_p,
		     QFILE_LIST_SCAN_ID * input_scan_p, QFILE_TUPLE_RECORD * tuple_record_p)
{
  SCAN_CODE scan_status;
  SORT_STATUS status;
  QFILE_TUPLE_POSITION saved_position;
  int length;

  /* remember where the scan stands so a SORT_REC_DOESNT_FIT retry can re-read this tuple without stepping back */
  qfile_save_current_scan_tuple_position (input_scan_p, &saved_position);

  scan_status = qfile_scan_list_next (thread_p, input_scan_p, tuple_record_p, PEEK);
  if (scan_status != S_SUCCESS)
    {
      qfile_sort_carry_end (key_info_p);
      return ((scan_status == S_END) ? SORT_NOMORE_RECS : SORT_ERROR_OCCURRED);
    }

  length = qfile_build_sort_rec (key_info_p, tuple_record_p, key_record_p, &input_scan_p->curr_vpid,
				 input_scan_p->curr_offset);
  if (length < 0)
    {
      return SORT_ERROR_OCCURRED;
    }
  key_record_p->length = length;

  if (length <= key_record_p->area_size)
    {
      status = SORT_SUCCESS;
    }
  else
    {
      /* un-read: jump back to the saved position so the retry re-reads this tuple */
      scan_status = qfile_jump_scan_tuple_position (thread_p, input_scan_p, &saved_position, tuple_record_p, PEEK);
      status = ((scan_status == S_ERROR) ? SORT_ERROR_OCCURRED : SORT_REC_DOESNT_FIT);
    }

  return status;
}

/*
 * qfile_build_sort_rec () - fill the SORT_REC for the list tuple in tuple_slot.
 *   return: required record length (the record is complete only when it is <= key_record_p->area_size, the
 *           SORT_REC_DOESNT_FIT protocol of the sort module), or ER_FAILED
 *   P_sort_key: header = original tuple position (vpid, tuple_offset), body = key mini tuple assembled with
 *               key_info_p->key_tl (one 8-byte aligned tuple of the key columns only); when the tuple is carried,
 *               the columns that are no key follow 8-byte aligned as one mini tuple laid out by key_info_p->rest_tl
 *               (at most QFILE_SORT_REC_CARRY_MAX_SIZE bytes) and the header says so (SORT_REC_HAS_TUPLE)
 *   A_sort_key: header = offset[] (0 = NULL), body = QFILE_SORT_REC_A_* slots in key order
 */
static int
qfile_build_sort_rec (SORTKEY_INFO * key_info_p, QFILE_TUPLE_RECORD * tuple_slot, RECDES * key_record_p,
		      const VPID * vpid, int tuple_offset)
{
  SORT_REC *sort_record_p = (SORT_REC *) key_record_p->data;
  QFILE_TUPLE_COL_SRC src_buf[QFILE_COL_SRC_STACK], *src;
  QFILE_TUPLE_COL_SRC rest_buf[QFILE_COL_SRC_STACK], *rest;
  int nkeys = key_info_p->nkeys;
  int nrest = key_info_p->rest_tl.type_cnt;
  int i, length, size, slot;
  char *data;
  const char *body;
  int len, rest_size, rest_start;
  bool is_null, has_null, rest_has_null, can_carry, carry_tuple;

  src = QFILE_COL_SRC_ACQUIRE (src_buf, nkeys);
  if (src == NULL)
    {
      return ER_FAILED;
    }

  sort_record_p->next = NULL;

  for (i = 0; i < nkeys; i++)
    {
      body = qfile_slot_get_column_data (tuple_slot, key_info_p->key[i].col, &len, &is_null);
      qfile_col_src_set_raw (&src[i], body, len, is_null);
    }

  if (key_info_p->use_original)
    {
      /* P_sort_key: body start, aligned to 8 bytes */
      data = &(sort_record_p->s.original.body[0]);
      data = PTR_ALIGN (data, MAX_ALIGNMENT);
      length = CAST_BUFLEN (data - key_record_p->data);

      size = qfile_tuple_size (&key_info_p->key_tl, src, nkeys, &has_null);
      if (size < 0)
	{
	  QFILE_COL_SRC_RELEASE (src, src_buf);
	  return ER_FAILED;
	}
      length += size;

      /* the columns that are no sort key ride behind the key body when they are short, so the sorted output need not
       * fix its input page again; the keys are not carried twice */
      rest = NULL;
      rest_size = 0;
      rest_has_null = false;
      can_carry = false;
      if (key_info_p->carry_tuple != SORT_CARRY_NO)
	{
	  rest = QFILE_COL_SRC_ACQUIRE (rest_buf, nrest);
	  if (rest == NULL)
	    {
	      QFILE_COL_SRC_RELEASE (src, src_buf);
	      return ER_FAILED;
	    }
	  for (i = 0; i < nrest; i++)
	    {
	      body = qfile_slot_get_column_data (tuple_slot, key_info_p->rest_col[i], &len, &is_null);
	      qfile_col_src_set_raw (&rest[i], body, len, is_null);
	    }
	  rest_size = qfile_tuple_size (&key_info_p->rest_tl, rest, nrest, &rest_has_null);
	  if (rest_size < 0)
	    {
	      QFILE_COL_SRC_RELEASE (rest, rest_buf);
	      QFILE_COL_SRC_RELEASE (src, src_buf);
	      return ER_FAILED;
	    }
	}
      rest_start = DB_ALIGN (length, MAX_ALIGNMENT);
      can_carry = (rest != NULL && rest_size <= QFILE_SORT_REC_CARRY_MAX_SIZE && rest_start <= INT16_MAX);
      carry_tuple = (can_carry && key_info_p->carry_tuple == SORT_CARRY_YES);
      if (carry_tuple)
	{
	  length = rest_start + rest_size;
	}

      if (length <= key_record_p->area_size)
	{
	  if (carry_tuple)
	    {
	      sort_record_p->s.original.pageid = NULL_PAGEID;
	      sort_record_p->s.original.volid = NULL_VOLID;
	      sort_record_p->s.original.offset = rest_start;
	      if (qfile_tuple_fill (&key_info_p->rest_tl, rest, nrest, key_record_p->data + rest_start, rest_size,
				    rest_has_null) != NO_ERROR)
		{
		  QFILE_COL_SRC_RELEASE (rest, rest_buf);
		  QFILE_COL_SRC_RELEASE (src, src_buf);
		  return ER_FAILED;
		}
	    }
	  else
	    {
	      sort_record_p->s.original.pageid = vpid->pageid;
	      sort_record_p->s.original.volid = vpid->volid;
	      sort_record_p->s.original.offset = tuple_offset;
	    }
	  if (qfile_tuple_fill (&key_info_p->key_tl, src, nkeys, data, size, has_null) != NO_ERROR)
	    {
	      if (rest != NULL)
		{
		  QFILE_COL_SRC_RELEASE (rest, rest_buf);
		}
	      QFILE_COL_SRC_RELEASE (src, src_buf);
	      return ER_FAILED;
	    }

	  if (key_info_p->carry_tuple == SORT_CARRY_UNDECIDED)
	    {
	      qfile_sort_carry_add_sample (key_info_p, key_record_p->data, length, vpid, rest_size, can_carry);
	    }
	}
      if (rest != NULL)
	{
	  QFILE_COL_SRC_RELEASE (rest, rest_buf);
	}
    }
  else
    {
      /* A_sort_key: offset map, then one slot per non-NULL key */
      data = (char *) &sort_record_p->s.offset[nkeys];
      data = PTR_ALIGN (data, MAX_ALIGNMENT);
      length = CAST_BUFLEN (data - key_record_p->data);

      for (i = 0; i < nkeys; i++)
	{
	  if (src[i].is_null)
	    {
	      if (length <= key_record_p->area_size)
		{
		  sort_record_p->s.offset[i] = 0;
		}
	      continue;
	    }

	  slot = QFILE_SORT_REC_A_SLOT (src[i].len);
	  if (length + slot <= key_record_p->area_size)
	    {
	      sort_record_p->s.offset[i] = length + QFILE_SORT_REC_A_HDR;
	      OR_PUT_INT (data, src[i].len);
	      memcpy (data + QFILE_SORT_REC_A_HDR, src[i].data, src[i].len);
	    }
	  /* always account for the slot, even when it did not fit: that tells the caller the size it needs */
	  length += slot;
	  data += slot;
	}
    }

  QFILE_COL_SRC_RELEASE (src, src_buf);
  return length;
}

/* qfile_generate_sort_tuple () -
 *   return:
 *   info(in):
 *   sort_rec(in):
 *   output_recdes(out):
 */
QFILE_TUPLE
qfile_generate_sort_tuple (SORTKEY_INFO * key_info_p, SORT_REC * sort_record_p, RECDES * output_recdes_p,
			   QFILE_TUPLE_VALUE_TYPE_LIST * out_tl)
{
  QFILE_TUPLE_COL_SRC src_buf[QFILE_COL_SRC_STACK], *src;
  int nkeys = key_info_p->nkeys;
  int size;
  bool has_null;
  char *tuple_p;

  /* an A_sort_key holds every list column, so the key mini tuple descriptor is the list layout */
  assert (!key_info_p->use_original);

  src = QFILE_COL_SRC_ACQUIRE (src_buf, nkeys);
  if (src == NULL)
    {
      return NULL;
    }
  (void) qfile_sort_rec_a_sources (key_info_p, sort_record_p, src);

  size = qfile_tuple_size (out_tl, src, nkeys, &has_null);
  if (size < 0)
    {
      QFILE_COL_SRC_RELEASE (src, src_buf);
      return NULL;
    }

  if (output_recdes_p->area_size < size)
    {
      if (output_recdes_p->area_size == 0)
	{
	  tuple_p = (char *) db_private_alloc (NULL, size);
	}
      else
	{
	  tuple_p = (char *) db_private_realloc (NULL, output_recdes_p->data, size);
	}

      if (tuple_p == NULL)
	{
	  QFILE_COL_SRC_RELEASE (src, src_buf);
	  return NULL;
	}

      output_recdes_p->data = tuple_p;
      output_recdes_p->area_size = size;
    }

  tuple_p = output_recdes_p->data;
  if (qfile_tuple_fill (out_tl, src, nkeys, tuple_p, size, has_null) != NO_ERROR)
    {
      tuple_p = NULL;
    }

  QFILE_COL_SRC_RELEASE (src, src_buf);
  return tuple_p;
}

/*
 * qfile_sort_rec_a_sources () - stage the columns of an A_sort_key record as column sources in list column order
 *   (key i sits at list column key[i].permuted_col's position: src[permuted order]).
 *   return: src
 */
static QFILE_TUPLE_COL_SRC *
qfile_sort_rec_a_sources (SORTKEY_INFO * key_info_p, SORT_REC * sort_record_p, QFILE_TUPLE_COL_SRC * src)
{
  int nkeys = key_info_p->nkeys;
  int i, c, off;

  for (i = 0; i < nkeys; i++)
    {
      c = key_info_p->key[i].permuted_col;
      off = sort_record_p->s.offset[c];
      if (off == 0)
	{
	  qfile_col_src_set_raw (&src[i], NULL, 0, true);
	}
      else
	{
	  qfile_col_src_set_raw (&src[i], (char *) sort_record_p + off, QFILE_SORT_REC_A_LEN (sort_record_p, off),
				 false);
	}
    }

  return src;
}

/*
 * qfile_generate_carried_tuple () - rebuild the original tuple of a P_sort_key that carries it (SORT_REC_HAS_TUPLE)
 *   from its key columns and its carried columns, in list column order.
 *   return: the tuple, in output_recdes_p (grown as needed), or NULL on error
 *   out_tl(in): layout-ready descriptor of the list the tuple belongs to (the sort input list's columns)
 */
QFILE_TUPLE
qfile_generate_carried_tuple (SORTKEY_INFO * key_info_p, SORT_REC * sort_record_p, RECDES * output_recdes_p,
			      QFILE_TUPLE_VALUE_TYPE_LIST * out_tl)
{
  QFILE_TUPLE_RECORD key_slot = QFILE_TUPLE_RECORD_INITIALIZER;
  QFILE_TUPLE_RECORD rest_slot = QFILE_TUPLE_RECORD_INITIALIZER;
  QFILE_TUPLE_COL_SRC src_buf[QFILE_COL_SRC_STACK], *src;
  int ncols = key_info_p->col_cnt;
  int c, k, len, size;
  const char *body;
  bool is_null, has_null;
  char *tuple_p;

  assert (key_info_p->use_original && SORT_REC_HAS_TUPLE (sort_record_p));
  assert (out_tl->type_cnt == ncols);

  src = QFILE_COL_SRC_ACQUIRE (src_buf, ncols);
  if (src == NULL)
    {
      return NULL;
    }

  qfile_slot_set_tuple_ptr_and_layout (&key_slot, PTR_ALIGN (&(sort_record_p->s.original.body[0]), MAX_ALIGNMENT), 0,
				       &key_info_p->key_tl);
  qfile_slot_set_tuple_ptr_and_layout (&rest_slot, SORT_REC_REST (sort_record_p), 0, &key_info_p->rest_tl);
  for (c = 0; c < ncols; c++)
    {
      k = key_info_p->col_src[c];
      if (k >= 0)
	{
	  body = qfile_slot_get_column_data (&key_slot, k, &len, &is_null);
	}
      else
	{
	  body = qfile_slot_get_column_data (&rest_slot, -1 - k, &len, &is_null);
	}
      qfile_col_src_set_raw (&src[c], body, len, is_null);
    }

  size = qfile_tuple_size (out_tl, src, ncols, &has_null);
  if (size < 0)
    {
      QFILE_COL_SRC_RELEASE (src, src_buf);
      return NULL;
    }

  if (output_recdes_p->area_size < size)
    {
      if (output_recdes_p->area_size == 0)
	{
	  tuple_p = (char *) db_private_alloc (NULL, size);
	}
      else
	{
	  tuple_p = (char *) db_private_realloc (NULL, output_recdes_p->data, size);
	}

      if (tuple_p == NULL)
	{
	  QFILE_COL_SRC_RELEASE (src, src_buf);
	  return NULL;
	}

      output_recdes_p->data = tuple_p;
      output_recdes_p->area_size = size;
    }

  tuple_p = output_recdes_p->data;
  if (qfile_tuple_fill (out_tl, src, ncols, tuple_p, size, has_null) != NO_ERROR)
    {
      tuple_p = NULL;
    }

  QFILE_COL_SRC_RELEASE (src, src_buf);
  return tuple_p;
}

/*
 * qfile_sort_carry_add_sample () - account for an input tuple while tuple carrying is undecided, and decide when the
 *   sample is complete. See QFILE_SORT_CARRY_STRIDE.
 *   sort_rec(in): the P_sort_key record just built for the tuple at vpid, length bytes, not carrying the tuple
 *   carry_length(in): the length its carried columns would add to the record
 *   can_carry(in): whether those columns are short enough to be carried; only such tuples are sampled
 */
static void
qfile_sort_carry_add_sample (SORTKEY_INFO * key_info_p, const char *sort_rec, int length, const VPID * vpid,
			     int carry_length, bool can_carry)
{
  QFILE_SORT_CARRY_SAMPLE *sample = key_info_p->carry_sample;
  int slot;

  if (sample == NULL)
    {
      sample = (QFILE_SORT_CARRY_SAMPLE *) db_private_alloc (NULL, sizeof (QFILE_SORT_CARRY_SAMPLE));
      if (sample == NULL)
	{
	  /* not worth an error: keep sorting by position */
	  er_clear ();
	  key_info_p->carry_tuple = SORT_CARRY_NO;
	  return;
	}
      sample->n_samples = 0;
      sample->n_tuples = 0;
      sample->n_pages = 0;
      sample->carry_bytes = 0;
      VPID_SET_NULL (&sample->last_vpid);
      sample->area_used = 0;
      key_info_p->carry_sample = sample;
    }

  if (!VPID_EQ (vpid, &sample->last_vpid))
    {
      sample->n_pages++;
      sample->last_vpid = *vpid;
    }

  slot = DB_ALIGN (length, MAX_ALIGNMENT);
  if (can_carry && sample->n_tuples % QFILE_SORT_CARRY_STRIDE == 0
      && sample->area_used + slot <= QFILE_SORT_CARRY_AREA_SIZE)
    {
      sample->rec[sample->n_samples] = (SORT_REC *) ((char *) sample->area + sample->area_used);
      memcpy (sample->rec[sample->n_samples], sort_rec, length);
      sample->pos[sample->n_samples] = sample->n_tuples;
      sample->n_samples++;
      sample->carry_bytes += carry_length;
      sample->area_used += slot;
    }
  sample->n_tuples++;

  if (sample->n_samples == QFILE_SORT_CARRY_SAMPLES || sample->n_tuples >= QFILE_SORT_CARRY_MAX_TUPLES
      || sample->area_used + slot > QFILE_SORT_CARRY_AREA_SIZE)
    {
      qfile_sort_carry_decide (key_info_p);
    }
}

/*
 * qfile_sort_carry_decide () - decide on tuple carrying from the sample, and release it.
 *   Neighbours in the sorted sample that are d input positions apart stand for sorted tuples about
 *   d / QFILE_SORT_CARRY_STRIDE positions apart, which move to another page with probability (positions / tuples per
 *   page), at most 1.
 */
static void
qfile_sort_carry_decide (SORTKEY_INFO * key_info_p)
{
  QFILE_SORT_CARRY_SAMPLE *sample = key_info_p->carry_sample;
  int order[QFILE_SORT_CARRY_SAMPLES];
  double tuples_per_page, distance, page_moves;
  int i, n;

  if (sample == NULL)
    {
      return;
    }

  n = sample->n_samples;
  if (n < QFILE_SORT_CARRY_MIN_SAMPLES)
    {
      key_info_p->carry_tuple = SORT_CARRY_NO;
    }
  else
    {
      for (i = 0; i < n; i++)
	{
	  order[i] = i;
	}
      // *INDENT-OFF*
      std::sort (order, order + n, [sample, key_info_p] (int a, int b)
        {
          return qfile_compare_partial_sort_record (&sample->rec[a], &sample->rec[b], key_info_p) < 0;
        });
      // *INDENT-ON*

      tuples_per_page = (double) sample->n_tuples / MAX (sample->n_pages, 1);
      page_moves = 0;
      for (i = 1; i < n; i++)
	{
	  distance = (double) abs (sample->pos[order[i]] - sample->pos[order[i - 1]]) / QFILE_SORT_CARRY_STRIDE;
	  page_moves += MIN (1.0, distance / tuples_per_page);
	}

      key_info_p->carry_tuple =
	((page_moves / (n - 1)) * QFILE_SORT_CARRY_BYTES_PER_MOVE >=
	 (double) sample->carry_bytes / n ? SORT_CARRY_YES : SORT_CARRY_NO);
    }

  db_private_free_and_init (NULL, key_info_p->carry_sample);
}

/*
 * qfile_sort_carry_end () - the input of the sort is exhausted: drop the sample of an undecided sort. The sample is on
 *   the private heap of the thread that reads the input, so that thread must call this.
 */
void
qfile_sort_carry_end (SORTKEY_INFO * key_info_p)
{
  if (key_info_p->carry_sample != NULL)
    {
      db_private_free_and_init (NULL, key_info_p->carry_sample);
    }
}

#if defined (SERVER_MODE)
/*
 * sector_page_iterator
 */

// *INDENT-OFF*
sector_page_iterator::sector_page_iterator ()
{
  m_membuf_index = -1;
  m_sector_index = -1;
  m_current_bitmap = 0;
  VSID_SET_NULL (&m_current_vsid);
  VPID_SET_NULL (&m_last_vpid);
  m_current_tfile = NULL;
  m_failed = false;
}

PAGE_PTR
sector_page_iterator::get_next_page (THREAD_ENTRY * thread_p, QFILE_LIST_SECTOR_SCAN_INFO & sector_scan)
{
  QFILE_LIST_SECTOR_INFO *sinfo = &sector_scan.sector_info;
  FILE_PARTIAL_SECTOR *sectors = sinfo->sectors;
  void **tfiles = sinfo->tfiles;
  int sector_index;

  /* Phase 1: membuf pages — the CAS winner claims the entire membuf region */
  while (true)
    {
      if (m_membuf_index >= 0)
	{
	  if (m_membuf_index <= sinfo->membuf_tfile->membuf_last)
	    {
	      VPID vpid;
	      vpid.volid = NULL_VOLID;
	      vpid.pageid = m_membuf_index++;

	      PAGE_PTR page = qmgr_get_old_page_read_only (thread_p, &vpid, sinfo->membuf_tfile);
	      if (page == NULL)
		{
		  assert_release_error (er_errid () != NO_ERROR);
		  m_failed = true;
		  return NULL;
		}

	      if (QFILE_GET_TUPLE_COUNT (page) == QFILE_OVERFLOW_TUPLE_COUNT_FLAG
		  || QFILE_GET_TUPLE_COUNT (page) == 0)
		{
		  qmgr_free_old_page_and_init (thread_p, page, sinfo->membuf_tfile);
		  continue;
		}

	      m_current_tfile = sinfo->membuf_tfile;
	      m_last_vpid = vpid;
	      return page;
	    }

	  /* membuf exhausted — fall through to Phase 2 */
	  m_membuf_index = -1;
	  break;
	}

      if (m_sector_index == -1 && sinfo->membuf_tfile != NULL)
	{
	  bool expected = false;
	  if (sector_scan.membuf_claimed.compare_exchange_strong (expected, true, std::memory_order_acq_rel))
	    {
	      assert (m_membuf_index == -1);
	      m_membuf_index = 0;
	      continue;		/* re-enter Phase 1 as the owner */
	    }
	}

      /* not the owner — proceed to Phase 2 */
      break;
    }

  /* Phase 2: sector-based disk pages */
  while (true)
    {
      while (true)
	{
	  VPID vpid;
	  if (!qfile_sector_bitmap_next_vpid (&m_current_vsid, &m_current_bitmap, &vpid))
	    {
	      break;		/* current sector exhausted — fall through to next-sector fetch */
	    }

	  /* tfile may be NULL for a cached list file (query result cache):
	   * these are disk pages read by VPID, and qmgr_get_old_page/qmgr_free_old_page tolerate a NULL tfile. */
	  QMGR_TEMP_FILE *tfile = (QMGR_TEMP_FILE *) tfiles[m_sector_index];

	  PAGE_PTR page = qmgr_get_old_page_read_only (thread_p, &vpid, tfile);
	  if (page == NULL)
	    {
	      assert_release_error (er_errid () != NO_ERROR);
	      m_failed = true;
	      return NULL;
	    }

	  if (QFILE_GET_TUPLE_COUNT (page) == QFILE_OVERFLOW_TUPLE_COUNT_FLAG
	      || QFILE_GET_TUPLE_COUNT (page) == 0)
	    {
	      qmgr_free_old_page_and_init (thread_p, page, tfile);
	      continue;
	    }

	  m_current_tfile = tfile;
	  m_last_vpid = vpid;
	  return page;
	}

      /* current sector exhausted — grab next sector atomically */
      sector_index = sector_scan.next_sector_index.fetch_add (1, std::memory_order_relaxed);
      if (sector_index >= sinfo->sector_cnt)
	{
	  return NULL;		/* all sectors distributed */
	}

      m_sector_index = sector_index;
      m_current_vsid = sectors[sector_index].vsid;
      m_current_bitmap = sectors[sector_index].page_bitmap;
    }
}
// *INDENT-ON*

/*
 * qfile_sort_px_state_free () - free a sort_px_list_state allocated with db_private_alloc
 */
void
qfile_sort_px_state_free (THREAD_ENTRY * thread_p, sort_px_list_state * state)
{
  if (state == NULL)
    {
      return;
    }
  /* tplrec.tpl is freed by the worker thread in sort_listfile_execute */
  state->~sort_px_list_state ();
  db_private_free_and_init (thread_p, state);
}

/*
 * qfile_sort_get_next_parallel () - parallel ORDER_BY sort key builder.
 *   Structured like btree_sort_get_next_parallel but iterates list file pages
 *   via sector bitmap (from qfile_collect_list_sector_info) instead of heap scan.
 *   Replaces qfile_get_next_sort_item for parallel ORDER_BY workers.
 *
 *   recdes (in/out): sort key record descriptor
 *   arg   (in):      SORT_INFO pointer; px_state holds sort_px_list_state
 */
SORT_STATUS
qfile_sort_get_next_parallel (THREAD_ENTRY * thread_p, RECDES * recdes_p, void *arg)
{
  SORT_INFO *sort_info_p = (SORT_INFO *) arg;
  sort_px_list_state *state = (sort_px_list_state *) sort_info_p->px_state;
  QFILE_LIST_ID *input_file = sort_info_p->input_file;
  SORTKEY_INFO *key_info_p = &sort_info_p->key_info;

  while (true)
    {
      /* ---------------------------------------------------------------
       * If we already have an active page, process the next tuple on it.
       * curr_page is set when we land on a page and cleared only after
       * all tuples on that page are consumed — so SORT_REC_DOESNT_FIT
       * always re-enters here and retries the same tuple.
       * --------------------------------------------------------------- */
      if (state->curr_page != NULL)
	{
	  int tpl_cnt = QFILE_GET_TUPLE_COUNT (state->curr_page);

	  if (state->curr_tplno >= tpl_cnt)
	    {
	      /* page exhausted — release it and get the next one */
	      qmgr_free_old_page_and_init (thread_p, state->curr_page, state->curr_tfile);
	      state->curr_page = NULL;
	      state->curr_tfile = NULL;
	      state->curr_tplno = 0;
	      state->curr_offset = 0;
	      continue;
	    }

	  /* ---- build sort key for tuple at curr_offset ---- */
	  QFILE_TUPLE tuple_p = (QFILE_TUPLE) ((char *) state->curr_page + state->curr_offset);
	  int tuple_length = QFILE_GET_TUPLE_LENGTH (tuple_p);

	  /* assemble overflow tuple when the page has an overflow chain */
	  QFILE_TUPLE tpl;
	  if (QFILE_GET_OVERFLOW_PAGE_ID (state->curr_page) != NULL_PAGEID)
	    {
	      /* qfile_get_tuple uses input_file->tfile_vfid; redirect it to this page's tfile.
	       * input_file is per-worker cloned, so this modification is thread-safe. */
	      input_file->tfile_vfid = state->curr_tfile;
	      if (qfile_get_tuple (thread_p, state->curr_page, tuple_p, &state->tplrec, input_file) != NO_ERROR)
		{
		  qmgr_free_old_page_and_init (thread_p, state->curr_page, state->curr_tfile);
		  state->curr_page = NULL;
		  state->curr_tfile = NULL;
		  return SORT_ERROR_OCCURRED;
		}
	      tpl = state->tplrec.tpl;
	    }
	  else
	    {
	      tpl = tuple_p;
	    }

	  /* same SORT_REC builder as qfile_make_sort_key () */
	  QFILE_TUPLE_RECORD key_slot = QFILE_TUPLE_RECORD_INITIALIZER;
	  int length;

	  qfile_slot_set_tuple_ptr_and_layout (&key_slot, tpl, 0, &input_file->type_list);
	  length = qfile_build_sort_rec (key_info_p, &key_slot, recdes_p, &state->curr_vpid, state->curr_offset);
	  if (length < 0)
	    {
	      qmgr_free_old_page_and_init (thread_p, state->curr_page, state->curr_tfile);
	      state->curr_page = NULL;
	      state->curr_tfile = NULL;
	      return SORT_ERROR_OCCURRED;
	    }
	  recdes_p->length = length;

	  if (recdes_p->length <= recdes_p->area_size)
	    {
	      /* advance position — done only on success so SORT_REC_DOESNT_FIT retries */
	      state->curr_tplno++;
	      state->curr_offset += tuple_length;
	      return SORT_SUCCESS;
	    }
	  else
	    {
	      return SORT_REC_DOESNT_FIT;
	    }
	}

      /* no page is held here */
      WORKMEM_PAY_GROWTH_DEBT (thread_p);

      /* Acquire the next page via shared sector scan (membuf CAS + atomic sector steal).
       * Overflow and empty pages are skipped inside get_next_page. */
      PAGE_PTR page_p = state->page_iter.get_next_page (thread_p, *state->sector_scan);
      if (page_p == NULL)
	{
	  qfile_sort_carry_end (key_info_p);
	  return (er_errid () != NO_ERROR) ? SORT_ERROR_OCCURRED : SORT_NOMORE_RECS;
	}

      state->curr_page = page_p;
      state->curr_tfile = state->page_iter.get_current_tfile ();
      state->curr_vpid = state->page_iter.get_current_vpid ();
      state->curr_tplno = 0;
      state->curr_offset = QFILE_PAGE_HEADER_SIZE;
    }
}
#endif /* SERVER_MODE */

/*
 * qfile_get_next_sort_item	() -
 *   return: SORT_STATUS
 *   recdes(in): Temporary record descriptor
 *   arg(in): Scan identifier
 *
 * Note: This routine is called by the sorting module to get the next
 * input item to sort. The scan identifier opened on the list file
 * is used to get the next list file tuple and return it to the sorting module
 * within the record descriptor. If the record descriptor area is not big
 * enough to hold the tuple, it is indicated to the sorting module and
 * scan position remains unchanged. The routine is supposed to be called again
 * with a bigger record descriptor. If there are no more tuples left
 * in the list file, or if an error occurs, the sorting module is informed with
 * necessary return codes.
 */
static SORT_STATUS
qfile_get_next_sort_item (THREAD_ENTRY * thread_p, RECDES * recdes_p, void *arg)
{
  SORT_INFO *sort_info_p;
  QFILE_SORT_SCAN_ID *scan_id_p;

  sort_info_p = (SORT_INFO *) arg;
  scan_id_p = sort_info_p->s_id;

  return qfile_make_sort_key (thread_p, &sort_info_p->key_info, recdes_p, scan_id_p->s_id, &scan_id_p->tplrec);
}

/*
 * qfile_put_next_sort_item () -
 *   return: SORT_STATUS
 *   recdes(in): Temporary record descriptor
 *   arg(in): Scan identifier
 *
 * Note: This routine is called by the sorting module to output	the next sorted
 * item.
 *
 * We have two versions of the put_next function:
 * ls_sort_put_next_long and ls_sort_put_next_short.  The long version
 * is building sort keys from records that hold more fields than sort keys.
 * It optimizes by simply keeping a pointer to the original record, and
 * when the sort keys are delivered back from the sort module, it uses
 * the pointer to retrieve the original record with all of the fields and
 * delivers that record to the output listfile.
 *
 * The short version is used when we we're sorting on all of the fields of
 * the record.  In that case there's no point in remembering the original record,
 * and we save the space occupied by the pointer. We also avoid the relatively
 * random traversal of the input file when rendering the output file,
 * since we can reconstruct the input records without actually consulting
 * the input file.
 */
static int
qfile_put_next_sort_item (THREAD_ENTRY * thread_p, const RECDES * recdes_p, void *arg)
{
  SORT_INFO *sort_info_p;
  SORT_REC *key_p;
  int error;
  QFILE_TUPLE_DESCRIPTOR *tuple_descr_p;
  int nkeys;
  PAGE_PTR page_p;
  VPID vpid;
  QFILE_LIST_ID *list_id_p;
  char *data;

  error = NO_ERROR;
  sort_info_p = (SORT_INFO *) arg;

  for (key_p = (SORT_REC *) recdes_p->data; key_p && error == NO_ERROR; key_p = key_p->next)
    {
      if (sort_info_p->key_info.use_original)
	{
	  /* P_sort_key */

	  list_id_p = &(sort_info_p->s_id->s_id->list_id);

	  if (SORT_REC_HAS_TUPLE (key_p))
	    {
	      /* the record carries the tuple's other columns; rebuild it, no page fix */
	      data = qfile_generate_carried_tuple (&sort_info_p->key_info, key_p, &sort_info_p->output_recdes,
						   &sort_info_p->output_file->type_list);
	      error = (data == NULL) ? ER_FAILED : qfile_add_tuple_to_list (thread_p, sort_info_p->output_file, data);
	      continue;
	    }

	  vpid.pageid = key_p->s.original.pageid;
	  vpid.volid = key_p->s.original.volid;

#if 0				/* SortCache */
	  /* check if page is already fixed */
	  if (VPID_EQ (&(sort_info_p->fixed_vpid), &vpid))
	    {
	      /* use cached page pointer */
	      page_p = sort_info_p->fixed_page;
	    }
	  else
	    {
	      /* free currently fixed page */
	      if (sort_info_p->fixed_page != NULL)
		{
		  qmgr_free_old_page_and_init (thread_p, sort_info_p->fixed_page, list_id_p->tfile_vfid);
		}

	      /* fix page and cache fixed vpid */
	      page_p = qmgr_get_old_page (thread_p, &vpid, list_id_p->tfile_vfid);
	      if (page_p == NULL)
		{
		  assert (er_errid () != NO_ERROR);
		  return er_errid ();
		}

	      /* cache page pointer */
	      sort_info_p->fixed_vpid = vpid;
	      sort_info_p->fixed_page = page_p;
	    }
#else /* not SortCache */
	  page_p = qmgr_get_old_page_read_only (thread_p, &vpid, list_id_p->tfile_vfid);
	  if (page_p == NULL)
	    {
	      assert (er_errid () != NO_ERROR);
	      return er_errid ();
	    }
#endif /* not SortCache */

	  QFILE_GET_OVERFLOW_VPID (&vpid, page_p);
	  if (vpid.pageid == NULL_PAGEID)
	    {
	      /*
	       * This is the normal case of a non-overflow tuple.  We can use
	       * the page image directly, since we know that the tuple resides
	       * entirely on that page.
	       */
	      data = page_p + key_p->s.original.offset;
	      error = qfile_add_tuple_to_list_from (thread_p, sort_info_p->output_file, data,
						    list_id_p->type_list.hdr_size);
	    }
	  else if (sort_info_p->output_file->type_list.hdr_size == list_id_p->type_list.hdr_size)
	    {
	      assert (NULL_PAGEID < vpid.pageid);	/* should not be NULL_PAGEID_IN_PROGRESS */

	      /*
	       * Rats; this tuple requires overflow pages.  We need to copy
	       * all of the pages from the input file to the output file.
	       */
	      error = qfile_add_overflow_tuple_to_list (thread_p, sort_info_p->output_file, page_p, list_id_p);
	    }
	  else
	    {
	      /* overflow tuple whose header must be rewritten: assemble it, then append it as one tuple */
	      QFILE_TUPLE_RECORD ovf_rec = QFILE_TUPLE_RECORD_INITIALIZER;

	      if (qfile_get_tuple (thread_p, page_p, page_p + key_p->s.original.offset, &ovf_rec, list_id_p) !=
		  NO_ERROR)
		{
		  error = ER_FAILED;
		}
	      else
		{
		  error = qfile_add_tuple_to_list_from (thread_p, sort_info_p->output_file, ovf_rec.tpl,
							list_id_p->type_list.hdr_size);
		  db_private_free_and_init (thread_p, ovf_rec.tpl);
		}
	    }
#if 1				/* not SortCache */
	  qmgr_free_old_page_and_init (thread_p, page_p, list_id_p->tfile_vfid);
#endif /* not SortCache */
	}
      else
	{
	  /* A_sort_key: rebuild the whole tuple from the key record (every list column is a key) */
	  QFILE_LIST_ID *output_file = sort_info_p->output_file;

	  tuple_descr_p = &output_file->tpl_descr;
	  nkeys = sort_info_p->key_info.nkeys;

	  if (qfile_tpl_descr_col_src (tuple_descr_p, nkeys) == NULL)
	    {
	      error = ER_FAILED;
	      break;
	    }
	  (void) qfile_sort_rec_a_sources (&sort_info_p->key_info, key_p, tuple_descr_p->col_src);
	  tuple_descr_p->tpl_size =
	    qfile_tuple_size (&output_file->type_list, tuple_descr_p->col_src, nkeys, &tuple_descr_p->has_null);
	  if (tuple_descr_p->tpl_size < 0)
	    {
	      error = ER_FAILED;
	      break;
	    }

	  if (tuple_descr_p->tpl_size < QFILE_MAX_TUPLE_SIZE_IN_PAGE)
	    {
	      /* SMALL QFILE_TUPLE */
	      error = qfile_generate_tuple_into_list (thread_p, output_file, T_COL_SRC);
	    }
	  else
	    {
	      /* BIG QFILE_TUPLE: assemble in the private output record */
	      if (qfile_generate_sort_tuple (&sort_info_p->key_info, key_p, &sort_info_p->output_recdes,
					     &output_file->type_list) == NULL)
		{
		  error = ER_FAILED;
		}
	      else
		{
		  error = qfile_add_tuple_to_list (thread_p, output_file, sort_info_p->output_recdes.data);
		}
	    }
	}
    }

  return (error == NO_ERROR) ? NO_ERROR : er_errid ();
}

/*
 * qfile_compare_partial_sort_record () -
 *   return: -1, 0, or 1, strcmp-style
 *   pk0(in): Pointer to pointer to first sort record
 *   pk1(in): Pointer to pointer to second sort record
 *   arg(in): Pointer to sort info
 *
 * Note: These routines are used for relative comparisons of two sort
 *       records during sorting.
 */
static int qfile_compare_partial_sort_record_general (SORTKEY_INFO * key_info_p, SORT_REC * k0, SORT_REC * k1);

int
qfile_compare_partial_sort_record (const void *pk0, const void *pk1, void *arg)
{
  SORTKEY_INFO *key_info_p = (SORTKEY_INFO *) arg;
  const QFILE_TUPLE_VALUE_TYPE_LIST *type_list = &key_info_p->key_tl;
  SORT_REC *k0 = *(SORT_REC **) pk0;
  SORT_REC *k1 = *(SORT_REC **) pk1;
  const char *t0, *t1, *b0, *b1;
  int i, n, order;

  /* Fast path: every key is a FIXED column inside the constant-offset prefix and neither key tuple has a NULL, so
   * each key body sits at type_list->column_layout_array[i].byte_offset_in_values from data_offset[0]. The general path (NULLs, variable-width keys, COMPOSITE
   * keys) lives in a separate non-inlined function to keep this hot frame small. */
  t0 = PTR_ALIGN (&(k0->s.original.body[0]), MAX_ALIGNMENT);
  t1 = PTR_ALIGN (&(k1->s.original.body[0]), MAX_ALIGNMENT);
  n = key_info_p->nkeys;
  if (QFILE_GET_TUPLE_HAS_NULL (t0) || QFILE_GET_TUPLE_HAS_NULL (t1))
    {
      return qfile_compare_partial_sort_record_general (key_info_p, k0, k1);
    }
  b0 = t0 + type_list->data_offset[0];
  b1 = t1 + type_list->data_offset[0];
  order = 0;
  if (type_list->max_fixed_length_col_cnt >= n)
    {
      for (i = 0; i < n; i++)
	{
	  const QFILE_COL_LAYOUT *c = &type_list->column_layout_array[i];
	  SUBKEY_INFO *key = &key_info_p->key[i];

	  if (key->use_cmp_dom)
	    {
	      order =
		qfile_compare_with_interpolation_domain (c, b0 + c->byte_offset_in_values, c->size,
							 b1 + c->byte_offset_in_values, c->size, key, key_info_p);
	    }
	  else
	    {
	      order =
		(*key->sort_f) ((void *) (b0 + c->byte_offset_in_values), (void *) (b1 + c->byte_offset_in_values),
				key->col_dom, 0, 1, NULL);
	    }
	  if (key->is_desc)
	    {
	      order = -order;
	    }
	  if (order != 0)
	    {
	      break;
	    }
	}
      return order;
    }

  /* Second tier: NULL-free keys with a variable-width DIRECT key (string family, NUMERIC, BIT). Walks the key mini
   * tuples: FIXED keys advance by align + size, DIRECT keys by their length header, and the body is compared where
   * it lies. Only a COMPOSITE key (SET, JSON, OBJECT: 4-aligned body) falls to the general path. */
  {
    int off0 = 0, off1 = 0;
    const char *d0, *d1;
    int l0, l1, h0, h1;

    for (i = 0; i < n; i++)
      {
	const QFILE_COL_LAYOUT *c = &type_list->column_layout_array[i];
	SUBKEY_INFO *key = &key_info_p->key[i];

	if (c->kind == QFILE_COL_FIXED)
	  {
	    off0 = DB_ALIGN (off0, c->alignby);
	    off1 = DB_ALIGN (off1, c->alignby);
	    d0 = b0 + off0;
	    d1 = b1 + off1;
	    l0 = l1 = c->size;
	    off0 += c->size;
	    off1 += c->size;
	  }
	else if (c->value_format == QFILE_VALUE_DIRECT)
	  {
	    l0 = qfile_var_hdr_decode (b0 + off0, &h0);
	    l1 = qfile_var_hdr_decode (b1 + off1, &h1);
	    d0 = b0 + off0 + h0;
	    d1 = b1 + off1 + h1;
	    off0 += h0 + l0;
	    off1 += h1 + l1;
	  }
	else
	  {
	    return qfile_compare_partial_sort_record_general (key_info_p, k0, k1);
	  }

	if (key->use_cmp_dom)
	  {
	    order = qfile_compare_with_interpolation_domain (c, d0, l0, d1, l1, key, key_info_p);
	  }
	else
	  {
	    order = (*key->sort_f) ((void *) d0, (void *) d1, key->col_dom, 0, 1, NULL);
	  }
	if (key->is_desc)
	  {
	    order = -order;
	  }
	if (order != 0)
	  {
	    break;
	  }
      }
  }
  return order;
}

/*
 * qfile_compare_partial_sort_record_general () - the full comparator: NULL keys, variable-width keys, COMPOSITE keys.
 */
static QFILE_NOINLINE int
qfile_compare_partial_sort_record_general (SORTKEY_INFO * key_info_p, SORT_REC * k0, SORT_REC * k1)
{
  QFILE_TUPLE_RECORD s0 = QFILE_TUPLE_RECORD_INITIALIZER;
  QFILE_TUPLE_RECORD s1 = QFILE_TUPLE_RECORD_INITIALIZER;
  const QFILE_COL_LAYOUT *c;
  const char *d0, *d1;
  int l0, l1;
  bool null0, null1;
  int i, n, order;

  n = key_info_p->nkeys;
  order = 0;

  /* the P_sort_key body is a key mini tuple: read it through two stack slots bound to the key layout */
  qfile_slot_set_tuple_ptr_and_layout (&s0, PTR_ALIGN (&(k0->s.original.body[0]), MAX_ALIGNMENT), 0,
				       &key_info_p->key_tl);
  qfile_slot_set_tuple_ptr_and_layout (&s1, PTR_ALIGN (&(k1->s.original.body[0]), MAX_ALIGNMENT), 0,
				       &key_info_p->key_tl);

  for (i = 0; i < n; i++)
    {
      d0 = qfile_slot_get_column_data (&s0, i, &l0, &null0);
      d1 = qfile_slot_get_column_data (&s1, i, &l1, &null1);
      c = &key_info_p->key_tl.column_layout_array[i];

      if (!null0 && !null1)
	{
	  if (key_info_p->key[i].use_cmp_dom)
	    {
	      order = qfile_compare_with_interpolation_domain (c, d0, l0, d1, l1, &key_info_p->key[i], key_info_p);
	    }
	  else
	    {
	      /* a COMPOSITE key body is 4-aligned inside the key mini tuple (data_cmpdisk asserts INT_ALIGNMENT) */
	      assert (c->kind != QFILE_COL_VAR || c->value_format != QFILE_VALUE_COMPOSITE
		      || (PTR_ALIGN (d0, QFILE_TUPLE_ALIGNMENT) == d0 && PTR_ALIGN (d1, QFILE_TUPLE_ALIGNMENT) == d1));
	      order = (*key_info_p->key[i].sort_f) ((void *) d0, (void *) d1, key_info_p->key[i].col_dom, 0, 1, NULL);
	    }

	  order = key_info_p->key[i].is_desc ? -order : order;
	}
      else
	{
	  order = qfile_compare_with_null_value (null0 ? 0 : 1, null1 ? 0 : 1, key_info_p->key[i]);
	}

      if (order != 0)
	{
	  break;
	}
    }

  return order;
}

int
qfile_compare_all_sort_record (const void *pk0, const void *pk1, void *arg)
{
  SORTKEY_INFO *key_info_p;
  SORT_REC *k0, *k1;
  int i, n;
  int order;
  int o0, o1;
  char *d0, *d1;

  key_info_p = (SORTKEY_INFO *) arg;
  n = key_info_p->nkeys;
  order = 0;

  k0 = *(SORT_REC **) pk0;
  k1 = *(SORT_REC **) pk1;

  for (i = 0; i < n; i++)
    {
      o0 = k0->s.offset[i];
      o1 = k1->s.offset[i];

      if (o0 && o1)
	{
	  d0 = (char *) k0 + o0;
	  d1 = (char *) k1 + o1;

	  order = (*key_info_p->key[i].sort_f) (d0, d1, key_info_p->key[i].col_dom, 0, 1, NULL);
	  order = key_info_p->key[i].is_desc ? -order : order;
	}
      else
	{
	  order = qfile_compare_with_null_value (o0, o1, key_info_p->key[i]);
	}

      if (order != 0)
	{
	  break;
	}
    }

  return order;
}

/*
 * qfile_compare_with_null_value () -
 *   return: -1, 0, or 1, strcmp-style
 *   o0(in): The first value
 *   o1(in): The second value
 *   key_info(in): Sub-key info
 *
 * Note: These routines are internally used for relative comparisons
 *       of two values which include NULL value.
 */
static int
qfile_compare_with_null_value (int o0, int o1, SUBKEY_INFO key_info)
{
  /* At least one of the values sholud be NULL */
  assert (o0 == 0 || o1 == 0);

  if (o0 == 0 && o1 == 0)
    {
      /* both are unbound */
      return 0;
    }
  else if (o0 == 0)
    {
      /* NULL compare_op !NULL */
      assert (o1 != 0);
      if (key_info.is_nulls_first)
	{
	  return -1;
	}
      else
	{
	  return 1;
	}
    }
  else
    {
      /* !NULL compare_op NULL */
      assert (o1 == 0);
      if (key_info.is_nulls_first)
	{
	  return 1;
	}
      else
	{
	  return -1;
	}
    }
}

/* qfile_get_estimated_pages_for_sorting () -
 *   return:
 *   listid(in):
 *   info(in):
 *
 * Note: Make an estimate of input page count to be passed to the sorting
 *       module.  We want this to be an upper bound, because the sort
 *       package already has a limit on sort buffer size, and sorting
 *       proceeds faster with larger in-memory use.
 */
int
qfile_get_estimated_pages_for_sorting (QFILE_LIST_ID * list_id_p, SORTKEY_INFO * key_info_p)
{
  int prorated_pages, sort_key_size, sort_key_overhead;

  prorated_pages = (int) MAX (list_id_p->page_cnt, 1);
  if (key_info_p->use_original == 1)
    {
      /* P_sort_key */

      /*
       * Every Part sort key record will have one int of overhead
       * per field in the key (for the offset vector).
       */
      sort_key_size = (int) offsetof (SORT_REC, s.original.body[0]);
      sort_key_overhead = (int) ceil (((double) (list_id_p->tuple_cnt * sort_key_size)) / DB_PAGESIZE);

      /* the columns that are no key may ride in the sort records (qfile_build_sort_rec): count their share of the
       * input, taking each column as an equal part of the average tuple (an upper-bound hint, not a measure) */
      if (key_info_p->carry_tuple != SORT_CARRY_NO && list_id_p->tuple_cnt > 0 && key_info_p->col_cnt > 0)
	{
	  double carry_share = (double) key_info_p->rest_tl.type_cnt / key_info_p->col_cnt;
	  double avg_tuple = (double) list_id_p->page_cnt * DB_PAGESIZE / list_id_p->tuple_cnt;

	  if (avg_tuple * carry_share <= QFILE_SORT_REC_CARRY_MAX_SIZE)
	    {
	      sort_key_overhead += (int) ceil (prorated_pages * carry_share);
	    }
	}
    }
  else
    {
      /* A_sort_key */

      /*
       * Every Part sort key record will have one int of overhead
       * per field in the key (for the offset vector).
       */
      sort_key_size =
	(int) offsetof (SORT_REC, s.offset[0]) + sizeof (((SORT_REC *) 0)->s.offset[0]) * key_info_p->nkeys;
      sort_key_overhead = (int) ceil (((double) (list_id_p->tuple_cnt * sort_key_size)) / DB_PAGESIZE);
    }

  return prorated_pages + sort_key_overhead;
}

#if !defined (NDEBUG)
/*
 * qfile_sort_key_reads_column () - CBRD-27583: a sort key reads its list column's values: the same type and
 *   collation, and the same precision and scale where the disk length depends on them; an object column (a view
 *   object) keeps its object key
 */
static bool
qfile_sort_key_reads_column (const TP_DOMAIN * key, const TP_DOMAIN * column)
{
  const DB_TYPE key_type = TP_DOMAIN_TYPE (key);
  const DB_TYPE column_type = TP_DOMAIN_TYPE (column);
  if (key == column)
    {
      return true;
    }
  if (column_type == DB_TYPE_OBJECT || column_type == DB_TYPE_OID || column_type == DB_TYPE_VOBJ)
    {
      return key_type == DB_TYPE_OBJECT || key_type == DB_TYPE_OID || key_type == DB_TYPE_VOBJ;
    }
  if (key_type != column_type
      || (TP_TYPE_HAS_COLLATION (key_type) && TP_DOMAIN_COLLATION (key) != TP_DOMAIN_COLLATION (column)))
    {
      return false;
    }
  return (key_type != DB_TYPE_NUMERIC && key_type != DB_TYPE_CHAR && key_type != DB_TYPE_BIT)
    || (key->precision == column->precision && key->scale == column->scale);
}
#endif

/* qfile_initialize_sort_key_info () -
 *   return:
 *   info(in):
 *   list(in):
 *   types(in):
 */
SORTKEY_INFO *
qfile_initialize_sort_key_info (SORTKEY_INFO * key_info_p, SORT_LIST * list_p, QFILE_TUPLE_VALUE_TYPE_LIST * types)
{
  int i, n;
  SUBKEY_INFO *subkey;

  if (types == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return NULL;
    }

  if (list_p)
    {
      n = qfile_get_sort_list_size (list_p);
    }
  else
    {
      n = types->type_cnt;
    }

  key_info_p->nkeys = n;
  key_info_p->use_original = (n != types->type_cnt);
  key_info_p->error = NO_ERROR;
  SORTKEY_INFO_INIT_CARRY (key_info_p);
  memset (&key_info_p->rest_tl, 0, sizeof (key_info_p->rest_tl));
  key_info_p->rest_col = NULL;
  key_info_p->col_src = NULL;
  key_info_p->col_cnt = 0;
  if (!key_info_p->use_original)
    {
      key_info_p->carry_tuple = SORT_CARRY_NO;	/* an A_sort_key holds every column already */
    }
  memset (&key_info_p->key_tl, 0, sizeof (key_info_p->key_tl));

  if (n <= (int) DIM (key_info_p->default_keys))
    {
      key_info_p->key = key_info_p->default_keys;
    }
  else
    {
      key_info_p->key = (SUBKEY_INFO *) db_private_alloc (NULL, n * sizeof (SUBKEY_INFO));
      if (key_info_p->key == NULL)
	{
	  return NULL;
	}
    }

  if (list_p)
    {
      SORT_LIST *p;
      for (i = 0, p = list_p; p; i++, p = p->next)
	{
	  assert_release (p->pos_descr.pos_no >= 0);
	  assert_release (p->pos_descr.dom != NULL);

	  subkey = &key_info_p->key[i];
	  subkey->col = p->pos_descr.pos_no;
	  subkey->col_dom = p->pos_descr.dom;
	  subkey->cmp_dom = NULL;
	  subkey->cmp_conv = NULL;
	  subkey->use_cmp_dom = false;

	  /* XASL generation sorts each key in its list column's decided domain */
	  assert (TP_DOMAIN_TYPE (p->pos_descr.dom) != DB_TYPE_VARIABLE
		  && TP_DOMAIN_COLLATION_FLAG (p->pos_descr.dom) == TP_DOMAIN_COLL_NORMAL);
#if !defined (NDEBUG)
	  if (p->pos_descr.pos_no < types->type_cnt && p->pos_descr.dom != types->domp[p->pos_descr.pos_no])
	    {
	      assert (qfile_sort_key_reads_column (p->pos_descr.dom, types->domp[p->pos_descr.pos_no]));
	    }
#endif
	  subkey->sort_f = p->pos_descr.dom->type->get_data_cmpdisk_function ();

	  subkey->is_desc = (p->s_order == S_ASC) ? 0 : 1;
	  subkey->is_nulls_first = (p->s_nulls == S_NULLS_LAST) ? 0 : 1;

	  if (key_info_p->use_original)
	    {
	      key_info_p->key[i].permuted_col = i;
	    }
	  else
	    {
	      key_info_p->key[p->pos_descr.pos_no].permuted_col = i;
	    }
	}
    }
  else
    {
      for (i = 0; i < n; i++)
	{
	  SUBKEY_INFO *subkey;
	  subkey = &key_info_p->key[i];
	  subkey->col = i;
	  subkey->permuted_col = i;
	  subkey->col_dom = types->domp[i];
	  subkey->cmp_dom = NULL;
	  subkey->cmp_conv = NULL;
	  subkey->use_cmp_dom = false;
	  subkey->sort_f = types->domp[i]->type->get_data_cmpdisk_function ();
	  subkey->is_desc = 0;
	  subkey->is_nulls_first = 1;
	}
    }

  /* key i is a raw copy of list column key[i].col, so its layout domain is the list's domain for that column
   * (the comparison domain col_dom may differ, e.g. an unresolved DB_TYPE_VARIABLE). */
  if (qfile_type_list_alloc (&key_info_p->key_tl, n, QFILE_TUPLE_HDR_SIZE_FORWARD) != NO_ERROR)
    {
      qfile_clear_sort_key_info (key_info_p);
      return NULL;
    }
  for (i = 0; i < n; i++)
    {
      assert (key_info_p->key[i].col >= 0 && key_info_p->key[i].col < types->type_cnt);
      key_info_p->key_tl.domp[i] = types->domp[key_info_p->key[i].col];
    }
  qfile_set_layout (&key_info_p->key_tl);

  /* the disk comparator must match the stored encoding of the key column: a VAR/DIRECT key body is the index
   * encoding, so it compares with index_cmpdisk; FIXED and VAR/COMPOSITE bodies compare with data_cmpdisk on aligned
   * bytes. */
  for (i = 0; i < n; i++)
    {
      SUBKEY_INFO *subkey = &key_info_p->key[i];
      /* an unresolved comparison domain falls back to the list domain of the key column (key i is column key[i].col) */
      const TP_DOMAIN *cmp_dom = (subkey->col_dom->type->id == DB_TYPE_VARIABLE) ? types->domp[subkey->col]
	: subkey->col_dom;

      subkey->sort_f = qfile_col_cmpdisk_function (&key_info_p->key_tl.column_layout_array[i], cmp_dom);
    }

  qfile_sort_nk_init (key_info_p, types);

  if (key_info_p->use_original && qfile_init_sort_rest_columns (key_info_p, types) != NO_ERROR)
    {
      qfile_clear_sort_key_info (key_info_p);
      return NULL;
    }

  return key_info_p;
}

/*
 * qfile_init_sort_rest_columns () - lay out the list columns that are no sort key, the ones a P_sort_key carries
 *   (SORT_REC_HAS_TUPLE), and map every list column to the key or the carried column it is rebuilt from.
 *   return: NO_ERROR or ER_FAILED
 */
static int
qfile_init_sort_rest_columns (SORTKEY_INFO * key_info_p, QFILE_TUPLE_VALUE_TYPE_LIST * types)
{
  int ncols = types->type_cnt;
  int c, i, nrest;

  key_info_p->col_src = (int *) shmem_alloc_unlimited (SHMEM_ID_LIST_CACHE, 2 * MAX (ncols, 1) * sizeof (int));
  if (key_info_p->col_src == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (2 * ncols * sizeof (int)));
      return ER_FAILED;
    }
  key_info_p->rest_col = key_info_p->col_src + MAX (ncols, 1);
  key_info_p->col_cnt = ncols;

  nrest = 0;
  for (c = 0; c < ncols; c++)
    {
      /* a column sorted on more than once is rebuilt from its first key */
      for (i = 0; i < key_info_p->nkeys && key_info_p->key[i].col != c; i++)
	{
	  ;
	}
      if (i < key_info_p->nkeys)
	{
	  key_info_p->col_src[c] = i;
	}
      else
	{
	  key_info_p->col_src[c] = -1 - nrest;
	  key_info_p->rest_col[nrest++] = c;
	}
    }

  if (qfile_type_list_alloc (&key_info_p->rest_tl, nrest, QFILE_TUPLE_HDR_SIZE_FORWARD) != NO_ERROR)
    {
      return ER_FAILED;
    }
  for (i = 0; i < nrest; i++)
    {
      key_info_p->rest_tl.domp[i] = types->domp[key_info_p->rest_col[i]];
    }
  qfile_set_layout (&key_info_p->rest_tl);

  return NO_ERROR;
}

/* qfile_init_empty_sort_key_info () - a SORTKEY_INFO with no key (the "no sort needed" analytic path, the hash
 *   GROUP BY partial-list sort before its keys are known). Every field the accessors and qfile_clear_sort_key_info
 *   read is defined, including a layout-ready empty key mini tuple descriptor.
 */
void
qfile_init_empty_sort_key_info (SORTKEY_INFO * key_info_p)
{
  key_info_p->nkeys = 0;
  key_info_p->use_original = 1;
  key_info_p->key = NULL;
  key_info_p->nk_nkeys = 0;
  key_info_p->nk_key_cnt = 0;
  key_info_p->error = NO_ERROR;
  SORTKEY_INFO_INIT_CARRY (key_info_p);
  key_info_p->carry_tuple = SORT_CARRY_NO;	/* no column layout to carry with */
  memset (&key_info_p->rest_tl, 0, sizeof (key_info_p->rest_tl));
  key_info_p->rest_col = NULL;
  key_info_p->col_src = NULL;
  key_info_p->col_cnt = 0;
  (void) qfile_type_list_alloc (&key_info_p->key_tl, 0, QFILE_TUPLE_HDR_SIZE_FORWARD);	/* no allocation for 0 columns */
  qfile_set_layout (&key_info_p->key_tl);
}

/* qfile_clear_sort_key_info () -
 *   return:
 *   info(in):
 */
void
qfile_clear_sort_key_info (SORTKEY_INFO * key_info_p)
{
  if (!key_info_p)
    {
      return;
    }

  qfile_sort_carry_end (key_info_p);

  if (key_info_p->key && key_info_p->key != key_info_p->default_keys)
    {
      db_private_free_and_init (NULL, key_info_p->key);
    }

  key_info_p->key = NULL;
  key_info_p->nkeys = 0;

  if (key_info_p->key_tl.domp != NULL)
    {
      shmem_free_and_init (key_info_p->key_tl.domp);	/* the [domp | col] block of qfile_type_list_alloc () */
    }
  key_info_p->key_tl.column_layout_array = NULL;
  key_info_p->key_tl.type_cnt = 0;
  key_info_p->key_tl.layout_ready = false;

  if (key_info_p->rest_tl.domp != NULL)
    {
      shmem_free_and_init (key_info_p->rest_tl.domp);
    }
  key_info_p->rest_tl.column_layout_array = NULL;
  key_info_p->rest_tl.type_cnt = 0;
  key_info_p->rest_tl.layout_ready = false;
  if (key_info_p->col_src != NULL)
    {
      shmem_free_and_init (key_info_p->col_src);	/* one block with rest_col */
    }
  key_info_p->rest_col = NULL;
  key_info_p->col_cnt = 0;
}

/* qfile_initialize_sort_info () -
 *   return:
 *   info(in):
 *   listid(in):
 *   sort_list(in):
 */
static SORT_INFO *
qfile_initialize_sort_info (SORT_INFO * sort_info_p, QFILE_LIST_ID * list_id_p, SORT_LIST * sort_list_p)
{
  sort_info_p->key_info.key = NULL;
#if 0				/* SortCache */
  VPID_SET_NULL (&(sort_info_p->fixed_vpid));
  sort_info_p->fixed_page = NULL;
#endif /* SortCache */
  sort_info_p->output_recdes.data = NULL;
  sort_info_p->output_recdes.area_size = 0;
  if (qfile_initialize_sort_key_info (&sort_info_p->key_info, sort_list_p, &list_id_p->type_list) == NULL)
    {
      return NULL;
    }

  return sort_info_p;
}

/* qfile_clear_sort_info () -
 *   return: none
 *   info(in): Pointer to info block to be initialized
 *
 * Note: Free all internal structures in the given SORT_INFO block.
 */
static void
qfile_clear_sort_info (SORT_INFO * sort_info_p)
{
#if 0				/* SortCache */
  QFILE_LIST_ID *list_idp;

  list_idp = &(sort_info_p->s_id->s_id->list_id);

  if (sort_info_p->fixed_page != NULL)
    {
      qmgr_free_old_page_and_init (thread_p, sort_info_p->fixed_page, list_idp->tfile_vfid);
    }
#endif /* SortCache */

  qfile_clear_sort_key_info (&sort_info_p->key_info);

  if (sort_info_p->output_recdes.data)
    {
      db_private_free_and_init (NULL, sort_info_p->output_recdes.data);
    }

  sort_info_p->output_recdes.data = NULL;
  sort_info_p->output_recdes.area_size = 0;
}

/*
 * qfile_sort_list_with_func () -
 *   return: QFILE_LIST_ID *, or NULL
 *   list_id(in): Source list file identifier
 *   sort_list(in): List of comparison items
 *   option(in):
 *   ls_flag(in):
 *   get_fn(in):
 *   put_fn(in):
 *   cmp_fn(in):
 *   extra_arg(in):
 *   limit(in):
 *   do_close(in):
 *   parallelism(in)
 *   orderby_stats(in)
 */
QFILE_LIST_ID *
qfile_sort_list_with_func (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, SORT_LIST * sort_list_p,
			   QUERY_OPTIONS option, int flag, SORT_GET_FUNC * get_func, SORT_PUT_FUNC * put_func,
			   SORT_CMP_FUNC * cmp_func, void *extra_arg, int limit, bool do_close, int parallelism,
			   ORDERBY_STATS * orderby_stats)
{
  QFILE_LIST_ID *srlist_id;
  QFILE_LIST_SCAN_ID t_scan_id;
  QFILE_SORT_SCAN_ID s_scan_id;
  SORT_INFO info;
  int sort_result, estimated_pages;
  SORT_DUP_OPTION dup_option;
  SORT_PARALLEL_TYPE parallel_type;

  /* The result file must be closed for parallel processing. If not closed, Latch contention may occur. */
  qfile_close_list (thread_p, list_id_p);

  srlist_id = qfile_open_list (thread_p, &list_id_p->type_list, sort_list_p, list_id_p->query_id, flag, NULL);
  if (srlist_id == NULL)
    {
      return NULL;
    }

  /* open a scan on the unsorted list file */
  if (qfile_open_list_scan (list_id_p, &t_scan_id) != NO_ERROR)
    {
      qfile_close_and_free_list_file (thread_p, srlist_id);
      return NULL;
    }

  if (qfile_initialize_sort_info (&info, list_id_p, sort_list_p) == NULL)
    {
      qfile_close_scan (thread_p, &t_scan_id);
      qfile_close_and_free_list_file (thread_p, srlist_id);
      return NULL;
    }

  info.s_id = &s_scan_id;
  info.output_file = srlist_id;
  info.input_file = list_id_p;
  info.extra_arg = extra_arg;
  info.sort_list_p = sort_list_p;
  info.flag = flag;
  info.parallelism = parallelism;
  info.orderby_stats = orderby_stats;

  if (get_func == NULL)
    {
      get_func = &qfile_get_next_sort_item;
    }

  if (put_func == NULL)
    {
      put_func = &qfile_put_next_sort_item;
    }

  if (put_func == qfile_put_next_sort_item)
    {
      parallel_type = SORT_ORDER_BY;
    }
  else
    {
      /* TO_DO: px_sort for qexec_ordby_put_next */
      parallel_type = SORT_ORDER_WITH_LIMIT;
    }

  if (cmp_func == NULL)
    {
      if (info.key_info.use_original == 1)
	{
	  cmp_func = &qfile_compare_partial_sort_record;
	}
      else
	{
	  cmp_func = &qfile_compare_all_sort_record;
	}
    }

  s_scan_id.s_id = &t_scan_id;
  s_scan_id.tplrec = QFILE_TUPLE_RECORD_INITIALIZER;

  estimated_pages = qfile_get_estimated_pages_for_sorting (list_id_p, &info.key_info);

  dup_option = ((option == Q_DISTINCT) ? SORT_ELIM_DUP : SORT_DUP);

  sort_result =
    sort_listfile (thread_p, NULL_VOLID, estimated_pages, get_func, &info, put_func, &info, cmp_func, &info.key_info,
		   dup_option, limit, srlist_id->tfile_vfid->tde_encrypted, parallel_type);

  if (sort_result < 0)
    {
#if 0				/* SortCache */
      qfile_clear_sort_info (&info);
      qfile_close_scan (&t_scan_id);
#else /* not SortCache */
      qfile_close_scan (thread_p, &t_scan_id);
      qfile_clear_sort_info (&info);
#endif /* not SortCache */
      qfile_close_list (thread_p, list_id_p);
      if (list_id_p->is_result_cached)
	{
	  qfile_clear_list_id (list_id_p);
	}
      else
	{
	  qfile_destroy_list (thread_p, list_id_p);
	}
      qfile_close_and_free_list_file (thread_p, srlist_id);
      return NULL;
    }

  if (do_close)
    {
      qfile_close_list (thread_p, srlist_id);
    }

#if 0				/* SortCache */
  qfile_clear_sort_info (&info);
  qfile_close_scan (&t_scan_id);
#else /* not SortCache */
  qfile_close_scan (thread_p, &t_scan_id);
  qfile_clear_sort_info (&info);
#endif /* not SortCache */
  qfile_close_list (thread_p, list_id_p);
  if (list_id_p->is_result_cached)
    {
      qfile_clear_list_id (list_id_p);
    }
  else
    {
      qfile_destroy_list (thread_p, list_id_p);
    }
  if (qfile_copy_list_id (list_id_p, srlist_id, true, QFILE_MOVE_DEPENDENT) != NO_ERROR)
    {
      qfile_close_list (thread_p, srlist_id);
      qfile_destroy_list (thread_p, srlist_id);
      QFILE_FREE_AND_INIT_LIST_ID (srlist_id);
      return NULL;
    }
  QFILE_FREE_AND_INIT_LIST_ID (srlist_id);

  return list_id_p;
}

/*
 * qfile_sort_list () -
 *   return: QFILE_LIST_ID *, or NULL
 *   list_id(in): Source list file identifier
 *   sort_list(in): List of comparison items
 *   option(in):
 *   do_close(in);
 *
 * Note: This routine sorts the specified list file tuples according
 *       to the list of comparison items and generates a sorted list
 *       file. The source list file is not affected by the routine.
 */
QFILE_LIST_ID *
qfile_sort_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, SORT_LIST * sort_list_p, QUERY_OPTIONS option,
		 bool do_close)
{
  int ls_flag;

  if (sort_list_p && qfile_is_sort_list_covered (list_id_p->sort_list, sort_list_p) == true)
    {
      /* no need to sort here */
      return list_id_p;
    }

  ls_flag = (option == Q_DISTINCT) ? QFILE_FLAG_DISTINCT : QFILE_FLAG_ALL;

  return qfile_sort_list_with_func (thread_p, list_id_p, sort_list_p, option, ls_flag, NULL, NULL, NULL, NULL,
				    NO_SORT_LIMIT, do_close, 0, NULL);
}

/*
 * qfile_copy_list_pages () -
 *   return:
 *   old_first_vpidp(in)        :
 *   old_tfile_vfidp(in)        :
 *   new_first_vpidp(in)        :
 *   new_last_vpidp(in) :
 *   new_tfile_vfidp(in)        :
 */
static int
qfile_copy_list_pages (THREAD_ENTRY * thread_p, VPID * old_first_vpid_p, QMGR_TEMP_FILE * old_tfile_vfid_p,
		       VPID * new_first_vpid_p, VPID * new_last_vpid_p, QMGR_TEMP_FILE * new_tfile_vfid_p)
{
  PAGE_PTR old_page_p, old_ovfl_page_p, prev_page_p, new_page_p, new_ovfl_page_p;
  VPID old_next_vpid, old_ovfl_vpid, prev_vpid, new_ovfl_vpid;

  old_page_p = qmgr_get_old_page (thread_p, old_first_vpid_p, old_tfile_vfid_p);
  if (old_page_p == NULL)
    {
      return ER_FAILED;
    }

  new_page_p = qmgr_get_new_page (thread_p, new_first_vpid_p, new_tfile_vfid_p);
  if (new_page_p == NULL)
    {
      qmgr_free_old_page_and_init (thread_p, old_page_p, old_tfile_vfid_p);
      return ER_FAILED;
    }

  *new_last_vpid_p = *new_first_vpid_p;

  while (true)
    {
      (void) memcpy (new_page_p, old_page_p, DB_PAGESIZE);

      QFILE_GET_OVERFLOW_VPID (&old_ovfl_vpid, old_page_p);
      prev_page_p = new_page_p;
      new_ovfl_page_p = NULL;

      while (!VPID_ISNULL (&old_ovfl_vpid))
	{
	  old_ovfl_page_p = qmgr_get_old_page (thread_p, &old_ovfl_vpid, old_tfile_vfid_p);
	  if (old_ovfl_page_p == NULL)
	    {
	      qmgr_free_old_page_and_init (thread_p, old_page_p, old_tfile_vfid_p);
	      qfile_set_dirty_page (thread_p, new_page_p, FREE, new_tfile_vfid_p);
	      return ER_FAILED;
	    }

	  new_ovfl_page_p = qmgr_get_new_page (thread_p, &new_ovfl_vpid, new_tfile_vfid_p);

	  if (new_ovfl_page_p == NULL)
	    {
	      qmgr_free_old_page_and_init (thread_p, old_ovfl_page_p, old_tfile_vfid_p);
	      qmgr_free_old_page_and_init (thread_p, old_page_p, old_tfile_vfid_p);
	      qfile_set_dirty_page (thread_p, new_page_p, FREE, new_tfile_vfid_p);
	      return ER_FAILED;
	    }

	  (void) memcpy (new_ovfl_page_p, old_ovfl_page_p, DB_PAGESIZE);

	  QFILE_GET_OVERFLOW_VPID (&old_ovfl_vpid, old_ovfl_page_p);
	  qmgr_free_old_page_and_init (thread_p, old_ovfl_page_p, old_tfile_vfid_p);

	  QFILE_PUT_OVERFLOW_VPID (prev_page_p, &new_ovfl_vpid);
	  qfile_set_dirty_page (thread_p, prev_page_p, FREE, new_tfile_vfid_p);

	  prev_page_p = new_ovfl_page_p;
	}

      if (new_ovfl_page_p)
	{
	  qfile_set_dirty_page (thread_p, new_ovfl_page_p, FREE, new_tfile_vfid_p);
	}

      QFILE_GET_NEXT_VPID (&old_next_vpid, old_page_p);
      qmgr_free_old_page_and_init (thread_p, old_page_p, old_tfile_vfid_p);

      if (VPID_ISNULL (&old_next_vpid))
	{
	  qfile_set_dirty_page (thread_p, new_page_p, FREE, new_tfile_vfid_p);
	  new_page_p = NULL;
	  break;
	}

      old_page_p = qmgr_get_old_page (thread_p, &old_next_vpid, old_tfile_vfid_p);
      prev_page_p = new_page_p;
      prev_vpid = *new_last_vpid_p;

      if (old_page_p == NULL)
	{
	  qfile_set_dirty_page (thread_p, prev_page_p, FREE, new_tfile_vfid_p);
	  return ER_FAILED;
	}

      new_page_p = qmgr_get_new_page (thread_p, new_last_vpid_p, new_tfile_vfid_p);
      if (new_page_p == NULL)
	{
	  qmgr_free_old_page_and_init (thread_p, old_page_p, old_tfile_vfid_p);
	  qfile_set_dirty_page (thread_p, prev_page_p, FREE, new_tfile_vfid_p);
	  return ER_FAILED;
	}

      QFILE_PUT_PREV_VPID (new_page_p, &prev_vpid);
      QFILE_PUT_NEXT_VPID (prev_page_p, new_last_vpid_p);

      qfile_set_dirty_page (thread_p, prev_page_p, FREE, new_tfile_vfid_p);
    }

  if (new_page_p)
    {
      qfile_set_dirty_page (thread_p, prev_page_p, FREE, new_tfile_vfid_p);
    }

  return NO_ERROR;
}

/*
 * qfile_duplicate_list () -
 *   return:
 *   list_id(in):
 *   flag(in):
 *
 * Note: This routine duplicates the specified list file.
 *       The source list file is not affected by the routine.
 */
QFILE_LIST_ID *
qfile_duplicate_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, int flag)
{
  QFILE_LIST_ID *dup_list_id_p;

  /* the pages are copied as they are, so the duplicate must carry the same tuple header */
  dup_list_id_p = qfile_open_list (thread_p, &list_id_p->type_list, NULL, list_id_p->query_id,
				   flag | QFILE_LIST_BACKWARD_FLAG (list_id_p), NULL);
  if (dup_list_id_p == NULL)
    {
      return NULL;
    }

  if (qfile_copy_list_pages (thread_p, &list_id_p->first_vpid, list_id_p->tfile_vfid, &dup_list_id_p->first_vpid,
			     &dup_list_id_p->last_vpid, dup_list_id_p->tfile_vfid) != NO_ERROR)
    {
      qfile_destroy_list (thread_p, dup_list_id_p);
      QFILE_FREE_AND_INIT_LIST_ID (dup_list_id_p);
      return NULL;
    }

  dup_list_id_p->tuple_cnt = list_id_p->tuple_cnt;
  dup_list_id_p->page_cnt = list_id_p->page_cnt;
  /* pages are byte-identical copies, so the source's last-page geometry is correct for the duplicate */
  dup_list_id_p->last_offset = list_id_p->last_offset;
  dup_list_id_p->lasttpl_len = list_id_p->lasttpl_len;

  return dup_list_id_p;
}

/*
 * List File Scan Routines
 */

/*
 * qfile_get_tuple () - Copy a tuple from first_page_p into dest_tplrec. For an overflow tuple,
 *                      delegates to qfile_assemble_overflow_tuple to reassemble the VPID chain.
 *                      Reallocates dest_tplrec if its buffer is too small.
 *   returns              : NO_ERROR or ER_FAILED.
 *   thread_p (in)        : thread entry
 *   first_page_p (in)    : page that holds the tuple start
 *   src_tuple (in)       : pointer to the tuple data inside first_page_p
 *   dest_tplrec (in/out) : destination buffer (grown as needed; tpl receives the copy)
 *   list_id_p (in)       : list that owns first_page_p (used to resolve the overflow tfile)
 */
int
qfile_get_tuple (THREAD_ENTRY * thread_p, PAGE_PTR first_page_p, QFILE_TUPLE src_tuple,
		 QFILE_TUPLE_RECORD * dest_tplrec, QFILE_LIST_ID * list_id_p)
{
  int tuple_length = QFILE_GET_TUPLE_LENGTH (src_tuple);
  int rc;

  if (QFILE_GET_OVERFLOW_PAGE_ID (first_page_p) != NULL_PAGEID)
    {
      rc = qfile_assemble_overflow_tuple (thread_p, first_page_p, dest_tplrec, list_id_p->tfile_vfid);
      if (rc != NO_ERROR)
	{
	  return rc;
	}
      qfile_slot_set_tuple_ptr (dest_tplrec, dest_tplrec->tpl, dest_tplrec->size);	/* buffer refilled: reset the deform cache */
      return NO_ERROR;
    }

  /* tuple is inside the page */
  if (dest_tplrec->size < tuple_length)
    {
      if (qfile_reallocate_tuple (dest_tplrec, tuple_length) != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }

  memcpy (dest_tplrec->tpl, src_tuple, tuple_length);
  qfile_slot_set_tuple_ptr (dest_tplrec, dest_tplrec->tpl, dest_tplrec->size);	/* buffer refilled: reset the deform cache */
  return NO_ERROR;
}

/*
 * qfile_assemble_overflow_tuple () - Reassemble a tuple spread across overflow pages into tplrec.
 *                                    Reallocates tplrec if its buffer is too small.
 *                                    Frees the continuation pages it walks via tfile_vfid_p
 *                                    (the first page is left to the caller).
 *   returns           : NO_ERROR or er_errid ().
 *   thread_p (in)     : thread entry
 *   first_page_p (in) : first overflow page (caller owns its lifetime)
 *   tplrec (in/out)   : destination buffer (grown as needed; tpl points to assembled data on success)
 *   tfile_vfid_p (in) : tfile that owns first_page_p and its continuation chain
 */
int
qfile_assemble_overflow_tuple (THREAD_ENTRY * thread_p, PAGE_PTR first_page_p, QFILE_TUPLE_RECORD * tplrec,
			       struct qmgr_temp_file *tfile_vfid_p)
{
  VPID overflow_vpid = VPID_INITIALIZER;
  PAGE_PTR overflow_page_p = first_page_p;
  int tuple_length = QFILE_GET_TUPLE_LENGTH ((char *) first_page_p + QFILE_PAGE_HEADER_SIZE);
  int copy_offset = 0;
  int copy_size;

  if (tplrec->size < tuple_length)
    {
      if (qfile_reallocate_tuple (tplrec, tuple_length) != NO_ERROR)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }

  do
    {
      copy_size = MIN (tuple_length - copy_offset, qfile_Max_tuple_page_size);

      memcpy (tplrec->tpl + copy_offset, (char *) overflow_page_p + QFILE_PAGE_HEADER_SIZE, copy_size);

      copy_offset += copy_size;
      assert (copy_offset <= tuple_length);

      QFILE_GET_OVERFLOW_VPID (&overflow_vpid, overflow_page_p);

      if (overflow_page_p != first_page_p)
	{
	  /* overflow continuation pages share the same tfile as the first page (see qfile_allocate_new_ovf_page) */
	  qmgr_free_old_page_and_init (thread_p, overflow_page_p, tfile_vfid_p);
	}

      if (VPID_ISNULL (&overflow_vpid))
	{
	  /* end */
	  break;
	}

      /* next overflow page */
      overflow_page_p = qmgr_get_old_page_read_only (thread_p, &overflow_vpid, tfile_vfid_p);
      if (overflow_page_p == NULL)
	{
	  assert_release_error (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }
  while (!VPID_ISNULL (&overflow_vpid));

  return NO_ERROR;
}

/*
 * qfile_get_tuple_from_current_list () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   s_id(in): Scan identifier
 *   tplrec(in): Tuple record descriptor
 *
 * Note: Fetch the current tuple of the given scan identifier into the
 *       tuple descriptor.
 */
static int
qfile_get_tuple_from_current_list (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p,
				   QFILE_TUPLE_RECORD * tuple_record_p)
{
  PAGE_PTR page_p;
  QFILE_TUPLE tuple;

  page_p = scan_id_p->curr_pgptr;
  tuple = (char *) page_p + scan_id_p->curr_offset;

  return qfile_get_tuple (thread_p, page_p, tuple, tuple_record_p, &scan_id_p->list_id);
}

/*
 * qfile_scan_next  () -
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   s_id(in/out): Scan identifier
 *
 * Note: The scan is moved to the next scan item. If there are no more
 *       scan items, S_END is returned.  If an error occurs,
 *       S_ERROR is returned.
 *
 * Note: The scan identifier must be of type LIST FILE scan identifier.
 */
static SCAN_CODE
qfile_scan_next (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p)
{
  PAGE_PTR page_p, next_page_p;
  VPID next_vpid;

  if (scan_id_p->position == S_BEFORE)
    {
      if (scan_id_p->list_id.tuple_cnt > 0)
	{
	  if (scan_id_p->is_read_only)
	    {
	      page_p =
		qmgr_get_old_page_read_only (thread_p, &scan_id_p->list_id.first_vpid, scan_id_p->list_id.tfile_vfid);
	    }
	  else
	    {
	      page_p = qmgr_get_old_page (thread_p, &scan_id_p->list_id.first_vpid, scan_id_p->list_id.tfile_vfid);
	    }
	  if (page_p == NULL)
	    {
	      return S_ERROR;
	    }

	  QFILE_COPY_VPID (&scan_id_p->curr_vpid, &scan_id_p->list_id.first_vpid);
	  scan_id_p->curr_pgptr = page_p;
	  scan_id_p->curr_offset = QFILE_PAGE_HEADER_SIZE;
	  scan_id_p->curr_tpl = (char *) scan_id_p->curr_pgptr + QFILE_PAGE_HEADER_SIZE;
	  scan_id_p->curr_tplno = 0;
	  scan_id_p->position = S_ON;
	  return S_SUCCESS;
	}
      else
	{
	  return S_END;
	}
    }
  else if (scan_id_p->position == S_ON)
    {
      if (scan_id_p->curr_tplno < QFILE_GET_TUPLE_COUNT (scan_id_p->curr_pgptr) - 1)
	{
	  scan_id_p->curr_offset += QFILE_GET_TUPLE_LENGTH (scan_id_p->curr_tpl);
	  scan_id_p->curr_tpl += QFILE_GET_TUPLE_LENGTH (scan_id_p->curr_tpl);
	  scan_id_p->curr_tplno++;
	  return S_SUCCESS;
	}
      else if (qfile_has_next_page (scan_id_p->curr_pgptr))
	{
	  QFILE_GET_NEXT_VPID (&next_vpid, scan_id_p->curr_pgptr);
	  if (WORKMEM_HAS_GROWTH_DEBT (thread_p))
	    {
	      /* another session may read the same list */
	      qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
	      WORKMEM_PAY_GROWTH_DEBT (thread_p);
	    }
	  if (scan_id_p->is_read_only)
	    {
	      next_page_p = qmgr_get_old_page_read_only (thread_p, &next_vpid, scan_id_p->list_id.tfile_vfid);
	    }
	  else
	    {
	      next_page_p = qmgr_get_old_page (thread_p, &next_vpid, scan_id_p->list_id.tfile_vfid);
	    }
	  if (next_page_p == NULL)
	    {
	      return S_ERROR;
	    }

	  if (scan_id_p->curr_pgptr != NULL)
	    {
	      qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
	    }
	  QFILE_COPY_VPID (&scan_id_p->curr_vpid, &next_vpid);
	  scan_id_p->curr_pgptr = next_page_p;
	  scan_id_p->curr_tplno = 0;
	  scan_id_p->curr_offset = QFILE_PAGE_HEADER_SIZE;
	  scan_id_p->curr_tpl = (char *) scan_id_p->curr_pgptr + QFILE_PAGE_HEADER_SIZE;
	  return S_SUCCESS;
	}
      else
	{
	  scan_id_p->position = S_AFTER;

	  if (!scan_id_p->keep_page_on_finish)
	    {
	      scan_id_p->curr_vpid.pageid = NULL_PAGEID;
	      qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
	    }

	  return S_END;
	}
    }
  else if (scan_id_p->position == S_AFTER)
    {
      return S_END;
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_CRSPOS, 0);
      return S_ERROR;
    }
}

/*
 * qfile_scan_prev () -
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   s_id(in/out): Scan identifier
 *
 * Note: The scan is moved to previous scan item. If there are no more
 *       scan items, S_END is returned.  If an error occurs,
 *       S_ERROR is returned.
 */
static SCAN_CODE
qfile_scan_prev (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p)
{
  PAGE_PTR page_p, prev_page_p;
  VPID prev_vpid;

  if (scan_id_p->position == S_BEFORE)
    {
      return S_END;
    }
  else if (scan_id_p->position == S_ON)
    {
      if (scan_id_p->curr_tplno > 0)
	{
	  /* refuse instead of stepping to a garbage offset: prev_len only exists in a backward capable list's header
	   * (same guard as cursor_prev_tuple) */
	  if (!QFILE_LIST_IS_BACKWARD (&scan_id_p->list_id))
	    {
	      assert (false);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_CRSOPR, 0);
	      return S_ERROR;
	    }
	  scan_id_p->curr_offset -= QFILE_GET_PREV_TUPLE_LENGTH (scan_id_p->curr_tpl);
	  scan_id_p->curr_tpl -= QFILE_GET_PREV_TUPLE_LENGTH (scan_id_p->curr_tpl);
	  scan_id_p->curr_tplno--;
	  return S_SUCCESS;
	}
      else if (QFILE_GET_PREV_PAGE_ID (scan_id_p->curr_pgptr) != NULL_PAGEID)
	{
	  QFILE_GET_PREV_VPID (&prev_vpid, scan_id_p->curr_pgptr);
	  if (scan_id_p->is_read_only)
	    {
	      prev_page_p = qmgr_get_old_page_read_only (thread_p, &prev_vpid, scan_id_p->list_id.tfile_vfid);
	    }
	  else
	    {
	      prev_page_p = qmgr_get_old_page (thread_p, &prev_vpid, scan_id_p->list_id.tfile_vfid);
	    }
	  if (prev_page_p == NULL)
	    {
	      return S_ERROR;
	    }

	  qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
	  QFILE_COPY_VPID (&scan_id_p->curr_vpid, &prev_vpid);
	  scan_id_p->curr_pgptr = prev_page_p;
	  scan_id_p->curr_tplno = QFILE_GET_TUPLE_COUNT (prev_page_p) - 1;
	  scan_id_p->curr_offset = QFILE_GET_LAST_TUPLE_OFFSET (prev_page_p);
	  scan_id_p->curr_tpl = (char *) scan_id_p->curr_pgptr + scan_id_p->curr_offset;
	  return S_SUCCESS;
	}
      else
	{
	  scan_id_p->position = S_BEFORE;
	  scan_id_p->curr_vpid.pageid = NULL_PAGEID;
	  qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
	  return S_END;
	}
    }
  else if (scan_id_p->position == S_AFTER)
    {

      if (VPID_ISNULL (&scan_id_p->list_id.first_vpid))
	{
	  return S_END;
	}
      if (scan_id_p->is_read_only)
	{
	  page_p = qmgr_get_old_page_read_only (thread_p, &scan_id_p->list_id.last_vpid, scan_id_p->list_id.tfile_vfid);
	}
      else
	{
	  page_p = qmgr_get_old_page (thread_p, &scan_id_p->list_id.last_vpid, scan_id_p->list_id.tfile_vfid);
	}
      if (page_p == NULL)
	{
	  return S_ERROR;
	}

      scan_id_p->position = S_ON;
      QFILE_COPY_VPID (&scan_id_p->curr_vpid, &scan_id_p->list_id.last_vpid);
      scan_id_p->curr_pgptr = page_p;
      scan_id_p->curr_tplno = QFILE_GET_TUPLE_COUNT (page_p) - 1;
      scan_id_p->curr_offset = QFILE_GET_LAST_TUPLE_OFFSET (page_p);
      scan_id_p->curr_tpl = (char *) scan_id_p->curr_pgptr + scan_id_p->curr_offset;
      return S_SUCCESS;
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_CRSPOS, 0);
      return S_ERROR;
    }
}

/*
 * qfile_save_current_scan_tuple_position () -
 *   return:
 *   s_id(in): Scan identifier
 *   ls_tplpos(in/out): Set to contain current scan tuple position
 *
 * Note: Save current scan tuple position information.
 */
void
qfile_save_current_scan_tuple_position (QFILE_LIST_SCAN_ID * scan_id_p, QFILE_TUPLE_POSITION * tuple_position_p)
{
  tuple_position_p->status = scan_id_p->status;
  tuple_position_p->position = scan_id_p->position;
  tuple_position_p->vpid.pageid = scan_id_p->curr_vpid.pageid;
  tuple_position_p->vpid.volid = scan_id_p->curr_vpid.volid;
  tuple_position_p->offset = scan_id_p->curr_offset;
  tuple_position_p->tpl = scan_id_p->curr_tpl;
  tuple_position_p->tplno = scan_id_p->curr_tplno;
}

static SCAN_CODE
qfile_retrieve_tuple (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p, QFILE_TUPLE_RECORD * tuple_record_p,
		      int peek)
{
  int tuple_size;
  const QFILE_TUPLE_VALUE_TYPE_LIST *type_list = &scan_id_p->list_id.type_list;

  /* the record a scan fills is bound to the scan's layout descriptor here, so callers that pass a local record
   * straight to the fetch path hold a bound slot. The COPY branches also reset the cache after refilling. */
  if (QFILE_GET_OVERFLOW_PAGE_ID (scan_id_p->curr_pgptr) == NULL_PAGEID)
    {
      if (peek)
	{
	  qfile_slot_set_tuple_ptr_and_layout (tuple_record_p, scan_id_p->curr_tpl, 0, type_list);
	}
      else
	{
	  tuple_size = QFILE_GET_TUPLE_LENGTH (scan_id_p->curr_tpl);
	  if (tuple_record_p->size < tuple_size)
	    {
	      if (qfile_reallocate_tuple (tuple_record_p, tuple_size) != NO_ERROR)
		{
		  return S_ERROR;
		}
	    }
	  memcpy (tuple_record_p->tpl, scan_id_p->curr_tpl, tuple_size);
	  qfile_slot_set_tuple_ptr_and_layout (tuple_record_p, tuple_record_p->tpl, tuple_record_p->size, type_list);
	}
    }
  else
    {
      /* tuple has overflow pages */
      if (peek)
	{
	  if (qfile_get_tuple_from_current_list (thread_p, scan_id_p, &scan_id_p->tplrec) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	  qfile_slot_set_tuple_ptr_and_layout (tuple_record_p, scan_id_p->tplrec.tpl, 0, type_list);
	}
      else
	{
	  if (qfile_get_tuple_from_current_list (thread_p, scan_id_p, tuple_record_p) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	  qfile_slot_set_tuple_ptr_and_layout (tuple_record_p, tuple_record_p->tpl, tuple_record_p->size, type_list);
	}
    }

  return S_SUCCESS;
}

/*
 * qfile_jump_scan_tuple_position() -
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   s_id(in/out): Scan identifier
 *   ls_tplpos(in): Scan tuple position
 *   tplrec(in/out): Tuple record descriptor
 *   peek(in): Peek or Copy Tuple
 *
 * Note: Jump to the given list file scan position and fetch the tuple
 *       to the given tuple descriptor, either by peeking or by
 *       copying depending on the value of the peek parameter.
 *
 * Note: Saved scan can only be on "ON" or "AFTER" positions.
 */
SCAN_CODE
qfile_jump_scan_tuple_position (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p,
				QFILE_TUPLE_POSITION * tuple_position_p, QFILE_TUPLE_RECORD * tuple_record_p, int peek)
{
  PAGE_PTR page_p;

  if (tuple_position_p->position == S_ON)
    {
      if (scan_id_p->position == S_ON)
	{
	  if (scan_id_p->curr_vpid.pageid != tuple_position_p->vpid.pageid
	      || scan_id_p->curr_vpid.volid != tuple_position_p->vpid.volid)
	    {
	      if (scan_id_p->is_read_only)
		{
		  page_p =
		    qmgr_get_old_page_read_only (thread_p, &tuple_position_p->vpid, scan_id_p->list_id.tfile_vfid);
		}
	      else
		{
		  page_p = qmgr_get_old_page (thread_p, &tuple_position_p->vpid, scan_id_p->list_id.tfile_vfid);
		}
	      if (page_p == NULL)
		{
		  return S_ERROR;
		}

	      qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);

	      QFILE_COPY_VPID (&scan_id_p->curr_vpid, &tuple_position_p->vpid);
	      scan_id_p->curr_pgptr = page_p;
	    }
	}
      else
	{
	  if (scan_id_p->is_read_only)
	    {
	      page_p = qmgr_get_old_page_read_only (thread_p, &tuple_position_p->vpid, scan_id_p->list_id.tfile_vfid);
	    }
	  else
	    {
	      page_p = qmgr_get_old_page (thread_p, &tuple_position_p->vpid, scan_id_p->list_id.tfile_vfid);
	    }
	  if (page_p == NULL)
	    {
	      return S_ERROR;
	    }

	  QFILE_COPY_VPID (&scan_id_p->curr_vpid, &tuple_position_p->vpid);
	  scan_id_p->curr_pgptr = page_p;
	}
    }
  else
    {
      if (scan_id_p->position == S_ON)
	{
	  qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
	}
    }

  scan_id_p->status = tuple_position_p->status;
  scan_id_p->position = tuple_position_p->position;
  scan_id_p->curr_offset = tuple_position_p->offset;
  scan_id_p->curr_tpl = (char *) scan_id_p->curr_pgptr + scan_id_p->curr_offset;
  scan_id_p->curr_tplno = tuple_position_p->tplno;

  if (scan_id_p->position == S_ON)
    {
      return qfile_retrieve_tuple (thread_p, scan_id_p, tuple_record_p, peek);
    }
  else if (scan_id_p->position == S_BEFORE || scan_id_p->position == S_AFTER)
    {
      return S_END;
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_UNKNOWN_CRSPOS, 0);
      return S_ERROR;
    }
}

/*
 * qfile_start_scan_fix () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   s_id(in/out): Scan identifier
 *
 * Note: Start a scan operation which will keep the accessed list file
 *       pages fixed in the buffer pool. The routine starts the scan
 *       operation either from the beginning or from the last point
 *       scan fix ended.
 */
int
qfile_start_scan_fix (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p)
{
  if (scan_id_p->position == S_ON && !scan_id_p->curr_pgptr)
    {
      if (scan_id_p->is_read_only)
	{
	  scan_id_p->curr_pgptr =
	    qmgr_get_old_page_read_only (thread_p, &scan_id_p->curr_vpid, scan_id_p->list_id.tfile_vfid);
	}
      else
	{
	  scan_id_p->curr_pgptr = qmgr_get_old_page (thread_p, &scan_id_p->curr_vpid, scan_id_p->list_id.tfile_vfid);
	}
      if (scan_id_p->curr_pgptr == NULL)
	{
	  return ER_FAILED;
	}

      scan_id_p->curr_tpl = (char *) scan_id_p->curr_pgptr + scan_id_p->curr_offset;
    }
  else
    {
      scan_id_p->status = S_STARTED;
      scan_id_p->position = S_BEFORE;
    }

  return NO_ERROR;
}

/*
 * qfile_open_list_scan () -
 *   return: int (NO_ERROR or ER_FAILED)
 *   list_id(in): List identifier
 *   s_id(in/out): Scan identifier
 *
 * Note: A scan identifier is created to scan through the given list of tuples.
 */
int
qfile_open_list_scan (QFILE_LIST_ID * list_id_p, QFILE_LIST_SCAN_ID * scan_id_p)
{
  scan_id_p->status = S_OPENED;
  scan_id_p->position = S_BEFORE;
  scan_id_p->keep_page_on_finish = 0;
  scan_id_p->is_read_only = true;
  scan_id_p->curr_vpid.pageid = NULL_PAGEID;
  scan_id_p->curr_vpid.volid = NULL_VOLID;
  QFILE_CLEAR_LIST_ID (&scan_id_p->list_id);
  /* before anything can fail: qfile_close_scan () frees it, and the scan can be on the stack of the caller */
  scan_id_p->tplrec = QFILE_TUPLE_RECORD_INITIALIZER;

  if (qfile_copy_list_id (&scan_id_p->list_id, list_id_p, true, QFILE_SKIP_DEPENDENT) != NO_ERROR)
    {
      return ER_FAILED;
    }

  qfile_slot_set_layout (&scan_id_p->tplrec, &scan_id_p->list_id.type_list);
  assert (qfile_type_list_check (&scan_id_p->list_id.type_list));	/* catch a domp mutation without finalize */

  return NO_ERROR;
}

/*
 * qfile_scan_list () -
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   s_id(in): Scan identifier
 *   tplrec(in/out): Tuple record descriptor
 *   peek(in): Peek or Copy Tuple
 *
 * Note: The regular LIST FILE scan is moved to the next scan tuple and
 *       the tuple is fetched to the tuple record descriptor. If there
 *       are no more scan items(tuples), S_END is returned. If
 *       an error occurs, S_ERROR is returned. If peek is true,
 *       the tplrec->tpl pointer is directly set to point to scan list
 *       file page, otherwise the tuple content is copied to the
 *       tplrec tuple area. If the area inside the tplrec is not enough
 *       it is reallocated by this routine.
 *
 * Note1: The pointer set by a PEEK operation is valid until another scan
 *        operation on the list file or until scan is closed.
 *
 * Note2: When the PEEK is specified, the area pointed by the tuple must not
 *        be modified by the caller.
 */
static SCAN_CODE
qfile_scan_list (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p,
		 SCAN_CODE (*scan_func) (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID *),
		 QFILE_TUPLE_RECORD * tuple_record_p, int peek)
{
  SCAN_CODE qp_scan;

  qp_scan = (*scan_func) (thread_p, scan_id_p);
  if (qp_scan == S_SUCCESS)
    {
      qp_scan = qfile_retrieve_tuple (thread_p, scan_id_p, tuple_record_p, peek);
    }

  return qp_scan;
}

/*
 * qfile_scan_list_next () -
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   s_id(in): Scan identifier
 *   tplrec(in/out): Tuple record descriptor
 *   peek(in): Peek or Copy Tuple
 */
SCAN_CODE
qfile_scan_list_next (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p, QFILE_TUPLE_RECORD * tuple_record_p,
		      int peek)
{
  return qfile_scan_list (thread_p, scan_id_p, qfile_scan_next, tuple_record_p, peek);
}

/*
 * qfile_scan_list_prev () -
 *   return: SCAN_CODE (S_SUCCESS, S_END, S_ERROR)
 *   s_id(in): Scan identifier
 *   tplrec(in/out): Tuple record descriptor
 *   peek(in): Peek or Copy Tuple
 */
SCAN_CODE
qfile_scan_list_prev (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p, QFILE_TUPLE_RECORD * tuple_record_p,
		      int peek)
{
  return qfile_scan_list (thread_p, scan_id_p, qfile_scan_prev, tuple_record_p, peek);
}

/*
 * qfile_end_scan_fix () -
 *   return:
 *   s_id(in/out)   : Scan identifier
 *
 * Note: End a scan fix operation by freeing the current scan page pointer.
 */
void
qfile_end_scan_fix (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p)
{
  if (scan_id_p->position == S_ON && scan_id_p->curr_pgptr)
    {
      qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
    }
  else
    {
      scan_id_p->status = S_ENDED;
      scan_id_p->position = S_AFTER;
    }
}

/*
 * qfile_close_scan () -
 *   return:
 *   s_id(in)   : Scan identifier
 *
 * Note: The scan identifier is closed and allocated areas and page
 *       buffers are freed.
 */
void
qfile_close_scan (THREAD_ENTRY * thread_p, QFILE_LIST_SCAN_ID * scan_id_p)
{
  if (scan_id_p->status == S_CLOSED)
    {
      return;
    }

  if ((scan_id_p->position == S_ON || (scan_id_p->position == S_AFTER && scan_id_p->keep_page_on_finish))
      && scan_id_p->curr_pgptr)
    {
      qmgr_free_old_page_and_init (thread_p, scan_id_p->curr_pgptr, scan_id_p->list_id.tfile_vfid);
    }

  if (scan_id_p->tplrec.tpl != NULL)
    {
      db_private_free_and_init (thread_p, scan_id_p->tplrec.tpl);
      scan_id_p->tplrec.size = 0;
    }
  qfile_slot_clear (&scan_id_p->tplrec);

  qfile_clear_list_id (&scan_id_p->list_id);

  scan_id_p->status = S_CLOSED;
}

#if defined(SERVER_MODE)
/*
 * qfile_compare_tran_id () -
 *   return:
 *   t1(in)     :
 *   t2(in)     :
 */
static int
qfile_compare_tran_id (const void *t1, const void *t2)
{
  return *((int *) t1) - *((int *) t2);
}
#endif /* SERVER_MODE */

/*
 * qfile_hash_db_value_array () - Hash an array of DB_VALUE (DB_VALUE_ARRAY type)
 *   return:
 *   key(in)    :
 *   htsize(in) :
 */
static unsigned int
qfile_hash_db_value_array (const void *key, unsigned int htsize)
{
  UINT64 hash = 0;
  int i;
  const DB_VALUE_ARRAY *array = (const DB_VALUE_ARRAY *) key;
  const DB_VALUE *val;

  if (key != NULL && array->size > 0)
    {
      /* each value's 64-bit hash, combined by rotation: a shift would push the earlier values' bits out */
      for (i = 0, val = array->vals; i < array->size; i++, val++)
	{
	  /* that of a JSON value must not fail: qfile_delete_list_cache_entry () would free an entry that it does not find */
	  hash = mht_combinehash64 (hash, (db_value_type (val) == DB_TYPE_JSON)
				    ? db_json_hash (*db_get_json_document (val)) : mht_valhash64 (val));
	}
    }

  return (mht_foldhash64_to_32 (hash) % htsize);
}

/*
 * qfile_compare_equal_db_value_array () - Compare two arrays of DB_VALUE
 *                                   (DB_VALUE_ARRAY type)
 *   return:
 *   key1(in)   :
 *   key2(in)   :
 */
static int
qfile_compare_equal_db_value_array (const void *key1, const void *key2)
{
  int i;
  const DB_VALUE_ARRAY *array1 = (const DB_VALUE_ARRAY *) key1;
  const DB_VALUE_ARRAY *array2 = (const DB_VALUE_ARRAY *) key2;
  const DB_VALUE *val1, *val2;

  if (key1 == key2 || (array1->size == 0 && array2->size == 0))
    {
      return true;
    }

  if (key1 == NULL || key2 == NULL || array1->size != array2->size)
    {
      return false;
    }

  /* CBRD-28060: values a comparison finds equal can give different results ('A' and 'a', 1.0 and 1.00), so a cached
   * result serves only identical values (domain_key_values_identical ()) */
  for (i = 0, val1 = array1->vals, val2 = array2->vals; i < array1->size; i += 3, val1 += 3, val2 += 3)
    {
      if (!domain_key_values_identical (val1, val2))
	{
	  return false;
	}
    }

  for (i = 1, val1 = array1->vals + 1, val2 = array2->vals + 1; i < array1->size; i += 3, val1 += 3, val2 += 3)
    {
      if (!domain_key_values_identical (val1, val2))
	{
	  return false;
	}
    }

  for (i = 2, val1 = array1->vals + 2, val2 = array2->vals + 2; i < array1->size; i += 3, val1 += 3, val2 += 3)
    {
      if (!domain_key_values_identical (val1, val2))
	{
	  return false;
	}
    }

  return true;
}

/*
 * qfile_initialize_list_cache () - Initialize list cache
 *   return:
 */
int
qfile_initialize_list_cache (THREAD_ENTRY * thread_p)
{
  unsigned int i;
  int n;
  QFILE_POOLED_LIST_CACHE_ENTRY *pent;

  if (QFILE_IS_LIST_CACHE_DISABLED)
    {
      return NO_ERROR;
    }

  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      return ER_FAILED;
    }

  /* array of memory hash tables for list cache; pool for list_ht of QFILE_LIST_CACHE_ENTRY */
  if (qfile_List_cache.list_hts)
    {
      /* if the hash table already exist, clear it out */
      for (i = 0; i < qfile_List_cache.n_hts; i++)
	{
	  (void) mht_map_no_key (thread_p, qfile_List_cache.list_hts[i], qfile_free_list_cache_entry,
				 qfile_List_cache.list_hts[i]);
	  (void) mht_clear (qfile_List_cache.list_hts[i], NULL, NULL);
	  qfile_List_cache.free_ht_list[i] = i + 1;
	}
      qfile_List_cache.free_ht_list[i - 1] = -1;
    }
  else
    {
      /* create */
      qfile_List_cache.n_hts = prm_get_integer_value (PRM_ID_XASL_CACHE_MAX_ENTRIES) + 10;
      qfile_List_cache.list_hts =
	(MHT_TABLE **) shmem_calloc_unlimited (SHMEM_ID_LIST_CACHE, qfile_List_cache.n_hts, sizeof (MHT_TABLE *));
      qfile_List_cache.free_ht_list =
	(int *) shmem_calloc_unlimited (SHMEM_ID_LIST_CACHE, qfile_List_cache.n_hts, sizeof (int));
      if (qfile_List_cache.list_hts == NULL || qfile_List_cache.free_ht_list == NULL)
	{
	  goto error;
	}

      for (i = 0; i < qfile_List_cache.n_hts; i++)
	{
	  qfile_List_cache.list_hts[i] =
#if defined (SERVER_MODE)
	    mht_create_on_heap (shmem_get_heap_id_unlimited (SHMEM_ID_LIST_CACHE),
				"list file cache (DB_VALUE list)", qfile_List_cache.n_hts,
				qfile_hash_db_value_array, qfile_compare_equal_db_value_array);
#else
	    mht_create ("list file cache (DB_VALUE list)", qfile_List_cache.n_hts,
			qfile_hash_db_value_array, qfile_compare_equal_db_value_array);
#endif
	  qfile_List_cache.free_ht_list[i] = i + 1;
	  if (qfile_List_cache.list_hts[i] == NULL)
	    {
	      goto error;
	    }
	}
      qfile_List_cache.free_ht_list[i - 1] = -1;
    }

  qfile_List_cache.n_entries = 0;
  qfile_List_cache.n_pages = 0;
  qfile_List_cache.lookup_counter = 0;
  qfile_List_cache.hit_counter = 0;
  qfile_List_cache.miss_counter = 0;
  qfile_List_cache.full_counter = 0;

  /* list cache entry pool */
  if (qfile_List_cache_entry_pool.pool)
    {
      shmem_free_and_init (qfile_List_cache_entry_pool.pool);
    }

  qfile_List_cache_entry_pool.n_entries = prm_get_integer_value (PRM_ID_LIST_MAX_QUERY_CACHE_ENTRIES) + 10;
  qfile_List_cache_entry_pool.pool =
    (QFILE_POOLED_LIST_CACHE_ENTRY *) shmem_calloc_unlimited (SHMEM_ID_LIST_CACHE,
							      qfile_List_cache_entry_pool.n_entries,
							      sizeof (QFILE_POOLED_LIST_CACHE_ENTRY));
  if (qfile_List_cache_entry_pool.pool == NULL)
    {
      goto error;
    }

  qfile_List_cache_entry_pool.free_list = 0;
  for (pent = qfile_List_cache_entry_pool.pool, n = 0; pent && n < qfile_List_cache_entry_pool.n_entries - 1;
       pent++, n++)
    {
      pent->s.next = n + 1;
    }

  if (pent != NULL)
    {
      pent->s.next = -1;
    }

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  return NO_ERROR;

error:
  if (qfile_List_cache_entry_pool.pool)
    {
      shmem_free_and_init (qfile_List_cache_entry_pool.pool);
    }
  qfile_List_cache_entry_pool.n_entries = 0;
  qfile_List_cache_entry_pool.free_list = -1;

  if (qfile_List_cache.list_hts)
    {
      for (i = 0; i < qfile_List_cache.n_hts && qfile_List_cache.list_hts[i]; i++)
	{
	  mht_destroy (qfile_List_cache.list_hts[i]);
	}
      shmem_free_and_init (qfile_List_cache.list_hts);
      shmem_free_and_init (qfile_List_cache.free_ht_list);
    }
  qfile_List_cache.n_hts = 0;

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  return ER_FAILED;
}

/*
 * qfile_finalize_list_cache () - Finalize list cache
 *   return:
 */
int
qfile_finalize_list_cache (THREAD_ENTRY * thread_p)
{
  unsigned int i;

  if (QFILE_IS_LIST_CACHE_DISABLED)
    {
      return NO_ERROR;
    }

  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      return ER_FAILED;
    }

  /* array of memory hash tables for list cache; pool for list_ht of QFILE_LIST_CACHE_ENTRY */
  if (qfile_List_cache.list_hts)
    {
      for (i = 0; i < qfile_List_cache.n_hts; i++)
	{
	  bool invalidate = true;
	  (void) mht_map_no_key (thread_p, qfile_List_cache.list_hts[i], qfile_end_use_of_list_cache_entry_local,
				 &invalidate);
	  mht_destroy (qfile_List_cache.list_hts[i]);
	}
      shmem_free_and_init (qfile_List_cache.list_hts);
    }

  if (qfile_List_cache.free_ht_list)
    {
      shmem_free_and_init (qfile_List_cache.free_ht_list);
    }

  /* list cache entry pool */
  if (qfile_List_cache_entry_pool.pool)
    {
      shmem_free_and_init (qfile_List_cache_entry_pool.pool);
    }

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  return NO_ERROR;
}

/*
 * qfile_reassign_list_cache_entry_owner () - re-point one list cache entry at its new owning
 *   XASL cache entry (mht_map_no_key callback)
 *   return: NO_ERROR
 *   data(in): QFILE_LIST_CACHE_ENTRY *
 *   args(in): XASL_CACHE_ENTRY * (the new owner)
 */
static int
qfile_reassign_list_cache_entry_owner (THREAD_ENTRY * thread_p, void *data, void *args)
{
  QFILE_LIST_CACHE_ENTRY *lent = (QFILE_LIST_CACHE_ENTRY *) data;
  XASL_CACHE_ENTRY *new_owner = (XASL_CACHE_ENTRY *) args;

  lent->xcache_entry = new_owner;
  lent->query_string = new_owner->sql_info.sql_hash_text;

  return NO_ERROR;
}

/*
 * qfile_move_list_cache () - Hand the result cache of an XASL cache entry over to the entry that replaces it.
 *   return:
 *   from(in/out) : the entry that is recompiled
 *   to(in/out)   : the entry that replaces it
 *
 * Note: The back-pointers of the results (xcache_entry, query_string) are set at creation and would dangle once the old
 *       entry is freed, so they are moved too. It is all done in CSECT_QPROC_LIST_CACHE: one who removes the entries of
 *       the query meanwhile (xcache_invalidate_entries) clears the result cache of both, and would free the hash table
 *       the new entry is about to have.
 *       If nothing is moved, the results go with the last user of the old entry (xcache_unfix).
 */
void
qfile_move_list_cache (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * from, XASL_CACHE_ENTRY * to)
{
  if (QFILE_IS_LIST_CACHE_DISABLED || csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      return;
    }

  /* the new entry is in the cache already, and one who runs it may have given it a result cache */
  if (from->list_ht_no >= 0 && to->list_ht_no < 0)
    {
      to->list_ht_no = from->list_ht_no;
      from->list_ht_no = -1;
      (void) mht_map_no_key (thread_p, qfile_List_cache.list_hts[to->list_ht_no],
			     qfile_reassign_list_cache_entry_owner, to);
    }

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);
}

/*
 * qfile_clear_list_cache () - Clear out list cache hash table
 *   return:
 *   list_ht_no(in)     :
 */
int
qfile_clear_list_cache (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xcache_entry, bool invalidate)
{
  int rc;
  int cnt;
  int list_ht_no;

  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      goto end;
    }

  if (QFILE_IS_LIST_CACHE_DISABLED || xcache_entry->list_ht_no < 0)
    {
      goto end;
    }

  if (qfile_List_cache.n_hts == 0)
    {
      goto end;
    }

  list_ht_no = xcache_entry->list_ht_no;

  if (qfile_get_list_cache_number_of_entries (list_ht_no) == 0)
    {
      /* if no entries, to invalidate free the entry here */
      if (invalidate)
	{
	  xcache_entry->list_ht_no = -1;
	  qcache_free_ht_no (thread_p, list_ht_no);
	}
      goto end;
    }

  cnt = 0;
  do
    {
      rc =
	mht_map_no_key (thread_p, qfile_List_cache.list_hts[list_ht_no], qfile_end_use_of_list_cache_entry_local,
			&invalidate);
      if (rc != NO_ERROR)
	{
	  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);
	  thread_sleep (10);	/* 10 msec */
	  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
    }
  while (rc != NO_ERROR && cnt++ < 10);

  if (rc != NO_ERROR)
    {
      /* unhappy condition; if this happens, memory leak will occurrs */
      er_log_debug (ARG_FILE_LINE, "ls_clear_list_cache: failed to delete all entries\n");
    }

end:
  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  return NO_ERROR;
}

/*
 * qfile_allocate_list_cache_entry () - Allocate the entry or get one from the pool
 *   return:
 *   req_size(in)       :
 */
static QFILE_LIST_CACHE_ENTRY *
qfile_allocate_list_cache_entry (int req_size)
{
  /* this function should be called within CSECT_QPROC_LIST_CACHE */
  QFILE_POOLED_LIST_CACHE_ENTRY *pent = NULL;

  if (req_size > RESERVED_SIZE_FOR_LIST_CACHE_ENTRY || qfile_List_cache_entry_pool.free_list == -1)
    {
      /* malloc from the heap if required memory size is bigger than reserved, or the pool is exhausted */
      pent =
	(QFILE_POOLED_LIST_CACHE_ENTRY *) shmem_alloc_limited (SHMEM_ID_LIST_CACHE,
							       req_size + ADDITION_FOR_POOLED_LIST_CACHE_ENTRY);
      if (pent != NULL)
	{
	  /* mark as to be freed rather than returning back to the pool */
	  pent->s.next = -2;
	}
      else
	{
	  er_log_debug (ARG_FILE_LINE, "ls_alloc_list_cache_ent: allocation failed\n");
	}
    }
  else
    {
      /* get one from the pool */
      assert ((qfile_List_cache_entry_pool.free_list <= qfile_List_cache_entry_pool.n_entries)
	      && (qfile_List_cache_entry_pool.free_list >= 0));
      pent = &qfile_List_cache_entry_pool.pool[qfile_List_cache_entry_pool.free_list];

      assert (pent->s.next <= qfile_List_cache_entry_pool.n_entries && pent->s.next >= -1);
      qfile_List_cache_entry_pool.free_list = pent->s.next;
      pent->s.next = -1;
    }

  /* initialize */
  if (pent)
    {
      assert (sizeof (pent->s.entry) >= sizeof (QFILE_LIST_CACHE_ENTRY));

      (void) memset ((void *) &pent->s.entry, 0, sizeof (QFILE_LIST_CACHE_ENTRY));
    }
  else
    {
      return NULL;
    }

  return &pent->s.entry;
}

/*
 * qfile_free_list_cache_entry () -  Remove the entry from the hash and free it
 *                              Can be used by mht_map_no_key() function
 *   return:
 *   data(in)   :
 *   args(in)   :
 */
static int
qfile_free_list_cache_entry (THREAD_ENTRY * thread_p, void *data, void *args)
{
  /* this function should be called within CSECT_QPROC_LIST_CACHE */
  QFILE_POOLED_LIST_CACHE_ENTRY *pent;
  QFILE_LIST_CACHE_ENTRY *lent = (QFILE_LIST_CACHE_ENTRY *) data;
  HL_HEAPID old_pri_heap_id;
  int i;
#if !defined (NDEBUG)
  int idx;
#endif

  if (data == NULL)
    {
      return ER_FAILED;
    }

  /*
   * Clear out parameter values. (DB_VALUE containers)
   * Remind that the parameter values are cloned in list-cache shared heap context
   */
  old_pri_heap_id = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_LIST_CACHE));
  for (i = 0; i < lent->param_values.size; i++)
    {
      (void) pr_clear_value (&lent->param_values.vals[i]);
    }
  (void) db_change_private_heap (thread_p, old_pri_heap_id);

  /* if this entry is from the pool return it, else free it */
  pent = POOLED_LIST_CACHE_ENTRY_FROM_LIST_CACHE_ENTRY (lent);
  if (pent->s.next == -2)
    {
      shmem_free_and_init (pent);
    }
  else
    {
      /* return it back to the pool */
      (void) memset (&pent->s.entry, 0, sizeof (QFILE_LIST_CACHE_ENTRY));
      pent->s.next = qfile_List_cache_entry_pool.free_list;

#if !defined (NDEBUG)
      idx = (int) (pent - qfile_List_cache_entry_pool.pool);
      assert (idx <= qfile_List_cache_entry_pool.n_entries && idx >= 0);
#endif

      qfile_List_cache_entry_pool.free_list = CAST_BUFLEN (pent - qfile_List_cache_entry_pool.pool);
    }

  return NO_ERROR;
}

/*
 * qfile_print_list_cache_entry () - Print the entry
 *                              Will be used by mht_dump() function
 *   return:
 *   fp(in)     :
 *   key(in)    :
 *   data(in)   :
 *   args(in)   :
 */
static int
qfile_print_list_cache_entry (THREAD_ENTRY * thread_p, FILE * fp, const void *key, void *data, void *args)
{
  QFILE_LIST_CACHE_ENTRY *ent = (QFILE_LIST_CACHE_ENTRY *) data;
  int i;
  char str[20];
  TP_DOMAIN **d;
  time_t tmp_time;
  struct tm *c_time_struct, tm_val;

  if (!ent)
    {
      return false;
    }
  if (fp == NULL)
    {
      fp = stdout;
    }

  fprintf (fp, "LIST_CACHE_ENTRY (%p) {\n", data);
  fprintf (fp, "  param_values = [");

  for (i = 0; i < ent->param_values.size; i++)
    {
      fprintf (fp, " ");
      db_fprint_value (fp, &ent->param_values.vals[i]);
    }

  fprintf (fp, " ]\n");
  fprintf (fp, "  list_id = { type_list { %d", ent->list_id.type_list.type_cnt);

  for (i = 0, d = ent->list_id.type_list.domp; i < ent->list_id.type_list.type_cnt && d && *d; i++, d++)
    {
      fprintf (fp, " %s/%d", (*d)->type->name, TP_DOMAIN_TYPE ((*d)));
    }

  fprintf (fp,
	   " } tuple_cnt %lld page_cnt %d first_vpid { %d %d } last_vpid { %d %d } lasttpl_len %d query_id %lld  "
	   " temp_vfid { %d %d } }\n", (long long) ent->list_id.tuple_cnt, ent->list_id.page_cnt,
	   ent->list_id.first_vpid.pageid, ent->list_id.first_vpid.volid, ent->list_id.last_vpid.pageid,
	   ent->list_id.last_vpid.volid, ent->list_id.lasttpl_len, (long long) ent->list_id.query_id,
	   ent->list_id.temp_vfid.fileid, ent->list_id.temp_vfid.volid);

#if defined(SERVER_MODE)
  fprintf (fp, "  tran_isolation = %d\n", ent->tran_isolation);
  fprintf (fp, "  tran_index_array = [");

  for (i = 0; (unsigned int) i < ent->last_ta_idx; i++)
    {
      fprintf (fp, " %d", ent->tran_index_array[i]);
    }

  fprintf (fp, " ]\n");
  fprintf (fp, "  last_ta_idx = %lld\n", (long long) ent->last_ta_idx);
#endif /* SERVER_MODE */

  /* a plan that left the cache has freed its text; it marked its results in use before (qfile_clear_list_cache ()) */
  fprintf (fp, "  query_string = %s\n", ent->deletion_marker ? "(not in the plan cache)" : ent->query_string);

  tmp_time = ent->time_created.tv_sec;
  c_time_struct = localtime_r (&tmp_time, &tm_val);
  if (c_time_struct == NULL)
    {
      fprintf (fp, "  ent->time_created.tv_sec is invalid (%ld)\n", ent->time_last_used.tv_sec);
    }
  else
    {
      (void) strftime (str, sizeof (str), "%x %X", c_time_struct);
      fprintf (fp, "  time_created = %s.%d\n", str, (int) ent->time_created.tv_usec);
    }

  tmp_time = ent->time_last_used.tv_sec;
  c_time_struct = localtime_r (&tmp_time, &tm_val);
  if (c_time_struct == NULL)
    {
      fprintf (fp, "  ent->time_last_used.tv_sec is invalid (%ld)\n", ent->time_last_used.tv_sec);
    }
  else
    {
      (void) strftime (str, sizeof (str), "%x %X", c_time_struct);
      fprintf (fp, "  time_last_used = %s.%d\n", str, (int) ent->time_last_used.tv_usec);

      fprintf (fp, "  ref_count = %d\n", ent->ref_count);
      fprintf (fp, "  deletion_marker = %s\n", (ent->deletion_marker) ? "true" : "false");
      fprintf (fp, "  invalidate = %s\n", (ent->invalidate) ? "true" : "false");
      fprintf (fp, "}\n");
    }

  return true;
}

/*
 * qfile_dump_list_cache_internal () -
 *   return:
 *   fp(in)     :
 */
int
qfile_dump_list_cache_internal (THREAD_ENTRY * thread_p, FILE * fp)
{
  unsigned int i;

  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      return ER_FAILED;
    }

  if (!fp)
    {
      fp = stdout;
    }

  fprintf (fp,
	   "LIST_CACHE {\n  n_hts %d\n  n_entries %d  n_pages %d\n"
	   "  lookup_counter %d\n  hit_counter %d\n  miss_counter %d\n  full_counter %d\n}\n",
	   qfile_List_cache.n_hts, qfile_List_cache.n_entries, qfile_List_cache.n_pages,
	   qfile_List_cache.lookup_counter, qfile_List_cache.hit_counter, qfile_List_cache.miss_counter,
	   qfile_List_cache.full_counter);

  for (i = 0; i < qfile_List_cache.n_hts; i++)
    {
      if (mht_count (qfile_List_cache.list_hts[i]) > 0)
	{
	  fprintf (fp, "\nlist_hts[%d] %p\n", i, (void *) qfile_List_cache.list_hts[i]);
	  (void) mht_dump (thread_p, fp, qfile_List_cache.list_hts[i], true, qfile_print_list_cache_entry, NULL);
	}
    }

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  return NO_ERROR;
}

#if defined (CUBRID_DEBUG)
/*
 * qfile_dump_list_cache () -
 *   return:
 *   fname(in)  :
 */
int
qfile_dump_list_cache (THREAD_ENTRY * thread_p, const char *fname)
{
  int rc;
  FILE *fp;

  if (QFILE_IS_LIST_CACHE_DISABLED)
    {
      return ER_FAILED;
    }

  if (qfile_List_cache.n_hts == 0 || !qfile_List_cache.list_hts)
    {
      return ER_FAILED;
    }

  fp = (fname) ? fopen (fname, "a") : stdout;
  if (!fp)
    {
      fp = stdout;
    }

  rc = qfile_dump_list_cache_internal (thread_p, fp);

  if (fp != stdout)
    {
      fclose (fp);
    }

  return rc;
}
#endif

/*
 * qfile_delete_list_cache_entry () - Delete a list cache entry
 *                               Can be used by mht_map_no_key() function
 *   return:
 *   data(in/out)   :
 *   args(in)   :
 */
static int
qfile_delete_list_cache_entry (THREAD_ENTRY * thread_p, void *data)
{
  /* this function should be called within CSECT_QPROC_LIST_CACHE */
  QFILE_LIST_CACHE_ENTRY *lent = (QFILE_LIST_CACHE_ENTRY *) data;
  int error_code = ER_FAILED;
  bool invalidate;
  int ht_no;

  if (data == NULL || lent->list_ht_no < 0)
    {
      return ER_FAILED;
    }

  invalidate = lent->invalidate;
  ht_no = lent->list_ht_no;

  /* update counter */
  qfile_List_cache.n_entries--;
  qfile_List_cache.n_pages -= lent->list_id.page_cnt;

  /* remove the entry from the hash table */
  if (mht_rem2 (qfile_List_cache.list_hts[lent->list_ht_no], &lent->param_values, lent, NULL, NULL) != NO_ERROR)
    {
      if (!lent->deletion_marker)
	{
	  char *s = NULL;

	  if (lent->param_values.size > 0)
	    {
	      s = pr_valstring (&lent->param_values.vals[0]);
	    }

	  er_log_debug (ARG_FILE_LINE,
			"ls_delete_list_cache_ent: mht_rem failed for param_values { %d %s ...}\n",
			lent->param_values.size, s ? s : "(null)");
	  if (s)
	    {
	      db_private_free (thread_p, s);
	    }
	}
    }

  /* destroy the temp file of XASL_ID */
  if (!VFID_ISNULL (&lent->list_id.temp_vfid)
      && file_temp_retire_preserved (thread_p, &lent->list_id.temp_vfid) != NO_ERROR)
    {
      er_log_debug (ARG_FILE_LINE, "ls_delete_list_cache_ent: fl_destroy failed for vfid { %d %d }\n",
		    lent->list_id.temp_vfid.fileid, lent->list_id.temp_vfid.volid);
    }

  /* clear list_id */
  qfile_update_qlist_count (thread_p, &lent->list_id, 1);
  qfile_clear_list_id (&lent->list_id);

  /* to check if it's the last list cache entry of the hash table */
  if (invalidate && qfile_get_list_cache_number_of_entries (ht_no) == 0)
    {
      /* this hash table has no entries and invalidated
       * it needs to free
       */
      if (lent->xcache_entry->list_ht_no == ht_no)
	{
	  /* otherwise the owner left the cache while the result was in use, and its memory may be another entry now */
	  lent->xcache_entry->list_ht_no = -1;
	}
      qcache_free_ht_no (thread_p, ht_no);
    }

  error_code = qfile_free_list_cache_entry (thread_p, lent, NULL);

  return error_code;
}

/*
 * qfile_end_use_of_list_cache_entry_local ()
 *   return:
 *   data(in)   : a list cached entry
 *   args(in)   : invalidate is true if the xcache entry is erased
 */
static int
qfile_end_use_of_list_cache_entry_local (THREAD_ENTRY * thread_p, void *data, void *args)
{
  QFILE_LIST_CACHE_ENTRY *lent = (QFILE_LIST_CACHE_ENTRY *) data;

  if (lent == NULL)
    {
      return ER_FAILED;
    }

  if (lent->invalidate == false)
    {
      lent->invalidate = *((bool *) args);
    }

  /* the call below drops this transaction from the users of the entry and may delete the entry; the query entries
   * of this transaction must not end the use of it again */
  qmgr_forget_list_cache_entry (thread_p, lent);

  return qfile_end_use_of_list_cache_entry (thread_p, lent, true);
}

#if defined (SERVER_MODE)
/*
 * qfile_is_list_cache_older_than_change () - whether the snapshot of the transaction may miss a committed change of
 *					      a class the query reads
 *   return: true if it may miss one
 *   xasl(in) : the XASL cache entry of the query
 *   no_snapshot_is_older(in) : the result when the transaction has no snapshot and a change is recorded
 *
 * Note: called within CSECT_QPROC_LIST_CACHE. Every commit a snapshot does not see has an MVCCID at or above the lowest
 *       active MVCCID of the snapshot (computed from its active list), and the slot keeps the highest MVCCID of the
 *       commits of its classes. So a slot below that bound means the snapshot sees every recorded commit of the
 *       classes; a slot at or above it may hide a commit with a smaller MVCCID that ended after the one recorded
 *       (commits do not come in MVCCID order), so it counts as missed. A snapshot taken now sees every recorded change
 *       whose transaction has finished committing, so without a snapshot a lookup is not older than any change: an
 *       entry is only stored by a snapshot that sees every recorded change (or before the change, then the commit
 *       removes it). Only the lookup of a read committed statement comes without a snapshot: a statement that reads a
 *       cached subquery, or a repeatable read transaction, takes its snapshot before the lookup, as the statement reads
 *       its classes with it.
 */
static bool
qfile_is_list_cache_older_than_change (THREAD_ENTRY * thread_p, const XASL_CACHE_ENTRY * xasl,
				       bool no_snapshot_is_older)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  MVCC_SNAPSHOT *snapshot;
  MVCCID change_mvccid;
  MVCCID lowest_unseen = MVCCID_NULL;
  int i;

  snapshot = (tdes != NULL && tdes->mvccinfo.snapshot.valid) ? &tdes->mvccinfo.snapshot : NULL;

  for (i = 0; i < xasl->n_related_objects; i++)
    {
      change_mvccid = qfile_List_cache_last_change[QFILE_LIST_CACHE_CHANGE_SLOT (&xasl->related_objects[i].oid)];
      if (!MVCCID_IS_VALID (change_mvccid))
	{
	  continue;
	}

      if (snapshot == NULL)
	{
	  if (no_snapshot_is_older)
	    {
	      return true;
	    }
	  continue;
	}

      if (lowest_unseen == MVCCID_NULL)
	{
	  /* the lowest MVCCID the snapshot may not see, from its own active list: snapshot->lowest_active_mvccid copies
	   * the global lowest active MVCCID, which may lag (mvcctable::complete_mvcc () does not always advance it)
	   * and then refused every store until it moved again. The snapshot sees every MVCCID below that copy, so the
	   * bound is the higher of the two */
	  lowest_unseen = snapshot->m_active_mvccs.compute_lowest_active_mvccid ();
	  if (MVCC_ID_PRECEDES (lowest_unseen, snapshot->lowest_active_mvccid))
	    {
	      lowest_unseen = snapshot->lowest_active_mvccid;
	    }
	}

      if (!MVCC_ID_PRECEDES (change_mvccid, lowest_unseen))
	{
	  /* a commit at or above the lowest MVCCID the snapshot may not see may be one it does not see */
	  return true;
	}
    }

  return false;
}
#endif /* SERVER_MODE */

/*
 * qfile_record_list_cache_changes () - Record that a committing transaction changed the classes
 *   return: true if the list cache has entries, so the caller has to invalidate the entries of the classes
 *   mvccid(in) : the MVCCID of the committing transaction
 *   class_oids(in) : the classes it changed
 *   n_class_oids(in) : the number of them
 *
 * Note: called before the commit makes the changes visible to new snapshots. The record and the check of the entries
 *       are done in one critical section: an entry stored before it is found and invalidated by the caller, and a
 *       store after it sees the record (qfile_update_list_cache_entry ()).
 */
bool
qfile_record_list_cache_changes (THREAD_ENTRY * thread_p, MVCCID mvccid, const OID * class_oids, int n_class_oids)
{
  bool has_entries = true;
#if defined (SERVER_MODE)
  int i, slot;

  if (QFILE_IS_LIST_CACHE_DISABLED || !MVCCID_IS_VALID (mvccid))
    {
      /* no record: also the check of the entries without the critical section */
      return !qfile_has_no_cache_entries ();
    }

  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      /* cannot record: no new entry is refused, the caller invalidates as before */
      return true;
    }

  for (i = 0; i < n_class_oids; i++)
    {
      slot = QFILE_LIST_CACHE_CHANGE_SLOT (&class_oids[i]);
      if (!MVCCID_IS_VALID (qfile_List_cache_last_change[slot])
	  || MVCC_ID_PRECEDES (qfile_List_cache_last_change[slot], mvccid))
	{
	  qfile_List_cache_last_change[slot] = mvccid;
	}
    }

  has_entries = (qfile_List_cache.n_entries > 0);

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);
#else /* SERVER_MODE */
  has_entries = !qfile_has_no_cache_entries ();
#endif /* SERVER_MODE */

  return has_entries;
}

/*
 * qfile_is_list_cache_store_refused () - whether a result of the query made with the snapshot of the transaction would
 *					  be refused by qfile_update_list_cache_entry ()
 *   return: true if it would
 *   xasl(in) : the XASL cache entry of the query
 *   params(in) : the parameter values (the key of the result)
 *
 * Note: tells the run of a cached subquery that the client makes only to store its result that it need not run
 *       (SUBQUERY_CACHE_PRE_EXECUTION): the statement runs the subquery itself then. A commit after the check may
 *       refuse the store all the same, and the end of the last use of a marked entry may let it pass.
 */
bool
qfile_is_list_cache_store_refused (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xasl, const DB_VALUE_ARRAY * params)
{
#if defined (SERVER_MODE)
  bool refused;

  /* not as a reader: mht_get () moves the entry in the LRU list of the hash table */
  if (QFILE_IS_LIST_CACHE_DISABLED || csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      return false;
    }

  refused = qfile_is_list_cache_older_than_change (thread_p, xasl, true);
  if (!refused && xasl->list_ht_no >= 0)
    {
      /* an entry of the key marked to be deleted while a transaction still uses it refuses the store as well */
      const QFILE_LIST_CACHE_ENTRY *lent =
	(QFILE_LIST_CACHE_ENTRY *) mht_get (qfile_List_cache.list_hts[xasl->list_ht_no], params);
      refused = (lent != NULL && lent->deletion_marker);
    }

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  return refused;
#else /* SERVER_MODE */
  return false;
#endif /* SERVER_MODE */
}

/*
 * qfile_lookup_list_cache_entry () - Lookup the list cache with the parameter
 * values (DB_VALUE array) bound to the query
 *   return:
 *   xasl(in/out) :
 *   params(in) :
 *   result_cached(out) : true if a cached result was found
 *   holders(in/out)    : if not NULL and this lookup adds the transaction to the users of the entry, the entry is
 *                        pushed here; the caller ends those uses with qfile_end_use_of_list_cache_holders ()
 *
 * Behavior:
 *   - Look up the hash table to get the cached result with the parameter values as the key.
 *   - As a side effect, xasl->list_ht_no gets a new hash table number if it was -1.
 */
QFILE_LIST_CACHE_ENTRY *
qfile_lookup_list_cache_entry (THREAD_ENTRY * thread_p, XASL_CACHE_ENTRY * xasl, const DB_VALUE_ARRAY * params,
			       bool * result_cached, QFILE_LIST_CACHE_HOLDER ** holders)
{
  QFILE_LIST_CACHE_ENTRY *lent = NULL;
#if defined(SERVER_MODE)
  int tran_index;
  TRAN_ISOLATION tran_isolation;
  bool new_tran = true;
#if defined(WINDOWS)
  unsigned int num_elements;
#else
  size_t num_elements;
#endif
#endif /* SERVER_MODE */
#if defined (SERVER_MODE) && !defined (NDEBUG)
  size_t i_idx, num_active_users;
#endif



  QFILE_LIST_CACHE_HOLDER *holder = NULL;

  *result_cached = false;

  if (QFILE_IS_LIST_CACHE_DISABLED)
    {
      return NULL;
    }

  if (qfile_List_cache.n_hts == 0)
    {
      return NULL;
    }

#if defined(SERVER_MODE)
  if (holders != NULL)
    {
      /* allocated before the critical section; without it the use could not be ended, so it is a miss */
      holder = (QFILE_LIST_CACHE_HOLDER *) shmem_alloc_limited (SHMEM_ID_LIST_CACHE, sizeof (QFILE_LIST_CACHE_HOLDER));
      if (holder == NULL)
	{
	  /* a miss is no error: the caller runs the subquery, which must not start with the error of the refusal */
	  er_clear ();
	  return NULL;
	}
    }
#endif /* SERVER_MODE */

  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      if (holder != NULL)
	{
	  shmem_free_and_init (holder);
	}
      return NULL;
    }

  if (xasl->list_ht_no < 0)
    {
      if ((xasl->list_ht_no = qcache_get_new_ht_no (thread_p)) < 0)
	{
	  goto end;
	}
    }

#if defined(SERVER_MODE)
  tran_index =
#endif
    LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  /* look up the hash table with the key */
  lent = (QFILE_LIST_CACHE_ENTRY *) mht_get (qfile_List_cache.list_hts[xasl->list_ht_no], params);
  qfile_List_cache.lookup_counter++;	/* counter */

#if defined(SERVER_MODE)
  if (lent != NULL && qfile_is_list_cache_older_than_change (thread_p, xasl, false))
    {
      /* the entry has a class change that my snapshot does not see (e.g. a repeatable read transaction whose
       * snapshot is older than the commit): the cached result is not mine to read */
      lent = NULL;
    }
#endif /* SERVER_MODE */

  if (lent)
    {
#if defined(SERVER_MODE)
      unsigned int i;
#endif
      /* check if it is marked to be deleted */
      if (lent->deletion_marker)
	{
#if defined(SERVER_MODE)
	  if (lent->last_ta_idx == 0)
#endif
	    {
	      qfile_delete_list_cache_entry (thread_p, lent);
	    }
	  goto end;
	}

      *result_cached = true;

#if defined(SERVER_MODE)
      /* check if the cache is owned by me */
      for (i = 0; i < lent->last_ta_idx; i++)
	{
	  if (lent->tran_index_array[i] == tran_index)
	    {
	      new_tran = false;
	      break;
	    }
	}

      /* finally, we found an useful cache entry to reuse */
      if (new_tran)
	{
	  /* record my transaction id into the entry and adjust timestamp and reference counter */
	  lent->uncommitted_marker = true;
	  if (lent->last_ta_idx < (size_t) MAX_NTRANS)
	    {
	      num_elements = (int) lent->last_ta_idx;
	      (void) lsearch (&tran_index, lent->tran_index_array, &num_elements, sizeof (int), qfile_compare_tran_id);
	      lent->last_ta_idx = num_elements;
	      if (holder != NULL)
		{
		  /* pushed in the critical section: threads of one statement may share the list */
		  holder->lent = lent;
		  holder->next = *holders;
		  *holders = holder;
		  holder = NULL;
		}
	    }
#if !defined (NDEBUG)
	  for (i_idx = 0, num_active_users = 0; i_idx < lent->last_ta_idx; i_idx++)
	    {
	      if (lent->tran_index_array[i_idx] > 0)
		{
		  num_active_users++;
		}
	    }
	  assert (lent->last_ta_idx == num_active_users);
#endif
	}
#endif /* SERVER_MODE */

      (void) gettimeofday (&lent->time_last_used, NULL);
      lent->ref_count++;
    }

end:

  if (*result_cached)
    {
      qfile_List_cache.hit_counter++;	/* counter */
    }
  else
    {
      qfile_List_cache.miss_counter++;	/* counter */
    }

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  if (holder != NULL)
    {
      /* not used: a miss, or the transaction was already a user of the entry */
      shmem_free_and_init (holder);
    }

  if (*result_cached)
    {
      return lent;
    }

  return NULL;
}

/*
 * qfile_end_use_of_list_cache_holders () - End the uses that qfile_lookup_list_cache_entry () pushed to holders
 *   return:
 *   holders(in/out) : the list; empty on return
 *
 * Note: called once the statement no longer reads the cached list files, after every thread of it has finished.
 */
void
qfile_end_use_of_list_cache_holders (THREAD_ENTRY * thread_p, QFILE_LIST_CACHE_HOLDER ** holders)
{
  QFILE_LIST_CACHE_HOLDER *holder, *next;

  for (holder = *holders; holder != NULL; holder = next)
    {
      next = holder->next;
      (void) qfile_end_use_of_list_cache_entry (thread_p, holder->lent, false);
      shmem_free_and_init (holder);
    }

  *holders = NULL;
}

static bool
qfile_is_early_time (struct timeval *a, struct timeval *b)
{
  if (a->tv_sec == b->tv_sec)
    {
      return a->tv_usec < b->tv_usec;
    }
  else
    {
      return a->tv_sec < b->tv_sec;
    }
}

/*
 * qfile_update_list_cache_entry () - Update list cache entry if exist or create new
 *                               one
 *   return:
 *   params(in) :
 *   list_id(in) :
 *   xasl(in) :
 *
 * Behavior:
 *   - Put the query result into the proper hash table with the key of the parameter values (DB_VALUE array) and the
 *     data of LIST ID.
 *   - If an entry with the same key is already there, return it and keep its result.
 */
QFILE_LIST_CACHE_ENTRY *
qfile_update_list_cache_entry (THREAD_ENTRY * thread_p, const DB_VALUE_ARRAY * params, const QFILE_LIST_ID * list_id,
			       XASL_CACHE_ENTRY * xasl)
{
  QFILE_LIST_CACHE_ENTRY *lent;
  MHT_TABLE *ht;

#if defined(SERVER_MODE)
  int tran_index;
  TRAN_ISOLATION tran_isolation;
#if defined(WINDOWS)
  unsigned int num_elements;
#else
  size_t num_elements;
#endif
#if !defined (NDEBUG)
  size_t i_idx, num_active_users;
#endif
#endif /* SERVER_MODE */
  HL_HEAPID old_pri_heap_id;
  int i;
  int alloc_size;
  int list_ht_no;

  if (QFILE_IS_LIST_CACHE_DISABLED)
    {
      return NULL;
    }
  if (qfile_List_cache.n_hts == 0)
    {
      return NULL;
    }

  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      return NULL;
    }

#if defined(SERVER_MODE)
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tran_isolation = logtb_find_isolation (tran_index);
#endif /* SERVER_MODE */

  /*
   * The other competing thread which is running the same query
   * already updated this entry after that this and the thread had failed
   * to find the query in the cache.
   * The other case is that the query could be marked not to look up
   * the cache but update the cache with its result.
   * Then, try to delete the previous one and insert new one.
   * If fail to delete, leave the cache without touch.
   */

  list_ht_no = xasl->list_ht_no;
  if (list_ht_no < 0)
    {
      /* the entry was removed from the cache, or handed its result cache over to its replacement, while it ran */
      lent = NULL;
      goto end;
    }

#if defined(SERVER_MODE)
  if (qfile_is_list_cache_older_than_change (thread_p, xasl, true))
    {
      /* my snapshot misses a committed change of a class of the query, and that commit removed the entries of the
       * query before mine was made: storing my result would hand the old result to transactions that start after the
       * commit. Do not cache it (and do not use an entry of the cache either) */
      lent = NULL;
      goto end;
    }
#endif /* SERVER_MODE */

  ht = qfile_List_cache.list_hts[list_ht_no];
  do
    {
      /* check again whether the entry is in the cache */
      lent = (QFILE_LIST_CACHE_ENTRY *) mht_get (ht, params);
      if (lent == NULL)
	{
	  break;
	}

      /* an entry marked to be deleted (its query was invalidated while it was in use) must not be handed out again:
       * its last user deletes it, so do not cache my result. It is not deleted here: deleting the last entry of an
       * invalidated query also frees the hash table (qcache_free_ht_no) */
      if (lent->deletion_marker)
	{
	  lent = NULL;
	  goto end;
	}

#if defined(SERVER_MODE)
      /* the entry that is in the cache is same with mine; do not duplicate the cache entry */
      /* record my transaction id into the entry and adjust timestamp and reference counter, also when other
       * transactions use it: the caller keeps the entry (query_p->list_ent) and ends that use with
       * qfile_end_use_of_list_cache_entry (), so the other users must not delete the entry before that */
      if (lent->last_ta_idx < (size_t) MAX_NTRANS)
	{
	  num_elements = (int) lent->last_ta_idx;
	  (void) lsearch (&tran_index, lent->tran_index_array, &num_elements, sizeof (int), qfile_compare_tran_id);
	  lent->last_ta_idx = num_elements;
	}

#if !defined (NDEBUG)
      for (i_idx = 0, num_active_users = 0; i_idx < lent->last_ta_idx; i_idx++)
	{
	  if (lent->tran_index_array[i_idx] > 0)
	    {
	      num_active_users++;
	    }
	}

      assert (lent->last_ta_idx == num_active_users);
#endif

      (void) gettimeofday (&lent->time_last_used, NULL);
      lent->ref_count++;

#endif /* SERVER_MODE */
    }
  while (0);

  /* return with the one from the cache */
  if (lent != NULL)
    {
      goto end;
    }

#if defined(SERVER_MODE)
  /* check the number of list cache entries */
  if (qfile_List_cache.n_entries >= prm_get_integer_value (PRM_ID_LIST_MAX_QUERY_CACHE_ENTRIES)
      || qfile_List_cache.n_pages >= prm_get_integer_value (PRM_ID_LIST_MAX_QUERY_CACHE_PAGES))
    {
      if (qfile_list_cache_cleanup (thread_p) != NO_ERROR)
	{
	  goto end;
	}
    }
#endif

  /* make new QFILE_LIST_CACHE_ENTRY */

  /* get new entry from the QFILE_LIST_CACHE_ENTRY_POOL */
  alloc_size = qfile_get_list_cache_entry_size_for_allocate (params->size);
  lent = qfile_allocate_list_cache_entry (alloc_size);
  if (lent == NULL)
    {
      goto end;
    }

  lent->list_ht_no = list_ht_no;
#if defined(SERVER_MODE)
  lent->uncommitted_marker = true;
  lent->tran_isolation = tran_isolation;
  lent->last_ta_idx = 0;
  lent->tran_index_array =
    (int *) memset (qfile_get_list_cache_entry_tran_index_array (lent), 0, MAX_NTRANS * sizeof (int));
#endif /* SERVER_MODE */
  lent->param_values.size = params->size;
  lent->param_values.vals = qfile_get_list_cache_entry_param_values (lent);

  /*
   * Copy parameter values. (DB_VALUE containers)
   * Changing private heap to the list-cache shared heap is
   * needed because cloned db values last beyond request processing time
   * boundary.
   */
  old_pri_heap_id = db_change_private_heap (thread_p, shmem_heap_id_unlimited (SHMEM_ID_LIST_CACHE));
  for (i = 0; i < lent->param_values.size; i++)
    {
      /* (void) pr_clear_value(&(lent->param_values.vals[i])); */
      if (pr_clone_value (&params->vals[i], &lent->param_values.vals[i]) != NO_ERROR)
	{
	  /* no memory: a NULL would hand the result to other values */
	  lent->param_values.size = i;
	  break;
	}
    }
  (void) db_change_private_heap (thread_p, old_pri_heap_id);
  if (lent->param_values.size != params->size)
    {
      (void) qfile_free_list_cache_entry (thread_p, lent, NULL);
      lent = NULL;
      goto end;
    }

  /* copy the QFILE_LIST_ID */
  if (qfile_copy_list_id (&lent->list_id, list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
    {
      /* not qfile_delete_list_cache_entry (): it is not in the cache and not counted yet */
      (void) qfile_free_list_cache_entry (thread_p, lent, NULL);
      lent = NULL;
      goto end;
    }
  lent->list_id.tfile_vfid = NULL;
  lent->query_string = xasl->sql_info.sql_hash_text;
  (void) gettimeofday (&lent->time_created, NULL);
  (void) gettimeofday (&lent->time_last_used, NULL);
  lent->ref_count = 0;
  lent->deletion_marker = false;
  lent->invalidate = false;
  lent->xcache_entry = xasl;

  /* record my transaction id into the entry */
#if defined(SERVER_MODE)
  if (lent->last_ta_idx < (size_t) MAX_NTRANS)
    {
      num_elements = (int) lent->last_ta_idx;
      (void) lsearch (&tran_index, lent->tran_index_array, &num_elements, sizeof (int), qfile_compare_tran_id);
      lent->last_ta_idx = num_elements;
    }

#if !defined (NDEBUG)
  for (i_idx = 0, num_active_users = 0; i_idx < lent->last_ta_idx; i_idx++)
    {
      if (lent->tran_index_array[i_idx] > 0)
	{
	  num_active_users++;
	}
    }

  assert (lent->last_ta_idx == num_active_users);
#endif

#endif /* SERVER_MODE */

  /* insert (or update) the entry into the hash table */
  if (mht_put_new (ht, &lent->param_values, lent) == NULL)
    {
      char *s;

      s = ((lent->param_values.size > 0) ? pr_valstring (&lent->param_values.vals[0]) : NULL);
      er_log_debug (ARG_FILE_LINE, "ls_update_list_cache_ent: mht_rem failed for param_values { %d %s ...}\n",
		    lent->param_values.size, s ? s : "(null)");
      if (s)
	{
	  db_private_free (thread_p, s);
	}
      qfile_delete_list_cache_entry (thread_p, lent);
      lent = NULL;
      goto end;
    }

  /* update counter */
  qfile_List_cache.n_entries++;
  qfile_List_cache.n_pages += lent->list_id.page_cnt;

end:
  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  return lent;
}

/*
 * qfile_end_use_of_list_cache_entry () - End use of list cache entry
 *   return:
 *   lent(in/out)   :
 *   marker(in) :
 */
int
qfile_end_use_of_list_cache_entry (THREAD_ENTRY * thread_p, QFILE_LIST_CACHE_ENTRY * lent, bool marker)
{
#if defined(SERVER_MODE)
  int tran_index;
  int *p, *r;
#if defined(WINDOWS)
  unsigned int num_elements;
#else
  size_t num_elements;
#endif
#endif /* SERVER_MODE */
#if defined (SERVER_MODE) && !defined (NDEBUG)
  size_t i_idx, num_active_users;
#endif

  if (QFILE_IS_LIST_CACHE_DISABLED)
    {
      return ER_FAILED;
    }
  if (lent == NULL || qfile_List_cache.n_hts == 0)
    {
      return ER_FAILED;
    }

  if (csect_enter (thread_p, CSECT_QPROC_LIST_CACHE, INF_WAIT) != NO_ERROR)
    {
      return ER_FAILED;
    }

#if defined(SERVER_MODE)
  /* remove my transaction id from the entry and do compaction */
  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  r = &lent->tran_index_array[lent->last_ta_idx];
  do
    {
      /* find my tran_id */
      num_elements = (int) lent->last_ta_idx;
      p = (int *) lfind (&tran_index, lent->tran_index_array, &num_elements, sizeof (int), qfile_compare_tran_id);
      lent->last_ta_idx = num_elements;
      if (p)
	{
	  *p = 0;
	  /* do compaction */
	  if (p + 1 < r)
	    {
	      (void) memcpy (p, p + 1, sizeof (int) * (r - p - 1));
	    }
	  lent->last_ta_idx--;
	  r--;
	}
    }
  while (p && p < r);

  if (lent->last_ta_idx == 0)
    {
      lent->uncommitted_marker = false;
    }

#if !defined (NDEBUG)
  for (i_idx = 0, num_active_users = 0; i_idx < lent->last_ta_idx; i_idx++)
    {
      if (lent->tran_index_array[i_idx] > 0)
	{
	  num_active_users++;
	}
    }

  assert (lent->last_ta_idx == num_active_users);
#endif

#endif /* SERVER_MODE */

  /* if this entry will be deleted */
#if defined(SERVER_MODE)
  if (lent->last_ta_idx == 0)
#endif
    {
      /* to check if it's the last transaction using the lent */
      if (marker || lent->deletion_marker)
	{
	  qfile_delete_list_cache_entry (thread_p, lent);
	}
    }
#if defined(SERVER_MODE)
  else
    {
      /* to avoid resetting the deletion_marker
       * that has already been set by other transaction */
      if (lent->deletion_marker == false)
	{
	  lent->deletion_marker = marker;
	}
    }
#endif

  csect_exit (thread_p, CSECT_QPROC_LIST_CACHE);

  return NO_ERROR;
}

static int
qfile_get_list_cache_entry_size_for_allocate (int nparam)
{
#if defined(SERVER_MODE)
  return sizeof (QFILE_LIST_CACHE_ENTRY)	/* space for structure */
    + sizeof (int) * MAX_NTRANS	/* space for tran_index_array */
    + sizeof (DB_VALUE) * nparam;	/* space for param_values.vals */
#else /* SERVER_MODE */
  return sizeof (QFILE_LIST_CACHE_ENTRY)	/* space for structure */
    + sizeof (DB_VALUE) * nparam;	/* space for param_values.vals */
#endif /* SERVER_MODE */
}

#if defined(SERVER_MODE)
static int *
qfile_get_list_cache_entry_tran_index_array (QFILE_LIST_CACHE_ENTRY * ent)
{
  return (int *) ((char *) ent + sizeof (QFILE_LIST_CACHE_ENTRY));
}
#endif /* SERVER_MODE */

static DB_VALUE *
qfile_get_list_cache_entry_param_values (QFILE_LIST_CACHE_ENTRY * ent)
{
#if defined(SERVER_MODE)
  return (DB_VALUE *) ((char *) ent + sizeof (QFILE_LIST_CACHE_ENTRY) + sizeof (TRANID) * MAX_NTRANS);
#else /* SERVER_MODE */
  return (DB_VALUE *) ((char *) ent + sizeof (QFILE_LIST_CACHE_ENTRY));
#endif /* SERVER_MODE */
}

/*
 * qfile_add_tuple_get_pos_in_list () - The given tuple is added to the end of
 *    the list file. The position in the list file is returned.
 *  return:
 *  list_id(in):
 *  tuple(in):
 *  tuple_pos(out):
 */
int
qfile_add_tuple_get_pos_in_list (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, QFILE_TUPLE tuple,
				 QFILE_TUPLE_POSITION * tuple_pos)
{
  PAGE_PTR cur_page_p, new_page_p, prev_page_p;
  int tuple_length;
  char *page_p, *tuple_p;
  int offset, tuple_page_size;

  if (list_id_p == NULL)
    {
      return ER_FAILED;
    }

  QFILE_CHECK_LIST_FILE_IS_CLOSED (list_id_p);

  cur_page_p = list_id_p->last_pgptr;
  tuple_length = QFILE_GET_TUPLE_LENGTH (tuple);

  if (qfile_allocate_new_page_if_need (thread_p, list_id_p, &cur_page_p, tuple_length, false) != NO_ERROR)
    {
      return ER_FAILED;
    }

  page_p = (char *) cur_page_p + list_id_p->last_offset;
  tuple_page_size = MIN (tuple_length, qfile_Max_tuple_page_size);
  memcpy (page_p, tuple, tuple_page_size);

#if !defined(NDEBUG)
  qfile_type_list_note_tuple (&list_id_p->type_list, tuple, list_id_p->type_list.hdr_size);
#endif

  /* get the information for our QFILE_TUPLE_POSITION */
  if (tuple_pos)
    {
      tuple_pos->offset = list_id_p->last_offset;
      tuple_pos->tpl = page_p;
      tuple_pos->tplno = list_id_p->tuple_cnt;
      tuple_pos->vpid = list_id_p->last_vpid;
    }

  qfile_add_tuple_to_list_id (list_id_p, page_p, tuple_length, tuple_page_size);

  prev_page_p = cur_page_p;
  for (offset = tuple_page_size, tuple_p = (char *) tuple + offset; offset < tuple_length;
       offset += tuple_page_size, tuple_p += tuple_page_size)
    {
      new_page_p =
	qfile_allocate_new_ovf_page (thread_p, list_id_p, cur_page_p, prev_page_p, tuple_length, offset,
				     &tuple_page_size);
      if (new_page_p == NULL)
	{
	  if (prev_page_p != cur_page_p)
	    {
	      qfile_set_dirty_page (thread_p, prev_page_p, FREE, list_id_p->tfile_vfid);
	    }
	  return ER_FAILED;
	}

      memcpy ((char *) new_page_p + QFILE_PAGE_HEADER_SIZE, tuple_p, tuple_page_size);

      prev_page_p = new_page_p;
    }

  if (prev_page_p != cur_page_p)
    {
      QFILE_PUT_OVERFLOW_VPID_NULL (prev_page_p);
      qfile_set_dirty_page (thread_p, prev_page_p, FREE, list_id_p->tfile_vfid);
    }

  qfile_set_dirty_page (thread_p, cur_page_p, DONT_FREE, list_id_p->tfile_vfid);

  return NO_ERROR;
}

/*
 * qfile_has_next_page() - returns whether the page has the next page or not.
 *   If false, that means the page is the last page of the list file.
 *  return: true/false
 *  page_p(in):
 */
bool
qfile_has_next_page (PAGE_PTR page_p)
{
  return (QFILE_GET_NEXT_PAGE_ID (page_p) != NULL_PAGEID && QFILE_GET_NEXT_PAGE_ID (page_p) != NULL_PAGEID_IN_PROGRESS);
}

/*
 * qfile_set_tuple_column_value() - Set column value for a fixed size column
 *				    of a tuple inside a list file (in-place)
 *  return: error code
 *  list_id_p(in): list file id
 *  curr_page_p(in): use this only with curr_pgptr of your open scanner!
 *  vpid_p(in): real VPID
 *  tuple_p(in): pointer to the tuple inside the page
 *  col_num(in): column number
 *  value_p(in): new column value
 *  domain_p(in): column domain
 *
 *  Note: Caller is responsible to ensure that the size of the column data
 *        is fixed!
 */
int
qfile_set_tuple_column_value (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id_p, PAGE_PTR curr_page_p, VPID * vpid_p,
			      QFILE_TUPLE tuple_p, int col_num, DB_VALUE * value_p, TP_DOMAIN * domain_p)
{
  PAGE_PTR page_p;
  QFILE_TUPLE_RECORD tuple_rec = QFILE_TUPLE_RECORD_INITIALIZER;
  const PR_TYPE *pr_type;
  int error = NO_ERROR;

  pr_type = domain_p->type;
  if (pr_type == NULL)
    {
      return ER_FAILED;
    }

  /* get a pointer to the page */
  if (curr_page_p != NULL)
    {
      page_p = curr_page_p;
    }
  else
    {
      page_p = qmgr_get_old_page (thread_p, vpid_p, list_id_p->tfile_vfid);
    }
  if (page_p == NULL)
    {
      return ER_FAILED;
    }

  /* locate and update tuple value inside the page or in overflow pages */
  if (QFILE_GET_OVERFLOW_PAGE_ID (page_p) == NULL_PAGEID)
    {
      /* tuple is inside the page: in-place rewrite through the slot */
      qfile_slot_set_tuple_ptr_and_layout (&tuple_rec, tuple_p, 0, &list_id_p->type_list);
      if (qfile_slot_overwrite_value (&tuple_rec, col_num, domain_p, value_p) != NO_ERROR)
	{
	  error = ER_FAILED;
	  goto cleanup;
	}
      qfile_set_dirty_page (thread_p, page_p, DONT_FREE, list_id_p->tfile_vfid);
    }
  else
    {
      /* tuple is in overflow pages */
      if (curr_page_p)
	{
	  /* tuple_p is not a tuple pointer inside the current page, it is a copy made by qfile_scan_list_next(), so
	   * avoid fetching it twice, and make sure it doesn't get freed at cleanup stage of this function. For
	   * reference see how qfile_retrieve_tuple() handles overflow pages. */
	  qfile_slot_set_tuple_ptr_and_layout (&tuple_rec, tuple_p, QFILE_GET_TUPLE_LENGTH (tuple_p),
					       &list_id_p->type_list);
	}
      else
	{
	  qfile_slot_set_layout (&tuple_rec, &list_id_p->type_list);
	  if (qfile_get_tuple (thread_p, page_p, tuple_p, &tuple_rec, list_id_p) != NO_ERROR)
	    {
	      error = ER_FAILED;
	      goto cleanup;
	    }
	}

      /* in-place rewrite of the column in the private copy */
      if (qfile_slot_overwrite_value (&tuple_rec, col_num, domain_p, value_p) != NO_ERROR)
	{
	  error = ER_FAILED;
	  goto cleanup;
	}

      /* flush the tuple back into overflow pages */
      if (qfile_overwrite_tuple (thread_p, page_p, tuple_p, &tuple_rec, list_id_p) != NO_ERROR)
	{
	  error = ER_FAILED;
	  goto cleanup;
	}
      qfile_set_dirty_page (thread_p, page_p, DONT_FREE, list_id_p->tfile_vfid);
    }

cleanup:
  /* free the tuple record if used */
  if (tuple_rec.tpl != NULL && tuple_rec.tpl != tuple_p)
    {
      db_private_free_and_init (NULL, tuple_rec.tpl);
    }
  /* free the page */
  if (page_p != curr_page_p)
    {
      qmgr_free_old_page_and_init (thread_p, page_p, list_id_p->tfile_vfid);
    }

  return error;
}

/*
 * qfile_overwrite_tuple () - Overwrite a tuple inside a list file with a tuple
 *                            record of the same size
 *  return: error code
 *  first_page_p(in): pointer to the first page where the tuple is located
 *  tuple(in): pointer to the tuple to be overwritten
 *  tuple_record_p(in): tuple record to overwrite with
 *  list_id_p(in): list file id
 *
 *  Note: The caller should use responsibly this function!
 */
int
qfile_overwrite_tuple (THREAD_ENTRY * thread_p, PAGE_PTR first_page_p, QFILE_TUPLE tuple,
		       QFILE_TUPLE_RECORD * tuple_record_p, QFILE_LIST_ID * list_id_p)
{
  VPID ovfl_vpid;
  char *tuple_p;
  int offset;
  int tuple_length, tuple_page_size;
  int max_tuple_page_size;
  PAGE_PTR page_p;

  page_p = first_page_p;
  tuple_length = QFILE_GET_TUPLE_LENGTH (tuple);

  /* sanity check */
  if (tuple_length != tuple_record_p->size)
    {
      assert (false);
      return ER_FAILED;
    }

  tuple_p = (char *) tuple_record_p->tpl;

  if (QFILE_GET_OVERFLOW_PAGE_ID (page_p) == NULL_PAGEID)
    {
      /* tuple is inside the page */
      memcpy (tuple, tuple_p, tuple_length);
      return NO_ERROR;
    }
  else
    {
      /* tuple has overflow pages */
      offset = 0;
      max_tuple_page_size = qfile_Max_tuple_page_size;

      do
	{
	  QFILE_GET_OVERFLOW_VPID (&ovfl_vpid, page_p);
	  tuple_page_size = MIN (tuple_length - offset, max_tuple_page_size);

	  memcpy ((char *) page_p + QFILE_PAGE_HEADER_SIZE, tuple_p, tuple_page_size);

	  tuple_p += tuple_page_size;
	  offset += tuple_page_size;

	  if (page_p != first_page_p)
	    {
	      qfile_set_dirty_page (thread_p, page_p, FREE, list_id_p->tfile_vfid);
	    }

	  if (ovfl_vpid.pageid != NULL_PAGEID)
	    {
	      page_p = qmgr_get_old_page (thread_p, &ovfl_vpid, list_id_p->tfile_vfid);
	      if (page_p == NULL)
		{
		  return ER_FAILED;
		}
	    }
	}
      while (ovfl_vpid.pageid != NULL_PAGEID);
    }

  return NO_ERROR;
}

/*
 * qfile_compare_with_interpolation_domain () -
 *  return: compare result
 *  c(in): layout of the key column (decides how the bodies are decoded)
 *  d0(in), l0(in): first key value body and its stored length
 *  d1(in), l1(in): second key value body and its stored length
 *  subkey(in):
 *
 *  NOTE: median analytic function sort string in different domain
 *
 *  The analytic setup gives the key its type before the sort (qexec_plan_interpolation_sort_key), so the workers
 *  of a parallel sort, which share the key, only read it - a type over a session variable read too.
 */
static int
qfile_compare_with_interpolation_domain (const QFILE_COL_LAYOUT * c, const char *d0, int l0, const char *d1, int l1,
					 SUBKEY_INFO * subkey, SORTKEY_INFO * key_info)
{
  int order = 0;
  DB_VALUE val0, val1;
  const TP_DOMAIN *cast_domain = subkey->cmp_dom;
  TP_DOMAIN_STATUS status = DOMAIN_COMPATIBLE;
  int error = NO_ERROR;

  assert (d0 != NULL && d1 != NULL && subkey != NULL && key_info != NULL);
  /* col_dom is a string type (see qexec_initialize_analytic_state): the bodies decode without a scratch copy */
  assert (!qfile_col_body_needs_copy (c, subkey->col_dom));
  assert (cast_domain != NULL);

  db_make_null (&val0);
  db_make_null (&val1);

  /* cast to proper domain with the converter planned with it, then compare */
  error = qfile_col_read_body (c, d0, l0, subkey->col_dom, &val0, false);
  if (error != NO_ERROR)
    {
      goto end;
    }

  error = qfile_col_read_body (c, d1, l1, subkey->col_dom, &val1, false);
  if (error != NO_ERROR)
    {
      goto end;
    }

  status = tp_value_cast_with_converter (&val0, &val0, cast_domain, false, TP_DOMAIN_TYPE (subkey->col_dom),
					 subkey->cmp_conv);
  if (status != DOMAIN_COMPATIBLE)
    {
      error = (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY) ? ER_OUT_OF_VIRTUAL_MEMORY
	: ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN;
      goto end;
    }

  status = tp_value_cast_with_converter (&val1, &val1, cast_domain, false, TP_DOMAIN_TYPE (subkey->col_dom),
					 subkey->cmp_conv);
  if (status != DOMAIN_COMPATIBLE)
    {
      error = (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY) ? ER_OUT_OF_VIRTUAL_MEMORY
	: ER_ARG_CAN_NOT_BE_CASTED_TO_DESIRED_DOMAIN;
      goto end;
    }

  /* compare */
  order = cast_domain->type->cmpval (&val0, &val1, 0, 1, NULL, cast_domain->collation_id);

end:

  pr_clear_value (&val0);
  pr_clear_value (&val1);

  /* record error */
  if (error != NO_ERROR)
    {
      key_info->error = error;
    }

  return order;
}

void
qfile_update_qlist_count (THREAD_ENTRY * thread_p, const QFILE_LIST_ID * list_p, int inc)
{
#if defined (SERVER_MODE)
  if (list_p == NULL || list_p->type_list.type_cnt == 0)
    {
      return;
    }

  THREAD_ENTRY *main_thread_p = thread_get_main_thread (thread_p);
  main_thread_p->m_qlist_count.fetch_add (inc);

  if (prm_get_bool_value (PRM_ID_LOG_QUERY_LISTS))
    {
      er_print_callstack (ARG_FILE_LINE, "[thread %d with tran index %d] update qlist_count by %d to %d\n",
			  main_thread_p->index, main_thread_p->tran_index, inc, main_thread_p->m_qlist_count.load ());
    }
#endif // SERVER_MODE
}

int
qfile_get_list_cache_number_of_entries (int ht_no)
{
  assert_release (ht_no >= 0);

  return (qfile_List_cache.list_hts[ht_no]->nentries);
}

bool
qfile_has_no_cache_entries ()
{
  return (qfile_List_cache.n_entries == 0);
}

/*
 * qfile_collect_list_sector_info () - Collect data page sectors from list_id and all dependent list files.
 *   membuf exists only in the first list_id (not in dependent_list_id).
 *   Disk sectors are collected via file_get_all_data_sectors for each dependent list_id.
 *
 * return          : error code
 * thread_p (in)   : thread entry
 * list_id (in)    : list file identifier (may have dependent_list_id chain)
 * sector_info (out) : output sector info (caller must free with qfile_free_list_sector_info)
 */
int
qfile_collect_list_sector_info (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id, QFILE_LIST_SECTOR_INFO * sector_info)
{
  QFILE_LIST_ID *current;
  FILE_FTAB_COLLECTOR collector = FILE_FTAB_COLLECTOR_INITIALIZER;
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (list_id != NULL);
  assert (sector_info != NULL);

  /* reset sector_info */
  qfile_free_list_sector_info (thread_p, sector_info);

  /* membuf exists only in the first list_id;
   * a cached list file (query result cache) has no tfile_vfid handle, so no membuf. */
  if (list_id->tfile_vfid != NULL && list_id->tfile_vfid->membuf != NULL && list_id->tfile_vfid->membuf_last >= 0)
    {
      assert (list_id->tfile_vfid->membuf_npages > 0);
      sector_info->membuf_tfile = list_id->tfile_vfid;
    }

  for (current = list_id; current != NULL; current = current->dependent_list_id)
    {
      /* a cached list file has no tfile_vfid handle;
       * enumerate sectors from the preserved temp_vfid (retired by file_temp_retire_preserved on eviction). */
      VFID *temp_vfid = (current->tfile_vfid != NULL) ? &current->tfile_vfid->temp_vfid : &current->temp_vfid;

      if (VFID_ISNULL (temp_vfid))
	{
	  continue;
	}

      error = file_get_all_data_sectors (thread_p, temp_vfid, &collector);
      if (error != NO_ERROR)
	{
	  goto error_exit;
	}

      if (collector.nsects > 0)
	{
	  int old_cnt = sector_info->sector_cnt;
	  int new_cnt = old_cnt + collector.nsects;

	  FILE_PARTIAL_SECTOR *merged_sectors =
	    (FILE_PARTIAL_SECTOR *) db_private_realloc (thread_p, sector_info->sectors,
							new_cnt * sizeof (FILE_PARTIAL_SECTOR));
	  if (merged_sectors == NULL)
	    {
	      goto error_exit;
	    }
	  sector_info->sectors = merged_sectors;

	  void **merged_tfiles =
	    (void **) db_private_realloc (thread_p, sector_info->tfiles, new_cnt * sizeof (void *));
	  if (merged_tfiles == NULL)
	    {
	      goto error_exit;
	    }
	  sector_info->tfiles = merged_tfiles;

	  memcpy (sector_info->sectors + old_cnt, collector.partsect_ftab,
		  collector.nsects * sizeof (FILE_PARTIAL_SECTOR));

	  for (int i = 0; i < collector.nsects; i++)
	    {
	      sector_info->tfiles[old_cnt + i] = (void *) current->tfile_vfid;
	    }

	  sector_info->sector_cnt = new_cnt;
	}

      if (collector.partsect_ftab != NULL)
	{
	  db_private_free_and_init (thread_p, collector.partsect_ftab);
	}
    }

  return NO_ERROR;

error_exit:
  if (collector.partsect_ftab != NULL)
    {
      db_private_free_and_init (thread_p, collector.partsect_ftab);
    }

  qfile_free_list_sector_info (thread_p, sector_info);

  assert_release_error (er_errid () != NO_ERROR);
  return er_errid ();
}

/*
 * qfile_free_list_sector_info () - Free sector info allocated by qfile_collect_list_sector_info.
 *
 * thread_p (in)     : thread entry
 * sector_info (in)  : sector info to free
 */
void
qfile_free_list_sector_info (THREAD_ENTRY * thread_p, QFILE_LIST_SECTOR_INFO * sector_info)
{
  assert (thread_p != NULL);
  assert (sector_info != NULL);

  if (sector_info->sectors != NULL)
    {
      db_private_free_and_init (thread_p, sector_info->sectors);
    }

  if (sector_info->tfiles != NULL)
    {
      db_private_free_and_init (thread_p, sector_info->tfiles);
    }

  sector_info->membuf_tfile = NULL;
  sector_info->sector_cnt = 0;
}

/*
 * qfile_open_list_sector_scan () - Begin a sector-based parallel page scan: collect data
 *   page sectors from list_id and reset the per-pass atomic cursors.
 *
 *   return: error code
 *   thread_p (in)  : thread entry
 *   list_id (in)   : source list_id whose data pages drive this pass
 *   sector_scan (out): sector scan distribution state (caller must release
 *                    via qfile_close_list_sector_scan)
 */
int
qfile_open_list_sector_scan (THREAD_ENTRY * thread_p, QFILE_LIST_ID * list_id,
			     QFILE_LIST_SECTOR_SCAN_INFO * sector_scan)
{
  int error = NO_ERROR;

  assert (thread_p != NULL);
  assert (list_id != NULL);
  assert (sector_scan != NULL);

  error = qfile_collect_list_sector_info (thread_p, list_id, &sector_scan->sector_info);
  if (error != NO_ERROR)
    {
      assert_release_error (er_errid () != NO_ERROR);
      return er_errid ();
    }

  sector_scan->membuf_claimed.store (false, std::memory_order_relaxed);
  sector_scan->next_sector_index.store (0, std::memory_order_relaxed);

  return NO_ERROR;
}

/*
 * qfile_close_list_sector_scan () - Release a sector scan opened by qfile_open_list_sector_scan.
 *
 * thread_p (in)  : thread entry
 * sector_scan (in) : sector scan distribution state to release
 */
void
qfile_close_list_sector_scan (THREAD_ENTRY * thread_p, QFILE_LIST_SECTOR_SCAN_INFO * sector_scan)
{
  assert (thread_p != NULL);
  assert (sector_scan != NULL);

  qfile_free_list_sector_info (thread_p, &sector_scan->sector_info);
}
