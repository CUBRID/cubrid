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

//
// log_prior_inflight - the in-flight window over the prior list
//

/*
 * Who fills the three roles log_prior_inflight_ring.hpp lays out, and what serializes each:
 *   push          register (), append path, under prior_lsa_mutex - one writer, in LSA order
 *   pop_if_head   unlink (), drain, in that same order, so always the node at the ring head
 *   find          pin_lookup (), reader, wait-free
 *
 * What the ring leaves to this file is the node's lifetime. Nodes are cut from chunks: the thread that makes them
 * has one chunk open and is the only one to move its position, so that costs no atomic operation. The drain gives
 * nodes back by count. The last to leave a closed chunk, a thread that closed it or the drain, puts it into the
 * pool, where it waits until every reader that was pinned at that time has left (the ids of lockfree::tran, one id
 * per chunk and not per node): unlink before the id is drawn, pin before the ring is read.
 */

#include "log_prior_inflight.hpp"

#include "critical_section.h"
#include "critical_section_tracker.hpp"
#include "error_manager.h"
#include "lockfree_transaction_descriptor.hpp"
#include "lockfree_transaction_reclaimable.hpp"
#include "lockfree_transaction_system.hpp"
#include "lockfree_transaction_table.hpp"
#include "log_impl.h"
#include "log_manager.h"
#include "scope_exit.hpp"
#include "log_prior_inflight_ring.hpp"
#include "memory_segment.h"
#include "thread_entry.hpp"
#include "thread_lockfree_hash_map.hpp"
#include "thread_manager.hpp"

#include <chrono>
#include <mutex>
#include <new>
#include <sys/mman.h>
#if !defined (NDEBUG)
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <thread>
#include "memory_private_allocator.hpp"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace
{
  /* 64Ki slots = 1 MiB, far fewer than the prior list allows - logpb_get_memsize () is 64M-256M - so a
   * flush that falls behind fills the ring. Registration then stops and readers drain, as they did before
   * the window existed. */
  constexpr uint64_t LOG_INFLIGHT_CAPACITY = 1 << 16;

  /* How far back a reader walks before giving up and draining instead. Past this depth the walk costs more
   * than the drain it is avoiding, and a window this deep means the flush is behind - which is when the
   * wanted version is least likely to still be staged. */
  constexpr uint64_t LOG_INFLIGHT_SCAN_LIMIT = 1 << 12;

  log_prior_inflight_ring<LOG_INFLIGHT_CAPACITY, LOG_INFLIGHT_SCAN_LIMIT> log_Inflight_ring;

  /* Owned by the log page buffer pool so it is destroyed before lf_destroy_transaction_systems () takes
   * the system it refers to, as every lockfree_hashmap does. NULL while the pool is down; atomic because
   * readers load it outside LOG_CS, while only initialize () / finalize () store it under LOG_CS. */
  std::atomic<lockfree::tran::table *> log_Inflight_table {NULL};

  /* NULL when there is nothing to pin with: no window, or no transaction index - recovery and standalone
   * mode, which have no concurrent reader either. */
  lockfree::tran::descriptor *
  log_inflight_descriptor (THREAD_ENTRY *thread_p)
  {
    lockfree::tran::table *table = log_Inflight_table.load (std::memory_order_acquire);

    if (table == NULL || thread_p == NULL)
      {
	return NULL;
      }

    lockfree::tran::index tran_index = thread_p->get_lf_tran_index ();
    if (tran_index == lockfree::tran::INVALID_INDEX)
      {
	return NULL;
      }

    return &table->get_descriptor (tran_index);
  }
}

static void log_prior_pool_reclaim_all ();
static void log_prior_pool_unmap_free (bool is_all);

/* The first bytes of a chunk. What the owner writes for each node and what the drain writes lie on different lines. */
struct log_prior_chunk
{
  /* CHUNK_BIAS while a thread has the chunk open, minus the nodes given back. Closing takes the bias off and adds the
   * nodes cut, so it comes to 0 once, for the last one to leave. */
  std::atomic<int64_t> refs;
  char pad[64 - sizeof (std::atomic<int64_t>)];

  /* of the thread that has it open */
  char *pos;
  char *end;
  int64_t n_nodes;

  /* under the pool mutex, or of the thread that maps it */
  int size_class;		/* the chunk has LOG_PRIOR_CHUNK_SIZE << size_class bytes */
  log_prior_chunk *next;
  lockfree::tran::id retire_id;
};

namespace
{
  constexpr size_t LOG_PRIOR_CHUNK_SIZE = 64 * 1024;
  constexpr size_t LOG_PRIOR_CHUNK_HEAD = 128;
  constexpr int64_t CHUNK_BIAS = (int64_t) 1 << 40;
  /* Class 0 is what threads have open. A node that does not fit gets a chunk of its own, of a higher class: such nodes
   * come in rows too (the old image of long rows in the supplemental log), so these chunks are used again as well. */
  constexpr int LOG_PRIOR_CHUNK_CLASSES = 17;
  static_assert (LOG_PRIOR_CHUNK_CLASSES == log_prior_need::CLASSES, "one count per class");
  /* free chunks of class 0 that the trim leaves: 1 MiB, what a runtime heap keeps between requests */
  constexpr int LOG_PRIOR_KEPT_CHUNKS = 16;
  /* Free chunks of class 0, mapped at the start, that only a thread which waits for a chunk takes. It cuts one record and
   * closes the chunk, so the next drain brings it back: with one of them there is always progress. */
  constexpr int LOG_PRIOR_SPARE_CHUNKS = 8;
  /* Half of the class-0 spares are reserved strictly for critical appends (abort, commit, postpone, sysop end). */
  constexpr int LOG_PRIOR_CRITICAL_SPARES = 4;
  std::atomic<int> g_log_prior_critical_waiters { 0 };
  /* A thread that waits drains the prior list this many times, 1 ms apart, before it stops the server or fails. */
  constexpr int LOG_PRIOR_DRAINS_TO_STOP = 10000;
  constexpr int LOG_PRIOR_DRAINS_TO_FAIL = 100;
  /* so many chunks wait for readers before a put looks at the readers: the look reads a line of every thread */
  constexpr int LOG_PRIOR_LIMBO_CHUNKS = 16;
  /* most chunks one hold of the pool mutex moves */
  constexpr int LOG_PRIOR_MOVES_PER_HOLD = 64;

