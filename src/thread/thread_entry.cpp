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
 * thread_entry - implementation for thread contextual cache.
 */

#include "thread_entry.hpp"

#include "critical_section.h"  // for INF_WAIT
#include "critical_section_tracker.hpp"
#include "error_manager.h"
#include "fault_injection.h"
#include "list_file.h"
#include "lock_free.h"
#include "lockfree_transaction_system.hpp"
#include "log_compress.h"
#include "log_impl.h"
#include "log_prior_inflight.hpp"
#include "log_system_tran.hpp"
#include "memory_alloc.h"
#include "page_buffer.h"
#include "resource_tracker.hpp"
#if defined (SERVER_MODE)
#include "concurrency_slot.hpp"
#include "memory_private_allocator.hpp"
#include "server_support.h"
#endif

#include <chrono>
#include <cstring>
#include <sstream>

#if !defined (WINDOWS)
#include <pthread.h>
#endif // WINDOWS
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubthread
{
  //////////////////////////////////////////////////////////////////////////
  // resource tracker dedicated section
  // todo - normally each tracker should be moved to its own module
  //////////////////////////////////////////////////////////////////////////

  // enable trackers in SERVER_MODE && debug
  static const bool ENABLE_TRACKERS =
#if !defined (NDEBUG) && defined (SERVER_MODE)
	  true;
#else // RELEASE or !SERVER_MODE
	  false;
#endif // RELEASE or !SERVER_MODE

  // tracker constants
  // alloc
  const char *ALLOC_TRACK_NAME = "Virtual Memory";
  const char *ALLOC_TRACK_RES_NAME = "res_ptr";
  const std::size_t ALLOC_TRACK_MAX_ITEMS = 32767;

  // page buffer
  const char *PGBUF_TRACK_NAME = "Page Buffer";
  const char *PGBUF_TRACK_RES_NAME = "pgptr";
  const std::size_t PGBUF_TRACK_MAX_ITEMS = 1024;
  // this is only a debug check to find page fix leaks.
  // one query can fix the same page many times. for example, nested subqueries with fixed scan fix the same page
  // one time for each level. SQL nesting can go up to max_recursion_sql_depth (default 400), so we allow 400.
  const unsigned PGBUF_TRACK_MAX_AMOUNT = 400;
  // a representation or a plan may be fixed again for each block and partition of a query
  const unsigned ELEMENT_TRACK_MAX_AMOUNT = 1000000;

#if !defined (NDEBUG) && defined (SERVER_MODE)
  static void
  write_work_info (std::ostream &os)
  {
    entry *thread_p = thread_get_thread_entry_info ();

    if (thread_p == NULL)
      {
	return;
      }
    const entry::work_info &work = thread_p->work;
    os << "         +--- request = " << (work.request != NULL ? work.request : "none") << ", thread = " << thread_p->index
       << ", tran_index = " << thread_p->tran_index << ", query_id = " << work.query_id << ", last error = "
       << (er_is_initialized () ? er_errid () : NO_ERROR)
       << ", work_memory_limit = " << (work.memory_limit != NULL ? work.memory_limit : "did nothing") << std::endl;
    os << "         +--- sql = " << (work.sql[0] != '\0' ? work.sql : "none") << std::endl;
  }
#endif // !NDEBUG && SERVER_MODE

  //////////////////////////////////////////////////////////////////////////
  // entry implementation
  //////////////////////////////////////////////////////////////////////////

  namespace
  {
    template <typename T, typename... Args>
    T *
    alloc_thread_mgr_or_throw (Args &&... args)
    {
      T *p = shmem_new_unlimited (SHMEM_ID_THREAD_MGR, T, std::forward<Args> (args)...);
      if (p == nullptr)
	{
	  throw std::bad_alloc ();
	}
      return p;
    }
  }

  entry::entry ()
  // public:
    : index (-1)
    , pgbuf_fix_req_cnt (0)
    , pgbuf_pg_unfix_cnt (0)
    , type (TT_NONE)
    , pgbuf_io_read_cnt (0)
    , emulate_tid ()
    , client_id (-1)
    , tran_index (NULL_TRAN_INDEX)
    , private_lru_index (-1)
    , tran_index_lock ()
    , rid (0)
    , m_status (status::TS_DEAD)
    , th_entry_lock ()
    , wakeup_cond ()
    , private_heap_id (0)
    , conn_entry (NULL)
    , xasl_unpack_info_ptr (NULL)
    , xasl_errcode (0)
    , xasl_recursion_depth (0)
    , rand_seed (0)
    , rand_buf ()
    , resume_status (THREAD_RESUME_NONE)
    , request_latch_mode (PGBUF_NO_LATCH)
    , request_fix_count (0)
    , victim_request_fail (false)
    , interrupted (false)
    , shutdown (false)
    , check_interrupt (true)
    , wait_msecs_override (LK_WAIT_NOT_OVERRIDDEN)
    , growth_debt_usecs (0)
    , growth_waits_scan (false)
    , wait_for_latch_promote (false)
    , next_wait_thrd (NULL)
    , lockwait (NULL)
    , lockwait_stime (0)
    , lockwait_msecs (0)
    , lockwait_state (-1)
    , deferred_wake {}
    , query_entry (NULL)
    , tran_next_wait (NULL)
    , worker_thrd_list (NULL)
    , log_zip_undo (NULL)
    , log_zip_redo (NULL)
    , log_unzip_undo (NULL)
    , log_data_ptr (NULL)
    , log_data_length (0)
    , log_scratch_heap_id (0)
    , log_chunk_reserve (NULL)
    , log_chunk (NULL)
    , no_logging (false)
    , net_request_index (-1)
    , exec_token (NULL)
    , vacuum_worker (NULL)
    , sort_stats_active (false)
    , event_stats ()
    , trace_format (0)
    , on_trace (false)
    , clear_trace (false)
    , oos_read_stats ()
    , trace_plan_detail (false)
    , tran_entries ()
    , no_supplemental_log (false)
    , trigger_involved (false)
    , serial_restart (false)
    , serial_repl_apply (NULL)
    , is_cdc_daemon (false)
    , request_heap_id (0)
#if defined (SERVER_MODE)
    , shared_tcache (NULL)
    , workmem_conn_claim_ok (0)
    , workmem_conn_claim_busy (0)
#endif
#if !defined (NDEBUG)
    , fi_test_array (NULL)
    , count_private_allocators (0)
    , work ()
#endif /* DEBUG */
    , m_qlist_count (0)
    , read_ovfl_pages_count (0) // For Vacuum only.
    , m_loaddb_driver (NULL)
    , m_px_lock_mutex ()
    , m_px_stats_mutex ()
    , m_px_stats (NULL)
    , m_px_orig_thread_entry (NULL)
    , m_uses_px_stats (false)
    , internal_lob_adopts_locators (false)
    , m_pending_record_scratch ()
    , m_is_private_lru_enabled (false)
    , m_holder_anchor (NULL)
    , uuidv7_last_ms (0)
    , uuidv7_seq (0)
#if defined (SERVER_MODE)
    , m_slot (nullptr)
#endif
      // private:
    , m_id ()
    , m_error ()
    , m_cleared (false)
    , m_alloc_tracker (*alloc_thread_mgr_or_throw<cubbase::alloc_tracker> (
			       ALLOC_TRACK_NAME, ENABLE_TRACKERS, ALLOC_TRACK_MAX_ITEMS, ALLOC_TRACK_RES_NAME))
    , m_element_tracker (*alloc_thread_mgr_or_throw<cubbase::alloc_tracker> (
				 "Area Elements and Cache Fixes", ENABLE_TRACKERS, ALLOC_TRACK_MAX_ITEMS, ALLOC_TRACK_RES_NAME,
				 ELEMENT_TRACK_MAX_AMOUNT))
    , m_pgbuf_tracker (*alloc_thread_mgr_or_throw<cubbase::pgbuf_tracker> (
			       PGBUF_TRACK_NAME, ENABLE_TRACKERS, PGBUF_TRACK_MAX_ITEMS, PGBUF_TRACK_RES_NAME,
			       PGBUF_TRACK_MAX_AMOUNT))
    , m_csect_tracker (*alloc_thread_mgr_or_throw<cubsync::critical_section_tracker> (ENABLE_TRACKERS))
    , m_csect_hold_count (0)
#if defined (SERVER_MODE)
    , m_in_rv_critical_path (0)
    , m_in_rv_optional_insert (0)
    , m_in_rv_reserve (0)
#if !defined (NDEBUG)
    , m_in_rv_debug_diag (0)
#endif
#endif
    , m_systdes (NULL)
    , m_lf_tran_index (lockfree::tran::INVALID_INDEX)
    , m_wait_start_nsecs (0)
  {
    if (pthread_mutex_init (&tran_index_lock, NULL) != 0)
      {
	// cannot recover from this
	assert (false);
      }
    if (pthread_mutex_init (&th_entry_lock, NULL) != 0)
      {
	// cannot recover from this
	assert (false);
      }
    if (pthread_cond_init (&wakeup_cond, NULL) != 0)
      {
	// cannot recover from this
	assert (false);
      }
    if (pthread_mutex_init (&m_px_lock_mutex, NULL) != 0)
      {
	// cannot recover from this
	assert (false);
      }
    if (pthread_mutex_init (&m_px_stats_mutex, NULL) != 0)
      {
	// cannot recover from this
	assert (false);
      }

    private_heap_id = db_create_private_heap ();
    own_heap_id = private_heap_id;
    request_heap_id = private_heap_id;

    struct timeval t;
    gettimeofday (&t, NULL);
    rand_seed = (unsigned int) t.tv_usec;
    srand48_r ((long) t.tv_usec, &rand_buf);

    std::memset (&event_stats, 0, sizeof (event_stats));

    /* lock-free transaction entries */
    tran_entries[THREAD_TS_SPAGE_SAVING] = NULL;
    tran_entries[THREAD_TS_OBJ_LOCK_RES] = NULL;
    tran_entries[THREAD_TS_OBJ_LOCK_ENT] = NULL;
    tran_entries[THREAD_TS_CATALOG] = NULL;
    tran_entries[THREAD_TS_SESSIONS] = NULL;
    tran_entries[THREAD_TS_FREE_SORT_LIST] = NULL;
    tran_entries[THREAD_TS_GLOBAL_UNIQUE_STATS] = NULL;
    tran_entries[THREAD_TS_HFID_TABLE] = NULL;
    tran_entries[THREAD_TS_XCACHE] = NULL;
    tran_entries[THREAD_TS_FPCACHE] = NULL;
    tran_entries[THREAD_TS_SERIAL_CACHE] = NULL;

    _unload_cnt_parallel_process = NO_UNLOAD_PARALLEL_PROCESSIING;
    _unload_parallel_process_idx = NO_UNLOAD_PARALLEL_PROCESSIING;

#if !defined (NDEBUG)
    fi_thread_init (this);
#endif /* DEBUG */
  }

  entry::~entry (void)
  {
    clear_resources ();

    shmem_delete (SHMEM_ID_THREAD_MGR, &m_alloc_tracker);
    shmem_delete (SHMEM_ID_THREAD_MGR, &m_element_tracker);
    shmem_delete (SHMEM_ID_THREAD_MGR, &m_pgbuf_tracker);
    shmem_delete (SHMEM_ID_THREAD_MGR, &m_csect_tracker);
  }

  void
  entry::request_lock_free_transactions (void)
  {
    /* lock-free transaction entries */
    tran_entries[THREAD_TS_SPAGE_SAVING] = lf_tran_request_entry (&spage_saving_Ts);
    tran_entries[THREAD_TS_OBJ_LOCK_RES] = lf_tran_request_entry (&obj_lock_res_Ts);
    tran_entries[THREAD_TS_OBJ_LOCK_ENT] = lf_tran_request_entry (&obj_lock_ent_Ts);
    tran_entries[THREAD_TS_CATALOG] = lf_tran_request_entry (&catalog_Ts);
    tran_entries[THREAD_TS_SESSIONS] = lf_tran_request_entry (&sessions_Ts);
    tran_entries[THREAD_TS_FREE_SORT_LIST] = lf_tran_request_entry (&free_sort_list_Ts);
    tran_entries[THREAD_TS_GLOBAL_UNIQUE_STATS] = lf_tran_request_entry (&global_unique_stats_Ts);
    tran_entries[THREAD_TS_HFID_TABLE] = lf_tran_request_entry (&hfid_table_Ts);
    tran_entries[THREAD_TS_XCACHE] = lf_tran_request_entry (&xcache_Ts);
    tran_entries[THREAD_TS_FPCACHE] = lf_tran_request_entry (&fpcache_Ts);
    tran_entries[THREAD_TS_DWB_SLOTS] = lf_tran_request_entry (&dwb_slots_Ts);
    tran_entries[THREAD_TS_SERIAL_CACHE] = lf_tran_request_entry (&serial_Cache_Ts);
  }

  UINTPTR
  entry::create_log_scratch_heap_slow (void)
  {
#if defined (SERVER_MODE)
    UINTPTR hid = __atomic_load_n (&log_scratch_heap_id, __ATOMIC_RELAXED);
    if (hid == 0)
      {
	hid = workmem_heap_create ();
	__atomic_store_n (&log_scratch_heap_id, hid, __ATOMIC_RELEASE);
      }
    return hid;
#else
    return 0;
#endif
  }

  void
  entry::free_log_scratch_slow (void)
  {
    if (log_zip_undo != NULL)
      {
	log_zip_free ((LOG_ZIP *) log_zip_undo);
	log_zip_undo = NULL;
      }
    if (log_zip_redo != NULL)
      {
	log_zip_free ((LOG_ZIP *) log_zip_redo);
	log_zip_redo = NULL;
      }
    if (log_unzip_undo != NULL)
      {
	log_zip_free ((LOG_ZIP *) log_unzip_undo);
	log_unzip_undo = NULL;
      }
    if (log_data_ptr != NULL)
      {
#if defined (SERVER_MODE)
#if !defined (NDEBUG)
	assert (workmem_thread_heap_owned_by_self (log_scratch_heap_id));
#endif
	memseg_free (log_scratch_heap_id, log_data_ptr);
#else
	shmem_free (log_data_ptr);
#endif
	log_data_ptr = NULL;
	log_data_length = 0;
      }
#if defined (SERVER_MODE)
    if (log_scratch_heap_id != 0)
      {
#if !defined (NDEBUG)
	assert (workmem_thread_heap_owned_by_self (log_scratch_heap_id));
#endif
	/* Keep the empty descriptor valid for concurrent memmon snapshots until clear_resources (). */
	workmem_heap_release_all (log_scratch_heap_id);
      }
#endif
  }

  void
  entry::clear_resources (void)
  {
    if (m_cleared)
      {
	return;
      }

    if (pthread_mutex_destroy (&tran_index_lock) != 0)
      {
	assert (false);
      }
    if (pthread_mutex_destroy (&th_entry_lock) != 0)
      {
	assert (false);
      }
    if (pthread_cond_destroy (&wakeup_cond) != 0)
      {
	assert (false);
      }
    if (pthread_mutex_destroy (&m_px_lock_mutex) != 0)
      {
	// cannot recover from this
	assert (false);
      }
    if (pthread_mutex_destroy (&m_px_stats_mutex) != 0)
      {
	// cannot recover from this
	assert (false);
      }

    free_log_scratch ();
    log_prior_chunk_close (log_chunk);
    log_prior_release_reserve (this, false);

    no_logging = false;

    no_supplemental_log = false;

    trigger_involved = false;
    serial_restart = false;
    serial_repl_apply = NULL;

    is_cdc_daemon = false;

    assert (!m_pending_record_scratch.in_use);
    shmem_free_and_init (m_pending_record_scratch.record_buf);
    m_pending_record_scratch.record_cap = 0;
    shmem_free_and_init (m_pending_record_scratch.payload_buf);
    m_pending_record_scratch.payload_cap = 0;
    m_pending_record_scratch.in_use = false;

    end_resource_tracks ();

#if defined (SERVER_MODE)
    // Mark cleared before destroying shared_tcache so late frees/allocs take the locked path.
    m_cleared = true;
    shmem_tcache_destroy (&shared_tcache);
#endif
    assert (private_heap_id == own_heap_id && request_heap_id == own_heap_id);
    db_destroy_private_heap (this, private_heap_id);
    own_heap_id = 0;
    request_heap_id = 0;
#if defined (SERVER_MODE)
    if (log_scratch_heap_id != 0)
      {
	UINTPTR hid = log_scratch_heap_id;
	__atomic_store_n (&log_scratch_heap_id, (UINTPTR) 0, __ATOMIC_RELEASE);
	workmem_heap_destroy (hid);
      }
#endif

#if !defined (NDEBUG)
    for (int i = 0; i < THREAD_TS_COUNT; i++)
      {
	assert (tran_entries[i] == NULL);
      }
#endif // DEBUG

#if !defined (NDEBUG)
    fi_thread_final (this);
#endif // DEBUG

    assert (m_csect_hold_count == 0);
    assert (m_systdes == NULL);

    m_cleared = true;
  }

#if defined (SERVER_MODE)
  static bool
  thread_get_resource_holds (entry *thread_p, int &pg_holds, int &cs_holds, int &topop_last) noexcept
  {
    pg_holds = 0;
    cs_holds = 0;
    topop_last = -1;
    if (thread_p == nullptr)
      {
	return false;
      }
    pg_holds = (thread_p->m_holder_anchor != nullptr) ? pgbuf_get_hold_count (thread_p) : 0;
    cs_holds = thread_p->get_csect_hold_count ();
    if (thread_p->get_system_tdes () != nullptr)
      {
	topop_last = thread_p->get_system_tdes ()->get_tdes ()->topops.last;
      }
    else if (thread_p->tran_index >= 0 && thread_p->tran_index < log_Gl.trantable.num_total_indices)
      {
	LOG_TDES *tdes = log_Gl.trantable.all_tdes[thread_p->tran_index];
	if (tdes != NULL)
	  {
	    topop_last = tdes->topops.last;
	  }
      }
    return (pg_holds > 0 || cs_holds > 0 || topop_last >= 0);
  }

  bool
  thread_holds_unrecoverable_resource (void) noexcept
  {
    int pg_holds = 0;
    int cs_holds = 0;
    int topop_last = -1;
    return thread_get_resource_holds (tl_Entry_p, pg_holds, cs_holds, topop_last);
  }

  void
  on_bad_alloc_in_worker (entry *thread_p, const char *where) noexcept
  {
    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
    int pg_holds = 0;
    int cs_holds = 0;
    int topop_last = -1;
    if (thread_get_resource_holds (thread_p, pg_holds, cs_holds, topop_last))
      {
	logpb_fatal_error_exit_immediately_wo_flush (thread_p, ARG_FILE_LINE,
	    "std::bad_alloc in %s while holding resources (pgbuf=%d, csect=%d, topop=%d)",
	    where, pg_holds, cs_holds, topop_last);
      }
  }
#endif // SERVER_MODE

  thread_id_t
  entry::get_id ()
  {
    return m_id;
  }

  pthread_t
  entry::get_posix_id ()
  {
#if !defined (WINDOWS)
    return m_posix_id;
#else
    pthread_t thread_id = 0;

    if (m_id != thread_id_t ())
      {
	std::ostringstream oss;
	oss << m_id;
	thread_id = (pthread_t) std::stoul (oss.str ());
      }

    return thread_id;
#endif
  }

  void
  entry::register_id ()
  {
    m_id = std::this_thread::get_id ();
#if !defined (WINDOWS)
    m_posix_id = pthread_self ();
#endif

#if defined (SERVER_MODE)
    // native thread identifier must be equal to identifier of std::this_thread
    assert (get_posix_id () == pthread_self ());
#endif /* SERVER_MODE */
  }

  void
  entry::unregister_id ()
  {
    m_id = thread_id_t ();
#if !defined (WINDOWS)
    m_posix_id = 0;
#endif
  }

  bool
  entry::is_on_current_thread () const
  {
    return m_id == std::this_thread::get_id ();
  }

  void
  entry::return_lock_free_transaction_entries (void)
  {
    for (std::size_t i = 0; i < THREAD_TS_COUNT; i++)
      {
	if (tran_entries[i] != NULL)
	  {
	    lf_tran_return_entry (tran_entries[i]);
	    tran_entries[i] = NULL;
	  }
      }
  }

  void
  entry::release_packet (void *buffer)
  {
    conn_entry->release_packet (buffer);
  }

  void
  entry::lock (void)
  {
    pthread_mutex_lock (&th_entry_lock);
  }

  void
  entry::unlock (void)
  {
    pthread_mutex_unlock (&th_entry_lock);
  }

  void
  entry::end_resource_tracks (void)
  {
    if (!ENABLE_TRACKERS)
      {
	// all trackers are activated by this flag
	return;
      }
    m_alloc_tracker.clear_all ();
    m_element_tracker.clear_all ();
    m_pgbuf_tracker.clear_all ();
    m_csect_tracker.clear_all ();
    m_qlist_count = 0;
  }

  void
  entry::push_resource_tracks (void)
  {
    if (!ENABLE_TRACKERS)
      {
	// all trackers are activated by this flag
	return;
      }
#if !defined (NDEBUG) && defined (SERVER_MODE)
    cubbase::restrack_set_context_writer (write_work_info);
#endif // !NDEBUG && SERVER_MODE
    m_alloc_tracker.push_track ();
    m_element_tracker.push_track ();
    m_pgbuf_tracker.push_track ();
    m_csect_tracker.start ();
  }

  void
  entry::pop_resource_tracks (void)
  {
    if (!ENABLE_TRACKERS)
      {
	// all trackers are activated by this flag
	return;
      }
    m_alloc_tracker.dump_leaks ();
    m_element_tracker.dump_leaks ();
    m_pgbuf_tracker.dump_leaks ();
    m_alloc_tracker.pop_track (true);
    m_element_tracker.pop_track (true);
    m_pgbuf_tracker.pop_track (true);
    m_csect_tracker.stop ();
  }

  void
  entry::claim_system_worker ()
  {
    assert (m_systdes == NULL);
    log_system_tdes *systdes = shmem_new_unlimited (SHMEM_ID_THREAD_MGR, log_system_tdes);
    if (systdes == NULL)
      {
	throw std::bad_alloc ();
      }
    m_systdes = systdes;
    tran_index = LOG_SYSTEM_TRAN_INDEX;
  }

  void
  entry::retire_system_worker ()
  {
    shmem_delete (SHMEM_ID_THREAD_MGR, m_systdes);
    m_systdes = NULL;
    tran_index = NULL_TRAN_INDEX;
  }

  void
  entry::assign_lf_tran_index (lockfree::tran::index idx)
  {
    m_lf_tran_index = idx;
  }

  lockfree::tran::index
  entry::pull_lf_tran_index ()
  {
    lockfree::tran::index ret = m_lf_tran_index;
    m_lf_tran_index = lockfree::tran::INVALID_INDEX;
    return ret;
  }

  lockfree::tran::index
  entry::get_lf_tran_index ()
  {
    return m_lf_tran_index;
  }

  static std::int64_t
  steady_clock_nsecs (void)
  {
    std::chrono::steady_clock::duration now = std::chrono::steady_clock::now ().time_since_epoch ();

    return (std::int64_t) std::chrono::duration_cast<std::chrono::nanoseconds> (now).count ();
  }

  void
  entry::start_wait_clock (void)
  {
    m_wait_start_nsecs.store (steady_clock_nsecs (), std::memory_order_relaxed);
  }

  void
  entry::stop_wait_clock (void)
  {
    m_wait_start_nsecs.store (0, std::memory_order_relaxed);
  }

  std::int64_t
  entry::get_wait_elapsed_msecs (void) const
  {
    std::int64_t start_nsecs = m_wait_start_nsecs.load (std::memory_order_relaxed);
    std::int64_t now_nsecs;

    if (start_nsecs == 0)
      {
	return -1;
      }

    now_nsecs = steady_clock_nsecs ();
    if (now_nsecs < start_nsecs)
      {
	// steady clock does not go back; guard anyway against a negative elapsed time
	return 0;
      }
    return (now_nsecs - start_nsecs) / 1000000;
  }

#if defined (SERVER_MODE)
  void
  entry::start_waiting (bool steal_on_demand)
  {
    m_slot->start_waiting (steal_on_demand);
  }

  void
  entry::stop_waiting ()
  {
    m_slot->stop_waiting ();
  }
#endif

} // namespace cubthread

