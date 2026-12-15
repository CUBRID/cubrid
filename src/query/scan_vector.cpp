/*
 * Copyright 2008 Search Solution Corporation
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
 * scan_vector.cpp - Stateful Iterative HNSW Scan (S_VECTOR_SCAN) with MVCC,
 *                   Residual WHERE Evaluation & 2-Stage Exact FP32 SIMD Re-ranking
 */

#include "scan_vector.hpp"

#include "aux_table_vector_store.hpp"
#include "dbtype.h"
#include "error_code.h"
#include "error_manager.h"
#include "fetch.h"
#include "heap_file.h"
#include "hnsw_engine.hpp"
#include "log_manager.h"
#include "oid.h"
#include "query_evaluator.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "vector_graph_cache.hpp"
#include "vector_index_manager.hpp"
#include "vector_simd.hpp"
#include "vector_type.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <exception>
#include <memory>
#include <unordered_set>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{
  struct VectorScanResultRow
  {
    double exact_dist = 0.0;
    OID oid = OID_INITIALIZER;
    std::vector<char> rec_bytes;
    INT16 rec_type = REC_HOME;
  };

  struct VectorScanRuntime
  {
    std::vector<VectorScanResultRow> results;
    size_t cursor = 0;
  };

  namespace
  {
    /* Decode query vector from DB_VALUE (supports VECTOR/VARBIT binary or "[...]" string literal). */
    int
    decode_query_vector (const DB_VALUE *val, uint16_t expected_dim, std::vector<float> &out_vec) noexcept
    {
      if (val == nullptr || DB_IS_NULL (val))
	{
	  return ER_VECTOR_INVALID_VALUE;
	}

      DB_TYPE t = DB_VALUE_TYPE (val);
      if (t == DB_TYPE_VARBIT || t == DB_TYPE_BIT)
	{
	  int bit_len = 0;
	  const char *ptr = db_get_bit (val, &bit_len);
	  if (ptr == nullptr || bit_len <= 0 || (bit_len % 8) != 0)
	    {
	      return ER_VECTOR_INVALID_VALUE;
	    }
	  int err = decode_dense_to_fp32 (reinterpret_cast<const uint8_t *> (ptr),
					  static_cast<size_t> (bit_len / 8), out_vec);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  if (expected_dim > 0 && out_vec.size () != static_cast<size_t> (expected_dim))
	    {
	      return ER_VECTOR_DIMENSION_MISMATCH;
	    }
	  return NO_ERROR;
	}
      else if (t == DB_TYPE_VARCHAR || t == DB_TYPE_CHAR)
	{
	  const char *str = db_get_string (val);
	  int slen = db_get_string_size (val);
	  if (str == nullptr || slen <= 0)
	    {
	      return ER_VECTOR_INVALID_VALUE;
	    }
	  return parse_vector_text (str, static_cast<size_t> (slen), expected_dim, out_vec);
	}

      return ER_VECTOR_INVALID_VALUE;
    }

    int
    eval_top_k_limit (THREAD_ENTRY *thread_p, VECTOR_SCAN_ID *vsidp, VAL_DESCR *vd) noexcept
    {
      int k = vsidp->top_k;
      bool has_limit = false;
      if (vsidp->limit_regu != nullptr)
	{
	  DB_VALUE *lv = nullptr;
	  if (fetch_peek_dbval (thread_p, vsidp->limit_regu, vd, nullptr, nullptr, nullptr, &lv) == NO_ERROR
	      && lv != nullptr && !DB_IS_NULL (lv))
	    {
	      has_limit = true;
	      switch (DB_VALUE_TYPE (lv))
		{
		case DB_TYPE_BIGINT:
		  k = static_cast<int> (std::max<DB_BIGINT> (0, std::min<DB_BIGINT> (db_get_bigint (lv), 100000)));
		  break;
		case DB_TYPE_INTEGER:
		  k = std::max<int> (0, std::min<int> (db_get_int (lv), 100000));
		  break;
		case DB_TYPE_SHORT:
		  k = std::max<int> (0, static_cast<int> (db_get_short (lv)));
		  break;
		case DB_TYPE_DOUBLE:
		  {
		    double d = db_get_double (lv);
		    k = (std::isfinite (d) && d > 0.0) ? static_cast<int> (std::min<double> (d, 100000.0)) : 0;
		    break;
		  }
		case DB_TYPE_FLOAT:
		  {
		    double d = static_cast<double> (db_get_float (lv));
		    k = (std::isfinite (d) && d > 0.0) ? static_cast<int> (std::min<double> (d, 100000.0)) : 0;
		    break;
		  }
		case DB_TYPE_NUMERIC:
		  {
		    DB_VALUE dv;
		    db_make_null (&dv);
		    if (tp_value_cast (lv, &dv, &tp_Double_domain, false) == DOMAIN_COMPATIBLE && !DB_IS_NULL (&dv))
		      {
			double d = db_get_double (&dv);
			k = (std::isfinite (d) && d > 0.0) ? static_cast<int> (std::min<double> (d, 100000.0)) : 0;
		      }
		    pr_clear_value (&dv);
		    break;
		  }
		default:
		  has_limit = false;
		  break;
		}
	    }
	}
      if (!has_limit && k <= 0)
	{
	  k = 10;
	}
      if (k < 0)
	{
	  k = 0;
	}
      if (k > 100000)
	{
	  k = 100000;
	}
      return k;
    }

    /* Decode query SPARSEVEC from VARBIT or text literal. */
    int
    decode_query_sparse_vector (const DB_VALUE *val, cubvector::sparse_vector &out_sv) noexcept
    {
      if (val == nullptr || DB_IS_NULL (val))
	{
	  return ER_VECTOR_INVALID_VALUE;
	}
      DB_TYPE t = DB_VALUE_TYPE (val);
      if (t == DB_TYPE_VARBIT || t == DB_TYPE_BIT)
	{
	  int bit_len = 0;
	  const char *bits = db_get_bit (val, &bit_len);
	  if (bits == nullptr || bit_len < 96 || (bit_len % 8) != 0)
	    {
	      return ER_VECTOR_INVALID_VALUE;
	    }
	  return decode_sparse_fp32 (reinterpret_cast<const uint8_t *> (bits),
				     static_cast<size_t> (bit_len / 8), out_sv);
	}
      if (TP_IS_CHAR_TYPE (t))
	{
	  const char *s = db_get_string (val);
	  int slen = db_get_string_size (val);
	  if (s == nullptr || slen <= 0)
	    {
	      return ER_VECTOR_INVALID_VALUE;
	    }
	  return parse_sparse_vector_text (s, static_cast<size_t> (slen), 0, out_sv);
	}
      return ER_VECTOR_INVALID_VALUE;
    }

    /* Read visible heap record into a reusable scratch buffer (never retains PEEK pointers). */
    SCAN_CODE
    fetch_visible_copy (THREAD_ENTRY *thread_p, const OID &inst_oid, OID &cls_oid,
			HEAP_SCANCACHE &scan_cache, std::vector<char> &out_buf, RECDES &out_recdes) noexcept
    {
      if (out_buf.size () < 4096)
	{
	  out_buf.resize (4096);
	}
      for (int attempt = 0; attempt < 6; ++attempt)
	{
	  out_recdes.data = out_buf.data ();
	  out_recdes.area_size = static_cast<int> (out_buf.size ());
	  out_recdes.length = 0;
	  out_recdes.type = REC_UNKNOWN;

	  SCAN_CODE sc = heap_get_visible_version (thread_p, &inst_oid, &cls_oid, &out_recdes, &scan_cache,
						   COPY, NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	  if (sc == S_SUCCESS)
	    {
	      return S_SUCCESS;
	    }
	  if (sc == S_DOESNT_FIT)
	    {
	      size_t cap = (out_recdes.length > 0) ? (static_cast<size_t> (out_recdes.length) + 128)
						   : (out_buf.size () * 4);
	      out_buf.resize (cap);
	      continue;
	    }
	  return sc;
	}
      return S_ERROR;
    }

    /* Zero-copy FP32 / FP16 distance helper for stored VECTOR VARBIT column values. */
    bool
    eval_exact_fp32_from_dbval (const DB_VALUE *val, uint16_t expected_dim,
				cubvector::distance_metric metric, const float *query_fp32,
				std::vector<float> &scratch_vec, double &out_dist) noexcept
    {
      if (val == nullptr || DB_IS_NULL (val))
	{
	  return false;
	}
      DB_TYPE t = DB_VALUE_TYPE (val);
      if (t == DB_TYPE_VARBIT || t == DB_TYPE_BIT)
	{
	  int bit_len = 0;
	  const char *ptr = db_get_bit (val, &bit_len);
	  if (ptr != nullptr && bit_len >= static_cast<int> (sizeof (vector_header) * 8u) && (bit_len % 8) == 0)
	    {
	      const size_t byte_len = static_cast<size_t> (bit_len / 8);
	      vector_header hdr;
	      std::memcpy (&hdr, ptr, sizeof (hdr));
	      if (hdr.dim == expected_dim)
		{
		  const char *payload = ptr + sizeof (vector_header);
		  if (hdr.etype == static_cast<uint8_t> (elem_type::FP32)
		      && byte_len == vector_fp32_byte_size (expected_dim))
		    {
		      if ((reinterpret_cast<uintptr_t> (payload) % alignof (float)) == 0)
			{
			  out_dist = compute_distance_fp32 (metric, reinterpret_cast<const float *> (payload),
							    query_fp32, expected_dim);
			  return true;
			}
		      scratch_vec.resize (expected_dim);
		      std::memcpy (scratch_vec.data (), payload, static_cast<size_t> (expected_dim) * sizeof (float));
		      out_dist = compute_distance_fp32 (metric, scratch_vec.data (), query_fp32, expected_dim);
		      return true;
		    }
		  if (hdr.etype == static_cast<uint8_t> (elem_type::FP16)
		      && byte_len == vector_fp16_byte_size (expected_dim))
		    {
		      if ((reinterpret_cast<uintptr_t> (payload) % alignof (uint16_t)) == 0)
			{
			  out_dist = static_cast<double> (
				       compute_distance_fp16_fp32 (metric, reinterpret_cast<const uint16_t *> (payload),
								   query_fp32, expected_dim));
			  return true;
			}
		    }
		}
	    }
	}
      if (decode_query_vector (val, expected_dim, scratch_vec) != NO_ERROR)
	{
	  return false;
	}
      out_dist = compute_distance_fp32 (metric, scratch_vec.data (), query_fp32, expected_dim);
      return true;
    }
  } /* anonymous namespace */
} /* namespace cubvector */