  constexpr size_t LOG_PRIOR_NODE_HEAD = DB_ALIGN (sizeof (LOG_PRIOR_NODE), MAX_ALIGNMENT);

  static_assert (sizeof (log_prior_chunk) <= LOG_PRIOR_CHUNK_HEAD, "the nodes start behind the head");

  /* Taken once per chunk, not per node. Nothing waits inside, nothing is mapped or unmapped, no reader is looked at. */
  struct log_prior_pool
  {
    std::mutex mutex;
    struct
    {
      log_prior_chunk *list;		/* last in, first out: the pages in the caches first */
      int count;
      int low;				/* least count since the last trim */
    } idle[LOG_PRIOR_CHUNK_CLASSES] = {};
    log_prior_chunk *limbo_head = NULL;	/* in the order of retire_id */
    log_prior_chunk *limbo_tail = NULL;
    int n_limbo = 0;
    bool is_scanning = false;		/* one thread looks at the readers, the others leave their chunks to it */
    std::atomic<size_t> mapped { 0 };	/* bytes of all chunks */
  };
  log_prior_pool log_Prior_pool;

  size_t
  log_prior_chunk_bytes (int size_class)
  {
    return LOG_PRIOR_CHUNK_SIZE << size_class;
  }

  /* free chunks of the class that stay for the threads that wait */
  int
  log_prior_spare_count (int size_class)
  {
    return (size_class == 0) ? LOG_PRIOR_SPARE_CHUNKS : 0;
  }

  /* Under the pool mutex. */
  void
  log_prior_pool_push_free (log_prior_chunk *chunk)
  {
    auto &idle = log_Prior_pool.idle[chunk->size_class];

    chunk->next = idle.list;
    idle.list = chunk;
    idle.count++;
  }

  /* Under the pool mutex. NULL when there are no more than n_spare. */
  log_prior_chunk *
  log_prior_pool_pop_free (int size_class, int n_spare)
  {
    auto &idle = log_Prior_pool.idle[size_class];

    if (idle.count <= n_spare)
      {
	return NULL;
      }

    log_prior_chunk *chunk = idle.list;

    idle.list = chunk->next;
    idle.count--;
    idle.low = MIN (idle.low, idle.count);
    return chunk;
  }

  /* Under the pool mutex. true: the caller goes on with log_prior_pool_reclaim (). */
  bool
  log_prior_pool_claim_scan (int least, lockfree::tran::id &limit)
  {
    if (log_Prior_pool.is_scanning || log_Prior_pool.n_limbo < least)
      {
	return false;
      }

    lockfree::tran::table *table = log_Inflight_table.load (std::memory_order_acquire);

    limit = (table != NULL) ? table->get_current_global_tranid () : 0;
    log_Prior_pool.is_scanning = true;
    return true;
  }

