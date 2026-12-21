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
 * px_scan_input_handler_list.hpp
 */

#ifndef _PX_SCAN_INPUT_HANDLER_LIST_HPP_
#define _PX_SCAN_INPUT_HANDLER_LIST_HPP_

#include "px_interrupt.hpp"
#include "query_list.h"
#include "query_manager.h"
#include "scan_manager.h"

#include <atomic>
#include <vector>

namespace parallel_scan
{
  class input_handler_list
  {
      using interrupt = parallel_query::interrupt;
      using err_messages_with_lock = parallel_query::err_messages_with_lock;

    public:
      input_handler_list (interrupt *interrupt_p, err_messages_with_lock *err_messages_p)
	: m_sector_scan (),
	  m_list_id (nullptr),
	  m_interrupt_p (interrupt_p),
	  m_err_messages_p (err_messages_p),
	  m_ranges (),
	  m_next_range (0)
      {
      }

      /* keep_order: each worker reads one range of consecutive pages, range k after range k - 1 in the list */
      int init_on_main (THREAD_ENTRY *thread_p, QFILE_LIST_ID *list_id, int parallelism, bool keep_order);

      /* single READ-latch fix; out_page ownership transfers to caller on S_SUCCESS. */
      SCAN_CODE get_next_page_with_fix (THREAD_ENTRY *thread_p,
					PAGE_PTR &out_page,
					QMGR_TEMP_FILE *&out_tfile);

      int initialize (THREAD_ENTRY *thread_p, HFID *hfid, SCAN_ID *scan_id);
      int finalize (THREAD_ENTRY *thread_p);

      /* manager must call before destruction (implicit dtor lacks THREAD_ENTRY); idempotent. */
      void cleanup_on_main (THREAD_ENTRY *thread_p);

      QFILE_LIST_ID *get_list_id ()
      {
	return m_list_id;
      }

      bool keeps_order () const
      {
	return !m_ranges.empty ();
      }

      int get_range_count () const
      {
	return (int) m_ranges.size ();
      }

      /* the range this worker took in initialize (), -1 without keep_order */
      int get_worker_range () const
      {
	return m_tl_range;
      }

      int get_claimed_range_count () const
      {
	return m_next_range.load (std::memory_order_acquire);
      }

    private:
      /* a range ends before page end_rank (counted among the pages of the sector) of sector end_sidx */
      struct page_range
      {
	int begin_sidx;
	int begin_rank;
	int end_sidx;
	int end_rank;
      };

      void split_ranges (int parallelism);
      UINT64 range_bitmap (const page_range &range, int sidx) const;

      QFILE_LIST_SECTOR_SCAN_INFO m_sector_scan;

      QFILE_LIST_ID *m_list_id;
      interrupt *m_interrupt_p;
      err_messages_with_lock *m_err_messages_p;
      std::vector<page_range> m_ranges;
      std::atomic<int> m_next_range;

      thread_local static UINT64 m_tl_bitmap;
      thread_local static VSID m_tl_vsid;
      thread_local static QMGR_TEMP_FILE *m_tl_current_tfile;
      thread_local static bool m_tl_is_membuf_worker;
      thread_local static int m_tl_membuf_pageid;
      thread_local static int m_tl_range;
      thread_local static int m_tl_next_sidx;
  };
}

#endif /* _PX_SCAN_INPUT_HANDLER_LIST_HPP_ */
