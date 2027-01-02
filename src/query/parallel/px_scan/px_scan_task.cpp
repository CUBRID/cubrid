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
 * px_scan_task.cpp - derived from cubthread::entry_task
 */

#include "px_scan_task.hpp"
#include "error_code.h"
#include "error_manager.h"
#include "expr_batch.h"
#include "heap_file.h"
#include "storage_common.h"
#include "xasl.h"
#include "xasl_cache.h"
#include "xasl_iteration.hpp"
#include "query_executor.h"
#include "stream_to_xasl.h"
#include "xasl_unpack_info.hpp"
#include "memoize.hpp"
#include "scan_manager.h"
#include "partition_sr.h"
#include "object_primitive.h"
#include "query_aggregate.hpp"
#include "query_hash_join.h"
#include "query_hash_lookup.hpp"
#include "query_opfunc.h"
#include "scope_exit.hpp"
#include "page_buffer.h"
#include "runtime_memory.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_scan
{
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::execute (cubthread::entry &thread_ref)
  {
    int err_code;
    auto done_guard = make_scope_exit ([this] ()
    {
      if constexpr (result_type == RESULT_TYPE::BUILDVALUE_OPT)
	{
	  m_result_handler->signal_worker_done ();
	}
    });
    bool is_worker = (&thread_ref != m_parent_thread_p);
    rtmem_query_ctx_t *qctx = (m_query_entry != nullptr) ? m_query_entry->qctx : nullptr;
    rtmem_worker_guard mem_guard (is_worker ? thread_ref.private_heap_id : 0,
				  is_worker ? m_rtmem_account : nullptr,
				  is_worker ? qctx : nullptr,
				  is_worker && (thread_ref.m_px_orig_thread_entry == nullptr));
#if !defined (NDEBUG)
    if (is_worker)
      {
	thread_ref.work = m_parent_thread_p->work;
	thread_ref.push_resource_tracks ();
      }
    /* before mem_guard clears the heap */
    auto track_guard = make_scope_exit ([&thread_ref, is_worker] ()
    {
      if (is_worker)
	{
	  thread_ref.pop_resource_tracks ();
	}
    });
#endif // !NDEBUG
    err_code = initialize (thread_ref);
    if (err_code != NO_ERROR)
      {
	m_err_messages->move_top_error_message_to_this();
	m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	/* release what initialize () already acquired: the XASL clone and its cache entry fix above all */
	finalize (thread_ref);
	return;
      }
    loop (thread_ref);
    finalize (thread_ref);
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::retire()
  {
    parallel_query::worker_manager *wm = m_worker_manager;
    rtmem_query_ctx_t *qctx = m_query_entry->qctx;
    assert (qctx != nullptr);
    /* Destroy & free BEFORE pop_task () so wait_workers () cannot destroy qctx while rtmem_free runs. */
    this->~task ();
    rtmem_free (rtmem_qctx_to_heap_id (qctx), this);
    wm->pop_task ();
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  task<result_type, ST>::~task()
  {
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  int task<result_type, ST>::initialize (cubthread::entry &thread_ref)
  {
    int err_code = NO_ERROR;
    HEAP_SCAN_ID *hsidp;
    access_spec_node *spec;
    CLS_SPEC_TYPE *cls;
    int level;
    xasl_node *xptr;

    thread_ref.m_px_orig_thread_entry = m_parent_thread_p;
    thread_ref.conn_entry = m_parent_thread_p->conn_entry;
    thread_ref.tran_index = m_parent_thread_p->tran_index;
    thread_ref.on_trace = m_parent_thread_p->on_trace;
    /* ;plan detail: trace_handler::add_expr_compile_dump () reports this clone's compiled programs only under it, and
     * the worker's entry starts with it off (CBRD-28748); finalize () turns it off again for the next task */
    thread_ref.trace_plan_detail = m_parent_thread_p->trace_plan_detail;

    /* the worker keeps its own statistics whenever anyone reads them, trace or not; finalize () hands them over */
    if (perfmon_parallel_stats_needed (&thread_ref))
      {
	perfmon_initialize_parallel_stats (&thread_ref);
      }
    m_scan_fixes = {};
    m_bitmap_fixes = {};
    m_bitmap_heap_step = false;
    if (thread_ref.on_trace)
      {
	tsc_getticks (&m_start_tick);
      }

    err_code = clone_xasl (thread_ref);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    /* inject precomputed scalar values and table subquery lists into this block and any enclosing parent block
     * linked via precomp_parent. */
    err_code = m_pre_execution_info->inject_precomp_into_clone (m_xasl, m_injected_precomps);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    /* after clone_xasl () made the clone and before the worker's scan evaluates a term, so every lookup of the clone
     * reads the leader's hash */
    err_code = bind_lookup_lists ();
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    err_code = m_pre_execution_info->bind_cte_lists (m_xasl_state->xasl, m_borrowed_ctes);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    if constexpr (ST != SCAN_TYPE::LIST)
      {
	hsidp = &m_scan_id->s.hsid;
      }
    m_scan_id->vd = m_vd;
    spec = m_xasl->spec_list;
    cls = &spec->s.cls_node;
    m_xasl->curr_spec = m_xasl->spec_list;

    for (xptr = m_xasl, level = 0; xptr != NULL; xptr = xptr->scan_ptr, level++)
      {
	if (level == 0)
	  {
	    if constexpr (ST == SCAN_TYPE::LIST)
	      {
		LIST_SPEC_TYPE *list_node = &spec->s.list_node;
		err_code = scan_open_list_scan (&thread_ref, m_scan_id,
						false, spec->single_fetch, spec->s_dbval,
						m_xasl->val_list, m_vd,
						m_input_handler->get_list_id (),
						list_node->list_regu_list_pred, spec->where_pred,
						list_node->list_regu_list_rest, list_node->list_regu_list_build,
						list_node->list_regu_list_probe,
						list_node->hash_list_scan_yn);
		if (err_code != NO_ERROR)
		  {
		    return err_code;
		  }
		err_code = scan_start_scan (&thread_ref, m_scan_id);
	      }
	    else if constexpr (ST == SCAN_TYPE::INDEX)
	      {
		/* clone_xasl restores parent compile-time BTID from XASL stream; override with partition BTID */
		if (spec->indexptr != nullptr && m_input_handler != nullptr)
		  {
		    INDX_INFO *part_indx_info = m_input_handler->get_indx_info ();
		    if (part_indx_info != nullptr)
		      {
			BTID_COPY (&spec->indexptr->btid, &part_indx_info->btid);
		      }
		  }
		bool iscan_oid_order = m_scan_id->s.isid.iscan_oid_order;
		err_code = scan_open_index_scan (&thread_ref, m_scan_id, false, false, false, S_SELECT,
						 m_is_fixed, m_is_grouped, spec->single_fetch, spec->s_dbval,
						 m_xasl->val_list, m_vd, spec->indexptr, &m_cls_oid, &m_hfid,
						 cls->cls_regu_list_key, spec->where_key,
						 cls->cls_regu_list_pred, spec->where_pred,
						 cls->cls_regu_list_rest, spec->where_range,
						 cls->cls_regu_list_range, cls->cls_output_val_list,
						 cls->cls_regu_val_list, cls->num_attrs_key,
						 cls->attrids_key, cls->cache_key,
						 cls->num_attrs_pred, cls->attrids_pred, cls->cache_pred,
						 cls->num_attrs_rest, cls->attrids_rest, cls->cache_rest,
						 cls->num_attrs_range, cls->attrids_range, cls->cache_range,
						 iscan_oid_order, m_query_entry->query_id,
						 ACCESS_SPEC_IS_FLAGED (spec, ACCESS_SPEC_FLAG_ONLY_MIN_MAX_SCAN));
		if (err_code != NO_ERROR)
		  {
		    return err_code;
		  }
		/* the heap step of a bitmap heap scan keeps its page while the block takes a row only where the main thread
		 * found the block may (qexec_open_scan (): the innermost scan, no subquery run for each row) */
		m_scan_id->s.isid.bitmap_keep_page = (m_orig_xasl != nullptr && m_orig_xasl->spec_list != nullptr
						      && m_orig_xasl->spec_list->s_id.s.isid.bitmap_keep_page);
		m_slot_iterator.set_filter_keeps_page (!qexec_block_waits_per_row (m_xasl));
		/* the leaf walker drains every key's OIDs through the scan's OID buffer, covering or not */
		err_code = scan_index_alloc_oid_buffer (&m_scan_id->s.isid);
		if (err_code != NO_ERROR)
		  {
		    return err_code;
		  }
		/* the scan's workers share the query's read-ahead, each its first window at least */
		m_scan_id->s.isid.ahead_limit = MAX (SCAN_INDEX_READ_AHEAD_INITIAL,
						     SCAN_INDEX_READ_AHEAD_DISTANCE / m_input_handler->get_parallelism ());
		/* scan_start_scan initializes scan caches and attr info required by slot_iterator_index for leaf page processing. */
		err_code = scan_start_scan (&thread_ref, m_scan_id);
	      }
	    else
	      {
		err_code = scan_open_heap_scan (&thread_ref, m_scan_id, false, false, false, S_SELECT,
						m_is_fixed, m_is_grouped, spec->single_fetch, spec->s_dbval,
						m_xasl->val_list, m_vd, &m_cls_oid, &m_hfid,
						cls->cls_regu_list_pred, spec->where_pred, cls->cls_regu_list_rest,
						cls->num_attrs_pred, cls->attrids_pred, cls->cache_pred,
						cls->num_attrs_rest, cls->attrids_rest, cls->cache_rest,
						S_HEAP_SCAN, cls->cache_reserved, cls->cls_regu_list_reserved,
						m_is_cached_scan);
		if (err_code != NO_ERROR)
		  {
		    return err_code;
		  }
		err_code = scan_start_scan (&thread_ref, m_scan_id);
	      }
	    /* stop here: the scans of the next levels set err_code again, and the input handler below must not
	     * start on a scan that failed to start */
	    if (err_code != NO_ERROR)
	      {
		return err_code;
	      }
	  }
	else
	  {
	    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST || result_type == RESULT_TYPE::BUILDVALUE_OPT)
	      {
		/* a hash probe binds after this loop (hjoin_probe_bind_worker_chain ()) */
		err_code = m_pre_execution_info->open_inner_scan (&thread_ref, m_xasl, xptr, m_vd,
			   m_query_entry->query_id);
		if (err_code != NO_ERROR)
		  {
		    return err_code;
		  }
	      }
	  }
      }

    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST || result_type == RESULT_TYPE::BUILDVALUE_OPT)
      {
	if (m_orig_xasl != nullptr)
	  {
	    err_code = hjoin_rtf_bind_clone (&thread_ref, m_xasl, m_orig_xasl);
	    if (err_code != NO_ERROR)
	      {
		return err_code;
	      }
	  }
	if (m_orig_xasl != nullptr && hjoin_chain_has_hash_probe (m_orig_xasl))
	  {
	    err_code = hjoin_probe_bind_worker_chain (&thread_ref, m_xasl, m_orig_xasl, m_query_entry->query_id, m_vd);
	    if (err_code != NO_ERROR)
	      {
		return err_code;
	      }
	  }
	if (level > 1)
	  {
	    m_scan_func_ptr = (UINTPTR *) db_private_alloc (&thread_ref, level * sizeof (UINTPTR));
	    if (m_scan_func_ptr == nullptr)
	      {
		if (er_errid () == NO_ERROR)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, level * sizeof (UINTPTR));
		  }
		return ER_OUT_OF_VIRTUAL_MEMORY;
	      }
	    for (int i = 0; i < level; i++)
	      {
		m_scan_func_ptr[i] = (UINTPTR) NULL;
	      }
	  }
	else
	  {
	    m_scan_func_ptr = nullptr;
	  }
      }

    m_slot_iterator.initialize (&thread_ref, m_scan_id, m_vd);
    if constexpr (ST == SCAN_TYPE::INDEX)
      {
	m_slot_iterator.set_input_handler (m_input_handler);
	m_input_handler->initialize (&thread_ref, nullptr, m_scan_id);
      }
    else if constexpr (ST == SCAN_TYPE::LIST)
      {
	m_input_handler->initialize (&thread_ref, nullptr, m_scan_id);
      }
    else
      {
	m_input_handler->initialize (&thread_ref, &hsidp->hfid, m_scan_id);
      }
    if constexpr (result_type == RESULT_TYPE::BUILDVALUE_OPT)
      {
	m_result_handler->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl->proc.buildvalue.agg_list, m_vd, m_xasl);
	if constexpr (ST == SCAN_TYPE::HEAP)
	  {
	    /* the worker takes its pages a page at a time when the block allows it (expr_batch.h), the same
	     * gate and plan the serial qexec_intprt_fnc () uses over its own scan; the operand program is
	     * settled first, as the row path's write () would settle it on the first row */
	    if (er_errid () == NO_ERROR && qexec_batch_eligible (m_xasl))
	      {
		/* the filter first, as the first row compiles it: the operand program shares its values */
		scan_batch_settle_filter (&thread_ref, m_scan_id);
		(void) qdata_agg_operand_prog_ensure (&thread_ref, m_xasl->proc.buildvalue.agg_list, m_vd);
		/* ensure () also linked SUM/AVG over one program cell; write_finalize () merges into the leader's
		 * list, which has no program and finds only the operand-equal links: keep just those, as the
		 * row path's write () does (qdata_link_shared_accumulators_by_cell ()) */
		qdata_link_shared_accumulators (m_xasl->proc.buildvalue.agg_list, m_vd);
		(void) scan_batch_open (&thread_ref, m_scan_id, m_xasl->spec_list, m_xasl, m_xasl->proc.buildvalue.agg_list,
					m_vd, NULL, NULL, NULL);
	      }
	    else if (er_errid () == NO_ERROR && qexec_batch_filter_eligible (m_xasl))
	      {
		/* the rows go on one by one (a join, a subquery, ...): the filter alone runs a chunk at a time */
		m_batch_rows = scan_batch_open_rows (&thread_ref, m_scan_id, m_xasl->spec_list, m_xasl, m_vd);
	      }
	  }
      }
    else
      {
	m_result_handler->write_initialize (&thread_ref, m_xasl->outptr_list, m_xasl, m_vd);
	if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST && ST == SCAN_TYPE::HEAP)
	  {
	    /* a projecting block takes its pages a chunk at a time too, the rows the filter keeps
	     * written one by one through the result handler (expr_batch.h); a hash GROUP BY block feeds
	     * this worker's hash table from the chunks (qexec_batch_gby_consume ()) */
	    if (er_errid () == NO_ERROR && qexec_batch_eligible (m_xasl))
	      {
		/* the filter first, as the first row compiles it: the programs settled below share its values */
		scan_batch_settle_filter (&thread_ref, m_scan_id);
		if (m_xasl->type == HASHBUILD_PROC || m_xasl->proc.buildlist.groupby_list == NULL)
		  {
		    EXPR_BATCH_HBUILD_MAP hbuild_map;
		    const EXPR_BATCH_HBUILD_MAP *hbuild_map_p = NULL;
		    /* the output list's program settled as the first row's write () would settle it: the plan
		     * computes the list's columns as vectors */
		    (void) qdata_valptr_prog_settle (&thread_ref, m_xasl->outptr_list, m_vd);
		    if (m_xasl->type == HASHBUILD_PROC)
		      {
			struct hjoin_px_build_worker *bw = m_result_handler->hashbuild_worker ();
			if (bw != nullptr && hjoin_batch_build_init_map (m_xasl, bw, &hbuild_map))
			  {
			    hbuild_map_p = &hbuild_map;
			  }
		      }
		    (void) scan_batch_open (&thread_ref, m_scan_id, m_xasl->spec_list, m_xasl, NULL, m_vd, NULL,
					    m_xasl->outptr_list, hbuild_map_p);
		  }
		else
		  {
		    const char *why_not = NULL;
		    EXPR_BATCH_GBY_MAP *gby_map = qexec_batch_gby_map_create (&thread_ref, m_xasl, m_vd, &why_not);

		    if (gby_map == NULL)
		      {
			/* the scan's trace says why its rows stay on the row path */
			m_scan_id->s.hsid.batch_why_not = why_not;
		      }

		    if (gby_map != NULL
			&& scan_batch_open (&thread_ref, m_scan_id, m_xasl->spec_list, m_xasl,
					    m_xasl->proc.buildlist.g_agg_list, m_vd, gby_map, NULL, NULL) == 1)
		      {
			SCAN_BATCH_PROJECT row = { m_scan_id, emit_row, this, NULL };

			m_batch_gby = qexec_batch_gby_create (&thread_ref, m_xasl, m_vd, &row, gby_list, gby_sync, this);
		      }
		    qexec_batch_gby_map_destroy (&thread_ref, gby_map);
		    if (m_batch_gby == nullptr && m_scan_id->s.hsid.batch_state == 1)
		      {
			/* no node to take the chunks: the worker keeps its row loop */
			m_scan_id->s.hsid.batch_state = 2;
		      }
		  }
	      }
	    else if (er_errid () == NO_ERROR && qexec_batch_filter_eligible (m_xasl))
	      {
		/* the rows go on one by one (a join, a subquery, ...): the filter alone runs a chunk at a time */
		m_batch_rows = scan_batch_open_rows (&thread_ref, m_scan_id, m_xasl->spec_list, m_xasl, m_vd);
	      }
	  }
      }
    /* set before the er_errid () check on purpose: an error still pending here (left by a callee whose
     * return code is not checked) is detected only after the handlers were initialized, and finalize ()
     * must still run their finalizers. write_initialize () moves its own errors out, so its early
     * returns do not depend on this order. */
    m_handlers_initialized = true;
    if (er_errid () != NO_ERROR)
      {
	return er_errid ();
      }
    return NO_ERROR;
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  int task<result_type, ST>::finalize (cubthread::entry &thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);
    xasl_node *xptr;

    if (m_batch_gby != nullptr)
      {
	/* before the handlers flush the hash table: the node only holds key copies and pointers into it */
	qexec_batch_gby_destroy (&thread_ref, m_batch_gby);
	m_batch_gby = nullptr;
      }
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST || result_type == RESULT_TYPE::BUILDVALUE_OPT)
      {
	if (m_scan_func_ptr != nullptr)
	  {
	    db_private_free_and_init (&thread_ref, m_scan_func_ptr);
	  }
      }

    /* finalize () also runs after a failed initialize (); what it did not reach is skipped below */
    if (thread_ref.on_trace && m_handlers_initialized)
      {
	TSC_TICKS end_tick;
	TSCTIMEVAL tv_diff;
	struct timeval elapsed_time = {0, 0};
	tsc_getticks (&end_tick);
	tsc_elapsed_time_usec (&tv_diff, end_tick, m_start_tick);
	TSC_ADD_TIMEVAL (elapsed_time, tv_diff);
	if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST || result_type == RESULT_TYPE::BUILDVALUE_OPT)
	  {
	    m_trace_handler->m_trace_storage_for_sibling_xasl.merge_xasl_tree (m_xasl);
	    merge_lookup_stats ();
	  }
	/* this clone's compiled programs are still alive here (qexec_clear_xasl () below frees them) */
	m_trace_handler->add_expr_compile_dump (m_xasl, m_scan_id);
	m_trace_handler->add_trace (m_scan_fixes.fetches, m_scan_fixes.ioreads, m_scan_fixes.fetch_time,
				    m_scan_fixes.oos_reads, m_scan_id, elapsed_time);
      }
    /* read before write_finalize () lets the leader go on: once every worker is through it the leader ends the job
     * (JOB_ENDED), and a worker that read the code after that would take the end for an error and drop the probe
     * rows it spilled */
    const parallel_query::interrupt::interrupt_code end_code = m_interrupt->get_code ();
    const bool has_err = (end_code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
			  && end_code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED);

    if (m_handlers_initialized)
      {
	m_result_handler->write_finalize (&thread_ref);
	m_input_handler->finalize (&thread_ref);
	m_slot_iterator.finalize (&thread_ref);
      }

    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST || result_type == RESULT_TYPE::BUILDVALUE_OPT)
      {
	if (m_orig_xasl != nullptr && m_xasl != nullptr)
	  {
	    hjoin_probe_unbind_worker_chain (&thread_ref, m_xasl, m_orig_xasl, has_err);
	    hjoin_rtf_unbind_clone (&thread_ref, m_xasl, m_orig_xasl);
	  }
	for (xptr = m_xasl; xptr != NULL; xptr = xptr->scan_ptr)
	  {
	    /* a partitioned SEMI / ANTI inner, or a following join after one (CBRD-27493), that went through its
	     * last partition is left with curr_spec NULL; point it back at its spec so the record below and
	     * qexec_clear_xasl () close its scan */
	    if (xptr->curr_spec == NULL)
	      {
		xptr->curr_spec = xptr->spec_list;
	      }

	    if (xptr->spec_list->type == TARGET_CLASS && xptr->spec_list->parts != NULL)
	      {
		xptr->spec_list->curent = NULL;
	      }

	    /* init btid regardless of parts: initialize () overwrites indexptr->btid with the partition BTID
	     * even when this clone was not pruned (only trace, a SEMI / ANTI inner or a following join after one
	     * prunes it). The clone goes back to the shared XASL cache clone pool, and a leader that picks it up
	     * would prune the partitioned class with a partition BTID, which heap_get_indexinfo_of_btid ()
	     * rejects without setting an error (CBRD-27484). */
	    if (xptr->spec_list->type == TARGET_CLASS && xptr->spec_list->indexptr)
	      {
		BTID_COPY (&xptr->spec_list->indexptr->btid, &xptr->spec_list->btid);
	      }

	    if (m_handlers_initialized)
	      {
		m_pre_execution_info->record_pre_execution_info (xptr->header.id, xptr);
		/* qexec_clear_xasl () frees the dptr lists first; a scan stopped by an error holds a page of one */
		scan_end_scan (&thread_ref, &xptr->curr_spec->s_id);
	      }

	  }

      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	if (m_handlers_initialized)
	  {
	    scan_end_scan (&thread_ref, m_scan_id);
	    scan_close_scan (&thread_ref, m_scan_id);
	  }
      }

    /* restore injected table-subquery lists and reset injected subquery state before clone clear/retire */
    pre_execution_info::restore_precomp_in_clone (m_injected_precomps);

    qexec_free_xasl_state (&thread_ref, m_xasl_state);
    pre_execution_info::restore_cte_lists (m_borrowed_ctes);
    if (m_xasl != nullptr)
      {
	/* after the scan above ended, which still looked up in them, and before the clear below */
	unbind_lookup_lists ();
      }
    if (m_xasl_tree != nullptr)
      {
	qexec_clear_worker_xasl (&thread_ref, m_xasl_tree, m_xasl);
      }
    else if (m_xasl != nullptr)
      {
	qexec_clear_xasl (&thread_ref, m_xasl, true, false);
      }

    pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
    if (m_uses_xasl_clone)
      {
	/* clone_xasl () can fail before it holds a clone or a fixed cache entry */
	if (m_xasl_clone.xasl != nullptr)
	  {
	    xcache_retire_clone (&thread_ref, m_xasl_cache_entry, &m_xasl_clone);
	  }
	if (m_xasl_cache_entry != nullptr)
	  {
	    xcache_unfix (&thread_ref, m_xasl_cache_entry);
	  }
      }
    else
      {
	if (m_xasl_unpack_info)
	  {
	    /* free the XASL tree */
	    free_xasl_unpack_info (&thread_ref, m_xasl_unpack_info);
	  }
      }
    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);

    /* last, so the cleanup above is counted too: hand everything this worker counted (page fixes, the SPs of
     * if_pred and of outptr_list, ...) to the leader, which merges it once in trace_handler::merge_stats () */
    if (thread_ref.m_px_stats != nullptr)
      {
	m_trace_handler->add_px_stats (thread_ref.m_px_stats);
      }
    perfmon_destroy_parallel_stats (&thread_ref);
    /* the worker goes back to the pool: the next task sets its own (initialize ()) */
    thread_ref.trace_plan_detail = false;

    return NO_ERROR;
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  typename task<result_type, ST>::scan_fixes task<result_type, ST>::read_fixes (cubthread::entry &thread_ref)
  {
    return { perfmon_get_from_statistic (&thread_ref, PSTAT_PB_NUM_FETCHES),
	     perfmon_get_from_statistic (&thread_ref, PSTAT_PB_NUM_IOREADS),
	     perfmon_get_from_statistic (&thread_ref, PSTAT_PB_PAGE_FIX_ACQUIRE_TIME_10USEC),
	     thread_ref.oos_read_stats };
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::add_scan_fixes (cubthread::entry &thread_ref, const scan_fixes &since)
  {
    scan_fixes now = read_fixes (thread_ref);
    scan_fixes &fixes = m_bitmap_heap_step ? m_bitmap_fixes : m_scan_fixes;

    fixes.fetches += now.fetches - since.fetches;
    fixes.ioreads += now.ioreads - since.ioreads;
    fixes.fetch_time += now.fetch_time - since.fetch_time;
    scan_add_oos_read_stats (&m_scan_fixes.oos_reads, &since.oos_reads, &now.oos_reads);
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  int task<result_type, ST>::clone_xasl (cubthread::entry &thread_ref)
  {
    THREAD_ENTRY *main_thread_p = thread_get_main_thread (m_parent_thread_p);
    int err_code = NO_ERROR;

    if (m_uses_xasl_clone)
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	/* the entry the main thread executes, not a lookup by XASL_ID: a recompile of the query while it runs leaves the
	 * XASL_ID to another plan, whose node of the same id this worker would scan (CBRD-28655) */
	err_code = xcache_clone_fixed_entry (&thread_ref, m_query_entry->xasl_ent, &m_xasl_clone);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl_cache_entry = m_query_entry->xasl_ent;
	m_xasl = xasl_find_by_id (m_xasl_clone.xasl, m_xasl_id);
	if (m_xasl == nullptr)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	    return ER_FAILED;
	  }
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }
    else
      {
	pthread_mutex_lock (&main_thread_p->m_px_lock_mutex);
	/* the query's stream, not the main thread's unpack info pointer: that names whatever the main thread unpacks at
	 * the moment, such as a partition expression the pruning frees right after (CBRD-28602) */
	err_code = stx_map_stream_to_xasl (&thread_ref, &m_xasl_tree, false, m_query_entry->xasl_unpack_info->packed_xasl,
					   m_query_entry->xasl_unpack_info->packed_size, &m_xasl_unpack_info);
	if (err_code != NO_ERROR)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    return err_code;
	  }
	m_xasl = xasl_find_by_id (m_xasl_tree, m_xasl_id);
	if (m_xasl == nullptr)
	  {
	    pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	    return ER_FAILED;
	  }
	pthread_mutex_unlock (&main_thread_p->m_px_lock_mutex);
      }

    /* which output columns stream is decided per execution on the main thread's XASL; follow it, set or cleared */
    if (m_orig_xasl != nullptr && m_orig_xasl->outptr_list != nullptr && m_xasl->outptr_list != nullptr)
      {
	REGU_VARIABLE_LIST src = m_orig_xasl->outptr_list->valptrp;
	REGU_VARIABLE_LIST dst = m_xasl->outptr_list->valptrp;

	for (; src != nullptr && dst != nullptr; src = src->next, dst = dst->next)
	  {
	    if (REGU_VARIABLE_IS_FLAGED (&src->value, REGU_VARIABLE_INTERNAL_LOB_STREAM))
	      {
		REGU_VARIABLE_SET_FLAG (&dst->value, REGU_VARIABLE_INTERNAL_LOB_STREAM);
	      }
	    else
	      {
		REGU_VARIABLE_CLEAR_FLAG (&dst->value, REGU_VARIABLE_INTERNAL_LOB_STREAM);
	      }
	  }
      }

    /* the agg-expr marking is the clone's unpack's (stx_mark_aggregate_operands) */
    m_scan_id = &m_xasl->spec_list->s_id;
    /* this worker's clone scans its own spec and projects/aggregates its own rows */
    qexec_set_expr_share_spec (m_xasl, m_xasl->spec_list);

    for (xasl_node *dptr = m_xasl->dptr_list; dptr != nullptr; dptr = dptr->next)
      {
	if (!XASL_IS_FLAGED (dptr, XASL_LINK_TO_REGU_VARIABLE))
	  {
	    m_run_nonlinked_dptr = true;
	    break;
	  }
      }

    /* The worker's own copy on its own heap: it frees it in finalize. */
    assert (m_orig_vd == &m_orig_vd->xasl_state->vd);
    m_xasl_state = qexec_deep_copy_xasl_state (&thread_ref, m_orig_vd->xasl_state);
    if (m_xasl_state == nullptr)
      {
	/* the copy sets its own error (a value's clone) */
	if (er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (xasl_state));
	  }
	return ER_FAILED;
      }
    m_vd = &m_xasl_state->vd;
    /* the worker runs the clone: a scan it opens finds the clone's CTEs */
    m_xasl_state->xasl = m_uses_xasl_clone ? m_xasl_clone.xasl : m_xasl_tree;
    return NO_ERROR;
  }

  /* Shared OID-drain helper: leaf-path + late-joiner. Returns S_END on completion, S_ERROR with stop=true on terminal failure. */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  int task<result_type, ST>::emit_row (cubthread::entry *thread_p, void *arg)
  {
    /* the projection node's emit: the row, its value list filled, to the worker's result handler as
     * the row loop below hands it (MERGEABLE_LIST) */
    task<result_type, ST> *self = static_cast<task<result_type, ST> *> (arg);

    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	/* as the row loop: a failing write () moves its error out and raises the interrupt itself */
	if (!self->m_result_handler->write (thread_p, self->m_xasl->outptr_list))
	  {
	    return ER_FAILED;
	  }
      }
    return NO_ERROR;
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  QFILE_LIST_ID *task<result_type, ST>::gby_list (void *arg)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	return static_cast<task<result_type, ST> *> (arg)->m_result_handler->gby_list ();
      }
    return nullptr;
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::gby_sync (void *arg)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	static_cast<task<result_type, ST> *> (arg)->m_result_handler->gby_sync ();
      }
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  SCAN_CODE task<result_type, ST>::drain_slot_oids (cubthread::entry &thread_ref, bool &stop)
  {
    SCAN_CODE scan_code;
    const bool on_trace = thread_ref.on_trace;	/* per row below; the calls in the loop could reload the member */

    if constexpr ((result_type == RESULT_TYPE::BUILDVALUE_OPT || result_type == RESULT_TYPE::MERGEABLE_LIST)
		  && ST == SCAN_TYPE::HEAP)
      {
	/* the page as a batch (expr_batch.h): collected a chunk at a time, each evaluated as arrays and
	 * accumulated in one loop per aggregate before the next; a chunk the batch hands back goes with
	 * the rest of its page through the row loop below, from the chunk's first slot */
	HEAP_SCAN_ID *hsidp = &m_scan_id->s.hsid;

	if (hsidp->batch_state == 1 && !stop)
	  {
	    PGSLOTID slot = 0, chunk_start = 0;
	    int rc = NO_ERROR;
	    QDATA_AGG_CHUNK_STATE agg_state = { NULL, m_vd, false };
	    SCAN_BATCH_PROJECT project_state = { m_scan_id, emit_row, this, m_xasl->outptr_list };
	    SCAN_BATCH_PROJECT rows_state = { m_scan_id, emit_row_body, this, NULL };
	    HJOIN_BATCH_BUILD_STATE hbuild_state = { m_xasl, m_vd, nullptr, &project_state };
	    EXPR_CHUNK_NODE tail_node, eval_node;

	    m_drain_stop = &stop;	/* this block's frame: emit_row_body () runs only in the expr_chunk_push () below */

	    /* the chain: evaluation -> the worker's aggregate, its hash GROUP BY, its hash build,
	     * or the projection into its result handler */
	    if (m_batch_rows)
	      {
		/* the filter only: the kept rows, copied out of the page, through the row loop's body */
		expr_chunk_node_init (&tail_node, "rows", scan_batch_rows_consume, &rows_state, NULL);
	      }
	    else if constexpr (result_type == RESULT_TYPE::BUILDVALUE_OPT)
	      {
		agg_state.agg_list = m_xasl->proc.buildvalue.agg_list;
		expr_chunk_node_init (&tail_node, "aggregate", qdata_agg_chunk_consume, &agg_state, NULL);
	      }
	    else if (m_xasl->type == HASHBUILD_PROC
		     && (hbuild_state.px_worker = m_result_handler->hashbuild_worker ()) != nullptr)
	      {
		expr_chunk_node_init (&tail_node, "hash build", hjoin_batch_build_consume, &hbuild_state, NULL);
	      }
	    else if (m_batch_gby != nullptr)
	      {
		expr_chunk_node_init (&tail_node, "group by", qexec_batch_gby_consume, m_batch_gby, NULL);
	      }
	    else
	      {
		expr_chunk_node_init (&tail_node, "project", scan_batch_project_consume, &project_state, NULL);
	      }
	    expr_chunk_node_init (&eval_node, "evaluate", expr_chunk_eval_consume, m_vd, &tail_node);

	    do
	      {
		scan_fixes since = {};

		chunk_start = slot;
		if (on_trace)
		  {
		    since = read_fixes (thread_ref);
		  }
		scan_code = scan_batch_collect_chunk (&thread_ref, m_scan_id, m_slot_iterator.vpid (), &slot);
		if (on_trace)
		  {
		    add_scan_fixes (thread_ref, since);
		  }
		rc = NO_ERROR;
		if ((scan_code == S_SUCCESS || scan_code == S_END) && hsidp->batch->n_rows > 0)
		  {
		    hsidp->batch_rowmode = false;
		    rc = expr_chunk_push (&thread_ref, &eval_node, hsidp->batch_plan, hsidp->batch);
		    /* a cached scan's chunk read the page's copy until its end: nothing copied another page under it */
		    assert (!HEAP_SCAN_IS_LOCAL_CACHE_READ (&hsidp->scan_cache)
			    || VPID_EQ (&hsidp->scan_cache.local_cache_vpid, m_slot_iterator.vpid ()));
		    if (rc == NO_ERROR)
		      {
			if (m_xasl->rtf_list != nullptr)
			  {
			    unsigned int off_mask =
				    hjoin_rtf_list_account_batch (m_xasl, hsidp->batch->rtf_rows, hsidp->batch->rtf_dropped);
			    if (off_mask != 0)
			      {
				expr_batch_plan_rtf_off_mask (hsidp->batch_plan, off_mask);
			      }
			  }
			if (on_trace)
			  {
			    m_scan_id->scan_stats.read_rows += hsidp->batch->n_rows;
			    m_scan_id->scan_stats.qualified_rows += hsidp->batch->n_sel;
			  }
		      }
		    else if (rc == EXPR_BATCH_FALLBACK)
		      {
			/* the chunk's cause for the row path, the trace's "last:" (add_trace ()), as the serial scan
			 * keeps it (scan_batch_iter_next ()) */
			hsidp->batch_why_not = expr_batch_fallback_why (hsidp->batch_plan);
		      }
		  }
		if (scan_code == S_ERROR || (rc != NO_ERROR && rc != EXPR_BATCH_FALLBACK))
		  {
		    if (!stop)
		      {
			/* (a row the rows node handed to row_body () raised and reported its error itself) */
			m_err_messages->move_top_error_message_to_this ();
			m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		      }
		    stop = true;
		    return S_ERROR;
		  }
	      }
	    while (scan_code == S_SUCCESS && rc == NO_ERROR && !stop);

	    if (scan_code == S_END && rc == NO_ERROR)
	      {
		/* every chunk of the page was accumulated: the slot is done (the row loop's own S_END) */
		scan_batch_note_page (m_scan_id, false);
		return S_END;
	      }
	    if (stop)
	      {
		return S_END;
	      }
	    /* the row path for the chunk and the rest of the page; a local copy of the page a cached scan read earlier
	     * is not this walk's */
	    VPID_SET_NULL (&hsidp->scan_cache.local_cache_vpid);
	    hsidp->batch_rowmode = true;
	    scan_batch_note_page (m_scan_id, true);
	    m_slot_iterator.resume_after (chunk_start);
	  }
      }

    while (!stop)
      {
	scan_fixes since = {};
	if (on_trace)
	  {
	    since = read_fixes (thread_ref);
	  }
	scan_code = m_slot_iterator.next_qualified_slot_with_peek (&thread_ref);
	if (on_trace)
	  {
	    add_scan_fixes (thread_ref, since);
	  }
	if (scan_code == S_END)
	  {
	    return S_END;
	  }
	if (scan_code == S_ERROR)
	  {
	    m_err_messages->move_top_error_message_to_this();
	    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    stop = true;
	    return S_ERROR;
	  }

	if (row_body (thread_ref, stop) == S_ERROR)
	  {
	    return S_ERROR;
	  }
      }
    return S_END;
  }

  /* the row loop's work for one row the scan qualified, its values in the value list: S_SUCCESS (written, or
   * dropped by a join or if predicate), or S_ERROR with stop set and the error reported */
  /* the join rows of the following scans for the current row (or, after the last row, for the rows a batched join
   * still holds): each goes to the result handler */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  SCAN_CODE task<result_type, ST>::join_rows (cubthread::entry &thread_ref, bool &stop)
  {
    SCAN_CODE xs_scan;
    result_handler<result_type> *result_handler_p = m_result_handler;

    while ((xs_scan = qexec_execute_scan_ptr (&thread_ref, m_xasl->scan_ptr, m_xasl_state, m_scan_func_ptr)) == S_SUCCESS)
      {
	if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
	  {
	    /* a failing write () moves its error out and raises the interrupt itself */
	    if (!result_handler_p->write (&thread_ref, m_xasl->outptr_list))
	      {
		stop = true;
		return S_ERROR;
	      }
	  }
	else if constexpr (result_type == RESULT_TYPE::BUILDVALUE_OPT)
	  {
	    if (!result_handler_p->write (&thread_ref))
	      {
		/* write()'s return is otherwise ignored; a per-row error would be silently
		 * skipped and diverge from serial. Stop the worker like the S_ERROR path.
		 * Some write() paths already raise the interrupt; avoid a double move. */
		if (m_interrupt->get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
		  {
		    m_err_messages->move_top_error_message_to_this ();
		    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
		stop = true;
		return S_ERROR;
	      }
	  }
      }
    if (xs_scan == S_ERROR)
      {
	m_err_messages->move_top_error_message_to_this();
	m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	stop = true;
	return S_ERROR;
      }
    return S_END;
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  SCAN_CODE task<result_type, ST>::row_body (cubthread::entry &thread_ref, bool &stop)
  {
    DB_LOGICAL ev_res;
    result_handler<result_type> *result_handler_p = m_result_handler;

    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST || result_type == RESULT_TYPE::BUILDVALUE_OPT)
      {
	if (m_xasl->rtf_list != nullptr)
	  {
	    bool skip_batch = (m_scan_id->type == S_HEAP_SCAN && m_scan_id->s.hsid.batch_state == 1
			       && !m_scan_id->s.hsid.batch_rowmode);
	    if (!hjoin_rtf_list_pass_row (m_xasl, skip_batch, NULL))
	      {
		qexec_clear_scan_all_lists (&thread_ref, m_xasl);
		return S_SUCCESS;
	      }
	  }

	/* dptrs must run before after_join_pred/if_pred, as in qexec_intprt_fnc */
	if (m_run_nonlinked_dptr
	    && qexec_execute_dptr_list (&thread_ref, m_xasl->dptr_list, m_xasl_state, true) != NO_ERROR)
	  {
	    m_err_messages->move_top_error_message_to_this();
	    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    stop = true;
	    return S_ERROR;
	  }
      }

    if (m_xasl->after_join_pred)
      {
	ev_res = eval_pred (&thread_ref, m_xasl->after_join_pred, m_vd, NULL);
	if (ev_res != V_TRUE)
	  {
	    qexec_clear_scan_all_lists (&thread_ref, m_xasl);
	    if (ev_res == V_FALSE || ev_res == V_UNKNOWN)
	      {
		return S_SUCCESS;
	      }
	    else
	      {
		m_err_messages->move_top_error_message_to_this();
		m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		stop = true;
		return S_ERROR;
	      }
	  }
      }

    if (m_xasl->if_pred)
      {
	ev_res = eval_pred (&thread_ref, m_xasl->if_pred, m_vd, NULL);
	if (ev_res != V_TRUE)
	  {
	    qexec_clear_scan_all_lists (&thread_ref, m_xasl);
	    if (ev_res == V_FALSE || ev_res == V_UNKNOWN)
	      {
		return S_SUCCESS;
	      }
	    else
	      {
		m_err_messages->move_top_error_message_to_this();
		m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		stop = true;
		return S_ERROR;
	      }
	  }
      }
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST || result_type == RESULT_TYPE::BUILDVALUE_OPT)
      {
	if (m_xasl->scan_ptr)
	  {
	    m_xasl->curr_spec->s_id.qualified_block = true;

	    if (m_xasl->scan_ptr->nl_batch == NULL)
	      {
		/* the following scan may keep this worker's rows and join them a batch at a time */
		qexec_nl_batch_arm_worker (&thread_ref, m_xasl, m_xasl_state);
	      }

	    /* handle the scan procedure */
	    m_xasl->scan_ptr->next_scan_on = false;
	    /* as qexec_intprt_fnc: rewind a partitioned SEMI / ANTI inner to its first partition (its
	     * curr_spec is NULL once the previous probe went through every partition) */
	    if (qexec_reset_sa_inner_scan_block (&thread_ref, m_xasl->scan_ptr) == S_ERROR)
	      {
		m_err_messages->move_top_error_message_to_this();
		m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		stop = true;
		return S_ERROR;
	      }

	    m_xasl->next_scan_on = true;
	    if (m_xasl->scan_ptr->memoize_storage)
	      {
		m_xasl->scan_ptr->memoize_storage->set_key_changed ();
	      }
	    if (join_rows (thread_ref, stop) == S_ERROR)
	      {
		return S_ERROR;
	      }
	    m_xasl->next_scan_on = false;
	  }
	else
	  {
	    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
	      {
		if (!result_handler_p->write (&thread_ref, m_xasl->outptr_list))
		  {
		    stop = true;
		    return S_ERROR;
		  }
	      }
	    else if constexpr (result_type == RESULT_TYPE::BUILDVALUE_OPT)
	      {
		if (!result_handler_p->write (&thread_ref))
		  {
		    /* write()'s return is otherwise ignored; a per-row error would be silently
		     * skipped and diverge from serial. Stop the worker like the S_ERROR path.
		     * Some write() paths already raise the interrupt; avoid a double move. */
		    if (m_interrupt->get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
		      {
			m_err_messages->move_top_error_message_to_this ();
			m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		      }
		    stop = true;
		    return S_ERROR;
		  }
	      }
	  }
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	if (!result_handler_p->write (&thread_ref, m_xasl->val_list))
	  {
	    stop = true;
	    return S_ERROR;
	  }
      }

    qexec_clear_scan_all_lists (&thread_ref, m_xasl);
    return S_SUCCESS;
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  int task<result_type, ST>::emit_row_body (cubthread::entry *thread_p, void *arg)
  {
    task<result_type, ST> *self = static_cast<task<result_type, ST> *> (arg);

    return (self->row_body (*thread_p, *self->m_drain_stop) == S_ERROR) ? ER_FAILED : NO_ERROR;
  }

  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::loop (cubthread::entry &thread_ref)
  {
    SCAN_CODE scan_code;
    VPID vpid;
    int err_code;
    bool stop = false;
    bool is_interrupt;
    bool dummy = false;
    int set_page_err;
    PAGE_PTR list_page = nullptr;
    QMGR_TEMP_FILE *list_tfile = nullptr;
    PAGE_PTR index_page = nullptr;

    INT16 index_slot_hint = NULL_SLOTID;
    int index_range_idx = -1;

    /* abort path: signal_no_more_leaves before leave_worker; else wait_or_help_overflow stalls. S_END disarms via handler=nullptr. */
    struct worker_scope_guard
    {
      input_handler_t *handler;
      ~worker_scope_guard ()
      {
	if constexpr (ST == SCAN_TYPE::INDEX)
	  {
	    if (handler != nullptr)
	      {
		handler->signal_no_more_leaves ();
		handler->leave_worker ();
	      }
	  }
      }
    };
    worker_scope_guard worker_guard;
    worker_guard.handler = nullptr;
    if constexpr (ST == SCAN_TYPE::INDEX)
      {
	m_input_handler->enter_worker ();
	worker_guard.handler = m_input_handler;
	if (m_input_handler->bitmap_on ())
	  {
	    m_slot_iterator.begin_bitmap_index_step (m_input_handler->bitmap ().claim_worker ());
	    m_scan_id->scan_stats.bitmap_heap = 1;
	  }
      }

    while (!stop)
      {
	if (m_interrupt->get_code() != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	  {
	    break;
	  }
	is_interrupt= logtb_get_check_interrupt (&thread_ref)
		      && logtb_is_interrupted_tran (&thread_ref, true, &dummy, thread_ref.tran_index);
	if (is_interrupt)
	  {
	    /* record the cancellation even if a benign INST_NUM_SATISFIED got here first. Real error codes still win. */
	    parallel_query::interrupt::interrupt_code code = m_interrupt->get_code();
	    if (code == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
		|| code == parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
		m_err_messages->move_top_error_message_to_this();
		m_interrupt->set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
	      }
	    break;
	  }
	/* LIST/INDEX: handler hands fixed page to iterator. HEAP: vpid; page lives in scan_cache->page_watcher. */

	scan_fixes since = {};
	if (thread_ref.on_trace)
	  {
	    since = read_fixes (thread_ref);
	  }
	if constexpr (ST == SCAN_TYPE::LIST)
	  {
	    list_page = nullptr;
	    list_tfile = nullptr;
	    scan_code = m_input_handler->get_next_page_with_fix (&thread_ref, list_page, list_tfile);
	  }
	else if constexpr (ST == SCAN_TYPE::INDEX)
	  {
	    index_page = nullptr;
	    index_slot_hint = NULL_SLOTID;
	    index_range_idx = -1;
	    scan_code = m_input_handler->get_next_page_with_fix (&thread_ref, m_scan_id, m_slot_iterator.held_leaf (),
			index_page, &index_slot_hint,
			&index_range_idx);
	  }
	else
	  {
	    scan_code = m_input_handler->get_next_vpid_with_fix (&thread_ref, &vpid);
	  }
	if (thread_ref.on_trace)
	  {
	    add_scan_fixes (thread_ref, since);
	  }
	if (scan_code == S_END)
	  {
	    if constexpr (ST == SCAN_TYPE::INDEX)
	      {
		/* drain_late_joiner_chains calls leave_worker itself; disarm the RAII guard first. */
		worker_guard.handler = nullptr;
		drain_late_joiner_chains (thread_ref, stop);
		if (m_input_handler->bitmap_on ())
		  {
		    /* every OID this worker found is recorded: read the heap once the other workers are there too */
		    bitmap_heap_step (thread_ref, stop);
		  }
	      }
	    m_xasl->curr_spec->s_id.position = S_AFTER;
	    break;
	  }
	if (scan_code == S_ERROR)
	  {
	    if (m_interrupt->get_code() == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		err_code = m_err_messages->move_top_error_message_to_this();
		if (err_code == ER_INTERRUPTED)
		  {
		    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
		  }
		else
		  {
		    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
	      }
	    break;
	  }

	if constexpr (ST == SCAN_TYPE::LIST)
	  {
	    set_page_err = m_slot_iterator.set_page (&thread_ref, list_page, list_tfile);
	  }
	else if constexpr (ST == SCAN_TYPE::INDEX)
	  {
	    /* refresh slot_iterator's range_idx only on descent (>= 0); -1 sentinel = chain-walk, leave local cursor alone. */
	    if (index_range_idx >= 0)
	      {
		m_slot_iterator.set_range_idx (index_range_idx);
	      }
	    set_page_err = m_slot_iterator.set_page (&thread_ref, index_page, index_slot_hint);
	  }
	else
	  {
	    set_page_err = m_slot_iterator.set_page (&thread_ref, &vpid);
	  }
	if (set_page_err != NO_ERROR)
	  {
	    if (m_interrupt->get_code() == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	      {
		err_code = m_err_messages->move_top_error_message_to_this();
		if (err_code == ER_INTERRUPTED)
		  {
		    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
		  }
		else
		  {
		    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
	      }
	    break;
	  }
	/* drain_slot_oids returns S_END at completion or S_ERROR with stop=true on terminal failure. */
	(void) drain_slot_oids (thread_ref, stop);
      }

    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST || result_type == RESULT_TYPE::BUILDVALUE_OPT)
      {
	/* the rows the following scan still holds in a batch are joined now */
	if (!stop && m_interrupt->get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT
	    && m_xasl->scan_ptr != nullptr && qexec_nl_batch_flush_worker (m_xasl))
	  {
	    (void) join_rows (thread_ref, stop);
	  }
      }
  }

  /* INDEX-only, bitmap heap scan: the heap step of one worker. It starts when no worker records any more, takes the
   * partitions of the heap one by one and reads the recorded pages of each in file order; the rows leave through
   * drain_slot_oids. */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::bitmap_heap_step (cubthread::entry &thread_ref, bool &stop)
  {
    if constexpr (ST == SCAN_TYPE::INDEX)
      {
	scan_bitmap_worker *const worker = m_slot_iterator.bitmap_worker_of ();
	bool dummy = false;
	int error_code = NO_ERROR;
	auto raise = [&] ()
	{
	  if (m_interrupt->get_code () == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	    {
	      int err_code = m_err_messages->move_top_error_message_to_this ();

	      m_interrupt->set_code (err_code == ER_INTERRUPTED
				     ? parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD
				     : parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    }
	  stop = true;
	};

	if (!stop && m_input_handler->bitmap ().end_marks (&thread_ref, worker) != NO_ERROR)
	  {
	    raise ();
	  }
	m_slot_iterator.end_bitmap_index_step (&thread_ref);
	m_input_handler->bitmap_leave_index_step ();
	if (stop || !m_input_handler->bitmap_wait_index_step ())
	  {
	    return;
	  }

	/* the heap step is shown as a scan of its own: its time and its own page fixes and reads are counted apart.
	 * The fixes of what a row sets off (an inner scan of a join, the result's pages) are not the scan's: they
	 * are counted around the scan's own work only, as add_scan_fixes () does for the lookup in key order. */
	const bool on_trace = thread_ref.on_trace;
	TSC_TICKS heap_start_tick;
	UINT64 heap_pages = 0;

	if (on_trace)
	  {
	    tsc_getticks (&heap_start_tick);
	  }
	m_bitmap_heap_step = true;
	auto counted = [&] (auto &&work)
	{
	  scan_fixes since = {};

	  if (on_trace)
	    {
	      since = read_fixes (thread_ref);
	    }
	  auto result = work ();
	  if (on_trace)
	    {
	      add_scan_fixes (thread_ref, since);
	    }
	  return result;
	};

	auto interrupted = [&] () -> bool
	{
	  if (m_interrupt->get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	    {
	      return true;
	    }
	  if (logtb_get_check_interrupt (&thread_ref)
	      && logtb_is_interrupted_tran (&thread_ref, true, &dummy, thread_ref.tran_index))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	      m_err_messages->move_top_error_message_to_this ();
	      m_interrupt->set_code (parallel_query::interrupt::interrupt_code::USER_INTERRUPTED_FROM_WORKER_THREAD);
	      return true;
	    }
	  return false;
	};
	auto read_page = [&] (const VPID &vpid, const std::uint64_t *words, int single_slot)
	{
	  if (counted ([&] ()
	  {
	    return m_slot_iterator.set_bitmap_page (&thread_ref, &vpid, words, single_slot);
	    })
	  != NO_ERROR)
	  {
	    raise ();
	    return;
	  }
	  (void) drain_slot_oids (thread_ref, stop);
	};

	scan_bitmap_marks &marks = m_input_handler->bitmap ();
	const std::uint32_t parts_of_partition = marks.parts_of_partition ();
	std::uint32_t part;
	std::uint32_t part_end;
	/* the pages a worker's loaded table has on offer, a chunk at a time, until none is left */
	auto read_chunks = [&] (scan_bitmap_worker *from) -> bool
	{
	  scan_bitmap_entry chunk[SCAN_BITMAP_CHUNK];
	  VPID ahead[2 * SCAN_BITMAP_CHUNK];
	  int n_ahead;
	  int n;
	  bool any = false;

	  while (!stop && (n = marks.take_chunk (from, chunk, ahead, &n_ahead)) > 0)
	    {
	      any = true;
	      if (interrupted ())
		{
		  stop = true;
		  break;
		}
	      for (int k = 0; k < n_ahead; k += SCAN_BITMAP_CHUNK)
		{
		  (void) pgbuf_read_ahead (&thread_ref, &ahead[k], MIN (SCAN_BITMAP_CHUNK, n_ahead - k));
		}
	      for (int i = 0; i < n && !stop; i++)
		{
		  VPID vpid;

		  marks.page_vpid (chunk[i].page, &vpid);
		  heap_pages++;
		  read_page (vpid, chunk[i].w, -1);
		}
	    }
	  return any;
	};

	marks.enter_partitions ();
	while (!stop && marks.take_partitions (&part, &part_end))
	  {
	    for (std::uint32_t sub = 0; sub < parts_of_partition && !stop; sub++)
	      {
		if (counted ([&] ()
		{
		  return marks.load (&thread_ref, worker, part, part_end, sub);
		  }) != NO_ERROR)
		{
		  raise ();
		  break;
		}
		(void) read_chunks (worker);
	      }
	  }
	marks.leave_partitions ();

	/* no partition is left: the pages the other workers' tables still have on offer. A key range whose rows lie
	 * together in the heap marks one partition only, and its pages are shared here. */
	while (!stop)
	  {
	    bool any = false;

	    for (int i = 0; i < marks.workers () && !stop; i++)
	      {
		any = read_chunks (marks.worker_at (i)) || any;
	      }
	    if (!any)
	      {
		if (!marks.loaders_left ())
		  {
		    break;
		  }
		if (interrupted ())
		  {
		    stop = true;
		    break;
		  }
		thread_sleep (0.2);
	      }
	  }

	/* the rows whose slot is beyond an entry's width, by the one worker that gets them */
	if (!stop && counted ([&] ()
	{
	  return m_input_handler->bitmap ().take_over (&thread_ref, worker, &error_code);
	  }))
	{
	  OID oid;
	  SCAN_CODE scan;
	  UINT64 rows = 0;
	  VPID last_vpid = VPID_INITIALIZER;

	  while (!stop
		 && (scan = counted ([&] ()
	  {
	    return m_input_handler->bitmap ().next_over (&thread_ref, &oid);
	    })) == S_SUCCESS)
	  {
	    VPID vpid;

	    if ((rows++ & 1023) == 0 && interrupted ())
	      {
		stop = true;
		break;
	      }
	    vpid.volid = oid.volid;
	    vpid.pageid = oid.pageid;
	    if (!VPID_EQ (&vpid, &last_vpid))
	      {
		/* the list is in OID order: a page's rows follow each other */
		heap_pages++;
		last_vpid = vpid;
	      }
	    read_page (vpid, nullptr, oid.slotid);
	  }
	  if (!stop && scan == S_ERROR)
	    {
	      raise ();
	    }
	}
	else if (error_code != NO_ERROR)
	  {
	    raise ();
	  }

	m_bitmap_heap_step = false;
	if (on_trace)
	  {
	    TSC_TICKS heap_end_tick;
	    TSCTIMEVAL tv_diff;

	    tsc_getticks (&heap_end_tick);
	    tsc_elapsed_time_usec (&tv_diff, heap_end_tick, heap_start_tick);
	    TSC_ADD_TIMEVAL (m_scan_id->scan_stats.bitmap_heap_time, tv_diff);
	    m_scan_id->scan_stats.bitmap_heap_fetches += m_bitmap_fixes.fetches;
	    m_scan_id->scan_stats.bitmap_heap_ioreads += m_bitmap_fixes.ioreads;
	    m_scan_id->scan_stats.bitmap_heap_pages += heap_pages;
	  }
      }
  }

  /* INDEX-only: after leaf supply exhausted, signal no-more-leaves, leave worker count, then help drain remaining shared overflow chains until the pool quiesces. */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::drain_late_joiner_chains (cubthread::entry &thread_ref, bool &stop)
  {
    if constexpr (ST == SCAN_TYPE::INDEX)
      {
	/* Order: signal_no_more_leaves before leave_worker so waiters seeing active==0 also see no_more_leaves. */
	m_input_handler->signal_no_more_leaves ();
	m_input_handler->leave_worker ();
	while (!stop)
	  {
	    PAGE_PTR ovf_page = nullptr;
	    DB_VALUE ovf_local_key;
	    bool ovf_local_clear_key = false;
	    int ovf_range = -1;
	    int ovf_slot_idx = -1;
	    db_make_null (&ovf_local_key);
	    scan_fixes since = {};
	    if (thread_ref.on_trace)
	      {
		since = read_fixes (thread_ref);
	      }
	    SCAN_CODE help = m_input_handler->wait_or_help_overflow (&thread_ref, ovf_page,
			     &ovf_local_key, &ovf_local_clear_key, ovf_range, ovf_slot_idx);
	    if (thread_ref.on_trace)
	      {
		add_scan_fixes (thread_ref, since);
	      }
	    if (help == S_END)
	      {
		break;
	      }
	    if (help == S_ERROR)
	      {
		if (m_interrupt->get_code() == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
		  {
		    m_err_messages->move_top_error_message_to_this();
		    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
		stop = true;
		break;
	      }
	    /* Ownership transfer: on S_SUCCESS, set_overflow_page adopts ovf_local_key body. */
	    int sp_err = m_slot_iterator.set_overflow_page (&thread_ref, ovf_page, &ovf_local_key,
			 ovf_local_clear_key, ovf_range, ovf_slot_idx);
	    if (sp_err != NO_ERROR)
	      {
		if (m_interrupt->get_code() == parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
		  {
		    m_err_messages->move_top_error_message_to_this();
		    m_interrupt->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
		stop = true;
		break;
	      }
	    /* drain_slot_oids returns S_END at completion or S_ERROR with stop=true on terminal failure. */
	    (void) drain_slot_oids (thread_ref, stop);
	  }
      }
  }

  /*
   * for_each_lookup_subquery () - call fn (clone subquery, leader subquery) for each list subquery the clone evaluates
   *   return: error code of the first fn that failed, or NO_ERROR
   *   fn(in): the function, which gets the clone's subquery and the leader's node of it (nullptr when it has none)
   *
   * Reason:
   *   The subqueries are those of the terms the clone's scans evaluate (hash_lookup_for_each_subquery ()), which may
   *   belong to the enclosing block (a hash join input's term).
   */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  template <typename Fn>
  int task<result_type, ST>::for_each_lookup_subquery (Fn fn)
  {
    assert (m_xasl != nullptr);
    assert (m_orig_xasl != nullptr);

    for (xasl_node *clone_node = m_xasl; clone_node != nullptr; clone_node = clone_node->scan_ptr)
      {
	int err_code = hash_lookup_for_each_subquery (clone_node, [this, &fn] (xasl_node *clone_subquery)
	{
	  return fn (clone_subquery, find_leader_subquery (clone_subquery));
	});
	if (err_code != NO_ERROR)
	  {
	    return err_code;
	  }
      }

    return NO_ERROR;
  }

  /*
   * bind_lookup_lists () - lend the leader's hashes to the clone's list subqueries of IN or NOT IN terms
   *   return: error code
   *
   * Behavior:
   *   - The leader built the hash of each such subquery whose list can get one as it executed the subquery
   *     (eval_hash_lookup_prepare ()).
   *   - The clone's term reads the leader's list, which initialize () lends to every uncorrelated table subquery
   *     (inject_precomp_into_clone (), CBRD-28426), so the clone borrows the hash over that list in place of building
   *     one itself.
   *   - unbind_lookup_lists () gives the hashes back.
   *
   * Steps (each subquery):
   *   Step 1: leave a subquery of no IN or NOT IN term, or one the leader did not execute.
   *   Step 2: borrow the leader's table (hash_lookup_bind_clone ()).
   */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  int task<result_type, ST>::bind_lookup_lists ()
  {
    int err_code = for_each_lookup_subquery ([] (xasl_node *clone_subquery, xasl_node *leader_subquery)
    {
      /* Step 1: a subquery of an IN or NOT IN term that the leader executed */
      const ALSM_EVAL_TERM *term = hash_lookup_get_term (clone_subquery);
      if (term == nullptr)
	{
	  return NO_ERROR;
	}

      if (leader_subquery == nullptr || leader_subquery->status != XASL_SUCCESS)
	{
	  /* the leader did not execute it: the clone executes it as the term reads it */
	  return NO_ERROR;
	}

      /* Step 2: the leader's table, a copy of the leader's tuples: the term reads the subquery's list object, which
       * inject_precomp_into_clone () gave the leader's list, whichever operand of the subquery the term is (an
       * aggregate compiles its argument twice, CBRD-28426) */
      assert (term->elemset->value.srlist_id->list_id == clone_subquery->list_id);

      return hash_lookup_bind_clone (clone_subquery, leader_subquery);
    });
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    ASSERT_NO_ERROR_OR_INTERRUPTED ();
    return NO_ERROR;
  }

  /*
   * unbind_lookup_lists () - give the leader's hashes back and free the clone's, before the clone is cleared
   *
   * Reason:
   *   - qexec_clear_xasl () does not give back a lent table (hash_lookup_destroy () frees only the clone's own).
   *   - qexec_clear_xasl () of the clone does not reach a subquery of the enclosing block, which
   *     restore_precomp_in_clone () left XASL_INITIALIZED.
   */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::unbind_lookup_lists ()
  {
    (void) for_each_lookup_subquery ([] (xasl_node *clone_subquery, xasl_node *leader_subquery)
    {
      hash_lookup_unbind_clone (clone_subquery);
      return NO_ERROR;
    });
  }

  /*
   * merge_lookup_stats () - merge the hash lookup stats of the clone's subqueries into the leader's nodes
   *
   * Reason:
   *   The subqueries of a hash join input's terms belong to the enclosing block, which merge_xasl_tree () does not
   *   reach (trace_storage_for_sibling_xasl::merge_lookup_stats ()).
   */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  void task<result_type, ST>::merge_lookup_stats ()
  {
    (void) for_each_lookup_subquery ([this] (xasl_node *clone_subquery, xasl_node *leader_subquery)
    {
      if (leader_subquery != nullptr)
	{
	  m_trace_handler->m_trace_storage_for_sibling_xasl.merge_lookup_stats (leader_subquery, clone_subquery);
	}
      return NO_ERROR;
    });
  }

  /*
   * find_leader_subquery () - the leader's node of a clone's subquery
   *   return: the node, or nullptr when the leader has none
   *   clone_subquery(in): the clone's subquery
   *
   * Reason:
   *   The clone is unpacked from the stream the leader's tree was, so a node keeps its header.id. A subquery of the
   *   enclosing block lies outside the leader's scan block, so the search goes up its precomp_parent links as
   *   inject_precomp_into_clone () does.
   */
  template <RESULT_TYPE result_type, SCAN_TYPE ST>
  xasl_node *task<result_type, ST>::find_leader_subquery (const xasl_node *clone_subquery) const
  {
    for (xasl_node *leader_block = m_orig_xasl; leader_block != nullptr; leader_block = leader_block->precomp_parent)
      {
	xasl_node *leader_subquery = xasl_find_by_id (leader_block, clone_subquery->header.id);
	if (leader_subquery != nullptr)
	  {
	    return leader_subquery;
	  }
      }

    return nullptr;
  }

  /* Explicit template instantiations */
  template class task<RESULT_TYPE::MERGEABLE_LIST, SCAN_TYPE::HEAP>;
  template class task<RESULT_TYPE::XASL_SNAPSHOT, SCAN_TYPE::HEAP>;
  template class task<RESULT_TYPE::BUILDVALUE_OPT, SCAN_TYPE::HEAP>;

  template class task<RESULT_TYPE::MERGEABLE_LIST, SCAN_TYPE::LIST>;
  template class task<RESULT_TYPE::BUILDVALUE_OPT, SCAN_TYPE::LIST>;

  template class task<RESULT_TYPE::MERGEABLE_LIST, SCAN_TYPE::INDEX>;
  template class task<RESULT_TYPE::BUILDVALUE_OPT, SCAN_TYPE::INDEX>;
}