  /* Without the pool mutex, after log_prior_pool_claim_scan (): chunks no reader can hold a node of become free. A chunk
   * put after the claim stays: its reader may have started behind the scan. */
  void
  log_prior_pool_reclaim (lockfree::tran::id limit)
  {
    /* Pairs with start_tran (): the scan is a load after the unlinks, the one order the hardware may swap. */
    std::atomic_thread_fence (std::memory_order_seq_cst);

    lockfree::tran::table *table = log_Inflight_table.load (std::memory_order_acquire);
    const lockfree::tran::id min_id = (table != NULL) ? table->refresh_min_active_tranid ()
				      : lockfree::tran::INVALID_TRANID;

    for (bool is_done = false; !is_done;)
      {
	std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);

	for (int i = 0; i < LOG_PRIOR_MOVES_PER_HOLD && !is_done; i++)
	  {
	    log_prior_chunk *chunk = log_Prior_pool.limbo_head;

	    if (chunk == NULL || chunk->retire_id > limit || chunk->retire_id >= min_id)
	      {
		is_done = true;
		break;
	      }
	    log_Prior_pool.limbo_head = chunk->next;
	    log_Prior_pool.n_limbo--;
	    log_prior_pool_push_free (chunk);
	  }
	if (log_Prior_pool.limbo_head == NULL)
	  {
	    log_Prior_pool.limbo_tail = NULL;
	  }
	log_Prior_pool.is_scanning = !is_done;
      }
  }

  /* By the last one to leave the chunk. */
  void
  log_prior_pool_put (log_prior_chunk *chunk)
  {
    lockfree::tran::id limit;

    {
      std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);
      lockfree::tran::table *table = log_Inflight_table.load (std::memory_order_acquire);

      /* drawn after the last node was unlinked: a reader that starts later has this id at least, and finds none */
      chunk->retire_id = (table != NULL) ? table->get_new_global_tranid () : 0;
      chunk->next = NULL;
      if (log_Prior_pool.limbo_tail == NULL)
	{
	  log_Prior_pool.limbo_head = chunk;
	}
      else
	{
	  log_Prior_pool.limbo_tail->next = chunk;
	}
      log_Prior_pool.limbo_tail = chunk;
      log_Prior_pool.n_limbo++;

      if (!log_prior_pool_claim_scan (LOG_PRIOR_LIMBO_CHUNKS, limit))
	{
	  return;
	}
    }
    log_prior_pool_reclaim (limit);
  }

  /* NULL, without an error set, when the system has no memory. can_wait: for an eviction, when shared_memory_limit is full */
  log_prior_chunk *
  log_prior_chunk_map (int size_class, bool bypass_limit = false, bool can_wait = true)
  {
    const size_t size = log_prior_chunk_bytes (size_class);
#if defined (SERVER_MODE)
    if (bypass_limit)
      {
	shmem_charge_external_unlimited (size);
      }
    else if (!shmem_try_charge_external_limited (size, can_wait))
      {
	return NULL;
      }
#else
    (void) bypass_limit;
    (void) can_wait;
#endif
    void *base = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (base == MAP_FAILED)
      {
#if defined (SERVER_MODE)
	shmem_uncharge_external (size);
#endif
	return NULL;
      }

    log_prior_chunk *chunk = (log_prior_chunk *) base;

    chunk->size_class = size_class;
    log_Prior_pool.mapped.fetch_add (size, std::memory_order_relaxed);
    return chunk;
  }

  /* No chunk came: name shared_memory_limit when that is the reason. */
  void
  log_prior_set_no_chunk_error (const char *file, int line, int size_class)
  {
    const size_t size = log_prior_chunk_bytes (size_class);

#if defined (SERVER_MODE)
    if (shmem_is_hard_limit () && shmem_get_held_bytes () + (int64_t) size > (int64_t) shmem_get_limit_bytes ())
      {
	shmem_set_limit_error (file, line, size);
	return;
      }
#endif
    er_set (ER_ERROR_SEVERITY, file, line, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
  }

  /* A free chunk beyond n_spare, or a new one. NULL, without an error set, when the system has no memory. */
  log_prior_chunk *
  log_prior_chunk_get (int size_class, int n_spare, bool can_wait = true)
  {
    log_prior_chunk *chunk;

    {
      std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);
      chunk = log_prior_pool_pop_free (size_class, n_spare);
    }
    if (chunk == NULL)
      {
	chunk = log_prior_chunk_map (size_class, false, can_wait);
      }
#if !defined (NDEBUG)
    else if (size_class == 0)
      {
	/* a reader or a drain that is still here finds no record */
	memset ((char *) chunk + LOG_PRIOR_CHUNK_HEAD, 0xdb, LOG_PRIOR_CHUNK_SIZE - LOG_PRIOR_CHUNK_HEAD);
      }
#endif
    return chunk;
  }

#if !defined (NDEBUG)
  /* A thread that waits for what it holds itself waits for ever. Page latches are no such thing: a flush of a data page
   * needs LOG_CS with a latch held, too. */
  void
  log_prior_check_can_drain (THREAD_ENTRY *thread_p)
  {
    const lockfree::tran::descriptor *tdes = log_inflight_descriptor (thread_p);

    /* a chunk whose record this thread reads does not come back */
    assert (tdes == NULL || !tdes->is_tran_started ());
#if defined (SERVER_MODE)
    assert (!thread_p->get_csect_tracker ().is_reader (CSECT_LOG));
    assert (csect_check_own (thread_p, CSECT_LOG_ARCHIVE) != 1);
    /* in the middle of a drain */
    assert (!LOG_CS_OWN_WRITE_MODE (thread_p) || log_Gl.prior_info.prior_flush_list_header == NULL);
#if defined (__GLIBC__)
    assert (log_Gl.prior_info.prior_lsa_mutex.native_handle ()->__data.__owner != (int) syscall (SYS_gettid));
#endif
#endif
  }
