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

#ifndef _LOCKFREE_FREELIST_HPP_
#define _LOCKFREE_FREELIST_HPP_

#include "lockfree_transaction_def.hpp"
#include "lockfree_transaction_descriptor.hpp"
#include "lockfree_transaction_reclaimable.hpp"
#include "lockfree_transaction_system.hpp"
#include "lockfree_transaction_table.hpp"
#if defined (SERVER_MODE)
#include "memory_private_allocator.hpp"
#endif

#include <atomic>
#include <cstddef>
#include <limits>
#include <new>

namespace lockfree
{
  namespace tran
  {
    class system;
  }
}

namespace lockfree
{
  // What to do with an entry as its node is reclaimed, as a policy rather than a virtual.
  //
  // It has to be a member, not an override. Destroying the freelist destroys its transaction table, whose
  // descriptors reclaim whatever they still hold - and that runs from ~freelist ()'s body, where a derived
  // class's override is already gone but a member is still alive. A virtual here silently skipped the hook at
  // every teardown. A member cannot.
  template <class T>
  struct no_node_reclaim
  {
    void operator() (T &) const {}
  };

  template <class T, class R = no_node_reclaim<T>>
  class freelist : public tran::reclaimable_owner
  {
    public:
      class free_node;

      // tran::reclaimable_owner - the single vtable behind node reclamation. Every node retired into this
      // freelist's tran::table comes back here, so the nodes need carry no dispatch of their own.
      void reclaim_run (tran::reclaimable_node *head, tran::reclaimable_node *tail, size_t count) final override;



      freelist () = delete;
      freelist (tran::system &transys, size_t block_size, size_t initial_block_count = 1, R reclaim = R (),
		std::uintptr_t heap_id = 0);
      ~freelist ();

      free_node *claim (tran::descriptor &tdes);
      free_node *claim (tran::index tran_index);                // claim a free node
      // note: on success the transaction will remain started! on failure it is ended again if this call is what
      //       started it, as lf_freelist_claim () does.

      void retire (tran::descriptor &tdes, free_node &node);
      void retire (tran::index tran_index, free_node &node);

      void set_max_alloc_count (size_t max_alloc_count);

      size_t get_alloc_count () const;
      size_t get_available_count () const;
      size_t get_retired_count () const;
      size_t get_claimed_count () const;

      tran::system &get_transaction_system ();
      tran::table &get_transaction_table ();

    private:
      tran::system &m_transys;
      std::uintptr_t m_heap_id;
      tran::table *m_trantable;
      R m_node_reclaim;                               // see no_node_reclaim above: a member, never a virtual

      size_t m_block_size;

      // the list head every claim () and reclaim_run () CASes, on a cache line of its own: sharing one with the
      // counters below is measurable on the claim/retire mix at 64 threads
      alignas (64) std::atomic<free_node *> m_available_list;

      // statistics:
      alignas (64) std::atomic<size_t> m_available_count;
      std::atomic<size_t> m_alloc_count;
      // above this, reclaim frees instead of recycling - edesc->max_alloc_cnt (CBRD-24474). uncapped by default.
      std::atomic<size_t> m_max_alloc_count;
      std::atomic<size_t> m_retired_count;

      bool alloc_block ();

      size_t alloc_list (free_node *&head, free_node *&tail);
      size_t dealloc_list (free_node *head);

      free_node *pop_from_available ();
      void push_to_list (free_node &head, free_node &tail, std::atomic<free_node *> &dest);

      void clear_free_nodes ();                    // not thread safe!
      void final_sanity_checks () const;
      void check_my_pointer (free_node *node);
  };

  template <class T, class R>
  class freelist<T, R>::free_node : public tran::reclaimable_node
  {
    public:
      free_node ();
      ~free_node () = default;

      T &get_data ();

    private:
      friend freelist;

      void set_freelist_next (free_node *next);
      void reset_freelist_next (void);
      free_node *get_freelist_next ();

      // no owner pointer: the freelist that reclaims this node is reached from the descriptor's table,
      // once per run rather than once per node.
      T m_t;
  };
} // namespace lockfree

//
// implementation
//
#include <cassert>