//////////////////////////////////////////////////////////////////////////
// legacy C functions
//////////////////////////////////////////////////////////////////////////

using thread_clock_type = std::chrono::system_clock;

static void thread_prepare_suspension (cubthread::entry *thread_p, cubthread::entry::status &status,
				       thread_resume_suspend_status suspended_reason, thread_clock_type::time_point &start_time, void *&holder);
static void thread_prepare_resumption (cubthread::entry *thread_p, cubthread::entry::status status,
				       thread_resume_suspend_status suspended_reason, bool timedout, thread_clock_type::time_point start_time, void *holder);
static void thread_wakeup_internal (cubthread::entry *thread_p, thread_resume_suspend_status resume_reason,
				    bool had_mutex);
static void thread_check_suspend_reason_and_wakeup_internal (cubthread::entry *thread_p,
    thread_resume_suspend_status resume_reason,
    thread_resume_suspend_status suspend_reason,
    bool had_mutex);

// todo - remove timeval and use std::chrono
static void
thread_timeval_add_usec (const std::chrono::microseconds &usec, struct timeval &tv)
{
  const long ratio = 1000000;

  // add all usecs to tv_usec
  tv.tv_usec += (long) usec.count ();
  // move seconds from tv_usec to tv_sec
  tv.tv_sec += tv.tv_usec / ratio;
  tv.tv_usec = tv.tv_usec % ratio;
}

