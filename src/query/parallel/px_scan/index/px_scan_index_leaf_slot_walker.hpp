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
 * px_scan_index_leaf_slot_walker.hpp
 */

#ifndef _PX_SCAN_INDEX_LEAF_SLOT_WALKER_HPP_
#define _PX_SCAN_INDEX_LEAF_SLOT_WALKER_HPP_

#include "btree.h"
#include "dbtype.h"
#include "query_evaluator.h"
#include "memory_segment.h"
#include "scan_manager.h"
#include "storage_common.h"

#include <vector>

struct scan_bitmap_worker;

namespace parallel_scan
{
  class input_handler_index;
}

namespace parallel_index_scan
{
  class overflow_drain_fsm;

  /* (D) per-worker leaf-page walker: slot loop + range/filter check + collect leaf OIDs + process_oid.
   * Owns m_page (READ-latched leaf), m_slot_key, and per-leaf cursor state. */
  class leaf_slot_walker
  {
      friend class overflow_drain_fsm;     /* FSM pokes m_page/m_slot_key* + calls process_oid. */

    public:
      leaf_slot_walker ();

      /* main-thread (after slot_iterator initialize): wire dependencies. */
      void wire (SCAN_ID *scan_id, val_descr *vd, parallel_scan::input_handler_index *handler,
		 overflow_drain_fsm *fsm);
      void unwire ();

      /* slot_iterator::set_input_handler is called AFTER initialize, so handler arrives late;
       * use this to plumb it through to the walker without re-wiring scan_id/vd. */
      void set_input_handler (parallel_scan::input_handler_index *handler)
      {
	m_input_handler = handler;
      }

      /* adopts pre-fixed READ leaf; slot_hint = descent's leaf-slot or NULL_SLOTID (default 1 asc / num_keys desc). */
      int set_page (THREAD_ENTRY *thread_p, PAGE_PTR page, INT16 slot_hint);

      /* Reset page/key cursor; unfix m_page if still held. */
      void cleanup_on_reset (THREAD_ENTRY *thread_p);

      /* unfixes m_page through the dispatcher, which must know when the frontier leaf goes away. */
      void release_leaf (THREAD_ENTRY *thread_p);

      /* a leaf is being walked: held, or read and let go with keys of it still to hand out */
      bool in_leaf () const
      {
	return m_page != nullptr || m_unit_open;
      }

      /* the leaf this worker holds until its next leaf is fixed; get_next_page_with_fix may release it. */
      PAGE_PTR &held_leaf ()
      {
	return m_page;
      }

      /* Sole resetter of m_current_range_idx — called by slot_iterator only on fetch's descent branch (range_idx >= 0). */
      void set_range_idx (int idx)
      {
	m_current_range_idx = idx;
      }

      /* Walk remaining slots on current leaf page; on each qualified key, hand OID buffer to FSM and drive its drain.
       * Returns S_SUCCESS on a qualified row, S_END when page exhausted, S_ERROR on failure. */
      SCAN_CODE scan_next_slot (THREAD_ENTRY *thread_p);

      /* Process a single OID (covering / non-covering paths). Used by FSM during drain. */
      SCAN_CODE process_oid (THREAD_ENTRY *thread_p, OID *oid);

      /* bitmap heap scan, index step: while set, process_oid records the OID with the worker's marks instead of
       * reading the heap */
      void set_bitmap_worker (scan_bitmap_worker *worker)
      {
	m_bm_worker = worker;
      }

      /* bitmap heap scan, heap step: fix a recorded page before its rows are read; false: the page is gone */
      int fix_bitmap_page (THREAD_ENTRY *thread_p, const VPID *vpid, bool *is_fixed);
      /* ... a row recorded on that page: its heap lookup on the page held, without one more fix of it per row, or
       * the row as the copy of the page holds it (copy_recdes, scan_bitmap_copy_home ()) */
      SCAN_CODE process_bitmap_row (THREAD_ENTRY *thread_p, OID *oid, RECDES *copy_recdes);
      /* ... and let the page go: a scan that does not keep its last page fixed ends with none */
      void release_bitmap_page (THREAD_ENTRY *thread_p);
      bool keeps_bitmap_page () const
      {
	return m_scan_id->s.isid.bitmap_keep_page;
      }
      HEAP_SCANCACHE *heap_scan_cache ()
      {
	return &m_scan_id->s.isid.scan_cache;
      }
      /* ... a scan that keeps no page still keeps it over its own filter when no expression of its node starts a
       * statement or waits: the page goes when a row leaves the scan, not with each row the filter drops */
      void set_filter_keeps_page (bool keeps)
      {
	m_filter_keeps_page = keeps;
      }

      /* a key record starts (a new slot, or a helper session on another key's overflow chain): a group by skip scan
       * compares its group key only here (CBRD-27664), and the covered key is decoded again */
      void begin_key_record ()
      {
	INDX_GBY_SKIP *gby = m_scan_id->s.isid.gby_skip;

	m_key_values_ready = false;
	if (gby != nullptr)
	  {
	    gby->key_start = true;
	  }
      }

      /* before the lookup of the OID the drain just took: the heap pages of the OIDs that follow it in lookup order
       * go to the OS, a window ahead (the rest of this key, then the keys evaluated ahead on this leaf) */
      void read_ahead (THREAD_ENTRY *thread_p);

      /* the OIDs that follow start a new sequence (an overflow page, a new leaf) */
      void restart_read_ahead ()
      {
	m_scan_id->s.isid.ahead_next = 0;
      }

      /* drops the keys evaluated ahead: their values are cleared, their slots are read again if the walk goes on */
      void clear_ahead ();

