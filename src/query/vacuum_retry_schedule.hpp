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

/*
 * vacuum_retry_schedule.hpp - When the vacuum master may run an interrupted log block again
 *
 *   A job that ends before its log block is vacuumed leaves the block in vacuum data for a later run. A failure that
 *   comes back at once (an allocation failure, a deferred OOS lookup) would otherwise run the block again about once
 *   a second for as long as it lasts (CBRD-28276). A block waits FIRST_WAIT after its first interrupted run, and
 *   twice as long after each further one in a row, up to MAX_WAIT.
 *
 *   Only the vacuum master uses the schedule, and it keeps it only in memory: a restart runs every interrupted block
 *   again without a wait, as before.
 */

#ifndef _VACUUM_RETRY_SCHEDULE_HPP_
#define _VACUUM_RETRY_SCHEDULE_HPP_

#include "memory_segment.h"
#include "memory_private_allocator.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <new>

class vacuum_retry_schedule
{
  public:
    using clock = std::chrono::steady_clock;
    using blockid_type = std::int64_t;	/* VACUUM_LOG_BLOCKID */

    static constexpr blockid_type NULL_BLOCKID = -1;	/* VACUUM_NULL_LOG_BLOCKID */
    static constexpr std::chrono::milliseconds FIRST_WAIT { 1000 };
    /* A shorter cap would rerun a block whose cause has not cleared more often, and each run processes the block again
     * and repeats any real latch wait. After the cause clears, the cap delays the block's completion (and the removal
     * of its log) by at most 5 minutes more; the outcome is the same, because the block stays in vacuum data. */
    static constexpr std::chrono::milliseconds MAX_WAIT { 300 * 1000 };
    /* A block that keeps failing at MAX_WAIT asks for an error line again on every 12th run, about once an hour. */
    static constexpr int RUNS_AT_MAX_WAIT_PER_ERROR_LINE = 12;

    /* What on_interrupted decided for the run that ended. */
    struct interruption
    {
      int runs;				/* interrupted runs of the block in a row, this one included */
      std::chrono::milliseconds wait;	/* before the next run may start */
      bool wait_grew;			/* the first interrupted run, or wait is longer than after the previous run */
      /* Log the run at the error level: when the wait grew, and at MAX_WAIT on the first run whose wait reached it and
       * every RUNS_AT_MAX_WAIT_PER_ERROR_LINE-th run after it (runs 10, 22, 34, ... of a failure that lasts). */
      bool log_as_error;
    };

    /* A run of blockid ended before the block was vacuumed. */
    interruption
    on_interrupted (blockid_type blockid, clock::time_point now) noexcept
    {
      try
	{
	  /* A block that has a state is updated in place: map::emplace can allocate the node before it finds the key,
	   * and a failed allocation would then leave the block marked running, never due again. */
	  auto it = m_blocks.lower_bound (blockid);
	  if (it == m_blocks.end () || it->first != blockid)
	    {
	      it = m_blocks.emplace_hint (it, blockid, block_state {});
	    }
	  block_state &state = it->second;
	  const std::chrono::milliseconds previous_wait = state.wait;

	  state.runs++;
	  state.wait = state.runs == 1 ? FIRST_WAIT : std::min (previous_wait * 2, MAX_WAIT);
	  state.next_run = now + state.wait;
	  state.running = false;
	  const bool wait_grew = state.wait != previous_wait;
	  bool error_line_due = false;
	  if (state.wait == MAX_WAIT)
	    {
	      error_line_due = state.runs_at_max_wait % RUNS_AT_MAX_WAIT_PER_ERROR_LINE == 0;
	      state.runs_at_max_wait++;
	    }
	  return { state.runs, state.wait, wait_grew, wait_grew || error_line_due };
	}
      catch (const std::bad_alloc &)
	{
	  /* Only a block without a state gets here. Wait FIRST_WAIT before the earliest such block runs again, as
	   * without a schedule. A later such block does not push back that wait. */
	  if (m_untracked_blockid == NULL_BLOCKID || blockid < m_untracked_blockid)
	    {
	      m_untracked_blockid = blockid;
	      m_untracked_next_run = now + FIRST_WAIT;
	    }
	  return { 1, FIRST_WAIT, true, true };
	}
    }

    /* A run of blockid vacuumed the block. Returns how many runs before it were interrupted in a row. */
    int
    on_vacuumed (blockid_type blockid) noexcept
    {
      forget_untracked_if (blockid);
      auto it = m_blocks.find (blockid);
      if (it == m_blocks.end ())
	{
	  return 0;
	}
      const int runs = it->second.runs;
      m_blocks.erase (it);
      return runs;
    }

    /* A run of blockid starts. The block is not due again until the run ends. */
    void
    on_started (blockid_type blockid) noexcept
    {
      forget_untracked_if (blockid);
      auto it = m_blocks.find (blockid);
      if (it != m_blocks.end ())
	{
	  it->second.running = true;
	}
    }

    /* Vacuum data no longer holds blocks before first_blockid. */
    void
    forget_before (blockid_type first_blockid) noexcept
    {
      m_blocks.erase (m_blocks.begin (), m_blocks.lower_bound (first_blockid));
      if (m_untracked_blockid < first_blockid)
	{
	  m_untracked_blockid = NULL_BLOCKID;
	}
    }

    /* Whether a run of blockid may start now. A block that was never interrupted is always due. */
    bool
    is_due (blockid_type blockid, clock::time_point now) const noexcept
    {
      if (blockid == m_untracked_blockid)
	{
	  return now >= m_untracked_next_run;
	}
      auto it = m_blocks.find (blockid);
      return it == m_blocks.end () || (!it->second.running && now >= it->second.next_run);
    }

    /* The earliest interrupted block whose wait is over, or NULL_BLOCKID. */
    blockid_type
    first_due (clock::time_point now) const noexcept
    {
      blockid_type first = NULL_BLOCKID;
      for (const auto &block : m_blocks)
	{
	  if (!block.second.running && now >= block.second.next_run)
	    {
	      first = block.first;
	      break;
	    }
	}
      if (m_untracked_blockid != NULL_BLOCKID && now >= m_untracked_next_run
	  && (first == NULL_BLOCKID || m_untracked_blockid < first))
	{
	  first = m_untracked_blockid;
	}
      return first;
    }

    bool
    empty () const noexcept
    {
      return m_blocks.empty () && m_untracked_blockid == NULL_BLOCKID;
    }

  private:
    struct block_state
    {
      int runs = 0;
      std::chrono::milliseconds wait { 0 };
      int runs_at_max_wait = 0;		/* interrupted runs in a row whose wait was MAX_WAIT */
      clock::time_point next_run {};
      bool running = false;
    };

    void
    forget_untracked_if (blockid_type blockid) noexcept
    {
      if (m_untracked_blockid == blockid)
	{
	  m_untracked_blockid = NULL_BLOCKID;
	}
    }

    cubmem::map<blockid_type, block_state> m_blocks =
	    cubmem::map<blockid_type, block_state> (shmem_heap_id_unlimited (SHMEM_ID_VACUUM));
    blockid_type m_untracked_blockid = NULL_BLOCKID;	/* the earliest block that on_interrupted could not record */
    clock::time_point m_untracked_next_run {};
};

#endif /* _VACUUM_RETRY_SCHEDULE_HPP_ */