/*
 * thread_suspend_wakeup_and_unlock_entry ()
 *   return:
 *   thread_p(in):
 *   suspended_reason(in):
 *
 * Note: this function must be called by the current thread with th_entry_lock already acquired.
 */
void
thread_suspend_wakeup_and_unlock_entry (cubthread::entry *thread_p, thread_resume_suspend_status suspended_reason)
{
  thread_clock_type::time_point start_time;
  cubthread::entry::status status;
  void *holder = nullptr;

  thread_prepare_suspension (thread_p, status, suspended_reason, start_time, holder);

  // wait until the wakeup predicate is true
  while (thread_p->resume_status == suspended_reason)
    {
      pthread_cond_wait (&thread_p->wakeup_cond, &thread_p->th_entry_lock);
    }

  thread_prepare_resumption (thread_p, status, suspended_reason, false, start_time, holder);

  // unlock the th_entry_lock
  thread_p->unlock ();
}

/*
 * thread_suspend_timeout_wakeup_and_unlock_entry() -
 *   return:
 *   thread_p(in):
 *   time_p(in):
 *   suspended_reason(in):
 */
int
thread_suspend_timeout_wakeup_and_unlock_entry (cubthread::entry *thread_p, struct timespec *time_p,
    thread_resume_suspend_status suspended_reason)
{
  thread_clock_type::time_point start_time;
  cubthread::entry::status status;
  void *holder = nullptr;
  int error = NO_ERROR;
  int r;

  // TODO: there may be no need to call the start_waiting when the steal threshold is shorter than time_p
  thread_prepare_suspension (thread_p, status, suspended_reason, start_time, holder);

  // wait until timeout or the wakeup predicate changes
  while (thread_p->resume_status == suspended_reason)
    {
      r = pthread_cond_timedwait (&thread_p->wakeup_cond, &thread_p->th_entry_lock, time_p);
      if (r != 0 && r != ETIMEDOUT)
	{
	  // preserve existing behavior: leave th_entry_lock held on pthread error
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_PTHREAD_COND_TIMEDWAIT, 0);
	  return ER_CSS_PTHREAD_COND_TIMEDWAIT;
	}
      if (r == ETIMEDOUT)
	{
	  error = ER_CSS_PTHREAD_COND_TIMEDOUT;
	  break;
	}
    }

  thread_prepare_resumption (thread_p, status, suspended_reason, error == ER_CSS_PTHREAD_COND_TIMEDOUT,
			     start_time, holder);

  // unlock the th_entry_lock
  thread_p->unlock ();

  return error;
}

