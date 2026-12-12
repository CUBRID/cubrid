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

#ifndef _MEMOIZE_HPP_
#define _MEMOIZE_HPP_

#include "thread_compat.hpp"
#include "memory_context.h"
#include "memory_private_allocator.hpp"
#include "xasl.h"
#include "xasl_predicate.hpp"
#include "tsc_timer.h"
#include <unordered_map>
#include "fixed_size_allocator.hpp"

namespace memoize
{
  constexpr double MEMOIZE_HIT_RATIO_THRESHOLD = 0.5;

  template <typename T>
  using fixed_allocator = cubmem::fixed_size_alloc::allocator<T, false>;

  enum class result_code
  {
    SUCCESS = 0,
    ENDED = 1,
    NOT_FOUND = 2,
    FULL = 3,
    ERROR = 4,
  };

  class key
  {
    public:
      key ();
      ~key ();

      std::vector<DB_VALUE> m_values;
      size_t m_size;
      size_t get_size ();

      struct hash
      {
	size_t operator() (const key *k) const;
      };
      struct equal
      {
	/* the key positions' regu domains (storage::m_key_domains): CBRD-27583 */
	const std::vector<const TP_DOMAIN *> *m_domains;
	bool operator() (const key *k1, const key *k2) const;
      };
  };

  struct value
  {
    public:
      value ();
      ~value ();

      size_t get_size ();

      std::vector<DB_VALUE> m_values;
      size_t m_size;
  };

  constexpr size_t hash_entry_sz = sizeof (std::pair<key *const, value *>) + sizeof (void *)*3;

  class storage
  {
    public:
      storage (THREAD_ENTRY *thread_p, size_t max_storage_size, int key_cnt, int value_cnt, VAL_LIST *val_list,
	       bool match_only);
      ~storage();
      static storage *new_storage (THREAD_ENTRY *thread_p, size_t max_storage_size, xasl_node *xasl, bool match_only);
      void init (std::vector<DB_VALUE *> &key_ptr_src, std::vector<const TP_DOMAIN *> &key_domains);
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
      /* the storage's copies go to a context of their own under parent from now on (new_memoize_storage ()) */
      void attach_context (THREAD_ENTRY *thread_p, MEMCTX *parent);
      /* the storage's context goes before the storage does (clear_memoize_storage ()): false when the storage must
       * not be destroyed now (its context is another thread's: the contract forbids it) */
      bool release_context ();

      void add_size_for_merge_stats (const std::vector<size_t> &size_list)
      {
	m_key_sz += size_list[0];
	m_value_sz += size_list[1];
	m_hash_sz += size_list[2];
      }

      std::vector<size_t> get_size_for_merge_stats () const
      {
	return {m_key_sz, m_value_sz, m_hash_sz};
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
      key *get_key();
      value *get_value();
      key *alloc_key ();
      value *alloc_value ();
      void free_key (key *k);
      void free_value (value *v);
      void drop_entries ();
      static void context_gone (void *arg);
      result_code set_value (value *value);
      bool can_insert ();
      void stop_insert ();

      const size_t m_max_storage_size;
      const int m_key_cnt;
      const int m_value_cnt;
      /* match-only: remember per key only whether an inner row matched (NL semi/anti inner). put() stores
       * &m_matched instead of cloning val_list, get() replays it without touching val_list; nullptr still
       * means "no match". The storage does not know the join type; the executor interprets the two. */
      const bool m_match_only;
      value m_matched;
      THREAD_ENTRY *m_thread_p;
      VAL_LIST *m_val_list;

      fixed_allocator<key> m_key_fixed_allocator;
      size_t m_key_sz;
      size_t m_value_sz;
      size_t m_hash_sz;
      key *m_last_key;
      std::vector<DB_VALUE *> m_keyptr_src;
      std::vector<const TP_DOMAIN *> m_key_domains;
      std::unordered_multimap<key *, value *, key::hash, key::equal> m_key_value_map;
      std::vector<value *> m_current_value_list;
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

      /* The members from here on are the memory management's bookkeeping (CBRD-28848), not the cache's memory: they
       * come last, after the cache's own members in their order of before, and get_current_size () leaves exactly
       * their bytes out (struct bookkeeping: the same types in the same order), so that the size the trace shows is
       * the one it showed before they existed. */
      struct memctx_link
      {
	MEMCTX *ctx;
	MEMCTX_CALLBACK cb;
      };
    public:
      /* the storage's budget, a grant of memoize_memory_limit (new_memoize_storage ()); reserved: its current size, in
       * the server's work memory (memoize_put ()) -- released by clear_memoize_storage () */
      MEMCTX_GRANT mem_grant;
      /* a parallel scan's worker that ended with no storage merged its trace into this, the leader's
       * (xasl_merge_stats ()): the trace shows no memoize for the node, as when the worker cleared the leader's
       * storage -- the storage is its own thread's to clear, with the grant it holds */
      bool trace_dropped;
    private:
      /* the allocator's link: the storage's context, NULL when it has none -- a storage of a thread running no
       * execution (a parallel worker's, which the main thread may clear), contexts off, or the context gone first:
       * then its copies take the global heap as before -- and the callback that empties the storage when its
       * context goes first (the delete of the execution context, its parent) */
      memctx_link m_memctx;

      /* the bookkeeping members above, for their size: the same types in the same order */
      struct bookkeeping
      {
	MEMCTX_GRANT mem_grant;
	bool trace_dropped;
	memctx_link m_memctx;
      };
  };
}

extern "C"
{
  int new_memoize_storage (THREAD_ENTRY *thread_p, xasl_node *xasl, bool match_only);
#if !defined (NDEBUG)
  void memoize_check_key (xasl_node *head, xasl_node *inner);
#endif
  void clear_memoize_storage (THREAD_ENTRY *thread_p, xasl_node *xasl);
  void release_memoize_grant (THREAD_ENTRY *thread_p, xasl_node *xasl);
  int memoize_get (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success, bool *is_ended);
  int memoize_put (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success);
  int memoize_put_nullptr (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success);
}

#endif /* _MEMOIZE_HPP_ */
