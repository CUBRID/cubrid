/*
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

#if defined(CUBRID_UNIT_TEST_ENABLED)
#include <atomic>
#endif
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <vector>
#include "byte_span_writer.hpp"
#include "error_code.h"
#include "error_manager.h"
#include "file_manager.h"
#include "log_manager.h"
#include "mem_block.hpp"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "oos_small_vector.hpp"
#include "page_buffer.h"
#include "porting_inline.hpp"
#include "scope_exit.hpp"
#include "slotted_page.h"
#include "perf_monitor.h"
#include "tsc_timer.h"
#include "page_buffer_util.hpp"
#include "log_comm.h"
#include "log_impl.h"
#include "log_system_tran.hpp"
#include "xserver_interface.h"
#include "fault_injection.h"
#include "heap_oos.hpp"

#include "oos_file.hpp"
#include "oos_log.hpp"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

// ****************************************************************************
// static functions — forward declarations
// ****************************************************************************

static int
oos_vpid_init_new (THREAD_ENTRY *thread_p, PAGE_PTR page, void *args);

static int
oos_insert_within_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, oos_buffer src,
			const OOS_RECORD_HEADER &header, OID &oid, LOG_LSA &identity_stamp_out, LOG_LSA &log_lsa_out);
static int
oos_insert_record_in_fixed_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, PAGE_PTR page_ptr,
				 const VPID &vpid, oos_buffer src, const OOS_RECORD_HEADER &header, OID &oid,
				 LOG_LSA &identity_stamp_out, LOG_LSA &log_lsa_out);
static int
oos_insert_across_pages (THREAD_ENTRY *thread_p, const VFID &oos_vfid, oos_buffer src,
			 OID &oid, LOG_LSA &identity_stamp_out, LOG_LSA &log_lsa_out);
static int
oos_insert_single_page_batch (THREAD_ENTRY *thread_p, const VFID &oos_vfid,
			      cubbase::span<oos_insert_request> requests,
			      int needed_space);
static int
oos_fix_page_if_oos (THREAD_ENTRY *thread_p, const OID &oid, PGBUF_LATCH_MODE latch_mode, PAGE_PTR &page_out);
static int
oos_read_chunk_in_page (THREAD_ENTRY *thread_p, PAGE_PTR page_ptr, const oos_chain_ref &expected,
			int expected_index, INT64 expected_length, cubbase::byte_span_writer &writer,
			OOS_RECORD_HEADER &header_out);
static int
oos_read_within_page (THREAD_ENTRY *thread_p, const oos_chain_ref &expected, int expected_index,
		      INT64 expected_length, cubbase::byte_span_writer &writer, OOS_RECORD_HEADER &header_out);
static int
oos_read_across_pages (THREAD_ENTRY *thread_p, const oos_chain_ref &next_ref,
		       INT64 total_data_length, cubbase::byte_span_writer &writer);
static int
oos_check_chunk_header (const OOS_RECORD_HEADER &header, const oos_chain_ref &expected, int expected_index,
			INT64 expected_length);
static void
oos_log_insert_physical (THREAD_ENTRY *thread_p, PAGE_PTR page_p, VFID *vfid_p, OID *oid_p, RECDES *recdes_p);
static void
oos_log_delete_physical (THREAD_ENTRY *thread_p, PAGE_PTR page_p, VFID *vfid_p, PGSLOTID slotid);
struct oos_hdr_freespace_update
{
  VPID vpid;
  int freespace;
};

static int
oos_delete_chain (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const oos_chain_ref &ref,
		  oos_delete_outcome *outcome_out,
		  cubmem::vector<oos_hdr_freespace_update> *pending_hdr_updates = NULL,
		  const OOS_RECORD_HEADER *known_head_header = NULL);

STATIC_INLINE __attribute__ ((ALWAYS_INLINE))
int oos_get_max_chunk_size_within_page ();

static bool
oos_needs_repl_tracking (THREAD_ENTRY *thread_p);

static void
oos_publish_oos_oid (THREAD_ENTRY *thread_p, const OID &oid, const LOG_LSA &identity_stamp, const LOG_LSA &log_lsa);

static void
oos_cleanup_insert_publication_state_on_error (THREAD_ENTRY *thread_p) noexcept;

static auto_unfix_page_ptr
oos_file_alloc_new (THREAD_ENTRY *thread_p, const VFID &oos_vfid, VPID &vpid_out);

static const auto_unfix_page_ptr
oos_find_best_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const int rec_length, VPID &vpid);

/* What a zero-wait WRITE fix found at a page a hint names (a bestspace entry or the emptied-page set). */
typedef enum
{
  OOS_HINT_FIXED,		/* latched, and still a data page of the file */
  OOS_HINT_BUSY,		/* another thread holds the page latch */
  OOS_HINT_GONE,		/* deallocated */
  OOS_HINT_STALE		/* latched, but no longer an OOS data page of the file */
} OOS_HINT_FIX;

static int
oos_fix_hinted_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &vpid, PAGE_PTR &page_out,
		     OOS_HINT_FIX &fix);

static void
oos_reclaim_add_recovery_emptied_locked (const VFID *oos_vfid, const VPID &vpid);

static void
oos_reclaim_clear_all_states (void);

static void
oos_reclaim_note_file_created (const VFID &oos_vfid);

static void
oos_reclaim_forget_file (const VFID &oos_vfid);

// ****************************************************************************
// OOS Bestspace — constants
// ****************************************************************************

static constexpr int OOS_ALIGNMENT = MAX_ALIGNMENT;

#define OOS_BESTSPACE_CACHE_CAPACITY 1000
#define OOS_DROP_FREE_SPACE ((int)(DB_PAGESIZE * 0.3))
#define OOS_BESTSPACE_SYNC_THRESHOLD (0.1f)
#define BEST_PAGE_SEARCH_MAX_COUNT 100
/* Busy hash candidates one lookup remembers and passes over; a lookup that meets more stops using the hash. */
#define OOS_BESTSPACE_MAX_BUSY_SKIPS 16

// ****************************************************************************
// OOS Bestspace — cache data structures
// ****************************************************************************

typedef struct oos_stats_entry OOS_STATS_ENTRY;
struct oos_stats_entry
{
  VFID vfid;
  OOS_BESTSPACE best;
  OOS_STATS_ENTRY *next;
};

typedef struct oos_stats_bestspace_cache OOS_STATS_BESTSPACE_CACHE;
struct oos_stats_bestspace_cache
{
  int num_stats_entries;
  MHT_TABLE *vfid_ht;
  MHT_TABLE *vpid_ht;
  int free_list_count;
  OOS_STATS_ENTRY *free_list;
  pthread_mutex_t bestspace_mutex;
};

static OOS_STATS_BESTSPACE_CACHE oos_Bestspace_cache_area =
{ 0, NULL, NULL, 0, NULL, PTHREAD_MUTEX_INITIALIZER };
static OOS_STATS_BESTSPACE_CACHE *oos_Bestspace = NULL;

static const int oos_Find_best_page_limit = 100;

#if defined(CUBRID_UNIT_TEST_ENABLED)
#define OOS_DEBUG_COUNTER_FIELDS(OP) \
  OP (insert_many_calls) \
  OP (insert_many_requests) \
  OP (single_page_batch_count) \
  OP (insert_reused_pages) \
  OP (insert_fresh_pages) \
  OP (insert_values_per_fixed_page) \
  OP (read_many_calls) \
  OP (read_many_requests) \
  OP (read_many_grouped_head_pages) \
  OP (read_values_per_fixed_page) \
  OP (reclaim_growth_examined_pages) \
  OP (reclaim_growth_laps) \
  OP (reclaim_growth_reused_pages) \
  OP (reclaim_growth_reinit_pages) \
  OP (bestspace_busy_candidates)

struct oos_debug_atomic_counters
{
#define OOS_DEBUG_COUNTER_DECLARE(field) std::atomic<unsigned long long> field;
  OOS_DEBUG_COUNTER_FIELDS (OOS_DEBUG_COUNTER_DECLARE)
#undef OOS_DEBUG_COUNTER_DECLARE
};

static oos_debug_atomic_counters oos_Debug_counters = { };
static std::atomic<int> oos_Test_fail_insert_many_after_publications { -1 };
static std::atomic<bool> oos_Test_throw_bad_alloc_on_next_oid_publication { false };
static std::atomic<int> oos_Test_reclaim_waiters { 0 };
static std::atomic<bool> oos_Test_fail_next_reclaim_write_fix_armed { false };
static std::atomic<bool> oos_Test_fail_next_reclaim_read_fix_armed { false };
static std::atomic<int> oos_Test_fail_next_reclaim_read_fix_error { NO_ERROR };
/* Error the next oos_find_best_page header fix fails with instead of fixing; NO_ERROR when disarmed. */
static std::atomic<int> oos_Test_fail_next_find_best_page_header_fix { NO_ERROR };
/* Header fixes that still succeed before the armed one fails (1 fails the re-fix after the sync scan). */
static std::atomic<int> oos_Test_find_best_page_header_fixes_to_skip { 0 };
/* A page every bestspace lookup sees as latched by another thread, until disarmed. */
static std::atomic<bool> oos_Test_bestspace_busy_armed { false };
static VPID oos_Test_bestspace_busy_vpid = VPID_INITIALIZER;
/* Chunk deletes the reclaimer still performs before it fails with oos_Test_fail_reclaim_error; -1 when disarmed. */
static std::atomic<int> oos_Test_fail_reclaim_after_chunk_deletes { -1 };
static std::atomic<int> oos_Test_fail_reclaim_error { ER_GENERIC_ERROR };
/* Error-level pushes before a free-space hint update that still throw std::bad_alloc; 0 when disarmed. */
static std::atomic<int> oos_Test_fail_hint_error_level_pushes { 0 };
/* Files the synthetic-owner oos_create_file overload created and oos_remove_file has not removed. */
static cubmem::vector<VFID> oos_Test_created_files (shmem_heap_id_unlimited (SHMEM_ID_OOS_BESTSPACE));
static std::mutex oos_Test_created_files_mutex;
static void (*oos_Test_reclaim_fail_stop_hook) (int error) = NULL;
static std::atomic<void (*) (THREAD_ENTRY *thread_p)> oos_Test_reclaim_postpone_hook { NULL };
/* UPDATE drop postpones that still append their notification before the process stops; 0 when disarmed. */
static std::atomic<int> oos_Test_exit_after_update_drop_notifications { 0 };
static int oos_Test_exit_after_update_drop_notifications_code = 0;
/* Exit code for stopping right after oos_reinit_empty_page flushes RVPGBUF_NEW_PAGE; 0 when disarmed. */
static std::atomic<int> oos_Test_exit_after_empty_page_reinit_code { 0 };

#define OOS_COUNTER_ADD(field, value) \
  do \
    { \
      oos_Debug_counters.field.fetch_add ((unsigned long long) (value), std::memory_order_relaxed); \
    } \
  while (0)
#define OOS_COUNTER_INC(field) OOS_COUNTER_ADD (field, 1)
#else
#define OOS_COUNTER_ADD(field, value) do { } while (0)
#define OOS_COUNTER_INC(field) do { } while (0)
#endif

// ****************************************************************************
// OOS Bestspace — hash and compare functions
// ****************************************************************************

static unsigned int
oos_hash_vpid (const void *key_vpid, unsigned int htsize)
{
  const VPID *vpid = (const VPID *) key_vpid;
  return ((vpid->pageid | ((unsigned int) vpid->volid) << 24) % htsize);
}

static int
oos_compare_vpid (const void *key_vpid1, const void *key_vpid2)
{
  const VPID *vpid1 = (const VPID *) key_vpid1;
  const VPID *vpid2 = (const VPID *) key_vpid2;
  return VPID_EQ (vpid1, vpid2);
}

static unsigned int
oos_hash_vfid (const void *key_vfid, unsigned int htsize)
{
  const VFID *vfid = (const VFID *) key_vfid;
  return ((vfid->fileid | ((unsigned int) vfid->volid) << 24) % htsize);
}

static int
oos_compare_vfid (const void *key_vfid1, const void *key_vfid2)
{
  const VFID *vfid1 = (const VFID *) key_vfid1;
  const VFID *vfid2 = (const VFID *) key_vfid2;
  return VFID_EQ (vfid1, vfid2);
}

// ****************************************************************************
// OOS Bestspace — entry management
// ****************************************************************************

static int
oos_stats_entry_free (THREAD_ENTRY *thread_p, void *data, void *args)
{
  OOS_STATS_ENTRY *ent = (OOS_STATS_ENTRY *) data;

  if (ent != NULL)
    {
      if (oos_Bestspace->free_list_count < OOS_BESTSPACE_CACHE_CAPACITY)
	{
	  ent->next = oos_Bestspace->free_list;
	  oos_Bestspace->free_list = ent;
	  oos_Bestspace->free_list_count++;
	}
      else
	{
	  shmem_free_and_init (ent);
	}
    }
  return NO_ERROR;
}

// ****************************************************************************
// OOS Bestspace — initialize / finalize
// ****************************************************************************

int
oos_bestspace_initialize (void)
{
  if (oos_Bestspace != NULL)
    {
      assert (false);
      (void) oos_bestspace_finalize ();
    }

  oos_Bestspace = &oos_Bestspace_cache_area;

  if (pthread_mutex_init (&oos_Bestspace->bestspace_mutex, NULL) != 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_PTHREAD_MUTEX_INIT, 0);
      return ER_CSS_PTHREAD_MUTEX_INIT;
    }

  oos_Bestspace->num_stats_entries = 0;
  oos_Bestspace->free_list_count = 0;
  oos_Bestspace->free_list = NULL;

#if defined (SERVER_MODE)
  oos_Bestspace->vpid_ht = mht_create_on_heap (shmem_get_heap_id_unlimited (SHMEM_ID_OOS_BESTSPACE),
			   "OOS best-space vpid hash table",
			   OOS_BESTSPACE_CACHE_CAPACITY,
			   oos_hash_vpid, oos_compare_vpid);
#else
  oos_Bestspace->vpid_ht = mht_create ("OOS best-space vpid hash table",
				       OOS_BESTSPACE_CACHE_CAPACITY,
				       oos_hash_vpid, oos_compare_vpid);
#endif
  if (oos_Bestspace->vpid_ht == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (MHT_TABLE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

#if defined (SERVER_MODE)
  oos_Bestspace->vfid_ht = mht_create_on_heap (shmem_get_heap_id_unlimited (SHMEM_ID_OOS_BESTSPACE),
			   "OOS best-space vfid hash table",
			   OOS_BESTSPACE_CACHE_CAPACITY,
			   oos_hash_vfid, oos_compare_vfid);
#else
  oos_Bestspace->vfid_ht = mht_create ("OOS best-space vfid hash table",
				       OOS_BESTSPACE_CACHE_CAPACITY,
				       oos_hash_vfid, oos_compare_vfid);
#endif
  if (oos_Bestspace->vfid_ht == NULL)
    {
      mht_destroy (oos_Bestspace->vpid_ht);
      oos_Bestspace->vpid_ht = NULL;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (MHT_TABLE));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  return NO_ERROR;
}

int
oos_bestspace_finalize (void)
{
  if (oos_Bestspace == NULL)
    {
      return NO_ERROR;
    }

  if (oos_Bestspace->vpid_ht != NULL)
    {
      (void) mht_map_no_key (NULL, oos_Bestspace->vpid_ht, oos_stats_entry_free, NULL);
      mht_destroy (oos_Bestspace->vpid_ht);
      oos_Bestspace->vpid_ht = NULL;
    }

  if (oos_Bestspace->vfid_ht != NULL)
    {
      mht_destroy (oos_Bestspace->vfid_ht);
      oos_Bestspace->vfid_ht = NULL;
    }

  /* Free the free list */
  OOS_STATS_ENTRY *ent = oos_Bestspace->free_list;
  while (ent != NULL)
    {
      OOS_STATS_ENTRY *next = ent->next;
      shmem_free_and_init (ent);
      ent = next;
    }
  oos_Bestspace->free_list = NULL;
  oos_Bestspace->free_list_count = 0;
  oos_Bestspace->num_stats_entries = 0;

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  oos_reclaim_clear_all_states ();
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  pthread_mutex_destroy (&oos_Bestspace->bestspace_mutex);
  oos_Bestspace = NULL;

  return NO_ERROR;
}

// ****************************************************************************
// OOS Bestspace — add / delete cache entries
// ****************************************************************************

static OOS_STATS_ENTRY *
oos_stats_add_bestspace (THREAD_ENTRY *thread_p, const VFID *vfid, VPID *vpid, int freespace)
{
  OOS_STATS_ENTRY *ent;

  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);

  ent = (OOS_STATS_ENTRY *) mht_get (oos_Bestspace->vpid_ht, vpid);
  if (ent != NULL)
    {
      ent->best.freespace = freespace;
      pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
      return ent;
    }

  if (oos_Bestspace->num_stats_entries >= OOS_BESTSPACE_CACHE_CAPACITY)
    {
      pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
      return NULL;
    }

  if (oos_Bestspace->free_list_count > 0 && oos_Bestspace->free_list != NULL)
    {
      ent = oos_Bestspace->free_list;
      oos_Bestspace->free_list = ent->next;
      oos_Bestspace->free_list_count--;
    }
  else
    {
      ent = (OOS_STATS_ENTRY *) shmem_alloc_unlimited (SHMEM_ID_OOS_BESTSPACE, sizeof (OOS_STATS_ENTRY));
      if (ent == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (OOS_STATS_ENTRY));
	  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
	  return NULL;
	}
    }

  VFID_COPY (&ent->vfid, vfid);
  ent->best.vpid = *vpid;
  ent->best.freespace = freespace;
  ent->next = NULL;

  if (mht_put (oos_Bestspace->vpid_ht, &ent->best.vpid, ent) == NULL)
    {
      (void) oos_stats_entry_free (thread_p, ent, NULL);
      pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
      return NULL;
    }

  if (mht_put_new (oos_Bestspace->vfid_ht, &ent->vfid, ent) == NULL)
    {
      (void) mht_rem (oos_Bestspace->vpid_ht, &ent->best.vpid, NULL, NULL);
      (void) oos_stats_entry_free (thread_p, ent, NULL);
      pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
      return NULL;
    }

  oos_Bestspace->num_stats_entries++;
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  return ent;
}

static int
oos_stats_del_bestspace_by_vpid (THREAD_ENTRY *thread_p, VPID *vpid, bool page_emptied_by_recovery = false)
{
  OOS_STATS_ENTRY *ent;

  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);

  ent = (OOS_STATS_ENTRY *) mht_get (oos_Bestspace->vpid_ht, vpid);
  if (page_emptied_by_recovery)
    {
      oos_reclaim_add_recovery_emptied_locked (ent == NULL ? NULL : &ent->vfid, *vpid);
    }
  if (ent == NULL)
    {
      pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
      return NO_ERROR;
    }

  (void) mht_rem2 (oos_Bestspace->vfid_ht, &ent->vfid, ent, NULL, NULL);
  (void) mht_rem (oos_Bestspace->vpid_ht, vpid, NULL, NULL);
  (void) oos_stats_entry_free (thread_p, ent, NULL);
  oos_Bestspace->num_stats_entries--;

  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  return NO_ERROR;
}

static int
oos_stats_del_bestspace_by_vfid (THREAD_ENTRY *thread_p, const VFID *vfid)
{
  OOS_STATS_ENTRY *ent;

  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);

  while (true)
    {
      ent = (OOS_STATS_ENTRY *) mht_get (oos_Bestspace->vfid_ht, vfid);
      if (ent == NULL)
	{
	  break;
	}

      (void) mht_rem (oos_Bestspace->vpid_ht, &ent->best.vpid, NULL, NULL);
      (void) mht_rem2 (oos_Bestspace->vfid_ht, vfid, ent, NULL, NULL);
      (void) oos_stats_entry_free (thread_p, ent, NULL);
      oos_Bestspace->num_stats_entries--;
    }

  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  return NO_ERROR;
}

// ****************************************************************************
// OOS Bestspace — header page helpers
// ****************************************************************************

static OOS_HDR_STATS *
oos_get_header_stats_ptr (THREAD_ENTRY *thread_p, PAGE_PTR page_header)
{
  RECDES recdes;
  if (spage_get_record (thread_p, page_header, 0, &recdes, PEEK) != S_SUCCESS)
    {
      assert (false);
      return NULL;
    }
  return (OOS_HDR_STATS *) recdes.data;
}

/* Non-logged: bestspace hints in the header page don't need WAL. */
static void
oos_hdr_page_set_dirty_unlogged (THREAD_ENTRY *thread_p, PAGE_PTR hdr_page)
{
  LOG_DATA_ADDR addr;
  addr.vfid = NULL;
  addr.pgptr = hdr_page;
  addr.offset = 0;
  log_skip_logging (thread_p, &addr);
  pgbuf_set_dirty (thread_p, hdr_page, DONT_FREE);
}

// ****************************************************************************
// OOS Bestspace — second_best helpers
// ****************************************************************************

static void
oos_stats_put_second_best (OOS_HDR_STATS *oos_hdr, VPID *vpid)
{
  if (++ (oos_hdr->estimates.num_substitutions) % 1000 == 0)
    {
      int tail = oos_hdr->estimates.tail_second_best;
      oos_hdr->estimates.second_best[tail] = *vpid;
      oos_hdr->estimates.tail_second_best = OOS_STATS_NEXT_BEST_INDEX (tail);

      if (oos_hdr->estimates.num_second_best < OOS_NUM_BEST_SPACESTATS)
	{
	  oos_hdr->estimates.num_second_best++;
	}
      else
	{
	  /* Overwrite head */
	  oos_hdr->estimates.head_second_best =
		  OOS_STATS_NEXT_BEST_INDEX (oos_hdr->estimates.head_second_best);
	}
    }
}

static bool
oos_stats_get_second_best (OOS_HDR_STATS *oos_hdr, VPID *vpid)
{
  if (oos_hdr->estimates.num_second_best <= 0)
    {
      VPID_SET_NULL (vpid);
      return false;
    }

  int head = oos_hdr->estimates.head_second_best;
  *vpid = oos_hdr->estimates.second_best[head];
  oos_hdr->estimates.head_second_best = OOS_STATS_NEXT_BEST_INDEX (head);
  oos_hdr->estimates.num_second_best--;

  return true;
}

// ****************************************************************************
// OOS Bestspace — find page in bestspace (hash + best[])
// ****************************************************************************

static void
oos_stats_evict_stale_hint (THREAD_ENTRY *thread_p, VPID *candidate_vpid, bool found_in_hash,
			    OOS_BESTSPACE *bestspace, int best_array_index)
{
  if (found_in_hash)
    {
      (void) oos_stats_del_bestspace_by_vpid (thread_p, candidate_vpid);
    }
  else if (bestspace != NULL && best_array_index >= 0 && best_array_index < OOS_NUM_BEST_SPACESTATS)
    {
      VPID_SET_NULL (&bestspace[best_array_index].vpid);
      bestspace[best_array_index].freespace = 0;
    }
}

/* Withdraws every hint to vpid: the hash entry and each header best[] entry. A delete and a sync scan
 * publish a page to both, so a page found through one of them is still named by the other. The caller
 * holds the header page WRITE latch that guards best[].
 *
 * The inserter republishes the page to the hash only, on every exit path (oos_claimed_page_publisher). Two
 * costs are accepted:
 * - When the hash is full, another publisher can take the freed slot before the republish, which then
 *   fails. The file then places values on new pages until hash entries are freed, which a file without an
 *   entry already does when the hash is full; the saturation policy of the hash owns that problem.
 * - The page leaves the header best[]. The hash does not survive a restart, so after one a page whose
 *   best[] entry an insert consumed is found again only when a delete publishes it; at most
 *   OOS_NUM_BEST_SPACESTATS pages per file. Republishing to best[] would add conditional fixes of the
 *   header page, which every insert of the file latches. */
static void
oos_stats_withdraw_hints (THREAD_ENTRY *thread_p, VPID *vpid, OOS_BESTSPACE *bestspace)
{
  if (oos_Bestspace != NULL)
    {
      (void) oos_stats_del_bestspace_by_vpid (thread_p, vpid);
    }
  if (bestspace != NULL)
    {
      for (int i = 0; i < OOS_NUM_BEST_SPACESTATS; i++)
	{
	  if (VPID_EQ (&bestspace[i].vpid, vpid))
	    {
	      VPID_SET_NULL (&bestspace[i].vpid);
	      bestspace[i].freespace = 0;
	    }
	}
    }
}

static bool
oos_vpid_in_list (const VPID *vpids, int count, const VPID &vpid)
{
  for (int i = 0; i < count; i++)
    {
      if (VPID_EQ (&vpids[i], &vpid))
	{
	  return true;
	}
    }
  return false;
}

/*
 * oos_stats_find_page_in_bestspace () - find a page with enough free space from the hints
 *
 *   hdr_vpid (in): the header page of the file, which the search skips. The caller has already
 *                  resolved it, so the search does not look it up again and cannot lose an error
 *                  from that lookup.
 */
static OOS_FINDSPACE
oos_stats_find_page_in_bestspace (THREAD_ENTRY *thread_p, const VFID *vfid, const VPID *hdr_vpid,
				  OOS_BESTSPACE *bestspace, int *idx_badspace,
				  int needed_space, VPID *out_vpid,
				  PAGE_PTR *out_pgptr)
{
  OOS_FINDSPACE found = OOS_FINDSPACE_NOTFOUND;
  VPID candidate_vpid = VPID_INITIALIZER;
  int best_array_index = -1;
  int notfound_cnt = 0;
  /* Hash candidates this lookup found latched by another thread. Their hints stay in the hash, because the
   * holder is not necessarily an inserter that publishes the page again, but this lookup passes over them:
   * re-picking the first hint of the file after every failed conditional fix made each concurrent inserter
   * retry one busy page up to BEST_PAGE_SEARCH_MAX_COUNT times (CBRD-28378). */
  VPID busy_vpids[OOS_BESTSPACE_MAX_BUSY_SKIPS];
  int num_busy = 0;

  assert (hdr_vpid != NULL);

  *out_pgptr = NULL;
  VPID_SET_NULL (out_vpid);

  while (found == OOS_FINDSPACE_NOTFOUND)
    {
      bool found_in_hash = false;
      VPID_SET_NULL (&candidate_vpid);

      /* Phase A: Search global hash table */
      if (oos_Bestspace != NULL && num_busy < OOS_BESTSPACE_MAX_BUSY_SKIPS)
	{
	  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);

	  /* Walks the file's hints in hash order. A removed entry restores the cursor to the entry before it,
	   * so the next mht_get2 call returns the entry after the removed one. */
	  void *cursor = NULL;
	  while (notfound_cnt < BEST_PAGE_SEARCH_MAX_COUNT)
	    {
	      void *prev_cursor = cursor;
	      OOS_STATS_ENTRY *ent;
	      ent = (OOS_STATS_ENTRY *) mht_get2 (oos_Bestspace->vfid_ht, vfid, &cursor);
	      if (ent == NULL)
		{
		  break;
		}

	      if (ent->best.freespace >= needed_space)
		{
		  /* Skip header page */
		  if (!VPID_ISNULL (hdr_vpid) && VPID_EQ (&ent->best.vpid, hdr_vpid))
		    {
		      (void) mht_rem2 (oos_Bestspace->vfid_ht, vfid, ent, NULL, NULL);
		      (void) mht_rem (oos_Bestspace->vpid_ht, &ent->best.vpid, NULL, NULL);
		      (void) oos_stats_entry_free (thread_p, ent, NULL);
		      oos_Bestspace->num_stats_entries--;
		      cursor = prev_cursor;
		      continue;
		    }

		  if (oos_vpid_in_list (busy_vpids, num_busy, ent->best.vpid))
		    {
		      continue;
		    }

		  candidate_vpid = ent->best.vpid;
		  found_in_hash = true;
		  break;
		}

	      /* Entry has insufficient space — remove it */
	      (void) mht_rem2 (oos_Bestspace->vfid_ht, vfid, ent, NULL, NULL);
	      (void) mht_rem (oos_Bestspace->vpid_ht, &ent->best.vpid, NULL, NULL);
	      (void) oos_stats_entry_free (thread_p, ent, NULL);
	      oos_Bestspace->num_stats_entries--;
	      cursor = prev_cursor;
	      notfound_cnt++;
	    }

	  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
	}

      /* Phase B: Search best[] array if hash yielded nothing */
      if (VPID_ISNULL (&candidate_vpid) && bestspace != NULL)
	{
	  best_array_index++;
	  for (; best_array_index < OOS_NUM_BEST_SPACESTATS; best_array_index++)
	    {
	      if (!VPID_ISNULL (&bestspace[best_array_index].vpid)
		  && bestspace[best_array_index].freespace >= needed_space)
		{
		  /* Skip header page */
		  if (!VPID_ISNULL (hdr_vpid) && VPID_EQ (&bestspace[best_array_index].vpid, hdr_vpid))
		    {
		      continue;
		    }
		  /* A page the hash already offered busy is named here too when a delete published it to both. */
		  if (oos_vpid_in_list (busy_vpids, num_busy, bestspace[best_array_index].vpid))
		    {
		      continue;
		    }
		  candidate_vpid = bestspace[best_array_index].vpid;
		  break;
		}
	    }
	}

      if (VPID_ISNULL (&candidate_vpid))
	{
	  break;
	}

      /* Phase C: hints outlive what they describe, so fix the candidate without waiting and re-validate it. */
      OOS_HINT_FIX fix = OOS_HINT_BUSY;
#if defined(CUBRID_UNIT_TEST_ENABLED)
      if (oos_Test_bestspace_busy_armed.load (std::memory_order_acquire)
	  && VPID_EQ (&candidate_vpid, &oos_Test_bestspace_busy_vpid))
	{
	  /* A page latched by another thread: no fix, no error. */
	  *out_pgptr = NULL;
	}
      else
#endif
	if (oos_fix_hinted_page (thread_p, *vfid, candidate_vpid, *out_pgptr, fix) != NO_ERROR)
	  {
	    found = OOS_FINDSPACE_ERROR;
	    break;
	  }
      if (fix != OOS_HINT_FIXED)
	{
	  if (fix != OOS_HINT_BUSY)
	    {
	      oos_trace ("stale bestspace hint to vpid={vol=%d,page=%d}: %s — evicting", candidate_vpid.volid,
			 candidate_vpid.pageid, fix == OOS_HINT_GONE ? "deallocated" : "not a data page of this file");
	      pgbuf_unfix_and_init_after_check (thread_p, *out_pgptr);
	      oos_stats_evict_stale_hint (thread_p, &candidate_vpid, found_in_hash, bestspace, best_array_index);
	    }
	  else
	    {
	      OOS_COUNTER_INC (bestspace_busy_candidates);
	      if (found_in_hash)
		{
		  /* Phase A stops using the hash once this array is full. */
		  assert (num_busy < OOS_BESTSPACE_MAX_BUSY_SKIPS);
		  busy_vpids[num_busy++] = candidate_vpid;
		}
	    }
	  notfound_cnt++;
	  continue;
	}

      /* Check actual free space */
      int actual_free = spage_max_space_for_new_record (thread_p, *out_pgptr);
      if (actual_free >= needed_space)
	{
	  *out_vpid = candidate_vpid;
	  found = OOS_FINDSPACE_FOUND;

	  /* Claim the page: withdraw its hints while this thread fills it under the WRITE latch. A hint to a
	   * latched page only sends concurrent inserters into failed conditional fixes (CBRD-28378). The caller
	   * publishes the page's remaining free space to the hash before it releases the latch, on every exit
	   * path; see oos_claimed_page_publisher. */
	  oos_stats_withdraw_hints (thread_p, &candidate_vpid, bestspace);
	}
      else
	{
	  /* Not enough space — update hint and try next */
	  pgbuf_unfix_and_init (thread_p, *out_pgptr);

	  if (found_in_hash)
	    {
	      (void) oos_stats_del_bestspace_by_vpid (thread_p, &candidate_vpid);
	    }
	  else if (best_array_index >= 0 && best_array_index < OOS_NUM_BEST_SPACESTATS)
	    {
	      /* best_array_index is meaningful only for a best[] candidate. */
	      bestspace[best_array_index].freespace = actual_free;
	    }
	  notfound_cnt++;
	}
    }

  /* Compute idx_badspace — the index in best[] with the worst (smallest) space */
  if (idx_badspace != NULL && bestspace != NULL)
    {
      int worst = INT_MAX;
      *idx_badspace = 0;
      for (int i = 0; i < OOS_NUM_BEST_SPACESTATS; i++)
	{
	  if (VPID_ISNULL (&bestspace[i].vpid))
	    {
	      *idx_badspace = i;
	      break;
	    }
	  if (bestspace[i].freespace < worst)
	    {
	      worst = bestspace[i].freespace;
	      *idx_badspace = i;
	    }
	}
    }

  return found;
}

// ****************************************************************************
// OOS Bestspace — sync bestspace (scan pages to refill hints)
// ****************************************************************************

/*
 * oos_collect_data_page_vpids () - Collect the VPIDs of the OOS file's allocated data pages from
 *   its sector bitmaps.
 *
 *   The result is a frozen snapshot: pages may be deallocated or allocated while the caller
 *   iterates. Callers MUST fix sampled pages with OLD_PAGE_MAYBE_DEALLOCATED, skip
 *   ER_PB_BAD_PAGEID, and verify ptype == PAGE_OOS. The sticky first page IS included.
 */
static int
oos_collect_data_page_vpids (THREAD_ENTRY *thread_p, const VFID *vfid,
			     cubmem::vector<VPID> &vpids_out)
{
  FILE_FTAB_COLLECTOR collector = FILE_FTAB_COLLECTOR_INITIALIZER;

  int err = file_get_all_data_sectors (thread_p, vfid, &collector);
  if (err != NO_ERROR)
    {
      ASSERT_ERROR ();
      return err;
    }

  scope_exit collector_freer ([&] ()
  {
    if (collector.partsect_ftab != NULL)
      {
	db_private_free_and_init (thread_p, collector.partsect_ftab);
      }
  });

  try
    {
      vpids_out.reserve (vpids_out.size () + collector.npages);

      for (int i = 0; i < collector.nsects; i++)
	{
	  const FILE_PARTIAL_SECTOR &partsect = collector.partsect_ftab[i];
	  for (int bit = 0; bit < FILE_ALLOC_BITMAP_NBITS; bit++)
	    {
	      if ((partsect.page_bitmap & (((FILE_ALLOC_BITMAP) 1) << bit)) == 0)
		{
		  continue;
		}
	      VPID vpid;
	      vpid.volid = partsect.vsid.volid;
	      vpid.pageid = SECTOR_FIRST_PAGEID (partsect.vsid.sectid) + bit;
	      vpids_out.push_back (vpid);
	    }
	}
    }
  catch (std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) collector.npages * sizeof (VPID));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  return NO_ERROR;
}

