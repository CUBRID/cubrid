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

#include "test_debug.hpp"
#include "test_hashmap.hpp"

#include "lock_free.h"
#include "lockfree_hashmap.hpp"
#include "lockfree_transaction_system.hpp"
#if defined (SERVER_MODE)
#include "memory_segment.h"
#endif

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace lockfree;

namespace test_lockfree
{
  static inline std::uintptr_t
  test_lf_heap_id (void)
  {
#if defined (SERVER_MODE)
    return shmem_get_heap_id_unlimited (SHMEM_ID_LOCK_TABLE);
#else
    return 0;
#endif
  }

  static inline int
  test_lf_tran_system_init (LF_TRAN_SYSTEM *sys, int max_threads)
  {
#if defined (SERVER_MODE)
    return lf_tran_system_init_on_heap (sys, max_threads, shmem_get_heap_id_unlimited (SHMEM_ID_LOCK_TABLE));
#else
    return lf_tran_system_init (sys, max_threads);
#endif
  }

  using dummy_int_hashmap = hashmap<int, int>;    // for compile

  // A per-thread xorshift, because the two generators this file used before cost more than everything they were
  // measuring. std::random_device is 31 us per call on the machine this was written on - it is a true random
  // source, not a PRNG - and std::rand () takes a process-wide lock in glibc, so every thread serialized on it
  // and a four-thread case took exactly four times a one-thread case. Both hid the hash entirely.
  class xorshift_rng
  {
    public:
      xorshift_rng ()
	: m_state (next_seed ())
      {
      }

      unsigned int operator() ()
      {
	m_state ^= m_state << 13;
	m_state ^= m_state >> 17;
	m_state ^= m_state << 5;
	return m_state;
      }

    private:
      static unsigned int next_seed ()
      {
	static std::atomic<unsigned int> seed_counter { 0x9e3779b9 };
	// distinct per instance, and every instance is thread-local by construction.
	// never zero: xorshift is stuck there for good, and a generator returning one key forever would leave the
	// tests passing while covering nothing.
	unsigned int seed = seed_counter += 0x9e3779b9;
	return seed != 0 ? seed : 0x9e3779b9;
      }

      unsigned int m_state;
  };

  struct my_key
  {
    unsigned int m_1;
    unsigned int m_2;
  };
  static int copy_my_key (void *src, void *dest);
  static int compare_my_key (void *key1, void *key2);
  static unsigned int hash_my_key (void *key, int hash_size);

  static void keygen_no_conflict (my_key &k, size_t hash_size, size_t nops, xorshift_rng &rd);
  static void keygen_avg_conflict (my_key &k, size_t hash_size, size_t nops, xorshift_rng &rd);
  static void keygen_high_conflict (my_key &k, size_t hash_size, size_t nops, xorshift_rng &rd);

  // an entry carries a second copy of its own key and a life-cycle magic, both written by whoever claimed and
  // inserted it. a reader that holds the entry - through the entry mutex, or through the lock-free transaction
  // its find () left open - may assume all three agree. they stop agreeing the moment epoch protection lets the
  // entry be reclaimed and handed to another thread while the reader still points at it.
  // any entry that failed its consistency check, over every case and both implementations
  static std::atomic<std::uint64_t> g_total_consistency_errors { 0 };

  static const unsigned int MY_ENTRY_MAGIC_FREE = 0u;          // never claimed, or uninitialized after reclaim
  static const unsigned int MY_ENTRY_MAGIC_CLAIMED = 0xc1a1ed00;  // claimed, key not written yet
  static const unsigned int MY_ENTRY_MAGIC_LIVE = 0x11feda7a;   // key and payload written

  struct my_entry
  {
    my_key m_key;
    my_entry *m_next;
    my_entry *m_rstack;
    pthread_mutex_t m_mutex;
    UINT64 m_delid;

    bool m_init;

    my_key m_payload_key;
    unsigned int m_magic;

    my_entry () = default;
    ~my_entry () = default;
  };
  static void *alloc_my_entry ();
  static int free_my_entry (void *p);
  static int init_my_entry (void *p);
  static int uninit_my_entry (void *p);

  // what a failed held-entry check saw. recorded only on failure, so the happy path pays nothing. without this
  // a failure is a bare "BROKEN = 1", which says nothing about whether the entry was reclaimed, refilled, or
  // simply never consistent - the three the investigation had to tell apart.
  enum brk_site
  {
    BRK_FIND_FIRST = 0,
    BRK_FIND_SECOND,
    BRK_INSERT_GIVEN
  };
  static const char *BRK_SITE_NAME[] = { "find/1st", "find/2nd", "insert_given" };
  struct brk_record
  {
    int m_site;
    unsigned int m_magic;
    bool m_init;
    my_key m_searched;
    my_key m_key;
    my_key m_payload;
  };
  static const size_t BRK_MAX = 16;
  static brk_record g_brk[BRK_MAX];
  static std::atomic<size_t> g_brk_count { 0 };

  // LFTEST_ONLY_CONSISTENCY runs just the held-entry case. It fails on the order of one run in fifteen, so
  // confirming a fix means sampling it in bulk, and the rest of the suite is four fifths of the wall clock.
  static bool
  case_is_enabled (const std::string &case_name)
  {
    static const char *only = getenv ("LFTEST_ONLY_CONSISTENCY");
    return only == NULL || case_name.find ("held_entry_consistency") != std::string::npos;
  }

  static lf_entry_descriptor g_edesc =
  {
    offsetof (my_entry, m_rstack),
    offsetof (my_entry, m_next),
    offsetof (my_entry, m_delid),
    offsetof (my_entry, m_key),
    offsetof (my_entry, m_mutex),

    0, // is subject to change

    LF_ENTRY_DESCRIPTOR_MAX_ALLOC,

    alloc_my_entry,
    free_my_entry,
    init_my_entry,
    uninit_my_entry,
    copy_my_key,
    compare_my_key,
    hash_my_key,
    NULL
  };

  static const bool MUTEX_ON = true;
  static const bool MUTEX_OFF = false;

  static void
  set_entry_mutex_mode (bool on_off)
  {
    g_edesc.using_mutex = on_off ? LF_EM_USING_MUTEX : LF_EM_NOT_USING_MUTEX;
  }

  using my_hashmap = hashmap<my_key, my_entry>;
  using my_lf_hash_table = lf_hash_table_cpp<my_key, my_entry>;

