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
 * px_scan_task.hpp
 */

#ifndef _PX_SCAN_TASK_HPP_
#define _PX_SCAN_TASK_HPP_

#include "query_manager.h"
#include "query_executor.h"
#include "thread_entry_task.hpp"
#include "px_scan_result_handler.hpp"
#include "px_scan_trace_handler.hpp"
#include "px_interrupt.hpp"
#include "px_worker_manager.hpp"
#include "px_scan_pre_execution_info.hpp"
#include "px_scan_type.hpp"
#include "runtime_memory.h"
#include "thread_manager.hpp"

#include <vector>

namespace parallel_scan
{
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  class task : public cubthread::entry_task
  {
      using interrupt = parallel_query::interrupt;
      using err_messages_with_lock = parallel_query::err_messages_with_lock;
      using worker_manager = parallel_query::worker_manager;
      using input_handler_t = typename scan_traits<ST>::input_handler_type;
      using slot_iterator_t = typename scan_traits<ST>::slot_iterator_type;
    public:
      task (THREAD_ENTRY *parent_thread_p, QMGR_QUERY_ENTRY *query_entry, result_handler<result_type> *result_handler,
	    input_handler_t *input_handler,
	    interrupt *interrupt, err_messages_with_lock *err_messages, val_descr *vd, trace_handler *trace_handler,
	    worker_manager *worker_manager, int xasl_id, HFID hfid, OID cls_oid, bool is_fixed, bool is_grouped,
	    bool is_cached_scan, bool uses_xasl_clone, XASL_NODE *orig_xasl, pre_execution_info *pre_exec_info)
	: m_parent_thread_p (parent_thread_p),
	  m_rtmem_account ((query_entry != nullptr && query_entry->qctx != nullptr)
			   ? rtmem_qctx_get_account (query_entry->qctx)
			   : rtmem_heap_get_account ((thread_get_thread_entry_info () != nullptr)
			       ? thread_get_thread_entry_info ()->private_heap_id
			       : parent_thread_p->private_heap_id)),
	  m_query_entry (query_entry),
	  m_xasl_cache_entry (nullptr),
	  m_xasl_clone ({nullptr, nullptr}),
      m_orig_xasl (orig_xasl),
      m_xasl_tree (nullptr),
      m_xasl_unpack_info (nullptr),
      m_xasl_id (xasl_id),
      m_hfid (hfid),
      m_cls_oid (cls_oid),
      m_xasl (nullptr),
      m_scan_id (nullptr),
      m_slot_iterator (),
      m_result_handler (result_handler),
      m_input_handler (input_handler),
      m_interrupt (interrupt),
      m_err_messages (err_messages),
      m_trace_handler (trace_handler),
      m_orig_vd (vd),
      m_vd (nullptr),
      m_xasl_state (nullptr),
      m_scan_func_ptr (nullptr),
      m_batch_gby (nullptr),
      m_batch_rows (false),
      m_drain_stop (nullptr),
      m_pre_execution_info (pre_exec_info),
      m_injected_precomps (),
      m_borrowed_ctes (),
      m_is_fixed (is_fixed),
      m_is_grouped (is_grouped),
      m_is_cached_scan (is_cached_scan),
      m_uses_xasl_clone (uses_xasl_clone),
      m_run_nonlinked_dptr (false),
      m_handlers_initialized (false),
      m_worker_manager (worker_manager)
      {
      }
      ~task();
      virtual void execute (cubthread::entry &thread_ref) override;
      virtual void retire () override;

    private:
      THREAD_ENTRY *m_parent_thread_p;
      rtmem_query_account_t *m_rtmem_account;
      QMGR_QUERY_ENTRY *m_query_entry;
      XASL_CACHE_ENTRY *m_xasl_cache_entry;
      XASL_CLONE m_xasl_clone;
      XASL_NODE *m_orig_xasl;		/* for dptr trace. */
      XASL_NODE *m_xasl_tree;
      XASL_UNPACK_INFO *m_xasl_unpack_info;
      int m_xasl_id;
      HFID m_hfid;
      OID m_cls_oid;
      XASL_NODE *m_xasl;
      SCAN_ID *m_scan_id;
      slot_iterator_t m_slot_iterator;
      result_handler<result_type> *m_result_handler;
      input_handler_t *m_input_handler;
      interrupt *m_interrupt;
      err_messages_with_lock *m_err_messages;
      trace_handler *m_trace_handler;
      val_descr *m_orig_vd;
      val_descr *m_vd;
      xasl_state *m_xasl_state;
      UINTPTR *m_scan_func_ptr;
      QEXEC_BATCH_GBY *m_batch_gby;	/* the page batch's hash GROUP BY node, kept across the worker's pages */
      bool m_batch_rows;		/* the batch runs the filter only: the kept rows go through row_body () */
      bool *m_drain_stop;		/* drain_slot_oids ()'s stop, for a row the rows node hands to row_body (): a reference into
				 * that call's frame, valid only inside its page batch block -- emit_row_body () is reached from
				 * the expr_chunk_push () of that block alone, never from a rows node consumed elsewhere */
      pre_execution_info *m_pre_execution_info;
      std::vector<pre_execution_info::injected_precomp> m_injected_precomps;
      /* the clone's CTEs that read the leader's results (bind_cte_lists ()), given back before the clone is cleared */
      std::vector<pre_execution_info::borrowed_cte> m_borrowed_ctes;
      bool m_is_fixed;
      bool m_is_grouped;
      bool m_is_cached_scan;	/* from manager, propagated to scan_open_heap_scan */
      bool m_uses_xasl_clone;
      bool m_run_nonlinked_dptr;
      bool m_handlers_initialized;	/* write_initialize () reached; finalize () may finalize the handlers */
      TSC_TICKS m_start_tick;

      struct scan_fixes
      {
	UINT64 fetches;
	UINT64 ioreads;
	UINT64 fetch_time;
	OOS_READ_STATS oos_reads;
      };
      /* trace only: the scan's own page fixes, counted around the page and slot reads the way
       * scan_next_scan_local () counts a serial scan; the NL inner scans, dptr subqueries and result
       * writes a worker runs per row stay outside, as they do for a serial scan */
      scan_fixes m_scan_fixes;
      scan_fixes m_bitmap_fixes;	/* the scan's own fixes of a bitmap heap scan's heap step */
      bool m_bitmap_heap_step;	/* add_scan_fixes () counts into m_bitmap_fixes */

      worker_manager *m_worker_manager;

      int initialize (cubthread::entry &thread_ref);
      int finalize (cubthread::entry &thread_ref);
      int clone_xasl (cubthread::entry &thread_ref);
      void loop (cubthread::entry &thread_ref);
      SCAN_CODE drain_slot_oids (cubthread::entry &thread_ref, bool &stop);
      SCAN_CODE row_body (cubthread::entry &thread_ref, bool &stop);
      SCAN_CODE join_rows (cubthread::entry &thread_ref, bool &stop);
      static int emit_row (cubthread::entry *thread_p, void *arg);
      static int emit_row_body (cubthread::entry *thread_p, void *arg);
      static QFILE_LIST_ID *gby_list (void *arg);
      static void gby_sync (void *arg);
      scan_fixes read_fixes (cubthread::entry &thread_ref);
      void add_scan_fixes (cubthread::entry &thread_ref, const scan_fixes &since);
      /* INDEX-only: after leaf supply exhausted, help drain remaining shared overflow chains. No-op otherwise. */
      void drain_late_joiner_chains (cubthread::entry &thread_ref, bool &stop);
      /* INDEX-only, bitmap heap scan: read the heap pages the index step recorded. No-op otherwise. */
      void bitmap_heap_step (cubthread::entry &thread_ref, bool &stop);

      /* the clone's list subqueries of IN or NOT IN terms: the leader's hashes, lent and given back */
      template <typename Fn> int for_each_lookup_subquery (Fn fn);
      int bind_lookup_lists ();
      void unbind_lookup_lists ();
      void merge_lookup_stats ();
      xasl_node *find_leader_subquery (const xasl_node *clone_subquery) const;
  };
}

#endif /*_PX_SCAN_TASK_HPP_ */