static int
oos_stats_sync_bestspace (THREAD_ENTRY *thread_p, const VFID *vfid,
			  OOS_HDR_STATS *oos_hdr, VPID *hdr_vpid,
			  bool scan_all)
{
  int num_high_best = 0;
  int num_other_high_best = 0;
  int num_pages = 0;
  int num_recs = 0;
  float recs_sumlen = 0.0;
  int max_iterations;
  int total_pages;
  int skipped_deallocated = 0;

  cubmem::vector<VPID> scan_vpids (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  if (oos_collect_data_page_vpids (thread_p, vfid, scan_vpids) != NO_ERROR)
    {
      er_clear ();
      return 0;
    }

  total_pages = (int) scan_vpids.size ();
  if (total_pages <= 1)
    {
      return 0;
    }

  if (scan_all)
    {
      max_iterations = total_pages;
    }
  else
    {
      max_iterations = (int) (total_pages * 0.2);
      if (max_iterations < 10)
	{
	  max_iterations = 10;
	}
      if (max_iterations > oos_Find_best_page_limit)
	{
	  max_iterations = oos_Find_best_page_limit;
	}
    }

  int iterations = 0;
  int best_count = 0;

  /* Count existing valid best entries */
  for (int i = 0; i < OOS_NUM_BEST_SPACESTATS; i++)
    {
      if (!VPID_ISNULL (&oos_hdr->estimates.best[i].vpid))
	{
	  best_count++;
	}
    }

  for (int i = 0; i < total_pages && iterations < max_iterations; i++, iterations++)
    {
      VPID scan_vpid = scan_vpids[i];

      /* Skip header page (holds OOS_HDR_STATS, never a data page candidate) */
      if (!VPID_ISNULL (hdr_vpid) && VPID_EQ (&scan_vpid, hdr_vpid))
	{
	  continue;
	}

      PAGE_PTR page_ptr = pgbuf_fix (thread_p, &scan_vpid, OLD_PAGE_MAYBE_DEALLOCATED,
				     PGBUF_LATCH_READ, PGBUF_CONDITIONAL_LATCH);
      if (page_ptr == NULL)
	{
	  if (er_errid () == ER_PB_BAD_PAGEID)
	    {
	      skipped_deallocated++;
	    }
	  /* Otherwise the page is busy — skip */
	  er_clear ();
	  continue;
	}

      if (pgbuf_get_page_ptype (thread_p, page_ptr) != PAGE_OOS)
	{
	  pgbuf_unfix_and_init (thread_p, page_ptr);
	  continue;
	}

      int free_space = spage_max_space_for_new_record (thread_p, page_ptr);

      int page_npages = 0;
      int page_nrecs = 0;
      int page_recs_len = 0;
      spage_collect_statistics (page_ptr, &page_npages, &page_nrecs, &page_recs_len);

      pgbuf_unfix_and_init (thread_p, page_ptr);

      num_pages++;
      num_recs += page_nrecs;
      recs_sumlen += page_recs_len;

      if (free_space > OOS_DROP_FREE_SPACE)
	{
	  /* Add to global cache */
	  (void) oos_stats_add_bestspace (thread_p, vfid, &scan_vpid, free_space);

	  /* Add to best[] array if there's room */
	  if (best_count < OOS_NUM_BEST_SPACESTATS)
	    {
	      for (int j = 0; j < OOS_NUM_BEST_SPACESTATS; j++)
		{
		  if (VPID_ISNULL (&oos_hdr->estimates.best[j].vpid))
		    {
		      oos_hdr->estimates.best[j].vpid = scan_vpid;
		      oos_hdr->estimates.best[j].freespace = free_space;
		      best_count++;
		      num_high_best++;
		      break;
		    }
		}
	    }
	  else
	    {
	      num_other_high_best++;
	    }
	}

      /* estimates.full_search_vpid is no longer written; the field stays in OOS_HDR_STATS only
       * for on-disk layout stability. */
    }

  /* On full scan, clear stale best[] entries with freespace below the threshold.
   * This runs regardless of best_count so that full slots with stale low-freespace
   * values are cleaned up after a complete scan. */
  if (scan_all)
    {
      for (int i = 0; i < OOS_NUM_BEST_SPACESTATS; i++)
	{
	  if (!VPID_ISNULL (&oos_hdr->estimates.best[i].vpid)
	      && oos_hdr->estimates.best[i].freespace <= OOS_DROP_FREE_SPACE)
	    {
	      VPID_SET_NULL (&oos_hdr->estimates.best[i].vpid);
	      oos_hdr->estimates.best[i].freespace = 0;
	    }
	}
    }

  /* Update estimates */
  if (scan_all || oos_hdr->estimates.num_pages <= num_pages)
    {
      /* Full scan — reset all statistics */
      oos_hdr->estimates.num_other_high_best = num_other_high_best;
      oos_hdr->estimates.num_pages = num_pages;
      oos_hdr->estimates.num_recs = num_recs;
      oos_hdr->estimates.recs_sumlen = recs_sumlen;
    }
  else
    {
      /* Partial scan — preserve cumulative knowledge (heap pattern) */
      oos_hdr->estimates.num_other_high_best -= oos_hdr->estimates.num_high_best;

      if (oos_hdr->estimates.num_other_high_best < num_other_high_best)
	{
	  oos_hdr->estimates.num_other_high_best = num_other_high_best;
	}

      if (num_recs > oos_hdr->estimates.num_recs || recs_sumlen > oos_hdr->estimates.recs_sumlen)
	{
	  oos_hdr->estimates.num_pages = num_pages;
	  oos_hdr->estimates.num_recs = num_recs;
	  oos_hdr->estimates.recs_sumlen = recs_sumlen;
	}
    }
  oos_hdr->estimates.num_high_best = best_count;

  if (skipped_deallocated > 0)
    {
      oos_trace ("bestspace sync skipped %d concurrently deallocated page(s) in file %d|%d",
		 skipped_deallocated, VFID_AS_ARGS (vfid));
    }

  return num_high_best + num_other_high_best;
}

// ****************************************************************************
// OOS Bestspace — update stats after delete/insert
// ****************************************************************************

static void
oos_stats_update_internal (THREAD_ENTRY *thread_p, OOS_HDR_STATS *oos_hdr,
			   const VPID *page_vpid, int freespace)
{
  int idx;

  /* Find worst entry in best[] to potentially replace */
  int worst_freespace = freespace;
  int worst_idx = -1;

  for (idx = 0; idx < OOS_NUM_BEST_SPACESTATS; idx++)
    {
      if (VPID_ISNULL (&oos_hdr->estimates.best[idx].vpid))
	{
	  worst_idx = idx;
	  break;
	}
      if (VPID_EQ (&oos_hdr->estimates.best[idx].vpid, page_vpid))
	{
	  /* Already in best[] — update freespace */
	  oos_hdr->estimates.best[idx].freespace = freespace;
	  return;
	}
      if (oos_hdr->estimates.best[idx].freespace < worst_freespace)
	{
	  worst_freespace = oos_hdr->estimates.best[idx].freespace;
	  worst_idx = idx;
	}
    }

  if (worst_idx >= 0)
    {
      /* Evict the worst entry to second_best if it has good space */
      if (!VPID_ISNULL (&oos_hdr->estimates.best[worst_idx].vpid)
	  && oos_hdr->estimates.best[worst_idx].freespace > OOS_DROP_FREE_SPACE)
	{
	  oos_stats_put_second_best (oos_hdr, &oos_hdr->estimates.best[worst_idx].vpid);
	  oos_hdr->estimates.num_other_high_best++;
	}

      oos_hdr->estimates.best[worst_idx].vpid = *page_vpid;
      oos_hdr->estimates.best[worst_idx].freespace = freespace;
    }
}

static constexpr std::size_t OOS_MAX_BATCHED_HDR_UPDATES = 32;

/*
 * oos_stats_try_push_error_level () - save the caller's error level before a free-space hint update (internal)
 *   return: true when a level was pushed and the caller must pop it; false when er_stack_push () ran out of memory
 *
 * NOTE: Hint updates run on reclaim cleanup paths, one of them a destructor, where an escaping std::bad_alloc
 *       terminates the server or skips a page unfix. The hints are unlogged, so a caller that gets false skips
 *       the update.
 */
static bool
oos_stats_try_push_error_level (void)
{
  try
    {
#if defined(CUBRID_UNIT_TEST_ENABLED)
      if (oos_Test_fail_hint_error_level_pushes.load (std::memory_order_relaxed) > 0)
	{
	  oos_Test_fail_hint_error_level_pushes.fetch_sub (1, std::memory_order_relaxed);
	  throw std::bad_alloc ();
	}
#endif
      er_stack_push ();
      return true;
    }
  catch (std::bad_alloc &)
    {
      return false;
    }
}

static void
oos_stats_flush_header_updates (THREAD_ENTRY *thread_p, const VFID *vfid,
				cubmem::vector<oos_hdr_freespace_update> &updates)
{
  if (updates.empty () || vfid == NULL || VFID_ISNULL (vfid))
    {
      updates.clear ();
      return;
    }

  /* Push an error level so a busy-header er_clear () or hint lookup failure cannot wipe a caller's error. */
  if (!oos_stats_try_push_error_level ())
    {
      updates.clear ();
      return;
    }
  scope_exit pop_error ([] () noexcept
  {
    er_stack_pop ();
  });

  VPID hdr_vpid;
  if (file_get_sticky_first_page (thread_p, vfid, &hdr_vpid) != NO_ERROR)
    {
      updates.clear ();
      return;
    }

  PAGE_PTR hdr_page = pgbuf_fix (thread_p, &hdr_vpid, OLD_PAGE,
				 PGBUF_LATCH_WRITE, PGBUF_CONDITIONAL_LATCH);
  if (hdr_page == NULL)
    {
      /* Header is busy — defer update */
      er_clear ();
      updates.clear ();
      return;
    }

  OOS_HDR_STATS *oos_hdr = oos_get_header_stats_ptr (thread_p, hdr_page);
  if (oos_hdr != NULL)
    {
      for (const oos_hdr_freespace_update &u : updates)
	{
	  oos_stats_update_internal (thread_p, oos_hdr, &u.vpid, u.freespace);
	}
      oos_hdr_page_set_dirty_unlogged (thread_p, hdr_page);
    }

  pgbuf_unfix_and_init (thread_p, hdr_page);
  updates.clear ();
}

static void
oos_stats_record_delete (THREAD_ENTRY *thread_p, PAGE_PTR pgptr, const VFID *vfid,
			 cubmem::vector<oos_hdr_freespace_update> &pending_hdr_updates)
{
  int freespace = spage_get_free_space_without_saving (thread_p, pgptr);
  VPID page_vpid;
  pgbuf_get_vpid (pgptr, &page_vpid);

  /* Space was freed — update global cache without disturbing any returning caller error. */
  if (freespace > 0 && oos_stats_try_push_error_level ())
    {
      (void) oos_stats_add_bestspace (thread_p, vfid, &page_vpid, freespace);
      er_stack_pop ();
    }

  if (freespace > OOS_DROP_FREE_SPACE)
    {
      for (oos_hdr_freespace_update &u : pending_hdr_updates)
	{
	  if (VPID_EQ (&u.vpid, &page_vpid))
	    {
	      u.freespace = freespace;
	      return;
	    }
	}
      if (pending_hdr_updates.size () < OOS_MAX_BATCHED_HDR_UPDATES)
	{
	  try
	    {
	      pending_hdr_updates.push_back ({ page_vpid, freespace });
	    }
	  catch (std::bad_alloc &)
	    {
	      /* Header best[] is a non-logged hint; never fail a reclaim over it. */
	      oos_warn ("dropping deferred header free-space hint for file %d|%d page %d|%d: out of memory",
			VFID_AS_ARGS (vfid), page_vpid.volid, page_vpid.pageid);
	    }
	}
      else
	{
	  std::size_t min_idx = 0;
	  for (std::size_t i = 1; i < pending_hdr_updates.size (); ++i)
	    {
	      if (pending_hdr_updates[i].freespace < pending_hdr_updates[min_idx].freespace)
		{
		  min_idx = i;
		}
	    }
	  if (pending_hdr_updates[min_idx].freespace < freespace)
	    {
	      pending_hdr_updates[min_idx] = { page_vpid, freespace };
	    }
	}
    }
}

// ****************************************************************************
// OOS File operations
// ****************************************************************************

struct oos_new_page_args
{
  PAGE_TYPE ptype;
  INT16 anchor_type;
};

static int
oos_create_file_internal (THREAD_ENTRY *thread_p, int file_type, FILE_DESCRIPTORS des, VFID &oos_vfid)
{
  int err = NO_ERROR;
  FILE_TABLESPACE tablespace;

  memset (&tablespace, 0, sizeof (FILE_TABLESPACE));

  tablespace.initial_size = DB_PAGESIZE;
  tablespace.expand_ratio = (float) 0.01;
  tablespace.expand_min_size = DISK_SECTOR_NPAGES * DB_PAGESIZE;
  tablespace.expand_max_size = DISK_SECTOR_NPAGES * DB_PAGESIZE * 1024;

  /* Empty-page reuse requires a non-numerable OOS file. Enumeration uses the sector bitmap. */
  err = file_create (thread_p, (FILE_TYPE) file_type, &tablespace, &des,
		     false /* is_temp */, false /* is_numerable */, &oos_vfid);
  if (err != NO_ERROR)
    {
      oos_error ("file_create failed");
      assert_release_error (er_errid () != NO_ERROR);
      return err;
    }

  /* Allocate sticky first page for header */
  VPID hdr_vpid;
  PAGE_PTR hdr_page = NULL;
  oos_new_page_args page_args = { PAGE_OOS, ANCHORED };

  log_sysop_start (thread_p);

  err = file_alloc_sticky_first_page (thread_p, &oos_vfid, oos_vpid_init_new,
				      &page_args, &hdr_vpid, &hdr_page);
  if (err != NO_ERROR || hdr_page == NULL)
    {
      oos_error ("file_alloc_sticky_first_page failed");
      log_sysop_abort (thread_p);
      return (err != NO_ERROR) ? err : ER_FAILED;
    }

  /* Initialize header stats */
  OOS_HDR_STATS hdr_stats;
  memset (&hdr_stats, 0, sizeof (OOS_HDR_STATS));
  hdr_stats.oos_vfid = oos_vfid;
  VPID_SET_NULL (&hdr_stats.estimates.full_search_vpid);
  for (int i = 0; i < OOS_NUM_BEST_SPACESTATS; i++)
    {
      VPID_SET_NULL (&hdr_stats.estimates.best[i].vpid);
      VPID_SET_NULL (&hdr_stats.estimates.second_best[i]);
    }

  RECDES hdr_recdes;
  hdr_recdes.area_size = hdr_recdes.length = sizeof (OOS_HDR_STATS);
  hdr_recdes.type = REC_HOME;
  hdr_recdes.data = (char *) &hdr_stats;

  PGSLOTID slotid;
  int sp_status = spage_insert (thread_p, hdr_page, &hdr_recdes, &slotid);
  if (sp_status != SP_SUCCESS)
    {
      oos_error ("spage_insert for header failed with status %d", sp_status);
      pgbuf_unfix_and_init (thread_p, hdr_page);
      log_sysop_abort (thread_p);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }
  assert (slotid == 0);

  /* Log the header record insertion. This is OOS file metadata, not a logical OOS value publication;
   * keep its RVOOS_INSERT LSA out of the value-publication queue. */
  const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
  const bool restore_oos_lsa_suppression = tdes != NULL && !tdes->oos_suppress_insert_lsa_queueing;
  if (restore_oos_lsa_suppression)
    {
      tdes->oos_suppress_insert_lsa_queueing = true;
    }
  scope_exit restore_oos_lsa_queueing ([&] () noexcept
  {
    if (restore_oos_lsa_suppression)
      {
	tdes->oos_suppress_insert_lsa_queueing = false;
      }
  });

  /* Suppression above also protects Internal LOB replication: when an ordinary OOS file is created between
   * Internal LOB values, an enqueued header LSA would shift every following attrid/destination pair and the
   * slave would rebuild each value from the wrong WAL range. */
  OID hdr_oid = { hdr_vpid.pageid, (short) slotid, hdr_vpid.volid };
  oos_log_insert_physical (thread_p, hdr_page, &oos_vfid, &hdr_oid, &hdr_recdes);

  pgbuf_set_dirty (thread_p, hdr_page, FREE);

  log_sysop_commit (thread_p);

  /* a destroyed file with the same VFID may have left hints (CBRD-28578) */
  (void) oos_stats_del_bestspace_by_vfid (thread_p, &oos_vfid);
  oos_reclaim_note_file_created (oos_vfid);

  oos_trace ("created OOS-like file type=%d {fileid=%d, volid=%d} with header page {pageid=%d}",
	     (int) file_type, oos_vfid.fileid, oos_vfid.volid, hdr_vpid.pageid);

  return NO_ERROR;
}

int
oos_create_file_with_type (THREAD_ENTRY *thread_p, int file_type, const HFID &heap_hfid, const OID &class_oid,
			   VFID &oos_vfid)
{
  FILE_DESCRIPTORS des;

  memset (&des, 0, sizeof (FILE_DESCRIPTORS));
  HFID_COPY (&des.heap_oos.hfid, &heap_hfid);
  COPY_OID (&des.heap_oos.class_oid, &class_oid);

  return oos_create_file_internal (thread_p, file_type, des, oos_vfid);
}

int
oos_create_file (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &class_oid, VFID &oos_vfid)
{
  return oos_create_file_with_type (thread_p, FILE_OOS, heap_hfid, class_oid, oos_vfid);
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
int
oos_create_file (THREAD_ENTRY *thread_p, VFID &oos_vfid)
{
  const HFID test_owner_hfid = { { 1, 1 }, 1 };
  const OID test_owner_class_oid = { 1, 1, 1 };

  int error = oos_create_file (thread_p, test_owner_hfid, test_owner_class_oid, oos_vfid);
  if (error == NO_ERROR)
    {
      std::lock_guard<std::mutex> guard (oos_Test_created_files_mutex);
      oos_Test_created_files.push_back (oos_vfid);
    }
  return error;
}
#endif /* CUBRID_UNIT_TEST_ENABLED */

int
oos_remove_file (THREAD_ENTRY *thread_p, const VFID &oos_vfid)
{
#if defined(CUBRID_UNIT_TEST_ENABLED)
  {
    std::lock_guard<std::mutex> guard (oos_Test_created_files_mutex);
    oos_Test_created_files.erase (std::remove_if (oos_Test_created_files.begin (), oos_Test_created_files.end (),
				  [&oos_vfid] (const VFID &v)
    {
      return VFID_EQ (&v, &oos_vfid);
    }), oos_Test_created_files.end ());
  }
#endif
  /* Clean up bestspace cache entries for this file */
  (void) oos_stats_del_bestspace_by_vfid (thread_p, &oos_vfid);
  oos_reclaim_forget_file (oos_vfid);

  file_postpone_destroy (thread_p, &oos_vfid);

  return NO_ERROR;
}

/*
 * oos_bestspace_drop_file () - Forget the bestspace hints of an OOS file that is being destroyed.
 *   file_destroy calls it after vacuum is notified of the drop, so no hint of the file can be added later
 *   (CBRD-28578). Idempotent; does nothing when the cache does not exist.
 */
void
oos_bestspace_drop_file (THREAD_ENTRY *thread_p, const VFID &oos_vfid)
{
  if (oos_Bestspace == NULL)
    {
      return;
    }

  (void) oos_stats_del_bestspace_by_vfid (thread_p, &oos_vfid);
  oos_reclaim_forget_file (oos_vfid);
}

// ****************************************************************************
// OOS empty-page reuse
//
// INVARIANT: an OOS file allocates a new page only when it knows of no reusable empty page (ADR-0009,
// ADR-0012). Every site that leaves an allocated OOS data page empty adds the page to its file's
// emptied-page set (ADR-0010). The single growth point (oos_grow) takes an empty page from the set,
// and the inserter writes into it in place; the file allocates only when the set offers none. When
// the set may be incomplete (boot, out of memory, size limit), the file is marked unknown and its next
// growths walk the sector bitmap, handing the empty pages they find to the set. Each growth checks at
// most OOS_RECLAIM_LAP_BUDGET pages and the next one resumes there, so until the walk has covered the
// file, the file can allocate up to ceil (pages / budget) pages while empty pages it has not reached
// exist. Truth is on disk; the set and the mark are hints whose loss costs a lap, never a page.
//
// OOS never deallocates a data page of a live file, so the page WRITE latch alone decides who writes
// into an empty page: a growth takes the page only under that latch, and so does an inserter that a
// bestspace hint led there. No undo can write into an empty page (ADR-0008): a chunk delete is
// redo-only, and an INSERT whose undo is still pending keeps its chunk on the page until then.
//
// A failed reuse step is absorbed so it never fails an INSERT. Idle files are never shrunk.
// ****************************************************************************

typedef enum
{
  OOS_REUSE_TAKEN = 0,		/* WRITE-latched, empty, with room for the record, and out of the set */
  OOS_REUSE_BUSY,		/* another thread holds the page latch; it may be empty, so it stays a candidate */
  OOS_REUSE_SKIPPED		/* not an empty data page of this file now */
} OOS_REUSE_RESULT;

// ****************************************************************************
// OOS empty-page reuse — per-file emptied-page set (per-VFID side map)
// ****************************************************************************

struct oos_vpid_order
{
  bool operator () (const VPID &a, const VPID &b) const
  {
    return VPID_LT (&a, &b);
  }
};

/* Where the lap over an unknown file stands. The lap visits the pages after origin in ascending VPID order, wraps to
 * the first page once, and ends after origin. Growths share it: each runs one step from position. origin and position
 * are compared by order, so the pages they name need not exist any more. */
struct oos_reclaim_lap_state
{
  bool in_progress = false;	/* a lap has started and has not covered the file yet */
  bool wrapped = false;		/* the lap is in its second part, from the first page through origin */
  VPID origin = VPID_INITIALIZER;	/* position when the lap started; NULL is the first page, with no second part */
  VPID position = VPID_INITIALIZER;	/* the last page a step finished; NULL when the next page is the first one.
					 * The next lap starts here too */
};

/* Per-file reuse state. In-memory hints over the truth on disk (sector bitmap + page emptiness),
 * so losing an entry costs one lap, never a page. */
struct oos_reclaim_file_state
{
  cubmem::set<VPID, oos_vpid_order> emptied { shmem_heap_id_unlimited (SHMEM_ID_OOS_BESTSPACE) };	/* pages that became empty and were not reused or refilled
						 * since; a page leaves only under a latch that proves it
						 * non-empty or takes it */
  bool unknown = true;		/* emptied may miss an empty page (boot, out of memory, size limit);
				 * growths lap the sector bitmap until a lap covers the file with no loss */
  bool lost_page = false;	/* the set lost a page since the lap started, maybe behind its position */
  bool sweep_in_progress = false;	/* the growth lock: one grower per file, from its first reuse step
					 * through file_alloc */
  oos_reclaim_lap_state lap;	/* only the growth lock holder changes it */
};

struct oos_vfid_order
{
  bool operator () (const VFID &a, const VFID &b) const
  {
    if (a.volid != b.volid)
      {
	return a.volid < b.volid;
      }
    return a.fileid < b.fileid;
  }
};

/* Pages a file's set holds before further emptied pages mark it unknown instead. */
#define OOS_RECLAIM_EMPTIED_LIMIT 4096
#if defined(CUBRID_UNIT_TEST_ENABLED)
static std::size_t oos_Reclaim_emptied_limit = OOS_RECLAIM_EMPTIED_LIMIT;
#else
static const std::size_t oos_Reclaim_emptied_limit = OOS_RECLAIM_EMPTIED_LIMIT;
#endif

/* Data pages one growth checks in the lap of an unknown file. A growth adds at most one page, so the lap covers the
 * file only with a budget of 2 or more. */
#define OOS_RECLAIM_LAP_BUDGET 512
#if defined(CUBRID_UNIT_TEST_ENABLED)
static std::atomic<int> oos_Reclaim_lap_budget { OOS_RECLAIM_LAP_BUDGET };
#else
static const int oos_Reclaim_lap_budget = OOS_RECLAIM_LAP_BUDGET;
#endif

/* One entry per OOS file used since boot; a missing entry reads as unknown. Guarded by
 * oos_Bestspace->bestspace_mutex. */
static cubmem::map<VFID, oos_reclaim_file_state, oos_vfid_order>
oos_Reclaim_states (shmem_heap_id_unlimited (SHMEM_ID_OOS_BESTSPACE));
/* A single condition variable is sufficient: waiters always re-check their own VFID predicate
 * under bestspace_mutex, and a broadcast lets exactly one waiter per file claim the next step. */
static pthread_cond_t oos_Reclaim_sweep_cond = PTHREAD_COND_INITIALIZER;
/* How long a waiter for another grower of the same file sleeps before it checks for an interrupt again. */
#define OOS_RECLAIM_GROWTH_WAIT_MSECS 100

/* Caller holds bestspace_mutex. */
static void
oos_reclaim_release_sweep_locked (const VFID &oos_vfid)
{
  auto it = oos_Reclaim_states.find (oos_vfid);
  if (it != oos_Reclaim_states.end ())
    {
      it->second.sweep_in_progress = false;
    }
  (void) pthread_cond_broadcast (&oos_Reclaim_sweep_cond);
}

/* Marks the file unknown: its set may miss an empty page. Caller holds bestspace_mutex. */
static void
oos_reclaim_mark_unknown_locked (oos_reclaim_file_state &state)
{
  state.unknown = true;
  state.lost_page = true;
}

/* Puts vpid into the file's set. When the return value is false, the set is full or out of memory, and the caller must
 * take the page or mark the file unknown. Caller holds bestspace_mutex.
 *
 *   return: true when vpid is in the set afterwards */
static bool
oos_reclaim_insert_emptied_locked (oos_reclaim_file_state &state, const VPID &vpid)
{
  if (state.emptied.size () >= oos_Reclaim_emptied_limit && state.emptied.count (vpid) == 0)
    {
      return false;
    }
  try
    {
      state.emptied.insert (vpid);
      return true;
    }
  catch (std::bad_alloc &)
    {
      return false;
    }
}

/* Records that vpid became empty. A page the set cannot take marks the file unknown instead.
 * Caller holds bestspace_mutex. */
static void
oos_reclaim_add_emptied_locked (const VFID &oos_vfid, const VPID &vpid)
{
  try
    {
      oos_reclaim_file_state &state = oos_Reclaim_states[oos_vfid];
      if (!oos_reclaim_insert_emptied_locked (state, vpid))
	{
	  oos_reclaim_mark_unknown_locked (state);
	}
    }
  catch (std::bad_alloc &)
    {
      /* Entry stays absent, which reads as unknown. */
    }
}

static void
oos_reclaim_add_emptied (const VFID &oos_vfid, const VPID &vpid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  oos_reclaim_add_emptied_locked (oos_vfid, vpid);
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

/* Offers an empty page the lap found to the file's set. A refusal does not mark the file unknown, because the lap then
 * tries to take the page itself. Caller holds the latch that proves the page empty.
 *
 *   return: true when vpid is in the set afterwards */
static bool
oos_reclaim_offer_emptied (const VFID &oos_vfid, const VPID &vpid)
{
  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  auto it = oos_Reclaim_states.find (oos_vfid);
  const bool in_set = it != oos_Reclaim_states.end () && oos_reclaim_insert_emptied_locked (it->second, vpid);
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
  return in_set;
}

/* Adds the page when it holds no record. Caller holds the page latch. */
static void
oos_reclaim_add_if_emptied (const VFID &oos_vfid, const VPID &vpid, PAGE_PTR page_ptr)
{
  if (spage_number_of_records (page_ptr) == 0)
    {
      oos_reclaim_add_emptied (oos_vfid, vpid);
    }
}

/* Recovery knows the page but not always its file: the bestspace hint names the file when it is
 * cached, and otherwise every known file is marked unknown. Caller holds bestspace_mutex. */
static void
oos_reclaim_add_recovery_emptied_locked (const VFID *oos_vfid, const VPID &vpid)
{
  if (oos_vfid != NULL)
    {
      oos_reclaim_add_emptied_locked (*oos_vfid, vpid);
      return;
    }

  for (auto &state : oos_Reclaim_states)
    {
      oos_reclaim_mark_unknown_locked (state.second);
    }
}

/* Drops vpid from the file's set. Caller holds a page latch that proves the page non-empty or no
 * longer a data page of the file, or the WRITE latch it takes the page with, so no delete can empty
 * it again before the drop. */
static void
oos_reclaim_drop_emptied (const VFID &oos_vfid, const VPID &vpid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  auto it = oos_Reclaim_states.find (oos_vfid);
  if (it != oos_Reclaim_states.end ())
    {
      it->second.emptied.erase (vpid);
    }
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

/*
 * oos_reclaim_note_file_created () - Mark a file created THIS boot as known: it can hold no empty
 *   page from a previous boot, so its first growth skips the boot-rule lap.
 */
static void
oos_reclaim_note_file_created (const VFID &oos_vfid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);

  try
    {
      oos_reclaim_file_state state;
      state.unknown = false;
      oos_Reclaim_states[oos_vfid] = state;
    }
  catch (std::bad_alloc &)
    {
      /* Entry stays absent — the file's first growth pays one boot-rule lap. */
    }

  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

static void
oos_reclaim_forget_file (const VFID &oos_vfid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  oos_Reclaim_states.erase (oos_vfid);
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

/* Caller must hold oos_Bestspace->bestspace_mutex. */
static void
oos_reclaim_clear_all_states (void)
{
  oos_Reclaim_states.clear ();
}

/*
 * oos_reclaim_fix_candidate () - Zero-wait, dealloc-tolerant fix of a page a hint names.
 *   page_out == NULL with NO_ERROR means the page is deallocated (is_gone) or busy; ER_INTERRUPTED
 *   is propagated.
 */
static int
oos_reclaim_fix_candidate (THREAD_ENTRY *thread_p, const VPID &vpid, PGBUF_LATCH_MODE latch_mode,
			   PAGE_PTR &page_out, bool &is_gone)
{
  is_gone = false;

  /* A conditional fix that fails only because the page is latched sets no error. Read the error of this fix
   * alone: an error an earlier step left set must not make a busy page look deallocated or interrupted. */
  er_stack_push ();

#if defined(CUBRID_UNIT_TEST_ENABLED)
  std::atomic<bool> &fail_armed = latch_mode == PGBUF_LATCH_WRITE
				  ? oos_Test_fail_next_reclaim_write_fix_armed : oos_Test_fail_next_reclaim_read_fix_armed;
  if (fail_armed.exchange (false, std::memory_order_relaxed))
    {
      /* A latched page: no fix, no error. A READ fix can fail with an error instead. */
      page_out = NULL;
      const int error = latch_mode == PGBUF_LATCH_READ
			? oos_Test_fail_next_reclaim_read_fix_error.load (std::memory_order_relaxed) : NO_ERROR;
      if (error != NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	}
    }
  else
#endif
    {
      page_out = pgbuf_fix (thread_p, &vpid, OLD_PAGE_MAYBE_DEALLOCATED, latch_mode, PGBUF_CONDITIONAL_LATCH);
    }
  if (page_out == NULL)
    {
      int err = er_errid ();
      if (err == ER_INTERRUPTED)
	{
	  er_stack_pop_and_keep_error ();
	  return err;
	}
      is_gone = err == ER_PB_BAD_PAGEID;
    }
  er_stack_pop ();
  return NO_ERROR;
}

static bool
oos_page_is_empty (THREAD_ENTRY *thread_p, PAGE_PTR page_ptr)
{
  return pgbuf_get_page_ptype (thread_p, page_ptr) == PAGE_OOS && spage_number_of_records (page_ptr) == 0;
}

/*
 * oos_fix_hinted_page () - Zero-wait WRITE fix of a page a hint names (a bestspace entry or the emptied-page
 *   set), re-validated under the latch, because a hint can outlive what it describes. page_out is latched for
 *   OOS_HINT_FIXED and OOS_HINT_STALE, so the caller can drop a stale hint under the latch that proves it stale,
 *   and NULL otherwise. ER_INTERRUPTED and a failed ownership lookup propagate with nothing latched.
 */
static int
oos_fix_hinted_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &vpid, PAGE_PTR &page_out,
		     OOS_HINT_FIX &fix)
{
  fix = OOS_HINT_BUSY;

  bool is_gone = false;
  int err = oos_reclaim_fix_candidate (thread_p, vpid, PGBUF_LATCH_WRITE, page_out, is_gone);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (page_out == NULL)
    {
      fix = is_gone ? OOS_HINT_GONE : OOS_HINT_BUSY;
      return NO_ERROR;
    }

  /* A deallocated page can be reallocated to another file or as file-table metadata (PAGE_FTAB): its fix then
   * succeeds, and only the page type or the owner betrays the stale hint. */
  fix = OOS_HINT_STALE;
  if (pgbuf_get_page_ptype (thread_p, page_out) != PAGE_OOS)
    {
      return NO_ERROR;
    }
  DISK_ISVALID is_owned = file_is_vpid_in_file (thread_p, &oos_vfid, &vpid);
  if (is_owned == DISK_ERROR)
    {
      ASSERT_ERROR_AND_SET (err);
      pgbuf_unfix_and_init (thread_p, page_out);
      return err;
    }
  if (is_owned == DISK_VALID)
    {
      fix = OOS_HINT_FIXED;
    }
  return NO_ERROR;
}

/* Gives an empty page the layout of a new page. An ANCHORED page keeps the slots of the chunks deleted from it,
 * and three of them leave no room for a chunk of the maximum size. Logged redo-only: an undo would leave the page
 * allocated with no type, and no growth would ever take it again.
 *
 * INVARIANT: no HA, CDC or flashback reader needs an undo image of the empty page. They replicate heap records
 * selected by rcvindex and never read an OOS page image. The only readers that take a transaction's
 * LOG_REDO_DATA records without regard to rcvindex rebuild an overflow record (la_get_overflow_recdes,
 * cdc_get_overflow_recdes): they walk back from the heap record to its LOG_DUMMY_OVF_RECORD. This redo record
 * never falls in that window, because a record's OOS values are inserted before its heap record and its
 * overflow pages are logged. */
static void
oos_reinit_empty_page (THREAD_ENTRY *thread_p, PAGE_PTR page_ptr)
{
  assert (spage_number_of_records (page_ptr) == 0);

  spage_initialize (thread_p, page_ptr, ANCHORED, OOS_ALIGNMENT, false);
  pgbuf_log_redo_new_page (thread_p, page_ptr, SPAGE_HEADER_SIZE, PAGE_OOS);
  OOS_COUNTER_INC (reclaim_growth_reinit_pages);
#if defined(CUBRID_UNIT_TEST_ENABLED)
  const int exit_code = oos_Test_exit_after_empty_page_reinit_code.exchange (0, std::memory_order_relaxed);
  if (exit_code != 0)
    {
      /* Crash after the redo-only RVPGBUF_NEW_PAGE reached disk, before the caller logs RVOOS_INSERT. */
      logpb_force_flush_pages (thread_p);
      std::_Exit (exit_code);
    }
#endif
}

/*
 * oos_try_reuse_page () - Take vpid for a record of rec_length bytes if it is an empty data page of the file.
 *   A taken page is returned WRITE-latched and leaves the set under that latch. The caller keeps the latch until
 *   its write, as for a page just allocated, so no other thread sees the page empty in between, and a delete that
 *   empties it again later re-adds it.
 *
 *   A busy page stays in the set: it may be one a rollback is emptying (Work818). A page found non-empty, retyped
 *   or foreign leaves the set under the latch that proved it. A page found deallocated stays in the set, because
 *   no latch proves it was not reallocated, emptied and re-added since; the first check after it is filled again
 *   drops it. The sticky first page holds OOS_HDR_STATS and is never taken.
 */
static int
oos_try_reuse_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &vpid, const VPID &hdr_vpid,
		    int rec_length, PAGE_PTR &page_out, OOS_REUSE_RESULT &result)
{
  page_out = NULL;
  result = OOS_REUSE_SKIPPED;

  if (VPID_EQ (&vpid, &hdr_vpid))
    {
      oos_reclaim_drop_emptied (oos_vfid, vpid);
      return NO_ERROR;
    }

  PAGE_PTR page_ptr = NULL;
  OOS_HINT_FIX fix = OOS_HINT_BUSY;
  int err = oos_fix_hinted_page (thread_p, oos_vfid, vpid, page_ptr, fix);
  if (err != NO_ERROR || fix == OOS_HINT_GONE)
    {
      return err;
    }
  if (fix == OOS_HINT_BUSY)
    {
      result = OOS_REUSE_BUSY;
      return NO_ERROR;
    }

  oos_reclaim_drop_emptied (oos_vfid, vpid);
  if (fix == OOS_HINT_STALE || spage_number_of_records (page_ptr) != 0)
    {
      pgbuf_unfix_and_init (thread_p, page_ptr);
      return NO_ERROR;
    }

  if (spage_max_space_for_new_record (thread_p, page_ptr) < rec_length)
    {
      oos_reinit_empty_page (thread_p, page_ptr);
    }
  OOS_COUNTER_INC (reclaim_growth_reused_pages);
  oos_trace ("reusing empty page {volid=%d, pageid=%d} of file %d|%d", vpid.volid, vpid.pageid,
	     VFID_AS_ARGS (&oos_vfid));

  page_out = page_ptr;
  result = OOS_REUSE_TAKEN;
  return NO_ERROR;
}

/* Orders VPIDs by (volid, pageid). The growth lap compares its position to each page with it, so it must match the
 * ascending order in which the lap visits pages. */
static bool
oos_vpid_lt (const VPID &a, const VPID &b)
{
  return VPID_LT (&a, &b);
}

/*
 * oos_reclaim_is_interrupted_unlocked () - Check the transaction's interrupt with bestspace_mutex released, as the
 *   check reads the session. Caller holds bestspace_mutex and holds it again on return; the state it guards may
 *   have changed meanwhile.
 */
static bool
oos_reclaim_is_interrupted_unlocked (THREAD_ENTRY *thread_p)
{
  bool continue_checking = true;

  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
  bool interrupted = logtb_is_interrupted (thread_p, true, &continue_checking);
  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  return interrupted;
}

/*
 * oos_reclaim_wait_growth_locked () - Wait for a growth lock release, at most OOS_RECLAIM_GROWTH_WAIT_MSECS.
 *   Caller holds bestspace_mutex.
 *
 *   return: NO_ERROR on a wake-up or a timeout, ER_CSS_PTHREAD_COND_TIMEDWAIT on a failed wait (no error set)
 *   os_error(out): the error code of a failed wait, which pthread_cond_timedwait () returns instead of setting errno
 */
static int
oos_reclaim_wait_growth_locked (int &os_error)
{
  struct timeval now;
  struct timeval until_tv;
  struct timespec until;

  gettimeofday (&now, NULL);
  timeval_add_msec (&until_tv, &now, OOS_RECLAIM_GROWTH_WAIT_MSECS);
  timeval_to_timespec (&until, &until_tv);
#if defined(CUBRID_UNIT_TEST_ENABLED)
  oos_Test_reclaim_waiters.fetch_add (1, std::memory_order_relaxed);
#endif
  int wait_error = pthread_cond_timedwait (&oos_Reclaim_sweep_cond, &oos_Bestspace->bestspace_mutex, &until);
#if defined(CUBRID_UNIT_TEST_ENABLED)
  oos_Test_reclaim_waiters.fetch_sub (1, std::memory_order_relaxed);
#endif
  if (wait_error == 0 || wait_error == ETIMEDOUT)
    {
      return NO_ERROR;
    }
  os_error = wait_error;
  return ER_CSS_PTHREAD_COND_TIMEDWAIT;
}

/*
 * oos_reclaim_claim_growth () - Take the file's growth lock, waiting for another grower of the same
 *   file. The lock covers the reuse steps and the file_alloc after them, so no grower can reserve a
 *   sector between another grower's check and its allocation. Call it with no page latched.
 *
 *   The waiter checks for an interrupt (query cancel, query timeout, server shutdown) before each wait, and a
 *   wait ends after OOS_RECLAIM_GROWTH_WAIT_MSECS, because no one signals the condition variable for an
 *   interrupt. An interrupted waiter returns ER_INTERRUPTED without the lock and leaves the file's state to the
 *   grower that holds it. A thread that must not be interrupted (logtb_get_check_interrupt () is false) waits
 *   until the lock is released.
 *
 *   return: NO_ERROR, ER_INTERRUPTED, or the error of a failed wait
 *   claimed(out): false when the entry could not be created; the caller then grows without the gate
 */
static int
oos_reclaim_claim_growth (THREAD_ENTRY *thread_p, const VFID &oos_vfid, bool &claimed)
{
  int err = NO_ERROR;
  int os_error = 0;

  claimed = false;
  assert (oos_Bestspace != NULL);
  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  try
    {
      bool interrupt_checked = false;
      while (err == NO_ERROR)
	{
	  oos_reclaim_file_state &state = oos_Reclaim_states[oos_vfid];
	  if (!state.sweep_in_progress)
	    {
	      state.sweep_in_progress = true;
	      claimed = true;
	      break;
	    }

	  /* The lock may be released during the check, so look at the state again before the wait. */
	  if (!interrupt_checked && logtb_get_check_interrupt (thread_p))
	    {
	      interrupt_checked = true;
	      err = oos_reclaim_is_interrupted_unlocked (thread_p) ? ER_INTERRUPTED : NO_ERROR;
	      continue;
	    }
	  interrupt_checked = false;
	  err = oos_reclaim_wait_growth_locked (os_error);
	}
    }
  catch (std::bad_alloc &)
    {
      /* Entry not created — it still reads as unknown for the next growth. */
    }
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  /* Set the error without the mutex that every OOS file shares. */
  if (err == ER_INTERRUPTED)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
    }
  else if (err != NO_ERROR)
    {
      /* Set errno just before er_set_with_oserror () reads it, so that the unlock cannot change it. */
      errno = os_error;
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
    }
  return err;
}

static void
oos_reclaim_release_growth (const VFID &oos_vfid)
{
  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  oos_reclaim_release_sweep_locked (oos_vfid);
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

/*
 * oos_reclaim_check_emptied () - Try the members of the file's emptied-page set, including pages added while this
 *   runs, each at most once per growth. Stops at the first page taken.
 *
 *   Members are picked one at a time, in VPID order: the scan for the next one resumes after the last pick, so
 *   the busy or deallocated members that stay in the set are passed once, not once per pick, under the mutex
 *   all OOS files share. Pages added below the last pick while the mutex was released are reached by one wrap
 *   to the start of the set; a page added below a pick after the wrap waits for the next growth. A growth costs
 *   O(log n) per pick in a large set instead of a copy of it.
 */
static int
oos_reclaim_check_emptied (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &hdr_vpid, int rec_length,
			   cubmem::set<VPID, oos_vpid_order> &examined,
			   VPID &vpid_out, PAGE_PTR &page_out)
{
  page_out = NULL;
  VPID last_pick;
  VPID_SET_NULL (&last_pick);
  bool wrapped = false;
  while (true)
    {
      bool picked = false;
      VPID vpid;
      VPID_SET_NULL (&vpid);
      (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
      auto it = oos_Reclaim_states.find (oos_vfid);
      if (it != oos_Reclaim_states.end ())
	{
	  try
	    {
	      const cubmem::set<VPID, oos_vpid_order> &emptied =
		      it->second.emptied;
	      auto member = VPID_ISNULL (&last_pick) ? emptied.begin () : emptied.upper_bound (last_pick);
	      while (true)
		{
		  if (member == emptied.end ())
		    {
		      /* Before the first pick, the scan started at the beginning under this mutex hold, so it
		       * saw every member. */
		      if (wrapped || VPID_ISNULL (&last_pick))
			{
			  break;
			}
		      wrapped = true;
		      member = emptied.begin ();
		      continue;
		    }
		  if (examined.insert (*member).second)
		    {
		      vpid = *member;
		      picked = true;
		      break;
		    }
		  ++member;
		}
	    }
	  catch (std::bad_alloc &)
	    {
	      /* Pages not taken stay in the set; marking the file unknown makes the lap cover them. */
	      oos_reclaim_mark_unknown_locked (it->second);
	    }
	}
      pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

      if (!picked)
	{
	  return NO_ERROR;
	}
      last_pick = vpid;

      OOS_REUSE_RESULT result = OOS_REUSE_SKIPPED;
      OOS_COUNTER_INC (reclaim_growth_examined_pages);
      int err = oos_try_reuse_page (thread_p, oos_vfid, vpid, hdr_vpid, rec_length, page_out, result);
      if (err != NO_ERROR)
	{
	  return err;
	}
      if (result == OOS_REUSE_TAKEN)
	{
	  vpid_out = vpid;
	  return NO_ERROR;
	}
    }
}

/*
 * oos_next_data_page () - Find the first data page after a VPID in a sorted sector table.
 *
 *   return: false when the table holds no such page
 *   after(in): NULL finds the first page
 *   sector_index(in/out): the sector to search from. Start with 0, and reset it to 0 when after moves back.
 */
static bool
oos_next_data_page (const FILE_FTAB_COLLECTOR &collector, const VPID &after, int &sector_index, VPID &next)
{
  for (; sector_index < collector.nsects; sector_index++)
    {
      const FILE_PARTIAL_SECTOR &partsect = collector.partsect_ftab[sector_index];
      next.volid = partsect.vsid.volid;
      next.pageid = SECTOR_LAST_PAGEID (partsect.vsid.sectid);
      if (!VPID_ISNULL (&after) && !oos_vpid_lt (after, next))
	{
	  continue;
	}
      for (int bit = 0; bit < FILE_ALLOC_BITMAP_NBITS; bit++)
	{
	  next.pageid = SECTOR_FIRST_PAGEID (partsect.vsid.sectid) + bit;
	  if ((partsect.page_bitmap & (((FILE_ALLOC_BITMAP) 1) << bit)) != 0
	      && (VPID_ISNULL (&after) || oos_vpid_lt (after, next)))
	    {
	      return true;
	    }
	}
    }
  return false;
}

/*
 * oos_reclaim_lap_step () - Check the next pages of the lap, at most oos_Reclaim_lap_budget, and hand every empty page
 *   found to the emptied-page set.
 *
 *   The step proves a page empty under a READ latch and adds it to the set under that latch, then releases it:
 *   the set holds only its VPID, and the growth that picks it re-validates it under a WRITE latch. When the set
 *   is full, the step takes the next empty page itself and stops. The step also takes an empty page itself when
 *   this growth already found it busy in the set. Pages the step finds busy enter the set.
 *
 *   return: NO_ERROR or error code. ER_INTERRUPTED propagates.
 *   lap(in/out): advanced past every page the step finished, also on an error; the page that failed is checked again
 *   completed(out): true when the lap has covered the file
 */
static int
oos_reclaim_lap_step (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &hdr_vpid, int rec_length,
		      const cubmem::set<VPID, oos_vpid_order> &examined,
		      oos_reclaim_lap_state &lap, bool &completed,
		      VPID &vpid_out, PAGE_PTR &page_out)
{
  completed = false;
  page_out = NULL;

  FILE_FTAB_COLLECTOR collector = FILE_FTAB_COLLECTOR_INITIALIZER;
  int err = file_get_all_data_sectors (thread_p, &oos_vfid, &collector);
  if (err != NO_ERROR)
    {
      ASSERT_ERROR ();
      return err;
    }

  scope_exit collector_freer ([&] ()
  {
    if (collector.partsect_ftab != NULL)
      {
	db_private_free_and_init (thread_p, collector.partsect_ftab);
      }
  });

  /* Sort sectors, not expanded page IDs. FILE_PARTIAL_SECTOR intentionally starts with VSID,
   * so disk_compare_vsids can compare these entries directly. */
  if (collector.nsects > 1)
    {
      std::qsort (collector.partsect_ftab, collector.nsects, sizeof (*collector.partsect_ftab), disk_compare_vsids);
    }

  int n_checked = 0;
  int n_busy = 0;
  int n_harvested = 0;
  int sector_index = 0;
  while (page_out == NULL)
    {
      VPID vpid;
      const bool found = oos_next_data_page (collector, lap.position, sector_index, vpid);
      if (!found && !lap.wrapped && !VPID_ISNULL (&lap.origin))
	{
	  lap.wrapped = true;
	  VPID_SET_NULL (&lap.position);
	  sector_index = 0;
	  continue;
	}
      if (!found || (lap.wrapped && oos_vpid_lt (lap.origin, vpid)))
	{
	  completed = true;
	  break;
	}
      if (VPID_EQ (&vpid, &hdr_vpid))
	{
	  lap.position = vpid;
	  continue;
	}
      if (n_checked >= oos_Reclaim_lap_budget)
	{
	  break;
	}

      /* Pre-qualify under a READ latch, which the readers of a full page do not block. */
      n_checked++;
      OOS_COUNTER_INC (reclaim_growth_examined_pages);
      PAGE_PTR page_ptr = NULL;
      bool is_gone = false;
      err = oos_reclaim_fix_candidate (thread_p, vpid, PGBUF_LATCH_READ, page_ptr, is_gone);
      if (err != NO_ERROR)
	{
	  return err;
	}
      bool in_set = false;
      bool take_now = false;
      if (page_ptr != NULL)
	{
	  if (oos_page_is_empty (thread_p, page_ptr))
	    {
	      /* Under the latch that proves the page empty, so no insert refills it and leaves the set
	       * before the add. */
	      in_set = oos_reclaim_offer_emptied (oos_vfid, vpid);
	      take_now = !in_set || examined.count (vpid) != 0;
	      n_harvested += in_set ? 1 : 0;
	    }
	  pgbuf_unfix_and_init (thread_p, page_ptr);
	}
      else if (!is_gone)
	{
	  /* A latched page may be one a rollback is emptying (Work818); the set keeps it. */
	  oos_reclaim_add_emptied (oos_vfid, vpid);
	  n_busy++;
	}
      if (take_now)
	{
	  OOS_REUSE_RESULT result = OOS_REUSE_SKIPPED;
	  err = oos_try_reuse_page (thread_p, oos_vfid, vpid, hdr_vpid, rec_length, page_out, result);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  if (result == OOS_REUSE_TAKEN)
	    {
	      vpid_out = vpid;
	    }
	  else if (!in_set && result == OOS_REUSE_BUSY)
	    {
	      /* Maybe still empty, and not in the set. The lap passes the page now, so a set that is still full marks
	       * the file unknown. A skipped page is no loss: it is not an empty page of the file any more. */
	      oos_reclaim_add_emptied (oos_vfid, vpid);
	    }
	}
      lap.position = vpid;
    }

  oos_trace ("growth lap on file %d|%d: checked %d of %d page(s), %d handed to the set, %d busy, %s",
	     VFID_AS_ARGS (&oos_vfid), n_checked, collector.npages, n_harvested, n_busy,
	     completed ? "lap completed" : page_out != NULL ? "took a page" : "budget used up");
  return NO_ERROR;
}

/*
 * oos_reclaim_lap () - When the file is marked unknown, run one step of its lap, and then take a page from the
 *   emptied-page set. A known file costs no page fix.
 *
 *   A step checks at most oos_Reclaim_lap_budget pages whatever the file size (ADR-0012), and the next growth that
 *   finds the set drained resumes after the last page it finished. A file whose empty pages outnumber the set thus
 *   walks the file about once, not once per growth.
 *
 *   Only a lap that covered the file clears the unknown mark, and only when the set lost no page since the lap
 *   started. Otherwise the file stays unknown: the next growth continues the lap, or starts a new one.
 *
 *   return: NO_ERROR or error code. ER_INTERRUPTED propagates; on any error the file stays unknown, the lap keeps
 *   its progress, and unprocessed candidates stay in the set.
 */
static int
oos_reclaim_lap (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &hdr_vpid, int rec_length,
		 cubmem::set<VPID, oos_vpid_order> &examined,
		 VPID &vpid_out, PAGE_PTR &page_out)
{
  page_out = NULL;

  bool is_unknown = false;
  oos_reclaim_lap_state lap;
  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  auto state_it = oos_Reclaim_states.find (oos_vfid);
  if (state_it != oos_Reclaim_states.end () && state_it->second.unknown)
    {
      is_unknown = true;
      lap = state_it->second.lap;
      if (!lap.in_progress)
	{
	  lap.in_progress = true;
	  lap.wrapped = false;
	  lap.origin = lap.position;
	  state_it->second.lost_page = false;
	}
    }
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  if (!is_unknown)
    {
      return NO_ERROR;
    }

  OOS_COUNTER_INC (reclaim_growth_laps);
  bool completed = false;
  int err = oos_reclaim_lap_step (thread_p, oos_vfid, hdr_vpid, rec_length, examined, lap, completed, vpid_out,
				  page_out);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  state_it = oos_Reclaim_states.find (oos_vfid);
  /* An entry without the growth lock is not the one the step started from: it was erased and created again, and its
   * set does not hold the pages the step handed over. The check relies on no erase while a grower holds the lock:
   * another grower could claim an entry created again, and it would pass. A DROP or file_destroy () erases under the
   * class X lock, during rollback or recovery, or in cleanfiledb (where the file has no owner class and no
   * concurrent grower can access it), and the reset of every entry runs at shutdown. */
  if (state_it != oos_Reclaim_states.end () && state_it->second.sweep_in_progress)
    {
      lap.in_progress = !completed;
      state_it->second.lap = lap;
      if (completed && !state_it->second.lost_page)
	{
	  state_it->second.unknown = false;
	}
    }
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  if (err != NO_ERROR || page_out != NULL)
    {
      return err;
    }

  /* The pages the step handed over, a page that emptied behind it meanwhile, and one it found busy are in the set. */
  return oos_reclaim_check_emptied (thread_p, oos_vfid, hdr_vpid, rec_length, examined, vpid_out, page_out);
}


static int
oos_prepend_header (oos_buffer src, const OOS_RECORD_HEADER &oos_header, OOS_RECDES &oos_recdes)
{
  // Prepends the OOS header to user data, producing the on-page record.
  // Allocates a new data area for oos_recdes; caller must free it.

  const int src_len = static_cast<int> (src.size ());
  int err;
  err = recdes_allocate_data_area (&oos_recdes, src_len + OOS_RECORD_HEADER_SIZE);
  if (err != NO_ERROR)
    {
      oos_error ("recdes_allocate_data_area failed in oos_prepend_header");
      assert_release_error (er_errid () != NO_ERROR);
      return err;
    }

  oos_recdes.type = REC_HOME;
  oos_recdes.length = src_len + OOS_RECORD_HEADER_SIZE;
  /* OOS_RECORD_HEADER has 4 padding bytes (after next_chunk_oid) that this memcpy copies into the page and the WAL
   * redo image: zero a local copy first so they are deterministic (no stack bytes, byte-identical across HA nodes). */
  OOS_RECORD_HEADER clean_header;
  std::memset (&clean_header, 0, sizeof (clean_header));
  clean_header.total_data_length = oos_header.total_data_length;
  clean_header.chunk_index = oos_header.chunk_index;
  clean_header.next_chunk_oid = oos_header.next_chunk_oid;
  clean_header.next_chunk_stamp = oos_header.next_chunk_stamp;
  clean_header.identity_stamp = oos_header.identity_stamp;
  std::memcpy (oos_recdes.data, &clean_header, OOS_RECORD_HEADER_SIZE);
  if (src_len > 0)
    {
      /* A header-only record (an empty value's single chunk) has no payload to copy. */
      std::memcpy (oos_recdes.data + OOS_RECORD_HEADER_SIZE, src.data (), src.size ());
    }

  return NO_ERROR;
}

/* Publishes one inserted chain for replication: the head OOS OID and the identity stamp it was
 * created with, so the HA applier can rewrite both fields of the slave's stub (CBRD-26950). */
/* log_lsa is the RVOOS_INSERT of the head chunk, which the supplemental log of the DML points cdc and
 * flashback at. */
static void
oos_publish_oos_oid (THREAD_ENTRY *thread_p, const OID &oid, const LOG_LSA &identity_stamp, const LOG_LSA &log_lsa)
{
#if defined(CUBRID_UNIT_TEST_ENABLED)
  if (oos_Test_throw_bad_alloc_on_next_oid_publication.exchange (false, std::memory_order_relaxed))
    {
      throw std::bad_alloc ();
    }
#endif
  thread_p->oos_oids.push_back ({ oid, identity_stamp, false, log_lsa });
}

static void
oos_cleanup_insert_publication_state_on_error (THREAD_ENTRY *thread_p) noexcept
{
  thread_p->clear_oos_tracking ();

  const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  LOG_TDES *tdes = LOG_FIND_TDES (tran_index);
  if (tdes != NULL)
    {
      tdes->oos_insert_lsa_queue.clear ();
    }
}

int
oos_insert (THREAD_ENTRY *thread_p, const VFID &oos_vfid, oos_buffer src, OID &oid, LOG_LSA *identity_stamp_out)
{
  oos_debug ("arguments: oos_vfid={fileid=%d, volid=%d}, src.size=%zu",
	     oos_vfid.fileid, oos_vfid.volid, src.size ());
  int err = NO_ERROR;

  /* Guards the narrowing cast below against wrap-around from a corrupt caller. */
  if (src.data () == nullptr || src.size () == 0 || src.size () > (std::size_t) INT_MAX)
    {
      oos_error ("oos_insert rejected invalid src (data=%p, size=%zu)", src.data (), src.size ());
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_INVALID_ARGUMENT, 0);
      return ER_HEAP_OOS_INVALID_ARGUMENT;
    }

  const int src_len = static_cast<int> (src.size ());
  scope_exit cleanup_publication_on_error ([&] () noexcept
  {
    oos_cleanup_insert_publication_state_on_error (thread_p);
  });

  LOG_LSA identity_stamp = NULL_LSA;
  LOG_LSA log_lsa = NULL_LSA;

  try
    {
      if (src_len <= oos_get_max_chunk_size_within_page ())
	{
	  const OOS_RECORD_HEADER header{src_len, 0, OID_INITIALIZER, NULL_LSA, NULL_LSA};
	  err = oos_insert_within_page (thread_p, oos_vfid, src, header, oid, identity_stamp, log_lsa);
	}
      else
	{
	  err = oos_insert_across_pages (thread_p, oos_vfid, src, oid, identity_stamp, log_lsa);
	}

      if (err != NO_ERROR)
	{
	  return err;
	}

      oos_publish_oos_oid (thread_p, oid, identity_stamp, log_lsa);
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      MAX (sizeof (OID), sizeof (LOG_LSA)));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  cleanup_publication_on_error.release ();
  if (identity_stamp_out != NULL)
    {
      *identity_stamp_out = identity_stamp;
    }
  oos_debug ("inserted to oid={vol=%d,page=%d,slot=%d} identity_stamp=%lld|%d", OID_AS_ARGS (&oid),
	     LSA_AS_ARGS (&identity_stamp));
  return NO_ERROR;
}

/* Publishes the free space left on a page that oos_find_best_page returned, when the inserter leaves its scope on
 * any path: success, error or exception. The lookup withdrew the page's hints, so without this an insert that fails
 * would leave a reused page unhinted. Declare it after the auto_unfix_page_ptr that holds the page: it then runs
 * first and publishes while the page is still WRITE latched. All publishes of a page then happen under its latch and
 * land in the order of its changes, and the page is advertised only between this publish and the unfix. */
class oos_claimed_page_publisher
{
  public:
    oos_claimed_page_publisher (THREAD_ENTRY *thread_p, const VFID &vfid, const VPID &vpid,
				const auto_unfix_page_ptr &page)
      : m_thread_p (thread_p)
      , m_vfid (vfid)
      , m_vpid (vpid)
      , m_page (page)
    {
    }

    oos_claimed_page_publisher (const oos_claimed_page_publisher &) = delete;
    oos_claimed_page_publisher &operator= (const oos_claimed_page_publisher &) = delete;

    ~oos_claimed_page_publisher ()
    {
      if (m_page == nullptr)
	{
	  return;
	}
      /* spage_max_space_for_new_record is the measure the lookup checks. */
      const int freespace = spage_max_space_for_new_record (m_thread_p, m_page.get ());
      (void) oos_stats_add_bestspace (m_thread_p, &m_vfid, &m_vpid, freespace);
    }

  private:
    THREAD_ENTRY *m_thread_p;
    VFID m_vfid;
    VPID m_vpid;
    const auto_unfix_page_ptr &m_page;
};

static int
oos_insert_single_page_batch (THREAD_ENTRY *thread_p, const VFID &oos_vfid,
			      cubbase::span<oos_insert_request> requests,
			      int needed_space)
{
  int err = NO_ERROR;
  VPID vpid;

  auto auto_page_ptr = oos_find_best_page (thread_p, oos_vfid, needed_space, vpid);
  if (auto_page_ptr == nullptr)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  oos_claimed_page_publisher publish_on_exit (thread_p, oos_vfid, vpid, auto_page_ptr);
  PAGE_PTR page_ptr = auto_page_ptr.get ();
  /* Freshly allocated pages and fully emptied reused pages both give the batch a clean page. */
  const bool page_was_empty = (spage_number_of_records (page_ptr) == 0);

  for (std::size_t i = 0; i < requests.size (); i++)
    {
      oos_insert_request &request = requests[i];
      const int src_len = static_cast<int> (request.src.size ());
      const OOS_RECORD_HEADER header{src_len, 0, OID_INITIALIZER, NULL_LSA, NULL_LSA};
      OID oid;
      LOG_LSA identity_stamp = NULL_LSA;
      LOG_LSA log_lsa = NULL_LSA;

      err = oos_insert_record_in_fixed_page (thread_p, oos_vfid, page_ptr, vpid, request.src, header, oid,
					     identity_stamp, log_lsa);
      if (err != NO_ERROR)
	{
	  oos_reclaim_add_if_emptied (oos_vfid, vpid, page_ptr);
	  return err;
	}

      *request.oid_out = oid;
      if (request.identity_stamp_out != NULL)
	{
	  *request.identity_stamp_out = identity_stamp;
	}
      oos_publish_oos_oid (thread_p, oid, identity_stamp, log_lsa);
    }

  if (page_was_empty)
    {
      oos_reclaim_drop_emptied (oos_vfid, vpid);
    }

  OOS_COUNTER_INC (single_page_batch_count);
  OOS_COUNTER_ADD (insert_values_per_fixed_page, requests.size ());
  if (page_was_empty)
    {
      OOS_COUNTER_INC (insert_fresh_pages);
    }
  else
    {
      OOS_COUNTER_INC (insert_reused_pages);
    }

  return NO_ERROR;
}

int
oos_insert_many (THREAD_ENTRY *thread_p, const VFID &oos_vfid, cubbase::span<oos_insert_request> requests)
{
  OOS_COUNTER_INC (insert_many_calls);
  OOS_COUNTER_ADD (insert_many_requests, requests.size ());

  for (std::size_t i = 0; i < requests.size (); i++)
    {
      if (requests[i].src.data () == nullptr || requests[i].src.size () == 0
	  || requests[i].src.size () > (std::size_t) INT_MAX || requests[i].oid_out == NULL)
	{
	  oos_error ("oos_insert_many rejected invalid request %zu (data=%p, size=%zu, oid_out=%p)",
		     i, requests[i].src.data (), requests[i].src.size (), (void *) requests[i].oid_out);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_GENERIC_ERROR;
	}
    }

  scope_exit cleanup_publication_on_error ([&] () noexcept
  {
    oos_cleanup_insert_publication_state_on_error (thread_p);
  });

  try
    {
      const int max_chunk_size = oos_get_max_chunk_size_within_page ();
      const int page_capacity = DB_ALIGN_BELOW (spage_max_record_size (), OOS_ALIGNMENT);
      const auto required_space = [] (const oos_insert_request &request)
      {
	return DB_ALIGN (static_cast<int> (request.src.size ()) + OOS_RECORD_HEADER_SIZE, OOS_ALIGNMENT);
      };

      std::size_t pos = 0;
      std::size_t publication_count = 0;
      while (pos < requests.size ())
	{
	  int err;

#if defined(CUBRID_UNIT_TEST_ENABLED)
	  int fail_after = oos_Test_fail_insert_many_after_publications.load (std::memory_order_relaxed);
	  if (fail_after >= 0 && publication_count >= (std::size_t) fail_after
	      && oos_Test_fail_insert_many_after_publications.compare_exchange_strong (
		      fail_after, -1, std::memory_order_relaxed))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	      return ER_GENERIC_ERROR;
	    }
#endif

	  if (requests[pos].src.size () > (std::size_t) max_chunk_size)
	    {
	      OID oid;
	      LOG_LSA identity_stamp = NULL_LSA;
	      LOG_LSA log_lsa = NULL_LSA;
	      err = oos_insert_across_pages (thread_p, oos_vfid, requests[pos].src, oid, identity_stamp, log_lsa);
	      if (err == NO_ERROR)
		{
		  *requests[pos].oid_out = oid;
		  if (requests[pos].identity_stamp_out != NULL)
		    {
		      *requests[pos].identity_stamp_out = identity_stamp;
		    }
		  oos_publish_oos_oid (thread_p, oid, identity_stamp, log_lsa);
		  pos++;
		  publication_count++;
		}
	    }
	  else
	    {
	      /* Greedy batch: extend while the next single-chunk request still fits the same page. */
	      int needed_space = required_space (requests[pos]);
	      std::size_t batch_end = pos + 1;

	      assert (needed_space <= page_capacity);
	      while (batch_end < requests.size ()
		     && requests[batch_end].src.size () <= (std::size_t) max_chunk_size
		     && needed_space + (int) SPAGE_SLOT_SIZE + required_space (requests[batch_end]) <= page_capacity)
		{
		  needed_space += (int) SPAGE_SLOT_SIZE + required_space (requests[batch_end]);
		  batch_end++;
		}

	      const std::size_t batch_size = batch_end - pos;
	      err = oos_insert_single_page_batch (thread_p, oos_vfid, requests.subspan (pos, batch_size),
						  needed_space);
	      if (err == NO_ERROR)
		{
		  pos = batch_end;
		  publication_count += batch_size;
		}
	    }

	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	}
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      MAX (sizeof (OID), sizeof (LOG_LSA)));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  cleanup_publication_on_error.release ();
  return NO_ERROR;
}


//
// Multi-chunk OOS insert with replication boundary tracking:
//
//   Layout per multi-chunk record (chunks logged in reverse order: tail first, head last):
//     LOG_DUMMY_OOS_RECORD    <- boundary marker, does not carry data
//     RVOOS_INSERT (chunk N-1, tail)
//     ...
//     RVOOS_INSERT (chunk 1)
//     RVOOS_INSERT (chunk 0, head)    <- carries final next_chunk_oid chain
//
//   Per-transaction queue/vector invariant (for the slave applier to reassemble):
//     oos_insert_lsa_queue : [..., dummy_lsa, tail_chunk_lsa]
//     oos_oids             : [..., {oid_Null_oid, NULL_LSA}]   (boundary marker)
//
//   The public insert API pushes the real head-chunk OID after this function returns,
//   so the final pairing becomes oos_oids=[..., null, real_oid]
//   with queue=[..., dummy_lsa, tail_chunk_lsa]. The replication path then emits
//   one RVREPL_DUMMY_OOS_RECORD for the null OID (pops dummy_lsa) followed by one
//   RVREPL_OOS_INSERT for the real OID (pops tail_chunk_lsa). Intermediate
//   chunks are not enqueued; tdes->oos_suppress_insert_lsa_queueing suppresses the
//   auto-push in log_append_{undo,}redo_crumbs while this function runs.
//
static int
oos_insert_across_pages (THREAD_ENTRY *thread_p, const VFID &oos_vfid, oos_buffer src, OID &oid,
			 LOG_LSA &identity_stamp_out, LOG_LSA &log_lsa_out)
{
  int error_code = NO_ERROR;
  LOG_TDES *tdes = NULL;
  LOG_LSA dummy_lsa = NULL_LSA;
  LOG_LSA tail_chunk_lsa = NULL_LSA;
  bool track_repl = false;

  // split the payload to multiple chunks and insert them one by one
  const int max_chunk_size = oos_get_max_chunk_size_within_page ();
  const INT64 total_data_length = static_cast<INT64> (src.size ());
  /* Both expressions below are rewritten to avoid adding to total_data_length,
   * which can be near INT_MAX (entry-guard bound) and would signed-overflow. */
  assert (total_data_length > max_chunk_size - OOS_RECORD_HEADER_SIZE);

  int required_page_nums = static_cast<int> (total_data_length / max_chunk_size);
  if (total_data_length % max_chunk_size != 0)
    {
      ++required_page_nums;
    }
  assert (required_page_nums > 1);

  int total_inserted_length = 0;
  OID next_chunk_oid = OID_INITIALIZER; // the last chunk has null OID as next_chunk_oid
  LOG_LSA next_chunk_stamp = NULL_LSA;	// and a NULL stamp for it

  track_repl = oos_needs_repl_tracking (thread_p);
  if (track_repl)
    {
      const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
      tdes = LOG_FIND_TDES (tran_index);
      if (tdes == NULL)
	{
	  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
	  return ER_LOG_UNKNOWN_TRANINDEX;
	}

      log_append_empty_record (thread_p, LOG_DUMMY_OOS_RECORD, NULL);
      LSA_COPY (&dummy_lsa, &tdes->tail_lsa);

      tdes->oos_suppress_insert_lsa_queueing = true;
    }

  scope_exit clear_oos_repl_state ([&]()
  {
    if (track_repl && tdes != NULL)
      {
	tdes->oos_suppress_insert_lsa_queueing = false;
      }
  });

  // this loop inserts chunks in reverse order so that next_chunk_oid is always known
  for (int i = required_page_nums - 1; i >= 0; --i)
    {
      // subspan clamps count to the remaining size, so the tail chunk's shorter length is automatic.
      oos_buffer chunk = src.subspan (static_cast<std::size_t> (i * max_chunk_size),
				      static_cast<std::size_t> (max_chunk_size));
      total_inserted_length += static_cast<int> (chunk.size ());

      // Keep total_data_length in each chunk so the log applier can validate all pieces before reassembly.
      OOS_RECORD_HEADER header{total_data_length, i, next_chunk_oid, next_chunk_stamp, NULL_LSA};

      OID current_chunk_oid;
      LOG_LSA chunk_identity_stamp = NULL_LSA;
      LOG_LSA chunk_log_lsa = NULL_LSA;
      error_code = oos_insert_within_page (thread_p, oos_vfid, chunk, header, current_chunk_oid,
					   chunk_identity_stamp, chunk_log_lsa);
      if (error_code != NO_ERROR)
	{
	  oos_error ("could not insert chunk index=%d of length %zu.", i, chunk.size ());
	  assert_release_error (er_errid () != NO_ERROR);
	  // Partially inserted chunks are cleaned up when the caller aborts the transaction
	  // (individual undo records replay in reverse). The caller MUST NOT continue
	  // the transaction after this error.
	  return error_code;
	}

      if (track_repl && i == required_page_nums - 1)
	{
	  LSA_COPY (&tail_chunk_lsa, &tdes->tail_lsa);
	}

      next_chunk_oid = current_chunk_oid;
      next_chunk_stamp = chunk_identity_stamp;
      /* Chains are written tail first, so the loop ends at i == 0, the head chunk: this is the
       * value the owning stub must carry. Each chunk carries the LSA of its own page, so no
       * chain-wide value exists when the tail chunks are stamped. */
      identity_stamp_out = chunk_identity_stamp;
      /* The head chunk is logged last; the reader of the supplemental log follows the chain from it. */
      log_lsa_out = chunk_log_lsa;
    }
  assert (total_inserted_length == total_data_length);

  if (track_repl)
    {
      tdes->oos_insert_lsa_queue.push (dummy_lsa);
      tdes->oos_insert_lsa_queue.push (tail_chunk_lsa);
      thread_p->oos_oids.push_back ({ oid_Null_oid, NULL_LSA });
    }

  // update the out parameter 'oid' to give access to the first slot
  oid = next_chunk_oid;
  return NO_ERROR;
}

/*
 * oos_chain_max_chunk_payload () - usable payload bytes in one chain chunk.
 */
int
oos_chain_max_chunk_payload (void)
{
  return oos_get_max_chunk_size_within_page ();
}

/*
 * oos_chain_insert_begin () - start an incremental chain write.
 *
 * total_data_length (in) : payload byte count of the whole value, stamped into every chunk header.
 * index_count (in)       : the chunk indexes of the chain are below it; chunk_index is stamped from
 *                          index_count - 1 down to 0 as chunks arrive tail-first, skipping the indexes
 *                          oos_chain_insert_skip_to () leaves unused.
 */
void
oos_chain_insert_begin (const VFID &oos_vfid, INT64 total_data_length, int index_count,
			OOS_CHAIN_WRITER &writer)
{
  assert (index_count >= 1);

  writer.oos_vfid = oos_vfid;
  writer.total_data_length = total_data_length;
  writer.next_index = index_count - 1;
  OID_SET_NULL (&writer.next_chunk_oid);
  LSA_SET_NULL (&writer.next_chunk_stamp);
}

/* oos_chain_insert_chunk () - insert one chain chunk whose successor is next_chunk_oid; publish it for HA.
 * identity_stamp_out (optional) receives the chunk's identity stamp; for the head chunk it is the stub's. */
int
oos_chain_insert_chunk (THREAD_ENTRY *thread_p, const VFID &oos_vfid, oos_buffer chunk,
			INT64 total_data_length, int chunk_index, const OID &next_chunk_oid,
			const LOG_LSA &next_chunk_stamp, OID &oid, LOG_LSA *identity_stamp_out)
{
  /* the HA applier re-inserts master chunks here too: check only the payload bound, not uniform sizes */
  /* A zero-length payload is accepted only for a chain that is nothing but its head: an empty value
   * still needs one chunk so the heap record can point at a non-null OID.  Allowing it anywhere else
   * would let a cyclic next_chunk_oid stall a reader that never advances. */
  const bool header_only = (chunk.size () == 0 && chunk_index == 0 && OID_ISNULL (&next_chunk_oid));

  if (chunk_index < 0 || (chunk.data () == nullptr && !header_only) || (chunk.size () == 0 && !header_only)
      || chunk.size () > (std::size_t) oos_chain_max_chunk_payload ())
    {
      oos_error ("oos_chain_insert_chunk rejected chunk (index=%d, size=%zu)", chunk_index, chunk.size ());
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_INVALID_ARGUMENT, 0);
      return ER_HEAP_OOS_INVALID_ARGUMENT;
    }

  OOS_RECORD_HEADER header{total_data_length, chunk_index, next_chunk_oid, next_chunk_stamp, NULL_LSA};
  LOG_LSA identity_stamp = NULL_LSA;
  LOG_LSA log_lsa = NULL_LSA;

  int err = oos_insert_within_page (thread_p, oos_vfid, chunk, header, oid, identity_stamp, log_lsa);
  if (err != NO_ERROR)
    {
      oos_error ("oos_chain_insert_chunk failed at index=%d", chunk_index);
      /* Chunks already inserted are undone when the caller aborts the transaction. */
      return err;
    }

  try
    {
      oos_publish_oos_oid (thread_p, oid, identity_stamp, log_lsa);
    }
  catch (const std::bad_alloc &)
    {
      oos_cleanup_insert_publication_state_on_error (thread_p);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      MAX (sizeof (OID), sizeof (LOG_LSA)));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  if (identity_stamp_out != NULL)
    {
      *identity_stamp_out = identity_stamp;
    }
  return NO_ERROR;
}

/*
 * oos_chain_insert_next () - insert the next chunk of an incremental chain write.
 *
 *   Chunks arrive tail-first: writer.next_chunk_oid is the following chunk's OID (NULL for the tail, inserted first).
 *   Each chunk is published for replication like a standalone record, so the slave applies it immediately.
 */
int
oos_chain_insert_next (THREAD_ENTRY *thread_p, OOS_CHAIN_WRITER &writer, oos_buffer chunk, OID &oid,
		       LOG_LSA *identity_stamp_out)
{
  if (writer.next_index < 0)
    {
      oos_error ("oos_chain_insert_next called on a finished chain");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_INVALID_ARGUMENT, 0);
      return ER_HEAP_OOS_INVALID_ARGUMENT;
    }

  LOG_LSA identity_stamp = NULL_LSA;
  int err = oos_chain_insert_chunk (thread_p, writer.oos_vfid, chunk, writer.total_data_length,
				    writer.next_index, writer.next_chunk_oid, writer.next_chunk_stamp, oid,
				    &identity_stamp);
  if (err != NO_ERROR)
    {
      return err;
    }

  if (identity_stamp_out != NULL)
    {
      *identity_stamp_out = identity_stamp;
    }
  writer.next_chunk_oid = oid;
  writer.next_chunk_stamp = identity_stamp;
  writer.next_index--;
  return NO_ERROR;
}