  static void init_lf_hash_table (lf_tran_system &transys, int hash_size, my_lf_hash_table &hash);
  static void init_hashmap (tran::system &transys, size_t hash_size, my_hashmap &hash);

  static int testcase_iterator_restart ();

  std::string g_tabs = "";

  static void
  increment_tab_indent ()
  {
    g_tabs += '\t';
  }

  static void
  decrement_tab_indent ()
  {
    g_tabs.pop_back ();
  }

  static void
  cout_new_line ()
  {
    std::cout << std::endl << g_tabs;
  }

  template <typename D>
  void
  cout_msec_count (const D &d)
  {
    std::cout << std::chrono::duration_cast<std::chrono::milliseconds> (d).count () << " msec";
  }

  struct test_result
  {
    // op stats
    std::atomic<std::uint64_t> m_find_ops;
    std::atomic<std::uint64_t> m_find_or_insert_ops;
    std::atomic<std::uint64_t> m_insert_ops;
    std::atomic<std::uint64_t> m_insert_given_ops;
    std::atomic<std::uint64_t> m_erase_ops;
    std::atomic<std::uint64_t> m_erase_locked_ops;
    std::atomic<std::uint64_t> m_iterate_ops;
    std::atomic<std::uint64_t> m_clear_ops;
    std::atomic<std::uint64_t> m_claim_ops;
    std::atomic<std::uint64_t> m_retire_ops;

    // result stats
    std::atomic<std::uint64_t> m_successful_inserts;
    std::atomic<std::uint64_t> m_rejected_inserts;
    std::atomic<std::uint64_t> m_found_on_inserts;
    std::atomic<std::uint64_t> m_found_on_finds;
    std::atomic<std::uint64_t> m_not_found_on_finds;
    std::atomic<std::uint64_t> m_found_on_erase_ops;
    std::atomic<std::uint64_t> m_not_found_on_erase_ops;
    std::atomic<std::uint64_t> m_iterate_increments;
    std::atomic<std::uint64_t> m_consistency_errors;

    cubmonitor::timer_stat m_timer;

    test_result ()
    {
      // op stats
      m_find_ops = 0;
      m_find_or_insert_ops = 0;
      m_insert_ops = 0;
      m_insert_given_ops = 0;
      m_erase_ops = 0;
      m_erase_locked_ops = 0;
      m_iterate_ops = 0;
      m_clear_ops = 0;
      m_claim_ops = 0;
      m_retire_ops = 0;

      // result stats
      m_successful_inserts = 0;
      m_rejected_inserts = 0;
      m_found_on_inserts = 0;
      m_found_on_finds = 0;
      m_not_found_on_finds = 0;
      m_found_on_erase_ops = 0;
      m_not_found_on_erase_ops = 0;
      m_iterate_increments = 0;
      m_consistency_errors = 0;
    }

    void dump_stats ()
    {
      cout_new_line ();
      std::cout << "OPS: ";
      dump_not_zero ("find", m_find_ops);
      dump_not_zero ("find_or_ins", m_find_or_insert_ops);
      dump_not_zero ("ins", m_insert_ops);
      dump_not_zero ("ins_given", m_insert_given_ops);
      dump_not_zero ("erase", m_erase_ops);
      dump_not_zero ("erase_lck", m_erase_locked_ops);
      dump_not_zero ("iter", m_iterate_ops);
      dump_not_zero ("clr", m_clear_ops);
      dump_not_zero ("claim", m_claim_ops);
      dump_not_zero ("retire", m_retire_ops);

      cout_new_line ();
      std::cout << "REZ: ";
      dump_not_zero ("ins_succ", m_successful_inserts);
      dump_not_zero ("ins_fail", m_rejected_inserts);
      dump_not_zero ("ins_find", m_found_on_inserts);
      dump_not_zero ("fnd_succ", m_found_on_finds);
      dump_not_zero ("fnd_fail", m_not_found_on_finds);
      dump_not_zero ("ers_succ", m_found_on_erase_ops);
      dump_not_zero ("ers_fail", m_not_found_on_erase_ops);
      dump_not_zero ("iter_incr", m_iterate_increments);
      dump_not_zero ("BROKEN", m_consistency_errors);
      dump_broken_records ();

      cout_new_line ();
      std::cout << "TIME: ";
      cout_msec_count (m_timer.get_time ());
    }

    void dump_broken_records ()
    {
      const size_t n = g_brk_count.load ();
      for (size_t i = 0; i < n && i < BRK_MAX; i++)
	{
	  const brk_record &r = g_brk[i];
	  const char *magic_name = r.m_magic == MY_ENTRY_MAGIC_LIVE ? "LIVE"
				   : r.m_magic == MY_ENTRY_MAGIC_CLAIMED ? "CLAIMED"
				   : r.m_magic == MY_ENTRY_MAGIC_FREE ? "FREE" : "?";
	  cout_new_line ();
	  std::cout << "BRK site=" << BRK_SITE_NAME[r.m_site]
		    << " magic=" << magic_name
		    << " init=" << (r.m_init ? 1 : 0)
		    << " searched=" << r.m_searched.m_1 << "/" << r.m_searched.m_2
		    << " m_key=" << r.m_key.m_1 << "/" << r.m_key.m_2
		    << " payload=" << r.m_payload.m_1 << "/" << r.m_payload.m_2;
	}
      g_brk_count = 0;
    }

    void dump_not_zero (const char *name, std::atomic<std::uint64_t> &val)
    {
      if (val != 0)
	{
	  std::cout << name << " = " << val.load () << " ";
	}
    }
  };

  enum test_type
  {
    TEST_FUNCTIONAL,
    TEST_PERFORMANCE,
    TEST_SHORT
  };

  template <typename Hash, typename Tran>
  class hash_tester
  {
    public:

      hash_tester () = delete;
      hash_tester (test_type tt);

      template <typename F, typename ...Args>
      void run_test (const std::string &case_name, F &&case_func, Args &&...args);
      template <typename F, typename ...Args>
      void build_hash_and_test (test_result &tres, size_t thread_count, size_t hash_size, F &&f, Args &&...args);

      template <typename F, typename ...Args>
      void start_threads (test_result &tres, Hash &hash, std::vector<Tran> &tran_array, F &&f, Args &&... args);

      static const char *TEST_MESSAGE_PREFIX;

