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

#ifndef _MEMOIZE_HPP_
#define _MEMOIZE_HPP_

#include "memory_alloc.h"
#include "thread_compat.hpp"
#include "memory_segment.h"
#include "xasl.h"
#include "xasl_predicate.hpp"
#include "tsc_timer.h"
#include "work_memory.h"
#include <unordered_map>
#include <new>
#include <vector>

namespace memoize
{
  constexpr double MEMOIZE_HIT_RATIO_THRESHOLD = 0.5;
  /* many a storage keeps a few entries only, so the blocks they are carved from start small */
  constexpr int ENTRY_BLOCK_MIN_SIZE = 4096;
  constexpr int ENTRY_BLOCK_MAX_SIZE = 32768;

  /* the containers of a storage use the heap the storage lives in, whichever thread's heap is current */
  template <typename T>
  class heap_allocator
  {
    public:
      typedef T value_type;

      explicit heap_allocator (HL_HEAPID heap_id)
	: m_heap_id (heap_id)
      {
      }
      template <typename U>
      heap_allocator (const heap_allocator<U> &other)
	: m_heap_id (other.m_heap_id)
      {
      }
      T *allocate (size_t n)
      {
	T *p = (T *) memseg_alloc (m_heap_id, n * sizeof (T));
	if (p == nullptr)
	  {
	    throw std::bad_alloc ();
	  }
	return p;
      }
      void deallocate (T *p, size_t)
      {
	(void) memseg_free (m_heap_id, p);
      }
      template <typename U>
      bool operator== (const heap_allocator<U> &other) const
      {
	return m_heap_id == other.m_heap_id;
      }
      template <typename U>
      bool operator!= (const heap_allocator<U> &other) const
      {
	return m_heap_id != other.m_heap_id;
      }

      HL_HEAPID m_heap_id;
  };
  template <typename T>
  using heap_vector = std::vector<T, heap_allocator<T>>;

  /* the hash table's: a node comes from the blocks of the storage's entries and goes with them, the bucket array from
   * the heap of the storage */
  template <typename T>
  class node_allocator
  {
    public:
      typedef T value_type;

      node_allocator (HL_HEAPID heap_id, HL_HEAPID entry_heap_id)
	: m_heap_id (heap_id)
	, m_entry_heap_id (entry_heap_id)
      {
      }
      template <typename U>
      node_allocator (const node_allocator<U> &other)
	: m_heap_id (other.m_heap_id)
	, m_entry_heap_id (other.m_entry_heap_id)
      {
      }
      T *allocate (size_t n)
      {
	T *p = (T *) (n == 1 ? db_ostk_alloc (m_entry_heap_id, sizeof (T)) : memseg_alloc (m_heap_id, n * sizeof (T)));
	if (p == nullptr)
	  {
	    throw std::bad_alloc ();
	  }
	return p;
      }
      void deallocate (T *p, size_t n)
      {
	if (n != 1)
	  {
	    (void) memseg_free (m_heap_id, p);
	  }
      }
      template <typename U>
      bool operator== (const node_allocator<U> &other) const
      {
	return m_heap_id == other.m_heap_id && m_entry_heap_id == other.m_entry_heap_id;
      }
      template <typename U>
      bool operator!= (const node_allocator<U> &other) const
      {
	return ! (*this == other);
      }

      HL_HEAPID m_heap_id;
      HL_HEAPID m_entry_heap_id;
  };

  enum class result_code
  {
    SUCCESS = 0,
    ENDED = 1,
    NOT_FOUND = 2,
    FULL = 3,
    ERROR = 4,
  };

  /* A key is an array of DB_VALUEs, and so are the values of an inner row, behind the link to the next row of the key. All
   * keys of a storage have the same count, and all rows, and they live in the same blocks and go together: counts, heap
   * and blocks are the storage's, since a storage can hold millions of rows. */
  struct row
  {
    row *next;

    DB_VALUE *values ()
    {
      return reinterpret_cast<DB_VALUE *> (this + 1);
    }
  };

  struct key_hash_function
  {
    int m_cnt;

    size_t operator() (const DB_VALUE *key) const;
  };
  struct key_equal_function
  {
    int m_cnt;

    bool operator() (const DB_VALUE *key1, const DB_VALUE *key2) const;
  };

  /* a node of the hash table: the link, the pointers to the key and to its first row, the hash */
  constexpr size_t hash_entry_sz = sizeof (std::pair<DB_VALUE *const, row *>) + sizeof (void *) * 2;