namespace lockfree
{
  //
  // freelist
  //
  template <class T, class R>
  freelist<T, R>::freelist (tran::system &transys, size_t block_size, size_t initial_block_count, R reclaim,
			    std::uintptr_t heap_id)
    : m_transys (transys)
    , m_heap_id ((heap_id != 0) ? heap_id : transys.get_heap_id ())
#if defined (SERVER_MODE)
    , m_trantable (cubmem::alloc_new<tran::table> ((HL_HEAPID) m_heap_id, transys, *this, m_heap_id))
#else
    , m_trantable (new tran::table (transys, *this))
#endif
    , m_node_reclaim (reclaim)
    , m_block_size (block_size)
    , m_available_list { NULL }
    , m_available_count { 0 }
    , m_alloc_count { 0 }
    , m_max_alloc_count { std::numeric_limits<size_t>::max () }
    , m_retired_count { 0 }
  {
    assert (m_block_size > 0);
    if (m_trantable == NULL)
      {
	throw std::bad_alloc ();
      }

    // initial_block_count blocks of block_size, as lf_freelist_init () allocates; lock_dump_resource () prints the
    // count, so any other number changes cubrid lockdb. hashmap::init () reports a shortfall, as lf_freelist_init ()
    // does.
    for (size_t i = 0; i < initial_block_count; i++)
      {
	if (!alloc_block ())
	  {
	    break;
	  }
      }
  }

  template <class T, class R>
  bool
  freelist<T, R>::alloc_block ()
  {
    free_node *new_head = NULL;
    free_node *new_tail = NULL;
    size_t allocated = alloc_list (new_head, new_tail);
    if (allocated == 0)
      {
	return false;
      }

    // a short block is still usable
    m_available_count += allocated;
    push_to_list (*new_head, *new_tail, m_available_list);
    return true;
  }

  template <class T, class R>
  size_t
  freelist<T, R>::alloc_list (free_node *&head, free_node *&tail)
  {
    head = tail = NULL;
    free_node *node;
    size_t allocated = 0;
    if (m_trantable == NULL)
      {
	return 0;
      }
    for (size_t i = 0; i < m_block_size; i++)
      {
	// nothrow, and checked: lf_freelist_alloc_block () reported ER_OUT_OF_VIRTUAL_MEMORY and let the caller
	// fail the statement. throwing from here would unwind through a started lock-free transaction that
	// nothing ends, pinning the minimum active id and stopping reclamation for this table for good.
#if defined (SERVER_MODE)
	node = cubmem::alloc_new<free_node> ((HL_HEAPID) m_heap_id);
#else
	node = new (std::nothrow) free_node ();
#endif
	if (node == NULL)
	  {
	    break;
	  }
	if (tail == NULL)
	  {
	    tail = node;
	  }
	node->set_freelist_next (head);
	head = node;
	++allocated;
      }
    m_alloc_count += allocated;
    return allocated;
  }

  template <class T, class R>
  size_t
  freelist<T, R>::dealloc_list (free_node *head)
  {
    // free all; returns how many, so a caller undoing a partial allocation can correct m_alloc_count
    size_t count = 0;
    free_node *save_next = NULL;
    for (free_node *node = head; node != NULL; node = save_next)
      {
	save_next = node->get_freelist_next ();
#if defined (SERVER_MODE)
	cubmem::alloc_delete ((HL_HEAPID) m_heap_id, node);
#else
	delete node;
#endif
	++count;
      }
    return count;
  }

  template <class T, class R>
  freelist<T, R>::~freelist ()
  {
    // Safe from ~freelist ()'s body: reclamation reaches the entry through m_node_reclaim, a member, which
    // outlives this body. It used to reach it through a virtual, and a derived override was already gone.
#if defined (SERVER_MODE)
    cubmem::alloc_delete ((HL_HEAPID) m_heap_id, m_trantable);
#else
    delete m_trantable;
#endif
    m_trantable = NULL;
    clear_free_nodes ();
  }

  template <class T, class R>
  void
  freelist<T, R>::clear_free_nodes ()
  {
    final_sanity_checks ();

    dealloc_list (m_available_list.load ());
    m_available_list = NULL;

    m_available_count = m_alloc_count = 0;
  }