#endif

  bool
  log_prior_is_critical_append (THREAD_ENTRY *thread_p, LOG_RECTYPE rec_type)
  {
    switch (rec_type)
      {
      case LOG_COMPENSATE:
      case LOG_ABORT:
      case LOG_COMMIT:
      case LOG_COMMIT_WITH_POSTPONE:
      case LOG_COMMIT_WITH_POSTPONE_OBSOLETE:
      case LOG_SYSOP_END:
      case LOG_SYSOP_START_POSTPONE:
      case LOG_RUN_POSTPONE:
      case LOG_2PC_COMMIT_DECISION:
      case LOG_2PC_ABORT_DECISION:
      case LOG_2PC_COMMIT_INFORM_PARTICPS:
      case LOG_2PC_ABORT_INFORM_PARTICPS:
	return true;
      default:
	break;
      }
#if defined (SERVER_MODE)
    if (thread_p != NULL && thread_p->tran_index >= 0 && thread_p->tran_index < log_Gl.trantable.num_total_indices)
      {
	LOG_TDES *tdes = log_Gl.trantable.all_tdes[thread_p->tran_index];
	if (tdes != NULL && tdes->state != TRAN_ACTIVE && tdes->state != TRAN_UNACTIVE_UNKNOWN)
	  {
	    return true;
	  }
      }
#else
    (void) thread_p;
#endif
    return false;
  }

  int
  log_prior_noncritical_spare_floor ()
  {
    return (g_log_prior_critical_waiters.load (std::memory_order_relaxed) > 0)
	   ? LOG_PRIOR_SPARE_CHUNKS : LOG_PRIOR_CRITICAL_SPARES;
  }

  /* The system gave no chunk: drains the prior list, whose records hold the others, and looks again. noexcept: a caller
   * that catches std::bad_alloc must not go on with LOG_CS held and a record half copied. */
  log_prior_chunk *
  log_prior_chunk_drain_and_get (THREAD_ENTRY *thread_p, int size_class, int n_spare, bool can_wait = true) noexcept
  {
    /* entered once, a flush in the drain can still let the log writers in (LOG_CS_DEMOTE) */
    const bool is_owner = LOG_CS_OWN_WRITE_MODE (thread_p);

    if (!is_owner)
      {
	LOG_CS_ENTER (thread_p);
      }
    logpb_prior_lsa_append_all_list (thread_p);
    if (!is_owner)
      {
	LOG_CS_EXIT (thread_p);
      }
    log_prior_pool_reclaim_all ();

    log_prior_chunk *chunk = log_prior_chunk_get (size_class, n_spare, can_wait);

    if (chunk == NULL)
      {
	/* the free chunks of the other classes are room for this one */
	log_prior_pool_unmap_free (true);
	chunk = log_prior_chunk_get (size_class, n_spare, can_wait);
      }
    return chunk;
  }

  /* is_spare: NULL, or where to say that the chunk is for one record. NULL, without an error set, when n_drains bring no
   * chunk back. */
  log_prior_chunk *
  log_prior_chunk_wait (THREAD_ENTRY *thread_p, int size_class, int n_drains, bool *is_spare, bool is_critical)
  {
#if !defined (NDEBUG)
    log_prior_check_can_drain (thread_p);
#endif
    const bool count_waiter = (is_critical && is_spare != NULL);
    if (count_waiter)
      {
	g_log_prior_critical_waiters.fetch_add (1, std::memory_order_relaxed);
      }
    auto waiter_guard = make_scope_exit ([count_waiter] ()
    {
      if (count_waiter)
	{
	  g_log_prior_critical_waiters.fetch_sub (1, std::memory_order_relaxed);
	}
    });

    for (int i = 0; i < n_drains; i++)
      {
	const int drain_spare = (is_critical && size_class == 0 && is_spare != NULL)
				? 0
				: ((size_class == 0 && !is_critical)
				   ? log_prior_noncritical_spare_floor ()
				   : log_prior_spare_count (size_class));
	log_prior_chunk *chunk = log_prior_chunk_drain_and_get (thread_p, size_class, drain_spare);

	if (chunk == NULL && size_class == 0 && is_spare != NULL)
	  {
	    const int spare_floor = is_critical ? 0 : log_prior_noncritical_spare_floor ();
	    chunk = log_prior_chunk_get (size_class, spare_floor);
	    *is_spare = (chunk != NULL);
	  }
	if (chunk != NULL)
	  {
	    return chunk;
	  }
	std::this_thread::sleep_for (std::chrono::milliseconds (1));
      }
    return NULL;
  }

  /* A free chunk, a new one, or one that comes back after a short wait. NULL, without an error set, when there is none.
   * bypass_limit: shared_memory_limit does not refuse it, only the system can. */
  log_prior_chunk *
  log_prior_chunk_get_or_wait (THREAD_ENTRY *thread_p, int size_class, bool bypass_limit = false)
  {
    log_prior_chunk *chunk = log_prior_chunk_get (size_class, log_prior_spare_count (size_class), !bypass_limit);

    if (chunk == NULL && bypass_limit)
      {
	chunk = log_prior_chunk_map (size_class, true);
      }
    return (chunk != NULL) ? chunk : log_prior_chunk_wait (thread_p, size_class, LOG_PRIOR_DRAINS_TO_FAIL, NULL, false);
  }

  /* What log_prior_reserve () or log_prior_reserve_record () set aside for this thread, or NULL. The smallest one that fits:
   * the others were set aside for larger records. A record of the common size takes no large one. */
  log_prior_chunk *
  log_prior_chunk_take_reserved (THREAD_ENTRY *thread_p, int size_class)
  {
    log_prior_chunk **best = NULL;

    for (log_prior_chunk **link = &thread_p->log_chunk_reserve; *link != NULL; link = & (*link)->next)
      {
	if ((*link)->size_class == size_class)
	  {
	    best = link;
	    break;
	  }
	if (size_class > 0 && (*link)->size_class > size_class
	    && (best == NULL || (*link)->size_class < (*best)->size_class))
	  {
	    best = link;
	  }
      }
    if (best == NULL)
      {
	return NULL;
      }

    log_prior_chunk *chunk = *best;

    *best = chunk->next;
    return chunk;
  }

  log_prior_chunk *
  log_prior_chunk_open (THREAD_ENTRY *thread_p, int size_class, log_prior_no_memory no_memory, bool is_critical,
			bool &is_spare)
  {
    /* a large chunk was set aside for this very record */
    log_prior_chunk *chunk = (size_class > 0) ? log_prior_chunk_take_reserved (thread_p, size_class) : NULL;

    if (chunk == NULL)
      {
	/* one that is never refused does not wait for an eviction first: it can hold a page latch, or be a rollback */
	chunk = log_prior_chunk_get (size_class, log_prior_spare_count (size_class), no_memory != LOG_PRIOR_WAIT_OR_STOP);
      }
    if (chunk == NULL)
      {
	if (size_class == 0)
	  {
	    chunk = log_prior_chunk_take_reserved (thread_p, size_class);
	  }
	if (chunk == NULL && no_memory == LOG_PRIOR_WAIT_OR_FAIL)
	  {
	    chunk = log_prior_chunk_wait (thread_p, size_class, LOG_PRIOR_DRAINS_TO_FAIL, NULL, is_critical);
	  }
	else if (chunk == NULL && no_memory == LOG_PRIOR_WAIT_OR_STOP)
	  {
#if !defined (NDEBUG)
	    log_prior_check_can_drain (thread_p);
#endif
	    /* Drain once without sleeping; if shared_memory_limit is still full, bypass it immediately via
	     * shmem_charge_external_unlimited () instead of sleeping up to 10s while holding a page latch. */
	    const int drain_spare = (size_class == 0 && !is_critical)
				    ? log_prior_noncritical_spare_floor ()
				    : log_prior_spare_count (size_class);
	    chunk = log_prior_chunk_drain_and_get (thread_p, size_class, drain_spare, false);
	    /* it can be one of the spares, which go back after one record */
	    is_spare = (chunk != NULL && drain_spare < log_prior_spare_count (size_class));
	    if (chunk == NULL)
	      {
		chunk = log_prior_chunk_map (size_class, true);
	      }
	    if (chunk == NULL)
	      {
		/* Only when the OS itself refuses mmap() do we wait for in-flight chunks to drain. */
		chunk = log_prior_chunk_wait (thread_p, size_class, LOG_PRIOR_DRAINS_TO_STOP, &is_spare, is_critical);
	      }
	    if (chunk == NULL)
	      {
		/* a page has a change without its record, or is about to: nothing of it may reach the disk */
		logpb_fatal_error_exit_immediately_wo_flush (thread_p, ARG_FILE_LINE,
		    "no memory for a log record of %zu bytes", log_prior_chunk_bytes (size_class));
	      }
	  }
	if (chunk == NULL)
	  {
	    log_prior_set_no_chunk_error (ARG_FILE_LINE, size_class);
	    return NULL;
	  }
      }

    chunk->refs.store (CHUNK_BIAS, std::memory_order_relaxed);
    chunk->pos = (char *) chunk + LOG_PRIOR_CHUNK_HEAD;
    chunk->end = (char *) chunk + log_prior_chunk_bytes (chunk->size_class);
    chunk->n_nodes = 0;
    return chunk;
  }

  /* release: what was read from the nodes is over; acquire: the last one takes the chunk after all others */
  void
  log_prior_chunk_leave (log_prior_chunk *chunk, int64_t count)
  {
    if (chunk->refs.fetch_sub (count, std::memory_order_acq_rel) == count)
      {
	log_prior_pool_put (chunk);
      }
  }

  /* The table wants an owner of retired nodes. Nothing is retired into it: only the ids are used here. */
  class log_prior_inflight_no_owner : public lockfree::tran::reclaimable_owner
  {
    public:
      void reclaim_run (lockfree::tran::reclaimable_node *, lockfree::tran::reclaimable_node *, size_t) final override
      {
	assert (false);
      }
  };

  log_prior_inflight_no_owner log_Inflight_no_owner;
}