/*
 * thread_prepare_suspension ()
 *   return:
 *   thread_p(in):
 *   suspended_reason(in):
 */
static void
thread_prepare_suspension (cubthread::entry *thread_p, cubthread::entry::status &status,
			   thread_resume_suspend_status suspended_reason, thread_clock_type::time_point &start_time, void *&holder)
{
  assert (thread_p->m_status == cubthread::entry::status::TS_RUN
	  || thread_p->m_status == cubthread::entry::status::TS_CHECK);
  status = thread_p->m_status;
  thread_p->start_wait_clock ();
  thread_p->m_status = cubthread::entry::status::TS_WAIT;
  thread_p->resume_status = suspended_reason;

#if defined (SERVER_MODE)
  // concurrency control
  if (thread_p->m_slot)
    {
      switch (suspended_reason)
	{
	case THREAD_CSS_QUEUE_SUSPENDED:
	  // the log writer keeps its slot: it can wait here holding LOG_CS or with the log flush waiting for it, and
	  // reacquiring a slot behind the request threads that wait for either would deadlock
	  if (thread_p->conn_entry != nullptr && thread_p->conn_entry->stop_phase == THREAD_STOP_LOGWR)
	    {
	      break;
	    }
	  // this entry belongs to an elastic worker pool
	  holder = static_cast<void *> (thread_p->m_slot->get_holder_pool ());
	  assert (holder);
	  {
	    std::unique_ptr<cubthread::concurrency_slot> slot = std::move (thread_p->m_slot);
	    thread_p->m_slot = nullptr;
	    slot->return_to_pool (std::move (slot));
	  }
	  break;

	case THREAD_LOCK_SUSPENDED:
	  // this entry belongs to an elastic worker pool
	  holder = static_cast<void *> (thread_p->m_slot->get_holder_pool ());
	  assert (holder);
	  thread_p->start_waiting ();
	  break;

	default:
	  break;
	}
    }
#endif

  // trace
  if (thread_p->event_stats.trace_slow_query == true)
    {
      switch (suspended_reason)
	{
	case THREAD_LOCK_SUSPENDED:
	case THREAD_PGBUF_SUSPENDED:
	  start_time = thread_clock_type::now ();
	  break;

	default:
	  break;
	}
    }
}