void
scan_vector_clear_runtime (VECTOR_SCAN_ID *vsidp)
{
  if (vsidp != nullptr && vsidp->runtime_ctx != nullptr)
    {
      delete static_cast<cubvector::VectorScanRuntime *> (vsidp->runtime_ctx);
      vsidp->runtime_ctx = nullptr;
    }
}

int
scan_open_vector_scan (THREAD_ENTRY *thread_p, SCAN_ID *scan_id,
		       bool mvcc_select_lock_needed, bool upddel_target_scan,
		       SCAN_OPERATION_TYPE scan_op_type, int fixed, int grouped,
		       QPROC_SINGLE_FETCH single_fetch, DB_VALUE *join_dbval,
		       val_list_node *val_list, val_descr *vd,
		       const VECTOR_SCAN_SPEC *vector_spec,
		       OID *cls_oid, HFID *hfid,
		       regu_variable_list_node *regu_list_pred, PRED_EXPR *pr,
		       regu_variable_list_node *regu_list_rest,
		       int num_attrs_pred, ATTR_ID *attrids_pred, HEAP_CACHE_ATTRINFO *cache_pred,
		       int num_attrs_rest, ATTR_ID *attrids_rest, HEAP_CACHE_ATTRINFO *cache_rest)
{
  VECTOR_SCAN_ID *vsidp = &scan_id->s.vsid;

  if (vector_spec == nullptr)
    {
      return ER_FAILED;
    }

  scan_id->type = S_VECTOR_SCAN;
  scan_id->status = S_OPENED;
  scan_id->position = S_BEFORE;
  scan_id->direction = S_FORWARD;
  scan_id->mvcc_select_lock_needed = mvcc_select_lock_needed;
  scan_id->upddel_target_scan = upddel_target_scan;
  scan_id->lock_ends_with_statement = false;
  scan_id->click_counter_scan = false;
  scan_id->scan_op_type = scan_op_type;
  scan_id->fixed = fixed;
  scan_id->cached_scan = false;
  scan_id->grouped = grouped;
  scan_id->qualified_block = true;
  scan_id->single_fetch = single_fetch;
  scan_id->single_fetched = false;
  scan_id->null_fetched = false;
  scan_id->qualification = QPROC_QUALIFIED;
  scan_id->join_dbval = join_dbval;
  scan_id->val_list = val_list;
  scan_id->vd = vd;

  std::memset (vsidp, 0, sizeof (VECTOR_SCAN_ID));
  OID_SET_NULL (&vsidp->curr_oid);
  COPY_OID (&vsidp->cls_oid, cls_oid);
  HFID_COPY (&vsidp->hfid, hfid);

  DB_TYPE single_node_type = DB_TYPE_NULL;
  vsidp->scan_pred.regu_list = regu_list_pred;
  vsidp->scan_pred.pred_expr = pr;
  vsidp->scan_pred.pr_eval_fnc = (pr != nullptr) ? eval_fnc (thread_p, pr, &single_node_type) : nullptr;

  vsidp->pred_attrs.num_attrs = num_attrs_pred;
  vsidp->pred_attrs.attr_ids = attrids_pred;
  vsidp->pred_attrs.attr_cache = cache_pred;

  vsidp->rest_regu_list = regu_list_rest;
  vsidp->rest_attrs.num_attrs = num_attrs_rest;
  vsidp->rest_attrs.attr_ids = attrids_rest;
  vsidp->rest_attrs.attr_cache = cache_rest;

  vsidp->caches_inited = false;
  vsidp->scancache_inited = false;

  vsidp->index_id = vector_spec->index_id;
  vsidp->vec_attr_id = vector_spec->vec_attr_id;
  vsidp->metric = vector_spec->metric;
  vsidp->ef_search = vector_spec->ef_search;
  vsidp->top_k = vector_spec->top_k;
  vsidp->query_vec_regu = vector_spec->query_vec_regu;
  vsidp->limit_regu = vector_spec->limit_regu;
  vsidp->runtime_ctx = nullptr;

  return NO_ERROR;
}

