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
 * thread_entry - interface of thread contextual cache. for backward compatibility it has the unintuitive name entry
 */

#ifndef _THREAD_ENTRY_HPP_
#define _THREAD_ENTRY_HPP_

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Wrong module
#endif // not SERVER_MODE and not SA_MODE

namespace cubthread
{
  class entry;
}
typedef cubthread::entry THREAD_ENTRY;

#include "error_context.hpp"
#include "memory_private_allocator.hpp"
#include "lock_deferred_wake.hpp"
#include "lockfree_transaction_def.hpp"
#include "log_lsa.hpp"      // for LOG_LSA (oos_published_ref)
#include "porting.h"        // for pthread_mutex_t, drand48_data
#include "memory_segment.h"
#include "system.h"         // for UINTPTR, INT64, HL_HEAPID

#include <memory>
#include <atomic>
#include <cstdint>
#include <thread>

#include <cassert>

#include <vector>
#include "oid.h"
// forward definitions

// from concurrency_slot.hpp
namespace cubthread
{
  class concurrency_slot;
};
// from connection_defs.h
struct css_conn_entry;
// from connection_defs.h
struct dblink_conn_entry;
// from fault_injection.h
struct fi_test_item;
// from log_system_tran.hpp
class log_system_tdes;
// from log_compress.h
struct log_zip;
// from log_prior_inflight.hpp
struct log_prior_chunk;
// from transaction_exec_token.hpp
class tx_exec_token;
// from vacuum.h
struct vacuum_worker;
// from xasl_unpack_info.hpp
struct xasl_unpack_info;
// from page_buffer.h
struct pgbuf_holder_anchor;

struct serial_repl_apply;
struct shmem_tcache;

// forward resource trackers
namespace cubbase
{
  template <typename Res>
  class resource_tracker;

  // trackers
  // memory allocations
  using alloc_tracker = resource_tracker<const void *>;
  // page fix
  using pgbuf_tracker = resource_tracker<const char *>;
}
namespace cubsync
{
  class critical_section_tracker;
}
namespace cubload
{
  class driver;
}

// for lock-free - FIXME
enum
{
  THREAD_TS_SPAGE_SAVING = 0,
  THREAD_TS_OBJ_LOCK_RES,
  THREAD_TS_OBJ_LOCK_ENT,
  THREAD_TS_CATALOG,
  THREAD_TS_SESSIONS,
  THREAD_TS_FREE_SORT_LIST,
  THREAD_TS_GLOBAL_UNIQUE_STATS,
  THREAD_TS_HFID_TABLE,
  THREAD_TS_XCACHE,
  THREAD_TS_FPCACHE,
  THREAD_TS_DWB_SLOTS,
  THREAD_TS_SERIAL_CACHE,
  THREAD_TS_LAST
};
#define THREAD_TS_COUNT  THREAD_TS_LAST
struct lf_tran_entry;

// for what?? - FIXME
/* stats for event logging */
typedef struct event_stat EVENT_STAT;
struct event_stat
{
  // todo - replace timeval with std::chrono::milliseconds
  /* slow query stats */
  struct timeval cs_waits;
  struct timeval lock_waits;
  struct timeval latch_waits;
  struct timeval slot_waits;

  /* volume expand stats */
  struct timeval extend_time;
  int extend_pages;

  /* save PRM_ID_SQL_TRACE_SLOW_MSECS for performance */
  bool trace_slow_query;

  /* log flush thread wait time */
  int trace_log_flush_time;
};

/* What OOS value reads (oos_read, oos_read_many) cost: their page fixes, the reads those fixes made and the time
 * spent in them.  A thread counts its own while it traces; a scan's trace takes the difference across its own
 * window, so a scan's figures are a part of its fetch, ioread and time. */
typedef struct oos_read_stats OOS_READ_STATS;
struct oos_read_stats
{
  struct timeval elapsed;
  UINT64 fetches;
  UINT64 ioreads;
};

typedef std::thread::id thread_id_t;

// FIXME - move these enum to cubthread::entry
enum thread_type
{
  TT_MASTER,
  TT_SERVER,
  // used to designate generic 'user' operations threads
  TT_WORKER,
  // used to designate generic system operations
  TT_DAEMON,
  TT_LOADDB,
  TT_VACUUM_MASTER,
  TT_VACUUM_WORKER,
  TT_RECOVERY,
  TT_NONE
};

