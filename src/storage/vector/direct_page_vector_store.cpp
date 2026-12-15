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
 * direct_page_vector_store.cpp - Phase 3 v2 IVectorIndexStore Implementation
 */

#include "direct_page_vector_store.hpp"

#include "btree.h"
#include "dbtype.h"
#include "error_code.h"
#include "heap_file.h"
#include "log_manager.h"
#include "oid.h"
#include "thread_entry.hpp"
#include "xserver_interface.h"

#include <algorithm>
#include <cstring>
#include <vector>

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubvector
{

  DirectPageVectorStore::DirectPageVectorStore (const aux_table_handles &handles)
    : backing_ (handles)
  {
  }

  bool
  DirectPageVectorStore::lookup_slot_oid (int64_t node_key, OID &out_oid) const noexcept
  {
    try
      {
	std::shared_lock<std::shared_mutex> lk (dir_mu_);
	auto it = slot_dir_.find (node_key);
	if (it != slot_dir_.end () && !OID_ISNULL (&it->second))
	  {
	    COPY_OID (&out_oid, &it->second);
	    return true;
	  }
	return false;
      }
    catch (...)
      {
	return false;
      }
  }

  void
  DirectPageVectorStore::record_slot_oid (int64_t node_key, const OID &oid) noexcept
  {
    if (OID_ISNULL (&oid))
      {
	return;
      }
    try
      {
	std::unique_lock<std::shared_mutex> lk (dir_mu_);
	slot_dir_[node_key] = oid;
      }
    catch (...)
      {
      }
  }

  void
  DirectPageVectorStore::invalidate_slot_directory () noexcept
  {
    try
      {
	std::unique_lock<std::shared_mutex> lk (dir_mu_);
	slot_dir_.clear ();
	vec_slot_dir_.clear ();
	dir_warmed_.store (false, std::memory_order_release);
      }
    catch (...)
      {
      }
  }

  void
  DirectPageVectorStore::erase_slot_oid (int64_t node_key) noexcept
  {
    try
      {
	std::unique_lock<std::shared_mutex> lk (dir_mu_);
	slot_dir_.erase (node_key);
      }
    catch (...)
      {
      }
  }

  bool
  DirectPageVectorStore::lookup_vec_slot_oid (node_id_t node_id, OID &out_oid) const noexcept
  {
    try
      {
	std::shared_lock<std::shared_mutex> lk (dir_mu_);
	auto it = vec_slot_dir_.find (node_id);
	if (it != vec_slot_dir_.end () && !OID_ISNULL (&it->second))
	  {
	    COPY_OID (&out_oid, &it->second);
	    return true;
	  }
	return false;
      }
    catch (...)
      {
	return false;
      }
  }

  void
  DirectPageVectorStore::record_vec_slot_oid (node_id_t node_id, const OID &oid) noexcept
  {
    if (OID_ISNULL (&oid))
      {
	return;
      }
    try
      {
	std::unique_lock<std::shared_mutex> lk (dir_mu_);
	vec_slot_dir_[node_id] = oid;
      }
    catch (...)
      {
      }
  }

  void
  DirectPageVectorStore::erase_vec_slot_oid (node_id_t node_id) noexcept
  {
    try
      {
	std::unique_lock<std::shared_mutex> lk (dir_mu_);
	vec_slot_dir_.erase (node_id);
      }
    catch (...)
      {
      }
  }

  int
  DirectPageVectorStore::fetch_split_vec_for_node (cubthread::entry *thread_p, hnsw_node_record &io_node) noexcept
  {
    const auto &h = backing_.handles ();
    if (!h.has_split_vec_table || io_node.level != 0 || !io_node.vec_bytes.empty ())
      {
	return NO_ERROR;
      }
    OID vec_oid = OID_INITIALIZER;
    if (lookup_vec_slot_oid (io_node.node_id, vec_oid))
      {
	OID v_cls = h.vec_cls_oid;
	HFID v_hfid = h.vec_hfid;
	HEAP_SCANCACHE v_sc;
	if (heap_scancache_start (thread_p, &v_sc, &v_hfid, &v_cls, true,
				  logtb_get_mvcc_snapshot (thread_p)) == NO_ERROR)
	  {
	    ATTR_ID v_attrs[2] = { h.vec_id_attr, h.vec_blob_attr };
	    HEAP_CACHE_ATTRINFO v_ai;
	    if (heap_attrinfo_start (thread_p, &v_cls, 2, v_attrs, &v_ai) == NO_ERROR)
	      {
		std::vector<char> v_buf;
		bool v_found = false;
		int err = backing_.read_vec_payload_by_oid (thread_p, vec_oid, io_node.node_id,
							    v_sc, v_ai, v_buf, io_node, v_found);
		heap_attrinfo_end (thread_p, &v_ai);
		heap_scancache_end (thread_p, &v_sc);
		if (err == NO_ERROR && v_found)
		  {
		    return NO_ERROR;
		  }
		if (err == NO_ERROR && !v_found)
		  {
		    erase_vec_slot_oid (io_node.node_id);
		  }
		if (err != NO_ERROR)
		  {
		    return err;
		  }
	      }
	    else
	      {
		heap_scancache_end (thread_p, &v_sc);
	      }
	  }
      }
    OID found_vec_oid = OID_INITIALIZER;
    int err = backing_.read_vec_payload (thread_p, io_node.node_id, io_node, &found_vec_oid);
    if (err == NO_ERROR && !OID_ISNULL (&found_vec_oid))
      {
	record_vec_slot_oid (io_node.node_id, found_vec_oid);
      }
    return err;
  }

  int
  DirectPageVectorStore::fetch_split_vecs_for_batch (cubthread::entry *thread_p,
						     std::vector<hnsw_node_record> &io_nodes) noexcept
  {
    const auto &h = backing_.handles ();
    if (!h.has_split_vec_table || io_nodes.empty ())
      {
	return NO_ERROR;
      }
    struct vec_fetch_item
    {
      size_t idx;
      node_id_t id;
      OID oid;
    };
    std::vector<vec_fetch_item> direct_items;
    std::vector<size_t> miss_indices;
    direct_items.reserve (io_nodes.size ());

    {
      std::shared_lock<std::shared_mutex> lk (dir_mu_);
      for (size_t i = 0; i < io_nodes.size (); ++i)
	{
	  if (io_nodes[i].level != 0 || !io_nodes[i].vec_bytes.empty ())
	    {
	      continue;
	    }
	  auto it = vec_slot_dir_.find (io_nodes[i].node_id);
	  if (it != vec_slot_dir_.end () && !OID_ISNULL (&it->second))
	    {
	      direct_items.push_back ({ i, io_nodes[i].node_id, it->second });
	    }
	  else
	    {
	      miss_indices.push_back (i);
	    }
	}
    }

    if (!direct_items.empty ())
      {
	std::sort (direct_items.begin (), direct_items.end (),
		   [] (const vec_fetch_item &a, const vec_fetch_item &b)
		   {
		     if (a.oid.volid != b.oid.volid)
		       {
			 return a.oid.volid < b.oid.volid;
		       }
		     if (a.oid.pageid != b.oid.pageid)
		       {
			 return a.oid.pageid < b.oid.pageid;
		       }
		     return a.oid.slotid < b.oid.slotid;
		   });
	OID v_cls = h.vec_cls_oid;
	HFID v_hfid = h.vec_hfid;
	HEAP_SCANCACHE v_sc;
	if (heap_scancache_start (thread_p, &v_sc, &v_hfid, &v_cls, true,
				  logtb_get_mvcc_snapshot (thread_p)) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	ATTR_ID v_attrs[2] = { h.vec_id_attr, h.vec_blob_attr };
	HEAP_CACHE_ATTRINFO v_ai;
	if (heap_attrinfo_start (thread_p, &v_cls, 2, v_attrs, &v_ai) != NO_ERROR)
	  {
	    heap_scancache_end (thread_p, &v_sc);
	    return ER_FAILED;
	  }
	std::vector<char> v_buf (8192);
	for (const auto &it : direct_items)
	  {
	    bool v_found = false;
	    int err = backing_.read_vec_payload_by_oid (thread_p, it.oid, it.id, v_sc, v_ai, v_buf,
							io_nodes[it.idx], v_found);
	    if (err != NO_ERROR)
	      {
		heap_attrinfo_end (thread_p, &v_ai);
		heap_scancache_end (thread_p, &v_sc);
		return err;
	      }
	    if (!v_found)
	      {
		erase_vec_slot_oid (it.id);
		miss_indices.push_back (it.idx);
	      }
	  }
	heap_attrinfo_end (thread_p, &v_ai);
	heap_scancache_end (thread_p, &v_sc);
      }

    for (size_t idx : miss_indices)
      {
	OID found_vec_oid = OID_INITIALIZER;
	int err = backing_.read_vec_payload (thread_p, io_nodes[idx].node_id, io_nodes[idx], &found_vec_oid);
	if (err != NO_ERROR)
	  {
	    return err;
	  }
	if (!OID_ISNULL (&found_vec_oid))
	  {
	    record_vec_slot_oid (io_nodes[idx].node_id, found_vec_oid);
	  }
      }
    return NO_ERROR;
  }

  void
  DirectPageVectorStore::ensure_slot_directory_warmed (cubthread::entry *thread_p) noexcept
  {
    if (dir_warmed_.load (std::memory_order_acquire) || thread_p == nullptr)
      {
	return;
      }
    const auto &h = backing_.handles ();
    if (HFID_IS_NULL (&h.graph_hfid) || OID_ISNULL (&h.graph_cls_oid))
      {
	return;
      }

    try
      {
	/* Scan heap into a local map WITHOUT holding dir_mu_ across disk I/O. */
	OID cls_mut = h.graph_cls_oid;
	HFID hfid_mut = h.graph_hfid;
	HEAP_SCANCACHE scan_cache;
	if (heap_scancache_start (thread_p, &scan_cache, &hfid_mut, &cls_mut, true,
				  logtb_get_mvcc_snapshot (thread_p)) != NO_ERROR)
	  {
	    return;
	  }

	HEAP_CACHE_ATTRINFO attr_info;
	ATTR_ID attrs[1] = { h.graph_key_attr };
	if (heap_attrinfo_start (thread_p, &cls_mut, 1, attrs, &attr_info) != NO_ERROR)
	  {
	    heap_scancache_end (thread_p, &scan_cache);
	    return;
	  }

	std::unordered_map<int64_t, OID> tmp_dir;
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
		     ? heap_first (thread_p, &hfid_mut, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY)
		     : heap_next (thread_p, &hfid_mut, &cls_mut, &cur_oid, &recdes, &scan_cache, COPY,
				  HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
		if (sc == S_DOESNT_FIT)
		  {
		    size_t need = (recdes.length < 0) ? (static_cast<size_t> (-recdes.length) + 256)
						      : (rec_buf.size () * 4);
		    rec_buf.resize (need);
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
	    DB_VALUE *v_key = heap_attrinfo_access (h.graph_key_attr, &attr_info);
	    if (v_key != nullptr && !DB_IS_NULL (v_key) && DB_VALUE_TYPE (v_key) == DB_TYPE_BIGINT)
	      {
		tmp_dir[static_cast<int64_t> (db_get_bigint (v_key))] = cur_oid;
	      }
	  }

	heap_attrinfo_end (thread_p, &attr_info);
	heap_scancache_end (thread_p, &scan_cache);

	std::unordered_map<node_id_t, OID> tmp_vec_dir;
	if (last_sc == S_END && h.has_split_vec_table && !HFID_IS_NULL (&h.vec_hfid) && !OID_ISNULL (&h.vec_cls_oid))
	  {
	    OID v_cls = h.vec_cls_oid;
	    HFID v_hfid = h.vec_hfid;
	    HEAP_SCANCACHE v_sc;
	    if (heap_scancache_start (thread_p, &v_sc, &v_hfid, &v_cls, true,
				      logtb_get_mvcc_snapshot (thread_p)) == NO_ERROR)
	      {
		HEAP_CACHE_ATTRINFO v_ai;
		ATTR_ID v_attrs[1] = { h.vec_id_attr };
		if (heap_attrinfo_start (thread_p, &v_cls, 1, v_attrs, &v_ai) == NO_ERROR)
		  {
		    OID v_oid = OID_INITIALIZER;
		    for (bool first = true; ; first = false)
		      {
			SCAN_CODE sc = S_ERROR;
			for (int attempt = 0; attempt < 5; ++attempt)
			  {
			    recdes.data = rec_buf.data ();
			    recdes.area_size = static_cast<int> (rec_buf.size ());
			    recdes.length = 0;
			    sc = first
				 ? heap_first (thread_p, &v_hfid, &v_cls, &v_oid, &recdes, &v_sc, COPY)
				 : heap_next (thread_p, &v_hfid, &v_cls, &v_oid, &recdes, &v_sc, COPY,
					      HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
			    if (sc == S_DOESNT_FIT)
			      {
				size_t need = (recdes.length < 0) ? (static_cast<size_t> (-recdes.length) + 256)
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
			if (heap_attrinfo_read_dbvalues (thread_p, &v_oid, &recdes, &v_ai) != NO_ERROR)
			  {
			    continue;
			  }
			DB_VALUE *v_id = heap_attrinfo_access (h.vec_id_attr, &v_ai);
			if (v_id != nullptr && !DB_IS_NULL (v_id) && DB_VALUE_TYPE (v_id) == DB_TYPE_BIGINT)
			  {
			    tmp_vec_dir[static_cast<node_id_t> (db_get_bigint (v_id))] = v_oid;
			  }
		      }
		    heap_attrinfo_end (thread_p, &v_ai);
		  }
		heap_scancache_end (thread_p, &v_sc);
	      }
	  }

	if (last_sc == S_END)
	  {
	    std::unique_lock<std::shared_mutex> lk (dir_mu_);
	    if (!dir_warmed_.load (std::memory_order_acquire))
	      {
		slot_dir_.reserve (slot_dir_.size () + tmp_dir.size ());
		for (const auto &kv : tmp_dir)
		  {
		    slot_dir_[kv.first] = kv.second;
		  }
		vec_slot_dir_.reserve (vec_slot_dir_.size () + tmp_vec_dir.size ());
		for (const auto &kv : tmp_vec_dir)
		  {
		    vec_slot_dir_[kv.first] = kv.second;
		  }
		dir_warmed_.store (true, std::memory_order_release);
	      }
	  }
      }
    catch (...)
      {
      }
  }

  int
  DirectPageVectorStore::read_node_direct_by_oid (cubthread::entry *thread_p, const OID &slot_oid,
						  int16_t expected_level, node_id_t expected_id,
						  HEAP_SCANCACHE &scan_cache, HEAP_CACHE_ATTRINFO &attr_info,
						  std::vector<char> &rec_buf, hnsw_node_record &out_node,
						  bool &out_found) noexcept
  {
    out_found = false;
    OID cls_mut = backing_.handles ().graph_cls_oid;
    RECDES recdes;

    if (rec_buf.size () < 4096)
      {
	rec_buf.resize (4096);
      }

    SCAN_CODE sc = S_ERROR;
    for (int attempt = 0; attempt < 6; ++attempt)
      {
	recdes.data = rec_buf.data ();
	recdes.area_size = static_cast<int> (rec_buf.size ());
	recdes.length = 0;
	recdes.type = REC_UNKNOWN;

	sc = heap_get_visible_version (thread_p, &slot_oid, &cls_mut, &recdes, &scan_cache,
				       COPY, NULL_CHN, HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
	if (sc == S_DOESNT_FIT)
	  {
	    size_t need = (recdes.length < 0) ? (static_cast<size_t> (-recdes.length) + 128)
					      : (rec_buf.size () * 4);
	    rec_buf.resize (need);
	    continue;
	  }
	break;
      }

    if (sc == S_DOESNT_EXIST || sc == S_SNAPSHOT_NOT_SATISFIED)
      {
	return NO_ERROR;
      }
    if (sc != S_SUCCESS)
      {
	return ER_FAILED;
      }

    if (heap_attrinfo_read_dbvalues (thread_p, &slot_oid, &recdes, &attr_info) != NO_ERROR)
      {
	return ER_FAILED;
      }
    DB_VALUE *v_blob = heap_attrinfo_access (backing_.handles ().graph_blob_attr, &attr_info);
    if (v_blob == nullptr || DB_IS_NULL (v_blob)
	|| (DB_VALUE_TYPE (v_blob) != DB_TYPE_VARBIT && DB_VALUE_TYPE (v_blob) != DB_TYPE_BIT))
      {
	return ER_FAILED;
      }
    int bit_len = 0;
    const char *raw = db_get_bit (v_blob, &bit_len);
    if (raw == nullptr || bit_len <= 0 || (bit_len % 8) != 0)
      {
	return ER_FAILED;
      }
    if (!AuxTableVectorStore::deserialize_node (reinterpret_cast<const uint8_t *> (raw),
						static_cast<size_t> (bit_len / 8), out_node))
      {
	return ER_FAILED;
      }
    /* Guard against recycled heap slot after rollback/vacuum/HA replay. */
    if (out_node.level != expected_level || out_node.node_id != expected_id)
      {
	out_found = false;
	return NO_ERROR;
      }
    out_found = true;
    return NO_ERROR;
  }

  int
  DirectPageVectorStore::read_meta (cubthread::entry *thread_p, vector_index_meta &out_meta) noexcept
  {
    int err = backing_.read_meta (thread_p, out_meta);
    if (err == NO_ERROR)
      {
	out_meta.storage_version = VECTOR_STORAGE_VER_DIRECT_PAGE;
      }
    return err;
  }

  int
  DirectPageVectorStore::update_meta (cubthread::entry *thread_p, const vector_index_meta &meta) noexcept
  {
    vector_index_meta v2_meta = meta;
    v2_meta.storage_version = VECTOR_STORAGE_VER_DIRECT_PAGE;
    return backing_.update_meta (thread_p, v2_meta);
  }

  int
  DirectPageVectorStore::allocate_node_id (cubthread::entry *thread_p, node_id_t &out_node_id) noexcept
  {
    return backing_.allocate_node_id (thread_p, out_node_id);
  }

  int
  DirectPageVectorStore::read_node (cubthread::entry *thread_p, int16_t level, node_id_t id,
				    hnsw_node_record &out_node, bool &out_found) noexcept
  {
    out_found = false;
    try
      {
	ensure_slot_directory_warmed (thread_p);

	const int64_t node_key = AuxTableVectorStore::pack_node_key (level, id);
	OID slot_oid = OID_INITIALIZER;
	if (lookup_slot_oid (node_key, slot_oid))
	  {
	    slot_dir_hits_.fetch_add (1, std::memory_order_relaxed);
	    const auto &h = backing_.handles ();
	    OID cls_mut = h.graph_cls_oid;
	    HFID hfid_mut = h.graph_hfid;
	    HEAP_SCANCACHE scan_cache;
	    if (heap_scancache_start (thread_p, &scan_cache, &hfid_mut, &cls_mut, true,
				      logtb_get_mvcc_snapshot (thread_p)) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    ATTR_ID attrs[1] = { h.graph_blob_attr };
	    HEAP_CACHE_ATTRINFO attr_info;
	    if (heap_attrinfo_start (thread_p, &cls_mut, 1, attrs, &attr_info) != NO_ERROR)
	      {
		heap_scancache_end (thread_p, &scan_cache);
		return ER_FAILED;
	      }
	    std::vector<char> rec_buf;
	    int err = read_node_direct_by_oid (thread_p, slot_oid, level, id, scan_cache, attr_info,
					       rec_buf, out_node, out_found);
	    heap_attrinfo_end (thread_p, &attr_info);
	    heap_scancache_end (thread_p, &scan_cache);
	    if (err == NO_ERROR && out_found)
	      {
		err = fetch_split_vec_for_node (thread_p, out_node);
		if (err != NO_ERROR)
		  {
		    out_found = false;
		  }
		return err;
	      }
	    if (err == NO_ERROR && !out_found)
	      {
		erase_slot_oid (node_key);
	      }
	  }

	/* Fallback on slot directory miss: single B-tree PK lookup + direct read by resolved OID. */
	slot_dir_misses_.fetch_add (1, std::memory_order_relaxed);
	const auto &h = backing_.handles ();
	DB_VALUE key;
	db_make_bigint (&key, node_key);
	OID cls_oid = h.graph_cls_oid;
	BTID pk_btid = BTID_INITIALIZER;
	if (backing_.ensure_graph_btids_resolved (thread_p, &pk_btid, nullptr) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	OID found_oid = OID_INITIALIZER;
	BTREE_SEARCH bres = xbtree_find_unique (thread_p, &pk_btid, S_SELECT, &key, &cls_oid, &found_oid, false);
	if (bres == BTREE_ERROR_OCCURRED)
	  {
	    return ER_FAILED;
	  }
	if (bres != BTREE_KEY_FOUND || OID_ISNULL (&found_oid))
	  {
	    out_found = false;
	    return NO_ERROR;
	  }
	HFID hfid_mut = h.graph_hfid;
	HEAP_SCANCACHE scan_cache;
	if (heap_scancache_start (thread_p, &scan_cache, &hfid_mut, &cls_oid, true,
				  logtb_get_mvcc_snapshot (thread_p)) != NO_ERROR)
	  {
	    return ER_FAILED;
	  }
	ATTR_ID attrs[1] = { h.graph_blob_attr };
	HEAP_CACHE_ATTRINFO attr_info;
	if (heap_attrinfo_start (thread_p, &cls_oid, 1, attrs, &attr_info) != NO_ERROR)
	  {
	    heap_scancache_end (thread_p, &scan_cache);
	    return ER_FAILED;
	  }
	std::vector<char> rec_buf;
	int err = read_node_direct_by_oid (thread_p, found_oid, level, id, scan_cache, attr_info,
					   rec_buf, out_node, out_found);
	heap_attrinfo_end (thread_p, &attr_info);
	heap_scancache_end (thread_p, &scan_cache);
	if (err == NO_ERROR && out_found)
	  {
	    record_slot_oid (node_key, found_oid);
	    err = fetch_split_vec_for_node (thread_p, out_node);
	    if (err != NO_ERROR)
	      {
		out_found = false;
	      }
	  }
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  DirectPageVectorStore::read_nodes_batch (cubthread::entry *thread_p, int16_t level,
					   const std::vector<node_id_t> &ids,
					   std::vector<hnsw_node_record> &out_nodes) noexcept
  {
    out_nodes.clear ();
    if (ids.empty ())
      {
	return NO_ERROR;
      }
    try
      {
	ensure_slot_directory_warmed (thread_p);

	struct slot_fetch_item
	{
	  node_id_t id;
	  OID oid;
	};
	std::vector<slot_fetch_item> direct_items;
	std::vector<node_id_t> miss_ids;
	direct_items.reserve (ids.size ());

	{
	  std::shared_lock<std::shared_mutex> lk (dir_mu_);
	  for (node_id_t id : ids)
	    {
	      const int64_t nk = AuxTableVectorStore::pack_node_key (level, id);
	      auto it = slot_dir_.find (nk);
	      if (it != slot_dir_.end () && !OID_ISNULL (&it->second))
		{
		  direct_items.push_back ({ id, it->second });
		}
	      else
		{
		  miss_ids.push_back (id);
		}
	    }
	}

	if (!direct_items.empty ())
	  {
	    slot_dir_hits_.fetch_add (direct_items.size (), std::memory_order_relaxed);
	    batch_page_sorts_.fetch_add (1, std::memory_order_relaxed);

	    /* Sort by physical (volid, pageid, slotid) so co-located nodes share a single page pin! */
	    std::sort (direct_items.begin (), direct_items.end (),
		       [] (const slot_fetch_item &a, const slot_fetch_item &b)
		       {
			 if (a.oid.volid != b.oid.volid)
			   {
			     return a.oid.volid < b.oid.volid;
			   }
			 if (a.oid.pageid != b.oid.pageid)
			   {
			     return a.oid.pageid < b.oid.pageid;
			   }
			 return a.oid.slotid < b.oid.slotid;
		       });

	    const auto &h = backing_.handles ();
	    OID cls_mut = h.graph_cls_oid;
	    HFID hfid_mut = h.graph_hfid;
	    HEAP_SCANCACHE scan_cache;
	    if (heap_scancache_start (thread_p, &scan_cache, &hfid_mut, &cls_mut, true,
				      logtb_get_mvcc_snapshot (thread_p)) != NO_ERROR)
	      {
		return ER_FAILED;
	      }
	    ATTR_ID attrs[1] = { h.graph_blob_attr };
	    HEAP_CACHE_ATTRINFO attr_info;
	    if (heap_attrinfo_start (thread_p, &cls_mut, 1, attrs, &attr_info) != NO_ERROR)
	      {
		heap_scancache_end (thread_p, &scan_cache);
		return ER_FAILED;
	      }

	    std::vector<char> rec_buf (8192);
	    out_nodes.reserve (ids.size ());
	    for (const auto &it : direct_items)
	      {
		hnsw_node_record rec;
		bool found = false;
		int err = read_node_direct_by_oid (thread_p, it.oid, level, it.id, scan_cache, attr_info,
						   rec_buf, rec, found);
		if (err != NO_ERROR)
		  {
		    heap_attrinfo_end (thread_p, &attr_info);
		    heap_scancache_end (thread_p, &scan_cache);
		    return err;
		  }
		if (found)
		  {
		    out_nodes.push_back (std::move (rec));
		  }
		else
		  {
		    miss_ids.push_back (it.id);
		  }
	      }

	    heap_attrinfo_end (thread_p, &attr_info);
	    heap_scancache_end (thread_p, &scan_cache);
	    if (level == 0 && h.has_split_vec_table && !out_nodes.empty ())
	      {
		int verr = fetch_split_vecs_for_batch (thread_p, out_nodes);
		if (verr != NO_ERROR)
		  {
		    return verr;
		  }
	      }
	  }

	for (node_id_t id : miss_ids)
	  {
	    hnsw_node_record rec;
	    bool found = false;
	    int err = read_node (thread_p, level, id, rec, found);
	    if (err != NO_ERROR)
	      {
		return err;
	      }
	    if (found)
	      {
		out_nodes.push_back (std::move (rec));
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
  DirectPageVectorStore::upsert_node (cubthread::entry *thread_p, const hnsw_node_record &node) noexcept
  {
    /* Do NOT publish uncommitted slot OIDs into the process-wide slot_dir_ before COMMIT;
     * committed rows are populated lazily on read_node() miss or bulk_upsert_nodes(). */
    return backing_.upsert_node (thread_p, node);
  }

  int
  DirectPageVectorStore::upsert_nodes_batch (cubthread::entry *thread_p,
					     const std::vector<hnsw_node_record> &nodes) noexcept
  {
    /* Same COMMIT isolation rule as upsert_node(): never publish uncommitted slot OIDs. */
    return backing_.upsert_nodes_batch (thread_p, nodes);
  }

  int
  DirectPageVectorStore::bulk_upsert_nodes (cubthread::entry *thread_p,
					    const std::vector<hnsw_node_record> &nodes) noexcept
  {
    try
      {
	invalidate_slot_directory ();
	std::vector<std::pair<int64_t, OID>> inserted_oids;
	std::vector<std::pair<int64_t, OID>> inserted_vec_oids;
	int err = backing_.bulk_upsert_nodes_returning_oids (thread_p, nodes, &inserted_oids, &inserted_vec_oids);
	if (err == NO_ERROR)
	  {
	    if (!inserted_oids.empty ())
	      {
		std::unique_lock<std::shared_mutex> lk (dir_mu_);
		slot_dir_.reserve (inserted_oids.size ());
		for (const auto &kv : inserted_oids)
		  {
		    if (!OID_ISNULL (&kv.second))
		      {
			slot_dir_[kv.first] = kv.second;
		      }
		  }
		vec_slot_dir_.reserve (inserted_vec_oids.size ());
		for (const auto &kv : inserted_vec_oids)
		  {
		    if (!OID_ISNULL (&kv.second))
		      {
			vec_slot_dir_[kv.first] = kv.second;
		      }
		  }
		dir_warmed_.store (true, std::memory_order_release);
	      }
	    else
	      {
		ensure_slot_directory_warmed (thread_p);
	      }
	  }
	return err;
      }
    catch (...)
      {
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
  }

  int
  DirectPageVectorStore::scan_all_nodes (cubthread::entry *thread_p,
					 std::vector<hnsw_node_record> &out_nodes,
					 size_t max_nodes) noexcept
  {
    return backing_.scan_all_nodes (thread_p, out_nodes, max_nodes);
  }

  int
  DirectPageVectorStore::find_node_by_row_oid (cubthread::entry *thread_p, const vec_oid &row_oid,
					       node_id_t &out_node_id, int16_t &out_max_level,
					       bool &out_found) noexcept
  {
    return backing_.find_node_by_row_oid (thread_p, row_oid, out_node_id, out_max_level, out_found);
  }

  int
  DirectPageVectorStore::mark_deleted (cubthread::entry *thread_p, node_id_t node_id, int16_t max_level) noexcept
  {
    return backing_.mark_deleted (thread_p, node_id, max_level);
  }

  int
  DirectPageVectorStore::acquire_read_lock (cubthread::entry *thread_p) noexcept
  {
    return backing_.acquire_read_lock (thread_p);
  }

  int
  DirectPageVectorStore::acquire_class_write_lock (cubthread::entry *thread_p) noexcept
  {
    return backing_.acquire_class_write_lock (thread_p);
  }

  int
  DirectPageVectorStore::acquire_write_lock (cubthread::entry *thread_p) noexcept
  {
    return backing_.acquire_write_lock (thread_p);
  }

  int
  DirectPageVectorStore::scan_node_health (cubthread::entry *thread_p, int64_t &out_live_l0,
					   int64_t &out_tombstone_l0, int64_t &out_upper_nodes) noexcept
  {
    return backing_.scan_node_health (thread_p, out_live_l0, out_tombstone_l0, out_upper_nodes);
  }

  bool
  DirectPageVectorStore::get_direct_page_stats (direct_page_stats &out_stats) const noexcept
  {
    try
      {
	std::shared_lock<std::shared_mutex> lk (dir_mu_);
	out_stats.slot_dir_entries = static_cast<uint64_t> (slot_dir_.size ());
      }
    catch (...)
      {
	out_stats.slot_dir_entries = 0;
      }
    out_stats.slot_dir_hits = slot_dir_hits_.load (std::memory_order_relaxed);
    out_stats.slot_dir_misses = slot_dir_misses_.load (std::memory_order_relaxed);
    out_stats.batch_page_sorts = batch_page_sorts_.load (std::memory_order_relaxed);
    return true;
  }

} /* namespace cubvector */