/*
 * thread_prepare_resumption ()
 *   return:
 *   thread_p(in):
 *   suspended_reason(in):
 */
static void
thread_prepare_resumption (cubthread::entry *thread_p, cubthread::entry::status status,
			   thread_resume_suspend_status suspended_reason, bool timedout, thread_clock_type::time_point start_time, void *holder)
{
  std::chrono::microseconds usecs;

  // trace
  if (thread_p->event_stats.trace_slow_query == true)
    {
      usecs = std::chrono::duration_cast<std::chrono::microseconds> (thread_clock_type::now () - start_time);
      switch (suspended_reason)
	{
	case THREAD_LOCK_SUSPENDED:
	  thread_timeval_add_usec (usecs, thread_p->event_stats.lock_waits);
	  break;

	case THREAD_PGBUF_SUSPENDED:
	  thread_timeval_add_usec (usecs, thread_p->event_stats.latch_waits);
	  break;

	default:
	  break;
	}
    }

#if defined (SERVER_MODE)
  // concurrency control
  if (holder)
    {
      // this thread is managed by concurrency-slot control
      // if a new resume status is added, verify that the termination path executes promptly
      assert (suspended_reason == THREAD_CSS_QUEUE_SUSPENDED ||
	      suspended_reason == THREAD_LOCK_SUSPENDED);

      // a queue wait gave its slot back by itself
      if (suspended_reason == THREAD_LOCK_SUSPENDED && !thread_p->m_slot)
	{
	  static_cast<cubthread::concurrency_slot_pool *> (holder)->end_slotless_wait ();
	}

      if (timedout ||
	  thread_p->resume_status == THREAD_RESUME_DUE_TO_INTERRUPT ||
	  thread_p->resume_status == THREAD_RESUME_DUE_TO_SHUTDOWN)
	{
	  if (thread_p->m_slot)
	    {
	      // 0. Interrupted & the entry still holds its slot (wait time < threshold)
	      static_cast<cubthread::concurrency_slot_pool *> (holder)->release_slot (std::move (thread_p->m_slot));
	      thread_p->m_slot = nullptr;
	    }
	}
      else
	{
	  if (thread_p->m_slot)
	    {
	      // 1. the entry still holds its slot (wait time < threshold)
	      thread_p->stop_waiting ();
	    }
	  else
	    {
	      // 2. take a slot again (wait time >= threshold)
	      if (thread_p->event_stats.trace_slow_query == true)
		{
		  start_time = thread_clock_type::now ();
		}

	      auto *pool = static_cast<cubthread::concurrency_slot_pool *> (holder);
	      if (suspended_reason == THREAD_LOCK_SUSPENDED)
		{
		  // a granted thread owns the lock: waiting for a slot here would block every other waiter of the lock
		  pool->acquire_slot_without_wait (thread_p);
		}
	      else
		{
		  pool->acquire_slot (thread_p);
		  // if acquire_slot fails due to interrupt, this interrupt is handled within upper scope
		}

	      if (thread_p->event_stats.trace_slow_query == true)
		{
		  usecs = std::chrono::duration_cast<std::chrono::microseconds> (thread_clock_type::now () - start_time);
		  thread_timeval_add_usec (usecs, thread_p->event_stats.slot_waits);
		}
	    }
	}
    }
#endif

  thread_p->m_status = status;
  thread_p->stop_wait_clock ();
}