// a new value must also be classified in thread_is_resumed_status () and thread_resume_status_to_string ()
// (thread_entry.cpp), in the client interrupt switch of network_sr.c and in the status table of the thread wakeup
// unit test
enum thread_resume_suspend_status
{
  THREAD_RESUME_NONE = 0,
  THREAD_RESUME_DUE_TO_INTERRUPT = 1,
  THREAD_RESUME_DUE_TO_SHUTDOWN = 2,
  THREAD_PGBUF_SUSPENDED = 3,
  THREAD_PGBUF_RESUMED = 4,
  THREAD_JOB_QUEUE_SUSPENDED = 5,
  THREAD_JOB_QUEUE_RESUMED = 6,
  THREAD_CSECT_READER_SUSPENDED = 7,
  THREAD_CSECT_READER_RESUMED = 8,
  THREAD_CSECT_WRITER_SUSPENDED = 9,
  THREAD_CSECT_WRITER_RESUMED = 10,
  THREAD_CSECT_PROMOTER_SUSPENDED = 11,
  THREAD_CSECT_PROMOTER_RESUMED = 12,
  THREAD_CSS_QUEUE_SUSPENDED = 13,
  THREAD_CSS_QUEUE_RESUMED = 14,
  THREAD_HEAP_CLSREPR_SUSPENDED = 15,
  THREAD_HEAP_CLSREPR_RESUMED = 16,
  THREAD_LOCK_SUSPENDED = 17,
  THREAD_LOCK_RESUMED = 18,
  THREAD_LOGWR_SUSPENDED = 19,
  THREAD_LOGWR_RESUMED = 20,
  THREAD_ALLOC_BCB_SUSPENDED = 21,
  THREAD_ALLOC_BCB_RESUMED = 22,
  THREAD_DWB_QUEUE_SUSPENDED = 23,
  THREAD_DWB_QUEUE_RESUMED = 24,
  THREAD_SLEEP_FUNC_SUSPENDED = 25,
  THREAD_CONCURRENCY_SLOT_SUSPENDED = 26,
  THREAD_CONCURRENCY_SLOT_RESUMED = 27,
};

namespace cubthread
{

  // cubthread::entry
  //
  //  description
  //    this is the thread context used by most server module functions to access thread-specific information quickly
  //
  //  note
  //    in CUBRID, thread entries are pooled and dispatched by cubthread::manager. see thread_manager.hpp for details.
  //
  //    this is an implementation in progress. for backward compatibility, all legacy members in this class are public;
  //    however, they will be gradually converted into private members with access functions
  //
  //    this header is paired with thread_compat.hpp which is used for compatibility between modules. only server
  //    module (with its SERVER_MODE and SA_MODE versions) has access to the content of this entry. client modules only
  //    sees a void pointer.
  //
  //    to avoid major refactoring, the THREAD_ENTRY alias is kept
  //
  //  todo
  //    make member variable private
  //
  //    remove content that does not belong here
  //
  //    migrate here thread entry related functionality from thread.c/h
  //
  class entry
  {
    public:
      entry ();
      ~entry ();

      // enumerations
      enum class status
      {
	TS_DEAD,
	TS_FREE,
	TS_RUN,
	TS_WAIT,
	TS_CHECK
      };

      // public functions
      void request_lock_free_transactions (void);   // todo: lock-free refactoring

      // The rules of thumbs is to always use private members. Until a complete refactoring, these members will remain
      // public
      int index;			/* thread entry index */
      int pgbuf_fix_req_cnt;	/* per-thread page-fix request count; pgbuf monitor shard (see page_buffer.c).
				 * Lives in the thread entry (always cache-hot on the fix path) instead of a global
				 * counter, whose separate cache line was reloaded on every page fix. Single-writer
				 * (this thread); the periodic LRU-quota consumer sums across entries for a coarse ratio. */
      int pgbuf_pg_unfix_cnt;	/* per-thread page-unfix count; pgbuf monitor shard (see above) */
      thread_type type;		/* thread type */
      UINT64 pgbuf_io_read_cnt;	/* per-thread count of page-buffer misses on permanent volumes; single-writer
				 * (this thread) in pgbuf_claim_bcb_for_fix (), read by this thread to detect
				 * heap page misses during an inner index lookup */
      thread_id_t emulate_tid;	/* emulated thread id; applies to non-worker threads, when works on behalf of a worker
				   * thread */
      int client_id;		/* client id whom this thread is responding */
      int tran_index;		/* tran index to which this thread belongs */
      int private_lru_index;	/* private lru index when transaction quota is used */
      pthread_mutex_t tran_index_lock;
      unsigned int rid;		/* request id which this thread is processing */
      status m_status;			/* thread status */