int
oos_chain_read_chunk (THREAD_ENTRY *thread_p, const OID &oid, oos_buffer dest, int &payload_len,
		      OOS_RECORD_HEADER &header)
{
  payload_len = 0;

  /* The OID can come from a value in a heap record and may be stale or forged, so a deallocated or
   * non-OOS page must be rejected instead of tripping the dead-page assert. */
  PAGE_PTR page_ptr = NULL;
  int err = oos_fix_page_if_oos (thread_p, oid, PGBUF_LATCH_READ, page_ptr);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (page_ptr == NULL)
    {
      /* Not a live OOS page: a forged or stale locator OID. Reject cleanly rather than reading whatever
       * the slot happens to hold as a chunk header. Same guard as oos_read_pull (). */
      oos_error ("oos_chain_read_chunk: non-OOS page at oid={vol=%d,page=%d,slot=%d}", OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  scope_exit page_unfixer ([&]()
  {
    pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
  });

  OOS_RECDES oos_recdes;
  SCAN_CODE code = spage_get_record (thread_p, page_ptr, oid.slotid, &oos_recdes, PEEK);
  if (code != S_SUCCESS || oos_recdes.length < OOS_RECORD_HEADER_SIZE)
    {
      oos_error ("oos_chain_read_chunk: no usable record at oid={vol=%d,page=%d,slot=%d}", OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }

  std::memcpy (&header, oos_recdes.data, OOS_RECORD_HEADER_SIZE);
  payload_len = oos_recdes.length - OOS_RECORD_HEADER_SIZE;

  if (dest.size () == 0)
    {
      /* Header-only probe. */
      return NO_ERROR;
    }
  if (dest.data () == nullptr || dest.size () < (std::size_t) payload_len)
    {
      oos_error ("oos_chain_read_chunk: destination too small (dest=%zu, payload=%d)", dest.size (), payload_len);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_INVALID_ARGUMENT, 0);
      return ER_HEAP_OOS_INVALID_ARGUMENT;
    }
  if (payload_len > 0)
    {
      std::memcpy (dest.data (), oos_recdes.data + OOS_RECORD_HEADER_SIZE, (std::size_t) payload_len);
    }
  return NO_ERROR;
}

int
oos_chain_insert_skip_to (OOS_CHAIN_WRITER &writer, int chunk_index)
{
  if (chunk_index < 0 || chunk_index > writer.next_index)
    {
      oos_error ("oos_chain_insert_skip_to: index %d is not at or below the next index %d", chunk_index,
		 writer.next_index);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_INVALID_ARGUMENT, 0);
      return ER_HEAP_OOS_INVALID_ARGUMENT;
    }
  writer.next_index = chunk_index;
  return NO_ERROR;
}

bool
oos_chain_insert_is_head_next (const OOS_CHAIN_WRITER &writer)
{
  return writer.next_index == 0;
}

bool
oos_chain_insert_done (const OOS_CHAIN_WRITER &writer)
{
  return writer.next_index < 0;
}


static int
oos_insert_record_in_fixed_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, PAGE_PTR page_ptr,
				 const VPID &vpid, oos_buffer src, const OOS_RECORD_HEADER &header, OID &oid,
				 LOG_LSA &identity_stamp_out, LOG_LSA &log_lsa_out)
{
  /* Issue the chunk's identity stamp (CBRD-26950): the page LSA read under the write latch the
   * caller already holds and keeps through the slotted-page insert and this chunk's own log append
   * below, so it is the page LSA immediately before this chunk's logging.
   *
   * Invariant 1: the stamp is the page LSA BEFORE this chunk's log append. Redo cannot learn the
   * LSA of the record it is replaying, but the stamp is part of the logged chunk image, so redo
   * (and the undo of a later delete) restores exactly what was written.
   *
   * Invariant 2, and it holds only while logging is enabled: at least one logged page operation
   * separates two incarnations of one slot. The first occupant's own logged insert already advances
   * the page LSA past its stamp, and page LSAs never regress in normal operation, so a later
   * occupant of the same slot always carries a different stamp. Today every chunk insert and every
   * chunk delete is its own log record, including batch inserts; a future optimization that merges
   * several inserts into one log record must preserve this. With logging disabled the append is
   * skipped and leaves the page LSA where it was, so two incarnations of one slot can carry the same
   * stamp; the accepted policy keeps documented no-logging bulk loads working and states the
   * precondition instead of rejecting the write, so a caller must not rely on stamp-based
   * stale-reference discrimination in that mode. Actual logging state is log_is_no_logging(), which
   * SA loaddb --no-logging turns on after startup, so the startup parameter does not answer it.
   *
   * Invariant 3: NULL is an ordinary stamp value with no special handling. Two offline utilities set
   * page LSAs to NULL and restart the LSA space: log re-creation (log_recreate) and copydb, on the copy
   * (logpb_copy_volume). Neither carries a pending reclamation request into the new LSA space. Log
   * re-creation discards the log without restart recovery, so the reclaim postpones and vacuum
   * notifications still pending in it are lost, and their chains leak. copydb copies only after the
   * restart recovery of the source ran its postpones and, unless vacuum is disabled, its stand-alone
   * vacuum consumed every notification (xboot_copy). Across the reset, Invariant 2 can fail only by a
   * coincidence: a chunk inserted after the reset into the slot of a chunk stamped before it carries
   * the old chunk's stamp only if the record that last changed the page in the new log has exactly
   * that LSA, and a rerun of a reclaim of the old chunk would then delete the new one. */
  OOS_RECORD_HEADER stamped_header = header;
  stamped_header.identity_stamp = *pgbuf_get_lsa (page_ptr);

  cubmem::stack_block<IO_MAX_PAGE_SIZE> chunk_buf;
  const std::size_t total_len = src.size () + (std::size_t) OOS_RECORD_HEADER_SIZE;
  OOS_RECDES oos_recdes{};
  bool heap_owned = false;

  if (total_len <= chunk_buf.SIZE)
    {
      oos_recdes.area_size = static_cast<int> (chunk_buf.SIZE);
      oos_recdes.length = static_cast<int> (total_len);
      oos_recdes.type = REC_HOME;
      oos_recdes.data = chunk_buf.get_ptr ();
      /* as in oos_prepend_header: zero the header padding so the page and WAL bytes are deterministic */
      OOS_RECORD_HEADER clean_header;
      std::memset (&clean_header, 0, sizeof (clean_header));
      clean_header.total_data_length = stamped_header.total_data_length;
      clean_header.chunk_index = stamped_header.chunk_index;
      clean_header.next_chunk_oid = stamped_header.next_chunk_oid;
      clean_header.next_chunk_stamp = stamped_header.next_chunk_stamp;
      clean_header.identity_stamp = stamped_header.identity_stamp;
      std::memcpy (oos_recdes.data, &clean_header, OOS_RECORD_HEADER_SIZE);
      if (src.size () > 0)
	{
	  /* A header-only record (an empty value's single chunk) has no payload to copy. */
	  std::memcpy (oos_recdes.data + OOS_RECORD_HEADER_SIZE, src.data (), src.size ());
	}
    }
  else
    {
      int err = oos_prepend_header (src, stamped_header, oos_recdes);
      if (err != NO_ERROR)
	{
	  oos_error ("oos_prepend_header failed");
	  return err;
	}
      heap_owned = true;
    }

  scope_exit defer_oos_recdes_free ([&]()
  {
    if (heap_owned)
      {
	recdes_free_data_area (&oos_recdes);
      }
  });

  PGSLOTID slotid = NULL_SLOTID;
  int sp_status = spage_insert (thread_p, page_ptr, &oos_recdes, &slotid);
  if (sp_status != SP_SUCCESS)
    {
      oos_error ("spage_insert failed with status %d", sp_status);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  assert (slotid != NULL_SLOTID);

  oid.pageid = vpid.pageid;
  oid.slotid = slotid;
  oid.volid = vpid.volid;

  oos_log_insert_physical (thread_p, page_ptr, const_cast<VFID *> (&oos_vfid), &oid, &oos_recdes);
  identity_stamp_out = stamped_header.identity_stamp;
  /* The append above is this transaction's last log record unless logging is off, which leaves no record. */
  log_lsa_out = log_is_no_logging () ? NULL_LSA : *logtb_find_current_tran_lsa (thread_p);
  return NO_ERROR;
}

static int
oos_insert_within_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, oos_buffer src,
			const OOS_RECORD_HEADER &header,
			OID &oid, LOG_LSA &identity_stamp_out, LOG_LSA &log_lsa_out)
{
  int err = NO_ERROR;
  VPID vpid;

  const int src_len = static_cast<int> (src.size ());
  assert (src_len <= oos_get_max_chunk_size_within_page ());

  int required_length = src_len + OOS_RECORD_HEADER_SIZE;

  assert (required_length <= DB_ALIGN_BELOW (spage_max_record_size (), OOS_ALIGNMENT));

  auto auto_page_ptr = oos_find_best_page (thread_p, oos_vfid, required_length, vpid);
  if (auto_page_ptr == nullptr)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }
  oos_claimed_page_publisher publish_on_exit (thread_p, oos_vfid, vpid, auto_page_ptr);
  PAGE_PTR page_ptr = auto_page_ptr.get ();
  const bool page_was_empty = (spage_number_of_records (page_ptr) == 0);
  err = oos_insert_record_in_fixed_page (thread_p, oos_vfid, page_ptr, vpid, src, header, oid, identity_stamp_out,
					 log_lsa_out);
  if (err != NO_ERROR)
    {
      oos_reclaim_add_if_emptied (oos_vfid, vpid, page_ptr);
      return err;
    }
  if (page_was_empty)
    {
      oos_reclaim_drop_emptied (oos_vfid, vpid);
    }

  return NO_ERROR;
}