void
log_prior_chunk_close (log_prior_chunk *&chunk)
{
  if (chunk != NULL)
    {
      log_prior_chunk_leave (chunk, CHUNK_BIAS - chunk->n_nodes);
      chunk = NULL;
    }
}

void
log_prior_node_batch::send ()
{
  if (m_count > 0)
    {
      log_prior_chunk_leave (m_chunk, m_count);
      m_count = 0;
    }
}

/* a node with its data header, undo and redo */
static size_t
log_prior_node_size (int data_header_length, int ulength, int rlength)
{
  return LOG_PRIOR_NODE_HEAD + DB_ALIGN ((size_t) data_header_length, MAX_ALIGNMENT)
	 + DB_ALIGN ((size_t) ulength, MAX_ALIGNMENT) + DB_ALIGN ((size_t) rlength, MAX_ALIGNMENT);
}

/* the smallest chunk that holds a node of this size */
static int
log_prior_size_class (size_t size)
{
  int size_class = 0;

  while (log_prior_chunk_bytes (size_class) - LOG_PRIOR_CHUNK_HEAD < size)
    {
      size_class++;
    }
  assert (size_class < LOG_PRIOR_CHUNK_CLASSES);
  return size_class;
}

void
log_prior_need::add (int data_header_length, int ulength, int rlength)
{
  const size_t size = log_prior_node_size (data_header_length, ulength, rlength);
  const int size_class = log_prior_size_class (size);

  if (size_class > 0)
    {
      m_chunks[size_class]++;
      return;
    }
  if (m_room < size)
    {
      m_chunks[0]++;
      m_room = LOG_PRIOR_CHUNK_SIZE - LOG_PRIOR_CHUNK_HEAD;
    }
  m_room -= size;
}

bool
log_prior_reserve (THREAD_ENTRY *thread_p, const log_prior_need &need)
{
  int missing[LOG_PRIOR_CHUNK_CLASSES];

  std::copy (std::begin (need.m_chunks), std::end (need.m_chunks), missing);
  for (const log_prior_chunk *chunk = thread_p->log_chunk_reserve; chunk != NULL; chunk = chunk->next)
    {
      missing[chunk->size_class]--;
    }
  for (int size_class = 0; size_class < LOG_PRIOR_CHUNK_CLASSES; size_class++)
    {
      for (; missing[size_class] > 0; missing[size_class]--)
	{
	  log_prior_chunk *chunk = log_prior_chunk_get_or_wait (thread_p, size_class);

	  if (chunk == NULL)
	    {
	      /* one stays: the transaction rolls back now and writes its abort record last */
	      log_prior_release_reserve (thread_p, true);
	      log_prior_set_no_chunk_error (ARG_FILE_LINE, size_class);
	      return false;
	    }
	  chunk->next = thread_p->log_chunk_reserve;
	  thread_p->log_chunk_reserve = chunk;
	}
    }
  return true;
}

