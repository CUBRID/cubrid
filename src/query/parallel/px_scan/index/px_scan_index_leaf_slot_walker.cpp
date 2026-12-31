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

/* px_scan_index_leaf_slot_walker.cpp — leaf-page slot loop + range/filter + OID gather + process_oid. */

#include "px_scan_index_leaf_slot_walker.hpp"

#include "px_scan_index_overflow_drain_fsm.hpp"
#include "px_scan_input_handler_index.hpp"

#include "btree.h"
#include "btree_load.h"
#include "dbtype.h"
#include "error_code.h"
#include "error_manager.h"
#include "fetch.h"
#include "heap_file.h"
#include "memory_alloc.h"
#include "object_primitive.h"
#include "page_buffer.h"
#include "query_evaluator.h"
#include "scan_manager.h"
#include "slotted_page.h"
#include "storage_common.h"
#include "tsc_timer.h"

#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_index_scan
{
  namespace
  {
    struct leaf_collect_helper
    {
      BTREE_ISCAN_OID_LIST *oids;
      MVCC_SNAPSHOT *snapshot;
    };
  }

  leaf_slot_walker::leaf_slot_walker ()
    : m_scan_id (nullptr),
      m_vd (nullptr),
      m_btid_int (nullptr),
      m_input_handler (nullptr),
      m_drain_fsm (nullptr),
      m_page (nullptr),
      m_num_keys (0),
      m_current_slot (1),
      m_current_range_idx (0),
      m_is_covering (false),
      m_use_desc_index (false),
      m_slot_key_valid (false),
      m_slot_clear_key (false),
      m_key_values_ready (false),
      m_ahead (),
      m_ahead_head (0),
      m_ahead_last (),
      m_ahead_slot (0),
      m_ahead_end (false),
      m_ahead_skipped_keys (0),
      m_ahead_interrupted (false),
      m_chains (),
      m_chain_head (0),
      m_unit_open (false),
      m_unit_next_oid (0),
      m_bm_worker (nullptr),
      m_filter_keeps_page (false),
      m_bm_sector_hint (-1)
  {
    db_make_null (&m_slot_key);
    db_make_null (&m_ahead_last.key);
    VPID_SET_NULL (&m_unit_vpid);
    LSA_SET_NULL (&m_unit_lsa);
  }

  void
  leaf_slot_walker::wire (SCAN_ID *scan_id, val_descr *vd, parallel_scan::input_handler_index *handler,
			  overflow_drain_fsm *fsm)
  {
    m_scan_id = scan_id;
    m_vd = vd;
    m_input_handler = handler;
    m_drain_fsm = fsm;

    INDX_INFO *indx_info = (scan_id != nullptr) ? scan_id->s.isid.indx_info : nullptr;
    m_is_covering = (indx_info != nullptr && indx_info->coverage != 0);
    m_use_desc_index = (indx_info != nullptr && indx_info->use_desc_index != 0);

    /* m_btid_int set lazily on first set_page / from FSM late-joiner entry. */
    m_btid_int = nullptr;
  }

  void
  leaf_slot_walker::unwire ()
  {
    m_scan_id = nullptr;
    m_vd = nullptr;
    m_btid_int = nullptr;
    m_input_handler = nullptr;
    m_drain_fsm = nullptr;
  }

  void
  leaf_slot_walker::release_leaf (THREAD_ENTRY *thread_p)
  {
    if (m_page == nullptr)
      {
	return;
      }
    if (m_input_handler != nullptr)
      {
	m_input_handler->release_leaf (thread_p, m_page);
      }
    else
      {
	pgbuf_unfix_and_init (thread_p, m_page);
      }
  }

  void
  leaf_slot_walker::cleanup_on_reset (THREAD_ENTRY *thread_p)
  {
    clear_ahead ();
    release_leaf (thread_p);
    if (m_slot_key_valid && m_slot_clear_key)
      {
	pr_clear_value (&m_slot_key);
      }
    m_slot_key_valid = false;
    m_slot_clear_key = false;
  }

  int
  leaf_slot_walker::set_page (THREAD_ENTRY *thread_p, PAGE_PTR page, INT16 slot_hint)
  {
    assert (page != nullptr);

    if (m_input_handler != nullptr && m_btid_int == nullptr)
      {
	m_btid_int = m_input_handler->get_btid_int ();
      }

    if (m_page != nullptr)
      {
	pgbuf_unfix (thread_p, m_page);
	m_page = nullptr;
      }
    /* the keys evaluated ahead were the old leaf's: the walk of a leaf ends only when they are drained */
    assert (ahead_empty ());
    clear_ahead ();

    if (m_slot_key_valid && m_slot_clear_key)
      {
	pr_clear_value (&m_slot_key);
      }
    m_slot_key_valid = false;
    m_slot_clear_key = false;

    m_page = page;
    m_num_keys = btree_node_number_of_keys (thread_p, m_page);

    /* slot_hint is where the walk starts in this leaf: the descent's slot (the key it found, or where the bound would
     * go -- btree_locate_key ()) or the slot a resume gives.  Past the last key (BTREE_KEY_BIGGER) an ascending walk's
     * loop guard is false at once and the walk moves to the next leaf; a descending walk starts at the last key, as the
     * serial scan starts one key back when the bound is not found (btree_range_scan_start ()) -- the slot past it holds
     * no record to read.  Inside the leaf a descending walk starts at the next bigger key, which check_key_in_range ()
     * skips. */
    if (slot_hint != NULL_SLOTID && slot_hint >= 1)
      {
	m_current_slot = (m_use_desc_index && slot_hint > m_num_keys) ? m_num_keys : slot_hint;
      }
    else
      {
	m_current_slot = m_use_desc_index ? m_num_keys : 1;
      }

    /* m_current_range_idx: only set_range_idx may reset it, and only on fetch's descent branch (range_idx >= 0). */
    return NO_ERROR;
  }

  /* mirrors btree_apply_key_range_and_filter on storage-order keys (part_key_desc swap done in convert_all_key_ranges). */
  int
  leaf_slot_walker::check_key_in_range (DB_VALUE *key, bool *in_range, bool *past_upper, int *matched_range_idx)
  {
    *in_range = false;
    *past_upper = false;
    if (matched_range_idx)
      {
	*matched_range_idx = -1;
      }

    key_val_range *ranges = m_input_handler->get_key_val_ranges ();
    int num_ranges = m_input_handler->get_num_key_ranges ();
    const bool use_desc_index = m_use_desc_index;
    /* gap-eager trigger compares post-advance m_current_range_idx against this entry snapshot — strictly thread-local, no mutex needed. */
    int entry_range_idx = m_current_range_idx;

    /* index→walk order: btree_compare_key already gives index order (per-col flip via dom_is_desc[0]); negate when walking reverse. mirrors btree.c:16515-16518. */
    auto post_flip = [use_desc_index] (DB_VALUE_COMPARE_RESULT c)
    {
      if (!use_desc_index || c == DB_EQ || c == DB_UNK)
	{
	  return c;
	}
      return (c == DB_GT) ? DB_LT : (c == DB_LT ? DB_GT : c);
    };

    /* Keys arrive in B-tree storage order; iterate ranges forward (post-flip handles per-column DESC). */
    for (int i = m_current_range_idx; i < num_ranges; i++)
      {
	key_val_range *kvr = &ranges[i];

	if (kvr->range == NA_NA)
	  {
	    continue;
	  }

	if (kvr->range == INF_INF)
	  {
	    *in_range = true;
	    return NO_ERROR;
	  }

	DB_VALUE_COMPARE_RESULT c;
	int start_col = 0;

	bool lower_ok = true;
	switch (kvr->range)
	  {
	  case GE_LE:
	  case GE_LT:
	  case GE_INF:
	    if (!DB_IS_NULL (&kvr->key1))
	      {
		start_col = 0;
		c = btree_compare_key_to_bound (m_btid_int, key, &kvr->key1, kvr->key1_bound, &start_col);
		if (c == DB_UNK)
		  {
		    return ER_FAILED;
		  }
		c = post_flip (c);
		if (c == DB_LT)
		  {
		    lower_ok = false;
		  }
	      }
	    break;
	  case GT_LE:
	  case GT_LT:
	  case GT_INF:
	    if (!DB_IS_NULL (&kvr->key1))
	      {
		start_col = 0;
		c = btree_compare_key_to_bound (m_btid_int, key, &kvr->key1, kvr->key1_bound, &start_col);
		if (c == DB_UNK)
		  {
		    return ER_FAILED;
		  }
		c = post_flip (c);
		if (c == DB_LT || c == DB_EQ)
		  {
		    lower_ok = false;
		  }
	      }
	    break;
	  case INF_LE:
	  case INF_LT:
	  case INF_INF:
	    break;
	  case EQ_NA:
	    if (!DB_IS_NULL (&kvr->key1))
	      {
		start_col = 0;
		c = btree_compare_key_to_bound (m_btid_int, key, &kvr->key1, kvr->key1_bound, &start_col);
		if (c == DB_UNK)
		  {
		    return ER_FAILED;
		  }
		c = post_flip (c);
		if (c == DB_LT)
		  {
		    lower_ok = false;
		  }
	      }
	    break;
	  default:
	    break;
	  }

	if (!lower_ok)
	  {
	    return NO_ERROR;
	  }

	bool upper_ok = true;
	switch (kvr->range)
	  {
	  case GE_LE:
	  case GT_LE:
	  case INF_LE:
	    if (!DB_IS_NULL (&kvr->key2))
	      {
		start_col = 0;
		c = btree_compare_search_key (m_btid_int, &kvr->key2, kvr->key2_bound, key, &start_col);
		if (c == DB_UNK)
		  {
		    return ER_FAILED;
		  }
		c = post_flip (c);
		if (c == DB_LT)
		  {
		    upper_ok = false;
		    m_current_range_idx = i + 1;
		  }
	      }
	    break;
	  case GE_LT:
	  case GT_LT:
	  case INF_LT:
	    if (!DB_IS_NULL (&kvr->key2))
	      {
		start_col = 0;
		c = btree_compare_search_key (m_btid_int, &kvr->key2, kvr->key2_bound, key, &start_col);
		if (c == DB_UNK)
		  {
		    return ER_FAILED;
		  }
		c = post_flip (c);
		if (c == DB_LT || c == DB_EQ)
		  {
		    upper_ok = false;
		    m_current_range_idx = i + 1;
		  }
	      }
	    break;
	  case GE_INF:
	  case GT_INF:
	  case INF_INF:
	    break;
	  case EQ_NA:
	    if (!DB_IS_NULL (&kvr->key1))
	      {
		start_col = 0;
		c = btree_compare_key_to_bound (m_btid_int, key, &kvr->key1, kvr->key1_bound, &start_col);
		if (c == DB_UNK)
		  {
		    return ER_FAILED;
		  }
		c = post_flip (c);
		if (c != DB_EQ)
		  {
		    upper_ok = false;
		    if (c == DB_GT)
		      {
			m_current_range_idx = i + 1;
		      }
		  }
	      }
	    break;
	  default:
	    break;
	  }

	if (upper_ok)
	  {
	    *in_range = true;
	    if (matched_range_idx)
	      {
		*matched_range_idx = i;
	      }
	    return NO_ERROR;
	  }

	/* (vpid, range_idx) unit: stop+signal on mid-leaf advance; this worker handles only entry_range_idx slots, next range belongs to the descent worker. */
	if (m_current_range_idx > entry_range_idx)
	  {
	    *past_upper = true;
	    return NO_ERROR;
	  }
      }

    *past_upper = true;
    return NO_ERROR;
  }

  /* MVCC pre-filter; without it filtered-index updated versions leak into heap_get_visible_version. */
  int
  leaf_slot_walker::collect_oid_callback (THREAD_ENTRY *thread_p, BTID_INT *btid_int, RECDES *record,
					  char *object_ptr, OID *oid, OID *class_oid,
					  BTREE_MVCC_INFO *mvcc_info, bool *stop, void *args)
  {
    auto *helper = static_cast<leaf_collect_helper *> (args);

    if (helper->snapshot != nullptr)
      {
	MVCC_REC_HEADER mvcc_header;
	btree_mvcc_info_to_heap_mvcc_header (mvcc_info, &mvcc_header);
	if (helper->snapshot->snapshot_fnc (thread_p, &mvcc_header, helper->snapshot) != SNAPSHOT_SATISFIED)
	  {
	    return NO_ERROR;
	  }
      }

    /* the OIDs of one leaf page fit in the buffer's capacity (two pages at least) */
    if (helper->oids->oid_cnt >= helper->oids->capacity)
      {
	assert_release (false);
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	return ER_FAILED;
      }
    helper->oids->oidp[helper->oids->oid_cnt++] = *oid;
    return NO_ERROR;
  }

  SCAN_CODE
  leaf_slot_walker::process_oid (THREAD_ENTRY *thread_p, OID *oid)
  {
    INDX_SCAN_ID *isidp = &m_scan_id->s.isid;

    if (m_is_covering)
      {
	/* MVCC pre-filtered in collect_oid_callback. */
	HEAP_CACHE_ATTRINFO *attr_info = nullptr;
	REGU_VARIABLE_LIST regu_list = nullptr;
	/* a group by skip scan reads the key's values once per key record: its objects share them (CBRD-27664) */
	const bool key_values_kept = m_key_values_ready && isidp->gby_skip != nullptr;

	if (isidp->rest_attrs.num_attrs > 0)
	  {
	    attr_info = isidp->rest_attrs.attr_cache;
	    regu_list = isidp->rest_regu_list;
	  }
	else if (isidp->pred_attrs.num_attrs > 0)
	  {
	    attr_info = isidp->pred_attrs.attr_cache;
	    regu_list = isidp->scan_pred.regu_list;
	  }

	if (attr_info != nullptr && !key_values_kept)
	  {
	    int read_err = btree_attrinfo_read_dbvalues (thread_p, &m_slot_key, nullptr,
			   isidp->bt_attr_ids, isidp->bt_num_attrs, attr_info,
			   isidp->indx_cov.func_index_col_id, nullptr);
	    if (read_err != NO_ERROR)
	      {
		return S_ERROR;
	      }
	  }

	if (isidp->scan_pred.pr_eval_fnc != nullptr && isidp->scan_pred.pred_expr != nullptr)
	  {
	    DB_LOGICAL ev_res = (*isidp->scan_pred.pr_eval_fnc) (thread_p, isidp->scan_pred.pred_expr,
				m_vd, oid);
	    ev_res = update_logical_result (thread_p, ev_res, (int *) &m_scan_id->qualification);
	    if (ev_res != V_TRUE)
	      {
		if (ev_res == V_ERROR)
		  {
		    return S_ERROR;
		  }
		return S_END;  /* skip */
	      }
	  }

	m_scan_id->scan_stats.data_qualified_rows++;
	m_scan_id->scan_stats.qualified_rows++;

	if (regu_list != nullptr && m_scan_id->val_list != nullptr && !key_values_kept)
	  {
	    if (fetch_val_list (thread_p, regu_list, m_vd, &isidp->cls_oid, oid, nullptr, PEEK) != NO_ERROR)
	      {
		return S_ERROR;
	      }
	  }
	m_key_values_ready = true;

	return S_SUCCESS;
      }

    if (m_bm_worker != nullptr)
      {
	/* bitmap heap scan, index step: the heap step looks the row up */
	return m_input_handler->bitmap ().mark (thread_p, m_bm_worker, oid, &m_bm_sector_hint) == NO_ERROR ? S_END : S_ERROR;
      }

    /* Non-covering index path: read values from heap record */
    read_ahead (thread_p);
    if (m_ahead_interrupted)
      {
	return S_ERROR;
      }

    const bool on_trace = thread_is_on_trace (thread_p);
    TSC_TICKS start_tick;
    if (on_trace)
      {
	tsc_getticks (&start_tick);
      }
    const SCAN_CODE scan = lookup_heap_row (thread_p, oid);
    if (on_trace)
      {
	TSCTIMEVAL tv_diff;
	tsc_end_time_usec (&tv_diff, start_tick);
	TSC_ADD_TIMEVAL (m_scan_id->scan_stats.elapsed_lookup, tv_diff);
      }
    return scan;
  }

  SCAN_CODE
  leaf_slot_walker::lookup_heap_row (THREAD_ENTRY *thread_p, OID *oid, RECDES *copy_recdes)
  {
    INDX_SCAN_ID *isidp = &m_scan_id->s.isid;
    RECDES heap_recdes = RECDES_INITIALIZER;
    if (m_scan_id->fixed == false)
      {
	heap_recdes.data = nullptr;
      }

    SCAN_CODE sp_scan = copy_recdes != nullptr
			? heap_scan_get_visible_version (thread_p, oid, &isidp->scan_cache.node.class_oid, &heap_recdes,
			    copy_recdes, &isidp->scan_cache, m_scan_id->fixed, NULL_CHN,
			    HEAP_RECDES_DONT_CONSUME_RAW_BYTES, true)
			: heap_get_visible_version (thread_p, oid, nullptr, &heap_recdes, &isidp->scan_cache,
			    m_scan_id->fixed, NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
    if (sp_scan == S_SNAPSHOT_NOT_SATISFIED || sp_scan == S_DOESNT_EXIST)
      {
	return S_END;  /* skip this OID */
      }
    if (sp_scan == S_ERROR)
      {
	if (er_errid () == ER_HEAP_UNKNOWN_OBJECT)
	  {
	    er_clear ();
	    return S_END;  /* skip */
	  }
	return S_ERROR;
      }

    if (!m_scan_id->fixed && !keeps_bitmap_page () && !m_filter_keeps_page
	&& isidp->scan_cache.page_watcher.pgptr != NULL)
      {
	/* as scan_next_index_lookup_heap (): a filter that may start a statement or wait starts with no page held */
	pgbuf_ordered_unfix (thread_p, &isidp->scan_cache.page_watcher);
      }

    return finish_heap_row (thread_p, oid, &heap_recdes);
  }

  SCAN_CODE
  leaf_slot_walker::finish_heap_row (THREAD_ENTRY *thread_p, OID *oid, RECDES *heap_recdes)
  {
    INDX_SCAN_ID *isidp = &m_scan_id->s.isid;

    if (isidp->scan_pred.pr_eval_fnc != nullptr && isidp->scan_pred.pred_expr != nullptr)
      {
	FILTER_INFO data_filter;
	memset (&data_filter, 0, sizeof (data_filter));
	data_filter.scan_pred = &isidp->scan_pred;
	data_filter.scan_attrs = &isidp->pred_attrs;
	data_filter.val_list = m_scan_id->val_list;
	data_filter.val_descr = m_vd;
	data_filter.class_oid = &isidp->cls_oid;

	DB_LOGICAL ev_res = eval_data_filter (thread_p, oid, heap_recdes, &isidp->scan_cache, &data_filter);
	ev_res = update_logical_result (thread_p, ev_res, (int *) &m_scan_id->qualification);
	if (ev_res != V_TRUE)
	  {
	    if (ev_res == V_ERROR)
	      {
		return S_ERROR;
	      }
	    return S_END;  /* skip */
	  }
      }

    m_scan_id->scan_stats.data_qualified_rows++;
    m_scan_id->scan_stats.qualified_rows++;

    if (isidp->rest_regu_list != nullptr)
      {
	if (heap_attrinfo_read_dbvalues (thread_p, oid, heap_recdes, isidp->rest_attrs.attr_cache) != NO_ERROR)
	  {
	    return S_ERROR;
	  }

	if (m_scan_id->val_list != nullptr)
	  {
	    if (fetch_val_list (thread_p, isidp->rest_regu_list, m_vd, &isidp->cls_oid, oid,
				nullptr, PEEK) != NO_ERROR)
	      {
		return S_ERROR;
	      }
	  }
      }

    return S_SUCCESS;
  }

  int
  leaf_slot_walker::fix_bitmap_page (THREAD_ENTRY *thread_p, const VPID *vpid, bool *is_fixed)
  {
    return scan_fix_bitmap_heap_page (thread_p, &m_scan_id->s.isid.scan_cache, vpid, is_fixed);
  }

  SCAN_CODE
  leaf_slot_walker::process_bitmap_row (THREAD_ENTRY *thread_p, OID *oid, RECDES *copy_recdes)
  {
    HEAP_SCANCACHE *scan_cache = &m_scan_id->s.isid.scan_cache;
    const auto keep_page_save = scan_cache->cache_last_fix_page;
    SCAN_CODE scan;

    if (copy_recdes != nullptr)
      {
	return lookup_heap_row (thread_p, oid, copy_recdes);
      }

    /* the lookup takes the page fix_bitmap_page holds from the scan cache and hands it back */
    scan_cache->cache_last_fix_page = true;
    scan = lookup_heap_row (thread_p, oid);
    scan_cache->cache_last_fix_page = keep_page_save;
    return scan;
  }

  void
  leaf_slot_walker::release_bitmap_page (THREAD_ENTRY *thread_p)
  {
    HEAP_SCANCACHE *scan_cache = &m_scan_id->s.isid.scan_cache;

    if (scan_cache->page_watcher.pgptr != NULL)
      {
	pgbuf_ordered_unfix (thread_p, &scan_cache->page_watcher);
      }
  }

  /* the slot's key failed: as the lookups reach it, the error is raised and the range's end signaled; looked at
   * ahead, the error is dropped (the slot is read again when the lookups reach it), except the query's interrupt:
   * raising it cleared the transaction's interrupt, so the slot read again would not raise it and the next lookup
   * returns it instead */
  leaf_slot_walker::slot_result
  leaf_slot_walker::stop_at_error (THREAD_ENTRY *thread_p, bool ahead)
  {
    if (ahead)
      {
	if (er_errid () == ER_INTERRUPTED)
	  {
	    m_ahead_interrupted = true;
	  }
	else
	  {
	    er_clear ();
	  }
      }
    else
      {
	m_input_handler->signal_chain_ended (thread_p, m_current_range_idx, m_page);
      }
    return slot_result::ERROR;
  }

  /* inlined into both callers: the key loop runs once per key, as it did inside scan_next_slot */
  inline __attribute__ ((ALWAYS_INLINE)) leaf_slot_walker::slot_result
  leaf_slot_walker::next_key (THREAD_ENTRY *thread_p, int *slot, bool ahead, key_read *out, int *read_keys)
  {
    INDX_SCAN_ID *isidp = &m_scan_id->s.isid;

    while (m_use_desc_index ? (*slot >= 1) : (*slot <= m_num_keys))
      {
	const int at = *slot;
	const int at_range_idx = m_current_range_idx;
	const int at_read_keys = *read_keys;
	/* ahead, the key it stops at is left unread: check_key_in_range may have moved m_current_range_idx, and the
	 * lookups read this slot again when they reach it, so it raises the error or signals the end then */
	auto stop = [&] (slot_result r)
	{
	  if (ahead)
	    {
	      *slot = at;
	      *read_keys = at_read_keys;
	      m_current_range_idx = at_range_idx;
	    }
	  return r;
	};
	RECDES rec;
	rec.data = nullptr;
	rec.area_size = -1;

	if (spage_get_record (thread_p, m_page, *slot, &rec, PEEK) != S_SUCCESS)
	  {
	    /* every slot from 1 to m_num_keys of a leaf holds a record: a failed read is an error, as in the serial scan.
	     * Skipped, it left its error set, for a later look at er_errid () to report somewhere else. */
	    assert (false);
	    m_use_desc_index ? (*slot)-- : (*slot)++;
	    return stop (stop_at_error (thread_p, ahead));
	  }

	/* fence keys duplicate adjacent-leaf keys; counting them double-inflates aggregate / group-by. */
	if (btree_leaf_record_is_fence (&rec))
	  {
	    m_use_desc_index ? (*slot)-- : (*slot)++;
	    continue;
	  }

	DB_VALUE key;
	db_make_null (&key);
	LEAF_REC leaf_rec_info;
	bool clear_key = false;
	int offset = 0;

	int rerr = btree_read_record (thread_p, m_btid_int, m_page, &rec, &key,
				      &leaf_rec_info, BTREE_LEAF_NODE,
				      &clear_key, &offset, COPY, nullptr);
	m_use_desc_index ? (*slot)-- : (*slot)++;

	if (rerr != NO_ERROR)
	  {
	    if (clear_key)
	      {
		pr_clear_value (&key);
	      }
	    return stop (stop_at_error (thread_p, ahead));
	  }

	(*read_keys)++;

	bool in_range = false;
	bool past_upper = false;
	int matched_range_idx = -1;
	int kr_err = check_key_in_range (&key, &in_range, &past_upper, &matched_range_idx);
	if (kr_err != NO_ERROR)
	  {
	    if (clear_key)
	      {
		pr_clear_value (&key);
	      }
	    return stop (stop_at_error (thread_p, ahead));
	  }

	if (!in_range)
	  {
	    if (clear_key)
	      {
		pr_clear_value (&key);
	      }
	    if (past_upper)
	      {
		if (!ahead)
		  {
		    m_input_handler->signal_chain_ended (thread_p, m_current_range_idx, m_page);
		  }
		return stop (slot_result::END);
	      }
	    continue;
	  }

	/* mirrors btree_apply_key_range_and_filter need_to_check_null (btree.c:16549–16614); ISS/ILS gated upstream. */
	if (matched_range_idx >= 0 && DB_VALUE_DOMAIN_TYPE (&key) == DB_TYPE_MIDXKEY)
	  {
	    key_val_range *kvr = &m_input_handler->get_key_val_ranges ()[matched_range_idx];
	    if (kvr->num_index_term > 0)
	      {
		DB_MIDXKEY *mkey = db_get_midxkey (&key);
		DB_VALUE ep;
		if (mkey != nullptr
		    && pr_midxkey_get_element_nocopy (mkey, kvr->num_index_term - 1, &ep, NULL, NULL) != NO_ERROR)
		  {
		    if (clear_key)
		      {
			pr_clear_value (&key);
		      }
		    return stop (stop_at_error (thread_p, ahead));
		  }
		if (mkey != nullptr)
		  {
		    if (DB_IS_NULL (&ep))
		      {
			bool allow_null = false;
			if (prm_get_bool_value (PRM_ID_ORACLE_STYLE_EMPTY_STRING) && ep.need_clear)
			  {
			    DB_TYPE etype = DB_VALUE_DOMAIN_TYPE (&ep);
			    if (QSTR_IS_ANY_CHAR_OR_BIT (etype) && ep.data.ch.medium.buf != nullptr)
			      {
				allow_null = true;	/* Oracle-style empty string */
			      }
			  }
			if (!allow_null)
			  {
			    if (clear_key)
			      {
				pr_clear_value (&key);
			      }
			    continue;
			  }
		      }
		    if (!DB_IS_NULL (&ep) && ep.need_clear)
		      {
			pr_clear_value (&ep);
		      }
		  }
	      }
	  }

	if (isidp->key_pred.pr_eval_fnc != nullptr && isidp->key_pred.pred_expr != nullptr)
	  {
	    FILTER_INFO key_filter;
	    memset (&key_filter, 0, sizeof (key_filter));
	    key_filter.scan_pred = &isidp->key_pred;
	    key_filter.scan_attrs = &isidp->key_attrs;
	    key_filter.val_list = m_scan_id->val_list;
	    key_filter.val_descr = m_vd;
	    key_filter.class_oid = &isidp->cls_oid;
	    key_filter.btree_attr_ids = isidp->bt_attr_ids;
	    key_filter.num_vstr_ptr = &isidp->num_vstr;
	    key_filter.vstr_ids = isidp->vstr_ids;
	    key_filter.btree_num_attrs = isidp->bt_num_attrs;
	    key_filter.func_idx_col_id = isidp->indx_info->func_idx_col_id;

	    DB_LOGICAL ev_res = eval_key_filter (thread_p, &key, 0, nullptr, &key_filter);
	    if (ev_res != V_TRUE)
	      {
		if (clear_key)
		  {
		    pr_clear_value (&key);
		  }
		if (ev_res == V_ERROR)
		  {
		    return stop (stop_at_error (thread_p, ahead));
		  }
		continue;
	      }
	  }

	/* qualified_keys (btree.c:25414: only after the key filter passes) is added by the caller with the OIDs */

	/* Gather leaf-resident OIDs only, after the leaf's OIDs in the scan's OID buffer; overflow pulled lazily after the
	 * leaf OIDs drain. */
	BTREE_ISCAN_OID_LIST *leaf_oids = isidp->oid_list;
	const int at_oids = leaf_oids->oid_cnt;
	leaf_collect_helper oid_helper;
	oid_helper.oids = leaf_oids;
	oid_helper.snapshot = isidp->scan_cache.mvcc_snapshot;

	bool record_stop = false;
	int proc_err = btree_record_process_objects (thread_p, m_btid_int, BTREE_LEAF_NODE,
		       &rec, offset, &record_stop,
		       collect_oid_callback, &oid_helper);
	if (proc_err != NO_ERROR)
	  {
	    leaf_oids->oid_cnt = at_oids;
	    if (clear_key)
	      {
		pr_clear_value (&key);
	      }
	    return stop (stop_at_error (thread_p, ahead));
	  }

	out->key = key;
	out->clear_key = clear_key;
	out->ovfl = leaf_rec_info.ovfl;
	return slot_result::QUALIFIED;
      }
    return slot_result::LEAF_END;
  }

  void
  leaf_slot_walker::clear_ahead ()
  {
    if (m_ahead_last.clear_key)
      {
	pr_clear_value (&m_ahead_last.key);
      }
    db_make_null (&m_ahead_last.key);
    m_ahead_last.clear_key = false;
    VPID_SET_NULL (&m_ahead_last.ovfl);
    /* read_leaf: the keys not handed out own their values */
    for (size_t i = m_ahead_head; i < m_ahead.size (); i++)
      {
	if (m_ahead[i].clear_key)
	  {
	    pr_clear_value (&m_ahead[i].key);
	  }
      }
    for (size_t i = m_chain_head; i < m_chains.size (); i++)
      {
	if (m_chains[i].clear_key)
	  {
	    pr_clear_value (&m_chains[i].key);
	  }
      }
    m_chains.clear ();
    m_chain_head = 0;
    m_unit_open = false;
    m_ahead.clear ();
    m_ahead_head = 0;
    if (m_scan_id != nullptr)
      {
	m_scan_id->s.isid.ahead_next = 0;
      }
    m_ahead_end = false;
    m_ahead_interrupted = false;
  }

  /* evaluates the next key of m_page ahead of the lookups; false when there is none to queue (end of the leaf, the
   * range's end, an error): the look-ahead ends there (m_ahead_end) and the lookups go on from m_ahead_slot, past the
   * keys it skipped */
  bool
  leaf_slot_walker::evaluate_ahead (THREAD_ENTRY *thread_p)
  {
    int slot = ahead_empty () ? m_current_slot : m_ahead_slot;
    int read_keys = 0;
    key_read k;

    if (next_key (thread_p, &slot, true, &k, &read_keys) != slot_result::QUALIFIED)
      {
	m_ahead_slot = slot;
	m_ahead_skipped_keys = read_keys;
	m_ahead_end = true;
	return false;
      }
    m_ahead.push_back ({ m_scan_id->s.isid.oid_list->oid_cnt, slot, read_keys, {}, false });
    if (!VPID_ISNULL (&k.ovfl))
      {
	/* the walk goes no further than a key with an overflow chain: its value is kept to publish the chain */
	m_ahead_last = k;
      }
    else if (k.clear_key)
      {
	pr_clear_value (&k.key);
      }
    m_ahead_slot = slot;
    return true;
  }

  void
  leaf_slot_walker::read_ahead (THREAD_ENTRY *thread_p)
  {
    INDX_SCAN_ID *isidp = &m_scan_id->s.isid;
    BTREE_ISCAN_OID_LIST *oids = isidp->oid_list;
    bool more = true;

    isidp->curr_oidno = m_drain_fsm->buffer_next () - 1;	/* the OID being looked up */
    if (isidp->curr_oidno + isidp->ahead_distance / 2 < isidp->ahead_next)
      {
	return;
      }

    /* the keys evaluated ahead extend the OID buffer to a window from the OID being looked up (only after a key whose
     * OIDs are all on the leaf: an overflow chain is drained before the next key), no more OIDs ahead of the lookups
     * than the buffer's max_oid_cnt (index_scan_oid_buffer_size), as a serial scan's buffer holds */
    while (oids->oid_cnt < isidp->curr_oidno + SCAN_INDEX_READ_AHEAD_NEXT (isidp)
	   && oids->oid_cnt - isidp->curr_oidno < oids->max_oid_cnt)
      {
	if (m_page == nullptr
	    || ! (ahead_empty () ? m_drain_fsm->next_is_next_key () : VPID_ISNULL (&m_ahead_last.ovfl))
	    || !evaluate_ahead (thread_p))
	  {
	    more = false;
	    break;
	  }
      }
    isidp->oids_count = oids->oid_cnt;

    /* a part of the lookup time, as in scan_next_index_scan (); the keys evaluated above are index time */
    const bool on_trace = thread_is_on_trace (thread_p);
    TSC_TICKS start_tick;
    if (on_trace)
      {
	tsc_getticks (&start_tick);
      }
    m_scan_id->scan_stats.read_ahead_pages += scan_index_read_ahead (thread_p, isidp, more);
    if (on_trace)
      {
	TSCTIMEVAL tv_diff;
	tsc_end_time_usec (&tv_diff, start_tick);
	TSC_ADD_TIMEVAL (m_scan_id->scan_stats.elapsed_lookup, tv_diff);
      }
  }

  bool
  leaf_slot_walker::read_leaf (THREAD_ENTRY *thread_p)
  {
    BTREE_ISCAN_OID_LIST *oids = m_scan_id->s.isid.oid_list;
    int slot = m_current_slot;
    slot_result r;

    assert (ahead_empty () && m_chains.empty ());
    pgbuf_get_vpid (m_page, &m_unit_vpid);
    m_unit_lsa = *pgbuf_get_lsa (m_page);
    oids->oid_cnt = 0;
    m_unit_next_oid = 0;
    m_scan_id->s.isid.ahead_next = 0;
    for (;;)
      {
	key_read k;
	int read_keys = 0;
	const int at_oids = oids->oid_cnt;

	db_make_null (&k.key);
	/* an error ends the scan here, the range's end is signaled here: the leaf is not read again */
	r = next_key (thread_p, &slot, false, &k, &read_keys);
	m_scan_id->scan_stats.read_keys += read_keys;
	if (r != slot_result::QUALIFIED)
	  {
	    break;
	  }
	if (!VPID_ISNULL (&k.ovfl))
	  {
	    /* its record's objects are read with its chain, under one latch on the leaf (read_key_chain ()) */
	    oids->oid_cnt = at_oids;
	    m_chains.push_back ({ k.key, k.clear_key, (INT16) (m_use_desc_index ? slot + 1 : slot - 1),
				  m_current_range_idx });
	  }
	else if (m_is_covering)
	  {
	    /* the covered columns are read from the key when its rows are handed out */
	    m_ahead.push_back ({ oids->oid_cnt, slot, 0, k.key, k.clear_key });
	  }
	else
	  {
	    if (k.clear_key)
	      {
		pr_clear_value (&k.key);
	      }
	    m_ahead.push_back ({ oids->oid_cnt, slot, 0, {}, false });
	  }
      }
    m_current_slot = slot;
    /* the range's end and an error let it go already (signal_chain_ended ()) */
    release_leaf (thread_p);
    if (r == slot_result::ERROR)
      {
	clear_ahead ();
	return false;
      }
    m_unit_open = true;
    return true;
  }

  SCAN_CODE
  leaf_slot_walker::scan_next_released (THREAD_ENTRY *thread_p)
  {
    if (m_slot_key_valid && m_slot_clear_key)
      {
	pr_clear_value (&m_slot_key);
      }
    m_slot_key_valid = false;
    m_slot_clear_key = false;

    if (m_page != nullptr && !read_leaf (thread_p))
      {
	return S_ERROR;
      }
    assert (m_page == nullptr);

    while (m_unit_open)
      {
	if (!ahead_empty ())
	  {
	    ahead_key &a = m_ahead[m_ahead_head++];
	    const int begin = m_unit_next_oid;

	    m_unit_next_oid = a.end;
	    m_scan_id->scan_stats.qualified_keys++;
	    m_scan_id->scan_stats.key_qualified_rows += a.end - begin;
	    m_scan_id->scan_stats.read_rows += a.end - begin;
	    if (m_is_covering)
	      {
		m_slot_key = a.key;
		m_slot_key_valid = true;
		m_slot_clear_key = a.clear_key;
		a.clear_key = false;
	      }
	    begin_key_record ();
	    VPID no_ovfl = VPID_INITIALIZER;
	    m_drain_fsm->begin_leaf_drain (begin, a.end, no_ovfl);
	  }
	else if (m_chain_head < m_chains.size ())
	  {
	    chain_key &c = m_chains[m_chain_head++];

	    m_scan_id->scan_stats.qualified_keys++;
	    m_slot_key = c.key;
	    m_slot_key_valid = true;
	    m_slot_clear_key = c.clear_key;
	    c.clear_key = false;
	    m_current_range_idx = c.range_idx;
	    begin_key_record ();
	    if (m_drain_fsm->begin_key_chain (thread_p, m_unit_vpid, m_unit_lsa, c.slot) != S_SUCCESS)
	      {
		clear_ahead ();
		return S_ERROR;
	      }
	  }
	else
	  {
	    clear_ahead ();
	    break;
	  }

	SCAN_CODE drain_sc = m_drain_fsm->drain_next_oid (thread_p);
	if (drain_sc != S_END)
	  {
	    return drain_sc;
	  }
      }
    return S_END;
  }

  /* Walk remaining slots on m_page until a row qualifies (delegates OID drain to FSM). */
  SCAN_CODE
  leaf_slot_walker::scan_next_slot (THREAD_ENTRY *thread_p)
  {
    if (m_input_handler->leaf_released ())
      {
	return scan_next_released (thread_p);
      }

    /* Clear previous slot's key if any. */
    if (m_slot_key_valid && m_slot_clear_key)
      {
	pr_clear_value (&m_slot_key);
      }
    m_slot_key_valid = false;
    m_slot_clear_key = false;

    for (;;)
      {
	key_read k;
	int read_keys = 0;
	int begin = 0;
	int end = 0;

	db_make_null (&k.key);
	if (!ahead_empty ())
	  {
	    const ahead_key &a = m_ahead[m_ahead_head++];

	    begin = m_drain_fsm->buffer_end ();
	    end = a.end;
	    m_current_slot = a.next_slot;
	    read_keys = a.read_keys;
	    if (ahead_empty ())
	      {
		m_ahead.clear ();
		m_ahead_head = 0;
		k = m_ahead_last;
		db_make_null (&m_ahead_last.key);
		m_ahead_last.clear_key = false;
		VPID_SET_NULL (&m_ahead_last.ovfl);
	      }
	  }
	else
	  {
	    if (m_ahead_end)
	      {
		/* the look-ahead stopped at m_ahead_slot: the slots it skipped are not read again */
		m_current_slot = m_ahead_slot;
		m_scan_id->scan_stats.read_keys += m_ahead_skipped_keys;
		m_ahead_end = false;
	      }
	    m_scan_id->s.isid.oid_list->oid_cnt = 0;
	    slot_result r = next_key (thread_p, &m_current_slot, false, &k, &read_keys);
	    m_scan_id->scan_stats.read_keys += read_keys;
	    if (r == slot_result::LEAF_END)
	      {
		break;
	      }
	    if (r == slot_result::END)
	      {
		return S_END;
	      }
	    if (r == slot_result::ERROR)
	      {
		return S_ERROR;
	      }
	    end = m_scan_id->s.isid.oid_list->oid_cnt;
	    read_keys = 0;
	    m_scan_id->s.isid.ahead_next = 0;
	  }

	/* a key's counters are added when its OIDs are looked up, also when it was evaluated ahead */
	m_scan_id->scan_stats.read_keys += read_keys;
	m_scan_id->scan_stats.qualified_keys++;
	m_scan_id->scan_stats.key_qualified_rows += end - begin;
	m_scan_id->scan_stats.read_rows += end - begin;

	/* Save the key for process_oid (covering-index PEEK reads via btree_attrinfo_read_dbvalues). */
	m_slot_key = k.key;
	m_slot_key_valid = true;
	m_slot_clear_key = k.clear_key;
	begin_key_record ();

	/* Hand the OID buffer + pending overflow chain head to the FSM; try_publish happens after leaf-OID drain. */
	m_drain_fsm->begin_leaf_drain (begin, end, k.ovfl);

	SCAN_CODE drain_sc = m_drain_fsm->drain_next_oid (thread_p);
	if (drain_sc != S_END)
	  {
	    return drain_sc;
	  }
	/* S_END from drain — advance to next slot. */
      }

    /* Page exhausted; chain-walk naturally — do NOT signal chain_ended (leaf_ended stays false so next fetch fixes m_current_leaf_vpid).
     * Keep m_page: the dispatcher releases it, or set_page does once the next leaf is fixed. */
    return S_END;
  }
}
