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
 * serial.c - Serial number handling routine
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>
#include <errno.h>
#include <atomic>

#include "serial.h"
#include "storage_common.h"
#include "heap_file.h"
#include "log_append.hpp"
#include "log_impl.h"
#include "log_recovery.h"
#include "numeric_opfunc.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "record_descriptor.hpp"
#include "server_interface.h"
#include "xserver_interface.h"
#include "slotted_page.h"
#include "dbtype.h"
#include "fault_injection.h"
#include "xasl_cache.h"
#include "thread_lockfree_hash_map.hpp"
#include "writeset.hpp"
#include "writeset_trace.hpp"
#if defined (SERVER_MODE)
#include "server_support.h"
#endif /* SERVER_MODE */

#include <vector>

#include "memory_private_allocator.hpp"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined (SERVER_MODE)
/* the hash map locks entries in SERVER_MODE only, so the mutex calls here must not run either */
#define pthread_mutex_init(a, b)
#define pthread_mutex_destroy(a)
#define pthread_mutex_lock(a)   0
#define pthread_mutex_trylock(a)   0
#define pthread_mutex_unlock(a)
#endif /* !SERVER_MODE */

/* attribute of _db_serial class */
#define SERIAL_ATTR_LIST \
  MAP_LIST_ITEM (UNIQUE_NAME) \
  MAP_LIST_ITEM (NAME) \
  MAP_LIST_ITEM (OWNER) \
  MAP_LIST_ITEM (CURRENT_VAL) \
  MAP_LIST_ITEM (INCREMENT_VAL) \
  MAP_LIST_ITEM (MAX_VAL) \
  MAP_LIST_ITEM (MIN_VAL) \
  MAP_LIST_ITEM (CYCLIC) \
  MAP_LIST_ITEM (STARTED) \
  MAP_LIST_ITEM (CLASS_NAME) \
  MAP_LIST_ITEM (ATTR_NAME) \
  MAP_LIST_ITEM (CACHED_NUM)

typedef enum
{
#define MAP_LIST_ITEM(item)     SERIAL_ATTR_##item##_INDEX,
  SERIAL_ATTR_LIST
#undef MAP_LIST_ITEM
  SERIAL_ATTR_MAX_INDEX
} SR_ATTRIBUTES;


#define NCACHE_OBJECTS 100

#define NOT_FOUND -1

/* Every state change happens under the entry mutex, and only the thread that sets GONE erases the entry: a GONE entry
 * stays linked until then, so erasing by key never removes a reinstalled one. SLOW never returns to FAST, since a
 * draw may still hold a count taken before the close. */
typedef enum
{
  SERIAL_ENTRY_INIT,		/* being filled by its installer, which holds the mutex */
  SERIAL_ENTRY_FAST,		/* values come from the atomic count */
  SERIAL_ENTRY_SLOW,		/* values come from cur_val under the mutex */
  SERIAL_ENTRY_GONE		/* decached, failed to install, or dropped for a block it could not reserve */
} SERIAL_ENTRY_STATE;

/* fast_drawn after a close; each draw still in flight adds one and leaves it negative */
#define SERIAL_FAST_CLOSED DB_BIGINT_MIN

typedef struct serial_entry SERIAL_CACHE_ENTRY;
struct serial_entry
{
  OID oid;			/* serial object identifier (lock-free hash key) */

  /* latch-free stuff */
  SERIAL_CACHE_ENTRY *stack;	/* used in freelist */
  SERIAL_CACHE_ENTRY *next;	/* used in hash table */
  pthread_mutex_t mutex;	/* guards the state, the refill and the SLOW value advance */
  UINT64 del_id;		/* delete transaction ID (for lock free) */

  /* serial object values */
  DB_VALUE cur_val;
  DB_VALUE inc_val;
  DB_VALUE max_val;
  DB_VALUE min_val;
  DB_VALUE cyclic;
  DB_VALUE started;
  int cached_num;

  /* last cached value */
  DB_VALUE last_cached_val;

  // *INDENT-OFF*
  std::atomic<SERIAL_ENTRY_STATE> state;
  DB_BIGINT fast_base;		/* the k-th value drawn is fast_base + k * fast_inc */
  DB_BIGINT fast_inc;
  std::atomic<DB_BIGINT> fast_drawn;	/* values drawn, counting draws past fast_reserved */
  std::atomic<DB_BIGINT> fast_reserved;	/* values the reserved block covers */

  serial_entry ();
  ~serial_entry ();
  // *INDENT-ON*
};

/* _db_serial class OID; loaded once at boot, read-only afterwards. */
static OID db_serial_class_oid = OID_INITIALIZER;

/* Lock-free hash keyed by serial OID. find () pins an entry by the lock-free transaction, not by its mutex, so a FAST
 * entry hands out values with no lock at all. The pin lasts until the entry is released, across the mutex wait and a
 * refill's write, and a thread holding it must not use the hash again. */
/* Buckets are fixed at init (this map never rehashes), so size for the expected
 * distinct-cached-serial population to keep chains short (~64KB at load factor <= 1). */
#define SERIAL_CACHE_HASH_SIZE 8192

// *INDENT-OFF*
using serial_cache_hashmap_type = cubthread::lockfree_hashmap<OID, serial_entry>;
// *INDENT-ON*

static serial_cache_hashmap_type serial_Cache_hashmap;
static bool serial_Cache_initialized = false;

/* lock-free entry descriptor callbacks */
static void *serial_cache_entry_alloc (void);
static int serial_cache_entry_free (void *entry);
static int serial_cache_entry_init (void *entry);
static int serial_cache_entry_uninit (void *entry);
static int serial_cache_entry_key_copy (void *src, void *dest);
static int serial_cache_entry_key_compare (void *key1, void *key2);
static unsigned int serial_cache_entry_key_hash (void *key, int htsize);

static LF_ENTRY_DESCRIPTOR serial_Cache_entry_descriptor = {
  offsetof (SERIAL_CACHE_ENTRY, stack),
  offsetof (SERIAL_CACHE_ENTRY, next),
  offsetof (SERIAL_CACHE_ENTRY, del_id),
  offsetof (SERIAL_CACHE_ENTRY, oid),
  0,				/* the entry mutex is not managed by the hash */
  LF_EM_NOT_USING_MUTEX,
  LF_ENTRY_DESCRIPTOR_MAX_ALLOC,
  serial_cache_entry_alloc,
  serial_cache_entry_free,
  serial_cache_entry_init,
  serial_cache_entry_uninit,
  serial_cache_entry_key_copy,
  serial_cache_entry_key_compare,
  serial_cache_entry_key_hash,
  NULL				/* duplicates not accepted */
};

#if defined (SERVER_MODE)
BTID serial_Cached_btid = BTID_INITIALIZER;
#endif /* SERVER_MODE */

/* _db_serial attribute layout; loaded from the catalog once at boot, or by upgradedb after its scripts
 * (serial_initialize_cache_pool), and read-only afterwards, so value-generation paths read it without any lock. */
ATTR_ID serial_Attrs_id[SERIAL_ATTR_MAX_INDEX];
int serial_Num_attrs = -1;

static int xserial_get_current_value_internal (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * serial_oidp);
static bool serial_cache_current_value (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * oid_p);
static SCAN_CODE serial_read_current_value (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * serial_oidp);
static void serial_set_fetch_error (const OID * serial_oidp);
static int xserial_get_next_value_internal (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * serial_oidp,
					    int num_alloc, SERIAL_CACHE_ENTRY * claimed_entry);
static int serial_get_next_cached_value (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, int num_alloc,
					 bool * stale);
static bool serial_entry_current_value (SERIAL_CACHE_ENTRY * entry, DB_VALUE * result_num);
static int serial_entry_next_value (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, DB_VALUE * result_num,
				    int num_alloc, bool * retry);
static bool serial_fast_in_block (SERIAL_CACHE_ENTRY * entry, DB_BIGINT drawn, int num_alloc);
static int serial_fast_draw_locked (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, int num_alloc,
				    DB_BIGINT * drawn, bool * row_moved);
static int serial_fast_refill (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, int num_alloc, bool taken,
			       bool * row_moved);
static DB_BIGINT serial_fast_value (SERIAL_CACHE_ENTRY * entry, DB_BIGINT count);
static DB_BIGINT serial_fast_last_issued (SERIAL_CACHE_ENTRY * entry, DB_BIGINT drawn);
static void serial_fast_close (SERIAL_CACHE_ENTRY * entry);
static bool serial_fast_count (DB_BIGINT base, DB_BIGINT inc, DB_BIGINT value, DB_BIGINT * count);
static void serial_bigint_to_value (DB_BIGINT v, DB_VALUE * result);
static bool serial_row_has_entry_definition (SERIAL_CACHE_ENTRY * entry, HEAP_CACHE_ATTRINFO * attr_info);
static int serial_store_cur_val_of_serial (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, DB_VALUE * store_val,
					   int num_alloc, bool log_supplemental, DB_VALUE * prior_val,
					   bool * row_moved);
static int serial_update_cur_val_of_serial (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry,
					    DB_VALUE * new_last_val, int num_alloc, bool * row_moved);
static int serial_flush_cur_val_of_serial (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry);
static void serial_flush_entry_best_effort (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry);
static int serial_row_target (const HEAP_GET_CONTEXT * context, PAGE_PTR * pgptr, PGSLOTID * slotid);
static int serial_update_serial_object (THREAD_ENTRY * thread_p, PAGE_PTR pgptr, PGSLOTID slotid, RECDES * recdesc,
					HEAP_CACHE_ATTRINFO * attr_info, const OID * serial_class_oidp,
					const OID * serial_oidp, DB_VALUE * key_val, DB_VALUE * prior_val);
static int serial_get_nth_value_internal (DB_VALUE * inc_val, DB_VALUE * cur_val, DB_VALUE * min_val,
					  DB_VALUE * max_val, DB_VALUE * cyclic, DB_BIGINT nth, DB_VALUE * result_val,
					  bool clamp_block);
static int serial_get_nth_value (DB_VALUE * inc_val, DB_VALUE * cur_val, DB_VALUE * min_val, DB_VALUE * max_val,
				 DB_VALUE * cyclic, int nth, DB_VALUE * result_val);
static int serial_reserve_block_end (DB_VALUE * inc_val, DB_VALUE * cur_val, DB_VALUE * min_val, DB_VALUE * max_val,
				     DB_VALUE * cyclic, DB_BIGINT nth, DB_VALUE * result_val);
static void serial_set_cache_entry (SERIAL_CACHE_ENTRY * entry, DB_VALUE * inc_val, DB_VALUE * cur_val,
				    DB_VALUE * min_val, DB_VALUE * max_val, DB_VALUE * started, DB_VALUE * cyclic,
				    DB_VALUE * last_val, int cached_num);
static void serial_fast_open (SERIAL_CACHE_ENTRY * entry);
static bool serial_value_to_bigint (DB_VALUE * val, DB_BIGINT * out);
static int serial_cache_claim_entry (THREAD_ENTRY * thread_p, const OID * oidp, SERIAL_CACHE_ENTRY ** claimed);
static bool serial_entry_lock (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry);
static void serial_cache_release_entry (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, bool drop);
static void serial_decache_internal (THREAD_ENTRY * thread_p, const OID * oidp, bool write_back);
static void serial_clear_value (SERIAL_CACHE_ENTRY * entry);
static int serial_load_attribute_info_of_db_serial (THREAD_ENTRY * thread_p);
// *INDENT-OFF*
static int serial_get_attrid (THREAD_ENTRY * thread_p, int attr_index, ATTR_ID &attrid);
static int serial_read_latched_row (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, const OID * serial_oidp,
				    RECDES * recdesc, HEAP_CACHE_ATTRINFO * attr_info);
// *INDENT-ON*

/*
 * xserial_get_current_value () -
 *   return: NO_ERROR, or ER_code
 *   result_num(out)    :
 *   oid_p(in)    :
 *   cached_num(in)    :
 */
int
xserial_get_current_value (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * oid_p, int cached_num)
{
  int ret = NO_ERROR;

  assert (oid_p != NULL);
  assert (result_num != NULL);

  if (cached_num <= 1)
    {
      /* not used serial cache */
      ret = xserial_get_current_value_internal (thread_p, result_num, oid_p);
    }
  else
    {
      /* used serial cache */
      if (!serial_cache_current_value (thread_p, result_num, oid_p))
	{
	  /* a GONE entry reads the row, as an erased one does */
	  ret = xserial_get_current_value_internal (thread_p, result_num, oid_p);
	}
    }

  return ret;
}

/*
 * xserial_get_current_value_by_oid () - the current value of the serial of a _db_serial row, or NULL when the row
 *   no longer exists
 *   return: NO_ERROR, or ER_code
 *   result_num(out)    :
 *   oid_p(in)    : OID of a _db_serial row its scan read without a lock
 */
int
xserial_get_current_value_by_oid (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * oid_p)
{
  SCAN_CODE scan;
  int error;

  /* the serial varies per row, so whether it has a cache is not known: look in the cache first */
  if (serial_cache_current_value (thread_p, result_num, oid_p))
    {
      return NO_ERROR;
    }

  scan = serial_read_current_value (thread_p, result_num, oid_p);
  if (scan == S_DOESNT_EXIST)
    {
      er_clear ();
      db_make_null (result_num);
      return NO_ERROR;
    }
  if (scan != S_SUCCESS)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  return NO_ERROR;
}

/*
 * serial_cache_current_value () - the current value of a serial from its serial cache entry
 *   return: false when the serial has no entry, or a GONE one; its _db_serial row holds the current value then
 *   result_num(out)    :
 *   oid_p(in)    : OID of the _db_serial row
 */
static bool
serial_cache_current_value (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * oid_p)
{
  OID key = *oid_p;
  SERIAL_CACHE_ENTRY *entry;
  bool cached = false;

  entry = serial_Cache_hashmap.find (thread_p, key);
  if (entry != NULL)
    {
      cached = serial_entry_current_value (entry, result_num);
      serial_Cache_hashmap.unlock (thread_p, entry);
    }

  return cached;
}

/*
 * xserial_get_cached_num () - read a serial's cache block size (cached_num) from its _db_serial row.
 *   return: NO_ERROR, or ER_code
 *   cached_num(out)  : the serial's cached_num (0 when the serial has no cached_num column)
 *   serial_oidp(in)  : OID of the _db_serial row
 *
 * The AUTO_INCREMENT insert path caches this on the attribute representation so it can pass the
 * serial's real cached_num to xserial_get_next_value without a per-row catalog lookup.
 */