/*
 * log_prior_reserve_record - set memory aside for a record too large for the common chunk, while its caller can still fail
 *
 * return: error code
 *
 *   length(in): of the undo; the redo of such a record is a part of a page
 *   bypass_limit(in): shared_memory_limit does not refuse it
 *
 * NOTE: Called before the page is changed. A record of the common size needs no such call: the server keeps chunks for it.
 */
int
log_prior_reserve_record (THREAD_ENTRY *thread_p, int length, bool bypass_limit)
{
  const int size_class = log_prior_size_class (log_prior_node_size (sizeof (LOG_REC_SYSOP_END), length,
			 IO_MAX_PAGE_SIZE));

  if (size_class == 0)
    {
      return NO_ERROR;
    }
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  log_prior_chunk *chunk = log_prior_chunk_take_reserved (thread_p, size_class);

  if (chunk == NULL)
    {
      chunk = log_prior_chunk_get_or_wait (thread_p, size_class, bypass_limit);
    }
  if (chunk == NULL)
    {
      log_prior_set_no_chunk_error (ARG_FILE_LINE, size_class);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  chunk->next = thread_p->log_chunk_reserve;
  thread_p->log_chunk_reserve = chunk;
  return NO_ERROR;
}

void
log_prior_release_reserve (THREAD_ENTRY *thread_p, bool keep_one)
{
  log_prior_chunk *kept = NULL;

  if (keep_one)
    {
      log_prior_chunk **link = &thread_p->log_chunk_reserve;

      while (*link != NULL && (*link)->size_class != 0)
	{
	  link = & (*link)->next;
	}
      kept = *link;
      if (kept != NULL)
	{
	  *link = kept->next;
	  kept->next = NULL;
	}
    }
  log_prior_chunk_list_free (thread_p->log_chunk_reserve);
  thread_p->log_chunk_reserve = kept;
}

char *
log_prior_chunk_list_alloc (log_prior_chunk *&list, size_t size, bool bypass_limit)
{
  size = DB_ALIGN (size, MAX_ALIGNMENT);

  if (list == NULL || (size_t) (list->end - list->pos) < size)
    {
      const int size_class = log_prior_size_class (size);
      log_prior_chunk *chunk = log_prior_chunk_get_or_wait (thread_get_thread_entry_info (), size_class, bypass_limit);

      if (chunk == NULL)
	{
	  log_prior_set_no_chunk_error (ARG_FILE_LINE, size_class);
	  return NULL;
	}
      chunk->pos = (char *) chunk + LOG_PRIOR_CHUNK_HEAD;
      chunk->end = (char *) chunk + log_prior_chunk_bytes (size_class);
      chunk->next = list;
      list = chunk;
    }

  char *ptr = list->pos;
  list->pos += size;
  return ptr;
}

void
log_prior_chunk_list_free (log_prior_chunk *&list)
{
  /* no reader of the window knows these chunks */
  while (list != NULL)
    {
      std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);

      for (int i = 0; i < LOG_PRIOR_MOVES_PER_HOLD && list != NULL; i++)
	{
	  log_prior_chunk *chunk = list;

	  list = chunk->next;
	  log_prior_pool_push_free (chunk);
	}
    }
}

LOG_PRIOR_NODE *
log_prior_node_alloc (THREAD_ENTRY *thread_p, LOG_RECTYPE rec_type, int data_header_length, int ulength, int rlength,
		      log_prior_no_memory no_memory)
{
  const size_t header_at = LOG_PRIOR_NODE_HEAD;
  const size_t undo_at = header_at + DB_ALIGN ((size_t) data_header_length, MAX_ALIGNMENT);
  const size_t redo_at = undo_at + DB_ALIGN ((size_t) ulength, MAX_ALIGNMENT);
  const size_t size = log_prior_node_size (data_header_length, ulength, rlength);
  const int size_class = log_prior_size_class (size);
  size_t charge = size;
  log_prior_chunk *own = NULL;

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  /* nobody but its own thread touches the open chunk */
  assert (thread_p == thread_get_thread_entry_info ());

  log_prior_chunk **open = (size_class == 0) ? &thread_p->log_chunk : &own;
  if (*open == NULL || (size_t) ((*open)->end - (*open)->pos) < size)
    {
      if (*open != NULL)
	{
	  charge += (*open)->end - (*open)->pos;
	  log_prior_chunk_close (*open);
	}
      /* the rest of the old chunk and the head of the new one go to the account of this node, so that the nodes of the
       * prior list add up to the bytes of its chunks */
      charge += LOG_PRIOR_CHUNK_HEAD;

      bool is_spare = false;
      const bool is_critical = log_prior_is_critical_append (thread_p, rec_type);
      log_prior_chunk *const fresh = log_prior_chunk_open (thread_p, size_class, no_memory, is_critical, is_spare);

      if (fresh == NULL)
	{
	  return NULL;
	}
      if (is_spare || g_log_prior_critical_waiters.load (std::memory_order_relaxed) > 0)
	{
	  open = &own;
	}
      *open = fresh;
    }

  log_prior_chunk *chunk = *open;
  char *const base = chunk->pos;

  chunk->pos += size;
  chunk->n_nodes++;

  LOG_PRIOR_NODE *node = (LOG_PRIOR_NODE *) base;
  node->log_header.type = rec_type;
  node->tde_encrypted = false;
  node->data_header_length = data_header_length;
  node->data_header = (data_header_length > 0) ? base + header_at : NULL;
  node->ulength = ulength;
  node->udata = (ulength > 0) ? base + undo_at : NULL;
  node->rlength = rlength;
  node->rdata = (rlength > 0) ? base + redo_at : NULL;
  node->is_inflight = false;
  node->chunk = chunk;
  node->charge = charge;
  node->next = NULL;
  /* its padding goes to the log, and an earlier record of an encrypted table may have been here */
  memset (base + header_at, 0, data_header_length);

  log_prior_chunk_close (own);
  if (size_class == 0 && g_log_prior_critical_waiters.load (std::memory_order_relaxed) > 0)
    {
      log_prior_chunk_close (thread_p->log_chunk);
    }
  return node;
}