/*
 * thread_is_resumed_status () - is the status one a waker gives after deciding for the waiting thread (the resource
 *                               was handed over, or for some waits the thread was told to retry)
 *   return: true for *_RESUMED, false for *_SUSPENDED, NONE, INTERRUPT and SHUTDOWN
 *   status(in):
 */
static bool
thread_is_resumed_status (thread_resume_suspend_status status)
{
  switch (status)
    {
    case THREAD_PGBUF_RESUMED:
    case THREAD_JOB_QUEUE_RESUMED:
    case THREAD_CSECT_READER_RESUMED:
    case THREAD_CSECT_WRITER_RESUMED:
    case THREAD_CSECT_PROMOTER_RESUMED:
    case THREAD_CSS_QUEUE_RESUMED:
    case THREAD_HEAP_CLSREPR_RESUMED:
    case THREAD_LOCK_RESUMED:
    case THREAD_LOGWR_RESUMED:
    case THREAD_ALLOC_BCB_RESUMED:
    case THREAD_DWB_QUEUE_RESUMED:
    case THREAD_CONCURRENCY_SLOT_RESUMED:
      return true;

    case THREAD_RESUME_NONE:
    case THREAD_RESUME_DUE_TO_INTERRUPT:
    case THREAD_RESUME_DUE_TO_SHUTDOWN:
    case THREAD_PGBUF_SUSPENDED:
    case THREAD_JOB_QUEUE_SUSPENDED:
    case THREAD_CSECT_READER_SUSPENDED:
    case THREAD_CSECT_WRITER_SUSPENDED:
    case THREAD_CSECT_PROMOTER_SUSPENDED:
    case THREAD_CSS_QUEUE_SUSPENDED:
    case THREAD_HEAP_CLSREPR_SUSPENDED:
    case THREAD_LOCK_SUSPENDED:
    case THREAD_LOGWR_SUSPENDED:
    case THREAD_ALLOC_BCB_SUSPENDED:
    case THREAD_DWB_QUEUE_SUSPENDED:
    case THREAD_SLEEP_FUNC_SUSPENDED:
    case THREAD_CONCURRENCY_SLOT_SUSPENDED:
      return false;
    }

  /* not a valid status; with no default label, -Wswitch reports a status missing from the cases above */
  assert (false);
  return false;
}

/*
 * thread_wakeup_internal () -
 *   return:
 *   thread_p(in/out):
 *   resume_reason:
 */
static void
thread_wakeup_internal (cubthread::entry *thread_p, thread_resume_suspend_status resume_reason, bool had_mutex)
{
  if (had_mutex == false)
    {
      thread_lock_entry (thread_p);
    }

  if ((resume_reason == THREAD_RESUME_DUE_TO_INTERRUPT || resume_reason == THREAD_RESUME_DUE_TO_SHUTDOWN)
      && thread_is_resumed_status (thread_p->resume_status))
    {
      /* The status may hold a decision a waker made for the thread (a resource handed over, or a retry) that the
       * thread has not read yet. Overwriting it would make the thread believe it got nothing and leave the resource
       * without an owner. The interrupt is not lost: the sender also records it in the transaction table (and sends
       * it again, see thread_wakeup ()), and the thread sees it at its next interrupt check or its next wait. No code
       * sends SHUTDOWN now; it is a stop reason like INTERRUPT and kept the same. */
      if (had_mutex == false)
	{
	  thread_unlock_entry (thread_p);
	}
      return;
    }

  pthread_cond_signal (&thread_p->wakeup_cond);
  thread_p->resume_status = resume_reason;

  if (had_mutex == false)
    {
      thread_unlock_entry (thread_p);
    }
}

