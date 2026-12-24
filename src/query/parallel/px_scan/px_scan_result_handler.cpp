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
 * px_scan_result_handler.cpp
 */

#include "px_scan_result_handler.hpp"
#include "alloc_error.hpp"
#include "error_code.h"
#include "error_manager.h"
#include "memory_alloc.h"
#include "object_primitive.h"
#include "query_opfunc.h"
#include "list_file.h"
#include "qfile_tuple_layout.h"
#include "dbtype_def.h"
#include "object_representation.h"
#include <chrono>
#include "dbtype.h"
#include "fetch.h"
#include "arithmetic.h"
#include "db_json.hpp"
#include "expr_compile.h"
#include "query_aggregate.hpp"
#include "xasl_aggregate.hpp"
#include "numeric_opfunc.h"	// SUM_ACC word accumulator
#include "object_domain.h"
#include "query_executor.h"
#include "binaryheap.h"
#include "px_scan_trace_handler.hpp"
#include "px_worker_manager.hpp"
#include "query_hash_join.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_scan
{
  template <RESULT_TYPE result_type>
  thread_local typename result_handler<result_type>::tls result_handler<result_type>::tl;

  thread_local AGGREGATE_TYPE *result_handler<RESULT_TYPE::BUILDVALUE_OPT>::tl_agg_p;
  thread_local OUTPTR_LIST *result_handler<RESULT_TYPE::BUILDVALUE_OPT>::tl_outptr_list_p;
  thread_local VAL_DESCR *result_handler<RESULT_TYPE::BUILDVALUE_OPT>::tl_vd;
  thread_local xasl_node *result_handler<RESULT_TYPE::BUILDVALUE_OPT>::tl_xasl_p;
  thread_local QFILE_TUPLE_RECORD result_handler<RESULT_TYPE::BUILDVALUE_OPT>::tl_tpl_buf;
  thread_local OR_BUF result_handler<RESULT_TYPE::BUILDVALUE_OPT>::tl_or_buf;

  /* A function that sees a value has its accumulator domain from the worker's unpack of the compiler's plan
   * (domain_plan_aggregate_accumulator); a worker neither resolves one nor falls back to its values: no domain here
   * fails the unresolved-domain check. */
  /* A worker's list opens with its columns' compiled domains (qdata_get_valptr_type_list): no column waits for a first
   * tuple to type it - PX keeps session variable reads off (px_scan_checker) and XASL generation types every other
   * column. A variable column here fails the unresolved-domain check (execution). */
  /* Whether a column of a worker's list has no domain; the first such column sets the unresolved-domain error
   * (ER_QPROC_DOMAIN_UNRESOLVED), which the caller moves to the leader. */
  static bool list_columns_unresolved (const qfile_tuple_value_type_list &type_list)
  {
    for (int i = 0; i < type_list.type_cnt; i++)
      {
	const TP_DOMAIN *domain = type_list.domp[i];
	if (domain == NULL || domain_is_variable (domain))
	  {
	    (void) domain_unresolved_error (i, domain != NULL ? TP_DOMAIN_TYPE (domain) : DB_TYPE_NULL);
	    return true;
	  }
      }
    return false;
  }

  template <RESULT_TYPE result_type>
  result_handler<result_type>::result_handler (QUERY_ID query_id, interrupt *interrupt_p,
      err_messages_with_lock *err_messages_p, int parallelism, XASL_NODE *orig_xasl_tree_for_domain_resolve)
  {
    m_parallelism = parallelism;
    m_query_id = query_id;
    m_interrupt_p = interrupt_p;
    m_err_messages_p = err_messages_p;
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	m_.orig_xasl = orig_xasl_tree_for_domain_resolve;
	m_.active_results = parallelism;
	/* the workers hand their lists over without an allocation */
	m_.writer_results.reserve (parallelism);
	m_.hgby_results.reserve (parallelism);
	m_.build_workers.reserve (parallelism);
	m_.is_hashbuild = (orig_xasl_tree_for_domain_resolve != nullptr
			   && orig_xasl_tree_for_domain_resolve->type == HASHBUILD_PROC);
	if (m_.is_hashbuild)
	  {
	    m_.g_hash_eligible = false;
	    m_.gby_skip = false;
	    m_.instnum_mode = parallel_scan::instnum_mode::NONE;
	  }
	else
	  {
	    m_.g_hash_eligible = (bool) orig_xasl_tree_for_domain_resolve->proc.buildlist.g_hash_eligible;
	    m_.gby_skip = (orig_xasl_tree_for_domain_resolve->type == BUILDLIST_PROC
			   && orig_xasl_tree_for_domain_resolve->spec_list != nullptr
			   && orig_xasl_tree_for_domain_resolve->spec_list->indexptr != nullptr
			   && orig_xasl_tree_for_domain_resolve->spec_list->indexptr->groupby_skip);
	    /* the leader turned the hash off for a group by skip (qexec_execute_mainblock_internal ()) */
	    assert (!m_.gby_skip || !m_.g_hash_eligible);

	    m_.instnum_mode = parallel_scan::detect_instnum_mode (orig_xasl_tree_for_domain_resolve,
			      m_.rownum_col_indices, m_.instnum_draw);
	  }
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	m_.list_id_headers.resize (parallelism);
	m_.list_id_header_index.store (0);
	m_.current_read_spec = nullptr;
	for (list_id_header &list_id_header : m_.list_id_headers)
	  {
	    VPID64_t vpid;
	    vpid.vpid.pageid = NULL_PAGEID;
	    vpid.vpid.volid = NULL_VOLID;
	    list_id_header.m_first_vpid.store (vpid);
	    list_id_header.m_last_vpid.store (vpid);
	    list_id_header.m_list_closed.store (false);
	    list_id_header.m_valid.store (false);
	    list_id_header.m_list_id_p = nullptr;
	    list_id_header.m_type_list.resize (0);
	    list_id_header.m_type_cnt = 0;
	  }
	m_.read_specs.resize (parallelism);
	for (int i = 0; i < parallelism; i++)
	  {
	    m_.read_specs[i].list_id_header_p = &m_.list_id_headers[i];
	    m_.read_specs[i].read_ended = false;
	    m_.read_specs[i].list_scan_id_opened = false;
	  }
      }
    else
      {
	assert (false);
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::set_trace_handler (trace_handler *trace_handler_p)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	m_.trace_handler_p = trace_handler_p;
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::set_orig_vd (VAL_DESCR *orig_vd)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	m_.orig_vd = orig_vd;
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::set_worker_manager (void *worker_manager_p)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	m_.worker_manager_p = worker_manager_p;
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::set_hashbuild_append ()
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	assert (m_.is_hashbuild);
	m_.hashbuild_append = true;
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::set_instnum_seed (INT64 already_emitted)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	m_.instnum_draw.seed (already_emitted);
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::read_initialize (THREAD_ENTRY *thread_p)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	/* do nothing */
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	tl.tpl_buf = QFILE_TUPLE_RECORD_INITIALIZER;
      }
    else
      {
	assert (false);
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::read_finalize (THREAD_ENTRY *thread_p)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	for (QFILE_LIST_ID *list_id : m_.writer_results)
	  {
	    if (list_id != nullptr && list_id->type_list.type_cnt > 0)
	      {
		qfile_destroy_list (thread_p, list_id);
		QFILE_FREE_AND_INIT_LIST_ID (list_id);
	      }
	  }
	m_.writer_results.clear();
	for (QFILE_LIST_ID *list_id : m_.hgby_results)
	  {
	    if (list_id != nullptr && list_id->type_list.type_cnt > 0)
	      {
		qfile_destroy_list (thread_p, list_id);
		QFILE_FREE_AND_INIT_LIST_ID (list_id);
	      }
	  }
	m_.hgby_results.clear();
	/* runs the leader did not adopt (a worker failed) */
	for (QFILE_LIST_ID *list_id : m_.gby_runs)
	  {
	    qfile_destroy_list (thread_p, list_id);
	    QFILE_FREE_AND_INIT_LIST_ID (list_id);
	  }
	m_.gby_runs.clear();
	if (!m_.build_workers.empty ())
	  {
	    hjoin_px_build_workers_destroy (thread_p, m_.build_workers.data (), (int) m_.build_workers.size ());
	    m_.build_workers.clear ();
	  }
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	for (read_spec &read_spec : m_.read_specs)
	  {
	    if (read_spec.list_scan_id_opened)
	      {
		qfile_close_scan (thread_p, &read_spec.list_scan_id);
	      }
	  }
	m_.read_specs.clear();
	for (list_id_header &list_id_header : m_.list_id_headers)
	  {
	    if (list_id_header.m_list_id_p != nullptr)
	      {
		assert (list_id_header.m_list_id_p->last_pgptr == nullptr);
		qfile_destroy_list (thread_p, list_id_header.m_list_id_p);
		QFILE_FREE_AND_INIT_LIST_ID (list_id_header.m_list_id_p);
	      }
	    for (std::atomic<TP_DOMAIN *> *type_list_p : list_id_header.m_type_list)
	      {
		delete type_list_p;
	      }
	    list_id_header.m_type_list.clear ();
	    list_id_header.m_type_cnt = 0;
	  }
	m_.list_id_headers.clear();
	m_.current_read_spec = nullptr;
	if (tl.tpl_buf.size > 0 && tl.tpl_buf.tpl != nullptr)
	  {
	    db_private_free_and_init (thread_p, tl.tpl_buf.tpl);
	    tl.tpl_buf.size = 0;
	  }
      }
    else
      {
	assert (false);
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::write_initialize (THREAD_ENTRY *thread_p, OUTPTR_LIST *outptr_list,
      XASL_NODE *curr_xasl, VAL_DESCR *vd)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	tl.write_initialized = false;
	tl.build_worker = nullptr;
	tl.vd = vd;
	if (m_.is_hashbuild)
	  {
	    tl.xasl = curr_xasl;
	    struct hjoin_px_build_worker *w =
		    hjoin_px_build_worker_create (thread_p, m_.orig_xasl, curr_xasl, m_query_id, m_.hashbuild_append,
						  m_parallelism);
	    if (w == nullptr)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return;
	      }
	    {
	      std::lock_guard<std::mutex> lock (m_.writer_results_mutex);
	      m_.build_workers.push_back (w);
	    }
	    tl.build_worker = w;
	    tl.write_initialized = true;
	    return;
	  }
	{
	  std::lock_guard<std::mutex> lock (m_.writer_results_mutex);
	  qfile_tuple_value_type_list type_list;
	  int err_code = NO_ERROR;
	  QFILE_LIST_ID *list_id;
	  err_code = qdata_get_valptr_type_list (thread_p, outptr_list, &type_list);
	  if (err_code == NO_ERROR && list_columns_unresolved (type_list))
	    {
	      err_code = ER_QPROC_DOMAIN_UNRESOLVED;
	      if (type_list.domp != nullptr)
		{
		  db_private_free_and_init (thread_p, type_list.domp);
		}
	    }
	  if (err_code != NO_ERROR)
	    {
	      m_err_messages_p->move_top_error_message_to_this();
	      m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	      return;
	    }
	  list_id = qfile_open_list (thread_p, &type_list, NULL, m_query_id,
				     QFILE_FLAG_ALL | QFILE_FLAG_NO_MEMBUF | XASL_LIST_BACKWARD_FLAG (curr_xasl), NULL);
	  if (!list_id)
	    {
	      m_err_messages_p->move_top_error_message_to_this();
	      m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	      return;
	    }
	  m_.writer_results.push_back (list_id);
	  tl.writer_result_p = list_id;
	  if (type_list.domp != nullptr)
	    {
	      db_private_free_and_init (thread_p, type_list.domp);
	    }
	  if (m_.instnum_mode == parallel_scan::instnum_mode::ATOMIC_DRAW && !m_.instnum_draw.limit_resolved)
	    {
	      /* resolve the rhs once under the mutex; all workers carry the same host variables. */
	      if (parallel_scan::resolve_instnum_limit (thread_p, m_.instnum_draw, tl.vd) != NO_ERROR)
		{
		  m_err_messages_p->move_top_error_message_to_this();
		  m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  return;
		}
	    }
	}
	if (qfile_tpl_descr_alloc_values (&tl.writer_result_p->tpl_descr, tl.writer_result_p->type_list.type_cnt) != NO_ERROR)
	  {
	    m_err_messages_p->move_top_error_message_to_this();
	    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    return;
	  }
	tl.tpl_buf.tpl = (char *) db_private_alloc (thread_p, DB_PAGESIZE);
	if (tl.tpl_buf.tpl == nullptr)
	  {
	    m_err_messages_p->move_top_error_message_to_this();
	    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    return;
	  }
	tl.tpl_buf.size = DB_PAGESIZE;
	tl.xasl = curr_xasl;
	if (m_.instnum_mode != parallel_scan::instnum_mode::NONE && tl.xasl->instnum_val != nullptr)
	  {
	    /* guarantee a V_BOUND 8-byte BIGINT slot: renumber mode overwrites it at merge,
	     * atomic mode stores the drawn number before each emit. */
	    db_make_bigint (tl.xasl->instnum_val, 0);
	  }
	tl.instnum_quota_done = false;	/* tls outlives the scan; a reused worker must not inherit it */
	tl.agg_hash_state = HS_NONE;
	if (m_.g_hash_eligible)
	  {
	    /* the worker aggregates into its own clone, whose accumulator domains its unpack planned */
	    if (qexec_alloc_agg_hash_context_buildlist_xasl (thread_p, curr_xasl, vd->xasl_state, true) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return;
	      }
	    tl.agg_hash_state = HS_ACCEPT_ALL;
	    qdata_link_shared_accumulators (curr_xasl->proc.buildlist.g_agg_list, vd);
	  }
	if (m_.gby_skip)
	  {
	    /* the clone's accumulator domains were planned at its unpack, as the hash setup above */
	    qdata_link_shared_accumulators (curr_xasl->proc.buildlist.g_agg_list, vd);
	    if (qexec_gby_skip_open_worker (thread_p, curr_xasl, vd->xasl_state) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return;
	      }
	  }
	/* setup failure leaves curr_xasl->topn_items NULL; worker falls back to plain BUILDLIST and final ORDER BY+LIMIT runs on main's concat list_id via qexec_orderby_distinct_by_sorting. */
	tl.is_topn = false;
	if (m_.orig_xasl->topn_items != nullptr && curr_xasl->type == BUILDLIST_PROC)
	  {
	    if (qexec_setup_topn_proc (thread_p, curr_xasl, vd) != NO_ERROR)
	      {
		/* clear stale error so subsequent worker handling reports its own. */
		er_clear ();
		assert (curr_xasl->topn_items == nullptr);
	      }
	    else if (curr_xasl->topn_items != nullptr)
	      {
		tl.is_topn = true;
		if (m_.trace_handler_p != nullptr)
		  {
		    m_.trace_handler_p->set_topnsort_used ();
		  }
	      }
	  }
	tl.write_initialized = true;
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	int index;
	tl.list_id_header_p = nullptr;
	tl.tpl_buf.tpl = (char *)db_private_alloc (thread_p, DB_PAGESIZE);
	if (tl.tpl_buf.tpl == nullptr)
	  {
	    if (er_errid () == NO_ERROR)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, DB_PAGESIZE);
	      }
	    m_err_messages_p->move_top_error_message_to_this();
	    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    return;
	  }
	tl.tpl_buf.size = DB_PAGESIZE;
	index = m_.list_id_header_index.fetch_add (1, std::memory_order_acq_rel);
	tl.list_id_header_p = &m_.list_id_headers[index];
      }
    else
      {
	assert (false);
      }
  }

  template <RESULT_TYPE result_type>
  QFILE_LIST_ID *result_handler<result_type>::gby_list ()
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	return tl.writer_result_p;
      }
    return nullptr;
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::gby_sync ()
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	if (tl.xasl != nullptr && tl.xasl->proc.buildlist.agg_hash_context != nullptr)
	  {
	    tl.agg_hash_state = tl.xasl->proc.buildlist.agg_hash_context->state;
	  }
      }
  }

  template <RESULT_TYPE result_type>
  struct hjoin_px_build_worker *result_handler<result_type>::hashbuild_worker ()
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	return m_.is_hashbuild ? tl.build_worker : nullptr;
      }
    return nullptr;
  }

  /* An exception cut the worker short, and the interrupt is set: write_finalize () only releases what the worker holds.
   * Its hash table, its top-N heap and its group by state may be half changed; qexec_clear_xasl () frees them. */
  template <RESULT_TYPE result_type>
  void result_handler<result_type>::abandon_write ()
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	/* the reader sees the interrupt and does not wait for this worker's result; the finish of a hash build worker
	 * looks at the interrupt itself */
	if (!m_.is_hashbuild)
	  {
	    tl.write_initialized = false;
	    tl.is_topn = false;
	  }
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::write_finalize (THREAD_ENTRY *thread_p)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	if (m_.is_hashbuild)
	  {
	    bool has_error = (m_interrupt_p->get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT);
	    if (tl.build_worker != nullptr)
	      {
		int ferr = hjoin_px_build_worker_finish (thread_p, tl.build_worker, has_error);
		tl.build_worker = nullptr;
		if (ferr != NO_ERROR)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
	      }
	    tl.vd = nullptr;
	    tl.xasl = nullptr;
	    if (tl.write_initialized)
	      {
		tl.write_initialized = false;
		std::lock_guard<std::mutex> lock (m_result_mutex);
		m_.active_results--;
		if (m_.active_results == 0)
		  {
		    m_result_cv.notify_all ();
		  }
	      }
	    return;
	  }
	if (!tl.write_initialized)
	  {
	    /* write_initialize () stopped at an error, or an exception cut the worker short (abandon_write ()). The
	     * interrupt is set, so the reader no longer waits for this worker; release only what it got, since tl.xasl
	     * and the hash context may be unset or half changed */
	    if (tl.writer_result_p != nullptr)
	      {
		qfile_close_list (thread_p, tl.writer_result_p);
		if (tl.writer_result_p->tpl_descr.f_valp != nullptr)
		  {
		    free_and_init (tl.writer_result_p->tpl_descr.f_valp);
		  }
		tl.writer_result_p = nullptr;
	      }
	    if (tl.tpl_buf.tpl != nullptr)
	      {
		db_private_free (thread_p, tl.tpl_buf.tpl);
		tl.tpl_buf.tpl = nullptr;
	      }
	    tl.vd = nullptr;
	    return;
	  }

	QFILE_LIST_ID **gby_runs = nullptr;
	int gby_run_cnt = 0;
	INT64 gby_rows = 0;
	bool gby_append = false;
	if (m_.gby_skip)
	  {
	    /* the last group goes to the worker's last run; the runs are handed over below */
	    if (qexec_gby_skip_end_worker (thread_p, tl.xasl, &gby_runs, &gby_run_cnt, &gby_rows) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	      }
	    else
	      {
		gby_append = true;
	      }
	  }

	AGGREGATE_HASH_CONTEXT *context = tl.xasl->proc.buildlist.agg_hash_context;
	bool hash_aggregate_append = m_.g_hash_eligible;
	if (hash_aggregate_append)
	  {
	    if (qdata_save_agg_htable_to_list (thread_p, context->hash_table, tl.writer_result_p,
					       context->part_list_id, context->temp_dbval_array) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		/* skip append: part_list_id freed by qexec_clear_xasl; touching m_.hgby_results would corrupt it. */
		hash_aggregate_append = false;
	      }
	    if (context->part_list_id != NULL)
	      {
		qfile_close_list (thread_p, context->part_list_id);
	      }
	  }
	/* small-input case: heap survived all writes without overflow, flush before close. */
	if (tl.is_topn)
	  {
	    if (qexec_topn_tuples_to_list_id (thread_p, tl.xasl, tl.vd->xasl_state, false,
					      tl.writer_result_p) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	      }
	    tl.is_topn = false;
	    assert (tl.xasl->topn_items == nullptr);
	  }
	qfile_close_list (thread_p, tl.writer_result_p);

	assert (tl.writer_result_p->last_pgptr == nullptr);
	if (tl.writer_result_p != nullptr && tl.writer_result_p->tpl_descr.f_valp != nullptr)
	  {
	    free_and_init (tl.writer_result_p->tpl_descr.f_valp);
	  }
	tl.writer_result_p = nullptr;
	if (tl.tpl_buf.tpl != nullptr)
	  {
	    db_private_free (thread_p, tl.tpl_buf.tpl);
	    tl.tpl_buf.tpl = nullptr;
	  }
	tl.vd = nullptr;
	{
	  std::lock_guard<std::mutex> lock (m_result_mutex);

	  if (hash_aggregate_append)
	    {
	      AGGREGATE_HASH_CONTEXT *leader = m_.orig_xasl->proc.buildlist.agg_hash_context;

	      m_.hgby_results.push_back (context->part_list_id);
	      context->part_list_id = NULL;
	      /* the keys this worker's table saw, for the leader's merge of the leftovers */
	      if (leader != NULL)
		{
		  qdata_key_sketch_merge (leader->key_sketch, context->key_sketch);
		  leader->key_sketch_partial |= (context->key_sketch_partial || context->state == HS_REJECT_ALL);
		}
	      /* a worker that read no rows neither kept nor gave up hashing */
	      if (context->tuple_count > 0 && context->state > m_.hgby_state)
		{
		  m_.hgby_state = context->state;
		}
	    }
	  if (gby_append)
	    {
	      int err_code = cubmem::catch_alloc_error ([&] ()
	      {
		m_.gby_runs.insert (m_.gby_runs.end (), gby_runs, gby_runs + gby_run_cnt);
	      });
	      if (err_code == NO_ERROR)
		{
		  m_.gby_rows += gby_rows;
		}
	      else
		{
		  for (int i = 0; i < gby_run_cnt; i++)
		    {
		      qfile_destroy_list (thread_p, gby_runs[i]);
		      QFILE_FREE_AND_INIT_LIST_ID (gby_runs[i]);
		    }
		  m_err_messages_p->move_top_error_message_to_this ();
		  m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		}
	    }

	  m_.active_results--;
	  if (m_.active_results == 0)
	    {
	      m_result_cv.notify_all();
	    }
	}
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	VPID64_t last_vpid;
	if (tl.tpl_buf.size > 0 && tl.tpl_buf.tpl != nullptr)
	  {
	    db_private_free_and_init (thread_p, tl.tpl_buf.tpl);
	    tl.tpl_buf.size = 0;
	  }
	if (tl.list_id_header_p == nullptr)
	  {
	    /* write_initialize () failed before claiming a list_id_header slot */
	    return;
	  }
	if (tl.list_id_header_p->m_list_id_p != nullptr)
	  {
	    qfile_close_list (thread_p, tl.list_id_header_p->m_list_id_p);
	    last_vpid.vpid = tl.list_id_header_p->m_list_id_p->last_vpid;
	    tl.list_id_header_p->m_last_vpid.store (last_vpid, std::memory_order_release);
	    if (VPID_EQ (&tl.list_id_header_p->m_list_id_p->last_vpid, &tl.list_id_header_p->m_list_id_p->first_vpid))
	      {
		tl.list_id_header_p->m_first_vpid.store (last_vpid, std::memory_order_release);
	      }
	    tl.list_id_header_p->m_valid.store (true, std::memory_order_release);
	  }
	tl.list_id_header_p->m_list_closed.store (true, std::memory_order_release);
	m_result_cv.notify_all ();
	tl.list_id_header_p = nullptr;
      }
    else
      {
	assert (false);
      }
  }

  template <RESULT_TYPE result_type>
  void result_handler<result_type>::get_valid_read_spec ()
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	return;
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	bool found = false;
	read_spec *read_spec_p;
	list_id_header *list_id_header_p;
	int ended_count;
	VPID first_vpid, last_vpid;
	VPID next_vpid;
	do
	  {
	    parallel_query::interrupt::interrupt_code code = m_interrupt_p->get_code ();
	    if (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
		&& code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
	      {
		break;
	      }
	    found = false;
	    ended_count = 0;
	    for (int i = 0; i < m_parallelism; i++)
	      {
		read_spec_p = &m_.read_specs[i];
		if (!read_spec_p->read_ended)
		  {
		    list_id_header_p = read_spec_p->list_id_header_p;
		    if (list_id_header_p->m_valid.load (std::memory_order_acquire))
		      {
			if (list_id_header_p->m_list_closed.load (std::memory_order_acquire))
			  {
			    m_.current_read_spec = read_spec_p;
			    found = true;
			    break;
			  }
			else
			  {
			    first_vpid = list_id_header_p->m_first_vpid.load (std::memory_order_acquire).vpid;
			    last_vpid = list_id_header_p->m_last_vpid.load (std::memory_order_acquire).vpid;
			    if (!VPID_EQ (&first_vpid, &last_vpid))
			      {
				if (read_spec_p->list_scan_id_opened == false)
				  {
				    m_.current_read_spec = read_spec_p;
				    found = true;
				    break;
				  }
				else
				  {
				    QFILE_GET_NEXT_VPID (&next_vpid, read_spec_p->list_scan_id.curr_pgptr);
				    if (next_vpid.pageid == last_vpid.pageid && next_vpid.volid == last_vpid.volid)
				      {
					found = false;
					continue;
				      }
				    else
				      {
					m_.current_read_spec = read_spec_p;
					found = true;
					break;
				      }
				  }
			      }
			  }
		      }
		    else if (list_id_header_p->m_list_closed.load (std::memory_order_acquire))
		      {
			ended_count++;
		      }
		  }
		else
		  {
		    ended_count++;
		  }
	      }
	    if (ended_count == m_parallelism)
	      {
		found = true;
		break;
	      }
	    if (!found)
	      {
		std::unique_lock<std::mutex> lock (m_result_mutex);
		m_result_cv.wait_for (lock, std::chrono::microseconds (50));
	      }
	  }
	while (!found);
      }
    else
      {
	assert (false);
      }
  }

  /* a dropped segment would silently truncate the result, and the ROWNUM watermark taken from
   * dest->tuple_cnt would go with it, so connect failures are propagated. */
  int merge_list_ids (THREAD_ENTRY *thread_p, QFILE_LIST_ID *dest, std::vector<QFILE_LIST_ID *> &lists)
  {
    QFILE_LIST_ID *tmp_merged_list = nullptr;
    int error = NO_ERROR;
    for (QFILE_LIST_ID *list_id : lists)
      {
	assert (list_id != nullptr);
	assert (list_id->last_pgptr == nullptr);
	if (error == NO_ERROR && list_id->tuple_cnt > 0)
	  {
	    if (tmp_merged_list == nullptr)
	      {
		tmp_merged_list = list_id;
		continue;
	      }
	    if (qfile_connect_list (thread_p, tmp_merged_list, list_id) == NO_ERROR)
	      {
		continue;
	      }
	    /* a page fix fails once another job interrupted the transaction (CBRD-28416). No list is connected after a
	     * failure, as px_merge_join does: a later connect would succeed over the error left set
	     * (ASSERT_NO_ERROR_OR_INTERRUPTED () of qfile_connect_list ()) */
	    error = ER_FAILED;
	  }
	/* an empty list, the one not chained and every one after it: lists is cleared below, so nothing else would
	 * destroy them -- their count would stay on the main thread */
	qfile_destroy_list (thread_p, list_id);
	QFILE_FREE_AND_INIT_LIST_ID (list_id);
      }
    lists.clear();
    if (error != NO_ERROR)
      {
	/* dest is left as it was: the merged list and the lists chained to it have no other owner */
	if (tmp_merged_list != nullptr)
	  {
	    qfile_destroy_list (thread_p, tmp_merged_list);
	    QFILE_FREE_AND_INIT_LIST_ID (tmp_merged_list);
	  }
	return error;
      }
    if (tmp_merged_list != nullptr)
      {
	if (dest->tuple_cnt > 0)
	  {
	    if (dest->last_pgptr != nullptr)
	      {
		qfile_close_list (thread_p, dest);
	      }
	    if (qfile_connect_list (thread_p, dest, tmp_merged_list) != NO_ERROR)
	      {
		/* not chained to dest: the merged list and the lists chained to it have no other owner */
		error = ER_FAILED;
		qfile_destroy_list (thread_p, tmp_merged_list);
		QFILE_FREE_AND_INIT_LIST_ID (tmp_merged_list);
	      }
	  }
	else
	  {
	    if (dest->type_list.type_cnt > 0)
	      {
		qfile_destroy_list (thread_p, dest);
	      }
	    if (qfile_copy_list_id (dest, tmp_merged_list, true, QFILE_MOVE_DEPENDENT) != NO_ERROR)
	      {
		error = ER_FAILED;
		qfile_destroy_list (thread_p, tmp_merged_list);
	      }
	    QFILE_FREE_AND_INIT_LIST_ID (tmp_merged_list);
	  }
      }
    return error;
  }

  /* merge_list_ids () leaves this list closed and descriptor-less, but the main thread still appends to it. */
  int restore_agg_part_list_for_append (THREAD_ENTRY *thread_p, QFILE_LIST_ID *part_list_id)
  {
    if (part_list_id->tpl_descr.f_valp == nullptr && part_list_id->type_list.type_cnt > 0)
      {
	/* f_len lives inside the f_valp allocation, so the array has to come from the allocator that sizes both:
	 * a bare f_valp malloc would leave the size pass writing f_len through the null the copy left behind. */
	part_list_id->tpl_descr.f_cnt = part_list_id->type_list.type_cnt;
	if (qfile_tpl_descr_alloc_values (&part_list_id->tpl_descr, part_list_id->type_list.type_cnt) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
      }

    if (part_list_id->tuple_cnt > 0 && part_list_id->last_pgptr == nullptr)
      {
	return qfile_reopen_list_as_append_mode (thread_p, part_list_id);
      }

    return NO_ERROR;
  }

  template <RESULT_TYPE result_type>
  SCAN_CODE result_handler<result_type>::read (THREAD_ENTRY *thread_p, read_dest_type *dest)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	{
	  std::unique_lock<std::mutex> lock (m_result_mutex);
	  if (m_.active_results != 0)
	    {
	      while (m_.active_results != 0)
		{
		  m_result_cv.wait_for (lock, std::chrono::microseconds (50));
		  parallel_query::interrupt::interrupt_code code = m_interrupt_p->get_code();
		  /* INST_NUM_SATISFIED is a benign early-stop: keep waiting for workers to finalize. */
		  if (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
		      && code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
		    {
		      return S_ERROR;
		    }
		}
	    }
	}

	{
	  parallel_query::interrupt::interrupt_code code = m_interrupt_p->get_code();
	  if (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
	      && code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
	    {
	      return S_ERROR;
	    }
	}

	if (m_.is_hashbuild)
	  {
	    auto *wm = static_cast<parallel_query::worker_manager *> (m_.worker_manager_p);
	    /* Wait for all Wave B1 tasks to exit retire() so every reserved worker slot is available for Wave B2. */
	    if (wm != nullptr)
	      {
		wm->wait_workers ();
	      }
	    int ferr = m_.hashbuild_append
		       ? hjoin_px_build_leader_append (thread_p, m_.orig_xasl,
			   m_.build_workers.empty () ? nullptr : m_.build_workers.data (),
			   (int) m_.build_workers.size ())
		       : hjoin_px_build_leader_finalize (thread_p, m_.orig_xasl,
			   m_.build_workers.empty () ? nullptr : m_.build_workers.data (),
			   (int) m_.build_workers.size (), m_.worker_manager_p);
	    hjoin_px_build_workers_destroy (thread_p, m_.build_workers.empty () ? nullptr : m_.build_workers.data (),
					    (int) m_.build_workers.size ());
	    m_.build_workers.clear ();
	    if (ferr != NO_ERROR)
	      {
		return S_ERROR;
	      }
	    return S_END;
	  }

	/* A partition read serially before this one left its rows in the leader's top-N heap, not in dest:
	 * flush them into dest so they join the worker lists; the final ORDER BY then sorts the whole list. */
	if (m_.orig_xasl->topn_items != nullptr && m_.orig_xasl->topn_items->heap->element_count > 0)
	  {
	    if (qexec_topn_tuples_to_list_id (thread_p, m_.orig_xasl, m_.orig_vd->xasl_state, false, NULL) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return S_ERROR;
	      }
	    assert (m_.orig_xasl->topn_items == nullptr);
	  }

	/* Restamp by merged position. RENUMBER left the columns unnumbered; ATOMIC_DRAW put the number
	 * each worker drew there, which is not where the row lands once the worker lists are chained -
	 * serial guarantees the k-th returned row carries k, so the merge has to restore that. */
	if (m_.instnum_mode != parallel_scan::instnum_mode::NONE && !m_.rownum_col_indices.empty ())
	  {
	    if (parallel_scan::renumber_instnum_lists (thread_p, m_.writer_results, m_.rownum_col_indices,
		dest->tuple_cnt) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return S_ERROR;
	      }
	  }

	if (merge_list_ids (thread_p, dest, m_.writer_results) != NO_ERROR)
	  {
	    m_err_messages_p->move_top_error_message_to_this();
	    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    return S_ERROR;
	  }
	/* the merged worker lists became the (top-most) xasl's result: it must be backward capable */
	assert (!XASL_IS_FLAGED (m_.orig_xasl, XASL_TOP_MOST_XASL) || dest->type_list.type_cnt == 0
		|| QFILE_LIST_IS_BACKWARD (dest));

	if (m_.instnum_mode != parallel_scan::instnum_mode::NONE)
	  {
	    /* a later block of the same scan may run serially and resume from instnum_val, so leave the
	     * watermark there; the parallel path takes it from dest->tuple_cnt instead. */
	    if (m_.orig_xasl->instnum_val != nullptr)
	      {
		db_make_bigint (m_.orig_xasl->instnum_val, dest->tuple_cnt);
	      }
	  }

	if (m_.g_hash_eligible)
	  {
	    BUILDLIST_PROC_NODE *buildlist_proc = &m_.orig_xasl->proc.buildlist;
	    if (merge_list_ids (thread_p, buildlist_proc->agg_hash_context->part_list_id, m_.hgby_results) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return S_ERROR;
	      }
	    if (restore_agg_part_list_for_append (thread_p, buildlist_proc->agg_hash_context->part_list_id) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return S_ERROR;
	      }
	    /* trace 'hash: partial' once any worker gave up hashing, 'hash: true' only if all kept it; never moves back
	     * (see qexec_hash_gby_agg_tuple) */
	    if (m_.hgby_state > m_.orig_xasl->groupby_stats.groupby_hash)
	      {
		m_.orig_xasl->groupby_stats.groupby_hash = m_.hgby_state;
	      }
	  }

	if (m_.gby_skip)
	  {
	    /* the leader merges the runs when its scan ends (qexec_gby_skip_end ()) */
	    if (qexec_gby_skip_adopt_runs (thread_p, m_.orig_xasl, m_.gby_runs.data (), (int) m_.gby_runs.size (),
					   m_.gby_rows) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return S_ERROR;
	      }
	    m_.gby_runs.clear ();
	    m_.gby_rows = 0;
	  }

	/* the leader's heap was flushed into dest above (or never got a row); falls through to qexec_orderby_distinct_by_sorting on the merged list_id at qexec_orderby_distinct (orderby_topnsort intentionally not set). */
	qexec_clear_topn_items (thread_p, m_.orig_xasl);

	return S_END;
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	SCAN_CODE scan_code = S_SUCCESS;
	bool should_retry = false;
	QFILE_LIST_SCAN_ID *list_scan_id_p;
	QFILE_LIST_ID *list_id_p;
	list_id_header *list_id_header_p;
	VPID first_vpid, last_vpid;
	bool list_closed;
	VPID next_vpid;
	int err_code;
	TP_DOMAIN *domain_p;
	QFILE_TUPLE_WALK walk;
	bool is_null;
	QPROC_DB_VALUE_LIST val_list_iterator;
	int val_list_index;

	do
	  {
	    should_retry = false;
	    if (m_.current_read_spec == nullptr)
	      {
		get_valid_read_spec ();
		if (m_.current_read_spec == nullptr)
		  {
		    parallel_query::interrupt::interrupt_code code = m_interrupt_p->get_code ();
		    if (code != parallel_query::interrupt::interrupt_code::NO_INTERRUPT
			&& code != parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED)
		      {
			return S_ERROR;
		      }
		    return S_END;
		  }
	      }
	    list_scan_id_p = &m_.current_read_spec->list_scan_id;
	    list_id_p = m_.current_read_spec->list_id_header_p->m_list_id_p;
	    list_id_header_p = m_.current_read_spec->list_id_header_p;
	    assert (m_.current_read_spec != nullptr && m_.current_read_spec->list_id_header_p != nullptr
		    && m_.current_read_spec->list_id_header_p->m_valid.load (std::memory_order_relaxed));

	    first_vpid = list_id_header_p->m_first_vpid.load (std::memory_order_acquire).vpid;
	    last_vpid = list_id_header_p->m_last_vpid.load (std::memory_order_acquire).vpid;
	    list_closed = list_id_header_p->m_list_closed.load (std::memory_order_acquire);
	    assert (first_vpid.pageid != NULL_PAGEID && last_vpid.pageid != NULL_PAGEID);

	    if (unlikely (list_id_p == nullptr))
	      {
		m_.current_read_spec->read_ended = true;
		list_id_header_p->m_valid.store (false, std::memory_order_release);
		m_.current_read_spec = nullptr;
		should_retry = true;
		continue;
	      }

	    if (unlikely (m_.current_read_spec->list_scan_id_opened == false))
	      {
		qfile_open_list_scan (list_id_p, list_scan_id_p);
		m_.current_read_spec->list_scan_id_opened = true;
	      }
	    if (unlikely (!list_closed && list_scan_id_p->position == S_ON))
	      {
		if (list_scan_id_p->curr_tplno >= QFILE_GET_TUPLE_COUNT (list_scan_id_p->curr_pgptr) - 1)
		  {
		    QFILE_GET_NEXT_VPID (&next_vpid, list_scan_id_p->curr_pgptr);
		    if (next_vpid.pageid == NULL_PAGEID)
		      {
			/* end of list */
		      }
		    else
		      {
			if (next_vpid.pageid == last_vpid.pageid && next_vpid.volid == last_vpid.volid)
			  {
			    /* next page is in write-phase */
			    should_retry = true;
			    continue;
			  }
		      }
		  }
	      }

	    scan_code = qfile_scan_list_next (thread_p, list_scan_id_p, &tl.tpl_buf, PEEK);
	    if (unlikely (!VPID_EQ (&list_scan_id_p->curr_vpid, &first_vpid)))
	      {
		VPID64_t vpid;
		vpid.vpid = list_scan_id_p->curr_vpid;
		list_id_header_p->m_first_vpid.store (vpid, std::memory_order_release);
		first_vpid = list_scan_id_p->curr_vpid;
	      }

	    if (unlikely (scan_code != S_SUCCESS))
	      {
		if (scan_code == S_ERROR)
		  {
		    m_err_messages_p->move_top_error_message_to_this();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return S_ERROR;
		  }
		else
		  {
		    m_.current_read_spec->read_ended = true;
		    list_id_header_p->m_valid.store (false, std::memory_order_release);
		    m_.current_read_spec = nullptr;
		    should_retry = true;
		    continue;
		  }
	      }

	    /* domain-driven sequential walk: the atomic domains drive the deform, read only after the header is published. */
	    qfile_tuple_walk_init (&walk, tl.tpl_buf.tpl, list_id_header_p->m_list_id_p->type_list.hdr_size,
				   list_id_header_p->m_type_cnt);

	    for (val_list_iterator = dest->valp, val_list_index = 0; val_list_iterator
		 && val_list_index < dest->val_cnt; val_list_iterator = val_list_iterator->next, val_list_index++)
	      {
		domain_p = (TP_DOMAIN *)list_id_header_p->m_type_list[val_list_index]->load (std::memory_order_acquire);
		pr_clear_value (val_list_iterator->val);
		err_code = qfile_tuple_walk_read_value (&walk, domain_p, val_list_iterator->val, false, &is_null);
		if (err_code != NO_ERROR)
		  {
		    return S_ERROR;
		  }
		if (is_null)
		  {
		    db_make_null (val_list_iterator->val);
		  }
	      }
	    return S_SUCCESS;
	  }
	while (should_retry);

	return S_SUCCESS;
      }
    else
      {
	assert (false);
	return S_ERROR;
      }
  }

  template <RESULT_TYPE result_type>
  bool result_handler<result_type>::write (THREAD_ENTRY *thread_p, write_dest_type *src)
  {
    if constexpr (result_type == RESULT_TYPE::MERGEABLE_LIST)
      {
	int err_code = NO_ERROR;
	QPROC_TPLDESCR_STATUS status;

	if (m_.is_hashbuild)
	  {
	    if (hjoin_px_build_worker_insert (thread_p, tl.build_worker, tl.xasl, tl.vd) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    return true;
	  }

	OUTPTR_LIST *input = (OUTPTR_LIST *)src;

	if (m_.gby_skip)
	  {
	    /* aggregated by key record now: the row's output is neither evaluated nor written */
	    if (qexec_gby_skip_worker_row (thread_p, tl.xasl, tl.vd->xasl_state) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    return true;
	  }

	if (m_.instnum_mode == parallel_scan::instnum_mode::ATOMIC_DRAW)
	  {
	    if (tl.instnum_quota_done)
	      {
		/* stop paying for the shared counter until the loop reaches its next page boundary. */
		return true;
	      }
	    INT64 drawn = m_.instnum_draw.next ();
	    if (m_.instnum_draw.exceeded (drawn))
	      {
		/* quota exhausted: skip the row and signal; workers stop at the next page boundary.
		 * CAS from NO_INTERRUPT only, so an error code is never overwritten. Not an error. */
		parallel_query::interrupt::interrupt_code expected =
			parallel_query::interrupt::interrupt_code::NO_INTERRUPT;
		m_interrupt_p->m_code.compare_exchange_strong (expected,
		    parallel_query::interrupt::interrupt_code::INST_NUM_SATISFIED);
		tl.instnum_quota_done = true;
		return true;
	      }
	    if (tl.xasl->instnum_val != nullptr)
	      {
		/* worker-private clone; the projection below reads this DB_VALUE for output ROWNUM. */
		db_make_bigint (tl.xasl->instnum_val, drawn);
	      }
	  }

	prefetch (tl.writer_result_p, PREFETCH_WRITE, PREFETCH_CACHE_L1);

	/* Each worker sizes against its own destination list, which opened with its columns' compiled domains. */
	status = qdata_generate_tuple_desc_for_valptr_list (thread_p, input, tl.vd, tl.writer_result_p);
	if (unlikely (status == QPROC_TPLDESCR_FAILURE))
	  {
	    m_err_messages_p->move_top_error_message_to_this();
	    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    return false;
	  }
	if (likely (status == QPROC_TPLDESCR_SUCCESS))
	  {
	    bool output_tuple = true;
	    if (tl.agg_hash_state == HS_ACCEPT_ALL)
	      {
		if (qexec_hash_gby_agg_tuple_public (thread_p, tl.xasl, tl.vd->xasl_state, &tl.tpl_buf,
						     & (tl.writer_result_p->tpl_descr), tl.writer_result_p, &output_tuple) != NO_ERROR)
		  {
		    m_err_messages_p->move_top_error_message_to_this();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return false;
		  }
		tl.agg_hash_state = tl.xasl->proc.buildlist.agg_hash_context->state;
	      }
	    if (output_tuple)
	      {
		if (tl.is_topn)
		  {
		    TOPN_STATUS topn_status = qexec_add_tuple_to_topn (thread_p, tl.xasl->topn_items,
					      &tl.writer_result_p->tpl_descr);
		    if (topn_status == TOPN_SUCCESS)
		      {
			return true;
		      }
		    if (topn_status == TOPN_FAILURE)
		      {
			m_err_messages_p->move_top_error_message_to_this();
			m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			/* heap left a tuple with NULL values; abandon top-N so write_finalize does not flush it. topn_items is reclaimed by qexec_clear_xasl. */
			tl.is_topn = false;
			return false;
		      }
		    /* OVERFLOW: write current row before flush; flush frees topn tuples and invalidates tpl_descr.f_valp. */
		    if (unlikely (qfile_generate_tuple_into_list (thread_p, tl.writer_result_p, T_NORMAL) != NO_ERROR))
		      {
			m_err_messages_p->move_top_error_message_to_this();
			m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			return false;
		      }
		    if (qexec_topn_tuples_to_list_id (thread_p, tl.xasl, tl.vd->xasl_state, false,
						      tl.writer_result_p) != NO_ERROR)
		      {
			m_err_messages_p->move_top_error_message_to_this();
			m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
			/* the failed flush already freed topn_items; clear flag so write_finalize does not re-enter on NULL. */
			tl.is_topn = false;
			return false;
		      }
		    tl.is_topn = false;
		    assert (tl.xasl->topn_items == nullptr);
		    return true;
		  }
		if (unlikely (qfile_generate_tuple_into_list (thread_p, tl.writer_result_p, T_NORMAL) != NO_ERROR))
		  {
		    m_err_messages_p->move_top_error_message_to_this();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return false;
		  }
	      }
	  }
	else if (unlikely (status == QPROC_TPLDESCR_RETRY_SET_TYPE || status == QPROC_TPLDESCR_RETRY_BIG_REC))
	  {
	    /* RETRY path: tpldescr incomplete; drain residual heap to list before plain insertion. */
	    if (tl.is_topn)
	      {
		if (qexec_topn_tuples_to_list_id (thread_p, tl.xasl, tl.vd->xasl_state, false,
						  tl.writer_result_p) != NO_ERROR)
		  {
		    m_err_messages_p->move_top_error_message_to_this();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    /* the failed flush already freed topn_items; clear flag so write_finalize does not re-enter on NULL. */
		    tl.is_topn = false;
		    return false;
		  }
		tl.is_topn = false;
		assert (tl.xasl->topn_items == nullptr);
	      }
	    err_code = qdata_copy_valptr_list_to_tuple (thread_p, input, tl.vd, &tl.writer_result_p->type_list, &tl.tpl_buf);
	    if (err_code != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    err_code = qfile_add_tuple_to_list (thread_p, tl.writer_result_p, tl.tpl_buf.tpl);
	    if (err_code != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	  }
	return true;
      }
    else if constexpr (result_type == RESULT_TYPE::XASL_SNAPSHOT)
      {
	int err_code;
	VPID old_last_vpid;
	QFILE_LIST_ID *list_id_p;
	parallel_scan::list_id_header *tl_list_id_header = tl.list_id_header_p;
	QFILE_TUPLE_RECORD &tl_tpl_buf = tl.tpl_buf;
	VAL_LIST *input = src;

	if (unlikely (tl_list_id_header->m_list_id_p == nullptr))
	  {
	    QFILE_TUPLE_VALUE_TYPE_LIST type_list;
	    err_code = qdata_get_val_list_type_list (thread_p, input, &type_list);
	    if (err_code != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    tl_list_id_header->m_list_id_p = qfile_open_list (thread_p, &type_list, NULL, m_query_id,
					     QFILE_FLAG_ALL, NULL);
	    if (tl_list_id_header->m_list_id_p == nullptr)
	      {
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    err_code = cubmem::catch_alloc_error ([&] () -> int
	    {
	      tl_list_id_header->m_type_list.resize (type_list.type_cnt);
	      for (int i = 0; i < type_list.type_cnt; i++)
		{
		  tl_list_id_header->m_type_list[i] =
		  cubmem::new_nothrow<std::atomic<TP_DOMAIN *>> (ARG_FILE_LINE, (TP_DOMAIN *) type_list.domp[i]);
		  if (tl_list_id_header->m_type_list[i] == nullptr)
		    {
		      return ER_OUT_OF_VIRTUAL_MEMORY;
		    }
		}
	      return NO_ERROR;
	    });
	    if (type_list.domp != nullptr)
	      {
		free (type_list.domp);
	      }
	    if (err_code != NO_ERROR)
	      {
		/* no reader may see a list without its types */
		qfile_close_list (thread_p, tl_list_id_header->m_list_id_p);
		qfile_destroy_list (thread_p, tl_list_id_header->m_list_id_p);
		QFILE_FREE_AND_INIT_LIST_ID (tl_list_id_header->m_list_id_p);
		m_err_messages_p->move_top_error_message_to_this();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    tl_list_id_header->m_type_cnt = type_list.type_cnt;
	  }
	list_id_p = tl_list_id_header->m_list_id_p;
	err_code = qdata_copy_val_list_to_tuple (thread_p, input, &list_id_p->type_list, &tl_tpl_buf);
	prefetch (list_id_p, PREFETCH_WRITE, PREFETCH_CACHE_L1);
	if (unlikely (err_code != NO_ERROR))
	  {
	    m_err_messages_p->move_top_error_message_to_this();
	    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    return false;
	  }
	old_last_vpid = tl_list_id_header->m_list_id_p->last_vpid;
	err_code = qfile_add_tuple_to_list (thread_p, tl_list_id_header->m_list_id_p, tl_tpl_buf.tpl);
	if (unlikely (err_code != NO_ERROR))
	  {
	    m_err_messages_p->move_top_error_message_to_this();
	    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	    return false;
	  }
	if (unlikely (!VPID_EQ (&old_last_vpid, &tl_list_id_header->m_list_id_p->last_vpid)
		      && old_last_vpid.pageid != NULL_PAGEID))
	  {
	    VPID64_t vpid;
	    /* last vpid changed, send it to reader */
	    if (tl_list_id_header->m_first_vpid.load (std::memory_order_acquire).vpid.pageid == NULL_PAGEID)
	      {
		vpid.vpid = tl_list_id_header->m_list_id_p->first_vpid;
		tl_list_id_header->m_first_vpid.store (vpid, std::memory_order_release);
	      }
	    vpid.vpid = tl_list_id_header->m_list_id_p->last_vpid;
	    tl_list_id_header->m_last_vpid.store (vpid, std::memory_order_release);
	    tl_list_id_header->m_valid.store (true, std::memory_order_release);
	    m_result_cv.notify_all ();
	  }

	return true;
      }
    else
      {
	assert (false);
	return false;
      }
  }

  result_handler<RESULT_TYPE::BUILDVALUE_OPT>::result_handler (QUERY_ID query_id, interrupt *interrupt_p,
      err_messages_with_lock *err_messages_p, int parallelism, AGGREGATE_TYPE *orig_agg_list)
  {
    m_parallelism = parallelism;
    m_result_completed = 0;
    m_query_id = query_id;
    m_interrupt_p = interrupt_p;
    m_err_messages_p = err_messages_p;
    m_orig_agg_list = orig_agg_list;
  }

  void result_handler<RESULT_TYPE::BUILDVALUE_OPT>::read_initialize (THREAD_ENTRY *thread_p)
  {
    for (AGGREGATE_TYPE *orig_agg_p = m_orig_agg_list; orig_agg_p != NULL; orig_agg_p = orig_agg_p->next)
      {
	/* the leader's COUNT has its BIGINT accumulator domain from its setup before the scan */
	if (orig_agg_p->list_id != nullptr)
	  {
	    qfile_close_list (thread_p, orig_agg_p->list_id);
	  }
      }
  }

  /* Move an accumulator value's buffer between the coordinator's private heap and heap 0
   * (malloc), or release it on heap 0. Worker merges force the private heap to 0, so the original
   * accumulator must sit on heap 0 while workers are alive and back on the coordinator heap once
   * they are gone; otherwise the buffer is released by the wrong allocator. A partitioned scan
   * runs one pass per partition, so this happens on every pass.
   * Runs on the coordinator thread with its own private heap active, while no worker can reach
   * the value. */
  static int rehome_agg_value (THREAD_ENTRY *thread_p, DB_VALUE *value, agg_rehome_dir dir)
  {
    if (value == NULL || DB_IS_NULL (value))
      {
	return NO_ERROR;
      }

    if (dir == agg_rehome_dir::DISCARD)
      {
	HL_HEAPID coord_heap = db_change_private_heap (thread_p, 0);
	pr_clear_value (value);
	db_change_private_heap (thread_p, coord_heap);
	return NO_ERROR;
      }

    DB_VALUE tmp;
    db_make_null (&tmp);

    /* clone on the destination heap */
    bool to_heap0 = (dir == agg_rehome_dir::BORROW);
    HL_HEAPID coord_heap = db_change_private_heap (thread_p, 0);
    if (!to_heap0)
      {
	db_change_private_heap (thread_p, coord_heap);
      }

    int error = pr_clone_value (value, &tmp);
    if (error == NO_ERROR && DB_IS_NULL (&tmp))
      {
	/* pr_clone_value () swallows the setval error: value is not NULL here, so a NULL clone means
	 * the allocation on the destination heap failed and tmp was left domain-initialized. */
	error = er_errid ();
	if (error == NO_ERROR)
	  {
	    assert (false);
	    error = ER_FAILED;
	  }
      }

    /* Release the old buffer on the source heap even when the clone failed: the query is failing
     * and the value is not needed, but leaving it where the caller no longer expects it would be
     * released by the wrong allocator during teardown. A NULL clone owns nothing on any heap. */
    db_change_private_heap (thread_p, to_heap0 ? coord_heap : 0);
    pr_clear_value (value);
    *value = tmp;
    db_change_private_heap (thread_p, coord_heap);

    return error;
  }

  template <FUNC_CODE F>
  SCAN_CODE result_handler<RESULT_TYPE::BUILDVALUE_OPT>::rehome_node (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *orig_agg_p,
      agg_rehome_dir dir)
  {
    /* COUNT_STAR/DISTINCT already finalized upstream; COUNT needs curr_cnt→BIGINT, others need value clone. */
    if constexpr (F == PT_COUNT_STAR)
      {
	return S_SUCCESS;
      }
    else
      {
	if constexpr (F != PT_MIN && F != PT_MAX)
	  {
	    if (orig_agg_p->option == Q_DISTINCT)
	      {
		return S_SUCCESS;
	      }
	  }
	if constexpr (F == PT_MEDIAN || F == PT_PERCENTILE_CONT || F == PT_PERCENTILE_DISC)
	  {
	    /* List-based aggregates: the result is produced later by
	     * qdata_finalize_aggregate_list from the connected list_id. The accumulator
	     * value holds no result yet and value2 holds only metadata (the GROUP_CONCAT
	     * separator), so they must not be re-homed here -- cloning value2 would leak
	     * the separator buffer (mr_setval_char) on the transaction heap. */
	    return S_SUCCESS;
	  }
	else if constexpr (F == PT_GROUP_CONCAT)
	  {
	    if (orig_agg_p->sort_list != NULL && orig_agg_p->option != Q_DISTINCT)
	      {
		/* List-based ORDER BY GROUP_CONCAT: result produced later by
		 * qdata_finalize_aggregate_list from the connected list_id. */
		return S_SUCCESS;
	      }
	    /* Non-order GROUP_CONCAT: re-home value only. value2 holds the separator
	     * (metadata set on the main thread at init) and must NOT be re-homed --
	     * cloning it leaks the separator buffer (mr_setval_char) on the txn heap. */
	    /* the clone is sized to the string, and the freed buffer's address may come back */
	    orig_agg_p->info.group_concat.capacity = 0;
	    if (rehome_agg_value (thread_p, orig_agg_p->accumulator.value, dir) != NO_ERROR)
	      {
		return S_ERROR;
	      }
	    return S_SUCCESS;
	  }
	else if constexpr (F == PT_COUNT)
	  {
	    db_make_bigint (orig_agg_p->accumulator.value, (INT64) orig_agg_p->accumulator.curr_cnt);
	    return S_SUCCESS;
	  }
	else if constexpr (F == PT_CUME_DIST || F == PT_PERCENT_RANK)
	  {
	    /* CUME_DIST / PERCENT_RANK: the final ratio is computed by
	     * qdata_finalize_aggregate_list from the merged nlargers / curr_cnt counters.
	     * accumulator.value holds no result yet, so do not re-home it here. */
	    return S_SUCCESS;
	  }
	else
	  {
	    if (rehome_agg_value (thread_p, orig_agg_p->accumulator.value, dir) != NO_ERROR)
	      {
		return S_ERROR;
	      }
	    /* value2 carries a real accumulated result only for STDDEV/VARIANCE (sum of
	     * squares), so re-home it only for that family. */
	    if constexpr (F == PT_STDDEV || F == PT_STDDEV_POP || F == PT_STDDEV_SAMP
			  || F == PT_VARIANCE || F == PT_VAR_POP || F == PT_VAR_SAMP)
	      {
		if (rehome_agg_value (thread_p, orig_agg_p->accumulator.value2, dir) != NO_ERROR)
		  {
		    return S_ERROR;
		  }
	      }
	    return S_SUCCESS;
	  }
      }
  }

  SCAN_CODE result_handler<RESULT_TYPE::BUILDVALUE_OPT>::rehome_dispatch (THREAD_ENTRY *thread_p,
      AGGREGATE_TYPE *orig_agg_p, agg_rehome_dir dir)
  {
    SCAN_CODE rc;
    switch (orig_agg_p->function)
      {
      case PT_COUNT_STAR:
	rc = rehome_node<PT_COUNT_STAR> (thread_p, orig_agg_p, dir);
	break;
      case PT_COUNT:
	rc = rehome_node<PT_COUNT> (thread_p, orig_agg_p, dir);
	break;
      case PT_MIN:
	rc = rehome_node<PT_MIN> (thread_p, orig_agg_p, dir);
	break;
      case PT_MAX:
	rc = rehome_node<PT_MAX> (thread_p, orig_agg_p, dir);
	break;
      case PT_SUM:
	rc = rehome_node<PT_SUM> (thread_p, orig_agg_p, dir);
	break;
      case PT_AVG:
	rc = rehome_node<PT_AVG> (thread_p, orig_agg_p, dir);
	break;
      case PT_STDDEV:
	rc = rehome_node<PT_STDDEV> (thread_p, orig_agg_p, dir);
	break;
      case PT_STDDEV_POP:
	rc = rehome_node<PT_STDDEV_POP> (thread_p, orig_agg_p, dir);
	break;
      case PT_STDDEV_SAMP:
	rc = rehome_node<PT_STDDEV_SAMP> (thread_p, orig_agg_p, dir);
	break;
      case PT_VARIANCE:
	rc = rehome_node<PT_VARIANCE> (thread_p, orig_agg_p, dir);
	break;
      case PT_VAR_POP:
	rc = rehome_node<PT_VAR_POP> (thread_p, orig_agg_p, dir);
	break;
      case PT_VAR_SAMP:
	rc = rehome_node<PT_VAR_SAMP> (thread_p, orig_agg_p, dir);
	break;
      case PT_AGG_BIT_AND:
	rc = rehome_node<PT_AGG_BIT_AND> (thread_p, orig_agg_p, dir);
	break;
      case PT_AGG_BIT_OR:
	rc = rehome_node<PT_AGG_BIT_OR> (thread_p, orig_agg_p, dir);
	break;
      case PT_AGG_BIT_XOR:
	rc = rehome_node<PT_AGG_BIT_XOR> (thread_p, orig_agg_p, dir);
	break;
      case PT_GROUP_CONCAT:
	rc = rehome_node<PT_GROUP_CONCAT> (thread_p, orig_agg_p, dir);
	break;
      case PT_MEDIAN:
	rc = rehome_node<PT_MEDIAN> (thread_p, orig_agg_p, dir);
	break;
      case PT_PERCENTILE_CONT:
	rc = rehome_node<PT_PERCENTILE_CONT> (thread_p, orig_agg_p, dir);
	break;
      case PT_PERCENTILE_DISC:
	rc = rehome_node<PT_PERCENTILE_DISC> (thread_p, orig_agg_p, dir);
	break;
      case PT_JSON_ARRAYAGG:
	rc = rehome_node<PT_JSON_ARRAYAGG> (thread_p, orig_agg_p, dir);
	break;
      case PT_JSON_OBJECTAGG:
	rc = rehome_node<PT_JSON_OBJECTAGG> (thread_p, orig_agg_p, dir);
	break;
      case PT_CUME_DIST:
	rc = rehome_node<PT_CUME_DIST> (thread_p, orig_agg_p, dir);
	break;
      case PT_PERCENT_RANK:
	rc = rehome_node<PT_PERCENT_RANK> (thread_p, orig_agg_p, dir);
	break;
      default:
	assert (false);
	rc = S_ERROR;
	break;
      }
    return rc;
  }

  /* Re-home every accumulator in the original aggregate list. All three directions walk the same
   * per-function dispatch, so what is borrowed before the workers start is exactly what is
   * restored -- or discarded -- afterwards, and a value the merge never owned is never touched.
   * See rehome_agg_value() for the heap-ownership contract.
   * A failed move (allocation on the destination heap) leaves the earlier nodes on the destination
   * heap and the failing node NULL, so they are moved back before returning: the caller only sees
   * a list that is wholly on the heap it started from and can unwind without a heap switch. */
  SCAN_CODE result_handler<RESULT_TYPE::BUILDVALUE_OPT>::rehome_agg_list (THREAD_ENTRY *thread_p, agg_rehome_dir dir)
  {
    for (AGGREGATE_TYPE *orig_agg_p = m_orig_agg_list; orig_agg_p != NULL; orig_agg_p = orig_agg_p->next)
      {
	if (rehome_dispatch (thread_p, orig_agg_p, dir) == S_ERROR)
	  {
	    /* DISCARD never fails, so the direction to undo is always a move. Undo up to and
	     * including the failing node: its value is NULL and skipped, but for STDDEV/VARIANCE the
	     * value may have moved before value2 failed. Best effort -- a node that fails to move back
	     * is left NULL, which owns nothing on either heap. */
	    assert (dir != agg_rehome_dir::DISCARD);
	    agg_rehome_dir undo = (dir == agg_rehome_dir::BORROW) ? agg_rehome_dir::RESTORE : agg_rehome_dir::BORROW;
	    for (AGGREGATE_TYPE *undo_p = m_orig_agg_list; undo_p != NULL; undo_p = undo_p->next)
	      {
		(void) rehome_dispatch (thread_p, undo_p, undo);
		if (undo_p == orig_agg_p)
		  {
		    break;
		  }
	      }
	    return S_ERROR;
	  }
      }
    return S_END;
  }

  SCAN_CODE result_handler<RESULT_TYPE::BUILDVALUE_OPT>::read (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *dest)
  {
    std::unique_lock<std::mutex> lock (m_result_mutex);
    while (m_result_completed < m_parallelism)
      {
	m_result_cv.wait_for (lock, std::chrono::microseconds (50));
      }

    if (m_interrupt_p->get_code() != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
      {
	/* Release what the merge allocated on heap 0, and nothing else. A blanket clear would also
	 * release accumulator.value2 of GROUP_CONCAT, which is not a merge result but the separator
	 * unpacked from the XASL: it is owned by another heap, and for a cached XASL clone it has to
	 * survive until decache (qexec_clear_agg_list skips it while clear_value2_at_clone_decache
	 * is set). */
	(void) rehome_agg_list (thread_p, agg_rehome_dir::DISCARD);
	return S_ERROR;
      }

    if (rehome_agg_list (thread_p, agg_rehome_dir::RESTORE) == S_ERROR)
      {
	return S_ERROR;
      }

    /* read_initialize () and the worker merge leave the lists closed, but a partitioned scan may scan its next
     * partition serially on this thread and append to them. */
    for (AGGREGATE_TYPE *orig_agg_p = m_orig_agg_list; orig_agg_p != NULL; orig_agg_p = orig_agg_p->next)
      {
	if (orig_agg_p->list_id != nullptr && orig_agg_p->list_id->tuple_cnt > 0
	    && qfile_reopen_list_as_append_mode (thread_p, orig_agg_p->list_id) != NO_ERROR)
	  {
	    return S_ERROR;
	  }
      }

    return S_END;
  }

  void result_handler<RESULT_TYPE::BUILDVALUE_OPT>::read_finalize (THREAD_ENTRY *thread_p)
  {
  }

  template <FUNC_CODE F>
  bool result_handler<RESULT_TYPE::BUILDVALUE_OPT>::initialize_node (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *agg_node)
  {
    /* execution-only field, not part of the stream, so initialize it here */
    agg_node->accumulator.sum_acc.is_active = false;

    if constexpr (F == PT_COUNT_STAR)
      {
	agg_node->accumulator.curr_cnt = 0;
	return true;
      }
    else
      {
	if constexpr (F != PT_MIN && F != PT_MAX)
	  {
	    if (agg_node->option == Q_DISTINCT)
	      {
		int ls_flag = QFILE_FLAG_DISTINCT | QFILE_FLAG_NO_MEMBUF;
		QFILE_TUPLE_VALUE_TYPE_LIST type_list;
		type_list.type_cnt = 1;
		type_list.domp = (TP_DOMAIN **) db_private_alloc (thread_p, sizeof (TP_DOMAIN *));
		if (type_list.domp == NULL)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return false;
		  }
		type_list.domp[0] = qdata_aggregate_list_domain (tl_vd, agg_node);
		agg_node->list_id = qfile_open_list (thread_p, &type_list, NULL, m_query_id, ls_flag, agg_node->list_id);
		db_private_free_and_init (thread_p, type_list.domp);
		if (agg_node->list_id == nullptr)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return false;
		  }
		return true;
	      }
	  }
	if constexpr (F == PT_MEDIAN || F == PT_PERCENTILE_CONT || F == PT_PERCENTILE_DISC)
	  {
	    /* GROUP_CONCAT(ORDER BY), MEDIAN, PERCENTILE_CONT/DISC: open list_id for value accumulation */
	    int ls_flag = QFILE_FLAG_ALL | QFILE_FLAG_NO_MEMBUF;
	    QFILE_TUPLE_VALUE_TYPE_LIST type_list;
	    type_list.type_cnt = 1;
	    type_list.domp = (TP_DOMAIN **) db_private_alloc (thread_p, sizeof (TP_DOMAIN *));
	    if (type_list.domp == NULL)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    /* the list domain the setup chose */
	    type_list.domp[0] = qdata_aggregate_list_domain (tl_vd, agg_node);
	    agg_node->list_id = qfile_open_list (thread_p, &type_list, NULL, m_query_id, ls_flag, agg_node->list_id);
	    db_private_free_and_init (thread_p, type_list.domp);
	    if (agg_node->list_id == nullptr)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    return true;
	  }
	else if constexpr (F == PT_GROUP_CONCAT)
	  {
	    if (agg_node->sort_list != NULL)
	      {
		/* GROUP_CONCAT(ORDER BY): open list_id for value accumulation */
		int ls_flag = QFILE_FLAG_ALL | QFILE_FLAG_NO_MEMBUF;
		QFILE_TUPLE_VALUE_TYPE_LIST type_list;
		type_list.type_cnt = 1;
		type_list.domp = (TP_DOMAIN **) db_private_alloc (thread_p, sizeof (TP_DOMAIN *));
		if (type_list.domp == NULL)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return false;
		  }
		type_list.domp[0] = agg_node->operands->value.domain;
		agg_node->list_id = qfile_open_list (thread_p, &type_list, NULL, m_query_id, ls_flag, agg_node->list_id);
		db_private_free_and_init (thread_p, type_list.domp);
		if (agg_node->list_id == nullptr)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return false;
		  }
		return true;
	      }
	    agg_node->accumulator.curr_cnt = 0;
	    return true;
	  }
	else if constexpr (F == PT_CUME_DIST || F == PT_PERCENT_RANK)
	  {
	    /* CUME_DIST / PERCENT_RANK: partial counters merged by sum. No list_id.
	     * qdata_calculate_aggregate_cume_dist_percent_rank() asserts list_len==0 &&
	     * const_array==NULL on the first row (curr_cnt==0), so reset dist_percent here. */
	    agg_node->accumulator.curr_cnt = 0;
	    agg_node->info.dist_percent.nlargers = 0;
	    agg_node->info.dist_percent.list_len = 0;
	    agg_node->info.dist_percent.const_array = NULL;
	    return true;
	  }
	else
	  {
	    /* Non-DISTINCT: curr_cnt init; value/value2 set on first write() row via curr_cnt < 1. */
	    agg_node->accumulator.curr_cnt = 0;
	    return true;
	  }
      }
  }

  void result_handler<RESULT_TYPE::BUILDVALUE_OPT>::write_initialize (THREAD_ENTRY *thread_p, OUTPTR_LIST *outptr_list,
      write_dest_type *agg_p, VAL_DESCR *vd, xasl_node *xasl_p)
  {
    tl_outptr_list_p = outptr_list;
    tl_agg_p = agg_p;
    tl_vd = vd;
    tl_xasl_p = xasl_p;
    tl_tpl_buf.tpl = (char *)db_private_alloc (thread_p, DB_PAGESIZE);
    /* on allocation failure size 0 makes the first user grow the buffer through
     * db_private_realloc (), whose failure path already returns false */
    tl_tpl_buf.size = (tl_tpl_buf.tpl != nullptr) ? DB_PAGESIZE : 0;
    /* the clone's accumulator domains are its unpack's, which no execution changes (CBRD-27484) */
    qdata_link_shared_accumulators (tl_xasl_p->proc.buildvalue.agg_list, vd);
    for (AGGREGATE_TYPE *agg_node = tl_xasl_p->proc.buildvalue.agg_list; agg_node != NULL; agg_node = agg_node->next)
      {
	bool ok;
	switch (agg_node->function)
	  {
	  case PT_COUNT_STAR:
	    ok = initialize_node<PT_COUNT_STAR> (thread_p, agg_node);
	    break;
	  case PT_COUNT:
	    ok = initialize_node<PT_COUNT> (thread_p, agg_node);
	    break;
	  case PT_MIN:
	    ok = initialize_node<PT_MIN> (thread_p, agg_node);
	    break;
	  case PT_MAX:
	    ok = initialize_node<PT_MAX> (thread_p, agg_node);
	    break;
	  case PT_SUM:
	    ok = initialize_node<PT_SUM> (thread_p, agg_node);
	    break;
	  case PT_AVG:
	    ok = initialize_node<PT_AVG> (thread_p, agg_node);
	    break;
	  case PT_STDDEV:
	    ok = initialize_node<PT_STDDEV> (thread_p, agg_node);
	    break;
	  case PT_STDDEV_POP:
	    ok = initialize_node<PT_STDDEV_POP> (thread_p, agg_node);
	    break;
	  case PT_STDDEV_SAMP:
	    ok = initialize_node<PT_STDDEV_SAMP> (thread_p, agg_node);
	    break;
	  case PT_VARIANCE:
	    ok = initialize_node<PT_VARIANCE> (thread_p, agg_node);
	    break;
	  case PT_VAR_POP:
	    ok = initialize_node<PT_VAR_POP> (thread_p, agg_node);
	    break;
	  case PT_VAR_SAMP:
	    ok = initialize_node<PT_VAR_SAMP> (thread_p, agg_node);
	    break;
	  case PT_AGG_BIT_AND:
	    ok = initialize_node<PT_AGG_BIT_AND> (thread_p, agg_node);
	    break;
	  case PT_AGG_BIT_OR:
	    ok = initialize_node<PT_AGG_BIT_OR> (thread_p, agg_node);
	    break;
	  case PT_AGG_BIT_XOR:
	    ok = initialize_node<PT_AGG_BIT_XOR> (thread_p, agg_node);
	    break;
	  case PT_GROUP_CONCAT:
	    ok = initialize_node<PT_GROUP_CONCAT> (thread_p, agg_node);
	    break;
	  case PT_MEDIAN:
	    ok = initialize_node<PT_MEDIAN> (thread_p, agg_node);
	    break;
	  case PT_PERCENTILE_CONT:
	    ok = initialize_node<PT_PERCENTILE_CONT> (thread_p, agg_node);
	    break;
	  case PT_PERCENTILE_DISC:
	    ok = initialize_node<PT_PERCENTILE_DISC> (thread_p, agg_node);
	    break;
	  case PT_JSON_ARRAYAGG:
	    ok = initialize_node<PT_JSON_ARRAYAGG> (thread_p, agg_node);
	    break;
	  case PT_JSON_OBJECTAGG:
	    ok = initialize_node<PT_JSON_OBJECTAGG> (thread_p, agg_node);
	    break;
	  case PT_CUME_DIST:
	    ok = initialize_node<PT_CUME_DIST> (thread_p, agg_node);
	    break;
	  case PT_PERCENT_RANK:
	    ok = initialize_node<PT_PERCENT_RANK> (thread_p, agg_node);
	    break;
	  default:
	    assert (false);
	    ok = false;
	    break;
	  }
	if (!ok)
	  {
	    return;
	  }
      }

  }

  template <FUNC_CODE F>
  bool result_handler<RESULT_TYPE::BUILDVALUE_OPT>::accumulate_node (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *agg_node,
      DB_VALUE *db_value_p)
  {
    AGGREGATE_ACCUMULATOR *acc = &agg_node->accumulator;
    AGGREGATE_ACCUMULATOR_DOMAIN *acc_dom = &agg_node->accumulator_domain;

    /* every function that sees a value has its accumulator domain from the unpack; a function without one sees only
     * NULLs. MEDIAN, PERCENTILE_CONT/DISC and a GROUP_CONCAT with ORDER BY add their values to a list instead */
    if constexpr (F != PT_MEDIAN && F != PT_PERCENTILE_CONT && F != PT_PERCENTILE_DISC)
      {
	if ((F != PT_GROUP_CONCAT || agg_node->sort_list == NULL)
	    && (acc_dom->value_dom == NULL || acc_dom->value_dom == &tp_Null_domain))
	  {
	    (void) domain_unresolved_error (-1,
					    agg_node->domain != NULL ? TP_DOMAIN_TYPE (agg_node->domain) : DB_TYPE_NULL);
	    return false;
	  }
      }

    if constexpr (F == PT_COUNT)
      {
	acc->curr_cnt++;
      }
    else if constexpr (F == PT_MIN)
      {
	int coll_id = acc_dom->value_dom->collation_id;
	if (acc->curr_cnt < 1
	    || acc_dom->value_dom->type->cmpval (acc->value, db_value_p, 1, 1, NULL, coll_id) > 0)
	  {
	    pr_clear_value (acc->value);
	    if (qdata_copy_to_accumulator (acc_dom, db_value_p, acc->value, false) != NO_ERROR)
	      {
		return false;
	      }
	  }
	acc->curr_cnt++;
      }
    else if constexpr (F == PT_MAX)
      {
	int coll_id = acc_dom->value_dom->collation_id;
	if (acc->curr_cnt < 1
	    || acc_dom->value_dom->type->cmpval (acc->value, db_value_p, 1, 1, NULL, coll_id) < 0)
	  {
	    pr_clear_value (acc->value);
	    if (qdata_copy_to_accumulator (acc_dom, db_value_p, acc->value, false) != NO_ERROR)
	      {
		return false;
	      }
	  }
	acc->curr_cnt++;
      }
    else if constexpr (F == PT_SUM || F == PT_AVG)
      {
	/* Supported types use the word accumulator, as on the serial path.
	 * Each worker owns its accumulator; finalize_node () merges it through
	 * qdata_aggregate_accumulator_to_accumulator (). acc->value retains the
	 * first value so its domain information is preserved.
	 */
	if (acc_dom->accumulator_takes)
	  {
	    if (acc->curr_cnt < 1)
	      {
		pr_clear_value (acc->value);
		if (pr_clone_value (db_value_p, acc->value) != NO_ERROR)
		  {
		    return false;
		  }
	      }

	    /* No seed source: this worker-local accumulator never leaves memory, so
	     * acc->value cannot contain a partial sum not already in the word state.
	     */
	    if (qdata_sum_acc_accumulate (&acc->sum_acc, acc->curr_cnt < 1, NULL, db_value_p) != NO_ERROR)
	      {
		return false;
	      }

	    acc->curr_cnt++;
	    return true;
	  }

	/* guard: an unsupported type must not arrive while the accumulator is active */
	if (acc->sum_acc.is_active)
	  {
	    assert (false);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	    return false;
	  }

	if (acc->curr_cnt < 1)
	  {
	    pr_clear_value (acc->value);
	    if (qdata_copy_to_accumulator (acc_dom, db_value_p, acc->value, false) != NO_ERROR)
	      {
		return false;
	      }
	  }
	else
	  {
	    /* after the operand coercion the unpack planned for a value; the caller passes no NULL */
	    const DOMAIN_OPERAND_COERCION *operand_coercion = &acc_dom->operand_coercion;
	    if (qdata_coerce_arith_operands (T_ADD, operand_coercion->conv, operand_coercion->operand_domain,
					     &operand_coercion->arith, acc->value, db_value_p, acc->value,
					     acc_dom->value_dom, operand_coercion->result) != NO_ERROR)
	      {
		return false;
	      }
	  }
	acc->curr_cnt++;
      }
    else if constexpr (F == PT_STDDEV || F == PT_STDDEV_POP || F == PT_STDDEV_SAMP
		       || F == PT_VARIANCE || F == PT_VAR_POP || F == PT_VAR_SAMP)
      {
	DB_VALUE coerced, squared;
	db_make_null (&coerced);
	db_make_null (&squared);

	/* into DOUBLE with the converter the node planned for its argument's type, none for a DOUBLE */
	const TP_VALUE_CONVERTER into_double = acc_dom->operand_coercion.conv[1];
	if (into_double == NULL)
	  {
	    if (pr_clone_value (db_value_p, &coerced) != NO_ERROR)
	      {
		return false;
	      }
	  }
	else if (tp_value_convert (into_double, acc_dom->value_dom, db_value_p, &coerced) != DOMAIN_COMPATIBLE)
	  {
	    pr_clear_value (&coerced);
	    return false;
	  }

	/* two DOUBLEs by construction (domain_arith_double) */
	if (qdata_arith_dbval (T_MUL, &domain_arith_double, &coerced, &coerced, &squared, acc_dom->value2_dom, NULL)
	    != NO_ERROR)
	  {
	    pr_clear_value (&coerced);
	    return false;
	  }

	if (acc->curr_cnt < 1)
	  {
	    pr_clear_value (acc->value);
	    pr_clear_value (acc->value2);
	    acc_dom->value_dom->type->setval (acc->value, &coerced, true);
	    acc_dom->value2_dom->type->setval (acc->value2, &squared, true);
	  }
	else
	  {
	    if (qdata_arith_dbval (T_ADD, &domain_arith_double, acc->value, &coerced, acc->value, acc_dom->value_dom, NULL)
		!= NO_ERROR)
	      {
		pr_clear_value (&coerced);
		pr_clear_value (&squared);
		return false;
	      }
	    if (qdata_arith_dbval (T_ADD, &domain_arith_double, acc->value2, &squared, acc->value2,
				   acc_dom->value2_dom, NULL) != NO_ERROR)
	      {
		pr_clear_value (&coerced);
		pr_clear_value (&squared);
		return false;
	      }
	  }

	pr_clear_value (&coerced);
	pr_clear_value (&squared);
	acc->curr_cnt++;
      }
    else if constexpr (F == PT_AGG_BIT_AND || F == PT_AGG_BIT_OR || F == PT_AGG_BIT_XOR)
      {
	DB_VALUE tmp_val;
	db_make_bigint (&tmp_val, (DB_BIGINT) 0);
	if (acc->curr_cnt < 1 || DB_IS_NULL (acc->value))
	  {
	    if (qdata_bit_or_dbval (&tmp_val, db_value_p, acc->value, acc_dom->value_dom) != NO_ERROR)
	      {
		return false;
	      }
	  }
	else
	  {
	    int bit_err = NO_ERROR;
	    if constexpr (F == PT_AGG_BIT_AND)
	      {
		bit_err = qdata_bit_and_dbval (acc->value, db_value_p, acc->value, acc_dom->value_dom);
	      }
	    else if constexpr (F == PT_AGG_BIT_OR)
	      {
		bit_err = qdata_bit_or_dbval (acc->value, db_value_p, acc->value, acc_dom->value_dom);
	      }
	    else
	      {
		bit_err = qdata_bit_xor_dbval (acc->value, db_value_p, acc->value, acc_dom->value_dom);
	      }
	    if (bit_err != NO_ERROR)
	      {
		return false;
	      }
	  }
	acc->curr_cnt++;
      }
    else if constexpr (F == PT_GROUP_CONCAT)
      {
	if (agg_node->sort_list != NULL)
	  {
	    /* GROUP_CONCAT(ORDER BY): push first operand value to list_id */
	    /* the list assembler encodes the value for the list's column layout */
	    if (qfile_add_values_tuple_to_list (thread_p, agg_node->list_id, &db_value_p, 1) != NO_ERROR)
	      {
		return false;
	      }
	  }
	else
	  {
	    /* sort_list == NULL case; ORDER BY case is handled above */
	    int gc_err;
	    if (acc->curr_cnt < 1)
	      {
		gc_err = qdata_group_concat_first_value (thread_p, tl_vd, agg_node, db_value_p);
	      }
	    else
	      {
		gc_err = qdata_group_concat_value (thread_p, tl_vd, agg_node, db_value_p);
	      }
	    if (gc_err != NO_ERROR)
	      {
		return false;
	      }
	    acc->curr_cnt++;
	  }
      }
    else if constexpr (F == PT_JSON_ARRAYAGG)
      {
	if (db_accumulate_json_arrayagg (db_value_p, acc->value) != NO_ERROR)
	  {
	    return false;
	  }
	acc->curr_cnt++;
      }
    else if constexpr (F == PT_JSON_OBJECTAGG)
      {
	REGU_VARIABLE_LIST second_operand = agg_node->operands->next;
	if (second_operand == nullptr)
	  {
	    return false;
	  }
	DB_VALUE *db_value2_p;
	/* a scalar subquery operand must be fetched to run for this row, as for the first operand in write () */
	if (second_operand->value.type == TYPE_CONSTANT && second_operand->value.xasl == NULL)
	  {
	    db_value2_p = second_operand->value.value.dbvalptr;
	  }
	else
	  {
	    if (fetch_peek_dbval (thread_p, &second_operand->value, tl_vd, NULL, NULL,
				  &tl_tpl_buf, &db_value2_p) != NO_ERROR)
	      {
		return false;
	      }
	  }
	if (DB_IS_NULL (db_value2_p))
	  {
	    JSON_DOC *json_null_doc = db_json_allocate_doc ();
	    if (json_null_doc == nullptr)
	      {
		/* db_json_allocate_doc goes through the noexcept allocator and returns NULL
		 * on OOM without setting an error; db_make_json would otherwise wrap the
		 * NULL document into a non-NULL DB_VALUE and crash the accumulate call. */
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    DB_VALUE json_null;
	    db_make_json (&json_null, json_null_doc, true);
	    if (db_accumulate_json_objectagg (db_value_p, &json_null, acc->value) != NO_ERROR)
	      {
		pr_clear_value (&json_null);
		return false;
	      }
	    pr_clear_value (&json_null);
	  }
	else
	  {
	    if (db_accumulate_json_objectagg (db_value_p, db_value2_p, acc->value) != NO_ERROR)
	      {
		return false;
	      }
	  }
	acc->curr_cnt++;
      }
    else if constexpr (F == PT_MEDIAN || F == PT_PERCENTILE_CONT || F == PT_PERCENTILE_DISC)
      {
	/* MEDIAN, PERCENTILE_CONT/DISC: push first operand value to list_id */
	DB_VALUE median_cast_val;
	DB_VALUE *write_val_p = db_value_p;
	db_make_null (&median_cast_val);
	/* PERCENTILE_CONT/DISC carry a percentile ratio (0..1) in percentile_reguvar.
	 * Evaluate and validate it, then store it on this (clone) agg so write_finalize
	 * can propagate it to the main agg for qdata_aggregate_interpolation.
	 * MEDIAN uses a fixed 0.5 and has no ratio. */
	if constexpr (F == PT_PERCENTILE_CONT || F == PT_PERCENTILE_DISC)
	  {
	    DB_VALUE *pct_val_p;
	    if (fetch_peek_dbval (thread_p, agg_node->info.percentile.percentile_reguvar, tl_vd, NULL, NULL,
				  NULL, &pct_val_p) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    /* XASL generation casts the ratio to DOUBLE: a NULL is the value without its type */
	    assert (DB_IS_NULL (pct_val_p) || DB_VALUE_TYPE (pct_val_p) == DB_TYPE_DOUBLE);
	    if (DB_IS_NULL (pct_val_p))
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_DATATYPE, 0);
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    double cur_percentile = db_get_double (pct_val_p);
	    if (cur_percentile < 0 || cur_percentile > 1)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PERCENTILE_FUNC_INVALID_PERCENTILE_RANGE, 1,
			cur_percentile);
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    agg_node->info.percentile.cur_group_percentile = cur_percentile;
	  }
	/* Interpolation funcs cast the value to their domain (e.g. INT -> DOUBLE).
	 * db_value_p is a peeked pointer into the shared attribute cache and may be
	 * referenced by other aggregates (e.g. MIN/MAX) on the same column, so we must
	 * cast a private copy instead of mutating the shared value in place. */
	if (pr_clone_value (db_value_p, &median_cast_val) != NO_ERROR)
	  {
	    return false;
	  }
	if (qdata_update_agg_interpolation_func_value_and_domain (tl_vd, agg_node, &median_cast_val) != NO_ERROR)
	  {
	    pr_clear_value (&median_cast_val);
	    return false;
	  }
	write_val_p = &median_cast_val;
	/* the list assembler encodes the value for the list's column layout */
	if (qfile_add_values_tuple_to_list (thread_p, agg_node->list_id, &write_val_p, 1) != NO_ERROR)
	  {
	    pr_clear_value (&median_cast_val);
	    return false;
	  }
	pr_clear_value (&median_cast_val);
      }
    else
      {
	assert (false);
	return false;
      }
    return true;
  }

  bool result_handler<RESULT_TYPE::BUILDVALUE_OPT>::write (THREAD_ENTRY *thread_p)
  {
    /* compiled operand-evaluation program (expr_compile.h), the same lazy per-execution
     * hook the serial qdata_evaluate_aggregate_list () uses.  Each worker owns its XASL clone
     * (tl_xasl_p is thread_local), so the program state on the list head is worker-private;
     * qexec_clear_xasl () on the clone frees it through qexec_clear_agg_list (). */
    AGGREGATE_TYPE *agg_list = tl_xasl_p->proc.buildvalue.agg_list;
    EXPR_PROG *operand_prog = NULL;
    if (agg_list != NULL)
      {
	if (agg_list->operand_prog_state == 0)
	  {
	    qdata_agg_operand_prog_compile (thread_p, agg_list, tl_vd);
	  }
	if (agg_list->operand_prog_state == 1)
	  {
	    operand_prog = (EXPR_PROG *) agg_list->operand_prog;
	    if (!expr_prog_share_current (operand_prog, agg_list->operand_prog_share_spec))
	      {
		/* the scan filter whose slots it reads was recompiled: recompile */
		expr_prog_free (operand_prog);
		free_and_init (agg_list->operand_prog_idx);
		agg_list->operand_prog = NULL;
		agg_list->operand_prog_state = 0;
		qdata_agg_operand_prog_compile (thread_p, agg_list, tl_vd);
		operand_prog = (agg_list->operand_prog_state == 1) ? (EXPR_PROG *) agg_list->operand_prog : NULL;
	      }
	  }
	/* tpl is NULL as on the serial path: compiled operands never contain TYPE_POSITION
	 * leaves here, and tl_tpl_buf.tpl is a write scratch buffer, not a source tuple */
	if (operand_prog != NULL && expr_prog_eval (operand_prog, thread_p, tl_vd, NULL, NULL) != NO_ERROR)
	  {
	    return false;
	  }
      }

    for (AGGREGATE_TYPE *agg_node = tl_xasl_p->proc.buildvalue.agg_list; agg_node != NULL; agg_node = agg_node->next)
      {
	AGGREGATE_ACCUMULATOR *acc = &agg_node->accumulator;

	if (acc->shared_from > 0)
	  {
	    /* The sum is accumulated by an earlier aggregate and copied here at finalize
	     * time (qdata_propagate_shared_accumulators ()). Skipping this also avoids
	     * fetching the operand below.
	     */
	    continue;
	  }

	if (agg_node->function == PT_COUNT_STAR)
	  {
	    acc->curr_cnt++;
	    continue;
	  }

	if (agg_node->function == PT_CUME_DIST || agg_node->function == PT_PERCENT_RANK)
	  {
	    /* CUME_DIST / PERCENT_RANK use a REGU_VAR_LIST operand (sort fields + hypothetical
	     * const values), not a single operand[0]. Reuse the serial per-row routine, which
	     * splits the const list on the first row and increments info.dist_percent.nlargers
	     * and accumulator.curr_cnt. These counters are summed across workers in
	     * write_finalize; qdata_finalize_aggregate_list computes the final ratio. */
	    if (qdata_calculate_aggregate_cume_dist_percent_rank (thread_p, agg_node, tl_vd) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		return false;
	      }
	    continue;
	  }

	DB_VALUE *db_value_p;
	int prog_root = (operand_prog != NULL && agg_node->operand_prog_base >= 0)
			? agg_list->operand_prog_idx[agg_node->operand_prog_base] : -1;
	if (prog_root >= 0)
	  {
	    /* the compiled program evaluated this operand for the row already */
	    db_value_p = expr_prog_value (operand_prog, prog_root);
	  }
	/* A scalar subquery operand is TYPE_CONSTANT too, but its slot holds this row's value only after
	 * fetch_peek_dbval () runs the subquery (the slot is cleared after every row), so only a constant
	 * without a linked subquery is read directly. Serial qdata_evaluate_aggregate_list () always fetches. */
	else if (agg_node->operands->value.type == TYPE_CONSTANT && agg_node->operands->value.xasl == NULL)
	  {
	    db_value_p = agg_node->operands->value.value.dbvalptr;
	  }
	else
	  {
	    int err_code = fetch_peek_dbval (thread_p, &agg_node->operands->value, tl_vd, NULL, NULL,
					     &tl_tpl_buf, &db_value_p);
	    if (err_code != NO_ERROR)
	      {
		return false;
	      }
	  }

	if (DB_IS_NULL (db_value_p))
	  {
	    if (agg_node->function == PT_JSON_ARRAYAGG)
	      {
		/* JSON_ARRAYAGG includes NULL as JSON_NULL */
		JSON_DOC *json_null_doc = db_json_allocate_doc ();
		if (json_null_doc == nullptr)
		  {
		    /* db_json_allocate_doc goes through the noexcept allocator and returns NULL
		     * on OOM without setting an error; db_make_json would otherwise wrap the
		     * NULL document into a non-NULL DB_VALUE and crash the accumulate call. */
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) 0);
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return false;
		  }
		DB_VALUE json_null;
		db_make_json (&json_null, json_null_doc, true);
		if (db_accumulate_json_arrayagg (&json_null, acc->value) != NO_ERROR)
		  {
		    pr_clear_value (&json_null);
		    return false;
		  }
		pr_clear_value (&json_null);
		acc->curr_cnt++;
	      }
	    else if (agg_node->function == PT_JSON_OBJECTAGG)
	      {
		/* NULL key is an error */
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_JSON_OBJECT_NAME_IS_NULL, 0);
		return false;
	      }
	    continue;
	  }

	/* interpolation funcs must cast the value to the function domain first, so accumulate_node handles them */
	if (agg_node->option == Q_DISTINCT
	    && agg_node->function != PT_MIN && agg_node->function != PT_MAX
	    && !QPROC_IS_INTERPOLATION_FUNC (agg_node))
	  {
	    /* DISTINCT inserts only the first operand (the aggregated value) into the
	     * distinct list file. Additional operands (e.g. the GROUP_CONCAT separator)
	     * are metadata, not values, and must not be added to the list -- otherwise
	     * they pollute the distinct value set (matches serial
	     * qdata_evaluate_aggregate_list, which inserts only db_values[0]).
	     * db_value_p (operand[0]) was already fetched and NULL-checked above. */
	    /* the list assembler encodes the value for the list's column layout */
	    if (qfile_add_values_tuple_to_list (thread_p, agg_node->list_id, &db_value_p, 1) != NO_ERROR)
	      {
		return false;
	      }
	  }
	else
	  {
	    bool acc_ok;
	    switch (agg_node->function)
	      {
	      case PT_COUNT:
		acc_ok = accumulate_node<PT_COUNT> (thread_p, agg_node, db_value_p);
		break;
	      case PT_MIN:
		acc_ok = accumulate_node<PT_MIN> (thread_p, agg_node, db_value_p);
		break;
	      case PT_MAX:
		acc_ok = accumulate_node<PT_MAX> (thread_p, agg_node, db_value_p);
		break;
	      case PT_SUM:
		acc_ok = accumulate_node<PT_SUM> (thread_p, agg_node, db_value_p);
		break;
	      case PT_AVG:
		acc_ok = accumulate_node<PT_AVG> (thread_p, agg_node, db_value_p);
		break;
	      case PT_STDDEV:
		acc_ok = accumulate_node<PT_STDDEV> (thread_p, agg_node, db_value_p);
		break;
	      case PT_STDDEV_POP:
		acc_ok = accumulate_node<PT_STDDEV_POP> (thread_p, agg_node, db_value_p);
		break;
	      case PT_STDDEV_SAMP:
		acc_ok = accumulate_node<PT_STDDEV_SAMP> (thread_p, agg_node, db_value_p);
		break;
	      case PT_VARIANCE:
		acc_ok = accumulate_node<PT_VARIANCE> (thread_p, agg_node, db_value_p);
		break;
	      case PT_VAR_POP:
		acc_ok = accumulate_node<PT_VAR_POP> (thread_p, agg_node, db_value_p);
		break;
	      case PT_VAR_SAMP:
		acc_ok = accumulate_node<PT_VAR_SAMP> (thread_p, agg_node, db_value_p);
		break;
	      case PT_AGG_BIT_AND:
		acc_ok = accumulate_node<PT_AGG_BIT_AND> (thread_p, agg_node, db_value_p);
		break;
	      case PT_AGG_BIT_OR:
		acc_ok = accumulate_node<PT_AGG_BIT_OR> (thread_p, agg_node, db_value_p);
		break;
	      case PT_AGG_BIT_XOR:
		acc_ok = accumulate_node<PT_AGG_BIT_XOR> (thread_p, agg_node, db_value_p);
		break;
	      case PT_GROUP_CONCAT:
		acc_ok = accumulate_node<PT_GROUP_CONCAT> (thread_p, agg_node, db_value_p);
		break;
	      case PT_MEDIAN:
		acc_ok = accumulate_node<PT_MEDIAN> (thread_p, agg_node, db_value_p);
		break;
	      case PT_PERCENTILE_CONT:
		acc_ok = accumulate_node<PT_PERCENTILE_CONT> (thread_p, agg_node, db_value_p);
		break;
	      case PT_PERCENTILE_DISC:
		acc_ok = accumulate_node<PT_PERCENTILE_DISC> (thread_p, agg_node, db_value_p);
		break;
	      case PT_JSON_ARRAYAGG:
		acc_ok = accumulate_node<PT_JSON_ARRAYAGG> (thread_p, agg_node, db_value_p);
		break;
	      case PT_JSON_OBJECTAGG:
		acc_ok = accumulate_node<PT_JSON_OBJECTAGG> (thread_p, agg_node, db_value_p);
		break;
	      default:
		assert (false);
		acc_ok = false;
		break;
	      }
	    if (!acc_ok)
	      {
		return false;
	      }
	  }
      }
    return true;
  }
  template <FUNC_CODE F>
  void result_handler<RESULT_TYPE::BUILDVALUE_OPT>::finalize_node (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *orig_agg_p,
      AGGREGATE_TYPE *cur_agg_p)
  {
    if constexpr (F == PT_COUNT_STAR)
      {
	orig_agg_p->accumulator.curr_cnt += cur_agg_p->accumulator.curr_cnt;
	cur_agg_p->accumulator.curr_cnt = 0;
	return;
      }

    if constexpr (F != PT_MIN && F != PT_MAX)
      {
	if (orig_agg_p->option == Q_DISTINCT)
	  {
	    qfile_close_list (thread_p, cur_agg_p->list_id);
	    if (cur_agg_p->list_id->tuple_cnt == 0)
	      {
		qfile_destroy_list (thread_p, cur_agg_p->list_id);
		return;
	      }

	    if (orig_agg_p->list_id->tuple_cnt > 0)
	      {
		QFILE_LIST_ID *list_id_p = (QFILE_LIST_ID *) malloc (sizeof (QFILE_LIST_ID));
		if (list_id_p == nullptr)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			    (size_t) sizeof (QFILE_LIST_ID));
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    qfile_destroy_list (thread_p, cur_agg_p->list_id);
		    return;
		  }
		if (qfile_copy_list_id (list_id_p, cur_agg_p->list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
		  {
		    free_and_init (list_id_p);
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    qfile_destroy_list (thread_p, cur_agg_p->list_id);
		    return;
		  }
		er_clear ();
		if (qfile_connect_list (thread_p, orig_agg_p->list_id, list_id_p) != NO_ERROR)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    /* the copy is counted in m_qlist_count and holds the worker's temp file, which nothing else destroys:
		     * the clear of cur_agg_p->list_id below only drops the descriptor */
		    qfile_destroy_list (thread_p, list_id_p);
		    QFILE_FREE_AND_INIT_LIST_ID (list_id_p);
		  }
		qfile_clear_list_id (cur_agg_p->list_id);
		return;
	      }
	    else if (orig_agg_p->list_id->type_list.type_cnt > 0)
	      {
		qfile_clear_list_id (orig_agg_p->list_id);
	      }
	    else
	      {
		QFILE_CLEAR_LIST_ID (orig_agg_p->list_id);
	      }

	    if (qfile_copy_list_id (orig_agg_p->list_id, cur_agg_p->list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	      }
	    qfile_clear_list_id (cur_agg_p->list_id);
	    return;
	  }
      }

    if constexpr (F == PT_MEDIAN || F == PT_PERCENTILE_CONT || F == PT_PERCENTILE_DISC)
      {
	/* GROUP_CONCAT(ORDER BY), MEDIAN, PERCENTILE_CONT/DISC: merge list_ids from worker into main */
	qfile_close_list (thread_p, cur_agg_p->list_id);
	if (cur_agg_p->list_id->tuple_cnt == 0)
	  {
	    qfile_destroy_list (thread_p, cur_agg_p->list_id);
	    return;
	  }
	/* Propagate the percentile ratio (set per-row on the worker clone) to the main agg
	 * so qdata_aggregate_interpolation uses the correct value. Only a worker that
	 * processed rows (tuple_cnt > 0) has a valid ratio. */
	if (orig_agg_p->function == PT_PERCENTILE_CONT || orig_agg_p->function == PT_PERCENTILE_DISC)
	  {
	    orig_agg_p->info.percentile.cur_group_percentile = cur_agg_p->info.percentile.cur_group_percentile;
	  }
	if (orig_agg_p->list_id->tuple_cnt > 0)
	  {
	    QFILE_LIST_ID *list_id_p = (QFILE_LIST_ID *) malloc (sizeof (QFILE_LIST_ID));
	    if (list_id_p == nullptr)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			(size_t) sizeof (QFILE_LIST_ID));
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		qfile_destroy_list (thread_p, cur_agg_p->list_id);
		return;
	      }
	    if (qfile_copy_list_id (list_id_p, cur_agg_p->list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
	      {
		free_and_init (list_id_p);
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		qfile_destroy_list (thread_p, cur_agg_p->list_id);
		return;
	      }
	    er_clear ();
	    if (qfile_connect_list (thread_p, orig_agg_p->list_id, list_id_p) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		/* the copy is counted in m_qlist_count and holds the worker's temp file, which nothing else destroys:
		 * the clear of cur_agg_p->list_id below only drops the descriptor */
		qfile_destroy_list (thread_p, list_id_p);
		QFILE_FREE_AND_INIT_LIST_ID (list_id_p);
	      }
	    qfile_clear_list_id (cur_agg_p->list_id);
	  }
	else if (orig_agg_p->list_id->type_list.type_cnt > 0)
	  {
	    qfile_clear_list_id (orig_agg_p->list_id);
	    if (qfile_copy_list_id (orig_agg_p->list_id, cur_agg_p->list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	      }
	    qfile_clear_list_id (cur_agg_p->list_id);
	  }
	else
	  {
	    QFILE_CLEAR_LIST_ID (orig_agg_p->list_id);
	    if (qfile_copy_list_id (orig_agg_p->list_id, cur_agg_p->list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
	      {
		m_err_messages_p->move_top_error_message_to_this ();
		m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	      }
	    qfile_clear_list_id (cur_agg_p->list_id);
	  }
	return;
      }
    else if constexpr (F == PT_GROUP_CONCAT)
      {
	if (orig_agg_p->sort_list != NULL)
	  {
	    /* GROUP_CONCAT(ORDER BY), MEDIAN, PERCENTILE_CONT/DISC: merge list_ids from worker into main */
	    qfile_close_list (thread_p, cur_agg_p->list_id);
	    if (cur_agg_p->list_id->tuple_cnt == 0)
	      {
		qfile_destroy_list (thread_p, cur_agg_p->list_id);
		return;
	      }
	    /* Propagate the percentile ratio (set per-row on the worker clone) to the main agg
	     * so qdata_aggregate_interpolation uses the correct value. Only a worker that
	     * processed rows (tuple_cnt > 0) has a valid ratio. */
	    if (orig_agg_p->function == PT_PERCENTILE_CONT || orig_agg_p->function == PT_PERCENTILE_DISC)
	      {
		orig_agg_p->info.percentile.cur_group_percentile = cur_agg_p->info.percentile.cur_group_percentile;
	      }
	    if (orig_agg_p->list_id->tuple_cnt > 0)
	      {
		QFILE_LIST_ID *list_id_p = (QFILE_LIST_ID *) malloc (sizeof (QFILE_LIST_ID));
		if (list_id_p == nullptr)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			    (size_t) sizeof (QFILE_LIST_ID));
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    qfile_destroy_list (thread_p, cur_agg_p->list_id);
		    return;
		  }
		if (qfile_copy_list_id (list_id_p, cur_agg_p->list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
		  {
		    free_and_init (list_id_p);
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    qfile_destroy_list (thread_p, cur_agg_p->list_id);
		    return;
		  }
		er_clear ();
		if (qfile_connect_list (thread_p, orig_agg_p->list_id, list_id_p) != NO_ERROR)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    /* the copy is counted in m_qlist_count and holds the worker's temp file, which nothing else destroys:
		     * the clear of cur_agg_p->list_id below only drops the descriptor */
		    qfile_destroy_list (thread_p, list_id_p);
		    QFILE_FREE_AND_INIT_LIST_ID (list_id_p);
		  }
		qfile_clear_list_id (cur_agg_p->list_id);
	      }
	    else if (orig_agg_p->list_id->type_list.type_cnt > 0)
	      {
		qfile_clear_list_id (orig_agg_p->list_id);
		if (qfile_copy_list_id (orig_agg_p->list_id, cur_agg_p->list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
		qfile_clear_list_id (cur_agg_p->list_id);
	      }
	    else
	      {
		QFILE_CLEAR_LIST_ID (orig_agg_p->list_id);
		if (qfile_copy_list_id (orig_agg_p->list_id, cur_agg_p->list_id, false, QFILE_PROHIBIT_DEPENDENT) != NO_ERROR)
		  {
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		  }
		qfile_clear_list_id (cur_agg_p->list_id);
	      }
	    return;
	  }
	/* GROUP_CONCAT (no ORDER BY): merge partial strings from worker into main */
	if (cur_agg_p->accumulator.curr_cnt > 0)
	  {
	    HL_HEAPID prev_heap_id = db_change_private_heap (thread_p, 0);
	    if (orig_agg_p->accumulator.curr_cnt > 0)
	      {
		if (qdata_group_concat_value (thread_p, tl_vd, orig_agg_p,
					      cur_agg_p->accumulator.value) != NO_ERROR)
		  {
		    db_change_private_heap (thread_p, prev_heap_id);
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return;
		  }
	      }
	    else
	      {
		orig_agg_p->info.group_concat.capacity = 0;
		if (pr_clone_value (cur_agg_p->accumulator.value, orig_agg_p->accumulator.value) != NO_ERROR)
		  {
		    db_change_private_heap (thread_p, prev_heap_id);
		    m_err_messages_p->move_top_error_message_to_this ();
		    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
		    return;
		  }
	      }
	    orig_agg_p->accumulator.curr_cnt += cur_agg_p->accumulator.curr_cnt;
	    db_change_private_heap (thread_p, prev_heap_id);
	  }
	return;
      }
    else if constexpr (F == PT_COUNT)
      {
	orig_agg_p->accumulator.curr_cnt += cur_agg_p->accumulator.curr_cnt;
	cur_agg_p->accumulator.curr_cnt = 0;
	return;
      }
    else if constexpr (F == PT_CUME_DIST || F == PT_PERCENT_RANK)
      {
	/* CUME_DIST / PERCENT_RANK: sum the partial counters; qdata_finalize_aggregate_list
	 * computes the final ratio from the merged nlargers / curr_cnt on the main agg. */
	orig_agg_p->info.dist_percent.nlargers += cur_agg_p->info.dist_percent.nlargers;
	orig_agg_p->accumulator.curr_cnt += cur_agg_p->accumulator.curr_cnt;
	/* free the worker clone's const_array (the serial path frees it in finalize, which
	 * does not run on the clone here). */
	if (cur_agg_p->info.dist_percent.const_array != NULL)
	  {
	    db_private_free_and_init (thread_p, cur_agg_p->info.dist_percent.const_array);
	    cur_agg_p->info.dist_percent.list_len = 0;
	  }
	return;
      }
    else
      {
	HL_HEAPID prev_heap_id = db_change_private_heap (thread_p, 0);
	int err = qdata_aggregate_accumulator_to_accumulator (thread_p, &orig_agg_p->accumulator,
		  &orig_agg_p->accumulator_domain, orig_agg_p->function, orig_agg_p->domain,
		  &cur_agg_p->accumulator);
	db_change_private_heap (thread_p, prev_heap_id);
	if (err != NO_ERROR)
	  {
	    m_err_messages_p->move_top_error_message_to_this ();
	    m_interrupt_p->set_code (parallel_query::interrupt::interrupt_code::ERROR_INTERRUPTED_FROM_WORKER_THREAD);
	  }
	/* cur_agg_p accumulator cleanup is handled by qexec_clear_xasl on the cloned XASL. */
	return;
      }
  }

  /* with the interrupt set, write_finalize () merges nothing: it releases this worker's lists */
  void result_handler<RESULT_TYPE::BUILDVALUE_OPT>::abandon_write ()
  {
  }

  void result_handler<RESULT_TYPE::BUILDVALUE_OPT>::write_finalize (THREAD_ENTRY *thread_p)
  {
    {
      std::lock_guard<std::mutex> lock (writer_results_mutex);
      AGGREGATE_TYPE *orig_agg_p, *cur_agg_p = tl_xasl_p->proc.buildvalue.agg_list;
      for (orig_agg_p = m_orig_agg_list; orig_agg_p != NULL; orig_agg_p = orig_agg_p->next)
	{
	  if (m_interrupt_p->get_code () != parallel_query::interrupt::interrupt_code::NO_INTERRUPT)
	    {
	      for (; cur_agg_p != NULL; cur_agg_p = cur_agg_p->next)
		{
		  if (cur_agg_p->option == Q_DISTINCT
		      && cur_agg_p->function != PT_MIN && cur_agg_p->function != PT_MAX
		      && cur_agg_p->list_id != nullptr)
		    {
		      qfile_close_list (thread_p, cur_agg_p->list_id);
		      qfile_destroy_list (thread_p, cur_agg_p->list_id);
		    }
		  if (((cur_agg_p->function == PT_GROUP_CONCAT && cur_agg_p->sort_list != NULL
			&& cur_agg_p->option != Q_DISTINCT)
		       || cur_agg_p->function == PT_MEDIAN || cur_agg_p->function == PT_PERCENTILE_CONT
		       || cur_agg_p->function == PT_PERCENTILE_DISC)
		      && cur_agg_p->list_id != nullptr)
		    {
		      qfile_close_list (thread_p, cur_agg_p->list_id);
		      qfile_destroy_list (thread_p, cur_agg_p->list_id);
		    }
		  if ((cur_agg_p->function == PT_CUME_DIST || cur_agg_p->function == PT_PERCENT_RANK)
		      && cur_agg_p->info.dist_percent.const_array != NULL)
		    {
		      db_private_free_and_init (thread_p, cur_agg_p->info.dist_percent.const_array);
		      cur_agg_p->info.dist_percent.list_len = 0;
		    }
		  /* The clone's accumulator values are released right after this by
		   * qexec_clear_xasl () in task::finalize, which honours
		   * clear_value_at_clone_decache / clear_value2_at_clone_decache. Releasing
		   * them here as well aborted the server on an interrupted GROUP_CONCAT:
		   * value2 is the separator that arrived with the clone, not something this
		   * worker allocated, so freeing it here hands a foreign pointer to the
		   * worker's allocator. */
		}
	      break;
	    }

	  switch (orig_agg_p->function)
	    {
	    case PT_COUNT_STAR:
	      finalize_node<PT_COUNT_STAR> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_COUNT:
	      finalize_node<PT_COUNT> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_MIN:
	      finalize_node<PT_MIN> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_MAX:
	      finalize_node<PT_MAX> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_SUM:
	      finalize_node<PT_SUM> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_AVG:
	      finalize_node<PT_AVG> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_STDDEV:
	      finalize_node<PT_STDDEV> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_STDDEV_POP:
	      finalize_node<PT_STDDEV_POP> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_STDDEV_SAMP:
	      finalize_node<PT_STDDEV_SAMP> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_VARIANCE:
	      finalize_node<PT_VARIANCE> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_VAR_POP:
	      finalize_node<PT_VAR_POP> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_VAR_SAMP:
	      finalize_node<PT_VAR_SAMP> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_AGG_BIT_AND:
	      finalize_node<PT_AGG_BIT_AND> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_AGG_BIT_OR:
	      finalize_node<PT_AGG_BIT_OR> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_AGG_BIT_XOR:
	      finalize_node<PT_AGG_BIT_XOR> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_GROUP_CONCAT:
	      finalize_node<PT_GROUP_CONCAT> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_MEDIAN:
	      finalize_node<PT_MEDIAN> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_PERCENTILE_CONT:
	      finalize_node<PT_PERCENTILE_CONT> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_PERCENTILE_DISC:
	      finalize_node<PT_PERCENTILE_DISC> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_JSON_ARRAYAGG:
	      finalize_node<PT_JSON_ARRAYAGG> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_JSON_OBJECTAGG:
	      finalize_node<PT_JSON_OBJECTAGG> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_CUME_DIST:
	      finalize_node<PT_CUME_DIST> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    case PT_PERCENT_RANK:
	      finalize_node<PT_PERCENT_RANK> (thread_p, orig_agg_p, cur_agg_p);
	      break;
	    default:
	      assert (false);
	      break;
	    }
	  cur_agg_p = cur_agg_p->next;
	}
    }

    tl_outptr_list_p = nullptr;
    tl_agg_p = nullptr;
    tl_vd = nullptr;
    tl_xasl_p = nullptr;
    if (tl_tpl_buf.tpl != nullptr)
      {
	db_private_free (thread_p, tl_tpl_buf.tpl);
	tl_tpl_buf.tpl = nullptr;
      }
    tl_tpl_buf.size = 0;
  }

  void result_handler<RESULT_TYPE::BUILDVALUE_OPT>::signal_worker_done ()
  {
    std::lock_guard<std::mutex> lock (m_result_mutex);
    m_result_completed++;
    m_result_cv.notify_all ();
  }

  /* Explicit template instantiations */
  template class result_handler<RESULT_TYPE::MERGEABLE_LIST>;
  template class result_handler<RESULT_TYPE::XASL_SNAPSHOT>;
  /* result_handler<RESULT_TYPE::BUILDVALUE_OPT> is an explicit specialization (see the header), so an explicit
   * instantiation of it would have no effect; its members are defined above as ordinary member functions. */
}