      /* both m_core_mutex and th_entry_lock can be held simultaneously. */
      /* to avoid deadlocks, you must follow a consistent locking order; th_entry_lock should be acquired first. */
      pthread_mutex_t th_entry_lock;	/* latch for this thread entry */
      pthread_cond_t wakeup_cond;	/* wakeup condition */

      HL_HEAPID private_heap_id;	/* id of thread private memory allocator */

      css_conn_entry *conn_entry;	/* conn entry ptr */

      xasl_unpack_info *xasl_unpack_info_ptr;     /* XASL_UNPACK_INFO * */
      int xasl_errcode;		/* xasl errorcode */
      int xasl_recursion_depth;

      unsigned int rand_seed;	/* seed for rand_r() */
      struct drand48_data rand_buf;	/* seed for lrand48_r(), drand48_r() */

      thread_resume_suspend_status resume_status;		/* resume status */
      int request_latch_mode;	/* for page latch support */
      int request_fix_count;
      bool victim_request_fail;
      bool interrupted;		/* is this request/transaction interrupted ? */
      std::atomic_bool shutdown;		/* is server going down? */
      bool check_interrupt;		/* check_interrupt == false, during fl_alloc* function call. */
      int wait_msecs_override;	/* lock and page latch waiting time of this thread alone, or LK_WAIT_NOT_OVERRIDDEN
				 * to wait as its transaction does. a task changes it through
				 * logtb_set_thread_wait_msecs () and restores it before it ends; the constructor and
				 * entry_manager (recycle_context, retire_context) reset it. see
				 * logtb_set_thread_wait_msecs () for why this lives here and not in LOG_TDES. */
      int growth_debt_usecs;	/* how long the thread has to sleep for the memory it took near the work memory limit:
				 * workmem_pay_growth_debt () */
      bool growth_waits_scan;	/* it took memory so fast that it has to sleep until the next scan of the limit */
      bool wait_for_latch_promote;	/* this thread is waiting for latch promotion */
      entry *next_wait_thrd;

      void *lockwait;
      INT64 lockwait_stime;		/* time in milliseconds */
      int lockwait_msecs;		/* time in milliseconds */
      int lockwait_state;
      lk_thread_deferred_wake deferred_wake;
      void *query_entry;
      entry *tran_next_wait;
      entry *worker_thrd_list;	/* worker thread on job queue */

      struct log_zip *log_zip_undo;
      struct log_zip *log_zip_redo;
      struct log_zip *log_unzip_undo;	/* reader side: decompressing an undo image back out */
      char *log_data_ptr;
      int log_data_length;
      UINTPTR log_scratch_heap_id;
      struct log_prior_chunk *log_chunk_reserve;	/* set aside for the commit this thread runs (log_prior_reserve ()) */
      struct log_prior_chunk *log_chunk;	/* the log records this thread makes are cut from it */

      bool no_logging;

      int net_request_index;	/* request index of net server functions */
      tx_exec_token *exec_token;	/* the execution token this request took (logtb_exec_begin ()) */

      struct vacuum_worker *vacuum_worker;	/* Vacuum worker info */

      bool sort_stats_active;

      EVENT_STAT event_stats;

      /* for query profile */
      int trace_format;
      bool on_trace;
      bool clear_trace;
      OOS_READ_STATS oos_read_stats;	/* only while on_trace; never reset, read as differences */
      bool trace_plan_detail;	/* XASL_TRACE_PLAN_DETAIL: the trace shows the compiled expression programs */

      /* for lock free structures */
      lf_tran_entry *tran_entries[THREAD_TS_COUNT];

      /* for supplemental log */
      bool no_supplemental_log;
      bool trigger_involved;
      bool serial_restart;	/* the object being forced restarts a serial; see LC_FLAG_SERIAL_RESTART */
      struct serial_repl_apply *serial_repl_apply;	/* the log applier's _db_serial row image being forced, or NULL */
      bool is_cdc_daemon;