int
scan_start_vector_scan (THREAD_ENTRY *thread_p, SCAN_ID *scan_id)
{
  VECTOR_SCAN_ID *vsidp = &scan_id->s.vsid;

  try
    {
      scan_vector_clear_runtime (vsidp);

      auto *mgr = cubvector::VectorIndexManager::instance ();
      bool is_empty_parent = false;
      auto handle = (mgr != nullptr)
		    ? mgr->find_index_for_scan (thread_p, vsidp->index_id, vsidp->cls_oid, &is_empty_parent)
		    : nullptr;
      if (is_empty_parent || HFID_IS_NULL (&vsidp->hfid))
	{
	  /* Partitioned root class (before/after pruning leaves 0 rows) or empty partition with NULL HFID. */
	  scan_id->status = S_STARTED;
	  scan_id->position = S_BEFORE;
	  return NO_ERROR;
	}
      auto store_pin = (handle != nullptr) ? handle->get_store () : nullptr;

      /* 1. Evaluate query vector expression (supports literals, host params ?, VEC_FROM_TEXT(...)). */
      DB_VALUE *qval = nullptr;
      int err = fetch_peek_dbval (thread_p, vsidp->query_vec_regu, scan_id->vd, nullptr, nullptr, nullptr, &qval);
      if (err != NO_ERROR)
	{
	  return err;
	}

      const int top_k = cubvector::eval_top_k_limit (thread_p, vsidp, scan_id->vd);
      if (top_k == 0)
	{
	  scan_id->status = S_STARTED;
	  scan_id->position = S_BEFORE;
	  return NO_ERROR;
	}

      /* If a concurrent DROP VECTOR INDEX removed the index handle right after a reader picked up a
       * cached XASL S_VECTOR_SCAN plan, fall back transparently to an exact MVCC sequential Top-K scan
       * on the parent heap so live SELECT queries never fail with spurious index-missing errors. */
      if (handle == nullptr || store_pin == nullptr)
	{
	  std::vector<float> fb_qvec;
	  cubvector::sparse_vector fb_qsv;
	  bool fb_is_sparse = false;
	  err = cubvector::decode_query_vector (qval, 0, fb_qvec);
	  if (err != NO_ERROR)
	    {
	      if (cubvector::decode_query_sparse_vector (qval, fb_qsv) == NO_ERROR)
		{
		  fb_is_sparse = true;
		  err = NO_ERROR;
		}
	      else
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_INVALID_VALUE, 0);
		  return ER_VECTOR_INVALID_VALUE;
		}
	    }

	  if (!vsidp->scancache_inited)
	    {
	      err = heap_scancache_start (thread_p, &vsidp->scan_cache, &vsidp->hfid, &vsidp->cls_oid, true,
					  logtb_get_mvcc_snapshot (thread_p));
	      if (err != NO_ERROR)
		{
		  return err;
		}
	      vsidp->scancache_inited = true;
	    }
	  if (!vsidp->caches_inited)
	    {
	      bool pred_started = false;
	      if (vsidp->pred_attrs.attr_cache != nullptr)
		{
		  err = heap_attrinfo_start (thread_p, &vsidp->cls_oid, vsidp->pred_attrs.num_attrs,
					     vsidp->pred_attrs.attr_ids, vsidp->pred_attrs.attr_cache);
		  if (err != NO_ERROR)
		    {
		      return err;
		    }
		  pred_started = true;
		}
	      if (vsidp->rest_attrs.attr_cache != nullptr)
		{
		  err = heap_attrinfo_start (thread_p, &vsidp->cls_oid, vsidp->rest_attrs.num_attrs,
					     vsidp->rest_attrs.attr_ids, vsidp->rest_attrs.attr_cache);
		  if (err != NO_ERROR)
		    {
		      if (pred_started)
			{
			  heap_attrinfo_end (thread_p, vsidp->pred_attrs.attr_cache);
			}
		      return err;
		    }
		}
	      vsidp->caches_inited = true;
	    }

	  HEAP_CACHE_ATTRINFO vec_attr_info;
	  ATTR_ID vec_attrs[1] = { vsidp->vec_attr_id };
	  err = heap_attrinfo_start (thread_p, &vsidp->cls_oid, 1, vec_attrs, &vec_attr_info);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  struct FallbackAttrGuard
	  {
	    THREAD_ENTRY *tp;
	    HEAP_CACHE_ATTRINFO *info;
	    ~FallbackAttrGuard ()
	    {
	      heap_attrinfo_end (tp, info);
	    }
	  } fb_attr_guard { thread_p, &vec_attr_info };

	  const bool fb_has_filter = (vsidp->scan_pred.pred_expr != nullptr);
	  FILTER_INFO fb_filter = {
	    &vsidp->scan_pred, &vsidp->pred_attrs, nullptr, nullptr,
	    scan_id->val_list, scan_id->vd, &vsidp->cls_oid,
	    nullptr, nullptr, nullptr, 0, -1
	  };

	  auto fb_is_better = [] (const cubvector::VectorScanResultRow &a,
				  const cubvector::VectorScanResultRow &b) noexcept -> bool
	  {
	    if (a.exact_dist != b.exact_dist)
	      {
		return a.exact_dist < b.exact_dist;
	      }
	    if (a.oid.volid != b.oid.volid)
	      {
		return a.oid.volid < b.oid.volid;
	      }
	    if (a.oid.pageid != b.oid.pageid)
	      {
		return a.oid.pageid < b.oid.pageid;
	      }
	    return a.oid.slotid < b.oid.slotid;
	  };
	  auto fb_is_better_key = [] (double dist, const OID &oid,
				      const cubvector::VectorScanResultRow &b) noexcept -> bool
	  {
	    if (dist != b.exact_dist)
	      {
		return dist < b.exact_dist;
	      }
	    if (oid.volid != b.oid.volid)
	      {
		return oid.volid < b.oid.volid;
	      }
	    if (oid.pageid != b.oid.pageid)
	      {
		return oid.pageid < b.oid.pageid;
	      }
	    return oid.slotid < b.oid.slotid;
	  };

	  auto runtime = std::make_unique<cubvector::VectorScanRuntime> ();
	  const size_t top_k_sz = static_cast<size_t> (top_k);
	  runtime->results.reserve (top_k_sz);
	  bool fb_heapified = false;

	  const cubvector::distance_metric fb_metric = static_cast<cubvector::distance_metric> (vsidp->metric);
	  const uint16_t fb_dim = static_cast<uint16_t> (fb_qvec.size ());
	  std::vector<char> fb_rec_buf (8192);
	  std::vector<float> fb_row_scratch;
	  if (!fb_is_sparse)
	    {
	      fb_row_scratch.reserve (fb_dim);
	    }

	  OID cur_oid = OID_INITIALIZER;
	  RECDES recdes;
	  for (bool first = true; ; first = false)
	    {
	      SCAN_CODE sc = S_ERROR;
	      for (int attempt = 0; attempt < 6; ++attempt)
		{
		  recdes.data = fb_rec_buf.data ();
		  recdes.area_size = static_cast<int> (fb_rec_buf.size ());
		  recdes.length = 0;
		  recdes.type = REC_UNKNOWN;
		  sc = first
		       ? heap_first (thread_p, &vsidp->hfid, &vsidp->cls_oid, &cur_oid, &recdes,
				     &vsidp->scan_cache, COPY)
		       : heap_next (thread_p, &vsidp->hfid, &vsidp->cls_oid, &cur_oid, &recdes,
				    &vsidp->scan_cache, COPY, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		  if (sc == S_DOESNT_FIT)
		    {
		      size_t cap = (recdes.length < 0) ? (static_cast<size_t> (-recdes.length) + 256u)
						       : (fb_rec_buf.size () * 4u);
		      fb_rec_buf.resize (cap);
		      continue;
		    }
		  break;
		}
	      if (sc != S_SUCCESS)
		{
		  break;
		}

	      scan_id->scan_stats.read_rows++;
	      if (scan_id->partition_stats != nullptr)
		{
		  scan_id->partition_stats->read_rows++;
		}
	      if (fb_has_filter)
		{
		  DB_LOGICAL ev_res = eval_data_filter (thread_p, &cur_oid, &recdes, &vsidp->scan_cache, &fb_filter);
		  if (ev_res == V_ERROR)
		    {
		      return ER_FAILED;
		    }
		  if (ev_res != V_TRUE)
		    {
		      continue;
		    }
		}

	      if (heap_attrinfo_read_dbvalues (thread_p, &cur_oid, &recdes, &vec_attr_info) != NO_ERROR)
		{
		  er_clear ();
		  continue;
		}
	      DB_VALUE *v_col = heap_attrinfo_access (vsidp->vec_attr_id, &vec_attr_info);
	      double exact_d = 0.0;
	      if (!fb_is_sparse)
		{
		  if (!cubvector::eval_exact_fp32_from_dbval (v_col, fb_dim, fb_metric,
							      fb_qvec.data (), fb_row_scratch, exact_d))
		    {
		      continue;
		    }
		}
	      else
		{
		  cubvector::sparse_vector row_sv;
		  if (cubvector::decode_query_sparse_vector (v_col, row_sv) != NO_ERROR)
		    {
		      continue;
		    }
		  exact_d = cubvector::compute_sparse_distance (static_cast<uint8_t> (fb_metric), row_sv, fb_qsv);
		}

	      if (runtime->results.size () < top_k_sz)
		{
		  cubvector::VectorScanResultRow res_row;
		  res_row.exact_dist = exact_d;
		  COPY_OID (&res_row.oid, &cur_oid);
		  res_row.rec_bytes.assign (fb_rec_buf.data (), fb_rec_buf.data () + recdes.length);
		  res_row.rec_type = recdes.type;
		  runtime->results.push_back (std::move (res_row));
		}
	      else if (fb_is_better_key (exact_d, cur_oid, runtime->results.front ()))
		{
		  if (!fb_heapified)
		    {
		      std::make_heap (runtime->results.begin (), runtime->results.end (), fb_is_better);
		      fb_heapified = true;
		    }
		  std::pop_heap (runtime->results.begin (), runtime->results.end (), fb_is_better);
		  auto &slot = runtime->results.back ();
		  slot.exact_dist = exact_d;
		  COPY_OID (&slot.oid, &cur_oid);
		  slot.rec_bytes.assign (fb_rec_buf.data (), fb_rec_buf.data () + recdes.length);
		  slot.rec_type = recdes.type;
		  std::push_heap (runtime->results.begin (), runtime->results.end (), fb_is_better);
		}
	    }

	  std::sort (runtime->results.begin (), runtime->results.end (), fb_is_better);
	  vsidp->runtime_ctx = runtime.release ();
	  scan_id->status = S_STARTED;
	  scan_id->position = S_BEFORE;
	  return NO_ERROR;
	}

      /* SPARSE_INV exact inverted index search path */
      if (handle->is_sparse && handle->sparse_index != nullptr)
	{
	  cubvector::sparse_vector q_sv;
	  err = cubvector::decode_query_sparse_vector (qval, q_sv);
	  if (err != NO_ERROR)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_INVALID_VALUE, 0);
	      return err;
	    }

	  err = mgr->ensure_sparse_warmed (thread_p, handle);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }

	  if (!vsidp->scancache_inited)
	    {
	      err = heap_scancache_start (thread_p, &vsidp->scan_cache, &vsidp->hfid, &vsidp->cls_oid, true,
					  logtb_get_mvcc_snapshot (thread_p));
	      if (err != NO_ERROR)
		{
		  return err;
		}
	      vsidp->scancache_inited = true;
	    }
	  if (!vsidp->caches_inited)
	    {
	      bool pred_started = false;
	      if (vsidp->pred_attrs.attr_cache != nullptr)
		{
		  err = heap_attrinfo_start (thread_p, &vsidp->cls_oid, vsidp->pred_attrs.num_attrs,
					     vsidp->pred_attrs.attr_ids, vsidp->pred_attrs.attr_cache);
		  if (err != NO_ERROR)
		    {
		      return err;
		    }
		  pred_started = true;
		}
	      if (vsidp->rest_attrs.attr_cache != nullptr)
		{
		  err = heap_attrinfo_start (thread_p, &vsidp->cls_oid, vsidp->rest_attrs.num_attrs,
					     vsidp->rest_attrs.attr_ids, vsidp->rest_attrs.attr_cache);
		  if (err != NO_ERROR)
		    {
		      if (pred_started)
			{
			  heap_attrinfo_end (thread_p, vsidp->pred_attrs.attr_cache);
			}
		      return err;
		    }
		}
	      vsidp->caches_inited = true;
	    }

	  const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
	  std::unordered_set<uint64_t> tx_del;
	  std::unordered_map<uint64_t, cubvector::sparse_vector> tx_ins;
	  mgr->get_tx_sparse_overlay (tran_index, handle->index_id, tx_del, tx_ins);

	  const int sparse_max = std::max<int> (top_k, prm_get_integer_value (PRM_ID_VECTOR_MAX_SCAN_TUPLES));
	  int cand_limit = (vsidp->scan_pred.pred_expr != nullptr)
			   ? std::max (top_k * 16, 256)
			   : std::max (top_k * 2, 32);
	  FILTER_INFO data_filter = {
	    &vsidp->scan_pred, &vsidp->pred_attrs, nullptr, nullptr,
	    scan_id->val_list, scan_id->vd, &vsidp->cls_oid,
	    nullptr, nullptr, nullptr, 0, -1
	  };
	  auto runtime = std::make_unique<cubvector::VectorScanRuntime> ();
	  std::vector<char> rec_scratch (4096);
	  std::vector<std::pair<double, cubvector::vec_oid>> cands;

	  while (true)
	    {
	      runtime->results.clear ();
	      cands.clear ();
	      handle->sparse_index->search_top_k (q_sv, cand_limit,
						  tx_del.empty () ? nullptr : &tx_del,
						  tx_ins.empty () ? nullptr : &tx_ins,
						  cands);

	      for (const auto &c : cands)
		{
		  OID inst_oid;
		  inst_oid.volid = c.second.volid;
		  inst_oid.pageid = c.second.pageid;
		  inst_oid.slotid = c.second.slotid;

		  RECDES recdes;
		  SCAN_CODE sc = cubvector::fetch_visible_copy (thread_p, inst_oid, vsidp->cls_oid,
								vsidp->scan_cache, rec_scratch, recdes);
		  if (sc != S_SUCCESS)
		    {
		      continue;
		    }
		  scan_id->scan_stats.read_rows++;
		  if (scan_id->partition_stats != nullptr)
		    {
		      scan_id->partition_stats->read_rows++;
		    }
		  if (vsidp->scan_pred.pred_expr != nullptr)
		    {
		      DB_LOGICAL ev_res = eval_data_filter (thread_p, &inst_oid, &recdes, &vsidp->scan_cache,
							    &data_filter);
		      if (ev_res == V_ERROR)
			{
			  return ER_FAILED;
			}
		      if (ev_res != V_TRUE)
			{
			  continue;
			}
		    }
		  cubvector::VectorScanResultRow res_row;
		  res_row.exact_dist = c.first;
		  COPY_OID (&res_row.oid, &inst_oid);
		  res_row.rec_bytes.assign (rec_scratch.data (), rec_scratch.data () + recdes.length);
		  res_row.rec_type = recdes.type;
		  runtime->results.push_back (std::move (res_row));
		  if (static_cast<int> (runtime->results.size ()) >= top_k)
		    {
		      break;
		    }
		}

	      if (static_cast<int> (runtime->results.size ()) >= top_k
		  || static_cast<int> (cands.size ()) < cand_limit
		  || cand_limit >= sparse_max)
		{
		  break;
		}
	      cand_limit = (cand_limit > sparse_max / 4) ? sparse_max : (cand_limit * 4);
	    }

	  vsidp->runtime_ctx = runtime.release ();
	  scan_id->status = S_STARTED;
	  scan_id->position = S_BEFORE;
	  return NO_ERROR;
	}

      std::vector<float> query_vec;
      err = cubvector::decode_query_vector (qval, handle->dim, query_vec);
      if (err != NO_ERROR)
	{
	  if (err == ER_VECTOR_DIMENSION_MISMATCH)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_DIMENSION_MISMATCH, 2,
		      static_cast<int> (handle->dim), static_cast<int> (query_vec.size ()));
	    }
	  else
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_INVALID_VALUE, 0);
	    }
	  return err;
	}

      const int ef_search = std::max (top_k, (vsidp->ef_search > 0)
					     ? vsidp->ef_search
					     : prm_get_integer_value (PRM_ID_VECTOR_HNSW_EF_SEARCH));
      const int iter_mode = prm_get_integer_value (PRM_ID_VECTOR_ITERATIVE_SCAN);
      const int max_scan_tuples = prm_get_integer_value (PRM_ID_VECTOR_MAX_SCAN_TUPLES);

      /* 2. Start heap scan cache & attribute caches for MVCC visibility, residual WHERE & exact FP32 rerank. */
      if (!vsidp->scancache_inited)
	{
	  err = heap_scancache_start (thread_p, &vsidp->scan_cache, &vsidp->hfid, &vsidp->cls_oid, true,
				      logtb_get_mvcc_snapshot (thread_p));
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  vsidp->scancache_inited = true;
	}

      if (!vsidp->caches_inited)
	{
	  bool pred_started = false;
	  if (vsidp->pred_attrs.attr_cache != nullptr)
	    {
	      err = heap_attrinfo_start (thread_p, &vsidp->cls_oid, vsidp->pred_attrs.num_attrs,
					 vsidp->pred_attrs.attr_ids, vsidp->pred_attrs.attr_cache);
	      if (err != NO_ERROR)
		{
		  return err;
		}
	      pred_started = true;
	    }
	  if (vsidp->rest_attrs.attr_cache != nullptr)
	    {
	      err = heap_attrinfo_start (thread_p, &vsidp->cls_oid, vsidp->rest_attrs.num_attrs,
					 vsidp->rest_attrs.attr_ids, vsidp->rest_attrs.attr_cache);
	      if (err != NO_ERROR)
		{
		  if (pred_started)
		    {
		      heap_attrinfo_end (thread_p, vsidp->pred_attrs.attr_cache);
		    }
		  return err;
		}
	    }
	  vsidp->caches_inited = true;
	}

      const bool has_filter = (vsidp->scan_pred.pred_expr != nullptr);
      const uint8_t q = handle->quantization;
      const bool is_coarse_quant = (q == static_cast<uint8_t> (cubvector::elem_type::PQ8)
				    || q == static_cast<uint8_t> (cubvector::elem_type::BQ1));
      const bool is_int8 = (q == static_cast<uint8_t> (cubvector::elem_type::INT8));
      /* FP32 is already exact and FP16 has <= 1e-3 relative precision error, so skip expensive OOS FP32
       * heap fetches for FP32/FP16 and perform 2-stage exact FP32 reranking for INT8/PQ8/BQ1. */
      const bool need_exact_rerank = is_coarse_quant || is_int8;

      struct VecAttrInfoGuard
      {
	THREAD_ENTRY *tp = nullptr;
	HEAP_CACHE_ATTRINFO info;
	bool inited = false;
	~VecAttrInfoGuard ()
	{
	  if (inited)
	    {
	      heap_attrinfo_end (tp, &info);
	    }
	}
      } vec_attr_guard;
      vec_attr_guard.tp = thread_p;
      if (need_exact_rerank)
	{
	  ATTR_ID vec_attrs[1] = { vsidp->vec_attr_id };
	  err = heap_attrinfo_start (thread_p, &vsidp->cls_oid, 1, vec_attrs, &vec_attr_guard.info);
	  if (err != NO_ERROR)
	    {
	      return err;
	    }
	  vec_attr_guard.inited = true;
	}

      /* 3. Execute Stateful Iterative HNSW Scan (with uncommitted TxVectorDelta overlay!). */
      const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
      auto tx_delta = mgr->find_tx_delta (tran_index);

      auto runtime = std::make_unique<cubvector::VectorScanRuntime> ();

      /* OPT-4: Tighter INT8 oversample (top_k + clamp(top_k/5, 6, 16)) reduces random parent heap
       * fetches on 2-stage FP32 rerank while preserving Recall@10/100. */
      const size_t int8_oversample = static_cast<size_t> (top_k + std::min<int> (std::max<int> (6, top_k / 5), 16));
      const size_t rerank_target = is_coarse_quant
				   ? static_cast<size_t> (std::max<int> (top_k * 3,
									 std::min<int> (ef_search * 2,
											top_k * 4 + 64)))
				   : is_int8
				   ? ((ef_search < 40) ? std::min<size_t> (static_cast<size_t> (ef_search),
									   int8_oversample)
						       : int8_oversample)
				   : static_cast<size_t> (top_k);

      const int init_ef = std::max<int> (ef_search, static_cast<int> (rerank_target));
      const int effective_max_scan = std::max<int> (max_scan_tuples, init_ef);

      cubvector::hnsw_iter_state iter;
      FILTER_INFO data_filter = {
	&vsidp->scan_pred,
	&vsidp->pred_attrs,
	nullptr,
	nullptr,
	scan_id->val_list,
	scan_id->vd,
	&vsidp->cls_oid,
	nullptr,
	nullptr,
	nullptr,
	0,
	-1
      };

      std::unordered_set<uint64_t> seen_oids;
      std::vector<cubvector::hnsw_candidate> batch;
      std::vector<char> rec_scratch (4096);
      std::vector<float> row_vec_scratch;
      if (need_exact_rerank)
	{
	  row_vec_scratch.reserve (handle->dim);
	}

      auto is_better_row = [] (const cubvector::VectorScanResultRow &a,
			       const cubvector::VectorScanResultRow &b) noexcept -> bool
      {
	if (a.exact_dist != b.exact_dist)
	  {
	    return a.exact_dist < b.exact_dist;
	  }
	if (a.oid.volid != b.oid.volid)
	  {
	    return a.oid.volid < b.oid.volid;
	  }
	if (a.oid.pageid != b.oid.pageid)
	  {
	    return a.oid.pageid < b.oid.pageid;
	  }
	return a.oid.slotid < b.oid.slotid;
      };

      auto is_better_key = [] (double dist, const OID &oid,
			       const cubvector::VectorScanResultRow &b) noexcept -> bool
      {
	if (dist != b.exact_dist)
	  {
	    return dist < b.exact_dist;
	  }
	if (oid.volid != b.oid.volid)
	  {
	    return oid.volid < b.oid.volid;
	  }
	if (oid.pageid != b.oid.pageid)
	  {
	    return oid.pageid < b.oid.pageid;
	  }
	return oid.slotid < b.oid.slotid;
      };

      const size_t top_k_sz = static_cast<size_t> (top_k);
      const int max_swap_retries = 8;
      for (int swap_retry = 0; swap_retry < max_swap_retries; ++swap_retry)
	{
	  runtime->results.clear ();
	  seen_oids.clear ();
	  seen_oids.reserve (rerank_target * 2u);
	  runtime->results.reserve (top_k_sz);

	  /* OPT-4 / H-10: RAII lock-free non-rebuild reader guard.
	   * When rebuild_or_swap_active == 0, readers increment fast_readers and re-check
	   * rebuild_or_swap_active (Dekker seq_cst pair) to bypass 2 global lock_object(SCH_S_LOCK)
	   * calls per query. Whenever a REBUILD CONCURRENTLY or DROP INDEX is active (or pending
	   * commit/abort), readers automatically fall back to store_pin->acquire_read_lock(). */
	  struct FastReaderGuard
	  {
	    cubvector::VectorIndexHandle *h = nullptr;
	    ~FastReaderGuard () noexcept
	    {
	      if (h != nullptr)
		{
		  h->fast_readers.fetch_sub (1, std::memory_order_seq_cst);
		}
	    }
	  } fast_guard;

	  bool used_fast_path = false;
	  if (handle->rebuild_or_swap_active.load (std::memory_order_seq_cst) == 0)
	    {
	      handle->fast_readers.fetch_add (1, std::memory_order_seq_cst);
	      fast_guard.h = handle.get ();
	      if (handle->rebuild_or_swap_active.load (std::memory_order_seq_cst) == 0)
		{
		  store_pin = handle->get_store ();
		  if (store_pin == nullptr)
		    {
		      err = ER_FAILED;
		      break;
		    }
		  used_fast_path = true;
		}
	      else
		{
		  handle->fast_readers.fetch_sub (1, std::memory_order_seq_cst);
		  fast_guard.h = nullptr;
		}
	    }

	  if (!used_fast_path)
	    {
	      store_pin = handle->get_store ();
	      if (store_pin == nullptr)
		{
		  err = ER_FAILED;
		  break;
		}

	      /* Slow path during active REBUILD CONCURRENTLY / DROP / uncommitted swap:
	       * Acquire SCH_S_LOCK on store_pin's aux tables (meta -> graph) BEFORE touching any page. */
	      err = store_pin->acquire_read_lock (thread_p);
	      if (err != NO_ERROR)
		{
		  if (swap_retry + 1 < max_swap_retries && handle->get_store () != store_pin)
		    {
		      er_clear ();
		      continue;
		    }
		  return err;
		}
	      if (handle->get_store () != store_pin)
		{
		  continue;
		}
	    }

	  auto is_concurrent_swap_transient = [&]() noexcept -> bool
	  {
	    return (handle->get_store () != store_pin);
	  };

	  /* Phase 5-A: Lazy single-flight FlatGraphSnapshot warm-up on cold server restart or
	   * post-invalidation read (restores 0-lock CSR + 4-way SIMD speed automatically). */
	  if (used_fast_path && (tx_delta == nullptr || !tx_delta->has_changes_for (handle->index_id)))
	    {
	      cubvector::VectorGraphCache *vcache = cubvector::vector_graph_cache_get ();
	      if (vcache != nullptr && vcache->max_bytes () > 0
		  && vcache->get_snapshot (handle->index_id) == nullptr)
		{
		  mgr->try_warm_flat_snapshot (thread_p, handle, store_pin);
		}
	    }

	  err = iter.init (thread_p, store_pin.get (), cubvector::vector_graph_cache_get (), tx_delta.get (),
			   query_vec.data (), handle->dim, init_ef,
			   (iter_mode == 0) ? init_ef : effective_max_scan, has_filter);
	  if (err != NO_ERROR)
	    {
	      if (swap_retry + 1 < max_swap_retries && is_concurrent_swap_transient ())
		{
		  er_clear ();
		  if (swap_retry >= 1)
		    {
		      std::this_thread::sleep_for (std::chrono::milliseconds (2));
		    }
		  continue;
		}
	      return err;
	    }

	  int total_checked = 0;
	  int pass_idx = 0;
	  size_t accepted_count = 0;
	  bool heapified = false;
	  bool retry_after_swap = false;

	  while (!iter.is_exhausted () && total_checked < effective_max_scan)
	    {
	      const size_t remaining = (rerank_target > accepted_count)
				       ? (rerank_target - accepted_count) : 0u;
	      if (remaining == 0u)
		{
		  break;
		}
	      const int batch_size = (!has_filter && pass_idx == 0)
				     ? static_cast<int> (remaining)
				     : std::max<int> (32, static_cast<int> (remaining) * 2);
	      ++pass_idx;

	      batch.clear ();
	      int b_err = iter.advance (thread_p, batch_size, batch);
	      if (b_err != NO_ERROR)
		{
		  if (swap_retry + 1 < max_swap_retries && is_concurrent_swap_transient ())
		    {
		      er_clear ();
		      retry_after_swap = true;
		      break;
		    }
		  return b_err;
		}
	      if (batch.empty ())
		{
		  break;
		}

	      /* Sort candidate batch by physical (volid, pageid, slotid) when every candidate in
	       * the batch will be inspected so co-located heap records reuse the pinned page. */
	      if (!has_filter && batch.size () <= remaining && batch.size () > 1u)
		{
		  std::sort (batch.begin (), batch.end (),
			     [] (const cubvector::hnsw_candidate &a, const cubvector::hnsw_candidate &b)
			     {
			       if (a.row_oid.volid != b.row_oid.volid)
				 {
				   return a.row_oid.volid < b.row_oid.volid;
				 }
			       if (a.row_oid.pageid != b.row_oid.pageid)
				 {
				   return a.row_oid.pageid < b.row_oid.pageid;
				 }
			       return a.row_oid.slotid < b.row_oid.slotid;
			     });
		}

	      const auto metric_enum = static_cast<cubvector::distance_metric> (vsidp->metric);

	      for (const auto &cand : batch)
		{
		  ++total_checked;
		  uint64_t oid_u64 = cand.row_oid.pack_u64 ();
		  if (!seen_oids.insert (oid_u64).second)
		    {
		      continue;
		    }

		  OID inst_oid;
		  inst_oid.volid = cand.row_oid.volid;
		  inst_oid.pageid = cand.row_oid.pageid;
		  inst_oid.slotid = cand.row_oid.slotid;

		  RECDES recdes;
		  SCAN_CODE sc = cubvector::fetch_visible_copy (thread_p, inst_oid, vsidp->cls_oid,
								vsidp->scan_cache, rec_scratch, recdes);
		  if (sc != S_SUCCESS)
		    {
		      continue; /* Invisible under MVCC snapshot or deleted */
		    }

		  scan_id->scan_stats.read_rows++;
		  if (scan_id->partition_stats != nullptr)
		    {
		      scan_id->partition_stats->read_rows++;
		    }

		  /* Residual WHERE evaluation */
		  if (has_filter)
		    {
		      DB_LOGICAL ev_res = eval_data_filter (thread_p, &inst_oid, &recdes, &vsidp->scan_cache,
							    &data_filter);
		      if (ev_res == V_ERROR)
			{
			  return ER_FAILED;
			}
		      if (ev_res != V_TRUE)
			{
			  continue;
			}
		    }

		  double exact_d = static_cast<double> (cand.dist);
		  if (need_exact_rerank)
		    {
		      /* 2-Stage Exact FP32 SIMD Re-ranking (zero-copy when aligned). */
		      if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, &recdes, &vec_attr_guard.info) != NO_ERROR)
			{
			  er_clear ();
			  continue;
			}
		      DB_VALUE *v_col = heap_attrinfo_access (vsidp->vec_attr_id, &vec_attr_guard.info);
		      if (!cubvector::eval_exact_fp32_from_dbval (v_col, handle->dim, metric_enum,
								  query_vec.data (), row_vec_scratch, exact_d))
			{
			  continue;
			}
		    }

		  ++accepted_count;
		  /* OPT-4 / H-9: Bounded Top-K buffer reuse (keep safe COPY into rec_scratch,
		   * avoid rec_bytes malloc/copy for oversampled rows worse than current K-th best,
		   * and reuse worst slot's rec_bytes capacity in-place on replacement). */
		  if (runtime->results.size () < top_k_sz)
		    {
		      cubvector::VectorScanResultRow res_row;
		      res_row.exact_dist = exact_d;
		      COPY_OID (&res_row.oid, &inst_oid);
		      res_row.rec_bytes.assign (rec_scratch.data (), rec_scratch.data () + recdes.length);
		      res_row.rec_type = recdes.type;
		      runtime->results.push_back (std::move (res_row));
		      if (runtime->results.size () == top_k_sz && rerank_target > top_k_sz)
			{
			  std::make_heap (runtime->results.begin (), runtime->results.end (), is_better_row);
			  heapified = true;
			}
		    }
		  else if (is_better_key (exact_d, inst_oid, runtime->results.front ()))
		    {
		      if (!heapified)
			{
			  std::make_heap (runtime->results.begin (), runtime->results.end (), is_better_row);
			  heapified = true;
			}
		      std::pop_heap (runtime->results.begin (), runtime->results.end (), is_better_row);
		      auto &slot = runtime->results.back ();
		      slot.exact_dist = exact_d;
		      COPY_OID (&slot.oid, &inst_oid);
		      slot.rec_bytes.assign (rec_scratch.data (), rec_scratch.data () + recdes.length);
		      slot.rec_type = recdes.type;
		      std::push_heap (runtime->results.begin (), runtime->results.end (), is_better_row);
		    }

		  if (accepted_count >= rerank_target)
		    {
		      break;
		    }
		}

	      if (accepted_count >= rerank_target)
		{
		  break;
		}
	      if (iter_mode == 0)
		{
		  break; /* Non-iterative mode stops after initial ef_search batch */
		}
	    }

	  if (retry_after_swap)
	    {
	      if (swap_retry >= 1)
		{
		  std::this_thread::sleep_for (std::chrono::milliseconds (2));
		}
	      continue;
	    }

	  /* Sort verified Top-K candidates by exact distance ascending (tie-break by OID). */
	  std::sort (runtime->results.begin (), runtime->results.end (), is_better_row);
	  break;
	}

      if (err != NO_ERROR)
	{
	  return err;
	}

      vsidp->runtime_ctx = runtime.release ();
      scan_id->status = S_STARTED;
      scan_id->position = S_BEFORE;
      return NO_ERROR;
    }
  catch (...)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (cubvector::VectorScanRuntime));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
}