/* pgbuf_fix_if_not_deallocated during the analysis and redo phases of restart recovery, where
 * log_recovery_finish_all_postpone reruns the reclaims of committed intents. In these phases
 * pgbuf_fix_if_not_deallocated reports every failed fix as a deallocated page, with the error of the fix still set.
 * A page that cannot be read from its volume is not deallocated: its chunks are still on it. Its ER_IO_READ is
 * returned, so the reclaim reports the chain it leaves (oos_reclaim_skip_if_permanent) instead of skipping it
 * as gone without a word, or deleting the chunks before the unreadable one and leaving the rest unlinked
 * (CBRD-29065). Any other failed fix stays a deallocated page, and its error is dropped. */
static int
oos_fix_page_if_not_deallocated_in_redo (THREAD_ENTRY *thread_p, const VPID &vpid, PGBUF_LATCH_MODE latch_mode,
    PAGE_PTR &page_out)
{
  /* Read the error of this fix alone: an error an earlier step left set must not make a deallocated page look
   * unreadable. */
  er_stack_push ();
  int error = pgbuf_fix_if_not_deallocated (thread_p, &vpid, latch_mode, PGBUF_UNCONDITIONAL_LATCH, &page_out);
  if (error == NO_ERROR && page_out == NULL && er_errid () == ER_IO_READ)
    {
      error = ER_IO_READ;
    }
  if (error != NO_ERROR)
    {
      er_stack_pop_and_keep_error ();
      return error;
    }
  er_stack_pop ();
  return NO_ERROR;
}

/* Fixes the page an OOS OID names, for a read, a delete or a probe, and decides under the latch
 * whether that page can still hold the chunk the OID was issued for (CBRD-26950). An OOS OID is a
 * physical address, so since it was issued the page may have been deallocated, or it may have begun
 * a new page incarnation for another purpose and no longer be a slotted OOS page at all (the file
 * manager, for one, grows its own partial-sector table into a freed page of the same file). Both
 * are reported as page_out == NULL with NO_ERROR and nothing latched, so the caller can treat the
 * target as stale; the page type is checked BEFORE any slotted-page interpretation because the bytes
 * of a retyped page are not a slotted-page header. Only a live OOS page is returned latched; the
 * caller then inspects the slot and, for a chain head, the stamp. Operational failures (I/O,
 * interrupt) are propagated with their error set, also during restart recovery
 * (oos_fix_page_if_not_deallocated_in_redo).
 * The deallocation-tolerant fix first proves the page's sector is still reserved, which is what
 * keeps the debug page-validation level from failing the fetch of a page whose sector was released;
 * after restart recovery disk_manager satisfies that check from an in-memory sector-allocation
 * bitmap cache with zero extra page fixes. */
static int
oos_fix_page_if_oos (THREAD_ENTRY *thread_p, const OID &oid, PGBUF_LATCH_MODE latch_mode, PAGE_PTR &page_out)
{
  VPID vpid = {oid.pageid, oid.volid};

  page_out = NULL;
  int error;
  if (log_is_in_crash_recovery_and_not_yet_completes_redo ())
    {
      error = oos_fix_page_if_not_deallocated_in_redo (thread_p, vpid, latch_mode, page_out);
    }
  else
    {
      error = pgbuf_fix_if_not_deallocated (thread_p, &vpid, latch_mode, PGBUF_UNCONDITIONAL_LATCH, &page_out);
    }
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      oos_error ("pgbuf_fix_if_not_deallocated failed at oid={vol=%d,page=%d,slot=%d}", OID_AS_ARGS (&oid));
      return error;
    }
  if (page_out == NULL)
    {
      oos_debug ("page deallocated at oid={vol=%d,page=%d,slot=%d}", OID_AS_ARGS (&oid));
      return NO_ERROR;
    }

  const PAGE_TYPE ptype = pgbuf_get_page_ptype (thread_p, page_out);
  if (ptype != PAGE_OOS)
    {
      oos_debug ("page is no longer an OOS page (ptype=%d) at oid={vol=%d,page=%d,slot=%d}", (int) ptype,
		 OID_AS_ARGS (&oid));
      pgbuf_unfix_and_init (thread_p, page_out);
      return NO_ERROR;
    }
  return NO_ERROR;
}


/* Log hint that tells a stale caller reference (chunk 0) from a stale continuation link (chunk 1 and
 * later). The second is the expected outcome of a reader that overlaps a tail-first reclaim of the
 * chain (CBRD-27981), not on-disk corruption, although both fail with ER_HEAP_OOS_CORRUPTED_RECORD. */
static const char *
oos_stale_read_hint (int chunk_index)
{
  return chunk_index == 0 ? "stale reference" : "stale continuation link, the chain may be under a concurrent reclaim";
}


/* Reports a read through a stale reference or link whose chunk page is gone: deallocated, or no
 * longer an OOS page. The owning record's OOS metadata disagrees with storage, so both read APIs fail
 * with ER_HEAP_OOS_CORRUPTED_RECORD, the same error a stale slot or stamp produces (CBRD-26950). */
static int
oos_stale_page_read_error (const OID &oid, int chunk_index)
{
  oos_error ("OOS read: page of chunk %d deallocated or no longer an OOS page (%s) at"
	     " oid={vol=%d,page=%d,slot=%d}", chunk_index, oos_stale_read_hint (chunk_index), OID_AS_ARGS (&oid));
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
  return ER_HEAP_OOS_CORRUPTED_RECORD;
}


/* Reads one chunk from an already-fixed OOS page: copies the chain header to header_out and appends
 * the chunk payload to writer. expected names the chunk the read is looking for: for the head chunk,
 * the caller's reference; for a continuation chunk, the previous chunk's link (its next-chunk OID
 * and next-chunk stamp). The chunk checks run on the header BEFORE the payload is copied, so a stale
 * reference, a link into a reclaimed or reused slot, or a malformed chunk never delivers a byte of
 * the current occupant into the caller's buffer (CBRD-26950, CBRD-27981). */