/*
 * thread_check_suspend_reason_and_wakeup_internal () -
 *   return:
 *   thread_p(in):
 *   resume_reason:
 *   suspend_reason:
 *   had_mutex:
 */
static void
thread_check_suspend_reason_and_wakeup_internal (cubthread::entry *thread_p,
    thread_resume_suspend_status resume_reason,
    thread_resume_suspend_status suspend_reason, bool had_mutex)
{
  if (had_mutex == false)
    {
      thread_lock_entry (thread_p);
    }

  if (thread_p->resume_status != suspend_reason)
    {
      thread_unlock_entry (thread_p);
      return;
    }

  pthread_cond_signal (&thread_p->wakeup_cond);

  thread_p->resume_status = resume_reason;

  thread_unlock_entry (thread_p);
}

/*
 * thread_wakeup () -
 *   return:
 *   thread_p(in/out):
 *   resume_reason:
 *
 *   Note: an INTERRUPT or SHUTDOWN does not replace a *_RESUMED status the thread has not read yet (see
 *         thread_wakeup_internal). A sender of INTERRUPT must therefore also record it in the transaction table
 *         (logtb_set_tran_index_interrupt). A sender that may find such a status must also send it again until the
 *         thread acts on it, as css_stop_non_log_writer () and lock_suspend () do; a sender that wakes only a
 *         *_SUSPENDED thread (net_server_wakeup_workers ()) sends once.
 */
void
thread_wakeup (cubthread::entry *thread_p, thread_resume_suspend_status resume_reason)
{
  thread_wakeup_internal (thread_p, resume_reason, false);
}

void
thread_check_suspend_reason_and_wakeup (cubthread::entry *thread_p, thread_resume_suspend_status resume_reason,
					thread_resume_suspend_status suspend_reason)
{
  thread_check_suspend_reason_and_wakeup_internal (thread_p, resume_reason, suspend_reason, false);
}

/*
 * thread_wakeup_already_had_mutex () -
 *   return:
 *   thread_p(in/out):
 *   resume_reason:
 *
 *   Note: an INTERRUPT or SHUTDOWN does not replace a *_RESUMED status the thread has not read yet (see
 *         thread_wakeup_internal). A sender of INTERRUPT must therefore also record it in the transaction table
 *         (logtb_set_tran_index_interrupt). A sender that may find such a status must also send it again until the
 *         thread acts on it, as css_stop_non_log_writer () and lock_suspend () do; a sender that wakes only a
 *         *_SUSPENDED thread (net_server_wakeup_workers ()) sends once.
 */
void
thread_wakeup_already_had_mutex (cubthread::entry *thread_p, thread_resume_suspend_status resume_reason)
{
  thread_wakeup_internal (thread_p, resume_reason, true);
}

/*
 * thread_suspend_with_other_mutex() -
 *   return: 0 if no error, or error code
 *   thread_p(in):
 *   mutex_p():
 *   timeout(in):
 *   to(in):
 *   suspended_reason(in):
 */
int
thread_suspend_with_other_mutex (cubthread::entry *thread_p, pthread_mutex_t *mutex_p, int timeout,
				 struct timespec *to, thread_resume_suspend_status suspended_reason)
{
  int r = 0;
  cubthread::entry::status old_status;
  int error = NO_ERROR;

  assert (thread_p != NULL);
  old_status = thread_p->m_status;

  pthread_mutex_lock (&thread_p->th_entry_lock);

  thread_p->start_wait_clock ();
  thread_p->m_status = cubthread::entry::status::TS_WAIT;
  thread_p->resume_status = suspended_reason;

  pthread_mutex_unlock (&thread_p->th_entry_lock);

  if (timeout == INF_WAIT)
    {
      pthread_cond_wait (&thread_p->wakeup_cond, mutex_p);
    }
  else
    {
      r = pthread_cond_timedwait (&thread_p->wakeup_cond, mutex_p, to);
    }

  /* we should restore thread's status */
  if (r != NO_ERROR)
    {
      error = (r == ETIMEDOUT) ? ER_CSS_PTHREAD_COND_TIMEDOUT : ER_CSS_PTHREAD_COND_WAIT;
      if (timeout == INF_WAIT || r != ETIMEDOUT)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	}
    }

  pthread_mutex_lock (&thread_p->th_entry_lock);

  thread_p->m_status = old_status;
  thread_p->stop_wait_clock ();

  pthread_mutex_unlock (&thread_p->th_entry_lock);

  assert (error == NO_ERROR || error == ER_CSS_PTHREAD_COND_TIMEDOUT);

  return error;
}

/*
 * thread_slot_wait_begin (), thread_slot_wait_end () - around a wait on another module's condition variable: the
 *   concurrency slot is left to the slot daemon as in a lock wait, and taken back after
 *
 * Note: the daemon takes slots only from TS_WAIT entries and from entries in a remote wait, under the entry lock, so
 *   m_slot is read under it too.
 */
void
thread_slot_wait_begin (cubthread::entry *thread_p, cubthread::entry::status &status, void *&holder)
{
  holder = nullptr;
  thread_p->lock ();
  status = thread_p->m_status;
  thread_p->m_status = cubthread::entry::status::TS_WAIT;
#if defined (SERVER_MODE)
  if (thread_p->m_slot)
    {
      holder = static_cast<void *> (thread_p->m_slot->get_holder_pool ());
      thread_p->start_waiting ();
    }
#endif
  thread_p->unlock ();
}

void
thread_slot_wait_end (cubthread::entry *thread_p, cubthread::entry::status status, void *holder)
{
  thread_p->lock ();
#if defined (SERVER_MODE)
  if (holder != nullptr)
    {
      if (thread_p->m_slot)
	{
	  thread_p->stop_waiting ();
	}
      else
	{
	  auto *pool = static_cast<cubthread::concurrency_slot_pool *> (holder);

	  pool->end_slotless_wait ();
	  pool->acquire_slot (thread_p);
	}
    }
#endif
  thread_p->m_status = status;
  thread_p->unlock ();
}

