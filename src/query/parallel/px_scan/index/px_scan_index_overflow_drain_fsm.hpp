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
 * px_scan_index_overflow_drain_fsm.hpp
 */

#ifndef _PX_SCAN_INDEX_OVERFLOW_DRAIN_FSM_HPP_
#define _PX_SCAN_INDEX_OVERFLOW_DRAIN_FSM_HPP_

#include "dbtype.h"
#include "scan_manager.h"
#include "storage_common.h"

#include <vector>

namespace parallel_index_scan
{
  class leaf_slot_walker;            /* fwd: owner = walker (holds m_page / m_slot_key / process_oid). */
  struct overflow_chain_cursor;

  /* (E) Per-record drain state machine: LEAF_OIDS → OVERFLOW_SHARED → IDLE.
   * Drains its owner scan's OID buffer + chain-take-up bookkeeping. */
  class overflow_drain_fsm
  {
    public:
      enum class drain_state
      {
	IDLE,             /* between leaf-records; normal slot iteration */
	LEAF_OIDS,        /* the OID buffer holds the key's leaf-resident OIDs */
	OVERFLOW_SHARED   /* pulling overflow pages from input_handler shared cursor */
      };

      overflow_drain_fsm ()
	: m_drain_state (drain_state::IDLE),
	  m_leaf_oid_idx (0),
	  m_leaf_oid_end (0),
	  m_in_helper_mode (false),
	  m_was_producer (false),
	  m_chain_pool_idx (-1),
	  m_owner (nullptr)
      {
	VPID_SET_NULL (&m_pending_ovf_vpid);
      }

      void wire_owner (leaf_slot_walker *owner)
      {
	m_owner = owner;
      }

      bool is_idle () const
      {
	return m_drain_state == drain_state::IDLE;
      }

      /* Begin a leaf-OID drain of the OID buffer's [begin, end) (one key's leaf OIDs) + its pending overflow chain head. */
      void begin_leaf_drain (int begin, int end, VPID pending_ovf_vpid)
      {
	m_leaf_oid_idx = begin;
	m_leaf_oid_end = end;
	m_pending_ovf_vpid = pending_ovf_vpid;
	m_drain_state = drain_state::LEAF_OIDS;
      }

      /* the OIDs of the leaf the walker reads are in its scan's OID buffer (INDX_SCAN_ID::oid_list): the key being
       * drained, then the keys evaluated ahead (the walker appends them); an overflow page's OIDs replace them. The
       * index of the OID the drain takes next (the one being processed is the one before), and the end of the key
       * being drained */
      int buffer_next () const
      {
	return m_leaf_oid_idx;
      }
      int buffer_end () const
      {
	return m_leaf_oid_end;
      }

      /* after this buffer the drain moves to the next key of the leaf: leaf OIDs of a key with no overflow chain */
      bool next_is_next_key () const
      {
	return m_drain_state == drain_state::LEAF_OIDS && VPID_ISNULL (&m_pending_ovf_vpid) && !m_in_helper_mode;
      }

      /* a key with an overflow chain, of a scan whose workers keep no leaf (input_handler_index::leaf_released ()):
       * publishes the chain by the key the walker holds (m_slot_key) and where it saw the key; the drain then reads
       * the key's objects claim by claim (read_key_chain). S_ERROR: not published. */
      SCAN_CODE begin_key_chain (THREAD_ENTRY *thread_p, const VPID &leaf_vpid, const LOG_LSA &leaf_lsa, INT16 slot);

      /* Drives LEAF_OIDS → OVERFLOW_{SHARED,SOLO} → IDLE; returns S_SUCCESS / S_END / S_ERROR. */
      SCAN_CODE drain_next_oid (THREAD_ENTRY *thread_p);

      /* Late-joiner entry: handler-fetched overflow page + helper-owned local_key (ownership transfer
       * on S_SUCCESS: caller MUST NOT pr_clear_value post-success); pool_idx for per-chain exit. */
      int set_overflow_page (THREAD_ENTRY *thread_p, PAGE_PTR page, DB_VALUE *local_key,
			     bool local_clear_key, int range_idx, int pool_idx);

      /* Cleanup helpers used from slot_iterator's finalize / set_page top blocks. */
      void cleanup_on_reset (THREAD_ENTRY *thread_p);

    private:
      int process_one_overflow_page (THREAD_ENTRY *thread_p, PAGE_PTR page);

      /* one claim of a chain published by its key: fixes the key's leaf again, reads the objects that follow the
       * cursor into the OID buffer (the leaf record's first, then the chain up to the end of a page that has a visible
       * object) and lets every page go. *walked: nothing of the key is left. */
      int read_key_chain (THREAD_ENTRY *thread_p, overflow_chain_cursor &cursor, bool *walked);
      /* this worker's session on a shared chain is over */
      void leave_chain (THREAD_ENTRY *thread_p);

      drain_state m_drain_state;

      int m_leaf_oid_idx;
      int m_leaf_oid_end;

      /* Carried between leaf-OID drain and overflow chain take-up. */
      VPID m_pending_ovf_vpid;

      bool m_in_helper_mode;            /* True when iterator was set up via set_overflow_page (late joiner). */
      bool m_was_producer;              /* This iterator published the active chain; gates leaf-S unfix at OVERFLOW_SHARED exit. */
      int  m_chain_pool_idx;            /* index in overflow pool; -1 when not in OVERFLOW_SHARED. */

      leaf_slot_walker *m_owner;        /* borrowed; provides m_page/m_slot_key/etc. + process_oid. */
  };
}

#endif /* _PX_SCAN_INDEX_OVERFLOW_DRAIN_FSM_HPP_ */