      // cases
      static void testcase_inserts (test_result &tres, Hash &hash, Tran lftran, size_t insert_count);
      static void testcase_find_or_inserts_and_erase (test_result &tres, Hash &hash, Tran lftran,
	  size_t insert_count, size_t erase_count);
      static void testcase_insert_given_and_erase_and_claimret (test_result &tres, Hash &hash, Tran lftran,
	  size_t insert_count, size_t erase_count,
	  size_t claimret_count);
      static void testcase_find_or_inserts_and_erase_locked (test_result &tres, Hash &hash, Tran lftran,
	  size_t insert_count, size_t insdel_count);
      static void testcase_insdel_iter_clear (test_result &tres, Hash &hash, Tran lftran, size_t find_insert_count,
					      size_t erase_count, size_t iter_count, size_t clear_count);
      static void testcase_find_insdel_iter_clear (test_result &tres, Hash &hash, Tran lftran, size_t find_count,
	  size_t find_insert_count, size_t erase_count, size_t iter_count,
	  size_t clear_count);
      static void testcase_held_entry_consistency (test_result &tres, Hash &hash, Tran lftran, size_t find_count,
	  size_t insert_count, size_t erase_count, size_t clear_count);

    private:
      test_type m_tt;
      std::vector<size_t> m_thread_counts;
      std::vector<size_t> m_hash_sizes;
      cubmonitor::timer_stat m_timer_stat;
  };
  using my_lf_hash_table_tester = hash_tester<my_lf_hash_table, lf_tran_entry *>;
  using my_hashmap_tester = hash_tester<my_hashmap, tran::index>;

  template <typename Hash, typename Tran>
  void
  hash_tester<Hash, Tran>::testcase_inserts (test_result &tres, Hash &hash, Tran lftran, size_t insert_count)
  {
    my_key k;
    size_t inserted = 0;
    size_t rejected = 0;
    my_entry *ent;
    xorshift_rng rd;

    for (size_t i = 0; i < insert_count; ++i)
      {
	keygen_no_conflict (k, hash.get_size (), insert_count, rd);

	if (hash.insert (lftran, k, ent))
	  {
	    ++inserted;
	    hash.unlock (lftran, ent);
	  }
	else
	  {
	    ++rejected;
	  }
	ent = hash.find (lftran, k);
	test_common::custom_assert (ent != NULL);
	hash.unlock (lftran, ent);
      }

    tres.m_insert_ops += insert_count;
    tres.m_find_ops += insert_count;
    tres.m_successful_inserts += inserted;
    tres.m_rejected_inserts += rejected;
    tres.m_found_on_finds += insert_count;
  }

  template <typename Hash, typename Tran>
  void
  hash_tester<Hash, Tran>::testcase_find_or_inserts_and_erase (test_result &tres, Hash &hash, Tran lftran,
      size_t insert_count, size_t erase_count)
  {
    my_key k;
    size_t inserts = 0;
    size_t found_inserts = 0;
    size_t erased = 0;
    size_t erase_not_found = 0;
    xorshift_rng rd;
    my_entry *myent;

    size_t hash_size = hash.get_size ();
    size_t total_ops = insert_count + erase_count;
    size_t random_op;
    size_t left_ops = total_ops;

    tres.m_find_or_insert_ops += insert_count;
    tres.m_erase_ops += erase_count;

    while (left_ops > 0)
      {
	keygen_high_conflict (k, hash_size, total_ops, rd);
	random_op = rd () % left_ops;
	if (random_op < insert_count)
	  {
	    if (hash.find_or_insert (lftran, k, myent))
	      {
		++inserts;
	      }
	    else
	      {
		++found_inserts;
	      }
	    test_common::custom_assert (myent != NULL);
	    hash.unlock (lftran, myent);

	    --insert_count;
	  }
	else
	  {
	    if (hash.erase (lftran, k))
	      {
		++erased;
	      }
	    else
	      {
		++erase_not_found;
	      }

	    --erase_count;
	  }
	--left_ops;
      }

    tres.m_successful_inserts += inserts;
    tres.m_found_on_inserts += found_inserts;
    tres.m_found_on_erase_ops += erased;
    tres.m_not_found_on_erase_ops += erase_not_found;
  }

  template <typename Hash, typename Tran>
  void
  hash_tester<Hash, Tran>::testcase_insert_given_and_erase_and_claimret (test_result &tres, Hash &hash, Tran lftran,
      size_t insert_count, size_t erase_count,
      size_t claimret_count)
  {
    my_key k;
    size_t inserts = 0;
    size_t found_inserts = 0;
    size_t erased = 0;
    size_t erase_not_found = 0;
    xorshift_rng rd;
    my_entry *myent;

    size_t hash_size = hash.get_size ();
    size_t total_ops = insert_count + erase_count + claimret_count;
    size_t random_op;
    size_t left_ops = total_ops;

    tres.m_insert_given_ops += insert_count;
    tres.m_erase_ops += erase_count;
    tres.m_claim_ops = insert_count + claimret_count;
    tres.m_retire_ops = claimret_count;

    while (left_ops > 0)
      {
	keygen_high_conflict (k, hash_size, insert_count, rd);
	random_op = rd () % left_ops;

	if (random_op < claimret_count)
	  {
	    myent = hash.freelist_claim (lftran);
	    test_common::custom_assert (myent != NULL);
	    hash.freelist_retire (lftran, myent);

	    --claimret_count;
	  }
	else if (random_op < insert_count + claimret_count)
	  {
	    myent = hash.freelist_claim (lftran);
	    test_common::custom_assert (myent != NULL);
	    myent->m_key = k;

	    if (hash.insert_given (lftran, k, myent))
	      {
		++inserts;
	      }
	    else
	      {
		++found_inserts;
	      }
	    test_common::custom_assert (myent != NULL);
	    hash.unlock (lftran, myent);

	    --insert_count;
	  }
	else
	  {
	    if (hash.erase (lftran, k))
	      {
		++erased;
	      }
	    else
	      {
		++erase_not_found;
	      }

	    --erase_count;
	  }
	--left_ops;
      }

    tres.m_successful_inserts += inserts;
    tres.m_found_on_inserts += found_inserts;
    tres.m_found_on_erase_ops += erased;
    tres.m_not_found_on_erase_ops += erase_not_found;
  }