/*
 * thread_slot_remote_wait_begin (), thread_slot_remote_wait_end () - around a wait for another process: an entry
 *   keeps its concurrency slot, and the slot daemon takes it only once the wait outlasts the steal threshold while a
 *   core of the worker pool needs a slot. the entry stays TS_RUN, so the lock manager fallback and the stop path still
 *   count it as running; it is TS_WAIT only while it takes a slot again. an entry without a slot is left as it is
 */
void
thread_slot_remote_wait_begin (cubthread::entry *thread_p, void *&holder)
{
  holder = nullptr;
#if defined (SERVER_MODE)
  thread_p->lock ();
  if (thread_p->m_slot)
    {
      holder = static_cast<void *> (thread_p->m_slot->get_holder_pool ());
      assert (holder != nullptr);
      thread_p->start_waiting (true);
    }
  thread_p->unlock ();
#endif
}

void
thread_slot_remote_wait_end (cubthread::entry *thread_p, void *holder)
{
#if defined (SERVER_MODE)
  if (holder == nullptr)
    {
      return;
    }

  thread_p->lock ();
  if (thread_p->m_slot)
    {
      thread_p->stop_waiting ();
    }
  else
    {
      cubthread::entry::status status = thread_p->m_status;
      auto *pool = static_cast<cubthread::concurrency_slot_pool *> (holder);

      pool->end_slotless_wait ();
      thread_p->m_status = cubthread::entry::status::TS_WAIT;
      pool->acquire_slot (thread_p);
      thread_p->m_status = status;
      thread_p->stop_wait_clock ();
    }
  thread_p->unlock ();
#endif
}

/*
 * thread_type_to_string () - Translate thread type into string
 *                            representation
 *   return:
 *   type(in): thread type
 */
const char *
thread_type_to_string (thread_type type)
{
  switch (type)
    {
    case TT_MASTER:
      return "MASTER";
    case TT_SERVER:
      return "SERVER";
    case TT_WORKER:
      return "WORKER";
    case TT_DAEMON:
      return "DAEMON";
    case TT_LOADDB:
      return "LOADDB";
    case TT_VACUUM_MASTER:
      return "VACUUM_MASTER";
    case TT_VACUUM_WORKER:
      return "VACUUM_WORKER";
    case TT_RECOVERY:
      return "RECOVERY";
    case TT_NONE:
      return "NONE";
    }
  return "UNKNOWN";
}

/*
 * thread_status_to_string () - Translate thread status into string
 *                              representation
 *   return:
 *   type(in): thread type
 */
const char *
thread_status_to_string (cubthread::entry::status status)
{
  switch (status)
    {
    case cubthread::entry::status::TS_DEAD:
      return "DEAD";
    case cubthread::entry::status::TS_FREE:
      return "FREE";
    case cubthread::entry::status::TS_RUN:
      return "RUN";
    case cubthread::entry::status::TS_WAIT:
      return "WAIT";
    case cubthread::entry::status::TS_CHECK:
      return "CHECK";
    }
  return "UNKNOWN";
}

/*
 * thread_resume_status_to_string () - Translate thread resume status into
 *                                     string representation
 *   return:
 *   type(in): thread type
 */
const char *
thread_resume_status_to_string (thread_resume_suspend_status resume_status)
{
  switch (resume_status)
    {
    case THREAD_RESUME_NONE:
      return "RESUME_NONE";
    case THREAD_RESUME_DUE_TO_INTERRUPT:
      return "RESUME_DUE_TO_INTERRUPT";
    case THREAD_RESUME_DUE_TO_SHUTDOWN:
      return "RESUME_DUE_TO_SHUTDOWN";
    case THREAD_PGBUF_SUSPENDED:
      return "PGBUF_SUSPENDED";
    case THREAD_PGBUF_RESUMED:
      return "PGBUF_RESUMED";
    case THREAD_JOB_QUEUE_SUSPENDED:
      return "JOB_QUEUE_SUSPENDED";
    case THREAD_JOB_QUEUE_RESUMED:
      return "JOB_QUEUE_RESUMED";
    case THREAD_CSECT_READER_SUSPENDED:
      return "CSECT_READER_SUSPENDED";
    case THREAD_CSECT_READER_RESUMED:
      return "CSECT_READER_RESUMED";
    case THREAD_CSECT_WRITER_SUSPENDED:
      return "CSECT_WRITER_SUSPENDED";
    case THREAD_CSECT_WRITER_RESUMED:
      return "CSECT_WRITER_RESUMED";
    case THREAD_CSECT_PROMOTER_SUSPENDED:
      return "CSECT_PROMOTER_SUSPENDED";
    case THREAD_CSECT_PROMOTER_RESUMED:
      return "CSECT_PROMOTER_RESUMED";
    case THREAD_CSS_QUEUE_SUSPENDED:
      return "CSS_QUEUE_SUSPENDED";
    case THREAD_CSS_QUEUE_RESUMED:
      return "CSS_QUEUE_RESUMED";
    case THREAD_HEAP_CLSREPR_SUSPENDED:
      return "HEAP_CLSREPR_SUSPENDED";
    case THREAD_HEAP_CLSREPR_RESUMED:
      return "HEAP_CLSREPR_RESUMED";
    case THREAD_LOCK_SUSPENDED:
      return "LOCK_SUSPENDED";
    case THREAD_LOCK_RESUMED:
      return "LOCK_RESUMED";
    case THREAD_LOGWR_SUSPENDED:
      return "LOGWR_SUSPENDED";
    case THREAD_LOGWR_RESUMED:
      return "LOGWR_RESUMED";
    case THREAD_ALLOC_BCB_SUSPENDED:
      return "ALLOC_BCB_SUSPENDED";
    case THREAD_ALLOC_BCB_RESUMED:
      return "ALLOC_BCB_RESUMED";
    case THREAD_DWB_QUEUE_SUSPENDED:
      return "DWB_BLOCK_QUEUE_SUSPENDED";
    case THREAD_DWB_QUEUE_RESUMED:
      return "DWB_BLOCK_QUEUE_RESUMED";
    case THREAD_SLEEP_FUNC_SUSPENDED:
      return "SLEEP_FUNC_SUSPENDED";
    case THREAD_CONCURRENCY_SLOT_SUSPENDED:
      return "CONCURRENCY_SLOT_SUSPENDED";
    case THREAD_CONCURRENCY_SLOT_RESUMED:
      return "CONCURRENCY_SLOT_RESUMED";
    }
  return "UNKNOWN";
}
