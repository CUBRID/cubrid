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

#include "memoize.hpp"

#include "domain_rules.h"
#include "error_code.h"
#include "memory_alloc.h"
#include "memory_hash.h"
#include "memory_segment.h"
#include "work_memory.h"
#include "object_primitive.h"
#include "query_evaluator.h"
#include "query_manager.h"
#include "query_opfunc.h"
#include "regu_var.hpp"
#include "system.h"
#include "system_parameter.h"
#include "thread_compat.hpp"
#include "thread_manager.hpp"
#include "xasl.h"
#include "xasl_aggregate.hpp"
#include "xasl_analytic.hpp"
#include "scope_exit.hpp"
#include "xasl_iteration.hpp"

#include <algorithm>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace memoize
{
  /* a spec a subquery of the inner reads keeps its result for the whole statement: no class outside MVCC, no physical
   * or catalog view, no method or remote call. The subquery's shape (joins, GROUP BY, analytic functions, HAVING
   * subqueries, CONNECT BY) does not matter: the memoize key comes from its parse tree, which sees all of it
   * (CBRD-27993). */
  static bool
  spec_reads_snapshot (ACCESS_SPEC_TYPE *spec)
  {
    switch (spec->type)
      {
      case TARGET_CLASS:
      {
	OID cls_oid = ACCESS_SPEC_CLS_OID (spec);
	if (oid_is_system_class (&cls_oid) || mvcc_is_mvcc_disabled_class (&cls_oid))
	  {
	    return false;
	  }
	break;
      }
      case TARGET_LIST:
      case TARGET_SET:
      case TARGET_JSON_TABLE:
      case TARGET_REGUVAL_LIST:
	break;
      default:
	/* TARGET_CLASS_ATTR, TARGET_METHOD, TARGET_SHOWSTMT, TARGET_DBLINK */
	return false;
      }

    switch (spec->access)
      {
      case ACCESS_METHOD_SEQUENTIAL:
      case ACCESS_METHOD_INDEX:
      case ACCESS_METHOD_JSON_TABLE:
	return true;
      default:
	return false;
      }
  }

  static bool
  node_reads_snapshot (XASL_NODE *xasl)
  {
    for (ACCESS_SPEC_TYPE *spec = xasl->spec_list; spec != nullptr; spec = spec->next)
      {
	if (!spec_reads_snapshot (spec))
	  {
	    return false;
	  }
      }
    for (ACCESS_SPEC_TYPE *spec = xasl->merge_spec; spec != nullptr; spec = spec->next)
      {
	if (!spec_reads_snapshot (spec))
	  {
	    return false;
	  }
      }
    return true;
  }

  struct possible_check
  {
    bool operator() (xasl_node *xasl) const noexcept
    {
      OID cls_oid;
      ACCESS_SPEC_TYPE *spec = xasl->curr_spec ? xasl->curr_spec : xasl->spec_list;
      VAL_LIST *val_list = xasl->val_list;

      if (spec == nullptr || val_list == nullptr)
	{
	  return false;
	}

      if (spec->next != nullptr)
	{
	  return false;
	}

      if (xasl->bptr_list || xasl->fptr_list)
	{
	  return false;
	}

      switch (spec->type)
	{
	case TARGET_CLASS:
	{
	  cls_oid = ACCESS_SPEC_CLS_OID (spec);
	  if (oid_is_system_class (&cls_oid) || mvcc_is_mvcc_disabled_class (&cls_oid))
	    {
	      return false;
	    }
	  break;
	}

	case TARGET_LIST:
	  break;

	case TARGET_CLASS_ATTR:
	case TARGET_SET:
	case TARGET_JSON_TABLE:
	case TARGET_METHOD:
	case TARGET_REGUVAL_LIST:
	case TARGET_SHOWSTMT:
	case TARGET_DBLINK:
	case TARGET_HASH_PROBE:
	  return false;
	  break;

	default:
	  assert (0);
	  return false;
	}

      switch (spec->access)
	{
	case ACCESS_METHOD_SEQUENTIAL:
	case ACCESS_METHOD_INDEX:
	  break;

	case ACCESS_METHOD_JSON_TABLE:
	case ACCESS_METHOD_SCHEMA:
	case ACCESS_METHOD_SEQUENTIAL_RECORD_INFO:
	case ACCESS_METHOD_SEQUENTIAL_PAGE_SCAN:
	case ACCESS_METHOD_INDEX_KEY_INFO:
	case ACCESS_METHOD_INDEX_NODE_INFO:
	  return false;
	  break;

	default:
	  assert (0);
	  return false;
	}

      for (QPROC_DB_VALUE_LIST it = val_list->valp; it!=nullptr; it=it->next)
	{
	  switch (it->val->domain.general_info.type)
	    {
	    case DB_TYPE_SET:
	    case DB_TYPE_MULTISET:
	    case DB_TYPE_SEQUENCE:
	      return false;
	      break;
	    default:
	      break;
	    }
	}

      for (XASL_NODE *dptr = xasl->dptr_list; dptr != NULL; dptr = dptr->next)
	{
	  if (!XASL_IS_FLAGED (dptr, XASL_LINK_TO_REGU_VARIABLE)
	      || !cubxasl::iterate_xasl_tree<bool> (dptr, node_reads_snapshot, true))
	    {
	      return false;
	    }
	}

      return true;
    }
  } const checker;

#if !defined (NDEBUG)
  /* CBRD-27993 census: the old run-time key walk over the inner's predicates, its index key range and the subqueries
   * those read. A slot of a scan before the inner that it finds is an input of the inner's result, so the key
   * chosen at XASL generation (plan_generation.c) must hold it. */
  struct key_census
  {
    cubmem::vector<DB_VALUE *> m_outer_slots = cubmem::vector<DB_VALUE *> (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    cubmem::vector<regu_variable_node *> m_regus =
	    cubmem::vector<regu_variable_node *> (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));
    cubmem::vector<XASL_NODE *> m_visited = cubmem::vector<XASL_NODE *> (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));

    void collect (regu_variable_node *regu)
    {
      if (regu == nullptr)
	{
	  return;
	}
      switch (regu->type)
	{
	case TYPE_CONSTANT:
	  m_regus.push_back (regu);
	  if (regu->xasl != nullptr)
	    {
	      cubxasl::iterate_xasl_tree<bool> (regu->xasl, [this] (XASL_NODE *node)
	      {
		collect_node (node);
		return true;
	      }, true);
	    }
	  break;
	case TYPE_INARITH:
	case TYPE_OUTARITH:
	  collect (regu->value.arithptr->leftptr);
	  collect (regu->value.arithptr->rightptr);
	  collect (regu->value.arithptr->thirdptr);
	  collect (regu->value.arithptr->pred);
	  break;
	case TYPE_FUNC:
	  collect (regu->value.funcp->operand);
	  break;
	case TYPE_REGUVAL_LIST:
	  for (REGU_VALUE_ITEM *item = regu->value.reguval_list->regu_list; item != nullptr; item = item->next)
	    {
	      collect (item->value);
	    }
	  break;
	case TYPE_REGU_VAR_LIST:
	  collect (regu->value.regu_var_list);
	  break;
	case TYPE_SP:
	  collect (regu->value.sp_ptr->args);
	  break;
	default:
	  break;
	}
    }

    void collect (REGU_VARIABLE_LIST list)
    {
      for (; list != nullptr; list = list->next)
	{
	  collect (&list->value);
	}
    }

    void collect (cubxasl::pred_expr *pred)
    {
      if (pred == nullptr)
	{
	  return;
	}
      switch (pred->type)
	{
	case T_PRED:
	  collect (pred->pe.m_pred.lhs);
	  collect (pred->pe.m_pred.rhs);
	  break;
	case T_EVAL_TERM:
	{
	  cubxasl::eval_term *et = &pred->pe.m_eval_term;
	  switch (et->et_type)
	    {
	    case T_COMP_EVAL_TERM:
	      collect (et->et.et_comp.lhs);
	      collect (et->et.et_comp.rhs);
	      break;
	    case T_ALSM_EVAL_TERM:
	      collect (et->et.et_alsm.elem);
	      collect (et->et.et_alsm.elemset);
	      break;
	    case T_LIKE_EVAL_TERM:
	      collect (et->et.et_like.src);
	      collect (et->et.et_like.pattern);
	      collect (et->et.et_like.esc_char);
	      break;
	    case T_RLIKE_EVAL_TERM:
	      collect (et->et.et_rlike.src);
	      collect (et->et.et_rlike.pattern);
	      collect (et->et.et_rlike.case_sensitive);
	      break;
	    }
	  break;
	}
	case T_NOT_TERM:
	  collect (pred->pe.m_not_term);
	  break;
	}
    }

    /* where_range is left out: pt_get_mvcc_reev_range_data () copies the WHERE's later terms into it, the terms of
     * later scans; its range terms are in the index key range */
    void collect_spec (ACCESS_SPEC_TYPE *spec)
    {
      collect (spec->where_key);
      collect (spec->where_pred);
      if (spec->type == TARGET_CLASS && spec->indexptr != nullptr)
	{
	  KEY_INFO *key_info = &spec->indexptr->key_info;
	  for (int i = 0; i < key_info->key_cnt; i++)
	    {
	      collect (key_info->key_ranges[i].key1);
	      collect (key_info->key_ranges[i].key2);
	    }
	  collect (key_info->key_limit_l);
	  collect (key_info->key_limit_u);
	}
    }

    /* a node of a subquery the inner's predicates read */
    void collect_node (XASL_NODE *node)
    {
      /* PRIOR, CONNECT_BY_ROOT and SYS_CONNECT_BY_PATH hold a pointer to the block they are in */
      if (std::find (m_visited.begin (), m_visited.end (), node) != m_visited.end ())
	{
	  return;
	}
      m_visited.push_back (node);

      for (ACCESS_SPEC_TYPE *spec = node->spec_list; spec != nullptr; spec = spec->next)
	{
	  collect_spec (spec);
	}
      collect (node->if_pred);
      collect (node->after_join_pred);
      collect (node->instnum_pred);
      collect (node->ordbynum_pred);
      if (node->outptr_list != nullptr)
	{
	  collect (node->outptr_list->valptrp);
	}
      if (node->ordby_post_outptr_list != nullptr)
	{
	  /* CBRD-28839: the output items evaluated after the sort */
	  collect (node->ordby_post_outptr_list->valptrp);
	}
      if (node->type == BUILDVALUE_PROC)
	{
	  for (AGGREGATE_TYPE *agg = node->proc.buildvalue.agg_list; agg != nullptr; agg = agg->next)
	    {
	      collect (agg->operands);
	    }
	  collect (node->proc.buildvalue.having_pred);
	}
      else if (node->type == BUILDLIST_PROC)
	{
	  BUILDLIST_PROC_NODE *buildlist = &node->proc.buildlist;

	  for (AGGREGATE_TYPE *agg = buildlist->g_agg_list; agg != nullptr; agg = agg->next)
	    {
	      collect (agg->operands);
	    }
	  collect (buildlist->g_having_pred);
	  collect (buildlist->g_grbynum_pred);
	  if (buildlist->g_outptr_list != nullptr)
	    {
	      collect (buildlist->g_outptr_list->valptrp);
	    }
	  for (ANALYTIC_EVAL_TYPE *eval = buildlist->a_eval_list; eval != nullptr; eval = eval->next)
	    {
	      for (ANALYTIC_TYPE *func = eval->head; func != nullptr; func = func->next)
		{
		  collect (&func->operand);
		}
	    }
	  if (buildlist->a_outptr_list != nullptr)
	    {
	      collect (buildlist->a_outptr_list->valptrp);
	    }
	}
      else if (node->type == CONNECTBY_PROC)
	{
	  collect (node->proc.connect_by.start_with_pred);
	  collect (node->proc.connect_by.after_connect_by_pred);
	}
    }

    void add_slots (VAL_LIST *val_list)
    {
      for (QPROC_DB_VALUE_LIST it = val_list != nullptr ? val_list->valp : nullptr; it != nullptr; it = it->next)
	{
	  m_outer_slots.push_back (it->val);
	}
    }
  };
