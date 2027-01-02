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
 * vacuum.c - Vacuuming system implementation.
 *
 */
#if !defined(WINDOWS)
#define __STDC_FORMAT_MACROS
#include <inttypes.h>
#endif

#include "system.h"
#include "vacuum.h"

#include "base_flag.hpp"
#include "boot_sr.h"
#include "btree.h"
#include "dbtype.h"
#include "bestspace.hpp"
#include "fault_injection.h"
#include "heap_file.h"
#include "lockfree_circular_queue.hpp"
#include "log_append.hpp"
#include "log_compress.h"
#include "log_lsa.hpp"
#include "log_impl.h"
#include "log_reader.hpp"
#include "mvcc.h"
#include "mvcc_table.hpp"
#include "object_representation.h"
#include "object_representation_sr.h"
#include "overflow_file.h"
#include "vacuum_block_data_queue.hpp"
#include "vacuum_oos.hpp"
#include "vacuum_oos_retry_filter.hpp"
#include "vacuum_retry_schedule.hpp"
#include "page_buffer.h"
#include "perf_monitor.h"
#include "resource_shared_pool.hpp"
#include "thread_entry_task.hpp"
#if defined (SERVER_MODE)
#include "thread_daemon.hpp"
#endif /* SERVER_MODE */
#include "thread_looper.hpp"
#include "thread_manager.hpp"
#if defined (SERVER_MODE)
#include "thread_worker_pool_impl.hpp"
#include "monitor_vacuum_ovfp_threshold.hpp"
#endif // SERVER_MODE
#include "tde.h"
#include "util_func.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <new>
#include <stack>
#include <type_traits>
#include <vector>

#include <cstring>
#include "memory_private_allocator.hpp"
#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* The maximum number of slots in a page if all of them are empty.
 * IO_MAX_PAGE_SIZE is used for page size and any headers are ignored (it
 * wouldn't bring a significant difference).
 */
#define MAX_SLOTS_IN_PAGE (IO_MAX_PAGE_SIZE / sizeof (SPAGE_SLOT))

/* The default number of cached entries in a vacuum statistics cache */
#define VACUUM_STATS_CACHE_SIZE 100

/* Get first log page identifier in a log block */
#define VACUUM_FIRST_LOG_PAGEID_IN_BLOCK(blockid) \
  ((blockid) * vacuum_Data.log_block_npages)
/* Get last log page identifier in a log block */
#define VACUUM_LAST_LOG_PAGEID_IN_BLOCK(blockid) \
  (VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (blockid + 1) - 1)

/*
 * Vacuum data section.
 * Vacuum data contains useful information for the vacuum process. There are
 * several fields, among which a table of entries which describe the progress
 * of processing log data for vacuum.
 *
 * Vacuum data is organized as a queue of VACUUM_DATA_PAGE pages. Each page has a header and an array of
 * VACUUM_DATA_ENTRY.
 *
 * The vacuum_Data global variable keeps useful meta-data which does not required disk storage.
 */

/* Vacuum log block data.
 *
 * Stores information on a block of log data relevant for vacuum.c
 */
typedef struct vacuum_data_entry VACUUM_DATA_ENTRY;
struct vacuum_data_entry
{
  // *INDENT-OFF*
  VACUUM_LOG_BLOCKID blockid;       // blockid and flags
  LOG_LSA start_lsa;                // lsa of last mvcc op log record in block
  MVCCID oldest_visible_mvccid;     // oldest visible MVCCID while block was logged
  MVCCID newest_mvccid;             // newest MVCCID in log block

  vacuum_data_entry () = default;
  vacuum_data_entry (const log_lsa & lsa, MVCCID oldest, MVCCID newest);
  vacuum_data_entry (const log_header & hdr);

  VACUUM_LOG_BLOCKID get_blockid () const;

  bool is_available () const;
  bool is_vacuumed () const;
  bool is_job_in_progress () const;
  bool was_interrupted () const;

  void set_vacuumed ();
  void set_job_in_progress ();
  void set_interrupted ();

  // *INDENT-ON*
};

/* One flag is required for entries currently being vacuumed. In order to
 * avoid using an extra-field and because blockid will not use all its 64 bits
 * first bit will be used for this flag.
 */
/* Bits used for flag */
#define VACUUM_DATA_ENTRY_FLAG_MASK	  0xE000000000000000
/* Bits used for blockid */
#define VACUUM_DATA_ENTRY_BLOCKID_MASK	  0x1FFFFFFFFFFFFFFF

/* Flags */
/* The represented block is being vacuumed */
#define VACUUM_BLOCK_STATUS_MASK		  0xC000000000000000
#define VACUUM_BLOCK_STATUS_VACUUMED		  0x8000000000000000
#define VACUUM_BLOCK_STATUS_IN_PROGRESS_VACUUM	  0x4000000000000000
#define VACUUM_BLOCK_STATUS_AVAILABLE		  0x0000000000000000

#define VACUUM_BLOCK_FLAG_INTERRUPTED		  0x2000000000000000

/* Access fields in a vacuum data table entry */
/* Get blockid (use mask to cancel flag bits) */
#define VACUUM_BLOCKID_WITHOUT_FLAGS(blockid) \
  ((blockid) & VACUUM_DATA_ENTRY_BLOCKID_MASK)

/* Get flags from blockid. */
#define VACUUM_BLOCKID_GET_FLAGS(blockid) \
  ((blockid) & VACUUM_DATA_ENTRY_FLAG_MASK)

/* Vacuum block status: requested means that vacuum data has assigned it as
 * a job, but no worker started it yet; running means that a work is currently
 * vacuuming based on this entry's block.
 */
/* Get vacuum block status */
#define VACUUM_BLOCK_STATUS(blockid) \
  ((blockid) & VACUUM_BLOCK_STATUS_MASK)

/* Check vacuum block status */
#define VACUUM_BLOCK_STATUS_IS_VACUUMED(blockid) \
  (VACUUM_BLOCK_STATUS (blockid) == VACUUM_BLOCK_STATUS_VACUUMED)
#define VACUUM_BLOCK_STATUS_IS_IN_PROGRESS(blockid) \
  (VACUUM_BLOCK_STATUS (blockid) == VACUUM_BLOCK_STATUS_IN_PROGRESS_VACUUM)
#define VACUUM_BLOCK_STATUS_IS_AVAILABLE(blockid) \
  (VACUUM_BLOCK_STATUS (blockid) == VACUUM_BLOCK_STATUS_AVAILABLE)

/* Set vacuum block status */
#define VACUUM_BLOCK_STATUS_SET_VACUUMED(blockid) \
  ((blockid) = ((blockid) & ~VACUUM_BLOCK_STATUS_MASK) | VACUUM_BLOCK_STATUS_VACUUMED)
#define VACUUM_BLOCK_STATUS_SET_IN_PROGRESS(blockid) \
  ((blockid) = ((blockid) & ~VACUUM_BLOCK_STATUS_MASK) | VACUUM_BLOCK_STATUS_IN_PROGRESS_VACUUM)
#define VACUUM_BLOCK_STATUS_SET_AVAILABLE(blockid) \
  ((blockid) = ((blockid) & ~VACUUM_BLOCK_STATUS_MASK) | VACUUM_BLOCK_STATUS_AVAILABLE)

#define VACUUM_BLOCK_IS_INTERRUPTED(blockid) \
  (((blockid) & VACUUM_BLOCK_FLAG_INTERRUPTED) != 0)
#define VACUUM_BLOCK_SET_INTERRUPTED(blockid) \
  ((blockid) |= VACUUM_BLOCK_FLAG_INTERRUPTED)
#define VACUUM_BLOCK_CLEAR_INTERRUPTED(blockid) \
  ((blockid) &= ~VACUUM_BLOCK_FLAG_INTERRUPTED)

/* Vacuum data page.
 *
 * One page of vacuum data file.
 */
// *INDENT-OFF*
typedef struct vacuum_data_page VACUUM_DATA_PAGE;
struct vacuum_data_page
{
  VPID next_page;
  INT16 index_unvacuumed;
  INT16 index_free;

  /* First vacuum data entry in page. It is followed by other entries based on the page capacity. */
  VACUUM_DATA_ENTRY data[1];

  static const INT16 INDEX_NOT_FOUND = -1;

  bool is_empty () const;
  bool is_index_valid (INT16 index) const;
  INT16 get_index_of_blockid (VACUUM_LOG_BLOCKID blockid) const;

  VACUUM_LOG_BLOCKID get_first_blockid () const;
};
// *INDENT-ON*
#define VACUUM_DATA_PAGE_HEADER_SIZE (offsetof (VACUUM_DATA_PAGE, data))

/*
 * Overwritten versions of pgbuf_fix, pgbuf_unfix and pgbuf_set_dirty, adapted for the needs of vacuum data.
 *
 * NOTE: These macro's should make sure that first/last vacuum data pages are not unfixed or re-fixed.
 */

/* Fix a vacuum data page. If the VPID matches first or last vacuum data page, then the respective page is returned.
 * Otherwise, the page is fixed from page buffer.
 */
#define vacuum_fix_data_page(thread_p, vpidp)									  \
  /* Check if page is vacuum_Data.first_page */									  \
  (vacuum_Data.first_page != NULL && VPID_EQ (pgbuf_get_vpid_ptr ((PAGE_PTR) vacuum_Data.first_page), vpidp) ?	  \
   /* True: vacuum_Data.first_page */										  \
   vacuum_Data.first_page :											  \
   /* False: check if page is vacuum_Data.last_page. */								  \
   vacuum_Data.last_page != NULL && VPID_EQ (pgbuf_get_vpid_ptr ((PAGE_PTR) vacuum_Data.last_page), vpidp) ?	  \
   /* True: vacuum_Data.last_page */										  \
   vacuum_Data.last_page :											  \
   /* False: fix the page. */									  		  \
   (VACUUM_DATA_PAGE *) pgbuf_fix (thread_p, vpidp, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH))

/* Unfix vacuum data page. If the page is first or last in vacuum data, it is not unfixed. */
#define vacuum_unfix_data_page(thread_p, data_page) \
  do \
    { \
      if ((data_page) != vacuum_Data.first_page && (data_page) != vacuum_Data.last_page) \
	{ \
	  /* Do not unfix first or last page. */ \
	  pgbuf_unfix (thread_p, (PAGE_PTR) (data_page)); \
	} \
      (data_page) = NULL; \
    } while (0)

static inline void
vacuum_set_dirty_data_page_dont_free (cubthread::entry * thread_p, vacuum_data_page * data_page)
{
  assert (data_page != NULL);
  pgbuf_set_dirty (thread_p, (PAGE_PTR) (data_page), DONT_FREE);
}

/* Unfix first and last vacuum data page. */
#define vacuum_unfix_first_and_last_data_page(thread_p) \
  do \
    { \
      if (vacuum_Data.last_page != NULL && vacuum_Data.last_page != vacuum_Data.first_page) \
	{ \
	  pgbuf_unfix (thread_p, (PAGE_PTR) vacuum_Data.last_page); \
	} \
      vacuum_Data.last_page = NULL; \
      if (vacuum_Data.first_page != NULL) \
	{ \
	  pgbuf_unfix (thread_p, (PAGE_PTR) vacuum_Data.first_page); \
	} \
      vacuum_Data.first_page = NULL; \
    } while (0)

// *INDENT-OFF*

//
// vacuum_job_cursor is a class that helps tracking job generation progress. its main indicative of progress is the
//    blockid; however, after removing/adding log blocks to vacuum data this blockid can be relocated to a different
//    page. it is cursor's job to maintain the correct position of blocks.
//
class vacuum_job_cursor
{
  public:
    vacuum_job_cursor ();
    ~vacuum_job_cursor ();

    bool is_valid () const;       // return true if cursor valid (get_current_entry can be called)
    bool is_loaded () const;      // return true if cursor page/index are loaded

    void increment_blockid ();                  // increment cursor blockid
    void set_on_vacuum_data_start ();           // set cursor blockid to first block in vacuum data
    void readjust_to_vacuum_data_changes ();    // readjust cursor blockid after changes to vacuum data

    // getters
    VACUUM_LOG_BLOCKID get_blockid () const;
    const VPID &get_page_vpid () const;
    vacuum_data_page *get_page () const;
    INT16 get_index () const;

    const vacuum_data_entry &get_current_entry () const;    // get current entry; cursor must be valid
    bool is_current_entry_due () const;                     // false while an interrupted job waits to run again
    void start_job_on_current_entry ();

    // Rewind interrupted jobs only at the beginning of a master iteration.
    int force_data_update (bool retry_interrupted = false);
    void unload ();                                   // unload page/index
    void load ();                                     // load page/index

  private:
    void change_blockid (VACUUM_LOG_BLOCKID blockid);       // reset m_blockid to argument
    void reload ();                                         // reload; if a page is loaded and if it contains current
                                                            // blockid, current configuration is kept
    void search ();                                         // search page/index of cursor blockid

    VACUUM_LOG_BLOCKID m_blockid;     // current cursor blockid
    vacuum_retry_schedule m_retries;  // when each interrupted job may run again
    VACUUM_DATA_PAGE *m_page;         // loaded page of blockid or null
    INT16 m_index;                    // loaded index of blockid or INDEX_NOT_FOUND
};

// helper macros for printing vacuum_job_cursor
#define vacuum_job_cursor_print_format "vacuum_job_cursor(%lld, %d|%d|%d)"
#define vacuum_job_cursor_print_args(cursor) \
  (long long int) (cursor).get_blockid (), VPID_AS_ARGS (&(cursor).get_page_vpid ()), (int) (cursor).get_index ()

class vacuum_shutdown_sequence
{
  public:
    vacuum_shutdown_sequence ();

    void request_shutdown ();
    bool is_shutdown_requested ();
    bool check_shutdown_request ();

  private:
    enum state
    {
      NO_SHUTDOWN,
#if defined (SERVER_MODE)
      SHUTDOWN_REQUESTED,
#endif // SERVER_MODE
      SHUTDOWN_REGISTERED
    };
    state m_state;
#if defined (SERVER_MODE)
    std::mutex m_state_mutex;
    std::condition_variable m_condvar;
#endif // SERVER_MODE
};

/* Vacuum data.
 *
 * Stores data required for vacuum. It is also stored on disk in the first
 * database volume.
 */
typedef struct vacuum_data VACUUM_DATA;
struct vacuum_data
{
  public:
    VFID vacuum_data_file;	/* Vacuum data file VFID. */
    LOG_PAGEID keep_from_log_pageid;	/* Smallest LOG_PAGEID that vacuum may still need for its jobs. */

    MVCCID oldest_unvacuumed_mvccid;	/* Global oldest MVCCID not vacuumed (yet). */

    VACUUM_DATA_PAGE *first_page;	/* Cached first vacuum data page. Usually used to generate new jobs. */
    VACUUM_DATA_PAGE *last_page;	/* Cached last vacuum data page. Usually used to receive new data. */

    int page_data_max_count;	/* Maximum data entries fitting one vacuum data page. */

    int log_block_npages;		/* The number of pages in a log block. */

    bool is_loaded;		/* True if vacuum data is loaded. */
    vacuum_shutdown_sequence shutdown_sequence;
    bool is_archive_removal_safe;	/* Set to true after keep_from_log_pageid is updated. */

    LOG_LSA recovery_lsa;		/* This is the LSA where recovery starts, or the last vacuum complete record that
				   * recovery redid. It will be used to go backward in the log if data on log blocks
				   * must be recovered.
				   */
    bool is_restoredb_session;

  #if defined (SA_MODE)
    bool is_vacuum_complete;
  #endif				/* SA_MODE */

    vacuum_data ()
      : vacuum_data_file (VFID_INITIALIZER)
      , keep_from_log_pageid (NULL_PAGEID)
      , oldest_unvacuumed_mvccid (MVCCID_NULL)
      , first_page (NULL)
      , last_page (NULL)
      , page_data_max_count (0)
      , log_block_npages (0)
      , is_loaded (false)
      , shutdown_sequence ()
      , is_archive_removal_safe (false)
      , recovery_lsa (LSA_INITIALIZER)
      , is_restoredb_session (false)
  #if defined (SA_MODE)
      , is_vacuum_complete (false)
  #endif // SA_MODE
      , m_last_blockid (VACUUM_NULL_LOG_BLOCKID)
    {
    }

    bool is_empty () const;	// returns true if vacuum data has no blocks
    bool has_one_page () const;	// returns true if vacuum data has one page only

    VACUUM_LOG_BLOCKID get_last_blockid () const;	// get last blockid of vacuum data
    VACUUM_LOG_BLOCKID get_first_blockid () const;	// get first blockid of vacuum data; if vacuum data is empty

    // same as last blockid
    void set_last_blockid (VACUUM_LOG_BLOCKID blockid);	// set new value for last blockid of vacuum data

    int update (vacuum_retry_schedule *retries = NULL);
    void set_oldest_unvacuumed_on_boot ();

  private:
    const VACUUM_DATA_ENTRY &get_first_entry () const;
    void upgrade_oldest_unvacuumed (MVCCID mvccid);

    VACUUM_LOG_BLOCKID m_last_blockid;	/* Block id for last vacuum data entry... This entry is actually the id of last
					  * added block which may not even be in vacuum data (being already vacuumed).
					  */
};
static VACUUM_DATA vacuum_Data;
// *INDENT-ON*

/* Set page dirty [and free it]. First and last vacuum data page are not freed. */
static inline void
vacuum_set_dirty_data_page (cubthread::entry * thread_p, vacuum_data_page * data_page, bool free)
{
  if ((data_page) != vacuum_Data.first_page && (data_page) != vacuum_Data.last_page)
    {
      pgbuf_set_dirty (thread_p, (PAGE_PTR) (data_page), free);
    }
  else
    {
      /* Do not unfix first or last page. */
      pgbuf_set_dirty (thread_p, (PAGE_PTR) (data_page), DONT_FREE);
    }
  if ((free) == FREE)
    {
      (data_page) = NULL;
    }
}

/* vacuum data load */
typedef struct vacuum_data_load VACUUM_DATA_LOAD;
struct vacuum_data_load
{
  VPID vpid_first;
  VPID vpid_last;
};
VACUUM_DATA_LOAD vacuum_Data_load = { VPID_INITIALIZER, VPID_INITIALIZER };

/* Vacuum worker structure used by vacuum master thread. */
/* This VACUUM_WORKER structure was designed for the needs of the vacuum workers. However, since the design of
 * vacuum data was changed, and since vacuum master may have to allocate or deallocate disk pages, it needed to make
 * use of system operations and transaction descriptor in similar ways with the workers.
 * To extend that functionality in an easy way and to benefit from the postpone cache optimization, master was also
 * assigned this VACUUM_WORKER.
 */
VACUUM_WORKER vacuum_Master;

/*
 * Vacuum worker/job related structures.
 */
/* A buffer used for communication between logger transactions and
 * auto-vacuum master. It is advisable to avoid synchronizing running
 * transactions with vacuum threads and for this reason the block data is not
 * added directly to vacuum data. The lock-free ring of the buffer holds
 * VACUUM_BLOCK_DATA_BUFFER_CAPACITY blocks; more blocks wait in its overflow
 * list, which takes a mutex.
 */
#define VACUUM_BLOCK_DATA_BUFFER_CAPACITY 1024
/* *INDENT-OFF* */
#if defined (CUBRID_UNIT_TEST_ENABLED)
static std::atomic<bool> vacuum_Test_fail_overflow_allocation { false };
static std::atomic<bool> vacuum_Test_hold_master { false };
static std::size_t vacuum_Test_block_data_buffer_capacity = VACUUM_BLOCK_DATA_BUFFER_CAPACITY;

/* allocator of the overflow list that can fail on request */
template <typename T>
struct vacuum_test_overflow_allocator
{
  using value_type = T;

  vacuum_test_overflow_allocator () = default;
  template <typename U>
  vacuum_test_overflow_allocator (const vacuum_test_overflow_allocator<U> &)
  {
  }

  T *allocate (std::size_t n)
  {
    if (vacuum_Test_fail_overflow_allocation)
      {
	throw std::bad_alloc ();
      }
#if defined (SERVER_MODE)
    return cubmem::heap_allocator<T> (shmem_heap_id_unlimited (SHMEM_ID_VACUUM)).allocate (n);
#else
    return std::allocator<T> ().allocate (n);
#endif
  }

  void deallocate (T *ptr, std::size_t n)
  {
#if defined (SERVER_MODE)
    cubmem::heap_allocator<T> (shmem_heap_id_unlimited (SHMEM_ID_VACUUM)).deallocate (ptr, n);
#else
    std::allocator<T> ().deallocate (ptr, n);
#endif
  }

  template <typename U>
  bool operator== (const vacuum_test_overflow_allocator<U> &) const
  {
    return true;
  }

  template <typename U>
  bool operator!= (const vacuum_test_overflow_allocator<U> &) const
  {
    return false;
  }
};

using vacuum_block_data_buffer = vacuum_block_data_queue<vacuum_data_entry,
      vacuum_test_overflow_allocator<vacuum_data_entry>>;
#elif defined (SERVER_MODE)
using vacuum_block_data_buffer = vacuum_block_data_queue<vacuum_data_entry,
      cubmem::heap_allocator<vacuum_data_entry>>;
#else /* !CUBRID_UNIT_TEST_ENABLED && !SERVER_MODE */
using vacuum_block_data_buffer = vacuum_block_data_queue<vacuum_data_entry>;
#endif /* !CUBRID_UNIT_TEST_ENABLED */

vacuum_block_data_buffer *vacuum_Block_data_buffer = NULL;

/* The first block that vacuum_Block_data_buffer refused, or VACUUM_NULL_LOG_BLOCKID. From then on no block is handed
 * over until the server restarts, and the log header keeps does_block_need_vacuum. That keeps last_blockid of vacuum
 * data before the refused block, so vacuum_recover_lost_block_data finds it and all later blocks at the next boot.
 * That boot needs the TDE key. Without it the function does not read the log, and the refused blocks are lost. */
static std::atomic<VACUUM_LOG_BLOCKID> vacuum_Handoff_stopped_blockid { VACUUM_NULL_LOG_BLOCKID };

/* How often the vacuum master repeats that the handoff is stopped. */
static int vacuum_Handoff_stopped_alert_interval_msec = 10 * 60 * 1000;
/* *INDENT-ON* */

/* A lock free queue of vacuum jobs. Master will add jobs based on vacuum data
 * and workers will execute the jobs one by one.
 */
/* *INDENT-OFF* */
lockfree::circular_queue<VACUUM_LOG_BLOCKID> *vacuum_Finished_job_queue = NULL;
static vacuum_oos_retry_filter vacuum_Oos_retry_filter;
static_assert (std::is_same<VACUUM_LOG_BLOCKID, vacuum_oos_retry_filter::blockid_type>::value, "blockid type");
/* *INDENT-ON* */

/* number or log pages on each block of buffer log prefetch */
#define VACUUM_PREFETCH_LOG_BLOCK_BUFFER_PAGES ((size_t) (1 + vacuum_Data.log_block_npages))

#if defined(SERVER_MODE)
#define VACUUM_MAX_TASKS_IN_WORKER_POOL ((size_t) (3 * prm_get_integer_value (PRM_ID_VACUUM_WORKER_COUNT)))
#endif /* SERVER_MODE */

#define VACUUM_FINISHED_JOB_QUEUE_CAPACITY  2048

#define VACUUM_LOG_BLOCK_BUFFER_INVALID (-1)

/* Convert vacuum worker TRANID to an index in vacuum worker's array */
#define VACUUM_WORKER_INDEX_TO_TRANID(index) \
  (-index + LOG_LAST_VACUUM_WORKER_TRANID)

/* Convert index in vacuum worker's array to TRANID */
#define VACUUM_WORKER_TRANID_TO_INDEX(trid) \
  (-trid + LOG_LAST_VACUUM_WORKER_TRANID)

/* Static array of vacuum workers */
VACUUM_WORKER vacuum_Workers[VACUUM_MAX_WORKER_COUNT];

/* VACUUM_HEAP_HELPER -
 * Structure used by vacuum heap functions.
 */
typedef struct vacuum_heap_helper VACUUM_HEAP_HELPER;
struct vacuum_heap_helper
{
  PAGE_PTR home_page;		/* Home page for objects being vacuumed. */
  VPID home_vpid;		/* VPID of home page. */
  PAGE_PTR forward_page;	/* Used to keep forward page of REC_RELOCATION or first overflow page of REC_BIGONE. */
  OID forward_oid;		/* Link to forward page. */
  PGSLOTID crt_slotid;		/* Slot ID of current record being vacuumed. */
  INT16 record_type;		/* Current record type. */
  RECDES record;		/* Current record data. */

  /* buffer of current record (used by HOME and NEW_HOME) */
  char rec_buf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];

  MVCC_REC_HEADER mvcc_header;	/* MVCC header. */

  HFID hfid;			/* Heap file identifier. */
  VFID overflow_vfid;		/* Overflow file identifier. */
  VFID oos_vfid;		/* OOS file identifier (if any). */
  VFID internal_lob_vfid;	/* Internal LOB file identifier (if any); resolved together with oos_vfid. */
  bool oos_files_resolved;	/* True once oos_vfid or internal_lob_vfid was found. */
  bool oos_files_from_caller;	/* The ids came from a caller holding heap pages: never wait for the header. */
  bool reusable;		/* True if heap file has reusable slots. */

  MVCC_SATISFIES_VACUUM_RESULT can_vacuum;	/* Result of vacuum check. */

  /* Collect data on vacuum. */
  PGSLOTID slots[MAX_SLOTS_IN_PAGE];	/* Slot ID's. */
  MVCC_SATISFIES_VACUUM_RESULT results[MAX_SLOTS_IN_PAGE];	/* Vacuum check results. */

  HEAP_FWD_RECORD_AREA forward_area;	/* REC_BIGONE, REC_RELOCATION forwarding record (buffer for forward_recdes) */
  RECDES forward_recdes;	/* Record descriptor to read forward links. */

  int n_bulk_vacuumed;		/* Number of vacuumed objects to be logged in bulk mode. */
  int n_vacuumed;		/* Number of vacuumed objects. A removal that releases the home page starts it again. */

  /* Performance tracking. */
  PERF_UTIME_TRACKER time_track;
};

#define VACUUM_PERF_HEAP_START(thread_p, helper) \
  PERF_UTIME_TRACKER_START (thread_p, &(helper)->time_track);
#define VACUUM_PERF_HEAP_TRACK_PREPARE(thread_p, helper) \
  PERF_UTIME_TRACKER_TIME_AND_RESTART (thread_p, &(helper)->time_track, \
				       PSTAT_HEAP_VACUUM_PREPARE)
#define VACUUM_PERF_HEAP_TRACK_EXECUTE(thread_p, helper) \
  PERF_UTIME_TRACKER_TIME_AND_RESTART (thread_p, &(helper)->time_track, \
				       PSTAT_HEAP_VACUUM_EXECUTE)
#define VACUUM_PERF_HEAP_TRACK_LOGGING(thread_p, helper) \
  PERF_UTIME_TRACKER_TIME_AND_RESTART (thread_p, &(helper)->time_track, \
				       PSTAT_HEAP_VACUUM_LOG)

/* Flags used to mark rcv->offset with hints about recovery process. */
/* Flags for reusable heap files. */
#define VACUUM_LOG_VACUUM_HEAP_REUSABLE	      0x8000
/* Flag if page is entirely vacuumed. */
#define VACUUM_LOG_VACUUM_HEAP_ALL_VACUUMED   0x4000
/* Mask. */
#define VACUUM_LOG_VACUUM_HEAP_MASK	      0xC000

/* The buffer size of collected heap objects during a vacuum job. */
#define VACUUM_DEFAULT_HEAP_OBJECT_BUFFER_SIZE  4000

/*
 * Dropped files section.
 */

static bool vacuum_Dropped_files_loaded = false;

/* Identifier for the file where dropped file list is kept */
static VFID vacuum_Dropped_files_vfid;

/* Identifier for first page in dropped files */
static VPID vacuum_Dropped_files_vpid;

/* Total count of dropped files */
static INT32 vacuum_Dropped_files_count = 0;

/* Dropped file entry */
typedef struct vacuum_dropped_file VACUUM_DROPPED_FILE;
struct vacuum_dropped_file
{
  VFID vfid;
  MVCCID mvccid;
};

/* Files dropped while vacuum was disabled, found in the log by vacuum_recover_lost_block_data (). They are added to
 * the dropped files list (vacuum_add_recovered_dropped_files) before the recovered blocks are produced. */
// *INDENT-OFF*
static cubmem::vector<VACUUM_DROPPED_FILE> vacuum_Recovered_dropped_files (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));
// *INDENT-ON*

/* A page of dropped files entries */
typedef struct vacuum_dropped_files_page VACUUM_DROPPED_FILES_PAGE;
struct vacuum_dropped_files_page
{
  VPID next_page;		/* VPID of next dropped files page. */
  INT16 n_dropped_files;	/* Number of entries on page */

  /* Leave the dropped files at the end of the structure */
  VACUUM_DROPPED_FILE dropped_files[1];	/* Dropped files. */
};

/* Size of dropped file page header */
#define VACUUM_DROPPED_FILES_PAGE_HEADER_SIZE \
  (offsetof (VACUUM_DROPPED_FILES_PAGE, dropped_files))

/* Capacity of dropped file page */
#define VACUUM_DROPPED_FILES_PAGE_CAPACITY \
  ((INT16) ((DB_PAGESIZE - VACUUM_DROPPED_FILES_PAGE_HEADER_SIZE) \
	    / sizeof (VACUUM_DROPPED_FILE)))
/* Capacity of dropped file page when page size is max */
#define VACUUM_DROPPED_FILES_MAX_PAGE_CAPACITY \
  ((INT16) ((IO_MAX_PAGE_SIZE - VACUUM_DROPPED_FILES_PAGE_HEADER_SIZE) \
	    / sizeof (VACUUM_DROPPED_FILE)))

#define VACUUM_DROPPED_FILE_FLAG_DUPLICATE 0x8000

/* Overwritten versions of pgbuf_fix, pgbuf_unfix and pgbuf_set_dirty,
 * adapted for the needs of vacuum and its dropped files pages.
 */
#define vacuum_fix_dropped_entries_page(thread_p, vpidp, latch) \
  ((VACUUM_DROPPED_FILES_PAGE *) pgbuf_fix (thread_p, vpidp, OLD_PAGE, \
                                            latch, \
                                            PGBUF_UNCONDITIONAL_LATCH))
#define vacuum_unfix_dropped_entries_page(thread_p, dropped_page) \
  do \
    { \
      pgbuf_unfix (thread_p, (PAGE_PTR) (dropped_page)); \
      (dropped_page) = NULL; \
    } while (0)
#define vacuum_set_dirty_dropped_entries_page(thread_p, dropped_page, free) \
  do \
    { \
      pgbuf_set_dirty (thread_p, (PAGE_PTR) (dropped_page), free); \
      if ((free) == FREE) \
	{ \
	  (dropped_page) = NULL; \
	} \
    } while (0)

#if !defined (NDEBUG)
/* Track pages allocated for dropped files. Used for debugging only, for
 * easy observation of the lists of dropped files at any time.
 */
typedef struct vacuum_track_dropped_files VACUUM_TRACK_DROPPED_FILES;
struct vacuum_track_dropped_files
{
  VACUUM_TRACK_DROPPED_FILES *next_tracked_page;
  VACUUM_DROPPED_FILES_PAGE dropped_data_page;
};
VACUUM_TRACK_DROPPED_FILES *vacuum_Track_dropped_files;
#define VACUUM_TRACK_DROPPED_FILES_SIZE \
  (DB_PAGESIZE + sizeof (VACUUM_TRACK_DROPPED_FILES *))
#endif /* !NDEBUG */

INT32 vacuum_Dropped_files_version = 0;
pthread_mutex_t vacuum_Dropped_files_mutex;
VFID vacuum_Last_dropped_vfid;

typedef struct vacuum_dropped_files_rcv_data VACUUM_DROPPED_FILES_RCV_DATA;
struct vacuum_dropped_files_rcv_data
{
  VFID vfid;
  OID class_oid;
};

bool vacuum_Is_booted = false;
#if defined (SERVER_MODE)
class ovfp_threshold_mgr g_ovfp_threshold_mgr;
#endif

/* Logging */
#define VACUUM_LOG_DATA_ENTRY_MSG(name) \
  "name = {blockid = %lld, flags = %lld, start_lsa = %lld|%d, oldest_visible_mvccid=%llu, newest_mvccid=%llu }"
#define VACUUM_LOG_DATA_ENTRY_AS_ARGS(data) \
  (long long) VACUUM_BLOCKID_WITHOUT_FLAGS ((data)->blockid), (long long) VACUUM_BLOCKID_GET_FLAGS ((data)->blockid), \
  LSA_AS_ARGS (&(data)->start_lsa), (unsigned long long) (data)->oldest_visible_mvccid, \
  (unsigned long long) (data)->newest_mvccid

/* Vacuum static functions. */
static void vacuum_update_keep_from_log_pageid (THREAD_ENTRY * thread_p);
static int vacuum_compare_blockids (const void *ptr1, const void *ptr2);
static int vacuum_data_mark_finished (THREAD_ENTRY * thread_p, vacuum_retry_schedule * retries);
static void vacuum_retry_note_interrupted (vacuum_retry_schedule * retries, VACUUM_LOG_BLOCKID blockid);
static void vacuum_retry_note_vacuumed (vacuum_retry_schedule * retries, VACUUM_LOG_BLOCKID blockid);
static void vacuum_data_empty_page (THREAD_ENTRY * thread_p, VACUUM_DATA_PAGE * prev_data_page,
				    VACUUM_DATA_PAGE ** data_page);
static void vacuum_data_initialize_new_page (THREAD_ENTRY * thread_p, VACUUM_DATA_PAGE * data_page);
static MVCCID vacuum_last_saved_entry_oldest_mvccid (THREAD_ENTRY * thread_p);
static void vacuum_init_data_page_with_last_blockid (THREAD_ENTRY * thread_p, VACUUM_DATA_PAGE * data_page,
						     VACUUM_LOG_BLOCKID blockid);
static int vacuum_recover_lost_block_data (THREAD_ENTRY * thread_p);
static int vacuum_collect_dropped_files_in_log (THREAD_ENTRY * thread_p, VACUUM_LOG_BLOCKID first_blockid);
static int vacuum_add_recovered_dropped_files (THREAD_ENTRY * thread_p);

static int vacuum_process_log_block (THREAD_ENTRY * thread_p, VACUUM_DATA_ENTRY * block_data,
				     bool sa_mode_partial_block);
static int vacuum_process_log_record (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker, LOG_LSA * log_lsa_p,
				      LOG_PAGE * log_page_p, LOG_DATA * log_record_data, MVCCID * mvccid,
				      char **undo_data_ptr, int *undo_data_size, LOG_VACUUM_INFO * vacuum_info,
				      bool * is_file_dropped, bool stop_after_vacuum_info,
				      const VACUUM_OOS_DEFERRED_HEAPS * retry_heaps, bool * is_skipped);
static void vacuum_read_log_aligned (THREAD_ENTRY * thread_entry, LOG_LSA * log_lsa, LOG_PAGE * log_page);
static void vacuum_read_log_add_aligned (THREAD_ENTRY * thread_entry, size_t size, LOG_LSA * log_lsa,
					 LOG_PAGE * log_page);
static void vacuum_read_advance_when_doesnt_fit (THREAD_ENTRY * thread_entry, size_t size, LOG_LSA * log_lsa,
						 LOG_PAGE * log_page);
static void vacuum_copy_data_from_log (THREAD_ENTRY * thread_p, char *area, int length, LOG_LSA * log_lsa,
				       LOG_PAGE * log_page);
static void vacuum_finished_block_vacuum (THREAD_ENTRY * thread_p, VACUUM_DATA_ENTRY * block_data,
					  bool is_vacuum_complete);
static bool vacuum_is_work_in_progress (THREAD_ENTRY * thread_p);
static int vacuum_worker_allocate_resources (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker);
static void vacuum_finalize_worker (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker_info);
static bool vacuum_worker_has_grown (const VACUUM_WORKER * worker);

static int vacuum_compare_heap_object (const void *a, const void *b);
static int vacuum_collect_heap_objects (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker, OID * oid, VFID * vfid);
static void vacuum_cleanup_collected_by_vfid (VACUUM_WORKER * worker, VFID * vfid);
static void vacuum_heap_hold_error (int error_code, int *held_error);
static bool vacuum_heap_skip_failed_page (THREAD_ENTRY * thread_p, int error_code, int *held_error);
static int vacuum_heap_pop_held_error (int error_code, int held_error);
static int vacuum_heap (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker, MVCCID threshold_mvccid, bool was_interrupted,
			VACUUM_OOS_DEFERRED_HEAPS * deferred_heaps, bool * can_narrow);
static const VACUUM_OOS_DEFERRED_HEAPS *vacuum_oos_retry_filter_prepare_block (VACUUM_LOG_BLOCKID blockid,
									       bool was_interrupted,
									       bool sa_mode_partial_block,
									       VACUUM_OOS_DEFERRED_HEAPS * retry_heaps);
static void vacuum_oos_retry_filter_finish_block (VACUUM_LOG_BLOCKID blockid, bool sa_mode_partial_block,
						  bool vacuum_complete, bool was_interrupted, bool log_loop_complete,
						  bool can_narrow, int error_code,
						  VACUUM_OOS_DEFERRED_HEAPS * run_deferred_heaps);
static void vacuum_oos_note_deferred_heap (VACUUM_OOS_DEFERRED_HEAPS * deferred_heaps, const VFID * vfid,
					   bool * can_narrow);
static bool vacuum_process_log_record_should_skip (const VACUUM_OOS_DEFERRED_HEAPS * retry_heaps,
						   const LOG_DATA * log_record_data,
						   const LOG_VACUUM_INFO * vacuum_info, bool * is_skipped);
static int vacuum_heap_prepare_record (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper, MVCCID threshold_mvccid);
static int vacuum_heap_prepare_oos_vfid (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper, bool * pages_released);
static int vacuum_heap_record_insid_and_prev_version (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper);
static int vacuum_heap_record (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper);
static void vacuum_heap_release_record_pages (THREAD_ENTRY * thread_p, void *helper_arg);
static int vacuum_heap_commit_oos_sysop (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper);
static int vacuum_heap_get_hfid_and_file_type (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper, const VFID * vfid);
static void vacuum_heap_page_log_and_reset (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper,
					    bool update_best_space_stat, bool unlatch_page);
static void vacuum_log_vacuum_heap_page (THREAD_ENTRY * thread_p, PAGE_PTR page_p, int n_slots, PGSLOTID * slots,
					 MVCC_SATISFIES_VACUUM_RESULT * results, bool reusable, bool all_vacuumed);
static void vacuum_log_remove_ovf_insid (THREAD_ENTRY * thread_p, PAGE_PTR ovfpage);
static void vacuum_log_redoundo_vacuum_record (THREAD_ENTRY * thread_p, PAGE_PTR page_p, PGSLOTID slotid,
					       RECDES * undo_recdes, bool reusable);
static int vacuum_log_prefetch_vacuum_block (THREAD_ENTRY * thread_p, VACUUM_DATA_ENTRY * entry);
static int vacuum_fetch_log_page (THREAD_ENTRY * thread_p, LOG_PAGEID log_pageid, LOG_PAGE * log_page);

static int vacuum_compare_dropped_files (const void *a, const void *b);
#if defined (SERVER_MODE)
static int vacuum_compare_dropped_files_version (INT32 version_a, INT32 version_b);
#endif // SERVER_MODE
static int vacuum_add_dropped_file (THREAD_ENTRY * thread_p, VFID * vfid, MVCCID mvccid);
static int vacuum_cleanup_dropped_files (THREAD_ENTRY * thread_p);
static int vacuum_empty_dropped_files (THREAD_ENTRY * thread_p, const VFID * dropped_files_vfid, int *n_removed);
static int vacuum_find_dropped_file (THREAD_ENTRY * thread_p, bool * is_file_dropped, VFID * vfid, MVCCID mvccid);
static void vacuum_log_cleanup_dropped_files (THREAD_ENTRY * thread_p, PAGE_PTR page_p, INT16 * indexes,
					      INT16 n_indexes);
static void vacuum_dropped_files_set_next_page (THREAD_ENTRY * thread_p, VACUUM_DROPPED_FILES_PAGE * page_p,
						VPID * next_page);
static int vacuum_get_first_page_dropped_files (THREAD_ENTRY * thread_p, VPID * first_page_vpid);
static void vacuum_notify_all_workers_dropped_file (const VFID & vfid_dropped, MVCCID mvccid);

static bool is_not_vacuumed_and_lost (THREAD_ENTRY * thread_p, MVCC_REC_HEADER * rec_header);
static void print_not_vacuumed_to_log (OID * oid, OID * class_oid, MVCC_REC_HEADER * rec_header, int btree_node_type);

static bool vacuum_is_empty (void);
static void vacuum_convert_thread_to_master (THREAD_ENTRY * thread_p, thread_type & save_type);
static void vacuum_convert_thread_to_worker (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker, thread_type & save_type);
static void vacuum_restore_thread (THREAD_ENTRY * thread_p, thread_type save_type);

static void vacuum_data_load_first_and_last_page (THREAD_ENTRY * thread_p);
static void vacuum_data_unload_first_and_last_page (THREAD_ENTRY * thread_p);

static void vacuum_data_empty_update_last_blockid (THREAD_ENTRY * thread_p);
static void vacuum_report_block_handoff_stopped (int severity);

#if defined (SA_MODE)
static int vacuum_sa_run_job (THREAD_ENTRY * thread_p, const VACUUM_DATA_ENTRY & data_entry, bool is_partial,
			      PERF_UTIME_TRACKER & perf_tracker);
#endif // SA_MODE

#if !defined (NDEBUG)
/* Debug function to verify vacuum data. */
static void vacuum_verify_vacuum_data_debug (THREAD_ENTRY * thread_p);
static void vacuum_verify_vacuum_data_page_fix_count (THREAD_ENTRY * thread_p);
#define VACUUM_VERIFY_VACUUM_DATA(thread_p) vacuum_verify_vacuum_data_debug (thread_p)
#else /* NDEBUG */
#define VACUUM_VERIFY_VACUUM_DATA(thread_p)
#endif /* NDEBUG */
static void vacuum_check_shutdown_interruption (const THREAD_ENTRY * thread_p, int error_code);
static bool vacuum_is_oos_deferral (int error_code);

/* *INDENT-OFF* */
void
vacuum_init_thread_context (cubthread::entry &context, thread_type type, VACUUM_WORKER *worker)
{
  assert (worker != NULL);

  context.type = type;
  __atomic_store_n (&context.vacuum_worker, worker, __ATOMIC_RELEASE);
  context.check_interrupt = false;
}

// class vacuum_master_entry_manager
//
//  description:
//    extend entry_manager to override context construction and retirement
//
class vacuum_master_entry_manager : public cubthread::daemon_entry_manager
{
  private:
    void on_daemon_create (cubthread::entry &context) final
    {
      // set vacuum master in execute state
      assert (vacuum_Master.state == VACUUM_WORKER_STATE_EXECUTE);
      vacuum_Master.state = VACUUM_WORKER_STATE_EXECUTE;

      vacuum_init_thread_context (context, TT_VACUUM_MASTER, &vacuum_Master);
      assert (context.get_system_tdes () == NULL);
      context.claim_system_worker ();
    }

    void on_daemon_retire (cubthread::entry &context) final
    {
      vacuum_finalize (&context);    // todo: is this the rightful place?

      context.retire_system_worker ();

      if (context.vacuum_worker != NULL)
	{
	  assert (context.vacuum_worker == &vacuum_Master);
	  __atomic_store_n (&context.vacuum_worker, (VACUUM_WORKER *) NULL, __ATOMIC_RELEASE);
	}
      else
	{
	  assert (false);
	}
    }
};

class vacuum_master_task : public cubthread::entry_task
{
  public:
    vacuum_master_task ();
    ~vacuum_master_task () = default;

    void execute (cubthread::entry &thread_ref) final;

  private:
    bool check_shutdown () const;
    bool is_task_queue_full () const;
    bool should_interrupt_iteration () const;         // conditions to interrupt an iteration and go to sleep
    bool is_cursor_entry_ready_to_vacuum () const;    // check if conditions to vacuum cursor entry are met
    bool is_cursor_entry_available () const;          // check if cursor entry is available and can generate a new job
    void start_job_on_cursor_entry ();		      // start job on cursor entry
    bool should_force_data_update () const;           // conditions to force a vacuum data update

    void report_block_handoff ();                     // notify when blocks overflow or are no longer handed over

    void increase_outstanding_job ();
    void decrease_outstanding_job (int count);

    vacuum_job_cursor m_cursor;                       // cursor that iterates through vacuum data entries
    MVCCID m_oldest_visible_mvccid;                   // saved oldest visible mvccid (recomputed on each iteration)
    std::size_t m_outstanding_job_count;	      // in-progress job count
    std::uint64_t m_reported_overflow_start_count;    // overflows of the block data buffer already notified
    std::chrono::steady_clock::time_point m_next_handoff_stopped_alert;
};

// class vacuum_worker_entry_manager
//
//  description:
//    extern entry manager to override construction/retirement of vacuum worker context
//
class vacuum_worker_entry_manager : public cubthread::entry_manager
{
  public:
    vacuum_worker_entry_manager () : cubthread::entry_manager ()
    {
      m_pool = shmem_new_unlimited (SHMEM_ID_VACUUM, resource_shared_pool<VACUUM_WORKER>,
			     shmem_heap_id_unlimited (SHMEM_ID_VACUUM), vacuum_Workers, VACUUM_MAX_WORKER_COUNT);
      if (m_pool == nullptr)
	{
	  throw std::bad_alloc ();
	}
    }

    ~vacuum_worker_entry_manager ()
    {
      shmem_delete (SHMEM_ID_VACUUM, m_pool);
    }

    VACUUM_WORKER *claim_worker ()
    {
      return m_pool->claim ();
    }
    void retire_worker (VACUUM_WORKER & worker)
    {
      return m_pool->retire (worker);
    }

  private:

    void on_create (cubthread::entry & context) final
    {
      context.tran_index = 0;

      /* what needs memory is taken by the first job, which can end without it */
      vacuum_init_thread_context (context, TT_VACUUM_WORKER, m_pool->claim ());
      workmem_heap_take_over (context.vacuum_worker->scratch_heap_id);

      // get private LRU index
      context.private_lru_index = context.vacuum_worker->private_lru_index;
    }

    void on_retire (cubthread::entry & context) final
    {
      context.retire_system_worker ();

      if (context.vacuum_worker != NULL)
	{
	  /* The buffers stay for the next thread of this worker, as workers come and go with the load. What grew does not. */
	  if (vacuum_worker_has_grown (context.vacuum_worker) || workmem_is_under_pressure ())
	    {
	      vacuum_finalize_worker (&context, context.vacuum_worker);
	    }
	  context.vacuum_worker->state = VACUUM_WORKER_STATE::VACUUM_WORKER_STATE_INACTIVE;
	  m_pool->retire (*context.vacuum_worker);
	  __atomic_store_n (&context.vacuum_worker, (VACUUM_WORKER *) NULL, __ATOMIC_RELEASE);
	}
      else
	{
	  assert (false);
	}

      // reset private LRU index
      context.private_lru_index = -1;
    }

    void on_recycle (cubthread::entry & context) final
    {
      // reset tran_index (it is recycled as NULL_TRAN_INDEX)
      context.tran_index = LOG_SYSTEM_TRAN_INDEX;
    }

    // members
    resource_shared_pool<VACUUM_WORKER>* m_pool;
};

// class vacuum_worker_task
//
//  description:
//    vacuum worker task
//
class vacuum_worker_task : public cubthread::entry_task
{
  public:
    vacuum_worker_task (const VACUUM_DATA_ENTRY & entry_ref)
      : m_data (entry_ref)
    {
    }

    void execute (cubthread::entry & thread_ref) final
    {
      // safe-guard - check interrupt is always false
      assert (!thread_ref.check_interrupt);
      try
	{
	  vacuum_process_log_block (&thread_ref, &m_data, false);
	}
      catch (const std::bad_alloc &)
	{
#if defined (SERVER_MODE)
	  cubthread::on_bad_alloc_in_worker (&thread_ref, "vacuum worker");
#endif /* SERVER_MODE */
	  thread_ref.vacuum_worker->state = VACUUM_WORKER_STATE::VACUUM_WORKER_STATE_INACTIVE;
	  // the master waits for the end of this job, and has the block done again
	  vacuum_finished_block_vacuum (&thread_ref, &m_data, false);
	  // a deferred OOS chain may have pushed an error
	  er_stack_clearall ();
	}
    }

  private:
    vacuum_worker_task ();

    VACUUM_DATA_ENTRY m_data;
};

// vacuum master globals
static cubthread::daemon *vacuum_Master_daemon = NULL;                       // daemon thread
static vacuum_master_entry_manager *vacuum_Master_entry_manager = NULL;  // entry manager

// vacuum worker globals
static worker_pool_type<cubthread::stats_t::on> *vacuum_Worker_threads = NULL;   // thread pool
static vacuum_worker_entry_manager *vacuum_Worker_entry_manager = NULL;	  // entry manager

/* *INDENT-ON* */

#if defined (SA_MODE)
static int
vacuum_sa_run_job (THREAD_ENTRY * thread_p, const VACUUM_DATA_ENTRY & data_entry, bool is_partial,
		   PERF_UTIME_TRACKER & perf_tracker)
{
  PERF_UTIME_TRACKER_TIME (thread_p, &perf_tracker, PSTAT_VAC_MASTER);

  VACUUM_WORKER *worker_p = vacuum_Worker_entry_manager->claim_worker ();
  thread_type save_type = thread_type::TT_NONE;
  vacuum_convert_thread_to_worker (thread_p, worker_p, save_type);
  assert (save_type == thread_type::TT_VACUUM_MASTER);

  VACUUM_DATA_ENTRY copy_data_entry = data_entry;
  int error_code = vacuum_process_log_block (thread_p, &copy_data_entry, is_partial);

  vacuum_convert_thread_to_master (thread_p, save_type);
  assert (save_type == thread_type::TT_VACUUM_WORKER);
  vacuum_Worker_entry_manager->retire_worker (*worker_p);

  PERF_UTIME_TRACKER_START (thread_p, &perf_tracker);
  return error_code;
}
#endif // SA_MODE

/*
 * xvacuum () - Vacuumes database
 *
 * return	    : Error code.
 * thread_p(in)	    :
 *
 * NOTE: CS mode temporary disabled.
 */
int
xvacuum (THREAD_ENTRY * thread_p)
{
#if defined(SERVER_MODE)
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VACUUM_CS_NOT_AVAILABLE, 0);
  return ER_VACUUM_CS_NOT_AVAILABLE;
#else	/* !SERVER_MODE */		   /* SA_MODE */
  thread_type save_type = thread_type::TT_NONE;

  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM) || vacuum_Data.is_vacuum_complete)
    {
      return NO_ERROR;
    }

  /* Only the checks between log blocks and between log records may take an interrupt. A page fix that takes it fails
   * vacuum in the middle of its work. */
  bool save_check_interrupt = logtb_set_check_interrupt (thread_p, false);

  /* Assign worker and allocate required resources. */
  vacuum_convert_thread_to_master (thread_p, save_type);

  /* Process vacuum data and run vacuum. */
  vacuum_job_cursor cursor;
  PERF_UTIME_TRACKER perf_tracker;

  bool dummy_continue_check_interrupt;

  int error_code = NO_ERROR;

  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_STAND_ALONE_VACUUM_START, 0);
  er_log_debug (ARG_FILE_LINE, "Stand-alone vacuum start.\n");

  PERF_UTIME_TRACKER_START (thread_p, &perf_tracker);

  vacuum_data_load_first_and_last_page (thread_p);

  cursor.set_on_vacuum_data_start ();
  cursor.load ();
  vacuum_er_log (VACUUM_ER_LOG_MASTER, "Start searching jobs at " vacuum_job_cursor_print_format,
		 vacuum_job_cursor_print_args (cursor));

  // must start with empty vacuum_Block_data_buffer
  if (!vacuum_Block_data_buffer->is_empty ())
    {
      // start by updating vacuum data
      cursor.force_data_update ();
    }
  assert (vacuum_Block_data_buffer->is_empty ());

  // consume all vacuum data blocks
  while (cursor.is_valid ())
    {
      if (logtb_is_interrupted (thread_p, true, &dummy_continue_check_interrupt))
	{
	  /* The unfinished blocks are kept for a later vacuum; do not report this one as complete. */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	  error_code = ER_INTERRUPTED;
	  goto end;
	}

      if (cursor.get_current_entry ().is_available ())
	{
	  cursor.start_job_on_current_entry ();
	  // job will be executed immediately
	  error_code = vacuum_sa_run_job (thread_p, cursor.get_current_entry (), false, perf_tracker);
	  if (error_code != NO_ERROR)
	    {
	      goto end;
	    }
	}
      else
	{
	  // skip
	  assert (cursor.get_current_entry ().is_vacuumed ());
	  vacuum_er_log (VACUUM_ER_LOG_JOBS,
			 "Job for blockid = %lld %s. Skip.",
			 (long long int) cursor.get_current_entry ().get_blockid (),
			 cursor.get_current_entry ().is_vacuumed ()? "was executed" : "is in progress");
	}
      cursor.increment_blockid ();

      if (!vacuum_Block_data_buffer->is_empty ()	// there is a new block
	  || vacuum_Finished_job_queue->is_full ()	// finished queue is full and must be consumed
	  || !cursor.is_valid ()	// cursor is at the end; we might still get another block by vacuum data update
	)
	{
	  // force an update; cursor must not be loaded
	  cursor.force_data_update ();
	}
    }

  assert (!cursor.is_loaded ());
  assert (vacuum_Data.is_empty ());
  assert (vacuum_Block_data_buffer->is_empty ());

#if !defined (NDEBUG)
  vacuum_verify_vacuum_data_page_fix_count (thread_p);
#endif /* !NDEBUG */

  if (vacuum_is_block_handoff_stopped ())
    {
      /* The log header stands for more than one block. Leave them to the next boot. */
      error_code = ER_VACUUM_BLOCK_HANDOFF_STOPPED;
      vacuum_report_block_handoff_stopped (ER_ERROR_SEVERITY);
      goto end;
    }

  /* Complete vacuum for SA_MODE. This means also vacuuming based on last block being logged. */
  if (log_Gl.hdr.does_block_need_vacuum)
    {
      // *INDENT-OFF*
      vacuum_data_entry partial_entry { log_Gl.hdr };
      // *INDENT-ON*
      /* Do not publish this partial block while vacuum appends its own log records. */
      log_Gl.hdr.does_block_need_vacuum = false;

      // can't be interrupted
      error_code = vacuum_sa_run_job (thread_p, partial_entry, true, perf_tracker);
      if (error_code != NO_ERROR)
	{
	  /* The saved LSA and MVCC bounds are unchanged; a later run must finish this partial block. */
	  log_Gl.hdr.does_block_need_vacuum = true;
	  goto end;
	}
    }

  /* All vacuum complete. */
  vacuum_Data.oldest_unvacuumed_mvccid = log_Gl.hdr.mvcc_next_id;

  log_append_redo_data2 (thread_p, RVVAC_COMPLETE, NULL, (PAGE_PTR) vacuum_Data.first_page, 0,
			 sizeof (log_Gl.hdr.mvcc_next_id), &log_Gl.hdr.mvcc_next_id);
  vacuum_set_dirty_data_page (thread_p, vacuum_Data.first_page, DONT_FREE);
  logpb_force_flush_pages (thread_p);

  /* Cleanup dropped files. */
  vacuum_cleanup_dropped_files (thread_p);

  /* Reset log header information saved for vacuum. */
  logpb_vacuum_reset_log_header_cache (thread_p, &log_Gl.hdr);

  er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_STAND_ALONE_VACUUM_END, 0);
  er_log_debug (ARG_FILE_LINE, "Stand-alone vacuum end.\n");

  /* Vacuum structures no longer needed. */
  vacuum_finalize (thread_p);

  vacuum_Data.is_vacuum_complete = true;

end:
  if (!vacuum_Data.is_vacuum_complete)
    {
      /* Persist completed/interrupted jobs, but retain unfinished blocks and partial-block header information. */
      cursor.unload ();
      vacuum_Data.update ();
      vacuum_data_unload_first_and_last_page (thread_p);
    }

  PERF_UTIME_TRACKER_TIME (thread_p, &perf_tracker, PSTAT_VAC_MASTER);

  vacuum_restore_thread (thread_p, save_type);
  (void) logtb_set_check_interrupt (thread_p, save_check_interrupt);

  return error_code;
#endif /* SA_MODE */
}

/*
 * vacuum_is_block_handoff_stopped () - Has the block data buffer refused a log block for lack of memory?
 *
 * return : True if no log block reaches vacuum data until the next restart.
 */
bool
vacuum_is_block_handoff_stopped (void)
{
  return vacuum_Handoff_stopped_blockid != VACUUM_NULL_LOG_BLOCKID;
}

/*
 * vacuum_report_block_handoff_stopped () - Report that vacuum takes no new log blocks until a restart.
 *
 * return	 : Void.
 * severity (in) : ER_NOTIFICATION_SEVERITY, or ER_ERROR_SEVERITY if the caller fails for this reason.
 *
 * NOTE: Must not be called while holding log_Gl.prior_info.prior_lsa_mutex, since er_set may allocate memory. A message
 *	 of less than ER_EMERGENCY_BUF_SIZE bytes needs no allocation if the thread has no error set.
 */
static void
vacuum_report_block_handoff_stopped (int severity)
{
  er_set (severity, ARG_FILE_LINE, ER_VACUUM_BLOCK_HANDOFF_STOPPED, 1,
	  (long long int) vacuum_Handoff_stopped_blockid.load ());
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/*
 * vacuum_test_set_block_data_buffer_capacity () - Set the ring capacity of the block data buffer. Call before the boot.
 */
void
vacuum_test_set_block_data_buffer_capacity (int capacity)
{
  vacuum_Test_block_data_buffer_capacity = (std::size_t) capacity;
}

/*
 * vacuum_test_set_handoff_stopped_alert_interval () - Set how often the master repeats the notification that the
 *						       handoff is stopped. Call before the boot.
 */
void
vacuum_test_set_handoff_stopped_alert_interval (int msec)
{
  vacuum_Handoff_stopped_alert_interval_msec = msec;
}

/*
 * vacuum_test_hold_master () - While hold is true, the vacuum master consumes no log blocks and starts no jobs.
 */
void
vacuum_test_hold_master (bool hold)
{
  vacuum_Test_hold_master = hold;
}

/*
 * vacuum_test_fail_overflow_allocation () - While fail is true, the overflow list of the block data buffer cannot grow.
 */
void
vacuum_test_fail_overflow_allocation (bool fail)
{
  vacuum_Test_fail_overflow_allocation = fail;
}

/*
 * vacuum_wakeup_master_daemon () - Wake the vacuum master daemon for OOS tests.
 */
int
vacuum_wakeup_master_daemon (void)
{
#if defined (SERVER_MODE)
  if (vacuum_Master_daemon == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }
  vacuum_Master_daemon->wakeup ();
#endif /* SERVER_MODE */
  return NO_ERROR;
}
#endif /* CUBRID_UNIT_TEST_ENABLED */

/*
 * xvacuum_dump - Dump the contents of vacuum
 *
 * return: nothing
 *
 *   outfp(in): FILE stream where to dump the vacuum. If NULL is given,
 *            it is dumped to stdout.
 */
void
xvacuum_dump (THREAD_ENTRY * thread_p, FILE * outfp)
{
  LOG_PAGEID min_log_pageid = NULL_PAGEID;
  int archive_number;

  assert (outfp != NULL);

  if (!vacuum_Is_booted)
    {
      fprintf (outfp, "vacuum did not boot properly.\n");
      return;
    }

  min_log_pageid = vacuum_min_log_pageid_to_keep (thread_p);
  if (min_log_pageid == NULL_PAGEID)
    {
      /* this is an assertion case but ignore. */
      fprintf (outfp, "vacuum did not boot properly.\n");
      return;
    }

  fprintf (outfp, "\n");
  fprintf (outfp, "*** Vacuum Dump ***\n");
  fprintf (outfp, "First log page ID referenced = %" PRId64 " ", min_log_pageid);

  if (logpb_is_page_in_archive (min_log_pageid))
    {
      LOG_CS_ENTER_READ_MODE (thread_p);
      archive_number = logpb_get_archive_number (thread_p, min_log_pageid);
      if (archive_number < 0)
	{
	  /* this is an assertion case but ignore. */
	  fprintf (outfp, "\n");
	}
      else
	{
	  fprintf (outfp, "(in %s%s%03d)\n", log_Prefix, FILEIO_SUFFIX_LOGARCHIVE, archive_number);
	}
      LOG_CS_EXIT (thread_p);
    }
  else
    {
      fprintf (outfp, "(in %s)\n", fileio_get_base_file_name (log_Name_active));
    }
  if (vacuum_is_block_handoff_stopped ())
    {
      fprintf (outfp, "Vacuum stopped taking new log blocks at block %lld (out of memory). "
	       "Restart the server with the TDE key file (_keys) in place.\n",
	       (long long int) vacuum_Handoff_stopped_blockid.load ());
    }
#if defined (SERVER_MODE)
  g_ovfp_threshold_mgr.dump (thread_p, outfp);
#endif
}

/*
 * vacuum_initialize () - Initialize necessary structures for vacuum.
 *
 * return			: Void.
 * thread_p (in)	        : Thread entry.
 * vacuum_log_block_npages (in) : Number of log pages in a block.
 * vacuum_data_vfid (in)	: Vacuum data VFID.
 * dropped_files_vfid (in)	: Dropped files VFID.
 */
int
vacuum_initialize (THREAD_ENTRY * thread_p, int vacuum_log_block_npages, VFID * vacuum_data_vfid,
		   VFID * dropped_files_vfid, bool is_restore)
{
  int error_code = NO_ERROR;
  int i;

  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      return NO_ERROR;
    }

  /* Initialize vacuum data */
  vacuum_Data.is_restoredb_session = is_restore;
  /* Save vacuum data VFID. */
  VFID_COPY (&vacuum_Data.vacuum_data_file, vacuum_data_vfid);
  /* Save vacuum log block size in pages. */
  vacuum_Data.log_block_npages = vacuum_log_block_npages;
  /* Compute the capacity of one vacuum data page. */
  vacuum_Data.page_data_max_count = (DB_PAGESIZE - VACUUM_DATA_PAGE_HEADER_SIZE) / sizeof (VACUUM_DATA_ENTRY);

#if defined (SA_MODE)
  vacuum_Data.is_vacuum_complete = false;
#endif

  /* Initialize vacuum dropped files */
  vacuum_Dropped_files_loaded = false;
  VFID_COPY (&vacuum_Dropped_files_vfid, dropped_files_vfid);

  /* Save first page vpid. */
  if (vacuum_get_first_page_dropped_files (thread_p, &vacuum_Dropped_files_vpid) != NO_ERROR)
    {
      assert (false);
      goto error;
    }
  assert (!VPID_ISNULL (&vacuum_Dropped_files_vpid));

  vacuum_Dropped_files_version = 0;
  vacuum_Dropped_files_count = 0;
  pthread_mutex_init (&vacuum_Dropped_files_mutex, NULL);
  VFID_SET_NULL (&vacuum_Last_dropped_vfid);
#if !defined (NDEBUG)
  vacuum_Track_dropped_files = NULL;
#endif

  /* Initialize the log block data buffer */
  /* *INDENT-OFF* */
#if defined (CUBRID_UNIT_TEST_ENABLED)
#if defined (SERVER_MODE)
  vacuum_Block_data_buffer =
    cubmem::alloc_new<vacuum_block_data_buffer> (shmem_get_heap_id_unlimited (SHMEM_ID_VACUUM),
						 vacuum_Test_block_data_buffer_capacity,
						 shmem_get_heap_id_unlimited (SHMEM_ID_VACUUM));
#else
  vacuum_Block_data_buffer = new vacuum_block_data_buffer (vacuum_Test_block_data_buffer_capacity);
#endif
#elif defined (SERVER_MODE)
  vacuum_Block_data_buffer =
    cubmem::alloc_new<vacuum_block_data_buffer> (shmem_get_heap_id_unlimited (SHMEM_ID_VACUUM),
						 VACUUM_BLOCK_DATA_BUFFER_CAPACITY,
						 shmem_get_heap_id_unlimited (SHMEM_ID_VACUUM),
						 cubmem::heap_allocator<vacuum_data_entry> (shmem_heap_id_unlimited (SHMEM_ID_VACUUM)));
#else /* !CUBRID_UNIT_TEST_ENABLED && !SERVER_MODE */
  vacuum_Block_data_buffer = new vacuum_block_data_buffer (VACUUM_BLOCK_DATA_BUFFER_CAPACITY);
#endif /* !CUBRID_UNIT_TEST_ENABLED */
  vacuum_Handoff_stopped_blockid = VACUUM_NULL_LOG_BLOCKID;
  /* *INDENT-ON* */
  if (vacuum_Block_data_buffer == NULL)
    {
      goto error;
    }

  /* Initialize finished job queue. */
  /* *INDENT-OFF* */
#if defined (SERVER_MODE)
  vacuum_Finished_job_queue = cubmem::alloc_new<lockfree::circular_queue<VACUUM_LOG_BLOCKID>> (shmem_get_heap_id_unlimited (SHMEM_ID_VACUUM), VACUUM_FINISHED_JOB_QUEUE_CAPACITY, shmem_get_heap_id_unlimited (SHMEM_ID_VACUUM));
#else
  vacuum_Finished_job_queue = new lockfree::circular_queue<VACUUM_LOG_BLOCKID> (VACUUM_FINISHED_JOB_QUEUE_CAPACITY);
#endif
  /* *INDENT-ON* */
  if (vacuum_Finished_job_queue == NULL)
    {
      goto error;
    }

  /* Initialize master worker. */
  vacuum_Master.drop_files_version = 0;
  vacuum_Master.state = VACUUM_WORKER_STATE_EXECUTE;	/* Master is always in execution state. */
  vacuum_Master.log_zip_p = NULL;
  vacuum_Master.undo_data_buffer = NULL;
  vacuum_Master.undo_data_buffer_capacity = 0;
  vacuum_Master.private_lru_index = -1;
  vacuum_Master.heap_objects = NULL;
  vacuum_Master.heap_objects_capacity = 0;
  vacuum_Master.prefetch_log_buffer = NULL;
  vacuum_Master.prefetch_first_pageid = NULL_PAGEID;
  vacuum_Master.prefetch_last_pageid = NULL_PAGEID;
  vacuum_Master.allocated_resources = false;
  vacuum_Master.scratch_heap_id = 0;
  vacuum_Master.uncounted_bytes = 0;
  vacuum_Master.idx = -1;
#if defined (SERVER_MODE)
  g_ovfp_threshold_mgr.init ();
#endif

  /* Initialize workers */
  for (i = 0; i < VACUUM_MAX_WORKER_COUNT; i++)
    {
      vacuum_Workers[i].drop_files_version = 0;
      vacuum_Workers[i].state = VACUUM_WORKER_STATE_INACTIVE;
      vacuum_Workers[i].log_zip_p = NULL;
      vacuum_Workers[i].undo_data_buffer = NULL;
      vacuum_Workers[i].undo_data_buffer_capacity = 0;
      vacuum_Workers[i].private_lru_index = pgbuf_assign_private_lru (thread_p);
      vacuum_Workers[i].heap_objects = NULL;
      vacuum_Workers[i].heap_objects_capacity = 0;
      vacuum_Workers[i].prefetch_log_buffer = NULL;
      vacuum_Workers[i].prefetch_first_pageid = NULL_PAGEID;
      vacuum_Workers[i].prefetch_last_pageid = NULL_PAGEID;
      vacuum_Workers[i].allocated_resources = false;
      vacuum_Workers[i].scratch_heap_id = 0;
      vacuum_Workers[i].uncounted_bytes = 0;
      vacuum_Workers[i].idx = i;
    }

  return NO_ERROR;

error:
  vacuum_finalize (thread_p);
  return (error_code == NO_ERROR) ? ER_FAILED : error_code;
}

REGISTER_DAEMON (vacuum);
// *INDENT-OFF*
REGISTER_WORKERPOOL (vacuum, []() { return prm_get_integer_value (PRM_ID_VACUUM_WORKER_COUNT); });
// *INDENT-ON*

int
vacuum_boot (THREAD_ENTRY * thread_p)
{
  int error_code = NO_ERROR;

  assert (!vacuum_Is_booted);	// only boot once

  vacuum_Oos_retry_filter.clear ();

  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      /* for debug only */
      (void) log_Gl.mvcc_table.update_global_oldest_visible ();

      return NO_ERROR;
    }

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  /* load dropped files from disk first: recovering vacuum data adds the files dropped while vacuum was disabled */
  error_code = vacuum_load_dropped_files_from_disk (thread_p);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  /* load vacuum data and do some recovery if required */
  error_code = vacuum_data_load_and_recover (thread_p);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  // create context managers
  try
  {
    vacuum_Master_entry_manager = shmem_new_unlimited (SHMEM_ID_VACUUM, vacuum_master_entry_manager);
    vacuum_Worker_entry_manager = shmem_new_unlimited (SHMEM_ID_VACUUM, vacuum_worker_entry_manager);
    if (vacuum_Master_entry_manager == NULL || vacuum_Worker_entry_manager == NULL)
      {
	throw std::bad_alloc ();
      }
  }
  catch (const std::bad_alloc &)
  {
    shmem_delete (SHMEM_ID_VACUUM, vacuum_Worker_entry_manager);
    vacuum_Worker_entry_manager = NULL;
    shmem_delete (SHMEM_ID_VACUUM, vacuum_Master_entry_manager);
    vacuum_Master_entry_manager = NULL;
    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (vacuum_worker_entry_manager));
    return ER_OUT_OF_VIRTUAL_MEMORY;
  }

#if defined (SERVER_MODE)

  // get thread manager
  cubthread::manager * thread_manager = cubthread::get_manager ();

  // get logging flag for vacuum worker pool
  /* *INDENT-OFF* */
  bool log_vacuum_worker_pool =
    cubthread::is_logging_configured (cubthread::LOG_WORKER_POOL_VACUUM)
    || flag<int>::is_flag_set (prm_get_integer_value (PRM_ID_ER_LOG_VACUUM), VACUUM_ER_LOG_WORKER);

  // create thread pool
  try
    {
      vacuum_Worker_threads = thread_create_worker_pool<cubthread::stats_t::on> (prm_get_integer_value (PRM_ID_VACUUM_WORKER_COUNT), 1, "vacuum", *vacuum_Worker_entry_manager);
    }
  catch (const std::bad_alloc &)
    {
      vacuum_Worker_threads = NULL;
    }
  // m_log = log_vacuum_worker_pool

  if (vacuum_Worker_threads == NULL)
    {
      shmem_delete (SHMEM_ID_VACUUM, vacuum_Worker_entry_manager);
      vacuum_Worker_entry_manager = NULL;
      shmem_delete (SHMEM_ID_VACUUM, vacuum_Master_entry_manager);
      vacuum_Master_entry_manager = NULL;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  int vacuum_master_wakeup_interval_msec = prm_get_integer_value (PRM_ID_VACUUM_MASTER_WAKEUP_INTERVAL);
  cubthread::looper looper = cubthread::looper (std::chrono::milliseconds (vacuum_master_wakeup_interval_msec));

  // create vacuum master thread
  vacuum_master_task *master_task = cubmem::alloc_new<vacuum_master_task> (shmem_get_heap_id_unlimited (SHMEM_ID_VACUUM));
  if (master_task == NULL)
    {
      vacuum_Worker_threads->stop_execution ();
      thread_manager->destroy_worker_pool (vacuum_Worker_threads);
      shmem_delete (SHMEM_ID_VACUUM, vacuum_Worker_entry_manager);
      vacuum_Worker_entry_manager = NULL;
      shmem_delete (SHMEM_ID_VACUUM, vacuum_Master_entry_manager);
      vacuum_Master_entry_manager = NULL;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (vacuum_master_task));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  vacuum_Master_daemon =
    thread_manager->create_daemon (looper, master_task, "vacuum-master", vacuum_Master_entry_manager);
  if (vacuum_Master_daemon == NULL)
    {
      cubmem::alloc_delete (shmem_get_heap_id_unlimited (SHMEM_ID_VACUUM), master_task);
      vacuum_Worker_threads->stop_execution ();
      thread_manager->destroy_worker_pool (vacuum_Worker_threads);
      shmem_delete (SHMEM_ID_VACUUM, vacuum_Worker_entry_manager);
      vacuum_Worker_entry_manager = NULL;
      shmem_delete (SHMEM_ID_VACUUM, vacuum_Master_entry_manager);
      vacuum_Master_entry_manager = NULL;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* *INDENT-ON* */
#endif /* SERVER_MODE */

  vacuum_Is_booted = true;

  if (FI_INSERTED (FI_TEST_VACUUM_BOOT_FAIL_IN_NEXT_BLOCK))
    {
      const LOG_PAGEID stop_pageid = log_Gl.prior_info.prior_lsa.load ().pageid + 2 * vacuum_Data.log_block_npages;
      const bool had_block = log_Gl.hdr.does_block_need_vacuum;

      while (log_Gl.hdr.does_block_need_vacuum && log_Gl.prior_info.prior_lsa.load ().pageid < stop_pageid)
	{
	  const LOG_LSA before = log_Gl.prior_info.prior_lsa.load ();
	  LOG_LSA after;

	  log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
	  after = log_Gl.prior_info.prior_lsa.load ();
	  if (LSA_EQ (&before, &after))
	    {
	      /* the record was not appended (e.g. no memory): stop, and fail the boot below as without a block */
	      break;
	    }
	}
      er_log_debug (ARG_FILE_LINE, "vacuum_boot: fault injection: %s, block buffer %s\n",
		    had_block ? "the cached block was passed on" : "no cached block",
		    vacuum_Block_data_buffer->is_empty ()? "empty" : "not empty");
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  return NO_ERROR;
}

/*
 * vacuum_is_booted () - Has vacuum_boot () loaded vacuum data, and vacuum_stop_master () not run since?
 *
 * return : true if vacuum is booted.
 */
bool
vacuum_is_booted (void)
{
  return vacuum_Is_booted;
}

void
vacuum_stop_workers (THREAD_ENTRY * thread_p)
{
  if (!vacuum_Is_booted)
    {
      // not booted
      return;
    }

  // notify master to stop generating new jobs
  vacuum_notify_server_shutdown ();

  // stop work pool
  if (vacuum_Worker_threads != NULL)
    {
#if defined (SERVER_MODE)
#if !defined (NDEBUG)
      vacuum_Worker_threads->er_log_stats ();
#endif
      vacuum_Worker_threads->stop_execution ();
#endif // SERVER_MODE

      cubthread::get_manager ()->destroy_worker_pool (vacuum_Worker_threads);
    }

  shmem_delete (SHMEM_ID_VACUUM, vacuum_Worker_entry_manager);
  vacuum_Worker_entry_manager = NULL;
}

void
vacuum_stop_master (THREAD_ENTRY * thread_p)
{
  if (!vacuum_Is_booted)
    {
      // not booted
      return;
    }

  // stop master daemon
  if (vacuum_Master_daemon != NULL)
    {
      cubthread::get_manager ()->destroy_daemon (vacuum_Master_daemon);
    }
  shmem_delete (SHMEM_ID_VACUUM, vacuum_Master_entry_manager);
  vacuum_Master_entry_manager = NULL;

#if !defined (NDEBUG)
  /* free the tracked dropped files only after the master is stopped; the master still uses it while running
   * (e.g., vacuum_cleanup_dropped_files ()). */
  while (vacuum_Track_dropped_files)
    {
      VACUUM_TRACK_DROPPED_FILES *t = vacuum_Track_dropped_files;
      vacuum_Track_dropped_files = t->next_tracked_page;
      shmem_free (t);
    }
#endif

  vacuum_Oos_retry_filter.clear ();
  vacuum_Is_booted = false;
}

/*
* vacuum_finalize () - Finalize structures used for vacuum.
*
* return	: Void.
* thread_p (in) : Thread entry.
 */
void
vacuum_finalize (THREAD_ENTRY * thread_p)
{
  int i;

  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      return;
    }

  assert (!vacuum_is_work_in_progress (thread_p));

  vacuum_Oos_retry_filter.clear ();

  /* Make sure all finished job queues are consumed. */
  if (vacuum_Finished_job_queue != NULL)
    {
      vacuum_data_mark_finished (thread_p, NULL);
      if (!vacuum_Finished_job_queue->is_empty ())
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  assert (0);
	}
      shmem_delete (SHMEM_ID_VACUUM, vacuum_Finished_job_queue);
      vacuum_Finished_job_queue = NULL;
    }

  if (vacuum_Block_data_buffer != NULL)
    {
      while (!vacuum_Block_data_buffer->is_empty ())
	{
	  // consume log block buffer; we need to do this in a loop because vacuum_consume_buffer_log_blocks adds new
	  // log entries and may generate new log blocks

	  if (!vacuum_Data.is_loaded && !VPID_ISNULL (&vacuum_Data_load.vpid_first))
	    {
	      /* vacuum_boot loaded vacuum data, but the master fixes its first and last pages only when it first runs
	       * after the boot. A server that stops before that (e.g. its boot fails after the log moved to a new
	       * block) must fix them here; otherwise the blocks in the buffer are lost. */
	      vacuum_data_load_first_and_last_page (thread_p);
	    }
	  if (!vacuum_Data.is_loaded)
	    {
	      // safe-guard check: cannot consume if data is not loaded. should never happen
	      assert (false);
	      break;
	    }
	  if (vacuum_consume_buffer_log_blocks (thread_p) != NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	      assert (0);
	    }
	}
      shmem_delete (SHMEM_ID_VACUUM, vacuum_Block_data_buffer);
      vacuum_Block_data_buffer = NULL;
    }

#if !defined(SERVER_MODE)	/* SA_MODE */
  vacuum_data_empty_update_last_blockid (thread_p);
#endif

  if (vacuum_is_block_handoff_stopped ())
    {
      /* one more notice before the server shuts down, since the vacuum master repeats it only at intervals */
      vacuum_report_block_handoff_stopped (ER_NOTIFICATION_SEVERITY);
    }

  /* Finalize vacuum data. */
  vacuum_data_unload_first_and_last_page (thread_p);
  /* We should have unfixed all pages. Double-check. */
  pgbuf_unfix_all (thread_p);

  /* Free all resources allocated for vacuum workers */
  for (i = 0; i < VACUUM_MAX_WORKER_COUNT; i++)
    {
#if defined (SERVER_MODE)
      workmem_heap_take_over (vacuum_Workers[i].scratch_heap_id);
#endif
      vacuum_finalize_worker (thread_p, &vacuum_Workers[i]);
    }
  vacuum_finalize_worker (thread_p, &vacuum_Master);
#if defined (SERVER_MODE)
  for (i = 0; i < VACUUM_MAX_WORKER_COUNT; i++)
    {
      UINTPTR hid = __atomic_exchange_n (&vacuum_Workers[i].scratch_heap_id, (UINTPTR) 0, __ATOMIC_ACQ_REL);
      if (hid != 0)
	{
	  workmem_heap_destroy (hid);
	}
    }
  {
    UINTPTR hid = __atomic_exchange_n (&vacuum_Master.scratch_heap_id, (UINTPTR) 0, __ATOMIC_ACQ_REL);
    if (hid != 0)
      {
	workmem_heap_destroy (hid);
      }
  }
#endif

  /* Unlock data */
  pthread_mutex_destroy (&vacuum_Dropped_files_mutex);
}

#if defined (SERVER_MODE)
/*
 * vacuum_sum_worker_workmem_stats () - sum retained scratch heaps of vacuum workers and master
 */
void
vacuum_sum_worker_workmem_stats (uint64_t * sum_out, uint64_t * largest_out)
{
  uint64_t sum = 0;
  uint64_t largest = 0;

  for (int i = 0; i < VACUUM_MAX_WORKER_COUNT; i++)
    {
      UINTPTR hid = __atomic_load_n (&vacuum_Workers[i].scratch_heap_id, __ATOMIC_ACQUIRE);
      if (hid > MEMSEG_EMERGENCY_SYS_HEAP_ID)
	{
	  uint64_t u = 0;
	  uint64_t f = 0;
	  workmem_heap_get_stats (hid, &u, &f);
	  uint64_t b = u + f;
	  sum += b;
	  if (b > largest)
	    {
	      largest = b;
	    }
	}
    }
  {
    UINTPTR hid = __atomic_load_n (&vacuum_Master.scratch_heap_id, __ATOMIC_ACQUIRE);
    if (hid > MEMSEG_EMERGENCY_SYS_HEAP_ID)
      {
	uint64_t u = 0;
	uint64_t f = 0;
	workmem_heap_get_stats (hid, &u, &f);
	uint64_t b = u + f;
	sum += b;
	if (b > largest)
	  {
	    largest = b;
	  }
      }
  }
  if (sum_out != NULL)
    {
      *sum_out = sum;
    }
  if (largest_out != NULL)
    {
      *largest_out = largest;
    }
}
#endif /* SERVER_MODE */

/*
 * vacuum_heap () - Vacuum heap objects.
 *
 * return		 : Error code.
 * thread_p (in)	 : Thread entry.
 * heap_objects (in)	 : Array of heap objects (VFID & OID).
 * n_heap_objects (in)	 : Number of heap objects.
 * threshold_mvccid (in) : Threshold MVCCID used for vacuum check.
 * was_interrutped (in)  : True if same job was executed and interrupted.
 */
static int
vacuum_heap (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker, MVCCID threshold_mvccid, bool was_interrupted,
	     VACUUM_OOS_DEFERRED_HEAPS * deferred_heaps, bool * can_narrow)
{
  VACUUM_HEAP_OBJECT *page_ptr;
  VACUUM_HEAP_OBJECT *obj_ptr;
  int error_code = NO_ERROR;
  VFID vfid = VFID_INITIALIZER;
  HFID hfid = HFID_INITIALIZER;
  bool reusable = false;
  int object_count = 0;
  int held_error = NO_ERROR;

  if (worker->n_heap_objects == 0)
    {
      return NO_ERROR;
    }

  /* Set state to execute mode. */
  worker->state = VACUUM_WORKER_STATE_EXECUTE;

  /* Sort all objects. Sort function will order all objects first by VFID then by OID. All objects belonging to one
   * file will be consecutive. Also, all objects belonging to one page will be consecutive. Vacuum will be called for
   * each different heap page. */
  qsort (worker->heap_objects, worker->n_heap_objects, sizeof (VACUUM_HEAP_OBJECT), vacuum_compare_heap_object);

  /* Start parsing array. Vacuum objects page by page. */
  for (page_ptr = worker->heap_objects; page_ptr < worker->heap_objects + worker->n_heap_objects;)
    {
      if (!VFID_EQ (&vfid, &page_ptr->vfid))
	{
	  VFID_COPY (&vfid, &page_ptr->vfid);
	  /* Reset HFID */
	  HFID_SET_NULL (&hfid);
	}

      /* Find all objects for this page. */
      object_count = 1;
      for (obj_ptr = page_ptr + 1;
	   obj_ptr < worker->heap_objects + worker->n_heap_objects && obj_ptr->oid.pageid == page_ptr->oid.pageid
	   && obj_ptr->oid.volid == page_ptr->oid.volid; obj_ptr++)
	{
	  object_count++;
	}
      /* Vacuum page. */
      bool had_ignored_error = false;
      error_code =
	vacuum_heap_page (thread_p, page_ptr, object_count, threshold_mvccid, &hfid, NULL, &reusable, was_interrupted,
			  &had_ignored_error);
      if (had_ignored_error && can_narrow != NULL)
	{
	  *can_narrow = false;
	}
      if (error_code == ER_VACUUM_OOS_LOOKUP_DEFERRED)
	{
	  /* A deferral leaves the block for a later run. Every page of this heap would wait for its header again, so
	   * the later run retries the whole heap; it retries only deferred heaps, unless can_narrow is cleared. */
	  vacuum_oos_note_deferred_heap (deferred_heaps, &vfid, can_narrow);
	  vacuum_heap_hold_error (error_code, &held_error);
	  error_code = NO_ERROR;
	  for (page_ptr = obj_ptr;
	       page_ptr < worker->heap_objects + worker->n_heap_objects && VFID_EQ (&page_ptr->vfid, &vfid); page_ptr++)
	    {
	      ;
	    }
	  continue;
	}
      if (error_code != NO_ERROR)
	{
	  if (can_narrow != NULL)
	    {
	      *can_narrow = false;
	    }
	  if (error_code == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      /* Keep the incomplete block retryable in both debug and release builds. */
	      break;
	    }
	  vacuum_check_shutdown_interruption (thread_p, error_code);

	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Vacuum heap page %d|%d, error_code=%d.",
			       page_ptr->oid.volid, page_ptr->oid.pageid, error_code);

	  if (!vacuum_heap_skip_failed_page (thread_p, error_code, &held_error))
	    {
	      break;
	    }
	  error_code = NO_ERROR;
	}
      /* Advance to next page. */
      page_ptr = obj_ptr;
    }

  return vacuum_heap_pop_held_error (error_code, held_error);
}

/*
 * vacuum_heap_hold_error () - Keep the error of a page that vacuum_heap leaves for a later run of the block.
 *
 * return	       : Void.
 * error_code (in)     : Error of the page.
 * held_error (in/out) : First held error of the block. It stays on the error stack until vacuum_heap_pop_held_error;
 *			 later errors are cleared.
 */
static void
vacuum_heap_hold_error (int error_code, int *held_error)
{
  if (*held_error == NO_ERROR)
    {
      er_stack_push ();
      *held_error = error_code;
    }
  else
    {
      er_clear ();
    }
}

/*
 * vacuum_heap_skip_failed_page () - Decide whether vacuum_heap skips a failed page and goes on with the block. The
 *				    first failed page of the block holds its error (vacuum_heap_hold_error).
 *
 * return	       : True to skip the page, false to stop vacuuming the block.
 * thread_p (in)       : Thread entry.
 * error_code (in)     : Error of the failed page.
 * held_error (in/out) : First held error of the block (see vacuum_heap_hold_error).
 */
static bool
vacuum_heap_skip_failed_page (THREAD_ENTRY * thread_p, int error_code, int *held_error)
{
#if defined (NDEBUG)
  /* Retrying the page would repeat a lasting error. The held error leaves the block unfinished, so the skipped page
   * is vacuumed again when the block runs again. Debug stops earlier, in vacuum_check_shutdown_interruption.
   * A stop request (shutdown of a vacuum worker or ER_INTERRUPTED) is not skipped. */
  if (!thread_p->shutdown && error_code != ER_INTERRUPTED)
    {
      vacuum_heap_hold_error (error_code, held_error);
      return true;
    }
#endif /* NDEBUG */

  return false;
}

/*
 * vacuum_heap_pop_held_error () - Pop the error pushed by vacuum_heap_hold_error.
 *
 * return	   : The error that stopped the block if any, otherwise the first held error.
 * error_code (in) : Error that stopped the block, or NO_ERROR.
 * held_error (in) : First held error of the block, or NO_ERROR.
 */
static int
vacuum_heap_pop_held_error (int error_code, int held_error)
{
  if (held_error == NO_ERROR)
    {
      return error_code;
    }

  if (error_code == NO_ERROR)
    {
      er_stack_pop ();
      return held_error;
    }

  er_stack_pop_and_keep_error ();
  return error_code;
}

/*
 * vacuum_heap_page () - Vacuum objects in one heap page.
 *
 * return		 : Error code.
 * thread_p (in)	 : Thread entry.
 * heap_objects (in)	 : Array of objects to vacuum.
 * n_heap_objects (in)	 : Number of objects.
 * threshold_mvccid (in) : Threshold MVCCID used to vacuum.
 * hfid (in/out)         : Heap file identifier
 * oos_files (in)	 : The heap's OOS / Internal LOB file ids when the caller holds heap pages across this call, else
 *			   NULL (looked up here).
 * reusable (in/out)	 : True if object slots are reusable.
 * was_interrutped (in)  : True if same job was executed and interrupted.
 * had_ignored_error (out): Set to true if a record failed in Release mode and the page went on without it.
 */
int
vacuum_heap_page (THREAD_ENTRY * thread_p, VACUUM_HEAP_OBJECT * heap_objects, int n_heap_objects,
		  MVCCID threshold_mvccid, HFID * hfid, const VACUUM_HEAP_OOS_FILES * oos_files, bool * reusable,
		  bool was_interrupted, bool * had_ignored_error)
{
  VACUUM_HEAP_HELPER helper;	/* Vacuum heap helper. */
  HEAP_PAGE_VACUUM_STATUS page_vacuum_status;	/* Current page vacuum status. */
  int error_code = NO_ERROR;	/* Error code. */
  int record_error = NO_ERROR;	/* First error of a record left unvacuumed while the page goes on. */
  int obj_index = 0;		/* Index used to iterate the object array. */

  if (had_ignored_error != NULL)
    {
      *had_ignored_error = false;
    }

  /* Assert expected arguments. */
  assert (heap_objects != NULL);
  assert (n_heap_objects > 0);
  assert (MVCCID_IS_NORMAL (threshold_mvccid));

  VACUUM_PERF_HEAP_START (thread_p, &helper);

  /* Get page from first object. */
  VPID_GET_FROM_OID (&helper.home_vpid, &heap_objects->oid);

#if !defined (NDEBUG)
  /* Check all objects belong to same page. */
  {
    int i = 0;

    assert (HEAP_ISVALID_OID (thread_p, &heap_objects->oid) != DISK_INVALID);
    for (i = 1; i < n_heap_objects; i++)
      {
	assert (heap_objects[i].oid.volid == heap_objects[0].oid.volid
		&& heap_objects[i].oid.pageid == heap_objects[0].oid.pageid);
	assert (heap_objects[i].oid.slotid > 0);
	assert (heap_objects[i].vfid.fileid == heap_objects[0].vfid.fileid
		&& heap_objects[i].vfid.volid == heap_objects[0].vfid.volid);
      }
  }
#endif /* !NDEBUG */

  /* Initialize helper. */
  helper.home_page = NULL;
  helper.forward_page = NULL;
  helper.n_vacuumed = 0;
  helper.n_bulk_vacuumed = 0;
  helper.can_vacuum = VACUUM_RECORD_CANNOT_VACUUM;
  VFID_SET_NULL (&helper.overflow_vfid);
  VFID_SET_NULL (&helper.oos_vfid);
  VFID_SET_NULL (&helper.internal_lob_vfid);
  helper.oos_files_resolved = false;
  helper.oos_files_from_caller = (oos_files != NULL);
  if (oos_files != NULL)
    {
      helper.oos_vfid = oos_files->oos_vfid;
      helper.internal_lob_vfid = oos_files->internal_lob_vfid;
    }

  /* Fix heap page. */
  if (was_interrupted)
    {
      PAGE_TYPE ptype;
      error_code =
	pgbuf_fix_if_not_deallocated (thread_p, &helper.home_vpid, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH,
				      &helper.home_page);
      if (error_code != NO_ERROR)
	{
	  vacuum_check_shutdown_interruption (thread_p, error_code);
	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d.",
			       helper.home_vpid.volid, helper.home_vpid.pageid);
	  return error_code;
	}
      if (helper.home_page == NULL)
	{
	  /* deallocated */
	  /* Safe guard: this was possible if there was only one object to be vacuumed. */
	  assert (n_heap_objects == 1);

	  vacuum_er_log_warning (VACUUM_ER_LOG_HEAP, "Heap page %d|%d was deallocated during previous run",
				 VPID_AS_ARGS (&helper.home_vpid));
	  return NO_ERROR;
	}
      ptype = pgbuf_get_page_ptype (thread_p, helper.home_page);
      if (ptype != PAGE_HEAP)
	{
	  /* page was deallocated and reused as file table. */
	  assert (ptype == PAGE_FTAB);
	  /* Safe guard: this was possible if there was only one object to be vacuumed. */
	  assert (n_heap_objects == 1);

	  vacuum_er_log_warning (VACUUM_ER_LOG_HEAP,
				 "Heap page %d|%d was deallocated during previous run and reused as file table page",
				 VPID_AS_ARGS (&helper.home_vpid));

	  pgbuf_unfix_and_init (thread_p, helper.home_page);
	  return NO_ERROR;
	}
    }
  else
    {
      helper.home_page =
	pgbuf_fix (thread_p, &helper.home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
      if (helper.home_page == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  vacuum_check_shutdown_interruption (thread_p, error_code);
	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d.",
			       helper.home_vpid.volid, helper.home_vpid.pageid);
	  return error_code;
	}
    }

#if !defined (NDEBUG)
  (void) pgbuf_check_page_ptype (thread_p, helper.home_page, PAGE_HEAP);
#endif /* !NDEBUG */

  if (HFID_IS_NULL (hfid))
    {
      /* file has changed and we must get HFID and file type */
      error_code = vacuum_heap_get_hfid_and_file_type (thread_p, &helper, &heap_objects[0].vfid);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  vacuum_check_shutdown_interruption (thread_p, error_code);
	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "%s", "Failed to get hfid.");
	  pgbuf_unfix_and_init (thread_p, helper.home_page);
	  return error_code;
	}
      /* we need to also output to avoid checking again for other objects */
      *reusable = helper.reusable;
      *hfid = helper.hfid;
    }
  else
    {
      helper.reusable = *reusable;
      helper.hfid = *hfid;
    }

  helper.crt_slotid = -1;
  for (obj_index = 0; obj_index < n_heap_objects; obj_index++)
    {
      if (helper.crt_slotid == heap_objects[obj_index].oid.slotid)
	{
	  /* Same object. Do not check it twice. */
	  continue;
	}
      /* Set current slotid. */
      helper.crt_slotid = heap_objects[obj_index].oid.slotid;

      /* Prepare record for vacuum (get all required pages, info and MVCC header). */
      error_code = vacuum_heap_prepare_record (thread_p, &helper, threshold_mvccid);
      if (error_code != NO_ERROR)
	{
	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP,
			       "Could not prepare vacuum for object %d|%d|%d.",
			       heap_objects[obj_index].oid.volid, heap_objects[obj_index].oid.pageid,
			       heap_objects[obj_index].oid.slotid);

	  vacuum_check_shutdown_interruption (thread_p, error_code);
	  if (helper.forward_page != NULL)
	    {
	      pgbuf_unfix_and_init (thread_p, helper.forward_page);
	    }

	  /* release build will give up */
	  goto end;
	}
      /* Safe guard. */
      assert (helper.home_page != NULL);

      switch (helper.record_type)
	{
	case REC_RELOCATION:
	case REC_HOME:
	case REC_BIGONE:

	  /* can_vacuum was evaluated during prepare_record (before any OOS VFID lookup). */
	  if (helper.can_vacuum == VACUUM_RECORD_REMOVE)
	    {
	      /* Record has been deleted and it can be removed. */
	      error_code = vacuum_heap_record (thread_p, &helper);
	    }
	  else if (helper.can_vacuum == VACUUM_RECORD_DELETE_INSID_PREV_VER)
	    {
	      /* Record insert MVCCID and prev version lsa can be removed. */
	      error_code = vacuum_heap_record_insid_and_prev_version (thread_p, &helper);
	    }
	  else
	    {
	      /* Object could not be vacuumed. */
	    }
	  if (helper.forward_page != NULL)
	    {
	      pgbuf_unfix_and_init (thread_p, helper.forward_page);
	    }
	  if (error_code == ER_INTERRUPTED)
	    {
	      vacuum_check_shutdown_interruption (thread_p, error_code);
	      goto end;
	    }
	  if (error_code == ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      /* The current sysop was aborted. Leave the block incomplete so this record can be retried. */
	      goto end;
	    }
	  if (error_code != NO_ERROR)
	    {
	      if (had_ignored_error != NULL)
		{
		  *had_ignored_error = true;
		}
	      vacuum_er_log_error (VACUUM_ER_LOG_HEAP,
				   "Failed to vacuum object at %d|%d|%d.", helper.home_vpid.volid,
				   helper.home_vpid.pageid, helper.crt_slotid);

	      /* Debug should hit assert. Release should continue. */
	      assert_release (false);

	      if (helper.home_page == NULL)
		{
		  goto end;
		}
	      else
		{
		  /* The page goes on with the next record. Keep the error so the block stays unfinished and this record
		   * is vacuumed again; the next record would otherwise overwrite it. */
		  if (record_error == NO_ERROR)
		    {
		      record_error = error_code;
		    }
		  error_code = NO_ERROR;
		  continue;
		}
	    }
	  if (helper.home_page == NULL)
	    {
	      /* the page was deallocated while the OOS reclaim of its record ran (vacuum_heap_commit_oos_sysop) */
	      goto end;
	    }
	  break;

	default:
	  /* Object cannot be vacuumed. Most likely it was already vacuumed by another worker or it was rollbacked and
	   * reused. */
	  assert (helper.forward_page == NULL);
	  break;
	}

      assert (!VACUUM_IS_THREAD_VACUUM_MASTER (thread_p));
      if (!VACUUM_IS_THREAD_VACUUM_WORKER (thread_p))
	{
	  continue;
	}

      /* Check page vacuum status. */
      page_vacuum_status = heap_page_get_vacuum_status (thread_p, helper.home_page);
      /* Safe guard. */
      assert (page_vacuum_status != HEAP_PAGE_VACUUM_NONE || (was_interrupted && helper.n_vacuumed == 0));

      /* Page can be removed if no other worker will access this page. If this worker is the only one expected, then it
       * can remove the page. It is also possible that this job was previously executed and interrupted due to
       * shutdown or crash. This case is a little more complicated. There are two scenarios: 1. Current page status is
       * vacuum none. This means all vacuum was already executed. 2. Current page status is vacuum once. This means a
       * vacuum is expected, but we cannot tell if current vacuum worker was interrupted and re-executes an old vacuum
       * task or if it is executing the task expected by page status.  Take next scenario: 1. Insert new object at
       * OID1. page status is vacuum once.  2. Block with above operations is finished and vacuum job is started.  3.
       * Vacuum insert MVCCID at OID1. status is now vacuum none.  4. Delete object at OID1. page status is set to
       * vacuum once.  5. Crash.  6. Job on block at step #2 is restarted.  7. Vacuum is executed on object OID1.
       * Object can be removed.  8. Vacuum is executed for delete operation at #4.  It would be incorrect to change
       * page status from vacuum once to none, since it will be followed by another vacuum task. Since vacuum none
       * status means page might be deallocated, it is better to be paranoid about it. */
      if ((page_vacuum_status == HEAP_PAGE_VACUUM_ONCE && !was_interrupted)
	  || (page_vacuum_status == HEAP_PAGE_VACUUM_NONE && was_interrupted))
	{
	  assert (n_heap_objects == 1);
	  assert (helper.n_vacuumed <= 1);
	  if (page_vacuum_status == HEAP_PAGE_VACUUM_ONCE)
	    {
	      heap_page_set_vacuum_status_none (thread_p, helper.home_page);

	      vacuum_er_log (VACUUM_ER_LOG_HEAP,
			     "Changed vacuum status of heap page %d|%d, lsa=%lld|%d from once to none.",
			     PGBUF_PAGE_STATE_ARGS (helper.home_page));

	      VACUUM_PERF_HEAP_TRACK_EXECUTE (thread_p, &helper);

	      vacuum_log_vacuum_heap_page (thread_p, helper.home_page, helper.n_bulk_vacuumed, helper.slots,
					   helper.results, helper.reusable, true);

	      VACUUM_PERF_HEAP_TRACK_LOGGING (thread_p, &helper);
	    }

	  /* Reset n_vacuumed since they have been logged already. */
	  helper.n_vacuumed = 0;
	  helper.n_bulk_vacuumed = 0;

	  /* Set page dirty. */
	  pgbuf_set_dirty (thread_p, helper.home_page, DONT_FREE);

	  /* before the removal below: its ordered fixes can release the latch, and a checkpoint can then flush the page
	   * and write the map */
	  assert (!HFID_IS_NULL (&helper.hfid));
	  heap_bestspace_feedback (thread_p, &helper.hfid, helper.home_page);

	  if (spage_number_of_records (helper.home_page) <= 1 && helper.reusable)
	    {
	      /* Try to remove page from heap. */

	      /* HFID is required. */
	      assert (!HFID_IS_NULL (&helper.hfid));
	      VACUUM_PERF_HEAP_TRACK_PREPARE (thread_p, &helper);

	      if (pgbuf_has_prevent_dealloc (helper.home_page) == false
		  && heap_remove_page_on_vacuum (thread_p, &helper.home_page, &helper.hfid))
		{
		  /* Successfully removed page. */
		  assert (helper.home_page == NULL);

		  vacuum_er_log (VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_HEAP,
				 "Successfully removed page %d|%d from heap file (%d, %d|%d).",
				 VPID_AS_ARGS (&helper.home_vpid), HFID_AS_ARGS (&helper.hfid));

		  VACUUM_PERF_HEAP_TRACK_EXECUTE (thread_p, &helper);
		  goto end;
		}
	    }

	  if (helper.home_page != NULL)
	    {
	      pgbuf_unfix_and_init (thread_p, helper.home_page);
	    }
	  goto end;
	}

      if (pgbuf_has_any_non_vacuum_waiters (helper.home_page) && obj_index < n_heap_objects - 1)
	{
	  /* release latch to favor other threads */
	  vacuum_heap_page_log_and_reset (thread_p, &helper, false, true);
	  assert (helper.home_page == NULL);
	  assert (helper.forward_page == NULL);

	  helper.home_page =
	    pgbuf_fix (thread_p, &helper.home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
	  if (helper.home_page == NULL)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      vacuum_check_shutdown_interruption (thread_p, error_code);
	      vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d.",
				   helper.home_vpid.volid, helper.home_vpid.pageid);
	      goto end;
	    }
#if !defined (NDEBUG)
	  (void) pgbuf_check_page_ptype (thread_p, helper.home_page, PAGE_HEAP);
#endif /* !NDEBUG */
	}
      /* Continue to next object. */
    }
  /* Finished processing all objects. */

end:
  assert (helper.forward_page == NULL);
  if (helper.home_page != NULL)
    {
      vacuum_heap_page_log_and_reset (thread_p, &helper, true, true);
    }

  /* Return a kept record error so the block stays unfinished and the record is vacuumed again. */
  if (error_code == NO_ERROR)
    {
      error_code = record_error;
    }

  return error_code;
}

/*
 * vacuum_heap_prepare_record () - Prepare all required information to vacuum heap record. Possible requirements:
 *				   - Record type (always).
 *				   - Peeked record data: REC_HOME,
 *				     REC_RELOCATION
 *				   - Forward page: REC_BIGONE, REC_RELOCATION
 *				   - Forward OID: REC_BIGONE, REC_RELOCATION
 *				   - HFID: REC_BIGONE, REC_RELOCATION
 *				   - Overflow VFID: REC_BIGONE
 *				   - MVCC header: REC_HOME, REC_BIGONE,
 *				     REC_RELOCATION
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * helper (in)	 : Vacuum heap helper.
 */
static int
vacuum_heap_prepare_record (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper, MVCCID threshold_mvccid)
{
  SPAGE_SLOT *slotp;		/* Slot at helper->crt_slotid or NULL. */
  VPID forward_vpid;		/* Forward page VPID. */
  int error_code = NO_ERROR;	/* Error code. */
  PGBUF_LATCH_CONDITION fwd_condition;	/* Condition to latch forward page for REC_RELOCATION. */
  /* Set once the OOS file lookup released the heap pages to wait for the heap header. Its answer is then final, so a
   * failure it absorbed does not release the pages again. */
  bool oos_header_waited = false;

  /* Assert expected arguments. */
  assert (helper != NULL);
  assert (helper->home_page != NULL);
  assert (helper->forward_page == NULL);
  assert (helper->crt_slotid > 0);

retry_prepare:

  helper->can_vacuum = VACUUM_RECORD_CANNOT_VACUUM;

  /* Get slot. */
  slotp = spage_get_slot (helper->home_page, helper->crt_slotid);
  if (slotp == NULL)
    {
      /* Slot must have been deleted. */
      helper->record_type = REC_MARKDELETED;
      return NO_ERROR;
    }
  helper->record_type = slotp->record_type;

  /* Get required pages and MVCC header in the three interesting cases: 1. REC_RELOCATION. 2. REC_BIGONE. 3. REC_HOME. */
  switch (helper->record_type)
    {
    case REC_RELOCATION:
      /* Required info: forward page, forward OID, REC_NEWHOME record, MVCC header and HFID. */
      assert (!HFID_IS_NULL (&helper->hfid));

      /* Get forward OID. */
      helper->forward_recdes.data = helper->forward_area.data;
      helper->forward_recdes.area_size = sizeof (helper->forward_area.data);
      if (spage_get_record (thread_p, helper->home_page, helper->crt_slotid, &helper->forward_recdes, COPY) !=
	  S_SUCCESS)
	{
	  assert_release (false);
	  return ER_FAILED;
	}
      heap_fwd_record_get_oid (&helper->forward_recdes, &helper->forward_oid);

      /* Get forward page. */
      VPID_GET_FROM_OID (&forward_vpid, &helper->forward_oid);
      if (helper->forward_page != NULL)
	{
	  VPID crt_fwd_vpid = VPID_INITIALIZER;

	  pgbuf_get_vpid (helper->forward_page, &crt_fwd_vpid);
	  assert (!VPID_ISNULL (&crt_fwd_vpid));
	  if (!VPID_EQ (&crt_fwd_vpid, &forward_vpid))
	    {
	      /* Unfix current forward page. */
	      pgbuf_unfix_and_init (thread_p, helper->forward_page);
	    }
	}
      if (helper->forward_page == NULL)
	{
	  /* The condition used to fix forward page depends on its VPID and home page VPID. Unconditional latch can be
	   * used if the order is home before forward. If the order is forward before home, try conditional latch, and
	   * if it fails, fix pages in reversed order. */
	  fwd_condition =
	    (PGBUF_LATCH_CONDITION) pgbuf_get_condition_for_ordered_fix (&forward_vpid, &helper->home_vpid,
									 &helper->hfid);
	  helper->forward_page = pgbuf_fix (thread_p, &forward_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, fwd_condition);
	}
      if (helper->forward_page == NULL)
	{
	  /* Fix failed. */
	  if (fwd_condition == PGBUF_UNCONDITIONAL_LATCH)
	    {
	      /* Fix should have worked. */
	      ASSERT_ERROR_AND_SET (error_code);
	      vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d", VPID_AS_ARGS (&forward_vpid));
	      return error_code;
	    }
	  /* Conditional latch. Unfix home, and fix in reversed order. */

	  VACUUM_PERF_HEAP_TRACK_PREPARE (thread_p, helper);

	  /* Make sure all current changes on home are logged. */
	  vacuum_heap_page_log_and_reset (thread_p, helper, false, true);
	  assert (helper->home_page == NULL);

	  /* Fix pages in reversed order. */
	  /* Fix forward page. */
	  helper->forward_page =
	    pgbuf_fix (thread_p, &forward_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
	  if (helper->forward_page == NULL)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      vacuum_check_shutdown_interruption (thread_p, error_code);
	      vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d", VPID_AS_ARGS (&forward_vpid));
	      return error_code;
	    }
	  /* Fix home page. */
	  helper->home_page =
	    pgbuf_fix (thread_p, &helper->home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
	  if (helper->home_page == NULL)
	    {
	      ASSERT_ERROR_AND_SET (error_code);
	      vacuum_check_shutdown_interruption (thread_p, error_code);
	      vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d.", VPID_AS_ARGS (&forward_vpid));
	      return error_code;
	    }
	  /* Both pages fixed. */

	  /* While home has been unfixed, it is possible that current record was changed. It could be returned to home,
	   * link could be changed, or it could be vacuumed. Repeat getting record. */
	  goto retry_prepare;
	}
      assert (VPID_EQ (pgbuf_get_vpid_ptr (helper->forward_page), &forward_vpid));
      /* COPY (needed for UNDO logging) REC_NEWHOME record. */
      helper->record.data = PTR_ALIGN (helper->rec_buf, MAX_ALIGNMENT);
      helper->record.area_size = sizeof (helper->rec_buf);
      if (spage_get_record (thread_p, helper->forward_page, helper->forward_oid.slotid, &helper->record, COPY) !=
	  S_SUCCESS)
	{
	  assert_release (false);
	  return ER_FAILED;
	}

      /* Get MVCC header to check whether the record can be vacuumed. */
      error_code = or_mvcc_get_header (&helper->record, &helper->mvcc_header);
      if (error_code != NO_ERROR)
	{
	  assert_release (false);
	  return error_code;
	}

      /* Check whether the record needs REMOVE before looking up the OOS file. */
      helper->can_vacuum = mvcc_satisfies_vacuum (thread_p, &helper->mvcc_header, threshold_mvccid);
      if (helper->can_vacuum == VACUUM_RECORD_REMOVE && !oos_header_waited)
	{
	  error_code = vacuum_heap_prepare_oos_vfid (thread_p, helper, &oos_header_waited);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	  if (oos_header_waited)
	    {
	      goto retry_prepare;
	    }
	}
      return NO_ERROR;

    case REC_BIGONE:
      /* Required info: forward oid, forward page, MVCC header, HFID and overflow VFID. */

      if (helper->forward_page != NULL)
	{
	  /* Retry from REC_RELOCATION. This forward_page cannot be good for REC_BIGONE. */
	  pgbuf_unfix_and_init (thread_p, helper->forward_page);
	}

      assert (!HFID_IS_NULL (&helper->hfid));

      /* Overflow VFID is required to remove overflow pages. */
      if (VFID_ISNULL (&helper->overflow_vfid))
	{
	  if (heap_ovf_find_vfid (thread_p, &helper->hfid, &helper->overflow_vfid, false, PGBUF_CONDITIONAL_LATCH)
	      == NULL)
	    {
	      /* Failed conditional latch. Unfix heap page and try again using unconditional latch. */
	      VACUUM_PERF_HEAP_TRACK_PREPARE (thread_p, helper);

	      vacuum_heap_page_log_and_reset (thread_p, helper, false, true);

	      if (heap_ovf_find_vfid (thread_p, &helper->hfid, &helper->overflow_vfid, false, PGBUF_UNCONDITIONAL_LATCH)
		  == NULL || VFID_ISNULL (&helper->overflow_vfid))
		{
		  assert_release (false);
		  return ER_FAILED;
		}
	      helper->home_page =
		pgbuf_fix (thread_p, &helper->home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
	      if (helper->home_page == NULL)
		{
		  ASSERT_ERROR_AND_SET (error_code);
		  vacuum_check_shutdown_interruption (thread_p, error_code);
		  vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d.",
				       VPID_AS_ARGS (&helper->home_vpid));
		  return error_code;
		}
	      /* While home has been unfixed, it is possible that current record was changed. It could be vacuumed.
	       * Repeat getting record. */
	      goto retry_prepare;
	    }
	}
      assert (!VFID_ISNULL (&helper->overflow_vfid));
      assert (helper->home_page != NULL);

      /* Get forward OID. */
      helper->forward_recdes.data = helper->forward_area.data;
      helper->forward_recdes.area_size = sizeof (helper->forward_area.data);
      if (spage_get_record (thread_p, helper->home_page, helper->crt_slotid, &helper->forward_recdes, COPY) !=
	  S_SUCCESS)
	{
	  assert_release (false);
	  return ER_FAILED;
	}

      heap_fwd_record_get_oid (&helper->forward_recdes, &helper->forward_oid);

      /* Fix first overflow page (forward_page). */
      VPID_GET_FROM_OID (&forward_vpid, &helper->forward_oid);
      helper->forward_page =
	pgbuf_fix (thread_p, &forward_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
      if (helper->forward_page == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  vacuum_check_shutdown_interruption (thread_p, error_code);
	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d", VPID_AS_ARGS (&forward_vpid));
	  return error_code;
	}

      /* Read MVCC header from first overflow page. */
      error_code = heap_get_mvcc_rec_header_from_overflow (helper->forward_page, &helper->mvcc_header, NULL);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP,
			       "Failed to get MVCC header from overflow page %d|%d.", VPID_AS_ARGS (&forward_vpid));
	  return error_code;
	}
      helper->can_vacuum = mvcc_satisfies_vacuum (thread_p, &helper->mvcc_header, threshold_mvccid);
      break;

    case REC_HOME:
      /* Required info: record data and MVCC header. */

      if (helper->forward_page != NULL)
	{
	  /* Retry from REC_RELOCATION. This forward_page cannot be good for REC_HOME. */
	  pgbuf_unfix_and_init (thread_p, helper->forward_page);
	}

      helper->record.data = PTR_ALIGN (helper->rec_buf, MAX_ALIGNMENT);
      helper->record.area_size = sizeof (helper->rec_buf);

      /* Peek record. */
      if (spage_get_record (thread_p, helper->home_page, helper->crt_slotid, &helper->record, COPY) != S_SUCCESS)
	{
	  assert_release (false);
	  return ER_FAILED;
	}

      /* Get MVCC header to check whether the record can be vacuumed. */
      error_code = or_mvcc_get_header (&helper->record, &helper->mvcc_header);
      if (error_code != NO_ERROR)
	{
	  assert_release (false);
	  return ER_FAILED;
	}

      /* Check whether the record needs REMOVE before looking up the OOS file. */
      helper->can_vacuum = mvcc_satisfies_vacuum (thread_p, &helper->mvcc_header, threshold_mvccid);
      if (helper->can_vacuum == VACUUM_RECORD_REMOVE && !oos_header_waited)
	{
	  error_code = vacuum_heap_prepare_oos_vfid (thread_p, helper, &oos_header_waited);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	  if (oos_header_waited)
	    {
	      goto retry_prepare;
	    }
	}
      break;

    default:
      /* No information is required other than record type. */

      if (helper->forward_page != NULL)
	{
	  /* Retry from REC_RELOCATION. This forward_page cannot be good for vacuumed/deleted slot. */
	  pgbuf_unfix_and_init (thread_p, helper->forward_page);
	}
      break;
    }

  /* Assert forward page is fixed if and only if record type is either REC_RELOCATION or REC_BIGONE. */
  assert ((helper->record_type == REC_RELOCATION
	   || helper->record_type == REC_BIGONE) == (helper->forward_page != NULL));

  VACUUM_PERF_HEAP_TRACK_PREPARE (thread_p, helper);

  /* Success. */
  return NO_ERROR;
}

/*
 * vacuum_heap_prepare_oos_vfid () - Find the OOS file of the heap if the current record needs it.
 *
 * return		   : Error code. On a vacuum worker a failed lookup is ER_VACUUM_OOS_LOOKUP_DEFERRED, and no
 *			     heap page is fixed.
 * thread_p (in)	   : Thread entry.
 * helper (in/out)	   : Vacuum heap helper. Its record is a copy and stays valid while pages are released.
 * pages_released (out) : True if the heap pages were released and only the home page was fixed again. The caller
 *			  restarts from the slot, because the record may have changed.
 *
 * heap_alloc_new_pages latches the heap header before a heap page, and page latches have no deadlock detection. So
 * this function waits for the heap header only after it releases the heap pages.
 */
static int
vacuum_heap_prepare_oos_vfid (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper, bool * pages_released)
{
  int error_code = NO_ERROR;

  *pages_released = false;

  if (helper->oos_files_resolved || !heap_recdes_contains_oos (&helper->record))
    {
      return NO_ERROR;
    }

  if (!helper->oos_files_from_caller
      && !heap_oos_find_both_vfids_nowait (thread_p, &helper->hfid, &helper->oos_vfid, &helper->internal_lob_vfid))
    {
      VACUUM_PERF_HEAP_TRACK_PREPARE (thread_p, helper);

      if (helper->forward_page != NULL)
	{
	  pgbuf_unfix_and_init (thread_p, helper->forward_page);
	}
      vacuum_heap_page_log_and_reset (thread_p, helper, false, true);
      *pages_released = true;

      error_code = vacuum_oos_find_vfid_for_heap_record (thread_p, &helper->hfid, &helper->record, &helper->oos_vfid,
							 &helper->internal_lob_vfid);
      if (error_code != NO_ERROR)
	{
	  if (vacuum_is_thread_vacuum_worker (thread_p))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VACUUM_OOS_LOOKUP_DEFERRED, 6,
		      VFID_AS_ARGS (&helper->hfid.vfid), error_code, VPID_AS_ARGS (&helper->home_vpid),
		      helper->crt_slotid);
	      error_code = ER_VACUUM_OOS_LOOKUP_DEFERRED;
	    }
	  return error_code;
	}

      helper->home_page =
	pgbuf_fix (thread_p, &helper->home_vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
      if (helper->home_page == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  vacuum_check_shutdown_interruption (thread_p, error_code);
	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d.", VPID_AS_ARGS (&helper->home_vpid));
	  return error_code;
	}
    }

  helper->oos_files_resolved = !VFID_ISNULL (&helper->oos_vfid) || !VFID_ISNULL (&helper->internal_lob_vfid);
  if (!helper->oos_files_resolved)
    {
      vacuum_oos_report_missing_oos_file (&helper->hfid, &helper->record, helper->crt_slotid, helper->record_type);
    }
  return NO_ERROR;
}

/*
 * vacuum_heap_record_insid_and_prev_version () - Remove insert MVCCID and prev version lsa from record.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * helper (in)	 : Vacuum heap helper.
 */
static int
vacuum_heap_record_insid_and_prev_version (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper)
{
  RECDES *update_record;
  int error_code = NO_ERROR;
  char *start_p, *existing_data_p, *new_data_p;
  int repid_and_flag_bits = 0, mvcc_flags = 0;

  /* Assert expected arguments. */
  assert (helper != NULL);
  assert (helper->can_vacuum == VACUUM_RECORD_DELETE_INSID_PREV_VER);
  assert (MVCC_IS_HEADER_INSID_NOT_ALL_VISIBLE (&helper->mvcc_header));

  switch (helper->record_type)
    {
    case REC_RELOCATION:
      /* Remove insert MVCCID from REC_NEWHOME in forward_page. */

      /* Forward page and OID are required. */
      assert (helper->forward_page != NULL);
      assert (!OID_ISNULL (&helper->forward_oid));
      assert (helper->record.type == REC_NEWHOME);

      /* Remove insert MVCCID and prev version lsa. */
      update_record = &helper->record;
      start_p = update_record->data;
      repid_and_flag_bits = OR_GET_RECORD_REPID_AND_FLAGS (start_p);
      mvcc_flags = OR_GET_MVCC_FLAGS (start_p);

      /* Skip bytes up to insid_offset. */
      existing_data_p = start_p + mvcc_header_size_lookup[mvcc_flags];
      new_data_p = start_p + OR_MVCC_INSERT_ID_OFFSET;
      if (mvcc_flags & OR_MVCC_FLAG_VALID_DELID)
	{
	  /* Has MVCC DELID. */
	  if (mvcc_flags & OR_MVCC_FLAG_VALID_INSID)
	    {
	      /* Copy MVCC DELID over INSID (INSID is removed). */
	      memcpy (new_data_p, new_data_p + OR_MVCCID_SIZE, OR_MVCCID_SIZE);
	    }
	  /* Skip DELID. */
	  new_data_p += OR_MVCCID_SIZE;
	}

      /* Clear flag for valid insert MVCCID and prev version lsa. */
      repid_and_flag_bits &=
	~((OR_MVCC_FLAG_VALID_INSID | OR_MVCC_FLAG_VALID_PREV_VERSION) << OR_RECORD_FLAG_SHIFT_BITS);
      OR_PUT_INT (start_p, repid_and_flag_bits);

      /* Expect new_data_p != existing_data_p in most of the cases. */
      assert (existing_data_p >= new_data_p);
      memmove (new_data_p, existing_data_p, update_record->length - CAST_BUFLEN (existing_data_p - start_p));
      update_record->length -= CAST_BUFLEN (existing_data_p - new_data_p);
      assert (update_record->length > 0);

      /* Update record in page. */
      if (spage_update (thread_p, helper->forward_page, helper->forward_oid.slotid, update_record) != SP_SUCCESS)
	{
	  assert_release (false);
	  return ER_FAILED;
	}

      /* feed the forward page now: the end of the visit feeds only the home page */
      assert (!HFID_IS_NULL (&helper->hfid));
      heap_bestspace_feedback (thread_p, &helper->hfid, helper->forward_page);

      /* Since forward page was vacuumed, log it immediately. Then unfix forward page. */
      vacuum_log_vacuum_heap_page (thread_p, helper->forward_page, 1, &helper->forward_oid.slotid, &helper->can_vacuum,
				   helper->reusable, false);
      pgbuf_set_dirty (thread_p, helper->forward_page, FREE);
      helper->forward_page = NULL;

      perfmon_inc_stat (thread_p, PSTAT_HEAP_REL_VACUUMS);
      break;

    case REC_BIGONE:
      /* First overflow page is required. */
      assert (helper->forward_page != NULL);
      assert (!RECORD_HEADER_HAS_OOS (&helper->mvcc_header));

      /* Replace current insert MVCCID with MVCCID_ALL_VISIBLE. Header must remain the same size. */
      MVCC_SET_INSID (&helper->mvcc_header, MVCCID_ALL_VISIBLE);
      LSA_SET_NULL (&helper->mvcc_header.prev_version_lsa);
      error_code = heap_set_mvcc_rec_header_on_overflow (helper->forward_page, &helper->mvcc_header);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  vacuum_er_log_error (VACUUM_ER_LOG_HEAP,
			       "set mvcc header (flag=%d, repid=%d, chn=%d, insid=%llu, "
			       "delid=%llu, forward object %d|%d|%d with record of type=%d and size=%d",
			       (int) MVCC_GET_FLAG (&helper->mvcc_header), (int) MVCC_GET_REPID (&helper->mvcc_header),
			       MVCC_GET_CHN (&helper->mvcc_header),
			       (unsigned long long) MVCC_GET_INSID (&helper->mvcc_header),
			       (unsigned long long) MVCC_GET_DELID (&helper->mvcc_header), helper->home_vpid.volid,
			       helper->home_vpid.pageid, helper->crt_slotid, REC_BIGONE, helper->record.length);
	  return error_code;
	}
      /* Log changes and unfix first overflow page. */
      vacuum_log_remove_ovf_insid (thread_p, helper->forward_page);
      pgbuf_set_dirty (thread_p, helper->forward_page, FREE);
      helper->forward_page = NULL;

      perfmon_inc_stat (thread_p, PSTAT_HEAP_BIG_VACUUMS);
      break;

    case REC_HOME:
      /* Remove insert MVCCID and prev version lsa. */

      assert (helper->record.type == REC_HOME);
      update_record = &helper->record;
      start_p = update_record->data;
      repid_and_flag_bits = OR_GET_RECORD_REPID_AND_FLAGS (start_p);
      mvcc_flags = OR_GET_MVCC_FLAGS (start_p);

      /* Skip bytes up to insid_offset */
      existing_data_p = start_p + mvcc_header_size_lookup[mvcc_flags];
      new_data_p = start_p + OR_MVCC_INSERT_ID_OFFSET;
      if (mvcc_flags & OR_MVCC_FLAG_VALID_DELID)
	{
	  /* Has MVCC DELID. */
	  if (mvcc_flags & OR_MVCC_FLAG_VALID_INSID)
	    {
	      /* Copy MVCC DELID over INSID (INSID is removed). */
	      memcpy (new_data_p, new_data_p + OR_MVCCID_SIZE, OR_MVCCID_SIZE);
	    }
	  /* Skip DELID. */
	  new_data_p += OR_MVCCID_SIZE;
	}

      /* Clear flag for valid insert MVCCID and prev version lsa. */
      repid_and_flag_bits &=
	~((OR_MVCC_FLAG_VALID_INSID | OR_MVCC_FLAG_VALID_PREV_VERSION) << OR_RECORD_FLAG_SHIFT_BITS);
      OR_PUT_INT (start_p, repid_and_flag_bits);

      /* Expect new_data_p != existing_data_p in most of the cases. */
      assert (existing_data_p >= new_data_p);
      memmove (new_data_p, existing_data_p, update_record->length - CAST_BUFLEN (existing_data_p - start_p));
      update_record->length -= CAST_BUFLEN (existing_data_p - new_data_p);
      assert (update_record->length > 0);

      if (spage_update (thread_p, helper->home_page, helper->crt_slotid, update_record) != SP_SUCCESS)
	{
	  assert_release (false);
	  return ER_FAILED;
	}
      /* Collect vacuum data to be logged later. */
      helper->slots[helper->n_bulk_vacuumed] = helper->crt_slotid;
      helper->results[helper->n_bulk_vacuumed] = VACUUM_RECORD_DELETE_INSID_PREV_VER;
      helper->n_bulk_vacuumed++;

      perfmon_inc_stat (thread_p, PSTAT_HEAP_HOME_VACUUMS);
      break;

    default:
      /* Should not be here. */
      assert_release (false);
      return ER_FAILED;
    }

  helper->n_vacuumed++;

  perfmon_inc_stat (thread_p, PSTAT_HEAP_INSID_VACUUMS);

  /* Success. */
  return NO_ERROR;
}

/*
 * vacuum_heap_record () - Vacuum heap record.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * helper (in)	 : Vacuum heap helper.
 */
static int
vacuum_heap_record (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper)
{
  /* Assert expected arguments. */
  assert (helper != NULL);
  assert (helper->can_vacuum == VACUUM_RECORD_REMOVE);
  assert (helper->home_page != NULL);
  assert (MVCC_IS_HEADER_DELID_VALID (&helper->mvcc_header));

  /* Does removing this record touch more than the home page?  Two independent axes decide:
   *
   *   body footprint (record_type)       OOS footprint (heap_recdes_contains_oos)
   *   ----------------------------       ----------------------------------------
   *   REC_HOME       : home only  (1)    no OOS  : 0 extra pages
   *   REC_RELOCATION : home + fwd  (2)   has OOS : N OOS pages (N>=1; multi-chunk -> more)
   *   REC_BIGONE     : home + ovf  (>1)
   *
   *   total footprint = body + OOS  ==>  a sysop is needed iff it crosses the home page (total > 1):
   *
   *     record_type     OOS?   pages touched          path
   *     -----------     ----   -------------          ---------------------------------
   *     REC_HOME        no     home only              bulk log, NO sysop
   *     REC_HOME        yes    home + OOS pages       one sysop   (this is `has_oos`)
   *     REC_RELOCATION  any    home + fwd (+ OOS)     one sysop
   *     REC_BIGONE      n/a    home + ovf chain       one sysop   (OOS must not coexist; abort below)
   *
   * The sysop bundles every per-page log record of a multi-page removal into one atomic unit, so a crash
   * cannot leave it half-done (heap slot vacuumed but its OOS chunks still referenced, or vice versa).
   * Single-page REC_HOME needs no sysop: its single log record is already atomic, so it rides the bulk
   * path.  record_type alone is only a proxy for the footprint -- OOS is the orthogonal axis that can push
   * an otherwise single-page REC_HOME into the sysop path. */
  bool has_oos = ((!VFID_ISNULL (&helper->oos_vfid) || !VFID_ISNULL (&helper->internal_lob_vfid))
		  && (helper->record_type == REC_HOME || helper->record_type == REC_RELOCATION)
		  && heap_recdes_contains_oos (&helper->record));

  if (helper->record_type == REC_RELOCATION || helper->record_type == REC_BIGONE || has_oos)
    {
      /* Multi-page operations (rel/big/oos) are performed as a single operation: flush all existing
       * vacuumed slots before starting a system op for current record */
      vacuum_heap_page_log_and_reset (thread_p, helper, false, false);
      log_sysop_start (thread_p);
    }
  else
    {
      assert (helper->record_type == REC_HOME);
      /* Collect home page changes. */
      helper->slots[helper->n_bulk_vacuumed] = helper->crt_slotid;
      helper->results[helper->n_bulk_vacuumed] = VACUUM_RECORD_REMOVE;
    }

  /* Vacuum REC_HOME/REC_RELOCATION/REC_BIGONE */
  spage_vacuum_slot (thread_p, helper->home_page, helper->crt_slotid, helper->reusable);

  if (helper->reusable)
    {
      perfmon_inc_stat (thread_p, PSTAT_HEAP_REMOVE_VACUUMS);
    }

  if (helper->record_type != REC_HOME)
    {
      /* We try to keep the same amount of pgbuf_set_dirty and logged changes; Changes on REC_HOME records are logged
       * in bulk and page is set dirty along with that log record */
      pgbuf_set_dirty (thread_p, helper->home_page, DONT_FREE);
    }

  switch (helper->record_type)
    {
    case REC_RELOCATION:
      /* Remove REC_NEWHOME. */
      assert (helper->forward_page != NULL);
      assert (!OID_ISNULL (&helper->forward_oid));
      assert (!HFID_IS_NULL (&helper->hfid));
      assert (!OID_ISNULL (&helper->forward_oid));

      VACUUM_PERF_HEAP_TRACK_EXECUTE (thread_p, helper);

      vacuum_log_redoundo_vacuum_record (thread_p, helper->home_page, helper->crt_slotid, &helper->forward_recdes,
					 helper->reusable);

      VACUUM_PERF_HEAP_TRACK_LOGGING (thread_p, helper);

      spage_vacuum_slot (thread_p, helper->forward_page, helper->forward_oid.slotid, true);

      heap_bestspace_feedback (thread_p, &helper->hfid, helper->forward_page);

      VACUUM_PERF_HEAP_TRACK_EXECUTE (thread_p, helper);

      /* Log changes in forward page immediately. */
      vacuum_log_redoundo_vacuum_record (thread_p, helper->forward_page, helper->forward_oid.slotid, &helper->record,
					 true);

      /* Keep the forward page fixed until no abort can roll the sysop back (LOG_SYSOP_START_POSTPONE). Until then, an
       * abort puts REC_NEWHOME back into the vacuumed slot, so no other transaction may reuse the slot; a restart undo
       * before that record is durable also undoes every later change to the slot, which WAL keeps off the disk. */
      pgbuf_set_dirty (thread_p, helper->forward_page, DONT_FREE);

      /* Record the OOS chains (if any) as a reclaim intent of this sysop; its commit reclaims them. */
      if (has_oos)
	{
	  OID owner_oid = { helper->home_vpid.pageid, helper->crt_slotid, helper->home_vpid.volid };
	  int oos_err = vacuum_heap_oos_log_reclaim_intent (thread_p, &helper->oos_vfid, &helper->record, &owner_oid,
							    &helper->internal_lob_vfid);
	  if (oos_err != NO_ERROR)
	    {
	      /* The caller unfixes the forward page. */
	      log_sysop_abort (thread_p);
	      return oos_err;
	    }
	}

      /* report the home page now, with the slots logged before the system operation, while it is still latched: the
       * OOS commit below releases the page before it returns, and in SA mode the commit can run a checkpoint, which
       * flushes the page and writes the map */
      heap_bestspace_feedback (thread_p, &helper->hfid, helper->home_page);

      if (has_oos)
	{
	  /* releases the home and forward pages before the reclaim runs, then fixes the home page again */
	  int error_code = vacuum_heap_commit_oos_sysop (thread_p, helper);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	}
      else
	{
	  log_sysop_commit (thread_p);
	  pgbuf_unfix_and_init (thread_p, helper->forward_page);
	}

      VACUUM_PERF_HEAP_TRACK_LOGGING (thread_p, helper);

      perfmon_inc_stat (thread_p, PSTAT_HEAP_REL_VACUUMS);
      break;

    case REC_BIGONE:
      assert (helper->forward_page != NULL);
      /* Overflow first page is required. */
      assert (!VFID_ISNULL (&helper->overflow_vfid));
      assert (!RECORD_HEADER_HAS_OOS (&helper->mvcc_header));

      VACUUM_PERF_HEAP_TRACK_EXECUTE (thread_p, helper);

      vacuum_log_redoundo_vacuum_record (thread_p, helper->home_page, helper->crt_slotid, &helper->forward_recdes,
					 helper->reusable);

      VACUUM_PERF_HEAP_TRACK_LOGGING (thread_p, helper);

      /* Unfix first overflow page. */
      pgbuf_unfix_and_init (thread_p, helper->forward_page);

      if (heap_ovf_delete (thread_p, &helper->hfid, &helper->forward_oid, &helper->overflow_vfid) == NULL)
	{
	  /* Failed to delete. */
	  assert_release (false);
	  log_sysop_abort (thread_p);
	  return ER_FAILED;
	}

      VACUUM_PERF_HEAP_TRACK_EXECUTE (thread_p, helper);

      /* as for REC_RELOCATION above */
      heap_bestspace_feedback (thread_p, &helper->hfid, helper->home_page);

      log_sysop_commit (thread_p);

      VACUUM_PERF_HEAP_TRACK_LOGGING (thread_p, helper);

      perfmon_inc_stat (thread_p, PSTAT_HEAP_BIG_VACUUMS);
      break;

    case REC_HOME:
      if (has_oos)
	{
	  /* OOS-bearing REC_HOME: the heap-slot removal log and the OOS reclaim intent must share the one
	   * sysop opened above. Its commit reclaims the chains with redo-only deletes; its abort discards the
	   * intent and undoes the slot removal, so no chunk delete is ever undone (ADR-0008, CBRD-27781). The
	   * bulk path would split them across sysop boundaries. The slot was already cleared via
	   * spage_vacuum_slot; commit (or abort on failure) that sysop here, mirroring the REC_RELOCATION/REC_BIGONE
	   * cases. */
	  pgbuf_set_dirty (thread_p, helper->home_page, DONT_FREE);
	  vacuum_log_redoundo_vacuum_record (thread_p, helper->home_page, helper->crt_slotid, &helper->record,
					     helper->reusable);

	  OID owner_oid = { helper->home_vpid.pageid, helper->crt_slotid, helper->home_vpid.volid };
	  int oos_err = vacuum_heap_oos_log_reclaim_intent (thread_p, &helper->oos_vfid, &helper->record, &owner_oid,
							    &helper->internal_lob_vfid);
	  if (oos_err != NO_ERROR)
	    {
	      log_sysop_abort (thread_p);
	      return oos_err;
	    }

	  /* as for REC_RELOCATION above */
	  heap_bestspace_feedback (thread_p, &helper->hfid, helper->home_page);

	  int error_code = vacuum_heap_commit_oos_sysop (thread_p, helper);
	  if (error_code != NO_ERROR)
	    {
	      return error_code;
	    }
	}
      else
	{
	  helper->n_bulk_vacuumed++;
	}

      perfmon_inc_stat (thread_p, PSTAT_HEAP_HOME_VACUUMS);
      break;

    default:
      /* Unexpected. */
      assert_release (false);
      return ER_FAILED;
    }

  if (has_oos)
    {
      /* vacuum_heap_commit_oos_sysop released the home page and fixed it again. Count the records again from zero:
       * another vacuum worker may have finished the page meanwhile (HEAP_PAGE_VACUUM_NONE), and the page vacuum status
       * that vacuum_heap_page reads next then belongs to a page in which this worker has vacuumed nothing. */
      helper->n_vacuumed = 0;
    }
  else
    {
      helper->n_vacuumed++;
    }

  assert (helper->forward_page == NULL);

  VACUUM_PERF_HEAP_TRACK_EXECUTE (thread_p, helper);

  return NO_ERROR;
}

/*
 * vacuum_heap_release_record_pages () - Unfix the heap pages of the record being removed (LOG_SYSOP_RELEASE_FUNC).
 *
 * return	   : Void.
 * thread_p (in)   : Thread entry.
 * helper_arg (in) : Vacuum heap helper.
 */
static void
vacuum_heap_release_record_pages (THREAD_ENTRY * thread_p, void *helper_arg)
{
  VACUUM_HEAP_HELPER *helper = (VACUUM_HEAP_HELPER *) helper_arg;

  if (helper->forward_page != NULL)
    {
      pgbuf_unfix_and_init (thread_p, helper->forward_page);
    }
  if (helper->home_page != NULL)
    {
      pgbuf_unfix_and_init (thread_p, helper->home_page);
    }
}

/*
 * vacuum_heap_commit_oos_sysop () - Commit the sysop that removed a record with OOS values, and fix the home page
 *				     again.
 *
 * return		       : Error code. On error the home page is not fixed, but the removal is final: the sysop
 *				 committed before the home page is fixed again.
 * thread_p (in)	       : Thread entry.
 * helper (in)		       : Vacuum heap helper. Its home page, and its forward page if any, are fixed on entry; on
 *				 return the forward page is not fixed, and the home page is fixed unless an error occurred
 *				 or the page was deallocated meanwhile.
 *
 * The commit runs the reclaim postpone, which deletes every chunk of the record's OOS chains. The heap pages are
 * released before it runs, as soon as LOG_SYSOP_START_POSTPONE is appended: until then an abort would write the
 * removed slots back, so no other transaction may take them (CBRD-27858). After it no abort follows, and a restart undo
 * before the record is durable also loses every later change to those slots, because WAL orders such a change after
 * the record. Holding the pages through the reclaim would make every transaction that needs them wait for it,
 * and when the home page is the heap header page, that includes every INSERT that allocates a heap page or
 * synchronizes the best space (CBRD-28022).
 */
static int
vacuum_heap_commit_oos_sysop (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper)
{
  int error_code = NO_ERROR;

  assert (helper->home_page != NULL);

  log_sysop_commit_and_release (thread_p, vacuum_heap_release_record_pages, helper);
  assert (helper->home_page == NULL && helper->forward_page == NULL);

  /* The next records of the page, and the page vacuum status, need the home page. While it was released, another
   * vacuum worker may have removed it from the heap, if the removal emptied it: this worker reruns an interrupted
   * block and the other one runs the block that deleted the record (heap_remove_page_on_vacuum). */
  error_code = pgbuf_fix_if_not_deallocated (thread_p, &helper->home_vpid, PGBUF_LATCH_WRITE,
					     PGBUF_UNCONDITIONAL_LATCH, &helper->home_page);
  if (error_code != NO_ERROR)
    {
      vacuum_er_log_error (VACUUM_ER_LOG_HEAP, "Failed to fix page %d|%d.", VPID_AS_ARGS (&helper->home_vpid));
      return error_code;
    }
  if (helper->home_page != NULL && pgbuf_get_page_ptype (thread_p, helper->home_page) != PAGE_HEAP)
    {
      /* deallocated and reused as a page of another type */
      pgbuf_unfix_and_init (thread_p, helper->home_page);
    }
  if (helper->home_page == NULL)
    {
      vacuum_er_log_warning (VACUUM_ER_LOG_HEAP, "Heap page %d|%d was deallocated while its OOS reclaim ran.",
			     VPID_AS_ARGS (&helper->home_vpid));
    }

  return NO_ERROR;
}

/*
 * vacuum_heap_get_hfid () - Get heap file identifier.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * helper (in)	 : Vacuum heap helper.
 * vfid (in)     : file identifier
 */
static int
vacuum_heap_get_hfid_and_file_type (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper, const VFID * vfid)
{
  int error_code = NO_ERROR;	/* Error code. */
  OID class_oid = OID_INITIALIZER;	/* Class OID. */
  FILE_DESCRIPTORS file_descriptor;
  FILE_TYPE ftype;

  assert (helper != NULL);
  assert (helper->home_page != NULL);
  assert (vfid != NULL && !VFID_ISNULL (vfid));

  /* Get class OID from heap page. */
  error_code = heap_get_class_oid_from_page (thread_p, helper->home_page, &class_oid);
  if (error_code != NO_ERROR)
    {
      vacuum_er_log_error (VACUUM_ER_LOG_HEAP,
			   "Failed to obtain class_oid from heap page %d|%d.",
			   PGBUF_PAGE_VPID_AS_ARGS (helper->home_page));

      assert_release (false);
      return error_code;
    }
  assert (!OID_ISNULL (&class_oid));

  /* Get HFID for class OID. */
  error_code = file_descriptor_get (thread_p, vfid, &file_descriptor);
  if (error_code != NO_ERROR)
    {
      assert_release (false);
    }
  else
    {
      helper->hfid = file_descriptor.heap.hfid;
      error_code = file_get_type (thread_p, vfid, &ftype);
      if (error_code != NO_ERROR)
	{
	  assert_release (false);
	}
    }
  if (error_code != NO_ERROR)
    {
      vacuum_er_log_error (VACUUM_ER_LOG_HEAP,
			   "Failed to obtain heap file identifier for class %d|%d|%d)", OID_AS_ARGS (&class_oid));

      assert_release (false);
      return error_code;
    }
  if (HFID_IS_NULL (&helper->hfid) || (ftype != FILE_HEAP && ftype != FILE_HEAP_REUSE_SLOTS))
    {
      vacuum_er_log_error (VACUUM_ER_LOG_HEAP,
			   "Invalid hfid (%d, %d|%d) or ftype = %s ", HFID_AS_ARGS (&helper->hfid),
			   file_type_to_string (ftype));
      assert_release (false);
      return ER_FAILED;
    }

  /* reusable */
  helper->reusable = ftype == FILE_HEAP_REUSE_SLOTS;

  /* Success. */
  return NO_ERROR;
}

/*
 * vacuum_heap_page_log_and_reset () - Logs the vacuumed slots from page and reset page pointer and number of
 *				       vacuumed slots.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 * helper (in)	 : Vacuum heap helper.
 * update_best_space_stat (in)	 : The visit of the page ends here.
 * unlatch_page (in) : Release the page latch.
 *
 * Note: the slots logged here are reported to the bestspace map when the visit ends or the latch is released. A call
 *	 that keeps the latch comes right before a removal in a system operation (REC_RELOCATION, REC_BIGONE, or a
 *	 REC_HOME with OOS values), which reports the page before its system operation commits. The other changes of
 *	 the home page are reported when they are logged.
 */
static void
vacuum_heap_page_log_and_reset (THREAD_ENTRY * thread_p, VACUUM_HEAP_HELPER * helper, bool update_best_space_stat,
				bool unlatch_page)
{
  assert (helper != NULL);
  assert (helper->home_page != NULL);

  if (helper->n_bulk_vacuumed == 0)
    {
      /* No logging is required. */
      if (unlatch_page == true)
	{
	  pgbuf_unfix_and_init (thread_p, helper->home_page);
	}
      return;
    }

  if (spage_need_compact (thread_p, helper->home_page) == true)
    {
      /* Compact page data */
      spage_compact (thread_p, helper->home_page);
    }

  /* Update statistics only for home pages; We assume that fwd pages (from relocated records) are home pages for other
   * OIDs and their statistics are updated in that context */
  if (update_best_space_stat == true || unlatch_page == true)
    {
      assert (!HFID_IS_NULL (&helper->hfid));
      heap_bestspace_feedback (thread_p, &helper->hfid, helper->home_page);
    }

  VACUUM_PERF_HEAP_TRACK_EXECUTE (thread_p, helper);

  /* Log vacuumed slots */
  vacuum_log_vacuum_heap_page (thread_p, helper->home_page, helper->n_bulk_vacuumed, helper->slots, helper->results,
			       helper->reusable, false);

  /* Mark page as dirty and unfix */
  pgbuf_set_dirty (thread_p, helper->home_page, DONT_FREE);
  if (unlatch_page == true)
    {
      pgbuf_unfix_and_init (thread_p, helper->home_page);
    }

  /* Reset the number of vacuumed slots */
  helper->n_bulk_vacuumed = 0;

  VACUUM_PERF_HEAP_TRACK_LOGGING (thread_p, helper);
}


/*
 * vacuum_log_vacuum_heap_page () - Log removing OID's from heap page.
 *
 * return	      : Error code.
 * thread_p (in)      : Thread entry.
 * page_p (in)	      : Page pointer.
 * n_slots (in)	      : OID count in slots.
 * slots (in/out)     : Array of slots removed from heap page.
 * results (in)	      : Satisfies vacuum result.
 * reusable (in)      :
 *
 * NOTE: Some values in slots array are modified and set to negative values.
 */
static void
vacuum_log_vacuum_heap_page (THREAD_ENTRY * thread_p, PAGE_PTR page_p, int n_slots, PGSLOTID * slots,
			     MVCC_SATISFIES_VACUUM_RESULT * results, bool reusable, bool all_vacuumed)
{
  LOG_DATA_ADDR addr;
  int packed_size = 0, i = 0;
  char *ptr = NULL, *buffer_p = NULL;
  char buffer[MAX_SLOTS_IN_PAGE * (sizeof (PGSLOTID) + 2 * OR_OID_SIZE) + (MAX_ALIGNMENT * 2)];

  assert (n_slots >= 0 && n_slots <= ((SPAGE_HEADER *) page_p)->num_slots);
  assert (n_slots > 0 || all_vacuumed);

  /* Initialize log data. */
  addr.offset = n_slots;	/* Save number of slots in offset. */
  addr.pgptr = page_p;
  addr.vfid = NULL;

  /* Compute recovery data size */

  /* slots & results */
  packed_size += n_slots * sizeof (PGSLOTID);

  if (reusable)
    {
      addr.offset |= VACUUM_LOG_VACUUM_HEAP_REUSABLE;
    }

  if (all_vacuumed)
    {
      addr.offset |= VACUUM_LOG_VACUUM_HEAP_ALL_VACUUMED;
    }

  assert (packed_size <= (int) sizeof (buffer));

  buffer_p = PTR_ALIGN (buffer, MAX_ALIGNMENT);
  ptr = buffer_p;

  if (n_slots > 0)
    {
      /* Pack slot ID's and results */
      for (i = 0; i < n_slots; i++)
	{
	  assert (results[i] == VACUUM_RECORD_DELETE_INSID_PREV_VER || results[i] == VACUUM_RECORD_REMOVE);

	  assert (slots[i] > 0);

	  if (results[i] == VACUUM_RECORD_REMOVE)
	    {
	      /* Use negative slot ID to mark that object has been completely removed. */
	      slots[i] = -slots[i];
	    }
	}
      memcpy (ptr, slots, n_slots * sizeof (PGSLOTID));
      ptr += n_slots * sizeof (PGSLOTID);
    }

  assert ((ptr - buffer_p) == packed_size);

  /* Append new redo log rebuild_record */
  log_append_redo_data (thread_p, RVVAC_HEAP_PAGE_VACUUM, &addr, packed_size, buffer_p);
}

/*
 * vacuum_rv_redo_vacuum_heap_page () - Redo vacuum remove oids from heap page.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery structure.
 */
int
vacuum_rv_redo_vacuum_heap_page (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  int i = 0;
  INT16 n_slots;
  PGSLOTID *slotids = NULL;
  PAGE_PTR page_p = NULL;
  RECDES rebuild_record, peek_record;
  int old_header_size, new_header_size;
  MVCC_REC_HEADER rec_header;
  char *ptr = NULL;
  char data_buf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
  bool reusable;
  bool all_vacuumed;

  page_p = rcv->pgptr;

  ptr = (char *) rcv->data;

  /* Get n_slots and flags */
  n_slots = (rcv->offset & (~VACUUM_LOG_VACUUM_HEAP_MASK));
  reusable = (rcv->offset & VACUUM_LOG_VACUUM_HEAP_REUSABLE) != 0;
  all_vacuumed = (rcv->offset & VACUUM_LOG_VACUUM_HEAP_ALL_VACUUMED) != 0;

  assert (n_slots < ((SPAGE_HEADER *) page_p)->num_slots);

  if (all_vacuumed)
    {
      vacuum_er_log (VACUUM_ER_LOG_HEAP | VACUUM_ER_LOG_RECOVERY,
		     "Change vacuum status for heap page %d|%d, lsa=%lld|%d, from once to none.",
		     PGBUF_PAGE_STATE_ARGS (rcv->pgptr));
    }

  if (n_slots == 0)
    {
      /* No slots have been vacuumed, but header must be changed from one vacuum required to no vacuum required. */
      assert (all_vacuumed);

      if (all_vacuumed)
	{
	  heap_page_set_vacuum_status_none (thread_p, rcv->pgptr);
	}

      pgbuf_set_dirty (thread_p, page_p, DONT_FREE);

      return NO_ERROR;
    }

  /* Get slot ID's and result types */
  slotids = (PGSLOTID *) ptr;
  ptr += n_slots * sizeof (PGSLOTID);

  /* Safeguard for correct unpacking of recovery data */
  assert (ptr == rcv->data + rcv->length);

  /* Initialize rebuild_record for deleting INSERT MVCCID's */
  rebuild_record.area_size = IO_MAX_PAGE_SIZE;
  rebuild_record.data = PTR_ALIGN (data_buf, MAX_ALIGNMENT);

  /* Vacuum slots */
  for (i = 0; i < n_slots; i++)
    {
      if (slotids[i] < 0)
	{
	  /* Record was removed completely */
	  slotids[i] = -slotids[i];
	  spage_vacuum_slot (thread_p, page_p, slotids[i], reusable);
	}
      else
	{
	  /* Only insert MVCCID has been removed */
	  if (spage_get_record (thread_p, rcv->pgptr, slotids[i], &peek_record, PEEK) != S_SUCCESS)
	    {
	      vacuum_er_log_error (VACUUM_ER_LOG_HEAP | VACUUM_ER_LOG_RECOVERY, "Failed to get record at %d|%d|%d",
				   PGBUF_PAGE_VPID_AS_ARGS (rcv->pgptr), slotids[i]);
	      assert_release (false);
	      return ER_FAILED;
	    }

	  if (peek_record.type != REC_HOME && peek_record.type != REC_NEWHOME)
	    {
	      /* Unexpected */
	      assert_release (false);
	      return ER_FAILED;
	    }

	  /* Remove insert MVCCID */
	  or_mvcc_get_header (&peek_record, &rec_header);
	  old_header_size = mvcc_header_size_lookup[MVCC_GET_FLAG (&rec_header) & OR_RECORD_MVCC_FLAG_MASK];
	  /* Clear insert MVCCID. */
	  MVCC_CLEAR_FLAG_BITS (&rec_header, OR_MVCC_FLAG_VALID_INSID);
	  /* Clear previous version. */
	  MVCC_CLEAR_FLAG_BITS (&rec_header, OR_MVCC_FLAG_VALID_PREV_VERSION);
	  new_header_size = mvcc_header_size_lookup[MVCC_GET_FLAG (&rec_header) & OR_RECORD_MVCC_FLAG_MASK];

	  /* Rebuild record */
	  rebuild_record.type = peek_record.type;
	  rebuild_record.length = peek_record.length;
	  memcpy (rebuild_record.data, peek_record.data, peek_record.length);

	  /* Set new header */
	  or_mvcc_set_header (&rebuild_record, &rec_header);
	  /* Copy record data */
	  memcpy (rebuild_record.data + new_header_size, peek_record.data + old_header_size,
		  peek_record.length - old_header_size);

	  if (spage_update (thread_p, rcv->pgptr, slotids[i], &rebuild_record) != SP_SUCCESS)
	    {
	      assert_release (false);
	      return ER_FAILED;
	    }
	}
    }

  if (spage_need_compact (thread_p, rcv->pgptr) == true)
    {
      (void) spage_compact (thread_p, rcv->pgptr);
    }

  if (all_vacuumed)
    {
      heap_page_set_vacuum_status_none (thread_p, rcv->pgptr);
    }

  pgbuf_set_dirty (thread_p, page_p, DONT_FREE);

  return NO_ERROR;
}

/*
 * vacuum_log_remove_ovf_insid () - Log removing insert MVCCID from big record.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 * ovfpage (in)  : Big record first overflow page.
 */
static void
vacuum_log_remove_ovf_insid (THREAD_ENTRY * thread_p, PAGE_PTR ovfpage)
{
  log_append_redo_data2 (thread_p, RVVAC_REMOVE_OVF_INSID, NULL, ovfpage, 0, 0, NULL);
}

/*
 * vacuum_rv_redo_remove_ovf_insid () - Redo removing insert MVCCID from big record.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_redo_remove_ovf_insid (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  MVCC_REC_HEADER rec_header;
  int error = NO_ERROR;

  error = heap_get_mvcc_rec_header_from_overflow (rcv->pgptr, &rec_header, NULL);
  if (error != NO_ERROR)
    {
      return error;
    }

  MVCC_SET_INSID (&rec_header, MVCCID_ALL_VISIBLE);
  LSA_SET_NULL (&rec_header.prev_version_lsa);

  error = heap_set_mvcc_rec_header_on_overflow (rcv->pgptr, &rec_header);
  if (error != NO_ERROR)
    {
      return error;
    }

  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);

  return NO_ERROR;
}

/*
 * vacuum_produce_log_block_data () - After logging a block of log data, useful information for vacuum is passed by log
 *				      manager and should be saved in lock-free buffer.
 *
 * return	      : Void.
 * thread_p (in)      : Thread entry.
 * start_lsa (in)     : Log block starting LSA.
 * oldest_mvccid (in) : Log block oldest MVCCID.
 * newest_mvccid (in) : Log block newest MVCCID.
 */
void
vacuum_produce_log_block_data (THREAD_ENTRY * thread_p)
{
  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      return;
    }
  assert (log_Gl.hdr.does_block_need_vacuum == true);
  // *INDENT-OFF*
  VACUUM_DATA_ENTRY block_data { log_Gl.hdr };
  // *INDENT-ON*

  if (vacuum_Block_data_buffer == NULL)
    {
      assert (false);
      log_Gl.hdr.does_block_need_vacuum = false;
      log_Gl.hdr.newest_block_mvccid = MVCCID_NULL;
      return;
    }

  vacuum_er_log (VACUUM_ER_LOG_LOGGING | VACUUM_ER_LOG_VACUUM_DATA,
		 "vacuum_produce_log_block_data: blockid=(%lld) start_lsa=(%lld, %d) old_mvccid=(%llu) "
		 "new_mvccid=(%llu)", (long long) block_data.blockid, LSA_AS_ARGS (&block_data.start_lsa),
		 (unsigned long long int) block_data.oldest_visible_mvccid,
		 (unsigned long long int) block_data.newest_mvccid);

  /* Push new block into block data buffer */
  if (!vacuum_Block_data_buffer->produce (block_data))
    {
      /* No memory to keep the block. Leave it in the log header (see vacuum_Handoff_stopped_blockid). Do not report it
       * here: er_set may allocate memory, and the caller holds log_Gl.prior_info.prior_lsa_mutex. */
      VACUUM_LOG_BLOCKID not_stopped = VACUUM_NULL_LOG_BLOCKID;
      (void) vacuum_Handoff_stopped_blockid.compare_exchange_strong (not_stopped, block_data.blockid);
      return;
    }

  // reset info for next block
  log_Gl.hdr.does_block_need_vacuum = false;
  log_Gl.hdr.newest_block_mvccid = MVCCID_NULL;

  perfmon_add_stat (thread_p, PSTAT_VAC_NUM_TO_VACUUM_LOG_PAGES, vacuum_Data.log_block_npages);
}

static void
vacuum_data_load_first_and_last_page (THREAD_ENTRY * thread_p)
{
  if (vacuum_Data.is_loaded)
    {
      return;
    }
  assert (vacuum_Data.first_page == NULL && vacuum_Data.last_page == NULL);
  vacuum_Data.first_page = vacuum_fix_data_page (thread_p, &vacuum_Data_load.vpid_first);
  if (vacuum_Data.first_page == NULL)
    {
      assert_release (false);
      return;
    }
  if (VPID_EQ (&vacuum_Data_load.vpid_first, &vacuum_Data_load.vpid_last))
    {
      vacuum_Data.last_page = vacuum_Data.first_page;
    }
  else
    {
      vacuum_Data.last_page = vacuum_fix_data_page (thread_p, &vacuum_Data_load.vpid_last);
      if (vacuum_Data.last_page == NULL)
	{
	  vacuum_unfix_first_and_last_data_page (thread_p);
	  assert_release (false);
	  return;
	}
    }
  vacuum_Data.is_loaded = true;
}

static void
vacuum_data_unload_first_and_last_page (THREAD_ENTRY * thread_p)
{
  if (!vacuum_Data.is_loaded)
    {
      return;
    }

  // save VPID's in case we need to reload
  pgbuf_get_vpid ((PAGE_PTR) vacuum_Data.first_page, &vacuum_Data_load.vpid_first);
  pgbuf_get_vpid ((PAGE_PTR) vacuum_Data.last_page, &vacuum_Data_load.vpid_last);

  vacuum_unfix_first_and_last_data_page (thread_p);
  vacuum_Data.is_loaded = false;
}

#if defined (SERVER_MODE)
// *INDENT-OFF*
vacuum_master_task::vacuum_master_task ()
  : m_outstanding_job_count (0)
  , m_reported_overflow_start_count (0)
  , m_next_handoff_stopped_alert (std::chrono::steady_clock::time_point::min ())
{
}

void
vacuum_master_task::execute (cubthread::entry &thread_ref)
{
  PERF_UTIME_TRACKER perf_tracker;

  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      return;
    }

  if (check_shutdown ())
    {
      /* a checkpoint still running at shutdown waits for the vacuum data pages this thread keeps fixed, and shutdown
       * waits for that checkpoint before it stops this thread: answer their flush requests until then */
      if (vacuum_Data.first_page != NULL)
	{
	  pgbuf_flush_if_requested (&thread_ref, (PAGE_PTR) vacuum_Data.first_page);
	}
      if (vacuum_Data.last_page != NULL)
	{
	  pgbuf_flush_if_requested (&thread_ref, (PAGE_PTR) vacuum_Data.last_page);
	}
      // stop on shutdown
      return;
    }

  if (!BO_IS_SERVER_RESTARTED ())
    {
      // check if boot is aborted
      return;
    }

  PERF_UTIME_TRACKER_START (&thread_ref, &perf_tracker);

  pgbuf_thread_variables_init (&thread_ref);

  m_oldest_visible_mvccid = log_Gl.mvcc_table.update_global_oldest_visible ();
  vacuum_er_log (VACUUM_ER_LOG_MASTER, "update oldest_visible = %lld", (long long int) m_oldest_visible_mvccid);

  if (!vacuum_Data.is_loaded)
    {
      /* Load vacuum data. */
      /* This was initially in boot_restart_server. However, the "commit" of boot_restart_server will complain
       * about vacuum data first and last page not being unfixed (and it will also unfix them).
       * So, the master loads the data when it first runs after the boot (vacuum master never commits), and
       * vacuum_finalize () loads it when the server stops before that.
       */
      vacuum_data_load_first_and_last_page (&thread_ref);

      m_cursor.set_on_vacuum_data_start ();
    }

  pgbuf_flush_if_requested (&thread_ref, (PAGE_PTR) vacuum_Data.first_page);
  pgbuf_flush_if_requested (&thread_ref, (PAGE_PTR) vacuum_Data.last_page);

#if defined (CUBRID_UNIT_TEST_ENABLED)
  if (vacuum_Test_hold_master)
    {
      return;
    }
#endif /* CUBRID_UNIT_TEST_ENABLED */

  report_block_handoff ();

  decrease_outstanding_job (m_cursor.force_data_update (true));

  /* any vacuum block may reference a TDE-encrypted log page. Keep its metadata persistent, but do not dispatch jobs
   * until the cipher is available. The backlog is preserved and can be processed after restarting with the key. */
  if (!tde_is_loaded ())
    {
      m_cursor.unload ();
#if !defined (NDEBUG)
      vacuum_verify_vacuum_data_page_fix_count (&thread_ref);
#endif /* !NDEBUG */
      PERF_UTIME_TRACKER_TIME (&thread_ref, &perf_tracker, PSTAT_VAC_MASTER);
      return;
    }

  vacuum_er_log (VACUUM_ER_LOG_MASTER | VACUUM_ER_LOG_JOBS, "Start searching jobs at " vacuum_job_cursor_print_format,
                 vacuum_job_cursor_print_args (m_cursor));
  for (; m_cursor.is_valid () && !should_interrupt_iteration (); m_cursor.increment_blockid ())
    {
      if (!is_cursor_entry_ready_to_vacuum ())
        {
          // next entries cannot be ready if current entry is not ready; stop this iteration
          break;
        }

      if (!is_cursor_entry_available ())
        {
          // try next block
          continue;
        }
      start_job_on_cursor_entry ();

      if (should_force_data_update ())
        {
	  decrease_outstanding_job (m_cursor.force_data_update ());
        }
    }
  m_cursor.unload ();
#if !defined (NDEBUG)
  vacuum_verify_vacuum_data_page_fix_count (&thread_ref);
#endif /* !NDEBUG */
  PERF_UTIME_TRACKER_TIME (&thread_ref, &perf_tracker, PSTAT_VAC_MASTER);
}

bool
vacuum_master_task::check_shutdown () const
{
  if (vacuum_Data.shutdown_sequence.check_shutdown_request ())
    {
      // stop on shutdown
      vacuum_er_log (VACUUM_ER_LOG_MASTER, "%s", "Interrupt iteration: shutdown");
      return true;
    }
  return false;
}

bool
vacuum_master_task::is_task_queue_full () const
{
  if (m_outstanding_job_count >= VACUUM_MAX_TASKS_IN_WORKER_POOL)
    {
      vacuum_er_log (VACUUM_ER_LOG_MASTER, "%s", "Interrupt iteration: full worker pool");
      return true;
    }
  return false;
}

bool
vacuum_master_task::should_interrupt_iteration () const
{
  return check_shutdown () || is_task_queue_full ();
}

bool
vacuum_master_task::is_cursor_entry_ready_to_vacuum () const
{
  assert (m_cursor.is_valid ());

  if (m_cursor.get_current_entry ().newest_mvccid >= m_oldest_visible_mvccid)
    {
      // if entry newest MVCCID is still visible, it cannot be vacuumed
      vacuum_er_log (VACUUM_ER_LOG_JOBS,
                     "Cannot generate job for " VACUUM_LOG_DATA_ENTRY_MSG ("entry") ". "
                     "global oldest visible mvccid = %llu.",
                     VACUUM_LOG_DATA_ENTRY_AS_ARGS (&m_cursor.get_current_entry ()),
                     (unsigned long long int) m_oldest_visible_mvccid);
      return false;
    }

  if (m_cursor.get_current_entry ().start_lsa.pageid + 1 >= log_Gl.append.prev_lsa.load ().pageid)
    {
      // too close to end of log; let more log be appended before trying to vacuum the block
      vacuum_er_log (VACUUM_ER_LOG_JOBS,
                       "Cannot generate job for " VACUUM_LOG_DATA_ENTRY_MSG ("entry") ". "
                       "log_Gl.append.prev_lsa.pageid = %lld.",
                       VACUUM_LOG_DATA_ENTRY_AS_ARGS (&m_cursor.get_current_entry ()),
                       (long long int) log_Gl.append.prev_lsa.load ().pageid);
      return false;
    }

  return true;
}

bool
vacuum_master_task::is_cursor_entry_available () const
{
  const vacuum_data_entry &entry = m_cursor.get_current_entry ();
  if (entry.is_available ())
    {
      if (!m_cursor.is_current_entry_due ())
        {
          vacuum_er_log (VACUUM_ER_LOG_JOBS, "Job for blockid = %lld waits to run again. Skip.",
                         (long long int) entry.get_blockid ());
          return false;
        }
      return true;
    }
  else
    {
      // already vacuumed or entry job is in progress
      assert (entry.is_vacuumed () || entry.is_job_in_progress ());
      vacuum_er_log (VACUUM_ER_LOG_JOBS,
                     "Job for blockid = %lld %s. Skip.", (long long int) entry.get_blockid (),
                     entry.is_vacuumed () ? "was executed" : "is in progress");
      return false;
    }
}

void
vacuum_master_task::start_job_on_cursor_entry ()
{
  vacuum_worker_task *task = shmem_new_unlimited (SHMEM_ID_VACUUM, vacuum_worker_task, m_cursor.get_current_entry ());
  if (task == nullptr)
    {
      /* retry on the next master cycle */
      return;
    }

  m_cursor.start_job_on_current_entry ();
  cubthread::get_manager ()->push_task (vacuum_Worker_threads, task);

  increase_outstanding_job ();
}

bool
vacuum_master_task::should_force_data_update () const
{
  if (vacuum_Finished_job_queue->is_half_full ())
    {
      // don't wait until it's full
      return true;
    }
  if (vacuum_Block_data_buffer->is_half_full ())
    {
      // don't wait until it's full
      return true;
    }

  return false;
}

void
vacuum_master_task::report_block_handoff ()
{
  const std::uint64_t overflow_start_count = vacuum_Block_data_buffer->get_overflow_start_count ();
  if (overflow_start_count != m_reported_overflow_start_count)
    {
      m_reported_overflow_start_count = overflow_start_count;
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_VACUUM_BLOCK_BUFFER_OVERFLOW, 0);
    }

  if (vacuum_is_block_handoff_stopped ())
    {
      // repeated, because the state lasts until a restart and archive logs pile up meanwhile
      const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now ();
      if (now >= m_next_handoff_stopped_alert)
	{
	  m_next_handoff_stopped_alert = now + std::chrono::milliseconds (vacuum_Handoff_stopped_alert_interval_msec);
	  vacuum_report_block_handoff_stopped (ER_NOTIFICATION_SEVERITY);
	}
    }
}

void
vacuum_master_task::increase_outstanding_job ()
{
  ++m_outstanding_job_count;
}

void
vacuum_master_task::decrease_outstanding_job (int count)
{
  if (count < 0)
    {
      assert (false);
      vacuum_er_log_error (VACUUM_ER_LOG_MASTER, "%s", "negative outstanding job decrement detected");
      m_outstanding_job_count = 0;
      return;
    }

  if (m_outstanding_job_count < static_cast<std::size_t> (count))
    {
      assert (false);
      vacuum_er_log_error (VACUUM_ER_LOG_MASTER, "%s", "outstanding job count underflow detected");
      m_outstanding_job_count = 0;
    }
  else
    {
      m_outstanding_job_count -= static_cast<std::size_t> (count);
    }
}

// *INDENT-ON*
#endif // SERVER_MODE

/*
 * vacuum_rv_redo_vacuum_complete () - Redo recovery of vacuum complete.
 *
 * return	 : NO_ERROR.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 *
 * NOTE: The redo loop (log_recovery_redo ()) resets the vacuum data that the log header caches when it reads this
 *	 record, before it hands the record over for redo. This function must not reset it again: in server mode a
 *	 parallel redo worker runs it, maybe after the redo loop has read later MVCC op log records and saved the last
 *	 of them in the log header. Resetting the header then would lose the log block of those records for vacuum.
 */
int
vacuum_rv_redo_vacuum_complete (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  MVCCID oldest_newest_mvccid = MVCCID_NULL;

  assert (rcv->data != NULL && rcv->length == sizeof (MVCCID));

  oldest_newest_mvccid = *((MVCCID *) rcv->data);

  /* All vacuum complete. */
  vacuum_Data.oldest_unvacuumed_mvccid = oldest_newest_mvccid;

  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);

  return NO_ERROR;
}

/*
 * vacuum_process_log_block () - Vacuum heap and b-tree entries using log information found in a block of pages.
 *
 * return		      : Error code.
 * thread_p (in)	      : Thread entry.
 * data (in)		      : Block data.
 * block_log_buffer (in)      : Block log page buffer identifier
 * sa_mode_partial_block (in) : True when SA_MODE vacuum based on partial block information from log header.
 *				Logging is skipped if true.
 */
static int
vacuum_process_log_block (THREAD_ENTRY * thread_p, VACUUM_DATA_ENTRY * data, bool sa_mode_partial_block)
{
  VACUUM_WORKER *worker = vacuum_get_vacuum_worker (thread_p);
  LOG_LSA log_lsa;
  LOG_LSA rcv_lsa;
  LOG_PAGEID first_block_pageid = VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (data->get_blockid ());
  int error_code = NO_ERROR;
  LOG_DATA log_record_data;
  char *undo_data = NULL;
  int undo_data_size;
  char *es_uri = NULL;
  char log_pgbuf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
  LOG_PAGE *log_page_p = NULL;
  BTID_INT btid_int;
  BTID sys_btid;
  OID class_oid, oid;
  BTREE_OBJECT_INFO old_version;
  BTREE_OBJECT_INFO new_version;
  MVCCID threshold_mvccid = log_Gl.mvcc_table.get_global_oldest_visible ();
  BTREE_MVCC_INFO mvcc_info;
  MVCCID mvccid;
  LOG_VACUUM_INFO log_vacuum;
  OID heap_object_oid;
  bool vacuum_complete = false;
  bool was_interrupted = false;
  bool is_file_dropped = false;
  bool is_skipped = false;
  bool log_loop_complete = false;
  bool can_narrow = true;
  bool oos_deferred = false;
  int oos_deferral_code = NO_ERROR;	/* the first OOS deferral of the block */
  VACUUM_OOS_DEFERRED_HEAPS oos_deferred_heaps (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));
  VACUUM_OOS_DEFERRED_HEAPS retry_heaps (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));
  const VACUUM_OOS_DEFERRED_HEAPS *active_retry_heaps = NULL;
  VACUUM_OOS_DEFERRED_HEAPS run_deferred_heaps (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));

  PERF_UTIME_TRACKER perf_tracker;
  PERF_UTIME_TRACKER job_time_tracker;
#if defined (SA_MODE)
  bool dummy_continue_check = false;
#endif /* SA_MODE */

  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      return NO_ERROR;
    }
  assert (thread_p != NULL);
  assert (worker != NULL);

  PERF_UTIME_TRACKER_START (thread_p, &perf_tracker);
  PERF_UTIME_TRACKER_START (thread_p, &job_time_tracker);

  /* Initialize log_vacuum */
  LSA_SET_NULL (&log_vacuum.prev_mvcc_op_log_lsa);
  VFID_SET_NULL (&log_vacuum.vfid);

  /* Set sys_btid pointer for internal b-tree block */
  btid_int.sys_btid = &sys_btid;

  /* Check starting lsa is not null and that it really belong to this block */
  assert (!LSA_ISNULL (&data->start_lsa) && (data->get_blockid () == vacuum_get_log_blockid (data->start_lsa.pageid)));

  /* Fetch the page where start_lsa is located */
  log_page_p = (LOG_PAGE *) PTR_ALIGN (log_pgbuf, MAX_ALIGNMENT);
  log_page_p->hdr.logical_pageid = NULL_PAGEID;
  log_page_p->hdr.offset = NULL_OFFSET;

  vacuum_er_log (VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_JOBS,
		 "vacuum_process_log_block (): " VACUUM_LOG_DATA_ENTRY_MSG ("block"),
		 VACUUM_LOG_DATA_ENTRY_AS_ARGS (data));

  error_code = vacuum_worker_allocate_resources (thread_p, worker);
  if (error_code == NO_ERROR && !sa_mode_partial_block)
    {
      // a partial block is not entirely logged and we cannot prefetch it.
      error_code = vacuum_log_prefetch_vacuum_block (thread_p, data);
    }
  if (error_code != NO_ERROR)
    {
      if (!sa_mode_partial_block)
	{
	  /* a later run does the block */
	  vacuum_finished_block_vacuum (thread_p, data, false);
	}
      return error_code;
    }
  assert (!LOG_FIND_CURRENT_TDES (thread_p)->is_under_sysop ());

  /* Initialize stored heap objects. */
  worker->n_heap_objects = 0;

  /* set was_interrupted flag to tell vacuum_heap_page that some safe-guard have to behave differently. interruptions
   * are usually marked in blockid, however sa_mode_partial_block can also be interrupted and will no flag is set in
   * blockid. */
  was_interrupted = data->was_interrupted () || sa_mode_partial_block;
  active_retry_heaps =
    vacuum_oos_retry_filter_prepare_block (data->get_blockid (), was_interrupted, sa_mode_partial_block, &retry_heaps);

  /* Follow the linked records starting with start_lsa */
  for (LSA_COPY (&log_lsa, &data->start_lsa); !LSA_ISNULL (&log_lsa) && log_lsa.pageid >= first_block_pageid;
       LSA_COPY (&log_lsa, &log_vacuum.prev_mvcc_op_log_lsa))
    {
#if defined(SERVER_MODE)
      if (thread_p->shutdown)
	{
	  /* Server shutdown was requested, stop vacuuming. */
	  goto end;
	}
#else	/* !SERVER_MODE */		   /* SA_MODE */
      if (!sa_mode_partial_block && logtb_is_interrupted (thread_p, true, &dummy_continue_check))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	  error_code = ER_INTERRUPTED;
	  goto end;
	}
#endif /* SERVER_MODE */

      vacuum_er_log (VACUUM_ER_LOG_WORKER, "process log entry at log_lsa %lld|%d", LSA_AS_ARGS (&log_lsa));

      worker->state = VACUUM_WORKER_STATE_PROCESS_LOG;
      PERF_UTIME_TRACKER_TIME_AND_RESTART (thread_p, &perf_tracker, PSTAT_VAC_WORKER_EXECUTE);

      LSA_COPY (&rcv_lsa, &log_lsa);

      if (log_page_p->hdr.logical_pageid != log_lsa.pageid)
	{
	  error_code = vacuum_fetch_log_page (thread_p, log_lsa.pageid, log_page_p);
	  if (error_code != NO_ERROR)
	    {
	      assert_release (false);
	      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_process_log_block");
	      goto end;
	    }
	}

      /* Process log entry and obtain relevant information for vacuum. */
      error_code =
	vacuum_process_log_record (thread_p, worker, &log_lsa, log_page_p, &log_record_data, &mvccid, &undo_data,
				   &undo_data_size, &log_vacuum, &is_file_dropped, false, active_retry_heaps,
				   &is_skipped);
      if (error_code != NO_ERROR)
	{
	  vacuum_check_shutdown_interruption (thread_p, error_code);
	  goto end;
	}

      worker->state = VACUUM_WORKER_STATE_EXECUTE;
      PERF_UTIME_TRACKER_TIME_AND_RESTART (thread_p, &perf_tracker, PSTAT_VAC_WORKER_PROCESS_LOG);

      if (is_skipped)
	{
	  continue;
	}

      if (is_file_dropped)
	{
	  /* No need to vacuum */
	  vacuum_er_log (VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_DROPPED_FILES,
			 "Skip vacuuming based on %lld|%d in file %d|%d. Log record info: rcvindex=%d.",
			 (long long int) rcv_lsa.pageid, (int) rcv_lsa.offset, log_vacuum.vfid.volid,
			 log_vacuum.vfid.fileid, log_record_data.rcvindex);
	  continue;
	}

#if !defined (NDEBUG)
      /* RVOOS_NOTIFY_VACUUM carries the MVCCID of an UPDATE that committed before the postpone logged it, so it may
       * precede the block's oldest visible MVCCID (prior_update_header_mvcc_info does not lower the oldest to it).
       * The dropped-file check above still finds the heap dropped for it: the dropped-file MVCCID is mvcc_next_id at
       * the drop, which follows the UPDATE's MVCCID, and dropped-file entries are cleaned up only in SA_MODE after
       * every block is vacuumed, or by emergency_patchlog -r, after which the log has no record older than a drop. */
      if (MVCC_ID_FOLLOW_OR_EQUAL (mvccid, threshold_mvccid)
	  || (MVCC_ID_PRECEDES (mvccid, data->oldest_visible_mvccid)
	      && log_record_data.rcvindex != RVOOS_NOTIFY_VACUUM) || MVCC_ID_PRECEDES (data->newest_mvccid, mvccid))
	{
	  /* threshold_mvccid or mvccid or block data may be invalid */
	  assert (0);
	  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_process_log_block");
	  goto end;
	}
#endif /* !NDEBUG */

      if (LOG_IS_MVCC_HEAP_OPERATION (log_record_data.rcvindex))
	{
	  /* Collect heap object to be vacuumed at the end of the job. */
	  heap_object_oid.pageid = log_record_data.pageid;
	  heap_object_oid.volid = log_record_data.volid;
	  heap_object_oid.slotid = heap_rv_remove_flags_from_offset (log_record_data.offset);

	  error_code = vacuum_collect_heap_objects (thread_p, worker, &heap_object_oid, &log_vacuum.vfid);
	  if (error_code != NO_ERROR)
	    {
	      /* No memory. The block stays unfinished, or the object would never be vacuumed. */
	      can_narrow = false;
	      goto end;
	    }
	  vacuum_er_log (VACUUM_ER_LOG_HEAP | VACUUM_ER_LOG_WORKER,
			 "collected oid %d|%d|%d, in file %d|%d, based on %lld|%d", OID_AS_ARGS (&heap_object_oid),
			 VFID_AS_ARGS (&log_vacuum.vfid), LSA_AS_ARGS (&rcv_lsa));
	}
      else if (LOG_IS_MVCC_BTREE_OPERATION (log_record_data.rcvindex))
	{
	  /* Find b-tree entry and vacuum it */
	  OR_BUF key_buf;

	  assert (undo_data != NULL);

	  if (log_record_data.rcvindex == RVBT_MVCC_INSERT_OBJECT_UNQ)
	    {
	      btree_rv_read_keybuf_two_objects (thread_p, undo_data, undo_data_size, &btid_int, &old_version,
						&new_version, &key_buf);
	      COPY_OID (&oid, &old_version.oid);
	      COPY_OID (&class_oid, &old_version.class_oid);
	    }
	  else
	    {
	      btree_rv_read_keybuf_nocopy (thread_p, undo_data, undo_data_size, &btid_int, &class_oid, &oid, &mvcc_info,
					   &key_buf);
	    }
	  assert (!OID_ISNULL (&oid));

	  thread_p->read_ovfl_pages_count = 0;

	  /* Vacuum based on rcvindex. */
	  if (log_record_data.rcvindex == RVBT_MVCC_NOTIFY_VACUUM)
	    {
	      /* The notification comes from loading index. The object may be both inserted or deleted (load index
	       * considers all objects for visibility reasons). Vacuum must also decide to remove insert MVCCID or the
	       * entire object. */
	      if (MVCCID_IS_VALID (mvcc_info.delete_mvccid))
		{
		  vacuum_er_log (VACUUM_ER_LOG_BTREE | VACUUM_ER_LOG_WORKER,
				 "vacuum from b-tree: btidp(%d, %d|%d) oid(%d|%d|%d) "
				 "class_oid(%d|%d|%d), purpose=rem_object, mvccid=%llu, based on %lld|%d",
				 BTID_AS_ARGS (btid_int.sys_btid), OID_AS_ARGS (&oid), OID_AS_ARGS (&class_oid),
				 (unsigned long long int) mvcc_info.delete_mvccid, LSA_AS_ARGS (&rcv_lsa));
		  error_code =
		    btree_vacuum_object (thread_p, btid_int.sys_btid, &key_buf, &oid, &class_oid,
					 mvcc_info.delete_mvccid);
		}
	      else if (MVCCID_IS_VALID (mvcc_info.insert_mvccid) && mvcc_info.insert_mvccid != MVCCID_ALL_VISIBLE)
		{
		  vacuum_er_log (VACUUM_ER_LOG_BTREE | VACUUM_ER_LOG_WORKER,
				 "vacuum from b-tree: btidp(%d, %d|%d) oid(%d|%d|%d) class_oid(%d|%d|%d), "
				 "purpose=rem_insid, mvccid=%llu, based on %lld|%d",
				 BTID_AS_ARGS (btid_int.sys_btid), OID_AS_ARGS (&oid), OID_AS_ARGS (&class_oid),
				 (unsigned long long int) mvcc_info.insert_mvccid, LSA_AS_ARGS (&rcv_lsa));
		  error_code =
		    btree_vacuum_insert_mvccid (thread_p, btid_int.sys_btid, &key_buf, &oid, &class_oid,
						mvcc_info.insert_mvccid);
		}
	      else
		{
		  /* impossible case */
		  vacuum_er_log_error (VACUUM_ER_LOG_BTREE | VACUUM_ER_LOG_WORKER,
				       "invalid vacuum case for RVBT_MVCC_NOTIFY_VACUUM btid(%d, %d|%d) "
				       "oid(%d|%d|%d) class_oid(%d|%d|%d), based on %lld|%d",
				       BTID_AS_ARGS (btid_int.sys_btid), OID_AS_ARGS (&oid), OID_AS_ARGS (&class_oid),
				       LSA_AS_ARGS (&rcv_lsa));
		  assert_release (false);
		  continue;
		}
	    }
	  else if (log_record_data.rcvindex == RVBT_MVCC_DELETE_OBJECT)
	    {
	      /* Object was deleted and must be completely removed. */
	      vacuum_er_log (VACUUM_ER_LOG_BTREE | VACUUM_ER_LOG_WORKER,
			     "vacuum from b-tree: btidp(%d, %d|%d) oid(%d|%d|%d) "
			     "class_oid(%d|%d|%d), purpose=rem_object, mvccid=%llu, based on %lld|%d",
			     BTID_AS_ARGS (btid_int.sys_btid), OID_AS_ARGS (&oid), OID_AS_ARGS (&class_oid),
			     (unsigned long long int) mvccid, LSA_AS_ARGS (&rcv_lsa));
	      error_code = btree_vacuum_object (thread_p, btid_int.sys_btid, &key_buf, &oid, &class_oid, mvccid);
	    }
	  else if (log_record_data.rcvindex == RVBT_MVCC_INSERT_OBJECT
		   || log_record_data.rcvindex == RVBT_MVCC_INSERT_OBJECT_UNQ)
	    {
	      /* Object was inserted and only its insert MVCCID must be removed. */
	      vacuum_er_log (VACUUM_ER_LOG_BTREE | VACUUM_ER_LOG_WORKER,
			     "vacuum from b-tree: btidp(%d, (%d %d)) oid(%d, %d, %d) "
			     "class_oid(%d, %d, %d), purpose=rem_insid, mvccid=%llu, based on %lld|%d",
			     BTID_AS_ARGS (btid_int.sys_btid), OID_AS_ARGS (&oid), OID_AS_ARGS (&class_oid),
			     (unsigned long long int) mvccid, LSA_AS_ARGS (&rcv_lsa));
	      error_code = btree_vacuum_insert_mvccid (thread_p, btid_int.sys_btid, &key_buf, &oid, &class_oid, mvccid);
	    }
	  else
	    {
	      /* Unexpected. */
	      assert_release (false);
	    }

#if defined (SERVER_MODE)
	  if (thread_p->read_ovfl_pages_count >= g_ovfp_threshold_mgr.get_threshold_page_cnt ())
	    {
	      g_ovfp_threshold_mgr.add_read_pages_count (thread_p, worker->idx, btid_int.sys_btid,
							 thread_p->read_ovfl_pages_count);
	    }
#endif

	  /* Did we have any errors? */
	  if (error_code != NO_ERROR)
	    {
	      can_narrow = false;
	      if (thread_p->shutdown)
		{
		  // interrupted on shutdown
		  goto end;
		}
	      if (er_errid () == ER_OUT_OF_VIRTUAL_MEMORY)
		{
		  /* The key found no memory. The block stays unfinished, or the entry would stay in the index for ever. The
		   * heap objects wait too: a slot is not reused while an index still has its old object. */
		  goto end;
		}
	      // unexpected case
	      assert_release (false);
	      vacuum_er_log (VACUUM_ER_LOG_BTREE | VACUUM_ER_LOG_WORKER,
			     "Error deleting object or insert MVCCID: error_code=%d", error_code);
	      er_clear ();
	      error_code = NO_ERROR;
	      /* Release should not stop. Continue. */
	    }
	}
      else if (log_record_data.rcvindex == RVES_NOTIFY_VACUUM)
	{
	  /* A lob file must be deleted */
	  (void) or_unpack_string_nocopy (undo_data, &es_uri);
	  vacuum_er_log (VACUUM_ER_LOG_WORKER, "Delete lobfile %s based on %lld|%d", es_uri, LSA_AS_ARGS (&rcv_lsa));
	  if (es_delete_file (es_uri) != NO_ERROR)
	    {
	      can_narrow = false;
	      er_clear ();
	    }
	  else
	    {
	      ASSERT_NO_ERROR ();
	    }
	}
      else if (log_record_data.rcvindex == RVOOS_NOTIFY_VACUUM)
	{
	  /* A committed UPDATE dropped these OOS chains (A', ADR-0008). Vacuum reaches the record only after the
	   * UPDATE's MVCCID precedes every active snapshot, so no reader can still reach them through the old
	   * version. */
	  error_code = vacuum_oos_reclaim_notified_chains (thread_p, undo_data, undo_data_size, &oos_deferred_heaps);
	  if (vacuum_is_oos_deferral (error_code))
	    {
	      /* The OOS file lookup failed, or a wait timed out in the reclaim (CBRD-28377). Keep the first deferral
	       * and finish the rest of the block, as vacuum_heap does. The end of the block leaves it for a later run,
	       * which reclaims the deferred chains. */
	      vacuum_oos_note_deferred_heap (&run_deferred_heaps, &log_vacuum.vfid, &can_narrow);
	      if (!oos_deferred)
		{
		  oos_deferral_code = error_code;
		  er_stack_push ();
		  oos_deferred = true;
		}
	      else
		{
		  er_clear ();
		}
	      error_code = NO_ERROR;
	    }
	  else if (error_code != NO_ERROR)
	    {
	      vacuum_check_shutdown_interruption (thread_p, error_code);
	      goto end;
	    }
	}
      else
	{
	  /* Safeguard code */
	  assert_release (false);
	}

      /* do not leak system ops */
      assert (worker->state == VACUUM_WORKER_STATE_EXECUTE);
      assert (!LOG_FIND_CURRENT_TDES (thread_p)->is_under_sysop ());
    }

  log_loop_complete = true;

  assert (worker->state == VACUUM_WORKER_STATE_EXECUTE);
  assert (!LOG_FIND_CURRENT_TDES (thread_p)->is_under_sysop ());

  error_code = vacuum_heap (thread_p, worker, threshold_mvccid, was_interrupted, &run_deferred_heaps, &can_narrow);
  if (error_code != NO_ERROR)
    {
      vacuum_check_shutdown_interruption (thread_p, error_code);
      goto end;
    }
  assert (worker->state == VACUUM_WORKER_STATE_EXECUTE);
  assert (!LOG_FIND_CURRENT_TDES (thread_p)->is_under_sysop ());

  if (oos_deferred)
    {
      /* The rest of the block is done; a later run reclaims the deferred chains. */
      goto end;
    }

  perfmon_add_stat (thread_p, PSTAT_VAC_NUM_VACUUMED_LOG_PAGES, vacuum_Data.log_block_npages);

  vacuum_complete = true;

end:

  if (oos_deferred)
    {
      if (error_code == NO_ERROR)
	{
	  /* The first deferral's error is back. */
	  er_stack_pop ();
	  error_code = oos_deferral_code;
	  assert (er_errid () == oos_deferral_code);
	}
      else
	{
	  er_stack_pop_and_keep_error ();
	}
    }

  assert (!LOG_FIND_CURRENT_TDES (thread_p)->is_under_sysop ());

  vacuum_oos_retry_filter_finish_block (data->get_blockid (), sa_mode_partial_block, vacuum_complete, was_interrupted,
					log_loop_complete, can_narrow, error_code, &run_deferred_heaps);

  worker->state = VACUUM_WORKER_STATE_INACTIVE;
  if (!sa_mode_partial_block)
    {
      /* TODO: Check that if start_lsa can be set to a different value when vacuum is not complete, to avoid processing
       * the same log data again. */
      vacuum_finished_block_vacuum (thread_p, data, vacuum_complete);
    }

#if defined (SERVER_MODE)
  /* Unfix all pages now. Normally all pages should already be unfixed. */
  pgbuf_unfix_all (thread_p);
#else	/* !SERVER_MODE */		   /* SA_MODE */
  /* Do not unfix all in stand-alone. Not yet. We need to keep vacuum data pages fixed. */
#endif /* SA_MODE */

  PERF_UTIME_TRACKER_TIME_AND_RESTART (thread_p, &perf_tracker, PSTAT_VAC_WORKER_EXECUTE);
  PERF_UTIME_TRACKER_TIME (thread_p, &job_time_tracker, PSTAT_VAC_JOB);

  return error_code;
}

/*
 * vacuum_worker_allocate_resources () - take what a vacuum worker needs for its jobs, if it does not have it yet
 *
 * return	 : NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY; then the worker has nothing and the next job tries again.
 * thread_p (in) : Thread entry.
 * worker (in)	 : Vacuum worker.
 */
static int
vacuum_worker_allocate_resources (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker)
{
  const size_t prefetch_size = VACUUM_PREFETCH_LOG_BLOCK_BUFFER_PAGES * LOG_PAGESIZE;
  const size_t heap_objects_size = VACUUM_DEFAULT_HEAP_OBJECT_BUFFER_SIZE * sizeof (VACUUM_HEAP_OBJECT);

  assert (worker->state == VACUUM_WORKER_STATE::VACUUM_WORKER_STATE_INACTIVE);

  if (thread_p->get_system_tdes () == NULL)
    {
      /* *INDENT-OFF* */
      try
	{
	  thread_p->claim_system_worker ();
	}
      catch (const std::bad_alloc &)
	{
	}
      if (thread_p->get_system_tdes () == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LOG_TDES));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      /* *INDENT-ON* */
    }

  if (worker->allocated_resources)
    {
      return NO_ERROR;
    }

#if defined (SERVER_MODE)
  if (__atomic_load_n (&worker->scratch_heap_id, __ATOMIC_RELAXED) == 0)
    {
      UINTPTR hid = workmem_heap_create ();
      if (hid == 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, prefetch_size);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      __atomic_store_n (&worker->scratch_heap_id, hid, __ATOMIC_RELEASE);
    }
  worker->log_zip_p = log_zip_alloc_on (worker->scratch_heap_id, IO_PAGESIZE);
  worker->heap_objects = (VACUUM_HEAP_OBJECT *) memseg_alloc (worker->scratch_heap_id, heap_objects_size);
  worker->undo_data_buffer = (char *) memseg_alloc (worker->scratch_heap_id, IO_PAGESIZE);
  worker->prefetch_log_buffer = (char *) memseg_alloc (worker->scratch_heap_id, prefetch_size);
#else
  worker->log_zip_p = log_zip_alloc (IO_PAGESIZE);
  worker->heap_objects = (VACUUM_HEAP_OBJECT *) shmem_alloc_unlimited (SHMEM_ID_VACUUM, heap_objects_size);
  worker->undo_data_buffer = (char *) shmem_alloc_unlimited (SHMEM_ID_VACUUM, IO_PAGESIZE);
  worker->prefetch_log_buffer = (char *) shmem_alloc_unlimited (SHMEM_ID_VACUUM, prefetch_size);
#endif
  if (worker->log_zip_p == NULL || worker->heap_objects == NULL || worker->undo_data_buffer == NULL
      || worker->prefetch_log_buffer == NULL)
    {
      vacuum_finalize_worker (thread_p, worker);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, prefetch_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  worker->heap_objects_capacity = VACUUM_DEFAULT_HEAP_OBJECT_BUFFER_SIZE;
  worker->undo_data_buffer_capacity = IO_PAGESIZE;
  worker->allocated_resources = true;
#if defined (SERVER_MODE)
  /* No statement uses these buffers: no statement ends, waits or spills earlier for them. What grows later is counted. */
  uint64_t used = 0, freeable = 0;
  workmem_heap_get_stats (worker->scratch_heap_id, &used, &freeable);
  worker->uncounted_bytes = (INT64) used;
  workmem_account_add_external_untunable (NULL, -worker->uncounted_bytes);
#endif

  return NO_ERROR;
}

/*
 * vacuum_worker_has_grown () - whether a job needed a larger buffer than the first ones of the worker
 */
static bool
vacuum_worker_has_grown (const VACUUM_WORKER * worker)
{
  return worker->heap_objects_capacity > VACUUM_DEFAULT_HEAP_OBJECT_BUFFER_SIZE
    || worker->undo_data_buffer_capacity > IO_PAGESIZE
    || (worker->log_zip_p != NULL && worker->log_zip_p->buf_size > 2 * IO_PAGESIZE);
}

/*
 * vacuum_finalize_worker () - Free resources allocated for vacuum worker.
 *
 * return	    : Void.
 * worker_info (in) : Vacuum worker.
 */
static void
vacuum_finalize_worker (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker_info)
{
#if defined (SERVER_MODE)
  const UINTPTR heap_id = worker_info->scratch_heap_id;
  const bool has_buf = (worker_info->log_zip_p != NULL || worker_info->heap_objects != NULL
			|| worker_info->undo_data_buffer != NULL || worker_info->prefetch_log_buffer != NULL);
  if (heap_id != 0 || has_buf)
    {
#if !defined (NDEBUG)
      assert (heap_id != 0 && workmem_thread_heap_owned_by_self (heap_id));
#endif
      workmem_account_add_external_untunable (NULL, worker_info->uncounted_bytes);
      worker_info->uncounted_bytes = 0;
      if (worker_info->log_zip_p != NULL)
	{
	  log_zip_free (worker_info->log_zip_p);
	  worker_info->log_zip_p = NULL;
	}
      if (worker_info->heap_objects != NULL)
	{
	  memseg_free (heap_id, worker_info->heap_objects);
	  worker_info->heap_objects = NULL;
	}
      if (worker_info->undo_data_buffer != NULL)
	{
	  memseg_free (heap_id, worker_info->undo_data_buffer);
	  worker_info->undo_data_buffer = NULL;
	}
      if (worker_info->prefetch_log_buffer != NULL)
	{
	  memseg_free (heap_id, worker_info->prefetch_log_buffer);
	  worker_info->prefetch_log_buffer = NULL;
	}
      if (heap_id != 0)
	{
	  /* Keep the empty descriptor valid for concurrent memmon snapshots until vacuum_finalize (). */
	  workmem_heap_release_all (heap_id);
	}
    }
#else
  if (worker_info->log_zip_p != NULL)
    {
      log_zip_free (worker_info->log_zip_p);
      worker_info->log_zip_p = NULL;
    }
  if (worker_info->heap_objects != NULL)
    {
      shmem_free_and_init (worker_info->heap_objects);
    }
  if (worker_info->undo_data_buffer != NULL)
    {
      shmem_free_and_init (worker_info->undo_data_buffer);
    }
  if (worker_info->prefetch_log_buffer != NULL)
    {
      shmem_free_and_init (worker_info->prefetch_log_buffer);
    }
#endif
  worker_info->heap_objects_capacity = 0;
  worker_info->undo_data_buffer_capacity = 0;
  worker_info->allocated_resources = false;
}

/*
 * vacuum_finished_block_vacuum () - Called when vacuuming a block is stopped.
 *
 * return		   : Void.
 * thread_p (in)	   : Thread entry.
 * data (in)		   : Vacuum block data.
 * is_vacuum_complete (in) : True if the entire block was processed.
 *
 * NOTE: The block data received here is not a block in vacuum data table.
 *	 It is just a copy (because the table can be changed and the data
 *	 can be moved). First obtain the block data in the table and copy the
 *	 block data received as argument.
 */
static void
vacuum_finished_block_vacuum (THREAD_ENTRY * thread_p, VACUUM_DATA_ENTRY * data, bool is_vacuum_complete)
{
  VACUUM_LOG_BLOCKID blockid;

  if (is_vacuum_complete)
    {
      /* Set status as vacuumed. Vacuum master will remove it from table */
      data->set_vacuumed ();

      vacuum_er_log (VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS,
		     "Processing log block %lld is complete. Notify master.", (long long int) data->get_blockid ());
    }
  else
    {
      /* Shutdown, allocation failures, deferred OOS lookups and reclaims and, in release builds, failed heap pages
       * leave the block available for a later retry. */
      int error_level =
#if defined (SERVER_MODE)
	thread_p->shutdown ? VACUUM_ER_LOG_WARNING : VACUUM_ER_LOG_ERROR;

#if !defined (NDEBUG)
      /* Other reasons for abandoning a worker job remain unexpected. */
      assert (thread_p->shutdown || er_errid () == ER_OUT_OF_VIRTUAL_MEMORY || vacuum_is_oos_deferral (er_errid ()));
      assert (vacuum_Data.shutdown_sequence.is_shutdown_requested () || er_errid () == ER_OUT_OF_VIRTUAL_MEMORY
	      || vacuum_is_oos_deferral (er_errid ()));
#endif /* !NDEBUG */

#else /* !SERVER_MODE */
	er_errid () == ER_INTERRUPTED ? VACUUM_ER_LOG_WARNING : VACUUM_ER_LOG_ERROR;
      assert (er_errid () == ER_INTERRUPTED || er_errid () == ER_OUT_OF_VIRTUAL_MEMORY
	      || vacuum_is_oos_deferral (er_errid ()));
#endif /* !SERVER_MODE */

      /* Vacuum will have to be re-run */
      data->set_interrupted ();

      /* Copy new block data */
      /* The only relevant information is in fact the updated start_lsa if it has changed. */
      if (error_level == VACUUM_ER_LOG_ERROR)
	{
#if defined (SERVER_MODE)
	  if (vacuum_Data.shutdown_sequence.is_shutdown_requested ())
	    {
	      /* The master may have stopped, and vacuum_finalize marks the block without a schedule. */
	      vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS,
				   "Processing log block %lld is interrupted!", (long long int) data->get_blockid ());
	    }
	  else
	    {
	      /* The master logs the interruption when it schedules the next run (vacuum_retry_note_interrupted). */
	      vacuum_er_log (VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_JOBS,
			     "Processing log block %lld stops before its end.", (long long int) data->get_blockid ());
	    }
#else /* !SERVER_MODE */
	  vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS,
			       "Processing log block %lld is interrupted!", (long long int) data->get_blockid ());
#endif /* !SERVER_MODE */
	}
      else
	{
	  vacuum_er_log_warning (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS,
				 "Processing log block %lld is interrupted!", (long long int) data->get_blockid ());
	}
    }

  /* Notify master the job is finished. */
  blockid = data->blockid;
  if (!vacuum_Finished_job_queue->produce (blockid))
    {
      assert_release (false);
      vacuum_er_log_error (VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_JOBS, "%s", "Finished job queue is full!!!");
    }

#if defined (SERVER_MODE)
  /* Hurry master wakeup if finished job queue is getting filled. */
  if (vacuum_Finished_job_queue->is_half_full ())
    {
      /* Wakeup master to process finished jobs. */
      vacuum_Master_daemon->wakeup ();
    }
#endif /* SERVER_MODE */
}

/*
 * vacuum_read_log_aligned () - clone of LOG_READ_ALIGN based on vacuum_fetch_log_page
 *
 * thread_entry (in) : thread entry
 * log_lsa (in/out)  : log lsa
 * log_page (in/out) : log page
 */
static void
vacuum_read_log_aligned (THREAD_ENTRY * thread_entry, LOG_LSA * log_lsa, LOG_PAGE * log_page)
{
  // align offset
  log_lsa->offset = DB_ALIGN (log_lsa->offset, DOUBLE_ALIGNMENT);
  while (log_lsa->offset >= (int) LOGAREA_SIZE)
    {
      log_lsa->pageid++;
      if (vacuum_fetch_log_page (thread_entry, log_lsa->pageid, log_page) != NO_ERROR)
	{
	  // we cannot recover from this
	  logpb_fatal_error (thread_entry, true, ARG_FILE_LINE, "vacuum_read_log_aligned");
	}

      log_lsa->offset = DB_ALIGN (log_lsa->offset - (int) LOGAREA_SIZE, DOUBLE_ALIGNMENT);
    }
}

/*
 * vacuum_read_log_add_aligned () - clone of LOG_READ_ADD_ALIGN based on vacuum_fetch_log_page
 *
 * thread_entry (in) : thread entry
 * size (in)         : size to add
 * log_lsa (in/out)  : log lsa
 * log_page (in/out) : log page
 */
static void
vacuum_read_log_add_aligned (THREAD_ENTRY * thread_entry, size_t size, LOG_LSA * log_lsa, LOG_PAGE * log_page)
{
  log_lsa->offset += (int) size;
  vacuum_read_log_aligned (thread_entry, log_lsa, log_page);
}

/*
 * vacuum_read_advance_when_doesnt_fit () - clone of LOG_READ_ADVANCE_WHEN_DOESNT_FIT based on vacuum_fetch_log_page
 *
 * thread_entry (in) : thread entry
 * size (in)         : size to add
 * log_lsa (in/out)  : log lsa
 * log_page (in/out) : log page
 */
static void
vacuum_read_advance_when_doesnt_fit (THREAD_ENTRY * thread_entry, size_t size, LOG_LSA * log_lsa, LOG_PAGE * log_page)
{
  if (log_lsa->offset + (int) size >= (int) LOGAREA_SIZE)
    {
      log_lsa->offset = (int) LOGAREA_SIZE;	// force fetching next page
      vacuum_read_log_aligned (thread_entry, log_lsa, log_page);
      log_lsa->offset = 0;
    }
}

/*
 * vacuum_copy_data_from_log () - clone of logpb_copy_from_log based on vacuum_fetch_log_page
 *
 * thread_entry (in) : thread entry
 * area (out)        : where to copy log data
 * length (in)       : how much log data to copy
 * size (in)         : size to add
 * log_lsa (in/out)  : log lsa
 * log_page (in/out) : log page
 */
static void
vacuum_copy_data_from_log (THREAD_ENTRY * thread_p, char *area, int length, LOG_LSA * log_lsa, LOG_PAGE * log_page)
{
  if (log_lsa->offset + length < (int) LOGAREA_SIZE)
    {
      // the log data is contiguous
      std::memcpy (area, log_page->area + log_lsa->offset, length);
      log_lsa->offset += length;
    }
  else
    {
      int copy_length = 0;
      int area_offset = 0;

      while (length > 0)
	{
	  vacuum_read_advance_when_doesnt_fit (thread_p, 0, log_lsa, log_page);
	  if (log_lsa->offset + length < (int) LOGAREA_SIZE)
	    {
	      copy_length = length;
	    }
	  else
	    {
	      copy_length = LOGAREA_SIZE - (int) log_lsa->offset;
	    }
	  std::memcpy (area + area_offset, log_page->area + log_lsa->offset, copy_length);
	  length -= copy_length;
	  area_offset += copy_length;
	  log_lsa->offset += copy_length;
	}
    }
}

/*
 * vacuum_process_log_record () - Process one log record for vacuum.
 *
 * return			  : Error code.
 * worker (in)			  : Vacuum worker.
 * thread_p (in)		  : Thread entry.
 * log_lsa_p (in/out)		  : Input is the start of undo data. Output is the end of undo data.
 * log_page_p (in/out)		  : The log page for log_lsa_p.
 * mvccid (out)			  : Log entry MVCCID.
 * undo_data_ptr (out)		  : Undo data pointer.
 * undo_data_size (out)		  : Undo data size.
 * is_file_dropped (out)	  : True if the file corresponding to log entry was dropped.
 * stop_after_vacuum_info (in)	  : True if only vacuum info must be obtained from log record.
 */
static int
vacuum_process_log_record (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker, LOG_LSA * log_lsa_p, LOG_PAGE * log_page_p,
			   LOG_DATA * log_record_data, MVCCID * mvccid, char **undo_data_ptr, int *undo_data_size,
			   LOG_VACUUM_INFO * vacuum_info, bool * is_file_dropped, bool stop_after_vacuum_info,
			   const VACUUM_OOS_DEFERRED_HEAPS * retry_heaps, bool * is_skipped)
{
  LOG_RECORD_HEADER *log_rec_header = NULL;
  LOG_REC_MVCC_UNDOREDO *mvcc_undoredo = NULL;
  LOG_REC_MVCC_UNDO *mvcc_undo = NULL;
  LOG_REC_SYSOP_END *sysop_end = NULL;
  int ulength;
  char *new_undo_data_buffer = NULL;
  bool is_zipped = false;
  volatile LOG_RECTYPE log_rec_type = LOG_SMALLER_LOGREC_TYPE;

  int error_code = NO_ERROR;

  assert (log_lsa_p != NULL && log_page_p != NULL);
  assert (log_record_data != NULL);
  assert (mvccid != NULL);
  assert (stop_after_vacuum_info || is_file_dropped != NULL);
  assert (stop_after_vacuum_info || worker != NULL);
  assert (stop_after_vacuum_info || undo_data_ptr != NULL);
  assert (stop_after_vacuum_info || undo_data_size != NULL);

  if (!stop_after_vacuum_info)
    {
      *undo_data_ptr = NULL;
      *undo_data_size = 0;
      *is_file_dropped = false;
      if (is_skipped != NULL)
	{
	  *is_skipped = false;
	}
    }

  LSA_SET_NULL (&vacuum_info->prev_mvcc_op_log_lsa);
  VFID_SET_NULL (&vacuum_info->vfid);

  /* Get log record header */
  log_rec_header = LOG_GET_LOG_RECORD_HEADER (log_page_p, log_lsa_p);
  log_rec_type = log_rec_header->type;
  vacuum_read_log_add_aligned (thread_p, sizeof (*log_rec_header), log_lsa_p, log_page_p);

  if (log_rec_type == LOG_MVCC_UNDO_DATA)
    {
      /* Get log record mvcc_undo information */
      vacuum_read_advance_when_doesnt_fit (thread_p, sizeof (*mvcc_undo), log_lsa_p, log_page_p);
      mvcc_undo = (LOG_REC_MVCC_UNDO *) (log_page_p->area + log_lsa_p->offset);

      /* Get MVCCID */
      *mvccid = mvcc_undo->mvccid;

      /* Get record log data */
      *log_record_data = mvcc_undo->undo.data;

      /* Get undo data length */
      ulength = mvcc_undo->undo.length;

      /* Copy LSA for next MVCC operation */
      LSA_COPY (&vacuum_info->prev_mvcc_op_log_lsa, &mvcc_undo->vacuum_info.prev_mvcc_op_log_lsa);
      VFID_COPY (&vacuum_info->vfid, &mvcc_undo->vacuum_info.vfid);

      vacuum_read_log_add_aligned (thread_p, sizeof (*mvcc_undo), log_lsa_p, log_page_p);
    }
  else if (log_rec_type == LOG_MVCC_UNDOREDO_DATA || log_rec_type == LOG_MVCC_DIFF_UNDOREDO_DATA)
    {
      /* Get log record undoredo information */
      vacuum_read_advance_when_doesnt_fit (thread_p, sizeof (*mvcc_undoredo), log_lsa_p, log_page_p);
      mvcc_undoredo = (LOG_REC_MVCC_UNDOREDO *) (log_page_p->area + log_lsa_p->offset);

      /* Get MVCCID */
      *mvccid = mvcc_undoredo->mvccid;

      /* Get record log data */
      *log_record_data = mvcc_undoredo->undoredo.data;

      /* Get undo data length */
      ulength = mvcc_undoredo->undoredo.ulength;

      /* Copy LSA for next MVCC operation */
      LSA_COPY (&vacuum_info->prev_mvcc_op_log_lsa, &mvcc_undoredo->vacuum_info.prev_mvcc_op_log_lsa);
      VFID_COPY (&vacuum_info->vfid, &mvcc_undoredo->vacuum_info.vfid);

      vacuum_read_log_add_aligned (thread_p, sizeof (*mvcc_undoredo), log_lsa_p, log_page_p);
    }
  else if (log_rec_type == LOG_SYSOP_END)
    {
      /* Get system op mvcc undo information */
      vacuum_read_advance_when_doesnt_fit (thread_p, sizeof (*sysop_end), log_lsa_p, log_page_p);
      sysop_end = (LOG_REC_SYSOP_END *) (log_page_p->area + log_lsa_p->offset);
      if (sysop_end->type != LOG_SYSOP_END_LOGICAL_MVCC_UNDO)
	{
	  assert (false);
	  vacuum_er_log_error (VACUUM_ER_LOG_LOGGING, "%s", "invalid record type!");
	  return ER_FAILED;
	}

      mvcc_undo = &sysop_end->mvcc_undo;

      /* Get MVCCID */
      *mvccid = mvcc_undo->mvccid;

      /* Get record log data */
      *log_record_data = mvcc_undo->undo.data;

      /* Get undo data length */
      ulength = mvcc_undo->undo.length;

      /* Copy LSA for next MVCC operation */
      LSA_COPY (&vacuum_info->prev_mvcc_op_log_lsa, &mvcc_undo->vacuum_info.prev_mvcc_op_log_lsa);
      VFID_COPY (&vacuum_info->vfid, &mvcc_undo->vacuum_info.vfid);

      vacuum_read_log_add_aligned (thread_p, sizeof (*sysop_end), log_lsa_p, log_page_p);
    }
  else
    {
      /* Unexpected case */
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }

  if (stop_after_vacuum_info)
    {
      /* Vacuum info was already obtained. */
      return NO_ERROR;
    }

  /* Check if file was dropped before filtering so worker->drop_files_version stays synchronized with droppers. */
  if (worker->drop_files_version != vacuum_Dropped_files_version)
    {
      /* New files have been dropped. Droppers must wait until all running workers have been notified. Save new
       * version to let dropper know this worker noticed the changes. */

      /* But first, cleanup collected heap objects. */
      VFID vfid;
      VFID_COPY (&vfid, &vacuum_Last_dropped_vfid);
      vacuum_cleanup_collected_by_vfid (worker, &vfid);

      worker->drop_files_version = vacuum_Dropped_files_version;
      vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES | VACUUM_ER_LOG_WORKER,
		     "update min version to %d", worker->drop_files_version);
    }

  if (vacuum_process_log_record_should_skip (retry_heaps, log_record_data, vacuum_info, is_skipped))
    {
      return NO_ERROR;
    }

  if (!VFID_ISNULL (&vacuum_info->vfid))
    {
      /* Check if file is dropped */
      error_code = vacuum_is_file_dropped (thread_p, is_file_dropped, &vacuum_info->vfid, *mvccid);
      if (error_code != NO_ERROR)
	{
	  vacuum_check_shutdown_interruption (thread_p, error_code);
	  return error_code;
	}
      if (*is_file_dropped == true)
	{
	  return NO_ERROR;
	}
    }

  /* We are here because the file that will be vacuumed is not dropped. */
  if (!LOG_IS_MVCC_BTREE_OPERATION (log_record_data->rcvindex) && log_record_data->rcvindex != RVES_NOTIFY_VACUUM
      && log_record_data->rcvindex != RVOOS_NOTIFY_VACUUM)
    {
      /* No need to unpack undo data */
      return NO_ERROR;
    }

  /* We are here because undo data must be unpacked. */
  if (ZIP_CHECK (ulength))
    {
      /* Get real size */
      *undo_data_size = (int) GET_ZIP_LEN (ulength);
      is_zipped = true;
    }
  else
    {
      *undo_data_size = ulength;
    }

  if (log_lsa_p->offset + *undo_data_size < (int) LOGAREA_SIZE)
    {
      /* Set undo data pointer directly to log data */
      *undo_data_ptr = (char *) log_page_p->area + log_lsa_p->offset;
    }
  else
    {
      /* Undo data is found on several pages and needs to be copied to a contiguous area. */
      if (worker->undo_data_buffer_capacity < *undo_data_size)
	{
	  /* Not enough space to save all undo data. Expand worker's undo data buffer. */
#if defined (SERVER_MODE)
	  new_undo_data_buffer =
	    (char *) memseg_realloc (worker->scratch_heap_id, worker->undo_data_buffer, *undo_data_size);
#else
	  new_undo_data_buffer =
	    (char *) shmem_realloc_unlimited (SHMEM_ID_VACUUM, worker->undo_data_buffer, *undo_data_size);
#endif
	  if (new_undo_data_buffer == NULL)
	    {
	      /* the block stays unfinished */
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) * undo_data_size);
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	  /* Expand was successful, update worker. */
	  worker->undo_data_buffer = new_undo_data_buffer;
	  worker->undo_data_buffer_capacity = *undo_data_size;
	}
      /* Set undo data pointer to worker's undo data buffer. */
      *undo_data_ptr = worker->undo_data_buffer;

      /* Copy data to buffer. */
      vacuum_copy_data_from_log (thread_p, *undo_data_ptr, *undo_data_size, log_lsa_p, log_page_p);
    }

  if (is_zipped)
    {
      /* Unzip data */
      if (log_unzip (worker->log_zip_p, *undo_data_size, *undo_data_ptr))
	{
	  /* Update undo data pointer and size after unzipping. */
	  *undo_data_size = (int) worker->log_zip_p->data_length;
	  *undo_data_ptr = (char *) worker->log_zip_p->log_data;
	}
      else if (worker->log_zip_p->log_data == NULL)
	{
	  /* no memory: the block stays unfinished */
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      else
	{
	  vacuum_er_log_error (VACUUM_ER_LOG_WORKER, "%s", "Could not unzip undo data.");
	  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_process_log_record");
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}

#if defined (SERVER_MODE)
/*
 * vacuum_get_worker_min_dropped_files_version () - Get current minimum dropped files version seen by active
 *						    vacuum workers.
 *
 * return : Minimum dropped files version.
 */
static INT32
vacuum_get_worker_min_dropped_files_version (void)
{
  int i;
  INT32 min_version = -1;

  for (i = 0; i < VACUUM_MAX_WORKER_COUNT; i++)
    {
      /* Update minimum version if worker is active and its seen version is smaller than current minimum version (or if
       * minimum version is not initialized). */
      if (vacuum_Workers[i].state != VACUUM_WORKER_STATE_INACTIVE
	  && (min_version == -1
	      || vacuum_compare_dropped_files_version (min_version, vacuum_Workers[i].drop_files_version) > 0))
	{
	  /* Update overall minimum version. */
	  min_version = vacuum_Workers[i].drop_files_version;
	}
    }
  return min_version;
}
#endif // SERVER_MODE

/*
 * vacuum_compare_blockids () - Comparator function for blockid's stored in vacuum data. The comparator knows to
 *				filter any flags that mark block status.
 *
 * return    : 0 if entries are equal, negative if first entry is smaller and
 *	       positive if first entry is bigger.
 * ptr1 (in) : Pointer to first blockid.
 * ptr2 (in) : Pointer to second blockid.
 */
static int
vacuum_compare_blockids (const void *ptr1, const void *ptr2)
{
  /* Compare blockid's by removing any other flags. */
  return (int) (VACUUM_BLOCKID_WITHOUT_FLAGS (*((VACUUM_LOG_BLOCKID *) ptr1))
		- VACUUM_BLOCKID_WITHOUT_FLAGS (*((VACUUM_LOG_BLOCKID *) ptr2)));
}

/*
 * vacuum_data_load_and_recover () - Loads vacuum data from disk and recovers it.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 *
 * NOTE: Loading vacuum data should be done when the database is started,
 *	 before starting other vacuum routines.
 */
int
vacuum_data_load_and_recover (THREAD_ENTRY * thread_p)
{
  int error_code = NO_ERROR;
  VACUUM_DATA_ENTRY *entry = NULL;
  VACUUM_DATA_PAGE *data_page = NULL;
  VPID next_vpid;
  int i = 0;
  bool is_page_dirty;
  FILE_DESCRIPTORS fdes;

  assert_release (!VFID_ISNULL (&vacuum_Data.vacuum_data_file));

  error_code = file_descriptor_get (thread_p, &vacuum_Data.vacuum_data_file, &fdes);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error_code);
      goto end;
    }

  assert (!VPID_ISNULL (&fdes.vacuum_data.vpid_first));

  data_page = vacuum_fix_data_page (thread_p, &fdes.vacuum_data.vpid_first);
  if (data_page == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      goto end;
    }
  vacuum_Data.first_page = data_page;
  vacuum_Data.oldest_unvacuumed_mvccid = MVCCID_NULL;

  while (true)
    {
      is_page_dirty = false;
      if (data_page->index_unvacuumed >= 0)
	{
	  assert (data_page->index_unvacuumed < vacuum_Data.page_data_max_count);
	  assert (data_page->index_unvacuumed <= data_page->index_free);
	  for (i = data_page->index_unvacuumed; i < data_page->index_free; i++)
	    {
	      entry = &data_page->data[i];
	      if (entry->is_job_in_progress ())
		{
		  /* Reset in progress flag, mark the job as interrupted and update last_blockid. */
		  entry->set_interrupted ();
		  is_page_dirty = true;
		}
	    }
	}
      if (is_page_dirty)
	{
	  vacuum_set_dirty_data_page (thread_p, data_page, DONT_FREE);
	}
      VPID_COPY (&next_vpid, &data_page->next_page);
      if (VPID_ISNULL (&next_vpid))
	{
	  break;
	}
      vacuum_unfix_data_page (thread_p, data_page);
      data_page = vacuum_fix_data_page (thread_p, &next_vpid);
      if (data_page == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	  goto end;
	}
    }
  assert (data_page != NULL);
  /* Save last_page. */
  vacuum_Data.last_page = data_page;
  data_page = NULL;
  /* Get last_blockid. */
  if (vacuum_is_empty ())
    {
      VACUUM_LOG_BLOCKID log_blockid = logpb_last_complete_blockid ();

      if (log_blockid < 0)
	{
	  // we can be here if log has not yet passed first block. one case may be soon after copydb.
	  assert (log_blockid == VACUUM_NULL_LOG_BLOCKID);
	  const LOG_LSA prev_lsa = log_Gl.append.prev_lsa;

	  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
			 "vacuum_data_load_and_recover: do not update last_blockid; prev_lsa = %lld|%d",
			 (long long int) prev_lsa.pageid, (int) prev_lsa.offset);
	}
      else if (LSA_ISNULL (&vacuum_Data.recovery_lsa) && LSA_ISNULL (&log_Gl.hdr.mvcc_op_log_lsa))
	{
	  /* No recovery needed. This is used for 10.1 version to keep the functionality of the database.
	   * In this case, we are updating the last_blockid of the vacuum to the last block that was logged.
	   */
	  vacuum_Data.set_last_blockid (log_blockid);

	  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
			 "vacuum_data_load_and_recover: set last_blockid = %lld to logpb_last_complete_blockid ()",
			 (long long int) vacuum_Data.get_last_blockid ());
	}
      else
	{
	  /* Get the maximum between what is currently stored in vacuum and the value stored
	   * in the log_Gl header. After a long session in SA_MODE, the vacuum_Data.last_page->data->blockid will
	   * be outdated. Instead, SA_MODE updates log_Gl.hdr.vacuum_last_blockid before removing old archives.
	   * Both are null while no block of the log was vacuumed, after copydb or after emergency_patchlog -r created
	   * the log again; a session with vacuum disabled may still have moved the log past block 0. Then the last
	   * blockid stays null, as for a log that has not passed block 0, and block 0 is vacuumed too.
	   */
	  const VACUUM_LOG_BLOCKID last_blockid =
	    MAX (log_Gl.hdr.vacuum_last_blockid, vacuum_Data.last_page->data->blockid);
	  if (last_blockid != VACUUM_NULL_LOG_BLOCKID)
	    {
	      vacuum_Data.set_last_blockid (last_blockid);
	    }

	  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
			 "vacuum_data_load_and_recover: set last_blockid = %lld to MAX("
			 "log_Gl.hdr.vacuum_last_blockid=%lld, vacuum_Data.last_page->data->blockid=%lld)",
			 (long long int) vacuum_Data.get_last_blockid (),
			 (long long int) log_Gl.hdr.vacuum_last_blockid,
			 (long long int) vacuum_Data.last_page->data->blockid);
	}
    }
  else
    {
      /* Get last_blockid from last vacuum data entry. */
      INT16 last_block_index = (vacuum_Data.last_page->index_free <= 0) ? 0 : vacuum_Data.last_page->index_free - 1;
      vacuum_Data.set_last_blockid (vacuum_Data.last_page->data[last_block_index].blockid);

      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
		     "vacuum_data_load_and_recover: set last_blockid = %lld to last data blockid = %lld",
		     (long long int) vacuum_Data.get_last_blockid (),
		     (long long int) vacuum_Data.last_page->data[last_block_index].blockid);
    }

  vacuum_Data.is_loaded = true;

  /* get global oldest active MVCCID. */
  (void) log_Gl.mvcc_table.update_global_oldest_visible ();

  error_code = vacuum_recover_lost_block_data (thread_p);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }
  LSA_SET_NULL (&vacuum_Data.recovery_lsa);

  vacuum_Data.set_oldest_unvacuumed_on_boot ();
  vacuum_update_keep_from_log_pageid (thread_p);

#if !defined (NDEBUG)
  vacuum_verify_vacuum_data_page_fix_count (thread_p);
#endif /* !NDEBUG */

  /* note: this is called when server is started, after recovery. however, pages cannot remain fixed by current thread,
   *       they must be fixed by vacuum master. therefore, we'll save first and last vpids to vacuum_Data_load and unfix
   *       them here. */
  pgbuf_get_vpid ((PAGE_PTR) vacuum_Data.first_page, &vacuum_Data_load.vpid_first);
  pgbuf_get_vpid ((PAGE_PTR) vacuum_Data.last_page, &vacuum_Data_load.vpid_last);

end:

  if (data_page != NULL)
    {
      vacuum_unfix_data_page (thread_p, data_page);
    }
  vacuum_data_unload_first_and_last_page (thread_p);

  return error_code;
}

/*
 * vacuum_load_dropped_files_from_disk () - Loads dropped files from disk.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * vfid (in)	 : File identifier.
 */
int
vacuum_load_dropped_files_from_disk (THREAD_ENTRY * thread_p)
{
  VACUUM_DROPPED_FILES_PAGE *page = NULL;
  VPID vpid;
  INT16 page_count;
#if !defined (NDEBUG)
  VACUUM_TRACK_DROPPED_FILES *track_head = NULL, *track_tail = NULL;
  VACUUM_TRACK_DROPPED_FILES *track_new = NULL, *save_next = NULL;
#endif

  assert_release (!VFID_ISNULL (&vacuum_Dropped_files_vfid));

  if (vacuum_Dropped_files_loaded)
    {
      /* Already loaded */
      assert_release (!VPID_ISNULL (&vacuum_Dropped_files_vpid));
#if !defined (NDEBUG)
      assert_release (vacuum_Track_dropped_files != NULL);
#endif
      return NO_ERROR;
    }

  assert (!VPID_ISNULL (&vacuum_Dropped_files_vpid));

  /* Save total count. */
  if (vacuum_Dropped_files_count != 0)
    {
      assert (false);
      vacuum_Dropped_files_count = 0;
    }

  VPID_COPY (&vpid, &vacuum_Dropped_files_vpid);

  while (!VPID_ISNULL (&vpid))
    {
      page = vacuum_fix_dropped_entries_page (thread_p, &vpid, PGBUF_LATCH_READ);
      if (page == NULL)
	{
	  assert (false);
	  return ER_FAILED;
	}

      /* Get next page VPID and current page count */
      VPID_COPY (&vpid, &page->next_page);

      page_count = page->n_dropped_files;
      vacuum_Dropped_files_count += (INT32) page_count;

#if !defined (NDEBUG)
      track_new =
	(VACUUM_TRACK_DROPPED_FILES *) shmem_alloc_unlimited (SHMEM_ID_VACUUM, VACUUM_TRACK_DROPPED_FILES_SIZE);
      if (track_new == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, VACUUM_TRACK_DROPPED_FILES_SIZE);
	  for (track_new = track_head; track_new != NULL; track_new = save_next)
	    {
	      save_next = track_new->next_tracked_page;
	      shmem_free_and_init (track_new);
	    }
	  vacuum_unfix_dropped_entries_page (thread_p, page);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      memcpy (&track_new->dropped_data_page, page, DB_PAGESIZE);
      track_new->next_tracked_page = NULL;

      if (track_head == NULL)
	{
	  track_head = track_tail = track_new;
	}
      else
	{
	  assert (track_tail != NULL);
	  track_tail->next_tracked_page = track_new;
	  track_tail = track_new;
	}
#endif
      vacuum_unfix_dropped_entries_page (thread_p, page);
    }

#if !defined(NDEBUG)
  vacuum_Track_dropped_files = track_head;
#endif

  vacuum_Dropped_files_loaded = true;
  return NO_ERROR;
}

/*
 * vacuum_create_file_for_vacuum_data () - Create a disk file to keep vacuum data.
 *
 * return		   : Error code.
 * thread_p (in)	   : Thread entry.
 * vacuum_data_npages (in) : Number of vacuum data disk pages.
 * vacuum_data_vfid (out)  : Created file VFID.
 */
int
vacuum_create_file_for_vacuum_data (THREAD_ENTRY * thread_p, VFID * vacuum_data_vfid)
{
  VPID first_page_vpid;
  VACUUM_DATA_PAGE *data_page = NULL;
  PAGE_TYPE ptype = PAGE_VACUUM_DATA;
  FILE_DESCRIPTORS fdes;

  int error_code = NO_ERROR;

  /* Create disk file to keep vacuum data */
  error_code = file_create_with_npages (thread_p, FILE_VACUUM_DATA, 1, NULL, vacuum_data_vfid);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  error_code = file_alloc (thread_p, vacuum_data_vfid, file_init_page_type, &ptype, &first_page_vpid,
			   (PAGE_PTR *) (&data_page));
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  if (data_page == NULL)
    {
      assert_release (false);
      return ER_FAILED;
    }

  /* save in file descriptors to load when database is restarted */
  fdes.vacuum_data.vpid_first = first_page_vpid;
  error_code = file_descriptor_update (thread_p, vacuum_data_vfid, &fdes);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  vacuum_init_data_page_with_last_blockid (thread_p, data_page, 0);
  vacuum_unfix_data_page (thread_p, data_page);

  return NO_ERROR;
}

/*
 * vacuum_data_initialize_new_page () - Create new vacuum data page.
 *
 * return	      :	Void.
 * thread_p (in)      : Thread entry.
 * data_page (in)     : New vacuum data page pointer.
 * first_blockid (in) : Starting blockid.
 */
static void
vacuum_data_initialize_new_page (THREAD_ENTRY * thread_p, VACUUM_DATA_PAGE * data_page)
{
  memset (data_page, 0, DB_PAGESIZE);

  VPID_SET_NULL (&data_page->next_page);
  data_page->index_unvacuumed = 0;
  data_page->index_free = 0;

  pgbuf_set_page_ptype (thread_p, (PAGE_PTR) data_page, PAGE_VACUUM_DATA);

  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA, "Initialized " PGBUF_PAGE_STATE_MSG ("vacuum data page"),
		 PGBUF_PAGE_STATE_ARGS ((PAGE_PTR) data_page));
}

/*
 * vacuum_rv_redo_initialize_data_page () - Redo initialize vacuum data page.
 *
 * return	 : NO_ERROR.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_redo_initialize_data_page (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  VACUUM_DATA_PAGE *data_page = (VACUUM_DATA_PAGE *) rcv->pgptr;
  VACUUM_LOG_BLOCKID last_blockid = VACUUM_NULL_LOG_BLOCKID;

  assert (data_page != NULL);
  assert (rcv->length == sizeof (last_blockid));
  last_blockid = *((VACUUM_LOG_BLOCKID *) rcv->data);

  vacuum_data_initialize_new_page (thread_p, data_page);
  data_page->data->blockid = last_blockid;

  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);
  return NO_ERROR;
}

/*
 * vacuum_create_file_for_dropped_files () - Create a disk file to track dropped files for vacuum.
 *
 * return		  : Error code.
 * thread_p (in)	  : Thread entry.
 * vacuum_data_vfid (out) : Created file VFID.
 */
int
vacuum_create_file_for_dropped_files (THREAD_ENTRY * thread_p, VFID * dropped_files_vfid)
{
  VPID first_page_vpid;
  VACUUM_DROPPED_FILES_PAGE *dropped_files_page = NULL;
  PAGE_TYPE ptype = PAGE_DROPPED_FILES;
  int error_code = NO_ERROR;

  /* Create disk file to keep dropped files */
  error_code = file_create_with_npages (thread_p, FILE_DROPPED_FILES, 1, NULL, dropped_files_vfid);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  error_code = file_alloc_sticky_first_page (thread_p, dropped_files_vfid, file_init_page_type, &ptype,
					     &first_page_vpid, (PAGE_PTR *) (&dropped_files_page));
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  if (dropped_files_page == NULL)
    {
      assert (false);
      return ER_FAILED;
    }

  /* Initialize dropped files */
  /* Pack VPID of next page as NULL OID and count as 0 */
  VPID_SET_NULL (&dropped_files_page->next_page);
  dropped_files_page->n_dropped_files = 0;

  pgbuf_set_page_ptype (thread_p, (PAGE_PTR) dropped_files_page, PAGE_DROPPED_FILES);

  /* Set dirty page and free */
  vacuum_set_dirty_dropped_entries_page (thread_p, dropped_files_page, FREE);

  return NO_ERROR;
}

/*
 * vacuum_is_work_in_progress () - Returns true if there are any vacuum jobs running.
 *
 * return	 : True if there is any job in progress, false otherwise.
 * thread_p (in) : Thread entry.
 *
 * NOTE: If this is not called by the auto vacuum master thread, it is
 *	 recommended to obtain lock on vacuum data first.
 */
static bool
vacuum_is_work_in_progress (THREAD_ENTRY * thread_p)
{
#if defined (SERVER_MODE)
  int i;

  for (i = 0; i < VACUUM_MAX_WORKER_COUNT; i++)
    {
      if (vacuum_Workers[i].state != VACUUM_WORKER_STATE_INACTIVE)
	{
	  return true;
	}
    }

  /* No running jobs, return false */
  return false;
#else // not SERVER_MODE = SA_MODE
  return false;
#endif // not SERVER_MODE = SA_MODE
}

/*
 * vacuum_data_mark_finished () - Mark blocks already vacuumed (or interrupted).
 *
 * return	 : The count of jobs marked as finished.
 * thread_p (in) : Thread entry.
 * retries (in/out): When the interrupted blocks may run again, or NULL if nothing runs them again.
 */
static int
vacuum_data_mark_finished (THREAD_ENTRY * thread_p, vacuum_retry_schedule * retries)
{
#define TEMP_BUFFER_SIZE VACUUM_FINISHED_JOB_QUEUE_CAPACITY
  VACUUM_LOG_BLOCKID finished_blocks[TEMP_BUFFER_SIZE];
  VACUUM_LOG_BLOCKID blockid;
  VACUUM_LOG_BLOCKID page_unvacuumed_blockid;
  VACUUM_LOG_BLOCKID page_free_blockid;
  VACUUM_DATA_PAGE *data_page = NULL;
  VACUUM_DATA_PAGE *prev_data_page = NULL;
  VACUUM_DATA_ENTRY *data = NULL;
  VACUUM_DATA_ENTRY *page_unvacuumed_data = NULL;
  INT16 n_finished_blocks = 0;
  INT16 index = 0;
  INT16 page_start_index = 0;
  VPID next_vpid = VPID_INITIALIZER;

  /* Consume finished block ID's from queue. */
  /* Stop if too many blocks have been collected (> TEMP_BUFFER_SIZE). */
  while (n_finished_blocks < TEMP_BUFFER_SIZE
	 && vacuum_Finished_job_queue->consume (finished_blocks[n_finished_blocks]))
    {
      /* Increment consumed finished blocks. */
      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA, "Consumed from finished job queue %lld (flags %lld).",
		     (long long int) VACUUM_BLOCKID_WITHOUT_FLAGS (finished_blocks[n_finished_blocks]),
		     (long long int) VACUUM_BLOCKID_GET_FLAGS (finished_blocks[n_finished_blocks]));
      ++n_finished_blocks;
    }
  if (n_finished_blocks == 0)
    {
      /* No blocks. */
      return 0;
    }
  /* Sort consumed blocks. */
  qsort (finished_blocks, n_finished_blocks, sizeof (VACUUM_LOG_BLOCKID), vacuum_compare_blockids);

  /* Mark finished blocks in vacuum data. */

  /* Loop to mark all finished blocks in all affected pages. */
  index = 0;
  data_page = vacuum_Data.first_page;
  page_start_index = 0;
  assert (data_page->index_unvacuumed >= 0);
  page_unvacuumed_data = data_page->data + data_page->index_unvacuumed;
  page_unvacuumed_blockid = page_unvacuumed_data->get_blockid ();
  page_free_blockid = page_unvacuumed_blockid + (data_page->index_free - data_page->index_unvacuumed);
  assert (page_free_blockid == data_page->data[data_page->index_free - 1].get_blockid () + 1);
  while (true)
    {
      /* Loop until all blocks from current pages are marked. */
      while ((index < n_finished_blocks)
	     && ((blockid = VACUUM_BLOCKID_WITHOUT_FLAGS (finished_blocks[index])) < page_free_blockid))
	{
	  /* Update status for block. */
	  data = page_unvacuumed_data + (blockid - page_unvacuumed_blockid);
	  assert (data->get_blockid () == blockid);
	  assert (data->is_job_in_progress ());
	  if (VACUUM_BLOCK_STATUS_IS_VACUUMED (finished_blocks[index]))
	    {
	      /* Block has been vacuumed. */
	      data->set_vacuumed ();
	      if (retries != NULL)
		{
		  vacuum_retry_note_vacuumed (retries, blockid);
		}

	      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS,
			     "Mark block %lld as vacuumed.", (long long int) data->get_blockid ());
	    }
	  else
	    {
	      /* Block was not completely vacuumed. Job was interrupted. */
	      data->set_interrupted ();
	      if (retries != NULL)
		{
		  vacuum_retry_note_interrupted (retries, blockid);
		}

	      vacuum_er_log_warning (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS,
				     "Mark block %lld as interrupted.", (long long int) data->get_blockid ());
	    }
	  index++;
	}
      /* Finished marking blocks. */

      if (index == page_start_index)
	{
	  /* No changes in page. Nothing to do. */
	  /* Fall through. */
	}
      else
	{
	  /* Some blocks in page were changed. */

	  /* Update index_unvacuumed. */
	  while (data_page->index_unvacuumed < data_page->index_free && page_unvacuumed_data->is_vacuumed ())
	    {
	      page_unvacuumed_data++;
	      data_page->index_unvacuumed++;
	    }

	  if (data_page->index_unvacuumed == data_page->index_free)
	    {
	      /* Nothing left in page to be vacuumed. */

	      vacuum_data_empty_page (thread_p, prev_data_page, &data_page);
	      /* Should have advanced on next page. */
	      if (data_page == NULL)
		{
		  /* No next page */
		  if (prev_data_page != NULL)
		    {
		      vacuum_unfix_data_page (thread_p, prev_data_page);
		    }
		  if (n_finished_blocks > index)
		    {
		      /* something was wrong */
		      assert (false);
		      vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA, "%s",
					   "Finished blocks not found in vacuum data!!!!");
		      return n_finished_blocks;
		    }
		  else
		    {
		      /* Break loop. */
		      break;
		    }
		}
	      else
		{
		  /* Continue with new page. */
		  page_start_index = index;
		  assert (data_page->index_unvacuumed >= 0);
		  page_unvacuumed_data = data_page->data + data_page->index_unvacuumed;
		  page_unvacuumed_blockid = page_unvacuumed_data->get_blockid ();
		  page_free_blockid = page_unvacuumed_blockid + (data_page->index_free - data_page->index_unvacuumed);
		  continue;
		}
	    }
	  else
	    {
	      /* Page still has some data. */

	      if (VPID_ISNULL (&data_page->next_page))
		{
		  /* We remove first blocks that have been vacuumed. */
		  if (data_page->index_unvacuumed > 0)
		    {
		      /* Relocate everything at the start of the page. */
		      memmove (data_page->data, data_page->data + data_page->index_unvacuumed,
			       (data_page->index_free - data_page->index_unvacuumed) * sizeof (VACUUM_DATA_ENTRY));
		      data_page->index_free -= data_page->index_unvacuumed;
		      data_page->index_unvacuumed = 0;
		    }
		}

	      /* Log changes. */
	      log_append_redo_data2 (thread_p, RVVAC_DATA_FINISHED_BLOCKS, NULL, (PAGE_PTR) data_page, 0,
				     (index - page_start_index) * sizeof (VACUUM_LOG_BLOCKID),
				     &finished_blocks[page_start_index]);
	      vacuum_set_dirty_data_page (thread_p, data_page, DONT_FREE);
	    }
	}

      if (prev_data_page != NULL)
	{
	  vacuum_unfix_data_page (thread_p, prev_data_page);
	}
      if (index == n_finished_blocks)
	{
	  /* All finished blocks have been consumed. */
	  vacuum_unfix_data_page (thread_p, data_page);
	  break;
	}
      if (VPID_ISNULL (&data_page->next_page))
	{
	  assert (false);
	  vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA, "%s", "Finished blocks not found in vacuum data!!!!");
	  vacuum_unfix_data_page (thread_p, data_page);
	  return n_finished_blocks;
	}

      prev_data_page = data_page;
      VPID_COPY (&next_vpid, &data_page->next_page);
      data_page = vacuum_fix_data_page (thread_p, &next_vpid);
      if (data_page == NULL)
	{
	  assert_release (false);
	  vacuum_unfix_data_page (thread_p, prev_data_page);
	  return n_finished_blocks;
	}
      page_start_index = index;
      assert (data_page->index_unvacuumed >= 0);
      page_unvacuumed_data = data_page->data + data_page->index_unvacuumed;
      page_unvacuumed_blockid = page_unvacuumed_data->get_blockid ();
      page_free_blockid = page_unvacuumed_blockid + (data_page->index_free - data_page->index_unvacuumed);
    }
  assert (prev_data_page == NULL);

  /* We need to update vacuum_Data.keep_from_log_pageid in case archives must be purged. */
  vacuum_update_keep_from_log_pageid (thread_p);

  VACUUM_VERIFY_VACUUM_DATA (thread_p);
#if !defined (NDEBUG)
  vacuum_verify_vacuum_data_page_fix_count (thread_p);
#endif /* !NDEBUG */

  return n_finished_blocks;
#undef TEMP_BUFFER_SIZE
}

/*
 * vacuum_data_empty_page () - Handle empty vacuum data page.
 *
 * return	       : Void.
 * thread_p (in)       : Thread entry.
 * prev_data_page (in) : Previous vacuum data page.
 * data_page (in/out)  : Empty page as input, prev page as output..
 */
static void
vacuum_data_empty_page (THREAD_ENTRY * thread_p, VACUUM_DATA_PAGE * prev_data_page, VACUUM_DATA_PAGE ** data_page)
{
  FILE_DESCRIPTORS fdes_update;

  /* We can have three expected cases here:
   * 1. This is the last page. We won't deallocate, just reset the page (even if it is also first page).
   * 2. This is the first page and there are other pages too (case #1 covers first page = last page case).
   *    We will deallocate the page and update the first page.
   * 3. Page is not first and is not last. It must be deallocated.
   */
  assert (data_page != NULL && *data_page != NULL);
  assert ((*data_page)->index_unvacuumed == (*data_page)->index_free);

  if (*data_page == vacuum_Data.last_page)
    {
      /* Case 1. */
      /* Reset page. */
      vacuum_init_data_page_with_last_blockid (thread_p, *data_page, vacuum_Data.get_last_blockid ());

      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA,
		     "Last page, vpid = %d|%d, is empty and was reset. %s",
		     pgbuf_get_vpid_ptr ((PAGE_PTR) (*data_page))->volid,
		     pgbuf_get_vpid_ptr ((PAGE_PTR) (*data_page))->pageid,
		     vacuum_Data.first_page == vacuum_Data.last_page ?
		     "This is also first page." : "This is different from first page.");

      /* No next page */
      *data_page = NULL;
    }
  else if (*data_page == vacuum_Data.first_page)
    {
      /* Case 2. */
      VACUUM_DATA_PAGE *save_first_page = vacuum_Data.first_page;
      VPID save_first_vpid;

      *data_page = vacuum_fix_data_page (thread_p, &((*data_page)->next_page));
      if (*data_page == NULL)
	{
	  /* Unexpected. */
	  assert_release (false);
	  vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA, "%s", "Invalid vacuum data next_page!!!");
	  *data_page = vacuum_Data.first_page;
	  return;
	}

      /* save vpid of first page */
      pgbuf_get_vpid ((PAGE_PTR) save_first_page, &save_first_vpid);

      log_sysop_start (thread_p);

      /* update file descriptor for persistence */
      fdes_update.vacuum_data.vpid_first = save_first_page->next_page;
      if (file_descriptor_update (thread_p, &vacuum_Data.vacuum_data_file, &fdes_update) != NO_ERROR)
	{
	  assert_release (false);
	  vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA,
			       "Failed to update file descriptor!!! first vpid %d|%d", save_first_vpid.volid,
			       save_first_vpid.pageid);
	  log_sysop_abort (thread_p);

	  return;
	}

      /* change first_page */
      vacuum_Data.first_page = *data_page;
      vacuum_Data_load.vpid_first = save_first_page->next_page;

      /* Make sure the new first page is marked as dirty */
      vacuum_set_dirty_data_page (thread_p, vacuum_Data.first_page, DONT_FREE);
      /* Unfix old first page. */
      vacuum_unfix_data_page (thread_p, save_first_page);
      if (file_dealloc (thread_p, &vacuum_Data.vacuum_data_file, &save_first_vpid, FILE_VACUUM_DATA) != NO_ERROR)
	{
	  assert_release (false);
	  vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA,
			       "Failed to deallocate first page from vacuum data - %d|%d!!!",
			       save_first_vpid.volid, save_first_vpid.pageid);
	  log_sysop_abort (thread_p);

	  /* Revert first page change
	   * - this is just to handle somehow the case in release. Should never happen anyway.
	   */
	  save_first_page = vacuum_Data.first_page;
	  vacuum_Data.first_page = vacuum_fix_data_page (thread_p, &save_first_vpid);
	  vacuum_Data_load.vpid_first = save_first_vpid;
	  vacuum_unfix_data_page (thread_p, save_first_page);
	  *data_page = vacuum_Data.first_page;
	  return;
	}

      log_sysop_commit (thread_p);

      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA, "Changed first VPID from %d|%d to %d|%d.",
		     VPID_AS_ARGS (&save_first_vpid), VPID_AS_ARGS (&fdes_update.vacuum_data.vpid_first));
    }
  else
    {
      /* Case 3 */
      VPID save_page_vpid = VPID_INITIALIZER;
      VPID save_next_vpid = VPID_INITIALIZER;

      assert (*data_page != vacuum_Data.first_page && *data_page != vacuum_Data.last_page);

      /* We must have prev_data_page. */
      if (prev_data_page == NULL)
	{
	  assert_release (false);
	  vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA, "%s", "No previous data page is unexpected!!!");
	  vacuum_unfix_data_page (thread_p, *data_page);
	  return;
	}

      log_sysop_start (thread_p);

      /* Save link to next page. */
      VPID_COPY (&save_next_vpid, &(*data_page)->next_page);
      /* Save data page VPID. */
      pgbuf_get_vpid ((PAGE_PTR) (*data_page), &save_page_vpid);
      /* Unfix data page. */
      vacuum_unfix_data_page (thread_p, *data_page);
      /* Deallocate data page. */
      if (file_dealloc (thread_p, &vacuum_Data.vacuum_data_file, &save_page_vpid, FILE_VACUUM_DATA) != NO_ERROR)
	{
	  assert_release (false);
	  vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA,
			       "Failed to deallocate page from vacuum data - %d|%d!!!",
			       save_page_vpid.volid, save_page_vpid.pageid);
	  log_sysop_abort (thread_p);
	  return;
	}

      /* Update link in previous page. */
      log_append_undoredo_data2 (thread_p, RVVAC_DATA_SET_LINK, NULL, (PAGE_PTR) prev_data_page, 0, sizeof (VPID),
				 sizeof (VPID), &prev_data_page->next_page, &save_next_vpid);
      VPID_COPY (&prev_data_page->next_page, &save_next_vpid);
      vacuum_set_dirty_data_page (thread_p, prev_data_page, DONT_FREE);

      log_sysop_commit (thread_p);

      assert (*data_page == NULL);
      /* Move *data_page to next page. */
      assert (!VPID_ISNULL (&prev_data_page->next_page));
      *data_page = vacuum_fix_data_page (thread_p, &prev_data_page->next_page);
      assert (*data_page != NULL);
    }
}

/*
 * vacuum_rv_redo_data_finished () - Redo setting vacuum jobs as finished (or interrupted).
 *
 * return	 : NO_ERROR.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_redo_data_finished (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  const char *rcv_data_ptr = rcv->data;
  VACUUM_LOG_BLOCKID blockid;
  VACUUM_LOG_BLOCKID blockid_with_flags;
  VACUUM_LOG_BLOCKID page_unvacuumed_blockid;
  VACUUM_DATA_PAGE *data_page = (VACUUM_DATA_PAGE *) rcv->pgptr;
  int data_index;

  assert (data_page != NULL);

  page_unvacuumed_blockid = data_page->data[data_page->index_unvacuumed].get_blockid ();

  if (rcv_data_ptr != NULL)
    {
      while (rcv_data_ptr < (char *) rcv->data + rcv->length)
	{
	  assert (rcv_data_ptr + sizeof (VACUUM_LOG_BLOCKID) <= rcv->data + rcv->length);
	  blockid_with_flags = *((VACUUM_LOG_BLOCKID *) rcv_data_ptr);
	  blockid = VACUUM_BLOCKID_WITHOUT_FLAGS (blockid_with_flags);

	  assert (blockid >= page_unvacuumed_blockid);
	  data_index = (int) (blockid - page_unvacuumed_blockid) + data_page->index_unvacuumed;
	  assert (data_index < data_page->index_free);

	  if (VACUUM_BLOCK_STATUS_IS_VACUUMED (blockid_with_flags))
	    {
	      data_page->data[data_index].set_vacuumed ();
	    }
	  else
	    {
	      data_page->data[data_index].set_interrupted ();
	    }

	  rcv_data_ptr += sizeof (VACUUM_LOG_BLOCKID);
	}
      assert (rcv_data_ptr == rcv->data + rcv->length);
    }

  while (data_page->index_unvacuumed < data_page->index_free
	 && data_page->data[data_page->index_unvacuumed].is_vacuumed ())
    {
      data_page->index_unvacuumed++;
    }
  if (VPID_ISNULL (&data_page->next_page) && data_page->index_unvacuumed > 0)
    {
      /* Remove all vacuumed blocks. */
      if (data_page->index_free > data_page->index_unvacuumed)
	{
	  memmove (data_page->data, data_page->data + data_page->index_unvacuumed,
		   (data_page->index_free - data_page->index_unvacuumed) * sizeof (VACUUM_DATA_ENTRY));
	}
      data_page->index_free -= data_page->index_unvacuumed;
      data_page->index_unvacuumed = 0;
    }

  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);
  return NO_ERROR;
}

/*
 * vacuum_rv_redo_data_finished_dump () - Dump redo for setting vacuum jobs finished or interrupted.
 *
 * return      : Void.
 * fp (in)     : Output target.
 * length (in) : Recovery data length.
 * data (in)   : Recovery data.
 */
void
vacuum_rv_redo_data_finished_dump (FILE * fp, int length, void *data)
{
  const char *rcv_data_ptr = (const char *) data;
  VACUUM_LOG_BLOCKID blockid;
  VACUUM_LOG_BLOCKID blockid_with_flags;

  if (rcv_data_ptr != NULL)
    {
      fprintf (fp, " Set block status for vacuum data to : \n");
      while (rcv_data_ptr < (char *) data + length)
	{
	  assert (rcv_data_ptr + sizeof (VACUUM_LOG_BLOCKID) <= (char *) data + length);

	  blockid_with_flags = *((VACUUM_LOG_BLOCKID *) rcv_data_ptr);
	  blockid = VACUUM_BLOCKID_WITHOUT_FLAGS (blockid_with_flags);

	  if (VACUUM_BLOCK_STATUS_IS_VACUUMED (blockid_with_flags))
	    {
	      fprintf (fp, "   Blockid %lld: vacuumed. \n", (long long int) blockid);
	    }
	  else
	    {
	      fprintf (fp, "   Blockid %lld: available and interrupted. \n", (long long int) blockid);
	    }
	  rcv_data_ptr += sizeof (VACUUM_LOG_BLOCKID);
	}
    }
}

/*
 * vacuum_consume_buffer_log_blocks () - Append new blocks from log block data from buffer (if any).
 *
 * return	 : error code.
 * thread_p (in) : Thread entry.
 *
 * NOTE: In order to avoid synchronizing access on vacuum data for log
 *	 manager, information on new blocks is appended into a lock-free
 *	 buffer. This information can be later obtained and appended to
 *	 vacuum data.
 */
int
vacuum_consume_buffer_log_blocks (THREAD_ENTRY * thread_p)
{
#define MAX_PAGE_MAX_DATA_ENTRIES (IO_MAX_PAGE_SIZE / sizeof (VACUUM_DATA_ENTRY))
  VACUUM_DATA_ENTRY consumed_data;
  VACUUM_DATA_PAGE *data_page = NULL;
  VACUUM_DATA_ENTRY *page_free_data = NULL;
  VACUUM_DATA_ENTRY *save_page_free_data = NULL;
  VACUUM_LOG_BLOCKID next_blockid;
  PAGE_TYPE ptype = PAGE_VACUUM_DATA;
  bool is_sysop = false;
  bool was_vacuum_data_empty = false;

  int error_code = NO_ERROR;

  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      return NO_ERROR;
    }
  if (vacuum_Block_data_buffer == NULL)
    {
      /* Not initialized */
      assert (false);
      return NO_ERROR;
    }

  if (vacuum_Block_data_buffer->is_empty ())
    {
      /* empty */
      if (vacuum_is_empty ())
	{
	  // don't let vacuum data go too far back; try to update last blockid
	  // need to make sure that log_Gl.hdr.does_block_need_vacuum is not true; safest choice is to also hold
	  // log_Gl.prior_info.prior_lsa_mutex while doing it

	  if (log_Gl.hdr.does_block_need_vacuum)
	    {
	      // cannot update
	      return NO_ERROR;
	    }

          // *INDENT-OFF*
          std::unique_lock<std::mutex> ulock { log_Gl.prior_info.prior_lsa_mutex };
          // *INDENT-ON*
	  // need to double check log_Gl.hdr.does_block_need_vacuum while holding mutex
	  if (log_Gl.hdr.does_block_need_vacuum)
	    {
	      // cannot update
	      return NO_ERROR;
	    }
	  // check buffer again, it is possible that a new block was added
	  if (vacuum_Block_data_buffer->is_empty ())
	    {
	      // update last blockid
	      LOG_LSA log_lsa = log_Gl.prior_info.prior_lsa;
	      ulock.unlock ();	// unlock after reading prior_lsa

	      const VACUUM_LOG_BLOCKID LOG_BLOCK_TRAILING_DIFF = 2;
	      VACUUM_LOG_BLOCKID log_blockid = vacuum_get_log_blockid (log_lsa.pageid);

	      if (log_blockid > vacuum_Data.get_last_blockid () + LOG_BLOCK_TRAILING_DIFF)
		{
		  vacuum_Data.set_last_blockid (log_blockid - LOG_BLOCK_TRAILING_DIFF);
		  vacuum_data_empty_update_last_blockid (thread_p);
		  vacuum_update_keep_from_log_pageid (thread_p);
		  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA, "update last_blockid to %lld",
				 (long long int) vacuum_Data.get_last_blockid ());
		}
	      return NO_ERROR;
	    }
	  else
	    {
	      // fall through to consume buffer
	    }
	}
      else
	{
	  // last blockid remains last in vacuum data
	  return NO_ERROR;
	}
    }

  if (vacuum_Data.last_page == NULL)
    {
      assert_release (false);
      return ER_FAILED;
    }

  data_page = vacuum_Data.last_page;
  page_free_data = data_page->data + data_page->index_free;
  save_page_free_data = page_free_data;

  was_vacuum_data_empty = vacuum_is_empty ();

  while (vacuum_Block_data_buffer->consume (consumed_data))
    {
      assert (vacuum_Data.get_last_blockid () < consumed_data.blockid);

      /* Add all blocks after vacuum_Data.last_blockid to consumed_data.blockid. */
      for (next_blockid = vacuum_Data.get_last_blockid () + 1; next_blockid <= consumed_data.blockid; next_blockid++)
	{
	  if (data_page->index_free == vacuum_Data.page_data_max_count)
	    {
	      /* This page is full. */
	      /* Append a new page to vacuum data. */
	      VPID next_vpid = VPID_INITIALIZER;
	      VACUUM_DATA_PAGE *save_last_page = NULL;

	      /* Log changes in this page. */
	      if (page_free_data > save_page_free_data)
		{
		  log_append_redo_data2 (thread_p, RVVAC_DATA_APPEND_BLOCKS, NULL, (PAGE_PTR) data_page,
					 (PGLENGTH) (save_page_free_data - data_page->data),
					 CAST_BUFLEN (((char *) page_free_data)
						      - (char *) save_page_free_data), save_page_free_data);

		  vacuum_set_dirty_data_page (thread_p, data_page, DONT_FREE);
		}
	      else
		{
		  /* No changes in current page. */
		}

	      if (is_sysop)
		{
		  // more than one page in one iteration, now that's a performance
		  log_sysop_commit (thread_p);
		}

	      log_sysop_start (thread_p);
	      is_sysop = true;

	      error_code = file_alloc (thread_p, &vacuum_Data.vacuum_data_file, file_init_page_type, &ptype, &next_vpid,
				       (PAGE_PTR *) (&data_page));
	      if (error_code != NO_ERROR)
		{
		  /* Could not allocate new page. */
		  vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA, "%s",
				       "Could not allocate new page for vacuum data!!!!");
		  assert_release (false);
		  log_sysop_abort (thread_p);
		  return error_code;
		}
	      if (data_page == NULL)
		{
		  assert_release (false);
		  log_sysop_abort (thread_p);
		  return ER_FAILED;
		}
	      vacuum_init_data_page_with_last_blockid (thread_p, data_page, vacuum_Data.get_last_blockid ());

	      /* Change link in last page. */
	      VPID_COPY (&vacuum_Data.last_page->next_page, &next_vpid);
	      log_append_undoredo_data2 (thread_p, RVVAC_DATA_SET_LINK, NULL, (PAGE_PTR) vacuum_Data.last_page, 0,
					 0, sizeof (VPID), NULL, &next_vpid);
	      save_last_page = vacuum_Data.last_page;
	      vacuum_Data.last_page = data_page;
	      vacuum_set_dirty_data_page (thread_p, save_last_page, FREE);

	      // we cannot commit here. we should append some data blocks first.

	      page_free_data = data_page->data + data_page->index_free;
	      save_page_free_data = page_free_data;
	    }
	  assert (data_page->index_free < vacuum_Data.page_data_max_count);

	  if (data_page->index_unvacuumed == data_page->index_free && next_blockid < consumed_data.blockid)
	    {
	      /* Page is empty. We don't want to add a new block that does not require vacuum. */
	      assert (data_page->index_unvacuumed == 0);
	      next_blockid = consumed_data.blockid - 1;	// for will increment it to consumed_data.blockid
	      continue;
	    }

	  page_free_data->blockid = next_blockid;
	  if (next_blockid == consumed_data.blockid)
	    {
	      /* Copy block information from consumed data. */
	      assert (page_free_data->is_available ());	// starts as available
	      LSA_COPY (&page_free_data->start_lsa, &consumed_data.start_lsa);
	      page_free_data->newest_mvccid = consumed_data.newest_mvccid;
	      page_free_data->oldest_visible_mvccid = consumed_data.oldest_visible_mvccid;
	      assert (log_Gl.mvcc_table.get_global_oldest_visible () >= page_free_data->oldest_visible_mvccid);
#if !defined (NDEBUG)
	      /* Check that oldest_mvccid is not decreasing. */
	      if (data_page->index_free > 0)
		{
		  assert ((page_free_data - 1)->oldest_visible_mvccid <= page_free_data->oldest_visible_mvccid);
		  assert ((page_free_data - 1)->get_blockid () + 1 == page_free_data->get_blockid ());
		}
#endif /* !NDEBUG */

	      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA,
			     "Add block %lld, start_lsa=%lld|%d, oldest_visible_mvccid=%llu, newest_mvccid=%llu. "
			     "Hdr last blockid = %lld\n",
			     (long long int) page_free_data->get_blockid (),
			     (long long int) page_free_data->start_lsa.pageid, (int) page_free_data->start_lsa.offset,
			     (unsigned long long int) page_free_data->oldest_visible_mvccid,
			     (unsigned long long int) page_free_data->newest_mvccid,
			     (long long int) log_Gl.hdr.vacuum_last_blockid);
	    }
	  else
	    {
	      /* Mark the blocks with no MVCC operations as already vacuumed. */
	      page_free_data->set_vacuumed ();
	      LSA_SET_NULL (&page_free_data->start_lsa);
	      page_free_data->oldest_visible_mvccid = MVCCID_NULL;
	      page_free_data->newest_mvccid = MVCCID_NULL;

	      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA,
			     "Block %lld has no MVCC ops and is skipped (marked as vacuumed).",
			     (long long int) next_blockid);
	    }
	  vacuum_Data.set_last_blockid (next_blockid);

	  /* Move to next free data */
	  page_free_data++;
	  data_page->index_free++;
	}
    }

  if (was_vacuum_data_empty)
    {
      vacuum_update_keep_from_log_pageid (thread_p);
    }

  assert (data_page == vacuum_Data.last_page);
  if (save_page_free_data < page_free_data)
    {
      /* Log changes in current page. */
      log_append_redo_data2 (thread_p, RVVAC_DATA_APPEND_BLOCKS, NULL, (PAGE_PTR) data_page,
			     (PGLENGTH) (save_page_free_data - data_page->data),
			     CAST_BUFLEN (((char *) page_free_data) - (char *) save_page_free_data),
			     save_page_free_data);
      if (is_sysop)
	{
	  log_sysop_commit (thread_p);
	}
      vacuum_set_dirty_data_page (thread_p, data_page, DONT_FREE);
    }
  else
    {
      // no change
      if (is_sysop)
	{
	  // invalid situation; don't leak sysop
	  assert (false);
	  log_sysop_commit (thread_p);
	}
    }

  VACUUM_VERIFY_VACUUM_DATA (thread_p);
#if !defined (NDEBUG)
  vacuum_verify_vacuum_data_page_fix_count (thread_p);
#endif /* !NDEBUG */

  return NO_ERROR;
}

/*
 * vacuum_rv_undoredo_data_set_link () - Undoredo set link in vacuum data page.
 *
 * return	 : NO_ERROR.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_undoredo_data_set_link (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  VACUUM_DATA_PAGE *data_page = (VACUUM_DATA_PAGE *) rcv->pgptr;
  VPID *next_vpid = (VPID *) rcv->data;

  assert (data_page != NULL);

  if (next_vpid == NULL)
    {
      /* NULL link */
      VPID_SET_NULL (&data_page->next_page);
    }
  else
    {
      assert (rcv->length == sizeof (*next_vpid));
      VPID_COPY (&data_page->next_page, next_vpid);
    }
  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);
  return NO_ERROR;
}

/*
 * vacuum_rv_redo_data_set_link_dump () - Dump redo set link in vacuum data page
 *
 * return      : Void.
 * fp (in)     : Output target.
 * length (in) : Recovery data length.
 * data (in)   : Recovery data.
 */
void
vacuum_rv_undoredo_data_set_link_dump (FILE * fp, int length, void *data)
{
  if (data == NULL)
    {
      fprintf (fp, " Reset link in vacuum data page to -1|-1. \n");
    }
  else
    {
      fprintf (fp, " Set link in vacuum data page to %d|%d. \n", ((VPID *) data)->volid, ((VPID *) data)->pageid);
    }
}

/*
 * vacuum_rv_redo_append_data () - Redo append blocks to vacuum data.
 *
 * return	 : NO_ERROR.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_redo_append_data (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  VACUUM_DATA_PAGE *data_page = (VACUUM_DATA_PAGE *) rcv->pgptr;
  int n_blocks = rcv->length / sizeof (VACUUM_DATA_ENTRY);

  assert (data_page != NULL);
  assert (rcv->length > 0);
  assert ((n_blocks * (int) sizeof (VACUUM_DATA_ENTRY)) == rcv->length);
  assert (rcv->offset == data_page->index_free);

  memcpy (data_page->data + rcv->offset, rcv->data, n_blocks * sizeof (VACUUM_DATA_ENTRY));
  data_page->index_free += n_blocks;
  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);
  return NO_ERROR;
}

/*
 * vacuum_rv_redo_append_data_dump () - Dump redo append blocks to vacuum data.
 *
 * return      : Void.
 * fp (in)     : Output target.
 * length (in) : Recovery data length.
 * data (in)   : Recovery data.
 */
void
vacuum_rv_redo_append_data_dump (FILE * fp, int length, void *data)
{
  VACUUM_DATA_ENTRY *vacuum_data_entry = NULL;

  fprintf (fp, " Append log blocks to vacuum data : \n");
  vacuum_data_entry = (VACUUM_DATA_ENTRY *) data;
  while ((char *) vacuum_data_entry < (char *) data + length)
    {
      assert ((char *) (vacuum_data_entry + 1) <= (char *) data + length);

      fprintf (fp, "  { Blockid = %lld, Start_Lsa = %lld|%d, Oldest_MVCCID = %llu, Newest_MVCCID = %llu } \n",
	       (long long int) vacuum_data_entry->blockid, (long long int) vacuum_data_entry->start_lsa.pageid,
	       (int) vacuum_data_entry->start_lsa.offset,
	       (unsigned long long int) vacuum_data_entry->oldest_visible_mvccid,
	       (unsigned long long int) vacuum_data_entry->newest_mvccid);

      vacuum_data_entry++;
    }
}

/*
 * vacuum_recover_lost_block_data () - If and when server crashed, the block data buffer may have not been empty.
 *				       These blocks must be recovered by processing MVCC op log records and must be
 *				       added back to vacuum data. The same is done after a normal shutdown if the
 *				       block of the MVCC op log records cached in log header is two or more blocks
 *				       after the last block in vacuum data. The records span many blocks if they were
 *				       logged while vacuum was disabled.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 */
/*
 * vacuum_last_saved_entry_oldest_mvccid () - Oldest visible MVCCID of the last entry in vacuum data.
 *
 * return	 : The MVCCID, or MVCCID_NULL when vacuum data has no entry.
 * thread_p (in) : Thread entry.
 *
 * The last page is empty after all its entries were vacuumed while an earlier page may still hold some, so the pages
 * are walked from the first.
 */
static MVCCID
vacuum_last_saved_entry_oldest_mvccid (THREAD_ENTRY * thread_p)
{
  MVCCID oldest = MVCCID_NULL;
  VACUUM_DATA_PAGE *data_page = vacuum_Data.first_page;
  VPID next_vpid;

  while (data_page != NULL)
    {
      if (data_page->index_free > 0)
	{
	  oldest = data_page->data[data_page->index_free - 1].oldest_visible_mvccid;
	}
      VPID_COPY (&next_vpid, &data_page->next_page);
      vacuum_unfix_data_page (thread_p, data_page);
      if (VPID_ISNULL (&next_vpid))
	{
	  break;
	}
      data_page = vacuum_fix_data_page (thread_p, &next_vpid);
      if (data_page == NULL)
	{
	  /* Keep what was found; the caller only uses it to keep the rebuilt entries ordered. */
	  ASSERT_ERROR ();
	  er_clear ();
	  break;
	}
    }
  return oldest;
}

/*
 * vacuum_data_newest_mvccid () - Newest MVCCID of all entries in vacuum data.
 *
 * return	 : The MVCCID, or MVCCID_NULL when vacuum data has no entry.
 * thread_p (in) : Thread entry.
 */
static MVCCID
vacuum_data_newest_mvccid (THREAD_ENTRY * thread_p)
{
  MVCCID newest = MVCCID_NULL;
  VACUUM_DATA_PAGE *data_page = vacuum_Data.first_page;
  VPID next_vpid;
  INT16 i;

  while (data_page != NULL)
    {
      for (i = 0; i < data_page->index_free; i++)
	{
	  if (newest == MVCCID_NULL || MVCC_ID_PRECEDES (newest, data_page->data[i].newest_mvccid))
	    {
	      newest = data_page->data[i].newest_mvccid;
	    }
	}
      VPID_COPY (&next_vpid, &data_page->next_page);
      vacuum_unfix_data_page (thread_p, data_page);
      if (VPID_ISNULL (&next_vpid))
	{
	  break;
	}
      data_page = vacuum_fix_data_page (thread_p, &next_vpid);
      if (data_page == NULL)
	{
	  ASSERT_ERROR ();
	  er_clear ();
	  break;
	}
    }
  return newest;
}

/*
 * vacuum_collect_dropped_files_in_log () - Find the files dropped in the log that is not in vacuum data yet and keep
 *					    them in vacuum_Recovered_dropped_files.
 *
 * return	       : Error code.
 * thread_p (in)       : Thread entry.
 * first_blockid (in)  : First log block that is not in vacuum data.
 *
 * While vacuum is disabled, a dropped file is not added to the dropped files list (vacuum_rv_notify_dropped_file), so
 * its pages can be reused by another file while the blocks with its records are recovered here. Vacuum would then
 * process those records on the pages of the new file. The dropped files are found by walking the log forward:
 *   - a committed drop is the run postpone (LOG_SYSOP_END_LOGICAL_RUN_POSTPONE) of a RVVAC_NOTIFY_DROPPED_FILE
 *     postpone;
 *   - a rolled-back create is the compensate (LOG_SYSOP_END_LOGICAL_COMPENSATE) of a RVVAC_NOTIFY_DROPPED_FILE undo;
 *     the compensate LSA is the previous LSA in transaction of the undone record (log_rollback).
 * The MVCCID of a dropped file is one after the newest MVCCID logged before the drop. Every record of the dropped file
 * was logged before the drop (the drop waits for the other transactions on the file), so its MVCCID precedes. The
 * MVCCID of the next ID at recovery time is not used: the records of a new file that got the same VFID would be
 * taken as dropped.
 * The postpone record of a committed drop can precede the first block that vacuum still needs, and the archive with it
 * can be removed already (vacuum_min_log_pageid_to_keep). Such a drop is skipped without reading the postpone record:
 * every record of the file precedes it, so they are all in blocks vacuumed already.
 */
static int
vacuum_collect_dropped_files_in_log (THREAD_ENTRY * thread_p, VACUUM_LOG_BLOCKID first_blockid)
{
  char log_page_buf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
  char aux_page_buf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
  LOG_PAGE *log_page_p = (LOG_PAGE *) PTR_ALIGN (log_page_buf, MAX_ALIGNMENT);
  LOG_PAGE *aux_page_p = (LOG_PAGE *) PTR_ALIGN (aux_page_buf, MAX_ALIGNMENT);
  LOG_LSA log_lsa, copy_lsa;
  LOG_LSA end_lsa = log_Gl.hdr.append_lsa;
  LOG_RECORD_HEADER log_rec_header;
  VACUUM_DROPPED_FILES_RCV_DATA rcv_data;
  VACUUM_DROPPED_FILE dropped_file;
  MVCCID newest_mvccid;
  MVCCID mvccid;
  LOG_PAGEID keep_from_pageid;
  int error_code = NO_ERROR;
  struct created_file
  {
    TRANID trid;
    LOG_LSA prev_tranlsa;
    VFID vfid;
  };
  // *INDENT-OFF*
  cubmem::vector<created_file> created_files (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));
  // *INDENT-ON*

  newest_mvccid = vacuum_data_newest_mvccid (thread_p);
  /* the log before this page is not kept for vacuum (vacuum_update_keep_from_log_pageid) */
  if (vacuum_is_empty ())
    {
      keep_from_pageid = VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (first_blockid);
    }
  else
    {
      keep_from_pageid = VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (vacuum_Data.get_first_blockid ());
    }

  /* Find the first log record of the first block. */
  log_lsa.pageid = VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (first_blockid);
  log_lsa.offset = 0;
  while (true)
    {
      if (log_lsa.pageid > end_lsa.pageid)
	{
	  return NO_ERROR;
	}
      error_code = logpb_fetch_page (thread_p, &log_lsa, LOG_CS_SAFE_READER, log_page_p);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error_code;
	}
      if (log_page_p->hdr.offset != NULL_OFFSET)
	{
	  log_lsa.offset = log_page_p->hdr.offset;
	  break;
	}
      log_lsa.pageid++;
    }

  while (!LSA_ISNULL (&log_lsa) && LSA_LT (&log_lsa, &end_lsa))
    {
      if (log_page_p->hdr.logical_pageid != log_lsa.pageid)
	{
	  error_code = logpb_fetch_page (thread_p, &log_lsa, LOG_CS_SAFE_READER, log_page_p);
	  if (error_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      return error_code;
	    }
	}
      log_rec_header = *LOG_GET_LOG_RECORD_HEADER (log_page_p, &log_lsa);
      copy_lsa = log_lsa;
      LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_RECORD_HEADER), &copy_lsa, log_page_p);

      mvccid = MVCCID_NULL;
      VFID_SET_NULL (&dropped_file.vfid);
      switch (log_rec_header.type)
	{
	case LOG_MVCC_UNDO_DATA:
	  LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (LOG_REC_MVCC_UNDO), &copy_lsa, log_page_p);
	  mvccid = ((LOG_REC_MVCC_UNDO *) (log_page_p->area + copy_lsa.offset))->mvccid;
	  break;

	case LOG_MVCC_UNDOREDO_DATA:
	case LOG_MVCC_DIFF_UNDOREDO_DATA:
	  LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (LOG_REC_MVCC_UNDOREDO), &copy_lsa, log_page_p);
	  mvccid = ((LOG_REC_MVCC_UNDOREDO *) (log_page_p->area + copy_lsa.offset))->mvccid;
	  break;

	case LOG_MVCC_REDO_DATA:
	  LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (LOG_REC_MVCC_REDO), &copy_lsa, log_page_p);
	  mvccid = ((LOG_REC_MVCC_REDO *) (log_page_p->area + copy_lsa.offset))->mvccid;
	  break;

	case LOG_UNDO_DATA:
	  {
	    LOG_REC_UNDO undo;

	    LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (LOG_REC_UNDO), &copy_lsa, log_page_p);
	    undo = *(LOG_REC_UNDO *) (log_page_p->area + copy_lsa.offset);
	    if (undo.data.rcvindex == RVVAC_NOTIFY_DROPPED_FILE)
	      {
		/* a created file; dropped if this record is undone */
		assert (!ZIP_CHECK (undo.length) && undo.length == (int) sizeof (rcv_data));
		LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_REC_UNDO), &copy_lsa, log_page_p);
		logpb_copy_from_log (thread_p, (char *) &rcv_data, sizeof (rcv_data), &copy_lsa, log_page_p);
		/* *INDENT-OFF* */
		created_files.push_back ({log_rec_header.trid, log_rec_header.prev_tranlsa, rcv_data.vfid});
		/* *INDENT-ON* */
	      }
	  }
	  break;

	case LOG_SYSOP_END:
	  {
	    LOG_REC_SYSOP_END sysop_end;

	    LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (LOG_REC_SYSOP_END), &copy_lsa, log_page_p);
	    sysop_end = *(LOG_REC_SYSOP_END *) (log_page_p->area + copy_lsa.offset);
	    if (sysop_end.type == LOG_SYSOP_END_LOGICAL_MVCC_UNDO)
	      {
		mvccid = sysop_end.mvcc_undo.mvccid;
	      }
	    else if (sysop_end.type == LOG_SYSOP_END_LOGICAL_RUN_POSTPONE)
	      {
		/* read the postpone record that was run */
		LOG_REC_REDO redo;
		LOG_RECORD_HEADER posp_header;

		copy_lsa = sysop_end.run_postpone.postpone_lsa;
		if (copy_lsa.pageid < keep_from_pageid)
		  {
		    /* the records of the file, if dropped, are all vacuumed and the postpone log may be removed */
		    break;
		  }
		error_code = logpb_fetch_page (thread_p, &copy_lsa, LOG_CS_SAFE_READER, aux_page_p);
		if (error_code != NO_ERROR)
		  {
		    ASSERT_ERROR ();
		    return error_code;
		  }
		posp_header = *LOG_GET_LOG_RECORD_HEADER (aux_page_p, &copy_lsa);
		if (posp_header.type != LOG_POSTPONE)
		  {
		    assert (false);
		    break;
		  }
		LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_RECORD_HEADER), &copy_lsa, aux_page_p);
		LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (LOG_REC_REDO), &copy_lsa, aux_page_p);
		redo = *(LOG_REC_REDO *) (aux_page_p->area + copy_lsa.offset);
		if (redo.data.rcvindex == RVVAC_NOTIFY_DROPPED_FILE)
		  {
		    assert (!ZIP_CHECK (redo.length) && redo.length == (int) sizeof (rcv_data));
		    LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_REC_REDO), &copy_lsa, aux_page_p);
		    logpb_copy_from_log (thread_p, (char *) &rcv_data, sizeof (rcv_data), &copy_lsa, aux_page_p);
		    dropped_file.vfid = rcv_data.vfid;
		  }
	      }
	    else if (sysop_end.type == LOG_SYSOP_END_LOGICAL_COMPENSATE)
	      {
		for (size_t i = 0; i < created_files.size (); i++)
		  {
		    if (created_files[i].trid == log_rec_header.trid
			&& LSA_EQ (&created_files[i].prev_tranlsa, &sysop_end.compensate_lsa))
		      {
			dropped_file.vfid = created_files[i].vfid;
			created_files.erase (created_files.begin () + i);
			break;
		      }
		  }
	      }
	  }
	  break;

	default:
	  break;
	}

      if (MVCCID_IS_VALID (mvccid) && (newest_mvccid == MVCCID_NULL || MVCC_ID_PRECEDES (newest_mvccid, mvccid)))
	{
	  newest_mvccid = mvccid;
	}
      if (!VFID_ISNULL (&dropped_file.vfid) && MVCCID_IS_VALID (newest_mvccid))
	{
	  /* with no MVCCID logged before, no record of the file can be vacuumed */
	  dropped_file.mvccid = newest_mvccid;
	  MVCCID_FORWARD (dropped_file.mvccid);
	  vacuum_Recovered_dropped_files.push_back (dropped_file);
	  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES | VACUUM_ER_LOG_RECOVERY,
			 "found dropped file %d|%d at lsa %lld|%d, mvccid = %llu", VFID_AS_ARGS (&dropped_file.vfid),
			 LSA_AS_ARGS (&log_lsa), (unsigned long long int) dropped_file.mvccid);
	}

      log_lsa = log_rec_header.forw_lsa;
    }

  return NO_ERROR;
}

/*
 * vacuum_add_recovered_dropped_files () - Add the files found by vacuum_collect_dropped_files_in_log () to the dropped
 *					   files list. An entry already newer in the list is kept.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 */
static int
vacuum_add_recovered_dropped_files (THREAD_ENTRY * thread_p)
{
  int error_code = NO_ERROR;
  bool is_newer_in_list;
  MVCCID prev_mvccid;
  bool claimed_worker = false;
  int save_tran_index = NULL_TRAN_INDEX;

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  // *INDENT-OFF*
  for (VACUUM_DROPPED_FILE &dropped_file : vacuum_Recovered_dropped_files)
    {
      /* the entry in list is not older if the MVCCID before this one precedes it */
      assert (MVCC_ID_PRECEDES (MVCCID_FIRST, dropped_file.mvccid));
      prev_mvccid = dropped_file.mvccid - 1;
      error_code = vacuum_find_dropped_file (thread_p, &is_newer_in_list, &dropped_file.vfid, prev_mvccid);
      if (error_code != NO_ERROR)
	{
	  break;
	}
      if (is_newer_in_list)
	{
	  continue;
	}

      if (!claimed_worker && thread_p->get_system_tdes () == NULL)
	{
	  /* the boot thread runs as the system transaction that cannot start a system operation; borrow a system
	   * worker transaction like the vacuum threads do */
	  save_tran_index = thread_p->tran_index;
	  thread_p->claim_system_worker ();
	  claimed_worker = true;
	}

      log_sysop_start (thread_p);
      error_code = vacuum_add_dropped_file (thread_p, &dropped_file.vfid, dropped_file.mvccid);
      if (error_code != NO_ERROR)
	{
	  log_sysop_abort (thread_p);
	  break;
	}
      log_sysop_commit (thread_p);
    }
  // *INDENT-ON*

  if (claimed_worker)
    {
      thread_p->retire_system_worker ();
      thread_p->tran_index = save_tran_index;
    }

  vacuum_Recovered_dropped_files.clear ();
  return error_code;
}

static int
vacuum_recover_lost_block_data (THREAD_ENTRY * thread_p)
{
  int error_code = NO_ERROR;
  char log_page_buf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
  LOG_LSA log_lsa;
  LOG_PAGE *log_page_p = NULL;
  LOG_PAGEID stop_at_pageid;
  VACUUM_DATA_ENTRY data;
  LOG_DATA dummy_log_data;
  LOG_VACUUM_INFO vacuum_info;
  MVCCID mvccid;
  VACUUM_LOG_BLOCKID crt_blockid;
  LOG_LSA mvcc_op_log_lsa = LSA_INITIALIZER;
  MVCCID current_block_oldest_visible_mvccid = MVCCID_NULL;
  MVCCID current_block_newest_mvccid = MVCCID_NULL;
  bool restore_log_header = false;
  MVCCID notify_oldest_floor = MVCCID_NULL;
  MVCCID global_oldest_visible = MVCCID_NULL;

  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
		 "vacuum_recover_lost_block_data, lsa = %lld|%d, global_oldest_visible_mvccid = %llu",
		 LSA_AS_ARGS (&vacuum_Data.recovery_lsa),
		 (unsigned long long int) log_Gl.mvcc_table.get_global_oldest_visible ());
  if (LSA_ISNULL (&vacuum_Data.recovery_lsa))
    {
      /* No recovery was done. The MVCC op log records that are not in vacuum data yet are those cached in log header.
       * They normally fit in one block, which is handed to vacuum data once the log moves to the next block. But while
       * vacuum is disabled, no block is handed over and the cache keeps growing over many blocks. A single entry made
       * from the cache would vacuum only the last block, so split the records into blocks here, the same way as after
       * a crash. If the cached block is next to the last block in vacuum data, all records are in that one block.
       * The cached block can also be two blocks after the last block with vacuum enabled, when the last block was
       * moved forward on empty vacuum data (vacuum_consume_buffer_log_blocks). Then the walk finds only the cached
       * block.
       * The walk reads the log, so it is skipped when the TDE key is not loaded: the log pages of encrypted tables
       * cannot be read then, and the server must still start (vacuum dispatches no job until the key is loaded).
       * Then the cache stays in log header as before. */
      if (!log_Gl.hdr.does_block_need_vacuum || !tde_is_loaded ()
	  || vacuum_get_log_blockid (log_Gl.hdr.mvcc_op_log_lsa.pageid) <= vacuum_Data.get_last_blockid () + 1)
	{
	  return NO_ERROR;
	}
    }

  /* Initialize log_page_p. */
  log_page_p = (LOG_PAGE *) PTR_ALIGN (log_page_buf, MAX_ALIGNMENT);
  log_page_p->hdr.logical_pageid = NULL_PAGEID;
  log_page_p->hdr.offset = NULL_OFFSET;

  if (LSA_ISNULL (&log_Gl.hdr.mvcc_op_log_lsa))
    {
      /* We need to search for an MVCC op log record to start recovering lost blocks. */
      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY, "%s",
		     "vacuum_recover_lost_block_data, log_Gl.hdr.mvcc_op_log_lsa is null ");

      /* todo: Find a better stopping point for this!! */
      /* Stop search if search reaches blocks already in vacuum data. */
      stop_at_pageid = VACUUM_LAST_LOG_PAGEID_IN_BLOCK (vacuum_Data.get_last_blockid ());
      error_code = vacuum_find_last_mvcc_op_log_lsa (thread_p, &vacuum_Data.recovery_lsa, stop_at_pageid,
						     LOG_CS_SAFE_READER, &mvcc_op_log_lsa);
      if (error_code != NO_ERROR)
	{
	  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_recover_lost_block_data");
	  return ER_FAILED;
	}
      if (LSA_ISNULL (&mvcc_op_log_lsa))
	{
	  /* Vacuum data was reached, so there is nothing to recover. */
	  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY, "%s",
			 "vacuum_recover_lost_block_data, nothing to recovery ");
	  return NO_ERROR;
	}
    }
  else if (vacuum_get_log_blockid (log_Gl.hdr.mvcc_op_log_lsa.pageid) <= vacuum_Data.get_last_blockid ())
    {
      /* Already in vacuum data. */
      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
		     "vacuum_recover_lost_block_data, mvcc_op_log_lsa %lld|%d is already in vacuum data "
		     "(last blockid = %lld) ", LSA_AS_ARGS (&log_Gl.hdr.mvcc_op_log_lsa),
		     (long long int) vacuum_Data.get_last_blockid ());
      logpb_vacuum_reset_log_header_cache (thread_p, &log_Gl.hdr);
      return NO_ERROR;
    }
  else
    {
      LSA_COPY (&mvcc_op_log_lsa, &log_Gl.hdr.mvcc_op_log_lsa);
    }
  assert (!LSA_ISNULL (&mvcc_op_log_lsa));

  // reset header; info will be restored if last block is not consumed.
  logpb_vacuum_reset_log_header_cache (thread_p, &log_Gl.hdr);

  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
		 "vacuum_recover_lost_block_data, start recovering from %lld|%d ", LSA_AS_ARGS (&mvcc_op_log_lsa));

  /* Start recovering blocks. */
  crt_blockid = vacuum_get_log_blockid (mvcc_op_log_lsa.pageid);
  LSA_COPY (&log_lsa, &mvcc_op_log_lsa);

  // stack used to produce in reverse order data for vacuum_Block_data_buffer circular queue
  /* *INDENT-OFF* */
  cubmem::stack<VACUUM_DATA_ENTRY> vacuum_block_data_buffer_stack (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));
  /* *INDENT-ON* */

  /* we don't reset data.oldest_visible_mvccid between blocks. we need to maintain ordered oldest_visible_mvccid's, and
   * if a block + 1 MVCCID is smaller than all MVCCID's in block, then it must have been active (and probably suspended)
   * while block was logged. therefore, we must keep it. */
  data.oldest_visible_mvccid = MVCCID_NULL;
  notify_oldest_floor = vacuum_last_saved_entry_oldest_mvccid (thread_p);
  global_oldest_visible = log_Gl.mvcc_table.get_global_oldest_visible ();
  while (crt_blockid > vacuum_Data.get_last_blockid ())
    {
      /* Stop recovering this block when previous block is reached. */
      stop_at_pageid = VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (crt_blockid) - 1;
      /* Initialize this block data. */
      data.blockid = crt_blockid;
      LSA_COPY (&data.start_lsa, &log_lsa);
      /* inherit data.oldest_visible_mvccid */
      data.newest_mvccid = MVCCID_NULL;
      /* Loop through MVCC op log records in this block. */
      while (log_lsa.pageid > stop_at_pageid)
	{
	  if (log_page_p->hdr.logical_pageid != log_lsa.pageid)
	    {
	      error_code = logpb_fetch_page (thread_p, &log_lsa, LOG_CS_SAFE_READER, log_page_p);
	      if (error_code != NO_ERROR)
		{
		  ASSERT_ERROR ();
		  logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_recover_lost_block_data");
		  return ER_FAILED;
		}
	    }
	  /* Process this log record. */
	  error_code =
	    vacuum_process_log_record (thread_p, NULL, &log_lsa, log_page_p, &dummy_log_data, &mvccid, NULL, NULL,
				       &vacuum_info, NULL, true, NULL, NULL);
	  if (error_code != NO_ERROR)
	    {
	      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_recover_lost_block_data");
	      return error_code;
	    }
	  /* Update oldest/newest MVCCID. A notify's MVCCID may precede the block's oldest visible MVCCID at run time
	   * (see vacuum_process_log_block), so it does not lower the oldest. When it is the first record seen, the
	   * oldest starts at the oldest of the last saved entry if that is newer. The run-time oldest of this block was
	   * not older than that entry's, so the entries stay ordered and the oldest does not pass its run-time value. */
	  if (dummy_log_data.rcvindex == RVOOS_NOTIFY_VACUUM)
	    {
	      if (data.oldest_visible_mvccid == MVCCID_NULL)
		{
		  data.oldest_visible_mvccid = mvccid;
		  if (MVCCID_IS_VALID (notify_oldest_floor) && MVCC_ID_PRECEDES (mvccid, notify_oldest_floor))
		    {
		      data.oldest_visible_mvccid = notify_oldest_floor;
		    }
		}
	    }
	  else if (data.oldest_visible_mvccid == MVCCID_NULL || MVCC_ID_PRECEDES (mvccid, data.oldest_visible_mvccid))
	    {
	      data.oldest_visible_mvccid = mvccid;
	    }
	  if (data.newest_mvccid == MVCCID_NULL || MVCC_ID_PRECEDES (data.newest_mvccid, mvccid))
	    {
	      data.newest_mvccid = mvccid;
	    }
	  LSA_COPY (&log_lsa, &vacuum_info.prev_mvcc_op_log_lsa);
	}

      /* A transaction restored in the 2PC prepared state is active again, and the global oldest visible MVCCID is not
       * newer than its MVCCID. Its records may be in an earlier block, so the MVCCIDs of this block do not show it,
       * but it was active when this block was logged: the run-time oldest of the block was not newer than it either.
       * Bounding by the global oldest keeps the entries ordered: the oldest of the last saved entry was not newer than
       * the global oldest when that block was logged, and the global oldest now is not older than that. A transaction
       * restored here was active then, so its MVCCID was not older than that global oldest, or it started later, with a
       * newer MVCCID. vacuum_verify_vacuum_data_debug () checks the same for the saved entries. */
      if (MVCCID_IS_VALID (global_oldest_visible)
	  && MVCC_ID_PRECEDES (global_oldest_visible, data.oldest_visible_mvccid))
	{
	  data.oldest_visible_mvccid = global_oldest_visible;
	}

      if (data.blockid == vacuum_get_log_blockid (log_Gl.prior_info.prior_lsa.load ().pageid))
	{
	  /* restored to log header after the older blocks are produced */
	  current_block_oldest_visible_mvccid = data.oldest_visible_mvccid;
	  current_block_newest_mvccid = data.newest_mvccid;
	  restore_log_header = true;
	}
      else
	{
	  vacuum_block_data_buffer_stack.push (data);
	}

      crt_blockid = vacuum_get_log_blockid (log_lsa.pageid);
    }

  /* Records of the recovered blocks may belong to files dropped while vacuum was disabled. */
  error_code = vacuum_collect_dropped_files_in_log (thread_p, vacuum_Data.get_last_blockid () + 1);
  if (error_code != NO_ERROR)
    {
      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_recover_lost_block_data");
      return error_code;
    }
  /* Add them before producing the blocks. The next restart looks for dropped files only after the last block in vacuum
   * data, so once a recovered block is logged into vacuum data, the dropped files must already be logged before it. If
   * the server stops between the two, the next restart finds the files again and keeps the entries already added. */
  error_code = vacuum_add_recovered_dropped_files (thread_p);
  if (error_code != NO_ERROR)
    {
      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_recover_lost_block_data");
      return error_code;
    }

  /* Produce recovered blocks, oldest first. There can be more blocks than the buffer holds (vacuum was disabled for
   * long), so consume the buffer into vacuum data whenever it is full. The log header is restored only afterwards:
   * if it held the current block while consuming, a log block change could produce that block ahead of older ones. */
  thread_type tt;
  vacuum_convert_thread_to_master (thread_p, tt);
  while (!vacuum_block_data_buffer_stack.empty ())
    {
      if (vacuum_Block_data_buffer->produce_to_ring (vacuum_block_data_buffer_stack.top ()))
	{
	  vacuum_block_data_buffer_stack.pop ();
	  continue;
	}
      /* the ring is full */
      error_code = vacuum_consume_buffer_log_blocks (thread_p);
      if (error_code != NO_ERROR)
	{
	  break;
	}
    }

  if (error_code == NO_ERROR && restore_log_header)
    {
      log_Gl.hdr.oldest_visible_mvccid = current_block_oldest_visible_mvccid;
      log_Gl.hdr.newest_block_mvccid = current_block_newest_mvccid;
      log_Gl.hdr.does_block_need_vacuum = true;
      log_Gl.hdr.mvcc_op_log_lsa = mvcc_op_log_lsa;

      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
		     "Restore log global cached info: \n\t mvcc_op_log_lsa = %lld|%d \n"
		     "\t oldest_visible_mvccid = %llu \n\t newest_block_mvccid = %llu ",
		     LSA_AS_ARGS (&log_Gl.hdr.mvcc_op_log_lsa),
		     (unsigned long long int) log_Gl.hdr.oldest_visible_mvccid,
		     (unsigned long long int) log_Gl.hdr.newest_block_mvccid);
    }

  /* Consume recovered blocks. */
  if (error_code == NO_ERROR)
    {
      error_code = vacuum_consume_buffer_log_blocks (thread_p);
    }
  if (error_code != NO_ERROR)
    {
      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_recover_lost_block_data");
    }
  vacuum_restore_thread (thread_p, tt);

  return error_code;
}

/*
 * vacuum_get_log_blockid () - Compute blockid for given log pageid.
 *
 * return      : Log blockid.
 * pageid (in) : Log pageid.
 */
VACUUM_LOG_BLOCKID
vacuum_get_log_blockid (LOG_PAGEID pageid)
{
  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM) || pageid == NULL_PAGEID)
    {
      return VACUUM_NULL_LOG_BLOCKID;
    }

  assert (vacuum_Data.log_block_npages != 0);

  return pageid / vacuum_Data.log_block_npages;
}

/*
 * vacuum_min_log_pageid_to_keep () - Get the minimum log pageid required to execute vacuum.
 *				      See vacuum_update_keep_from_log_pageid.
 *
 * return	 : LOG Page identifier for first log page that should be processed by vacuum.
 * thread_p (in) : Thread entry.
 */
LOG_PAGEID
vacuum_min_log_pageid_to_keep (THREAD_ENTRY * thread_p)
{
  /* Return first pageid from first block in vacuum data table */
  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      /* this is for debug, suppress log archive purging. */
      return 0;
    }
#if defined (SA_MODE)
  if (vacuum_Data.is_vacuum_complete)
    {
      /* no log archives are needed for vacuum any longer. */
      return NULL_PAGEID;
    }
#endif /* defined (SA_MODE) */
  return vacuum_Data.keep_from_log_pageid;
}

/*
 * vacuum_is_safe_to_remove_archives () - Is safe to remove archives? Not until keep_from_log_pageid has been updated
 *                                        at least once.
 *
 * return    : is safe?
 */
bool
vacuum_is_safe_to_remove_archives (void)
{
  return vacuum_Data.is_archive_removal_safe;
}

/*
 * vacuum_rv_redo_start_job () - Redo start vacuum job.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_redo_start_job (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  VACUUM_DATA_PAGE *data_page = (VACUUM_DATA_PAGE *) rcv->pgptr;

  assert (data_page != NULL);
  assert (rcv->offset >= 0 && rcv->offset < vacuum_Data.page_data_max_count);

  /* Start job is marked by in progress flag in blockid. */
  data_page->data[rcv->offset].set_job_in_progress ();

  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);

  return NO_ERROR;
}

/*
 * vacuum_update_keep_from_log_pageid () - Update vacuum_Data.keep_from_log_pageid.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 */
static void
vacuum_update_keep_from_log_pageid (THREAD_ENTRY * thread_p)
{
  /* vacuum_Data.keep_from_log_pageid should keep first page in first block not yet vacuumed, so that archive purger
   * does not remove log required for vacuum.
   * If vacuum data is empty, then all blocks until (and including) vacuum_Data.last_blockid have been
   * vacuumed, and first page belonging to next block must be preserved (this is most likely in the active area of the
   * log, but not always).
   * If vacuum data is not empty, then we need to preserve the log starting with the first page of first unvacuumed
   * block.
   */
  if (vacuum_is_empty ())
    {
      // keep starting with next after last_blockid ()
      vacuum_Data.keep_from_log_pageid = VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (vacuum_Data.get_last_blockid () + 1);
    }
  else
    {
      vacuum_Data.keep_from_log_pageid = VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (vacuum_Data.get_first_blockid ());
    }

  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA,
		 "Update keep_from_log_pageid to %lld ", (long long int) vacuum_Data.keep_from_log_pageid);

  if (!vacuum_Data.is_archive_removal_safe)
    {
      /* remove archives that have been blocked up to this point. */
      vacuum_Data.is_archive_removal_safe = true;
    }
}

/*
 * vacuum_compare_dropped_files () - Compare two file identifiers.
 *
 * return    : Positive if the first argument is bigger, negative if it is smaller and 0 if arguments are equal.
 * a (in)    : Pointer to a file identifier.
 * b (in)    : Pointer to a a file identifier.
 */
static int
vacuum_compare_dropped_files (const void *a, const void *b)
{
  VFID *file_a = (VFID *) a;
  VFID *file_b = (VFID *) b;
  INT32 diff_fileid;

  assert (a != NULL && b != NULL);

  diff_fileid = file_a->fileid - file_b->fileid;
  if (diff_fileid != 0)
    {
      return (int) diff_fileid;
    }

  return (int) (file_a->volid - file_b->volid);
}

/*
 * vacuum_add_dropped_file () - Add new dropped file.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * vfid (in)     : Class OID or B-tree identifier.
 * mvccid (in)	 : MVCCID.
 */
static int
vacuum_add_dropped_file (THREAD_ENTRY * thread_p, VFID * vfid, MVCCID mvccid)
{
  MVCCID save_mvccid = MVCCID_NULL;
  VPID vpid = VPID_INITIALIZER, prev_vpid = VPID_INITIALIZER;
  int page_count = 0, mem_size = 0;
  VACUUM_DROPPED_FILES_PAGE *page = NULL, *new_page = NULL;
  INT16 position = -1;
  LOG_DATA_ADDR addr = LOG_DATA_ADDR_INITIALIZER;
  LOG_TDES *tdes = LOG_FIND_CURRENT_TDES (thread_p);
  bool found = false;
  PAGE_TYPE ptype = PAGE_DROPPED_FILES;

#if !defined (NDEBUG)
  VACUUM_TRACK_DROPPED_FILES *track_page = NULL;
  VACUUM_TRACK_DROPPED_FILES *new_track_page = NULL;
#endif

  int error_code = NO_ERROR;

  assert (tdes != NULL);

  if (!vacuum_Dropped_files_loaded)
    {
      /* Normally, dropped files are loaded after recovery, in order to provide a consistent state of its pages.
       * Actually, the consistent state should be reached after all run postpone and compensate undo records are
       * applied. However, this may be called from log_recovery_finish_all_postpone or from log_recovery_undo. Because
       * there is no certain code that is executed after applying redo and before calling these function, the dropped
       * files are loaded when needed. */

      /* This must be recover, otherwise the files should have been loaded. */
      assert (!LOG_ISRESTARTED ());

      if (vacuum_load_dropped_files_from_disk (thread_p) != NO_ERROR)
	{
	  vacuum_er_log_error (VACUUM_ER_LOG_DROPPED_FILES | VACUUM_ER_LOG_RECOVERY, "%s",
			       "Failed to load dropped files during recovery!");

	  assert_release (false);
	  return ER_FAILED;
	}
    }

  assert_release (!VFID_ISNULL (&vacuum_Dropped_files_vfid));
  assert_release (!VPID_ISNULL (&vacuum_Dropped_files_vpid));

#if !defined (NDEBUG)
  assert (vacuum_Track_dropped_files != NULL);

  track_page = vacuum_Track_dropped_files;
#endif /* !NDEBUG */

  addr.vfid = NULL;
  addr.offset = -1;

  VPID_COPY (&vpid, &vacuum_Dropped_files_vpid);
  while (!VPID_ISNULL (&vpid))
    {
      /* Unfix previous page */
      if (page != NULL)
	{
	  vacuum_unfix_dropped_entries_page (thread_p, page);
	}

      /* Fix current page */
      page = vacuum_fix_dropped_entries_page (thread_p, &vpid, PGBUF_LATCH_WRITE);
      if (page == NULL)
	{
	  assert (false);
	  return ER_FAILED;
	}

      /* Save current vpid to prev_vpid */
      VPID_COPY (&prev_vpid, &vpid);

      /* Get next vpid and page count */
      VPID_COPY (&vpid, &page->next_page);
      page_count = page->n_dropped_files;

      /* binary search */
      position =
	util_bsearch (vfid, page->dropped_files, page_count, sizeof (VACUUM_DROPPED_FILE), vacuum_compare_dropped_files,
		      &found);

      if (found)
	{
	  /* Same entry was already dropped, replace previous MVCCID */
	  VACUUM_DROPPED_FILE undo_data;

	  /* Replace MVCCID */
	  undo_data = page->dropped_files[position];
	  save_mvccid = page->dropped_files[position].mvccid;
	  page->dropped_files[position].mvccid = mvccid;

	  assert_release (MVCC_ID_FOLLOW_OR_EQUAL (mvccid, save_mvccid));

	  /* log changes */
	  addr.pgptr = (PAGE_PTR) page;
	  addr.offset = position;
	  log_append_undoredo_data (thread_p, RVVAC_DROPPED_FILE_REPLACE, &addr, sizeof (VACUUM_DROPPED_FILE),
				    sizeof (VACUUM_DROPPED_FILE), &undo_data, &page->dropped_files[position]);

#if !defined (NDEBUG)
	  if (track_page != NULL)
	    {
	      memcpy (&track_page->dropped_data_page, page, DB_PAGESIZE);
	    }
#endif
	  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
			 "add dropped file: found duplicate vfid %d|%d at position=%d, "
			 "replace mvccid=%llu with mvccid=%llu. Page is %d|%d with lsa %lld|%d."
			 "Page count=%d, global count=%d", VFID_AS_ARGS (&page->dropped_files[position].vfid), position,
			 (unsigned long long int) save_mvccid,
			 (unsigned long long int) page->dropped_files[position].mvccid,
			 PGBUF_PAGE_STATE_ARGS ((PAGE_PTR) page), page->n_dropped_files, vacuum_Dropped_files_count);

	  vacuum_set_dirty_dropped_entries_page (thread_p, page, FREE);

	  return NO_ERROR;
	}

      /* not a duplicate. can we add? */
      if (VACUUM_DROPPED_FILES_PAGE_CAPACITY <= page_count)
	{
	  assert (VACUUM_DROPPED_FILES_PAGE_CAPACITY == page_count);

	  /* No room left for new entries, try next page */

#if !defined (NDEBUG)
	  if (track_page != NULL && !VPID_ISNULL (&vpid))
	    {
	      /* Don't advance from last track page. A new page will be added and we need to set a link between
	       * last track page and new track page. */
	      track_page = track_page->next_tracked_page;
	    }
#endif
	  continue;
	}

      /* add to position to keep the order */
      if (page_count > position)
	{
	  mem_size = (page_count - position) * sizeof (VACUUM_DROPPED_FILE);
	  memmove (&page->dropped_files[position + 1], &page->dropped_files[position], mem_size);
	}

      /* Increment page count */
      page->n_dropped_files++;

      /* Increment total count */
      ATOMIC_INC_32 (&vacuum_Dropped_files_count, 1);

      VFID_COPY (&page->dropped_files[position].vfid, vfid);
      page->dropped_files[position].mvccid = mvccid;

      addr.pgptr = (PAGE_PTR) page;
      addr.offset = position;
      log_append_undoredo_data (thread_p, RVVAC_DROPPED_FILE_ADD, &addr, 0, sizeof (VACUUM_DROPPED_FILE), NULL,
				&page->dropped_files[position]);

#if !defined (NDEBUG)
      if (track_page != NULL)
	{
	  memcpy (&track_page->dropped_data_page, page, DB_PAGESIZE);
	}
#endif

      vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
		     "added new dropped file %d|%d and mvccid=%llu at position=%d. "
		     "Page is %d|%d with lsa %lld|%d. Page count=%d, global count=%d",
		     VFID_AS_ARGS (&page->dropped_files[position].vfid),
		     (unsigned long long int) page->dropped_files[position].mvccid, position,
		     PGBUF_PAGE_STATE_ARGS ((PAGE_PTR) page), page->n_dropped_files, vacuum_Dropped_files_count);

      vacuum_set_dirty_dropped_entries_page (thread_p, page, FREE);

      return NO_ERROR;
    }

  /* The entry couldn't fit in any of the current pages. */
  /* Allocate a new page */

  /* Last page must be fixed */
  assert (page != NULL);

  /* Extend file */
  error_code = file_alloc (thread_p, &vacuum_Dropped_files_vfid, file_init_page_type, &ptype, &vpid,
			   (PAGE_PTR *) (&new_page));
  if (error_code != NO_ERROR)
    {
      assert (false);
      vacuum_unfix_dropped_entries_page (thread_p, page);
      return ER_FAILED;
    }
  if (new_page == NULL)
    {
      assert_release (false);
      vacuum_unfix_dropped_entries_page (thread_p, page);
      return ER_FAILED;
    }

  /* Set page header: next page as NULL and count as 1 */
  VPID_SET_NULL (&new_page->next_page);
  new_page->n_dropped_files = 1;

  /* Set vfid */
  VFID_COPY (&new_page->dropped_files[0].vfid, vfid);

  /* Set MVCCID */
  new_page->dropped_files[0].mvccid = mvccid;

  ATOMIC_INC_32 (&vacuum_Dropped_files_count, 1);

#if !defined(NDEBUG)
  if (track_page != NULL)
    {
      if (track_page->next_tracked_page == NULL)
	{
	  er_stack_push ();
	  new_track_page =
	    (VACUUM_TRACK_DROPPED_FILES *) shmem_alloc_unlimited (SHMEM_ID_VACUUM, VACUUM_TRACK_DROPPED_FILES_SIZE);
	  if (new_track_page == NULL)
	    {
	      er_log_debug (ARG_FILE_LINE,
			    "vacuum_add_dropped_file: skipping debug track page allocation (%zu bytes)\n",
			    (size_t) VACUUM_TRACK_DROPPED_FILES_SIZE);
	      er_stack_pop ();
	    }
	  else
	    {
	      er_stack_pop ();
	    }
	}
      else
	{
	  new_track_page = track_page->next_tracked_page;
	}

      if (new_track_page != NULL)
	{
	  memcpy (&new_track_page->dropped_data_page, new_page, DB_PAGESIZE);
	  new_track_page->next_tracked_page = NULL;
	  track_page->next_tracked_page = new_track_page;
	}
    }
#endif

  pgbuf_set_page_ptype (thread_p, (PAGE_PTR) new_page, PAGE_DROPPED_FILES);
  log_append_redo_data2 (thread_p, RVPGBUF_NEW_PAGE, NULL, (PAGE_PTR) new_page, (PGLENGTH) PAGE_DROPPED_FILES,
			 sizeof (VACUUM_DROPPED_FILES_PAGE), new_page);

  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
		 "added new dropped file %d|%d and mvccid=%llu to at position=%d. "
		 "Page is %d|%d with lsa %lld|%d. Page count=%d, global count=%d",
		 VFID_AS_ARGS (&new_page->dropped_files[0].vfid),
		 (unsigned long long int) new_page->dropped_files[0].mvccid, 0,
		 PGBUF_PAGE_STATE_ARGS ((PAGE_PTR) new_page), new_page->n_dropped_files, vacuum_Dropped_files_count);

  /* Unfix new page */
  vacuum_set_dirty_dropped_entries_page (thread_p, new_page, FREE);

  /* Save a link to the new page in last page */
  vacuum_dropped_files_set_next_page (thread_p, page, &vpid);
#if !defined(NDEBUG)
  if (track_page != NULL)
    {
      VPID_COPY (&track_page->dropped_data_page.next_page, &vpid);
    }
#endif

  /* unfix last page */
  vacuum_unfix_dropped_entries_page (thread_p, page);
  return NO_ERROR;
}

/*
 * vacuum_log_add_dropped_file () - Append postpone/undo log for notifying vacuum of a file being dropped. Postpone
 *				    is added when a class or index is dropped and undo when a class or index is created.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 * vfid (in)	 : Dropped file identifier.
 * class_oid(in) : class OID
 */
void
vacuum_log_add_dropped_file (THREAD_ENTRY * thread_p, const VFID * vfid, const OID * class_oid, bool pospone_or_undo)
{
  LOG_DATA_ADDR addr;
  VACUUM_DROPPED_FILES_RCV_DATA rcv_data;

  /* logged even when vacuum is disabled: vacuum_rv_notify_dropped_file () also ends the bestspace lifetime */

  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES, "Append %s log from dropped file %d|%d.",
		 pospone_or_undo ? "postpone" : "undo", vfid->volid, vfid->fileid);

  /* Initialize recovery data */
  VFID_COPY (&rcv_data.vfid, vfid);
  if (class_oid != NULL)
    {
      COPY_OID (&rcv_data.class_oid, class_oid);
    }
  else
    {
      OID_SET_NULL (&rcv_data.class_oid);
    }

  addr.offset = -1;
  addr.pgptr = NULL;
  addr.vfid = NULL;

  if (pospone_or_undo == VACUUM_LOG_ADD_DROPPED_FILE_POSTPONE)
    {
      log_append_postpone (thread_p, RVVAC_NOTIFY_DROPPED_FILE, &addr, sizeof (rcv_data), &rcv_data);
    }
  else
    {
      log_append_undo_data (thread_p, RVVAC_NOTIFY_DROPPED_FILE, &addr, sizeof (rcv_data), &rcv_data);
    }
}

/*
 * vacuum_rv_redo_add_dropped_file () - Redo recovery used for adding dropped files.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_redo_add_dropped_file (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  VACUUM_DROPPED_FILES_PAGE *page = NULL;
  INT16 position = rcv->offset;
  int mem_size;
  VACUUM_DROPPED_FILE *dropped_file;

  assert (rcv->length == sizeof (VACUUM_DROPPED_FILE));
  dropped_file = ((VACUUM_DROPPED_FILE *) rcv->data);

  assert_release (!VFID_ISNULL (&dropped_file->vfid));
  assert_release (MVCCID_IS_VALID (dropped_file->mvccid));

  page = (VACUUM_DROPPED_FILES_PAGE *) rcv->pgptr;

  if (position > page->n_dropped_files)
    {
      /* Error! */
      vacuum_er_log_error (VACUUM_ER_LOG_DROPPED_FILES | VACUUM_ER_LOG_RECOVERY,
			   "Dropped files recovery error: Invalid position %d (only %d entries in page) while "
			   "inserting new entry vfid=%d|%d mvccid=%llu. Page is %d|%d at lsa %lld|%d. ",
			   position, page->n_dropped_files, VFID_AS_ARGS (&dropped_file->vfid),
			   (unsigned long long) dropped_file->mvccid, PGBUF_PAGE_STATE_ARGS (rcv->pgptr));

      assert_release (false);
      return ER_FAILED;
    }

  if (position < page->n_dropped_files)
    {
      /* Make room for new record */
      mem_size = (page->n_dropped_files - position) * sizeof (VACUUM_DROPPED_FILE);
      memmove (&page->dropped_files[position + 1], &page->dropped_files[position], mem_size);
    }

  /* Copy new dropped file */
  VFID_COPY (&page->dropped_files[position].vfid, &dropped_file->vfid);
  page->dropped_files[position].mvccid = dropped_file->mvccid;

  /* Increment number of files */
  page->n_dropped_files++;

  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES | VACUUM_ER_LOG_RECOVERY,
		 "Dropped files redo recovery, insert new entry "
		 "vfid=%d|%d, mvccid=%llu at position %d. Page is %d|%d at lsa %lld|%d.",
		 VFID_AS_ARGS (&dropped_file->vfid), (unsigned long long) dropped_file->mvccid, position,
		 PGBUF_PAGE_STATE_ARGS (rcv->pgptr));

  /* Make sure the mvcc_next_id is also updated, since this is the marker used by dropped files. */
  if (!MVCC_ID_PRECEDES (dropped_file->mvccid, log_Gl.hdr.mvcc_next_id))
    {
      log_Gl.hdr.mvcc_next_id = dropped_file->mvccid;
      MVCCID_FORWARD (log_Gl.hdr.mvcc_next_id);
    }

  /* Page was modified, so set it dirty */
  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);
  return NO_ERROR;
}

/*
 * vacuum_rv_undo_add_dropped_file () - Undo recovery used for adding dropped files.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_undo_add_dropped_file (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  VACUUM_DROPPED_FILES_PAGE *page = NULL;
  INT16 position = rcv->offset;
  int mem_size;

  page = (VACUUM_DROPPED_FILES_PAGE *) rcv->pgptr;

  if (position >= page->n_dropped_files)
    {
      assert_release (false);
      return ER_FAILED;
    }

  mem_size = (page->n_dropped_files - 1 - position) * sizeof (VACUUM_DROPPED_FILE);
  if (mem_size > 0)
    {
      memmove (&page->dropped_files[position], &page->dropped_files[position + 1], mem_size);
    }
  page->n_dropped_files--;

  /* Page was modified, so set it dirty */
  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);
  return NO_ERROR;
}

/*
 * vacuum_rv_replace_dropped_file () - replace dropped file for recovery
 *
 * return        : error code
 * thread_p (in) : thread entry
 * rcv (in)      : recovery data
 */
int
vacuum_rv_replace_dropped_file (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  VACUUM_DROPPED_FILES_PAGE *page = NULL;
  INT16 position = rcv->offset;
  VACUUM_DROPPED_FILE *dropped_file;

  assert (rcv->length == sizeof (VACUUM_DROPPED_FILE));
  dropped_file = (VACUUM_DROPPED_FILE *) rcv->data;

  page = (VACUUM_DROPPED_FILES_PAGE *) rcv->pgptr;

  /* Should be the same VFID */
  if (position >= page->n_dropped_files)
    {
      /* Error! */
      vacuum_er_log_error (VACUUM_ER_LOG_DROPPED_FILES | VACUUM_ER_LOG_RECOVERY,
			   "Dropped files recovery error: Invalid position %d (only %d entries in page) while "
			   "replacing old entry with vfid=%d|%d mvccid=%llu. Page is %d|%d at lsa %lld|%d. ",
			   position, page->n_dropped_files, VFID_AS_ARGS (&dropped_file->vfid),
			   (unsigned long long) dropped_file->mvccid, PGBUF_PAGE_STATE_ARGS (rcv->pgptr));

      assert_release (false);
      return ER_FAILED;
    }

  if (!VFID_EQ (&dropped_file->vfid, &page->dropped_files[position].vfid))
    {
      /* Error! */
      vacuum_er_log_error (VACUUM_ER_LOG_DROPPED_FILES | VACUUM_ER_LOG_RECOVERY,
			   "Dropped files recovery error: expected to "
			   "find vfid %d|%d at position %d and found %d|%d with MVCCID=%llu. "
			   "Page is %d|%d at lsa %lld|%d. ", VFID_AS_ARGS (&dropped_file->vfid), position,
			   VFID_AS_ARGS (&page->dropped_files[position].vfid),
			   (unsigned long long) page->dropped_files[position].mvccid,
			   PGBUF_PAGE_STATE_ARGS (rcv->pgptr));

      assert_release (false);
      return ER_FAILED;
    }

  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES | VACUUM_ER_LOG_RECOVERY,
		 "Dropped files redo recovery, replace MVCCID for"
		 " file %d|%d with %llu (position=%d). Page is %d|%d at lsa %lld|%d.",
		 VFID_AS_ARGS (&dropped_file->vfid), (unsigned long long) dropped_file->mvccid, position,
		 PGBUF_PAGE_STATE_ARGS (rcv->pgptr));
  page->dropped_files[position].mvccid = dropped_file->mvccid;

  /* Make sure the mvcc_next_id is also updated, since this is the marker used by dropped files. */
  if (!MVCC_ID_PRECEDES (dropped_file->mvccid, log_Gl.hdr.mvcc_next_id))
    {
      log_Gl.hdr.mvcc_next_id = dropped_file->mvccid;
      MVCCID_FORWARD (log_Gl.hdr.mvcc_next_id);
    }

  /* Page was modified, so set it dirty */
  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);
  return NO_ERROR;
}

/*
 * vacuum_notify_all_workers_dropped_file () - notify all vacuum workers that given file was dropped
 *
 * vfid_dropped (in) : VFID of dropped file
 * mvccid (in)       : MVCCID marker for dropped file
 */
static void
vacuum_notify_all_workers_dropped_file (const VFID & vfid_dropped, MVCCID mvccid)
{
#if defined (SERVER_MODE)
  if (!LOG_ISRESTARTED ())
    {
      // workers are not running during recovery
      return;
    }

  INT32 my_version, workers_min_version;

  /* Before notifying vacuum workers there is one last thing we have to do. Running workers must also be notified of
   * the VFID being dropped to cleanup their collected heap object arrays. Since must done one file at a time, so a
   * mutex is used for protection, in case there are several transactions doing file drops. */
  pthread_mutex_lock (&vacuum_Dropped_files_mutex);
  assert (VFID_ISNULL (&vacuum_Last_dropped_vfid));
  VFID_COPY (&vacuum_Last_dropped_vfid, &vfid_dropped);

  /* Increment dropped files version and save a version for current change. It is not important to keep the version
   * synchronized with the changes. It is only used to make sure that all workers have seen current change. */
  my_version = ++vacuum_Dropped_files_version;

  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
		 "Added dropped file - vfid=%d|%d, mvccid=%llu - "
		 "Wait for all workers to see my_version=%d", VFID_AS_ARGS (&vfid_dropped),
		 (unsigned long long int) mvccid, my_version);

  /* Wait until all workers have been notified of this change */
  for (workers_min_version = vacuum_get_worker_min_dropped_files_version ();
       workers_min_version != -1 && workers_min_version < my_version;
       workers_min_version = vacuum_get_worker_min_dropped_files_version ())
    {
      vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
		     "not all workers saw my changes, workers min version=%d. Sleep and retry.", workers_min_version);

      thread_sleep (1);
    }

  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES, "All workers have been notified, min_version=%d", workers_min_version);

  VFID_SET_NULL (&vacuum_Last_dropped_vfid);
  pthread_mutex_unlock (&vacuum_Dropped_files_mutex);
#endif // SERVER_MODE
}

/*
 * vacuum_rv_notify_dropped_file () - Add drop file used in recovery phase. Can be used in two ways: at run postpone phase
 *				   for dropped heap files and indexes (if postpone_ref_lsa in not null); or at undo
 *				   phase for created heap files and indexes.
 *
 * return		: Error code.
 * thread_p (in)	: Thread entry.
 * rcv (in)		: Recovery data.
 * pospone_ref_lsa (in) : Reference LSA for running postpone. NULL if this is
 *			  an undo for created heap files and indexes.
 */
int
vacuum_rv_notify_dropped_file (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  int error = NO_ERROR;
  OID *class_oid;
  MVCCID mvccid;
  VACUUM_DROPPED_FILES_RCV_DATA *rcv_data;
  LOG_DATA_ADDR addr = LOG_DATA_ADDR_INITIALIZER;

  rcv_data = (VACUUM_DROPPED_FILES_RCV_DATA *) rcv->data;

  /* With vacuum disabled there is no dropped-files list and no worker to synchronize with; only the cache cleanup
   * below applies. */
  if (!prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      /* Copy VFID from current log recovery data but set MVCCID at this point. We will use the log_Gl.hdr.mvcc_next_id
       * as borderline to distinguish this file from newer files. 1. All changes on this file must be done by
       * transaction that have already committed which means their MVCCID will be less than current
       * log_Gl.hdr.mvcc_next_id. 2. All changes on a new file that reused VFID must be done by transaction that start
       * after this call, which means their MVCCID's will be at least equal to current log_Gl.hdr.mvcc_next_id. */

      mvccid = ATOMIC_LOAD_64 (&log_Gl.hdr.mvcc_next_id);

      /* Add dropped file to current list */
      error = vacuum_add_dropped_file (thread_p, &rcv_data->vfid, mvccid);
      if (error != NO_ERROR)
	{
	  /* workers were not notified, so destroying the bestspace here would reintroduce the use-after-free. The file
	   * is destroyed anyway (the postpone's error is ignored): stop the bestspace upkeep on this heap for good */
	  vacuum_er_log_error (VACUUM_ER_LOG_DROPPED_FILES,
			       "failed to add dropped file %d|%d; its bestspace entry is left behind",
			       VFID_AS_ARGS (&rcv_data->vfid));
	  heap_bestspace_quiesce (&rcv_data->vfid, true);
	  heap_bestspace_end_quiesce (&rcv_data->vfid);
	  return error;
	}

      // make sure vacuum workers will not access dropped file
      vacuum_notify_all_workers_dropped_file (rcv_data->vfid, mvccid);
    }
  else
    {
      /* nothing else is logged here; add a log or else the end of logical system operation will complain */
      log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, &addr);
    }

  /* vacuum is notified of the file drop (or disabled), it is safe to remove from cache */
  class_oid = &rcv_data->class_oid;
  if (!OID_ISNULL (class_oid))
    {
      (void) heap_delete_hfid_from_cache (thread_p, class_oid);
    }
  /* the pending feedback first: without the bestspace, a checkpoint would write it into the dropped heap */
  heap_bestspace_drop (&rcv_data->vfid);
  cubstorage::bestspaces.destroy (&rcv_data->vfid);

  /* Success */
  return NO_ERROR;
}

/*
 * vacuum_notify_dropped_file () - notify vacuum of a file destroyed without the commit postpone of a DROP, the same way
 *				   that postpone does (see vacuum_log_add_dropped_file). no vacuum worker accesses
 *				   the file after this. with vacuum disabled, the handler only cleans the caches.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * vfid (in)	 : File about to be destroyed.
 */
int
vacuum_notify_dropped_file (THREAD_ENTRY * thread_p, const VFID * vfid)
{
  LOG_RCV rcv;
  VACUUM_DROPPED_FILES_RCV_DATA rcv_data;

  VFID_COPY (&rcv_data.vfid, vfid);
  OID_SET_NULL (&rcv_data.class_oid);
  rcv.data = (const char *) &rcv_data;
  rcv.length = sizeof (rcv_data);

  return vacuum_rv_notify_dropped_file (thread_p, &rcv);
}

/*
 * vacuum_cleanup_dropped_files () - Clean unnecessary dropped files.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 *
 * NOTE: All entries with an MVCCID older than vacuum_Data->oldest_unvacuumed_mvccid are removed.
 *	 All records belonging to these entries must be either vacuumed or skipped after drop.
 */
static int
vacuum_cleanup_dropped_files (THREAD_ENTRY * thread_p)
{
  VPID vpid = VPID_INITIALIZER;
  VACUUM_DROPPED_FILES_PAGE *page = NULL;
  int page_count = 0, mem_size = 0;
  VPID last_page_vpid = VPID_INITIALIZER, last_non_empty_page_vpid = VPID_INITIALIZER;
  INT16 removed_entries[VACUUM_DROPPED_FILES_MAX_PAGE_CAPACITY];
  INT16 n_removed_entries = 0, i;
#if !defined (NDEBUG)
  VACUUM_TRACK_DROPPED_FILES *track_page = (VACUUM_TRACK_DROPPED_FILES *) vacuum_Track_dropped_files;
#endif

  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES, "%s", "Start cleanup dropped files.");

  if (!LOG_ISRESTARTED ())
    {
      /* Skip cleanup during recovery */
      vacuum_er_log (VACUUM_ER_LOG_RECOVERY | VACUUM_ER_LOG_DROPPED_FILES, "%s", "Skip cleanup during recovery.");
      return NO_ERROR;
    }

  assert_release (!VFID_ISNULL (&vacuum_Dropped_files_vfid));
  assert_release (!VPID_ISNULL (&vacuum_Dropped_files_vpid));

  if (vacuum_Dropped_files_count == 0)
    {
      /* Nothing to clean */
      vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES, "%s", "Cleanup skipped, no current entries.");
      return NO_ERROR;
    }

  /* Clean each page of dropped files */
  VPID_COPY (&vpid, &vacuum_Dropped_files_vpid);
  VPID_COPY (&last_non_empty_page_vpid, &vacuum_Dropped_files_vpid);

  while (!VPID_ISNULL (&vpid))
    {
      /* Reset n_removed_entries */
      n_removed_entries = 0;

      /* Track the last page found */
      VPID_COPY (&last_page_vpid, &vpid);

      /* Fix current page */
      page = vacuum_fix_dropped_entries_page (thread_p, &vpid, PGBUF_LATCH_WRITE);
      if (page == NULL)
	{
	  assert (false);
	  return ER_FAILED;
	}

      /* Get next page VPID */
      VPID_COPY (&vpid, &page->next_page);

      page_count = page->n_dropped_files;
      if (page_count == 0)
	{
	  /* Page is empty */
	  vacuum_unfix_dropped_entries_page (thread_p, page);
	  continue;
	}

      /* Page is not empty, track the last non-empty page found */
      VPID_COPY (&last_non_empty_page_vpid, &vpid);

      /* Check entries for cleaning. Start from the end of the array */
      for (i = page_count - 1; i >= 0; i--)
	{
	  if (MVCC_ID_PRECEDES (page->dropped_files[i].mvccid, vacuum_Data.oldest_unvacuumed_mvccid))
	    {
	      /* Remove entry */
	      removed_entries[n_removed_entries++] = i;
	      if (i < page_count - 1)
		{
		  mem_size = (page_count - i - 1) * sizeof (VACUUM_DROPPED_FILE);
		  memmove (&page->dropped_files[i], &page->dropped_files[i + 1], mem_size);
		}
	    }
	}

      if (n_removed_entries > 0)
	{
	  /* Update dropped files global counter */
	  ATOMIC_INC_32 (&vacuum_Dropped_files_count, -n_removed_entries);

	  /* Update dropped files page counter */
	  page->n_dropped_files -= n_removed_entries;

	  /* Log changes */
	  vacuum_log_cleanup_dropped_files (thread_p, (PAGE_PTR) page, removed_entries, n_removed_entries);

	  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
			 "cleanup dropped files. Page is %d|%d with lsa %lld|%d. "
			 "Page count=%d, global count=%d", PGBUF_PAGE_STATE_ARGS ((PAGE_PTR) page),
			 page->n_dropped_files, vacuum_Dropped_files_count);

	  /* todo: new pages are allocated but old pages are never deallocated. it looks like they are leaked. */

#if !defined (NDEBUG)
	  /* Copy changes to tracker */
	  memcpy (&track_page->dropped_data_page, page, DB_PAGESIZE);
#endif
	  vacuum_set_dirty_dropped_entries_page (thread_p, page, FREE);
	}
      else
	{
	  /* No changes */
	  vacuum_unfix_dropped_entries_page (thread_p, page);
	}

#if !defined (NDEBUG)
      track_page = track_page->next_tracked_page;
#endif
    }

  if (!VPID_ISNULL (&last_non_empty_page_vpid) && !VPID_EQ (&last_non_empty_page_vpid, &last_page_vpid))
    {
      /* Update next page link in the last non-empty page to NULL, to avoid fixing empty pages in the future. */
      vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
		     "Cleanup dropped files must remove pages to the of page %d|%d... Cut off link.",
		     last_non_empty_page_vpid.volid, last_non_empty_page_vpid.pageid);

      page = vacuum_fix_dropped_entries_page (thread_p, &last_non_empty_page_vpid, PGBUF_LATCH_WRITE);
      if (page == NULL)
	{
	  assert (false);
	  return ER_FAILED;
	}

      vacuum_dropped_files_set_next_page (thread_p, page, &page->next_page);
      vacuum_unfix_dropped_entries_page (thread_p, page);

      /* todo: tracker? */
    }

  vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES, "%s", "Finished cleanup dropped files.");
  return NO_ERROR;
}

/*
 * vacuum_is_file_dropped () - Check whether file is considered dropped.
 *
 * return	        : error code.
 * thread_p (in)        : Thread entry.
 * is_file_dropped(out) : True if file is considered dropped. False, otherwise.
 * vfid (in)	        : File identifier.
 * mvccid (in)	        : MVCCID.
 */
int
vacuum_is_file_dropped (THREAD_ENTRY * thread_p, bool * is_file_dropped, VFID * vfid, MVCCID mvccid)
{
  if (prm_get_bool_value (PRM_ID_DISABLE_VACUUM))
    {
      *is_file_dropped = false;
      return NO_ERROR;
    }

  return vacuum_find_dropped_file (thread_p, is_file_dropped, vfid, mvccid);
}

/*
 * vacuum_find_dropped_file () - Find the dropped file and check whether the given MVCCID is older than or equal to the
 *				 MVCCID of dropped file. Used by vacuum to detect records that belong to dropped files.
 *
 * return	        : error code.
 * thread_p (in)        : Thread entry.
 * is_file_dropped(out) : True if file is considered dropped. False, otherwise.
 * vfid (in)	        : File identifier.
 * mvccid (in)	        : MVCCID of checked record.
 */
static int
vacuum_find_dropped_file (THREAD_ENTRY * thread_p, bool * is_file_dropped, VFID * vfid, MVCCID mvccid)
{
  VACUUM_DROPPED_FILES_PAGE *page = NULL;
  VACUUM_DROPPED_FILE *dropped_file = NULL;
  VPID vpid;
  INT16 page_count;
  int error;

  if (vacuum_Dropped_files_count == 0)
    {
      /* No dropped files */
      *is_file_dropped = false;
      return NO_ERROR;
    }

  assert_release (!VPID_ISNULL (&vacuum_Dropped_files_vpid));

  /* Search for dropped file in all pages. */
  VPID_COPY (&vpid, &vacuum_Dropped_files_vpid);

  while (!VPID_ISNULL (&vpid))
    {
      /* Fix current page */
      page = vacuum_fix_dropped_entries_page (thread_p, &vpid, PGBUF_LATCH_READ);
      if (page == NULL)
	{
	  *is_file_dropped = false;	/* actually unknown but unimportant */

	  assert (!VACUUM_IS_THREAD_VACUUM_MASTER (thread_p));
	  ASSERT_ERROR_AND_SET (error);
	  assert (error == ER_INTERRUPTED);

	  if (VACUUM_IS_THREAD_VACUUM_WORKER (thread_p))
	    {
	      assert (thread_p->shutdown);
	    }
	  return error;
	}

      /* dropped files page are never boosted. mark them that vacuum will fix to at least postpone victimization */
      pgbuf_notify_vacuum_follows (thread_p, (PAGE_PTR) page);

      /* Copy next page VPID */
      VPID_COPY (&vpid, &page->next_page);
      page_count = page->n_dropped_files;

      /* Use compare VFID to find a matching entry */
      dropped_file =
	(VACUUM_DROPPED_FILE *) bsearch (vfid, page->dropped_files, page_count, sizeof (VACUUM_DROPPED_FILE),
					 vacuum_compare_dropped_files);
      if (dropped_file != NULL)
	{
	  /* Found matching entry. Compare the given MVCCID with the MVCCID of dropped file. */
	  if (MVCC_ID_PRECEDES (mvccid, dropped_file->mvccid))
	    {
	      /* The record must belong to the dropped file */
	      vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
			     "found dropped file: vfid=%d|%d mvccid=%llu in page %d|%d. "
			     "Entry at position %d, vfid=%d|%d mvccid=%llu. The vacuumed file is dropped.",
			     VFID_AS_ARGS (vfid), (unsigned long long int) mvccid,
			     PGBUF_PAGE_VPID_AS_ARGS ((PAGE_PTR) page), (int) (dropped_file - page->dropped_files),
			     VFID_AS_ARGS (&dropped_file->vfid), (unsigned long long int) dropped_file->mvccid);

	      vacuum_unfix_dropped_entries_page (thread_p, page);

	      *is_file_dropped = true;
	      return NO_ERROR;
	    }
	  else
	    {
	      /* The record belongs to an entry with the same identifier, but is newer. */
	      vacuum_er_log (VACUUM_ER_LOG_DROPPED_FILES,
			     "found dropped file: vfid=%d|%d mvccid=%llu in page %d|%d. "
			     "Entry at position %d, vfid=%d|%d mvccid=%llu. The vacuumed file is newer.",
			     VFID_AS_ARGS (vfid), (unsigned long long int) mvccid,
			     PGBUF_PAGE_VPID_AS_ARGS ((PAGE_PTR) page), (int) (dropped_file - page->dropped_files),
			     VFID_AS_ARGS (&dropped_file->vfid), (unsigned long long int) dropped_file->mvccid);

	      vacuum_unfix_dropped_entries_page (thread_p, page);

	      *is_file_dropped = false;
	      return NO_ERROR;
	    }
	}

      /* Do not log this unless you think it is useful. It spams the log file. */
      vacuum_er_log (VACUUM_ER_LOG_NONE,
		     "didn't find dropped file: vfid=%d|%d mvccid=%llu in page (%d, %d).", VFID_AS_ARGS (vfid),
		     (unsigned long long int) mvccid, PGBUF_PAGE_VPID_AS_ARGS ((PAGE_PTR) page));

      vacuum_unfix_dropped_entries_page (thread_p, page);
    }

  /* Entry not found */
  *is_file_dropped = false;
  return NO_ERROR;
}

/*
 * vacuum_log_cleanup_dropped_files () - Log dropped files cleanup.
 *
 * return	  : Void.
 * thread_p (in)  : Thread entry.
 * page_p (in)	  : Page pointer.
 * indexes (in)	  : Indexes of cleaned up dropped files.
 * n_indexes (in) : Total count of dropped files.
 *
 * NOTE: Consider not logging cleanup. Cleanup can be done at database restart.
 */
static void
vacuum_log_cleanup_dropped_files (THREAD_ENTRY * thread_p, PAGE_PTR page_p, INT16 * indexes, INT16 n_indexes)
{
#define VACUUM_CLEANUP_DROPPED_FILES_MAX_REDO_CRUMBS 3
  LOG_CRUMB redo_crumbs[VACUUM_CLEANUP_DROPPED_FILES_MAX_REDO_CRUMBS];
  LOG_DATA_ADDR addr;
  int n_redo_crumbs = 0;

  /* Add n_indexes */
  redo_crumbs[n_redo_crumbs].data = &n_indexes;
  redo_crumbs[n_redo_crumbs++].length = sizeof (n_indexes);

  /* Add indexes */
  redo_crumbs[n_redo_crumbs].data = indexes;
  redo_crumbs[n_redo_crumbs++].length = n_indexes * sizeof (*indexes);

  assert (n_redo_crumbs <= VACUUM_CLEANUP_DROPPED_FILES_MAX_REDO_CRUMBS);

  /* Initialize log data address */
  addr.pgptr = page_p;
  addr.vfid = &vacuum_Dropped_files_vfid;
  addr.offset = 0;

  log_append_redo_crumbs (thread_p, RVVAC_DROPPED_FILE_CLEANUP, &addr, n_redo_crumbs, redo_crumbs);
}

/*
 * vacuum_rv_redo_cleanup_dropped_files () - Recover dropped files cleanup.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry,
 * rcv (in)	 : Recovery data.
 *
 * NOTE: Consider not logging cleanup. Cleanup can be done at database restart.
 */
int
vacuum_rv_redo_cleanup_dropped_files (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  int offset = 0, mem_size;
  VACUUM_DROPPED_FILES_PAGE *page = (VACUUM_DROPPED_FILES_PAGE *) rcv->pgptr;
  INT16 *indexes;
  INT16 n_indexes, i;

  /* Get recovery information */

  /* Get n_indexes */
  n_indexes = *((INT16 *) rcv->data);
  offset += sizeof (n_indexes);

  /* Get indexes */
  indexes = (INT16 *) (rcv->data + offset);
  offset += sizeof (*indexes) * n_indexes;

  /* Check that all recovery data has been processed */
  assert (offset == rcv->length);

  /* Cleanup starting from last entry */
  for (i = 0; i < n_indexes; i++)
    {
      /* Remove entry at indexes[i] */
      vacuum_er_log (VACUUM_ER_LOG_RECOVERY | VACUUM_ER_LOG_DROPPED_FILES,
		     "Recovery of dropped classes: remove file %d|%d, mvccid=%llu at position %d.",
		     (int) page->dropped_files[indexes[i]].vfid.volid,
		     (int) page->dropped_files[indexes[i]].vfid.fileid,
		     (unsigned long long int) page->dropped_files[indexes[i]].mvccid, (int) indexes[i]);
      mem_size = (page->n_dropped_files - indexes[i]) * sizeof (VACUUM_DROPPED_FILE);

      assert (mem_size >= 0);
      if (mem_size > 0)
	{
	  memmove (&page->dropped_files[indexes[i]], &page->dropped_files[indexes[i] + 1], mem_size);
	}

      /* Update dropped files page counter */
      page->n_dropped_files--;
    }

  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);

  return NO_ERROR;
}

/*
 * vacuum_dropped_files_set_next_page () - Set dropped files next page link and log it.
 *
 * return	  : Void.
 * thread_p (in)  : Thread entry.
 * page_p (in)	  : Dropped files page.
 * next_page (in) : Next page VPID.
 */
static void
vacuum_dropped_files_set_next_page (THREAD_ENTRY * thread_p, VACUUM_DROPPED_FILES_PAGE * page_p, VPID * next_page)
{
  LOG_DATA_ADDR addr;

  /* Initialize log data address */
  addr.pgptr = (PAGE_PTR) page_p;
  addr.vfid = NULL;
  addr.offset = 0;

  /* log and change */
  log_append_undoredo_data (thread_p, RVVAC_DROPPED_FILE_NEXT_PAGE, &addr, sizeof (VPID), sizeof (VPID),
			    &page_p->next_page, next_page);
  page_p->next_page = *next_page;

  vacuum_set_dirty_dropped_entries_page (thread_p, page_p, DONT_FREE);
}

/*
 * vacuum_rv_set_next_page_dropped_files () - Recover setting link to next page for dropped files.
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_set_next_page_dropped_files (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  VACUUM_DROPPED_FILES_PAGE *page = (VACUUM_DROPPED_FILES_PAGE *) rcv->pgptr;

  /* Set next page VPID */
  VPID_COPY (&page->next_page, (VPID *) rcv->data);

  /* Check recovery data is as expected */
  assert (rcv->length == sizeof (VPID));

  vacuum_er_log (VACUUM_ER_LOG_RECOVERY, "Set link for dropped files from page %d|%d to page %d|%d.",
		 pgbuf_get_vpid_ptr (rcv->pgptr)->pageid, pgbuf_get_vpid_ptr (rcv->pgptr)->volid, page->next_page.volid,
		 page->next_page.pageid);

  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);

  return NO_ERROR;
}

/*
 * vacuum_compare_heap_object () - Compare two heap objects to be vacuumed. HFID compare has priority against OID
 *				   compare.
 *
 * return : Compare result.
 * a (in) : First object.
 * b (in) : Second object.
 */
static int
vacuum_compare_heap_object (const void *a, const void *b)
{
  VACUUM_HEAP_OBJECT *file_obj_a = (VACUUM_HEAP_OBJECT *) a;
  VACUUM_HEAP_OBJECT *file_obj_b = (VACUUM_HEAP_OBJECT *) b;
  int diff;

  /* First compare VFID, then OID. */

  /* Compare VFID file ID's. */
  diff = (int) (file_obj_a->vfid.fileid - file_obj_b->vfid.fileid);
  if (diff != 0)
    {
      return diff;
    }

  /* Compare VFID volume ID's. */
  diff = (int) (file_obj_a->vfid.volid - file_obj_b->vfid.volid);
  if (diff != 0)
    {
      return diff;
    }

  /* Compare OID page ID's. */
  diff = (int) (file_obj_a->oid.pageid - file_obj_b->oid.pageid);
  if (diff != 0)
    {
      return diff;
    }

  /* Compare OID volume ID's. */
  diff = (int) (file_obj_a->oid.volid - file_obj_b->oid.volid);
  if (diff != 0)
    {
      return diff;
    }

  /* Compare OID slot ID's. */
  return (int) (file_obj_a->oid.slotid - file_obj_b->oid.slotid);
}

/*
 * vacuum_collect_heap_objects () - Collect the heap object to be later vacuumed.
 *
 * return		  : Error code.
 * thread_p (in)          : thread entry
 * worker (in/out)	  : Vacuum worker structure.
 * oid (in)		  : Heap object OID.
 * vfid (in)		  : Heap file ID.
 */
static int
vacuum_collect_heap_objects (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker, OID * oid, VFID * vfid)
{
  /* Collect both file ID and object OID to vacuum at the end of the job. Heap file ID is required to know whether
   * objects are reusable or not, OID is to point vacuum where data needs to be removed. */

  /* Make sure we have enough storage. */
  if (worker->n_heap_objects >= worker->heap_objects_capacity)
    {
      /* Expand buffer. */
      VACUUM_HEAP_OBJECT *new_buffer = NULL;
      int new_capacity = worker->heap_objects_capacity * 2;

#if defined (SERVER_MODE)
      new_buffer =
	(VACUUM_HEAP_OBJECT *) memseg_realloc (worker->scratch_heap_id, worker->heap_objects,
					       new_capacity * sizeof (VACUUM_HEAP_OBJECT));
#else
      new_buffer =
	(VACUUM_HEAP_OBJECT *) shmem_realloc_unlimited (SHMEM_ID_VACUUM, worker->heap_objects,
							new_capacity * sizeof (VACUUM_HEAP_OBJECT));
#endif
      if (new_buffer == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  new_capacity * sizeof (VACUUM_HEAP_OBJECT));
	  vacuum_er_log_error (VACUUM_ER_LOG_WORKER,
			       "Could not expact the files and objects capacity to %d.", new_capacity);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      worker->heap_objects = new_buffer;
      worker->heap_objects_capacity = new_capacity;
    }

  /* Add new heap object (HFID & OID). */
  VFID_COPY (&worker->heap_objects[worker->n_heap_objects].vfid, vfid);
  COPY_OID (&worker->heap_objects[worker->n_heap_objects].oid, oid);
  /* Increment object count. */
  worker->n_heap_objects++;

  /* Success. */
  return NO_ERROR;
}

/*
 * vacuum_cleanup_collected_by_vfid () - Cleanup entries collected from dropped file.
 *
 * return      : Void.
 * worker (in) : Vacuum worker.
 * vfid (in)   : VFID of dropped file.
 */
static void
vacuum_cleanup_collected_by_vfid (VACUUM_WORKER * worker, VFID * vfid)
{
  int start, end;

  /* Sort collected. */
  qsort (worker->heap_objects, worker->n_heap_objects, sizeof (VACUUM_HEAP_OBJECT), vacuum_compare_heap_object);

  /* Find first entry for file */
  for (start = 0; start < worker->n_heap_objects && !VFID_EQ (&worker->heap_objects[start].vfid, vfid); start++);
  if (start == worker->n_heap_objects)
    {
      /* VFID doesn't exist. */
      return;
    }
  /* Find first entry for other file. */
  for (end = start + 1; end < worker->n_heap_objects && VFID_EQ (&worker->heap_objects[end].vfid, vfid); end++);
  /* Remove all between start and end. */
  if (end == worker->n_heap_objects)
    {
      /* Just update the number of objects. */
      worker->n_heap_objects = start;
    }
  else
    {
      /* Move objects after end */
      memmove (&worker->heap_objects[start], &worker->heap_objects[end],
	       (worker->n_heap_objects - end) * sizeof (VACUUM_HEAP_OBJECT));
      /* Update number of objects. */
      worker->n_heap_objects -= (end - start);
    }
}

#if defined (SERVER_MODE)
/*
 * vacuum_compare_dropped_files_version () - Compare two versions ID's of dropped files. Take into consideration that
 *					     versions can overflow max value of INT32.
 *
 * return	  : Positive value if first version is considered bigger,
 *		    negative if it is considered smaller and 0 if they are
 *		    equal.
 * version_a (in) : First version.
 * version_b (in) : Second version.
 */
static int
vacuum_compare_dropped_files_version (INT32 version_a, INT32 version_b)
{
  INT32 max_int32_div_2 = 0x3FFFFFFF;

  /* If both are positive or if both are negative return a-b */
  if ((version_a >= 0 && version_b >= 0) || (version_a < 0 && version_b < 0))
    {
      return (int) (version_a - version_b);
    }

  /* If one is positive and the other negative we have to consider the case when version overflowed INT32 and the case
   * when one just passed 0. In the first case, the positive value is considered smaller, while in the second case the
   * negative value is considered smaller. The INT32 domain of values is split into 4 ranges: [-MAX_INT32,
   * -MAX_INT32/2], [-MAX_INT32/2, 0], [0, MAX_INT32/2] and [MAX_INT32/2, MAX_INT32]. We will consider the case when
   * one value is in [-MAX_INT32, -MAX_INT32/2] and the other in [MAX_INT32/2, MAX_INT32] and the second case when the
   * values are in [-MAX_INT32/2, 0] and [0, MAX_INT32]. If the values are not in these ranges, the algorithm is
   * flawed. */
  if (version_a >= 0)
    {
      /* 0x3FFFFFFF is MAX_INT32/2 */
      if (version_a >= max_int32_div_2)
	{
	  assert (version_b <= -max_int32_div_2);
	  /* In this case, version_a is considered smaller */
	  return -1;
	}
      else
	{
	  assert (version_b >= -max_int32_div_2);
	  /* In this case, version_b is considered smaller */
	  return 1;
	}
    }
  else
    {
      if (version_b >= max_int32_div_2)
	{
	  assert (version_a <= -max_int32_div_2);
	  /* In this case, version_a is considered bigger */
	  return 1;
	}
      else
	{
	  assert (version_a >= -max_int32_div_2);
	  /* In this case, version_b is considered bigger */
	  return -1;
	}
    }

  /* We shouldn't be here */
  assert (false);
}
#endif // SERVER_MODE

#if !defined (NDEBUG)
/*
 * vacuum_verify_vacuum_data_debug () - Vacuum data sanity check.
 *
 * return    : Void.
 */
static void
vacuum_verify_vacuum_data_debug (THREAD_ENTRY * thread_p)
{
  int i;
  VACUUM_DATA_PAGE *data_page = NULL;
  VACUUM_DATA_ENTRY *entry = NULL;
  VACUUM_DATA_ENTRY *last_unvacuumed = NULL;
  VPID next_vpid;
  int in_progress_distance = 0;
  bool found_in_progress = false;

  data_page = vacuum_Data.first_page;

  /* First page is same as last page if and only if first page link to next page is NULL. */
  assert ((vacuum_Data.first_page == vacuum_Data.last_page) == (VPID_ISNULL (&vacuum_Data.first_page->next_page)));

  /* Loop sanity check for each vacuum data page. */
  while (true)
    {
      /* Check index_unvacuumed and index_unavaliable have valid values. */
      assert (data_page->index_unvacuumed >= 0 && data_page->index_unvacuumed < vacuum_Data.page_data_max_count);
      assert (data_page->index_free >= 0 && data_page->index_free <= vacuum_Data.page_data_max_count);
      assert (data_page->index_unvacuumed <= data_page->index_free);

      /* Check page has valid data. */
      for (i = data_page->index_unvacuumed; i < data_page->index_free; i++)
	{
	  /* Check page entries. */
	  entry = &data_page->data[i];

	  if (entry->is_vacuumed ())
	    {
	      assert (i != data_page->index_unvacuumed);
	      if (found_in_progress && !LSA_ISNULL (&data_page->data[i].start_lsa))
		{
		  in_progress_distance++;
		}
	      continue;
	    }

	  assert (entry->is_available () || entry->is_job_in_progress ());
	  assert (entry->oldest_visible_mvccid <= log_Gl.mvcc_table.get_global_oldest_visible ());
	  assert (vacuum_Data.oldest_unvacuumed_mvccid <= entry->oldest_visible_mvccid);
	  assert (entry->get_blockid () <= vacuum_Data.get_last_blockid ());
	  assert (vacuum_get_log_blockid (entry->start_lsa.pageid) == entry->get_blockid ());
	  assert (last_unvacuumed == NULL
		  || !MVCC_ID_PRECEDES (entry->oldest_visible_mvccid, last_unvacuumed->oldest_visible_mvccid));

	  if (i > data_page->index_unvacuumed)
	    {
	      assert (entry->get_blockid () == ((entry - 1)->get_blockid () + 1));
	    }

	  last_unvacuumed = entry;

	  if (entry->is_job_in_progress ())
	    {
	      found_in_progress = true;
	      in_progress_distance++;
	    }
	}
      if (VPID_ISNULL (&data_page->next_page))
	{
	  /* This was last page. Stop. */
	  data_page = NULL;
	  break;
	}
      /* Fix next page. */
      VPID_COPY (&next_vpid, &data_page->next_page);
      vacuum_unfix_data_page (thread_p, data_page);
      data_page = vacuum_fix_data_page (thread_p, &next_vpid);
      assert (data_page != NULL);
      last_unvacuumed = NULL;
    }

  if (in_progress_distance > 500)
    {
      /* In progress distance is computed starting with first in progress entry found and by counting all following
       * in progress or vacuumed jobs. The goal of this count is to find potential job leaks: jobs marked as in progress
       * but that never start or that are never marked as finished. We will assume that if this distance goes beyond some
       * value, then something bad must have happened.
       *
       * Theoretically, if a worker is blocked for long enough this value can be any size. However, we set a value unlikely
       * to be reached in normal circumstances.
       */

      /* It was an assertion but we have not seen a case that vacuum is blocked. */
      vacuum_er_log_warning (VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS,
			     "vacuum is behind or blocked. distance is %d.", in_progress_distance);
    }
}
#endif /* !NDEBUG */

/*
 * vacuum_log_prefetch_vacuum_block () - Pre-fetches from log page buffer or from disk, (almost) all log pages
 *					 required by a vacuum block
 * thread_p (in):
 * entry (in): vacuum data entry
 *
 * Note : this function does not handle cases when last log entry in 'start_lsa'
 *	  page of vacuum data entry spans for more than extra one log page.
 *	  Only one extra page is loaded after the 'start_lsa' page.
 *	  Please note that 'start_lsa' page is the last log page (logically),
 *	  the vacuum will require log pages before this one.
 */
static int
vacuum_log_prefetch_vacuum_block (THREAD_ENTRY * thread_p, VACUUM_DATA_ENTRY * entry)
{
  VACUUM_WORKER *worker = vacuum_get_vacuum_worker (thread_p);
  int error = NO_ERROR;
  LOG_LSA req_lsa;
  LOG_PAGEID log_pageid;
  LOG_PAGE *log_page;

  req_lsa.offset = LOG_PAGESIZE;

  assert (entry != NULL);

  worker->prefetch_first_pageid = VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (entry->get_blockid ());
  worker->prefetch_last_pageid = worker->prefetch_first_pageid + VACUUM_PREFETCH_LOG_BLOCK_BUFFER_PAGES - 1;

  for (log_pageid = worker->prefetch_first_pageid, log_page = (LOG_PAGE *) worker->prefetch_log_buffer;
       log_pageid <= worker->prefetch_last_pageid;
       log_pageid++, log_page = (LOG_PAGE *) (((char *) log_page) + LOG_PAGESIZE))
    {
      req_lsa.pageid = log_pageid;
      error = logpb_fetch_page (thread_p, &req_lsa, LOG_CS_SAFE_READER, log_page);
      if (error != NO_ERROR)
	{
	  assert (false);	// failure is not acceptable
	  vacuum_er_log_error (VACUUM_ER_LOG_ERROR, "cannot prefetch log page %lld", (long long int) log_pageid);

	  error = ER_FAILED;
	  goto end;
	}
    }

  vacuum_er_log (VACUUM_ER_LOG_MASTER, "VACUUM : prefetched %llu log pages from %lld to %lld",
		 (unsigned long long int) VACUUM_PREFETCH_LOG_BLOCK_BUFFER_PAGES,
		 (long long int) worker->prefetch_first_pageid, (long long int) worker->prefetch_last_pageid);

end:
  return error;
}


/*
 * vacuum_fetch_log_page () - Loads a log page to be processed by vacuum from vacuum block buffer or log page buffer or
 *			      disk log archive.
 *
 * thread_p (in):
 * log_pageid (in): log page logical id
 * log_page_p (in/out): pre-allocated buffer to store one log page
 *
 */
static int
vacuum_fetch_log_page (THREAD_ENTRY * thread_p, LOG_PAGEID log_pageid, LOG_PAGE * log_page_p)
{
  int error = NO_ERROR;

  if (vacuum_is_thread_vacuum (thread_p))
    {
      // try to fetch from prefetched pages
      VACUUM_WORKER *worker = vacuum_get_vacuum_worker (thread_p);

      assert (worker != NULL);
      assert (log_page_p != NULL);

      perfmon_inc_stat (thread_p, PSTAT_VAC_NUM_PREFETCH_REQUESTS_LOG_PAGES);

      if (worker->prefetch_first_pageid <= log_pageid && log_pageid <= worker->prefetch_last_pageid)
	{
	  /* log page is cached */
	  size_t page_index = log_pageid - worker->prefetch_first_pageid;
	  memcpy (log_page_p, worker->prefetch_log_buffer + page_index * LOG_PAGESIZE, LOG_PAGESIZE);

	  assert (log_page_p->hdr.logical_pageid == log_pageid);	// should be the correct page

	  perfmon_inc_stat (thread_p, PSTAT_VAC_NUM_PREFETCH_HITS_LOG_PAGES);
	  return NO_ERROR;
	}
      else
	{
	  vacuum_er_log (VACUUM_ER_LOG_WARNING | VACUUM_ER_LOG_LOGGING,
			 "log page %lld is not in prefetched range %lld - %lld",
			 (long long int) log_pageid, (long long int) worker->prefetch_first_pageid,
			 (long long int) worker->prefetch_last_pageid);
	}
      // fall through
    }
  else
    {
      // there are two possible paths here
      // 1. vacuum_process_log_block (when caller must be vacuum worker)
      // 2. vacuum_recover_lost_block_data (when caller is boot thread)
      // this must be second case
    }
  // need to fetch from log

  LOG_LSA req_lsa;
  req_lsa.pageid = log_pageid;
  req_lsa.offset = LOG_PAGESIZE;
  error = logpb_fetch_page (thread_p, &req_lsa, LOG_CS_SAFE_READER, log_page_p);
  if (error != NO_ERROR)
    {
      assert (false);		// failure is not acceptable
      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "vacuum_fetch_log_page");
      error = ER_FAILED;
    }

  return error;
}

/*
 * print_not_vacuumed_to_log () - prints to log info related to a not vacuumed OID (either from HEAP or BTREE)
 *
 * rerturn: void.
 * oid (in): The not vacuumed instance OID
 * class_oid (in): The class to which belongs the oid
 * rec_header (in): The record header of the not vacuumed record
 * btree_node_type (in): If the oid is not vacuumed from BTREE then this is
 *			 the type node. If <0 then the OID comes from heap.
 *
 */
static void
print_not_vacuumed_to_log (OID * oid, OID * class_oid, MVCC_REC_HEADER * rec_header, int btree_node_type)
{
#define TEMP_BUFFER_SIZE 1024
  char mess[TEMP_BUFFER_SIZE], *p = mess;
  bool is_btree = (btree_node_type >= 0 ? true : false);

  if (is_btree)
    {
      p += sprintf (p, "Found not vacuumed BTREE record");
    }
  else
    {
      p += sprintf (p, "Found not vacuumed HEAP record");
    }
  p +=
    sprintf (p, " with oid=%d|%d|%d, class_oid=%d|%d|%d", (int) oid->volid, oid->pageid, (int) oid->slotid,
	     (int) class_oid->volid, class_oid->pageid, (int) class_oid->slotid);
  if (MVCC_IS_FLAG_SET (rec_header, OR_MVCC_FLAG_VALID_INSID))
    {
      p += sprintf (p, ", insert_id=%llu", (unsigned long long int) MVCC_GET_INSID (rec_header));
    }
  else
    {
      p += sprintf (p, ", insert_id=missing");
    }
  if (MVCC_IS_HEADER_DELID_VALID (rec_header))
    {
      p += sprintf (p, ", delete_id=%llu", (unsigned long long int) MVCC_GET_DELID (rec_header));
    }
  else
    {
      p += sprintf (p, ", delete_id=missing");
    }
  p += sprintf (p, ", oldest_mvcc_id=%llu", (unsigned long long int) vacuum_Data.oldest_unvacuumed_mvccid);
  if (is_btree)
    {
      const char *type_str = NULL;

      switch (btree_node_type)
	{
	case BTREE_LEAF_NODE:
	  type_str = "LEAF";
	  break;
	case BTREE_NON_LEAF_NODE:
	  type_str = "NON_LEAF";
	  break;
	case BTREE_OVERFLOW_NODE:
	  type_str = "OVERFLOW";
	  break;
	default:
	  type_str = "UNKNOWN";
	  break;
	}
      p += sprintf (p, ", node_type=%s", type_str);
    }
  p += sprintf (p, "\n");

  er_log_debug (ARG_FILE_LINE, "%s", mess);
}

/*
 * vacuum_check_not_vacuumed_recdes () - checks if an OID should've been vacuumed (using a record descriptor)
 *
 * return: DISK_INVALID if the OID was not vacuumed, DISK_VALID if it was
 *	   and DISK_ERROR in case of an error.
 * thread_p (in):
 * oid (in): The not vacuumed instance OID
 * class_oid (in): The class to which the oid belongs
 * recdes (in): The not vacuumed record
 * btree_node_type (in): If the oid is not vacuumed from BTREE then this is
 *			 the type node. If <0 then the OID comes from heap.
 *
 */
DISK_ISVALID
vacuum_check_not_vacuumed_recdes (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, RECDES * recdes,
				  int btree_node_type)
{
  MVCC_REC_HEADER rec_header;

  if (or_mvcc_get_header (recdes, &rec_header) != NO_ERROR)
    {
      return DISK_ERROR;
    }

  return vacuum_check_not_vacuumed_rec_header (thread_p, oid, class_oid, &rec_header, btree_node_type);
}

/*
 * is_not_vacuumed_and_lost () - checks if a record should've been vacuumed (using a record header)
 *
 * return: true if the record was not vacuumed and is completely lost.
 * thread_p (in):
 * rec_header (in): The header of the record to be checked
 *
 */
static bool
is_not_vacuumed_and_lost (THREAD_ENTRY * thread_p, MVCC_REC_HEADER * rec_header)
{
  MVCC_SATISFIES_VACUUM_RESULT res;

  res = mvcc_satisfies_vacuum (thread_p, rec_header, vacuum_Data.oldest_unvacuumed_mvccid);
  switch (res)
    {
    case VACUUM_RECORD_REMOVE:
      /* Record should have been vacuumed by now. */
      return true;

    case VACUUM_RECORD_DELETE_INSID_PREV_VER:
      /* Record insert & previous version should have been vacuumed by now. */
      return true;

    case VACUUM_RECORD_CANNOT_VACUUM:
      return false;

    default:
      return false;
    }
}

/*
 * vacuum_check_not_vacuumed_rec_header () - checks if an OID should've been vacuumed (using a record header)
 *
 * return: DISK_INVALID if the OID was not vacuumed, DISK_VALID if it was
 *	   and DISK_ERROR in case of an error.
 * thread_p (in):
 * oid (in): The not vacuumed instance OID
 * class_oid (in): The class to which belongs the oid
 * rec_header (in): The not vacuumed record header
 * btree_node_type (in): If the oid is not vacuumed from BTREE then this is
 *			 the type node. If <0 then the OID comes from heap.
 *
 */
DISK_ISVALID
vacuum_check_not_vacuumed_rec_header (THREAD_ENTRY * thread_p, OID * oid, OID * class_oid, MVCC_REC_HEADER * rec_header,
				      int btree_node_type)
{
  if (is_not_vacuumed_and_lost (thread_p, rec_header))
    {
      OID cls_oid;
      if (class_oid == NULL || OID_ISNULL (class_oid))
	{
	  if (heap_get_class_oid (thread_p, oid, &cls_oid) != S_SUCCESS)
	    {
	      ASSERT_ERROR ();
	      return DISK_ERROR;
	    }
	  class_oid = &cls_oid;
	}
      print_not_vacuumed_to_log (oid, class_oid, rec_header, btree_node_type);

      assert (false);
      return DISK_INVALID;
    }

  return DISK_VALID;
}

/*
 * vacuum_get_first_page_dropped_files () - Get the first allocated vpid of vacuum_Dropped_files_vfid.
 *
 * return    : VPID *
 * thread_p (in):
 * first_page_vpid (out):
 *
 */
static int
vacuum_get_first_page_dropped_files (THREAD_ENTRY * thread_p, VPID * first_page_vpid)
{
  assert (!VFID_ISNULL (&vacuum_Dropped_files_vfid));
  return file_get_sticky_first_page (thread_p, &vacuum_Dropped_files_vfid, first_page_vpid);
}

/*
 * vacuum_is_mvccid_vacuumed () - Return true if MVCCID should be vacuumed.
 *				  It must be older than vacuum_Data->oldest_unvacuumed_mvccid.
 *
 * return  : True/false.
 * id (in) : MVCCID to check.
 */
bool
vacuum_is_mvccid_vacuumed (MVCCID id)
{
  if (id < vacuum_Data.oldest_unvacuumed_mvccid)
    {
      return true;
    }

  return false;
}

/*
 * vacuum_log_redoundo_vacuum_record () - Log vacuum of a REL or BIG heap record
 *
 * return	      : Error code.
 * thread_p (in)      : Thread entry.
 * page_p (in)	      : Page pointer.
 * slotid (in)	      : slot id
 * undo_recdes (in)   : record descriptor before vacuuming
 * reusable (in)      :
 *
 * NOTE: Some values in slots array are modified and set to negative values.
 */
static void
vacuum_log_redoundo_vacuum_record (THREAD_ENTRY * thread_p, PAGE_PTR page_p, PGSLOTID slotid, RECDES * undo_recdes,
				   bool reusable)
{
  LOG_DATA_ADDR addr;
  LOG_CRUMB undo_crumbs[2];
  int num_undo_crumbs;

  assert (slotid >= 0 && slotid < ((SPAGE_HEADER *) page_p)->num_slots);

  /* Initialize log data. */
  addr.offset = slotid;
  addr.pgptr = page_p;
  addr.vfid = NULL;

  if (reusable)
    {
      addr.offset |= VACUUM_LOG_VACUUM_HEAP_REUSABLE;
    }

  undo_crumbs[0].length = sizeof (undo_recdes->type);
  undo_crumbs[0].data = (char *) &undo_recdes->type;
  undo_crumbs[1].length = undo_recdes->length;
  undo_crumbs[1].data = undo_recdes->data;
  num_undo_crumbs = 2;

  /* Log undoredo with NULL redo crumbs - the redo function (vacuum_rv_redo_vacuum_heap_record) require only
   * the object's address to re-vacuum */
  log_append_undoredo_crumbs (thread_p, RVVAC_HEAP_RECORD_VACUUM, &addr, num_undo_crumbs, 0, undo_crumbs, NULL);
}

/*
 * vacuum_rv_undo_vacuum_heap_record () - undo function for RVVAC_HEAP_RECORD_VACUUM
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery structure.
 */
int
vacuum_rv_undo_vacuum_heap_record (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  rcv->offset = (rcv->offset & (~VACUUM_LOG_VACUUM_HEAP_MASK));

  return heap_rv_redo_insert (thread_p, rcv);
}

/*
 * vacuum_rv_redo_vacuum_heap_record () - redo function for RVVAC_HEAP_RECORD_VACUUM
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery structure.
 */
int
vacuum_rv_redo_vacuum_heap_record (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  INT16 slotid;
  bool reusable;

  slotid = (rcv->offset & (~VACUUM_LOG_VACUUM_HEAP_MASK));
  reusable = (rcv->offset & VACUUM_LOG_VACUUM_HEAP_REUSABLE) != 0;

  spage_vacuum_slot (thread_p, rcv->pgptr, slotid, reusable);

  if (spage_need_compact (thread_p, rcv->pgptr) == true)
    {
      (void) spage_compact (thread_p, rcv->pgptr);
    }

  pgbuf_set_dirty (thread_p, rcv->pgptr, DONT_FREE);

  return NO_ERROR;
}

/*
 * vacuum_find_last_mvcc_op_log_lsa () - Look back from a log record, record by record, for the last MVCC op log record.
 *
 * return              : Error code.
 * thread_p (in)       : Thread entry.
 * start_lsa (in)      : The log record to start from.
 * stop_at_pageid (in) : The search does not go into this log page or before it.
 * access_mode (in)    : Access mode for the log pages.
 * found_lsa (out)     : The MVCC op log record, or NULL_LSA when the search reaches stop_at_pageid, or a vacuum complete
 *			 record, first.
 */
int
vacuum_find_last_mvcc_op_log_lsa (THREAD_ENTRY * thread_p, const LOG_LSA * start_lsa, LOG_PAGEID stop_at_pageid,
				  LOG_CS_ACCESS_MODE access_mode, LOG_LSA * found_lsa)
{
  int error_code = NO_ERROR;
  char log_page_buf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
  LOG_PAGE *log_page_p = (LOG_PAGE *) PTR_ALIGN (log_page_buf, MAX_ALIGNMENT);
  LOG_RECORD_HEADER log_rec_header;
  LOG_LSA log_lsa = *start_lsa;

  LSA_SET_NULL (found_lsa);
  log_page_p->hdr.logical_pageid = NULL_PAGEID;
  log_page_p->hdr.offset = NULL_OFFSET;

  while (log_lsa.pageid > stop_at_pageid)
    {
      if (log_page_p->hdr.logical_pageid != log_lsa.pageid)
	{
	  /* Get log page. */
	  error_code = logpb_fetch_page (thread_p, &log_lsa, access_mode, log_page_p);
	  if (error_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      return error_code;
	    }
	}
      log_rec_header = *LOG_GET_LOG_RECORD_HEADER (log_page_p, &log_lsa);
      if (log_rec_header.type == LOG_MVCC_UNDO_DATA || log_rec_header.type == LOG_MVCC_UNDOREDO_DATA
	  || log_rec_header.type == LOG_MVCC_DIFF_UNDOREDO_DATA)
	{
	  LSA_COPY (found_lsa, &log_lsa);
	  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
			 "vacuum_find_last_mvcc_op_log_lsa, found mvcc op at lsa = %lld|%d ", LSA_AS_ARGS (found_lsa));
	  return NO_ERROR;
	}
      else if (log_rec_header.type == LOG_SYSOP_END)
	{
	  /* we need to check if it is a logical MVCC undo */
	  LOG_REC_SYSOP_END *sysop_end = NULL;
	  LOG_LSA copy_lsa = log_lsa;

	  LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_RECORD_HEADER), &copy_lsa, log_page_p);
	  LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (LOG_REC_SYSOP_END), &copy_lsa, log_page_p);
	  sysop_end = (LOG_REC_SYSOP_END *) (log_page_p->area + copy_lsa.offset);
	  if (sysop_end->type == LOG_SYSOP_END_LOGICAL_MVCC_UNDO)
	    {
	      LSA_COPY (found_lsa, &log_lsa);
	      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY,
			     "vacuum_find_last_mvcc_op_log_lsa, found mvcc op at lsa = %lld|%d ",
			     LSA_AS_ARGS (found_lsa));
	      return NO_ERROR;
	    }
	}
      else if (log_rec_header.type == LOG_REDO_DATA)
	{
	  /* is vacuum complete? */
	  LOG_REC_REDO *redo = NULL;
	  LOG_LSA copy_lsa = log_lsa;

	  LOG_READ_ADD_ALIGN (thread_p, sizeof (LOG_RECORD_HEADER), &copy_lsa, log_page_p);
	  LOG_READ_ADVANCE_WHEN_DOESNT_FIT (thread_p, sizeof (LOG_REC_REDO), &copy_lsa, log_page_p);
	  redo = (LOG_REC_REDO *) (log_page_p->area + copy_lsa.offset);
	  if (redo->data.rcvindex == RVVAC_COMPLETE)
	    {
	      /* stop looking */
	      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_RECOVERY, "%s",
			     "vacuum_find_last_mvcc_op_log_lsa, complete vacuum ");
	      return NO_ERROR;
	    }
	}

      LSA_COPY (&log_lsa, &log_rec_header.back_lsa);
    }

  return NO_ERROR;
}

/*
 * vacuum_set_recovery_lsa () - Save the LSA where vacuum starts its search for the lost block data when recovery finds
 *				no MVCC op log record: the recovery starting LSA, or a vacuum complete record
 *				(RVVAC_COMPLETE) that recovery redid. Every MVCC op log record before a vacuum complete
 *				record is vacuumed, so the search must not go past it. Only the boot thread calls it,
 *				before the vacuum threads exist.
 *
 * return   : Void.
 * lsa (in) : Recovery starting LSA, or LSA of a vacuum complete record that recovery redid.
 */
void
vacuum_set_recovery_lsa (const LOG_LSA * lsa)
{
  LSA_COPY (&vacuum_Data.recovery_lsa, lsa);
}

/*
 * vacuum_notify_server_shutdown () - Notify vacuum that server shutdown was requested. It should stop executing new
 *				      jobs.
 *
 * return : Void.
 */
void
vacuum_notify_server_shutdown (void)
{
  vacuum_Data.shutdown_sequence.request_shutdown ();
}

#if !defined (NDEBUG)
/*
 * vacuum_data_check_page_fix () - Check fix counts on vacuum data pages are not off.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 */
static void
vacuum_verify_vacuum_data_page_fix_count (THREAD_ENTRY * thread_p)
{
  assert (pgbuf_get_fix_count ((PAGE_PTR) vacuum_Data.first_page) == 1);
  assert (vacuum_Data.last_page == vacuum_Data.first_page
	  || pgbuf_get_fix_count ((PAGE_PTR) vacuum_Data.last_page) == 1);
  if (vacuum_Data.first_page == vacuum_Data.last_page)
    {
      assert (pgbuf_get_hold_count (thread_p) == 1);
    }
  else
    {
      assert (pgbuf_get_fix_count ((PAGE_PTR) vacuum_Data.last_page) == 1);
      assert (pgbuf_get_hold_count (thread_p) == 2);
    }
}
#endif /* !NDEBUG */

/*
 * vacuum_rv_check_at_undo () - check and modify undo record header to satisfy vacuum status
 *
 * return	 : Error code.
 * thread_p (in) : Thread entry.
 * pgptr (in)	 : Page where record resides.
 * slotid (in)   : Record slot.
 * rec_type (in) : Expected record type.
 *
 * Note: This function will update the record to be valid in terms of vacuuming. Insert ID and prev version
 *       must be removed from the record at undo, if the record was subject to vacuuming but skipped
 *       during an update/delete operation. This happens when the record is changed before vacuum reaches it,
 *       and when it is reached its new header is different and not qualified for vacuum anymore.
 */
int
vacuum_rv_check_at_undo (THREAD_ENTRY * thread_p, PAGE_PTR pgptr, INT16 slotid, INT16 rec_type)
{
  MVCC_REC_HEADER rec_header;
  MVCC_SATISFIES_VACUUM_RESULT can_vacuum;
  RECDES recdes = RECDES_INITIALIZER;
  char data_buffer[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];

  /* get record header according to record type */
  if (rec_type == REC_BIGONE)
    {
      if (heap_get_mvcc_rec_header_from_overflow (pgptr, &rec_header, &recdes) != NO_ERROR)
	{
	  assert_release (false);
	  return ER_FAILED;
	}
      recdes.type = REC_BIGONE;
    }
  else
    {
      recdes.data = PTR_ALIGN (data_buffer, MAX_ALIGNMENT);
      recdes.area_size = DB_PAGESIZE;
      if (spage_get_record (thread_p, pgptr, slotid, &recdes, COPY) != S_SUCCESS)
	{
	  assert_release (false);
	  return ER_FAILED;
	}

      if (or_mvcc_get_header (&recdes, &rec_header) != NO_ERROR)
	{
	  assert_release (false);
	  return ER_FAILED;
	}
    }

  assert (recdes.type == rec_type);

  if (log_is_in_crash_recovery ())
    {
      /* always clear flags when recovering from crash - all the objects are visible anyway */
      if (MVCC_IS_FLAG_SET (&rec_header, OR_MVCC_FLAG_VALID_INSID))
	{
	  /* Note: PREV_VERSION flag should be set only if VALID_INSID flag is set  */
	  can_vacuum = VACUUM_RECORD_DELETE_INSID_PREV_VER;
	}
      else
	{
	  assert (!MVCC_IS_FLAG_SET (&rec_header, OR_MVCC_FLAG_VALID_PREV_VERSION));
	  can_vacuum = VACUUM_RECORD_CANNOT_VACUUM;
	}
    }
  else
    {
      can_vacuum = mvcc_satisfies_vacuum (thread_p, &rec_header, log_Gl.mvcc_table.get_global_oldest_visible ());
    }

  /* it is impossible to restore a record that should be removed by vacuum */
  assert (can_vacuum != VACUUM_RECORD_REMOVE);

  if (can_vacuum == VACUUM_RECORD_DELETE_INSID_PREV_VER)
    {
      /* the undo/redo record was qualified to have its insid and prev version vacuumed;
       * do this here because it is possible that vacuum have missed it during update/delete operation */
      if (rec_type == REC_BIGONE)
	{
	  assert (MVCC_IS_FLAG_SET (&rec_header, OR_MVCC_FLAG_VALID_INSID | OR_MVCC_FLAG_VALID_PREV_VERSION));
	  MVCC_SET_INSID (&rec_header, MVCCID_ALL_VISIBLE);
	  LSA_SET_NULL (&rec_header.prev_version_lsa);

	  if (heap_set_mvcc_rec_header_on_overflow (pgptr, &rec_header) != NO_ERROR)
	    {
	      assert_release (false);
	      return ER_FAILED;
	    }
	}
      else
	{
	  MVCC_CLEAR_FLAG_BITS (&rec_header, OR_MVCC_FLAG_VALID_INSID | OR_MVCC_FLAG_VALID_PREV_VERSION);

	  if (or_mvcc_set_header (&recdes, &rec_header) != NO_ERROR)
	    {
	      assert_release (false);
	      return ER_FAILED;
	    }

	  /* update the record */
	  if (spage_update (thread_p, pgptr, slotid, &recdes) != SP_SUCCESS)
	    {
	      assert_release (false);
	      return ER_FAILED;
	    }
	}

      pgbuf_set_dirty (thread_p, pgptr, DONT_FREE);
    }

  return NO_ERROR;
}

/*
 * vacuum_is_empty() - Checks if the vacuum is empty.
 *
 * return :- true or false
 */
bool
vacuum_is_empty (void)
{
  if (vacuum_Data.first_page->index_unvacuumed == vacuum_Data.first_page->index_free)
    {
      assert (vacuum_Data.first_page == vacuum_Data.last_page);
      assert (vacuum_Data.last_page->index_unvacuumed == 0);
      return true;
    }

  return false;
}

#if defined (SA_MODE)
/*
 * vacuum_sa_is_complete () - Did the stand-alone vacuum of this process run to the end?
 *
 * return : true when xvacuum processed every log block, the last partial one included, so no MVCC garbage and no
 *	    reclaim that vacuum owes is left; false when vacuum is disabled, was skipped, failed or was interrupted.
 */
bool
vacuum_sa_is_complete (void)
{
  return vacuum_Data.is_vacuum_complete;
}
#endif /* SA_MODE */

/*
 *  vacuum_sa_reflect_last_blockid () - Update vacuum last blockid on SA_MODE
 *
 *  thread_p(in) :- Thread context.
 */
void
vacuum_sa_reflect_last_blockid (THREAD_ENTRY * thread_p)
{
  if (VPID_ISNULL (&vacuum_Data_load.vpid_first))
    {
      // database is freshly created or boot was aborted without doing anything
      return;
    }
  if (vacuum_Data.is_restoredb_session)
    {
      // restoredb doesn't vacuum; we cannot do this here
      return;
    }

  vacuum_data_load_first_and_last_page (thread_p);

#if defined (SA_MODE)
  if (!vacuum_Data.is_vacuum_complete)
    {
      /* A failed or skipped vacuum may leave full blocks, or a partial block published by later shutdown logging.
       * Persist queued entries before log_final, and never reflect unfinished blocks as already covered. */
      thread_type save_type;
      vacuum_convert_thread_to_master (thread_p, save_type);
      vacuum_Data.update ();
      vacuum_restore_thread (thread_p, save_type);

      if (!vacuum_Data.is_empty () || log_Gl.hdr.does_block_need_vacuum)
	{
	  vacuum_data_unload_first_and_last_page (thread_p);
	  return;
	}
    }
#endif /* SA_MODE */

  VACUUM_LOG_BLOCKID last_blockid = logpb_last_complete_blockid ();

  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA,
		 "vacuum_sa_reflect_last_blockid: last_blockid=%lld, append_prev_pageid=%d\n",
		 (long long int) last_blockid, (int) log_Gl.append.prev_lsa.load ().pageid);
  if (last_blockid == VACUUM_NULL_LOG_BLOCKID)
    {
      vacuum_data_unload_first_and_last_page (thread_p);
      return;
    }

  vacuum_Data.set_last_blockid (last_blockid);
  log_Gl.hdr.vacuum_last_blockid = last_blockid;
  vacuum_data_empty_update_last_blockid (thread_p);

  vacuum_data_unload_first_and_last_page (thread_p);
}

static void
vacuum_data_empty_update_last_blockid (THREAD_ENTRY * thread_p)
{
  assert (vacuum_is_empty ());

  VACUUM_DATA_PAGE *data_page = vacuum_Data.first_page;
  assert (data_page != NULL);

  /* We should have only 1 page in vacuum_Data. */
  assert (vacuum_Data.first_page == vacuum_Data.last_page);

  vacuum_init_data_page_with_last_blockid (thread_p, vacuum_Data.first_page, vacuum_Data.get_last_blockid ());

  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA,
		 "vacuum_data_empty_update_last_blockid: update last_blockid=%lld in page %d|%d at lsa %lld|%d",
		 (long long int) vacuum_Data.get_last_blockid (), PGBUF_PAGE_STATE_ARGS ((PAGE_PTR) (data_page)));
}

/*
 * vacuum_convert_thread_to_master () - convert thread to vacuum master
 *
 * thread_p (in)   : thread entry
 * save_type (out) : thread entry old type
 */
static void
vacuum_convert_thread_to_master (THREAD_ENTRY * thread_p, thread_type & save_type)
{
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  save_type = thread_p->type;
  thread_p->type = TT_VACUUM_MASTER;
  __atomic_store_n (&thread_p->vacuum_worker, &vacuum_Master, __ATOMIC_RELEASE);
  if (thread_p->get_system_tdes () == NULL)
    {
      thread_p->claim_system_worker ();
    }
}

/*
 * vacuum_convert_thread_to_worker - convert this thread to a vacuum worker
 *
 * thread_p (in)   : thread entry
 * worker (in)     : vacuum worker context
 * save_type (out) : save previous thread type
 */
static void
vacuum_convert_thread_to_worker (THREAD_ENTRY * thread_p, VACUUM_WORKER * worker, thread_type & save_type)
{
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  save_type = thread_p->type;
  thread_p->type = TT_VACUUM_WORKER;
  __atomic_store_n (&thread_p->vacuum_worker, worker, __ATOMIC_RELEASE);
  if (thread_p->get_system_tdes () == NULL)
    {
      thread_p->claim_system_worker ();
    }
}

/*
 * vacuum_restore_thread - restore thread previously converted to a vacuum worker
 *
 * thread_p (in)  : thread entry
 * save_type (in) : saved type of thread entry
 */
static void
vacuum_restore_thread (THREAD_ENTRY * thread_p, thread_type save_type)
{
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  thread_p->type = save_type;
  __atomic_store_n (&thread_p->vacuum_worker, (VACUUM_WORKER *) NULL, __ATOMIC_RELEASE);
  thread_p->retire_system_worker ();
  thread_p->tran_index = LOG_SYSTEM_TRAN_INDEX;	// restore tran_index
}

/*
 * vacuum_rv_es_nop () - Skip recovery operation for external storage.
 *
 * return	 : NO_ERROR.
 * thread_p (in) : Thread entry.
 * rcv (in)	 : Recovery data.
 */
int
vacuum_rv_es_nop (THREAD_ENTRY * thread_p, LOG_RCV * rcv)
{
  /* Do nothing */
  return NO_ERROR;
}

#if defined (SERVER_MODE)
/*
 * vacuum_notify_es_deleted () - External storage file cannot be deleted
 *				    when transaction is ended and MVCC is
 *				    used. Vacuum must be notified instead and
 *				    file is deleted when it is no longer
 *				    visible.
 *
 * return	 : Void.
 * thread_p (in) : Thread entry.
 * uri (in)	 : File location URI.
 */
void
vacuum_notify_es_deleted (THREAD_ENTRY * thread_p, const char *uri)
{
#define ES_NOTIFY_VACUUM_FOR_DELETE_BUFFER_SIZE \
  (INT_ALIGNMENT +	/* Aligning buffer start */	      \
   OR_INT_SIZE +	/* String length */		      \
   ES_MAX_URI_LEN +	/* URI string */	  	      \
   INT_ALIGNMENT)		/* Alignment of packed string */

  LOG_DATA_ADDR addr;
  int length;
  char data_buf[ES_NOTIFY_VACUUM_FOR_DELETE_BUFFER_SIZE];
  char *data = NULL;

  addr.offset = -1;
  addr.pgptr = NULL;
  addr.vfid = NULL;

  /* Compute the total length required to pack string */
  length = or_packed_string_length (uri, NULL);

  /* Check there is enough space in data buffer to pack the string */
  assert (length <= (int) (ES_NOTIFY_VACUUM_FOR_DELETE_BUFFER_SIZE - INT_ALIGNMENT));

  /* Align buffer to prepare for packing string */
  data = PTR_ALIGN (data_buf, INT_ALIGNMENT);

  /* Pack string */
  (void) or_pack_string (data, uri);

  /* This is not actually ever undone, but vacuum will process undo data of log entry. */
  log_append_undo_data (thread_p, RVES_NOTIFY_VACUUM, &addr, length, data);
}
#endif /* SERVER_MODE */

//
// vacuum_check_shutdown_interruption () - check error occurs due to shutdown interrupting
//
// thread_p (in)   : thread entry
// error_code (in) : error code
//
static void
vacuum_check_shutdown_interruption (const THREAD_ENTRY * thread_p, int error_code)
{
  ASSERT_ERROR ();
  // interrupted is accepted if:
  // 1. this is an active worker thread
  // 2. or server is shutting down
  // 3. or an OOS lookup is deferred (ER_VACUUM_OOS_LOOKUP_DEFERRED)
  // 4. or the system gave no memory
  assert (!vacuum_is_thread_vacuum_worker (thread_p) || (thread_p->shutdown && error_code == ER_INTERRUPTED)
	  || vacuum_is_oos_deferral (error_code) || error_code == ER_OUT_OF_VIRTUAL_MEMORY);
}

//
// vacuum_is_oos_deferral () - is the error one that leaves a log block for a later run because of its OOS work?
//
// return          : true for a failed OOS file lookup (CBRD-27933) or a timed-out wait in an OOS reclaim (CBRD-28377)
// error_code (in) : error code
//
static bool
vacuum_is_oos_deferral (int error_code)
{
  return error_code == ER_VACUUM_OOS_LOOKUP_DEFERRED || error_code == ER_VACUUM_OOS_RECLAIM_DEFERRED;
}

//
// vacuum_reset_data_after_copydb () - reset vacuum data after copydb. the source database was completely vacuumed
//                                     before the copy (xboot_copy refuses to copy otherwise, unless vacuum is
//                                     disabled), so there should be no actual data; however, last_blockid remains
//                                     set in first data entry
//
int
vacuum_reset_data_after_copydb (THREAD_ENTRY * thread_p)
{
  assert (vacuum_Data.first_page == NULL && vacuum_Data.last_page == NULL);
  assert (!VFID_ISNULL (&vacuum_Data.vacuum_data_file));

  int error_code = NO_ERROR;
  FILE_DESCRIPTORS fdes;

  error_code = file_descriptor_get (thread_p, &vacuum_Data.vacuum_data_file, &fdes);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  assert (!VPID_ISNULL (&fdes.vacuum_data.vpid_first));

  vacuum_Data.first_page = vacuum_fix_data_page (thread_p, &fdes.vacuum_data.vpid_first);
  if (vacuum_Data.first_page == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  // there should be no data
  assert (VPID_ISNULL (&vacuum_Data.first_page->next_page));
  assert (vacuum_Data.first_page->index_free == 0);

  vacuum_init_data_page_with_last_blockid (thread_p, vacuum_Data.first_page, VACUUM_NULL_LOG_BLOCKID);

  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA, "Reset vacuum data page %d|%d, lsa %lld|%d, after copydb",
		 PGBUF_PAGE_STATE_ARGS ((PAGE_PTR) vacuum_Data.first_page));

  vacuum_unfix_first_and_last_data_page (thread_p);

  return NO_ERROR;
}

//
// vacuum_empty_dropped_files () - remove every entry of dropped files, with the log record of their cleanup. a page
//                                 that cannot be read ends the chain: the link to it is cut.
//
// return                  : error code
// thread_p (in)           : thread entry
// dropped_files_vfid (in) : dropped files file
// n_removed (out)         : number of removed entries
//
static int
vacuum_empty_dropped_files (THREAD_ENTRY * thread_p, const VFID * dropped_files_vfid, int *n_removed)
{
  VPID vpid = VPID_INITIALIZER;
  VPID null_vpid = VPID_INITIALIZER;
  VACUUM_DROPPED_FILES_PAGE *page = NULL;
  VACUUM_DROPPED_FILES_PAGE *next_page = NULL;
  INT16 removed_entries[VACUUM_DROPPED_FILES_MAX_PAGE_CAPACITY];
  INT16 n_page_entries, i;
  LOG_CRUMB redo_crumbs[2];
  LOG_DATA_ADDR addr = LOG_DATA_ADDR_INITIALIZER;
  int error_code = NO_ERROR;

  *n_removed = 0;

  error_code = file_get_sticky_first_page (thread_p, dropped_files_vfid, &vpid);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }

  page = vacuum_fix_dropped_entries_page (thread_p, &vpid, PGBUF_LATCH_WRITE);
  if (page == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  while (page != NULL)
    {
      n_page_entries = page->n_dropped_files;
      if (n_page_entries > 0)
	{
	  // from the last entry, the order in which vacuum_cleanup_dropped_files () logs the entries it removes
	  for (i = 0; i < n_page_entries; i++)
	    {
	      removed_entries[i] = n_page_entries - 1 - i;
	    }
	  redo_crumbs[0].data = &n_page_entries;
	  redo_crumbs[0].length = sizeof (n_page_entries);
	  redo_crumbs[1].data = removed_entries;
	  redo_crumbs[1].length = n_page_entries * sizeof (removed_entries[0]);
	  addr.vfid = dropped_files_vfid;
	  addr.pgptr = (PAGE_PTR) page;
	  addr.offset = 0;
	  log_append_redo_crumbs (thread_p, RVVAC_DROPPED_FILE_CLEANUP, &addr, 2, redo_crumbs);

	  page->n_dropped_files = 0;
	  *n_removed += n_page_entries;
	  vacuum_set_dirty_dropped_entries_page (thread_p, page, DONT_FREE);
	}

      next_page = NULL;
      vpid = page->next_page;
      if (!VPID_ISNULL (&vpid))
	{
	  // a crash that lost the log can leave a link to a page that never reached the disk
	  next_page = (VACUUM_DROPPED_FILES_PAGE *) pgbuf_fix (thread_p, &vpid, OLD_PAGE_MAYBE_DEALLOCATED,
							       PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
	  if (next_page != NULL && pgbuf_get_page_ptype (thread_p, (PAGE_PTR) next_page) != PAGE_DROPPED_FILES)
	    {
	      vacuum_unfix_dropped_entries_page (thread_p, next_page);
	    }
	  if (next_page == NULL)
	    {
	      er_clear ();
	      vacuum_dropped_files_set_next_page (thread_p, page, &null_vpid);
	    }
	}
      vacuum_unfix_dropped_entries_page (thread_p, page);
      page = next_page;
    }

  return NO_ERROR;
}

//
// vacuum_reset_data_after_log_recreate () - empty vacuum data and dropped files after the log was created again. the
//                                           blocks of vacuum data name pages of the old log, which no longer exist;
//                                           the records they cover stay unvacuumed. the entries of dropped files hold
//                                           MVCC IDs of the old log, which the MVCC IDs of the new log would precede.
//                                           a page of either chain that cannot be read ends the chain there.
//
// return                  : error code
// thread_p (in)           : thread entry
// vacuum_data_vfid (in)   : vacuum data file
// dropped_files_vfid (in) : dropped files file
//
int
vacuum_reset_data_after_log_recreate (THREAD_ENTRY * thread_p, const VFID * vacuum_data_vfid,
				      const VFID * dropped_files_vfid)
{
  assert (vacuum_Data.first_page == NULL && vacuum_Data.last_page == NULL);

  int error_code = NO_ERROR;
  FILE_DESCRIPTORS fdes;
  VACUUM_DATA_PAGE *first_page = NULL;
  VACUUM_DATA_PAGE *data_page = NULL;
  VPID next_vpid = VPID_INITIALIZER;
  VPID page_vpid = VPID_INITIALIZER;
  int n_entries = 0;
  int n_freed_pages = 0;
  int n_dropped_files = 0;
  int save_tran_index = thread_p->tran_index;
  bool is_worker_claimed = false;
  bool is_chain_cut = false;

  if (VFID_ISNULL (vacuum_data_vfid))
    {
      return NO_ERROR;
    }

  error_code = file_descriptor_get (thread_p, vacuum_data_vfid, &fdes);
  if (error_code != NO_ERROR)
    {
      ASSERT_ERROR ();
      return error_code;
    }
  assert (!VPID_ISNULL (&fdes.vacuum_data.vpid_first));

  first_page = vacuum_fix_data_page (thread_p, &fdes.vacuum_data.vpid_first);
  if (first_page == NULL)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

  if (thread_p->get_system_tdes () == NULL)
    {
      // freeing pages needs a system operation, which the system transaction itself may not run
      thread_p->claim_system_worker ();
      is_worker_claimed = true;
    }
  log_sysop_start (thread_p);

  n_entries = first_page->index_free - MAX (first_page->index_unvacuumed, 0);
  next_vpid = first_page->next_page;
  while (!VPID_ISNULL (&next_vpid))
    {
      // a crash that lost the log can leave a link to a page that never reached the disk: the walk ends there, and
      // the init of the first page below cuts the chain
      data_page = (VACUUM_DATA_PAGE *) pgbuf_fix (thread_p, &next_vpid, OLD_PAGE_MAYBE_DEALLOCATED, PGBUF_LATCH_WRITE,
						  PGBUF_UNCONDITIONAL_LATCH);
      if (data_page != NULL && pgbuf_get_page_ptype (thread_p, (PAGE_PTR) data_page) != PAGE_VACUUM_DATA)
	{
	  vacuum_unfix_data_page (thread_p, data_page);
	}
      if (data_page == NULL)
	{
	  er_clear ();
	  is_chain_cut = true;
	  break;
	}
      n_entries += data_page->index_free - MAX (data_page->index_unvacuumed, 0);
      page_vpid = next_vpid;
      next_vpid = data_page->next_page;
      vacuum_unfix_data_page (thread_p, data_page);

      error_code = file_dealloc (thread_p, vacuum_data_vfid, &page_vpid, FILE_VACUUM_DATA);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto error;
	}
      n_freed_pages++;
    }

  if (!VFID_ISNULL (dropped_files_vfid))
    {
      error_code = vacuum_empty_dropped_files (thread_p, dropped_files_vfid, &n_dropped_files);
      if (error_code != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto error;
	}
    }

  // the first page stays, without blocks and without a last blockid, as after copydb
  vacuum_init_data_page_with_last_blockid (thread_p, first_page, VACUUM_NULL_LOG_BLOCKID);

  log_sysop_commit (thread_p);
  if (is_worker_claimed)
    {
      thread_p->retire_system_worker ();
      thread_p->tran_index = save_tran_index;
    }

  vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_DROPPED_FILES, "Reset vacuum data page %d|%d, lsa %lld|%d, "
		 "after the log was created again: dropped %d blocks, freed %d pages%s, removed %d dropped files",
		 PGBUF_PAGE_STATE_ARGS ((PAGE_PTR) first_page), n_entries, n_freed_pages,
		 is_chain_cut ? " up to a page that cannot be read" : "", n_dropped_files);

  vacuum_unfix_data_page (thread_p, first_page);

  return NO_ERROR;

error:
  log_sysop_abort (thread_p);
  if (is_worker_claimed)
    {
      thread_p->retire_system_worker ();
      thread_p->tran_index = save_tran_index;
    }
  vacuum_unfix_data_page (thread_p, first_page);
  return error_code;
}

static void
vacuum_init_data_page_with_last_blockid (THREAD_ENTRY * thread_p, VACUUM_DATA_PAGE * data_page,
					 VACUUM_LOG_BLOCKID blockid)
{
  vacuum_data_initialize_new_page (thread_p, data_page);
  data_page->data->blockid = blockid;
  log_append_redo_data2 (thread_p, RVVAC_DATA_INIT_NEW_PAGE, NULL, (PAGE_PTR) data_page, 0, sizeof (blockid), &blockid);
  vacuum_set_dirty_data_page (thread_p, data_page, DONT_FREE);
}

// *INDENT-OFF*
//
// C++
//

//
// vacuum_data
//
bool
vacuum_data::is_empty () const
{
  return has_one_page () && first_page->is_empty ();
}

bool
vacuum_data::has_one_page () const
{
  return first_page == last_page;
}

VACUUM_LOG_BLOCKID
vacuum_data::get_last_blockid (void) const
{
  return m_last_blockid;
}

VACUUM_LOG_BLOCKID
vacuum_data::get_first_blockid () const
{
  if (is_empty ())
    {
      return m_last_blockid;
    }
  return first_page->get_first_blockid ();
}

const VACUUM_DATA_ENTRY &
vacuum_data::get_first_entry () const
{
  assert (!is_empty ());
  return first_page->data[0];
}

void
vacuum_data::set_last_blockid (VACUUM_LOG_BLOCKID blockid)
{
  // first, make sure we string flags
  blockid = VACUUM_BLOCKID_WITHOUT_FLAGS (blockid);

#if !defined (NDEBUG)
  // sanity check - last_blockid should be less than last LSA's block
  LOG_LSA log_lsa = log_Gl.prior_info.prior_lsa;
  VACUUM_LOG_BLOCKID log_blockid = vacuum_get_log_blockid (log_lsa.pageid);
  assert (blockid < log_blockid);
#endif // NDEBUG

  m_last_blockid = blockid;
}

int
vacuum_data::update (vacuum_retry_schedule *retries)
{
  cubthread::entry *thread_p = &cubthread::get_entry ();
  int mark_finished;

  // three major operations need to be done here:
  //
  // 1. mark finished jobs as vacuumed/interrupted
  // 2. consume new blocks from log
  // 3. maintain oldest unvacuumed mvccid (for sanity checks)

  // For 3rd part, when vacuum data is not empty, the operation is trivial - just set to first block data oldest mvccid.
  // (the algorithm ensures that entries oldest mvccid is always ascending)
  // When vacuum data is empty, just don't update oldest_unvacuumed

  // first remove vacuumed blocks
  mark_finished = vacuum_data_mark_finished (thread_p, retries);

  // then consume new generated blocks
  vacuum_consume_buffer_log_blocks (thread_p);

  if (!vacuum_Data.is_empty ())
    {
      // buffer was not empty, we can trivially update to first entry oldest mvccid
      upgrade_oldest_unvacuumed (get_first_entry ().oldest_visible_mvccid);
    }

  return mark_finished;
}

void
vacuum_data::set_oldest_unvacuumed_on_boot ()
{
  // no thread safety needs to be considered here
  if (!log_Gl.hdr.does_block_need_vacuum)
    {
      // log_Gl.hdr.oldest_visible_mvccid may not remain uninitialized
      log_Gl.hdr.oldest_visible_mvccid = log_Gl.hdr.mvcc_next_id;
    }
  if (vacuum_Data.is_empty ())
    {
      oldest_unvacuumed_mvccid = log_Gl.hdr.oldest_visible_mvccid;
    }
  else
    {
      // set on first block oldest mvccid
      oldest_unvacuumed_mvccid = first_page->data[0].oldest_visible_mvccid;
      assert (oldest_unvacuumed_mvccid <= log_Gl.hdr.oldest_visible_mvccid);
    }
}

void
vacuum_data::upgrade_oldest_unvacuumed (MVCCID mvccid)
{
  assert (oldest_unvacuumed_mvccid <= mvccid);
  oldest_unvacuumed_mvccid = mvccid;
}

//
// vacuum_data_entry
//
vacuum_data_entry::vacuum_data_entry (const log_lsa &lsa, MVCCID oldest, MVCCID newest)
  : blockid (VACUUM_NULL_LOG_BLOCKID)
  , start_lsa (lsa)
  , oldest_visible_mvccid (oldest)
  , newest_mvccid (newest)
{
  assert (!lsa.is_null ());
  assert (MVCCID_IS_VALID (oldest));
  assert (MVCCID_IS_VALID (newest));
  /* No oldest <= newest check: a block that holds only RVOOS_NOTIFY_VACUUM records has the MVCCIDs of transactions
   * that had committed before the block started (see prior_update_header_mvcc_info). Vacuum decides on newest. */
  blockid = vacuum_get_log_blockid (start_lsa.pageid);
}

vacuum_data_entry::vacuum_data_entry (const log_header &hdr)
  : vacuum_data_entry (hdr.mvcc_op_log_lsa, hdr.oldest_visible_mvccid, hdr.newest_block_mvccid)
{
}

VACUUM_LOG_BLOCKID
vacuum_data_entry::get_blockid () const
{
  return VACUUM_BLOCKID_WITHOUT_FLAGS (blockid);
}

bool
vacuum_data_entry::is_available () const
{
  return VACUUM_BLOCK_STATUS_IS_AVAILABLE (blockid);
}

bool
vacuum_data_entry::is_vacuumed () const
{
  return VACUUM_BLOCK_STATUS_IS_VACUUMED (blockid);
}

bool
vacuum_data_entry::is_job_in_progress () const
{
  return VACUUM_BLOCK_STATUS_IS_IN_PROGRESS (blockid);
}

bool
vacuum_data_entry::was_interrupted () const
{
  return VACUUM_BLOCK_IS_INTERRUPTED (blockid);
}

void
vacuum_data_entry::set_vacuumed ()
{
  VACUUM_BLOCK_STATUS_SET_VACUUMED (blockid);
  VACUUM_BLOCK_CLEAR_INTERRUPTED (blockid);
}

void
vacuum_data_entry::set_job_in_progress ()
{
  VACUUM_BLOCK_STATUS_SET_IN_PROGRESS (blockid);
}

void
vacuum_data_entry::set_interrupted ()
{
  VACUUM_BLOCK_STATUS_SET_AVAILABLE (blockid);
  VACUUM_BLOCK_SET_INTERRUPTED (blockid);
}

//
// vacuum_data_page
//
bool
vacuum_data_page::is_empty () const
{
  return index_unvacuumed == index_free;
}

bool
vacuum_data_page::is_index_valid (INT16 index) const
{
  return index >= index_unvacuumed && index < index_free;
}

INT16
vacuum_data_page::get_index_of_blockid (VACUUM_LOG_BLOCKID blockid) const
{
  if (is_empty ())
    {
      return INDEX_NOT_FOUND;
    }

  VACUUM_LOG_BLOCKID first_blockid = data[index_unvacuumed].get_blockid ();
  if (first_blockid > blockid)
    {
      return INDEX_NOT_FOUND;
    }
  VACUUM_LOG_BLOCKID last_blockid = data[index_free - 1].get_blockid ();
  if (last_blockid < blockid)
    {
      return INDEX_NOT_FOUND;
    }
  INT16 index_of_blockid = (INT16) (blockid - first_blockid) + index_unvacuumed;
  assert (data[index_of_blockid].get_blockid () == blockid);
  return index_of_blockid;
}

VACUUM_LOG_BLOCKID
vacuum_data_page::get_first_blockid () const
{
  assert (!is_empty ());
  return data[index_unvacuumed].get_blockid ();
}

//
// vacuum_job_cursor
//
vacuum_job_cursor::vacuum_job_cursor ()
  : m_blockid (VACUUM_NULL_LOG_BLOCKID)
  , m_retries ()
  , m_page (NULL)
  , m_index (vacuum_data_page::INDEX_NOT_FOUND)
{
}

vacuum_job_cursor::~vacuum_job_cursor ()
{
  // check it was unloaded
  assert (m_page == NULL);
}

bool
vacuum_job_cursor::is_valid () const
{
  return is_loaded ();   // if loaded, must be valid
}

bool
vacuum_job_cursor::is_loaded () const
{
  assert (m_page == NULL || m_page->is_index_valid (m_index));
  return m_page != NULL;
}

VACUUM_LOG_BLOCKID
vacuum_job_cursor::get_blockid () const
{
  return m_blockid;
}

const VPID &
vacuum_job_cursor::get_page_vpid () const
{
  return m_page != NULL ? *pgbuf_get_vpid_ptr ((PAGE_PTR) m_page) : vpid_Null_vpid;
}

vacuum_data_page *
vacuum_job_cursor::get_page () const
{
  assert (m_page != NULL);
  return m_page;
}

INT16
vacuum_job_cursor::get_index () const
{
  return m_index;
}

const vacuum_data_entry &
vacuum_job_cursor::get_current_entry () const
{
  assert (is_valid ());

  return m_page->data[m_index];
}

bool
vacuum_job_cursor::is_current_entry_due () const
{
  assert (is_valid ());
  return m_retries.empty () || m_retries.is_due (get_blockid (), vacuum_retry_schedule::clock::now ());
}

void
vacuum_job_cursor::start_job_on_current_entry ()
{
  assert (is_valid ());
  cubthread::entry * thread_p = &cubthread::get_entry ();
  vacuum_data_entry &entry = m_page->data[m_index];
  entry.set_job_in_progress ();
  m_retries.on_started (entry.get_blockid ());
  if (!entry.was_interrupted ())
    {
      /* Log that a new job is starting. After recovery, the system will then know this job was partially executed.
       * Logging the start of a job already interrupted is not necessary. We do it here rather than when vacuum job
       * is really started to avoid locking vacuum data again (logging vacuum data cannot be done without locking).
       */
      LOG_DATA_ADDR addr { NULL, (PAGE_PTR) m_page, (PGLENGTH) m_index };
      log_append_redo_data (thread_p, RVVAC_START_JOB, &addr, 0, NULL);
    }
  vacuum_set_dirty_data_page_dont_free (thread_p, m_page);
}

static_assert (sizeof (VACUUM_LOG_BLOCKID) == sizeof (vacuum_retry_schedule::blockid_type), "blockid type");
static_assert (VACUUM_NULL_LOG_BLOCKID == vacuum_retry_schedule::NULL_BLOCKID, "null blockid");

#define VACUUM_RETRY_INTERRUPTED_MSG \
  "Processing log block %lld is interrupted (interrupted runs in a row: %d). It runs again in %lld ms at the " \
  "earliest, and the log from page %lld is kept until the block is vacuumed.%s"

// Logs at the error level the first interrupted run of a block, each run after which its wait grows, and then about
// one run an hour (vacuum_retry_schedule::interruption::log_as_error): for a failure that lasts, ten lines in about the
// first 9 minutes and then one an hour, instead of one a second.
static void
vacuum_retry_note_interrupted (vacuum_retry_schedule *retries, VACUUM_LOG_BLOCKID blockid)
{
  const vacuum_retry_schedule::interruption run = retries->on_interrupted (blockid,
                                                                           vacuum_retry_schedule::clock::now ());
  const char *later_runs = run.wait == vacuum_retry_schedule::MAX_WAIT
                           ? " Later interrupted runs of the block are logged again about once an hour." : "";

  if (run.log_as_error)
    {
      vacuum_er_log_error (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS, VACUUM_RETRY_INTERRUPTED_MSG,
                           (long long int) blockid, run.runs, (long long int) run.wait.count (),
                           (long long int) VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (blockid), later_runs);
    }
  else
    {
      vacuum_er_log (VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS, VACUUM_RETRY_INTERRUPTED_MSG,
                     (long long int) blockid, run.runs, (long long int) run.wait.count (),
                     (long long int) VACUUM_FIRST_LOG_PAGEID_IN_BLOCK (blockid), "");
    }
}

#undef VACUUM_RETRY_INTERRUPTED_MSG

static void
vacuum_retry_note_vacuumed (vacuum_retry_schedule *retries, VACUUM_LOG_BLOCKID blockid)
{
  const int interrupted_runs = retries->on_vacuumed (blockid);
  if (interrupted_runs > 0)
    {
      // Logged wherever the interrupted runs were, so that their last line is not left without an end.
      vacuum_er_log (VACUUM_ER_LOG_ERROR | VACUUM_ER_LOG_VACUUM_DATA | VACUUM_ER_LOG_JOBS,
                     "Processing log block %lld is complete (interrupted runs before: %d).", (long long int) blockid,
                     interrupted_runs);
    }
}

int
vacuum_job_cursor::force_data_update (bool retry_interrupted)
{
  int mark_finished;

  unload ();   // can't be loaded while updating
  mark_finished = vacuum_Data.update (&m_retries);
  if (!vacuum_Data.is_empty ())
    {
      m_retries.forget_before (vacuum_Data.get_first_blockid ());
    }
  if (retry_interrupted)
    {
      // Go back to the earliest interrupted job whose wait is over, only at the start of a master iteration.
      // Mid-iteration updates must keep forward progress.
      const VACUUM_LOG_BLOCKID due_blockid = m_retries.first_due (vacuum_retry_schedule::clock::now ());
      if (due_blockid != VACUUM_NULL_LOG_BLOCKID && due_blockid < m_blockid)
        {
          m_blockid = due_blockid;
        }
    }
  readjust_to_vacuum_data_changes ();
  load ();
  
  return mark_finished;
}

void
vacuum_job_cursor::change_blockid (VACUUM_LOG_BLOCKID blockid)
{
  // can only increment
  assert (m_blockid <= blockid);

  m_blockid = blockid;

  // make sure m_page/m_index point to right blockid
  if (m_blockid > vacuum_Data.get_last_blockid ())
    {
      // cursor consumed all data
      assert (m_blockid == vacuum_Data.get_last_blockid () + 1);
      unload ();
    }
  else
    {
      assert (m_blockid >= vacuum_Data.get_first_blockid ());
      reload ();
    }
}

void
vacuum_job_cursor::increment_blockid ()
{
  change_blockid (m_blockid + 1);
  vacuum_er_log (VACUUM_ER_LOG_JOBS, "incremented " vacuum_job_cursor_print_format,
                 vacuum_job_cursor_print_args (*this));
}

void
vacuum_job_cursor::set_on_vacuum_data_start ()
{
  m_blockid = vacuum_Data.get_first_blockid ();
}

void
vacuum_job_cursor::readjust_to_vacuum_data_changes ()
{
  if (vacuum_Data.is_empty ())
    {
      // it doesn't matter
      return;
    }

  VACUUM_LOG_BLOCKID first_blockid = vacuum_Data.get_first_blockid ();
  if (m_blockid < first_blockid)
    {
      // cursor was left behind
      vacuum_er_log (VACUUM_ER_LOG_JOBS, "readjust cursor blockid from %lld to %lld",
                     (long long int) m_blockid, (long long int) first_blockid);
      m_blockid = first_blockid;
    }
}

void
vacuum_job_cursor::unload ()
{
  vacuum_er_log (VACUUM_ER_LOG_JOBS, "unload " vacuum_job_cursor_print_format, vacuum_job_cursor_print_args (*this));
  if (m_page != NULL)
    {
      vacuum_unfix_data_page (&cubthread::get_entry (), m_page);
    }
  m_index = vacuum_data_page::INDEX_NOT_FOUND;
}

void
vacuum_job_cursor::load ()
{
  assert (!is_loaded ());   // would not be optimal if already loaded

  search ();
  vacuum_er_log (VACUUM_ER_LOG_JOBS, "load " vacuum_job_cursor_print_format, vacuum_job_cursor_print_args (*this));
}

void
vacuum_job_cursor::reload ()
{
  if (m_page != NULL)
    {
      // check currently pointed page
      m_index = m_page->get_index_of_blockid (m_blockid);
      if (m_index == vacuum_data_page::INDEX_NOT_FOUND)
        {
          // not in page
          unload ();
        }
      else
        {
          // found in page, reload finished
          return;
        }
    }
  // must search for blockid
  search ();
}

void
vacuum_job_cursor::search ()
{
  assert (m_page == NULL);

  vacuum_data_page *data_page = vacuum_Data.first_page;
  assert (data_page != NULL);

  while (true)
    {
      m_index = data_page->get_index_of_blockid (m_blockid);
      if (m_index != vacuum_data_page::INDEX_NOT_FOUND)
        {
          m_page = data_page;
          return;
        }

      // advance to next page
      VPID next_vpid = data_page->next_page;
      vacuum_unfix_data_page (&cubthread::get_entry (), data_page);
      if (VPID_ISNULL (&next_vpid))
        {
          // no next page
          return;
        }
      data_page = vacuum_fix_data_page (&cubthread::get_entry (), &next_vpid);
    }
}

//
// vacuum_shutdown_sequence
//
vacuum_shutdown_sequence::vacuum_shutdown_sequence ()
  : m_state (NO_SHUTDOWN)
#if defined (SERVER_MODE)
  , m_state_mutex ()
  , m_condvar ()
#endif // SERVER_MODE
{
}

void
vacuum_shutdown_sequence::request_shutdown ()
{
#if defined (SERVER_MODE)
  if (m_state == SHUTDOWN_REGISTERED)
    {
      return;
    }
  std::unique_lock<std::mutex> ulock { m_state_mutex };
  assert (m_state == NO_SHUTDOWN);
  m_state = SHUTDOWN_REQUESTED;
  // must wait until shutdown is registered
  m_condvar.wait (ulock, [this] ()
    {
      return m_state == SHUTDOWN_REGISTERED || vacuum_Master_daemon == NULL;
    });
  if (m_state == SHUTDOWN_REQUESTED && vacuum_Master_daemon == NULL)
    {
      // no one to register, but myself
      m_state = SHUTDOWN_REGISTERED;
    }
  assert (m_state == SHUTDOWN_REGISTERED);
#else // SA_MODE
  m_state = SHUTDOWN_REGISTERED;
#endif // SA_MODE
}

bool
vacuum_shutdown_sequence::is_shutdown_requested ()
{
  return m_state != NO_SHUTDOWN;
}

bool
vacuum_shutdown_sequence::check_shutdown_request ()
{
  if (m_state == NO_SHUTDOWN)
    {
      return false;
    }
  else if (m_state == SHUTDOWN_REGISTERED)
    {
      return true;
    }
  else
    {
#if defined (SA_MODE)
      assert (false);
      return true;
#else // SERVER_MODE
      // register
      std::unique_lock<std::mutex> ulock { m_state_mutex };
      assert (m_state == SHUTDOWN_REQUESTED);
      m_state = SHUTDOWN_REGISTERED;
      ulock.unlock ();
      m_condvar.notify_one ();
      return true;
#endif
    }
}
// *INDENT-ON*

// *INDENT-OFF*
#if defined (CUBRID_UNIT_TEST_ENABLED)
static std::atomic<void (*) (VACUUM_LOG_BLOCKID)> vacuum_Oos_retry_filter_before_rerun_hook { NULL };
#endif /* CUBRID_UNIT_TEST_ENABLED */

static const VACUUM_OOS_DEFERRED_HEAPS *
vacuum_oos_retry_filter_prepare_block (VACUUM_LOG_BLOCKID blockid, bool was_interrupted, bool sa_mode_partial_block,
				       VACUUM_OOS_DEFERRED_HEAPS * retry_heaps)
{
  if (!was_interrupted || sa_mode_partial_block || retry_heaps == NULL)
    {
      return NULL;
    }
  if (!vacuum_Oos_retry_filter.get_heaps (blockid, *retry_heaps))
    {
      return NULL;
    }
#if defined (CUBRID_UNIT_TEST_ENABLED)
  if (void (*hook) (VACUUM_LOG_BLOCKID) =
      vacuum_Oos_retry_filter_before_rerun_hook.load (std::memory_order_acquire))
    {
      hook (blockid);
    }
#endif /* CUBRID_UNIT_TEST_ENABLED */
  vacuum_er_log (VACUUM_ER_LOG_WORKER | VACUUM_ER_LOG_JOBS,
		 "vacuum_process_log_block (): rerun block %lld for %zu deferred heap(s).",
		 (long long int) blockid, retry_heaps->size ());
  return retry_heaps;
}

static void
vacuum_oos_retry_filter_finish_block (VACUUM_LOG_BLOCKID blockid, bool sa_mode_partial_block, bool vacuum_complete,
				      bool was_interrupted, bool log_loop_complete, bool can_narrow, int error_code,
				      VACUUM_OOS_DEFERRED_HEAPS * run_deferred_heaps)
{
  if (sa_mode_partial_block)
    {
      return;
    }
  if (vacuum_complete)
    {
      if (was_interrupted)
	{
	  vacuum_Oos_retry_filter.on_vacuumed (blockid);
	}
      return;
    }
  if (log_loop_complete && can_narrow && vacuum_is_oos_deferral (error_code)
      && run_deferred_heaps != NULL && !run_deferred_heaps->empty ())
    {
      vacuum_Oos_retry_filter.on_deferred (blockid, std::move (*run_deferred_heaps));
    }
}

static void
vacuum_oos_note_deferred_heap (VACUUM_OOS_DEFERRED_HEAPS * deferred_heaps, const VFID * vfid, bool * can_narrow)
{
  if (deferred_heaps == NULL || vfid == NULL || !vacuum_oos_retry_filter::add_heap (*deferred_heaps, *vfid))
    {
      if (can_narrow != NULL)
	{
	  *can_narrow = false;
	}
    }
}

static bool
vacuum_process_log_record_should_skip (const VACUUM_OOS_DEFERRED_HEAPS * retry_heaps, const LOG_DATA * log_record_data,
				       const LOG_VACUUM_INFO * vacuum_info, bool * is_skipped)
{
  if (retry_heaps == NULL)
    {
      return false;
    }
  const bool keep = (LOG_IS_MVCC_HEAP_OPERATION (log_record_data->rcvindex)
		     || log_record_data->rcvindex == RVOOS_NOTIFY_VACUUM)
		    && !VFID_ISNULL (&vacuum_info->vfid)
		    && vacuum_oos_retry_filter::contains (*retry_heaps, vacuum_info->vfid);
  if (keep)
    {
      return false;
    }
  if (is_skipped != NULL)
    {
      *is_skipped = true;
    }
  return true;
}
// *INDENT-ON*

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* *INDENT-OFF* */
std::size_t
bridge_vacuum_oos_retry_filter_tracked_count (void)
{
  return vacuum_Oos_retry_filter.tracked_block_count ();
}

void
bridge_vacuum_oos_retry_filter_set_before_rerun_hook (void (*hook) (VACUUM_LOG_BLOCKID))
{
  vacuum_Oos_retry_filter_before_rerun_hook.store (hook, std::memory_order_release);
}
/* *INDENT-ON* */
#endif /* CUBRID_UNIT_TEST_ENABLED */
