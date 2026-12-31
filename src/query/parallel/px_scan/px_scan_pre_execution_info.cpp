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
 * px_scan_pre_execution_info.cpp
 */

#include "px_scan_pre_execution_info.hpp"

#include "alloc_error.hpp"
#include "error_manager.h"
#include "list_file.h"
#include "memoize.hpp"
#include "object_primitive.h"
#include "partition_sr.h"
#include "query_executor.h"
#include "scan_manager.h"
#include "xasl.h"

#include <algorithm>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace parallel_scan
{
  pre_execution_info::pre_execution_info (cubmem::heap_id heap_id)
    : m_heap_id (heap_id)
    , m_scan_infos (heap_id)
    , m_precomp_vals (heap_id)
    , m_precomp_lists (heap_id)
    , m_cte_lists (heap_id)
  {
  }

  pre_execution_info::~pre_execution_info()
  {
    /* each precomputed scalar value cloned in via pr_clone_value -- clear exactly once. */
    for (auto &entry : m_precomp_vals)
      {
	pr_clear_value (&entry.second);
      }
  }

  /*
   * open_inner_scan () - opens and starts one scan of a worker's clone below its driving scan, as the leader's
   *   qexec_open_scan () and qexec_execute_scan () do for the original, and makes its memoize storage
   *   return: NO_ERROR or an error code
   *   thread_p(in): the worker
   *   clone_root(in): the block of the worker's clone
   *   xptr(in/out): a scan_ptr node of that block; a hash probe is left to its own binding
   *   vd(in): the worker's value descriptor
   *   query_id(in):
   *
   * Note: every worker kind calls this for its clone (a parallel scan's task, a hash join's Phase 2 task and
   *   its probe exchange task), so a rule about an inner scan is written once.
   */
  int pre_execution_info::open_inner_scan (THREAD_ENTRY *thread_p, xasl_node *clone_root, xasl_node *xptr,
      val_descr *vd, QUERY_ID query_id)
  {
    int err_code = NO_ERROR;
    bool fixed_scan = false;
    bool partition_pruned = false;

    if (xptr->spec_list == nullptr)
      {
	return NO_ERROR;
      }
    scan_info scan_info = get_scan_info (xptr->header.id);
    ACCESS_SPEC_TYPE *specp = xptr->curr_spec? xptr->curr_spec : xptr->spec_list;
    xptr->curr_spec = xptr->spec_list;
    if (xptr->spec_list->type == TARGET_CLASS && IS_ANY_INDEX_ACCESS (xptr->spec_list->access)
	&& qfile_is_sort_list_covered (xptr->after_iscan_list, xptr->orderby_list))
      {
	xptr->spec_list->grouped_scan = false;
      }

    if (specp->type == TARGET_HASH_PROBE)
      {
	/* bound by the caller once the chain's scans are open (hjoin_probe_bind_worker_chain ()) */
	return NO_ERROR;
      }
    if (specp->type == TARGET_LIST)
      {
	QFILE_LIST_ID *open_list_id = scan_info.list_id;
	XASL_NODE *src_xasl = specp->s.list_node.xasl_node;
	if (src_xasl != NULL)
	  {
	    for (xasl_node *lv = clone_root; lv != nullptr && open_list_id != src_xasl->list_id;
		 lv = lv->scan_ptr)
	      {
		for (xasl_node *dp = lv->dptr_list; dp != nullptr; dp = dp->next)
		  {
		    if (dp == src_xasl)
		      {
			open_list_id = src_xasl->list_id;
			break;
		      }
		  }
	      }
	  }
	assert_release_error (open_list_id != NULL);
	if (er_errid() != NO_ERROR)
	  {
	    return er_errid();
	  }
	err_code =
		scan_open_list_scan (thread_p, &specp->s_id, specp->s_id.grouped, specp->single_fetch, specp->s_dbval,xptr->val_list,
				     vd,open_list_id, specp->s.list_node.list_regu_list_pred,specp->where_pred,
				     specp->s.list_node.list_regu_list_rest,specp->s.list_node.list_regu_list_build, specp->s.list_node.list_regu_list_probe,
				     specp->s.list_node.hash_list_scan_yn);
	if (err_code != NO_ERROR)
	  {
	    return err_code;
	  }
      }
    else if (specp->type == TARGET_CLASS)
      {
	bool inner_cached_scan = false;
	/* The innermost heap scan of the chain keeps its page unless a node of the chain starts another
	 * statement or waits for each row: the main thread's question, of the clone's nodes. A subquery
	 * the leader ran before the scan is only read here: its value or list was given to the clone above.
	 * An index lookup keeps no page, as in qexec_execute_mainblock_internal (): it would read the next
	 * key's leaf with the heap page of its last row held, and a parallel index scan fixes a leaf, then
	 * the row's heap page. With a writer waiting for each page the two orders never end */
	bool chain_waits = false;
	for (xasl_node *cn = clone_root; cn != nullptr && !chain_waits; cn = cn->scan_ptr)
	  {
	    chain_waits = qexec_block_waits_per_row (cn);
	  }
	if (xptr->scan_ptr == NULL && !chain_waits)
	  {
	    fixed_scan = !IS_ANY_INDEX_ACCESS (specp->access);
	  }
	/* every heap scan of the chain that keeps no page reads from its copy of the page, as the serial
	 * block's scans do */
	inner_cached_scan = (!fixed_scan && !specp->s_id.grouped);

	/* a partitioned SEMI / ANTI inner, or a following join after one (CBRD-27493), is not advanced
	 * partition by partition by the main thread's scan-block iteration
	 * (qexec_next_scan_block_iterations skips it); qexec_execute_scan walks every partition per outer
	 * row itself, so the clone needs the pruned partition list the main thread got in qexec_open_scan,
	 * or it probes only the one captured partition (CBRD-27485) */
	if ((thread_p->on_trace || XASL_IS_PER_OUTER_ROW (xptr))
	    && HFID_EQ (&xptr->curr_spec->s.cls_node.hfid, &scan_info.hfid) == false)
	  {
	    err_code = partition_prune_spec (thread_p, vd, xptr->curr_spec);
	    if (err_code != NO_ERROR)
	      {
		return err_code;
	      }
	    /* prune partition stats */
	    for (PARTITION_SPEC_TYPE *part_spec = xptr->curr_spec->parts;
		 thread_p->on_trace && part_spec != NULL; part_spec = part_spec->next)
	      {
		if (HFID_EQ (&part_spec->hfid, &scan_info.hfid))
		  {
		    specp->s_id.partition_stats = &part_spec->scan_stats;
		    partition_pruned = true;
		    break;
		  }
	      }
	  }

	switch (specp->access)
	  {
	  case ACCESS_METHOD_SEQUENTIAL:
	  {
	    err_code = scan_open_heap_scan (thread_p, &specp->s_id, false, false, false,
					    S_SELECT, fixed_scan, specp->s_id.grouped,
					    specp->single_fetch, specp->s_dbval, xptr->val_list, vd,
					    &scan_info.oid, &scan_info.hfid, specp->s.cls_node.cls_regu_list_pred, specp->where_pred,
					    specp->s.cls_node.cls_regu_list_rest, specp->s.cls_node.num_attrs_pred,
					    specp->s.cls_node.attrids_pred, specp->s.cls_node.cache_pred,
					    specp->s.cls_node.num_attrs_rest, specp->s.cls_node.attrids_rest,
					    specp->s.cls_node.cache_rest, S_HEAP_SCAN, specp->s.cls_node.cache_reserved,
					    specp->s.cls_node.cls_regu_list_reserved, inner_cached_scan);
	    if (err_code != NO_ERROR)
	      {
		return err_code;
	      }
	  }
	  break;
	  case ACCESS_METHOD_INDEX:
	  {
	    bool iscan_oid_order = specp->s_id.s.isid.iscan_oid_order;
	    specp->indexptr->btid = scan_info.btid;
	    err_code =
		    scan_open_index_scan (thread_p, &specp->s_id, false, false, false,
					  S_SELECT, fixed_scan, specp->s_id.grouped,
					  specp->single_fetch, specp->s_dbval, xptr->val_list, vd,
					  specp->indexptr, &scan_info.oid, &scan_info.hfid, specp->s.cls_node.cls_regu_list_key,
					  specp->where_key, specp->s.cls_node.cls_regu_list_pred, specp->where_pred,
					  specp->s.cls_node.cls_regu_list_rest, specp->where_range,
					  specp->s.cls_node.cls_regu_list_range, specp->s.cls_node.cls_output_val_list,
					  specp->s.cls_node.cls_regu_val_list, specp->s.cls_node.num_attrs_key,
					  specp->s.cls_node.attrids_key, specp->s.cls_node.cache_key,
					  specp->s.cls_node.num_attrs_pred, specp->s.cls_node.attrids_pred,
					  specp->s.cls_node.cache_pred, specp->s.cls_node.num_attrs_rest,
					  specp->s.cls_node.attrids_rest, specp->s.cls_node.cache_rest,
					  specp->s.cls_node.num_attrs_range, specp->s.cls_node.attrids_range,
					  specp->s.cls_node.cache_range, iscan_oid_order, query_id,
					  ACCESS_SPEC_IS_FLAGED (specp, ACCESS_SPEC_FLAG_ONLY_MIN_MAX_SCAN));
	    if (err_code != NO_ERROR)
	      {
		return err_code;
	      }
	    specp->s_id.s.isid.nl_miss_notify = qexec_nl_batch_note_miss;
	    specp->s_id.s.isid.nl_miss_arg = xptr;
	  }
	  break;
	  case ACCESS_METHOD_SEQUENTIAL_RECORD_INFO:
	  case ACCESS_METHOD_SEQUENTIAL_PAGE_SCAN:
	  case ACCESS_METHOD_JSON_TABLE:
	  case ACCESS_METHOD_SCHEMA:
	  case ACCESS_METHOD_INDEX_KEY_INFO:
	  case ACCESS_METHOD_INDEX_NODE_INFO:
	  default:
	    assert (false);
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
	    return ER_QPROC_INVALID_XASLNODE;
	  }
      }
    else
      {
	assert_release_error (false);
	return ER_FAILED;
      }

    err_code = scan_start_scan (thread_p, &specp->s_id);
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    /* a SEMI / ANTI inner memoizes only whether the key matched (match-only), as the serial path does */
    err_code = new_memoize_storage (thread_p, xptr, query_id, XASL_IS_NL_SEMI_OR_ANTI (xptr));
    if (err_code != NO_ERROR)
      {
	return err_code;
      }

    if (thread_p->on_trace && partition_pruned)
      {
	specp->s_id.partition_stats->covered_index = specp->s_id.scan_stats.covered_index;
	specp->s_id.partition_stats->multi_range_opt = specp->s_id.scan_stats.multi_range_opt;
	specp->s_id.partition_stats->index_skip_scan = specp->s_id.scan_stats.index_skip_scan;
	specp->s_id.partition_stats->loose_index_scan = specp->s_id.scan_stats.loose_index_scan;
	specp->s_id.partition_stats->noscan = specp->s_id.scan_stats.noscan;

	/* SCAN_STATS for DB_PARTITION_CLASS does not support AGL (Aggregate Lookup Optimization). */
	specp->s_id.partition_stats->agl = NULL;
	partition_pruned = false;
      }

    return NO_ERROR;
  }

  int pre_execution_info::capture_pre_execution_info (xasl_node *head)
  {
    xasl_node *xptr = head;
    ACCESS_SPEC_TYPE *specp;
    scan_info scan_info;
    try
      {
	for (; xptr; xptr = xptr->scan_ptr)
	  {
	    memset (&scan_info, 0, sizeof (scan_info));
	    specp = xptr->curr_spec? xptr->curr_spec : xptr->spec_list;
	    if (specp == NULL)
	      {
		continue;
	      }
	    if (specp->type == TARGET_HASH_PROBE)
	      {
		scan_info.target_type = TARGET_HASH_PROBE;
		scan_info.access_method = specp->access;
		scan_info.list_id = NULL;
		scan_info.status = specp->s_id.status;
		scan_info.qualified_block = specp->s_id.qualified_block;
		m_scan_infos[xptr->header.id] = scan_info;
		continue;
	      }
	    if (specp->curent != NULL)
	      {
		COPY_OID (&scan_info.oid, &specp->curent->oid);
		HFID_COPY (&scan_info.hfid, &specp->curent->hfid);
		if (specp->access == ACCESS_METHOD_INDEX)
		  {
		    BTID_COPY (&scan_info.btid, &specp->curent->btid);
		  }
	      }
	    else
	      {
		COPY_OID (&scan_info.oid, &ACCESS_SPEC_CLS_OID (specp));
		HFID_COPY (&scan_info.hfid, &ACCESS_SPEC_HFID (specp));
		if (specp->access == ACCESS_METHOD_INDEX)
		  {
		    BTID_COPY (&scan_info.btid, &specp->btid);
		  }
	      }

	    scan_info.target_type = specp->type;
	    scan_info.access_method = specp->access;
	    if (specp->type == TARGET_LIST)
	      {
		scan_info.list_id = ACCESS_SPEC_LIST_ID (specp);
	      }
	    else
	      {
		scan_info.list_id = NULL;
	      }
	    scan_info.status = specp->s_id.status;
	    scan_info.qualified_block = specp->s_id.qualified_block;
	    m_scan_infos[xptr->header.id] = scan_info;
	  }
      }
    catch (const std::bad_alloc &)
      {
	return cubmem::ensure_out_of_memory_error ();
      }
    return NO_ERROR;
  }

  /* snapshot each executed uncorrelated subquery (precomp_owner_regu set, status == XASL_SUCCESS) in aptr lists of
   * head and any enclosing block linked via precomp_parent (compile-time link for split subplans such as
   * HASHBUILD_PROC or MERGELIST_PROC inputs); main thread, before workers; idempotent. */
  int pre_execution_info::capture_precomp_vals (xasl_node *head)
  {
    try
      {
	for (xasl_node *blk = head; blk != NULL; blk = blk->precomp_parent)
	  {
	    for (xasl_node *xptr = blk; xptr != NULL; xptr = xptr->scan_ptr)
	      {
		for (xasl_node *subq = xptr->aptr_list; subq != NULL; subq = subq->next)
		  {
		    if (subq->precomp_owner_regu == NULL || subq->status != XASL_SUCCESS)
		      {
			continue;
		      }
		    if (!subq->is_single_tuple)
		      {
			if (subq->list_id != NULL)
			  {
			    m_precomp_lists.emplace (subq->header.id, subq->list_id);
			  }
			continue;
		      }
		    if (subq->single_tuple == NULL || subq->single_tuple->valp == NULL
			|| subq->single_tuple->valp->val == NULL)
		      {
			continue;
		      }
		    if (m_precomp_vals.find (subq->header.id) == m_precomp_vals.end ())
		      {
			DB_VALUE v;
			int error = pr_clone_value (subq->single_tuple->valp->val, &v);
			if (error != NO_ERROR)
			  {
			    return error;
			  }
			try
			  {
			    m_precomp_vals.emplace (subq->header.id, v);
			  }
			catch (const std::bad_alloc &)
			  {
			    pr_clear_value (&v);
			    throw;
			  }
		      }
		  }
	      }
	  }
      }
    catch (const std::bad_alloc &)
      {
	return cubmem::ensure_out_of_memory_error ();
      }
    return NO_ERROR;
  }

  int pre_execution_info::inject_precomp_into_clone (xasl_node *clone_block,
      px_sh_vec<injected_precomp> &out_injected) const
  {
    for (xasl_node *blk = clone_block; blk != nullptr; blk = blk->precomp_parent)
      {
	const bool own_block = (blk == clone_block);
	for (xasl_node *cnode = blk; cnode != nullptr; cnode = cnode->scan_ptr)
	  {
	    for (xasl_node *clone_subq = cnode->aptr_list; clone_subq != nullptr; clone_subq = clone_subq->next)
	      {
		REGU_VARIABLE *regu = clone_subq->precomp_owner_regu;
		if (regu == nullptr || clone_subq->status == XASL_SUCCESS)
		  {
		    continue;
		  }
		if (!clone_subq->is_single_tuple)
		  {
		    /* an uncorrelated table subquery (ALL, SOME, IN): the leader ran it before the scan and the worker
		     * only reads the leader's list. The clone's list object takes it, not the operand: every operand
		     * of the subquery names that object, and there may be several (an aggregate compiles its argument
		     * twice, each with its own sorted list id). restore_precomp_in_clone () gives the object its own
		     * content back (CBRD-28426) */
		    QFILE_LIST_ID *leader_list = find_precomp_list (clone_subq->header.id);
		    if (leader_list == nullptr)
		      {
			if (!own_block)
			  {
			    continue;
			  }
			assert (false);
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
			return ER_QPROC_INVALID_XASLNODE;
		      }
		    if (regu->type != TYPE_LIST_ID || regu->xasl != clone_subq || clone_subq->list_id == nullptr
			|| regu->value.srlist_id->list_id != clone_subq->list_id)
		      {
			assert (false);
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
			return ER_QPROC_INVALID_XASLNODE;
		      }
		    try
		      {
			out_injected.push_back ({ clone_subq, false, *clone_subq->list_id });
		      }
		    catch (const std::bad_alloc &)
		      {
			er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (injected_precomp));
			return ER_OUT_OF_VIRTUAL_MEMORY;
		      }
		    /* a shallow copy: the worker reads it only, and gives it back before qexec_clear_xasl () would
		     * destroy it */
		    *clone_subq->list_id = *leader_list;
		    clone_subq->status = XASL_SUCCESS;
		    continue;
		  }

		const DB_VALUE *map_val = find_precomp_val (clone_subq->header.id);
		if (map_val == nullptr)
		  {
		    if (!own_block)
		      {
			continue;
		      }
		    assert (false);
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
		    return ER_QPROC_INVALID_XASLNODE;
		  }
		if (clone_subq->single_tuple == nullptr || clone_subq->single_tuple->valp == nullptr
		    || clone_subq->single_tuple->valp->val == nullptr || regu->xasl != clone_subq)
		  {
		    assert (false);
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
		    return ER_QPROC_INVALID_XASLNODE;
		  }
		const bool had_sq_cache = XASL_IS_FLAGED (clone_subq, XASL_USES_SQ_CACHE) != 0;
		try
		  {
		    out_injected.push_back ({ clone_subq, had_sq_cache, {} });
		  }
		catch (const std::bad_alloc &)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (injected_precomp));
		    return ER_OUT_OF_VIRTUAL_MEMORY;
		  }
		DB_VALUE *slot = clone_subq->single_tuple->valp->val;
		if (regu->value.dbvalptr != nullptr && regu->value.dbvalptr != slot)
		  {
		    pr_clear_value (regu->value.dbvalptr);
		  }
		int error = pr_clone_value (map_val, slot);
		if (error != NO_ERROR)
		  {
		    return error;
		  }
		regu->value.dbvalptr = slot;
		REGU_VARIABLE_CLEAR_FLAG (regu, REGU_VARIABLE_CLEAR_AT_CLONE_DECACHE);
		clone_subq->status = XASL_SUCCESS;
		XASL_CLEAR_FLAG (clone_subq, XASL_USES_SQ_CACHE);
	      }
	  }
      }
    return NO_ERROR;
  }

  void pre_execution_info::restore_precomp_in_clone (px_sh_vec<injected_precomp> &injected)
  {
    for (const injected_precomp &entry : injected)
      {
	xasl_node *clone_subq = entry.subq;
	if (clone_subq == nullptr)
	  {
	    continue;
	  }
	if (!clone_subq->is_single_tuple)
	  {
	    if (clone_subq->list_id != nullptr)
	      {
		*clone_subq->list_id = entry.saved_list_id;
	      }
	  }
	else
	  {
	    if (clone_subq->single_tuple != nullptr && clone_subq->single_tuple->valp != nullptr
		&& clone_subq->single_tuple->valp->val != nullptr)
	      {
		pr_clear_value (clone_subq->single_tuple->valp->val);
	      }
	    if (entry.had_sq_cache)
	      {
		XASL_SET_FLAG (clone_subq, XASL_USES_SQ_CACHE);
	      }
	  }
	clone_subq->status = XASL_INITIALIZED;
      }
    injected.clear ();
  }

  const DB_VALUE *pre_execution_info::find_precomp_val (XASL_NODE_ID subquery_id) const
  {
    auto it = m_precomp_vals.find (subquery_id);
    if (it == m_precomp_vals.end ())
      {
	return NULL;
      }
    return &it->second;
  }

  void collect_run_once_ctes (xasl_node *xasl, px_sh_vec<xasl_node *> &ctes)
  {
    for (xasl_node *xptr = xasl; xptr != NULL; xptr = xptr->scan_ptr)
      {
	for (xasl_node *aptr = xptr->aptr_list; aptr != NULL; aptr = aptr->next)
	  {
	    if (aptr->type != CTE_PROC)
	      {
		collect_run_once_ctes (aptr, ctes);
		continue;
	      }
	    if (std::find (ctes.begin (), ctes.end (), aptr) != ctes.end ())
	      {
		continue;
	      }
	    ctes.push_back (aptr);
	    /* the recursive part runs once per iteration: a CTE under it is not run once */
	    collect_run_once_ctes (aptr->proc.cte.non_recursive_part, ctes);
	  }
      }
  }

  /* main thread, before workers: a CTE that ran (XASL_SUCCESS) holds its result in its own list, which a WITH
   * clause's readers name, and in its non-recursive part's, which a shared view's readers name; the leader keeps both
   * until the end of the query; idempotent (emplace skips existing). */
  int pre_execution_info::capture_cte_lists (xasl_node *root)
  {
    px_sh_vec<xasl_node *> ctes (m_heap_id);

    try
      {
	collect_run_once_ctes (root, ctes);
	for (xasl_node *cte : ctes)
	  {
	    xasl_node *part = cte->proc.cte.non_recursive_part;
	    if (cte->status == XASL_SUCCESS && part != NULL && cte->list_id != NULL && part->list_id != NULL)
	      {
		m_cte_lists.emplace (cte->header.id, cte->list_id);
		m_cte_lists.emplace (part->header.id, part->list_id);
	      }
	  }
      }
    catch (const std::bad_alloc &)
      {
	return cubmem::ensure_out_of_memory_error ();
      }
    return NO_ERROR;
  }

  QFILE_LIST_ID *pre_execution_info::find_cte_list (XASL_NODE_ID xasl_id) const
  {
    auto it = m_cte_lists.find (xasl_id);
    if (it == m_cte_lists.end ())
      {
	return NULL;
      }
    return it->second;
  }

  int pre_execution_info::bind_cte_lists (xasl_node *clone_root, px_sh_vec<borrowed_cte> &out_borrowed) const
  {
    if (clone_root == nullptr || m_cte_lists.empty ())
      {
	return NO_ERROR;
      }
    px_sh_vec<xasl_node *> ctes (m_heap_id);
    try
      {
	collect_run_once_ctes (clone_root, ctes);
	for (xasl_node *cte : ctes)
	  {
	    xasl_node *part = cte->proc.cte.non_recursive_part;
	    QFILE_LIST_ID *leader_list_id = find_cte_list (cte->header.id);
	    QFILE_LIST_ID *leader_part_list_id =
		    part != nullptr ? find_cte_list (part->header.id) : nullptr;
	    if (leader_list_id == nullptr || leader_part_list_id == nullptr)
	      {
		continue;
	      }
	    out_borrowed.push_back ({ cte, cte->status, part->status, cte->list_id, part->list_id });
	    cte->list_id = leader_list_id;
	    part->list_id = leader_part_list_id;
	    part->status = XASL_SUCCESS;
	    /* the clone's copy runs no more: qexec_execute_cte () returns at once */
	    cte->status = XASL_SUCCESS;
	  }
      }
    catch (const std::bad_alloc &)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (borrowed_cte));
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
    return NO_ERROR;
  }

  void pre_execution_info::restore_cte_lists (px_sh_vec<borrowed_cte> &borrowed)
  {
    for (borrowed_cte &entry : borrowed)
      {
	xasl_node *part = entry.cte->proc.cte.non_recursive_part;
	entry.cte->list_id = entry.own_list_id;
	part->list_id = entry.own_part_list_id;
	part->status = entry.part_status;
	entry.cte->status = entry.cte_status;
      }
    /* freed on this worker's heap, which made it */
    px_sh_vec<borrowed_cte> (borrowed.get_heap_id ()).swap (borrowed);
  }

  QFILE_LIST_ID *pre_execution_info::find_precomp_list (XASL_NODE_ID subquery_id) const
  {
    auto it = m_precomp_lists.find (subquery_id);
    return it == m_precomp_lists.end () ? NULL : it->second;
  }

  void pre_execution_info::record_pre_execution_info (XASL_NODE_ID xasl_id, xasl_node *xptr)
  {
    std::lock_guard<std::mutex> lock (m_mutex);
    /* the leader captured the scans that it reads back; for another one a worker must not allocate */
    auto it = m_scan_infos.find (xasl_id);
    if (it != m_scan_infos.end ())
      {
	it->second.status = xptr->curr_spec->s_id.status;
	it->second.qualified_block = xptr->curr_spec->s_id.qualified_block;
      }
  }
  void pre_execution_info::apply_pre_execution_info (THREAD_ENTRY *thread_p, xasl_node *xasl)
  {
    xasl_node *xptr;
    ACCESS_SPEC_TYPE *specp;
    std::lock_guard<std::mutex> lock (m_mutex);
    for (xptr = xasl; xptr != NULL; xptr = xptr->scan_ptr)
      {
	scan_info &scan_info = m_scan_infos[xptr->header.id];
	specp = xptr->curr_spec? xptr->curr_spec : xptr->spec_list;
	/* a scan below the driving one that the leader started holds its heap scan cache: end it here, since
	 * scan_end_scan () does nothing for a scan marked ended below, and the cache and the record area it
	 * reads into would be left past the end of the request (CBRD-28639). The driving scan itself is only
	 * marked, so that scan_end_scan () keeps skipping manager::end () for it.
	 * scan_end_scan () also turns a heap scan around for its next pass; keep the direction it had, since
	 * scan_next_scan_block () reads a backward heap scan at S_AFTER as one with a block left, and
	 * qexec_next_scan_block_iterations () would then run the parallel scan above it again, without end. */
	if (xptr != xasl && specp->s_id.status == S_STARTED && specp->s_id.type != S_PARALLEL_HEAP_SCAN
	    && specp->s_id.type != S_PARALLEL_LIST_SCAN && specp->s_id.type != S_PARALLEL_INDEX_SCAN)
	  {
	    SCAN_DIRECTION direction = specp->s_id.direction;

	    scan_end_scan (thread_p, &specp->s_id);
	    specp->s_id.direction = direction;
	  }
	specp->s_id.qualified_block = scan_info.qualified_block;
	specp->s_id.status = S_ENDED;
	specp->s_id.position = S_AFTER;
      }
  }
}