  template <typename Hash, typename Tran>
  void
  hash_tester<Hash, Tran>::testcase_find_or_inserts_and_erase_locked (test_result &tres, Hash &hash, Tran lftran,
      size_t insert_count, size_t insdel_count)
  {
    my_key k;
    size_t inserts = 0;
    size_t found_inserts = 0;
    size_t erased = 0;
    xorshift_rng rd;
    my_entry *myent;

    test_common::custom_assert (g_edesc.using_mutex != 0);

    size_t hash_size = hash.get_size ();
    size_t total_ops = insert_count + insdel_count;
    size_t random_op;
    size_t left_ops = total_ops;

    tres.m_find_or_insert_ops += total_ops;
    tres.m_erase_locked_ops += insdel_count;

    while (left_ops > 0)
      {
	keygen_high_conflict (k, hash_size, total_ops, rd);
	random_op = rd () % left_ops;

	if (hash.find_or_insert (lftran, k, myent))
	  {
	    ++inserts;
	  }
	else
	  {
	    ++found_inserts;
	  }
	test_common::custom_assert (myent != NULL);

	if (random_op < insert_count)
	  {
	    // only insert
	    hash.unlock (lftran, myent);
	    --insert_count;
	  }
	else
	  {
	    // also erase
	    if (hash.erase_locked (lftran, k, myent) != true)
	      {
		test_common::custom_assert (false);
	      }
	    ++erased;
	    --insdel_count;
	  }

	--left_ops;
      }

    tres.m_successful_inserts += inserts;
    tres.m_found_on_inserts += found_inserts;
    tres.m_found_on_erase_ops += erased;
  }

  template <typename Hash, typename Tran>
  void
  hash_tester<Hash, Tran>::testcase_insdel_iter_clear (test_result &tres, Hash &hash, Tran lftran,
      size_t find_insert_count, size_t erase_count, size_t iter_count,
      size_t clear_count)
  {
    my_key k;
    size_t inserts = 0;
    size_t found_inserts = 0;
    size_t erased = 0;
    size_t erase_not_found = 0;
    size_t iter_incr = 0;
    xorshift_rng rd;
    my_entry *myent;

    size_t hash_size = hash.get_size ();
    size_t total_ops = find_insert_count + erase_count + iter_count + clear_count;
    size_t random_op;
    size_t left_ops = total_ops;

    tres.m_find_or_insert_ops += find_insert_count;
    tres.m_erase_ops += erase_count;
    tres.m_iterate_ops += iter_count;
    tres.m_clear_ops += clear_count;

    while (left_ops > 0)
      {
	keygen_avg_conflict (k, hash_size, find_insert_count, rd);
	random_op = rd () % left_ops;

	if (random_op < find_insert_count)
	  {
	    if (hash.find_or_insert (lftran, k, myent))
	      {
		++inserts;
	      }
	    else
	      {
		++found_inserts;
	      }
	    test_common::custom_assert (myent != NULL);
	    hash.unlock (lftran, myent);

	    --find_insert_count;
	  }
	else if (random_op < find_insert_count + erase_count)
	  {
	    if (hash.erase (lftran, k))
	      {
		++erased;
	      }
	    else
	      {
		++erase_not_found;
	      }

	    --erase_count;
	  }
	else if (random_op < find_insert_count + erase_count + iter_count)
	  {
	    typename Hash::iterator hash_iterator { lftran, hash };
	    for (my_entry *it_ent = hash_iterator.iterate (); it_ent != NULL; it_ent = hash_iterator.iterate ())
	      {
		++iter_incr;
	      }

	    --iter_count;
	  }
	else
	  {
	    hash.clear (lftran);
	    --clear_count;
	  }
	--left_ops;
      }

    tres.m_successful_inserts += inserts;
    tres.m_found_on_inserts += found_inserts;
    tres.m_found_on_erase_ops += erased;
    tres.m_not_found_on_erase_ops += erase_not_found;
    tres.m_iterate_increments += iter_incr;
  }

  template <typename Hash, typename Tran>
  void
  hash_tester<Hash, Tran>::testcase_find_insdel_iter_clear (test_result &tres, Hash &hash, Tran lftran,
      size_t find_count, size_t find_insert_count,
      size_t erase_count, size_t iter_count, size_t clear_count)
  {
    my_key k;
    size_t inserts = 0;
    size_t found_inserts = 0;
    size_t erased = 0;
    size_t erase_not_found = 0;
    size_t iter_incr = 0;
    size_t find_found = 0;
    size_t find_not_found = 0;
    xorshift_rng rd;
    my_entry *myent;

    size_t hash_size = hash.get_size ();
    size_t total_ops = find_count + find_insert_count + erase_count + iter_count + clear_count;
    size_t random_op;
    size_t left_ops = total_ops;

    tres.m_find_ops += find_count;
    tres.m_find_or_insert_ops += find_insert_count;
    tres.m_erase_ops += erase_count;
    tres.m_iterate_ops += iter_count;
    tres.m_clear_ops += clear_count;

    while (left_ops > 0)
      {
	keygen_avg_conflict (k, hash_size, find_insert_count, rd);
	random_op = rd () % left_ops;

	if (random_op < find_count)
	  {
	    myent = hash.find (lftran, k);
	    if (myent != NULL)
	      {
		find_found++;
		hash.unlock (lftran, myent);
	      }
	    else
	      {
		find_not_found++;
	      }

	    --find_count;
	  }
	else if (random_op < find_count + find_insert_count)
	  {
	    if (hash.find_or_insert (lftran, k, myent))
	      {
		++inserts;
	      }
	    else
	      {
		++found_inserts;
	      }
	    test_common::custom_assert (myent != NULL);
	    hash.unlock (lftran, myent);

	    --find_insert_count;
	  }
	else if (random_op < find_count + find_insert_count + erase_count)
	  {
	    if (hash.erase (lftran, k))
	      {
		++erased;
	      }
	    else
	      {
		++erase_not_found;
	      }

	    --erase_count;
	  }
	else if (random_op < find_count + find_insert_count + erase_count + iter_count)
	  {
	    typename Hash::iterator hash_iterator { lftran, hash };
	    for (my_entry *it_ent = hash_iterator.iterate (); it_ent != NULL; it_ent = hash_iterator.iterate ())
	      {
		++iter_count;
	      }

	    --iter_count;
	  }
	else
	  {
	    hash.clear (lftran);
	    --clear_count;
	  }
	--left_ops;
      }

    tres.m_successful_inserts += inserts;
    tres.m_found_on_inserts += found_inserts;
    tres.m_found_on_erase_ops += erased;
    tres.m_not_found_on_erase_ops += erase_not_found;
    tres.m_iterate_increments += iter_count;
    tres.m_found_on_finds += find_found;
    tres.m_not_found_on_finds += find_not_found;
  }

