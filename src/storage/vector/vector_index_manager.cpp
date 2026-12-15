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
 * vector_index_manager.cpp - Server-side Vector Index Registry, Bulk Build,
 *                            TxVectorDelta Lifecycle & DML/HA Hooks
 */

#include "vector_index_manager.hpp"

#include "aux_table_vector_store.hpp"
#include "direct_page_vector_store.hpp"
#include "dbtype.h"
#include "error_code.h"
#include "error_manager.h"
#include "heap_file.h"
#include "hnsw_engine.hpp"
#include "log_impl.h"
#include "log_manager.h"
#include "oid.h"
#include "lock_manager.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "vector_graph_cache.hpp"
#include "vector_type.hpp"
#include "xasl_cache.h"
#include "xserver_interface.h"

#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <exception>
#include <thread>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{
  namespace
  {
    VectorIndexManager *g_manager = nullptr;

    inline vec_oid
    to_vec_oid (const OID &oid) noexcept
    {
      vec_oid v;
      v.volid = oid.volid;
      v.pageid = oid.pageid;
      v.slotid = oid.slotid;
      return v;
    }

    enum class VecDecodeStatus
    {
      OK,
      NULL_VAL,
      DIM_MISMATCH,
      INVALID
    };

    /* Decode a VECTOR DB_VALUE (FP32 / FP16 / INT8 / BQ1 VARBIT) into FP32 floats. */
    bool
    decode_vector_dbval (const DB_VALUE *val, uint16_t expected_dim, std::vector<float> &out_vec,
			 VecDecodeStatus *out_status = nullptr, uint16_t *out_actual_dim = nullptr) noexcept
    {
      if (out_status != nullptr)
	{
	  *out_status = VecDecodeStatus::OK;
	}
      if (out_actual_dim != nullptr)
	{
	  *out_actual_dim = 0;
	}
      if (val == nullptr || DB_IS_NULL (val))
	{
	  if (out_status != nullptr)
	    {
	      *out_status = VecDecodeStatus::NULL_VAL;
	    }
	  return false;
	}
      DB_TYPE t = DB_VALUE_TYPE (val);
      if (t != DB_TYPE_VARBIT && t != DB_TYPE_BIT)
	{
	  if (out_status != nullptr)
	    {
	      *out_status = VecDecodeStatus::INVALID;
	    }
	  return false;
	}
      int bit_len = 0;
      const char *ptr = db_get_bit (val, &bit_len);
      if (ptr == nullptr || bit_len <= 0 || (bit_len % 8) != 0)
	{
	  if (out_status != nullptr)
	    {
	      *out_status = VecDecodeStatus::INVALID;
	    }
	  return false;
	}

      if (decode_dense_to_fp32 (reinterpret_cast<const uint8_t *> (ptr),
				static_cast<size_t> (bit_len / 8), out_vec) != NO_ERROR)
	{
	  if (out_status != nullptr)
	    {
	      *out_status = VecDecodeStatus::INVALID;
	    }
	  return false;
	}
      if (expected_dim > 0 && out_vec.size () != static_cast<size_t> (expected_dim))
	{
	  if (out_actual_dim != nullptr)
	    {
	      *out_actual_dim = static_cast<uint16_t> (out_vec.size ());
	    }
	  if (out_status != nullptr)
	    {
	      *out_status = VecDecodeStatus::DIM_MISMATCH;
	    }
	  return false;
	}
      return true;
    }

    /* Extract vector attribute from a heap RECDES. */
    bool
    extract_vector_from_recdes (cubthread::entry *thread_p, const OID &class_oid, const OID &inst_oid,
				ATTR_ID attr_id, uint16_t expected_dim, RECDES *recdes,
				std::vector<float> &out_vec, VecDecodeStatus *out_status = nullptr,
				uint16_t *out_actual_dim = nullptr) noexcept
    {
      if (out_status != nullptr)
	{
	  *out_status = VecDecodeStatus::NULL_VAL;
	}
      if (out_actual_dim != nullptr)
	{
	  *out_actual_dim = 0;
	}
      if (recdes == nullptr || recdes->data == nullptr || recdes->length <= 0)
	{
	  return false;
	}

      HEAP_CACHE_ATTRINFO attr_info;
      ATTR_ID attrs[1] = { attr_id };
      if (heap_attrinfo_start (thread_p, &class_oid, 1, attrs, &attr_info) != NO_ERROR)
	{
	  return false;
	}

      bool ok = false;
      if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, recdes, &attr_info) == NO_ERROR)
	{
	  DB_VALUE *v = heap_attrinfo_access (attr_id, &attr_info);
	  ok = decode_vector_dbval (v, expected_dim, out_vec, out_status, out_actual_dim);
	}

      heap_attrinfo_end (thread_p, &attr_info);
      return ok;
    }

    std::string
    dbval_to_string (const DB_VALUE *v)
    {
      if (v == nullptr || DB_IS_NULL (v))
	{
	  return {};
	}
      const char *s = db_get_string (v);
      int len = db_get_string_size (v);
      if (s == nullptr || len <= 0)
	{
	  return {};
	}
      return std::string (s, static_cast<size_t> (len));
    }

    int64_t
    dbval_to_int64 (const DB_VALUE *v, int64_t def = 0)
    {
      if (v == nullptr || DB_IS_NULL (v))
	{
	  return def;
	}
      switch (DB_VALUE_TYPE (v))
	{
	case DB_TYPE_BIGINT:
	  return db_get_bigint (v);
	case DB_TYPE_INTEGER:
	  return db_get_int (v);
	case DB_TYPE_SHORT:
	  return db_get_short (v);
	default:
	  return def;
	}
    }

    bool
    decode_sparse_dbval (const DB_VALUE *v, sparse_vector &out_sv) noexcept
    {
      if (v == nullptr || DB_IS_NULL (v))
	{
	  return false;
	}
      DB_TYPE t = DB_VALUE_TYPE (v);
      if (t != DB_TYPE_VARBIT && t != DB_TYPE_BIT)
	{
	  return false;
	}
      int bit_len = 0;
      const char *bits = db_get_bit (v, &bit_len);
      if (bits == nullptr || bit_len < 96 || (bit_len % 8) != 0)
	{
	  return false;
	}
      return decode_sparse_fp32 (reinterpret_cast<const uint8_t *> (bits),
				 static_cast<size_t> (bit_len / 8), out_sv) == NO_ERROR;
    }

    bool
    extract_sparse_from_recdes (cubthread::entry *thread_p, const OID &class_oid,
				const OID &inst_oid, ATTR_ID attr_id,
				RECDES *recdes, sparse_vector &out_sv) noexcept
    {
      if (recdes == nullptr || recdes->data == nullptr || recdes->length <= 0)
	{
	  return false;
	}
      HEAP_CACHE_ATTRINFO attr_info;
      ATTR_ID attrs[1] = { attr_id };
      if (heap_attrinfo_start (thread_p, &class_oid, 1, attrs, &attr_info) != NO_ERROR)
	{
	  return false;
	}
      bool ok = false;
      if (heap_attrinfo_read_dbvalues (thread_p, &inst_oid, recdes, &attr_info) == NO_ERROR)
	{
	  DB_VALUE *v = heap_attrinfo_access (attr_id, &attr_info);
	  ok = decode_sparse_dbval (v, out_sv);
	}
      heap_attrinfo_end (thread_p, &attr_info);
      return ok;
    }

    struct ExtCatalogRow
    {
      int index_type = 0;
      uint64_t parent_index_id = 0;
      bool is_partition_parent = false;
      std::string filter_sql;
      std::string filter_spec_json;
      std::string ext_options_json;
    };

    void
    load_ext_catalog_map (cubthread::entry *thread_p,
			  std::unordered_map<uint64_t, ExtCatalogRow> &out_map) noexcept
    {
      if (thread_p == nullptr)
	{
	  return;
	}
      try
	{
	  OID ext_oid = OID_INITIALIZER;
	  LC_FIND_CLASSNAME res = xlocator_find_class_oid (thread_p, "dba._cub_vector_index_ext", &ext_oid, IS_LOCK);
	  if (res != LC_CLASSNAME_EXIST || OID_ISNULL (&ext_oid))
	    {
	      res = xlocator_find_class_oid (thread_p, "_cub_vector_index_ext", &ext_oid, IS_LOCK);
	    }
	  if (res != LC_CLASSNAME_EXIST || OID_ISNULL (&ext_oid))
	    {
	      return;
	    }
	  HFID ext_hfid = HFID_INITIALIZER;
	  bool found_ext = false;
	  if (heap_get_class_info (thread_p, &ext_oid, &ext_hfid, nullptr, &found_ext) != NO_ERROR
	      || !found_ext || HFID_IS_NULL (&ext_hfid))
	    {
	      return;
	    }
	  HEAP_SCANCACHE scan_cache;
	  if (heap_scancache_start (thread_p, &scan_cache, &ext_hfid, &ext_oid, true,
				    logtb_get_mvcc_snapshot (thread_p)) != NO_ERROR)
	    {
	      return;
	    }
	  HEAP_CACHE_ATTRINFO attr_info;
	  if (heap_attrinfo_start (thread_p, &ext_oid, -1, nullptr, &attr_info) != NO_ERROR)
	    {
	      heap_scancache_end (thread_p, &scan_cache);
	      return;
	    }
	  std::vector<char> rec_buf (12288);
	  RECDES recdes;
	  OID cur_oid = OID_INITIALIZER;
	  for (bool first = true; ; first = false)
	    {
	      SCAN_CODE sc = S_ERROR;
	      for (int attempt = 0; attempt < 4; ++attempt)
		{
		  recdes.data = rec_buf.data ();
		  recdes.area_size = static_cast<int> (rec_buf.size ());
		  recdes.length = 0;
		  sc = first
		       ? heap_first (thread_p, &ext_hfid, &ext_oid, &cur_oid, &recdes, &scan_cache, COPY)
		       : heap_next (thread_p, &ext_hfid, &ext_oid, &cur_oid, &recdes, &scan_cache, COPY,
				    HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		  if (sc == S_DOESNT_FIT)
		    {
		      rec_buf.resize (rec_buf.size () * 4);
		      continue;
		    }
		  break;
		}
	      if (sc != S_SUCCESS)
		{
		  break;
		}
	      if (heap_attrinfo_read_dbvalues (thread_p, &cur_oid, &recdes, &attr_info) != NO_ERROR)
		{
		  continue;
		}
	      ATTR_ID col_ids[7];
	      for (int k = 0; k < 7; ++k)
		{
		  col_ids[k] = k;
		}
	      if (attr_info.last_classrepr != nullptr)
		{
		  OR_CLASSREP *crepr = attr_info.last_classrepr;
		  for (int k = 0; k < crepr->n_attributes; ++k)
		    {
		      int ord = crepr->attributes[k].def_order;
		      if (ord >= 0 && ord < 7)
			{
			  col_ids[ord] = crepr->attributes[k].id;
			}
		    }
		}
	      uint64_t idx_id = static_cast<uint64_t> (dbval_to_int64 (heap_attrinfo_access (col_ids[0], &attr_info)));
	      ExtCatalogRow row;
	      row.index_type = static_cast<int> (dbval_to_int64 (heap_attrinfo_access (col_ids[1], &attr_info)));
	      row.parent_index_id = static_cast<uint64_t> (dbval_to_int64 (heap_attrinfo_access (col_ids[2], &attr_info)));
	      row.is_partition_parent = (dbval_to_int64 (heap_attrinfo_access (col_ids[3], &attr_info)) != 0);
	      row.filter_sql = dbval_to_string (heap_attrinfo_access (col_ids[4], &attr_info));
	      row.filter_spec_json = dbval_to_string (heap_attrinfo_access (col_ids[5], &attr_info));
	      row.ext_options_json = dbval_to_string (heap_attrinfo_access (col_ids[6], &attr_info));
	      out_map[idx_id] = std::move (row);
	    }
	  heap_attrinfo_end (thread_p, &attr_info);
	  heap_scancache_end (thread_p, &scan_cache);
	}
      catch (...)
	{
	}
    }

    int
    parse_parallel_option (const std::string &ext_json) noexcept
    {
      if (ext_json.empty ())
	{
	  return 0;
	}
      size_t pos = ext_json.find ("\"parallel\"");
      if (pos == std::string::npos)
	{
	  return 0;
	}
      pos = ext_json.find (':', pos);
      if (pos == std::string::npos)
	{
	  return 0;
	}
      ++pos;
      while (pos < ext_json.size () && (ext_json[pos] == ' ' || ext_json[pos] == '\t'))
	{
	  ++pos;
	}
      int v = std::atoi (ext_json.c_str () + pos);
      return (v >= 1 && v <= 64) ? v : 0;
    }

    const char *
    rebuild_phase_to_str (int p) noexcept
    {
      switch (p)
	{
	case 1:
	  return "SNAPSHOT";
	case 2:
	  return "CATCHUP";
	case 3:
	  return "SWAP";
	default:
	  return "IDLE";
	}
    }

    void
    apply_ext_row_to_handle (VectorIndexHandle &h, const ExtCatalogRow &ext) noexcept
    {
      h.parent_index_id = ext.parent_index_id;
      h.is_partition_parent = ext.is_partition_parent;
      h.filter_sql = ext.filter_sql;
      h.filter_spec_json = ext.filter_spec_json;
      h.ext_options_json = ext.ext_options_json;
      h.parallel_threads = parse_parallel_option (ext.ext_options_json);
      if (!ext.filter_spec_json.empty ())
	{
	  h.filter_expr = VectorFilterExpr::parse_json (ext.filter_spec_json);
	  h.is_partial = (h.filter_expr != nullptr && h.filter_expr->valid ());
	}
    }

    std::string
    escape_json_str (const std::string &in)
    {
      std::string out;
      out.reserve (in.size () + 8);
      for (char c : in)
	{
	  if (c == '"')
	    {
	      out += "\\\"";
	    }
	  else if (c == '\\')
	    {
	      out += "\\\\";
	    }
	  else if (c == '\n')
	    {
	      out += "\\n";
	    }
	  else if (c == '\r')
	    {
	      out += "\\r";
	    }
	  else if (c == '\t')
	    {
	      out += "\\t";
	    }
	  else
	    {
	      out.push_back (c);
	    }
	}
      return out;
    }

  } /* anonymous namespace */

  VectorIndexManager *
  VectorIndexManager::instance () noexcept
  {
    return g_manager;
  }

  int
  VectorIndexManager::init () noexcept
  {
    try
      {
	if (g_manager == nullptr)
	  {
	    g_manager = new VectorIndexManager ();
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  void
  VectorIndexManager::finalize () noexcept
  {
    if (g_manager != nullptr)
      {
	delete g_manager;
	g_manager = nullptr;
      }
  }

  void
  VectorIndexManager::register_handle_locked (std::shared_ptr<VectorIndexHandle> handle)
  {
    const uint64_t cls_key = pack_oid (handle->class_oid);

    /* Replace any existing handle with the same name or id, cleaning stale aux OID mappings. */
    auto &vec = by_class_[cls_key];
    for (const auto &h : vec)
      {
	if (h->index_id == handle->index_id || h->index_name == handle->index_name)
	  {
	    if (!OID_ISNULL (&h->meta_cls_oid))
	      {
		aux_oid_to_ref_.erase (pack_oid (h->meta_cls_oid));
	      }
	    if (!OID_ISNULL (&h->vec_cls_oid))
	      {
		aux_oid_to_ref_.erase (pack_oid (h->vec_cls_oid));
	      }
	    if (!OID_ISNULL (&h->graph_cls_oid))
	      {
		aux_oid_to_ref_.erase (pack_oid (h->graph_cls_oid));
	      }
	  }
      }
    vec.erase (std::remove_if (vec.begin (), vec.end (),
			       [&] (const std::shared_ptr<VectorIndexHandle> &h)
			       {
				 return h->index_id == handle->index_id || h->index_name == handle->index_name;
			       }),
	       vec.end ());
    vec.push_back (handle);

    by_id_[handle->index_id] = handle;
    by_name_[handle->index_name] = handle;

    if (!OID_ISNULL (&handle->meta_cls_oid))
      {
	aux_oid_to_ref_[pack_oid (handle->meta_cls_oid)] = AuxTableRef { handle->index_id, AuxTableKind::META };
      }
    if (!OID_ISNULL (&handle->vec_cls_oid))
      {
	aux_oid_to_ref_[pack_oid (handle->vec_cls_oid)] = AuxTableRef { handle->index_id, AuxTableKind::VEC };
      }
    if (!OID_ISNULL (&handle->graph_cls_oid))
      {
	aux_oid_to_ref_[pack_oid (handle->graph_cls_oid)] = AuxTableRef { handle->index_id, AuxTableKind::GRAPH };
      }
    has_any_index_.store (true, std::memory_order_release);
  }

  void
  VectorIndexManager::ensure_catalog_loaded (cubthread::entry *thread_p) noexcept
  {
    /* TT_LOADDB workers only hold BU_LOCK on the loaded class and must never acquire IS_LOCK on catalog tables. */
    if (catalog_loaded_.load (std::memory_order_acquire) || thread_p == nullptr || thread_p->type == TT_LOADDB)
      {
	return;
      }
    thread_local bool tls_loading_catalog = false;
    if (tls_loading_catalog)
      {
	return;
      }

    try
      {
	std::lock_guard<std::mutex> load_guard (catalog_load_mu_);
	if (catalog_loaded_.load (std::memory_order_acquire))
	  {
	    return;
	  }

	struct LoadingGuard
	{
	  bool &flag;
	  LoadingGuard (bool &f) : flag (f) { flag = true; }
	  ~LoadingGuard () { flag = false; }
	} lg (tls_loading_catalog);

	OID cat_oid = OID_INITIALIZER;
	LC_FIND_CLASSNAME res = xlocator_find_class_oid (thread_p, "dba._cub_vector_indexes", &cat_oid, IS_LOCK);
	if (res != LC_CLASSNAME_EXIST || OID_ISNULL (&cat_oid))
	  {
	    res = xlocator_find_class_oid (thread_p, "_cub_vector_indexes", &cat_oid, IS_LOCK);
	  }
	if (res != LC_CLASSNAME_EXIST || OID_ISNULL (&cat_oid))
	  {
	    catalog_loaded_.store (true, std::memory_order_release);
	    return;
	  }

	HFID cat_hfid = HFID_INITIALIZER;
	bool found_cat = false;
	if (heap_get_class_info (thread_p, &cat_oid, &cat_hfid, nullptr, &found_cat) != NO_ERROR || !found_cat
	    || HFID_IS_NULL (&cat_hfid))
	  {
	    return;
	  }

	HEAP_SCANCACHE scan_cache;
	if (heap_scancache_start (thread_p, &scan_cache, &cat_hfid, &cat_oid, true,
				  logtb_get_mvcc_snapshot (thread_p)) != NO_ERROR)
	  {
	    return;
	  }

	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cat_oid, -1, nullptr, &attr_info) != NO_ERROR)
	  {
	    heap_scancache_end (thread_p, &scan_cache);
	    return;
	  }

	std::unordered_map<uint64_t, ExtCatalogRow> ext_map;
	load_ext_catalog_map (thread_p, ext_map);

	std::vector<char> rec_buf (4096);
	RECDES recdes;
	OID cur_oid = OID_INITIALIZER;

	/* Catalog columns (in CREATE TABLE order):
	 * 0: index_id BIGINT
	 * 1: index_name VARCHAR
	 * 2: class_name VARCHAR
	 * 3: col_name VARCHAR
	 * 4: class_volid SMALLINT
	 * 5: class_pageid INT
	 * 6: class_slotid SMALLINT
	 * 7: attr_id INT
	 * 8: dim INT
	 * 9: metric INT
	 * 10: m INT
	 * 11: ef_construction INT
	 * 12: quantization INT
	 * 13: meta_table VARCHAR
	 * 14: graph_table VARCHAR
	 */
	for (bool first = true; ; first = false)
	  {
	    recdes.data = rec_buf.data ();
	    recdes.area_size = static_cast<int> (rec_buf.size ());
	    recdes.length = 0;

	    SCAN_CODE sc = first
			   ? heap_first (thread_p, &cat_hfid, &cat_oid, &cur_oid, &recdes, &scan_cache, COPY)
			   : heap_next (thread_p, &cat_hfid, &cat_oid, &cur_oid, &recdes, &scan_cache, COPY,
					HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	    if (sc != S_SUCCESS)
	      {
		break;
	      }

	    if (heap_attrinfo_read_dbvalues (thread_p, &cur_oid, &recdes, &attr_info) != NO_ERROR)
	      {
		continue;
	      }

	    /* Map SQL column def_order (0..14) to real CUBRID ATTR_ID. */
	    ATTR_ID col_ids[15];
	    for (int k = 0; k < 15; ++k)
	      {
		col_ids[k] = k;
	      }
	    if (attr_info.last_classrepr != nullptr)
	      {
		OR_CLASSREP *crepr = attr_info.last_classrepr;
		for (int k = 0; k < crepr->n_attributes; ++k)
		  {
		    int ord = crepr->attributes[k].def_order;
		    if (ord >= 0 && ord < 15)
		      {
			col_ids[ord] = crepr->attributes[k].id;
		      }
		  }
	      }

	    auto h = std::make_shared<VectorIndexHandle> ();
	    h->index_id = static_cast<uint64_t> (dbval_to_int64 (heap_attrinfo_access (col_ids[0], &attr_info)));
	    h->index_name = dbval_to_string (heap_attrinfo_access (col_ids[1], &attr_info));
	    h->class_name = dbval_to_string (heap_attrinfo_access (col_ids[2], &attr_info));
	    h->col_name = dbval_to_string (heap_attrinfo_access (col_ids[3], &attr_info));
	    h->class_oid.volid = static_cast<VOLID> (dbval_to_int64 (heap_attrinfo_access (col_ids[4], &attr_info)));
	    h->class_oid.pageid = static_cast<PAGEID> (dbval_to_int64 (heap_attrinfo_access (col_ids[5], &attr_info)));
	    h->class_oid.slotid = static_cast<PGSLOTID> (dbval_to_int64 (heap_attrinfo_access (col_ids[6], &attr_info)));
	    h->attr_id = static_cast<ATTR_ID> (dbval_to_int64 (heap_attrinfo_access (col_ids[7], &attr_info)));
	    h->dim = static_cast<uint16_t> (dbval_to_int64 (heap_attrinfo_access (col_ids[8], &attr_info)));
	    h->metric = static_cast<distance_metric> (dbval_to_int64 (heap_attrinfo_access (col_ids[9], &attr_info)));
	    h->m = static_cast<uint16_t> (dbval_to_int64 (heap_attrinfo_access (col_ids[10], &attr_info), 16));
	    h->ef_construction = static_cast<uint16_t> (dbval_to_int64 (heap_attrinfo_access (col_ids[11], &attr_info), 64));
	    const int packed_q = static_cast<int> (dbval_to_int64 (heap_attrinfo_access (col_ids[12], &attr_info)));
	    h->quantization = static_cast<uint8_t> (packed_q & 0xFF);
	    const uint8_t sv = static_cast<uint8_t> ((packed_q >> 8) & 0xFF);
	    h->storage_version = (sv == VECTOR_STORAGE_VER_DIRECT_PAGE)
				 ? VECTOR_STORAGE_VER_DIRECT_PAGE : VECTOR_STORAGE_VER_AUX_TABLE;
	    h->is_sparse = (h->quantization == static_cast<uint8_t> (elem_type::SPARSE_FP32));
	    h->sparse_max_dim.store (h->is_sparse ? static_cast<uint32_t> (h->dim) : 0u, std::memory_order_relaxed);
	    h->meta_table = dbval_to_string (heap_attrinfo_access (col_ids[13], &attr_info));
	    h->graph_table = dbval_to_string (heap_attrinfo_access (col_ids[14], &attr_info));

	    auto ext_it = ext_map.find (h->index_id);
	    if (ext_it != ext_map.end ())
	      {
		apply_ext_row_to_handle (*h, ext_it->second);
	      }
	    if (h->is_partition_parent || h->meta_table.empty ())
	      {
		h->is_partition_parent = true;
		std::unique_lock<std::shared_mutex> reg_lock (reg_mu_);
		register_handle_locked (std::move (h));
		continue;
	      }

	    aux_table_handles aux;
	    if (AuxTableVectorStore::resolve_handles (thread_p, h->index_id, h->meta_table.c_str (),
						      h->graph_table.c_str (), aux) != NO_ERROR)
	      {
		continue;
	      }

	    COPY_OID (&h->meta_cls_oid, &aux.meta_cls_oid);
	    COPY_OID (&h->vec_cls_oid, &aux.vec_cls_oid);
	    COPY_OID (&h->graph_cls_oid, &aux.graph_cls_oid);
	    if (h->is_sparse)
	      {
		h->sparse_index = std::make_unique<SparseInvertedIndex> (
		  h->sparse_max_dim.load (std::memory_order_relaxed), h->metric);
		h->sparse_warmed.store (false, std::memory_order_release);
		h->set_store (std::make_shared<AuxTableVectorStore> (aux));
	      }
	    else if (h->storage_version == VECTOR_STORAGE_VER_DIRECT_PAGE)
	      {
		h->set_store (std::make_shared<DirectPageVectorStore> (aux));
	      }
	    else
	      {
		h->set_store (std::make_shared<AuxTableVectorStore> (aux));
	      }

	    std::unique_lock<std::shared_mutex> reg_lock (reg_mu_);
	    register_handle_locked (std::move (h));
	  }

	heap_attrinfo_end (thread_p, &attr_info);
	heap_scancache_end (thread_p, &scan_cache);
	catalog_loaded_.store (true, std::memory_order_release);
      }
    catch (...)
      {
	/* Never leak exceptions across server boundaries. */
      }
  }

  int
  VectorIndexManager::build_index (cubthread::entry *thread_p, const OID &class_oid, ATTR_ID attr_id,
				   uint16_t dim, distance_metric metric, uint16_t m, uint16_t ef_construction,
				   int quantization_packed, uint64_t index_id, const char *index_name,
				   const char *meta_table, const char *graph_table) noexcept
  {
    try
      {
	ensure_catalog_loaded (thread_p);

	const uint8_t quantization = static_cast<uint8_t> (quantization_packed & 0xFF);
	const uint8_t sv_raw = static_cast<uint8_t> ((quantization_packed >> 8) & 0xFF);
	const uint8_t storage_version = (sv_raw == VECTOR_STORAGE_VER_DIRECT_PAGE)
					? VECTOR_STORAGE_VER_DIRECT_PAGE : VECTOR_STORAGE_VER_AUX_TABLE;

	/* WP-15: Logical partition parent registration (no physical aux tables). */
	if (meta_table == nullptr || meta_table[0] == '\0')
	  {
	    auto handle = std::make_shared<VectorIndexHandle> ();
	    handle->index_id = index_id;
	    handle->index_name = index_name ? index_name : "";
	    handle->class_oid = class_oid;
	    handle->attr_id = attr_id;
	    handle->dim = dim;
	    handle->metric = metric;
	    handle->m = (m >= 4 && m <= 64) ? m : 16;
	    handle->ef_construction = (ef_construction >= 16) ? ef_construction : 64;
	    handle->quantization = quantization;
	    handle->storage_version = storage_version;
	    handle->is_sparse = (quantization == static_cast<uint8_t> (elem_type::SPARSE_FP32));
	    handle->is_partition_parent = true;

	    std::unordered_map<uint64_t, ExtCatalogRow> ext_map;
	    load_ext_catalog_map (thread_p, ext_map);
	    auto ext_it = ext_map.find (index_id);
	    if (ext_it != ext_map.end ())
	      {
		apply_ext_row_to_handle (*handle, ext_it->second);
		handle->is_partition_parent = true;
	      }

	    {
	      std::unique_lock<std::shared_mutex> reg_lock (reg_mu_);
	      register_handle_locked (std::move (handle));
	    }
	    if (thread_p != nullptr && !OID_ISNULL (&class_oid))
	      {
		xcache_remove_by_oid (thread_p, &class_oid);
	      }
	    return NO_ERROR;
	  }

	aux_table_handles aux;
	const bool allow_deferred_btids = (quantization != static_cast<uint8_t> (elem_type::SPARSE_FP32));
	int err = AuxTableVectorStore::resolve_handles (thread_p, index_id, meta_table, graph_table, aux,
							allow_deferred_btids);
	if (err != NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_INVALID_VALUE, 0);
	    return ER_VECTOR_INVALID_VALUE;
	  }

	auto handle = std::make_shared<VectorIndexHandle> ();
	handle->index_id = index_id;
	handle->index_name = index_name ? index_name : "";
	handle->meta_table = meta_table ? meta_table : "";
	handle->graph_table = graph_table ? graph_table : "";
	handle->class_oid = class_oid;
	COPY_OID (&handle->meta_cls_oid, &aux.meta_cls_oid);
	COPY_OID (&handle->vec_cls_oid, &aux.vec_cls_oid);
	COPY_OID (&handle->graph_cls_oid, &aux.graph_cls_oid);
	handle->attr_id = attr_id;
	handle->dim = dim;
	handle->metric = metric;
	handle->m = (m >= 4 && m <= 64) ? m : 16;
	handle->ef_construction = (ef_construction >= 16) ? ef_construction : 64;
	handle->quantization = quantization;
	handle->storage_version = storage_version;
	handle->is_sparse = (quantization == static_cast<uint8_t> (elem_type::SPARSE_FP32));
	if (handle->is_sparse)
	  {
	    handle->sparse_index = std::make_unique<SparseInvertedIndex> (0u, metric);
	    handle->set_store (std::make_shared<AuxTableVectorStore> (aux));
	  }
	else if (storage_version == VECTOR_STORAGE_VER_DIRECT_PAGE)
	  {
	    handle->set_store (std::make_shared<DirectPageVectorStore> (aux));
	  }
	else
	  {
	    handle->set_store (std::make_shared<AuxTableVectorStore> (aux));
	  }

	/* Load extended metadata (WP-14 partial filter / WP-15 parent link) if present. */
	{
	  std::unordered_map<uint64_t, ExtCatalogRow> ext_map;
	  load_ext_catalog_map (thread_p, ext_map);
	  auto ext_it = ext_map.find (index_id);
	  if (ext_it != ext_map.end ())
	    {
	      apply_ext_row_to_handle (*handle, ext_it->second);
	    }
	}

	/* Scan parent table heap to collect all visible non-NULL vectors. */
	HFID parent_hfid = HFID_INITIALIZER;
	bool found_parent = false;
	if (heap_get_class_info (thread_p, &class_oid, &parent_hfid, nullptr, &found_parent) != NO_ERROR || !found_parent)
	  {
	    return ER_FAILED;
	  }

	/* Determine parallelism: WITH (PARALLEL=N) > vector_build_threads > auto min(8, cores/2). */
	int resolved_threads = handle->parallel_threads;
	if (resolved_threads <= 0)
	  {
	    int cfg_threads = prm_get_integer_value (PRM_ID_VECTOR_BUILD_THREADS);
	    if (cfg_threads > 0)
	      {
		resolved_threads = std::min (cfg_threads, 64);
	      }
	    else
	      {
		unsigned int hc = std::thread::hardware_concurrency ();
		resolved_threads = static_cast<int> (std::min<unsigned int> (8u, std::max<unsigned int> (4u, hc / 2u)));
	      }
	  }
	handle->parallel_threads = resolved_threads;

	const int64_t mem_limit_raw = prm_get_bigint_value (PRM_ID_VECTOR_BUILD_MEMORY_LIMIT);
	const uint64_t mem_limit_bytes = (mem_limit_raw > 0) ? static_cast<uint64_t> (mem_limit_raw)
							     : (512ULL * 1024ULL * 1024ULL);
	const int64_t cache_sz_raw = prm_get_bigint_value (PRM_ID_VECTOR_CACHE_SIZE);
	const size_t cache_warm_limit = (cache_sz_raw > 0) ? static_cast<size_t> (cache_sz_raw)
							   : (64ULL * 1024ULL * 1024ULL);

	vector_index_meta meta;
	meta.index_id = index_id;
	meta.entry_node_id = INVALID_NODE_ID;
	meta.max_level = -1;
	meta.next_node_id = 1;
	meta.dim = dim;
	meta.metric = metric;
	meta.m = handle->m;
	meta.ef_construction = handle->ef_construction;
	meta.quantization = handle->quantization;
	meta.storage_version = handle->storage_version;
	meta.version_epoch = 1;

	const bool is_pq8 = (!handle->is_sparse && handle->quantization == static_cast<uint8_t> (elem_type::PQ8));
	const size_t pq_reservoir_cap = std::min<size_t> (
	  65536u,
	  std::max<size_t> (1024u, static_cast<size_t> (mem_limit_bytes / std::max<uint64_t> (1u, static_cast<uint64_t> (dim) * 4u))));

	std::vector<hnsw_node_record> encoded_nodes;
	std::vector<bulk_vector_item> pq_reservoir;
	std::vector<sparse_bulk_item> sparse_rows;
	uint64_t total_raw_fp32_bytes = 0;
	uint64_t total_valid_rows = 0;
	bool need_pq_pass2 = false;

	auto scan_parent_heap = [&] (const std::function<void (const OID &, DB_VALUE *)> &cb) -> int {
	  if (HFID_IS_NULL (&parent_hfid))
	    {
	      return NO_ERROR;
	    }
	  OID cls_mut = class_oid;
	  HEAP_SCANCACHE scan_cache;
	  int sc_err = heap_scancache_start (thread_p, &scan_cache, &parent_hfid, &cls_mut, true,
					     logtb_get_mvcc_snapshot (thread_p));
	  if (sc_err != NO_ERROR)
	    {
	      return sc_err;
	    }
	  HEAP_CACHE_ATTRINFO attr_info;
	  std::vector<ATTR_ID> scan_attrs;
	  scan_attrs.push_back (attr_id);
	  if (handle->is_partial && handle->filter_expr != nullptr)
	    {
	      for (ATTR_ID fid : handle->filter_expr->referenced_attr_ids ())
		{
		  if (fid != attr_id)
		    {
		      scan_attrs.push_back (fid);
		    }
		}
	    }
	  sc_err = heap_attrinfo_start (thread_p, &class_oid, static_cast<int> (scan_attrs.size ()),
					scan_attrs.data (), &attr_info);
	  if (sc_err != NO_ERROR)
	    {
	      heap_scancache_end (thread_p, &scan_cache);
	      return sc_err;
	    }
	  std::vector<char> rec_buf (16384);
	  RECDES recdes;
	  OID cur_oid = OID_INITIALIZER;
	  for (bool first = true; ; first = false)
	    {
	      SCAN_CODE sc = S_ERROR;
	      for (int attempt = 0; attempt < 5; ++attempt)
		{
		  recdes.data = rec_buf.data ();
		  recdes.area_size = static_cast<int> (rec_buf.size ());
		  recdes.length = 0;
		  sc = first
		       ? heap_first (thread_p, &parent_hfid, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY)
		       : heap_next (thread_p, &parent_hfid, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY,
				    HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		  if (sc == S_DOESNT_FIT)
		    {
		      size_t need = (recdes.length > 0) ? (static_cast<size_t> (recdes.length) + 256)
							: (rec_buf.size () * 4);
		      rec_buf.resize (need);
		      continue;
		    }
		  break;
		}
	      if (sc != S_SUCCESS)
		{
		  break;
		}
	      if (heap_attrinfo_read_dbvalues (thread_p, &cur_oid, &recdes, &attr_info) != NO_ERROR)
		{
		  continue;
		}
	      if (handle->is_partial && handle->filter_expr != nullptr
		  && !handle->filter_expr->eval_on_attrinfo (&attr_info))
		{
		  continue;
		}
	      cb (cur_oid, heap_attrinfo_access (attr_id, &attr_info));
	    }
	  heap_attrinfo_end (thread_p, &attr_info);
	  heap_scancache_end (thread_p, &scan_cache);
	  return NO_ERROR;
	};

	/* Pass 1: Stream directly into compact quantized nodes (no full FP32 table in RAM!). */
	int dim_mismatch_err = NO_ERROR;
	uint16_t dim_mismatch_actual = 0;
	err = scan_parent_heap ([&] (const OID &cur_oid, DB_VALUE *v) {
	  if (dim_mismatch_err != NO_ERROR)
	    {
	      return;
	    }
	  if (handle->is_sparse)
	    {
	      sparse_vector sv;
	      if (decode_sparse_dbval (v, sv))
		{
		  if (handle->sparse_max_dim.load (std::memory_order_relaxed) == 0)
		    {
		      handle->sparse_max_dim.store (sv.max_dim, std::memory_order_relaxed);
		    }
		  sparse_bulk_item sitem;
		  sitem.row_oid = to_vec_oid (cur_oid);
		  sitem.vec = std::move (sv);
		  sparse_rows.push_back (std::move (sitem));
		}
	      return;
	    }
	  std::vector<float> vec;
	  VecDecodeStatus dst = VecDecodeStatus::OK;
	  uint16_t actual_dim = 0;
	  if (!decode_vector_dbval (v, dim, vec, &dst, &actual_dim))
	    {
	      if (dst == VecDecodeStatus::DIM_MISMATCH)
		{
		  dim_mismatch_err = ER_VECTOR_DIMENSION_MISMATCH;
		  dim_mismatch_actual = actual_dim;
		}
	      return;
	    }
	  total_raw_fp32_bytes += static_cast<uint64_t> (dim) * sizeof (float);
	  ++total_valid_rows;
	  if (is_pq8)
	    {
	      if (pq_reservoir.size () < pq_reservoir_cap)
		{
		  bulk_vector_item item;
		  item.row_oid = to_vec_oid (cur_oid);
		  item.fp32 = std::move (vec);
		  pq_reservoir.push_back (std::move (item));
		}
	      else
		{
		  need_pq_pass2 = true;
		  uint64_t z = total_valid_rows + 0x9E3779B97F4A7C15ULL;
		  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		  uint64_t h = (z ^ (z >> 31)) % total_valid_rows;
		  if (h < pq_reservoir_cap)
		    {
		      pq_reservoir[static_cast<size_t> (h)].fp32 = std::move (vec);
		    }
		}
	    }
	  else
	    {
	      hnsw_node_record rec;
	      if (HnswEngine::encode_node_for_bulk (meta, static_cast<node_id_t> (encoded_nodes.size () + 1),
						    to_vec_oid (cur_oid), vec.data (), dim, rec) == NO_ERROR)
		{
		  encoded_nodes.push_back (std::move (rec));
		}
	    }
	});
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	if (dim_mismatch_err != NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_DIMENSION_MISMATCH, 2,
		    static_cast<int> (dim), static_cast<int> (dim_mismatch_actual));
	    return ER_VECTOR_DIMENSION_MISMATCH;
	  }

	handle->streaming_build = (total_raw_fp32_bytes > mem_limit_bytes || need_pq_pass2);

	if (handle->is_sparse)
	  {
	    handle->sparse_index->build_from_items (sparse_rows);
	    handle->sparse_warmed.store (true, std::memory_order_release);
	  }
	else
	  {
	    if (is_pq8)
	      {
		if (pq_reservoir.size () >= 16)
		  {
		    std::vector<const float *> samples;
		    samples.reserve (pq_reservoir.size ());
		    for (const auto &it : pq_reservoir)
		      {
			samples.push_back (it.fp32.data ());
		      }
		    auto cb = std::make_shared<PqCodebook> ();
		    if (cb->train (samples, dim, metric, resolved_threads))
		      {
			meta.pq_codebook = std::move (cb);
		      }
		  }
		if (!need_pq_pass2)
		  {
		    encoded_nodes.reserve (pq_reservoir.size ());
		    for (const auto &it : pq_reservoir)
		      {
			hnsw_node_record rec;
			if (HnswEngine::encode_node_for_bulk (meta, static_cast<node_id_t> (encoded_nodes.size () + 1),
							      it.row_oid, it.fp32.data (), dim, rec) == NO_ERROR)
			  {
			    encoded_nodes.push_back (std::move (rec));
			  }
		      }
		    pq_reservoir.clear ();
		    pq_reservoir.shrink_to_fit ();
		  }
		else
		  {
		    pq_reservoir.clear ();
		    pq_reservoir.shrink_to_fit ();
		    /* Pass 2: stream heap directly into compact PQ8 codes using trained codebook. */
		    err = scan_parent_heap ([&] (const OID &cur_oid, DB_VALUE *v) {
		      std::vector<float> vec;
		      if (!decode_vector_dbval (v, dim, vec))
			{
			  return;
			}
		      hnsw_node_record rec;
		      if (HnswEngine::encode_node_for_bulk (meta, static_cast<node_id_t> (encoded_nodes.size () + 1),
							    to_vec_oid (cur_oid), vec.data (), dim, rec) == NO_ERROR)
			{
			  encoded_nodes.push_back (std::move (rec));
			}
		    });
		    if (err != NO_ERROR)
		      {
			return err;
		      }
		  }
	      }

	    const int num_threads = (encoded_nodes.size () >= 1000) ? resolved_threads : 1;
	    err = HnswEngine::bulk_build_encoded (thread_p, *handle->store, vector_graph_cache_get (),
						  meta, encoded_nodes, num_threads, cache_warm_limit);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    handle->version_epoch.store (meta.version_epoch, std::memory_order_release);
	  }

	{
	  std::unique_lock<std::shared_mutex> reg_lock (reg_mu_);
	  register_handle_locked (std::move (handle));
	}

	/* Track index_id on this transaction so ROLLBACK invalidates warmed post-rebuild cache. */
	if (thread_p != nullptr && thread_p->tran_index >= 0)
	  {
	    std::lock_guard<std::mutex> tx_lk (tx_mu_);
	    auto &entry = tx_deltas_[thread_p->tran_index];
	    entry.invalidate_on_abort.push_back (index_id);
	  }

	/* Invalidate cached XASL plans on this class so queries immediately pick up S_VECTOR_SCAN. */
	if (thread_p != nullptr && !OID_ISNULL (&class_oid))
	  {
	    xcache_remove_by_oid (thread_p, &class_oid);
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  VectorIndexManager::rebuild_index_concurrent (cubthread::entry *thread_p, const OID &class_oid,
						uint64_t index_id, const char *index_name,
						const char *shadow_meta_table,
						const char *shadow_graph_table) noexcept
  {
    try
      {
	ensure_catalog_loaded (thread_p);
	auto handle = find_index_by_id (thread_p, index_id);
	if (handle == nullptr || handle->get_store () == nullptr || handle->is_partition_parent)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_INVALID_VALUE, 0);
	    return ER_VECTOR_INVALID_VALUE;
	  }

	/* Atomic single-flight guard: reject overlapping REBUILD CONCURRENTLY with -1438. */
	bool expected = false;
	if (!handle->rebuild_in_progress.compare_exchange_strong (expected, true, std::memory_order_acq_rel))
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_REBUILD_IN_PROGRESS, 1,
		    handle->index_name.c_str ());
	    return ER_VECTOR_REBUILD_IN_PROGRESS;
	  }

	active_rebuilds_.fetch_add (1, std::memory_order_acq_rel);
	/* H-10: Force concurrent readers off the fast_readers path for the entire rebuild + swap commit window. */
	handle->rebuild_or_swap_active.fetch_add (1, std::memory_order_seq_cst);
	struct RebuildGuard
	{
	  std::shared_ptr<VectorIndexHandle> h;
	  std::atomic<uint32_t> *active_cnt = nullptr;
	  bool swap_handed_off = false;
	  ~RebuildGuard ()
	  {
	    if (h != nullptr)
	      {
		h->capture_active.store (false, std::memory_order_release);
		{
		  std::lock_guard<std::mutex> lk (h->capture_mu);
		  h->capture_queue.clear ();
		}
		h->rebuild_phase.store (0, std::memory_order_release);
		h->rebuild_in_progress.store (false, std::memory_order_release);
		if (!swap_handed_off)
		  {
		    h->rebuild_or_swap_active.fetch_sub (1, std::memory_order_seq_cst);
		  }
	      }
	    if (active_cnt != nullptr)
	      {
		active_cnt->fetch_sub (1, std::memory_order_acq_rel);
	      }
	  }
	} guard { handle, &active_rebuilds_, false };

	/* Phase A: Resolve Shadow Store & activate dual-write capture queue (NO X_LOCK on OLD store). */
	aux_table_handles shadow_aux;
	int err = AuxTableVectorStore::resolve_handles (thread_p, index_id, shadow_meta_table,
							shadow_graph_table, shadow_aux);
	if (err != NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_INVALID_VALUE, 0);
	    return ER_VECTOR_INVALID_VALUE;
	  }

	std::shared_ptr<IVectorIndexStore> shadow_store;
	if (handle->storage_version == VECTOR_STORAGE_VER_DIRECT_PAGE)
	  {
	    shadow_store = std::make_shared<DirectPageVectorStore> (shadow_aux);
	  }
	else
	  {
	    shadow_store = std::make_shared<AuxTableVectorStore> (shadow_aux);
	  }

	{
	  std::lock_guard<std::mutex> lk (handle->capture_mu);
	  handle->capture_queue.clear ();
	}
	handle->capture_active.store (true, std::memory_order_release);
	handle->rebuild_phase.store (1, std::memory_order_release); /* SNAPSHOT */
	/* Force a fresh MVCC snapshot STRICTLY AFTER capture_active=true so no row committed
	 * during shadow table creation can fall between the snapshot and the capture queue. */
	if (thread_p != nullptr)
	  {
	    (void) logtb_invalidate_snapshot_data (thread_p);
	  }

	/* Phase B: Snapshot scan of parent heap + parallel compact build into shadow_store (NO blocking!). */
	HFID parent_hfid = HFID_INITIALIZER;
	bool found_parent = false;
	if (heap_get_class_info (thread_p, &class_oid, &parent_hfid, nullptr, &found_parent) != NO_ERROR || !found_parent)
	  {
	    return ER_FAILED;
	  }

	/* Do NOT read old_meta_table here (xbtree_find_unique S_SELECT acquires S_LOCK on old meta row,
	 * which would conflict with concurrent writers' X_LOCK when Phase D requests SCH_M_LOCK). */
	vector_index_meta meta;
	meta.index_id = index_id;
	meta.entry_node_id = INVALID_NODE_ID;
	meta.max_level = -1;
	meta.next_node_id = 1;
	meta.dim = handle->dim;
	meta.metric = handle->metric;
	meta.m = handle->m;
	meta.ef_construction = handle->ef_construction;
	meta.quantization = handle->quantization;
	meta.storage_version = handle->storage_version;
	meta.version_epoch = handle->version_epoch.fetch_add (1, std::memory_order_acq_rel) + 1;

	int num_threads = handle->parallel_threads;
	if (num_threads <= 0)
	  {
	    int cfg_t = prm_get_integer_value (PRM_ID_VECTOR_BUILD_THREADS);
	    if (cfg_t > 0)
	      {
		num_threads = std::min (cfg_t, 64);
	      }
	    else
	      {
		unsigned int hc = std::thread::hardware_concurrency ();
		num_threads = static_cast<int> (std::min<unsigned int> (8u, std::max<unsigned int> (4u, hc / 2u)));
	      }
	  }

	std::vector<hnsw_node_record> encoded_nodes;
	std::vector<bulk_vector_item> pq_items;
	const bool is_pq8 = (handle->quantization == static_cast<uint8_t> (elem_type::PQ8));

	if (!HFID_IS_NULL (&parent_hfid))
	  {
	    OID cls_mut = class_oid;
	    HEAP_SCANCACHE scan_cache;
	    err = heap_scancache_start (thread_p, &scan_cache, &parent_hfid, &cls_mut, true,
					logtb_get_mvcc_snapshot (thread_p));
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    HEAP_CACHE_ATTRINFO attr_info;
	    std::vector<ATTR_ID> scan_attrs;
	    scan_attrs.push_back (handle->attr_id);
	    if (handle->is_partial && handle->filter_expr != nullptr)
	      {
		for (ATTR_ID fid : handle->filter_expr->referenced_attr_ids ())
		  {
		    if (fid != handle->attr_id)
		      {
			scan_attrs.push_back (fid);
		      }
		  }
	      }
	    err = heap_attrinfo_start (thread_p, &class_oid, static_cast<int> (scan_attrs.size ()),
				       scan_attrs.data (), &attr_info);
	    if (err != NO_ERROR)
	      {
		heap_scancache_end (thread_p, &scan_cache);
		return err;
	      }
	    std::vector<char> rec_buf (16384);
	    RECDES recdes;
	    OID cur_oid = OID_INITIALIZER;
	    for (bool first = true; ; first = false)
	      {
		SCAN_CODE sc = S_ERROR;
		for (int attempt = 0; attempt < 5; ++attempt)
		  {
		    recdes.data = rec_buf.data ();
		    recdes.area_size = static_cast<int> (rec_buf.size ());
		    recdes.length = 0;
		    sc = first
			 ? heap_first (thread_p, &parent_hfid, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY)
			 : heap_next (thread_p, &parent_hfid, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY,
				      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		    if (sc == S_DOESNT_FIT)
		      {
			rec_buf.resize (rec_buf.size () * 4);
			continue;
		      }
		    break;
		  }
		if (sc != S_SUCCESS)
		  {
		    break;
		  }
		if (heap_attrinfo_read_dbvalues (thread_p, &cur_oid, &recdes, &attr_info) != NO_ERROR)
		  {
		    continue;
		  }
		if (handle->is_partial && handle->filter_expr != nullptr
		    && !handle->filter_expr->eval_on_attrinfo (&attr_info))
		  {
		    continue;
		  }
		std::vector<float> vec;
		if (decode_vector_dbval (heap_attrinfo_access (handle->attr_id, &attr_info), handle->dim, vec))
		  {
		    if (is_pq8)
		      {
			pq_items.push_back ({ to_vec_oid (cur_oid), std::move (vec) });
		      }
		    else
		      {
			hnsw_node_record rec;
			if (HnswEngine::encode_node_for_bulk (meta, static_cast<node_id_t> (encoded_nodes.size () + 1),
							      to_vec_oid (cur_oid), vec.data (), handle->dim,
							      rec) == NO_ERROR)
			  {
			    encoded_nodes.push_back (std::move (rec));
			  }
		      }
		  }
	      }
	    heap_attrinfo_end (thread_p, &attr_info);
	    heap_scancache_end (thread_p, &scan_cache);
	  }

	/* Build shadow graph WITHOUT touching the shared cache yet (cache=nullptr until Phase D swap!). */
	if (is_pq8)
	  {
	    err = HnswEngine::bulk_build (thread_p, *shadow_store, nullptr, meta, pq_items,
					  pq_items.size () >= 1000 ? num_threads : 1);
	  }
	else
	  {
	    err = HnswEngine::bulk_build_encoded (thread_p, *shadow_store, nullptr, meta, encoded_nodes,
						  encoded_nodes.size () >= 1000 ? num_threads : 1, 0);
	  }
	if (err != NO_ERROR)
	  {
	    return err;
	  }

	auto replay_ops = [&] (const std::vector<VectorIndexHandle::ShadowCaptureOp> &ops) -> int {
	  bool refreshed_snap = false;
	  for (const auto &op : ops)
	    {
	      int rerr = HnswEngine::delete_by_row_oid (thread_p, *shadow_store, nullptr, op.row_oid);
	      if (rerr != NO_ERROR)
		{
		  return rerr;
		}
	      if (!op.is_delete)
		{
		  std::vector<float> fetched_vec;
		  const float *vec_ptr = nullptr;
		  if (op.fp32.size () == handle->dim)
		    {
		      vec_ptr = op.fp32.data ();
		    }
		  else if (!HFID_IS_NULL (&parent_hfid) && thread_p != nullptr)
		    {
		      /* Writer started BEFORE capture_active=true and committed AFTER:
		       * fetch the committed row's vector directly from parent_hfid. */
		      if (!refreshed_snap)
			{
			  (void) logtb_invalidate_snapshot_data (thread_p);
			  refreshed_snap = true;
			}
		      OID inst_oid = OID_INITIALIZER;
		      inst_oid.volid = op.row_oid.volid;
		      inst_oid.pageid = op.row_oid.pageid;
		      inst_oid.slotid = op.row_oid.slotid;
		      OID cls_mut = class_oid;
		      HFID hfid_mut = parent_hfid;
		      HEAP_SCANCACHE get_sc;
		      if (heap_scancache_start (thread_p, &get_sc, &hfid_mut, &cls_mut, true,
						logtb_get_mvcc_snapshot (thread_p)) == NO_ERROR)
			{
			  std::vector<char> rbuf (16384);
			  RECDES rd;
			  SCAN_CODE gsc = S_ERROR;
			  for (int attempt = 0; attempt < 5; ++attempt)
			    {
			      rd.data = rbuf.data ();
			      rd.area_size = static_cast<int> (rbuf.size ());
			      rd.length = 0;
			      gsc = heap_get_visible_version (thread_p, &inst_oid, &cls_mut, &rd, &get_sc, COPY,
							      NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
			      if (gsc == S_DOESNT_FIT)
				{
				  rbuf.resize (rbuf.size () * 4);
				  continue;
				}
			      break;
			    }
			  if (gsc == S_SUCCESS)
			    {
			      bool match_partial = (!handle->is_partial || handle->filter_expr == nullptr
						    || handle->filter_expr->eval_on_recdes (thread_p, class_oid,
											    inst_oid, &rd));
			      if (match_partial
				  && extract_vector_from_recdes (thread_p, class_oid, inst_oid, handle->attr_id,
								 handle->dim, &rd, fetched_vec))
				{
				  vec_ptr = fetched_vec.data ();
				}
			    }
			  heap_scancache_end (thread_p, &get_sc);
			}
		    }
		  if (vec_ptr != nullptr)
		    {
		      rerr = HnswEngine::insert_node (thread_p, *shadow_store, nullptr, nullptr,
						      op.row_oid, vec_ptr, handle->dim);
		      if (rerr != NO_ERROR)
			{
			  return rerr;
			}
		    }
		}
	    }
	  return NO_ERROR;
	};

	/* Phase C: Catch-Up Delta Replay Loop (NO blocking on concurrent writers!). */
	handle->rebuild_phase.store (2, std::memory_order_release); /* CATCHUP */
	const size_t max_batch = static_cast<size_t> (
	  std::max (64, prm_get_integer_value (PRM_ID_VECTOR_CONCURRENT_REBUILD_BATCH)));
	for (int round = 0; round < 8; ++round)
	  {
	    std::vector<VectorIndexHandle::ShadowCaptureOp> batch;
	    {
	      std::lock_guard<std::mutex> lk (handle->capture_mu);
	      if (handle->capture_queue.size () < 64)
		{
		  break;
		}
	      if (handle->capture_queue.size () <= max_batch)
		{
		  batch.swap (handle->capture_queue);
		}
	      else
		{
		  batch.assign (std::make_move_iterator (handle->capture_queue.begin ()),
				std::make_move_iterator (handle->capture_queue.begin () + max_batch));
		  handle->capture_queue.erase (handle->capture_queue.begin (),
					       handle->capture_queue.begin () + max_batch);
		}
	    }
	    err = replay_ops (batch);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	  }

	/* Phase D: Sub-Millisecond Atomic Swap.
	 * Acquire SCH_M_LOCK directly on old meta -> old graph (matching the exact lock mode & order
	 * used by DROP TABLE in execute_schema.c). Because we hold NO row X_LOCK on old_meta_table,
	 * every in-flight writer commits cleanly (pushing its ShadowCaptureOp into capture_queue),
	 * avoiding IX_LOCK -> SCH_M_LOCK upgrade deadlocks completely. Any new writer that queued on
	 * old_meta_table wakes up after commit, detects h->get_store() changed, and retries on shadow! */
	handle->rebuild_phase.store (3, std::memory_order_release); /* SWAP */
	if (thread_p != nullptr && !OID_ISNULL (&handle->meta_cls_oid))
	  {
	    if (lock_object (thread_p, &handle->meta_cls_oid, oid_Root_class_oid, SCH_M_LOCK, LK_UNCOND_LOCK)
		!= LK_GRANTED)
	      {
		return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	      }
	  }
	if (thread_p != nullptr && !OID_ISNULL (&handle->vec_cls_oid))
	  {
	    if (lock_object (thread_p, &handle->vec_cls_oid, oid_Root_class_oid, SCH_M_LOCK, LK_UNCOND_LOCK)
		!= LK_GRANTED)
	      {
		return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	      }
	  }
	if (thread_p != nullptr && !OID_ISNULL (&handle->graph_cls_oid))
	  {
	    if (lock_object (thread_p, &handle->graph_cls_oid, oid_Root_class_oid, SCH_M_LOCK, LK_UNCOND_LOCK)
		!= LK_GRANTED)
	      {
		return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	      }
	  }

	/* H-10: Drain any lock-free fast-path readers that entered before Phase A set rebuild_or_swap_active. */
	while (handle->fast_readers.load (std::memory_order_seq_cst) > 0)
	  {
	    std::this_thread::yield ();
	  }

	/* Drain final_batch and replay into shadow_store BEFORE taking exclusive reg_mu_
	 * (SCH_M_LOCK on old meta/graph already blocks any new writers to the old tables,
	 * avoiding any AB-BA lock inversion between reg_mu_ and CUBRID lock/page latches). */
	std::vector<VectorIndexHandle::ShadowCaptureOp> final_batch;
	{
	  std::lock_guard<std::mutex> lk (handle->capture_mu);
	  final_batch.swap (handle->capture_queue);
	  handle->capture_active.store (false, std::memory_order_release);
	}
	if (!final_batch.empty ())
	  {
	    err = replay_ops (final_batch);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	  }

	/* Phase 5-A: Build contiguous CSR FlatGraphSnapshot from shadow_store while it has zero
	 * concurrent writers, and stash it in PendingStoreSwap so on_tran_commit() installs it
	 * atomically right after swap commit (restoring 3,000+ QPS immediately after REBUILD). */
	PendingStoreSwap swap_rec;
	swap_rec.index_id = index_id;
	swap_rec.handle = handle;
	{
	  vector_index_meta meta_after;
	  if (shadow_store->read_meta (thread_p, meta_after) == NO_ERROR)
	    {
	      meta.version_epoch = meta_after.version_epoch;
	      swap_rec.new_meta = meta_after;
	      swap_rec.has_new_meta = true;
	      VectorGraphCache *vcache = vector_graph_cache_get ();
	      if (vcache != nullptr && vcache->max_bytes () > 0)
		{
		  (void) HnswEngine::build_snapshot_from_store (thread_p, *shadow_store, meta_after,
								vcache->max_bytes (), swap_rec.new_snap);
		}
	    }
	}
	{
	  std::unique_lock<std::shared_mutex> reg_lock (reg_mu_);
	  COPY_OID (&swap_rec.old_meta_cls_oid, &handle->meta_cls_oid);
	  COPY_OID (&swap_rec.old_vec_cls_oid, &handle->vec_cls_oid);
	  COPY_OID (&swap_rec.old_graph_cls_oid, &handle->graph_cls_oid);
	  swap_rec.old_meta_table = handle->meta_table;
	  swap_rec.old_graph_table = handle->graph_table;
	  swap_rec.old_epoch = handle->version_epoch.load (std::memory_order_acquire);

	  if (!OID_ISNULL (&handle->meta_cls_oid))
	    {
	      aux_oid_to_ref_.erase (pack_oid (handle->meta_cls_oid));
	    }
	  if (!OID_ISNULL (&handle->vec_cls_oid))
	    {
	      aux_oid_to_ref_.erase (pack_oid (handle->vec_cls_oid));
	    }
	  if (!OID_ISNULL (&handle->graph_cls_oid))
	    {
	      aux_oid_to_ref_.erase (pack_oid (handle->graph_cls_oid));
	    }
	  COPY_OID (&handle->meta_cls_oid, &shadow_aux.meta_cls_oid);
	  COPY_OID (&handle->vec_cls_oid, &shadow_aux.vec_cls_oid);
	  COPY_OID (&handle->graph_cls_oid, &shadow_aux.graph_cls_oid);
	  aux_oid_to_ref_[pack_oid (handle->meta_cls_oid)] = AuxTableRef { index_id, AuxTableKind::META };
	  if (!OID_ISNULL (&handle->vec_cls_oid))
	    {
	      aux_oid_to_ref_[pack_oid (handle->vec_cls_oid)] = AuxTableRef { index_id, AuxTableKind::VEC };
	    }
	  aux_oid_to_ref_[pack_oid (handle->graph_cls_oid)] = AuxTableRef { index_id, AuxTableKind::GRAPH };
	  handle->meta_table = shadow_meta_table;
	  handle->graph_table = shadow_graph_table;
	  handle->version_epoch.store (meta.version_epoch, std::memory_order_release);
	  handle->snapshot_skip_epoch.store (0, std::memory_order_release);
	  if (thread_p != nullptr && thread_p->tran_index >= 0)
	    {
	      handle->begin_pending_swap (thread_p->tran_index, std::move (shadow_store));
	    }
	  else
	    {
	      handle->set_store (std::move (shadow_store));
	    }
	}

	const bool deferred_to_commit = (thread_p != nullptr && thread_p->tran_index >= 0);
	if (deferred_to_commit)
	  {
	    std::lock_guard<std::mutex> tx_lk (tx_mu_);
	    auto &entry = tx_deltas_[thread_p->tran_index];
	    entry.invalidate_on_abort.push_back (index_id);
	    entry.pending_swaps.push_back (std::move (swap_rec));
	    guard.swap_handed_off = true;
	  }

	if (VectorGraphCache *vcache = vector_graph_cache_get ())
	  {
	    vcache->invalidate_index (index_id);
	    if (!deferred_to_commit)
	      {
		if (swap_rec.has_new_meta)
		  {
		    vcache->put_meta (swap_rec.new_meta);
		  }
		if (swap_rec.new_snap != nullptr)
		  {
		    vcache->put_snapshot (index_id, std::move (swap_rec.new_snap));
		  }
	      }
	  }
	if (thread_p != nullptr && !OID_ISNULL (&class_oid))
	  {
	    xcache_remove_by_oid (thread_p, &class_oid);
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  VectorIndexManager::drop_index (cubthread::entry *thread_p, const char *index_name, uint64_t index_id) noexcept
  {
    try
      {
	ensure_catalog_loaded (thread_p);

	uint64_t resolved_id = index_id;
	std::unique_lock<std::shared_mutex> reg_lock (reg_mu_);

	std::shared_ptr<VectorIndexHandle> target;
	if (index_name != nullptr && index_name[0] != '\0')
	  {
	    auto it = by_name_.find (index_name);
	    if (it == by_name_.end ())
	      {
		for (auto cur = by_name_.begin (); cur != by_name_.end (); ++cur)
		  {
		    if (strcasecmp (cur->first.c_str (), index_name) == 0)
		      {
			it = cur;
			break;
		      }
		  }
	      }
	    if (it != by_name_.end ())
	      {
		target = it->second;
		resolved_id = target->index_id;
		by_name_.erase (it);
	      }
	  }
	if (target == nullptr && resolved_id != 0)
	  {
	    auto it = by_id_.find (resolved_id);
	    if (it != by_id_.end ())
	      {
		target = it->second;
		by_name_.erase (target->index_name);
	      }
	  }

	if (target != nullptr)
	  {
	    by_id_.erase (target->index_id);
	    const uint64_t cls_key = pack_oid (target->class_oid);
	    auto cit = by_class_.find (cls_key);
	    if (cit != by_class_.end ())
	      {
		auto &v = cit->second;
		v.erase (std::remove_if (v.begin (), v.end (),
					 [&] (const std::shared_ptr<VectorIndexHandle> &h)
					 {
					   return h->index_id == target->index_id;
					 }),
			 v.end ());
		if (v.empty ())
		  {
		    by_class_.erase (cit);
		  }
	      }
	    if (!OID_ISNULL (&target->meta_cls_oid))
	      {
		aux_oid_to_ref_.erase (pack_oid (target->meta_cls_oid));
	      }
	    if (!OID_ISNULL (&target->vec_cls_oid))
	      {
		aux_oid_to_ref_.erase (pack_oid (target->vec_cls_oid));
	      }
	    if (!OID_ISNULL (&target->graph_cls_oid))
	      {
		aux_oid_to_ref_.erase (pack_oid (target->graph_cls_oid));
	      }
	    has_any_index_.store (!by_id_.empty (), std::memory_order_release);
	  }

	reg_lock.unlock ();

	if (target != nullptr)
	  {
	    /* H-10: Force any concurrent fast-path readers to fall back to SCH_S_LOCK and drain
	     * in-flight fast readers BEFORE execute_schema.c drops the auxiliary tables. */
	    target->rebuild_or_swap_active.fetch_add (1, std::memory_order_seq_cst);
	    while (target->fast_readers.load (std::memory_order_seq_cst) > 0)
	      {
		std::this_thread::yield ();
	      }
	  }

	if (resolved_id != 0 && vector_graph_cache_get () != nullptr)
	  {
	    vector_graph_cache_get ()->invalidate_index (resolved_id);
	  }
	if (target != nullptr && thread_p != nullptr && !OID_ISNULL (&target->class_oid))
	  {
	    xcache_remove_by_oid (thread_p, &target->class_oid);
	  }
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  std::shared_ptr<VectorIndexHandle>
  VectorIndexManager::find_index (cubthread::entry *thread_p, const OID &class_oid,
				  ATTR_ID attr_id, distance_metric metric,
				  const char *query_pred_json) noexcept
  {
    try
      {
	ensure_catalog_loaded (thread_p);
	if (!has_any_index ())
	  {
	    return nullptr;
	  }

	std::unique_ptr<VectorFilterExpr> q_filter;
	if (query_pred_json != nullptr && query_pred_json[0] != '\0')
	  {
	    q_filter = VectorFilterExpr::parse_json (query_pred_json);
	  }

	const uint64_t cls_key = pack_oid (class_oid);
	std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	auto it = by_class_.find (cls_key);
	if (it == by_class_.end ())
	  {
	    return nullptr;
	  }

	std::shared_ptr<VectorIndexHandle> best_partial;
	size_t best_partial_score = 0;
	std::shared_ptr<VectorIndexHandle> best_full;

	for (const auto &h : it->second)
	  {
	    if (h->attr_id != attr_id || h->metric != metric)
	      {
		continue;
	      }
	    if (!h->is_partial)
	      {
		if (best_full == nullptr)
		  {
		    best_full = h;
		  }
	      }
	    else if (h->filter_expr != nullptr && q_filter != nullptr
		     && VectorFilterExpr::implied_by (*h->filter_expr, *q_filter))
	      {
		size_t score = h->filter_expr->conjunct_count ();
		if (best_partial == nullptr || score > best_partial_score)
		  {
		    best_partial = h;
		    best_partial_score = score;
		  }
	      }
	  }
	return (best_partial != nullptr) ? best_partial : best_full;
      }
    catch (...)
      {
	return nullptr;
      }
  }

  std::shared_ptr<VectorIndexHandle>
  VectorIndexManager::find_index_by_id (cubthread::entry *thread_p, uint64_t index_id) noexcept
  {
    try
      {
	ensure_catalog_loaded (thread_p);
	std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	auto it = by_id_.find (index_id);
	return (it != by_id_.end ()) ? it->second : nullptr;
      }
    catch (...)
      {
	return nullptr;
      }
  }

  std::shared_ptr<VectorIndexHandle>
  VectorIndexManager::find_index_for_scan (cubthread::entry *thread_p, uint64_t index_id,
					   const OID &scan_class_oid,
					   bool *out_is_empty_parent) noexcept
  {
    if (out_is_empty_parent != nullptr)
      {
	*out_is_empty_parent = false;
      }
    try
      {
	ensure_catalog_loaded (thread_p);
	std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	auto it = by_id_.find (index_id);
	if (it == by_id_.end () || it->second == nullptr)
	  {
	    return nullptr;
	  }
	auto h = it->second;
	if (!h->is_partition_parent)
	  {
	    return h;
	  }
	/* Logical partition parent: resolve child local index for scan_class_oid. */
	auto cit = by_class_.find (pack_oid (scan_class_oid));
	if (cit != by_class_.end ())
	  {
	    for (const auto &child : cit->second)
	      {
		if (child != nullptr && !child->is_partition_parent && child->parent_index_id == index_id)
		  {
		    return child;
		  }
	      }
	  }
	if (out_is_empty_parent != nullptr)
	  {
	    *out_is_empty_parent = true;
	  }
	return nullptr;
      }
    catch (...)
      {
	return nullptr;
      }
  }

  static const char *
  metric_to_str (distance_metric m) noexcept
  {
    switch (m)
      {
      case distance_metric::L2:
	return "L2";
      case distance_metric::NEG_INNER_PRODUCT:
	return "INNER_PRODUCT";
      case distance_metric::L1:
	return "L1";
      case distance_metric::HAMMING:
	return "HAMMING";
      case distance_metric::JACCARD:
	return "JACCARD";
      case distance_metric::COSINE:
      default:
	return "COSINE";
      }
  }

  static const char *
  quant_to_str (uint8_t q) noexcept
  {
    if (q == static_cast<uint8_t> (elem_type::FP32))
      {
	return "FP32";
      }
    if (q == static_cast<uint8_t> (elem_type::FP16))
      {
	return "FP16";
      }
    if (q == static_cast<uint8_t> (elem_type::INT8))
      {
	return "INT8";
      }
    if (q == static_cast<uint8_t> (elem_type::PQ8))
      {
	return "PQ8";
      }
    if (q == static_cast<uint8_t> (elem_type::BQ1))
      {
	return "BQ1";
      }
    if (q == static_cast<uint8_t> (elem_type::SPARSE_FP32))
      {
	return "SPARSE_FP32";
      }
    return "UNKNOWN";
  }

  int
  VectorIndexManager::ensure_sparse_warmed (cubthread::entry *thread_p,
					    const std::shared_ptr<VectorIndexHandle> &h) noexcept
  {
    if (h == nullptr || !h->is_sparse || h->sparse_index == nullptr
	|| h->sparse_warmed.load (std::memory_order_acquire) || thread_p == nullptr)
      {
	return NO_ERROR;
      }
    try
      {
	std::lock_guard<std::mutex> lk (h->sparse_warm_mu);
	if (h->sparse_warmed.load (std::memory_order_acquire))
	  {
	    return NO_ERROR;
	  }
	HFID parent_hfid = HFID_INITIALIZER;
	bool found_parent = false;
	if (heap_get_class_info (thread_p, &h->class_oid, &parent_hfid, nullptr, &found_parent) != NO_ERROR
	    || !found_parent || HFID_IS_NULL (&parent_hfid))
	  {
	    h->sparse_warmed.store (true, std::memory_order_release);
	    return NO_ERROR;
	  }
	OID cls_mut = h->class_oid;
	HEAP_SCANCACHE scan_cache;
	int err = heap_scancache_start (thread_p, &scan_cache, &parent_hfid, &cls_mut, true,
					logtb_get_mvcc_snapshot (thread_p));
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	HEAP_CACHE_ATTRINFO attr_info;
	std::vector<ATTR_ID> scan_attrs;
	scan_attrs.push_back (h->attr_id);
	if (h->is_partial && h->filter_expr != nullptr)
	  {
	    for (ATTR_ID fid : h->filter_expr->referenced_attr_ids ())
	      {
		if (fid != h->attr_id)
		  {
		    scan_attrs.push_back (fid);
		  }
	      }
	  }
	err = heap_attrinfo_start (thread_p, &h->class_oid, static_cast<int> (scan_attrs.size ()),
				   scan_attrs.data (), &attr_info);
	if (err != NO_ERROR)
	  {
	    heap_scancache_end (thread_p, &scan_cache);
	    return err;
	  }
	std::vector<sparse_bulk_item> items;
	std::vector<char> rec_buf (16384);
	RECDES recdes;
	OID cur_oid = OID_INITIALIZER;
	SCAN_CODE last_sc = S_END;
	for (bool first = true; ; first = false)
	  {
	    SCAN_CODE sc = S_ERROR;
	    for (int attempt = 0; attempt < 5; ++attempt)
	      {
		recdes.data = rec_buf.data ();
		recdes.area_size = static_cast<int> (rec_buf.size ());
		recdes.length = 0;
		sc = first
		     ? heap_first (thread_p, &parent_hfid, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY)
		     : heap_next (thread_p, &parent_hfid, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY,
				  HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		if (sc == S_DOESNT_FIT)
		  {
		    rec_buf.resize (rec_buf.size () * 4);
		    continue;
		  }
		break;
	      }
	    last_sc = sc;
	    if (sc != S_SUCCESS)
	      {
		break;
	      }
	    if (heap_attrinfo_read_dbvalues (thread_p, &cur_oid, &recdes, &attr_info) != NO_ERROR)
	      {
		continue;
	      }
	    if (h->is_partial && h->filter_expr != nullptr && !h->filter_expr->eval_on_attrinfo (&attr_info))
	      {
		continue;
	      }
	    sparse_vector sv;
	    if (decode_sparse_dbval (heap_attrinfo_access (h->attr_id, &attr_info), sv))
	      {
		if (h->sparse_max_dim.load (std::memory_order_relaxed) == 0)
		  {
		    h->sparse_max_dim.store (sv.max_dim, std::memory_order_relaxed);
		  }
		items.push_back ({ to_vec_oid (cur_oid), std::move (sv) });
	      }
	  }
	heap_attrinfo_end (thread_p, &attr_info);
	heap_scancache_end (thread_p, &scan_cache);
	if (last_sc != S_END)
	  {
	    return (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	  }
	h->sparse_index->build_from_items (items);
	h->sparse_warmed.store (true, std::memory_order_release);
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_FAILED;
      }
  }

  void
  VectorIndexManager::try_warm_flat_snapshot (cubthread::entry *thread_p,
					      const std::shared_ptr<VectorIndexHandle> &handle,
					      const std::shared_ptr<IVectorIndexStore> &store_pin) noexcept
  {
    if (thread_p == nullptr || handle == nullptr || store_pin == nullptr
	|| handle->is_sparse || handle->is_partition_parent)
      {
	return;
      }
    VectorGraphCache *cache = vector_graph_cache_get ();
    if (cache == nullptr)
      {
	return;
      }
    const size_t max_bytes = cache->max_bytes ();
    if (max_bytes == 0u || cache->get_snapshot (handle->index_id) != nullptr)
      {
	return;
      }
    if (handle->rebuild_or_swap_active.load (std::memory_order_seq_cst) != 0)
      {
	return;
      }

    const uint64_t cur_ver_epoch = handle->version_epoch.load (std::memory_order_acquire);
    if (handle->snapshot_skip_epoch.load (std::memory_order_acquire) == cur_ver_epoch
	&& handle->snapshot_skip_max_bytes.load (std::memory_order_acquire) == max_bytes)
      {
	return;
      }

    bool expected = false;
    if (!handle->snapshot_warming.compare_exchange_strong (expected, true, std::memory_order_acq_rel))
      {
	return;
      }
    struct WarmGuard
    {
      VectorIndexHandle *h;
      ~WarmGuard () noexcept
      {
	h->snapshot_warming.store (false, std::memory_order_release);
      }
    } warm_guard { handle.get () };

    try
      {
	if (cache->get_snapshot (handle->index_id) != nullptr || handle->get_store () != store_pin)
	  {
	    return;
	  }

	const uint64_t seq_before = handle->dml_commit_seq.load (std::memory_order_seq_cst);
	const uint64_t epoch_before = cache->get_index_epoch (handle->index_id);

	vector_index_meta meta;
	if (store_pin->read_meta (thread_p, meta) != NO_ERROR || meta.entry_node_id == INVALID_NODE_ID)
	  {
	    return;
	  }

	std::shared_ptr<FlatGraphSnapshot> snap;
	bool too_large = false;
	if (HnswEngine::build_snapshot_from_store (thread_p, *store_pin, meta, max_bytes, snap, &too_large) != NO_ERROR)
	  {
	    return;
	  }
	if (snap == nullptr)
	  {
	    if (too_large)
	      {
		handle->snapshot_skip_max_bytes.store (max_bytes, std::memory_order_release);
		handle->snapshot_skip_epoch.store (cur_ver_epoch, std::memory_order_release);
	      }
	    return;
	  }

	/* Linearizable install under snapshot_install_mu: serialized against on_tran_commit()'s
	 * dml_commit_seq++ (which runs BEFORE delta->publish_to_cache()), guaranteeing zero lost
	 * dirty bits and zero stale snapshot installs. */
	std::lock_guard<std::mutex> lk (handle->snapshot_install_mu);
	if (handle->get_store () == store_pin
	    && handle->rebuild_or_swap_active.load (std::memory_order_seq_cst) == 0
	    && handle->dml_commit_seq.load (std::memory_order_seq_cst) == seq_before
	    && cache->get_index_epoch (handle->index_id) == epoch_before
	    && cache->get_snapshot (handle->index_id) == nullptr)
	  {
	    cache->put_meta (meta);
	    handle->version_epoch.store (meta.version_epoch, std::memory_order_release);
	    if (!cache->put_snapshot (handle->index_id, std::move (snap)))
	      {
		handle->snapshot_skip_max_bytes.store (max_bytes, std::memory_order_release);
		handle->snapshot_skip_epoch.store (cur_ver_epoch, std::memory_order_release);
	      }
	  }
      }
    catch (...)
      {
      }
  }

  void
  VectorIndexManager::get_tx_sparse_overlay (int tran_index, uint64_t index_id,
					     std::unordered_set<uint64_t> &out_deleted,
					     std::unordered_map<uint64_t, sparse_vector> &out_inserted) noexcept
  {
    out_deleted.clear ();
    out_inserted.clear ();
    try
      {
	std::lock_guard<std::mutex> lk (tx_mu_);
	auto it = tx_deltas_.find (tran_index);
	if (it == tx_deltas_.end ())
	  {
	    return;
	  }
	for (const auto &op : it->second.sparse_ops)
	  {
	    if (op.index_id != index_id)
	      {
		continue;
	      }
	    if (op.is_delete)
	      {
		out_inserted.erase (op.oid_u64);
		out_deleted.insert (op.oid_u64);
	      }
	    else
	      {
		out_deleted.erase (op.oid_u64);
		out_inserted[op.oid_u64] = op.vec;
	      }
	  }
      }
    catch (...)
      {
      }
  }

  int
  VectorIndexManager::get_stats_json (cubthread::entry *thread_p, const char *index_name,
				      std::string &out_json) noexcept
  {
    try
      {
	ensure_catalog_loaded (thread_p);

	VectorGraphCache *cache = vector_graph_cache_get ();
	VectorGraphCache::stats_snapshot cs = { 0, 0, 0, 0 };
	size_t cache_max = 0;
	if (cache != nullptr)
	  {
	    cs = cache->get_stats ();
	    cache_max = cache->max_bytes ();
	  }
	const uint64_t total_lookups = cs.hits + cs.misses;
	const double hit_ratio = (total_lookups > 0)
				 ? (static_cast<double> (cs.hits) / static_cast<double> (total_lookups))
				 : 0.0;
	const char *isa = get_simd_ops ().isa_name;
	const bool f16c_on = has_f16c_runtime ();

	auto format_json = [] (std::string &dst, const char *fmt, ...) -> void
	{
	  va_list ap1;
	  va_start (ap1, fmt);
	  va_list ap2;
	  va_copy (ap2, ap1);
	  int need = std::vsnprintf (nullptr, 0, fmt, ap1);
	  va_end (ap1);
	  if (need <= 0)
	    {
	      va_end (ap2);
	      dst.clear ();
	      return;
	    }
	  std::vector<char> tmp (static_cast<size_t> (need) + 1u);
	  std::vsnprintf (tmp.data (), tmp.size (), fmt, ap2);
	  va_end (ap2);
	  dst.assign (tmp.data (), static_cast<size_t> (need));
	};

	if (index_name == nullptr || index_name[0] == '\0' || std::strcmp (index_name, "*") == 0)
	  {
	    size_t n_idx = 0;
	    {
	      std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	      n_idx = by_id_.size ();
	    }
	    format_json (out_json,
			 "{\"registered_indexes\":%zu,\"simd_isa\":\"%s\",\"f16c_enabled\":%s,"
			 "\"cache_used_bytes\":%zu,\"cache_max_bytes\":%zu,"
			 "\"cache_hits\":%llu,\"cache_misses\":%llu,"
			 "\"cache_evictions\":%llu,\"cache_hit_ratio\":%.4f}",
			 n_idx, isa, f16c_on ? "true" : "false", cs.used_bytes, cache_max,
			 static_cast<unsigned long long> (cs.hits),
			 static_cast<unsigned long long> (cs.misses),
			 static_cast<unsigned long long> (cs.evictions),
			 hit_ratio);
	    return NO_ERROR;
	  }

	std::shared_ptr<VectorIndexHandle> handle;
	{
	  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	  auto it = by_name_.find (index_name);
	  if (it != by_name_.end ())
	    {
	      handle = it->second;
	    }
	  else
	    {
	      for (const auto &kv : by_name_)
		{
		  if (strcasecmp (kv.first.c_str (), index_name) == 0)
		    {
		      handle = kv.second;
		      break;
		    }
		}
	    }
	}

	if (handle == nullptr)
	  {
	    std::string esc_req = escape_json_str (index_name);
	    format_json (out_json, "{\"found\":false,\"index_name\":\"%s\"}", esc_req.c_str ());
	    return NO_ERROR;
	  }

	std::string esc_idx_name = escape_json_str (handle->index_name);

	if (handle->is_partition_parent)
	  {
	    std::vector<std::shared_ptr<VectorIndexHandle>> children;
	    {
	      std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	      for (const auto &kv : by_id_)
		{
		  if (kv.second != nullptr && !kv.second->is_partition_parent
		      && kv.second->parent_index_id == handle->index_id)
		    {
		      children.push_back (kv.second);
		    }
		}
	    }
	    int64_t total_live = 0;
	    int64_t total_tomb = 0;
	    for (const auto &ch : children)
	      {
		if (ch->is_sparse && ch->sparse_index != nullptr)
		  {
		    ensure_sparse_warmed (thread_p, ch);
		    total_live += static_cast<int64_t> (ch->sparse_index->live_doc_count ());
		  }
		else if (auto ch_st = ch->get_store ())
		  {
		    int64_t l0 = 0, t0 = 0, up = 0;
		    (void) ch_st->scan_node_health (thread_p, l0, t0, up);
		    total_live += l0;
		    total_tomb += t0;
		  }
	      }
	    std::string esc_filter = escape_json_str (handle->filter_sql);
	    const double tomb_ratio = (total_live + total_tomb > 0)
				      ? (static_cast<double> (total_tomb) / static_cast<double> (total_live + total_tomb))
				      : 0.0;
	    format_json (out_json,
			 "{\"found\":true,\"index_id\":%llu,\"index_name\":\"%s\","
			 "\"index_type\":\"%s\",\"dim\":%u,\"metric\":\"%s\",\"quantization\":\"%s\","
			 "\"is_partition_parent\":true,\"partition_count\":%zu,"
			 "\"is_partial\":%s,\"filter_sql\":\"%s\","
			 "\"live_nodes\":%lld,\"tombstone_nodes\":%lld,\"tombstone_ratio\":%.4f,"
			 "\"simd_isa\":\"%s\",\"f16c_enabled\":%s}",
			 static_cast<unsigned long long> (handle->index_id),
			 esc_idx_name.c_str (),
			 handle->is_sparse ? "SPARSE_INV" : "HNSW",
			 static_cast<unsigned> (handle->dim),
			 metric_to_str (handle->metric),
			 quant_to_str (handle->quantization),
			 children.size (),
			 handle->is_partial ? "true" : "false",
			 esc_filter.c_str (),
			 static_cast<long long> (total_live),
			 static_cast<long long> (total_tomb),
			 tomb_ratio,
			 isa, f16c_on ? "true" : "false");
	    return NO_ERROR;
	  }

	auto h_store = handle->get_store ();
	if (h_store == nullptr)
	  {
	    format_json (out_json, "{\"found\":false,\"index_name\":\"%s\"}", esc_idx_name.c_str ());
	    return NO_ERROR;
	  }

	if (handle->is_sparse && handle->sparse_index != nullptr)
	  {
	    ensure_sparse_warmed (thread_p, handle);
	    std::string esc_filter = escape_json_str (handle->filter_sql);
	    format_json (out_json,
			 "{\"found\":true,\"index_id\":%llu,\"index_name\":\"%s\","
			 "\"index_type\":\"SPARSE_INV\",\"dim\":%u,\"metric\":\"%s\","
			 "\"quantization\":\"SPARSE_FP32\",\"storage_version\":1,"
			 "\"storage_backend\":\"AUX_TABLE\","
			 "\"is_partial\":%s,\"filter_sql\":\"%s\","
			 "\"live_nodes\":%zu,\"posting_terms\":%zu,"
			 "\"tombstone_nodes\":0,\"tombstone_ratio\":0.0000,\"recommend_rebuild\":false,"
			 "\"simd_isa\":\"%s\",\"f16c_enabled\":%s,"
			 "\"cache_used_bytes\":%zu,\"cache_max_bytes\":%zu,"
			 "\"cache_hits\":%llu,\"cache_misses\":%llu,"
			 "\"cache_evictions\":%llu,\"cache_hit_ratio\":%.4f}",
			 static_cast<unsigned long long> (handle->index_id),
			 esc_idx_name.c_str (),
			 static_cast<unsigned> (handle->sparse_max_dim.load (std::memory_order_relaxed)),
			 metric_to_str (handle->metric),
			 handle->is_partial ? "true" : "false",
			 esc_filter.c_str (),
			 handle->sparse_index->live_doc_count (),
			 handle->sparse_index->posting_term_count (),
			 isa, f16c_on ? "true" : "false",
			 cs.used_bytes, cache_max,
			 static_cast<unsigned long long> (cs.hits),
			 static_cast<unsigned long long> (cs.misses),
			 static_cast<unsigned long long> (cs.evictions),
			 hit_ratio);
	    return NO_ERROR;
	  }

	vector_index_meta meta;
	meta.index_id = handle->index_id;
	meta.dim = handle->dim;
	meta.metric = handle->metric;
	meta.m = handle->m;
	meta.ef_construction = handle->ef_construction;
	meta.quantization = handle->quantization;
	(void) h_store->read_meta (thread_p, meta);

	int64_t live_l0 = 0;
	int64_t tomb_l0 = 0;
	int64_t upper_nodes = 0;
	(void) h_store->scan_node_health (thread_p, live_l0, tomb_l0, upper_nodes);

	const int64_t total_l0 = live_l0 + tomb_l0;
	const double tomb_ratio = (total_l0 > 0)
				  ? (static_cast<double> (tomb_l0) / static_cast<double> (total_l0))
				  : 0.0;
	const bool recommend_rebuild = (tomb_ratio >= 0.25 && tomb_l0 >= 10);

	IVectorIndexStore::direct_page_stats dp_stats;
	const bool has_dp = h_store->get_direct_page_stats (dp_stats);
	IVectorIndexStore::split_storage_stats split_stats;
	h_store->get_split_storage_stats (split_stats);
	const uint16_t pq_sub = (meta.pq_codebook != nullptr && meta.pq_codebook->is_valid ())
				? meta.pq_codebook->m_sub () : 0;
	const double pq_ratio = (meta.pq_codebook != nullptr && meta.pq_codebook->is_valid ())
				? meta.pq_codebook->compression_ratio () : 0.0;

	const bool has_flat_snap = (cache != nullptr && cache->get_snapshot (handle->index_id) != nullptr);
	std::string esc_filter = escape_json_str (handle->filter_sql);
	format_json (out_json,
		     "{\"found\":true,\"index_id\":%llu,\"index_name\":\"%s\","
		     "\"index_type\":\"HNSW\",\"dim\":%u,\"metric\":\"%s\",\"quantization\":\"%s\","
		     "\"storage_version\":%u,\"storage_backend\":\"%s\","
		     "\"storage_format_ver\":%u,\"split_vec_table\":%s,"
		     "\"split_vec_writes\":%llu,\"split_edge_only_updates\":%llu,"
		     "\"m\":%u,\"ef_construction\":%u,"
		     "\"is_partial\":%s,\"filter_sql\":\"%s\","
		     "\"streaming_build\":%s,\"parallel_threads\":%d,"
		     "\"rebuild_in_progress\":%s,\"rebuild_phase\":\"%s\","
		     "\"entry_node_id\":%lld,\"max_level\":%d,\"next_node_id\":%lld,"
		     "\"version_epoch\":%llu,\"flat_snapshot_installed\":%s,"
		     "\"live_nodes\":%lld,\"tombstone_nodes\":%lld,\"upper_level_nodes\":%lld,"
		     "\"tombstone_ratio\":%.4f,\"recommend_rebuild\":%s,"
		     "\"pq_subspaces\":%u,\"pq_compression_ratio\":%.2f,"
		     "\"slot_dir_entries\":%llu,\"slot_dir_hits\":%llu,\"slot_dir_misses\":%llu,"
		     "\"batch_page_sorts\":%llu,"
		     "\"simd_isa\":\"%s\",\"f16c_enabled\":%s,"
		     "\"cache_used_bytes\":%zu,\"cache_max_bytes\":%zu,"
		     "\"cache_hits\":%llu,\"cache_misses\":%llu,"
		     "\"cache_evictions\":%llu,\"cache_hit_ratio\":%.4f,"
		     "\"ha_incremental_evictions\":%llu,\"ha_full_invalidations\":%llu}",
		     static_cast<unsigned long long> (handle->index_id),
		     esc_idx_name.c_str (),
		     static_cast<unsigned> (handle->dim),
		     metric_to_str (handle->metric),
		     quant_to_str (handle->quantization),
		     static_cast<unsigned> (h_store->storage_version ()),
		     h_store->storage_backend_name (),
		     static_cast<unsigned> (split_stats.storage_format_ver),
		     split_stats.split_vec_table ? "true" : "false",
		     static_cast<unsigned long long> (split_stats.split_vec_writes),
		     static_cast<unsigned long long> (split_stats.split_edge_only_updates),
		     static_cast<unsigned> (handle->m),
		     static_cast<unsigned> (handle->ef_construction),
		     handle->is_partial ? "true" : "false",
		     esc_filter.c_str (),
		     handle->streaming_build ? "true" : "false",
		     handle->parallel_threads,
		     handle->rebuild_in_progress.load (std::memory_order_acquire) ? "true" : "false",
		     rebuild_phase_to_str (handle->rebuild_phase.load (std::memory_order_acquire)),
		     static_cast<long long> (meta.entry_node_id),
		     static_cast<int> (meta.max_level),
		     static_cast<long long> (meta.next_node_id),
		     static_cast<unsigned long long> (meta.version_epoch),
		     has_flat_snap ? "true" : "false",
		     static_cast<long long> (live_l0),
		     static_cast<long long> (tomb_l0),
		     static_cast<long long> (upper_nodes),
		     tomb_ratio,
		     recommend_rebuild ? "true" : "false",
		     static_cast<unsigned> (pq_sub),
		     pq_ratio,
		     static_cast<unsigned long long> (has_dp ? dp_stats.slot_dir_entries : 0),
		     static_cast<unsigned long long> (has_dp ? dp_stats.slot_dir_hits : 0),
		     static_cast<unsigned long long> (has_dp ? dp_stats.slot_dir_misses : 0),
		     static_cast<unsigned long long> (has_dp ? dp_stats.batch_page_sorts : 0),
		     isa, f16c_on ? "true" : "false",
		     cs.used_bytes, cache_max,
		     static_cast<unsigned long long> (cs.hits),
		     static_cast<unsigned long long> (cs.misses),
		     static_cast<unsigned long long> (cs.evictions),
		     hit_ratio,
		     static_cast<unsigned long long> (handle->ha_incremental_evictions.load (std::memory_order_relaxed)),
		     static_cast<unsigned long long> (handle->ha_full_invalidations.load (std::memory_order_relaxed)));
	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  std::shared_ptr<TxVectorDelta>
  VectorIndexManager::get_or_create_tx_delta (int tran_index)
  {
    std::lock_guard<std::mutex> lk (tx_mu_);
    auto &entry = tx_deltas_[tran_index];
    if (entry.delta == nullptr)
      {
	entry.delta = std::make_shared<TxVectorDelta> ();
      }
    return entry.delta;
  }

  std::shared_ptr<TxVectorDelta>
  VectorIndexManager::find_tx_delta (int tran_index) noexcept
  {
    try
      {
	std::lock_guard<std::mutex> lk (tx_mu_);
	auto it = tx_deltas_.find (tran_index);
	return (it != tx_deltas_.end ()) ? it->second.delta : nullptr;
      }
    catch (...)
      {
	return nullptr;
      }
  }

  void
  VectorIndexManager::on_tran_commit (int tran_index) noexcept
  {
    try
      {
	std::shared_ptr<TxVectorDelta> delta;
	std::vector<SparseTxOp> sparse_ops;
	std::vector<VectorIndexHandle::ShadowCaptureOp> shadow_ops;
	std::vector<PendingStoreSwap> pending_swaps;
	{
	  std::lock_guard<std::mutex> lk (tx_mu_);
	  auto it = tx_deltas_.find (tran_index);
	  if (it == tx_deltas_.end ())
	    {
	      return;
	    }
	  delta = std::move (it->second.delta);
	  sparse_ops = std::move (it->second.sparse_ops);
	  shadow_ops = std::move (it->second.shadow_ops);
	  pending_swaps = std::move (it->second.pending_swaps);
	  tx_deltas_.erase (it);
	}
	for (auto &ps : pending_swaps)
	  {
	    std::shared_ptr<VectorIndexHandle> h = ps.handle;
	    if (h == nullptr)
	      {
		std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
		auto hit = by_id_.find (ps.index_id);
		if (hit != by_id_.end ())
		  {
		    h = hit->second;
		  }
	      }
	    if (h != nullptr)
	      {
		h->commit_pending_swap ();
		std::lock_guard<std::mutex> slk (h->snapshot_install_mu);
		h->dml_commit_seq.fetch_add (1, std::memory_order_seq_cst);
		h->snapshot_skip_epoch.store (0, std::memory_order_release);
		if (VectorGraphCache *vcache = vector_graph_cache_get ())
		  {
		    vcache->invalidate_index (ps.index_id);
		    if (ps.has_new_meta)
		      {
			vcache->put_meta (ps.new_meta);
		      }
		    if (ps.new_snap != nullptr)
		      {
			vcache->put_snapshot (ps.index_id, std::move (ps.new_snap));
		      }
		  }
		/* H-10: Swap transaction is now committed and new FlatGraphSnapshot installed;
		 * re-enable lock-free fast-path readers. */
		h->rebuild_or_swap_active.fetch_sub (1, std::memory_order_seq_cst);
	      }
	    else if (VectorGraphCache *vcache = vector_graph_cache_get ())
	      {
		vcache->invalidate_index (ps.index_id);
	      }
	  }
	if (delta != nullptr && !delta->empty ())
	  {
	    std::vector<uint64_t> affected_ids;
	    delta->collect_affected_index_ids (affected_ids);
	    if (!affected_ids.empty ())
	      {
		std::vector<std::shared_ptr<VectorIndexHandle>> affected_handles;
		{
		  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
		  for (uint64_t aid : affected_ids)
		    {
		      auto hit = by_id_.find (aid);
		      if (hit != by_id_.end () && hit->second != nullptr)
			{
			  affected_handles.push_back (hit->second);
			}
		    }
		}
		/* Phase 5-A: Bump dml_commit_seq under snapshot_install_mu BEFORE publish_to_cache()
		 * so concurrent try_warm_flat_snapshot() is strictly linearizable. */
		for (const auto &ah : affected_handles)
		  {
		    std::lock_guard<std::mutex> slk (ah->snapshot_install_mu);
		    ah->dml_commit_seq.fetch_add (1, std::memory_order_seq_cst);
		  }
	      }
	    if (vector_graph_cache_get () != nullptr)
	      {
		delta->publish_to_cache (vector_graph_cache_get ());
	      }
	  }
	if (!shadow_ops.empty () && active_rebuilds_.load (std::memory_order_acquire) > 0)
	  {
	    for (auto &sop : shadow_ops)
	      {
		std::shared_ptr<VectorIndexHandle> h;
		{
		  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
		  auto hit = by_id_.find (sop.index_id);
		  if (hit != by_id_.end ())
		    {
		      h = hit->second;
		    }
		}
		if (h != nullptr && h->capture_active.load (std::memory_order_acquire))
		  {
		    std::lock_guard<std::mutex> clk (h->capture_mu);
		    if (h->capture_active.load (std::memory_order_acquire))
		      {
			h->capture_queue.push_back (std::move (sop));
		      }
		  }
	      }
	  }
	for (const auto &op : sparse_ops)
	  {
	    std::shared_ptr<VectorIndexHandle> h;
	    {
	      std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	      auto hit = by_id_.find (op.index_id);
	      if (hit != by_id_.end ())
		{
		  h = hit->second;
		}
	    }
	    if (h != nullptr && h->is_sparse && h->sparse_index != nullptr)
	      {
		/* Serialize with ensure_sparse_warmed() so build_from_items() never overwrites committed ops. */
		std::lock_guard<std::mutex> wlk (h->sparse_warm_mu);
		if (h->sparse_warmed.load (std::memory_order_acquire))
		  {
		    if (op.is_delete)
		      {
			h->sparse_index->remove_doc (vec_oid::unpack_u64 (op.oid_u64));
		      }
		    else
		      {
			h->sparse_index->upsert_doc (vec_oid::unpack_u64 (op.oid_u64), op.vec);
		      }
		  }
	      }
	  }
      }
    catch (...)
      {
      }
  }

  void
  VectorIndexManager::on_tran_abort (int tran_index) noexcept
  {
    try
      {
	std::shared_ptr<TxVectorDelta> delta;
	std::vector<uint64_t> to_invalidate;
	std::vector<PendingStoreSwap> pending_swaps;
	{
	  std::lock_guard<std::mutex> lk (tx_mu_);
	  auto it = tx_deltas_.find (tran_index);
	  if (it == tx_deltas_.end ())
	    {
	      return;
	    }
	  delta = std::move (it->second.delta);
	  to_invalidate = std::move (it->second.invalidate_on_abort);
	  pending_swaps = std::move (it->second.pending_swaps);
	  tx_deltas_.erase (it);
	}
	if (!pending_swaps.empty ())
	  {
	    std::unique_lock<std::shared_mutex> reg_lock (reg_mu_);
	    for (const auto &ps : pending_swaps)
	      {
		std::shared_ptr<VectorIndexHandle> h;
		auto hit = by_id_.find (ps.index_id);
		if (hit != by_id_.end () && hit->second != nullptr)
		  {
		    h = hit->second;
		    if (!OID_ISNULL (&h->meta_cls_oid))
		      {
			aux_oid_to_ref_.erase (pack_oid (h->meta_cls_oid));
		      }
		    if (!OID_ISNULL (&h->vec_cls_oid))
		      {
			aux_oid_to_ref_.erase (pack_oid (h->vec_cls_oid));
		      }
		    if (!OID_ISNULL (&h->graph_cls_oid))
		      {
			aux_oid_to_ref_.erase (pack_oid (h->graph_cls_oid));
		      }
		    COPY_OID (&h->meta_cls_oid, &ps.old_meta_cls_oid);
		    COPY_OID (&h->vec_cls_oid, &ps.old_vec_cls_oid);
		    COPY_OID (&h->graph_cls_oid, &ps.old_graph_cls_oid);
		    if (!OID_ISNULL (&h->meta_cls_oid))
		      {
			aux_oid_to_ref_[pack_oid (h->meta_cls_oid)] = AuxTableRef { ps.index_id, AuxTableKind::META };
		      }
		    if (!OID_ISNULL (&h->vec_cls_oid))
		      {
			aux_oid_to_ref_[pack_oid (h->vec_cls_oid)] = AuxTableRef { ps.index_id, AuxTableKind::VEC };
		      }
		    if (!OID_ISNULL (&h->graph_cls_oid))
		      {
			aux_oid_to_ref_[pack_oid (h->graph_cls_oid)] = AuxTableRef { ps.index_id, AuxTableKind::GRAPH };
		      }
		    h->meta_table = ps.old_meta_table;
		    h->graph_table = ps.old_graph_table;
		    h->version_epoch.store (ps.old_epoch, std::memory_order_release);
		    h->abort_pending_swap ();
		  }
		else if (ps.handle != nullptr)
		  {
		    h = ps.handle;
		    h->abort_pending_swap ();
		  }
		if (h != nullptr)
		  {
		    /* H-10: Swap transaction aborted and old store restored; re-enable fast-path readers. */
		    h->rebuild_or_swap_active.fetch_sub (1, std::memory_order_seq_cst);
		  }
	      }
	  }
	if (delta != nullptr)
	  {
	    delta->discard ();
	  }
	if (!to_invalidate.empty ())
	  {
	    for (uint64_t idx_id : to_invalidate)
	      {
		std::shared_ptr<IVectorIndexStore> store_pin;
		{
		  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
		  auto hit = by_id_.find (idx_id);
		  if (hit != by_id_.end () && hit->second != nullptr)
		    {
		      store_pin = hit->second->get_store ();
		    }
		}
		if (store_pin != nullptr)
		  {
		    /* H-8: Clear any lazily resolved uncommitted BTIDs or slot directory entries on abort. */
		    store_pin->invalidate_local_cache ();
		  }
		if (vector_graph_cache_get () != nullptr)
		  {
		    vector_graph_cache_get ()->invalidate_index (idx_id);
		  }
	      }
	  }
      }
    catch (...)
      {
      }
  }

  void
  VectorIndexManager::on_savepoint (int tran_index, const char *savepoint_name) noexcept
  {
    if (savepoint_name == nullptr || !has_any_index ())
      {
	return;
      }
    try
      {
	std::lock_guard<std::mutex> lk (tx_mu_);
	auto &entry = tx_deltas_[tran_index];
	if (entry.delta == nullptr)
	  {
	    entry.delta = std::make_shared<TxVectorDelta> ();
	  }
	SavepointMark mark;
	mark.name = savepoint_name;
	mark.delta_mark = entry.delta->create_savepoint ();
	mark.sparse_mark = entry.sparse_ops.size ();
	mark.shadow_mark = entry.shadow_ops.size ();
	entry.savepoints.push_back (std::move (mark));
      }
    catch (...)
      {
      }
  }

  void
  VectorIndexManager::on_rollback_savepoint (int tran_index, const char *savepoint_name) noexcept
  {
    if (savepoint_name == nullptr)
      {
	return;
      }
    try
      {
	std::lock_guard<std::mutex> lk (tx_mu_);
	auto it = tx_deltas_.find (tran_index);
	if (it == tx_deltas_.end () || it->second.delta == nullptr)
	  {
	    return;
	  }
	auto &sps = it->second.savepoints;
	for (auto rit = sps.rbegin (); rit != sps.rend (); ++rit)
	  {
	    if (rit->name == savepoint_name)
	      {
		it->second.delta->rollback_to_savepoint (rit->delta_mark);
		if (rit->sparse_mark < it->second.sparse_ops.size ())
		  {
		    it->second.sparse_ops.resize (rit->sparse_mark);
		  }
		if (rit->shadow_mark < it->second.shadow_ops.size ())
		  {
		    it->second.shadow_ops.resize (rit->shadow_mark);
		  }
		/* Keep savepoint_name itself (SQL allows repeated ROLLBACK TO SAVEPOINT sp1),
		 * removing only inner savepoints declared after it. */
		sps.erase (rit.base (), sps.end ());
		break;
	      }
	  }
      }
    catch (...)
      {
      }
  }

  bool
  VectorIndexManager::check_and_invalidate_aux_table (cubthread::entry *thread_p, const OID &class_oid,
						      const OID &inst_oid, RECDES *recdes, bool is_delete) noexcept
  {
    if (!has_any_index ())
      {
	return false;
      }
    try
      {
	AuxTableRef ref;
	std::shared_ptr<VectorIndexHandle> handle;
	std::shared_ptr<IVectorIndexStore> store_pin;
	{
	  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	  auto it = aux_oid_to_ref_.find (pack_oid (class_oid));
	  if (it == aux_oid_to_ref_.end ())
	    {
	      return false;
	    }
	  ref = it->second;
	  auto hit = by_id_.find (ref.index_id);
	  if (hit != by_id_.end () && hit->second != nullptr)
	    {
	      handle = hit->second;
	      store_pin = handle->get_store ();
	    }
	}

	VectorGraphCache *cache = vector_graph_cache_get ();

	/* Linearize with any concurrent Standby cold-warmup (try_warm_flat_snapshot) under Level 4 lock
	 * BEFORE mutating cache/snapshot dirty bits (Level 5), guaranteeing zero stale snapshot installs. */
	if (handle != nullptr)
	  {
	    std::lock_guard<std::mutex> slk (handle->snapshot_install_mu);
	    handle->dml_commit_seq.fetch_add (1, std::memory_order_acq_rel);
	  }

	int meta_blob_attr = -1;
	int graph_key_attr = -1;
	int vec_id_attr = -1;
	const bool has_attrs = (store_pin != nullptr
				&& store_pin->get_aux_attr_ids (meta_blob_attr, graph_key_attr, &vec_id_attr));

	/* Incremental path A: _graph INSERT/UPDATE -> evict single node & mark single dirty bit,
	 * keeping FlatGraphSnapshot, 64-shard LRU, and DirectPage slot_dir intact. */
	if (!is_delete && ref.kind == AuxTableKind::GRAPH && recdes != nullptr && has_attrs)
	  {
	    int16_t level = -1;
	    node_id_t node_id = INVALID_NODE_ID;
	    if (AuxTableVectorStore::extract_graph_node_key_from_recdes (
		    thread_p, class_oid, static_cast<ATTR_ID> (graph_key_attr), inst_oid, recdes, level, node_id))
	      {
		store_pin->invalidate_node_slot_cache (level, node_id);
		if (cache != nullptr)
		  {
		    cache->evict_node (ref.index_id, level, node_id);
		  }
		if (handle != nullptr)
		  {
		    handle->ha_incremental_evictions.fetch_add (1, std::memory_order_relaxed);
		  }
		return true;
	      }
	  }

	/* Incremental path A2: write-once _vec INSERT on HA standby -> evict single level-0 node cleanly. */
	if (!is_delete && ref.kind == AuxTableKind::VEC && recdes != nullptr && has_attrs && vec_id_attr >= 0)
	  {
	    node_id_t node_id = INVALID_NODE_ID;
	    if (AuxTableVectorStore::extract_vec_node_id_from_recdes (
		    thread_p, class_oid, static_cast<ATTR_ID> (vec_id_attr), inst_oid, recdes, node_id))
	      {
		if (cache != nullptr)
		  {
		    cache->evict_node (ref.index_id, 0, node_id);
		  }
		if (handle != nullptr)
		  {
		    handle->ha_incremental_evictions.fetch_add (1, std::memory_order_relaxed);
		  }
		return true;
	      }
	  }

	/* Incremental path B: _meta INSERT/UPDATE with unchanged version_epoch (normal DML) ->
	 * evict only cached meta_map entry so FlatGraphSnapshot & node cache remain alive. */
	if (!is_delete && ref.kind == AuxTableKind::META && recdes != nullptr && has_attrs && handle != nullptr)
	  {
	    uint64_t new_epoch = 0;
	    if (AuxTableVectorStore::extract_meta_epoch_from_recdes (
		    thread_p, class_oid, static_cast<ATTR_ID> (meta_blob_attr), inst_oid, recdes, new_epoch))
	      {
		uint64_t expected_epoch = handle->version_epoch.load (std::memory_order_acquire);
		if (cache != nullptr)
		  {
		    auto snap = cache->get_snapshot (ref.index_id);
		    if (snap != nullptr)
		      {
			expected_epoch = snap->version_epoch;
		      }
		  }
		if (new_epoch == expected_epoch)
		  {
		    if (cache != nullptr)
		      {
			cache->evict_meta (ref.index_id);
		      }
		    handle->ha_incremental_evictions.fetch_add (1, std::memory_order_relaxed);
		    return true;
		  }
	      }
	  }

	/* Conservative fallback: DELETE, version_epoch change (REBUILD/COMPACT/empty-init), or parse failure. */
	if (store_pin != nullptr)
	  {
	    store_pin->invalidate_local_cache ();
	  }
	if (ref.index_id != 0 && cache != nullptr)
	  {
	    cache->invalidate_index (ref.index_id);
	  }
	if (handle != nullptr)
	  {
	    handle->snapshot_skip_epoch.store (0, std::memory_order_release);
	    handle->ha_full_invalidations.fetch_add (1, std::memory_order_relaxed);
	  }
	return true;
      }
    catch (...)
      {
	return false;
      }
  }

  void
  VectorIndexManager::invalidate_sparse_for_ha_applier (const OID &class_oid) noexcept
  {
    if (!has_any_index ())
      {
	return;
      }
    try
      {
	std::vector<std::shared_ptr<VectorIndexHandle>> handles;
	{
	  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	  auto it = by_class_.find (pack_oid (class_oid));
	  if (it == by_class_.end ())
	    {
	      return;
	    }
	  handles = it->second;
	}
	for (const auto &h : handles)
	  {
	    if (h != nullptr && h->is_sparse && h->sparse_index != nullptr)
	      {
		std::lock_guard<std::mutex> slk (h->sparse_warm_mu);
		h->sparse_warmed.store (false, std::memory_order_release);
	      }
	  }
      }
    catch (...)
      {
      }
  }

  static int
  acquire_active_store_for_write (cubthread::entry *thread_p,
				  const std::shared_ptr<VectorIndexHandle> &h,
				  std::shared_ptr<IVectorIndexStore> &out_store) noexcept
  {
    for (int attempt = 0; attempt < 8; ++attempt)
      {
	auto cur_store = h->get_store ();
	if (cur_store == nullptr)
	  {
	    return ER_FAILED;
	  }
	/* 1. Acquire IX_LOCK on meta -> graph aux classes FIRST (no page I/O) so writers
	 *    waiting across REBUILD CONCURRENTLY never touch freed sectors of dropped old tables. */
	int err = cur_store->acquire_class_write_lock (thread_p);
	if (h->get_store () != cur_store)
	  {
	    if (err != NO_ERROR)
	      {
		er_clear ();
	      }
	    continue;
	  }
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	/* 2. Now cur_store is guaranteed committed & pinned against DROP TABLE until our tx ends. */
	err = cur_store->acquire_write_lock (thread_p);
	/* If a concurrent REBUILD CONCURRENTLY swapped the active store while we waited,
	 * clear any error on the dropped old store and retry against the newly active shadow store. */
	if (h->get_store () != cur_store)
	  {
	    if (err != NO_ERROR)
	      {
		er_clear ();
	      }
	    continue;
	  }
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	out_store = std::move (cur_store);
	return NO_ERROR;
      }
    return ER_FAILED;
  }

  int
  VectorIndexManager::on_row_insert (cubthread::entry *thread_p, const OID &class_oid,
				     const OID &inst_oid, RECDES *recdes) noexcept
  {
    if (ScopedAuxWriteGuard::is_active () || (thread_p != nullptr && thread_p->type == TT_LOADDB))
      {
	return NO_ERROR;
      }

    try
      {
	ensure_catalog_loaded (thread_p);
	if (!has_any_index ())
	  {
	    return NO_ERROR;
	  }

	/* If HA applylogdb wrote directly to an auxiliary table, incrementally evict affected node/meta. */
	if (check_and_invalidate_aux_table (thread_p, class_oid, inst_oid, recdes, false))
	  {
	    return NO_ERROR;
	  }
	/* On HA standby, applylogdb replays aux table rows directly from master WAL; never double-maintain. */
	if (thread_p != nullptr && LOG_CHECK_LOG_APPLIER (thread_p))
	  {
	    invalidate_sparse_for_ha_applier (class_oid);
	    return NO_ERROR;
	  }

	std::vector<std::shared_ptr<VectorIndexHandle>> handles;
	{
	  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	  auto it = by_class_.find (pack_oid (class_oid));
	  if (it == by_class_.end ())
	    {
	      return NO_ERROR;
	    }
	  handles = it->second;
	}

	const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
	auto delta = get_or_create_tx_delta (tran_index);
	const vec_oid row_oid = to_vec_oid (inst_oid);

	for (const auto &h : handles)
	  {
	    if (h->is_partition_parent)
	      {
		continue;
	      }
	    if (h->is_partial && h->filter_expr != nullptr
		&& !h->filter_expr->eval_on_recdes (thread_p, class_oid, inst_oid, recdes))
	      {
		continue; /* Row does not satisfy partial index WHERE predicate */
	      }
	    if (h->is_sparse)
	      {
		sparse_vector sv;
		if (!extract_sparse_from_recdes (thread_p, class_oid, inst_oid, h->attr_id, recdes, sv))
		  {
		    continue;
		  }
		if (h->sparse_max_dim.load (std::memory_order_relaxed) == 0)
		  {
		    h->sparse_max_dim.store (sv.max_dim, std::memory_order_relaxed);
		  }
		std::lock_guard<std::mutex> lk (tx_mu_);
		tx_deltas_[tran_index].sparse_ops.push_back ({ h->index_id, row_oid.pack_u64 (), false, std::move (sv) });
		continue;
	      }
	    std::vector<float> vec;
	    VecDecodeStatus dst = VecDecodeStatus::OK;
	    uint16_t actual_dim = 0;
	    if (!extract_vector_from_recdes (thread_p, class_oid, inst_oid, h->attr_id, h->dim, recdes, vec,
					     &dst, &actual_dim))
	      {
		if (dst == VecDecodeStatus::DIM_MISMATCH)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_DIMENSION_MISMATCH, 2,
			    static_cast<int> (h->dim), static_cast<int> (actual_dim));
		    return ER_VECTOR_DIMENSION_MISMATCH;
		  }
		continue; /* NULL vector is not indexed */
	      }
	    std::shared_ptr<IVectorIndexStore> cur_store;
	    int err = acquire_active_store_for_write (thread_p, h, cur_store);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    const int cfg_dml_ef = prm_get_integer_value (PRM_ID_VECTOR_DML_EF_CONSTRUCTION);
	    const uint16_t dml_ef = static_cast<uint16_t> (std::max (0, std::min (cfg_dml_ef, 1000)));
	    err = HnswEngine::insert_node (thread_p, *cur_store, vector_graph_cache_get (), delta.get (),
					   row_oid, vec.data (), h->dim, nullptr, dml_ef);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    {
	      std::lock_guard<std::mutex> lk (tx_mu_);
	      if (h->capture_active.load (std::memory_order_acquire))
		{
		  tx_deltas_[tran_index].shadow_ops.push_back ({ h->index_id, row_oid, false, std::move (vec) });
		}
	      else
		{
		  tx_deltas_[tran_index].shadow_ops.push_back ({ h->index_id, row_oid, false, {} });
		}
	    }
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  VectorIndexManager::on_row_update (cubthread::entry *thread_p, const OID &class_oid,
				     const OID &inst_oid, RECDES *old_recdes, RECDES *new_recdes,
				     const ATTR_ID *att_id, int n_att_id) noexcept
  {
    if (ScopedAuxWriteGuard::is_active () || (thread_p != nullptr && thread_p->type == TT_LOADDB))
      {
	return NO_ERROR;
      }

    try
      {
	ensure_catalog_loaded (thread_p);
	if (!has_any_index ())
	  {
	    return NO_ERROR;
	  }

	if (check_and_invalidate_aux_table (thread_p, class_oid, inst_oid,
					    (new_recdes != nullptr ? new_recdes : old_recdes), false))
	  {
	    return NO_ERROR;
	  }
	if (thread_p != nullptr && LOG_CHECK_LOG_APPLIER (thread_p))
	  {
	    invalidate_sparse_for_ha_applier (class_oid);
	    return NO_ERROR;
	  }

	std::vector<std::shared_ptr<VectorIndexHandle>> handles;
	{
	  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	  auto it = by_class_.find (pack_oid (class_oid));
	  if (it == by_class_.end ())
	    {
	      return NO_ERROR;
	    }
	  handles = it->second;
	}

	const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
	const vec_oid row_oid = to_vec_oid (inst_oid);

	for (const auto &h : handles)
	  {
	    if (h->is_partition_parent)
	      {
		continue;
	      }
	    /* Fast skip when UPDATE touched neither vector column nor any partial filter column. */
	    if (att_id != nullptr && n_att_id > 0)
	      {
		bool touched = false;
		for (int i = 0; i < n_att_id; ++i)
		  {
		    if (att_id[i] == h->attr_id
			|| (h->is_partial && h->filter_expr != nullptr
			    && h->filter_expr->references_attr (att_id[i])))
		      {
			touched = true;
			break;
		      }
		  }
		if (!touched)
		  {
		    continue;
		  }
	      }

	    const bool old_match = (old_recdes == nullptr || !h->is_partial || h->filter_expr == nullptr)
				   ? true
				   : h->filter_expr->eval_on_recdes (thread_p, class_oid, inst_oid, old_recdes);
	    const bool new_match = (!h->is_partial || h->filter_expr == nullptr)
				   ? true
				   : h->filter_expr->eval_on_recdes (thread_p, class_oid, inst_oid, new_recdes);
	    if (!old_match && !new_match)
	      {
		continue; /* F -> F: zero overhead */
	      }

	    if (h->is_sparse)
	      {
		(void) get_or_create_tx_delta (tran_index);
		if (!new_match)
		  {
		    /* T -> F: remove from sparse index */
		    std::lock_guard<std::mutex> lk (tx_mu_);
		    tx_deltas_[tran_index].sparse_ops.push_back ({ h->index_id, row_oid.pack_u64 (), true, sparse_vector () });
		    continue;
		  }
		sparse_vector new_sv;
		bool has_new_sv = extract_sparse_from_recdes (thread_p, class_oid, inst_oid, h->attr_id, new_recdes, new_sv);
		std::lock_guard<std::mutex> lk (tx_mu_);
		if (has_new_sv)
		  {
		    tx_deltas_[tran_index].sparse_ops.push_back ({ h->index_id, row_oid.pack_u64 (), false, std::move (new_sv) });
		  }
		else
		  {
		    tx_deltas_[tran_index].sparse_ops.push_back ({ h->index_id, row_oid.pack_u64 (), true, sparse_vector () });
		  }
		continue;
	      }

	    std::vector<float> old_vec, new_vec;
	    /* In SA_MODE non-MVCC classes with no B-tree index, old_recdes can be nullptr;
	     * conservatively delete any existing graph entry by row_oid before re-inserting. */
	    const bool had_old_vec = (old_recdes != nullptr) && old_match
				     && extract_vector_from_recdes (thread_p, class_oid, inst_oid, h->attr_id, h->dim,
								    old_recdes, old_vec);
	    const bool had_old = (old_recdes == nullptr) ? true : had_old_vec;
	    VecDecodeStatus new_dst = VecDecodeStatus::OK;
	    uint16_t new_actual_dim = 0;
	    bool has_new = new_match && extract_vector_from_recdes (thread_p, class_oid, inst_oid, h->attr_id, h->dim,
								    new_recdes, new_vec, &new_dst, &new_actual_dim);
	    if (new_match && !has_new && new_dst == VecDecodeStatus::DIM_MISMATCH)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_VECTOR_DIMENSION_MISMATCH, 2,
			static_cast<int> (h->dim), static_cast<int> (new_actual_dim));
		return ER_VECTOR_DIMENSION_MISMATCH;
	      }

	    if (!had_old && !has_new)
	      {
		continue;
	      }
	    if (old_recdes != nullptr && old_match && new_match && had_old_vec && has_new && old_vec == new_vec)
	      {
		continue; /* Exact no-op vector update (T -> T with unchanged vector) */
	      }

	    auto delta = get_or_create_tx_delta (tran_index);
	    std::shared_ptr<IVectorIndexStore> cur_store;
	    int lk_err = acquire_active_store_for_write (thread_p, h, cur_store);
	    if (lk_err != NO_ERROR)
	      {
		return lk_err;
	      }
	    if (had_old)
	      {
		int err = HnswEngine::delete_by_row_oid (thread_p, *cur_store, delta.get (), row_oid);
		if (err != NO_ERROR)
		  {
		    return err;
		  }
	      }
	    if (has_new)
	      {
		const int cfg_dml_ef = prm_get_integer_value (PRM_ID_VECTOR_DML_EF_CONSTRUCTION);
		const uint16_t dml_ef = static_cast<uint16_t> (std::max (0, std::min (cfg_dml_ef, 1000)));
		int err = HnswEngine::insert_node (thread_p, *cur_store, vector_graph_cache_get (), delta.get (),
						   row_oid, new_vec.data (), h->dim, nullptr, dml_ef);
		if (err != NO_ERROR)
		  {
		    return err;
		  }
	      }
	    {
	      std::lock_guard<std::mutex> lk (tx_mu_);
	      if (has_new)
		{
		  if (h->capture_active.load (std::memory_order_acquire))
		    {
		      tx_deltas_[tran_index].shadow_ops.push_back ({ h->index_id, row_oid, false, std::move (new_vec) });
		    }
		  else
		    {
		      tx_deltas_[tran_index].shadow_ops.push_back ({ h->index_id, row_oid, false, {} });
		    }
		}
	      else if (had_old)
		{
		  tx_deltas_[tran_index].shadow_ops.push_back ({ h->index_id, row_oid, true, {} });
		}
	    }
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  VectorIndexManager::on_row_delete (cubthread::entry *thread_p, const OID &class_oid,
				     const OID &inst_oid) noexcept
  {
    if (ScopedAuxWriteGuard::is_active () || (thread_p != nullptr && thread_p->type == TT_LOADDB))
      {
	return NO_ERROR;
      }

    try
      {
	ensure_catalog_loaded (thread_p);
	if (!has_any_index ())
	  {
	    return NO_ERROR;
	  }

	if (check_and_invalidate_aux_table (thread_p, class_oid, inst_oid, nullptr, true))
	  {
	    return NO_ERROR;
	  }
	if (thread_p != nullptr && LOG_CHECK_LOG_APPLIER (thread_p))
	  {
	    invalidate_sparse_for_ha_applier (class_oid);
	    return NO_ERROR;
	  }

	std::vector<std::shared_ptr<VectorIndexHandle>> handles;
	{
	  std::shared_lock<std::shared_mutex> reg_lock (reg_mu_);
	  auto it = by_class_.find (pack_oid (class_oid));
	  if (it == by_class_.end ())
	    {
	      return NO_ERROR;
	    }
	  handles = it->second;
	}

	const int tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
	auto delta = get_or_create_tx_delta (tran_index);
	const vec_oid row_oid = to_vec_oid (inst_oid);

	for (const auto &h : handles)
	  {
	    if (h->is_partition_parent)
	      {
		continue;
	      }
	    if (h->is_sparse)
	      {
		std::lock_guard<std::mutex> lk (tx_mu_);
		tx_deltas_[tran_index].sparse_ops.push_back ({ h->index_id, row_oid.pack_u64 (), true, sparse_vector () });
		continue;
	      }
	    std::shared_ptr<IVectorIndexStore> cur_store;
	    int err = acquire_active_store_for_write (thread_p, h, cur_store);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    err = HnswEngine::delete_by_row_oid (thread_p, *cur_store, delta.get (), row_oid);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    {
	      std::lock_guard<std::mutex> lk (tx_mu_);
	      tx_deltas_[tran_index].shadow_ops.push_back ({ h->index_id, row_oid, true, {} });
	    }
	  }

	return NO_ERROR;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

} /* namespace cubvector */

int
vector_index_manager_init (void)
{
  return cubvector::VectorIndexManager::init ();
}

void
vector_index_manager_finalize (void)
{
  cubvector::VectorIndexManager::finalize ();
}

void
vector_tx_on_commit (int tran_index)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr != nullptr)
    {
      mgr->on_tran_commit (tran_index);
    }
}

void
vector_tx_on_abort (int tran_index)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr != nullptr)
    {
      mgr->on_tran_abort (tran_index);
    }
}

void
vector_tx_on_savepoint (int tran_index, const char *savepoint_name)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr != nullptr)
    {
      mgr->on_savepoint (tran_index, savepoint_name);
    }
}

void
vector_tx_on_rollback_savepoint (int tran_index, const char *savepoint_name)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr != nullptr)
    {
      mgr->on_rollback_savepoint (tran_index, savepoint_name);
    }
}

int
vector_locator_on_insert (cubthread::entry *thread_p, const OID *class_oid, const OID *inst_oid, RECDES *recdes)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr == nullptr || class_oid == nullptr || inst_oid == nullptr)
    {
      return NO_ERROR;
    }
  return mgr->on_row_insert (thread_p, *class_oid, *inst_oid, recdes);
}

int
vector_locator_on_update (cubthread::entry *thread_p, const OID *class_oid, const OID *inst_oid,
			  RECDES *old_recdes, RECDES *new_recdes, const ATTR_ID *att_id, int n_att_id)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr == nullptr || class_oid == nullptr || inst_oid == nullptr)
    {
      return NO_ERROR;
    }
  return mgr->on_row_update (thread_p, *class_oid, *inst_oid, old_recdes, new_recdes, att_id, n_att_id);
}

int
vector_locator_on_delete (cubthread::entry *thread_p, const OID *class_oid, const OID *inst_oid)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr == nullptr || class_oid == nullptr || inst_oid == nullptr)
    {
      return NO_ERROR;
    }
  return mgr->on_row_delete (thread_p, *class_oid, *inst_oid);
}