/* Every chunk that no reader can hold a node of becomes free, unless another thread is at it. */
static void
log_prior_pool_reclaim_all ()
{
  lockfree::tran::id limit;
  bool is_claimed;

  {
    std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);
    is_claimed = log_prior_pool_claim_scan (1, limit);
  }
  if (is_claimed)
    {
      log_prior_pool_reclaim (limit);
    }
}

/* is_all: not only those that no thread needed since the last call; the spare ones stay */
static void
log_prior_pool_unmap_free (bool is_all)
{
  for (int size_class = 0; size_class < LOG_PRIOR_CHUNK_CLASSES; size_class++)
    {
      auto &idle = log_Prior_pool.idle[size_class];
      const int n_spare = log_prior_spare_count (size_class);
      const int kept = (size_class == 0) ? LOG_PRIOR_KEPT_CHUNKS + n_spare : 0;
      int surplus;

      {
	std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);
	surplus = is_all ? idle.count - n_spare : idle.low - kept;
	idle.low = idle.count;
      }
      while (surplus > 0)
	{
	  log_prior_chunk *gone = NULL;

	  {
	    std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);
	    for (int i = 0; i < LOG_PRIOR_MOVES_PER_HOLD && surplus > 0; i++, surplus--)
	      {
		log_prior_chunk *chunk = log_prior_pool_pop_free (size_class, n_spare);

		if (chunk == NULL)
		  {
		    surplus = 0;
		    break;
		  }
		chunk->next = gone;
		gone = chunk;
	      }
	  }
	  while (gone != NULL)
	    {
	      log_prior_chunk *chunk = gone;
	      const size_t size = log_prior_chunk_bytes (size_class);

	      gone = chunk->next;
	      if (munmap (chunk, size) == 0)
		{
		  log_Prior_pool.mapped.fetch_sub (size, std::memory_order_relaxed);
#if defined (SERVER_MODE)
		  shmem_uncharge_external (size);
#endif
		}
	      else
		{
		  /* the process has as many mappings as it may have: the chunk stays, for a record or the next trim */
		  std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);
		  log_prior_pool_push_free (chunk);
		}
	    }
	}
    }
}

void
log_prior_pool_trim ()
{
  log_prior_pool_reclaim_all ();
  log_prior_pool_unmap_free (workmem_is_under_pressure ());
}

/* Non-blocking trim for shmem-evict Tier 2a: skips immediately if log_Prior_pool.mutex is busy. */
void
log_prior_pool_trim_trylock ()
{
  lockfree::tran::id limit;
  bool is_claimed = false;

  {
    std::unique_lock<std::mutex> guard (log_Prior_pool.mutex, std::try_to_lock);
    if (!guard.owns_lock ())
      {
	return;
      }
    is_claimed = log_prior_pool_claim_scan (1, limit);
  }
  if (is_claimed)
    {
      log_prior_pool_reclaim (limit);
    }

  for (int size_class = 0; size_class < LOG_PRIOR_CHUNK_CLASSES; size_class++)
    {
      const int n_spare = log_prior_spare_count (size_class);
      log_prior_chunk *gone = NULL;
      {
	std::unique_lock<std::mutex> guard (log_Prior_pool.mutex, std::try_to_lock);
	if (!guard.owns_lock ())
	  {
	    return;
	  }
	for (int i = 0; i < LOG_PRIOR_MOVES_PER_HOLD; i++)
	  {
	    log_prior_chunk *chunk = log_prior_pool_pop_free (size_class, n_spare);
	    if (chunk == NULL)
	      {
		break;
	      }
	    chunk->next = gone;
	    gone = chunk;
	  }
      }
      while (gone != NULL)
	{
	  log_prior_chunk *chunk = gone;
	  const size_t size = log_prior_chunk_bytes (size_class);

	  gone = chunk->next;
	  if (munmap (chunk, size) == 0)
	    {
	      log_Prior_pool.mapped.fetch_sub (size, std::memory_order_relaxed);
#if defined (SERVER_MODE)
	      shmem_uncharge_external (size);
#endif
	    }
	  else
	    {
	      std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);
	      log_prior_pool_push_free (chunk);
	    }
	}
    }
}

int
log_prior_pool_initialize ()
{
  std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);

  while (log_Prior_pool.idle[0].count < LOG_PRIOR_SPARE_CHUNKS)
    {
      log_prior_chunk *chunk = log_prior_chunk_map (0);

      if (chunk == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, log_prior_chunk_bytes (0));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      log_prior_pool_push_free (chunk);
    }
  return NO_ERROR;
}