  template <> const char *my_lf_hash_table_tester::TEST_MESSAGE_PREFIX = "test lf_hash_table";
  template <> const char *my_hashmap_tester::TEST_MESSAGE_PREFIX = "test lockfree::hashmap";

  //
  // testcase_held_entry_consistency () - an entry a thread holds must not change identity underneath it.
  //
  // This is the property epoch reclamation exists to provide. A thread that found an entry keeps it protected -
  // by the entry mutex when the descriptor uses one, otherwise by the lock-free transaction find () left open -
  // until it calls unlock (). For as long as it holds it, the entry must still be the one it searched for.
  //
  // Every entry carries a second copy of its own key and a magic word that init/uninit and the inserter move
  // through free -> claimed -> live, so a holder can check three things that only agree while the entry is
  // really its own: the magic says live, the entry's key is the key that was searched, and the entry's payload
  // copy matches its key. If protection fails, the entry is reclaimed, handed back out, re-initialized and
  // filled with a different key while the holder still points at it, and the three stop agreeing.
  //
  // The check is made twice with a spin in between, to leave the entry held long enough for a racing writer to
  // reach it. Key space and hash size are kept small so the same entries are inserted, erased, cleared and
  // recycled constantly - the recycling is what turns a lost epoch guarantee into an observable mismatch.
  //
  // Note what this can and cannot do: it is a stress test, not a proof. It samples interleavings, so a clean
  // run is evidence and not a guarantee, and the memory-ordering half of the property is only reachable on a
  // machine that actually reorders that way.
  //
  static bool
  check_held_entry (my_entry *ent, const my_key &searched, int site)
  {
    // snapshot, so what is reported is what was compared
    const unsigned int magic = ent->m_magic;
    const my_key key = ent->m_key;
    const my_key payload = ent->m_payload_key;
    const bool init = ent->m_init;

    if (magic == MY_ENTRY_MAGIC_LIVE
	&& compare_my_key ((void *) &searched, (void *) &key) == 0
	&& compare_my_key ((void *) &payload, (void *) &key) == 0)
      {
	return true;
      }

    const size_t slot = g_brk_count++;
    if (slot < BRK_MAX)
      {
	g_brk[slot] = { site, magic, init, searched, key, payload };
      }
    return false;
  }

  template <typename Hash, typename Tran>
  void
  hash_tester<Hash, Tran>::testcase_held_entry_consistency (test_result &tres, Hash &hash, Tran lftran,
      size_t find_count, size_t insert_count, size_t erase_count, size_t clear_count)
  {
    // a deliberately tiny key space, so entries are recycled hard
    const unsigned int KEY_SPACE = 64;
    // wide enough that the fault injection this test was calibrated against - reclaim_retired_list () ignoring
    // the minimum active id - is caught on every run out of five. it costs no measurable wall clock.
    const int HOLD_SPIN = 200000;

    my_key k;
    my_entry *ent;
    xorshift_rng rd;
    size_t found = 0;
    size_t not_found = 0;
    size_t inserted = 0;
    size_t found_inserts = 0;
    size_t erased = 0;
    size_t erase_not_found = 0;
    size_t errors = 0;

    size_t total_ops = find_count + insert_count + erase_count + clear_count;
    size_t left_ops = total_ops;
    size_t random_op;

    tres.m_find_ops += find_count;
    tres.m_insert_given_ops += insert_count;
    tres.m_erase_ops += erase_count;
    tres.m_clear_ops += clear_count;
    tres.m_claim_ops += insert_count;

    while (left_ops > 0)
      {
	k.m_1 = rd () % KEY_SPACE;
	k.m_2 = k.m_1;
	random_op = rd () % left_ops;

	if (random_op < find_count)
	  {
	    ent = hash.find (lftran, k);
	    if (ent != NULL)
	      {
		++found;
		// hold it and look twice - the entry must not become somebody else's in between
		bool ok = check_held_entry (ent, k, BRK_FIND_FIRST);
		for (volatile int spin = 0; spin < HOLD_SPIN; ++spin)
		  ;
		ok = check_held_entry (ent, k, BRK_FIND_SECOND) && ok;
		if (!ok)
		  {
		    ++errors;
		  }
		hash.unlock (lftran, ent);
	      }
	    else
	      {
		++not_found;
	      }
	    --find_count;
	  }
	else if (random_op < find_count + insert_count)
	  {
	    ent = hash.freelist_claim (lftran);
	    test_common::custom_assert (ent != NULL);
	    ent->m_key = k;
	    ent->m_payload_key = k;
	    ent->m_magic = MY_ENTRY_MAGIC_LIVE;

	    if (hash.insert_given (lftran, k, ent))
	      {
		++inserted;
	      }
	    else
	      {
		// the key was already there; ent is now the entry that was found, filled in by whoever
		// inserted it, and it must read as consistently as one found by find ()
		++found_inserts;
	      }
	    test_common::custom_assert (ent != NULL);
	    if (!check_held_entry (ent, k, BRK_INSERT_GIVEN))
	      {
		++errors;
	      }
	    hash.unlock (lftran, ent);
	    --insert_count;
	  }
	else if (random_op < find_count + insert_count + erase_count)
	  {
	    if (hash.erase (lftran, k))
	      {
		++erased;
	      }
	    else
	      {
		++erase_not_found;
	      }
	    --erase_count;
	  }
	else
	  {
	    hash.clear (lftran);
	    --clear_count;
	  }
	--left_ops;
      }

    tres.m_found_on_finds += found;
    tres.m_not_found_on_finds += not_found;
    tres.m_successful_inserts += inserted;
    tres.m_found_on_inserts += found_inserts;
    tres.m_found_on_erase_ops += erased;
    tres.m_not_found_on_erase_ops += erase_not_found;
    tres.m_consistency_errors += errors;
    g_total_consistency_errors += errors;
  }

  template <typename Hash, typename Tran>
  hash_tester<Hash, Tran>::hash_tester (test_type tt)
    : m_tt (tt)
    , m_thread_counts {}
    , m_hash_sizes {}
    , m_timer_stat ()
  {
    switch (m_tt)
      {
      case test_lockfree::TEST_FUNCTIONAL:
	m_thread_counts = { 1, 4, 64 };
	m_hash_sizes = { 100, 10000 };
	break;
      case test_lockfree::TEST_PERFORMANCE:
	m_thread_counts = { 64 };
	m_hash_sizes = { 1000 };
	break;
      case test_lockfree::TEST_SHORT:
	m_thread_counts = { 1, 4 };
	m_hash_sizes = { 10000 };
	break;
      default:
	break;
      }
  }