static int
oos_read_chunk_in_page (THREAD_ENTRY *thread_p, PAGE_PTR page_ptr, const oos_chain_ref &expected,
			int expected_index, INT64 expected_length, cubbase::byte_span_writer &writer,
			OOS_RECORD_HEADER &header_out)
{
  const OID &oid = expected.head_oid;
  OOS_RECDES oos_recdes;
  SCAN_CODE code = spage_get_record (thread_p, page_ptr, oid.slotid, &oos_recdes, PEEK);
  if (code == S_DOESNT_EXIST)
    {
      /* No record occupies the slot the reference or chain link names: a stale reference whose chunk
       * was reclaimed, a continuation chunk that a concurrent reclaimer already deleted, or a broken
       * link. Either way the owning record's OOS metadata disagrees with storage. Reported, never
       * asserted: a stale reference is a legal input here. */
      oos_error ("OOS slot of chunk %d holds no record (%s) at oid={vol=%d,page=%d,slot=%d}", expected_index,
		 oos_stale_read_hint (expected_index), OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  if (code != S_SUCCESS)
    {
      oos_error ("spage_get_record failed (code=%d) at oid={vol=%d,page=%d,slot=%d}", (int) code, OID_AS_ARGS (&oid));
      /* Some SCAN_CODE failures leave er_errid()==NO_ERROR; ensure caller observes an error. */
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	}
      return er_errid ();
    }

  /* Every OOS slot carries at least the chain header; shorter is on-disk corruption. A reader that
   * overlaps a reclaim cannot meet it: the page type was checked under the latch, and every record of
   * an OOS page (a chunk, or the header page's stats record) is longer than a chain header. So unlike
   * the identity, position and length checks below, which a stale link legally fails, it is asserted. */
  assert (oos_recdes.length >= OOS_RECORD_HEADER_SIZE);
  if (oos_recdes.length < OOS_RECORD_HEADER_SIZE)
    {
      oos_error ("OOS slot smaller than header (len=%d) at oid={vol=%d,page=%d,slot=%d}",
		 oos_recdes.length, OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }

  std::memcpy (&header_out, oos_recdes.data, OOS_RECORD_HEADER_SIZE);

  /* The head is always read into a fresh writer whose capacity is the caller's inline length; a
   * partially written writer here would silently change what the length check means. */
  assert (expected_index != 0 || writer.written () == 0);
  int err = oos_check_chunk_header (header_out, expected, expected_index, expected_length);
  if (err != NO_ERROR)
    {
      return err;
    }

  const int payload_len = oos_recdes.length - OOS_RECORD_HEADER_SIZE;
  if (!writer.append (oos_recdes.data + OOS_RECORD_HEADER_SIZE, static_cast<std::size_t> (payload_len)))
    {
      oos_error ("OOS chunk overflows caller buffer (payload=%d, remaining=%zu) at oid={vol=%d,page=%d,slot=%d}",
		 payload_len, writer.remaining (), OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  return NO_ERROR;
}



/* Fixes the page of a continuation chunk and reads it. The head stamp does not prove that the rest of
 * the chain is still there: the reclaimer deletes a chain from the tail and the head last
 * (ADR-0008), and a reader that holds no heap page latch, instance lock or MVCC snapshot ordering
 * against the reclaim can overlap it (CBRD-27981). Such a reader can pass the head check and then
 * meet a continuation slot that the reclaimer already freed, that another chain reused, or a page
 * that was reclaimed. So a continuation is checked like the head: its page is fixed with the
 * deallocation-tolerant fix and its type checked before it is read as a slotted page, and the chunk
 * must carry the stamp stored in the previous chunk's link, the same link check the reclaimer makes.
 * Every such mismatch fails with ER_HEAP_OOS_CORRUPTED_RECORD before any payload byte is copied. */
static int
oos_read_within_page (THREAD_ENTRY *thread_p, const oos_chain_ref &expected, int expected_index,
		      INT64 expected_length, cubbase::byte_span_writer &writer, OOS_RECORD_HEADER &header_out)
{
  PAGE_PTR page_ptr = NULL;
  int err = oos_fix_page_if_oos (thread_p, expected.head_oid, PGBUF_LATCH_READ, page_ptr);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (page_ptr == NULL)
    {
      return oos_stale_page_read_error (expected.head_oid, expected_index);
    }
  scope_exit page_unfixer ([&]()
  {
    pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
  });

  return oos_read_chunk_in_page (thread_p, page_ptr, expected, expected_index, expected_length, writer, header_out);
}


/* Reads the continuation chunks of a chain, starting at the link the head chunk carries. */
static int
oos_read_across_pages (THREAD_ENTRY *thread_p, const oos_chain_ref &next_ref,
		       INT64 total_data_length, cubbase::byte_span_writer &writer)
{
  int idx = 1;
  oos_chain_ref current = next_ref;
  while (!OID_ISNULL (&current.head_oid))
    {
      OOS_RECORD_HEADER header;
      const std::size_t before = writer.written ();

      /* chunk_index must increment from 1 and total_data_length must match the head. */
      int err = oos_read_within_page (thread_p, current, idx, total_data_length, writer, header);
      if (err != NO_ERROR)
	{
	  return err;
	}

      /* A 0-byte chunk would let a cyclic next_chunk_oid loop forever. */
      if (writer.written () == before)
	{
	  oos_error ("OOS empty chunk at idx=%d, oid={vol=%d,page=%d,slot=%d}", idx, OID_AS_ARGS (&current.head_oid));
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	  return ER_HEAP_OOS_CORRUPTED_RECORD;
	}

      current.head_oid = header.next_chunk_oid;
      current.identity_stamp = header.next_chunk_stamp;
      idx++;
    }
  return NO_ERROR;
}



/* Chunk validation shared by oos_read and oos_read_many for the head and every continuation chunk,
 * run on the header BEFORE any payload is copied (CBRD-26950, CBRD-27981). Identity comes first: only
 * when the chunk carries the stamp the caller's reference (for the head) or the previous chunk's link
 * (for a continuation) was created with may the occupant's other properties be read as properties of
 * the expected chunk. A different stamp means the slot has begun a new slot incarnation, and whatever
 * occupies it now (its chunk index, its length) says nothing about this reference. With identity
 * proven, the chunk must sit at the expected position of the chain (a continuation chunk where a head
 * is expected means a malformed reference) and its full length must agree with the caller's inline
 * length. Nothing here is asserted: a stale reference, and a link into a chain that a concurrent
 * reclaimer is deleting, are legal inputs, and an equal stamp does not prove the reference is
 * well-formed (no-logging operation can repeat stamps), so every mismatch is reported as
 * ER_HEAP_OOS_CORRUPTED_RECORD. */
static int
oos_check_chunk_header (const OOS_RECORD_HEADER &header, const oos_chain_ref &expected, int expected_index,
			INT64 expected_length)
{
  const OID &oid = expected.head_oid;

  /* NULL is an ordinary stamp value and is compared like any other. */
  if (!LSA_EQ (&header.identity_stamp, &expected.identity_stamp))
    {
      oos_error ("OOS identity stamp mismatch at chunk %d (%s): expected=%lld|%d chunk=%lld|%d"
		 " at oid={vol=%d,page=%d,slot=%d}", expected_index, oos_stale_read_hint (expected_index),
		 LSA_AS_ARGS (&expected.identity_stamp), LSA_AS_ARGS (&header.identity_stamp), OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }

  if (header.chunk_index != expected_index)
    {
      oos_error ("OOS chunk index mismatch: expected %d, chunk_index=%d at oid={vol=%d,page=%d,slot=%d}",
		 expected_index, header.chunk_index, OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }

  if (header.total_data_length != expected_length)
    {
      oos_error ("OOS length mismatch at chunk %d: caller=%lld header=%lld at oid={vol=%d,page=%d,slot=%d}",
		 expected_index, (long long) expected_length, (long long) header.total_data_length, OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  return NO_ERROR;
}



/* Adds one OOS value read to the thread's oos_read_stats while the thread traces, so SQL trace can show the share
 * of a scan's fetch, ioread and time that went to OOS values. Costs nothing when the session does not trace. */
class oos_read_trace_scope
{
  public:
    explicit oos_read_trace_scope (THREAD_ENTRY *thread_p)
      : m_thread_p (thread_p != NULL && thread_is_on_trace (thread_p) ? thread_p : NULL)
    {
      if (m_thread_p != NULL)
	{
	  m_fetches = perfmon_get_from_statistic (m_thread_p, PSTAT_PB_NUM_FETCHES);
	  m_ioreads = perfmon_get_from_statistic (m_thread_p, PSTAT_PB_NUM_IOREADS);
	  tsc_getticks (&m_start_tick);
	}
    }

    ~oos_read_trace_scope ()
    {
      if (m_thread_p != NULL)
	{
	  TSC_TICKS end_tick;
	  TSCTIMEVAL tv_diff;
	  OOS_READ_STATS &stats = m_thread_p->oos_read_stats;

	  tsc_getticks (&end_tick);
	  tsc_elapsed_time_usec (&tv_diff, end_tick, m_start_tick);
	  TSC_ADD_TIMEVAL (stats.elapsed, tv_diff);
	  stats.fetches += perfmon_get_from_statistic (m_thread_p, PSTAT_PB_NUM_FETCHES) - m_fetches;
	  stats.ioreads += perfmon_get_from_statistic (m_thread_p, PSTAT_PB_NUM_IOREADS) - m_ioreads;
	}
    }

    oos_read_trace_scope (const oos_read_trace_scope &) = delete;
    oos_read_trace_scope &operator= (const oos_read_trace_scope &) = delete;

  private:
    THREAD_ENTRY *m_thread_p;
    UINT64 m_fetches = 0;
    UINT64 m_ioreads = 0;
    TSC_TICKS m_start_tick = {};
};


/* Reads the chain ref names into dest. The head page and every continuation page go through
 * oos_fix_page_if_oos, so a reference or link whose page was deallocated or retyped fails with
 * ER_HEAP_OOS_CORRUPTED_RECORD instead of tripping the page buffer's dead-page assertion; a missing
 * slot, a stamp mismatch (against ref for the head, against the previous chunk's link for a
 * continuation), a chunk out of position and a length mismatch fail the same way inside the chunk
 * read, before any byte of that chunk is copied. dest.size() is cross-validated against every chunk
 * header's total_data_length, and byte_span_writer guards each chunk against payload overflow
 * inside the loop. On an error, dest may hold the payload of the chunks read before the failing one:
 * bytes of the chain ref names, never bytes of another chain. */
int
oos_read (THREAD_ENTRY *thread_p, const oos_chain_ref &ref, oos_buffer dest)
{
  assert (dest.data () != nullptr && dest.size () > 0);

  oos_read_trace_scope trace_scope (thread_p);
  const OID &oid = ref.head_oid;
  const INT64 expected_length = static_cast<INT64> (dest.size ());

  cubbase::byte_span_writer writer (dest);
  OOS_RECORD_HEADER first_header;

  PAGE_PTR page_ptr = NULL;
  int err = oos_fix_page_if_oos (thread_p, oid, PGBUF_LATCH_READ, page_ptr);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (page_ptr == NULL)
    {
      return oos_stale_page_read_error (oid, 0);
    }
  {
    scope_exit page_unfixer ([&]()
    {
      pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
    });
    err = oos_read_chunk_in_page (thread_p, page_ptr, ref, 0, expected_length, writer, first_header);
  }
  if (err != NO_ERROR)
    {
      return err;
    }

  if (!OID_ISNULL (&first_header.next_chunk_oid))
    {
      const oos_chain_ref next_ref = { first_header.next_chunk_oid, first_header.next_chunk_stamp };
      err = oos_read_across_pages (thread_p, next_ref, expected_length, writer);
      if (err != NO_ERROR)
	{
	  return err;
	}
    }

  if (!writer.full ())
    {
      oos_error ("OOS final length mismatch: written=%zu expected=%lld at oid={vol=%d,page=%d,slot=%d}",
		 writer.written (), (long long) expected_length, OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  return NO_ERROR;
}

namespace
{
  struct oos_read_continuation
  {
    oos_read_request *request;
    oos_chain_ref next_ref;	/* the head chunk's link: next-chunk OID and next-chunk stamp */
    std::size_t head_payload_size;
  };

  template <typename DoneTracker, typename ContList>
  inline int
  oos_read_many_impl (THREAD_ENTRY *thread_p, cubbase::span<oos_read_request> requests, DoneTracker &done,
		      ContList &continuations)
  {
    for (std::size_t i = 0; i < requests.size (); i++)
      {
	if (done.is_done (i))
	  {
	    continue;
	  }

	VPID vpid = { requests[i].ref.head_oid.pageid, requests[i].ref.head_oid.volid };
	continuations.clear ();

	{
	  PAGE_PTR page_ptr = NULL;
	  int fix_err = oos_fix_page_if_oos (thread_p, requests[i].ref.head_oid, PGBUF_LATCH_READ, page_ptr);
	  if (fix_err != NO_ERROR)
	    {
	      return fix_err;
	    }
	  if (page_ptr == nullptr)
	    {
	      return oos_stale_page_read_error (requests[i].ref.head_oid, 0);
	    }
	  scope_exit page_unfixer ([&]()
	  {
	    pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
	  });

	  OOS_COUNTER_INC (read_many_grouped_head_pages);

	  /* Resolve every request whose head chunk lives on this fixed page. */
	  for (std::size_t j = i; j < requests.size (); j++)
	    {
	      const VPID request_vpid = { requests[j].ref.head_oid.pageid, requests[j].ref.head_oid.volid };
	      if (done.is_done (j) || !VPID_EQ (&request_vpid, &vpid))
		{
		  continue;
		}
	      done.mark_done (j);
	      OOS_COUNTER_INC (read_values_per_fixed_page);

	      cubbase::byte_span_writer writer (requests[j].dest);
	      OOS_RECORD_HEADER header;

	      int err = oos_read_chunk_in_page (thread_p, page_ptr, requests[j].ref, 0,
						static_cast<INT64> (requests[j].dest.size ()), writer, header);
	      if (err != NO_ERROR)
		{
		  return err;
		}

	      if (!OID_ISNULL (&header.next_chunk_oid))
		{
		  continuations.push_back ({ &requests[j], { header.next_chunk_oid, header.next_chunk_stamp },
					     writer.written () });
		}
	      else if (!writer.full ())
		{
		  oos_error ("OOS final length mismatch: written=%zu expected=%zu at oid={vol=%d,page=%d,slot=%d}",
			     writer.written (), requests[j].dest.size (), OID_AS_ARGS (&requests[j].ref.head_oid));
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
		  return ER_HEAP_OOS_CORRUPTED_RECORD;
		}
	    }
	}

	for (const oos_read_continuation &continuation : continuations.span ())
	  {
	    oos_read_request &request = *continuation.request;
	    cubbase::byte_span_writer writer (request.dest.subspan (continuation.head_payload_size));

	    int err = oos_read_across_pages (thread_p, continuation.next_ref,
					     static_cast<INT64> (request.dest.size ()), writer);
	    if (err != NO_ERROR)
	      {
		return err;
	      }

	    if (!writer.full ())
	      {
		oos_error ("OOS final continuation length mismatch: written=%zu expected_remaining=%zu"
			   " at oid={vol=%d,page=%d,slot=%d}",
			   writer.written (), request.dest.size () - continuation.head_payload_size,
			   OID_AS_ARGS (&request.ref.head_oid));
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
		return ER_HEAP_OOS_CORRUPTED_RECORD;
	      }
	  }
      }

    return NO_ERROR;
  }

  constexpr std::size_t OOS_READ_MANY_SMALL_CAP = 8;

  struct oos_small_done
  {
    std::uint8_t mask = 0;
    bool is_done (std::size_t idx) const
    {
      return (mask & (std::uint8_t) (1u << idx)) != 0;
    }
    void mark_done (std::size_t idx)
    {
      mask |= (std::uint8_t) (1u << idx);
    }
  };

  struct oos_small_continuations
  {
    oos_read_continuation items[OOS_READ_MANY_SMALL_CAP];
    std::size_t count = 0;
    void clear ()
    {
      count = 0;
    }
    void push_back (const oos_read_continuation &c)
    {
      items[count++] = c;
    }
    cubbase::span<const oos_read_continuation> span () const
    {
      return { items, count };
    }
  };

  struct oos_vector_done
  {
    cubmem::vector<char> flags;
    explicit oos_vector_done (std::size_t n) : flags (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE), n, 0) {}
    bool is_done (std::size_t idx) const
    {
      return flags[idx] != 0;
    }
    void mark_done (std::size_t idx)
    {
      flags[idx] = 1;
    }
  };

  struct oos_vector_continuations
  {
    cubmem::vector<oos_read_continuation> items { cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE) };
    void clear ()
    {
      items.clear ();
    }
    void push_back (const oos_read_continuation &c)
    {
      items.push_back (c);
    }
    cubbase::span<const oos_read_continuation> span () const
    {
      return { items.data (), items.size () };
    }
  };
} // namespace

static int
oos_read_many_large (THREAD_ENTRY *thread_p, cubbase::span<oos_read_request> requests)
{
  try
    {
      oos_vector_done done (requests.size ());
      oos_vector_continuations continuations;
      return oos_read_many_impl (thread_p, requests, done, continuations);
    }
  catch (std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      requests.size () * sizeof (oos_read_continuation));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
}

/* Grouped OOS read: requests whose head chunks share a page are resolved under one
 * page fix. Multi-chunk chains are continued after the shared page is unfixed so
 * only one OOS page stays fixed at a time (same as the scalar oos_read). A stale
 * reference or link fails the group with ER_HEAP_OOS_CORRUPTED_RECORD exactly as the
 * scalar read fails: at the page fix when the page is deallocated or retyped, and in
 * the chunk checks (identity first) before any payload byte of that chunk is copied
 * otherwise. The head page fix goes through oos_fix_page_if_oos, so each distinct head
 * page costs one deallocation-tolerant page fix per group, not once per request; every
 * continuation chunk costs one fix, as in the scalar read. */
int
oos_read_many (THREAD_ENTRY *thread_p, cubbase::span<oos_read_request> requests)
{
  OOS_COUNTER_INC (read_many_calls);
  OOS_COUNTER_ADD (read_many_requests, requests.size ());

  oos_read_trace_scope trace_scope (thread_p);

  for (std::size_t i = 0; i < requests.size (); i++)
    {
      if (OID_ISNULL (&requests[i].ref.head_oid) || requests[i].dest.data () == nullptr
	  || requests[i].dest.size () == 0 || requests[i].dest.size () > (std::size_t) INT_MAX)
	{
	  oos_error ("oos_read_many rejected invalid request %zu (oid={vol=%d,page=%d,slot=%d}, data=%p, size=%zu)",
		     i, OID_AS_ARGS (&requests[i].ref.head_oid), requests[i].dest.data (), requests[i].dest.size ());
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_GENERIC_ERROR;
	}
    }

  if (requests.size () > OOS_READ_MANY_SMALL_CAP)
    {
      return oos_read_many_large (thread_p, requests);
    }

  oos_small_done done;
  oos_small_continuations continuations;
  return oos_read_many_impl (thread_p, requests, done, continuations);
}


/* Initializes a forward-only reader positioned at the head of the chain ref names. The head's identity is
 * checked by oos_read_pull when it visits the head, before any payload byte is copied. */
int
oos_read_open (THREAD_ENTRY *thread_p, const oos_chain_ref &ref, OOS_READER &reader)
{
  (void) thread_p;
  reader.current = ref.head_oid;
  reader.head_identity_stamp = ref.identity_stamp;
  reader.current_identity_stamp = ref.identity_stamp;
  OID_SET_NULL (&reader.prev);
  LSA_SET_NULL (&reader.prev_identity_stamp);
  reader.chunk_consumed = 0;
  reader.prev_index = -1;
  return NO_ERROR;
}

/*
 * oos_chain_check_link () - Does chunk prev, still the incarnation read with prev_stamp, link to next?
 *   Checked after next is read, it proves next was not freed (and its slot reused) in between: every chain delete
 *   removes or unlinks a chunk's predecessor before the chunk.  ER_HEAP_OOS_CORRUPTED_RECORD when it does not.
 */
int
oos_chain_check_link (THREAD_ENTRY *thread_p, const OID &prev, const LOG_LSA &prev_stamp, const OID &next)
{
  OOS_RECORD_HEADER header;
  int payload_len = 0;
  int err = oos_chain_read_chunk (thread_p, prev, oos_buffer (NULL, 0), payload_len, header);

  if (err != NO_ERROR)
    {
      return err;
    }
  if (!LSA_EQ (&header.identity_stamp, &prev_stamp) || !OID_EQ (&header.next_chunk_oid, &next))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  return NO_ERROR;
}

/* Pulls up to dest.size() payload bytes into dest, advancing across chunk
 * boundaries as needed. On success nread holds the bytes copied; nread == 0
 * means the chain is exhausted. Sequential calls walk the chain once. */
int
oos_read_pull (THREAD_ENTRY *thread_p, OOS_READER &reader, oos_buffer dest, int &nread)
{
  cubbase::byte_span_writer writer (dest);
  /* dest without a buffer skips: the chunks are walked and checked as a read does, their payload is not copied */
  const bool skip = dest.data () == NULL;
  std::size_t skipped = 0;

  nread = 0;
  while ((skip ? skipped < dest.size () : !writer.full ()) && !OID_ISNULL (&reader.current))
    {
      const PGSLOTID slotid = reader.current.slotid;
      /* A chunk slot may be freed and reused by another chain between pulls (a stale locator read while vacuum
       * runs), so every chunk is proven to be the one the walk reached before its bytes are trusted. */
      const bool first_visit = reader.chunk_consumed == 0;
      OOS_RECORD_HEADER header;
      int payload_len;

      {
	/* The OID may be forged from a CLOB/BLOB value: a deallocated or non-OOS page is rejected, not fixed. */
	PAGE_PTR page_ptr = NULL;
	int err = oos_fix_page_if_oos (thread_p, reader.current, PGBUF_LATCH_READ, page_ptr);
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	if (page_ptr == NULL)
	  {
	    /* Not a live OOS page: a forged or stale locator OID, or a chunk page freed since. Reject cleanly. */
	    oos_error ("oos_read_pull: non-OOS page at oid={vol=%d,page=%d,slot=%d}", OID_AS_ARGS (&reader.current));
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	    return ER_HEAP_OOS_CORRUPTED_RECORD;
	  }
	scope_exit page_unfixer ([&]()
	{
	  pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
	});

	OOS_RECDES oos_recdes;
	SCAN_CODE code = spage_get_record (thread_p, page_ptr, slotid, &oos_recdes, PEEK);
	if (code != S_SUCCESS)
	  {
	    oos_error ("oos_read_pull: spage_get_record failed (code=%d) at oid={vol=%d,page=%d,slot=%d}",
		       (int) code, OID_AS_ARGS (&reader.current));
	    if (er_errid () == NO_ERROR)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	      }
	    return er_errid ();
	  }

	if (oos_recdes.length < OOS_RECORD_HEADER_SIZE)
	  {
	    oos_error ("oos_read_pull: OOS slot smaller than header (len=%d)", oos_recdes.length);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	    return ER_HEAP_OOS_CORRUPTED_RECORD;
	  }

	std::memcpy (&header, oos_recdes.data, OOS_RECORD_HEADER_SIZE);

	if (reader.prev_index < 0)
	  {
	    /* Head identity first, as oos_read does: the reader has no expected length, so only the stamp and
	     * the head position are checked. */
	    const oos_chain_ref head_ref = { reader.current, reader.head_identity_stamp };
	    err = oos_check_chunk_header (header, head_ref, 0, header.total_data_length);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	  }

	/* chunk_index must grow along the chain; an index that does not, or a stamp other than the previous chunk's
	 * link (or the one read before) carries, is a slot that now holds another chain's chunk (CBRD-27981) */
	if (header.chunk_index <= reader.prev_index
	    || !LSA_EQ (&header.identity_stamp, &reader.current_identity_stamp))
	  {
	    oos_error ("oos_read_pull: chunk at oid={vol=%d,page=%d,slot=%d} is no longer the chunk after index %d of"
		       " the chain", OID_AS_ARGS (&reader.current), reader.prev_index);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	    return ER_HEAP_OOS_CORRUPTED_RECORD;
	  }

	payload_len = oos_recdes.length - OOS_RECORD_HEADER_SIZE;
	/* A 0-byte chunk would stall the cursor forever on a cyclic chain, so it is only tolerated on a
	 * terminal chunk (no next link) - the shape an empty value's header-only chunk has. */
	if (payload_len == 0 && !OID_ISNULL (&header.next_chunk_oid))
	  {
	    oos_error ("oos_read_pull: empty chunk at idx=%d", header.chunk_index);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	    return ER_GENERIC_ERROR;
	  }

	/* Equal only for the terminal header-only chunk of an empty value (payload_len == 0). */
	assert (reader.chunk_consumed <= payload_len);
	const std::size_t avail = static_cast<std::size_t> (payload_len - reader.chunk_consumed);
	const std::size_t room = skip ? dest.size () - skipped : writer.remaining ();
	const std::size_t to_copy = (avail < room) ? avail : room;

	if (skip)
	  {
	    skipped += to_copy;
	  }
	else if (!writer.append (oos_recdes.data + OOS_RECORD_HEADER_SIZE + reader.chunk_consumed, to_copy))
	  {
	    oos_error ("oos_read_pull: append overflow (to_copy=%zu, remaining=%zu)", to_copy, writer.remaining ());
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	    return ER_GENERIC_ERROR;
	  }
	/* to_copy <= payload_len (one page chunk) so the int cast cannot overflow. */
	reader.chunk_consumed += static_cast<int> (to_copy);
      }

      if (first_visit && reader.prev_index >= 0)
	{
	  /* after the page is released, so no two chunk pages are latched at once */
	  int err = oos_chain_check_link (thread_p, reader.prev, reader.prev_identity_stamp, reader.current);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	}
      reader.current_identity_stamp = header.identity_stamp;

      if (reader.chunk_consumed == payload_len)
	{
	  reader.prev = reader.current;
	  reader.prev_identity_stamp = header.identity_stamp;
	  reader.prev_index = header.chunk_index;
	  reader.current = header.next_chunk_oid;
	  reader.current_identity_stamp = header.next_chunk_stamp;
	  reader.chunk_consumed = 0;
	}
    }

  nread = static_cast<int> (skip ? skipped : writer.written ());
  return NO_ERROR;
}


// ****************************************************************************
// OOS Page allocation
// ****************************************************************************

/* Raw page allocation. Growth invariant: reach this ONLY through oos_grow — a direct call could grow
 * the file while a reusable empty page exists. */
static auto_unfix_page_ptr
oos_file_alloc_new (THREAD_ENTRY *thread_p, const VFID &oos_vfid,
		    VPID &vpid_out)
{
  int err = NO_ERROR;
  PAGE_PTR page = NULL;
  oos_new_page_args page_args = { PAGE_OOS, ANCHORED };

  log_sysop_start (thread_p);
  err = file_alloc (thread_p, &oos_vfid, oos_vpid_init_new, &page_args, &vpid_out, &page);
  if (err != NO_ERROR || page == NULL)
    {
      /* Not a bug: file_alloc fails when a page fix sees the transaction interrupted (killtran, cancel, query
       * timeout, client gone) or when the volume cannot grow. The error is set and the callers propagate it. */
      oos_error ("file_alloc failed");
      assert_release_error (er_errid () != NO_ERROR);
      log_sysop_abort (thread_p);
      return nullptr;
    }

  oos_trace ("allocated new page {volid=%d, pageid=%d}",
	     vpid_out.volid, vpid_out.pageid);

  log_sysop_commit (thread_p);

  /* Keep the WRITE latch acquired at allocation: a latch-free gap would let another growth take the
   * freshly allocated, still empty page. */
  return auto_unfix_page_ptr (page, page_auto_unfix {thread_p});
}


/*
 * oos_find_best_page_fix_header () - Fix the OOS stats header page with an unconditional WRITE latch
 *				       and return its stats.
 *
 *   The header is the file's sticky first page and lives as long as the file, so every failure
 *   here is a real error: interrupt, query timeout, latch timeout, I/O error, or a header without
 *   its stats record. The caller returns the error instead of growing the file (CBRD-28017).
 *
 *   return: NO_ERROR, or the error code with the error set; on error no page is held.
 */
static int
oos_find_best_page_fix_header (THREAD_ENTRY *thread_p, const VPID &hdr_vpid, PAGE_PTR &hdr_page,
			       OOS_HDR_STATS *&oos_hdr)
{
  int err = NO_ERROR;

  hdr_page = NULL;
  oos_hdr = NULL;

#if defined(CUBRID_UNIT_TEST_ENABLED)
  int injected_error = NO_ERROR;
  if (oos_Test_fail_next_find_best_page_header_fix.load (std::memory_order_relaxed) != NO_ERROR)
    {
      if (oos_Test_find_best_page_header_fixes_to_skip.load (std::memory_order_relaxed) > 0)
	{
	  oos_Test_find_best_page_header_fixes_to_skip.fetch_sub (1, std::memory_order_relaxed);
	}
      else
	{
	  injected_error = oos_Test_fail_next_find_best_page_header_fix.exchange (NO_ERROR, std::memory_order_relaxed);
	}
    }
  if (injected_error == ER_PAGE_LATCH_TIMEDOUT)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, injected_error, 2, hdr_vpid.volid, hdr_vpid.pageid);
      return injected_error;
    }
  if (injected_error != NO_ERROR)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, injected_error, 0);
      return injected_error;
    }
#endif

  hdr_page = pgbuf_fix (thread_p, &hdr_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
  if (hdr_page == NULL)
    {
      ASSERT_ERROR_AND_SET (err);
      return err;
    }

  oos_hdr = oos_get_header_stats_ptr (thread_p, hdr_page);
  if (oos_hdr == NULL)
    {
      pgbuf_unfix_and_init (thread_p, hdr_page);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }

  return NO_ERROR;
}

/*
 * oos_find_page_in_hints () - Look up a page with room for rec_length bytes in the bestspace hints, under the
 *   header WRITE latch. page_out is the page found, WRITE-latched, or NULL. sync_may_help (optional) receives
 *   whether the header estimates say that a bestspace sync could find such a page.
 *
 *   A failed header fix returns its error (oos_find_best_page_fix_header): the hints are only a shortcut, but
 *   the header lives as long as the file, so the failure is an interrupt, a timeout or a real fault, never a
 *   reason to grow the file instead (CBRD-28017).
 */
static int
oos_find_page_in_hints (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &hdr_vpid, int rec_length,
			bool *sync_may_help, VPID &vpid, PAGE_PTR &page_out)
{
  page_out = NULL;
  assert (!VPID_ISNULL (&hdr_vpid));

  PAGE_PTR hdr_page = NULL;
  OOS_HDR_STATS *oos_hdr = NULL;
  int err = oos_find_best_page_fix_header (thread_p, hdr_vpid, hdr_page, oos_hdr);
  if (err != NO_ERROR)
    {
      return err;
    }

  int idx_badspace = 0;
  OOS_FINDSPACE result = oos_stats_find_page_in_bestspace (thread_p, &oos_vfid, &hdr_vpid, oos_hdr->estimates.best,
			 &idx_badspace, rec_length, &vpid, &page_out);
  if (result == OOS_FINDSPACE_ERROR)
    {
      ASSERT_ERROR_AND_SET (err);
      pgbuf_unfix_and_init (thread_p, hdr_page);
      return err;
    }

  /* Not found — try sync only if we have a hint that free pages exist
   * somewhere in the file. This mirrors heap_stats_find_best_page (heap_file.c):
   * the heap scans for free pages with heap_stats_sync_bestspace ONLY when
   * (num_other_high_best / num_pages) >= the sync threshold, i.e. only when it
   * already knows a reusable page exists. The previous "|| try_find == 0" forced
   * an unconditional sync scan on the first attempt of every insert. For a
   * blob-heavy workload each OOS chunk nearly fills a page, so no partially-free
   * page can ever satisfy a chunk; num_other_high_best stays ~0, yet every chunk
   * still paid for a full (and futile) bestspace sync scan. As the OOS file grew
   * this made per-row INSERT time climb several-fold (CBRD-26824). */
  bool should_sync = false;
  if (result == OOS_FINDSPACE_NOTFOUND && sync_may_help != NULL && oos_hdr->estimates.num_pages > 0)
    {
      const float ratio = (float) oos_hdr->estimates.num_other_high_best / (float) oos_hdr->estimates.num_pages;
      should_sync = ratio >= OOS_BESTSPACE_SYNC_THRESHOLD;
    }
  if (sync_may_help != NULL)
    {
      *sync_may_help = should_sync;
    }

  if (page_out != NULL || should_sync)
    {
      oos_hdr_page_set_dirty_unlogged (thread_p, hdr_page);
    }
  pgbuf_unfix_and_init (thread_p, hdr_page);
  return NO_ERROR;
}

/*
 * oos_grow_into_existing_page () - The steps of a growth before file_alloc, under the file's growth lock: the
 *   emptied-page set, a bestspace sync when the header estimates promise free pages, a step of the lap when the
 *   file is unknown, and the set again after the step. page_out is NULL when no page with room was found.
 *
 *   header_failed (out): true when the error is the failed header fix after the sync scan, which the growth
 *                        returns instead of absorbing (CBRD-28017).
 */
static int
oos_grow_into_existing_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &hdr_vpid, int rec_length,
			     bool sync_may_help, VPID &vpid_out, PAGE_PTR &page_out, bool &header_failed)
{
  header_failed = false;

  cubmem::set<VPID, oos_vpid_order> examined (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  int err = oos_reclaim_check_emptied (thread_p, oos_vfid, hdr_vpid, rec_length, examined, vpid_out, page_out);
  if (err != NO_ERROR || page_out != NULL)
    {
      return err;
    }

  if (sync_may_help)
    {
      /* The sync scan refills only the global hints, so it runs without the header latch and its header
       * statistics are discarded. */
      OOS_HDR_STATS tmp_hdr;
      memset (&tmp_hdr, 0, sizeof (tmp_hdr));
      VPID sync_hdr_vpid = hdr_vpid;
      (void) oos_stats_sync_bestspace (thread_p, &oos_vfid, &tmp_hdr, &sync_hdr_vpid, false);

      err = oos_find_page_in_hints (thread_p, oos_vfid, hdr_vpid, rec_length, NULL, vpid_out, page_out);
      if (err != NO_ERROR)
	{
	  header_failed = true;
	  return err;
	}
      if (page_out != NULL)
	{
	  return NO_ERROR;
	}
    }

  return oos_reclaim_lap (thread_p, oos_vfid, hdr_vpid, rec_length, examined, vpid_out, page_out);
}

/*
 * oos_grow () - The single growth point of an OOS file: a WRITE-latched page with room for rec_length bytes
 *   when no bestspace hint offered one. It reuses an empty page in place when one exists and allocates
 *   otherwise.
 *
 *   INVARIANT: every new-page allocation for an OOS file goes through this helper, never through
 *   oos_file_alloc_new directly. The file's growth lock is held from the first reuse step through
 *   file_alloc.
 *
 *   PRECONDITION: call with no page latched. The growth lock is the only wait that a page latch holder
 *   could close into a cycle. Its holder fixes data pages only without waiting, but waits on the OOS stats
 *   header page (oos_find_page_in_hints) and on file-manager pages (the lap's sector collection, the
 *   ownership check, file_alloc). No thread holds any of those pages while it claims the growth lock, so no
 *   cycle can form.
 *
 *   An interrupt from the growth-lock wait or the reuse steps propagates, and so does a failed header fix
 *   (CBRD-28017). Any other failure of the reuse steps is absorbed, because a space hint must never turn a
 *   healthy INSERT into an error.
 *
 *   The page is not published here. It is still WRITE latched and its free space is about to be taken, so a
 *   hint would only send concurrent inserters into conditional fixes that fail. The caller publishes the space
 *   left after its insert (oos_claimed_page_publisher, CBRD-28378).
 */
static auto_unfix_page_ptr
oos_grow (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &hdr_vpid, int rec_length, bool sync_may_help,
	  VPID &vpid_out)
{
  assert (!VPID_ISNULL (&hdr_vpid));

  bool claimed = false;
  int err = oos_reclaim_claim_growth (thread_p, oos_vfid, claimed);
  scope_exit growth_release ([&] () noexcept
  {
    if (claimed)
      {
	oos_reclaim_release_growth (oos_vfid);
      }
  });

  PAGE_PTR page_ptr = NULL;
  bool header_failed = false;
  if (err == NO_ERROR && claimed)
    {
      err = oos_grow_into_existing_page (thread_p, oos_vfid, hdr_vpid, rec_length, sync_may_help, vpid_out,
					 page_ptr, header_failed);
    }
  if (err == ER_INTERRUPTED || header_failed)
    {
      assert (page_ptr == NULL);
      return nullptr;
    }
  if (err != NO_ERROR)
    {
      oos_warn ("growth reuse step failed with error %d on file %d|%d; allocating anyway "
		"(empty pages stay discoverable on disk)", err, VFID_AS_ARGS (&oos_vfid));
      er_clear ();
    }

  if (page_ptr != NULL)
    {
      return auto_unfix_page_ptr (page_ptr, page_auto_unfix {thread_p});
    }
  return oos_file_alloc_new (thread_p, oos_vfid, vpid_out);
}

/*
 * oos_find_best_page () - Return a WRITE-latched page of the OOS file with rec_length bytes free: one a bestspace
 *   hint names, else one the growth step reuses or allocates. The page stays latched from its validation to the
 *   caller's write.
 *
 *   Every header access failure returns its error: growing the file instead would ignore an interrupt and leave
 *   the error set for a later step (CBRD-28017).
 *
 *   The returned page is not advertised while the caller fills it: a reused page's hint (hash or header best[])
 *   is withdrawn and a new or reused empty page is not published (CBRD-28378). The caller declares an
 *   oos_claimed_page_publisher, which publishes the space left on the page just before the unfix, on every exit
 *   path. Deletes publish under their latch too, so the hints of a page land in the order of its changes. Hints
 *   are still best effort: one can be dropped when the hash is full, and every lookup re-checks the page under
 *   its latch.
 */
static const auto_unfix_page_ptr
oos_find_best_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const int rec_length, VPID &vpid)
{
  VPID hdr_vpid;
  int err = file_get_sticky_first_page (thread_p, &oos_vfid, &hdr_vpid);
  if (err != NO_ERROR)
    {
      if (er_errid () == NO_ERROR)
	{
	  /* A NULL sticky first page fails through assert_release, which sets no error in a release
	   * build. The file has lost its header. */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	}
      return nullptr;
    }
  /* file_get_sticky_first_page returns an error for a NULL sticky first page. */
  assert (!VPID_ISNULL (&hdr_vpid));

  bool sync_may_help = false;
  PAGE_PTR found_page = NULL;
  err = oos_find_page_in_hints (thread_p, oos_vfid, hdr_vpid, rec_length, &sync_may_help, vpid, found_page);
  if (err != NO_ERROR)
    {
      return nullptr;
    }
  if (found_page != NULL)
    {
      return auto_unfix_page_ptr (found_page, page_auto_unfix {thread_p});
    }

  return oos_grow (thread_p, oos_vfid, hdr_vpid, rec_length, sync_may_help, vpid);
}


static int
oos_vpid_init_new (THREAD_ENTRY *thread_p, PAGE_PTR page, void *args)
{
  const oos_new_page_args *page_args = (const oos_new_page_args *) args;
  PAGE_TYPE ptype = page_args->ptype;
  int err = NO_ERROR;

  pgbuf_set_page_ptype (thread_p, page, ptype);

  spage_initialize (thread_p, page, page_args->anchor_type, OOS_ALIGNMENT, false);

  // (PGLENGTH)ptype is used in pgbuf_rv_new_page_redo to set page type during redo
  log_append_undoredo_data2 (thread_p, RVPGBUF_NEW_PAGE, NULL, page, (PGLENGTH) ptype, 0, SPAGE_HEADER_SIZE, NULL,
			     (SPAGE_HEADER *) page);

  pgbuf_set_dirty (thread_p, page, DONT_FREE);
  return err;
}

/*
 * oos_log_insert_physical () - add logging information for physical insertion
 *   thread_p(in): thread entry
 *   page_p(in): page where insert was performed
 *   vfid_p(in): virtual file id
 *   oid_p(in): newly inserted object id
 *   recdes_p(in): record descriptor of inserted record
 */
static void
oos_log_insert_physical (THREAD_ENTRY *thread_p, PAGE_PTR page_p, VFID *vfid_p, OID *oid_p, RECDES *recdes_p)
{
  LOG_DATA_ADDR log_addr;

  /* populate address field */
  log_addr.vfid = vfid_p;
  log_addr.offset = oid_p->slotid;
  log_addr.pgptr = page_p;

  /* The undo image is the file: the undo deletes the chunk, may empty the page, and must name the
   * file whose emptied-page set takes it (oos_rv_undo_insert). */
  VFID undo_vfid;
  std::memset (&undo_vfid, 0, sizeof (undo_vfid));
  undo_vfid.fileid = vfid_p->fileid;
  undo_vfid.volid = vfid_p->volid;
  LOG_CRUMB undo_crumb = { (int) sizeof (undo_vfid), &undo_vfid };
  LOG_CRUMB redo_crumbs[2] = { { (int) sizeof (recdes_p->type), &recdes_p->type },
    { recdes_p->length, recdes_p->data }
  };
  log_append_undoredo_crumbs (thread_p, RVOOS_INSERT, &log_addr, 1, 2, &undo_crumb, redo_crumbs);
}

/*
 * oos_log_delete_physical () - log the reclaimer's delete of one chunk: redo-only, with no undo image,
 *   because a reclaimed chunk is never written back (ADR-0008)
 *   thread_p(in): thread entry
 *   page_p(in): page where the delete is performed
 *   vfid_p(in): OOS file identifier
 *   slotid(in): slot id of the chunk to delete
 */
static void
oos_log_delete_physical (THREAD_ENTRY *thread_p, PAGE_PTR page_p, VFID *vfid_p, PGSLOTID slotid)
{
  LOG_DATA_ADDR log_addr;

  log_addr.vfid = vfid_p;
  log_addr.offset = slotid;
  log_addr.pgptr = page_p;

  log_append_redo_data (thread_p, RVOOS_DELETE, &log_addr, 0, NULL);
}

/* Where the chunk an expected reference names stands now. */
enum oos_chunk_probe
{
  OOS_CHUNK_PRESENT,		/* the slot holds a chunk carrying the expected stamp */
  OOS_CHUNK_PAGE_GONE,		/* the page is deallocated or no longer an OOS page */
  OOS_CHUNK_SLOT_EMPTY,		/* the page is an OOS page, but the slot holds no record */
  OOS_CHUNK_STAMP_MISMATCH	/* the slot holds a chunk that carries another stamp */
};

static oos_delete_outcome
oos_skip_outcome (oos_chunk_probe probe)
{
  switch (probe)
    {
    case OOS_CHUNK_PAGE_GONE:
      return OOS_DELETE_SKIPPED_PAGE_GONE;
    case OOS_CHUNK_SLOT_EMPTY:
      return OOS_DELETE_SKIPPED_SLOT_EMPTY;
    case OOS_CHUNK_STAMP_MISMATCH:
      return OOS_DELETE_SKIPPED_STAMP_MISMATCH;
    case OOS_CHUNK_PRESENT:
      break;
    }
  assert (false);
  return OOS_DELETE_OUTCOME_UNKNOWN;
}

/*
 * oos_is_slot_empty () - check whether a slot of an OOS page holds no record
 *
 *   return: true when the slot is past the slot array or has been deleted
 *   page_ptr(in): OOS page, latched
 *   slotid(in): slot to probe
 *
 * An empty slot is a normal state for a rerun of the reclaimer or a duplicate notification
 * (ADR-0008), so it is probed without spage_get_record: that function treats an empty slot as an
 * invalid one, logs ER_FAILED_ASSERTION in a release build and sets ER_SP_UNKNOWN_SLOTID, and the
 * error log keeps both lines even after er_clear.
 *
 * Only the record type tells whether a slot is empty. An OOS page is ANCHORED, so a deleted slot keeps
 * its place in the slot array, and only a deleted slot has the empty record offset (SPAGE_EMPTY_OFFSET,
 * 0) at a latch boundary. A slot that is not deleted but has that offset exists only on a corrupted page;
 * it counts as occupied, so the caller's spage_get_record fails on it and the caller reports a corrupted
 * chain. It is not asserted here, because restart recovery reruns a committed reclaim and would stop at
 * the same slot on every restart.
 */
static bool
oos_is_slot_empty (PAGE_PTR page_ptr, PGSLOTID slotid)
{
  const SPAGE_SLOT *slot_p = spage_get_slot (page_ptr, slotid);
  if (slot_p == NULL)
    {
      return true;
    }

  return slot_p->record_type == REC_DELETED_WILL_REUSE || slot_p->record_type == REC_MARKDELETED;
}

static int
oos_read_chunk_header_on_fixed_page (THREAD_ENTRY *thread_p, PAGE_PTR page_ptr, const OID &chunk_oid,
				     OOS_RECORD_HEADER &header_out, oos_chunk_probe &probe_out)
{
  /* Look at the slot before reading it: a rerun that finds its chunk already deleted (e.g. restart recovery
   * rerunning a finished reclaim postpone) is an expected outcome, not an error, and must leave the error log
   * clean (oos_is_slot_empty). */
  if (oos_is_slot_empty (page_ptr, chunk_oid.slotid))
    {
      probe_out = OOS_CHUNK_SLOT_EMPTY;
      return NO_ERROR;
    }

  OOS_RECDES oos_recdes = RECDES_INITIALIZER;
  SCAN_CODE code = spage_get_record (thread_p, page_ptr, chunk_oid.slotid, &oos_recdes, PEEK);
  if (code != S_SUCCESS)
    {
      /* The slot is occupied (oos_is_slot_empty), so its record is unreadable only on a corrupted page. Report a
       * corrupted chain, which the committed reclaim reports and skips (oos_reclaim_skip_if_permanent). An error
       * that is not in that class would stop the server (oos_reclaim_fail_stop), and the rerun of the reclaim
       * would stop at the same slot again. */
      oos_error ("spage_get_record failed on an occupied slot at volid=%d, pageid=%d, slotid=%d",
		 OID_AS_ARGS (&chunk_oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  if (oos_recdes.length < OOS_RECORD_HEADER_SIZE)
    {
      assert_release (false);
      oos_error ("OOS record at volid=%d pageid=%d slotid=%d has invalid length %d",
		 OID_AS_ARGS (&chunk_oid), oos_recdes.length);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }

  std::memcpy (&header_out, oos_recdes.data, OOS_RECORD_HEADER_SIZE);
  probe_out = OOS_CHUNK_PRESENT;
  return NO_ERROR;
}

static int
oos_probe_chunk_on_fixed_page (THREAD_ENTRY *thread_p, PAGE_PTR page_ptr, const oos_chain_ref &expected,
			       OOS_RECORD_HEADER &header_out, oos_chunk_probe &probe_out)
{
  int error = oos_read_chunk_header_on_fixed_page (thread_p, page_ptr, expected.head_oid, header_out, probe_out);
  if (error != NO_ERROR || probe_out != OOS_CHUNK_PRESENT)
    {
      return error;
    }
  if (!LSA_EQ (&header_out.identity_stamp, &expected.identity_stamp))
    {
      er_clear ();
      probe_out = OOS_CHUNK_STAMP_MISMATCH;
      return NO_ERROR;
    }
  return NO_ERROR;
}

/*
 * oos_fix_expected_chunk () - fix the page of one expected chunk and check that the chunk is still there
 *
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   expected(in): chunk OID and the identity stamp it must carry
 *   latch_mode(in): latch to hold on the page
 *   page_out(out): the page, latched, when probe_out is OOS_CHUNK_PRESENT; NULL otherwise
 *   header_out(out): the chunk header, when probe_out is OOS_CHUNK_PRESENT
 *   probe_out(out): where the chunk stands
 *
 * The page is fixed as possibly deallocated and its type is checked under the latch before it is read
 * as a slotted page, for the head and every continuation chunk alike: a rerun may follow a link whose
 * page was reclaimed and reused since the first run (ADR-0008).
 */
static int
oos_fix_expected_chunk (THREAD_ENTRY *thread_p, const oos_chain_ref &expected, PGBUF_LATCH_MODE latch_mode,
			PAGE_PTR &page_out, OOS_RECORD_HEADER &header_out, oos_chunk_probe &probe_out)
{
  page_out = NULL;
  int error = oos_fix_page_if_oos (thread_p, expected.head_oid, latch_mode, page_out);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (page_out == NULL)
    {
      er_clear ();
      probe_out = OOS_CHUNK_PAGE_GONE;
      return NO_ERROR;
    }

  error = oos_read_chunk_header_on_fixed_page (thread_p, page_out, expected.head_oid, header_out, probe_out);
  if (error != NO_ERROR || probe_out != OOS_CHUNK_PRESENT)
    {
      pgbuf_unfix_and_init (thread_p, page_out);
      return error;
    }
  if (!LSA_EQ (&header_out.identity_stamp, &expected.identity_stamp))
    {
      er_clear ();
      pgbuf_unfix_and_init (thread_p, page_out);
      probe_out = OOS_CHUNK_STAMP_MISMATCH;
      return NO_ERROR;
    }

  probe_out = OOS_CHUNK_PRESENT;
  return NO_ERROR;
}

/*
 * oos_collect_chain_prefix () - read the chunks of a chain that are still linked from its head
 *
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   ref(in): head OOS OID and identity stamp of the chain
 *   chain_out(out): the head and every chunk that can be reached from it, in chain order, each with
 *		     the stamp it carries; empty when the head itself is gone
 *   head_probe_out(out): where the head stands
 *
 * The walk follows a link only while the slot it names carries the stamp stored in the link, and stops
 * at the first absent, deallocated, retyped or mismatching slot. The reclaimer deletes tail first and
 * the head last, so after any interruption the chunks still present form exactly this prefix.
 */
static int
oos_collect_chain_prefix (THREAD_ENTRY *thread_p, const oos_chain_ref &ref, oos_chain_ref_vec &chain_out,
			  oos_chunk_probe &head_probe_out, const OOS_RECORD_HEADER *known_head_header = NULL)
{
  chain_out.clear ();

  oos_chain_ref expected = ref;
  /* A chain holds at most one chunk per DB_PAGESIZE of payload. The bound keeps a corrupted link cycle
   * from looping forever. */
  std::size_t max_chunks = 1;
  int prev_index = -1;

  if (known_head_header != NULL)
    {
      assert (known_head_header->chunk_index == 0);
      head_probe_out = OOS_CHUNK_PRESENT;
      max_chunks = (std::size_t) MAX (known_head_header->total_data_length, 0) / (std::size_t) (DB_PAGESIZE / 2) + 2;
      try
	{
	  chain_out.push_back (ref);
	}
      catch (std::bad_alloc &)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (oos_chain_ref));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      if (OID_ISNULL (&known_head_header->next_chunk_oid))
	{
	  return NO_ERROR;
	}
      expected.head_oid = known_head_header->next_chunk_oid;
      expected.identity_stamp = known_head_header->next_chunk_stamp;
      prev_index = 0;
    }

  while (true)
    {
      PAGE_PTR page_ptr = NULL;
      OOS_RECORD_HEADER header;
      oos_chunk_probe probe = OOS_CHUNK_PAGE_GONE;
      int error = oos_fix_expected_chunk (thread_p, expected, PGBUF_LATCH_READ, page_ptr, header, probe);
      if (error != NO_ERROR)
	{
	  return error;
	}
      if (chain_out.empty ())
	{
	  head_probe_out = probe;
	}
      if (probe != OOS_CHUNK_PRESENT)
	{
	  /* The head is gone (a skip), or the rest of the chain was already reclaimed. */
	  return NO_ERROR;
	}
      pgbuf_unfix_and_init (thread_p, page_ptr);

      if (prev_index < 0 ? header.chunk_index != 0 : header.chunk_index <= prev_index)
	{
	  /* The stamp matched, so the slot holds the chunk this link was written for; a head whose index is
	   * not 0, or an index that does not grow along the chain (an internal LOB chain skips indexes, so not
	   * always by one), means the reference or the chain is malformed. Reject before anything is modified. */
	  oos_error ("OOS reclaim rejected: chunk at oid={vol=%d,page=%d,slot=%d} has chunk_index=%d after %d"
		     " (-1 for the head)", OID_AS_ARGS (&expected.head_oid), header.chunk_index, prev_index);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	  return ER_HEAP_OOS_CORRUPTED_RECORD;
	}
      if (prev_index < 0)
	{
	  max_chunks = (std::size_t) MAX (header.total_data_length, 0) / (std::size_t) (DB_PAGESIZE / 2) + 2;
	}
      if (chain_out.size () >= max_chunks)
	{
	  oos_error ("OOS reclaim rejected: chain at oid={vol=%d,page=%d,slot=%d} has more than %zu chunks",
		     OID_AS_ARGS (&ref.head_oid), max_chunks);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	  return ER_HEAP_OOS_CORRUPTED_RECORD;
	}

      try
	{
	  chain_out.push_back (expected);
	}
      catch (std::bad_alloc &)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (oos_chain_ref));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      if (OID_ISNULL (&header.next_chunk_oid))
	{
	  return NO_ERROR;
	}
      expected.head_oid = header.next_chunk_oid;
      expected.identity_stamp = header.next_chunk_stamp;
      prev_index = header.chunk_index;
    }
}

static int
oos_consume_test_reclaim_failure (THREAD_ENTRY *thread_p)
{
#if defined(CUBRID_UNIT_TEST_ENABLED)
  if (oos_Test_fail_reclaim_after_chunk_deletes.load (std::memory_order_acquire) == 0)
    {
      oos_Test_fail_reclaim_after_chunk_deletes.store (-1, std::memory_order_relaxed);
      const int injected = oos_Test_fail_reclaim_error.load (std::memory_order_relaxed);
      if (injected == ER_LK_UNILATERALLY_ABORTED)
	{
	  /* The error pgbuf_timed_sleep leaves when a page latch wait times out. */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LK_UNILATERALLY_ABORTED, 4, 0, "", "", 0);
	}
      else
	{
	  /* Messages without arguments only: er_set reads one argument per format specification. */
	  assert (injected == ER_GENERIC_ERROR || injected == ER_CSS_PTHREAD_COND_TIMEDOUT);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, injected, 0);
	}
      return injected;
    }
  if (oos_Test_fail_reclaim_after_chunk_deletes.load (std::memory_order_relaxed) > 0)
    {
      oos_Test_fail_reclaim_after_chunk_deletes.fetch_sub (1, std::memory_order_relaxed);
    }
#else
  (void) thread_p;
#endif
  return NO_ERROR;
}

static void
oos_reclaim_finish_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const VPID &vpid, PAGE_PTR page_ptr,
			 cubmem::vector<oos_hdr_freespace_update> &pending_hdr_updates)
{
  if (spage_number_of_records (page_ptr) == 0)
    {
      /* An empty page reaches a growth through the emptied-page set. Its entry leaves the global bestspace
       * cache, whose fixed number of entries is kept for partly filled pages, which only bestspace hints offer.
       * The header's best[] array may still name the page; an insert that takes it from there reuses it too,
       * and the next check of the set drops it as filled. */
      (void) oos_stats_del_bestspace_by_vpid (thread_p, const_cast<VPID *> (&vpid));
      oos_reclaim_add_emptied (oos_vfid, vpid);
    }
  else
    {
      /* Update bestspace cache and record deferred header update — page now has more free space after delete */
      oos_stats_record_delete (thread_p, page_ptr, &oos_vfid, pending_hdr_updates);
    }
}

/*
 * oos_delete_chain () - the OOS reclaimer: delete every chunk of a verified chain, tail first and the
 *   head last, with redo-only records (internal)
 *
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   oos_vfid(in): OOS file identifier
 *   ref(in): head OID of the chain plus the identity stamp the caller's OOS inline stub carries
 *   outcome_out(out): OOS_DELETE_RECLAIMED when this call deleted the head, which stale condition made
 *		       the call a no-op, or OOS_DELETE_OUTCOME_UNKNOWN when the call failed
 *
 * NOTE: The caller has committed the decision that the chain is dead, so nothing will ever restore a
 *       deleted chunk and the slot it frees is reusable at once (ADR-0008 decision 1). The steps:
 *
 *       1. Walk from the head, comparing the head's stamp with ref.identity_stamp and each next chunk's
 *          stamp with the stamp stored in its link, and stop at the first absent, deallocated, retyped
 *          or mismatching slot (oos_collect_chain_prefix). A missing or mismatching head is a clean skip.
 *       2. Delete the collected chunks from the last to the head, each under the write latch that
 *          re-proves its stamp. A chunk already gone at that point was deleted by a concurrent
 *          reclaimer of the same chain (a duplicate notification or a block retry); it is passed over.
 *
 *       Deleting the head last keeps the invariant every rerun relies on: until the head is deleted,
 *       the chunks left form a linked prefix starting at an intact head, so a rerun after an error or a
 *       crash finds and finishes them; once the head is deleted, nothing is left. Link stamps keep a
 *       rerun from following a link into a slot that a later insert reused.
 *
 *       Target identity (CBRD-26950) needs the chain to have been written with logging enabled, which
 *       is what makes two occupants of one slot carry different stamps; see the invariants at the
 *       issuing site. A reference whose stamp matches but whose target is a continuation chunk is
 *       malformed and is rejected with ER_HEAP_OOS_CORRUPTED_RECORD before anything is modified.
 */
static int
oos_delete_chain (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const oos_chain_ref &ref,
		  oos_delete_outcome *outcome_out,
		  cubmem::vector<oos_hdr_freespace_update> *pending_hdr_updates,
		  const OOS_RECORD_HEADER *known_head_header)
{
  *outcome_out = OOS_DELETE_OUTCOME_UNKNOWN;

  if (OID_ISNULL (&ref.head_oid))
    {
      /* A chain reference must name a head chunk. The stub parser rejects a null head OOS OID with
       * ER_HEAP_OOS_BAD_INLINE_HEADER, so no heap-derived reference arrives here with one; a caller that
       * passes one has an invalid argument, not a stale target, and must not be told a chain was
       * reclaimed. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_INVALID_ARGUMENT, 0);
      return ER_HEAP_OOS_INVALID_ARGUMENT;
    }

  cubmem::vector<oos_hdr_freespace_update> local_hdr_updates (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  cubmem::vector<oos_hdr_freespace_update> &hdr_updates = pending_hdr_updates != NULL
      ? *pending_hdr_updates : local_hdr_updates;
  const bool owns_hdr_updates = (pending_hdr_updates == NULL);
  scope_exit hdr_flusher ([&] ()
  {
    if (owns_hdr_updates)
      {
	oos_stats_flush_header_updates (thread_p, &oos_vfid, local_hdr_updates);
      }
  });

  OOS_RECORD_HEADER probed_head_header;
  const OOS_RECORD_HEADER *head_hdr_for_walk = known_head_header;

  if (head_hdr_for_walk == NULL && !FI_INSERTED (FI_TEST_OOS_RECLAIM_HEAD_FIX_TIMEOUT))
    {
      PAGE_PTR head_page = NULL;
      oos_chunk_probe head_probe = OOS_CHUNK_PAGE_GONE;
      int error = oos_fix_expected_chunk (thread_p, ref, PGBUF_LATCH_WRITE, head_page, probed_head_header,
					  head_probe);
      if (error != NO_ERROR)
	{
	  return error;
	}
      if (head_probe != OOS_CHUNK_PRESENT)
	{
	  oos_debug ("delete no-op at oid={vol=%d,page=%d,slot=%d}: %s (expected identity_stamp %lld|%d)",
		     OID_AS_ARGS (&ref.head_oid), oos_delete_outcome_string (oos_skip_outcome (head_probe)),
		     LSA_AS_ARGS (&ref.identity_stamp));
	  *outcome_out = oos_skip_outcome (head_probe);
	  return NO_ERROR;
	}

      if (probed_head_header.chunk_index != 0)
	{
	  pgbuf_unfix_and_init_after_check (thread_p, head_page);
	  oos_error ("OOS reclaim rejected: chunk at oid={vol=%d,page=%d,slot=%d} has chunk_index=%d, expected 0",
		     OID_AS_ARGS (&ref.head_oid), probed_head_header.chunk_index);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	  return ER_HEAP_OOS_CORRUPTED_RECORD;
	}

      if (OID_ISNULL (&probed_head_header.next_chunk_oid))
	{
	  scope_exit head_unfixer ([&] ()
	  {
	    pgbuf_unfix_and_init_after_check (thread_p, head_page);
	  });

	  error = oos_consume_test_reclaim_failure (thread_p);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }

	  oos_log_delete_physical (thread_p, head_page, const_cast<VFID *> (&oos_vfid), ref.head_oid.slotid);

	  PGSLOTID deleted_slotid = spage_delete (thread_p, head_page, ref.head_oid.slotid);
	  if (deleted_slotid == NULL_SLOTID)
	    {
	      ASSERT_ERROR_AND_SET (error);
	      oos_error ("spage_delete failed for volid=%d, pageid=%d, slotid=%d", OID_AS_ARGS (&ref.head_oid));
	      return error;
	    }
	  pgbuf_set_dirty (thread_p, head_page, DONT_FREE);

	  const VPID head_vpid = { ref.head_oid.pageid, ref.head_oid.volid };
	  oos_reclaim_finish_page (thread_p, oos_vfid, head_vpid, head_page, hdr_updates);

	  oos_debug ("deleted single-chunk chain at oid={vol=%d,page=%d,slot=%d}", OID_AS_ARGS (&ref.head_oid));
	  *outcome_out = OOS_DELETE_RECLAIMED;
	  return NO_ERROR;
	}

      pgbuf_unfix_and_init (thread_p, head_page);
      head_hdr_for_walk = &probed_head_header;
    }

  oos_chain_ref_vec chain (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  oos_chunk_probe head_probe = OOS_CHUNK_PAGE_GONE;
  int error = oos_collect_chain_prefix (thread_p, ref, chain, head_probe, head_hdr_for_walk);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (head_probe != OOS_CHUNK_PRESENT)
    {
      oos_debug ("delete no-op at oid={vol=%d,page=%d,slot=%d}: %s (expected identity_stamp %lld|%d)",
		 OID_AS_ARGS (&ref.head_oid), oos_delete_outcome_string (oos_skip_outcome (head_probe)),
		 LSA_AS_ARGS (&ref.identity_stamp));
      *outcome_out = oos_skip_outcome (head_probe);
      return NO_ERROR;
    }

  oos_chunk_probe last_probe = OOS_CHUNK_PRESENT;
  PAGE_PTR page_ptr = NULL;
  VPID page_vpid = VPID_INITIALIZER;
  bool page_modified = false;
  const bool head_fi_active = FI_INSERTED (FI_TEST_OOS_RECLAIM_HEAD_FIX_TIMEOUT);
  scope_exit page_unfixer ([&] ()
  {
    if (page_ptr != NULL)
      {
	if (page_modified)
	  {
	    oos_reclaim_finish_page (thread_p, oos_vfid, page_vpid, page_ptr, hdr_updates);
	    page_modified = false;
	  }
	pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
      }
  });

  for (std::size_t i = chain.size (); i-- > 0;)
    {
      const oos_chain_ref &chunk = chain[i];
      OOS_RECORD_HEADER header;
      oos_chunk_probe probe = OOS_CHUNK_PAGE_GONE;
      const VPID chunk_vpid = { chunk.head_oid.pageid, chunk.head_oid.volid };

      if (i == 0)
	{
	  /* The head is fixed last, so the failure leaves the head and nothing else: the linked prefix a rerun
	   * finishes. */
	  error = FI_TEST (thread_p, FI_TEST_OOS_RECLAIM_HEAD_FIX_TIMEOUT, FI_INIT_STATE);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}

      if (page_ptr != NULL && VPID_EQ (&page_vpid, &chunk_vpid) && ! (i == 0 && head_fi_active))
	{
	  error = oos_probe_chunk_on_fixed_page (thread_p, page_ptr, chunk, header, probe);
	}
      else
	{
	  if (page_ptr != NULL)
	    {
	      if (page_modified)
		{
		  oos_reclaim_finish_page (thread_p, oos_vfid, page_vpid, page_ptr, hdr_updates);
		  page_modified = false;
		}
	      pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
	      VPID_SET_NULL (&page_vpid);
	    }
	  error = oos_fix_expected_chunk (thread_p, chunk, PGBUF_LATCH_WRITE, page_ptr, header, probe);
	  if (error == NO_ERROR && probe == OOS_CHUNK_PRESENT)
	    {
	      page_vpid = chunk_vpid;
	    }
	}
      if (error != NO_ERROR)
	{
	  return error;
	}
      last_probe = probe;
      if (probe != OOS_CHUNK_PRESENT)
	{
	  continue;
	}

      error = oos_consume_test_reclaim_failure (thread_p);
      if (error != NO_ERROR)
	{
	  return error;
	}

      oos_log_delete_physical (thread_p, page_ptr, const_cast<VFID *> (&oos_vfid), chunk.head_oid.slotid);

      PGSLOTID deleted_slotid = spage_delete (thread_p, page_ptr, chunk.head_oid.slotid);
      if (deleted_slotid == NULL_SLOTID)
	{
	  ASSERT_ERROR_AND_SET (error);
	  oos_error ("spage_delete failed for volid=%d, pageid=%d, slotid=%d", OID_AS_ARGS (&chunk.head_oid));
	  return error;
	}
      pgbuf_set_dirty (thread_p, page_ptr, DONT_FREE);
      page_modified = true;

      const bool next_same_page = (i > 0 && chain[i - 1].head_oid.volid == chunk_vpid.volid
				   && chain[i - 1].head_oid.pageid == chunk_vpid.pageid
				   && ! (i - 1 == 0 && head_fi_active));
      if (!next_same_page)
	{
	  oos_reclaim_finish_page (thread_p, oos_vfid, page_vpid, page_ptr, hdr_updates);
	  page_modified = false;
	  pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
	  VPID_SET_NULL (&page_vpid);
	}

      oos_debug ("deleted chunk %zu at oid={vol=%d,page=%d,slot=%d}", i, OID_AS_ARGS (&chunk.head_oid));
    }

  /* last_probe is the head's: the loop ends with it. A concurrent reclaimer of the same chain may have
   * deleted the head between the walk and here; then this call reclaimed nothing of its own. */
  *outcome_out = last_probe == OOS_CHUNK_PRESENT ? OOS_DELETE_RECLAIMED : oos_skip_outcome (last_probe);
  return NO_ERROR;
}