  class storage
  {
    public:
      storage (THREAD_ENTRY *thread_p, QUERY_ID query_id, workmem_query_ctx_t *qctx, HL_HEAPID entry_heap_id,
	       size_t max_storage_size, int key_cnt, int value_cnt, VAL_LIST *val_list, bool match_only);
      ~storage();
      static storage *new_storage (THREAD_ENTRY *thread_p, QUERY_ID query_id, size_t max_storage_size, xasl_node *xasl,
				   bool match_only);
      static void delete_storage (storage *storage_p);
      QUERY_ID get_query_id () const
      {
	return m_query_id;
      }
      /* throws std::bad_alloc */
      void init (cubmem::vector<DB_VALUE *> &key_ptr_src);
      result_code get ();
      /* is the key of the current outer row stored? Nothing is replayed and no hit or miss is counted */
      bool has_key ();
      /* the hash of the current outer row's key */
      size_t key_hash ();
      /* the rows put next are those of the current outer row's key, with no lookup counted (a row joined later
       * than its key was looked up); true when the key is stored already */
      bool begin_key ();
      bool is_key_changed () const
      {
	return key_changed;
      }
      result_code put();
      void start_timer();
      void stop_timer();
      result_code put_nullptr();
      void set_key_changed()
      {
	key_changed = true;
	current_key_joined = false;
      }
      size_t get_current_size () const;

      void add_size_for_merge_stats (const cubmem::vector<size_t> &size_list)
      {
	m_key_sz += size_list[0];
	m_value_sz += size_list[1];
	m_hash_sz += size_list[2];
      }

      cubmem::vector<size_t> get_size_for_merge_stats () const
      {
	cubmem::vector<size_t> res (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
	res.assign ({m_key_sz, m_value_sz, m_hash_sz});
	return res;
      }

      bool is_disabled () const
      {
	return disabled;
      }
      void set_disabled_flag (bool disabled)
      {
	this->disabled = disabled;
      }
      size_t hit;
      size_t miss;
      struct timeval m_elapsed_time;
    private:
      /* the context of the query, held until the storage goes: the storage and all it stores live there, and a worker
       * or the main thread may free what another thread stored. nullptr: malloc */
      workmem_query_ctx_t *m_qctx;
      const HL_HEAPID m_heap_id;
      const QUERY_ID m_query_id;

      /* the current outer row's key, for a lookup: the values stay the row's own */
      DB_VALUE *lookup_key ();
      bool clone_values (DB_VALUE *values, int cnt, bool is_key);
      result_code store_key (row *r);
      row *new_row ();
      void clear_values (DB_VALUE *values, int cnt);
      size_t clear_rows (row *r);
      static size_t get_size (const DB_VALUE *values, int cnt);
      result_code set_value (row *r);
      bool can_insert ();
      void stop_insert ();

      size_t m_max_storage_size;
      workmem_area_t m_wm_area;
      const int m_key_cnt;
      const int m_value_cnt;
      /* match-only: remember per key only whether an inner row matched (NL semi/anti inner). put() stores
       * &m_matched instead of cloning val_list, get() replays it without touching val_list; nullptr still
       * means "no match". The storage does not know the join type; the executor interprets the two. */
      const bool m_match_only;
      row m_matched;
      THREAD_ENTRY *m_thread_p;
      VAL_LIST *m_val_list;

      size_t m_key_sz;
      size_t m_value_sz;
      size_t m_hash_sz;
      heap_vector<DB_VALUE *> m_keyptr_src;
      heap_vector<DB_VALUE> m_lookup_key;
      /* the blocks the entries and the nodes of the hash table are carved from, freed at once with the storage */
      const HL_HEAPID m_entry_heap_id;
      /* a stored value has memory of its own */
      bool m_must_clear;
      /* a key and its first row, nullptr when the inner has none for it; its rows are linked in the order they came */
      std::unordered_map<DB_VALUE *, row *, key_hash_function, key_equal_function,
	  node_allocator<std::pair<DB_VALUE *const, row *>>> m_key_value_map;
      /* the last row of the key being filled, while current_key_joined */
      row *m_last_row;
      /* the row get () returns next, while has_range */
      row *m_next_row;
      bool disabled;
      /* the budget is used up: lookups go on, nothing more is inserted */
      bool insert_stopped;
      bool has_range;
      bool key_changed;
      bool current_key_joined;
      /* the outer value the inner's index scan looks up first, when the scan finds no row for a null one without
       * reading the index or anything else (null_ends_scan ()); nullptr for any other inner */
      DB_VALUE *m_null_ends;
      /* a row with that value null went through get (): its key is stored with no row, or the storage was full */
      bool m_null_ended;
      TSC_TICKS m_start_tick;
  };
}

extern "C"
{
  int new_memoize_storage (THREAD_ENTRY *thread_p, xasl_node *xasl, QUERY_ID query_id, bool match_only);
#if !defined (NDEBUG)
  void memoize_check_key (xasl_node *head, xasl_node *inner);
#endif
  void clear_memoize_storage (THREAD_ENTRY *thread_p, xasl_node *xasl);
  void memoize_get_stats (const memoize::storage *storage_p, struct memoize_stat *stats);
  int memoize_get (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success, bool *is_ended);
  int memoize_put (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success);
  int memoize_put_nullptr (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success);
}

#endif /* _MEMOIZE_HPP_ */