      /* support multi-process unloaddb
       * _unload_parallel_process_idx is only valid when (_unload_cnt_parallel_process > 1).
       * At this time, _unload_parallel_process_idx can have values ​​between 0 and (_unload_cnt_parallel_process-1).
       */
#define  NO_UNLOAD_PARALLEL_PROCESSIING (-1)
      int _unload_parallel_process_idx;
      int _unload_cnt_parallel_process;

      HL_HEAPID own_heap_id;	/* the heap of this entry for its whole life; private_heap_id names another allocator for a
				 * while (db_change_private_heap ()) */
      HL_HEAPID request_heap_id;	/* active request heap; equals own_heap_id when no connection heap is bound */
#if defined (SERVER_MODE)
      shmem_tcache *shared_tcache;	/* thread-local small-block cache for hot shared heaps */
      uint64_t workmem_conn_claim_ok;	/* per-thread primary connection heap claims */
      uint64_t workmem_conn_claim_busy;	/* per-thread non-nested claims that found the connection heap held */
#endif

#if !defined(NDEBUG)
      fi_test_item *fi_test_array;

      int count_private_allocators;

      // what the thread works on, for the log of a resource it did not give back
      struct work_info
      {
	const char *request;
	std::int64_t query_id;
	char sql[256];			// the beginning of the last statement
	const char *memory_limit;	// what work_memory_limit did to it, NULL if nothing
      } work;
#endif
      std::atomic_int m_qlist_count;
      int read_ovfl_pages_count; // For Vacuum only.

      cubload::driver *m_loaddb_driver;

      pthread_mutex_t m_px_lock_mutex;
      pthread_mutex_t m_px_stats_mutex;
      UINT64 *m_px_stats;
      entry *m_px_orig_thread_entry;
      bool m_uses_px_stats;

      /* OOS value chains published by the current logical heap-record insert, in insert order: head
       * OOS OID plus the identity stamp the chain was created with (CBRD-26950). The HA applier's
       * stub fixup rewrites both fields of each OOS inline stub from these pairs, so the slave's
       * stubs carry the stamps the slave itself issued and never depend on reading OOS storage. A
       * NULL OID with a NULL stamp is the multi-chunk replication boundary marker. A reused entry names
       * no chain: an UPDATE reused that column's stub, and the replica takes the stub of its own previous
       * version (CBRD-27230). The layout mirrors oos_chain_ref (oos_file.hpp) but is kept separate so
       * this header does not depend on storage headers. */
      struct oos_published_ref
      {
	OID oid;
	LOG_LSA identity_stamp;
	bool reused = false;
	LOG_LSA log_lsa = NULL_LSA;	/* RVOOS_INSERT of the chain's head chunk, for the supplemental log */
      };
      cubmem::vector<oos_published_ref> oos_oids { shmem_heap_id_unlimited (SHMEM_ID_THREAD_MGR) };
      /* paired 1:1 with oos_oids for replication: each OID's attribute id and whether it is an internal LOB node */
      cubmem::vector<int> oos_attrids { shmem_heap_id_unlimited (SHMEM_ID_THREAD_MGR) };
      cubmem::vector<bool> oos_is_internal_lob { shmem_heap_id_unlimited (SHMEM_ID_THREAD_MGR) };

      void clear_oos_tracking ()
      {
	oos_oids.clear ();
	oos_attrids.clear ();
	oos_is_internal_lob.clear ();
      }
      /* pair the not yet paired oos_oids entries below end with attrid and kind */
      void pair_oos_oids (size_t end, int attrid, bool is_internal_lob)
      {
	oos_attrids.resize (end, attrid);
	oos_is_internal_lob.resize (end, is_internal_lob);
      }
      bool oos_tracking_is_paired () const
      {
	return oos_attrids.size () == oos_oids.size () && oos_is_internal_lob.size () == oos_oids.size ();
      }

      /* Standalone loaddb assigns already-stored Internal LOB locators through the workspace, which drops their
       * transport marker; while set, locator force re-reads such records so the heap sink turns the locator
       * back into a stub. */
      bool internal_lob_adopts_locators;

