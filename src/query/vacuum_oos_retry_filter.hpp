/*
 *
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
 * vacuum_oos_retry_filter.hpp - Per-block deferred heap VFID filter for interrupted vacuum log blocks
 *
 *   When a log block is deferred solely because OOS VFID lookup or OOS chain reclaim failed for one or more heaps
 *   (ER_VACUUM_OOS_LOOKUP_DEFERRED or ER_VACUUM_OOS_RECLAIM_DEFERRED), B-tree vacuum, RVES_NOTIFY_VACUUM, and all
 *   non-deferred heaps in that block have already completed. Keeping the deferred heap VFIDs in memory lets later
 *   reruns of that block skip the already-completed work and retry only those deferred heaps (CBRD-28819).
 *
 *   The filter is purely in memory and never modifies vacuum data, WAL records, or disk formats. After a restart,
 *   or whenever tracking fails (OOM or cap exceeded), interrupted blocks safely fall back to full-block reruns.
 */

#ifndef _VACUUM_OOS_RETRY_FILTER_HPP_
#define _VACUUM_OOS_RETRY_FILTER_HPP_

#include "file_manager.h"
#include "oos_file.hpp"
#include "memory_segment.h"
#include "storage_common.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

class vacuum_oos_retry_filter
{
  public:
    using blockid_type = std::int64_t;	/* VACUUM_LOG_BLOCKID */
    using shared_vfid_vec = cubmem::vector<VFID>;

    static constexpr std::size_t MAX_TRACKED_BLOCKS = 4096;
    static constexpr std::size_t MAX_HEAPS_PER_BLOCK = 256;

    /* Returns true iff vfid is non-null and present in heaps. */
    static bool
    contains (const oos_vfid_vec &heaps, const VFID &vfid) noexcept
    {
      if (VFID_ISNULL (&vfid))
	{
	  return false;
	}
      for (const VFID &entry : heaps)
	{
	  if (VFID_EQ (&entry, &vfid))
	    {
	      return true;
	    }
	}
      return false;
    }

    /* Appends vfid to heaps if non-null, deduplicated, and within MAX_HEAPS_PER_BLOCK. */
    static bool
    add_heap (oos_vfid_vec &heaps, const VFID &vfid) noexcept
    {
      if (VFID_ISNULL (&vfid))
	{
	  return false;
	}
      if (contains (heaps, vfid))
	{
	  return true;
	}
      if (heaps.size () >= MAX_HEAPS_PER_BLOCK)
	{
	  return false;
	}
      try
	{
	  heaps.push_back (vfid);
	  return true;
	}
      catch (const std::bad_alloc &)
	{
	  return false;
	}
    }

    /* Copies the deferred heap list for blockid into out. Returns false when untracked or on OOM. */
    bool
    get_heaps (blockid_type blockid, oos_vfid_vec &out) const noexcept
    {
      out.clear ();
      std::lock_guard<std::mutex> lock (m_mutex);
      const auto it = m_blocks.find (blockid);
      if (it == m_blocks.end () || it->second.empty ())
	{
	  return false;
	}
      try
	{
	  out.assign (it->second.begin (), it->second.end ());
	  return true;
	}
      catch (const std::bad_alloc &)
	{
	  out.clear ();
	  return false;
	}
    }

    /* Records or narrows the deferred heap list for blockid. Invalid inputs keep existing state untouched. */
    void
    on_deferred (blockid_type blockid, oos_vfid_vec &&deferred_heaps) noexcept
    {
      if (deferred_heaps.empty () || deferred_heaps.size () > MAX_HEAPS_PER_BLOCK)
	{
	  return;
	}
      for (const VFID &vfid : deferred_heaps)
	{
	  if (VFID_ISNULL (&vfid))
	    {
	      return;
	    }
	}

      shared_vfid_vec copy (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));
      try
	{
	  copy.assign (deferred_heaps.begin (), deferred_heaps.end ());
	}
      catch (const std::bad_alloc &)
	{
	  return;
	}

      std::lock_guard<std::mutex> lock (m_mutex);
      auto it = m_blocks.lower_bound (blockid);
      if (it != m_blocks.end () && it->first == blockid)
	{
	  /* In-place replacement is noexcept even under memory pressure. */
	  it->second.swap (copy);
	  return;
	}
      if (m_blocks.size () >= MAX_TRACKED_BLOCKS)
	{
	  return;
	}
      try
	{
	  m_blocks.emplace_hint (it, blockid, std::move (copy));
	}
      catch (const std::bad_alloc &)
	{
	  /* Safe fallback: block stays untracked and reruns in full. */
	}
    }

    void
    on_vacuumed (blockid_type blockid) noexcept
    {
      std::lock_guard<std::mutex> lock (m_mutex);
      m_blocks.erase (blockid);
    }

    void
    clear () noexcept
    {
      std::lock_guard<std::mutex> lock (m_mutex);
      m_blocks.clear ();
    }

    std::size_t
    tracked_block_count () const noexcept
    {
      std::lock_guard<std::mutex> lock (m_mutex);
      return m_blocks.size ();
    }

  private:
    mutable std::mutex m_mutex;
    cubmem::map<blockid_type, shared_vfid_vec> m_blocks =
	    cubmem::map<blockid_type, shared_vfid_vec> (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));
};

#endif /* _VACUUM_OOS_RETRY_FILTER_HPP_ */