  template<class T, class R>
  typename freelist<T, R>::free_node *
  freelist<T, R>::claim (tran::index tran_index)
  {
    return claim (m_trantable->get_descriptor (tran_index));
  }

  template<class T, class R>
  typename freelist<T, R>::free_node *
  freelist<T, R>::claim (tran::descriptor &tdes)
  {
    const bool is_local_tran = !tdes.is_tran_started ();
    tdes.start_tran ();
    tdes.reclaim_retired_list ();

    // allocate only when the available list is empty, as lf_freelist_claim () does. threads that find it empty
    // together may each add a block, as lf_freelist_claim () also allows.
    free_node *node = pop_from_available ();
    while (node == NULL)
      {
	if (!alloc_block ())
	  {
	    // out of memory. legacy lf_freelist_claim () answered NULL here and its callers - xcache_insert ()
	    // among them - already expect that. It also ended the transaction it had opened: a descriptor left
	    // holding a published id pins the table's minimum active id and stops reclamation for this table for
	    // the life of the process.
	    if (is_local_tran)
	      {
		tdes.end_tran ();
	      }
	    return NULL;
	  }
	node = pop_from_available ();
      }

    assert (m_available_count > 0);
    m_available_count--;
    check_my_pointer (node);

    return node;
  }

  template<class T, class R>
  typename freelist<T, R>::free_node *
  freelist<T, R>::pop_from_available ()
  {
    free_node *rhead = NULL;
    free_node *rhead_copy = NULL;
    free_node *next;
    do
      {
	rhead = m_available_list;
	if (rhead == NULL)
	  {
	    return NULL;
	  }
	next = rhead->get_freelist_next ();
	rhead_copy = rhead;
	// todo: this is a dangerous preemption point; if I am preempted here, and thread 2 comes and does:
	//   - second thread gets same rhead and successfully moves m_available_list to next
	//   - third thread gets next and successfully moves m_available_list to next->next
	//   - second thread retires rhead. m_available_list becomes rhead and its next becomes next->next
	//   - I wake up, compare exchange m_available_list successfully because it is rhead again, but next will
	//     become the item third thread already claimed.
      }
    while (!m_available_list.compare_exchange_weak (rhead_copy, next));

    rhead->reset_freelist_next ();
    return rhead;
  }

  template<class T, class R>
  void
  freelist<T, R>::retire (tran::index tran_index, free_node &node)
  {
    retire (m_trantable->get_descriptor (tran_index), node);
  }

  template<class T, class R>
  void
  freelist<T, R>::retire (tran::descriptor &tdes, free_node &node)
  {
    assert (node.get_freelist_next () == NULL);
    // The node is about to join this descriptor's retired list, and reclaim_run () will later splice that
    // whole run onto m_available_list in one CAS on the strength of every node in it being ours. Since the
    // node no longer carries its owner, the check is on the descriptor: it must be one of our table's, which
    // is the same statement one level up. Retiring into a foreign table hands our nodes to another freelist,
    // which then serves them as its own T - reuse of live memory, and silent.
    assert (tdes.get_table () == m_trantable);
    ++m_retired_count;
    check_my_pointer (&node);
    tdes.retire_node (node);
  }

  template<class T, class R>
  void
  freelist<T, R>::push_to_list (free_node &head, free_node &tail, std::atomic<free_node *> &dest)
  {
    free_node *rhead;
    assert (tail.get_freelist_next () == NULL);

    do
      {
	rhead = dest;
	tail.set_freelist_next (rhead);
      }
    while (!dest.compare_exchange_weak (rhead, &head));
  }

  template<class T, class R>
  void
  freelist<T, R>::set_max_alloc_count (size_t max_alloc_count)
  {
    m_max_alloc_count = max_alloc_count;
  }

  template<class T, class R>
  size_t
  freelist<T, R>::get_alloc_count () const
  {
    return m_alloc_count;
  }

  template<class T, class R>
  size_t
  freelist<T, R>::get_available_count () const
  {
    return m_available_count;
  }

