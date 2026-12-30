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

#include "lockfree_transaction_table.hpp"

#include "lockfree_bitmap.hpp"
#include "lockfree_transaction_descriptor.hpp"
#include "lockfree_transaction_system.hpp"
#include "memory_private_allocator.hpp"

#include <cassert>
#include <new>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace lockfree
{
  namespace tran
  {
    //
    // table
    //
    table::table (system &sys, reclaimable_owner &owner, std::uintptr_t heap_id)
      : m_sys (sys)
      , m_heap_id ((heap_id != 0) ? heap_id : sys.get_heap_id ())
#if defined (SERVER_MODE)
      , m_all (cubmem::alloc_new_array<descriptor> ((HL_HEAPID) m_heap_id, m_sys.get_max_transaction_count ()))
#else
      , m_all (new descriptor[m_sys.get_max_transaction_count ()] ())
#endif
      , m_global_tranid { 0 }
      , m_min_active_tranid { 0 }
      , m_owner (owner)
    {
      if (m_all == NULL)
	{
	  // SERVER_MODE's new answers NULL (memory_wrapper.hpp); throw as SA_MODE's does, for callers catching it
	  throw std::bad_alloc ();
	}
      for (size_t i = 0; i < m_sys.get_max_transaction_count (); i++)
	{
	  m_all[i].set_table (*this);
	}
    }

    reclaimable_owner &
    table::get_reclaimable_owner () const
    {
      return m_owner;
    }

    table::~table ()
    {
#if defined (SERVER_MODE)
      cubmem::alloc_delete_array ((HL_HEAPID) m_heap_id, m_all);
#else
      delete [] m_all;
#endif
    }

    descriptor &
    table::get_descriptor (const index &tran_index)
    {
      assert (tran_index <= m_sys.get_max_transaction_count ());
      return m_all[tran_index];
    }

    void
    table::start_tran (const index &tran_index)
    {
      get_descriptor (tran_index).start_tran ();
    }

    void
    table::end_tran (const index &tran_index)
    {
      get_descriptor (tran_index).end_tran ();
    }

    id
    table::get_new_global_tranid ()
    {
      return ++m_global_tranid;
    }

    void
    table::refresh_min_active_tranid_if_due (id assigned_tranid)
    {
      // called once the caller has published its id, never before - see the header.
      if (assigned_tranid % MATI_REFRESH_INTERVAL == 0)
	{
	  compute_min_active_tranid ();
	}
    }

    id
    table::get_current_global_tranid () const
    {
      return m_global_tranid;
    }

    id
    table::compute_min_active_tranid ()
    {
      // note: all transactions are actually claimed from boot. this code is optimized for this case. if we ever
      //       change how transactions are requested, this must be updated too
      id minvalue = INVALID_TRANID;  // nothing is bigger than INVALID_TRANID
      for (size_t it = 0; it < m_sys.get_max_transaction_count (); it++)
	{
	  id tranid = m_all[it].get_transaction_id ();
	  if (minvalue > tranid)
	    {
	      minvalue = tranid;
	    }
	}
      m_min_active_tranid.store (minvalue);
      return minvalue;
    }

    id
    table::get_min_active_tranid () const
    {
      return m_min_active_tranid;
    }

    id
    table::refresh_min_active_tranid ()
    {
      /* This scan's value, not the shared member: a concurrent compute () can publish an older scan's
       * INVALID_TRANID over it, and that sentinel authorizes reclaiming the whole retired list. */
      return compute_min_active_tranid ();
    }

    size_t
    table::get_total_retire_count () const
    {
      size_t total = 0;
      for (size_t idx = 0; idx < m_sys.get_max_transaction_count (); idx++)
	{
	  total += m_all[idx].get_total_retire_count ();
	}
      return total;
    }

    size_t
    table::get_total_reclaim_count () const
    {
      size_t total = 0;
      for (size_t idx = 0; idx < m_sys.get_max_transaction_count (); idx++)
	{
	  total += m_all[idx].get_total_reclaim_count ();
	}
      return total;
    }

    size_t
    table::get_current_retire_count () const
    {
      size_t total = 0;
      for (size_t idx = 0; idx < m_sys.get_max_transaction_count (); idx++)
	{
	  total += m_all[idx].get_current_retire_count ();
	}
      return total;
    }
  } // namespace tran
} // namespace lockfree