      /* OOS value chains of the row version the current UPDATE or DELETE replaces, and the row they belong to.
       * The supplemental log of that DML copies their values (LOG_SUPPLEMENT_OOS_COPY). */
      struct supp_oos_old_ref
      {
	OID oid;
	LOG_LSA identity_stamp;
	int lob_type = 0;		/* DB_TYPE_BLOB or DB_TYPE_CLOB for an Internal LOB, else 0 (DB_TYPE_NULL) */
	INT64 lob_length = 0;		/* an Internal LOB's logical length: bytes for CLOB, bits for BLOB */
      };
      cubmem::vector<supp_oos_old_ref> supp_oos_old_refs { shmem_heap_id_unlimited (SHMEM_ID_THREAD_MGR) };
      OID supp_oos_old_owner = OID_INITIALIZER;

      /* Reusable per-thread scratch buffers leased by a single scoped heap_pending_record on server
       * INSERT/UPDATE paths. Nested callers (e.g., FK cascade) see in_use == true and fall back cleanly. */
      struct pending_record_scratch
      {
	char *record_buf = nullptr;
	std::size_t record_cap = 0;
	char *payload_buf = nullptr;
	std::size_t payload_cap = 0;
	bool in_use = false;
      };
      pending_record_scratch m_pending_record_scratch;


      bool m_is_private_lru_enabled;
      struct pgbuf_holder_anchor *m_holder_anchor;

      /* UUIDv7 per-thread state for monotonic generation */
      uint64_t uuidv7_last_ms;        /* last used millisecond timestamp */
      uint8_t uuidv7_seq;            /* sequence counter within same millisecond (GUID_V7_SEQ_BITS : 8 bits) */
#if defined (SERVER_MODE)
      /* concurrency slot held by the entry; only set for workers from an elastic worker pool */
      std::unique_ptr<cubthread::concurrency_slot> m_slot;
#endif

      thread_id_t get_id ();
      pthread_t get_posix_id ();
      void register_id ();
      void unregister_id ();
      bool is_on_current_thread () const;

      void return_lock_free_transaction_entries (void);

      void release_packet (void *buffer);

      void lock (void);
      void unlock (void);

      cuberr::context &get_error_context (void)
      {
	return m_error;
      }

      cubbase::alloc_tracker &get_alloc_tracker (void)
      {
	return m_alloc_tracker;
      }
      // what is given back by hand and that no end of a request frees: elements of the areas, fixes of cache entries
      cubbase::alloc_tracker &get_element_tracker (void)
      {
	return m_element_tracker;
      }
      cubbase::pgbuf_tracker &get_pgbuf_tracker (void)
      {
	return m_pgbuf_tracker;
      }
      cubsync::critical_section_tracker &get_csect_tracker (void)
      {
	return m_csect_tracker;
      }
      void inc_csect_hold_count (void) noexcept
      {
	m_csect_hold_count++;
      }
      void dec_csect_hold_count (void) noexcept
      {
	m_csect_hold_count--;
      }
      int get_csect_hold_count (void) const noexcept
      {
	return m_csect_hold_count;
      }
#if defined (SERVER_MODE)
      void inc_in_rv_critical_path (void) noexcept
      {
	m_in_rv_critical_path++;
      }
      void dec_in_rv_critical_path (void) noexcept
      {
	m_in_rv_critical_path--;
      }
      uint8_t get_in_rv_critical_path (void) const noexcept
      {
	return m_in_rv_critical_path;
      }
      void inc_in_rv_optional_insert (void) noexcept
      {
	m_in_rv_optional_insert++;
      }
      void dec_in_rv_optional_insert (void) noexcept
      {
	m_in_rv_optional_insert--;
      }
      uint8_t get_in_rv_optional_insert (void) const noexcept
      {
	return m_in_rv_optional_insert;
      }
      void inc_in_rv_reserve (void) noexcept
      {
	m_in_rv_reserve++;
      }
      void dec_in_rv_reserve (void) noexcept
      {
	m_in_rv_reserve--;
      }
      uint8_t get_in_rv_reserve (void) const noexcept
      {
	return m_in_rv_reserve;
      }
#if !defined (NDEBUG)
      void inc_in_rv_debug_diag (void) noexcept
      {
	m_in_rv_debug_diag++;
      }
      void dec_in_rv_debug_diag (void) noexcept
      {
	m_in_rv_debug_diag--;
      }
      uint8_t get_in_rv_debug_diag (void) const noexcept
      {
	return m_in_rv_debug_diag;
      }
#endif
#endif

      log_system_tdes *get_system_tdes (void)
      {
	return m_systdes;
      }
      void set_system_tdes (log_system_tdes *sys_tdes)
      {
	m_systdes = sys_tdes;
      }
      void reset_system_tdes (void)
      {
	m_systdes = NULL;
      }
      void claim_system_worker ();
      void retire_system_worker ();