  template <typename Hash, typename Tran>
  template <typename F, typename ... Args>
  void
  hash_tester<Hash, Tran>::start_threads (test_result &tres, Hash &hash, std::vector<Tran> &tran_array, F &&f,
					  Args &&... args)
  {
    size_t count = tran_array.size ();
    std::vector<std::thread> all_threads;
    all_threads.reserve (count);

    for (size_t i = 0; i < count; i++)
      {
	// note: reserve () only sizes the buffer, it does not create the elements. assigning through
	// all_threads[i] wrote past the end and left join () below walking uninitialized threads.
	all_threads.emplace_back (with_error_context (f), std::ref (tres), std::ref (hash), std::ref (tran_array[i]), args...);
      }
    for (size_t i = 0; i < count; i++)
      {
	all_threads[i].join ();
      }
  }

  template <>
  template <typename F, typename ... Args>
  void
  hash_tester<my_lf_hash_table, lf_tran_entry *>::build_hash_and_test (test_result &tres, size_t thread_count,
      size_t hash_size, F &&f, Args &&...args)
  {
    lf_tran_system l_transys;
    test_lf_tran_system_init (&l_transys, (int) thread_count);

    std::vector<lf_tran_entry *> l_tran_ents;
    for (size_t i = 0; i < thread_count; ++i)
      {
	l_tran_ents.push_back (lf_tran_request_entry (&l_transys));
      }

    my_lf_hash_table l_hash;
    init_lf_hash_table (l_transys, (int) hash_size, l_hash);

    tres.m_timer.reset_timer ();
    start_threads (tres, l_hash, l_tran_ents, std::forward<F> (f), std::forward<Args> (args)...);
    tres.m_timer.time ();

    l_hash.destroy ();
    for (size_t i = 0; i < thread_count; ++i)
      {
	lf_tran_return_entry (l_tran_ents[i]);
      }
    lf_tran_system_destroy (&l_transys);
  }

  template <>
  template <typename F, typename ... Args>
  void
  hash_tester<my_hashmap, tran::index>::build_hash_and_test (test_result &tres, size_t thread_count, size_t hash_size,
      F &&f, Args &&...args)
  {
    tran::system l_transys { thread_count, test_lf_heap_id () };

    std::vector<tran::index> l_indexes;
    for (size_t i = 0; i < thread_count; i++)
      {
	l_indexes.push_back (l_transys.assign_index ());
      }

    my_hashmap l_hash;
    init_hashmap (l_transys, hash_size, l_hash);

    // Off by default. lf_hash_table has no equivalent, and these are atomic_counter_timer_stat - two clock
    // reads and two shared atomic counters on every operation - so leaving them on measured the instrumentation
    // rather than the implementation, and charged it to only one of the two.
    const bool want_stats = getenv ("LFTEST_HASHMAP_STATS") != NULL;
    if (want_stats)
      {
	l_hash.activate_stats ();
      }

    tres.m_timer.reset_timer ();
    start_threads (tres, l_hash, l_indexes, std::forward<F> (f), std::forward<Args> (args)...);
    tres.m_timer.time ();

    if (want_stats)
      {
	cout_new_line ();
	std::cout << "hash stats: ";
	l_hash.dump_stats<std::chrono::milliseconds> (std::cout);
      }
    l_hash.destroy ();
    for (size_t i = 0; i < thread_count; ++i)
      {
	l_transys.free_index (l_indexes[i]);
      }
  }

  template <typename Hash, typename Tran>
  template <typename F, typename ... Args>
  void
  hash_tester<Hash, Tran>::run_test (const std::string &case_name, F &&f, Args &&...args)
  {
    if (!case_is_enabled (case_name))
      {
	return;
      }
    cout_new_line ();
    m_timer_stat = {};

    for (size_t tc_iter = 0; tc_iter < m_thread_counts.size (); tc_iter++)
      {
	for (size_t hs_iter = 0; hs_iter < m_hash_sizes.size (); hs_iter++)
	  {
	    test_result tres;

	    cout_new_line ();
	    std::cout << TEST_MESSAGE_PREFIX << "|" << case_name;
	    std::cout << " [tcnt = " << m_thread_counts[tc_iter] << ", hsz = " << m_hash_sizes[hs_iter] << "]";
	    increment_tab_indent ();

	    build_hash_and_test (tres, m_thread_counts[tc_iter], m_hash_sizes[hs_iter], std::forward<F> (f),
				 std::forward<Args> (args)...);

	    m_timer_stat.time (tres.m_timer.get_time ());
	    tres.dump_stats ();
	    decrement_tab_indent ();
	  }
      }

    cout_new_line ();
    std::cout << "test took ";
    cout_msec_count (m_timer_stat.get_time ());
  }

  template <typename F, typename ... Args>
  void
  run_test_hashmap (bool for_perf, bool short_version, const std::string &case_name, F &&f, Args &&... args)
  {
    cout_new_line ();
#if 0
    timer_stat testcase_timer;
    auto start_time = std::chrono::high_resolution_clock::now ();

    if (!for_perf)
      {
	test_hashmap_varsizes (for_perf, 1, case_name, testcase_timer, std::forward<F> (f),
			       std::forward<Args> (args)...);
	test_hashmap_varsizes (for_perf, 2, case_name, testcase_timer, std::forward<F> (f),
			       std::forward<Args> (args)...);
      }
    if (!short_version)
      {
	test_hashmap_varsizes (for_perf, 64, case_name, testcase_timer, std::forward<F> (f),
			       std::forward<Args> (args)...);
      }

    auto end_time = std::chrono::high_resolution_clock::now ();
    cout_new_line ();
    std::cout << "test took ";
    cubmonitor::time_rep total_time = testcase_timer.get_time ();
    std::cout << (std::chrono::duration_cast<std::chrono::milliseconds> (total_time)).count () << " msec";
#endif
  }