int
xserial_get_cached_num (THREAD_ENTRY * thread_p, int *cached_num, const OID * serial_oidp)
{
  int ret = NO_ERROR;
  HEAP_SCANCACHE scan_cache;
  SCAN_CODE scan;
  RECDES recdesc = RECDES_INITIALIZER;
  HEAP_CACHE_ATTRINFO attr_info, *attr_info_p = NULL;
  ATTR_ID attrid;
  DB_VALUE *val;
  OID serial_class_oid;

  *cached_num = 0;

  oid_get_serial_oid (&serial_class_oid);
  heap_scancache_quick_start_with_class_oid (thread_p, &scan_cache, &serial_class_oid);

  /* get record into record desc; consumed only through the attribute layer (CBRD-26847) */
  scan =
    heap_get_visible_version (thread_p, serial_oidp, &serial_class_oid, &recdesc, &scan_cache, PEEK, NULL_CHN,
			      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  if (scan != S_SUCCESS)
    {
      if (er_errid () == ER_PB_BAD_PAGEID)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, serial_oidp->volid, serial_oidp->pageid,
		  serial_oidp->slotid);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_FETCH_SERIAL, 0);
	}
      goto exit_on_error;
    }

  /* retrieve the cached_num attribute */
  if (serial_get_attrid (thread_p, SERIAL_ATTR_CACHED_NUM_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  if (attrid != NOT_FOUND)
    {
      ret = heap_attrinfo_start (thread_p, &serial_class_oid, 1, &attrid, &attr_info);
      if (ret != NO_ERROR)
	{
	  goto exit_on_error;
	}
      attr_info_p = &attr_info;

      ret = heap_attrinfo_read_dbvalues (thread_p, serial_oidp, &recdesc, attr_info_p);
      if (ret != NO_ERROR)
	{
	  goto exit_on_error;
	}

      val = heap_attrinfo_access (attrid, attr_info_p);
      *cached_num = db_get_int (val);

      heap_attrinfo_end (thread_p, attr_info_p);
      attr_info_p = NULL;
    }

  heap_scancache_end (thread_p, &scan_cache);

  return NO_ERROR;

exit_on_error:

  if (attr_info_p != NULL)
    {
      heap_attrinfo_end (thread_p, attr_info_p);
    }

  heap_scancache_end (thread_p, &scan_cache);

  ret = (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
  return ret;
}

/*
 * xserial_get_current_value_internal () -
 *   return: NO_ERROR, or ER_code
 *   result_num(out)    :
 *   serial_oidp(in)    :
 */
static int
xserial_get_current_value_internal (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * serial_oidp)
{
  SCAN_CODE scan;
  int error;

  scan = serial_read_current_value (thread_p, result_num, serial_oidp);
  if (scan == S_DOESNT_EXIST)
    {
      serial_set_fetch_error (serial_oidp);
    }
  if (scan != S_SUCCESS)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  return NO_ERROR;
}

/*
 * serial_read_current_value () - read the current value from a _db_serial row
 *   return: S_SUCCESS, S_DOESNT_EXIST when the row does not exist (the serial fetch error is not set for it), or
 *           S_ERROR
 *   result_num(out)    :
 *   serial_oidp(in)    :
 */
static SCAN_CODE
serial_read_current_value (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * serial_oidp)
{
  int ret = NO_ERROR;
  HEAP_SCANCACHE scan_cache;
  SCAN_CODE scan;
  RECDES recdesc = RECDES_INITIALIZER;
  HEAP_CACHE_ATTRINFO attr_info, *attr_info_p = NULL;
  ATTR_ID attrid;
  DB_VALUE *cur_val;
  OID serial_class_oid;

  oid_get_serial_oid (&serial_class_oid);
  heap_scancache_quick_start_with_class_oid (thread_p, &scan_cache, &serial_class_oid);

  /* get record into record desc; consumed only through the attribute layer (CBRD-26847) */
  scan =
    heap_get_visible_version (thread_p, serial_oidp, &serial_class_oid, &recdesc, &scan_cache, PEEK, NULL_CHN,
			      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  if (scan == S_DOESNT_EXIST)
    {
      heap_scancache_end (thread_p, &scan_cache);
      return S_DOESNT_EXIST;
    }
  if (scan != S_SUCCESS)
    {
      serial_set_fetch_error (serial_oidp);
      goto exit_on_error;
    }

  /* retrieve attribute */
  if (serial_get_attrid (thread_p, SERIAL_ATTR_CURRENT_VAL_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  ret = heap_attrinfo_start (thread_p, oid_Serial_class_oid, 1, &attrid, &attr_info);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  attr_info_p = &attr_info;

  ret = heap_attrinfo_read_dbvalues (thread_p, serial_oidp, &recdesc, attr_info_p);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  cur_val = heap_attrinfo_access (attrid, attr_info_p);

  pr_share_value (cur_val, result_num);

  heap_attrinfo_end (thread_p, attr_info_p);

  heap_scancache_end (thread_p, &scan_cache);

  return S_SUCCESS;

exit_on_error:

  if (attr_info_p != NULL)
    {
      heap_attrinfo_end (thread_p, attr_info_p);
    }

  heap_scancache_end (thread_p, &scan_cache);

  return S_ERROR;
}

/*
 * serial_set_fetch_error () - set the error for a _db_serial row that could not be read
 *   serial_oidp(in)    :
 */
static void
serial_set_fetch_error (const OID * serial_oidp)
{
  if (er_errid () == ER_PB_BAD_PAGEID)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, serial_oidp->volid, serial_oidp->pageid,
	      serial_oidp->slotid);
    }
  else
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_FETCH_SERIAL, 0);
    }
}

/*
 * xserial_get_next_value () -
 *   return: NO_ERROR, or ER_status
 *   result_num(out)     :
 *   oid_p(in)    :
 *   cached_num(in)    :
 *   num_alloc(in)    :
 *   is_auto_increment(in)    :
 *   force_set_last_insert_id(in):
 */
int
xserial_get_next_value (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * oid_p, int cached_num,
			int num_alloc, int is_auto_increment, bool force_set_last_insert_id)
{
  int ret = NO_ERROR;
  SERIAL_CACHE_ENTRY *entry;

  assert (oid_p != NULL);
  assert (result_num != NULL);

  CHECK_MODIFICATION_NO_RETURN (thread_p, ret);
  if (ret != NO_ERROR)
    {
      return ret;
    }

  if (num_alloc < 1)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_PARAMETER, 0);
      return ER_FAILED;
    }

  if (cached_num <= 1)
    {
      /* not used serial cache */
      ret = xserial_get_next_value_internal (thread_p, result_num, oid_p, num_alloc, NULL);
    }
  else
    {
      /* used serial cache */
      OID key = *oid_p;
      bool retry = true;

      while (retry)
	{
	  retry = false;
	  entry = serial_Cache_hashmap.find (thread_p, key);
	  if (entry != NULL)
	    {
	      /* a retry finds the GONE entry unlinked already (serial_cache_release_entry ()) */
	      ret = serial_entry_next_value (thread_p, entry, result_num, num_alloc, &retry);
	      continue;
	    }

	  /* Cache miss. No OID X_LOCK (so no blocking lock while a query page is fixed); one block reserved (so a
	   * first-access burst leaves no gap). */
	  ret = serial_cache_claim_entry (thread_p, oid_p, &entry);
	  if (ret == NO_ERROR && entry == NULL)
	    {
	      /* another session linked its entry first */
	      retry = true;
	    }
	  else if (entry != NULL)
	    {
	      ret = xserial_get_next_value_internal (thread_p, result_num, oid_p, num_alloc, entry);
	      /* still INIT when the install failed or the serial is no longer cached */
	      serial_cache_release_entry (thread_p, entry,
					  entry->state.load (std::memory_order_relaxed) == SERIAL_ENTRY_INIT);
	    }
	}
    }

  if (ret == NO_ERROR && is_auto_increment == GENERATE_AUTO_INCREMENT)
    {
      /* we update current insert id for this session here */
      /* Note that we ignore an error during updating current insert id. */
      (void) xsession_set_cur_insert_id (thread_p, result_num, force_set_last_insert_id);
    }

  return ret;
}

/*
 * serial_get_next_cached_value () -
 *   return: NO_ERROR, or ER_status
 *   entry(in/out)    :
 *   num_alloc(in)    :
 *   stale(out)       : set when the entry has to be dropped instead; nothing is drawn then
 */