      void end_resource_tracks (void);
      void push_resource_tracks (void);
      void pop_resource_tracks (void);

      void assign_lf_tran_index (lockfree::tran::index idx);
      lockfree::tran::index pull_lf_tran_index ();
      lockfree::tran::index get_lf_tran_index ();

#if defined (SERVER_MODE)
      void start_waiting (bool steal_on_demand = false);
      void stop_waiting ();
#endif

      // the clock of the current suspension, shown by SHOW THREADS as Wait_elapsed_msecs. the owner thread starts
      // it when it enters a wait and stops it before it resumes; other threads only read it.
      void start_wait_clock (void);
      void stop_wait_clock (void);
      std::int64_t get_wait_elapsed_msecs (void) const;	// -1 when no wait clock is running
      bool is_cleared (void) const
      {
	return m_cleared;
      }
      inline UINTPTR get_or_create_log_scratch_heap (void)
      {
	UINTPTR hid = __atomic_load_n (&log_scratch_heap_id, __ATOMIC_ACQUIRE);
	if (__builtin_expect (hid != 0, 1))
	  {
	    return hid;
	  }
	return create_log_scratch_heap_slow ();
      }
      UINTPTR create_log_scratch_heap_slow (void);
      inline void free_log_scratch (void)
      {
	if (__builtin_expect (log_zip_undo == NULL && log_zip_redo == NULL
			      && log_unzip_undo == NULL && log_data_ptr == NULL, 1))
	  {
	    return;
	  }
	free_log_scratch_slow ();
      }
      void free_log_scratch_slow (void);

    private:
      void clear_resources (void);

      thread_id_t m_id;
#if !defined (WINDOWS)
      pthread_t m_posix_id = 0;
#endif

      // error manager context
      cuberr::context m_error;

      // TODO: move all members her
      bool m_cleared;

      // trackers
      cubbase::alloc_tracker &m_alloc_tracker;
      cubbase::alloc_tracker &m_element_tracker;
      cubbase::pgbuf_tracker &m_pgbuf_tracker;
      cubsync::critical_section_tracker &m_csect_tracker;
      int m_csect_hold_count;
#if defined (SERVER_MODE)
      uint8_t m_in_rv_critical_path;
      uint8_t m_in_rv_optional_insert;
      uint8_t m_in_rv_reserve;
#if !defined (NDEBUG)
      uint8_t m_in_rv_debug_diag;
#endif
#endif
      log_system_tdes *m_systdes;

      lockfree::tran::index m_lf_tran_index;

      std::atomic<std::int64_t> m_wait_start_nsecs;	// steady clock time the current wait started, 0 if none
  };

#if defined (SERVER_MODE)
  extern bool thread_holds_unrecoverable_resource (void) noexcept;
  // for a request or a task that caught std::bad_alloc and goes on: sets the error, and ends the server when the thread
  // still holds a page, a critical section or a system operation
  extern void on_bad_alloc_in_worker (entry *thread_p, const char *where) noexcept;
#endif

} // namespace cubthread

#ifndef _THREAD_COMPAT_HPP_
// The whole code uses THREAD_ENTRY... It is ridiculous to change entire code to rename.
typedef cubthread::entry THREAD_ENTRY;
typedef std::thread::id thread_id_t;
#endif // _THREAD_COMPAT_HPP_

//////////////////////////////////////////////////////////////////////////
// alias functions for C legacy code
//
// use inline functions instead definitions
//////////////////////////////////////////////////////////////////////////

inline int
thread_get_recursion_depth (cubthread::entry *thread_p)
{
  return thread_p->xasl_recursion_depth;
}

inline void
thread_inc_recursion_depth (cubthread::entry *thread_p)
{
  thread_p->xasl_recursion_depth++;
}

inline void
thread_dec_recursion_depth (cubthread::entry *thread_p)
{
  thread_p->xasl_recursion_depth--;
}

inline void
thread_clear_recursion_depth (cubthread::entry *thread_p)
{
  thread_p->xasl_recursion_depth = 0;
}

inline void
thread_trace_on (cubthread::entry *thread_p)
{
  thread_p->on_trace = true;
}

inline void
thread_trace_off (cubthread::entry *thread_p)
{
  thread_p->on_trace = false;
}