  template <typename F, typename ... Args>
  void
  run_test_lf_hash_table (bool for_perf, bool short_version, const std::string &case_name, F &&f, Args &&... args)
  {
    cout_new_line ();

#if 0
    auto start_time = std::chrono::high_resolution_clock::now ();

    if (!for_perf)
      {
	test_lf_hash_table_varsizes<1> (for_perf, case_name, std::forward<F> (f), std::forward<Args> (args)...);
	test_lf_hash_table_varsizes<4> (for_perf, case_name, std::forward<F> (f), std::forward<Args> (args)...);
      }
    if (!short_version)
      {
	test_lf_hash_table_varsizes<64> (for_perf, case_name, std::forward<F> (f), std::forward<Args> (args)...);
      }

    auto end_time = std::chrono::high_resolution_clock::now ();
    cout_new_line ();
    std::cout << "test took ";
    std::cout << (std::chrono::duration_cast<std::chrono::milliseconds> (end_time - start_time)).count () << " msec";
#endif
  }

#define TEMPL_LFHT my_lf_hash_table, lf_tran_entry *
#define TEMPL_HASHMAP my_hashmap, tran::index

  static void
  test_hashmap_functional_internal (bool mutex_on_off, bool short_version)
  {
    set_entry_mutex_mode (mutex_on_off);

    test_type tt = short_version ? test_type::TEST_SHORT : test_type::TEST_FUNCTIONAL;
    my_hashmap_tester hm_tester { tt };
    my_lf_hash_table_tester lfht_tester { tt };

    cout_new_line ();
    std::cout << "Start testing lock-free hashmap/hash table with mutex " << mutex_on_off;
    increment_tab_indent ();

    lfht_tester.run_test ("insert_find=10000", &my_lf_hash_table_tester::testcase_inserts, 10000);
    hm_tester.run_test ("insert_find=10000", &my_hashmap_tester::testcase_inserts, 10000);

    lfht_tester.run_test ("find_or_insert_and_erase=10000,1000",
			  &my_lf_hash_table_tester::testcase_find_or_inserts_and_erase, 10000, 1000);
    hm_tester.run_test ("find_or_insert_and_erase=10000,1000", &my_hashmap_tester::testcase_find_or_inserts_and_erase,
			10000, 1000);

    lfht_tester.run_test ("testcase_insert_given_and_erase_and_claimret=10000,1000,1000",
			  &my_lf_hash_table_tester::testcase_insert_given_and_erase_and_claimret, 10000, 1000, 1000);
    hm_tester.run_test ("testcase_insert_given_and_erase_and_claimret=10000,1000,1000",
			&my_hashmap_tester::testcase_insert_given_and_erase_and_claimret, 10000, 1000, 1000);

    if (mutex_on_off == MUTEX_ON)
      {
	lfht_tester.run_test ("testcase_find_or_inserts_and_erase_locked=10000,1000",
			      &my_lf_hash_table_tester::testcase_find_or_inserts_and_erase_locked, 10000, 1000);
	hm_tester.run_test ("testcase_find_or_inserts_and_erase_locked=10000,1000",
			    &my_hashmap_tester::testcase_find_or_inserts_and_erase_locked, 10000, 1000);
      }

    lfht_tester.run_test ("testcase_insdel_iter_clear=10000,1000,100,10",
			  &my_lf_hash_table_tester::testcase_insdel_iter_clear, 10000, 1000, 100, 10);
    hm_tester.run_test ("testcase_insdel_iter_clear=10000,1000,100,10",
			&my_hashmap_tester::testcase_insdel_iter_clear, 10000, 1000, 100, 10);

    lfht_tester.run_test ("testcase_held_entry_consistency=20000,10000,10000,20",
			  &my_lf_hash_table_tester::testcase_held_entry_consistency, 20000, 10000, 10000, 20);
    hm_tester.run_test ("testcase_held_entry_consistency=20000,10000,10000,20",
			&my_hashmap_tester::testcase_held_entry_consistency, 20000, 10000, 10000, 20);

    decrement_tab_indent ();
    cout_new_line ();
  }

  //
  // testcase_iterator_restart () - iterator::restart () must put the iterator back to its pre-iteration state.
  //
  // Every caller of restart () - xcache_invalidate_entries (), xcache_invalidate_qcaches (),
  // fpcache_remove_by_class (), session_remove_expired_sessions () - runs the same shape: iterate until the
  // delete buffer fills, release the current entry, end the lock-free transaction, break, delete what was
  // collected, then restart and scan again from the beginning. An iterator that resumes where it stopped both
  // skips every entry it has already walked past and ends a transaction that is no longer started. And one that
  // unlocks the entry it stopped on releases it a second time, from whoever has locked it since.
  // xcache_cleanup () is the exception: it stops a pass early and restarts with the transaction still open.
  //
  template <typename Hash, typename Tran>
  static int
  iterator_restart_pass (const char *impl, Hash &hash, Tran tran_handle)
  {
    const unsigned int ENTRY_COUNT = 200;
    const size_t INTERRUPT_AFTER = 7;             // stands in for a full delete buffer

    cout_new_line ();
    std::cout << "test " << impl << "|iterator_restart [mutex = " << (g_edesc.using_mutex != 0) << "]";

    for (unsigned int i = 0; i < ENTRY_COUNT; i++)
      {
	my_key k = { i, i };
	my_entry *ent = hash.freelist_claim (tran_handle);
	test_common::custom_assert (ent != NULL);
	ent->m_key = k;
	if (!hash.insert_given (tran_handle, k, ent))
	  {
	    test_common::custom_assert (false);
	  }
	hash.unlock (tran_handle, ent);
      }

    typename Hash::iterator iter { tran_handle, hash };

    // walk part of the map, then interrupt exactly the way the callers do
    size_t walked = 0;
    my_entry *ent = NULL;
    while (walked < INTERRUPT_AFTER)
      {
	ent = iter.iterate ();
	if (ent == NULL)
	  {
	    break;
	  }
	++walked;
      }
    test_common::custom_assert (ent != NULL);    // ENTRY_COUNT is well above INTERRUPT_AFTER
    my_entry *stopped_on = ent;
    if (g_edesc.using_mutex)
      {
	// release the entry mutex iterate () left locked
	hash.unlock (tran_handle, ent);
      }
    hash.end_tran (tran_handle);

    bool released_foreign_lock = false;
    if (g_edesc.using_mutex)
      {
	// the entry's next holder; restart () must leave its lock alone
	pthread_mutex_lock (&stopped_on->m_mutex);
	iter.restart ();
	released_foreign_lock = pthread_mutex_trylock (&stopped_on->m_mutex) == 0;
	pthread_mutex_unlock (&stopped_on->m_mutex);
      }
    else
      {
	iter.restart ();
      }

    // a restart that restarts sees the whole map again
    size_t second_pass = 0;
    for (ent = iter.iterate (); ent != NULL; ent = iter.iterate ())
      {
	++second_pass;
      }

    int err = 0;
    if (released_foreign_lock)
      {
	cout_new_line ();
	std::cout << "FAILED: restart () unlocked an entry the caller had already released";
	err = 1;
      }
    if (second_pass != ENTRY_COUNT)
      {
	cout_new_line ();
	std::cout << "FAILED: second pass saw " << second_pass << " of " << ENTRY_COUNT << " entries";
	err = 1;
      }
    return err;
  }