/*
 * oos_chunk_exists () - Occupancy probe: does SOME record still occupy the slot at oid? Kept for
 *   tests and diagnostics. It proves occupancy, not identity: OOS OIDs are physical addresses and
 *   freed slots are reused, so a "present" answer cannot tell the chunk a reference was created for
 *   from a later occupant of the same slot. It must never gate a delete; oos_delete verifies target
 *   identity itself, under the latch that performs the delete (CBRD-26950).
 *
 *   "Already gone" is narrowly defined:
 *     - oos_fix_page_if_oos reports no page (page deallocated, or no longer an OOS page), OR
 *     - oos_is_slot_empty reports the slot empty (slot removed but page still alive).
 *
 *   Any other failure is the probe's return value: a real pgbuf_fix error (I/O, interrupt, buffer
 *   corruption) keeps its own error, and spage_get_record failing on an occupied slot (a corrupted page)
 *   is ER_HEAP_OOS_CORRUPTED_RECORD. Callers must treat it as a failure rather than a successful "gone".
 */
int
oos_chunk_exists (THREAD_ENTRY *thread_p, const OID &oid, bool *out_exists)
{
  *out_exists = false;

  PAGE_PTR page_ptr = NULL;
  int error_code = oos_fix_page_if_oos (thread_p, oid, PGBUF_LATCH_READ, page_ptr);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }
  if (page_ptr == NULL)
    {
      /* Page legitimately deallocated or no longer an OOS page; no chunk can be there. */
      return NO_ERROR;
    }

  if (oos_is_slot_empty (page_ptr, oid.slotid))
    {
      /* Slot already removed; chunk is gone. */
      pgbuf_unfix_and_init (thread_p, page_ptr);
      return NO_ERROR;
    }

  RECDES probe = RECDES_INITIALIZER;
  SCAN_CODE code = spage_get_record (thread_p, page_ptr, oid.slotid, &probe, PEEK);
  pgbuf_unfix_and_init (thread_p, page_ptr);

  if (code == S_SUCCESS)
    {
      *out_exists = true;
      return NO_ERROR;
    }
  /* The slot is occupied, so its record is unreadable only on a corrupted page (as in oos_fix_expected_chunk). */
  oos_error ("spage_get_record failed on an occupied slot at volid=%d, pageid=%d, slotid=%d", OID_AS_ARGS (&oid));
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
  return ER_HEAP_OOS_CORRUPTED_RECORD;
}

/*
 * oos_delete () - delete an OOS value chain (single-chunk or multi-chunk) after verifying that the
 *   head chunk is still the one the caller's reference was created for
 *
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   oos_vfid(in): OOS file identifier
 *   ref(in): head OOS OID plus the identity stamp stored in the caller's OOS inline stub
 *   outcome_out(out): optional; reclaimed, which stale condition was skipped, or unknown after a
 *		       failure, see oos_file.hpp
 *
 * NOTE: The delete happens only when the head chunk's stored identity stamp equals
 *       ref.identity_stamp and the chunk is a chain head. A deallocated head page, a head page that
 *       is no longer an OOS page (reclaimed and reused for another purpose), a missing head slot (a
 *       block retry re-deleting what an earlier committed sysop already reclaimed) and a stamp
 *       mismatch (the slot was freed and reused by a live chain) are all successful no-ops that
 *       modify nothing and leave the error stack clean. Without this identity check a retried
 *       delete would destroy the reusing chain's data (CBRD-26950). It
 *       discriminates the two occupants only for chains written with logging enabled: a skipped log
 *       append does not advance the page LSA, so two occupants of one slot can then carry the same
 *       stamp (see the invariants at the issuing site). A reference whose stamp matches a
 *       continuation chunk is malformed and fails with ER_HEAP_OOS_CORRUPTED_RECORD before any chunk
 *       is touched.
 *
 *       Every chunk delete is a redo-only record and is never undone, so the caller must have
 *       committed the decision that the chain is dead (ADR-0008): a reclaim postpone, or vacuum's
 *       RVOOS_NOTIFY_VACUUM consumer. An error leaves the linked prefix that a rerun finishes; the
 *       postpone callers stop the server rather than report the reclaim as done (fail-stop), so
 *       restart recovery reruns their durable postpone. The notification consumer leaves a wait that
 *       timed out to a later run of its log block instead (CBRD-28377). A malformed chain, or one with a page that
 *       cannot be read, is the exception: a rerun fails the same way, so the callers leave it
 *       (oos_reclaim_skip_if_permanent). A malformed reference or link is rejected by the read-only walk before
 *       anything is modified; a slot that only the delete pass finds unreadable (a corrupted page) stops the delete
 *       after the chunks behind it were deleted.
 *
 *       Every page the delete empties enters the file's emptied-page set, which the next growth checks.
 */
int
oos_delete (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const oos_chain_ref &ref, oos_delete_outcome *outcome_out)
{
  oos_debug ("arguments: oid={vol=%d,page=%d,slot=%d}, expected identity_stamp=%lld|%d",
	     OID_AS_ARGS (&ref.head_oid), LSA_AS_ARGS (&ref.identity_stamp));

  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
  int err = oos_delete_chain (thread_p, oos_vfid, ref, &outcome);
  if (outcome_out != NULL)
    {
      *outcome_out = outcome;
    }
  return err;
}

/*
 * oos_delete_outcome_string () - Short identifier-shaped name of an oos_delete outcome. It is embedded in
 *   a localized diagnostic message, so it stays a label a reader of any locale can match against this
 *   list, not an English sentence; the human-readable wording lives in the oos_debug lines above.
 */
const char *
oos_delete_outcome_string (oos_delete_outcome outcome)
{
  switch (outcome)
    {
    case OOS_DELETE_OUTCOME_UNKNOWN:
      return "unknown";
    case OOS_DELETE_RECLAIMED:
      return "reclaimed";
    case OOS_DELETE_SKIPPED_PAGE_GONE:
      return "page_gone";
    case OOS_DELETE_SKIPPED_SLOT_EMPTY:
      return "slot_empty";
    case OOS_DELETE_SKIPPED_STAMP_MISMATCH:
      return "stamp_mismatch";
    }

  /* No default label, so a new outcome without a name here is a -Wswitch warning rather than a surprise. */
  assert (false);
  return "unknown";
}

// ****************************************************************************
// Reclaim intents (ADR-0008)
// ****************************************************************************

/* Fixed part of a reclaim intent payload, followed by n_refs oos_chain_ref entries. The payload is
 * copied byte-wise in and out of log data, which carries no alignment guarantee. */
struct oos_reclaim_intent_header
{
  VFID oos_vfid;		/* NULL when the deciding unit held heap pages: the reclaimer resolves it from heap_hfid */
  HFID heap_hfid;		/* heap file of the owner; may be NULL when oos_vfid is set */
  OID owner_oid;		/* the heap record that held the references, for diagnostics; may be NULL */
  INT32 flags;			/* oos_reclaim_intent_flag */
  INT32 n_refs;
  char op_ctx[24];		/* call site that decided, for diagnostics; NUL-terminated, may be truncated */
};

/* Fixed prefix of an RVOOS_UPDATE_DROP_POSTPONE payload, followed by a reclaim intent payload. */
struct oos_update_drop_prefix
{
  MVCCID mvccid;		/* the UPDATE's MVCCID; vacuum reclaims once it precedes every snapshot */
};

template <typename PayloadBuf>
static int
oos_pack_reclaim_intent (const VFID &oos_vfid, const HFID &heap_hfid, const OID &owner_oid, int flags,
			 const char *op_ctx, cubbase::span<const oos_chain_ref> refs, std::size_t prefix_size,
			 PayloadBuf &payload_out)
{
  oos_reclaim_intent_header header {};
  std::memset (&header, 0, sizeof (header));
  header.oos_vfid = oos_vfid;
  header.heap_hfid = heap_hfid;
  header.owner_oid = owner_oid;
  header.flags = flags;
  header.n_refs = (INT32) refs.size ();
  if (op_ctx != NULL)
    {
      std::strncpy (header.op_ctx, op_ctx, sizeof (header.op_ctx) - 1);
    }

  try
    {
      payload_out.resize (prefix_size + sizeof (header) + refs.size () * sizeof (oos_chain_ref));
    }
  catch (std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      prefix_size + sizeof (header) + refs.size () * sizeof (oos_chain_ref));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  std::memcpy (payload_out.data () + prefix_size, &header, sizeof (header));
  if (!refs.empty ())
    {
      std::memcpy (payload_out.data () + prefix_size + sizeof (header), refs.data (),
		   refs.size () * sizeof (oos_chain_ref));
    }
  return NO_ERROR;
}

/* Parses a reclaim intent payload. A malformed payload is corruption of the log record; it fails with
 * ER_HEAP_OOS_CORRUPTED_RECORD, which a rerun hits again (oos_reclaim_skip_if_permanent). */
static int
oos_unpack_reclaim_intent (const char *data, int length, oos_reclaim_intent_header &header_out,
			   oos_chain_ref_vec &refs_out)
{
  if (data == NULL || length < (int) sizeof (header_out))
    {
      assert_release (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  std::memcpy (&header_out, data, sizeof (header_out));
  header_out.op_ctx[sizeof (header_out.op_ctx) - 1] = '\0';
  if (header_out.n_refs < 0
      || (std::size_t) length != sizeof (header_out) + (std::size_t) header_out.n_refs * sizeof (oos_chain_ref))
    {
      assert_release (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  try
    {
      refs_out.resize ((std::size_t) header_out.n_refs);
    }
  catch (std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (std::size_t) header_out.n_refs * sizeof (oos_chain_ref));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  if (header_out.n_refs > 0)
    {
      std::memcpy (refs_out.data (), data + sizeof (header_out),
		   (std::size_t) header_out.n_refs * sizeof (oos_chain_ref));
    }
  return NO_ERROR;
}

/*
 * oos_log_reclaim_intent () - record, as a postpone of the current unit, that the chains refs name are
 *   dead and are reclaimed when the unit commits (REMOVE and the SA/non-MVCC eager path)
 *
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   oos_vfid(in): OOS file of the chains
 *   owner_oid(in): heap record that held the references, for diagnostics; may be NULL
 *   flags(in): oos_reclaim_intent_flag
 *   op_ctx(in): short call-site tag for diagnostics, e.g. "delete home"; may be NULL
 *   refs(in): chain references
 *
 * The postpone belongs to the innermost open system operation, or to the transaction when none is open.
 * Its commit runs oos_rv_reclaim_on_postpone; its abort, including a savepoint or statement rollback,
 * discards it and the chains stay. With logging off the postpone runs at once, as every postpone does.
 */
int
oos_log_reclaim_intent (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const OID &owner_oid, int flags,
			const char *op_ctx, cubbase::span<const oos_chain_ref> refs)
{
  if (refs.empty ())
    {
      return NO_ERROR;
    }
  assert (!VFID_ISNULL (&oos_vfid));

  oos_small_vector<char, 320> payload;
  HFID no_hfid = HFID_INITIALIZER;
  int error = oos_pack_reclaim_intent (oos_vfid, no_hfid, owner_oid, flags, op_ctx, refs, 0, payload);
  if (error != NO_ERROR)
    {
      return error;
    }

  LOG_DATA_ADDR addr (NULL, NULL, -1);
  return log_append_postpone (thread_p, RVOOS_RECLAIM_POSTPONE, &addr, (int) payload.size (), payload.data ());
}

int
oos_log_reclaim_intent (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const OID &owner_oid, int flags,
			const char *op_ctx, const oos_chain_ref_vec &refs)
{
  return oos_log_reclaim_intent (thread_p, oos_vfid, owner_oid, flags, op_ctx,
				 cubbase::span<const oos_chain_ref> (refs.data (), refs.size ()));
}

/*
 * oos_log_heap_reclaim_intent () - oos_log_reclaim_intent for a caller that holds heap data pages and so
 *   must not look up the OOS file: the intent names the heap file instead (CBRD-28012)
 *
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   heap_hfid(in): heap file whose header names the OOS file of the chains
 *   owner_oid(in): heap record that held the references, for diagnostics; may be NULL
 *   flags(in): oos_reclaim_intent_flag
 *   op_ctx(in): short call-site tag for diagnostics, e.g. "delete home"; may be NULL
 *   refs(in): chain references
 *
 * The OOS file is found in the heap header, which heap_alloc_new_pages holds before it fixes a heap page.
 * A caller that holds a heap page and waits for the header can wait forever, because page latches have no
 * deadlock detection. oos_rv_reclaim_on_postpone looks the file up when the unit commits and holds no heap
 * page. The heap file outlives the lookup: a DROP of the table in the same transaction destroys the heap
 * file by a later postpone, which runs after this one.
 *
 * The postpone must never run while its thread holds a heap page. This holds with logging on. With the hidden
 * no_logging parameter, log_append_postpone runs the postpone at once, inside the caller's heap page latches;
 * the lookup that the caller made itself before CBRD-28012 had the same latch cycle there.
 */
int
oos_log_heap_reclaim_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &owner_oid, int flags,
			     const char *op_ctx, cubbase::span<const oos_chain_ref> refs)
{
  if (refs.empty ())
    {
      return NO_ERROR;
    }
  assert (!HFID_IS_NULL (&heap_hfid));

  oos_small_vector<char, 320> payload;
  VFID no_oos_vfid = VFID_INITIALIZER;
  int error = oos_pack_reclaim_intent (no_oos_vfid, heap_hfid, owner_oid, flags, op_ctx, refs, 0, payload);
  if (error != NO_ERROR)
    {
      return error;
    }

  LOG_DATA_ADDR addr (NULL, NULL, -1);
  return log_append_postpone (thread_p, RVOOS_RECLAIM_POSTPONE, &addr, (int) payload.size (), payload.data ());
}

int
oos_log_heap_reclaim_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const OID &owner_oid, int flags,
			     const char *op_ctx, const oos_chain_ref_vec &refs)
{
  return oos_log_heap_reclaim_intent (thread_p, heap_hfid, owner_oid, flags, op_ctx,
				      cubbase::span<const oos_chain_ref> (refs.data (), refs.size ()));
}

/*
 * oos_log_update_drop_intent () - record, as a postpone of the current transaction, that its MVCC UPDATE
 *   dropped the chains refs name (A', ADR-0008 decision 2)
 *
 *   return: NO_ERROR or error code
 *   thread_p(in): thread entry
 *   heap_hfid(in): heap file of the updated record
 *   refs(in): references the old record held and the new one does not
 *   flags(in): OOS_RECLAIM_INTERNAL_LOB when refs name chains of the heap's internal LOB file
 *
 * The postpone carries the UPDATE's MVCCID, because the transaction completes its MVCC info before its
 * postpones run. After the commit it appends RVOOS_NOTIFY_VACUUM under that MVCCID, and vacuum
 * reclaims the chains once no snapshot can still read the old version. A statement, savepoint or
 * transaction rollback discards the postpone, so a rolled-back UPDATE never reclaims its old chains.
 * The caller holds heap data pages; vacuum, which holds none, resolves the OOS file from heap_hfid, so the
 * UPDATE never fixes the heap header page here.
 */
int
oos_log_update_drop_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid, cubbase::span<const oos_chain_ref> refs,
			    int flags)
{
  if (refs.empty ())
    {
      return NO_ERROR;
    }
  assert (!HFID_IS_NULL (&heap_hfid));

  oos_update_drop_prefix prefix;
  prefix.mvccid = logtb_get_current_mvccid (thread_p);
  if (!MVCCID_IS_VALID (prefix.mvccid))
    {
      assert_release (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  oos_small_vector<char, 320> payload;
  VFID no_oos_vfid = VFID_INITIALIZER;
  int error = oos_pack_reclaim_intent (no_oos_vfid, heap_hfid, oid_Null_oid, flags, "mvcc update", refs,
				       sizeof (prefix), payload);
  if (error != NO_ERROR)
    {
      return error;
    }
  std::memcpy (payload.data (), &prefix, sizeof (prefix));

  LOG_DATA_ADDR addr (NULL, NULL, -1);
  return log_append_postpone (thread_p, RVOOS_UPDATE_DROP_POSTPONE, &addr, (int) payload.size (), payload.data ());
}

int
oos_log_update_drop_intent (THREAD_ENTRY *thread_p, const HFID &heap_hfid, const oos_chain_ref_vec &refs,
			    int flags)
{
  return oos_log_update_drop_intent (thread_p, heap_hfid,
				     cubbase::span<const oos_chain_ref> (refs.data (), refs.size ()), flags);
}

/* Stops the server when a reclaim that the caller already committed cannot finish. Nothing marks the
 * reclaim done: the run-postpone record of a postpone is not written, so restart recovery reruns the
 * durable postpone, and the log block of a vacuum notification is not marked done, so vacuum processes
 * it again after the restart. The rerun finishes the linked prefix the reclaimer left (fail-stop policy,
 * 2026-11-05). Reporting the reclaim as done would leak the chunks for good. */
static void
oos_reclaim_fail_stop (THREAD_ENTRY *thread_p, int error, const VFID &oos_vfid, const oos_chain_ref &ref)
{
  oos_error ("OOS reclaim of committed intent failed (error %d) for file %d|%d chain oid={vol=%d,page=%d,slot=%d}"
	     " stamp %lld|%d; stopping so a rerun after the restart finishes it", error, VFID_AS_ARGS (&oos_vfid),
	     OID_AS_ARGS (&ref.head_oid), LSA_AS_ARGS (&ref.identity_stamp));
#if defined(CUBRID_UNIT_TEST_ENABLED)
  if (oos_Test_reclaim_fail_stop_hook != NULL)
    {
      /* The test continues where the server would stop; keep the run-postpone system operation non-empty. */
      oos_Test_reclaim_fail_stop_hook (error);
      log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
      return;
    }
#endif
  /* A commit with postpone actions is not flushed before they run (CBRD-28046), so the record that commits this
   * reclaim may still be in the log buffer, and logpb_fatal_error does not flush the log. Flush it first: otherwise
   * restart recovery rolls the committing unit back instead of rerunning the reclaim. */
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  if (tdes != NULL)
    {
      if (!LSA_ISNULL (&tdes->rcv.tran_start_postpone_lsa))
	{
	  logpb_flush_log_for_wal (thread_p, &tdes->rcv.tran_start_postpone_lsa);
	}
      if (!LSA_ISNULL (&tdes->rcv.sysop_start_postpone_lsa))
	{
	  logpb_flush_log_for_wal (thread_p, &tdes->rcv.sysop_start_postpone_lsa);
	}
    }
  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "oos_reclaim: committed reclaim failed with error %d", error);
}

/* Returns true, after reporting the chain, for an error that a rerun of the same reclaim usually hits again:
 *   - a malformed chain or intent, rejected before anything is modified, or a corrupted chunk, which can also stop a
 *     delete after the chunks behind it were deleted;
 *   - a page of the chain that cannot be read from its volume (ER_IO_READ). The device and the kernel retry a read
 *     before they fail it, so a rerun usually fails the same way. A read error that would clear on a rerun, such as
 *     one from a network file system, also leaves its chain (OOS-ADR-0013, CBRD-29065). The ER_IO_READ report before
 *     this one names the page.
 * Stopping the server cannot finish such a reclaim: restart recovery reruns the same postpone, or vacuum the same
 * log block, and stops again at the same page, so the database never opens or never stays up. The chain is left in
 * place as a space leak. Any other error may clear on a rerun and stays a fail-stop. A heap header that cannot be
 * read is not handled here: the postpone leaves every chain of its intent (oos_rv_reclaim_on_postpone), and vacuum's
 * notification consumer runs the log block again later (oos_reclaim_notified_chains, CBRD-27933). */
static bool
oos_reclaim_skip_if_permanent (int error, const VFID &oos_vfid, const oos_chain_ref &ref)
{
  if (error == ER_IO_READ)
    {
      oos_error ("OOS reclaim of committed intent skipped a chain with an unreadable page (error %d) in file %d|%d"
		 " chain oid={vol=%d,page=%d,slot=%d} stamp %lld|%d; the chain is left in place as a space leak, except"
		 " chunks after the unreadable one that were already deleted", error, VFID_AS_ARGS (&oos_vfid),
		 OID_AS_ARGS (&ref.head_oid), LSA_AS_ARGS (&ref.identity_stamp));
      er_clear ();
      return true;
    }
  if (error != ER_HEAP_OOS_CORRUPTED_RECORD && error != ER_HEAP_OOS_INVALID_ARGUMENT)
    {
      return false;
    }
  oos_error ("OOS reclaim of committed intent skipped a malformed chain or intent (error %d) in file %d|%d chain"
	     " oid={vol=%d,page=%d,slot=%d} stamp %lld|%d; the chain is left in place, except chunks after a corrupted"
	     " one that were already deleted", error, VFID_AS_ARGS (&oos_vfid), OID_AS_ARGS (&ref.head_oid),
	     LSA_AS_ARGS (&ref.identity_stamp));
  er_clear ();
  return true;
}

/* Returns true for an error that a later run of the same reclaim can get past: a wait for a page latch or for a free
 * page buffer that timed out, or a failed allocation. The reclaimer meets these only in its page fixes and in the
 * private copies it makes, never between logging a chunk delete and making it, so the chunks it deleted are gone for
 * good and the rest form the linked prefix that a rerun finishes (ADR-0008 decision 3). Any other error stays a
 * fail-stop: it may be persistent, or come after a delete was logged. */
static bool
oos_reclaim_error_is_transient (int error)
{
  switch (error)
    {
    case ER_CSS_PTHREAD_COND_TIMEDOUT:	/* no page buffer freed within the page latch timeout (pgbuf_allocate_bcb) */
    case ER_PB_ALL_BUFFERS_DIRTY:	/* no page buffer found, and no other error set */
    case ER_PAGE_LATCH_TIMEDOUT:	/* page latch wait timed out (pgbuf_timed_sleep) */
    case ER_LK_PAGE_TIMEOUT:
    case ER_LK_UNILATERALLY_ABORTED:
    case ER_OUT_OF_VIRTUAL_MEMORY:
      return true;
    default:
      return false;
    }
}

/* Leaves a notification's reclaim for the caller's later run of the log block (oos_reclaim_notified_chains). */
static int
oos_reclaim_defer_notification (int error, const oos_reclaim_intent_header &header)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VACUUM_OOS_RECLAIM_DEFERRED, 5, VFID_AS_ARGS (&header.heap_hfid.vfid),
	  VFID_AS_ARGS (&header.oos_vfid), error);
  return ER_VACUUM_OOS_RECLAIM_DEFERRED;
}