#endif /* !NDEBUG */

  size_t key_hash_function::operator() (const DB_VALUE *key) const
  {
    UINT64 hash = 0;
    for (int i = 0; i < m_cnt; i++)
      {
	hash = mht_combinehash64 (hash, mht_valhash64 (&key[i]));
      }
    return hash;
  }

  bool key_equal_function::operator() (const DB_VALUE *key1, const DB_VALUE *key2) const
  {
    /* CBRD-28060: values a comparison finds equal can give different results ('A' and 'a', 1.0 and 1.00), so a
     * cached result serves only identical values (domain_key_values_identical ()) */
    for (int i = 0; i < m_cnt; i++)
      {
	if (!domain_key_values_identical (&key1[i], &key2[i]))
	  {
	    return false;
	  }
      }
    return true;
  }

  /* The outer value an inner's index scan looks up first, when a null one makes the scan return no row before it
   * reads the index or evaluates anything else: the one value of an equality on a one-column key, or the first
   * column's value of a multi-column key (scan_regu_key_to_index_key (), scan_dbvals_to_midxkey ()). nullptr for
   * any other inner: the inner of an outer join returns its null row, an index skip scan may look up a null first
   * column, a list of keys evaluates them all, and a value that is computed (a subquery's, an expression's) is not
   * known before the scan starts. */
  static DB_VALUE *
  null_ends_scan (xasl_node *xasl)
  {
    ACCESS_SPEC_TYPE *spec = xasl->spec_list;
    regu_variable_node *regu;

    if (spec == nullptr || spec->next != nullptr || spec->type != TARGET_CLASS || spec->access != ACCESS_METHOD_INDEX
	|| (spec->single_fetch != QPROC_NO_SINGLE_INNER && spec->single_fetch != QPROC_SINGLE_INNER)
	|| spec->indexptr == nullptr || spec->indexptr->use_iss != 0 || spec->indexptr->key_info.key_cnt != 1)
      {
	return nullptr;
      }

    regu = spec->indexptr->key_info.key_ranges[0].key1;
    if (regu == nullptr)
      {
	return nullptr;
      }
    if (regu->type == TYPE_FUNC && regu->value.funcp->ftype == F_MIDXKEY)
      {
	if (regu->value.funcp->operand == nullptr)
	  {
	    return nullptr;
	  }
	regu = &regu->value.funcp->operand->value;
      }
    else if (spec->indexptr->range_type != R_KEY)
      {
	/* a range evaluates its other bound before it finds the null one */
	return nullptr;
      }

    return (regu->type == TYPE_CONSTANT && regu->xasl == nullptr) ? regu->value.dbvalptr : nullptr;
  }

  storage *storage::new_storage (THREAD_ENTRY *thread_p, QUERY_ID query_id, size_t max_storage_size, xasl_node *xasl,
				 bool match_only)
  {
    VAL_LIST *val_list = xasl->val_list;
    const SQ_KEY *memoize_key = xasl->memoize_key;
    int key_cnt, value_cnt;
    cubmem::vector<DB_VALUE *> key_ptr_src (cubmem::req_heap_id (SHMEM_ID_QUERY_MGR));

    /* the key and the reuse check were decided at XASL generation (CBRD-27993); an inner without a key, or whose
     * terms a reuse must not replay, is not memoized. An empty key (the inner reads no outer value) is one key. */
    if (memoize_key == nullptr || !checker (xasl))
      {
	return nullptr;
      }

    /* the rows are copied by the list, so its length is what counts */
    value_cnt = 0;
    for (QPROC_DB_VALUE_LIST it = val_list->valp; it != nullptr; it = it->next)
      {
	value_cnt++;
      }
    assert (value_cnt == val_list->val_cnt);
    key_cnt = memoize_key->n_elements;
    for (int i = 0; i < key_cnt; i++)
      {
	key_ptr_src.push_back (memoize_key->dbv_array[i]);
      }

    if (value_cnt == 0 && !match_only)
      {
	return nullptr;
      }

    workmem_query_ctx_t *qctx = qmgr_get_query_ctx (thread_p, query_id);
    workmem_qctx_attach (qctx);
    const HL_HEAPID heap_id = workmem_qctx_to_heap_id (qctx);
    storage *storage_p = (storage *) memseg_alloc_for (heap_id, sizeof (storage), "memoize storage");
    HL_HEAPID entry_heap_id = 0;
    bool constructed = false;

    if (storage_p != nullptr)
      {
	entry_heap_id = db_create_child_ostk_heap (heap_id, ENTRY_BLOCK_MIN_SIZE, ENTRY_BLOCK_MAX_SIZE);
      }
    if (entry_heap_id != 0)
      {
	try
	  {
	    storage_p = placement_new (storage_p, thread_p, query_id, qctx, entry_heap_id, max_storage_size, key_cnt,
				       value_cnt, val_list, match_only);
	    constructed = true;
	    storage_p->init (key_ptr_src);
	    storage_p->m_null_ends = null_ends_scan (xasl);
	    return storage_p;
	  }
	catch (const std::bad_alloc &e)
	  {
	    /* the join runs without memoize */
	  }
      }

    if (constructed)
      {
	delete_storage (storage_p);
	return nullptr;
      }
    db_destroy_ostk_heap (entry_heap_id);
    if (storage_p != nullptr)
      {
	(void) memseg_free (heap_id, storage_p);
      }
    workmem_qctx_detach (qctx);
    return nullptr;
  }

  void storage::delete_storage (storage *storage_p)
  {
    workmem_query_ctx_t *qctx = storage_p->m_qctx;

    storage_p->~storage ();
    (void) memseg_free (workmem_qctx_to_heap_id (qctx), storage_p);
    workmem_qctx_detach (qctx);
  }

  storage::storage (THREAD_ENTRY *thread_p, QUERY_ID query_id, workmem_query_ctx_t *qctx, HL_HEAPID entry_heap_id,
		    size_t max_storage_size, int key_cnt, int value_cnt, VAL_LIST *val_list, bool match_only)
    : hit (0)
    , miss (0)
    , m_qctx (qctx)
    , m_heap_id (workmem_qctx_to_heap_id (qctx))
    , m_query_id (query_id)
    , m_max_storage_size (max_storage_size)
    , m_key_cnt (key_cnt)
    , m_value_cnt (value_cnt)
    , m_match_only (match_only)
    , m_thread_p (thread_p)
    , m_val_list (val_list)
    , m_key_sz (0)
    , m_value_sz (0)
    , m_hash_sz (0)
    , m_keyptr_src (heap_allocator<DB_VALUE *> (m_heap_id))
    , m_lookup_key (heap_allocator<DB_VALUE> (m_heap_id))
    , m_entry_heap_id (entry_heap_id)
    , m_must_clear (false)
    , m_key_value_map (0, key_hash_function {key_cnt}, key_equal_function {key_cnt},
		       node_allocator<std::pair<DB_VALUE *const, row *>> (m_heap_id, m_entry_heap_id))
    , m_last_row (nullptr)
    , m_next_row (nullptr)
    , disabled (false)
    , insert_stopped (false)
    , has_range (false)
    , key_changed (false)
    , current_key_joined (false)
    , m_null_ends (nullptr)
    , m_null_ended (false)
  {
    m_matched.next = nullptr;
    m_elapsed_time = {0, 0};
    m_start_tick.tv = {0, 0};
    m_start_tick.tc = 0;
    memset (&m_wm_area, 0, sizeof (m_wm_area));
    if (m_max_storage_size > 0)
      {
	workmem_query_account_t *acc = (thread_p != nullptr) ? workmem_heap_get_account (thread_p->private_heap_id) : nullptr;
	m_max_storage_size = workmem_area_acquire (&m_wm_area, m_qctx != nullptr, false, 0, m_max_storage_size, acc);
	if (m_max_storage_size == 0)
	  {
	    disabled = true;
	  }
      }
  }

  storage::~storage()
  {
    HL_HEAPID heap_id = db_change_private_heap (thread_get_thread_entry_info(), m_heap_id);
    if (m_must_clear)
      {
	for (auto &entry : m_key_value_map)
	  {
	    clear_values (entry.first, m_key_cnt);
	    (void) clear_rows (entry.second);
	  }
      }

    m_key_value_map.clear();
    db_destroy_ostk_heap (m_entry_heap_id);
    workmem_area_release (&m_wm_area);
    db_change_private_heap (thread_get_thread_entry_info(), heap_id);
  }

  void storage::start_timer()
  {
    tsc_getticks (&m_start_tick);
  }

  void storage::stop_timer()
  {
    TSC_TICKS end_tick;
    TSCTIMEVAL tv_diff;
    tsc_getticks (&end_tick);
    tsc_elapsed_time_usec (&tv_diff, end_tick, m_start_tick);
    TSC_ADD_TIMEVAL (m_elapsed_time, tv_diff);
  }

  void storage::init (cubmem::vector<DB_VALUE *> &arg_key_ptr_src)
  {
    m_lookup_key.resize (m_key_cnt);
    for (auto &dbval : arg_key_ptr_src)
      {
	m_keyptr_src.push_back (dbval);
      }
  }

  result_code storage::get ()
  {
    if (key_changed && m_null_ends != nullptr && !disabled && DB_IS_NULL (m_null_ends))
      {
	if (m_null_ended)
	  {
	    /* the scan would find no row and read nothing: what the key the first such row stored answers, with no
	     * key looked up. */
	    key_changed = false;
	    has_range = false;
	    hit++;
	    return result_code::ENDED;
	  }
	/* the first such row is looked up, scanned and stored as any key is */
	m_null_ended = true;
      }

    HL_HEAPID heap_id = db_change_private_heap (thread_get_thread_entry_info(), m_heap_id);
    scope_exit restore_heap_id ([heap_id, this]()
    {
      db_change_private_heap (thread_get_thread_entry_info(), heap_id);
    });
    row *r;
    if (disabled)
      {
	return result_code::FULL;
      }

    if (key_changed)
      {
	key_changed = false;
	/* a new key starts with no replay range. Without this a caller that stops after one
	 * SUCCESS (an ANTI inner drops the outer on a cached match and is not re-entered) leaves
	 * has_range set; the next key's cached "no match" then answers ENDED twice, once here and
	 * once on the re-entry below, and the outer is emitted twice (CBRD-27465). */
	has_range = false;

	auto it = m_key_value_map.find (lookup_key ());

	if (it == m_key_value_map.end ())
	  {
	    miss++;
	    return result_code::NOT_FOUND;
	  }

	hit++;
	r = it->second;
	if (r == nullptr)
	  {
	    return result_code::ENDED;
	  }

	has_range = true;
	m_next_row = r->next;
	db_change_private_heap (thread_get_thread_entry_info(), heap_id);
	restore_heap_id.release();
	return set_value (r);
      }

    if (has_range)
      {
	r = m_next_row;
	if (r == nullptr)
	  {
	    has_range = false;
	    return result_code::ENDED;
	  }
	m_next_row = r->next;
	db_change_private_heap (thread_get_thread_entry_info(), heap_id);
	restore_heap_id.release();
	return set_value (r);
      }
    else
      {
	return result_code::NOT_FOUND;
      }
  }

  bool storage::has_key ()
  {
    if (disabled)
      {
	return false;
      }
    if (m_null_ended && DB_IS_NULL (m_null_ends))
      {
	/* get () answers this key with no row */
	return true;
      }

    HL_HEAPID heap_id = db_change_private_heap (thread_get_thread_entry_info(), m_heap_id);
    scope_exit restore_heap_id ([heap_id]()
    {
      db_change_private_heap (thread_get_thread_entry_info(), heap_id);
    });

    return m_key_value_map.find (lookup_key ()) != m_key_value_map.end ();
  }

  size_t storage::key_hash ()
  {
    HL_HEAPID heap_id = db_change_private_heap (thread_get_thread_entry_info(), m_heap_id);
    scope_exit restore_heap_id ([heap_id]()
    {
      db_change_private_heap (thread_get_thread_entry_info(), heap_id);
    });

    return m_key_value_map.hash_function () (lookup_key ());
  }

  bool storage::begin_key ()
  {
    HL_HEAPID heap_id = db_change_private_heap (thread_get_thread_entry_info(), m_heap_id);
    scope_exit restore_heap_id ([heap_id]()
    {
      db_change_private_heap (thread_get_thread_entry_info(), heap_id);
    });

    key_changed = false;
    has_range = false;
    current_key_joined = false;
    return m_key_value_map.find (lookup_key ()) != m_key_value_map.end ();
  }

  result_code storage::put()
  {
    HL_HEAPID heap_id = db_change_private_heap (thread_get_thread_entry_info(), m_heap_id);
    scope_exit restore_heap_id ([heap_id, this]()
    {
      db_change_private_heap (thread_get_thread_entry_info(), heap_id);
    });

    if (!can_insert ())
      {
	return disabled ? result_code::FULL : result_code::SUCCESS;
      }

    row *r = m_match_only ? &m_matched : new_row ();
    if (r == nullptr)
      {
	return result_code::ERROR;
      }
    if (!current_key_joined)
      {
	return store_key (r);
      }

    /* one more row of the key being filled */
    if (!m_match_only)
      {
	m_last_row->next = r;
	m_last_row = r;
      }
    return result_code::SUCCESS;
  }

  result_code storage::put_nullptr()
  {
    HL_HEAPID heap_id = db_change_private_heap (thread_get_thread_entry_info(), m_heap_id);
    scope_exit restore_heap_id ([heap_id, this]()
    {
      db_change_private_heap (thread_get_thread_entry_info(), heap_id);
    });

    if (current_key_joined)
      {
	return result_code::SUCCESS;
      }
    if (!can_insert ())
      {
	return disabled ? result_code::FULL : result_code::SUCCESS;
      }

    return store_key (nullptr);
  }

  /* Copies the current outer row's key or the inner row; a copy that finds no memory leaves nothing to clear. */
  bool storage::clone_values (DB_VALUE *values, int cnt, bool is_key)
  {
    QPROC_DB_VALUE_LIST it = m_val_list->valp;
    int i;

    for (i = 0; i < cnt; i++)
      {
	const DB_VALUE *src = is_key ? m_keyptr_src[i] : it->val;

	if (!qdata_clone_db_value (src, &values[i], &m_must_clear))
	  {
	    clear_values (values, i);
	    return false;
	  }
	if (!is_key)
	  {
	    it = it->next;
	  }
      }
    return true;
  }

  row *storage::new_row ()
  {
    row *r = (row *) db_ostk_alloc (m_entry_heap_id, sizeof (row) + m_value_cnt * sizeof (DB_VALUE));

    if (r == nullptr || !clone_values (r->values (), m_value_cnt, false))
      {
	return nullptr;
      }
    r->next = nullptr;
    m_value_sz += sizeof (row) + get_size (r->values (), m_value_cnt);
    return r;
  }

  /* Stores the current outer row's key with its first row, or with none. */
  result_code storage::store_key (row *r)
  {
    auto it = m_key_value_map.find (lookup_key ());

    if (it == m_key_value_map.end ())
      {
	/* an empty key takes room too: nullptr is no memory */
	DB_VALUE *k = (DB_VALUE *) db_ostk_alloc (m_entry_heap_id, std::max (m_key_cnt, 1) * sizeof (DB_VALUE));

	if (k == nullptr || !clone_values (k, m_key_cnt, true))
	  {
	    (void) clear_rows (r);
	    return result_code::ERROR;
	  }
	try
	  {
	    m_key_value_map.insert ({k, r});
	  }
	catch (const std::bad_alloc &e)
	  {
	    clear_values (k, m_key_cnt);
	    (void) clear_rows (r);
	    return result_code::ERROR;
	  }
	m_key_sz += get_size (k, m_key_cnt);
	m_hash_sz += hash_entry_sz;
      }
    else if (it->second == nullptr)
      {
	it->second = r;
      }
    else if (r != nullptr && r != &m_matched)
      {
	/* the rows the key got before begin_key () stay in front */
	row *last = it->second;

	while (last->next != nullptr)
	  {
	    last = last->next;
	  }
	last->next = r;
      }

    if (r != nullptr)
      {
	m_last_row = r;
	current_key_joined = true;
      }
    return result_code::SUCCESS;
  }

  /* Whether put () and put_nullptr () may add an entry; false either because the storage was disabled just now
   * or before (the caller then returns FULL and frees it) or because its budget is used up. */
  bool storage::can_insert ()
  {
    if (disabled)
      {
	return false;
      }

    size_t size = get_current_size ();

    /* While the storage has room every key has cost one miss at most, so a low hit ratio says nothing yet: keys
     * that repeat but have not come round again look like distinct keys, whatever share of the budget they fill.
     * Judging after a fixed 1,000 probes turned memoize off whenever the keys outnumbered ~630 (CBRD-27487), and
     * judging at 60% of the budget turned it off for keys that come in turn (an outer scan in heap order) and
     * fill between 60% and all of it (CBRD-28032). Once inserts have stopped, every miss is judged. */
    if (insert_stopped && ((double) hit) / (hit + miss) < MEMOIZE_HIT_RATIO_THRESHOLD)
      {
	disabled = true;
	return false;
      }

    if (insert_stopped)
      {
	return false;
      }

    if (m_wm_area.registered)
      {
	m_max_storage_size = workmem_area_check_grant (&m_wm_area, size);
	(void) workmem_area_set_used (&m_wm_area, size);
      }

    if (size >= m_max_storage_size)
      {
	stop_insert ();
	return false;
      }

    return true;
  }

  /* The budget is used up: keep answering from what is stored instead of dropping it all (CBRD-27487);
   * can_insert () goes on judging the hit ratio on every miss and releases the storage below the threshold.
   * put () stores one inner row at a time, so the current key holds only part of its result; a later hit
   * would replay just that part, so the key is taken out; its room goes with the blocks. */
  void storage::stop_insert ()
  {
    if (current_key_joined)
      {
	auto it = m_key_value_map.find (lookup_key ());

	/* a JSON key that finds no memory for its text is not found; the statement ends with that error */
	assert (it != m_key_value_map.end () || er_errid () == ER_OUT_OF_VIRTUAL_MEMORY);
	if (it != m_key_value_map.end ())
	  {
	    DB_VALUE *k = it->first;

	    m_value_sz -= clear_rows (it->second);
	    m_key_sz -= get_size (k, m_key_cnt);
	    m_hash_sz -= hash_entry_sz;
	    m_key_value_map.erase (it);
	    clear_values (k, m_key_cnt);
	  }
      }

    insert_stopped = true;
    workmem_area_finish_growth (&m_wm_area);
  }

  void storage::clear_values (DB_VALUE *values, int cnt)
  {
    for (int i = 0; i < cnt; i++)
      {
	pr_clear_value (&values[i]);
      }
  }

  /* clears the rows of a key; returns the size they were counted with */
  size_t storage::clear_rows (row *r)
  {
    size_t size = 0;

    if (r == &m_matched)
      {
	return 0;
      }
    for (; r != nullptr; r = r->next)
      {
	size += sizeof (row) + get_size (r->values (), m_value_cnt);
	clear_values (r->values (), m_value_cnt);
      }
    return size;
  }

  size_t storage::get_size (const DB_VALUE *values, int cnt)
  {
    size_t size = cnt * sizeof (DB_VALUE);

    for (int i = 0; i < cnt; i++)
      {
	size += pr_value_mem_size (&values[i]);
      }
    return size;
  }

  DB_VALUE *storage::lookup_key ()
  {
    for (int i = 0; i < m_key_cnt; i++)
      {
	m_lookup_key[i] = *m_keyptr_src[i];
      }
    return m_lookup_key.data ();
  }

  result_code storage::set_value (row *r)
  {
    int i=0;
    if (r == &m_matched)
      {
	return result_code::SUCCESS;
      }
    for (QPROC_DB_VALUE_LIST it = m_val_list->valp; it!=nullptr; it=it->next, i++)
      {
	pr_clear_value (it->val);
	if (pr_clone_value (&r->values ()[i], it->val) != NO_ERROR)
	  {
	    return result_code::ERROR;
	  }
      }
    return result_code::SUCCESS;
  }

  size_t storage::get_current_size () const
  {
    return m_key_sz + m_value_sz + m_hash_sz + m_key_value_map.bucket_count() * sizeof (void *) + sizeof (storage);
  }
}