  static int
  testcase_iterator_restart ()
  {
    const size_t HASH_SIZE = 16;                  // small, so each bucket holds several entries
    int err = 0;

    {
      tran::system transys { 1, test_lf_heap_id () };
      tran::index tran_index = transys.assign_index ();
      my_hashmap hash;
      init_hashmap (transys, HASH_SIZE, hash);
      err = err | iterator_restart_pass ("lockfree::hashmap", hash, tran_index);
      hash.destroy ();
      transys.free_index (tran_index);
    }
    {
      lf_tran_system transys;
      test_lf_tran_system_init (&transys, 1);
      lf_tran_entry *tran_entry = lf_tran_request_entry (&transys);
      my_lf_hash_table hash;
      init_lf_hash_table (transys, (int) HASH_SIZE, hash);
      err = err | iterator_restart_pass ("lf_hash_table", hash, tran_entry);
      hash.destroy ();
      lf_tran_return_entry (tran_entry);
      lf_tran_system_destroy (&transys);
    }
    return err;
  }

  int
  test_hashmap_functional (bool short_version)
  {
    int err = 0;

    set_entry_mutex_mode (MUTEX_OFF);
    err = err | testcase_iterator_restart ();
    set_entry_mutex_mode (MUTEX_ON);
    err = err | testcase_iterator_restart ();

    test_hashmap_functional_internal (MUTEX_OFF, short_version);
    test_hashmap_functional_internal (MUTEX_ON, short_version);

    if (g_total_consistency_errors != 0)
      {
	cout_new_line ();
	std::cout << "FAILED: " << g_total_consistency_errors.load ()
		  << " held entries changed identity while a thread was holding them";
	cout_new_line ();
	err = 1;
      }

    return err;
  }

  static void
  test_hashmap_performance_internal (bool mutex_on_or_off)
  {
    set_entry_mutex_mode (mutex_on_or_off);

    test_type tt = test_type::TEST_PERFORMANCE;
    my_hashmap_tester hm_tester { tt };
    my_lf_hash_table_tester lfht_tester { tt };

    cout_new_line ();
    std::cout << "Start performance testing lock-free hashmap/hash table with mutex " << mutex_on_or_off;
    increment_tab_indent ();

    lfht_tester.run_test ("testcase_find_insdel_iter_clear=1M,30k,5k,1,1",
			  &my_lf_hash_table_tester::testcase_find_insdel_iter_clear, 1000000, 30000, 5000, 1, 1);
    hm_tester.run_test ("testcase_find_insdel_iter_clear=1M,30k,5k,1,1",
			&my_hashmap_tester::testcase_find_insdel_iter_clear, 1000000, 30000, 5000, 1, 1);

    decrement_tab_indent ();
    cout_new_line ();
  }

  int
  test_hashmap_performance ()
  {
    test_hashmap_performance_internal (false);
    test_hashmap_performance_internal (true);

    return 0;
  }

  static int
  copy_my_key (void *src, void *dest)
  {
    * (my_key *) dest = * (my_key *) src;
    return 0;
  }

  static int
  compare_my_key (void *key1, void *key2)
  {
    my_key *a = (my_key *) key1;
    my_key *b = (my_key *) key2;

    return (a->m_1 != b->m_1) || (a->m_2 != b->m_2) ? 1 : 0;
  }

  static unsigned int
  hash_my_key (void *key, int hash_size)
  {
    unsigned int size = (unsigned int) hash_size;
    return ((my_key *) key)->m_1 % hash_size;
  }

  static void
  keygen_no_conflict (my_key &k, size_t hash_size, size_t nops, xorshift_rng &rd)
  {
    k.m_1 = rd () % ((unsigned int) hash_size + 1);
    k.m_2 = rd ();
  }

  static void
  keygen_avg_conflict (my_key &k, size_t hash_size, size_t nops, xorshift_rng &rd)
  {
    k.m_1 = rd () % hash_size;
    size_t bucket_size = std::max ((size_t ) 2, (nops / hash_size) * 5);
    k.m_2 = rd () % bucket_size;
  }

  static void
  keygen_high_conflict (my_key &k, size_t hash_size, size_t nops, xorshift_rng &rd)
  {
    k.m_1 = rd () % hash_size;
    size_t bucket_size = std::max ((size_t ) 2, (nops / hash_size));
    k.m_2 = rd () % bucket_size;
  }

  static void *
  alloc_my_entry ()
  {
    return (void *) new my_entry ();
  }

  static int
  free_my_entry (void *p)
  {
    my_entry *e = (my_entry *) p;
    delete e;
    return 0;
  }

  static int
  init_my_entry (void *p)
  {
    my_entry *e = (my_entry *) p;
    test_common::custom_assert (!e->m_init);
    e->m_init = true;
    e->m_magic = MY_ENTRY_MAGIC_CLAIMED;
    return 0;
  }

  static int
  uninit_my_entry (void *p)
  {
    my_entry *e = (my_entry *) p;
    test_common::custom_assert (e->m_init);
    e->m_init = false;
    e->m_magic = MY_ENTRY_MAGIC_FREE;
    return 0;
  }

  static void
  init_lf_hash_table (lf_tran_system &transys, int hash_size, my_lf_hash_table &hash)
  {
    const int error_code = hash.init (transys, hash_size, 100, 100, g_edesc);
    test_common::custom_assert (error_code == NO_ERROR);
  }

  static void
  init_hashmap (tran::system &transys, size_t hash_size, my_hashmap &hash)
  {
    const int error_code = hash.init (transys, hash_size, 100, 100, g_edesc);
    test_common::custom_assert (error_code == NO_ERROR);
  }
} // namespace test_lockfree
