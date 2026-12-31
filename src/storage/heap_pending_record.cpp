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

#include "config.h"

#include "heap_pending_record.hpp"

#include "error_code.h"
#include "error_manager.h"
#include "memory_alloc.h"
#include "storage_common.h"
#include "thread_entry.hpp"

#include <cassert>
#include <limits>
#include <new>
#include <utility>

#include "memory_segment.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace
{
  constexpr std::size_t PENDING_PAYLOAD_SCRATCH_INIT = 8 * 1024;
  constexpr std::size_t PENDING_PAYLOAD_SCRATCH_CAP = 64 * 1024;
}

heap_pending_record::heap_pending_record ()
  : m_record (cubmem::STANDARD_BLOCK_ALLOCATOR)
{
  m_record.set_external_buffer (nullptr, 0);
}

heap_pending_record::heap_pending_record (THREAD_ENTRY *thread_p)
  : m_record (cubmem::STANDARD_BLOCK_ALLOCATOR)
{
  if (thread_p != nullptr && !thread_p->m_pending_record_scratch.in_use)
    {
      auto &scratch = thread_p->m_pending_record_scratch;
      if (scratch.record_buf == nullptr)
	{
	  char *buf = (char *) shmem_alloc_unlimited (SHMEM_ID_THREAD_MGR, (std::size_t) IO_MAX_PAGE_SIZE);
	  if (buf != nullptr)
	    {
	      scratch.record_buf = buf;
	      scratch.record_cap = (std::size_t) IO_MAX_PAGE_SIZE;
	    }
	}
      if (scratch.record_buf != nullptr)
	{
	  scratch.in_use = true;
	  m_scratch_owner = thread_p;
	  m_record.set_external_buffer (scratch.record_buf, scratch.record_cap);
	  return;
	}
    }
  m_record.set_external_buffer (nullptr, 0);
}

heap_pending_record::heap_pending_record (heap_pending_record &&other) noexcept
  : m_record (std::move (other.m_record))
  , m_values (std::move (other.m_values))
  , m_reused_stubs_class (other.m_reused_stubs_class)
  , m_internal_lob_class (other.m_internal_lob_class)
  , m_scratch_owner (other.m_scratch_owner)
  , m_payload_used (other.m_payload_used)
  , m_bytes (other.m_bytes)
  , m_state (other.m_state)
{
  m_reused_lob_attrs.swap (other.m_reused_lob_attrs);
  other.m_scratch_owner = nullptr;
  other.m_payload_used = 0;
  other.m_bytes = 0;
  other.m_state = state::empty;
}

heap_pending_record::~heap_pending_record ()
{
  for (auto &entry : m_values)
    {
      if (entry.heap_owned)
	{
#if defined (SERVER_MODE)
	  char *data = entry.buffer.data ();
	  db_private_free_and_init (m_scratch_owner, data);
#else
	  char *data = entry.buffer.data ();
	  free_and_init (data);
#endif
	}
    }
  if (m_scratch_owner != nullptr)
    {
      assert (m_scratch_owner->m_pending_record_scratch.in_use);
      m_scratch_owner->m_pending_record_scratch.in_use = false;
      m_scratch_owner = nullptr;
    }
}

void
heap_pending_record::reserve_payload_scratch (std::size_t total_bytes) noexcept
{
  if (m_scratch_owner == nullptr || m_payload_used != 0 || total_bytes == 0)
    {
      return;
    }

  if (total_bytes > PENDING_PAYLOAD_SCRATCH_CAP)
    {
      total_bytes = PENDING_PAYLOAD_SCRATCH_CAP;
    }

  std::size_t aligned = DB_ALIGN (total_bytes, MAX_ALIGNMENT);
  if (aligned > PENDING_PAYLOAD_SCRATCH_CAP)
    {
      aligned = PENDING_PAYLOAD_SCRATCH_CAP;
    }

  auto &scratch = m_scratch_owner->m_pending_record_scratch;
  if (aligned <= scratch.payload_cap)
    {
      return;
    }

  std::size_t target = (scratch.payload_cap > 0) ? scratch.payload_cap : PENDING_PAYLOAD_SCRATCH_INIT;
  while (target < aligned && target < PENDING_PAYLOAD_SCRATCH_CAP)
    {
      target *= 2;
    }
  if (target > PENDING_PAYLOAD_SCRATCH_CAP)
    {
      target = PENDING_PAYLOAD_SCRATCH_CAP;
    }

  char *new_buf = (char *) shmem_realloc_unlimited (SHMEM_ID_THREAD_MGR, scratch.payload_buf, target);
  if (new_buf != nullptr)
    {
      scratch.payload_buf = new_buf;
      scratch.payload_cap = target;
    }
}

char *
heap_pending_record::try_alloc_payload (std::size_t size) noexcept
{
  if (m_scratch_owner == nullptr || size == 0)
    {
      return nullptr;
    }

  const auto &scratch = m_scratch_owner->m_pending_record_scratch;
  if (scratch.payload_buf == nullptr || size > scratch.payload_cap)
    {
      return nullptr;
    }
  if (size > std::numeric_limits<std::size_t>::max () - (MAX_ALIGNMENT - 1))
    {
      return nullptr;
    }

  const std::size_t aligned = DB_ALIGN (size, MAX_ALIGNMENT);
  if (aligned > scratch.payload_cap || m_payload_used > scratch.payload_cap - aligned)
    {
      return nullptr;
    }

  char *ptr = scratch.payload_buf + m_payload_used;
  m_payload_used += aligned;
  return ptr;
}

int
heap_pending_record::retain (oos_buffer value, int &index, bool heap_owned)
{
  index = (int) m_values.size ();
  try
    {
      m_values.push_back ({ value, heap_owned });
    }
  catch (const std::bad_alloc &)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (retained_value));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  m_bytes += value.size ();
  return NO_ERROR;
}

bool
heap_pending_record::owns (const RECDES &record) const
{
  return record.data != nullptr && record.data == get_recdes ().data
	 && record.length > 0 && record.length <= get_recdes ().area_size;
}

oos_buffer
heap_pending_record::resolve (const RECDES &record, std::size_t index, std::size_t length) const
{
  if (!is_prepared () || !owns (record) || index >= m_values.size () || m_values[index].buffer.size () != length)
    {
      return { nullptr, 0 };
    }
  return m_values[index].buffer;
}