      /* no key evaluated ahead is waiting for its lookups */
      bool ahead_empty () const
      {
	return m_ahead_head == m_ahead.size ();
      }

    private:
      /* a key next_key returned: its value (COPY) and its overflow chain; its leaf OIDs are in the drain's buffer */
      struct key_read
      {
	DB_VALUE key;
	bool clear_key = false;
	VPID ovfl = VPID_INITIALIZER;
      };

      /* a key evaluated ahead of the lookups: it qualified, nothing of it is reported yet */
      struct ahead_key
      {
	int end;                                      /* its OIDs end here in the scan's OID buffer */
	int next_slot;                                /* the slot after this key */
	int read_keys;                                /* keys read since the key before it, itself included */
	DB_VALUE key;                                 /* read_leaf, covering scan: the key's value (COPY) */
	bool clear_key;
      };

      /* read_leaf: a key with an overflow chain; its objects are read with the chain, after the leaf's other keys */
      struct chain_key
      {
	DB_VALUE key;
	bool clear_key;
	INT16 slot;                                   /* where it was on the leaf */
	int range_idx;                                /* its range */
      };

      enum class slot_result
      {
	QUALIFIED,
	LEAF_END,                                     /* no key left on m_page */
	END,                                          /* past this worker's range */
	ERROR
      };

      int check_key_in_range (DB_VALUE *key, bool *in_range, bool *past_upper, int *matched_range_idx);

      /* reads the keys of m_page from *slot on (range, key filter) until one qualifies, with its visible OIDs; *slot
       * moves past it and *read_keys counts the keys read. Ahead: an error is cleared and the range's end is not
       * signaled; *slot, *read_keys and the range stay at that key, which the lookups read again when they reach it */
      slot_result next_key (THREAD_ENTRY *thread_p, int *slot, bool ahead, key_read *out, int *read_keys);
      slot_result stop_at_error (THREAD_ENTRY *thread_p, bool ahead);
      bool evaluate_ahead (THREAD_ENTRY *thread_p);

      /* a scan whose workers let their leaf go (input_handler_index::leaf_released ()): reads every key left on m_page
       * (range, key filter, visible OIDs) into the keys to hand out and lets the leaf go; false: an error */
      bool read_leaf (THREAD_ENTRY *thread_p);
      /* ... and scan_next_slot of such a scan: the next row of the keys read_leaf queued, then of the chains */
      SCAN_CODE scan_next_released (THREAD_ENTRY *thread_p);

      /* the heap row of a non-covering lookup, as the snapshot sees it, through finish_heap_row */
      SCAN_CODE lookup_heap_row (THREAD_ENTRY *thread_p, OID *oid, RECDES *copy_recdes = nullptr);
      /* data filter and the rest of the columns of a heap row the snapshot sees; S_END: filtered out */
      SCAN_CODE finish_heap_row (THREAD_ENTRY *thread_p, OID *oid, RECDES *heap_recdes);

      /* btree_key_process_objects callback (leaf-side gather). */
      static int collect_oid_callback (THREAD_ENTRY *thread_p, BTID_INT *btid_int, RECDES *record,
				       char *object_ptr, OID *oid, OID *class_oid,
				       BTREE_MVCC_INFO *mvcc_info, bool *stop, void *args);

      SCAN_ID *m_scan_id;
      val_descr *m_vd;
      BTID_INT *m_btid_int;                          /* shared, read-only — from input_handler. */
      parallel_scan::input_handler_index *m_input_handler;
      overflow_drain_fsm *m_drain_fsm;               /* borrowed; begin_leaf_drain target + drain entry. */

      PAGE_PTR m_page;
      int m_num_keys;
      int m_current_slot;                            /* 1-indexed. */
      int m_current_range_idx;                       /* m_key_val_ranges owned by input_handler. */
      bool m_is_covering;
      bool m_use_desc_index;

      DB_VALUE m_slot_key;                           /* retained across OID drain. */
      bool m_slot_key_valid;
      bool m_slot_clear_key;                          /* needs pr_clear_value. */
      bool m_key_values_ready;                        /* the scan values hold this key record's covered key. */

      /* keys of m_page evaluated ahead, in lookup order: [m_ahead_head, size); emptied (capacity kept) once drained. */
      cubmem::vector<ahead_key> m_ahead;
      size_t m_ahead_head;
      key_read m_ahead_last;                          /* the last key's value when it has an overflow chain. */
      int m_ahead_slot;                               /* the slot after the last key of m_ahead, or where it stopped. */
      bool m_ahead_end;                               /* evaluate_ahead found no more key to queue on m_page. */
      int m_ahead_skipped_keys;                       /* read_keys of the slots skipped before that stop. */
      bool m_ahead_interrupted;                       /* evaluate_ahead took the query's interrupt. */
      /* read_leaf: the leaf's keys are in m_ahead (all of them, [m_ahead_head, size) to hand out) and m_chains */
      cubmem::vector<chain_key> m_chains;
      size_t m_chain_head;
      bool m_unit_open;                               /* the leaf was read and let go; keys of it are left. */
      VPID m_unit_vpid;                               /* that leaf ... */
      LOG_LSA m_unit_lsa;                             /* ... as it was read. */
      int m_unit_next_oid;                            /* the next key's OIDs start here in the OID buffer. */
      scan_bitmap_worker *m_bm_worker;      /* bitmap heap scan, index step: OIDs are recorded here. */
      bool m_filter_keeps_page;                       /* set_filter_keeps_page (). */
      int m_bm_sector_hint;                           /* sector of the last mark. */
  };
}

#endif /* _PX_SCAN_INDEX_LEAF_SLOT_WALKER_HPP_ */