/* Fills in the OOS file of a reclaim intent that names only its heap file (oos_log_heap_reclaim_intent), from the
 * heap header; with OOS_RECLAIM_INTERNAL_LOB, the heap's internal LOB file. Returns the error of a failed header
 * read, which may clear on a rerun unless it is ER_IO_READ, or ER_HEAP_OOS_CORRUPTED_RECORD when the intent names
 * no file or the heap has no OOS file, which a rerun hits again. Each failure names the heap, because the skip or
 * fail-stop report that follows names only the OOS file, which is still unknown. The arguments are spelled out for
 * cppcheck, as in oos_rv_dump_reclaim_intent. */
static int
oos_resolve_intent_vfid (THREAD_ENTRY *thread_p, oos_reclaim_intent_header &header)
{
  int error = NO_ERROR;
  if (HFID_IS_NULL (&header.heap_hfid))
    {
      assert_release (false);
      oos_error ("OOS reclaim intent names neither an OOS file nor a heap file; %d chains are left", header.n_refs);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  const FILE_TYPE file_type = (header.flags & OOS_RECLAIM_INTERNAL_LOB) ? FILE_INTERNAL_LOB : FILE_OOS;
  if (!heap_oos_find_vfid_by_type (thread_p, &header.heap_hfid, file_type, &header.oos_vfid, false))
    {
      /* A false return is a failure to read the heap header, never "no OOS file". */
      ASSERT_ERROR_AND_SET (error);
      oos_error ("OOS reclaim intent of %d chains cannot read the header of heap %d|%d|%d (error %d)", header.n_refs,
		 (int) header.heap_hfid.vfid.volid, (int) header.heap_hfid.vfid.fileid, (int) header.heap_hfid.hpgid,
		 error);
      VFID_SET_NULL (&header.oos_vfid);
      return error;
    }
  if (VFID_ISNULL (&header.oos_vfid))
    {
      /* The record that held the chains was flagged as having OOS values, so the heap has an OOS file. */
      oos_error ("OOS reclaim intent names heap %d|%d|%d, which has no OOS file; %d chains are left",
		 (int) header.heap_hfid.vfid.volid, (int) header.heap_hfid.vfid.fileid, (int) header.heap_hfid.hpgid,
		 header.n_refs);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  return NO_ERROR;
}

class oos_reclaim_batch_context
{
  public:
    oos_reclaim_batch_context (THREAD_ENTRY *thread_p, const VFID &oos_vfid)
      : m_thread_p (thread_p)
      , m_oos_vfid (oos_vfid)
    {
      VPID_SET_NULL (&m_held_vpid);
    }

    ~oos_reclaim_batch_context ()
    {
      release_held_page ();
    }

    void release_held_page ()
    {
      if (m_held_page != NULL)
	{
	  if (m_held_modified)
	    {
	      oos_reclaim_finish_page (m_thread_p, m_oos_vfid, m_held_vpid, m_held_page, m_pending_hdr_updates);
	      m_held_modified = false;
	    }
	  pgbuf_unfix_and_init_after_check (m_thread_p, m_held_page);
	  VPID_SET_NULL (&m_held_vpid);
	}
    }

    void flush_header_updates ()
    {
      release_held_page ();
      oos_stats_flush_header_updates (m_thread_p, &m_oos_vfid, m_pending_hdr_updates);
    }

    int delete_ref (const oos_chain_ref &ref, oos_delete_outcome &outcome_out)
    {
      outcome_out = OOS_DELETE_OUTCOME_UNKNOWN;
      if (FI_INSERTED (FI_TEST_OOS_RECLAIM_HEAD_FIX_TIMEOUT) || OID_ISNULL (&ref.head_oid))
	{
	  release_held_page ();
	  return oos_delete_chain (m_thread_p, m_oos_vfid, ref, &outcome_out, &m_pending_hdr_updates);
	}

      OOS_RECORD_HEADER header;
      oos_chunk_probe probe = OOS_CHUNK_PAGE_GONE;
      const VPID ref_vpid = { ref.head_oid.pageid, ref.head_oid.volid };
      int error = NO_ERROR;

      if (m_held_page != NULL && VPID_EQ (&m_held_vpid, &ref_vpid))
	{
	  error = oos_probe_chunk_on_fixed_page (m_thread_p, m_held_page, ref, header, probe);
	  if (error != NO_ERROR)
	    {
	      release_held_page ();
	      return error;
	    }
	  if (probe != OOS_CHUNK_PRESENT)
	    {
	      outcome_out = oos_skip_outcome (probe);
	      return NO_ERROR;
	    }
	  if (header.chunk_index != 0)
	    {
	      release_held_page ();
	      oos_error ("OOS reclaim rejected: chunk at oid={vol=%d,page=%d,slot=%d} has chunk_index=%d, expected 0",
			 OID_AS_ARGS (&ref.head_oid), header.chunk_index);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	      return ER_HEAP_OOS_CORRUPTED_RECORD;
	    }
	  if (!OID_ISNULL (&header.next_chunk_oid))
	    {
	      release_held_page ();
	      return oos_delete_chain (m_thread_p, m_oos_vfid, ref, &outcome_out, &m_pending_hdr_updates, &header);
	    }
	}
      else
	{
	  release_held_page ();
	  PAGE_PTR page_ptr = NULL;
	  error = oos_fix_expected_chunk (m_thread_p, ref, PGBUF_LATCH_WRITE, page_ptr, header, probe);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  if (probe != OOS_CHUNK_PRESENT)
	    {
	      outcome_out = oos_skip_outcome (probe);
	      return NO_ERROR;
	    }
	  if (header.chunk_index != 0)
	    {
	      pgbuf_unfix_and_init_after_check (m_thread_p, page_ptr);
	      oos_error ("OOS reclaim rejected: chunk at oid={vol=%d,page=%d,slot=%d} has chunk_index=%d, expected 0",
			 OID_AS_ARGS (&ref.head_oid), header.chunk_index);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
	      return ER_HEAP_OOS_CORRUPTED_RECORD;
	    }
	  if (!OID_ISNULL (&header.next_chunk_oid))
	    {
	      pgbuf_unfix_and_init (m_thread_p, page_ptr);
	      return oos_delete_chain (m_thread_p, m_oos_vfid, ref, &outcome_out, &m_pending_hdr_updates, &header);
	    }
	  m_held_page = page_ptr;
	  m_held_vpid = ref_vpid;
	  m_held_modified = false;
	}

      error = oos_consume_test_reclaim_failure (m_thread_p);
      if (error != NO_ERROR)
	{
	  release_held_page ();
	  return error;
	}

      oos_log_delete_physical (m_thread_p, m_held_page, const_cast<VFID *> (&m_oos_vfid), ref.head_oid.slotid);

      PGSLOTID deleted_slotid = spage_delete (m_thread_p, m_held_page, ref.head_oid.slotid);
      if (deleted_slotid == NULL_SLOTID)
	{
	  ASSERT_ERROR_AND_SET (error);
	  oos_error ("spage_delete failed for volid=%d, pageid=%d, slotid=%d", OID_AS_ARGS (&ref.head_oid));
	  release_held_page ();
	  return error;
	}
      pgbuf_set_dirty (m_thread_p, m_held_page, DONT_FREE);
      m_held_modified = true;

      oos_debug ("deleted single-chunk chain in batch at oid={vol=%d,page=%d,slot=%d}", OID_AS_ARGS (&ref.head_oid));
      outcome_out = OOS_DELETE_RECLAIMED;
      return NO_ERROR;
    }

  private:
    THREAD_ENTRY *m_thread_p;
    VFID m_oos_vfid;
    PAGE_PTR m_held_page = NULL;
    VPID m_held_vpid = VPID_INITIALIZER;
    bool m_held_modified = false;
    cubmem::vector<oos_hdr_freespace_update> m_pending_hdr_updates { cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE) };
};

/*
 * oos_rv_reclaim_on_postpone () - run a committed reclaim intent (RVOOS_RECLAIM_POSTPONE)
 *
 *   return: NO_ERROR
 *   thread_p(in): thread entry
 *   rcv(in): the intent payload
 *
 * Runs after the deciding unit committed, at runtime or as a rerun by restart recovery. The reclaimer
 * converges on rerun, so a rerun of a finished or partly finished reclaim is safe. An intent that names
 * only the heap file (oos_log_heap_reclaim_intent) finds the OOS file in the heap header first; with logging
 * on, this thread holds no heap page here, so the wait for the header closes no latch cycle (CBRD-28012). A
 * malformed chain, or one with a page that cannot be read, is left and reported, and the others are reclaimed
 * (oos_reclaim_skip_if_permanent); so is an intent whose heap has no OOS file, or whose heap header cannot be read.
 * Any other error does not return: it stops the server before the postpone is marked done (oos_reclaim_fail_stop).
 * That includes a wait that timed out: unlike vacuum's notification consumer, a postpone has no later run to leave
 * it to (CBRD-28377).
 */
int
oos_rv_reclaim_on_postpone (THREAD_ENTRY *thread_p, LOG_RCV *rcv)
{
  oos_reclaim_intent_header header {};
  oos_chain_ref_vec refs (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  memseg_rv_reserve_enter ();
  int error = oos_unpack_reclaim_intent (rcv->data, rcv->length, header, refs);
  memseg_rv_reserve_leave ();
  if (error != NO_ERROR)
    {
      if (oos_reclaim_skip_if_permanent (error, header.oos_vfid, oos_chain_ref {oid_Null_oid, NULL_LSA}))
	{
	  /* The run-postpone system operation around this call must not be empty (log_sysop_commit_internal). */
	  log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
	}
      else
	{
	  oos_reclaim_fail_stop (thread_p, error, header.oos_vfid, oos_chain_ref {oid_Null_oid, NULL_LSA});
	}
      return NO_ERROR;
    }

#if defined(CUBRID_UNIT_TEST_ENABLED)
  void (*postpone_hook) (THREAD_ENTRY *) = oos_Test_reclaim_postpone_hook.load ();
  if (postpone_hook != NULL)
    {
      postpone_hook (thread_p);
    }
#endif

  /* A commit is not interruptible: an interrupt here would stop the server. For the same reason the page latches
   * wait even for a no-wait transaction (lock timeout 0), which would otherwise get a conditional latch and fail on
   * a busy page. */
  bool save_check_interrupt = logtb_set_check_interrupt (thread_p, false);
  int save_wait_msecs = pgbuf_force_latch_wait (thread_p);

  if (VFID_ISNULL (&header.oos_vfid))
    {
      /* The unit that decided held heap pages and named the heap file instead (oos_log_heap_reclaim_intent). With
       * logging on, this thread holds no heap page, so it may wait for the heap header. */
      error = oos_resolve_intent_vfid (thread_p, header);
      if (error != NO_ERROR)
	{
	  (void) logtb_set_thread_wait_msecs (thread_p, save_wait_msecs);
	  (void) logtb_set_check_interrupt (thread_p, save_check_interrupt);
	  oos_chain_ref first_ref = {oid_Null_oid, NULL_LSA};
	  if (!refs.empty ())
	    {
	      first_ref = refs.front ();
	    }
	  if (error == ER_IO_READ)
	    {
	      /* The header names the OOS file of every chain of the intent, so all of them are left. A rerun usually
	       * fails the same way (oos_reclaim_skip_if_permanent). */
	      oos_error ("OOS reclaim of committed intent skipped the chains of an intent whose heap header cannot be"
			 " read (error %d): heap %d|%d|%d, %d chains, first chain oid={vol=%d,page=%d,slot=%d} stamp"
			 " %lld|%d; the chains are left in place as a space leak", error,
			 (int) header.heap_hfid.vfid.volid, (int) header.heap_hfid.vfid.fileid,
			 (int) header.heap_hfid.hpgid, header.n_refs, OID_AS_ARGS (&first_ref.head_oid),
			 LSA_AS_ARGS (&first_ref.identity_stamp));
	      er_clear ();
	      /* The run-postpone system operation around this call must not be empty (log_sysop_commit_internal). */
	      log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
	    }
	  else if (oos_reclaim_skip_if_permanent (error, header.oos_vfid, first_ref))
	    {
	      /* The run-postpone system operation around this call must not be empty (log_sysop_commit_internal). */
	      log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
	    }
	  else
	    {
	      oos_reclaim_fail_stop (thread_p, error, header.oos_vfid, first_ref);
	    }
	  return NO_ERROR;
	}
    }

  int skipped_count = 0;
  int malformed_count = 0;
  oos_chain_ref first_skipped_ref = {oid_Null_oid, NULL_LSA};
  oos_delete_outcome first_skipped_outcome = OOS_DELETE_OUTCOME_UNKNOWN;
  if (refs.size () <= 1)
    {
      for (const oos_chain_ref &ref : refs)
	{
	  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
	  error = oos_delete (thread_p, header.oos_vfid, ref, &outcome);
	  if (error != NO_ERROR && oos_reclaim_skip_if_permanent (error, header.oos_vfid, ref))
	    {
	      malformed_count++;
	      continue;
	    }
	  if (error != NO_ERROR)
	    {
	      (void) logtb_set_thread_wait_msecs (thread_p, save_wait_msecs);
	      (void) logtb_set_check_interrupt (thread_p, save_check_interrupt);
	      oos_reclaim_fail_stop (thread_p, error, header.oos_vfid, ref);
	      return NO_ERROR;
	    }
	  if (outcome != OOS_DELETE_RECLAIMED)
	    {
	      if (skipped_count++ == 0)
		{
		  first_skipped_ref = ref;
		  first_skipped_outcome = outcome;
		}
	    }
	}
    }
  else
    {
      oos_reclaim_batch_context batch (thread_p, header.oos_vfid);
      for (const oos_chain_ref &ref : refs)
	{
	  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
	  error = batch.delete_ref (ref, outcome);
	  if (error != NO_ERROR && oos_reclaim_skip_if_permanent (error, header.oos_vfid, ref))
	    {
	      malformed_count++;
	      continue;
	    }
	  if (error != NO_ERROR)
	    {
	      batch.release_held_page ();
	      (void) logtb_set_thread_wait_msecs (thread_p, save_wait_msecs);
	      (void) logtb_set_check_interrupt (thread_p, save_check_interrupt);
	      oos_reclaim_fail_stop (thread_p, error, header.oos_vfid, ref);
	      return NO_ERROR;
	    }
	  if (outcome != OOS_DELETE_RECLAIMED)
	    {
	      if (skipped_count++ == 0)
		{
		  first_skipped_ref = ref;
		  first_skipped_outcome = outcome;
		}
	    }
	}
      batch.flush_header_updates ();
    }

  (void) logtb_set_thread_wait_msecs (thread_p, save_wait_msecs);
  (void) logtb_set_check_interrupt (thread_p, save_check_interrupt);

  if (skipped_count + malformed_count == (int) refs.size ())
    {
      /* No chain was reclaimed, as on the rerun of a finished reclaim. The run-postpone system operation around
       * this call must not be empty (log_sysop_commit_internal). A corrupted chain may already have logged the
       * deletes of the chunks after its corrupted one; one more empty record does no harm then. */
      log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
    }

  /* A restart rerun finds the chains its first run reclaimed gone; that is expected and stays quiet. */
  if (skipped_count > 0 && (header.flags & OOS_RECLAIM_DIAGNOSE_SKIPS) && LOG_ISRESTARTED ())
    {
      heap_oos_diagnose_skipped_cleanup (header.owner_oid, header.op_ctx, first_skipped_ref, first_skipped_outcome,
					 skipped_count);
    }
  return NO_ERROR;
}

/*
 * oos_rv_update_drop_on_postpone () - publish a committed UPDATE's dropped chains to vacuum
 *   (RVOOS_UPDATE_DROP_POSTPONE)
 *
 *   return: NO_ERROR
 *   thread_p(in): thread entry
 *   rcv(in): the drop payload
 *
 * Appends RVOOS_NOTIFY_VACUUM under the UPDATE's MVCCID. The caller, log_execute_run_postpone, wraps
 * this in a system operation that it ends as the run of this postpone, so a crash before that end
 * reruns it. A rerun may append a second notification for the same chains; the second reclaim finds
 * them gone and skips.
 */
int
oos_rv_update_drop_on_postpone (THREAD_ENTRY *thread_p, LOG_RCV *rcv)
{
  oos_update_drop_prefix prefix;
  oos_reclaim_intent_header header {};
  oos_chain_ref_vec refs (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));

  int error = ER_HEAP_OOS_CORRUPTED_RECORD;
  if (rcv->length > (int) sizeof (prefix))
    {
      std::memcpy (&prefix, rcv->data, sizeof (prefix));
      memseg_rv_reserve_enter ();
      error = oos_unpack_reclaim_intent (rcv->data + sizeof (prefix), rcv->length - (int) sizeof (prefix), header,
					 refs);
      memseg_rv_reserve_leave ();
    }
  if (error == NO_ERROR && (!MVCCID_IS_VALID (prefix.mvccid) || HFID_IS_NULL (&header.heap_hfid)))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      error = ER_HEAP_OOS_CORRUPTED_RECORD;
    }
  if (error != NO_ERROR)
    {
      if (oos_reclaim_skip_if_permanent (error, VFID {NULL_FILEID, NULL_VOLID}, oos_chain_ref {oid_Null_oid, NULL_LSA}))
	{
	  /* The run-postpone system operation around this call must not be empty (log_sysop_commit_internal). */
	  log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
	}
      else
	{
	  oos_reclaim_fail_stop (thread_p, error, VFID {NULL_FILEID, NULL_VOLID},
				 oos_chain_ref {oid_Null_oid, NULL_LSA});
	}
      return NO_ERROR;
    }

#if !defined (NDEBUG)
  {
    /* A system operation commit that runs this postpone would publish the drop while the transaction can still roll
     * the UPDATE back, and vacuum would reclaim chains the restored record references. The exception is an UPDATE
     * under the system operation's own subtransaction MVCCID (SELECT INCR on a row that is not the transaction's
     * own): that commit is final. */
    const LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
    assert (tdes == NULL || tdes->state != TRAN_UNACTIVE_TOPOPE_COMMITTED_WITH_POSTPONE
	    || prefix.mvccid != tdes->mvccinfo.id);
  }
#endif

  /* vacuum_info.vfid is the heap file: vacuum skips the notification when the table was dropped. */
  LOG_DATA_ADDR addr (&header.heap_hfid.vfid, NULL, -1);
  error = log_append_mvcc_undo_data_with_mvccid (thread_p, RVOOS_NOTIFY_VACUUM, &addr,
	  rcv->length - (int) sizeof (prefix), rcv->data + sizeof (prefix),
	  prefix.mvccid);
  if (error != NO_ERROR)
    {
      /* Without the notification vacuum never reclaims the chains; marking this postpone done would leak them. */
      oos_reclaim_fail_stop (thread_p, error, VFID {NULL_FILEID, NULL_VOLID},
			     refs.empty () ? oos_chain_ref {oid_Null_oid, NULL_LSA} : refs.front ());
      return NO_ERROR;
    }
#if defined(CUBRID_UNIT_TEST_ENABLED)
  if (oos_Test_exit_after_update_drop_notifications.load (std::memory_order_relaxed) > 0
      && oos_Test_exit_after_update_drop_notifications.fetch_sub (1, std::memory_order_relaxed) == 1)
    {
      /* A crash in the middle of the commit's postpones, after this notification reached the disk. */
      logpb_force_flush_pages (thread_p);
      std::_Exit (oos_Test_exit_after_update_drop_notifications_code);
    }
#endif
  return NO_ERROR;
}

/*
 * oos_reclaim_notified_chains () - vacuum's consumer of one RVOOS_NOTIFY_VACUUM record
 *
 *   return: NO_ERROR; ER_INTERRUPTED (shutdown), which leaves the block to be processed again; the error of
 *	     a failed heap header lookup for the OOS file (a latch timeout or a read error), which the caller
 *	     turns into a later run of the block, as vacuum does for a heap record (CBRD-27933); or, when
 *	     defer_transient is set, ER_VACUUM_OOS_RECLAIM_DEFERRED for a wait that timed out or a failed
 *	     allocation in the reclaim (oos_reclaim_error_is_transient), which the caller also turns into a later
 *	     run of the block (CBRD-28377). A malformed notification or chain, a chain with a page that cannot be
 *	     read, and a heap without an OOS file, are reported and skipped, because a rerun fails the same way
 *	     (oos_reclaim_skip_if_permanent). Any other reclaim failure stops the server (fail-stop), so the block
 *	     is processed again after restart
 *   thread_p(in): vacuum worker
 *   notify_data(in): undo data of the record
 *   notify_length(in): its length
 *   heap_hfid_out(out): heap file the notification names (for the caller's report of a failed lookup)
 *   deferred_heaps(in): heaps whose OOS file lookup or reclaim already failed in the caller's run of the block; may
 *			 be NULL. A notification that needs one of them is left for the next run without waiting again.
 *   defer_transient(in): the caller runs the block again when this call fails, as a vacuum worker does. Without
 *			  it a timed-out wait in the reclaim stops the server too.
 *
 * Vacuum reaches the record only once its MVCCID precedes every active snapshot, so no reader can still
 * reach the chains through the old version. A block retry or a rerun notification finds reclaimed
 * chains gone and skips them, and finishes a chain that a failed run left partly reclaimed.
 *
 * notify_data is read only by the unpack, into private copies, before the first page fix. The caller may
 * pass a pointer into its log page, which the page fixes below can rotate out, and an allocation failure of
 * the copy is handled as one in the reclaim.
 */
