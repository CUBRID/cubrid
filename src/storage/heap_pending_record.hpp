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

// heap_pending_record - a compact record and its retained OOS values

#ifndef _HEAP_PENDING_RECORD_HPP_
#define _HEAP_PENDING_RECORD_HPP_

#include "oid.h"
#include "oos_file.hpp"
#include "oos_small_vector.hpp"
#include "record_descriptor.hpp"
#include "memory_segment.h"
#include "memory_private_allocator.hpp"
#include "thread_compat.hpp"

#include <cstddef>
#include <vector>

// RECDES views borrow this owner's record and payload allocations. Moving the
// owner preserves those allocations; readers must finish before its destruction.
class heap_pending_record
{
  public:
    heap_pending_record ();
    explicit heap_pending_record (THREAD_ENTRY *thread_p);
    ~heap_pending_record ();
    heap_pending_record (heap_pending_record &&other) noexcept;
    heap_pending_record (const heap_pending_record &) = delete;
    heap_pending_record &operator= (const heap_pending_record &) = delete;

    record_descriptor &record ()
    {
      return m_record;
    }
    const RECDES &get_recdes () const
    {
      return m_record.get_recdes ();
    }
    std::size_t retained_bytes () const
    {
      return m_record.get_recdes ().area_size + m_bytes + m_values.heap_capacity_bytes ();
    }
    bool has_scratch () const noexcept
    {
      return m_scratch_owner != nullptr;
    }
    void reserve_payload_scratch (std::size_t total_bytes) noexcept;
    char *try_alloc_payload (std::size_t size) noexcept;
    int retain (oos_buffer value, int &index, bool heap_owned = true);
    oos_buffer resolve (const RECDES &record, std::size_t index, std::size_t length) const;
    bool owns (const RECDES &record) const;
    bool is_prepared () const
    {
      return m_state == state::prepared;
    }
    bool is_finalized () const
    {
      return m_state == state::finalized;
    }
    void mark_prepared ()
    {
      m_state = state::prepared;
    }
    void finish (bool success)
    {
      m_state = success ? state::finalized : state::failed;
      if (success)
	{
	  m_record.set_type (REC_HOME);
	}
    }
    // The record reuses stubs of an older version of a row, read through class_oid's attr_info. They name chains of
    // class_oid's OOS file when the record goes to class_oid; for any other destination, finalization copies the
    // values. ODKU on a partitioned table records the root, which owns no OOS file.
    void set_reused_stubs_class (const OID &class_oid)
    {
      m_reused_stubs_class = class_oid;
    }
    bool reuses_stubs_of (const OID &class_oid) const
    {
      return OID_EQ (&m_reused_stubs_class, &class_oid);
    }
    // An internal LOB column whose stub the record reuses (its chain is written at preparation, so a stub alone
    // does not tell reused from new).
    void add_reused_lob_attr (int attrid)
    {
      m_reused_lob_attrs.push_back (attrid);
    }
    bool reuses_lob_attr (int attrid) const
    {
      for (int reused : m_reused_lob_attrs)
	{
	  if (reused == attrid)
	    {
	      return true;
	    }
	}
      return false;
    }
    bool reuses_stubs () const
    {
      return !OID_ISNULL (&m_reused_stubs_class);
    }
    // A partitioned table's row writes its internal LOB values again: the row can move to a partition whose LOB
    // file must hold the chain, and a replica rebuilds only a chain it is sent.
    void set_lob_stubs_not_reusable ()
    {
      m_lob_stubs_not_reusable = true;
    }
    bool lob_stubs_reusable () const
    {
      return !m_lob_stubs_not_reusable;
    }
    // A partitioned table's INSERT lays the row out with the root's attr_info, so its BFILE/CFILE files go to the
    // root's LOB directory, which partition DDL does not remove. Its internal LOB chains go to the partition the row
    // is routed to. ODKU also comes with the root's attr_info: its chains go to the partition that holds the row.
    void set_internal_lob_class (const OID &class_oid)
    {
      m_internal_lob_class = class_oid;
    }
    // The class whose internal LOB file takes the chains the record writes: the one set above, else attr_class.
    const OID *internal_lob_class (const OID *attr_class) const
    {
      return OID_ISNULL (&m_internal_lob_class) ? attr_class : &m_internal_lob_class;
    }

  private:
    struct retained_value
    {
      oos_buffer buffer;
      bool heap_owned;
    };

    record_descriptor m_record;
    oos_small_vector<retained_value, 4> m_values;
    OID m_reused_stubs_class = OID_INITIALIZER;
    OID m_internal_lob_class = OID_INITIALIZER;
    cubmem::vector<int> m_reused_lob_attrs { shmem_heap_id_unlimited (SHMEM_ID_OOS_BESTSPACE) };
    bool m_lob_stubs_not_reusable = false;
    THREAD_ENTRY *m_scratch_owner = nullptr;
    std::size_t m_payload_used = 0;
    std::size_t m_bytes = 0;
    enum class state { empty, prepared, finalized, failed };
    state m_state = state::empty;
};

#endif // _HEAP_PENDING_RECORD_HPP_