  template<class T, class R>
  size_t
  freelist<T, R>::get_retired_count () const
  {
    return m_retired_count;
  }

  template<class T, class R>
  size_t
  freelist<T, R>::get_claimed_count () const
  {
    size_t alloc_count = m_alloc_count;
    size_t unused_count = m_available_count + m_retired_count;
    if (alloc_count > unused_count)
      {
	return alloc_count - unused_count;
      }
    else
      {
	return 0;
      }
  }

  template<class T, class R>
  tran::system &
  freelist<T, R>::get_transaction_system ()
  {
    return m_transys;
  }

  template<class T, class R>
  tran::table &
  freelist<T, R>::get_transaction_table ()
  {
    return *m_trantable;
  }

  template<class T, class R>
  void
  freelist<T, R>::final_sanity_checks () const
  {
#if !defined (NDEBUG)
    assert (m_available_count == m_alloc_count);

    size_t list_count = 0;
    for (free_node *iter = m_available_list; iter != NULL; iter = iter->get_freelist_next ())
      {
	++list_count;
      }
    assert (list_count == m_available_count);
#endif // DEBUG
  }

  template<class T, class R>
  void
  freelist<T, R>::check_my_pointer (free_node *node)
  {
    // the node no longer carries its owner; ownership is a property of the tran::table it retires into
    assert (node != NULL);
    (void) node;
  }

  //
  // freelist::handle
  //
  template<class T, class R>
  freelist<T, R>::free_node::free_node ()
    : tran::reclaimable_node ()
    , m_t {}
  {
  }

  template<class T, class R>
  void
  freelist<T, R>::free_node::set_freelist_next (free_node *next)
  {
    m_retired_next = next;
  }

  template<class T, class R>
  void
  freelist<T, R>::free_node::reset_freelist_next ()
  {
    m_retired_next = NULL;
  }

  template<class T, class R>
  typename freelist<T, R>::free_node *
  freelist<T, R>::free_node::get_freelist_next ()
  {
    return static_cast<free_node *> (m_retired_next);
  }

  template<class T, class R>
  void
  freelist<T, R>::reclaim_run (tran::reclaimable_node *head, tran::reclaimable_node *tail, size_t count)
  {
    // splicing is sound because every node in a descriptor's retired list belongs to this freelist: each
    // freelist builds its own tran::table, so nothing else can retire into its descriptors.
    free_node *run_head = NULL;
    free_node *run_tail = NULL;
    size_t reusable = 0;
    size_t freed = 0;
    size_t alloc_now = m_alloc_count.load ();
    free_node *save_next = NULL;

    for (free_node *node = static_cast<free_node *> (head); node != NULL; node = save_next)
      {
	save_next = (node == static_cast<free_node *> (tail)) ? NULL : node->get_freelist_next ();
	m_node_reclaim (node->m_t);
	node->reset_freelist_next ();

	if (alloc_now > m_max_alloc_count)
	  {
	    // over the cap: free rather than recycle, as lf_freelist_transport () does. only nodes older than
	    // the minimum active transaction reach here, so the node is already unreachable.
	    delete node;
	    --alloc_now;
	    ++freed;
	    continue;
	  }

	// prepend: the first node kept becomes the tail, already NULL-linked
	if (run_tail == NULL)
	  {
	    run_tail = node;
	  }
	node->set_freelist_next (run_head);
	run_head = node;
	++reusable;
      }

    // count is what the caller says was retired; reusable + freed is what this walk actually reached. They
    // agree on every path today, and if they ever stop, the counter is the thing that drifts silently.
    assert (reusable + freed == count || count == 0);
    m_retired_count -= count;
    if (freed != 0)
      {
	m_alloc_count -= freed;
      }
    if (run_head != NULL)
      {
	// the whole run joins with one CAS and one counter update
	m_available_count += reusable;
	push_to_list (*run_head, *run_tail, m_available_list);
      }
  }

  template<class T, class R>
  T &
  freelist<T, R>::free_node::get_data ()
  {
    return m_t;
  }
} // namespace lockfree

#endif // !_LOCKFREE_FREELIST_HPP_