int
oos_reclaim_notified_chains (THREAD_ENTRY *thread_p, const char *notify_data, int notify_length, HFID *heap_hfid_out,
			     const oos_vfid_vec *deferred_heaps, bool defer_transient)
{
  oos_reclaim_intent_header header {};
  oos_chain_ref_vec refs (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  int error = oos_unpack_reclaim_intent (notify_data, notify_length, header, refs);
  if (error != NO_ERROR)
    {
      if (oos_reclaim_skip_if_permanent (error, header.oos_vfid, oos_chain_ref {oid_Null_oid, NULL_LSA}))
	{
	  return NO_ERROR;
	}
      if (defer_transient && oos_reclaim_error_is_transient (error))
	{
	  /* The notification names no file the caller can trust yet; *heap_hfid_out stays unset. */
	  HFID_SET_NULL (&header.heap_hfid);
	  VFID_SET_NULL (&header.oos_vfid);
	  return oos_reclaim_defer_notification (error, header);
	}
      oos_reclaim_fail_stop (thread_p, error, header.oos_vfid, oos_chain_ref {oid_Null_oid, NULL_LSA});
      return error;
    }
  *heap_hfid_out = header.heap_hfid;
  if (VFID_ISNULL (&header.oos_vfid))
    {
      if (deferred_heaps != NULL)
	{
	  for (const VFID &deferred : *deferred_heaps)
	    {
	      if (VFID_EQ (&deferred, &header.heap_hfid.vfid))
		{
		  /* The caller already left the block for a later run; that run reclaims these chains. */
		  return NO_ERROR;
		}
	    }
	}

      /* The UPDATE did not resolve the OOS file; vacuum holds no page and can fix the heap header. */
      const bool is_lob = (header.flags & OOS_RECLAIM_INTERNAL_LOB) != 0;
      VFID lob_vfid = VFID_INITIALIZER;
      bool found;
      if (FI_INSERTED (FI_TEST_VACUUM_OOS_HEADER_WAIT_TIMEOUT))
	{
	  /* A latch timeout stops debug builds in pgbuf_timed_sleep, so a busy header fails here at once instead. */
	  found = heap_oos_find_both_vfids_nowait (thread_p, &header.heap_hfid, &header.oos_vfid, &lob_vfid);
	  if (!found)
	    {
	      VPID header_vpid = { header.heap_hfid.hpgid, header.heap_hfid.vfid.volid };
	      (void) FI_TEST_ARG (thread_p, FI_TEST_VACUUM_OOS_HEADER_WAIT_TIMEOUT, &header_vpid, 0);
	    }
	}
      else
	{
	  found = heap_oos_find_both_vfids (thread_p, &header.heap_hfid, &header.oos_vfid, &lob_vfid);
	}
      if (found && is_lob)
	{
	  header.oos_vfid = lob_vfid;
	}
      if (!found)
	{
	  /* A false return sets the error. A busy or unreadable heap header is not a reclaim failure: the block runs
	   * again later, as vacuum does when it cannot look up the OOS file of a heap record (CBRD-27933). */
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
      else if (VFID_ISNULL (&header.oos_vfid))
	{
	  /* Chains exist, so the heap must have an OOS file; a dropped table never reaches here. A rerun finds the
	   * same heap header, so report the notification and leave its chains. The lookup set no error; an older
	   * one may still be set, and the caller must not take it for this call's. */
	  oos_error ("vacuum skipped an OOS notification of heap %d|%d: the heap has no OOS file; %d chains are left",
		     VFID_AS_ARGS (&header.heap_hfid.vfid), (int) refs.size ());
	  er_clear ();
	  return NO_ERROR;
	}
    }
  if (refs.size () <= 1)
    {
      for (const oos_chain_ref &ref : refs)
	{
	  error = oos_delete (thread_p, header.oos_vfid, ref);
	  if (error == ER_INTERRUPTED)
	    {
	      /* Vacuum is shutting down; the block is not marked done and is processed again after restart. */
	      return error;
	    }
	  if (error != NO_ERROR && oos_reclaim_skip_if_permanent (error, header.oos_vfid, ref))
	    {
	      continue;
	    }
	  if (error != NO_ERROR && defer_transient && oos_reclaim_error_is_transient (error))
	    {
	      /* The block is not marked done, so the notification stays; its next run finishes this chain and
	       * reclaims the ones after it (CBRD-28377). */
	      return oos_reclaim_defer_notification (error, header);
	    }
	  if (error != NO_ERROR)
	    {
	      /* Completing the block would mark the notification done and leak the chunks for good. */
	      oos_reclaim_fail_stop (thread_p, error, header.oos_vfid, ref);
	      return error;
	    }
	}
    }
  else
    {
      oos_reclaim_batch_context batch (thread_p, header.oos_vfid);
      for (const oos_chain_ref &ref : refs)
	{
	  oos_delete_outcome outcome = OOS_DELETE_OUTCOME_UNKNOWN;
	  error = batch.delete_ref (ref, outcome);
	  if (error == ER_INTERRUPTED)
	    {
	      /* Vacuum is shutting down; the block is not marked done and is processed again after restart. */
	      batch.release_held_page ();
	      return error;
	    }
	  if (error != NO_ERROR && oos_reclaim_skip_if_permanent (error, header.oos_vfid, ref))
	    {
	      continue;
	    }
	  if (error != NO_ERROR && defer_transient && oos_reclaim_error_is_transient (error))
	    {
	      /* The block is not marked done, so the notification stays; its next run finishes this chain and
	       * reclaims the ones after it (CBRD-28377). */
	      batch.flush_header_updates ();
	      return oos_reclaim_defer_notification (error, header);
	    }
	  if (error != NO_ERROR)
	    {
	      /* Completing the block would mark the notification done and leak the chunks for good. */
	      batch.release_held_page ();
	      oos_reclaim_fail_stop (thread_p, error, header.oos_vfid, ref);
	      return error;
	    }
	}
      batch.flush_header_updates ();
    }
  return NO_ERROR;
}

void
oos_rv_dump_reclaim_intent (FILE *fp, int length, void *data)
{
  oos_reclaim_intent_header header {};
  oos_chain_ref_vec refs (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  if (oos_unpack_reclaim_intent ((const char *) data, length, header, refs) != NO_ERROR)
    {
      er_clear ();
      fprintf (fp, "  malformed OOS reclaim intent of %d bytes\n", length);
      return;
    }
  /* The arguments are spelled out rather than given with VFID_AS_ARGS and the like, whose expansion cppcheck does
   * not see when it counts them against the format. */
  fprintf (fp, "  OOS file %d|%d, heap %d|%d|%d, owner %d|%d|%d, op %s, flags %d, %d chains:\n",
	   (int) header.oos_vfid.volid, (int) header.oos_vfid.fileid, (int) header.heap_hfid.vfid.volid,
	   (int) header.heap_hfid.vfid.fileid, (int) header.heap_hfid.hpgid, (int) header.owner_oid.volid,
	   (int) header.owner_oid.pageid,
	   (int) header.owner_oid.slotid, header.op_ctx, header.flags, header.n_refs);
  for (const oos_chain_ref &ref : refs)
    {
      fprintf (fp, "    head %d|%d|%d stamp %lld|%d\n", (int) ref.head_oid.volid, (int) ref.head_oid.pageid,
	       (int) ref.head_oid.slotid, (long long int) ref.identity_stamp.pageid, (int) ref.identity_stamp.offset);
    }
}

/*
 * oos_get_identity_stamp () - Read the identity stamp the head chunk at head_oid currently carries.
 *
 *   return: NO_ERROR, or an error when the page is deallocated or no longer an OOS page, or the slot
 *           is absent. Unlike oos_delete, an absent target is an error here: the caller asks about a
 *           chunk it knows to exist, to build a correct chain reference for a test or a diagnostic.
 *   thread_p(in): thread entry
 *   head_oid(in): OID of the head chunk
 *   identity_stamp_out(out): the stamp stored in the chunk header
 *
 * NOTE: Production callers never read the stamp back from storage: they take it from the insert
 *       request output when the chain is created and from the owning heap record's OOS inline stub
 *       afterwards. This accessor is not a pre-delete probe; oos_delete verifies identity itself.
 */
int
oos_get_identity_stamp (THREAD_ENTRY *thread_p, const OID &head_oid, LOG_LSA *identity_stamp_out)
{
  assert (identity_stamp_out != NULL);
  LSA_SET_NULL (identity_stamp_out);

  /* Tolerate a deallocated or retyped page the same way oos_get_length does: a vacuumed reference
   * must report an error rather than trip the dead-page assert inside pgbuf_fix or read a non-OOS
   * page as a slotted page. */
  PAGE_PTR page_ptr = NULL;
  int err = oos_fix_page_if_oos (thread_p, head_oid, PGBUF_LATCH_READ, page_ptr);
  if (err != NO_ERROR)
    {
      return err;
    }
  if (page_ptr == nullptr)
    {
      oos_error ("oos_get_identity_stamp: page deallocated or no longer an OOS page at oid={vol=%d,page=%d,slot=%d}",
		 OID_AS_ARGS (&head_oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }
  scope_exit page_unfixer ([&]()
  {
    pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
  });

  OOS_RECDES oos_recdes = RECDES_INITIALIZER;
  SCAN_CODE code = spage_get_record (thread_p, page_ptr, head_oid.slotid, &oos_recdes, PEEK);
  if (code != S_SUCCESS)
    {
      oos_error ("oos_get_identity_stamp: spage_get_record failed (code=%d) at oid={vol=%d,page=%d,slot=%d}",
		 (int) code, OID_AS_ARGS (&head_oid));
      if (er_errid () == NO_ERROR)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	}
      return er_errid ();
    }

  if (oos_recdes.length < OOS_RECORD_HEADER_SIZE)
    {
      oos_error ("oos_get_identity_stamp: OOS record smaller than header (len=%d) at oid={vol=%d,page=%d,slot=%d}",
		 oos_recdes.length, OID_AS_ARGS (&head_oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return ER_HEAP_OOS_CORRUPTED_RECORD;
    }

  OOS_RECORD_HEADER header;
  std::memcpy (&header, oos_recdes.data, OOS_RECORD_HEADER_SIZE);
  *identity_stamp_out = header.identity_stamp;

  return NO_ERROR;
}

// TODO: since this value never changes, we can make it a constant or static variable,
// and make it initialized only once in something like oos_boot().
STATIC_INLINE __attribute__ ((ALWAYS_INLINE)) int
oos_get_max_chunk_size_within_page ()
{
  // TODO: fix bug for spage_max_record_size returning incorrect size, which is out of scope for OOS project.
  const int actual_upper_limit = DB_ALIGN_BELOW (spage_max_record_size (), OOS_ALIGNMENT);

  return actual_upper_limit - (int)sizeof (OOS_RECORD_HEADER);
}

/*
 * oos_needs_repl_tracking () - check whether OOS replication boundary markers should be logged
 *
 * return: true if the master should emit OOS replication markers
 *
 *   thread_p(in): thread entry
 *
 * Note:
 *   Only the master writes replication boundary markers. The log applier replays
 *   OOS inserts on the slave, but it must not generate another dummy OOS record
 *   while applying replicated data.
 */
static bool
oos_needs_repl_tracking (THREAD_ENTRY *thread_p)
{
  return !LOG_CHECK_LOG_APPLIER (thread_p) && log_does_allow_replication () == true;
}

/* Deletes the chunk at rcv->offset, evicts the page's bestspace hint and, when the page is now
 * empty, adds it to the emptied-page set of oos_vfid, or of the file the hint names when oos_vfid is
 * NULL. */
static int
oos_rv_delete_chunk (THREAD_ENTRY *thread_p, LOG_RCV *rcv, const VFID *oos_vfid)
{
  INT16 slotid;

  slotid = rcv->offset;
  PGSLOTID deleted_slotid = spage_delete (thread_p, rcv->pgptr, slotid);
  if (deleted_slotid == NULL_SLOTID)
    {
      assert (false);
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return er_errid ();
    }
  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);

  VPID page_vpid;
  pgbuf_get_vpid (rcv->pgptr, &page_vpid);
  const bool emptied = spage_number_of_records (rcv->pgptr) == 0;
  if (emptied && oos_vfid != NULL)
    {
      oos_reclaim_add_emptied (*oos_vfid, page_vpid);
    }
  (void) oos_stats_del_bestspace_by_vpid (thread_p, &page_vpid, emptied && oos_vfid == NULL);

  return NO_ERROR;
}

/* Redo of RVOOS_DELETE. It runs at restart, when every file is unknown until its first lap. */
int
oos_rv_redo_delete (THREAD_ENTRY *thread_p, LOG_RCV *rcv)
{
  return oos_rv_delete_chunk (thread_p, rcv, NULL);
}

/* Undo of RVOOS_INSERT, at a rollback or at restart. The undo image names the file; a record without
 * one falls back to the bestspace hint. The page stays WRITE-latched until the undo ends, so a growth
 * that checks it meanwhile finds it busy and keeps it in the set (Work818). */
int
oos_rv_undo_insert (THREAD_ENTRY *thread_p, LOG_RCV *rcv)
{
  VFID oos_vfid;
  const bool has_vfid = rcv->length == (int) sizeof (oos_vfid);
  if (has_vfid)
    {
      std::memcpy (&oos_vfid, rcv->data, sizeof (oos_vfid));
    }
  return oos_rv_delete_chunk (thread_p, rcv, has_vfid ? &oos_vfid : NULL);
}

int
oos_rv_redo_insert (THREAD_ENTRY *thread_p, LOG_RCV *rcv)
{
  INT16 slotid;
  RECDES recdes;
  int sp_success;

  slotid = rcv->offset;
  recdes.type = * (INT16 *) (rcv->data);
  recdes.data = (char *) (rcv->data) + sizeof (recdes.type);
  recdes.area_size = recdes.length = rcv->length - sizeof (recdes.type);

  assert (recdes.type == REC_HOME);

  sp_success = spage_insert_for_recovery (thread_p, rcv->pgptr, slotid, &recdes);
  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);

  if (sp_success != SP_SUCCESS)
    {
      /* Unable to redo insertion */
      if (sp_success != SP_ERROR)
	{
	  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	}
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  return NO_ERROR;
}

INT64
oos_get_length (THREAD_ENTRY *thread_p, const OID &oid)
{
  const auto [pageid, slotid, volid] = oid;

  /* Tolerate a deallocated or retyped page: vacuum may have reclaimed it and the file may have reused
   * it, so a vacuumed OID must report "gone" rather than trip the dead-page assert or read a non-OOS
   * page as a slotted page. */
  PAGE_PTR page_ptr = NULL;
  int err = oos_fix_page_if_oos (thread_p, oid, PGBUF_LATCH_READ, page_ptr);
  if (err != NO_ERROR)
    {
      /* An operational failure (I/O, interrupt) is not a bug, so it is reported and not asserted. */
      oos_error ("oos_get_length: page fix failed for volid=%d, pageid=%d", volid, pageid);
      assert_release_error (er_errid () != NO_ERROR);
      return -1;
    }
  if (page_ptr == nullptr)
    {
      oos_error ("oos_get_length: page deallocated or no longer an OOS page for volid=%d, pageid=%d", volid, pageid);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return -1;
    }

  auto page_unfixer = make_scope_exit ([&]()
  {
    pgbuf_unfix_and_init_after_check (thread_p, page_ptr);
  });

  OOS_RECDES oos_recdes;
  SCAN_CODE code = spage_get_record (thread_p, page_ptr, slotid, &oos_recdes, PEEK);
  if (code != S_SUCCESS)
    {
      oos_error ("oos_get_length: spage_get_record failed for volid=%d, pageid=%d, slotid=%d",
		 volid, pageid, slotid);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return -1;
    }

  assert (oos_recdes.length >= OOS_RECORD_HEADER_SIZE);
  if (oos_recdes.length < OOS_RECORD_HEADER_SIZE)
    {
      oos_error ("oos_get_length: OOS record smaller than header (len=%d) at oid={vol=%d,page=%d,slot=%d}",
		 oos_recdes.length, OID_AS_ARGS (&oid));
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_OOS_CORRUPTED_RECORD, 0);
      return -1;
    }

  OOS_RECORD_HEADER header;
  std::memcpy (&header, oos_recdes.data, sizeof (OOS_RECORD_HEADER));

  return header.total_data_length;
}

#if defined(CUBRID_UNIT_TEST_ENABLED)
/*
 * xoos_get_stats_by_class_oid () - Resolve a class OID to its OOS file for SQL unit tests.
 */
int
xoos_get_stats_by_class_oid (THREAD_ENTRY *thread_p, const OID *class_oid, OOS_STATS_INFO *out)
{
  if (class_oid == NULL || out == NULL || OID_ISNULL (class_oid))
    {
      return ER_OBJ_INVALID_ARGUMENTS;
    }

  memset (out, 0, sizeof (*out));
  out->page_size = DB_PAGESIZE;
  VFID_SET_NULL (&out->oos_vfid);

  HFID hfid;
  bool hfid_found = false;
  HFID_SET_NULL (&hfid);
  if (heap_get_class_info (thread_p, class_oid, &hfid, NULL, &hfid_found) != NO_ERROR)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }
  if (!hfid_found)
    {
      return NO_ERROR;
    }

  VFID oos_vfid;
  VFID_SET_NULL (&oos_vfid);
  if (!heap_oos_find_vfid (thread_p, &hfid, &oos_vfid, false))
    {
      int errid = er_errid ();
      return errid == NO_ERROR ? NO_ERROR : errid;
    }
  if (VFID_ISNULL (&oos_vfid))
    {
      return NO_ERROR;
    }

  return oos_get_stats_by_vfid (thread_p, oos_vfid, out);
}
#endif /* CUBRID_UNIT_TEST_ENABLED */


/*
 * oos_get_stats_by_vfid () - Collect live-record statistics for an OOS file.
 *   Used by SHOW HEAP OOS and by unit-test heaps.
 */
int
oos_get_stats_by_vfid (THREAD_ENTRY *thread_p, const VFID &oos_vfid, OOS_STATS_INFO *out)
{
  if (out == NULL || VFID_ISNULL (&oos_vfid))
    {
      return ER_OBJ_INVALID_ARGUMENTS;
    }

  memset (out, 0, sizeof (*out));
  out->page_size = DB_PAGESIZE;
  out->has_oos_file = 1;
  out->oos_vfid = oos_vfid;

  int num_user_pages = 0;
  if (file_get_num_user_pages (thread_p, &oos_vfid, &num_user_pages) != NO_ERROR)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }
  out->num_user_pages = num_user_pages;

  /* OOS_HDR_STATS.estimates is a lazy best-space hint (updated only by sync scan),
   * so for accurate live counts we walk every page and sum spage statistics. */
  VPID hdr_vpid;
  VPID_SET_NULL (&hdr_vpid);
  if (file_get_sticky_first_page (thread_p, &oos_vfid, &hdr_vpid) != NO_ERROR)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }

  cubmem::vector<VPID> scan_vpids (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  if (oos_collect_data_page_vpids (thread_p, &oos_vfid, scan_vpids) != NO_ERROR)
    {
      ASSERT_ERROR ();
      return er_errid ();
    }

  INT64 total_recs = 0;
  INT64 total_sumlen = 0;
  for (const VPID &scan_vpid : scan_vpids)
    {
      if (!VPID_ISNULL (&hdr_vpid) && VPID_EQ (&scan_vpid, &hdr_vpid))
	{
	  continue;		/* skip header page — no user records */
	}

      PAGE_PTR page_ptr = pgbuf_fix (thread_p, &scan_vpid, OLD_PAGE_MAYBE_DEALLOCATED,
				     PGBUF_LATCH_READ, PGBUF_CONDITIONAL_LATCH);
      if (page_ptr == NULL)
	{
	  er_clear ();
	  continue;		/* page busy or concurrently deallocated — accept a slight undercount */
	}

      if (pgbuf_get_page_ptype (thread_p, page_ptr) != PAGE_OOS)
	{
	  pgbuf_unfix_and_init (thread_p, page_ptr);
	  continue;
	}

      /* Walk slots explicitly: spage_collect_statistics skips slot 0 (a heap-page
       * assumption where slot 0 holds the header record), but OOS data pages keep
       * records starting at slot 0, so it undercounts by one record per page. */
      PGSLOTID slotid = -1;
      RECDES slot_recdes;
      while (spage_next_record (page_ptr, &slotid, &slot_recdes, PEEK) == S_SUCCESS)
	{
	  total_recs++;
	  total_sumlen += slot_recdes.length;
	}
      pgbuf_unfix_and_init (thread_p, page_ptr);
    }

  out->num_recs = (int) total_recs;
  out->recs_sumlen = total_sumlen;

  return NO_ERROR;
}

// ****************************************************************************
// checkdb
// ****************************************************************************

/*
 * oos_check_record_in_page () - checkdb: does the record a slot gives end inside its page?
 *
 *   return: true when the record lies inside the page
 *   page_ptr(in): the slotted page
 *   recdes(in): the record, peeked from the page
 *
 * A peek takes the offset and the length the slot stores as they are, so a damaged slot can give a record that reaches
 * past the page, and reading its header would read the memory after the page. The bound is the one the slotted page
 * applies when it copies a record (SPAGE_OVERFLOW).
 */
static bool
oos_check_record_in_page (PAGE_PTR page_ptr, const RECDES &recdes)
{
  const std::ptrdiff_t offset = recdes.data - (const char *) page_ptr;

  return offset >= 0 && recdes.length >= 0 && offset + recdes.length <= DB_PAGESIZE;
}

/*
 * oos_check_peek_chunk () - checkdb: read the header of the chunk at oid
 *
 *   return: NO_ERROR, or the error of an operational failure (I/O, interrupt)
 *   thread_p(in): thread entry
 *   oid(in): OID of the chunk
 *   header_out(out): the chunk header, when verdict_out is OOS_CHECK_CHAIN_OK
 *   record_length_out(out): the length of the record in the slot, header included, when a record is there
 *   verdict_out(out): OOS_CHECK_CHAIN_OK when a record of at least a chunk header occupies the slot, or why none does
 *
 * The page is fixed with the deallocation-tolerant fix and its type is checked before it is read as a slotted page.
 * An empty slot is a verdict here, so the slot is looked up without the checks that report it as an error. A peek
 * does not check that the record ends inside the page, so a damaged slot is a verdict too (oos_check_record_in_page).
 */
static int
oos_check_peek_chunk (THREAD_ENTRY *thread_p, const OID &oid, OOS_RECORD_HEADER &header_out, int &record_length_out,
		      oos_check_verdict &verdict_out)
{
  PAGE_PTR page_ptr = NULL;
  int error = oos_fix_page_if_oos (thread_p, oid, PGBUF_LATCH_READ, page_ptr);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (page_ptr == NULL)
    {
      verdict_out = OOS_CHECK_PAGE_GONE;
      return NO_ERROR;
    }

  OOS_RECDES oos_recdes = RECDES_INITIALIZER;
  const SPAGE_SLOT *slot_p = spage_get_slot (page_ptr, oid.slotid);
  bool slot_empty = (slot_p == NULL || slot_p->record_type == REC_UNKNOWN || slot_p->record_type == REC_MARKDELETED
		     || slot_p->record_type == REC_DELETED_WILL_REUSE);
  if (!slot_empty && spage_get_record (thread_p, page_ptr, oid.slotid, &oos_recdes, PEEK) != S_SUCCESS)
    {
      /* only a slot whose offset is out of the page fails here; it holds no record either */
      er_clear ();
      slot_empty = true;
    }
  if (slot_empty)
    {
      pgbuf_unfix_and_init (thread_p, page_ptr);
      verdict_out = OOS_CHECK_SLOT_EMPTY;
      return NO_ERROR;
    }

  record_length_out = oos_recdes.length;
  if (!oos_check_record_in_page (page_ptr, oos_recdes))
    {
      pgbuf_unfix_and_init (thread_p, page_ptr);
      verdict_out = OOS_CHECK_RECORD_OUT_OF_PAGE;
      return NO_ERROR;
    }
  if (oos_recdes.length < OOS_RECORD_HEADER_SIZE)
    {
      pgbuf_unfix_and_init (thread_p, page_ptr);
      verdict_out = OOS_CHECK_SHORT_RECORD;
      return NO_ERROR;
    }

  std::memcpy (&header_out, oos_recdes.data, OOS_RECORD_HEADER_SIZE);
  pgbuf_unfix_and_init (thread_p, page_ptr);
  verdict_out = OOS_CHECK_CHAIN_OK;
  return NO_ERROR;
}

/*
 * oos_check_chain () - checkdb: check the chain an OOS inline stub names, reading the chunk headers only
 *
 *   return: NO_ERROR when the check reached a verdict, or the error of an operational failure (I/O, interrupt)
 *   thread_p(in): thread entry
 *   ref(in): head OOS OID and identity stamp the stub stores
 *   length(in): value length the stub stores
 *   report_out(out): the verdict, and the chunk it is about
 *
 * NOTE: The rules are those of oos_read, chunk indexes growing by one (checkdb sees no internal LOB chain), and a
 *       link is followed, as the reclaimer does, only into a slot that carries the stamp the link stores. Identity is
 *       checked first at every chunk, because a chunk that carries another stamp belongs to another chain and its
 *       other properties say nothing about this one. Only one OOS page is fixed at a time. The caller keeps the
 *       owning heap record from changing (the heap page latch): the chains a record names are reclaimed only after
 *       the record no longer names them.
 */
int
oos_check_chain (THREAD_ENTRY *thread_p, const oos_chain_ref &ref, DB_BIGINT length, oos_check_report &report_out)
{
  /* A chain holds at most one chunk per DB_PAGESIZE / 2 bytes of payload; the bound stops a link cycle. */
  const INT64 max_chunks = (INT64) MAX (length, 0) / (DB_PAGESIZE / 2) + 2;
  oos_chain_ref expected = ref;
  INT64 data_length = 0;

  report_out.verdict = OOS_CHECK_CHAIN_OK;
  report_out.chunk_index = 0;
  report_out.chunk_oid = ref.head_oid;
  LSA_SET_NULL (&report_out.expected_stamp);
  LSA_SET_NULL (&report_out.found_stamp);
  report_out.expected = 0;
  report_out.found = 0;

  for (int index = 0;; index++)
    {
      OOS_RECORD_HEADER header;
      int record_length = 0;
      oos_check_verdict verdict = OOS_CHECK_CHAIN_OK;

      report_out.chunk_index = index;
      report_out.chunk_oid = expected.head_oid;
      if (index >= max_chunks)
	{
	  report_out.verdict = OOS_CHECK_TOO_MANY_CHUNKS;
	  report_out.expected = max_chunks;
	  return NO_ERROR;
	}

      int error = oos_check_peek_chunk (thread_p, expected.head_oid, header, record_length, verdict);
      if (error != NO_ERROR)
	{
	  return error;
	}
      if (verdict != OOS_CHECK_CHAIN_OK)
	{
	  report_out.verdict = verdict;
	  report_out.found = record_length;
	  return NO_ERROR;
	}

      if (!LSA_EQ (&header.identity_stamp, &expected.identity_stamp))
	{
	  report_out.verdict = OOS_CHECK_STAMP_MISMATCH;
	  report_out.expected_stamp = expected.identity_stamp;
	  report_out.found_stamp = header.identity_stamp;
	  return NO_ERROR;
	}
      if (header.chunk_index != index)
	{
	  report_out.verdict = OOS_CHECK_BAD_CHUNK_INDEX;
	  report_out.expected = index;
	  report_out.found = header.chunk_index;
	  return NO_ERROR;
	}
      if (header.total_data_length != length)
	{
	  report_out.verdict = OOS_CHECK_BAD_TOTAL_LENGTH;
	  report_out.expected = length;
	  report_out.found = header.total_data_length;
	  return NO_ERROR;
	}
      if (record_length == OOS_RECORD_HEADER_SIZE)
	{
	  report_out.verdict = OOS_CHECK_EMPTY_CHUNK;
	  return NO_ERROR;
	}

      data_length += record_length - OOS_RECORD_HEADER_SIZE;
      if (data_length > length || (OID_ISNULL (&header.next_chunk_oid) && data_length != length))
	{
	  report_out.verdict = OOS_CHECK_BAD_DATA_LENGTH;
	  report_out.expected = length;
	  report_out.found = data_length;
	  return NO_ERROR;
	}
      if (OID_ISNULL (&header.next_chunk_oid))
	{
	  return NO_ERROR;
	}

      expected.head_oid = header.next_chunk_oid;
      expected.identity_stamp = header.next_chunk_stamp;
    }
}

/*
 * oos_check_describe () - checkdb: describe a verdict of oos_check_chain in English
 *
 *   report(in): the report oos_check_chain filled
 *   buf(out): the description, without a final period
 *   buf_size(in): size of buf
 */
void
oos_check_describe (const oos_check_report &report, char *buf, std::size_t buf_size)
{
  char chunk[64];

  if (report.chunk_index == 0)
    {
      (void) snprintf (chunk, sizeof (chunk), "the head chunk");
    }
  else
    {
      (void) snprintf (chunk, sizeof (chunk), "chunk %d at OOS OID %d|%d|%d", report.chunk_index,
		       OID_AS_ARGS (&report.chunk_oid));
    }

  switch (report.verdict)
    {
    case OOS_CHECK_CHAIN_OK:
      (void) snprintf (buf, buf_size, "no problem");
      break;
    case OOS_CHECK_PAGE_GONE:
      (void) snprintf (buf, buf_size, "%s is gone: its page is deallocated or is no longer an OOS page", chunk);
      break;
    case OOS_CHECK_SLOT_EMPTY:
      (void) snprintf (buf, buf_size, "%s is gone: its slot holds no record", chunk);
      break;
    case OOS_CHECK_SHORT_RECORD:
      (void) snprintf (buf, buf_size, "%s is a record of %lld bytes, shorter than a chunk header", chunk,
		       (long long) report.found);
      break;
    case OOS_CHECK_RECORD_OUT_OF_PAGE:
      (void) snprintf (buf, buf_size, "%s is a record of %lld bytes that reaches past the end of its page", chunk,
		       (long long) report.found);
      break;
    case OOS_CHECK_STAMP_MISMATCH:
      (void) snprintf (buf, buf_size, "%s carries identity stamp %lld|%d instead of %lld|%d, so its slot holds a chunk"
		       " of another chain", chunk, (long long) report.found_stamp.pageid, (int) report.found_stamp.offset,
		       (long long) report.expected_stamp.pageid, (int) report.expected_stamp.offset);
      break;
    case OOS_CHECK_BAD_CHUNK_INDEX:
      (void) snprintf (buf, buf_size, "%s has chunk index %lld instead of %lld", chunk, (long long) report.found,
		       (long long) report.expected);
      break;
    case OOS_CHECK_BAD_TOTAL_LENGTH:
      (void) snprintf (buf, buf_size, "%s stores value length %lld instead of %lld", chunk, (long long) report.found,
		       (long long) report.expected);
      break;
    case OOS_CHECK_EMPTY_CHUNK:
      (void) snprintf (buf, buf_size, "%s holds no data", chunk);
      break;
    case OOS_CHECK_BAD_DATA_LENGTH:
      (void) snprintf (buf, buf_size, "the chunks up to %s hold %lld bytes, but the value length is %lld", chunk,
		       (long long) report.found, (long long) report.expected);
      break;
    case OOS_CHECK_TOO_MANY_CHUNKS:
      (void) snprintf (buf, buf_size, "the links do not end within %lld chunks", (long long) report.expected);
      break;
    default:
      assert (false);
      (void) snprintf (buf, buf_size, "unknown verdict %d", (int) report.verdict);
      break;
    }
}

/*
 * oos_check_find_unreferenced_heads () - checkdb: list the chain heads of an OOS file that no reference names
 *
 *   return: NO_ERROR or the error of an operational failure (I/O, interrupt, memory)
 *   thread_p(in): thread entry
 *   oos_vfid(in): OOS file
 *   sorted_refs(in): the chain references the records of the owning heap file store, sorted by oos_chain_ref_less
 *   unreferenced_out(out): every chunk with chunk index 0 whose OID and identity stamp no reference has is appended
 *
 * NOTE: The data pages are read from the file's sector table, so every page the file owns is visited, including one a
 *       broken chain no longer leads to. The result is exact only while nothing writes the file and no reclaim of its
 *       chains is pending; the caller checks that. A head whose chain lost its tail to an interrupted reclaim is listed
 *       as well: no record names it either.
 */
int
oos_check_find_unreferenced_heads (THREAD_ENTRY *thread_p, const VFID &oos_vfid,
				   const oos_chain_ref_vec &sorted_refs,
				   oos_check_head_vec &unreferenced_out)
{
  VPID hdr_vpid;
  VPID_SET_NULL (&hdr_vpid);
  int error = file_get_sticky_first_page (thread_p, &oos_vfid, &hdr_vpid);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error;
    }

  cubmem::vector<VPID> vpids (cubmem::req_heap_id (SHMEM_ID_OOS_BESTSPACE));
  error = oos_collect_data_page_vpids (thread_p, &oos_vfid, vpids);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error;
    }

  for (const VPID &vpid : vpids)
    {
      if (VPID_EQ (&vpid, &hdr_vpid))
	{
	  /* the header page holds no chunk */
	  continue;
	}

      PAGE_PTR page_ptr = NULL;
      OID oid = { vpid.pageid, NULL_SLOTID, vpid.volid };
      error = oos_fix_page_if_oos (thread_p, oid, PGBUF_LATCH_READ, page_ptr);
      if (error != NO_ERROR)
	{
	  return error;
	}
      if (page_ptr == NULL)
	{
	  /* the page is allocated but was never formatted as an OOS page */
	  continue;
	}

      RECDES recdes = RECDES_INITIALIZER;
      PGSLOTID slotid = NULL_SLOTID;
      while (spage_next_record (page_ptr, &slotid, &recdes, PEEK) == S_SUCCESS)
	{
	  OOS_RECORD_HEADER header;
	  if (recdes.length < OOS_RECORD_HEADER_SIZE || !oos_check_record_in_page (page_ptr, recdes))
	    {
	      /* not a chunk, or a damaged slot; a chain whose link names it is reported by the reference check */
	      continue;
	    }
	  std::memcpy (&header, recdes.data, OOS_RECORD_HEADER_SIZE);
	  if (header.chunk_index != 0)
	    {
	      continue;
	    }

	  oos_chain_ref head = { { vpid.pageid, (short) slotid, vpid.volid }, header.identity_stamp };
	  if (std::binary_search (sorted_refs.begin (), sorted_refs.end (), head, oos_chain_ref_less))
	    {
	      continue;
	    }
	  try
	    {
	      /* an OOS file holds no value of 2 GB or more; only an Internal LOB chain needs the INT64 length */
	      unreferenced_out.push_back ({ head, (int) header.total_data_length });
	    }
	  catch (const std::bad_alloc &)
	    {
	      pgbuf_unfix_and_init (thread_p, page_ptr);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (oos_check_head));
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      pgbuf_unfix_and_init (thread_p, page_ptr);
    }

  return NO_ERROR;
}

#if defined(CUBRID_UNIT_TEST_ENABLED)
int
bridge_oos_get_max_chunk_size_within_page ()
{
  return oos_get_max_chunk_size_within_page ();
}

const auto_unfix_page_ptr
bridge_oos_find_best_page (THREAD_ENTRY *thread_p, const VFID &oos_vfid, const int rec_length,
			   VPID &vpid)
{
  return oos_find_best_page (thread_p, oos_vfid, rec_length, vpid);
}

OOS_STATS_ENTRY *
bridge_oos_stats_add_bestspace (THREAD_ENTRY *thread_p, const VFID *vfid, VPID *vpid, int freespace)
{
  return oos_stats_add_bestspace (thread_p, vfid, vpid, freespace);
}

int
bridge_oos_stats_del_bestspace_by_vpid (THREAD_ENTRY *thread_p, VPID *vpid)
{
  return oos_stats_del_bestspace_by_vpid (thread_p, vpid);
}

int
bridge_oos_stats_del_bestspace_by_vfid (THREAD_ENTRY *thread_p, const VFID *vfid)
{
  return oos_stats_del_bestspace_by_vfid (thread_p, vfid);
}

bool
bridge_oos_stats_has_bestspace_for_vfid (const VFID *vfid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  const bool found = mht_get (oos_Bestspace->vfid_ht, vfid) != NULL;
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  return found;
}

OOS_HDR_STATS *
bridge_oos_get_header_stats_ptr (THREAD_ENTRY *thread_p, PAGE_PTR page_header)
{
  return oos_get_header_stats_ptr (thread_p, page_header);
}

void
bridge_oos_stats_put_second_best (OOS_HDR_STATS *oos_hdr, VPID *vpid)
{
  oos_stats_put_second_best (oos_hdr, vpid);
}

bool
bridge_oos_stats_get_second_best (OOS_HDR_STATS *oos_hdr, VPID *vpid)
{
  return oos_stats_get_second_best (oos_hdr, vpid);
}

int
bridge_oos_stats_sync_bestspace (THREAD_ENTRY *thread_p, const VFID *vfid,
				 OOS_HDR_STATS *oos_hdr, VPID *hdr_vpid,
				 bool scan_all)
{
  return oos_stats_sync_bestspace (thread_p, vfid, oos_hdr, hdr_vpid, scan_all);
}

OOS_FINDSPACE
bridge_oos_stats_find_page_in_bestspace (THREAD_ENTRY *thread_p, const VFID *vfid,
    OOS_BESTSPACE *bestspace, int *idx_badspace,
    int needed_space, VPID *out_vpid,
    PAGE_PTR *out_pgptr)
{
  /* The unit tests call the search without a header VPID; resolve it here as the search did. */
  VPID hdr_vpid;
  if (file_get_sticky_first_page (thread_p, vfid, &hdr_vpid) != NO_ERROR)
    {
      VPID_SET_NULL (&hdr_vpid);
    }
  return oos_stats_find_page_in_bestspace (thread_p, vfid, &hdr_vpid, bestspace, idx_badspace,
	 needed_space, out_vpid, out_pgptr);
}

void
bridge_oos_debug_counters_reset ()
{
#define OOS_DEBUG_COUNTER_RESET(field) \
  oos_Debug_counters.field.store (0, std::memory_order_relaxed);
  OOS_DEBUG_COUNTER_FIELDS (OOS_DEBUG_COUNTER_RESET)
#undef OOS_DEBUG_COUNTER_RESET
}

oos_debug_counters
bridge_oos_debug_counters_get ()
{
  oos_debug_counters counters = { };

#define OOS_DEBUG_COUNTER_LOAD(field) \
  counters.field = oos_Debug_counters.field.load (std::memory_order_relaxed);
  OOS_DEBUG_COUNTER_FIELDS (OOS_DEBUG_COUNTER_LOAD)
#undef OOS_DEBUG_COUNTER_LOAD

  return counters;
}

void
oos_test_fail_insert_many_after_publications (int publication_count)
{
  oos_Test_fail_insert_many_after_publications.store (publication_count, std::memory_order_relaxed);
}

void
oos_test_throw_bad_alloc_on_next_oid_publication ()
{
  oos_Test_throw_bad_alloc_on_next_oid_publication.store (true, std::memory_order_relaxed);
}

void
oos_test_disarm_insert_publication_failures ()
{
  oos_Test_fail_insert_many_after_publications.store (-1, std::memory_order_relaxed);
  oos_Test_throw_bad_alloc_on_next_oid_publication.store (false, std::memory_order_relaxed);
}

void
oos_test_reclaim_reset_side_map ()
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  oos_reclaim_clear_all_states ();
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

void
oos_test_reclaim_force_sweep_in_progress (const VFID &oos_vfid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  oos_reclaim_file_state &state = oos_Reclaim_states[oos_vfid];
  state.unknown = true;
  state.sweep_in_progress = true;
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

void
oos_test_reclaim_release_sweep (const VFID &oos_vfid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  auto it = oos_Reclaim_states.find (oos_vfid);
  assert (it != oos_Reclaim_states.end ());
  it->second.unknown = false;
  it->second.lap = oos_reclaim_lap_state ();
  oos_reclaim_release_sweep_locked (oos_vfid);
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

int
oos_test_reclaim_claim_growth (THREAD_ENTRY *thread_p, const VFID &oos_vfid)
{
  bool claimed = false;
  int err = oos_reclaim_claim_growth (thread_p, oos_vfid, claimed);
  if (err == NO_ERROR && claimed)
    {
      oos_reclaim_release_growth (oos_vfid);
    }
  return err;
}

int
oos_test_reclaim_waiter_count ()
{
  return oos_Test_reclaim_waiters.load (std::memory_order_relaxed);
}

void
oos_test_fail_next_reclaim_write_fix ()
{
  oos_Test_fail_next_reclaim_write_fix_armed.store (true, std::memory_order_relaxed);
}

void
oos_test_fail_next_reclaim_read_fix (int error)
{
  assert (error == NO_ERROR || error == ER_INTERRUPTED);
  oos_Test_fail_next_reclaim_read_fix_error.store (error, std::memory_order_relaxed);
  oos_Test_fail_next_reclaim_read_fix_armed.store (true, std::memory_order_relaxed);
}

int
oos_test_fail_hint_error_level_pushes (int n_pushes)
{
  return oos_Test_fail_hint_error_level_pushes.exchange (n_pushes, std::memory_order_relaxed);
}

void
oos_test_fail_next_find_best_page_header_fix (int error, int fixes_to_skip)
{
  assert (error == NO_ERROR || error == ER_INTERRUPTED || error == ER_PAGE_LATCH_TIMEDOUT
	  || error == ER_GENERIC_ERROR);
  assert (fixes_to_skip >= 0);
  oos_Test_find_best_page_header_fixes_to_skip.store (fixes_to_skip, std::memory_order_relaxed);
  oos_Test_fail_next_find_best_page_header_fix.store (error, std::memory_order_relaxed);
}

void
oos_test_bestspace_set_busy_page (const VPID *vpid)
{
  /* Arm and disarm from one thread while no lookup runs: the VPID itself is not atomic. */
  oos_Test_bestspace_busy_armed.store (false, std::memory_order_release);
  if (vpid == NULL)
    {
      VPID_SET_NULL (&oos_Test_bestspace_busy_vpid);
      return;
    }
  oos_Test_bestspace_busy_vpid = *vpid;
  oos_Test_bestspace_busy_armed.store (true, std::memory_order_release);
}

int
oos_test_bestspace_hint_freespace (const VPID &vpid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  const OOS_STATS_ENTRY *ent = (const OOS_STATS_ENTRY *) mht_get (oos_Bestspace->vpid_ht, &vpid);
  const int freespace = ent == NULL ? -1 : ent->best.freespace;
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);

  return freespace;
}

void
oos_test_reclaim_set_emptied_limit (std::size_t limit)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  oos_Reclaim_emptied_limit = limit == 0 ? OOS_RECLAIM_EMPTIED_LIMIT : limit;
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
}

void
oos_test_reclaim_set_lap_budget (int n_pages)
{
  assert (n_pages == 0 || n_pages >= 2);

  oos_Reclaim_lap_budget = n_pages == 0 ? OOS_RECLAIM_LAP_BUDGET : n_pages;
}

std::size_t
oos_test_reclaim_emptied_count (const VFID &oos_vfid)
{
  assert (oos_Bestspace != NULL);

  (void) pthread_mutex_lock (&oos_Bestspace->bestspace_mutex);
  auto it = oos_Reclaim_states.find (oos_vfid);
  const std::size_t count = it == oos_Reclaim_states.end () ? 0 : it->second.emptied.size ();
  pthread_mutex_unlock (&oos_Bestspace->bestspace_mutex);
  return count;
}
#undef OOS_DEBUG_COUNTER_FIELDS

std::vector<char>
oos_test_make_reclaim_intent_payload (const VFID &oos_vfid, const std::vector<oos_chain_ref> &refs)
{
  std::vector<char> payload;
  HFID no_hfid = HFID_INITIALIZER;
  if (oos_pack_reclaim_intent (oos_vfid, no_hfid, oid_Null_oid, 0, "mvcc update",
			       cubbase::span<const oos_chain_ref> (refs.data (), refs.size ()), 0, payload) != NO_ERROR)
    {
      payload.clear ();
    }
  return payload;
}

std::vector<char>
oos_test_make_update_drop_notify_payload (const HFID &heap_hfid, const std::vector<oos_chain_ref> &refs)
{
  std::vector<char> payload;
  VFID no_oos_vfid = VFID_INITIALIZER;
  if (oos_pack_reclaim_intent (no_oos_vfid, heap_hfid, oid_Null_oid, 0, "mvcc update",
			       cubbase::span<const oos_chain_ref> (refs.data (), refs.size ()), 0, payload) != NO_ERROR)
    {
      payload.clear ();
    }
  return payload;
}

void
oos_test_fail_reclaim_after_chunk_deletes (int n_deletes)
{
  oos_test_fail_reclaim_after_chunk_deletes (n_deletes, ER_GENERIC_ERROR);
}

void
oos_test_fail_reclaim_after_chunk_deletes (int n_deletes, int error)
{
  oos_Test_fail_reclaim_error.store (error, std::memory_order_relaxed);
  /* Publishes the error to the vacuum worker that consumes the counter. */
  oos_Test_fail_reclaim_after_chunk_deletes.store (n_deletes, std::memory_order_release);
}

void
oos_test_set_reclaim_fail_stop_hook (void (*hook) (int error))
{
  oos_Test_reclaim_fail_stop_hook = hook;
}

void
oos_test_set_reclaim_postpone_hook (void (*hook) (THREAD_ENTRY *thread_p))
{
  oos_Test_reclaim_postpone_hook = hook;
}

void
oos_test_exit_after_update_drop_notifications (int n_notifications, int exit_code)
{
  oos_Test_exit_after_update_drop_notifications_code = exit_code;
  oos_Test_exit_after_update_drop_notifications.store (n_notifications, std::memory_order_relaxed);
}

void
oos_test_exit_after_empty_page_reinit (int exit_code)
{
  oos_Test_exit_after_empty_page_reinit_code.store (exit_code, std::memory_order_relaxed);
}

/* Removes the synthetic-owner test files that still exist, so a test binary that ends with a commit leaves no
 * orphan OOS file whose owner class the next binary's file tracker cannot resolve. A file that an abort already
 * destroyed is recognised by its deallocated or retyped header page and skipped. */
void
oos_test_remove_created_files (THREAD_ENTRY *thread_p)
{
  cubmem::vector<VFID> files (shmem_heap_id_unlimited (SHMEM_ID_OOS_BESTSPACE));
  {
    std::lock_guard<std::mutex> guard (oos_Test_created_files_mutex);
    files.swap (oos_Test_created_files);
  }
  if (log_is_no_logging ())
    {
      /* A binary that turns logging off owns its database (see unit_tests/oos/CMakeLists.txt), and a file
       * cannot be destroyed without logging. */
      return;
    }
  for (const VFID &vfid : files)
    {
      VPID header_vpid = { vfid.fileid, vfid.volid };
      PAGE_PTR page_ptr = NULL;
      if (pgbuf_fix_if_not_deallocated (thread_p, &header_vpid, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH, &page_ptr)
	  != NO_ERROR || page_ptr == NULL)
	{
	  er_clear ();
	  continue;
	}
      const bool is_file_header = pgbuf_get_page_ptype (thread_p, page_ptr) == PAGE_FTAB;
      pgbuf_unfix_and_init (thread_p, page_ptr);
      FILE_TYPE ftype = FILE_UNKNOWN_TYPE;
      FILE_DESCRIPTORS des;
      const OID test_owner_class_oid = { 1, 1, 1 };
      if (!is_file_header || file_get_type (thread_p, &vfid, &ftype) != NO_ERROR || ftype != FILE_OOS
	  || file_descriptor_get (thread_p, &vfid, &des) != NO_ERROR
	  || !OID_EQ (&des.heap_oos.class_oid, &test_owner_class_oid))
	{
	  er_clear ();
	  continue;
	}
      (void) oos_remove_file (thread_p, vfid);
      er_clear ();
    }
}
#endif