size_t
log_prior_pool_get_bytes (size_t &free_bytes)
{
  std::lock_guard<std::mutex> guard (log_Prior_pool.mutex);

  free_bytes = 0;
  for (int size_class = 0; size_class < LOG_PRIOR_CHUNK_CLASSES; size_class++)
    {
      free_bytes += log_Prior_pool.idle[size_class].count * log_prior_chunk_bytes (size_class);
    }
  return log_Prior_pool.mapped.load (std::memory_order_relaxed) - free_bytes;
}

size_t
log_prior_pool_get_mapped_bytes_relaxed ()
{
  return log_Prior_pool.mapped.load (std::memory_order_relaxed);
}

void
log_prior_inflight_initialize ()
{
  /* The pool re-initializes in place on a page-size change, so start from a clean ring. */
  log_prior_inflight_finalize ();

  log_Inflight_ring.clear ();

  /* A window that cannot be built stays down. The catch is what makes that true in both builds: the
   * noexcept operator new memory_wrapper.hpp installs is under SERVER_MODE only, and this file is in the
   * SA target too, where new throws and nothing above logpb_initialize_pool () would catch it. */
  lockfree::tran::table *table = NULL;

  try
    {
      table = shmem_new_unlimited (SHMEM_ID_TRAN_TABLE, lockfree::tran::table, cubthread::get_thread_entry_lftransys (),
				   log_Inflight_no_owner);
    }
  catch (const std::bad_alloc &)
    {
      table = NULL;
    }

  log_Inflight_table.store (table, std::memory_order_release);
}

void
log_prior_inflight_finalize ()
{
  lockfree::tran::table *table = log_Inflight_table.load (std::memory_order_relaxed);

  if (table == NULL)
    {
      return;			/* never built, or already finalized */
    }

  /* Close the window before the table it hands descriptors out from goes away, so a reader arriving from
   * here on drains rather than reaching into freed memory. One already holding a pin is not covered, which
   * is why taking the pool down requires that there is none. A put or a scan in progress uses the table. */
  {
    std::unique_lock<std::mutex> ulock (log_Prior_pool.mutex);
    while (log_Prior_pool.is_scanning)
      {
	ulock.unlock ();
	std::this_thread::yield ();
	ulock.lock ();
      }
    log_Inflight_table.store (NULL, std::memory_order_release);

    /* the ids of the next table start over, and no reader is left */
    for (log_prior_chunk *chunk = log_Prior_pool.limbo_head; chunk != NULL; chunk = chunk->next)
      {
	chunk->retire_id = 0;
      }
  }

  /* The prior list owns the nodes that are still staged; whoever drains or discards it sees unregistered ones. */
  for (LOG_PRIOR_NODE *node = log_Inflight_ring.pop_head (); node != NULL; node = log_Inflight_ring.pop_head ())
    {
      node->is_inflight = false;
    }

  shmem_delete (SHMEM_ID_TRAN_TABLE, table);
}

void
log_prior_inflight_register (const LOG_LSA &start_lsa, LOG_PRIOR_NODE *node)
{
  if (!log_prior_inflight_is_registrable (node) || log_Inflight_table.load (std::memory_order_acquire) == NULL
      || log_Inflight_ring.is_full ())
    {
      return;
    }

  node->is_inflight = true;
  log_Inflight_ring.push (start_lsa, node);
}

void
log_prior_inflight_unlink (THREAD_ENTRY *thread_p, LOG_PRIOR_NODE *node)
{
  assert (node->is_inflight);

  /* The drain unlinks in registration order, so this node is the one at the head. A later reader does not reach it;
   * one already holding it is covered by its pin. */
  if (!log_Inflight_ring.pop_if_head (node))
    {
      /* The ring and the prior list have diverged. Unlinking somebody else's slot would push head past a
       * node a reader can still find and free it underneath - stop rather than corrupt memory quietly. */
      assert (false);
      logpb_fatal_error (thread_p, true, ARG_FILE_LINE, "log_prior_inflight_unlink");
      return;
    }
  node->is_inflight = false;
}

LOG_PRIOR_NODE *
log_prior_inflight_pin_lookup (THREAD_ENTRY *thread_p, const LOG_LSA &lsa, LOG_PRIOR_INFLIGHT_PIN &pin)
{
  lockfree::tran::descriptor *tdes = log_inflight_descriptor (thread_p);

  pin = NULL;

  if (tdes == NULL)
    {
      return NULL;		/* nothing to pin with; the caller drains instead */
    }

  /* Pin before reading any slot: a node retired from here on cannot be freed until this thread leaves,
   * because its chunk is put back with a later transaction id. start_tran () publishes that id
   * seq_cst, which keeps it ahead of the slot reads below. */
  tdes->start_tran ();

  LOG_PRIOR_NODE *node = log_Inflight_ring.find (lsa);
  if (node == NULL)
    {
      tdes->end_tran ();
      return NULL;
    }

  pin = tdes;			/* still pinned; the caller reads the node and then unpins with this */
  return node;
}

void
log_prior_inflight_unpin (LOG_PRIOR_INFLIGHT_PIN &pin)
{
  /* The pin is the descriptor that took it, so nothing is derived a second time - a second derivation can
   * come back NULL if the window went down in between. */
  assert (pin != NULL);
  if (pin == NULL)
    {
      return;
    }

  pin->end_tran ();
  pin = NULL;
}