int
xvector_index_build (cubthread::entry *thread_p, const OID *class_oid, int attr_id, int dim, int metric,
		     int m, int ef_construction, int quantization, uint64_t index_id,
		     const char *index_name, const char *meta_table, const char *graph_table)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr == nullptr || class_oid == nullptr)
    {
      return ER_FAILED;
    }
  if (ef_construction == -1)
    {
      /* WP-16 sentinel: online non-blocking REBUILD CONCURRENTLY using shadow tables. */
      return mgr->rebuild_index_concurrent (thread_p, *class_oid, index_id, index_name, meta_table, graph_table);
    }
  return mgr->build_index (thread_p, *class_oid, static_cast<ATTR_ID> (attr_id),
			   static_cast<uint16_t> (dim), static_cast<cubvector::distance_metric> (metric),
			   static_cast<uint16_t> (m), static_cast<uint16_t> (ef_construction),
			   quantization, index_id, index_name, meta_table, graph_table);
}

int
xvector_index_drop (cubthread::entry *thread_p, const char *index_name, uint64_t index_id)
{
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr == nullptr)
    {
      return NO_ERROR;
    }
  return mgr->drop_index (thread_p, index_name, index_id);
}

int
xvector_index_lookup (cubthread::entry *thread_p, const OID *class_oid, int attr_id, int metric,
		      const char *query_pred_json, uint64_t *out_index_id, int *out_dim)
{
  if (out_index_id != nullptr)
    {
      *out_index_id = 0;
    }
  if (out_dim != nullptr)
    {
      *out_dim = 0;
    }

  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr == nullptr || class_oid == nullptr)
    {
      return NO_ERROR;
    }
  auto h = mgr->find_index (thread_p, *class_oid, static_cast<ATTR_ID> (attr_id),
			    static_cast<cubvector::distance_metric> (metric), query_pred_json);
  if (h != nullptr)
    {
      if (out_index_id != nullptr)
	{
	  *out_index_id = h->index_id;
	}
      if (out_dim != nullptr)
	{
	  *out_dim = static_cast<int> (h->dim);
	}
    }
  return NO_ERROR;
}

int
vector_index_get_stats_json (cubthread::entry *thread_p, const char *index_name,
			     char *out_buf, size_t out_buf_size)
{
  if (out_buf == nullptr || out_buf_size == 0)
    {
      return ER_FAILED;
    }
  out_buf[0] = '\0';
  auto *mgr = cubvector::VectorIndexManager::instance ();
  if (mgr == nullptr)
    {
      std::snprintf (out_buf, out_buf_size, "{\"registered_indexes\":0}");
      return NO_ERROR;
    }
  std::string json;
  int err = mgr->get_stats_json (thread_p, index_name, json);
  if (err != NO_ERROR)
    {
      return err;
    }
  std::snprintf (out_buf, out_buf_size, "%s", json.c_str ());
  return NO_ERROR;
}