inline void
thread_set_trace_format (cubthread::entry *thread_p, int format)
{
  thread_p->trace_format = format;
}

inline bool
thread_is_on_trace (cubthread::entry *thread_p)
{
  return thread_p->on_trace;
}

inline void
thread_set_clear_trace (cubthread::entry *thread_p, bool clear)
{
  thread_p->clear_trace = clear;
}

inline bool
thread_need_clear_trace (cubthread::entry *thread_p)
{
  return thread_p->clear_trace;
}

inline bool
thread_get_sort_stats_active (cubthread::entry *thread_p)
{
  return thread_p->sort_stats_active;
}

inline bool
thread_set_sort_stats_active (cubthread::entry *thread_p, bool new_flag)
{
  bool old_flag = thread_p->sort_stats_active;
  thread_p->sort_stats_active = new_flag;
  return old_flag;
}

inline cubthread::entry *
thread_get_main_thread (cubthread::entry *thread_p)
{
  assert (thread_p != nullptr);

  cubthread::entry *current = thread_p;

  // Safety limit to prevent infinite traversal in case of corrupted hierarchy
  constexpr int MAX_DEPTH = 8;

  for (int i = 0; i < MAX_DEPTH; ++i)
    {
      cubthread::entry *parent = current->m_px_orig_thread_entry;

      // Found root (nullptr) or a self-referencing main thread
      if (parent == nullptr || parent == current)
	{

	  return current;
	}

      // Detect logical cycles (looping back to the starting thread)
      if ( unlikely (parent == thread_p))
	{
	  assert (false && "Cycle detected in thread hierarchy");
	  return thread_p;
	}

      current = parent;
    }

  // Fallback for unexpectedly deep chains or undetected complex cycles
  assert (false && "Thread hierarchy depth exceeded limit");
  return thread_p;
}

/* a parallel query pool thread running a task for another thread; a leader marks itself, which is not one */
inline bool
thread_is_px_worker (const cubthread::entry *thread_p)
{
  return thread_p->m_px_orig_thread_entry != nullptr && thread_p->m_px_orig_thread_entry != thread_p;
}

inline void
thread_lock_entry (cubthread::entry *thread_p)
{
  thread_p->lock ();
}

inline void
thread_unlock_entry (cubthread::entry *thread_p)
{
  thread_p->unlock ();
}

void thread_suspend_wakeup_and_unlock_entry (cubthread::entry *p, thread_resume_suspend_status suspended_reason);
int thread_suspend_timeout_wakeup_and_unlock_entry (cubthread::entry *p, struct timespec *t,
    thread_resume_suspend_status suspended_reason);
void thread_wakeup (cubthread::entry *p, thread_resume_suspend_status resume_reason);
void thread_check_suspend_reason_and_wakeup (cubthread::entry *thread_p, thread_resume_suspend_status resume_reason,
    thread_resume_suspend_status suspend_reason);
void thread_wakeup_already_had_mutex (cubthread::entry *p, thread_resume_suspend_status resume_reason);
int thread_suspend_with_other_mutex (cubthread::entry *p, pthread_mutex_t *mutexp, int timeout, struct timespec *to,
				     thread_resume_suspend_status suspended_reason);
void thread_slot_wait_begin (cubthread::entry *p, cubthread::entry::status &status, void *&holder);
void thread_slot_wait_end (cubthread::entry *p, cubthread::entry::status status, void *holder);
void thread_slot_remote_wait_begin (cubthread::entry *p, void *&holder);
void thread_slot_remote_wait_end (cubthread::entry *p, void *holder);

const char *thread_type_to_string (thread_type type);
const char *thread_status_to_string (cubthread::entry::status status);
const char *thread_resume_status_to_string (thread_resume_suspend_status resume_status);

/* UUIDv7 state accessors */
inline void
thread_get_uuidv7_state (cubthread::entry *thread_p, uint64_t *last_ms, uint8_t *seq)
{
  assert (thread_p != NULL);
  *last_ms = thread_p->uuidv7_last_ms;
  *seq = thread_p->uuidv7_seq;
}

inline void
thread_set_uuidv7_state (cubthread::entry *thread_p, uint64_t last_ms, uint8_t seq)
{
  assert (thread_p != NULL);
  thread_p->uuidv7_last_ms = last_ms;
  thread_p->uuidv7_seq = seq;
}

#endif // _THREAD_ENTRY_HPP_