extern "C"
{
  using namespace memoize;
#if !defined (NDEBUG)
  /* CBRD-27993: every slot of a scan before inner (head .. inner on the scan_ptr chain) that inner's predicates read
   * is a key slot (key_census) */
  void memoize_check_key (xasl_node *head, xasl_node *inner)
  {
    key_census census;
    const SQ_KEY *key = inner->memoize_key;
    ACCESS_SPEC_TYPE *spec = inner->curr_spec ? inner->curr_spec : inner->spec_list;

    if (inner->memoize_storage == nullptr || key == nullptr || spec == nullptr)
      {
	return;
      }

    for (xasl_node *node = head; node != nullptr && node != inner; node = node->scan_ptr)
      {
	census.add_slots (node->val_list);
	for (xasl_node *fetch = node->fptr_list; fetch != nullptr; fetch = fetch->next)
	  {
	    census.add_slots (fetch->val_list);
	  }
      }
    census.collect_spec (spec);
    if (spec->type == TARGET_LIST && ACCESS_SPEC_XASL_NODE (spec) != nullptr)
      {
	/* the list the inner reads, made again for every outer row when it reads an outer column */
	cubxasl::iterate_xasl_tree<bool> (ACCESS_SPEC_XASL_NODE (spec), [&census] (XASL_NODE *node)
	{
	  census.collect_node (node);
	  return true;
	}, true);
      }
    if (!XASL_IS_FLAGED (inner, XASL_NL_ANTIJOIN))
      {
	/* an ANTI inner evaluates these out of the memo (qexec_execute_sa_anti_survive ()) */
	census.collect (inner->if_pred);
	census.collect (inner->after_join_pred);
      }

    for (regu_variable_node *regu : census.m_regus)
      {
	DB_VALUE *slot = regu->value.dbvalptr;
	if (std::find (census.m_outer_slots.begin (), census.m_outer_slots.end (), slot) == census.m_outer_slots.end ())
	  {
	    continue;
	  }
	assert (std::find (key->dbv_array, key->dbv_array + key->n_elements, slot) != key->dbv_array + key->n_elements);
      }
  }
#endif /* !NDEBUG */

  int new_memoize_storage (THREAD_ENTRY *thread_p, xasl_node *xasl, QUERY_ID query_id, bool match_only)
  {
    UINT64 storage_size = prm_get_bigint_value (PRM_ID_MEMOIZE_MEMORY_LIMIT);

    if (storage_size == 0)
      {
	return NO_ERROR;
      }

    if (XASL_IS_FLAGED (xasl, XASL_NO_MEMOIZE))
      {
	/* the optimizer found from statistics that the outer key hardly repeats (CBRD-27543) */
	return NO_ERROR;
      }

    if (xasl->memoize_storage != nullptr)
      {
	clear_memoize_storage (thread_p, xasl);
      }

    xasl->memoize_storage = storage::new_storage (thread_p, query_id, (size_t)storage_size, xasl, match_only);
    if (xasl->memoize_storage == nullptr && !workmem_heap_must_fail (thread_p->private_heap_id))
      {
	er_clear ();		/* the join runs without it */
      }

    return NO_ERROR;
  }

  void clear_memoize_storage (THREAD_ENTRY *thread_p, xasl_node *xasl)
  {
    if (xasl->memoize_storage)
      {
	storage::delete_storage (xasl->memoize_storage);
	xasl->memoize_storage = nullptr;
      }
  }

  /* what the trace shows of a storage */
  void memoize_get_stats (const memoize::storage *storage_p, MEMOIZE_STATS *stats)
  {
    stats->elapsed_time = storage_p->m_elapsed_time;
    stats->hit = storage_p->hit;
    stats->miss = storage_p->miss;
    stats->size = storage_p->get_current_size ();
    stats->disabled = storage_p->is_disabled ();
  }

  int memoize_get (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success, bool *is_ended)
  {
    result_code ret;
    if (thread_p->on_trace)
      {
	xasl->memoize_storage->start_timer();
      }
    *is_ended = false;
    assert (xasl->memoize_storage != nullptr);
    ret = xasl->memoize_storage->get ();

    switch (ret)
      {
      case result_code::SUCCESS:
	*success = true;
	break;

      case result_code::ENDED:
	*success = true;
	*is_ended = true;
	break;

      case result_code::NOT_FOUND:
	*success = false;
	break;

      case result_code::FULL:
	*success = false;
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	clear_memoize_storage (thread_p, xasl);
	return NO_ERROR;
	break;

      case result_code::ERROR:
	*success = false;
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	return ER_FAILED;
	break;

      default:
	assert (false);
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	return ER_FAILED;
	break;
      }
    if (thread_p->on_trace)
      {
	xasl->memoize_storage->stop_timer();
      }
    return NO_ERROR;
  }

  int memoize_put (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success)
  {
    if (thread_p->on_trace)
      {
	xasl->memoize_storage->start_timer();
      }
    *success = true;
    assert (xasl->memoize_storage != nullptr);

    result_code ret = xasl->memoize_storage->put();

    switch (ret)
      {
      case result_code::SUCCESS:
	*success = true;
	break;

      case result_code::FULL:
	*success = false;
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	clear_memoize_storage (thread_p, xasl);
	return NO_ERROR;
	break;

      case result_code::ERROR:
	*success = false;
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	return ER_FAILED;
	break;

      default:
	assert (false);
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	return ER_FAILED;
	break;
      }
    if (thread_p->on_trace)
      {
	xasl->memoize_storage->stop_timer();
      }
    return NO_ERROR;
  }
  int memoize_put_nullptr (THREAD_ENTRY *thread_p, xasl_node *xasl, bool *success)
  {
    if (thread_p->on_trace)
      {
	xasl->memoize_storage->start_timer();
      }
    *success = true;
    result_code ret = xasl->memoize_storage->put_nullptr();
    switch (ret)
      {
      case result_code::SUCCESS:
	*success = true;
	break;

      case result_code::FULL:
	*success = false;
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	clear_memoize_storage (thread_p, xasl);
	return NO_ERROR;
	break;

      case result_code::ERROR:
	*success = false;
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	return ER_FAILED;
	break;

      default:
	assert (false);
	if (thread_p->on_trace)
	  {
	    xasl->memoize_storage->stop_timer();
	  }
	return ER_FAILED;
	break;
      }

    return NO_ERROR;
  }
}