int
scan_reset_vector_scan (THREAD_ENTRY *thread_p, SCAN_ID *scan_id)
{
  VECTOR_SCAN_ID *vsidp = &scan_id->s.vsid;
  if (vsidp->runtime_ctx != nullptr)
    {
      static_cast<cubvector::VectorScanRuntime *> (vsidp->runtime_ctx)->cursor = 0;
    }
  scan_id->position = S_BEFORE;
  OID_SET_NULL (&vsidp->curr_oid);
  return NO_ERROR;
}

SCAN_CODE
scan_next_vector_scan (THREAD_ENTRY *thread_p, SCAN_ID *scan_id)
{
  VECTOR_SCAN_ID *vsidp = &scan_id->s.vsid;
  auto *runtime = static_cast<cubvector::VectorScanRuntime *> (vsidp->runtime_ctx);

  if (runtime == nullptr || runtime->cursor >= runtime->results.size ())
    {
      scan_id->position = S_AFTER;
      return S_END;
    }

  auto &row = runtime->results[runtime->cursor++];
  COPY_OID (&vsidp->curr_oid, &row.oid);
  scan_id->position = S_ON;

  RECDES recdes;
  recdes.data = row.rec_bytes.data ();
  recdes.area_size = static_cast<int> (row.rec_bytes.size ());
  recdes.length = static_cast<int> (row.rec_bytes.size ());
  recdes.type = row.rec_type;

  /* Populate predicate attrs if referenced in SELECT/ORDER BY output list. */
  if (vsidp->scan_pred.regu_list != nullptr && vsidp->pred_attrs.attr_cache != nullptr)
    {
      if (heap_attrinfo_read_dbvalues (thread_p, &vsidp->curr_oid, &recdes, vsidp->pred_attrs.attr_cache) != NO_ERROR)
	{
	  return S_ERROR;
	}
      if (scan_id->val_list != nullptr)
	{
	  if (fetch_val_list (thread_p, vsidp->scan_pred.regu_list, scan_id->vd, &vsidp->cls_oid,
			      &vsidp->curr_oid, nullptr, PEEK) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}
    }

  /* Populate remaining output attrs (rest_regu_list). */
  if (vsidp->rest_regu_list != nullptr && vsidp->rest_attrs.attr_cache != nullptr)
    {
      if (heap_attrinfo_read_dbvalues (thread_p, &vsidp->curr_oid, &recdes, vsidp->rest_attrs.attr_cache) != NO_ERROR)
	{
	  return S_ERROR;
	}
      if (scan_id->val_list != nullptr)
	{
	  if (fetch_val_list (thread_p, vsidp->rest_regu_list, scan_id->vd, &vsidp->cls_oid,
			      &vsidp->curr_oid, nullptr, PEEK) != NO_ERROR)
	    {
	      return S_ERROR;
	    }
	}
    }

  scan_id->scan_stats.qualified_rows++;
  return S_SUCCESS;
}

void
scan_end_vector_scan (THREAD_ENTRY *thread_p, SCAN_ID *scan_id)
{
  VECTOR_SCAN_ID *vsidp = &scan_id->s.vsid;
  scan_vector_clear_runtime (vsidp);

  if (vsidp->scancache_inited)
    {
      heap_scancache_end (thread_p, &vsidp->scan_cache);
      vsidp->scancache_inited = false;
    }
  if (vsidp->caches_inited)
    {
      if (vsidp->pred_attrs.attr_cache != nullptr)
	{
	  heap_attrinfo_end (thread_p, vsidp->pred_attrs.attr_cache);
	}
      if (vsidp->rest_attrs.attr_cache != nullptr)
	{
	  heap_attrinfo_end (thread_p, vsidp->rest_attrs.attr_cache);
	}
      vsidp->caches_inited = false;
    }
  scan_id->status = S_ENDED;
}

void
scan_close_vector_scan (THREAD_ENTRY *thread_p, SCAN_ID *scan_id)
{
  scan_end_vector_scan (thread_p, scan_id);
  scan_id->status = S_CLOSED;
}