static int
serial_get_next_cached_value (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, int num_alloc, bool * stale)
{
  DB_VALUE cmp_result;
  DB_VALUE next_val;
  int error, nturns;
  bool exhausted = false;

  assert (1 <= num_alloc);

  db_make_null (&next_val);

  /* check if cached numbers were already exhausted */
  if (num_alloc == 1)
    {
      error = numeric_db_value_compare (&entry->cur_val, &entry->last_cached_val, &cmp_result);
      if (error != NO_ERROR)
	{
	  return error;
	}
      if (db_get_int (&cmp_result) == 0)
	{
	  /* entry is cached to number of cached_num */
	  exhausted = true;
	}
    }
  else
    {
      bool ascending, wrapped;

      error =
	serial_get_nth_value (&entry->inc_val, &entry->cur_val, &entry->min_val, &entry->max_val, &entry->cyclic,
			      num_alloc, &next_val);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* serial_get_nth_value () has checked inc_val */
      ascending = numeric_db_value_is_positive (&entry->inc_val) > 0;

      /* a cyclic serial wraps to min_val (max_val), which is not past cur_val */
      error = numeric_db_value_compare (&next_val, &entry->cur_val, &cmp_result);
      if (error != NO_ERROR)
	{
	  return error;
	}
      wrapped = ascending ? (db_get_int (&cmp_result) <= 0) : (db_get_int (&cmp_result) >= 0);

      error = numeric_db_value_compare (&next_val, &entry->last_cached_val, &cmp_result);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* a draw that ends at the block end still fits in the block */
      if (wrapped || (ascending ? (db_get_int (&cmp_result) > 0) : (db_get_int (&cmp_result) < 0)))
	{
	  exhausted = true;
	}
    }

  /* consumed all cached value */
  if (exhausted == true)
    {
      DB_VALUE new_last_cached_val;

      db_make_null (&new_last_cached_val);

      nturns = CEIL_PTVDIV (num_alloc, entry->cached_num);

      error =
	serial_reserve_block_end (&entry->inc_val, &entry->last_cached_val, &entry->min_val, &entry->max_val,
				  &entry->cyclic, (DB_BIGINT) nturns * entry->cached_num, &new_last_cached_val);

      if (error != NO_ERROR)
	{
	  return error;
	}

      error = numeric_db_value_compare (&new_last_cached_val, &entry->last_cached_val, &cmp_result);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* A reservation clamped to the range boundary can reserve nothing new; leave the entry and
       * _db_serial alone then, because the value generation below raises the range overflow anyway
       * and a durable write per failing call buys nothing. */
      if (db_get_int (&cmp_result) != 0)
	{
	  bool row_moved = false;

	  error = serial_update_cur_val_of_serial (thread_p, entry, &new_last_cached_val, num_alloc, &row_moved);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  if (row_moved)
	    {
	      *stale = true;
	      return NO_ERROR;
	    }
	  pr_clone_value (&new_last_cached_val, &entry->last_cached_val);
	}
    }

  /* get next value */
  if (num_alloc == 1)
    {
      error =
	serial_get_nth_value (&entry->inc_val, &entry->cur_val, &entry->min_val, &entry->max_val, &entry->cyclic,
			      num_alloc, &next_val);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  pr_clone_value (&next_val, &entry->cur_val);

  return NO_ERROR;
}

/*
 * serial_entry_current_value () - the current value of a pinned cache entry
 *   return: false when the entry is GONE; read the row then
 *   entry(in): entry pinned by find ()
 */
static bool
serial_entry_current_value (SERIAL_CACHE_ENTRY * entry, DB_VALUE * result_num)
{
  SERIAL_ENTRY_STATE state = entry->state.load (std::memory_order_acquire);
  DB_BIGINT drawn = (state == SERIAL_ENTRY_FAST) ? entry->fast_drawn.load (std::memory_order_acquire) : -1;

  if (drawn >= 0)
    {
      serial_bigint_to_value (serial_fast_last_issued (entry, drawn), result_num);
      return true;
    }

  pthread_mutex_lock (&entry->mutex);
  state = entry->state.load (std::memory_order_relaxed);
  assert (state != SERIAL_ENTRY_INIT);
  if (state == SERIAL_ENTRY_FAST)
    {
      drawn = entry->fast_drawn.load (std::memory_order_relaxed);
      serial_bigint_to_value (serial_fast_last_issued (entry, drawn), result_num);
    }
  else if (state == SERIAL_ENTRY_SLOW)
    {
      pr_clone_value (&entry->cur_val, result_num);
    }
  pthread_mutex_unlock (&entry->mutex);

  return state != SERIAL_ENTRY_GONE;
}

/*
 * serial_entry_next_value () - hand out the next value of a pinned cache entry, and release it
 *   return: NO_ERROR, or ER_status
 *   entry(in/out)  : entry pinned by find (); unpinned here, and erased when dropped
 *   result_num(out): next value
 *   num_alloc(in)  : values to hand out; result_num gets the last
 *   retry(out)     : nothing was drawn; look the serial up again
 *
 * The entry is dropped like a decache when the row no longer holds its block end, and when the refill fails under a
 * draw already counted past the block end: that count cannot be taken back, so the next draw installs a fresh entry
 * from the row instead of skipping its value.
 */
static int
serial_entry_next_value (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, DB_VALUE * result_num, int num_alloc,
			 bool * retry)
{
  DB_BIGINT drawn = -1;
  bool row_moved = false, drop;
  int error;

  *retry = false;

  if (num_alloc == 1 && entry->state.load (std::memory_order_acquire) == SERIAL_ENTRY_FAST)
    {
      drawn = entry->fast_drawn.fetch_add (1, std::memory_order_relaxed);
      if (serial_fast_in_block (entry, drawn, 1))
	{
	  serial_bigint_to_value (serial_fast_value (entry, drawn + 1), result_num);
	  serial_Cache_hashmap.unlock (thread_p, entry);
	  return NO_ERROR;
	}
    }

  (void) serial_entry_lock (thread_p, entry);
  assert (entry->state.load (std::memory_order_relaxed) != SERIAL_ENTRY_INIT);

  error = serial_fast_draw_locked (thread_p, entry, num_alloc, &drawn, &row_moved);
  drop = error != NO_ERROR && drawn >= 0;
  if (error == NO_ERROR && !row_moved)
    {
      SERIAL_ENTRY_STATE state = entry->state.load (std::memory_order_relaxed);

      if (drawn >= 0)
	{
	  serial_bigint_to_value (serial_fast_value (entry, drawn + num_alloc), result_num);
	}
      else if (state == SERIAL_ENTRY_SLOW)
	{
	  error = serial_get_next_cached_value (thread_p, entry, num_alloc, &row_moved);
	  if (error == NO_ERROR && !row_moved)
	    {
	      pr_clone_value (&entry->cur_val, result_num);
	    }
	}
      else
	{
	  assert (state == SERIAL_ENTRY_GONE);
	  *retry = true;
	}
    }

  if (row_moved)
    {
      drop = true;
      *retry = true;
    }
  if (drop)
    {
      /* the write-back keeps clear of the caller's error, and writes only while the row holds the block end */
      er_stack_push ();
      serial_fast_close (entry);
      serial_flush_entry_best_effort (thread_p, entry);
      er_stack_pop ();
    }
  serial_cache_release_entry (thread_p, entry, drop);
  return error;
}

/*
 * serial_fast_in_block () - whether the num_alloc values drawn after the first drawn lie inside the reserved block
 */
static bool
serial_fast_in_block (SERIAL_CACHE_ENTRY * entry, DB_BIGINT drawn, int num_alloc)
{
  return drawn >= 0 && drawn <= entry->fast_reserved.load (std::memory_order_acquire) - num_alloc;
}

/*
 * serial_fast_draw_locked () - finish a draw of num_alloc values under the entry mutex
 *   return: NO_ERROR, or ER_status
 *   drawn(in/out) : the count a lock-free draw already took, or -1 to take one here; on return the count the draw
 *                   follows, or -1 when the entry is not FAST and the draw is left to its state
 *   row_moved(out): see serial_fast_refill ()
 *
 * A count is taken here only inside the block, so a draw the range cannot cover leaves fast_drawn where it was.
 */
static int
serial_fast_draw_locked (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, int num_alloc, DB_BIGINT * drawn,
			 bool * row_moved)
{
  bool taken = *drawn >= 0;
  DB_BIGINT cur = taken ? *drawn : entry->fast_drawn.load (std::memory_order_relaxed);
  int error;

  while (true)
    {
      /* before the state: a close counts a draw inside the block as issued */
      if (serial_fast_in_block (entry, cur, num_alloc))
	{
	  /* a failed exchange reloads cur */
	  if (taken || entry->fast_drawn.compare_exchange_weak (cur, cur + num_alloc, std::memory_order_relaxed))
	    {
	      *drawn = cur;
	      return NO_ERROR;
	    }
	  continue;
	}
      if (entry->state.load (std::memory_order_relaxed) != SERIAL_ENTRY_FAST)
	{
	  *drawn = -1;
	  return NO_ERROR;
	}
      /* as in the SLOW path, a draw past the range end from the last issued value fails without a refill */
      if (!taken)
	{
	  DB_VALUE last, next;

	  serial_bigint_to_value (serial_fast_last_issued (entry, cur), &last);
	  error = serial_get_nth_value (&entry->inc_val, &last, &entry->min_val, &entry->max_val, &entry->cyclic,
					num_alloc, &next);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}

      error = serial_fast_refill (thread_p, entry, num_alloc, taken, row_moved);
      if (error != NO_ERROR || *row_moved)
	{
	  return error;
	}
      if (!taken)
	{
	  cur = entry->fast_drawn.load (std::memory_order_relaxed);
	}
    }
}

/*
 * serial_fast_refill () - reserve the next block of a FAST entry, or move it to SLOW when the block cannot be counted
 *   return: NO_ERROR, or ER_status
 *   entry(in/out) : FAST entry; the caller holds its mutex
 *   taken(in)     : the draw's count is already in fast_drawn
 *   row_moved(out): set when the row no longer holds the entry's block end; nothing is reserved then
 */
static int
serial_fast_refill (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, int num_alloc, bool taken, bool * row_moved)
{
  DB_BIGINT nth = (DB_BIGINT) CEIL_PTVDIV (num_alloc, entry->cached_num) * entry->cached_num;
  /* counts taken past the block, by this draw or by lock-free draws waiting on the mutex: one write covers them all */
  DB_BIGINT short_of = entry->fast_drawn.load (std::memory_order_relaxed)
    - entry->fast_reserved.load (std::memory_order_relaxed) + (taken ? 0 : num_alloc);
  DB_VALUE new_last, cmp_result;
  DB_BIGINT last, reserved;
  int error;

  if (short_of > nth)
    {
      nth = CEIL_PTVDIV (short_of, entry->cached_num) * entry->cached_num;
    }

  error =
    serial_reserve_block_end (&entry->inc_val, &entry->last_cached_val, &entry->min_val, &entry->max_val,
			      &entry->cyclic, nth, &new_last);
  if (error != NO_ERROR)
    {
      return error;
    }
  error = numeric_db_value_compare (&new_last, &entry->last_cached_val, &cmp_result);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (db_get_int (&cmp_result) == 0 || !serial_value_to_bigint (&new_last, &last)
      || !serial_fast_count (entry->fast_base, entry->fast_inc, last, &reserved))
    {
      /* At the end of the range, or past what a count reaches: the SLOW path takes over and raises the overflow
       * itself, so failing draws stop moving the count. */
      serial_fast_close (entry);
      return NO_ERROR;
    }

  /* durable first: a failed write must not leave the entry believing in a block it never reserved */
  error = serial_update_cur_val_of_serial (thread_p, entry, &new_last, num_alloc, row_moved);
  if (error != NO_ERROR || *row_moved)
    {
      return error;
    }
  pr_clone_value (&new_last, &entry->last_cached_val);
  entry->fast_reserved.store (reserved, std::memory_order_release);
  return NO_ERROR;
}

/*
 * serial_fast_value () - the count-th value a FAST entry hands out
 */
static DB_BIGINT
serial_fast_value (SERIAL_CACHE_ENTRY * entry, DB_BIGINT count)
{
  return entry->fast_base + count * entry->fast_inc;
}

/*
 * serial_fast_last_issued () - the last value a FAST entry handed out, given fast_drawn as read
 */
static DB_BIGINT
serial_fast_last_issued (SERIAL_CACHE_ENTRY * entry, DB_BIGINT drawn)
{
  /* read once: a refill may grow it meanwhile. A draw counted past the block was not served. */
  DB_BIGINT reserved = entry->fast_reserved.load (std::memory_order_acquire);

  return serial_fast_value (entry, MIN (drawn, reserved));
}

/*
 * serial_fast_close () - move a FAST entry to SLOW, leaving its last issued value in cur_val
 *   return: void
 *   entry(in/out): the caller holds its mutex; an entry not FAST is left as it is
 *
 * Every draw ordered before the exchange is included in closed_at and every draw after it sees a negative count, so
 * closed_at bounds every value handed out.
 */
static void
serial_fast_close (SERIAL_CACHE_ENTRY * entry)
{
  DB_BIGINT closed_at;

  if (entry->state.load (std::memory_order_relaxed) != SERIAL_ENTRY_FAST)
    {
      return;
    }
  closed_at = entry->fast_drawn.exchange (SERIAL_FAST_CLOSED, std::memory_order_acq_rel);
  serial_bigint_to_value (serial_fast_last_issued (entry, closed_at), &entry->cur_val);
  entry->state.store (SERIAL_ENTRY_SLOW, std::memory_order_release);
}

/*
 * serial_fast_count () - the largest k for which base + k * inc does not pass value
 *   return: false when value is behind base, or too far ahead for value - base to fit a BIGINT
 */
static bool
serial_fast_count (DB_BIGINT base, DB_BIGINT inc, DB_BIGINT value, DB_BIGINT * count)
{
  assert (inc != 0);

  if (inc > 0 ? (value < base || (base <= 0 && value > base + DB_BIGINT_MAX))
      : (value > base || (base >= 0 && value < base - DB_BIGINT_MAX)))
    {
      return false;
    }
  *count = (value - base) / inc;
  return true;
}

/*
 * serial_bigint_to_value () - make a serial value (NUMERIC) from a BIGINT
 */
static void
serial_bigint_to_value (DB_BIGINT v, DB_VALUE * result)
{
  unsigned char num[DB_NUMERIC_BUF_SIZE];
  bool negative;

  numeric_coerce_bigint_to_num (v, num, &negative);
  db_make_numeric (result, num, DB_MAX_FIXED_NUMERIC_PRECISION, 0, DB_NUMERIC_BUF_SIZE, negative,
		   numeric_get_precision_digits ((uint8_t *) num), false);
}

/*
 * serial_row_has_entry_definition () - whether the row still has the increment, range and cycle the entry has
 */
static bool
serial_row_has_entry_definition (SERIAL_CACHE_ENTRY * entry, HEAP_CACHE_ATTRINFO * attr_info)
{
  const int attr_index[] = {
    SERIAL_ATTR_INCREMENT_VAL_INDEX, SERIAL_ATTR_MIN_VAL_INDEX, SERIAL_ATTR_MAX_VAL_INDEX, SERIAL_ATTR_CYCLIC_INDEX
  };
  DB_VALUE *entry_val[] = { &entry->inc_val, &entry->min_val, &entry->max_val, &entry->cyclic };
  DB_VALUE *row_val;
  int i;

  for (i = 0; i < (int) (sizeof (attr_index) / sizeof (attr_index[0])); i++)
    {
      row_val = heap_attrinfo_access (serial_Attrs_id[attr_index[i]], attr_info);
      if (row_val == NULL || !tp_value_equal (row_val, entry_val[i], 0))
	{
	  return false;
	}
    }
  return true;
}

/*
 * serial_store_cur_val_of_serial () - write store_val into the cur_val column of the entry's
 *                _db_serial row. Its two callers store opposite values, hence the parameter.
 *   return: NO_ERROR, or ER_status
 *   entry(in)            :
 *   store_val(in)        : the value to write into cur_val
 *   num_alloc(in)        : values this write hands out; ignored when log_supplemental is false
 *   log_supplemental(in) : append the supplemental (CDC) record. It is a
 *                          "SELECT SERIAL_NEXT_VALUE (name, num_alloc)" statement, so only a write
 *                          that hands values out may append it.
 *   prior_val(in)        : NULL, or the cur_val a write-back replaces (see serial_repl_prepare)
 *   row_moved(out)       : NULL, or set when the row no longer holds the entry's block end; nothing is
 *                          written then
 */
static int
serial_store_cur_val_of_serial (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, DB_VALUE * store_val,
				int num_alloc, bool log_supplemental, DB_VALUE * prior_val, bool * row_moved)
{
  int ret = NO_ERROR;
  HEAP_SCANCACHE scan_cache;
  HEAP_GET_CONTEXT context;
  SCAN_CODE scan;
  RECDES recdesc = RECDES_INITIALIZER;
  HEAP_CACHE_ATTRINFO attr_info, *attr_info_p = NULL;
  DB_VALUE *val;
  DB_VALUE key_val;
  ATTR_ID attrid;
  OID serial_class_oid;
  PAGE_PTR row_pgptr;
  PGSLOTID row_slotid;

  db_make_null (&key_val);

  CHECK_MODIFICATION_NO_RETURN (thread_p, ret);
  if (ret != NO_ERROR)
    {
      return ret;
    }

  oid_get_serial_oid (&serial_class_oid);

  /* before any page of the row is latched: a class representation cache miss fixes the root class page in order,
   * which can unfix the latched pages of the row and let the row move under the read record (CBRD-28272). A row
   * stored under an older representation still gets that one while latched; serial_read_latched_row () checks it. */
  ret = heap_attrinfo_start (thread_p, oid_Serial_class_oid, -1, NULL, &attr_info);
  if (ret != NO_ERROR)
    {
      return ret;
    }
  attr_info_p = &attr_info;

  heap_scancache_quick_start_modify_with_class_oid (thread_p, &scan_cache, &serial_class_oid);

  /* record body is consumed through the attribute layer; record type is copied separately (CBRD-26847).
   * The context keeps the forward page of a relocated row latched too, for the write to the row where it is
   * stored (CBRD-28272). _db_serial is not MVCC, so the last version is the visible one. */
  heap_init_get_context (thread_p, &context, &entry->oid, &serial_class_oid, &recdesc, &scan_cache, PEEK, NULL_CHN,
			 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  scan = heap_get_last_version (thread_p, &context);
  if (scan != S_SUCCESS)
    {
      if (er_errid () == ER_PB_BAD_PAGEID)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, entry->oid.volid, entry->oid.pageid,
		  entry->oid.slotid);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_FETCH_SERIAL, 0);
	}
      goto exit_on_error;
    }

  /* retrieve attribute */
  ret = serial_read_latched_row (thread_p, &context, &entry->oid, &recdesc, attr_info_p);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  if (serial_get_attrid (thread_p, SERIAL_ATTR_UNIQUE_NAME_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  val = heap_attrinfo_access (attrid, attr_info_p);
  pr_clone_value (val, &key_val);

  if (serial_get_attrid (thread_p, SERIAL_ATTR_CURRENT_VAL_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);

  if (row_moved != NULL)
    {
      /* any other writer since the entry's block end - a draw through the row, a restart - owns the row now. Under
       * this transaction's X lock a write-back also needs the definition the block was reserved under: the rollback of
       * a DDL that wrote another one reads a cur_val behind the value it wrote as a wrap (serial_rv_issued_end ()). */
      DB_VALUE cmp_result;
      ATTR_ID started_attrid;

      ret = numeric_db_value_compare (heap_attrinfo_access (attrid, attr_info_p), &entry->last_cached_val, &cmp_result);
      if (ret != NO_ERROR || serial_get_attrid (thread_p, SERIAL_ATTR_STARTED_INDEX, started_attrid) != NO_ERROR)
	{
	  goto exit_on_error;
	}
      assert (started_attrid != NOT_FOUND);
      if (db_get_int (&cmp_result) != 0 || db_get_int (heap_attrinfo_access (started_attrid, attr_info_p)) == 0
	  || (prior_val != NULL && lock_get_object_lock (&entry->oid, &serial_class_oid) == X_LOCK
	      && !serial_row_has_entry_definition (entry, attr_info_p)))
	{
	  *row_moved = true;
	  goto exit;
	}
    }

  ret = heap_attrinfo_set (&entry->oid, attrid, store_val, attr_info_p);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  ret = serial_row_target (&context, &row_pgptr, &row_slotid);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  ret =
    serial_update_serial_object (thread_p, row_pgptr, row_slotid, &recdesc, attr_info_p, oid_Serial_class_oid,
				 &entry->oid, &key_val, prior_val);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  if (log_supplemental && prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG) > 0 && thread_p->no_supplemental_log == false)
    {
      LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

      if (tdes)
	{
	  if (!tdes->has_supplemental_log)
	    {
	      log_append_supplemental_info (thread_p, LOG_SUPPLEMENT_TRAN_USER, strlen (tdes->client.get_db_user ()),
					    tdes->client.get_db_user ());

	      tdes->has_supplemental_log = true;
	    }
	}

      (void) log_append_supplemental_serial (thread_p, db_get_string (&key_val), num_alloc, NULL, &entry->oid);
    }

exit:
  pr_clear_value (&key_val);

  heap_attrinfo_end (thread_p, attr_info_p);

  heap_clean_get_context (thread_p, &context);
  heap_scancache_end (thread_p, &scan_cache);

  return NO_ERROR;

exit_on_error:

  pr_clear_value (&key_val);

  heap_attrinfo_end (thread_p, attr_info_p);

  heap_clean_get_context (thread_p, &context);
  heap_scancache_end (thread_p, &scan_cache);

  return (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
}

/*
 * serial_update_cur_val_of_serial () - reserve the next block durably: advance cur_val from the entry's
 *                last_cached_val to new_last_val, so one write covers the whole block.
 *   return: NO_ERROR, or ER_status
 *   entry(in)    :
 *   row_moved(out) : set when the row no longer holds the entry's block end; nothing is written then
 */
static int
serial_update_cur_val_of_serial (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, DB_VALUE * new_last_val,
				 int num_alloc, bool * row_moved)
{
  return serial_store_cur_val_of_serial (thread_p, entry, new_last_val, num_alloc, true, NULL, row_moved);
}

/*
 * serial_flush_cur_val_of_serial () - give the unissued tail of the reserved block back before the
 *                entry is dropped: lower cur_val to the entry's cur_val, the last value actually
 *                handed out. Without it a reset/rebase DDL, a DROP or a shutdown strands the values
 *                between that and the block end, and the next block starts past them. They are still
 *                lost in a crash, and when a DDL of this transaction has written another definition since the
 *                block was reserved.
 *   return: NO_ERROR, or ER_status
 *   entry(in)    :
 *
 * The write is deliberately not part of the transaction that triggered the drop: a rolled back
 * reset DDL must still leave the lowered cur_val behind, because the values it covers were already
 * issued. Value state is non-transactional; generation parameters are not.
 *
 * No supplemental (CDC) record is appended. That record reports the values a write hands out, and
 * this one hands out none - any n would push a consumer past the master, in the direction opposite
 * to the write.
 */
static int
serial_flush_cur_val_of_serial (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry)
{
  DB_VALUE cmp_result;
  bool row_moved = false;
  int error;

  if (DB_IS_NULL (&entry->cur_val) || DB_IS_NULL (&entry->last_cached_val))
    {
      /* nothing was issued from this entry yet */
      return NO_ERROR;
    }

  error = numeric_db_value_compare (&entry->cur_val, &entry->last_cached_val, &cmp_result);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (db_get_int (&cmp_result) == 0)
    {
      /* the block was consumed exactly; the durable value already matches */
      return NO_ERROR;
    }

  /* Only hand the tail back while the durable value is still the block end this entry reserved. A
   * reset/rebase DDL writes cur_val itself and owns it from then on; it decaches before it writes,
   * so the flush it triggers still runs here, while the block end is what is on disk. */
  return serial_store_cur_val_of_serial (thread_p, entry, &entry->cur_val, 0, false, &entry->last_cached_val,
					 &row_moved);
}

/*
 * serial_flush_entry_best_effort () - write the entry's issued value back, swallowing a failure.
 *   return: void
 *   entry(in/out): the caller holds its mutex and has closed it (serial_fast_close ()), so cur_val holds its issued
 *                  value
 *
 * Every caller drops the entry either way, deliberately: they run because the serial's definition
 * changed, the object is gone, or the entry cannot reserve its next block, so a kept entry would serve
 * values it should not, while a failed write-back only leaves the bounded gap that predates this change.
 * Clearing the error is the point - xserial_decache () runs inside the DDL that triggered it, and
 * an error left set here surfaces as that statement's failure, the way
 * xserial_get_cached_num ()'s fallback clears its own.
 */
static void
serial_flush_entry_best_effort (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry)
{
  assert (entry->state.load (std::memory_order_relaxed) == SERIAL_ENTRY_SLOW);

  if (serial_flush_cur_val_of_serial (thread_p, entry) != NO_ERROR)
    {
      er_log_debug (ARG_FILE_LINE,
		    "serial cache write-back failed for (%d|%d|%d); the unissued tail of its block is lost\n",
		    OID_AS_ARGS (&entry->oid));
      er_clear ();
    }
}

/*
 * xserial_get_next_value_internal () -
 *   return: NO_ERROR, or ER_status
 *   result_num(out)    :
 *   serial_oidp(in)    :
 */
static int
xserial_get_next_value_internal (THREAD_ENTRY * thread_p, DB_VALUE * result_num, const OID * serial_oidp,
				 int num_alloc, SERIAL_CACHE_ENTRY * claimed_entry)
{
  int ret = NO_ERROR;
  HEAP_SCANCACHE scan_cache;
  SCAN_CODE scan;
  RECDES recdesc = RECDES_INITIALIZER;
  HEAP_CACHE_ATTRINFO attr_info, *attr_info_p = NULL;
  HEAP_GET_CONTEXT context;
  PAGE_PTR row_pgptr;
  PGSLOTID row_slotid;
  DB_VALUE *val = NULL;
  DB_VALUE cur_val;
  DB_VALUE inc_val;
  DB_VALUE max_val;
  DB_VALUE min_val;
  DB_VALUE cyclic;
  DB_VALUE started;
  DB_VALUE next_val;
  DB_VALUE key_val;
  DB_VALUE last_val;
  int cached_num, nturns;
  SERIAL_CACHE_ENTRY *entry = NULL;
  ATTR_ID attrid;
  OID serial_class_oid;

  bool is_started;

  db_make_null (&key_val);

  oid_get_serial_oid (&serial_class_oid);

  /* before any page of the row is latched, as in serial_store_cur_val_of_serial () */
  ret = heap_attrinfo_start (thread_p, oid_Serial_class_oid, -1, NULL, &attr_info);
  if (ret != NO_ERROR)
    {
      return ret;
    }
  attr_info_p = &attr_info;

  heap_scancache_quick_start_modify_with_class_oid (thread_p, &scan_cache, &serial_class_oid);

  /* as in serial_store_cur_val_of_serial (): both pages of a relocated row stay latched up to the write */
  heap_init_get_context (thread_p, &context, serial_oidp, &serial_class_oid, &recdesc, &scan_cache, PEEK, NULL_CHN,
			 HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  scan = heap_get_last_version (thread_p, &context);
  if (scan != S_SUCCESS)
    {
      if (er_errid () == ER_PB_BAD_PAGEID)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, serial_oidp->volid, serial_oidp->pageid,
		  serial_oidp->slotid);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_FETCH_SERIAL, 0);
	}
      goto exit_on_error;
    }

  /* retrieve attribute */
  ret = serial_read_latched_row (thread_p, &context, serial_oidp, &recdesc, attr_info_p);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  if (serial_get_attrid (thread_p, SERIAL_ATTR_CACHED_NUM_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  if (attrid == NOT_FOUND)
    {
      cached_num = 0;
    }
  else
    {
      val = heap_attrinfo_access (attrid, attr_info_p);
      cached_num = db_get_int (val);
    }

  if (serial_get_attrid (thread_p, SERIAL_ATTR_UNIQUE_NAME_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  val = heap_attrinfo_access (attrid, attr_info_p);
  pr_clone_value (val, &key_val);

  if (serial_get_attrid (thread_p, SERIAL_ATTR_CURRENT_VAL_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  val = heap_attrinfo_access (attrid, attr_info_p);
  pr_share_value (val, &cur_val);

  if (serial_get_attrid (thread_p, SERIAL_ATTR_INCREMENT_VAL_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  val = heap_attrinfo_access (attrid, attr_info_p);
  pr_share_value (val, &inc_val);

  if (serial_get_attrid (thread_p, SERIAL_ATTR_MAX_VAL_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  val = heap_attrinfo_access (attrid, attr_info_p);
  pr_share_value (val, &max_val);

  if (serial_get_attrid (thread_p, SERIAL_ATTR_MIN_VAL_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  val = heap_attrinfo_access (attrid, attr_info_p);
  pr_share_value (val, &min_val);

  if (serial_get_attrid (thread_p, SERIAL_ATTR_CYCLIC_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  val = heap_attrinfo_access (attrid, attr_info_p);
  pr_share_value (val, &cyclic);

  if (serial_get_attrid (thread_p, SERIAL_ATTR_STARTED_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  val = heap_attrinfo_access (attrid, attr_info_p);
  pr_share_value (val, &started);

  db_make_null (&last_val);

  is_started = db_get_int (&started);

  if (db_get_int (&started) == 0)
    {
      /* This is the first time to generate the serial value. */
      db_make_int (&started, 1);
      if (serial_get_attrid (thread_p, SERIAL_ATTR_STARTED_INDEX, attrid) != NO_ERROR)
	{
	  goto exit_on_error;
	}
      assert (attrid != NOT_FOUND);
      ret = heap_attrinfo_set (serial_oidp, attrid, &started, attr_info_p);
      if (ret == NO_ERROR)
	{
	  pr_share_value (&cur_val, &next_val);
	  if (cached_num > 1)
	    {
	      assert (1 <= num_alloc);
	      nturns = CEIL_PTVDIV (num_alloc, cached_num);

	      ret =
		serial_reserve_block_end (&inc_val, &cur_val, &min_val, &max_val, &cyclic,
					  (DB_BIGINT) nturns * (cached_num - 1), &last_val);
	    }

	  num_alloc--;
	}
    }

  if (num_alloc > 0)
    {
      if (cached_num > 1)
	{
	  nturns = CEIL_PTVDIV (num_alloc, cached_num);

	  ret =
	    serial_reserve_block_end (&inc_val, &cur_val, &min_val, &max_val, &cyclic, (DB_BIGINT) nturns * cached_num,
				      &last_val);
	}

      if (ret == NO_ERROR)
	{
	  ret = serial_get_nth_value (&inc_val, &cur_val, &min_val, &max_val, &cyclic, num_alloc, &next_val);
	}
    }

  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  /* Now update record */
  if (serial_get_attrid (thread_p, SERIAL_ATTR_CURRENT_VAL_INDEX, attrid) != NO_ERROR)
    {
      goto exit_on_error;
    }
  assert (attrid != NOT_FOUND);
  if (cached_num > 1 && !DB_IS_NULL (&last_val))
    {
      ret = heap_attrinfo_set (serial_oidp, attrid, &last_val, attr_info_p);
    }
  else
    {
      ret = heap_attrinfo_set (serial_oidp, attrid, &next_val, attr_info_p);
    }
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  ret = serial_row_target (&context, &row_pgptr, &row_slotid);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  ret =
    serial_update_serial_object (thread_p, row_pgptr, row_slotid, &recdesc, attr_info_p, oid_Serial_class_oid,
				 serial_oidp, &key_val, NULL);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  if (prm_get_integer_value (PRM_ID_SUPPLEMENTAL_LOG) > 0 && thread_p->no_supplemental_log == false)
    {
      LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

      if (tdes)
	{
	  if (!tdes->has_supplemental_log)
	    {
	      log_append_supplemental_info (thread_p, LOG_SUPPLEMENT_TRAN_USER, strlen (tdes->client.get_db_user ()),
					    tdes->client.get_db_user ());

	      tdes->has_supplemental_log = true;
	    }
	}

      (void) log_append_supplemental_serial (thread_p, db_get_string (&key_val), is_started ? num_alloc : num_alloc + 1,
					     NULL, serial_oidp);
    }

  /* copy result value */
  pr_share_value (&next_val, result_num);

  pr_clear_value (&key_val);

  heap_attrinfo_end (thread_p, attr_info_p);

  heap_clean_get_context (thread_p, &context);
  heap_scancache_end (thread_p, &scan_cache);

  if (claimed_entry != NULL)
    {
      /* Left unfilled when the on-disk serial is no longer cached (e.g. ALTER SERIAL ... NOCACHE after the plan
       * compiled), and the caller then drops it. */
      if (cached_num > 1)
	{
	  pr_share_value (&next_val, &cur_val);
	  serial_set_cache_entry (claimed_entry, &inc_val, &cur_val, &min_val, &max_val, &started, &cyclic, &last_val,
				  cached_num);
	}
    }
  else if (cached_num > 1)
    {
      /* No pre-claimed entry (cached_num <= 1 plan whose on-disk cached_num was raised by
       * ALTER SERIAL ... CACHE). Install now; never overwrite an entry a concurrent thread won
       * -- that would reset a live cached counter and risk handing out duplicates. */
      if (serial_cache_claim_entry (thread_p, serial_oidp, &entry) != NO_ERROR)
	{
	  /* the value is drawn; only its cache entry is missing */
	  er_clear ();
	}
      else if (entry != NULL)
	{
	  pr_share_value (&next_val, &cur_val);
	  serial_set_cache_entry (entry, &inc_val, &cur_val, &min_val, &max_val, &started, &cyclic, &last_val,
				  cached_num);
	  serial_cache_release_entry (thread_p, entry, false);
	}
    }

  return NO_ERROR;

exit_on_error:

  pr_clear_value (&key_val);

  heap_attrinfo_end (thread_p, attr_info_p);

  heap_clean_get_context (thread_p, &context);
  heap_scancache_end (thread_p, &scan_cache);

  return (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
}

/*
 * serial_row_target () - the page and slot where a fetched _db_serial row is stored
 *   return: NO_ERROR, or ER_QPROC_CANNOT_UPDATE_SERIAL for a row stored in overflow pages
 *   context(in): context of a successful heap_get_last_version (), its pages still latched
 *   pgptr(out) : home page of a home row, forward page of a relocated row
 *   slotid(out):
 *
 * The in-place write must reach the slot that holds the row. For a relocated row the home slot holds only the
 * relocation link, and the row read through it is a copy of the REC_NEWHOME record in the forward page.
 */
static int
serial_row_target (const HEAP_GET_CONTEXT * context, PAGE_PTR * pgptr, PGSLOTID * slotid)
{
  switch (context->record_type)
    {
    case REC_HOME:
      *pgptr = context->home_page_watcher.pgptr;
      *slotid = context->oid_p->slotid;
      break;
    case REC_RELOCATION:
      *pgptr = context->fwd_page_watcher.pgptr;
      *slotid = context->forward_oid.slotid;
      break;
    default:
      /* a REC_BIGONE row is not written in place */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_UPDATE_SERIAL, 0);
      return ER_QPROC_CANNOT_UPDATE_SERIAL;
    }

  assert (*pgptr != NULL);
  return NO_ERROR;
}

/*
 * serial_log_takes_record () - whether the log takes a redo record of this transaction
 *   return: false without logging, or outside a system operation of a transaction that cannot log
 *           (log_append_redo_crumbs ())
 */
static bool
serial_log_takes_record (THREAD_ENTRY * thread_p)
{
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);

  return (!log_is_no_logging () && tdes != NULL
	  && (tdes->topops.last >= 0 || LOG_ISTRAN_LOGGABLE (tdes) || LOG_ISTRAN_ABORTED (tdes)));
}

/*
 * serial_log_partial_update () - log the update of a serial row as the byte ranges it changes, redo-only
 *   return: false if the update must be logged whole
 *   addr(in)       : page and slot of the row
 *   new_recdes(in) : the row that replaces it
 *
 * A write changes the CHN in the record header and current_val further on, so each run of changed bytes is one range.
 * The ranges are taken against the record in the slot, which is what restart recovery applies them to.
 */
static bool
serial_log_partial_update (THREAD_ENTRY * thread_p, const LOG_DATA_ADDR * addr, const RECDES * new_recdes)
{
  /* a range costs 4 to 7 bytes of header and padding, so runs closer than this are logged as one */
  const int merge_gap = 8;
  const int max_ranges = 8;
  const int max_range_size = 255;
  char buf[max_ranges * (OR_INT_SIZE + max_range_size + INT_ALIGNMENT) + MAX_ALIGNMENT];
  char *start = PTR_ALIGN (buf, MAX_ALIGNMENT);
  char *ptr = start;
  const char *o, *n = new_recdes->data;
  int length = new_recdes->length, nranges = 0;
  LOG_DATA_ADDR range_addr = *addr;
  RECDES old_recdes;

  /* the log takes no record here, so there are no ranges to log */
  if (!serial_log_takes_record (thread_p))
    {
      return false;
    }
  /* the size changes only at the first write of a row an earlier develop build wrote: log that rare write whole */
  if (spage_get_record (thread_p, addr->pgptr, addr->offset, &old_recdes, PEEK) != S_SUCCESS
      || old_recdes.type != new_recdes->type || old_recdes.length != length)
    {
      return false;
    }
  o = old_recdes.data;

  for (int i = 0; i < length;)
    {
      if (o[i] == n[i])
	{
	  i++;
	  continue;
	}
      int first = i, last = i;
      for (; i < length && i - last < merge_gap; i++)
	{
	  if (o[i] != n[i])
	    {
	      last = i;
	    }
	}
      if (last - first + 1 > max_range_size || ++nranges > max_ranges)
	{
	  return false;
	}
      ptr = log_rv_pack_redo_record_changes (ptr, first, last - first + 1, last - first + 1, new_recdes->data + first);
    }
  if (ptr == start || ptr - start >= length)
    {
      return false;
    }

#if !defined (NDEBUG)
  {
    /* restart recovery applies the ranges to the row on the page: they must rebuild the new row */
    char check_area[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
    RECDES check;
    check.data = PTR_ALIGN (check_area, MAX_ALIGNMENT);
    check.area_size = IO_MAX_PAGE_SIZE;
    check.length = old_recdes.length;
    check.type = old_recdes.type;
    memcpy (check.data, old_recdes.data, old_recdes.length);
    assert (log_rv_undoredo_record_partial_changes (thread_p, start, (int) (ptr - start), &check, false) == NO_ERROR);
    assert (check.length == length && memcmp (check.data, new_recdes->data, length) == 0);
  }
#endif

  LOG_RV_RECORD_SET_MODIFY_MODE (&range_addr, LOG_RV_RECORD_UPDATE_PARTIAL);
  log_append_redo_data (thread_p, RVHF_SERIAL_UPDATE_PARTIAL, &range_addr, (int) (ptr - start), start);
  return true;
}

/*
 * serial_update_serial_object () -
 *   return: NO_ERROR or error status
 *   pgptr(in)         : page that stores the row (serial_row_target ())
 *   slotid(in)        : slot that stores the row
 *   recdesc(in)       :
 *   attr_info(in)     :
 *   serial_class_oidp(in)   :
 *   serial_oidp(in)   :
 *   key_val(in)       :
 *   prior_val(in)     : NULL, or the cur_val a write-back replaces
 */
static int
serial_update_serial_object (THREAD_ENTRY * thread_p, PAGE_PTR pgptr, PGSLOTID slotid, RECDES * recdesc,
			     HEAP_CACHE_ATTRINFO * attr_info, const OID * serial_class_oidp, const OID * serial_oidp,
			     DB_VALUE * key_val, DB_VALUE * prior_val)
{
  // *INDENT-OFF*
  cubmem::stack_block<IO_MAX_PAGE_SIZE> copyarea;
  // *INDENT-ON*
  record_descriptor new_recdesc;
  SCAN_CODE scan;
  LOG_DATA_ADDR addr (NULL, pgptr, slotid);
  int ret;
  int sp_success;
  int tran_index;
  LOCK lock_mode = NULL_LOCK;
  bool own_sysop;
  bool flush_mark;
  bool flush_mark_started = false;
  bool replicates = log_does_allow_replication ();
  LOG_LSA page_lsa;

  assert_release (serial_class_oidp != NULL && !OID_ISNULL (serial_class_oidp));

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  lock_mode = lock_get_object_lock (serial_oidp, serial_class_oidp);

  /* A replicated write is its own flush-marked sysop, so it outlives a rollback and replicates at once. Under this
   * transaction's X lock (the serial created or altered and not committed yet) an issuing write belongs to the
   * transaction, but a write-back still hands the tail back for good. Without replication a write needs no sysop:
   * nothing undoes a redo-only record. */
  own_sysop = replicates && (lock_mode != X_LOCK || prior_val != NULL);
  if (own_sysop)
    {
      log_sysop_start (thread_p);
    }

  flush_mark = own_sysop && !LOG_CHECK_LOG_APPLIER (thread_p);
  if (flush_mark)
    {
      LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
      /* Leave an existing flush mark to its owner. */
      flush_mark_started = tdes != NULL && tdes->fl_mark_repl_recidx == -1;
      repl_start_flush_mark (thread_p);
    }

  new_recdesc.set_external_buffer (copyarea);

  /* the row is logged redo-only, so it must not write anything a rollback undoes, such as a new OOS chain */
  scan = heap_attrinfo_transform_to_disk_keep_form (thread_p, attr_info, recdesc, &new_recdesc);
  if (scan != S_SUCCESS)
    {
      assert (false);
      goto exit_on_error;
    }

  /* Log the changes; the type is the stored one, REC_HOME or the REC_NEWHOME of a relocated row */
  new_recdesc.set_type (recdesc->type);

  /* Check the space before logging, as heap_update_home () does. Nothing undoes a redo-only record, so one that is
   * logged for a row the page cannot hold stops restart recovery, which fails to apply it as spage_update fails here. */
  if (!spage_is_updatable (thread_p, addr.pgptr, slotid, (int) new_recdesc.get_size ()))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_UPDATE_SERIAL, 0);
      goto exit_on_error;
    }

  /* the applier reads the whole row from the RVHF_UPDATE a replication record points to */
  LSA_COPY (&page_lsa, pgbuf_get_lsa (addr.pgptr));
  if (replicates || !serial_log_partial_update (thread_p, &addr, &new_recdesc.get_recdes ()))
    {
      log_append_redo_recdes (thread_p, RVHF_UPDATE, &addr, &new_recdesc.get_recdes ());
    }

  /* The append drops the record when it runs out of memory. A later write that does not replicate logs ranges, which
   * restart recovery cannot apply to a row that changed without its record, so leave the row as it is. */
  if (serial_log_takes_record (thread_p) && LSA_EQ (&page_lsa, pgbuf_get_lsa (addr.pgptr)))
    {
      goto exit_on_error;
    }

  /* Now really update */
  sp_success = spage_update (thread_p, addr.pgptr, slotid, &new_recdesc.get_recdes ());
  if (sp_success != SP_SUCCESS)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_UPDATE_SERIAL, 0);
      goto exit_on_error;
    }

#if defined (SERVER_MODE)
  /* make replication log for the special type of update for serial */
  if (!LOG_CHECK_LOG_APPLIER (thread_p) && replicates)
    {
      const OR_INDEX *serial_index = NULL;
      for (int i = 0; i < attr_info->last_classrepr->n_indexes; i++)
	{
	  const OR_INDEX *index = &attr_info->last_classrepr->indexes[i];
	  if (BTID_IS_EQUAL (&index->btid, &serial_Cached_btid))
	    {
	      serial_index = index;
	      break;
	    }
	}

      if (prior_val == NULL)
	{
	  repl_log_insert_serial_issue (thread_p, serial_class_oidp, serial_oidp, key_val, serial_index);
	}
      else
	{
	  repl_log_insert_serial_write_back (thread_p, serial_oidp, key_val, serial_index, prior_val);
	}

      /* a write that is its own replication unit (flush-marked sysop) publishes its key at its SYSOP_END */
      if (flush_mark)
	{
	  /* A serial update changes db_serial through the heap directly, so it never passes the index-loop
	   * writeset collection. Collect the db_serial key here as this system operation's WRITE. If the
	   * cached index is unavailable or the key cannot be collected, fall back to commit-order replication.
	   * Failing here would not undo the change: the heap update above is redo-only, so aborting this system
	   * operation would keep it on the master while dropping its replication record. */
	  {
	    LOG_TDES *serial_tdes = LOG_FIND_TDES (tran_index);

	    if (serial_tdes != NULL && !serial_tdes->wset_fallback)
	      {
		if (BTID_IS_NULL (&serial_Cached_btid))
		  {
		    wset_switch_to_commit_order (serial_tdes, WSET_FALLBACK_KEY_UNAVAILABLE);
		  }
		else if (wset_add_write_key (serial_tdes, serial_class_oidp, &serial_Cached_btid.vfid, key_val)
			 != NO_ERROR)
		  {
		    er_clear ();
		    wset_switch_to_commit_order (serial_tdes, WSET_FALLBACK_KEY_UNAVAILABLE);
		  }
		else
		  {
		    WSET_TRACE (1, "SERIAL master collect trid=%d class_oid=%d|%d|%d index_vfid=%d|%d "
				"fallback=%d\n", serial_tdes->trid, serial_class_oidp->volid,
				serial_class_oidp->pageid, serial_class_oidp->slotid, serial_Cached_btid.vfid.volid,
				serial_Cached_btid.vfid.fileid, (int) serial_tdes->wset_fallback);
		  }
	      }
	  }
	}
    }
#endif /* SERVER_MODE */

  if (flush_mark_started)
    {
      repl_end_flush_mark (thread_p, false);
    }

  if (own_sysop)
    {
      log_sysop_commit (thread_p);
    }

  return NO_ERROR;

exit_on_error:

  if (flush_mark_started)
    {
      repl_end_flush_mark (thread_p, true);
    }

  if (own_sysop)
    {
      log_sysop_abort (thread_p);
    }

  ASSERT_ERROR_AND_SET (ret);
  return ret;
}

/*
 * serial_get_nth_value () - get Nth next_value, for handing the value out
 *   return: NO_ERROR, or ER_status
 *   inc_val(in)        :
 *   cur_val(in)        :
 *   min_val(in)        :
 *   max_val(in)        :
 *   cyclic(in)         :
 *   nth(in)            :
 *   result_val(out)    :
 *
 * A value past max_val (min_val for a negative increment) on a non-cyclic serial is out of
 * range, so this raises ER_QPROC_SERIAL_RANGE_OVERFLOW.
 */
static int
serial_get_nth_value (DB_VALUE * inc_val, DB_VALUE * cur_val, DB_VALUE * min_val, DB_VALUE * max_val, DB_VALUE * cyclic,
		      int nth, DB_VALUE * result_val)
{
  return serial_get_nth_value_internal (inc_val, cur_val, min_val, max_val, cyclic, nth, result_val, false);
}

/*
 * serial_reserve_block_end () - get Nth next_value, for reserving a cache block up to it
 *   return: NO_ERROR, or ER_status
 *   inc_val(in)        :
 *   cur_val(in)        :
 *   min_val(in)        :
 *   max_val(in)        :
 *   cyclic(in)         :
 *   nth(in)            : increments from cur_val to the block end; it can exceed INT_MAX
 *   result_val(out)    :
 *
 * A block end past max_val (min_val for a negative increment) on a non-cyclic serial is
 * clamped to that boundary, so the values up to it stay reservable instead of the whole
 * block failing. The value generation still raises the overflow for a value past it.
 */
static int
serial_reserve_block_end (DB_VALUE * inc_val, DB_VALUE * cur_val, DB_VALUE * min_val, DB_VALUE * max_val,
			  DB_VALUE * cyclic, DB_BIGINT nth, DB_VALUE * result_val)
{
  return serial_get_nth_value_internal (inc_val, cur_val, min_val, max_val, cyclic, nth, result_val, true);
}

/*
 * serial_get_nth_value_internal () - get Nth next_value
 *   return: NO_ERROR, or ER_status
 *   inc_val(in)        :
 *   cur_val(in)        :
 *   min_val(in)        :
 *   max_val(in)        :
 *   cyclic(in)         :
 *   nth(in)            :
 *   result_val(out)    :
 *   clamp_block(in)    : what to do when the Nth value leaves the range -- see the two
 *                        callers above, which is what a caller should use
 */
static int
serial_get_nth_value_internal (DB_VALUE * inc_val, DB_VALUE * cur_val, DB_VALUE * min_val, DB_VALUE * max_val,
			       DB_VALUE * cyclic, DB_BIGINT nth, DB_VALUE * result_val, bool clamp_block)
{
  DB_VALUE tmp_val, cmp_result, add_val;
  unsigned char num[DB_NUMERIC_BUF_SIZE];
  int inc_val_flag;
  int ret;

  inc_val_flag = numeric_db_value_is_positive (inc_val);
  if (inc_val_flag < 0)
    {
      return ER_FAILED;
    }

  /* Now calculate next value */
  if (nth > 1)
    {
      numeric_coerce_bigint_to_num (nth, num, NULL);
      db_make_numeric (&tmp_val, num, DB_MAX_FIXED_NUMERIC_PRECISION, 0, DB_NUMERIC_BUF_SIZE, false,
		       numeric_get_precision_digits ((uint8_t *) num), false);
      numeric_db_value_mul (inc_val, &tmp_val, &add_val);
    }
  else
    {
      pr_share_value (inc_val, &add_val);
    }

  /* inc_val_flag (1 or 0) */
  if (inc_val_flag > 0)
    {
      ret = numeric_db_value_sub (max_val, &add_val, &tmp_val);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
      ret = numeric_db_value_compare (cur_val, &tmp_val, &cmp_result);
      if (ret != NO_ERROR)
	{
	  return ret;
	}

      /* cur_val + inc_val * cached_num > max_val */
      if (db_get_int (&cmp_result) > 0)
	{
	  if (db_get_int (cyclic))
	    {
	      pr_share_value (min_val, result_val);
	    }
	  else if (clamp_block)
	    {
	      /* Reserving a cache block would overshoot max_val; clamp it to the boundary so
	       * values up through max_val stay usable instead of failing early. */
	      pr_share_value (max_val, result_val);
	    }
	  else
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_SERIAL_RANGE_OVERFLOW, 0);
	      return ER_QPROC_SERIAL_RANGE_OVERFLOW;
	    }
	}
      else
	{
	  (void) numeric_db_value_add (cur_val, &add_val, result_val);
	}
    }
  else
    {
      ret = numeric_db_value_sub (min_val, &add_val, &tmp_val);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
      ret = numeric_db_value_compare (cur_val, &tmp_val, &cmp_result);
      if (ret != NO_ERROR)
	{
	  return ret;
	}

      /* cur_val + inc_val * cached_num < min_val */
      if (db_get_int (&cmp_result) < 0)
	{
	  if (db_get_int (cyclic))
	    {
	      pr_share_value (max_val, result_val);
	    }
	  else if (clamp_block)
	    {
	      /* Reserving a cache block would undershoot min_val; clamp it to the boundary so
	       * values down through min_val stay usable instead of failing early. */
	      pr_share_value (min_val, result_val);
	    }
	  else
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_SERIAL_RANGE_OVERFLOW, 0);
	      return ER_QPROC_SERIAL_RANGE_OVERFLOW;
	    }
	}
      else
	{
	  (void) numeric_db_value_add (cur_val, &add_val, result_val);
	}
    }

  return NO_ERROR;
}

/*
 * serial_initialize_cache_pool () -
 *   return: NO_ERROR, or ER_status
 *   load_attr_info(in): load the _db_serial attribute layout now. Pass false when restarting from a backup,
 *                       which has no client workspace, and at the boot of upgradedb, which calls it again
 *                       after its scripts.
 */
int
serial_initialize_cache_pool (THREAD_ENTRY * thread_p, bool load_attr_info)
{
  unsigned int i;
  const int freelist_block_count = 2;
  const int freelist_block_size = NCACHE_OBJECTS / freelist_block_count;

  if (serial_Cache_initialized)
    {
      serial_finalize_cache_pool ();
    }

  if (!load_attr_info)
    {
      /* Without a client workspace the load swizzles the object-domain owner OID and divides by
       * the empty MOP table in ws_mop (SIGFPE). restoredb/restoreslave generate no serial values,
       * so the cache pool is not built either; a later normal boot initializes everything. */
      return NO_ERROR;
    }

  if (serial_Cache_hashmap.init (serial_Cache_Ts, THREAD_TS_SERIAL_CACHE, SERIAL_CACHE_HASH_SIZE,
				 freelist_block_size, freelist_block_count, serial_Cache_entry_descriptor) != NO_ERROR)
    {
      ASSERT_ERROR ();
      serial_finalize_cache_pool ();
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  serial_Cache_initialized = true;

  for (i = 0; i < sizeof (serial_Attrs_id) / sizeof (ATTR_ID); i++)
    {
      serial_Attrs_id[i] = -1;
    }

  /* Load the _db_serial attribute layout once, now that the catalog is available. */
  return serial_load_attribute_info_of_db_serial (thread_p);
}

/*
 * serial_flush_cache_pool () - write every cached serial's issued value back to _db_serial.
 *   return:
 *
 * Called during shutdown while the heap, log and buffer managers are still up, unlike
 * serial_finalize_cache_pool, which runs after the volumes are dismounted. Without it a clean
 * restart resumes past the end of each reserved block, and every standalone (csql -S) process
 * consumes a whole one. On a server a replicated write opens a system operation, so the caller's
 * transaction must allow one; see serial_flush_cache_pool_replicated.
 */
void
serial_flush_cache_pool (THREAD_ENTRY * thread_p)
{
  if (!serial_Cache_initialized)
    {
      return;
    }

  // *INDENT-OFF*
  serial_cache_hashmap_type::iterator it { thread_p, serial_Cache_hashmap };
  // *INDENT-ON*

  for (SERIAL_CACHE_ENTRY * entry = it.iterate (); entry != NULL; entry = it.iterate ())
    {
      pthread_mutex_lock (&entry->mutex);
      if (entry->state.load (std::memory_order_relaxed) != SERIAL_ENTRY_GONE)
	{
	  serial_fast_close (entry);
	  serial_flush_entry_best_effort (thread_p, entry);
	}
      pthread_mutex_unlock (&entry->mutex);
    }
}

#if defined (SERVER_MODE)
/*
 * serial_flush_cache_pool_replicated () - serial_flush_cache_pool on a transaction of its own, so that
 *                each write-back carries a replication record and the standby lowers cur_val with us.
 *   return:
 *
 * The system transactions cannot replicate, so a write-back on one would reach this node only. A
 * regular transaction takes the flush-marked system operation in serial_update_serial_object, the
 * path a NEXT_VALUE advance takes; the applier applies it at the operation's end.
 */
void
serial_flush_cache_pool_replicated (THREAD_ENTRY * thread_p)
{
  int save_tran_index;
  int tran_index;

  if (!serial_Cache_initialized || serial_Cache_hashmap.get_element_count () == 0)
    {
      /* nothing to write back; do not take a transaction slot for it */
      return;
    }

  save_tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);

  tran_index = logtb_assign_tran_index (thread_p, NULL_TRANID, TRAN_ACTIVE, NULL, NULL, TRAN_LOCK_INFINITE_WAIT,
					TRAN_READ_COMMITTED);
  if (tran_index == NULL_TRAN_INDEX)
    {
      /* no transaction to write on; the block tails are lost, as after a crash */
      er_clear ();
      LOG_SET_CURRENT_TRAN_INDEX (thread_p, save_tran_index);
      return;
    }

  serial_flush_cache_pool (thread_p);

  (void) xtran_server_commit (thread_p, false);
  logtb_free_tran_index (thread_p, tran_index);
  LOG_SET_CURRENT_TRAN_INDEX (thread_p, save_tran_index);
}
#endif /* SERVER_MODE */

#if defined (SERVER_MODE)
/*
 * serial_repl_moves_backwards () - whether an image moves this node's cur_val against the serial's
 *                direction; any image of a cyclic serial does, as it has no direction.
 *   return: NO_ERROR, or ER_FAILED when the row cannot be read
 *   old_info(in)   : this node's row
 *   old_cur(in)    : its cur_val
 *   new_cur(in)    : the image's cur_val
 *   backwards(out) :
 *   cyclic(out)    : the serial is cyclic
 */
static int
serial_repl_moves_backwards (THREAD_ENTRY * thread_p, HEAP_CACHE_ATTRINFO * old_info, DB_VALUE * old_cur,
			     DB_VALUE * new_cur, bool * backwards, bool * cyclic)
{
  ATTR_ID attrid;
  DB_VALUE *val;
  DB_VALUE cmp_result;
  int positive;

  *backwards = false;
  *cyclic = false;

  if (serial_get_attrid (thread_p, SERIAL_ATTR_CYCLIC_INDEX, attrid) != NO_ERROR || attrid == NOT_FOUND)
    {
      return ER_FAILED;
    }
  val = heap_attrinfo_access (attrid, old_info);
  if (val == NULL || DB_IS_NULL (val))
    {
      return ER_FAILED;
    }
  if (db_get_int (val) != 0)
    {
      *backwards = true;
      *cyclic = true;
      return NO_ERROR;
    }

  if (serial_get_attrid (thread_p, SERIAL_ATTR_INCREMENT_VAL_INDEX, attrid) != NO_ERROR || attrid == NOT_FOUND)
    {
      return ER_FAILED;
    }
  val = heap_attrinfo_access (attrid, old_info);
  positive = (val == NULL) ? ER_FAILED : numeric_db_value_is_positive (val);
  if (positive < 0)
    {
      return ER_FAILED;
    }
  if (numeric_db_value_compare (new_cur, old_cur, &cmp_result) != NO_ERROR || DB_IS_NULL (&cmp_result))
    {
      return ER_FAILED;
    }
  *backwards = positive ? (db_get_int (&cmp_result) < 0) : (db_get_int (&cmp_result) > 0);

  return NO_ERROR;
}

/*
 * serial_repl_value_print () - a numeric value for the skip notification, or "-" when there is none
 */
static const char *
serial_repl_value_print (const DB_VALUE * value, char *buf)
{
  if (value == NULL || DB_IS_NULL (value) || DB_VALUE_TYPE (value) != DB_TYPE_NUMERIC)
    {
      return "-";
    }
  return numeric_db_value_print (value, buf);
}
#endif /* SERVER_MODE */

#if defined (SERVER_MODE)
/*
 * serial_repl_key_name () - the serial's name from the primary key of its replicated image, or "" when it has none
 */
static void
serial_repl_key_name (const DB_VALUE * key, char *buf, size_t size)
{
  buf[0] = '\0';
  if (key != NULL && !DB_IS_NULL (key) && DB_IS_STRING (key) && db_get_string (key) != NULL)
    {
      snprintf (buf, size, "%.*s", db_get_string_size (key), db_get_string (key));
    }
}

/*
 * serial_repl_notify () - report a _db_serial image this node did not take, or took without its current_val
 *   name(in): the serial's name, or NULL to print its OID
 */
static void
serial_repl_notify (const OID * serial_oidp, const char *name, const char *reason, DB_VALUE * page_cur,
		    DB_VALUE * image_cur, DB_VALUE * prior_val)
{
  char name_str[32], page_str[NUMERIC_MAX_STRING_SIZE], image_str[NUMERIC_MAX_STRING_SIZE];
  char prior_str[NUMERIC_MAX_STRING_SIZE];

  if (name == NULL || name[0] == '\0')
    {
      snprintf (name_str, sizeof (name_str), "(%d|%d|%d)", OID_AS_ARGS (serial_oidp));
      name = name_str;
    }

  /* not the applier's error: the error area stays as it was, and the object counts as applied */
  er_stack_push ();
  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_HA_REPL_SERIAL_IMAGE_SKIPPED, 5, name, reason,
	  serial_repl_value_print (page_cur, page_str), serial_repl_value_print (image_cur, image_str),
	  serial_repl_value_print (prior_val, prior_str));
  er_stack_pop ();
}

/*
 * serial_repl_has_cache_entry () - whether this node holds a cache block of the serial
 *
 * Called before any page is fixed: the entry mutex comes before the page latch.
 */
static bool
serial_repl_has_cache_entry (THREAD_ENTRY * thread_p, const OID * serial_oidp)
{
  OID key = *serial_oidp;
  SERIAL_CACHE_ENTRY *entry;
  bool has_entry = false;

  if (!serial_Cache_initialized)
    {
      return false;
    }
  entry = serial_Cache_hashmap.find (thread_p, key);
  if (entry != NULL)
    {
      /* the mutex waits out an install or a drop in progress */
      pthread_mutex_lock (&entry->mutex);
      has_entry = entry->state.load (std::memory_order_relaxed) != SERIAL_ENTRY_GONE;
      pthread_mutex_unlock (&entry->mutex);
      serial_Cache_hashmap.unlock (thread_p, entry);
    }
  return has_entry;
}

/*
 * serial_repl_rebuild_image () - this node's row with current_val and started of the image
 *   rebuilt(out): its header (representation, CHN) is the one locator_repl_prepare_force () gave the image
 */
static int
serial_repl_rebuild_image (THREAD_ENTRY * thread_p, const OID * serial_oidp, RECDES * image,
			   record_descriptor * rebuilt)
{
  ATTR_ID cur_id = serial_Attrs_id[SERIAL_ATTR_CURRENT_VAL_INDEX];
  ATTR_ID started_id = serial_Attrs_id[SERIAL_ATTR_STARTED_INDEX];
  HEAP_SCANCACHE scan_cache;
  RECDES row = RECDES_INITIALIZER;
  HEAP_CACHE_ATTRINFO row_info, image_info;
  bool row_info_started = false, image_info_started = false;
  DB_VALUE *cur, *started;
  int error = ER_FAILED;

  if (serial_Num_attrs < 0)
    {
      return ER_FAILED;
    }

  heap_scancache_quick_start_with_class_oid (thread_p, &scan_cache, oid_Serial_class_oid);
  if (heap_get_visible_version (thread_p, serial_oidp, oid_Serial_class_oid, &row, &scan_cache, PEEK, NULL_CHN,
				HEAP_RECDES_DONT_CONSUME_RAW_BYTES) != S_SUCCESS)
    {
      goto end;
    }
  if (heap_attrinfo_start (thread_p, oid_Serial_class_oid, -1, NULL, &row_info) != NO_ERROR)
    {
      goto end;
    }
  row_info_started = true;
  if (heap_attrinfo_start (thread_p, oid_Serial_class_oid, -1, NULL, &image_info) != NO_ERROR)
    {
      goto end;
    }
  image_info_started = true;
  if (heap_attrinfo_read_dbvalues (thread_p, serial_oidp, &row, &row_info) != NO_ERROR
      || heap_attrinfo_read_dbvalues (thread_p, serial_oidp, image, &image_info) != NO_ERROR)
    {
      goto end;
    }

  cur = heap_attrinfo_access (cur_id, &image_info);
  started = heap_attrinfo_access (started_id, &image_info);
  if (cur == NULL || DB_IS_NULL (cur) || started == NULL || DB_IS_NULL (started)
      || heap_attrinfo_set (serial_oidp, cur_id, cur, &row_info) != NO_ERROR
      || heap_attrinfo_set (serial_oidp, started_id, started, &row_info) != NO_ERROR)
    {
      goto end;
    }
  /* keep this node's storage form: a _db_serial row that holds an OOS stub would write a new chain on
   * every replicated NEXT VALUE and break HA apply after failover */
  if (heap_attrinfo_transform_to_disk_keep_form (thread_p, &row_info, &row, rebuilt) == S_SUCCESS)
    {
      error = NO_ERROR;
    }

end:
  if (image_info_started)
    {
      heap_attrinfo_end (thread_p, &image_info);
    }
  if (row_info_started)
    {
      heap_attrinfo_end (thread_p, &row_info);
    }
  heap_scancache_end (thread_p, &scan_cache);
  return error;
}
#endif /* SERVER_MODE */

/*
 * serial_repl_prepare () - decide how the log applier writes its image of a _db_serial row on this node
 *   return: false when the image is not written here (reported as a notification), true otherwise
 *   serial_oidp(in): the row
 *   key(in)        : its primary key, the serial's unique name
 *   image(in)      : the image, its header prepared for this node
 *   prior_val(in)  : NULL, or the block end a write-back replaced
 *   issue(in)      : the image comes from a write that issued values
 *   rebuilt(out)   : with apply->rebuilt, the image to write instead
 *   apply(out)     : the rule serial_row_write_keep_value () follows under the page latch
 *
 * A write-back or an issuing write changes only current_val and started on the other node, so this node takes only
 * those two: a definition the other node has not committed, or one this node changed, stays. Any other image (a
 * method call that changed the row) is taken whole. The rows are judged under the page latch, because this node
 * issues values in place without the row's lock; only the cache entry is checked here.
 *
 *   write-back : taken while the page holds the block end it replaced with started 1, on any node but one in
 *                maintenance; not at all while this node holds a cache block of the serial, whose end can be that
 *                same value
 *   other image: an active node keeps its current_val against an image that moves it back, or of a cyclic serial
 */
bool
serial_repl_prepare (THREAD_ENTRY * thread_p, const OID * serial_oidp, const DB_VALUE * key, RECDES * image,
		     DB_VALUE * prior_val, bool issue, record_descriptor * rebuilt, SERIAL_REPL_APPLY * apply)
{
  apply->rule = SERIAL_REPL_TAKE;
  apply->rebuilt = false;
  apply->kept = NULL;
  apply->name[0] = '\0';
  db_make_null (&apply->prior_val);
  db_make_null (&apply->page_cur);
  db_make_null (&apply->image_cur);

#if defined (SERVER_MODE)
  HA_SERVER_STATE state = css_ha_server_state ();

  serial_repl_key_name (key, apply->name, sizeof (apply->name));
  if (state == HA_SERVER_STATE_MAINTENANCE)
    {
      return true;
    }

  if (prior_val != NULL)
    {
      if (serial_repl_has_cache_entry (thread_p, serial_oidp))
	{
	  serial_repl_notify (serial_oidp, apply->name, "this node holds a cache block of the serial", NULL, NULL,
			      prior_val);
	  return false;
	}
      apply->rule = SERIAL_REPL_WRITE_BACK;
      pr_clone_value (prior_val, &apply->prior_val);
    }
  else if (state == HA_SERVER_STATE_ACTIVE || state == HA_SERVER_STATE_TO_BE_STANDBY)
    {
      apply->rule = SERIAL_REPL_FORWARD;
    }

  if (prior_val != NULL || issue)
    {
      if (serial_repl_rebuild_image (thread_p, serial_oidp, image, rebuilt) == NO_ERROR)
	{
	  apply->rebuilt = true;
	}
      else if (prior_val != NULL)
	{
	  er_clear ();
	  serial_repl_notify (serial_oidp, apply->name, "the image could not be checked", NULL, NULL, prior_val);
	  pr_clear_value (&apply->prior_val);
	  return false;
	}
      else
	{
	  /* an issuing write's image is taken whole, as before */
	  er_clear ();
	}
    }
#endif /* SERVER_MODE */

  return true;
}

/*
 * serial_repl_finish () - after the log applier's write of a _db_serial row: report a kept current_val
 */
void
serial_repl_finish (THREAD_ENTRY * thread_p, const OID * serial_oidp, SERIAL_REPL_APPLY * apply)
{
#if defined (SERVER_MODE)
  if (apply->kept != NULL)
    {
      serial_repl_notify (serial_oidp, apply->name, apply->kept, &apply->page_cur, &apply->image_cur,
			  &apply->prior_val);
    }
#endif /* SERVER_MODE */
  pr_clear_value (&apply->prior_val);
  pr_clear_value (&apply->page_cur);
  pr_clear_value (&apply->image_cur);
}

/*
 * serial_repl_skip_missing_row () - a write-back image of a row this node does not have is not taken
 *   key(in): the row's primary key, the serial's unique name
 *
 * The write-back of a serial created in a transaction not committed yet reaches this node before the CREATE SERIAL
 * statement, which replicates at the commit.
 */
void
serial_repl_skip_missing_row (THREAD_ENTRY * thread_p, const DB_VALUE * key, DB_VALUE * prior_val)
{
#if defined (SERVER_MODE)
  char name[DB_MAX_IDENTIFIER_LENGTH];
  OID null_oid = OID_INITIALIZER;

  serial_repl_key_name (key, name, sizeof (name));
  serial_repl_notify (&null_oid, name, "the row does not exist on this node", NULL, NULL, prior_val);
#endif /* SERVER_MODE */
}

#if defined (SERVER_MODE)
/*
 * serial_repl_keeps_page () - whether the log applier's write keeps the page's current_val and started; see
 *			       serial_repl_prepare ()
 *   write(in): both rows read, the page's row latched
 */
static bool
serial_repl_keeps_page (THREAD_ENTRY * thread_p, SERIAL_ROW_WRITE * write, SERIAL_REPL_APPLY * apply)
{
  ATTR_ID cur_id = serial_Attrs_id[SERIAL_ATTR_CURRENT_VAL_INDEX];
  DB_VALUE *page_cur = heap_attrinfo_access (cur_id, &write->old_info);
  DB_VALUE *page_started = heap_attrinfo_access (serial_Attrs_id[SERIAL_ATTR_STARTED_INDEX], &write->old_info);
  DB_VALUE *image_cur = heap_attrinfo_access (cur_id, &write->new_info);
  DB_VALUE cmp_result;
  bool backwards, cyclic;
  const char *kept = NULL;

  switch (apply->rule)
    {
    case SERIAL_REPL_TAKE:
      return false;

    case SERIAL_REPL_WRITE_BACK:
      if (page_cur == NULL || DB_IS_NULL (page_cur) || page_started == NULL || DB_IS_NULL (page_started)
	  || numeric_db_value_compare (page_cur, &apply->prior_val, &cmp_result) != NO_ERROR
	  || DB_IS_NULL (&cmp_result))
	{
	  er_clear ();
	  kept = "the image could not be checked";
	}
      else if (db_get_int (&cmp_result) != 0 || db_get_int (page_started) != 1)
	{
	  kept = "current_val is not the block end";
	}
      break;

    case SERIAL_REPL_FORWARD:
      if (page_cur == NULL || DB_IS_NULL (page_cur) || image_cur == NULL || DB_IS_NULL (image_cur)
	  || serial_repl_moves_backwards (thread_p, &write->old_info, page_cur, image_cur, &backwards, &cyclic)
	  != NO_ERROR)
	{
	  /* an image that cannot be checked is taken */
	  er_clear ();
	  return false;
	}
      if (backwards || cyclic)
	{
	  kept = cyclic ? "the serial is cyclic" : "the image moves current_val backwards";
	}
      break;
    }

  if (kept == NULL)
    {
      return false;
    }
  apply->kept = kept;
  if (page_cur != NULL)
    {
      pr_clone_value (page_cur, &apply->page_cur);
    }
  if (image_cur != NULL)
    {
      pr_clone_value (image_cur, &apply->image_cur);
    }
  return true;
}
#endif /* SERVER_MODE */

/*
 * serial_row_write_begin () - get ready for serial_row_write_keep_value () before a write of a row
 *   return: void
 *   class_oidp(in): class of the row about to be written
 *   write(out)    : active when the row is a _db_serial row whose issued value has to be kept
 *
 * Runs before the row's page is latched, because starting the attribute caches can read the class record.
 */
void
serial_row_write_begin (THREAD_ENTRY * thread_p, const OID * class_oidp, SERIAL_ROW_WRITE * write)
{
  write->active = false;
  write->merged = false;
  write->undo = false;

  if (!oid_is_serial (class_oidp) || serial_Num_attrs < 0)
    {
      return;
    }

  if (heap_attrinfo_start (thread_p, oid_Serial_class_oid, -1, NULL, &write->new_info) != NO_ERROR)
    {
      return;
    }
  if (heap_attrinfo_start (thread_p, oid_Serial_class_oid, -1, NULL, &write->old_info) != NO_ERROR)
    {
      heap_attrinfo_end (thread_p, &write->new_info);
      return;
    }
  write->active = true;
}

/*
 * serial_row_write_keep_value () - keep the value issued in place when a write replaces a _db_serial row
 *   return: NO_ERROR, or ER_status
 *   write(in)     : from serial_row_write_begin ()
 *   serial_oidp(in): the row
 *   old_recdes(in): the row on the page, which the caller holds latched
 *   new_recdes(in): the row the client writes
 *   merged(out)   : new_recdes with current_val and started from old_recdes; filled only when write->merged is set
 *
 * NEXT_VALUE advances current_val in place without the serial's lock, and a DDL writes back the whole row it
 * read, at commit. The current_val it read would replace the values issued since, and they would be issued
 * again, also by the DDL's own transaction. So the row keeps the value on the page, for a serial never issued
 * (started 0) too; only a restart (ALTER SERIAL ... START WITH, TRUNCATE, ALTER TABLE ... AUTO_INCREMENT), which
 * its client flags with LC_FLAG_SERIAL_RESTART, stands. A DDL the log applier runs again follows the same rule; an
 * image the log applier writes follows the rule serial_repl_prepare () chose.
 */
int
serial_row_write_keep_value (THREAD_ENTRY * thread_p, SERIAL_ROW_WRITE * write, const OID * serial_oidp,
			     RECDES * old_recdes, RECDES * new_recdes, record_descriptor * merged)
{
  ATTR_ID cur_id = serial_Attrs_id[SERIAL_ATTR_CURRENT_VAL_INDEX];
  ATTR_ID started_id = serial_Attrs_id[SERIAL_ATTR_STARTED_INDEX];
  DB_VALUE *new_cur, *new_started, *old_cur, *old_started;
  DB_VALUE cmp_result;
  int error;

  assert (write->active);

  error = heap_attrinfo_read_dbvalues (thread_p, serial_oidp, new_recdes, &write->new_info);
  if (error == NO_ERROR)
    {
      error = heap_attrinfo_read_dbvalues (thread_p, serial_oidp, old_recdes, &write->old_info);
    }
  if (error != NO_ERROR)
    {
      return error;
    }

#if defined (SERVER_MODE)
  if (thread_p->serial_repl_apply != NULL)
    {
      /* the log applier's image of the row: serial_repl_prepare () chose the rule */
      if (!serial_repl_keeps_page (thread_p, write, thread_p->serial_repl_apply))
	{
	  return NO_ERROR;
	}
    }
  else
#endif /* SERVER_MODE */
  if (thread_p->serial_restart)
    {
      return NO_ERROR;
    }

  new_started = heap_attrinfo_access (started_id, &write->new_info);
  if (new_started == NULL || DB_IS_NULL (new_started))
    {
      return NO_ERROR;
    }

  new_cur = heap_attrinfo_access (cur_id, &write->new_info);
  old_cur = heap_attrinfo_access (cur_id, &write->old_info);
  old_started = heap_attrinfo_access (started_id, &write->old_info);
  if (new_cur == NULL || old_cur == NULL || old_started == NULL)
    {
      assert (false);
      return ER_FAILED;
    }

  error = numeric_db_value_compare (old_cur, new_cur, &cmp_result);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (db_get_int (&cmp_result) == 0 && db_get_int (old_started) == db_get_int (new_started))
    {
      return NO_ERROR;
    }

  error = heap_attrinfo_set (serial_oidp, cur_id, old_cur, &write->new_info);
  if (error == NO_ERROR)
    {
      error = heap_attrinfo_set (serial_oidp, started_id, old_started, &write->new_info);
    }
  /* keep the client's storage form, which is inline for a system class: a _db_serial row that holds an OOS stub
   * replicates as an image the HA applier cannot apply, and every later NEXT VALUE would keep that stub */
  if (error == NO_ERROR
      && heap_attrinfo_transform_to_disk_keep_form (thread_p, &write->new_info, new_recdes, merged) != S_SUCCESS)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  write->merged = (error == NO_ERROR);
  return error;
}

/* Payload of RVHF_SERIAL_DDL_UPDATE_UNDO: this header, then the row the write replaced. The layout fields describe
 * that row's representation, so the undo reads no catalog. */
#define SERIAL_DDL_UNDO_VALUE_SIZE 32

typedef struct serial_ddl_undo SERIAL_DDL_UNDO;
struct serial_ddl_undo
{
  char version;
  char old_inc_sign;		/* +1 or -1 */
  char new_inc_sign;
  char old_cyclic;
  char new_cyclic;
  char rec_type;		/* the replaced row's record type: REC_HOME, or REC_NEWHOME for a relocated row */
  int repid;
  int n_variable;
  int fixed_length;
  int cur_index;		/* current_val: its entry in the variable offset table */
  int cur_precision;
  int cur_scale;
  int started_location;		/* started: its offset in the fixed area, and its bound bit */
  int started_position;
  /* in current_val's disk form: the current_val the write left, and its definition's range end on the side the
   * replaced row's increment goes */
  int written_length;
  int bound_length;
  char written[SERIAL_DDL_UNDO_VALUE_SIZE];
  char bound[SERIAL_DDL_UNDO_VALUE_SIZE];
};

#define SERIAL_DDL_UNDO_VERSION 2	/* 1 had no rec_type: REC_HOME */
/* rec_type took a padding byte of version 1, whose logs are still read with this layout */
static_assert (offsetof (SERIAL_DDL_UNDO, repid) == 8 && sizeof (SERIAL_DDL_UNDO) == 112,
	       "the layout of a version 1 RVHF_SERIAL_DDL_UPDATE_UNDO payload");

typedef enum
{
  SERIAL_RV_END_REPLACED,
  SERIAL_RV_END_PAGE,
  SERIAL_RV_END_WRITTEN,
  SERIAL_RV_END_BOUND
} SERIAL_RV_END;

/*
 * serial_ddl_undo_put_value () - write a value into an undo payload field in current_val's disk form, at its declared
 *				  size as the row keeps it (heap_attrvalue_serial_declared_size ())
 *   return: false if the value is NULL or does not fit the field
 */
static bool
serial_ddl_undo_put_value (TP_DOMAIN * domain, DB_VALUE * value, char *field, int *length)
{
  DB_VALUE coerced;
  OR_BUF buf;
  bool done = false;

  db_make_null (&coerced);
  if (tp_value_coerce (value, &coerced, domain) == DOMAIN_COMPATIBLE && !DB_IS_NULL (&coerced))
    {
      *length = pr_numeric_declared_size (domain);
      if (*length > 0 && *length <= SERIAL_DDL_UNDO_VALUE_SIZE)
	{
	  or_init (&buf, field, *length);
	  done = (pr_numeric_writeval_sized (&buf, &coerced, *length) == NO_ERROR);
	}
    }
  pr_clear_value (&coerced);
  return done;
}

/*
 * serial_row_write_undo () - build the undo of a client write that replaces a _db_serial row
 *   return: NO_ERROR, or ER_status
 *   write(in)     : after serial_row_write_keep_value (), which read both rows
 *   old_recdes(in): the row in the slot the write replaces: REC_HOME, or the REC_NEWHOME of a relocated row
 *   undo(out)     : payload of RVHF_SERIAL_DDL_UPDATE_UNDO, filled only when write->undo is set: a row without the
 *                   layout serial_rv_undo_ddl_update () expects logs its before-image as any row does
 *
 * Restart recovery runs before the serial class is known, so the payload carries what the undo needs, taken while
 * the attribute caches are at hand.
 */
int
serial_row_write_undo (THREAD_ENTRY * thread_p, SERIAL_ROW_WRITE * write, RECDES * old_recdes, record_descriptor * undo)
{
  OR_CLASSREP *rep = write->old_info.read_classrepr;
  HEAP_ATTRVALUE *cur = heap_attrvalue_locate (serial_Attrs_id[SERIAL_ATTR_CURRENT_VAL_INDEX], &write->old_info);
  HEAP_ATTRVALUE *started = heap_attrvalue_locate (serial_Attrs_id[SERIAL_ATTR_STARTED_INDEX], &write->old_info);
  ATTR_ID inc_id = serial_Attrs_id[SERIAL_ATTR_INCREMENT_VAL_INDEX];
  ATTR_ID cyclic_id = serial_Attrs_id[SERIAL_ATTR_CYCLIC_INDEX];
  DB_VALUE *old_inc, *new_inc, *new_cur, *new_min, *new_max, *old_cyclic, *new_cyclic;
  SERIAL_DDL_UNDO header;
  char *ptr;

  assert (write->active);

  /* a log applier write logs the before-image: its rollback puts the row back as it was */
  if (LOG_CHECK_LOG_APPLIER (thread_p))
    {
      return NO_ERROR;
    }

  if (rep == NULL || rep->id != or_rep_id (old_recdes) || cur == NULL || started == NULL
      || cur->read_attrepr == NULL || cur->read_attrepr->is_fixed || started->read_attrepr == NULL
      || !started->read_attrepr->is_fixed || TP_DOMAIN_TYPE (started->read_attrepr->domain) != DB_TYPE_INTEGER)
    {
      return NO_ERROR;
    }

  old_inc = heap_attrinfo_access (inc_id, &write->old_info);
  new_inc = heap_attrinfo_access (inc_id, &write->new_info);
  new_cur = heap_attrinfo_access (serial_Attrs_id[SERIAL_ATTR_CURRENT_VAL_INDEX], &write->new_info);
  new_min = heap_attrinfo_access (serial_Attrs_id[SERIAL_ATTR_MIN_VAL_INDEX], &write->new_info);
  new_max = heap_attrinfo_access (serial_Attrs_id[SERIAL_ATTR_MAX_VAL_INDEX], &write->new_info);
  old_cyclic = heap_attrinfo_access (cyclic_id, &write->old_info);
  new_cyclic = heap_attrinfo_access (cyclic_id, &write->new_info);
  if (old_inc == NULL || DB_IS_NULL (old_inc) || new_inc == NULL || DB_IS_NULL (new_inc) || new_cur == NULL
      || DB_IS_NULL (new_cur) || new_min == NULL || DB_IS_NULL (new_min) || new_max == NULL || DB_IS_NULL (new_max)
      || old_cyclic == NULL || DB_IS_NULL (old_cyclic) || new_cyclic == NULL || DB_IS_NULL (new_cyclic))
    {
      return NO_ERROR;
    }

  memset (&header, 0, sizeof (header));
  header.version = SERIAL_DDL_UNDO_VERSION;
  header.old_inc_sign = numeric_db_value_is_positive (old_inc) > 0 ? 1 : -1;
  header.new_inc_sign = numeric_db_value_is_positive (new_inc) > 0 ? 1 : -1;
  header.old_cyclic = db_get_int (old_cyclic) != 0;
  header.new_cyclic = db_get_int (new_cyclic) != 0;
  assert (old_recdes->type == REC_HOME || old_recdes->type == REC_NEWHOME);
  header.rec_type = (char) old_recdes->type;
  if (!serial_ddl_undo_put_value (cur->read_attrepr->domain, new_cur, header.written, &header.written_length)
      || !serial_ddl_undo_put_value (cur->read_attrepr->domain, header.old_inc_sign > 0 ? new_max : new_min,
				     header.bound, &header.bound_length))
    {
      return NO_ERROR;
    }

  header.repid = rep->id;
  header.n_variable = rep->n_variable;
  header.fixed_length = rep->fixed_length;
  header.cur_index = cur->read_attrepr->location;
  header.cur_precision = cur->read_attrepr->domain->precision;
  header.cur_scale = cur->read_attrepr->domain->scale;
  header.started_location = started->read_attrepr->location;
  header.started_position = started->read_attrepr->position;

  undo->resize_buffer (sizeof (header) + old_recdes->length);
  ptr = undo->get_data_for_modify ();
  memcpy (ptr, &header, sizeof (header));
  memcpy (ptr + sizeof (header), old_recdes->data, old_recdes->length);
  undo->set_record_length (sizeof (header) + old_recdes->length);
  write->undo = true;

  return NO_ERROR;
}

/*
 * serial_rv_locate () - find current_val and started in a _db_serial row by the layout an undo payload carries
 *   return: false if the row is not of the payload's representation, or either column is NULL
 */
static bool
serial_rv_locate (const SERIAL_DDL_UNDO * undo, RECDES * rec, char **cur, int *cur_length, int *started)
{
  char *obj = rec->data;
  int header_size, offset_size, fixed, var_start, start, end;

  if (rec->length < OR_NON_MVCC_HEADER_SIZE || or_rep_id (rec) != undo->repid || undo->cur_index < 0
      || undo->cur_index >= undo->n_variable || undo->started_location < 0 || undo->started_position < 0
      || undo->started_location + OR_INT_SIZE > undo->fixed_length)
    {
      return false;
    }

  header_size = OR_HEADER_SIZE (obj);
  offset_size = OR_GET_OFFSET_SIZE (obj);
  fixed = header_size + OR_VAR_TABLE_SIZE_INTERNAL (undo->n_variable, offset_size);
  if (fixed > rec->length)
    {
      return false;
    }
  var_start = header_size + OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (obj + header_size, 0, offset_size);
  start = header_size + OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (obj + header_size, undo->cur_index, offset_size);
  end = header_size + OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (obj + header_size, undo->cur_index + 1, offset_size);
  if (fixed + undo->fixed_length + OR_BOUND_BIT_BYTES (undo->started_position + 1) > var_start || var_start > start
      || start >= end || end > rec->length
      || !OR_FIXED_ATT_IS_BOUND (obj, undo->n_variable, undo->fixed_length, undo->started_position))
    {
      return false;
    }

  *cur = obj + start;
  *cur_length = end - start;
  *started = OR_GET_INT (obj + fixed + undo->started_location);
  return true;
}

/*
 * serial_rv_get_cur () - read a current_val located by serial_rv_locate ()
 */
static int
serial_rv_get_cur (const SERIAL_DDL_UNDO * undo, char *cur, int cur_length, DB_VALUE * value)
{
  /* Stack domain avoids a SHMEM_ID_DOMAIN_CACHE allocation while holding the _db_serial page latch. */
  TP_DOMAIN domain;
  OR_BUF buf;

  tp_domain_init (&domain, DB_TYPE_NUMERIC);
  domain.precision = undo->cur_precision;
  domain.scale = undo->cur_scale;
  or_init (&buf, cur, cur_length);
  return domain.type->data_readval (&buf, value, &domain, -1, false, NULL, 0);
}

/* Room for a full-page _db_serial row plus widened numeric field and INT offset table. */
static constexpr size_t SERIAL_RV_MERGED_BUF_SIZE = IO_MAX_PAGE_SIZE + SERIAL_DDL_UNDO_VALUE_SIZE + 128;

/*
 * serial_rv_replace_var () - replace one variable column of a row, and rewrite its offset table in the narrowest
 *			      offset size the new length allows, as heap_attrinfo_transform_to_disk () does
 */
// *INDENT-OFF*
static void
serial_rv_replace_var (record_descriptor & rec, int n_variable, int index, const char *field, int field_length)
{
  char *obj = rec.get_data_for_modify ();
  int header_size = OR_HEADER_SIZE (obj);
  int old_offset_size = OR_GET_OFFSET_SIZE (obj);
  int old_table_size = OR_VAR_TABLE_SIZE_INTERNAL (n_variable, old_offset_size);
  int start = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (obj + header_size, index, old_offset_size);
  int end = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (obj + header_size, index + 1, old_offset_size);
  int delta = field_length - (end - start);
  int old_size = (int) rec.get_size ();
  int rest = old_size - header_size - old_table_size + delta;	/* what follows the offset table */
  int offset_size = OR_BYTE_SIZE, table_size, offset, repid_bits, i;
  char table_buf[512];
  OR_BUF buf;

  /* _db_serial has SERIAL_ATTR_MAX_INDEX (12) attributes, so its worst-case INT offset table is 52 bytes. */
  static_assert (OR_VAR_TABLE_SIZE_INTERNAL (SERIAL_ATTR_MAX_INDEX, OR_INT_SIZE) <= sizeof (table_buf),
		 "_db_serial var offset table fits in stack buffer");
  assert_release (n_variable >= 0 && n_variable <= SERIAL_ATTR_MAX_INDEX);

  if (header_size + OR_VAR_TABLE_SIZE_INTERNAL (n_variable, offset_size) + rest > OR_MAX_BYTE)
    {
      offset_size = OR_SHORT_SIZE;
    }
  if (offset_size == OR_SHORT_SIZE
      && header_size + OR_VAR_TABLE_SIZE_INTERNAL (n_variable, offset_size) + rest > OR_MAX_SHORT)
    {
      offset_size = OR_INT_SIZE;
    }
  table_size = OR_VAR_TABLE_SIZE_INTERNAL (n_variable, offset_size);
  assert_release (table_size <= (int) sizeof (table_buf));
  assert_release (old_size + delta <= (int) SERIAL_RV_MERGED_BUF_SIZE
		  && header_size + table_size + rest <= (int) SERIAL_RV_MERGED_BUF_SIZE);
  memset (table_buf, 0, (size_t) table_size);
  or_init (&buf, table_buf, table_size);
  for (i = 0; i <= n_variable; i++)
    {
      offset = OR_VAR_TABLE_ELEMENT_OFFSET_INTERNAL (obj + header_size, i, old_offset_size) - old_table_size;
      or_put_offset_internal (&buf, offset + table_size + (i > index ? delta : 0), offset_size);
    }

  rec.modify_data (header_size + start, end - start, field_length, field);
  rec.modify_data (header_size, old_table_size, table_size, table_buf);

  obj = rec.get_data_for_modify ();
  repid_bits = OR_GET_INT (obj + OR_REP_OFFSET) & ~OR_OFFSET_SIZE_FLAG;
  OR_SET_VAR_OFFSET_SIZE (repid_bits, offset_size);
  OR_PUT_INT (obj + OR_REP_OFFSET, repid_bits);
}
// *INDENT-ON*

/*
 * serial_rv_issued_end () - the current_val that keeps every value issued since the write behind it
 *   return: NO_ERROR, or ER_status
 *   end(out): which of the values to write
 *
 * Under the write's definition the issued values run from the written current_val (itself issued only after a
 * restart) to the page's, wrapping at its range end if it is cyclic; the page is behind the written value only after
 * a wrap. In the replaced row's direction they reach the page value or the written one, or the range end after a
 * wrap, and the replaced row's current_val stands if it is further. A serial cyclic before the write, wrapping the
 * same way, goes on from the page as its next cycle.
 */
static int
serial_rv_issued_end (const SERIAL_DDL_UNDO * undo, DB_VALUE * old_val, DB_VALUE * page_val, DB_VALUE * written_val,
		      DB_VALUE * bound_val, SERIAL_RV_END * end)
{
  DB_VALUE cmp_result, *end_val;
  bool wrapped;
  int error;

  error = numeric_db_value_compare (page_val, written_val, &cmp_result);
  if (error != NO_ERROR)
    {
      return error;
    }
  wrapped = undo->new_cyclic && db_get_int (&cmp_result) * undo->new_inc_sign < 0;

  if (wrapped && undo->old_cyclic && undo->new_inc_sign == undo->old_inc_sign)
    {
      *end = SERIAL_RV_END_PAGE;
      return NO_ERROR;
    }
  if (wrapped && !undo->old_cyclic)
    {
      *end = SERIAL_RV_END_BOUND;
      end_val = bound_val;
    }
  else if (undo->new_inc_sign == undo->old_inc_sign)
    {
      *end = SERIAL_RV_END_PAGE;
      end_val = page_val;
    }
  else
    {
      *end = SERIAL_RV_END_WRITTEN;
      end_val = written_val;
    }

  error = numeric_db_value_compare (end_val, old_val, &cmp_result);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (db_get_int (&cmp_result) * undo->old_inc_sign <= 0)
    {
      *end = SERIAL_RV_END_REPLACED;
    }
  return NO_ERROR;
}

/*
 * serial_rv_undo_ddl_update () - undo a client write of a _db_serial row, keeping the values issued since
 *   return: NO_ERROR, or ER_status
 *   rcv(in): payload from serial_row_write_undo (), on the latched page of the row
 *
 * The definition goes back to the replaced row. Issuing moves current_val in place without the row's lock, so
 * current_val and started go back only when nothing was issued after the write:
 *   1. started on the page is 0: nothing was issued since, or the write restarted the serial itself. The replaced
 *      row's values stand.
 *   2. otherwise the current_val serial_rv_issued_end () picks, with started 1.
 * A row without the payload's layout gets the replaced row back, as before.
 *
 * The compensation is the merged row as RVHF_UPDATE, so redoing it writes that row whatever the page holds.
 */
int
serial_rv_undo_ddl_update (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  SERIAL_DDL_UNDO undo;
  RECDES old_recdes, page_recdes;
  const RECDES *undone;
  // *INDENT-OFF*
  cubmem::stack_block<SERIAL_RV_MERGED_BUF_SIZE> merged_buf;
  cubmem::block_allocator merged_alloc (
    [&merged_buf] (cubmem::block & b, size_t size)
    {
      assert_release (size <= SERIAL_RV_MERGED_BUF_SIZE);
      b.ptr = merged_buf.get_ptr ();
      b.dim = SERIAL_RV_MERGED_BUF_SIZE;
    },
    [] (cubmem::block & b)
    {
      b.ptr = NULL;
      b.dim = 0;
    });
  // *INDENT-ON*
  record_descriptor merged (merged_alloc);
  char *old_cur, *page_cur, *fixed;
  int old_cur_length, page_cur_length, old_started, page_started = -1;
  int rule = 0;			/* 0: the replaced row */
  SERIAL_RV_END end = SERIAL_RV_END_REPLACED;
  static const char *end_names[] = { "replaced row", "page row", "written value", "range end" };
  bool in_redo = log_is_in_crash_recovery_and_not_yet_completes_redo ();
  DB_VALUE old_val, page_val, written_val, bound_val;
  INT16 type = REC_HOME;
  LOG_RCV clr_rcv;
  VPID vpid;
  // *INDENT-OFF*
  cubmem::stack_block<IO_MAX_PAGE_SIZE> clr;
  // *INDENT-ON*

  memcpy (&undo, rcv->data, sizeof (undo));
  assert ((undo.version == 1 || undo.version == SERIAL_DDL_UNDO_VERSION) && rcv->length > (int) sizeof (undo));
  if (undo.version >= 2)
    {
      type = undo.rec_type;
      assert (type == REC_HOME || type == REC_NEWHOME);
    }
  old_recdes.type = type;
  old_recdes.data = (char *) rcv->data + sizeof (undo);
  old_recdes.length = old_recdes.area_size = rcv->length - (int) sizeof (undo);
  undone = &old_recdes;

  /* in redo it applies a compensation logged with this payload when the rollback could not fix the page; that
   * compensation stands for the replaced row, as a physical one would. A page that still holds the replaced row
   * never took the write: a crash fell between this undo and its redo, and nothing was issued after it. */
  if (!in_redo && !FI_INSERTED (FI_TEST_SERIAL_DDL_UNDO_FALLBACK)
      && spage_get_record (thread_p, rcv->pgptr, rcv->offset, &page_recdes, PEEK) == S_SUCCESS
      && (page_recdes.length != old_recdes.length || memcmp (page_recdes.data, old_recdes.data, old_recdes.length) != 0)
      && serial_rv_locate (&undo, &old_recdes, &old_cur, &old_cur_length, &old_started)
      && serial_rv_locate (&undo, &page_recdes, &page_cur, &page_cur_length, &page_started))
    {
      if (page_started == 0)
	{
	  rule = 1;
	}
      else if (serial_rv_get_cur (&undo, old_cur, old_cur_length, &old_val) == NO_ERROR
	       && serial_rv_get_cur (&undo, page_cur, page_cur_length, &page_val) == NO_ERROR
	       && serial_rv_get_cur (&undo, undo.written, undo.written_length, &written_val) == NO_ERROR
	       && serial_rv_get_cur (&undo, undo.bound, undo.bound_length, &bound_val) == NO_ERROR
	       && serial_rv_issued_end (&undo, &old_val, &page_val, &written_val, &bound_val, &end) == NO_ERROR)
	{
	  rule = 2;
	}
    }

  if (rule > 1)
    {
      assert (old_recdes.length <= IO_MAX_PAGE_SIZE);
      if (old_recdes.length > IO_MAX_PAGE_SIZE)
	{
	  rule = 0;
	}
      else
	{
	  merged.set_recdes (old_recdes);
	  if (end != SERIAL_RV_END_REPLACED)
	    {
	      DB_VALUE *end_val =
		(end == SERIAL_RV_END_PAGE) ? &page_val : (end == SERIAL_RV_END_WRITTEN) ? &written_val : &bound_val;
	      char field[SERIAL_DDL_UNDO_VALUE_SIZE];
	      OR_BUF buf;
	      int field_length = pr_data_writeval_disk_size (end_val);

	      /* the replaced row's width unless the value needs more: a row an earlier build wrote keeps the length the
	       * rollback has room for */
	      if (field_length < old_cur_length)
		{
		  field_length = old_cur_length;
		}

	      assert (field_length <= SERIAL_DDL_UNDO_VALUE_SIZE);
	      or_init (&buf, field, field_length);
	      if (pr_numeric_writeval_sized (&buf, end_val, field_length) != NO_ERROR)
		{
		  rule = 0;
		}
	      else
		{
		  serial_rv_replace_var (merged, undo.n_variable, undo.cur_index, field, field_length);
		}
	    }
	}
    }
  if (rule > 1)
    {
      fixed = merged.get_data_for_modify ();
      fixed += OR_HEADER_SIZE (fixed) + OR_VAR_TABLE_SIZE_INTERNAL (undo.n_variable, OR_GET_OFFSET_SIZE (fixed));
      OR_PUT_INT (fixed + undo.started_location, 1);
      if (spage_is_updatable (thread_p, rcv->pgptr, rcv->offset, (int) merged.get_size ()))
	{
	  undone = &merged.get_recdes ();
	}
      else
	{
	  rule = 0;
	}
    }
  er_log_debug (ARG_FILE_LINE, "serial_rv_undo_ddl_update: rule %d, current_val of the %s, page started %d, "
		"length %d -> %d\n", rule, rule < 2 ? "replaced row" : end_names[end], page_started, old_recdes.length,
		undone->length);

  memcpy (clr.get_ptr (), &type, sizeof (type));
  memcpy (clr.get_ptr () + sizeof (type), undone->data, undone->length);
  if (!in_redo)
    {
      pgbuf_get_vpid (rcv->pgptr, &vpid);
      log_append_compensate_with_undo_nxlsa (thread_p, RVHF_UPDATE, &vpid, rcv->offset, rcv->pgptr,
					     (int) sizeof (type) + undone->length, clr.get_ptr (),
					     LOG_FIND_CURRENT_TDES (thread_p), &rcv->reference_lsa);
    }

#if !defined (NDEBUG)
  if (FI_INSERTED (FI_TEST_SERIAL_DDL_UNDO_HOLD_AFTER_CLR))
    {
      /* the compensation is on disk and the page is not changed yet */
      int hold_seconds = 60;

      logpb_force_flush_pages (thread_p);
      (void) FI_TEST_ARG (thread_p, FI_TEST_SERIAL_DDL_UNDO_HOLD_AFTER_CLR, &hold_seconds, 0);
    }
#endif /* !NDEBUG */

  clr_rcv.pgptr = rcv->pgptr;
  clr_rcv.offset = rcv->offset;
  clr_rcv.data = clr.get_ptr ();
  clr_rcv.length = (int) sizeof (type) + undone->length;
  return heap_rv_undo_update (thread_p, &clr_rcv);
}

/*
 * serial_row_write_end () - release what serial_row_write_begin () took
 *   return: void
 *   write(in/out):
 */
void
serial_row_write_end (THREAD_ENTRY * thread_p, SERIAL_ROW_WRITE * write)
{
  if (write->active)
    {
      heap_attrinfo_end (thread_p, &write->old_info);
      heap_attrinfo_end (thread_p, &write->new_info);
      write->active = false;
    }
}

/*
 * serial_finalize_cache_pool () -
 *   return:
 */
void
serial_finalize_cache_pool (void)
{
  if (serial_Cache_initialized)
    {
      serial_Cache_hashmap.destroy ();
      serial_Cache_initialized = false;
    }

  serial_Num_attrs = -1;
  OID_SET_NULL (&db_serial_class_oid);
}

/*
 * serial_read_latched_row () - read the attribute values of a _db_serial row whose pages the context keeps latched
 *   return: NO_ERROR, or ER_status
 *   context(in/out): context of a successful heap_get_last_version ()
 *   serial_oidp(in): the row
 *   recdesc(in)    : the record peeked through the context
 *   attr_info(in/out): started on the last representation of _db_serial
 *
 * A row stored under an older representation makes the read get that one; a cache miss there fixes the root class
 * page in order, which can unfix and refix the pages of the row, so the peeked record may have moved (CBRD-28272).
 * The values read then are not trusted.
 */
static int
serial_read_latched_row (THREAD_ENTRY * thread_p, HEAP_GET_CONTEXT * context, const OID * serial_oidp,
			 RECDES * recdesc, HEAP_CACHE_ATTRINFO * attr_info)
{
  int ret;

  context->home_page_watcher.page_was_unfixed = false;
  context->fwd_page_watcher.page_was_unfixed = false;

  ret = heap_attrinfo_read_dbvalues (thread_p, serial_oidp, recdesc, attr_info);
  if (ret == NO_ERROR && (context->home_page_watcher.page_was_unfixed || context->fwd_page_watcher.page_was_unfixed))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_FETCH_SERIAL, 0);
      ret = ER_QPROC_CANNOT_FETCH_SERIAL;
    }

  return ret;
}

/*
 * serial_get_attrid () -
 *   return: attribute id or NOT_FOUND
 *
 *   attr_index(in) :
 */
// *INDENT-OFF*
static int
serial_get_attrid (THREAD_ENTRY * thread_p, int attr_index, ATTR_ID &attrid)
{
  attrid = NOT_FOUND;

  /* serial_Attrs_id[] is read-only after boot, so no lock is needed here (see its declaration). */
  assert (serial_Num_attrs >= 0);
  if (attr_index >= 0 && attr_index <= serial_Num_attrs)
    {
      attrid = serial_Attrs_id[attr_index];
    }

  return NO_ERROR;
}
// *INDENT-ON*

/*
 * serial_load_attribute_info_of_db_serial () -
 *   return: NO_ERROR, or ER_status
 */
static int
serial_load_attribute_info_of_db_serial (THREAD_ENTRY * thread_p)
{
  HEAP_SCANCACHE scan;
  RECDES class_record;
  int error = NO_ERROR;

  serial_Num_attrs = -1;

  oid_get_serial_oid (&db_serial_class_oid);

  if (heap_scancache_quick_start_with_class_oid (thread_p, &scan, &db_serial_class_oid) != NO_ERROR)
    {
      return ER_FAILED;
    }
  if (heap_get_class_record (thread_p, &db_serial_class_oid, &class_record, &scan, PEEK) != S_SUCCESS)
    {
      heap_scancache_end (thread_p, &scan);
      return ER_FAILED;
    }

  static const char *const serial_attr_names[] = {
#define MAP_LIST_ITEM(item)     SERIAL_ATTR_##item,
    SERIAL_ATTR_LIST
#undef MAP_LIST_ITEM
  };

  for (int i = 0; i < SERIAL_ATTR_MAX_INDEX; i++)
    {
      error = or_get_attrid (&class_record, serial_attr_names[i], &serial_Attrs_id[i]);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      if (serial_Attrs_id[i] == NULL_ATTRID)
	{
	  error = ER_SM_ATTRIBUTE_NOT_FOUND;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, serial_attr_names[i]);
	  goto exit_on_error;
	}
    }

  serial_Num_attrs = SERIAL_ATTR_MAX_INDEX;

  error = heap_scancache_end (thread_p, &scan);

  return error;

exit_on_error:

  (void) heap_scancache_end (thread_p, &scan);

  return error;
}

/*
 * serial_set_cache_entry () -
 *   return:
 *   entry(out)   :
 *   inc_val(in) :
 *   cur_val(in) :
 *   min_val(in) :
 *   max_val(in) :
 *   started(in) :
 *   cyclic(in)  :
 *   last_val(in):
 *   cached_num(in):
 */
static void
serial_set_cache_entry (SERIAL_CACHE_ENTRY * entry, DB_VALUE * inc_val, DB_VALUE * cur_val, DB_VALUE * min_val,
			DB_VALUE * max_val, DB_VALUE * started, DB_VALUE * cyclic, DB_VALUE * last_val, int cached_num)
{
  pr_clone_value (cur_val, &entry->cur_val);
  pr_clone_value (inc_val, &entry->inc_val);
  pr_clone_value (max_val, &entry->max_val);
  pr_clone_value (min_val, &entry->min_val);
  pr_clone_value (cyclic, &entry->cyclic);
  pr_clone_value (last_val, &entry->last_cached_val);
  pr_clone_value (started, &entry->started);
  entry->cached_num = cached_num;

  serial_fast_open (entry);
}

/*
 * serial_fast_open () - put a filled entry on the FAST path when its values are base + k * inc in BIGINT, else on
 *                       the SLOW path
 *   return: void
 *   entry(in/out): entry being installed; the installer holds its mutex
 */
static void
serial_fast_open (SERIAL_CACHE_ENTRY * entry)
{
  DB_BIGINT inc, cur, last, reserved;

  if (db_get_int (&entry->cyclic) == 0 && serial_value_to_bigint (&entry->inc_val, &inc)
      && serial_value_to_bigint (&entry->cur_val, &cur) && serial_value_to_bigint (&entry->last_cached_val, &last)
      && serial_fast_count (cur, inc, last, &reserved))
    {
      entry->fast_base = cur;
      entry->fast_inc = inc;
      entry->fast_reserved.store (reserved, std::memory_order_relaxed);
      entry->fast_drawn.store (0, std::memory_order_relaxed);
      entry->state.store (SERIAL_ENTRY_FAST, std::memory_order_release);
    }
  else
    {
      entry->state.store (SERIAL_ENTRY_SLOW, std::memory_order_release);
    }
}

/*
 * serial_value_to_bigint () - true, with out set, when val fits a BIGINT
 */
static bool
serial_value_to_bigint (DB_VALUE * val, DB_BIGINT * out)
{
  DB_VALUE bigint;

  if (numeric_coerce_num_to_bigint (val, 0, &bigint) != NO_ERROR)
    {
      return false;
    }
  *out = db_get_bigint (&bigint);
  return true;
}

/*
 * serial_cache_claim_entry () - link a placeholder for the serial, its mutex held, for the caller to fill
 *   return: NO_ERROR, or ER_status
 *   claimed(out): the placeholder, locked and not pinned (see serial_entry_lock ()), released with
 *                 serial_cache_release_entry (); NULL when an entry for the serial is already linked
 */
static int
serial_cache_claim_entry (THREAD_ENTRY * thread_p, const OID * oidp, SERIAL_CACHE_ENTRY ** claimed)
{
  OID key = *oidp;
  SERIAL_CACHE_ENTRY *mine = serial_Cache_hashmap.freelist_claim (thread_p);
  SERIAL_CACHE_ENTRY *entry = mine;
  int error;

  *claimed = NULL;
  if (mine == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  COPY_OID (&mine->oid, oidp);
  /* locked before it is linked, so whoever finds the placeholder waits until it is filled */
  pthread_mutex_lock (&mine->mutex);
  if (serial_Cache_hashmap.insert_given (thread_p, key, entry))
    {
      serial_Cache_hashmap.unlock (thread_p, entry);
      *claimed = mine;
      return NO_ERROR;
    }

  /* Retiring ours renewed the lock-free transaction, so its pin no longer covers the entry found; the caller looks
   * the serial up again. Ours is not reclaimed before that renewed transaction ends. */
  pthread_mutex_unlock (&mine->mutex);
  serial_Cache_hashmap.unlock (thread_p, entry);
  return NO_ERROR;
}

/*
 * serial_entry_lock () - lock an entry find () returned pinned, and unpin it unless it is GONE
 *   return: true when the entry is GONE; it stays pinned, as a draw counted inside its block is still served from it
 *
 * Only a holder of the mutex marks an entry GONE and erases it, so a locked entry that is not GONE stays linked
 * without the pin, and the holder's page I/O does not hold back the reclaiming of other entries.
 */
static bool
serial_entry_lock (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry)
{
  SERIAL_CACHE_ENTRY *pinned = entry;

  pthread_mutex_lock (&entry->mutex);
  if (entry->state.load (std::memory_order_relaxed) == SERIAL_ENTRY_GONE)
    {
      return true;
    }
  serial_Cache_hashmap.unlock (thread_p, pinned);
  return false;
}

/*
 * serial_cache_release_entry () - unlock an entry locked by serial_entry_lock () or claimed, unpinning one found GONE;
 *                                 with drop, mark it GONE and erase it
 */
static void
serial_cache_release_entry (THREAD_ENTRY * thread_p, SERIAL_CACHE_ENTRY * entry, bool drop)
{
  bool pinned = !drop && entry->state.load (std::memory_order_relaxed) == SERIAL_ENTRY_GONE;

  if (drop)
    {
      OID key = entry->oid;

      entry->state.store (SERIAL_ENTRY_GONE, std::memory_order_release);
      /* Unlinked before the unlock, so a finder waiting on the mutex looks again and misses instead of spinning on
       * the GONE entry. Its pin keeps the entry from being reclaimed until then; without one, a reclaim only hands
       * the entry to a claimer, which locks this mutex before it links it. */
      (void) serial_Cache_hashmap.erase (thread_p, key);
    }
  pthread_mutex_unlock (&entry->mutex);
  if (pinned)
    {
      serial_Cache_hashmap.unlock (thread_p, entry);
    }
}

/*
 * serial_clear_value () - clear all value of cache entry
 * return:
 * entry(in/out) :
 */
static void
serial_clear_value (SERIAL_CACHE_ENTRY * entry)
{
  pr_clear_value (&entry->cur_val);
  pr_clear_value (&entry->inc_val);
  pr_clear_value (&entry->max_val);
  pr_clear_value (&entry->min_val);
  pr_clear_value (&entry->cyclic);
  pr_clear_value (&entry->started);
  entry->cached_num = 0;
}

// *INDENT-OFF*
serial_entry::serial_entry ()
{
  pthread_mutex_init (&mutex, NULL);
}

serial_entry::~serial_entry ()
{
  pthread_mutex_destroy (&mutex);
}
// *INDENT-ON*

/*
 * serial_cache_entry_alloc () - allocate a serial cache entry.
 */
static void *
serial_cache_entry_alloc (void)
{
  SERIAL_CACHE_ENTRY *entry =
    (SERIAL_CACHE_ENTRY *) shmem_alloc_unlimited (SHMEM_ID_CATALOG_REPR, sizeof (SERIAL_CACHE_ENTRY));
  if (entry == NULL)
    {
      return NULL;
    }
  return placement_new (entry);
}

/*
 * serial_cache_entry_free () - free a serial cache entry.
 */
static int
serial_cache_entry_free (void *entry)
{
  // *INDENT-OFF*
  ((SERIAL_CACHE_ENTRY *) entry)->~serial_entry ();
  // *INDENT-ON*
  shmem_free (entry);
  return NO_ERROR;
}

/*
 * serial_cache_entry_init () - initialize a freshly claimed serial cache entry.
 */
static int
serial_cache_entry_init (void *entry)
{
  SERIAL_CACHE_ENTRY *ent = (SERIAL_CACHE_ENTRY *) entry;

  db_make_null (&ent->cur_val);
  db_make_null (&ent->inc_val);
  db_make_null (&ent->max_val);
  db_make_null (&ent->min_val);
  db_make_null (&ent->cyclic);
  db_make_null (&ent->started);
  db_make_null (&ent->last_cached_val);
  ent->cached_num = 0;
  ent->state.store (SERIAL_ENTRY_INIT, std::memory_order_relaxed);
  ent->fast_base = 0;
  ent->fast_inc = 0;
  ent->fast_reserved.store (0, std::memory_order_relaxed);
  ent->fast_drawn.store (SERIAL_FAST_CLOSED, std::memory_order_relaxed);
  return NO_ERROR;
}

/*
 * serial_cache_entry_uninit () - clear a retired serial cache entry's values.
 */
static int
serial_cache_entry_uninit (void *entry)
{
  SERIAL_CACHE_ENTRY *ent = (SERIAL_CACHE_ENTRY *) entry;

  serial_clear_value (ent);
  pr_clear_value (&ent->last_cached_val);
  return NO_ERROR;
}

/*
 * serial_cache_entry_key_copy () - copy a serial OID key into an entry.
 */
static int
serial_cache_entry_key_copy (void *src, void *dest)
{
  COPY_OID ((OID *) dest, (OID *) src);
  return NO_ERROR;
}

/*
 * serial_cache_entry_key_compare () - compare two serial OID keys; 0 if equal.
 */
static int
serial_cache_entry_key_compare (void *key1, void *key2)
{
  return oid_compare (key1, key2);
}

/*
 * serial_cache_entry_key_hash () - hash a serial OID key.
 */
static unsigned int
serial_cache_entry_key_hash (void *key, int htsize)
{
  return oid_hash (key, (unsigned int) htsize);
}

/*
 * xserial_decache () - decache cache entry of cache pool
 * return:
 * oidp(in) :
 */
void
xserial_decache (THREAD_ENTRY * thread_p, OID * oidp)
{
  serial_decache_internal (thread_p, oidp, true);
}

/*
 * serial_decache_internal () - remove the plans that use the serial and drop its cache entry
 *   write_back(in): hand the unissued tail of the entry's block back to the row first
 */
static void
serial_decache_internal (THREAD_ENTRY * thread_p, const OID * oidp, bool write_back)
{
  xcache_remove_by_oid (thread_p, oidp);

  if (serial_Cache_initialized)
    {
      OID key = *oidp;
      SERIAL_CACHE_ENTRY *entry = serial_Cache_hashmap.find (thread_p, key);

      if (entry != NULL)
	{
	  bool drop = !serial_entry_lock (thread_p, entry);

	  assert (entry->state.load (std::memory_order_relaxed) != SERIAL_ENTRY_INIT);
	  if (drop)
	    {
	      serial_fast_close (entry);
	      if (write_back)
		{
		  /* Hand the unissued tail back before losing the entry, so the next block resumes at the
		   * last value actually issued instead of past the block end. Finders wait on the mutex meanwhile,
		   * so none reloads the block from disk before the write. */
		  serial_flush_entry_best_effort (thread_p, entry);
		}
	    }
	  serial_cache_release_entry (thread_p, entry, drop);
	}
    }
}

/*
 * serial_note_row_write () - remember a _db_serial row the transaction inserted or updated, for
 *                            serial_decache_rolled_back ()
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY when the list cannot grow
 *   class_oidp(in): class of the row written; any other class than _db_serial is ignored
 */
int
serial_note_row_write (THREAD_ENTRY * thread_p, const OID * class_oidp, const OID * oidp)
{
  LOG_TDES *tdes;

  if (!oid_is_serial (class_oidp))
    {
      return NO_ERROR;
    }
  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  if (tdes == NULL)
    {
      return NO_ERROR;
    }

  for (size_t i = 0; i < tdes->m_written_serials.size (); i++)
    {
      if (OID_EQ (&tdes->m_written_serials[i].oid, oidp))
	{
	  tdes->m_written_serials[i].last_lsa = tdes->tail_lsa;
	  return NO_ERROR;
	}
    }
  /* *INDENT-OFF* */
  try
    {
      tdes->m_written_serials.push_back ({ *oidp, tdes->tail_lsa, tdes->tail_lsa });
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LOG_WRITTEN_SERIAL));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  /* *INDENT-ON* */
  return NO_ERROR;
}

/*
 * serial_decache_rolled_back () - drop the cache entries and plans of the _db_serial rows a rollback put back
 *   tdes(in)      : the transaction rolling back
 *   savept_lsa(in): the savepoint or system operation rolled back to, or NULL for the whole transaction
 *
 * Entries and plans made after a write hold what it let them read: the definition, the block, and the OID an undone
 * insert leaves to the next serial. Unlike xserial_decache (), the rest of the block is lost: the row is what the
 * undo left. Call it before the locks are released: until then no insert takes the OID of a removed row.
 *
 * After a rollback to a savepoint or of a system operation, a row whose writes are all undone leaves the list: it is
 * back where the transaction found it, so what is cached from it later stays right. A row with a write left takes the
 * rollback point as its last write, so a later rollback to that point does not drop what was cached since.
 */
void
serial_decache_rolled_back (THREAD_ENTRY * thread_p, LOG_TDES * tdes, const LOG_LSA * savept_lsa)
{
  size_t kept = 0;

  for (size_t i = 0; i < tdes->m_written_serials.size (); i++)
    {
      LOG_WRITTEN_SERIAL written = tdes->m_written_serials[i];

      if (savept_lsa == NULL || LSA_GT (&written.last_lsa, savept_lsa))
	{
	  serial_decache_internal (thread_p, &written.oid, false);
	  if (savept_lsa != NULL)
	    {
	      if (LSA_GT (&written.first_lsa, savept_lsa))
		{
		  continue;
		}
	      written.last_lsa = *savept_lsa;
	    }
	}
      tdes->m_written_serials[kept++] = written;
    }
  tdes->m_written_serials.resize (kept);
}

#if defined (SERVER_MODE)
/*
 * serial_cache_index_btid () - Cache serial index BTID.
 *
 * return	 : Error Code.
 * thread_p (in) : Thread entry.
 *
 * NOTE that workspace manager is unavailable when restarting from backup.
 * It is possible to allow SA_MODE executables except restoredb to use the function,
 * however, it is better not to use it in SA_MODE for clarity.
 */
int
serial_cache_index_btid (THREAD_ENTRY * thread_p)
{
  int error_code = NO_ERROR;
  OID serial_oid = OID_INITIALIZER;

  /* Get serial class OID. */
  oid_get_serial_oid (&serial_oid);
  assert (!OID_ISNULL (&serial_oid));

  /* Now try to get index BTID. */
  error_code = heap_get_btid_from_index_name (thread_p, &serial_oid, "pk_db_serial_unique_name", &serial_Cached_btid);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  /* Safe guard: successfully read a non-NULL BTID. */
  assert (!BTID_IS_NULL (&serial_Cached_btid));
  return NO_ERROR;
}

/*
 * serial_get_index_btid () - Get serial index BTID.
 *
 * return      : Void.
 * output (in) : Serial index btid.
 *
 * NOTE that workspace manager is unavailable when restarting from backup.
 * It is possible to allow SA_MODE executables except restoredb to use the function,
 * however, it is better not to use it in SA_MODE for clarity.
 */
void
serial_get_index_btid (BTID * output)
{
  /* Safe guard: a non-NULL serial index BTID is cached. */
  assert (!BTID_IS_NULL (&serial_Cached_btid));
  /* Safe guard: output parameter for index BTID is not NULL. */
  assert (output != NULL);

  BTID_COPY (output, &serial_Cached_btid);
}
#endif /* SERVER_MODE */
