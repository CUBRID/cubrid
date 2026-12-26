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

/* px_scan_index_overflow_drain_fsm.cpp — IDLE/LEAF_OIDS/OVERFLOW_SHARED state machine. */

#include "px_scan_index_overflow_drain_fsm.hpp"

#include "px_scan_index_leaf_slot_walker.hpp"
#include "px_scan_input_handler_index.hpp"

#include "btree.h"
#include "btree_load.h"
#include "dbtype.h"
#include "error_code.h"
#include "error_manager.h"
#include "object_primitive.h"
#include "page_buffer.h"
#include "scope_exit.hpp"
#include "slotted_page.h"
#include "storage_common.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_index_scan
{
  namespace
  {
    struct ovf_collect_helper
    {
      BTREE_ISCAN_OID_LIST *oids;
      MVCC_SNAPSHOT *snapshot;
    };

    int
    ovf_collect_oid_callback (THREAD_ENTRY *thread_p, BTID_INT *btid_int, RECDES *record,
			      char *object_ptr, OID *oid, OID *class_oid,
			      BTREE_MVCC_INFO *mvcc_info, bool *stop, void *args)
    {
      auto *helper = static_cast<ovf_collect_helper *> (args);

      if (helper->snapshot != nullptr)
	{
	  MVCC_REC_HEADER mvcc_header;
	  btree_mvcc_info_to_heap_mvcc_header (mvcc_info, &mvcc_header);
	  if (helper->snapshot->snapshot_fnc (thread_p, &mvcc_header, helper->snapshot) != SNAPSHOT_SATISFIED)
	    {
	      return NO_ERROR;
	    }
	}

      /* an overflow page holds fewer OIDs than the buffer's capacity (two pages at least) */
      if (helper->oids->oid_cnt >= helper->oids->capacity)
	{
	  assert_release (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_FAILED;
	}
      helper->oids->oidp[helper->oids->oid_cnt++] = *oid;
      return NO_ERROR;
    }
  }

  /* Reads OIDs from one overflow page into the OID buffer; bumps scan counters. */
  int
  overflow_drain_fsm::process_one_overflow_page (THREAD_ENTRY *thread_p, PAGE_PTR page)
  {
    RECDES peeked;
    if (spage_get_record (thread_p, page, 1, &peeked, PEEK) != S_SUCCESS)
      {
	ASSERT_ERROR ();
	return ER_FAILED;
      }
    /* the walker evaluates no key ahead past a key with an overflow chain: nothing of the leaf is left in the buffer */
    assert (m_owner->ahead_empty ());
    BTREE_ISCAN_OID_LIST *oids = m_owner->m_scan_id->s.isid.oid_list;
    oids->oid_cnt = 0;
    m_leaf_oid_idx = 0;
    ovf_collect_helper helper;
    helper.oids = oids;
    helper.snapshot = m_owner->m_scan_id->s.isid.scan_cache.mvcc_snapshot;
    bool stop = false;
    int rerr = btree_record_process_objects (thread_p, m_owner->m_btid_int, BTREE_OVERFLOW_NODE,
	       &peeked, 0, &stop,
	       ovf_collect_oid_callback, &helper);
    if (rerr != NO_ERROR)
      {
	return rerr;
      }
    m_leaf_oid_end = oids->oid_cnt;
    m_owner->restart_read_ahead ();
    m_owner->m_scan_id->scan_stats.key_qualified_rows += oids->oid_cnt;
    m_owner->m_scan_id->scan_stats.read_rows += oids->oid_cnt;
    return NO_ERROR;
  }

  void
  overflow_drain_fsm::leave_chain (THREAD_ENTRY *thread_p)
  {
    leaf_slot_walker *walker = m_owner;

    walker->m_input_handler->exit_overflow_help (thread_p, m_chain_pool_idx);
    if (walker->m_slot_key_valid && walker->m_slot_clear_key)
      {
	pr_clear_value (&walker->m_slot_key);
      }
    walker->m_slot_key_valid = false;
    walker->m_slot_clear_key = false;
    m_was_producer = false;
    m_in_helper_mode = false;
    m_chain_pool_idx = -1;
    m_drain_state = drain_state::IDLE;
  }

  SCAN_CODE
  overflow_drain_fsm::begin_key_chain (THREAD_ENTRY *thread_p, const VPID &leaf_vpid, const LOG_LSA &leaf_lsa,
				       INT16 slot)
  {
    leaf_slot_walker *walker = m_owner;
    overflow_chain_cursor cursor;
    VPID no_vpid = VPID_INITIALIZER;

    assert (walker->m_slot_key_valid && walker->m_page == nullptr);
    cursor.leaf_vpid = leaf_vpid;
    cursor.leaf_lsa = leaf_lsa;
    cursor.leaf_slot = slot;
    cursor.leaf_read = false;
    OID_SET_NULL (&cursor.after);

    m_leaf_oid_idx = 0;
    m_leaf_oid_end = 0;
    VPID_SET_NULL (&m_pending_ovf_vpid);
    m_chain_pool_idx = walker->m_input_handler->try_publish_overflow (thread_p, no_vpid, &walker->m_slot_key,
		       walker->m_current_range_idx, &cursor);
    assert (m_chain_pool_idx >= 0);
    if (m_chain_pool_idx < 0)
      {
	/* try_publish_overflow set the error */
	if (walker->m_slot_clear_key)
	  {
	    pr_clear_value (&walker->m_slot_key);
	  }
	walker->m_slot_key_valid = false;
	walker->m_slot_clear_key = false;
	m_drain_state = drain_state::IDLE;
	return S_ERROR;
      }
    m_was_producer = true;
    m_in_helper_mode = true;	/* the producer is one of the chain's helpers */
    m_drain_state = drain_state::OVERFLOW_SHARED;
    return S_SUCCESS;
  }

  int
  overflow_drain_fsm::read_key_chain (THREAD_ENTRY *thread_p, overflow_chain_cursor &cursor, bool *walked)
  {
    leaf_slot_walker *walker = m_owner;
    BTID_INT *btid_int = walker->m_btid_int;
    BTREE_ISCAN_OID_LIST *oids = walker->m_scan_id->s.isid.oid_list;
    PAGE_PTR leaf = NULL;
    PAGE_PTR page = NULL;
    PAGE_PTR prev_page = NULL;
    INT16 slot = NULL_SLOTID;
    bool leaf_unchanged = false;
    bool found = false;
    bool stop = false;
    bool clear_key = false;
    int offset = 0;
    int resume_offset = 0;
    int error_code = NO_ERROR;
    RECDES rec;
    LEAF_REC leaf_rec;
    VPID ovf_vpid;
    ovf_collect_helper helper;

    *walked = true;
    assert (walker->ahead_empty ());
    oids->oid_cnt = 0;
    m_leaf_oid_idx = 0;
    m_leaf_oid_end = 0;
    helper.oids = oids;
    helper.snapshot = walker->m_scan_id->s.isid.scan_cache.mvcc_snapshot;

    /* as a serial scan resumes on the key it stopped at (btree_range_scan_resume ()) */
    error_code = btree_locate_key_from_saved_leaf (thread_p, btid_int, &walker->m_slot_key, &cursor.leaf_lsa,
		 &cursor.leaf_vpid, &leaf, &slot, &leaf_unchanged, &found);
    if (error_code != NO_ERROR)
      {
	ASSERT_ERROR ();
	return error_code;
      }
    if (leaf_unchanged)
      {
	slot = cursor.leaf_slot;
      }
    else if (!found)
      {
	/* the key is gone: every object of it was vacuumed, so none was visible */
	pgbuf_unfix (thread_p, leaf);
	return NO_ERROR;
      }
    cursor.leaf_lsa = *pgbuf_get_lsa (leaf);
    cursor.leaf_slot = slot;

    rec.data = NULL;
    rec.area_size = -1;
    if (spage_get_record (thread_p, leaf, slot, &rec, PEEK) != S_SUCCESS)
      {
	assert_release (false);
	pgbuf_unfix (thread_p, leaf);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	return ER_GENERIC_ERROR;
      }
    error_code = btree_read_record (thread_p, btid_int, leaf, &rec, NULL, &leaf_rec, BTREE_LEAF_NODE, &clear_key,
				    &offset, PEEK_KEY_VALUE, NULL);
    if (error_code == NO_ERROR && !cursor.leaf_read)
      {
	/* the record's objects go with the first objects of the chain, under one latch on the leaf: an object the
	 * chain gives to the record afterwards is one this cursor has passed */
	error_code = btree_record_process_objects (thread_p, btid_int, BTREE_LEAF_NODE, &rec, offset, &stop,
		     ovf_collect_oid_callback, &helper);
	cursor.leaf_read = true;
      }
    if (error_code != NO_ERROR)
      {
	ASSERT_ERROR ();
	pgbuf_unfix (thread_p, leaf);
	return error_code;
      }

    /* the chain of a unique index is not ordered: it is read whole, for the one object the snapshot sees. Another
     * index's chain is in OID order: read on after the last object handed out, as the serial scan
     * (btree_range_scan_select_visible_oids ()), with the leaf held until the page to go on from is fixed */
    const bool is_unique = BTREE_IS_UNIQUE (btid_int->unique_pk);
    ovf_vpid = leaf_rec.ovfl;
    if (!is_unique && !OID_ISNULL (&cursor.after))
      {
	error_code = btree_ovf_locate_after_oid (thread_p, btid_int, &leaf_rec.ovfl, &cursor.after, &ovf_vpid,
		     &resume_offset);
	if (error_code != NO_ERROR)
	  {
	    ASSERT_ERROR ();
	    pgbuf_unfix (thread_p, leaf);
	    return error_code;
	  }
      }
    while (!VPID_ISNULL (&ovf_vpid))
      {
	page = pgbuf_fix (thread_p, &ovf_vpid, OLD_PAGE, PGBUF_LATCH_READ, PGBUF_UNCONDITIONAL_LATCH);
	if (page == NULL)
	  {
	    ASSERT_ERROR_AND_SET (error_code);
	    break;
	  }
	if (prev_page != NULL)
	  {
	    pgbuf_unfix_and_init (thread_p, prev_page);
	  }
	prev_page = page;

	RECDES ovf_rec;
	if (spage_get_record (thread_p, page, 1, &ovf_rec, PEEK) != S_SUCCESS)
	  {
	    assert_release (false);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	    error_code = ER_GENERIC_ERROR;
	    break;
	  }
	if (resume_offset > 0)
	  {
	    /* the objects up to the cursor were handed out by an earlier claim */
	    assert (resume_offset < ovf_rec.length);
	    ovf_rec.data += resume_offset;
	    ovf_rec.length -= resume_offset;
	    resume_offset = 0;
	  }
	const int before = oids->oid_cnt;
	error_code = btree_record_process_objects (thread_p, btid_int, BTREE_OVERFLOW_NODE, &ovf_rec, 0, &stop,
		     ovf_collect_oid_callback, &helper);
	if (error_code == NO_ERROR)
	  {
	    error_code = btree_get_next_overflow_vpid (thread_p, page, &ovf_vpid);
	  }
	if (error_code != NO_ERROR)
	  {
	    ASSERT_ERROR ();
	    break;
	  }
	if (!is_unique && oids->oid_cnt > before)
	  {
	    /* the next claim goes on after the last object this snapshot took: of the versions of one OID, which
	     * follow each other, it takes one */
	    cursor.after = oids->oidp[oids->oid_cnt - 1];
	    *walked = VPID_ISNULL (&ovf_vpid);
	    break;
	  }
      }
    if (prev_page != NULL)
      {
	pgbuf_unfix (thread_p, prev_page);
      }
    pgbuf_unfix (thread_p, leaf);
    if (error_code != NO_ERROR)
      {
	return error_code;
      }

    m_leaf_oid_end = oids->oid_cnt;
    walker->restart_read_ahead ();
    walker->m_scan_id->scan_stats.key_qualified_rows += oids->oid_cnt;
    walker->m_scan_id->scan_stats.read_rows += oids->oid_cnt;
    return NO_ERROR;
  }

  SCAN_CODE
  overflow_drain_fsm::drain_next_oid (THREAD_ENTRY *thread_p)
  {
    leaf_slot_walker *walker = m_owner;
    parallel_scan::input_handler_index *handler = walker->m_input_handler;

    for (;;)
      {
	/* Inner: pull next OID from current buffer. */
	while (m_leaf_oid_idx < m_leaf_oid_end)
	  {
	    OID oid = walker->m_scan_id->s.isid.oid_list->oidp[m_leaf_oid_idx++];
	    SCAN_CODE sc = walker->process_oid (thread_p, &oid);
	    if (sc == S_SUCCESS)
	      {
		return S_SUCCESS;
	      }
	    if (sc == S_ERROR)
	      {
		return S_ERROR;
	      }
	    /* S_END = skip; continue inner loop. */
	  }

	/* Buffer drained. Decide next refill source from state. */
	switch (m_drain_state)
	  {
	  case drain_state::LEAF_OIDS:
	  {
	    /* Leaf-OIDs done. Now decide overflow take-up. */
	    if (VPID_ISNULL (&m_pending_ovf_vpid))
	      {
		/* No overflow chain — advance to next slot. */
		if (walker->m_slot_key_valid && walker->m_slot_clear_key)
		  {
		    pr_clear_value (&walker->m_slot_key);
		  }
		walker->m_slot_key_valid = false;
		walker->m_slot_clear_key = false;
		m_drain_state = drain_state::IDLE;
		return S_END;
	      }
	    /* m_slot_key valid here: walker.cpp sets it before begin_leaf_drain; key immutable (MVCC). */
	    int published_idx = handler->try_publish_overflow (thread_p,
				m_pending_ovf_vpid,
				&walker->m_slot_key,
				walker->m_current_range_idx);
	    /* cap == parallelism invariant: try_publish_overflow cannot legitimately return -1; if-branch defends release builds (try_publish already er_set). */
	    assert (published_idx >= 0 && "try_publish must succeed under cap == parallelism invariant");
	    if (published_idx < 0)
	      {
		/* mirrors OVERFLOW_SHARED S_ERROR cleanup; leaf S-latch from begin_leaf_drain released defensively. */
		if (walker->m_page != nullptr)
		  {
		    pgbuf_unfix (thread_p, walker->m_page);
		    walker->m_page = nullptr;
		  }
		if (walker->m_slot_key_valid && walker->m_slot_clear_key)
		  {
		    pr_clear_value (&walker->m_slot_key);
		  }
		walker->m_slot_key_valid = false;
		walker->m_slot_clear_key = false;
		m_was_producer = false;
		m_in_helper_mode = false;
		m_chain_pool_idx = -1;
		VPID_SET_NULL (&m_pending_ovf_vpid);
		m_drain_state = drain_state::IDLE;
		return S_ERROR;
	      }
	    m_chain_pool_idx = published_idx;
	    m_was_producer = true;
	    m_in_helper_mode = true;     /* producer also counts in per-slot helpers */
	    m_drain_state = drain_state::OVERFLOW_SHARED;
	    VPID_SET_NULL (&m_pending_ovf_vpid);
	    /* Fall through outer for-loop to refill from new state. */
	    continue;
	  }

	  case drain_state::OVERFLOW_SHARED:
	  {
	    if (handler->leaf_released ())
	      {
		overflow_chain_cursor cursor;
		bool walked = true;
		int rerr = NO_ERROR;

		if (handler->begin_overflow_claim (m_chain_pool_idx, cursor) == S_SUCCESS)
		  {
		    /* an exception ends the claim too: the other helpers of the chain wait for it */
		    auto claim_guard = make_scope_exit ([&] ()
		    {
		      handler->end_overflow_claim (m_chain_pool_idx, cursor, walked || rerr != NO_ERROR);
		    });
		    rerr = read_key_chain (thread_p, cursor, &walked);
		    if (rerr == NO_ERROR)
		      {
			/* drain what the claim read; the claim after the chain's last finds it walked */
			continue;
		      }
		  }
		assert (m_leaf_oid_idx == m_leaf_oid_end || rerr != NO_ERROR);
		leave_chain (thread_p);
		return rerr != NO_ERROR ? S_ERROR : S_END;
	      }

	    PAGE_PTR ovf_page = nullptr;
	    int range_idx = -1;
	    SCAN_CODE cs = handler->claim_next_overflow_page (thread_p, m_chain_pool_idx, ovf_page, range_idx);
	    if (cs == S_END)
	      {
		/* per-slot chain exhausted; producer keeps leaf S latch to advance to next slot — leaf unfix is page-scoped (slot-loop exit / past_upper / set_page top), not chain-scoped. */
		assert (m_leaf_oid_idx == m_leaf_oid_end);
		handler->exit_overflow_help (thread_p, m_chain_pool_idx);
		if (walker->m_slot_key_valid && walker->m_slot_clear_key)
		  {
		    pr_clear_value (&walker->m_slot_key);
		  }
		walker->m_slot_key_valid = false;
		walker->m_slot_clear_key = false;
		m_was_producer = false;
		m_in_helper_mode = false;
		m_chain_pool_idx = -1;
		m_drain_state = drain_state::IDLE;
		return S_END;
	      }
	    if (cs == S_ERROR)
	      {
		handler->exit_overflow_help (thread_p, m_chain_pool_idx);
		if (m_was_producer)
		  {
		    walker->release_leaf (thread_p);
		  }
		if (walker->m_slot_key_valid && walker->m_slot_clear_key)
		  {
		    pr_clear_value (&walker->m_slot_key);
		  }
		walker->m_slot_key_valid = false;
		walker->m_slot_clear_key = false;
		m_was_producer = false;
		m_in_helper_mode = false;
		m_chain_pool_idx = -1;
		m_drain_state = drain_state::IDLE;
		return S_ERROR;
	      }
	    int rerr = process_one_overflow_page (thread_p, ovf_page);
	    handler->release_overflow_page (thread_p, ovf_page);
	    if (rerr != NO_ERROR)
	      {
		handler->exit_overflow_help (thread_p, m_chain_pool_idx);
		if (m_was_producer)
		  {
		    walker->release_leaf (thread_p);
		  }
		if (walker->m_slot_key_valid && walker->m_slot_clear_key)
		  {
		    pr_clear_value (&walker->m_slot_key);
		  }
		walker->m_slot_key_valid = false;
		walker->m_slot_clear_key = false;
		m_was_producer = false;
		m_in_helper_mode = false;
		m_chain_pool_idx = -1;
		m_drain_state = drain_state::IDLE;
		return S_ERROR;
	      }
	    continue;
	  }

	  case drain_state::IDLE:
	  default:
	    return S_END;
	  }
      }
  }

  int
  overflow_drain_fsm::set_overflow_page (THREAD_ENTRY *thread_p, PAGE_PTR page, DB_VALUE *local_key,
					 bool local_clear_key, int range_idx, int pool_idx)
  {
    leaf_slot_walker *walker = m_owner;
    parallel_scan::input_handler_index *handler = walker->m_input_handler;

    /* Late-joiners skip set_page; init m_btid_int here to avoid NULL-deref in btree_record_process_objects. */
    if (handler != nullptr && walker->m_btid_int == nullptr)
      {
	walker->m_btid_int = handler->get_btid_int ();
      }
    walker->clear_ahead ();
    /* Unfix any prior leaf page; handler owns the overflow page until we release it after reading. */
    if (walker->m_page != nullptr)
      {
	pgbuf_unfix (thread_p, walker->m_page);
	walker->m_page = nullptr;
      }
    /* Clear any leaf-side slot_key residue. */
    if (walker->m_slot_key_valid && walker->m_slot_clear_key)
      {
	pr_clear_value (&walker->m_slot_key);
      }
    /* ownership transfer: m_slot_key adopts local_key body (helper mspace via COPY); caller MUST NOT pr_clear_value post-S_SUCCESS. */
    walker->m_slot_key = *local_key;
    /* defensive: invalidate caller's struct so post-success pr_clear_value is a no-op. */
    db_make_null (local_key);
    walker->m_slot_key_valid = true;
    walker->m_slot_clear_key = local_clear_key;
    /* a helper session: this worker's rows now belong to another key's record */
    walker->begin_key_record ();
    walker->m_current_range_idx = range_idx;
    m_chain_pool_idx = pool_idx;
    m_drain_state = drain_state::OVERFLOW_SHARED;
    m_in_helper_mode = true;

    if (page == nullptr)
      {
	/* a chain published by its key: the drain claims (read_key_chain) */
	m_leaf_oid_idx = 0;
	m_leaf_oid_end = 0;
	return NO_ERROR;
      }

    int rerr = process_one_overflow_page (thread_p, page);
    handler->release_overflow_page (thread_p, page);
    if (rerr != NO_ERROR)
      {
	handler->exit_overflow_help (thread_p, m_chain_pool_idx);
	if (walker->m_slot_key_valid && walker->m_slot_clear_key)
	  {
	    pr_clear_value (&walker->m_slot_key);
	  }
	walker->m_slot_key_valid = false;
	walker->m_slot_clear_key = false;
	m_in_helper_mode = false;
	m_was_producer = false;
	m_chain_pool_idx = -1;
	m_drain_state = drain_state::IDLE;
	return ER_FAILED;
      }
    return NO_ERROR;
  }

  /* slot_iterator finalize / set_page-top entry; resets to IDLE. */
  void
  overflow_drain_fsm::cleanup_on_reset (THREAD_ENTRY *thread_p)
  {
    leaf_slot_walker *walker = m_owner;
    parallel_scan::input_handler_index *handler = walker->m_input_handler;

    if (m_drain_state == drain_state::OVERFLOW_SHARED && m_in_helper_mode)
      {
	assert (m_chain_pool_idx >= 0);
	handler->exit_overflow_help (thread_p, m_chain_pool_idx);
	m_was_producer = false;
	m_in_helper_mode = false;
	m_chain_pool_idx = -1;
      }
    VPID_SET_NULL (&m_pending_ovf_vpid);
    m_drain_state = drain_state::IDLE;
    if (walker->m_scan_id != nullptr && walker->m_scan_id->s.isid.oid_list != nullptr)
      {
	walker->m_scan_id->s.isid.oid_list->oid_cnt = 0;
      }
    m_leaf_oid_idx = 0;
    m_leaf_oid_end = 0;
  }
}
